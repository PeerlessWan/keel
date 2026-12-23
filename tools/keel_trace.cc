// 把通道头时间戳导出成可离线对齐的 trace 行。

#include "keel/channel.h"

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

int main(int argc, char** argv) {
    if (argc < 3) {
        std::fputs("keel-trace <channel> <payload_bytes>\n", stderr);
        return 2;
    }
    keel::ChannelOptions options;
    options.name = argv[1];
    options.payload_bytes = static_cast<size_t>(std::strtoul(argv[2], nullptr, 10));
    options.depth = 8;
    options.header = true;
    auto subscriber = keel::Subscriber::Open(options);
    if (!subscriber.has_value()) {
        std::fputs("打不开通道\n", stderr);
        return 4;
    }
    std::vector<uint8_t> buf(options.payload_bytes);
    uint64_t seq = 0;
    if (subscriber->Read(buf.data(), buf.size(), &seq) != keel::dp::ReadStatus::kOk) {
        std::printf("trace empty\n");
        return 0;
    }
    const auto& header = subscriber->last_header();
    std::printf("trace seq=%llu t_capture_ns=%llu clock_id=%u\n",
                static_cast<unsigned long long>(seq),
                static_cast<unsigned long long>(header.t_capture_ns), header.clock_id);
    return 0;
}
