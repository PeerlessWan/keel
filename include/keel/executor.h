// Keel 执行模型：组件、执行器。
//
// 这是"中间件"区别于"共享内存库"的地方：用户写 Component::Step()，
// 执行器负责按周期驱动、统计、优雅退出。
//
// 当前实现刻意最小：
//   - 单线程执行器（组件共享一个线程），确定性最好但不够快
//   - 固定周期驱动（TimeTriggered 的雏形）
//   - 每个组件记录步数、超期次数、最大耗时
//
// 节拍（Linux）：睡到**绝对**周期点，用 clock_nanosleep(CLOCK_MONOTONIC,
// TIMER_ABSTIME)。hrtimer 的绝对睡眠精度足够毫秒级周期，不需要"长睡一截再
// 自旋补齐"——那种写法在 Linux 上只会把一个核烧满。分片（detail::
// kSleepChunkNs）只为让 Stop()/退出能在一个毫秒级延迟内打断等待。
//
// 与 phase.h 的分工（决策见 docs/24-phase-lock.md §7）：
//   本文件的 detail::SleepUntil 是"不知道事件到达时刻"的**通用节拍**——纯睡、
//   零自旋、分片可打断。它服务于执行器的固定周期（节拍本身就是截止时刻）。
//   已知下一条数据的到达时刻时（周期性消费者的相位锁定），用 keel::PhaseLock：
//   先睡到"到达 − head"再自旋，把内核唤醒延迟挪进自旋窗。两个 API 共用
//   CLOCK_MONOTONIC 一条时间轴（steady_clock 在 Linux 上就是它），截止时刻可以
//   直接互换，所以是分工而不是两套互不相干的节拍。
//   这里**不**加自旋：Executor 的默认使用者没有独占核，自旋会把每个默认应用
//   变成一个吃满核的忙等（docs/20 §5.6a 的实测）。
//
// 应用从 keel::runtime::Runtime 进入。本文件的 Executor 留给测试直接构造；
// 产品路径按部署图在 Runtime 里选择 Scheduler、相位或 LET，不在组件里自己 Create。
//
// 未实现（明确记录，不假装有）：数据触发。多线程调度在 scheduler.h，
// LET 在 let.h，组件依赖在 graph.h。

#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace keel {

using Clock = std::chrono::steady_clock;

namespace detail {

/// 单次睡眠分片上限。绝对时间睡眠分片，不是相对睡眠：每片都重新对齐同一个
/// 截止时刻，所以分片不会累积漂移。1 ms 是"空闲时几乎不占 CPU"与"Stop()/
/// 退出能在一个毫秒级延迟内打断等待"的折中。
constexpr uint64_t kSleepChunkNs = 1000000;

inline uint64_t SteadyNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

#if defined(__linux__)
inline uint64_t MonotonicNs() {
    struct timespec now{};
    ::clock_gettime(CLOCK_MONOTONIC, &now);
    return static_cast<uint64_t>(now.tv_sec) * 1000000000ull + static_cast<uint64_t>(now.tv_nsec);
}
#endif

/// 睡到绝对时刻 deadline_ns（steady_clock 时间轴）。一次调用最多一次睡眠，不自旋。
///
/// Linux 上 clock_nanosleep(TIMER_ABSTIME) 由 hrtimer 直接睡到目标时刻：
///   - 被信号打断（EINTR）时重算绝对时刻重试，不积累漂移；
///   - 不需要"睡到截止前 N 毫秒再自旋"来补 sleep_for 的粒度误差，自旋段是纯开销。
/// steady_clock 与 CLOCK_MONOTONIC 是两条时间轴，故按"剩余量"换算目标：
/// target_mono = mono_now + (deadline - steady_now)。
inline void SleepUntilAbs(uint64_t deadline_ns) {
#if defined(__linux__)
    for (;;) {
        const uint64_t steady_now = SteadyNs();
        if (steady_now >= deadline_ns)
            return;
        struct timespec target{};
        const uint64_t target_mono = MonotonicNs() + (deadline_ns - steady_now);
        target.tv_sec = static_cast<time_t>(target_mono / 1000000000ull);
        target.tv_nsec = static_cast<long>(target_mono % 1000000000ull);
        const int rc = ::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, nullptr);
        if (rc == 0 || rc == EINTR)
            continue;
        break;  // 理论上到不了（EINVAL/ENOSYS）：退化成 sleep_until，绝不自旋
    }
#endif
    std::this_thread::sleep_until(Clock::time_point(
        std::chrono::duration_cast<Clock::duration>(std::chrono::nanoseconds(deadline_ns))));
}

/// 分片睡到绝对时刻：每片不超过 kSleepChunkNs，片间重新对齐同一截止时刻。
inline void SleepUntil(uint64_t deadline_ns) {
    for (;;) {
        const uint64_t now_ns = SteadyNs();
        if (now_ns >= deadline_ns)
            return;
        SleepUntilAbs(std::min(deadline_ns, now_ns + kSleepChunkNs));
    }
}

}  // namespace detail

struct ComponentStats {
    std::string name;
    uint64_t steps = 0;
    uint64_t overruns = 0;  // 单步超过周期
    uint64_t max_step_ns = 0;
    uint64_t total_step_ns = 0;

    double mean_us() const {
        return steps == 0 ? 0.0 : static_cast<double>(total_step_ns) / steps / 1000.0;
    }
    double max_us() const { return static_cast<double>(max_step_ns) / 1000.0; }
};

class ComponentContext;

/// 用户组件基类。子类实现 Step()。只写 Step() 的旧代码不用改。
class Component {
public:
    virtual ~Component() = default;

    /// 取端口、缓存发布端和订阅端。返回 false 时进程不起线程。
    virtual bool Configure(ComponentContext&) { return true; }

    /// Configure 成功之后、进入周期之前调用。
    virtual bool Activate() { return true; }

    /// Stop 之后、Context 析构之前调用。
    virtual void Finalize() {}

    /// 返回 false 表示请求停止整个执行器。
    virtual bool Step() = 0;

    /// 执行器注入的名称（用于统计）。
    void set_name(std::string n) { name_ = std::move(n); }
    const std::string& name() const { return name_; }

private:
    std::string name_;
};

/// 固定周期执行器。
class Executor {
public:
    void Add(std::unique_ptr<Component> c, std::string name) {
        c->set_name(std::move(name));
        components_.push_back(std::move(c));
        stats_.push_back(ComponentStats{});
        stats_.back().name = components_.back()->name();
    }

    size_t size() const { return components_.size(); }

    /// 以 `rate_hz` 跑 `duration`。返回是否全部正常结束。
    bool Run(double rate_hz, std::chrono::milliseconds duration) {
        if (components_.empty() || rate_hz <= 0)
            return false;

        const uint64_t period_ns = static_cast<uint64_t>(1e9 / rate_hz);
        const uint64_t total_ns = static_cast<uint64_t>(duration.count()) * 1000000ull;
        const uint64_t start_ns = detail::SteadyNs();
        uint64_t next_ns = 0;
        bool stop = false;

        while (!stop) {
            const uint64_t elapsed = detail::SteadyNs() - start_ns;
            if (elapsed >= total_ns)
                break;

            for (size_t i = 0; i < components_.size() && !stop; ++i) {
                const uint64_t t0 = detail::SteadyNs();
                const bool cont = components_[i]->Step();
                const uint64_t dt = detail::SteadyNs() - t0;

                ComponentStats& s = stats_[i];
                ++s.steps;
                s.total_step_ns += dt;
                if (dt > s.max_step_ns)
                    s.max_step_ns = dt;
                if (dt > period_ns)
                    ++s.overruns;
                if (!cont)
                    stop = true;
            }

            if (stop)
                break;  // 别为一个已经停下的执行器再睡一个周期

            // 固定节拍：睡到下一个绝对周期点。
            next_ns += period_ns;
            const uint64_t now_ns = detail::SteadyNs() - start_ns;
            if (now_ns < next_ns) {
                detail::SleepUntil(start_ns + next_ns);
            } else if (now_ns > next_ns + period_ns) {
                next_ns = now_ns;  // 落后太多就重新对齐，避免追赶雪崩
            }
        }
        return !stop;
    }

    const std::vector<ComponentStats>& stats() const { return stats_; }

    void PrintStats(std::FILE* out = stdout) const {
        std::fprintf(out, "%-16s %10s %10s %12s %12s\n", "component", "steps", "overruns",
                     "mean_us", "max_us");
        for (const auto& s : stats_) {
            std::fprintf(out, "%-16s %10llu %10llu %12.2f %12.2f\n", s.name.c_str(),
                         static_cast<unsigned long long>(s.steps),
                         static_cast<unsigned long long>(s.overruns), s.mean_us(), s.max_us());
        }
    }

private:
    std::vector<std::unique_ptr<Component>> components_;
    std::vector<ComponentStats> stats_;
};

}  // namespace keel
