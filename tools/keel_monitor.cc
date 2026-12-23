// keel-monitor：挂到已经在跑的通道上，看列表、帧率和最新一帧。
//
// 不改部署图。建段时预留的调试读者名额只在进入一条通道时占用，离开就还回去。
// 不写通道，不解析 protobuf。字段来自 --manifest（keel-gen 的 manifest.json）；
// 没有布局就打印槽长和十六进制。
//
//   keel-monitor                         交互：上下选择，回车进入，q 返回或退出
//   keel-monitor --once                  打一次列表后退出
//   keel-monitor --read frames --once    打一帧后退出
//   keel-monitor --manifest examples/full_stack.manifest.json

#include "monitor_format.h"

#include <sys/select.h>
#include <termios.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <vector>

#include "keel/channel.h"
#include "keel/discovery.h"
#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

namespace {

constexpr const char* kRegistryName = "keel.disc";

struct Options {
    bool once = false;
    bool help = false;
    std::string read_channel;
    std::string manifest_path;
    int interval_ms = 250;
};

struct Row {
    keel::disc::ChannelInfo info;
    uint64_t latest_seq = 0;
    size_t readers = 0;
    bool ring_ok = false;
    double hz = -1.0;
};

struct SeqSample {
    uint64_t seq = 0;
    uint64_t ns = 0;
    bool have = false;
};

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

void PrintUsage(std::FILE* stream) {
    std::fputs(
        "keel-monitor — 看已经在跑的 Keel 通道\n"
        "\n"
        "  keel-monitor [--manifest 文件] [--interval-ms N]\n"
        "  keel-monitor --once [--manifest 文件]\n"
        "  keel-monitor --read <通道> --once [--manifest 文件]\n"
        "\n"
        "交互键：上/下选择，回车进入通道，q 返回或退出。\n"
        "列表数据来自发现注册表。进入通道时占用一个预留的调试读者，离开后释放。\n"
        "有 manifest 时按字段打印；否则打印槽长和十六进制。不写通道。\n"
        "examples/full_stack.yaml 的示例帧布局在 examples/full_stack.manifest.json。\n",
        stream);
}

bool ParseArgs(int argc, char** argv, Options* options, std::string* error) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            options->help = true;
            return true;
        }
        if (arg == "--once") {
            options->once = true;
            continue;
        }
        auto need = [&](const char* name) -> const char* {
            if (i + 1 >= argc) {
                *error = std::string(name) + " 需要一个参数";
                return nullptr;
            }
            return argv[++i];
        };
        if (arg == "--manifest") {
            const char* value = need("--manifest");
            if (value == nullptr) {
                return false;
            }
            options->manifest_path = value;
            continue;
        }
        if (arg == "--read") {
            const char* value = need("--read");
            if (value == nullptr) {
                return false;
            }
            options->read_channel = value;
            continue;
        }
        if (arg == "--interval-ms") {
            const char* value = need("--interval-ms");
            if (value == nullptr) {
                return false;
            }
            options->interval_ms = std::atoi(value);
            if (options->interval_ms < 50) {
                options->interval_ms = 50;
            }
            continue;
        }
        *error = "不认识的参数：" + arg;
        return false;
    }
    return true;
}

bool LoadManifestFile(const std::string& path, keel::monitor::Manifest* manifest, std::string* error) {
    if (path.empty()) {
        return true;
    }
    FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        *error = "打不开 manifest：" + path;
        return false;
    }
    std::string text;
    char buffer[4096];
    while (const size_t n = std::fread(buffer, 1, sizeof buffer, file)) {
        text.append(buffer, n);
    }
    const bool bad = std::ferror(file) != 0;
    std::fclose(file);
    if (bad) {
        *error = "读 manifest 失败：" + path;
        return false;
    }
    return keel::monitor::LoadManifest(text, manifest, error);
}

bool RegistryExists() {
    auto probe = keel::pal::ShmSegment::Open(kRegistryName, keel::disc::detail::kHeaderBytes);
    return probe.has_value();
}

bool ReadRing(const keel::disc::ChannelInfo& info, uint64_t* seq, size_t* readers) {
    auto segment = keel::pal::ShmSegment::Open(keel::detail::SegmentName(info.name),
                                               static_cast<size_t>(info.segment_bytes));
    if (!segment.has_value()) {
        segment = keel::pal::ShmSegment::Open(keel::detail::SegmentName(info.name),
                                              keel::dp::detail::kHeaderSize);
    }
    if (!segment.has_value()) {
        return false;
    }
    const auto header = keel::dp::Ring::Inspect(segment->data(), segment->size());
    if (!header.valid) {
        return false;
    }
    const auto* raw = static_cast<const keel::dp::RingHeader*>(segment->data());
    *seq = raw->latest_seq.load(std::memory_order_acquire);
    *readers = 0;
    if (segment->size() < info.segment_bytes || header.max_readers == 0) {
        return true;
    }
    const keel::dp::RingLayout layout =
        keel::dp::ComputeLayout(header.slot_count, header.slot_size, header.max_readers,
                                header.integrity);
    if (segment->size() < layout.total_bytes) {
        return true;
    }
    const auto* base = static_cast<const std::byte*>(segment->data());
    for (size_t i = 0; i < header.max_readers; ++i) {
        const auto* slot = reinterpret_cast<const keel::dp::ReaderSlot*>(
            base + layout.off_readers + i * keel::dp::detail::kReaderStride);
        if (slot->state.load(std::memory_order_acquire) == keel::dp::detail::kStateAttached) {
            ++(*readers);
        }
    }
    return true;
}

std::string AgeText(uint64_t heartbeat_ns) {
    if (heartbeat_ns == 0) {
        return "-";
    }
    const uint64_t now = keel::disc::NowNs();
    const uint64_t delta = now > heartbeat_ns ? now - heartbeat_ns : 0;
    const uint64_t ms = delta / 1000000ull;
    if (ms < 1000) {
        return std::to_string(ms) + " ms";
    }
    return std::to_string(ms / 1000) + " s";
}

std::string HzText(double hz) {
    if (hz < 0) {
        return "-";
    }
    char buffer[32];
    std::snprintf(buffer, sizeof buffer, "%.1f", hz);
    return buffer;
}

std::vector<Row> Collect(keel::disc::Registry& registry, std::map<std::string, SeqSample>* history) {
    std::vector<keel::disc::ChannelInfo> listed = registry.List();
    std::sort(listed.begin(), listed.end(),
              [](const keel::disc::ChannelInfo& a, const keel::disc::ChannelInfo& b) {
                  return a.name < b.name;
              });
    const uint64_t now = NowNs();
    std::vector<Row> rows;
    rows.reserve(listed.size());
    for (const keel::disc::ChannelInfo& info : listed) {
        Row row;
        row.info = info;
        row.ring_ok = ReadRing(info, &row.latest_seq, &row.readers);
        SeqSample& sample = (*history)[info.name];
        if (row.ring_ok && sample.have && now > sample.ns) {
            const double seconds = static_cast<double>(now - sample.ns) / 1e9;
            if (seconds > 0) {
                const double delta =
                    row.latest_seq >= sample.seq
                        ? static_cast<double>(row.latest_seq - sample.seq)
                        : 0;
                row.hz = delta / seconds;
            }
        }
        if (row.ring_ok) {
            sample.seq = row.latest_seq;
            sample.ns = now;
            sample.have = true;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}

std::string RenderList(const std::vector<Row>& rows, int selected) {
    std::string out;
    out += "通道            pid     心跳      读者  序号        帧率\n";
    if (rows.empty()) {
        out += "(发现注册表里没有通道)\n";
        return out;
    }
    for (int i = 0; i < static_cast<int>(rows.size()); ++i) {
        const Row& row = rows[static_cast<size_t>(i)];
        char line[160];
        std::snprintf(line, sizeof line, "%s %-14s %-7llu %-9s %-5zu %-11llu %s\n",
                      i == selected ? ">" : " ", row.info.name.c_str(),
                      static_cast<unsigned long long>(row.info.publisher_pid),
                      AgeText(row.info.heartbeat_ns).c_str(), row.readers,
                      static_cast<unsigned long long>(row.latest_seq), HzText(row.hz).c_str());
        out += line;
    }
    return out;
}

std::string ReadOneFrame(const keel::disc::ChannelInfo& info, const keel::monitor::Manifest* manifest,
                         std::string* error) {
    const keel::ChannelOptions options = keel::disc::ToSubscriberOptions(info);
    auto subscriber = keel::Subscriber::OpenDebug(options, error);
    if (!subscriber.has_value()) {
        if (error != nullptr && error->empty()) {
            *error = "通道 \"" + info.name + "\" 的调试读者名额已满，或段还没建出来";
        }
        return {};
    }
    std::vector<uint8_t> buffer(subscriber->slot_bytes());
    uint64_t seq = 0;
    keel::dp::ReadStatus status = keel::dp::ReadStatus::kEmpty;
    for (int attempt = 0; attempt < 20; ++attempt) {
        status = subscriber->Read(buffer.data(), buffer.size(), &seq);
        if (status == keel::dp::ReadStatus::kOk || status == keel::dp::ReadStatus::kTorn) {
            break;
        }
        ::usleep(20 * 1000);
    }
    if (status != keel::dp::ReadStatus::kOk && status != keel::dp::ReadStatus::kTorn) {
        if (error != nullptr) {
            *error = "通道 \"" + info.name + "\" 还没有可读的帧";
        }
        return {};
    }
    std::string text = "通道 " + info.name + "  序号 " + std::to_string(seq);
    if (status == keel::dp::ReadStatus::kTorn) {
        text += "  (撕裂，这一帧不完整)";
    }
    text += "\n";
    text += keel::monitor::FormatFrame(manifest, info.name, buffer.data(), buffer.size());
    return text;
}

class RawTerminal {
public:
    RawTerminal() {
        if (!::isatty(STDIN_FILENO)) {
            return;
        }
        if (::tcgetattr(STDIN_FILENO, &saved_) != 0) {
            return;
        }
        termios raw = saved_;
        raw.c_lflag &= static_cast<unsigned>(~(ICANON | ECHO));
        raw.c_cc[VMIN] = 0;
        raw.c_cc[VTIME] = 0;
        if (::tcsetattr(STDIN_FILENO, TCSANOW, &raw) == 0) {
            active_ = true;
        }
    }
    ~RawTerminal() {
        if (active_) {
            ::tcsetattr(STDIN_FILENO, TCSANOW, &saved_);
        }
    }
    bool active() const { return active_; }

private:
    termios saved_{};
    bool active_ = false;
};

enum class Key { kNone, kUp, kDown, kEnter, kQuit };

Key ReadKey(int timeout_ms) {
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(STDIN_FILENO, &fds);
    timeval wait{};
    wait.tv_sec = timeout_ms / 1000;
    wait.tv_usec = (timeout_ms % 1000) * 1000;
    const int ready = ::select(STDIN_FILENO + 1, &fds, nullptr, nullptr, &wait);
    if (ready <= 0) {
        return Key::kNone;
    }
    unsigned char byte = 0;
    if (::read(STDIN_FILENO, &byte, 1) != 1) {
        return Key::kNone;
    }
    if (byte == 'q' || byte == 'Q') {
        return Key::kQuit;
    }
    if (byte == '\n' || byte == '\r') {
        return Key::kEnter;
    }
    if (byte == 'k') {
        return Key::kUp;
    }
    if (byte == 'j') {
        return Key::kDown;
    }
    if (byte != 0x1b) {
        return Key::kNone;
    }
    // 方向键是 ESC [ A/B。单独按 Esc 时后面没有字节，不能在这里堵住。
    auto next = []() -> int {
        fd_set pending;
        FD_ZERO(&pending);
        FD_SET(STDIN_FILENO, &pending);
        timeval wait{};
        wait.tv_usec = 20 * 1000;
        if (::select(STDIN_FILENO + 1, &pending, nullptr, nullptr, &wait) <= 0) {
            return -1;
        }
        unsigned char ch = 0;
        if (::read(STDIN_FILENO, &ch, 1) != 1) {
            return -1;
        }
        return ch;
    };
    if (next() != '[') {
        return Key::kNone;
    }
    const int arrow = next();
    if (arrow == 'A') {
        return Key::kUp;
    }
    if (arrow == 'B') {
        return Key::kDown;
    }
    return Key::kNone;
}

void HomeClear() { std::fputs("\033[H\033[2J", stdout); }

int DumpList(keel::disc::Registry& registry, const Options& options) {
    std::map<std::string, SeqSample> history;
    Collect(registry, &history);
    ::usleep(static_cast<useconds_t>(options.interval_ms) * 1000);
    const std::vector<Row> rows = Collect(registry, &history);
    std::fputs(RenderList(rows, -1).c_str(), stdout);
    return 0;
}

int DumpChannel(keel::disc::Registry& registry, const Options& options,
                const keel::monitor::Manifest* manifest) {
    const std::optional<keel::disc::ChannelInfo> info = registry.Find(options.read_channel);
    if (!info.has_value()) {
        std::cerr << "发现注册表里没有通道 \"" << options.read_channel << "\"\n";
        return 2;
    }
    std::string error;
    const std::string text = ReadOneFrame(*info, manifest, &error);
    if (text.empty()) {
        std::cerr << error << "\n";
        return 2;
    }
    std::fputs(text.c_str(), stdout);
    return 0;
}

int Interactive(keel::disc::Registry& registry, const Options& options,
                const keel::monitor::Manifest* manifest) {
    RawTerminal terminal;
    if (!terminal.active()) {
        std::cerr << "标准输入不是终端。要打一次列表用 --once，要打一帧用 --read <通道> --once。\n";
        return 2;
    }
    std::map<std::string, SeqSample> history;
    int selected = 0;
    bool inside = false;
    std::optional<keel::Subscriber> subscriber;
    std::string inside_name;
    for (;;) {
        const std::vector<Row> rows = Collect(registry, &history);
        if (selected >= static_cast<int>(rows.size())) {
            selected = rows.empty() ? 0 : static_cast<int>(rows.size()) - 1;
        }
        HomeClear();
        if (!inside) {
            std::fputs(RenderList(rows, selected).c_str(), stdout);
            std::fputs("\n上下选择，回车进入，q 退出\n", stdout);
        } else {
            std::fputs(("通道 " + inside_name + "\n").c_str(), stdout);
            if (!subscriber.has_value()) {
                std::fputs("调试读者没有挂上\n", stdout);
            } else {
                std::vector<uint8_t> buffer(subscriber->slot_bytes());
                // OpenDebug 把投递改成 latest，Read 取最新一帧，不排空 queue。
                uint64_t seq = 0;
                const auto status = subscriber->Read(buffer.data(), buffer.size(), &seq);
                if (status == keel::dp::ReadStatus::kOk || status == keel::dp::ReadStatus::kTorn) {
                    std::cout << "序号 " << seq;
                    if (status == keel::dp::ReadStatus::kTorn) {
                        std::cout << "  (撕裂)";
                    }
                    std::cout << "\n"
                              << keel::monitor::FormatFrame(manifest, inside_name, buffer.data(),
                                                            buffer.size());
                } else {
                    std::fputs("还没有新帧\n", stdout);
                }
            }
            std::fputs("\nq 返回列表\n", stdout);
        }
        std::fflush(stdout);
        const Key key = ReadKey(options.interval_ms);
        if (!inside) {
            if (key == Key::kQuit) {
                return 0;
            }
            if (key == Key::kUp && selected > 0) {
                --selected;
            }
            if (key == Key::kDown && selected + 1 < static_cast<int>(rows.size())) {
                ++selected;
            }
            if (key == Key::kEnter && !rows.empty()) {
                const keel::disc::ChannelInfo& info = rows[static_cast<size_t>(selected)].info;
                std::string error;
                subscriber = keel::Subscriber::OpenDebug(keel::disc::ToSubscriberOptions(info), &error);
                inside_name = info.name;
                inside = true;
                if (!subscriber.has_value()) {
                    HomeClear();
                    std::cerr << (error.empty() ? "挂不上调试读者" : error) << "\n";
                }
            }
        } else if (key == Key::kQuit) {
            subscriber.reset();
            inside = false;
        }
    }
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    std::string error;
    if (!ParseArgs(argc, argv, &options, &error)) {
        std::cerr << error << "\n";
        PrintUsage(stderr);
        return 2;
    }
    if (options.help) {
        PrintUsage(stdout);
        return 0;
    }
    keel::monitor::Manifest manifest;
    if (!LoadManifestFile(options.manifest_path, &manifest, &error)) {
        std::cerr << error << "\n";
        return 2;
    }
    const keel::monitor::Manifest* manifest_ptr = options.manifest_path.empty() ? nullptr : &manifest;
    if (!RegistryExists()) {
        std::cerr << "没有发现注册表（还没有进程登记通道）\n";
        return 2;
    }
    auto registry = keel::disc::Registry::OpenOrCreate(kRegistryName);
    if (!registry) {
        std::cerr << "发现注册表打不开\n";
        return 2;
    }
    if (!options.read_channel.empty()) {
        return DumpChannel(*registry, options, manifest_ptr);
    }
    if (options.once) {
        return DumpList(*registry, options);
    }
    return Interactive(*registry, options, manifest_ptr);
}
