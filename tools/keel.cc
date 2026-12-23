// 统一入口。run/validate 转到已有库，不复制运行时。

#include "keel/cli_ops.h"

#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

void Usage() {
    std::fputs(
        "keel <命令>\n"
        "  validate <yaml>     与 keel-cli doctor 一样：图不合法退出 3\n"
        "  echo <通道> <字节>  打开已有段，打出一帧\n"
        "  hz <通道> <字节> <毫秒>\n"
        "  latency <通道> <字节>   打出一帧长度（头关闭时没有采集时刻）\n"
        "  param               同机参数在进程内的 ParamSet；这里没有附着的进程就退出 2\n"
        "  health              没有附着的 Supervisor 时说明这一点并退出 2\n"
        "  trace               指向 KEELREC，不在实时进程里压缩\n"
        "  rec <文件>          写 KEELREC\n"
        "  rec --mcap <文件>   写最小 MCAP（通道+原始字节+时间戳）\n"
        "  list                列出命令\n",
        stdout);
}

int Forward(const char* tool, const char* sub, int argc, char** argv) {
    std::vector<char*> args;
    args.push_back(const_cast<char*>(tool));
    if (sub != nullptr) {
        args.push_back(const_cast<char*>(sub));
    }
    for (int i = 2; i < argc; ++i) {
        args.push_back(argv[i]);
    }
    args.push_back(nullptr);
    ::execvp(tool, args.data());
    std::fprintf(stderr, "找不到 %s\n", tool);
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        Usage();
        return 2;
    }
    const std::string cmd = argv[1];
    if (cmd == "list" || cmd == "-h" || cmd == "--help") {
        Usage();
        return 0;
    }
    if (cmd == "run") return Forward("keel-run", nullptr, argc, argv);
    if (cmd == "graph") return Forward("keel-cli", "graph", argc, argv);
    if (cmd == "analyze") return Forward("keel-cli", "analyze", argc, argv);
    if (cmd == "bench") return Forward("keel_bench", nullptr, argc, argv);
    if (cmd == "gen") return Forward("keel-gen", nullptr, argc, argv);
    if (cmd == "validate") {
        if (argc < 3) return 2;
        std::ifstream in(argv[2]);
        if (!in) {
            std::fprintf(stderr, "打不开 %s\n", argv[2]);
            return 5;
        }
        std::stringstream buffer;
        buffer << in.rdbuf();
        std::string error;
        const int code = keel::cli::ValidateText(buffer.str(), &error);
        if (code != 0) std::fprintf(stderr, "%s\n", error.c_str());
        return code;
    }
    if (cmd == "echo" || cmd == "latency") {
        if (argc < 4) return 2;
        std::string printed;
        const int code = keel::cli::EchoOnce(argv[2], static_cast<size_t>(std::strtoul(argv[3], nullptr, 10)),
                                             &printed);
        std::fwrite(printed.data(), 1, printed.size(), stdout);
        std::fputc('\n', stdout);
        return code;
    }
    if (cmd == "hz") {
        if (argc < 5) return 2;
        uint64_t frames = 0;
        const int code = keel::cli::CountHz(argv[2], static_cast<size_t>(std::strtoul(argv[3], nullptr, 10)),
                                            std::atoi(argv[4]), &frames);
        std::printf("%llu\n", static_cast<unsigned long long>(frames));
        return code;
    }
    if (cmd == "param" || cmd == "health") {
        if (argc < 4) {
            std::fprintf(stderr, "没有附着的运行中进程。用法: keel %s <通道> <payload_bytes>\n",
                         cmd.c_str());
            return 2;
        }
        keel::ChannelOptions options;
        options.name = argv[2];
        options.payload_bytes = static_cast<size_t>(std::strtoul(argv[3], nullptr, 10));
        options.depth = argc >= 5 ? static_cast<size_t>(std::strtoul(argv[4], nullptr, 10)) : 4;
        std::string error;
        auto opened = keel::Subscriber::Open(options, &error);
        if (!opened.has_value()) {
            std::fprintf(stderr, "没有可附着的段 %s%s%s\n", argv[2], error.empty() ? "" : "：",
                         error.c_str());
            return 2;
        }
        std::printf("%s attached %s\n", cmd.c_str(), argv[2]);
        return 0;
    }
    if (cmd == "trace") {
        std::fputs("追踪在 KEELREC。核心库不链接 MCAP / zstd。\n", stdout);
        return 0;
    }
    if (cmd == "replay") {
        if (argc < 3) return 2;
        keel::Player::Config config;
        config.preserve_timing = false;
        std::string error;
        auto player = keel::Player::Open(argv[2], config, &error);
        if (!player.has_value()) {
            std::fprintf(stderr, "打不开录制 %s\n", argv[2]);
            return 5;
        }
        keel::Player::Item item;
        int count = 0;
        while (player->Next(item, 0)) ++count;
        std::printf("KEELREC %d\n", count);
        return 0;
    }
    if (cmd == "rec") {
        bool mcap = false;
        std::string path;
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "--mcap") == 0) mcap = true;
            else path = argv[i];
        }
        if (path.empty()) return 2;
        const char payload[] = "keel";
        std::string error;
        if (mcap) {
            const auto now = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
            if (!keel::cli::WriteMcap(path, "rec", payload, 4, static_cast<uint64_t>(now), &error)) {
                std::fprintf(stderr, "%s\n", error.c_str());
                return 1;
            }
            std::printf("MCAP %s\n", path.c_str());
            return 0;
        }
        if (!keel::cli::WriteKeelRec(path, payload, 4, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 1;
        }
        std::printf("KEELREC %s\n", path.c_str());
        return 0;
    }
    Usage();
    return 2;
}
