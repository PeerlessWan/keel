// cli_fixture：tests/cli_test.sh 的端到端夹具（**不进 CMake，不是 ctest**）。
//
// keel-cli 的 top / ls / analyze 需要"现场"才有东西可看：top 与 ls 读的是
// /dev/shm 里的真实段与 keel.disc 注册表，analyze 读的是一份真的 KEELREC v1
// 录制文件。这些数据只能由真实的数据面产生，所以这里用 Publisher + Registry +
// Recorder 造一份，而不是让测试脚本去伪造字节（伪造的字节测不到协议本身的
// 自洽性，比如 E2E 的 length/CRC、段头的 layout）。
//
// 用法：
//   cli_fixture run --prefix P [--seconds S] [--record FILE] [--no-shm] [--leak]
//                   [--ready-file F]
//
// 行为：
//   - 建两条通道并登记进 keel.disc，按 10 ms / 20 ms 的周期发布（--seconds，
//     默认 2 秒）：
//       <prefix>/perception/points  320 B 槽，载荷带 e2e::Seal 头；
//                                   每 25 帧跳过一拍（序号跳跃）
//       <prefix>/planning/traj       64 B 槽，裸载荷（没有 E2E 头）
//     每 50 帧把 points 的最后一字节翻一下：CRC 对不上，用来验证 analyze 的
//     "CRC 不符"分支（真实世界里这就是位翻转）。
//   - --record FILE：每一帧按发布顺序写进 KEELREC v1 录制文件。
//   - --no-shm：只写录制文件，完全不碰 /dev/shm（analyze 的最小依赖）。
//   - --ready-file F：注册完成后写一个空文件，测试脚本据此确定"现在可以采样了"。
//   - --leak：用 _exit(0) 退出，跳过所有析构 → 段与注册表都留在 /dev/shm，
//     模拟"发布者崩在注册之后"：keel-cli ls 会把它们标成孤儿，top 会看到
//     心跳不再更新。
//   - 正常退出时销毁注册表（Registry::Destroy）并让 Publisher 析构 unlink 段，
//     因此跑完 /dev/shm 是干净的——脚本用它检查"ls 回到干净状态"。
//
// 编译（由 cli_test.sh 完成，刻意不给它单独的 CMake 目标：这是测试夹具，
// 不是产品的一部分）：
//   g++ -std=c++17 -O2 -Iinclude tests/cli_fixture.cc build/libkeel_pal.a
//       -pthread -o build/cli_fixture
//
// （注释里任何一行都不要以反斜杠结尾：那会把下一行拼进同一行注释，
//   -Wcomment 会把它报成 multi-line comment。）
//
// 退出码：0 成功，1 参数错误，2 运行时失败。

#include "keel/channel.h"
#include "keel/discovery.h"
#include "keel/e2e.h"
#include "keel/recorder.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

namespace {

constexpr const char* kRegistryName = "keel.disc";
constexpr size_t kRegistryEntries = 64;

constexpr uint64_t kPointsPeriodNs = 10ull * 1000 * 1000;  // 10 ms
constexpr uint64_t kTrajPeriodNs = 20ull * 1000 * 1000;    // 20 ms
constexpr size_t kPointsSlotBytes = 320;                   // E2E 头 12 + 载荷 256
constexpr size_t kPointsPayloadBytes = 256;
constexpr size_t kTrajSlotBytes = 64;
constexpr size_t kTrajPayloadBytes = 64;
constexpr uint16_t kPointsDataId = 0x0102;
constexpr uint64_t kSeqGapEvery = 25;   // 每 25 拍跳过一次 → 序号不连续
constexpr uint64_t kCorruptEvery = 50;  // 每 50 帧坏一帧 → CRC 不符

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

void Fail(const std::string& message) {
    std::fprintf(stderr, "cli_fixture: %s\n", message.c_str());
    std::fflush(stderr);
    std::_Exit(2);
}

/// 一帧的载荷：points 走 E2E，traj 是裸载荷。
struct Frame {
    std::vector<uint8_t> bytes;
    uint64_t seq = 0;
    uint64_t ts_ns = 0;
    std::string channel;
};

/// 生成 points 的一帧（含 e2e::Seal 头）。seq 由调用方按通道单调递增。
/// `corrupt` 为 true 时翻转一个被 CRC 覆盖的字节（模拟位翻转）。
Frame MakePointsFrame(const std::string& channel, uint64_t seq, uint64_t ts_ns, bool corrupt) {
    std::vector<uint8_t> payload(kPointsPayloadBytes);
    // 载荷内容不重要，只要每帧不同：把 seq 写进前 8 字节，方便人工对帧。
    for (size_t i = 0; i < 8; ++i) {
        payload[i] = static_cast<uint8_t>((seq >> (8 * i)) & 0xFFu);
    }
    for (size_t i = 8; i < payload.size(); ++i) {
        payload[i] = static_cast<uint8_t>(i & 0xFFu);
    }

    Frame frame;
    frame.bytes.resize(keel::e2e::kHeaderSize + payload.size());
    const size_t written =
        keel::e2e::Seal(frame.bytes.data(), frame.bytes.size(), payload.data(), payload.size(),
                        kPointsDataId, static_cast<uint32_t>(seq));
    if (written == 0) {
        Fail("e2e::Seal 失败");
    }
    frame.bytes.resize(written);

    // 翻转最后一个字节：它在 CRC 的输入范围里，analyze 应该报 "CRC 不符"。
    if (corrupt) {
        frame.bytes.back() ^= 0x5A;
    }
    frame.seq = seq;
    frame.ts_ns = ts_ns;
    frame.channel = channel;
    return frame;
}

Frame MakeTrajFrame(const std::string& channel, uint64_t seq, uint64_t ts_ns) {
    Frame frame;
    frame.bytes.resize(kTrajPayloadBytes);
    for (size_t i = 0; i < frame.bytes.size(); ++i) {
        frame.bytes[i] = static_cast<uint8_t>((seq + i) & 0xFFu);
    }
    frame.seq = seq;
    frame.ts_ns = ts_ns;
    frame.channel = channel;
    return frame;
}

struct Options {
    std::string prefix = "clifix";
    uint64_t seconds = 2;
    std::string record_path;
    std::string ready_file;
    bool no_shm = false;
    bool leak = false;
};

void Usage() {
    std::printf(
        "用法: cli_fixture run --prefix P [--seconds S] [--record FILE] [--no-shm]\n"
        "                      [--leak] [--ready-file F]\n"
        "\n"
        "为 tests/cli_test.sh 造现场：两条真实通道（一条带 E2E 头、一条裸载荷）、\n"
        "可选的 KEELREC v1 录制文件、可选地把段/注册表留在 /dev/shm 里模拟崩溃。\n");
}

uint64_t ParseSeconds(const std::string& text) {
    if (text.empty()) {
        Fail("--seconds 需要一个非负整数，收到空串");
    }
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            Fail("--seconds 需要一个非负整数，收到 \"" + text + "\"");
        }
    }
    return static_cast<uint64_t>(std::strtoull(text.c_str(), nullptr, 10));
}

Options ParseArgs(int argc, char** argv) {
    Options opts;
    std::string command;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            Usage();
            std::_Exit(0);
        }
        if (arg == "--no-shm") {
            opts.no_shm = true;
            continue;
        }
        if (arg == "--leak") {
            opts.leak = true;
            continue;
        }
        const auto take = [&](const char* name, std::string* out) {
            const std::string flag(name);
            if (arg.size() > flag.size() && arg.compare(0, flag.size() + 1, flag + "=") == 0) {
                *out = arg.substr(flag.size() + 1);
                return true;
            }
            if (i + 1 >= argc) {
                Fail("选项 " + flag + " 缺少参数");
            }
            *out = argv[++i];
            return true;
        };
        if (arg == "--prefix" || arg.compare(0, 9, "--prefix=") == 0) {
            take("--prefix", &opts.prefix);
            continue;
        }
        if (arg == "--seconds" || arg.compare(0, 10, "--seconds=") == 0) {
            std::string value;
            take("--seconds", &value);
            opts.seconds = ParseSeconds(value);
            continue;
        }
        if (arg == "--record" || arg.compare(0, 9, "--record=") == 0) {
            take("--record", &opts.record_path);
            continue;
        }
        if (arg == "--ready-file" || arg.compare(0, 13, "--ready-file=") == 0) {
            take("--ready-file", &opts.ready_file);
            continue;
        }
        if (command.empty() && arg.size() > 0 && arg[0] != '-') {
            command = arg;
            continue;
        }
        Fail("未知参数 \"" + arg + "\"");
    }
    if (command != "run") {
        Fail("缺少子命令（只支持 run），收到 \"" + command + "\"");
    }
    if (opts.prefix.empty()) {
        Fail("--prefix 不能为空");
    }
    return opts;
}

}  // namespace

int main(int argc, char** argv) {
    const Options opts = ParseArgs(argc, argv);

    const std::string points_name = opts.prefix + "/perception/points";
    const std::string traj_name = opts.prefix + "/planning/traj";

    keel::ChannelOptions points_opts;
    points_opts.name = points_name;
    points_opts.payload_bytes = kPointsSlotBytes;
    points_opts.depth = 8;
    points_opts.max_subscribers = 2;
    points_opts.delivery = keel::Delivery::kLatest;

    keel::ChannelOptions traj_opts;
    traj_opts.name = traj_name;
    traj_opts.payload_bytes = kTrajSlotBytes;
    traj_opts.depth = 16;
    traj_opts.max_subscribers = 2;
    traj_opts.delivery = keel::Delivery::kLatest;

    std::unique_ptr<keel::Recorder> recorder;
    if (!opts.record_path.empty()) {
        keel::Recorder::Options record_opts;
        record_opts.path = opts.record_path;
        recorder = keel::Recorder::Create(record_opts);
        if (!recorder) {
            Fail("Recorder::Create 失败: " + keel::Recorder::last_create_error());
        }
    }

    std::unique_ptr<keel::disc::Registry> registry;
    std::optional<keel::Publisher> points_pub;
    std::optional<keel::Publisher> traj_pub;
    if (!opts.no_shm) {
        registry = keel::disc::Registry::OpenOrCreate(kRegistryName, kRegistryEntries);
        if (!registry || !registry->valid()) {
            Fail("打不开注册表 " + std::string(kRegistryName));
        }
        points_pub = keel::Publisher::Create(points_opts);
        if (!points_pub || !points_pub->valid()) {
            Fail("建通道失败: " + points_name);
        }
        traj_pub = keel::Publisher::Create(traj_opts);
        if (!traj_pub || !traj_pub->valid()) {
            Fail("建通道失败: " + traj_name);
        }
        if (!registry->Register(keel::disc::FromOptions(points_opts)) ||
            !registry->Register(keel::disc::FromOptions(traj_opts))) {
            Fail("注册通道失败");
        }
    }

    if (!opts.ready_file.empty()) {
        std::FILE* marker = std::fopen(opts.ready_file.c_str(), "wb");
        if (marker == nullptr) {
            Fail("无法写 ready 文件 " + opts.ready_file);
        }
        std::fputs("ready\n", marker);
        std::fclose(marker);
    }
    std::printf("cli_fixture: %s, %s, %llu s\n", opts.no_shm ? "只写录制" : "已注册 2 条通道",
                opts.record_path.empty() ? "不录制" : opts.record_path.c_str(),
                static_cast<unsigned long long>(opts.seconds));
    std::fflush(stdout);

    const uint64_t start_ns = NowNs();
    const uint64_t end_ns = start_ns + opts.seconds * 1000000000ull;
    uint64_t next_points = start_ns;
    uint64_t next_traj = start_ns;
    uint64_t points_seq = 0;
    uint64_t traj_seq = 0;
    uint64_t points_frames = 0;
    uint64_t traj_frames = 0;
    uint64_t skipped = 0;

    const auto emit = [&](const Frame& frame, keel::Publisher* publisher) {
        if (publisher != nullptr) {
            // points 的 E2E 帧是 12+256=268 B，槽位 320 B。定长 none 通道拒绝短写，
            // 所以这里按实际长度补零再发；traj 本来就写满 64 B。
            if (!publisher->PublishPadded(frame.bytes.data(), frame.bytes.size())) {
                Fail("Publish 失败: " + frame.channel);
            }
        }
        if (recorder) {
            keel::Record record;
            record.channel = frame.channel;
            record.seq = frame.seq;
            record.ts_ns = frame.ts_ns;
            record.payload = frame.bytes;
            if (!recorder->Append(record)) {
                Fail("Recorder::Append 失败: " + recorder->error());
            }
        }
    };

    while (NowNs() < end_ns) {
        const uint64_t now = NowNs();
        if (now >= next_points) {
            next_points += kPointsPeriodNs;
            ++points_seq;
            if ((points_seq % kSeqGapEvery) == 0) {
                ++skipped;  // 序号跳一拍：analyze 应报"序号跳跃"
            } else {
                // 坏帧按"已发帧数"计，不用 seq——seq 是 kSeqGapEvery 的倍数时
                // 这一拍本来就被跳过，两个条件会互相吃掉，坏帧永远发不出来。
                const bool corrupt = (points_frames % kCorruptEvery) == (kCorruptEvery - 1);
                const Frame frame = MakePointsFrame(points_name, points_seq, NowNs(), corrupt);
                emit(frame, points_pub ? &*points_pub : nullptr);
                ++points_frames;
                if (registry) {
                    registry->Heartbeat(points_name);
                }
            }
        }
        if (now >= next_traj) {
            next_traj += kTrajPeriodNs;
            ++traj_seq;
            const Frame frame = MakeTrajFrame(traj_name, traj_seq, NowNs());
            emit(frame, traj_pub ? &*traj_pub : nullptr);
            ++traj_frames;
            if (registry) {
                registry->Heartbeat(traj_name);
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::printf("cli_fixture: points=%llu 帧（跳过 %llu 拍），traj=%llu 帧\n",
                static_cast<unsigned long long>(points_frames),
                static_cast<unsigned long long>(skipped),
                static_cast<unsigned long long>(traj_frames));
    std::fflush(stdout);

    if (recorder && !recorder->Close()) {
        Fail("Recorder::Close 失败: " + recorder->error());
    }

    if (opts.leak) {
        // 模拟发布者崩溃：跳过析构，段与注册表留在 /dev/shm 里给 ls/top 看。
        std::_Exit(0);
    }
    if (registry) {
        // 只删自己建的东西：keel.disc 可能是别的进程先建的，Destroy 会 unlink
        // 掉别人正在用的注册表，所以非创建者只注销自己的条目。
        registry->Unregister(points_name);
        registry->Unregister(traj_name);
        if (registry->creator()) {
            registry->Destroy();
        }
    }
    return 0;
}
