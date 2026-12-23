// 独立进程。只在找到 libmcap 与 zstd 时由 CMake 编进 keel-rec。
// 核心 Recorder 仍写 KEELREC，写满拒绝，不在实时进程里压缩。
// --shm 读一条已经存在的通道段（段名走 SegmentName），按 max_bytes 轮转。

#include "keel/channel.h"
#include "keel/rec_rotate.h"
#include "keel/recorder.h"

#include <mcap/writer.hpp>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

void Usage() {
    std::fputs("keel-rec <输入.keelrec> <输出.mcap> [max_bytes]\n"
               "keel-rec --shm <通道> <payload_bytes> <输出.mcap> <max_bytes>\n",
               stderr);
}

bool OpenPart(mcap::McapWriter* writer, const std::string& base, uint32_t part) {
    mcap::McapWriterOptions options("keel");
    options.compression = mcap::Compression::Zstd;
    const std::string path = part == 0 ? base : base + "." + std::to_string(part);
    return writer->open(path, options).ok();
}

int WriteFrames(const std::string& out_path, uint64_t max_bytes,
                const std::vector<std::vector<uint8_t>>& frames, const std::vector<uint64_t>& stamps) {
    keel::RecRotate rotate;
    rotate.max_bytes = max_bytes;
    mcap::McapWriter writer;
    if (!OpenPart(&writer, out_path, 0)) {
        std::fprintf(stderr, "打不开 mcap 输出\n");
        return 5;
    }
    mcap::Schema schema("keel.Record", "raw", "");
    writer.addSchema(schema);
    mcap::Channel channel("/keel", "raw", schema.id);
    writer.addChannel(channel);
    uint64_t written = 0;
    uint32_t sequence = 0;
    for (size_t i = 0; i < frames.size(); ++i) {
        const uint32_t part_before = rotate.part;
        rotate.Admit(frames[i].size());
        if (rotate.part != part_before) {
            writer.close();
            if (!OpenPart(&writer, out_path, rotate.part)) return 1;
            writer.addSchema(schema);
            writer.addChannel(channel);
        }
        mcap::Message message;
        message.channelId = channel.id;
        message.sequence = sequence++;
        message.logTime = static_cast<mcap::Timestamp>(i < stamps.size() ? stamps[i] : 0);
        message.publishTime = message.logTime;
        message.data = reinterpret_cast<const std::byte*>(frames[i].data());
        message.dataSize = frames[i].size();
        if (!writer.write(message).ok()) return 1;
        written += frames[i].size();
    }
    writer.close();
    std::printf("keel-rec bytes=%llu parts=%u\n", static_cast<unsigned long long>(written),
                rotate.part + 1);
    return 0;
}

int FromFile(const char* in_path, const char* out_path, uint64_t max_bytes) {
    keel::Player::Config config;
    config.preserve_timing = false;
    std::string error;
    auto player = keel::Player::Open(in_path, config, &error);
    if (!player.has_value()) {
        std::fprintf(stderr, "打不开 %s\n", in_path);
        return 5;
    }
    std::vector<std::vector<uint8_t>> frames;
    std::vector<uint64_t> stamps;
    keel::Player::Item item;
    while (player->Next(item, 0)) {
        frames.emplace_back(reinterpret_cast<const uint8_t*>(item.data),
                            reinterpret_cast<const uint8_t*>(item.data) + item.len);
        stamps.push_back(item.record_ts_ns);
    }
    return WriteFrames(out_path, max_bytes, frames, stamps);
}

int FromShm(const std::string& channel, size_t payload, const std::string& out_path,
            uint64_t max_bytes) {
    keel::ChannelOptions options;
    options.name = channel;
    options.payload_bytes = payload;
    options.depth = 4;
    options.max_subscribers = 4;
    options.delivery = keel::Delivery::kQueue;
    std::string error;
    auto subscriber = keel::Subscriber::Open(options, &error);
    if (!subscriber.has_value()) {
        std::fprintf(stderr, "打不开通道 %s（段名 %s）%s\n", channel.c_str(),
                     keel::detail::SegmentName(channel).c_str(), error.c_str());
        return 5;
    }
    std::vector<std::vector<uint8_t>> frames;
    std::vector<uint64_t> stamps;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline && frames.size() < 8) {
        std::vector<uint8_t> buf(payload);
        uint64_t seq = 0;
        size_t n = 0;
        const keel::dp::ReadStatus status =
            subscriber->ReadNext(buf.data(), buf.size(), &seq, &n);
        if (status == keel::dp::ReadStatus::kOk) {
            if (n == 0 || n > payload) n = payload;
            buf.resize(n);
            frames.push_back(std::move(buf));
            stamps.push_back(seq);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (frames.empty()) {
        std::fprintf(stderr, "通道 %s 没有读到帧\n", channel.c_str());
        return 1;
    }
    return WriteFrames(out_path, max_bytes, frames, stamps);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 2 && std::strcmp(argv[1], "--shm") == 0) {
        if (argc < 6) {
            Usage();
            return 2;
        }
        const size_t payload = static_cast<size_t>(std::strtoul(argv[3], nullptr, 10));
        const uint64_t max_bytes = std::strtoull(argv[5], nullptr, 10);
        if (payload == 0) return 2;
        return FromShm(argv[2], payload, argv[4], max_bytes);
    }
    if (argc < 3) {
        Usage();
        return 2;
    }
    const uint64_t max_bytes = argc >= 4 ? std::strtoull(argv[3], nullptr, 10) : 0;
    return FromFile(argv[1], argv[2], max_bytes);
}
