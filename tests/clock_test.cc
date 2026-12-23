// Keel PAL 时钟的测试。
//
// 覆盖：
//   1. MonotonicNs 连续 100 万次不递减（允许相等）
//   2. sleep 1 ms 的单调增量落在 [1 ms, 100 ms)
//   3. MonotonicResolutionNs 非零且 <= 1 ms（平台报告更大时打印并跳过严格断言）
//   4. RealtimeNs 落在合理范围（> 2020-01-01），且跨 sleep 的增量与时长一致
//   5. 注入式墙钟倒退 5 ms -> jumped_backward、anomalies +1
//      补充：墙钟暴进、阈值边界（严格大于才异常）、Reset、last_offset_ns
//   6. 注入式单调时钟停滞 -> stalled；恢复前进后清除
//   7. 正常采样 1000 次 -> anomalies == 0（注入确定性一遍 + 真实时钟一遍）
//   8. 跨进程可比性：父进程起子进程，两边各自取 MonotonicNs，差值 < 50 ms
//      （sanitizer 构建跳过该墙钟窗口：ASan 退出泄漏检查会把它放大到秒级）
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
// 退出码 0 表示全部通过。

#include "keel/pal/clock.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>

#include <sys/wait.h>
#include <unistd.h>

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

constexpr uint64_t kMs = 1000000;         // 1 ms 的纳秒数
constexpr uint64_t kSecond = 1000000000;  // 1 s 的纳秒数

double ToMs(uint64_t ns) {
    return static_cast<double>(ns) / 1e6;
}

/// 可编排的假时钟：每读一次，两个轴各前进固定步长；可在指定次读取时给墙钟
/// 叠加一次跳变。让“跳变/漂移”的测试完全确定，不依赖 sleep 与真实 NTP。
class FakeTimeline {
public:
    FakeTimeline(uint64_t mono_ns, uint64_t wall_ns, uint64_t mono_step_ns, uint64_t wall_step_ns)
        : mono_(mono_ns), wall_(wall_ns), mono_step_(mono_step_ns), wall_step_(wall_step_ns) {}

    /// 第 index 次读取（0 基，0 是基线）时给墙钟叠加 delta；负数为倒退。
    /// 只生效一次。
    void SetWallJumpAt(size_t index, int64_t delta) {
        jump_index_ = index;
        jump_delta_ = delta;
        has_jump_ = true;
    }

    keel::pal::ClockMonitor::Reading Read() {
        if (reads_ > 0) {
            mono_ += mono_step_;
            wall_ += wall_step_;
            if (has_jump_ && reads_ == jump_index_) {
                wall_ = AddSigned(wall_, jump_delta_);
                has_jump_ = false;  // 只跳一次
            }
        }
        keel::pal::ClockMonitor::Reading reading;
        reading.monotonic_ns = mono_;
        reading.realtime_ns = wall_;
        ++reads_;
        return reading;
    }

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
    uint64_t mono_step_;
    uint64_t wall_step_;
    size_t reads_ = 0;
    size_t jump_index_ = 0;
    int64_t jump_delta_ = 0;
    bool has_jump_ = false;
};

keel::pal::ClockMonitor::TimeSource Bind(FakeTimeline& timeline) {
    return [&timeline]() { return timeline.Read(); };
}

// ------------------------------------------------------------------ 用例

// [1] 连续 100 万次调用，读数不得倒退。
void TestMonotonicNonDecreasing() {
    std::printf("[1] MonotonicNs 连续 100 万次不递减\n");
    constexpr uint64_t kSamples = 1000000;

    const uint64_t start = keel::pal::MonotonicNs();
    CHECK(start != 0);

    uint64_t previous = start;
    uint64_t regressions = 0;
    uint64_t advances = 0;
    for (uint64_t i = 0; i < kSamples; ++i) {
        const uint64_t now = keel::pal::MonotonicNs();
        if (now < previous) {
            ++regressions;
        } else if (now > previous) {
            ++advances;
        }
        previous = now;
    }

    const uint64_t elapsed = previous >= start ? previous - start : 0;
    std::printf("       samples=%llu regressions=%llu advances=%llu elapsed=%.2f ms\n",
                static_cast<unsigned long long>(kSamples),
                static_cast<unsigned long long>(regressions),
                static_cast<unsigned long long>(advances), ToMs(elapsed));
    CHECK_EQ(regressions, 0);
    // 100 万次调用若一次都没前进，说明读数退化成常量，同样是错的。
    CHECK(advances > 0);
}

// [2] 真实 sleep 1 ms：增量必须至少 1 ms；上限 100 ms 用于排除单位换算错误。
void TestMonotonicAcrossSleep() {
    std::printf("[2] sleep 1 ms 的单调增量\n");
    bool passed = false;
    for (int attempt = 0; attempt < 3 && !passed; ++attempt) {
        const uint64_t before = keel::pal::MonotonicNs();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const uint64_t after = keel::pal::MonotonicNs();
        if (after < before) {
            std::printf("       attempt %d: 单调时钟倒退（%llu -> %llu）\n", attempt + 1,
                        static_cast<unsigned long long>(before),
                        static_cast<unsigned long long>(after));
            continue;
        }
        const uint64_t delta = after - before;
        std::printf("       attempt %d: delta=%.3f ms\n", attempt + 1, ToMs(delta));
        // nanosleep 会被调度延迟放大；偶发延迟可能超过 100 ms，
        // 所以重试几次，避免测试偶发失败。
        if (delta >= kMs && delta < 100 * kMs) {
            passed = true;
        }
    }
    CHECK(passed);
}

// [3] 分辨率必须真实报告且非零；平台报得比 1 ms 更粗时跳过严格断言。
void TestResolution() {
    std::printf("[3] MonotonicResolutionNs\n");
    const uint64_t resolution = keel::pal::MonotonicResolutionNs();
    std::printf("       reported=%llu ns\n", static_cast<unsigned long long>(resolution));
    CHECK(resolution != 0);
    if (resolution == 0) {
        return;
    }
    // 超过 1 秒必然是实现错误，与平台无关。
    CHECK(resolution <= kSecond);
    if (resolution > kMs) {
        std::printf("       [skip] 平台分辨率 %llu ns > 1 ms，跳过严格断言\n",
                    static_cast<unsigned long long>(resolution));
        return;
    }
    CHECK(resolution <= kMs);

    // 观测实际最小非零步进，仅打印、不断言：
    // 分辨率是“理论可分辨”，Linux 报 1 ns，但单次读取成本约 20~30 ns，
    // 两个连续读数的差值不会小于这个成本。
    uint64_t previous = keel::pal::MonotonicNs();
    uint64_t min_step = UINT64_MAX;
    for (int i = 0; i < 200000; ++i) {
        const uint64_t now = keel::pal::MonotonicNs();
        const uint64_t step = now - previous;
        if (step != 0 && step < min_step) {
            min_step = step;
        }
        previous = now;
    }
    if (min_step != UINT64_MAX) {
        std::printf("       observed min step=%llu ns（含读取开销，不作为断言）\n",
                    static_cast<unsigned long long>(min_step));
    }
}

// [4] 墙钟：必须是 Unix epoch 纳秒，且在 sleep 期间按真实时长前进。
void TestRealtimeRange() {
    std::printf("[4] RealtimeNs 合理范围与增量\n");
    const uint64_t now = keel::pal::RealtimeNs();
    constexpr uint64_t k2020 = 1577836800ull * kSecond;  // 2020-01-01T00:00:00Z
    constexpr uint64_t k2200 = 7258118400ull * kSecond;  // 2200-01-01T00:00:00Z
    std::printf("       now=%llu ns\n", static_cast<unsigned long long>(now));
    CHECK(now > k2020);
    CHECK(now < k2200);

    const uint64_t before = keel::pal::RealtimeNs();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const uint64_t after = keel::pal::RealtimeNs();
    const uint64_t delta = after >= before ? after - before : 0;
    std::printf("       sleep 20 ms delta=%.3f ms\n", ToMs(delta));
    // 下限证明单位换算正确（若错乘/错除 10 会立刻暴露）；上限防 NTP 跳变误判。
    CHECK(delta >= 20 * kMs);
    CHECK(delta < 2 * kSecond);
}

// [5] 注入式跳变：倒退、暴进、阈值边界、Reset、偏移。
void TestWallClockJump() {
    std::printf("[5] 墙钟跳变检测\n");
    keel::pal::ClockMonitor::Config config;          // 默认阈值：跳变 1 ms
    const uint64_t wall0 = 1700000000ull * kSecond;  // 2023-11 附近
    const uint64_t mono0 = 10ull * kSecond;
    const int64_t base_offset = static_cast<int64_t>(wall0 - mono0);

    // ---- 倒退 5 ms
    FakeTimeline backward(mono0, wall0, kMs, kMs);
    backward.SetWallJumpAt(1, -static_cast<int64_t>(5 * kMs));
    keel::pal::ClockMonitor backward_mon(config, Bind(backward));

    CHECK(!backward_mon.Sample());  // 基线：只建立基准，不判定
    CHECK_EQ(backward_mon.status().samples, 1);
    CHECK(backward_mon.Sample());
    {
        const auto& status = backward_mon.status();
        CHECK(status.jumped_backward);
        CHECK(!status.jumped_forward);
        CHECK(!status.stalled);
        CHECK_EQ(status.anomalies, 1);
        CHECK_EQ(status.max_seen_jump_ns, 5 * kMs);
        // 墙钟比单调轴少走 5 ms：第 2 次采样时 wall0 - 4 ms，mono0 + 1 ms。
        CHECK_EQ(status.last_offset_ns, base_offset - static_cast<int64_t>(5 * kMs));
    }

    // Reset 后重新开始：统计清零、下一次 Sample 只建立基线。
    backward_mon.Reset();
    CHECK_EQ(backward_mon.status().samples, 0);
    CHECK_EQ(backward_mon.status().anomalies, 0);
    CHECK(!backward_mon.status().jumped_backward);
    CHECK(!backward_mon.Sample());
    CHECK_EQ(backward_mon.status().samples, 1);

    // ---- 暴进 5 ms
    FakeTimeline forward(mono0, wall0, kMs, kMs);
    forward.SetWallJumpAt(1, static_cast<int64_t>(5 * kMs));
    keel::pal::ClockMonitor forward_mon(config, Bind(forward));
    CHECK(!forward_mon.Sample());
    CHECK(forward_mon.Sample());
    {
        const auto& status = forward_mon.status();
        CHECK(status.jumped_forward);
        CHECK(!status.jumped_backward);
        CHECK_EQ(status.anomalies, 1);
        CHECK_EQ(status.max_seen_jump_ns, 5 * kMs);
    }

    // ---- 阈值边界：恰好 1 ms 不算“超过”，1 ms + 1 ns 才算。
    FakeTimeline at_threshold(mono0, wall0, kMs, kMs);
    at_threshold.SetWallJumpAt(1, static_cast<int64_t>(kMs));
    keel::pal::ClockMonitor at_threshold_mon(config, Bind(at_threshold));
    CHECK(!at_threshold_mon.Sample());
    CHECK(!at_threshold_mon.Sample());
    CHECK(!at_threshold_mon.status().jumped_forward);
    CHECK_EQ(at_threshold_mon.status().anomalies, 0);
    CHECK_EQ(at_threshold_mon.status().max_seen_jump_ns, kMs);

    FakeTimeline above_threshold(mono0, wall0, kMs, kMs);
    above_threshold.SetWallJumpAt(1, static_cast<int64_t>(kMs + 1));
    keel::pal::ClockMonitor above_threshold_mon(config, Bind(above_threshold));
    CHECK(!above_threshold_mon.Sample());
    CHECK(above_threshold_mon.Sample());
    CHECK(above_threshold_mon.status().jumped_forward);
    CHECK_EQ(above_threshold_mon.status().anomalies, 1);
    CHECK_EQ(above_threshold_mon.status().max_seen_jump_ns, kMs + 1);
}

// [6] 注入式停滞：单调轴原地不动，墙钟继续走；超过 50 ms 判 stalled。
void TestMonotonicStall() {
    std::printf("[6] 单调时钟停滞检测\n");
    keel::pal::ClockMonitor::Config config;
    config.max_jump_ns = kSecond;  // 隔离变量：墙钟每步 10 ms 不应算跳变
    config.stall_threshold_ns = 50 * kMs;

    const uint64_t mono0 = 10ull * kSecond;
    const uint64_t wall0 = 1700000000ull * kSecond;
    uint64_t monotonic = mono0;
    uint64_t realtime = wall0;
    bool frozen = true;
    size_t reads = 0;
    auto source = [&]() {
        keel::pal::ClockMonitor::Reading reading;
        if (reads > 0) {
            realtime += 10 * kMs;  // 墙钟一直正常走
            if (!frozen) {
                monotonic += kMs;  // 解冻后单调轴恢复前进
            }
        }
        reading.monotonic_ns = monotonic;
        reading.realtime_ns = realtime;
        ++reads;
        return reading;
    };

    keel::pal::ClockMonitor monitor(config, source);
    CHECK(!monitor.Sample());  // 基线

    // 5 次冻结采样累计 50 ms：恰好等于阈值，不算“超过”。
    for (int i = 0; i < 5; ++i) {
        CHECK(!monitor.Sample());
    }
    CHECK(!monitor.status().stalled);
    CHECK_EQ(monitor.status().anomalies, 0);

    // 第 6 次冻结采样累计 60 ms > 50 ms：判定停滞。
    CHECK(monitor.Sample());
    {
        const auto& status = monitor.status();
        CHECK(status.stalled);
        CHECK(!status.jumped_backward);
        CHECK(!status.jumped_forward);
        CHECK_EQ(status.anomalies, 1);
    }

    // 恢复前进：stalled 立即清除，也不再算异常。
    frozen = false;
    CHECK(!monitor.Sample());
    CHECK(!monitor.status().stalled);
    CHECK_EQ(monitor.status().anomalies, 1);
}

// [7] 健康时钟不得产生假阳性：注入推进 1000 次 + 真实时钟连采 1000 次。
void TestNoFalsePositive() {
    std::printf("[7] 正常采样 1000 次\n");
    const uint64_t wall0 = 1700000000ull * kSecond;
    const uint64_t mono0 = 10ull * kSecond;

    FakeTimeline timeline(mono0, wall0, kMs, kMs);
    keel::pal::ClockMonitor monitor(keel::pal::ClockMonitor::Config{}, Bind(timeline));
    for (int i = 0; i < 1000; ++i) {
        CHECK(!monitor.Sample());
    }
    {
        const auto& status = monitor.status();
        std::printf("       injected: samples=%llu anomalies=%llu max_jump=%llu ns\n",
                    static_cast<unsigned long long>(status.samples),
                    static_cast<unsigned long long>(status.anomalies),
                    static_cast<unsigned long long>(status.max_seen_jump_ns));
        CHECK_EQ(status.samples, 1000);
        CHECK_EQ(status.anomalies, 0);
        CHECK_EQ(status.max_seen_jump_ns, 0);
        CHECK(!status.jumped_backward);
        CHECK(!status.jumped_forward);
        CHECK(!status.stalled);
        CHECK_EQ(status.last_offset_ns, static_cast<int64_t>(wall0 - mono0));
    }

    // 真实时钟：两个轴都无调整时，jump 只应剩读数抖动，远小于 1 ms。
    keel::pal::ClockMonitor real_monitor;
    for (int i = 0; i < 1000; ++i) {
        real_monitor.Sample();
    }
    {
        const auto& status = real_monitor.status();
        std::printf("       real    : samples=%llu anomalies=%llu max_jump=%llu ns offset=%lld\n",
                    static_cast<unsigned long long>(status.samples),
                    static_cast<unsigned long long>(status.anomalies),
                    static_cast<unsigned long long>(status.max_seen_jump_ns),
                    static_cast<long long>(status.last_offset_ns));
        CHECK_EQ(status.samples, 1000);
        CHECK_EQ(status.anomalies, 0);
    }
}

// ------------------------------------------------------------------ 跨进程

/// fork + exec 启动子进程并取回退出码。
class ChildClockProcess {
public:
    bool Start(const std::string& exe, const std::string& out_path) {
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            ::execlp(exe.c_str(), exe.c_str(), "child", out_path.c_str(),
                     static_cast<char*>(nullptr));
            ::_exit(127);
        }
        return true;
    }

    int Wait() {
        if (pid_ < 0) {
            return -1;
        }
        int status = 0;
        ::waitpid(pid_, &status, 0);
        pid_ = -1;
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }

private:
    pid_t pid_ = -1;
};

long ProcessId() {
    return static_cast<long>(::getpid());
}

std::string TempPath(const std::string& exe) {
    return exe + ".clock_child." + std::to_string(ProcessId()) + ".tmp";
}

/// 子进程：取一次 MonotonicNs 写入文件后退出。时间戳在打开文件之前采，
/// 尽量贴近子进程启动时刻。
int RunChild(const char* path) {
    const uint64_t ns = keel::pal::MonotonicNs();
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::printf("[child] open %s failed\n", path);
        return 2;
    }
    out << ns << '\n';
    out.close();
    if (!out) {
        std::printf("[child] write %s failed\n", path);
        return 3;
    }
    std::printf("[child] MonotonicNs = %llu\n", static_cast<unsigned long long>(ns));
    return 0;
}

// [8] 跨进程可比性：CLOCK_MONOTONIC 是系统级时基，两个进程的读数之差
// 应接近“子进程写完到父进程被唤醒”的几毫秒，而不是各自的进程运行时长。
void TestCrossProcess(const std::string& exe) {
    std::printf("[8] 跨进程可比性\n");
    const std::string path = TempPath(exe);
    std::remove(path.c_str());

    // 子进程直接写继承来的 stdout；先冲掉父进程的缓冲，输出顺序才自然。
    std::fflush(stdout);

    ChildClockProcess child;
    const uint64_t parent_before = keel::pal::MonotonicNs();
    if (!child.Start(exe, path)) {
        std::printf("  FAIL 子进程启动失败: %s\n", exe.c_str());
        ++g_failures;
        return;
    }
    const int code = child.Wait();
    const uint64_t parent_after = keel::pal::MonotonicNs();

    uint64_t child_ns = 0;
    {
        std::ifstream in(path, std::ios::binary);
        if (!(in >> child_ns)) {
            std::printf("  FAIL 子进程时间戳缺失: %s (exit=%d)\n", path.c_str(), code);
            ++g_failures;
            std::remove(path.c_str());
            return;
        }
    }
    std::remove(path.c_str());

    const int64_t diff = static_cast<int64_t>(parent_after) - static_cast<int64_t>(child_ns);
    std::printf("       parent_before=%llu\n", static_cast<unsigned long long>(parent_before));
    std::printf("       child        =%llu\n", static_cast<unsigned long long>(child_ns));
    std::printf("       parent_after =%llu\n", static_cast<unsigned long long>(parent_after));
    std::printf("       after - child=%.3f ms\n", ToMs(static_cast<uint64_t>(diff < 0 ? 0 : diff)));

    CHECK_EQ(code, 0);
    // 子进程在启动之后才采样，其读数必须已经覆盖父进程启动前的时刻。
    // 若 MonotonicNs 是“各进程自己的起点”，子进程读数会远小于 parent_before。
    CHECK(child_ns >= parent_before);
    CHECK(parent_before > kSecond);  // 系统已运行超过 1 秒（证明不是进程私有起点）
    CHECK(diff >= 0);
    // 50 ms 窗口测的是“子进程写完到父进程被唤醒”的观察延迟，不是时钟域。
    // ASan 进程退出要做泄漏检查，RK3588 上空闲复测 after-child 约 4 s；
    // 跨进程可比性仍由 child_ns >= parent_before 保证。
#if !defined(KEEL_SANITIZER_BUILD) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_UNDEFINED__)
    CHECK(diff < static_cast<int64_t>(50 * kMs));
#else
    std::printf("       sanitizer: skip 50 ms teardown window\n");
#endif
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "child") == 0) {
        return RunChild(argv[2]);
    }

    const std::string exe =
        (argc > 0 && argv[0] != nullptr) ? std::string(argv[0]) : std::string("clock_test");

    std::printf("=== Keel PAL clock tests ===\n");
    TestMonotonicNonDecreasing();
    TestMonotonicAcrossSleep();
    TestResolution();
    TestRealtimeRange();
    TestWallClockJump();
    TestMonotonicStall();
    TestNoFalsePositive();
    TestCrossProcess(exe);

    if (g_failures == 0) {
        std::printf("\nALL PASS\n");
        return 0;
    }
    std::printf("\n%d FAILURE(S)\n", g_failures);
    return 1;
}
