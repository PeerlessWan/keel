// Phase F：两个 SOME/IP 端点完成 Find/Offer、请求/响应、事件。畸形长度不越界。

#include "keel/net/someip.h"
#include "keel/net/udp.h"

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

void TestExchange() {
    std::printf("someip exchange\n");
    CHECK(keel::net::kSomeipSdPort == 30490);
    CHECK(keel::net::FixedSdPhase().repetitions == 3);
    keel::net::SomeipEndpoint server;
    server.service_id = 0x1234;
    server.method_id = 1;
    server.event_id = 0x8001;
    server.payload_bytes = 32;
    std::string error;
    CHECK(server.Start(&error));
    server.payload_bytes = 2000;
    CHECK(server.Start(&error));
    std::vector<std::vector<uint8_t>> tp;
    std::vector<uint8_t> big(2000, 0x5a);
    keel::net::SomeipHeader tp_header;
    tp_header.service_id = 0x1234;
    tp_header.method_id = 1;
    CHECK(keel::net::EncodeSomeipTp(tp_header, big.data(), big.size(), &tp));
    CHECK(tp.size() >= 2);
    keel::net::SomeipTpAssembly assembly;
    for (const auto& frame : tp) {
        CHECK(assembly.Push(frame.data(), frame.size()));
    }
    CHECK(assembly.complete);
    CHECK(assembly.bytes.size() == big.size());
    server.payload_bytes = 32;

    keel::net::UdpTransport left;
    keel::net::UdpTransport right;
    CHECK(left.Bind("127.0.0.1", 0, &error));
    CHECK(right.Bind("127.0.0.1", 0, &error));
    CHECK(left.Connect("127.0.0.1", right.local_port(), &error));
    CHECK(right.Connect("127.0.0.1", left.local_port(), &error));

    const uint8_t find = static_cast<uint8_t>(keel::net::SdEntry::kFind);
    const uint8_t offer = static_cast<uint8_t>(keel::net::SdEntry::kOffer);
    const uint8_t sub = static_cast<uint8_t>(keel::net::SdEntry::kSubscribe);
    keel::net::SomeipHeader sd;
    sd.service_id = 0xFFFF;
    sd.method_id = 0x8100;
    sd.type = keel::net::SomeipType::kNotification;
    std::vector<uint8_t> frame;
    std::vector<uint8_t> response;
    uint8_t sd_payload[24] = {};
    keel::net::StoreBe32(sd_payload + 4, 16);
    sd_payload[8] = find;
    CHECK(keel::net::EncodeSomeip(sd, sd_payload, sizeof sd_payload, &frame));
    CHECK(left.Send(frame.data(), frame.size()));
    uint8_t buf[1500];
    size_t n = 0;
    bool got = false;
    for (int i = 0; i < 50 && !got; ++i) {
        got = right.Receive(buf, sizeof buf, &n);
        if (!got) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    CHECK(got);
    sd_payload[8] = offer;
    CHECK(keel::net::EncodeSomeip(sd, sd_payload, sizeof sd_payload, &frame));
    CHECK(right.Send(frame.data(), frame.size()));
    CHECK(server.OnMessage(frame.data(), frame.size(), &response));
    CHECK(server.offered);
    sd_payload[8] = sub;
    CHECK(keel::net::EncodeSomeip(sd, sd_payload, sizeof sd_payload, &frame));
    CHECK(right.Send(frame.data(), frame.size()));
    CHECK(server.OnMessage(frame.data(), frame.size(), &response));
    CHECK(server.subscribed);
    sd_payload[8] = find;
    CHECK(keel::net::EncodeSomeip(sd, sd_payload, sizeof sd_payload, &frame));
    CHECK(server.OnMessage(frame.data(), frame.size(), &response));
    CHECK(!response.empty());

    keel::net::SomeipHeader req;
    req.service_id = 0x1234;
    req.method_id = 1;
    req.client_id = 7;
    req.session_id = 3;
    req.type = keel::net::SomeipType::kRequest;
    const char body[] = "ping";
    CHECK(keel::net::EncodeSomeip(req, body, 4, &frame));
    CHECK(server.OnMessage(frame.data(), frame.size(), &response));
    keel::net::SomeipHeader decoded;
    const uint8_t* payload = nullptr;
    size_t plen = 0;
    CHECK(keel::net::DecodeSomeip(response.data(), response.size(), &decoded, &payload, &plen));
    CHECK(decoded.type == keel::net::SomeipType::kResponse);
    CHECK(plen == 4);

    keel::net::SomeipHeader event = req;
    event.method_id = 0x8001;
    event.type = keel::net::SomeipType::kNotification;
    CHECK(keel::net::EncodeSomeip(event, body, 4, &frame));
    CHECK(server.OnMessage(frame.data(), frame.size(), &response));

    keel::net::SomeipHeader other = req;
    other.service_id = 0x9999;
    CHECK(keel::net::EncodeSomeip(other, body, 4, &frame));
    CHECK(!server.OnMessage(frame.data(), frame.size(), &response));
    CHECK(server.unknown_service >= 1);
    uint8_t short_frame[4] = {1, 2, 3, 4};
    CHECK(!server.OnMessage(short_frame, sizeof short_frame, &response));
    CHECK(server.bad_length >= 1);
}

void TestTwoProcess() {
    std::printf("someip two process\n");
    int fds[2] = {-1, -1};
    CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
    const pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        ::close(fds[0]);
        uint8_t buf[1500];
        const ssize_t n = ::read(fds[1], buf, sizeof buf);
        keel::net::SomeipEndpoint server;
        server.service_id = 0x1234;
        server.method_id = 1;
        server.event_id = 0x8001;
        server.payload_bytes = 32;
        std::vector<uint8_t> response;
        const bool ok = n > 0 && server.OnMessage(buf, static_cast<size_t>(n), &response);
        if (ok) {
            // 必须真的接住返回值：glibc 把 write() 标了 warn_unused_result，
            // 而 GCC 不接受 (void) 强转作为"我看到了"的证明（-Wunused-result
            // 是独立于 -Wunused-value 的检查），所以落到变量再 (void) 掉。
            const ssize_t written = ::write(fds[1], response.data(), response.size());
            (void)written;
        }
        ::close(fds[1]);
        ::_exit(ok ? 0 : 1);
    }
    ::close(fds[1]);
    keel::net::SomeipHeader req;
    req.service_id = 0x1234;
    req.method_id = 1;
    req.client_id = 7;
    req.session_id = 9;
    req.type = keel::net::SomeipType::kRequest;
    const char body[] = "ping";
    std::vector<uint8_t> frame;
    CHECK(keel::net::EncodeSomeip(req, body, 4, &frame));
    CHECK(::write(fds[0], frame.data(), frame.size()) == static_cast<ssize_t>(frame.size()));
    uint8_t buf[1500];
    const ssize_t n = ::read(fds[0], buf, sizeof buf);
    CHECK(n > 0);
    keel::net::SomeipHeader decoded;
    const uint8_t* payload = nullptr;
    size_t plen = 0;
    CHECK(keel::net::DecodeSomeip(buf, static_cast<size_t>(n), &decoded, &payload, &plen));
    CHECK(decoded.type == keel::net::SomeipType::kResponse);
    CHECK(plen == 4);
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ::close(fds[0]);
}

}  // namespace

int main() {
    TestExchange();
    TestTwoProcess();
    if (g_failures) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_f_test ok\n");
    return 0;
}
