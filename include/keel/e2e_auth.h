// Keel 端到端**帧认证**（E2E authentication）：在 CRC-32C 之上补一层带密钥的完整性。
//
// 为什么需要（docs/52 F04 实测）：CRC 只防**随机**错误。攻击者知道 DataID 与线格式
// 之后可以自己重算 CRC，构造任意"合法"帧——那种伪造帧在 e2e.h 下被接受。所以
// "伪装源 100% 检出"这句话只在"对端不会蓄意构造帧"的前提下成立；要覆盖蓄意伪造，
// 需要一条**只有持钥方算得出来**的标签。本文件就是那条标签。
//
// 与 e2e.h 的关系：**只追加，不改**。e2e.h 的 API、线格式、CRC 语义、序号状态机
// 一字不改。认证帧 = 原样的一帧 e2e 帧 + 尾部的 tag：
//
//   偏移 0 .. 12+len    e2e 帧（crc / seq / data_id / length / payload），见 e2e.h
//   偏移 12+len .. +4   AuthMode::kMac32 的 tag（4 B，小端）
//   偏移 12+len .. +8   AuthMode::kMac64 的 tag（8 B，小端）
//
// AuthMode::kNone 时 TagSize() == 0，Seal/Verify 是"形状检查 + 放行"，输出与
// e2e::Seal 逐字节相同——e2e_test 的全部用例与黄金向量因此不需要改。
//
// ---------------------------------------------------------------- 算法（互操作契约）
//
//   先取 key 的两个 64 位字（**小端**读入，与 SipHash 参考实现的加载方式一致）：
//     k0 = Le64(key[0..8))
//     k1 = Le64(key[8..16))
//   h = SipHash-2-4(k0, k1, frame, 12+len)          // frame 是整帧，含 crc 字段自身
//   kMac64: tag = h                                  // 8 B 小端
//   kMac32: tag = h & 0xFFFFFFFF                     // **低** 32 位，4 B 小端
//
// 为什么是 SipHash-2-4（完整论证见 docs/62-e2e-auth.md）：
//   - 它就是为"短消息 + 攻击者可自选输入"设计的 PRF，密钥恰好 128 位、**不需要
//     nonce**（Poly1305 那种一次性 MAC 复用密钥就会崩，得再引一层密钥派生）；
//   - 纯 64 位算术、无查表（没有 cache-timing 侧信道）、代码 < 100 行，
//     实测约 1.0–1.4 cycles/byte（见 docs/62 §6），1 KB 帧约 380 ns；
//   - 有对抗性分析历史（论文 + 多轮缩减版的差分攻击，2-4 未被实际攻破），
//     被 Linux 内核、Redis、Rust、Perl、Ruby 等长期使用。
//
// 为什么**不能**用"再算一次 CRC + 密钥异或"这种土办法：CRC 对 GF(2) 是**仿射**的，
// 即 crc(x ^ d) = crc(x) ^ crc(d) ^ c（c 只依赖长度）。于是任何"crc(x) ^ K"形式
// 的"认证"只要观察到一组合法 (x0, t0)，就有
//     t1 = t0 ^ crc(x0) ^ crc(x1)
// 对**任何同长度的** x1 都成立——密钥 K 在式子里被消掉了，攻击者一次已知明文就
// 能伪造全部同长度消息。同理，"把密钥塞进 CRC 初值/多项式"也只是给线性函数加了
// 一个常数掩码，一组已知明文即可反解。线性函数 + 固定秘密 ≠ MAC。
//
// ---------------------------------------------------------------- 密钥与威胁模型
//
// 密钥由**装配层**（deployment / 供应流程）注入，**不进帧、不落日志、不参与 CRC**。
// 本库不读文件、不读环境变量：密钥从哪里来是上层策略问题，见 docs/62 §4。
//
// 防的是：能读总线/网络、能构造并注入任意帧与任意 DataID、知道本文件全部细节
// （Kerckhoffs）的**外部**攻击者——即 F04 里的"多厂商 ECU / 网关外网侧"。
// 不防的是：本机 root（可 ptrace / 读进程内存 / 读密钥文件）、供应流程被污染、
// 编译产物被替换、功耗/电磁侧信道、以及"整帧重放"（这是新鲜性问题，见下）。
//
// ---------------------------------------------------------------- 重放：必须与 Checker 串联
//
// tag 覆盖**整帧**（含 seq 与 crc），所以改序号、改 DataID、改长度、改载荷都会让
// Verify 失败——攻击者无法把一帧"翻新"成另一个序号。但一个**完整且真实**的旧帧
// 仍然能通过 Verify：认证只回答"这帧是不是持钥方发的"，不回答"这帧是不是新的"。
// 新鲜性由 e2e.h 的 Checker 序号状态机负责（kDuplicate / kReordered）。正确用法：
//
//     if (!auth.Verify(wire, n))                { drop(); return; }   // 先认证
//     Checker checker(data_id, 0);
//     if (checker.Verify(wire, n - auth.TagSize(), &payload, &len) != Verdict::kOk) {
//         drop_or_count(); return;
//     }
//
// 顺序是先认证再 Checker：未经认证的帧不得触碰序号状态机（否则伪造帧能把
// expected_seq 推到任意位置）。Verify 只看标签，不看 CRC/序号——职责单一。
//
// 本模块不依赖 PAL，不需要链接任何源文件。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "keel/e2e.h"

namespace keel {
namespace e2e {

/// 认证模式。kNone 就是现在的行为（只有 CRC），用于**不能**加标签的链路
/// （旧设备、带宽/时延预算极紧的通道），它不提供任何抗伪造能力。
enum class AuthMode {
    kNone,   ///< 不认证：帧与 e2e::Seal 的输出逐字节相同
    kMac32,  ///< 4 B 标签（64 位 SipHash 截断到低 32 位）
    kMac64,  ///< 8 B 标签（完整 SipHash-2-4 输出）
};

/// 模式名（日志 / 报告 / DTC 用）。
inline const char* AuthModeName(AuthMode mode) {
    switch (mode) {
        case AuthMode::kNone:
            return "none";
        case AuthMode::kMac32:
            return "mac32";
        case AuthMode::kMac64:
            return "mac64";
    }
    return "unknown";
}

/// SipHash-2-4 的密钥长度：SipHash 的密钥就是两个 64 位字，恰好 128 位。
constexpr size_t kAuthKeySize = 16;

/// 各模式的标签字节数。
constexpr size_t kAuthTagSizeNone = 0;
constexpr size_t kAuthTagSizeMac32 = 4;
constexpr size_t kAuthTagSizeMac64 = 8;

namespace auth_detail {

// SipHash 的初始常量：ASCII "somepseudorandomlygeneratedbytes" 的前 32 字节，
// 每 8 字节一个小端字。
constexpr uint64_t kSipInit0 = 0x736F6D6570736575ull;  // "somepseu"
constexpr uint64_t kSipInit1 = 0x646F72616E646F6Dull;  // "dorandom"
constexpr uint64_t kSipInit2 = 0x6C7967656E657261ull;  // "lygenera"
constexpr uint64_t kSipInit3 = 0x7465646279746573ull;  // "tedbytes"

/// 循环左移。**调用点只传 13/16/17/21/32**：传 0 会触发 `x >> 64` 的未定义行为。
inline uint64_t Rotl64(uint64_t x, unsigned bits) {
    return (x << bits) | (x >> (64u - bits));
}

/// SipHash 的 4 个 64 位寄存器。
struct SipState {
    uint64_t v0;
    uint64_t v1;
    uint64_t v2;
    uint64_t v3;
};

/// 一个 SipRound：SipHash-2-4 的"2"和"4"就是压缩/终结阶段各跑几轮这个函数。
inline void SipRound(SipState& s) {
    s.v0 += s.v1;
    s.v1 = Rotl64(s.v1, 13);
    s.v1 ^= s.v0;
    s.v0 = Rotl64(s.v0, 32);
    s.v2 += s.v3;
    s.v3 = Rotl64(s.v3, 16);
    s.v3 ^= s.v2;
    s.v0 += s.v3;
    s.v3 = Rotl64(s.v3, 21);
    s.v3 ^= s.v0;
    s.v2 += s.v1;
    s.v1 = Rotl64(s.v1, 17);
    s.v1 ^= s.v2;
    s.v2 = Rotl64(s.v2, 32);
}

/// 小端读入 8 字节。keel 只在 x86-64 / aarch64（都是小端）上验证，走一次 memcpy
/// 让编译器生成单条 mov；其它端序退化为逐字节，结果相同。
inline uint64_t LoadLe64(const uint8_t* p) {
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__) && \
    (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    return v;
#else
    uint64_t v = 0;
    for (size_t i = 0; i < 8; ++i) {
        v |= static_cast<uint64_t>(p[i]) << (8 * i);
    }
    return v;
#endif
}

/// SipHash-2-4 本体：输入 len 字节，输出 64 位标签。k0/k1 就是密钥的两个字。
///
/// 逐字节对齐 SipHash 参考实现（siphash24.c）：每 8 字节一块，压缩 2 轮；末尾
/// 一个"长度字节 + 残字节"构成的块，再压缩 2 轮；终结阶段 4 轮后四字异或。
inline uint64_t SipHash24Raw(uint64_t k0, uint64_t k1, const uint8_t* p, size_t len);

/// `extra` 接在 `p` 后面一起进 SipHash。`extra_len == 0` 时逐字节走 `SipHash24Raw`，
/// 所以不带 key id / boot epoch 的标签与旧实现相同。
inline uint64_t SipHash24Cat(uint64_t k0, uint64_t k1, const uint8_t* p, size_t len,
                             const uint8_t* extra, size_t extra_len) {
    if (extra_len == 0) {
        return SipHash24Raw(k0, k1, p, len);
    }
    SipState s{k0 ^ kSipInit0, k1 ^ kSipInit1, k0 ^ kSipInit2, k1 ^ kSipInit3};
    uint8_t window[8] = {};
    size_t filled = 0;
    const size_t total = len + extra_len;
    auto feed = [&](const uint8_t* src, size_t n) {
        size_t i = 0;
        if (filled != 0) {
            while (i < n && filled < 8) {
                window[filled++] = src[i++];
            }
            if (filled == 8) {
                const uint64_t m = LoadLe64(window);
                s.v3 ^= m;
                SipRound(s);
                SipRound(s);
                s.v0 ^= m;
                filled = 0;
            }
        }
        while (i + 8 <= n) {
            const uint64_t m = LoadLe64(src + i);
            s.v3 ^= m;
            SipRound(s);
            SipRound(s);
            s.v0 ^= m;
            i += 8;
        }
        while (i < n) {
            window[filled++] = src[i++];
        }
    };
    if (p != nullptr && len != 0) {
        feed(p, len);
    }
    feed(extra, extra_len);
    uint64_t b = static_cast<uint64_t>(total & 0xFFu) << 56;
    for (size_t i = 0; i < filled; ++i) {
        b |= static_cast<uint64_t>(window[i]) << (8 * i);
    }
    s.v3 ^= b;
    SipRound(s);
    SipRound(s);
    s.v0 ^= b;
    s.v2 ^= 0xFFu;
    SipRound(s);
    SipRound(s);
    SipRound(s);
    SipRound(s);
    return s.v0 ^ s.v1 ^ s.v2 ^ s.v3;
}

inline uint64_t SipHash24Raw(uint64_t k0, uint64_t k1, const uint8_t* p, size_t len) {
    SipState s{k0 ^ kSipInit0, k1 ^ kSipInit1, k0 ^ kSipInit2, k1 ^ kSipInit3};

    const size_t full = len & ~static_cast<size_t>(7);  // 完整 8 字节块的总字节数
    for (size_t i = 0; i < full; i += 8) {
        const uint64_t m = LoadLe64(p + i);
        s.v3 ^= m;
        SipRound(s);
        SipRound(s);
        s.v0 ^= m;
    }

    // 末块：最高字节是消息长度的低 8 位（SipHash 只用 len mod 256），其余是残字节。
    uint64_t b = static_cast<uint64_t>(len & 0xFFu) << 56;
    const size_t tail = len - full;
    for (size_t i = 0; i < tail; ++i) {
        b |= static_cast<uint64_t>(p[full + i]) << (8 * i);
    }
    s.v3 ^= b;
    SipRound(s);
    SipRound(s);
    s.v0 ^= b;

    s.v2 ^= 0xFFu;
    SipRound(s);
    SipRound(s);
    SipRound(s);
    SipRound(s);
    return s.v0 ^ s.v1 ^ s.v2 ^ s.v3;
}

/// 常数时间比较：绝不提前返回，也不让编译器改写成 memcmp（volatile 累加器）。
/// 4 字节标签上"逐字节早退"的比较本身就是一个可测量的侧信道：攻击者按字节
/// 试探前缀，期望尝试次数会从 2^32 掉到 4 × 128 量级。
inline bool ConstantTimeEqual(const uint8_t* a, const uint8_t* b, size_t n) {
    volatile uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) {
        diff = static_cast<uint8_t>(diff | static_cast<uint8_t>(a[i] ^ b[i]));
    }
    return diff == 0;
}

/// 线上形状检查：帧至少有头，且 length 字段与帧长**严格**自洽。
/// 不做 CRC / 序号判断——那是 e2e.h 的 Checker 的职责。
inline bool FrameShapeOk(const uint8_t* p, size_t frame_len) {
    if (frame_len < kHeaderSize) {
        return false;
    }
    return static_cast<size_t>(keel::e2e::detail::LoadLe16(p + 10)) == frame_len - kHeaderSize;
}

}  // namespace auth_detail

/// SipHash-2-4 原语，公开出来是为了**跨实现对拍**（多厂商 ECU / 另一门语言的
/// 参考实现必须算出同一串标签）。认证标签就是它作用在整帧上的结果（见文件头）。
///
/// key 必须是 16 字节；key 为空、data 为空而 len != 0、或 key_len != 16 时返回 0
/// （fail-closed：调用方必须自己判 ok，不能把 0 当成合法标签）。len == 0 时 data
/// 可以是 nullptr。
inline uint64_t SipHash24(const void* key, size_t key_len, const void* data, size_t len) {
    if (key == nullptr || key_len != kAuthKeySize) {
        return 0;
    }
    if (len != 0 && data == nullptr) {
        return 0;
    }
    const uint8_t* kp = static_cast<const uint8_t*>(key);
    return auth_detail::SipHash24Raw(auth_detail::LoadLe64(kp), auth_detail::LoadLe64(kp + 8),
                                     static_cast<const uint8_t*>(data), len);
}

/// 装配层交给 `Authenticator::Create` 的密钥材料。
///
/// 默认（previous 空、key_id_enabled 假、boot_epoch 为 0）与只传一把钥的旧
/// `Create` 逐字节相同：标签紧跟 e2e 帧，MAC 只覆盖 e2e 帧。
///
/// `key_id_enabled` 时线上多 1 字节 key id，放在标签前面，并且进入 MAC。
/// `boot_epoch != 0` 时 epoch 的 8 字节小端也进入 MAC，但不写到线上：重启后换
/// 一个 epoch，旧帧的标签就对不上。
struct AuthMaterial {
    const std::byte* key = nullptr;
    size_t key_len = 0;
    const std::byte* previous = nullptr;
    size_t previous_len = 0;
    bool key_id_enabled = false;
    uint8_t key_id = 0;
    uint64_t boot_epoch = 0;
};

/// 带密钥的帧认证。
///
/// 生命周期：`Create` 成功 → `ok()` 为 true → `TagSize()`/`Seal`/`Verify` 可用。
/// `Create` 失败返回一个 `ok() == false` 的无效对象（**不是** kNone：失败必须
/// fail-closed，绝不能悄悄退化成"不认证"），它的 `TagSize()` 是 0、`Seal`/`Verify`
/// 一律返回 false。默认构造的对象同样无效，可以安全地作为成员初值。
///
/// 缓冲区约定：`Seal` 的签名里没有容量参数，**调用方必须保证** frame 之后还有
/// `TagSize()` 字节可写。建议的用法是让 `e2e::Seal` 先写 12+len 字节，再
/// `auth.Seal(buf, n)`，总线上发 `n + auth.TagSize()` 字节。
class Authenticator {
public:
    /// 构造一个认证器。密钥由装配层注入，本对象只保存派生的 k0/k1。
    ///
    /// 失败条件（全部 fail-closed，返回 `ok() == false`）：
    ///   - mode 不是枚举里的三个合法值之一
    ///   - kMac32 / kMac64 且 key == nullptr 或 key_len < 16（空密钥、短密钥）
    ///   - kNone 却传了密钥——调用方以为自己在保护这路流量，静默丢弃密钥是
    ///     安全缺陷，必须让它在装配期就失败
    ///
    /// key_len > 16 时只取前 16 字节（SipHash 的密钥空间就是 128 位，多余字节
    /// 不增加强度也不削弱强度）。
    static Authenticator Create(AuthMode mode, const std::byte* key, size_t key_len);
    static Authenticator Create(AuthMode mode, const AuthMaterial& material);

    Authenticator() = default;
    Authenticator(const Authenticator&) = default;
    Authenticator& operator=(const Authenticator&) = default;
    ~Authenticator();

    /// 是否可用。任何 Seal/Verify 之前都应先看它。
    bool ok() const { return valid_; }

    /// 创建时选定的模式（无效对象返回 kNone）。
    AuthMode mode() const { return mode_; }

    /// 标签字节数：kNone = 0，kMac32 = 4，kMac64 = 8。开了 key id 再加 1。无效对象为 0。
    size_t TagSize() const;

    /// 计算并写入标签。frame_len 是**e2e 帧**的长度（12 + payload），也就是
    /// `e2e::Seal` 的返回值；标签写在 `frame + frame_len`。
    ///
    /// 返回 false（且一个字节都不写）当：对象无效、frame 为空、或者 frame 的
    /// 形状不自洽（frame_len < 12，或 length 字段 != frame_len - 12）。kNone 也
    /// 做同样的形状检查，只是不写标签。
    ///
    /// 它**不校验 CRC**（那是 e2e.h 的 Checker 的职责）：`Seal` 只保证标签覆盖
    /// 调用方交给它的这些字节，帧内容对不对由下游判定。
    bool Seal(void* frame, size_t frame_len) const;

    /// 给任意字节盖标签。`data_len` 是被覆盖的长度，标签写在它后面。
    /// header 与 auth 同开时用这条，不要求 e2e 的 12 字节头。
    bool SealBytes(void* data, size_t data_len) const;
    bool VerifyBytes(const void* frame, size_t frame_len) const;

    /// 校验标签。frame_len 是**收到的总长**（12 + payload + TagSize()）。
    ///
    /// 只回答"这帧是不是持钥方发的"：不看 CRC、不推序号（那是 Checker 的事），
    /// 也不告诉你失败原因（统一 false，避免给攻击者一个预言机）。kNone 时退化为
    /// 形状检查。
    bool Verify(const void* frame, size_t frame_len) const;

private:
    uint64_t Hash(uint64_t k0, uint64_t k1, const uint8_t* body, size_t body_len,
                  uint8_t key_id_byte) const;
    void WriteTag(uint8_t* dst, uint64_t h) const;
    bool TagMatches(uint64_t k0, uint64_t k1, const uint8_t* body, size_t body_len,
                    uint8_t key_id_byte, const uint8_t* tag) const;

    uint64_t k0_ = 0;
    uint64_t k1_ = 0;
    uint64_t prev_k0_ = 0;
    uint64_t prev_k1_ = 0;
    uint64_t boot_epoch_ = 0;
    AuthMode mode_ = AuthMode::kNone;
    uint8_t key_id_ = 0;
    bool key_id_enabled_ = false;
    bool has_prev_ = false;
    bool valid_ = false;
};

inline Authenticator Authenticator::Create(AuthMode mode, const std::byte* key, size_t key_len) {
    AuthMaterial material;
    material.key = key;
    material.key_len = key_len;
    return Create(mode, material);
}

inline Authenticator Authenticator::Create(AuthMode mode, const AuthMaterial& material) {
    Authenticator a;
    switch (mode) {
        case AuthMode::kNone:
            if (material.key != nullptr || material.key_len != 0 || material.previous != nullptr ||
                material.previous_len != 0 || material.key_id_enabled || material.boot_epoch != 0) {
                return a;  // 传了密钥却选 kNone：拒绝，而不是悄悄丢掉密钥
            }
            a.mode_ = mode;
            a.valid_ = true;
            return a;
        case AuthMode::kMac32:
        case AuthMode::kMac64: {
            if (material.key == nullptr || material.key_len < kAuthKeySize) {
                return a;
            }
            const uint8_t* kp = reinterpret_cast<const uint8_t*>(material.key);
            a.k0_ = auth_detail::LoadLe64(kp);
            a.k1_ = auth_detail::LoadLe64(kp + 8);
            if (material.previous != nullptr) {
                if (material.previous_len < kAuthKeySize) {
                    return a;
                }
                const uint8_t* pp = reinterpret_cast<const uint8_t*>(material.previous);
                a.prev_k0_ = auth_detail::LoadLe64(pp);
                a.prev_k1_ = auth_detail::LoadLe64(pp + 8);
                a.has_prev_ = true;
            }
            a.mode_ = mode;
            a.key_id_enabled_ = material.key_id_enabled;
            a.key_id_ = material.key_id;
            a.boot_epoch_ = material.boot_epoch;
            a.valid_ = true;
            return a;
        }
    }
    return a;  // 非法枚举值：fail-closed
}

inline Authenticator::~Authenticator() {
    // 尽力清零（best effort）：编译器可以省略普通死存储，volatile 写不会被优化掉。
    // 这挡不住 core dump / 交换分区 / 虚拟机快照——见 docs/62 §4 的威胁模型。
    volatile uint64_t* p0 = &k0_;
    volatile uint64_t* p1 = &k1_;
    volatile uint64_t* q0 = &prev_k0_;
    volatile uint64_t* q1 = &prev_k1_;
    *p0 = 0;
    *p1 = 0;
    *q0 = 0;
    *q1 = 0;
}

inline size_t Authenticator::TagSize() const {
    if (!valid_) {
        return 0;
    }
    size_t tag = 0;
    switch (mode_) {
        case AuthMode::kNone:
            return kAuthTagSizeNone;
        case AuthMode::kMac32:
            tag = kAuthTagSizeMac32;
            break;
        case AuthMode::kMac64:
            tag = kAuthTagSizeMac64;
            break;
        default:
            return 0;
    }
    if (key_id_enabled_) {
        tag += 1;
    }
    return tag;
}

inline uint64_t Authenticator::Hash(uint64_t k0, uint64_t k1, const uint8_t* body, size_t body_len,
                                    uint8_t key_id_byte) const {
    uint8_t suffix[9];
    size_t suffix_len = 0;
    if (key_id_enabled_) {
        suffix[suffix_len++] = key_id_byte;
    }
    if (boot_epoch_ != 0) {
        for (size_t i = 0; i < 8; ++i) {
            suffix[suffix_len++] = static_cast<uint8_t>(boot_epoch_ >> (8 * i));
        }
    }
    return auth_detail::SipHash24Cat(k0, k1, body, body_len, suffix, suffix_len);
}

inline void Authenticator::WriteTag(uint8_t* dst, uint64_t h) const {
    const size_t mac = mode_ == AuthMode::kMac32 ? kAuthTagSizeMac32 : kAuthTagSizeMac64;
    for (size_t i = 0; i < mac; ++i) {
        dst[i] = static_cast<uint8_t>(h >> (8 * i));
    }
}

inline bool Authenticator::TagMatches(uint64_t k0, uint64_t k1, const uint8_t* body, size_t body_len,
                                      uint8_t key_id_byte, const uint8_t* tag) const {
    const size_t mac = mode_ == AuthMode::kMac32 ? kAuthTagSizeMac32 : kAuthTagSizeMac64;
    const uint64_t h = Hash(k0, k1, body, body_len, key_id_byte);
    uint8_t expect[kAuthTagSizeMac64] = {};
    for (size_t i = 0; i < mac; ++i) {
        expect[i] = static_cast<uint8_t>(h >> (8 * i));
    }
    return auth_detail::ConstantTimeEqual(tag, expect, mac);
}

inline bool Authenticator::Seal(void* frame, size_t frame_len) const {
    if (!valid_ || frame == nullptr) {
        return false;
    }
    uint8_t* p = static_cast<uint8_t*>(frame);
    if (!auth_detail::FrameShapeOk(p, frame_len)) {
        return false;
    }
    const size_t tag = TagSize();
    if (tag == 0) {
        return true;  // kNone：形状检查通过即放行，一个字节都不写
    }
    size_t at = frame_len;
    if (key_id_enabled_) {
        p[at++] = key_id_;
    }
    const uint64_t h = Hash(k0_, k1_, p, frame_len, key_id_);
    WriteTag(p + at, h);
    return true;
}

inline bool Authenticator::SealBytes(void* data, size_t data_len) const {
    if (!valid_ || data == nullptr) {
        return false;
    }
    const size_t tag = TagSize();
    if (tag == 0) {
        return true;
    }
    uint8_t* p = static_cast<uint8_t*>(data);
    size_t at = data_len;
    if (key_id_enabled_) {
        p[at++] = key_id_;
    }
    const uint64_t h = Hash(k0_, k1_, p, data_len, key_id_);
    WriteTag(p + at, h);
    return true;
}

inline bool Authenticator::VerifyBytes(const void* frame, size_t frame_len) const {
    if (!valid_ || frame == nullptr) {
        return false;
    }
    const uint8_t* p = static_cast<const uint8_t*>(frame);
    const size_t tag = TagSize();
    if (frame_len < tag) {
        return false;
    }
    const size_t body = frame_len - tag;
    if (tag == 0) {
        return true;
    }
    uint8_t key_id_byte = key_id_;
    const uint8_t* mac = p + body;
    if (key_id_enabled_) {
        key_id_byte = p[body];
        mac = p + body + 1;
    }
    if (TagMatches(k0_, k1_, p, body, key_id_byte, mac)) {
        return true;
    }
    if (has_prev_ && TagMatches(prev_k0_, prev_k1_, p, body, key_id_byte, mac)) {
        return true;
    }
    return false;
}

inline bool Authenticator::Verify(const void* frame, size_t frame_len) const {
    if (!valid_ || frame == nullptr) {
        return false;
    }
    const uint8_t* p = static_cast<const uint8_t*>(frame);
    const size_t tag = TagSize();
    if (frame_len < kHeaderSize + tag) {
        return false;
    }
    const size_t body = frame_len - tag;
    if (!auth_detail::FrameShapeOk(p, body)) {
        return false;
    }
    if (tag == 0) {
        return true;
    }
    uint8_t key_id_byte = key_id_;
    const uint8_t* mac = p + body;
    if (key_id_enabled_) {
        key_id_byte = p[body];
        mac = p + body + 1;
    }
    if (TagMatches(k0_, k1_, p, body, key_id_byte, mac)) {
        return true;
    }
    // 双钥窗口：当前钥失败再试上一把。换钥的那一拍两端不必同一刻切完。
    if (has_prev_ && TagMatches(prev_k0_, prev_k1_, p, body, key_id_byte, mac)) {
        return true;
    }
    return false;
}

}  // namespace e2e
}  // namespace keel
