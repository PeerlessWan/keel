// Keel 健康监控 / 看门狗的测试。
//
// 规格见 docs/03-runtime.md §4.7（看门狗）与 docs/04-safety.md §2.5 / §4.1：
// 超时 → 记录超期 → 连续 N 次 → 降级/致命；看门狗不重启进程，只上报。
//
// 覆盖：
//   1. 正常心跳：全程 kOk，missed_windows == 0
//   2. 停止心跳：1 次超期 → kDegraded，连续 3 次 → kFatal（含 ==timeout 边界）
//   3. 恢复：kFatal 后 Beat 回到 kOk，missed_windows 保留，连续计数清零
//   4. all_ok() / any_fatal() 在多对象下的行为
//   5. 回调只在状态边界触发，精确断言次数、顺序与回调里看到的记录
//   6. 4 个线程各自 Beat 不同 index 跑 100 ms（真实 steady_clock）
//   7. 名字版 Beat 正确；未知名字返回 false；越界 index 不崩溃
//   8. 退化输入：timeout_ns = 0、fatal_after = 0、空对象集
//   9. 时钟回退：不产生巨大 gap，也不误判恢复
//  10. 启动宽限期：首次 Beat 前从构造时刻起算一个 timeout
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
// 退出码 0 表示全部通过。

#include "keel/health.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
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

#define CHECK_STATE(got, want)                                                   \
    do {                                                                         \
        const keel::HealthState vg = (got);                                      \
        const keel::HealthState vw = (want);                                     \
        if (vg != vw) {                                                          \
            std::printf("  FAIL %s:%d  state %s, want %s\n", __FILE__, __LINE__, \
                        keel::HealthStateName(vg), keel::HealthStateName(vw));   \
            ++g_failures;                                                        \
        }                                                                        \
    } while (0)

/// 可手工推进的时钟：让"超时/恢复/时钟回退"的测试不依赖 sleep，确定性可重复。
class FakeClock {
public:
    explicit FakeClock(uint64_t start_ns) : now_ns_(start_ns) {}

    uint64_t now() const { return now_ns_; }
    void Set(uint64_t ns) { now_ns_ = ns; }
    void Advance(uint64_t ns) { now_ns_ += ns; }

private:
    uint64_t now_ns_;
};

keel::Watchdog::NowFn FakeNow(FakeClock& clock) {
    return [&clock]() { return clock.now(); };
}

// ------------------------------------------------------------------ 用例

// [1] 正常心跳：每 100 us Beat 一次，每窗口 Check 一次，全程健康。
void TestNormalHeartbeat() {
    std::printf("[1] 正常心跳\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"worker"}, 1000, 3, FakeNow(clock));

    int callbacks = 0;
    wd.SetCallback([&callbacks](const keel::HealthRecord&) { ++callbacks; });

    for (int i = 1; i <= 100; ++i) {
        clock.Advance(100);
        CHECK(wd.Beat(0));
        wd.Check();
        CHECK_STATE(wd.state(0), keel::HealthState::kOk);
    }

    const keel::HealthRecord r = wd.record(0);
    CHECK_EQ(r.beats, 100);
    CHECK_EQ(r.missed_windows, 0);
    CHECK_EQ(r.max_gap_ns, 100);
    CHECK_EQ(r.last_beat_ns, 1'010'000);
    CHECK_EQ(callbacks, 0);
    CHECK(wd.all_ok());
    CHECK(!wd.any_fatal());
    CHECK_EQ(wd.size(), 1);
}

// [2] 停止心跳：一次超期即 kDegraded；连续 fatal_after 次后 kFatal。
void TestStopHeartbeat() {
    std::printf("[2] 停止心跳\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"worker"}, 1000, 3, FakeNow(clock));
    CHECK(wd.Beat(0));

    // 边界：gap 严格小于 timeout 时健康。
    clock.Advance(999);
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);
    CHECK_EQ(wd.record(0).missed_windows, 0);

    // gap == timeout 算超期（闭区间，钉死边界）。
    clock.Advance(1);
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 1);

    clock.Advance(100);
    wd.Check();  // 第 2 次连续超期：仍降级
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 2);

    clock.Advance(100);
    wd.Check();  // 第 3 次：升级致命
    CHECK_STATE(wd.state(0), keel::HealthState::kFatal);
    CHECK_EQ(wd.record(0).missed_windows, 3);
    CHECK(wd.any_fatal());
    CHECK(!wd.all_ok());

    // 同状态持续：不升级、不重复回调，但超期次数继续累计。
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kFatal);
    CHECK_EQ(wd.record(0).missed_windows, 4);
}

// [3] 恢复：kFatal 后 Beat → kOk；missed_windows 保留历史，连续计数清零。
void TestRecovery() {
    std::printf("[3] 心跳恢复\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"worker"}, 1000, 3, FakeNow(clock));
    CHECK(wd.Beat(0));

    for (int i = 0; i < 3; ++i) {
        clock.Advance(1000);
        wd.Check();
    }
    CHECK_STATE(wd.state(0), keel::HealthState::kFatal);
    CHECK_EQ(wd.record(0).missed_windows, 3);
    CHECK_EQ(wd.record(0).beats, 1);

    // 恢复：从 1'003'000 再到 1'003'500，期间累计间隔 3500 ns。
    clock.Advance(500);
    CHECK(wd.Beat(0));
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);
    CHECK_EQ(wd.record(0).missed_windows, 3);  // 历史保留
    CHECK_EQ(wd.record(0).beats, 2);
    CHECK_EQ(wd.record(0).last_beat_ns, 1'003'500);
    CHECK_EQ(wd.record(0).max_gap_ns, 3500);

    // 连续计数已清零：再超期一次只回降级，不应直接致命。
    clock.Advance(1000);
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 4);
}

// [4] 多对象：只要有一个致命，any_fatal() 就为真；恢复后重新 all_ok()。
void TestGraphHealth() {
    std::printf("[4] 整图健康\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"a", "b", "c"}, 1000, 3, FakeNow(clock));
    for (size_t i = 0; i < wd.size(); ++i) {
        CHECK(wd.Beat(i));
    }
    wd.Check();
    CHECK(wd.all_ok());
    CHECK(!wd.any_fatal());

    // 只停 b，a/c 每个窗口继续心跳。
    clock.Advance(1000);
    CHECK(wd.Beat(0));
    CHECK(wd.Beat(2));
    wd.Check();
    CHECK_STATE(wd.state(1), keel::HealthState::kDegraded);
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);
    CHECK(!wd.all_ok());
    CHECK(!wd.any_fatal());  // 降级还不是致命

    for (int i = 0; i < 2; ++i) {
        clock.Advance(1000);
        CHECK(wd.Beat(0));
        CHECK(wd.Beat(2));
        wd.Check();
    }
    CHECK_STATE(wd.state(1), keel::HealthState::kFatal);
    CHECK(wd.any_fatal());
    CHECK(!wd.all_ok());

    // b 恢复后整图重新健康。
    CHECK(wd.Beat(1));
    wd.Check();
    CHECK(wd.all_ok());
    CHECK(!wd.any_fatal());
    CHECK_EQ(wd.record(0).missed_windows, 0);
    CHECK_EQ(wd.record(2).missed_windows, 0);
}

// [5] 回调：精确断言只在状态边界触发，连续同状态不重复。
void TestCallbackTransitions() {
    std::printf("[5] 回调边界\n");
    FakeClock clock(5'000'000);
    keel::Watchdog wd({"worker"}, 100, 3, FakeNow(clock));

    struct Event {
        keel::HealthState state;
        uint64_t missed;
        uint64_t beats;
    };
    std::vector<Event> events;
    wd.SetCallback([&events](const keel::HealthRecord& r) {
        events.push_back(Event{r.state, r.missed_windows, r.beats});
    });

    // 20 个健康窗口：一次回调都不该有。
    for (int i = 0; i < 20; ++i) {
        clock.Advance(50);
        CHECK(wd.Beat(0));
        wd.Check();
    }
    CHECK_EQ(events.size(), 0);

    // kOk → kDegraded：第 1 次超期。
    clock.Advance(100);  // gap == timeout
    wd.Check();
    CHECK_EQ(events.size(), 1);
    CHECK_STATE(events[0].state, keel::HealthState::kDegraded);
    CHECK_EQ(events[0].missed, 1);
    CHECK_EQ(events[0].beats, 20);

    // 同状态重复：第 2 个连续超期窗口仍为 kDegraded，不重复回调。
    wd.Check();
    CHECK_EQ(events.size(), 1);
    CHECK_EQ(wd.record(0).missed_windows, 2);
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);

    // kDegraded → kFatal：第 3 个连续超期窗口（fatal_after = 3）。
    wd.Check();
    CHECK_EQ(events.size(), 2);
    CHECK_STATE(events[1].state, keel::HealthState::kFatal);
    CHECK_EQ(events[1].missed, 3);
    CHECK_EQ(events[1].beats, 20);

    // 致命状态持续 5 个窗口：不重复回调，但超期次数继续累计。
    for (int i = 0; i < 5; ++i) {
        wd.Check();
    }
    CHECK_EQ(events.size(), 2);
    CHECK_EQ(wd.record(0).missed_windows, 8);

    // Beat 本身不触发回调，只有随后的 Check 看到状态变化才触发。
    CHECK(wd.Beat(0));
    CHECK_EQ(events.size(), 2);
    wd.Check();

    // kFatal → kOk：恢复。
    CHECK_EQ(events.size(), 3);
    CHECK_STATE(events[2].state, keel::HealthState::kOk);
    CHECK_EQ(events[2].missed, 8);  // 历史保留
    CHECK_EQ(events[2].beats, 21);

    // 恢复后的健康窗口同样不重复回调。
    for (int i = 0; i < 10; ++i) {
        clock.Advance(50);
        CHECK(wd.Beat(0));
        wd.Check();
    }
    CHECK_EQ(events.size(), 3);

    // 关闭回调后，状态变化也不再通知。
    wd.SetCallback(nullptr);
    clock.Advance(100);
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(events.size(), 3);

    // kDegraded → kOk 也是边界，必须触发。
    FakeClock clock2(10'000);
    keel::Watchdog wd2({"worker"}, 100, 5, FakeNow(clock2));
    std::vector<keel::HealthState> seq;
    wd2.SetCallback([&seq](const keel::HealthRecord& r) { seq.push_back(r.state); });
    wd2.Beat(0);
    clock2.Advance(100);
    wd2.Check();
    CHECK_EQ(seq.size(), 1);
    CHECK_STATE(seq[0], keel::HealthState::kDegraded);
    wd2.Beat(0);
    wd2.Check();
    CHECK_EQ(seq.size(), 2);
    CHECK_STATE(seq[1], keel::HealthState::kOk);
}

// [6] 4 个线程 Beat 不同 index 跑 100 ms；主线程同时 Check。
void TestMultithreadedBeats() {
    std::printf("[6] 多线程心跳\n");
    constexpr size_t kThreads = 4;
    constexpr uint64_t kTimeoutNs = 1000ull * 1000 * 1000;  // 1 s，避免调度抖动误报
    keel::Watchdog wd({"t0", "t1", "t2", "t3"}, kTimeoutNs, 3);

    std::atomic<int> callbacks{0};
    wd.SetCallback([&callbacks](const keel::HealthRecord&) { ++callbacks; });

    std::atomic<int> done{0};
    std::atomic<uint64_t> beat_calls{0};
    const auto start = std::chrono::steady_clock::now();

    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (size_t i = 0; i < kThreads; ++i) {
        threads.emplace_back([&wd, &done, &beat_calls, i, start]() {
            while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100)) {
                wd.Beat(i);
                beat_calls.fetch_add(1, std::memory_order_relaxed);
                std::this_thread::sleep_for(std::chrono::microseconds(200));
            }
            done.fetch_add(1, std::memory_order_relaxed);
        });
    }

    while (done.load(std::memory_order_relaxed) < static_cast<int>(kThreads)) {
        wd.Check();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    for (auto& t : threads) {
        t.join();
    }
    wd.Check();

    uint64_t recorded = 0;
    for (size_t i = 0; i < kThreads; ++i) {
        const keel::HealthRecord r = wd.record(i);
        std::printf("  t%d beats=%llu\n", static_cast<int>(i),
                    static_cast<unsigned long long>(r.beats));
        CHECK(r.beats > 0);
        CHECK_STATE(r.state, keel::HealthState::kOk);
        recorded += r.beats;
    }
    CHECK_EQ(recorded, beat_calls.load(std::memory_order_relaxed));
    CHECK(wd.all_ok());
    CHECK(!wd.any_fatal());
    CHECK_EQ(callbacks.load(), 0);
}

// 同一窗口内多个对象同时致命：回调必须看到"完整窗口"后的状态，
// 否则第一个回调里触发安全动作时，会漏掉本轮另一个对象的致命状态。
void TestCallbackSeesCompleteWindow() {
    std::printf("[5b] 回调看到完整窗口\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"a", "b"}, 100, 1, FakeNow(clock));

    std::vector<std::string> names;
    std::vector<bool> both_fatal;
    wd.SetCallback([&wd, &names, &both_fatal](const keel::HealthRecord& r) {
        names.push_back(r.name);
        both_fatal.push_back(wd.state(0) == keel::HealthState::kFatal &&
                             wd.state(1) == keel::HealthState::kFatal);
    });

    clock.Advance(100);
    wd.Check();

    CHECK_EQ(names.size(), 2);
    CHECK(names[0] == "a");
    CHECK(names[1] == "b");
    CHECK_EQ(both_fatal.size(), 2);
    CHECK(both_fatal[0]);
    CHECK(both_fatal[1]);
    CHECK(wd.any_fatal());
}

// [7] 名字查找版 Beat；未知名字 / 越界 index 的明确语义。
void TestNameLookup() {
    std::printf("[7] 名字查找\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"alpha", "beta"}, 1000, 3, FakeNow(clock));

    CHECK(wd.Beat(std::string("beta")));
    CHECK_EQ(wd.record(0).beats, 0);
    CHECK_EQ(wd.record(1).beats, 1);
    CHECK_EQ(wd.record(1).last_beat_ns, 1'000'000);

    CHECK(wd.Beat(std::string("alpha")));
    CHECK_EQ(wd.record(0).beats, 1);
    CHECK_EQ(wd.record(1).beats, 1);

    // 未知名字：明确失败，不静默成功，也不影响任何计数器。
    CHECK(!wd.Beat(std::string("gamma")));
    CHECK(!wd.Beat(std::string()));
    CHECK_EQ(wd.record(0).beats, 1);
    CHECK_EQ(wd.record(1).beats, 1);

    // 越界 index：返回 false，不崩溃。
    CHECK(!wd.Beat(2));
    CHECK(!wd.Beat(static_cast<size_t>(-1)));
    CHECK_STATE(wd.state(2), keel::HealthState::kFatal);
    CHECK(wd.record(2).name.empty());
    CHECK_STATE(wd.record(2).state, keel::HealthState::kFatal);

    // 重名：匹配第一个（文档化的确定性行为）。
    keel::Watchdog dup({"dup", "dup"}, 1000, 3, FakeNow(clock));
    CHECK(dup.Beat(std::string("dup")));
    CHECK_EQ(dup.record(0).beats, 1);
    CHECK_EQ(dup.record(1).beats, 0);
}

// [8] 退化输入：timeout = 0、fatal_after = 0、空对象集。
void TestDegenerateInputs() {
    std::printf("[8] 退化输入\n");

    // timeout_ns = 0：每次 Check 都算超期，哪怕刚 Beat 过。
    FakeClock clock0(1'000'000);
    keel::Watchdog zero({"z"}, 0, 3, FakeNow(clock0));
    CHECK(zero.Beat(0));
    zero.Check();
    CHECK_STATE(zero.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(zero.record(0).missed_windows, 1);
    CHECK(zero.Beat(0));
    zero.Check();
    CHECK_STATE(zero.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(zero.record(0).missed_windows, 2);
    CHECK(zero.Beat(0));
    zero.Check();
    CHECK_STATE(zero.state(0), keel::HealthState::kFatal);
    CHECK_EQ(zero.record(0).missed_windows, 3);

    // fatal_after = 0 按 1 处理：第一次超期直接 kFatal（不经过 kDegraded）。
    FakeClock clock1(1'000'000);
    keel::Watchdog immediate({"z"}, 1000, 0, FakeNow(clock1));
    std::vector<keel::HealthState> seq;
    immediate.SetCallback([&seq](const keel::HealthRecord& r) { seq.push_back(r.state); });
    clock1.Advance(1000);
    immediate.Check();
    CHECK_STATE(immediate.state(0), keel::HealthState::kFatal);
    CHECK_EQ(immediate.record(0).missed_windows, 1);
    CHECK_EQ(seq.size(), 1);
    CHECK_STATE(seq[0], keel::HealthState::kFatal);

    // 空对象集：Check 不崩溃，all_ok() 为空洞真，任何查询都不越界。
    FakeClock clock2(1'000'000);
    keel::Watchdog empty({}, 1000, 3, FakeNow(clock2));
    clock2.Advance(10'000);
    empty.Check();
    CHECK(empty.all_ok());
    CHECK(!empty.any_fatal());
    CHECK_EQ(empty.snapshot().size(), 0);
    CHECK(!empty.Beat(0));
    CHECK(!empty.Beat(std::string("nobody")));
    CHECK_STATE(empty.state(0), keel::HealthState::kFatal);
    CHECK(empty.record(0).name.empty());
}

// [9] 时钟回退：stamp 不倒退、gap 不暴涨、也不误判恢复。
void TestClockRegression() {
    std::printf("[9] 时钟回退\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"r"}, 1000, 3, FakeNow(clock));

    CHECK(wd.Beat(0));  // last = 1'000'000
    clock.Advance(500);
    CHECK(wd.Beat(0));  // last = 1'000'500, max_gap = 500
    CHECK_EQ(wd.record(0).max_gap_ns, 500);

    // 回退 400 ns 再 Beat：时间戳保持单调，间隔按 0 处理。
    clock.Set(1'000'100);
    CHECK(wd.Beat(0));
    CHECK_EQ(wd.record(0).beats, 3);
    CHECK_EQ(wd.record(0).last_beat_ns, 1'000'500);
    CHECK_EQ(wd.record(0).max_gap_ns, 500);

    // Check 看到 now < last：跳过本窗口，不判超期。
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);
    CHECK_EQ(wd.record(0).missed_windows, 0);

    // 降级后回退：不因时钟回退误判"恢复"。
    clock.Set(1'003'000);
    wd.Check();  // gap = 2500 >= 1000
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 1);

    clock.Set(1'000'000);  // 回退到 last 之前
    wd.Check();            // 冻结：状态与计数都不变
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 1);

    clock.Set(1'003'000);
    wd.Check();  // 时钟恢复后继续累计
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 2);
    CHECK_EQ(wd.record(0).max_gap_ns, 500);
}

// [10] 首次 Beat 前的宽限期：从构造时刻起算一个 timeout。
void TestStartupGrace() {
    std::printf("[10] 启动宽限期\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"late"}, 1000, 3, FakeNow(clock));

    wd.Check();  // now == baseline
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);
    CHECK_EQ(wd.record(0).missed_windows, 0);
    CHECK_EQ(wd.record(0).beats, 0);
    CHECK_EQ(wd.record(0).last_beat_ns, 0);  // 从未心跳

    clock.Advance(999);
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);

    clock.Advance(1);
    wd.Check();  // 宽限期用尽
    CHECK_STATE(wd.state(0), keel::HealthState::kDegraded);
    CHECK_EQ(wd.record(0).missed_windows, 1);

    // 迟到的心跳仍然能恢复。
    CHECK(wd.Beat(0));
    wd.Check();
    CHECK_STATE(wd.state(0), keel::HealthState::kOk);
}

// 附加：快照字段与顺序。
void TestSnapshot() {
    std::printf("[11] 快照\n");
    FakeClock clock(1'000'000);
    keel::Watchdog wd({"a", "b"}, 1000, 3, FakeNow(clock));
    CHECK(wd.Beat(std::string("a")));
    clock.Advance(250);
    CHECK(wd.Beat(0));
    clock.Advance(250);
    CHECK(wd.Beat(0));

    const std::vector<keel::HealthRecord> snap = wd.snapshot();
    CHECK_EQ(snap.size(), 2);
    CHECK(snap[0].name == "a");
    CHECK(snap[1].name == "b");
    CHECK_EQ(snap[0].beats, 3);
    CHECK_EQ(snap[0].max_gap_ns, 250);
    CHECK_EQ(snap[0].last_beat_ns, 1'000'500);
    CHECK_EQ(snap[1].beats, 0);
    CHECK_EQ(snap[1].last_beat_ns, 0);
    CHECK_STATE(snap[1].state, keel::HealthState::kOk);
}

}  // namespace

int main() {
    TestNormalHeartbeat();
    TestStopHeartbeat();
    TestRecovery();
    TestGraphHealth();
    TestCallbackTransitions();
    TestCallbackSeesCompleteWindow();
    TestMultithreadedBeats();
    TestNameLookup();
    TestDegenerateInputs();
    TestClockRegression();
    TestStartupGrace();
    TestSnapshot();

    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("%d FAILURE(S)\n", g_failures);
    return 1;
}
