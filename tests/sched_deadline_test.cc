// sched_deadline_test.cc —— SCHED_DEADLINE（CBS 带宽）：API 形状、带宽校验、降级、共存。
//
// 这条测试针对的是「不饿死 + 有截止时间」的正确工具：SCHED_DEADLINE。与 fifo/rr
// 不同，DL 的 runtime/deadline/period **没有** pthread/attr 表达方式（见
// docs/42-sched-attrs.md §11 与 include/keel/pal/rt.h 文件头），所以本文件把
// 「为什么只能运行期落地」也当成判决条件来钉：
//
//   [1] API 形状（不需要特权，永远可跑）：
//       - pthread_attr_setschedpolicy(SCHED_DEADLINE) == EINVAL（glibc 只放行
//         OTHER/FIFO/RR/BATCH/IDLE）；
//       - pthread_setschedparam(SCHED_DEADLINE) == EINVAL（同一条 glibc 校验）；
//       - ConfigureThreadAttributes 对 deadline **只写栈**，inheritsched 与
//         schedpolicy 保持默认（不设 EXPLICIT_SCHED，也不把 SCHED_DEADLINE 往
//         attr 里塞）。这三条合起来就是「DL 只能在运行期落地」的证据。
//   [2] 配置校验（两层同一判据）：runtime/period 缺失、runtime > period、
//       runtime < 1024 ns、deadline+priority、deadline+nice、非 deadline 却给了
//       DL 参数——全部在 Start()/Validate 之前被拒。
//   [3] PAL 原语：合法参数 + 无权限 → EPERM（**不是** EINVAL，说明三个参数真的
//       到了内核并被接受）；非法参数 → EINVAL（内核先校验参数、后查权限，所以
//       这条在非 root 上也能判）；非 DL 线程的回读是 false + 出参清 0。
//   [4] Scheduler 端到端：有 CAP_SYS_NICE 时 priority_applied + 回读参数相符 +
//       第一拍就是 SCHED_DEADLINE；没有时降级（priority_applied=false、
//       priority_error=EPERM、回读 0），**但 Start() 成功、线程跑满节拍**。
//       create_error 恒为 0（attr 不带策略，pthread_create 不会 EPERM）。
//   [5] 与 other/fifo 共存：同一张图里三种 policy，各自如实生效或降级，互不影响。
//   [6] 映射与 Build 期校验：ExecutorSpec(deadline) → ScheduleConfig 全字段；
//       宿主 period 区间（E_EXECUTOR_DEADLINE_PERIOD_RANGE）、单核带宽和 > 100%
//       （W_EXECUTOR_DEADLINE_CORE_BW）、无特权的 W_EXECUTOR_FIFO_UNPRIVILEGED。
//
// 三态约定与 sched_attr_test / rt_test 一致：能力不可用（没有 CAP_SYS_NICE）不算
// 失败，打 [skip] 并把「降级必须是完整的」钉住。判据用**实测结果**（EPERM/回读），
// 不用 geteuid——RLIMIT_RTPRIO 对 DL 无效，但 euid 也不是唯一判据。
//
// 退出码 0 表示全部通过。

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "keel/deployment.h"
#include "keel/executor_plan.h"
#include "keel/pal/rt.h"
#include "keel/scheduler.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <unistd.h>

namespace {

using keel::SchedPolicy;
using keel::ScheduleConfig;
using keel::Scheduler;
using keel::deploy::Diagnostic;
using keel::deploy::ExecutorHost;
using keel::deploy::ExecutorSpec;
using keel::deploy::GraphSpec;

int g_checks = 0;
int g_failures = 0;
int g_skips = 0;

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("[FAIL] %s:%d %s\n", __FILE__, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        const long long value_a = static_cast<long long>(a);                                   \
        const long long value_b = static_cast<long long>(b);                                   \
        ++g_checks;                                                                            \
        if (value_a != value_b) {                                                              \
            ++g_failures;                                                                      \
            std::printf("[FAIL] %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        value_a, value_b);                                                     \
        }                                                                                      \
    } while (0)

void Skip(const std::string& why) {
    ++g_skips;
    std::printf("       [skip] %s\n", why.c_str());
}

const char* ErrnoText(int code) {
    return std::strerror(code);
}

const keel::deploy::Diagnostic* FindDiagnostic(const std::vector<Diagnostic>& diagnostics,
                                               const std::string& code) {
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code) {
            return &diagnostic;
        }
    }
    return nullptr;
}

bool HasDiagnostic(const std::vector<Diagnostic>& diagnostics, const std::string& code) {
    return FindDiagnostic(diagnostics, code) != nullptr;
}

bool ExpectDiagnostic(const std::vector<Diagnostic>& diagnostics, const std::string& code,
                      const std::string& needle, int line) {
    ++g_checks;
    const Diagnostic* found = FindDiagnostic(diagnostics, code);
    if (found == nullptr) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 缺少诊断 %s；实际诊断：\n%s", __FILE__, line, code.c_str(),
                    keel::deploy::Format(diagnostics).c_str());
        return false;
    }
    if (!needle.empty() && found->message.find(needle) == std::string::npos) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 诊断 %s 的文案里没有 \"%s\"：%s\n", __FILE__, line, code.c_str(),
                    needle.c_str(), found->message.c_str());
        return false;
    }
    return true;
}

#define EXPECT_DIAGNOSTICS(diagnostics, code, needle) \
    ExpectDiagnostic((diagnostics), (code), (needle), __LINE__)

bool ExpectNoError(const std::vector<Diagnostic>& diagnostics, int line) {
    ++g_checks;
    if (keel::deploy::HasError(diagnostics)) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 期望没有 error 级诊断，实际：\n%s", __FILE__, line,
                    keel::deploy::Format(diagnostics).c_str());
        return false;
    }
    return true;
}

#define EXPECT_NO_ERROR(diagnostics) ExpectNoError((diagnostics), __LINE__)

/// 断言 ScheduleConfigError 的文案里含 needle（非空即拒绝）。
bool ExpectConfigError(const ScheduleConfig& config, const std::string& needle, int line) {
    ++g_checks;
    const std::string error = keel::ScheduleConfigError(config);
    if (error.empty()) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 期望配置被拒（含 \"%s\"），实际通过了\n", __FILE__, line,
                    needle.c_str());
        return false;
    }
    if (error.find(needle) == std::string::npos) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 拒绝原因里没有 \"%s\"：%s\n", __FILE__, line, needle.c_str(),
                    error.c_str());
        return false;
    }
    return true;
}

#define EXPECT_CONFIG_ERROR(config, needle) ExpectConfigError((config), (needle), __LINE__)

/// 当前线程此刻的调度策略（内核里的调度类，DL 也能读出来）。
int CurrentNativePolicy() {
    const int policy = ::sched_getscheduler(0);
    return policy >= 0 ? policy : SCHED_OTHER;
}

/// 一条最小可跑的图：一个组件 + 一个执行器。
GraphSpec MakeGraph(const ExecutorSpec& executor) {
    GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = "points";
    channel.payload_bytes = 64;
    channel.delivery = keel::deploy::Delivery::kLatest;
    graph.channels.push_back(channel);

    keel::deploy::ComponentSpec component;
    component.name = "detector";
    component.process = "p";
    component.period_ms = 1.0;
    component.wcet_us = 200.0;
    component.outputs.push_back("points");
    graph.components.push_back(component);

    ExecutorSpec named = executor;
    named.name = "rt";
    graph.executors.push_back(named);
    graph.component_executor["detector"] = "rt";
    return graph;
}

/// 合法的 DL 执行器（200 µs / 1 ms = 20% 带宽）。
ExecutorSpec DeadlineExecutor(uint64_t runtime_ns = 200000, uint64_t period_ns = 1000000) {
    ExecutorSpec executor;
    executor.type = "thread";
    executor.cores.push_back(2);
    executor.policy = "deadline";
    executor.deadline_runtime_ns = runtime_ns;
    executor.deadline_period_ns = period_ns;
    return executor;
}

/// 合法的一条 DL ScheduleConfig。
ScheduleConfig DeadlineConfig(const char* name, uint64_t runtime_ns = 200000,
                              uint64_t period_ns = 1000000) {
    ScheduleConfig config;
    config.name = name;
    config.rate_hz = 1000.0;
    config.policy = SchedPolicy::kDeadline;
    config.deadline_runtime_ns = runtime_ns;
    config.deadline_period_ns = period_ns;
    return config;
}

/// 探测进程能不能真的设 DL：在**独立线程**里试一次，不污染 main 的调度状态。
///
/// 用实测而不是 geteuid：真正决定成败的是 CAP_SYS_NICE（RLIMIT_RTPRIO 对 DL 无效），
/// 而容器/权限模型下 geteuid 不是可靠判据。成功的线程退出前会一直是 DL——这没关系，
/// 它随即结束。
struct Capability {
    bool applied = false;
    int error = 0;
    uint64_t runtime_ns = 0;
    uint64_t period_ns = 0;
};

Capability ProbeCapability() {
    Capability out;
    std::thread probe([&out] {
        int error = 0;
        if (!keel::pal::SetCurrentThreadDeadline(200000, 1000000, &error)) {
            out.error = error;
            return;
        }
        uint64_t runtime_ns = 0;
        uint64_t period_ns = 0;
        int query_error = 0;
        if (!keel::pal::QueryCurrentThreadDeadline(&runtime_ns, &period_ns, &query_error)) {
            out.error = query_error != 0 ? query_error : EINVAL;
            return;
        }
        out.runtime_ns = runtime_ns;
        out.period_ns = period_ns;
        out.applied = runtime_ns == 200000u && period_ns == 1000000u;
        out.error = out.applied ? 0 : EINVAL;
    });
    probe.join();
    return out;
}

/// 第一拍就把调度状态记下来：DL 的证据必须是「入口即正确」。
class FirstTickProbe : public keel::Component {
public:
    bool Step() override {
        if (calls.fetch_add(1, std::memory_order_acq_rel) == 0) {
            first_policy.store(CurrentNativePolicy(), std::memory_order_release);
            uint64_t runtime_ns = 0;
            uint64_t period_ns = 0;
            int error = 0;
            const bool is_deadline =
                keel::pal::QueryCurrentThreadDeadline(&runtime_ns, &period_ns, &error);
            first_is_deadline.store(is_deadline, std::memory_order_release);
            first_deadline_runtime_ns.store(runtime_ns, std::memory_order_release);
            first_deadline_period_ns.store(period_ns, std::memory_order_release);
            probed.store(true, std::memory_order_release);
        }
        return true;
    }

    std::atomic<int> calls{0};
    std::atomic<int> first_policy{-1};
    std::atomic<bool> first_is_deadline{false};
    std::atomic<uint64_t> first_deadline_runtime_ns{0};
    std::atomic<uint64_t> first_deadline_period_ns{0};
    std::atomic<bool> probed{false};
};

// ---------------------------------------------------------------- 1. API 形状

void TestApiShape() {
    std::printf("[1] API 形状：DL 没有 pthread/attr 路径（不需要特权）\n");
    CHECK_EQ(keel::pal::kNativeSchedDeadline, 6);
#if defined(SCHED_DEADLINE)
    CHECK_EQ(keel::pal::kNativeSchedDeadline, SCHED_DEADLINE);
#endif

    // 1a. pthread_attr_setschedpolicy 不接受 SCHED_DEADLINE（glibc 的白名单只有
    //     OTHER/FIFO/RR/BATCH/IDLE）。这就是「创建期放不进去」的第一条证据。
    pthread_attr_t attr;
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(::pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED), 0);
    const int attr_policy_rc = ::pthread_attr_setschedpolicy(&attr, SCHED_DEADLINE);
    std::printf("       pthread_attr_setschedpolicy(SCHED_DEADLINE) = %d (%s)\n", attr_policy_rc,
                ErrnoText(attr_policy_rc));
    CHECK_EQ(attr_policy_rc, EINVAL);
    ::pthread_attr_destroy(&attr);

    // 1b. pthread_setschedparam 同样不放行：它只带 sched_priority，装不下三个参数。
    sched_param param{};
    param.sched_priority = 0;
    const int setsched_rc = ::pthread_setschedparam(::pthread_self(), SCHED_DEADLINE, &param);
    std::printf("       pthread_setschedparam(SCHED_DEADLINE)        = %d (%s)\n", setsched_rc,
                ErrnoText(setsched_rc));
    CHECK_EQ(setsched_rc, EINVAL);

    // 1c. ConfigureThreadAttributes 对 deadline 只写栈：调度字段一个都不碰。
    ScheduleConfig config = DeadlineConfig("attr_probe");
    config.stack_kb = 256;
    CHECK(keel::ScheduleConfigError(config).empty());
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(keel::ConfigureThreadAttributes(config, &attr), 0);
    size_t stack_bytes = 0;
    CHECK_EQ(::pthread_attr_getstacksize(&attr, &stack_bytes), 0);
    CHECK_EQ(stack_bytes, 256u * 1024u);
    int inheritsched = -1;
    CHECK_EQ(::pthread_attr_getinheritsched(&attr, &inheritsched), 0);
    CHECK_EQ(inheritsched, PTHREAD_INHERIT_SCHED);  // 不设 EXPLICIT_SCHED
    int policy = -1;
    CHECK_EQ(::pthread_attr_getschedpolicy(&attr, &policy), 0);
    CHECK_EQ(policy, SCHED_OTHER);  // attr 里没有 SCHED_DEADLINE
    ::pthread_attr_destroy(&attr);
    std::printf(
        "       ConfigureThreadAttributes(deadline)：栈 256 KiB 照设，"
        "inheritsched=INHERIT，policy=SCHED_OTHER\n");

    // 1d. 文本形式与部署层解析是对齐的（诊断里写的就是这三个词）。
    CHECK(std::string(keel::SchedPolicyName(SchedPolicy::kDeadline)) == "deadline");
    CHECK(std::string(keel::deploy::PolicyName(keel::deploy::SchedulePolicy::kDeadline)) ==
          "deadline");
    keel::deploy::SchedulePolicy parsed = keel::deploy::SchedulePolicy::kOther;
    CHECK(keel::deploy::ParsePolicy("deadline", &parsed));
    CHECK(parsed == keel::deploy::SchedulePolicy::kDeadline);
    CHECK(keel::deploy::IsRealtimePolicy("deadline"));  // 需要 CAP_SYS_NICE、不看 nice
}

// ---------------------------------------------------------------- 2. 配置校验

void TestConfigValidation() {
    std::printf("[2] 配置校验：带宽/优先级的两层同一判据\n");

    // 合法基线：1024 ns 的下界必须正好被接受（内核实测边界）。
    CHECK(keel::ScheduleConfigError(DeadlineConfig("ok")).empty());
    CHECK(keel::ScheduleConfigError(DeadlineConfig("min_runtime", 1024, 1000000)).empty());
    CHECK(keel::ScheduleConfigError(DeadlineConfig("full_bw", 1000000, 1000000)).empty());

    EXPECT_CONFIG_ERROR(DeadlineConfig("no_runtime", 0, 1000000), "deadline_runtime_ns");
    EXPECT_CONFIG_ERROR(DeadlineConfig("no_period", 200000, 0), "deadline_period_ns");
    EXPECT_CONFIG_ERROR(DeadlineConfig("runtime_gt_period", 2000000, 1000000),
                        "大于 deadline_period_ns");
    EXPECT_CONFIG_ERROR(DeadlineConfig("runtime_too_small", 1023, 1000000), "低于内核下限");

    ScheduleConfig with_priority = DeadlineConfig("with_priority");
    with_priority.priority = 80;
    EXPECT_CONFIG_ERROR(with_priority, "sched_priority 必须为 0");

    ScheduleConfig with_nice = DeadlineConfig("with_nice");
    with_nice.nice = -5;
    EXPECT_CONFIG_ERROR(with_nice, "nice");

    // 非 deadline 策略却声明了 DL 字段：与「fifo + nice」同一条约定，判错。
    ScheduleConfig fifo_with_deadline = DeadlineConfig("fifo_with_deadline");
    fifo_with_deadline.policy = SchedPolicy::kFifo;
    fifo_with_deadline.priority = 40;
    EXPECT_CONFIG_ERROR(fifo_with_deadline, "只对 SCHED_DEADLINE 有效");

    // Start() 对非法配置返回 false，且不留下半启动的线程组。
    Scheduler scheduler({DeadlineConfig("bad", 2000000, 1000000)});
    CHECK(scheduler.SetComponent(0, std::make_unique<FirstTickProbe>()));
    CHECK(!scheduler.Start());
    CHECK(!scheduler.running());
    CHECK(!scheduler.start_error().empty());
    CHECK(scheduler.stats().at(0).steps == 0u);
    std::printf("       Start 拒绝原因：%s\n", scheduler.start_error().c_str());

    // 部署层：合法的那一条不能被拒（细节见 [6]）。
    EXPECT_NO_ERROR(keel::deploy::Validate(MakeGraph(DeadlineExecutor())));
}

// ---------------------------------------------------------------- 3. PAL 原语

void TestPalPrimitive() {
    std::printf("[3] PAL 原语：sched_setattr 的参数校验 vs 权限校验\n");

    // 3a. 参数合法 + 没有 CAP_SYS_NICE → EPERM（**不是** EINVAL）。这条区分很关键：
    //     EINVAL 说明内核在参数校验阶段就拒了（我们传错了）；EPERM 说明参数被接受、
    //     只差权限。非特权的 CI 上这是「三个参数确实传到了内核」的最强证据。
    int error = 0;
    const bool applied = keel::pal::SetCurrentThreadDeadline(200000, 1000000, &error);
    std::printf("       SetCurrentThreadDeadline(200us/1ms) -> %s errno=%d(%s)\n",
                applied ? "成功" : "失败", error, ErrnoText(error));
    if (applied) {
        // 有 CAP_SYS_NICE：回读必须逐位相符（applied 的判据是实测，不是返回值）。
        uint64_t runtime_ns = 0;
        uint64_t period_ns = 0;
        int query_error = -1;
        CHECK(keel::pal::QueryCurrentThreadDeadline(&runtime_ns, &period_ns, &query_error));
        CHECK_EQ(query_error, 0);
        CHECK_EQ(runtime_ns, 200000u);
        CHECK_EQ(period_ns, 1000000u);
        CHECK_EQ(CurrentNativePolicy(), SCHED_DEADLINE);
        // 把 main 线程还原成 SCHED_OTHER，避免影响后面的用例。
        sched_param param{};
        CHECK_EQ(::pthread_setschedparam(::pthread_self(), SCHED_OTHER, &param), 0);
        CHECK_EQ(CurrentNativePolicy(), SCHED_OTHER);
        std::printf("       main 线程已还原为 SCHED_OTHER\n");
    } else {
        CHECK_EQ(error, EPERM);
        Skip("当前进程没有 CAP_SYS_NICE：DL 的 EPERM 是设计内的降级路径（见 pal/rt.h）");
    }

    // 3b. 参数非法：内核先校验参数、后查权限，所以非 root 也能判 EINVAL。
    error = 0;
    CHECK(!keel::pal::SetCurrentThreadDeadline(2000000, 1000000, &error));
    CHECK_EQ(error, EINVAL);
    error = 0;
    CHECK(!keel::pal::SetCurrentThreadDeadline(1023, 1000000, &error));
    CHECK_EQ(error, EINVAL);
    error = 0;
    CHECK(!keel::pal::SetCurrentThreadDeadline(200000, 0, &error));
    CHECK_EQ(error, EINVAL);
    std::printf("       runtime>period / runtime=1023 / period=0 -> EINVAL（与权限无关）\n");

    // 3c. 非 DL 线程的回读：false + 出参清 0，且「不是 DL」不算错误。
    uint64_t runtime_ns = 123;
    uint64_t period_ns = 456;
    int query_error = -1;
    CHECK(!keel::pal::QueryCurrentThreadDeadline(&runtime_ns, &period_ns, &query_error));
    CHECK_EQ(runtime_ns, 0u);
    CHECK_EQ(period_ns, 0u);
    CHECK_EQ(query_error, 0);
}

// ---------------------------------------------------------------- 4. 端到端

void TestSchedulerDeadline(const Capability& capability) {
    std::printf("[4] Scheduler 端到端：policy=deadline（%s）\n",
                capability.applied ? "有 CAP_SYS_NICE -> 应生效" : "无 CAP_SYS_NICE -> 应降级");

    ScheduleConfig config = DeadlineConfig("dl_1k", 200000, 1000000);
    config.stack_kb = 256;

    Scheduler scheduler({config});
    auto component = std::make_unique<FirstTickProbe>();
    FirstTickProbe* probe = component.get();
    CHECK(scheduler.SetComponent(0, std::move(component)));
    CHECK(scheduler.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    const std::vector<Scheduler::Stats> stats = scheduler.stats();
    scheduler.Stop();

    CHECK_EQ(stats.size(), 1u);
    if (stats.size() != 1u) {
        return;
    }
    const Scheduler::Stats& slot = stats[0];
    std::printf(
        "       steps=%llu create_error=%d priority_at_create=%d priority_applied=%d "
        "priority_error=%d 回读=%llu/%llu ns 第一拍policy=%d\n",
        static_cast<unsigned long long>(slot.steps), slot.create_error,
        static_cast<int>(slot.priority_at_create), static_cast<int>(slot.priority_applied),
        slot.priority_error, static_cast<unsigned long long>(slot.deadline_runtime_ns),
        static_cast<unsigned long long>(slot.deadline_period_ns),
        probe->first_policy.load(std::memory_order_acquire));

    CHECK(probe->probed.load(std::memory_order_acquire));
    CHECK(slot.steps > 0u);
    // attr 里不带调度策略：pthread_create 永远不会因权限返回 EPERM。
    CHECK_EQ(slot.create_error, 0);
    // DL 没有创建期路径：这一位必须诚实为 false（否则就是在谎称「创建期生效」）。
    CHECK(!slot.priority_at_create);

    if (capability.applied) {
        CHECK(slot.priority_applied);
        CHECK_EQ(slot.priority_error, 0);
        CHECK_EQ(slot.deadline_runtime_ns, 200000u);
        CHECK_EQ(slot.deadline_period_ns, 1000000u);
        CHECK_EQ(probe->first_policy.load(std::memory_order_acquire), SCHED_DEADLINE);
        CHECK(probe->first_is_deadline.load(std::memory_order_acquire));
        CHECK_EQ(probe->first_deadline_runtime_ns.load(std::memory_order_acquire), 200000u);
        CHECK_EQ(probe->first_deadline_period_ns.load(std::memory_order_acquire), 1000000u);
    } else if (capability.error == EPERM) {
        // 降级必须是**完整**的：不进 DL、不谎报 applied、回读是 0、第一拍仍是 OTHER。
        CHECK(!slot.priority_applied);
        CHECK_EQ(slot.priority_error, EPERM);
        CHECK_EQ(slot.deadline_runtime_ns, 0u);
        CHECK_EQ(slot.deadline_period_ns, 0u);
        CHECK_EQ(probe->first_policy.load(std::memory_order_acquire), SCHED_OTHER);
        CHECK(!probe->first_is_deadline.load(std::memory_order_acquire));
        Skip("非 root：DL 的 EPERM 走了降级路径（Start 成功、线程跑满、回读 0）");
    } else {
        Skip("DL 不可用（errno=" + std::to_string(capability.error) +
             "，可能内核没开 CONFIG_SCHED_DEADLINE）：降级语义不判");
    }
}

// ---------------------------------------------------------------- 5. 三种 policy 共存

void TestMixedPolicies(const Capability& capability) {
    std::printf("[5] 共存：other(nice) / fifo / deadline 在同一张图里各走各的\n");

    ScheduleConfig plain;
    plain.name = "plain_cfs";
    plain.rate_hz = 1000.0;
    plain.nice = 5;

    ScheduleConfig fifo;
    fifo.name = "fifo_rt";
    fifo.rate_hz = 1000.0;
    fifo.policy = SchedPolicy::kFifo;
    fifo.priority = 40;

    ScheduleConfig deadline = DeadlineConfig("deadline_rt", 250000, 1000000);

    std::vector<ScheduleConfig> configs;
    configs.push_back(plain);
    configs.push_back(fifo);
    configs.push_back(deadline);

    Scheduler scheduler(configs);
    std::vector<FirstTickProbe*> probes;
    for (size_t i = 0; i < configs.size(); ++i) {
        auto component = std::make_unique<FirstTickProbe>();
        probes.push_back(component.get());
        CHECK(scheduler.SetComponent(i, std::move(component)));
    }
    CHECK(scheduler.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(120));
    const std::vector<Scheduler::Stats> stats = scheduler.stats();
    scheduler.Stop();

    CHECK_EQ(stats.size(), 3u);
    if (stats.size() != 3u) {
        return;
    }
    for (size_t i = 0; i < stats.size(); ++i) {
        std::printf(
            "       %-11s steps=%-4llu applied=%d error=%-2d nice_applied=%d DL=%llu/%llu\n",
            configs[i].name.c_str(), static_cast<unsigned long long>(stats[i].steps),
            static_cast<int>(stats[i].priority_applied), stats[i].priority_error,
            static_cast<int>(stats[i].nice_applied),
            static_cast<unsigned long long>(stats[i].deadline_runtime_ns),
            static_cast<unsigned long long>(stats[i].deadline_period_ns));
        CHECK(stats[i].name == configs[i].name);
        CHECK(stats[i].steps > 0u);  // 三条都真的在跑：一个降级不拖累别人
    }

    // other：不请求实时策略 → priority_applied 必须是 false 而不是「碰巧 true」。
    CHECK(!stats[0].priority_applied);
    CHECK_EQ(stats[0].priority_error, 0);
    // nice=5（调大 = 降优先级）非特权也能成功。
    CHECK(stats[0].nice_applied);
    CHECK_EQ(stats[0].nice_error, 0);
    CHECK_EQ(stats[0].deadline_runtime_ns, 0u);

    // fifo：有 CAP_SYS_NICE 才生效；没有则 EPERM 降级。
    if (capability.applied) {
        CHECK(stats[1].priority_applied);
        CHECK_EQ(stats[1].priority_error, 0);
        CHECK_EQ(probes[1]->first_policy.load(std::memory_order_acquire), SCHED_FIFO);
    } else {
        CHECK(!stats[1].priority_applied);
        CHECK_EQ(stats[1].priority_error, EPERM);
        CHECK_EQ(probes[1]->first_policy.load(std::memory_order_acquire), SCHED_OTHER);
    }

    // deadline：与 fifo 各自独立，判据只看自己的回读。
    if (capability.applied) {
        CHECK(stats[2].priority_applied);
        CHECK_EQ(stats[2].deadline_runtime_ns, 250000u);
        CHECK_EQ(stats[2].deadline_period_ns, 1000000u);
        CHECK_EQ(probes[2]->first_policy.load(std::memory_order_acquire), SCHED_DEADLINE);
    } else {
        CHECK(!stats[2].priority_applied);
        CHECK_EQ(stats[2].priority_error, EPERM);
        CHECK_EQ(stats[2].deadline_runtime_ns, 0u);
    }

    // PrintStats 的列没有为 DL 改过（既有日志解析不受影响），跑一次不崩。
    scheduler.PrintStats();
}

// ---------------------------------------------------------------- 6. 映射与 Build 期

void TestPlanMapping(const Capability& capability) {
    std::printf("[6] 映射与 Build 期：deadline 字段落地 + 宿主相关校验\n");

    // 6a. 合法图：deadline 执行器 → ScheduleConfig 全字段。
    GraphSpec graph = MakeGraph(DeadlineExecutor());
    EXPECT_NO_ERROR(keel::deploy::Validate(graph));

    ExecutorHost host;
    host.core_count = 8;
    host.privileged = capability.applied;
    host.deadline_period_min_ns = 100000;      // 默认 100 µs
    host.deadline_period_max_ns = 4000000000;  // 默认 4 s

    const keel::SchedulePlan plan = keel::BuildSchedulePlan(graph, host);
    EXPECT_NO_ERROR(plan.diagnostics);
    CHECK(!HasDiagnostic(plan.diagnostics, "W_EXECUTOR_UNSUPPORTED"));
    CHECK_EQ(plan.configs.size(), 1u);
    if (plan.configs.size() == 1u) {
        const ScheduleConfig& config = plan.configs[0];
        std::printf("       detector -> policy=%s priority=%d DL=%llu/%llu core=%d\n",
                    keel::SchedPolicyName(config.policy), config.priority,
                    static_cast<unsigned long long>(config.deadline_runtime_ns),
                    static_cast<unsigned long long>(config.deadline_period_ns), config.core);
        CHECK(config.policy == SchedPolicy::kDeadline);
        CHECK_EQ(config.priority, 0);
        CHECK_EQ(config.deadline_runtime_ns, 200000u);
        CHECK_EQ(config.deadline_period_ns, 1000000u);
        CHECK_EQ(config.core, 2);
        CHECK(config.nice == 0);
        // 映射产物必须自己合法（能直接交给 Scheduler）。
        CHECK(keel::ScheduleConfigError(config).empty());
    }
    if (!capability.applied) {
        EXPECT_DIAGNOSTICS(plan.diagnostics, "W_EXECUTOR_FIFO_UNPRIVILEGED", "CAP_SYS_NICE");
        // 警告里要点明 DL 的额外限制：RLIMIT_RTPRIO 对它无效。
        EXPECT_DIAGNOSTICS(plan.diagnostics, "W_EXECUTOR_FIFO_UNPRIVILEGED", "RLIMIT_RTPRIO");
    }

    // 6b. 部署层校验：四种失败形状 + 两种「写了却不生效」。
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(MakeGraph(DeadlineExecutor(0, 1000000))),
                       "E_EXECUTOR_DEADLINE", "deadline_runtime_ns");
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(MakeGraph(DeadlineExecutor(2000000, 1000000))),
                       "E_EXECUTOR_DEADLINE", "大于 deadline_period_ns");
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(MakeGraph(DeadlineExecutor(1023, 1000000))),
                       "E_EXECUTOR_DEADLINE", "低于内核下限");
    ExecutorSpec deadline_with_priority = DeadlineExecutor();
    deadline_with_priority.priority = 80;
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(MakeGraph(deadline_with_priority)),
                       "E_EXECUTOR_PRIORITY", "deadline");
    ExecutorSpec deadline_with_nice = DeadlineExecutor();
    deadline_with_nice.nice = -5;
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(MakeGraph(deadline_with_nice)),
                       "E_EXECUTOR_NICE_CONFLICT", "deadline");

    ExecutorSpec fifo = DeadlineExecutor();
    fifo.policy = "fifo";
    fifo.priority = 40;
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(MakeGraph(fifo)), "E_EXECUTOR_DEADLINE_CONFLICT",
                       "只对 policy=deadline");

    // 6c. Build 期：period 超出宿主区间 → error（这是宿主可调的 sysctl，只能在
    //     Build 期判）。
    ExecutorHost narrow;
    narrow.core_count = 8;
    narrow.privileged = true;
    narrow.deadline_period_min_ns = 200000;
    narrow.deadline_period_max_ns = 500000;
    EXPECT_DIAGNOSTICS(
        keel::deploy::BuildExecutorPlan(MakeGraph(DeadlineExecutor()), narrow).diagnostics,
        "E_EXECUTOR_DEADLINE_PERIOD_RANGE", "sched_setattr 会返回 EINVAL");

    // 6d. Build 期：同一颗核上的 DL 带宽之和 > 100% → 警告（内核会准入，但保证不成立）。
    {
        GraphSpec two = MakeGraph(DeadlineExecutor(600000, 1000000));
        // 第二个组件的输出去另一条通道：同一条 latest 通道两个发布者会被
        // E_MULTI_PUBLISHER 拒绝（数据面是单写者环），那与 DL 无关。
        keel::deploy::ChannelSpec command;
        command.name = "command";
        command.payload_bytes = 64;
        command.delivery = keel::deploy::Delivery::kLatest;
        two.channels.push_back(command);
        keel::deploy::ComponentSpec second;
        second.name = "controller";
        second.process = "p";
        second.period_ms = 1.0;
        second.wcet_us = 600.0;
        second.outputs.push_back("command");
        two.components.push_back(second);
        // 第二个组件复用同一个执行器 → 同一颗核、同样的带宽 → 120%。
        two.component_executor["controller"] = "rt";
        EXPECT_NO_ERROR(keel::deploy::Validate(two));
        const keel::deploy::ExecutorPlan built = keel::deploy::BuildExecutorPlan(two, host);
        EXPECT_NO_ERROR(built.diagnostics);
        EXPECT_DIAGNOSTICS(built.diagnostics, "W_EXECUTOR_DEADLINE_CORE_BW", "超过 100%");
        // 带宽和 <= 100% 时不该报警（同一张图，runtime 减半）。
        two.executors[0].deadline_runtime_ns = 400000;
        const keel::deploy::ExecutorPlan lighter = keel::deploy::BuildExecutorPlan(two, host);
        CHECK(!HasDiagnostic(lighter.diagnostics, "W_EXECUTOR_DEADLINE_CORE_BW"));
    }

    // 6e. 宿主的真实 sysctl：QueryExecutorHost 必须读出来（读不到时跳过，不猜）。
    const ExecutorHost real = keel::QueryExecutorHost();
    std::printf(
        "       QueryExecutorHost: core_count=%zu privileged=%d DL period=[%llu, %llu] ns\n",
        real.core_count, static_cast<int>(real.privileged),
        static_cast<unsigned long long>(real.deadline_period_min_ns),
        static_cast<unsigned long long>(real.deadline_period_max_ns));
    if (real.deadline_period_min_ns > 0 && real.deadline_period_max_ns > 0) {
        CHECK(real.deadline_period_max_ns > real.deadline_period_min_ns);
        CHECK_EQ(real.deadline_period_min_ns % 1000u, 0u);  // µs -> ns 换算不能有余数
        CHECK_EQ(real.deadline_period_max_ns % 1000u, 0u);
    } else {
        Skip("读不到 /proc/sys/kernel/sched_deadline_period_*：Build 期跳过 period 区间校验");
    }
}

void Run(const char* name, const std::function<void()>& test) {
    const int before = g_failures;
    test();
    std::printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
}

}  // namespace

int main() {
    std::printf("== Keel SCHED_DEADLINE（CBS 带宽）测试 ==\n");
    std::printf("   euid=%d 逻辑核=%u\n", static_cast<int>(::geteuid()),
                std::thread::hardware_concurrency());

    const Capability capability = ProbeCapability();
    std::printf("   DL 能力探测：%s errno=%d(%s) 回读=%llu/%llu ns\n",
                capability.applied ? "可用（有 CAP_SYS_NICE）" : "不可用（会降级）",
                capability.error, ErrnoText(capability.error),
                static_cast<unsigned long long>(capability.runtime_ns),
                static_cast<unsigned long long>(capability.period_ns));

    Run("API 形状：DL 没有 pthread/attr 路径", TestApiShape);
    Run("配置校验：带宽/优先级两层同一判据", TestConfigValidation);
    Run("PAL 原语：sched_setattr 的参数 vs 权限", TestPalPrimitive);
    Run("端到端：deadline 生效或完整降级", [&] { TestSchedulerDeadline(capability); });
    Run("共存：other / fifo / deadline", [&] { TestMixedPolicies(capability); });
    Run("映射与 Build 期校验", [&] { TestPlanMapping(capability); });

    std::printf("\n检查 %d 项，失败 %d 项，跳过 %d 项\n", g_checks, g_failures, g_skips);
    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
