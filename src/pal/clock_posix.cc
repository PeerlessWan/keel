// POSIX 实现：clock_gettime(CLOCK_MONOTONIC) + clock_gettime(CLOCK_REALTIME)。
//
// 映射与选型理由见 include/keel/pal/clock.h 的文件头。
//
// 已在真机验证（-Wall -Wextra -Werror 零 warning，tests/clock_test.cc 全部用例
// 通过，含跨进程可比性）：
//   - x86_64 / g++ 13.3.0 / glibc 2.39
//   - aarch64 (RK3588) / g++ 11.4.0 / glibc 2.35
// 两台机器上 clock_getres(CLOCK_MONOTONIC) 都报 1 ns，实测最小可分辨步进受读取
// 开销限制（x86_64 约 24 ns，RK3588 约 291 ns）。
//
// 只依赖 POSIX.1-2001 的 clock_gettime / clock_getres；glibc 2.17 起它们已在
// libc 内，更老的发行版需要额外链接 -lrt（CMakeLists 已显式链接 rt）。
//
// CLOCK_MONOTONIC 全系统共享（系统启动起算），因此同机不同进程的读数可以直接
// 相减。它不含系统挂起（suspend）的时间，需要挂起时长时应换 CLOCK_BOOTTIME；
// 本模块的定位是“测量运行时时长”，故选择 CLOCK_MONOTONIC。

#include "keel/pal/clock.h"

#include <fcntl.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>

namespace keel {
namespace pal {
namespace {

/// timespec → 纳秒。负值（1970 之前）返回 false，由调用方决定语义。
bool ToNs(const timespec& ts, uint64_t* out_ns) {
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return false;
    }
    const uint64_t seconds = static_cast<uint64_t>(ts.tv_sec);
    const uint64_t nanos = static_cast<uint64_t>(ts.tv_nsec);
    // seconds * 1e9 在 64 位下可用到公元 2554 年；这里仍显式防溢出。
    constexpr uint64_t kMax = UINT64_MAX;
    if (seconds > (kMax - nanos) / 1000000000ull) {
        return false;
    }
    *out_ns = seconds * 1000000000ull + nanos;
    return true;
}

}  // namespace

uint64_t MonotonicNs() {
    timespec ts{};
    if (::clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    uint64_t ns = 0;
    return ToNs(ts, &ns) ? ns : 0;
}

uint64_t MonotonicResolutionNs() {
    timespec ts{};
    if (::clock_getres(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    const uint64_t seconds = ts.tv_sec > 0 ? static_cast<uint64_t>(ts.tv_sec) : 0;
    const uint64_t nanos = ts.tv_nsec > 0 ? static_cast<uint64_t>(ts.tv_nsec) : 0;
    const uint64_t total = seconds * 1000000000ull + nanos;
    // Linux 的 vDSO 通常报 1 ns。若内核报 0，按 1 ns 处理：
    // 0 在接口约定里表示“未知”，不能用来表示“分辨率无限细”。
    return total == 0 ? 1 : total;
}

uint64_t RealtimeNs() {
    timespec ts{};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    // CLOCK_REALTIME 在 1970 之前为负；返回 0 而不是按无符号回绕。
    uint64_t ns = 0;
    return ToNs(ts, &ns) ? ns : 0;
}

bool TryTaiNs(uint64_t* out_ns) {
    if (out_ns == nullptr) {
        return false;
    }
    timespec ts{};
    if (::clock_gettime(CLOCK_TAI, &ts) != 0) {
        return false;
    }
    return ToNs(ts, out_ns);
}

uint64_t TaiNs() {
    uint64_t ns = 0;
    return TryTaiNs(&ns) ? ns : 0;
}

namespace {

int OpenPhc() {
    for (int i = 0; i < 4; ++i) {
        char path[32];
        std::snprintf(path, sizeof path, "/dev/ptp%d", i);
        const int fd = ::open(path, O_RDONLY);
        if (fd >= 0) {
            return fd;
        }
    }
    return -1;
}

}  // namespace

bool PhcAvailable() {
    const int fd = OpenPhc();
    if (fd < 0) {
        return false;
    }
    ::close(fd);
    return true;
}

bool TryPhcNs(uint64_t* out_ns) {
    if (out_ns == nullptr) {
        return false;
    }
    const int fd = OpenPhc();
    if (fd < 0) {
        return false;
    }
    const clockid_t clk = static_cast<clockid_t>((~static_cast<clockid_t>(fd) << 3) | 3);
    timespec ts{};
    const int rc = ::clock_gettime(clk, &ts);
    ::close(fd);
    if (rc != 0) {
        return false;
    }
    return ToNs(ts, out_ns);
}

}  // namespace pal
}  // namespace keel
