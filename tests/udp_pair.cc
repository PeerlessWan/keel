// 两台机器之间的 UDP 往返和 1 秒计数。不和 DDS 比，也不是目录里的 QUIC 跨机指标。
// 没有参数时退出 77，避免 ctest 在单机上误听端口。

#include "keel/net/udp.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

constexpr uint32_t kMagic = 0x3155504Bu;
constexpr uint32_t kPing = 1;
constexpr uint32_t kFlood = 2;
constexpr uint32_t kStop = 3;

int g_failures = 0;

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch())
                                      .count());
}

void Fail(const char* what) {
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

bool Arg(int argc, char** argv, const char* key, std::string* out) {
    const std::string prefix = std::string(key) + "=";
    for (int i = 1; i < argc; ++i) {
        const std::string text(argv[i]);
        if (text == key && i + 1 < argc) {
            *out = argv[i + 1];
            return true;
        }
        if (text.compare(0, prefix.size(), prefix) == 0) {
            *out = text.substr(prefix.size());
            return true;
        }
    }
    return false;
}

bool Split(const std::string& text, std::string* host, uint16_t* port) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0) {
        return false;
    }
    *host = text.substr(0, colon);
    const int parsed = std::atoi(text.c_str() + colon + 1);
    if (parsed <= 0 || parsed > 65535) {
        return false;
    }
    *port = static_cast<uint16_t>(parsed);
    return true;
}

void WriteHeader(uint8_t* buf, uint32_t kind, uint64_t stamp) {
    std::memcpy(buf, &kMagic, 4);
    std::memcpy(buf + 4, &kind, 4);
    std::memcpy(buf + 8, &stamp, 8);
}

bool ReadHeader(const uint8_t* buf, size_t n, uint32_t* kind, uint64_t* stamp) {
    if (n < 16) {
        return false;
    }
    uint32_t magic = 0;
    std::memcpy(&magic, buf, 4);
    if (magic != kMagic) {
        return false;
    }
    std::memcpy(kind, buf + 4, 4);
    std::memcpy(stamp, buf + 8, 8);
    return true;
}

bool Recv(keel::net::UdpTransport& udp, uint8_t* buf, size_t cap, size_t* n, uint64_t deadline) {
    while (NowNs() < deadline) {
        if (udp.Receive(buf, cap, n)) {
            return true;
        }
    }
    return false;
}

uint64_t Percentile(std::vector<uint64_t>* v, double q) {
    if (v->empty()) {
        return 0;
    }
    std::sort(v->begin(), v->end());
    const size_t i = static_cast<size_t>(q * static_cast<double>(v->size() - 1));
    return (*v)[i];
}

int Listen(keel::net::UdpTransport& udp) {
    uint8_t buf[keel::net::UdpTransport::kMaxDatagram];
    uint64_t floods = 0;
    for (;;) {
        size_t n = 0;
        if (!udp.Receive(buf, sizeof buf, &n)) {
            continue;
        }
        uint32_t kind = 0;
        uint64_t stamp = 0;
        if (!ReadHeader(buf, n, &kind, &stamp)) {
            continue;
        }
        if (kind == kPing) {
            udp.Send(buf, n);
        } else if (kind == kFlood) {
            ++floods;
        } else if (kind == kStop) {
            WriteHeader(buf, kStop, floods);
            udp.Send(buf, n);
            std::printf("udp_listen floods=%llu\n", static_cast<unsigned long long>(floods));
            return 0;
        }
    }
}

int Ping(keel::net::UdpTransport& udp, size_t bytes, double seconds, const std::string& tag) {
    std::vector<uint8_t> payload(bytes, 0);
    uint8_t buf[keel::net::UdpTransport::kMaxDatagram];
    std::vector<uint64_t> samples;
    const uint64_t start = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    uint64_t sent = 0;
    uint64_t next = start;
    while (NowNs() < deadline) {
        const uint64_t now = NowNs();
        if (now < next) {
            continue;
        }
        next += 1000000ull;
        WriteHeader(payload.data(), kPing, now);
        if (!udp.Send(payload.data(), payload.size())) {
            continue;
        }
        ++sent;
        size_t n = 0;
        if (!Recv(udp, buf, sizeof buf, &n, now + 20000000ull)) {
            continue;
        }
        uint32_t kind = 0;
        uint64_t stamp = 0;
        const uint64_t back = NowNs();
        if (ReadHeader(buf, n, &kind, &stamp) && kind == kPing && back >= stamp) {
            samples.push_back(back - stamp);
        }
    }
    const uint64_t lost = sent > samples.size() ? sent - samples.size() : 0;
    std::printf(
        "udp_rtt tag=%s bytes=%zu samples=%llu p50_us=%.3f p99_us=%.3f sent=%llu got=%llu lost=%llu\n",
        tag.c_str(), bytes, static_cast<unsigned long long>(samples.size()),
        static_cast<double>(Percentile(&samples, 0.50)) / 1000.0,
        static_cast<double>(Percentile(&samples, 0.99)) / 1000.0,
        static_cast<unsigned long long>(sent), static_cast<unsigned long long>(samples.size()),
        static_cast<unsigned long long>(lost));
    if (samples.empty()) {
        std::printf("SKIP need=route\n");
        return 77;
    }
    return 0;
}

int Flood(keel::net::UdpTransport& udp, size_t bytes, double seconds, const std::string& tag) {
    std::vector<uint8_t> payload(bytes, 0);
    WriteHeader(payload.data(), kFlood, 0);
    uint8_t buf[keel::net::UdpTransport::kMaxDatagram];
    const uint64_t start = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    uint64_t sent = 0;
    while (NowNs() < deadline) {
        for (int n = 0; n < 128; ++n) {
            if (udp.Send(payload.data(), payload.size())) {
                ++sent;
            }
        }
    }
    const uint64_t wall = NowNs() - start;
    WriteHeader(payload.data(), kStop, 0);
    uint64_t observed = 0;
    bool got = false;
    for (int attempt = 0; attempt < 20 && !got; ++attempt) {
        if (!udp.Send(payload.data(), payload.size())) {
            continue;
        }
        size_t n = 0;
        if (!Recv(udp, buf, sizeof buf, &n, NowNs() + 50000000ull)) {
            continue;
        }
        uint32_t kind = 0;
        if (ReadHeader(buf, n, &kind, &observed) && kind == kStop) {
            got = true;
        }
    }
    const double wall_s = wall > 0 ? static_cast<double>(wall) / 1e9 : seconds;
    const uint64_t lost = got && sent > observed ? sent - observed : sent;
    std::printf(
        "udp_flood tag=%s bytes=%zu seconds=%.3f published=%llu observed=%llu lost=%llu "
        "recv_per_s=%.0f\n",
        tag.c_str(), bytes, wall_s, static_cast<unsigned long long>(sent),
        static_cast<unsigned long long>(observed), static_cast<unsigned long long>(got ? lost : sent),
        got ? static_cast<double>(observed) / wall_s : 0.0);
    if (!got || observed == 0) {
        std::printf("SKIP need=route\n");
        return 77;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::string role, bind_host, peer, tag;
    if (!Arg(argc, argv, "--role", &role)) {
        std::printf("SKIP need=args\n");
        return 77;
    }
    if (!Arg(argc, argv, "--bind", &bind_host) || !Arg(argc, argv, "--peer", &peer)) {
        Fail("bind/peer");
        return 2;
    }
    if (!Arg(argc, argv, "--tag", &tag)) {
        tag = "pair";
    }
    std::string port_text, bytes_text, seconds_text;
    if (!Arg(argc, argv, "--port", &port_text)) {
        Fail("port");
        return 2;
    }
    const int port = std::atoi(port_text.c_str());
    size_t bytes = 64;
    double seconds = 2;
    if (Arg(argc, argv, "--bytes", &bytes_text)) {
        bytes = static_cast<size_t>(std::atoi(bytes_text.c_str()));
    }
    if (Arg(argc, argv, "--seconds", &seconds_text)) {
        seconds = std::atof(seconds_text.c_str());
    }
    if (port <= 0 || port > 65535 || bytes < 16 || bytes > 4096 || seconds <= 0) {
        Fail("range");
        return 2;
    }
    std::string peer_host;
    uint16_t peer_port = 0;
    if (!Split(peer, &peer_host, &peer_port)) {
        Fail("peer");
        return 2;
    }
    keel::net::UdpTransport udp;
    std::string error;
    if (!udp.Bind(bind_host, static_cast<uint16_t>(port), &error) ||
        !udp.Connect(peer_host, peer_port, &error)) {
        std::printf("FAIL %s\n", error.c_str());
        return 1;
    }
    if (role == "listen") {
        return Listen(udp);
    }
    if (role == "ping") {
        return Ping(udp, bytes, seconds, tag);
    }
    if (role == "flood") {
        return Flood(udp, bytes, seconds, tag);
    }
    Fail("role");
    return 2;
}
