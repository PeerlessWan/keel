// QNX 实时调度骨架。绑核走 runmask；SCHED_DEADLINE 不存在，返回失败可诊断。
#include "keel/pal/rt.h"

#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <string>

#if defined(__QNX__)
#include <sys/neutrino.h>
#endif

namespace keel {
namespace pal {
namespace {

std::atomic<bool> g_memory_locked{false};

}  // namespace

RtStatus ApplyToCurrentThread(const RtConfig& cfg) {
    RtStatus status;
#if defined(__QNX__)
    if (cfg.core >= 0) {
        unsigned runmask = 1u << static_cast<unsigned>(cfg.core);
        const int rc = ThreadCtl(_NTO_TCTL_RUNMASK, &runmask);
        status.affinity_applied = rc != -1;
        if (!status.affinity_applied) {
            status.warning = "ThreadCtl RUNMASK 失败";
        }
    }
    if (cfg.priority > 0 && cfg.policy != RtPolicy::kNone && cfg.policy != RtPolicy::kDeadline) {
        sched_param request{};
        request.sched_priority = cfg.priority;
        const int policy = cfg.policy == RtPolicy::kRr ? SCHED_RR : SCHED_FIFO;
        const int rc = ::pthread_setschedparam(::pthread_self(), policy, &request);
        status.priority_applied = rc == 0;
        if (rc != 0 && status.warning.empty()) {
            status.warning = "pthread_setschedparam 失败";
        }
    }
    if (cfg.policy == RtPolicy::kDeadline && status.warning.empty()) {
        status.warning = "QNX 无 SCHED_DEADLINE";
    }
#else
    (void)cfg;
    status.warning = "非 QNX 构建";
#endif
    if (cfg.lock_memory) {
        std::string error;
        status.memory_locked = LockProcessMemory(&error);
        if (!status.memory_locked && status.warning.empty()) {
            status.warning = error;
        }
    }
    return status;
}

bool SetCurrentThreadDeadline(uint64_t, uint64_t, int* error) {
    if (error != nullptr) {
        *error = ENOSYS;
    }
    return false;
}

bool QueryCurrentThreadDeadline(uint64_t* runtime_ns, uint64_t* period_ns, int* error) {
    if (runtime_ns != nullptr) {
        *runtime_ns = 0;
    }
    if (period_ns != nullptr) {
        *period_ns = 0;
    }
    if (error != nullptr) {
        *error = ENOSYS;
    }
    return false;
}

bool LockProcessMemory(std::string* error) {
    if (g_memory_locked.load()) {
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }
    if (::mlockall(MCL_CURRENT | MCL_FUTURE) != 0) {
        if (error != nullptr) {
            *error = "mlockall 失败";
        }
        return false;
    }
    g_memory_locked.store(true);
    if (error != nullptr) {
        error->clear();
    }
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
        if (error != nullptr) {
            *error = "mlock 失败";
        }
        return false;
    }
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
#if defined(__QNX__)
    const int rc = ::pthread_setname_np(::pthread_self(), name.c_str());
    if (rc != 0) {
        if (error != nullptr) {
            *error = "pthread_setname_np 失败";
        }
        return false;
    }
    return true;
#else
    if (error != nullptr) {
        *error = "非 QNX 构建";
    }
    return false;
#endif
}

bool EnableHighResolutionTimers() { return true; }

void DisableHighResolutionTimers() {}

bool IsCurrentThreadOnCore(int core) {
    if (core < 0) {
        return false;
    }
#if defined(__QNX__)
    unsigned runmask = 0;
    if (ThreadCtl(_NTO_TCTL_RUNMASK_GET_AND_SET, &runmask) == -1) {
        return false;
    }
    return runmask == (1u << static_cast<unsigned>(core));
#else
    (void)core;
    return false;
#endif
}

}  // namespace pal
}  // namespace keel
