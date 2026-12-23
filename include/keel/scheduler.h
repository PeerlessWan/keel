// Keel 多线程调度器：每个组件独占一个线程、固定节拍、尽力绑核。
//
// executor.h 里的 Executor 是单线程的：所有组件按顺序串在一个线程上，
// 确定性好，但并行度为零。本文件是它的多线程版本：
//   - 每个 ScheduleConfig 对应一个线程，各按自己的 rate 驱动 Step()
//   - 节拍按**绝对**周期点推进（next_ns += period，而不是"步进耗时 + 周期"）。
//     周期不大于 1 ms 时，线程用 PhaseLock：把本线程的 timer_slack 设为 1 ns，
//     睡到截止前再自旋，退出时恢复 slack。默认 slack 50 µs 会把 10 kHz 的
//     节拍抖到几十微秒。更长的周期仍用 clock_nanosleep，按 1 ms 分片，只为让
//     Stop() 能在毫秒级延迟内打断；分片对齐同一个绝对截止时刻，不累积漂移。
//   - **线程的调度属性在创建之前定好**：栈大小、PTHREAD_EXPLICIT_SCHED、策略
//     （SCHED_FIFO / SCHED_RR）与 sched_priority 全部写进 pthread_attr_t，再
//     pthread_create（见 ConfigureThreadAttributes）。不是"线程跑起来之后再改"：
//     后者有一段窗口在默认策略/默认栈上执行，而且 `pthread_setschedparam` 本身
//     不是原子的（docs/03-runtime.md §4.1 的创建期清单要求的就是这一条）。
//     nice 没有 pthread_attr_t 表达方式（sched_param 只有 sched_priority），
//     只能在**线程入口第一件事** setpriority()，同样早于第一次 Step()。
//
//     **SCHED_DEADLINE 是这条原则的唯一例外，而且不是选择**：DL 的三个带宽参数
//     （runtime/deadline/period）只存在于 sched_setattr(2) 的 sched_attr 里，
//     而 POSIX 的 sched_param 只有一个 sched_priority。实测（x86-64 / glibc 2.39 /
//     内核 7.0）：pthread_attr_setdeadline **不存在**（libc 里没有这个符号、
//     <pthread.h> 里没有声明），pthread_attr_setschedpolicy(SCHED_DEADLINE) 与
//     pthread_setschedparam(SCHED_DEADLINE) 都是 EINVAL。所以 DL 只能在**线程入口**
//     用 sched_setattr 落地；它仍然是线程做的第一件事（早于绑核之外的任何用户
//     代码，更早于第一次 Step()）。代价见 docs/66-sched-attrs.md §11：DL 线程出生
//     时是 SCHED_OTHER，`priority_at_create` 恒为 false、`create_error` 恒为 0
//     （attr 里不带策略，pthread_create 不会 EPERM），降级的证据改由
//     `priority_error`（EPERM / EBUSY）与 `deadline_*` 回读给出。
//   - **创建期属性失败不致命**：非特权进程里 attr 带 SCHED_FIFO/SCHED_RR 会让
//     pthread_create 直接返回 EPERM（不是"建好之后再 set 失败"）。Start() 的处理
//     是保留栈属性、丢掉调度属性重建线程，把 EPERM 记进 stats().create_error，
//     线程照常以 SCHED_OTHER 跑（priority_applied=false）。绝不把"没有
//     CAP_SYS_NICE"升级成启动失败——这是 pal/rt.h 文件头的同一条约定。
//     DL 的 EPERM/EBUSY 发生在入口期的 sched_setattr，不是 pthread_create；
//     降级语义完全相同（记 priority_error、priority_applied=false、线程照跑）。
//   - 绑核（sched_setaffinity）与优先级在**线程入口**尽力而为：容器/cgroup 的
//     cpuset 会让绑核返回 EINVAL，非 root 没有 CAP_SYS_NICE 会让 SCHED_FIFO
//     返回 EPERM。失败只记录 core_actual = -1 / priority_applied = false（以及
//     errno），不算错误。
//   - 每个线程只写自己的 Slot（原子字段），stats() 在运行中也能安全取快照
//
// SCHED_RR 与 SCHED_FIFO 的差别只有一条：RR 有时间片，FIFO 没有。RR 每
// sched_rr_timeslice_ms（默认 100 ms，`/proc/sys/kernel/sched_rr_timeslice_ms`）
// 在**同优先级**的线程之间轮转，FIFO 一直跑到阻塞或被更高优先级抢占。1 kHz
// 控制环每个周期只占几百 µs 就主动睡眠，时间片轮转几乎不会触发；真正需要 RR 的
// 是"同优先级、可能长时间不让出 CPU"的 RT 线程。建议（详见 docs/66-sched-attrs.md
// §3）：控制环用 FIFO + 每优先级一条线程 + 独占核；RR 保留是为了如实表达既有
// 部署声明，不是因为它在 1 kHz 环上有优势。
//
// SCHED_DEADLINE 才是"既不饿死、又有截止时间"的正确工具：内核按 CBS（constant
// bandwidth server）保证每个实体拿到 runtime/period 比例的 CPU，超了会被推到下一个
// 周期而不是把别人饿死。适用面与代价见 docs/66 §11（结论：1 kHz 周期环只有在
// "多个环路共用一核、需要带宽隔离"时才真正需要它；已经独占核 + FIFO 的回路换 DL
// 不会更快）。本仓库支持的形状是**隐式 deadline（deadline = period）、每线程一个
// DL 实体**；不支持 deadline < period、GRUB、以及加载期的带宽总和推导（分母是
// root domain 的 0.95 × CPU 数，还含会话外实体，见 §11.3）。
//
// nice 只对 SCHED_OTHER 有意义：实时类按调度类分派，完全不看 CFS 权重。因此
// policy=fifo/rr 同时给非零 nice 是自相矛盾的配置，Start() 直接拒绝（见
// ScheduleConfigError，与部署层 E_EXECUTOR_NICE_CONFLICT 同一条判定）。
//
// 未实现（明确记录，不假装有）：LET 逻辑执行时间、组件间依赖图、数据触发、
// 超期惩罚、长周期上的锁相、CPU 隔离/实时优先级预留、跨进程同步、真线程池
// （每组件一条线程的模型——图线程仍按核轮转；`type: pool` 另开 WorkPool，见 pool.h）、
// deadline < period 的显式截止期、sched_rr_timeslice_ms 的调优（整机设置，属于部署）。
//
// 用法（ScheduleConfig 不带组件，组件单独绑定——所有权和生命周期必须显式）：
//     std::vector<keel::ScheduleConfig> configs(2);
//     configs[0].name = "sensor";
//     configs[0].rate_hz = 1000.0;
//     configs[0].core = 2;
//     configs[0].policy = keel::SchedPolicy::kFifo;
//     configs[0].priority = 80;
//     configs[0].stack_kb = 256;
//     configs[1].name = "control";
//     configs[1].rate_hz = 500.0;
//     configs[1].nice = 5;            // 只有 SCHED_OTHER 能设
//
//     keel::Scheduler sched(configs);
//     sched.SetComponent(0, std::move(sensor));
//     sched.SetComponent(1, std::move(controller));
//     if (!sched.Start()) {
//         // 配置非法（见 ScheduleConfigError），不是"降级"：降级由 Start 内部处理。
//         std::fprintf(stderr, "%s\n", sched.start_error().c_str());
//     }
//     sched.Run(std::chrono::milliseconds(200));
//     sched.PrintStats();
//
// 注意：不得在 Component::Step() 内部调用 Scheduler 的 Start/Stop/SetComponent，
// 这些方法会 join 线程或持有生命周期锁，在 Step 里调用会死锁。

#pragma once

#include <sys/resource.h>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>

#include "keel/executor.h"
#include "keel/pal/rt.h"  // SCHED_DEADLINE 的 sched_setattr/sched_getattr 封装
#include "keel/phase.h"

namespace keel {

/// 线程栈的合法区间（KiB），0 表示"用平台默认"。
///
/// 与部署层 `deploy::kMinExecutorStackKb` / `kMaxExecutorStackKb` 同值；
/// executor_plan.h 用 static_assert 钉住这两对常量，避免"部署层放行、调度层
/// 拒绝"或反过来。
inline constexpr size_t kMinThreadStackKb = 16;
inline constexpr size_t kMaxThreadStackKb = 1024 * 1024;

/// nice 的合法区间（内核的 [-20, 19]）。与 deploy::kMinNice / kMaxNice 同值。
inline constexpr int kMinNice = -20;
inline constexpr int kMaxNice = 19;

/// SCHED_FIFO / SCHED_RR 的 sched_priority 上限（Linux 是 1..99）。
/// SCHED_DEADLINE 不使用它：DL 没有 sched_priority，内核要求它为 0。
inline constexpr int kMaxRealtimePriority = 99;

/// 调度策略。对应 Linux 的调度类：
///
///   kAuto  → **兼容旧写法**：priority > 0 视为 kFifo，否则 kOther。
///            旧代码只填 `priority` 就表示"要实时优先级"，本字段是后加的，
///            不能让既有调用方突然变成"policy=other + priority=80"的非法配置。
///   kOther → SCHED_OTHER（CFS，普通分时，任何用户可用；nice 只在这里有效）
///   kFifo  → SCHED_FIFO（实时、同优先级不轮转；需 CAP_SYS_NICE）
///   kRr    → SCHED_RR（实时、同优先级按时间片轮转；需 CAP_SYS_NICE）
///   kDeadline → SCHED_DEADLINE（CBS：按 deadline_runtime_ns / deadline_period_ns
///            分配带宽；隐式 deadline = period；需 CAP_SYS_NICE）。
///            **只能运行期落地**（sched_setattr），没有 pthread_attr_t 表达方式。
///
/// 与部署层 `deploy::SchedulePolicy` 是两个独立枚举：deployment.h 是加载期
/// 纯数据层，不该为了复用枚举把 pthread/sched 拖进来；映射在 executor_plan.h。
enum class SchedPolicy {
    kAuto,
    kOther,
    kFifo,
    kRr,
    kDeadline,
};

/// 策略的稳定文本形式，只用于诊断（与部署层 YAML 里的词一致）。
inline const char* SchedPolicyName(SchedPolicy policy) {
    switch (policy) {
        case SchedPolicy::kAuto:
            return "auto";
        case SchedPolicy::kOther:
            return "other";
        case SchedPolicy::kFifo:
            return "fifo";
        case SchedPolicy::kRr:
            return "rr";
        case SchedPolicy::kDeadline:
            return "deadline";
    }
    return "auto";
}

namespace detail {

/// SchedPolicy → 原生 sched.h 常量。kAuto 由调用方先落成具体策略。
inline int NativePolicy(SchedPolicy policy) {
    switch (policy) {
        case SchedPolicy::kFifo:
            return SCHED_FIFO;
        case SchedPolicy::kRr:
            return SCHED_RR;
        case SchedPolicy::kDeadline:
            return pal::kNativeSchedDeadline;  // 仅诊断用：DL 的落地是 sched_setattr
        case SchedPolicy::kOther:
        case SchedPolicy::kAuto:
            break;
    }
    return SCHED_OTHER;
}

}  // namespace detail

/// 单个组件的调度配置。
///
/// 字段分两类：
///   - **创建期**（必须在 pthread_create 之前生效）：`stack_kb`、`policy` 与
///     `priority`（fifo/rr）。由 ConfigureThreadAttributes 写进 pthread_attr_t。
///   - **入口期**（线程跑起来后第一件事，仍早于第一次 Step）：绑核、nice、
///     `policy=kDeadline` 的整个 DL 落地（sched_setattr），以及创建期降级后的补救
///     （非特权进程的 EPERM）。栈与 fifo/rr 的调度策略无法在运行期补救，这也是
///     它们必须走创建期的原因；DL 相反——它**只能**在运行期落地（见文件头与
///     docs/66 §11）。
struct ScheduleConfig {
    std::string name;                         // 统计名；同时写入组件
    double rate_hz = 1000.0;                  // 固定节拍
    int core = -1;                            // -1 = 不绑核；>= 0 = 尝试绑到该逻辑核
    SchedPolicy policy = SchedPolicy::kAuto;  // kAuto 时由 priority 决定（旧写法）
    int priority = 0;                         // fifo/rr 的 sched_priority（1..99）；other 必须 0
    int nice = 0;                             // -20..19；只有 SCHED_OTHER 有效（0 = 不改）
    size_t stack_kb = 0;                      // 0 = 平台默认栈；否则 pthread_attr_setstacksize
    uint64_t budget_ns = 0;                   // 0 = 不限制；> 0 时单步超过它也算 overrun

    /// 超期之后做什么。默认只计数，不改变现有停机行为。
    enum class OverrunPolicy { kCount, kReport, kAbort };
    OverrunPolicy overrun_policy = OverrunPolicy::kCount;
    /// kAbort 时置真。不拥有。空 = 只计数。
    std::atomic<bool>* abort_flag = nullptr;
    /// kReport 时调用。空 = 只计数。
    void (*on_overrun)(const char* name, uint64_t step_ns, void* user) = nullptr;
    void* overrun_user = nullptr;

    /// SCHED_DEADLINE 的带宽声明（纳秒，**隐含 deadline = period**）。
    ///
    /// policy=kDeadline 时两个都必须 > 0，且 runtime ∈ [1024, period]；其它策略必须
    /// 为 0（给了就是矛盾配置，Start() 直接拒绝——与「fifo + 非零 nice」同一条约定，
    /// 因为写它的人相信这两个字段会生效）。
    ///
    /// 语义是**最坏**占用（WCET 量级），不是实测平均：内核按它做准入，并按它保证
    /// 每个周期能拿到的 CPU 时间。周期环填「一个周期里最长的那次 Step」即可。
    uint64_t deadline_runtime_ns = 0;
    uint64_t deadline_period_ns = 0;

    /// 空 / adaptive / block / spin。adaptive：短自旋 → yield → 阻塞。
    std::string poll_mode;

    /// TT 静态时隙：第一拍相对启动时刻的偏移。0 表示与周期起点对齐。
    uint64_t slot_offset_ns = 0;

    /// kAuto 的落点：priority > 0 是旧 API 的"请求实时优先级"，等价于 kFifo。
    /// 显式给了 kOther/kFifo/kRr/kDeadline 时原样返回（不会被 priority 改写）。
    SchedPolicy effective_policy() const {
        if (policy != SchedPolicy::kAuto)
            return policy;
        return priority > 0 ? SchedPolicy::kFifo : SchedPolicy::kOther;
    }
};

/// 配置合法性检查。返回空字符串表示合法；否则是**静态**失败原因（含字段与区间）。
///
/// 判据（全部是"配置自相矛盾"或"落不了地"的输入错误，不是环境限制）：
///   - rate_hz 必须是有限正数（否则节拍无意义，PeriodNs 会被迫兜底）；
///   - core 只能 -1 或 >= 0；nice 落在 [-20, 19]；stack_kb 落在 [16 KiB, 1 GiB]；
///   - other（含 kAuto + priority 0）：sched_priority 必须为 0，nice 可用；
///   - fifo/rr：priority 落在 1..99，**nice 必须为 0**——实时类完全不看 nice，
///     两个字段同时写等于作者相信 nice 会生效，静默丢掉它就是让配置说谎。
///     这与部署层 E_EXECUTOR_PRIORITY（other + priority）是同一条约定。
///   - deadline：priority 与 nice 必须为 0（DL 没有 sched_priority，也不看 nice）；
///     deadline_runtime_ns / deadline_period_ns 必须 > 0、runtime <= period，
///     且 runtime >= 1024 ns（内核 `__checkparam_dl` 的固定粒度，实测 1023 拒 /
///     1024 过）。非 deadline 策略给了这两个字段同样是错误。
///
/// **单条配置的带宽之和不在这一层判**：Linux 的准入分母是 root domain 的
/// 0.95 × CPU 数（`sched_rt_runtime_us / sched_rt_period_us`），还包含会话外其它
/// 进程已占的 DL 带宽——那是宿主事实，静态校验拿不到。运行期由内核给出 EBUSY，
/// 记进 stats().priority_error（见 docs/66 §11.3 的分层）。
///
/// 环境限制（EPERM/cpuset）不在这里判：那是 Start() 的降级路径，记进 stats()。
inline std::string ScheduleConfigError(const ScheduleConfig& config) {
    if (!std::isfinite(config.rate_hz) || !(config.rate_hz > 0.0)) {
        return "rate_hz 必须是有限正数，实际是 " + std::to_string(config.rate_hz);
    }
    if (config.core < -1) {
        return "core 只能是 -1（不绑核）或 >= 0（逻辑核号），实际是 " + std::to_string(config.core);
    }
    if (config.nice < kMinNice || config.nice > kMaxNice) {
        return "nice=" + std::to_string(config.nice) + " 超出内核允许的 [" +
               std::to_string(kMinNice) + ", " + std::to_string(kMaxNice) + "]";
    }
    if (config.stack_kb != 0 &&
        (config.stack_kb < kMinThreadStackKb || config.stack_kb > kMaxThreadStackKb)) {
        return "stack_kb=" + std::to_string(config.stack_kb) + " 超出 [" +
               std::to_string(kMinThreadStackKb) + ", " + std::to_string(kMaxThreadStackKb) +
               "] KiB：小于 PTHREAD_STACK_MIN 线程创建直接失败，大于 1 GiB 必然是把"
               "字节写成了 KiB（0 表示用平台默认栈）";
    }

    const SchedPolicy policy = config.effective_policy();
    if (policy != SchedPolicy::kDeadline &&
        (config.deadline_runtime_ns != 0 || config.deadline_period_ns != 0)) {
        return std::string("policy=") + SchedPolicyName(policy) +
               " 却给了 deadline_runtime_ns=" + std::to_string(config.deadline_runtime_ns) +
               " / deadline_period_ns=" + std::to_string(config.deadline_period_ns) +
               "：这两个字段只对 SCHED_DEADLINE 有效，别的策略下它们不会生效。"
               "把 policy 改成 deadline，或删掉这两个字段（0 = 不声明）";
    }
    if (policy == SchedPolicy::kDeadline) {
        if (config.priority != 0) {
            return "policy=deadline 的 sched_priority 必须为 0，实际 priority=" +
                   std::to_string(config.priority) +
                   "：DL 没有优先级（内核 __checkparam_dl 对非零 priority 直接 EINVAL），"
                   "带宽请用 deadline_runtime_ns / deadline_period_ns 声明";
        }
        if (config.nice != 0) {
            return "policy=deadline 与 nice=" + std::to_string(config.nice) +
                   " 矛盾：nice 是 SCHED_OTHER（CFS）的权重，DL 按带宽分派、完全不看它。"
                   "删掉 nice（0 = 不改）";
        }
        if (config.deadline_runtime_ns == 0 || config.deadline_period_ns == 0) {
            return "policy=deadline 必须同时声明 deadline_runtime_ns 与 deadline_period_ns"
                   "（都 > 0），实际是 runtime=" +
                   std::to_string(config.deadline_runtime_ns) +
                   " period=" + std::to_string(config.deadline_period_ns) +
                   "：DL 的带宽就是 runtime/period，0 会被内核当「没声明」直接 EINVAL";
        }
        if (config.deadline_runtime_ns > config.deadline_period_ns) {
            return "policy=deadline 的 deadline_runtime_ns=" +
                   std::to_string(config.deadline_runtime_ns) +
                   " 大于 deadline_period_ns=" + std::to_string(config.deadline_period_ns) +
                   "：内核要求 runtime <= deadline（本实现取 deadline = period），"
                   "sched_setattr 会返回 EINVAL";
        }
        if (config.deadline_runtime_ns < pal::kMinDeadlineRuntimeNs) {
            return "policy=deadline 的 deadline_runtime_ns=" +
                   std::to_string(config.deadline_runtime_ns) + " 低于内核下限 " +
                   std::to_string(pal::kMinDeadlineRuntimeNs) +
                   " ns（`__checkparam_dl` 的固定粒度，实测 1023 拒 / 1024 过，"
                   "与 period 无关）：sched_setattr 会返回 EINVAL";
        }
        return {};
    }

    if (policy == SchedPolicy::kOther) {
        if (config.priority != 0) {
            return "policy=other 的 sched_priority 必须为 0，实际 priority=" +
                   std::to_string(config.priority) +
                   "（要实时优先级就把 policy 写成 fifo 或 rr；旧写法只给 priority > 0 "
                   "会被当成 fifo）";
        }
        return {};
    }

    if (config.priority < 1 || config.priority > kMaxRealtimePriority) {
        return std::string("policy=") + SchedPolicyName(policy) + " 要求 priority 落在 [1, " +
               std::to_string(kMaxRealtimePriority) + "]，实际是 " +
               std::to_string(config.priority) +
               "；0 不是「低优先级」而是「没设优先级」（pthread_setschedparam 会 EINVAL）";
    }
    if (config.nice != 0) {
        return std::string("policy=") + SchedPolicyName(policy) +
               " 与 nice=" + std::to_string(config.nice) +
               " 矛盾：nice 是 SCHED_OTHER（CFS）的权重，实时类按调度类分派、完全不看它。"
               "删掉 nice（0 = 不改），或把 policy 改成 other";
    }
    return {};
}

/// 把一条 ScheduleConfig 里**必须在线程创建之前**生效的属性写进 attr：
///   - 栈大小（pthread_attr_setstacksize，0 表示不动 → 平台默认）；
///   - PTHREAD_EXPLICIT_SCHED + 调度策略 + sched_priority（仅 fifo/rr）。
///
/// **kDeadline 只写栈，不碰任何调度字段**：DL 的 runtime/deadline/period 装不进
/// sched_param，`pthread_attr_setschedpolicy(SCHED_DEADLINE)` 在 glibc 2.39 上直接
/// 返回 EINVAL（实测），`pthread_attr_setdeadline` 根本不存在。所以 DL 线程按普通
/// 属性创建，由 Scheduler::ThreadMain 的入口期 sched_setattr 落地（见文件头）。
/// 调用方自己建线程时也必须照这个顺序做，否则 attr 里的 EINVAL 会变成创建失败。
///
/// 调用方负责 pthread_attr_init / pthread_attr_destroy（本函数不 init、不 destroy）。
/// 返回 0 表示成功；非 0 是 pthread_attr_* 的错误码（EINVAL 等）。
///
/// **为什么必须单独暴露**：std::thread 没有设 attr 的接口；装配器若自己建线程，
/// 必须复用这同一段代码，否则"部署图写 256 KiB 栈、运行时用 8 MiB 默认栈"会重演。
/// 另外 kOther 不设 EXPLICIT_SCHED：普通线程继承创建者的策略，这是 std::thread
/// 的既有语义（也避免把 RT 父线程里创建的工作线程悄悄降级）。
///
/// **调用方必须处理的副作用**：attr 里带实时策略时，**非特权进程的 pthread_create
/// 会直接返回 EPERM**（内核在创建新线程时就要设调度类），而不是创建成功后再
/// pthread_setschedparam 失败。Scheduler::Start 的降级路径就是这么写的。
inline int ConfigureThreadAttributes(const ScheduleConfig& config, pthread_attr_t* attr) {
    if (attr == nullptr) {
        return EINVAL;
    }
    if (config.stack_kb != 0) {
        if (config.stack_kb > kMaxThreadStackKb) {
            return EINVAL;  // 先挡住溢出：stack_kb × 1024 必须是可表达的字节数
        }
        size_t bytes = config.stack_kb * 1024;
        if (bytes < static_cast<size_t>(PTHREAD_STACK_MIN)) {
            bytes = static_cast<size_t>(PTHREAD_STACK_MIN);  // 内核下限，再小 create 会 EINVAL
        }
        const int rc = ::pthread_attr_setstacksize(attr, bytes);
        if (rc != 0) {
            return rc;
        }
    }

    const SchedPolicy policy = config.effective_policy();
    if (policy == SchedPolicy::kOther) {
        return 0;  // 继承创建者的调度策略；nice 在入口由 setpriority 设置
    }
    if (policy == SchedPolicy::kDeadline) {
        return 0;  // DL 没有创建期表达方式：sched_setattr 只能作用于已存在的线程
    }
    int rc = ::pthread_attr_setinheritsched(attr, PTHREAD_EXPLICIT_SCHED);
    if (rc != 0) {
        return rc;
    }
    rc = ::pthread_attr_setschedpolicy(attr, detail::NativePolicy(policy));
    if (rc != 0) {
        return rc;
    }
    sched_param param{};
    param.sched_priority =
        config.priority > kMaxRealtimePriority ? kMaxRealtimePriority : config.priority;
    return ::pthread_attr_setschedparam(attr, &param);
}

/// 多线程固定节拍调度器。
class Scheduler {
public:
    /// 每个组件一份统计。
    struct Stats {
        std::string name;
        uint64_t steps = 0;
        uint64_t overruns = 0;  // 单步超过 period 或 budget
        uint64_t max_step_ns = 0;
        uint64_t total_step_ns = 0;
        uint64_t max_late_ns = 0;    // 等待截止时刻后实际开始 Step 的最大迟到量
        uint64_t total_late_ns = 0;  // 迟到量累计（分母见 steps，统计"唤醒抖动"）
        int core_actual = -1;        // 实际绑上的核，-1 表示没绑上

        /// 请求的实时策略（fifo/rr 的优先级，或 DL 的带宽）是否真的生效。
        ///   - fifo/rr：创建期 attr 生效，或入口期 pthread_setschedparam 补救成功；
        ///   - deadline：入口期 sched_setattr 成功**且** sched_getattr 回读相符
        ///     （DL 没有创建期路径，所以 priority_at_create 对 DL 恒为 false）。
        bool priority_applied = false;

        /// 是否**创建期**就已生效（true = pthread_attr_t 那条路径成功）。
        /// `priority_applied && !priority_at_create` 表示创建期失败、入口补救成功
        /// ——在 Linux 上极罕见（两者查的是同一个 CAP_SYS_NICE/RLIMIT_RTPRIO）。
        /// **policy=deadline 恒为 false**：DL 只能运行期落地（见文件头）。
        bool priority_at_create = false;

        /// 没生效时的 errno（EPERM=1、EINVAL=22……）。
        int priority_error = 0;

        /// DL 的实测回读（sched_getattr）：runtime / period，单位纳秒。
        /// 0 = 当前不是 SCHED_DEADLINE（没请求 DL，或请求被降级）。
        /// 这是「DL 真的生效了」的**直接证据**：非 root 时它们是 0，有 CAP_SYS_NICE
        /// 时必须是请求的那个值（见 docs/66 §11.4）。
        uint64_t deadline_runtime_ns = 0;
        uint64_t deadline_period_ns = 0;

        /// 带实时属性的 pthread_create 返回码。0 = 用显式调度属性创建成功；
        /// EPERM = 非特权降级（保留了栈属性，策略退回 SCHED_OTHER）。
        /// 这个字段是"创建期属性确实进了 attr"的直接证据：默认属性的
        /// pthread_create 永远不会返回 EPERM。
        /// **policy=deadline 恒为 0**：attr 里不带调度策略（装不下 DL 参数），
        /// pthread_create 不会因权限失败；DL 的权限证据在 priority_error。
        int create_error = 0;

        /// 请求的 nice 是否生效（只有 SCHED_OTHER 会设；0 = 没请求）。
        bool nice_applied = false;

        /// 没生效时的 errno：非特权进程把 nice 调**小**（提高优先级）会 EACCES。
        int nice_error = 0;

        double mean_us() const {
            return steps == 0u
                       ? 0.0
                       : static_cast<double>(total_step_ns) / static_cast<double>(steps) / 1000.0;
        }
        double max_us() const { return static_cast<double>(max_step_ns) / 1000.0; }
        double mean_late_us() const {
            return steps == 0u
                       ? 0.0
                       : static_cast<double>(total_late_ns) / static_cast<double>(steps) / 1000.0;
        }
        double max_late_us() const { return static_cast<double>(max_late_ns) / 1000.0; }
    };

    explicit Scheduler(std::vector<ScheduleConfig> configs)
        : configs_(std::move(configs)),
          components_(configs_.size()),
          slots_(new Slot[configs_.size()]) {}

    /// 便捷构造：configs 与 components 按下标一一对应。
    /// 尺寸不一致时组件全部保持未绑定，Start() 会返回 false。
    Scheduler(std::vector<ScheduleConfig> configs,
              std::vector<std::unique_ptr<Component>> components)
        : Scheduler(std::move(configs)) {
        if (components.size() == components_.size()) {
            for (size_t i = 0; i < components.size(); ++i) {
                if (components[i] != nullptr)
                    components[i]->set_name(configs_[i].name);
            }
            components_ = std::move(components);
        }
    }

    ~Scheduler() { Stop(); }

    Scheduler(const Scheduler&) = delete;
    Scheduler& operator=(const Scheduler&) = delete;

    /// 为第 index 个调度项绑定组件（接管所有权）。必须在 Start() 之前调用。
    /// 运行中返回 false，避免线程手里的裸指针失效。
    bool SetComponent(size_t index, std::unique_ptr<Component> component) {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (!component || index >= components_.size() || running_.load(std::memory_order_acquire)) {
            return false;
        }
        component->set_name(configs_[index].name);
        components_[index] = std::move(component);
        return true;
    }

    size_t size() const { return configs_.size(); }

    bool running() const { return running_.load(std::memory_order_acquire); }

    /// 最近一次 Start() 失败的原因；空字符串表示没失败（成功时清空）。
    /// 只在调用 Start() 的线程上读（不加锁：与 running_ 一样属于"生命周期由
    /// 调用方串行化"的约定）。
    const std::string& start_error() const { return start_error_; }

    /// 为每个 config 起一个独占线程。重复调用是幂等的（已有线程时直接返回 true）。
    ///
    /// 失败（返回 false）只有三种原因：配置非法（见 ScheduleConfigError）、组件没绑全、
    /// 线程创建失败。**权限不足不是失败**：非特权的 SCHED_FIFO/RR 会降级成
    /// SCHED_OTHER 并在 stats() 里报告，见文件头。
    bool Start() {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        start_error_.clear();
        if (running_.load(std::memory_order_acquire))
            return true;  // 幂等：不重复建一组线程
        if (configs_.empty() || components_.size() != configs_.size()) {
            start_error_ = "没有调度项，或 configs 与 components 数量不一致";
            return false;
        }
        for (size_t i = 0; i < configs_.size(); ++i) {
            if (!components_[i]) {
                start_error_ = "第 " + std::to_string(i) + " 个调度项没有绑定组件";
                return false;
            }
            const std::string error = ScheduleConfigError(configs_[i]);
            if (!error.empty()) {
                start_error_ = "第 " + std::to_string(i) + " 个调度项（\"" + configs_[i].name +
                               "\"）配置非法：" + error;
                return false;
            }
        }

        for (size_t i = 0; i < configs_.size(); ++i)
            ResetSlot(slots_[i]);
        exited_.store(0, std::memory_order_relaxed);
        stop_.store(false, std::memory_order_release);
        threads_.clear();
        contexts_.resize(configs_.size());
        for (size_t i = 0; i < configs_.size(); ++i)
            contexts_[i] = ThreadContext{this, i};

        try {
            threads_.reserve(configs_.size());
            for (size_t i = 0; i < configs_.size(); ++i) {
                if (!CreateThread(i)) {
                    // 建了一半失败：让已启动的线程停，再 join，不把异常/半成品留给调用者。
                    stop_.store(true, std::memory_order_release);
                    JoinAll();
                    return false;
                }
            }
        } catch (...) {
            stop_.store(true, std::memory_order_release);
            JoinAll();
            return false;
        }

        running_.store(true, std::memory_order_release);
        return true;
    }

    /// 停止并 join 所有线程。没 Start 过、或重复调用都安全。
    void Stop() {
        std::lock_guard<std::mutex> lock(lifecycle_mutex_);
        if (threads_.empty()) {
            running_.store(false, std::memory_order_release);
            return;
        }
        // 等待方按 1 ms 分片轮询 stop_，不需要条件变量通知：置位后最坏一个分片
        // 内线程就会退出，且不存在 notify 丢在"检查完 stop 还没进入 wait"的窗口。
        stop_.store(true, std::memory_order_release);
        JoinAll();
        running_.store(false, std::memory_order_release);
    }

    /// 跑 duration 后自动停（内部 Start → sleep → Stop）。
    /// 返回 false 表示 Start() 失败，或期间有组件通过 Step() 返回 false 提前退出。
    bool Run(std::chrono::milliseconds duration) {
        if (duration.count() < 0)
            return false;
        if (!Start())
            return false;
        std::this_thread::sleep_for(duration);
        Stop();
        return exited_.load(std::memory_order_acquire) == 0u;
    }

    /// 每个组件一份统计快照。线程运行中调用也安全（逐字段原子读取）。
    std::vector<Stats> stats() const {
        std::vector<Stats> out(configs_.size());
        for (size_t i = 0; i < configs_.size(); ++i) {
            const Slot& slot = slots_[i];
            out[i].name = configs_[i].name;
            out[i].steps = slot.steps.load(std::memory_order_relaxed);
            out[i].overruns = slot.overruns.load(std::memory_order_relaxed);
            out[i].max_step_ns = slot.max_step_ns.load(std::memory_order_relaxed);
            out[i].total_step_ns = slot.total_step_ns.load(std::memory_order_relaxed);
            out[i].max_late_ns = slot.max_late_ns.load(std::memory_order_relaxed);
            out[i].total_late_ns = slot.total_late_ns.load(std::memory_order_relaxed);
            out[i].core_actual = slot.core_actual.load(std::memory_order_relaxed);
            out[i].priority_applied = slot.priority_applied.load(std::memory_order_relaxed) != 0;
            out[i].priority_at_create =
                slot.priority_at_create.load(std::memory_order_relaxed) != 0;
            out[i].priority_error = slot.priority_error.load(std::memory_order_relaxed);
            out[i].deadline_runtime_ns = slot.deadline_runtime_ns.load(std::memory_order_relaxed);
            out[i].deadline_period_ns = slot.deadline_period_ns.load(std::memory_order_relaxed);
            out[i].create_error = slot.create_error.load(std::memory_order_relaxed);
            out[i].nice_applied = slot.nice_applied.load(std::memory_order_relaxed) != 0;
            out[i].nice_error = slot.nice_error.load(std::memory_order_relaxed);
        }
        return out;
    }

    void PrintStats(std::FILE* out = stdout) const {
        if (out == nullptr)
            out = stdout;
        std::fprintf(out, "%-16s %10s %10s %12s %12s %6s %4s %12s %12s\n", "component", "steps",
                     "overruns", "mean_us", "max_us", "core", "prio", "late_avg_us", "late_max_us");
        for (const Stats& s : stats()) {
            const char* priority = s.priority_applied ? "Y" : (s.priority_error != 0 ? "N" : "-");
            std::fprintf(out, "%-16s %10llu %10llu %12.2f %12.2f %6d %4s %12.2f %12.2f\n",
                         s.name.c_str(), static_cast<unsigned long long>(s.steps),
                         static_cast<unsigned long long>(s.overruns), s.mean_us(), s.max_us(),
                         s.core_actual, priority, s.mean_late_us(), s.max_late_us());
        }
    }

private:
    /// 每线程独占的统计槽位。按缓存行对齐，避免两个相邻槽位互相踩缓存行。
    struct alignas(64) Slot {
        std::atomic<uint64_t> steps{0};
        std::atomic<uint64_t> overruns{0};
        std::atomic<uint64_t> max_step_ns{0};
        std::atomic<uint64_t> total_step_ns{0};
        std::atomic<uint64_t> max_late_ns{0};
        std::atomic<uint64_t> total_late_ns{0};
        std::atomic<int> core_actual{-1};
        std::atomic<int> priority_applied{0};
        std::atomic<int> priority_at_create{0};
        std::atomic<int> priority_error{0};
        std::atomic<uint64_t> deadline_runtime_ns{0};
        std::atomic<uint64_t> deadline_period_ns{0};
        std::atomic<int> create_error{0};
        std::atomic<int> nice_applied{0};
        std::atomic<int> nice_error{0};
    };

    /// pthread_create 的入参。放在 Scheduler 自己的存储里：线程只读它，
    /// 生命周期由 lifecycle_mutex_ + join 保证（Stop 之后才会重建）。
    struct ThreadContext {
        Scheduler* scheduler = nullptr;
        size_t index = 0;
    };

    static uint64_t NowNs() { return detail::SteadyNs(); }

    static uint64_t PeriodNs(double rate_hz) {
        const double period_ns = 1e9 / rate_hz;
        if (!(period_ns >= 1.0))
            return 1;                          // 含 NaN / 超高频：至少 1 ns，避免 next_ns 原地踏步
        constexpr double kMaxPeriodNs = 1e15;  // ~11.5 天，防止转 uint64 溢出
        if (period_ns > kMaxPeriodNs)
            return static_cast<uint64_t>(kMaxPeriodNs);
        return static_cast<uint64_t>(period_ns);
    }

    /// 把当前线程绑到 core。成功返回实际核号，失败返回 -1（不视为错误）。
    static int PinCurrentThread(int core) {
#if defined(__linux__)
        if (core < 0 || core >= CPU_SETSIZE)
            return -1;
        cpu_set_t set;
        CPU_ZERO(&set);
        CPU_SET(core, &set);
        // sched_setaffinity(0, ...)：0 表示当前线程。容器/cgroup 的 cpuset 不含该核
        // 时返回 EINVAL，权限受限时返回 EPERM——都只当"没绑上"，不算错误。
        return ::sched_setaffinity(0, sizeof(set), &set) == 0 ? core : -1;
#else
        (void)core;
        return -1;  // macOS 等平台没有公开的绑核 API
#endif
    }

    /// 尽力把当前线程切到 native_policy + priority。失败（权限、策略）忽略。
    /// 返回是否真的切换成功；失败时把 errno 写到 error（EPERM=1）。
    ///
    /// 这条路径是**降级补救**：正常情况下策略在 pthread_create 之前就设好了
    /// （ConfigureThreadAttributes），走到这里说明创建期属性被内核拒绝。
    static bool TrySetPriority(int native_policy, int priority, int* error) {
        if (priority <= 0)
            return false;
        sched_param param{};
        param.sched_priority = priority > kMaxRealtimePriority ? kMaxRealtimePriority : priority;
        // SCHED_FIFO/SCHED_RR 需要 CAP_SYS_NICE：非 root 进程会得到 EPERM，保持默认策略。
        const int rc = ::pthread_setschedparam(::pthread_self(), native_policy, &param);
        if (rc != 0) {
            if (error != nullptr)
                *error = rc;
            return false;
        }
        return true;
    }

    /// 把当前线程切到 SCHED_DEADLINE 并**回读确认**。
    ///
    /// 这是 DL 的唯一落地路径（pthread_attr_t / pthread_setschedparam 装不下
    /// runtime/deadline/period，见文件头）。返回是否真的生效；失败原因写进 *error
    /// （EPERM=没有 CAP_SYS_NICE、EBUSY=带宽准入失败、EINVAL=参数被拒、ENOSYS=平台
    /// 没有 sched_setattr），回读到的实测参数写进两个出参（未生效时保持 0）。
    static bool ApplyDeadlinePolicy(const ScheduleConfig& config, int* error, uint64_t* runtime_ns,
                                    uint64_t* period_ns) {
        int rc = 0;
        if (!pal::SetCurrentThreadDeadline(config.deadline_runtime_ns, config.deadline_period_ns,
                                           &rc)) {
            *error = rc;
            return false;
        }
        uint64_t actual_runtime_ns = 0;
        uint64_t actual_period_ns = 0;
        int query_error = 0;
        const bool is_deadline =
            pal::QueryCurrentThreadDeadline(&actual_runtime_ns, &actual_period_ns, &query_error);
        *runtime_ns = actual_runtime_ns;
        *period_ns = actual_period_ns;
        if (!is_deadline) {
            *error = query_error != 0 ? query_error : EINVAL;
            return false;
        }
        if (actual_runtime_ns != config.deadline_runtime_ns ||
            actual_period_ns != config.deadline_period_ns) {
            // 回读的参数与请求不符：内核可能做了夹紧/舍入。按「没生效」处理——
            // 与 fifo/rr 的 priority 回读同一条判据（applied 要求实测相符）。
            *error = EINVAL;
            return false;
        }
        *error = 0;
        return true;
    }

    static void ResetSlot(Slot& slot) {
        slot.steps.store(0, std::memory_order_relaxed);
        slot.overruns.store(0, std::memory_order_relaxed);
        slot.max_step_ns.store(0, std::memory_order_relaxed);
        slot.total_step_ns.store(0, std::memory_order_relaxed);
        slot.max_late_ns.store(0, std::memory_order_relaxed);
        slot.total_late_ns.store(0, std::memory_order_relaxed);
        slot.core_actual.store(-1, std::memory_order_relaxed);
        slot.priority_applied.store(0, std::memory_order_relaxed);
        slot.priority_at_create.store(0, std::memory_order_relaxed);
        slot.priority_error.store(0, std::memory_order_relaxed);
        slot.deadline_runtime_ns.store(0, std::memory_order_relaxed);
        slot.deadline_period_ns.store(0, std::memory_order_relaxed);
        slot.create_error.store(0, std::memory_order_relaxed);
        slot.nice_applied.store(0, std::memory_order_relaxed);
        slot.nice_error.store(0, std::memory_order_relaxed);
    }

    /// 建一条线程：先按创建期属性 pthread_create；非特权导致的 EPERM 则保留栈、
    /// 丢掉调度属性重建（降级），并把创建期 errno 记进 slot。
    bool CreateThread(size_t index) {
        const ScheduleConfig& config = configs_[index];
        Slot& slot = slots_[index];

        pthread_attr_t attr;
        int rc = ::pthread_attr_init(&attr);
        if (rc != 0) {
            start_error_ = "pthread_attr_init 失败: errno " + std::to_string(rc);
            return false;
        }
        rc = ConfigureThreadAttributes(config, &attr);
        if (rc != 0) {
            ::pthread_attr_destroy(&attr);
            start_error_ = "第 " + std::to_string(index) + " 个调度项（\"" + config.name +
                           "\"）的线程属性无法设置: errno " + std::to_string(rc);
            return false;
        }
        pthread_t thread{};
        rc = ::pthread_create(&thread, &attr, &Scheduler::ThreadTrampoline, &contexts_[index]);
        ::pthread_attr_destroy(&attr);

        if (rc != 0 && config.effective_policy() != SchedPolicy::kOther) {
            // 非特权：attr 里的实时策略让 pthread_create 直接 EPERM。按"失败不致命"
            // 降级——保留栈属性（栈是创建期独有的，降级不能连它一起丢），策略退回
            // 继承；线程入口还会再试一次 pthread_setschedparam 并如实记录结果。
            slot.create_error.store(rc, std::memory_order_relaxed);

            ScheduleConfig fallback = config;
            fallback.policy = SchedPolicy::kOther;  // priority/nice 留给线程入口处理
            pthread_attr_t retry;
            int retry_rc = ::pthread_attr_init(&retry);
            if (retry_rc == 0) {
                retry_rc = ConfigureThreadAttributes(fallback, &retry);
                if (retry_rc == 0) {
                    rc = ::pthread_create(&thread, &retry, &Scheduler::ThreadTrampoline,
                                          &contexts_[index]);
                } else {
                    rc = retry_rc;
                }
                ::pthread_attr_destroy(&retry);
            } else {
                rc = retry_rc;
            }
        }

        if (rc != 0) {
            start_error_ = "pthread_create 失败（第 " + std::to_string(index) + " 项 \"" +
                           config.name + "\"）: errno " + std::to_string(rc);
            return false;
        }
        threads_.push_back(thread);
        return true;
    }

    void JoinAll() {
        for (pthread_t& thread : threads_)
            ::pthread_join(thread, nullptr);
        threads_.clear();
    }

    static void* ThreadTrampoline(void* argument) {
        auto* context = static_cast<ThreadContext*>(argument);
        context->scheduler->ThreadMain(context->index);
        return nullptr;
    }

    /// 等到绝对时刻 deadline_ns（steady_clock 时间轴）。返回 false 表示收到 Stop。
    ///
    /// Linux 上 clock_nanosleep(TIMER_ABSTIME) 直接把线程睡到绝对截止时刻，
    /// 不再有"自旋窗口"：分片（1 ms）只为让 Stop() 能打断，分片之间仍对齐同一个
    /// 绝对时刻，所以既不吃 CPU 也不积累漂移。
    bool WaitUntil(uint64_t deadline_ns, const std::string& poll_mode = std::string()) {
        for (;;) {
            if (stop_.load(std::memory_order_acquire))
                return false;
            const uint64_t now_ns = NowNs();
            if (now_ns >= deadline_ns)
                return true;
            if (poll_mode == "spin") {
                continue;
            }
            if (poll_mode == "adaptive") {
                const uint64_t remain = deadline_ns - now_ns;
                if (remain > 20000ull) {
                    std::this_thread::yield();
                }
                if (remain > 200000ull) {
                    const uint64_t slice = now_ns + 100000ull;
                    const uint64_t wake_ns = deadline_ns < slice ? deadline_ns : slice;
                    detail::SleepUntilAbs(wake_ns);
                }
                continue;
            }
            const uint64_t wake_ns = std::min(deadline_ns, now_ns + detail::kSleepChunkNs);
            detail::SleepUntilAbs(wake_ns);
        }
    }

    void ThreadMain(size_t index) {
        const ScheduleConfig& config = configs_[index];
        Slot& slot = slots_[index];
        Component* component = components_[index].get();
        const uint64_t period_ns = PeriodNs(config.rate_hz);
        const SchedPolicy policy = config.effective_policy();

        // ---- 创建期属性的实测：在第一次 Step 之前读一次真实调度状态 ----------
        // 这里读到的就是 pthread_attr_t 生效的结果（没有任何"先跑再改"的窗口）。
        // DL 不参与这一步：它按普通属性创建，policy 一定还不是 DL（见文件头）。
        int native_policy = SCHED_OTHER;
        sched_param native_param{};
        const bool deadline_requested = policy == SchedPolicy::kDeadline;
        const bool queried =
            ::pthread_getschedparam(::pthread_self(), &native_policy, &native_param) == 0;
        const int wanted_policy = detail::NativePolicy(policy);
        const int wanted_priority =
            config.priority > kMaxRealtimePriority ? kMaxRealtimePriority : config.priority;
        const bool realtime_requested = policy != SchedPolicy::kOther;
        // DL 的「创建期已生效」恒为 false：attr 里根本没有 DL 的位置，即使这条线程
        // 从父线程继承了 DL（父线程自己就是 DL），那也不是本配置的功劳。
        const bool on_requested_policy = queried && realtime_requested && !deadline_requested &&
                                         native_policy == wanted_policy &&
                                         native_param.sched_priority == wanted_priority;
        slot.priority_at_create.store(on_requested_policy ? 1 : 0, std::memory_order_relaxed);

        // 绑核只影响本线程；失败就退回未绑核，不影响节拍。
        int actual_core = -1;
        if (config.core >= 0)
            actual_core = PinCurrentThread(config.core);
        slot.core_actual.store(actual_core, std::memory_order_relaxed);

        // 创建期没生效（非特权 → pthread_create EPERM）时再补一次；仍然失败就如实
        // 报告，线程照常跑。绝不把权限问题变成启动失败。
        //
        // DL 走**另一条**路径：sched_setattr 也只能在这里做（线程已经存在），而且
        // 绑核要放在它前面——DL 的带宽准入按 root domain 计算，先把亲和性定下来
        // 再申请带宽，才不会被"还没迁移"的掩码算到别的根域上。
        bool priority_applied = on_requested_policy;
        int priority_error = 0;
        if (deadline_requested) {
            uint64_t actual_runtime_ns = 0;
            uint64_t actual_period_ns = 0;
            priority_applied =
                ApplyDeadlinePolicy(config, &priority_error, &actual_runtime_ns, &actual_period_ns);
            slot.deadline_runtime_ns.store(actual_runtime_ns, std::memory_order_relaxed);
            slot.deadline_period_ns.store(actual_period_ns, std::memory_order_relaxed);
        } else if (realtime_requested && !on_requested_policy) {
            priority_applied = TrySetPriority(wanted_policy, wanted_priority, &priority_error);
        }
        slot.priority_applied.store(priority_applied ? 1 : 0, std::memory_order_relaxed);
        slot.priority_error.store(priority_error, std::memory_order_relaxed);

        // nice 没有 pthread_attr_t 表达方式（sched_param 里只有 sched_priority）：
        // 只能在线程入口第一件事 setpriority()，仍早于第一次 Step()。
        // 实时类不看 nice，ScheduleConfigError 已拒绝这种组合，这里再守一次。
        bool nice_applied = false;
        int nice_error = 0;
        if (config.nice != 0 && policy == SchedPolicy::kOther) {
            errno = 0;
            if (::setpriority(PRIO_PROCESS, 0, config.nice) == 0) {
                errno = 0;
                const int observed = ::getpriority(PRIO_PROCESS, 0);
                nice_applied = errno == 0 && observed == config.nice;
            } else {
                nice_error = errno;
            }
        }
        slot.nice_applied.store(nice_applied ? 1 : 0, std::memory_order_relaxed);
        slot.nice_error.store(nice_error, std::memory_order_relaxed);

        const uint64_t start_ns = NowNs();
        uint64_t next_ns = config.slot_offset_ns;
        if (next_ns != 0) {
            const uint64_t deadline_ns = start_ns + next_ns;
            if (!WaitUntil(deadline_ns, config.poll_mode)) {
                return;
            }
        }

        // 周期 ≤ 1 ms：相位锁盖住定时器 slack。对象活在本线程上，析构时恢复 slack。
        // 更长的周期继续走分片睡眠，Stop() 才能在一个毫秒里打断。
        std::unique_ptr<PhaseLock> phase;
        if (period_ns > 0 && period_ns <= 1000000ull) {
            PhaseLock::Config phase_cfg;
            phase_cfg.timer_slack_ns = 1;
            phase.reset(new PhaseLock(phase_cfg));
        }

        while (!stop_.load(std::memory_order_acquire)) {
            const uint64_t t0 = NowNs();
            const bool keep_running = component->Step();
            const uint64_t step_ns = NowNs() - t0;

            // 本线程只写自己的槽位；stats() 用原子读，不与其竞争。
            slot.steps.fetch_add(1, std::memory_order_relaxed);
            slot.total_step_ns.fetch_add(step_ns, std::memory_order_relaxed);
            if (step_ns > slot.max_step_ns.load(std::memory_order_relaxed))
                slot.max_step_ns.store(step_ns, std::memory_order_relaxed);
            if (step_ns > period_ns || (config.budget_ns > 0u && step_ns > config.budget_ns)) {
                slot.overruns.fetch_add(1, std::memory_order_relaxed);
                if (config.overrun_policy == ScheduleConfig::OverrunPolicy::kReport &&
                    config.on_overrun != nullptr) {
                    config.on_overrun(config.name.c_str(), step_ns, config.overrun_user);
                } else if (config.overrun_policy == ScheduleConfig::OverrunPolicy::kAbort &&
                           config.abort_flag != nullptr) {
                    config.abort_flag->store(true, std::memory_order_release);
                }
            }

            if (!keep_running) {
                // 只停这个组件；其他线程继续，直到 Stop()。
                exited_.fetch_add(1, std::memory_order_relaxed);
                return;
            }

            // 固定节拍：按绝对周期点推进，不按"步进耗时 + 周期"漂移。
            next_ns += period_ns;
            const uint64_t now_ns = NowNs() - start_ns;
            if (now_ns < next_ns) {
                const uint64_t deadline_ns = start_ns + next_ns;
                if (phase) {
                    if (stop_.load(std::memory_order_acquire))
                        return;
                    phase->WaitUntil(deadline_ns);
                    if (stop_.load(std::memory_order_acquire))
                        return;
                } else if (!WaitUntil(deadline_ns, config.poll_mode)) {
                    return;  // Stop
                }
                // 唤醒抖动：实际开始 Step 比周期点晚了多少（只统计真的等过的周期）。
                const uint64_t woke_ns = NowNs() - start_ns;
                if (woke_ns > next_ns) {
                    const uint64_t late_ns = woke_ns - next_ns;
                    slot.total_late_ns.fetch_add(late_ns, std::memory_order_relaxed);
                    if (late_ns > slot.max_late_ns.load(std::memory_order_relaxed))
                        slot.max_late_ns.store(late_ns, std::memory_order_relaxed);
                }
            } else if (now_ns > next_ns + period_ns) {
                next_ns = now_ns;  // 已落后超过一个周期：重新对齐，避免追帧雪崩
            }
        }
    }

    std::vector<ScheduleConfig> configs_;
    std::vector<std::unique_ptr<Component>> components_;
    std::unique_ptr<Slot[]> slots_;
    std::vector<pthread_t> threads_;
    std::vector<ThreadContext> contexts_;

    // 生命周期锁保护 Start/Stop/SetComponent 对 threads_、components_ 的修改。
    std::mutex lifecycle_mutex_;
    std::string start_error_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> running_{false};
    std::atomic<uint64_t> exited_{0};  // 通过 Step() 返回 false 提前退出的组件数
};

}  // namespace keel
