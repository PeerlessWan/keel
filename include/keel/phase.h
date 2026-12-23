// Keel L1：相位锁定等待（PhaseLock）。
//
// 一句话：**已知下一个事件什么时候到，就不要盲睡**。先按绝对时刻睡到"到达前
// head_ns"，再用自旋把最后一段盖住；自旋有上限，超了就退回睡眠。
//
// =====================================================================
// 为什么需要这一层（不是"又一个 sleep 封装"）
// =====================================================================
// docs/20 的实测把"读者怎么被叫醒"拆成了三种模态，同一台机器上 p99 差 120×：
//
//   纯自旋            p99 0.52 µs，读者 CPU 100%
//   阻塞唤醒（futex） p99 28.6 µs，读者 CPU 1.0%      ← 唤醒时刻由内核决定
//   相位锁定          p99 0.58 µs，读者 CPU 4.8%      ← 唤醒时刻由**我们**决定
//
// 差别不在"睡不睡"，在**谁决定醒来的时刻**。阻塞等待把时刻交给生产者（futex
// 唤醒要等跨核 IPI + 目标核退出 halt，10~35 µs）；相位锁定把时刻交给周期：
// 只要醒得比到达早，那几微秒的唤醒延迟就落在自旋窗里，与 p99 无关。
//
// 代价是**必须知道周期**——这把它从"通用中间件"限制成"周期性控制环"的读者
// 模态（docs/20 §6.1 的 M-LAT-02-P）。事件驱动、变周期的通道用不了它，应继续
// 用阻塞唤醒（keel::pal::Notifier）。
//
// =====================================================================
// 三个必须明确的语义
// =====================================================================
// 1. **时间轴**：deadline 是 CLOCK_MONOTONIC 纳秒。Linux 上它和
//    std::chrono::steady_clock 是同一条轴（libstdc++ 就是这么映射的），也就是
//    executor.h 的 detail::SteadyNs() / keel::Clock。**两个 API 的截止时刻可以
//    直接互换**，见 docs/24 §7。
//
// 2. **边界**：head_ns == 0 表示"不睡"（纯自旋）；spin_ns == 0 表示"不旋"
//    （纯 clock_nanosleep）。两个都 0 时不睡不旋，立即返回。这三个退化形态是
//    刻意保留的：它们是这条路径的两个地板，测试与现场诊断都要用。
//
// 3. **返回偏差**：WaitUntil 返回 `now - deadline`，正 = 晚了。无谓词版本保证
//    **不早于截止返回**（自旋预算用完就继续睡到截止）；带谓词的重载在事件就绪
//    时立即返回，此时偏差为负 = 早退。
//
// =====================================================================
// 用法（周期性消费者，与 channel.h 组合）
// =====================================================================
//   keel::PhaseLock lock;                     // 默认：200 µs 提前量 + 200 µs 自旋
//   uint64_t next = keel::pal::MonotonicNs() + period_ns;
//   for (;;) {
//       while (sub.Read(&msg, sizeof(msg)) == keel::dp::ReadStatus::kOk) {
//           Consume(msg);
//       }
//       const int64_t late = lock.WaitUntil(next);
//       next += period_ns;
//       if (late > static_cast<int64_t>(period_ns)) {   // 拖尾超过一整拍：重新对齐
//           next = keel::pal::MonotonicNs() + period_ns; // 不要追赶式补发
//       }
//   }
//
// 想"事件一到就返回、不要等满一拍"时用谓词重载：
//
//   const int64_t late = lock.WaitUntil(next, [&] {
//       return sub.Read(&msg, sizeof(msg)) == keel::dp::ReadStatus::kOk;
//   });
//
// =====================================================================
// 线程模型
// =====================================================================
// 一个 PhaseLock 归一个线程所有：它保存校准窗口与上一条截止时刻，不是线程安全
// 的。timer_slack 是 per-task 属性，所以构造与析构必须在同一线程——跨线程析构
// 时**不**恢复 slack（宁可不恢复，也不去改另一个线程的属性），见 docs/24 §4。
//
// =====================================================================
// 本模块**不**做什么（边界）
// =====================================================================
//   - 不知道数据在哪里：它只回答"时间到了没有"。谓词重载让调用方把"数据到了"
//     接进来，但读环、丢弃策略、kLatest/kQueue 的语义仍归 channel.h。
//   - 不改调度策略、不绑核：那是 pal::ApplyToCurrentThread 的职责。
//   - 不做自适应周期：周期由调用方给。跳拍/变周期的通道应该退回阻塞唤醒。

#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <thread>
#include <utility>

#if defined(__linux__)
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>
#endif

namespace keel {

namespace detail {
namespace phase {

/// 单调时钟纳秒（CLOCK_MONOTONIC）。与 std::chrono::steady_clock 同轴，
/// 见头文件顶部的语义 1。
inline uint64_t NowNs() {
#if defined(__linux__)
    struct timespec ts{};
    ::clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
#else
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
#endif
}

/// 一次绝对时刻睡眠，**不切片**。
///
/// 与 executor.h 的 detail::SleepUntil 的区别不是重复实现，而是两种原语：
///   - executor 的 1 ms 分片是为了让 Stop()/退出能在毫秒级内打断等待；
///   - 这里的 head 段只有几十~几百微秒，切片既无意义，还会把"睡了多久"
///     切碎、毁掉唤醒过冲的测量（自校准的输入）。
///
/// EINTR 时重新读钟、睡同一个绝对时刻，所以不累积相对睡眠的漂移。
inline void SleepUntilAbs(uint64_t deadline_ns) {
#if defined(__linux__)
    for (;;) {
        if (NowNs() >= deadline_ns) {
            return;
        }
        struct timespec target{};
        target.tv_sec = static_cast<time_t>(deadline_ns / 1000000000ull);
        target.tv_nsec = static_cast<long>(deadline_ns % 1000000000ull);
        const int rc = ::clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &target, nullptr);
        if (rc == 0 || rc == EINTR) {
            continue;  // 醒来（或被信号打断）后回到循环顶部由 NowNs() 判定
        }
        return;  // EINVAL/ENOSYS：不再重试，让调用方从返回偏差看出来
    }
#else
    std::this_thread::sleep_until(std::chrono::steady_clock::time_point(
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::nanoseconds(deadline_ns))));
#endif
}

/// now - deadline，饱和到 int64 边界。正 = 晚了。
inline int64_t Deviation(uint64_t now_ns, uint64_t deadline_ns) {
    constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (now_ns >= deadline_ns) {
        const uint64_t delta = now_ns - deadline_ns;
        return delta > kMax ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(delta);
    }
    const uint64_t delta = deadline_ns - now_ns;
    return delta > kMax ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(delta);
}

// ---------------------------------------------------------------- timer slack
//
// PR_GET_TIMERSLACK / PR_SET_TIMERSLACK 是 per-task 属性，不是全局开关，但
// **会被 fork / 新线程继承**，所以它的作用是"本线程 + 之后创建的所有子任务"。
// 这正是 docs/20 §3 记录的那个坑：一次忘记恢复，后面所有 case 都悄悄变成 1 ns。

/// 当前线程 id（与 pthread_t 不同，Linux 的 tid 就是内核调度实体）。
inline long CurrentThreadId() {
#if defined(__linux__)
    return static_cast<long>(::syscall(SYS_gettid));
#else
    return 0;
#endif
}

/// 读当前线程的 timer slack。成功返回 true 并写 *out。
inline bool ReadTimerSlackNs(uint64_t* out) {
#if defined(__linux__)
    const long value = ::prctl(PR_GET_TIMERSLACK);
    if (value < 0) {
        return false;
    }
    *out = static_cast<uint64_t>(value);
    return true;
#else
    (void)out;
    return false;
#endif
}

/// 写当前线程的 timer slack。失败返回 false 并写 *error（errno）。
inline bool WriteTimerSlackNs(uint64_t ns, int* error) {
#if defined(__linux__)
    if (::prctl(PR_SET_TIMERSLACK, static_cast<unsigned long>(ns)) != 0) {
        if (error != nullptr) {
            *error = errno;
        }
        return false;
    }
    if (error != nullptr) {
        *error = 0;
    }
    return true;
#else
    (void)ns;
    if (error != nullptr) {
        *error = ENOSYS;
    }
    return false;
#endif
}

}  // namespace phase
}  // namespace detail

/// 相位锁定等待器。
///
/// 一次 WaitUntil 的生命周期（head_ns > 0 且 spin_ns > 0 时）：
///
///     now ──── 睡到 (T - head) ──── 醒着的一段 ────▶
///                 │                    │
///                 │                    └─ 无谓词：止于 T（到点就返回）
///                 │                       谓词：止于 醒来 + spin（可以跨过 T）
///                 └─ 记录唤醒过冲
///
/// **head 与 spin 的关系**：head 是"落在截止之前的那一段"，spin 是整个醒着
/// 预算。EffectiveHead 保证 head ≤ spin，所以 spin − head 就是**截止之后的
/// 抖动余量**——生产者晚到多久还愿意等。docs/20 里 `budget` 参数等价于
/// `head = budget/2, spin = budget`（到达前后各 budget/2）。
///
/// 唤醒过冲（醒来时刻 - 请求时刻）是自校准的输入：它只取决于定时器 + 调度器，
/// **与 head 无关**，所以"测出来 → 调 head"是一个开环估计，不会震荡。
class PhaseLock {
public:
    struct Config {
        /// 提前量：睡到"截止前 head_ns"再开始自旋。
        /// 0 = 不睡（纯自旋退化形态）。
        ///
        /// 默认 200 µs 只是**初值**：auto_calibrate 打开后会被实测过冲修正
        /// （docs/20 §5.8 的公式 head > timer_slack + 唤醒 p99）。
        uint64_t head_ns = 200000;

        /// 自旋上限，同时也是 head 的上界。0 = 不自旋（纯 clock_nanosleep）。
        ///
        /// 对**无谓词**版本，自旋止于截止：`spin_ns` 只是保证"提前量不会被
        /// 浪费在睡着的时候"。对**有谓词**版本，自旋从醒来一直持续到
        /// `醒来 + spin_ns`，可以跨过截止——`spin_ns - head_ns` 就是留给
        /// "生产者晚到"的抖动余量（docs/20 的 budget/2 前后各半）。
        ///
        /// 它同时是 head 的上界：head > spin 会变成 sleep→spin→sleep，中途再
        /// 睡一次要付完整的定时器过冲，等于把相位锁定做成负优化。
        uint64_t spin_ns = 200000;

        /// 0 = **不动**进程/线程的 PR_SET_TIMERSLACK（默认）。
        /// 非 0 = 构造时设为该值、析构时恢复旧值（推荐 1，见 docs/24 §4）。
        ///
        /// 为什么默认不动：50 µs 的默认 slack **不影响相位锁定的延迟**（head
        /// 会把它吸收掉，docs/20 §5.1 的 p99 0.58 µs 就是默认 slack 下测的），
        /// 只影响 CPU；而它是 per-task 且被 fork/新线程继承的，库不该替整个
        /// 进程做这个决定。
        uint64_t timer_slack_ns = 0;

        /// 用实测唤醒过冲的 p99 × 2 修正 head（见 docs/24 §5）。
        bool auto_calibrate = true;

        /// 自校准的下界/上界。head 另外还会被"半个周期"夹紧（周期由相邻两次
        /// 截止时刻的间隔估计），避免 head 大到跨过上一拍。
        uint64_t min_head_ns = 20000;
        uint64_t max_head_ns = 2000000;
    };

    struct Stats {
        /// WaitUntil 调用次数（deadline == 0 的空调用不计）。
        uint64_t waits = 0;
        /// 累计睡眠时长（含自旋预算用完后的补睡）。
        uint64_t slept_ns = 0;
        /// 累计自旋时长（墙钟；被抢占的时间也计在内，所以它 CPU% 的上界）。
        uint64_t spun_ns = 0;
        /// "没能在截止前醒来"的次数：进来时已过期，或睡醒时已过截止。
        uint64_t late_waits = 0;

        // ---- 以下为诊断扩展（docs/24 §6 的判据要用） ----
        /// 自旋预算用完仍未到截止的次数（随后无谓词版本会补睡）。
        uint64_t spin_capped = 0;
        /// 返回偏差 > spin_ns 的次数 = "这一拍已经拖尾到自旋预算之外"。
        uint64_t over_budget_waits = 0;
        /// 谓词在截止前就满足、提前返回的次数。
        uint64_t early_returns = 0;
        /// 自校准执行次数。
        uint64_t calibrations = 0;
        /// 当前生效的提前量（已含 spin/周期夹紧）。
        uint64_t head_ns = 0;
        /// 最近一个校准窗口里唤醒过冲的 p99（ns）。
        uint64_t wake_p99_ns = 0;
        /// 观察到的最大唤醒过冲（ns）。
        uint64_t wake_max_ns = 0;
    };

    // 为什么不是 `explicit PhaseLock(Config cfg = Config{})`：成员函数的**默认
    // 实参**里出现 Config{} 时，GCC 要求嵌套类 Config 的默认成员初始化器在
    // "外层类结束之前"就可用（[class.mem] 的完整类上下文规则），而它们要到
    // PhaseLock 结束才可见。委托构造写在类体里不受这条限制，语义完全一样。
    PhaseLock() : PhaseLock(Config{}) {}
    explicit PhaseLock(Config cfg);
    ~PhaseLock();

    PhaseLock(const PhaseLock&) = delete;
    PhaseLock& operator=(const PhaseLock&) = delete;

    /// 等到 absolute_deadline_ns（CLOCK_MONOTONIC）。返回实际偏差：正 = 晚了。
    ///
    /// 保证不早于截止返回；已经过了截止时立即返回（不睡、不旋、计入 late_waits）。
    int64_t WaitUntil(uint64_t absolute_deadline_ns);

    /// 带"事件就绪"谓词的重载。
    ///
    /// 语义与无谓词版本相同，另外：
    ///   - 进来时 ready() 已为真 → 立即返回（偏差为负，计入 early_returns）；
    ///   - 自旋段每轮调用一次 ready()，为真立即返回（偏差为负）；
    ///   - 自旋持续到"醒来 + spin_ns"而不是截止时刻，所以**能接住晚到的
    ///     事件**（spin − head 就是这段余量）；
    ///   - 预算用完而仍未就绪 → 立即返回负偏差，**不**替调用方睡下去
    ///     （睡了就听不见事件），由调用方接阻塞等待。
    /// ready 必须无阻塞、不抛异常；它会在自旋循环里被高频调用。
    template <typename Ready>
    int64_t WaitUntil(uint64_t absolute_deadline_ns, Ready&& ready) {
        return WaitImpl<false>(absolute_deadline_ns, std::forward<Ready>(ready));
    }

    Stats stats() const {
        Stats snapshot = stats_;
        snapshot.head_ns = EffectiveHead();
        return snapshot;
    }

    Config config() const { return cfg_; }

    /// 当前生效的提前量（自校准 + spin 夹紧 + 半周期夹紧之后）。
    uint64_t head_ns() const { return EffectiveHead(); }

    /// 相邻两次截止时刻的间隔估计（0 = 还看不出来）。只用于夹紧 head。
    uint64_t period_estimate_ns() const { return period_est_ns_; }

    // ---- timer slack 的落地结果（诊断/测试用） ----
    bool timer_slack_applied() const { return slack_applied_; }
    int timer_slack_errno() const { return slack_errno_; }
    uint64_t timer_slack_before_ns() const { return slack_before_ns_; }

private:
    /// 校准窗口。64 个样本的 p99 取到的是"第二大值"，对 1 ms 周期 ≈ 64 ms 的
    /// 记忆——比"取最大值"抗一次性的离群点，又比滑窗均值反应快。
    static constexpr size_t kCalibWindow = 64;

    /// 周期估计窗口：最近 8 个相邻截止间隔的最小值。
    static constexpr size_t kPeriodWindow = 8;

    template <bool kWaitForDeadline, typename Ready>
    int64_t WaitImpl(uint64_t absolute_deadline_ns, Ready&& ready);

    /// 生效提前量：raw 值被 spin 与"半个周期"两道夹紧削过。
    uint64_t EffectiveHead() const;

    /// 记录一条唤醒过冲样本（过冲与 head 无关，所以是开环估计）。
    void RecordWake(uint64_t woke_ns, uint64_t wake_target_ns, uint64_t deadline_ns);

    /// 窗口满且攒够样本时重算 head = clamp(2 × p99, min, max)。
    void MaybeRecalibrate();

    /// 统一收尾：算偏差、计 over_budget、可能触发一次重算。
    int64_t Settle(uint64_t now_ns, uint64_t deadline_ns);

    /// 2 × v，溢出饱和。
    static uint64_t DoubleSaturated(uint64_t value);

    /// 用相邻截止时刻估计周期，用于"head ≤ 半个周期"的夹紧。
    void NoteDeadline(uint64_t deadline_ns);

    void ApplyTimerSlack();

    Config cfg_;
    uint64_t head_ns_ = 0;  // 自校准后的原始提前量（未经夹紧）
    uint64_t spin_ns_ = 0;
    bool calibrating_ = false;

    uint64_t period_est_ns_ = 0;
    uint64_t last_deadline_ns_ = 0;
    std::array<uint64_t, kPeriodWindow> gaps_{};
    size_t gap_pos_ = 0;
    size_t gap_count_ = 0;

    std::array<uint64_t, kCalibWindow> overshoots_{};
    size_t overshoot_pos_ = 0;
    size_t overshoot_count_ = 0;
    uint64_t since_calib_ = 0;

    Stats stats_{};

    // timer slack 的现场：只恢复"我们设过、且还是同一个线程"的那份。
    uint64_t slack_before_ns_ = 0;
    bool slack_applied_ = false;
    int slack_errno_ = 0;
    long owner_tid_ = 0;
};

inline PhaseLock::PhaseLock(Config cfg) : cfg_(cfg) {
    if (cfg_.max_head_ns < cfg_.min_head_ns) {
        cfg_.max_head_ns = cfg_.min_head_ns;
    }
    // 显式 head=0 是"纯自旋"，不要被 min_head_ns 抬起来；其余情况尊重调用方，
    // min/max 只约束**自校准的结果**。
    head_ns_ = cfg_.head_ns;
    spin_ns_ = cfg_.spin_ns;
    calibrating_ = cfg_.auto_calibrate && head_ns_ > 0 && spin_ns_ > 0;
    ApplyTimerSlack();
}

inline PhaseLock::~PhaseLock() {
    if (!slack_applied_) {
        return;
    }
    slack_applied_ = false;
    // 跨线程析构：不恢复。改的会是**析构线程**的属性，比不恢复更糟。
    if (detail::phase::CurrentThreadId() != owner_tid_) {
        return;
    }
    int error = 0;
    detail::phase::WriteTimerSlackNs(slack_before_ns_, &error);
}

inline void PhaseLock::ApplyTimerSlack() {
    if (cfg_.timer_slack_ns == 0) {
        return;
    }
    owner_tid_ = detail::phase::CurrentThreadId();
    slack_errno_ = 0;
    // 读不到旧值就不设：不能恢复的副作用不该发生。
    if (!detail::phase::ReadTimerSlackNs(&slack_before_ns_)) {
        slack_errno_ = ENOSYS;
        return;
    }
    slack_applied_ = detail::phase::WriteTimerSlackNs(cfg_.timer_slack_ns, &slack_errno_);
}

inline uint64_t PhaseLock::EffectiveHead() const {
    if (spin_ns_ == 0) {
        return 0;  // 纯睡：head 不参与（睡到截止，一步到位）
    }
    uint64_t head = head_ns_;
    if (head > spin_ns_) {
        head = spin_ns_;  // 自旋上限即提前量上限：不要在睡与旋之间来回切
    }
    if (period_est_ns_ >= 2) {
        const uint64_t half_period = period_est_ns_ / 2;
        if (head > half_period) {
            head = half_period;  // 不能睡到上一拍的截止时刻里去
        }
    }
    return head;
}

inline void PhaseLock::NoteDeadline(uint64_t deadline_ns) {
    if (last_deadline_ns_ != 0 && deadline_ns > last_deadline_ns_) {
        const uint64_t gap = deadline_ns - last_deadline_ns_;
        // 只接受 1 µs – 1 s 的间隔：更短更像同一次调用的重复，更长更像跳拍。
        if (gap >= 1000 && gap <= 1000000000ull) {
            gaps_[gap_pos_] = gap;
            gap_pos_ = (gap_pos_ + 1) % kPeriodWindow;
            if (gap_count_ < kPeriodWindow) {
                ++gap_count_;
            }
            // 取窗口内**最小**的间隔，而不是最新的：调用方跳了一拍、或者拖尾
            // 之后把下一拍重新对齐，都只会让相邻间隔变大。用最小值才对得上
            // 标称周期，head 的半周期夹紧才不会被一次拖尾悄悄放宽。
            uint64_t shortest = gaps_[0];
            for (size_t i = 1; i < gap_count_; ++i) {
                shortest = std::min(shortest, gaps_[i]);
            }
            period_est_ns_ = shortest;
        }
    }
    last_deadline_ns_ = deadline_ns;
}

inline void PhaseLock::RecordWake(uint64_t woke_ns, uint64_t wake_target_ns, uint64_t deadline_ns) {
    const bool missed = woke_ns >= deadline_ns;
    if (missed) {
        ++stats_.late_waits;
    }
    if (!calibrating_) {
        return;
    }
    const uint64_t overshoot = woke_ns > wake_target_ns ? woke_ns - wake_target_ns : 0;
    overshoots_[overshoot_pos_] = overshoot;
    overshoot_pos_ = (overshoot_pos_ + 1) % kCalibWindow;
    if (overshoot_count_ < kCalibWindow) {
        ++overshoot_count_;
    }
    ++since_calib_;
    if (overshoot > stats_.wake_max_ns) {
        stats_.wake_max_ns = overshoot;
    }
    if (missed) {
        // 这一次已经睡过了截止 —— 提前量不够。放大必须**立刻**做，不能等 64 个
        // 样本的窗口：环境阶跃（宿主抢核、另一个进程开始编译）之后，窗口里还会
        // 有 63 拍继续迟到。窗口负责"慢慢收回"，这里负责"立刻撑开"。
        head_ns_ =
            std::max(cfg_.min_head_ns, std::min(cfg_.max_head_ns, DoubleSaturated(overshoot)));
        ++stats_.calibrations;
    }
}

inline void PhaseLock::MaybeRecalibrate() {
    if (!calibrating_ || overshoot_count_ < kCalibWindow || since_calib_ < kCalibWindow) {
        return;
    }
    since_calib_ = 0;

    std::array<uint64_t, kCalibWindow> sorted = overshoots_;
    constexpr size_t kIndex = (kCalibWindow - 1) * 99 / 100;  // 64 → 62（第二大值）
    const auto nth = sorted.begin() + static_cast<std::ptrdiff_t>(kIndex);
    std::nth_element(sorted.begin(), nth, sorted.end());
    const uint64_t p99 = *nth;

    // head = 2 × p99：p99 只保证 99% 的唤醒落在 head 之内，留一倍余量买那 1%
    // 的尾部；再宽就是白烧 CPU（spin 时长 ≈ head − 实际过冲，见 docs/24 §5）。
    head_ns_ = std::max(cfg_.min_head_ns, std::min(cfg_.max_head_ns, DoubleSaturated(p99)));
    stats_.wake_p99_ns = p99;
    ++stats_.calibrations;
}

inline uint64_t PhaseLock::DoubleSaturated(uint64_t value) {
    return value > std::numeric_limits<uint64_t>::max() / 2 ? std::numeric_limits<uint64_t>::max()
                                                            : value * 2;
}

inline int64_t PhaseLock::Settle(uint64_t now_ns, uint64_t deadline_ns) {
    const int64_t deviation = detail::phase::Deviation(now_ns, deadline_ns);
    if (spin_ns_ != 0 && deviation > 0 && static_cast<uint64_t>(deviation) > spin_ns_) {
        ++stats_.over_budget_waits;
    }
    MaybeRecalibrate();
    return deviation;
}

inline int64_t PhaseLock::WaitUntil(uint64_t absolute_deadline_ns) {
    return WaitImpl<true>(absolute_deadline_ns, [] { return false; });
}

template <bool kWaitForDeadline, typename Ready>
int64_t PhaseLock::WaitImpl(uint64_t absolute_deadline_ns, Ready&& ready) {
    if (absolute_deadline_ns == 0) {
        return 0;  // 未设置：空调用，不计统计
    }
    const uint64_t start = detail::phase::NowNs();
    NoteDeadline(absolute_deadline_ns);
    ++stats_.waits;

    if (start >= absolute_deadline_ns) {
        // 已经迟到了：不睡不旋。让调用方立刻拿到"我拖尾了"这个事实去处理
        // （丢弃/补算/重新对齐），而不是先白等一拍。
        ++stats_.late_waits;
        return Settle(start, absolute_deadline_ns);
    }

    if (ready()) {
        ++stats_.early_returns;  // 事件已经就位：不睡，直接交给调用方消费
        return Settle(detail::phase::NowNs(), absolute_deadline_ns);
    }

    if (spin_ns_ == 0) {
        if (head_ns_ == 0) {
            // 既不睡也不旋：什么都不等，立即返回（负偏差 = 早退）。
            return Settle(detail::phase::NowNs(), absolute_deadline_ns);
        }
        // 纯睡退化形态：一次绝对睡眠到截止，head 不参与。
        detail::phase::SleepUntilAbs(absolute_deadline_ns);
        const uint64_t now = detail::phase::NowNs();
        stats_.slept_ns += now - start;
        return Settle(now, absolute_deadline_ns);
    }

    const uint64_t head = EffectiveHead();
    if (head > 0 && head < absolute_deadline_ns) {
        const uint64_t wake_target = absolute_deadline_ns - head;
        if (wake_target > start) {
            detail::phase::SleepUntilAbs(wake_target);
            const uint64_t woke = detail::phase::NowNs();
            stats_.slept_ns += woke - start;
            RecordWake(woke, wake_target, absolute_deadline_ns);
            if (ready()) {
                const uint64_t now = detail::phase::NowNs();
                if (now < absolute_deadline_ns) {
                    ++stats_.early_returns;
                }
                return Settle(now, absolute_deadline_ns);
            }
        }
    }

    const uint64_t spin_start = detail::phase::NowNs();
    const uint64_t spin_limit = spin_ns_ > std::numeric_limits<uint64_t>::max() - spin_start
                                    ? std::numeric_limits<uint64_t>::max()
                                    : spin_start + spin_ns_;
    bool ready_hit = false;
    bool spin_capped = false;
    for (;;) {
        if (ready()) {
            ready_hit = true;
            break;
        }
        const uint64_t now = detail::phase::NowNs();
        // 无谓词版本"只等到截止"：过了截止再旋没有任何可观测的收益。
        // 谓词版本可以跨过截止（spin−head 就是留给晚到的余量），只受预算约束。
        if (kWaitForDeadline && now >= absolute_deadline_ns) {
            break;
        }
        if (now >= spin_limit) {
            spin_capped = true;
            break;
        }
    }
    const uint64_t spin_end = detail::phase::NowNs();
    stats_.spun_ns += spin_end - spin_start;
    if (spin_capped) {
        ++stats_.spin_capped;
    }
    if (ready_hit) {
        if (spin_end < absolute_deadline_ns) {
            ++stats_.early_returns;
        }
        return Settle(spin_end, absolute_deadline_ns);
    }
    if (spin_end < absolute_deadline_ns && kWaitForDeadline) {
        // 自旋预算用完还没到点（只有 head=0 的纯自旋形态会走到这里）：
        // 睡完剩下的，保证"不早于截止返回"。
        detail::phase::SleepUntilAbs(absolute_deadline_ns);
        const uint64_t after = detail::phase::NowNs();
        stats_.slept_ns += after - spin_end;
        return Settle(after, absolute_deadline_ns);
    }
    return Settle(spin_end, absolute_deadline_ns);
}

}  // namespace keel

// 使用方提醒：<keel/phase.h> 是纯头文件，不依赖 keel_pal，可以直接 include。
// 但它的 deadline 与 <keel/executor.h> 的节拍是同一条时间轴（CLOCK_MONOTONIC），
// 两个 API 可以混用；分工见 docs/24-phase-lock.md §7。
