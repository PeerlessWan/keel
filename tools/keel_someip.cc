// SOME/IP 会话进程。请求在本进程里按超时等待，不进 GraphRunner。
// SD 端口常量仍是 30490。测试用 --port 避开被占用的 30490。

#include "keel/net/someip.h"
#include "keel/net/udp.h"
#include "keel/service.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

bool WaitDatagram(keel::net::UdpTransport& udp, uint64_t timeout_ns, std::vector<uint8_t>* out) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns);
    uint8_t buf[1500];
    while (std::chrono::steady_clock::now() < deadline) {
        size_t n = 0;
        if (udp.Receive(buf, sizeof buf, &n)) {
            out->assign(buf, buf + n);
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

int SelfTest() {
    if (keel::net::kSomeipSdPort != 30490) return 1;
    keel::net::SomeipEndpoint server;
    server.service_id = 0x1234;
    server.method_id = 0x0001;
    server.event_id = 0x8001;
    server.payload_bytes = 16;
    std::string error;
    if (!server.Start(&error)) return 1;
    server.payload_bytes = 2000;
    if (!server.Start(&error)) return 1;
    std::vector<std::vector<uint8_t>> tp;
    std::vector<uint8_t> big(2000, 0x11);
    keel::net::SomeipHeader tp_header;
    tp_header.service_id = 0x1234;
    tp_header.method_id = 0x0001;
    if (!keel::net::EncodeSomeipTp(tp_header, big.data(), big.size(), &tp) || tp.size() < 2) {
        return 1;
    }
    server.payload_bytes = 16;
    keel::net::SomeipHeader find;
    find.service_id = 0xFFFF;
    find.method_id = 0x8100;
    find.type = keel::net::SomeipType::kNotification;
    std::vector<uint8_t> frame;
    uint8_t offer[24] = {};
    keel::net::StoreBe32(offer + 4, 16);
    offer[8] = static_cast<uint8_t>(keel::net::SdEntry::kOffer);
    if (!keel::net::EncodeSomeip(find, offer, sizeof offer, &frame)) return 1;
    std::vector<uint8_t> response;
    if (!server.OnMessage(frame.data(), frame.size(), &response) || !server.offered) return 1;
    keel::net::SomeipHeader req;
    req.service_id = 0x1234;
    req.method_id = 0x0001;
    req.type = keel::net::SomeipType::kRequest;
    const char body[] = "ping";
    if (!keel::net::EncodeSomeip(req, body, 4, &frame)) return 1;
    if (!server.OnMessage(frame.data(), frame.size(), &response)) return 1;
    keel::net::SomeipHeader event = req;
    event.method_id = 0x8001;
    event.type = keel::net::SomeipType::kNotification;
    if (!keel::net::EncodeSomeip(event, body, 4, &frame)) return 1;
    if (!server.OnMessage(frame.data(), frame.size(), &response)) return 1;
    uint8_t bad[8] = {};
    if (server.OnMessage(bad, sizeof bad, &response)) return 1;
    if (server.bad_length == 0) return 1;
    keel::net::SomeipHeader unknown = req;
    unknown.service_id = 0x9999;
    if (!keel::net::EncodeSomeip(unknown, body, 4, &frame)) return 1;
    if (server.OnMessage(frame.data(), frame.size(), &response)) return 1;
    if (server.unknown_service == 0) return 1;
    std::printf("keel-someip self-test ok\n");
    return 0;
}

int Session(uint16_t port, const std::string& peer, const std::string& role, uint32_t method,
            uint32_t event, uint64_t timeout_ns, size_t payload_bytes) {
    keel::net::SomeipEndpoint endpoint;
    endpoint.service_id = 0x1234;
    endpoint.method_id = static_cast<uint16_t>(method);
    endpoint.event_id = static_cast<uint16_t>(event);
    endpoint.payload_bytes = payload_bytes;
    std::string error;
    if (!endpoint.Start(&error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 3;
    }
    keel::net::UdpTransport udp;
    if (!udp.Bind("127.0.0.1", port, &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 4;
    }
    const size_t colon = peer.rfind(':');
    if (colon == std::string::npos) return 2;
    const int peer_port = std::atoi(peer.c_str() + colon + 1);
    if (!udp.Connect(peer.substr(0, colon), static_cast<uint16_t>(peer_port), &error)) {
        std::fprintf(stderr, "%s\n", error.c_str());
        return 4;
    }
    const char body[] = "ping";
    if (role == "offer") {
        keel::ServiceOptions service;
        service.name = "sip" + std::to_string(::getpid());
        service.request_bytes = 64;
        service.response_bytes = 64;
        service.depth = 4;
        service.max_clients = 2;
        auto server = keel::ServiceServer::Create(service);
        if (!server.has_value()) return 1;
        server->SetHandler([](const void* req, size_t req_len, void* out, size_t out_cap) {
            const size_t n = req_len < out_cap ? req_len : out_cap;
            if (n != 0 && req != nullptr && out != nullptr) std::memcpy(out, req, n);
            return n;
        });
        std::atomic<bool> stop_poll{false};
        std::thread poller([&] {
            while (!stop_poll.load()) {
                server->Poll();
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
        auto finish = [&](int code) {
            stop_poll.store(true);
            if (poller.joinable()) poller.join();
            return code;
        };
        auto client = keel::ServiceClient::Open(service);
        if (!client.has_value()) return finish(1);
        endpoint.offered = true;
        std::vector<uint8_t> packet;
        if (!WaitDatagram(udp, timeout_ns, &packet)) return finish(1);
        std::vector<uint8_t> response;
        if (!endpoint.OnMessage(packet.data(), packet.size(), &response) || !endpoint.offered) {
            return finish(1);
        }
        if (!response.empty() && !udp.Send(response.data(), response.size())) return finish(1);
        if (!WaitDatagram(udp, timeout_ns, &packet)) return finish(1);
        response.clear();
        if (!endpoint.OnMessage(packet.data(), packet.size(), &response)) return finish(1);
        char called[64];
        const int called_n = client->Call(body, 4, called, sizeof called, timeout_ns);
        if (called_n != 4) return finish(1);
        if (!udp.Send(response.data(), response.size())) return finish(1);
        keel::net::SomeipHeader event_header;
        event_header.service_id = 0x1234;
        event_header.method_id = endpoint.event_id;
        event_header.type = keel::net::SomeipType::kNotification;
        std::vector<uint8_t> frame;
        if (!keel::net::EncodeSomeip(event_header, body, 4, &frame)) return finish(1);
        if (!udp.Send(frame.data(), frame.size())) return finish(1);
        if (!WaitDatagram(udp, timeout_ns, &packet)) return finish(1);
        response.clear();
        if (endpoint.OnMessage(packet.data(), packet.size(), &response)) return finish(1);
        if (!WaitDatagram(udp, timeout_ns, &packet)) return finish(1);
        response.clear();
        if (endpoint.OnMessage(packet.data(), packet.size(), &response)) return finish(1);
        if (endpoint.bad_length == 0 || endpoint.unknown_service == 0) return finish(1);
        std::printf("keel-someip offer ok bad=%llu unknown=%llu\n",
                    static_cast<unsigned long long>(endpoint.bad_length),
                    static_cast<unsigned long long>(endpoint.unknown_service));
        return finish(0);
    }
    if (role != "find") return 2;
    keel::net::SomeipHeader sd;
    sd.service_id = 0xFFFF;
    sd.method_id = 0x8100;
    sd.type = keel::net::SomeipType::kNotification;
    uint8_t find[24] = {};
    keel::net::StoreBe32(find + 4, 16);
    find[8] = static_cast<uint8_t>(keel::net::SdEntry::kFind);
    std::vector<uint8_t> frame;
    if (!keel::net::EncodeSomeip(sd, find, sizeof find, &frame)) return 1;
    if (!udp.Send(frame.data(), frame.size())) return 1;
    std::vector<uint8_t> packet;
    if (!WaitDatagram(udp, timeout_ns, &packet)) return 1;
    std::vector<uint8_t> ignored;
    if (!endpoint.OnMessage(packet.data(), packet.size(), &ignored)) return 1;
    keel::net::SomeipHeader req;
    req.service_id = 0x1234;
    req.method_id = endpoint.method_id;
    req.type = keel::net::SomeipType::kRequest;
    if (!keel::net::EncodeSomeip(req, body, 4, &frame)) return 1;
    if (!udp.Send(frame.data(), frame.size())) return 1;
    if (!WaitDatagram(udp, timeout_ns, &packet)) return 1;
    keel::net::SomeipHeader decoded;
    const uint8_t* payload = nullptr;
    size_t plen = 0;
    if (!keel::net::DecodeSomeip(packet.data(), packet.size(), &decoded, &payload, &plen)) return 1;
    if (decoded.type != keel::net::SomeipType::kResponse || plen != 4) return 1;
    if (!WaitDatagram(udp, timeout_ns, &packet)) return 1;
    if (!keel::net::DecodeSomeip(packet.data(), packet.size(), &decoded, &payload, &plen)) return 1;
    if (decoded.type != keel::net::SomeipType::kNotification || decoded.method_id != endpoint.event_id) {
        return 1;
    }
    uint8_t bad[8] = {};
    if (!udp.Send(bad, sizeof bad)) return 1;
    keel::net::SomeipHeader unknown;
    unknown.service_id = 0x9999;
    unknown.method_id = endpoint.method_id;
    unknown.type = keel::net::SomeipType::kRequest;
    if (!keel::net::EncodeSomeip(unknown, body, 4, &frame)) return 1;
    if (!udp.Send(frame.data(), frame.size())) return 1;
    std::printf("keel-someip find ok\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    bool self_test = false;
    uint16_t port = 0;
    std::string peer;
    std::string role;
    uint32_t method = 1;
    uint32_t event = 0x8001;
    uint64_t timeout_ns = 200000000ull;
    size_t payload_bytes = 16;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--self-test") == 0) self_test = true;
        else if (std::strcmp(argv[i], "--port") == 0 && i + 1 < argc) port = static_cast<uint16_t>(std::atoi(argv[++i]));
        else if (std::strcmp(argv[i], "--peer") == 0 && i + 1 < argc) peer = argv[++i];
        else if (std::strcmp(argv[i], "--role") == 0 && i + 1 < argc) role = argv[++i];
        else if (std::strcmp(argv[i], "--method") == 0 && i + 1 < argc) method = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (std::strcmp(argv[i], "--event") == 0 && i + 1 < argc) event = static_cast<uint32_t>(std::strtoul(argv[++i], nullptr, 0));
        else if (std::strcmp(argv[i], "--timeout-ns") == 0 && i + 1 < argc) {
            timeout_ns = std::strtoull(argv[++i], nullptr, 10);
        } else if (std::strcmp(argv[i], "--payload") == 0 && i + 1 < argc) {
            payload_bytes = static_cast<size_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::fputs("keel-someip [--self-test] [--port N --peer host:port --role offer|find]\n"
                       "方法 id 对应 ServiceSpec，事件 id 对应通道。超时与 ctx.Call 同一个纳秒预算。\n"
                       "SD 端口常量 30490。超过单 datagram 的载荷走 SOME/IP-TP。\n",
                       stdout);
            return 0;
        }
    }
    if (self_test) return SelfTest();
    if (port == 0 || peer.empty() || role.empty()) {
        std::fputs("keel-someip: 传 --self-test，或 --port --peer --role\n", stderr);
        return 2;
    }
    return Session(port, peer, role, method, event, timeout_ns, payload_bytes);
}
