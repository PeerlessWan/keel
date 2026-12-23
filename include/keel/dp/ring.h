// Keel 数据面：单写者广播环（SPMC），**偏移量布局**，可直接落在共享内存段上。
//
// 设计规格见 docs/14-rebuild-from-scratch.md §4 与 docs/15-datapath-spec.md。
//
// 三条不变量（改动前必须先读）：
//   1. Publish 只能由一个线程调用（单写者）。
//   2. 每个 reader 的 ReadLatest / ReadNext / Touch 只能由它自己的线程调用。
//   3. 水位缓存有两个失效来源：老化（seq >= cached_min + K）与读者集合变化
//      （readers_epoch）。缺任何一条都会让慢读者被覆盖。
//
// 布局约束：所有跨进程可见的状态都按**偏移**寻址，段内不存任何指针。
// 同一份 Ring 类既用于进程内（自建 arena），也用于跨进程（mmap 段），
// 以免出现第二套实现（第五轮审计 D-11 的教训）。
//
// 热点路径上没有原子 RMW：写者一次 release 存储，读者只写自己缓存行的游标。
//
// 槽位完整性校验（可选，见 docs/71-ring-integrity.md）：
//   - 关闭时（默认）段长公式、所有偏移与旧布局**逐字节相同**，热路径上不多一条指令；
//   - 打开时载荷之后多一块 slot_count × 4 B 的 CRC-32C 数组，发布侧写、读取侧验；
//   - CRC 由段头记录（`integrity`），两端不一致直接拒绝挂载，绝不"降级成不校验"。

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>

#include "keel/detail/seqlock_barrier.h"

namespace keel {
namespace dp {

enum class Overwrite {
    kForbid,      // queue 语义：不覆盖未消费的槽，环满返回 kFull
    kAllow,       // latest 语义：允许覆盖，读者靠 seqlock 发现撕裂
    kDropOldest,  // 不阻塞；丢掉还没被借用的最旧槽。全部借出时返回 kFull
};

enum class PublishStatus {
    kOk,
    kPayloadTooLarge,
    kPayloadShort,  // 定长通道要求写满 payload_bytes；短写会在槽尾留下上一帧
    kFull,
    kNotInitialized,
    kPoisoned
};

enum class ReadStatus {
    kOk,
    kEmpty,
    kTooSmall,
    /// 帧还没写完（标记仍是奇数），或读拷贝期间被写者覆盖：**暂时性竞争**，重试即可。
    kTorn,
    kNotInitialized,
    /// 帧已经写完、标记也稳定，但内容与发布时记下的 CRC-32C 不符：**数据坏了**。
    ///
    /// **不能**与 kTorn 合并：撕裂是"还没写完"（重试），损坏是"写完了但内容错了"
    /// （该报警 / 上报 DTC）。两者在 `RingHeader` 里分别计数（torn / corrupt）。
    /// 仅在开启槽位完整性校验时出现；kCorrupt 时调用方的 out 缓冲区**一个字节都
    /// 不会被写**（校验发生在拷贝之前），所以不存在"返回 kCorrupt 但坏数据已经
    /// 躺进 out"的静默通道。
    kCorrupt,
    /// 通道已被毒化锁存：连续损坏或认证失败达到阈值之后，后续读写都返回它，
    /// 不再把后面的槽位当成好数据。与单次 kCorrupt 不同，重试不会自己恢复。
    kPoisoned,
};

/// 发布侧两阶段写（Loan）的状态码。
///
/// 前五个由 `Ring` 产生，后三个由通道层（`Publisher`）补上。两层共用一套枚举，
/// 调用方拿到状态后不需要再做一次映射——这也是为什么它不叫 `BeginLoanStatus`：
/// 预留在 Ring、提交在 Publisher，而用户只关心"这一笔 loan 到底怎么了"。
enum class LoanStatus {
    kOk,
    kBusy,             // 已有一笔未完成的 loan（同一写者同时只允许一笔，见 BeginLoan）
    kPayloadTooLarge,  // size > slot_size
    kFull,             // 仅 queue 语义：环满（槽位仍被读者占着）
    kNotInitialized,   // Ring / Publisher 未就绪
    kStale,            // 句柄失效：重复提交 / 已被放弃 / 被 Publish 作废 / 属于别的环
    kOwnerGone,        // 宿主 Publisher 已销毁（只比共享存活记录，不解引用旧 Ring）
    kInvalidArgument,  // out == nullptr
};

/// 通道段在应用订阅者之外预留的调试读者数。只给监视器临时挂上，不参与队列水位。
/// 原始 `Ring`（测试里按精确读者数自建的那份）不自动加这块：调用方把
/// `app_readers` 留成 0 时，全部槽位仍是应用读者。
constexpr size_t kDebugReaderSlots = 2;

/// 通道段的读者槽位数：应用订阅者 + 调试名额。溢出时返回 size_t 最大值，
/// 调用方按"装不下"处理。
inline size_t WithDebugReaders(size_t app_readers) {
    constexpr size_t kMax = static_cast<size_t>(-1);
    if (app_readers > kMax - kDebugReaderSlots) {
        return kMax;
    }
    return app_readers + kDebugReaderSlots;
}

namespace detail {

constexpr uint32_t kStateFree = 0;
constexpr uint32_t kStateAttached = 1;
constexpr uint32_t kStateEvicted = 2;
// 已抢到槽位、正在写 cursor/lease。写者把它算进水位，但 attached_readers
// 只统计 attached：握手必须等到租约已经落盘，否则 seq=0 的驱逐扫描会把
// lease_ns 仍为 0 的新读者当成开机以来从未心跳。
constexpr uint32_t kStateAttaching = 3;

inline bool ReaderHoldsCursor(uint32_t state) {
    return state == kStateAttached || state == kStateAttaching;
}

constexpr uint64_t kMagic = 0x4B45454C52494E47ull;  // "KEELRING"
/// 段头语义版本。
///
/// v2 相对 v1 只**增加**了 `integrity` / `corrupt` 两个字段（都在 128 B 头部预留区
/// 内，旧段那两处是 0），数据面偏移没变；但"校验开/关"是必须两端一致的语义，
/// 旧二进制不认识这个字段。因此升版本，让新旧混跑**明确拒绝**，而不是让旧读者
/// 静默地"读到正确数据但不校验"——那正是本特性要消灭的静默降级。
///
/// v3 在同一块预留区里增加 `app_readers`：通道段的 `max_readers` 比应用订阅者
/// 多出固定的调试名额。旧读者若按"每个槽位都参与水位"来挂，会把监视器算进
/// 队列背压。升版本后旧段直接拒绝挂载。
constexpr uint32_t kVersion = 4;
constexpr size_t kHugePage = 2u * 1024u * 1024u;

// 租约时间戳会写进共享内存、由**另一个进程**读出来比较，因此必须用系统级
// 单调时钟。steady_clock::time_since_epoch() 在 Linux 上是 CLOCK_MONOTONIC，
// 各进程同源可比；不能像进程内计时那样减掉本进程的 t0——两个进程的 t0 不同，
// 减完以后 lease_ns 与 now 属于两个原点，跨进程驱逐会误判（要么永不超时，
// 要么刚挂上就被踢掉）。
inline uint64_t NowNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

inline size_t AlignUp(size_t v, size_t a) {
    return (v + a - 1) & ~(a - 1);
}

inline bool IsPowerOfTwo(size_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

// 读者槽位按 4 KB 步进。这里 4096 是**布局常量**，不是对内核页大小的假设：
// 布局只要求偏移按 alignof(ReaderSlot)=64 对齐，页大小更大时对齐只会更强。
// 取 4 KB 是为了在 4 KB 页的机器上让每个读者独占一页，将来可以用 mprotect
// 做读者间写隔离（目前未启用保护，所以 64 KB 页内核上也不会出错）。
constexpr size_t kPageSize = 4096;
constexpr size_t kReaderStride = kPageSize;
constexpr size_t kMarkStride = 64;
constexpr size_t kHeaderSize = 128;

/// 每槽 CRC 字段的字节数（CRC-32C）。只在 `integrity == true` 时占用段内空间。
constexpr size_t kCrcSize = 4;

/// 每 4096 次发布扫一次死读者（kAllow 也扫，否则槽位泄漏）。
constexpr uint64_t kEvictSweepMask = 0xFFF;

// 跨进程共享的结构必须是可平凡复制、且原子操作是无锁且与地址无关的。
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free");

/// 自建 arena 也必须按页对齐：ReaderSlot 是 alignas(64)，而 `new std::byte[]`
/// 只保证 16 字节对齐；页对齐后 off_readers=4096 才能保证每个读者槽位 64 对齐。
struct PageAlignedDeleter {
    void operator()(std::byte* p) const noexcept {
        ::operator delete(p, std::align_val_t(kPageSize));
    }
};

}  // namespace detail

/// 段内布局计算。所有字段都是字节偏移，不含指针。
struct RingLayout {
    size_t slot_count;
    size_t slot_size;
    size_t max_readers;
    /// 槽位是否带 CRC-32C。由构造参数决定；跨进程时必须与段头一致。
    bool integrity;

    size_t off_header;
    size_t off_readers;
    size_t off_marks;
    size_t off_payload;
    /// 每槽 4 B 的 CRC 数组起点；`integrity == false` 时为 0（段里根本没有这块）。
    ///
    /// **放在载荷之后**：关闭校验时 off_header/off_readers/off_marks/off_payload
    /// 及 total_bytes 与旧布局完全相同，已有段、已有预算数字都不动。
    size_t off_crc;
    size_t total_bytes;
};

inline RingLayout ComputeLayout(size_t slot_count, size_t slot_size, size_t max_readers,
                                bool integrity = false, bool hugepage = false) {
    RingLayout l{};
    l.slot_count = slot_count;
    l.slot_size = slot_size;
    l.max_readers = max_readers;
    l.integrity = integrity;
    l.off_header = 0;
    l.off_readers = detail::AlignUp(detail::kHeaderSize, detail::kReaderStride);
    l.off_marks =
        detail::AlignUp(l.off_readers + max_readers * detail::kReaderStride, detail::kPageSize);
    l.off_payload = detail::AlignUp(l.off_marks + slot_count * detail::kMarkStride,
                                    hugepage ? detail::kHugePage : detail::kPageSize);
    const size_t payload_end = l.off_payload + slot_count * slot_size;
    l.off_crc = integrity ? detail::AlignUp(payload_end, detail::kPageSize) : 0;
    const size_t raw =
        integrity ? l.off_crc + slot_count * detail::kCrcSize : payload_end;
    l.total_bytes = detail::AlignUp(raw, hugepage ? detail::kHugePage : detail::kPageSize);
    return l;
}

class Ring;

/// 两阶段写的句柄（`Ring::BeginLoan` 的产物）。
///
/// **不落段**：它只在写者进程里存在，因此可以带指针。段内只写 seqlock 标记与
/// latest_seq —— 读者看不到这个结构，也就不可能读到本进程的地址。
///
/// `owner` 只用于归属校验（指针比较），任何路径都不会解引用它：一个被
/// Publisher 重建过的旧句柄必须能被安全拒绝，而不是先崩溃。
struct WriteLoan {
    const Ring* owner = nullptr;
    std::byte* data = nullptr;  // 指向段内载荷，可直接写
    size_t capacity = 0;        // 可写字节数（= slot_size）
    uint64_t seq = 0;           // 这笔 loan 将发布的序号
    size_t index = 0;           // 槽位下标（= seq & (slot_count - 1)）
};

/// 每个读者独占一页；内部所有字段由它自己的线程写。
struct alignas(64) ReaderSlot {
    std::atomic<uint64_t> cursor;
    std::atomic<uint64_t> lease_ns;
    std::atomic<uint32_t> state;
    std::atomic<uint32_t> pad;
};

static_assert(alignof(ReaderSlot) == 64, "reader slot must be cache-line aligned");
static_assert(detail::kReaderStride % alignof(ReaderSlot) == 0,
              "reader stride must preserve reader slot alignment");
static_assert(detail::kMarkStride % alignof(std::atomic<uint64_t>) == 0,
              "mark stride must preserve atomic alignment");

/// 段头。`magic` 最后写入，作为"初始化完成"的标志。
struct alignas(64) RingHeader {
    std::atomic<uint64_t> magic;
    std::atomic<uint32_t> version;
    std::atomic<uint32_t> slot_count;
    std::atomic<uint32_t> slot_size;
    std::atomic<uint32_t> max_readers;
    std::atomic<uint64_t> latest_seq;
    std::atomic<uint64_t> readers_epoch;
    std::atomic<uint64_t> torn;
    std::atomic<uint64_t> evicted;
    std::atomic<uint64_t> lease_timeout_ns;
    /// 写者进程 pid。0 = 未记录（旧版本段 / 非发布者创建的段）。
    /// 在 magic 之前写入：别的进程一旦看到有效 magic，就一定能读到写者身份。
    std::atomic<uint64_t> writer_pid;
    /// 槽位完整性校验：1 = 每槽带 4 B CRC-32C，0 = 不校验。旧段/未初始化为 0。
    /// 与 magic 同一套顺序：看到有效 magic 时该字段已经落段。
    std::atomic<uint32_t> integrity;
    /// 毒化锁存：0 = 健康，1 = 已锁存。旧段这个字段本来就是 0，布局不变。
    std::atomic<uint32_t> poisoned;
    /// 读者检出 kCorrupt 的累计次数（跨进程）。torn 是竞争，corrupt 是数据错误，
    /// 两者分开计数，告警路径才不会把"写者太快"当成"数据坏了"。
    std::atomic<uint64_t> corrupt;
    /// 参与队列水位的应用读者数。下标 `[0, app_readers)` 是应用槽，
    /// `[app_readers, max_readers)` 是调试槽。0 只会出现在未写完的段头上，
    /// 读侧把它当成"全部都是应用读者"（与 v3 之前的环一致）。
    std::atomic<uint32_t> app_readers;
    /// 1 = 本段启用发布后唤醒。两端必须一致。
    std::atomic<uint32_t> notify;
    /// 合并唤醒：0 到 1 时发布端才 sem_post 一次。
    std::atomic<uint32_t> notify_pending;
};
static_assert(sizeof(RingHeader) <= detail::kHeaderSize, "header must fit in reserved area");
static_assert(alignof(RingHeader) == 64, "header must be cache-line aligned");
static_assert(detail::kHeaderSize % alignof(RingHeader) == 0,
              "header area must preserve header alignment");

class Ring {
public:
    /// 段内自建（进程内使用）。内存由 Ring 自己分配。
    ///
    /// `integrity == true` 时每个槽位多存一个 4 B 的 CRC-32C（段长增加
    /// AlignUp(slot_count × 4, 64) 字节），Publish/CommitLoan 写、Read*/Borrow 验。
    /// 默认关闭：关闭时布局与热路径与旧实现逐字节一致（零开销）。
    /// `app_readers == 0` 表示全部槽位都是应用读者。通道段传入更小的值，
    /// 尾部 `max_readers - app_readers` 个槽位留给调试读者。
    Ring(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity = false,
         size_t app_readers = 0, bool hugepage = false);

    /// 挂到外部内存（共享内存段）。`bytes` 必须等于 ComputeLayout(...).total_bytes。
    /// `init` 为 true 时初始化；为 false 时校验 magic 后直接使用。
    ///
    /// `integrity` 必须与段头记录的值一致：布局由它决定，不一致时算出来的偏移
    /// （尤其是 CRC 数组位置）就是错的。init=false 且与段头不符时 abort——这与
    /// 现有的"bytes 不足就 abort"同一口径，把错配挡在第一次读写之前。
    Ring(void* base, size_t bytes, size_t slot_count, size_t slot_size, size_t max_readers,
         bool init, uint64_t writer_pid = 0, bool integrity = false, size_t app_readers = 0,
         bool hugepage = false);

    ~Ring();
    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;

    static size_t RequiredBytes(size_t slot_count, size_t slot_size, size_t max_readers,
                                bool integrity = false, bool hugepage = false) {
        return ComputeLayout(slot_count, slot_size, max_readers, integrity, hugepage).total_bytes;
    }

    /// 段内实际布局（从段头读，**不是**调用方算出来的那份）。
    /// 跨进程打开时必须用它校验，否则错配的订阅者会按错误 stride 静默读垃圾。
    struct SegmentInfo {
        bool valid = false;
        size_t slot_count = 0;
        size_t slot_size = 0;
        size_t max_readers = 0;
        /// 参与水位的应用读者数。0 = 段头没写这个字段，调用方按 max_readers 理解。
        size_t app_readers = 0;
        /// 段头记录的完整性校验开关。打开时每个槽位多 4 B CRC，段也更大。
        bool integrity = false;
        /// 段头记录的写者进程 id（0 = 没有记录，例如旧版本段）。
        uint64_t writer_pid = 0;
    };

    /// 只读段头，不构造对象、不改任何状态。`bytes` 至少要有 `detail::kHeaderSize`。
    static SegmentInfo Inspect(const void* base, size_t bytes);

    bool initialized() const {
        return header() != nullptr &&
               header()->magic.load(std::memory_order_acquire) == detail::kMagic;
    }

    void SetLeaseTimeout(uint64_t ns);
    size_t slot_count() const;
    size_t slot_size() const;
    uint64_t latest_seq() const;
    uint64_t torn_count() const;
    uint64_t evicted_count() const;
    /// 读者检出 kCorrupt 的累计次数（跨进程）。> 0 就是"有人交付过坏帧"的证据。
    uint64_t corrupt_count() const;
    /// 本环是否启用槽位完整性校验（与段头一致）。
    bool integrity() const { return layout_.integrity; }

    /// 段头记录的写者进程 id（0 = 未记录/旧段）。跨进程的崩溃回收靠它判断
    /// "上一任写者是否还活着"；普通数据通路不读它。
    uint64_t writer_pid() const;

    /// 毒化锁存（跨进程，存在段头）。一旦置位，调用方应停止交付后续帧。
    bool poisoned() const;
    void MarkPoisoned();

    /// 认领写者身份：仅当段内 writer_pid 仍等于 `expected` 时改成 `desired`。
    ///
    /// 两个监管进程同时接管一个死写者的段时，CAS 保证只有一个成功——另一个
    /// 必须放弃，否则又变成两个写者。返回 false 也表示段未初始化 / desired==0。
    bool ClaimWriter(uint64_t expected, uint64_t desired);

    // ------------------------------------------------------------------ 写侧

    /// 一次发布。开启完整性校验时，在 seqlock 的"写入中"区间内顺带算一次
    /// CRC-32C（覆盖**整个槽位** slot_size 字节，即读者会读到的全部字节），
    /// 存在槽位旁的 CRC 数组里，然后才 release 稳定标记。
    PublishStatus Publish(const void* data, size_t len, Overwrite policy,
                          uint64_t* out_seq = nullptr);

    /// ---------------------------------------------------------- 写侧两阶段（Loan）
    ///
    /// 把一次发布拆成"预留 + 提交"两段，让调用方**直接写进槽位**，省掉一次
    /// 全帧 memcpy。seqlock 的处理是：
    ///
    ///   BeginLoan   : 把 marks[idx] 置成 (seq<<1)|1（"写入中"），再做一次写屏障，
    ///                 然后才把指针交出去。此后读者看这个槽位一律 kTorn。
    ///   调用方写载荷: 直接写 *loan.data，环不参与。
    ///   CommitLoan  : marks[idx] 置 (seq<<1)（release），latest_seq 前进（release）。
    ///                 **序号在这里才推进**，所以读者在此之前根本不会尝试读这一帧。
    ///                 开启完整性校验时，CRC 也**在这里**算（此时调用方才刚写完载荷，
    ///                 BeginLoan 时数据还不存在，提前算等于算半截）。
    ///                 BeginLoan 不再把整槽清零。无长度的 CommitLoan 表示调用方写满了
    ///                 整个槽。CommitLoan(loan, len) 在 len 小于槽长时只把尾部清成 0，
    ///                 读者仍按整槽读取，长度不写入段布局。
    ///   DiscardLoan : 什么都不发；latest_seq 不动，标记停在"写入中"（该槽位内容
    ///                 已经脏了，恢复旧标记等于把半截数据当旧帧发布）。
    ///
    /// 同一 Ring 同时只允许一笔未完成的 loan：序号由 latest_seq 推导，两笔并存的
    /// loan 会算到同一个槽位上。第二笔返回 kBusy，而不是 UB。
    ///
    /// 与 Publish 交错调用：成功的 Publish 会把开着的 loan 作废（槽位已被新内容
    /// 覆盖），之后的 CommitLoan 返回 kStale。
    LoanStatus BeginLoan(size_t len, Overwrite policy, WriteLoan* out);
    /// 调用方已经写满 `loan.capacity`。不清理槽位。
    LoanStatus CommitLoan(const WriteLoan& loan);
    /// 只发布前 `len` 字节。`len < slot_size` 时把 `[len, slot_size)` 清成 0，
    /// 读者按整槽读到的尾部就是 0。`len == slot_size` 与无长度的重载相同。
    LoanStatus CommitLoan(const WriteLoan& loan, size_t len);
    LoanStatus DiscardLoan(const WriteLoan& loan);

    /// 是否有未完成的 loan（写者本地状态，不跨进程）。
    bool loan_open() const { return loan_open_; }
    /// 被放弃的 loan 笔数（写者本地诊断计数）。
    uint64_t loans_discarded() const { return loans_discarded_; }
    /// 被 Publish 作废的 loan 笔数（交错使用的证据）。
    uint64_t loans_invalidated() const { return loans_invalidated_; }

    // ------------------------------------------------------------------ 读侧

    std::optional<uint32_t> AttachReader();
    /// 挂上一个调试读者。只占用 `[app_readers, max_readers)`，不参与队列水位。
    /// 没有预留名额、或名额都占着时返回空。正常退出要 `DetachReader`，槽位才能复用。
    std::optional<uint32_t> AttachDebugReader();
    /// 主动释放读者槽位（正常退出时调用，避免耗尽 max_readers）。
    void DetachReader(uint32_t reader);
    /// 已挂上的读者数（握手与诊断用）。
    size_t attached_readers() const;
    void Touch(uint32_t reader);
    /// 拷出读取。开启完整性校验时**先校验段内数据、再拷贝**：kCorrupt 时 out 一个
    /// 字节都不会被写；kCorrupt/kTorn 都会推进游标（否则读者会永远卡在坏帧上）。
    ReadStatus ReadLatest(uint32_t reader, void* out, size_t out_len, uint64_t* out_seq = nullptr);
    ReadStatus ReadNext(uint32_t reader, void* out, size_t out_len, uint64_t* out_seq = nullptr);

    /// 原地借用下一条（零拷贝）。**只能在 `kForbid` 通道上使用**：
    /// 借出期间游标不前进，水位因此会挡住写者，槽位不会被覆盖。
    /// 用完必须调用 `ReleaseBorrow`，否则写者会在环满处等待（或该读者被租约驱逐）。
    ///
    /// 开启完整性校验时，借用返回前会**原地**重算一次 CRC（只读一遍、不拷贝），
    /// 不匹配返回 kCorrupt。`kForbid` 下槽位在整个借用期被水位钉住，所以这次校验
    /// 对整段借用期都有效；`kAllow` 下借用本来就不安全（内容随时可能被覆盖），
    /// 此时的校验只是借用时刻的快照。
    ///
    /// 返回的指针指向段内载荷，仅在 `ReleaseBorrow` 之前有效。
    ReadStatus BorrowNext(uint32_t reader, const void** out, size_t* out_len,
                          uint64_t* out_seq = nullptr);

    /// 归还借用：游标前进一条，写者恢复可写。
    void ReleaseBorrow(uint32_t reader);

    /// 晚加入者从环里还留着的最旧一帧读起。已经被覆盖的样本不重放。
    void RewindToRetained(uint32_t reader);

    /// 本写者因为 drop_oldest 推进过的读者游标次数。不进段头，不改变旧段布局。
    uint64_t dropped_frames() const { return dropped_; }

    uint64_t reader_cursor(uint32_t reader) const;
    void SetNotify(bool on);
    bool notify_enabled() const;
    bool ArmNotify();
    void ClearNotify();
    uint32_t* NotifyWord();

private:
    static constexpr uint64_t kUnwritten = ~0ull;

    bool SlotPinned(uint64_t seq) const;
    bool MakeRoom(uint64_t seq, Overwrite policy);
    uint64_t dropped_ = 0;

    RingHeader* header() const { return reinterpret_cast<RingHeader*>(base_ + layout_.off_header); }
    ReaderSlot* readers() const {
        return reinterpret_cast<ReaderSlot*>(base_ + layout_.off_readers);
    }
    /// 第 i 个槽的写标记。**必须乘 kMarkStride**：ComputeLayout 给每槽留了
    /// 64 B（`slot_count * kMarkStride`），但 `marks()[i]` 走的是
    /// `sizeof(std::atomic<uint64_t>) == 8` 的步长 —— 两者不一致会让 idx>=8
    /// 的写落到相邻槽的标记上，读数变成 0（still kUnwritten 之外的值）。
    std::atomic<uint64_t>& mark(size_t i) const {
        return *reinterpret_cast<std::atomic<uint64_t>*>(base_ + layout_.off_marks +
                                                          i * detail::kMarkStride);
    }
    std::atomic<uint64_t>* marks() const {
        return reinterpret_cast<std::atomic<uint64_t>*>(base_ + layout_.off_marks);
    }
    std::byte* payload() const { return base_ + layout_.off_payload; }
    /// 每槽 CRC 数组（integrity 关闭时为空指针，调用点必须先判断 layout_.integrity）。
    std::atomic<uint32_t>* crc() const {
        return reinterpret_cast<std::atomic<uint32_t>*>(base_ + layout_.off_crc);
    }
    ReaderSlot* reader(uint32_t i) const {
        return reinterpret_cast<ReaderSlot*>(base_ + layout_.off_readers +
                                             static_cast<size_t>(i) * detail::kReaderStride);
    }

    void InitMemory(uint64_t writer_pid, size_t app_readers);
    /// 参与水位的应用读者数。段头为 0 时等于 max_readers。
    size_t AppReaderLimit() const;
    std::optional<uint32_t> AttachInRange(size_t begin, size_t end);
    /// 重算 slot[idx] 的 CRC 并与发布时记下的值比较（**不拷贝**）。
    ///
    /// 调用前必须已用 acquire 读过 mark 并确认它是稳定值；返回 false 时调用方还要
    /// 再读一次 mark——变了是 kTorn（并发覆盖），没变才是 kCorrupt（帧真的坏了）。
    bool ChecksumOk(size_t idx) const;
    bool ReserveSlot(uint64_t seq);
    uint64_t ScanMinCursor(uint64_t seq);
    /// 扫描并驱逐租约超期的读者。kAllow 路径也必须周期性调用，
    /// 否则死读者永远不会被回收，槽位会被耗尽。
    void EvictDeadReaders();

    RingLayout layout_;
    std::byte* base_;
    // 仅自建时非空。自定义删除器保证释放时用与分配一致的页对齐形式。
    std::unique_ptr<std::byte[], detail::PageAlignedDeleter> owned_;

    // 以下两个仅写者访问；readers_epoch 由读者自增。
    uint64_t cached_min_;
    uint64_t cached_epoch_;

    // 写侧两阶段状态：仅写者（本进程的 Ring 对象）可见，**不进段**。
    // 段内只有"写入中"标记与 latest_seq，所以跨进程不存在第二份 loan 状态。
    bool loan_open_ = false;
    WriteLoan open_loan_{};
    uint64_t loans_discarded_ = 0;
    uint64_t loans_invalidated_ = 0;
};

}  // namespace dp
}  // namespace keel

#include "keel/dp/ring_impl.h"
