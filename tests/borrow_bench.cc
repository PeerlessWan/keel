// 大帧零拷贝的收益实测：1 MB 载荷下 "ReadNext(拷贝)" vs "BorrowNext(借用)"。
//
// 这是 15 §7.1 那个断言的量化：借用路径省掉读者侧一次全帧 memcpy。
// 两种模式都包含写者侧必须的那一次 memcpy（发布本来就要写进槽位）。

#include "keel/dp/ring.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;

namespace {

constexpr size_t kSlots = 4;
constexpr size_t kPayload = 1024 * 1024;  // 1 MB
constexpr int kIters = 200;

using Clock = std::chrono::steady_clock;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

struct Sample {
    double us_per_op = 0;
    double gbps = 0;
};

Sample RunCopy(Ring& ring, uint32_t reader, const std::vector<uint8_t>& msg,
               std::vector<uint8_t>& out) {
    // 预热
    for (int i = 0; i < 5; ++i) {
        ring.Publish(msg.data(), msg.size(), Overwrite::kForbid);
        uint64_t seq = 0;
        ring.ReadNext(reader, out.data(), out.size(), &seq);
    }

    const uint64_t t0 = NowNs();
    for (int i = 0; i < kIters; ++i) {
        while (ring.Publish(msg.data(), msg.size(), Overwrite::kForbid) != PublishStatus::kOk) {
        }
        uint64_t seq = 0;
        while (ring.ReadNext(reader, out.data(), out.size(), &seq) != ReadStatus::kOk) {
        }
    }
    const uint64_t dt = NowNs() - t0;

    Sample s;
    s.us_per_op = static_cast<double>(dt) / kIters / 1000.0;
    s.gbps = (2.0 * kIters * static_cast<double>(kPayload)) / static_cast<double>(dt);  // 写+读
    return s;
}

Sample RunBorrow(Ring& ring, uint32_t reader, const std::vector<uint8_t>& msg) {
    for (int i = 0; i < 5; ++i) {
        ring.Publish(msg.data(), msg.size(), Overwrite::kForbid);
        const void* p = nullptr;
        size_t len = 0;
        uint64_t seq = 0;
        if (ring.BorrowNext(reader, &p, &len, &seq) == ReadStatus::kOk)
            ring.ReleaseBorrow(reader);
    }

    uint64_t sink = 0;
    const uint64_t t0 = NowNs();
    for (int i = 0; i < kIters; ++i) {
        while (ring.Publish(msg.data(), msg.size(), Overwrite::kForbid) != PublishStatus::kOk) {
        }
        const void* p = nullptr;
        size_t len = 0;
        uint64_t seq = 0;
        while (ring.BorrowNext(reader, &p, &len, &seq) != ReadStatus::kOk) {
        }
        // 读一个字节，防止整个借用被优化掉
        sink += static_cast<const uint8_t*>(p)[0];
        ring.ReleaseBorrow(reader);
    }
    const uint64_t dt = NowNs() - t0;
    (void)sink;

    Sample s;
    s.us_per_op = static_cast<double>(dt) / kIters / 1000.0;
    s.gbps = (2.0 * kIters * static_cast<double>(kPayload)) / static_cast<double>(dt);
    return s;
}

}  // namespace

int main() {
    Ring ring(kSlots, kPayload, 2);
    auto r = ring.AttachReader();
    if (!r.has_value()) {
        std::printf("attach failed\n");
        return 1;
    }

    std::vector<uint8_t> msg(kPayload, 0x5A);
    std::vector<uint8_t> out(kPayload);

    const Sample copy = RunCopy(ring, *r, msg, out);
    const Sample borrow = RunBorrow(ring, *r, msg);

    std::printf("keel borrow vs copy: payload=%zu B, iters=%d, depth=%zu\n\n", kPayload, kIters,
                kSlots);
    std::printf("%-10s %-14s %-12s\n", "mode", "us/op", "GB/s (w+r)");
    std::printf("%-10s %-14.2f %-12.2f\n", "copy", copy.us_per_op, copy.gbps);
    std::printf("%-10s %-14.2f %-12.2f\n", "borrow", borrow.us_per_op, borrow.gbps);

    const double saved_us = copy.us_per_op - borrow.us_per_op;
    std::printf("\nreader-side copy cost : %.2f us/frame\n", saved_us);
    std::printf("speedup               : %.2fx\n", copy.us_per_op / borrow.us_per_op);
    std::printf("torn                  : %llu\n",
                static_cast<unsigned long long>(ring.torn_count()));

    const bool ok = borrow.us_per_op < copy.us_per_op && ring.torn_count() == 0;
    std::printf("result: %s\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
