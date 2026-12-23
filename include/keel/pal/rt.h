// Keel L0 PAL：实时线程的落地配置。
//
// 把「创建一个 RT 线程」里的平台差异收敛到一处：绑核、优先级、内存锁定、
// 定时器精度。上层只描述**意图**（RtConfig），不写任何 #ifdef；能不能做到
// 由平台决定，做到了多少写在 RtStatus 里。
//
// =====================================================================
// 唯一的核心约定：失败不致命
// =====================================================================
// 实时配置的每一项都可能因权限失败：非特权用户设 SCHED_FIFO 必然 EPERM，
// 容器里 mlockall 受 RLIMIT_MEMLOCK 限制，虚拟机里绑核可能根本没有第 4 个核。
// 这些**都不是错误**——进程该照常跑，只是实时性达不到承诺。
//
// 因此本模块：
//   - 任何函数都不抛异常、不 abort、不打印；失败只是返回值 + warning；
//   - RtConfig 的每个字段是「请求」，RtStatus 的每个字段是「实测结果」；
//   - applied=true 的含义是**事后查询确认生效**，不是「API 返回了成功」。
//     例如 affinity_applied 要求查询到的亲和性集合恰好是 {core}。
//   - 失败的**原因**（errno 文本 + 该怎么办）写进 warning，
//     由调用方决定记日志、降级还是拒绝启动。空字符串表示没有任何降级。
//
// =====================================================================
// 平台映射（Linux / POSIX）
// =====================================================================
//
//   能力      POSIX (Linux)
//   --------  -----------------------------------
//   绑核      pthread_setaffinity_np(cpu_set_t)
//   优先级    pthread_setschedparam(SCHED_FIFO | SCHED_RR)
//   截止期    sched_setattr(SCHED_DEADLINE) —— 见下面的「DL 没有 pthread 路径」
//   锁内存    mlockall(MCL_CURRENT|MCL_FUTURE)
//   定时器    clock_nanosleep 原生 hrtimer
//   线程名    pthread_setname_np (15 字符上限)
//
// 优先级语义：priority 是 sched_priority（1..99），SCHED_FIFO/SCHED_RR 抢占所有普通线程。
// 整机的 RT 带宽（sched_rt_runtime_us）与调度类选择是**部署**决策，本模块不碰
// （见文末边界）。
//
// SCHED_FIFO 与 SCHED_RR 的差别只有时间片：RR 每 sched_rr_timeslice_ms（默认
// 100 ms）在**同优先级**线程之间轮转，FIFO 不轮转。对 1 kHz 周期环（每毫秒
// 主动睡眠）这个差别几乎不出现；具体建议见 docs/66-sched-attrs.md §3。
// 选哪个由 RtConfig::policy 决定，默认 FIFO 是历史行为（旧调用方只填 priority）。
//
// =====================================================================
// SCHED_DEADLINE：**没有** pthread/attr 路径
// =====================================================================
// DL 的三个参数（runtime / deadline / period）**只能**通过 sched_setattr(2) 设置，
// 因为内核把「周期任务」的带宽声明放在 sched_attr 里，而 POSIX 的 sched_param
// 只有一个 sched_priority。实测（x86-64 / glibc 2.39 / 内核 7.0）：
//
//   pthread_attr_setdeadline()                    —— **不存在**：libc 里没有这个符号，
//                                                    <pthread.h> 里也没有声明（链接期
//                                                    报 "not declared"），它是 2010 年
//                                                    提交过、从未进 glibc 的提案；
//   pthread_attr_setschedpolicy(SCHED_DEADLINE)   —— EINVAL（glibc 只放行
//                                                    OTHER/FIFO/RR/BATCH/IDLE）；
//   pthread_setschedparam(SCHED_DEADLINE, ...)    —— EINVAL（同上）；
//   sched_setattr(2)                              —— 唯一能用的一条路。
//
// 即使某个 libc 放行了前两条，它们最终都落到 sched_setscheduler(2)，内核会用它
// 构造一个 runtime=deadline=period=0 的 sched_attr 交给 __checkparam_dl，直接
// EINVAL —— 这不是 libc 的短板，而是「sched_param 装不下三个参数」的结构性结论。
//
// 代价：**DL 只能是运行期属性**（线程已经存在，用自己的 tid 调 sched_setattr）。
// 线程在 pthread_create 之后、sched_setattr 成功之前是 SCHED_OTHER。因此本模块
// 对 DL 的 `priority_applied` / `deadline_applied` 只认**回读**（sched_getattr 看到
// policy=SCHED_DEADLINE 且参数相符），与其它项「applied 需要事后查询确认」一致。
// 创建期的那一半（栈大小、PTHREAD_EXPLICIT_SCHED）仍由调用方写进 pthread_attr_t，
// 见 include/keel/scheduler.h 的 ConfigureThreadAttributes。
//
// 权限：DL 只认 CAP_SYS_NICE。**RLIMIT_RTPRIO 对它无效**（那是 FIFO/RR 的后门），
// 所以非 root 必然 EPERM——与 FIFO/RR 的降级路径一致：写 warning、返回
// deadline_applied=false，绝不 abort。带宽准入失败（runtime/period 之和超过
// root domain 的 0.95 × CPU 数）是 EBUSY，同样只降级不致命。
//
// =====================================================================
// 定时器精度：POSIX 上无需操作
// =====================================================================
// Linux 的 nanosleep / clock_nanosleep / timerfd 全部由 hrtimer 驱动，内核不存在
// 「全局时钟节拍」这种可调粒度，因此 EnableHighResolutionTimers() 恒返回 true、
// DisableHighResolutionTimers() 是空操作。保留这一对接口是为了让上层的
// 「RT 线程启动 / 退出」序列不必关心平台差异，也让其它 POSIX 平台有地方落地。
//
// =====================================================================
// POSIX：_GNU_SOURCE
// =====================================================================
// pthread_setaffinity_np / cpu_set_t / CPU_ZERO 全是 GNU 扩展，必须有
// _GNU_SOURCE 才可见。src/pal/rt_posix.cc 在**所有** include 之前定义它
// （包括本头文件——<string> 会先把 glibc 的特性宏定死）。
//
// =====================================================================
// 本模块**不**做什么（边界，别在这里加）
// =====================================================================
//   - 不改进程优先级类/调度策略，不写 sched_rt_runtime_us：那是部署决策，
//     影响整机，属于 docs/03 §4.2 的「系统配置清单」，交给 keel doctor 检查。
//   - 不设栈大小、不设 PTHREAD_EXPLICIT_SCHED：那必须在 pthread_create **之前**
//     写进 pthread_attr_t，属于线程创建方的职责，不是「给当前线程打补丁」。
//     本模块只能作用于**已经跑起来的**线程（见 docs/03 §4.1 的完整清单）。
//     创建期的落地在 include/keel/scheduler.h 的 ConfigureThreadAttributes。
//     SCHED_DEADLINE 是这条边界的**例外**：它天然只能作用于已存在的线程（唯一
//     接口是 sched_setattr），没有任何创建期表达方式，见上文「DL 没有 pthread 路径」。
//   - 不设 nice：nice 是 CFS（SCHED_OTHER）的权重，与实时策略互斥；而且它也没有
//     pthread_attr_t 表达方式，只能在线程入口 setpriority。scheduler.h 负责这件事。
//   - 不做 NUMA 绑核、IRQ affinity、C-state、THP、频率调节：全是
//     内核启动参数或 BIOS 设置，只能检测不能设置。
//   - 不做 TSC 校准与时钟同步：那是 clock.h / ClockMonitor 的职责。
//
// 线程模型：所有函数只作用于**调用线程**（LockProcessMemory 例外，它是进程级），
// 可从任意线程并发调用；Enable/DisableHighResolutionTimers 与
// LockProcessMemory 内部有原子状态，可重入。
//
// 例（C++17 没有指定初始化器，用聚合初始化或逐字段赋值）：
//
//   keel::pal::RtConfig cfg;
//   cfg.name = "keel.ctrl";
//   cfg.core = 3;
//   cfg.priority = 80;
//   cfg.lock_memory = true;
//   const keel::pal::RtStatus st = keel::pal::ApplyToCurrentThread(cfg);
//   if (!st.affinity_applied) {
//       // 降级运行：记日志，绝不 abort。st.warning 里是原因与建议。
//   }

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace keel {
namespace pal {

/// 实时调度策略。覆盖三个实时类：本模块的 `priority` 语义是「提高优先级」，
/// 而 SCHED_OTHER 的 sched_priority 恒为 0（降级不是本模块的职责，调用方要
/// 降级自己 pthread_setschedparam）。
///
/// `kNone` 只出现在 RtStatus::policy_actual 里，表示「当前不是实时类」。
enum class RtPolicy {
    kNone,      // 非实时策略（SCHED_OTHER / BATCH / IDLE）
    kFifo,      // SCHED_FIFO：同优先级不轮转，跑到底或被更高优先级抢占
    kRr,        // SCHED_RR：同优先级按时间片轮转（默认 100 ms）
    kDeadline,  // SCHED_DEADLINE：CBS，按 runtime/period 分配带宽（只能 sched_setattr）
};

/// Linux 的 SCHED_DEADLINE 数值（ABI 从 3.14 起固定为 6）。
///
/// 不直接用 glibc 的 `SCHED_DEADLINE` 宏：它只在 `_GNU_SOURCE` 下可见，而本头文件
/// 会被上层（include/keel/scheduler.h）include——上层不该为了一个数值被迫定义特性
/// 宏。src/pal/rt_posix.cc 用 static_assert 把它钉在 `SCHED_DEADLINE` 上。
inline constexpr int kNativeSchedDeadline = 6;

/// DL 的 runtime 下界（纳秒）：内核 `__checkparam_dl` 拒绝更小的值。实测边界是
/// 1023 ns -> EINVAL、1024 ns -> 通过，**与 period 无关**（100 µs 与 4 s 的 period
/// 上边界相同）。它不是 sysctl 而是内核里的固定粒度；本模块据此在**应用之前**
/// 挡住必然 EINVAL 的配置，而不是等 sched_setattr 失败后降级。
inline constexpr uint64_t kMinDeadlineRuntimeNs = 1024;

/// RT 线程的期望配置。字段的语义是「请求」，允许平台做不到。
struct RtConfig {
    /// 线程名，便于 top/ps/调试器定位。空 = 不改名。
    /// 截断到 15 字节（内核 TASK_COMM_LEN 限制）。
    std::string name;

    /// 期望独占的逻辑核号（0 基，系统编号）。-1 = 不绑核（默认）。
    /// 其他负值、以及超出平台可表达范围的核号会被拒绝并写入 warning。
    int core = -1;

    /// >0 时尝试提高调度优先级；0 = 不改（默认）。
    /// 映射到 `policy` 指定的实时类 + sched_priority（上限受 RLIMIT_RTPRIO 限制）。
    /// 非特权用户通常失败。
    ///
    /// **policy == kDeadline 时不使用本字段**：DL 没有 sched_priority（内核要求
    /// 它是 0），带宽由 deadline_runtime_ns / deadline_period_ns 描述；此时非零的
    /// priority 会被忽略并记一条 warning。
    int priority = 0;

    /// 请求的实时调度策略，只在 priority > 0（或 policy == kDeadline）时生效。
    /// 默认 kFifo 是历史行为：旧调用方只填 priority，语义就是「切 SCHED_FIFO +
    /// sched_priority」。
    RtPolicy policy = RtPolicy::kFifo;

    /// SCHED_DEADLINE 的 runtime 与 period（纳秒）。**隐含 deadline = period**
    /// （周期任务的标准形式，也是执行器唯一能表达的形式）。
    ///
    /// 只在 policy == kDeadline 时使用；两者都必须 > 0，且
    /// `kMinDeadlineRuntimeNs <= runtime <= period`。全 0 表示「没声明」。
    uint64_t deadline_runtime_ns = 0;
    uint64_t deadline_period_ns = 0;

    /// true 时尝试锁定进程内存（防止换页造成的不可预测延迟）。
    /// 进程级、幂等，成功一次即可；受 RLIMIT_MEMLOCK / 工作集配额限制。
    bool lock_memory = false;
};

/// 一次 ApplyToCurrentThread 的**实测**结果。全部为 false 表示「什么都没做成，
/// 但进程照常运行」——这是合法状态。
struct RtStatus {
    /// 亲和性是否已按要求生效（事后查询确认，非 API 返回值）。
    bool affinity_applied = false;

    /// 当前线程实际独占绑定的核号；未独占（绑了多个核、没绑、或查询失败）为 -1。
    /// 即使 affinity_applied=false 也会填写，用于诊断「到底绑到哪了」。
    int core_actual = -1;

    /// 优先级是否已按要求提高（切到了请求的实时类且 sched_priority 相符）。
    bool priority_applied = false;

    /// 设置后的实际 sched_priority。失败时同样填写当前真实值，便于诊断。
    int priority_actual = 0;

    /// 设置后（或调用前）的实测调度策略。kNone = 当前不是实时策略
    /// （SCHED_OTHER / BATCH / IDLE），此时 priority_actual 恒为 0。
    RtPolicy policy_actual = RtPolicy::kNone;

    /// DL 是否已按要求生效：`sched_getattr` 回读 policy == SCHED_DEADLINE **且**
    /// runtime/period 与请求相符。请求 policy != kDeadline 时恒为 false。
    bool deadline_applied = false;

    /// 回读到的 DL 参数（纳秒）。未生效 / 不是 DL 时为 0。
    /// 诊断用：非 root 时可以确认「内核到底有没有接受这三个参数」。
    uint64_t deadline_runtime_actual_ns = 0;
    uint64_t deadline_period_actual_ns = 0;

    /// 应用 DL 失败时的 errno（EPERM=1、EINVAL=22、EBUSY=16、ENOSYS=38）。
    /// 0 表示没失败（含「没请求 DL」）。
    int deadline_error = 0;

    /// 进程内存是否处于锁定状态（含「之前某次调用已经成功」的情形）。
    bool memory_locked = false;

    /// 所有非致命失败、降级、以及「生效了但语义有折扣」的说明
    /// （例如 priority 被 sched_get_priority_max 夹紧），多条以 "; " 连接。
    /// 空字符串 = 全部如请求生效且语义无折扣。
    std::string warning;
};

/// 把**当前线程**按配置设置好，在 RT 线程的入口处调用。不抛异常、不 abort。
///
/// 执行顺序：绑核 → 优先级（或 DL） → 锁内存 → 改名。顺序不构成契约，但绑核放在最前：
/// 它决定线程之后的 cache 归属，越早越省一次迁移。
/// 任何一项失败都只写 warning，后续项继续尝试（一项失败不该拖累另一项）。
///
/// 返回值是「实测结果」，不是「请求被接受」。典型失败：非特权用户设
/// SCHED_FIFO / SCHED_RR / SCHED_DEADLINE -> priority_applied / deadline_applied
/// = false + warning。
RtStatus ApplyToCurrentThread(const RtConfig& cfg);

/// 把**当前线程**切到 SCHED_DEADLINE（runtime/period，隐含 deadline = period）。
///
/// 这是 DL 的**唯一**落地方式：POSIX 的 pthread_attr_t / pthread_setschedparam 只能
/// 表达 sched_priority，装不下这三个参数（实测见文件头）。返回 true 表示内核接受了
/// 参数并完成了准入（EBUSY 也会返回 false，见 *error）。
///
/// 失败时把 errno 写进 *error（可为 nullptr）并返回 false：
///   EPERM  没有 CAP_SYS_NICE（非 root 必然如此，RLIMIT_RTPRIO 对 DL 无效）
///   EBUSY  准入控制失败：runtime/period 之和超过 root domain 的
///          0.95 × CPU 数（`sched_rt_runtime_us / sched_rt_period_us`），
///          或与其它 DL 线程/进程抢同一份带宽
///   EINVAL 参数非法（runtime > period、runtime < 1024 ns、period 不在
///          [sched_deadline_period_min_us, sched_deadline_period_max_us] 内）
///   ENOSYS 本平台/本 libc 没有 sched_setattr（非 Linux，或头文件太旧）
///
/// 不抛异常、不 abort：与 ApplyToCurrentThread 的「失败不致命」同一条约定。
bool SetCurrentThreadDeadline(uint64_t runtime_ns, uint64_t period_ns, int* error);

/// 回读当前线程的 DL 参数（sched_getattr）。
///
/// 返回 true 表示当前线程**确实**是 SCHED_DEADLINE，此时把实测的 runtime/period
/// 写进出参（可为 nullptr）。返回 false 表示不是 DL，或查询失败；此时出参被清 0，
/// *error 只在查询**失败**时非 0（「不是 DL」不是错误）。
bool QueryCurrentThreadDeadline(uint64_t* runtime_ns, uint64_t* period_ns, int* error);

/// 尝试锁定整个进程的内存（POSIX: mlockall(MCL_CURRENT|MCL_FUTURE)）。
///
/// 幂等，进程级，成功一次之后后续调用直接返回 true。失败时把原因写入
/// *error（可为 nullptr）：POSIX 通常是 EPERM/EAGAIN，指向 RLIMIT_MEMLOCK
/// 或 CAP_IPC_LOCK。
/// 成功时会把 *error 清空，因此调用方可以复用同一个 string：「*error 非空」
/// 恒等于「本次没有得到请求的效果」，不需要在每次调用前手动重置。
bool LockProcessMemory(std::string* error);

/// 锁定一段已映射的内存（mlock）。
///
/// 存在的理由：LockProcessMemory 作用于**整个进程**，而调用方常常只关心少数
/// 热缓冲区（SHM 段、环形缓冲、索引表）——本模块不知道哪些是热路径，所以提供
/// 这个更细粒度的原语，语义与 mlockall 一致。
///
/// 受 RLIMIT_MEMLOCK 约束：超出配额时 mlock 返回 ENOMEM，调用方应记 warning
/// 并降级运行，而不是当成致命错误。
///
/// 没有配对的 Unlock：本模块的定位是「进程生命周期内常驻的热缓冲区」，
/// 锁到进程退出由内核回收。若需要锁后释放（例如轮换大缓冲区），请直接调用
/// munlock，不要绕道本模块。
///
/// address 需页对齐以外的偏移也可（内核按页处理），但 bytes 为 0 或
/// address 为空时返回 false。
bool LockMemoryRange(void* address, size_t bytes, std::string* error);

/// 给**当前线程**改名（pthread_setname_np，Linux 上限 15 字节）。
/// 名字只是诊断信息，失败一律非致命；*error 可为 nullptr。
bool SetCurrentThreadName(const std::string& name, std::string* error);

/// 尝试把进程切到高精度定时器模式。返回本次之后是否处于高精度模式（幂等）。
///
/// Linux: 无需操作（nanosleep/clock_nanosleep 直接由 hrtimer 驱动），恒返回 true。
/// 保留接口是为了让调用方的「启动 / 收尾」成对写法跨平台一致。
bool EnableHighResolutionTimers();

/// 撤销一次 EnableHighResolutionTimers。Linux 上没有需要撤销的内核状态，
/// 因此是空操作；未 Enable 过时调用同样安全。
void DisableHighResolutionTimers();

/// 当前线程是否**恰好**被绑定在 core 这一个核上（验证用）。
///
/// 语义是「独占」：亲和性集合必须等于 {core}。绑在 {3,4} 上问 core=3 返回 false
/// ——验证「真的绑住了」这个用途上，独占判定才有意义。
/// 另需注意：这只证明**允许**在 core 上运行，不证明此刻正跑在 core 上；
/// 要后者请用 sched_getcpu。
bool IsCurrentThreadOnCore(int core);

}  // namespace pal
}  // namespace keel
