// Keel 录制/回放模块的测试。
//
// 覆盖任务要求的七类场景，外加文件格式黄金字节、生命周期/限额、fsync 与
// 1 MB 大帧：
//   1. 写 100 条读回 100 条，字段逐条相等
//   2. SeekTime 定位（含 EOF 后重定位、越界失败）
//   3. 通道过滤
//   4. 中间字节翻转：坏记录之前全部正确，坏记录绝不作为数据返回
//   5. 截断到记录中间/长度字段中间：之前记录可读，残缺记录不返回
//   6. 随机文件/空文件/版本不支持/空路径：打开明确失败
//   7. 10000 × 1 KB 吞吐
//
// 测试不借用 recorder.h 的 detail 常量，格式偏移在下面按文件格式规格独立
// 重写一遍，避免"用被测代码验证被测代码"。
//
// 临时文件都落在可执行文件所在目录（构建命令下就是 build\rec\），main 在
// 开始与结束各清理一次；中途失败也不会给下一次运行留脏文件。

#include "keel/recorder.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "keel/e2e.h"

namespace {

using keel::Player;
using keel::Record;
using keel::Recorder;
using Clock = std::chrono::steady_clock;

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

#define CHECK_RECORD(got, want, index) CheckRecordAt((got), (want), (index), __LINE__)

// ------------------------------------------------------------ 格式规格（独立副本）

constexpr size_t kFileHeaderSize = 12;
constexpr size_t kFixedBodySize = 24;  // channel_len + payload_len + seq + ts
constexpr size_t kRecordPrefix = 28;   // 4 字节长度 + kFixedBodySize
constexpr size_t kCrcSize = 4;
constexpr size_t kRecordOverhead = kRecordPrefix + kCrcSize;  // 32

constexpr uint8_t kMagic[8] = {0x4B, 0x45, 0x45, 0x4C, 0x52, 0x45, 0x43, 0x00};  // "KEELREC\0"

std::filesystem::path g_tmp_dir = "build/rec";

const char* const kTmpNames[] = {
    "rec_test_roundtrip.rec", "rec_test_seek.rec",    "rec_test_filter.rec",
    "rec_test_corrupt.rec",   "rec_test_trunc.rec",   "rec_test_golden.rec",
    "rec_test_badmagic.bin",  "rec_test_version.rec", "rec_test_empty.bin",
    "rec_test_empty.rec",     "rec_test_limits.rec",  "rec_test_fsync.rec",
    "rec_test_large.rec",     "rec_test_1mb.rec",
};

std::string TmpPath(const char* name) {
    return (g_tmp_dir / name).string();
}

void CleanupTempFiles() {
    for (const char* name : kTmpNames) {
        std::error_code ec;
        std::filesystem::remove(g_tmp_dir / name, ec);
    }
}

// ------------------------------------------------------------ 小工具

uint32_t DecodeLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint64_t DecodeLe64(const uint8_t* p) {
    return static_cast<uint64_t>(DecodeLe32(p)) | (static_cast<uint64_t>(DecodeLe32(p + 4)) << 32);
}

Record MakeRecord(const std::string& channel, uint64_t seq, uint64_t ts_ns, size_t payload_len,
                  uint64_t seed) {
    Record r;
    r.channel = channel;
    r.seq = seq;
    r.ts_ns = ts_ns;
    r.payload.resize(payload_len);
    for (size_t i = 0; i < payload_len; ++i) {
        const uint64_t v = static_cast<uint64_t>(i) * 131 + seed * 7 + 3;
        r.payload[i] = static_cast<uint8_t>(v & 0xFFu);
    }
    return r;
}

uint64_t EncodedSize(const Record& r) {
    return static_cast<uint64_t>(kRecordOverhead + r.channel.size() + r.payload.size());
}

/// 第 index 条记录在文件里的起始偏移（index 可等于记录数，表示文件尾）。
uint64_t RecordOffset(const std::vector<Record>& records, size_t index) {
    uint64_t offset = kFileHeaderSize;
    for (size_t i = 0; i < index && i < records.size(); ++i) {
        offset += EncodedSize(records[i]);
    }
    return offset;
}

bool SameRecord(const Record& a, const Record& b) {
    return a.channel == b.channel && a.seq == b.seq && a.ts_ns == b.ts_ns && a.payload == b.payload;
}

void CheckRecordAt(const Record& got, const Record& want, size_t index, int line) {
    if (SameRecord(got, want)) {
        return;
    }
    std::printf("  FAIL %s:%d  record[%zu] mismatch\n", __FILE__, line, index);
    std::printf(
        "       channel '%s' vs '%s'; seq %llu vs %llu; ts %llu vs %llu; payload %zu vs %zu\n",
        got.channel.c_str(), want.channel.c_str(), static_cast<unsigned long long>(got.seq),
        static_cast<unsigned long long>(want.seq), static_cast<unsigned long long>(got.ts_ns),
        static_cast<unsigned long long>(want.ts_ns), got.payload.size(), want.payload.size());
    ++g_failures;
}

bool ReadAllBytes(const std::string& path, std::vector<uint8_t>* out) {
    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return false;
    }
    in.seekg(0, std::ios::end);
    const std::streamoff end = in.tellg();
    if (end < 0) {
        return false;
    }
    in.seekg(0, std::ios::beg);
    out->assign(static_cast<size_t>(end), 0);
    if (!out->empty()) {
        in.read(reinterpret_cast<char*>(out->data()), static_cast<std::streamsize>(out->size()));
    }
    return static_cast<bool>(in) || in.eof();
}

bool WriteAllBytes(const std::string& path, const std::vector<uint8_t>& bytes) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out.is_open()) {
        return false;
    }
    if (!bytes.empty()) {
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    out.close();
    return static_cast<bool>(out);
}

bool TruncateTo(const std::string& path, uint64_t size) {
    std::error_code ec;
    std::filesystem::resize_file(path, static_cast<uintmax_t>(size), ec);
    return !ec;
}

/// 用 Recorder 写一整组记录并 Close；失败时打印原因。
bool WriteRecords(const std::string& path, const std::vector<Record>& records, bool fsync = false) {
    Recorder::Options opts;
    opts.path = path;
    opts.fsync_per_record = fsync;
    auto rec = Recorder::Create(opts);
    if (!rec) {
        std::printf("  Create failed: %s\n", Recorder::last_create_error().c_str());
        return false;
    }
    for (const auto& r : records) {
        if (!rec->Append(r)) {
            std::printf("  Append failed: %s\n", rec->error().c_str());
            (void)rec->Close();
            return false;
        }
    }
    if (!rec->Close()) {
        std::printf("  Close failed: %s\n", rec->error().c_str());
        return false;
    }
    return true;
}

/// 打开文件，校验前 prefix_count 条，然后要求下一条返回 false。
/// keyword == nullptr 表示期望干净 EOF（error() 为空）；否则 error() 必须
/// 包含该关键字（"截断"/"CRC" 等）。
void CheckPrefixAndEnd(const std::string& path, const std::vector<Record>& records,
                       size_t prefix_count, const char* keyword) {
    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    for (size_t i = 0; i < prefix_count; ++i) {
        Record got;
        const bool ok = player->Next(&got);
        CHECK(ok);
        if (!ok) {
            return;
        }
        CHECK_RECORD(got, records[i], i);
    }
    Record got;
    got.channel = "sentinel";
    got.payload = {1, 2, 3};
    CHECK(!player->Next(&got));
    CHECK(got.channel.empty());
    CHECK(got.payload.empty());
    if (keyword == nullptr) {
        CHECK(player->error().empty());
    } else {
        CHECK(player->error().find(keyword) != std::string::npos);
    }
}

double Seconds(Clock::time_point begin, Clock::time_point end) {
    return std::chrono::duration<double>(end - begin).count();
}

// ------------------------------------------------------------ 用例

// 文件头 + 单条记录逐字节钉死：魔数、版本、长度、LE64 字段、payload、CRC。
void HeaderAndFraming() {
    const std::string path = TmpPath("rec_test_golden.rec");
    Record want = MakeRecord("cam", 0x0102030405060708ull, 0x1234567890ABCDEFull, 4, 5);
    want.payload = {0, 1, 2, 255};
    const std::vector<Record> records = {want};
    CHECK(WriteRecords(path, records));

    std::vector<uint8_t> bytes;
    CHECK(ReadAllBytes(path, &bytes));
    CHECK_EQ(bytes.size(), kFileHeaderSize + kRecordOverhead + 3 + 4);  // 51
    if (bytes.size() != 51) {
        return;
    }

    CHECK(std::memcmp(bytes.data(), kMagic, sizeof kMagic) == 0);
    CHECK_EQ(DecodeLe32(bytes.data() + 8), 1u);  // version

    const uint32_t frame_size = DecodeLe32(bytes.data() + 12);
    CHECK_EQ(frame_size, 35u);  // 28 + 3 + 4
    if (frame_size != 35) {
        return;
    }
    CHECK_EQ(DecodeLe32(bytes.data() + 16), 3u);                    // channel_len
    CHECK_EQ(DecodeLe32(bytes.data() + 20), 4u);                    // payload_len
    CHECK_EQ(DecodeLe64(bytes.data() + 24), 0x0102030405060708ll);  // seq
    CHECK_EQ(DecodeLe64(bytes.data() + 32), 0x1234567890ABCDEFll);  // ts
    CHECK(std::memcmp(bytes.data() + 40, "cam", 3) == 0);           // channel
    CHECK(std::memcmp(bytes.data() + 43, want.payload.data(), 4) == 0);
    // crc 在记录末尾：12 + 4 + frame_size - 4 = 12 + frame_size。
    CHECK_EQ(DecodeLe32(bytes.data() + 12 + frame_size),
             keel::e2e::Crc32c(bytes.data() + 12, frame_size));

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    Record got;
    CHECK(player->Next(&got));
    CHECK_RECORD(got, want, 0);
    CHECK(!player->Next(&got));
    CHECK(player->error().empty());
}

// 100 条往返：通道/seq/ts/payload 逐条相等，count/bytes_written 自洽。
void RoundTrip100() {
    const std::string path = TmpPath("rec_test_roundtrip.rec");
    std::vector<Record> records;
    records.reserve(100);
    for (int i = 0; i < 100; ++i) {
        const char* channel =
            (i % 3 == 0) ? "camera.front" : ((i % 3 == 1) ? "lidar.top" : "chassis");
        records.push_back(MakeRecord(channel, static_cast<uint64_t>(i) * 7 + 3,
                                     1'000'000'000ull + static_cast<uint64_t>(i) * 1'000'000ull,
                                     static_cast<size_t>((i * 13) % 97), static_cast<uint64_t>(i)));
    }
    uint64_t expected_bytes = kFileHeaderSize;
    for (const auto& r : records) {
        expected_bytes += EncodedSize(r);
    }

    {
        Recorder::Options opts;
        opts.path = path;
        auto rec = Recorder::Create(opts);
        CHECK(rec != nullptr);
        if (!rec) {
            std::printf("  Create failed: %s\n", Recorder::last_create_error().c_str());
            return;
        }
        bool all_ok = true;
        for (const auto& r : records) {
            all_ok = rec->Append(r) && all_ok;
        }
        CHECK(all_ok);
        CHECK_EQ(rec->count(), 100u);
        CHECK_EQ(rec->bytes_written(), expected_bytes);
        CHECK(rec->error().empty());
        CHECK(rec->Close());
    }

    {
        auto player = Player::Open(path);
        CHECK(player != nullptr);
        if (!player) {
            std::printf("  Open failed: %s\n", Player::last_open_error().c_str());
            return;
        }
        for (size_t i = 0; i < records.size(); ++i) {
            Record got;
            const bool ok = player->Next(&got);
            CHECK(ok);
            if (!ok) {
                break;
            }
            CHECK_RECORD(got, records[i], i);
        }
        Record extra;
        extra.channel = "sentinel";
        extra.seq = 999;
        extra.ts_ns = 999;
        extra.payload = {1, 2, 3};
        CHECK(!player->Next(&extra));
        CHECK(extra.channel.empty());
        CHECK(extra.payload.empty());
        CHECK_EQ(extra.seq, 0u);
        CHECK_EQ(extra.ts_ns, 0u);
        CHECK(player->error().empty());  // 记录边界处结束是正常 EOF
    }
}

// SeekTime：区间中点、精确命中、文件头之前、文件尾之后、EOF 后重定位。
void SeekTimeLookup() {
    const std::string path = TmpPath("rec_test_seek.rec");
    const uint64_t base = 5'000'000'000ull;
    std::vector<Record> records;
    for (int i = 0; i < 100; ++i) {
        records.push_back(MakeRecord("seek", static_cast<uint64_t>(i),
                                     base + static_cast<uint64_t>(i) * 1000, 8,
                                     static_cast<uint64_t>(i)));
    }
    CHECK(WriteRecords(path, records));

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    Record got;

    // 50500 落在 51 号（51000）之前：第一条 >= 目标是 51 号。
    CHECK(player->SeekTime(base + 50'500));
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 51u);

    // 精确命中 37 号。
    CHECK(player->SeekTime(base + 37'000));
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 37u);

    // 比所有时间戳都小 → 0 号。
    CHECK(player->SeekTime(0));
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 0u);

    // 一直读到 EOF。
    size_t count = 1;
    while (player->Next(&got)) {
        ++count;
    }
    CHECK_EQ(count, 100u);
    CHECK(player->error().empty());

    // EOF 之后仍可重新定位。
    CHECK(player->SeekTime(base + 12'345));  // 第一条 >= 的是 13 号（13000）
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 13u);
    CHECK(player->error().empty());

    // 超过最后一条 → 失败且有明确原因。
    CHECK(!player->SeekTime(base + 1'000'000));
    CHECK(!player->error().empty());

    // 失败后可恢复。
    CHECK(player->SeekTime(base));
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 0u);
}

// 过滤：只回放指定通道；空过滤 = 不过滤；SeekTime 也遵守过滤。
void ChannelFilter() {
    const std::string path = TmpPath("rec_test_filter.rec");
    std::vector<Record> records;
    for (int i = 0; i < 20; ++i) {
        records.push_back(MakeRecord((i % 2 == 0) ? "cam" : "lidar", static_cast<uint64_t>(i),
                                     1000 + static_cast<uint64_t>(i) * 10, 16,
                                     static_cast<uint64_t>(i)));
    }
    CHECK(WriteRecords(path, records));

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    Record got;

    player->SetChannelFilter({"lidar"});
    CHECK(player->SeekTime(0));
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 1u);

    // 目标 ts=1020 是 cam 的 2 号；过滤后第一条 >= 1020 的记录是 lidar 的 3 号。
    CHECK(player->SeekTime(1020));
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 3u);

    // 顺序过滤读取。
    CHECK(player->SeekTime(0));
    size_t count = 0;
    bool all_lidar = true;
    while (player->Next(&got)) {
        all_lidar = all_lidar && (got.channel == "lidar");
        ++count;
    }
    CHECK_EQ(count, 10u);
    CHECK(all_lidar);

    player->SetChannelFilter({"cam"});
    CHECK(player->SeekTime(0));
    count = 0;
    bool all_cam = true;
    while (player->Next(&got)) {
        all_cam = all_cam && (got.channel == "cam");
        ++count;
    }
    CHECK_EQ(count, 10u);
    CHECK(all_cam);

    player->SetChannelFilter({"cam", "lidar"});
    CHECK(player->SeekTime(0));
    count = 0;
    while (player->Next(&got)) {
        ++count;
    }
    CHECK_EQ(count, 20u);

    // 空过滤 = 不过滤。
    player->SetChannelFilter({});
    CHECK(player->SeekTime(0));
    count = 0;
    while (player->Next(&got)) {
        ++count;
    }
    CHECK_EQ(count, 20u);

    // 不存在的通道：SeekTime 明确失败。
    player->SetChannelFilter({"mmwave"});
    CHECK(!player->SeekTime(0));
    CHECK(!player->error().empty());

    // 恢复空过滤，错误状态被 SeekTime 清掉。
    player->SetChannelFilter({});
    CHECK(player->SeekTime(0));
    CHECK(player->error().empty());
    CHECK(player->Next(&got));
    CHECK_EQ(got.seq, 0u);
}

// 中间记录载荷翻一位：之前记录全部正确；坏记录返回 false，且不交出数据。
void CorruptionDetected() {
    const std::string path = TmpPath("rec_test_corrupt.rec");
    const size_t kBad = 23;
    std::vector<Record> records;
    for (int i = 0; i < 50; ++i) {
        records.push_back(MakeRecord("corrupt", static_cast<uint64_t>(i),
                                     9000 + static_cast<uint64_t>(i) * 100, 64,
                                     static_cast<uint64_t>(i)));
    }
    CHECK(WriteRecords(path, records));

    std::vector<uint8_t> bytes;
    CHECK(ReadAllBytes(path, &bytes));
    const uint64_t bad_start = RecordOffset(records, kBad);
    const uint64_t payload_at = bad_start + kRecordPrefix + records[kBad].channel.size();
    CHECK(payload_at + 17 < bytes.size());
    if (payload_at + 17 >= bytes.size()) {
        return;
    }
    const size_t flip_at = static_cast<size_t>(payload_at + 17);
    bytes[flip_at] = static_cast<uint8_t>(bytes[flip_at] ^ 0x40u);
    CHECK(WriteAllBytes(path, bytes));

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    for (size_t i = 0; i < kBad; ++i) {
        Record got;
        const bool ok = player->Next(&got);
        CHECK(ok);
        if (!ok) {
            return;
        }
        CHECK_RECORD(got, records[i], i);
    }

    Record got;
    got.channel = "sentinel";
    got.payload = {7, 7, 7};
    CHECK(!player->Next(&got));
    CHECK(got.channel.empty());
    CHECK(got.payload.empty());
    CHECK(!player->error().empty());
    CHECK(player->error().find("CRC") != std::string::npos);
    CHECK(player->error().find(std::to_string(bad_start)) != std::string::npos);

    // 损坏后进入终止状态：再次 Next 不前进、不返回数据。
    CHECK(!player->Next(&got));
    CHECK(got.channel.empty());

    // SeekTime 会从数据区重来，上一次错误不应残留。
    CHECK(player->SeekTime(0));
    CHECK(player->error().empty());
    for (size_t i = 0; i < kBad; ++i) {
        Record again;
        const bool ok = player->Next(&again);
        CHECK(ok);
        if (!ok) {
            return;
        }
        CHECK_RECORD(again, records[i], i);
    }
    CHECK(!player->Next(&got));
    CHECK(player->error().find("CRC") != std::string::npos);

    // 换一种损坏位置：翻 frame_size 的低字节。长度字段在 CRC 覆盖范围内，
    // 且读侧先做长度自洽检查，因此同样在坏记录处失败，前面的记录不受影响。
    player.reset();
    CHECK(WriteRecords(path, records));
    CHECK(ReadAllBytes(path, &bytes));
    if (bad_start >= bytes.size()) {
        CHECK(false);
        return;
    }
    bytes[static_cast<size_t>(bad_start)] =
        static_cast<uint8_t>(bytes[static_cast<size_t>(bad_start)] + 1u);
    CHECK(WriteAllBytes(path, bytes));
    CheckPrefixAndEnd(path, records, kBad, "损坏");
}

// 三种截断：记录体中间、长度字段中间、恰好记录边界（后者必须干净 EOF）。
void TruncationTolerated() {
    const std::string path = TmpPath("rec_test_trunc.rec");
    const size_t kSplit = 10;
    std::vector<Record> records;
    for (int i = 0; i < 20; ++i) {
        records.push_back(MakeRecord("trunc", static_cast<uint64_t>(i),
                                     7000 + static_cast<uint64_t>(i) * 33, 32,
                                     static_cast<uint64_t>(i)));
    }
    const uint64_t boundary = RecordOffset(records, kSplit);

    CHECK(WriteRecords(path, records));
    CHECK(TruncateTo(path, boundary + 4 + 12));  // 记录体中间
    CheckPrefixAndEnd(path, records, kSplit, "截断");

    CHECK(WriteRecords(path, records));  // 重写完整文件
    CHECK(TruncateTo(path, boundary));   // 恰好记录边界
    CheckPrefixAndEnd(path, records, kSplit, nullptr);

    CHECK(WriteRecords(path, records));
    CHECK(TruncateTo(path, boundary + 2));  // 4 字节长度字段中间
    CheckPrefixAndEnd(path, records, kSplit, "截断");
}

// 打开错误文件：随机内容、版本不支持、空文件、空路径、不存在、坏目录。
void BadFileRejected() {
    // 随机文件（首字节确保不是 'K'）。
    const std::string junk_path = TmpPath("rec_test_badmagic.bin");
    std::vector<uint8_t> junk(256);
    uint32_t lcg = 0x12345678u;
    for (uint8_t& b : junk) {
        lcg = lcg * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(lcg >> 24);
    }
    junk[0] = 'N';
    junk[1] = 'O';
    CHECK(WriteAllBytes(junk_path, junk));
    {
        auto player = Player::Open(junk_path);
        CHECK(player == nullptr);
        CHECK(!Player::last_open_error().empty());
        CHECK(Player::last_open_error().find("魔数") != std::string::npos);
    }

    // 魔数正确但版本不支持。
    const std::string version_path = TmpPath("rec_test_version.rec");
    std::vector<uint8_t> version_bytes(kFileHeaderSize, 0);
    std::memcpy(version_bytes.data(), kMagic, sizeof kMagic);
    version_bytes[8] = 2;  // 小端 version = 2
    CHECK(WriteAllBytes(version_path, version_bytes));
    {
        auto player = Player::Open(version_path);
        CHECK(player == nullptr);
        CHECK(Player::last_open_error().find("版本") != std::string::npos);
    }

    // 0 字节文件。
    const std::string empty_path = TmpPath("rec_test_empty.bin");
    const std::vector<uint8_t> empty;
    CHECK(WriteAllBytes(empty_path, empty));
    {
        auto player = Player::Open(empty_path);
        CHECK(player == nullptr);
        CHECK(Player::last_open_error().find("为空") != std::string::npos);
    }

    CHECK(Player::Open("") == nullptr);
    CHECK(!Player::last_open_error().empty());
    CHECK(Player::Open(TmpPath("rec_test_does_not_exist.rec")) == nullptr);
    CHECK(Player::last_open_error().find("无法打开") != std::string::npos);

    {
        Recorder::Options opts;
        CHECK(Recorder::Create(opts) == nullptr);
        CHECK(!Recorder::last_create_error().empty());
    }
    {
        Recorder::Options opts;
        opts.path = TmpPath("rec_test_no_such_dir/rec_test_x.rec");
        CHECK(Recorder::Create(opts) == nullptr);
        CHECK(Recorder::last_create_error().find("无法创建") != std::string::npos);
    }

    // 合法但没有记录的录制：Open 成功，Next 是干净 EOF。
    const std::string valid_empty_path = TmpPath("rec_test_empty.rec");
    CHECK(WriteRecords(valid_empty_path, std::vector<Record>()));
    {
        auto player = Player::Open(valid_empty_path);
        CHECK(player != nullptr);
        if (!player) {
            return;
        }
        Record got;
        got.channel = "x";
        CHECK(!player->Next(&got));
        CHECK(player->error().empty());
        CHECK(!player->SeekTime(0));
        CHECK(!player->error().empty());
    }
}

// max_bytes、关闭后追加、空通道/空载荷。
void LimitsAndLifecycle() {
    const std::string path = TmpPath("rec_test_limits.rec");
    const Record big = MakeRecord("limits", 1, 100, 20, 1);
    const Record small = MakeRecord("limits", 2, 200, 0, 2);
    const uint64_t big_bytes = EncodedSize(big);
    const uint64_t small_bytes = EncodedSize(small);
    const uint64_t cap = kFileHeaderSize + 2 * big_bytes + small_bytes;

    {
        Recorder::Options tiny;
        tiny.path = path;
        tiny.max_bytes = kFileHeaderSize - 1;  // 连文件头都放不下
        CHECK(Recorder::Create(tiny) == nullptr);
        CHECK(Recorder::last_create_error().find("max_bytes") != std::string::npos);
    }

    Recorder::Options opts;
    opts.path = path;
    opts.max_bytes = static_cast<size_t>(cap);
    auto rec = Recorder::Create(opts);
    CHECK(rec != nullptr);
    if (!rec) {
        std::printf("  Create failed: %s\n", Recorder::last_create_error().c_str());
        return;
    }
    CHECK(rec->Append(big));
    CHECK(rec->Append(big));
    CHECK(!rec->Append(big));  // 剩余空间不够第三条 big
    CHECK(rec->error().find("max_bytes") != std::string::npos);
    CHECK_EQ(rec->count(), 2u);
    CHECK_EQ(rec->bytes_written(), kFileHeaderSize + 2 * big_bytes);
    CHECK(rec->Append(small));  // 恰好用满剩余空间
    CHECK(rec->error().empty());
    CHECK_EQ(rec->count(), 3u);
    CHECK_EQ(rec->bytes_written(), cap);
    CHECK(!rec->Append(small));
    CHECK(rec->Close());
    CHECK(!rec->Append(small));  // 关闭后追加
    CHECK(rec->error().find("已关闭") != std::string::npos);
    CHECK_EQ(rec->count(), 3u);
    CHECK_EQ(rec->bytes_written(), cap);

    {
        auto player = Player::Open(path);
        CHECK(player != nullptr);
        if (!player) {
            return;
        }
        const Record expected[3] = {big, big, small};
        for (size_t i = 0; i < 3; ++i) {
            Record got;
            const bool ok = player->Next(&got);
            CHECK(ok);
            if (!ok) {
                return;
            }
            CHECK_RECORD(got, expected[i], i);
        }
        Record extra;
        CHECK(!player->Next(&extra));
        CHECK(player->error().empty());
    }

    // 空通道名 + 空载荷：两个 0 长度字段仍要被 CRC 正确覆盖。
    {
        Recorder::Options edge;
        edge.path = path;
        auto edge_rec = Recorder::Create(edge);
        CHECK(edge_rec != nullptr);
        if (!edge_rec) {
            return;
        }
        Record a;
        a.seq = 11;
        a.ts_ns = 111;
        Record b;
        b.seq = 12;
        b.ts_ns = 222;
        b.payload = {0xAB};
        CHECK(edge_rec->Append(a));
        CHECK(edge_rec->Append(b));
        CHECK(edge_rec->Close());
    }
    {
        auto player = Player::Open(path);
        CHECK(player != nullptr);
        if (!player) {
            return;
        }
        Record got;
        CHECK(player->Next(&got));
        CHECK(got.channel.empty());
        CHECK_EQ(got.seq, 11u);
        CHECK_EQ(got.ts_ns, 111u);
        CHECK(got.payload.empty());
        CHECK(player->Next(&got));
        CHECK(got.channel.empty());
        CHECK_EQ(got.seq, 12u);
        CHECK(got.payload == std::vector<uint8_t>{0xAB});
        CHECK(!player->Next(&got));
    }
}

void FsyncPerRecord() {
    const std::string path = TmpPath("rec_test_fsync.rec");
    std::vector<Record> records;
    for (int i = 0; i < 5; ++i) {
        records.push_back(MakeRecord("fsync", static_cast<uint64_t>(i),
                                     1000 + static_cast<uint64_t>(i) * 7, 64,
                                     static_cast<uint64_t>(i)));
    }
    CHECK(WriteRecords(path, records, /*fsync=*/true));

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    for (size_t i = 0; i < records.size(); ++i) {
        Record got;
        const bool ok = player->Next(&got);
        CHECK(ok);
        if (!ok) {
            return;
        }
        CHECK_RECORD(got, records[i], i);
    }
    Record extra;
    CHECK(!player->Next(&extra));
    CHECK(player->error().empty());
}

// 1 MB 大帧：验证读缓冲按 frame_size 扩容、CRC 覆盖整帧。
void LargeFrames() {
    const std::string path = TmpPath("rec_test_1mb.rec");
    const size_t kPayload = 1024 * 1024;
    const uint64_t base = 1'700'000'000ull;
    std::vector<Record> records;
    for (int i = 0; i < 4; ++i) {
        records.push_back(MakeRecord("lidar.front", static_cast<uint64_t>(42 + i),
                                     base + static_cast<uint64_t>(i) * 100000, kPayload,
                                     static_cast<uint64_t>(100 + i)));
    }

    Recorder::Options opts;
    opts.path = path;
    auto rec = Recorder::Create(opts);
    CHECK(rec != nullptr);
    if (!rec) {
        return;
    }
    const auto write_begin = Clock::now();
    bool all_ok = true;
    for (const auto& r : records) {
        all_ok = rec->Append(r) && all_ok;
    }
    const auto write_end = Clock::now();
    const uint64_t file_bytes = rec->bytes_written();
    CHECK(all_ok);
    CHECK(rec->Close());

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }
    for (size_t i = 0; i < records.size(); ++i) {
        Record got;
        const bool ok = player->Next(&got);
        CHECK(ok);
        if (!ok) {
            return;
        }
        CHECK_RECORD(got, records[i], i);
    }
    Record extra;
    CHECK(!player->Next(&extra));
    CHECK(player->error().empty());

    const double seconds = std::max(Seconds(write_begin, write_end), 1e-9);
    const double payload_mb =
        static_cast<double>(kPayload) * static_cast<double>(records.size()) / (1024.0 * 1024.0);
    std::printf("  1 MiB x %zu: file %.2f MiB, Append %.1f MB/s (payload)\n", records.size(),
                static_cast<double>(file_bytes) / (1024.0 * 1024.0), payload_mb / seconds);
}

// 10000 × 1 KB：写回读并校验，打印写入/读取吞吐。
void Throughput10000() {
    const std::string path = TmpPath("rec_test_large.rec");
    const size_t kCount = 10000;
    const size_t kPayload = 1024;
    const uint64_t base = 2'000'000'000ull;

    std::vector<uint8_t> pattern(kPayload);
    for (size_t i = 0; i < kPayload; ++i) {
        pattern[i] = static_cast<uint8_t>((i * 37 + 11) & 0xFFu);
    }

    Recorder::Options opts;
    opts.path = path;
    auto rec = Recorder::Create(opts);
    CHECK(rec != nullptr);
    if (!rec) {
        return;
    }

    Record r;
    r.channel = "perf";
    r.payload = pattern;
    bool write_ok = true;
    const auto write_begin = Clock::now();
    for (size_t i = 0; i < kCount; ++i) {
        r.seq = static_cast<uint64_t>(i);
        r.ts_ns = base + static_cast<uint64_t>(i) * 1000;
        write_ok = rec->Append(r) && write_ok;
    }
    const auto write_end = Clock::now();
    const uint64_t file_bytes = rec->bytes_written();
    CHECK(write_ok);
    CHECK_EQ(rec->count(), kCount);
    CHECK(rec->Close());

    auto player = Player::Open(path);
    CHECK(player != nullptr);
    if (!player) {
        return;
    }

    // 计时遍历：Next 内部包含解帧、CRC、channel/payload 拷贝。
    Record got;
    size_t read_count = 0;
    bool fields_ok = true;
    const auto read_begin = Clock::now();
    while (player->Next(&got)) {
        fields_ok = fields_ok && (got.seq == static_cast<uint64_t>(read_count)) &&
                    (got.ts_ns == base + static_cast<uint64_t>(read_count) * 1000) &&
                    (got.payload.size() == kPayload);
        ++read_count;
    }
    const auto read_end = Clock::now();
    CHECK_EQ(read_count, kCount);
    CHECK(fields_ok);
    CHECK(player->error().empty());

    // 第二遍做逐字节校验（不计时）。
    CHECK(player->SeekTime(0));
    size_t verified = 0;
    bool payload_ok = true;
    while (player->Next(&got)) {
        payload_ok = payload_ok && (got.payload == pattern);
        ++verified;
    }
    CHECK_EQ(verified, kCount);
    CHECK(payload_ok);

    const double payload_mb =
        static_cast<double>(kPayload) * static_cast<double>(kCount) / (1024.0 * 1024.0);
    const double file_mb = static_cast<double>(file_bytes) / (1024.0 * 1024.0);
    const double write_seconds = std::max(Seconds(write_begin, write_end), 1e-9);
    const double read_seconds = std::max(Seconds(read_begin, read_end), 1e-9);
    std::printf("  %zu x %zu B: file %.2f MiB\n", kCount, kPayload, file_mb);
    std::printf("  write %.1f MB/s (payload) / %.1f MB/s (file), Append only\n",
                payload_mb / write_seconds, file_mb / write_seconds);
    std::printf("  read  %.1f MB/s (payload) / %.1f MB/s (file), Next incl. CRC+copy\n",
                payload_mb / read_seconds, file_mb / read_seconds);
}

}  // namespace

int main(int argc, char** argv) {
    // 临时文件放到可执行文件所在目录（构建命令下即 build\rec\），不污染仓库根。
    if (argc > 0 && argv[0] != nullptr) {
        const std::filesystem::path exe_path(argv[0]);
        if (exe_path.has_parent_path()) {
            g_tmp_dir = exe_path.parent_path();
        } else {
            g_tmp_dir = ".";
        }
    }
    std::error_code ec;
    std::filesystem::create_directories(g_tmp_dir, ec);
    CleanupTempFiles();
    std::printf("tmp dir: %s\n", g_tmp_dir.string().c_str());

    struct Case {
        const char* name;
        void (*fn)();
    };
    const Case cases[] = {
        {"HeaderAndFraming", HeaderAndFraming},     {"RoundTrip100", RoundTrip100},
        {"SeekTimeLookup", SeekTimeLookup},         {"ChannelFilter", ChannelFilter},
        {"CorruptionDetected", CorruptionDetected}, {"TruncationTolerated", TruncationTolerated},
        {"BadFileRejected", BadFileRejected},       {"LimitsAndLifecycle", LimitsAndLifecycle},
        {"FsyncPerRecord", FsyncPerRecord},         {"LargeFrames", LargeFrames},
        {"Throughput10000", Throughput10000},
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

    CleanupTempFiles();
    std::printf("\n%d/%zu passed, %d failure(s)\n", passed, sizeof(cases) / sizeof(cases[0]),
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
