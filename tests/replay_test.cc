// Keel 录制回放的验收测试：定时回放（Player 的 replay 模式）。
//
// 覆盖 docs/43-replay.md 的七条要求：
//   1. 两个通道交错录制 200 帧 -> 回放：帧数/顺序/载荷逐字节一致
//   2. preserve_timing=true 的总耗时 ≈ 录制时长（±10%）
//   3. preserve_timing=false 明显更快
//   4. speed=2.0 的耗时约为一半
//   5. 时间戳重基：第一帧 target_ns ≈ 首次 Next 的 now_ns；rebase=false 时
//      target 留在录制时钟域
//   6. 损坏/截断的录制 -> Open 失败并给出偏移（不是回放到一半才报错）
//   7. 端到端：按 robot_app 的三条链路（scan/objects/cmd，同名/data_id/布局/
//      频率）录制 -> 回放 -> e2e::Checker 统计。整份回放的 kLost 必须为 0；
//      从中间跳转回放时，第一个跳变帧产生 1 个 kLost（预期语义，见文档），
//      把 Checker 的 initial_seq 对齐到第一条 Item.seq 后为 0。
//
// 测试不借用 recorder.h 的 detail 常量；格式偏移按文件格式规格独立重写。
// 临时文件落在可执行文件所在目录（构建目录下），main 开始/结束各清理一次。

#include "keel/e2e.h"
#include "keel/recorder.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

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

// ------------------------------------------------------------ 格式规格（独立副本）

constexpr size_t kFileHeaderSize = 12;
constexpr size_t kFixedBodySize = 24;  // channel_len + payload_len + seq + ts
constexpr size_t kRecordOverhead = 4 + kFixedBodySize + 4;
constexpr uint64_t kMs = 1000ull * 1000ull;

std::filesystem::path g_tmp_dir = "build/replay";

const char* const kTmpNames[] = {
    "replay_200.rec",   "replay_timed.rec", "replay_corrupt.rec",
    "replay_trunc.rec", "replay_empty.rec", "replay_robot.rec",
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

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

void SleepUntil(uint64_t target_ns) {
    std::this_thread::sleep_until(Clock::time_point(std::chrono::nanoseconds(target_ns)));
}

uint64_t EncodedSize(const Record& r) {
    return static_cast<uint64_t>(kRecordOverhead + r.channel.size() + r.payload.size());
}

uint64_t RecordOffset(const std::vector<Record>& records, size_t index) {
    uint64_t offset = kFileHeaderSize;
    for (size_t i = 0; i < index && i < records.size(); ++i) {
        offset += EncodedSize(records[i]);
    }
    return offset;
}

Record MakeRecord(const std::string& channel, uint64_t seq, uint64_t ts_ns, size_t payload_len,
                  uint64_t seed) {
    Record r;
    r.channel = channel;
    r.seq = seq;
    r.ts_ns = ts_ns;
    r.payload.resize(payload_len);
    for (size_t i = 0; i < payload_len; ++i) {
        const uint64_t v = static_cast<uint64_t>(i) * 31 + seed * 7 + 11;
        r.payload[i] = static_cast<uint8_t>(v & 0xFFu);
    }
    return r;
}

bool WriteRecords(const std::string& path, const std::vector<Record>& records) {
    Recorder::Options opts;
    opts.path = path;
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

// ------------------------------------------------------------ 回放驱动

/// 与实现同口径的倍速缩放：speed==1 走整数，否则 long double 截断。
uint64_t ScaleNs(uint64_t rel_ns, double speed) {
    if (speed == 1.0) {
        return rel_ns;
    }
    const long double scaled = static_cast<long double>(rel_ns) / static_cast<long double>(speed);
    return static_cast<uint64_t>(scaled);
}

struct ReplayRun {
    bool opened = false;
    bool ok = true;
    std::string error;
    std::string failure;
    size_t delivered = 0;
    size_t total_frames = 0;
    size_t played_frames = 0;
    uint64_t first_now = 0;
    uint64_t first_target = 0;
    uint64_t last_target = 0;
    double wall_seconds = 0.0;
};

/// 按 Player 的契约跑完一次回放：到期才发布，未到期就睡到 target_ns。
/// expected 是完整录制（含所有通道）的文件顺序；逐帧比对 channel/seq/载荷/
/// record_ts/target。
ReplayRun RunReplay(const std::string& path, const Player::Config& config,
                    const std::vector<Record>& expected, uint64_t base_ts) {
    ReplayRun run;
    std::string open_error;
    auto player = Player::Open(path, config, &open_error);
    if (!player) {
        run.opened = false;
        run.ok = false;
        run.error = open_error;
        return run;
    }
    run.opened = true;

    size_t index = 0;
    bool have_first = false;
    const auto begin = Clock::now();
    for (;;) {
        const uint64_t now = NowNs();
        Player::Item item;
        if (player->Next(item, now)) {
            if (!have_first) {
                have_first = true;
                run.first_now = now;
                run.first_target = item.target_ns;
            }
            if (index >= expected.size()) {
                run.ok = false;
                run.failure = "回放交出的帧数多于录制";
                break;
            }
            const Record& want = expected[index];
            const uint64_t want_rel = want.ts_ns - base_ts;
            const uint64_t want_target = (config.rebase_timestamps ? run.first_target : base_ts) +
                                         ScaleNs(want_rel, config.speed);
            bool same = item.channel == want.channel && item.seq == want.seq &&
                        item.len == want.payload.size() && item.record_ts_ns == want_rel &&
                        item.target_ns == want_target;
            if (same && item.len != 0) {
                same = std::memcmp(item.data, want.payload.data(), item.len) == 0;
            }
            if (!same) {
                run.ok = false;
                run.failure = "第 " + std::to_string(index) + " 帧不一致（channel " + item.channel +
                              " seq " + std::to_string(item.seq) + " len " +
                              std::to_string(item.len) + " rel " +
                              std::to_string(item.record_ts_ns) + " target " +
                              std::to_string(item.target_ns) + " 期望 target " +
                              std::to_string(want_target) + "）";
                break;
            }
            run.last_target = item.target_ns;
            ++index;
            ++run.delivered;
            continue;
        }
        if (player->finished()) {
            break;
        }
        if (!player->error().empty()) {
            run.ok = false;
            run.failure = player->error();
            break;
        }
        if (item.target_ns <= now) {
            run.ok = false;
            run.failure = "Next 返回 false 但 target_ns <= now（会忙等）";
            break;
        }
        SleepUntil(item.target_ns);
    }
    run.wall_seconds = std::chrono::duration<double>(Clock::now() - begin).count();
    if (run.ok && index != expected.size()) {
        run.ok = false;
        run.failure =
            "回放帧数 " + std::to_string(index) + " != 录制 " + std::to_string(expected.size());
    }
    run.total_frames = player->total_frames();
    run.played_frames = player->played_frames();
    return run;
}

// ------------------------------------------------------------ 录制素材

/// 200 帧、两个通道（10 ms / 20 ms），按时间戳交错成文件顺序。
std::vector<Record> MakeTwoChannel200(uint64_t base) {
    std::vector<Record> cam;
    std::vector<Record> lidar;
    cam.reserve(100);
    lidar.reserve(100);
    for (int i = 0; i < 100; ++i) {
        cam.push_back(MakeRecord("camera.front", static_cast<uint64_t>(i),
                                 base + static_cast<uint64_t>(i) * 10 * kMs, 24,
                                 static_cast<uint64_t>(i)));
        lidar.push_back(MakeRecord("lidar.top", 1000 + static_cast<uint64_t>(i),
                                   base + static_cast<uint64_t>(i) * 20 * kMs, 48,
                                   static_cast<uint64_t>(100 + i)));
    }
    std::vector<Record> merged;
    merged.reserve(200);
    size_t c = 0;
    size_t l = 0;
    while (c < cam.size() || l < lidar.size()) {
        const bool take_cam =
            l >= lidar.size() || (c < cam.size() && cam[c].ts_ns <= lidar[l].ts_ns);
        merged.push_back(take_cam ? cam[c++] : lidar[l++]);
    }
    return merged;
}

/// 60 帧、跨度 390 ms：fast 通道 10 ms（40 帧），slow 通道 20 ms（20 帧）。
std::vector<Record> MakeTimedShort(uint64_t base) {
    std::vector<Record> fast;
    std::vector<Record> slow;
    for (int i = 0; i < 40; ++i) {
        fast.push_back(MakeRecord("fast", static_cast<uint64_t>(i),
                                  base + static_cast<uint64_t>(i) * 10 * kMs, 16,
                                  static_cast<uint64_t>(i)));
    }
    for (int i = 0; i < 20; ++i) {
        slow.push_back(MakeRecord("slow", 500 + static_cast<uint64_t>(i),
                                  base + static_cast<uint64_t>(i) * 20 * kMs, 32,
                                  static_cast<uint64_t>(200 + i)));
    }
    std::vector<Record> merged;
    merged.reserve(fast.size() + slow.size());
    size_t f = 0;
    size_t s = 0;
    while (f < fast.size() || s < slow.size()) {
        const bool take_fast =
            s >= slow.size() || (f < fast.size() && fast[f].ts_ns <= slow[s].ts_ns);
        merged.push_back(take_fast ? fast[f++] : slow[s++]);
    }
    std::sort(merged.begin(), merged.end(),
              [](const Record& a, const Record& b) { return a.ts_ns < b.ts_ns; });
    return merged;
}

// ------------------------------------------------------------ 用例

// 200 帧 x 2 通道：帧数、文件顺序、载荷逐字节一致；未到期时 false 的契约。
void Replay200PreservesFrames() {
    const std::string path = TmpPath("replay_200.rec");
    const uint64_t base = 7'000'000'000ull;
    const std::vector<Record> records = MakeTwoChannel200(base);
    CHECK_EQ(records.size(), 200u);
    if (!WriteRecords(path, records)) {
        CHECK(false);
        return;
    }

    Player::Config fast;
    fast.preserve_timing = false;
    const ReplayRun run = RunReplay(path, fast, records, base);
    CHECK(run.opened);
    CHECK(run.ok);
    if (!run.ok) {
        std::printf("  replay failure: %s\n", run.failure.c_str());
    }
    CHECK_EQ(run.delivered, 200u);
    CHECK_EQ(run.total_frames, 200u);
    CHECK_EQ(run.played_frames, 200u);
    CHECK_EQ(run.first_target, run.first_now);
    CHECK(run.first_target != 0);

    // 空录制/未到期契约：固定 now 调 Next，先交出所有 target==now 的帧（t=0
    // 的两条），然后返回 false 并给出下一帧的 target/record_ts。
    Player::Config timed;
    timed.preserve_timing = true;
    std::string open_error;
    auto player = Player::Open(path, timed, &open_error);
    CHECK(player.has_value());
    if (!player) {
        std::printf("  Open failed: %s\n", open_error.c_str());
        return;
    }
    const uint64_t now = NowNs();
    size_t due = 0;
    for (;;) {
        Player::Item item;
        const bool ok = player->Next(item, now);
        if (ok) {
            CHECK(item.target_ns <= now);
            ++due;
            continue;
        }
        CHECK(!player->finished());
        CHECK(player->error().empty());
        CHECK_EQ(due, 2u);  // 两个通道在 t=0 各一条
        CHECK_EQ(item.record_ts_ns, 10ull * kMs);
        CHECK_EQ(item.target_ns, now + 10ull * kMs);
        CHECK(item.channel.empty());
        CHECK(item.data == nullptr);
        CHECK_EQ(item.len, 0u);
        break;
    }
    CHECK_EQ(player->played_frames(), due);
    CHECK_EQ(player->total_frames(), 200u);
}

// preserve_timing=true：总耗时落在录制时长的 ±10% 内。
void TimedReplayMatchesDuration() {
    const std::string path = TmpPath("replay_timed.rec");
    const uint64_t base = 11'000'000'000ull;
    const std::vector<Record> records = MakeTimedShort(base);
    CHECK_EQ(records.size(), 60u);
    if (!WriteRecords(path, records)) {
        CHECK(false);
        return;
    }
    const double recorded_seconds =
        static_cast<double>(records.back().ts_ns - base) / 1e9;  // 390 ms

    Player::Config config;
    config.preserve_timing = true;
    const ReplayRun run = RunReplay(path, config, records, base);
    CHECK(run.ok);
    if (!run.ok) {
        std::printf("  replay failure: %s\n", run.failure.c_str());
    }
    CHECK_EQ(run.delivered, 60u);
    const double ratio = run.wall_seconds / recorded_seconds;
    std::printf("  timed replay: %.3f s vs recorded %.3f s (ratio %.3f)\n", run.wall_seconds,
                recorded_seconds, ratio);
    CHECK(ratio >= 0.90);
    CHECK(ratio <= 1.10);
}

// preserve_timing=false：尽快灌完，远快于录制时长。
void FastReplayIsFaster() {
    const std::string path = TmpPath("replay_timed.rec");
    const uint64_t base = 11'000'000'000ull;
    const std::vector<Record> records = MakeTimedShort(base);
    CHECK(WriteRecords(path, records));

    Player::Config config;
    config.preserve_timing = false;
    const ReplayRun run = RunReplay(path, config, records, base);
    CHECK(run.ok);
    CHECK_EQ(run.delivered, 60u);
    std::printf("  no-timing replay: %.6f s (recorded 0.390 s)\n", run.wall_seconds);
    CHECK(run.wall_seconds < 0.10);  // 录制 0.39 s 的 1/4 以下
}

// speed=2.0：耗时约为一半（与同一文件的实时回放比）。
void DoubleSpeedHalvesDuration() {
    const std::string path = TmpPath("replay_timed.rec");
    const uint64_t base = 11'000'000'000ull;
    const std::vector<Record> records = MakeTimedShort(base);
    CHECK(WriteRecords(path, records));

    Player::Config normal;
    normal.preserve_timing = true;
    const ReplayRun base_run = RunReplay(path, normal, records, base);
    CHECK(base_run.ok);

    Player::Config doubled;
    doubled.preserve_timing = true;
    doubled.speed = 2.0;
    const ReplayRun run = RunReplay(path, doubled, records, base);
    CHECK(run.ok);
    const double ratio = run.wall_seconds / base_run.wall_seconds;
    std::printf("  speed=2: %.3f s vs speed=1 %.3f s (ratio %.3f)\n", run.wall_seconds,
                base_run.wall_seconds, ratio);
    CHECK(ratio >= 0.45);
    CHECK(ratio <= 0.60);
}

// 重基：rebase=true 时第一帧 target == 首次 now；rebase=false 时 target 留在
// 录制时钟域（base + 相对时间）。record_ts_ns 始终是录制内相对时间。
void TimestampRebase() {
    const std::string path = TmpPath("replay_200.rec");
    const uint64_t base = 7'000'000'000ull;
    const std::vector<Record> records = MakeTwoChannel200(base);
    CHECK(WriteRecords(path, records));

    Player::Config rebased;
    rebased.preserve_timing = false;
    auto player = Player::Open(path, rebased, nullptr);
    CHECK(player.has_value());
    if (!player) {
        return;
    }
    CHECK_EQ(player->base_ts_ns(), base);
    CHECK_EQ(player->end_ts_ns(), records.back().ts_ns);
    CHECK_EQ(player->duration_ns(), records.back().ts_ns - base);
    const uint64_t now = NowNs();
    Player::Item first;
    CHECK(player->Next(first, now));
    CHECK_EQ(first.record_ts_ns, 0u);
    CHECK_EQ(first.target_ns, now);
    Player::Item second;
    CHECK(player->Next(second, now));
    CHECK_EQ(second.record_ts_ns, records[1].ts_ns - base);
    CHECK_EQ(second.target_ns, now + records[1].ts_ns - base);

    Player::Config absolute;
    absolute.preserve_timing = false;
    absolute.rebase_timestamps = false;
    auto raw_player = Player::Open(path, absolute, nullptr);
    CHECK(raw_player.has_value());
    if (!raw_player) {
        return;
    }
    Player::Item raw_first;
    CHECK(raw_player->Next(raw_first, now));
    CHECK_EQ(raw_first.record_ts_ns, 0u);
    CHECK_EQ(raw_first.target_ns, base);
    Player::Item raw_second;
    CHECK(raw_player->Next(raw_second, now));
    CHECK_EQ(raw_second.target_ns, records[1].ts_ns);
    CHECK(raw_second.target_ns >= base);
}

// 损坏/截断：Open 阶段就失败，错误信息带记录偏移；不合法 speed 也被拒。
void CorruptFileRejected() {
    const std::string path = TmpPath("replay_corrupt.rec");
    const uint64_t base = 3'000'000'000ull;
    std::vector<Record> records;
    for (int i = 0; i < 30; ++i) {
        records.push_back(MakeRecord("cam", static_cast<uint64_t>(i),
                                     base + static_cast<uint64_t>(i) * 1 * kMs, 64,
                                     static_cast<uint64_t>(i)));
    }
    CHECK(WriteRecords(path, records));

    std::vector<uint8_t> bytes;
    CHECK(ReadAllBytes(path, &bytes));
    const size_t bad_index = 17;
    const uint64_t bad_start = RecordOffset(records, bad_index);
    const uint64_t payload_at = bad_start + 4 + kFixedBodySize + records[bad_index].channel.size();
    CHECK(payload_at + 9 < bytes.size());
    if (payload_at + 9 >= bytes.size()) {
        return;
    }
    bytes[static_cast<size_t>(payload_at + 9)] ^= 0x20u;
    CHECK(WriteAllBytes(path, bytes));

    Player::Config config;
    std::string error;
    auto player = Player::Open(path, config, &error);
    CHECK(!player.has_value());
    CHECK(!error.empty());
    std::printf("  corrupt Open error: %s\n", error.c_str());
    CHECK(error.find("偏移 " + std::to_string(bad_start)) != std::string::npos);
    CHECK(error.find("CRC") != std::string::npos);
    CHECK(!Player::last_open_error().empty());
    CHECK(Player::last_open_error() == error);

    // 截断到长度字段中间：同样是 Open 失败，带偏移与"截断"。
    const std::string trunc_path = TmpPath("replay_trunc.rec");
    CHECK(WriteRecords(trunc_path, records));
    const uint64_t cut = RecordOffset(records, 10) + 2;
    CHECK(TruncateTo(trunc_path, cut));
    error.clear();
    auto truncated = Player::Open(trunc_path, config, &error);
    CHECK(!truncated.has_value());
    CHECK(error.find("偏移 " + std::to_string(cut - 2)) != std::string::npos);
    CHECK(error.find("截断") != std::string::npos);

    // 配置非法、路径不存在。
    Player::Config bad_speed;
    bad_speed.speed = 0.0;
    error.clear();
    CHECK(!Player::Open(path, bad_speed, &error).has_value());
    CHECK(error.find("speed") != std::string::npos);

    error.clear();
    const std::string missing = TmpPath("replay_does_not_exist.rec");
    CHECK(!Player::Open(missing, config, &error).has_value());
    CHECK(error.find("无法打开") != std::string::npos);

    // 空录制是合法的：total=0、finished、Next 立即 false。
    const std::string empty_path = TmpPath("replay_empty.rec");
    CHECK(WriteRecords(empty_path, std::vector<Record>()));
    error = "sentinel";
    auto empty = Player::Open(empty_path, config, &error);
    CHECK(empty.has_value());
    CHECK(error.empty());
    if (!empty) {
        return;
    }
    CHECK(empty->finished());
    CHECK_EQ(empty->total_frames(), 0u);
    Player::Item item;
    CHECK(!empty->Next(item, NowNs()));
    CHECK(empty->error().empty());
    CHECK_EQ(item.target_ns, 0u);
}

// ------------------------------------------------------------ 端到端（robot_app 同构）

// 下面三个结构与 examples/robot_app.cc 的 ScanFrame/ObjectsFrame/CmdFrame
// 逐字节一致；通道名与 E2E data_id 也照抄。robot_app 本身没有录制钩子，
// 所以这里复刻它的生产者行为（100 Hz / 50 Hz / 100 Hz + 每帧 Seal），
// 不在示例里塞锁或额外线程。
struct ScanFrame {
    uint64_t stamp_ns = 0;
    uint64_t frame_id = 0;
    uint32_t points = 0;
    float energy = 0.0f;
};
static_assert(sizeof(ScanFrame) == 24, "必须与 robot_app 的 ScanFrame 一致");

struct ObjectsFrame {
    uint64_t stamp_ns = 0;
    uint64_t scan_frame_id = 0;
    uint32_t count = 0;
    float nearest_range = 0.0f;
};
static_assert(sizeof(ObjectsFrame) == 24, "必须与 robot_app 的 ObjectsFrame 一致");

struct CmdFrame {
    uint64_t stamp_ns = 0;
    double gain = 0.0;
    double command = 0.0;
    uint64_t param_version = 0;
};
static_assert(sizeof(CmdFrame) == 32, "必须与 robot_app 的 CmdFrame 一致");

constexpr uint16_t kScanDataId = 0x0101;
constexpr uint16_t kObjectsDataId = 0x0102;
constexpr uint16_t kCmdDataId = 0x0103;
constexpr const char* kScanChannel = "keel.example.robot.scan";
constexpr const char* kObjectsChannel = "keel.example.robot.objects";
constexpr const char* kCmdChannel = "keel.example.robot.cmd";
constexpr size_t kScanFrameBytes = keel::e2e::kHeaderSize + sizeof(ScanFrame);
constexpr size_t kObjectsFrameBytes = keel::e2e::kHeaderSize + sizeof(ObjectsFrame);
constexpr size_t kCmdFrameBytes = keel::e2e::kHeaderSize + sizeof(CmdFrame);

struct E2eCounts {
    uint64_t ok = 0;
    uint64_t lost = 0;
    uint64_t duplicate = 0;
    uint64_t bad_crc = 0;
    uint64_t bad_data_id = 0;
    uint64_t reordered = 0;
    uint64_t truncated = 0;
    uint64_t size_mismatch = 0;

    void Add(keel::e2e::Verdict verdict) {
        switch (verdict) {
            case keel::e2e::Verdict::kOk:
                ++ok;
                break;
            case keel::e2e::Verdict::kLost:
                ++lost;
                break;
            case keel::e2e::Verdict::kDuplicate:
                ++duplicate;
                break;
            case keel::e2e::Verdict::kBadCrc:
                ++bad_crc;
                break;
            case keel::e2e::Verdict::kBadDataId:
                ++bad_data_id;
                break;
            case keel::e2e::Verdict::kReordered:
                ++reordered;
                break;
            case keel::e2e::Verdict::kTruncated:
                ++truncated;
                break;
        }
    }

    uint64_t rejected() const { return bad_crc + bad_data_id + reordered + truncated; }

    bool clean() const {
        return lost == 0 && duplicate == 0 && rejected() == 0 && size_mismatch == 0;
    }
};

/// 造一份 3 秒的 robot_app 同构录制：scan 100 Hz、objects 50 Hz、cmd 100 Hz，
/// 每帧都是 e2e::Seal 之后的字节（与通道里流动的字节相同）。
std::vector<Record> MakeRobotAppRecording(uint64_t base) {
    std::vector<Record> records;
    records.reserve(750);
    for (uint64_t tick = 0; tick < 300; ++tick) {
        const uint64_t ts = base + tick * 10 * kMs;

        ScanFrame scan;
        scan.stamp_ns = ts;
        scan.frame_id = tick;
        scan.points = 64u + static_cast<uint32_t>(tick % 64);
        scan.energy = 0.4f + 0.6f * static_cast<float>(tick % 7) / 7.0f;
        uint8_t scan_bytes[kScanFrameBytes];
        const size_t scan_len = keel::e2e::Seal(scan_bytes, sizeof(scan_bytes), &scan, sizeof(scan),
                                                kScanDataId, static_cast<uint32_t>(tick));
        Record scan_record;
        scan_record.channel = kScanChannel;
        scan_record.seq = tick;
        scan_record.ts_ns = ts;
        scan_record.payload.assign(scan_bytes, scan_bytes + scan_len);
        records.push_back(std::move(scan_record));

        CmdFrame cmd;
        cmd.stamp_ns = ts;
        cmd.gain = (tick >= 150) ? 1.5 : 1.0;
        cmd.command = cmd.gain * (2.0 - (1.0 + 0.25 * static_cast<double>(tick % 5)));
        cmd.param_version = (tick >= 150) ? 2u : 1u;
        uint8_t cmd_bytes[kCmdFrameBytes];
        const size_t cmd_len = keel::e2e::Seal(cmd_bytes, sizeof(cmd_bytes), &cmd, sizeof(cmd),
                                               kCmdDataId, static_cast<uint32_t>(tick));
        Record cmd_record;
        cmd_record.channel = kCmdChannel;
        cmd_record.seq = tick;
        cmd_record.ts_ns = ts;
        cmd_record.payload.assign(cmd_bytes, cmd_bytes + cmd_len);
        records.push_back(std::move(cmd_record));

        if (tick % 2 == 0) {
            const uint64_t objects_seq = tick / 2;
            ObjectsFrame objects;
            objects.stamp_ns = ts;
            objects.scan_frame_id = tick;
            objects.count = (scan.energy >= 0.55f) ? 1u + static_cast<uint32_t>(tick % 3) : 0u;
            objects.nearest_range = 1.0f + 0.25f * static_cast<float>(tick % 5);
            uint8_t objects_bytes[kObjectsFrameBytes];
            const size_t objects_len =
                keel::e2e::Seal(objects_bytes, sizeof(objects_bytes), &objects, sizeof(objects),
                                kObjectsDataId, static_cast<uint32_t>(objects_seq));
            Record objects_record;
            objects_record.channel = kObjectsChannel;
            objects_record.seq = objects_seq;
            objects_record.ts_ns = ts;
            objects_record.payload.assign(objects_bytes, objects_bytes + objects_len);
            records.push_back(std::move(objects_record));
        }
    }
    return records;
}

void E2eReplayRobotAppLike() {
    const std::string path = TmpPath("replay_robot.rec");
    const uint64_t base = 20'000'000'000ull;
    const std::vector<Record> records = MakeRobotAppRecording(base);
    CHECK_EQ(records.size(), 750u);
    if (!WriteRecords(path, records)) {
        CHECK(false);
        return;
    }

    Player::Config fast;
    fast.preserve_timing = false;
    std::string error;
    auto player = Player::Open(path, fast, &error);
    CHECK(player.has_value());
    if (!player) {
        std::printf("  Open failed: %s\n", error.c_str());
        return;
    }
    CHECK_EQ(player->total_frames(), 750u);

    keel::e2e::Checker scan_checker(kScanDataId, 0);
    keel::e2e::Checker objects_checker(kObjectsDataId, 0);
    keel::e2e::Checker cmd_checker(kCmdDataId, 0);
    E2eCounts scan_counts;
    E2eCounts objects_counts;
    E2eCounts cmd_counts;
    size_t delivered = 0;
    for (;;) {
        Player::Item item;
        const uint64_t now = NowNs();
        if (!player->Next(item, now)) {
            if (player->finished()) {
                break;
            }
            CHECK(player->error().empty());
            continue;
        }
        ++delivered;
        const uint8_t* payload = nullptr;
        size_t payload_len = 0;
        keel::e2e::Verdict verdict = keel::e2e::Verdict::kTruncated;
        if (item.channel == kScanChannel) {
            verdict = scan_checker.Verify(item.data, item.len, &payload, &payload_len);
            scan_counts.Add(verdict);
            if ((verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) &&
                payload_len != sizeof(ScanFrame)) {
                ++scan_counts.size_mismatch;
            }
        } else if (item.channel == kObjectsChannel) {
            verdict = objects_checker.Verify(item.data, item.len, &payload, &payload_len);
            objects_counts.Add(verdict);
            if ((verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) &&
                payload_len != sizeof(ObjectsFrame)) {
                ++objects_counts.size_mismatch;
            }
        } else if (item.channel == kCmdChannel) {
            verdict = cmd_checker.Verify(item.data, item.len, &payload, &payload_len);
            cmd_counts.Add(verdict);
            if ((verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) &&
                payload_len != sizeof(CmdFrame)) {
                ++cmd_counts.size_mismatch;
            }
        } else {
            CHECK(false);
        }
    }
    CHECK_EQ(delivered, 750u);
    std::printf(
        "  E2E 全量回放: scan ok=%llu lost=%llu dup=%llu badcrc=%llu | "
        "objects ok=%llu lost=%llu | cmd ok=%llu lost=%llu\n",
        static_cast<unsigned long long>(scan_counts.ok),
        static_cast<unsigned long long>(scan_counts.lost),
        static_cast<unsigned long long>(scan_counts.duplicate),
        static_cast<unsigned long long>(scan_counts.bad_crc),
        static_cast<unsigned long long>(objects_counts.ok),
        static_cast<unsigned long long>(objects_counts.lost),
        static_cast<unsigned long long>(cmd_counts.ok),
        static_cast<unsigned long long>(cmd_counts.lost));
    CHECK_EQ(scan_counts.ok, 300u);
    CHECK_EQ(scan_counts.lost, 0u);
    CHECK_EQ(objects_counts.ok, 150u);
    CHECK_EQ(objects_counts.lost, 0u);
    CHECK_EQ(cmd_counts.ok, 300u);
    CHECK_EQ(cmd_counts.lost, 0u);
    CHECK(scan_counts.clean());
    CHECK(objects_counts.clean());
    CHECK(cmd_counts.clean());

    // 从中间（1.0 s）跳转回放：第一个跳变帧只产生 1 个 kLost（Checker 报的是
    // "发现一次不连续"，不是丢了多少帧）；把 initial_seq 对齐到第一条
    // Item.seq 后 kLost=0。
    auto seeked = Player::Open(path, fast, &error);
    CHECK(seeked.has_value());
    if (!seeked) {
        return;
    }
    CHECK(seeked->SeekToRecordTime(1000ull * kMs, NowNs()));
    keel::e2e::Checker aligned_checker(kScanDataId, 0);
    keel::e2e::Checker naive_checker(kScanDataId, 0);
    E2eCounts aligned_counts;
    E2eCounts naive_counts;
    bool aligned = false;
    uint64_t first_scan_seq = 0;
    size_t scan_seen = 0;
    for (;;) {
        Player::Item item;
        if (!seeked->Next(item, NowNs())) {
            if (seeked->finished()) {
                break;
            }
            CHECK(seeked->error().empty());
            continue;
        }
        if (item.channel != kScanChannel) {
            continue;
        }
        if (!aligned) {
            aligned = true;
            first_scan_seq = item.seq;
            aligned_checker = keel::e2e::Checker(kScanDataId, static_cast<uint32_t>(item.seq));
        }
        const uint8_t* payload = nullptr;
        size_t payload_len = 0;
        aligned_counts.Add(aligned_checker.Verify(item.data, item.len, &payload, &payload_len));
        naive_counts.Add(naive_checker.Verify(item.data, item.len, &payload, &payload_len));
        ++scan_seen;
    }
    CHECK(aligned);
    CHECK(first_scan_seq >= 90 && first_scan_seq <= 110);
    std::printf(
        "  E2E 跳转回放(1.0 s): scan 从 seq=%llu 起, %zu 帧 | 对齐 initial_seq: "
        "ok=%llu lost=%llu | 未对齐(initial_seq=0): ok=%llu lost=%llu\n",
        static_cast<unsigned long long>(first_scan_seq), scan_seen,
        static_cast<unsigned long long>(aligned_counts.ok),
        static_cast<unsigned long long>(aligned_counts.lost),
        static_cast<unsigned long long>(naive_counts.ok),
        static_cast<unsigned long long>(naive_counts.lost));
    CHECK_EQ(aligned_counts.lost, 0u);
    CHECK_EQ(aligned_counts.ok, 300u - first_scan_seq);
    // 未对齐时第一个跳变帧被判 kLost（Checker 报"发现一次不连续"，不是
    // "丢了多少帧"），它之后的帧仍按序 → ok = 剩余帧数 - 1。
    const uint64_t naive_lost = first_scan_seq == 0 ? 0u : 1u;
    CHECK_EQ(naive_counts.lost, naive_lost);
    CHECK_EQ(naive_counts.ok, 300u - first_scan_seq - naive_lost);
    CHECK_EQ(scan_seen, 300u - first_scan_seq);
}

}  // namespace

int main(int argc, char** argv) {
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
        {"Replay200PreservesFrames", Replay200PreservesFrames},
        {"TimedReplayMatchesDuration", TimedReplayMatchesDuration},
        {"FastReplayIsFaster", FastReplayIsFaster},
        {"DoubleSpeedHalvesDuration", DoubleSpeedHalvesDuration},
        {"TimestampRebase", TimestampRebase},
        {"CorruptFileRejected", CorruptFileRejected},
        {"E2eReplayRobotAppLike", E2eReplayRobotAppLike},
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
