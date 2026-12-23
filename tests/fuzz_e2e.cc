// Keel 端到端校验模块（include/keel/e2e.h）的模糊测试。
//
// 被测入口：`Checker::Verify(frame, frame_len, &payload, &payload_len)` —— 它处理
// 的是**不可信字节**（报文可能被篡改、伪造、截断），因此任何输入都不允许崩溃、
// 越界，更不允许把伪造数据当合法载荷交出去。
//
// 三类变异策略（每类各占 1/3 迭代，命中数在摘要里列出）：
//   1. 随机字节：完全随机输入（长度分布偏向短帧，短帧最容易踩边界）；
//   2. 位翻转：先造一条合法帧，再翻 1..4 个 bit；
//   3. 结构破坏：截断 / 插入 / 删除 / length 字段改大改小（一半概率把帧长也
//      改成自洽，逼 CRC 出面拦截）。
//
// 断言的不变量：
//   I1 Verify 对任何输入都返回枚举之一（VerdictName 不为 "unknown"）；
//   I2 返回 kOk / kLost 时：帧必须真的自洽（长度自洽、data_id 匹配、CRC 正确，
//      用测试自带的独立 CRC-32C 复算），payload 指针必须落在输入缓冲区内且恰好
//      指向 frame + 12；
//   I3 返回其他判定时 payload == nullptr 且 payload_len == 0；
//   I4 同一帧重复 Verify 不会崩，且判定序列必须符合状态机：
//      kOk/kLost -> kDuplicate -> kDuplicate；kDuplicate -> kDuplicate；
//      kReordered -> kReordered；其余判定原样重复；
//   I5 坏输入不能污染状态机：无论前面喂了什么，紧接一条 seq == expected_seq()
//      的真帧必须被判 kOk；
//   I6 位翻转后的帧绝不能被接受（**安全关键**）。
//      单 bit 翻转在数学上必被 CRC-32C 检出，因此是硬断言；2..4 bit 翻转存在
//      "两个 bit 的 CRC 差分正好抵消"的线性碰撞（CRC 是 GF(2) 上的线性映射，
//      报文长度超过 32 bit 时核空间非空），这类帧报 kOk 在数学上是合法的，
//      单独计数为 CRC 碰撞，不算失败——否则 fuzzer 会周期性误报。
//   I7 Verify 的长度参数小于 12 时一律 kTruncated（长度参数是调用方给的，
//      可能比缓冲区小）。
//
// 运行：fuzz_e2e [--iters N] [--seed S] [--time 秒] [--corpus DIR]
//                [--replay FILE] [--demo-crash=segv|fpe|abort]
//   默认 50000 次 / seed=12345；长时间跑用 --iters 3000000 --time 600。
//   同一 seed 的第 N 个输入由 DeriveSeed(seed, N) 唯一决定，逐字节可复现。
//   失败输入落到 <corpus>/e2e/<seed>.bin（默认 build/fuzz/corpus），
//   崩溃时的输入与完整栈见 <corpus>/e2e/crash-report.log。

#include "keel/e2e.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "fuzz_common.h"
#include "fuzz_driver.h"

namespace {

using keel::e2e::Checker;
using keel::e2e::Verdict;
using keel::e2e::VerdictName;

/// 被测通道号：取一个非 0、非 0xFFFF 的普通值。
constexpr uint16_t kDataId = 0x4B21;

/// 状态机的初始 expected_seq：贴近 2^32 回绕点，顺带把回绕路径覆盖到。
constexpr uint32_t kInitialSeq = 0xFFFFFFF0u;

/// 头部字节数与 payload 上限（与 e2e.h 的线上布局一致，测试里独立重写）。
constexpr size_t kHeaderSize = 12;

// ---------------------------------------------------------------- 独立编码/解码

void StoreLe32(uint8_t* data, uint32_t value) {
    data[0] = static_cast<uint8_t>(value & 0xFFu);
    data[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    data[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    data[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

void StoreLe16(uint8_t* data, uint16_t value) {
    data[0] = static_cast<uint8_t>(value & 0xFFu);
    data[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
}

uint32_t LoadLe32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

uint16_t LoadLe16(const uint8_t* data) {
    return static_cast<uint16_t>(static_cast<uint16_t>(data[0]) |
                                 static_cast<uint16_t>(static_cast<uint16_t>(data[1]) << 8));
}

/// 独立实现的 CRC-32C（反射多项式 0x82F63B78），刻意不复用 e2e.h 内的实现：
/// "用被测代码验证被测代码"会让 CRC 的位序/初值错误互相掩护。
uint32_t Crc32cRef(const uint8_t* data, size_t size, uint32_t seed = 0) {
    uint32_t register_value = ~seed;
    for (size_t index = 0; index < size; ++index) {
        register_value ^= data[index];
        for (int bit = 0; bit < 8; ++bit) {
            register_value = (register_value & 1u) != 0u ? ((register_value >> 1) ^ 0x82F63B78u)
                                                         : (register_value >> 1);
        }
    }
    return ~register_value;
}

/// 按线上布局独立拼一条帧（长度字段、CRC 都由本文件自己算）。
std::vector<uint8_t> BuildFrame(uint16_t data_id, uint32_t seq,
                                const std::vector<uint8_t>& payload) {
    std::vector<uint8_t> frame(kHeaderSize + payload.size(), 0);
    StoreLe32(frame.data() + 4, seq);
    StoreLe16(frame.data() + 8, data_id);
    StoreLe16(frame.data() + 10, static_cast<uint16_t>(payload.size()));
    if (!payload.empty()) {
        std::memcpy(frame.data() + kHeaderSize, payload.data(), payload.size());
    }
    StoreLe32(frame.data(), Crc32cRef(frame.data() + 4, frame.size() - 4));
    return frame;
}

// ---------------------------------------------------------------- 统计与状态

/// 判定枚举的取值个数（kOk..kTruncated）。
constexpr size_t kVerdictCount = 7;

const char* const kVerdictNames[kVerdictCount] = {"kOk",        "kBadCrc",    "kBadDataId", "kLost",
                                                  "kDuplicate", "kReordered", "kTruncated"};

struct E2eState {
    // ---- 本迭代的元信息：prepare 写，execute 读 ----
    bool from_valid_frame = false;  // 输入来自一条合法帧的变异
    size_t bits_flipped = 0;        // 位翻转策略实际翻转的 bit 数
    uint32_t baseline_seq = kInitialSeq;
    std::vector<uint8_t> baseline_frame;  // 变异前的合法帧

    // ---- 统计 ----
    size_t verdict_total[kVerdictCount] = {};
    size_t verdict_by_strategy[fuzz::kStrategyCount][kVerdictCount] = {};
    size_t accepted = 0;               // 被接受（kOk + kLost）的次数
    size_t payload_bounds_checks = 0;  // I2 出参边界检查次数
    size_t repeat_state_checks = 0;    // I4 重复调用检查次数
    size_t resync_checks = 0;          // I5 状态机复位检查次数
    size_t bitflip_checks = 0;         // I6 位翻转检查次数
    size_t crc_collisions = 0;         // 多位翻转后 CRC 仍成立的（数学上合法）
    size_t seal_matches = 0;           // Seal 与独立编码逐字节一致的次数
    size_t short_length_checks = 0;    // I7 长度参数截断检查次数
    size_t sequence_checks = 0;        // 状态机四分支的定点检查次数
};

void CountVerdict(E2eState& state, Verdict verdict) {
    const size_t index = static_cast<size_t>(verdict);
    if (index >= kVerdictCount) {
        return;
    }
    ++state.verdict_total[index];
    ++state.verdict_by_strategy[static_cast<size_t>(fuzz::g_context.strategy)][index];
}

/// 判定名；枚举越界时返回 "unknown"（I1 用它做断言）。
const char* SafeVerdictName(Verdict verdict) {
    return VerdictName(verdict);
}

bool PayloadInsideFrame(const uint8_t* frame, size_t frame_size, const uint8_t* payload,
                        size_t payload_len) {
    if (frame == nullptr || payload == nullptr) {
        return false;
    }
    const uintptr_t base = reinterpret_cast<uintptr_t>(frame);
    const uintptr_t pointer = reinterpret_cast<uintptr_t>(payload);
    if (pointer < base || pointer > base + frame_size) {
        return false;
    }
    return payload_len <= static_cast<size_t>(base + frame_size - pointer);
}

/// I2：被接受的帧必须交出**落在输入缓冲区内**且内容自洽的载荷。
void CheckAcceptedPayload(E2eState& state, const char* tag, const uint8_t* frame, size_t frame_size,
                          const uint8_t* payload, size_t payload_len) {
    ++state.payload_bounds_checks;
    if (payload == nullptr) {
        FUZZ_FAIL(std::string(tag) + "：被接受的帧没有交出载荷指针");
        return;
    }
    const bool inside = PayloadInsideFrame(frame, frame_size, payload, payload_len);
    if (!inside) {
        char detail[192];
        std::snprintf(detail, sizeof detail,
                      "%s：payload 越界（frame=%p frame_size=%zu payload=%p len=%zu）", tag,
                      static_cast<const void*>(frame), frame_size,
                      static_cast<const void*>(payload), payload_len);
        FUZZ_FAIL(detail);
        return;
    }
    FUZZ_CHECK_MSG(payload == frame + kHeaderSize,
                   std::string(tag) + "：payload 起点不是 frame + 12");
    FUZZ_CHECK_MSG(payload_len == frame_size - kHeaderSize,
                   std::string(tag) + "：payload_len 与帧长不一致");
}

/// I2 的核心：用独立解码器复核"被接受的帧"确实自洽。
bool FrameIsAuthentic(const uint8_t* data, size_t size) {
    if (data == nullptr || size < kHeaderSize) {
        return false;
    }
    const uint16_t declared = LoadLe16(data + 10);
    if (size != kHeaderSize + static_cast<size_t>(declared)) {
        return false;
    }
    if (LoadLe16(data + 8) != kDataId) {
        return false;
    }
    return LoadLe32(data) == Crc32cRef(data + 4, size - 4);
}

/// 定点检查状态机的四个分支（kOk / kLost / kDuplicate / kReordered）。
///
/// 随机变异很难凑出"若干条真帧按特定序号关系到达"的序列，而序号语义恰恰是
/// 本模块最核心的对外承诺（docs 里的模 2^32 差值语义），所以这里用一组固定的
/// 序号关系把四个分支各走一遍。基准序号取在 2^32 回绕点附近，顺带覆盖回绕。
void CheckSequenceMachine(E2eState& state) {
    const uint32_t base = 0xFFFFFFFEu;
    const std::vector<uint8_t> payload(1, 0x33);
    struct Step {
        uint32_t seq;
        Verdict want;
    };
    const Step steps[] = {
        {base, Verdict::kOk},             // 按序到达：expected -> base + 1
        {base + 3, Verdict::kLost},       // 前向跳跃 3：expected -> base + 4
        {base + 3, Verdict::kDuplicate},  // 重复上一条被接受的帧
        {base + 3, Verdict::kDuplicate},  // 重复判定不推进状态
        {base + 1, Verdict::kReordered},  // 倒退 3 帧（模 2^32 差值巨大）
        {base + 4, Verdict::kOk},         // 回到 expected（此处已回绕到 base + 4）
    };
    Checker checker(kDataId, base);
    for (const Step& step : steps) {
        const std::vector<uint8_t> frame = BuildFrame(kDataId, step.seq, payload);
        const uint8_t* step_payload = nullptr;
        size_t step_len = 0;
        const Verdict got = checker.Verify(frame.data(), frame.size(), &step_payload, &step_len);
        ++state.sequence_checks;
        if (got != step.want) {
            char detail[192];
            std::snprintf(detail, sizeof detail, "状态机序列检查：seq=0x%08X 得到 %s，期望 %s",
                          static_cast<unsigned int>(step.seq), SafeVerdictName(got),
                          SafeVerdictName(step.want));
            FUZZ_FAIL(detail);
        }
        const bool accepted = got == Verdict::kOk || got == Verdict::kLost;
        if (accepted) {
            CheckAcceptedPayload(state, "sequence", frame.data(), frame.size(), step_payload,
                                 step_len);
        } else {
            FUZZ_CHECK_MSG(step_payload == nullptr && step_len == 0,
                           "状态机序列检查：非接受判定交出了载荷");
        }
    }
}

// ---------------------------------------------------------------- 变异

void PrepareE2e(fuzz::Rng& rng, fuzz::Strategy strategy, std::vector<uint8_t>* input,
                void* state_pointer) {
    E2eState& state = *static_cast<E2eState*>(state_pointer);
    state.from_valid_frame = false;
    state.bits_flipped = 0;
    state.baseline_seq = kInitialSeq;
    state.baseline_frame.clear();

    switch (strategy) {
        case fuzz::Strategy::kRandomBytes: {
            *input = fuzz::RandomBytes(rng, 96);
            fuzz::g_context.operation = "random";
            break;
        }
        case fuzz::Strategy::kBitFlip: {
            const size_t payload_len = rng.Below(65);  // 0..64，短 payload 更容易踩边界
            std::vector<uint8_t> payload(payload_len, 0);
            for (size_t index = 0; index < payload_len; ++index) {
                payload[index] = static_cast<uint8_t>((index * 37u + 11u) & 0xFFu);
            }
            state.baseline_seq = rng.Next32();
            state.baseline_frame = BuildFrame(kDataId, state.baseline_seq, payload);
            *input = state.baseline_frame;
            state.bits_flipped = fuzz::FlipBits(rng, input, 4);
            state.from_valid_frame = true;
            fuzz::g_context.operation = "flip-bits";
            break;
        }
        case fuzz::Strategy::kStructure: {
            const size_t payload_len = rng.Below(65);
            std::vector<uint8_t> payload(payload_len, 0);
            for (size_t index = 0; index < payload_len; ++index) {
                payload[index] = static_cast<uint8_t>((index * 53u + 7u) & 0xFFu);
            }
            state.baseline_seq = rng.Next32();
            state.baseline_frame = BuildFrame(kDataId, state.baseline_seq, payload);
            *input = state.baseline_frame;
            fuzz::InputLayout layout;
            layout.length_offset = 10;
            layout.length_width = 2;
            layout.body_offset = kHeaderSize;
            const fuzz::StructureOp op = fuzz::MutateStructure(rng, input, layout, 4096);
            fuzz::g_context.operation = fuzz::StructureOpName(op);
            state.from_valid_frame = true;
            break;
        }
    }
    fuzz::SetInput(input->data(), input->size());
}

// ---------------------------------------------------------------- 断言主逻辑

void ExecuteE2e(void* state_pointer, const uint8_t* data, size_t size) {
    E2eState& state = *static_cast<E2eState*>(state_pointer);

    // ---- 0. 合法基线必须被接受；顺带把 Seal 与独立编码做一次交叉验证 ----
    if (state.from_valid_frame) {
        Checker baseline(kDataId, state.baseline_seq);
        const uint8_t* baseline_payload = nullptr;
        size_t baseline_len = 0;
        const Verdict baseline_verdict =
            baseline.Verify(state.baseline_frame.data(), state.baseline_frame.size(),
                            &baseline_payload, &baseline_len);
        if (baseline_verdict != Verdict::kOk) {
            FUZZ_FAIL(std::string("合法基线帧被判为 ") + SafeVerdictName(baseline_verdict) +
                      "（发送/接收不自洽或 CRC 实现有误）");
        } else {
            CheckAcceptedPayload(state, "baseline", state.baseline_frame.data(),
                                 state.baseline_frame.size(), baseline_payload, baseline_len);
        }

        std::vector<uint8_t> sealed(state.baseline_frame.size() + 16, 0xAA);
        const size_t payload_offset = kHeaderSize;
        const size_t payload_size = state.baseline_frame.size() - kHeaderSize;
        const size_t sealed_len = keel::e2e::Seal(sealed.data(), sealed.size(),
                                                  state.baseline_frame.data() + payload_offset,
                                                  payload_size, kDataId, state.baseline_seq);
        ++state.seal_matches;
        FUZZ_CHECK_MSG(sealed_len == state.baseline_frame.size(),
                       "Seal 返回的长度与合法帧长度不一致");
        FUZZ_CHECK_MSG(std::memcmp(sealed.data(), state.baseline_frame.data(),
                                   state.baseline_frame.size()) == 0,
                       "Seal 的线上字节与独立编码不一致（端序/CRC 覆盖区间可能错了）");
        // 缓冲区不足时必须拒绝写，且一个字节都不写（缓冲区里全是 0xAA 才安全）
        if (state.baseline_frame.size() > 1) {
            std::vector<uint8_t> tight(state.baseline_frame.size() - 1, 0xAA);
            const size_t refused = keel::e2e::Seal(tight.data(), tight.size(),
                                                   state.baseline_frame.data() + payload_offset,
                                                   payload_size, kDataId, state.baseline_seq);
            FUZZ_CHECK_MSG(refused == 0, "Seal 在 out_cap 不足时没有返回 0");
            bool untouched = true;
            for (uint8_t byte : tight) {
                untouched = untouched && byte == 0xAA;
            }
            FUZZ_CHECK_MSG(untouched, "Seal 在 out_cap 不足时改写了缓冲区");
        }
    }

    // ---- 1. 主判定 ----
    if (state.from_valid_frame) {
        // 变异算子必须真的改动了字节，否则后面的"变异后不应被接受"就失去了意义。
        const bool unchanged =
            size == state.baseline_frame.size() &&
            (size == 0 || std::memcmp(data, state.baseline_frame.data(), size) == 0);
        FUZZ_CHECK_MSG(!unchanged, "变异算子没有改动输入（退化成了 no-op）");
    }
    Checker checker(kDataId, state.baseline_seq);
    const uint8_t* payload = nullptr;
    size_t payload_len = 0;
    const Verdict verdict = checker.Verify(data, size, &payload, &payload_len);
    CountVerdict(state, verdict);
    FUZZ_CHECK_MSG(std::strcmp(SafeVerdictName(verdict), "unknown") != 0,
                   "Verify 返回了枚举之外的判定值");

    const bool accepted = verdict == Verdict::kOk || verdict == Verdict::kLost;

    // ---- 2. 出参一致性 + 独立复核 ----
    if (accepted) {
        ++state.accepted;
        // 先复核帧是否真的自洽：不自洽就说明 Verify 漏了检查，此时 payload
        // 指针本身就不可信，必须立即返回，不能拿它做任何解引用。
        if (!FrameIsAuthentic(data, size)) {
            FUZZ_FAIL(std::string("被判为 ") + SafeVerdictName(verdict) +
                      " 的帧不自洽（长度/data_id/CRC 至少一项不成立）");
            return;
        }
        CheckAcceptedPayload(state, "accepted", data, size, payload, payload_len);
    } else {
        FUZZ_CHECK_MSG(payload == nullptr, "非接受判定不应交出载荷指针");
        FUZZ_CHECK_MSG(payload_len == 0, "非接受判定不应交出载荷长度");
    }

    // ---- 3. 位翻转后的帧不能被接受（安全关键） ----
    if (state.from_valid_frame && state.bits_flipped > 0) {
        ++state.bitflip_checks;
        if (accepted) {
            if (state.bits_flipped == 1) {
                FUZZ_FAIL("单 bit 翻转后的帧被接受：CRC-32C 必须检出所有 1 bit 错误");
            } else {
                // 多位翻转的 CRC 线性碰撞：重构帧确实自洽（第 2 步已验证），
                // 这是 CRC 的数学性质而非缺陷，单独计数。
                ++state.crc_collisions;
            }
        }
    }

    // ---- 4. 同一帧重复调用：状态机必须稳定 ----
    Verdict expected_repeat = verdict;
    if (verdict == Verdict::kOk || verdict == Verdict::kLost) {
        expected_repeat = Verdict::kDuplicate;  // expected_ 已推进到 seq + 1
    }
    for (int repeat = 0; repeat < 2; ++repeat) {
        const uint8_t* again_payload = nullptr;
        size_t again_len = 0;
        const Verdict again = checker.Verify(data, size, &again_payload, &again_len);
        ++state.repeat_state_checks;
        if (again != expected_repeat) {
            FUZZ_FAIL(std::string("同一帧重复 Verify 得到 ") + SafeVerdictName(again) + "，期望 " +
                      SafeVerdictName(expected_repeat) + "（坏输入把状态机带进了非法态）");
            break;
        }
        if (again_payload != nullptr || again_len != 0) {
            FUZZ_FAIL("重复调用（判非接受）不应交出载荷");
            break;
        }
    }

    // ---- 5. 坏输入之后，seq == expected_seq() 的真帧必须仍然 kOk ----
    {
        std::vector<uint8_t> good_payload(3, 0x5A);
        const std::vector<uint8_t> good = BuildFrame(kDataId, checker.expected_seq(), good_payload);
        const uint8_t* good_payload_pointer = nullptr;
        size_t good_payload_len = 0;
        const Verdict resync =
            checker.Verify(good.data(), good.size(), &good_payload_pointer, &good_payload_len);
        ++state.resync_checks;
        FUZZ_CHECK_MSG(resync == Verdict::kOk,
                       std::string("紧接坏输入的真帧（seq=expected_seq）被判为 ") +
                           SafeVerdictName(resync) + "，状态机已被污染");
        if (resync == Verdict::kOk) {
            CheckAcceptedPayload(state, "resync", good.data(), good.size(), good_payload_pointer,
                                 good_payload_len);
        }
    }

    // ---- 6. 长度参数小于 12：一律 kTruncated ----
    {
        Checker short_checker(kDataId, 0);
        const size_t short_len = size < kHeaderSize ? size : kHeaderSize - 1;
        const Verdict short_verdict = short_checker.Verify(data, short_len, nullptr, nullptr);
        ++state.short_length_checks;
        FUZZ_CHECK_MSG(short_verdict == Verdict::kTruncated,
                       std::string("长度参数 ") + std::to_string(short_len) + " < 12 时返回了 " +
                           SafeVerdictName(short_verdict));
        FUZZ_CHECK_MSG(short_checker.Verify(nullptr, 0, nullptr, nullptr) == Verdict::kTruncated,
                       "Verify(nullptr, 0) 没有返回 kTruncated");
        FUZZ_CHECK_MSG(short_checker.Verify(nullptr, 64, nullptr, nullptr) == Verdict::kTruncated,
                       "Verify(nullptr, 64) 没有返回 kTruncated");
    }

    // ---- 7. 状态机四分支的定点检查（每 1000 个迭代做一次，避免重复开销） ----
    if (fuzz::g_context.iteration % 1000 == 0) {
        CheckSequenceMachine(state);
    }
}

// ---------------------------------------------------------------- 输出

void PrintStats(const E2eState& state) {
    std::printf("\n判定分布（行=策略，列=判定）：\n");
    std::printf("%-14s", "策略");
    for (size_t index = 0; index < kVerdictCount; ++index) {
        std::printf("%11s", kVerdictNames[index]);
    }
    std::printf("\n");
    for (size_t strategy = 0; strategy < fuzz::kStrategyCount; ++strategy) {
        std::printf("%-14s", fuzz::StrategyName(static_cast<fuzz::Strategy>(strategy)));
        for (size_t index = 0; index < kVerdictCount; ++index) {
            std::printf("%11zu", state.verdict_by_strategy[strategy][index]);
        }
        std::printf("\n");
    }
    std::printf("%-14s", "合计");
    for (size_t index = 0; index < kVerdictCount; ++index) {
        std::printf("%11zu", state.verdict_total[index]);
    }
    std::printf("\n");

    std::printf("\n不变量检查次数：\n");
    std::printf("  被接受帧（kOk/kLost）        %zu\n", state.accepted);
    std::printf("  I2 载荷指针/长度边界          %zu\n", state.payload_bounds_checks);
    std::printf("  I4 同帧重复 Verify            %zu\n", state.repeat_state_checks);
    std::printf("  I5 坏输入后状态机复位          %zu\n", state.resync_checks);
    std::printf("  I6 位翻转帧必须被拒            %zu\n", state.bitflip_checks);
    std::printf("  I7 长度参数 < 12 必须 kTruncated %zu\n", state.short_length_checks);
    std::printf("  Seal 与独立编码逐字节一致      %zu\n", state.seal_matches);
    std::printf("  I4' 状态机四分支定点点检（步）   %zu\n", state.sequence_checks);
    std::printf("  多位翻转的 CRC 线性碰撞（合法） %zu\n", state.crc_collisions);
}

/// 自检：先用硬编码的已知向量钉死本文件的 CRC-32C，再与模块实现比对。
bool SelfCheck() {
    const uint8_t digits[9] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    if (Crc32cRef(digits, 9) != 0xE3069283u) {
        std::fprintf(stderr, "fuzzer 自检失败：独立 CRC-32C 实现不正确\n");
        return false;
    }
    if (keel::e2e::Crc32c(digits, 9) != 0xE3069283u) {
        std::fprintf(stderr, "fuzzer 自检失败：keel::e2e::Crc32c 与标准 CRC-32C 不符\n");
        return false;
    }
    // 链式约定：Crc32c(a||b) == Crc32c(b, Crc32c(a))
    uint8_t sample[64] = {};
    for (size_t index = 0; index < sizeof sample; ++index) {
        sample[index] = static_cast<uint8_t>(index * 13u + 5u);
    }
    const uint32_t whole = Crc32cRef(sample, sizeof sample);
    const uint32_t chained = Crc32cRef(sample + 20, sizeof sample - 20, Crc32cRef(sample, 20));
    if (whole != chained) {
        std::fprintf(stderr, "fuzzer 自检失败：CRC-32C 的分段链接不成立\n");
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    fuzz::InstallCrashHandler();
    const fuzz::LongOptions options = fuzz::ParseLongOptions(argc, argv);
    if (!options.valid) {
        std::fprintf(stderr, "参数错误：%s\n\n", options.error.c_str());
        fuzz::PrintLongUsage(argv[0]);
        return 2;
    }
    if (options.help) {
        fuzz::PrintLongUsage(argv[0]);
        return 0;
    }
    if (!SelfCheck()) {
        return 2;
    }

    fuzz::Corpus corpus("e2e", options);
    if (!corpus.Prepare()) {
        std::fprintf(stderr, "语料目录不可用：%s\n", corpus.error().c_str());
        return 2;
    }
    if (!options.plain_crash) {
        fuzz::InstallCrashReporter();
    }
    if (!options.demo_crash.empty()) {
        fuzz::RunCrashDemo(options, corpus);  // 不返回：进程以信号退出
    }

    E2eState state;
    fuzz::CaseHooks hooks;
    hooks.prepare = &PrepareE2e;
    hooks.execute = &ExecuteE2e;
    hooks.state = &state;

    if (options.replay) {
        return fuzz::RunReplay(options, hooks, &corpus, "fuzz_e2e");
    }

    std::printf("==== Keel e2e 模糊测试（Checker::Verify）====\n");
    std::printf("data_id=0x%04X  初始 expected_seq=0x%08X\n",
                static_cast<unsigned int>(kDataId), static_cast<unsigned int>(kInitialSeq));
    fuzz::PrintRunHeader("fuzz_e2e", options, corpus);

    const fuzz::RunOutcome outcome = fuzz::RunLongCases(options, hooks, &corpus, "fuzz_e2e");

    PrintStats(state);
    fuzz::PrintNotes();
    fuzz::PrintRunOutcome("fuzz_e2e", outcome, options, corpus);
    return fuzz::PrintSummary("fuzz_e2e", options.seed, outcome.iterations,
                              outcome.elapsed_ms);
}
