// 环层槽位完整性校验（可选 CRC-32C）的测试。判据与决策见 docs/45-ring-integrity.md。
//
// 这份测试要回答六个问题，缺一条都算没做完：
//   1. 开关打开 → 正常帧照常通过（校验不会把好帧判坏）；
//   2. **翻转载荷里任意一个 bit**（写进段之后、读之前）→ 读者拿到 kCorrupt，
//      且 out 缓冲区一个字节都没被写（坏数据不落地）；
//   3. 开关关闭 → 与旧实现逐字节一致：段长/偏移不变、坏帧照旧被静默交付
//      （这正是 docs/29 F02 的"环层无 CRC"基线，本测试把它钉死，防止有人把
//      默认值偷偷改成开）；
//   4. Loan 路径：CRC 在 CommitLoan 时算（此时调用方才写完），提交后再改 → 检出；
//   5. Borrow（零拷贝）路径：借用返回前**原地**校验，坏帧不返回指针；kForbid 下
//      水位把槽位钉住，所以这次校验对整个借用期有效；
//   6. RequiredBytes 只在开关打开时变大（CRC 数组在载荷之后），budget.h 的
//      预算能算出同一笔账；段头版本/开关不一致时**大声失败**（abort / Open=nullopt），
//      绝不静默跳过校验。
//
// 另外打印开/关两种模式的实测纳秒对比（docs/45 §4 的数字来源），以及
// "什么情况下该开"的判据所需的 CRC 成本。

#include "keel/budget.h"
#include "keel/channel.h"
#include "keel/dp/ring.h"
#include "keel/e2e.h"

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

using keel::ChannelOptions;
using keel::Delivery;
using keel::Integrity;
using keel::Publisher;
using keel::Subscriber;
using keel::dp::ComputeLayout;
using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;
using keel::dp::RingLayout;
using keel::dp::WriteLoan;

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        ++g_checks;                                                                            \
        auto va = (a);                                                                         \
        auto vb = (b);                                                                         \
        if (!(va == vb)) {                                                                     \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        static_cast<long long>(va), static_cast<long long>(vb));               \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

/// 页对齐的自建 arena（模拟 mmap 出来的共享内存段）。
///
/// 用外部内存构造 Ring 而不是用自建构造函数，是因为本测试必须能**直接改段内字节**：
/// 载荷与 CRC 数组的偏移由 ComputeLayout 算出来，测试照着偏移去翻 bit——这正是
/// "写到段里之后、读之前"的注入点。
class Arena {
public:
    explicit Arena(size_t bytes) {
        size_ = (bytes + kAlign - 1u) & ~(kAlign - 1u);
        mem_ = static_cast<std::byte*>(std::aligned_alloc(kAlign, size_));
    }
    ~Arena() { std::free(mem_); }
    Arena(const Arena&) = delete;
    Arena& operator=(const Arena&) = delete;

    std::byte* data() const { return mem_; }
    size_t size() const { return size_; }

private:
    static constexpr size_t kAlign = 4096;
    std::byte* mem_ = nullptr;
    size_t size_ = 0;
};

std::byte* SlotAt(std::byte* base, const RingLayout& layout, size_t index) {
    return base + layout.off_payload + index * layout.slot_size;
}

std::atomic<uint32_t>* CrcAt(std::byte* base, const RingLayout& layout, size_t index) {
    return reinterpret_cast<std::atomic<uint32_t>*>(base + layout.off_crc) + index;
}

/// 可复现的载荷图案：同一 seq 的帧内容恒定，改一个 bit 也能一眼看出位置。
void FillPattern(std::byte* out, size_t len, uint64_t seed) {
    for (size_t i = 0; i < len; ++i) {
        out[i] = static_cast<std::byte>((seed * 131u + i * 7u + 0x5Au) & 0xFFu);
    }
}

bool AllBytesAre(const std::byte* p, size_t len, std::byte value) {
    return std::all_of(p, p + len, [value](std::byte b) { return b == value; });
}

const char* ReadStatusName(ReadStatus status) {
    switch (status) {
        case ReadStatus::kOk:
            return "kOk";
        case ReadStatus::kEmpty:
            return "kEmpty";
        case ReadStatus::kTooSmall:
            return "kTooSmall";
        case ReadStatus::kTorn:
            return "kTorn";
        case ReadStatus::kNotInitialized:
            return "kNotInitialized";
        case ReadStatus::kCorrupt:
            return "kCorrupt";
        case ReadStatus::kPoisoned:
            return "kPoisoned";
    }
    return "?";
}

std::string UniqueChannel(const char* tag) {
    return std::string("rcrc.") + tag + "." + std::to_string(static_cast<long long>(::getpid())) +
           "." +
           std::to_string(static_cast<long long>(
               std::chrono::steady_clock::now().time_since_epoch().count() & 0xFFFFFF));
}

void FlipPublishedPayloadBit(const ChannelOptions& opts, size_t index) {
    const size_t readers = keel::dp::WithDebugReaders(opts.max_subscribers);
    const bool integrity = opts.integrity == Integrity::kOn;
    const size_t bytes =
        Ring::RequiredBytes(opts.depth, opts.payload_bytes, readers, integrity);
    auto seg = keel::pal::ShmSegment::Open(keel::detail::SegmentName(opts.name), bytes);
    CHECK(seg.has_value());
    if (!seg.has_value()) {
        return;
    }
    const RingLayout layout =
        ComputeLayout(opts.depth, opts.payload_bytes, readers, integrity);
    static_cast<std::byte*>(seg->data())[layout.off_payload + index] ^= std::byte{0x02};
}

ChannelOptions MakeOptions(const std::string& name, size_t payload, size_t depth, size_t readers,
                           Integrity integrity) {
    ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload;
    opts.depth = depth;
    opts.max_subscribers = readers;
    opts.delivery = Delivery::kQueue;
    opts.integrity = integrity;
    return opts;
}

// ---------------------------------------------------------------- 1. 正常帧

void SwitchOnRoundTrip() {
    constexpr size_t kSlots = 8;
    constexpr size_t kSlot = 64;
    constexpr size_t kReaders = 1;

    Arena arena(Ring::RequiredBytes(kSlots, kSlot, kReaders, /*integrity=*/true));
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, kReaders, /*init=*/true, 0,
              /*integrity=*/true);
    CHECK(ring.initialized());
    CHECK(ring.integrity());

    auto reader = ring.AttachReader();
    CHECK(reader.has_value());

    std::vector<std::byte> msg(kSlot);
    std::vector<std::byte> out(kSlot);
    std::vector<std::byte> expect(kSlot);
    for (uint64_t seq = 0; seq < 200; ++seq) {
        FillPattern(msg.data(), kSlot, seq);
        expect = msg;
        uint64_t published_seq = 0;
        CHECK_EQ(
            static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kForbid, &published_seq)),
            static_cast<int>(PublishStatus::kOk));
        CHECK_EQ(published_seq, seq);

        uint64_t read_seq = 0;
        CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size(), &read_seq)),
                 static_cast<int>(ReadStatus::kOk));
        CHECK_EQ(read_seq, seq);
        CHECK(out == expect);
    }
    CHECK_EQ(ring.corrupt_count(), 0u);
    CHECK_EQ(ring.torn_count(), 0u);
}

// ---------------------------------------------------------------- 2. 翻转任意 bit

void BitFlipEveryBitIsCaught() {
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 64;
    constexpr size_t kReaders = 1;
    constexpr size_t kBits = kSlot * 8;
    constexpr std::byte kPoison{0xA5};

    Arena arena(Ring::RequiredBytes(kSlots, kSlot, kReaders, /*integrity=*/true));
    const RingLayout layout = ComputeLayout(kSlots, kSlot, kReaders, /*integrity=*/true);
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, kReaders, /*init=*/true, 0,
              /*integrity=*/true);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());

    std::vector<std::byte> msg(kSlot);
    std::vector<std::byte> out(kSlot);

    for (size_t bit = 0; bit < kBits; ++bit) {
        const uint64_t seq = static_cast<uint64_t>(bit);
        const size_t idx = static_cast<size_t>(seq & (kSlots - 1));
        FillPattern(msg.data(), kSlot, seq);
        CHECK_EQ(static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kForbid)),
                 static_cast<int>(PublishStatus::kOk));

        // 注入点：帧已经**发布完**（标记稳定），读者还没读。
        SlotAt(arena.data(), layout, idx)[bit / 8] ^= static_cast<std::byte>(1u << (bit % 8));

        // 调用方缓冲区先铺满毒值：kCorrupt 时它必须原封不动。
        std::memset(out.data(), static_cast<int>(kPoison), out.size());
        const ReadStatus status = ring.ReadNext(*reader, out.data(), out.size());
        CHECK(status == ReadStatus::kCorrupt);
        if (status != ReadStatus::kCorrupt) {
            std::printf("    bit %zu -> %s（应当是 kCorrupt）\n", bit, ReadStatusName(status));
        }
        CHECK(AllBytesAre(out.data(), out.size(), kPoison));
        CHECK_EQ(ring.corrupt_count(), seq + 1);
    }

    CHECK_EQ(ring.corrupt_count(), static_cast<uint64_t>(kBits));
    CHECK_EQ(ring.torn_count(), 0u);  // 坏帧不能混进"撕裂"计数

    // 恢复：坏帧都被跳过之后，下一帧干净数据照常通过。
    FillPattern(msg.data(), kSlot, 1000);
    CHECK_EQ(static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kForbid)),
             static_cast<int>(PublishStatus::kOk));
    std::memset(out.data(), static_cast<int>(kPoison), out.size());
    CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size())),
             static_cast<int>(ReadStatus::kOk));
    CHECK(out == msg);
    CHECK_EQ(ring.corrupt_count(), static_cast<uint64_t>(kBits));  // 计数不再增长
}

// CRC 字段自己被改坏同样是 kCorrupt（"存储值 != 重算值"），不需要额外机制。
void BitFlipInCrcFieldIsCaught() {
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 32;
    Arena arena(Ring::RequiredBytes(kSlots, kSlot, 1, /*integrity=*/true));
    const RingLayout layout = ComputeLayout(kSlots, kSlot, 1, /*integrity=*/true);
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, 1, /*init=*/true, 0,
              /*integrity=*/true);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());

    std::vector<std::byte> msg(kSlot);
    std::vector<std::byte> out(kSlot);
    FillPattern(msg.data(), kSlot, 7);
    CHECK_EQ(static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kForbid)),
             static_cast<int>(PublishStatus::kOk));

    auto* crc = CrcAt(arena.data(), layout, 0);
    const uint32_t stored = crc->load();
    crc->store(stored ^ 0x00000001u);

    CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size())),
             static_cast<int>(ReadStatus::kCorrupt));
    CHECK_EQ(ring.corrupt_count(), 1u);
}

// ---------------------------------------------------------------- 3. 关闭 = 旧行为

void SwitchOffIsByteIdentical() {
    // 段长与载荷起点必须与"没有完整性特性"时的公式逐字节一致。
    // 这些数字在 deployment_test / service_spec_test / budget_test 里也被钉死，
    // 任何一处漂移都会让预算与实际分配分家。
    CHECK_EQ(Ring::RequiredBytes(8, 64, 1, false), 16384u);   // 读者/标记/载荷页对齐
    CHECK_EQ(Ring::RequiredBytes(4, 256, 2, false), 20480u);  // 裸读者数，不含调试槽
    CHECK_EQ(Ring::RequiredBytes(8, 64, 16, false), 77824u);  // 16 读者页对齐

    const RingLayout off = ComputeLayout(8, 64, 1, false);
    const RingLayout on = ComputeLayout(8, 64, 1, true);
    CHECK(!off.integrity);
    CHECK(on.integrity);
    CHECK_EQ(off.off_header, on.off_header);
    CHECK_EQ(off.off_readers, on.off_readers);
    CHECK_EQ(off.off_marks, on.off_marks);
    CHECK_EQ(off.off_payload, on.off_payload);  // 载荷偏移不变：已有段/已有读者不受影响
    CHECK_EQ(off.off_crc, 0u);
    CHECK_EQ(on.off_crc, off.total_bytes);  // CRC 数组另起一页，接在关闭态段尾
    CHECK_EQ(off.total_bytes, 16384u);
    CHECK_EQ(on.total_bytes, 20480u);  // CRC 页 4096 B

    // 段头把开关记下来：跨进程两端靠它对齐，不靠"调用方记得"。
    {
        Arena off_arena(Ring::RequiredBytes(4, 32, 1, false));
        Ring off_ring(off_arena.data(), off_arena.size(), 4, 32, 1, true, 0, false);
        const auto info = Ring::Inspect(off_arena.data(), off_arena.size());
        CHECK(info.valid);
        CHECK(!info.integrity);
    }
    {
        Arena on_arena(Ring::RequiredBytes(4, 32, 1, true));
        Ring on_ring(on_arena.data(), on_arena.size(), 4, 32, 1, true, 0, true);
        const auto info = Ring::Inspect(on_arena.data(), on_arena.size());
        CHECK(info.valid);
        CHECK(info.integrity);
        CHECK_EQ(info.slot_size, 32u);  // 槽位大小不含 CRC：CRC 是独立数组
    }

    // 行为基线：关闭时坏帧被**原样交付**——这就是 F02 的记录，本特性不改变它。
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 64;
    Arena arena(Ring::RequiredBytes(kSlots, kSlot, 1, false));
    const RingLayout layout = ComputeLayout(kSlots, kSlot, 1, false);
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, 1, /*init=*/true, 0,
              /*integrity=*/false);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());

    std::vector<std::byte> msg(kSlot);
    std::vector<std::byte> out(kSlot);
    FillPattern(msg.data(), kSlot, 42);
    CHECK_EQ(static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kForbid)),
             static_cast<int>(PublishStatus::kOk));
    SlotAt(arena.data(), layout, 0)[9] ^= std::byte{0x08};

    CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size())),
             static_cast<int>(ReadStatus::kOk));  // 旧行为：静默交付
    CHECK(out != msg);                            // 交付的确实是被改坏的字节
    CHECK(std::memcmp(out.data(), SlotAt(arena.data(), layout, 0), kSlot) == 0);  // 逐字节一致
    CHECK_EQ(ring.corrupt_count(), 0u);  // 关掉就根本不算 CRC
}

// 旧版本段（version=1）必须被拒绝，而不是被当成"integrity=off 的新段"静默接受。
void LegacySegmentVersionRejected() {
    Arena arena(Ring::RequiredBytes(4, 32, 1, false));
    std::memset(arena.data(), 0, arena.size());
    auto* header = reinterpret_cast<keel::dp::RingHeader*>(arena.data());
    new (header) keel::dp::RingHeader();
    header->version.store(1, std::memory_order_relaxed);
    header->slot_count.store(4, std::memory_order_relaxed);
    header->slot_size.store(32, std::memory_order_relaxed);
    header->max_readers.store(1, std::memory_order_relaxed);
    header->magic.store(keel::dp::detail::kMagic, std::memory_order_release);

    const auto info = Ring::Inspect(arena.data(), arena.size());
    CHECK(!info.valid);
}

// ---------------------------------------------------------------- 4. Loan

void LoanChecksumsAtCommit() {
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 64;
    Arena arena(Ring::RequiredBytes(kSlots, kSlot, 1, /*integrity=*/true));
    const RingLayout layout = ComputeLayout(kSlots, kSlot, 1, /*integrity=*/true);
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, 1, /*init=*/true, 0,
              /*integrity=*/true);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());

    std::vector<std::byte> out(kSlot);

    // (a) Commit 之前改字节：CRC 在 Commit 时才算，所以提交的就是改后的内容，
    //     读者看到 kOk——这是正确语义：CRC 保护"发布之后的帧"，不是写入方的输入。
    WriteLoan loan{};
    CHECK_EQ(static_cast<int>(ring.BeginLoan(kSlot, Overwrite::kForbid, &loan)),
             static_cast<int>(keel::dp::LoanStatus::kOk));
    FillPattern(loan.data, kSlot, 0);
    loan.data[0] ^= std::byte{0x01};
    const std::byte expected_first = loan.data[0];
    CHECK_EQ(static_cast<int>(ring.CommitLoan(loan)), static_cast<int>(keel::dp::LoanStatus::kOk));
    CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size())),
             static_cast<int>(ReadStatus::kOk));
    CHECK_EQ(static_cast<int>(out[0]), static_cast<int>(expected_first));
    CHECK_EQ(ring.corrupt_count(), 0u);

    // (b) Commit 之后改字节：读者必须检出。
    CHECK_EQ(static_cast<int>(ring.BeginLoan(kSlot, Overwrite::kForbid, &loan)),
             static_cast<int>(keel::dp::LoanStatus::kOk));
    FillPattern(loan.data, kSlot, 1);
    const size_t index = static_cast<size_t>(loan.index);
    CHECK_EQ(static_cast<int>(ring.CommitLoan(loan)), static_cast<int>(keel::dp::LoanStatus::kOk));
    SlotAt(arena.data(), layout, index)[kSlot - 1] ^= std::byte{0x80};

    std::vector<std::byte> poison(kSlot, std::byte{0x5C});
    out = poison;
    CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size())),
             static_cast<int>(ReadStatus::kCorrupt));
    CHECK(out == poison);
    CHECK_EQ(ring.corrupt_count(), 1u);
}

/// 撕裂与损坏必须是两个信号：被覆盖的槽位（标记已经是别的 seq）返回 kTorn，
/// **不**涨 corrupt 计数——否则告警路径会把"写者太快"当成"数据坏了"。
void TornIsNotCorrupt() {
    constexpr size_t kSlots = 2;
    constexpr size_t kSlot = 64;
    Arena arena(Ring::RequiredBytes(kSlots, kSlot, 1, /*integrity=*/true));
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, 1, /*init=*/true, 0,
              /*integrity=*/true);
    auto reader = ring.AttachReader();  // 先把游标钉在 0
    CHECK(reader.has_value());

    std::vector<std::byte> msg(kSlot);
    for (uint64_t seq = 0; seq < 4; ++seq) {
        FillPattern(msg.data(), kSlot, seq);
        CHECK_EQ(static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kAllow)),
                 static_cast<int>(PublishStatus::kOk));
    }

    std::vector<std::byte> out(kSlot, std::byte{0x3C});
    const std::vector<std::byte> poison(out);
    CHECK_EQ(static_cast<int>(ring.ReadNext(*reader, out.data(), out.size())),
             static_cast<int>(ReadStatus::kTorn));
    CHECK(out == poison);
    CHECK_EQ(ring.torn_count(), 1u);
    CHECK_EQ(ring.corrupt_count(), 0u);  // 撕裂不是损坏
}

// ---------------------------------------------------------------- 5. Borrow

void BorrowVerifiesInPlace() {
    constexpr size_t kSlots = 4;
    constexpr size_t kSlot = 64;
    Arena arena(Ring::RequiredBytes(kSlots, kSlot, 1, /*integrity=*/true));
    const RingLayout layout = ComputeLayout(kSlots, kSlot, 1, /*integrity=*/true);
    Ring ring(arena.data(), arena.size(), kSlots, kSlot, 1, /*init=*/true, 0,
              /*integrity=*/true);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());

    std::vector<std::byte> msg(kSlot);
    for (uint64_t seq = 0; seq < 2; ++seq) {
        FillPattern(msg.data(), kSlot, seq);
        CHECK_EQ(static_cast<int>(ring.Publish(msg.data(), kSlot, Overwrite::kForbid)),
                 static_cast<int>(PublishStatus::kOk));
    }

    // 好帧：借到的指针就是段内载荷（零拷贝），内容对，且**没有**被校验改坏。
    const void* borrowed = nullptr;
    size_t len = 0;
    uint64_t seq = 0;
    CHECK_EQ(static_cast<int>(ring.BorrowNext(*reader, &borrowed, &len, &seq)),
             static_cast<int>(ReadStatus::kOk));
    CHECK_EQ(seq, 0u);
    CHECK_EQ(len, kSlot);
    CHECK(borrowed == SlotAt(arena.data(), layout, 0));  // 指针在段里，不是副本
    FillPattern(msg.data(), kSlot, 0);                   // msg 刚才停在最后一帧上
    CHECK(std::memcmp(borrowed, msg.data(), kSlot) == 0);

    ring.ReleaseBorrow(*reader);  // 游标前进到 1

    // 坏帧：借用返回前原地校验，指针不返回。
    SlotAt(arena.data(), layout, 1)[17] ^= std::byte{0x04};
    static const int kSentinel = 0;
    const void* rejected = &kSentinel;  // 哨兵：必须保持原值
    size_t rejected_len = 12345;
    CHECK_EQ(static_cast<int>(ring.BorrowNext(*reader, &rejected, &rejected_len, &seq)),
             static_cast<int>(ReadStatus::kCorrupt));
    CHECK(rejected == &kSentinel);
    CHECK_EQ(rejected_len, 12345u);
    CHECK_EQ(ring.corrupt_count(), 1u);
    // kCorrupt 与 kTorn 一样推进游标，否则读者会永远卡在坏帧上。
    CHECK_EQ(ring.reader_cursor(*reader), 2u);
}

// ---------------------------------------------------------------- 6. 预算一致性

void BudgetAccountsForCrcBytes() {
    using keel::deploy::ChannelSpec;
    using keel::deploy::ComponentSpec;
    using keel::deploy::GraphSpec;

    GraphSpec graph;
    ChannelSpec channel;
    channel.name = "lane";
    channel.payload_bytes = 64;
    channel.history = 8;  // → depth 8
    channel.subscribers = 2;
    channel.delivery = keel::deploy::Delivery::kQueue;
    graph.channels.push_back(channel);

    ComponentSpec producer;
    producer.name = "producer";
    producer.process = "ecu";
    producer.outputs = {"lane"};
    producer.period_ms = 10.0;
    producer.wcet_us = 100.0;
    ComponentSpec consumer;
    consumer.name = "consumer";
    consumer.process = "soc";
    consumer.inputs = {"lane"};
    consumer.period_ms = 10.0;
    consumer.wcet_us = 200.0;
    graph.components = {producer, consumer};

    const auto off_budget = keel::Compute(graph);
    const auto on_budget = keel::Compute(graph, /*channel_integrity=*/true);
    CHECK_EQ(off_budget.channels.size(), 1u);
    CHECK_EQ(on_budget.channels.size(), 1u);

    // 预算与建段必须问同一个函数：数字不同就说明"预算说装得下、上线建段失败"。
    // 通道段在 2 个应用读者之外还有 2 个调试槽，预算按这个读者数算。
    CHECK_EQ(off_budget.channels[0].segment_bytes,
             static_cast<uint64_t>(
                 Ring::RequiredBytes(8, 64, keel::dp::WithDebugReaders(2), false)));
    CHECK_EQ(on_budget.channels[0].segment_bytes,
             static_cast<uint64_t>(
                 Ring::RequiredBytes(8, 64, keel::dp::WithDebugReaders(2), true)));
    CHECK_EQ(on_budget.channels[0].segment_bytes - off_budget.channels[0].segment_bytes, 4096u);
    // 载荷口径与开关无关：CRC 是固定开销，不是载荷。
    CHECK_EQ(on_budget.channels[0].payload_bytes, off_budget.channels[0].payload_bytes);
    CHECK_EQ(on_budget.channels[0].payload_bytes, 8u * 64u);
    CHECK_EQ(on_budget.total_segment_bytes - off_budget.total_segment_bytes, 4096u);
}

// ---------------------------------------------------------------- 7. 通道层

/// 段头里的开关与调用方要的不一致时：Open 返回 nullopt（大声失败），
/// 而不是让读者按错误的理解去读一个"其实带 CRC"的段。
void ChannelRejectsMismatchedSwitch() {
    const std::string name = UniqueChannel("mismatch");
    const ChannelOptions on = MakeOptions(name, 64, 4, 2, Integrity::kOn);
    auto publisher = Publisher::Create(on);
    CHECK(publisher.has_value());
    if (!publisher.has_value()) {
        return;
    }
    CHECK(publisher->ring()->integrity());

    ChannelOptions off = on;
    off.integrity = Integrity::kOff;
    std::string error;
    CHECK(!Subscriber::Open(off, &error).has_value());
    // 诊断必须点名"开关不同"，而不是让用户照着 auth 的提示去查一个不存在的差异。
    CHECK(error.find("integrity=on") != std::string::npos);
    CHECK(error.find("本端 integrity=off") != std::string::npos);

    auto subscriber = Subscriber::Open(on);
    CHECK(subscriber.has_value());
    if (!subscriber.has_value()) {
        return;
    }

    std::vector<std::byte> msg(64);
    FillPattern(msg.data(), msg.size(), 3);
    uint64_t out_seq = 0;
    CHECK(publisher->Publish(msg.data(), msg.size()));
    std::vector<std::byte> out(64);
    CHECK_EQ(static_cast<int>(subscriber->Read(out.data(), out.size(), &out_seq)),
             static_cast<int>(ReadStatus::kOk));
    CHECK_EQ(out_seq, 0u);
    CHECK(out == msg);
}

/// F02 的端到端复现：消费者**完全不接 E2E**，只读通道。
///   关闭 → 坏载荷被静默交付（旧行为，docs/29 的记录）；
///   打开 → kCorrupt，且调用方缓冲区一个字节都没被写。
void ChannelCorruptIsNotDelivered() {
    {
        const std::string name = UniqueChannel("f02.off");
        const ChannelOptions opts = MakeOptions(name, 64, 4, 2, Integrity::kOff);
        auto publisher = Publisher::Create(opts);
        auto subscriber = Subscriber::Open(opts);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (publisher.has_value() && subscriber.has_value()) {
            std::vector<std::byte> msg(64);
            FillPattern(msg.data(), msg.size(), 11);
            CHECK(publisher->Publish(msg.data(), msg.size()));

            // 借用钉住槽位后，从发布端可写映射改一个 bit。订阅端载荷页是只读的，
            // 不能从 borrowed 指针写。不 Release（游标不动）→ 同一帧再读。
            const void* borrowed = nullptr;
            size_t len = 0;
            CHECK_EQ(static_cast<int>(subscriber->Borrow(&borrowed, &len)),
                     static_cast<int>(ReadStatus::kOk));
            FlipPublishedPayloadBit(opts, 21);
            std::vector<std::byte> out(64, std::byte{0x77});
            CHECK_EQ(static_cast<int>(subscriber->Read(out.data(), out.size())),
                     static_cast<int>(ReadStatus::kOk));  // 旧行为：坏帧照收
            CHECK(out != msg);
        }
    }
    {
        const std::string name = UniqueChannel("f02.on");
        const ChannelOptions opts = MakeOptions(name, 64, 4, 2, Integrity::kOn);
        auto publisher = Publisher::Create(opts);
        auto subscriber = Subscriber::Open(opts);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (publisher.has_value() && subscriber.has_value()) {
            std::vector<std::byte> msg(64);
            FillPattern(msg.data(), msg.size(), 11);
            CHECK(publisher->Publish(msg.data(), msg.size()));

            const void* borrowed = nullptr;
            size_t len = 0;
            CHECK_EQ(static_cast<int>(subscriber->Borrow(&borrowed, &len)),
                     static_cast<int>(ReadStatus::kOk));
            FlipPublishedPayloadBit(opts, 21);
            std::vector<std::byte> out(64, std::byte{0x77});
            std::vector<std::byte> poison(out);
            CHECK_EQ(static_cast<int>(subscriber->Read(out.data(), out.size())),
                     static_cast<int>(ReadStatus::kCorrupt));
            CHECK(out == poison);  // 坏帧没有任何一个字节落到调用方缓冲区
            CHECK_EQ(publisher->ring()->corrupt_count(), 1u);
        }
    }
}

/// 段头开关与调用方不符时，外部内存构造直接 abort：错配的布局绝不允许进入运行期。
/// 用 fork 观察子进程的死法（abort 是**故意**的，不是崩溃）。
void HeaderMismatchAborts() {
    const size_t bytes = Ring::RequiredBytes(4, 64, 1, /*integrity=*/true);
    void* mem = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    CHECK(mem != MAP_FAILED);
    if (mem == MAP_FAILED) {
        return;
    }

    {
        Ring owner(mem, bytes, 4, 64, 1, /*init=*/true, 0, /*integrity=*/true);
        CHECK(owner.initialized());
    }

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        // 子进程：按 off 的布局去开一个 on 的段。继续跑就会按错误偏移写 CRC。
        Ring mismatched(mem, bytes, 4, 64, 1, /*init=*/false, 0, /*integrity=*/false);
        std::_Exit(0);  // 不该走到这里
    }
    int status = 0;
    CHECK_EQ(::waitpid(pid, &status, 0), pid);
    CHECK(WIFSIGNALED(status));
    if (WIFSIGNALED(status)) {
        CHECK_EQ(WTERMSIG(status), SIGABRT);
    }
    ::munmap(mem, bytes);
}

// ---------------------------------------------------------------- 8. 性能

struct Timing {
    double ns_off = 0.0;
    double ns_on = 0.0;
};

enum class ReadMode { kCopy, kBorrow };

/// publish + read（拷贝或借用）一帧的墙钟时间（多轮取最小值）。
double Measure(const size_t slot, const bool integrity, const size_t iters, ReadMode mode) {
    Arena arena(Ring::RequiredBytes(2, slot, 1, integrity));
    Ring ring(arena.data(), arena.size(), 2, slot, 1, /*init=*/true, 0, integrity);
    auto reader = ring.AttachReader();
    if (!reader.has_value()) {
        return 0.0;
    }

    std::vector<std::byte> msg(slot, std::byte{0x11});
    std::vector<std::byte> out(slot, std::byte{0x00});

    // 预热：把段、CRC 数组、读者槽位都摸一遍。
    for (int i = 0; i < 100; ++i) {
        ring.Publish(msg.data(), slot, Overwrite::kForbid);
        if (mode == ReadMode::kCopy) {
            ring.ReadNext(*reader, out.data(), out.size());
        } else {
            const void* p = nullptr;
            size_t len = 0;
            ring.BorrowNext(*reader, &p, &len);
            ring.ReleaseBorrow(*reader);
        }
    }

    double best = 1e30;
    for (int round = 0; round < 3; ++round) {
        const auto start = std::chrono::steady_clock::now();
        uint64_t sink = 0;
        for (size_t i = 0; i < iters; ++i) {
            // 只改前 8 B：大帧时不要让"造数据"本身主导测量。
            msg[0] = static_cast<std::byte>(i & 0xFFu);
            ring.Publish(msg.data(), slot, Overwrite::kForbid);
            if (mode == ReadMode::kCopy) {
                const ReadStatus status = ring.ReadNext(*reader, out.data(), out.size());
                sink += static_cast<uint64_t>(out[0]) + (status == ReadStatus::kOk ? 1u : 0u);
            } else {
                const void* p = nullptr;
                size_t len = 0;
                const ReadStatus status = ring.BorrowNext(*reader, &p, &len);
                ring.ReleaseBorrow(*reader);
                sink += (status == ReadStatus::kOk && p != nullptr)
                            ? static_cast<uint64_t>(static_cast<const std::byte*>(p)[0])
                            : 0u;
            }
        }
        const auto stop = std::chrono::steady_clock::now();
        const double ns = std::chrono::duration<double, std::nano>(stop - start).count() /
                          static_cast<double>(iters);
        if (ns < best) {
            best = ns;
        }
        if (sink == 0xFFFFFFFFull) {
            std::printf(" ");  // 防优化，不要删
        }
    }
    return best;
}

Timing MeasurePair(size_t slot, size_t iters, ReadMode mode) {
    Timing timing;
    timing.ns_off = Measure(slot, false, iters, mode);
    timing.ns_on = Measure(slot, true, iters, mode);
    return timing;
}

void PrintCostLine(const char* mode, size_t slot, const Timing& timing) {
    const double delta = timing.ns_on - timing.ns_off;
    // 每秒 f 帧时，每帧 delta ns 折合单核占用：delta × f / 1e9。
    const double at_1k = delta * 1000.0 / 1e9 * 100.0;    // %
    const double at_10k = delta * 10000.0 / 1e9 * 100.0;  // %
    const double max_1pct_hz = delta > 0.0 ? 1e7 / delta : 0.0;
    const double copy_ratio = timing.ns_off > 0.0 ? delta / timing.ns_off * 100.0 : 0.0;
    std::printf(
        "  %-6s %5zu B | %8.1f | %8.1f | %+8.1f | %7.1f%% | %7.3f%% | %8.3f%% | %10.0f Hz\n", mode,
        slot, timing.ns_off, timing.ns_on, delta, copy_ratio, at_1k, at_10k, max_1pct_hz);
}

void Performance() {
    std::printf("\n  完整性开销（publish+read 一帧，多轮取最小；CRC 后端 = %s）\n",
                keel::e2e::Crc32cBackendName());
    std::printf(
        "  模式    槽位   |  off ns |   on ns |   +ns | 相对关闭 | 1 kHz  | 10 kHz  | 单核 1%% "
        "上限\n");
    std::printf(
        "  ---------+---------+---------+-------+----------+--------+---------+----------------\n");

    struct Case {
        size_t slot;
        size_t iters;
    };
    const Case cases[] = {{64, 200000}, {1024, 50000}, {4096, 20000}, {16384, 6000}, {65536, 2000}};
    Timing measured[sizeof(cases) / sizeof(cases[0])];

    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        measured[i] = MeasurePair(cases[i].slot, cases[i].iters, ReadMode::kCopy);
        PrintCostLine("copy", cases[i].slot, measured[i]);

        // 只做"没有灾难性回归"的松检查：性能数字受共享测试机负载影响，
        // 硬门禁会变成随机红灯；判据以 docs/45 的实测表为准。
        // sanitizer 构建下 CRC 路径被插桩放大，6 倍上界不再代表产品行为。
        CHECK(measured[i].ns_off > 0.0);
        CHECK(measured[i].ns_on > 0.0);
#if !defined(KEEL_SANITIZER_BUILD) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_UNDEFINED__)
        CHECK(measured[i].ns_on < measured[i].ns_off * 6.0 + 500.0);
#endif
    }

    // 零拷贝路径：省掉 memcpy，但校验的读一遍省不掉。
    const Timing borrow_small = MeasurePair(64, 200000, ReadMode::kBorrow);
    const Timing borrow_large = MeasurePair(65536, 2000, ReadMode::kBorrow);
    PrintCostLine("borrow", 64, borrow_small);
    PrintCostLine("borrow", 65536, borrow_large);

    // 代价换算：同一个实测值，换成"每帧 CRC 净成本 ÷ 帧周期"。
    const Timing& kb = measured[1];     // 1 KB
    const Timing& large = measured[4];  // 64 KB
    std::printf("\n  场景换算（每帧 CRC 净成本 ÷ 帧周期）\n");
    std::printf("    1 KB × 1 kHz : %.1f ns / 1 ms = %.4f%% 的单核\n", kb.ns_on - kb.ns_off,
                (kb.ns_on - kb.ns_off) / 1e6 * 100.0);
    std::printf("    1 KB × 10 kHz: %.1f ns / 100 us = %.3f%% 的单核\n", kb.ns_on - kb.ns_off,
                (kb.ns_on - kb.ns_off) / 1e5 * 100.0);
    std::printf("    64 KB × 1 kHz : %.1f ns / 1 ms = %.3f%% 的单核\n", large.ns_on - large.ns_off,
                (large.ns_on - large.ns_off) / 1e6 * 100.0);
    std::printf("    64 KB × 10 kHz: %.1f ns / 100 us = %.2f%% 的单核\n",
                large.ns_on - large.ns_off, (large.ns_on - large.ns_off) / 1e5 * 100.0);
}

}  // namespace

int main() {
    struct {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"SwitchOnRoundTrip", SwitchOnRoundTrip},
        {"BitFlipEveryBitIsCaught", BitFlipEveryBitIsCaught},
        {"BitFlipInCrcFieldIsCaught", BitFlipInCrcFieldIsCaught},
        {"SwitchOffIsByteIdentical", SwitchOffIsByteIdentical},
        {"LegacySegmentVersionRejected", LegacySegmentVersionRejected},
        {"LoanChecksumsAtCommit", LoanChecksumsAtCommit},
        {"TornIsNotCorrupt", TornIsNotCorrupt},
        {"BorrowVerifiesInPlace", BorrowVerifiesInPlace},
        {"BudgetAccountsForCrcBytes", BudgetAccountsForCrcBytes},
        {"ChannelRejectsMismatchedSwitch", ChannelRejectsMismatchedSwitch},
        {"ChannelCorruptIsNotDelivered", ChannelCorruptIsNotDelivered},
        {"HeaderMismatchAborts", HeaderMismatchAborts},
        {"Performance", Performance},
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

    std::printf("\n%d/%zu cases passed, %d check(s), %d failure(s)\n", passed,
                sizeof(cases) / sizeof(cases[0]), g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
