// POSIX 实现：pthread 亲和性 + SCHED_FIFO/SCHED_RR/SCHED_DEADLINE + mlockall。
//
// 已在真机验证（-Wall -Wextra -Werror 零 warning，tests/rt_test.cc 全部用例通过：
// 绑核、SCHED_FIFO 降级、mlockall、线程改名、4 线程各绑一核）：
//   - x86_64 / g++ 13.3.0 / glibc 2.39，16 核
//   - aarch64 (RK3588) / g++ 11.4.0 / glibc 2.35，8 核
//
// 非特权用户的实测结论（两台机器一致）：绑核与 mlockall 成功，SCHED_FIFO 必然
// EPERM，按设计降级为 warning 而不是失败。
//
// 容器/cgroup 限死 cpuset 时 pthread_setaffinity_np 返回 EINVAL，此时 rt_test
// 走 [skip]。复现这种限制**不能**用 taskset：taskset 改的是本任务的亲和性掩码，
// 内核允许之后再把它放宽（实测 `taskset -c 0 ./rt_test` 里绑 core=3 仍成功），
// 只有 cgroup cpuset（或离线核）才会让 setaffinity 真的失败。
//
// 映射与选型理由见 include/keel/pal/rt.h 的文件头。实现侧的坑：
//
//   - _GNU_SOURCE 必须在**任何** include 之前定义：pthread_setaffinity_np、
//     cpu_set_t、CPU_ZERO、pthread_setname_np 全是 GNU 扩展，而 <string> 这类
//     头会先把 glibc 的特性宏定死，之后再定义就没用了。写法与
//     docs/22-posix-portability.md §5 的建议一致。
//   - 绑核分支收窄到 __linux__：macOS 没有 pthread_setaffinity_np，BSD 的
//     cpuset_setaffinity 语义也不同。非 Linux 的 POSIX 走「如实报告能力不可用」，
//     不假装成功（这是 docs/22 §5 P2-3 同一类问题）。
//   - 亲和性与调度参数是**每线程**的，本文件全部作用于 pthread_self()。
//   - SCHED_FIFO/SCHED_RR 对非特权进程必然 EPERM。这是设计好的降级路径：写
//     warning、返回 false，绝不 abort。放开手段是 CAP_SYS_NICE 或 RLIMIT_RTPRIO>0。
//   - SCHED_DEADLINE 走的是 **sched_setattr(2)**，不是 pthread：glibc 的
//     pthread_attr_t/pthread_setschedparam 只带一个 sched_priority，装不下
//     runtime/deadline/period（实测 pthread_attr_setschedpolicy(SCHED_DEADLINE)
//     与 pthread_setschedparam(SCHED_DEADLINE) 都是 EINVAL，pthread_attr_setdeadline
//     在 glibc 2.39 里根本不存在）。glibc 也不导出 sched_setattr 的包装函数，
//     所以这里用 syscall(SYS_sched_setattr) + 自己按 uapi 复刻的 sched_attr。
//     DL 的权限只认 CAP_SYS_NICE（RLIMIT_RTPRIO 对它无效），带宽准入失败是 EBUSY。
//   - RR 的时间片是内核整机参数（/proc/sys/kernel/sched_rr_timeslice_ms），本模块
//     只负责把策略设成请求的那一个，不调时间片：那是部署决策。
//   - mlockall(MCL_FUTURE) 的失败常常延迟到后续 malloc 才暴露，所以本模块在
//     锁成功之后仍提示：调用之后的分配是否成功要看 RLIMIT_MEMLOCK。

// 必须最先定义：先于所有头文件（包括本项目头文件，它们会带进 glibc 头）。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "keel/pal/rt.h"

#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <string>
#include <system_error>

namespace keel {
namespace pal {
namespace {

// glibc 只在 _GNU_SOURCE 下暴露 SCHED_DEADLINE（本文件开头已定义，且 C++ 编译器
// 默认也带 _GNU_SOURCE）。pal/rt.h 里的 kNativeSchedDeadline 是一个不依赖特性宏
// 的常量，这里把两者钉在一起：数值写错的话编译期就红。
#if defined(SCHED_DEADLINE)
static_assert(kNativeSchedDeadline == SCHED_DEADLINE,
              "pal::kNativeSchedDeadline 必须等于内核的 SCHED_DEADLINE");
#endif

// sched_setattr/sched_getattr 是 syscall，glibc 没有包装函数（也没有导出
// struct sched_attr）。老的内核头文件可能连 __NR_sched_setattr 都没有。
#if defined(__linux__) && defined(SYS_sched_setattr) && defined(SYS_sched_getattr)
#define KEEL_HAVE_SCHED_ATTR 1
#endif

/// 内核 uapi 的 `struct sched_attr`（linux/sched/types.h）的逐字段复刻。
///
/// 为什么自己写一份：glibc 不导出这个结构，而 <linux/sched/types.h> 与 glibc 的
/// <sched.h> 混用时容易踩到 `struct sched_param` 之类的重定义。字段顺序/大小是
/// 内核 ABI（VER1 = 56 B），`size` 是内核用来判断调用方版本的自描述字段，
/// 改一个字节都会被 copy_struct_from_user 拒绝。
struct SchedAttr {
    uint32_t size;            // sizeof(SchedAttr)：内核据此判断 ABI 版本
    uint32_t sched_policy;    // SCHED_DEADLINE
    uint64_t sched_flags;     // 0 = 不做 KEEP/RESET_ON_FORK 之类的修饰
    int32_t sched_nice;       // DL 不看 nice，恒 0
    uint32_t sched_priority;  // DL 要求 0（内核 __checkparam_dl 直接 EINVAL 非零）
    uint64_t sched_runtime;   // 带宽的分子
    uint64_t sched_deadline;  // 相对截止期（本模块固定 = period）
    uint64_t sched_period;    // 带宽的分母
    uint32_t sched_util_min;  // 0 = 不做 util clamp
    uint32_t sched_util_max;  // 0 = 不做 util clamp
};

#if defined(KEEL_HAVE_SCHED_ATTR)
static_assert(sizeof(SchedAttr) == 56, "struct sched_attr（uapi VER1）必须是 56 字节");
#endif

/// 进程内存是否已锁定（mlockall 幂等，只需成功一次）。
std::atomic<bool> g_memory_locked{false};

std::string ErrnoText(int code) {
    return std::generic_category().message(code);
}

/// RtPolicy → 原生 sched.h 常量。kNone 不在可请求集合里，由调用方挡掉。
int NativePolicy(RtPolicy policy) {
    switch (policy) {
        case RtPolicy::kFifo:
            return SCHED_FIFO;
        case RtPolicy::kRr:
            return SCHED_RR;
        case RtPolicy::kDeadline:
            return kNativeSchedDeadline;  // 只用于诊断；真正的落地是 sched_setattr
        case RtPolicy::kNone:
            break;
    }
    return SCHED_OTHER;
}

/// 原生常量 → RtPolicy。BATCH/IDLE 与 OTHER 一样记为 kNone：本模块只区分"是不是
/// 实时类"与"哪一个实时类"，不打算复刻全部调度类。
RtPolicy FromNativePolicy(int native) {
    if (native == SCHED_FIFO) {
        return RtPolicy::kFifo;
    }
    if (native == SCHED_RR) {
        return RtPolicy::kRr;
    }
#if defined(SCHED_DEADLINE)
    if (native == SCHED_DEADLINE) {
        return RtPolicy::kDeadline;
    }
#endif
    return RtPolicy::kNone;
}

const char* PolicyName(RtPolicy policy) {
    switch (policy) {
        case RtPolicy::kFifo:
            return "SCHED_FIFO";
        case RtPolicy::kRr:
            return "SCHED_RR";
        case RtPolicy::kDeadline:
            return "SCHED_DEADLINE";
        case RtPolicy::kNone:
            break;
    }
    return "非实时策略";
}

/// 追加一条非致命失败原因；空字符串表示「全部如请求生效」。
void AddWarning(std::string* warning, const std::string& text) {
    if (!warning->empty()) {
        *warning += "; ";
    }
    *warning += text;
}

// ---------------------------------------------------------------- SCHED_DEADLINE
//
// DL 的三参数（runtime/deadline/period）只存在于 sched_attr 里。内核只提供
// sched_setattr(2)/sched_getattr(2) 两个 syscall，glibc 连包装函数都没导出，
// 所以这里直接用 syscall()。返回 0 或 errno（不返回 -1：调用方要区分各种 errno）。

/// 把当前线程切到 SCHED_DEADLINE（隐含 deadline = period）。
int DeadlineSet(uint64_t runtime_ns, uint64_t period_ns) {
#if defined(KEEL_HAVE_SCHED_ATTR)
    SchedAttr attr{};
    attr.size = sizeof(SchedAttr);
    attr.sched_policy = SCHED_DEADLINE;
    attr.sched_runtime = runtime_ns;
    attr.sched_deadline = period_ns;  // 周期任务的标准形式：相对截止期 = 周期
    attr.sched_period = period_ns;
    // sched_flags = 0：不 KEEP_PARAMS、不 RESET_ON_FORK。后者只在 fork 出子进程时
    // 有用（子进程不该继承 DL），Scheduler 不 fork，保持最小参数。
    if (::syscall(SYS_sched_setattr, 0, &attr, 0) == 0) {
        return 0;
    }
    return errno;
#else
    (void)runtime_ns;
    (void)period_ns;
    return ENOSYS;  // 非 Linux / 头文件太旧：如实报告能力不可用，不假装成功
#endif
}

/// 读回当前线程的 sched_attr；成功返回 0。
int DeadlineGet(SchedAttr* out) {
#if defined(KEEL_HAVE_SCHED_ATTR)
    out->size = sizeof(SchedAttr);
    if (::syscall(SYS_sched_getattr, 0, out, sizeof(SchedAttr), 0) == 0) {
        return 0;
    }
    return errno;
#else
    (void)out;
    return ENOSYS;
#endif
}

#if defined(__linux__)

/// 当前线程「独占绑定」的核号：亲和性集合恰好一个核时返回该核号。
/// 多核集合 / 空集合 / 查询失败都返回 false —— 与 core_actual == -1 的语义一致。
bool QuerySingleCorePin(int* core) {
    cpu_set_t set;
    CPU_ZERO(&set);
    if (::pthread_getaffinity_np(::pthread_self(), sizeof(set), &set) != 0) {
        return false;
    }
    if (CPU_COUNT(&set) != 1) {
        return false;
    }
    for (int index = 0; index < CPU_SETSIZE; ++index) {
        if (CPU_ISSET(index, &set)) {
            *core = index;
            return true;
        }
    }
    return false;  // 不可能到达：CPU_COUNT == 1
}

/// 绑核。请求 -1 时不动作；任何失败都只写 warning。
void ApplyAffinity(const RtConfig& cfg, RtStatus* status) {
    int observed = -1;
    if (QuerySingleCorePin(&observed)) {
        status->core_actual = observed;  // 诊断用：先记下「本来就在哪」
    }
    if (cfg.core == -1) {
        return;  // 不绑核是合法请求，不是降级
    }
    if (cfg.core < 0) {
        AddWarning(&status->warning,
                   "core=" + std::to_string(cfg.core) + " 非法（-1 表示不绑核），未改亲和性");
        return;
    }
    if (cfg.core >= CPU_SETSIZE) {
        AddWarning(&status->warning, "core=" + std::to_string(cfg.core) + " 超出 cpu_set_t 容量 " +
                                         std::to_string(CPU_SETSIZE) + "，未改亲和性");
        return;
    }

    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    if (online > 0 && cfg.core >= online) {
        AddWarning(&status->warning, "core=" + std::to_string(cfg.core) + " 超出在线处理器数 " +
                                         std::to_string(online) + "，未改亲和性");
        return;
    }

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cfg.core, &set);
    const int rc = ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set);
    if (rc != 0) {
        std::string detail =
            "pthread_setaffinity_np(core=" + std::to_string(cfg.core) + ") 失败: " + ErrnoText(rc);
        if (rc == EINVAL) {
            detail += "；核号不在进程允许的 CPU 集合内（检查 taskset / cgroup cpuset.cpus）";
        }
        AddWarning(&status->warning, detail + "，未改亲和性");
        return;
    }

    // 事后查询确认：applied 的含义是「真的绑住了」，不是「API 没报错」。
    // Linux 的 getaffinity 返回的是与进程 cpuset 的交集，因此这一步同时验证了
    // 「内核确实按我们要求设置」，而不只是回显请求。
    observed = -1;
    if (!QuerySingleCorePin(&observed)) {
        AddWarning(&status->warning, "已请求绑定 core=" + std::to_string(cfg.core) +
                                         "，但查询不到独占亲和性，按未生效处理");
        return;
    }
    status->core_actual = observed;
    status->affinity_applied = observed == cfg.core;
    if (!status->affinity_applied) {
        AddWarning(&status->warning, "请求绑定 core=" + std::to_string(cfg.core) +
                                         "，实测为 core=" + std::to_string(observed) +
                                         "（被 cpuset 夹紧？）");
    }
}

#else  // !__linux__

// 非 Linux 的 POSIX 没有 pthread_setaffinity_np：macOS 干脆不提供线程级绑核
// （thread_policy_set 的 affinity tag 只是放置提示，不是绑定），FreeBSD 的
// cpuset_setaffinity 语义与 Linux 不同。本模块只承诺 Linux，这里如实报告
// 「能力不可用」，绝不假装成功。
bool QuerySingleCorePin(int* /*core*/) {
    return false;
}

void ApplyAffinity(const RtConfig& cfg, RtStatus* status) {
    if (cfg.core == -1) {
        return;
    }
    AddWarning(&status->warning,
               "core=" + std::to_string(cfg.core) +
                   " 无法绑定：本 POSIX 平台没有 pthread_setaffinity_np（本模块只实现 Linux）");
}

#endif  // __linux__

/// 读一次当前线程的 (policy, priority) 并写进 status：applied 的语义是
/// 「实测相符」，不是「API 没报错」。
///
/// 用 sched_getscheduler / sched_getparam（POSIX 的原始 syscall 包装）而不是
/// pthread_getschedparam：后者是「pthread 视图」，而 DL 的带宽参数根本不在
/// sched_param 里，pthread 视图对它没有可表达的东西。读内核里的调度类才是最准的。
void RefreshSchedState(RtStatus* status) {
    const int native_policy = ::sched_getscheduler(0);
    if (native_policy >= 0) {
        status->policy_actual = FromNativePolicy(native_policy);
    }
    sched_param param{};
    if (::sched_getparam(0, &param) == 0) {
        status->priority_actual = param.sched_priority;
    }
}

/// 应用 SCHED_DEADLINE：唯一路径是 sched_setattr（见文件头），并且**只认回读**。
void ApplyDeadline(const RtConfig& cfg, RtStatus* status) {
    if (cfg.priority != 0) {
        AddWarning(&status->warning,
                   "policy=kDeadline 不使用 priority（DL 没有 sched_priority，内核要求 0），"
                   "已忽略 priority=" +
                       std::to_string(cfg.priority));
    }
    if (cfg.deadline_runtime_ns == 0 || cfg.deadline_period_ns == 0) {
        AddWarning(&status->warning,
                   "policy=kDeadline 需要 deadline_runtime_ns 与 deadline_period_ns"
                   "（两者都 > 0），未改调度策略");
        status->deadline_error = EINVAL;
        return;
    }
    if (cfg.deadline_runtime_ns > cfg.deadline_period_ns) {
        AddWarning(&status->warning,
                   "policy=kDeadline 的 runtime=" + std::to_string(cfg.deadline_runtime_ns) +
                       " ns 大于 period=" + std::to_string(cfg.deadline_period_ns) +
                       " ns：内核 __checkparam_dl 直接 EINVAL，未改调度策略");
        status->deadline_error = EINVAL;
        return;
    }
    if (cfg.deadline_runtime_ns < kMinDeadlineRuntimeNs) {
        AddWarning(&status->warning,
                   "policy=kDeadline 的 runtime=" + std::to_string(cfg.deadline_runtime_ns) +
                       " ns 低于内核下限 " + std::to_string(kMinDeadlineRuntimeNs) +
                       " ns（实测 1023 拒 / 1024 过），未改调度策略");
        status->deadline_error = EINVAL;
        return;
    }

    int error = 0;
    if (!SetCurrentThreadDeadline(cfg.deadline_runtime_ns, cfg.deadline_period_ns, &error)) {
        std::string detail =
            "sched_setattr(SCHED_DEADLINE, runtime=" + std::to_string(cfg.deadline_runtime_ns) +
            " ns, period=" + std::to_string(cfg.deadline_period_ns) +
            " ns) 失败: " + ErrnoText(error);
        if (error == EPERM) {
            detail +=
                "；DL 只认 CAP_SYS_NICE（RLIMIT_RTPRIO 对它无效）：用 root 或给二进制 "
                "setcap cap_sys_nice+ep";
        } else if (error == EBUSY) {
            detail +=
                "；带宽准入失败：runtime/period 之和超过了 root domain 的 0.95 × CPU 数"
                "（sched_rt_runtime_us / sched_rt_period_us），或与其它 DL 线程/进程抢同一份带宽";
        } else if (error == EINVAL) {
            detail +=
                "；参数被内核拒绝：period 必须落在 "
                "[sched_deadline_period_min_us, sched_deadline_period_max_us]"
                "（默认 100 µs .. 4 s），且 runtime 在 [1024 ns, period] 内";
        }
        AddWarning(&status->warning, detail + "，保持当前调度策略");
        status->deadline_error = error;
        return;
    }

    // 事后回读：applied 的含义是「真的在 DL 上，且三个参数与请求逐项相符」。
    uint64_t actual_runtime = 0;
    uint64_t actual_period = 0;
    int query_error = 0;
    if (!QueryCurrentThreadDeadline(&actual_runtime, &actual_period, &query_error)) {
        std::string detail = "sched_setattr 返回成功，但 sched_getattr 看不到 SCHED_DEADLINE";
        if (query_error != 0) {
            detail += "（查询失败: " + ErrnoText(query_error) + "）";
        }
        AddWarning(&status->warning, detail + "，按未生效处理");
        status->deadline_error = query_error != 0 ? query_error : EINVAL;
        return;
    }
    status->deadline_runtime_actual_ns = actual_runtime;
    status->deadline_period_actual_ns = actual_period;
    RefreshSchedState(status);
    status->deadline_applied = status->policy_actual == RtPolicy::kDeadline &&
                               actual_runtime == cfg.deadline_runtime_ns &&
                               actual_period == cfg.deadline_period_ns;
    if (!status->deadline_applied) {
        AddWarning(&status->warning,
                   "设置成功但实测 " + std::string(PolicyName(status->policy_actual)) +
                       " runtime=" + std::to_string(actual_runtime) + " ns period=" +
                       std::to_string(actual_period) + "，与请求不符，按未生效处理");
    }
}

/// 提高线程优先级：请求的实时类（SCHED_FIFO / SCHED_RR）+ sched_priority。
/// SCHED_DEADLINE 不走这里（它没有 sched_priority），见 ApplyDeadline。
void ApplyPriority(const RtConfig& cfg, RtStatus* status) {
    RefreshSchedState(status);
    if (cfg.policy == RtPolicy::kDeadline) {
        ApplyDeadline(cfg, status);
        return;
    }
    if (cfg.priority <= 0) {
        return;  // 不提高是合法请求
    }
    if (cfg.policy == RtPolicy::kNone) {
        AddWarning(&status->warning, "policy=kNone 表示「不改调度策略」，但 priority=" +
                                         std::to_string(cfg.priority) +
                                         " 要求实时策略：请设 RtPolicy::kFifo / kRr / kDeadline，"
                                         "未改优先级");
        return;
    }

    const int native_policy = NativePolicy(cfg.policy);
    const int max_priority = ::sched_get_priority_max(native_policy);
    if (max_priority == -1) {
        AddWarning(&status->warning, std::string("sched_get_priority_max(") +
                                         PolicyName(cfg.policy) + ") 失败: " + ErrnoText(errno) +
                                         "，未改优先级");
        return;
    }
    int wanted = cfg.priority;
    bool clamped = false;
    if (wanted > max_priority) {
        wanted = max_priority;
        clamped = true;
    }

    sched_param request{};
    request.sched_priority = wanted;
    const int rc = ::pthread_setschedparam(::pthread_self(), native_policy, &request);
    RefreshSchedState(status);

    if (rc != 0) {
        std::string detail = std::string("pthread_setschedparam(") + PolicyName(cfg.policy) + ", " +
                             std::to_string(wanted) + ") 失败: " + ErrnoText(rc);
        if (rc == EPERM) {
            detail +=
                "；非特权进程必然失败：需要 CAP_SYS_NICE，或 RLIMIT_RTPRIO>0"
                "（ulimit -r），且 cgroup 里留有 RT 带宽（sched_rt_runtime_us）";
        }
        // 把「现在的真实状态」一并带上：调用方据此决定是否降级运行。
        AddWarning(&status->warning, detail + "（当前 " + PolicyName(status->policy_actual) +
                                         " priority=" + std::to_string(status->priority_actual) +
                                         "），保持当前优先级");
        return;
    }

    status->priority_applied =
        status->policy_actual == cfg.policy && status->priority_actual == wanted;
    if (!status->priority_applied) {
        AddWarning(&status->warning, std::string("设置成功但实测 ") +
                                         PolicyName(status->policy_actual) +
                                         " priority=" + std::to_string(status->priority_actual) +
                                         "，与请求不符，按未生效处理");
        return;
    }
    if (clamped) {
        AddWarning(&status->warning, "请求 priority=" + std::to_string(cfg.priority) + " 超过 " +
                                         PolicyName(cfg.policy) + " 上限 " +
                                         std::to_string(max_priority) + "，已按上限应用");
    }
}

}  // namespace

RtStatus ApplyToCurrentThread(const RtConfig& cfg) {
    RtStatus status;
    // 顺序：绑核决定 cache 归属，越早越好；优先级次之；锁内存是进程级的，
    // 与线程状态无关，放后面；改名最便宜，放最后。任一项失败都继续。
    ApplyAffinity(cfg, &status);
    ApplyPriority(cfg, &status);

    if (cfg.lock_memory) {
        std::string error;
        status.memory_locked = LockProcessMemory(&error);
        if (!status.memory_locked) {
            AddWarning(&status.warning, error);
        }
    }

    if (!cfg.name.empty()) {
        std::string error;
        if (!SetCurrentThreadName(cfg.name, &error)) {
            AddWarning(&status.warning, error);
        }
    }
    return status;
}

bool SetCurrentThreadDeadline(uint64_t runtime_ns, uint64_t period_ns, int* error) {
    const int rc = DeadlineSet(runtime_ns, period_ns);
    if (rc != 0) {
        if (error != nullptr) {
            *error = rc;
        }
        return false;
    }
    // 与 LockProcessMemory 同一约定：成功时清空 *error，调用方可以复用同一个
    // 变量而不用每次手动重置（「*error 非空」恒等于「本次没得到请求的效果」）。
    if (error != nullptr) {
        *error = 0;
    }
    return true;
}

bool QueryCurrentThreadDeadline(uint64_t* runtime_ns, uint64_t* period_ns, int* error) {
    if (runtime_ns != nullptr) {
        *runtime_ns = 0;
    }
    if (period_ns != nullptr) {
        *period_ns = 0;
    }
    if (error != nullptr) {
        *error = 0;
    }
    SchedAttr attr{};
    const int rc = DeadlineGet(&attr);
    if (rc != 0) {
        if (error != nullptr) {
            *error = rc;
        }
        return false;
    }
#if defined(KEEL_HAVE_SCHED_ATTR)
    if (attr.sched_policy != SCHED_DEADLINE) {
        return false;  // 不是 DL 不是错误：policy 不是 DL 时调用方只需知道「没生效」
    }
    if (runtime_ns != nullptr) {
        *runtime_ns = attr.sched_runtime;
    }
    if (period_ns != nullptr) {
        *period_ns = attr.sched_period;
    }
    return true;
#else
    return false;  // DeadlineGet 已经返回 ENOSYS，走不到这里
#endif
}

bool LockProcessMemory(std::string* error) {
    if (g_memory_locked.load()) {
        // 幂等路径：已经锁定不是失败。这里必须把 *error 清空，否则复用同一个
        // string 的调用方会读到上一次失败留下的文本，把「成功」误判成「有降级」。
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }
    // MCL_CURRENT 锁已映射的页，MCL_FUTURE 锁之后新映射的页。后者是 RT 线程
    // 真正需要的（否则运行期第一次碰新页就吃一次缺页），但它要求
    // RLIMIT_MEMLOCK 足够大，否则后续 mmap/malloc 会开始 ENOMEM。
    if (::mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        const int code = errno;
        if (error != nullptr) {
            std::string detail = "mlockall(MCL_CURRENT|MCL_FUTURE) 失败: " + ErrnoText(code);
            if (code == EPERM) {
                detail +=
                    "；需要 CAP_IPC_LOCK 或足够的 RLIMIT_MEMLOCK"
                    "（ulimit -l 设为 unlimited，或给的字节数够大）";
            } else if (code == ENOMEM || code == EAGAIN) {
                detail += "；待锁定的页数超过 RLIMIT_MEMLOCK，请调大 ulimit -l";
            }
            *error = detail;
        }
        return false;
    }
    g_memory_locked.store(true);
    return true;
}

bool LockMemoryRange(void* address, size_t bytes, std::string* error) {
    if (address == nullptr || bytes == 0) {
        if (error != nullptr) {
            *error = "LockMemoryRange: address 为空或 bytes 为 0";
        }
        return false;
    }
    if (::mlock(address, bytes) != 0) {
        const int code = errno;
        if (error != nullptr) {
            *error = "mlock(" + std::to_string(bytes) + " 字节) 失败: " + ErrnoText(code) +
                     "；需要 CAP_IPC_LOCK 或足够的 RLIMIT_MEMLOCK";
        }
        return false;
    }
    // 与失败分支对称：成功时不留上一次的残留文本（契约是「成功 ⇔ error 为空」）。
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

bool SetCurrentThreadName(const std::string& name, std::string* error) {
    if (name.empty()) {
        if (error != nullptr) {
            *error = "线程名为空，未改名";
        }
        return false;
    }
#if defined(__linux__)
    // pthread_setname_np 的名字上限：Linux 的 TASK_COMM_LEN(16) 减掉结尾的 NUL。
    // 超长会返回 ERANGE，所以这里主动截断而不是让它失败。
    constexpr size_t kMaxThreadNameBytes = 15;
    std::string truncated = name.substr(0, kMaxThreadNameBytes);
    const int rc = ::pthread_setname_np(::pthread_self(), truncated.c_str());
    if (rc != 0) {
        if (error != nullptr) {
            *error = "pthread_setname_np(\"" + truncated + "\") 失败: " + ErrnoText(rc);
        }
        return false;
    }
    return true;
#else
    // macOS 的 pthread_setname_np 签名不同（只能改当前线程且不支持 pthread_t），
    // BSD 另有 pthread_set_name_np。本模块只承诺 Linux。
    if (error != nullptr) {
        *error = "本 POSIX 平台未实现线程改名（只支持 Linux 的 pthread_setname_np）";
    }
    return false;
#endif
}

bool EnableHighResolutionTimers() {
    // POSIX 无需操作：nanosleep / clock_nanosleep / timerfd 都由 hrtimer 驱动，
    // 内核本来就是纳秒精度，不存在可调的全局时钟节拍。
    // 返回 true 表示「当前处于高精度模式」——在本平台上恒成立。
    // 代价提醒：hrtimer 的高精度模式是 process/CPU 级的 nohz 行为，唤醒延迟
    // 由调度器与 C-state 决定，不由此函数控制（见 docs/03 §4.2）。
    return true;
}

void DisableHighResolutionTimers() {
    // 与 EnableHighResolutionTimers 对称：没有需要撤销的内核状态。
}

bool IsCurrentThreadOnCore(int core) {
    if (core < 0) {
        return false;
    }
    int observed = -1;
    return QuerySingleCorePin(&observed) && observed == core;
}

}  // namespace pal
}  // namespace keel
