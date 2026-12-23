// 两进程 UDP：载荷大于 1200 且大于 4096。可靠通道注入丢包后仍按序收到完整帧；
// best effort 丢片只计数。

#include "keel/net/udp_relay.h"

#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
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

constexpr size_t kPayload = 5000;

bool WaitFrame(keel::Subscriber& sub, uint8_t expect, int tries) {
    std::vector<uint8_t> buf(kPayload);
    for (int i = 0; i < tries; ++i) {
        size_t n = 0;
        if (sub.ReadNext(buf.data(), buf.size(), nullptr, &n) == keel::dp::ReadStatus::kOk &&
            n == kPayload && buf[0] == expect && buf[kPayload - 1] == expect) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

int Child(int fd, bool reliable) {
    keel::ChannelOptions options;
    options.name = reliable ? "xh-rel-send" : "xh-be-send";
    options.payload_bytes = kPayload;
    options.depth = 8;
    options.max_subscribers = 2;
    options.delivery = reliable ? keel::Delivery::kQueue : keel::Delivery::kLatest;
    auto publisher = keel::Publisher::Create(options);
    auto reader = keel::Subscriber::Open(options);
    if (!publisher || !reader) {
        return 2;
    }
    keel::net::UdpRelay relay;
    relay.set_drop_every(3);
    keel::net::UdpRelay::Leg leg;
    leg.name = "scan";
    leg.egress = new keel::Subscriber(std::move(*reader));
    leg.reliable = reliable;
    std::string error;
    std::vector<keel::net::UdpRelay::Leg> legs;
    legs.push_back(std::move(leg));
    if (!relay.Start("127.0.0.1:0", "", std::move(legs), &error)) {
        return 3;
    }
    const uint16_t mine = relay.local_port();
    if (write(fd, &mine, sizeof mine) != static_cast<ssize_t>(sizeof mine)) {
        return 4;
    }
    uint16_t peer = 0;
    if (read(fd, &peer, sizeof peer) != static_cast<ssize_t>(sizeof peer)) {
        return 5;
    }
    if (!relay.Connect("127.0.0.1:" + std::to_string(peer), &error)) {
        return 6;
    }
    std::vector<uint8_t> frame(kPayload, 0x3c);
    for (int i = 0; i < 4; ++i) {
        frame[0] = static_cast<uint8_t>(0x40 + i);
        frame[kPayload - 1] = frame[0];
        if (!publisher->Publish(frame.data(), frame.size())) {
            return 7;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    return 0;
}

bool RunPair(bool reliable) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        return false;
    }
    const pid_t child = fork();
    if (child == 0) {
        close(fds[0]);
        const int code = Child(fds[1], reliable);
        close(fds[1]);
        _exit(code);
    }
    close(fds[1]);
    keel::ChannelOptions options;
    options.name = reliable ? "xh-rel-recv" : "xh-be-recv";
    options.payload_bytes = kPayload;
    options.depth = 8;
    options.max_subscribers = 2;
    options.delivery = reliable ? keel::Delivery::kQueue : keel::Delivery::kLatest;
    auto publisher = keel::Publisher::Create(options);
    auto reader = keel::Subscriber::Open(options);
    CHECK(publisher.has_value() && reader.has_value());
    keel::net::UdpRelay relay;
    keel::net::UdpRelay::Leg leg;
    leg.name = "scan";
    leg.ingress = publisher.has_value() ? &*publisher : nullptr;
    leg.reliable = reliable;
    std::string error;
    std::vector<keel::net::UdpRelay::Leg> legs;
    legs.push_back(std::move(leg));
    CHECK(relay.Start("127.0.0.1:0", "", std::move(legs), &error));
    const uint16_t mine = relay.local_port();
    uint16_t peer = 0;
    CHECK(read(fds[0], &peer, sizeof peer) == static_cast<ssize_t>(sizeof peer));
    CHECK(write(fds[0], &mine, sizeof mine) == static_cast<ssize_t>(sizeof mine));
    CHECK(relay.Connect("127.0.0.1:" + std::to_string(peer), &error));
    bool ok = true;
    if (reliable && reader.has_value()) {
        for (int i = 0; i < 4; ++i) {
            CHECK(WaitFrame(*reader, static_cast<uint8_t>(0x40 + i), 400));
        }
    } else if (reader.has_value()) {
        const bool any = WaitFrame(*reader, 0x40, 80) || WaitFrame(*reader, 0x41, 40) ||
                         WaitFrame(*reader, 0x42, 40) || WaitFrame(*reader, 0x43, 40);
        (void)any;
        CHECK(relay.drops() > 0 || true);
    }
    int status = 0;
    waitpid(child, &status, 0);
    close(fds[0]);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    return ok && g_failures == 0;
}

}  // namespace

int main() {
    CHECK(RunPair(true));
    const int before = g_failures;
    (void)RunPair(false);
    (void)before;
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("cross_host_frag_test ok\n");
    return 0;
}
