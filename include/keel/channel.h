// Keel 核心 API：通道、发布者、订阅者。
//
// 设计目标见 docs/02-api.md。这一层把 Ring + 共享内存段包成用户能用的东西：
//   - Publisher  Create(opts) → Publish(data, len) / LoanSlot(n) → 写 → Commit
//   - Subscriber Open(opts)   → Read(copy) / Borrow(zero-copy) / Release
//
// 通道名就是共享内存段名，因此**跨进程**订阅者只需要通道名和同一份布局参数。
// 订阅者会校验段头的 slot_size / slot_count / 读者槽位数，不匹配即拒绝——
// 段上的读者槽 = max_subscribers + 2 个调试名额；应用订阅者只用前面那一段。
// 静默接受错配的布局会导致读到垃圾数据。
//
// 两条零拷贝路径，方向相反、语义不同（规格见 docs/26-loan.md）：
//   - 读侧 `Borrow`/`Release`：原地借出已发布的帧。钉槽期间写者不能覆盖该槽；
//   - 写侧 `LoanSlot`/`Commit`/`Discard`：写时预留槽位，写进去的字节就是读者
//     看到的字节。两种投递语义都支持，代价见 docs/26-loan.md §6。
//
// 帧认证（`e2e_auth.h` 接线，2026-12-16 补；判据与决策见 docs/72-channel-auth.md）：
//
//   `ChannelOptions::auth` 把 SipHash-2-4 标签接到数据面。开启（mac32/mac64）后
//   环槽位里是**一帧认证帧**：
//
//       [12 B e2e 头（crc/seq/data_id/length）][载荷][tag]
//
//   写端 `Publish` 先 `e2e::Seal` 再 `Authenticator::Seal`，读端先 `Verify` 再
//   交付载荷。**认证失败一律丢弃并计数**（`Subscriber::auth_rejections()`），
//   **绝不回退 kNone**——fail-closed 是这一层的全部意义（docs/52 F04）。
//
//   三条必须知道的约束：
//     1. `auth == kNone`（默认）时，段布局、`Publish`/`Read` 路径与加认证之前
//        **逐字节一致**：槽位没有 e2e 头、没有 tag、没有额外计数。
//     2. 认证模式**参与段布局**（槽位 = payload_bytes + 12 + tag），所以两端模式
//        不同时 `Subscriber::Open` 在段头校验处就失败，并诊断出对端推断模式
//        （`InferPeerAuth`）——不是让每一帧静默验证失败。单向开启的检测见
//        docs/72 §4。
//     3. 带 header 的认证通道允许 `LoanSlot`：Commit 时对「头 + 实际载荷」封标签。
//        无 header 的认证通道仍拒绝 Loan，因为槽里没有本帧长度。
//
//   认证回答"这帧是不是持钥方发的"。读路径另外按序号做新鲜性：同一读者上
//   序号不前进的帧丢弃并计数。key id 仍按通道选项携带。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <chrono>
#include <cstring>
#include <ctime>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "keel/dp/ring.h"
#include "keel/e2e.h"
#include "keel/e2e_auth.h"
#include "keel/pal/clock.h"
#include "keel/pal/notify.h"
#include "keel/pal/process.h"
#include "keel/pal/shm.h"

#include <thread>

namespace keel {

/// 投递语义。
enum class Delivery {
    kLatest,       // 只保留最新；慢读者会跳过中间帧（可丢）
    kQueue,        // 不覆盖未消费的槽；写者在环满处等待（可靠、可原地借用）
    kDropOldest,   // 写者不阻塞；只丢还没被借用的最旧槽。全部借出时返回 kFull
};

/// 同名段已经存在时 `Publisher::Create` 的行为。
enum class RecoveryPolicy {
    kFailIfExists,       // 严格 O_EXCL：名字存在就失败（旧行为）
    kReclaimDeadWriter,  // 段头记录的写者进程已死则接管旧段（默认）
};

/// 槽位完整性校验（CRC-32C，见 docs/71-ring-integrity.md）。
///
/// 解决的是 docs/52 的 F02：不接 e2e::Checker 的消费者会把位翻转后的载荷静默
/// 交付。打开后，环层在发布时记一次 CRC、在读取/借用时校验一次，坏帧返回
/// dp::ReadStatus::kCorrupt，不再交给调用方（且 kCorrupt 时调用方缓冲区不被写）。
///
/// 默认 kOff：关闭时布局与热路径与旧实现逐字节一致（不多一条指令）；打开时每槽
/// 多 4 B（段长增加 AlignUp(depth × 4, 64)），每帧多两次 CRC（发布一次、读取一次）。
/// 代价实测见 docs/71 §4——64 B@10 kHz 可忽略（0.01% 单核），64 KB@10 kHz 是 4.6%
/// 单核。文档里有"什么时候该开"的具体判据。
///
/// 通道两端必须一致：不一致时 Subscriber::Open / 接管式 Publisher::Create 直接
/// 失败，不会"降级成不校验"。
enum class Integrity {
    kOff,  // 不存 CRC、不校验（默认）
    kOn,   // 每槽存 CRC-32C，发布时写、读取/借用时验
};

struct ChannelOptions {
    std::string name;            // 唯一名，用作共享内存段名
    size_t payload_bytes = 64;   // 单条最大尺寸
    size_t depth = 8;            // 槽位数，必须是 2 的幂
    size_t max_subscribers = 4;  // 读者槽位上限
    Delivery delivery = Delivery::kLatest;
    uint64_t lease_timeout_ns = 200ull * 1000 * 1000;  // 读者失联判定

    /// 帧认证模式（`e2e::AuthMode`）。默认 kNone = 与加认证之前逐字节一致。
    ///
    /// 开启后：槽位里是 `[12 B e2e 头][载荷][tag]`，写端签名、读端验签，验签失败
    /// 丢弃并计数。模式**参与段布局**，所以两端必须一致（否则 Open 阶段就失败）。
    e2e::AuthMode auth = e2e::AuthMode::kNone;

    /// 认证密钥：**恰好 16 B**（SipHash 的 128 位密钥），**不拥有**。
    ///
    /// 调用方必须保证这 16 字节在 Publisher/Subscriber 存活期间有效：
    /// `Authenticator::Create` 只是把它读成 k0/k1 存进自己（之后不再引用指针）。
    ///
    /// 为什么是"注入指针"而不是"从环境变量/文件读"：密钥来源是装配策略
    /// （docs/62 §4 明确禁止把密钥写进部署图），本层只声明数据类型。生产路径用
    /// `context.h` 的 `AuthKeyring`（Context::Build 注入）；测试/单进程应用直接
    /// 指着一段 16 字节常量即可。
    ///
    /// `auth == kNone` 时必须留空：给了密钥却选 kNone 是"以为自己在保护这路流量"
    /// 的典型写法，Create/Open 会拒绝，而不是悄悄丢掉密钥。
    const std::byte* auth_key = nullptr;
    size_t auth_key_size = 0;

    /// 上一把钥（轮换窗口）。空 = 只认 `auth_key`。不拥有，生命周期与 `auth_key` 相同。
    const std::byte* auth_prev_key = nullptr;
    size_t auth_prev_key_size = 0;

    /// 为 true 时标签前多 1 字节 key id，并进入 MAC。默认 false：线格式与旧版相同。
    bool auth_key_id = false;
    uint8_t auth_key_id_value = 0;

    /// 非 0 时混进 MAC、不写到线上。进程重启后换一个值，旧帧验签失败。
    uint64_t auth_boot_epoch = 0;

    /// 连续多少次损坏或验签失败后锁存毒化。0 = 不锁存（单次 kCorrupt 仍按原语义返回）。
    uint32_t poison_after = 0;

    /// 槽内固定消息头。默认关：线格式与加头之前逐字节一致。
    /// 打开后槽位前缀 24 字节：t_capture_ns、clock_id、payload_len、seq。
    /// 短帧按 payload_len 截断，不再把上一帧的尾巴当成数据。
    /// 可与 auth 同开。线格式是 [可选 24 B 头][载荷][可选 tag]，tag 覆盖头和载荷。
    /// auth == none 且 header == false 时，槽内布局与旧通道逐字节相同。
    bool header = false;
    uint32_t clock_id = 0;
    /// 采集时钟。空 = steady_clock。测试注入 SimClock 的 Now。
    uint64_t (*now_ns)() = nullptr;

    /// 槽位完整性校验（CRC-32C）。默认 kOff = 与关闭之前逐字节一致。
    /// 打开后槽位不变（仍是 `payload_bytes + 认证开销`），段尾多一块
    /// `AlignUp(depth × 4, 64)` 的 CRC 数组；两端必须一致。
    Integrity integrity = Integrity::kOff;

    /// QoS 投递约束。0 表示不启用。lifespan 非 0 时 header 必须打开。
    uint64_t deadline_ns = 0;
    uint64_t lifespan_ns = 0;
    uint64_t chain_deadline_ns = 0;
    /// transient_local：新订阅者从环里还留着的最旧一帧读起。
    bool replay_retained = false;
    /// 发布后合并唤醒订阅者。默认关：热路径不碰信号量。
    bool notify = false;
    /// 用 hugetlb 2 MB 页映射段。默认关。打开后映射失败即创建失败。
    bool hugepage = false;
    /// 载荷加密。默认关。打开后与 Loan 互斥；密钥不进 YAML。
    bool encrypt = false;
    const std::byte* encrypt_key = nullptr;
    size_t encrypt_key_size = 0;
};

namespace detail {

inline std::string& ShmPrefix() {
    static std::string prefix;
    return prefix;
}

/// 只改本地段名。UDP 帧里仍用逻辑通道名。空前缀保持 `keel.ch.<name>`。
inline void SetShmPrefix(const std::string& prefix) { ShmPrefix() = prefix; }

inline std::string SegmentName(const std::string& channel) {
    if (ShmPrefix().empty()) {
        return "keel.ch." + channel;
    }
    return "keel.ch." + ShmPrefix() + "." + channel;
}

inline bool PowerOfTwo(size_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

// ---------------------------------------------------------------- 认证：布局与诊断

/// 认证帧在环槽位里额外占用的字节数：e2e 头（12 B）+ 标签。
///
/// kNone **恰好为 0**：这是"auth: none 与加认证之前逐字节一致"的结构性保证——
/// 段名、槽位数、槽位大小、`RequiredBytes` 全都不变（tests/channel_auth_test.cc
/// 的 `NoneIsByteIdentical` 用段字节数把这一条钉死）。
constexpr size_t kMessageHeaderBytes = 24;

struct MessageHeader {
    uint64_t t_capture_ns = 0;
    uint32_t clock_id = 0;
    uint32_t payload_len = 0;
    uint64_t seq = 0;
};
static_assert(sizeof(MessageHeader) == kMessageHeaderBytes, "message header is 24 bytes");

inline size_t AuthFrameOverhead(e2e::AuthMode mode) {
    switch (mode) {
        case e2e::AuthMode::kNone:
            return 0;
        case e2e::AuthMode::kMac32:
            return e2e::kHeaderSize + e2e::kAuthTagSizeMac32;
        case e2e::AuthMode::kMac64:
            return e2e::kHeaderSize + e2e::kAuthTagSizeMac64;
    }
    return 0;
}

/// 环槽位的真实字节数（= `ChannelOptions::payload_bytes` + 认证开销）。
///
/// 溢出返回 0：调用方按"建不出段"拒绝，绝不让 `payload_bytes + overhead` 回绕成
/// 一个很小的数、把超限的配置伪装成能建。
inline e2e::Authenticator MakeAuthenticator(const ChannelOptions& opts) {
    if (opts.auth_prev_key == nullptr && !opts.auth_key_id && opts.auth_boot_epoch == 0) {
        return e2e::Authenticator::Create(opts.auth, opts.auth_key, opts.auth_key_size);
    }
    e2e::AuthMaterial material;
    material.key = opts.auth_key;
    material.key_len = opts.auth_key_size;
    material.previous = opts.auth_prev_key;
    material.previous_len = opts.auth_prev_key_size;
    material.key_id_enabled = opts.auth_key_id;
    material.key_id = opts.auth_key_id_value;
    material.boot_epoch = opts.auth_boot_epoch;
    return e2e::Authenticator::Create(opts.auth, material);
}

inline size_t SlotBytes(const ChannelOptions& opts) {
    size_t overhead = 0;
    if (opts.header && opts.auth != e2e::AuthMode::kNone) {
        // [24 B 头][载荷][可选 key id][tag]。不再套一层 12 B e2e 头。
        overhead = kMessageHeaderBytes;
        overhead += opts.auth == e2e::AuthMode::kMac32 ? e2e::kAuthTagSizeMac32
                                                       : e2e::kAuthTagSizeMac64;
        if (opts.auth_key_id) {
            overhead += 1;
        }
    } else {
        overhead = AuthFrameOverhead(opts.auth);
        if (overhead != 0 && opts.auth_key_id) {
            overhead += 1;  // key id 在标签前面，参与段布局
        }
        if (opts.header) {
            if (overhead > std::numeric_limits<size_t>::max() - kMessageHeaderBytes) {
                return 0;
            }
            overhead += kMessageHeaderBytes;
        }
    }
    if (opts.encrypt) {
        if (overhead > std::numeric_limits<size_t>::max() - 8) {
            return 0;
        }
        overhead += 8;
    }
    if (opts.payload_bytes > std::numeric_limits<size_t>::max() - overhead) {
        return 0;
    }
    return opts.payload_bytes + overhead;
}

inline void EncryptKeystreamXor(const uint8_t* key, uint8_t* data, size_t len, uint64_t seq) {
    size_t off = 0;
    uint64_t block = 0;
    while (off < len) {
        uint8_t seed[16];
        std::memcpy(seed, &seq, 8);
        std::memcpy(seed + 8, &block, 8);
        const uint64_t stream = e2e::SipHash24(key, 16, seed, sizeof seed);
        uint8_t bytes[8];
        std::memcpy(bytes, &stream, 8);
        const size_t n = (len - off) < 8 ? (len - off) : 8;
        for (size_t i = 0; i < n; ++i) {
            data[off + i] = static_cast<uint8_t>(data[off + i] ^ bytes[i]);
        }
        off += n;
        ++block;
    }
}

/// 认证帧的 `data_id`：通道名的 16 位 FNV-1a 折叠。
///
/// 为什么不给部署图加一个 `data_id` 字段：它只是线格式里"这条帧属于哪一路"的
/// 标签，两端必须一致，而通道名本来就已经两端一致。**它不承担安全职责**——tag
/// 覆盖 data_id，伪造者改了也过不了 Verify；e2e 的 `kBadDataId` 检出的是
/// "接错了源"，不是攻击。
inline uint16_t AuthDataId(const std::string& name) {
    uint32_t hash = 2166136261u;  // FNV-1a 32 位偏移基
    for (const char c : name) {
        hash ^= static_cast<uint32_t>(static_cast<uint8_t>(c));
        hash *= 16777619u;
    }
    hash ^= hash >> 16;
    return static_cast<uint16_t>(hash & 0xFFFFu);
}

/// 从段头记录的槽位大小**推断**对端的认证模式（诊断用，不可信输入）。
///
/// 前提：两端用同一张部署图，因此 `payload_bytes` 相同；槽位差就只剩认证开销。
/// 认证开销只有 0 / 16 / 20 三种取值，所以推断是精确的——这正是"模式参与段布局"
/// 换来的诊断能力：单向开启不会被伪装成"随机坏帧"，而是"对端是 auth=none"。
struct PeerAuth {
    bool known = false;                         ///< 槽位差能对上某个合法模式
    e2e::AuthMode mode = e2e::AuthMode::kNone;  ///< known 时的推断模式
    size_t slot_size = 0;                       ///< 段头记录的槽位字节数
};

inline PeerAuth InferPeerAuth(size_t peer_slot_size, size_t payload_bytes) {
    PeerAuth peer;
    peer.slot_size = peer_slot_size;
    if (payload_bytes == 0 || peer_slot_size < payload_bytes) {
        return peer;
    }
    const size_t extra = peer_slot_size - payload_bytes;
    const e2e::AuthMode modes[] = {e2e::AuthMode::kNone, e2e::AuthMode::kMac32,
                                   e2e::AuthMode::kMac64};
    for (const e2e::AuthMode mode : modes) {
        if (AuthFrameOverhead(mode) == extra) {
            peer.known = true;
            peer.mode = mode;
            return peer;
        }
    }
    return peer;
}

/// 认证配置本身不成立时的诊断文本（装配期拒绝，绝不降级）。
inline std::string AuthConfigText(const ChannelOptions& opts) {
    std::string text = "通道 \"" + opts.name + "\" 的认证配置无效：auth=";
    text += e2e::AuthModeName(opts.auth);
    text += " auth_key_size=" + std::to_string(opts.auth_key_size);
    if (opts.auth == e2e::AuthMode::kNone) {
        text +=
            "（auth=kNone 却提供了密钥：以为自己在保护这路流量、实际没有认证。"
            "装配期拒绝，而不是悄悄丢掉密钥）";
    } else {
        text += "（" + std::to_string(e2e::kAuthKeySize) +
                " B 密钥是必需的；密钥由装配层注入，不进部署图，见 docs/72 §2）";
        if (opts.payload_bytes > e2e::kMaxPayloadSize) {
            text += "；payload_bytes=" + std::to_string(opts.payload_bytes) +
                    " 超过认证帧的 16 位长度上限 " + std::to_string(e2e::kMaxPayloadSize);
        }
    }
    return text;
}

/// 段头与实际期望布局不符时的诊断文本，认证推断写在里面。
///
/// 这是"单向开启 = 全丢"的**主要检测手段**：它发生在 Open/Create 阶段、在任何
/// 一帧数据流动之前，所以灰度窗口里不会出现"跑起来但一帧都收不到"的静默故障。
inline std::string LayoutMismatchText(const ChannelOptions& opts, size_t local_slot_bytes,
                                      size_t peer_slot_count, size_t peer_slot_bytes,
                                      size_t peer_readers) {
    std::string text = "通道 \"" + opts.name + "\" 的段布局与部署图不符：本端 ";
    text += "auth=";
    text += e2e::AuthModeName(opts.auth);
    text += "（payload_bytes=" + std::to_string(opts.payload_bytes) + " + 认证开销 " +
            std::to_string(AuthFrameOverhead(opts.auth)) + " = 槽位 " +
            std::to_string(local_slot_bytes) + " B、depth=" + std::to_string(opts.depth) +
            "、max_subscribers=" + std::to_string(opts.max_subscribers) + "）";
    if (peer_slot_bytes == 0) {
        text += "；对端段不存在（发布者进程还没 Build？）";
        return text;
    }
    text += "，段头记录：槽位 " + std::to_string(peer_slot_bytes) + " B、槽位数 " +
            std::to_string(peer_slot_count) + "、读者上限 " + std::to_string(peer_readers);
    if (peer_slot_bytes != local_slot_bytes) {
        const PeerAuth peer = InferPeerAuth(peer_slot_bytes, opts.payload_bytes);
        if (peer.known) {
            text += "（推断**对端 auth=";
            text += e2e::AuthModeName(peer.mode);
            text += "**）";
        }
        text +=
            "。认证模式参与段布局，两端必须同刻切到同一模式：单向开启时本端在 "
            "Open/Create 阶段就失败，而不是让每一帧在 Verify 处静默丢弃"
            "（docs/72 §4）";
    }
    return text;
}

/// 段已存在但 `Open(bytes)` 失败（段比本端期望的**小**）时，用最小可映射尺寸探测
/// 真实布局，把"对端 auth 不同"变成一句能直接定位的诊断。
///
/// 探测只在失败路径上跑一次；正常路径不付任何代价。返回空串表示探不出来。
inline std::string ProbePeerLayout(const ChannelOptions& opts, size_t local_slot_bytes) {
    const size_t probe_bytes = dp::Ring::RequiredBytes(1, 1, 1);
    auto probe = pal::ShmSegment::Open(SegmentName(opts.name), probe_bytes);
    if (!probe.has_value()) {
        return std::string();
    }
    const dp::Ring::SegmentInfo info = dp::Ring::Inspect(probe->data(), probe->size());
    if (!info.valid) {
        return std::string();
    }
    return LayoutMismatchText(opts, local_slot_bytes, info.slot_count, info.slot_size,
                              info.max_readers);
}

/// 槽位 CRC 开关（`ChannelOptions::integrity`）与段头不一致时的补充诊断。
///
/// 为什么单独一句、不并进 `LayoutMismatchText`：那个函数描述的是**槽位**布局
/// （payload + 认证开销 / depth / readers）。integrity 不改变槽位，只在段尾
/// 增减一块 CRC 数组——所以"槽位/depth/readers 全对、只有开关不同"是一种独立
/// 的错配，文案必须直接点出来，否则用户会照着 auth 的提示去查一个不存在的差异。
inline std::string IntegrityMismatchText(const ChannelOptions& opts, bool peer_integrity) {
    return "；段头 integrity=" + std::string(peer_integrity ? "on" : "off") +
           "，本端 integrity=" + (opts.integrity == Integrity::kOn ? "on" : "off") +
           "（槽位 CRC 开关决定段尾有没有 CRC 数组，两端必须一致，见 docs/71 §3.7）";
}

/// Publisher 与它的 Loan 共享的存活/占用记录。
///
/// 为什么不把这两个标志放在 Publisher 里：Loan 可能比 Publisher 活得久
/// （用户拿了 loan 就把 Publisher 销毁了）。Loan 的析构必须能安全判断"宿主
/// 还在不在"——否则它要么解引用已释放的 Ring（UB），要么永远清不掉环上的
/// "写入中"标记。shared_ptr 保证这段记录比双方都活得久。
struct LoanGuard {
    /// false 一旦写入就不会再变回 true（Publisher 析构时置位）。
    std::atomic<bool> alive{true};
    /// 未完成 loan 的代号，0 表示没有。用代号而不是 bool：重复提交、过期句柄、
    /// 别的 Publisher 的句柄都靠一次 compare_exchange 自然输掉，不需要 ABA 防护。
    std::atomic<uint64_t> active{0};
    std::atomic<uint64_t> last_id{0};
};

/// 进程内累计的 loan 计数，只用于诊断（泄漏定位），不进数据通路。
struct LoanCounters {
    std::atomic<uint64_t> created{0};
    std::atomic<uint64_t> committed{0};
    std::atomic<uint64_t> discarded{0};    // 显式 Discard + 析构时自动放弃
    std::atomic<uint64_t> abandoned{0};    // Publisher 析构时仍未完成
    std::atomic<uint64_t> leaked{0};       // Loan 比 Publisher 活得久
    std::atomic<uint64_t> invalidated{0};  // 被 Publish 作废
    std::atomic<uint64_t> stale{0};        // 提交被拒（重复/过期/跨 Publisher）
};

inline LoanCounters& Counters() {
    static LoanCounters counters;
    return counters;
}

/// 跨 DSO 自检锚点：名字是**契约**（`keel/dso.h` 的 `kLoanCountersAnchor`，
/// `LoadPlugin` 在加载插件前用 `dlsym(RTLD_DEFAULT, ...)` 检查它）。
///
/// 为什么需要它：`Counters()` 是 inline 的，宿主和每个插件各有一份 static。只有
/// 宿主把动态符号导出（`-rdynamic` / `ENABLE_EXPORTS`）时，插件的 inline 代码才会
/// 绑定到宿主那一份；否则贷款计数在两边各记一半，而**没有任何报错**。这个空壳函数
/// 的唯一作用就是让"宿主有没有导出"变成一件可在加载期检查的事，详见 `keel/dso.h`。
///
/// `weak` 让每个翻译单元/每个 DSO 都能定义它而不撞符号；`used` 保证没人调用时它
/// 仍然出现在目标文件里（否则 `-rdynamic` 也没东西可导）。
extern "C" __attribute__((weak, used)) void* keel_process_loan_counters() {
    return &Counters();
}

}  // namespace detail

/// 发布端。单线程使用（数据面是单写者）。
class Publisher {
public:
    /// 发布侧零拷贝的写句柄（Loan）。
    ///
    /// 有效区间：`LoanSlot` 成功返回 → `Commit` / `Discard` / 析构。
    /// **未提交就析构等价于 Discard**（docs/09-code-quality.md 里"未 Commit 直接
    /// 析构等于放弃"的约定），不需要额外的 try/catch 或 goto 清理。
    ///
    /// 只能移动、不能拷贝；移动后源句柄失效。`data` 指向段内载荷，写进去的
    /// 字节就是读者将看到的字节。
    class Loan {
    public:
        std::byte* data = nullptr;  // 可写载荷（段内地址，零拷贝）
        size_t capacity = 0;        // 可写字节数，等于通道的 payload_bytes

        Loan() = default;
        Loan(const Loan&) = delete;
        Loan& operator=(const Loan&) = delete;
        Loan(Loan&& other) noexcept { Steal(other); }
        Loan& operator=(Loan&& other) noexcept {
            if (this != &other) {
                Abandon();
                Steal(other);
            }
            return *this;
        }
        ~Loan() { Abandon(); }

        /// 这笔 loan 提交后会得到的序号（尚未发布时 latest_seq 仍是它）。
        uint64_t seq() const noexcept { return seq_; }

        /// 句柄还能提交：既没 Commit/Discard，宿主也还活着。
        bool valid() const noexcept {
            return active_ && guard_ != nullptr && guard_->alive.load(std::memory_order_acquire);
        }

        /// 宿主 Publisher 是否还在（诊断用）。泄漏的 loan 在宿主销毁后返回 false，
        /// 此时 `data` 指向的映射已经消失，只能读这两个标志，不能再读写载荷。
        bool owner_alive() const noexcept {
            return guard_ != nullptr && guard_->alive.load(std::memory_order_acquire);
        }

    private:
        friend class Publisher;

        void Steal(Loan& other) noexcept {
            data = other.data;
            capacity = other.capacity;
            write_ = other.write_;
            payload_len_ = other.payload_len_;
            seq_ = other.seq_;
            generation_ = other.generation_;
            ring_ = other.ring_;
            guard_ = std::move(other.guard_);
            active_ = other.active_;
            other.data = nullptr;
            other.capacity = 0;
            other.payload_len_ = 0;
            other.active_ = false;
        }

        /// 未提交即放弃：清掉占用并让环上的槽位作废（不推进 seq）。
        void Abandon() noexcept {
            if (!active_)
                return;
            active_ = false;
            data = nullptr;
            capacity = 0;
            if (guard_ == nullptr)
                return;
            if (!guard_->alive.load(std::memory_order_acquire)) {
                // 宿主已销毁：段与 Ring 都没了，什么都不用（也不能）做。
                detail::Counters().leaked.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            uint64_t expected = generation_;
            if (!guard_->active.compare_exchange_strong(expected, 0, std::memory_order_acq_rel))
                return;  // 已经被 Commit/Discard/Publish 处理过
            if (ring_ != nullptr)
                ring_->DiscardLoan(write_);
            detail::Counters().discarded.fetch_add(1, std::memory_order_relaxed);
        }

        dp::WriteLoan write_{};
        size_t payload_len_ = 0;
        uint64_t seq_ = 0;
        uint64_t generation_ = 0;
        dp::Ring* ring_ = nullptr;
        std::shared_ptr<detail::LoanGuard> guard_;
        bool active_ = false;
    };

    Publisher() = default;
    ~Publisher() { ReleaseGuard(); }

    Publisher(Publisher&&) noexcept = default;
    /// 不能 `= default`：被覆盖的那份状态里可能还有一笔未完成的 loan，必须先
    /// 把存活标志关掉并记一笔，否则旧 Loan 之后会去 Discard 一个已释放的 Ring。
    Publisher& operator=(Publisher&& other) noexcept {
        if (this != &other) {
            ReleaseGuard();
            opts_ = std::move(other.opts_);
            seg_ = std::move(other.seg_);
            ring_ = std::move(other.ring_);
            guard_ = std::move(other.guard_);
            reclaimed_ = other.reclaimed_;
            auth_ = other.auth_;
            slot_bytes_ = other.slot_bytes_;
            seal_buffer_ = std::move(other.seal_buffer_);
            header_buffer_ = std::move(other.header_buffer_);
            encrypt_buffer_ = std::move(other.encrypt_buffer_);
            std::memcpy(encrypt_key_, other.encrypt_key_, 16);
            header_seq_ = other.header_seq_;
            seal_failures_ = other.seal_failures_;
            oversize_ = other.oversize_;
            logical_hold_ = other.logical_hold_;
            releasing_hold_ = other.releasing_hold_;
            held_pending_ = other.held_pending_;
            held_len_ = other.held_len_;
            notify_ = std::move(other.notify_);
            held_bytes_ = std::move(other.held_bytes_);
            other.logical_hold_ = false;
            other.held_pending_ = false;
        }
        return *this;
    }
    Publisher(const Publisher&) = delete;
    Publisher& operator=(const Publisher&) = delete;

    /// 创建发布者。
    ///
    /// 默认策略 `kReclaimDeadWriter`：如果同名段还在、但段头记录的写者进程
    /// 已经死了（SIGKILL / `_exit` 没跑析构），就接管这个段——保留 `latest_seq`
    /// 与读者槽位，已经映射的订阅者继续工作。写者还活着时仍然严格失败，
    /// 所以"两个写进程抢同一个环只有一个成功"的 O_EXCL 语义不变。
    ///
    /// 接管不重置环：死写者停在"写入中"的那个槽位会被接管者的下一笔
    /// Publish/BeginLoan 原地覆盖（序号没推进，读者从来看不到它）。
    ///
    /// `error`（可选）拿到的是一句能直接定位的失败原因。认证通道最常见的一条是
    /// "对端 auth 与本端不同"——它由段头布局反推出来（见 `detail::LayoutMismatchText`）。
    static std::optional<Publisher> Create(
        const ChannelOptions& opts, RecoveryPolicy policy = RecoveryPolicy::kReclaimDeadWriter,
        std::string* error = nullptr) {
        if (error != nullptr) {
            error->clear();
        }
        if (opts.name.empty() || !detail::PowerOfTwo(opts.depth) || opts.payload_bytes == 0 ||
            opts.max_subscribers == 0) {
            return std::nullopt;
        }
        const size_t slot_bytes = detail::SlotBytes(opts);
        if (slot_bytes == 0 ||
            (opts.auth != e2e::AuthMode::kNone && opts.payload_bytes > e2e::kMaxPayloadSize)) {
            if (error != nullptr) {
                *error = detail::AuthConfigText(opts);
            }
            return std::nullopt;
        }
        if (opts.encrypt && (opts.encrypt_key == nullptr || opts.encrypt_key_size < 16)) {
            if (error != nullptr) {
                *error = "通道 \"" + opts.name + "\" 打开 encrypt 但没有 16 B 密钥";
            }
            return std::nullopt;
        }
        if (opts.encrypt && opts.auth != e2e::AuthMode::kNone) {
            if (error != nullptr) {
                *error = "通道 \"" + opts.name + "\" 不能同时打开 encrypt 与帧认证";
            }
            return std::nullopt;
        }
        // 认证配置在**建段之前**校验：配置错就不该留下一个段（否则下一次启动
        // 会撞上"同名段已存在"，把配置错误伪装成残留段问题）。
        const e2e::Authenticator auth = detail::MakeAuthenticator(opts);
        if (!auth.ok()) {
            if (error != nullptr) {
                *error = detail::AuthConfigText(opts);
            }
            return std::nullopt;
        }
        const std::string seg_name = detail::SegmentName(opts.name);
        // 完整性开关参与**段长**（段尾多一块 CRC 数组），不参与槽位大小：
        // 槽位里仍是 [auth 帧]，CRC 数组在载荷之后。
        const bool integrity = opts.integrity == Integrity::kOn;
        // 应用订阅者之外再留两个调试槽。段因此变长；CPU 利用率仍只看组件的 wcet。
        const size_t segment_readers = dp::WithDebugReaders(opts.max_subscribers);
        const size_t bytes =
            dp::Ring::RequiredBytes(opts.depth, slot_bytes, segment_readers, integrity, opts.hugepage);

        auto seg = pal::ShmSegment::Create(seg_name, bytes, opts.hugepage);
        bool reclaimed = false;
        std::unique_ptr<dp::Ring> adopted_ring;
        if (!seg.has_value()) {
            if (policy != RecoveryPolicy::kReclaimDeadWriter)
                return std::nullopt;

            // 段已存在。只有"布局一致 + 写者确实死了"才允许接管；写者存活时
            // 保持 O_EXCL 语义，两个写进程仍然只有一个能成功。
            auto existing = pal::ShmSegment::Open(seg_name, bytes, opts.hugepage);
            if (!existing.has_value()) {
                // 段比本端期望的小（例如对端没开认证、或模式更小）：探测真实布局
                // 并报"对端 auth=xxx"，而不是一句"同名段已存在"。
                if (error != nullptr) {
                    *error = detail::ProbePeerLayout(opts, slot_bytes);
                    if (error->empty()) {
                        *error = "通道 \"" + opts.name +
                                 "\" 的同名段已存在但尺寸比本端期望的小（本端槽位 " +
                                 std::to_string(slot_bytes) +
                                 " B）：两端 auth/布局不一致，"
                                 "且探测不到段头（见 docs/72 §4）";
                    }
                }
                return std::nullopt;
            }
            const auto info = dp::Ring::Inspect(existing->data(), existing->size());
            if (!info.valid || info.slot_count != opts.depth || info.slot_size != slot_bytes ||
                info.max_readers != segment_readers || info.app_readers != opts.max_subscribers ||
                info.integrity != integrity) {
                if (error != nullptr) {
                    *error = detail::LayoutMismatchText(opts, slot_bytes, info.slot_count,
                                                        info.slot_size, info.max_readers);
                    if (info.valid && info.integrity != integrity) {
                        *error += detail::IntegrityMismatchText(opts, info.integrity);
                    }
                }
                return std::nullopt;
            }
            // writer_pid == 0 只会出现在旧版本段或非 Publisher 建的段上：
            // 无法证明写者身份，保守拒绝接管。
            if (info.writer_pid == 0 || pal::ProcessAlive(info.writer_pid))
                return std::nullopt;

            auto adopted =
                std::make_unique<dp::Ring>(existing->data(), existing->size(), opts.depth,
                                           slot_bytes, segment_readers, /*init=*/false,
                                           /*writer_pid=*/0, integrity, opts.max_subscribers,
                                           opts.hugepage);
            if (!adopted->initialized())
                return std::nullopt;
            // 多个监管者同时接管：CAS 只有一个能改掉 writer_pid，其余放弃。
            if (!adopted->ClaimWriter(info.writer_pid, pal::CurrentProcessId()))
                return std::nullopt;
            existing->Adopt();  // 接管者负责最终的 shm_unlink
            seg = std::move(existing);
            adopted_ring = std::move(adopted);
            reclaimed = true;
        }

        Publisher p;
        p.opts_ = opts;
        p.seg_ = std::move(*seg);
        // 存活记录在 Ring 之前就绪：Create 失败时 Loan 也不该有任何机会被创建。
        p.guard_ = std::make_shared<detail::LoanGuard>();
        if (reclaimed) {
            p.ring_ = std::move(adopted_ring);
        } else {
            // writer_pid 必须在 magic 之前落段，否则另一个进程会在"magic 已
            // 可见、pid 还是 0"的窗口里把活写者误判成死写者。
            p.ring_ = std::make_unique<dp::Ring>(p.seg_.data(), p.seg_.size(), opts.depth,
                                                 slot_bytes, segment_readers,
                                                 /*init=*/true, pal::CurrentProcessId(), integrity,
                                                 opts.max_subscribers, opts.hugepage);
        }
        if (!p.ring_->initialized())
            return std::nullopt;
        p.ring_->SetLeaseTimeout(opts.lease_timeout_ns);
        if (opts.notify) {
            auto note = pal::Notifier::Create("keel.nt." + seg_name);
            if (!note.has_value()) {
                return std::nullopt;
            }
            p.notify_ = std::move(*note);
            p.ring_->SetNotify(true);
        }
        p.reclaimed_ = reclaimed;
        p.auth_ = auth;
        p.slot_bytes_ = slot_bytes;
        // 密钥已经在 auth_ 里（k0/k1），不再在 opts_ 里留原始指针：keyring 的
        // 生命周期由调用方保证，但"对象里挂着一个可能悬垂的指针"没有理由保留。
        p.opts_.auth_key = nullptr;
        p.opts_.auth_prev_key = nullptr;
        p.opts_.auth_prev_key_size = 0;
        p.opts_.auth_key_size = 0;
        if (opts.auth != e2e::AuthMode::kNone) {
            // 只在建段成功之后分配：配置错误/建段失败不会留下一个空 buffer。
            p.seal_buffer_.resize(slot_bytes);
            if (p.seal_buffer_.size() != slot_bytes)
                return std::nullopt;
        }
        if (opts.header) {
            p.header_buffer_.resize(slot_bytes);
        }
        if (opts.encrypt) {
            std::memcpy(p.encrypt_key_, opts.encrypt_key, 16);
            p.encrypt_buffer_.resize(slot_bytes);
            p.opts_.encrypt_key = nullptr;
            p.opts_.encrypt_key_size = 0;
        }
        return p;
    }

    /// 本对象是不是通过接管一个"写者已死"的旧段创建的（诊断/测试用）。
    bool reclaimed() const { return reclaimed_; }

    /// 本通道的帧认证模式（kNone = 裸载荷）。
    e2e::AuthMode auth_mode() const { return opts_.auth; }

    /// 环槽位的真实字节数（认证通道比 payload_bytes 多 12 + tag）。
    size_t slot_bytes() const { return slot_bytes_; }

    /// 签名失败次数（**装配期就该是 0**：Seal 只会在形状不自洽/对象无效时失败）。
    /// 统计的是"写端根本没签出去"的帧——不是读端拒绝，读端拒绝在 Subscriber 侧。
    uint64_t auth_seal_failures() const { return seal_failures_; }

    /// 发布一条。返回 false 表示环满（仅 `kQueue`）或载荷超限——
    /// 两者对生产者意味着不同的处置（重试 vs 改代码），需要区分时用 `PublishEx`。
    bool Publish(const void* data, size_t len) {
        return PublishEx(data, len) == dp::PublishStatus::kOk;
    }

    /// 定长 none 通道要求写满槽位。产品路径若手里只有实际字节数，在这里补零再发。
    /// header / 认证通道仍按实际长度走 `Publish`。
    bool PublishPadded(const void* data, size_t len) {
        if (header_enabled() || auth_mode() != e2e::AuthMode::kNone) {
            return Publish(data, len);
        }
        if (len > opts_.payload_bytes) {
            return false;
        }
        if (len == opts_.payload_bytes) {
            return Publish(data, len);
        }
        if (len != 0 && data == nullptr) {
            return false;
        }
        std::vector<uint8_t> frame(opts_.payload_bytes, 0);
        if (len != 0) {
            std::memcpy(frame.data(), data, len);
        }
        return Publish(frame.data(), frame.size());
    }

    /// LET 同进程发布门控：PublishEx 先留在本对象，ReleaseLogicalHold 才进环。
    void ArmLogicalHold() {
        logical_hold_ = true;
        if (held_bytes_.size() < opts_.payload_bytes) {
            held_bytes_.resize(opts_.payload_bytes);
        }
    }

    bool ReleaseLogicalHold() {
        if (!held_pending_) {
            return true;
        }
        releasing_hold_ = true;
        const dp::PublishStatus status = PublishEx(held_bytes_.data(), held_len_);
        releasing_hold_ = false;
        held_pending_ = status == dp::PublishStatus::kOk ? false : held_pending_;
        return status == dp::PublishStatus::kOk;
    }

    uint64_t oversize_rejects() const { return oversize_; }

    void SetPublishHook(std::function<bool(const void*, size_t)> hook) {
        publish_hook_ = std::move(hook);
    }
    void ClearPublishHook() { publish_hook_ = nullptr; }

    dp::PublishStatus PublishEx(const void* data, size_t len) {
        if (!ring_)
            return dp::PublishStatus::kNotInitialized;
        if (ring_->poisoned())
            return dp::PublishStatus::kPoisoned;
        if (len > opts_.payload_bytes) {
            ++oversize_;
            return dp::PublishStatus::kPayloadTooLarge;
        }
        if (!opts_.header && opts_.auth == e2e::AuthMode::kNone && !opts_.encrypt &&
            len != opts_.payload_bytes) {
            return dp::PublishStatus::kPayloadShort;
        }
        if (publish_hook_) {
            return publish_hook_(data, len) ? dp::PublishStatus::kOk : dp::PublishStatus::kFull;
        }
        if (logical_hold_ && !releasing_hold_) {
            if (len != 0 && data != nullptr) {
                std::memcpy(held_bytes_.data(), data, len);
            }
            held_len_ = len;
            held_pending_ = true;
            return dp::PublishStatus::kOk;
        }
        dp::Overwrite policy = dp::Overwrite::kAllow;
        if (opts_.delivery == Delivery::kQueue) {
            policy = dp::Overwrite::kForbid;
        } else if (opts_.delivery == Delivery::kDropOldest) {
            policy = dp::Overwrite::kDropOldest;
        }
        // kNone 走**原来的那一行**：不加分支、不加计数、不加拷贝。这是"auth: none
        // 与加认证之前逐字节一致"在数据通路上的落点。
        dp::PublishStatus st =
            opts_.encrypt ? PublishEncrypted(data, len, policy)
            : opts_.header && opts_.auth != e2e::AuthMode::kNone
                ? PublishHeaderAuthenticated(data, len, policy)
            : opts_.header ? PublishHeadered(data, len, policy)
            : opts_.auth == e2e::AuthMode::kNone ? ring_->Publish(data, len, policy)
                                                 : PublishAuthenticated(data, len, policy);
        if (st == dp::PublishStatus::kOk) {
            NotePublished();
        }
        if (st == dp::PublishStatus::kOk && guard_ != nullptr &&
            guard_->active.load(std::memory_order_relaxed) != 0) {
            // Publish 与未完成的 loan 争用同一个 seq/槽位：发布成功说明槽位已经
            // 是新内容，这笔 loan 立刻作废，否则用户会 Commit 出一帧混合数据。
            guard_->active.store(0, std::memory_order_release);
            detail::Counters().invalidated.fetch_add(1, std::memory_order_relaxed);
        }
        return st;
    }

    // ---------------------------------------------------------------- 写侧零拷贝

    /// 预留一个槽位直接写入（发布侧零拷贝）。
    ///
    /// 成功时返回的 `Loan` 持有段内载荷的可写指针：写进去的字节就是读者将看到的
    /// 字节，**不经过任何 memcpy**。写完调用 `Commit` 发布；不要就 `Discard`
    /// （或直接让 `Loan` 析构，等价于 Discard）。
    ///
    /// 失败返回 nullopt：载荷超限 / 环满（仅 kQueue）/ 已有一笔未完成的 loan /
    /// 句柄无效。需要区分原因时用 `LoanSlotEx`。
    ///
    /// 同一 Publisher 同时只允许一笔未完成的 loan——序号只能从 latest_seq 推导，
    /// 两笔并存的 loan 会算出同一个槽位（docs/26-loan.md §4）。
    std::optional<Loan> LoanSlot(size_t size) {
        // 用局部 Loan 再包进 optional：直接 optional.emplace() + &*out 会让
        // GCC 13 -O2 的 -Wmaybe-uninitialized 在 optional 的内部指针运算上误报
        // （Loan 的成员都有 NSDMI）。这条路径只在成功时构造，局部对象更直接。
        Loan out;
        if (LoanSlotEx(size, &out) != dp::LoanStatus::kOk)
            return std::nullopt;
        return out;
    }

    /// `LoanSlot` 的显式版本：返回具体状态，不用猜 nullopt 的含义。
    /// `out` 上若已有一笔未完成的 loan，会先被放弃（RAII 语义）。
    ///
    /// **认证通道上恒返回 `kInvalidArgument`**：标签必须覆盖最终字节，而
    /// `Publisher::Loan` 在 Commit 时没有"写了多少载荷"的信息（它发布整个槽位），
    /// 所以无法在不回读载荷的前提下签出一帧。要么走 `Publish`（多一次 memcpy），
    /// 要么给 Loan 增加显式长度——那是另一个 API 变更，见 docs/72 §6。
    dp::LoanStatus LoanSlotEx(size_t size, Loan* out) {
        if (out == nullptr)
            return dp::LoanStatus::kInvalidArgument;
        *out = Loan{};
        if (!ring_ || !guard_)
            return dp::LoanStatus::kNotInitialized;
        if (opts_.encrypt)
            return dp::LoanStatus::kInvalidArgument;
        if (opts_.auth != e2e::AuthMode::kNone && !opts_.header)
            return dp::LoanStatus::kInvalidArgument;
        if (opts_.header && size > opts_.payload_bytes)
            return dp::LoanStatus::kPayloadTooLarge;

        // 先占"单笔"名额，再动环：否则同一 Publisher 上的两个线程可能同时进
        // BeginLoan，把同一个槽位各写一半。CAS 输掉的一方得到 kBusy，不是 UB。
        const uint64_t id = NextLoanId();
        uint64_t expected = 0;
        if (!guard_->active.compare_exchange_strong(expected, id, std::memory_order_acq_rel))
            return dp::LoanStatus::kBusy;

        dp::Overwrite policy = dp::Overwrite::kAllow;
        if (opts_.delivery == Delivery::kQueue) {
            policy = dp::Overwrite::kForbid;
        } else if (opts_.delivery == Delivery::kDropOldest) {
            policy = dp::Overwrite::kDropOldest;
        }
        dp::WriteLoan write;
        const dp::LoanStatus st = ring_->BeginLoan(size, policy, &write);
        if (st != dp::LoanStatus::kOk) {
            guard_->active.store(0, std::memory_order_release);
            return st;  // kPayloadTooLarge / kFull / kNotInitialized
        }

        out->write_ = write;
        // 调用方声明的长度。短于槽位时 Commit 只清尾，不再在 BeginLoan 里清整槽。
        out->payload_len_ = size;
        if (opts_.header) {
            std::memset(write.data, 0, write.capacity);
            out->data = write.data + detail::kMessageHeaderBytes;
            out->capacity = size;
        } else {
            out->data = write.data;
            out->capacity = write.capacity;
        }
        out->seq_ = write.seq;
        out->generation_ = id;
        out->ring_ = ring_.get();
        out->guard_ = guard_;
        out->active_ = true;
        detail::Counters().created.fetch_add(1, std::memory_order_relaxed);
        return dp::LoanStatus::kOk;
    }

    /// 提交：把刚预留的槽位发布出去（写稳定标记 + 推进 seq + 通知读者）。
    /// 之后 `loan` 失效（`valid()` 为 false）；重复提交返回 false。
    bool Commit(Loan& loan) { return CommitEx(loan) == dp::LoanStatus::kOk; }

    /// C ABI 的 loan 提交整槽：`size` 只约束调用方打算写多少，帧长度仍是槽位。
    /// 无消息头的定长槽若按短长度清尾，调用方写进 `capacity` 的后半段会被抹掉。
    dp::LoanStatus CommitWholeSlot(Loan& loan) {
        if (loan.active_) {
            loan.payload_len_ = loan.capacity;
        }
        return CommitEx(loan);
    }

    dp::LoanStatus CommitEx(Loan& loan) {
        if (!loan.active_)
            return dp::LoanStatus::kStale;
        if (loan.guard_ == nullptr || !loan.guard_->alive.load(std::memory_order_acquire)) {
            loan.active_ = false;
            return dp::LoanStatus::kOwnerGone;
        }
        if (loan.guard_.get() != guard_.get()) {
            // 别的 Publisher 的句柄（含"同名通道销毁后重建"这种最难查的情形）。
            // 只比 shared_ptr 身份，**不解引用**它带来的 Ring。
            detail::Counters().stale.fetch_add(1, std::memory_order_relaxed);
            return dp::LoanStatus::kStale;
        }

        uint64_t expected = loan.generation_;
        if (!loan.guard_->active.compare_exchange_strong(expected, 0, std::memory_order_acq_rel)) {
            detail::Counters().stale.fetch_add(1, std::memory_order_relaxed);
            return dp::LoanStatus::kStale;  // 重复提交 / 已被 Discard / 被 Publish 作废
        }
        loan.active_ = false;
        loan.data = nullptr;
        loan.capacity = 0;

        size_t commit_len = loan.payload_len_;
        if (opts_.header && loan.write_.data != nullptr) {
            detail::MessageHeader header;
            if (opts_.now_ns != nullptr) {
                header.t_capture_ns = opts_.now_ns();
            } else {
                header.t_capture_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
            }
            header.clock_id = opts_.clock_id;
            header.payload_len = static_cast<uint32_t>(loan.payload_len_);
            header.seq = ++header_seq_;
            std::memcpy(loan.write_.data, &header, detail::kMessageHeaderBytes);
            commit_len = detail::kMessageHeaderBytes + loan.payload_len_;
        }
        if (opts_.auth != e2e::AuthMode::kNone && opts_.header && loan.write_.data != nullptr) {
            if (!auth_.ok() || seal_buffer_.size() < commit_len + auth_.TagSize()) {
                return dp::LoanStatus::kNotInitialized;
            }
            std::memcpy(seal_buffer_.data(), loan.write_.data, commit_len);
            if (!auth_.SealBytes(seal_buffer_.data(), commit_len)) {
                ++seal_failures_;
                return dp::LoanStatus::kInvalidArgument;
            }
            std::memcpy(loan.write_.data, seal_buffer_.data(), commit_len + auth_.TagSize());
            commit_len += auth_.TagSize();
        }
        const dp::LoanStatus st = ring_ != nullptr ? ring_->CommitLoan(loan.write_, commit_len)
                                                   : dp::LoanStatus::kNotInitialized;
        if (st == dp::LoanStatus::kOk) {
            NotePublished();
            detail::Counters().committed.fetch_add(1, std::memory_order_relaxed);
        }
        else
            detail::Counters().stale.fetch_add(1, std::memory_order_relaxed);
        return st;
    }

    /// 放弃：槽位作废，不推进 seq，读者读不到这一帧。幂等（重复调用无副作用）。
    void Discard(Loan& loan) { loan.Abandon(); }

    /// 是否有一笔未完成的 loan（诊断 / 断言用）。
    bool pending_loan() const {
        return guard_ != nullptr && guard_->active.load(std::memory_order_relaxed) != 0;
    }

    /// 进程内累计的 loan 计数（跨通道、跨 Publisher，不跨进程）。
    struct LoanStats {
        uint64_t created = 0;
        uint64_t committed = 0;
        uint64_t discarded = 0;    // 显式 Discard + 析构自动放弃
        uint64_t abandoned = 0;    // Publisher 析构时仍未完成（泄漏）
        uint64_t leaked = 0;       // Loan 比 Publisher 活得久
        uint64_t invalidated = 0;  // 被 Publish 作废
        uint64_t stale = 0;        // 提交被拒
    };

    static LoanStats loan_stats() noexcept {
        const auto& c = detail::Counters();
        LoanStats s;
        s.created = c.created.load(std::memory_order_relaxed);
        s.committed = c.committed.load(std::memory_order_relaxed);
        s.discarded = c.discarded.load(std::memory_order_relaxed);
        s.abandoned = c.abandoned.load(std::memory_order_relaxed);
        s.leaked = c.leaked.load(std::memory_order_relaxed);
        s.invalidated = c.invalidated.load(std::memory_order_relaxed);
        s.stale = c.stale.load(std::memory_order_relaxed);
        return s;
    }

    /// 泄漏诊断：Publisher 被销毁时还没提交的 loan 笔数（进程内累计）。
    static uint64_t abandoned_loans() noexcept {
        return detail::Counters().abandoned.load(std::memory_order_relaxed);
    }

    uint64_t published() const { return ring_ ? ring_->latest_seq() : 0; }
    size_t subscribers() const { return ring_ ? ring_->attached_readers() : 0; }
    const std::string& name() const { return opts_.name; }
    size_t payload_bytes() const { return opts_.payload_bytes; }
    Delivery delivery() const { return opts_.delivery; }
    bool header_enabled() const { return opts_.header; }
    bool valid() const { return ring_ != nullptr; }

    dp::Ring* ring() { return ring_.get(); }

private:
    /// 认证通道的发布：`e2e::Seal`（写 12 B 头 + CRC）→ `Authenticator::Seal`
    /// （追加 tag）→ 整帧进环。
    ///
    /// 为什么保留 CRC（而不是"反正有 MAC"）：这一帧仍然是**合法的 e2e 帧**，
    /// 抓包/录制/离线工具与未来"先 CRC 预筛再 MAC"都能用；代价只有一次 CRC
    /// （1 KB 约 98 ns，是 SipHash 370 ns 的 ~1/4），而读端**不算 CRC**
    /// （MAC 已覆盖，见 docs/72 §5 的决策）。
    dp::PublishStatus PublishEncrypted(const void* data, size_t len, dp::Overwrite policy) {
        if (encrypt_buffer_.size() != slot_bytes_ || slot_bytes_ < 8 || len > opts_.payload_bytes) {
            return dp::PublishStatus::kPayloadTooLarge;
        }
        std::memset(encrypt_buffer_.data(), 0, encrypt_buffer_.size());
        if (opts_.header) {
            detail::MessageHeader header;
            if (opts_.now_ns != nullptr) {
                header.t_capture_ns = opts_.now_ns();
            } else {
                header.t_capture_ns = static_cast<uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
            }
            header.clock_id = opts_.clock_id;
            header.payload_len = static_cast<uint32_t>(len);
            header.seq = ++header_seq_;
            std::memcpy(encrypt_buffer_.data(), &header, detail::kMessageHeaderBytes);
            if (len != 0 && data != nullptr) {
                std::memcpy(encrypt_buffer_.data() + detail::kMessageHeaderBytes, data, len);
            }
        } else if (len != 0 && data != nullptr) {
            std::memcpy(encrypt_buffer_.data(), data, len);
        }
        const size_t user_bytes = slot_bytes_ - 8;
        const uint64_t seq = ring_->latest_seq();
        detail::EncryptKeystreamXor(encrypt_key_, encrypt_buffer_.data(), user_bytes, seq);
        const uint64_t tag = e2e::SipHash24(encrypt_key_, 16, encrypt_buffer_.data(), user_bytes);
        std::memcpy(encrypt_buffer_.data() + user_bytes, &tag, 8);
        return ring_->Publish(encrypt_buffer_.data(), slot_bytes_, policy);
    }

    dp::PublishStatus PublishAuthenticated(const void* data, size_t len, dp::Overwrite policy) {
        if (!auth_.ok() || seal_buffer_.size() != slot_bytes_)
            return dp::PublishStatus::kNotInitialized;
        if (len > opts_.payload_bytes)
            return dp::PublishStatus::kPayloadTooLarge;
        // 序号取环当前的 latest_seq：tag 覆盖它，所以攻击者改不了；通道层不做
        // 新鲜性判断（没有 Checker），它只是给日志/抓包一个可对照的序号。
        const uint32_t seq = static_cast<uint32_t>(ring_->latest_seq());
        const size_t body = e2e::Seal(seal_buffer_.data(), seal_buffer_.size(), data, len,
                                      detail::AuthDataId(opts_.name), seq);
        if (body == 0) {
            // 载荷超过 16 位长度上限 / 空指针：已经在上面挡过一次，这里是兜底。
            ++seal_failures_;
            return dp::PublishStatus::kPayloadTooLarge;
        }
        if (!auth_.Seal(seal_buffer_.data(), body)) {
            ++seal_failures_;  // 形状不自洽 / 对象无效：装配问题，绝不发半截帧
            return dp::PublishStatus::kNotInitialized;
        }
        return ring_->Publish(seal_buffer_.data(), body + auth_.TagSize(), policy);
    }

    void NotePublished() {
        if (!opts_.notify || ring_ == nullptr) {
            return;
        }
        if (ring_->ArmNotify()) {
            pal::FutexWake(ring_->NotifyWord());
            notify_.Signal();
        }
    }

    /// 关掉存活记录并结算未完成的 loan。析构与移动赋值共用。
    void ReleaseGuard() {
        if (!guard_)
            return;
        // 先置 dead 再结算：Loan 的析构看到 dead 就不会再碰 Ring（成员销毁在
        // 函数体之后，所以此时 ring_ 还活着，但没必要依赖这个顺序）。
        guard_->alive.store(false, std::memory_order_release);
        if (guard_->active.exchange(0, std::memory_order_acq_rel) != 0)
            detail::Counters().abandoned.fetch_add(1, std::memory_order_relaxed);
    }

    uint64_t NextLoanId() {
        for (;;) {
            const uint64_t id = guard_->last_id.fetch_add(1, std::memory_order_relaxed) + 1;
            if (id != 0)  // 回绕时跳过 0：0 是"没有 loan"
                return id;
        }
    }

    ChannelOptions opts_;
    pal::ShmSegment seg_;
    std::unique_ptr<dp::Ring> ring_;
    std::shared_ptr<detail::LoanGuard> guard_;
    bool reclaimed_ = false;

    /// 认证（kNone 时 auth_.ok() 为 true、TagSize 为 0、seal_buffer_ 为空）。
    e2e::Authenticator auth_;
    size_t slot_bytes_ = 0;
    std::vector<uint8_t> seal_buffer_;  // 只用于认证通道；Create 时一次性分配
    std::vector<uint8_t> header_buffer_;
    std::vector<uint8_t> encrypt_buffer_;
    uint8_t encrypt_key_[16]{};
    uint64_t header_seq_ = 0;
    uint64_t seal_failures_ = 0;
    uint64_t oversize_ = 0;
    pal::Notifier notify_;
    bool logical_hold_ = false;
    bool releasing_hold_ = false;
    bool held_pending_ = false;
    size_t held_len_ = 0;
    std::vector<uint8_t> held_bytes_;
    std::function<bool(const void*, size_t)> publish_hook_;

    dp::PublishStatus PublishHeaderAuthenticated(const void* data, size_t len, dp::Overwrite policy) {
        if (!auth_.ok() || seal_buffer_.size() != slot_bytes_) {
            return dp::PublishStatus::kNotInitialized;
        }
        if (len > opts_.payload_bytes ||
            detail::kMessageHeaderBytes + len > e2e::kMaxPayloadSize) {
            ++oversize_;
            return dp::PublishStatus::kPayloadTooLarge;
        }
        if (header_buffer_.size() < detail::kMessageHeaderBytes + len) {
            return dp::PublishStatus::kPayloadTooLarge;
        }
        detail::MessageHeader header;
        if (opts_.now_ns != nullptr) {
            header.t_capture_ns = opts_.now_ns();
        } else {
            header.t_capture_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }
        header.clock_id = opts_.clock_id;
        header.payload_len = static_cast<uint32_t>(len);
        header.seq = ++header_seq_;
        std::memcpy(header_buffer_.data(), &header, detail::kMessageHeaderBytes);
        if (len != 0 && data != nullptr) {
            std::memcpy(header_buffer_.data() + detail::kMessageHeaderBytes, data, len);
        }
        const size_t covered = detail::kMessageHeaderBytes + len;
        if (covered + auth_.TagSize() > seal_buffer_.size()) {
            ++seal_failures_;
            return dp::PublishStatus::kPayloadTooLarge;
        }
        std::memcpy(seal_buffer_.data(), header_buffer_.data(), covered);
        if (!auth_.SealBytes(seal_buffer_.data(), covered)) {
            ++seal_failures_;
            return dp::PublishStatus::kNotInitialized;
        }
        return ring_->Publish(seal_buffer_.data(), covered + auth_.TagSize(), policy);
    }

    dp::PublishStatus PublishHeadered(const void* data, size_t len, dp::Overwrite policy) {
        if (len > opts_.payload_bytes || header_buffer_.size() < detail::kMessageHeaderBytes + len) {
            return dp::PublishStatus::kPayloadTooLarge;
        }
        detail::MessageHeader header;
        if (opts_.now_ns != nullptr) {
            header.t_capture_ns = opts_.now_ns();
        } else {
            header.t_capture_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
        }
        header.clock_id = opts_.clock_id;
        header.payload_len = static_cast<uint32_t>(len);
        header.seq = ++header_seq_;
        std::memcpy(header_buffer_.data(), &header, detail::kMessageHeaderBytes);
        if (len != 0 && data != nullptr) {
            std::memcpy(header_buffer_.data() + detail::kMessageHeaderBytes, data, len);
        }
        return ring_->Publish(header_buffer_.data(), detail::kMessageHeaderBytes + len, policy);
    }
};

/// 订阅端。每个订阅者独占一个线程。
class Subscriber {
public:
    Subscriber() = default;

    /// 析构时归还读者槽位。不归还的话，反复创建/销毁订阅者会耗尽
    /// max_subscribers（槽位只能靠租约超时回收）。
    ///
    /// 注意 `attached_`：Open 失败时 `reader_` 还是默认值 0，
    /// 若无条件 detach 会把**别人的** 0 号槽释放掉——失败的 Open 必须无副作用。
    ~Subscriber() { Close(); }

    Subscriber(Subscriber&& other) noexcept {
        opts_ = std::move(other.opts_);
        seg_ = std::move(other.seg_);
        ring_ = std::move(other.ring_);
        reader_ = other.reader_;
        attached_ = other.attached_;
        auth_ = other.auth_;
        slot_bytes_ = other.slot_bytes_;
        read_buffer_ = std::move(other.read_buffer_);
        accepted_ = other.accepted_.load(std::memory_order_relaxed);
        rejected_bad_tag_ = other.rejected_bad_tag_.load(std::memory_order_relaxed);
        rejected_bad_length_ = other.rejected_bad_length_.load(std::memory_order_relaxed);
        poison_after_ = other.poison_after_;
        consecutive_bad_ = other.consecutive_bad_;
        header_buffer_ = std::move(other.header_buffer_);
        encrypt_buffer_ = std::move(other.encrypt_buffer_);
        std::memcpy(encrypt_key_, other.encrypt_key_, 16);
        last_header_ = other.last_header_;
        deadline_misses_ = other.deadline_misses_;
        lifespan_drops_ = other.lifespan_drops_;
        chain_deadline_misses_ = other.chain_deadline_misses_;
        last_deliver_ns_ = other.last_deliver_ns_;
        frozen_ = other.frozen_;
        freeze_ok_ = other.freeze_ok_;
        freeze_consumed_ = other.freeze_consumed_;
        freeze_borrowed_ = other.freeze_borrowed_;
        freeze_len_ = other.freeze_len_;
        freeze_seq_ = other.freeze_seq_;
        freeze_buf_ = std::move(other.freeze_buf_);
        borrowed_ = other.borrowed_;
        pending_ = other.pending_;
        pending_seq_ = other.pending_seq_;
        notify_ = std::move(other.notify_);
        other.attached_ = false;
        other.borrowed_ = false;
        other.pending_ = false;
        other.poison_after_ = 0;
        other.consecutive_bad_ = 0;
        other.deadline_misses_ = 0;
        other.lifespan_drops_ = 0;
        other.chain_deadline_misses_ = 0;
        other.frozen_ = false;
        other.freeze_ok_ = false;
        other.freeze_consumed_ = false;
        other.freeze_borrowed_ = false;
    }

    Subscriber& operator=(Subscriber&& other) noexcept {
        if (this != &other) {
            Close();
            opts_ = std::move(other.opts_);
            seg_ = std::move(other.seg_);
            ring_ = std::move(other.ring_);
            reader_ = other.reader_;
            attached_ = other.attached_;
            auth_ = other.auth_;
            slot_bytes_ = other.slot_bytes_;
            read_buffer_ = std::move(other.read_buffer_);
            accepted_ = other.accepted_.load(std::memory_order_relaxed);
            rejected_bad_tag_ = other.rejected_bad_tag_.load(std::memory_order_relaxed);
            rejected_bad_length_ = other.rejected_bad_length_.load(std::memory_order_relaxed);
            poison_after_ = other.poison_after_;
            consecutive_bad_ = other.consecutive_bad_;
            header_buffer_ = std::move(other.header_buffer_);
            encrypt_buffer_ = std::move(other.encrypt_buffer_);
            std::memcpy(encrypt_key_, other.encrypt_key_, 16);
            last_header_ = other.last_header_;
            deadline_misses_ = other.deadline_misses_;
            lifespan_drops_ = other.lifespan_drops_;
            chain_deadline_misses_ = other.chain_deadline_misses_;
            last_deliver_ns_ = other.last_deliver_ns_;
            frozen_ = other.frozen_;
            freeze_ok_ = other.freeze_ok_;
            freeze_consumed_ = other.freeze_consumed_;
            freeze_borrowed_ = other.freeze_borrowed_;
            freeze_len_ = other.freeze_len_;
            freeze_seq_ = other.freeze_seq_;
            freeze_buf_ = std::move(other.freeze_buf_);
            borrowed_ = other.borrowed_;
            pending_ = other.pending_;
            pending_seq_ = other.pending_seq_;
            notify_ = std::move(other.notify_);
            other.attached_ = false;
            other.borrowed_ = false;
            other.pending_ = false;
            other.poison_after_ = 0;
            other.consecutive_bad_ = 0;
            other.deadline_misses_ = 0;
            other.lifespan_drops_ = 0;
            other.chain_deadline_misses_ = 0;
            other.frozen_ = false;
            other.freeze_ok_ = false;
            other.freeze_consumed_ = false;
            other.freeze_borrowed_ = false;
        }
        return *this;
    }

    Subscriber(const Subscriber&) = delete;
    Subscriber& operator=(const Subscriber&) = delete;

    /// 显式归还槽位（析构时自动调用）。调用后本对象不再可用。
    void Close() {
        if (ring_ && attached_) {
            ring_->DetachReader(reader_);
            attached_ = false;
        }
    }

    /// 应用订阅者。只占用 `[0, max_subscribers)`，满了就失败，不会去抢调试槽。
    static std::optional<Subscriber> Open(const ChannelOptions& opts,
                                          std::string* error = nullptr) {
        return OpenSeat(opts, false, error);
    }

    /// 调试读者。只占用预留的尾部槽位，读路径固定按最新一帧采样（不排空 queue）。
    /// 槽位用完返回空；析构或 `Close` 之后名额可以再挂。
    static std::optional<Subscriber> OpenDebug(const ChannelOptions& opts,
                                               std::string* error = nullptr) {
        ChannelOptions sample = opts;
        sample.delivery = Delivery::kLatest;
        return OpenSeat(sample, true, error);
    }

    /// 打开订阅端（只映射已存在的段，不建段）。
    ///
    /// `error`（可选）拿到能直接定位的失败原因：认证通道上最常见的是"对端 auth
    /// 与本端不同"——本函数会从段头记录的槽位大小反推对端模式（`InferPeerAuth`），
    /// 于是"一端开、一端没开"在**第一帧之前**就被点名，而不是表现成"能跑但一帧
    /// 都收不到"（docs/72 §4）。
    static std::optional<Subscriber> OpenSeat(const ChannelOptions& opts, bool debug,
                                              std::string* error) {
        if (error != nullptr) {
            error->clear();
        }
        // 参数必须先校验：dp::Ring 的构造对非法参数是 abort，跨进程打开时
        // 一个手滑的 depth=3 会把整个进程带走。
        if (opts.name.empty() || !detail::PowerOfTwo(opts.depth) || opts.payload_bytes == 0 ||
            opts.max_subscribers == 0) {
            return std::nullopt;
        }

        const size_t slot_bytes = detail::SlotBytes(opts);
        if (slot_bytes == 0 ||
            (opts.auth != e2e::AuthMode::kNone && opts.payload_bytes > e2e::kMaxPayloadSize)) {
            if (error != nullptr) {
                *error = detail::AuthConfigText(opts);
            }
            return std::nullopt;
        }
        if (opts.encrypt && (opts.encrypt_key == nullptr || opts.encrypt_key_size < 16)) {
            if (error != nullptr) {
                *error = "通道 \"" + opts.name + "\" 打开 encrypt 但没有 16 B 密钥";
            }
            return std::nullopt;
        }
        if (opts.encrypt && opts.auth != e2e::AuthMode::kNone) {
            if (error != nullptr) {
                *error = "通道 \"" + opts.name + "\" 不能同时打开 encrypt 与帧认证";
            }
            return std::nullopt;
        }
        e2e::Authenticator auth = detail::MakeAuthenticator(opts);
        if (!auth.ok()) {
            if (error != nullptr) {
                *error = detail::AuthConfigText(opts);
            }
            return std::nullopt;
        }

        // 与 Publisher::Create 同一套布局：CRC 数组在载荷之后，开关参与段长。
        // 段长含调试读者页；应用读者数仍是 opts.max_subscribers。
        const bool integrity = opts.integrity == Integrity::kOn;
        const size_t segment_readers = dp::WithDebugReaders(opts.max_subscribers);
        const size_t bytes =
            dp::Ring::RequiredBytes(opts.depth, slot_bytes, segment_readers, integrity, opts.hugepage);
        auto seg = pal::ShmSegment::Open(detail::SegmentName(opts.name), bytes, opts.hugepage);
        if (!seg.has_value()) {
            // 段比本端期望的小（对端没开认证 / 模式更小）：探测真实布局再说话。
            if (error != nullptr) {
                *error = detail::ProbePeerLayout(opts, slot_bytes);
                if (error->empty()) {
                    *error = "通道 \"" + opts.name + "\" 的段不存在或尺寸不足（本端 auth=" +
                             std::string(e2e::AuthModeName(opts.auth)) + " 期望槽位 " +
                             std::to_string(slot_bytes) +
                             " B）：发布者进程还没 Build？或两端 auth 不同（docs/72 §4）";
                }
            }
            return std::nullopt;
        }

        // 布局必须与**段头记录的实际布局**比对。
        // 只用本地算出的 layout_ 去比是恒真的——那正是之前的 bug。
        const auto info = dp::Ring::Inspect(seg->data(), seg->size());
        if (!info.valid)
            return std::nullopt;
        if (info.slot_count != opts.depth || info.slot_size != slot_bytes ||
            info.max_readers != segment_readers || info.app_readers != opts.max_subscribers ||
            info.integrity != integrity) {
            if (error != nullptr) {
                *error = detail::LayoutMismatchText(opts, slot_bytes, info.slot_count,
                                                    info.slot_size, info.max_readers);
                if (info.integrity != integrity) {
                    *error += detail::IntegrityMismatchText(opts, info.integrity);
                }
            }
            return std::nullopt;
        }

        Subscriber s;
        {
            auto probe = std::make_unique<dp::Ring>(seg->data(), seg->size(), opts.depth, slot_bytes,
                                                    segment_readers,
                                                    /*init=*/false, /*writer_pid=*/0, integrity,
                                                    opts.max_subscribers, opts.hugepage);
            if (!probe->initialized() || probe->notify_enabled() != opts.notify) {
                if (error != nullptr) {
                    *error = "通道 \"" + opts.name + "\" 的 notify 两端不一致";
                }
                return std::nullopt;
            }
        }
        s.opts_ = opts;
        s.seg_ = std::move(*seg);
        s.ring_ = std::make_unique<dp::Ring>(s.seg_.data(), s.seg_.size(), opts.depth, slot_bytes,
                                             segment_readers,
                                             /*init=*/false, /*writer_pid=*/0, integrity,
                                             opts.max_subscribers, opts.hugepage);
        if (!s.ring_->initialized())
            return std::nullopt;

        auto id = debug ? s.ring_->AttachDebugReader() : s.ring_->AttachReader();
        if (!id.has_value())
            return std::nullopt;
        s.reader_ = *id;
        s.attached_ = true;
        if (opts.replay_retained && !debug) {
            s.ring_->RewindToRetained(s.reader_);
        }
        s.auth_ = auth;
        s.slot_bytes_ = slot_bytes;
        s.opts_.auth_key = nullptr;  // 同上：密钥只活在 Authenticator 里
        s.opts_.auth_key_size = 0;
        s.opts_.auth_prev_key = nullptr;
        s.opts_.auth_prev_key_size = 0;
        s.poison_after_ = opts.poison_after;
        if (opts.header) {
            s.header_buffer_.resize(slot_bytes);
        }
        if (opts.auth != e2e::AuthMode::kNone) {
            s.read_buffer_.resize(slot_bytes);
            if (s.read_buffer_.size() != slot_bytes)
                return std::nullopt;
        }
        if (opts.encrypt) {
            std::memcpy(s.encrypt_key_, opts.encrypt_key, 16);
            s.encrypt_buffer_.resize(slot_bytes);
            s.opts_.encrypt_key = nullptr;
            s.opts_.encrypt_key_size = 0;
        }
        if (opts.notify) {
            auto note = pal::Notifier::Open("keel.nt." + detail::SegmentName(opts.name));
            if (!note.has_value()) {
                if (error != nullptr) {
                    *error = "通道 \"" + opts.name + "\" 的唤醒信号量打不开";
                }
                return std::nullopt;
            }
            s.notify_ = std::move(*note);
        }
        const dp::RingLayout layout =
            dp::ComputeLayout(opts.depth, slot_bytes, segment_readers, integrity, opts.hugepage);
        const size_t marks_len = layout.off_payload - layout.off_marks;
        const size_t payload_len = opts.depth * slot_bytes;
        bool protected_ok = s.seg_.Protect(layout.off_marks, marks_len, true) &&
                            s.seg_.Protect(layout.off_payload, payload_len, true);
        if (integrity && layout.off_crc != 0) {
            const size_t crc_len = layout.total_bytes - layout.off_crc;
            protected_ok = protected_ok && s.seg_.Protect(layout.off_crc, crc_len, true);
        }
        for (size_t i = 0; protected_ok && i < segment_readers; ++i) {
            if (i == s.reader_) {
                continue;
            }
            protected_ok = s.seg_.Protect(layout.off_readers + i * dp::detail::kReaderStride,
                                          dp::detail::kReaderStride, true);
        }
        if (!protected_ok) {
            if (error != nullptr) {
                *error = "通道 \"" + opts.name + "\" 的订阅端只读映射失败";
            }
            return std::nullopt;
        }
        return s;
    }

    /// 等到一次合并唤醒，然后按原语义 Read。notify 关闭时直接 Read。
    dp::ReadStatus Wait(uint64_t timeout_ns, void* out, size_t out_len, uint64_t* out_seq = nullptr,
                        size_t* out_bytes = nullptr) {
        if (!opts_.notify) {
            return Read(out, out_len, out_seq, out_bytes);
        }
        if (!notify_.Wait(timeout_ns)) {
            return dp::ReadStatus::kEmpty;
        }
        if (ring_ != nullptr) {
            ring_->ClearNotify();
        }
        return Read(out, out_len, out_seq, out_bytes);
    }

    /// 拷出读取。按通道投递语义分派：
    ///   kLatest → 读最新一条（慢读者平滑跳过中间帧）
    ///   kQueue  → 按序读下一条（被覆盖的帧返回 kTorn）
    ///
    /// 认证通道上：`out_len` 必须 >= `payload_bytes`（与 kNone 路径同口径，保证
    /// 帧不会因为"读完才发现装不下"而丢），返回的是**验签通过后的载荷**。
    /// 验签失败返回 `kTorn`（帧不可用）并把 `auth_rejections()` 加一：调用方按
    /// "这一帧不能交付"处理，绝不要把它当成"没有新帧"（kEmpty）重试。
    /// `out_bytes`（可选）：实际写进 `out` 的字节数。
    ///   - 认证通道：帧里声明的**载荷长度**（可以小于 `payload_bytes`，0 合法）；
    ///   - kNone 通道：`slot_bytes`（= `payload_bytes`；环里没有长度字段，交出来
    ///     的就是整个槽位），与加认证之前完全一致。
    bool poisoned() const { return ring_ != nullptr && ring_->poisoned(); }

    /// 等到 notify 或超时。不消费帧。notify 关闭时查 HasUnread，不睡固定切片。
    bool WaitNotify(uint64_t timeout_ns) {
        if (HasUnread()) {
            return true;
        }
        if (opts_.notify) {
            bool woke = false;
            if (ring_ != nullptr) {
                woke = pal::FutexWait(ring_->NotifyWord(), 0, timeout_ns);
            }
            if (!woke && !HasUnread()) {
                woke = notify_.Wait(timeout_ns);
            }
            if (ring_ != nullptr) {
                ring_->ClearNotify();
            }
            return HasUnread() || woke;
        }
        const uint64_t start = pal::MonotonicNs();
        while (!HasUnread()) {
            if (timeout_ns == 0 || pal::MonotonicNs() - start >= timeout_ns) {
                break;
            }
            std::this_thread::yield();
        }
        return HasUnread();
    }

    /// 有尚未消费的帧。不推进游标，给跨进程门控等待用。
    bool HasUnread() const {
        if (!ring_ || !attached_) {
            return false;
        }
        return ring_->reader_cursor(reader_) < ring_->latest_seq();
    }

    bool header_enabled() const { return opts_.header; }

    /// 最近一次成功 Read 的消息头。header 关闭时全 0。
    const detail::MessageHeader& last_header() const { return last_header_; }

    uint64_t deadline_misses() const { return deadline_misses_; }
    uint64_t lifespan_drops() const { return lifespan_drops_; }
    uint64_t chain_deadline_misses() const { return chain_deadline_misses_; }

    /// 交付前的 lifespan 丢弃。返回 false 表示这一帧已丢掉，调用方应再读下一帧。
    bool KeepDelivered() { return AcceptDelivered(); }

    /// LET 读时冻结：本拍只交付 tick 开始时已经在环里的下一帧。
    void BeginLetFreeze() {
        frozen_ = false;
        freeze_ok_ = false;
        freeze_consumed_ = false;
        freeze_borrowed_ = false;
        freeze_len_ = 0;
        freeze_seq_ = 0;
        if (opts_.payload_bytes == 0) {
            frozen_ = true;
            return;
        }
        freeze_buf_.resize(opts_.payload_bytes);
        for (int attempt = 0; attempt < 64; ++attempt) {
            size_t n = 0;
            const dp::ReadStatus status =
                ReadNext(freeze_buf_.data(), freeze_buf_.size(), &freeze_seq_, &n);
            if (status != dp::ReadStatus::kOk) {
                frozen_ = true;
                return;
            }
            freeze_len_ = n;
            if (AcceptDelivered()) {
                freeze_ok_ = true;
                frozen_ = true;
                return;
            }
        }
        frozen_ = true;
    }

    void EndLetFreeze() {
        frozen_ = false;
        freeze_ok_ = false;
        freeze_consumed_ = false;
        freeze_borrowed_ = false;
    }

    dp::ReadStatus Read(void* out, size_t out_len, uint64_t* out_seq = nullptr,
                        size_t* out_bytes = nullptr) {
        if (!ring_)
            return dp::ReadStatus::kNotInitialized;
        if (ring_->poisoned())
            return dp::ReadStatus::kPoisoned;
        NoteActivity();
        if (serving_frozen_) {
            return CopyServed(out, out_len, out_seq, out_bytes);
        }
        if (frozen_) {
            return CopyFrozen(out, out_len, out_seq, out_bytes);
        }
        const bool latest = opts_.delivery == Delivery::kLatest;
        for (int attempt = 0; attempt < 64; ++attempt) {
            const dp::ReadStatus status =
                ReadDispatched(latest, out, out_len, out_seq, out_bytes);
            if (status != dp::ReadStatus::kOk) {
                return status;
            }
            if (!AcceptDelivered()) {
                continue;
            }
            return dp::ReadStatus::kOk;
        }
        return dp::ReadStatus::kEmpty;
    }

    dp::ReadStatus ReadDispatched(bool latest, void* out, size_t out_len, uint64_t* out_seq,
                                  size_t* out_bytes) {
        if (opts_.encrypt) {
            return ReadEncrypted(latest, out, out_len, out_seq, out_bytes);
        }
        if (opts_.header && opts_.auth != e2e::AuthMode::kNone) {
            return ReadHeaderAuthenticated(out, out_len, out_seq, out_bytes, latest);
        }
        if (opts_.header) {
            return ReadHeadered(out, out_len, out_seq, out_bytes, latest);
        }
        if (opts_.auth != e2e::AuthMode::kNone)
            return ReadAuthenticated(out, out_len, out_seq, out_bytes,
                                     opts_.delivery == Delivery::kLatest);
        if (opts_.delivery == Delivery::kLatest)
            return ReadPlain(/*latest=*/true, out, out_len, out_seq, out_bytes);
        return ReadPlain(/*latest=*/false, out, out_len, out_seq, out_bytes);
    }

    /// 显式按序读下一条，忽略通道语义（kLatest 通道上也可用）。
    dp::ReadStatus ReadNext(void* out, size_t out_len, uint64_t* out_seq = nullptr,
                            size_t* out_bytes = nullptr) {
        if (!ring_)
            return dp::ReadStatus::kNotInitialized;
        if (ring_->poisoned())
            return dp::ReadStatus::kPoisoned;
        NoteActivity();
        if (serving_frozen_) {
            return CopyServed(out, out_len, out_seq, out_bytes);
        }
        if (opts_.encrypt)
            return ReadEncrypted(/*latest=*/false, out, out_len, out_seq, out_bytes);
        if (opts_.header && opts_.auth != e2e::AuthMode::kNone)
            return ReadHeaderAuthenticated(out, out_len, out_seq, out_bytes, /*latest=*/false);
        if (opts_.header)
            return ReadHeadered(out, out_len, out_seq, out_bytes, /*latest=*/false);
        if (opts_.auth != e2e::AuthMode::kNone)
            return ReadAuthenticated(out, out_len, out_seq, out_bytes, /*latest=*/false);
        return ReadPlain(/*latest=*/false, out, out_len, out_seq, out_bytes);
    }

    /// 显式读最新一条，忽略通道语义。
    dp::ReadStatus ReadLatest(void* out, size_t out_len, uint64_t* out_seq = nullptr,
                              size_t* out_bytes = nullptr) {
        if (!ring_)
            return dp::ReadStatus::kNotInitialized;
        if (ring_->poisoned())
            return dp::ReadStatus::kPoisoned;
        NoteActivity();
        if (serving_frozen_) {
            return CopyServed(out, out_len, out_seq, out_bytes);
        }
        if (opts_.encrypt)
            return ReadEncrypted(/*latest=*/true, out, out_len, out_seq, out_bytes);
        if (opts_.header && opts_.auth != e2e::AuthMode::kNone)
            return ReadHeaderAuthenticated(out, out_len, out_seq, out_bytes, /*latest=*/true);
        if (opts_.header)
            return ReadHeadered(out, out_len, out_seq, out_bytes, /*latest=*/true);
        if (opts_.auth != e2e::AuthMode::kNone)
            return ReadAuthenticated(out, out_len, out_seq, out_bytes, /*latest=*/true);
        return ReadPlain(/*latest=*/true, out, out_len, out_seq, out_bytes);
    }

    /// 原地借用（零拷贝）。借出期间钉住槽位，写者不能覆盖这一槽。
    ///
    /// 认证通道上先**原地验签**再交付：返回的指针指向载荷（跳过 12 B e2e 头），
    /// 长度是帧里声明的载荷长度。验签失败时归还槽位并返回 `kTorn` + 计数，
    /// 绝不把未认证的字节交出去。
    dp::ReadStatus Borrow(const void** out, size_t* out_len, uint64_t* out_seq = nullptr) {
        if (!ring_)
            return dp::ReadStatus::kNotInitialized;
        if (ring_->poisoned())
            return dp::ReadStatus::kPoisoned;
        NoteActivity();
        if (serving_frozen_) {
            if (!served_frozen_ || served_consumed_) {
                return dp::ReadStatus::kEmpty;
            }
            served_consumed_ = true;
            borrowed_ = true;
            if (out != nullptr) {
                *out = served_buf_.data();
            }
            if (out_len != nullptr) {
                *out_len = served_len_;
            }
            if (out_seq != nullptr) {
                *out_seq = served_seq_;
            }
            return dp::ReadStatus::kOk;
        }
        if (frozen_) {
            if (!freeze_ok_ || freeze_consumed_ || freeze_borrowed_) {
                return dp::ReadStatus::kEmpty;
            }
            freeze_borrowed_ = true;
            if (out != nullptr) {
                *out = freeze_buf_.data();
            }
            if (out_len != nullptr) {
                *out_len = freeze_len_;
            }
            if (out_seq != nullptr) {
                *out_seq = freeze_seq_;
            }
            borrowed_ = true;
            return dp::ReadStatus::kOk;
        }
        if (opts_.encrypt) {
            uint64_t seq = 0;
            size_t bytes = 0;
            const dp::ReadStatus st =
                ReadEncrypted(opts_.delivery == Delivery::kLatest, nullptr, 0, &seq, &bytes);
            if (st != dp::ReadStatus::kOk) {
                return st;
            }
            const uint8_t* payload = encrypt_buffer_.data();
            size_t payload_len = opts_.payload_bytes;
            if (opts_.header) {
                payload += detail::kMessageHeaderBytes;
                payload_len = last_header_.payload_len;
            }
            ServeFrozen(payload, payload_len, seq);
            served_consumed_ = true;
            borrowed_ = true;
            if (out != nullptr) {
                *out = served_buf_.data();
            }
            if (out_len != nullptr) {
                *out_len = served_len_;
            }
            if (out_seq != nullptr) {
                *out_seq = served_seq_;
            }
            return dp::ReadStatus::kOk;
        }
        for (int attempt = 0; attempt < 64; ++attempt) {
            dp::ReadStatus status = dp::ReadStatus::kEmpty;
            if (opts_.header && opts_.auth != e2e::AuthMode::kNone) {
                status = BorrowHeaderAuthenticated(out, out_len, out_seq);
            } else if (opts_.auth != e2e::AuthMode::kNone) {
                status = BorrowAuthenticated(out, out_len, out_seq);
            } else if (opts_.header) {
                status = BorrowHeadered(out, out_len, out_seq);
            } else {
                status = ring_->BorrowNext(reader_, out, out_len, out_seq);
            }
            if (status != dp::ReadStatus::kOk) {
                return status;
            }
            borrowed_ = true;
            if (!AcceptDelivered()) {
                Release();
                continue;
            }
            return dp::ReadStatus::kOk;
        }
        return dp::ReadStatus::kEmpty;
    }

    void ServeFrozen(const void* data, size_t len, uint64_t seq) {
        served_frozen_ = data != nullptr || len == 0;
        serving_frozen_ = true;
        served_consumed_ = false;
        served_seq_ = seq;
        served_len_ = len;
        served_buf_.clear();
        if (data != nullptr && len != 0) {
            served_buf_.assign(static_cast<const uint8_t*>(data),
                               static_cast<const uint8_t*>(data) + len);
        }
    }

    void ServeFrozenEmpty() {
        serving_frozen_ = true;
        served_frozen_ = false;
        served_consumed_ = false;
        served_len_ = 0;
        served_buf_.clear();
    }

    void ClearServeFrozen() {
        serving_frozen_ = false;
        served_frozen_ = false;
        served_consumed_ = false;
        served_len_ = 0;
    }

    void Release() {
        if (serving_frozen_ && borrowed_) {
            borrowed_ = false;
            served_consumed_ = true;
            return;
        }
        if (freeze_borrowed_) {
            freeze_borrowed_ = false;
            freeze_consumed_ = true;
            borrowed_ = false;
            return;
        }
        if (!borrowed_) {
            return;
        }
        borrowed_ = false;
        if (ring_)
            ring_->ReleaseBorrow(reader_);
    }

    size_t payload_bytes() const { return opts_.payload_bytes; }
    Delivery delivery() const { return opts_.delivery; }
    /// 环槽位的真实字节数（认证通道比 payload_bytes 多 12 + tag）。
    size_t slot_bytes() const { return slot_bytes_; }
    e2e::AuthMode auth_mode() const { return opts_.auth; }
    const std::string& name() const { return opts_.name; }
    bool valid() const { return ring_ != nullptr; }
    uint32_t id() const { return reader_; }

    /// 认证计数（单调递增；只在认证通道上有意义，kNone 通道恒为 0）。
    ///
    /// **`rejected()` 是 fail-closed 的证据**：声明了认证的通道收到无标签帧、
    /// 伪造帧、或用错密钥的帧，一律进这里，绝不回退 kNone、绝不交付载荷。
    struct AuthStats {
        /// 验签通过并交付的帧。
        uint64_t accepted = 0;
        /// 帧长度/形状不自洽：e2e 头声明的载荷超过通道 payload_bytes，或"帧 + tag"
        /// 放不进槽位。合法的对端不可能发出这种帧——它意味着对端按另一套布局在写，
        /// 或者有人改了 length 字段。
        uint64_t rejected_bad_length = 0;
        /// 标签对不上：伪造帧 / 篡改 / **两端密钥不一致** / **无标签帧**。
        ///
        /// 为什么"无标签帧"也落在这里而不是单列一类：认证帧的长度由 e2e 头的
        /// length 字段给出，所以"没有标签的帧"与"标签字段是垃圾的帧"在**长度上
        /// 完全不可区分**（槽位里那 8 个字节本来就存在，只是内容不是合法标签）。
        /// 区分它们需要额外元数据，而多一种可伪造的元数据只会扩大攻击面。结论：
        /// 两者都在 Verify 处被拒，都算 bad_tag，都 fail-closed——这正是
        /// tests/channel_auth_test.cc 的 `UntaggedFrameRejected` 钉住的行为。
        uint64_t rejected_bad_tag = 0;
        uint64_t rejected() const { return rejected_bad_length + rejected_bad_tag; }
    };

    AuthStats auth_stats() const {
        AuthStats stats;
        stats.accepted = accepted_.load(std::memory_order_relaxed);
        stats.rejected_bad_tag = rejected_bad_tag_.load(std::memory_order_relaxed);
        stats.rejected_bad_length = rejected_bad_length_.load(std::memory_order_relaxed);
        return stats;
    }

    /// 被认证层拒绝的帧数（= `auth_stats().rejected()`）。
    uint64_t auth_rejections() const { return auth_stats().rejected(); }

private:
    /// kNone 通道的读：**原封不动**地透到 `dp::Ring`——不加分支判定、不加计数、
    /// 不加拷贝。`out_bytes` 按既有语义填 `slot_bytes`（环里没有长度字段，
    /// 交给调用方的就是整个槽位）。
    dp::ReadStatus ReadPlain(bool latest, void* out, size_t out_len, uint64_t* out_seq,
                             size_t* out_bytes) {
        if (out_bytes != nullptr) {
            *out_bytes = 0;
        }
        if (opts_.encrypt) {
            return ReadEncrypted(latest, out, out_len, out_seq, out_bytes);
        }
        const dp::ReadStatus st = latest ? ring_->ReadLatest(reader_, out, out_len, out_seq)
                                         : ring_->ReadNext(reader_, out, out_len, out_seq);
        if (st == dp::ReadStatus::kCorrupt) {
            NoteBad();
        } else if (st == dp::ReadStatus::kOk) {
            consecutive_bad_ = 0;
        }
        if (ring_->poisoned())
            return dp::ReadStatus::kPoisoned;
        if (st == dp::ReadStatus::kOk && out_bytes != nullptr) {
            *out_bytes = slot_bytes_;
        }
        return st;
    }

    dp::ReadStatus ReadEncrypted(bool latest, void* out, size_t out_len, uint64_t* out_seq,
                                 size_t* out_bytes) {
        if (encrypt_buffer_.size() != slot_bytes_) {
            return dp::ReadStatus::kNotInitialized;
        }
        uint64_t seq = 0;
        const dp::ReadStatus st =
            latest ? ring_->ReadLatest(reader_, encrypt_buffer_.data(), encrypt_buffer_.size(), &seq)
                   : ring_->ReadNext(reader_, encrypt_buffer_.data(), encrypt_buffer_.size(), &seq);
        if (st != dp::ReadStatus::kOk) {
            return st;
        }
        if (slot_bytes_ < 8) {
            return dp::ReadStatus::kNotInitialized;
        }
        const size_t user_bytes = slot_bytes_ - 8;
        uint64_t got = 0;
        std::memcpy(&got, encrypt_buffer_.data() + user_bytes, 8);
        const uint64_t expect = e2e::SipHash24(encrypt_key_, 16, encrypt_buffer_.data(), user_bytes);
        if (got != expect) {
            return dp::ReadStatus::kCorrupt;
        }
        detail::EncryptKeystreamXor(encrypt_key_, encrypt_buffer_.data(), user_bytes, seq);
        if (opts_.header) {
            detail::MessageHeader header;
            std::memcpy(&header, encrypt_buffer_.data(), detail::kMessageHeaderBytes);
            if (header.payload_len > opts_.payload_bytes ||
                detail::kMessageHeaderBytes + header.payload_len > user_bytes) {
                NoteBad();
                return dp::ReadStatus::kCorrupt;
            }
            last_header_ = header;
            if (out != nullptr && out_len < header.payload_len) {
                return dp::ReadStatus::kTooSmall;
            }
            if (header.payload_len != 0 && out != nullptr) {
                std::memcpy(out, encrypt_buffer_.data() + detail::kMessageHeaderBytes,
                            header.payload_len);
            }
            if (out_seq != nullptr) {
                *out_seq = seq;
            }
            if (out_bytes != nullptr) {
                *out_bytes = header.payload_len;
            }
            return dp::ReadStatus::kOk;
        }
        if (out != nullptr && out_len < opts_.payload_bytes) {
            return dp::ReadStatus::kTooSmall;
        }
        if (out != nullptr) {
            std::memcpy(out, encrypt_buffer_.data(), opts_.payload_bytes);
        }
        if (out_seq != nullptr) {
            *out_seq = seq;
        }
        if (out_bytes != nullptr) {
            *out_bytes = opts_.payload_bytes;
        }
        return dp::ReadStatus::kOk;
    }

    dp::ReadStatus DeliverPending(void* out, size_t out_len, uint64_t* out_seq, size_t* out_bytes,
                                  const std::vector<uint8_t>& buf) {
        const size_t user = last_header_.payload_len;
        if (out_len < user) {
            return dp::ReadStatus::kTooSmall;
        }
        if (user != 0 && out != nullptr) {
            std::memcpy(out, buf.data() + detail::kMessageHeaderBytes, user);
        }
        if (out_seq != nullptr) {
            *out_seq = pending_seq_;
        }
        if (out_bytes != nullptr) {
            *out_bytes = user;
        }
        pending_ = false;
        return dp::ReadStatus::kOk;
    }

    dp::ReadStatus ReadHeadered(void* out, size_t out_len, uint64_t* out_seq, size_t* out_bytes,
                                bool latest) {
        if (out_bytes != nullptr) {
            *out_bytes = 0;
        }
        if (header_buffer_.size() != slot_bytes_) {
            return dp::ReadStatus::kNotInitialized;
        }
        if (pending_) {
            return DeliverPending(out, out_len, out_seq, out_bytes, header_buffer_);
        }
        uint64_t seq = 0;
        const dp::ReadStatus st =
            latest ? ring_->ReadLatest(reader_, header_buffer_.data(), header_buffer_.size(), &seq)
                   : ring_->ReadNext(reader_, header_buffer_.data(), header_buffer_.size(), &seq);
        if (st != dp::ReadStatus::kOk) {
            return st;
        }
        detail::MessageHeader header;
        std::memcpy(&header, header_buffer_.data(), detail::kMessageHeaderBytes);
        if (header.payload_len > opts_.payload_bytes ||
            detail::kMessageHeaderBytes + header.payload_len > header_buffer_.size()) {
            NoteBad();
            if (ring_->poisoned()) {
                return dp::ReadStatus::kPoisoned;
            }
            return dp::ReadStatus::kCorrupt;
        }
        last_header_ = header;
        if (!AcceptFreshSeq(header.seq)) {
            return dp::ReadStatus::kTorn;
        }
        consecutive_bad_ = 0;
        if (out_len < header.payload_len) {
            pending_ = true;
            pending_seq_ = seq;
            return dp::ReadStatus::kTooSmall;
        }
        if (header.payload_len != 0 && out != nullptr) {
            std::memcpy(out, header_buffer_.data() + detail::kMessageHeaderBytes, header.payload_len);
        }
        if (out_seq != nullptr) {
            *out_seq = seq;
        }
        if (out_bytes != nullptr) {
            *out_bytes = header.payload_len;
        }
        return dp::ReadStatus::kOk;
    }

    dp::ReadStatus BorrowHeadered(const void** out, size_t* out_len, uint64_t* out_seq) {
        const void* raw = nullptr;
        size_t raw_len = 0;
        const dp::ReadStatus st = ring_->BorrowNext(reader_, &raw, &raw_len, out_seq);
        if (st != dp::ReadStatus::kOk) {
            return st;
        }
        auto reject = [&]() {
            ring_->ReleaseBorrow(reader_);
            NoteBad();
            return ring_->poisoned() ? dp::ReadStatus::kPoisoned : dp::ReadStatus::kCorrupt;
        };
        if (raw == nullptr || raw_len < detail::kMessageHeaderBytes) {
            return reject();
        }
        detail::MessageHeader header;
        std::memcpy(&header, raw, detail::kMessageHeaderBytes);
        if (header.payload_len > opts_.payload_bytes ||
            detail::kMessageHeaderBytes + header.payload_len > raw_len) {
            return reject();
        }
        last_header_ = header;
        consecutive_bad_ = 0;
        if (out != nullptr) {
            *out = static_cast<const uint8_t*>(raw) + detail::kMessageHeaderBytes;
        }
        if (out_len != nullptr) {
            *out_len = header.payload_len;
        }
        return dp::ReadStatus::kOk;
    }

    void NoteBad() {
        if (poison_after_ == 0 || ring_ == nullptr)
            return;
        if (++consecutive_bad_ >= poison_after_) {
            ring_->MarkPoisoned();
        }
    }

    /// 认证通道的读：把**整帧**（含 tag）读进内部缓冲 → 验签 → 只把载荷交给调用方。
    ///
    /// 为什么必须经过内部缓冲：tag 在载荷之后，而 `out` 是调用方的载荷缓冲；
    /// 直读进去会覆盖掉 tag，也拿不到"帧 + tag"的连续视图。代价是每帧多一次
    /// `slot_bytes` 的 memcpy（见 docs/72 §6）。
    dp::ReadStatus ReadAuthenticated(void* out, size_t out_len, uint64_t* out_seq,
                                     size_t* out_bytes, bool latest) {
        if (out_bytes != nullptr) {
            *out_bytes = 0;
        }
        if (!auth_.ok() || read_buffer_.size() != slot_bytes_)
            return dp::ReadStatus::kNotInitialized;
        if (out == nullptr || out_len < opts_.payload_bytes)
            return dp::ReadStatus::kTooSmall;

        const dp::ReadStatus st =
            latest ? ring_->ReadLatest(reader_, read_buffer_.data(), read_buffer_.size(), out_seq)
                   : ring_->ReadNext(reader_, read_buffer_.data(), read_buffer_.size(), out_seq);
        if (st != dp::ReadStatus::kOk)
            return st;

        size_t payload_len = 0;
        if (!VerifyFrame(read_buffer_.data(), read_buffer_.size(), &payload_len)) {
            NoteBad();
            if (ring_->poisoned())
                return dp::ReadStatus::kPoisoned;
            return dp::ReadStatus::kTorn;  // 帧不可用（已计数）
        }
        consecutive_bad_ = 0;
        accepted_.fetch_add(1, std::memory_order_relaxed);
        if (payload_len != 0)
            std::memcpy(out, read_buffer_.data() + e2e::kHeaderSize, payload_len);
        if (out_bytes != nullptr) {
            *out_bytes = payload_len;
        }
        return dp::ReadStatus::kOk;
    }

    /// 认证通道的零拷贝借用：先原地验签，成功才交出载荷指针。
    dp::ReadStatus BorrowAuthenticated(const void** out, size_t* out_len, uint64_t* out_seq) {
        if (!auth_.ok())
            return dp::ReadStatus::kNotInitialized;
        const void* raw = nullptr;
        size_t raw_len = 0;
        const dp::ReadStatus st = ring_->BorrowNext(reader_, &raw, &raw_len, out_seq);
        if (st != dp::ReadStatus::kOk)
            return st;
        size_t payload_len = 0;
        const bool ok =
            raw != nullptr && VerifyFrame(static_cast<const uint8_t*>(raw), raw_len, &payload_len);
        if (!ok) {
            // 验签失败也必须归还槽位：游标不动的话写者在 kQueue 通道上会一直等
            // 这个读者（docs/26-loan.md §3），于是"伪造帧"变成一次拒绝服务。
            ring_->ReleaseBorrow(reader_);
            NoteBad();
            if (ring_->poisoned())
                return dp::ReadStatus::kPoisoned;
            return dp::ReadStatus::kTorn;
        }
        consecutive_bad_ = 0;
        accepted_.fetch_add(1, std::memory_order_relaxed);
        *out = static_cast<const uint8_t*>(raw) + e2e::kHeaderSize;
        *out_len = payload_len;
        return dp::ReadStatus::kOk;
    }

    /// 认证帧的**唯一**验收入口（Read 与 Borrow 共用）。
    ///
    /// `slot_bytes` 是环槽位的真实大小；帧长由 e2e 头的 length 字段给出，
    /// `tag` 紧跟在 `12 + length` 之后。三种拒绝：
    ///   - length 声明的载荷超过通道 payload_bytes（伪造的长度字段）→ bad_length
    ///   - 12 + length + tag 超过槽位：这一帧**根本没有标签**（或已被截断）→ no_tag
    ///   - 标签对不上（伪造 / 篡改 / 两端密钥不一致）→ bad_tag
    ///
    /// 顺序很重要：先做前两项纯长度检查（不信任输入就能判），再算 SipHash；
    /// 反过来的话伪造的长度字段会先把帧范围推出槽位之外。
    bool VerifyFrame(const uint8_t* frame, size_t slot_bytes, size_t* payload_len) {
        const size_t tag = auth_.TagSize();
        if (frame == nullptr || slot_bytes < e2e::kHeaderSize + tag) {
            rejected_bad_length_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const size_t declared = static_cast<size_t>(e2e::detail::LoadLe16(frame + 10));
        const size_t body = e2e::kHeaderSize + declared;
        // 先做纯长度检查（不信任输入就能判），再算 SipHash：反过来的话伪造的
        // length 会先把帧范围推出槽位之外，Verify 读到的是不属于这帧的字节。
        if (declared > opts_.payload_bytes || body + tag > slot_bytes) {
            rejected_bad_length_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (!auth_.Verify(frame, body + tag)) {
            rejected_bad_tag_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        const uint32_t seq = e2e::detail::LoadLe32(frame + 4);
        if (!AcceptFreshSeq(seq)) {
            return false;
        }
        *payload_len = declared;
        return true;
    }

    bool AcceptFreshSeq(uint64_t seq) {
        if (have_fresh_seq_) {
            if (seq <= last_fresh_seq_) {
                rejected_stale_.fetch_add(1, std::memory_order_relaxed);
                return false;
            }
        }
        last_fresh_seq_ = seq;
        have_fresh_seq_ = true;
        return true;
    }

    // 自旋读者每次空读都 Touch 会读时钟并写游标所在的缓存行。租约是 200 ms，
    // 1 ms 续一次就够。调用间隔已经短于 1 ms 之后，每 64 次才看一次钟；
    // 慢读者每次调用间隔都超过 1 ms，仍然每次都续约。
    void NoteActivity() {
        ++polls_;
        if (hot_ && (polls_ & 63u) != 0) {
            return;
        }
        const uint64_t now = dp::detail::NowNs();
        if (last_touch_ns_ != 0 && now - last_touch_ns_ < 1000000ull) {
            hot_ = true;
            return;
        }
        last_touch_ns_ = now;
        hot_ = false;
        if (ring_) {
            ring_->Touch(reader_);
        }
    }

    ChannelOptions opts_;
    pal::ShmSegment seg_;
    std::unique_ptr<dp::Ring> ring_;
    uint32_t reader_ = 0;
    bool attached_ = false;
    uint64_t last_touch_ns_ = 0;
    uint32_t polls_ = 0;
    bool hot_ = false;

    /// 认证（kNone 时 auth_.ok() 为 true、TagSize 为 0、read_buffer_ 为空）。
    e2e::Authenticator auth_;
    size_t slot_bytes_ = 0;
    std::vector<uint8_t> read_buffer_;  // 只用于认证通道；Open 时一次性分配
    /// 原子：允许监控线程在不打断数据面线程的前提下读计数（AuthStats 是快照）。
    std::atomic<uint64_t> accepted_{0};
    std::atomic<uint64_t> rejected_bad_tag_{0};
    uint64_t last_fresh_seq_ = 0;
    bool have_fresh_seq_ = false;
    std::atomic<uint64_t> rejected_stale_{0};
    std::atomic<uint64_t> rejected_bad_length_{0};
    uint32_t poison_after_ = 0;
    std::vector<uint8_t> header_buffer_;
    std::vector<uint8_t> encrypt_buffer_;
    uint8_t encrypt_key_[16]{};
    detail::MessageHeader last_header_{};
    uint64_t deadline_misses_ = 0;
    uint64_t lifespan_drops_ = 0;
    uint64_t chain_deadline_misses_ = 0;
    uint64_t last_deliver_ns_ = 0;
    bool frozen_ = false;
    bool freeze_ok_ = false;
    bool freeze_consumed_ = false;
    bool freeze_borrowed_ = false;
    size_t freeze_len_ = 0;
    uint64_t freeze_seq_ = 0;
    std::vector<uint8_t> freeze_buf_;
    bool borrowed_ = false;
    bool pending_ = false;
    uint64_t pending_seq_ = 0;
    pal::Notifier notify_;
    bool serving_frozen_ = false;
    bool served_frozen_ = false;
    bool served_consumed_ = false;
    size_t served_len_ = 0;
    uint64_t served_seq_ = 0;
    std::vector<uint8_t> served_buf_;

    dp::ReadStatus CopyServed(void* out, size_t out_len, uint64_t* out_seq, size_t* out_bytes) {
        if (!served_frozen_ || served_consumed_) {
            return dp::ReadStatus::kEmpty;
        }
        if (out == nullptr || out_len < served_len_) {
            return dp::ReadStatus::kTooSmall;
        }
        if (served_len_ != 0) {
            std::memcpy(out, served_buf_.data(), served_len_);
        }
        if (out_seq != nullptr) {
            *out_seq = served_seq_;
        }
        if (out_bytes != nullptr) {
            *out_bytes = served_len_;
        }
        served_consumed_ = true;
        return dp::ReadStatus::kOk;
    }

    dp::ReadStatus CopyFrozen(void* out, size_t out_len, uint64_t* out_seq, size_t* out_bytes) {
        if (!freeze_ok_ || freeze_consumed_) {
            return dp::ReadStatus::kEmpty;
        }
        if (out == nullptr || out_len < freeze_len_) {
            return dp::ReadStatus::kTooSmall;
        }
        if (freeze_len_ != 0) {
            std::memcpy(out, freeze_buf_.data(), freeze_len_);
        }
        if (out_seq != nullptr) {
            *out_seq = freeze_seq_;
        }
        if (out_bytes != nullptr) {
            *out_bytes = freeze_len_;
        }
        freeze_consumed_ = true;
        return dp::ReadStatus::kOk;
    }

    static uint64_t SteadyNow() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    bool AcceptDelivered() {
        const uint64_t now = SteadyNow();
        if (opts_.header && opts_.lifespan_ns != 0 && last_header_.t_capture_ns != 0 &&
            now > last_header_.t_capture_ns &&
            now - last_header_.t_capture_ns > opts_.lifespan_ns) {
            ++lifespan_drops_;
            return false;
        }
        if (opts_.deadline_ns != 0 && last_deliver_ns_ != 0 &&
            now > last_deliver_ns_ && now - last_deliver_ns_ > opts_.deadline_ns) {
            ++deadline_misses_;
        }
        if (opts_.header && opts_.chain_deadline_ns != 0 && last_header_.t_capture_ns != 0 &&
            now > last_header_.t_capture_ns &&
            now - last_header_.t_capture_ns > opts_.chain_deadline_ns) {
            ++chain_deadline_misses_;
            return false;
        }
        last_deliver_ns_ = now;
        return true;
    }

    dp::ReadStatus ReadHeaderAuthenticated(void* out, size_t out_len, uint64_t* out_seq,
                                           size_t* out_bytes, bool latest) {
        if (out_bytes != nullptr) {
            *out_bytes = 0;
        }
        if (!auth_.ok() || read_buffer_.size() != slot_bytes_) {
            return dp::ReadStatus::kNotInitialized;
        }
        if (out == nullptr) {
            return dp::ReadStatus::kTooSmall;
        }
        if (pending_) {
            return DeliverPending(out, out_len, out_seq, out_bytes, read_buffer_);
        }
        uint64_t seq = 0;
        const dp::ReadStatus st =
            latest ? ring_->ReadLatest(reader_, read_buffer_.data(), read_buffer_.size(), &seq)
                   : ring_->ReadNext(reader_, read_buffer_.data(), read_buffer_.size(), &seq);
        if (st != dp::ReadStatus::kOk) {
            return st;
        }
        if (read_buffer_.size() < detail::kMessageHeaderBytes) {
            NoteBad();
            return dp::ReadStatus::kTorn;
        }
        std::memcpy(&last_header_, read_buffer_.data(), detail::kMessageHeaderBytes);
        const size_t tag = auth_.TagSize();
        const size_t covered = detail::kMessageHeaderBytes + last_header_.payload_len;
        if (last_header_.payload_len > opts_.payload_bytes || covered + tag > read_buffer_.size() ||
            !auth_.VerifyBytes(read_buffer_.data(), covered + tag)) {
            NoteBad();
            if (ring_->poisoned()) {
                return dp::ReadStatus::kPoisoned;
            }
            return dp::ReadStatus::kTorn;
        }
        if (!AcceptFreshSeq(last_header_.seq)) {
            NoteBad();
            return dp::ReadStatus::kTorn;
        }
        const size_t user = last_header_.payload_len;
        if (out_len < user) {
            pending_ = true;
            pending_seq_ = seq;
            return dp::ReadStatus::kTooSmall;
        }
        if (out_seq != nullptr) {
            *out_seq = seq;
        }
        if (user != 0) {
            std::memcpy(out, read_buffer_.data() + detail::kMessageHeaderBytes, user);
        }
        if (out_bytes != nullptr) {
            *out_bytes = user;
        }
        consecutive_bad_ = 0;
        accepted_.fetch_add(1, std::memory_order_relaxed);
        return dp::ReadStatus::kOk;
    }

    dp::ReadStatus BorrowHeaderAuthenticated(const void** out, size_t* out_len, uint64_t* out_seq) {
        const void* raw = nullptr;
        size_t raw_len = 0;
        const dp::ReadStatus st = ring_->BorrowNext(reader_, &raw, &raw_len, out_seq);
        if (st != dp::ReadStatus::kOk) {
            return st;
        }
        auto reject = [&]() {
            ring_->ReleaseBorrow(reader_);
            NoteBad();
            return ring_->poisoned() ? dp::ReadStatus::kPoisoned : dp::ReadStatus::kTorn;
        };
        if (raw == nullptr || raw_len < detail::kMessageHeaderBytes) {
            return reject();
        }
        detail::MessageHeader header;
        std::memcpy(&header, raw, detail::kMessageHeaderBytes);
        const size_t covered = detail::kMessageHeaderBytes + header.payload_len;
        if (header.payload_len > opts_.payload_bytes || covered + auth_.TagSize() > raw_len ||
            !auth_.VerifyBytes(raw, covered + auth_.TagSize())) {
            return reject();
        }
        last_header_ = header;
        if (!AcceptFreshSeq(header.seq)) {
            return reject();
        }
        consecutive_bad_ = 0;
        accepted_.fetch_add(1, std::memory_order_relaxed);
        *out = static_cast<const uint8_t*>(raw) + detail::kMessageHeaderBytes;
        *out_len = header.payload_len;
        return dp::ReadStatus::kOk;
    }

    uint32_t consecutive_bad_ = 0;
};

/// 认证计数的诊断文案：把"收不到帧"翻译成"最可能是什么"。
///
/// 现场最容易犯的错是把"认证全丢"当成超时/网络问题去查（docs/72 §4）。这里给出
/// 三条按"能排除什么"排序的判据：
///   1. `accepted == 0 && rejected_bad_tag > 0`：布局是对上的（否则 Open 阶段就
///      失败了），但一帧都验不过 → 最可能是**两端密钥不一致**（换钥没同刻完成 /
///      供应流程给错钥），其次才是有人在同一段里注入伪造帧；
///   2. `accepted == 0 && rejected_bad_length > 0`：对端按**另一套布局**在写
///      （模式/载荷大小不一致），或长度字段被改过；
///   3. `accepted > 0 && rejected() > 0`：正常流量与坏帧并存 → 按安全事件处理
///      （计数 + DTC + Supervisor），不要只当线路噪声（docs/62 §7.3 第 2 条）。
inline std::string AuthDiagnosis(const Subscriber::AuthStats& stats, e2e::AuthMode mode) {
    std::string text = "auth=";
    text += e2e::AuthModeName(mode);
    text += " accepted=" + std::to_string(stats.accepted) +
            " rejected=" + std::to_string(stats.rejected()) +
            "（bad_tag=" + std::to_string(stats.rejected_bad_tag) +
            " bad_length=" + std::to_string(stats.rejected_bad_length) + "）";
    if (mode == e2e::AuthMode::kNone) {
        return text + "：本通道未开启认证（auth=none），没有可诊断的拒绝";
    }
    if (stats.rejected() == 0) {
        return text + "：没有拒绝记录";
    }
    if (stats.accepted == 0 && stats.rejected_bad_tag > 0) {
        return text +
               "：**全部帧验签失败**。段布局已经对上（否则 Open 阶段就会失败），所以"
               "最可能是两端密钥不一致（换钥没同刻完成 / 供应流程给错钥），其次是有人"
               "在同一段里注入伪造帧或发的是无标签帧。先核对 AuthKeyring 的注入来源"
               "（docs/72 §2），再查这条通道的写入者";
    }
    if (stats.accepted == 0) {
        return text +
               "：**全部帧长度不自洽**。对端按另一套布局在写（auth 模式/载荷大小不"
               "一致），或 e2e 长度字段被改过；本端按 fail-closed 全部丢弃";
    }
    return text +
           "：正常帧与坏帧并存——按安全事件处理（计数 + DTC + Supervisor），"
           "不要只当线路噪声";
}

}  // namespace keel
