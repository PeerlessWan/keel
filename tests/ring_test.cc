// Keel 数据面环形缓冲的测试。
//
// 与 Rust 原型（proto/keel-dp）用例一一对应，外加两处只在 C++ 侧成立的检查：
//   - 编译期：Ring 不可拷贝
//   - 并发：多读者广播，载荷与序号必须始终一致（撕裂检测的端到端验证）
//
// 用例命名与 docs/19-test-matrix.md 的 L1/L2 对应，T-U-RING-xxx。

#include "keel/dp/ring.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <thread>
#include <vector>

using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        auto va = (a);                                                                         \
        auto vb = (b);                                                                         \
        if (!(va == vb)) {                                                                     \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        (long long)va, (long long)vb);                                         \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

void Encode(uint64_t seq, void* buf, size_t len) {
    std::memset(buf, 0, len);
    std::memcpy(buf, &seq, sizeof(seq));
}

uint64_t Decode(const void* buf) {
    uint64_t v = 0;
    std::memcpy(&v, buf, sizeof(v));
    return v;
}

// ---------------------------------------------------------------- 用例

void RoundTripSingleReader() {
    Ring ring(8, 64, 1);
    auto r = ring.AttachReader();
    CHECK(r.has_value());

    uint8_t msg[64] = {};
    uint8_t out[64] = {};
    for (uint64_t seq = 0; seq < 100; ++seq) {
        Encode(seq, msg, sizeof(msg));
        uint64_t got = 0;
        CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid, &got),
                 (int)PublishStatus::kOk);
        CHECK_EQ(got, seq);
        uint64_t rseq = 0;
        CHECK_EQ((int)ring.ReadNext(*r, out, sizeof(out), &rseq), (int)ReadStatus::kOk);
        CHECK_EQ(rseq, seq);
        CHECK_EQ(Decode(out), seq);
    }
    CHECK_EQ(ring.torn_count(), 0ull);
}

void PayloadTooLargeRejected() {
    Ring ring(4, 16, 1);
    uint8_t big[32] = {};
    CHECK_EQ((int)ring.Publish(big, sizeof(big), Overwrite::kAllow),
             (int)PublishStatus::kPayloadTooLarge);
}

void QueueFullWhenSlowReaderHolds() {
    Ring ring(2, 16, 1);
    auto r = ring.AttachReader();
    uint8_t msg[16] = {};

    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kFull);

    uint8_t out[16] = {};
    CHECK_EQ((int)ring.ReadNext(*r, out, sizeof(out)), (int)ReadStatus::kOk);
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
}

// 区分性用例：允许落后 K-1，不允许落后 K。
// 旧的「每圈检查 cursor >= seq」实现在落后 1 条时就会阻塞，过不了这条。
void QueueAllowsLagUpToKMinusOne() {
    constexpr size_t K = 4;
    Ring ring(K, 16, 1);
    auto r = ring.AttachReader();
    uint8_t msg[16] = {};

    for (uint64_t seq = 0; seq < K; ++seq) {
        Encode(seq, msg, sizeof(msg));
        CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    }

    uint8_t out[16] = {};
    CHECK_EQ((int)ring.ReadNext(*r, out, sizeof(out)), (int)ReadStatus::kOk);  // 消费 seq=0

    // 读者落后 K-1：放行
    Encode(K, msg, sizeof(msg));
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);

    // 读者落后 K：阻塞
    Encode(K + 1, msg, sizeof(msg));
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kFull);
}

// 缓存失效的并发缺口：先无读者写多圈，再 attach，晚到读者必须被保护。
void NoReaderCacheDoesNotSwallowLateReader() {
    constexpr size_t K = 4;
    Ring ring(K, 16, 2);
    uint8_t msg[16] = {};

    for (uint64_t seq = 0; seq < 100; ++seq) {
        Encode(seq, msg, sizeof(msg));
        CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    }

    auto r = ring.AttachReader();
    CHECK(r.has_value());

    for (uint64_t seq = 100; seq < 104; ++seq) {
        Encode(seq, msg, sizeof(msg));
        CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    }
    // seq=104 会覆盖槽 0（持有 seq=100），读者尚未消费 → 必须 Full
    Encode(104, msg, sizeof(msg));
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kFull);
}

void LatestOverwritesAndSkipsToNewest() {
    Ring ring(2, 16, 1);
    auto r = ring.AttachReader();
    uint8_t msg[16] = {};

    for (uint64_t seq = 0; seq < 100; ++seq) {
        Encode(seq, msg, sizeof(msg));
        ring.Publish(msg, sizeof(msg), Overwrite::kAllow);
    }

    uint8_t out[16] = {};
    uint64_t seq = 0;
    CHECK_EQ((int)ring.ReadLatest(*r, out, sizeof(out), &seq), (int)ReadStatus::kOk);
    CHECK_EQ(seq, 99ull);
    CHECK_EQ(Decode(out), 99ull);
}

void TornReadDetected() {
    Ring ring(2, 16, 1);
    auto r = ring.AttachReader();  // cursor = 0
    uint8_t msg[16] = {};

    for (uint64_t seq = 0; seq < 4; ++seq) {
        Encode(seq, msg, sizeof(msg));
        ring.Publish(msg, sizeof(msg), Overwrite::kAllow);
    }

    uint8_t out[16] = {};
    CHECK_EQ((int)ring.ReadNext(*r, out, sizeof(out)), (int)ReadStatus::kTorn);
    CHECK_EQ(ring.torn_count(), 1ull);
}

void DeadReaderEvicted() {
    Ring ring(2, 16, 1);
    ring.SetLeaseTimeout(5ull * 1000 * 1000);  // 5 ms
    auto r = ring.AttachReader();
    CHECK(r.has_value());
    uint8_t msg[16] = {};

    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kFull);

    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK_EQ((int)ring.Publish(msg, sizeof(msg), Overwrite::kForbid), (int)PublishStatus::kOk);
    CHECK_EQ(ring.evicted_count(), 1ull);
}

void LateJoiningReaderStartsFromNewest() {
    Ring ring(8, 16, 2);
    uint8_t msg[16] = {};
    for (uint64_t seq = 0; seq < 50; ++seq) {
        Encode(seq, msg, sizeof(msg));
        ring.Publish(msg, sizeof(msg), Overwrite::kAllow);
    }

    auto r = ring.AttachReader();
    CHECK(r.has_value());
    uint8_t out[16] = {};
    CHECK_EQ((int)ring.ReadLatest(*r, out, sizeof(out)), (int)ReadStatus::kEmpty);

    ring.Publish(msg, sizeof(msg), Overwrite::kAllow);
    uint64_t seq = 0;
    CHECK_EQ((int)ring.ReadLatest(*r, out, sizeof(out), &seq), (int)ReadStatus::kOk);
    CHECK_EQ(seq, 50ull);
}

void MultiReaderBroadcastIsConsistent() {
    constexpr int kReaders = 4;
    constexpr uint64_t kTotal = 200000;

    Ring ring(16, 32, kReaders);
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> total_read{0};
    std::atomic<int> failures{0};
    auto per_reader = std::make_unique<std::atomic<uint64_t>[]>(kReaders);
    for (int i = 0; i < kReaders; ++i)
        per_reader[i].store(0);

    std::vector<std::thread> threads;
    threads.reserve(kReaders);
    for (int i = 0; i < kReaders; ++i) {
        threads.emplace_back([&, i] {
            auto r = ring.AttachReader();
            if (!r) {
                failures.fetch_add(1);
                return;
            }
            uint8_t out[32] = {};
            uint64_t last = 0;
            bool has_last = false;
            while (!stop.load(std::memory_order_relaxed)) {
                uint64_t seq = 0;
                ReadStatus st = ring.ReadLatest(*r, out, sizeof(out), &seq);
                if (st == ReadStatus::kOk) {
                    if (has_last && seq <= last)
                        failures.fetch_add(1);  // 必须单调
                    last = seq;
                    has_last = true;
                    if (Decode(out) != seq)
                        failures.fetch_add(1);  // 载荷必须与序号一致
                    total_read.fetch_add(1, std::memory_order_relaxed);
                    per_reader[i].fetch_add(1, std::memory_order_relaxed);
                }
                ring.Touch(*r);
            }
        });
    }

    uint8_t msg[32] = {};
    // 等所有读者真正挂上再开始发布。否则 Release 下发布极快（20 万条几毫秒），
    // 读者线程可能在发布结束后才 attach，从 latest 开始读，一条都读不到。
    while (ring.attached_readers() < static_cast<size_t>(kReaders)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    for (uint64_t seq = 0; seq < kTotal; ++seq) {
        Encode(seq, msg, sizeof(msg));
        ring.Publish(msg, sizeof(msg), Overwrite::kAllow);
        if ((seq & 1023u) == 0)
            std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    stop.store(true);
    for (auto& t : threads)
        t.join();

    CHECK_EQ(failures.load(), 0);
    CHECK_EQ(ring.evicted_count(), 0ull);
    // latest 语义下读者会跳帧：**不能**用"读到的条数"当正确性判据（Release 下
    // 发布者快于读者，条数会远小于发布数）。只断言每个读者都真正工作过。
    CHECK(total_read.load() > 0);
    for (int i = 0; i < kReaders; ++i) {
        CHECK(per_reader[i].load() > 0);
    }
}

// 段内布局的 Linux 对齐前提：共享内存基址由 mmap 保证页对齐，因此
// off_readers=4096 起、按 4096 步进的 ReaderSlot 必然 64 字节对齐。
// 这条用例把前提钉死；将来有人改 stride/头部大小时会在这里先炸。
void LayoutOffsetsAreAligned() {
    using keel::dp::ComputeLayout;
    using keel::dp::ReaderSlot;
    using keel::dp::RingHeader;

    const auto l = ComputeLayout(8, 64, 4);
    CHECK_EQ(l.off_header % alignof(RingHeader), 0u);
    CHECK_EQ(l.off_readers % alignof(ReaderSlot), 0u);
    CHECK_EQ((l.off_readers - l.off_header) % 4096, 0u);
    CHECK_EQ(l.off_marks % alignof(std::atomic<uint64_t>), 0u);
    CHECK_EQ(l.off_payload % 64, 0u);  // 载荷只要求 64 B 对齐，不要求独占页
    for (size_t i = 0; i < 4; ++i) {
        CHECK_EQ((l.off_readers + i * 4096) % alignof(ReaderSlot), 0u);
    }
}

// 外部内存路径（共享内存段的同一份实现）必须接受页对齐基址并正常工作。
// 这里用 std::aligned_alloc 模拟 mmap 的对齐保证。
void ExternalPageAlignedMemoryRoundTrip() {
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 32;
    constexpr size_t kReaders = 2;
    const size_t bytes = Ring::RequiredBytes(kSlots, kSlot, kReaders);
    const size_t alloc_bytes = (bytes + 4095u) & ~static_cast<size_t>(4095u);

    void* mem = std::aligned_alloc(4096, alloc_bytes);
    CHECK(mem != nullptr);
    if (mem == nullptr)
        return;
    {
        Ring ring(mem, alloc_bytes, kSlots, kSlot, kReaders, /*init=*/true);
        CHECK(ring.initialized());
        auto r = ring.AttachReader();
        CHECK(r.has_value());
        uint8_t in[kSlot] = {};
        uint8_t out[kSlot] = {};
        Encode(7, in, sizeof(in));
        CHECK_EQ((int)ring.Publish(in, sizeof(in), Overwrite::kForbid), (int)PublishStatus::kOk);
        if (r.has_value()) {
            CHECK_EQ((int)ring.ReadNext(*r, out, sizeof(out)), (int)ReadStatus::kOk);
            CHECK_EQ(Decode(out), 7ull);
        }
    }
    std::free(mem);
}

}  // namespace

int main() {
    struct {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"RoundTripSingleReader", RoundTripSingleReader},
        {"PayloadTooLargeRejected", PayloadTooLargeRejected},
        {"QueueFullWhenSlowReaderHolds", QueueFullWhenSlowReaderHolds},
        {"QueueAllowsLagUpToKMinusOne", QueueAllowsLagUpToKMinusOne},
        {"NoReaderCacheDoesNotSwallowLateReader", NoReaderCacheDoesNotSwallowLateReader},
        {"LatestOverwritesAndSkipsToNewest", LatestOverwritesAndSkipsToNewest},
        {"TornReadDetected", TornReadDetected},
        {"DeadReaderEvicted", DeadReaderEvicted},
        {"LateJoiningReaderStartsFromNewest", LateJoiningReaderStartsFromNewest},
        {"MultiReaderBroadcastIsConsistent", MultiReaderBroadcastIsConsistent},
        {"LayoutOffsetsAreAligned", LayoutOffsetsAreAligned},
        {"ExternalPageAlignedMemoryRoundTrip", ExternalPageAlignedMemoryRoundTrip},
    };

    int passed = 0;
    for (const auto& c : cases) {
        const int before = g_failures;
        c.fn();
        if (g_failures == before) {
            std::printf("ok    %s\n", c.name);
            ++passed;
        } else {
            std::printf("FAIL  %s\n", c.name);
        }
    }

    std::printf("\n%d/%zu passed, %d failure(s)\n", passed, sizeof(cases) / sizeof(cases[0]),
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
