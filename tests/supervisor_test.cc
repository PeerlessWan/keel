// Keel Supervisor（降级链）的测试。
//
// 规格见 docs/01-architecture.md §11.2、docs/03-runtime.md §4.7 与 docs/29-supervisor.md。
// 这里钉死五条最容易出错的语义：
//   1. 防抖：确认窗口内恢复不降级（含"恢复发生在两次 Tick 之间"）；
//   2. 动作失败：不重试、直接升级、到顶后不再自动重试；
//   3. 多触发源：同时确认取最严一级，只执行那一级的动作；
//   4. 恢复：逐级 + 静默期 + 从 kSafeStop 起必须显式确认；
//   5. Tick 实时性：动作卡死时 Tick 照常返回，超时按失败处理，迟到结果丢弃。
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。退出码 0 表示通过。

#include "keel/supervisor.h"
#include "keel/health.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <memory>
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

#define CHECK_EQ(a, b)                                                                             \
    do {                                                                                           \
        const long long va = static_cast<long long>(a);                                            \
        const long long vb = static_cast<long long>(b);                                            \
        if (va != vb) {                                                                            \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, va, \
                        vb);                                                                       \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

#define CHECK_LEVEL(got, want)                                                   \
    do {                                                                         \
        const keel::Level vg = (got);                                            \
        const keel::Level vw = (want);                                           \
        if (vg != vw) {                                                          \
            std::printf("  FAIL %s:%d  level %s, want %s\n", __FILE__, __LINE__, \
                        keel::LevelName(vg), keel::LevelName(vw));               \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

/// 可手工推进的时钟：确认窗口 / 静默期 / 动作超时全部不依赖 sleep，确定性可重复。
class FakeClock {
public:
    explicit FakeClock(uint64_t start_ns) : now_ns_(start_ns) {}

    uint64_t now() const { return now_ns_; }
    void Set(uint64_t ns) { now_ns_ = ns; }
    void Advance(uint64_t ns) { now_ns_ += ns; }

private:
    uint64_t now_ns_;
};

keel::Supervisor::Options MakeOptions(FakeClock& clock) {
    keel::Supervisor::Options options;
    options.now = [&clock]() { return clock.now(); };
    // 一小时：绝大多数用例都不该撞上动作超时。假时钟经常一次跳 1 s（静默期），
    // 如果超时也是 1 s，跳时钟本身就会把"还在飞"的动作判成超时——那是另一条用例。
    options.action_timeout_ns = 3600ull * 1000 * 1000 * 1000;
    options.recovery_hold_ns = 1000;
    options.confirmation_from = keel::Level::kSafeStop;
    options.max_inflight_actions = 4;
    return options;
}

using Level = keel::Level;

/// 只等条件，不 Tick（用于"动作线程确实起来了"这类观察）。
template <typename Pred>
bool WaitFor(Pred pred, int max_ms = 2000) {
    for (int i = 0; i < max_ms; ++i) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return pred();
}

/// 等动作收尾的预算。本文件的动作都是微秒级，5 s 只是"永不失败"的上界。
constexpr uint64_t kWaitNs = 5ull * 1000 * 1000 * 1000;

/// 等所有已派发的动作线程真正收尾，再 Tick 一拍让状态机回收结果。
///
/// 这是本文件"等动作"的**唯一**写法。以前是两套自制握手：Quiesce 反复 Tick 直到
/// action_in_flight() 变 false，以及 TickUntil(stats().action_ok == N)——两套都在
/// "睡 1 ms 再看一眼"，靠的是时序而不是 happens-before。Supervisor::WaitForActions
/// 给的是后者：它返回 true 时，动作线程对捕获对象（ActionLog 的 mutex / levels 等）
/// 的访问已经全部结束，测试可以安全离开作用域；TSan 也认这条边。
///
/// 返回 false 表示有动作没在预算内收尾（卡死 / 预算给得太小），调用方用 CHECK 断言。
bool Settle(keel::Supervisor& supervisor, uint64_t timeout_ns = kWaitNs) {
    if (!supervisor.WaitForActions(timeout_ns)) {
        return false;
    }
    supervisor.Tick();  // 回收结果：action_ok / action_failed / level 由这一拍更新
    return true;
}

/// 用例收尾：等动作线程收尾并回收结果。
///
/// 析构也会做同样的事（有界），但显式等在失败时能定位到**具体用例**，而不是让问题
/// 在析构里静默地超预算放弃。
void Quiesce(keel::Supervisor& supervisor) {
    CHECK(Settle(supervisor));
}

/// 记录动作被调用的次数与入参级别（多线程安全）。
struct ActionLog {
    std::atomic<int> calls{0};
    std::atomic<int> last_level{-1};
    mutable std::mutex mutex;
    std::vector<Level> levels;

    keel::Supervisor::Action Bind(bool result) {
        return [this, result](Level level) {
            // calls 最后才 +1：观察者看到它变化时，levels / last_level 一定已经写完
            // （TSan/ASan 下动作线程会慢很多，这个顺序否则会读到"次数到了、内容没到"）。
            {
                std::lock_guard<std::mutex> lock(mutex);
                levels.push_back(level);
            }
            last_level.store(static_cast<int>(level));
            calls.fetch_add(1);
            return result;
        };
    }

    int Calls() const { return calls.load(); }
    Level Last() const { return static_cast<Level>(last_level.load()); }
    size_t Count(Level level) const {
        std::lock_guard<std::mutex> lock(mutex);
        size_t n = 0;
        for (Level item : levels) {
            if (item == level) {
                ++n;
            }
        }
        return n;
    }
};

// ------------------------------------------------------------------ 用例

// [1] 单触发：确认窗口内不降级，窗口一满就降级，动作被调用一次（且只一次）。
void TestSingleTrigger() {
    std::printf("[1] 单触发：确认期过后降级，动作调用一次\n");
    FakeClock clock(1'000'000);
    keel::Supervisor supervisor(
        {{"perception.fatal", Level::kNormal, Level::kSafeStop, 500, "pull_over"}},
        MakeOptions(clock));

    ActionLog log;
    supervisor.OnAction("pull_over", log.Bind(true));

    CHECK_LEVEL(supervisor.level(), Level::kNormal);
    CHECK_EQ(supervisor.rule_count(), 1);
    CHECK_EQ(supervisor.trigger_count(), 1);

    // 未确认前不降级：窗口从"被 Tick 观察到"的那一拍开始算。
    CHECK(supervisor.Report("perception.fatal", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kNormal);
    CHECK_EQ(supervisor.stats().transitions, 0);
    CHECK_EQ(supervisor.stats().confirm_windows, 1);

    clock.Advance(499);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kNormal);
    CHECK_EQ(log.Calls(), 0);

    // 满 500 ns：确认，迁移到 kSafeStop 并派发动作。
    clock.Advance(1);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK_EQ(supervisor.stats().transitions, 1);

    // 动作在独立线程里跑：用公开的 WaitForActions 等它真的返回，再断言它被调用一次、
    // 入参是目标级别。以前这里是 TickUntil(轮询 log.Calls())——靠时序，不是同步。
    CHECK(Settle(supervisor));
    CHECK_EQ(supervisor.ActionCount(), 1);
    CHECK_EQ(supervisor.PendingActions(), 0);
    CHECK_EQ(log.Calls(), 1);
    CHECK_LEVEL(log.Last(), Level::kSafeStop);
    CHECK_EQ(log.Count(Level::kSafeStop), 1);

    // 继续 Tick 一秒钟：不再重复派发（触发源仍然不健康，但级别已经是 to）。
    for (int i = 0; i < 100; ++i) {
        clock.Advance(10);
        supervisor.Tick();
    }
    CHECK_EQ(log.Calls(), 1);
    CHECK_EQ(supervisor.stats().action_ok, 1);
    CHECK_EQ(supervisor.stats().escalations, 0);
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    Quiesce(supervisor);
}

// [2] 防抖：确认期内恢复不降级；恢复发生在两次 Tick 之间也必须让窗口作废。
void TestDebounceJitter() {
    std::printf("[2] 抖动：确认期内恢复不降级\n");
    FakeClock clock(1'000'000);
    keel::Supervisor supervisor(
        {{"sensor.dropout", Level::kNormal, Level::kDegraded, 500, "limit_speed"}},
        MakeOptions(clock));
    ActionLog log;
    supervisor.OnAction("limit_speed", log.Bind(true));

    // 2a. 5 次"丢一帧就恢复"：一次都不该降级。
    for (int i = 0; i < 5; ++i) {
        CHECK(supervisor.Report("sensor.dropout", false));
        supervisor.Tick();   // 开窗
        clock.Advance(100);  // 100 < 500：确认期没走完
        CHECK(supervisor.Report("sensor.dropout", true));
        supervisor.Tick();  // 恢复：窗口作废
        clock.Advance(1);
    }
    CHECK_LEVEL(supervisor.level(), Level::kNormal);
    CHECK_EQ(supervisor.stats().transitions, 0);
    CHECK_EQ(log.Calls(), 0);
    CHECK_EQ(supervisor.stats().confirm_windows, 5);  // 5 次抖动 = 5 次开窗，一次都没走完

    // 2b. 恢复发生在两次 Tick 之间：epoch 必须让窗口重来，而不是继续累计。
    CHECK(supervisor.Report("sensor.dropout", false));
    supervisor.Tick();  // 窗口起点 T
    clock.Advance(100);
    CHECK(supervisor.Report("sensor.dropout", true));   // 中间恢复过
    CHECK(supervisor.Report("sensor.dropout", false));  // 立刻又坏，但 Tick 没看见恢复
    supervisor.Tick();                                  // 必须重新开窗（T+100），而不是沿用 T
    clock.Advance(499);                                 // 距新窗口 499
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kNormal);
    clock.Advance(1);  // 满 500
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 1);

    // 2c. 对照组：confirm_ns == 0 时同样的输入立刻降级——证明 2a/2b 不是"根本没生效"。
    FakeClock clock2(1'000'000);
    keel::Supervisor immediate(
        {{"sensor.dropout", Level::kNormal, Level::kDegraded, 0, "limit_speed"}},
        MakeOptions(clock2));
    ActionLog immediate_log;
    immediate.OnAction("limit_speed", immediate_log.Bind(true));
    CHECK(immediate.Report("sensor.dropout", false));
    immediate.Tick();
    CHECK_LEVEL(immediate.level(), Level::kDegraded);
    Quiesce(immediate);
    Quiesce(supervisor);
}

// [3] 动作失败：每一级只试一次，失败即升级，到顶后不再自动重试。
void TestActionFailureEscalates() {
    std::printf("[3] 动作失败：逐级升级，不无限重试\n");
    FakeClock clock(1'000'000);
    // 三个级别用三个不同的触发源，避免"规则自己升级"和"动作失败升级"抢同一拍。
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kDegraded, 0, "d1"},
                                 {"b", Level::kDegraded, Level::kSafeStop, 0, "d2"},
                                 {"c", Level::kSafeStop, Level::kEmergency, 0, "d3"}},
                                MakeOptions(clock));

    ActionLog log;
    supervisor.OnAction("d1", log.Bind(false));
    supervisor.OnAction("d2", log.Bind(false));
    supervisor.OnAction("d3", log.Bind(false));

    CHECK(supervisor.Report("a", false));
    supervisor.Tick();  // 降级到 kDegraded，派发 d1
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);

    // 每一步都是"先等动作线程返回，再 Tick 一拍回收"。先等的好处：回收是**确定的一拍**，
    // 所以可以按精确次数断言，不必轮询 stats()——以前那种"睡 1 ms 再看一眼"的写法会
    // 看到"下一级的动作线程已经起来了"这种中间态（TSan 下尤其明显）。
    CHECK(Settle(supervisor));
    CHECK_EQ(supervisor.stats().action_failed, 1);
    CHECK_EQ(log.Count(Level::kDegraded), 1);
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);  // 失败 → 升级，且动作照常派发

    CHECK(Settle(supervisor));
    CHECK_EQ(supervisor.stats().action_failed, 2);
    CHECK_EQ(log.Count(Level::kSafeStop), 1);
    CHECK_LEVEL(supervisor.level(), Level::kEmergency);

    CHECK(Settle(supervisor));
    CHECK_EQ(supervisor.stats().action_failed, 3);
    CHECK_EQ(log.Count(Level::kEmergency), 1);
    CHECK_LEVEL(supervisor.level(), Level::kEmergency);

    // 每一级只尝试一次：再 Tick 一秒也不会自己重试。
    for (int i = 0; i < 100; ++i) {
        clock.Advance(1000);
        supervisor.Tick();
    }
    CHECK_EQ(log.Calls(), 3);
    CHECK_EQ(supervisor.stats().action_failed, 3);
    CHECK_EQ(supervisor.stats().escalations, 2);
    CHECK_EQ(supervisor.stats().transitions, 3);
    CHECK_EQ(supervisor.stats().retries, 0);
    // 到顶后失败的动作可以被显式重试，但只有调用 Retry() 才会重试。
    CHECK(supervisor.Retry());
    CHECK(!supervisor.Retry());  // 一次性的：用完就没了，直到下一次失败
    supervisor.Tick();           // retry_requested_ 在下一拍才变成一次派发
    CHECK(Settle(supervisor));   // 等这次重试的动作返回，并由这一拍回收
    CHECK_EQ(log.Calls(), 4);
    CHECK_EQ(supervisor.stats().action_failed, 4);
    CHECK_EQ(supervisor.stats().retries, 1);
    CHECK_LEVEL(supervisor.level(), Level::kEmergency);
    for (int i = 0; i < 50; ++i) {
        supervisor.Tick();
    }
    CHECK_EQ(log.Calls(), 4);
    Quiesce(supervisor);
}

// [4] 多触发源：同时确认时取最严一级，只执行那一级的动作。
void TestMultipleTriggersStrictestWins() {
    std::printf("[4] 多触发源：取最严一级\n");
    std::vector<keel::DegradationRule> rules = {
        {"t1.low", Level::kNormal, Level::kDegraded, 100, "limit_speed"},
        {"t2.mid", Level::kNormal, Level::kSafeStop, 100, "pull_over"},
        {"t3.high", Level::kNormal, Level::kEmergency, 100, "cut_power"},
    };
    // 上报顺序不该影响结果：两种顺序都试一遍。
    for (int order = 0; order < 2; ++order) {
        FakeClock clock(1'000'000);
        keel::Supervisor supervisor(rules, MakeOptions(clock));
        ActionLog log;
        supervisor.OnAction("limit_speed", log.Bind(true));
        supervisor.OnAction("pull_over", log.Bind(true));
        supervisor.OnAction("cut_power", log.Bind(true));

        if (order == 0) {
            CHECK(supervisor.Report("t1.low", false));
            CHECK(supervisor.Report("t2.mid", false));
            CHECK(supervisor.Report("t3.high", false));
        } else {
            CHECK(supervisor.Report("t3.high", false));
            CHECK(supervisor.Report("t2.mid", false));
            CHECK(supervisor.Report("t1.low", false));
        }
        supervisor.Tick();
        clock.Advance(99);
        supervisor.Tick();
        CHECK_LEVEL(supervisor.level(), Level::kNormal);
        clock.Advance(1);
        supervisor.Tick();

        // 三条规则同一拍确认：直接到最严一级。
        CHECK_LEVEL(supervisor.level(), Level::kEmergency);
        CHECK(Settle(supervisor));
        CHECK_EQ(log.Calls(), 1);
        CHECK_EQ(log.Count(Level::kEmergency), 1);
        CHECK_EQ(log.Count(Level::kSafeStop), 0);  // 较轻的级别不执行
        CHECK_EQ(log.Count(Level::kDegraded), 0);
        CHECK_EQ(supervisor.stats().transitions, 1);
        CHECK_EQ(supervisor.stats().escalations, 0);
        Quiesce(supervisor);
    }

    // 已降级后，从 kNormal 声明的较轻规则不能把级别拉回去。
    FakeClock clock(1'000'000);
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kSafeStop, 0, "stop"},
                                 {"b", Level::kNormal, Level::kDegraded, 0, "limit"}},
                                MakeOptions(clock));
    ActionLog log;
    supervisor.OnAction("stop", log.Bind(true));
    supervisor.OnAction("limit", log.Bind(true));
    CHECK(supervisor.Report("a", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(supervisor.Report("b", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK_EQ(log.Count(Level::kDegraded), 0);
    Quiesce(supervisor);
}

// [5] 恢复：逐级下降、静默期、从 kSafeStop 起必须显式确认；故障会打断恢复。
void TestRecoveryPath() {
    std::printf("[5] 恢复路径：逐级 + 静默期 + 确认门\n");
    FakeClock clock(1'000'000);
    keel::Supervisor::Options options = MakeOptions(clock);
    options.recovery_hold_ns = 1000;
    options.confirmation_from = Level::kSafeStop;
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kDegraded, 0, "d1"},
                                 {"b", Level::kDegraded, Level::kSafeStop, 0, "d2"}},
                                options);

    ActionLog log;
    supervisor.OnAction("d1", log.Bind(true));
    supervisor.OnAction("d2", log.Bind(true));
    std::vector<std::pair<Level, Level>> transitions;
    supervisor.SetLevelCallback(
        [&transitions](Level from, Level to) { transitions.emplace_back(from, to); });

    // 降到 kSafeStop：两步。
    CHECK(supervisor.Report("a", false));
    supervisor.Tick();
    CHECK(supervisor.Report("b", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 2);
    CHECK(!supervisor.action_in_flight());  // 两拍都已经回收过结果

    // Clear 只解除触发源，不会立刻改变级别。
    CHECK(supervisor.Clear("a"));
    CHECK(supervisor.Clear("b"));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK_EQ(supervisor.stats().recoveries, 0);

    // 静默期早就过了，但 kSafeStop 不会自动恢复：必须确认。
    clock.Advance(1000ull * 1000 * 1000);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK_EQ(supervisor.stats().recoveries, 0);
    CHECK(supervisor.awaiting_confirmation());
    CHECK(supervisor.ConfirmRecovery());

    // 一次确认只降一级：kSafeStop -> kDegraded。
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK_EQ(supervisor.stats().recoveries, 1);
    CHECK(!supervisor.awaiting_confirmation());

    // kDegraded -> kNormal 是自动的，但仍然要重新安静一个 recovery_hold_ns。
    supervisor.Tick();  // 重新开始计静默期
    clock.Advance(999);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    clock.Advance(1);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kNormal);
    CHECK_EQ(supervisor.stats().recoveries, 2);
    CHECK_EQ(transitions.size(), 4);
    if (transitions.size() == 4) {
        CHECK(transitions[2].first == Level::kSafeStop &&
              transitions[2].second == Level::kDegraded);
        CHECK(transitions[3].first == Level::kDegraded && transitions[3].second == Level::kNormal);
    }
    Quiesce(supervisor);

    // 故障打断恢复：静默期内再来一次故障，静默期与已给的确认都作废。
    FakeClock clock2(1'000'000);
    keel::Supervisor::Options options2 = MakeOptions(clock2);
    options2.recovery_hold_ns = 1000;
    keel::Supervisor sup2({{"a", Level::kNormal, Level::kDegraded, 0, "d1"}}, options2);
    ActionLog log2;
    sup2.OnAction("d1", log2.Bind(true));
    CHECK(sup2.Report("a", false));
    sup2.Tick();
    CHECK_LEVEL(sup2.level(), Level::kDegraded);
    CHECK(sup2.Clear("a"));
    sup2.Tick();  // 静默期起点
    clock2.Advance(500);
    CHECK(sup2.Report("a", false));  // 静默期内又坏了
    sup2.Tick();
    clock2.Advance(1000);
    sup2.Tick();
    CHECK_LEVEL(sup2.level(), Level::kDegraded);  // 不恢复
    // kDegraded 低于 confirmation_from，本来就不需要人工确认。
    CHECK(!sup2.ConfirmRecovery());
    Quiesce(sup2);
}

// [5b] 确认语义的边界：静默期未满给授权 → Tick 不会提前恢复；故障作废授权。
void TestConfirmationBoundary() {
    std::printf("[5b] 确认的边界：授权不提前恢复，故障作废授权\n");
    FakeClock clock(1'000'000);
    keel::Supervisor::Options options = MakeOptions(clock);
    options.recovery_hold_ns = 1000;
    options.confirmation_from = Level::kSafeStop;
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kSafeStop, 0, "stop"}}, options);
    ActionLog log;
    supervisor.OnAction("stop", log.Bind(true));

    CHECK(supervisor.Report("a", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 1);
    CHECK(!supervisor.action_in_flight());
    CHECK(supervisor.Clear("a"));
    CHECK(supervisor.ConfirmRecovery());  // 静默期还没走完，先给授权
    supervisor.Tick();                    // 静默期起点
    clock.Advance(500);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);  // 授权不等于立即恢复
    CHECK(!supervisor.recovery_ready());
    clock.Advance(500);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);  // 静默期满 + 授权已给 → 降一级

    // 再升到 kSafeStop，这次给授权后立刻来故障：授权必须作废。
    CHECK(supervisor.Report("a", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    // 等上一个动作收尾：有动作在飞时不计算静默期（见 Tick 的 TryRecover）。
    CHECK(Settle(supervisor));
    CHECK(!supervisor.action_in_flight());
    CHECK(supervisor.Clear("a"));
    CHECK(supervisor.ConfirmRecovery());
    CHECK(supervisor.Report("a", false));  // 授权之后、静默期满之前又坏了
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(supervisor.Clear("a"));
    supervisor.Tick();  // 静默期起点
    clock.Advance(1000ull * 1000 * 1000);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);  // 授权已作废，不能自己恢复
    CHECK(supervisor.awaiting_confirmation());
    CHECK(supervisor.ConfirmRecovery());
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    Quiesce(supervisor);
}

// [6] 动作超时：Tick 不被阻塞，超时按失败升级，卡住的动作被放弃。
void TestActionTimeoutDoesNotBlockTick() {
    std::printf("[6] 动作超时：Tick 不被阻塞\n");
    FakeClock clock(1'000'000);
    keel::Supervisor::Options options = MakeOptions(clock);
    options.action_timeout_ns = 1000;  // 1 us（假时钟）
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kDegraded, 0, "slow"},
                                 {"b", Level::kDegraded, Level::kSafeStop, 0, "stop"}},
                                options);

    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<bool> still_blocked{true};
    ActionLog log;
    supervisor.OnAction("slow", [&](Level) {
        started.store(true);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        still_blocked.store(false);
        return true;
    });
    supervisor.OnAction("stop", log.Bind(true));

    CHECK(supervisor.Report("a", false));
    supervisor.Tick();  // 迁移 + 在独立线程里启动 slow
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK(WaitFor([&started]() { return started.load(); }));

    // 动作卡在循环里时，Tick 仍然是"只做原子操作"的一小段：200 拍远小于 100 ms。
    const auto begin = std::chrono::steady_clock::now();
    for (int i = 0; i < 200; ++i) {
        supervisor.Tick();
    }
    const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(
                                std::chrono::steady_clock::now() - begin)
                                .count();
    std::printf("  200 次 Tick 耗时 %lld us（动作仍在阻塞中）\n",
                static_cast<long long>(elapsed_us));
    CHECK(elapsed_us < 100'000);
    CHECK(still_blocked.load());

    // 超时：不等待动作，直接按失败升级；卡住的线程还在跑。
    clock.Advance(1000);
    supervisor.Tick();
    CHECK_EQ(supervisor.stats().action_timed_out, 1);
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(supervisor.stats().escalations == 1);
    CHECK(still_blocked.load());

    // 降级链没有被卡死的动作堵住：kSafeStop 的动作照常执行成功。
    //
    // 这里**不能**用 WaitForActions：它等的是"全部在飞收尾"，而 slow 正故意卡着。
    // 用 WaitForCompletedActions(1) 等"累计收尾数 >= 1"——此刻唯一可能收尾的就是 stop，
    // 所以返回 true 就等价于"stop 的动作线程已经返回"（slow 的线程还在阻塞循环里）。
    CHECK(supervisor.WaitForCompletedActions(1, kWaitNs));
    CHECK_EQ(log.Calls(), 1);
    CHECK(still_blocked.load());  // 证明确实不是"等 slow 也回来了"
    supervisor.Tick();            // 回收 stop 的结果
    CHECK_EQ(supervisor.stats().action_ok, 1);
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);

    // 放行迟到的动作：返回值 true，但结果被丢弃，级别不变。
    release.store(true);
    CHECK(Settle(supervisor));  // 现在没有故意卡住的动作了，可以等"全部收尾"
    CHECK(!still_blocked.load());
    // 迟到的成功仍然计入 action_ok（"执行成功"与"结果被采用"是两件事），
    // 但它没有参与任何状态迁移。
    CHECK_EQ(supervisor.stats().discarded_results, 1);
    CHECK_EQ(supervisor.stats().action_ok, 2);
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    Quiesce(supervisor);
}

// [7] 与真实 Watchdog 集成：kFatal → Supervisor 降到 kSafeStop。
void TestWatchdogIntegration() {
    std::printf("[7] Watchdog 集成：kFatal -> kSafeStop\n");
    FakeClock clock(10'000'000);
    keel::Watchdog watchdog({"perception"}, 1'000'000, 3, [&clock]() { return clock.now(); });
    keel::Supervisor supervisor(
        {{"perception.degraded", Level::kNormal, Level::kDegraded, 200'000, "limit_speed"},
         {"perception.fatal", Level::kNormal, Level::kSafeStop, 300'000, "pull_over"}},
        MakeOptions(clock));

    ActionLog log;
    supervisor.OnAction("limit_speed", log.Bind(true));
    supervisor.OnAction("pull_over", log.Bind(true));

    // 胶水：Watchdog 的状态机 -> 触发源。第二个参数是 **healthy**：
    // "degraded" 从第一次超期起不健康，"fatal" 只在 kFatal 时不健康（kDegraded 时健康）。
    watchdog.SetCallback([&supervisor](const keel::HealthRecord& record) {
        supervisor.Report("perception.degraded", record.state == keel::HealthState::kOk);
        supervisor.Report("perception.fatal", record.state != keel::HealthState::kFatal);
    });

    // 正常心跳：不降级。
    for (int i = 0; i < 5; ++i) {
        clock.Advance(100'000);
        CHECK(watchdog.Beat(0));
        watchdog.Check();
        supervisor.Tick();
    }
    CHECK_LEVEL(supervisor.level(), Level::kNormal);

    // 停心跳：第 1 个超期窗口 → kDegraded → 限速。
    clock.Advance(1'000'000);
    watchdog.Check();
    CHECK(watchdog.state(0) == keel::HealthState::kDegraded);
    CHECK(supervisor.trigger_unhealthy("perception.degraded"));
    CHECK(!supervisor.trigger_unhealthy("perception.fatal"));
    supervisor.Tick();  // 开窗
    clock.Advance(200'000);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 1);

    // 继续超期：连续 3 个窗口 → kFatal → 靠边停车。
    clock.Advance(1'000'000);
    watchdog.Check();
    clock.Advance(1'000'000);
    watchdog.Check();
    CHECK(watchdog.state(0) == keel::HealthState::kFatal);
    CHECK(supervisor.trigger_unhealthy("perception.fatal"));
    supervisor.Tick();  // 开窗
    clock.Advance(299'999);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    clock.Advance(1);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Count(Level::kSafeStop), 1);

    // 心跳回来：看门狗回 kOk、两个触发源都解除，但 kSafeStop 要人工确认。
    for (int i = 0; i < 3; ++i) {
        clock.Advance(100'000);
        CHECK(watchdog.Beat(0));
        watchdog.Check();
        supervisor.Tick();
    }
    CHECK(watchdog.state(0) == keel::HealthState::kOk);
    CHECK(!supervisor.trigger_unhealthy("perception.degraded"));
    CHECK(Settle(supervisor));
    CHECK(!supervisor.action_in_flight());
    supervisor.Tick();  // 静默期起点
    clock.Advance(2'000'000'000);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(supervisor.awaiting_confirmation());
    CHECK(supervisor.ConfirmRecovery());
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK_EQ(supervisor.stats().transitions, 2);
    CHECK_EQ(supervisor.stats().recoveries, 1);
    Quiesce(supervisor);
}

// [7b] 真实时钟 + 真实线程的最小集成冒烟：证明它不是只能在假时钟下工作。
void TestWatchdogRealClock() {
    std::printf("[7b] Watchdog 集成（真实时钟）\n");
    keel::Watchdog watchdog({"worker"}, 5ull * 1000 * 1000, 2);  // 5 ms，连续 2 次即 kFatal
    keel::Supervisor::Options options;
    options.action_timeout_ns = 1000ull * 1000 * 1000;
    options.recovery_hold_ns = 1000ull * 1000 * 1000;
    keel::Supervisor supervisor(
        {{"worker.fatal", Level::kNormal, Level::kSafeStop, 10ull * 1000 * 1000, "stop"}}, options);
    ActionLog log;
    supervisor.OnAction("stop", log.Bind(true));
    watchdog.SetCallback([&supervisor](const keel::HealthRecord& record) {
        supervisor.Report("worker.fatal", record.state != keel::HealthState::kFatal);
    });

    // 心跳线程跑 10 ms 后停止：之后看门狗连续超期，升级 kFatal。
    std::atomic<bool> beating{true};
    std::thread beater([&watchdog, &beating]() {
        while (beating.load(std::memory_order_acquire)) {
            watchdog.Beat(0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    beating.store(false);
    beater.join();

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && supervisor.level() != Level::kSafeStop) {
        watchdog.Check();
        supervisor.Tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 1);
    std::printf("  真实时钟：看门狗 %s -> Supervisor %s，动作 %d 次\n",
                keel::HealthStateName(watchdog.state(0)), keel::LevelName(supervisor.level()),
                log.Calls());
    Quiesce(supervisor);
}

// [8] 每一级驻留：从 kNormal 声明的规则不会带着旧窗口连跳两级。
void TestPerLevelDwell() {
    std::printf("[8] 每级驻留：确认窗口按级重新计时\n");
    FakeClock clock(1'000'000);
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kDegraded, 100, "d1"},
                                 {"b", Level::kDegraded, Level::kSafeStop, 300, "d2"}},
                                MakeOptions(clock));
    ActionLog log;
    supervisor.OnAction("d1", log.Bind(true));
    supervisor.OnAction("d2", log.Bind(true));

    CHECK(supervisor.Report("a", false));
    CHECK(supervisor.Report("b", false));
    supervisor.Tick();  // a 开窗；b 不适用（current < from）
    clock.Advance(100);
    supervisor.Tick();  // a 确认 → kDegraded
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    // b 的窗口从下一拍才开始：a 已经"不健康很久了"，但 b 不能立刻跟着跳。
    supervisor.Tick();
    clock.Advance(299);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    clock.Advance(1);
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kSafeStop);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 2);
    Quiesce(supervisor);
}

// [9] 退化输入：空规则、非法规则、缺失动作、时钟回退、槽位耗尽。
void TestDegenerateInputs() {
    std::printf("[9] 退化输入\n");
    FakeClock clock(1'000'000);

    // 空规则集：未知触发源明确失败，级别永远是 kNormal。
    keel::Supervisor empty({}, MakeOptions(clock));
    CHECK_EQ(empty.rule_count(), 0);
    CHECK_EQ(empty.trigger_count(), 0);
    CHECK(!empty.Report("nobody", false));
    CHECK(!empty.Report(nullptr, false));
    empty.Tick();
    CHECK_LEVEL(empty.level(), Level::kNormal);
    CHECK_EQ(empty.stats().unknown_triggers, 2);
    CHECK(!empty.trigger_unhealthy("nobody"));
    CHECK(!empty.ConfirmRecovery());  // 级别低于确认门

    // 非法规则：空 trigger、from >= to。丢弃并计数，剩余规则正常工作。
    keel::Supervisor supervisor({{nullptr, Level::kNormal, Level::kDegraded, 0, "a"},
                                 {"", Level::kNormal, Level::kDegraded, 0, "a"},
                                 {"x", Level::kDegraded, Level::kDegraded, 0, "a"},
                                 {"x", Level::kSafeStop, Level::kDegraded, 0, "a"},
                                 {"ok", Level::kNormal, Level::kDegraded, 0, "a"}},
                                MakeOptions(clock));
    CHECK_EQ(supervisor.rule_count(), 1);
    CHECK_EQ(supervisor.stats().invalid_rules, 4);
    ActionLog log;
    supervisor.OnAction("a", log.Bind(true));
    CHECK(supervisor.Report("ok", false));
    supervisor.Tick();
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK(Settle(supervisor));
    CHECK_EQ(log.Calls(), 1);
    Quiesce(supervisor);

    // 动作名缺失 / 未注册：级别照常迁移（安全状态不依赖动作是否注册），但会计数。
    FakeClock clock2(1'000'000);
    keel::Supervisor no_action({{"a", Level::kNormal, Level::kDegraded, 0, ""},
                                {"b", Level::kDegraded, Level::kSafeStop, 0, "not_registered"}},
                               MakeOptions(clock2));
    CHECK(no_action.Report("a", false));
    no_action.Tick();
    CHECK_LEVEL(no_action.level(), Level::kDegraded);
    CHECK(no_action.Report("b", false));
    no_action.Tick();
    no_action.Tick();
    CHECK_LEVEL(no_action.level(), Level::kSafeStop);
    CHECK_EQ(no_action.stats().action_missing, 2);
    CHECK_EQ(no_action.stats().action_ok, 0);
    CHECK(!no_action.action_in_flight());

    // 时钟回退：整拍跳过，不迁移、不误判恢复。
    FakeClock clock3(1'000'000);
    keel::Supervisor regressed({{"a", Level::kNormal, Level::kDegraded, 0, "d"}},
                               MakeOptions(clock3));
    ActionLog log3;
    regressed.OnAction("d", log3.Bind(true));
    regressed.Tick();
    clock3.Set(999'000);  // 回退
    CHECK(regressed.Report("a", false));
    regressed.Tick();
    CHECK_LEVEL(regressed.level(), Level::kNormal);
    CHECK_EQ(regressed.stats().clock_regressions, 1);
    clock3.Set(1'000'100);  // 追平后照常
    regressed.Tick();
    CHECK_LEVEL(regressed.level(), Level::kDegraded);
    Quiesce(regressed);

    // 槽位耗尽：动作卡死时不再开线程，但级别照常迁移（不阻塞降级链）。
    FakeClock clock4(1'000'000);
    keel::Supervisor::Options tight = MakeOptions(clock4);
    tight.max_inflight_actions = 1;
    tight.action_timeout_ns = 1000;
    keel::Supervisor exhausted({{"a", Level::kNormal, Level::kDegraded, 0, "block"},
                                {"b", Level::kDegraded, Level::kSafeStop, 0, "stop"}},
                               tight);
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    exhausted.OnAction("block", [&](Level) {
        started.store(true);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return true;
    });
    ActionLog log4;
    exhausted.OnAction("stop", log4.Bind(true));
    CHECK(exhausted.Report("a", false));
    exhausted.Tick();
    CHECK(WaitFor([&started]() { return started.load(); }));
    clock4.Advance(1000);
    exhausted.Tick();  // 超时 → 升级，但没有空闲槽位
    CHECK_LEVEL(exhausted.level(), Level::kSafeStop);
    CHECK_EQ(exhausted.stats().action_timed_out, 1);
    CHECK_EQ(exhausted.stats().action_dropped, 1);
    CHECK_EQ(log4.Calls(), 0);
    release.store(true);
    // 被放弃的动作返回后会被当作"迟到的结果"回收；回收完再让槽位析构。
    CHECK(Settle(exhausted));
    CHECK_EQ(exhausted.stats().discarded_results, 1);
    Quiesce(exhausted);
}

// [10] 析构语义（一）：析构会**等**动作收尾，"动作写完了"不再靠测试 sleep 抢时间。
//
// 老版本这里只能"出作用域 -> release -> WaitFor(finished)"：析构不等待，动作线程读
// release 与下一个用例复用同一段栈帧之间没有任何先后约束（TSan 抓到的正是这条）。
// 现在析构自己等，所以"析构返回时动作已经写完"是一条可以断言的语义。
void TestDestructorWaitsForAction() {
    std::printf("[10] 析构等待动作收尾\n");
    FakeClock clock(1'000'000);
    std::atomic<bool> started{false};
    std::atomic<bool> action_ran{false};

    keel::Supervisor::Options options = MakeOptions(clock);
    options.destruct_wait_ns = 5'000ull * 1000 * 1000;  // 5 s：宽松，慢机器（TSan）也够
    std::chrono::steady_clock::time_point before_dtor;
    {
        keel::Supervisor supervisor({{"a", Level::kNormal, Level::kSafeStop, 0, "slow"}}, options);
        // 动作捕获本函数的栈对象：析构**必须**等它返回，否则就是 UAF。
        supervisor.OnAction("slow", [&](Level) {
            started.store(true);
            std::this_thread::sleep_for(std::chrono::milliseconds(80));
            action_ran.store(true, std::memory_order_release);
            return true;
        });
        CHECK(supervisor.Report("a", false));
        supervisor.Tick();
        CHECK(WaitFor([&started]() { return started.load(); }));  // 动作线程已进 sleep
        before_dtor = std::chrono::steady_clock::now();
    }  // 析构：等动作线程返回（预算 5 s）
    const auto dtor_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - before_dtor)
                             .count();
    // 没有 WaitFor：析构返回时动作已经写完，这一读由析构建立的 happens-before 保护。
    CHECK(action_ran.load(std::memory_order_acquire));
    std::printf("  析构等待 %lld ms（动作 sleep 80 ms）\n", static_cast<long long>(dtor_ms));
    CHECK(dtor_ms >= 20);  // 确实等了：动作还剩大半个 sleep 没走完
}

// [10b] 析构语义（二）：动作超过 destruct_wait_ns 还没返回时，析构**放弃**它而不是挂住。
//
// 这是"有界等待"的另一半，也是刻意保留的残留：放弃之后动作线程仍然只写自己的槽位
// （Supervisor 的成员已经不在了），所以它捕获的对象必须由调用方保证活得够久——这里
// 靠 finished 的 release/acquire 建立先后，再退出作用域。
void TestDestructorGivesUpAfterBudget() {
    std::printf("[10b] 析构超预算后放弃（有界）\n");
    FakeClock clock(1'000'000);
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    std::atomic<bool> finished{false};

    std::chrono::steady_clock::time_point before_dtor;
    {
        keel::Supervisor::Options options = MakeOptions(clock);
        options.destruct_wait_ns = 30ull * 1000 * 1000;  // 预算 30 ms
        keel::Supervisor supervisor({{"a", Level::kNormal, Level::kSafeStop, 0, "stuck"}}, options);
        supervisor.OnAction("stuck", [&](Level) {
            started.store(true);
            while (!release.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            finished.store(true, std::memory_order_release);
            return true;
        });
        CHECK(supervisor.Report("a", false));
        supervisor.Tick();
        CHECK(WaitFor([&started]() { return started.load(); }));
        CHECK_EQ(supervisor.ActionCount(), 1);
        CHECK_EQ(supervisor.PendingActions(), 1);
        before_dtor = std::chrono::steady_clock::now();
    }  // 析构：最多等 30 ms
    const auto dtor_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - before_dtor)
                             .count();
    std::printf("  析构等待 %lld ms 后放弃（预算 30 ms）\n", static_cast<long long>(dtor_ms));
    CHECK(dtor_ms >= 20);     // 确实把预算等完了
    CHECK(dtor_ms < 2000);    // 但没有无限等
    CHECK(!finished.load());  // 动作仍卡着：说明析构是被预算结束的，不是等到了

    // 放弃之后动作线程仍在跑：它只碰自己的捕获对象，所以必须等它真的返回再离开作用域。
    release.store(true);
    CHECK(WaitFor([&finished]() { return finished.load(std::memory_order_acquire); }));
}

// [12] 收尾 API 本身：计数、预算、以及"只等到前 n 个"。
void TestActionDrainApi() {
    std::printf("[12] 收尾 API：ActionCount / PendingActions / WaitForActions\n");
    FakeClock clock(1'000'000);
    keel::Supervisor::Options options = MakeOptions(clock);
    options.action_timeout_ns = 0;  // 不判超时：本用例只关心"等"
    keel::Supervisor supervisor({{"a", Level::kNormal, Level::kDegraded, 0, "a1"},
                                 {"b", Level::kDegraded, Level::kSafeStop, 0, "a2"}},
                                options);

    // 没有动作时所有计数都是 0，两个 Wait 立刻返回 true（不必把预算等完）。
    CHECK_EQ(supervisor.ActionCount(), 0);
    CHECK_EQ(supervisor.CompletedActionCount(), 0);
    CHECK_EQ(supervisor.PendingActions(), 0);
    CHECK(supervisor.WaitForActions(kWaitNs));
    CHECK(supervisor.WaitForCompletedActions(0, kWaitNs));

    // 派发一个会阻塞的动作：计数立刻反映"已派发"，Wait 在预算用完后失败且不改变事实。
    std::atomic<bool> started{false};
    std::atomic<bool> release{false};
    supervisor.OnAction("a1", [&](Level) {
        started.store(true);
        while (!release.load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return true;
    });
    CHECK(supervisor.Report("a", false));
    supervisor.Tick();
    CHECK(WaitFor([&started]() { return started.load(); }));
    CHECK_EQ(supervisor.ActionCount(), 1);
    CHECK_EQ(supervisor.CompletedActionCount(), 0);
    CHECK_EQ(supervisor.PendingActions(), 1);
    CHECK(!supervisor.WaitForActions(5ull * 1000 * 1000));  // 5 ms：等不到
    CHECK_EQ(supervisor.PendingActions(), 1);               // 失败不改变事实
    CHECK(!supervisor.WaitForCompletedActions(1, 5ull * 1000 * 1000));

    release.store(true);
    CHECK(supervisor.WaitForActions(kWaitNs));
    CHECK_EQ(supervisor.CompletedActionCount(), 1);
    CHECK_EQ(supervisor.PendingActions(), 0);
    // Wait **不**回收结果：这一拍之前 action_ok 还是 0，Tick 之后才动。
    CHECK_EQ(supervisor.stats().action_ok, 0);
    supervisor.Tick();
    CHECK_EQ(supervisor.stats().action_ok, 1);

    // 缺失动作（没有起线程）不计入计数：它们是 stats() 的事，不是"在飞"。
    FakeClock clock2(1'000'000);
    keel::Supervisor no_action({{"x", Level::kNormal, Level::kDegraded, 0, "missing"}},
                               MakeOptions(clock2));
    CHECK(no_action.Report("x", false));
    no_action.Tick();
    CHECK_LEVEL(no_action.level(), Level::kDegraded);
    CHECK_EQ(no_action.stats().action_missing, 1);
    CHECK_EQ(no_action.ActionCount(), 0);
    CHECK_EQ(no_action.PendingActions(), 0);
    CHECK(no_action.WaitForActions(kWaitNs));
}

// [11] 多线程 Report：Report 是任意线程可调用的（但 Tick 只有一个线程）。
void TestConcurrentReports() {
    std::printf("[11] 多线程上报\n");
    keel::Supervisor::Options options;  // 真实时钟
    options.action_timeout_ns = 1000ull * 1000 * 1000;
    options.recovery_hold_ns = 1000ull * 1000 * 1000;
    options.max_inflight_actions = 4;
    keel::Supervisor supervisor({{"t0", Level::kNormal, Level::kDegraded, 1'000'000, "a"},
                                 {"t1", Level::kNormal, Level::kDegraded, 1'000'000, "a"},
                                 {"t2", Level::kNormal, Level::kDegraded, 1'000'000, "a"},
                                 {"t3", Level::kNormal, Level::kDegraded, 1'000'000, "a"}},
                                options);
    std::atomic<int> actions{0};
    supervisor.OnAction("a", [&actions](Level) {
        actions.fetch_add(1);
        return true;
    });

    constexpr int kThreads = 4;
    constexpr int kRounds = 500;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&supervisor, t]() {
            const std::vector<std::string> names = {"t0", "t1", "t2", "t3"};
            for (int i = 0; i < kRounds; ++i) {
                supervisor.Report(names[static_cast<size_t>(t)].c_str(), (i % 2) == 0);
            }
        });
    }
    for (int i = 0; i < 500; ++i) {
        supervisor.Tick();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    for (std::thread& thread : threads) {
        thread.join();
    }

    CHECK_EQ(supervisor.stats().reports, kThreads * kRounds);
    CHECK_EQ(supervisor.stats().unknown_triggers, 0);
    // 收尾：四条触发源全部不健康，确认期早已满足 → 稳定在 kDegraded。
    for (int t = 0; t < kThreads; ++t) {
        supervisor.Report(("t" + std::to_string(t)).c_str(), false);
    }
    supervisor.Tick();
    // 等动作线程收尾并回收（以前这里是 sleep_for(2 ms) + 再 Tick 一次）。
    CHECK(Settle(supervisor));
    CHECK_LEVEL(supervisor.level(), Level::kDegraded);
    CHECK_EQ(actions.load(), 1);
    CHECK_EQ(supervisor.stats().transitions, 1);
    Quiesce(supervisor);
}

}  // namespace

int main() {
    TestSingleTrigger();
    TestDebounceJitter();
    TestActionFailureEscalates();
    TestMultipleTriggersStrictestWins();
    TestRecoveryPath();
    TestConfirmationBoundary();
    TestActionTimeoutDoesNotBlockTick();
    TestWatchdogIntegration();
    TestWatchdogRealClock();
    TestPerLevelDwell();
    TestDegenerateInputs();
    TestDestructorWaitsForAction();
    TestDestructorGivesUpAfterBudget();
    TestConcurrentReports();
    TestActionDrainApi();

    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", g_failures);
    return 1;
}
