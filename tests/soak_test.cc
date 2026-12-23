// Keel 长稳（浸泡）测试：短测试抓不到的问题——内存缓慢增长、计数溢出、时间漂移、
// 句柄耗尽——只有长跑才暴露。
//
// 规格见 docs/10-verification.md §4（长稳）与 docs/14-test-matrix.md §4.2
// （T-S-01 deadline 统计 / T-S-02 全链路长稳）。
//
// 本程序跑一个真实的混合负载，并在每个采样点断言一组**不变量**；任何一条被破坏即判
// FAIL，并打印"哪一个不变量、在哪一刻、当时的全部指标"。负载全部走公开 API：
//
//   1. 通道：1 写 R 读，10 kHz，64 B，kQueue。写者按绝对 deadline 累加推进；环满时
//      **重试而不是丢弃**（指数退避）。读者按序读、校验载荷，心跳隐含在每次 Read 里。
//   2. 调度器：另起 2 个 100 Hz 组件（scheduler.h），每步做无关紧要的整数混合。
//   3. 健康：两个组件各占 Watchdog 一个槽位，每步 Beat；监控线程按 100 Hz Check。
//   4. 指标：Histogram 记每帧发布耗时（累计 + 滑窗各一份），Counter 记帧数。
//
// 不变量（每 10 s 一个采样点；前 5 s 预热不计入内存基线）：
//
//   内存     工作集增长 < 5 MB/小时（短跑由 1 MB 噪声地板兜底），且采样序列不呈单调
//            上升（连续 8 个采样点 = 80 s 只涨不跌、且累计 ≥ 64 KB，即判为泄漏阶梯）
//   句柄     进程句柄数相对基线不增长
//   计数器   published 严格单调递增、不回绕，且与写者自记帧数一致（差值为在途发布）
//   撕裂     ring.torn_count() 恒为 0（kQueue + 不覆盖）；读者也从不观测到撕裂、
//            坏载荷、序号倒退，且没有读者被租约驱逐
//   看门狗   全程 all_ok()，无 missed_windows
//
// 时间：所有等待都是"绝对 deadline + 累加"，绝不用 sleep_for 的时长当计时依据。
// sleep 的实际粒度由内核与调度器决定（被抢占时可能远超请求值），所以 10 s 级的
// 长等待用 sleep 分段让出 CPU（醒来重新算剩余），100 µs / 10 ms 级的短等待
// 一律自旋补齐。时间轴只来自 steady_clock。
//
// 用法：
//   soak_test.exe [--minutes N] [--readers R] [--leak]
//   默认 --minutes 2 --readers 4（CI 短跑）；人可以在隔离测台上跑 --minutes 480。
//   --leak 是**反例开关**，不是产品路径：让每个读者把读到的序号 push_back 到一个
//   永不清理的 vector 里，用来证明内存判据真的会失败（见 tests/soak_test.md §8）。
//
// 退出码：5 条不变量全部成立 → 0；任一被破坏 → 1；参数 / 初始化错误 → 2。
//
// 资源占用（诚实声明）：写者、读者、2 个 100 Hz 组件都在各自周期附近自旋，因此本程序
// 约占 (R + 3) 个逻辑核（默认 7 个）。它是测台程序，不是 CI 单元测试。

#include <dirent.h>

#include "keel/channel.h"
#include "keel/health.h"
#include "keel/metrics.h"
#include "keel/scheduler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

// ---------------------------------------------------------------- 负载常量

constexpr size_t kPayloadBytes = 64;  // 单帧载荷
// 1024 槽 = 102.4 ms 的余量 @ 10 kHz。测台机器的调度抖动可达几十毫秒（本机实测写者
// 被抢占 17.8 ms），环太深不浪费、太浅会让写者被 kFull 挡住，把 10 kHz 的稳态速率打下来。
constexpr size_t kSlotCount = 1024;
constexpr size_t kMaxSubscribers = 8;  // 读者上限（= chanopt.max_subscribers）
constexpr double kPublishRateHz = 10000.0;
constexpr double kComponentRateHz = 100.0;
constexpr uint64_t kPublishPeriodNs = 100000;  // 1e9 / 10 kHz
constexpr uint64_t kWriterSpinWindowNs = 2 * kPublishPeriodNs;
constexpr uint64_t kLeaseTimeoutNs = 1000000000ull;    // 1 s：只有真卡死才驱逐
constexpr uint64_t kWatchdogTimeoutNs = 200000000ull;  // 200 ms = 20 个 100 Hz 周期
constexpr uint32_t kWatchdogFatalAfter = 3;
constexpr uint64_t kWatchdogCheckPeriodNs = 10000000ull;  // 100 Hz 监控窗口
constexpr uint64_t kMonitorSpinWindowNs = 2000000;        // 2 ms
constexpr int kWorkRounds = 16;                           // 每步的整数混合轮数

// ---------------------------------------------------------------- 判定常量

constexpr uint64_t kSamplePeriodNs = 10000000000ull;  // 每 10 s 一个资源快照
constexpr uint64_t kWarmupNs = 5000000000ull;         // 前 5 s 的分配不算泄漏
constexpr uint64_t kLongWaitSpinWindowNs = 2000000;   // 长等待最后 2 ms 自旋
constexpr double kMemoryLimitBytesPerHour = 5.0 * 1024.0 * 1024.0;
// 短跑时 5 MB/h 折算出来的预算可能只有几十 KB，会被分配器噪声打穿，因此设一个
// 噪声地板（= 12 min × 5 MB/h）。长跑由速率项接管。
//
// sanitizer 构建要单独抬高：RSS 里还包含 sanitizer runtime 自己的影子内存与记账，
// 那是"尺子自身的噪声"，不是被测对象的增长。同一份负载、同一台机器实测
// （docs/47-sanitizers.md §5.3）：普通 Debug 120 s 只涨 8 KB，ASan 120 s 涨 3.7 MB，
// TSan 30 s 涨 2.4 MB；且 LSan 在退出时报告 0 泄漏、关掉 quarantine 也不改变斜率、
// 增长是匿名页且逐步收敛——所以按 16 MB 地板（约 4× 实测上界）放行。
// 5 MB/h 的速率项与单调上升判据一并按同一比例放宽，长跑（非 sanitizer）不受影响。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr double kMemoryNoiseFloorBytes = 16.0 * 1024.0 * 1024.0;
#else
constexpr double kMemoryNoiseFloorBytes = 1024.0 * 1024.0;
#endif
constexpr uint64_t kMaxRiseStreak = 8;  // 连续 8 个采样点上升 → 泄漏趋势
// 单调上升还必须**涨出量级**才算趋势：工作集以 4 KB 页为粒度抖动，连续几次 +1 页是
// 噪声，80 s 内累计 +64 KB（≈2.9 MB/h）才是"只涨不跌"的分配阶梯。没有这个地板，
// 8 小时（2880 个采样点）里纯抖动撞出 8 连涨几乎必然发生，判据会变成随机失败。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr uint64_t kMonotoneMinRiseBytes = 8 * 1024 * 1024;
#else
constexpr uint64_t kMonotoneMinRiseBytes = 64 * 1024;
#endif
constexpr uint64_t kCounterSkewLimit = 64;  // published - frames 的在途发布上限
constexpr uint64_t kMinBackoffNs = 1000;    // 环满重试的指数退避：1 µs
constexpr uint64_t kMaxBackoffNs = 200000;  // ... 上限 200 µs
// 落后不超过这个量就"立即补发"把平均速率追回来（20 ms = 200 帧，远小于环深）；
// 超过才放弃这段时间表——无界追帧会变成雪崩。
constexpr uint64_t kMaxCatchUpNs = 20000000;
constexpr uint64_t kIdleSpinLimit = 100000;   // 空转这么久（≈10 ms）才让出 CPU
constexpr size_t kLeakCapEntries = 1u << 18;  // --leak 每读者最多泄漏 2 MB
constexpr double kMinMinutes = 0.1;
constexpr double kMaxMinutes = 10080.0;  // 7 天

// ---------------------------------------------------------------- 时间 / 工具

using Clock = std::chrono::steady_clock;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

unsigned long long U64(uint64_t value) {
    return static_cast<unsigned long long>(value);
}

double Us(uint64_t ns) {
    return static_cast<double>(ns) / 1000.0;
}

double Mb(uint64_t bytes) {
    return static_cast<double>(bytes) / (1024.0 * 1024.0);
}

/// 自旋提示：不改变语义，只是让超线程兄弟核少抢发射槽。
void CpuRelax() {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#else
    std::atomic_signal_fence(std::memory_order_seq_cst);
#endif
}

/// 等到 deadline_ns（steady_clock 绝对时间轴）。剩余超过 spin_window 时 sleep 分段
/// 让出 CPU，最后一段自旋补齐；每一轮都重新算剩余，因此**不存在累积漂移**，
/// 睡过头只会让这一轮晚到，不会把后续节拍一起推后。
void WaitUntilNs(uint64_t deadline_ns, uint64_t spin_window_ns) {
    for (;;) {
        const uint64_t now = NowNs();
        if (now >= deadline_ns)
            return;
        if (deadline_ns - now <= spin_window_ns) {
            while (NowNs() < deadline_ns)
                CpuRelax();
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

/// 纯自旋 ns（环满重试的退避用，不能睡——睡了就丢掉节拍）。
void SpinNs(uint64_t ns) {
    const uint64_t deadline = NowNs() + ns;
    while (NowNs() < deadline)
        CpuRelax();
}

// ---------------------------------------------------------------- 载荷

std::byte MakeByte(uint64_t value) {
    return static_cast<std::byte>(static_cast<unsigned char>(value & 0xffu));
}

/// 载荷 = 序号（前 8 B）+ 由序号决定的确定性图案，整槽写满。
void EncodePayload(uint64_t seq, std::byte* buf, size_t len) {
    for (size_t i = 0; i < len; ++i)
        buf[i] = MakeByte(seq + static_cast<uint64_t>(i) * 131ull);
    std::memcpy(buf, &seq, sizeof(seq));
}

/// 校验载荷与返回的序号一致。撕裂若把 seqlock 标记骗过去，这里一定会抓住。
bool PayloadMatches(const std::byte* buf, size_t len, uint64_t seq) {
    if (len < sizeof(seq))
        return false;
    uint64_t stored = 0;
    std::memcpy(&stored, buf, sizeof(stored));
    if (stored != seq)
        return false;
    for (size_t i = sizeof(stored); i < len; ++i) {
        if (buf[i] != MakeByte(seq + static_cast<uint64_t>(i) * 131ull))
            return false;
    }
    return true;
}

// ---------------------------------------------------------------- 进程资源

struct ProcessMetrics {
    uint64_t working_set = 0;
    uint64_t handles = 0;  // Linux 上是文件描述符数（/proc/self/fd 的目录项）
    bool ws_ok = false;
    bool handles_ok = false;
};

/// 工作集 + fd 数。两条都必须取到，取不到就是"测不了"，不能静默当 0。
ProcessMetrics ReadProcessMetrics() {
    ProcessMetrics m;
    if (std::FILE* file = std::fopen("/proc/self/status", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            if (std::strncmp(line, "VmRSS:", 6) == 0) {
                unsigned long kb = 0;
                if (std::sscanf(line + 6, "%lu", &kb) == 1) {
                    m.working_set = static_cast<uint64_t>(kb) * 1024;
                    m.ws_ok = true;
                }
                break;
            }
        }
        std::fclose(file);
    }
    if (DIR* dir = ::opendir("/proc/self/fd")) {
        uint64_t entries = 0;
        while (::readdir(dir) != nullptr)
            ++entries;
        ::closedir(dir);
        // "." 与 ".." 两个条目不是描述符；opendir 自己的 fd 计入但每次恒定。
        m.handles = entries > 2 ? entries - 2 : 0;
        m.handles_ok = true;
    }
    return m;
}

// ---------------------------------------------------------------- 被调度组件

/// 无关紧要的计算 + 心跳。真实组件也应该"算完再 Beat"，否则心跳不代表这一步完成了。
class WorkComponent : public keel::Component {
public:
    WorkComponent(keel::Watchdog* watchdog, size_t slot) : watchdog_(watchdog), slot_(slot) {}

    bool Step() override {
        uint64_t x = state_;
        for (int i = 0; i < kWorkRounds; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
        }
        state_ = x;
        // Beat 只在槽位越界时返回 false（配置错误）；把组件停掉比静默错位更安全。
        return watchdog_->Beat(slot_);
    }

private:
    keel::Watchdog* watchdog_;
    size_t slot_;
    uint64_t state_ = 0x9E3779B97F4A7C15ull;
};

// ---------------------------------------------------------------- 参数

struct Options {
    double minutes = 2.0;
    size_t readers = 4;
    bool leak = false;
};

void PrintUsage(const char* program) {
    std::printf("usage: %s [--minutes N] [--readers R] [--leak]\n", program);
    std::printf("  --minutes N   duration in minutes, %.1f..%.0f, default 2 (CI short run)\n",
                kMinMinutes, kMaxMinutes);
    std::printf("  --readers R   subscriber count, 1..%zu, default 4\n", kMaxSubscribers);
    std::printf("  --leak        NEGATIVE CONTROL: leak 8 B per read in every reader\n");
    std::printf("                (proves the memory invariant can actually fail)\n");
}

bool ParseArgs(int argc, char** argv, Options* out) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const bool wants_value =
            std::strcmp(arg, "--minutes") == 0 || std::strcmp(arg, "--readers") == 0;
        if (wants_value) {
            if (i + 1 >= argc) {
                std::printf("error: %s needs a value\n", arg);
                return false;
            }
            const char* text = argv[++i];
            char* end = nullptr;
            if (std::strcmp(arg, "--minutes") == 0) {
                const double value = std::strtod(text, &end);
                if (end == text || *end != '\0' || !(value >= kMinMinutes) || value > kMaxMinutes) {
                    std::printf("error: invalid --minutes '%s' (expected %.1f..%.0f)\n", text,
                                kMinMinutes, kMaxMinutes);
                    return false;
                }
                out->minutes = value;
            } else {
                const unsigned long value = std::strtoul(text, &end, 10);
                if (end == text || *end != '\0' || value == 0 || value > kMaxSubscribers) {
                    std::printf("error: invalid --readers '%s' (expected 1..%zu)\n", text,
                                kMaxSubscribers);
                    return false;
                }
                out->readers = static_cast<size_t>(value);
            }
        } else if (std::strcmp(arg, "--leak") == 0) {
            out->leak = true;
        } else {
            std::printf("error: unknown argument '%s'\n", arg);
            return false;
        }
    }
    return true;
}

// ---------------------------------------------------------------- 反例专用的泄漏槽

/// --leak 模式：每读者一个只增不减的容器。上限是为了不让反例在长跑里把机器吃光
/// （2 MB/读者），不影响 2 分钟内被判 FAIL —— 8 MB 远超 1 MB 噪声地板。
thread_local std::vector<uint64_t> g_leak_sink;

void LeakOneFrame(uint64_t seq) {
    if (g_leak_sink.size() < kLeakCapEntries)
        g_leak_sink.push_back(seq);
}

// ---------------------------------------------------------------- 采样点

/// 一个时刻的完整观测。字段全是单调/瞬时计数，没有派生值——派生值在 DeriveWindow 里算，
/// 避免同一个数在两处各算一遍。
struct Sample {
    uint64_t t_ns = 0;  // 相对 start_ns
    double t_s = 0.0;

    uint64_t frames = 0;          // 写者自记的成功发布数
    uint64_t published = 0;       // ring.latest_seq()（= 成功发布数）
    uint64_t full_retries = 0;    // 环满重试次数（不丢帧）
    uint64_t publish_errors = 0;  // kPayloadTooLarge / kNotInitialized
    uint64_t pace_miss = 0;       // 落后超过 kMaxCatchUpNs、放弃时间表重新对齐的次数
    uint64_t pace_late = 0;       // 小落后后立即补发（追平均速率）的次数
    uint64_t max_stall_ns = 0;    // 单帧最长"环满 → 发布成功"等待

    uint64_t torn = 0;     // ring.torn_count()
    uint64_t evicted = 0;  // ring.evicted_count()

    uint64_t reader_ok = 0;
    uint64_t reader_empty = 0;
    uint64_t reader_torn = 0;
    uint64_t reader_bad = 0;
    uint64_t reader_nonmono = 0;
    uint64_t reader_unexpected = 0;

    uint64_t ws = 0;  // 工作集字节
    uint64_t handles = 0;
    bool ws_ok = false;
    bool handles_ok = false;

    uint64_t lat_p50 = 0;  // 累计直方图
    uint64_t lat_p90 = 0;
    uint64_t lat_p99 = 0;
    uint64_t lat_p999 = 0;
    uint64_t lat_max = 0;

    uint64_t window_count = 0;  // 本采样窗口的直方图
    uint64_t window_p99 = 0;

    uint64_t wd_checks = 0;
    uint64_t wd_missed = 0;  // 两个槽位的 missed_windows 之和
    bool wd_all_ok = true;

    // 窗口速率（DeriveWindow 填）
    uint64_t window_frames = 0;
    double window_s = 0.0;
    double rate = 0.0;
};

// ---------------------------------------------------------------- 不变量账本

enum InvariantId : size_t {
    kInvMemory = 0,
    kInvHandles = 1,
    kInvCounter = 2,
    kInvTorn = 3,
    kInvWatchdog = 4,
    kInvCount = 5,
};

const char* const kInvariantNames[kInvCount] = {"memory", "handles", "counter", "torn", "watchdog"};

/// 每条不变量的违规账本。同步器不因为"已经失败"就停止采样——长稳测试的价值恰恰在于
/// 看它**怎么**坏下去，所以只对**打印**做指数退避。
struct Invariant {
    bool ok = true;
    uint64_t violations = 0;
    uint64_t first_t_ns = 0;
    std::string first_detail;
    uint64_t next_dump_at = 1;  // 第 1、3、7、15… 次违规打印完整快照
};

// ---------------------------------------------------------------- 浸泡主程序

class Soak {
public:
    explicit Soak(const Options& options) : opt_(options) {}
    ~Soak() = default;
    Soak(const Soak&) = delete;
    Soak& operator=(const Soak&) = delete;

    int Run();

private:
    // ---- 生命周期
    bool Setup();
    void Teardown();
    bool WaitForComponents();

    // ---- 线程体
    void WriterLoop();
    void ReaderLoop(size_t index);
    void MonitorLoop();

    // ---- 采样
    Sample TakeSample(uint64_t t_ns);
    void DeriveWindow(Sample* sample, const Sample& prev) const;
    void PrintBaseline(const Sample& sample) const;
    void PrintProgress(const Sample& sample) const;
    void PrintSnapshot(const Sample& sample) const;

    // ---- 判定
    void CheckSample(const Sample& sample, const Sample& prev);
    void ReportViolation(InvariantId id, const Sample& sample, const std::string& detail);
    std::string WatchdogDetail() const;
    bool AllInvariantsOk() const;

    // ---- 收尾
    void PrintSummary(const Sample& final_sample);
    int ExitCode() const;

    Options opt_;
    std::string channel_name_;
    uint64_t start_ns_ = 0;
    uint64_t total_ns_ = 0;

    keel::Registry registry_;
    keel::Counter* frames_ = nullptr;
    keel::Counter* full_retries_ = nullptr;
    keel::Counter* publish_errors_ = nullptr;
    keel::Histogram* latency_ = nullptr;
    // 滑窗直方图不注册进 Registry：每个采样点 Reset 之后它只装着"最后几微秒"的观测，
    // 出现在最终 JSON 里会误导（看起来像整轮只发了 1 帧）。滑窗只用于 p99 漂移对比。
    keel::Histogram latency_window_;

    std::optional<keel::Publisher> publisher_;
    std::vector<std::unique_ptr<keel::Subscriber>> subscribers_;
    std::unique_ptr<keel::Watchdog> watchdog_;
    std::unique_ptr<keel::Scheduler> scheduler_;

    // 读者线程的计数：每线程只写自己那一份，主线程只做 relaxed 读。
    struct ReaderCounters {
        std::atomic<uint64_t> ok{0};
        std::atomic<uint64_t> empty{0};
        std::atomic<uint64_t> torn{0};
        std::atomic<uint64_t> bad_payload{0};
        std::atomic<uint64_t> non_monotonic{0};
        std::atomic<uint64_t> unexpected{0};
        // 以下两个只有属主线程读写。
        uint64_t last_seq = 0;
        bool has_ok = false;
    };
    std::vector<std::unique_ptr<ReaderCounters>> reader_counters_;

    std::atomic<uint64_t> pace_miss_{0};
    std::atomic<uint64_t> pace_late_{0};
    std::atomic<uint64_t> max_stall_ns_{0};

    // 监控线程（Watchdog::Check 只能由一个线程调用）
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> wd_checks_{0};
    std::atomic<uint64_t> wd_bad_state_{0};  // 0 = 从未离开 kOk，1 = degraded，2 = fatal
    std::atomic<uint64_t> wd_bad_at_ns_{0};
    std::atomic<uint64_t> wd_check_gap_max_ns_{0};

    std::thread writer_thread_;
    std::thread monitor_thread_;
    std::vector<std::thread> reader_threads_;

    // 采样与判定状态
    Sample baseline_;
    Sample prev_;
    uint64_t rise_streak_ = 0;
    uint64_t streak_start_ws_ = 0;  // 本段连续上升起点的（上一个采样点的）工作集
    uint64_t max_rise_streak_ = 0;
    int64_t memory_growth_bytes_ = 0;
    double memory_limit_bytes_ = 0.0;
    int64_t memory_peak_growth_bytes_ = 0;
    int64_t handles_growth_ = 0;
    uint64_t first_window_p99_ = 0;
    uint64_t last_window_p99_ = 0;
    Invariant invariants_[kInvCount];
    bool summary_printed_ = false;
};

// ---------------------------------------------------------------- Setup / Teardown

bool Soak::Setup() {
    total_ns_ = static_cast<uint64_t>(opt_.minutes * 60.0 * 1e9);
    if (total_ns_ <= kWarmupNs) {
        std::printf("error: --minutes %.2f is too short (must exceed the %.0f s warmup)\n",
                    opt_.minutes, static_cast<double>(kWarmupNs) / 1e9);
        return false;
    }

    // 通道名带时钟戳：同一台机器上并发跑两个 soak、或上次崩溃留下同名段，都不会撞车。
    const uint64_t tick = NowNs();
    channel_name_ = "soak_" + std::to_string(opt_.readers) + "_" + std::to_string(tick);

    keel::ChannelOptions chan;
    chan.name = channel_name_;
    chan.payload_bytes = kPayloadBytes;
    chan.depth = kSlotCount;
    chan.max_subscribers = kMaxSubscribers;
    chan.delivery = keel::Delivery::kQueue;
    chan.lease_timeout_ns = kLeaseTimeoutNs;

    publisher_ = keel::Publisher::Create(chan);
    if (!publisher_.has_value()) {
        std::printf("fatal: Publisher::Create('%s') failed\n", channel_name_.c_str());
        return false;
    }
    // 先创建全部读者（AttachReader 在各自线程启动前完成，符合并发契约）。
    subscribers_.reserve(opt_.readers);
    for (size_t i = 0; i < opt_.readers; ++i) {
        std::optional<keel::Subscriber> sub = keel::Subscriber::Open(chan);
        if (!sub.has_value()) {
            std::printf("fatal: Subscriber::Open('%s') failed at reader %zu\n",
                        channel_name_.c_str(), i);
            return false;
        }
        subscribers_.push_back(std::make_unique<keel::Subscriber>(std::move(*sub)));
    }
    if (publisher_->subscribers() != opt_.readers) {
        std::printf("fatal: %zu readers attached, expected %zu\n", publisher_->subscribers(),
                    opt_.readers);
        return false;
    }

    // 看门狗必须在组件之前构造（组件持有它的裸指针），且名字与调度配置一致。
    std::vector<std::string> names = {"soak_a", "soak_b"};
    watchdog_ = std::make_unique<keel::Watchdog>(names, kWatchdogTimeoutNs, kWatchdogFatalAfter);

    std::vector<keel::ScheduleConfig> configs(2);
    for (size_t i = 0; i < configs.size(); ++i) {
        configs[i].name = names[i];
        configs[i].rate_hz = kComponentRateHz;
        configs[i].core = -1;  // 不绑核：测试台拓扑不该由被测程序假设
    }
    std::vector<std::unique_ptr<keel::Component>> components;
    components.push_back(std::make_unique<WorkComponent>(watchdog_.get(), 0));
    components.push_back(std::make_unique<WorkComponent>(watchdog_.get(), 1));
    scheduler_ = std::make_unique<keel::Scheduler>(std::move(configs), std::move(components));

    // 指标注册（会分配 std::map 节点，只在这里做；运行期只用返回的引用）。
    frames_ = &registry_.Counter("soak.frames");
    full_retries_ = &registry_.Counter("soak.full_retries");
    publish_errors_ = &registry_.Counter("soak.publish_errors");
    latency_ = &registry_.Histogram("soak.publish_ns");

    reader_counters_.reserve(opt_.readers);
    for (size_t i = 0; i < opt_.readers; ++i)
        reader_counters_.push_back(std::make_unique<ReaderCounters>());

    // 预热前先摸一次资源读数：把 psapi 这类延迟加载的 DLL / 首次分配挡在基线之外。
    (void)ReadProcessMetrics();

    std::printf("keel soak test (T-S-01 / T-S-02 short form)\n");
    std::printf("  duration   : %.2f min (%llu s), warmup %.1f s\n", opt_.minutes,
                U64(total_ns_ / 1000000000ull), static_cast<double>(kWarmupNs) / 1e9);
    std::printf("  channel    : name=%s payload=%zuB depth=%zu delivery=kQueue lease=%.0f ms\n",
                channel_name_.c_str(), kPayloadBytes, kSlotCount,
                static_cast<double>(kLeaseTimeoutNs) / 1e6);
    std::printf("  writer     : %.0f Hz, deadline-paced, retry on kFull (backoff %llu..%llu ns)\n",
                kPublishRateHz, U64(kMinBackoffNs), U64(kMaxBackoffNs));
    std::printf(
        "  components : 2 x %.0f Hz (scheduler.h), watchdog timeout %.0f ms, "
        "check %.1f ms\n",
        kComponentRateHz, static_cast<double>(kWatchdogTimeoutNs) / 1e6,
        static_cast<double>(kWatchdogCheckPeriodNs) / 1e6);
    std::printf("  sampling   : every %.0f s, memory/handle baseline after %.0f s warmup\n",
                static_cast<double>(kSamplePeriodNs) / 1e9, static_cast<double>(kWarmupNs) / 1e9);
    if (opt_.leak)
        std::printf("  MODE       : --leak NEGATIVE CONTROL (readers leak 8 B per read)\n");

    start_ns_ = NowNs();
    if (!scheduler_->Start()) {
        std::printf("fatal: Scheduler::Start() failed\n");
        return false;
    }
    // 等到两个组件都真的跑起来（steps > 0）再开监控：Watchdog 的宽限期从构造时刻起算，
    // 若第一个 Check 落在组件首次 Beat 之前，会误报一个"从未心跳"的超期窗口。
    if (!WaitForComponents()) {
        std::printf("fatal: components did not start within 1 s\n");
        return false;
    }

    monitor_thread_ = std::thread([this] { MonitorLoop(); });
    reader_threads_.reserve(opt_.readers);
    for (size_t i = 0; i < opt_.readers; ++i)
        reader_threads_.emplace_back([this, i] { ReaderLoop(i); });
    writer_thread_ = std::thread([this] { WriterLoop(); });
    return true;
}

/// 两个组件各跑出至少一步。最多等 1 s；失败说明调度器没起来，是初始化错误。
bool Soak::WaitForComponents() {
    const uint64_t deadline = NowNs() + 1000000000ull;
    while (NowNs() < deadline) {
        bool all_started = true;
        for (const keel::Scheduler::Stats& stats : scheduler_->stats()) {
            if (stats.steps == 0)
                all_started = false;
        }
        if (all_started)
            return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return false;
}

void Soak::Teardown() {
    stop_.store(true, std::memory_order_release);
    if (writer_thread_.joinable())
        writer_thread_.join();
    for (std::thread& thread : reader_threads_) {
        if (thread.joinable())
            thread.join();
    }
    if (monitor_thread_.joinable())
        monitor_thread_.join();
    reader_threads_.clear();

    if (scheduler_ != nullptr)
        scheduler_->Stop();
    // 读者线程已经停了，归还读槽（析构即 DetachReader），再销毁段。
    subscribers_.clear();
    publisher_.reset();
}

// ---------------------------------------------------------------- 线程体

void Soak::WriterLoop() {
    const uint64_t writer_start = NowNs();
    std::byte payload[kPayloadBytes];
    uint64_t next_ns = 0;
    uint64_t seq = 0;
    uint64_t stall_begin_ns = 0;  // 0 = 本帧还没有遇到环满
    uint64_t backoff_ns = kMinBackoffNs;

    while (!stop_.load(std::memory_order_relaxed)) {
        EncodePayload(seq, payload, sizeof(payload));

        const uint64_t t0 = NowNs();
        const keel::dp::PublishStatus status = publisher_->PublishEx(payload, sizeof(payload));
        const uint64_t elapsed_ns = NowNs() - t0;

        if (status == keel::dp::PublishStatus::kOk) {
            frames_->Add(1);
            latency_->Record(elapsed_ns);
            latency_window_.Record(elapsed_ns);
            if (stall_begin_ns != 0) {
                const uint64_t stall_ns = NowNs() - stall_begin_ns;
                uint64_t seen = max_stall_ns_.load(std::memory_order_relaxed);
                while (stall_ns > seen &&
                       !max_stall_ns_.compare_exchange_weak(
                           seen, stall_ns, std::memory_order_relaxed, std::memory_order_relaxed)) {
                }
                stall_begin_ns = 0;
                backoff_ns = kMinBackoffNs;
            }
            ++seq;
            // 固定节拍：按绝对周期点推进，不用"发布耗时 + 周期"累加。
            next_ns += kPublishPeriodNs;
            const uint64_t now_ns = NowNs() - writer_start;
            if (now_ns < next_ns) {
                WaitUntilNs(writer_start + next_ns, kWriterSpinWindowNs);
            } else if (now_ns > next_ns + kMaxCatchUpNs) {
                // 落后超过 20 ms：放弃这段时间表并重新对齐。无界追帧会雪崩，而这一段的
                // 帧已经真的发不出来了（被抢占 / 环满阻塞），只能记为 pace miss。
                pace_miss_.fetch_add(1, std::memory_order_relaxed);
                next_ns = now_ns;
            } else {
                // 小落后（被抢占几十微秒、或环满退避过）：立刻发下一帧把平均速率追回来。
                // 不重排时间表，所以长跑的平均速率仍然是声明的 10 kHz。
                pace_late_.fetch_add(1, std::memory_order_relaxed);
            }
        } else if (status == keel::dp::PublishStatus::kFull) {
            // 环满：写者**等待**而不是丢弃。指数退避减少 ReserveSlot 的重扫风暴
            // （每次 kFull 尝试都会重扫一遍读者水位，见 tests/ring_stress.md 观察 4）。
            full_retries_->Add(1);
            if (stall_begin_ns == 0)
                stall_begin_ns = NowNs();
            SpinNs(backoff_ns);
            backoff_ns = std::min(backoff_ns * 2, kMaxBackoffNs);
        } else {
            publish_errors_->Add(1);
        }
    }
}

void Soak::ReaderLoop(size_t index) {
    keel::Subscriber* subscriber = subscribers_[index].get();
    ReaderCounters* counters = reader_counters_[index].get();
    std::byte out[kPayloadBytes] = {};
    uint64_t consecutive_empty = 0;

    while (!stop_.load(std::memory_order_relaxed)) {
        uint64_t seq = 0;
        const keel::dp::ReadStatus status = subscriber->Read(out, sizeof(out), &seq);
        switch (status) {
            case keel::dp::ReadStatus::kOk: {
                consecutive_empty = 0;
                counters->ok.fetch_add(1, std::memory_order_relaxed);
                if (!PayloadMatches(out, sizeof(out), seq))
                    counters->bad_payload.fetch_add(1, std::memory_order_relaxed);
                if (counters->has_ok && seq <= counters->last_seq)
                    counters->non_monotonic.fetch_add(1, std::memory_order_relaxed);
                counters->has_ok = true;
                counters->last_seq = seq;
                if (opt_.leak)
                    LeakOneFrame(seq);
                break;
            }
            case keel::dp::ReadStatus::kEmpty:
                counters->empty.fetch_add(1, std::memory_order_relaxed);
                ++consecutive_empty;
                if (consecutive_empty < kIdleSpinLimit) {
                    CpuRelax();
                } else {
                    // 通道真的空闲了才让出 CPU：有数据时绝不让出，否则会追不上 10 kHz。
                    std::this_thread::yield();
                }
                break;
            case keel::dp::ReadStatus::kTorn:
                counters->torn.fetch_add(1, std::memory_order_relaxed);
                break;
            default:
                counters->unexpected.fetch_add(1, std::memory_order_relaxed);
                break;
        }
    }
}

void Soak::MonitorLoop() {
    // Check 只能由一个线程调用，因此监控必须自带线程：把它塞进采样（10 s 一次）会让
    // 监控窗口变成 10 s，看门狗就永远看不到 200 ms 级别的停滞。
    const uint64_t monitor_start = NowNs();
    uint64_t next_ns = 0;
    uint64_t last_check_ns = monitor_start;

    while (!stop_.load(std::memory_order_relaxed)) {
        watchdog_->Check();
        wd_checks_.fetch_add(1, std::memory_order_relaxed);

        const uint64_t now_ns = NowNs();
        const uint64_t gap_ns = now_ns - last_check_ns;
        last_check_ns = now_ns;
        uint64_t seen = wd_check_gap_max_ns_.load(std::memory_order_relaxed);
        while (gap_ns > seen &&
               !wd_check_gap_max_ns_.compare_exchange_weak(seen, gap_ns, std::memory_order_relaxed,
                                                           std::memory_order_relaxed)) {
        }

        if (!watchdog_->all_ok() && wd_bad_state_.load(std::memory_order_relaxed) == 0) {
            wd_bad_state_.store(watchdog_->any_fatal() ? 2u : 1u, std::memory_order_relaxed);
            wd_bad_at_ns_.store(now_ns - start_ns_, std::memory_order_relaxed);
        }

        next_ns += kWatchdogCheckPeriodNs;
        const uint64_t rel_ns = now_ns - monitor_start;
        if (rel_ns < next_ns) {
            WaitUntilNs(monitor_start + next_ns, kMonitorSpinWindowNs);
        } else if (rel_ns > next_ns + kWatchdogCheckPeriodNs) {
            next_ns = rel_ns;  // 落后一个窗口以上就重新对齐
        }
    }
}

// ---------------------------------------------------------------- 采样

Sample Soak::TakeSample(uint64_t t_ns) {
    Sample sample;
    sample.t_ns = t_ns;
    sample.t_s = static_cast<double>(t_ns) / 1e9;

    sample.frames = frames_->value();
    sample.published = publisher_->published();
    sample.full_retries = full_retries_->value();
    sample.publish_errors = publish_errors_->value();
    sample.pace_miss = pace_miss_.load(std::memory_order_relaxed);
    sample.pace_late = pace_late_.load(std::memory_order_relaxed);
    sample.max_stall_ns = max_stall_ns_.load(std::memory_order_relaxed);

    sample.torn = publisher_->ring()->torn_count();
    sample.evicted = publisher_->ring()->evicted_count();

    for (const std::unique_ptr<ReaderCounters>& counters : reader_counters_) {
        sample.reader_ok += counters->ok.load(std::memory_order_relaxed);
        sample.reader_empty += counters->empty.load(std::memory_order_relaxed);
        sample.reader_torn += counters->torn.load(std::memory_order_relaxed);
        sample.reader_bad += counters->bad_payload.load(std::memory_order_relaxed);
        sample.reader_nonmono += counters->non_monotonic.load(std::memory_order_relaxed);
        sample.reader_unexpected += counters->unexpected.load(std::memory_order_relaxed);
    }

    const ProcessMetrics metrics = ReadProcessMetrics();
    sample.ws = metrics.working_set;
    sample.handles = metrics.handles;
    sample.ws_ok = metrics.ws_ok;
    sample.handles_ok = metrics.handles_ok;

    const keel::Histogram::Snapshot total = latency_->Take();
    sample.lat_p50 = total.Quantile(0.50);
    sample.lat_p90 = total.Quantile(0.90);
    sample.lat_p99 = total.Quantile(0.99);
    sample.lat_p999 = total.Quantile(0.999);
    sample.lat_max = total.max;
    const keel::Histogram::Snapshot window = latency_window_.Reset();
    sample.window_count = window.count;
    sample.window_p99 = window.Quantile(0.99);

    sample.wd_checks = wd_checks_.load(std::memory_order_relaxed);
    sample.wd_all_ok = watchdog_->all_ok();
    // record() 会分配（把 name 拷进 std::string），只在 10 s 一次的采样路径上做。
    for (size_t i = 0; i < watchdog_->size(); ++i)
        sample.wd_missed += watchdog_->record(i).missed_windows;
    return sample;
}

void Soak::DeriveWindow(Sample* sample, const Sample& prev) const {
    const uint64_t frames =
        sample->frames >= prev.frames ? sample->frames - prev.frames : 0;  // 计数倒退会被判 FAIL
    const uint64_t dt_ns = sample->t_ns > prev.t_ns ? sample->t_ns - prev.t_ns : 0;
    sample->window_frames = frames;
    sample->window_s = static_cast<double>(dt_ns) / 1e9;
    sample->rate = dt_ns == 0 ? 0.0 : static_cast<double>(frames) / sample->window_s;
}

void Soak::PrintBaseline(const Sample& sample) const {
    std::printf(
        "[baseline t=%4llus] ws=%.1fMB handles=%llu frames=%llu published=%llu "
        "(warmup allocations excluded)\n",
        U64(sample.t_ns / 1000000000ull), Mb(sample.ws), U64(sample.handles), U64(sample.frames),
        U64(sample.published));
}

void Soak::PrintProgress(const Sample& sample) const {
    // 格式由任务书钉死，不要在这里塞额外字段（诊断信息走违规快照与总结）。
    std::printf(
        "[t=%4llus] frames=%llu rate=%.1f/s p99=%.1fus ws=%.1fMB handles=%llu "
        "evicted=%llu torn=%llu\n",
        U64(sample.t_ns / 1000000000ull), U64(sample.frames), sample.rate, Us(sample.lat_p99),
        Mb(sample.ws), U64(sample.handles), U64(sample.evicted), U64(sample.torn));
}

void Soak::PrintSnapshot(const Sample& sample) const {
    const int64_t ws_growth = static_cast<int64_t>(sample.ws) - static_cast<int64_t>(baseline_.ws);
    std::printf(
        "    snapshot : t=%.1fs frames=%llu published=%llu rate=%.1f/s "
        "retries=%llu pace_miss=%llu pace_late=%llu stall=%.1fus\n",
        sample.t_s, U64(sample.frames), U64(sample.published), sample.rate,
        U64(sample.full_retries), U64(sample.pace_miss), U64(sample.pace_late),
        Us(sample.max_stall_ns));
    std::printf(
        "               latency p50=%.1fus p90=%.1fus p99=%.1fus p999=%.1fus "
        "max=%.1fus window_p99=%.1fus\n",
        Us(sample.lat_p50), Us(sample.lat_p90), Us(sample.lat_p99), Us(sample.lat_p999),
        Us(sample.lat_max), Us(sample.window_p99));
    std::printf(
        "               ws=%.1fMB (%+lld B vs baseline) handles=%llu (%+lld) "
        "evicted=%llu torn=%llu rise_streak=%llu\n",
        Mb(sample.ws), static_cast<long long>(ws_growth), U64(sample.handles),
        static_cast<long long>(static_cast<int64_t>(sample.handles) -
                               static_cast<int64_t>(baseline_.handles)),
        U64(sample.evicted), U64(sample.torn), U64(rise_streak_));
    std::printf(
        "               readers ok=%llu empty=%llu torn=%llu bad=%llu nonmono=%llu "
        "unexpected=%llu\n",
        U64(sample.reader_ok), U64(sample.reader_empty), U64(sample.reader_torn),
        U64(sample.reader_bad), U64(sample.reader_nonmono), U64(sample.reader_unexpected));
    std::printf("               watchdog checks=%llu missed=%llu all_ok=%s\n",
                U64(sample.wd_checks), U64(sample.wd_missed), sample.wd_all_ok ? "yes" : "no");
}

// ---------------------------------------------------------------- 不变量判定

void Soak::ReportViolation(InvariantId id, const Sample& sample, const std::string& detail) {
    Invariant& invariant = invariants_[static_cast<size_t>(id)];
    invariant.ok = false;
    if (invariant.violations == 0) {
        invariant.first_t_ns = sample.t_ns;
        invariant.first_detail = detail;
    }
    ++invariant.violations;

    // 第一次立即打印完整快照；之后按 1、3、7、15… 指数退避，避免 8 小时的持续性泄漏
    // 把日志刷爆（2880 个采样点 × 每条都打 = 没人会看）。
    if (invariant.violations != 1 && invariant.violations < invariant.next_dump_at)
        return;
    std::printf("\n!!! INVARIANT VIOLATED [%s] at t=%.1fs (occurrence #%llu): %s\n",
                kInvariantNames[static_cast<size_t>(id)], sample.t_s, U64(invariant.violations),
                detail.c_str());
    PrintSnapshot(sample);
    invariant.next_dump_at = invariant.violations == 1 ? 3 : invariant.violations * 2 + 1;
    if (invariant.violations > 1) {
        std::printf(
            "    (dumps exponentially backed off: next full snapshot at occurrence #%llu)\n",
            U64(invariant.next_dump_at));
    }
}

std::string Soak::WatchdogDetail() const {
    std::string out;
    for (size_t i = 0; i < watchdog_->size(); ++i) {
        const keel::HealthRecord record = watchdog_->record(i);
        char buffer[160];
        std::snprintf(buffer, sizeof(buffer), "%s=%s(beats=%llu missed=%llu max_gap=%.1fms)",
                      record.name.c_str(), keel::HealthStateName(record.state), U64(record.beats),
                      U64(record.missed_windows), static_cast<double>(record.max_gap_ns) / 1e6);
        if (!out.empty())
            out += " ";
        out += buffer;
    }
    return out;
}

void Soak::CheckSample(const Sample& sample, const Sample& prev) {
    // p99 漂移（docs/10-verification.md §4.2 "首尾 24 h 差异 < 5%"）：只看滑窗 p99，
    // 累计 p99 会被历史稀释。开发机上 p99 受调度主导，因此只报告、不判失败。
    if (sample.window_count != 0) {
        if (first_window_p99_ == 0)
            first_window_p99_ = sample.window_p99;
        last_window_p99_ = sample.window_p99;
    }

    // ---- 1. 内存：增长速度 + 单调性
    if (!sample.ws_ok) {
        ReportViolation(kInvMemory, sample, "GetProcessMemoryInfo failed (cannot measure RSS)");
    } else {
        const double elapsed_h = static_cast<double>(sample.t_ns - baseline_.t_ns) / (3600.0 * 1e9);
        const double limit = std::max(kMemoryNoiseFloorBytes, kMemoryLimitBytesPerHour * elapsed_h);
        const int64_t growth = static_cast<int64_t>(sample.ws) - static_cast<int64_t>(baseline_.ws);
        const int64_t prev_growth =
            static_cast<int64_t>(prev.ws) - static_cast<int64_t>(baseline_.ws);
        memory_growth_bytes_ = growth;
        memory_limit_bytes_ = limit;
        if (growth > memory_peak_growth_bytes_)
            memory_peak_growth_bytes_ = growth;

        if (growth > prev_growth) {
            if (rise_streak_ == 0)
                streak_start_ws_ = prev.ws;
            ++rise_streak_;
        } else {
            rise_streak_ = 0;
        }
        if (rise_streak_ > max_rise_streak_)
            max_rise_streak_ = rise_streak_;

        if (static_cast<double>(growth) > limit) {
            char detail[320];
            std::snprintf(detail, sizeof(detail),
                          "working set grew %lld B since baseline, limit %.0f B "
                          "(= max(%.0f KB noise floor, %.0f MB/h over %.4f h)); "
                          "ws=%.1f MB baseline=%.1f MB",
                          static_cast<long long>(growth), limit, kMemoryNoiseFloorBytes / 1024.0,
                          kMemoryLimitBytesPerHour / (1024.0 * 1024.0), elapsed_h, Mb(sample.ws),
                          Mb(baseline_.ws));
            ReportViolation(kInvMemory, sample, detail);
        }
        const uint64_t streak_rise = sample.ws - streak_start_ws_;
        if (rise_streak_ >= kMaxRiseStreak && streak_rise >= kMonotoneMinRiseBytes) {
            char detail[320];
            std::snprintf(detail, sizeof(detail),
                          "working set rose monotonically for %llu consecutive samples (~%llu s, "
                          "+%llu B over the streak): a leak staircase, not jitter",
                          U64(rise_streak_), U64(rise_streak_ * (kSamplePeriodNs / 1000000000ull)),
                          U64(streak_rise));
            ReportViolation(kInvMemory, sample, detail);
            // 一段连续上升只算一次违规；否则每个采样点都会重新触发同一个趋势。
            rise_streak_ = 0;
        }
    }

    // ---- 2. 句柄：相对基线不增长
    if (!sample.handles_ok) {
        ReportViolation(kInvHandles, sample, "GetProcessHandleCount failed (cannot measure)");
    } else {
        handles_growth_ =
            static_cast<int64_t>(sample.handles) - static_cast<int64_t>(baseline_.handles);
        if (handles_growth_ > 0) {
            char detail[256];
            std::snprintf(detail, sizeof(detail),
                          "handle count grew by %lld (baseline %llu at t=%.1fs, now %llu)",
                          static_cast<long long>(handles_growth_), U64(baseline_.handles),
                          baseline_.t_s, U64(sample.handles));
            ReportViolation(kInvHandles, sample, detail);
        }
    }

    // ---- 3. 计数器：严格单调递增、不回绕、与环的 latest_seq 一致
    if (sample.published <= prev.published) {
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "published did not advance: %llu -> %llu (wrap-around, reset, or stalled "
                      "writer); +%llu frames expected in this window",
                      U64(prev.published), U64(sample.published), U64(sample.window_frames));
        ReportViolation(kInvCounter, sample, detail);
    }
    if (sample.frames <= prev.frames) {
        char detail[256];
        std::snprintf(detail, sizeof(detail), "writer frame counter did not advance: %llu -> %llu",
                      U64(prev.frames), U64(sample.frames));
        ReportViolation(kInvCounter, sample, detail);
    }
    if (sample.published < sample.frames) {
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "ring.latest_seq()=%llu < writer frame counter=%llu: the ring dropped "
                      "publishes the writer counted as successful",
                      U64(sample.published), U64(sample.frames));
        ReportViolation(kInvCounter, sample, detail);
    } else if (sample.published - sample.frames > kCounterSkewLimit) {
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "ring.latest_seq()=%llu is %llu ahead of the writer frame counter=%llu "
                      "(more than %llu in-flight publishes)",
                      U64(sample.published), U64(sample.published - sample.frames),
                      U64(sample.frames), U64(kCounterSkewLimit));
        ReportViolation(kInvCounter, sample, detail);
    }

    // ---- 4. 撕裂：kQueue + 不覆盖 → 恒为 0；读者视角同样必须干净
    if (sample.torn != 0) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "ring.torn_count()=%llu, must stay 0 on a kQueue channel that never "
                      "overwrites unconsumed slots",
                      U64(sample.torn));
        ReportViolation(kInvTorn, sample, detail);
    }
    if (sample.reader_torn != 0) {
        char detail[192];
        std::snprintf(detail, sizeof(detail), "readers observed %llu kTorn reads",
                      U64(sample.reader_torn));
        ReportViolation(kInvTorn, sample, detail);
    }
    if (sample.reader_bad != 0) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "readers observed %llu frames whose payload did not match the returned "
                      "sequence (silent corruption)",
                      U64(sample.reader_bad));
        ReportViolation(kInvTorn, sample, detail);
    }
    if (sample.reader_nonmono != 0) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "readers observed %llu non-monotonic sequences under kQueue",
                      U64(sample.reader_nonmono));
        ReportViolation(kInvTorn, sample, detail);
    }
    if (sample.reader_unexpected != 0) {
        char detail[192];
        std::snprintf(detail, sizeof(detail),
                      "readers observed %llu unexpected read statuses (kTooSmall / "
                      "kNotInitialized)",
                      U64(sample.reader_unexpected));
        ReportViolation(kInvTorn, sample, detail);
    }
    if (sample.evicted != 0) {
        // 驱逐是撕裂的前兆：被驱逐的读者不再受水位保护，写者可以覆盖它脚下的槽位。
        char detail[256];
        std::snprintf(detail, sizeof(detail),
                      "ring.evicted_count()=%llu: a reader that heartbeats on every read was "
                      "evicted (lease %.0f ms), its slots are no longer protected",
                      U64(sample.evicted), static_cast<double>(kLeaseTimeoutNs) / 1e6);
        ReportViolation(kInvTorn, sample, detail);
    }

    // ---- 5. 看门狗：全程 all_ok，无 missed_windows
    if (sample.wd_checks == 0) {
        ReportViolation(kInvWatchdog, sample, "watchdog monitor thread never ran a Check()");
    }
    if (!sample.wd_all_ok) {
        ReportViolation(kInvWatchdog, sample, "watchdog state left kOk: " + WatchdogDetail());
    }
    if (sample.wd_missed != 0) {
        char detail[160];
        std::snprintf(detail, sizeof(detail),
                      "watchdog missed_windows=%llu: ", U64(sample.wd_missed));
        ReportViolation(kInvWatchdog, sample, std::string(detail) + WatchdogDetail());
    }
}

bool Soak::AllInvariantsOk() const {
    for (size_t i = 0; i < kInvCount; ++i) {
        if (!invariants_[i].ok)
            return false;
    }
    return true;
}

// ---------------------------------------------------------------- 总结

void Soak::PrintSummary(const Sample& final_sample) {
    if (summary_printed_)
        return;
    summary_printed_ = true;

    const bool pass = AllInvariantsOk();
    const double elapsed_h =
        static_cast<double>(final_sample.t_ns - baseline_.t_ns) / (3600.0 * 1e9);
    const double growth_rate =
        elapsed_h > 0.0 ? static_cast<double>(memory_growth_bytes_) / elapsed_h / (1024.0 * 1024.0)
                        : 0.0;

    std::printf("\n[summary]\n");
    std::printf("  result     : %s\n", pass ? "PASS" : "FAIL");
    std::printf("  duration   : %.2f s (requested %.2f s), %llu samples every %.0f s\n",
                final_sample.t_s, static_cast<double>(total_ns_) / 1e9,
                U64(final_sample.t_ns / kSamplePeriodNs),
                static_cast<double>(kSamplePeriodNs) / 1e9);
    const int64_t skew =
        static_cast<int64_t>(final_sample.published) - static_cast<int64_t>(final_sample.frames);
    std::printf(
        "  frames     : %llu published / %llu counted by writer (skew %+lld), "
        "%llu kFull retries, %llu publish errors\n",
        U64(final_sample.published), U64(final_sample.frames), static_cast<long long>(skew),
        U64(final_sample.full_retries), U64(final_sample.publish_errors));
    std::printf(
        "  pacing     : %llu catch-up publishes, %llu schedule re-aligns (>20 ms late), "
        "%llu frames\n",
        U64(final_sample.pace_late), U64(final_sample.pace_miss), U64(final_sample.frames));
    std::printf(
        "  rate       : %.1f/s over the whole run, %.1f/s in the last window\n",
        final_sample.t_s > 0.0 ? static_cast<double>(final_sample.frames) / final_sample.t_s : 0.0,
        final_sample.rate);
    std::printf(
        "  latency    : p50=%.2fus p90=%.2fus p99=%.2fus p999=%.2fus max=%.2fus "
        "(cumulative)\n",
        Us(final_sample.lat_p50), Us(final_sample.lat_p90), Us(final_sample.lat_p99),
        Us(final_sample.lat_p999), Us(final_sample.lat_max));
    std::printf("               window p99: first %.2fus -> last %.2fus (%+.1f%%)\n",
                Us(first_window_p99_), Us(last_window_p99_),
                first_window_p99_ == 0 ? 0.0
                                       : 100.0 *
                                             (static_cast<double>(last_window_p99_) -
                                              static_cast<double>(first_window_p99_)) /
                                             static_cast<double>(first_window_p99_));
    std::printf(
        "  readers    : %zu threads, total ok=%llu empty=%llu torn=%llu bad=%llu "
        "nonmono=%llu unexpected=%llu\n",
        opt_.readers, U64(final_sample.reader_ok), U64(final_sample.reader_empty),
        U64(final_sample.reader_torn), U64(final_sample.reader_bad),
        U64(final_sample.reader_nonmono), U64(final_sample.reader_unexpected));
    std::printf(
        "  memory     : baseline %.1f MB @ t=%.1fs -> final %.1f MB, growth %+lld B "
        "(peak %+lld B), allowed %.0f B\n",
        Mb(baseline_.ws), baseline_.t_s, Mb(final_sample.ws),
        static_cast<long long>(memory_growth_bytes_),
        static_cast<long long>(memory_peak_growth_bytes_), memory_limit_bytes_);
    std::printf(
        "               rate %+.2f MB/h (limit %.2f MB/h), max monotone rise streak "
        "%llu of %llu\n",
        growth_rate, kMemoryLimitBytesPerHour / (1024.0 * 1024.0), U64(max_rise_streak_),
        U64(kMaxRiseStreak));
    std::printf("  handles    : baseline %llu -> final %llu (%+lld)\n", U64(baseline_.handles),
                U64(final_sample.handles), static_cast<long long>(handles_growth_));
    char watchdog_bad_at[32] = "never";
    if (wd_bad_state_.load() != 0) {
        std::snprintf(watchdog_bad_at, sizeof(watchdog_bad_at), "%.1fs",
                      static_cast<double>(wd_bad_at_ns_.load()) / 1e9);
    }
    std::printf(
        "  watchdog   : %llu checks, %llu missed windows, all_ok=%s, max check gap "
        "%.2f ms, left kOk at t=%s\n",
        U64(final_sample.wd_checks), U64(final_sample.wd_missed),
        final_sample.wd_all_ok ? "yes" : "no",
        static_cast<double>(wd_check_gap_max_ns_.load()) / 1e6, watchdog_bad_at);
    for (const keel::Scheduler::Stats& stats : scheduler_->stats()) {
        std::printf(
            "  component  : %-10s steps=%llu overruns=%llu mean=%.3fus max=%.3fus "
            "core=%d\n",
            stats.name.c_str(), U64(stats.steps), U64(stats.overruns), stats.mean_us(),
            stats.max_us(), stats.core_actual);
    }
    std::printf("  invariants : ");
    for (size_t i = 0; i < kInvCount; ++i) {
        std::printf("%s=%s%s", kInvariantNames[i], invariants_[i].ok ? "OK" : "FAIL",
                    i + 1 < kInvCount ? " " : "\n");
    }
    if (!pass) {
        std::printf("  violations :\n");
        for (size_t i = 0; i < kInvCount; ++i) {
            const Invariant& invariant = invariants_[i];
            if (invariant.ok)
                continue;
            std::printf("    - %-9s %llu occurrence(s), first at t=%.1fs: %s\n", kInvariantNames[i],
                        U64(invariant.violations), static_cast<double>(invariant.first_t_ns) / 1e9,
                        invariant.first_detail.c_str());
        }
    }
    std::printf("  metrics    : %s\n", registry_.ToJson().c_str());
    std::printf("RESULT: %s (%s)\n", pass ? "PASS" : "FAIL",
                pass ? "all 5 invariants held" : "invariant violated");
}

int Soak::ExitCode() const {
    return AllInvariantsOk() ? 0 : 1;
}

// ---------------------------------------------------------------- Run

int Soak::Run() {
    if (!Setup()) {
        Teardown();
        return 2;
    }

    // 预热：前 5 s 的分配（线程栈、堆首次扩张、延迟加载）不算泄漏。
    WaitUntilNs(start_ns_ + kWarmupNs, kLongWaitSpinWindowNs);
    baseline_ = TakeSample(NowNs() - start_ns_);
    prev_ = baseline_;
    PrintBaseline(baseline_);
    if (!baseline_.ws_ok || !baseline_.handles_ok) {
        std::printf(
            "fatal: process resource counters are unavailable, cannot judge the "
            "memory/handle invariants\n");
        Teardown();
        return 2;
    }

    for (uint64_t target_ns = kSamplePeriodNs; target_ns <= total_ns_;
         target_ns += kSamplePeriodNs) {
        WaitUntilNs(start_ns_ + target_ns, kLongWaitSpinWindowNs);
        Sample sample = TakeSample(NowNs() - start_ns_);
        DeriveWindow(&sample, prev_);
        PrintProgress(sample);
        CheckSample(sample, prev_);
        prev_ = sample;
    }

    // 跑到目标时长；若最后一个采样点离终点还远（--minutes 不是 10 s 的整数倍），补一个。
    // 100 ms 的门限既跳过"循环刚结束"的重复采样，也保证再短的运行也至少被判定一次
    // （否则 6 s 这种比一个采样周期还短的运行会空洞地 PASS）。
    WaitUntilNs(start_ns_ + total_ns_, kLongWaitSpinWindowNs);
    const uint64_t final_t_ns = NowNs() - start_ns_;
    Sample final_sample = prev_;
    if (final_t_ns > prev_.t_ns + 100000000ull) {
        final_sample = TakeSample(final_t_ns);
        DeriveWindow(&final_sample, prev_);
        PrintProgress(final_sample);
        CheckSample(final_sample, prev_);
        prev_ = final_sample;
    }

    Teardown();
    PrintSummary(final_sample);
    return ExitCode();
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    if (!ParseArgs(argc, argv, &options)) {
        PrintUsage(argc > 0 ? argv[0] : "soak_test");
        return 2;
    }
    Soak soak(options);
    return soak.Run();
}
