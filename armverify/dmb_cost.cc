// dmb ishld 的裸成本：同一段 1 KB memcpy 循环，带/不带屏障交替各跑 N 次。
// 这是 lvis_test 口径之外的交叉验证——把环的记账、Publish 都拿掉，只看
// 「1 KB 拷贝」与「1 KB 拷贝 + LoadLoad 屏障」的差。
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <vector>

namespace {

uint64_t NowNs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

inline void DmbIshld() {
    asm volatile("dmb ishld" ::: "memory");
}

volatile uint64_t g_sink = 0;

}  // namespace

int main(int argc, char** argv) {
    const long n = argc > 1 ? std::atol(argv[1]) : 5000000;
    std::vector<uint8_t> src(1024, 0x5A);
    std::vector<uint8_t> dst(1024, 0);

    for (long i = 0; i < 200000; ++i) {
        std::memcpy(dst.data(), src.data(), 1024);
        DmbIshld();
    }
    std::printf("== dmb ishld 裸成本：1 KB memcpy，n=%ld/轮，5 轮 ==\n", n);
    std::printf("%-6s %-14s %-14s %-10s\n", "round", "memcpy(ns)", "memcpy+dmb(ns)", "delta(ns)");
    double sum_a = 0, sum_b = 0;
    for (int r = 0; r < 5; ++r) {
        const uint64_t t0 = NowNs();
        for (long i = 0; i < n; ++i)
            std::memcpy(dst.data(), src.data(), 1024);
        const uint64_t t1 = NowNs();
        for (long i = 0; i < n; ++i) {
            std::memcpy(dst.data(), src.data(), 1024);
            DmbIshld();
        }
        const uint64_t t2 = NowNs();
        g_sink += dst[0] + dst[1023];
        const double a = static_cast<double>(t1 - t0) / static_cast<double>(n);
        const double b = static_cast<double>(t2 - t1) / static_cast<double>(n);
        sum_a += a;
        sum_b += b;
        std::printf("%-6d %-14.2f %-14.2f %-10.2f\n", r + 1, a, b, b - a);
    }
    std::printf("mean   %-14.2f %-14.2f %-10.2f\n", sum_a / 5, sum_b / 5, (sum_b - sum_a) / 5);
    return 0;
}
