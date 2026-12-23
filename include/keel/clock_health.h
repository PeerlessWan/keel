// Keel 时钟健康度：把 pal::ClockMonitor 的结论接进健康体系与降级链。
//
// 规格与缺陷来源：docs/52-fault-matrix.md 的 F08（缺陷 D-F08-1：ClockMonitor 能
// 检测墙钟跳变与单调钟停摆，但产品代码里没有任何消费者）。设计说明、阈值依据与
// F08 复现证据见 docs/63-clock-health.md。
//
// 这一层解决三件 ClockMonitor 本身不解决的问题：
//
//   1. 停摆与跳变的区分。ClockMonitor 的 jump = Δrealtime - Δmonotonic。单调轴
//      冻结时 Δmonotonic = 0，一个正常前进的墙钟会被算成 forward jump，因此
//      status().jumped_forward 不能直接当成"墙钟被拨了"。本类只在
//      **Δmonotonic > 0** 时采信 jump 标志；Δmonotonic <= 0 时把异常归入停摆
//      （由 ClockMonitor 的 stall 累加器判定）。这使"墙钟被拨"与"系统时基停了"
//      不会互相冒充。
//
//   2. 状态要能撑到消费者反应。墙钟跳变通常只在一个采样点出现，下一个采样点就
//      干净了；而 Supervisor 的确认窗口通常是几十到几百毫秒，10 ms 的脉冲会被
//      防抖吃掉。所以异常会**锁存** hold_ns（默认 1 s）；期间重复异常会续期。
//
//   3. 监控自己死了也要说话。超过 2 个采样周期没有真正采样（调度器饿死、
//      监控线程被阻塞）时 state() 返回 kUncertain，而不是继续报 kOk。这是
//      "未知不是健康"：health.h 对越界 index 返回 kFatal 是同一个约定。
//
// 分级（严重度从高到低）：
//   kStalled   单调轴停摆/倒退 = 整个系统的时间基准坏了。所有用 MonotonicNs
//              做超时、周期、停滞判定的逻辑都失去意义，应进入最高级别的降级。
//   kUncertain 监控失明 = 不知道是好是坏；至少按"不健康"上报，不能静默放行。
//   kJumped    墙钟被拨（NTP 步进、手动改表、VM resume）= 只有用绝对时间戳的
//              组件受影响；时间戳要隔离/重锚，系统级通常降级即可。
//
// 消费者怎么分工（详见 docs/63 §5）：
//   - Supervisor 是系统级执行器：监控线程每个周期调用 ReportTo(sup)，把
//     "clock" 触发源（以及可选的 "clock.monotonic"）交给降级链。
//   - 用绝对时间的组件（E2E 时间戳、融合对齐、按墙钟去重/超时）必须在数据面
//     自己查 state()：Supervisor 的确认窗口 + 动作线程比一个 250 ms 的坏时间戳
//     窗口慢得多，等降级动作落地时坏数据已经流过去了。
//   - 一个进程**一个** ClockHealth（全局共享、只读查询），不要每个组件各建一个：
//     时钟是进程/系统级时基，多个采样器只会得到互相矛盾且成倍系统调用的结论；
//     组件被调度器饿死时，它会把自己的调度问题误判成时钟问题。
//
// 线程模型：
//   - Tick()：只应由**一个**采样/监控线程调用，不支持并发。
//   - state() / last_anomaly_ns() / anomaly_count() / jump_count() /
//     stall_count() / ReportTo()：任意线程可读。内部状态用原子量发布。
//   - Options::source / Options::now 的注入只用于确定性测试/仿真；生产路径为空，
//     Sample() 直接调 pal::MonotonicNs() + pal::RealtimeNs()，state() 直接调
//     pal::MonotonicNs()，没有间接调用。
//
// 已知边界（与 clock.h 的边界叠加，不重复展开）：
//   - 两个轴同时冻结（VM 整体暂停、时基不前进）时没有可观测增量，本类也发现
//     不了；需要外部心跳/看门狗。
//   - 本类只监控**本进程**的两个系统时钟。对端传感器/另一台机器的时钟被拨，
//     要看它自己的 ClockHealth，或者用 E2E 时间戳与外部时钟质量跟踪；不能拿
//     本进程的结论去断言对端时钟。
//   - 两个读数不是原子取得的，采样线程被抢占的时长会表现为一次 forward jump
//     （clock.h 已记录）。默认 1 ms 阈值远大于亚微秒级采样抖动，但采样线程仍
//     应提高优先级；否则抢占超过 1 ms 时会多报一次 jump。
//   - 首次 Tick 之前没有证据，state() 返回 kUncertain；调用方应先 Tick 再查。
//   - Tick(now_ns) 与 Options::now 必须是同一个单调时间基准（生产都是
//     pal::MonotonicNs）；混用两个基准会让"多久没采样"的判定失真。

#pragma once

#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <utility>

#include "keel/pal/clock.h"
#include "keel/supervisor.h"

namespace keel {

/// 时钟健康度：ClockMonitor 的适配器 + Supervisor 触发源。
class ClockHealth {
public:
    /// 状态。顺序不代表严重度（见 Severity），显式写出来是为了让日志稳定。
    enum class State {
        kOk,         // 最近一次采样正常，且没有仍在锁存期内的异常
        kJumped,     // 墙钟相对单调轴发生跳变（步进，非 slew）
        kStalled,    // 单调轴停摆/倒退：系统时基坏了
        kUncertain,  // 超过 2 个采样周期没有真正采样：监控自己失明
    };

    struct Config {
        // ---- 采样参数 ----------------------------------------------------
        /// 两次真正采样之间的最小间隔（默认 10 ms）。Tick 可以更密（例如 1 ms），
        /// 内部只在到期时读两个时钟。
        uint64_t sample_period_ns = 10000000;

        /// 单次采样允许的跳变量：|Δrealtime - Δmonotonic| 超过它才算 jump。
        /// 默认 1 ms：比正常 NTP slew（500 ppm × 10 ms = 5 µs）大 200 倍，比
        /// NTP 步进（≥ 100 ms 量级）小两个数量级。
        uint64_t max_jump_ns = 1000000;

        /// 单调钟停滞累计超过它才算 stalled（默认 50 ms）。
        uint64_t stall_threshold_ns = 50000000;
    };

    /// 接线与测试参数。与 Config 分开，保证 Config 可以按规格的
    /// `Config{period, jump, stall}` 聚合初始化（C++17 的聚合里多一个字段就会
    /// 触发 -Wmissing-field-initializers，而本项目 -Wextra -Werror）。
    struct Options {
        // ---- 状态锁存 ----------------------------------------------------
        /// 异常锁存时长：最后一次异常后至少保持这么久，避免一次采样就消失的
        /// 脉冲被 Supervisor 的确认窗口吃掉。0 按一个采样周期处理。
        uint64_t hold_ns = 1000000000;

        // ---- Supervisor 接线 ---------------------------------------------
        /// 聚合触发源名（所有异常都上报）。空按 "clock" 处理。
        std::string trigger = "clock";

        /// 可选的"单调钟停摆"专用触发源（默认关闭）。设置后，kStalled 时该触发
        /// 源不健康，其余状态健康；这让 Supervisor 能用不同的规则/级别处理
        /// "时基坏了"与"墙钟被拨"。应用必须在规则里声明这个名字，否则
        /// Supervisor::Report 会返回 false 并计入 unknown_triggers（不静默成功）。
        std::string stall_trigger;

        // ---- 仅测试/仿真 -------------------------------------------------
        /// 注入式双轴时间源；为空时走 pal::MonotonicNs + pal::RealtimeNs。
        pal::ClockMonitor::TimeSource source;

        /// 注入式单调时间源（用于"多久没采样"的判定）；为空时走
        /// pal::MonotonicNs。必须与 Tick(now_ns) 使用同一个基准。
        std::function<uint64_t()> now;
    };

    /// 创建（默认 Options）。Config/Options 在构造时复制；source/now 的注入
    /// 只用于测试。
    static ClockHealth Create(const Config& config);
    static ClockHealth Create(const Config& config, const Options& options);

    ClockHealth(ClockHealth&&) noexcept;
    ClockHealth& operator=(ClockHealth&&) noexcept;
    ClockHealth(const ClockHealth&) = delete;
    ClockHealth& operator=(const ClockHealth&) = delete;
    ~ClockHealth();

    /// 每个监控周期调用一次；内部按 sample_period_ns 决定是否真正采样。
    ///
    /// 时间必须单调不减；同一时刻重复调用（或单调轴冻结导致 now 不前进）会
    /// 强制采样——否则采样节拍本身会被冻结的单调轴拖死，永远发现不了停摆。
    /// 时钟回退（now < 上一拍）不跳过采样：倒退本身就是单调轴异常，必须让
    /// ClockMonitor 看到。
    void Tick(uint64_t now_ns);

    /// 当前状态。任意线程可读。
    ///
    /// 判定顺序：
    ///   1. 从未采样 -> kUncertain（未知不是健康）；
    ///   2. 最近一次采样距今超过 2 个 sample_period -> kUncertain；
    ///   3. 锁存期内 -> kJumped / kStalled；
    ///   4. 否则 -> kOk。
    State state() const;

    /// 最近一次检测到跳变/停摆的单调时刻（纳秒）；从未有过返回 0。
    /// kUncertain 不更新它：那是"没采样"，不是"测到了时钟异常"。
    uint64_t last_anomaly_ns() const;

    /// 检测到异常的**采样次数**（与 ClockMonitor::anomalies 同口径：一个持续
    /// 故障会按采样次数累加，不是一个 episode 只记一次）。
    uint64_t anomaly_count() const;

    /// 其中墙钟跳变的采样次数。
    uint64_t jump_count() const;

    /// 其中单调钟停摆的采样次数。
    uint64_t stall_count() const;

    /// 把当前状态汇报给 Supervisor。
    ///
    /// - trigger 触发源：kOk 时报健康，其余（含 kUncertain）报不健康。
    /// - stall_trigger（非空时）：只有 kStalled 报不健康，其余报健康。
    /// 每次调用都会上报（包括健康），这样恢复也能被 Supervisor 看到。
    void ReportTo(Supervisor& supervisor) const;

private:
    struct Impl;

    ClockHealth(const Config& config, const Options& options);

    /// 读一次两个时间轴、喂给 ClockMonitor，并按"单调轴是否前进"分类。
    void Sample();

    /// 记录一次异常采样：更新锁存状态/时刻/计数。detected 只能是 kJumped 或
    /// kStalled；锁存期内更严重的旧状态不会被较轻的新状态覆盖。
    void Raise(State detected, uint64_t mono_ns);

    /// 单调时间源（生产直接走 pal，注入只用于测试）。
    uint64_t NowNs() const;

    /// 严重度排序，仅用于"锁存期内不降级"。
    static int Severity(State state);

    /// a + b，溢出饱和到 UINT64_MAX。
    static uint64_t SaturatingAdd(uint64_t a, uint64_t b);

    std::unique_ptr<Impl> impl_;
};

/// 状态名（日志 / 测试失败信息用）。
inline const char* ClockHealthStateName(ClockHealth::State state) {
    switch (state) {
        case ClockHealth::State::kOk:
            return "ok";
        case ClockHealth::State::kJumped:
            return "jumped";
        case ClockHealth::State::kStalled:
            return "stalled";
        case ClockHealth::State::kUncertain:
            return "uncertain";
    }
    return "unknown";
}

// ============================================================== 实现

/// 采样器与所有可写状态都放在 Impl 里：ClockMonitor 的注入式 source 捕获了
/// Impl 的 this，移动 ClockHealth 时 Impl 地址不变，捕获不会悬空；原子量也
/// 因此不需要自定义移动。
struct ClockHealth::Impl {
    Impl(const Config& input, const Options& input_options)
        : cfg(input),
          options(input_options),
          monitor(pal::ClockMonitor::Config{input.max_jump_ns, input.stall_threshold_ns},
                  [this]() { return cached; }) {
        if (options.trigger.empty()) {
            options.trigger = "clock";
        }
        if (options.stall_trigger == options.trigger) {
            options.stall_trigger.clear();  // 同一个名字不重复上报
        }
        // 0 没有意义：按 1 ns 处理（每个 Tick 都采样）。这是明确的退化输入约定，
        // 不静默当成"默认 10 ms"。
        period_ns = cfg.sample_period_ns == 0 ? 1 : cfg.sample_period_ns;
        constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
        stale_after_ns = period_ns > kMax / 2 ? kMax : period_ns * 2;
        // hold_ns == 0 按一个采样周期处理：异常至少能被下一拍看到。
        hold_ns = options.hold_ns > period_ns ? options.hold_ns : period_ns;
    }

    Config cfg;
    Options options;
    pal::ClockMonitor::Reading cached{};
    pal::ClockMonitor monitor;

    // 以下只由 Tick() 线程读写。
    pal::ClockMonitor::Reading previous{};
    uint64_t last_tick_ns = 0;
    bool has_ticked = false;

    // 以下字段任意线程可读（state()/ReportTo()），用原子量发布。
    std::atomic<bool> has_sample{false};
    std::atomic<uint64_t> last_sample_ns{0};
    std::atomic<State> latched{State::kOk};
    std::atomic<uint64_t> last_anomaly_ns{0};
    std::atomic<uint64_t> hold_until_ns{0};
    std::atomic<uint64_t> anomaly_count{0};
    std::atomic<uint64_t> jump_count{0};
    std::atomic<uint64_t> stall_count{0};

    // 构造时算好的常量。
    uint64_t period_ns = 1;
    uint64_t stale_after_ns = 2;
    uint64_t hold_ns = 1;
};

inline ClockHealth::ClockHealth(const Config& config, const Options& options)
    : impl_(std::make_unique<Impl>(config, options)) {}

inline ClockHealth::~ClockHealth() = default;
inline ClockHealth::ClockHealth(ClockHealth&&) noexcept = default;
inline ClockHealth& ClockHealth::operator=(ClockHealth&&) noexcept = default;

inline ClockHealth ClockHealth::Create(const Config& config) {
    return ClockHealth(config, Options{});
}

inline ClockHealth ClockHealth::Create(const Config& config, const Options& options) {
    return ClockHealth(config, options);
}

inline uint64_t ClockHealth::NowNs() const {
    return impl_->options.now ? impl_->options.now() : pal::MonotonicNs();
}

inline void ClockHealth::Tick(uint64_t now_ns) {
    Impl& impl = *impl_;

    // 同一时刻重复调用 / 时间倒退：本拍必须采样。单调轴冻结时如果还按
    // "now - last_sample >= period" 决定采样，采样节拍会和被监控的时钟一起停住，
    // 停摆就永远发现不了。
    const bool no_progress = impl.has_ticked && now_ns <= impl.last_tick_ns;
    impl.last_tick_ns = now_ns;
    impl.has_ticked = true;

    const bool has_sample = impl.has_sample.load(std::memory_order_acquire);
    const uint64_t last_sample = impl.last_sample_ns.load(std::memory_order_acquire);
    // 时间源与采样时刻不一致（now < last_sample）也强制重采，重建基线。
    const bool due = !has_sample || no_progress || now_ns < last_sample ||
                     now_ns - last_sample >= impl.period_ns;
    if (!due) {
        return;
    }
    Sample();
}

inline void ClockHealth::Sample() {
    Impl& impl = *impl_;
    impl.cached = impl.options.source
                      ? impl.options.source()
                      : pal::ClockMonitor::Reading{pal::MonotonicNs(), pal::RealtimeNs()};

    const bool first = !impl.has_sample.load(std::memory_order_acquire);
    const pal::ClockMonitor::Reading previous = impl.previous;

    // ClockMonitor 的 source 返回上面的 cached：两个轴只读一次，判定与读数同源。
    impl.monitor.Sample();
    const pal::ClockMonitor::Status& status = impl.monitor.status();

    bool stalled = status.stalled;
    bool jumped = status.jumped_backward || status.jumped_forward;
    if (!first && impl.cached.monotonic_ns <= previous.monotonic_ns) {
        // 单调轴没有前进（冻结或倒退）。此时 jump = Δwall - Δmono 会把墙钟的
        // 正常前进算成正向跳变；这个标志属于停滞检测，不是"墙钟被拨"。
        // ClockMonitor 对倒退会直接报 stalled；对冻结则在累计超过
        // stall_threshold_ns 后报 stalled。
        jumped = false;
    }

    if (stalled) {
        Raise(State::kStalled, impl.cached.monotonic_ns);
    } else if (jumped) {
        Raise(State::kJumped, impl.cached.monotonic_ns);
    }

    impl.previous = impl.cached;
    impl.last_sample_ns.store(impl.cached.monotonic_ns, std::memory_order_release);
    impl.has_sample.store(true, std::memory_order_release);
}

inline void ClockHealth::Raise(State detected, uint64_t mono_ns) {
    Impl& impl = *impl_;
    const State previous = impl.latched.load(std::memory_order_acquire);
    const uint64_t previous_hold = impl.hold_until_ns.load(std::memory_order_acquire);
    const bool previous_active = previous != State::kOk && mono_ns <= previous_hold;

    State next = detected;
    if (previous_active && Severity(previous) > Severity(detected)) {
        // 例：停摆锁存期内单调轴恢复、但墙钟又跳了一下。停摆是更严重的事件，
        // 在它的锁存期结束前不能被较轻的 jump 覆盖。
        next = previous;
    }
    // 续期而不是覆盖：上一次异常如果还有更长的锁存，保留它。
    const uint64_t until = SaturatingAdd(mono_ns, impl.hold_ns);
    impl.last_anomaly_ns.store(mono_ns, std::memory_order_release);
    impl.hold_until_ns.store(until > previous_hold ? until : previous_hold,
                             std::memory_order_release);
    // latched 最后发布（release）：读者看到新状态时，配套的时刻/锁存期一定已
    // 可见，不会出现"新状态 + 已过期的 hold"这种瞬间 kOk。
    impl.latched.store(next, std::memory_order_release);

    impl.anomaly_count.fetch_add(1, std::memory_order_relaxed);
    if (detected == State::kStalled) {
        impl.stall_count.fetch_add(1, std::memory_order_relaxed);
    } else {
        impl.jump_count.fetch_add(1, std::memory_order_relaxed);
    }
}

inline ClockHealth::State ClockHealth::state() const {
    const Impl& impl = *impl_;
    if (!impl.has_sample.load(std::memory_order_acquire)) {
        return State::kUncertain;  // 还没有任何证据
    }
    const uint64_t last_sample = impl.last_sample_ns.load(std::memory_order_acquire);
    const uint64_t now = NowNs();
    const State latched = impl.latched.load(std::memory_order_acquire);
    const uint64_t hold_until = impl.hold_until_ns.load(std::memory_order_acquire);
    const uint64_t last_anomaly = impl.last_anomaly_ns.load(std::memory_order_acquire);
    // 时间倒退：时基本身不可信。与 health.h/supervisor.h 的"回退不判放行"一致，
    // 这里明确报不确定，而不是静默 kOk。
    if (now < last_sample) {
        return State::kUncertain;
    }
    // 严格大于 2 个周期才算"超过"；恰好 2 个周期仍算按时。
    if (now - last_sample > impl.stale_after_ns) {
        // 采样停了。如果停之前已经确认单调轴停摆、且锁存期还没过，保留更严重的
        // kStalled：不能让"监控失明"把一个已知的时基故障降级成普通不确定，否则
        // Supervisor 的停摆专用规则会因为触发源被解除而放开。其余情况失明就是
        // 当前最强的信号。
        if (latched == State::kStalled && now <= hold_until) {
            return State::kStalled;
        }
        return State::kUncertain;
    }
    if (latched == State::kOk) {
        return State::kOk;
    }
    // 锁存期是最小保持时间，不是"到期就宣布恢复"：如果最近一次采样本身就是
    // 异常采样（还没有干净样本确认），即使 hold 已过也不能报 kOk。
    if (now <= hold_until || (last_anomaly != 0 && last_sample == last_anomaly)) {
        return latched;
    }
    return State::kOk;  // 锁存期已过，最近采样没有再报异常
}

inline uint64_t ClockHealth::last_anomaly_ns() const {
    return impl_->last_anomaly_ns.load(std::memory_order_acquire);
}

inline uint64_t ClockHealth::anomaly_count() const {
    return impl_->anomaly_count.load(std::memory_order_relaxed);
}

inline uint64_t ClockHealth::jump_count() const {
    return impl_->jump_count.load(std::memory_order_relaxed);
}

inline uint64_t ClockHealth::stall_count() const {
    return impl_->stall_count.load(std::memory_order_relaxed);
}

inline void ClockHealth::ReportTo(Supervisor& supervisor) const {
    const State current = state();
    const bool healthy = current == State::kOk;
    supervisor.Report(impl_->options.trigger.c_str(), healthy);
    if (!impl_->options.stall_trigger.empty()) {
        // 只有确认的停摆才拉低专用触发源；kUncertain 交给聚合触发源，避免把
        // "没采样"冒充成"测到了停摆"。
        supervisor.Report(impl_->options.stall_trigger.c_str(), current != State::kStalled);
    }
}

inline int ClockHealth::Severity(State state) {
    switch (state) {
        case State::kStalled:
            return 3;
        case State::kUncertain:
            return 2;  // 失明比已知的墙钟跳变更需要保守对待
        case State::kJumped:
            return 1;
        case State::kOk:
            return 0;
    }
    return 0;
}

inline uint64_t ClockHealth::SaturatingAdd(uint64_t a, uint64_t b) {
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    return a > kMax - b ? kMax : a + b;
}

}  // namespace keel
