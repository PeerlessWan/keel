// Keel PAL 实时线程的测试。
//
// 覆盖（对应任务清单）：
//   1. ApplyToCurrentThread({core=3}) -> affinity_applied 且 IsCurrentThreadOnCore(3)
//      机器逻辑核不足 4 个时 [skip]
//   2. 非法核号（-5 / 9999）-> 不崩溃、affinity_applied=false、有 warning
//   3. 高优先级请求 -> 不论成败都不崩溃，状态如实报告（非特权进程设 SCHED_FIFO
//      必然 EPERM，按设计降级为 warning——这本身就是实测结论）
//   4. LockProcessMemory -> 返回 bool 并写 error，不崩溃；幂等；(nullptr) 不崩溃
//      附带 LockMemoryRange（只锁热缓冲区的细粒度原语）
//   5. Enable/DisableHighResolutionTimers 成对调用不崩溃；开启期间 sleep_for(1ms)
//      的实测耗时与未开启时对比。差异不明显时只打印实测值，不判失败
//   6. 4 个线程各自绑不同核，每个线程自己验证自己在自己的核上
//   7. 线程名可设置且可回读（POSIX 截断到 15 字节）
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码，0 = 全部通过。
// 「能力不可用」与「实现坏了」严格区分：前者打印 [skip] 不算失败，后者 CHECK 失败。
//
// 注意：本测试**会**改当前线程的亲和性与优先级，所以每个用例都用 RAII 守卫
// 保存/恢复原状态。否则一次成功的 SCHED_FIFO 90 就会把测试进程自己饿死。

// POSIX 侧的 pthread_getname_np / cpu_set_t 是 GNU 扩展，必须先于所有头文件定义。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "keel/pal/rt.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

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

// ------------------------------------------------------------------ 平台小工具

/// 当前线程此刻正在哪个逻辑核上执行（只证明「这一刻」，与亲和性是两件事）。
int CurrentProcessor() {
#if defined(__linux__)
    return static_cast<int>(::sched_getcpu());
#else
    return -1;  // 本平台没有「此刻在哪个核」的查询接口
#endif
}

/// 回读当前线程名。取不到返回空串（改名成功但回读不支持时，不算失败）。
std::string QueryCurrentThreadName() {
#if defined(__linux__)
    char buffer[64] = {};
    if (::pthread_getname_np(::pthread_self(), buffer, sizeof(buffer)) != 0) {
        return {};
    }
    return std::string(buffer);
#else
    return {};
#endif
}

/// 保存/恢复当前线程的亲和性：让每个用例从干净状态开始，互不污染。
class AffinityGuard {
public:
    AffinityGuard() {
#if defined(__linux__)
        CPU_ZERO(&saved_);
        saved_ok_ = ::pthread_getaffinity_np(::pthread_self(), sizeof(saved_), &saved_) == 0;
#endif
    }

    ~AffinityGuard() {
        if (!saved_ok_) {
            return;
        }
#if defined(__linux__)
        ::pthread_setaffinity_np(::pthread_self(), sizeof(saved_), &saved_);
#endif
    }

    AffinityGuard(const AffinityGuard&) = delete;
    AffinityGuard& operator=(const AffinityGuard&) = delete;

private:
#if defined(__linux__)
    cpu_set_t saved_{};
#endif
    bool saved_ok_ = false;
};

/// 保存/恢复当前线程的调度策略与优先级。高优先级用例必须成对使用：
/// 一旦真拿到了 SCHED_FIFO 90，不恢复就会把测试进程自己饿死。
class PriorityGuard {
public:
    PriorityGuard() {
        saved_ok_ = ::pthread_getschedparam(::pthread_self(), &saved_policy_, &saved_param_) == 0;
    }

    ~PriorityGuard() {
        if (saved_ok_) {
            ::pthread_setschedparam(::pthread_self(), saved_policy_, &saved_param_);
        }
    }

    PriorityGuard(const PriorityGuard&) = delete;
    PriorityGuard& operator=(const PriorityGuard&) = delete;

private:
    int saved_policy_ = SCHED_OTHER;
    sched_param saved_param_{};
    bool saved_ok_ = false;
};

void PrintStatus(const char* label, const keel::pal::RtStatus& status) {
    std::printf("       %-8s affinity=%d core_actual=%d priority=%d prio_actual=%d memory=%d\n",
                label, static_cast<int>(status.affinity_applied), status.core_actual,
                static_cast<int>(status.priority_applied), status.priority_actual,
                static_cast<int>(status.memory_locked));
    if (!status.warning.empty()) {
        std::printf("       %-8s warning: %s\n", "", status.warning.c_str());
    }
}

/// 连续测 samples 次 sleep_for(1 ms)，返回中位数（毫秒）。
/// 用中位数而不是均值：首次 sleep 可能撞上调度抖动，均值会被它带偏。
double MeasureSleep1Ms(int samples) {
    std::vector<double> values;
    values.reserve(static_cast<size_t>(samples));
    for (int i = 0; i < samples; ++i) {
        const auto begin = std::chrono::steady_clock::now();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const auto end = std::chrono::steady_clock::now();
        values.push_back(std::chrono::duration<double, std::milli>(end - begin).count());
    }
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

// ------------------------------------------------------------------ 用例

// [1] 绑核：core=3 应真的绑住，且能被自检看到。
void TestPinSingleCore() {
    std::printf("[1] ApplyToCurrentThread({core=3})\n");
    const unsigned cores = std::thread::hardware_concurrency();
    std::printf("       hardware_concurrency=%u\n", cores);
    if (cores < 4) {
        std::printf("       [skip] 逻辑核少于 4 个，无法测试 core=3\n");
        return;
    }

    AffinityGuard guard;
    keel::pal::RtConfig cfg;
    cfg.core = 3;
    const keel::pal::RtStatus status = keel::pal::ApplyToCurrentThread(cfg);
    PrintStatus("core=3", status);

    if (!status.affinity_applied) {
        // 绑核失败在容器/受限作业对象里是正常现象，不是实现坏了。
        std::printf("       [skip] 绑核未生效，不算失败\n");
        CHECK(!status.warning.empty());
        CHECK(!keel::pal::IsCurrentThreadOnCore(3));
        return;
    }

    CHECK(status.affinity_applied);
    CHECK_EQ(status.core_actual, 3);
    CHECK(keel::pal::IsCurrentThreadOnCore(3));
    // 独占语义：绑在 3 上就不该报告命中别的核，越界/负数一律 false。
    CHECK(!keel::pal::IsCurrentThreadOnCore(0));
    CHECK(!keel::pal::IsCurrentThreadOnCore(4));
    CHECK(!keel::pal::IsCurrentThreadOnCore(-1));
    CHECK(!keel::pal::IsCurrentThreadOnCore(9999));
    std::printf("       running_on_core=%d（亲和性允许范围内实际执行的位置）\n",
                CurrentProcessor());
}

// [2] 非法核号：不崩溃、不改亲和性、必须给出原因。
void TestInvalidCore() {
    std::printf("[2] 非法核号\n");
    AffinityGuard guard;
    const int invalid_cores[] = {-5, -1000, 9999, 1000000};
    for (const int core : invalid_cores) {
        keel::pal::RtConfig cfg;
        cfg.core = core;
        const keel::pal::RtStatus status = keel::pal::ApplyToCurrentThread(cfg);
        std::printf("       core=%d -> affinity=%d core_actual=%d warning=\"%s\"\n", core,
                    static_cast<int>(status.affinity_applied), status.core_actual,
                    status.warning.c_str());
        // 无论平台怎么实现，这三条都必须成立。
        CHECK(!status.affinity_applied);
        CHECK(!status.warning.empty());
        CHECK(status.core_actual != core);
    }
}

// [3] 高优先级：成功要如实，失败也要如实，绝不 abort。
void TestHighPriority() {
    std::printf("[3] 高优先级请求\n");
    {
        PriorityGuard guard;
        const int requests[] = {90, 1};
        for (const int priority : requests) {
            keel::pal::RtConfig cfg;
            cfg.priority = priority;
            const keel::pal::RtStatus status = keel::pal::ApplyToCurrentThread(cfg);
            std::printf("       request=%d -> applied=%d actual=%d\n", priority,
                        static_cast<int>(status.priority_applied), status.priority_actual);
            if (!status.warning.empty()) {
                std::printf("         warning: %s\n", status.warning.c_str());
            }
            // 核心不变量：要么真生效，要么说清为什么没生效。
            CHECK(status.priority_applied || !status.warning.empty());
            // priority_actual 是诊断字段，符号必须合理（我们从不主动降低优先级，
            // 所以不会是极端负值）。
            CHECK(status.priority_actual > -1000);
        }
    }
    // 守卫离开作用域后应恢复原优先级；再查一次证实「恢复」不是空话。
    // 只打印不断言：CI 可能本来就把测试进程放在高优先级上。
    std::printf("       after restore: priority_actual=%d（应回到调用前的值）\n",
                keel::pal::ApplyToCurrentThread(keel::pal::RtConfig{}).priority_actual);
}

// [4] 锁进程内存：返回 bool + error，不崩溃、幂等。
void TestLockProcessMemory() {
    std::printf("[4] LockProcessMemory\n");
    std::string error;
    const bool locked = keel::pal::LockProcessMemory(&error);
    std::printf("       locked=%d error=\"%s\"\n", static_cast<int>(locked), error.c_str());
    // 成功必须没有错误文本；失败必须给出原因。
    CHECK_EQ(locked, error.empty());

    // 幂等：第二次的结果必须与第一次一致，且失败时同样给出原因。
    std::string error_again;
    const bool locked_again = keel::pal::LockProcessMemory(&error_again);
    std::printf("       again =%d error=\"%s\"\n", static_cast<int>(locked_again),
                error_again.c_str());
    CHECK_EQ(locked_again, locked);
    CHECK_EQ(locked_again, error_again.empty());

    // error 出参可为 nullptr（调用方不关心原因时）。
    const bool locked_no_error = keel::pal::LockProcessMemory(nullptr);
    CHECK_EQ(locked_no_error, locked);

    // 复用同一个 string：成功路径必须把上一次的文本清掉，否则「*error 非空」
    // 就不再等价于「这次有降级」。先塞一段假的旧错误，再调用一次。
    std::string reused_error = "stale error from an earlier failed attempt";
    const bool locked_reused = keel::pal::LockProcessMemory(&reused_error);
    std::printf("       reused string -> locked=%d error=\"%s\"\n", static_cast<int>(locked_reused),
                reused_error.c_str());
    CHECK_EQ(locked_reused, locked);
    CHECK_EQ(reused_error.empty(), locked_reused);

    // 段级原语：只锁已知的热缓冲区，粒度比 mlockall 细。
    std::array<unsigned char, 4096> page{};
    std::string range_error;
    const bool range_locked = keel::pal::LockMemoryRange(page.data(), page.size(), &range_error);
    std::printf("       range(%zu bytes) locked=%d error=\"%s\"\n", page.size(),
                static_cast<int>(range_locked), range_error.c_str());
    CHECK_EQ(range_locked, range_error.empty());

    // 配额边界扫描：把「能锁多少」实测出来（受 RLIMIT_MEMLOCK 限制，
    // 非特权进程通常只有几百 KB 到几 MB）。只打印，不断言。
    std::printf("       range 配额扫描（每档独立分配，失败不影响后面）:\n");
    const size_t sizes[] = {4096, 64 * 1024, 1024 * 1024, 16 * 1024 * 1024};
    for (const size_t bytes : sizes) {
        std::vector<unsigned char> buffer(bytes, 1);  // 触碰所有页，确保已提交/驻留
        std::string sweep_error;
        const bool ok = keel::pal::LockMemoryRange(buffer.data(), buffer.size(), &sweep_error);
        std::printf("         %-9zu bytes -> %s", bytes, ok ? "locked" : "FAILED");
        if (!ok) {
            std::printf("（%s）", sweep_error.c_str());
        }
        std::printf("\n");
        CHECK_EQ(ok, sweep_error.empty());
    }

    // 非法入参不许崩，必须返回 false 并写原因。
    std::string invalid_error;
    CHECK(!keel::pal::LockMemoryRange(nullptr, 4096, &invalid_error));
    CHECK(!invalid_error.empty());
    std::string zero_error;
    CHECK(!keel::pal::LockMemoryRange(page.data(), 0, &zero_error));
    CHECK(!zero_error.empty());
    CHECK(!keel::pal::LockMemoryRange(nullptr, 0, nullptr));
}

// [5] 高精度定时器：成对调用不崩；开启期间的 1 ms sleep 应明显更接近 1 ms。
void TestHighResolutionTimers() {
    std::printf("[5] 高精度定时器\n");
    // 从确定状态开始：先把计数清到 0（多次 Disable 是安全的空操作）。
    keel::pal::DisableHighResolutionTimers();
    keel::pal::DisableHighResolutionTimers();
    const double baseline_ms = MeasureSleep1Ms(15);

    const bool enabled = keel::pal::EnableHighResolutionTimers();
    const double enabled_ms = MeasureSleep1Ms(15);

    // 引用计数：再 Enable 一次只是 +1，一次 Disable 不应真正撤销。
    CHECK_EQ(keel::pal::EnableHighResolutionTimers(), enabled);
    const double nested_ms = MeasureSleep1Ms(15);
    keel::pal::DisableHighResolutionTimers();
    const double after_nested_ms = MeasureSleep1Ms(15);
    keel::pal::DisableHighResolutionTimers();
    const double restored_ms = MeasureSleep1Ms(15);
    // 多撤一次也不许崩（计数不能变负）。
    keel::pal::DisableHighResolutionTimers();
    keel::pal::DisableHighResolutionTimers();

    std::printf("       mode        1ms-sleep 中位数\n");
    std::printf("       baseline    %.3f ms\n", baseline_ms);
    std::printf("       enabled     %.3f ms\n", enabled_ms);
    std::printf("       nested      %.3f ms（Enable 两次、Disable 一次后）\n", nested_ms);
    std::printf("       after 1x    %.3f ms\n", after_nested_ms);
    std::printf("       restored    %.3f ms（Disable 两次后）\n", restored_ms);

    // 硬性不变量：不管定时器什么模式，sleep_for(1ms) 都不该超过 200 ms。
    CHECK(baseline_ms < 200.0);
    CHECK(enabled_ms < 200.0);
    CHECK(restored_ms < 200.0);

    if (!enabled) {
        std::printf("       [skip] 本平台未能进入高精度模式，无法比较耗时\n");
        return;
    }
    // 软断言：只有差异非常明显才算通过，否则打印实测值后跳过（任务要求）。
    if (enabled_ms * 2.0 < baseline_ms) {
        std::printf("       -> 高精度模式显著缩短了 sleep（%.3f ms -> %.3f ms）\n", baseline_ms,
                    enabled_ms);
    } else {
        std::printf(
            "       [skip] 未观察到显著差异：baseline=%.3f ms enabled=%.3f ms。"
            "可能系统本来就在高精度模式，或 sleep 实现不走系统定时器粒度\n",
            baseline_ms, enabled_ms);
    }
}

// [6] 4 个线程各自绑不同核，每个线程自己验证自己在自己的核上。
void TestFourThreads() {
    std::printf("[6] 4 线程各自绑核\n");
    const unsigned cores = std::thread::hardware_concurrency();
    if (cores < 4) {
        std::printf("       [skip] 逻辑核少于 4 个（%u）\n", cores);
        return;
    }

    struct Slot {
        bool applied = false;
        int core_actual = -1;
        bool self_check = false;
        int running_on = -1;
        std::string warning;
    };

    // 每个线程只写自己的槽位（不同对象，无数据竞争），因此不需要锁。
    std::array<Slot, 4> slots;
    std::vector<std::thread> threads;
    threads.reserve(slots.size());
    for (size_t index = 0; index < slots.size(); ++index) {
        threads.emplace_back([&slots, index] {
            keel::pal::RtConfig cfg;
            cfg.core = static_cast<int>(index);
            cfg.name = "keel.rt" + std::to_string(index);
            const keel::pal::RtStatus status = keel::pal::ApplyToCurrentThread(cfg);
            slots[index].applied = status.affinity_applied;
            slots[index].core_actual = status.core_actual;
            // 自检在**本线程**里做：IsCurrentThreadOnCore 问的是自己的亲和性。
            slots[index].self_check = keel::pal::IsCurrentThreadOnCore(static_cast<int>(index));
            slots[index].running_on = CurrentProcessor();
            slots[index].warning = status.warning;
            // 短暂停留，让「绑定 + 实际执行位置」的观测不至于落在还没跑起来的时候。
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            slots[index].running_on = CurrentProcessor();
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }

    size_t applied_count = 0;
    for (size_t index = 0; index < slots.size(); ++index) {
        const Slot& slot = slots[index];
        std::printf(
            "       thread%zu core=%zu applied=%d core_actual=%d self_check=%d "
            "running_on=%d\n",
            index, index, static_cast<int>(slot.applied), slot.core_actual,
            static_cast<int>(slot.self_check), slot.running_on);
        if (!slot.warning.empty()) {
            std::printf("         warning: %s\n", slot.warning.c_str());
        }
        if (slot.applied) {
            ++applied_count;
            // 绑住了就必须自检为真，并且实际执行位置就是自己的核。
            CHECK(slot.self_check);
            CHECK_EQ(slot.core_actual, static_cast<int>(index));
            CHECK_EQ(slot.running_on, static_cast<int>(index));
        } else {
            CHECK(!slot.warning.empty());
            CHECK(!slot.self_check);
        }
    }
    std::printf("       applied %zu/4\n", applied_count);
    if (applied_count < slots.size()) {
        std::printf("       [skip] 有线程未能绑核，跳过「全部绑住」的严格断言\n");
    }
}

// [7] 线程名：能设、能回读；POSIX 截断到 15 字节。
void TestThreadName() {
    std::printf("[7] 线程名\n");
    std::string error;
    const bool named = keel::pal::SetCurrentThreadName("keel.pal.rt_test", &error);
    std::printf("       set=%d error=\"%s\"\n", static_cast<int>(named), error.c_str());
    if (!named) {
        std::printf("       [skip] 本平台不支持设置线程名\n");
        CHECK(!error.empty());
        return;
    }
    const std::string seen = QueryCurrentThreadName();
    std::printf("       readback=\"%s\"\n", seen.c_str());
    if (seen.empty()) {
        std::printf("       [skip] 回读不可用\n");
        return;
    }
    // 内核只保留 15 字节，所以这里只校验前缀。
    CHECK(seen.size() >= 12);
    CHECK(seen.compare(0, 12, "keel.pal.rt_") == 0);

    // 空名字是非法请求：返回 false 并说明原因，不许崩。
    std::string empty_error;
    CHECK(!keel::pal::SetCurrentThreadName("", &empty_error));
    CHECK(!empty_error.empty());
}

// 汇总：把每种能力在**本机当前权限下**的实测结果打成一张表。
// 这是「非特权用户能做成什么」的直接证据，不是承诺。
void PrintCapabilitySummary() {
    std::printf("\n=== 实测能力矩阵（本机、当前权限）===\n");
    AffinityGuard guard;

    keel::pal::RtConfig pin;
    pin.core = 3;
    const keel::pal::RtStatus pin_status = keel::pal::ApplyToCurrentThread(pin);

    keel::pal::RtConfig priority;
    priority.priority = 90;
    const keel::pal::RtStatus priority_status = keel::pal::ApplyToCurrentThread(priority);

    std::string lock_error;
    const bool locked = keel::pal::LockProcessMemory(&lock_error);
    const bool timers = keel::pal::EnableHighResolutionTimers();
    keel::pal::DisableHighResolutionTimers();

    std::printf("  bind core=3        : %s\n",
                pin_status.affinity_applied ? "YES" : "NO（非致命，见 warning）");
    std::printf("  raise priority=90  : %s (actual=%d)\n",
                priority_status.priority_applied ? "YES" : "NO（非致命，见 warning）",
                priority_status.priority_actual);
    std::printf("  lock process memory: %s\n", locked ? "YES" : "NO（非致命，见 error）");
    std::printf("  high-res timers    : %s\n", timers ? "YES" : "NO");
    std::printf("  logical cores      : %u\n", std::thread::hardware_concurrency());
}

}  // namespace

int main() {
    std::printf("=== Keel PAL rt tests ===\n");
    TestPinSingleCore();
    TestInvalidCore();
    TestHighPriority();
    TestLockProcessMemory();
    TestHighResolutionTimers();
    TestFourThreads();
    TestThreadName();
    PrintCapabilitySummary();

    if (g_failures == 0) {
        std::printf("\nALL PASS\n");
        return 0;
    }
    std::printf("\n%d FAILURE(S)\n", g_failures);
    return 1;
}
