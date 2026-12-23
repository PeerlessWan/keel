// 产品时间域。不自研 gPTP；TAI 由外部 linuxptp 驯服 CLOCK_TAI。
// 无 CLOCK_TAI 时 pal::TaiNs 返回 0，不再回退墙钟。

#pragma once

#include "keel/pal/clock.h"

#include <cstdint>

namespace keel {

enum class TimeDomain : uint32_t {
    kMonotonic = 0,
    kRealtime = 1,
    kTai = 2,
};

inline uint32_t ClockId(TimeDomain domain) { return static_cast<uint32_t>(domain); }

inline TimeDomain TimeDomainFromName(const char* name) {
    if (name != nullptr && name[0] == 't' && name[1] == 'a' && name[2] == 'i' && name[3] == '\0') {
        return TimeDomain::kTai;
    }
    if (name != nullptr && name[0] == 'r') {
        return TimeDomain::kRealtime;
    }
    return TimeDomain::kMonotonic;
}

inline uint64_t NowInDomain(TimeDomain domain) {
    switch (domain) {
        case TimeDomain::kTai:
            return pal::TaiNs();
        case TimeDomain::kRealtime:
            return pal::RealtimeNs();
        case TimeDomain::kMonotonic:
        default:
            return pal::MonotonicNs();
    }
}

}  // namespace keel
