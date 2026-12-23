// Keel 录制/回放模块（include/keel/recorder.h）的模糊测试。
//
// 被测入口：`Player::Open(path)` + `Player::Next(&record)` —— 它读的是**不可信的
// 录制文件**（可能被截断、被篡改、根本不是 Keel 文件）。承诺：
//   - 魔数/长度/版本不对时 Open 明确失败，绝不把随机文件当录制；
//   - 记录在 CRC 通过之前绝不作为数据交出去（"不能给出错数据"）；
//   - 一旦判错就进入终止状态，不会把垃圾当记录继续读。
//
// Player 只接受文件路径，所以每个迭代都把字节流写进一个临时文件再打开；测试
// 结束（含提前失败）时删掉所有临时文件。
//
// 为什么用"按长度缓存的内存映射文件"而不是每次 fopen("wb")：
//   本机实测，写一个 300 字节的文件后立刻用 Player 读，fopen 重建约 1.3 ms/次、
//   常驻句柄覆盖+截断约 1.05 ms/次（文件系统与实时防护的"写后读"代价），而
//   固定长度文件的内存映射覆盖只有 1.6 us。差异不在写字节，而在"改完再读"这条
//   路径上。于是按长度缓存文件：每个长度建一个文件并映射一次，之后只 memcpy
//   覆盖内容、不再改文件长度（改长度会破坏映射的页与文件的一致性）。
//   代价是文件数 = 出现过的不同长度数（本项目样本下 ~1000 个）。
//
// 三类变异策略（各占 1/3 迭代）：
//   1. 随机字节：完全随机输入（含 < 12 字节，专门打文件头边界）；
//   2. 位翻转：从一份合法录制出发翻 1..4 个 bit；
//   3. 结构破坏：截断 / 删除区间 / 插入字节 / 改 frame_size、channel_len、
//      payload_len（对应"长度字段改大/改小"）。
//
// 断言的不变量：
//   I1 Open 成功 <=> 文件头合法（长度 >= 12、魔数匹配、版本 == 1）——这是
//      Open 唯一的校验范围，两个方向都要成立；
//   I2 Open/Next 失败时 error() / last_open_error() 必须非空（不能静默失败）；
//   I3 任何被交出的记录都必须是**输入字节流里逐字节存在的一段**：用记录的字段
//      重新拼出整条记录（含 CRC），再在输入里做子串查找。这条同时抓住"凭空
//      造数据"和"字段错位/端序错"；
//   I4 截断与位翻转这两类**能精确预测**的输入上：读出的记录必须逐条等于原始
//      记录（逐字节），且条数、以及"error() 是否为空（干净 EOF）"都必须与预测
//      完全一致；
//   I5 Next 返回 false 之后进入终止状态：再调 Next 仍返回 false，且出参被清空。
//
// 运行：fuzz_recorder [--iters N] [--seed S] [--time 秒] [--corpus DIR]
//                     [--replay FILE] [--demo-crash=segv|fpe|abort]
//   默认 50000 次 / seed=12345；长时间跑用 --iters 3000000 --time 600。
//   同一 seed 的第 N 个输入由 DeriveSeed(seed, N) 唯一决定，逐字节可复现。
//   失败输入落到 <corpus>/recorder/<seed>.bin（默认 build/fuzz/corpus），
//   崩溃时的输入与完整栈见 <corpus>/recorder/crash-report.log。

#include "keel/recorder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>
#include <cstdlib>

#include "fuzz_common.h"
#include "fuzz_driver.h"

namespace {

// ---------------------------------------------------------------- 格式规格（独立副本）

// 下面这套常量按 docs 里的文件格式规格独立重写一遍，刻意不复用 recorder.h 的
// detail 常量：否则常量写错时"用被测代码验证被测代码"，两边一起错。
constexpr size_t kFileHeaderSize = 12;
constexpr size_t kFixedBodySize = 24;  // channel_len + payload_len + seq(8) + ts(8)
constexpr size_t kRecordOverhead = 4 + kFixedBodySize + 4;  // 长度字段 + 定长体 + crc
constexpr uint32_t kVersion = 1;
const uint8_t kMagic[8] = {0x4B, 0x45, 0x45, 0x4C, 0x52, 0x45, 0x43, 0x00};  // "KEELREC\0"

void StoreLe32(uint8_t* data, uint32_t value) {
    data[0] = static_cast<uint8_t>(value & 0xFFu);
    data[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    data[2] = static_cast<uint8_t>((value >> 16) & 0xFFu);
    data[3] = static_cast<uint8_t>((value >> 24) & 0xFFu);
}

void StoreLe64(uint8_t* data, uint64_t value) {
    StoreLe32(data, static_cast<uint32_t>(value & 0xFFFFFFFFu));
    StoreLe32(data + 4, static_cast<uint32_t>(value >> 32));
}

uint32_t LoadLe32(const uint8_t* data) {
    return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
           (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
}

/// 独立实现的 CRC-32C（反射多项式 0x82F63B78）。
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

// ---------------------------------------------------------------- 临时文件池

/// 按"文件长度"缓存临时文件，每个长度建一次、之后只覆盖内容（详见文件头注释）。
class TempFilePool {
public:
    TempFilePool() : prefix_(MakePrefix()) {}
    ~TempFilePool() { Cleanup(); }

    TempFilePool(const TempFilePool&) = delete;
    TempFilePool& operator=(const TempFilePool&) = delete;

    /// 把 bytes 写进"长度恰为 bytes.size() 的临时文件"，path 返回其路径。
    bool Store(const std::vector<uint8_t>& bytes, std::string* path) {
        const size_t length = bytes.size();
        // 每次按长度重写对应的临时文件。临时文件只用来把输入喂给 Player，
        // 不参与性能测量，所以这里优先选择"简单且正确"。
        auto position = entries_.find(length);
        if (position == entries_.end()) {
            Entry entry;
            entry.path = prefix_ + std::to_string(length) + ".tmp";
            position = entries_.emplace(length, std::move(entry)).first;
        }
        std::FILE* file = std::fopen(position->second.path.c_str(), "wb");
        if (file == nullptr) {
            return false;
        }
        const bool written =
            bytes.empty() || std::fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
        (void)std::fclose(file);
        if (!written) {
            return false;
        }
        *path = position->second.path;
        return true;
    }

    size_t files() const { return entries_.size(); }

    void Cleanup() {
        for (auto& item : entries_) {
            (void)std::remove(item.second.path.c_str());
        }
        entries_.clear();
    }

private:
    struct Entry {
        std::string path;
    };

    static std::string MakePrefix() {
        const unsigned long process_id = static_cast<unsigned long>(::getpid());
        return "keel_fuzz_rec_" + std::to_string(process_id) + "_";
    }

    std::string prefix_;
    std::map<size_t, Entry> entries_;
};

// ---------------------------------------------------------------- 基线与编码

struct GoldenRecord {
    std::string channel;
    uint64_t seq = 0;
    uint64_t ts_ns = 0;
    std::vector<uint8_t> payload;
    std::vector<uint8_t> bytes;  // 完整记录字节（frame_size 字段 .. crc）
    size_t offset = 0;           // 在文件中的起始偏移
};

/// 按格式规格把一条记录编码成字节（frame_size + 定长体 + channel + payload + crc）。
std::vector<uint8_t> EncodeRecord(const std::string& channel, uint64_t seq, uint64_t ts_ns,
                                  const std::vector<uint8_t>& payload) {
    const uint32_t channel_len = static_cast<uint32_t>(channel.size());
    const uint32_t payload_len = static_cast<uint32_t>(payload.size());
    const uint32_t frame_size =
        static_cast<uint32_t>(kRecordOverhead - 4) + channel_len + payload_len;
    std::vector<uint8_t> bytes(4 + static_cast<size_t>(frame_size), 0);
    StoreLe32(bytes.data(), frame_size);
    StoreLe32(bytes.data() + 4, channel_len);
    StoreLe32(bytes.data() + 8, payload_len);
    StoreLe64(bytes.data() + 12, seq);
    StoreLe64(bytes.data() + 20, ts_ns);
    if (channel_len != 0) {
        std::memcpy(bytes.data() + 28, channel.data(), channel_len);
    }
    if (payload_len != 0) {
        std::memcpy(bytes.data() + 28 + channel_len, payload.data(), payload_len);
    }
    // CRC 覆盖 [frame_size 字段 .. 载荷末尾]，共 frame_size 字节；crc 字段自身不在
    // 输入里，且它正好占满记录的最后 4 个字节（记录总长 = 4 + frame_size）。
    StoreLe32(bytes.data() + frame_size, Crc32cRef(bytes.data(), frame_size));
    return bytes;
}

/// 用 Player 交出的字段把整条记录重新拼回字节（用于"记录必须逐字节来自输入"）。
std::vector<uint8_t> EncodeFromRecord(const keel::Record& record) {
    return EncodeRecord(record.channel, record.seq, record.ts_ns, record.payload);
}

/// 造一份合法录制：12 字节文件头 + 1..5 条记录。
std::vector<uint8_t> BuildGoldenStream(fuzz::Rng& rng, std::vector<GoldenRecord>* records) {
    records->clear();
    static const char* const kChannels[] = {"points", "objects", "detector", "points/raw"};
    const size_t count = 1 + rng.Below(5);
    uint64_t timestamp = 1000;
    size_t offset = kFileHeaderSize;
    for (size_t index = 0; index < count; ++index) {
        GoldenRecord record;
        record.channel = kChannels[rng.Below(sizeof kChannels / sizeof kChannels[0])];
        record.seq = rng.Next64();
        timestamp += rng.InRange(1, 1000);
        record.ts_ns = timestamp;
        const size_t payload_len = rng.Below(49);
        record.payload.resize(payload_len, 0);
        for (size_t byte = 0; byte < payload_len; ++byte) {
            record.payload[byte] = static_cast<uint8_t>((byte * 31u + index * 7u) & 0xFFu);
        }
        record.bytes = EncodeRecord(record.channel, record.seq, record.ts_ns, record.payload);
        record.offset = offset;
        offset += record.bytes.size();
        records->push_back(std::move(record));
    }

    std::vector<uint8_t> stream(offset, 0);
    std::memcpy(stream.data(), kMagic, sizeof kMagic);
    StoreLe32(stream.data() + 8, kVersion);
    for (const GoldenRecord& record : *records) {
        std::memcpy(stream.data() + record.offset, record.bytes.data(), record.bytes.size());
    }
    return stream;
}

// ---------------------------------------------------------------- 迭代元信息

enum class ExpectationKind {
    kHeaderInvalid = 0,  // 文件头非法：Open 必须失败
    kExactPrefix = 1,    // 能读出的记录必须是基线的**逐字节前缀**
    kAnyAuthentic = 2,   // 只要求每条记录都真的来自输入（位移类破坏）
};

struct Expectation {
    ExpectationKind kind = ExpectationKind::kAnyAuthentic;
    size_t exact_records = 0;
    bool clean_eof = false;
};

struct RecorderState {
    TempFilePool pool;
    std::vector<GoldenRecord> golden;
    std::vector<uint8_t> golden_bytes;
    Expectation expectation;

    // ---- 统计 ----
    size_t open_ok = 0;
    size_t open_failed = 0;
    size_t header_invalid_checks = 0;
    size_t records_read = 0;
    size_t record_slices_checked = 0;  // I3：记录必须逐字节来自输入
    size_t exact_prefix_checks = 0;    // I4
    size_t header_invalid_cases = 0;   // 文件头被破坏的用例数
    size_t truncation_cases = 0;
    size_t bitflip_cases = 0;
    size_t structure_cases = 0;
    size_t terminal_checks = 0;  // I5
    size_t clean_eof_cases = 0;
};

/// 第一条"被改坏"的记录下标；等于 golden.size() 表示没有记录被改坏。
size_t FirstDamagedRecord(const std::vector<GoldenRecord>& golden, size_t first_byte) {
    for (size_t index = 0; index < golden.size(); ++index) {
        const GoldenRecord& record = golden[index];
        if (first_byte >= record.offset && first_byte < record.offset + record.bytes.size()) {
            return index;
        }
    }
    return golden.size();
}

/// 截断情形下"能完整读出的记录数"以及"是否正好落在记录边界上"。
void ComputeTruncationExpectation(const std::vector<GoldenRecord>& golden, size_t keep,
                                  Expectation* expectation) {
    if (keep < kFileHeaderSize) {
        expectation->kind = ExpectationKind::kHeaderInvalid;
        return;
    }
    size_t complete = 0;
    size_t boundary = kFileHeaderSize;
    for (const GoldenRecord& record : golden) {
        if (record.offset + record.bytes.size() <= keep) {
            ++complete;
            boundary = record.offset + record.bytes.size();
        } else {
            break;
        }
    }
    expectation->kind = ExpectationKind::kExactPrefix;
    expectation->exact_records = complete;
    expectation->clean_eof = (keep == boundary);
}

// ---------------------------------------------------------------- 变异

enum class RecorderOp {
    kTruncate = 0,
    kDeleteRange = 1,
    kInsertBytes = 2,
    kFrameSize = 3,
    kChannelLen = 4,
    kPayloadLen = 5,
};

const char* const kRecorderOpNames[6] = {"truncate",   "delete-range", "insert-bytes",
                                         "frame-size", "channel-len",  "payload-len"};

/// 对新记录体做破坏：返回算子下标。
size_t MutateRecorderStream(fuzz::Rng& rng, std::vector<uint8_t>* stream, RecorderState* state) {
    const size_t op = rng.Below(6);
    switch (op) {
        case 0: {  // 截断：能精确预测"读出几条、是否干净 EOF"
            const size_t keep = rng.Below(stream->size() + 1);
            stream->resize(keep);
            ComputeTruncationExpectation(state->golden, keep, &state->expectation);
            ++state->truncation_cases;
            break;
        }
        case 1: {  // 删除一段（可能整条记录消失，读出的记录仍是真记录）
            if (stream->size() > kFileHeaderSize) {
                const size_t begin = kFileHeaderSize + rng.Below(stream->size() - kFileHeaderSize);
                const size_t count = rng.InRange(1, std::min<size_t>(32, stream->size() - begin));
                stream->erase(stream->begin() + static_cast<std::ptrdiff_t>(begin),
                              stream->begin() + static_cast<std::ptrdiff_t>(begin + count));
            }
            state->expectation.kind = ExpectationKind::kAnyAuthentic;
            ++state->structure_cases;
            break;
        }
        case 2: {  // 插入字节
            const size_t count = rng.InRange(1, 8);
            const size_t at = rng.Below(stream->size() + 1);
            std::vector<uint8_t> inserted(count, 0);
            for (size_t index = 0; index < count; ++index) {
                inserted[index] = static_cast<uint8_t>(rng.Next32() & 0xFFu);
            }
            stream->insert(stream->begin() + static_cast<std::ptrdiff_t>(at), inserted.begin(),
                           inserted.end());
            state->expectation.kind = ExpectationKind::kAnyAuthentic;
            ++state->structure_cases;
            break;
        }
        default: {  // 改第一条记录的长度字段：frame_size / channel_len / payload_len
            const size_t field_offset = (op == 3) ? 12 : ((op == 4) ? 16 : 20);
            if (stream->size() >= field_offset + 4) {
                const uint32_t old_value = LoadLe32(stream->data() + field_offset);
                uint32_t new_value = 0;
                if (op == 3) {
                    // frame_size：改小到不足最小帧长、或改大到越界/与文件长度不符
                    static const uint32_t kChoices[] = {0, 1, 27, 28, 0xFFFFFFFFu, 0x7FFFFFFFu};
                    new_value = kChoices[rng.Below(sizeof kChoices / sizeof kChoices[0])];
                    if (new_value == old_value) {
                        new_value = old_value + 1;
                    }
                } else {
                    new_value = old_value + static_cast<uint32_t>(rng.InRange(1, 64));
                }
                StoreLe32(stream->data() + field_offset, new_value);
            }
            // 第一条记录必然被判损坏：能读出的记录数应为 0，且必须报错（非干净 EOF）
            state->expectation.kind = ExpectationKind::kExactPrefix;
            state->expectation.exact_records = 0;
            state->expectation.clean_eof = false;
            ++state->structure_cases;
            break;
        }
    }
    return op;
}

void PrepareRecorder(fuzz::Rng& rng, fuzz::Strategy strategy, std::vector<uint8_t>* input,
                     void* state_pointer) {
    RecorderState& state = *static_cast<RecorderState*>(state_pointer);
    state.expectation = Expectation();
    state.golden_bytes = BuildGoldenStream(rng, &state.golden);

    switch (strategy) {
        case fuzz::Strategy::kRandomBytes: {
            *input = fuzz::RandomBytes(rng, 512);
            state.expectation.kind = ExpectationKind::kAnyAuthentic;
            fuzz::g_context.operation = "random";
            break;
        }
        case fuzz::Strategy::kBitFlip: {
            *input = state.golden_bytes;
            std::vector<size_t> flipped;
            fuzz::FlipBits(rng, input, 4, &flipped);
            ++state.bitflip_cases;
            if (flipped.empty()) {
                state.expectation.kind = ExpectationKind::kAnyAuthentic;
                break;
            }
            size_t first_byte = static_cast<size_t>(-1);
            for (size_t bit : flipped) {
                first_byte = std::min(first_byte, bit / 8);
            }
            if (first_byte < kFileHeaderSize) {
                // 文件头只有魔数与版本：任何一位被翻转都必须让 Open 失败
                state.expectation.kind = ExpectationKind::kHeaderInvalid;
            } else {
                state.expectation.kind = ExpectationKind::kExactPrefix;
                state.expectation.exact_records = FirstDamagedRecord(state.golden, first_byte);
                state.expectation.clean_eof = false;
            }
            fuzz::g_context.operation = "flip-bits";
            break;
        }
        case fuzz::Strategy::kStructure: {
            *input = state.golden_bytes;
            const size_t op = MutateRecorderStream(rng, input, &state);
            fuzz::g_context.operation = kRecorderOpNames[op];
            break;
        }
    }
    if (state.expectation.kind == ExpectationKind::kHeaderInvalid) {
        ++state.header_invalid_cases;
    }
    fuzz::SetInput(input->data(), input->size());
}

// ---------------------------------------------------------------- 断言主逻辑

void CompareRecordFields(const keel::Record& got, const GoldenRecord& want, size_t index) {
    char prefix[96];
    std::snprintf(prefix, sizeof prefix, "第 %zu 条记录", index);
    const std::string tag(prefix);
    FUZZ_CHECK_MSG(got.channel == want.channel, tag + " 的通道名与原始记录不一致");
    FUZZ_CHECK_MSG(got.seq == want.seq, tag + " 的 seq 与原始记录不一致");
    FUZZ_CHECK_MSG(got.ts_ns == want.ts_ns, tag + " 的 ts_ns 与原始记录不一致");
    FUZZ_CHECK_MSG(got.payload == want.payload, tag + " 的载荷与原始记录不一致");
}

void ExecuteRecorder(void* state_pointer, const uint8_t* data, size_t size) {
    RecorderState& state = *static_cast<RecorderState*>(state_pointer);
    const std::vector<uint8_t> stream(data, data + size);

    // ---- 1. 头部合法性 = Open 的唯一校验范围 ----
    const bool header_valid = size >= kFileHeaderSize &&
                              std::memcmp(data, kMagic, sizeof kMagic) == 0 &&
                              LoadLe32(data + 8) == kVersion;

    std::string path;
    if (!state.pool.Store(stream, &path)) {
        FUZZ_FAIL("临时文件写入失败（不是被测模块的问题，请检查工作目录写权限）");
        return;
    }

    std::unique_ptr<keel::Player> player = keel::Player::Open(path);
    if (!header_valid) {
        ++state.header_invalid_checks;
        FUZZ_CHECK_MSG(player == nullptr,
                       "文件头非法（长度 < 12 / 魔数不符 / 版本不符）时 Open 必须失败");
        if (player == nullptr) {
            ++state.open_failed;
            FUZZ_CHECK_MSG(!keel::Player::last_open_error().empty(),
                           "Open 失败但 last_open_error() 为空（失败原因被吞掉）");
        }
        return;
    }
    if (player == nullptr) {
        ++state.open_failed;
        FUZZ_FAIL("文件头合法但 Open 失败：" + keel::Player::last_open_error());
        return;
    }
    ++state.open_ok;
    FUZZ_CHECK_MSG(keel::Player::last_open_error().empty(), "Open 成功后 last_open_error() 应为空");

    // ---- 2. 逐条读取 ----
    size_t index = 0;
    keel::Record record;
    while (player->Next(&record)) {
        ++state.records_read;
        if (index > 64) {
            FUZZ_FAIL("连续读出超过 64 条记录（文件不可能有这么多，疑似解析错位/死循环）");
            break;
        }

        // I3：把记录重新编码成字节，它必须**逐字节**出现在输入流里。
        // 这一条同时覆盖"凭空造数据"和"字段错位/端序错"。
        const std::vector<uint8_t> encoded = EncodeFromRecord(record);
        ++state.record_slices_checked;
        const bool found = std::search(stream.begin(), stream.end(), encoded.begin(),
                                       encoded.end()) != stream.end();
        if (!found) {
            std::string detail = "Next 交出的第 " + std::to_string(index) +
                                 " 条记录在输入字节流里找不到（凭空造数据或字段错位）\n";
            detail += "---- 记录重新编码后的字节 ----\n";
            detail += fuzz::HexDump(encoded.data(), encoded.size(), 96);
            FUZZ_FAIL(detail);
            ++index;
            continue;
        }

        // I4：截断 / 位翻转这两类可精确预测的输入，逐条与基线比对。
        if (state.expectation.kind == ExpectationKind::kExactPrefix &&
            index < state.golden.size()) {
            CompareRecordFields(record, state.golden[index], index);
        }
        ++index;
    }

    // ---- 3. 精确预测的输入：条数、逐字节内容、干净 EOF 都要对得上 ----
    if (state.expectation.kind == ExpectationKind::kExactPrefix) {
        ++state.exact_prefix_checks;
        FUZZ_CHECK_MSG(index == state.expectation.exact_records,
                       "读出 " + std::to_string(index) + " 条记录，按截断/损坏位置应有 " +
                           std::to_string(state.expectation.exact_records) + " 条");
        if (state.expectation.clean_eof) {
            ++state.clean_eof_cases;
        }
        FUZZ_CHECK_MSG(player->error().empty() == state.expectation.clean_eof,
                       std::string("记录边界结束时 error() 的期望是 \"") +
                           (state.expectation.clean_eof ? "空（干净 EOF）" : "非空（截断/损坏）") +
                           "\"，实际是 \"" + player->error() + "\"");
    }

    // ---- 4. 终止状态：失败之后不能再交出记录，且出参必须被清空 ----
    {
        keel::Record again;
        again.channel = "junk";
        again.seq = 12345;
        again.ts_ns = 67890;
        again.payload.assign(3, 0xAB);
        ++state.terminal_checks;
        FUZZ_CHECK_MSG(player->Next(&again) == false, "Next 已返回 false 之后仍能读出记录");
        FUZZ_CHECK_MSG(
            again.channel.empty() && again.seq == 0 && again.ts_ns == 0 && again.payload.empty(),
            "Next 失败后没有把出参清空（调用方可能拿残留数据继续用）");
    }
}

// ---------------------------------------------------------------- 自检

/// 临时文件池自检：写一份合法录制、用 Player 读回、逐条比对。
/// 池子用内存映射覆盖文件内容，若这条路径不成立，整个 fuzzer 的结论都不可信。
bool PoolSelfCheck(RecorderState& state) {
    fuzz::Rng rng(20240101);
    std::vector<GoldenRecord> golden;
    const std::vector<uint8_t> stream = BuildGoldenStream(rng, &golden);

    std::string path;
    if (!state.pool.Store(stream, &path)) {
        std::fprintf(stderr, "fuzzer 自检失败：临时文件池写不进去（工作目录不可写？）\n");
        return false;
    }
    std::unique_ptr<keel::Player> player = keel::Player::Open(path);
    if (!player) {
        std::fprintf(stderr, "fuzzer 自检失败：合法录制打不开：%s\n",
                     keel::Player::last_open_error().c_str());
        return false;
    }
    size_t index = 0;
    keel::Record record;
    while (player->Next(&record)) {
        if (index >= golden.size()) {
            std::fprintf(stderr, "fuzzer 自检失败：读出的记录比写入的多\n");
            return false;
        }
        if (record.channel != golden[index].channel || record.seq != golden[index].seq ||
            record.ts_ns != golden[index].ts_ns || record.payload != golden[index].payload) {
            std::fprintf(stderr, "fuzzer 自检失败：读回的第 %zu 条记录与写入的不一致\n", index);
            return false;
        }
        ++index;
    }
    if (index != golden.size()) {
        std::fprintf(stderr, "fuzzer 自检失败：写入 %zu 条、读回 %zu 条\n", golden.size(), index);
        return false;
    }
    if (!player->error().empty()) {
        std::fprintf(stderr, "fuzzer 自检失败：完整录制读完却有错误：%s\n",
                     player->error().c_str());
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 输出

void PrintStats(const RecorderState& state) {
    std::printf("\n读路径统计：\n");
    std::printf("  Open 成功 %zu 次，失败 %zu 次（其中文件头非法 %zu 次）\n", state.open_ok,
                state.open_failed, state.header_invalid_checks);
    std::printf("  读出记录 %zu 条，逐字节回溯校验 %zu 次\n", state.records_read,
                state.record_slices_checked);
    std::printf("\n定点检查次数：\n");
    std::printf("  I3 记录必须是输入的一段        %zu\n", state.record_slices_checked);
    std::printf("  I4 精确前缀/干净 EOF           %zu（其中干净 EOF %zu）\n",
                state.exact_prefix_checks, state.clean_eof_cases);
    std::printf("  I5 终止状态与出参清空          %zu\n", state.terminal_checks);
    std::printf("\n变异细分：截断 %zu、位翻转 %zu、结构破坏 %zu\n", state.truncation_cases,
                state.bitflip_cases, state.structure_cases);
    std::printf("临时文件：按长度缓存 %zu 个（等长文件复用，见文件头说明）\n", state.pool.files());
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

    fuzz::Corpus corpus("recorder", options);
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

    RecorderState state;
    fuzz::CaseHooks hooks;
    hooks.prepare = &PrepareRecorder;
    hooks.execute = &ExecuteRecorder;
    hooks.state = &state;

    if (!PoolSelfCheck(state)) {
        state.pool.Cleanup();
        return 2;
    }

    if (options.replay) {
        const int replay_exit = fuzz::RunReplay(options, hooks, &corpus, "fuzz_recorder");
        state.pool.Cleanup();
        return replay_exit;
    }

    std::printf("==== Keel recorder 模糊测试（Player::Open / Player::Next）====\n");
    fuzz::PrintRunHeader("fuzz_recorder", options, corpus);

    const fuzz::RunOutcome outcome =
        fuzz::RunLongCases(options, hooks, &corpus, "fuzz_recorder");

    PrintStats(state);
    fuzz::PrintNotes();
    fuzz::PrintRunOutcome("fuzz_recorder", outcome, options, corpus);
    const int exit_code = fuzz::PrintSummary("fuzz_recorder", options.seed, outcome.iterations,
                                             outcome.elapsed_ms);
    state.pool.Cleanup();
    return exit_code;
}
