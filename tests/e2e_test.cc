// Keel E2E 校验模块的测试。
//
// 规格见 docs/04-safety.md §2.4。覆盖通信维度的五类失效：
// 篡改（CRC）、伪装（DataID）、丢失、重复、乱序，外加截断与序号回绕。
//
// 与 ring_test.cc 一样：不用 gtest，CHECK 计数 + main 返回退出码。
// 用例命名对应 docs/19-test-matrix.md 的 L1 层（纯函数、无 IO、无并发）。

#include "keel/e2e.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using keel::e2e::Checker;
using keel::e2e::Crc32cKernel;
using keel::e2e::Header;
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

// 独立的线上布局解码：测试不借用实现里的 detail，避免"用被测代码验证被测代码"。
uint32_t DecodeU32Le(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t DecodeU16Le(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8));
}

// 填充可预测的载荷：第 i 字节 = i * 7 + 3（避开全零/全同，位翻转更"像"真）。
void FillPayload(uint8_t* p, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        p[i] = static_cast<uint8_t>((i * 7 + 3) & 0xFFu);
    }
}

// 确定性语料：x = x * 1103515245 + 12345（mod 2^32），取第 16..23 位。
// 指纹常数由**独立的 Python 参考实现**对同一字节流算出（不经过 e2e.h），
// 所以下面 Crc32cCrossArchFingerprint 的断言是跨实现判据，不是自证。
void FillDeterministic(uint8_t* p, size_t n) {
    uint32_t x = 0x12345678u;
    for (size_t i = 0; i < n; ++i) {
        x = x * 1103515245u + 12345u;
        p[i] = static_cast<uint8_t>((x >> 16) & 0xFFu);
    }
}

// 校验"被接受帧"的出参。先判空再比较：实现出错时出参可能是 nullptr，
// 测试自己不能因此段错误（否则拿到的是崩溃而不是可读的失败名）。
void CheckAcceptedPayload(const uint8_t* got, size_t got_len, const uint8_t* want,
                          size_t want_len) {
    CHECK(got != nullptr);
    CHECK_EQ(got_len, want_len);
    if (got != nullptr && got_len == want_len) {
        CHECK(std::memcmp(got, want, want_len) == 0);
    }
}

// ------------------------------------------------------------------ 用例

// T-U-E2E-001 CRC-32C 已知测试向量（规格验收项）。
void Crc32cKnownVectors() {
    // 标准 CRC-32C 的 check 值，任务书硬性要求。
    CHECK_EQ(keel::e2e::Crc32c("123456789", 9), 0xE3069283u);

    // 空输入：寄存器初值 0xFFFFFFFF 异或输出 0xFFFFFFFF = 0。
    CHECK_EQ(keel::e2e::Crc32c("", 0), 0u);
    // nullptr + len 0 与空输入等价。
    CHECK_EQ(keel::e2e::Crc32c(nullptr, 0), 0u);

    // 广泛引用的 CRC-32C 向量（与 Python 参考实现交叉验证）。
    const char* fox = "The quick brown fox jumps over the lazy dog";
    CHECK_EQ(keel::e2e::Crc32c(fox, std::strlen(fox)), 0x22620404u);

    // 0x00..0xFF 全字节：覆盖查表全部 256 项（任何一项错都会体现在这里）。
    uint8_t ramp[256];
    for (size_t i = 0; i < sizeof(ramp); ++i) {
        ramp[i] = static_cast<uint8_t>(i);
    }
    CHECK_EQ(keel::e2e::Crc32c(ramp, sizeof(ramp)), 0x9C44184Bu);

    // 4 个零字节：Seal/Verify 里 crc 字段占位值的参考点。
    const uint8_t zeros[4] = {0, 0, 0, 0};
    CHECK_EQ(keel::e2e::Crc32c(zeros, sizeof(zeros)), 0x48674BC7u);
}

// T-U-E2E-002 seed 的拼接语义：Crc32c(a||b) == Crc32c(b, seed=Crc32c(a))。
// 这条性质是"crc 字段自身不参与计算"能成立的前提（收侧只需从偏移 4 续算）。
void Crc32cSeedChaining() {
    const char* a = "keel-e2e/";
    const char* b = "payload";
    const size_t la = std::strlen(a);
    const size_t lb = std::strlen(b);

    char both[64];
    std::memcpy(both, a, la);
    std::memcpy(both + la, b, lb);
    const uint32_t whole = keel::e2e::Crc32c(both, la + lb);
    const uint32_t split = keel::e2e::Crc32c(b, lb, keel::e2e::Crc32c(a, la));
    CHECK_EQ(split, whole);

    // 非零 seed 的固定向量（Python 参考实现）。
    CHECK_EQ(keel::e2e::Crc32c("123456789", 9, 0x12345678u), 0x27D87B6Au);
    // seed 在空输入上必须原样返回（可作无操作的续算）。
    CHECK_EQ(keel::e2e::Crc32c(nullptr, 0, 0xCAFEBABEu), 0xCAFEBABEu);
}

// T-U-E2E-003 正常往返：Seal → Verify 返回 kOk，载荷逐字节一致。
void RoundTrip() {
    uint8_t payload[37];
    for (size_t i = 0; i < sizeof(payload); ++i) {
        payload[i] = static_cast<uint8_t>(i * 7 + 3);
    }
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];

    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x4242u, 7u);
    CHECK_EQ(n, sizeof(frame));

    Checker checker(0x4242u, 7u);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(frame, n, &got, &got_len), Verdict::kOk);
    CHECK_EQ(got_len, sizeof(payload));
    // 零拷贝：载荷指针必须落在帧内偏移 12 处。
    CHECK(got == frame + keel::e2e::kHeaderSize);
    CheckAcceptedPayload(got, got_len, payload, sizeof(payload));
    CHECK_EQ(checker.expected_seq(), 8u);
}

// T-U-E2E-004 空载荷：length = 0 是合法帧（心跳/门铃一类），不能被当成截断。
void EmptyPayload() {
    uint8_t frame[keel::e2e::kHeaderSize];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), nullptr, 0, 0x0101u, 0u);
    CHECK_EQ(n, sizeof(frame));
    CHECK_EQ(DecodeU16Le(frame + 10), 0u);

    Checker checker(0x0101u, 0u);
    const uint8_t* got = nullptr;
    size_t got_len = 1;
    CHECK_VERDICT(checker.Verify(frame, n, &got, &got_len), Verdict::kOk);
    CHECK_EQ(got_len, 0u);
    CHECK(got != nullptr);  // 指向帧尾的合法指针，不是 nullptr
}

// T-U-E2E-005 最大载荷 65535（length 字段的边界），以及 +1 必须被 Seal 拒绝。
void MaxPayloadBoundary() {
    std::vector<uint8_t> payload(keel::e2e::kMaxPayloadSize);
    FillPayload(payload.data(), payload.size());
    std::vector<uint8_t> frame(keel::e2e::kHeaderSize + payload.size());

    const size_t n = keel::e2e::Seal(frame.data(), frame.size(), payload.data(), payload.size(),
                                     0xFFFFu, 0xFFFFFFFEu);
    CHECK_EQ(n, frame.size());

    Checker checker(0xFFFFu, 0xFFFFFFFEu);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(frame.data(), n, &got, &got_len), Verdict::kOk);
    CHECK_EQ(got_len, payload.size());
    CheckAcceptedPayload(got, got_len, payload.data(), payload.size());

    // 长度放不进 16 位：必须拒绝，且不得依赖 out_cap 恰好不够来"碰巧"拒绝。
    std::vector<uint8_t> too_big(keel::e2e::kMaxPayloadSize + 1);
    std::vector<uint8_t> big_frame(keel::e2e::kHeaderSize + too_big.size());
    CHECK_EQ(keel::e2e::Seal(big_frame.data(), big_frame.size(), too_big.data(), too_big.size(),
                             0xFFFFu, 0u),
             0u);
}

// T-U-E2E-006 连续序号流：一帧不丢时全部 kOk，且 expected_seq 单调推进到 64。
void ContinuousSequence() {
    Checker checker(0x00A5u, 0u);
    for (uint32_t seq = 0; seq < 64; ++seq) {
        uint8_t payload[8];
        for (size_t i = 0; i < sizeof(payload); ++i) {
            payload[i] = static_cast<uint8_t>(seq + i);
        }
        uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
        const size_t n =
            keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x00A5u, seq);
        CHECK_EQ(n, sizeof(frame));

        const uint8_t* got = nullptr;
        size_t got_len = 0;
        CHECK_VERDICT(checker.Verify(frame, n, &got, &got_len), Verdict::kOk);
        CHECK_EQ(got_len, sizeof(payload));
        CheckAcceptedPayload(got, got_len, payload, sizeof(payload));
    }
    CHECK_EQ(checker.expected_seq(), 64u);
}

// T-U-E2E-007 单比特翻转全扫：12 + 16 字节帧的全部 224 个位置都必须被检出，
// 且判定与"被翻转的是哪个字段"一致（这是字段检查优先级的端到端证据）：
//   crc 字段    → kBadCrc      （存储值与重算值不符）
//   seq 字段    → kBadCrc      （CRC 覆盖 seq，先于序号判断）
//   data_id     → kBadDataId   （身份检查先于 CRC，伪装不能被降级成 kBadCrc）
//   length      → kTruncated   （长度自洽检查最先做）
//   payload     → kBadCrc
void SingleBitFlipSweep() {
    uint8_t payload[16];
    FillPayload(payload, sizeof(payload));
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x0077u, 3u);
    CHECK_EQ(n, sizeof(frame));

    int crc_hits = 0;
    int id_hits = 0;
    int trunc_hits = 0;

    for (size_t byte = 0; byte < n; ++byte) {
        for (int bit = 0; bit < 8; ++bit) {
            uint8_t mutated[sizeof(frame)];
            std::memcpy(mutated, frame, n);
            mutated[byte] = static_cast<uint8_t>(mutated[byte] ^ (1u << bit));

            Verdict want = Verdict::kBadCrc;
            if (byte < 4) {
                want = Verdict::kBadCrc;
            } else if (byte < 8) {
                want = Verdict::kBadCrc;
            } else if (byte < 10) {
                want = Verdict::kBadDataId;
            } else if (byte < keel::e2e::kHeaderSize) {
                want = Verdict::kTruncated;
            } else {
                want = Verdict::kBadCrc;
            }

            Checker checker(0x0077u, 3u);
            const uint8_t* got = frame;
            size_t got_len = 12345;
            const Verdict v = checker.Verify(mutated, n, &got, &got_len);
            if (v != want) {
                std::printf("  bit %zu:%d → %s, want %s\n", byte, bit, VerdictName(v),
                            VerdictName(want));
                ++g_failures;
            }
            // 失败路径必须清空出参，不能把上一帧/垃圾指针漏出去。
            CHECK(got == nullptr);
            CHECK_EQ(got_len, 0u);
            if (v == Verdict::kBadCrc) {
                ++crc_hits;
            } else if (v == Verdict::kBadDataId) {
                ++id_hits;
            } else if (v == Verdict::kTruncated) {
                ++trunc_hits;
            }
        }
    }
    CHECK_EQ(crc_hits, 8 * (4 + 4 + 16));  // crc + seq + payload
    CHECK_EQ(id_hits, 8 * 2);              // data_id
    CHECK_EQ(trunc_hits, 8 * 2);           // length
}

// T-U-E2E-008 伪装：data_id 不符必须报 kBadDataId，即使 CRC 同时是坏的。
void DataIdMismatch() {
    uint8_t payload[4] = {1, 2, 3, 4};
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x1111u, 0u);

    Checker wrong_channel(0x2222u, 0u);
    const uint8_t* got = frame;
    size_t got_len = 9;
    CHECK_VERDICT(wrong_channel.Verify(frame, n, &got, &got_len), Verdict::kBadDataId);
    CHECK(got == nullptr);
    CHECK_EQ(got_len, 0u);
    // 伪装帧不得推进接收端状态。
    CHECK_EQ(wrong_channel.expected_seq(), 0u);

    // 身份先于完整性：data_id 与 crc 同时坏掉仍报 kBadDataId，而不是被 CRC 吞掉。
    uint8_t mutated[sizeof(frame)];
    std::memcpy(mutated, frame, n);
    mutated[8] = static_cast<uint8_t>(mutated[8] ^ 0x01u);
    mutated[0] = static_cast<uint8_t>(mutated[0] ^ 0x01u);
    CHECK_VERDICT(wrong_channel.Verify(mutated, n, &got, &got_len), Verdict::kBadDataId);

    // 正确的接收端对同一帧仍然是 kOk（证明是身份不匹配，不是帧坏了）。
    Checker right_channel(0x1111u, 0u);
    CHECK_VERDICT(right_channel.Verify(frame, n, &got, &got_len), Verdict::kOk);
}

// T-U-E2E-009 丢帧：序号 +2 → kLost，且重新锚定后下一帧恢复 kOk。
void LostFrame() {
    uint8_t payload[4] = {9, 9, 9, 9};
    auto seal = [&](uint32_t seq) {
        std::vector<uint8_t> f(keel::e2e::kHeaderSize + sizeof(payload));
        CHECK_EQ(keel::e2e::Seal(f.data(), f.size(), payload, sizeof(payload), 0x0DDu, seq),
                 f.size());
        return f;
    };
    Checker checker(0x0DDu, 0u);

    const std::vector<uint8_t> f0 = seal(0);
    const std::vector<uint8_t> f2 = seal(2);
    const std::vector<uint8_t> f3 = seal(3);

    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(f0.data(), f0.size(), &got, &got_len), Verdict::kOk);

    // 跳过了 seq = 1：本帧是新数据（可交付），但要报丢失。
    CHECK_VERDICT(checker.Verify(f2.data(), f2.size(), &got, &got_len), Verdict::kLost);
    CHECK(got == f2.data() + keel::e2e::kHeaderSize);
    CHECK_EQ(got_len, sizeof(payload));
    CHECK_EQ(checker.expected_seq(), 3u);

    // 重新锚定后恢复按序。
    CHECK_VERDICT(checker.Verify(f3.data(), f3.size(), &got, &got_len), Verdict::kOk);
    CHECK_EQ(checker.expected_seq(), 4u);
}

// T-U-E2E-010 重复：同一帧重放 → kDuplicate，状态不推进，载荷不得交出。
void DuplicateFrame() {
    uint8_t payload[8];
    FillPayload(payload, sizeof(payload));
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x0EEu, 5u);

    Checker checker(0x0EEu, 5u);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(frame, n, &got, &got_len), Verdict::kOk);
    CHECK_EQ(checker.expected_seq(), 6u);

    // 第二次、第三次都必须是 kDuplicate（而不是 kReordered / kOk）。
    for (int i = 0; i < 2; ++i) {
        got = frame;
        got_len = n;
        CHECK_VERDICT(checker.Verify(frame, n, &got, &got_len), Verdict::kDuplicate);
        CHECK(got == nullptr);
        CHECK_EQ(got_len, 0u);
        CHECK_EQ(checker.expected_seq(), 6u);
    }

    // 重放之后正常帧仍可接受：一次重放不能把接收端卡死。
    uint8_t next[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n2 = keel::e2e::Seal(next, sizeof(next), payload, sizeof(payload), 0x0EEu, 6u);
    CHECK_VERDICT(checker.Verify(next, n2, &got, &got_len), Verdict::kOk);
}

// T-U-E2E-011 乱序：倒退 1 帧算重复，倒退 > 1 帧算乱序。
void ReorderedFrame() {
    uint8_t payload[4] = {7, 7, 7, 7};
    auto seal = [&](uint32_t seq) {
        std::vector<uint8_t> f(keel::e2e::kHeaderSize + sizeof(payload));
        CHECK_EQ(keel::e2e::Seal(f.data(), f.size(), payload, sizeof(payload), 0x0CCu, seq),
                 f.size());
        return f;
    };
    const std::vector<uint8_t> f9 = seal(9);
    const std::vector<uint8_t> f10 = seal(10);
    const std::vector<uint8_t> f7 = seal(7);

    Checker checker(0x0CCu, 9u);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(f9.data(), f9.size(), &got, &got_len), Verdict::kOk);
    CHECK_VERDICT(checker.Verify(f10.data(), f10.size(), &got, &got_len), Verdict::kOk);
    CHECK_EQ(checker.expected_seq(), 11u);

    // seq = 7 落后 4 帧：kReordered，不得交付、不得推进。
    got = f7.data();
    got_len = f7.size();
    CHECK_VERDICT(checker.Verify(f7.data(), f7.size(), &got, &got_len), Verdict::kReordered);
    CHECK(got == nullptr);
    CHECK_EQ(got_len, 0u);
    CHECK_EQ(checker.expected_seq(), 11u);

    // 恰好倒退 1 帧（seq = 10，刚被接受过）→ kDuplicate，两者语义必须分开。
    CHECK_VERDICT(checker.Verify(f10.data(), f10.size(), &got, &got_len), Verdict::kDuplicate);
}

// T-U-E2E-012 截断：帧长不足 12、length 字段与实际帧长不符、尾部多余字节。
void TruncatedFrame() {
    uint8_t payload[8];
    FillPayload(payload, sizeof(payload));
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload) + 1];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x0BBu, 0u);
    CHECK_EQ(n, keel::e2e::kHeaderSize + sizeof(payload));

    Checker checker(0x0BBu, 0u);
    const uint8_t* got = nullptr;
    size_t got_len = 0;

    // 任务书指定：frame_len = 5。
    CHECK_VERDICT(checker.Verify(frame, 5, &got, &got_len), Verdict::kTruncated);
    CHECK(got == nullptr);
    CHECK_EQ(got_len, 0u);

    // 边界：0 / 11 / 12 字节（12 字节时 length 声明 8，帧长对不上）。
    CHECK_VERDICT(checker.Verify(frame, 0, &got, &got_len), Verdict::kTruncated);
    CHECK_VERDICT(checker.Verify(frame, keel::e2e::kHeaderSize - 1, &got, &got_len),
                  Verdict::kTruncated);
    CHECK_VERDICT(checker.Verify(frame, keel::e2e::kHeaderSize, &got, &got_len),
                  Verdict::kTruncated);

    // 少一个载荷字节。
    CHECK_VERDICT(checker.Verify(frame, n - 1, &got, &got_len), Verdict::kTruncated);
    // 多一个尾部字节：尾部不在 CRC 覆盖内，必须拒绝而不是静默忽略。
    CHECK_VERDICT(checker.Verify(frame, n + 1, &got, &got_len), Verdict::kTruncated);
    // nullptr 帧。
    CHECK_VERDICT(checker.Verify(nullptr, 0, &got, &got_len), Verdict::kTruncated);
    // 以上全部不得推进状态：随后同一帧仍应按序通过。
    CHECK_EQ(checker.expected_seq(), 0u);
    CHECK_VERDICT(checker.Verify(frame, n, &got, &got_len), Verdict::kOk);
}

// T-U-E2E-013 length 字段被篡改但帧长"自洽"：CRC 必须挡住（proof：length 在覆盖范围内）。
void LengthFieldIsCovered() {
    uint8_t payload[16];
    FillPayload(payload, sizeof(payload));
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x0AAu, 0u);
    CHECK_EQ(n, sizeof(frame));

    // 把 length 改成 8，并按新长度截短帧：长度检查自洽了，只剩 CRC 这一道防线。
    uint8_t mutated[sizeof(frame)];
    std::memcpy(mutated, frame, n);
    mutated[10] = 8;
    mutated[11] = 0;
    const size_t short_len = keel::e2e::kHeaderSize + 8;

    Checker checker(0x0AAu, 0u);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(mutated, short_len, &got, &got_len), Verdict::kBadCrc);
    CHECK(got == nullptr);
    CHECK_EQ(got_len, 0u);
}

// T-U-E2E-014 序号回绕：0xFFFFFFFF 之后是 0，必须判 kOk 而不是 kReordered。
void SequenceWrapAround() {
    uint8_t payload[4] = {1, 1, 1, 1};
    auto seal = [&](uint32_t seq) {
        std::vector<uint8_t> f(keel::e2e::kHeaderSize + sizeof(payload));
        CHECK_EQ(keel::e2e::Seal(f.data(), f.size(), payload, sizeof(payload), 0x0FFu, seq),
                 f.size());
        return f;
    };
    const std::vector<uint8_t> f_max = seal(0xFFFFFFFFu);
    const std::vector<uint8_t> f_zero = seal(0u);
    const std::vector<uint8_t> f_one = seal(1u);
    const std::vector<uint8_t> f_prev = seal(0xFFFFFFFEu);

    Checker checker(0x0FFu, 0xFFFFFFFFu);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(f_max.data(), f_max.size(), &got, &got_len), Verdict::kOk);
    CHECK_EQ(checker.expected_seq(), 0u);  // 回绕：0xFFFFFFFF + 1 == 0
    CHECK_VERDICT(checker.Verify(f_zero.data(), f_zero.size(), &got, &got_len), Verdict::kOk);
    CHECK_EQ(checker.expected_seq(), 1u);
    CHECK_VERDICT(checker.Verify(f_one.data(), f_one.size(), &got, &got_len), Verdict::kOk);

    // 回绕后的重放：刚接受过 seq = 1。
    CHECK_VERDICT(checker.Verify(f_one.data(), f_one.size(), &got, &got_len), Verdict::kDuplicate);
    // 回绕前的旧帧：跨回绕仍然必须认出"倒退"，不能被当成巨大的前向跳跃。
    CHECK_VERDICT(checker.Verify(f_prev.data(), f_prev.size(), &got, &got_len),
                  Verdict::kReordered);
    CHECK_EQ(checker.expected_seq(), 2u);

    // 回绕处的丢帧：expected 0xFFFFFFFF，收到 0 → 丢了 0xFFFFFFFF 这一帧。
    Checker at_edge(0x0FFu, 0xFFFFFFFEu);
    CHECK_VERDICT(at_edge.Verify(f_prev.data(), f_prev.size(), &got, &got_len), Verdict::kOk);
    CHECK_EQ(at_edge.expected_seq(), 0xFFFFFFFFu);
    CHECK_VERDICT(at_edge.Verify(f_zero.data(), f_zero.size(), &got, &got_len), Verdict::kLost);
    CHECK_EQ(at_edge.expected_seq(), 1u);
}

// T-U-E2E-015 Seal 的入参拒绝：任何一种参数错误都必须返回 0，且一个字节都不写。
void SealRejectsBadInput() {
    uint8_t payload[8];
    FillPayload(payload, sizeof(payload));
    const size_t need = keel::e2e::kHeaderSize + sizeof(payload);

    // 容量恰好少 1。
    uint8_t exact[keel::e2e::kHeaderSize + sizeof(payload)];
    std::memset(exact, 0xA5, sizeof(exact));
    CHECK_EQ(keel::e2e::Seal(exact, need - 1, payload, sizeof(payload), 0x0001u, 0u), 0u);
    for (size_t i = 0; i < sizeof(exact); ++i) {
        CHECK_EQ(exact[i], 0xA5u);  // 失败不得留下半截帧
    }

    // 容量恰好够：必须成功。
    CHECK_EQ(keel::e2e::Seal(exact, need, payload, sizeof(payload), 0x0001u, 0u), need);

    // nullptr / 载荷与长度矛盾。
    CHECK_EQ(keel::e2e::Seal(nullptr, need, payload, sizeof(payload), 0x0001u, 0u), 0u);
    CHECK_EQ(keel::e2e::Seal(exact, need, nullptr, sizeof(payload), 0x0001u, 0u), 0u);

    // 头 + 空载荷 + 容量 12：合法。
    CHECK_EQ(keel::e2e::Seal(exact, keel::e2e::kHeaderSize, nullptr, 0, 0x0001u, 0u),
             keel::e2e::kHeaderSize);
    // 空载荷但容量不足 12。
    CHECK_EQ(keel::e2e::Seal(exact, keel::e2e::kHeaderSize - 1, nullptr, 0, 0x0001u, 0u), 0u);
}

// T-U-E2E-016 头部线上布局：12 字节、小端、crc 覆盖 [4, n)，且 crc 字段自身为零时也算得对。
void HeaderLayout() {
    // 布局是编译期事实，用 static_assert 而不是运行时 CHECK（条件恒真没有意义）。
    static_assert(sizeof(Header) == keel::e2e::kHeaderSize, "Header 必须为 12 字节");
    static_assert(offsetof(Header, crc) == 0, "crc 在偏移 0");
    static_assert(offsetof(Header, seq) == 4, "seq 在偏移 4");
    static_assert(offsetof(Header, data_id) == 8, "data_id 在偏移 8");
    static_assert(offsetof(Header, length) == 10, "length 在偏移 10");

    const uint8_t payload[3] = {0x11, 0x22, 0x33};
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n =
        keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x1234u, 0xDEADBEEFu);
    CHECK_EQ(n, sizeof(frame));

    CHECK_EQ(DecodeU32Le(frame + 4), 0xDEADBEEFu);
    CHECK_EQ(DecodeU16Le(frame + 8), 0x1234u);
    CHECK_EQ(DecodeU16Le(frame + 10), 3u);
    CHECK(std::memcmp(frame + keel::e2e::kHeaderSize, payload, sizeof(payload)) == 0);
    // 小端逐个字节，不依赖宿主端序。
    CHECK_EQ(frame[4], 0xEFu);
    CHECK_EQ(frame[7], 0xDEu);
    CHECK_EQ(frame[8], 0x34u);
    CHECK_EQ(frame[9], 0x12u);

    // crc 覆盖 [seq, payload] = 偏移 [4, 12+len)；crc 字段自身不在输入里。
    const uint32_t stored = DecodeU32Le(frame);
    CHECK_EQ(keel::e2e::Crc32c(frame + keel::e2e::kCrcFieldSize, n - keel::e2e::kCrcFieldSize),
             stored);

    // "crc 字段视作 0" 的等价性：清掉它之后重算，结果不变。
    uint8_t zeroed[sizeof(frame)];
    std::memcpy(zeroed, frame, n);
    std::memset(zeroed, 0, keel::e2e::kCrcFieldSize);
    CHECK_EQ(keel::e2e::Crc32c(zeroed + keel::e2e::kCrcFieldSize, n - keel::e2e::kCrcFieldSize),
             stored);
    // 把 crc 字段（4 个零字节）也算进覆盖范围会得到不同的值：
    // 覆盖范围确实从偏移 4 开始，这是线上格式的一部分，不允许漂移。
    CHECK(stored != keel::e2e::Crc32c(zeroed, n));
}

// T-U-E2E-017 线上格式的黄金向量：期望字节由**独立的 Python 参考实现**算出，
// 不经过被测代码。它同时锁住三件事：小端布局、CRC 覆盖 [seq, payload]、
// 以及"收侧能接受一个不是自家伙计 Seal 出来的帧"（跨实现互操作）。
void WireFormatGoldenVectors() {
    // 向量 1：seq = 0xDEADBEEF，data_id = 0x1234，载荷 11 22 33，crc = 0xA09FFEB2。
    {
        const uint8_t payload[3] = {0x11, 0x22, 0x33};
        const uint8_t expect[15] = {0xB2, 0xFE, 0x9F, 0xA0, 0xEF, 0xBE, 0xAD, 0xDE,
                                    0x34, 0x12, 0x03, 0x00, 0x11, 0x22, 0x33};
        uint8_t frame[sizeof(expect)];
        const size_t n =
            keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x1234u, 0xDEADBEEFu);
        CHECK_EQ(n, sizeof(expect));
        CHECK(std::memcmp(frame, expect, sizeof(expect)) == 0);

        // 手写参考帧也必须被接受（证明是格式一致，而不是自洽而已）。
        Checker checker(0x1234u, 0xDEADBEEFu);
        const uint8_t* got = nullptr;
        size_t got_len = 0;
        CHECK_VERDICT(checker.Verify(expect, sizeof(expect), &got, &got_len), Verdict::kOk);
        CHECK_EQ(got_len, 3u);
        CHECK(got == expect + keel::e2e::kHeaderSize);
    }

    // 向量 2：空载荷 + 序号 0xFFFFFFFF（回绕边界）。
    {
        const uint8_t expect[12] = {0x00, 0xB9, 0x1D, 0xDC, 0xFF, 0xFF,
                                    0xFF, 0xFF, 0xA5, 0x00, 0x00, 0x00};
        uint8_t frame[sizeof(expect)];
        const size_t n = keel::e2e::Seal(frame, sizeof(frame), nullptr, 0, 0x00A5u, 0xFFFFFFFFu);
        CHECK_EQ(n, sizeof(expect));
        CHECK(std::memcmp(frame, expect, sizeof(expect)) == 0);

        Checker checker(0x00A5u, 0xFFFFFFFFu);
        const uint8_t* got = nullptr;
        size_t got_len = 1;
        CHECK_VERDICT(checker.Verify(expect, sizeof(expect), &got, &got_len), Verdict::kOk);
        CHECK_EQ(got_len, 0u);
        CHECK_EQ(checker.expected_seq(), 0u);  // 回绕发生在接受这一帧之后
    }

    // 向量 3：16 字节载荷，seq = 1，data_id = 0x7F7F。
    {
        uint8_t payload[16];
        for (size_t i = 0; i < sizeof(payload); ++i) {
            payload[i] = static_cast<uint8_t>(0x40 + i);
        }
        const uint8_t expect[28] = {0x9B, 0xFB, 0x03, 0x1D, 0x01, 0x00, 0x00, 0x00, 0x7F, 0x7F,
                                    0x10, 0x00, 0x40, 0x41, 0x42, 0x43, 0x44, 0x45, 0x46, 0x47,
                                    0x48, 0x49, 0x4A, 0x4B, 0x4C, 0x4D, 0x4E, 0x4F};
        uint8_t frame[sizeof(expect)];
        const size_t n =
            keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x7F7Fu, 1u);
        CHECK_EQ(n, sizeof(expect));
        CHECK(std::memcmp(frame, expect, sizeof(expect)) == 0);
    }
}

// T-U-E2E-018 出参可以传 nullptr（调用方只关心判定时不强制要载荷）。
void NullOutParamsTolerated() {
    uint8_t payload[4] = {5, 6, 7, 8};
    uint8_t frame[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n = keel::e2e::Seal(frame, sizeof(frame), payload, sizeof(payload), 0x0202u, 0u);

    Checker checker(0x0202u, 0u);
    CHECK_VERDICT(checker.Verify(frame, n, nullptr, nullptr), Verdict::kOk);

    // 损毁帧 + nullptr 出参也不得崩溃。
    uint8_t mutated[sizeof(frame)];
    std::memcpy(mutated, frame, n);
    mutated[n - 1] = static_cast<uint8_t>(mutated[n - 1] ^ 0x80u);
    CHECK_VERDICT(checker.Verify(mutated, n, nullptr, nullptr), Verdict::kBadCrc);
}

// T-U-E2E-019 失败帧不得推进状态：坏帧之后，原本该到的帧仍然是 kOk（不是 kLost/kDuplicate）。
void FailedFramesDoNotAdvanceState() {
    uint8_t payload[4] = {0, 0, 0, 0};
    uint8_t f0[keel::e2e::kHeaderSize + sizeof(payload)];
    uint8_t f1[keel::e2e::kHeaderSize + sizeof(payload)];
    const size_t n = keel::e2e::Seal(f0, sizeof(f0), payload, sizeof(payload), 0x0303u, 0u);
    CHECK_EQ(keel::e2e::Seal(f1, sizeof(f1), payload, sizeof(payload), 0x0303u, 1u), n);

    Checker checker(0x0303u, 0u);
    const uint8_t* got = nullptr;
    size_t got_len = 0;

    // 先灌 3 个坏帧（CRC 坏 / 伪装 / 截断），状态必须纹丝不动。
    uint8_t bad_crc[sizeof(f0)];
    std::memcpy(bad_crc, f0, n);
    bad_crc[0] = static_cast<uint8_t>(bad_crc[0] ^ 0xFFu);
    CHECK_VERDICT(checker.Verify(bad_crc, n, &got, &got_len), Verdict::kBadCrc);

    uint8_t bad_id[sizeof(f0)];
    std::memcpy(bad_id, f0, n);
    bad_id[8] = static_cast<uint8_t>(bad_id[8] ^ 0xFFu);
    CHECK_VERDICT(checker.Verify(bad_id, n, &got, &got_len), Verdict::kBadDataId);

    CHECK_VERDICT(checker.Verify(f0, 4, &got, &got_len), Verdict::kTruncated);
    CHECK_EQ(checker.expected_seq(), 0u);

    // 正确的 seq = 0 仍然按序到达。
    CHECK_VERDICT(checker.Verify(f0, n, &got, &got_len), Verdict::kOk);
    CHECK_VERDICT(checker.Verify(f1, n, &got, &got_len), Verdict::kOk);
}

// T-U-E2E-020 CRC-32C 三种实现（纯 C / slice-by-8 / 硬件）的黄金向量。
// 实现可以换，值一个字节都不能变：这是 e2e 的线格式契约。
void Crc32cKernelGoldenVectors() {
    const Crc32cKernel kernels[] = {Crc32cKernel::kByteTable, Crc32cKernel::kSliceBy8,
                                    Crc32cKernel::kHardware, Crc32cKernel::kAuto};
    const char* fox = "The quick brown fox jumps over the lazy dog";
    uint8_t ramp[256];
    for (size_t i = 0; i < sizeof(ramp); ++i) {
        ramp[i] = static_cast<uint8_t>(i);
    }
    const uint8_t zeros[4] = {0, 0, 0, 0};

    for (Crc32cKernel kernel : kernels) {
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, "123456789", 9), 0xE3069283u);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, "", 0), 0u);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, nullptr, 0), 0u);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, fox, std::strlen(fox)), 0x22620404u);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, ramp, sizeof(ramp)), 0x9C44184Bu);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, zeros, sizeof(zeros)), 0x48674BC7u);
        // 非零 seed 的固定向量。
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, "123456789", 9, 0x12345678u), 0x27D87B6Au);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, nullptr, 0, 0xCAFEBABEu), 0xCAFEBABEu);
    }
}

// T-U-E2E-021 三种实现逐条对拍：100 万条随机输入 + 边界长度 + 分块续算。
//
// 随机长度以短帧为主（覆盖逐字节尾部），每 64 条掺一条 0..4096 的长度，
// 让 1 KB 的多路并行阈值、2 的幂块长与块尾都必然被踩到。所有比较都先算
// 逐字节参考值，再与 slice-by-8 / 硬件 / kAuto 比对。
void Crc32cKernelEquivalence() {
    // 多留 8 字节：边界长度 1048576 会以 off = 1/3/7 的非对齐起点读整段。
    constexpr size_t kBufferSize = (1u << 20) + 8;
    std::vector<uint8_t> buf(kBufferSize);
    FillDeterministic(buf.data(), buf.size());

    uint32_t lcg = 0xC32C0001u;
    auto next = [&lcg]() {
        lcg = lcg * 1664525u + 1013904223u;
        return lcg;
    };

    int mismatches = 0;
    for (int i = 0; i < 1000000; ++i) {
        const uint32_t pick = next();
        size_t len;
        if ((i & 63) == 0) {
            len = pick % 4097u;
        } else {
            len = pick % 129u;
        }
        const size_t off = next() % (buf.size() - len);
        const uint32_t seed = next();
        const uint8_t* p = buf.data() + off;

        const uint32_t want = keel::e2e::Crc32cWithKernel(Crc32cKernel::kByteTable, p, len, seed);
        const uint32_t slice8 = keel::e2e::Crc32cWithKernel(Crc32cKernel::kSliceBy8, p, len, seed);
        const uint32_t hardware =
            keel::e2e::Crc32cWithKernel(Crc32cKernel::kHardware, p, len, seed);
        const uint32_t automatic = keel::e2e::Crc32cWithKernel(Crc32cKernel::kAuto, p, len, seed);
        if (slice8 != want || hardware != want || automatic != want) {
            if (mismatches < 3) {
                std::printf("  MISMATCH len=%zu off=%zu seed=%08X want=%08X slice8=%08X hw=%08X\n",
                            len, off, seed, want, slice8, hardware);
            }
            ++mismatches;
        }
    }
    CHECK_EQ(mismatches, 0);

    // 边界长度：0/7/8/9、1 KB 阈值、2 的幂块长、块尾 ±1，以及非对齐起点。
    const size_t boundaries[] = {
        0,      1,      2,      3,      7,      8,       9,      15,    16,     17,
        31,     32,     63,     64,     65,     127,     128,    129,   255,    256,
        257,    511,    512,    513,    767,    768,     769,    1023,  1024,   1025,
        1535,   1536,   1537,   2047,   2048,   2049,    3071,   3072,  4095,   4096,
        4097,   8191,   8192,   16383,  16384,  65535,   65536,  65537, 131071, 131072,
        262143, 262144, 262145, 524287, 524288, 1048575, 1048576};
    for (size_t len : boundaries) {
        for (size_t off : {size_t{0}, size_t{1}, size_t{3}, size_t{7}}) {
            const uint8_t* p = buf.data() + off;
            const uint32_t want =
                keel::e2e::Crc32cWithKernel(Crc32cKernel::kByteTable, p, len, 0x12345678u);
            CHECK_EQ(keel::e2e::Crc32cWithKernel(Crc32cKernel::kSliceBy8, p, len, 0x12345678u),
                     want);
            CHECK_EQ(keel::e2e::Crc32cWithKernel(Crc32cKernel::kHardware, p, len, 0x12345678u),
                     want);
            CHECK_EQ(keel::e2e::Crc32cWithKernel(Crc32cKernel::kAuto, p, len, 0x12345678u), want);
        }
    }

    // 分块续算：任意切点下，三次调用的链式结果 == 一次算完。每条实现各自链式，
    // 再跨实现比较（分块边界会落在"硬件多路并行块"的内部，覆盖合并逻辑）。
    int split_mismatches = 0;
    for (int i = 0; i < 4096; ++i) {
        const size_t len = next() % 8193u;
        const size_t cut = (len == 0) ? 0 : next() % (len + 1);
        const uint8_t* p = buf.data();
        const uint32_t seed = next();
        const uint32_t whole = keel::e2e::Crc32cWithKernel(Crc32cKernel::kByteTable, p, len, seed);
        for (Crc32cKernel kernel :
             {Crc32cKernel::kSliceBy8, Crc32cKernel::kHardware, Crc32cKernel::kAuto}) {
            const uint32_t first = keel::e2e::Crc32cWithKernel(kernel, p, cut, seed);
            const uint32_t chained = keel::e2e::Crc32cWithKernel(kernel, p + cut, len - cut, first);
            if (chained != whole) {
                if (split_mismatches < 3) {
                    std::printf("  SPLIT MISMATCH len=%zu cut=%zu kernel=%s\n", len, cut,
                                keel::e2e::Crc32cKernelName(kernel));
                }
                ++split_mismatches;
            }
        }
    }
    CHECK_EQ(split_mismatches, 0);
}

// T-U-E2E-022 跨架构一致性指纹：同一组确定性字节流在 x86 与 aarch64 上必须得到
// 同一组 CRC-32C。期望值由独立的 Python 参考实现算出（不经过 e2e.h），因此这条
// 用例同时锁住"三种实现一致"与"两个架构一致"。
void Crc32cCrossArchFingerprint() {
    std::printf("    backend=%s active=%s\n", keel::e2e::Crc32cBackendName(),
                keel::e2e::Crc32cKernelName(keel::e2e::Crc32cActiveKernel()));

    // 指纹 1：4096 B，第 i 字节 = i * 7 + 3，seed = 0。
    std::vector<uint8_t> f1(4096);
    FillPayload(f1.data(), f1.size());
    // 指纹 2：1 MiB 确定性 LCG 语料，seed = 0。
    std::vector<uint8_t> f2(1u << 20);
    FillDeterministic(f2.data(), f2.size());
    // 指纹 3：64 KiB，第 i 字节 = i * 131 + 17，seed = 0xDEADBEEF。
    std::vector<uint8_t> f3(65536);
    for (size_t i = 0; i < f3.size(); ++i) {
        f3[i] = static_cast<uint8_t>((i * 131 + 17) & 0xFFu);
    }

    for (Crc32cKernel kernel : {Crc32cKernel::kByteTable, Crc32cKernel::kSliceBy8,
                                Crc32cKernel::kHardware, Crc32cKernel::kAuto}) {
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, f1.data(), f1.size()), 0xED96B643u);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, f2.data(), f2.size()), 0x022D3F56u);
        CHECK_EQ(keel::e2e::Crc32cWithKernel(kernel, f3.data(), f3.size(), 0xDEADBEEFu),
                 0x6F3E9DBEu);
    }
    std::printf("    1 MiB fingerprint = %08X (expect 022D3F56)\n",
                keel::e2e::Crc32c(f2.data(), f2.size()));
}

// T-U-E2E-023 三种实现的分档吞吐（1 KB / 64 KB / 1 MB）。只打印，不设硬门禁：
// 绝对值随机型与频率变化；跨架构判据见 docs/19 的 10 GB/s 预算与报告。
void Crc32cKernelThroughput() {
    struct Shape {
        const char* label;
        size_t len;
    };
    const Shape shapes[] = {{"1 KB", 1024}, {"64 KB", 65536}, {"1 MB", 1048576}};
    const Crc32cKernel kernels[] = {Crc32cKernel::kByteTable, Crc32cKernel::kSliceBy8,
                                    Crc32cKernel::kHardware, Crc32cKernel::kAuto};

    std::vector<uint8_t> buf(1u << 20);
    FillDeterministic(buf.data(), buf.size());
    std::printf("    backend=%s\n", keel::e2e::Crc32cBackendName());
    for (const Shape& shape : shapes) {
        for (Crc32cKernel kernel : kernels) {
            const keel::e2e::Crc32cThroughputResult r =
                keel::e2e::Crc32cThroughput(kernel, buf.data(), shape.len, 0.03);
            std::printf("    CRC-32C %-6s %-10s %7.2f GB/s  %9.1f ns/次  (%zu 次)\n", shape.label,
                        keel::e2e::Crc32cKernelName(kernel), r.gb_per_second, r.ns_per_call,
                        r.reps);
        }
    }
}

// T-U-E2E-024 吞吐实测：Seal + Verify 各一遍（单核、纯内存、无 IO）。
//
// 只打印、不做硬断言：绝对值随机器与负载变化，这里要的是 Linux 上的量级证据。
// 每 256 帧读一次时钟，避免 steady_clock 的开销摊进每帧。
void SealVerifyThroughput() {
    struct Shape {
        const char* label;
        size_t payload;
    };
    const Shape shapes[] = {{"64 B", 64}, {"1024 B", 1024}};

    for (const Shape& shape : shapes) {
        std::vector<uint8_t> payload(shape.payload);
        FillPayload(payload.data(), payload.size());
        std::vector<uint8_t> frame(keel::e2e::kHeaderSize + shape.payload);

        Checker checker(0x0E2Eu, 0u);
        const auto start = std::chrono::steady_clock::now();
        double seconds = 0.0;
        size_t frames = 0;
        size_t bytes = 0;
        bool ok = true;
        while (ok && seconds < 0.25) {
            for (int batch = 0; batch < 256; ++batch) {
                const size_t n =
                    keel::e2e::Seal(frame.data(), frame.size(), payload.data(), payload.size(),
                                    0x0E2Eu, static_cast<uint32_t>(frames));
                const uint8_t* got = nullptr;
                size_t got_len = 0;
                const Verdict verdict = checker.Verify(frame.data(), n, &got, &got_len);
                if (verdict != Verdict::kOk || got_len != payload.size()) {
                    CHECK_VERDICT(verdict, Verdict::kOk);
                    CHECK_EQ(got_len, payload.size());
                    ok = false;
                    break;
                }
                ++frames;
                bytes += n;
            }
            seconds =
                std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        }
        if (!ok) {
            continue;
        }
        const double mbps = static_cast<double>(bytes) / seconds / 1e6;
        const double fps = static_cast<double>(frames) / seconds;
        std::printf("    Seal+Verify %-8s %8.2f MB/s  %10.0f 帧/s\n", shape.label, mbps, fps);
    }
}

// 载荷已经在 frame+12 时，SealInPlace 与 Seal 逐字节相同，且失败路径不改动缓冲区。
void SealInPlaceMatchesSeal() {
    const uint8_t payload[3] = {0x11, 0x22, 0x33};
    const uint8_t expect[15] = {0xB2, 0xFE, 0x9F, 0xA0, 0xEF, 0xBE, 0xAD, 0xDE,
                                0x34, 0x12, 0x03, 0x00, 0x11, 0x22, 0x33};

    uint8_t via_seal[sizeof(expect)];
    uint8_t via_place[sizeof(expect)];
    std::memset(via_place, 0xA5, keel::e2e::kHeaderSize);
    std::memcpy(via_place + keel::e2e::kHeaderSize, payload, sizeof(payload));

    const size_t n_seal =
        keel::e2e::Seal(via_seal, sizeof(via_seal), payload, sizeof(payload), 0x1234u, 0xDEADBEEFu);
    const size_t n_place =
        keel::e2e::SealInPlace(via_place, sizeof(via_place), sizeof(payload), 0x1234u, 0xDEADBEEFu);
    CHECK_EQ(n_seal, sizeof(expect));
    CHECK_EQ(n_place, sizeof(expect));
    CHECK(std::memcmp(via_seal, via_place, sizeof(expect)) == 0);
    CHECK(std::memcmp(via_place, expect, sizeof(expect)) == 0);

    Checker checker(0x1234u, 0xDEADBEEFu);
    const uint8_t* got = nullptr;
    size_t got_len = 0;
    CHECK_VERDICT(checker.Verify(via_place, n_place, &got, &got_len), Verdict::kOk);
    CHECK_EQ(got_len, sizeof(payload));
    CHECK(got == via_place + keel::e2e::kHeaderSize);
    CHECK(std::memcmp(got, payload, sizeof(payload)) == 0);

    uint8_t empty_place[keel::e2e::kHeaderSize];
    uint8_t empty_seal[keel::e2e::kHeaderSize];
    std::memset(empty_place, 0xA5, sizeof(empty_place));
    CHECK_EQ(keel::e2e::SealInPlace(empty_place, sizeof(empty_place), 0, 0x0001u, 0u),
             keel::e2e::kHeaderSize);
    CHECK_EQ(keel::e2e::Seal(empty_seal, sizeof(empty_seal), nullptr, 0, 0x0001u, 0u),
             keel::e2e::kHeaderSize);
    CHECK(std::memcmp(empty_place, empty_seal, sizeof(empty_place)) == 0);

    uint8_t untouched[sizeof(expect)];
    std::memset(untouched, 0x5A, keel::e2e::kHeaderSize);
    std::memcpy(untouched + keel::e2e::kHeaderSize, payload, sizeof(payload));
    uint8_t before[sizeof(expect)];
    std::memcpy(before, untouched, sizeof(untouched));
    CHECK_EQ(keel::e2e::SealInPlace(untouched, sizeof(expect) - 1, sizeof(payload), 0x0001u, 1u), 0u);
    CHECK(std::memcmp(untouched, before, sizeof(untouched)) == 0);
    CHECK_EQ(keel::e2e::SealInPlace(nullptr, keel::e2e::kHeaderSize, 0, 0x0001u, 1u), 0u);
    CHECK_EQ(keel::e2e::SealInPlace(empty_place, sizeof(empty_place), keel::e2e::kMaxPayloadSize + 1,
                                    0x0001u, 1u),
             0u);
    CHECK_EQ(keel::e2e::SealInPlace(empty_place, keel::e2e::kHeaderSize - 1, 0, 0x0001u, 1u), 0u);
}

}  // namespace

int main() {
    struct {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"Crc32cKnownVectors", Crc32cKnownVectors},
        {"Crc32cSeedChaining", Crc32cSeedChaining},
        {"RoundTrip", RoundTrip},
        {"EmptyPayload", EmptyPayload},
        {"MaxPayloadBoundary", MaxPayloadBoundary},
        {"ContinuousSequence", ContinuousSequence},
        {"SingleBitFlipSweep", SingleBitFlipSweep},
        {"DataIdMismatch", DataIdMismatch},
        {"LostFrame", LostFrame},
        {"DuplicateFrame", DuplicateFrame},
        {"ReorderedFrame", ReorderedFrame},
        {"TruncatedFrame", TruncatedFrame},
        {"LengthFieldIsCovered", LengthFieldIsCovered},
        {"SequenceWrapAround", SequenceWrapAround},
        {"SealRejectsBadInput", SealRejectsBadInput},
        {"HeaderLayout", HeaderLayout},
        {"WireFormatGoldenVectors", WireFormatGoldenVectors},
        {"NullOutParamsTolerated", NullOutParamsTolerated},
        {"FailedFramesDoNotAdvanceState", FailedFramesDoNotAdvanceState},
        {"Crc32cKernelGoldenVectors", Crc32cKernelGoldenVectors},
        {"Crc32cKernelEquivalence", Crc32cKernelEquivalence},
        {"Crc32cCrossArchFingerprint", Crc32cCrossArchFingerprint},
        {"Crc32cKernelThroughput", Crc32cKernelThroughput},
        {"SealVerifyThroughput", SealVerifyThroughput},
        {"SealInPlaceMatchesSeal", SealInPlaceMatchesSeal},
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
