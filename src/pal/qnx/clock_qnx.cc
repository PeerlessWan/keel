// QNX 时钟。没有 CLOCK_TAI 时 TryTaiNs 失败，不回退墙钟或单调钟。
#include "keel/pal/clock.h"

#include <time.h>

#include <cstdint>

namespace keel {
namespace pal {
namespace {

bool ToNs(const timespec& ts, uint64_t* out_ns) {
    if (ts.tv_sec < 0 || ts.tv_nsec < 0) {
        return false;
    }
    const uint64_t seconds = static_cast<uint64_t>(ts.tv_sec);
    const uint64_t nanos = static_cast<uint64_t>(ts.tv_nsec);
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
    return total == 0 ? 1 : total;
}

uint64_t RealtimeNs() {
    timespec ts{};
    if (::clock_gettime(CLOCK_REALTIME, &ts) != 0) {
        return 0;
    }
    uint64_t ns = 0;
    return ToNs(ts, &ns) ? ns : 0;
}

bool TryTaiNs(uint64_t* out_ns) {
    if (out_ns == nullptr) {
        return false;
    }
#ifdef CLOCK_TAI
    timespec ts{};
    if (::clock_gettime(CLOCK_TAI, &ts) != 0) {
        return false;
    }
    return ToNs(ts, out_ns);
#else
    return false;
#endif
}

uint64_t TaiNs() {
    uint64_t ns = 0;
    return TryTaiNs(&ns) ? ns : 0;
}

bool PhcAvailable() { return false; }

bool TryPhcNs(uint64_t* out_ns) {
    (void)out_ns;
    return false;
}

}  // namespace pal
}  // namespace keel
