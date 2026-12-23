// Keel L2 服务发现：跨进程通道注册表（header-only）。
//
// 解决的问题：`Subscriber::Open` 必须知道 payload_bytes / depth / max_subscribers
// 才能算出段大小并映射。跨进程时这套参数只能靠人工约定，错配就静默读垃圾、
// 映射失败，或者发布者换了布局却没人知道。发现机制把
// "通道名 → 布局参数 + 段大小 + 发布者在线状态"放进一块所有进程共享的段：
//
//   auto reg = disc::Registry::OpenOrCreate();       // 任何进程、任何时刻
//   if (auto info = reg->Find("imu")) {              // 订阅端只需要名字
//       auto sub = Subscriber::Open(disc::ToSubscriberOptions(*info));
//   }
//
//   auto info = disc::FromOptions(opts);             // 发布端：从自己的配置生成
//   reg->Register(info);                             // 再登记
//
// ── 跨进程无锁发布协议 ─────────────────────────────────────────────────────
// 段 = 定长表头 + 定长槽位数组，槽位按**索引**寻址，段内不含任何指针。
//
//   每个槽位一个原子状态字 state：free → reserved → committed → free。
//   所有迁移都是 CAS，抢到 reserved 的写者独占内容（同一时刻只有一个写者）。
//
//   内容另有 seqlock（version：偶数=稳定，奇数=写入中）：读者先确认
//   state==committed，再读 version（必须是偶数），拷完内容后复核 version 与
//   state，被改过就重试。为什么两套都要：state 保证"只读完整条目"，
//   version 防 ABA（槽位被回收后又被别人按另一个名字复用）。
//
//   写入顺序：CAS 抢槽 → version++（奇）→ 写内容 → version++（偶，release）
//             → state=committed（release）
//   读者看到 committed 时，内容写入已经 happens-before。
//
//   心跳只是单个原子量，不需要 seqlock，也不把槽位打成 reserved。写完后复核
//   committed 与名字；Reap 抢到槽位后再读一次心跳，避免把活条目清掉。
//
// ── 崩溃容忍（进程随时可能死） ────────────────────────────────────────────
//   - 死在 Register 中段：state 停在 reserved、version 停在奇数 → 读者重试耗尽
//     后当作不可见，Reap 在 claim 超过 max(kClaimGraceNs, max_silence)
//     后回收；下一个抢到槽位的人把 version 归一到偶数。活写者的心跳窗口只有
//     几微秒，读者会等到 committed，不会把活条目当成消失。
//   - 死在 Register 之后（committed）：心跳停止 → Reap(max_silence_ns) 回收。
//   - 析构**不** unlink 段（别的进程还在用）；最后一个进程显式 Destroy()。
//
// ── 心跳时钟 ─────────────────────────────────────────────────────────────
// NowNs() 用 steady_clock 的 time_since_epoch()：Linux 下它就是
// CLOCK_MONOTONIC，原点是开机时刻，因此**跨进程可比**。
// 特别注意不能复用 dp::detail::NowNs()——它减掉的是本进程的 t0，跨进程没法比。
//
// ── 与 Ring 的关系 ───────────────────────────────────────────────────────
// 注册表自己保存布局，**不依赖** Ring::Inspect 就能工作；Verify() 才去打开段头
// 做交叉校验。两者不一致说明注册表过期（发布者换了布局重启，或段名被复用）。

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "keel/channel.h"
#include "keel/detail/seqlock_barrier.h"
#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

#include <unistd.h>

namespace keel {
namespace disc {

/// 一条通道的注册信息。
struct ChannelInfo {
    std::string name;
    size_t payload_bytes = 0;
    size_t depth = 0;
    size_t max_subscribers = 0;
    int delivery = 0;  // 0 = latest, 1 = queue, 2 = drop_oldest
    uint64_t segment_bytes = 0;
    uint64_t publisher_pid = 0;
    uint64_t heartbeat_ns = 0;  // 发布者最后一次心跳（机器级单调时钟）
    size_t slot_bytes = 0;      // 含 header/auth 开销后的槽长；0 表示与 payload_bytes 相同
    bool header = false;
    bool integrity = false;
    bool hugepage = false;
    int auth = 0;  // 0 = none, 1 = mac32, 2 = mac64；密钥不进发现表
    bool auth_key_id = false;
    bool notify = false;
    bool encrypt = false;  // 密钥不进发现表
};

/// 段内名字字段大小。名字要带结尾 NUL，因此可用长度上限是 63。
constexpr size_t kMaxNameBytes = 64;
constexpr size_t kMaxNameLength = kMaxNameBytes - 1;

constexpr size_t kDefaultMaxEntries = 64;
/// 表项上限的硬上限：布局按"定长条目 × 表项数"算，必须有个界。
constexpr size_t kMaxEntriesLimit = 4096;

/// 机器级单调时钟（纳秒）。**跨进程可比**：原点固定为开机时刻。
inline uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

/// 当前进程号（写进 ChannelInfo 给诊断用）。
inline uint64_t CurrentPid() {
    return static_cast<uint64_t>(::getpid());
}

namespace detail {

enum SlotState : uint32_t {
    kSlotFree = 0,       // 空槽，可被 Register 抢
    kSlotReserved = 1,   // 已被某个写者独占（正在写内容）
    kSlotCommitted = 2,  // 内容完整，可读
};

constexpr uint64_t kRegistryMagic = 0x4B45454C44495343ull;  // "KEELDISC"
constexpr uint32_t kRegistryVersion = 3;
constexpr size_t kHeaderBytes = 128;

/// 最坏情况下（写者崩溃在写内容的中段）槽位多久可以被别人回收。
/// 这是租约，不是锁：活着的写者写完只要几微秒，碰不到这个界。
constexpr uint64_t kClaimGraceNs = 5ull * 1000 * 1000 * 1000;

/// 同一槽位的 CAS 重试次数（只会和心跳/回收撞上，实际几乎不重试）。
constexpr int kClaimAttempts = 64;
/// 读侧的 seqlock 重试次数。持续被别人改写就放弃这次查询（下次再查）。
constexpr int kReadAttempts = 4096;
/// 打开注册表时等待创建者写完 magic 的上限（每次 1 ms）。
constexpr int kInitWaitAttempts = 200;

/// 定长槽位。内容（含 name）由 version 保护，生命周期由 state 保护。
struct alignas(64) Slot {
    std::atomic<uint32_t> state;
    int32_t delivery;  // 0 = latest, 1 = queue, 2 = drop_oldest
    uint64_t payload_bytes;
    uint64_t depth;
    uint64_t max_subscribers;
    uint64_t segment_bytes;
    uint64_t publisher_pid;
    std::atomic<uint64_t> heartbeat_ns;
    std::atomic<uint64_t> version;   // 偶数=稳定，奇数=写入中
    std::atomic<uint64_t> claim_ns;  // 最近一次被抢占的时刻（回收写者崩溃用）
    char name[kMaxNameBytes];
    uint64_t slot_bytes;
    uint32_t flags;  // bit0 header, bit1 integrity, bit2 hugepage, bit3 auth_key_id,
                     // bit4 notify, bit5 encrypt, bits 8-9 auth
    uint32_t reserved_flags;
};

/// 段头。magic 最后写，作为"布局就绪"的标志。
struct alignas(64) Header {
    std::atomic<uint64_t> magic;
    std::atomic<uint32_t> version;
    std::atomic<uint32_t> max_entries;
    std::atomic<uint32_t> slot_size;
    std::atomic<uint32_t> reserved0;
    std::atomic<uint64_t> creator_pid;
    std::atomic<uint64_t> reserved1[6];
};

static_assert(std::atomic<uint32_t>::is_always_lock_free, "atomic<uint32_t> must be lock-free");
static_assert(std::atomic<uint64_t>::is_always_lock_free, "atomic<uint64_t> must be lock-free");
static_assert(sizeof(Slot) % 64 == 0, "slot must be a whole number of cache lines");
static_assert(sizeof(Header) <= kHeaderBytes, "header must fit in reserved area");
static_assert(kHeaderBytes % alignof(Slot) == 0, "slots must stay aligned");

inline size_t LayoutBytes(size_t max_entries) {
    return kHeaderBytes + max_entries * sizeof(Slot);
}

inline size_t NameLength(const char* p) {
    size_t n = 0;
    while (n < kMaxNameBytes && p[n] != '\0')
        ++n;
    return n;
}

/// 拷贝段内名字并强制结尾 NUL（防御旧版本写进来的非 NUL 结尾名字）。
inline void CopyName(const Slot& slot, char* out) {
    std::memcpy(out, slot.name, kMaxNameBytes);
    out[kMaxNameBytes - 1] = '\0';
}

/// 把 version 归一到偶数。只有崩溃回收会留下奇数，正常路径是恒等操作。
inline void NormalizeVersion(Slot& slot) {
    const uint64_t v = slot.version.load(std::memory_order_relaxed);
    if ((v & 1) != 0)
        slot.version.store(v + 1, std::memory_order_relaxed);
}

/// 写侧开始：version 变奇数，之后的内容写入都在"奇数窗口"里。
inline void WriteBegin(Slot& slot) {
    NormalizeVersion(slot);
    slot.version.store(slot.version.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
    keel::detail::SeqlockWriteBarrier();
}

/// 写侧结束：version 变偶数并 release 发布内容。
inline void WriteEnd(Slot& slot) {
    slot.version.store(slot.version.load(std::memory_order_relaxed) + 1, std::memory_order_release);
}

/// 抢槽：只有抢到 reserved 的写者能改内容。claim_ns 必须紧跟 CAS 刷新，
/// 否则 Reap 会把一个刚被活的写者抢到、但 claim_ns 还是上次的槽位当尸体回收。
inline bool TryClaim(Slot& slot, uint32_t from, uint64_t now_ns) {
    uint32_t expect = from;
    if (!slot.state.compare_exchange_strong(expect, kSlotReserved, std::memory_order_acq_rel,
                                            std::memory_order_acquire))
        return false;
    slot.claim_ns.store(now_ns, std::memory_order_relaxed);
    return true;
}

inline void Publish(Slot& slot) {
    slot.state.store(kSlotCommitted, std::memory_order_release);
}

/// 写内容。调用方必须已经持有该槽位（state==reserved）。
inline void FillSlot(Slot& slot, const ChannelInfo& info, uint64_t now_ns) {
    WriteBegin(slot);
    slot.payload_bytes = static_cast<uint64_t>(info.payload_bytes);
    slot.depth = static_cast<uint64_t>(info.depth);
    slot.max_subscribers = static_cast<uint64_t>(info.max_subscribers);
    slot.delivery = static_cast<int32_t>(info.delivery);
    slot.segment_bytes = info.segment_bytes;
    slot.slot_bytes = static_cast<uint64_t>(info.slot_bytes != 0 ? info.slot_bytes : info.payload_bytes);
    slot.flags = (info.header ? 1u : 0u) | (info.integrity ? 2u : 0u) | (info.hugepage ? 4u : 0u) |
                 (info.auth_key_id ? 8u : 0u) | (info.notify ? 16u : 0u) | (info.encrypt ? 32u : 0u) |
                 (static_cast<uint32_t>(info.auth & 3) << 8);
    slot.reserved_flags = 0;
    slot.publisher_pid = info.publisher_pid != 0 ? info.publisher_pid : CurrentPid();
    // 0 表示"调用方没给"：用注册时刻兜底，否则条目一出生就是死的。
    slot.heartbeat_ns.store(info.heartbeat_ns != 0 ? info.heartbeat_ns : now_ns,
                            std::memory_order_relaxed);
    std::memset(slot.name, 0, sizeof(slot.name));
    std::memcpy(slot.name, info.name.data(), info.name.size());
    WriteEnd(slot);
}

/// 清空内容。调用方必须已经持有该槽位。
inline void ClearSlot(Slot& slot) {
    WriteBegin(slot);
    slot.payload_bytes = 0;
    slot.depth = 0;
    slot.max_subscribers = 0;
    slot.delivery = 0;
    slot.segment_bytes = 0;
    slot.slot_bytes = 0;
    slot.flags = 0;
    slot.reserved_flags = 0;
    slot.publisher_pid = 0;
    slot.heartbeat_ns.store(0, std::memory_order_relaxed);
    std::memset(slot.name, 0, sizeof(slot.name));
    WriteEnd(slot);
}

/// 读一个槽位。只有 state==committed 才读内容；version 前后比对（seqlock）。
/// 空槽立刻返回 false。心跳 / 回收会短暂把槽位打成 reserved：这时重试，
/// 不能把「写者正在改」当成「条目不存在」，否则 F10 会把活对端判成离线。
inline bool ReadSlot(const Slot& slot, ChannelInfo* out) {
    for (int attempt = 0; attempt < kReadAttempts; ++attempt) {
        const uint32_t state = slot.state.load(std::memory_order_acquire);
        if (state == kSlotFree)
            return false;
        if (state != kSlotCommitted) {
            std::this_thread::yield();
            continue;
        }
        const uint64_t v1 = slot.version.load(std::memory_order_acquire);
        if ((v1 & 1) != 0) {
            std::this_thread::yield();
            continue;
        }
        ChannelInfo info;
        info.payload_bytes = static_cast<size_t>(slot.payload_bytes);
        info.depth = static_cast<size_t>(slot.depth);
        info.max_subscribers = static_cast<size_t>(slot.max_subscribers);
        info.delivery = slot.delivery;
        info.segment_bytes = slot.segment_bytes;
        info.slot_bytes = static_cast<size_t>(slot.slot_bytes);
        info.header = (slot.flags & 1u) != 0;
        info.integrity = (slot.flags & 2u) != 0;
        info.hugepage = (slot.flags & 4u) != 0;
        info.auth_key_id = (slot.flags & 8u) != 0;
        info.notify = (slot.flags & 16u) != 0;
        info.encrypt = (slot.flags & 32u) != 0;
        info.auth = static_cast<int>((slot.flags >> 8) & 3u);
        info.publisher_pid = slot.publisher_pid;
        info.heartbeat_ns = slot.heartbeat_ns.load(std::memory_order_acquire);
        char raw[kMaxNameBytes];
        std::memcpy(raw, slot.name, kMaxNameBytes);
        keel::detail::SeqlockReadBarrier();
        const uint64_t v2 = slot.version.load(std::memory_order_acquire);
        if (v1 != v2)
            continue;
        if (slot.state.load(std::memory_order_acquire) != kSlotCommitted)
            continue;
        info.name.assign(raw, NameLength(raw));
        *out = std::move(info);
        return true;
    }
    return false;
}

inline bool HeartbeatAlive(const Slot& slot, uint64_t now_ns, uint64_t max_silence_ns) {
    const uint64_t hb = slot.heartbeat_ns.load(std::memory_order_acquire);
    if (hb == 0)
        return false;
    const uint64_t age = now_ns > hb ? now_ns - hb : 0;
    return age <= max_silence_ns;
}

}  // namespace detail

/// 交叉校验结果：注册表说一套、段头说另一套时，**段头是权威**。
enum class VerifyStatus {
    kOk,             ///< 注册表与段头一致
    kNoSegment,      ///< 段不存在（发布者还没建好，或已经退出）
    kBadSegment,     ///< 段存在但段头无效（magic/version 不对）
    kStaleRegistry,  ///< 段头有效但与注册表不一致 → 注册表条目过期，应重新发现
};

inline const char* VerifyStatusName(VerifyStatus status) {
    switch (status) {
        case VerifyStatus::kOk:
            return "ok";
        case VerifyStatus::kNoSegment:
            return "no-segment";
        case VerifyStatus::kBadSegment:
            return "bad-segment";
        case VerifyStatus::kStaleRegistry:
            return "stale-registry";
    }
    return "unknown";
}

struct VerifyResult {
    VerifyStatus status = VerifyStatus::kNoSegment;
    keel::dp::Ring::SegmentInfo actual;  // 段头读到的真实布局
    bool ok() const { return status == VerifyStatus::kOk; }
};

/// 打开通道段并与注册表条目比对。注册表自己的布局不做任何校验的前提是
/// 有这一步：订阅者拿错参数时要么在这里发现，要么在 Subscriber::Open 失败。
inline VerifyResult Verify(const ChannelInfo& info) {
    VerifyResult result;
    if (info.name.empty())
        return result;

    const std::string seg_name = keel::detail::SegmentName(info.name);
    // 先按注册表记录的段大小映射。注册表过期时这个大小是错的，映射会失败
    // （请求超过段实际大小必定失败，见 pal/shm_posix.cc 的 fstat 校验），
    // 这时退化成只映射段头——只要段还在，
    // 段头就一定在前 128 B 里，照样能读出真实布局。
    auto seg = pal::ShmSegment::Open(seg_name, static_cast<size_t>(info.segment_bytes));
    if (!seg.has_value())
        seg = pal::ShmSegment::Open(seg_name, detail::kHeaderBytes);
    if (!seg.has_value())
        return result;  // kNoSegment

    result.actual = dp::Ring::Inspect(seg->data(), seg->size());
    if (!result.actual.valid) {
        result.status = VerifyStatus::kBadSegment;
        return result;
    }
    const size_t segment_readers = dp::WithDebugReaders(info.max_subscribers);
    const size_t expect_slot = info.slot_bytes != 0 ? info.slot_bytes : info.payload_bytes;
    if (result.actual.slot_count != info.depth || result.actual.slot_size != expect_slot ||
        result.actual.max_readers != segment_readers ||
        result.actual.app_readers != info.max_subscribers ||
        result.actual.integrity != info.integrity) {
        result.status = VerifyStatus::kStaleRegistry;
        return result;
    }
    // 布局字段对上了，段大小也必须对上：订阅者按错的大小去 Open 会失败。
    // 段长含调试读者页；注册表里的 max_subscribers 仍是应用读者数。
    if (info.segment_bytes != static_cast<uint64_t>(dp::Ring::RequiredBytes(
                                  info.depth, expect_slot, segment_readers, info.integrity,
                                  info.hugepage))) {
        result.status = VerifyStatus::kStaleRegistry;
        return result;
    }
    result.status = VerifyStatus::kOk;
    return result;
}

/// 由发布端的 ChannelOptions 生成注册信息（段大小按 Ring 布局算出来）。
/// 只做换算、不做合法性校验：Publisher::Create 才是权威校验者。
inline ChannelInfo FromOptions(const keel::ChannelOptions& opts, uint64_t publisher_pid = 0) {
    ChannelInfo info;
    info.name = opts.name;
    info.payload_bytes = opts.payload_bytes;
    info.depth = opts.depth;
    info.max_subscribers = opts.max_subscribers;
    if (opts.delivery == keel::Delivery::kQueue) {
        info.delivery = 1;
    } else if (opts.delivery == keel::Delivery::kDropOldest) {
        info.delivery = 2;
    } else {
        info.delivery = 0;
    }
    info.header = opts.header;
    info.integrity = opts.integrity == keel::Integrity::kOn;
    info.hugepage = opts.hugepage;
    info.auth = static_cast<int>(opts.auth);
    info.auth_key_id = opts.auth_key_id;
    info.notify = opts.notify;
    info.encrypt = opts.encrypt;
    info.slot_bytes = keel::detail::SlotBytes(opts);
    info.segment_bytes = static_cast<uint64_t>(dp::Ring::RequiredBytes(
        opts.depth, info.slot_bytes, dp::WithDebugReaders(opts.max_subscribers), info.integrity,
        info.hugepage));
    info.publisher_pid = publisher_pid != 0 ? publisher_pid : CurrentPid();
    info.heartbeat_ns = 0;  // Register 会补成注册时刻
    return info;
}

/// 由发现结果构造订阅参数：这就是本机制存在的意义——订阅端只需要通道名。
inline keel::ChannelOptions ToSubscriberOptions(const ChannelInfo& info) {
    keel::ChannelOptions opts;
    opts.name = info.name;
    opts.payload_bytes = info.payload_bytes;
    opts.depth = info.depth;
    opts.max_subscribers = info.max_subscribers;
    if (info.delivery == 1) {
        opts.delivery = keel::Delivery::kQueue;
    } else if (info.delivery == 2) {
        opts.delivery = keel::Delivery::kDropOldest;
    } else {
        opts.delivery = keel::Delivery::kLatest;
    }
    opts.header = info.header;
    opts.integrity = info.integrity ? keel::Integrity::kOn : keel::Integrity::kOff;
    opts.hugepage = info.hugepage;
    opts.auth = static_cast<keel::e2e::AuthMode>(info.auth);
    opts.auth_key_id = info.auth_key_id;
    opts.notify = info.notify;
    opts.encrypt = info.encrypt;
    return opts;
}

/// 注册表：所有进程共享的一块段，登记"有哪些通道、在哪、多大"。
/// 表项上限在创建时固定；并发安全由每项的 CAS 保证，没有跨进程 mutex。
class Registry {
public:
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;

    /// 析构**不**销毁段：其他进程可能还在用。最后一个进程调 Destroy()。
    ~Registry() = default;

    /// 创建（第一个进程）或加入（后续进程）。表项上限固定。
    /// 加入时以段头记录的 max_entries 为准——调用方传的值只对"创建"有意义，
    /// 传入不同的值不会破坏已有的段。
    static std::unique_ptr<Registry> OpenOrCreate(const std::string& registry_name = "keel.disc",
                                                  size_t max_entries = kDefaultMaxEntries) {
        if (registry_name.empty() || max_entries == 0 || max_entries > kMaxEntriesLimit)
            return nullptr;

        // 1) 先试着建。Create 对已存在的名字会失败，语义正好是"先到先建"。
        auto created = pal::ShmSegment::Create(registry_name, detail::LayoutBytes(max_entries));
        if (created.has_value()) {
            auto reg = std::unique_ptr<Registry>(
                new Registry(std::move(*created), /*creator=*/true, max_entries));
            reg->InitMemory();
            return reg;
        }

        // 2) 已存在：先只映射段头，读它真实的 max_entries / slot_size，
        //    再按段里的记录映射全段。
        auto probe = pal::ShmSegment::Open(registry_name, detail::kHeaderBytes);
        if (!probe.has_value())
            return nullptr;
        const auto* probe_header = static_cast<const detail::Header*>(probe->data());
        uint32_t version = 0;
        uint32_t entries = 0;
        uint32_t slot_size = 0;
        bool ready = false;
        for (int attempt = 0; attempt < detail::kInitWaitAttempts; ++attempt) {
            version = probe_header->version.load(std::memory_order_acquire);
            // magic 由创建者最后写：见到它才说明表头与槽位都已就绪。
            if (probe_header->magic.load(std::memory_order_acquire) == detail::kRegistryMagic &&
                version == detail::kRegistryVersion) {
                entries = probe_header->max_entries.load(std::memory_order_acquire);
                slot_size = probe_header->slot_size.load(std::memory_order_acquire);
                ready = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        probe.reset();
        if (!ready || entries == 0 || entries > kMaxEntriesLimit ||
            slot_size != sizeof(detail::Slot)) {
            // 版本/尺寸不兼容的段：宁可不发现，也不按错误布局读。
            // 升级 kRegistryVersion 后，机器上残留的旧 keel.disc 必须先删掉。
            return nullptr;
        }

        const size_t bytes =
            detail::kHeaderBytes + static_cast<size_t>(entries) * static_cast<size_t>(slot_size);
        auto joined = pal::ShmSegment::Open(registry_name, bytes);
        if (!joined.has_value())
            return nullptr;
        const auto* header = static_cast<const detail::Header*>(joined->data());
        // 二次确认：重映射期间段可能被 Destroy + 重建（名字复用），
        // 那这次映射的大小就可能是错的。
        if (header->magic.load(std::memory_order_acquire) != detail::kRegistryMagic ||
            header->version.load(std::memory_order_acquire) != version ||
            header->max_entries.load(std::memory_order_acquire) != entries ||
            header->slot_size.load(std::memory_order_acquire) != slot_size) {
            return nullptr;
        }
        return std::unique_ptr<Registry>(
            new Registry(std::move(*joined), /*creator=*/false, static_cast<size_t>(entries)));
    }

    /// 登记一条通道（发布者启动时调用）。同名条目就地更新（字段全量覆盖）。
    /// 返回 false：名字空/超长、表满、或条目正被并发改写（调用方可重试）。
    bool Register(const ChannelInfo& info) {
        if (!Usable())
            return false;
        // 名字是定长字段（含结尾 NUL 最多 64 B）。超长一律拒绝而不是截断：
        // 截断会造成"两条不同通道撞名"的静默 bug。
        if (info.name.empty() || info.name.size() > kMaxNameLength)
            return false;

        const uint64_t now = NowNs();
        // 第一遍：同名条目就地覆盖（发布者重启、布局变更都走这条路）。
        for (size_t i = 0; i < max_entries_; ++i) {
            detail::Slot& slot = slots_[i];
            ChannelInfo existing;
            if (!detail::ReadSlot(slot, &existing) || existing.name != info.name)
                continue;

            bool owned = false;
            for (int attempt = 0; attempt < detail::kClaimAttempts; ++attempt) {
                if (detail::TryClaim(slot, detail::kSlotCommitted, now)) {
                    owned = true;
                    break;
                }
                if (slot.state.load(std::memory_order_acquire) == detail::kSlotFree)
                    break;  // 刚被别人回收，去空槽那遍重新登记
                std::this_thread::yield();
            }
            // 同名条目存在但抢不到：返回 false 让调用方重试，
            // **绝不能**退化成"再插一条同名"，那会让查找结果取决于扫描顺序。
            if (!owned)
                return false;

            // 拿到独占权后复查名字（防 ABA：抢占窗口内可能被回收 + 按别的名字复用）。
            char probe[kMaxNameBytes];
            detail::CopyName(slot, probe);
            if (std::strcmp(probe, info.name.c_str()) != 0) {
                detail::Publish(slot);
                continue;
            }
            detail::FillSlot(slot, info, now);
            detail::Publish(slot);
            return true;
        }

        // 第二遍：空槽。
        for (size_t i = 0; i < max_entries_; ++i) {
            detail::Slot& slot = slots_[i];
            if (!detail::TryClaim(slot, detail::kSlotFree, now))
                continue;
            detail::FillSlot(slot, info, now);
            detail::Publish(slot);
            return true;
        }
        return false;  // 表满
    }

    /// 注销（发布者正常退出时调用）。
    bool Unregister(const std::string& name) {
        if (!Usable() || name.empty() || name.size() > kMaxNameLength)
            return false;
        const uint64_t now = NowNs();
        for (size_t i = 0; i < max_entries_; ++i) {
            detail::Slot& slot = slots_[i];
            ChannelInfo existing;
            if (!detail::ReadSlot(slot, &existing) || existing.name != name)
                continue;
            bool owned = false;
            for (int attempt = 0; attempt < detail::kClaimAttempts; ++attempt) {
                if (detail::TryClaim(slot, detail::kSlotCommitted, now)) {
                    owned = true;
                    break;
                }
                if (slot.state.load(std::memory_order_acquire) == detail::kSlotFree)
                    return false;
                std::this_thread::yield();
            }
            if (!owned)
                return false;
            char probe[kMaxNameBytes];
            detail::CopyName(slot, probe);
            if (std::strcmp(probe, name.c_str()) != 0) {
                detail::Publish(slot);
                continue;
            }
            detail::ClearSlot(slot);
            slot.state.store(detail::kSlotFree, std::memory_order_release);
            return true;
        }
        return false;
    }

    /// 按名字查询。找不到（或条目正忙）返回 nullopt。
    std::optional<ChannelInfo> Find(const std::string& name) const {
        if (!Usable() || name.empty())
            return std::nullopt;
        for (size_t i = 0; i < max_entries_; ++i) {
            ChannelInfo info;
            if (!detail::ReadSlot(slots_[i], &info))
                continue;
            if (info.name == name)
                return info;
        }
        return std::nullopt;
    }

    /// 列出全部已提交条目（不含空槽与正在写的槽位）。
    std::vector<ChannelInfo> List() const {
        std::vector<ChannelInfo> out;
        if (!Usable())
            return out;
        out.reserve(max_entries_);
        for (size_t i = 0; i < max_entries_; ++i) {
            ChannelInfo info;
            if (detail::ReadSlot(slots_[i], &info))
                out.push_back(std::move(info));
        }
        return out;
    }

    /// 心跳：发布者周期调用，用于判断在线状态。
    /// 条目已不存在（被 Reap 回收）时静默返回——发布者应自行 Find 后重新 Register。
    /// 心跳只写 `heartbeat_ns` 这个原子量，不把槽位打成 reserved。否则 Find 会在
    /// 心跳窗口里把活条目看成消失。写完后复核名字与 committed，避免写进已复用槽。
    void Heartbeat(const std::string& name) {
        if (!Usable() || name.empty() || name.size() > kMaxNameLength)
            return;
        const uint64_t now = NowNs();
        for (size_t i = 0; i < max_entries_; ++i) {
            detail::Slot& slot = slots_[i];
            if (slot.state.load(std::memory_order_acquire) != detail::kSlotCommitted)
                continue;
            char probe[kMaxNameBytes];
            detail::CopyName(slot, probe);
            if (std::strcmp(probe, name.c_str()) != 0)
                continue;
            slot.heartbeat_ns.store(now, std::memory_order_release);
            if (slot.state.load(std::memory_order_acquire) != detail::kSlotCommitted)
                return;
            detail::CopyName(slot, probe);
            if (std::strcmp(probe, name.c_str()) != 0)
                return;
            return;
        }
    }

    /// 清理超过 `max_silence_ns` 没心跳的条目，返回清理数量。
    /// 顺带回收"写者崩溃在 Register 中段"留下的 reserved 槽位
    /// （租约取 max(kClaimGraceNs, max_silence_ns)，避免把慢写者当尸体）。
    size_t Reap(uint64_t max_silence_ns) {
        if (!Usable())
            return 0;
        const uint64_t now = NowNs();
        const uint64_t claim_grace =
            max_silence_ns > detail::kClaimGraceNs ? max_silence_ns : detail::kClaimGraceNs;
        size_t reaped = 0;
        for (size_t i = 0; i < max_entries_; ++i) {
            detail::Slot& slot = slots_[i];
            const uint32_t state = slot.state.load(std::memory_order_acquire);
            if (state == detail::kSlotReserved) {
                const uint64_t claimed = slot.claim_ns.load(std::memory_order_acquire);
                if (claimed == 0 || now <= claimed || now - claimed <= claim_grace)
                    continue;
                // 复核一次：活写者的 claim_ns 刚刚刷新过，稳定不变才是真尸体。
                if (slot.claim_ns.load(std::memory_order_acquire) != claimed)
                    continue;
                if (slot.state.load(std::memory_order_acquire) != detail::kSlotReserved)
                    continue;
                uint32_t expect = detail::kSlotReserved;
                if (slot.state.compare_exchange_strong(expect, detail::kSlotFree,
                                                       std::memory_order_acq_rel,
                                                       std::memory_order_acquire))
                    ++reaped;
                continue;
            }
            if (state != detail::kSlotCommitted)
                continue;
            if (detail::HeartbeatAlive(slot, now, max_silence_ns))
                continue;
            if (!detail::TryClaim(slot, detail::kSlotCommitted, now))
                continue;
            // 抢占窗口里可能刚有心跳：拿到独占权后按最新心跳再判一次。
            if (detail::HeartbeatAlive(slot, now, max_silence_ns)) {
                detail::Publish(slot);
                continue;
            }
            detail::ClearSlot(slot);
            slot.state.store(detail::kSlotFree, std::memory_order_release);
            ++reaped;
        }
        return reaped;
    }

    size_t size() const {
        if (!Usable())
            return 0;
        size_t n = 0;
        for (size_t i = 0; i < max_entries_; ++i) {
            ChannelInfo info;
            if (detail::ReadSlot(slots_[i], &info))
                ++n;
        }
        return n;
    }

    /// 表项上限（加入时以段头为准）。
    size_t capacity() const { return max_entries_; }

    /// 本对象是不是这段的创建者（决定 Destroy 时是否能真正 unlink）。
    bool creator() const { return creator_; }

    /// 段是否还可用（Destroy 之后所有读写都变成安全的 no-op）。
    bool valid() const { return Usable(); }

    /// 显式销毁（只有最后一个进程该调用；析构函数**不**做这件事）。
    /// 先清 magic 再解除映射：别的进程的映射仍然有效，但会立刻看到"已销毁"。
    void Destroy() {
        if (base_ == nullptr)
            return;
        header_->magic.store(0, std::memory_order_release);
        seg_.Unlink();             // 创建者：真正 unlink（POSIX）
        seg_ = pal::ShmSegment();  // 不论是否创建者都解除映射、关句柄
        base_ = nullptr;
        header_ = nullptr;
        slots_ = nullptr;
        max_entries_ = 0;
    }

private:
    Registry(pal::ShmSegment&& seg, bool creator, size_t max_entries)
        : seg_(std::move(seg)),
          base_(static_cast<std::byte*>(seg_.data())),
          header_(reinterpret_cast<detail::Header*>(base_)),
          slots_(reinterpret_cast<detail::Slot*>(base_ + detail::kHeaderBytes)),
          max_entries_(max_entries),
          creator_(creator) {}

    /// 建段后初始化表头与槽位。magic 最后写，别人见到它才认为布局可用。
    void InitMemory() {
        // Create 已经把整段清零；这里显式构造每个原子量，别依赖"零字节就是合法的原子"。
        std::memset(base_ + detail::kHeaderBytes, 0, max_entries_ * sizeof(detail::Slot));
        for (size_t i = 0; i < max_entries_; ++i)
            new (&slots_[i]) detail::Slot();
        header_->version.store(detail::kRegistryVersion, std::memory_order_relaxed);
        header_->max_entries.store(static_cast<uint32_t>(max_entries_), std::memory_order_relaxed);
        header_->slot_size.store(static_cast<uint32_t>(sizeof(detail::Slot)),
                                 std::memory_order_relaxed);
        header_->creator_pid.store(CurrentPid(), std::memory_order_relaxed);
        header_->magic.store(detail::kRegistryMagic, std::memory_order_release);
    }

    /// 段还在、magic 还是本版本。Destroy 之后别的进程会看到 magic==0。
    bool Usable() const {
        return base_ != nullptr && header_ != nullptr &&
               header_->magic.load(std::memory_order_acquire) == detail::kRegistryMagic;
    }

    pal::ShmSegment seg_;
    std::byte* base_ = nullptr;
    detail::Header* header_ = nullptr;
    detail::Slot* slots_ = nullptr;
    size_t max_entries_ = 0;
    bool creator_ = false;
};

}  // namespace disc
}  // namespace keel
