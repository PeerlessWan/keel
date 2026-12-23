// Keel LET（Logical Execution Time）执行器。
//
// 规格见 docs/07-leading-edge.md §2 与 docs/01-architecture.md §5.3（LET 输入的
// 历史深度校验）。本文件逐条落实 LET 的三条语义：
//
//     读：逻辑时刻 t 读"t 或之前最近的一帧"，并在本 tick 内**冻结**；
//     算：物理执行可以落在 [t, t+L] 的任意位置，中间结果不外泄；
//     写：Compute(t) 产出的输出在逻辑时刻 **t+L** 才对下游可见，
//         与 Compute 实际何时结束无关。
//
// 由此得到的性质：同一输入序列 + 同一张图 → 逐比特相同的输出序列，与 CPU
// 负载、线程调度、Compute 的实际耗时都无关。tests/let_test.cc 里的决定性
// 用例用"同一组件、注入 0~3L 随机执行延迟"来证明这一点，并另配一个
// immediate 语义的对照上下文证明这个测试确实抓得住不确定性。
//
// 实现要点：
//   - 输入快照：每个 tick 开始时把输入通道里的下一帧拷进内部缓冲（frozen），
//     Compute 期间只读这份拷贝。Compute 期间上游再写入的帧，本 tick 看不到。
//   - 输出门控：Compute 里 Emit() 只写"待生效槽"，执行器在逻辑时刻 t+L 才把它
//     交给 Publisher / 输出观察者。发布顺序按生效时刻，不按完成时刻。
//   - 逻辑时刻：每次 Run 从 0 起算，tick k 的逻辑时刻是 k × period。
//     输出的**生效时刻**严格记为 t+L，不随实际发布时刻漂移。
//   - tick 数由 duration 决定（ceil(duration / period)），超期不丢 tick：
//     落后就连续补齐。这样输出序列的长度也只由配置决定，而不由机器快慢决定
//     —— 这是决定性的一部分，不是实现细节。
//
// 输入通道的约定（与部署期校验一致）：
//   LET 输入必须是 kQueue 通道（docs/01 §5.3：kLatest 的 history 声明是假的，
//   部署期以 E_LET_DELIVERY_LATEST 拒绝），且 depth >= depth_min =
//   ceil(jitter_bound / source_period) + 1。本执行器按通道顺序每个 tick 消费
//   一帧（kQueue 不覆盖未消费帧，读者游标因此给出了确定的样本序列）。
//
// 时钟：默认 steady_clock。SetTimeBase(kTai) 读 CLOCK_TAI（由外部 linuxptp 驯服）。
// SetSimClock 用于回放。不自研 gPTP。消息头打开时按 t_capture 选最近样本。
//   - 一个 LetExecutor 仍只驱动一个组件。同一进程的多个 let 组件由 Runtime
//     收成一条逻辑时钟和一条线程。跨进程发布门控由 BindOutput 打开
//     ArmLogicalHold，到 t+L 再 ReleaseLogicalHold。跨帧反馈环允许，
//     同拍组合环仍拒绝。
//
// 线程模型：Run() 是同步阻塞的单线程循环（与 executor.h 的 Executor 同一定位）。
// 不得在 Compute 里重入 Run/SetComponent；输出观察者必须短小且不得阻塞。
//
// 本模块 header-only，依赖 channel.h / dp::Ring / pal::ShmSegment。

#pragma once

#include <chrono>
#include <ctime>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "keel/channel.h"
#include "keel/dp/ring.h"
#include "keel/executor.h"
#include "keel/pal/shm.h"

namespace keel {

/// 可注入的逻辑时钟。回放与测试用它，不读墙上时间。
class SimClock {
public:
    void Set(uint64_t ns) { now_ = ns; }
    void Advance(uint64_t ns) { now_ += ns; }
    uint64_t Now() const { return now_; }

private:
    uint64_t now_ = 0;
};

enum class TimeBase { kSteady, kTai, kSim };

enum class LetClockState { kSynced, kUncertain };

/// 不自研 gPTP。外部同步进程把状态写进来；不确定或 sync age 超限时 LET 拒发。
struct ClockMonitor {
    LetClockState state = LetClockState::kSynced;
    uint64_t sync_age_ns = 0;
    uint64_t max_sync_age_ns = 0;

    bool AllowPublish() const {
        if (state == LetClockState::kUncertain) {
            return false;
        }
        if (max_sync_age_ns != 0 && sync_age_ns > max_sync_age_ns) {
            return false;
        }
        return true;
    }
};

/// 组件眼里的 LET 运行时：只读冻结输入、写待生效输出。
///
/// 生命周期：Compute() 期间有效。Compute 外调用 Emit() 返回 false，读输入
/// 返回 nullptr / 0 / false。下标越界同样返回空值，不崩溃（诊断路径不该
/// 因为一个下标 bug 把进程带走）。
class LetContext {
public:
    virtual ~LetContext() = default;

    /// 已声明的输入个数。
    virtual size_t input_count() const = 0;

    /// 本 tick 是否有可用样本。取不到新帧时沿用上一帧（closest sample），
    /// 只有从未取到过样本才为 false。
    virtual bool InputValid(size_t index) const = 0;

    /// 冻结快照的字节指针，长度见 InputSize()。只在本 tick 的 Compute 内有意义。
    virtual const void* InputData(size_t index) const = 0;

    /// 冻结快照的字节数（即通道的 payload_bytes）。
    virtual size_t InputSize(size_t index) const = 0;

    /// 该快照在通道里的序号（诊断/测试用；无样本时为 0）。
    virtual uint64_t InputSeq(size_t index) const = 0;

    /// 写入本 tick 的输出（**不发布**）。同一 tick 内多次调用以最后一次为准。
    /// 返回 false：不在 Compute 内、data 为空、len 为 0、或超过输出容量。
    virtual bool Emit(const void* data, size_t len) = 0;

    /// 写入第 index 路输出。默认实现只接受 index == 0 并转给 Emit。
    virtual bool EmitAt(size_t index, const void* data, size_t len) {
        return index == 0 && Emit(data, len);
    }

    /// 本 tick 的逻辑时刻（相对本次 Run 起点，纳秒）。
    virtual uint64_t logical_time_ns() const = 0;
};

/// LET 组件基类。子类实现 Compute()。
///
/// 组件**不能**直接发布：读输入走 context()，写输出走 context()->Emit()。
/// 这两条限制正是 LET 的读冻结/写延迟能成立的前提。
class LetComponent {
public:
    virtual ~LetComponent() = default;

    /// 在逻辑时刻 logical_time_ns 处理**已冻结的**输入，写出输出（不直接发布）。
    /// 物理执行耗时可以超过 L——超期会被执行器计数，但不会中断输出。
    virtual void Compute(uint64_t logical_time_ns) = 0;

    /// 执行器在 Run 前注入上下文。用户代码只应读 context()，不应调用它；
    /// 公开是为了让测试能注入 immediate 语义的对照上下文（见 let_test.cc）。
    void set_context(LetContext* context) { context_ = context; }

    /// 本组件绑定的上下文；未绑定时为 nullptr。
    LetContext* context() const { return context_; }

private:
    LetContext* context_ = nullptr;
};

/// LET 执行器：驱动一个 LetComponent，保证逐比特确定性。
///
/// 用法：
///     LetExecutor::Config cfg;
///     cfg.name = "tracker";
///     cfg.rate_hz = 100.0;
///     cfg.latency_ns = 10'000'000;          // L = 10 ms
///     LetExecutor let(cfg);
///     let.AddInput(std::move(subscriber), 10'000'000, 0, &error);
///     let.SetComponent(std::make_unique<Tracker>());
///     let.SetOutputSink(...);                // 可选：观察生效的输出
///     if (!let.Run(std::chrono::milliseconds(500))) { ... }  // false = 有超期
class LetExecutor : public LetContext {
public:
    struct Config {
        std::string name;
        double rate_hz = 100.0;
        uint64_t latency_ns = 0;  // L：逻辑执行时间窗
    };

    struct Stats {
        uint64_t ticks = 0;
        uint64_t overruns = 0;          // Compute 耗时超过 L（L > 0 时才有意义）
        uint64_t input_misses = 0;      // 某个输入在该逻辑时刻取不到应有的输入
        uint64_t outputs_deferred = 0;  // 进入延迟生效门的输出数（= Emit 成功的 tick 数）
        uint64_t output_drops = 0;      // 输出通道发布失败（环满等）的次数
        uint64_t max_compute_ns = 0;    // 单次 Compute 最大耗时
        uint64_t total_compute_ns = 0;

        double mean_us() const {
            return ticks == 0u ? 0.0
                               : static_cast<double>(total_compute_ns) /
                                     static_cast<double>(ticks) / 1000.0;
        }
        double max_us() const { return static_cast<double>(max_compute_ns) / 1000.0; }
    };

    /// 输出生效观察者：在输出**生效**时调用（不是 Compute 结束时）。
    /// effective_time_ns 是逻辑生效时刻 t+L；data 指向执行器内部缓冲，
    /// 回调返回后失效，需要留存请自行拷贝。回调必须短小、不得阻塞。
    using OutputSink =
        std::function<void(uint64_t effective_time_ns, const void* data, size_t len)>;

    explicit LetExecutor(Config config) : config_(std::move(config)) {
        period_ns_ = PeriodNs(config_.rate_hz);
        valid_ = period_ns_ != 0;
    }

    LetExecutor(const LetExecutor&) = delete;
    LetExecutor& operator=(const LetExecutor&) = delete;

    const Config& config() const { return config_; }
    bool valid() const { return valid_; }
    uint64_t period_ns() const { return period_ns_; }
    size_t input_count() const override { return inputs_.size(); }

    /// 单个输入的声明快照（加载期诊断/部署报告用）。越界返回全零。
    struct InputInfo {
        std::string channel;
        uint64_t source_period_ns = 0;
        uint64_t jitter_bound_ns = 0;
        uint64_t depth_min = 0;
        size_t history = 0;    // 段头读出的实际 depth
        uint64_t samples = 0;  // 累计读到的帧数（每次 Run 清零）
    };

    InputInfo input_info(size_t index) const {
        if (index >= inputs_.size())
            return InputInfo{};
        const Input& input = inputs_[index];
        InputInfo info;
        info.channel = input.Sub()->name();
        info.source_period_ns = input.source_period_ns;
        info.jitter_bound_ns = input.jitter_bound_ns;
        info.depth_min = input.depth_min;
        info.history = input.history;
        info.samples = input.samples;
        return info;
    }

    /// 声明一个输入：从 sub 读，历史深度必须 >= depth_min。
    ///
    ///     depth_min = ceil(jitter_bound_ns / source_period_ns) + 1
    ///
    /// `depth` 从通道段头读实际布局（Subscriber 不暴露 depth）。深度不足时
    /// 返回 false 并在 error 里写清楚 history 与 depth_min 的具体数字——**拒绝
    /// 启动**，而不是跑到一半再发现"该读的那一帧已经被覆盖"。
    ///
    /// 失败时 sub 的所有权随入参一起销毁（调用方需要重开一个订阅者）；
    /// 成功时执行器接管。
    bool AddInput(std::unique_ptr<Subscriber> sub, uint64_t source_period_ns,
                  uint64_t jitter_bound_ns, std::string* error) {
        if (error != nullptr)
            error->clear();
        if (!sub || !sub->valid())
            return Fail(error, "AddInput: 订阅者无效");

        if (source_period_ns == 0u)
            return Fail(error, "AddInput: source_period_ns 不能为 0（depth_min 公式无定义）");

        size_t history = 0;
        if (!ReadChannelHistory(*sub, &history, error))
            return false;

        const uint64_t depth_min = DepthMin(source_period_ns, jitter_bound_ns);
        if (static_cast<uint64_t>(history) < depth_min) {
            std::string message = "input " + std::to_string(inputs_.size()) + " (channel \"" +
                                  sub->name() + "\"): history=" + std::to_string(history) +
                                  " < depth_min=" + std::to_string(depth_min);
            message += "（ceil(jitter_bound_ns=" + std::to_string(jitter_bound_ns) +
                       " / source_period_ns=" + std::to_string(source_period_ns) +
                       ") + 1）；拒绝启动";
            return Fail(error, std::move(message));
        }

        Input input;
        input.owned = std::move(sub);
        input.subscriber = input.owned.get();
        input.source_period_ns = source_period_ns;
        input.jitter_bound_ns = jitter_bound_ns;
        input.depth_min = depth_min;
        input.history = history;
        input.frozen.resize(input.subscriber->payload_bytes());
        inputs_.push_back(std::move(input));
        return true;
    }

    /// 绑定组件已经打开的订阅者。不接管所有权，订阅者必须比执行器活得久。
    bool BindInput(Subscriber* sub, uint64_t source_period_ns, uint64_t jitter_bound_ns,
                   std::string* error) {
        if (error != nullptr)
            error->clear();
        if (sub == nullptr || !sub->valid())
            return Fail(error, "BindInput: 订阅者无效");
        if (source_period_ns == 0u)
            return Fail(error, "BindInput: source_period_ns 不能为 0（depth_min 公式无定义）");
        size_t history = 0;
        if (!ReadChannelHistory(*sub, &history, error))
            return false;
        const uint64_t depth_min = DepthMin(source_period_ns, jitter_bound_ns);
        if (static_cast<uint64_t>(history) < depth_min) {
            return Fail(error, "BindInput: history 小于 depth_min");
        }
        Input input;
        input.subscriber = sub;
        input.source_period_ns = source_period_ns;
        input.jitter_bound_ns = jitter_bound_ns;
        input.depth_min = depth_min;
        input.history = history;
        input.frozen.resize(sub->payload_bytes());
        inputs_.push_back(std::move(input));
        return true;
    }

    bool BindOutput(Publisher* publisher, std::string* error) {
        if (error != nullptr)
            error->clear();
        if (publisher == nullptr || !publisher->valid())
            return Fail(error, "BindOutput: 发布者无效");
        publisher->ArmLogicalHold();
        bound_outputs_.push_back(publisher);
        return true;
    }

    void EnableComponentPorts(bool enable) { component_ports_ = enable; }

    /// 绑定组件（接管所有权）。重复调用会替换旧组件。
    void SetComponent(std::unique_ptr<LetComponent> component) {
        component_ = std::move(component);
        if (component_ != nullptr)
            component_->set_context(this);
    }

    /// 声明输出通道：Emit 的字节在生效时刻发布到 publisher。
    /// 不声明也能跑（输出只走 sink），用于测试/监控。
    bool SetOutput(std::unique_ptr<Publisher> publisher, std::string* error) {
        if (error != nullptr)
            error->clear();
        if (!publisher || !publisher->valid())
            return Fail(error, "SetOutput: 发布者无效");
        publisher->ArmLogicalHold();
        outputs_.clear();
        outputs_.push_back(std::move(publisher));
        return true;
    }

    bool AddOutput(std::unique_ptr<Publisher> publisher, std::string* error) {
        if (error != nullptr)
            error->clear();
        if (!publisher || !publisher->valid())
            return Fail(error, "AddOutput: 发布者无效");
        publisher->ArmLogicalHold();
        outputs_.push_back(std::move(publisher));
        return true;
    }

    /// 单步冻结并计算。输出只进待生效槽，不在这里发布。
    bool FreezeAndCompute(uint64_t logical_ns) {
        if (!valid_ || component_ == nullptr) {
            return false;
        }
        RunTick(logical_ns);
        return true;
    }

    void SetRunStart(uint64_t run_start_ns) { run_start_ns_ = run_start_ns; }

    void PublishReady(uint64_t now_ns) { PublishDue(now_ns); }

    void FlushReady() { FlushPending(); }

    /// 输出生效观察者。传 nullptr 关闭。
    void SetOutputSink(OutputSink sink) { sink_ = std::move(sink); }

    /// 跑 duration。返回 false 表示有超期（overrun）或配置非法。
    ///
    /// tick 数 = ceil(duration / period)；落后不丢 tick，连续补齐。Run 结束时
    /// 把仍在途的输出立即生效（否则最后 L 窗口内的输出会丢），它们的生效时刻
    /// 仍记为 t+L。
    ///
    /// 每次 Run 都从逻辑时刻 0、空统计、空冻结状态开始；但不回卷输入通道的
    /// 读者游标，重复 Run 会接着消费后面的帧（复现同一段输入请用新订阅者）。
    bool Run(std::chrono::milliseconds duration) {
        if (!valid_ || component_ == nullptr || duration.count() < 0)
            return false;

        ResetRunState();
        const uint64_t total_ns = static_cast<uint64_t>(duration.count()) * 1000000ull;
        const uint64_t total_ticks =
            total_ns / period_ns_ + (total_ns % period_ns_ != 0u ? 1u : 0u);

        run_start_ns_ = NowNs();
        uint64_t logical_ns = 0;
        for (uint64_t tick = 0; tick < total_ticks; ++tick) {
            const uint64_t tick_wall = run_start_ns_ + logical_ns;
            for (;;) {
                const uint64_t now = NowNs();
                PublishDue(now);
                if (now >= tick_wall)
                    break;

                // 等到"下一个 tick"与"下一条输出生效"中较早的那个：
                // 输出必须尽量在 t+L 翻转，而不是拖到下一个 tick。
                uint64_t wake = tick_wall;
                if (!pending_.empty()) {
                    const uint64_t due = run_start_ns_ + pending_.front().effective_ns;
                    if (due < wake)
                        wake = due;
                }
                WaitUntil(wake);
            }

            RunTick(logical_ns);
            logical_ns += period_ns_;
        }

        FlushPending();
        return stats_.overruns == 0;
    }

    /// 不睡觉的单步。logical_ns 是本拍逻辑时刻，带头的输入按 t_capture 选最近样本。
    bool StepAt(uint64_t logical_ns) {
        if (!valid_ || component_ == nullptr) {
            return false;
        }
        RunTick(logical_ns);
        const uint64_t now = sim_clock_ != nullptr ? sim_clock_->Now() : NowNs();
        PublishDue(now);
        return true;
    }

    void SetSimClock(const SimClock* clock) {
        sim_clock_ = clock;
        if (clock != nullptr) time_base_ = TimeBase::kSim;
    }

    void SetTimeBase(TimeBase base) { time_base_ = base; }
    uint64_t CurrentTimeNs() const { return NowNs(); }
    void SetClockMonitor(const ClockMonitor* monitor) { clock_monitor_ = monitor; }
    uint64_t refused_publishes() const { return refused_publishes_; }
    uint64_t last_capture_ns() const { return last_capture_ns_; }

    const Stats& stats() const { return stats_; }

    // ------------------------------------------------------------------ LetContext

    bool InputValid(size_t index) const override {
        return index < inputs_.size() && inputs_[index].valid;
    }

    const void* InputData(size_t index) const override {
        return InputValid(index) ? inputs_[index].frozen.data() : nullptr;
    }

    size_t InputSize(size_t index) const override {
        return InputValid(index) ? inputs_[index].frozen.size() : 0;
    }

    uint64_t InputSeq(size_t index) const override {
        return InputValid(index) ? inputs_[index].seq : 0u;
    }

    bool Emit(const void* data, size_t len) override { return EmitAt(0, data, len); }

    bool EmitAt(size_t index, const void* data, size_t len) override {
        if (!in_compute_ || data == nullptr || len == 0u)
            return false;
        if (len > kMaxOutputBytes)
            return false;
        if (index >= OutputCount() && OutputCount() != 0)
            return false;
        if (Publisher* out = OutputAt(index); out != nullptr && out->valid() &&
            len > out->payload_bytes())
            return false;
        if (emits_.size() <= index) {
            emits_.resize(index + 1);
        }
        const auto* bytes = static_cast<const uint8_t*>(data);
        emits_[index].assign(bytes, bytes + len);
        emitted_ = true;
        return true;
    }

    uint64_t logical_time_ns() const override { return logical_time_ns_; }

    // ------------------------------------------------------------------ 诊断

    void PrintStats(std::FILE* out = stdout) const {
        if (out == nullptr)
            out = stdout;
        std::fprintf(out, "%-16s %8s %8s %8s %10s %10s %10s\n", "let", "ticks", "overruns",
                     "misses", "deferred", "mean_us", "max_us");
        std::fprintf(out, "%-16s %8llu %8llu %8llu %10llu %10.2f %10.2f\n", config_.name.c_str(),
                     static_cast<unsigned long long>(stats_.ticks),
                     static_cast<unsigned long long>(stats_.overruns),
                     static_cast<unsigned long long>(stats_.input_misses),
                     static_cast<unsigned long long>(stats_.outputs_deferred), stats_.mean_us(),
                     stats_.max_us());
    }

private:
    struct Input {
        std::unique_ptr<Subscriber> owned;
        Subscriber* subscriber = nullptr;
        Subscriber* Sub() const { return subscriber; }
        uint64_t source_period_ns = 0;
        uint64_t jitter_bound_ns = 0;
        uint64_t depth_min = 0;  // 由公式推导，AddInput 时校验
        size_t history = 0;      // 段头读出的实际 depth
        std::vector<uint8_t> frozen;
        bool valid = false;  // 是否已有可用样本（一旦有，缺新帧时沿用）
        uint64_t seq = 0;
        uint64_t samples = 0;
        struct Held {
            uint64_t t_capture_ns = 0;
            std::vector<uint8_t> bytes;
        };
        std::deque<Held> window;
    };

    struct PendingOutput {
        uint64_t effective_ns = 0;  // 逻辑生效时刻（相对 Run 起点）
        size_t index = 0;
        std::vector<uint8_t> bytes;
    };

    static constexpr size_t kMaxOutputBytes = 1u << 20;  // 单条输出上限 1 MiB

    uint64_t NowNs() const {
        if (time_base_ == TimeBase::kSim && sim_clock_ != nullptr) {
            return sim_clock_->Now();
        }
        if (time_base_ == TimeBase::kTai) {
            timespec ts{};
            if (clock_gettime(CLOCK_TAI, &ts) == 0) {
                return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull +
                       static_cast<uint64_t>(ts.tv_nsec);
            }
            return 0;
        }
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    /// period 由 rate 推导。非法配置返回 0（Run 拒绝启动）。
    static uint64_t PeriodNs(double rate_hz) {
        if (!std::isfinite(rate_hz) || rate_hz <= 0.0)
            return 0;
        const double period_ns = 1e9 / rate_hz;
        if (!(period_ns >= 1.0))
            return 1;                          // 含 NaN / 超高频：至少 1 ns，避免原地踏步
        constexpr double kMaxPeriodNs = 1e15;  // ~11.5 天
        if (period_ns > kMaxPeriodNs)
            return static_cast<uint64_t>(kMaxPeriodNs);
        return static_cast<uint64_t>(period_ns);
    }

    /// depth_min = ceil(jitter_bound / source_period) + 1（docs/01 §5.3）。
    /// 先除后判余，避免 jitter_bound + source_period 溢出。
    static uint64_t DepthMin(uint64_t source_period_ns, uint64_t jitter_bound_ns) {
        const uint64_t frames = jitter_bound_ns / source_period_ns +
                                (jitter_bound_ns % source_period_ns != 0u ? 1u : 0u);
        if (frames == UINT64_MAX)
            return UINT64_MAX;
        return frames + 1u;
    }

    /// 从通道段头读出实际 history（即 Ring 的 slot_count）。
    ///
    /// Subscriber 不暴露 depth，而段头是布局的权威来源（跨进程也一样）。
    /// Ring::Inspect 只需要前 128 字节，所以这里映射一个段头大小的视图，
    /// 不去碰整个环。
    static bool ReadChannelHistory(const Subscriber& sub, size_t* history, std::string* error) {
        auto segment =
            pal::ShmSegment::Open(detail::SegmentName(sub.name()), dp::detail::kHeaderSize);
        if (!segment.has_value()) {
            return Fail(error, "通道 \"" + sub.name() + "\" 的共享内存段打不开，无法校验 history");
        }
        const dp::Ring::SegmentInfo info = dp::Ring::Inspect(segment->data(), segment->size());
        if (!info.valid) {
            return Fail(error, "通道 \"" + sub.name() + "\" 的段头无效，无法校验 history");
        }
        *history = info.slot_count;
        return true;
    }

    static bool Fail(std::string* error, std::string message) {
        if (error != nullptr)
            *error = std::move(message);
        return false;
    }

    void ResetRunState() {
        stats_ = Stats{};
        pending_.clear();
        emit_bytes_.clear();
        emits_.clear();
        emitted_ = false;
        in_compute_ = false;
        logical_time_ns_ = 0;
        for (Input& input : inputs_) {
            input.valid = false;
            input.seq = 0;
            input.samples = 0;
        }
    }

    /// tick 开始的输入快照：每个输入取下一帧，拷进 frozen。
    /// 取不到新帧时沿用上一帧（closest sample）；从未取到过才算 miss。
    void FreezeInputs(uint64_t logical_ns) {
        for (Input& input : inputs_) {
            if (input.subscriber->header_enabled()) {
                std::vector<uint8_t> tmp(input.subscriber->payload_bytes());
                for (;;) {
                    size_t n = 0;
                    uint64_t seq = 0;
                    const dp::ReadStatus status =
                        input.subscriber->Read(tmp.data(), tmp.size(), &seq, &n);
                    if (status != dp::ReadStatus::kOk) {
                        break;
                    }
                    Input::Held held;
                    held.t_capture_ns = input.subscriber->last_header().t_capture_ns;
                    held.bytes.assign(tmp.begin(), tmp.begin() + static_cast<std::ptrdiff_t>(n));
                    input.window.push_back(std::move(held));
                    while (input.window.size() > 16) {
                        input.window.pop_front();
                    }
                }
                const uint64_t sample_time =
                    run_start_ns_ == 0 ? logical_ns : run_start_ns_ + logical_ns;
                if (input.window.empty()) {
                    if (!input.valid) {
                        ++stats_.input_misses;
                    }
                    continue;
                }
                bool found = false;
                size_t best = 0;
                for (size_t i = 0; i < input.window.size(); ++i) {
                    if (input.window[i].t_capture_ns <= sample_time &&
                        (!found || input.window[i].t_capture_ns >= input.window[best].t_capture_ns)) {
                        best = i;
                        found = true;
                    }
                }
                if (!found) {
                    if (!input.valid) {
                        ++stats_.input_misses;
                    }
                    continue;
                }
                input.frozen.assign(input.window[best].bytes.begin(), input.window[best].bytes.end());
                last_capture_ns_ = input.window[best].t_capture_ns;
                input.valid = true;
                ++input.samples;
                const uint64_t chosen = input.window[best].t_capture_ns;
                for (auto it = input.window.begin(); it != input.window.end();) {
                    if (it->t_capture_ns <= chosen) {
                        it = input.window.erase(it);
                    } else {
                        ++it;
                    }
                }
                continue;
            }
            uint64_t seq = 0;
            const dp::ReadStatus status =
                input.subscriber->ReadNext(input.frozen.data(), input.frozen.size(), &seq);
            if (status == dp::ReadStatus::kOk) {
                input.valid = true;
                input.seq = seq;
                ++input.samples;
                continue;
            }
            if (status == dp::ReadStatus::kEmpty && input.valid) {
                continue;  // 没有新帧：沿用上一帧，这是 LET 的正常路径
            }
            // 空且从未有样本，或帧在读取期间被覆盖/通道失效：都是"应有的输入没拿到"。
            ++stats_.input_misses;
        }
    }

    void RunTick(uint64_t logical_ns) {
        FreezeInputs(logical_ns);
        logical_time_ns_ = logical_ns;
        emit_bytes_.clear();
        emits_.clear();
        emitted_ = false;

        if (component_ports_) {
            ArmComponentPorts();
        }
        in_compute_ = true;
        const uint64_t begin_ns = NowNs();
        component_->Compute(logical_ns);
        const uint64_t elapsed_ns = NowNs() - begin_ns;
        in_compute_ = false;
        if (component_ports_) {
            DisarmComponentPorts();
        }

        ++stats_.ticks;
        stats_.total_compute_ns += elapsed_ns;
        if (elapsed_ns > stats_.max_compute_ns)
            stats_.max_compute_ns = elapsed_ns;
        if (config_.latency_ns > 0u && elapsed_ns > config_.latency_ns)
            ++stats_.overruns;

        if (!emitted_)
            return;
        const uint64_t effective_ns = logical_ns > UINT64_MAX - config_.latency_ns
                                          ? UINT64_MAX
                                          : logical_ns + config_.latency_ns;
        for (size_t i = 0; i < emits_.size(); ++i) {
            if (emits_[i].empty()) {
                continue;
            }
            pending_.push_back(PendingOutput{effective_ns, i, std::move(emits_[i])});
            ++stats_.outputs_deferred;
        }
    }

    /// 发布所有已到生效时刻的输出。pending_ 按生效时刻递增（t 递增 + L 固定），
    /// 所以只需要看队首。
    void PublishDue(uint64_t now_ns) {
        while (!pending_.empty() && now_ns >= run_start_ns_ + pending_.front().effective_ns) {
            Deliver(pending_.front());
            pending_.pop_front();
        }
    }

    /// Run 结束的终结刷新：不能让最后 L 窗口内的输出"随执行器一起消失"。
    void FlushPending() {
        while (!pending_.empty()) {
            Deliver(pending_.front());
            pending_.pop_front();
        }
    }

    void Deliver(const PendingOutput& output) {
        if (clock_monitor_ != nullptr && !clock_monitor_->AllowPublish()) {
            ++refused_publishes_;
            ++stats_.output_drops;
            return;
        }
        if (Publisher* out = OutputAt(output.index); out != nullptr && out->valid()) {
            if (!out->PublishPadded(output.bytes.data(), output.bytes.size()) ||
                !out->ReleaseLogicalHold())
                ++stats_.output_drops;
        }
        if (sink_)
            sink_(output.effective_ns, output.bytes.data(), output.bytes.size());
    }

    /// 等到绝对时刻（steady_clock 时间轴）。
    ///
    /// Linux 上用 clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME) 睡到截止时刻，
    /// 不再"长睡一截再自旋"：LET 的 tick 与输出生效只要求逻辑时刻正确，物理唤醒
    /// 延迟由执行器统计（max_compute_ns / overruns），没有必要为此烧一个核。
    /// 分片（detail::kSleepChunkNs）让 Run 结束/被 Stop 时能在一个毫秒级延迟内返回。
    static void WaitUntil(uint64_t deadline_ns) { detail::SleepUntil(deadline_ns); }

    Config config_;
    uint64_t period_ns_ = 0;
    bool valid_ = false;

    std::vector<Input> inputs_;
    std::unique_ptr<LetComponent> component_;
    std::vector<std::unique_ptr<Publisher>> outputs_;
    std::vector<Publisher*> bound_outputs_;
    bool component_ports_ = false;

    size_t OutputCount() const {
        return !bound_outputs_.empty() ? bound_outputs_.size() : outputs_.size();
    }

    Publisher* OutputAt(size_t index) const {
        if (!bound_outputs_.empty()) {
            return index < bound_outputs_.size() ? bound_outputs_[index] : nullptr;
        }
        return index < outputs_.size() ? outputs_[index].get() : nullptr;
    }

    void ArmComponentPorts() {
        for (Input& input : inputs_) {
            if (input.subscriber == nullptr) {
                continue;
            }
            if (input.valid) {
                input.subscriber->ServeFrozen(input.frozen.data(), input.frozen.size(), input.seq);
            } else {
                input.subscriber->ServeFrozenEmpty();
            }
        }
        for (size_t i = 0; i < bound_outputs_.size(); ++i) {
            Publisher* publisher = bound_outputs_[i];
            if (publisher == nullptr) {
                continue;
            }
            publisher->SetPublishHook([this, i](const void* data, size_t len) {
                return EmitAt(i, data, len);
            });
        }
    }

    void DisarmComponentPorts() {
        for (Input& input : inputs_) {
            if (input.subscriber != nullptr) {
                input.subscriber->ClearServeFrozen();
            }
        }
        for (Publisher* publisher : bound_outputs_) {
            if (publisher != nullptr) {
                publisher->ClearPublishHook();
            }
        }
    }
    OutputSink sink_;

    std::deque<PendingOutput> pending_;
    std::vector<uint8_t> emit_bytes_;  // 本 tick Emit 的暂存
    std::vector<std::vector<uint8_t>> emits_;
    bool emitted_ = false;
    bool in_compute_ = false;
    uint64_t logical_time_ns_ = 0;
    uint64_t run_start_ns_ = 0;
    uint64_t last_capture_ns_ = 0;
    uint64_t refused_publishes_ = 0;
    const SimClock* sim_clock_ = nullptr;
    TimeBase time_base_ = TimeBase::kSteady;
    const ClockMonitor* clock_monitor_ = nullptr;
    Stats stats_;
};

}  // namespace keel
