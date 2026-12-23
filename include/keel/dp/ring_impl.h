// Ring 的内联实现。由 ring.h 在末尾包含，不单独引用。

#pragma once

#include <cstdlib>
#include <new>

#include "keel/e2e.h"  // CRC-32C 复用 E2E 层那份实现（硬件路径/切片/查表三选一）

namespace keel {
namespace dp {

inline Ring::Ring(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity,
                  size_t app_readers, bool hugepage)
    : layout_(ComputeLayout(slot_count, slot_size, max_readers, integrity, hugepage)),
      base_(nullptr),
      owned_(static_cast<std::byte*>(
                 ::operator new(layout_.total_bytes, std::align_val_t(detail::kPageSize))),
             detail::PageAlignedDeleter{}),
      cached_min_(0),
      cached_epoch_(0) {
    if (!detail::IsPowerOfTwo(slot_count) || slot_size == 0 || max_readers == 0)
        std::abort();
    base_ = owned_.get();
    if (reinterpret_cast<uintptr_t>(base_) % detail::kPageSize != 0)
        std::abort();
    std::memset(base_, 0, layout_.total_bytes);
    InitMemory(0, app_readers);
}

inline Ring::Ring(void* base, size_t bytes, size_t slot_count, size_t slot_size, size_t max_readers,
                  bool init, uint64_t writer_pid, bool integrity, size_t app_readers, bool hugepage)
    : layout_(ComputeLayout(slot_count, slot_size, max_readers, integrity, hugepage)),
      base_(static_cast<std::byte*>(base)),
      cached_min_(0),
      cached_epoch_(0) {
    if (!detail::IsPowerOfTwo(slot_count) || slot_size == 0 || max_readers == 0)
        std::abort();
    // 跨进程段由 mmap 映射，基址必然页对齐；这里显式拒绝未对齐的段，
    // 否则 ReaderSlot 的 alignas(64)（以及将来的 mprotect 隔离）会静默失效。
    if (base_ == nullptr || reinterpret_cast<uintptr_t>(base_) % detail::kPageSize != 0)
        std::abort();
    if (bytes < layout_.total_bytes)
        std::abort();
    if (init) {
        std::memset(base_, 0, layout_.total_bytes);
        InitMemory(writer_pid, app_readers);
    } else {
        // 段头的校验开关决定 CRC 数组的位置与段长；与调用方算出来的布局不符时
        // 继续跑会按错误偏移读写。与"bytes 不足"同一处置：拒绝进入运行期。
        // 先看 magic：未初始化的段里那些字段还不算"已构造的原子对象"，不能读。
        const bool header_integrity =
            header()->magic.load(std::memory_order_acquire) == detail::kMagic &&
            header()->integrity.load(std::memory_order_relaxed) != 0;
        if (header_integrity != layout_.integrity)
            std::abort();
    }
}

inline Ring::~Ring() = default;

inline Ring::SegmentInfo Ring::Inspect(const void* base, size_t bytes) {
    SegmentInfo info;
    if (base == nullptr || bytes < detail::kHeaderSize)
        return info;
    const auto* h = reinterpret_cast<const RingHeader*>(base);
    if (h->magic.load(std::memory_order_acquire) != detail::kMagic)
        return info;
    if (h->version.load(std::memory_order_relaxed) != detail::kVersion)
        return info;
    info.slot_count = h->slot_count.load(std::memory_order_relaxed);
    info.slot_size = h->slot_size.load(std::memory_order_relaxed);
    info.max_readers = h->max_readers.load(std::memory_order_relaxed);
    info.app_readers = h->app_readers.load(std::memory_order_relaxed);
    info.integrity = h->integrity.load(std::memory_order_relaxed) != 0;
    info.writer_pid = h->writer_pid.load(std::memory_order_relaxed);
    info.valid = info.slot_count != 0 && info.slot_size != 0 && info.max_readers != 0;
    return info;
}

inline void Ring::InitMemory(uint64_t writer_pid, size_t app_readers) {
    // 在原始字节上就地构造原子类型。
    new (base_ + layout_.off_header) RingHeader();
    for (size_t i = 0; i < layout_.max_readers; ++i) {
        std::byte* p = base_ + layout_.off_readers + i * detail::kReaderStride;
        auto* slot = new (p) ReaderSlot();
        slot->cursor.store(0, std::memory_order_relaxed);
        slot->lease_ns.store(0, std::memory_order_relaxed);
        slot->state.store(detail::kStateFree, std::memory_order_relaxed);
    }
    for (size_t i = 0; i < layout_.slot_count; ++i) {
        new (&mark(i)) std::atomic<uint64_t>(kUnwritten);
    }
    if (layout_.integrity) {
        auto* c = crc();
        for (size_t i = 0; i < layout_.slot_count; ++i) {
            new (&c[i]) std::atomic<uint32_t>(0);
        }
    }

    RingHeader* h = header();
    h->version.store(detail::kVersion, std::memory_order_relaxed);
    h->slot_count.store(static_cast<uint32_t>(layout_.slot_count), std::memory_order_relaxed);
    h->slot_size.store(static_cast<uint32_t>(layout_.slot_size), std::memory_order_relaxed);
    h->max_readers.store(static_cast<uint32_t>(layout_.max_readers), std::memory_order_relaxed);
    h->latest_seq.store(0, std::memory_order_relaxed);
    h->readers_epoch.store(1, std::memory_order_relaxed);
    h->torn.store(0, std::memory_order_relaxed);
    h->evicted.store(0, std::memory_order_relaxed);
    h->lease_timeout_ns.store(100ull * 1000 * 1000, std::memory_order_relaxed);
    h->integrity.store(layout_.integrity ? 1u : 0u, std::memory_order_relaxed);
    h->corrupt.store(0, std::memory_order_relaxed);
    const size_t app =
        app_readers == 0 || app_readers > layout_.max_readers ? layout_.max_readers : app_readers;
    h->app_readers.store(static_cast<uint32_t>(app), std::memory_order_relaxed);
    // 写者身份先于 magic：另一个进程看到 magic 时就能判断写者是死是活。
    h->writer_pid.store(writer_pid, std::memory_order_relaxed);
    // magic 最后写：其他进程看到它即表示布局已就绪。
    h->magic.store(detail::kMagic, std::memory_order_release);
}

inline void Ring::SetLeaseTimeout(uint64_t ns) {
    header()->lease_timeout_ns.store(ns, std::memory_order_relaxed);
}

inline size_t Ring::slot_count() const {
    return layout_.slot_count;
}
inline size_t Ring::slot_size() const {
    return layout_.slot_size;
}

inline uint64_t Ring::latest_seq() const {
    return header()->latest_seq.load(std::memory_order_acquire);
}
inline uint64_t Ring::torn_count() const {
    return header()->torn.load(std::memory_order_relaxed);
}
inline uint64_t Ring::evicted_count() const {
    return header()->evicted.load(std::memory_order_relaxed);
}
inline uint64_t Ring::corrupt_count() const {
    return header()->corrupt.load(std::memory_order_relaxed);
}
inline uint64_t Ring::writer_pid() const {
    return header()->writer_pid.load(std::memory_order_acquire);
}

inline bool Ring::poisoned() const {
    return header()->poisoned.load(std::memory_order_acquire) != 0;
}

inline void Ring::MarkPoisoned() {
    header()->poisoned.store(1u, std::memory_order_release);
}
inline bool Ring::ClaimWriter(uint64_t expected, uint64_t desired) {
    if (!initialized() || desired == 0)
        return false;
    return header()->writer_pid.compare_exchange_strong(
        expected, desired, std::memory_order_acq_rel, std::memory_order_acquire);
}
inline uint64_t Ring::reader_cursor(uint32_t reader_id) const {
    return reader(reader_id)->cursor.load(std::memory_order_acquire);
}

inline void Ring::SetNotify(bool on) {
    header()->notify.store(on ? 1u : 0u, std::memory_order_release);
    header()->notify_pending.store(0, std::memory_order_release);
}

inline bool Ring::notify_enabled() const {
    return header()->notify.load(std::memory_order_acquire) != 0;
}

inline bool Ring::ArmNotify() {
    uint32_t expected = 0;
    return header()->notify_pending.compare_exchange_strong(expected, 1u, std::memory_order_acq_rel,
                                                            std::memory_order_acquire);
}

inline void Ring::ClearNotify() {
    header()->notify_pending.store(0, std::memory_order_release);
}

inline uint32_t* Ring::NotifyWord() {
    return reinterpret_cast<uint32_t*>(&header()->notify_pending);
}

inline PublishStatus Ring::Publish(const void* data, size_t len, Overwrite policy,
                                   uint64_t* out_seq) {
    if (!initialized())
        return PublishStatus::kNotInitialized;
    if (len > layout_.slot_size)
        return PublishStatus::kPayloadTooLarge;

    RingHeader* h = header();
    const uint64_t seq = h->latest_seq.load(std::memory_order_relaxed);
    const size_t idx = static_cast<size_t>(seq & (layout_.slot_count - 1));

    // kAllow 不查水位，但**仍然要周期性回收死读者**，否则 ReaderSlot 会被耗尽。
    if ((seq & detail::kEvictSweepMask) == 0)
        EvictDeadReaders();

    if (!MakeRoom(seq, policy))
        return PublishStatus::kFull;

    // seqlock 写侧：先置"写入中"（奇数），写载荷，再置稳定值（偶数）。
    //
    // 中间那次屏障不能省：没有它，"写入中"这一笔有可能晚于载荷写被别的核看到，
    // 于是读者可能拿到旧稳定标记 + 半新半旧的载荷，两次比较都通过。x86 TSO
    // 下它是空操作，ARM64 上是 dmb ish（见 docs/16-loan.md §3.2）。
    mark(idx).store((seq << 1) | 1, std::memory_order_relaxed);
    keel::detail::SeqlockWriteBarrier();
    std::byte* slot = payload() + idx * layout_.slot_size;
    keel::detail::SeqlockCopy(slot, data, len);
    // 没有长度字段的槽位，读者按整槽读取。len 之后若不清掉，就是上一帧的残字节。
    if (len < layout_.slot_size) {
        std::memset(slot + len, 0, layout_.slot_size - len);
    }
    if (layout_.integrity) {
        // 覆盖**整个槽位**而不是 len：读者拿到的就是 slot_size 字节，校验必须覆盖
        // 同一段区间。len 之后已经清成 0，CRC 保护的是「这次写入 + 尾部零」，
        // 不是上一帧留下的字节。
        crc()[idx].store(keel::e2e::Crc32c(slot, layout_.slot_size),
                         std::memory_order_relaxed);
        // 顺序：CRC 的 relaxed 存储在 release 存储 mark 之前，release 保证它对
        // acquire 读到 mark 的读者可见（与载荷的可见性同一条排序，不需要额外屏障）。
    }
    mark(idx).store(seq << 1, std::memory_order_release);
    h->latest_seq.store(seq + 1, std::memory_order_release);

    // 与两阶段写交错：成功的 Publish 已经把这一帧写进同一个槽位（seq 相同），
    // 未完成的 loan 因此不再代表该槽位的内容，就地作废。
    if (loan_open_) {
        loan_open_ = false;
        ++loans_invalidated_;
    }

    if (out_seq != nullptr)
        *out_seq = seq;
    return PublishStatus::kOk;
}

inline LoanStatus Ring::BeginLoan(size_t len, Overwrite policy, WriteLoan* out) {
    if (!initialized())
        return LoanStatus::kNotInitialized;
    if (out == nullptr)
        return LoanStatus::kInvalidArgument;
    if (len > layout_.slot_size)
        return LoanStatus::kPayloadTooLarge;
    if (loan_open_)
        return LoanStatus::kBusy;

    RingHeader* h = header();
    const uint64_t seq = h->latest_seq.load(std::memory_order_relaxed);
    const size_t idx = static_cast<size_t>(seq & (layout_.slot_count - 1));

    if ((seq & detail::kEvictSweepMask) == 0)
        EvictDeadReaders();

    // queue 语义要先确认槽位真的空出来了（水位）；latest 语义允许覆盖。
    // 这一步必须留在 BeginLoan：它决定了失败是"现在就知道"还是"写了一半才知道"。
    if (!MakeRoom(seq, policy))
        return LoanStatus::kFull;

    // seqlock 写侧第一段：先声明"写入中"，再放写屏障，之后调用方的写入才会
    // 有序地落在标记之后。屏障的理由与 Publish 完全相同，但这里更要紧：
    // 载荷是**调用方**在函数返回后写的，编译器看得到整段代码。
    mark(idx).store((seq << 1) | 1, std::memory_order_relaxed);
    keel::detail::SeqlockWriteBarrier();

    loan_open_ = true;
    // 不在这里清整槽：1 MB 的 memset 会落在可见时间外面的准备阶段，而且调用方
    // 接着就会覆写自己要发的字节。短长度的尾部改在 CommitLoan(loan, len) 里清。
    std::byte* loan_slot = payload() + idx * layout_.slot_size;
    open_loan_ = WriteLoan{this, loan_slot, layout_.slot_size, seq, idx};
    *out = open_loan_;
    return LoanStatus::kOk;
}

inline LoanStatus Ring::CommitLoan(const WriteLoan& loan) {
    return CommitLoan(loan, loan.capacity);
}

inline LoanStatus Ring::CommitLoan(const WriteLoan& loan, size_t len) {
    if (!initialized())
        return LoanStatus::kNotInitialized;
    if (loan.owner != this)
        return LoanStatus::kStale;
    if (!loan_open_ || open_loan_.seq != loan.seq || open_loan_.index != loan.index)
        return LoanStatus::kStale;
    if (len > layout_.slot_size)
        return LoanStatus::kPayloadTooLarge;

    RingHeader* h = header();
    // loan 期间环被别的写推进过（调用方把 Publish 与 Loan 交错了）：这个槽位
    // 已经不属于这笔 loan，提交它等于发布混合内容，明确作废而不是硬写。
    if (h->latest_seq.load(std::memory_order_acquire) != loan.seq) {
        loan_open_ = false;
        return LoanStatus::kStale;
    }

    loan_open_ = false;
    // 短长度只清尾。满槽提交不再 memset：那一次清零和随后的整槽写入是同一笔带宽。
    if (len < layout_.slot_size) {
        std::memset(payload() + loan.index * layout_.slot_size + len, 0, layout_.slot_size - len);
    }
    // 收尾与 Publish 完全一致：稳定标记（release）在前，序号（release）在后。
    // 读者要么看不到这一帧（latest_seq 没动），要么看到完整的它。
    if (layout_.integrity) {
        // CRC 必须在**提交时**算：BeginLoan 只给了指针，载荷是调用方在这之后写的。
        // 这里调用方已经写完，CRC 覆盖整个槽位，随后的 release mark 让它对读者可见。
        crc()[loan.index].store(
            keel::e2e::Crc32c(payload() + loan.index * layout_.slot_size, layout_.slot_size),
            std::memory_order_relaxed);
    }
    mark(loan.index).store(loan.seq << 1, std::memory_order_release);
    h->latest_seq.store(loan.seq + 1, std::memory_order_release);
    return LoanStatus::kOk;
}

inline LoanStatus Ring::DiscardLoan(const WriteLoan& loan) {
    if (loan.owner != this)
        return LoanStatus::kStale;
    if (!loan_open_ || open_loan_.seq != loan.seq)
        return LoanStatus::kStale;
    // 不推进 latest_seq，也**不恢复旧标记**：载荷可能已经被写了一部分，
    // 恢复旧标记等于把半截数据当成旧帧交给读者。标记停在"写入中"，读者看到
    // 的是 kTorn；下一笔同 seq 的写（Loan 或 Publish）会重新声明这个槽位。
    loan_open_ = false;
    ++loans_discarded_;
    return LoanStatus::kOk;
}

inline bool Ring::ReserveSlot(uint64_t seq) {
    const uint64_t k = layout_.slot_count;
    if (seq < k)
        return true;  // 环还没绕第一圈

    RingHeader* h = header();
    const uint64_t epoch = h->readers_epoch.load(std::memory_order_acquire);
    uint64_t min = cached_min_;

    // ① 读者集合变了，或 ② 缓存老化到可能过期。
    // 不做时间节流：曾试过"同一 seq 在 1 µs 内不重扫"，结果读者刚推进也会被判满
    // ——queue 语义下这是延迟 bug。正确性优先。
    // 代价：kFull 忙等时每次尝试都要 N 次跨核读（见 tests/ring_stress.md）。
    if (epoch != cached_epoch_ || seq >= min + k) {
        min = ScanMinCursor(seq);
        cached_min_ = min;
        cached_epoch_ = epoch;
    }
    return seq < min + k;  // 等价于 min > seq - K
}

inline void Ring::EvictDeadReaders() {
    RingHeader* h = header();
    const uint64_t now = detail::NowNs();
    const uint64_t timeout = h->lease_timeout_ns.load(std::memory_order_relaxed);

    for (size_t i = 0; i < layout_.max_readers; ++i) {
        ReaderSlot* r = reader(static_cast<uint32_t>(i));
        const uint32_t state = r->state.load(std::memory_order_acquire);
        if (state != detail::kStateAttached && state != detail::kStateAttaching)
            continue;
        const uint64_t lease = r->lease_ns.load(std::memory_order_acquire);
        // lease_ns==0 表示 Attach 还没把心跳写进去。CLOCK_MONOTONIC 的原点是
        // 开机，now-0 几乎一定超过 100 ms 租约，会把刚挂上的读者立刻踢掉。
        if (lease != 0 && now > lease && now - lease > timeout) {
            uint32_t expected = state;
            if (r->state.compare_exchange_strong(expected, detail::kStateEvicted,
                                                 std::memory_order_acq_rel)) {
                r->pad.store(0, std::memory_order_release);
                h->evicted.fetch_add(1, std::memory_order_relaxed);
                h->readers_epoch.fetch_add(1, std::memory_order_release);
            }
        }
    }
}

inline size_t Ring::AppReaderLimit() const {
    if (!initialized()) {
        return 0;
    }
    const uint32_t app = header()->app_readers.load(std::memory_order_acquire);
    if (app == 0 || static_cast<size_t>(app) > layout_.max_readers) {
        return layout_.max_readers;
    }
    return static_cast<size_t>(app);
}

inline uint64_t Ring::ScanMinCursor(uint64_t seq) {
    EvictDeadReaders();  // 先把死读者清掉，再算最小游标
    uint64_t min = seq;  // 无存活读者时无约束（**不用哨兵最大值**，否则 +K 会回绕）
    // 调试读者不进水位：监视器采样落后时不能把 queue 通道的写者堵住。
    const size_t limit = AppReaderLimit();
    for (size_t i = 0; i < limit; ++i) {
        ReaderSlot* r = reader(static_cast<uint32_t>(i));
        if (!detail::ReaderHoldsCursor(r->state.load(std::memory_order_acquire)))
            continue;
        const uint64_t c = r->cursor.load(std::memory_order_acquire);
        if (c < min)
            min = c;
    }
    return min;
}

inline std::optional<uint32_t> Ring::AttachInRange(size_t begin, size_t end) {
    if (!initialized() || begin >= end || end > layout_.max_readers)
        return std::nullopt;
    RingHeader* h = header();
    for (size_t i = begin; i < end; ++i) {
        ReaderSlot* r = reader(static_cast<uint32_t>(i));
        // 允许复用被驱逐的槽位，否则长期运行会耗尽 max_readers。
        uint32_t expected = r->state.load(std::memory_order_acquire);
        if (expected != detail::kStateFree && expected != detail::kStateEvicted)
            continue;
        if (r->state.compare_exchange_strong(expected, detail::kStateAttaching,
                                             std::memory_order_acq_rel)) {
            const uint64_t latest = h->latest_seq.load(std::memory_order_acquire);
            r->cursor.store(latest, std::memory_order_release);
            r->pad.store(0, std::memory_order_release);
            // 先写租约再把状态发布成 attached。否则写者可能在 attached_readers
            // 握手后立刻扫到 lease_ns==0，按开机时钟把新读者驱逐掉。
            r->lease_ns.store(detail::NowNs(), std::memory_order_release);
            uint32_t publishing = detail::kStateAttaching;
            if (!r->state.compare_exchange_strong(publishing, detail::kStateAttached,
                                                 std::memory_order_acq_rel)) {
                // 挂接窗口里被驱逐或拆掉：槽位已不属于这次 Attach。
                continue;
            }
            // 读者集合变化：让写者的水位缓存失效。不能改写写者私有变量。
            h->readers_epoch.fetch_add(1, std::memory_order_release);
            return static_cast<uint32_t>(i);
        }
    }
    return std::nullopt;
}

inline std::optional<uint32_t> Ring::AttachReader() {
    return AttachInRange(0, AppReaderLimit());
}

inline std::optional<uint32_t> Ring::AttachDebugReader() {
    const size_t begin = AppReaderLimit();
    if (begin >= layout_.max_readers) {
        return std::nullopt;
    }
    const std::optional<uint32_t> id = AttachInRange(begin, layout_.max_readers);
    if (!id.has_value()) {
        return std::nullopt;
    }
    // AttachInRange 把游标放在 latest_seq 上，ReadLatest 会把它当成"已经看过"。
    // 监视器挂上就要能读到环里已经有的那一帧，所以退一格。调试槽不进水位，
    // 退这一格不会挡住写者。
    const uint64_t latest = header()->latest_seq.load(std::memory_order_acquire);
    if (latest > 0) {
        reader(*id)->cursor.store(latest - 1, std::memory_order_release);
    }
    return id;
}

inline void Ring::Touch(uint32_t reader_id) {
    reader(reader_id)->lease_ns.store(detail::NowNs(), std::memory_order_relaxed);
}

inline void Ring::DetachReader(uint32_t reader_id) {
    if (!initialized())
        return;
    ReaderSlot* r = reader(reader_id);
    uint32_t expected = r->state.load(std::memory_order_acquire);
    if (expected != detail::kStateAttached && expected != detail::kStateEvicted &&
        expected != detail::kStateAttaching)
        return;
    if (r->state.compare_exchange_strong(expected, detail::kStateFree, std::memory_order_acq_rel)) {
        r->pad.store(0, std::memory_order_release);
        header()->readers_epoch.fetch_add(1, std::memory_order_release);
    }
}

inline size_t Ring::attached_readers() const {
    if (!initialized())
        return 0;
    size_t n = 0;
    for (size_t i = 0; i < layout_.max_readers; ++i) {
        if (reader(static_cast<uint32_t>(i))->state.load(std::memory_order_acquire) ==
            detail::kStateAttached) {
            ++n;
        }
    }
    return n;
}

inline bool Ring::ChecksumOk(size_t idx) const {
    // 只读一遍段内载荷，不拷贝。e2e 的 CRC 选中的是硬件路径（x86 SSE4.2 /
    // aarch64 CRC32X），没有硬件指令时自动退到 slice-by-8，结果逐字节相同。
    const auto* p = reinterpret_cast<const uint8_t*>(payload() + idx * layout_.slot_size);
    return keel::e2e::Crc32c(p, layout_.slot_size) == crc()[idx].load(std::memory_order_relaxed);
}

inline ReadStatus Ring::ReadLatest(uint32_t reader_id, void* out, size_t out_len,
                                   uint64_t* out_seq) {
    if (!initialized())
        return ReadStatus::kNotInitialized;
    if (out_len < layout_.slot_size)
        return ReadStatus::kTooSmall;

    RingHeader* h = header();
    ReaderSlot* slot = reader(reader_id);
    const uint64_t latest = h->latest_seq.load(std::memory_order_acquire);
    if (slot->cursor.load(std::memory_order_relaxed) >= latest)
        return ReadStatus::kEmpty;

    const uint64_t seq = latest - 1;
    const size_t idx = static_cast<size_t>(seq & (layout_.slot_count - 1));

    const uint64_t before = mark(idx).load(std::memory_order_acquire);
    if ((before & 1u) != 0 || (before >> 1) != seq) {
        h->torn.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(latest, std::memory_order_release);
        return ReadStatus::kTorn;
    }

    // 校验在**拷贝之前**：kCorrupt 时调用方的缓冲区一个字节都不该被坏帧污染。
    if (layout_.integrity && !ChecksumOk(idx)) {
        // CRC 不符有两种可能：帧真的坏了，或（仅 kAllow）校验期间被写者覆盖。
        // 用 mark 区分——变了就是竞争（kTorn，重试），没变才是数据错误（kCorrupt）。
        if (mark(idx).load(std::memory_order_acquire) != before) {
            h->torn.fetch_add(1, std::memory_order_relaxed);
            slot->cursor.store(latest, std::memory_order_release);
            return ReadStatus::kTorn;
        }
        h->corrupt.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(latest, std::memory_order_release);
        return ReadStatus::kCorrupt;
    }

    keel::detail::SeqlockCopy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
    keel::detail::SeqlockReadBarrier();

    const uint64_t after = mark(idx).load(std::memory_order_acquire);
    if (after != before) {  // 拷贝期间被覆盖
        h->torn.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(latest, std::memory_order_release);
        return ReadStatus::kTorn;
    }

    slot->cursor.store(latest, std::memory_order_release);
    if (out_seq != nullptr)
        *out_seq = seq;
    return ReadStatus::kOk;
}

inline ReadStatus Ring::ReadNext(uint32_t reader_id, void* out, size_t out_len, uint64_t* out_seq) {
    if (!initialized())
        return ReadStatus::kNotInitialized;
    if (out_len < layout_.slot_size)
        return ReadStatus::kTooSmall;

    RingHeader* h = header();
    ReaderSlot* slot = reader(reader_id);
    const uint64_t cur = slot->cursor.load(std::memory_order_relaxed);
    if (cur >= h->latest_seq.load(std::memory_order_acquire))
        return ReadStatus::kEmpty;

    const size_t idx = static_cast<size_t>(cur & (layout_.slot_count - 1));
    const uint64_t before = mark(idx).load(std::memory_order_acquire);
    if ((before & 1u) != 0 || (before >> 1) != cur) {
        h->torn.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(cur + 1, std::memory_order_release);
        return ReadStatus::kTorn;
    }

    // 与 ReadLatest 同一条策略：先校验、后拷贝，坏帧不进调用方缓冲区。
    if (layout_.integrity && !ChecksumOk(idx)) {
        if (mark(idx).load(std::memory_order_acquire) != before) {
            h->torn.fetch_add(1, std::memory_order_relaxed);
            slot->cursor.store(cur + 1, std::memory_order_release);
            return ReadStatus::kTorn;
        }
        h->corrupt.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(cur + 1, std::memory_order_release);
        return ReadStatus::kCorrupt;
    }

    keel::detail::SeqlockCopy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
    keel::detail::SeqlockReadBarrier();

    const uint64_t after = mark(idx).load(std::memory_order_acquire);
    if (after != before) {
        h->torn.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(cur + 1, std::memory_order_release);
        return ReadStatus::kTorn;
    }

    slot->cursor.store(cur + 1, std::memory_order_release);
    if (out_seq != nullptr)
        *out_seq = cur;
    return ReadStatus::kOk;
}

inline ReadStatus Ring::BorrowNext(uint32_t reader_id, const void** out, size_t* out_len,
                                   uint64_t* out_seq) {
    if (!initialized())
        return ReadStatus::kNotInitialized;
    if (out == nullptr || out_len == nullptr)
        return ReadStatus::kTooSmall;

    RingHeader* h = header();
    ReaderSlot* slot = reader(reader_id);
    const uint64_t cur = slot->cursor.load(std::memory_order_relaxed);
    if (cur >= h->latest_seq.load(std::memory_order_acquire))
        return ReadStatus::kEmpty;

    const size_t idx = static_cast<size_t>(cur & (layout_.slot_count - 1));
    // 标记和载荷不在同一条缓存行。先把载荷行拉进来，和下面这次标记加载重叠，
    // 读者拿到槽位后再去读首字节就不必再等一轮跨核。
#if defined(__GNUC__) || defined(__clang__)
    __builtin_prefetch(payload() + idx * layout_.slot_size, 0, 3);
#endif
    // 先钉槽再复核标记：钉住之后写者 MakeRoom 会看到 SlotPinned，不能覆盖。
    slot->pad.store(1, std::memory_order_release);
    const uint64_t before = mark(idx).load(std::memory_order_acquire);
    if ((before & 1u) != 0 || (before >> 1) != cur) {
        // 借不到稳定版本：跳过这一条，避免读者卡死在原地。
        slot->pad.store(0, std::memory_order_release);
        h->torn.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(cur + 1, std::memory_order_release);
        return ReadStatus::kTorn;
    }

    // 零拷贝路径同样校验：只读一遍、不拷贝，代价与拷贝路径的校验相当，却省掉了
    // memcpy。kForbid 下槽位在整个借用期被水位钉住，这次校验对整段借用期有效。
    if (layout_.integrity && !ChecksumOk(idx)) {
        if (mark(idx).load(std::memory_order_acquire) != before) {
            slot->pad.store(0, std::memory_order_release);
            h->torn.fetch_add(1, std::memory_order_relaxed);
            slot->cursor.store(cur + 1, std::memory_order_release);
            return ReadStatus::kTorn;
        }
        slot->pad.store(0, std::memory_order_release);
        h->corrupt.fetch_add(1, std::memory_order_relaxed);
        slot->cursor.store(cur + 1, std::memory_order_release);
        return ReadStatus::kCorrupt;
    }

    // 游标**不前进**：水位因此继续保护这个槽位，写者不会覆盖它。
    // pad 记下“正在借用”。drop_oldest 只推进 pad 为 0 的读者。
    *out = payload() + idx * layout_.slot_size;
    *out_len = layout_.slot_size;
    if (out_seq != nullptr)
        *out_seq = cur;
    return ReadStatus::kOk;
}

inline void Ring::ReleaseBorrow(uint32_t reader_id) {
    ReaderSlot* slot = reader(reader_id);
    slot->pad.store(0, std::memory_order_release);
    const uint64_t cur = slot->cursor.load(std::memory_order_relaxed);
    slot->cursor.store(cur + 1, std::memory_order_release);
}

inline void Ring::RewindToRetained(uint32_t reader_id) {
    if (!initialized()) {
        return;
    }
    const uint64_t latest = header()->latest_seq.load(std::memory_order_acquire);
    const uint64_t depth = layout_.slot_count;
    const uint64_t start = latest > depth ? latest - depth : 0;
    reader(reader_id)->cursor.store(start, std::memory_order_release);
    header()->readers_epoch.fetch_add(1, std::memory_order_release);
}

inline bool Ring::SlotPinned(uint64_t seq) const {
    const size_t mask = layout_.slot_count - 1;
    const size_t limit = AppReaderLimit();
    for (size_t i = 0; i < limit; ++i) {
        ReaderSlot* r = reader(static_cast<uint32_t>(i));
        if (!detail::ReaderHoldsCursor(r->state.load(std::memory_order_acquire))) {
            continue;
        }
        if (r->pad.load(std::memory_order_acquire) == 0) {
            continue;
        }
        const uint64_t cursor = r->cursor.load(std::memory_order_acquire);
        if ((cursor & mask) == (seq & mask)) {
            return true;
        }
    }
    return false;
}

inline bool Ring::MakeRoom(uint64_t seq, Overwrite policy) {
    if (SlotPinned(seq)) {
        return false;
    }
    if (policy == Overwrite::kAllow) {
        return true;
    }
    if (policy == Overwrite::kForbid) {
        return ReserveSlot(seq);
    }
    const uint64_t depth = layout_.slot_count;
    for (size_t attempt = 0; attempt <= depth; ++attempt) {
        if (ReserveSlot(seq)) {
            return true;
        }
        bool moved = false;
        const size_t limit = AppReaderLimit();
        for (size_t i = 0; i < limit; ++i) {
            ReaderSlot* r = reader(static_cast<uint32_t>(i));
            if (!detail::ReaderHoldsCursor(r->state.load(std::memory_order_acquire))) {
                continue;
            }
            if (r->pad.load(std::memory_order_acquire) != 0) {
                continue;
            }
            uint64_t cursor = r->cursor.load(std::memory_order_acquire);
            if (seq >= cursor + depth) {
                if (r->cursor.compare_exchange_weak(cursor, cursor + 1, std::memory_order_acq_rel,
                                                    std::memory_order_acquire)) {
                    ++dropped_;
                    moved = true;
                } else if (seq >= cursor + depth &&
                           r->pad.load(std::memory_order_acquire) == 0) {
                    // 读者刚自己前进了。再试一次，避免把新游标写回旧值。
                    if (r->cursor.compare_exchange_weak(cursor, cursor + 1,
                                                        std::memory_order_acq_rel,
                                                        std::memory_order_acquire)) {
                        ++dropped_;
                        moved = true;
                    }
                }
            }
        }
        if (!moved) {
            return false;
        }
        header()->readers_epoch.fetch_add(1, std::memory_order_release);
    }
    return ReserveSlot(seq);
}

}  // namespace dp
}  // namespace keel
