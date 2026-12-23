// graph_runner_health_test.cc —— GraphRunner 的挂起检测 / 健康统计回归。
//
// 背景：docs/52 F05b 实测出单线程执行器的实时性盲区——planner 在 Step() 里
// sleep 300~500 ms，挂起期间 ticks / deadline_misses 都不变，事后也无法知道
// "到底停了多久、停在哪"。Scheduler 有 overruns，GraphRunner 没有。
//
// 判据（对应 docs/64-runner-health.md）：
//   1. 正常 1000 拍：ticks=1000、overruns=0、stalled_ticks=0、deadline_misses=0
//   2. 组件挂起 300 ms：挂起**期间**外部按"距 last_tick_ns 的年龄 > 2×period"
//      检出；返回后 overruns ≥ 1、max_step_ns/max_tick_ns ≥ 300 ms、stalled_ticks ≥ 1
//   3. 外部线程读 health() 能定位到 stage=step / phase / node（不是只知道"停了"）
//   4. per_node 的步数与最长单步和组件实际的忙等时长对得上（两个不同周期）
//   5. 1 万拍统计开/关的每拍开销差（零新增 clock_gettime，delta 应只有几十 ns）
//   6. 门控等待显示为 stage=gate，不会被误当成组件挂起
//   7. 统计关闭后 stats() 照旧、health() 不再更新（热路径的明确取舍）
//
// 时间判据都给了 10% 容差：这里是"挂起可见性"测试，不是延迟基准。

#include "keel/graph.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;
const char* g_case = "<未开始>";

void Fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::printf("[FAIL] %s:%d [%s] %s\n", file, line, g_case, what.c_str());
}

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        Fail(__FILE__, line, std::string("断言失败: ") + expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

constexpr uint64_t k1ms = 1000000ull;
constexpr uint64_t k10ms = 10ull * k1ms;
constexpr uint64_t k1s = 1000ull * k1ms;

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

/// 忙等。测试里要精确控制单步耗时，不能用 sleep（唤醒延迟会混进来）。
void BusyWait(uint64_t ns) {
    const uint64_t deadline = NowNs() + ns;
    while (NowNs() < deadline) {
    }
}

keel::NodeSpec Node(const char* name, uint64_t period_ns, std::vector<const char*> after = {},
                    std::vector<const char*> inputs = {}, std::vector<const char*> outputs = {},
                    const char* process = nullptr) {
    keel::NodeSpec node;
    node.name = name;
    node.period_ns = period_ns;
    node.after = std::move(after);
    node.inputs = std::move(inputs);
    node.outputs = std::move(outputs);
    node.process = process;
    return node;
}

std::optional<keel::Schedule> BuildOk(const std::vector<keel::NodeSpec>& nodes, int line) {
    std::string error;
    auto schedule = keel::BuildSchedule(nodes, &error);
    Check(schedule.has_value(), "BuildSchedule", line);
    if (!schedule) {
        std::printf("  [error] %s\n", error.c_str());
    }
    return schedule;
}

/// 不耗时的组件（只数步数）。
class NoopComponent : public keel::Component {
public:
    bool Step() override {
        ++steps;
        return true;
    }
    uint64_t steps = 0;  // 单线程执行，不需要原子
};

/// 每步忙等 busy_ns 的组件。
class SpinComponent : public keel::Component {
public:
    explicit SpinComponent(uint64_t busy_ns) : busy_ns_(busy_ns) {}

    bool Step() override {
        ++steps;
        if (busy_ns_ != 0) {
            BusyWait(busy_ns_);
        }
        return true;
    }

    uint64_t steps = 0;

private:
    uint64_t busy_ns_;
};

/// 只挂起一次：armed 后下一次 Step 睡 hang_ns，之后恢复正常。
class HangOnceComponent : public keel::Component {
public:
    explicit HangOnceComponent(uint64_t hang_ns) : hang_ns_(hang_ns) {}

    void Arm() { armed_ = true; }
    bool Step() override {
        ++steps;
        if (armed_) {
            armed_ = false;
            std::this_thread::sleep_for(std::chrono::nanoseconds(hang_ns_));
        }
        return true;
    }

    uint64_t steps = 0;

private:
    uint64_t hang_ns_;
    bool armed_ = false;
};

/// 第一次 Step 返回 true，第二次返回 false（测提前停止后的 health 收尾）。
class StopAfterOneComponent : public keel::Component {
public:
    bool Step() override {
        ++steps;
        return steps < 2;  // 第二次返回 false
    }
    uint64_t steps = 0;
};

// ---------------------------------------------------------------- 1. 稳态
void TestSteadyState() {
    std::printf("== 正常 1000 拍：无超期、无停滞\n");
    // 1 s 的周期：本用例只验证计数与发布时机，不希望共享机器上一次 100 ms 的抢占
    // 就把 deadline_misses/stalled_ticks 判成非 0。
    const std::vector<keel::NodeSpec> nodes = {
        Node("sensor", k1s),
        Node("planner", k1s, {"sensor"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    NoopComponent sensor;
    NoopComponent planner;
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&sensor, &planner}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    CHECK(runner->base_period_ns() == k1s);
    CHECK(runner->RunTicks(1000));

    const keel::GraphRunnerStats health = runner->health();
    CHECK(health.ticks == 1000);
    CHECK(health.deadline_misses == 0);
    CHECK(health.overruns == 0);
    CHECK(health.stalled_ticks == 0);
    CHECK(health.steps == 2000);
    CHECK(health.gate_misses == 0);
    CHECK(health.per_node.size() == 2);
    CHECK(health.per_node[0].name == "sensor");
    CHECK(health.per_node[1].name == "planner");
    CHECK(health.per_node[0].steps == 1000);
    CHECK(health.per_node[1].steps == 1000);
    CHECK(health.per_node[0].overruns == 0);
    CHECK(health.last_tick_ns != 0);
    CHECK(health.last_progress_ns >= health.last_tick_ns);
    CHECK(!health.running);
    CHECK(health.stage == keel::GraphRunnerStage::kIdle);
    CHECK(health.tick_age_ns(health.last_tick_ns) == 0);
    CHECK(health.max_tick_ns > 0);
    CHECK(runner->ticks() == 1000);
    std::printf("  1000 拍: max_tick=%.2f us, max_step=%.2f us, steps=%llu\n",
                static_cast<double>(health.max_tick_ns) / 1000.0,
                static_cast<double>(health.max_step_ns) / 1000.0,
                static_cast<unsigned long long>(health.steps));
}

// ------------------------------------------------- 2/3. 挂起：外部检出 + 定位
void TestHangDetection() {
    std::printf("== 组件挂起 300 ms：挂起期间外部检出并定位，返回后计数追认\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("sensor", k10ms),
        Node("planner", k10ms, {"sensor"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    NoopComponent sensor;
    HangOnceComponent planner(300 * k1ms);
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&sensor, &planner}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    CHECK(runner->RunTicks(20));  // 先跑 20 拍，让 last_tick_ns 有一个稳定值
    const keel::GraphRunnerStats before = runner->health();
    CHECK(before.ticks == 20);
    CHECK(before.last_tick_ns != 0);
    CHECK(!before.running);

    // 外部看门狗：只读 health()，不改 runner 的任何状态。
    std::atomic<bool> stop_watch{false};
    std::atomic<bool> detected{false};
    std::atomic<uint64_t> detected_age{0};
    std::atomic<uint64_t> detected_phase{0};
    std::atomic<uint64_t> detected_node{0};
    std::atomic<int> detected_stage{static_cast<int>(keel::GraphRunnerStage::kIdle)};
    std::thread watcher([&] {
        uint64_t mark = 0;
        bool have_mark = false;
        while (!stop_watch.load(std::memory_order_acquire)) {
            const keel::GraphRunnerStats snapshot = runner->health();
            if (snapshot.running && snapshot.last_tick_ns != 0) {
                if (!have_mark || snapshot.last_tick_ns != mark) {
                    mark = snapshot.last_tick_ns;
                    have_mark = true;
                } else {
                    const uint64_t now_ns = NowNs();
                    const uint64_t age = now_ns > mark ? now_ns - mark : 0;
                    // 判据：整拍完成时刻超过 2×period 没动，且 runner 还在跑。
                    if (age > 2 * schedule->base_period_ns) {
                        detected.store(true, std::memory_order_release);
                        detected_age.store(age, std::memory_order_relaxed);
                        detected_phase.store(snapshot.phase, std::memory_order_relaxed);
                        detected_node.store(snapshot.node, std::memory_order_relaxed);
                        detected_stage.store(static_cast<int>(snapshot.stage),
                                             std::memory_order_relaxed);
                        break;
                    }
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });

    planner.Arm();
    const uint64_t started = NowNs();
    CHECK(runner->RunTicks(1));  // 这一拍在 planner 的 Step 里停 300 ms
    const uint64_t blocked_ns = NowNs() - started;
    stop_watch.store(true, std::memory_order_release);
    watcher.join();

    const keel::GraphRunnerStats after = runner->health();
    CHECK(blocked_ns >= 270 * k1ms);
    CHECK(after.ticks == 21);
    CHECK(after.overruns >= 1);
    CHECK(after.max_step_ns >= 270 * k1ms);
    CHECK(after.max_tick_ns >= 270 * k1ms);
    CHECK(after.stalled_ticks >= 1);
    CHECK(after.deadline_misses >= 1);
    CHECK(after.per_node[1].overruns >= 1);  // planner 单步 > 10 ms
    CHECK(after.per_node[1].max_step_ns >= 270 * k1ms);
    CHECK(after.last_tick_ns > before.last_tick_ns);
    CHECK(after.last_tick_ns - before.last_tick_ns >= 270 * k1ms);
    CHECK(!after.running);
    CHECK(after.stage == keel::GraphRunnerStage::kIdle);

    // 挂起期间外部看到的东西：不是"某个计数器变了"，而是"心跳年龄超阈值"。
    CHECK(detected.load(std::memory_order_acquire));
    CHECK(detected_age.load() > 2 * schedule->base_period_ns);
    CHECK(detected_phase.load() == 1);  // planner 在相位 1（sensor 之后）
    CHECK(detected_node.load() == 1);   // 节点下标 1 = planner
    CHECK(detected_stage.load() == static_cast<int>(keel::GraphRunnerStage::kStep));
    std::printf(
        "  挂起 %.2f ms；外部在 %.2f ms 检出（阈值 2×period=%.2f ms），"
        "位置 stage=%s phase=%llu node=%llu\n",
        static_cast<double>(blocked_ns) / 1e6, static_cast<double>(detected_age.load()) / 1e6,
        static_cast<double>(2 * schedule->base_period_ns) / 1e6,
        keel::GraphRunnerStageName(keel::GraphRunnerStage::kStep),
        static_cast<unsigned long long>(detected_phase.load()),
        static_cast<unsigned long long>(detected_node.load()));
    std::printf(
        "  返回后: overruns=%llu max_step=%.2f ms max_tick=%.2f ms stalled_ticks=%llu "
        "deadline_misses=%llu\n",
        static_cast<unsigned long long>(after.overruns),
        static_cast<double>(after.max_step_ns) / 1e6, static_cast<double>(after.max_tick_ns) / 1e6,
        static_cast<unsigned long long>(after.stalled_ticks),
        static_cast<unsigned long long>(after.deadline_misses));
}

// ------------------------------------------------------------- 4. per_node
void TestPerNodeStats() {
    std::printf("== per_node：两个不同周期的组件各自统计\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("slow", 3 * k1ms),  // 每 3 拍跑一次
        Node("fast", k1ms),      // 每拍都跑
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->base_period_ns == k1ms);
    SpinComponent slow(200 * 1000ull);  // 200 us
    SpinComponent fast(40 * 1000ull);   // 40 us
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&slow, &fast}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    CHECK(runner->RunTicks(6));

    const keel::GraphRunnerStats health = runner->health();
    CHECK(health.ticks == 6);
    CHECK(health.per_node.size() == 2);
    CHECK(health.per_node[0].name == "slow");
    CHECK(health.per_node[1].name == "fast");
    CHECK(health.per_node[0].steps == 2);  // 第 0、3 拍
    CHECK(health.per_node[1].steps == 6);
    CHECK(health.steps == 8);
    CHECK(health.overruns == health.per_node[0].overruns + health.per_node[1].overruns);
    CHECK(health.per_node[0].max_step_ns >= 200 * 1000ull);
    CHECK(health.per_node[1].max_step_ns >= 40 * 1000ull);
    CHECK(health.max_step_ns ==
          std::max(health.per_node[0].max_step_ns, health.per_node[1].max_step_ns));
    CHECK(health.total_step_ns ==
          health.per_node[0].total_step_ns + health.per_node[1].total_step_ns);
    CHECK(health.per_node[0].mean_us() >= 200.0);
    CHECK(health.per_node[1].mean_us() >= 40.0);
    CHECK(runner->stats()[0].max_step_ns == health.per_node[0].max_step_ns);
    std::printf("  slow: steps=2 max=%.1f us; fast: steps=6 max=%.1f us\n",
                health.per_node[0].max_us(), health.per_node[1].max_us());
}

// --------------------------------------------------------------- 5. 开销
void TestOverhead() {
    std::printf("== 开销：1 万拍，健康统计开 vs 关\n");
    const std::vector<keel::NodeSpec> nodes = {Node("noop", k10ms)};
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    constexpr uint64_t kTicksPerRound = 10000;
    constexpr int kRounds = 5;
    NoopComponent with_stats_component;
    NoopComponent without_stats_component;
    std::string error;
    auto with_stats = keel::GraphRunner::Create(*schedule, {&with_stats_component}, &error);
    CHECK(with_stats.has_value());
    if (!with_stats) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    auto without_stats = keel::GraphRunner::Create(*schedule, {&without_stats_component}, &error);
    CHECK(without_stats.has_value());
    if (!without_stats) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    without_stats->SetStatsEnabled(false);
    with_stats->RunTicks(200);     // 预热
    without_stats->RunTicks(200);  // 预热

    uint64_t best_with = std::numeric_limits<uint64_t>::max();
    uint64_t best_without = std::numeric_limits<uint64_t>::max();
    for (int round = 0; round < kRounds; ++round) {
        if (round % 2 == 0) {
            const uint64_t t0 = NowNs();
            CHECK(with_stats->RunTicks(kTicksPerRound));
            best_with = std::min(best_with, NowNs() - t0);
            const uint64_t t1 = NowNs();
            CHECK(without_stats->RunTicks(kTicksPerRound));
            best_without = std::min(best_without, NowNs() - t1);
        } else {
            const uint64_t t0 = NowNs();
            CHECK(without_stats->RunTicks(kTicksPerRound));
            best_without = std::min(best_without, NowNs() - t0);
            const uint64_t t1 = NowNs();
            CHECK(with_stats->RunTicks(kTicksPerRound));
            best_with = std::min(best_with, NowNs() - t1);
        }
    }
    const double with_ns = static_cast<double>(best_with) / static_cast<double>(kTicksPerRound);
    const double without_ns =
        static_cast<double>(best_without) / static_cast<double>(kTicksPerRound);
    const double delta_ns = with_ns - without_ns;
    CHECK(with_stats->health().ticks == 200 + kTicksPerRound * kRounds);
    // 判据只防"退化成每拍取多次时钟 / 加锁"这类结构性问题：2 us/拍 已是宽松上限。
    Check(delta_ns < 2000.0, "每拍新增开销 < 2 us", __LINE__);
    std::printf("  统计开: %.1f ns/拍，统计关: %.1f ns/拍，新增: %+.1f ns/拍（%+.2f%%）\n", with_ns,
                without_ns, delta_ns, without_ns > 0 ? delta_ns / without_ns * 100.0 : 0.0);
    CHECK(without_stats->health().ticks == 0);  // 关闭后不再发布
    CHECK(without_stats->ticks() == 200 + kTicksPerRound * kRounds);
}

// ----------------------------------------------------------- 6. 门控阶段
void TestGateStageVisible() {
    std::printf("== 门控等待：stage=gate，与组件挂起可区分\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("detector", k10ms, {}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {"detector"}, {"scan"}, {"cmd"}, "control"),
    };
    keel::GraphOptions options;
    options.process = "control";
    options.cross_process = keel::CrossProcessMode::kChannelGate;
    std::string error;
    const auto schedule = keel::BuildSchedule(nodes, options, &error);
    CHECK(schedule.has_value());
    if (!schedule) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    NoopComponent planner;
    keel::GraphRunner* runner_ptr = nullptr;
    uint64_t stage_at_gate = 0;
    uint64_t phase_at_gate = 0;
    uint64_t node_at_gate = 0;
    bool running_at_gate = false;
    keel::GateWaitFn waiter = [&](const keel::Gate&, uint64_t) {
        const keel::GraphRunnerStats snapshot = runner_ptr->health();
        stage_at_gate = static_cast<uint64_t>(snapshot.stage);
        phase_at_gate = snapshot.phase;
        node_at_gate = snapshot.node;
        running_at_gate = snapshot.running;
        std::this_thread::sleep_for(std::chrono::milliseconds(15));  // 合法长等待
        return true;
    };
    auto runner = keel::GraphRunner::Create(*schedule, {&planner}, waiter, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    runner_ptr = &*runner;
    CHECK(runner->RunTicks(1));
    CHECK(stage_at_gate == static_cast<uint64_t>(keel::GraphRunnerStage::kGate));
    CHECK(phase_at_gate == 0);
    CHECK(node_at_gate == 1);  // planner 的节点下标（detector 是远端节点 0）
    CHECK(running_at_gate);
    const keel::GraphRunnerStats health = runner->health();
    CHECK(health.ticks == 1);
    CHECK(health.max_tick_ns >= 14 * k1ms);  // 等待时间计入整拍
    CHECK(health.deadline_misses == 1);      // 15 ms > 10 ms
    std::printf("  等待中: stage=%s phase=%llu node=%llu；整拍 %.2f ms，stalled_ticks=%llu\n",
                keel::GraphRunnerStageName(keel::GraphRunnerStage::kGate),
                static_cast<unsigned long long>(phase_at_gate),
                static_cast<unsigned long long>(node_at_gate),
                static_cast<double>(health.max_tick_ns) / 1e6,
                static_cast<unsigned long long>(health.stalled_ticks));
}

// --------------------------------------------------- 7. 关闭统计 / 提前停止
void TestStatsDisabled() {
    std::printf("== 关闭健康统计：stats() 照旧，health() 停更\n");
    const std::vector<keel::NodeSpec> nodes = {Node("tick", k10ms)};
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    NoopComponent component;
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&component}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    runner->SetStatsEnabled(false);
    CHECK(!runner->stats_enabled());
    CHECK(runner->RunTicks(100));
    CHECK(runner->ticks() == 100);
    CHECK(runner->stats().size() == 1);
    CHECK(runner->stats()[0].steps == 100);
    const keel::GraphRunnerStats health = runner->health();
    CHECK(health.ticks == 0);  // 从未发布
    CHECK(health.last_tick_ns == 0);
    CHECK(!health.running);
    CHECK(health.per_node.size() == 1);
    CHECK(health.per_node[0].name == "tick");
    CHECK(health.per_node[0].steps == 0);  // 发布槽没更新；跑完后应看 stats()
    std::printf("  关闭后: ticks()=%llu, stats().steps=%llu, health().ticks=%llu\n",
                static_cast<unsigned long long>(runner->ticks()),
                static_cast<unsigned long long>(runner->stats()[0].steps),
                static_cast<unsigned long long>(health.ticks));
}

void TestEarlyStopHealth() {
    std::printf("== 提前停止：running 收尾，last_tick_ns 不把半拍算成完成\n");
    const std::vector<keel::NodeSpec> nodes = {Node("stop", k10ms)};
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    StopAfterOneComponent component;
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&component}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  [error] %s\n", error.c_str());
        return;
    }
    CHECK(!runner->RunTicks(5));  // 第二拍 Step 返回 false
    CHECK(runner->ticks() == 1);  // 第二拍没有完成
    CHECK(runner->stats()[0].steps == 2);
    const keel::GraphRunnerStats health = runner->health();
    CHECK(health.ticks == 1);  // 只发布了完整的第一拍
    CHECK(!health.running);
    CHECK(health.stage == keel::GraphRunnerStage::kIdle);
    CHECK(health.last_tick_ns != 0);
    CHECK(health.tick_age_ns(health.last_tick_ns) == 0);
    std::printf("  ticks=%llu stats.steps=%llu health.ticks=%llu running=%d stage=%s\n",
                static_cast<unsigned long long>(runner->ticks()),
                static_cast<unsigned long long>(runner->stats()[0].steps),
                static_cast<unsigned long long>(health.ticks), health.running ? 1 : 0,
                keel::GraphRunnerStageName(health.stage));
}

// ------------------------------------------------ 8. stalled() 阈值（纯逻辑）
void TestStalledThreshold() {
    std::printf("== stalled()：2×period 是阈值，1× 只是超期\n");
    keel::GraphRunnerStats snapshot;
    snapshot.running = true;
    snapshot.last_tick_ns = 1000;
    snapshot.last_progress_ns = 1000;
    const uint64_t period = k10ms;
    CHECK(!snapshot.stalled(1000, period));                  // 刚完成
    CHECK(!snapshot.stalled(1000 + period, period));         // 1×：只是超期
    CHECK(!snapshot.stalled(1000 + 2 * period, period));     // 恰好 2×：不算
    CHECK(snapshot.stalled(1000 + 2 * period + 1, period));  // 超过 2×：算
    snapshot.last_progress_ns = 1000 + 2 * period + 1;       // 心跳更新后恢复
    CHECK(!snapshot.stalled(1000 + 2 * period + 1, period));
    snapshot.running = false;
    CHECK(!snapshot.stalled(1000 + 100 * period, period));  // 空闲不是挂起
    CHECK(snapshot.tick_age_ns(1000 + 5 * period) == 5 * period);
    CHECK(snapshot.progress_age_ns(0) == 0);
    snapshot.running = true;
    snapshot.last_tick_ns = 0;
    snapshot.last_progress_ns = 0;
    CHECK(!snapshot.stalled(1000 + 100 * period, period));  // 从未心跳不算挂起
    CHECK(snapshot.tick_age_ns(1000) == 0);                 // 还没完整跑过一拍
}

}  // namespace

int main() {
    struct CaseEntry {
        const char* name;
        void (*run)();
    };
    const CaseEntry cases[] = {
        {"稳态", TestSteadyState},          {"挂起检测", TestHangDetection},
        {"per_node", TestPerNodeStats},     {"开销", TestOverhead},
        {"门控阶段", TestGateStageVisible}, {"关闭统计", TestStatsDisabled},
        {"提前停止", TestEarlyStopHealth},  {"停滞阈值", TestStalledThreshold},
    };
    for (const CaseEntry& entry : cases) {
        g_case = entry.name;
        entry.run();
    }

    if (g_failures != 0) {
        std::printf("%s 项检查中有 %s 项失败\n", std::to_string(g_checks).c_str(),
                    std::to_string(g_failures).c_str());
        return 1;
    }
    std::printf("全部 %s 项检查通过\n", std::to_string(g_checks).c_str());
    return 0;
}
