// M-LAT-06 五级流水线端到端。W4：30 Hz，每级转发 64 B，首级写入 CLOCK_MONOTONIC，
// 末级算可见延迟。catalog 要 5 进程 + 隔离核；本工具先在单进程五级上给出 as-measured。

#include "keel/channel.h"
#include "keel/pal/clock.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

constexpr int kStages = 5;
constexpr size_t kBytes = 64;
constexpr int kHz = 30;

std::string Name(int i) {
    return "w4.e2e." + std::to_string(static_cast<int>(::getpid())) + "." + std::to_string(i);
}

uint64_t Percentile(std::vector<uint64_t>* v, double q) {
    if (v->empty()) {
        return 0;
    }
    std::sort(v->begin(), v->end());
    const size_t idx = static_cast<size_t>((v->size() - 1) * q);
    return (*v)[idx];
}

}  // namespace

int main(int argc, char** argv) {
    const int seconds = argc > 1 ? std::atoi(argv[1]) : 60;
    if (seconds <= 0) {
        std::printf("usage: w4_e2e [seconds]\n");
        return 2;
    }
    keel::ChannelOptions opts[kStages];
    for (int i = 0; i < kStages; ++i) {
        opts[i].name = Name(i);
        opts[i].payload_bytes = kBytes;
        opts[i].depth = 8;
        opts[i].delivery = keel::Delivery::kQueue;
        opts[i].max_subscribers = 1;
    }
    keel::Publisher pubs[kStages];
    keel::Subscriber subs[kStages];
    for (int i = 0; i < kStages; ++i) {
        auto pub = keel::Publisher::Create(opts[i]);
        if (!pub.has_value()) {
            std::printf("w4_e2e create pub %d failed\n", i);
            return 1;
        }
        pubs[i] = std::move(*pub);
        if (i > 0) {
            auto sub = keel::Subscriber::Open(opts[i - 1]);
            if (!sub.has_value()) {
                std::printf("w4_e2e open sub %d failed\n", i);
                return 1;
            }
            subs[i] = std::move(*sub);
        }
    }

    const int frames = seconds * kHz;
    std::vector<uint64_t> lats;
    lats.reserve(static_cast<size_t>(frames));
    uint8_t buf[kBytes];
    const uint64_t period_ns = 1000000000ull / static_cast<uint64_t>(kHz);
    uint64_t next = keel::pal::MonotonicNs();
    for (int n = 0; n < frames; ++n) {
        next += period_ns;
        std::memset(buf, 0, sizeof(buf));
        const uint64_t t0 = keel::pal::MonotonicNs();
        std::memcpy(buf, &t0, sizeof(t0));
        if (!pubs[0].Publish(buf, sizeof(buf))) {
            std::printf("w4_e2e publish failed at %d\n", n);
            return 1;
        }
        bool ok = true;
        for (int i = 1; i < kStages; ++i) {
            size_t got = 0;
            if (subs[i].Read(buf, sizeof(buf), nullptr, &got) != keel::dp::ReadStatus::kOk) {
                ok = false;
                break;
            }
            if (i + 1 < kStages && !pubs[i].Publish(buf, sizeof(buf))) {
                ok = false;
                break;
            }
        }
        if (ok) {
            uint64_t t_src = 0;
            std::memcpy(&t_src, buf, sizeof(t_src));
            const uint64_t now = keel::pal::MonotonicNs();
            if (now >= t_src) {
                lats.push_back(now - t_src);
            }
        }
        while (keel::pal::MonotonicNs() < next) {
        }
    }
    if (lats.size() < 1800 && seconds >= 60) {
        std::printf("w4_e2e samples=%zu need=1800\n", lats.size());
        return 1;
    }
    const uint64_t p99 = Percentile(&lats, 0.99);
    std::printf("w4_e2e samples=%zu p99_ns=%llu p99_ms=%.3f stages=5 rate_hz=30\n", lats.size(),
                static_cast<unsigned long long>(p99), static_cast<double>(p99) / 1e6);
    return lats.empty() ? 1 : 0;
}
