// 原地借用（零拷贝读取）测试。
//
// 这是 15 §7.1 里 "queue + 租约" 的实现验证：
//   - 借出期间游标停在原处，水位因此挡住写者，槽位不会被覆盖
//   - 归还后写者恢复
//   - 借到的指针指向段内载荷，不经过 memcpy
//
// 判据（关键）：借用期间写者在环满处返回 kFull，**且绝不覆盖被借的槽**。

#include "keel/dp/ring.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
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

void Encode(uint64_t seq, void* buf, size_t len) {
    std::memset(buf, 0, len);
    std::memcpy(buf, &seq, sizeof(seq));
}

uint64_t Decode(const void* buf) {
    uint64_t v = 0;
    std::memcpy(&v, buf, sizeof(v));
    return v;
}

// 借到的指针必须指向段内载荷：连续两条的地址差应恰好等于 slot_size 的整数倍，
// 且内容与序号一致（没有经过拷贝）。
void BorrowReturnsStablePointer() {
    constexpr size_t kSlots = 8;
    constexpr size_t kSlot = 64;
    Ring ring(kSlots, kSlot, 1);
    auto r = ring.AttachReader();
    CHECK(r.has_value());

    std::vector<uint8_t> msg(kSlot);
    for (uint64_t seq = 0; seq < 4; ++seq) {
        Encode(seq, msg.data(), kSlot);
        CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kForbid) == PublishStatus::kOk);
    }

    const void* prev = nullptr;
    for (uint64_t seq = 0; seq < 4; ++seq) {
        const void* p = nullptr;
        size_t len = 0;
        uint64_t got = 0;
        CHECK(ring.BorrowNext(*r, &p, &len, &got) == ReadStatus::kOk);
        CHECK(got == seq);
        CHECK(len == kSlot);
        CHECK(Decode(p) == seq);
        if (prev != nullptr) {
            const auto d = static_cast<const uint8_t*>(p) - static_cast<const uint8_t*>(prev);
            CHECK(d == static_cast<ptrdiff_t>(kSlot));
        }
        prev = p;
        ring.ReleaseBorrow(*r);
    }
    CHECK(ring.torn_count() == 0);
}

// 借用期间写者必须被挡住，且不能覆盖被借的槽。
void WriterBlockedWhileBorrowed() {
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 32;
    Ring ring(kSlots, kSlot, 1);
    auto r = ring.AttachReader();
    CHECK(r.has_value());

    std::vector<uint8_t> msg(kSlot);
    for (uint64_t seq = 0; seq < kSlots; ++seq) {
        Encode(seq, msg.data(), kSlot);
        CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kForbid) == PublishStatus::kOk);
    }

    // 借第 0 条不还
    const void* p = nullptr;
    size_t len = 0;
    uint64_t seq0 = 0;
    CHECK(ring.BorrowNext(*r, &p, &len, &seq0) == ReadStatus::kOk);
    CHECK(seq0 == 0);
    CHECK(Decode(p) == 0);

    // 第 K 条会覆盖槽 0（正是被借的那条）——必须立刻 kFull，不能等。
    Encode(kSlots, msg.data(), kSlot);
    CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kForbid) == PublishStatus::kFull);

    // 被借的内容仍然完好
    CHECK(Decode(p) == 0);

    // 归还后游标前进，写者恢复
    ring.ReleaseBorrow(*r);
    Encode(kSlots, msg.data(), kSlot);
    CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kForbid) == PublishStatus::kOk);
}

// 钉槽契约：借出期间 kAllow 也不能覆盖被借的槽。
void BorrowPinsSlotUnderAllow() {
    constexpr size_t kSlots = 2;
    constexpr size_t kSlot = 32;
    Ring ring(kSlots, kSlot, 1);
    auto r = ring.AttachReader();
    CHECK(r.has_value());

    std::vector<uint8_t> msg(kSlot);
    Encode(0, msg.data(), kSlot);
    CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kAllow) == PublishStatus::kOk);

    const void* p = nullptr;
    size_t len = 0;
    uint64_t seq = 0;
    CHECK(ring.BorrowNext(*r, &p, &len, &seq) == ReadStatus::kOk);
    CHECK(seq == 0);

    Encode(1, msg.data(), kSlot);
    CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kAllow) == PublishStatus::kOk);
    Encode(2, msg.data(), kSlot);
    CHECK(ring.Publish(msg.data(), kSlot, Overwrite::kAllow) == PublishStatus::kFull);
    CHECK(Decode(p) == 0);
    ring.ReleaseBorrow(*r);
}

}  // namespace

int main() {
    struct {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"BorrowReturnsStablePointer", BorrowReturnsStablePointer},
        {"WriterBlockedWhileBorrowed", WriterBlockedWhileBorrowed},
        {"BorrowPinsSlotUnderAllow", BorrowPinsSlotUnderAllow},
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
