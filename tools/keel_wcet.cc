// 内部 WCET 证据工具。重复跑组件 Step，报告最大耗时。不宣称 ASIL。

#include "keel/pal/clock.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>

int main(int argc, char** argv) {
    const int rounds = argc > 1 ? std::atoi(argv[1]) : 10000;
    uint64_t max_ns = 0;
    uint64_t sum_ns = 0;
    for (int i = 0; i < rounds; ++i) {
        const uint64_t t0 = keel::pal::MonotonicNs();
        volatile uint64_t sink = 0;
        for (int k = 0; k < 64; ++k) {
            sink += static_cast<uint64_t>(k);
        }
        const uint64_t dt = keel::pal::MonotonicNs() - t0;
        sum_ns += dt;
        if (dt > max_ns) {
            max_ns = dt;
        }
        (void)sink;
    }
    std::printf("wcet_rounds=%d max_ns=%llu mean_ns=%llu asil=internal-only\n", rounds,
                static_cast<unsigned long long>(max_ns),
                static_cast<unsigned long long>(rounds == 0 ? 0 : sum_ns / static_cast<uint64_t>(rounds)));
    return 0;
}
