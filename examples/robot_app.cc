// Keel 组合应用示例：感知 → 规划 → 控制。
//
// 这个文件回答的不是"某个模块能不能用"，而是"这些模块拼在一起能不能跑成一个
// 应用"：
//
//   sensor 100 Hz --[scan    kQueue 64]--> perception 50 Hz
//   perception    --[objects kQueue 16]--> control 100 Hz
//   control       --[cmd     kLatest  8]--> (执行器不在本示例范围内)
//
//   - 组件之间只通过部署图装配出来的共享内存通道传数据，入口是 Runtime::Assemble；
//   - 三条线程由 Runtime 按图选择的 Scheduler 驱动；参数、健康、指标是各线程共享的控制面；
//   - 每一帧都过 E2E：发送侧 Seal（CRC-32C + 序号），接收侧 Checker；
//   - 加载期先用 deployment.h 校验整张图，校验不过就不建任何共享内存段。
//
// 时间线（3 s 后打印报告并退出）：
//   1.5 s  主线程提交参数事务：control.gain 1.0 -> 1.5，控制下一拍就用新值
//   1.9 s  再提交一次：sensor.publish_divisor 1 -> 2（发布频率 100 -> 50 Hz）
//   2.5 s  故障注入：感知 Step 卡死 300 ms，期间不心跳、不产出
//   2.8 s  感知恢复；这段时间里 100 Hz 的 Watchdog::Check 依次报 kDegraded / kFatal，
//          心跳回来后回到 kOk
//   3.0 s  停调度器，打印组件步数、E2E 统计、直方图分位数、看门狗历史、参数版本
//
// 退出码：
//   0  一切正常（E2E 丢失/重复为 0，看门狗最终 kOk）
//   1  自检或运行判定失败（报告最后一节逐条写明）
//   2  创建/打开通道失败（多半是上一轮进程还没退干净）
//   4  加载期校验有 error 级诊断，拒绝启动
//   5  调度器启动失败
//
// 构建（仓库根目录；也可以直接 `cmake --build build/linux --target robot_app`）：
// clang-format off
//   mkdir -p build/app && g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude examples/robot_app.cc src/pal/shm_posix.cc src/pal/notify_posix.cc src/pal/clock_posix.cc src/pal/rt_posix.cc -pthread -o build/app/robot_app
//   ./build/app/robot_app
// clang-format on
//
// 构建细节、完整输出与逐模块讲解见 examples/robot_app.md。

#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/e2e.h"
#include "keel/executor.h"
#include "keel/health.h"
#include "keel/metrics.h"
#include "keel/param.h"
#include "keel/runtime.h"
#include "keel/scheduler.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------- 0. 时间与常量

constexpr double kRunSeconds = 3.0;
constexpr double kGainChangeSeconds = 1.5;
constexpr double kRateChangeSeconds = 1.9;
constexpr double kFaultSeconds = 2.5;
constexpr int kFaultStallMs = 300;

constexpr double kSensorRateHz = 100.0;
constexpr double kPerceptionRateHz = 50.0;
constexpr double kControlRateHz = 100.0;

// 感知 50 Hz（20 ms 一拍）：80 ms 没心跳 = 连续 4 拍没干活，算超期。
// 控制 100 Hz 的 Check 每 10 ms 推进一次状态机，连续 3 个超期窗口升级 kFatal。
constexpr uint64_t kWatchdogTimeoutNs = 80ull * 1000 * 1000;
constexpr uint32_t kWatchdogFatalAfter = 3;
constexpr size_t kPerceptionHealth = 0;

// 控制目标：保持 2 m 的跟车距离。
constexpr double kTargetRange = 2.0;

// 通道租约：感知会故意卡死 300 ms，比默认的 200 ms 长。租约必须长于故障窗口，
// 否则写者会把还在恢复中的读者当死读者驱逐，故障恢复就变成"读到被覆盖的槽位"。
constexpr uint64_t kLeaseTimeoutNs = 1ull * 1000 * 1000 * 1000;

uint64_t NsNow() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(keel::Clock::now().time_since_epoch())
            .count());
}

uint64_t NsBetween(keel::Clock::time_point from, keel::Clock::time_point to) {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(to - from).count());
}

double SecondsBetween(keel::Clock::time_point from, keel::Clock::time_point to) {
    return std::chrono::duration<double>(to - from).count();
}

unsigned long long U(uint64_t value) {
    return static_cast<unsigned long long>(value);
}

/// 一行日志：行首是相对启动的毫秒数。
///
/// 加锁不是为了性能（每秒十几行），而是保证三条组件线程的输出不会互相插进对方
/// 的行里——报告要能直接贴进文档。
class Log {
public:
    explicit Log(keel::Clock::time_point start) : start_(start) {}

    /// 打一行，时间戳取当前时刻。
    void Line(const char* format, ...) const {
        va_list args;
        va_start(args, format);
        Write(keel::Clock::now(), format, args);
        va_end(args);
    }

    /// 打一行，时间戳由调用方给：看门狗事件由主线程代打，用发生时刻才对得上历史。
    void LineAt(keel::Clock::time_point at, const char* format, ...) const {
        va_list args;
        va_start(args, format);
        Write(at, format, args);
        va_end(args);
    }

private:
    void Write(keel::Clock::time_point at, const char* format, va_list args) const {
        const long long ms = static_cast<long long>(SecondsBetween(start_, at) * 1000.0);
        std::lock_guard<std::mutex> lock(mutex_);
        std::printf("[%5lld ms] ", ms);
        std::vprintf(format, args);
        std::printf("\n");
    }

    mutable std::mutex mutex_;
    keel::Clock::time_point start_;
};

const char* StateLabel(keel::HealthState state) {
    switch (state) {
        case keel::HealthState::kOk:
            return "kOk";
        case keel::HealthState::kDegraded:
            return "kDegraded";
        case keel::HealthState::kFatal:
            return "kFatal";
    }
    return "unknown";
}

// ---------------------------------------------------------------- 1. 消息

// 三条通道的载荷结构都是定长、可平凡复制的：共享内存里放的就是这些字节。
// 收到的字节先过 E2E Checker，再 memcpy 成结构体——不做结构体覆盖写。

/// 传感器输出：一帧扫描。24 B。
struct ScanFrame {
    uint64_t stamp_ns = 0;  // 采集时刻
    uint64_t frame_id = 0;  // 采集序号（也是 E2E 的 seq）
    uint32_t points = 0;    // 本帧点数（模拟）
    float energy = 0.0f;    // 回波能量，感知拿它和阈值比较
};
static_assert(sizeof(ScanFrame) == 24, "扫描帧必须是 24 B：通道布局按它算");

/// 感知输出：一次检测结果。24 B。
struct ObjectsFrame {
    uint64_t stamp_ns = 0;       // 对应 scan 的采集时刻（不是感知的处理时刻）
    uint64_t scan_frame_id = 0;  // 对应 scan 的帧号
    uint32_t count = 0;          // 检出目标数
    float nearest_range = 0.0f;  // 最近目标距离（米）
};
static_assert(sizeof(ObjectsFrame) == 24, "目标帧必须是 24 B：通道布局按它算");

/// 控制输出：一条指令。32 B。
struct CmdFrame {
    uint64_t stamp_ns = 0;
    double gain = 0.0;           // 生成本条指令用的增益（来自参数快照）
    double command = 0.0;        // 指令值
    uint64_t param_version = 0;  // 与 gain 同属一个已提交版本
};
static_assert(sizeof(CmdFrame) == 32, "指令帧必须是 32 B：通道布局按它算");

// E2E 的 data_id：接收侧用它检出"这帧不属于本通道"（伪装/串线）。
constexpr uint16_t kScanDataId = 0x0101;
constexpr uint16_t kObjectsDataId = 0x0102;
constexpr uint16_t kCmdDataId = 0x0103;

// 通道槽位大小 = E2E 头 + 载荷。发送侧 Seal 的产出必须放得进一个槽位。
constexpr size_t kScanFrameBytes = keel::e2e::kHeaderSize + sizeof(ScanFrame);
constexpr size_t kObjectsFrameBytes = keel::e2e::kHeaderSize + sizeof(ObjectsFrame);
constexpr size_t kCmdFrameBytes = keel::e2e::kHeaderSize + sizeof(CmdFrame);

// ---------------------------------------------------------------- 2. 通道

/// 一条通道的完整描述。
///
/// 数据面的 Publisher 和 Subscriber 各自都要一份 ChannelOptions，而"布局参数
/// 抄错一个字节就打开失败"是这套 API 的日常坑。示例把参数收在一个地方，
/// 两端都从它派生——库本身没有提供这种共享描述，见 robot_app.md 的接口吐槽。
struct ChannelDef {
    const char* name;
    size_t payload_bytes;
    size_t depth;
    size_t max_subscribers;
    keel::Delivery delivery;
    uint64_t lease_timeout_ns;

    keel::ChannelOptions Options() const {
        keel::ChannelOptions options;
        options.name = name;
        options.payload_bytes = payload_bytes;
        options.depth = depth;
        options.max_subscribers = max_subscribers;
        options.delivery = delivery;
        options.lease_timeout_ns = lease_timeout_ns;
        return options;
    }
};

// 深度按"要吸收多长的下游停顿"选：
//   scan    64 槽 × 10 ms = 640 ms，覆盖感知 300 ms 卡死并留一倍余量；
//   objects 16 槽 × 20 ms = 320 ms，控制 100 Hz 每拍都排空，够用；
//   cmd      8 槽，没有订阅者，深度只是形式。
constexpr ChannelDef kScanChannel{"keel.example.robot.scan", kScanFrameBytes, 64, 4,
                                  keel::Delivery::kQueue,    kLeaseTimeoutNs};
constexpr ChannelDef kObjectsChannel{"keel.example.robot.objects", kObjectsFrameBytes, 16, 4,
                                     keel::Delivery::kQueue,       kLeaseTimeoutNs};
constexpr ChannelDef kCmdChannel{"keel.example.robot.cmd", kCmdFrameBytes, 8, 4,
                                 keel::Delivery::kLatest,  kLeaseTimeoutNs};

// ---------------------------------------------------------------- 3. E2E 统计

/// 接收侧的 E2E 判定计数。Checker 每帧给一个 Verdict，这里只负责分类累加。
struct E2eStats {
    uint64_t ok = 0;
    uint64_t lost = 0;
    uint64_t duplicate = 0;
    uint64_t bad_crc = 0;
    uint64_t bad_data_id = 0;
    uint64_t reordered = 0;
    uint64_t truncated = 0;
    uint64_t size_mismatch = 0;  // 校验通过，但载荷长度和本地结构体对不上

    void Add(keel::e2e::Verdict verdict) {
        switch (verdict) {
            case keel::e2e::Verdict::kOk:
                ++ok;
                break;
            case keel::e2e::Verdict::kLost:
                ++lost;
                break;
            case keel::e2e::Verdict::kDuplicate:
                ++duplicate;
                break;
            case keel::e2e::Verdict::kBadCrc:
                ++bad_crc;
                break;
            case keel::e2e::Verdict::kBadDataId:
                ++bad_data_id;
                break;
            case keel::e2e::Verdict::kReordered:
                ++reordered;
                break;
            case keel::e2e::Verdict::kTruncated:
                ++truncated;
                break;
        }
    }

    void AddSizeMismatch() { ++size_mismatch; }

    /// 校验层"不可接受"的帧：CRC/身份/长度/顺序倒退。
    /// （kLost 的载荷是可用的，但它的存在本身就是一次丢失，单独计数。）
    uint64_t rejected() const { return bad_crc + bad_data_id + reordered + truncated; }

    bool clean() const {
        return lost == 0 && duplicate == 0 && rejected() == 0 && size_mismatch == 0;
    }
};

void PrintE2e(const char* link, const E2eStats& stats) {
    std::printf(
        "  %-8s ok=%llu lost=%llu duplicate=%llu | bad_crc=%llu bad_data_id=%llu "
        "reordered=%llu truncated=%llu size_mismatch=%llu\n",
        link, U(stats.ok), U(stats.lost), U(stats.duplicate), U(stats.bad_crc),
        U(stats.bad_data_id), U(stats.reordered), U(stats.truncated), U(stats.size_mismatch));
}

/// 打印直方图的 p50/p99。Histogram::Quantile 返回的是桶上界（最多高估 6.25%），
/// 所以这里写 "≈"，不假装它是实测分位数。
void PrintHistogram(const char* name, const keel::Histogram& histogram) {
    const keel::Histogram::Snapshot snapshot = histogram.Take();
    std::printf("  %-22s count=%-5llu p50≈%7.1f us  p99≈%7.1f us  max=%.1f us\n", name,
                U(snapshot.count), static_cast<double>(snapshot.Quantile(0.50)) / 1000.0,
                static_cast<double>(snapshot.Quantile(0.99)) / 1000.0,
                static_cast<double>(snapshot.max) / 1000.0);
}

// ---------------------------------------------------------------- 4. 看门狗历史

struct HealthEvent {
    keel::Clock::time_point at;
    keel::HealthState from;
    keel::HealthState to;
    uint64_t missed_windows;
    uint64_t beats;
};

/// Watchdog 的状态变化回调：只记录，不打印。
///
/// health.h 明确要求回调"运行在 Check() 所在线程，必须短小且不得阻塞"。
/// printf 在输出被重定向/管道占满时能阻塞几毫秒，而它恰好跑在控制线程里，
/// 会直接变成控制周期抖动。所以回调只入队（预分配、不扩容），打印交给主线程
/// 的 Flush()——事件时间戳仍是回调时刻，不受唤醒延迟影响。
class HealthMonitor {
public:
    HealthMonitor() { events_.reserve(kMaxEvents); }

    void OnChange(const keel::HealthRecord& record) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (events_.size() >= kMaxEvents) {
            ++dropped_;
            return;
        }
        events_.push_back(HealthEvent{keel::Clock::now(), previous_, record.state,
                                      record.missed_windows, record.beats});
        previous_ = record.state;
    }

    /// 主线程调用：打印还没打印过的事件。事件按发生顺序输出。
    void Flush(const Log& log) {
        std::vector<HealthEvent> pending;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            pending.assign(events_.begin() + static_cast<std::ptrdiff_t>(printed_), events_.end());
            printed_ = events_.size();
        }
        for (const HealthEvent& event : pending) {
            log.LineAt(event.at,
                       "watchdog: perception %s -> %s（累计超期窗口 %llu，累计心跳 %llu）",
                       StateLabel(event.from), StateLabel(event.to), U(event.missed_windows),
                       U(event.beats));
        }
    }

    /// 只允许在 scheduler.Stop() 之后调用（此时回调线程已经退出）。
    const std::vector<HealthEvent>& events() const { return events_; }

    uint64_t dropped() const { return dropped_; }

private:
    static constexpr size_t kMaxEvents = 16;

    std::mutex mutex_;
    std::vector<HealthEvent> events_;
    size_t printed_ = 0;
    uint64_t dropped_ = 0;
    keel::HealthState previous_ = keel::HealthState::kOk;
};

/// 主线程在时间线上等待，顺便把看门狗事件打出来。
///
/// 这正是非实时线程该干的活：实时侧（组件线程）只记录，I/O 放在这里。
/// 5 ms 的轮询粒度足够让事件"实时"出现，又不会让主线程频繁醒来去和
/// 固定节拍线程抢核。sleep 的实际粒度受调度器影响，时间线动作可能有几毫秒
/// 误差；报告里印的是实际发生时刻，不是标称时刻。
void PumpUntil(keel::Clock::time_point start, double seconds, HealthMonitor& monitor,
               const Log& log) {
    const auto deadline = start + std::chrono::duration_cast<keel::Clock::duration>(
                                      std::chrono::duration<double>(seconds));
    for (;;) {
        monitor.Flush(log);
        const auto now = keel::Clock::now();
        if (now >= deadline) {
            return;
        }
        if (deadline - now > std::chrono::milliseconds(5)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
}

// ---------------------------------------------------------------- 5. 故障注入

/// 故障注入开关：主线程置位，感知组件在自己的下一拍执行"卡死 300 ms"。
///
/// 这不是组件间的数据通路（数据一律走通道），只是示例用来制造一次可控故障的
/// 把柄。用原子量是因为它跨线程，且必须无锁——和参数一样，控制面不能卡住实时线程。
struct FaultPlan {
    std::atomic<bool> stall_armed{false};
    std::atomic<uint64_t> stall_ns{0};
};

// ---------------------------------------------------------------- 6. 组件

/// 传感器（100 Hz）：采集 → E2E Seal → 发布。
class Sensor final : public keel::Component {
public:
    Sensor(const Log& log, keel::ParamSet& params, keel::Counter& publish_rejects,
           keel::Histogram& publish_ns)
        : log_(log), params_(params), publish_rejects_(publish_rejects), publish_ns_(publish_ns) {}

    bool Configure(keel::ComponentContext& ctx) override {
        publisher_ = ctx.Publish(kScanChannel.name);
        return publisher_ != nullptr;
    }

    bool Step() override {
        ++steps_;

        // 参数：发布分频。每拍读一次，控制面一提交，下一拍就换频率——这就是"热调"。
        // Get() 是参数系统的无锁快照读，实时线程不会因为主线程提交事务而阻塞。
        const double divisor_value = params_.Get("sensor.publish_divisor", 1.0);
        const uint64_t divisor = divisor_value >= 1.0 ? static_cast<uint64_t>(divisor_value) : 1;
        if (!divisor_seen_ || divisor != divisor_) {
            if (divisor_seen_) {
                log_.Line(
                    "sensor : 参数已生效，版本号 %llu：publish_divisor %llu -> %llu"
                    "（发布频率 %.0f -> %.0f Hz）",
                    U(params_.version()), U(divisor_), U(divisor),
                    kSensorRateHz / static_cast<double>(divisor_),
                    kSensorRateHz / static_cast<double>(divisor));
            }
            divisor_ = divisor;
            divisor_seen_ = true;
        }
        if (steps_ % divisor_ != 0) {
            return true;
        }

        // 模拟一帧扫描：能量随帧号在 [0.4, 1.0) 摆动，感知的阈值 0.55 会筛掉一部分。
        ScanFrame scan;
        scan.stamp_ns = NsNow();
        scan.frame_id = next_frame_;
        scan.points = 64u + static_cast<uint32_t>(next_frame_ % 64);
        scan.energy = 0.4f + 0.6f * static_cast<float>(next_frame_ % 7) / 7.0f;

        uint8_t buffer[kScanFrameBytes];
        const keel::Clock::time_point started = keel::Clock::now();
        // E2E Seal：12 B 头（CRC-32C + 序号 + data_id + 长度）在这里生成。
        // 通道只搬字节，完整性由这一层负责——收侧 Checker 才能报丢失/重复/损坏。
        const size_t sealed = keel::e2e::Seal(buffer, sizeof(buffer), &scan, sizeof(scan),
                                              kScanDataId, static_cast<uint32_t>(next_frame_));
        if (sealed == 0) {
            ++publish_errors_;
            return true;
        }
        // PublishEx 而不是 Publish：环满（kFull）和载荷超限（kPayloadTooLarge）对生产者
        // 是两件事——前者该退让重试，后者是代码/布局 bug，必须分开看。
        const keel::dp::PublishStatus status =
            publisher_ != nullptr ? publisher_->PublishEx(buffer, sealed)
                                  : keel::dp::PublishStatus::kNotInitialized;
        // 指标：一次发布（Seal + 进环）的耗时直方图。它同时覆盖了 E2E 的 CRC 成本和环的拷贝成本。
        publish_ns_.Record(NsBetween(started, keel::Clock::now()));
        if (status != keel::dp::PublishStatus::kOk) {
            if (status == keel::dp::PublishStatus::kFull) {
                // kQueue 语义下的背压：本帧没进环，序号不推进，下一拍原样重发。
                // 因此 E2E 不会把"被拒的帧"记成丢失（它从未发送过）。
                publish_rejects_.Add();
            } else {
                ++publish_errors_;
            }
            return true;
        }
        ++next_frame_;
        return true;
    }

    uint64_t steps() const { return steps_; }
    uint64_t published() const { return next_frame_; }
    uint64_t publish_errors() const { return publish_errors_; }
    size_t subscribers() const { return publisher_ != nullptr ? publisher_->subscribers() : 0; }

private:
    const Log& log_;
    keel::ParamSet& params_;
    keel::Counter& publish_rejects_;
    keel::Histogram& publish_ns_;
    keel::Publisher* publisher_ = nullptr;
    uint64_t steps_ = 0;
    uint64_t next_frame_ = 0;
    uint64_t divisor_ = 1;
    uint64_t publish_errors_ = 0;
    bool divisor_seen_ = false;
};

/// 感知（50 Hz）：校验 scan → 检测 → 发布 objects，并给看门狗打心跳。
class Perception final : public keel::Component {
public:
    Perception(const Log& log, keel::ParamSet& params, keel::Counter& detections,
               keel::Watchdog& watchdog, FaultPlan& fault)
        : log_(log),
          params_(params),
          detections_(detections),
          watchdog_(watchdog),
          fault_(fault),
          scan_checker_(kScanDataId, 0) {}

    bool Configure(keel::ComponentContext& ctx) override {
        input_ = ctx.Subscribe(kScanChannel.name);
        output_ = ctx.Publish(kObjectsChannel.name);
        return input_ != nullptr && output_ != nullptr;
    }

    bool Step() override {
        ++steps_;

        // 故障注入：只在这一拍卡死。睡眠期间本线程不 Beat、不产出——这正是看门狗
        // 要抓的"组件卡住"。它模拟的是算法内部死循环/等锁，不是数据面丢失。
        bool recovered = false;
        if (fault_.stall_armed.exchange(false, std::memory_order_acq_rel)) {
            log_.Line("perception: [故障注入] 本拍卡死 %d ms：不心跳、不产出（scan 队列开始积压）",
                      kFaultStallMs);
            const keel::Clock::time_point stall_started = keel::Clock::now();
            std::this_thread::sleep_for(std::chrono::milliseconds(kFaultStallMs));
            fault_.stall_ns.store(NsBetween(stall_started, keel::Clock::now()),
                                  std::memory_order_relaxed);
            recovered = true;
        }

        // 健康：被监控方每拍打心跳。看门狗的契约是"被监控方 Beat、监控方 Check"，
        // 心跳必须由真正干活的那条线程打，否则它监控不到卡死（见 robot_app.md）。
        // 注意顺序：先恢复心跳再打印——printf 可能阻塞，不能算进心跳间隔里。
        watchdog_.Beat(kPerceptionHealth);
        if (recovered) {
            log_.Line("perception: [故障恢复] 卡死结束（实测 %.1f ms），心跳已恢复，开始排空积压",
                      static_cast<double>(fault_.stall_ns.load(std::memory_order_relaxed)) / 1e6);
        }

        // 参数：检测阈值。单值读，无锁；阈值只影响本组件，不涉及跨字段一致性。
        const double threshold = params_.Get("perception.threshold", 0.55);

        uint64_t drained = 0;
        bool have_objects = false;
        ObjectsFrame objects;
        for (;;) {
            uint8_t buffer[kScanFrameBytes];
            const keel::dp::ReadStatus status =
                input_ != nullptr ? input_->Read(buffer, sizeof(buffer))
                                  : keel::dp::ReadStatus::kNotInitialized;
            if (status == keel::dp::ReadStatus::kEmpty) {
                break;  // 输入抽干了，这一拍没有新扫描（50 Hz 消费者对 100 Hz 生产者时正常）
            }
            if (status != keel::dp::ReadStatus::kOk) {
                // kQueue 通道上不该出现 kTorn；真出现说明有读者绕过了水位检查，
                // 记下来、不重试（这一帧已经不可信）。
                ++read_errors_;
                break;
            }

            // E2E Checker：先证明这帧是"本通道的、完整的、按序的"，再消费它。
            // 判定顺序是 data_id → CRC → 序号，所以损坏帧不会推进序号状态机。
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const keel::e2e::Verdict verdict =
                scan_checker_.Verify(buffer, sizeof(buffer), &payload, &payload_len);
            e2e_.Add(verdict);
            if (verdict != keel::e2e::Verdict::kOk && verdict != keel::e2e::Verdict::kLost) {
                continue;  // CRC/身份/长度不对：不消费这份数据
            }
            if (payload_len != sizeof(ScanFrame)) {
                e2e_.AddSizeMismatch();
                continue;
            }
            ScanFrame scan;
            std::memcpy(&scan, payload, sizeof(scan));
            ++verified_scans_;
            ++drained;

            // 检测：能量过阈值就算检出 1~3 个目标。Counter 只有一次原子加，热路径不分配。
            const uint32_t detected =
                scan.energy >= threshold ? 1u + static_cast<uint32_t>(scan.frame_id % 3) : 0u;
            detections_.Add(detected);

            // 一次 Step 可能排空多帧（故障恢复后积压 30 帧），但只把最新一帧的结果
            // 发布给下游：感知的输出是"当前世界状态"，不是逐帧回放。
            objects = ObjectsFrame{};
            objects.stamp_ns = scan.stamp_ns;
            objects.scan_frame_id = scan.frame_id;
            objects.count = detected;
            objects.nearest_range = 1.0f + 0.25f * static_cast<float>(scan.frame_id % 5);
            have_objects = true;
        }

        if (drained > 4) {
            // 正常速率比（100 Hz 生产 / 50 Hz 消费）下每拍只看到 2 帧；
            // 明显更多说明上一拍被卡住了，这一拍在补账。
            log_.Line("perception: 一拍内排空 %llu 帧积压（逐帧过 E2E，下游只收最新结果）",
                      U(drained));
        }
        if (!have_objects) {
            return true;
        }

        ObjectsFrame frame = objects;
        uint8_t buffer[kObjectsFrameBytes];
        const size_t sealed = keel::e2e::Seal(buffer, sizeof(buffer), &frame, sizeof(frame),
                                              kObjectsDataId, objects_seq_);
        if (sealed == 0) {
            ++publish_errors_;
            return true;
        }
        const keel::dp::PublishStatus status =
            output_ != nullptr ? output_->PublishEx(buffer, sealed)
                               : keel::dp::PublishStatus::kNotInitialized;
        if (status != keel::dp::PublishStatus::kOk) {
            ++publish_errors_;
            return true;
        }
        ++objects_seq_;
        return true;
    }

    uint64_t steps() const { return steps_; }
    uint64_t verified_scans() const { return verified_scans_; }
    uint64_t objects() const { return objects_seq_; }
    uint64_t read_errors() const { return read_errors_; }
    uint64_t publish_errors() const { return publish_errors_; }
    const E2eStats& e2e() const { return e2e_; }

private:
    const Log& log_;
    keel::ParamSet& params_;
    keel::Counter& detections_;
    keel::Watchdog& watchdog_;
    FaultPlan& fault_;
    keel::Subscriber* input_ = nullptr;
    keel::Publisher* output_ = nullptr;
    keel::e2e::Checker scan_checker_;
    E2eStats e2e_;
    uint64_t steps_ = 0;
    uint64_t verified_scans_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t publish_errors_ = 0;
    uint32_t objects_seq_ = 0;
};

/// 控制（100 Hz）：校验 objects → 用参数里的增益算指令 → 发布 cmd，
/// 同时作为看门狗的监控方每拍 Check 一次。
class Control final : public keel::Component {
public:
    Control(const Log& log, keel::ParamSet& params, keel::Watchdog& watchdog,
            keel::Histogram& jitter_ns)
        : log_(log),
          params_(params),
          watchdog_(watchdog),
          jitter_ns_(jitter_ns),
          objects_checker_(kObjectsDataId, 0) {}

    bool Configure(keel::ComponentContext& ctx) override {
        input_ = ctx.Subscribe(kObjectsChannel.name);
        output_ = ctx.Publish(kCmdChannel.name);
        return input_ != nullptr && output_ != nullptr;
    }

    bool Step() override {
        ++steps_;

        // 健康：监控方每拍 Check 一次，这个 10 ms 就是看门狗的"监控窗口"。
        // 回调只在状态变化时触发，所以持续超期不会刷屏。
        watchdog_.Check();

        // 指标：控制周期抖动 = |实际间隔 - 10 ms|。固定节拍执行器的价值就是把这个数压住。
        const keel::Clock::time_point now = keel::Clock::now();
        if (have_last_step_) {
            const double actual_ns = static_cast<double>(NsBetween(last_step_, now));
            const double nominal_ns = 1e9 / kControlRateHz;
            jitter_ns_.Record(static_cast<uint64_t>(std::fabs(actual_ns - nominal_ns)));
        }
        last_step_ = now;
        have_last_step_ = true;

        // 参数：一次快照读。gain 和 version 必须来自同一个已提交版本，否则会出现
        // "用了新增益、却报旧版本号"的错配。快照只在这个作用域内钉住数据。
        double gain = 0.0;
        uint64_t version = 0;
        {
            const keel::ParamSet::Snapshot snapshot = params_.Read();
            gain = snapshot.Get("control.gain", 1.0);
            version = snapshot.version();
        }
        if (!gain_seen_) {
            applied_gain_ = gain;
            gain_seen_ = true;
        } else if (gain != applied_gain_) {
            // 热更新必须在下一拍就可见：这里比的是"本拍读到的值"，不是缓存的控制律状态。
            log_.Line("control: 参数已生效，版本号 %llu：增益 %.2f -> %.2f（本拍起使用新值）",
                      U(version), applied_gain_, gain);
            applied_gain_ = gain;
        }

        bool have_new_objects = false;
        ObjectsFrame objects;
        for (;;) {
            uint8_t buffer[kObjectsFrameBytes];
            const keel::dp::ReadStatus status =
                input_ != nullptr ? input_->Read(buffer, sizeof(buffer))
                                  : keel::dp::ReadStatus::kNotInitialized;
            if (status == keel::dp::ReadStatus::kEmpty) {
                break;
            }
            if (status != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                break;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const keel::e2e::Verdict verdict =
                objects_checker_.Verify(buffer, sizeof(buffer), &payload, &payload_len);
            e2e_.Add(verdict);
            if (verdict != keel::e2e::Verdict::kOk && verdict != keel::e2e::Verdict::kLost) {
                continue;
            }
            if (payload_len != sizeof(ObjectsFrame)) {
                e2e_.AddSizeMismatch();
                continue;
            }
            std::memcpy(&objects, payload, sizeof(objects));
            have_new_objects = true;
        }
        if (have_new_objects) {
            target_ = objects;
            have_target_ = true;
        } else {
            ++empty_cycles_;
        }

        // 控制律：P 控制，保持 kTargetRange 的跟车距离。
        // 感知 50 Hz、控制 100 Hz，所以有一半的拍没有新目标——"保持上一拍目标"
        // 是这里必须显式定义的语义，不能把空读当故障。
        const double range =
            have_target_ ? static_cast<double>(target_.nearest_range) : kTargetRange;
        const double command = gain * (kTargetRange - range);

        CmdFrame cmd;
        cmd.stamp_ns = NsNow();
        cmd.gain = gain;
        cmd.command = command;
        cmd.param_version = version;

        uint8_t buffer[kCmdFrameBytes];
        const size_t sealed =
            keel::e2e::Seal(buffer, sizeof(buffer), &cmd, sizeof(cmd), kCmdDataId, cmd_seq_);
        if (sealed == 0) {
            ++publish_errors_;
            return true;
        }
        // cmd 是 kLatest：指令只关心最新一条，允许覆盖慢读者。
        const keel::dp::PublishStatus status =
            output_ != nullptr ? output_->PublishEx(buffer, sealed)
                               : keel::dp::PublishStatus::kNotInitialized;
        if (status != keel::dp::PublishStatus::kOk) {
            ++publish_errors_;
            return true;
        }
        ++cmd_seq_;
        last_cmd_ = cmd;
        have_cmd_ = true;
        return true;
    }

    uint64_t steps() const { return steps_; }
    uint64_t empty_cycles() const { return empty_cycles_; }
    uint64_t commands() const { return cmd_seq_; }
    uint64_t read_errors() const { return read_errors_; }
    uint64_t publish_errors() const { return publish_errors_; }
    const E2eStats& e2e() const { return e2e_; }
    bool has_command() const { return have_cmd_; }
    const CmdFrame& last_command() const { return last_cmd_; }

private:
    const Log& log_;
    keel::ParamSet& params_;
    keel::Watchdog& watchdog_;
    keel::Histogram& jitter_ns_;
    keel::Subscriber* input_ = nullptr;
    keel::Publisher* output_ = nullptr;
    keel::e2e::Checker objects_checker_;
    E2eStats e2e_;
    keel::Clock::time_point last_step_;
    CmdFrame last_cmd_;
    uint64_t steps_ = 0;
    uint64_t empty_cycles_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t publish_errors_ = 0;
    uint32_t cmd_seq_ = 0;
    double applied_gain_ = 0.0;
    bool gain_seen_ = false;
    bool have_last_step_ = false;
    bool have_target_ = false;
    bool have_cmd_ = false;
    ObjectsFrame target_;
};

// ---------------------------------------------------------------- 7. 加载期校验

/// 把运行期的通道/组件描述映射成部署图的声明。
///
/// 这里是"同一份事实写两遍"最明显的地方：部署层不依赖数据面头文件，
/// 所以 ChannelSpec 和 ChannelOptions 是两套并行的结构、两套 Delivery 枚举。
/// 示例只能手工对应；typo 不会被编译器发现（见 robot_app.md）。
keel::deploy::GraphSpec MakeDeploymentGraph() {
    using keel::deploy::ChannelSpec;
    using keel::deploy::ComponentSpec;
    using keel::deploy::Delivery;

    auto channel = [](const ChannelDef& def, size_t subscribers, Delivery delivery) {
        ChannelSpec spec;
        spec.name = def.name;
        spec.payload_bytes = def.payload_bytes;
        spec.history = def.depth;
        spec.delivery = delivery;
        spec.subscribers = subscribers;
        spec.lease_timeout_ns = def.lease_timeout_ns;
        return spec;
    };

    auto component = [](const char* name, std::vector<std::string> inputs,
                        std::vector<std::string> outputs, double period_ms, double wcet_us) {
        ComponentSpec spec;
        spec.name = name;
        spec.process = "robot_app";
        spec.inputs = std::move(inputs);
        spec.outputs = std::move(outputs);
        spec.period_ms = period_ms;
        spec.wcet_us = wcet_us;
        return spec;
    };

    keel::deploy::GraphSpec graph;
    graph.channels = {
        channel(kScanChannel, 1, Delivery::kQueue),
        channel(kObjectsChannel, 1, Delivery::kQueue),
        // cmd 没有消费者（执行器不在本示例内）：加载期会因此给一条 W_CHANNEL_UNCONSUMED
        // 告警，正好演示"error 拒绝启动、warning 只提示"的处理方式。
        channel(kCmdChannel, 0, Delivery::kLatest),
    };
    graph.components = {
        component("sensor", {}, {kScanChannel.name}, 1000.0 / kSensorRateHz, 200.0),
        component("perception", {kScanChannel.name}, {kObjectsChannel.name},
                  1000.0 / kPerceptionRateHz, 400.0),
        component("control", {kObjectsChannel.name}, {kCmdChannel.name}, 1000.0 / kControlRateHz,
                  150.0),
    };
    return graph;
}

// ---------------------------------------------------------------- 8. E2E 自检

/// 先证明 Checker 真的会报警，再相信管线里它报的 0。
///
/// 热更新、看门狗这些"会自己恢复"的演示有个共同的坑：看不出报警是真工作
/// 还是根本没检查。这里用 4 个已知输入把判定钉死：正常、重放、跳号、单比特损坏。
bool E2eSelfTest(const Log& log) {
    ScanFrame payload;
    payload.stamp_ns = 1;
    payload.frame_id = 7;
    payload.points = 3;
    payload.energy = 0.5f;

    uint8_t frame[kScanFrameBytes];
    const size_t sealed =
        keel::e2e::Seal(frame, sizeof(frame), &payload, sizeof(payload), kScanDataId, 10);
    if (sealed != sizeof(frame)) {
        log.Line("E2E 自检：失败（Seal 返回 %llu）", U(sealed));
        return false;
    }

    keel::e2e::Checker checker(kScanDataId, 10);
    const uint8_t* body = nullptr;
    size_t body_len = 0;
    bool ok = checker.Verify(frame, sealed, &body, &body_len) == keel::e2e::Verdict::kOk &&
              body_len == sizeof(payload);
    // 同一帧再喂一次：序号重复。
    ok = ok && checker.Verify(frame, sealed, &body, &body_len) == keel::e2e::Verdict::kDuplicate;

    // 跳过 seq=11 直接给 12：丢失（载荷仍可用，但这帧会被计成 kLost）。
    uint8_t gap[kScanFrameBytes];
    keel::e2e::Seal(gap, sizeof(gap), &payload, sizeof(payload), kScanDataId, 12);
    ok = ok && checker.Verify(gap, sizeof(gap), &body, &body_len) == keel::e2e::Verdict::kLost;

    // 序号正确、载荷翻了一位：CRC 必须拦下它。
    uint8_t corrupt[kScanFrameBytes];
    std::memcpy(corrupt, gap, sizeof(corrupt));
    corrupt[keel::e2e::kHeaderSize] ^= 0x01;
    keel::e2e::Checker fresh(kScanDataId, 12);
    ok = ok &&
         fresh.Verify(corrupt, sizeof(corrupt), &body, &body_len) == keel::e2e::Verdict::kBadCrc;

    log.Line("E2E 自检：%s（kOk / kDuplicate / kLost / kBadCrc 四个判定都按预期给出）",
             ok ? "通过" : "失败");
    return ok;
}

struct ParamChange {
    uint64_t version;
    double at_seconds;
    std::string key;
    double from;
    double to;
};

}  // namespace

int main() {
    const keel::Clock::time_point start = keel::Clock::now();
    Log log(start);

    std::printf(
        "keel robot_app：sensor %.0f Hz -> perception %.0f Hz -> control %.0f Hz，跑 %.0f s\n",
        kSensorRateHz, kPerceptionRateHz, kControlRateHz, kRunSeconds);
    std::printf("  scan    : %-28s %2llu B/帧  depth=%-2llu kQueue\n", kScanChannel.name,
                U(kScanFrameBytes), U(kScanChannel.depth));
    std::printf("  objects : %-28s %2llu B/帧  depth=%-2llu kQueue\n", kObjectsChannel.name,
                U(kObjectsFrameBytes), U(kObjectsChannel.depth));
    std::printf("  cmd     : %-28s %2llu B/帧  depth=%-2llu kLatest\n", kCmdChannel.name,
                U(kCmdFrameBytes), U(kCmdChannel.depth));

    // ---- ① 控制面：参数集、指标注册表、看门狗 --------------------------------
    // 参数在启动时一次性声明；运行期只提交事务，不增删（ParamSet 的线程模型要求）。
    keel::ParamSet params("robot");
    params.Declare("sensor.publish_divisor", 1.0);
    params.Declare("perception.threshold", 0.55);
    params.Declare("control.gain", 1.0);

    // 指标注册也只在启动阶段做（Registry 注册会分配 map 节点），运行期只采集。
    keel::Registry metrics;
    keel::Counter& publish_rejects = metrics.Counter("sensor.publish_rejects");
    keel::Counter& detections = metrics.Counter("perception.detections");
    keel::Histogram& publish_ns = metrics.Histogram("sensor.publish_ns");
    keel::Histogram& control_jitter_ns = metrics.Histogram("control.jitter_ns");

    HealthMonitor monitor;
    // 只监控感知：它是本示例里唯一"可能卡住"的重计算阶段。
    keel::Watchdog watchdog(std::vector<std::string>{"perception"}, kWatchdogTimeoutNs,
                            kWatchdogFatalAfter);
    // 回调只在状态变化时触发（看门狗保证），不会把日志刷爆。
    watchdog.SetCallback(
        [&monitor](const keel::HealthRecord& record) { monitor.OnChange(record); });

    // ---- ② 加载期校验：图不通过就不建任何共享内存段 --------------------------
    const keel::deploy::GraphSpec graph = MakeDeploymentGraph();
    const std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(graph);
    std::printf("\n[加载期校验] %llu 条通道 / %llu 个组件\n",
                U(static_cast<uint64_t>(graph.channels.size())),
                U(static_cast<uint64_t>(graph.components.size())));
    if (!diagnostics.empty()) {
        std::printf("%s", keel::deploy::Format(diagnostics).c_str());
    }
    if (keel::deploy::HasError(diagnostics)) {
        log.Line("加载期校验失败：拒绝启动（error 级诊断不允许靠运行期兜底）");
        return 4;
    }
    log.Line("加载期校验通过（警告只是提示，不阻止启动）");

    const bool self_test_ok = E2eSelfTest(log);

    // ---- ③ 按部署图装配：Runtime 建段、绑端口、再起调度线程 ----------------------
    FaultPlan fault;
    Sensor* sensor_ptr = nullptr;
    Perception* perception_ptr = nullptr;
    Control* control_ptr = nullptr;
    keel::runtime::ComponentRegistry registry;
    registry.Register("sensor", [&](const keel::runtime::ComponentBuildInput&) {
        auto component = std::make_unique<Sensor>(log, params, publish_rejects, publish_ns);
        sensor_ptr = component.get();
        return component;
    });
    registry.Register("perception", [&](const keel::runtime::ComponentBuildInput&) {
        auto component =
            std::make_unique<Perception>(log, params, detections, watchdog, fault);
        perception_ptr = component.get();
        return component;
    });
    registry.Register("control", [&](const keel::runtime::ComponentBuildInput&) {
        auto component = std::make_unique<Control>(log, params, watchdog, control_jitter_ns);
        control_ptr = component.get();
        return component;
    });
    keel::runtime::RuntimeConfig runtime_config;
    runtime_config.graph = &graph;
    runtime_config.registry = &registry;
    std::unique_ptr<keel::runtime::Runtime> runtime;
    const keel::runtime::Problem assembled = keel::runtime::Runtime::Assemble(runtime_config, &runtime);
    if (!assembled.ok() || runtime == nullptr || sensor_ptr == nullptr || perception_ptr == nullptr ||
        control_ptr == nullptr) {
        log.Line("失败：Runtime 装配失败：%s", assembled.message.c_str());
        return 2;
    }
    log.Line("通道就绪：scan 订阅者=%llu（Runtime 建段、组件 Configure 取端口）",
             U(sensor_ptr->subscribers()));
    if (!runtime->Start().ok()) {
        log.Line("失败：调度器启动失败");
        return 5;
    }
    log.Line("调度器已启动：3 条线程各按自己的频率跑（不绑核，交给 OS 调度）");

    // ---- ⑤ 时间线 ------------------------------------------------------------
    // 1.5 s：控制增益热更新。事务提交是控制面操作，实时线程只是无锁读到新版本。
    PumpUntil(start, kGainChangeSeconds, monitor, log);
    std::vector<ParamChange> param_changes;
    bool param_failed = false;
    {
        const double before = params.Get("control.gain", 1.0);
        keel::ParamSet::Transaction transaction = params.Begin();
        transaction.Set("control.gain", 1.5);
        // Commit 是整组生效：任一字段非法就一个都不改。这里只有一个字段，
        // 但控制面拿到的语义和十个字段时完全一样。
        if (!transaction.Commit()) {
            log.Line("main  : 参数事务失败：%s", transaction.error().c_str());
            param_failed = true;
        } else {
            const uint64_t version = params.version();
            param_changes.push_back(ParamChange{version, SecondsBetween(start, keel::Clock::now()),
                                                "control.gain", before, 1.5});
            log.Line("main  : 提交参数事务 control.gain %.2f -> %.2f，版本 %llu", before, 1.5,
                     U(version));
        }
    }

    // 1.9 s：改传感器发布频率。同一个参数集、同一个事务接口，组件各自读自己关心的键。
    PumpUntil(start, kRateChangeSeconds, monitor, log);
    {
        const double before = params.Get("sensor.publish_divisor", 1.0);
        keel::ParamSet::Transaction transaction = params.Begin();
        transaction.Set("sensor.publish_divisor", 2.0);
        if (!transaction.Commit()) {
            log.Line("main  : 参数事务失败：%s", transaction.error().c_str());
            param_failed = true;
        } else {
            const uint64_t version = params.version();
            param_changes.push_back(ParamChange{version, SecondsBetween(start, keel::Clock::now()),
                                                "sensor.publish_divisor", before, 2.0});
            log.Line(
                "main  : 提交参数事务 sensor.publish_divisor %.0f -> %.0f，版本 %llu"
                "（100 Hz -> 50 Hz）",
                before, 2.0, U(version));
        }
    }

    // 2.5 s：注入故障。感知在自己的下一拍卡死 300 ms，期间没有 Beat。
    PumpUntil(start, kFaultSeconds, monitor, log);
    log.Line(
        "main  : 注入故障：感知下一拍卡死 %d ms（看门狗 timeout=%.0f ms，连续 %llu 次"
        "超期升级 kFatal）",
        kFaultStallMs, static_cast<double>(kWatchdogTimeoutNs) / 1e6, U(kWatchdogFatalAfter));
    fault.stall_armed.store(true, std::memory_order_release);

    // 3.0 s：停车。Stop() 会 join 三条线程，之后所有计数都可以无锁直接读。
    PumpUntil(start, kRunSeconds, monitor, log);
    log.Line("main  : 运行结束，停止调度器");
    runtime->Stop();
    const double wall_seconds = SecondsBetween(start, keel::Clock::now());

    // ---- ⑥ 报告 --------------------------------------------------------------
    std::printf("\n================ 运行报告（%.3f s） ================\n", wall_seconds);

    std::printf("\n[1] 组件步数（Runtime::Stats）\n");
    for (const keel::Scheduler::Stats& stat : runtime->Stats()) {
        std::printf("  %-12s steps=%llu overruns=%llu\n", stat.name.c_str(), U(stat.steps),
                    U(stat.overruns));
    }

    std::printf("\n[2] 每组件细节\n");
    std::printf("  sensor    : 采集/发布=%llu  订阅者=%llu  发布失败=%llu  队列满被拒=%llu\n",
                U(sensor_ptr->published()), U(sensor_ptr->subscribers()),
                U(sensor_ptr->publish_errors()), U(publish_rejects.value()));
    std::printf(
        "  perception: 校验通过(scan)=%llu  objects 发布=%llu  读错误=%llu  发布失败=%llu\n",
        U(perception_ptr->verified_scans()), U(perception_ptr->objects()),
        U(perception_ptr->read_errors()), U(perception_ptr->publish_errors()));
    std::printf("  control   : cmd 发布=%llu  无新目标拍数=%llu  读错误=%llu  发布失败=%llu\n",
                U(control_ptr->commands()), U(control_ptr->empty_cycles()),
                U(control_ptr->read_errors()), U(control_ptr->publish_errors()));
    if (control_ptr->has_command()) {
        const CmdFrame& cmd = control_ptr->last_command();
        std::printf("  最后一条 cmd：gain=%.2f  command=%.2f  param_version=%llu\n", cmd.gain,
                    cmd.command, U(cmd.param_version));
    }

    std::printf("\n[3] E2E 校验（ok=通过 / lost=丢失 / duplicate=重复）\n");
    PrintE2e("scan", perception_ptr->e2e());
    PrintE2e("objects", control_ptr->e2e());
    std::printf("  cmd      发送侧没有订阅者，没有 Checker；已 Seal 并发布 %llu 条\n",
                U(control_ptr->commands()));
    // 停机那一瞬间环里可能还有一帧没被读走：它没有丢，只是没人消费了。
    // 所以"已校验"允许比"已发布"少 1，不算丢失。
    const uint64_t scan_checked = perception_ptr->e2e().ok + perception_ptr->e2e().lost;
    const uint64_t objects_checked = control_ptr->e2e().ok + control_ptr->e2e().lost;
    std::printf(
        "  序号对账：scan 发布=%llu 已校验=%llu（在途 %llu 帧）；"
        "objects 发布=%llu 已校验=%llu（在途 %llu 帧）\n",
        U(sensor_ptr->published()), U(scan_checked), U(sensor_ptr->published() - scan_checked),
        U(perception_ptr->objects()), U(objects_checked),
        U(perception_ptr->objects() - objects_checked));

    std::printf("\n[4] 指标（keel::Registry）\n");
    PrintHistogram("sensor.publish_ns", publish_ns);
    PrintHistogram("control.jitter_ns", control_jitter_ns);
    std::printf("  counters: perception.detections=%llu  sensor.publish_rejects=%llu\n",
                U(detections.value()), U(publish_rejects.value()));
    std::printf("  Registry::ToJson(): %s\n", metrics.ToJson().c_str());

    std::printf("\n[5] 看门狗（perception，timeout=%.0f ms，fatal_after=%llu）\n",
                static_cast<double>(kWatchdogTimeoutNs) / 1e6, U(kWatchdogFatalAfter));
    const keel::HealthRecord health = watchdog.record(kPerceptionHealth);
    std::printf("  最终状态=%s  心跳=%llu  超期窗口=%llu  最大心跳间隔=%.1f ms  实测卡死=%.1f ms\n",
                StateLabel(health.state), U(health.beats), U(health.missed_windows),
                static_cast<double>(health.max_gap_ns) / 1e6,
                static_cast<double>(fault.stall_ns.load(std::memory_order_relaxed)) / 1e6);
    std::printf("  状态历史：");
    if (monitor.events().empty()) {
        std::printf("（无状态变化）\n");
    } else {
        std::printf("\n");
        for (const HealthEvent& event : monitor.events()) {
            std::printf("    %6.3f s  %-10s -> %-10s（累计超期窗口 %llu）\n",
                        SecondsBetween(start, event.at), StateLabel(event.from),
                        StateLabel(event.to), U(event.missed_windows));
        }
        if (monitor.dropped() != 0) {
            std::printf("    （回调队列已满，丢弃 %llu 条事件）\n", U(monitor.dropped()));
        }
    }

    std::printf("\n[6] 参数版本历史\n");
    for (const ParamChange& change : param_changes) {
        std::printf("  v%llu @ %6.3f s  %-24s %.2f -> %.2f\n", U(change.version), change.at_seconds,
                    change.key.c_str(), change.from, change.to);
    }
    std::printf("  最终版本号=%llu（0 = 从未提交）\n", U(params.version()));

    // ---- ⑦ 判定 --------------------------------------------------------------
    // 逐条列出，失败时不需要去猜是哪一项。
    const bool e2e_clean = perception_ptr->e2e().clean() && control_ptr->e2e().clean();
    const bool health_ok = health.state == keel::HealthState::kOk;
    const std::vector<keel::Scheduler::Stats> stats = runtime->Stats();
    bool steps_ok = stats.size() == 3;
    for (const keel::Scheduler::Stats& stat : stats) {
        // 3 s 名义上是 300 / 150 / 300 拍；要求各 >= 100 只是"线程真的在跑"的下限。
        steps_ok = steps_ok && stat.steps >= 100;
    }
    const bool ok = e2e_clean && health_ok && steps_ok && self_test_ok && !param_failed;

    std::printf("\n[7] 判定\n");
    std::printf(
        "  E2E 丢失/重复：scan lost=%llu duplicate=%llu；objects lost=%llu duplicate=%llu"
        "（要求 0/0）\n",
        U(perception_ptr->e2e().lost), U(perception_ptr->e2e().duplicate),
        U(control_ptr->e2e().lost), U(control_ptr->e2e().duplicate));
    std::printf("  看门狗：最终 %s（要求 kOk，即故障后已恢复）\n", StateLabel(health.state));
    std::printf("  逐项：步数=%s  E2E=%s  E2E 自检=%s  参数提交=%s\n", steps_ok ? "OK" : "FAIL",
                e2e_clean ? "OK" : "FAIL", self_test_ok ? "OK" : "FAIL",
                param_failed ? "FAIL" : "OK");
    std::printf("  共享内存：3 条通道的段由 Publisher/Subscriber 持有，main 返回时析构回收\n");
    std::printf("\nRESULT: %s\n",
                ok ? "OK（E2E 无丢失/重复，看门狗已恢复）" : "FAILED（见上面逐项）");
    return ok ? 0 : 1;
}
