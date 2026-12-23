// Keel 时钟健康度（include/keel/clock_health.h）的测试。
//
// 规格与缺陷：docs/29-fault-matrix.md F08 / D-F08-1（ClockMonitor 能检测，但产品
// 代码里没有消费者）。设计说明见 docs/39-clock-health.md。
//
// 覆盖：
//   1. 正常时钟：首次 Tick 前是 kUncertain，之后一直 kOk
//   2. 墙钟前跳 250 ms -> kJumped、anomaly_count+1；锁存期内不消失，过期恢复；
//      墙钟倒退同样算 jump
//   3. 单调钟停摆 100 ms -> kStalled；关键：ClockMonitor 的 jumped_forward 不能
//      把"单调轴冻结、墙钟正常前进"误报成墙钟跳变（jump_count == 0）
//   4. 超过 2 个采样周期没采样 -> kUncertain；恰好 2 个周期仍 kOk；补一次 Tick
//      立刻恢复；已确认的停摆比"失明"更严重，锁存期内不降级
//   5. NTP slew（500 ppm，每拍 5 µs；以及每拍 0.5 µs）不误报
//   6. ReportTo(supervisor) -> "clock" 触发源不健康 -> 降级动作被调用；
//      单调钟停摆同时拉低 "clock.monotonic" -> 走更严的 safe_stop（分级）
//   7. F08 复现：墙钟跳 250 ms -> 融合窗口停止产出，但 ClockHealth 的 kJumped +
//      Supervisor 降级 + 融合消费者自己的 clock 拒绝计数，使停摆不再是静默的；
//      时钟稳定后恢复
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
// 退出码 0 表示全部通过。

#include "keel/clock_health.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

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

#define CHECK_STATE(got, want)                                                   \
    do {                                                                         \
        const keel::ClockHealth::State value_got = (got);                        \
        const keel::ClockHealth::State value_want = (want);                      \
        if (value_got != value_want) {                                           \
            std::printf("  FAIL %s:%d  state %s, want %s\n", __FILE__, __LINE__, \
                        keel::ClockHealthStateName(value_got),                   \
                        keel::ClockHealthStateName(value_want));                 \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

#define CHECK_LEVEL(got, want)                                                    \
    do {                                                                          \
        const keel::Level value_got = (got);                                      \
        const keel::Level value_want = (want);                                    \
        if (value_got != value_want) {                                            \
            std::printf("  FAIL %s:%d  level %s, want %s\n", __FILE__, __LINE__,  \
                        keel::LevelName(value_got), keel::LevelName(value_want)); \
            ++g_failures;                                                         \
        }                                                                         \
    } while (0)

constexpr uint64_t kUs = 1000;
constexpr uint64_t kMs = 1000 * kUs;
constexpr uint64_t kSecond = 1000 * kMs;

/// 可编排的双轴时间：mono 是采样钟/调度钟，wall 是墙钟。
/// 所有测试都用它把"跳变/停摆/饿死"变成确定的时间线，不依赖 sleep 或真实 NTP。
class FakeTime {
public:
    FakeTime(uint64_t mono_ns, uint64_t wall_ns) : mono_(mono_ns), wall_(wall_ns) {}

    uint64_t mono() const { return mono_; }
    uint64_t wall() const { return wall_; }

    keel::pal::ClockMonitor::Reading Read() const { return {mono_, wall_}; }

    /// 两个轴一起前进（正常时间）。
    void Advance(uint64_t ns) {
        mono_ += ns;
        wall_ += ns;
    }

    /// 只推进单调轴（用于对齐采样节拍）。
    void AdvanceMono(uint64_t ns) { mono_ += ns; }

    /// 只推进墙钟（用于 NTP slew 与单调轴冻结）。
    void AdvanceWall(uint64_t ns) { wall_ += ns; }

    /// 墙钟一次性跳变，正数向前、负数向后；单调轴不动。
    void JumpWall(int64_t delta) { wall_ = AddSigned(wall_, delta); }

private:
    static uint64_t AddSigned(uint64_t base, int64_t delta) {
        if (delta >= 0) {
            return base + static_cast<uint64_t>(delta);
        }
        const uint64_t magnitude = static_cast<uint64_t>(-(delta + 1)) + 1u;
        return base >= magnitude ? base - magnitude : 0;
    }

    uint64_t mono_;
    uint64_t wall_;
};

/// 采样参数：10 ms 采样、1 ms 跳变阈值、50 ms 停摆阈值（与目标 API 一致）。
keel::ClockHealth::Config MakeConfig() {
    return {10 * kMs, 1 * kMs, 50 * kMs};
}

/// 接线与测试参数：注入 FakeTime；默认锁存 100 ms（便于快速验证恢复）。
keel::ClockHealth::Options MakeOptions(FakeTime& time, uint64_t hold_ns = 100 * kMs) {
    keel::ClockHealth::Options options;
    options.hold_ns = hold_ns;
    options.source = [&time]() { return time.Read(); };
    options.now = [&time]() { return time.mono(); };
    return options;
}

/// 从当前位置开始按 step_ns 推进 duration_ns，每拍调用一次 Tick。
void RunFor(keel::ClockHealth& health, FakeTime& time, uint64_t duration_ns,
            uint64_t step_ns = kMs) {
    for (uint64_t elapsed = 0; elapsed < duration_ns; elapsed += step_ns) {
        time.Advance(step_ns);
        health.Tick(time.mono());
    }
}

/// 动作在 Supervisor 的独立线程里跑：等它落地，避免测试读到"派发了但还没执行"。
bool WaitFor(const std::atomic<uint64_t>& counter, uint64_t target, int timeout_ms = 2000) {
    for (int i = 0; i < timeout_ms; ++i) {
        if (counter.load(std::memory_order_relaxed) >= target) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return counter.load(std::memory_order_relaxed) >= target;
}

/// 反复 Tick 让 Supervisor 回收已经返回的动作（动作在独立线程里跑，计数器先于
/// "动作完成"被看到）。返回是否在超时前回收了 expected 个成功动作。
bool ReapActions(keel::Supervisor& supervisor, uint64_t expected, int timeout_ms = 2000) {
    for (int i = 0; i < timeout_ms; ++i) {
        supervisor.Tick();
        if (supervisor.stats().action_ok >= expected) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return supervisor.stats().action_ok >= expected;
}

// ------------------------------------------------------------------ 用例

// [1] 正常时钟：首次 Tick 前 kUncertain，之后一直 kOk。
void TestNormalClock() {
    std::printf("[1] 正常时钟\n");
    // 目标 API 的前三个字段仍可按聚合初始化（后面新增字段必须有默认值）。
    const keel::ClockHealth::Config spec_config{10000000, 1000000, 50000000};
    CHECK_EQ(spec_config.sample_period_ns, 10 * kMs);
    CHECK_EQ(spec_config.max_jump_ns, 1 * kMs);
    CHECK_EQ(spec_config.stall_threshold_ns, 50 * kMs);

    FakeTime time(1 * kSecond, 100 * kSecond);
    keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), MakeOptions(time));

    // 没有采样就没有证据：不能把"还没看过"当成健康。
    CHECK_STATE(health.state(), keel::ClockHealth::State::kUncertain);
    CHECK_EQ(health.last_anomaly_ns(), 0);

    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);

    // 1 ms 一拍、10 ms 真采一次，模拟 500 ms 正常时间。
    for (int i = 0; i < 500; ++i) {
        RunFor(health, time, kMs);
        if (i % 50 == 0) {
            CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
        }
    }
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
    CHECK_EQ(health.anomaly_count(), 0);
    CHECK_EQ(health.jump_count(), 0);
    CHECK_EQ(health.stall_count(), 0);
    CHECK_EQ(health.last_anomaly_ns(), 0);
}

// [2] 墙钟前跳 250 ms：kJumped、计数 +1、锁存到 hold 后恢复；倒退同样算 jump。
void TestWallJump() {
    std::printf("[2] 墙钟前跳 / 倒退\n");
    FakeTime time(1 * kSecond, 100 * kSecond);
    keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), MakeOptions(time));
    health.Tick(time.mono());
    RunFor(health, time, 50 * kMs);
    CHECK_EQ(health.anomaly_count(), 0);

    // 单调轴正常前进 10 ms，墙钟额外 +250 ms：jump = 250 ms。
    time.AdvanceMono(10 * kMs);
    time.JumpWall(250 * static_cast<int64_t>(kMs));
    health.Tick(time.mono());

    CHECK_STATE(health.state(), keel::ClockHealth::State::kJumped);
    CHECK_EQ(health.anomaly_count(), 1);
    CHECK_EQ(health.jump_count(), 1);
    CHECK_EQ(health.stall_count(), 0);
    const uint64_t anomaly_ns = health.last_anomaly_ns();
    CHECK(anomaly_ns > 0ull);
    CHECK_EQ(anomaly_ns, time.mono());

    // 下一个采样点已经干净，但锁存期未到：状态仍然是 kJumped。
    time.Advance(10 * kMs);
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kJumped);
    CHECK_EQ(health.anomaly_count(), 1);

    // 锁存边界是闭区间：恰好到 hold 仍保持，再多 1 ns 才恢复。
    while (time.mono() < anomaly_ns + 100 * kMs) {
        time.Advance(10 * kMs);
        health.Tick(time.mono());
    }
    CHECK_STATE(health.state(), keel::ClockHealth::State::kJumped);
    time.Advance(1);
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
    CHECK_EQ(health.anomaly_count(), 1);
    CHECK_EQ(health.last_anomaly_ns(), anomaly_ns);

    // 墙钟倒退也是 jump（不对"方向"做乐观假设）。
    time.AdvanceMono(10 * kMs);
    time.JumpWall(-5 * static_cast<int64_t>(kMs));
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kJumped);
    CHECK_EQ(health.anomaly_count(), 2);
    CHECK_EQ(health.jump_count(), 2);
    CHECK_EQ(health.stall_count(), 0);

    // hold=0 按一个采样周期锁存；如果还没有干净采样，不能因为 hold 到期就报 kOk。
    {
        FakeTime short_time(1 * kSecond, 100 * kSecond);
        keel::ClockHealth short_health =
            keel::ClockHealth::Create(MakeConfig(), MakeOptions(short_time, /*hold_ns=*/0));
        short_health.Tick(short_time.mono());
        short_time.AdvanceMono(10 * kMs);
        short_time.JumpWall(250 * static_cast<int64_t>(kMs));
        short_health.Tick(short_time.mono());
        CHECK_STATE(short_health.state(), keel::ClockHealth::State::kJumped);

        // 11 ms：超过一个采样周期的锁存，但还没到 stale（20 ms），也没有新采样。
        short_time.Advance(11 * kMs);
        CHECK_STATE(short_health.state(), keel::ClockHealth::State::kJumped);
        // 21 ms：采样失明，已知的墙钟跳变不能压过失明。
        short_time.Advance(10 * kMs);
        CHECK_STATE(short_health.state(), keel::ClockHealth::State::kUncertain);
    }
}

// [3] 单调钟停摆 100 ms：kStalled，且不能被误报成墙钟跳变。
void TestMonotonicStall() {
    std::printf("[3] 单调钟停摆\n");
    FakeTime time(1 * kSecond, 100 * kSecond);
    keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), MakeOptions(time));
    health.Tick(time.mono());
    RunFor(health, time, 50 * kMs);
    CHECK_EQ(health.anomaly_count(), 0);

    const uint64_t stall_start = time.mono();
    // 单调轴冻结 100 ms：Tick 的 now 不前进，内部会强制采样；墙钟每拍 +10 ms。
    for (int i = 0; i < 10; ++i) {
        time.AdvanceWall(10 * kMs);
        health.Tick(time.mono());  // 同一个 now：no_progress 强制采样
        if (i < 5) {
            // 累计 10..50 ms：还没有"超过" 50 ms 阈值。
            CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
        }
    }
    CHECK_STATE(health.state(), keel::ClockHealth::State::kStalled);

    // 关键：ClockMonitor 在每个冻结采样点都会置 jumped_forward（wall_delta > 1 ms），
    // 但那不是墙钟被拨。jump_count 必须保持 0，anomaly_count 全部归入 stall。
    CHECK_EQ(health.jump_count(), 0);
    CHECK(health.stall_count() >= 1ull);
    CHECK_EQ(health.anomaly_count(), health.stall_count());
    CHECK_EQ(health.last_anomaly_ns(), stall_start);

    // 恢复前进：锁存期内仍报 kStalled（时基刚坏过，不能立刻当无事发生）。
    for (int i = 0; i < 5; ++i) {
        time.Advance(10 * kMs);
        health.Tick(time.mono());
        CHECK_STATE(health.state(), keel::ClockHealth::State::kStalled);
    }
    // 锁存过期后回到 kOk；历史计数与时刻保留。
    while (time.mono() < stall_start + 100 * kMs) {
        time.Advance(10 * kMs);
        health.Tick(time.mono());
    }
    CHECK_STATE(health.state(), keel::ClockHealth::State::kStalled);
    time.Advance(1);
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
    CHECK_EQ(health.last_anomaly_ns(), stall_start);
    CHECK_EQ(health.jump_count(), 0);
}

// [4] 超过 2 个采样周期没采样 -> kUncertain；恰好 2 个周期仍 kOk。
void TestUncertainWhenSamplingStops() {
    std::printf("[4] 采样饿死 -> kUncertain\n");
    FakeTime time(1 * kSecond, 100 * kSecond);
    keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), MakeOptions(time));
    health.Tick(time.mono());
    RunFor(health, time, 50 * kMs);  // 最后一个采样点在 +50 ms
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);

    // 不调用 Tick，只让时间前进。恰好 2 个周期（20 ms）不算"超过"。
    time.Advance(20 * kMs);
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
    time.Advance(1);
    CHECK_STATE(health.state(), keel::ClockHealth::State::kUncertain);
    // 失明不是测到的时钟异常：计数器不能凭空增加。
    CHECK_EQ(health.anomaly_count(), 0);
    CHECK_EQ(health.last_anomaly_ns(), 0);

    // 补一次 Tick 就恢复采样；两轴同步前进，没有跳变。
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);

    // 再次饿死，然后恢复：状态回到 kOk，不留下假的 jump/stall。
    time.Advance(21 * kMs);
    CHECK_STATE(health.state(), keel::ClockHealth::State::kUncertain);
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
    CHECK_EQ(health.anomaly_count(), 0);

    // 已知停摆 + 采样停止：kStalled 比 kUncertain 严重，锁存期内不能被降级，
    // 否则 Supervisor 的停摆专用规则会以为"时基好了"。
    {
        FakeTime stalled_time(1 * kSecond, 100 * kSecond);
        keel::ClockHealth stalled =
            keel::ClockHealth::Create(MakeConfig(), MakeOptions(stalled_time));
        stalled.Tick(stalled_time.mono());
        for (int i = 0; i < 10; ++i) {
            stalled_time.AdvanceWall(10 * kMs);
            stalled.Tick(stalled_time.mono());
        }
        CHECK_STATE(stalled.state(), keel::ClockHealth::State::kStalled);

        // 采样线程停 21 ms（>2 个周期），但停摆锁存（100 ms）还没过。
        stalled_time.Advance(21 * kMs);
        CHECK_STATE(stalled.state(), keel::ClockHealth::State::kStalled);
        // 再过 80 ms：锁存过期且仍没有采样 -> 失明。
        stalled_time.Advance(80 * kMs);
        CHECK_STATE(stalled.state(), keel::ClockHealth::State::kUncertain);
    }
}

// [5] NTP slew 不能误报：500 ppm（10 ms 采样 -> 5 µs/次）与 0.5 µs/次。
void TestNtpSlew() {
    std::printf("[5] NTP slew 不误报\n");

    {
        FakeTime time(1 * kSecond, 100 * kSecond);
        keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), MakeOptions(time));
        health.Tick(time.mono());
        // 500 ppm 是 NTP slew 的上限量级；20 s 模拟时间累计漂移 10 ms，
        // 但每次采样的跳变量只有 5 µs，远低于 1 ms 阈值。
        for (int i = 0; i < 2000; ++i) {
            time.AdvanceMono(10 * kMs);
            time.AdvanceWall(10 * kMs + 5 * kUs);
            health.Tick(time.mono());
        }
        CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
        CHECK_EQ(health.anomaly_count(), 0);
        CHECK_EQ(health.jump_count(), 0);
        CHECK_EQ(health.stall_count(), 0);
    }

    {
        FakeTime time(1 * kSecond, 100 * kSecond);
        keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), MakeOptions(time));
        health.Tick(time.mono());
        // 任务里给的"每拍 0.5 µs"（50 ppm @ 10 ms）同样不应触发。
        for (int i = 0; i < 1000; ++i) {
            time.AdvanceMono(10 * kMs);
            time.AdvanceWall(10 * kMs + kUs / 2);
            health.Tick(time.mono());
        }
        CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
        CHECK_EQ(health.anomaly_count(), 0);
    }
}

// [6] ReportTo：聚合触发源 -> degraded；单调钟停摆 -> 专用触发源 -> safe_stop。
void TestReportToSupervisor() {
    std::printf("[6] ReportTo -> Supervisor 降级（分级）\n");
    FakeTime time(1 * kSecond, 100 * kSecond);
    keel::ClockHealth::Options clock_options = MakeOptions(time);
    clock_options.stall_trigger = "clock.monotonic";
    keel::ClockHealth health = keel::ClockHealth::Create(MakeConfig(), clock_options);

    keel::Supervisor::Options options;
    options.now = [&time]() { return time.mono(); };
    options.recovery_hold_ns = 50 * kMs;
    options.action_timeout_ns = 1 * kSecond;
    options.confirmation_from = keel::Level::kSafeStop;

    std::vector<keel::DegradationRule> rules = {
        {"clock", keel::Level::kNormal, keel::Level::kDegraded, 0, "degrade"},
        {"clock.monotonic", keel::Level::kNormal, keel::Level::kSafeStop, 0, "safe_stop"},
    };
    keel::Supervisor supervisor(std::move(rules), options);

    std::atomic<uint64_t> degrade_actions{0};
    std::atomic<uint64_t> safe_stop_actions{0};
    supervisor.OnAction("degrade", [&degrade_actions](keel::Level) {
        degrade_actions.fetch_add(1, std::memory_order_relaxed);
        return true;
    });
    supervisor.OnAction("safe_stop", [&safe_stop_actions](keel::Level) {
        safe_stop_actions.fetch_add(1, std::memory_order_relaxed);
        return true;
    });

    health.Tick(time.mono());
    RunFor(health, time, 30 * kMs);
    health.ReportTo(supervisor);
    CHECK(!supervisor.trigger_unhealthy("clock"));
    CHECK(!supervisor.trigger_unhealthy("clock.monotonic"));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), keel::Level::kNormal);

    // 墙钟前跳：聚合 "clock" 不健康；专用停摆触发源保持健康。
    time.AdvanceMono(10 * kMs);
    time.JumpWall(250 * static_cast<int64_t>(kMs));
    health.Tick(time.mono());
    CHECK_STATE(health.state(), keel::ClockHealth::State::kJumped);
    health.ReportTo(supervisor);
    CHECK(supervisor.trigger_unhealthy("clock"));
    CHECK(!supervisor.trigger_unhealthy("clock.monotonic"));
    supervisor.Tick();
    CHECK(WaitFor(degrade_actions, 1));
    CHECK_LEVEL(supervisor.level(), keel::Level::kDegraded);
    CHECK_EQ(safe_stop_actions.load(), 0);

    // 回收动作结果；等锁存期过去后 ReportTo 解除触发源，级别自动恢复。
    CHECK(ReapActions(supervisor, 1));
    for (uint64_t elapsed = 0; elapsed < 250 * kMs; elapsed += 1 * kMs) {
        time.Advance(1 * kMs);
        health.Tick(time.mono());
        health.ReportTo(supervisor);
        supervisor.Tick();
    }
    CHECK(!supervisor.trigger_unhealthy("clock"));
    CHECK_LEVEL(supervisor.level(), keel::Level::kNormal);

    // 单调钟停摆：两个触发源都不健康；最严一级 safe_stop 生效。
    const uint64_t stall_start = time.mono();
    for (int i = 0; i < 10; ++i) {
        time.AdvanceWall(10 * kMs);
        health.Tick(time.mono());
    }
    CHECK_STATE(health.state(), keel::ClockHealth::State::kStalled);
    CHECK_EQ(health.last_anomaly_ns(), stall_start);
    health.ReportTo(supervisor);
    CHECK(supervisor.trigger_unhealthy("clock"));
    CHECK(supervisor.trigger_unhealthy("clock.monotonic"));
    supervisor.Tick();
    CHECK(WaitFor(safe_stop_actions, 1));
    CHECK(ReapActions(supervisor, 2));
    CHECK_LEVEL(supervisor.level(), keel::Level::kSafeStop);
    // 取最严一级：不会先跑一遍 degraded 动作。
    CHECK_EQ(degrade_actions.load(), 1);
}

/// F08 的融合窗口：与 merger.h 的判定同构（|Δt| > sync_window 就不产出）。
/// 唯一的区别是它有一个可选的 ClockHealth 消费者：在丢弃对齐失败的样本时，
/// 如果时钟状态不是 kOk，就记一条专用的 clock 拒绝计数，而不是只让 unpaired
/// 静默增长。
class FusionWindow {
public:
    explicit FusionWindow(uint64_t window_ns) : window_ns_(window_ns) {}

    void Offer(uint64_t timestamp_a, uint64_t timestamp_b) {
        a_ts_ = timestamp_a;
        b_ts_ = timestamp_b;
        has_pair_ = true;
    }

    void Poll(const keel::ClockHealth& health) {
        if (!has_pair_) {
            return;
        }
        has_pair_ = false;
        const uint64_t diff = a_ts_ > b_ts_ ? a_ts_ - b_ts_ : b_ts_ - a_ts_;
        if (diff <= window_ns_) {
            ++merged_;
            return;
        }
        if (health.state() != keel::ClockHealth::State::kOk) {
            ++clock_rejections_;  // 有专用时钟信号：停摆不再静默
        } else {
            ++unpaired_;  // 没有时钟证据时，仍只是普通的对齐失败
        }
    }

    uint64_t merged() const { return merged_; }
    uint64_t unpaired() const { return unpaired_; }
    uint64_t clock_rejections() const { return clock_rejections_; }

private:
    uint64_t window_ns_;
    uint64_t a_ts_ = 0;
    uint64_t b_ts_ = 0;
    bool has_pair_ = false;
    uint64_t merged_ = 0;
    uint64_t unpaired_ = 0;
    uint64_t clock_rejections_ = 0;
};

// [7] F08 复现：墙钟跳变 -> 融合输出停摆，但不再没有任何时钟异常信号。
//     传感器 A 用单调轴打时间戳，传感器 B 用墙钟打时间戳（F08b 的错位来源）。
void TestF08NoSilentStall() {
    std::printf("[7] F08：墙钟跳变 -> 融合输出停摆不再静默\n");
    FakeTime time(1 * kSecond, 100 * kSecond);
    keel::ClockHealth health =
        keel::ClockHealth::Create(MakeConfig(), MakeOptions(time, /*hold_ns=*/1 * kSecond));
    health.Tick(time.mono());

    keel::Supervisor::Options options;
    options.now = [&time]() { return time.mono(); };
    options.recovery_hold_ns = 50 * kMs;
    options.action_timeout_ns = 1 * kSecond;
    keel::Supervisor supervisor(
        {{"clock", keel::Level::kNormal, keel::Level::kDegraded, 0, "degrade"}}, options);
    std::atomic<uint64_t> degrade_actions{0};
    supervisor.OnAction("degrade", [&degrade_actions](keel::Level) {
        degrade_actions.fetch_add(1, std::memory_order_relaxed);
        return true;
    });

    FusionWindow fusion(20 * kMs);
    const uint64_t mono_base = time.mono();
    const uint64_t stamp_base = time.wall();
    // B 相对墙钟的修正量：阶段 3 时钟稳定后，绝对时间组件重新锚定。
    uint64_t b_offset_ns = 0;

    auto round = [&](bool report) {
        time.Advance(2 * kMs);
        // A 用单调轴打时间戳，B 用墙钟打时间戳；两者起点对齐。
        const uint64_t a_ts = time.mono() - mono_base + stamp_base;
        const uint64_t b_ts = time.wall() - b_offset_ns;
        fusion.Offer(a_ts, b_ts);
        fusion.Poll(health);
        health.Tick(time.mono());
        if (report) {
            health.ReportTo(supervisor);
            supervisor.Tick();
        }
    };

    // 阶段 1：对齐，正常融合。
    for (int i = 0; i < 50; ++i) {
        round(true);
    }
    const uint64_t merged_clean = fusion.merged();
    CHECK(merged_clean > 30ull);
    CHECK_EQ(fusion.clock_rejections(), 0);
    CHECK_LEVEL(supervisor.level(), keel::Level::kNormal);

    // 阶段 2：墙钟前跳 250 ms。B 的时间戳跟着跳，A 不受影响 -> 持续错位。
    time.JumpWall(250 * static_cast<int64_t>(kMs));
    const uint64_t merged_mark = fusion.merged();
    const uint64_t reject_mark = fusion.clock_rejections();
    bool saw_jumped = false;
    for (int i = 0; i < 50; ++i) {
        round(true);
        if (health.state() == keel::ClockHealth::State::kJumped) {
            saw_jumped = true;
        }
    }
    const uint64_t merged_skewed = fusion.merged() - merged_mark;
    const uint64_t clock_rejections = fusion.clock_rejections() - reject_mark;

    // F08 的数据面现象仍在：时间戳错位，融合输出停摆。
    CHECK_EQ(merged_skewed, 0);
    // 但它不再静默：ClockHealth 给出 kJumped，融合消费者记了 clock 拒绝，
    // Supervisor 也执行了降级动作。
    CHECK(saw_jumped);
    CHECK(clock_rejections > 0ull);
    CHECK(WaitFor(degrade_actions, 1));
    CHECK_LEVEL(supervisor.level(), keel::Level::kDegraded);

    // 阶段 3：墙钟稳定后，绝对时间戳组件重新对齐（offset 撤销）。
    const uint64_t merged_resume_mark = fusion.merged();
    b_offset_ns = 250 * kMs;
    for (int i = 0; i < 700; ++i) {  // 700 × 2 ms = 1.4 s，覆盖 1 s 锁存 + 恢复静默期
        round(true);
    }
    const uint64_t merged_resumed = fusion.merged() - merged_resume_mark;
    CHECK(merged_resumed > 50ull);
    CHECK_STATE(health.state(), keel::ClockHealth::State::kOk);
    CHECK_LEVEL(supervisor.level(), keel::Level::kNormal);

    std::printf(
        "      merged: clean=%llu skew=%llu resumed=%llu; clock_rejections=%llu unpaired=%llu\n",
        static_cast<unsigned long long>(merged_clean),
        static_cast<unsigned long long>(merged_skewed),
        static_cast<unsigned long long>(merged_resumed),
        static_cast<unsigned long long>(clock_rejections),
        static_cast<unsigned long long>(fusion.unpaired()));
}

}  // namespace

int main() {
    std::printf("keel clock_health_test\n");
    TestNormalClock();
    TestWallJump();
    TestMonotonicStall();
    TestUncertainWhenSamplingStops();
    TestNtpSlew();
    TestReportToSupervisor();
    TestF08NoSilentStall();

    if (g_failures == 0) {
        std::printf("\n全部通过\n");
        return 0;
    }
    std::printf("\n%d 个失败\n", g_failures);
    return 1;
}
