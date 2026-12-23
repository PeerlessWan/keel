// Phase C：UDP 回环与 YAML transport。默认构建不链接 ngtcp2。

#include "keel/net/udp.h"
#include "keel/yaml.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <chrono>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

bool Recv(keel::net::UdpTransport* udp, void* buf, size_t cap, size_t* n) {
    for (int i = 0; i < 50; ++i) {
        if (udp->Receive(buf, cap, n)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

void TestLoopback() {
    std::printf("udp loopback\n");
    keel::net::UdpTransport left;
    keel::net::UdpTransport right;
    std::string error;
    CHECK(left.Bind("127.0.0.1", 0, &error));
    CHECK(right.Bind("127.0.0.1", 0, &error));
    CHECK(left.Connect("127.0.0.1", right.local_port(), &error));
    CHECK(right.Connect("127.0.0.1", left.local_port(), &error));

    char small[64];
    std::memset(small, 0x11, sizeof small);
    CHECK(left.Send(small, sizeof small));
    char got[64];
    size_t n = 0;
    CHECK(Recv(&right, got, sizeof got, &n));
    CHECK(n == 64);
    CHECK(std::memcmp(got, small, 64) == 0);

    char big[4096];
    std::memset(big, 0x22, sizeof big);
    CHECK(right.Send(big, sizeof big));
    char back[4096];
    CHECK(Recv(&left, back, sizeof back, &n));
    CHECK(n == 4096);
    CHECK(std::memcmp(back, big, 4096) == 0);

    CHECK(!left.Send(big, 8193));
    CHECK(left.drops() >= 1);
}

void TestYamlTransport() {
    std::printf("yaml transport\n");
    const auto udp = keel::yaml::ParseDeployment(
        "version: 1\n"
        "transport:\n"
        "  kind: udp\n"
        "  bind: 127.0.0.1:15000\n"
        "  peer: 127.0.0.1:15001\n");
    CHECK(udp.ok);
    if (udp.ok) {
        CHECK(udp.deployment.graph.transport == keel::deploy::GraphSpec::TransportKind::kUdp);
        CHECK(udp.deployment.graph.udp_peer == "127.0.0.1:15001");
    }
    const auto shm = keel::yaml::ParseDeployment("version: 1\ntransport: shm\n");
    CHECK(shm.ok);
    const auto quic = keel::yaml::ParseDeployment("version: 1\ntransport: quic\n");
#if defined(KEEL_WITH_NGTCP2)
    CHECK(quic.ok);
#else
    CHECK(!quic.ok);
    bool mentioned = false;
    for (const auto& error : quic.errors) {
        if (error.message.find("未构建") != std::string::npos) {
            mentioned = true;
        }
    }
    CHECK(mentioned);
#endif
}

}  // namespace

int main() {
    TestLoopback();
    TestYamlTransport();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_c_test ok\n");
    return 0;
}
