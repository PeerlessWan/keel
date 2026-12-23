// Phase G：validate 退出码、echo 一帧、最小 MCAP 写出、KEELREC 仍可写。

#include "keel/cli_ops.h"

#include <chrono>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

void TestValidateAndRec() {
    std::printf("validate and rec\n");
    const char* ok =
        "version: 1\n"
        "channels:\n"
        "  - name: c\n"
        "    payload_bytes: 8\n"
        "    delivery: latest\n"
        "components:\n"
        "  - name: a\n"
        "    process: p\n"
        "    outputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n";
    std::string error;
    CHECK(keel::cli::ValidateText(ok, &error) == 0);
    CHECK(keel::cli::ValidateText("version: 1\ntransport: quic\n", &error) == 3);
    const char* path = "/tmp/keel-gap-g.keelrec";
    const char bytes[] = "abcd";
    CHECK(keel::cli::WriteKeelRec(path, bytes, 4, &error));
    std::ifstream in(path, std::ios::binary);
    char magic[8] = {};
    in.read(magic, 7);
    CHECK(std::string(magic, 7) == "KEELREC");
    const char* mcap = "/tmp/keel-gap-g.mcap";
    CHECK(keel::cli::WriteMcap(mcap, "rec", bytes, 4, 1, &error));
    std::ifstream mcap_in(mcap, std::ios::binary);
    unsigned char head[6] = {};
    mcap_in.read(reinterpret_cast<char*>(head), 6);
    CHECK(head[0] == 0x89 && head[1] == 'M' && head[2] == 'C' && head[3] == 'A' && head[4] == 'P');
}

void TestEcho() {
    std::printf("echo\n");
    const std::string name = "gapgecho1";
    keel::ChannelOptions options;
    options.name = name;
    options.payload_bytes = 4;
    options.depth = 4;
    options.max_subscribers = 2;
    auto publisher = keel::Publisher::Create(options);
    CHECK(publisher.has_value());
    if (!publisher) return;
    std::thread publisher_thread([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        publisher->Publish("ECHO", 4);
    });
    std::string printed;
    const int echo = keel::cli::EchoOnce(name, 4, &printed);
    publisher_thread.join();
    CHECK(echo == 0);
    CHECK(printed.find("ECHO") != std::string::npos);
}

}  // namespace

int main() {
    TestValidateAndRec();
    TestEcho();
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_g_test ok\n");
    return 0;
}
