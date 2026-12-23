// 两个进程经 UDP 转发 64 B 与 4 KB。转发线程不在 Step() 里。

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

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

bool WaitRead(keel::Subscriber& subscriber, void* out, size_t cap, size_t expect) {
    for (int i = 0; i < 200; ++i) {
        size_t n = 0;
        if (subscriber.ReadNext(out, cap, nullptr, &n) == keel::dp::ReadStatus::kOk && n == expect) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

int Child(int fd) {
    keel::ChannelOptions options;
    options.name = "gaprelay-send";
    options.payload_bytes = 4096;
    options.depth = 4;
    options.max_subscribers = 2;
    options.delivery = keel::Delivery::kQueue;
    options.header = true;
    auto publisher = keel::Publisher::Create(options);
    auto reader = keel::Subscriber::Open(options);
    if (!publisher || !reader) {
        return 2;
    }
    keel::net::UdpRelay relay;
    keel::net::UdpRelay::Leg leg;
    leg.name = "scan";
    leg.egress = new keel::Subscriber(std::move(*reader));
    std::string error;
    std::vector<keel::net::UdpRelay::Leg> legs;
    legs.push_back(std::move(leg));
    if (!relay.Start("127.0.0.1:0", "", std::move(legs), &error)) {
        std::printf("child start %s\n", error.c_str());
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
    char small[64];
    std::memset(small, 0x11, sizeof small);
    if (!publisher->Publish(small, sizeof small)) {
        return 7;
    }
    char big[4096];
    std::memset(big, 0x22, sizeof big);
    if (!publisher->Publish(big, sizeof big)) {
        return 8;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(800));
    return 0;
}

}  // namespace

int main() {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) {
        std::printf("socketpair failed\n");
        return 1;
    }
    const pid_t child = fork();
    if (child == 0) {
        close(fds[0]);
        const int code = Child(fds[1]);
        close(fds[1]);
        _exit(code);
    }
    close(fds[1]);
    keel::ChannelOptions options;
    options.name = "gaprelay-recv";
    options.payload_bytes = 4096;
    options.depth = 4;
    options.max_subscribers = 2;
    options.delivery = keel::Delivery::kQueue;
    options.header = true;
    auto publisher = keel::Publisher::Create(options);
    auto reader = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(reader.has_value());
    keel::net::UdpRelay relay;
    keel::net::UdpRelay::Leg leg;
    leg.name = "scan";
    leg.ingress = publisher.has_value() ? &*publisher : nullptr;
    std::string error;
    std::vector<keel::net::UdpRelay::Leg> legs;
    legs.push_back(std::move(leg));
    CHECK(relay.Start("127.0.0.1:0", "", std::move(legs), &error));
    const uint16_t mine = relay.local_port();
    uint16_t peer = 0;
    CHECK(read(fds[0], &peer, sizeof peer) == static_cast<ssize_t>(sizeof peer));
    CHECK(write(fds[0], &mine, sizeof mine) == static_cast<ssize_t>(sizeof mine));
    CHECK(relay.Connect("127.0.0.1:" + std::to_string(peer), &error));
    if (reader.has_value()) {
        char small[64];
        char big[4096];
        CHECK(WaitRead(*reader, small, sizeof small, 64));
        CHECK(small[0] == 0x11);
        CHECK(WaitRead(*reader, big, sizeof big, 4096));
        CHECK(big[0] == 0x22);
    }
    int status = 0;
    waitpid(child, &status, 0);
    close(fds[0]);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_c_relay_test ok drops=%llu\n",
                static_cast<unsigned long long>(relay.drops()));
    return 0;
}
