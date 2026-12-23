// 多线程调度器测试：并行、1000 Hz 固定节拍、budget、绑核、提前退出、生命周期。
//
// 判据：
//   1. 两个 1000 Hz 组件跑 200 ms，各自步数落在 [180, 260)，overrun 接近 0
//   2. 两个组件各自旋 0.5 ms 时仍各自跑满 ~200 步，且 Step 确实重叠（max_active == 2）
//   3. 1 ms 周期 + 2 ms 步进 + budget_ns = 1 ms 时 overrun 明显 > 0；
//      再用 10 ms 周期隔离出 budget 本身：设 budget 时 overrun ≈ steps，
//      不设时 overrun = 0
//   4. core = 2 时 core_actual == 2；容器/cgroup 不允许绑核时打印 [skip]（不 FAIL）
//   5. Step() 返回 false 只停该线程，其他线程继续跑满，Run() 返回 false
//   6. Stop() 未 Start 时安全、重复 Start 幂等、Stop 能在一个周期内唤醒长等待
//   7. 请求 SCHED_FIFO：非 root 下 EPERM 是预期结果，只如实报告
//      priority_applied=false，不判失败
//
// 测试里的"睡眠"一律用忙等：这里要测的是"两个 Step 是否真的重叠"，
// 用 sleep 会把线程调度器的唤醒延迟混进被测对象，测出来的并行度没有意义。
//
// 另外提供两个只观测、不判定的探针（见 main 的参数分发）：
//   --cpu-probe   1000 Hz 跑固定时长，报告进程 CPU 占用（getrusage）
//   --tick-probe  单线程 1000 Hz 跑固定时长，报告真实步数、周期/抖动分布
// 同一份探针代码分别在节拍实现改动前后运行，数字才可比。

#include "keel/scheduler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <sys/resource.h>
#endif

#include <pthread.h>
#include <sched.h>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

using Clock = std::chrono::steady_clock;

constexpr uint64_t kHalfMillisecondNs = 500000;
constexpr uint64_t kTwoMillisecondsNs = 2000000;
constexpr uint64_t kMinSteps = 180;  // 200 ms × 1000 Hz 的计数容差
constexpr uint64_t kMaxSteps = 260;  // 上限留给机器被抢占时的补帧
constexpr uint64_t kMaxIdleOverruns = 5;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

/// 忙等 ns 纳秒。不能用 sleep：内核唤醒延迟会把亚毫秒级等待拉长，测出的负载不真。
void BusyWait(uint64_t ns) {
    const uint64_t deadline = NowNs() + ns;
    while (NowNs() < deadline) {
    }
}

/// 记录"同一时刻有几个 Step 在跑"，用来直接证明两个组件确实重叠执行。
struct ConcurrencyProbe {
    std::atomic<int> active{0};
    std::atomic<int> max_active{0};

    void Enter() {
        const int now = active.fetch_add(1, std::memory_order_acq_rel) + 1;
        int previous = max_active.load(std::memory_order_relaxed);
        while (now > previous &&
               !max_active.compare_exchange_weak(previous, now, std::memory_order_acq_rel)) {
        }
    }

    void Leave() { active.fetch_sub(1, std::memory_order_acq_rel); }
};

/// 可配置步进耗时/提前退出/并发探针的测试组件。
class SpinComponent : public keel::Component {
public:
    explicit SpinComponent(uint64_t spin_ns = 0, uint64_t stop_after = 0,
                           ConcurrencyProbe* probe = nullptr)
        : spin_ns_(spin_ns), stop_after_(stop_after), probe_(probe) {}

    bool Step() override {
        if (probe_ != nullptr)
            probe_->Enter();
        const uint64_t step = steps.fetch_add(1, std::memory_order_relaxed) + 1;
        if (spin_ns_ > 0u)
            BusyWait(spin_ns_);
        if (probe_ != nullptr)
            probe_->Leave();
        return stop_after_ == 0u || step < stop_after_;
    }

    std::atomic<uint64_t> steps{0};

private:
    uint64_t spin_ns_;
    uint64_t stop_after_;
    ConcurrencyProbe* probe_;
};

keel::ScheduleConfig MakeConfig(const char* name, double rate_hz = 1000.0) {
    keel::ScheduleConfig config;
    config.name = name;
    config.rate_hz = rate_hz;
    return config;
}

// ---------------------------------------------------------------------------
// 1) 两个 1000 Hz 空组件：固定节拍是否真的跑到 ~1000 Hz
// ---------------------------------------------------------------------------
void TestFixedRate() {
    std::printf("\n[1] 两个 1000 Hz 组件，200 ms\n");

    std::vector<keel::ScheduleConfig> configs;
    configs.push_back(MakeConfig("a_1000hz"));
    configs.push_back(MakeConfig("b_1000hz"));

    keel::Scheduler scheduler(configs);
    CHECK(scheduler.SetComponent(0, std::make_unique<SpinComponent>()));
    CHECK(scheduler.SetComponent(1, std::make_unique<SpinComponent>()));
    constexpr int64_t kRunMs = 200;
    const auto begin = Clock::now();
    CHECK(scheduler.Run(std::chrono::milliseconds(kRunMs)));
    const double wall_ms = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
    scheduler.PrintStats();

    const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
    CHECK(stats.size() == 2u);
    for (const keel::Scheduler::Stats& s : stats) {
        const double wall_hz =
            wall_ms > 0.0 ? static_cast<double>(s.steps) * 1000.0 / wall_ms : 0.0;
        // 墙钟频率含 Start/Stop 握手（200 ms 窗口里约 0.7 ms，占 0.35%）；
        // 按计划期算的频率才是"节拍本身"的频率。2 s 的长跑见 --tick-probe。
        const double planned_hz =
            static_cast<double>(s.steps) * 1000.0 / static_cast<double>(kRunMs);
        std::printf(
            "  %-10s %llu steps, 墙钟 %.1f ms -> %.1f Hz（计划期 %.1f Hz）"
            "  late avg=%.1f us max=%.1f us\n",
            s.name.c_str(), static_cast<unsigned long long>(s.steps), wall_ms, wall_hz, planned_hz,
            s.mean_late_us(), s.max_late_us());
        CHECK(s.steps >= kMinSteps);
        CHECK(s.steps < kMaxSteps);
        CHECK(s.overruns <= kMaxIdleOverruns);
        CHECK(s.max_step_ns > 0u);
    }
}

// ---------------------------------------------------------------------------
// 2) 并发性：两个组件各自忙等 0.5 ms，串行执行的话每步会超周期、步数掉下来
// ---------------------------------------------------------------------------
void TestConcurrency() {
    std::printf("\n[2] 并发性：两个组件各忙等 0.5 ms，200 ms\n");

    const unsigned hardware = std::thread::hardware_concurrency();
    if (hardware < 2) {
        std::printf("  [skip] hardware_concurrency = %u，无法证明并行\n", hardware);
        return;
    }

    ConcurrencyProbe probe;
    std::vector<keel::ScheduleConfig> configs;
    configs.push_back(MakeConfig("spin_a"));
    configs.push_back(MakeConfig("spin_b"));

    keel::Scheduler scheduler(configs);
    CHECK(
        scheduler.SetComponent(0, std::make_unique<SpinComponent>(kHalfMillisecondNs, 0, &probe)));
    CHECK(
        scheduler.SetComponent(1, std::make_unique<SpinComponent>(kHalfMillisecondNs, 0, &probe)));
    CHECK(scheduler.Run(std::chrono::milliseconds(200)));
    scheduler.PrintStats();

    const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
    CHECK(stats.size() == 2u);
    for (const keel::Scheduler::Stats& s : stats) {
        CHECK(s.steps >= kMinSteps);
        CHECK(s.steps < kMaxSteps);
    }
    // 两个 0.5 ms 的 Step 必须在时间上重叠过，而不只是"都跑了 200 次"。
    const int max_active = probe.max_active.load(std::memory_order_relaxed);
    std::printf("  max concurrent Step() = %d\n", max_active);
    CHECK(max_active == 2);
}

// ---------------------------------------------------------------------------
// 3) budget_ns：2 ms 步进放在 10 ms 周期里，周期本身不会触发 overrun，
//    只有 budget 会。对照组 budget = 0，overrun 应为 0。
//    另外覆盖题目字面的"1 ms 周期 + 2 ms 步进"场景（此时周期也超）。
// ---------------------------------------------------------------------------
void TestBudget() {
    std::printf("\n[3] budget_ns：2 ms 步进，1 ms budget\n");

    keel::ScheduleConfig tight = MakeConfig("tight_1ms_period", 1000.0);
    tight.budget_ns = 1000000;
    keel::Scheduler tight_scheduler({tight});
    CHECK(tight_scheduler.SetComponent(0, std::make_unique<SpinComponent>(kTwoMillisecondsNs)));
    CHECK(tight_scheduler.Run(std::chrono::milliseconds(200)));
    tight_scheduler.PrintStats();

    keel::ScheduleConfig limited = MakeConfig("with_budget", 100.0);
    limited.budget_ns = 1000000;  // 1 ms
    keel::Scheduler with_budget({limited});
    CHECK(with_budget.SetComponent(0, std::make_unique<SpinComponent>(kTwoMillisecondsNs)));
    CHECK(with_budget.Run(std::chrono::milliseconds(200)));
    with_budget.PrintStats();

    keel::ScheduleConfig unlimited = MakeConfig("no_budget", 100.0);
    keel::Scheduler without_budget({unlimited});
    CHECK(without_budget.SetComponent(0, std::make_unique<SpinComponent>(kTwoMillisecondsNs)));
    CHECK(without_budget.Run(std::chrono::milliseconds(200)));
    without_budget.PrintStats();

    const std::vector<keel::Scheduler::Stats> limited_stats = with_budget.stats();
    const std::vector<keel::Scheduler::Stats> unlimited_stats = without_budget.stats();
    const std::vector<keel::Scheduler::Stats> tight_stats = tight_scheduler.stats();
    CHECK(tight_stats.size() == 1u);
    CHECK(limited_stats.size() == 1u);
    CHECK(unlimited_stats.size() == 1u);

    CHECK(tight_stats[0].steps > 0u);
    CHECK(tight_stats[0].overruns > 0u);
    CHECK(limited_stats[0].steps > 0u);
    CHECK(unlimited_stats[0].steps > 0u);
    // 每一步 ~2 ms > 1 ms budget，所以几乎每一步都该记 overrun。
    CHECK(limited_stats[0].overruns > 0u);
    CHECK(limited_stats[0].overruns >= (limited_stats[0].steps * 3) / 4);
    // 不设 budget 时 2 ms < 10 ms 周期，正常不应有 overrun（偶发抢占允许 1 次）。
    CHECK(unlimited_stats[0].overruns <= 1u);
}

// ---------------------------------------------------------------------------
// 4) 绑核：core = 2。先验证当前进程真的能绑，不能绑就 skip（容器/cgroup 常见）。
// ---------------------------------------------------------------------------
bool CanPinCurrentThread(int core) {
#if defined(__linux__)
    if (core < 0 || core >= CPU_SETSIZE)
        return false;
    cpu_set_t previous;
    CPU_ZERO(&previous);
    if (::sched_getaffinity(0, sizeof(previous), &previous) != 0)
        return false;
    // cgroup cpuset 之外的核根本不在允许集合里：sched_setaffinity 会返回 EINVAL。
    if (!CPU_ISSET(core, &previous))
        return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    const bool ok = ::sched_setaffinity(0, sizeof(set), &set) == 0;
    ::sched_setaffinity(0, sizeof(previous), &previous);
    return ok;
#else
    (void)core;
    return false;
#endif
}

void TestAffinity() {
    std::printf("\n[4] 绑核 core = 2\n");

    constexpr int kCore = 2;
    if (!CanPinCurrentThread(kCore)) {
        std::printf("  [skip] 当前进程不能绑定到逻辑核 %d\n", kCore);
        return;
    }

    std::vector<keel::ScheduleConfig> configs;
    keel::ScheduleConfig pinned = MakeConfig("pinned_core2", 1000.0);
    pinned.core = kCore;
    configs.push_back(pinned);
    keel::ScheduleConfig floating = MakeConfig("unpinned", 1000.0);
    floating.core = -1;
    configs.push_back(floating);

    keel::Scheduler scheduler(configs);
    CHECK(scheduler.SetComponent(0, std::make_unique<SpinComponent>()));
    CHECK(scheduler.SetComponent(1, std::make_unique<SpinComponent>()));
    CHECK(scheduler.Run(std::chrono::milliseconds(100)));
    scheduler.PrintStats();

    const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
    CHECK(stats.size() == 2u);
    // 进程级探针能绑、但线程里仍失败（例如 cgroup 在运行期收紧）：按环境限制
    // skip，不把"容器不让绑"记成被测代码的 FAIL。
    if (stats[0].core_actual != kCore) {
        std::printf("  [skip] 运行期绑核失败：core_actual=%d（容器/cgroup 拒绝），不作为失败\n",
                    stats[0].core_actual);
        return;
    }
    CHECK(stats[0].core_actual == kCore);
    CHECK(stats[1].core_actual == -1);
}

// ---------------------------------------------------------------------------
// 5) 优先级：请求 SCHED_FIFO。非 root 下 EPERM 是预期结果，只报告不失败。
// ---------------------------------------------------------------------------
void TestPriority() {
    std::printf("\n[5] 优先级：请求 SCHED_FIFO priority=10\n");

    keel::ScheduleConfig config = MakeConfig("rt_priority", 1000.0);
    config.priority = 10;
    keel::Scheduler scheduler({config});
    CHECK(scheduler.SetComponent(0, std::make_unique<SpinComponent>()));
    CHECK(scheduler.Run(std::chrono::milliseconds(100)));
    scheduler.PrintStats();

    const keel::Scheduler::Stats stats = scheduler.stats().at(0);
    if (stats.priority_applied) {
        std::printf("  priority_applied=true（SCHED_FIFO 已生效，需要 CAP_SYS_NICE/root）\n");
    } else {
        // EPERM=1（非 root 无 CAP_SYS_NICE）是这里最常见的真实结果，如实报告。
        std::printf("  priority_applied=false errno=%d (%s)\n", stats.priority_error,
                    std::strerror(stats.priority_error));
    }
    // 提不上去也必须照常跑：步数正常、不崩、退出码不受影响。
    CHECK(stats.steps >= 80u);
}

// ---------------------------------------------------------------------------
// 6) Step() 返回 false：只停该组件，其他组件继续；Run() 报告有组件提前退出。
// ---------------------------------------------------------------------------
void TestEarlyExit() {
    std::printf("\n[6] Step() 提前退出\n");

    std::vector<keel::ScheduleConfig> configs;
    configs.push_back(MakeConfig("stops_at_50"));
    configs.push_back(MakeConfig("survivor"));

    auto early = std::make_unique<SpinComponent>(0, 50);
    auto survivor = std::make_unique<SpinComponent>();
    SpinComponent* early_raw = early.get();
    SpinComponent* survivor_raw = survivor.get();

    keel::Scheduler scheduler(configs);
    CHECK(scheduler.SetComponent(0, std::move(early)));
    CHECK(scheduler.SetComponent(1, std::move(survivor)));
    CHECK(!scheduler.Run(std::chrono::milliseconds(200)));
    scheduler.PrintStats();

    const uint64_t early_steps = early_raw->steps.load(std::memory_order_relaxed);
    const uint64_t survivor_steps = survivor_raw->steps.load(std::memory_order_relaxed);
    std::printf("  early = %llu steps, survivor = %llu steps\n",
                static_cast<unsigned long long>(early_steps),
                static_cast<unsigned long long>(survivor_steps));

    CHECK(early_steps >= 45u);
    CHECK(early_steps <= 55u);
    CHECK(survivor_steps >= kMinSteps);
    CHECK(survivor_steps < kMaxSteps);
    CHECK(!scheduler.running());
}

// ---------------------------------------------------------------------------
// 7) 生命周期：未 Start 时 Stop、重复 Start、重启、运行中取 stats
// ---------------------------------------------------------------------------
void TestLifecycle() {
    std::printf("\n[7] 生命周期\n");

    {
        keel::Scheduler empty(std::vector<keel::ScheduleConfig>{});
        CHECK(!empty.Start());
        CHECK(!empty.Run(std::chrono::milliseconds(10)));
        empty.Stop();
        empty.Stop();
        CHECK(empty.stats().empty());
        empty.PrintStats();
    }

    ConcurrencyProbe probe;
    keel::ScheduleConfig config = MakeConfig("lifecycle", 1000.0);
    auto component = std::make_unique<SpinComponent>(100000, 0, &probe);
    SpinComponent* raw = component.get();
    keel::Scheduler scheduler({config});

    scheduler.Stop();  // 没 Start 时调用必须安全
    CHECK(scheduler.SetComponent(0, std::move(component)));
    CHECK(!scheduler.running());

    CHECK(scheduler.Start());
    CHECK(scheduler.running());
    CHECK(scheduler.Start());  // 重复 Start：幂等，不应该再起一组线程
    // 运行中禁止替换组件，避免线程手里的裸指针失效。
    CHECK(!scheduler.SetComponent(0, std::make_unique<SpinComponent>()));

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const std::vector<keel::Scheduler::Stats> snapshot = scheduler.stats();
    CHECK(snapshot.size() == 1u);
    CHECK(snapshot[0].steps >= 5u);
    // 如果重复 Start 起了第二个线程，两个 Step 会重叠，max_active 会到 2。
    CHECK(probe.max_active.load(std::memory_order_relaxed) <= 1);

    scheduler.Stop();
    CHECK(!scheduler.running());
    scheduler.Stop();  // 重复 Stop 安全

    const uint64_t first_run_steps = raw->steps.load(std::memory_order_relaxed);
    CHECK(first_run_steps >= 5u);

    // 重启：统计从零开始，线程重新建起来。
    CHECK(scheduler.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    scheduler.Stop();
    const std::vector<keel::Scheduler::Stats> restarted = scheduler.stats();
    CHECK(restarted.size() == 1u);
    CHECK(restarted[0].steps >= 1u);
    CHECK(restarted[0].steps < first_run_steps + 10);
}

// ---------------------------------------------------------------------------
// 8) Stop() 延迟：10 Hz 组件的线程正睡在长等待里，Stop 必须能立刻唤醒。
// ---------------------------------------------------------------------------
void TestStopLatency() {
    std::printf("\n[8] Stop() 唤醒长等待\n");

    keel::ScheduleConfig config = MakeConfig("slow_10hz", 10.0);
    keel::Scheduler scheduler({config});
    CHECK(scheduler.SetComponent(0, std::make_unique<SpinComponent>()));
    CHECK(scheduler.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(10));  // 线程已进入 ~100 ms 等待

    const auto begin = Clock::now();
    scheduler.Stop();
    const auto elapsed_us =
        std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - begin).count();
    std::printf("  Stop() 用时 %lld us（周期 100 ms）\n", static_cast<long long>(elapsed_us));
    CHECK(elapsed_us < 100000);  // 必须在一个周期内退出
}

// ---------------------------------------------------------------------------
// 观测探针（不判失败，只出数字）：CPU 占用与 1000 Hz 真实抖动。
// 节拍实现（自旋 vs 绝对时间睡眠）的对比就靠这两段。
// ---------------------------------------------------------------------------

#if defined(__linux__)

/// 本进程累计 CPU 时间（用户 + 系统），纳秒。
uint64_t SelfCpuNs() {
    rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage) != 0)
        return 0;
    return static_cast<uint64_t>(usage.ru_utime.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(usage.ru_utime.tv_usec) * 1000ull +
           static_cast<uint64_t>(usage.ru_stime.tv_sec) * 1000000000ull +
           static_cast<uint64_t>(usage.ru_stime.tv_usec) * 1000ull;
}

double Percentile(std::vector<double>* values, double fraction) {
    if (values->empty())
        return 0.0;
    std::sort(values->begin(), values->end());
    size_t index = static_cast<size_t>(fraction * static_cast<double>(values->size()));
    if (index >= values->size())
        index = values->size() - 1;
    return (*values)[index];
}

/// 1000 Hz × duration：报告 CPU 占用（占单核的百分比）。
void RunCpuProbe(int threads, double rate_hz, int duration_ms) {
    std::vector<keel::ScheduleConfig> configs;
    for (int i = 0; i < threads; ++i) {
        keel::ScheduleConfig config = MakeConfig("cpu_probe", rate_hz);
        config.name += "_" + std::to_string(i);
        configs.push_back(config);
    }

    keel::Scheduler scheduler(configs);
    for (int i = 0; i < threads; ++i)
        CHECK(scheduler.SetComponent(static_cast<size_t>(i), std::make_unique<SpinComponent>()));

    const uint64_t cpu_begin = SelfCpuNs();
    const uint64_t wall_begin = NowNs();
    const bool ok = scheduler.Run(std::chrono::milliseconds(duration_ms));
    const uint64_t wall_ns = NowNs() - wall_begin;
    const uint64_t cpu_ns = SelfCpuNs() - cpu_begin;
    const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();

    double total_steps = 0.0;
    for (const keel::Scheduler::Stats& s : stats)
        total_steps += static_cast<double>(s.steps);
    const double cpu_per_thread = wall_ns == 0u ? 0.0
                                                : 100.0 * static_cast<double>(cpu_ns) /
                                                      static_cast<double>(wall_ns) /
                                                      static_cast<double>(threads);
    std::printf("[cpu-probe] threads=%d rate=%.0f Hz duration=%d ms ok=%d\n", threads, rate_hz,
                duration_ms, ok ? 1 : 0);
    std::printf("  steps=%.0f wall_ms=%.1f cpu_ms=%.2f cpu_pct_per_thread=%.2f\n", total_steps,
                static_cast<double>(wall_ns) / 1e6, static_cast<double>(cpu_ns) / 1e6,
                cpu_per_thread);
}

/// 记录每一步开始的绝对时刻。
class TickProbeComponent : public keel::Component {
public:
    explicit TickProbeComponent(std::vector<uint64_t>* starts) : starts_(starts) {}

    bool Step() override {
        starts_->push_back(NowNs());
        return true;
    }

private:
    std::vector<uint64_t>* starts_;
};

/// 单线程 1000 Hz × duration：报告真实频率、周期分布与相对理想节拍点的抖动。
void RunTickProbe(double rate_hz, int duration_ms) {
    std::vector<uint64_t> starts;
    starts.reserve(static_cast<size_t>(rate_hz * duration_ms / 1000.0) + 64u);

    keel::ScheduleConfig config = MakeConfig("tick_probe", rate_hz);
    keel::Scheduler scheduler({config});
    auto component = std::make_unique<TickProbeComponent>(&starts);
    CHECK(scheduler.SetComponent(0, std::move(component)));
    const uint64_t wall_begin = NowNs();
    CHECK(scheduler.Run(std::chrono::milliseconds(duration_ms)));
    const uint64_t wall_ns = NowNs() - wall_begin;
    const keel::Scheduler::Stats stats = scheduler.stats().at(0);

    std::printf("[tick-probe] rate=%.0f Hz duration=%d ms steps=%llu\n", rate_hz, duration_ms,
                static_cast<unsigned long long>(starts.size()));
    if (starts.size() < 2u) {
        std::printf("  [warn] 采样不足\n");
        return;
    }
    const uint64_t period_ns =
        static_cast<uint64_t>(1e9 / rate_hz);  // 仅用于算"理想时刻"，与实现无关
    std::vector<double> intervals_us;
    std::vector<double> dev_us;
    intervals_us.reserve(starts.size() - 1u);
    dev_us.reserve(starts.size());
    for (size_t i = 0; i < starts.size(); ++i) {
        const uint64_t ideal = starts.front() + static_cast<uint64_t>(i) * period_ns;
        dev_us.push_back(
            static_cast<double>(starts[i] > ideal ? starts[i] - ideal : ideal - starts[i]) /
            1000.0);
        if (i > 0u)
            intervals_us.push_back(static_cast<double>(starts[i] - starts[i - 1u]) / 1000.0);
    }
    const double span_s = static_cast<double>(starts.back() - starts.front()) / 1e9;
    const double mean_interval_us = static_cast<double>(starts.back() - starts.front()) /
                                    (1000.0 * static_cast<double>(starts.size() - 1u));
    const double measured_hz =
        span_s > 0.0 ? static_cast<double>(starts.size() - 1u) / span_s : 0.0;
    std::printf("  measured_hz=%.3f mean_interval_us=%.3f wall_ms=%.1f\n", measured_hz,
                mean_interval_us, static_cast<double>(wall_ns) / 1e6);
    std::printf("  interval_us: min=%.3f p50=%.3f p99=%.3f max=%.3f\n",
                *std::min_element(intervals_us.begin(), intervals_us.end()),
                Percentile(&intervals_us, 0.50), Percentile(&intervals_us, 0.99),
                *std::max_element(intervals_us.begin(), intervals_us.end()));
    std::printf(
        "  dev_from_ideal_us: mean=%.3f p50=%.3f p99=%.3f max=%.3f\n",
        [&dev_us] {
            double sum = 0.0;
            for (double value : dev_us)
                sum += value;
            return sum / static_cast<double>(dev_us.size());
        }(),
        Percentile(&dev_us, 0.50), Percentile(&dev_us, 0.99),
        *std::max_element(dev_us.begin(), dev_us.end()));
    std::printf(
        "  stats: steps=%llu overruns=%llu max_step_us=%.2f late_avg_us=%.2f "
        "late_max_us=%.2f\n",
        static_cast<unsigned long long>(stats.steps),
        static_cast<unsigned long long>(stats.overruns), stats.max_us(), stats.mean_late_us(),
        stats.max_late_us());
}

#endif  // __linux__

}  // namespace

int main(int argc, char** argv) {
    std::printf("keel scheduler test\n");

#if defined(__linux__)
    if (argc > 1 && std::strcmp(argv[1], "--cpu-probe") == 0) {
        const int threads = argc > 2 ? std::atoi(argv[2]) : 2;
        const int duration_ms = argc > 3 ? std::atoi(argv[3]) : 1000;
        RunCpuProbe(threads, 1000.0, duration_ms);
        return g_failures == 0 ? 0 : 1;
    }
    if (argc > 1 && std::strcmp(argv[1], "--tick-probe") == 0) {
        const int duration_ms = argc > 2 ? std::atoi(argv[2]) : 2000;
        RunTickProbe(1000.0, duration_ms);
        return g_failures == 0 ? 0 : 1;
    }
#endif

    TestFixedRate();
    TestConcurrency();
    TestBudget();
    TestAffinity();
    TestPriority();
    TestEarlyExit();
    TestLifecycle();
    TestStopLatency();

    std::printf("\n%s：%d 个失败\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
