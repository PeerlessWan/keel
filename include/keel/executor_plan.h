// Keel 执行器装配：把部署层的 `ExecutorSpec` 落成 `ScheduleConfig`（header-only）。
//
// 这一层是 deployment.h 与 scheduler.h 之间的**胶水**，它存在的唯一理由是那两个
// 头文件谁都不该 include 谁：
//   - deployment.h 是加载期校验层（离线、纯函数、连 PAL 都不碰），不该为了一个
//     映射函数把 pthread/sched 拖进来；
//   - scheduler.h 是运行期调度层，不该反过来依赖部署层的数据模型（它要能被
//     手写 `ScheduleConfig` 的程序原样使用）。
// 所以映射放在这里：`deploy::ExecutorSpec` → `keel::ScheduleConfig`。
//
// =====================================================================
// 映射表（全表：没有"过不去"的字段了）
// =====================================================================
//
//   ExecutorSpec            ScheduleConfig    说明
//   ----------------------  ----------------  --------------------------------
//   component（键）          name              组件名即统计名
//   （组件 period_ms）        rate_hz           1000 / period_ms
//   cores                   core              见下的选核规则
//   policy                  policy            other / fifo / rr / deadline 一一对应
//   policy=fifo|rr 的 priority priority          sched_priority（1..99）
//   deadline_runtime_ns     deadline_runtime_ns  policy=deadline 的带宽分子（纳秒）
//   deadline_period_ns      deadline_period_ns   policy=deadline 的带宽分母（纳秒）
//   nice                    nice              只有 SCHED_OTHER 有效（见下）
//   stack_kb                stack_kb          写进 pthread_attr_t（创建期）
//   （组件 wcet_us）         budget_ns         wcet_us × 1000；0 = 不限制
//
// 这里曾经有三条 `W_EXECUTOR_UNSUPPORTED`（rr / nice / stack_kb），现在全部落地：
//   - `stack_kb` 由 Scheduler 在 **pthread_create 之前** 写进 pthread_attr_t
//     （pthread_attr_setstacksize），运行期改不了栈，所以必须走创建期；
//   - `policy=rr` 如实映射成 SCHED_RR（时间片语义见 docs/42-sched-attrs.md §3）；
//   - `nice` 由线程入口的 setpriority 落地——内核的 sched_param 只有
//     sched_priority，nice 没有 pthread_attr_t 表达方式。它只在 SCHED_OTHER 下
//     有效，policy=fifo/rr + 非零 nice 是矛盾配置，加载期就报
//     E_EXECUTOR_NICE_CONFLICT（deployment.h）而不是静默丢掉。
//   - `policy: deadline` 是**唯一**运行期落地的策略：runtime/deadline/period 只能
//     通过 sched_setattr(2) 设置（POSIX 的 sched_param 装不下三个参数，实测
//     pthread_attr_setschedpolicy(SCHED_DEADLINE) 与 pthread_setschedparam 都是
//     EINVAL、pthread_attr_setdeadline 不存在）。映射层只负责把两个带宽字段原样
//     搬过去，落地与降级在 scheduler.h / pal。见 docs/42 §11。
//
// 静默丢弃是这套系统最不能接受的行为——一份写着 `stack_kb: 512` 的部署图，如果
// 运行时用的是 8 MiB 默认栈却不告诉任何人，那这行配置就是谎言。现在这层没有
// 需要警告的字段了：能映射的如实映射，映射不了的在 Validate 里就是错误。
//
// `type` 对图线程的影响只有一处：`pool` 的**多条线程轮转绑核**（在
// deploy::BuildExecutorPlan 里完成），到本层时每条组件已经拿到确定的 core。
// 吞吐任务走 `pool.h` 的有界 WorkPool，并且只在部署写了 `type: pool` 时启用
//（`GraphUsesPool`）。`GraphRunner` 与 `LetExecutor` 仍是单线程，相位顺序不变。
//
// 用法：
//
//     deploy::GraphSpec graph = ...;              // YAML 或手写
//     if (deploy::HasError(deploy::Validate(graph))) { ... 拒绝启动 ... }
//     keel::SchedulePlan plan = keel::BuildSchedulePlan(graph, keel::QueryExecutorHost());
//     if (deploy::HasError(plan.diagnostics)) { ... 拒绝启动 ... }
//     keel::Scheduler scheduler(plan.configs);
//     for (size_t i = 0; i < plan.configs.size(); ++i) {
//         scheduler.SetComponent(i, MakeComponent(graph.components[i].name));
//     }
//     scheduler.Run(std::chrono::milliseconds(200));
//     for (const auto& stats : scheduler.stats()) { ... core_actual 是实测绑核结果 ... }

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>  // hardware_concurrency
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
#include <unistd.h>  // geteuid
#endif

#include "keel/deployment.h"
#include "keel/scheduler.h"

namespace keel {

// 调度层（scheduler.h）与部署层（deployment.h）各有一套「栈 / nice / 优先级」常量：
// 前者不能 include 后者（运行期不该依赖加载期数据模型），后者也不能 include 前者。
// 两处必须同值，否则会出现"部署层放行、Start() 拒绝"（或更糟：部署层拒绝、手写
// 配置通过）的双重标准。用 static_assert 在编译期钉住，比测试更早也更难漏。
static_assert(kMinThreadStackKb == deploy::kMinExecutorStackKb,
              "scheduler.h 与 deployment.h 的线程栈下界必须一致");
static_assert(kMaxThreadStackKb == deploy::kMaxExecutorStackKb,
              "scheduler.h 与 deployment.h 的线程栈上界必须一致");
static_assert(kMinNice == deploy::kMinNice, "scheduler.h 与 deployment.h 的 nice 下界必须一致");
static_assert(kMaxNice == deploy::kMaxNice, "scheduler.h 与 deployment.h 的 nice 上界必须一致");
static_assert(kMaxRealtimePriority == deploy::kMaxRealtimePriority,
              "scheduler.h 与 deployment.h 的实时优先级上界必须一致");
static_assert(pal::kNativeSchedDeadline == 6, "SCHED_DEADLINE 的 ABI 数值是 6");
static_assert(pal::kMinDeadlineRuntimeNs == deploy::kMinDeadlineRuntimeNs,
              "pal/rt.h 与 deployment.h 的 DL runtime 下界必须一致");

namespace plan_detail {

/// 读 `/proc/sys/kernel/<name>`（µs 为单位的整数），换算成纳秒。读不到返回 0。
///
/// 只用于 Build 期的一次性探测：不缓存、不打日志、不抛异常。探测失败的正确行为是
/// 「跳过校验」而不是「让部署起不来」——与 `core_count == 0` 同一条约定。
/// 0 = 未知，调用方（`deploy::BuildExecutorPlan`）据此跳过区间检查。
inline uint64_t ReadSysctlNs(const char* name) {
#if defined(__linux__)
    const std::string path = std::string("/proc/sys/kernel/") + name;
    std::FILE* file = std::fopen(path.c_str(), "r");
    if (file == nullptr) {
        return 0;
    }
    unsigned long long value = 0;
    const int fields = std::fscanf(file, "%llu", &value);
    std::fclose(file);
    if (fields != 1) {
        return 0;
    }
    constexpr unsigned long long kMaxNs = 1ull << 62;  // 溢出保护：再大就不是 period 了
    if (value > kMaxNs / 1000ull) {
        return 0;
    }
    return static_cast<uint64_t>(value * 1000ull);  // µs -> ns
#else
    (void)name;
    return 0;  // 非 Linux 没有 /proc/sys/kernel：如实报「未知」，不猜默认值
#endif
}

}  // namespace plan_detail

/// 探测宿主事实：逻辑核数 + 当前进程有没有 CAP_SYS_NICE（root 视为有）。
///
/// 为什么 `core_count` 用 `hardware_concurrency()` 而不是 `sysconf(_SC_NPROCESSORS_ONLN)`
/// 或 `sched_getaffinity`：后者在 cgroup cpuset 限定下更准，但 deployment.h 的
/// `ExecutorHost` 语义是"核号上界"，用**可用核数**判上界会把"绑到 cpuset 之外的核"
/// 判成越界（其实是能跑、只是不在当前允许集合里——Pal 会降级成没绑上）。
/// 这里的目标只是拦住"core 99 在 8 核机器上"这类输入错误，所以取
/// `hardware_concurrency()`（失败返回 0 = 未知，跳过校验）。
///
/// 另外读两个 DL 相关的 sysctl（`sched_deadline_period_{min,max}_us`）：period 的
/// 合法区间是**宿主可调**的，因此它和 core_count 一样属于 Build 期事实，而不是
/// `deploy::Validate` 里可以写死的常量。读不到时填 0 = 未知，Build 期跳过区间校验
/// （与 core_count == 0 的处理一致：探测失败不该让整张图起不来）。
inline deploy::ExecutorHost QueryExecutorHost() {
    deploy::ExecutorHost host;
    host.core_count = static_cast<size_t>(std::thread::hardware_concurrency());
    // period 的上下限：默认 100 µs .. 4 s（内核文档 Documentation/scheduler/
    // sched-deadline.rst）。文件读不到（非 Linux、容器里没挂 /proc）就留 0。
    host.deadline_period_min_ns = plan_detail::ReadSysctlNs("sched_deadline_period_min_us");
    host.deadline_period_max_ns = plan_detail::ReadSysctlNs("sched_deadline_period_max_us");
#if defined(__linux__) || defined(__unix__) || defined(__APPLE__)
    // euid == 0 是"大概率能设 SCHED_FIFO"的判据；精确判定要试一下
    // pthread_setschedparam，而那会真的改当前线程策略——探测不该有副作用。
    // 真正的结果由 Scheduler::stats() 的 priority_applied/priority_error 报告。
    host.privileged = ::geteuid() == 0;
#else
    host.privileged = false;
#endif
    return host;
}

namespace plan_detail {

/// 部署层策略 → 调度层策略。两个枚举刻意独立（deployment.h 是纯数据层，不该
/// 为了复用枚举把 pthread/sched 拖进来），这里就是唯一的转换点。
inline SchedPolicy ToSchedPolicy(deploy::SchedulePolicy policy) {
    switch (policy) {
        case deploy::SchedulePolicy::kOther:
            return SchedPolicy::kOther;
        case deploy::SchedulePolicy::kFifo:
            return SchedPolicy::kFifo;
        case deploy::SchedulePolicy::kRr:
            return SchedPolicy::kRr;
        case deploy::SchedulePolicy::kDeadline:
            return SchedPolicy::kDeadline;
    }
    return SchedPolicy::kOther;
}

/// wcet_us → ScheduleConfig::budget_ns。饱和处理：wcet 是 inf/1e300 时不能
/// 让 `static_cast<uint64_t>` 变成未定义行为（UBSan 会直接 abort）。
inline uint64_t BudgetNs(double wcet_us) {
    if (!(wcet_us > 0.0)) {
        return 0;  // 含 NaN：不假装有预算
    }
    const double ns = wcet_us * 1000.0;
    constexpr double kMaxBudgetNs = 1e15;  // 与 scheduler.h 的 PeriodNs 上限同量级
    if (!(ns < kMaxBudgetNs)) {
        return static_cast<uint64_t>(kMaxBudgetNs);
    }
    return static_cast<uint64_t>(ns);
}

}  // namespace plan_detail

/// 一条 ScheduleBinding → 一条 ScheduleConfig。
///
/// 这是**映射函数本体**，单独拿出来是因为它也是"手写一条配置"的入口：
/// 调用方可以只映射自己关心的那一条，不必把整张图过一遍。
inline ScheduleConfig ToScheduleConfig(const deploy::ScheduleBinding& binding) {
    ScheduleConfig config;
    config.name = binding.component;
    config.rate_hz = binding.rate_hz > 0.0 ? binding.rate_hz : 1000.0;
    config.core = binding.core;
    // 策略如实映射：rr 就是 SCHED_RR，不再被压成 FIFO。other 的 priority 归 0
    // （部署层 E_EXECUTOR_PRIORITY 已经拒绝 other + 非零 priority）。
    config.policy = plan_detail::ToSchedPolicy(binding.policy);
    // other/deadline 的 sched_priority 恒为 0（后者内核根本不接受非零值）。
    config.priority = (binding.policy == deploy::SchedulePolicy::kOther ||
                       binding.policy == deploy::SchedulePolicy::kDeadline)
                          ? 0
                          : binding.priority;
    // DL 的带宽声明如实搬运：只有 deadline 策略下才非零（BuildExecutorPlan 已经把
    // 其它策略的残留字段清零，E_EXECUTOR_DEADLINE_CONFLICT 在 Validate 里拒绝）。
    if (binding.policy == deploy::SchedulePolicy::kDeadline) {
        config.deadline_runtime_ns = binding.deadline_runtime_ns;
        config.deadline_period_ns = binding.deadline_period_ns;
    }
    // nice 与栈如实映射。fifo/rr + 非零 nice 是矛盾配置：加载期由
    // E_EXECUTOR_NICE_CONFLICT 拒绝，Scheduler::Start 的 ScheduleConfigError 也会
    // 再拒一次（手写配置不经部署层）。两条路径同一个判据，不存在"这里悄悄清零"。
    config.nice = binding.nice;
    config.stack_kb = binding.stack_kb;
    config.budget_ns = plan_detail::BudgetNs(binding.wcet_us);
    if (binding.overrun_policy == "report") {
        config.overrun_policy = ScheduleConfig::OverrunPolicy::kReport;
    } else if (binding.overrun_policy == "abort") {
        config.overrun_policy = ScheduleConfig::OverrunPolicy::kAbort;
    } else {
        config.overrun_policy = ScheduleConfig::OverrunPolicy::kCount;
    }
    config.poll_mode = binding.poll_mode;
    config.slot_offset_ns = binding.slot_offset_ns;
    return config;
}

/// 一次执行器装配的完整结果。
struct SchedulePlan {
    /// 与 graph.components 一一对应、同序；可直接交给 `Scheduler(configs)`。
    std::vector<ScheduleConfig> configs;

    /// 同序的绑定（原始部署数据）。`ScheduleConfig` 已经能表达全部调度字段，这里
    /// 保留绑定是为了诊断/审计时能把"这条线程来自哪个执行器"对回去。
    std::vector<deploy::ScheduleBinding> bindings;

    /// Build 期诊断（核号越界、无特权请求 FIFO）。映射期已无"字段不生效"这一类，
    /// 全部字段都有落点（见文件头的映射表）。
    /// 与 `deploy::Validate` 的诊断同构：`deploy::HasError(...)` 为真时必须拒绝启动。
    std::vector<deploy::Diagnostic> diagnostics;
};

/// 一张图的完整装配：Validate 通过之后调用，产出 configs + bindings + 诊断。
///
/// 前置条件：`deploy::Validate(graph)` 没有 error。本函数不重复做静态校验，
/// 只做 Build 期（需要 host）的判定。全部字段都有落点，映射期不再产生诊断——
/// 手写配置的合法性统一由 `ScheduleConfigError`（scheduler.h）判，Start() 会拒绝。
inline SchedulePlan BuildSchedulePlan(const deploy::GraphSpec& graph,
                                      const deploy::ExecutorHost& host) {
    SchedulePlan plan;
    deploy::ExecutorPlan executor_plan = deploy::BuildExecutorPlan(graph, host);
    plan.diagnostics = std::move(executor_plan.diagnostics);

    plan.configs.reserve(executor_plan.bindings.size());
    plan.bindings.reserve(executor_plan.bindings.size());
    for (const deploy::ScheduleBinding& binding : executor_plan.bindings) {
        plan.configs.push_back(ToScheduleConfig(binding));
        plan.bindings.push_back(binding);
    }
    return plan;
}

}  // namespace keel
