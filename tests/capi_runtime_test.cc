// Keel C ABI 运行时扩展（调度器 / 看门狗 / 指标）的测试。
//
// 这个文件可以用 C++17 编译，但只通过 include/keel/capi_runtime.h 暴露的 C
// 接口使用实现，不直接触碰任何 C++ 类型（唯一例外是"回调里故意抛异常"这个
// 用例——它测的正是 C 边界能不能把 C++ 异常截住）。
//
// 覆盖：
//   1. 调度器：2 个 100 Hz 回调跑 200 ms，steps 都接近 20；stop 后回调不再被调用
//   2. 回调返回 0 → 整个调度器停止；此时 start 返回 BUSY，stop 之后可以重新 start
//   3. 回调抛异常 → 边界捕获，last_error 报 KEEL_ERROR_INTERNAL，调度器停止
//   4. 参数校验：越界 / 重复配置 / 未配置就 start / 未绑组件就 start / NULL
//   5. struct_size 版本化：小于已知尺寸报错且不写字段，大于只填已知部分
//   6. 三个句柄的 NULL / 重复 destroy / 已销毁后再用都必须安全
//   7. 看门狗：beat 正常 → 0；停止 beat → 1，连续超期 → 2；恢复 beat → 0
//   8. 指标：10 次 counter + 100 次 histogram，导出的 JSON 结构正确（并用
//      Python json.loads 复核，见 tests 文档/CI 脚本里的 [json] 行）
//   9. export_json 缓冲区太小 → INVALID_ARGUMENT 且 out_len 给出所需大小
//  10. keel_supervisor_options 的 struct_size 兼容：destruct_wait_ns 是追加字段，
//      新尺寸读它、老尺寸（v1）用默认 100 ms 且**一个字节都不越界读**（用页保护
//      取证）、更大的尺寸只读已知部分、比 v1 还小一律报错
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
// 退出码 0 表示全部通过。

#include "keel/capi_runtime.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <sys/mman.h>
#include <unistd.h>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                             \
    do {                                                                                           \
        ++g_checks;                                                                                \
        const long long va = static_cast<long long>(a);                                            \
        const long long vb = static_cast<long long>(b);                                            \
        if (va != vb) {                                                                            \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, va, \
                        vb);                                                                       \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr uint64_t kNsPerMs = 1000000ull;

void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

/// 统计结构必须先由调用方填 struct_size；其余字段清零便于断言默认值。
void InitStats(keel_scheduler_stats* stats) {
    std::memset(stats, 0, sizeof(*stats));
    stats->struct_size = sizeof(keel_scheduler_stats);
}

/// 降级链统计同样必须先由调用方填 struct_size。
void InitSupervisorStats(keel_supervisor_stats* stats) {
    std::memset(stats, 0, sizeof(*stats));
    stats->struct_size = sizeof(keel_supervisor_stats);
}

/// 动作回调的上下文。done 在回调即将返回前 +1：测试看到它变化时，回调不会再
/// 碰这个对象（抛异常的用例也先 +1 再抛，避免测试永远等不到"已结束"）。
struct ActionCtx {
    std::atomic<int> calls{0};
    std::atomic<int> done{0};
    std::atomic<int> last_level{-1};
    std::atomic<int> result{1};
    std::atomic<bool> should_throw{false};
};

int RecordingAction(void* user, int level) {
    ActionCtx* ctx = static_cast<ActionCtx*>(user);
    ctx->last_level.store(level, std::memory_order_relaxed);
    ctx->calls.fetch_add(1, std::memory_order_relaxed);
    ctx->done.fetch_add(1, std::memory_order_release);
    if (ctx->should_throw.load(std::memory_order_relaxed)) {
        throw std::runtime_error("keel capi supervisor action boom");
    }
    return ctx->result.load(std::memory_order_relaxed);
}

/// 等动作线程真正结束（callback 返回前才置 done）。
bool WaitForActions(const ActionCtx& ctx, int expected, int max_ms = 2000) {
    for (int i = 0; i < max_ms; ++i) {
        if (ctx.done.load(std::memory_order_acquire) >= expected) {
            return true;
        }
        SleepMs(1);
    }
    return ctx.done.load(std::memory_order_acquire) >= expected;
}

/// 反复 tick 直到条件成立。只在测试里用；返回是否成立。
template <typename Pred>
bool TickUntil(keel_supervisor* supervisor, Pred pred, int max_ms = 2000) {
    for (int i = 0; i < max_ms; ++i) {
        if (pred()) {
            return true;
        }
        (void)keel_supervisor_tick(supervisor);
        if (pred()) {
            return true;
        }
        SleepMs(1);
    }
    return pred();
}

/// 测试用步进回调的上下文。
struct StepCtx {
    std::atomic<uint64_t> calls{0};
    std::atomic<uint64_t> stop_at{0};       // 0 = 永不返回 0
    std::atomic<bool> should_throw{false};  // 测"异常不跨 C 边界"
};

/// 步进回调本身。刻意用 C++ 实现并允许抛异常：C 边界必须自己兜住。
int CountingStep(void* user) {
    StepCtx* ctx = static_cast<StepCtx*>(user);
    const uint64_t call = ctx->calls.fetch_add(1, std::memory_order_relaxed) + 1;
    if (ctx->should_throw.load(std::memory_order_relaxed)) {
        throw std::runtime_error("keel capi step callback boom");
    }
    const uint64_t stop_at = ctx->stop_at.load(std::memory_order_relaxed);
    if (stop_at != 0 && call >= stop_at) {
        return 0;  // 请求停止
    }
    return 1;  // 继续
}

/// 粗粒度 JSON 结构检查：括号配平、字符串闭合、没有裸控制字符。
/// 真正"能不能被解析"由外部 Python json.loads 复核（测试会打印 [json] 行）。
bool LooksLikeJsonObject(const std::string& text) {
    if (text.size() < 2 || text.front() != '{' || text.back() != '}') {
        return false;
    }
    int depth = 0;
    bool in_string = false;
    bool escaped = false;
    for (char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        if (c < 0x20) {
            return false;
        }
        if (in_string) {
            if (escaped) {
                escaped = false;
            } else if (ch == '\\') {
                escaped = true;
            } else if (ch == '"') {
                in_string = false;
            }
            continue;
        }
        if (ch == '"') {
            in_string = true;
        } else if (ch == '{' || ch == '[') {
            ++depth;
        } else if (ch == '}' || ch == ']') {
            --depth;
            if (depth < 0) {
                return false;
            }
        }
    }
    return depth == 0 && !in_string && !escaped;
}

// ---------------------------------------------------------------------------
// 1) 调度器：2 个 100 Hz 回调跑 200 ms
// ---------------------------------------------------------------------------
void TestSchedulerBasic() {
    std::printf("[sched] 2 x 100 Hz for 200 ms\n");

    keel_scheduler* scheduler = nullptr;
    CHECK(keel_scheduler_create(2, &scheduler) == KEEL_OK);
    CHECK(scheduler != nullptr);
    if (scheduler == nullptr) {
        return;
    }

    StepCtx control;
    StepCtx sensor;
    CHECK(keel_scheduler_configure(scheduler, 0, "control", 100.0, -1, 0, 0) == KEEL_OK);
    CHECK(keel_scheduler_configure(scheduler, 1, "sensor", 100.0, -1, 0, 0) == KEEL_OK);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &control) == KEEL_OK);
    CHECK(keel_scheduler_set_component(scheduler, 1, CountingStep, &sensor) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 0);

    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 1);
    const auto begin = std::chrono::steady_clock::now();
    SleepMs(200);
    const double wall_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();

    keel_scheduler_stats stats0;
    keel_scheduler_stats stats1;
    InitStats(&stats0);
    InitStats(&stats1);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &stats0) == KEEL_OK);
    CHECK(keel_scheduler_get_stats(scheduler, 1, &stats1) == KEEL_OK);
    std::printf("  control = %llu steps, sensor = %llu steps (%.1f ms @ 100 Hz ~= %.1f)\n",
                static_cast<unsigned long long>(stats0.steps),
                static_cast<unsigned long long>(stats1.steps), wall_ms, wall_ms / 10.0);
    // 期望步数按**实测墙钟**算（SleepMs 可能超时）：200 ms × 100 Hz ≈ 20 步。
    // 上下界留 40% / 50% 余量，覆盖定时器粒度与 CI 抖动。
    const double expected = wall_ms / 10.0;
    CHECK(stats0.steps + 2 >= expected * 0.6);
    CHECK(stats0.steps <= expected * 1.5 + 2);
    CHECK(stats1.steps + 2 >= expected * 0.6);
    CHECK(stats1.steps <= expected * 1.5 + 2);
    CHECK(stats0.max_step_ns > 0);
    CHECK(stats0.total_step_ns >= stats0.max_step_ns);
    CHECK_EQ(stats0.core_actual, -1);  // core = -1 表示不绑核
    CHECK_EQ(keel_scheduler_last_error(scheduler), KEEL_OK);

    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 0);

    // stop 之后：回调不再被调用，统计也不再增长。
    const uint64_t calls_at_stop = control.calls.load();
    keel_scheduler_stats stopped;
    InitStats(&stopped);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &stopped) == KEEL_OK);
    SleepMs(50);
    CHECK_EQ(control.calls.load(), calls_at_stop);
    keel_scheduler_stats later;
    InitStats(&later);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &later) == KEEL_OK);
    CHECK_EQ(later.steps, stopped.steps);
    // 每个 Step 恰好一次回调，且 stop 已经 join 过：两边的总数必须一致。
    CHECK_EQ(later.steps, control.calls.load());

    keel_scheduler_destroy(scheduler);
    keel_scheduler_destroy(scheduler);  // 重复 destroy 必须是空操作
}

// ---------------------------------------------------------------------------
// 2) 回调返回 0：整个调度器停止；start 的后续行为是 BUSY，stop 后可重新 start
// ---------------------------------------------------------------------------
void TestSchedulerCallbackStop() {
    std::printf("[sched] callback returns 0 -> stop, start reports BUSY\n");

    keel_scheduler* scheduler = nullptr;
    CHECK(keel_scheduler_create(1, &scheduler) == KEEL_OK);
    if (scheduler == nullptr) {
        return;
    }

    StepCtx ctx;
    ctx.stop_at.store(5);
    CHECK(keel_scheduler_configure(scheduler, 0, "stopper", 100.0, -1, 0, 0) == KEEL_OK);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &ctx) == KEEL_OK);
    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 1);

    bool stopped = false;
    for (int i = 0; i < 200 && !stopped; ++i) {
        SleepMs(5);
        stopped = keel_scheduler_running(scheduler) == 0;
    }
    CHECK(stopped);
    CHECK(ctx.calls.load() >= 5);
    std::printf("  callback requested stop after %llu steps\n",
                static_cast<unsigned long long>(ctx.calls.load()));
    CHECK_EQ(keel_scheduler_last_error(scheduler), KEEL_OK);  // 不是异常停止

    // 等线程把最后一步的步数结算完（running 变 0 之后还有一次 fetch_add）
    SleepMs(20);
    keel_scheduler_stats before;
    InitStats(&before);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &before) == KEEL_OK);
    SleepMs(40);
    keel_scheduler_stats after;
    InitStats(&after);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &after) == KEEL_OK);
    CHECK_EQ(after.steps, before.steps);  // 线程已退出，步数冻结

    // 线程还没 join：重新 start 必须明确报 BUSY，而不是静默换一组线程。
    CHECK(keel_scheduler_start(scheduler) == KEEL_ERROR_BUSY);
    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 0);

    // stop 之后重新 start：统计从 0 开始（底层 Scheduler 重建），回调继续被调用。
    ctx.stop_at.store(0);
    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 1);
    SleepMs(60);
    keel_scheduler_stats restarted;
    InitStats(&restarted);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &restarted) == KEEL_OK);
    CHECK(restarted.steps >= 3);  // 60 ms @ 100 Hz ≈ 6；只给下界，忙机器只会更多
    CHECK_EQ(keel_scheduler_last_error(scheduler), KEEL_OK);  // 新一轮，错误码已清零

    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);
    keel_scheduler_destroy(scheduler);
}

// ---------------------------------------------------------------------------
// 3) 回调抛异常：边界捕获、记录错误、请求停止，绝不 terminate
// ---------------------------------------------------------------------------
void TestSchedulerCallbackThrows() {
    std::printf("[sched] callback throws -> caught at the C boundary\n");

    keel_scheduler* scheduler = nullptr;
    CHECK(keel_scheduler_create(1, &scheduler) == KEEL_OK);
    if (scheduler == nullptr) {
        return;
    }

    StepCtx ctx;
    ctx.should_throw.store(true);
    CHECK(keel_scheduler_configure(scheduler, 0, "thrower", 100.0, -1, 0, 0) == KEEL_OK);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &ctx) == KEEL_OK);
    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);

    bool failed = false;
    for (int i = 0; i < 200 && !failed; ++i) {
        SleepMs(5);
        failed = keel_scheduler_last_error(scheduler) != KEEL_OK;
    }
    CHECK(failed);
    CHECK_EQ(keel_scheduler_last_error(scheduler), KEEL_ERROR_INTERNAL);
    CHECK_EQ(keel_scheduler_running(scheduler), 0);
    CHECK(ctx.calls.load() >= 1);

    // 先 stop（join 会把最后一步的 if (step_ns > ...) 记账做完）再读统计，
    // 否则可能撞上"已请求停止、步数还没结算"的中间态。
    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);
    keel_scheduler_stats stats;
    InitStats(&stats);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &stats) == KEEL_OK);
    CHECK(stats.steps >= 1);
    // stop 之后错误码仍可读：这正是"回调异常不能静默"的取证。
    CHECK_EQ(keel_scheduler_last_error(scheduler), KEEL_ERROR_INTERNAL);
    keel_scheduler_destroy(scheduler);
}

// ---------------------------------------------------------------------------
// 4) 调度器参数校验
// ---------------------------------------------------------------------------
void TestSchedulerErrors() {
    std::printf("[sched] argument validation\n");

    keel_scheduler* scheduler = nullptr;
    CHECK(keel_scheduler_create(0, &scheduler) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(scheduler == nullptr);
    CHECK(keel_scheduler_create(2, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_create(4097, &scheduler) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(scheduler == nullptr);

    CHECK(keel_scheduler_create(2, &scheduler) == KEEL_OK);
    if (scheduler == nullptr) {
        return;
    }
    StepCtx ctx;
    StepCtx other;

    // 未配置就 start
    CHECK(keel_scheduler_start(scheduler) == KEEL_ERROR_INVALID_ARGUMENT);

    // 下标越界 / 名字 / 速率 / core / priority
    CHECK(keel_scheduler_configure(scheduler, 2, "x", 100.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, nullptr, 100.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "", 100.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "x", 0.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "x", -100.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "x", std::nan(""), -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "x", std::numeric_limits<double>::infinity(), -1,
                                   0, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "x", 100.0, -2, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(scheduler, 0, "x", 100.0, -1, -1, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);

    // 正常配置之后重复配置同一个下标 → BUSY
    CHECK(keel_scheduler_configure(scheduler, 0, "a", 100.0, -1, 0, 0) == KEEL_OK);
    CHECK(keel_scheduler_configure(scheduler, 0, "a", 200.0, -1, 0, 0) == KEEL_ERROR_BUSY);
    CHECK(keel_scheduler_configure(scheduler, 1, "b", 100.0, -1, 0, 0) == KEEL_OK);

    // 都配置了但组件没绑全 → 不能 start
    CHECK(keel_scheduler_start(scheduler) == KEEL_ERROR_INVALID_ARGUMENT);

    // set_component 参数校验
    CHECK(keel_scheduler_set_component(scheduler, 2, CountingStep, &ctx) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_set_component(scheduler, 0, nullptr, &ctx) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &ctx) == KEEL_OK);
    CHECK(keel_scheduler_set_component(scheduler, 1, CountingStep, &other) == KEEL_OK);

    // 从未 start：统计全零，core_actual = -1
    keel_scheduler_stats idle;
    InitStats(&idle);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &idle) == KEEL_OK);
    CHECK_EQ(idle.steps, 0);
    CHECK_EQ(idle.max_step_ns, 0);
    CHECK_EQ(idle.total_step_ns, 0);
    CHECK_EQ(idle.core_actual, -1);

    // get_stats 的 out / 下标校验
    CHECK(keel_scheduler_get_stats(scheduler, 0, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_get_stats(scheduler, 2, &idle) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_get_stats(nullptr, 0, &idle) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &idle) == KEEL_OK);

    // 运行中：start 报 BUSY，改配置/换组件也报 BUSY
    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);
    CHECK_EQ(keel_scheduler_running(scheduler), 1);
    CHECK(keel_scheduler_start(scheduler) == KEEL_ERROR_BUSY);
    CHECK(keel_scheduler_configure(scheduler, 0, "a", 300.0, -1, 0, 0) == KEEL_ERROR_BUSY);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &ctx) == KEEL_ERROR_BUSY);
    SleepMs(30);

    // stop 幂等，并且统计保留
    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);
    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);
    keel_scheduler_stats run_stats;
    InitStats(&run_stats);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &run_stats) == KEEL_OK);
    CHECK(run_stats.steps >= 1);

    // 再次 start 会把统计清零（底层 Scheduler 重建）。这里让回调在本次 start
    // 之后恰好再跑 2 步就请求停止：join 之后 steps 必须正好是 2，而不是上一轮
    // 累计值——顺手也验证了"回调返回 0 后步数照常结算"。
    const uint64_t calls_before_restart = ctx.calls.load();
    ctx.stop_at.store(calls_before_restart + 2);
    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);
    bool callback_stopped = false;
    for (int i = 0; i < 200 && !callback_stopped; ++i) {
        SleepMs(5);
        callback_stopped = keel_scheduler_running(scheduler) == 0;
    }
    CHECK(callback_stopped);
    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);  // 先 join 再读，避免读到中间态
    keel_scheduler_stats fresh;
    InitStats(&fresh);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &fresh) == KEEL_OK);
    CHECK_EQ(fresh.steps, 2);

    // destroy 之后：句柄失效但所有入口都必须安全返回错误码
    keel_scheduler_destroy(scheduler);
    keel_scheduler_destroy(scheduler);
    CHECK(keel_scheduler_start(scheduler) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_scheduler_stop(scheduler) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_scheduler_running(scheduler), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &idle) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_scheduler_configure(scheduler, 0, "a", 100.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &ctx) ==
          KEEL_ERROR_INVALID_HANDLE);

    // NULL 句柄
    CHECK(keel_scheduler_start(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_stop(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_scheduler_running(nullptr), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_scheduler_last_error(nullptr), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_configure(nullptr, 0, "a", 100.0, -1, 0, 0) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_scheduler_set_component(nullptr, 0, CountingStep, &ctx) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    keel_scheduler_destroy(nullptr);
    keel_scheduler_destroy(nullptr);
}

// ---------------------------------------------------------------------------
// 5) struct_size 版本化
// ---------------------------------------------------------------------------
void TestSchedulerStatsVersioning() {
    std::printf("[sched] struct_size versioning\n");

    keel_scheduler* scheduler = nullptr;
    CHECK(keel_scheduler_create(1, &scheduler) == KEEL_OK);
    if (scheduler == nullptr) {
        return;
    }
    StepCtx ctx;
    CHECK(keel_scheduler_configure(scheduler, 0, "v", 100.0, -1, 0, 0) == KEEL_OK);
    CHECK(keel_scheduler_set_component(scheduler, 0, CountingStep, &ctx) == KEEL_OK);
    CHECK(keel_scheduler_start(scheduler) == KEEL_OK);
    SleepMs(30);
    CHECK(keel_scheduler_stop(scheduler) == KEEL_OK);

    // struct_size = 0：比已知尺寸小，必须报错且一个字段都不写。
    keel_scheduler_stats narrow;
    std::memset(&narrow, 0x5A, sizeof(narrow));
    narrow.struct_size = 0;
    CHECK(keel_scheduler_get_stats(scheduler, 0, &narrow) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(narrow.struct_size, 0);
    CHECK(narrow.steps == 0x5A5A5A5A5A5A5A5Aull);
    CHECK(narrow.core_actual == 0x5A5A5A5A);

    // 只声明到 steps 的老调用方：同样报错，且不踩它们声明之外的字节。
    keel_scheduler_stats older;
    std::memset(&older, 0x5A, sizeof(older));
    older.struct_size = sizeof(size_t) + sizeof(uint64_t);
    CHECK(keel_scheduler_get_stats(scheduler, 0, &older) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(older.max_step_ns == 0x5A5A5A5A5A5A5A5Aull);

    // 更大的新结构体：只填已知的前 sizeof(keel_scheduler_stats) 字节，
    // 尾巴上的扩展字段保持调用方写入的原值，struct_size 也不回写。
    struct WideStats {
        keel_scheduler_stats base;
        uint64_t extension_guard;
    };
    const uint64_t kGuard = 0xDEADBEEFCAFEBABEull;
    WideStats wide{};
    wide.base.struct_size = sizeof(WideStats);
    wide.extension_guard = kGuard;
    CHECK(keel_scheduler_get_stats(scheduler, 0, &wide.base) == KEEL_OK);
    CHECK_EQ(wide.base.struct_size, sizeof(WideStats));
    CHECK(wide.extension_guard == kGuard);
    CHECK(wide.base.steps >= 1);

    keel_scheduler_destroy(scheduler);
}

// ---------------------------------------------------------------------------
// 6) 看门狗：正常 → 降级 → 致命 → 恢复
// ---------------------------------------------------------------------------
void TestWatchdogBasic() {
    std::printf("[wd] ok -> degraded -> fatal -> ok\n");

    const uint64_t timeout_ns = 80ull * kNsPerMs;
    keel_watchdog* watchdog = nullptr;
    CHECK(keel_watchdog_create(2, timeout_ns, 3, &watchdog) == KEEL_OK);
    CHECK(watchdog != nullptr);
    if (watchdog == nullptr) {
        return;
    }

    CHECK(keel_watchdog_set_name(watchdog, 0, "control") == KEEL_OK);
    CHECK(keel_watchdog_set_name(watchdog, 1, "sensor") == KEEL_OK);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), 0);

    // 正常心跳 → ok
    CHECK(keel_watchdog_beat(watchdog, 0) == KEEL_OK);
    CHECK(keel_watchdog_beat(watchdog, 1) == KEEL_OK);
    CHECK(keel_watchdog_check(watchdog) == KEEL_OK);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), 0);
    CHECK_EQ(keel_watchdog_state(watchdog, 1), 0);
    CHECK_EQ(keel_watchdog_any_fatal(watchdog), 0);

    // 底层对象已经构造，槽位名只读：改名必须明确报 BUSY
    CHECK(keel_watchdog_set_name(watchdog, 0, "late") == KEEL_ERROR_BUSY);

    // 停止 beat 槽 0，睡过 timeout 后只 check 一次 → 恰好第 1 次超期 = degraded
    SleepMs(120);
    CHECK(keel_watchdog_beat(watchdog, 1) == KEEL_OK);  // 槽 1 保持新鲜
    CHECK(keel_watchdog_check(watchdog) == KEEL_OK);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), 1);
    CHECK_EQ(keel_watchdog_state(watchdog, 1), 0);
    CHECK_EQ(keel_watchdog_any_fatal(watchdog), 0);

    // 连续第 2、3 个超期窗口 → fatal
    CHECK(keel_watchdog_check(watchdog) == KEEL_OK);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), 1);
    CHECK(keel_watchdog_check(watchdog) == KEEL_OK);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), 2);
    CHECK_EQ(keel_watchdog_any_fatal(watchdog), 1);

    // 恢复心跳 → 下一次 check 立刻回到 ok
    CHECK(keel_watchdog_beat(watchdog, 0) == KEEL_OK);
    CHECK(keel_watchdog_check(watchdog) == KEEL_OK);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), 0);
    CHECK_EQ(keel_watchdog_any_fatal(watchdog), 0);

    keel_watchdog_destroy(watchdog);
    keel_watchdog_destroy(watchdog);
}

// ---------------------------------------------------------------------------
// 7) 看门狗参数校验与退化输入
// ---------------------------------------------------------------------------
void TestWatchdogErrors() {
    std::printf("[wd] argument validation / degenerate inputs\n");

    keel_watchdog* watchdog = nullptr;
    CHECK(keel_watchdog_create(0, 100 * kNsPerMs, 3, &watchdog) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(watchdog == nullptr);
    CHECK(keel_watchdog_create(1, 100 * kNsPerMs, 3, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_create(4097, 100 * kNsPerMs, 3, &watchdog) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(watchdog == nullptr);

    CHECK(keel_watchdog_create(1, 100 * kNsPerMs, 3, &watchdog) == KEEL_OK);
    if (watchdog == nullptr) {
        return;
    }
    CHECK(keel_watchdog_set_name(watchdog, 1, "x") == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_set_name(watchdog, 0, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_set_name(watchdog, 0, "") == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_beat(watchdog, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_state(watchdog, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_beat(watchdog, 0) == KEEL_OK);
    CHECK(keel_watchdog_check(watchdog) == KEEL_OK);
    CHECK_EQ(keel_watchdog_any_fatal(watchdog), 0);
    keel_watchdog_destroy(watchdog);
    keel_watchdog_destroy(watchdog);
    CHECK(keel_watchdog_beat(watchdog, 0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_watchdog_state(watchdog, 0), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_watchdog_any_fatal(watchdog), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_watchdog_check(watchdog) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_watchdog_set_name(watchdog, 0, "x") == KEEL_ERROR_INVALID_HANDLE);
    keel_watchdog_destroy(nullptr);

    // timeout_ns = 0 表示"没有预算"：beat 之后第一次 check 就算超期；
    // fatal_after = 0 按 1 处理，所以直接 fatal。
    keel_watchdog* no_budget = nullptr;
    CHECK(keel_watchdog_create(1, 0, 0, &no_budget) == KEEL_OK);
    if (no_budget != nullptr) {
        CHECK(keel_watchdog_beat(no_budget, 0) == KEEL_OK);
        CHECK(keel_watchdog_check(no_budget) == KEEL_OK);
        CHECK_EQ(keel_watchdog_state(no_budget, 0), 2);
        CHECK_EQ(keel_watchdog_any_fatal(no_budget), 1);
        keel_watchdog_destroy(no_budget);
    }

    // NULL 句柄
    CHECK(keel_watchdog_beat(nullptr, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_check(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_watchdog_state(nullptr, 0), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_watchdog_any_fatal(nullptr), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_set_name(nullptr, 0, "x") == KEEL_ERROR_INVALID_ARGUMENT);
}

// ---------------------------------------------------------------------------
// 8) 指标：counter + histogram + JSON 导出
// ---------------------------------------------------------------------------
void TestMetrics() {
    std::printf("[metrics] counters / histograms / json\n");

    keel_metrics* metrics = nullptr;
    CHECK(keel_metrics_create(&metrics) == KEEL_OK);
    CHECK(metrics != nullptr);
    if (metrics == nullptr) {
        return;
    }

    for (int i = 0; i < 10; ++i) {
        CHECK(keel_metrics_counter_add(metrics, "ticks", 1) == KEEL_OK);
    }
    for (int i = 0; i < 100; ++i) {
        CHECK(keel_metrics_histogram_record(metrics, "latency_ns",
                                            static_cast<uint64_t>(i) * 1000ull) == KEEL_OK);
    }
    // 键名要做 JSON 转义：引号、反斜杠、换行
    CHECK(keel_metrics_counter_add(metrics, "quote\"back\\slash", 1) == KEEL_OK);
    CHECK(keel_metrics_counter_add(metrics, "nl\nname", 1) == KEEL_OK);

    // 先探长度：buf 为 NULL 时必须报错并给出所需字节数（含结尾 NUL）。
    size_t needed = 0;
    CHECK(keel_metrics_export_json(metrics, nullptr, 0, &needed) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(needed > 2);

    std::vector<char> buffer(needed, '\0');
    size_t written = 0;
    CHECK(keel_metrics_export_json(metrics, buffer.data(), buffer.size(), &written) == KEEL_OK);
    CHECK_EQ(written, needed);
    CHECK_EQ(std::strlen(buffer.data()) + 1, needed);  // 一定 NUL 结尾
    CHECK(buffer.back() == '\0');

    const std::string json(buffer.data());
    CHECK(LooksLikeJsonObject(json));
    CHECK(json.find("\"counters\":{") != std::string::npos);
    CHECK(json.find("\"histograms\":{") != std::string::npos);
    CHECK(json.find("\"ticks\":10") != std::string::npos);
    CHECK(json.find("\"quote\\\"back\\\\slash\":1") != std::string::npos);
    CHECK(json.find("\"nl\\nname\":1") != std::string::npos);
    CHECK(json.find("\"latency_ns\":{\"count\":100,") != std::string::npos);
    // 100 次观测是 0,1000,...,99000 ns：min = 0；99000 落在上界 102400 的桶里。
    CHECK(json.find("\"min\":0,") != std::string::npos);
    CHECK(json.find("\"max\":102400,") != std::string::npos);
    CHECK(json.find("\"mean\":") != std::string::npos);
    CHECK(json.find("\"p50\":") != std::string::npos);
    CHECK(json.find("\"p90\":") != std::string::npos);
    CHECK(json.find("\"p99\":") != std::string::npos);
    CHECK(json.find("\"p999\":") != std::string::npos);
    std::printf("[json] %s\n", json.c_str());

    keel_metrics_destroy(metrics);
    keel_metrics_destroy(metrics);
}

// ---------------------------------------------------------------------------
// 9) export_json 缓冲区太小：报错 + 给出所需长度；恰好够用则成功
// ---------------------------------------------------------------------------
void TestMetricsBufferTooSmall() {
    std::printf("[metrics] buffer too small\n");

    keel_metrics* metrics = nullptr;
    CHECK(keel_metrics_create(&metrics) == KEEL_OK);
    if (metrics == nullptr) {
        return;
    }
    CHECK(keel_metrics_counter_add(metrics, "one", 1) == KEEL_OK);

    size_t needed = 0;
    CHECK(keel_metrics_export_json(metrics, nullptr, 0, &needed) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(needed > 1);

    // 比所需少一个字节（差掉结尾 NUL）
    std::vector<char> tiny(needed - 1, '\0');
    size_t reported = 0;
    CHECK(keel_metrics_export_json(metrics, tiny.data(), tiny.size(), &reported) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(reported, needed);

    // 非 NULL 但长度为 0
    CHECK(keel_metrics_export_json(metrics, tiny.data(), 0, &reported) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(reported, needed);

    // 恰好够：成功
    std::vector<char> exact(needed, '\0');
    size_t written = 0;
    CHECK(keel_metrics_export_json(metrics, exact.data(), exact.size(), &written) == KEEL_OK);
    CHECK_EQ(written, needed);
    CHECK(exact.back() == '\0');
    CHECK(LooksLikeJsonObject(std::string(exact.data())));

    // out_len 为 NULL：无论如何都报 INVALID_ARGUMENT
    CHECK(keel_metrics_export_json(metrics, exact.data(), exact.size(), nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);

    // 空注册表也要能导出可解析的 JSON
    keel_metrics* empty = nullptr;
    CHECK(keel_metrics_create(&empty) == KEEL_OK);
    if (empty != nullptr) {
        size_t empty_needed = 0;
        CHECK(keel_metrics_export_json(empty, nullptr, 0, &empty_needed) ==
              KEEL_ERROR_INVALID_ARGUMENT);
        std::vector<char> empty_buf(empty_needed, '\0');
        size_t empty_written = 0;
        CHECK(keel_metrics_export_json(empty, empty_buf.data(), empty_buf.size(), &empty_written) ==
              KEEL_OK);
        const std::string empty_json(empty_buf.data());
        // gauges 段只在**注册过 Gauge** 时才出现（metrics.h 的 ToJson 是有条件加键），
        // 所以空注册表导出仍是两段——这条断言守住"既有导出格式不被新特性改动"。
        CHECK(empty_json == "{\"counters\":{},\"histograms\":{}}");
        std::printf("[json] %s\n", empty_json.c_str());
        keel_metrics_destroy(empty);
    }

    keel_metrics_destroy(metrics);
}

// ---------------------------------------------------------------------------
// 10) 指标参数校验
// ---------------------------------------------------------------------------
void TestMetricsErrors() {
    std::printf("[metrics] argument validation\n");

    keel_metrics* metrics = nullptr;
    CHECK(keel_metrics_create(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_create(&metrics) == KEEL_OK);
    if (metrics == nullptr) {
        return;
    }

    CHECK(keel_metrics_counter_add(nullptr, "x", 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_counter_add(metrics, nullptr, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_counter_add(metrics, "", 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_histogram_record(nullptr, "x", 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_histogram_record(metrics, nullptr, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_histogram_record(metrics, "", 1) == KEEL_ERROR_INVALID_ARGUMENT);

    // 名字长度按 KEEL_MAX_NAME_BYTES 卡边界
    const std::string too_long(static_cast<size_t>(KEEL_MAX_NAME_BYTES) + 1, 'n');
    const std::string max_len(static_cast<size_t>(KEEL_MAX_NAME_BYTES), 'n');
    CHECK(keel_metrics_counter_add(metrics, too_long.c_str(), 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_counter_add(metrics, max_len.c_str(), 1) == KEEL_OK);

    // 同一个计数器重复 Add 累加；delta = 0 合法
    CHECK(keel_metrics_counter_add(metrics, "sum", 5) == KEEL_OK);
    CHECK(keel_metrics_counter_add(metrics, "sum", 7) == KEEL_OK);
    CHECK(keel_metrics_counter_add(metrics, "sum", 0) == KEEL_OK);

    // 直方图边界值：0 与 UINT64_MAX 都合法（后者落饱和桶）
    CHECK(keel_metrics_histogram_record(metrics, "edge", 0) == KEEL_OK);
    CHECK(keel_metrics_histogram_record(metrics, "edge", std::numeric_limits<uint64_t>::max()) ==
          KEEL_OK);

    size_t needed = 0;
    CHECK(keel_metrics_export_json(metrics, nullptr, 0, &needed) == KEEL_ERROR_INVALID_ARGUMENT);
    std::vector<char> buffer(needed, '\0');
    size_t written = 0;
    CHECK(keel_metrics_export_json(metrics, buffer.data(), buffer.size(), &written) == KEEL_OK);
    const std::string json(buffer.data());
    CHECK(LooksLikeJsonObject(json));
    CHECK(json.find("\"sum\":12") != std::string::npos);
    CHECK(json.find("\"edge\":{\"count\":2,") != std::string::npos);
    std::printf("[json] %s\n", json.c_str());

    keel_metrics_destroy(metrics);
    keel_metrics_destroy(metrics);
    CHECK(keel_metrics_counter_add(metrics, "x", 1) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_metrics_histogram_record(metrics, "x", 1) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_metrics_export_json(metrics, buffer.data(), buffer.size(), &written) ==
          KEEL_ERROR_INVALID_HANDLE);
    keel_metrics_destroy(nullptr);
}

// ---------------------------------------------------------------------------
// 11) Gauge：创建 / 设置 / 累加 / 读取 / 同名复用 / 销毁
// ---------------------------------------------------------------------------
void TestMetricsGauge() {
    std::printf("[metrics] gauge: create/set/add/get/duplicate/destroy\n");

    keel_metrics* metrics = nullptr;
    CHECK(keel_metrics_create(&metrics) == KEEL_OK);
    if (metrics == nullptr) {
        return;
    }

    keel_gauge* depth = nullptr;
    CHECK(keel_gauge_create(metrics, "queue_depth", &depth) == KEEL_OK);
    CHECK(depth != nullptr);
    if (depth == nullptr) {
        keel_metrics_destroy(metrics);
        return;
    }

    double value = -1.0;
    CHECK(keel_gauge_get(depth, &value) == KEEL_OK);
    CHECK(value == 0.0);  // 新建 Gauge 的初值
    CHECK(keel_gauge_set(depth, 7.5) == KEEL_OK);
    CHECK(keel_gauge_get(depth, &value) == KEEL_OK);
    CHECK(value == 7.5);
    CHECK(keel_gauge_add(depth, -2.5) == KEEL_OK);
    CHECK(keel_gauge_get(depth, &value) == KEEL_OK);
    CHECK(value == 5.0);

    // 同名 create 必须复用同一个底层对象：通过第二个句柄 set，第一个句柄能读到。
    keel_gauge* same = nullptr;
    CHECK(keel_gauge_create(metrics, "queue_depth", &same) == KEEL_OK);
    CHECK(same != nullptr);
    if (same != nullptr) {
        CHECK(keel_gauge_get(same, &value) == KEEL_OK);
        CHECK(value == 5.0);
        CHECK(keel_gauge_set(same, 11.25) == KEEL_OK);
        CHECK(keel_gauge_get(depth, &value) == KEEL_OK);
        CHECK(value == 11.25);
        // 销毁其中一个 C 句柄不影响另一个句柄和底层指标。
        keel_gauge_destroy(same);
        CHECK(keel_gauge_set(depth, 12.0) == KEEL_OK);
        CHECK(keel_gauge_get(depth, &value) == KEEL_OK);
        CHECK(value == 12.0);
    }

    // metrics 销毁后，未销毁的 Gauge 句柄必须明确返回 INVALID_HANDLE。
    keel_metrics_destroy(metrics);
    CHECK(keel_gauge_set(depth, 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_gauge_add(depth, 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_gauge_get(depth, &value) == KEEL_ERROR_INVALID_HANDLE);
    keel_gauge_destroy(depth);
    keel_gauge_destroy(depth);    // 重复 destroy 安全
    keel_gauge_destroy(nullptr);  // NULL 安全
}

// ---------------------------------------------------------------------------
// 12) Gauge 的 JSON 导出契约：gauges 键只在注册过 Gauge 时出现
// ---------------------------------------------------------------------------
std::string ExportJson(keel_metrics* metrics, int* status) {
    size_t needed = 0;
    *status = keel_metrics_export_json(metrics, nullptr, 0, &needed);
    if (*status != KEEL_ERROR_INVALID_ARGUMENT || needed == 0) {
        return std::string();
    }
    std::vector<char> buffer(needed, '\0');
    size_t written = 0;
    *status = keel_metrics_export_json(metrics, buffer.data(), buffer.size(), &written);
    if (*status != KEEL_OK) {
        return std::string();
    }
    return std::string(buffer.data());
}

void TestMetricsGaugeJsonContract() {
    std::printf("[metrics] gauge json contract (conditional \"gauges\" key)\n");

    keel_metrics* metrics = nullptr;
    CHECK(keel_metrics_create(&metrics) == KEEL_OK);
    if (metrics == nullptr) {
        return;
    }

    CHECK(keel_metrics_counter_add(metrics, "ticks", 3) == KEEL_OK);
    CHECK(keel_metrics_histogram_record(metrics, "latency", 100) == KEEL_OK);

    // 没用过 Gauge：顶层仍然只有 counters / histograms，一个字节都不多。
    int status = KEEL_OK;
    std::string json = ExportJson(metrics, &status);
    CHECK(status == KEEL_OK);
    CHECK(json.find("\"gauges\"") == std::string::npos);
    CHECK(json.find("\"counters\":{") != std::string::npos);
    CHECK(json.find("\"histograms\":{") != std::string::npos);

    // 注册 Gauge 之后才追加 gauges 段；键按字典序，非有限值有合法 JSON 表示。
    keel_gauge* z_depth = nullptr;
    keel_gauge* a_temp = nullptr;
    keel_gauge* nan_gauge = nullptr;
    keel_gauge* inf_gauge = nullptr;
    keel_gauge* neg_inf_gauge = nullptr;
    CHECK(keel_gauge_create(metrics, "z_depth", &z_depth) == KEEL_OK);
    CHECK(keel_gauge_create(metrics, "a_temp", &a_temp) == KEEL_OK);
    CHECK(keel_gauge_create(metrics, "nan_gauge", &nan_gauge) == KEEL_OK);
    CHECK(keel_gauge_create(metrics, "inf_gauge", &inf_gauge) == KEEL_OK);
    CHECK(keel_gauge_create(metrics, "neg_inf_gauge", &neg_inf_gauge) == KEEL_OK);
    if (z_depth == nullptr || a_temp == nullptr || nan_gauge == nullptr || inf_gauge == nullptr ||
        neg_inf_gauge == nullptr) {
        keel_metrics_destroy(metrics);
        return;
    }
    CHECK(keel_gauge_set(z_depth, 7.0) == KEEL_OK);
    CHECK(keel_gauge_set(a_temp, -2.5) == KEEL_OK);
    CHECK(keel_gauge_set(nan_gauge, std::nan("")) == KEEL_OK);
    CHECK(keel_gauge_set(inf_gauge, std::numeric_limits<double>::infinity()) == KEEL_OK);
    CHECK(keel_gauge_set(neg_inf_gauge, -std::numeric_limits<double>::infinity()) == KEEL_OK);

    json = ExportJson(metrics, &status);
    CHECK(status == KEEL_OK);
    CHECK(LooksLikeJsonObject(json));
    CHECK(json.find("\"gauges\":{") != std::string::npos);
    // FormatGauge：固定三位小数、负数保留符号、NaN -> null、Inf -> ±1e308。
    CHECK(json.find("\"a_temp\":-2.500") != std::string::npos);
    CHECK(json.find("\"z_depth\":7.000") != std::string::npos);
    CHECK(json.find("\"nan_gauge\":null") != std::string::npos);
    CHECK(json.find("\"inf_gauge\":1e308") != std::string::npos);
    CHECK(json.find("\"neg_inf_gauge\":-1e308") != std::string::npos);
    // 字典序：a_temp 在 z_depth 之前。
    CHECK(json.find("\"a_temp\"") < json.find("\"z_depth\""));
    std::printf("[json] %s\n", json.c_str());

    // 新建的空注册表仍然逐字节等于旧契约（不因邻接用例注册过 Gauge 而改变）。
    keel_metrics* empty = nullptr;
    CHECK(keel_metrics_create(&empty) == KEEL_OK);
    if (empty != nullptr) {
        const std::string empty_json = ExportJson(empty, &status);
        CHECK(status == KEEL_OK);
        CHECK(empty_json == "{\"counters\":{},\"histograms\":{}}");
        keel_metrics_destroy(empty);
    }

    keel_gauge_destroy(z_depth);
    keel_gauge_destroy(a_temp);
    keel_gauge_destroy(nan_gauge);
    keel_gauge_destroy(inf_gauge);
    keel_gauge_destroy(neg_inf_gauge);
    keel_metrics_destroy(metrics);
}

// ---------------------------------------------------------------------------
// 13) Gauge 参数校验
// ---------------------------------------------------------------------------
void TestMetricsGaugeErrors() {
    std::printf("[metrics] gauge argument validation\n");

    keel_metrics* metrics = nullptr;
    CHECK(keel_metrics_create(&metrics) == KEEL_OK);
    if (metrics == nullptr) {
        return;
    }

    keel_gauge* gauge = reinterpret_cast<keel_gauge*>(static_cast<uintptr_t>(1));
    CHECK(keel_gauge_create(nullptr, "x", &gauge) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(gauge == nullptr);  // 失败时 *out 置 NULL
    CHECK(keel_gauge_create(metrics, nullptr, &gauge) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(gauge == nullptr);
    CHECK(keel_gauge_create(metrics, "", &gauge) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(gauge == nullptr);
    CHECK(keel_gauge_create(metrics, "x", nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    const std::string too_long(static_cast<size_t>(KEEL_MAX_NAME_BYTES) + 1, 'g');
    const std::string max_len(static_cast<size_t>(KEEL_MAX_NAME_BYTES), 'g');
    CHECK(keel_gauge_create(metrics, too_long.c_str(), &gauge) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(gauge == nullptr);

    CHECK(keel_gauge_create(metrics, max_len.c_str(), &gauge) == KEEL_OK);
    CHECK(gauge != nullptr);
    if (gauge != nullptr) {
        double value = 0.0;
        CHECK(keel_gauge_set(nullptr, 1.0) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_gauge_add(nullptr, 1.0) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_gauge_get(nullptr, &value) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_gauge_get(gauge, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

        // 伪造的句柄值：所有入口都必须安全返回错误码，绝不解引用。
        keel_gauge* fake = reinterpret_cast<keel_gauge*>(static_cast<uintptr_t>(1));
        CHECK(keel_gauge_set(fake, 1.0) == KEEL_ERROR_INVALID_HANDLE);
        CHECK(keel_gauge_add(fake, 1.0) == KEEL_ERROR_INVALID_HANDLE);
        CHECK(keel_gauge_get(fake, &value) == KEEL_ERROR_INVALID_HANDLE);
        keel_gauge_destroy(fake);

        // 没有任何 Gauge 句柄时，注册表本身仍然可用（Counter/Histogram 不受影响）。
        CHECK(keel_metrics_counter_add(metrics, "still_works", 1) == KEEL_OK);
        keel_gauge_destroy(gauge);
    }

    // 已销毁的 metrics 不能再创建 Gauge。
    keel_metrics_destroy(metrics);
    CHECK(keel_gauge_create(metrics, "x", &gauge) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(gauge == nullptr);
    keel_metrics_destroy(metrics);
}

// ---------------------------------------------------------------------------
// 14) 降级链：report → tick → 动作 → 恢复
// ---------------------------------------------------------------------------
void TestSupervisorBasic() {
    std::printf("[sup] report -> tick -> action -> recovery\n");

    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    CHECK_EQ(options.struct_size, sizeof(keel_supervisor_options));
    CHECK_EQ(options.action_timeout_ns, 100ull * 1000 * 1000);
    CHECK_EQ(options.recovery_hold_ns, 1000ull * 1000 * 1000);
    CHECK_EQ(options.confirmation_from, KEEL_LEVEL_SAFE_STOP);
    CHECK_EQ(options.max_inflight_actions, 4);
    CHECK_EQ(options.destruct_wait_ns, 100ull * 1000 * 1000);

    options.action_timeout_ns = 0;                     // 不设超时
    options.recovery_hold_ns = 0;                      // 不需要静默期
    options.confirmation_from = KEEL_LEVEL_EMERGENCY;  // 从 EMERGENCY 才需要人工确认
    options.max_inflight_actions = 2;

    const keel_degradation_rule rules[] = {
        {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_DEGRADED, 0, "limit_speed"},
    };
    keel_supervisor* supervisor = nullptr;
    CHECK(keel_supervisor_create(rules, 1, &options, &supervisor) == KEEL_OK);
    CHECK(supervisor != nullptr);
    if (supervisor == nullptr) {
        return;
    }

    ActionCtx action;
    CHECK(keel_supervisor_set_action(supervisor, "limit_speed", RecordingAction, &action) ==
          KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_NORMAL);

    // 未声明的触发源：返回 0 而不是错误码，同时计入 unknown_triggers。
    CHECK_EQ(keel_supervisor_report(supervisor, "unknown.trigger", 0), 0);
    keel_supervisor_stats stats;
    InitSupervisorStats(&stats);
    CHECK(keel_supervisor_get_stats(supervisor, &stats) == KEEL_OK);
    CHECK_EQ(stats.reports, 1);
    CHECK_EQ(stats.unknown_triggers, 1);

    // confirm_ns = 0：上报后第一次 tick 就确认并派发动作。
    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 0), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_DEGRADED);
    CHECK(WaitForActions(action, 1));
    CHECK_EQ(action.calls.load(), 1);
    CHECK_EQ(action.last_level.load(), KEEL_LEVEL_DEGRADED);

    // 动作线程的结果要靠 tick 回收：回收后才计入 action_ok。
    CHECK(TickUntil(supervisor, [&supervisor]() {
        keel_supervisor_stats snapshot;
        InitSupervisorStats(&snapshot);
        return keel_supervisor_get_stats(supervisor, &snapshot) == KEEL_OK &&
               snapshot.action_ok >= 1;
    }));
    InitSupervisorStats(&stats);
    CHECK(keel_supervisor_get_stats(supervisor, &stats) == KEEL_OK);
    CHECK_EQ(stats.transitions, 1);
    CHECK_EQ(stats.action_ok, 1);
    CHECK_EQ(stats.action_failed, 0);
    CHECK_EQ(stats.escalations, 0);

    // 触发源恢复：EMERGENCY 以下自动逐级下降（这里 1 -> 0）。
    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 1), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_NORMAL);
    InitSupervisorStats(&stats);
    CHECK(keel_supervisor_get_stats(supervisor, &stats) == KEEL_OK);
    CHECK_EQ(stats.recoveries, 1);
    CHECK_EQ(stats.reports, 3);

    keel_supervisor_destroy(supervisor);
    keel_supervisor_destroy(supervisor);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 0), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_ERROR_INVALID_HANDLE);
    keel_supervisor_destroy(nullptr);
}

// ---------------------------------------------------------------------------
// 15) 降级链：恢复的确认门（SAFE_STOP 及以上必须显式确认）
// ---------------------------------------------------------------------------
void TestSupervisorConfirmation() {
    std::printf("[sup] recovery requires confirmation from SAFE_STOP\n");

    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    options.action_timeout_ns = 0;
    options.recovery_hold_ns = 0;
    options.confirmation_from = KEEL_LEVEL_SAFE_STOP;

    const keel_degradation_rule rules[] = {
        {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_SAFE_STOP, 0, "pull_over"},
    };
    keel_supervisor* supervisor = nullptr;
    CHECK(keel_supervisor_create(rules, 1, &options, &supervisor) == KEEL_OK);
    if (supervisor == nullptr) {
        return;
    }
    ActionCtx action;
    CHECK(keel_supervisor_set_action(supervisor, "pull_over", RecordingAction, &action) == KEEL_OK);

    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 0), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_SAFE_STOP);
    CHECK(WaitForActions(action, 1));
    CHECK(TickUntil(supervisor, [&supervisor]() {
        keel_supervisor_stats snapshot;
        InitSupervisorStats(&snapshot);
        return keel_supervisor_get_stats(supervisor, &snapshot) == KEEL_OK &&
               snapshot.action_ok >= 1;
    }));

    // 静默期已满，但 SAFE_STOP 必须人工确认：tick 不会自动恢复。
    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 1), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_SAFE_STOP);

    // 确认是"授权"不是"立即恢复"：tick 之后才降一级，再下一拍回到 NORMAL。
    CHECK_EQ(keel_supervisor_confirm_recovery(supervisor), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_DEGRADED);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_NORMAL);

    // NORMAL 下不需要确认，也没有待重试项。
    CHECK_EQ(keel_supervisor_confirm_recovery(supervisor), 0);
    CHECK_EQ(keel_supervisor_retry(supervisor), 0);

    keel_supervisor_destroy(supervisor);
}

// ---------------------------------------------------------------------------
// 16) 降级链：动作失败 → 升级；到顶后 Retry()
// ---------------------------------------------------------------------------
void TestSupervisorActionFailureAndRetry() {
    std::printf("[sup] action failure escalates; Retry at EMERGENCY\n");

    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    options.action_timeout_ns = 0;
    options.recovery_hold_ns = 0;
    options.confirmation_from = KEEL_LEVEL_EMERGENCY;

    const keel_degradation_rule rules[] = {
        {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_EMERGENCY, 0, "boom"},
    };
    keel_supervisor* supervisor = nullptr;
    CHECK(keel_supervisor_create(rules, 1, &options, &supervisor) == KEEL_OK);
    if (supervisor == nullptr) {
        return;
    }
    ActionCtx action;
    action.result.store(0);  // 动作返回 0 = 失败
    CHECK(keel_supervisor_set_action(supervisor, "boom", RecordingAction, &action) == KEEL_OK);

    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 0), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_EMERGENCY);
    CHECK(WaitForActions(action, 1));

    CHECK(TickUntil(supervisor, [&supervisor]() {
        keel_supervisor_stats snapshot;
        InitSupervisorStats(&snapshot);
        return keel_supervisor_get_stats(supervisor, &snapshot) == KEEL_OK &&
               snapshot.action_failed >= 1;
    }));
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_EMERGENCY);

    // 到顶后动作失败会登记"可显式重试"；Retry 只生效一次。
    CHECK_EQ(keel_supervisor_retry(supervisor), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK(WaitForActions(action, 2));
    CHECK(TickUntil(supervisor, [&supervisor]() {
        keel_supervisor_stats snapshot;
        InitSupervisorStats(&snapshot);
        return keel_supervisor_get_stats(supervisor, &snapshot) == KEEL_OK &&
               snapshot.action_failed >= 2;
    }));
    CHECK_EQ(keel_supervisor_retry(supervisor), 1);  // 第二次失败重新登记

    keel_supervisor_destroy(supervisor);
}

// ---------------------------------------------------------------------------
// 17) 降级链：动作回调抛异常被 C 边界捕获（按失败处理，不 terminate）
// ---------------------------------------------------------------------------
void TestSupervisorActionThrows() {
    std::printf("[sup] action throws -> caught at the C boundary\n");

    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    options.action_timeout_ns = 0;
    options.recovery_hold_ns = 0;
    options.confirmation_from = KEEL_LEVEL_EMERGENCY;

    const keel_degradation_rule rules[] = {
        {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_DEGRADED, 0, "boom"},
    };
    keel_supervisor* supervisor = nullptr;
    CHECK(keel_supervisor_create(rules, 1, &options, &supervisor) == KEEL_OK);
    if (supervisor == nullptr) {
        return;
    }
    ActionCtx action;
    action.should_throw.store(true);
    CHECK(keel_supervisor_set_action(supervisor, "boom", RecordingAction, &action) == KEEL_OK);

    CHECK_EQ(keel_supervisor_report(supervisor, "perception.fatal", 0), 1);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_OK);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_DEGRADED);
    CHECK(WaitForActions(action, 1));
    CHECK(TickUntil(supervisor, [&supervisor]() {
        keel_supervisor_stats snapshot;
        InitSupervisorStats(&snapshot);
        return keel_supervisor_get_stats(supervisor, &snapshot) == KEEL_OK &&
               snapshot.action_failed >= 1;
    }));
    // 异常按"动作失败"升级到下一级；没有对应动作时级别照常迁移并计 action_missing。
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_SAFE_STOP);
    keel_supervisor_stats stats;
    InitSupervisorStats(&stats);
    CHECK(keel_supervisor_get_stats(supervisor, &stats) == KEEL_OK);
    CHECK_EQ(stats.action_failed, 1);
    CHECK(stats.action_missing >= 1);

    keel_supervisor_destroy(supervisor);
}

// ---------------------------------------------------------------------------
// 18) 降级链参数校验 / struct_size 版本化 / 非法句柄
// ---------------------------------------------------------------------------
void TestSupervisorErrors() {
    std::printf("[sup] argument validation / stats versioning\n");

    const keel_degradation_rule rule = {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_DEGRADED,
                                        0, "limit_speed"};
    keel_supervisor* supervisor = reinterpret_cast<keel_supervisor*>(static_cast<uintptr_t>(1));
    CHECK(keel_supervisor_create(&rule, 1, nullptr, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_create(&rule, 1, nullptr, &supervisor) == KEEL_OK);
    CHECK(supervisor != nullptr);
    if (supervisor == nullptr) {
        return;
    }
    keel_supervisor_destroy(supervisor);
    supervisor = nullptr;

    // rules = NULL 只在 rule_count == 0 时合法。
    CHECK(keel_supervisor_create(nullptr, 1, nullptr, &supervisor) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);
    CHECK(keel_supervisor_create(nullptr, 0, nullptr, &supervisor) == KEEL_OK);
    CHECK(supervisor != nullptr);
    if (supervisor != nullptr) {
        keel_supervisor_destroy(supervisor);
    }
    supervisor = nullptr;

    // 规则数上限：超限直接拒绝，不读数组。
    CHECK(keel_supervisor_create(&rule, 4097, nullptr, &supervisor) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);

    // options 的 struct_size 太短：报错且不读后续字段。
    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    options.struct_size = sizeof(size_t);
    CHECK(keel_supervisor_create(&rule, 1, &options, &supervisor) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);

    // 级别必须是 0..3。
    keel_degradation_rule bad_level = rule;
    bad_level.from = 99;
    CHECK(keel_supervisor_create(&bad_level, 1, nullptr, &supervisor) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);
    bad_level = rule;
    bad_level.to = -1;
    CHECK(keel_supervisor_create(&bad_level, 1, nullptr, &supervisor) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);
    keel_supervisor_options_init(&options);
    options.confirmation_from = 9;
    CHECK(keel_supervisor_create(&rule, 1, &options, &supervisor) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);

    // trigger / action 超过 ABI 名字上限：接受它就等于接受一条永远无法 report /
    // set_action 的规则，所以 create 直接拒绝。
    const std::string long_rule_name(static_cast<size_t>(KEEL_MAX_NAME_BYTES) + 1, 'r');
    keel_degradation_rule long_rule = rule;
    long_rule.trigger = long_rule_name.c_str();
    CHECK(keel_supervisor_create(&long_rule, 1, nullptr, &supervisor) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);
    long_rule = rule;
    long_rule.action = long_rule_name.c_str();
    CHECK(keel_supervisor_create(&long_rule, 1, nullptr, &supervisor) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(supervisor == nullptr);

    // 空触发源 / from >= to 是"非法规则"：create 成功，规则被丢弃并计数。
    const keel_degradation_rule invalid_rules[] = {
        {"", KEEL_LEVEL_NORMAL, KEEL_LEVEL_DEGRADED, 0, "x"},
        {"x", KEEL_LEVEL_DEGRADED, KEEL_LEVEL_DEGRADED, 0, "x"},
    };
    CHECK(keel_supervisor_create(invalid_rules, 2, nullptr, &supervisor) == KEEL_OK);
    if (supervisor == nullptr) {
        return;
    }
    keel_supervisor_stats stats;
    InitSupervisorStats(&stats);
    CHECK(keel_supervisor_get_stats(supervisor, &stats) == KEEL_OK);
    CHECK_EQ(stats.invalid_rules, 2);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_LEVEL_NORMAL);

    // 动作注册参数校验。
    CHECK(keel_supervisor_set_action(supervisor, nullptr, RecordingAction, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_set_action(supervisor, "", RecordingAction, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_set_action(supervisor, "x", nullptr, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    const std::string too_long(static_cast<size_t>(KEEL_MAX_NAME_BYTES) + 1, 'a');
    CHECK(keel_supervisor_set_action(supervisor, too_long.c_str(), RecordingAction, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);

    // report 的参数校验；合法但未知的触发源返回 0。
    CHECK(keel_supervisor_report(supervisor, nullptr, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_report(supervisor, "", 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_report(supervisor, too_long.c_str(), 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_supervisor_report(supervisor, "valid.but.unknown", 0), 0);

    // tick / level / confirm / retry 的 NULL 与伪造句柄。
    CHECK(keel_supervisor_tick(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_supervisor_level(nullptr), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_supervisor_confirm_recovery(nullptr), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(keel_supervisor_retry(nullptr), KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_get_stats(nullptr, &stats) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_supervisor_get_stats(supervisor, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    keel_supervisor* fake = reinterpret_cast<keel_supervisor*>(static_cast<uintptr_t>(1));
    CHECK(keel_supervisor_tick(fake) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_level(fake), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_report(fake, "x", 0), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_confirm_recovery(fake), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_retry(fake), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_supervisor_get_stats(fake, &stats) == KEEL_ERROR_INVALID_HANDLE);
    keel_supervisor_destroy(fake);

    // struct_size 版本化：太短报错且一个字段都不写；太长只填已知部分。
    keel_supervisor_stats narrow;
    std::memset(&narrow, 0x5A, sizeof(narrow));
    narrow.struct_size = sizeof(size_t);
    CHECK(keel_supervisor_get_stats(supervisor, &narrow) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK_EQ(narrow.struct_size, sizeof(size_t));
    CHECK(narrow.reports == 0x5A5A5A5A5A5A5A5Aull);

    struct WideSupervisorStats {
        keel_supervisor_stats base;
        uint64_t extension_guard;
    };
    const uint64_t kGuard = 0xDEADBEEFCAFEBABEull;
    WideSupervisorStats wide{};
    wide.base.struct_size = sizeof(WideSupervisorStats);
    wide.extension_guard = kGuard;
    CHECK(keel_supervisor_get_stats(supervisor, &wide.base) == KEEL_OK);
    CHECK_EQ(wide.base.struct_size, sizeof(WideSupervisorStats));
    CHECK(wide.extension_guard == kGuard);

    // 销毁之后所有入口都必须安全返回 INVALID_HANDLE。
    keel_supervisor_destroy(supervisor);
    keel_supervisor_destroy(supervisor);
    CHECK(keel_supervisor_tick(supervisor) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_level(supervisor), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_confirm_recovery(supervisor), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_supervisor_retry(supervisor), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_supervisor_set_action(supervisor, "x", RecordingAction, nullptr) ==
          KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_supervisor_report(supervisor, "x", 0) == KEEL_ERROR_INVALID_HANDLE);
}

// ---------------------------------------------------------------------------
// 19) keel_supervisor_options 的布局锚点：destruct_wait_ns 是追加在末尾的字段
// ---------------------------------------------------------------------------
//
// 这些偏移是 ABI 的一部分。两条静态断言钉住实现依赖的构造性事实：
//   1. struct_size 必须是第一个字段——实现只读它来决定其余字段存不存在；
//   2. destruct_wait_ns 必须是**最后**一个字段且没有尾部填充——只有这样
//      "struct_size >= offsetof(destruct_wait_ns) + sizeof(uint64_t)" 才等价于
//      "这 8 个字节完整属于调用方声明的结构体"。
static_assert(offsetof(keel_supervisor_options, struct_size) == 0,
              "struct_size 必须是 keel_supervisor_options 的第一个字段");
static_assert(sizeof(keel_supervisor_options) ==
                  offsetof(keel_supervisor_options, destruct_wait_ns) + sizeof(uint64_t),
              "destruct_wait_ns 必须是最后一个字段且无尾部填充");

/// 追加 destruct_wait_ns 之前的 keel_supervisor_options（v1）的精确布局。老调用方
/// 编译时看到的就是它：它们的 struct_size == sizeof(SupervisorOptionsV1)。
struct SupervisorOptionsV1 {
    size_t struct_size;
    uint64_t action_timeout_ns;
    uint64_t recovery_hold_ns;
    int confirmation_from;
    size_t max_inflight_actions;
};
static_assert(sizeof(SupervisorOptionsV1) == offsetof(keel_supervisor_options, destruct_wait_ns),
              "v1 尺寸必须恰好等于 destruct_wait_ns 的偏移（老调用方的 struct_size 就是它）");

/// 故意卡住的动作：sleep_ms 毫秒（或 release 置位）之后才记账返回。
///
/// 用"睡够才返回"而不是条件变量，是因为测试要断言"destroy 返回时它**肯定**还没
/// 返回"：只要 sleep_ms 远大于被测预算，两者之间就没有竞态。
struct SlowActionCtx {
    std::atomic<int> started{0};
    std::atomic<int> done{0};
    std::atomic<int> release{0};
    int sleep_ms = 0;
};

int SlowAction(void* user, int level) {
    SlowActionCtx* ctx = static_cast<SlowActionCtx*>(user);
    (void)level;
    ctx->started.fetch_add(1, std::memory_order_release);
    for (int i = 0; i < ctx->sleep_ms; ++i) {
        if (ctx->release.load(std::memory_order_acquire) != 0) {
            break;
        }
        SleepMs(1);
    }
    ctx->done.fetch_add(1, std::memory_order_release);
    return 1;
}

/// 等计数器达到 expected（轮询上限 max_ms）。返回是否达到。
bool WaitUntilAtLeast(const std::atomic<int>& counter, int expected, int max_ms = 2000) {
    for (int i = 0; i < max_ms; ++i) {
        if (counter.load(std::memory_order_acquire) >= expected) {
            return true;
        }
        SleepMs(1);
    }
    return counter.load(std::memory_order_acquire) >= expected;
}

double SinceMs(std::chrono::steady_clock::time_point begin) {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin)
        .count();
}

/// 建一个 NORMAL -> DEGRADED、动作故意卡住的 Supervisor，并且已经派发过一次动作。
/// 返回 NULL 表示创建 / 配置 / 派发失败（失败原因由调用方的 CHECK 暴露）。
keel_supervisor* CreateSlowSupervisor(const keel_supervisor_options* options, SlowActionCtx* ctx) {
    const keel_degradation_rule rules[] = {
        {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_DEGRADED, 0, "slow"},
    };
    keel_supervisor* supervisor = nullptr;
    if (keel_supervisor_create(rules, 1, options, &supervisor) != KEEL_OK) {
        return nullptr;
    }
    if (keel_supervisor_set_action(supervisor, "slow", SlowAction, ctx) != KEEL_OK ||
        keel_supervisor_report(supervisor, "perception.fatal", 0) != 1 ||
        keel_supervisor_tick(supervisor) != KEEL_OK) {
        keel_supervisor_destroy(supervisor);
        return nullptr;
    }
    return supervisor;
}

/// 一段"末尾正好贴着 PROT_NONE 页"的内存。
///
/// 把老尺寸的 options 放进这段内存，是"实现不越界读"的最强取证：越过末尾 1 个字节
/// 就是 SIGSEGV——不依赖 sanitizer，普通 Release 构建里同样成立。
class GuardedBytes {
public:
    GuardedBytes() = default;
    GuardedBytes(const GuardedBytes&) = delete;
    GuardedBytes& operator=(const GuardedBytes&) = delete;
    ~GuardedBytes() { Release(); }

    /// 申请 bytes 字节，其中 data() 的后一页被 mprotect(PROT_NONE) 封住。
    /// bytes 必须是 8 的倍数：这样才能同时保证页尾对齐与 8 字节对齐。
    bool Allocate(size_t bytes) {
        const long page = ::sysconf(_SC_PAGESIZE);
        if (page <= 0 || bytes == 0 || bytes % 8 != 0 || bytes > static_cast<size_t>(page)) {
            return false;
        }
        mapping_bytes_ = static_cast<size_t>(page) * 2;
        void* raw = ::mmap(nullptr, mapping_bytes_, PROT_READ | PROT_WRITE,
                           MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (raw == MAP_FAILED) {
            return false;
        }
        mapping_ = static_cast<char*>(raw);
        // 第二页整页不可访问：data() + bytes 之后的任何访问都会立刻崩溃。
        if (::mprotect(mapping_ + page, static_cast<size_t>(page), PROT_NONE) != 0) {
            Release();
            return false;
        }
        data_ = mapping_ + page - bytes;
        std::memset(data_, 0, bytes);
        return true;
    }

    void* data() const { return data_; }

private:
    void Release() {
        if (mapping_ != nullptr) {
            ::munmap(mapping_, mapping_bytes_);
        }
        mapping_ = nullptr;
        mapping_bytes_ = 0;
        data_ = nullptr;
    }

    char* mapping_ = nullptr;
    size_t mapping_bytes_ = 0;
    char* data_ = nullptr;
};

// ---------------------------------------------------------------------------
// 20) destruct_wait_ns = 0（不设上限）→ 析构一定等到动作返回
// ---------------------------------------------------------------------------
void TestSupervisorDestructWaitNoBudget() {
    std::printf("[sup] destruct_wait_ns = 0 -> destroy waits for the action\n");

    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    CHECK_EQ(options.destruct_wait_ns, 100ull * 1000 * 1000);  // init 的默认值
    options.action_timeout_ns = 0;
    options.recovery_hold_ns = 0;
    options.destruct_wait_ns = 0;  // 0 = 不设上限

    SlowActionCtx ctx;
    ctx.sleep_ms = 200;
    keel_supervisor* supervisor = CreateSlowSupervisor(&options, &ctx);
    CHECK(supervisor != nullptr);
    if (supervisor == nullptr) {
        return;
    }
    CHECK(WaitUntilAtLeast(ctx.started, 1));
    CHECK_EQ(ctx.done.load(), 0);  // 动作还卡着

    const auto begin = std::chrono::steady_clock::now();
    keel_supervisor_destroy(supervisor);
    const double elapsed_ms = SinceMs(begin);
    std::printf("  destroy = %.1f ms (action = 200 ms; the 100 ms default would have given up)\n",
                elapsed_ms);
    // done 在动作返回前一刻 +1：它 >= 1 说明析构真的等到了动作收尾，而不是 100 ms
    // 默认预算用尽后返回（那样这里会是 0）。
    CHECK(ctx.done.load() >= 1);
    CHECK(elapsed_ms >= 150.0);
}

// ---------------------------------------------------------------------------
// 21) destruct_wait_ns = 10 ms：卡死动作 → 10 ms 后返回并放弃它
// ---------------------------------------------------------------------------
void TestSupervisorDestructWaitTiny() {
    std::printf("[sup] destruct_wait_ns = 10 ms -> destroy gives up on a stuck action\n");

    keel_supervisor_options options;
    keel_supervisor_options_init(&options);
    options.action_timeout_ns = 0;
    options.recovery_hold_ns = 0;
    options.destruct_wait_ns = 10ull * kNsPerMs;

    SlowActionCtx ctx;
    ctx.sleep_ms = 400;
    keel_supervisor* supervisor = CreateSlowSupervisor(&options, &ctx);
    CHECK(supervisor != nullptr);
    if (supervisor == nullptr) {
        return;
    }
    CHECK(WaitUntilAtLeast(ctx.started, 1));

    const auto begin = std::chrono::steady_clock::now();
    keel_supervisor_destroy(supervisor);
    const double elapsed_ms = SinceMs(begin);
    std::printf("  destroy = %.1f ms (budget 10 ms, action still needs ~400 ms)\n", elapsed_ms);
    CHECK_EQ(ctx.done.load(), 0);  // 预算内没等到：动作被放弃
    CHECK(elapsed_ms >= 5.0);      // 确实等了那 10 ms，不是立刻返回
    CHECK(elapsed_ms <= 300.0);    // 但远没有等动作跑完

    // 被放弃的动作线程还在跑，而且它会写 ctx：必须等它退出再离开本函数。
    ctx.release.store(1);
    CHECK(WaitUntilAtLeast(ctx.done, 1, 3000));
}

// ---------------------------------------------------------------------------
// 22) 老调用方（struct_size = v1 尺寸）：不越界读，用默认 100 ms
// ---------------------------------------------------------------------------
void TestSupervisorOptionsV1Size() {
    std::printf("[sup] struct_size = v1 (old caller) -> default 100 ms, no out-of-bounds read\n");

    const size_t v1_size = offsetof(keel_supervisor_options, destruct_wait_ns);
    std::printf("  sizeof = %llu, v1 struct_size = %llu\n",
                static_cast<unsigned long long>(sizeof(keel_supervisor_options)),
                static_cast<unsigned long long>(v1_size));

    // 老调用方的结构体只有 v1 那么多字节，而且末尾紧贴不可访问页：实现只要读一次
    // destruct_wait_ns（40..48），这个测试就会以 SIGSEGV 挂掉。
    GuardedBytes guarded;
    const bool allocated = guarded.Allocate(v1_size);
    CHECK(allocated);
    if (!allocated) {
        return;
    }
    auto* old = new (guarded.data()) SupervisorOptionsV1{};
    old->struct_size = sizeof(SupervisorOptionsV1);
    old->action_timeout_ns = 0;
    old->recovery_hold_ns = 0;
    old->confirmation_from = KEEL_LEVEL_EMERGENCY;
    old->max_inflight_actions = 1;

    SlowActionCtx ctx;
    ctx.sleep_ms = 800;
    keel_supervisor* supervisor =
        CreateSlowSupervisor(reinterpret_cast<const keel_supervisor_options*>(old), &ctx);
    CHECK(supervisor != nullptr);
    if (supervisor == nullptr) {
        return;
    }
    CHECK(WaitUntilAtLeast(ctx.started, 1));

    const auto begin = std::chrono::steady_clock::now();
    keel_supervisor_destroy(supervisor);
    const double elapsed_ms = SinceMs(begin);
    std::printf("  destroy = %.1f ms (v1 has no destruct_wait_ns -> default 100 ms)\n", elapsed_ms);
    // 三个候选值互相区分得开：默认 100 ms 落在区间里；10 ms 会 < 80；0（不设上限）
    // 会等满 800 ms 的动作。
    CHECK(elapsed_ms >= 80.0);
    CHECK(elapsed_ms <= 500.0);
    CHECK_EQ(ctx.done.load(), 0);
    ctx.release.store(1);
    CHECK(WaitUntilAtLeast(ctx.done, 1, 3000));
}

// ---------------------------------------------------------------------------
// 23) struct_size 的边界：半个字段 / 比已知更大 / 比 v1 更小
// ---------------------------------------------------------------------------
void TestSupervisorOptionsSizeBoundaries() {
    std::printf("[sup] struct_size boundaries: half field / oversized / too small\n");

    const size_t half_size = offsetof(keel_supervisor_options, destruct_wait_ns) + 4;

    // ① 半个字段：struct_size 声明到 44，destruct_wait_ns 的前 4 个字节"在结构体
    // 里"、后 4 个不在。规则是**不看这个字段的一个字节**。这里故意把它填成 0
    // （不设上限）：实现如果错误地用了它，destroy 会等满 800 ms 的动作。
    keel_supervisor_options half;
    keel_supervisor_options_init(&half);
    half.action_timeout_ns = 0;
    half.recovery_hold_ns = 0;
    half.destruct_wait_ns = 0;  // 陷阱值：被采用就会等满 800 ms
    half.struct_size = half_size;

    SlowActionCtx ctx;
    ctx.sleep_ms = 800;
    keel_supervisor* supervisor = CreateSlowSupervisor(&half, &ctx);
    CHECK(supervisor != nullptr);
    if (supervisor != nullptr) {
        CHECK(WaitUntilAtLeast(ctx.started, 1));
        const auto begin = std::chrono::steady_clock::now();
        keel_supervisor_destroy(supervisor);
        const double elapsed_ms = SinceMs(begin);
        std::printf("  half-declared field: destroy = %.1f ms (falls back to 100 ms default)\n",
                    elapsed_ms);
        CHECK(elapsed_ms >= 80.0);
        CHECK(elapsed_ms <= 500.0);
        CHECK_EQ(ctx.done.load(), 0);
        ctx.release.store(1);
        CHECK(WaitUntilAtLeast(ctx.done, 1, 3000));
    }

    // ② 比已知尺寸更大（未来的头文件追加了扩展字段）：只读已知部分、不报错，
    // destruct_wait_ns 照常生效，尾巴上的扩展字段与 struct_size 都不被改写。
    struct WideOptions {
        keel_supervisor_options base;
        uint64_t extension_guard[3];
    };
    const uint64_t kGuard = 0xDEADBEEFCAFEBABEull;
    WideOptions wide{};
    wide.base.struct_size = sizeof(WideOptions);
    wide.base.action_timeout_ns = 0;
    wide.base.recovery_hold_ns = 0;
    wide.base.destruct_wait_ns = 10ull * kNsPerMs;
    wide.extension_guard[0] = kGuard;
    wide.extension_guard[1] = kGuard;
    wide.extension_guard[2] = kGuard;

    SlowActionCtx wide_ctx;
    wide_ctx.sleep_ms = 400;
    supervisor = CreateSlowSupervisor(&wide.base, &wide_ctx);
    CHECK(supervisor != nullptr);
    if (supervisor != nullptr) {
        CHECK(WaitUntilAtLeast(wide_ctx.started, 1));
        const auto begin = std::chrono::steady_clock::now();
        keel_supervisor_destroy(supervisor);
        const double elapsed_ms = SinceMs(begin);
        std::printf("  oversized struct: destroy = %.1f ms (destruct_wait_ns = 10 ms honored)\n",
                    elapsed_ms);
        CHECK(elapsed_ms >= 5.0);
        CHECK(elapsed_ms <= 300.0);
        CHECK_EQ(wide_ctx.done.load(), 0);
        wide_ctx.release.store(1);
        CHECK(WaitUntilAtLeast(wide_ctx.done, 1, 3000));
    }
    CHECK_EQ(wide.base.struct_size, sizeof(WideOptions));  // 不回写 struct_size
    CHECK(wide.extension_guard[0] == kGuard);              // 不碰尾巴
    CHECK(wide.extension_guard[1] == kGuard);
    CHECK(wide.extension_guard[2] == kGuard);
    CHECK_EQ(wide.base.destruct_wait_ns, 10ull * kNsPerMs);  // 只读不改

    // ③ 比 v1 还短：不存在这样的已发布版本 → 明确报错、*out 置 NULL。
    const size_t v1_size = offsetof(keel_supervisor_options, destruct_wait_ns);
    const size_t too_small[] = {0, sizeof(size_t), sizeof(size_t) * 2, v1_size - 8, v1_size - 1};
    const keel_degradation_rule rules[] = {
        {"perception.fatal", KEEL_LEVEL_NORMAL, KEEL_LEVEL_DEGRADED, 0, "slow"},
    };
    for (const size_t size : too_small) {
        keel_supervisor_options bad;
        keel_supervisor_options_init(&bad);
        bad.struct_size = size;
        keel_supervisor* out = reinterpret_cast<keel_supervisor*>(static_cast<uintptr_t>(1));
        CHECK(keel_supervisor_create(rules, 1, &bad, &out) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(out == nullptr);
    }
}

// ---------------------------------------------------------------------------
// 11) 伪造指针值 / 不存在的句柄：所有入口都必须安全返回错误码
// ---------------------------------------------------------------------------
void TestHandleSafety() {
    std::printf("[life] fake handles / repeated destroy\n");

    keel_scheduler* fake_scheduler = reinterpret_cast<keel_scheduler*>(static_cast<uintptr_t>(1));
    keel_watchdog* fake_watchdog = reinterpret_cast<keel_watchdog*>(static_cast<uintptr_t>(1));
    keel_metrics* fake_metrics = reinterpret_cast<keel_metrics*>(static_cast<uintptr_t>(1));

    CHECK(keel_scheduler_stop(fake_scheduler) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_scheduler_start(fake_scheduler) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_scheduler_running(fake_scheduler), KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_scheduler_last_error(fake_scheduler), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_watchdog_check(fake_watchdog) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_watchdog_beat(fake_watchdog, 0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(keel_watchdog_any_fatal(fake_watchdog), KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_metrics_counter_add(fake_metrics, "x", 1) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_metrics_histogram_record(fake_metrics, "x", 1) == KEEL_ERROR_INVALID_HANDLE);

    size_t needed = 0;
    CHECK(keel_metrics_export_json(fake_metrics, nullptr, 0, &needed) == KEEL_ERROR_INVALID_HANDLE);
    CHECK_EQ(needed, 0);

    keel_scheduler_destroy(fake_scheduler);
    keel_watchdog_destroy(fake_watchdog);
    keel_metrics_destroy(fake_metrics);

    // 重复 destroy 与 destroy(NULL) 对三个句柄都必须是空操作。
    keel_scheduler_destroy(nullptr);
    keel_watchdog_destroy(nullptr);
    keel_metrics_destroy(nullptr);

    // 三个 NULL 句柄的 export/beat 等入口
    CHECK(keel_scheduler_get_stats(nullptr, 0, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_metrics_export_json(nullptr, nullptr, 0, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_watchdog_beat(nullptr, 0) == KEEL_ERROR_INVALID_ARGUMENT);
}

}  // namespace

int main() {
    std::printf("keel C ABI runtime (capi_runtime) tests\n");

    TestHandleSafety();
    TestSchedulerBasic();
    TestSchedulerCallbackStop();
    TestSchedulerCallbackThrows();
    TestSchedulerErrors();
    TestSchedulerStatsVersioning();
    TestWatchdogBasic();
    TestWatchdogErrors();
    TestMetrics();
    TestMetricsBufferTooSmall();
    TestMetricsErrors();
    TestMetricsGauge();
    TestMetricsGaugeJsonContract();
    TestMetricsGaugeErrors();
    TestSupervisorBasic();
    TestSupervisorConfirmation();
    TestSupervisorActionFailureAndRetry();
    TestSupervisorActionThrows();
    TestSupervisorErrors();
    TestSupervisorDestructWaitNoBudget();
    TestSupervisorDestructWaitTiny();
    TestSupervisorOptionsV1Size();
    TestSupervisorOptionsSizeBoundaries();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("all capi_runtime tests passed\n");
    }
    return g_failures == 0 ? 0 : 1;
}
