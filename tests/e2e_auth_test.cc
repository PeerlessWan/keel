// Keel E2E 帧认证（include/keel/e2e_auth.h）的测试。
//
// 对应用户可见的问题：docs/29 F04 —— "知道 DataID 且重算 CRC 的伪造帧被接受"。
// 本文件要证明的核心不是"认证器自己自洽"，而是两条：
//   1. 没有密钥的一方**造不出**被接受的帧（哪怕 CRC 完全合法、DataID 完全正确）；
//   2. 有密钥的一方**不会**被旧帧骗过（seq 被标签覆盖；整帧重放交给 Checker）。
//
// 与 ring_test.cc / e2e_test.cc 一样：不用 gtest，CHECK 计数 + main 返回退出码。
// 用例命名对应 docs/14-test-matrix.md 的 L1 层（纯函数、无 IO、无并发）。
//
// 黄金向量的来源（刻意不经过被测代码）：
//   - `SipHashPublishedVectors` 的期望值取自 SipHash 参考实现（veorq/SipHash）的
//     标准测试向量：key = 00 01 .. 0f、in[i] = i、消息长度 0..63；下表里 len =
//     0,1,2,3,4,5,6,15 这些值在公开测试向量集中逐字节可查。
//   - 帧标签（`FrameGoldenVectors`）由一份独立的 Python SipHash-2-4 参考实现算出，
//     该实现先用上面同一批公开向量自校验，再对**手写的** e2e 帧字节求标签；脚本
//     与完整输出记在 docs/38-e2e-auth.md 附录。所以这里钉的是"线格式 + 算法"，
//     不是"实现和自己一致"。

#include "keel/e2e_auth.h"
#include "keel/e2e.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using keel::e2e::Authenticator;
using keel::e2e::AuthMode;
using keel::e2e::AuthModeName;
using keel::e2e::Checker;
using keel::e2e::Verdict;
using keel::e2e::VerdictName;

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                             \
    do {                                                                                           \
        const long long va = static_cast<long long>(a);                                            \
        const long long vb = static_cast<long long>(b);                                            \
        if (va != vb) {                                                                            \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, va, \
                        vb);                                                                       \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

#define CHECK_VERDICT(got, want)                                                   \
    do {                                                                           \
        const Verdict vg = (got);                                                  \
        const Verdict vw = (want);                                                 \
        if (vg != vw) {                                                            \
            std::printf("  FAIL %s:%d  verdict %s, want %s\n", __FILE__, __LINE__, \
                        VerdictName(vg), VerdictName(vw));                         \
            ++g_failures;                                                          \
        }                                                                          \
    } while (0)

// 十六进制打印，诊断失败用（黄金向量对不上时要能看到差在哪一字节）。
void PrintHex(const char* label, const uint8_t* p, size_t n) {
    std::printf("    %s =", label);
    for (size_t i = 0; i < n; ++i) {
        std::printf(" %02X", p[i]);
    }
    std::printf("\n");
}

// 独立的线上布局写入：测试不借用实现里的 detail，避免"用被测代码验证被测代码"。
void StoreU32Le(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

// 填充可预测的载荷：第 i 字节 = i * 7 + 3（避开全零/全同，位翻转更"像"真）。
void FillPayload(uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        p[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFFu);
    }
}

// 确定性语料：x = x * 1103515245 + 12345（mod 2^32），取第 16..23 位。
void FillDeterministic(uint8_t* p, size_t n) {
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        p[i] = static_cast<uint8_t>((x >> 16) & 0xFFu);
    }
}

// 测试用密钥 / 构造入口。
const uint8_t kKey[16] = {0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
                          0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D, 0x0E, 0x0F};

const std::byte* AsKey(const uint8_t* p) {
    return reinterpret_cast<const std::byte*>(p);
}

Authenticator MakeAuth(AuthMode mode, const uint8_t* key = kKey, size_t key_len = sizeof(kKey)) {
    return Authenticator::Create(mode, AsKey(key), key_len);
}

// 固定 32 位 LCG，避免依赖 <random> 的实现差异（同一 seed 在任何平台跑出同一序列）。
struct Lcg {
    uint32_t state;
    uint32_t Next() {
        state = state * 1664525u + 1013904223u;
        return state;
    }
};

// 造一帧"合法"的 e2e 帧并打上标签，返回总长（12 + len + tag）。
size_t SealOne(const Authenticator& auth, uint8_t* out, size_t cap, const void* payload, size_t len,
               uint16_t data_id, uint32_t seq) {
    const size_t n = keel::e2e::Seal(out, cap, payload, len, data_id, seq);
    if (n == 0) {
        return 0;
    }
    if (!auth.Seal(out, n)) {
        return 0;
    }
    return n + auth.TagSize();
}

// ------------------------------------------------------------------ 用例

// T-U-E2EAUTH-001 正常往返：Seal → Verify 通过；两种模式、多种载荷长度。
//
// 覆盖点：
//   - tag 长度就是 TagSize()，且只追加在 e2e 帧之后（前缀逐字节不变）；
//   - 空载荷（length = 0）也是合法帧，不能被当成"没有标签"；
//   - 同一帧重复 Seal 是幂等的（重算同一段字节得到同一标签）；
//   - 长度边界 0xFFFF 与 +1（后者必须被 e2e::Seal 拒绝，认证层不背这个锅）。
void RoundTrip() {
    const size_t sizes[] = {0, 1, 7, 8, 9, 15, 16, 17, 63, 64, 255, 1024, 4096};
    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator auth = MakeAuth(mode);
        CHECK(auth.ok());
        const size_t tag = auth.TagSize();
        CHECK_EQ(tag, mode == AuthMode::kMac32 ? 4u : 8u);

        for (size_t len : sizes) {
            std::vector<uint8_t> payload(len);
            FillPayload(payload.data(), payload.size());
            std::vector<uint8_t> frame(keel::e2e::kHeaderSize + len + tag);

            const size_t n = keel::e2e::Seal(frame.data(), frame.size(), payload.data(), len,
                                             0x4242u, static_cast<uint32_t>(len));
            CHECK_EQ(n, keel::e2e::kHeaderSize + len);
            CHECK(auth.Seal(frame.data(), n));
            CHECK(auth.Verify(frame.data(), n + tag));

            // tag 之前的字节与原 e2e 帧完全相同：认证是**追加**，不是重写。
            std::vector<uint8_t> plain(keel::e2e::kHeaderSize + len);
            CHECK_EQ(keel::e2e::Seal(plain.data(), plain.size(), payload.data(), len, 0x4242u,
                                     static_cast<uint32_t>(len)),
                     n);
            CHECK(std::memcmp(plain.data(), frame.data(), n) == 0);

            // 幂等：再 Seal 一次（同样的 frame_len）标签不变。
            std::vector<uint8_t> again(frame.begin(), frame.end());
            CHECK(auth.Seal(again.data(), n));
            CHECK(std::memcmp(again.data(), frame.data(), n + tag) == 0);

            // 载荷确实可以被 Checker 以"去掉 tag 的长度"接受。
            Checker checker(0x4242u, static_cast<uint32_t>(len));
            const uint8_t* got = nullptr;
            size_t got_len = 0;
            CHECK_VERDICT(checker.Verify(frame.data(), n, &got, &got_len), Verdict::kOk);
            CHECK_EQ(got_len, len);
        }
    }

    // 最大载荷 0xFFFF：标签在 64 KB 帧上也要正确。
    {
        std::vector<uint8_t> payload(keel::e2e::kMaxPayloadSize);
        FillPayload(payload.data(), payload.size());
        const Authenticator auth = MakeAuth(AuthMode::kMac64);
        std::vector<uint8_t> frame(keel::e2e::kHeaderSize + payload.size() + auth.TagSize());
        const size_t total = SealOne(auth, frame.data(), frame.size(), payload.data(),
                                     payload.size(), 0xFFFFu, 0xFFFFFFFEu);
        CHECK_EQ(total, frame.size());
        CHECK(auth.Verify(frame.data(), total));
        // 载荷里翻一位必须失败（64 KB 也走同一条路径）。
        frame[keel::e2e::kHeaderSize + 65534] ^= 0x01u;
        CHECK(!auth.Verify(frame.data(), total));
    }

    // 超过 0xFFFF 的载荷由 e2e::Seal 拒绝（认证层不改变这个边界）。
    {
        const Authenticator auth = MakeAuth(AuthMode::kMac64);
        std::vector<uint8_t> payload(keel::e2e::kMaxPayloadSize + 1);
        std::vector<uint8_t> frame(keel::e2e::kHeaderSize + payload.size() + auth.TagSize());
        CHECK_EQ(
            keel::e2e::Seal(frame.data(), frame.size(), payload.data(), payload.size(), 1u, 0u),
            0u);
    }
}

// T-U-E2EAUTH-002 单比特翻转：整帧（header + payload + tag）逐位穷举，外加 1 万次
// 定点随机（每次都翻 payload 里的一个 bit）。全部必须 Verify 失败。
//
// 这条是认证层最基础的能力断言：标签覆盖范围里**任何**一位变了都要被发现。穷举比
// 随机强——它把"某个字节忘了进 MAC"这类错误变成确定性失败，而不是概率性漏检。
void BitFlipSweep() {
    constexpr size_t kPayload = 64;
    uint8_t payload[kPayload];
    FillPayload(payload, sizeof(payload));

    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator auth = MakeAuth(mode);
        uint8_t frame[keel::e2e::kHeaderSize + kPayload + 8];
        const size_t n =
            keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x4242u, 3u);
        CHECK_EQ(n, keel::e2e::kHeaderSize + kPayload);
        CHECK(auth.Seal(frame, n));
        const size_t total = n + auth.TagSize();

        // (a) 穷举：整帧 8 * total 个 bit，逐个翻转都必须失败。
        int accepted = 0;
        for (size_t byte = 0; byte < total; ++byte) {
            for (int bit = 0; bit < 8; ++bit) {
                uint8_t mutated[sizeof(frame)];
                std::memcpy(mutated, frame, total);
                mutated[byte] = static_cast<uint8_t>(mutated[byte] ^ (1u << bit));
                if (auth.Verify(mutated, total)) {
                    if (accepted < 3) {
                        std::printf("  bit %zu:%d 被接受（%s）\n", byte, bit, AuthModeName(mode));
                    }
                    ++accepted;
                }
            }
        }
        CHECK_EQ(accepted, 0);
        std::printf("    %-5s 穷举 %zu 位翻转：%d 被接受\n", AuthModeName(mode), 8 * total,
                    accepted);

        // (b) 定点随机：1 万次，每次翻 payload 区间里的一个 bit。
        Lcg rng{0xA17B0001u};
        int survived = 0;
        for (int i = 0; i < 10000; ++i) {
            const uint32_t r = rng.Next();
            const size_t byte = keel::e2e::kHeaderSize + (r % kPayload);
            const int bit = static_cast<int>((r >> 16) % 8u);
            uint8_t mutated[sizeof(frame)];
            std::memcpy(mutated, frame, total);
            mutated[byte] = static_cast<uint8_t>(mutated[byte] ^ (1u << bit));
            if (auth.Verify(mutated, total)) {
                ++survived;
            }
        }
        CHECK_EQ(survived, 0);

        // (c) 双字节同时翻：线性/可分解的"认证"会在这里暴露（两处改动互相抵消）。
        int survived_two = 0;
        for (int i = 0; i < 10000; ++i) {
            const uint32_t r0 = rng.Next();
            const uint32_t r1 = rng.Next();
            const size_t b0 = keel::e2e::kHeaderSize + (r0 % kPayload);
            const size_t b1 = keel::e2e::kHeaderSize + (r1 % kPayload);
            uint8_t mutated[sizeof(frame)];
            std::memcpy(mutated, frame, total);
            mutated[b0] = static_cast<uint8_t>(mutated[b0] ^ static_cast<uint8_t>(1u << (r0 % 8u)));
            mutated[b1] = static_cast<uint8_t>(mutated[b1] ^ static_cast<uint8_t>(1u << (r1 % 8u)));
            if (auth.Verify(mutated, total)) {
                ++survived_two;
            }
        }
        CHECK_EQ(survived_two, 0);

        // 原帧仍然通过：失败是篡改引起的，不是校验器坏了。
        CHECK(auth.Verify(frame, total));
    }
}

// T-U-E2EAUTH-003 序号篡改与重放。
//
// 两件事必须分开证明：
//   (a) 改 seq（并把 CRC **重算成合法**）必须被标签挡住——否则攻击者可以把旧帧
//       "翻新"成新序号，重放防护就没了；
//   (b) 一个**完整且真实**的旧帧能通过 Verify 但过不了 Checker——认证只回答"谁发的"，
//       新鲜性仍由序号状态机负责。两条合起来才是完整答案。
void SeqTamperAndReplay() {
    uint8_t payload[16];
    FillPayload(payload, sizeof(payload));

    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator auth = MakeAuth(mode);
        uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload) + 8];
        const size_t n =
            keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x4242u, 7u);
        CHECK_EQ(n, keel::e2e::kHeaderSize + sizeof(payload));
        CHECK(auth.Seal(frame, n));
        const size_t total = n + auth.TagSize();

        // 攻击者把 seq 从 7 改成 8，并重算 CRC：这帧在 e2e.h 眼里完全合法。
        uint8_t tampered[sizeof(frame)];
        std::memcpy(tampered, frame, total);
        StoreU32Le(tampered + 4, 8u);
        StoreU32Le(tampered, keel::e2e::Crc32c(tampered + 4, n - 4));
        Checker naive(0x4242u, 8u);
        const uint8_t* got = nullptr;
        size_t got_len = 0;
        // 旧防线（只有 CRC）会**接受**它 —— 这就是重放防护缺的那一半。
        CHECK_VERDICT(naive.Verify(tampered, n, &got, &got_len), Verdict::kOk);
        // 认证层拒绝：seq 在标签覆盖范围内。
        CHECK(!auth.Verify(tampered, total));
        std::printf("    %-5s 改 seq 并重算 CRC：Checker=kOk，Auth=拒绝\n", AuthModeName(mode));

        // (b) 整帧重放：Verify 通过（它确实是持钥方发的），Checker 报重复/倒退。
        CHECK(auth.Verify(frame, total));
        Checker fresh(0x4242u, 7u);
        CHECK_VERDICT(fresh.Verify(frame, n, &got, &got_len), Verdict::kOk);
        CHECK_EQ(fresh.expected_seq(), 8u);
        CHECK_VERDICT(fresh.Verify(frame, n, &got, &got_len), Verdict::kDuplicate);

        Checker behind(0x4242u, 9u);  // 接收端已经走到 9
        CHECK_VERDICT(behind.Verify(frame, n, &got, &got_len), Verdict::kReordered);
        CHECK_EQ(behind.expected_seq(), 9u);
    }
}

// T-U-E2EAUTH-004 错误密钥：任何一位不同的密钥都必须被拒绝。
void WrongKey() {
    uint8_t payload[24];
    FillPayload(payload, sizeof(payload));

    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator sender = MakeAuth(mode);
        uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload) + 8];
        const size_t total =
            SealOne(sender, frame, sizeof(frame), payload, sizeof(payload), 0x4242u, 1u);
        CHECK(total != 0);
        CHECK(sender.Verify(frame, total));

        // 完全不同的密钥。
        uint8_t other[16];
        std::memset(other, 0x5A, sizeof(other));
        const Authenticator wrong = MakeAuth(mode, other);
        CHECK(wrong.ok());
        CHECK(!wrong.Verify(frame, total));

        // 只差一位的密钥（最容易被"弱密钥派生"糊弄过去的场景）。
        for (size_t i = 0; i < sizeof(kKey); ++i) {
            for (int bit = 0; bit < 8; ++bit) {
                uint8_t near[16];
                std::memcpy(near, kKey, sizeof(near));
                near[i] = static_cast<uint8_t>(near[i] ^ (1u << bit));
                const Authenticator a = MakeAuth(mode, near);
                CHECK(a.ok());
                if (a.Verify(frame, total)) {
                    std::printf("  密钥 %zu:%d 被接受（%s）\n", i, bit, AuthModeName(mode));
                    ++g_failures;
                }
            }
        }

        // 全零密钥是**一把密钥**，不是"不认证"：用零密钥验别人的帧必须失败。
        uint8_t zeros[16] = {};
        const Authenticator zero = MakeAuth(mode, zeros);
        CHECK(zero.ok());
        CHECK(!zero.Verify(frame, total));
    }
}

// T-U-E2EAUTH-005 F04 复现：攻击者知道 DataID、知道线格式、能重算 CRC，但没有密钥。
//
// 这是本次交付要回答的那个场景。测试刻意先用旧防线（Checker）证明"伪造帧会被接受"，
// 再用认证层证明"现在会被拒绝"——否则读者无法判断我们拦的到底是伪造帧还是坏帧。
void ForgedFrameWithValidCrc() {
    constexpr uint16_t kDataId = 0x4F04u;  // 攻击者当然知道通道 ID
    constexpr size_t kLen = 32;
    uint8_t good_payload[kLen];
    uint8_t evil_payload[kLen];
    FillPayload(good_payload, sizeof(good_payload));
    for (size_t i = 0; i < kLen; ++i) {
        evil_payload[i] = static_cast<uint8_t>(0xFFu - good_payload[i]);
    }

    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator receiver = MakeAuth(mode);
        const size_t tag = receiver.TagSize();

        // 持钥方发出的合法帧（seq = 7）。
        uint8_t good[keel::e2e::kHeaderSize + kLen + 8];
        const size_t good_total =
            SealOne(receiver, good, sizeof(good), good_payload, kLen, kDataId, 7u);
        CHECK(good_total != 0);
        CHECK(receiver.Verify(good, good_total));

        // 攻击者：用现有 e2e::Seal 造一帧 DataID 正确、CRC 完全合法、seq 是"下一个"
        // 的帧（seq = 8），载荷换成它想要的。
        uint8_t forged[keel::e2e::kHeaderSize + kLen + 8];
        const size_t forged_n =
            keel::e2e::Seal(forged, sizeof(forged), evil_payload, kLen, kDataId, 8u);
        CHECK_EQ(forged_n, keel::e2e::kHeaderSize + kLen);

        // 旧防线接受伪造帧：这就是 F04 的"静默损坏：E2E 无认证"。
        Checker naive(kDataId, 8u);
        const uint8_t* got = nullptr;
        size_t got_len = 0;
        CHECK_VERDICT(naive.Verify(forged, forged_n, &got, &got_len), Verdict::kOk);
        CHECK(got != nullptr);
        CHECK_EQ(got_len, kLen);
        CHECK(std::memcmp(got, evil_payload, kLen) == 0);  // 恶意载荷被当成新数据交付

        // 1) 不带标签：拒绝（长度都不够）。
        CHECK(!receiver.Verify(forged, forged_n));
        // 2) 补零当标签：拒绝。
        std::memset(forged + forged_n, 0, tag);
        CHECK(!receiver.Verify(forged, forged_n + tag));
        // 3) 剪贴攻击：把合法帧的标签贴到伪造帧上（同长度、同 DataID、同 label 长度）——
        //    这是"一次已知明文"能给攻击者的全部东西，仍然必须拒绝。
        std::memcpy(forged + forged_n, good + good_total - tag, tag);
        CHECK(!receiver.Verify(forged, forged_n + tag));
        // 4) 反过来：保留伪造帧的合法 CRC 帧体，剪贴合法帧的整个尾部也不成立。
        //    （3）已经覆盖这一方向，这里再加"两个字段各取一半"的拼接。
        std::memcpy(forged + keel::e2e::kHeaderSize, evil_payload, kLen);
        std::memcpy(forged + forged_n, good + good_total - tag, tag);
        CHECK(!receiver.Verify(forged, forged_n + tag));
        // 5) 攻击者用自己的"密钥"（它猜的）签同一帧：拒绝。
        uint8_t guessed[16];
        std::memset(guessed, 0x11, sizeof(guessed));
        const Authenticator attacker = MakeAuth(mode, guessed);
        uint8_t attacker_frame[sizeof(forged)];
        std::memcpy(attacker_frame, forged, forged_n);
        CHECK(attacker.ok());
        CHECK(attacker.Seal(attacker_frame, forged_n));
        CHECK(!receiver.Verify(attacker_frame, forged_n + tag));

        std::printf("    %-5s F04 伪造帧：旧防线 kOk（被接受），认证层 %s\n", AuthModeName(mode),
                    receiver.Verify(forged, forged_n + tag) ? "接受" : "拒绝");

        // 合法帧不受影响。
        CHECK(receiver.Verify(good, good_total));
    }

    // 大量"捕获帧拼接"：攻击者抓 256 帧带标签的真帧，把任意一帧的帧体和另一帧的标签
    // 拼起来（全部同长度、同 DataID），1000 次尝试必须 0 次通过。
    {
        constexpr int kCaptured = 256;
        const Authenticator auth = MakeAuth(AuthMode::kMac64);
        const size_t tag = auth.TagSize();
        std::vector<uint8_t> frames(kCaptured * (keel::e2e::kHeaderSize + kLen + tag));
        const size_t stride = keel::e2e::kHeaderSize + kLen + tag;
        for (int i = 0; i < kCaptured; ++i) {
            const size_t n = SealOne(auth, frames.data() + i * stride, stride, good_payload, kLen,
                                     kDataId, static_cast<uint32_t>(i));
            CHECK_EQ(n, stride);
        }
        Lcg rng{0x5A5A0001u};
        int spliced_accepted = 0;
        for (int i = 0; i < 1000; ++i) {
            const size_t src = rng.Next() % kCaptured;
            const size_t dst = rng.Next() % kCaptured;
            if (src == dst) {
                continue;
            }
            uint8_t attempt[keel::e2e::kHeaderSize + kLen + 8];
            std::memcpy(attempt, frames.data() + src * stride, stride);
            // 帧体取自 dst，标签取自 src。
            std::memcpy(attempt, frames.data() + dst * stride, stride - tag);
            std::memcpy(attempt + stride - tag, frames.data() + src * stride + stride - tag, tag);
            if (auth.Verify(attempt, stride)) {
                ++spliced_accepted;
            }
        }
        CHECK_EQ(spliced_accepted, 0);
        CHECK_EQ(auth.Verify(frames.data(), stride), 1);  // 原帧仍然有效
    }
}

// T-U-E2EAUTH-006 AuthMode::kNone 与 e2e.h 逐字节相同。
//
// 这是"不改现有行为"的证据：kNone 下的 Seal 是纯形状检查、一个字节都不写，输出与
// e2e::Seal 完全一致；e2e_test 的三条黄金向量原样通过。e2e_test 的全部用例与黄金
// 向量因此不需要任何改动（e2e_test 全绿由整树 ctest 证明）。
void NoneModeByteIdentical() {
    const Authenticator none = MakeAuth(AuthMode::kNone, nullptr, 0);
    CHECK(none.ok());
    CHECK(none.mode() == AuthMode::kNone);
    CHECK_EQ(none.TagSize(), 0u);

    // (a) e2e_test 的三条黄金向量：kNone 必须原样接受，且不追加任何字节。
    {
        const uint8_t golden1[15] = {0xB2, 0xFE, 0x9F, 0xA0, 0xEF, 0xBE, 0xAD, 0xDE,
                                     0x34, 0x12, 0x03, 0x00, 0x11, 0x22, 0x33};
        const uint8_t golden2[12] = {0x00, 0xB9, 0x1D, 0xDC, 0xFF, 0xFF,
                                     0xFF, 0xFF, 0xA5, 0x00, 0x00, 0x00};
        uint8_t golden3[28] = {0x9B, 0xFB, 0x03, 0x1D, 0x01, 0x00, 0x00, 0x00, 0x7F, 0x7F,
                               0x10, 0x00, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                               0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};
        CHECK(none.Verify(golden1, sizeof(golden1)));
        CHECK(none.Verify(golden2, sizeof(golden2)));
        CHECK(none.Verify(golden3, sizeof(golden3)));

        // 帧体之后多写 16 字节 0x5A，kNone.Seal 一个字节都不许动。
        uint8_t buf[28 + 16];
        std::memset(buf, 0x5A, sizeof(buf));
        std::memcpy(buf, golden3, sizeof(golden3));
        CHECK(none.Seal(buf, sizeof(golden3)));
        CHECK(std::memcmp(buf, golden3, sizeof(golden3)) == 0);
        for (size_t i = sizeof(golden3); i < sizeof(buf); ++i) {
            CHECK_EQ(buf[i], 0x5Au);
        }
    }

    // (b) 各种载荷长度：kNone 的 Seal 不改变 e2e::Seal 的输出。
    const size_t sizes[] = {0, 1, 3, 8, 12, 100, 1024, 65535};
    for (size_t len : sizes) {
        std::vector<uint8_t> payload(len);
        FillPayload(payload.data(), payload.size());
        std::vector<uint8_t> plain(keel::e2e::kHeaderSize + len);
        std::vector<uint8_t> via_none(keel::e2e::kHeaderSize + len + 16);

        const size_t n = keel::e2e::Seal(plain.data(), plain.size(), payload.data(), len, 0x1357u,
                                         static_cast<uint32_t>(len * 3));
        CHECK_EQ(n, keel::e2e::kHeaderSize + len);
        std::memset(via_none.data(), 0x5A, via_none.size());
        CHECK_EQ(keel::e2e::Seal(via_none.data(), via_none.size(), payload.data(), len, 0x1357u,
                                 static_cast<uint32_t>(len * 3)),
                 n);
        CHECK(none.Seal(via_none.data(), n));
        CHECK(std::memcmp(via_none.data(), plain.data(), n) == 0);
        CHECK(none.Verify(via_none.data(), n));
        // 尾部 16 字节没被动过。
        for (size_t i = n; i < via_none.size(); ++i) {
            CHECK_EQ(via_none[i], 0x5Au);
        }
    }
}

// T-U-E2EAUTH-007 形状检查与参数拒绝：任何畸形输入都必须返回 false，且不写半截。
void TagShapeAndRejects() {
    uint8_t payload[8];
    FillPayload(payload, sizeof(payload));

    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator auth = MakeAuth(mode);
        const size_t tag = auth.TagSize();
        uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload) + 8];
        const size_t n =
            keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x0101u, 0u);
        CHECK_EQ(n, keel::e2e::kHeaderSize + sizeof(payload));

        // Seal 拒绝：空的、太短的、length 字段不自洽的。
        CHECK(!auth.Seal(nullptr, 0));
        CHECK(!auth.Seal(frame, keel::e2e::kHeaderSize - 1));

        uint8_t bad_len[sizeof(frame)];
        std::memcpy(bad_len, frame, n);
        bad_len[10] = 9;  // length 说 9，实际帧体 8
        bad_len[11] = 0;
        std::memset(bad_len + n, 0x5A, sizeof(bad_len) - n);
        CHECK(!auth.Seal(bad_len, n));
        for (size_t i = n; i < sizeof(bad_len); ++i) {
            CHECK_EQ(bad_len[i], 0x5Au);  // 失败不得留下半截标签
        }

        // Verify 拒绝：空、比"头 + 标签"短、标签缺字节、尾部多字节、length 不自洽。
        CHECK(auth.Seal(frame, n));
        const size_t total = n + tag;
        CHECK(auth.Verify(frame, total));
        CHECK(!auth.Verify(nullptr, 0));
        CHECK(!auth.Verify(frame, keel::e2e::kHeaderSize + tag - 1));
        CHECK(!auth.Verify(frame, total - 1));  // 标签少 1 字节
        CHECK(!auth.Verify(frame, total + 1));  // 尾随垃圾
        CHECK(!auth.Verify(frame, n));          // 完全没有标签

        uint8_t bad_frame[sizeof(frame)];
        std::memcpy(bad_frame, frame, total);
        bad_frame[10] = static_cast<uint8_t>(bad_frame[10] + 1u);
        CHECK(!auth.Verify(bad_frame, total));

        // 有效对象之外：默认构造 / Create 失败的对象一律拒绝（不能 fail-open 成 kNone）。
        const Authenticator invalid;
        CHECK(!invalid.ok());
        CHECK(invalid.mode() == AuthMode::kNone);
        CHECK_EQ(invalid.TagSize(), 0u);
        CHECK(!invalid.Seal(frame, n));
        CHECK(!invalid.Verify(frame, total));
    }

    // kNone 也做形状检查（它是策略对象，不是"永远放行"）。
    const Authenticator none = MakeAuth(AuthMode::kNone, nullptr, 0);
    uint8_t frame[keel::e2e::kHeaderSize + 4];
    CHECK_EQ(keel::e2e::Seal(frame, sizeof(frame), "abcd", 4, 0x0101u, 0u), sizeof(frame));
    CHECK(none.Verify(frame, sizeof(frame)));
    CHECK(!none.Verify(frame, sizeof(frame) - 1));
    CHECK(!none.Verify(frame, sizeof(frame) + 1));
    CHECK(!none.Verify(nullptr, 0));
    CHECK(!none.Seal(frame, 11));
}

// T-U-E2EAUTH-008 密钥参数：空密钥 / 短密钥 / 非法模式必须创建失败；超长密钥截断。
void CreateRejectsBadKeys() {
    // 空密钥与短密钥。
    const size_t bad_lens[] = {0, 1, 8, 15};
    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        for (size_t len : bad_lens) {
            const Authenticator a = MakeAuth(mode, kKey, len);
            CHECK(!a.ok());
            CHECK_EQ(a.TagSize(), 0u);
            // 缓冲区按"最坏情况也要放得下标签"分配：Seal 的契约是调用方保证
            // frame 之后还有 TagSize() 字节（签名里没有容量参数）。
            uint8_t frame[keel::e2e::kHeaderSize + keel::e2e::kAuthTagSizeMac64];
            CHECK_EQ(keel::e2e::Seal(frame, keel::e2e::kHeaderSize, nullptr, 0, 0x0101u, 0u),
                     keel::e2e::kHeaderSize);
            CHECK(!a.Seal(frame, keel::e2e::kHeaderSize));
            CHECK(!a.Verify(frame, keel::e2e::kHeaderSize));
        }
        // nullptr 密钥，即使长度写了 16。
        const Authenticator null_key =
            Authenticator::Create(mode, nullptr, keel::e2e::kAuthKeySize);
        CHECK(!null_key.ok());
        CHECK_EQ(null_key.TagSize(), 0u);
    }

    // kNone：不需要密钥；给了密钥反而必须失败（否则调用方以为流量被保护了）。
    CHECK(MakeAuth(AuthMode::kNone, nullptr, 0).ok());
    CHECK(!MakeAuth(AuthMode::kNone, kKey, 16).ok());
    CHECK(!MakeAuth(AuthMode::kNone, nullptr, 16).ok());

    // 非法枚举值。
    const AuthMode bogus = static_cast<AuthMode>(7);
    const Authenticator invalid_mode = Authenticator::Create(bogus, AsKey(kKey), sizeof(kKey));
    CHECK(!invalid_mode.ok());
    CHECK_EQ(invalid_mode.TagSize(), 0u);
    CHECK(std::strcmp(AuthModeName(bogus), "unknown") == 0);
    CHECK(std::strcmp(AuthModeName(AuthMode::kNone), "none") == 0);
    CHECK(std::strcmp(AuthModeName(AuthMode::kMac32), "mac32") == 0);
    CHECK(std::strcmp(AuthModeName(AuthMode::kMac64), "mac64") == 0);

    // 恰好 16 字节：成功。更长：只取前 16 字节（文档化的截断，不增加强度）。
    uint8_t long_key[32];
    std::memcpy(long_key, kKey, sizeof(kKey));
    std::memset(long_key + sizeof(kKey), 0xC3, sizeof(long_key) - sizeof(kKey));

    uint8_t payload[8];
    FillPayload(payload, sizeof(payload));
    uint8_t a_frame[keel::e2e::kHeaderSize + sizeof(payload) + 8];
    uint8_t b_frame[keel::e2e::kHeaderSize + sizeof(payload) + 8];
    const Authenticator short_key = MakeAuth(AuthMode::kMac64, kKey, 16);
    const Authenticator truncated = MakeAuth(AuthMode::kMac64, long_key, sizeof(long_key));
    CHECK(short_key.ok());
    CHECK(truncated.ok());
    const size_t n =
        keel::e2e::Seal(a_frame, sizeof(a_frame), payload, sizeof(payload), 0x0202u, 0u);
    std::memcpy(b_frame, a_frame, n);
    CHECK(short_key.Seal(a_frame, n));
    CHECK(truncated.Seal(b_frame, n));
    CHECK(std::memcmp(a_frame, b_frame, n + short_key.TagSize()) == 0);
    CHECK(short_key.Verify(b_frame, n + truncated.TagSize()));
}

// T-U-E2EAUTH-009 SipHash-2-4 的公开测试向量。
//
// 期望值来自 SipHash 参考实现（veorq/SipHash）的 vectors[64][8]：key = 00..0f、
// in[i] = i。长度 0..6 与 15 在公开向量集里逐字节可查；这里把它们作为**跨实现**
// 判据，证明我们算的是 SipHash-2-4，而不是"某个自洽的 64 位混合函数"。
void SipHashPublishedVectors() {
    struct Vec {
        size_t len;
        uint64_t expect;
    };
    // 消息 = 0x00, 0x01, ..., 0x(len-1)。
    const Vec vectors[] = {
        {0, 0x726FDB47DD0E0E31ull},  {1, 0x74F839C593DC67FDull},  {2, 0x0D6C8009D9A94F5Aull},
        {3, 0x85676696D7FB7E2Dull},  {4, 0xCF2794E0277187B7ull},  {5, 0x18765564CD99A68Dull},
        {6, 0xCBC9466E58FEE3CEull},  {7, 0xAB0200F58B01D137ull},  {8, 0x93F5F5799A932462ull},
        {15, 0xA129CA6149BE45E5ull}, {16, 0x3F2ACC7F57C29BDBull}, {31, 0x32D892FAD841C342ull},
        {32, 0x7127512F72F27CCEull}, {63, 0x958A324CEB064572ull},
    };

    uint8_t msg[64];
    for (size_t i = 0; i < sizeof(msg); ++i) {
        msg[i] = static_cast<uint8_t>(i);
    }
    for (const Vec& v : vectors) {
        const uint64_t got = keel::e2e::SipHash24(kKey, sizeof(kKey), msg, v.len);
        if (got != v.expect) {
            std::printf("  SipHash len=%zu got=%016llX want=%016llX\n", v.len,
                        static_cast<unsigned long long>(got),
                        static_cast<unsigned long long>(v.expect));
            ++g_failures;
        }
    }

    // 零密钥 + 空消息：CPython / 参考实现都用的锚点值。
    const uint8_t zero_key[16] = {};
    CHECK_EQ(keel::e2e::SipHash24(zero_key, sizeof(zero_key), nullptr, 0), 0x1E924B9D737700D7ull);

    // 非法参数：返回 0（fail-closed），不产出"看起来像标签"的值。
    CHECK_EQ(keel::e2e::SipHash24(nullptr, 16, msg, 8), 0u);
    CHECK_EQ(keel::e2e::SipHash24(kKey, 15, msg, 8), 0u);
    CHECK_EQ(keel::e2e::SipHash24(kKey, 32, msg, 8), 0u);
    CHECK_EQ(keel::e2e::SipHash24(kKey, 16, nullptr, 8), 0u);
    CHECK_EQ(keel::e2e::SipHash24(kKey, 16, nullptr, 0), keel::e2e::SipHash24(kKey, 16, msg, 0));

    std::printf("    SipHash-2-4 公开向量 %zu 条全部匹配\n", sizeof(vectors) / sizeof(vectors[0]));
}

// T-U-E2EAUTH-010 帧标签的黄金向量 + 跨实现互操作。
//
// 帧字节是手写的（A/B/C 直接来自 e2e_test 的黄金向量，D 是 seq=0x2A、data_id=0x4242、
// 载荷 0x00..0x3F 的 76 字节帧），标签由独立的 Python 参考实现算出。所以这条同时
// 钉住三件事：SipHash-2-4 本身、标签的覆盖范围（整帧）、以及"另一套实现签的帧我们
// 收得下"（多厂商 ECU 的前提）。
void FrameGoldenVectors() {
    struct Golden {
        const char* label;
        const uint8_t* frame;
        size_t frame_len;
        uint8_t tag32[4];
        uint8_t tag64[8];
    };

    static const uint8_t frame_a[15] = {0xB2, 0xFE, 0x9F, 0xA0, 0xEF, 0xBE, 0xAD, 0xDE,
                                        0x34, 0x12, 0x03, 0x00, 0x11, 0x22, 0x33};
    static const uint8_t frame_b[12] = {0x00, 0xB9, 0x1D, 0xDC, 0xFF, 0xFF,
                                        0xFF, 0xFF, 0xA5, 0x00, 0x00, 0x00};
    static const uint8_t frame_c[28] = {0x9B, 0xFB, 0x03, 0x1D, 0x01, 0x00, 0x00, 0x00, 0x7F, 0x7F,
                                        0x10, 0x00, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                        0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};
    static const uint8_t frame_d[76] = {
        0x2D, 0x31, 0xC2, 0x39, 0x2A, 0x00, 0x00, 0x00, 0x42, 0x42, 0x40, 0x00, 0x00,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x0D,
        0x0E, 0x0F, 0x10, 0x11, 0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1A,
        0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26, 0x27,
        0x28, 0x29, 0x2A, 0x2B, 0x2C, 0x2D, 0x2E, 0x2F, 0x30, 0x31, 0x32, 0x33, 0x34,
        0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x3B, 0x3C, 0x3D, 0x3E, 0x3F};

    const Golden goldens[] = {
        {"A",
         frame_a,
         sizeof(frame_a),
         {0x97, 0x3C, 0xA2, 0x9E},
         {0x97, 0x3C, 0xA2, 0x9E, 0x18, 0x17, 0xAD, 0xCD}},
        {"B",
         frame_b,
         sizeof(frame_b),
         {0x95, 0x6E, 0x8F, 0x45},
         {0x95, 0x6E, 0x8F, 0x45, 0x5A, 0x14, 0x3F, 0x99}},
        {"C",
         frame_c,
         sizeof(frame_c),
         {0x37, 0x4D, 0xF3, 0xDF},
         {0x37, 0x4D, 0xF3, 0xDF, 0xF9, 0x0D, 0x71, 0x0B}},
        {"D",
         frame_d,
         sizeof(frame_d),
         {0xD1, 0xD9, 0x50, 0xC1},
         {0xD1, 0xD9, 0x50, 0xC1, 0xDE, 0xD6, 0xE9, 0x5B}},
    };

    // 先确认 D 确实是 e2e::Seal 会产出的帧（证明黄金向量的输入是合法帧，
    // 而不是一段随便的字节）。CRC 的计算与 e2e.h 的"覆盖 [seq, payload]"一致。
    {
        uint8_t payload[64];
        for (size_t i = 0; i < sizeof(payload); ++i) {
            payload[i] = static_cast<uint8_t>(i);
        }
        uint8_t built[76];
        CHECK_EQ(keel::e2e::Seal(built, sizeof(built), payload, sizeof(payload), 0x4242u, 0x2Au),
                 sizeof(built));
        CHECK(std::memcmp(built, frame_d, sizeof(frame_d)) == 0);
    }

    for (const Golden& g : goldens) {
        // 最大的黄金帧 D 是 76 字节，加 8 字节标签 = 84；这里留一倍余量，
        // 免得以后加一条更长的向量时又要在 ASan 下才暴露越界。
        uint8_t wire[160];
        // kMac32
        {
            const Authenticator auth = MakeAuth(AuthMode::kMac32);
            std::memcpy(wire, g.frame, g.frame_len);
            std::memset(wire + g.frame_len, 0, sizeof(wire) - g.frame_len);
            CHECK(auth.Seal(wire, g.frame_len));
            if (std::memcmp(wire + g.frame_len, g.tag32, sizeof(g.tag32)) != 0) {
                PrintHex(g.label, wire + g.frame_len, sizeof(g.tag32));
                std::printf("  期望 tag32 见 FrameGoldenVectors\n");
                ++g_failures;
            }
            // 另一套实现签出来的整帧（帧体 + 标签）我们必须收得下。
            CHECK(auth.Verify(wire, g.frame_len + auth.TagSize()));
        }
        // kMac64
        {
            const Authenticator auth = MakeAuth(AuthMode::kMac64);
            std::memcpy(wire, g.frame, g.frame_len);
            std::memset(wire + g.frame_len, 0, sizeof(wire) - g.frame_len);
            CHECK(auth.Seal(wire, g.frame_len));
            if (std::memcmp(wire + g.frame_len, g.tag64, sizeof(g.tag64)) != 0) {
                PrintHex(g.label, wire + g.frame_len, sizeof(g.tag64));
                std::printf("  期望 tag64 见 FrameGoldenVectors\n");
                ++g_failures;
            }
            CHECK(auth.Verify(wire, g.frame_len + auth.TagSize()));
            // MAC32 的标签就是 MAC64 标签的低 32 位（线格式的一部分）。
            CHECK(std::memcmp(wire + g.frame_len, g.tag32, sizeof(g.tag32)) == 0);
        }
    }

    // 手工拼出的完整线上帧（帧体 + 黄金标签）必须被接受：证明验证路径不看别的。
    {
        const Authenticator auth = MakeAuth(AuthMode::kMac64);
        uint8_t wire[15 + 8];
        std::memcpy(wire, frame_a, sizeof(frame_a));
        std::memcpy(wire + sizeof(frame_a), goldens[0].tag64, sizeof(goldens[0].tag64));
        CHECK(auth.Verify(wire, sizeof(wire)));
        wire[sizeof(wire) - 1] ^= 0x80u;
        CHECK(!auth.Verify(wire, sizeof(wire)));
    }
}

// T-U-E2EAUTH-011 认证 + 序号状态机的串联用法（生产接线的标准姿势）。
//
// 断言：
//   - 认证通过的帧才交给 Checker；Checker 收到的是去掉标签后的长度；
//   - 伪造帧被认证层挡住，**不推进** Checker 的 expected_seq（否则伪造帧能把
//     接收端拖到任意序号）；
//   - 真实旧帧重放：认证通过但 Checker 判 kDuplicate，载荷不交出；
//   - 100 帧正常流全部 kOk。
void AuthCheckerPipeline() {
    constexpr uint16_t kDataId = 0x0C0Cu;
    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator auth = MakeAuth(mode);
        const size_t tag = auth.TagSize();
        Checker checker(kDataId, 0u);
        std::vector<uint8_t> frame(keel::e2e::kHeaderSize + 16 + tag);
        std::vector<uint8_t> payload(16);

        for (uint32_t seq = 0; seq < 100; ++seq) {
            FillPayload(payload.data(), payload.size());
            payload[0] = static_cast<uint8_t>(seq);
            const size_t total = SealOne(auth, frame.data(), frame.size(), payload.data(),
                                         payload.size(), kDataId, seq);
            CHECK_EQ(total, frame.size());
            CHECK(auth.Verify(frame.data(), total));
            const uint8_t* got = nullptr;
            size_t got_len = 0;
            CHECK_VERDICT(checker.Verify(frame.data(), total - tag, &got, &got_len), Verdict::kOk);
            CHECK_EQ(got_len, payload.size());
        }
        CHECK_EQ(checker.expected_seq(), 100u);

        // 伪造帧（合法 CRC、正确 DataID、seq = 下一个）被认证层挡住，状态不动。
        // 缓冲区按最坏情况留出标签空间：Verify 的 frame_len 是调用方声明的长度，
        // 声明得比实际缓冲区长就是自己的越界（ASan 下会当场报）。
        const size_t forged_body = keel::e2e::kHeaderSize + 16;
        std::vector<uint8_t> forged(forged_body + keel::e2e::kAuthTagSizeMac64);
        CHECK_EQ(keel::e2e::Seal(forged.data(), forged.size(), payload.data(), payload.size(),
                                 kDataId, 100u),
                 forged_body);
        CHECK(!auth.Verify(forged.data(), forged_body + tag));
        CHECK_EQ(checker.expected_seq(), 100u);

        // 攻击者滑到"正确的下一个序号"也没用：没有标签就是过不去。
        CHECK(!auth.Verify(forged.data(), forged_body));
        CHECK_EQ(checker.expected_seq(), 100u);
    }
}

// T-U-E2EAUTH-012 吞吐：1 KB / 64 KB 的 Seal 与 Verify，单位 MB/s。
//
// 只打印、不做硬门禁（绝对值随机型/频率/负载变化）。判据是与 CRC-32C 的对照：
// 认证比 CRC 贵 4–9 倍，这是"给每帧加认证"的真实成本，见 docs/38 §6。
void AuthThroughput() {
    struct Shape {
        const char* label;
        size_t payload;
    };
    // 64 KB 用 length 字段的上限 65535（65536 会被 e2e::Seal 拒绝，不是认证层的事）。
    // 64 B 是典型控制帧尺寸：它的成本由 SipHash 的固定开销（初始化 + 终结 6 轮）
    // 主导，和 1 KB 的"每字节成本"不是一回事。
    const Shape shapes[] = {{"64 B", 64}, {"1 KB", 1024}, {"64 KB", keel::e2e::kMaxPayloadSize}};

    uint64_t sink = 0;
    for (AuthMode mode : {AuthMode::kMac32, AuthMode::kMac64}) {
        const Authenticator auth = MakeAuth(mode);
        const size_t tag = auth.TagSize();

        for (const Shape& shape : shapes) {
            std::vector<uint8_t> payload(shape.payload);
            FillDeterministic(payload.data(), payload.size());
            std::vector<uint8_t> frame(keel::e2e::kHeaderSize + shape.payload + tag);
            const size_t n = keel::e2e::Seal(frame.data(), frame.size(), payload.data(),
                                             payload.size(), 0x0E2Eu, 0u);
            CHECK_EQ(n, keel::e2e::kHeaderSize + shape.payload);
            CHECK(auth.Seal(frame.data(), n));
            const size_t total = n + tag;
            CHECK(auth.Verify(frame.data(), total));

            const size_t bytes = total;
            // Seal：每次重算同一段字节（不许编译器把循环折叠掉：返回值参与 sink）。
            double seal_mbps = 0.0;
            double seal_ns = 0.0;
            {
                uint64_t local = 0;
                size_t calls = 0;
                const auto start = std::chrono::steady_clock::now();
                double elapsed = 0.0;
                do {
                    for (int i = 0; i < 64; ++i) {
                        local += auth.Seal(frame.data(), n) ? 1u : 0u;
                        ++calls;
                    }
                    elapsed =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
                            .count();
                } while (elapsed < 0.15);
                sink += local;
                seal_mbps = static_cast<double>(calls) * static_cast<double>(bytes) / elapsed / 1e6;
                seal_ns = elapsed * 1e9 / static_cast<double>(calls);
            }
            // Verify
            double verify_mbps = 0.0;
            double verify_ns = 0.0;
            {
                uint64_t local = 0;
                size_t calls = 0;
                const auto start = std::chrono::steady_clock::now();
                double elapsed = 0.0;
                do {
                    for (int i = 0; i < 64; ++i) {
                        local += auth.Verify(frame.data(), total) ? 1u : 0u;
                        ++calls;
                    }
                    elapsed =
                        std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
                            .count();
                } while (elapsed < 0.15);
                sink += local;
                verify_mbps =
                    static_cast<double>(calls) * static_cast<double>(bytes) / elapsed / 1e6;
                verify_ns = elapsed * 1e9 / static_cast<double>(calls);
            }

            std::printf(
                "    %-5s %-6s Seal %8.2f MB/s (%9.1f ns/帧)  Verify %8.2f MB/s (%9.1f ns/帧)\n",
                AuthModeName(mode), shape.label, seal_mbps, seal_ns, verify_mbps, verify_ns);
        }
    }

    // CRC-32C 参照（同机、同 buffer，用来给"认证贵多少"一个比例）。
    {
        std::vector<uint8_t> buf(65536);
        FillDeterministic(buf.data(), buf.size());
        for (const Shape& shape : shapes) {
            const keel::e2e::Crc32cThroughputResult r = keel::e2e::Crc32cThroughput(
                keel::e2e::Crc32cKernel::kAuto, buf.data(), shape.payload, 0.1);
            std::printf("    CRC-32C %-6s %8.2f GB/s (%9.1f ns/帧)  [对照]\n", shape.label,
                        r.gb_per_second, r.ns_per_call);
            sink += r.checksum;
        }
    }
    std::printf("    (sink=%llu，非 0 表示两个循环都真的执行了)\n",
                static_cast<unsigned long long>(sink));
}

}  // namespace

int main() {
    struct {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"RoundTrip", RoundTrip},
        {"BitFlipSweep", BitFlipSweep},
        {"SeqTamperAndReplay", SeqTamperAndReplay},
        {"WrongKey", WrongKey},
        {"ForgedFrameWithValidCrc", ForgedFrameWithValidCrc},
        {"NoneModeByteIdentical", NoneModeByteIdentical},
        {"TagShapeAndRejects", TagShapeAndRejects},
        {"CreateRejectsBadKeys", CreateRejectsBadKeys},
        {"SipHashPublishedVectors", SipHashPublishedVectors},
        {"FrameGoldenVectors", FrameGoldenVectors},
        {"AuthCheckerPipeline", AuthCheckerPipeline},
        {"AuthThroughput", AuthThroughput},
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
