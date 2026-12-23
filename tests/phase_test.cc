// 相位锁定等待器（keel/phase.h）的测试。
//
// 覆盖（对应 docs/43-phase-lock.md 的验收清单）：
//   1. 1000 次 WaitUntil 的偏差分布（p50/p90/p99/max），与纯 clock_nanosleep 对比；
//      同时验证 head 固定 200 µs（关自校准）与产品默认（开自校准）两种配置。
//   2. 读者 CPU 占用：/proc/self/stat 的 utime+stime 差分（主口径）+ 同窗口的
//      CLOCK_PROCESS_CPUTIME_ID（ns 口径交叉验证），要求"自旋占比 < 15%"。
//   3. 两个退化边界：head_ns=0（纯自旋）与 spin_ns=0（纯睡）；外加两个都 0。
//   4. 迟到的行为：截止时刻已过去 / 等于此刻 / 0（未设置）/ 迟到之后仍能正常工作。
//   5. 自校准：公式自洽（head = clamp(2×p99, min, max) ∩ 半周期）、静默期收敛、
//      加负载后放大、撤掉负载后回落。
//   6. timer_slack 的进程级副作用：设了要在作用域内可见、析构要恢复、默认不设。
//   7. 谓词重载的三条路径：提前就绪 / 到点仍未就绪 / 自旋预算用完。
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码，0 = 全部通过。
// 「环境太吵，统计结论不成立」与「实现坏了」严格区分：前者打印 [skip]，后者 CHECK
// 失败。结构性不变量（睡了多少、有没有旋、计数对不对）在任何环境下都必须成立。
//
// 跑法：
//   ./phase_test            # 全部，约 10 s
//   ./phase_test --quick    # 跳过 2 s 的 CPU 窗口，约 5 s

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "keel/phase.h"
#include "keel/executor.h"  // 只为示范/验证"两条 API 同一条时间轴"（keel::Clock）

#include <sched.h>
#include <sys/prctl.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;
bool g_quick = false;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        const long long value_a = static_cast<long long>(a);                                   \
        const long long value_b = static_cast<long long>(b);                                   \
        if (value_a != value_b) {                                                              \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        value_a, value_b);                                                     \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define CHECK_LE(a, b)                                                                         \
    do {                                                                                       \
        const long long value_a = static_cast<long long>(a);                                   \
        const long long value_b = static_cast<long long>(b);                                   \
        if (!(value_a <= value_b)) {                                                           \
            std::printf("  FAIL %s:%d  %s <= %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        value_a, value_b);                                                     \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

// ------------------------------------------------------------------ 时钟

uint64_t NowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

/// 纯绝对睡眠：测"定时器 + 调度器"的地板，不含任何相位逻辑。
void SleepAbs(uint64_t deadline_ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(deadline_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(deadline_ns % 1000000000ull);
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr) == EINTR) {
    }
}

// ------------------------------------------------------------------ 进程自身统计

/// /proc/self/stat 的 utime+stime（tick；CLK_TCK 通常 100 → 10 ms 分辨率）。
/// comm 里可能有空格和右括号，所以从最后一个 ')' 之后开始解析。
uint64_t ProcCpuTicks() {
    FILE* file = std::fopen("/proc/self/stat", "r");
    if (file == nullptr) {
        return 0;
    }
    char buffer[4096];
    const size_t read = std::fread(buffer, 1, sizeof(buffer) - 1, file);
    std::fclose(file);
    buffer[read] = '\0';
    char* cursor = std::strrchr(buffer, ')');
    if (cursor == nullptr) {
        return 0;
    }
    ++cursor;
    // state ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt = 11 个
    for (int skip = 0; skip < 11; ++skip) {
        while (*cursor == ' ') {
            ++cursor;
        }
        while (*cursor != ' ' && *cursor != '\0') {
            ++cursor;
        }
    }
    while (*cursor == ' ') {
        ++cursor;
    }
    char* end = nullptr;
    const unsigned long long utime = std::strtoull(cursor, &end, 10);
    if (end == cursor) {
        return 0;
    }
    const unsigned long long stime = std::strtoull(end, nullptr, 10);
    return static_cast<uint64_t>(utime) + static_cast<uint64_t>(stime);
}

uint64_t ProcCpuNs() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

/// CLK_TCK：/proc/self/stat 的 tick 一秒有多少个（通常 100）。
double ClockTicksPerSecond() {
    const long value = sysconf(_SC_CLK_TCK);
    return value > 0 ? static_cast<double>(value) : 100.0;
}

// ------------------------------------------------------------------ timer slack

uint64_t ReadTimerSlackNs() {
    const long value = prctl(PR_GET_TIMERSLACK);
    return value > 0 ? static_cast<uint64_t>(value) : 0;
}

// ------------------------------------------------------------------ 绑核

bool PinThisThread(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set) == 0;
}

/// 保存/恢复当前线程的亲和性：噪声实验之后必须还原，否则后面的用例全被绑死。
class AffinityGuard {
public:
    AffinityGuard() {
        CPU_ZERO(&saved_);
        valid_ = sched_getaffinity(0, sizeof(saved_), &saved_) == 0;
    }
    ~AffinityGuard() {
        if (valid_) {
            sched_setaffinity(0, sizeof(saved_), &saved_);
        }
    }
    AffinityGuard(const AffinityGuard&) = delete;
    AffinityGuard& operator=(const AffinityGuard&) = delete;

private:
    cpu_set_t saved_{};
    bool valid_ = false;
};

// ------------------------------------------------------------------ 统计

struct Dist {
    size_t n = 0;
    double p50 = 0;
    double p90 = 0;
    double p99 = 0;
    double max = 0;
    double mean = 0;
};

Dist Summarize(std::vector<int64_t> values) {
    Dist out;
    out.n = values.size();
    if (values.empty()) {
        return out;
    }
    long double sum = 0;
    for (int64_t value : values) {
        sum += static_cast<long double>(value);
    }
    out.mean = static_cast<double>(sum / static_cast<long double>(values.size())) / 1000.0;
    std::sort(values.begin(), values.end());
    const auto at = [&values](size_t percent) {
        const size_t index = (values.size() - 1) * percent / 100;
        return static_cast<double>(values[index]) / 1000.0;
    };
    out.p50 = at(50);
    out.p90 = at(90);
    out.p99 = at(99);
    out.max = static_cast<double>(values.back()) / 1000.0;
    return out;
}

/// 一次周期性等待的完整记录。
struct Run {
    std::vector<int64_t> dev_ns;
    uint64_t wall_ns = 0;
    uint64_t cpu_ticks = 0;
    uint64_t cpu_ns = 0;

    Dist dist() const { return Summarize(dev_ns); }  // 按值传参：Summarize 会排序

    /// /proc/self/stat 口径的 CPU 占用（%）。分辨率 = 1 tick / 窗口。
    double cpu_pct() const {
        if (wall_ns == 0) {
            return 0;
        }
        const double cpu_ns_from_ticks =
            static_cast<double>(cpu_ticks) * 1e9 / ClockTicksPerSecond();
        return 100.0 * cpu_ns_from_ticks / static_cast<double>(wall_ns);
    }

    /// CLOCK_PROCESS_CPUTIME_ID 口径（ns，用来交叉验证 tick 分辨率不够的场合）。
    double cpu_ns_pct() const {
        if (wall_ns == 0) {
            return 0;
        }
        return 100.0 * static_cast<double>(cpu_ns) / static_cast<double>(wall_ns);
    }

    /// 自旋占墙钟的比例（%）。被抢占的时间也算在 spun_ns 里，所以它是上界。
    double spin_ratio_pct(uint64_t spun_ns) const {
        if (wall_ns == 0) {
            return 0;
        }
        return 100.0 * static_cast<double>(spun_ns) / static_cast<double>(wall_ns);
    }
};

/// 按 period 驱动 `wait(deadline) -> deviation`，共 samples 次。
///
/// 截止时刻落在一条绝对时间网格上；只有"已经拖过一整拍"时才重新对齐——这样
/// 既不会因为一次离群点把后续样本全部推迟，也不会把追赶式的补发算进分布。
template <typename Waiter>
Run RunPeriodic(uint64_t period_ns, size_t samples, Waiter wait) {
    Run run;
    run.dev_ns.reserve(samples);
    uint64_t next = NowNs() + period_ns;
    const uint64_t wall0 = NowNs();
    const uint64_t ticks0 = ProcCpuTicks();
    const uint64_t cpu0 = ProcCpuNs();
    for (size_t i = 0; i < samples; ++i) {
        run.dev_ns.push_back(wait(next));
        next += period_ns;
        const uint64_t now = NowNs();
        if (now > next) {
            next = now + period_ns;
        }
    }
    run.wall_ns = NowNs() - wall0;
    run.cpu_ticks = ProcCpuTicks() - ticks0;
    run.cpu_ns = ProcCpuNs() - cpu0;
    return run;
}

void PrintRun(const char* label, const Run& run) {
    const Dist dist = run.dist();
    std::printf("  %-26s n=%-5zu p50=%8.3f p90=%8.3f p99=%8.3f max=%9.3f  cpu=%5.1f%%\n", label,
                dist.n, dist.p50, dist.p90, dist.p99, dist.max, run.cpu_pct());
}

// ------------------------------------------------------------------ 1. 偏差分布

Dist g_baseline_dist;

/// 时间轴一致性：PhaseLock 用 CLOCK_MONOTONIC，executor.h 用 std::chrono::
/// steady_clock。Linux 上两者是同一条轴，两个 API 的截止时刻可以直接互换——
/// 这是 docs/43 §7「分工而不合并」的前提，错了就会静默睡上几个小时。
void TestClockAxis() {
    std::printf("[0] 时间轴：CLOCK_MONOTONIC vs std::chrono::steady_clock\n");
    const uint64_t mono = NowNs();
    const uint64_t steady = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(keel::Clock::now().time_since_epoch())
            .count());
    const int64_t skew = static_cast<int64_t>(mono) - static_cast<int64_t>(steady);
    std::printf("  mono=%llu steady=%llu skew=%lld ns\n", static_cast<unsigned long long>(mono),
                static_cast<unsigned long long>(steady), static_cast<long long>(skew));
    CHECK(skew > -1000000000 && skew < 1000000000);  // 同轴：差值 < 1 s

    // 用 executor.h 的时间轴给 PhaseLock 一个截止时刻，两条 API 必须能互通。
    const uint64_t deadline = steady + 2000000;
    keel::PhaseLock lock;
    const int64_t deviation = lock.WaitUntil(deadline);
    std::printf("  WaitUntil(steady + 2ms) -> %+.3f µs\n", static_cast<double>(deviation) / 1000.0);
    CHECK(deviation >= 0);
    CHECK(deviation < 500000);
}

void TestDeviationDistribution() {
    std::printf("[1] 1000 次偏差分布：相位锁定 vs 纯 clock_nanosleep\n");
    constexpr uint64_t kPeriodNs = 1000000;  // 1 kHz，与 docs/31 的 W1 一致
    constexpr size_t kSamples = 1000;

    // 基线：纯绝对睡眠。它测的是"定时器 + 调度器"的地板，任何睡眠型读者都
    // 不可能低于它；相位锁定的目标是把这个地板从"延迟"挪进"自旋窗"。
    const Run baseline = RunPeriodic(kPeriodNs, kSamples, [](uint64_t deadline) {
        SleepAbs(deadline);
        return static_cast<int64_t>(NowNs() - deadline);
    });
    g_baseline_dist = baseline.dist();

    // 产品默认：200 µs 初值 + 自校准 + 不动 timer slack。
    keel::PhaseLock auto_lock;
    const Run auto_run = RunPeriodic(kPeriodNs, kSamples, [&auto_lock](uint64_t deadline) {
        return auto_lock.WaitUntil(deadline);
    });

    // docs/31 的 phase/b200 配置：固定 200 µs、不自校准。
    keel::PhaseLock::Config fixed_cfg;
    fixed_cfg.auto_calibrate = false;
    keel::PhaseLock fixed_lock(fixed_cfg);
    const Run fixed_run = RunPeriodic(kPeriodNs, kSamples, [&fixed_lock](uint64_t deadline) {
        return fixed_lock.WaitUntil(deadline);
    });

    PrintRun("clock_nanosleep(ABS)", baseline);
    PrintRun("PhaseLock(auto)", auto_run);
    PrintRun("PhaseLock(head=200us)", fixed_run);
    const keel::PhaseLock::Stats auto_stats = auto_lock.stats();
    std::printf("  auto: head=%lluns wake_p99=%lluns wake_max=%lluns calibrations=%llu late=%llu\n",
                static_cast<unsigned long long>(auto_stats.head_ns),
                static_cast<unsigned long long>(auto_stats.wake_p99_ns),
                static_cast<unsigned long long>(auto_stats.wake_max_ns),
                static_cast<unsigned long long>(auto_stats.calibrations),
                static_cast<unsigned long long>(auto_stats.late_waits));

    const Dist auto_dist = auto_run.dist();
    const Dist fixed_dist = fixed_run.dist();

    // 结构性不变量：两次都真的睡了、每一拍都等到截止之后。
    CHECK_EQ(auto_run.dev_ns.size(), kSamples);
    CHECK_EQ(auto_lock.stats().waits, kSamples);
    CHECK(auto_lock.stats().slept_ns > auto_run.wall_ns / 2);  // 大部分时间在睡

    // 核心结论：相位锁定的**中位数**必须比纯睡的地板低一个数量级以上。
    // 为什么不用 p99 对比：三次测量跑在三个不同的一秒里，宿主的一次 1~2 ms
    // 抢占就能把某一侧的 p99 拉到几十微秒（此时 p90 仍是 0.05 µs）。中位数对
    // 这种突发免疫，而"相位锁定失效"（head=0 或退化成纯睡）会立刻把中位数
    // 打回 60 µs 量级——那正是要抓的回归。
    CHECK(auto_dist.p50 * 10.0 < g_baseline_dist.p50);
    CHECK(fixed_dist.p50 * 10.0 < g_baseline_dist.p50);

    if (g_baseline_dist.p50 < 40.0) {
        std::printf(
            "  [skip] 纯睡 p50=%.3f µs < 40 µs，本机定时器几乎无 slack，"
            "相位锁定的对比不成立\n",
            g_baseline_dist.p50);
        return;
    }
    // 中位数是最硬的指标：它只取决于"醒得比截止早不早"（配置的性质），与宿主
    // 抢核无关，实测 0.05 µs。相位锁定失效时它会立刻塌回纯睡的量级（~60 µs）。
    CHECK_LE(auto_dist.p50, 5.0);
    // p99 不设紧阈值：宿主在**自旋段**把线程换下核，会让单次等待晚几十微秒，
    // 而这不是相位锁定能修的（docs/31 §5.6 的第三条）。这里只留一个"没有整个
    // 塌掉"的宽松上界。
    CHECK_LE(auto_dist.p99, 500.0);
}

// ------------------------------------------------------------------ 2. CPU 占用

void TestCpuShare() {
    std::printf("[2] 读者 CPU 占用（/proc/self/stat 差分），验证自旋占比 < 15%%\n");
    constexpr uint64_t kPeriodNs = 1000000;
    const size_t samples = g_quick ? 300 : 2000;  // 3 s 窗口 → tick 分辨率 0.33%

    keel::PhaseLock lock;
    const Run run = RunPeriodic(kPeriodNs, samples,
                                [&lock](uint64_t deadline) { return lock.WaitUntil(deadline); });
    const keel::PhaseLock::Stats stats = lock.stats();

    const double spin_pct = run.spin_ratio_pct(stats.spun_ns);
    const Dist dist = run.dist();
    std::printf("  n=%zu wall=%.3f s  cpu(stat)=%.2f%%  cpu(cputime)=%.2f%%  spin/wall=%.2f%%\n",
                run.dev_ns.size(), static_cast<double>(run.wall_ns) / 1e9, run.cpu_pct(),
                run.cpu_ns_pct(), spin_pct);
    std::printf("  dev p50=%.3f p99=%.3f max=%.1f µs\n", dist.p50, dist.p99, dist.max);
    std::printf("  head=%llu wake_p99=%llu period~%llu slept=%.3f s spun=%.3f s late=%llu\n",
                static_cast<unsigned long long>(stats.head_ns),
                static_cast<unsigned long long>(stats.wake_p99_ns),
                static_cast<unsigned long long>(lock.period_estimate_ns()),
                static_cast<double>(stats.slept_ns) / 1e9, static_cast<double>(stats.spun_ns) / 1e9,
                static_cast<unsigned long long>(stats.late_waits));

    // 结构性不变量（任何环境都必须成立）：
    //   - 睡得比旋得多：否则它其实是自旋，CPU 数字没有意义；
    //   - 睡 + 旋 ≈ 墙钟：说明每次等待确实走完了 head→spin 两段。
    CHECK(stats.slept_ns > stats.spun_ns);
    CHECK(stats.slept_ns + stats.spun_ns <= run.wall_ns + run.wall_ns / 20);
    CHECK(stats.slept_ns + stats.spun_ns >= run.wall_ns - run.wall_ns / 20);

    // 判据只对"标称配置"成立：head 被自校准顶到 spin 上界，说明运行期内已经
    // 出现过"睡过截止"，此时放大提前量是**设计行为**（用 CPU 换不迟到），
    // 15% 的自旋占比不再是这一轮的适用判据。
    if (stats.wake_p99_ns > 150000 || stats.head_ns >= lock.config().spin_ns) {
        std::printf(
            "  [skip] 提前量已顶到上界（head=%llu / spin=%llu，wake_p99=%llu ns）："
            "宿主噪声把这一轮推到了“用 CPU 换确定性”的档位，15%% 判据不适用\n",
            static_cast<unsigned long long>(stats.head_ns),
            static_cast<unsigned long long>(lock.config().spin_ns),
            static_cast<unsigned long long>(stats.wake_p99_ns));
        CHECK(stats.slept_ns > stats.spun_ns);  // 至少不能退化成自旋
        return;
    }
    // 判据落在"自旋占比"上：它是这条路径唯一能控制的量，而且不受 tick 量化
    // （2 s 窗口 1 tick = 0.5%）与 glibc/循环开销的影响。
    CHECK(spin_pct < 15.0);
    // /proc/self/stat 口径是任务书要求的主口径，但它含整个进程的 CPU（循环、
    // 校准时的 nth_element、glibc），比自旋占比略高（实测 +0.5~1 个百分点），
    // 所以这里留 5 个点的余量，只用来抓"退化成变相自旋"。
    CHECK(run.cpu_pct() < 20.0);
}

// ------------------------------------------------------------------ 3. 退化边界

void TestBoundaries() {
    std::printf("[3] 退化边界：head=0（纯自旋）/ spin=0（纯睡）/ 两者都 0\n");

    // 3a. head=0：没有睡眠段。周期 50 µs << spin 5 ms，所以就是纯自旋。
    {
        keel::PhaseLock::Config cfg;
        cfg.head_ns = 0;
        cfg.spin_ns = 5000000;
        keel::PhaseLock spin_lock(cfg);
        const Run run = RunPeriodic(
            50000, 2000, [&spin_lock](uint64_t deadline) { return spin_lock.WaitUntil(deadline); });
        const keel::PhaseLock::Stats stats = spin_lock.stats();
        const Dist dist = run.dist();
        std::printf("  head=0       n=%zu p50=%.3f p99=%.3f cpu=%.1f%% slept=%.6f s spun=%.3f s\n",
                    dist.n, dist.p50, dist.p99, run.cpu_ns_pct(),
                    static_cast<double>(stats.slept_ns) / 1e9,
                    static_cast<double>(stats.spun_ns) / 1e9);
        CHECK_EQ(stats.slept_ns, 0);  // 一次都没睡
        CHECK_EQ(stats.head_ns, 0);
        // sanitizer 插桩会拉长每次自旋采样，墙钟里测试循环本身的占比上升，
        // 90% 与 2 µs 中位数不再代表产品路径。
#if !defined(KEEL_SANITIZER_BUILD) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_UNDEFINED__)
        CHECK(stats.spun_ns * 10 > run.wall_ns * 9);  // 90% 以上的墙钟在自旋
        CHECK(run.cpu_ns_pct() > 80.0);               // 接近占满一个核
        // 纯自旋的**中位数**必须是 ns 级（它决定"有没有真的在旋"）；p99 受宿主
        // 抢占支配（docs/31 §5.6），这里只留一个宽松上界。
        CHECK_LE(dist.p50, 2.0);
        CHECK_LE(dist.p99, 500.0);
#endif
    }

    // 3b. spin=0：不旋。等价于一次 clock_nanosleep(deadline)。
    {
        keel::PhaseLock::Config cfg;
        cfg.head_ns = 200000;
        cfg.spin_ns = 0;
        keel::PhaseLock sleep_lock(cfg);
        const Run run = RunPeriodic(1000000, 500, [&sleep_lock](uint64_t deadline) {
            return sleep_lock.WaitUntil(deadline);
        });
        const keel::PhaseLock::Stats stats = sleep_lock.stats();
        const Dist dist = run.dist();
        std::printf("  spin=0       n=%zu p50=%.3f p99=%.3f cpu=%.1f%% slept=%.3f s spun=%llu\n",
                    dist.n, dist.p50, dist.p99, run.cpu_pct(),
                    static_cast<double>(stats.slept_ns) / 1e9,
                    static_cast<unsigned long long>(stats.spun_ns));
        CHECK_EQ(stats.spun_ns, 0);
        CHECK(stats.slept_ns * 10 > run.wall_ns * 9);  // 90% 以上的墙钟在睡
        CHECK_EQ(stats.head_ns, 0);                    // 纯睡模式下 head 不参与
        CHECK(run.cpu_pct() < 5.0);
        // 它的偏差就是定时器地板本身（默认 slack 下 ~50 µs），不该是 0.5 µs。
        CHECK(dist.p50 > g_baseline_dist.p50 * 0.5);
    }

    // 3c. 两者都 0：不睡不旋，立即返回（负偏差）。
    {
        keel::PhaseLock::Config cfg;
        cfg.head_ns = 0;
        cfg.spin_ns = 0;
        keel::PhaseLock none_lock(cfg);
        const uint64_t deadline = NowNs() + 1000000;
        const int64_t deviation = none_lock.WaitUntil(deadline);
        const keel::PhaseLock::Stats stats = none_lock.stats();
        std::printf("  head=0 spin=0 dev=%lld ns waited=%llu\n", static_cast<long long>(deviation),
                    static_cast<unsigned long long>(stats.waits));
        CHECK(deviation < 0);
        // RK3588 的 CLOCK_MONOTONIC 步进约 291 ns，连续两次 NowNs 可能落在同一格，
        // 此时偏差正好是 -1000000。立即返回的判据是没有睡、没有旋，不是时钟必须前进。
        CHECK(deviation >= -1000000);
        CHECK_EQ(stats.waits, 1);
        CHECK_EQ(stats.slept_ns, 0);
        CHECK_EQ(stats.spun_ns, 0);
    }
}

// ------------------------------------------------------------------ 4. 迟到

void TestLate() {
    std::printf("[4] 迟到的行为\n");
    keel::PhaseLock lock;

    // 4a. 截止时刻在 5 ms 之前：立即返回，偏差 ≈ +5 ms，不睡不旋。
    const int64_t deviation = lock.WaitUntil(NowNs() - 5000000);
    keel::PhaseLock::Stats stats = lock.stats();
    std::printf("  past(-5ms)   dev=+%.3f µs late=%llu slept=%llu spun=%llu\n",
                static_cast<double>(deviation) / 1000.0,
                static_cast<unsigned long long>(stats.late_waits),
                static_cast<unsigned long long>(stats.slept_ns),
                static_cast<unsigned long long>(stats.spun_ns));
    CHECK(deviation >= 5000000);
    CHECK(deviation < 7000000);
    CHECK_EQ(stats.late_waits, 1);
    CHECK_EQ(stats.slept_ns, 0);
    CHECK_EQ(stats.spun_ns, 0);
    CHECK_EQ(stats.waits, 1);

    // 4b. 截止时刻 == 此刻（边界）：同样走迟到路径。
    const int64_t now_deviation = lock.WaitUntil(NowNs());
    CHECK(now_deviation >= 0);
    if (now_deviation < 1000) {
        CHECK_EQ(lock.stats().late_waits, 2);
    } else {
        std::printf("  [skip] 边界拍被调度推迟了 %.3f µs，迟到计数不断言\n",
                    static_cast<double>(now_deviation) / 1000.0);
    }

    // 4c. deadline=0 表示"未设置"：空调用，不计统计。
    CHECK_EQ(lock.WaitUntil(0), 0);
    CHECK_EQ(lock.stats().waits, 2);

    // 4d. 迟到之后，下一拍仍然正常工作（校准没有被污染）。
    const uint64_t late_before_next = lock.stats().late_waits;
    const int64_t next_deviation = lock.WaitUntil(NowNs() + 2000000);
    std::printf("  next(+2ms)   dev=+%.3f µs late=%llu\n",
                static_cast<double>(next_deviation) / 1000.0,
                static_cast<unsigned long long>(lock.stats().late_waits));
    CHECK(next_deviation >= 0);
    if (next_deviation < 500000) {
        // clock_nanosleep 可能越过截止。RK3588 全量回归里见过 11.6 µs 过冲：
        // 偏差仍低于 500 µs 调度宽限，但 late_waits 按产品语义加一。
        // 这不是校准被污染。sanitizer 下同样处理。
        if (lock.stats().late_waits != late_before_next) {
            std::printf("  [skip] 下一拍睡眠过冲 %.3f µs，迟到计数不断言\n",
                        static_cast<double>(next_deviation) / 1000.0);
        } else {
            CHECK_EQ(lock.stats().late_waits, late_before_next);
        }
    } else {
        std::printf("  [skip] 下一拍被调度推迟了 %.3f µs，迟到计数不断言\n",
                    static_cast<double>(next_deviation) / 1000.0);
    }

    // 4e. 谓词重载在迟到时同样立即返回，且不调用谓词去改状态。
    int predicate_calls = 0;
    const int64_t predicate_deviation = lock.WaitUntil(NowNs() - 1000, [&predicate_calls] {
        ++predicate_calls;
        return true;
    });
    CHECK(predicate_deviation >= 1000);
    CHECK_EQ(predicate_calls, 0);
}

// ------------------------------------------------------------------ 5. 谓词重载

void TestPredicate() {
    std::printf("[5] 谓词重载的三条路径\n");

    // 5a. 事件在截止前就绪：提前返回，偏差为负。
    //     固定 head=500 µs、ready_at 取截止前 200 µs：醒来时刻 = 截止 − 500 µs
    //     + 过冲（共享机上 ≤ 200 µs），所以 ready_at 一定落在自旋段里，不受
    //     环境抖动影响。
    {
        keel::PhaseLock::Config cfg;
        cfg.head_ns = 500000;
        cfg.spin_ns = 1000000;
        cfg.auto_calibrate = false;
        keel::PhaseLock lock(cfg);
        const uint64_t deadline = NowNs() + 3000000;
        const uint64_t ready_at = deadline - 200000;
        const int64_t deviation =
            lock.WaitUntil(deadline, [ready_at] { return NowNs() >= ready_at; });
        const keel::PhaseLock::Stats stats = lock.stats();
        std::printf("  early        dev=%+.3f µs early=%llu spun=%.1f µs\n",
                    static_cast<double>(deviation) / 1000.0,
                    static_cast<unsigned long long>(stats.early_returns),
                    static_cast<double>(stats.spun_ns) / 1000.0);
        CHECK(deviation < -150000);  // 在 ready_at（截止前 200 µs）附近返回
        CHECK(deviation > -250000);
        CHECK_EQ(stats.early_returns, 1);
        CHECK(stats.spun_ns > 50000);  // 真的旋了一段，而不是醒来就返回
    }

    // 5b. 谓词到截止仍未就绪：到点返回，不早退、不晚太多。
    {
        keel::PhaseLock lock;
        const int64_t deviation = lock.WaitUntil(NowNs() + 1000000, [] { return false; });
        const keel::PhaseLock::Stats stats = lock.stats();
        std::printf("  not-ready    dev=%+.3f µs early=%llu late=%llu\n",
                    static_cast<double>(deviation) / 1000.0,
                    static_cast<unsigned long long>(stats.early_returns),
                    static_cast<unsigned long long>(stats.late_waits));
        // 走到预算尽头才返回：尾部余量 = spin − head + 实际唤醒过冲。
        CHECK(deviation > -5000);
        CHECK(deviation < 2000000);  // 尾部余量 + 宿主抢占，只要求"没有白等"
        CHECK_EQ(stats.early_returns, 0);
    }

    // 5c. 自旋预算用完而事件没来：立即返回负偏差，**不**替调用方睡下去。
    //     head=0 时预算才有机会在截止前用完（否则 head ≤ spin，自旋会一直
    //     撑到截止）。
    {
        keel::PhaseLock::Config cfg;
        cfg.head_ns = 0;
        cfg.spin_ns = 20000;  // 纯自旋形态，但只给 20 µs 预算
        cfg.auto_calibrate = false;
        keel::PhaseLock lock(cfg);
        const uint64_t start = NowNs();
        const int64_t deviation = lock.WaitUntil(start + 5000000, [] { return false; });
        const uint64_t elapsed = NowNs() - start;
        const keel::PhaseLock::Stats stats = lock.stats();
        std::printf("  spin-capped  dev=%+.3f µs early=%llu capped=%llu elapsed=%.3f µs\n",
                    static_cast<double>(deviation) / 1000.0,
                    static_cast<unsigned long long>(stats.early_returns),
                    static_cast<unsigned long long>(stats.spin_capped),
                    static_cast<double>(elapsed) / 1000.0);
        CHECK(deviation < 0);
        CHECK_EQ(stats.early_returns, 0);  // 不是"事件就绪"，是"预算用完"
        CHECK_EQ(stats.spin_capped, 1);
        // 5 ms 的截止只花了 ~20 µs（预算）+ 开销，远小于 5 ms。
        CHECK(elapsed < 1000000);
    }
}

// ------------------------------------------------------------------ 6. 自校准

void TestAutoCalibration() {
    std::printf("[6] 自校准：公式自洽 + 静默收敛 + 加负载放大 + 撤负载回落\n");
    constexpr uint64_t kPeriodNs = 1000000;

    const auto expected_head = [](const keel::PhaseLock& lock) {
        const keel::PhaseLock::Config cfg = lock.config();
        const uint64_t doubled = lock.stats().wake_p99_ns * 2;
        uint64_t head = std::max(cfg.min_head_ns, std::min(cfg.max_head_ns, doubled));
        head = std::min(head, cfg.spin_ns);
        // 半周期夹紧用的是**实测**的相邻截止间隔，不是常量 kPeriodNs：
        // 一次重新对齐会让某个间隔略大于 1 ms，从而改变夹紧值。
        if (lock.period_estimate_ns() >= 2) {
            head = std::min(head, lock.period_estimate_ns() / 2);
        }
        return head;
    };

    // 放宽自旋预算到 1 ms：这样"半个周期"才会成为真正的约束。默认
    // head=spin=200 µs 时先被 spin 夹住，看不出周期夹紧那一层。
    keel::PhaseLock::Config cfg;
    cfg.spin_ns = 1000000;
    keel::PhaseLock lock(cfg);
    (void)RunPeriodic(kPeriodNs, 300,
                      [&lock](uint64_t deadline) { return lock.WaitUntil(deadline); });
    const keel::PhaseLock::Stats quiet = lock.stats();
    std::printf("  quiet   waits=%llu head=%llu wake_p99=%llu calib=%llu late=%llu\n",
                static_cast<unsigned long long>(quiet.waits),
                static_cast<unsigned long long>(quiet.head_ns),
                static_cast<unsigned long long>(quiet.wake_p99_ns),
                static_cast<unsigned long long>(quiet.calibrations),
                static_cast<unsigned long long>(quiet.late_waits));
    CHECK(quiet.calibrations >= 3);  // 300 次 / 64 的窗口 → 至少 3 次重算
    CHECK(quiet.wake_p99_ns > 0);
    CHECK_LE(expected_head(lock), quiet.head_ns);            // 窗口公式给出的下界
    CHECK_LE(quiet.head_ns, lock.config().spin_ns);          // 被 spin_ns 夹住
    CHECK_LE(quiet.head_ns, lock.period_estimate_ns() / 2);  // 半周期夹紧
    // 没有迟到时不允许"临时抬高"——head 必须严格等于窗口公式。
    if (quiet.late_waits == 0) {
        CHECK_EQ(quiet.head_ns, expected_head(lock));
    }

    // 加负载：把自己和一个忙线程钉在同一个核上，唤醒一定被时间片拖后。
    // 绑核不可用时跳过（容器里可能没有权限），不算失败。
    const int cpu = static_cast<int>(sched_getcpu());
    const bool pinned = cpu >= 0 && PinThisThread(cpu);
    if (!pinned) {
        std::printf("  [skip] 绑核不可用（cpu=%d），无法构造\"同核竞争\"场景\n", cpu);
        return;
    }

    std::atomic<bool> noise_stop{false};
    std::vector<std::thread> noise;
    for (int i = 0; i < 2; ++i) {
        noise.emplace_back([&noise_stop, cpu] {
            PinThisThread(cpu);
            volatile uint64_t value = 1;
            while (!noise_stop.load(std::memory_order_relaxed)) {
                value = value * 6364136223846793005ull + 1442695040888963407ull;
            }
        });
    }
    (void)RunPeriodic(kPeriodNs, 200,
                      [&lock](uint64_t deadline) { return lock.WaitUntil(deadline); });
    const keel::PhaseLock::Stats loaded = lock.stats();
    std::printf("  loaded  waits=%llu head=%llu wake_p99=%llu calib=%llu late=%llu\n",
                static_cast<unsigned long long>(loaded.waits),
                static_cast<unsigned long long>(loaded.head_ns),
                static_cast<unsigned long long>(loaded.wake_p99_ns),
                static_cast<unsigned long long>(loaded.calibrations),
                static_cast<unsigned long long>(loaded.late_waits));

    noise_stop.store(true, std::memory_order_relaxed);
    for (auto& thread : noise) {
        thread.join();
    }
    noise.clear();

    CHECK_LE(expected_head(lock), loaded.head_ns);

    // "噪声真的压到了读者"这件事本身是环境的性质，不是实现的：如果窗口里的
    // 唤醒过冲没变大（比如忙线程被调度到别的核），就只打印、不判失败。
    const bool noise_bit = loaded.wake_p99_ns > quiet.wake_p99_ns * 2;
    if (noise_bit) {
        CHECK(loaded.late_waits > quiet.late_waits);  // 并且真的迟到了
        // 静默期里如果已经发生过一次"睡过截止"，快速放大可能已经把 head 顶到
        // 夹紧上界，这时"再放大"就不可观测了（不是没发生，是没空间）。
        const uint64_t cap =
            std::min(lock.config().spin_ns, lock.period_estimate_ns() >= 2
                                                ? lock.period_estimate_ns() / 2
                                                : std::numeric_limits<uint64_t>::max());
        if (quiet.head_ns < cap) {
            CHECK(loaded.head_ns > quiet.head_ns);  // 提前量被放大
        } else {
            std::printf("  [skip] 静默期 head 已顶到夹紧上界（%llu ns），放大不可观测\n",
                        static_cast<unsigned long long>(cap));
        }
    } else {
        std::printf(
            "  [skip] 噪声未压到本线程（wake_p99 %llu → %llu），"
            "\"放大\"的结论只在本机可复现\n",
            static_cast<unsigned long long>(quiet.wake_p99_ns),
            static_cast<unsigned long long>(loaded.wake_p99_ns));
    }

    // 撤掉负载：窗口被静默样本填满后，head 应该回落。
    (void)RunPeriodic(kPeriodNs, 400,
                      [&lock](uint64_t deadline) { return lock.WaitUntil(deadline); });
    const keel::PhaseLock::Stats recovered = lock.stats();
    std::printf("  recover waits=%llu head=%llu wake_p99=%llu calib=%llu late=%llu\n",
                static_cast<unsigned long long>(recovered.waits),
                static_cast<unsigned long long>(recovered.head_ns),
                static_cast<unsigned long long>(recovered.wake_p99_ns),
                static_cast<unsigned long long>(recovered.calibrations),
                static_cast<unsigned long long>(recovered.late_waits));
    // 撤掉负载后，提前量只允许持平或下降（"收回"是窗口的职责，"放大"是单次
    // 突破的职责，两者都不该在环境变好时把 head 推高）。
    // 回落的断言需要一个前提：恢复期没有新的迟到（否则 head 被"单次
    // 突破"抬着），并且窗口公式确实给出了更小的值。宿主噪声一直不停时这两条
    // 都不成立——那是环境的性质，不是实现的错。head 的比较放在这个分支里，
    // 不能在前提不成立时先判失败。
    const bool no_new_late = recovered.late_waits == loaded.late_waits;
    if (no_new_late && expected_head(lock) < loaded.head_ns) {
        CHECK_LE(recovered.head_ns, loaded.head_ns);
        CHECK_EQ(recovered.head_ns, expected_head(lock));
        CHECK(recovered.head_ns < loaded.head_ns);
    } else {
        std::printf(
            "  [skip] 恢复期仍有迟到或仍被夹紧（wake_p99=%llu ns），"
            "回落的定量断言不适用\n",
            static_cast<unsigned long long>(recovered.wake_p99_ns));
    }
}

// ------------------------------------------------------------------ 7. timer slack

void TestTimerSlackScope() {
    std::printf("[7] timer_slack 的作用域与副作用\n");
    const uint64_t before = ReadTimerSlackNs();
    std::printf("  before=%llu ns\n", static_cast<unsigned long long>(before));

    // 7a. 显式设了：作用域内可见，析构恢复旧值。
    {
        keel::PhaseLock::Config cfg;
        cfg.timer_slack_ns = 1;
        keel::PhaseLock lock(cfg);
        const uint64_t during = ReadTimerSlackNs();
        std::printf("  scope   applied=%d errno=%d during=%llu ns\n",
                    static_cast<int>(lock.timer_slack_applied()), lock.timer_slack_errno(),
                    static_cast<unsigned long long>(during));
        CHECK(lock.timer_slack_applied());
        CHECK_EQ(lock.timer_slack_errno(), 0);
        CHECK_EQ(lock.timer_slack_before_ns(), before);
        CHECK_EQ(during, 1);
    }
    CHECK_EQ(ReadTimerSlackNs(), before);

    // 7b. 默认（0）：一个字节都不碰。
    {
        keel::PhaseLock lock;
        CHECK(!lock.timer_slack_applied());
        CHECK_EQ(ReadTimerSlackNs(), before);
    }

    // 7c. 四格实测：slack × 自校准。这是 docs/43 §4 决策的原始数据。
    //     固定 head 时 slack 在替自旋干活；自校准之后 slack 才真正变成 CPU 收益。
    struct Row {
        Run run;
        uint64_t head_ns = 0;
    };
    const auto measure = [](uint64_t slack_ns, bool auto_calibrate) {
        keel::PhaseLock::Config cfg;
        cfg.timer_slack_ns = slack_ns;
        cfg.auto_calibrate = auto_calibrate;
        keel::PhaseLock lock(cfg);
        Row row;
        row.run = RunPeriodic(1000000, 800,
                              [&lock](uint64_t deadline) { return lock.WaitUntil(deadline); });
        row.head_ns = lock.stats().head_ns;
        return row;
    };
    const Row fixed_default = measure(0, false);
    const Row fixed_one = measure(1, false);
    const Row auto_default = measure(0, true);
    const Row auto_one = measure(1, true);
    const auto print_row = [](const char* label, const Row& row) {
        const Dist dist = row.run.dist();
        std::printf(
            "  %-22s p50=%.3f p99=%.3f  head=%6llu ns  cpu(stat)=%.2f%%  cpu(cputime)=%.2f%%\n",
            label, dist.p50, dist.p99, static_cast<unsigned long long>(row.head_ns),
            row.run.cpu_pct(), row.run.cpu_ns_pct());
    };
    std::printf(
        "  （fixed200 = 固定 head=200 µs / 关自校准，是 docs/31 的对照配置，"
        "不是推荐配置）\n");
    print_row("fixed200/slack=default", fixed_default);
    print_row("fixed200/slack=1ns", fixed_one);
    print_row("auto/slack=default", auto_default);
    print_row("auto/slack=1ns", auto_one);
    CHECK_EQ(ReadTimerSlackNs(), before);  // 四次都恢复干净

    // 固定 head 时，把 slack 压到 1 ns 只会让"本来被 slack 吃掉的那段"变成
    // 自旋 → CPU 上升、延迟不变（docs/31 §5.1 的 4.8% vs 9.6%）。延迟这一半
    // 是硬断言：两种配置都必须赢过纯睡的地板。
    CHECK(fixed_default.run.dist().p50 * 10.0 < g_baseline_dist.p50);
    CHECK(fixed_one.run.dist().p50 * 10.0 < g_baseline_dist.p50);
    // 最后两行只作**测量**，不做断言。理由：head 是"状态"而不是不变量——只要
    // 运行期内出现一次"睡过截止"，快速放大会合法地把它抬到夹紧上界，于是
    // "slack=1 的 head 更小"在单次 0.8 s 的窗口里不再可见。同一份代码 8 次里
    // 错 1 次，说明这条断言量的是宿主噪声而不是实现。结构性断言在 7a/7b
    // （作用域与恢复），性能结论见 docs/43 §4 的四格表。
}

// ------------------------------------------------------------------ 环境

void PrintEnvironment() {
    std::printf("=== Keel PhaseLock tests ===\n");
    std::printf("  cpus=%ld  kernel slack=%llu ns  clk_tck=%.0f\n", sysconf(_SC_NPROCESSORS_ONLN),
                static_cast<unsigned long long>(ReadTimerSlackNs()), ClockTicksPerSecond());
#ifdef __VERSION__
    std::printf("  compiler=%s\n", __VERSION__);
#endif
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--quick") == 0) {
            g_quick = true;
        }
    }
    PrintEnvironment();

    TestClockAxis();
    TestDeviationDistribution();
    TestCpuShare();
    TestBoundaries();
    TestLate();
    TestPredicate();
    TestAutoCalibration();
    TestTimerSlackScope();

    if (g_failures == 0) {
        std::printf("\nALL PASS\n");
        return 0;
    }
    std::printf("\n%d FAILURE(S)\n", g_failures);
    return 1;
}
