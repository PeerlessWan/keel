// QUIC / RDMA 跨机转发。形状与 UdpRelay 相同：读本地发布段，写入对端入站段。
// 不进 Step()。没有对端或没有设备时 Start 失败，测试按 77 跳过。

#pragma once

#include "keel/net/udp_relay.h"

#if defined(KEEL_WITH_NGTCP2)
#include "keel/net/quic.h"
#endif
#if defined(KEEL_WITH_RDMA)
#include "keel/net/rdma.h"
#endif

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace keel::net {

inline bool BuildRelayLegs(const deploy::GraphSpec& graph, runtime::Runtime& runtime,
                           std::vector<UdpRelay::Leg>* legs,
                           std::vector<std::unique_ptr<Subscriber>>* owned, std::string* error) {
    legs->clear();
    owned->clear();
    for (const deploy::ChannelSpec& channel : graph.channels) {
        bool output = false;
        bool input = false;
        for (const deploy::ComponentSpec& component : graph.components) {
            bool here = false;
            for (const std::string& process : runtime.BuiltProcesses()) {
                if (component.process == process) here = true;
            }
            if (!here) continue;
            for (const std::string& name : component.outputs) {
                if (name == channel.name) output = true;
            }
            for (const std::string& name : component.inputs) {
                if (name == channel.name) input = true;
            }
        }
        UdpRelay::Leg leg;
        leg.name = channel.name;
        if (output) {
            ChannelOptions options = ChannelOptionsFrom(channel);
            auto subscriber = Subscriber::Open(options);
            if (!subscriber.has_value()) {
                if (error != nullptr) {
                    *error = "转发打不开通道 " + channel.name;
                }
                return false;
            }
            owned->push_back(std::make_unique<Subscriber>(std::move(*subscriber)));
            leg.egress = owned->back().get();
        }
        if (input && !output) {
            for (const std::string& process : runtime.BuiltProcesses()) {
                Context* ctx = runtime.context_for(process);
                if (ctx == nullptr) {
                    continue;
                }
                Publisher* publisher = ctx->publisher(channel.name.c_str());
                if (publisher != nullptr) {
                    leg.ingress = publisher;
                    break;
                }
            }
        }
        leg.reliable = channel.delivery == deploy::Delivery::kQueue ||
                       (channel.has_qos && channel.qos.reliability == keel::Reliability::kReliable);
        if (leg.ingress != nullptr || leg.egress != nullptr) {
            legs->push_back(leg);
        }
    }
    return true;
}

inline void PackFrame(const std::string& name, const uint8_t* payload, size_t n,
                      std::vector<uint8_t>* frame) {
    frame->assign(2 + name.size() + 4 + n, 0);
    (*frame)[0] = static_cast<uint8_t>(name.size());
    (*frame)[1] = static_cast<uint8_t>(name.size() >> 8);
    std::memcpy(frame->data() + 2, name.data(), name.size());
    const uint32_t len = static_cast<uint32_t>(n);
    std::memcpy(frame->data() + 2 + name.size(), &len, 4);
    if (n != 0) {
        std::memcpy(frame->data() + 2 + name.size() + 4, payload, n);
    }
}

inline bool UnpackAndPublish(const std::vector<uint8_t>& buf, std::vector<UdpRelay::Leg>* legs) {
    if (buf.size() < 6) {
        return false;
    }
    const uint16_t name_len = static_cast<uint16_t>(buf[0] | (buf[1] << 8));
    if (buf.size() < static_cast<size_t>(2 + name_len + 4)) {
        return false;
    }
    const std::string name(reinterpret_cast<const char*>(buf.data() + 2), name_len);
    uint32_t len = 0;
    std::memcpy(&len, buf.data() + 2 + name_len, 4);
    if (buf.size() < static_cast<size_t>(2 + name_len + 4 + len)) {
        return false;
    }
    for (UdpRelay::Leg& leg : *legs) {
        if (leg.ingress != nullptr && leg.name == name) {
            (void)leg.ingress->PublishPadded(buf.data() + 2 + name_len + 4, len);
        }
    }
    return true;
}

class QuicRelay {
public:
    ~QuicRelay() { Stop(); }

    bool Start(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::string* error) {
#if !defined(KEEL_WITH_NGTCP2)
        (void)graph;
        (void)runtime;
        if (error != nullptr) {
            *error = "没有 QUIC 对端";
        }
        return false;
#else
        if (graph.udp_peer.empty()) {
            if (error != nullptr) {
                *error = "没有 QUIC 对端";
            }
            return false;
        }
        if (!BuildRelayLegs(graph, runtime, &legs_, &owned_, error)) {
            return false;
        }
        if (!link_.Open(graph.udp_bind, graph.udp_peer, error)) {
            return false;
        }
        stop_.store(false);
        thread_ = std::thread([this] { Loop(); });
        return true;
#endif
    }

    void Stop() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
#if defined(KEEL_WITH_NGTCP2)
        link_.Close();
#endif
        owned_.clear();
        legs_.clear();
    }

private:
    void Loop() {
#if defined(KEEL_WITH_NGTCP2)
        while (!stop_.load(std::memory_order_acquire)) {
            for (UdpRelay::Leg& leg : legs_) {
                if (leg.egress == nullptr) {
                    continue;
                }
                std::vector<uint8_t> payload(leg.egress->payload_bytes());
                size_t n = 0;
                if (leg.egress->ReadNext(payload.data(), payload.size(), nullptr, &n) !=
                    dp::ReadStatus::kOk) {
                    continue;
                }
                const size_t overhead = 24 + leg.name.size();
                const size_t chunk_cap = 1200 > overhead ? 1200 - overhead : 1;
                const uint16_t frag_count =
                    static_cast<uint16_t>(n == 0 ? 1 : (n + chunk_cap - 1) / chunk_cap);
                const uint64_t seq = ++next_seq_;
                const bool datagram = leg.egress->delivery() != Delivery::kQueue;
                for (uint16_t i = 0; i < frag_count; ++i) {
                    const size_t off = static_cast<size_t>(i) * chunk_cap;
                    const size_t chunk = n == 0 ? 0 : std::min(chunk_cap, n - off);
                    std::vector<uint8_t> frame(overhead + chunk);
                    frame[0] = 'K';
                    frame[1] = 'F';
                    frame[2] = 0;
                    frame[3] = datagram ? 0 : 1;
                    frame[4] = static_cast<uint8_t>(leg.name.size());
                    frame[5] = static_cast<uint8_t>(leg.name.size() >> 8);
                    std::memcpy(frame.data() + 6, leg.name.data(), leg.name.size());
                    size_t at = 6 + leg.name.size();
                    for (int b = 0; b < 8; ++b) {
                        frame[at + static_cast<size_t>(b)] = static_cast<uint8_t>(seq >> (8 * b));
                    }
                    frame[at + 8] = static_cast<uint8_t>(i);
                    frame[at + 9] = static_cast<uint8_t>(i >> 8);
                    frame[at + 10] = static_cast<uint8_t>(frag_count);
                    frame[at + 11] = static_cast<uint8_t>(frag_count >> 8);
                    const uint32_t total = static_cast<uint32_t>(n);
                    for (int b = 0; b < 4; ++b) {
                        frame[at + 12 + static_cast<size_t>(b)] =
                            static_cast<uint8_t>(total >> (8 * b));
                    }
                    frame[at + 16] = static_cast<uint8_t>(chunk);
                    frame[at + 17] = static_cast<uint8_t>(chunk >> 8);
                    if (chunk != 0) {
                        std::memcpy(frame.data() + at + 18, payload.data() + off, chunk);
                    }
                    std::string error;
                    (void)link_.Send(frame.data(), frame.size(), datagram, &error);
                }
            }
            std::vector<uint8_t> incoming;
            if (!link_.Receive(&incoming)) {
                bool waited = false;
                for (UdpRelay::Leg& leg : legs_) {
                    if (leg.egress != nullptr) {
                        (void)leg.egress->WaitNotify(20000000ull);
                        waited = true;
                        break;
                    }
                }
                if (!waited) {
                    std::this_thread::yield();
                }
                continue;
            }
            HandleQuicFrame(incoming);
        }
#endif
    }

    void HandleQuicFrame(const std::vector<uint8_t>& buf) {
        if (buf.size() >= 6 && (buf[0] != 'K' || buf[1] != 'F')) {
            (void)UnpackAndPublish(buf, &legs_);
            return;
        }
        if (buf.size() < 24) {
            return;
        }
        const uint16_t name_len = static_cast<uint16_t>(buf[4] | (buf[5] << 8));
        if (buf.size() < static_cast<size_t>(24 + name_len)) {
            return;
        }
        const std::string name(reinterpret_cast<const char*>(buf.data() + 6), name_len);
        uint64_t seq = 0;
        for (int b = 0; b < 8; ++b) {
            seq |= static_cast<uint64_t>(buf[6 + name_len + b]) << (8 * b);
        }
        const uint16_t frag_index =
            static_cast<uint16_t>(buf[6 + name_len + 8] | (buf[6 + name_len + 9] << 8));
        const uint16_t frag_count =
            static_cast<uint16_t>(buf[6 + name_len + 10] | (buf[6 + name_len + 11] << 8));
        uint32_t total = 0;
        for (int b = 0; b < 4; ++b) {
            total |= static_cast<uint32_t>(buf[6 + name_len + 12 + b]) << (8 * b);
        }
        const uint16_t chunk =
            static_cast<uint16_t>(buf[6 + name_len + 16] | (buf[6 + name_len + 17] << 8));
        if (buf.size() < static_cast<size_t>(24 + name_len + chunk) || frag_count == 0) {
            return;
        }
        const std::string key = name + "#" + std::to_string(seq);
        auto& parts = quic_parts_[key];
        parts[frag_index].assign(buf.begin() + static_cast<std::ptrdiff_t>(24 + name_len),
                                 buf.begin() + static_cast<std::ptrdiff_t>(24 + name_len + chunk));
        if (parts.size() != frag_count) {
            if ((buf[3] & 1) == 0) {
                return;
            }
            return;
        }
        std::vector<uint8_t> payload;
        for (uint16_t i = 0; i < frag_count; ++i) {
            const auto it = parts.find(i);
            if (it == parts.end()) {
                return;
            }
            payload.insert(payload.end(), it->second.begin(), it->second.end());
        }
        payload.resize(total);
        for (UdpRelay::Leg& leg : legs_) {
            if (leg.ingress != nullptr && leg.name == name) {
                (void)leg.ingress->PublishPadded(payload.data(), payload.size());
            }
        }
        quic_parts_.erase(key);
    }

#if defined(KEEL_WITH_NGTCP2)
    QuicLink link_;
#endif
    std::vector<UdpRelay::Leg> legs_;
    std::vector<std::unique_ptr<Subscriber>> owned_;
    std::thread thread_;
    std::atomic<bool> stop_{true};
    uint64_t next_seq_ = 0;
    std::map<std::string, std::map<uint16_t, std::vector<uint8_t>>> quic_parts_;
};

class RdmaRelay {
public:
    ~RdmaRelay() { Stop(); }

    bool Start(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::string* error) {
#if !defined(KEEL_WITH_RDMA)
        (void)graph;
        (void)runtime;
        if (error != nullptr) {
            *error = "没有 RDMA 设备";
        }
        return false;
#else
        if (!BuildRelayLegs(graph, runtime, &legs_, &owned_, error)) {
            return false;
        }
        if (!link_.Open(graph.udp_bind, graph.udp_peer, error)) {
            return false;
        }
        stop_.store(false);
        thread_ = std::thread([this] { Loop(); });
        return true;
#endif
    }

    void Stop() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
#if defined(KEEL_WITH_RDMA)
        link_.Close();
#endif
        owned_.clear();
        legs_.clear();
    }

private:
    void Loop() {
#if defined(KEEL_WITH_RDMA)
        while (!stop_.load(std::memory_order_acquire)) {
            for (UdpRelay::Leg& leg : legs_) {
                if (leg.egress == nullptr) {
                    continue;
                }
                uint8_t payload[65536];
                size_t n = 0;
                if (leg.egress->ReadNext(payload, sizeof payload, nullptr, &n) !=
                    dp::ReadStatus::kOk) {
                    continue;
                }
                std::vector<uint8_t> frame;
                PackFrame(leg.name, payload, n, &frame);
                std::string error;
                (void)link_.Send(frame.data(), frame.size(), &error);
            }
            std::vector<uint8_t> incoming;
            if (!link_.Receive(&incoming)) {
                bool waited = false;
                for (UdpRelay::Leg& leg : legs_) {
                    if (leg.egress != nullptr) {
                        (void)leg.egress->WaitNotify(20000000ull);
                        waited = true;
                        break;
                    }
                }
                if (!waited) {
                    std::this_thread::yield();
                }
                continue;
            }
            (void)UnpackAndPublish(incoming, &legs_);
        }
#endif
    }

#if defined(KEEL_WITH_RDMA)
    RdmaLink link_;
#endif
    std::vector<UdpRelay::Leg> legs_;
    std::vector<std::unique_ptr<Subscriber>> owned_;
    std::thread thread_;
    std::atomic<bool> stop_{true};
};

}  // namespace keel::net
