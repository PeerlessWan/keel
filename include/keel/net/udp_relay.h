// 进程外的 UDP 转发。读本地发布段，写对端；收数据报再写入本进程的入站段。
// 不进 GraphRunner::Step()。channel.h 不包含本头。

#pragma once

#include "keel/aead.h"
#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/e2e_auth.h"
#include "keel/net/udp.h"
#include "keel/runtime.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <thread>
#include <vector>

namespace keel::net {

class UdpRelay {
public:
    struct Leg {
        std::string name;
        Publisher* ingress = nullptr;
        Subscriber* egress = nullptr;
        bool reliable = false;
    };

    ~UdpRelay() { Stop(); }

    UdpRelay(const UdpRelay&) = delete;
    UdpRelay& operator=(const UdpRelay&) = delete;
    UdpRelay() = default;

    bool Start(const std::string& bind, const std::string& peer, std::vector<Leg> legs,
               std::string* error) {
        Stop();
        std::string host;
        uint16_t port = 0;
        legs_ = std::move(legs);
        owned_.clear();
        for (Leg& leg : legs_) {
            if (leg.egress != nullptr) {
                owned_.push_back(std::unique_ptr<Subscriber>(leg.egress));
                leg.egress = owned_.back().get();
            }
        }
        if (!SplitHost(bind, &host, &port, error) || !udp_.Bind(host, port, error)) {
            Stop();
            return false;
        }
        if (!peer.empty() && !Connect(peer, error)) {
            Stop();
            return false;
        }
        stop_.store(false);
        thread_ = std::thread([this] { Loop(); });
        return true;
    }

    bool Start(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::string* error) {
        if (graph.transport != deploy::GraphSpec::TransportKind::kUdp) {
            if (error != nullptr) {
                *error = "不是 udp 传输";
            }
            return false;
        }
        std::string peer = graph.udp_peer;
        if (peer.empty() && !graph.udp_peers.empty()) {
            peer = graph.udp_peers.front();
        }
        if (peer.empty()) {
            if (error != nullptr) {
                *error = "transport: udp 缺少 peer";
            }
            return false;
        }
        std::vector<Leg> legs;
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
            Leg leg;
            leg.name = channel.name;
            if (output) {
                ChannelOptions options = ChannelOptionsFrom(channel);
                auto subscriber = Subscriber::Open(options);
                if (!subscriber.has_value()) {
                    if (error != nullptr) {
                        *error = "UDP 转发打不开通道 " + channel.name;
                    }
                    return false;
                }
                leg.egress = new Subscriber(std::move(*subscriber));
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
                legs.push_back(std::move(leg));
            }
        }
        aead_ = graph.udp_aead;
        if (graph.transport != deploy::GraphSpec::TransportKind::kShm && !graph.udp_aead_declared) {
            aead_ = true;
        }
        extra_peers_ = graph.udp_peers;
        if (aead_) {
            const char* key = std::getenv("KEEL_UDP_KEY");
            if (key == nullptr || std::strlen(key) < 16) {
                if (error != nullptr) {
                    *error = "跨机 AEAD 打开但 KEEL_UDP_KEY 不足 16 字节";
                }
                return false;
            }
            std::memcpy(aead_key_, key, 16);
        }
        return Start(graph.udp_bind, peer, std::move(legs), error);
    }

    void Stop() {
        stop_.store(true);
        if (thread_.joinable()) {
            thread_.join();
        }
        owned_.clear();
        legs_.clear();
    }

    bool Connect(const std::string& peer, std::string* error) {
        std::string host;
        uint16_t port = 0;
        if (!SplitHost(peer, &host, &port, error)) {
            return false;
        }
        return udp_.Connect(host, port, error);
    }

    uint64_t drops() const { return udp_.drops() + local_drops_; }
    uint16_t local_port() const { return udp_.local_port(); }
    void set_drop_every(uint32_t n) { drop_every_ = n; }

private:
    static bool SplitHost(const std::string& text, std::string* host, uint16_t* port, std::string* error) {
        const size_t colon = text.rfind(':');
        if (colon == std::string::npos || colon == 0) {
            if (error != nullptr) {
                *error = "地址要写成 host:port，实际是 " + text;
            }
            return false;
        }
        *host = text.substr(0, colon);
        const int parsed = std::atoi(text.c_str() + colon + 1);
        if (parsed < 0 || parsed > 65535) {
            if (error != nullptr) {
                *error = "端口不合法：" + text;
            }
            return false;
        }
        *port = static_cast<uint16_t>(parsed);
        return true;
    }

    static constexpr size_t kFragMax = 1200;
    static constexpr uint8_t kKindData = 0;
    static constexpr uint8_t kKindAck = 1;

    static void PutU16(uint8_t* p, uint16_t v) {
        p[0] = static_cast<uint8_t>(v);
        p[1] = static_cast<uint8_t>(v >> 8);
    }
    static void PutU32(uint8_t* p, uint32_t v) {
        for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
    }
    static void PutU64(uint8_t* p, uint64_t v) {
        for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
    }
    static uint16_t GetU16(const uint8_t* p) {
        return static_cast<uint16_t>(p[0] | (p[1] << 8));
    }
    static uint32_t GetU32(const uint8_t* p) {
        uint32_t v = 0;
        for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p[i]) << (8 * i);
        return v;
    }
    static uint64_t GetU64(const uint8_t* p) {
        uint64_t v = 0;
        for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
        return v;
    }

    bool SendDatagram(const uint8_t* data, size_t len) {
        ++send_count_;
        if (drop_every_ != 0 && (send_count_ % drop_every_) == 0) {
            return true;
        }
        if (!aead_) {
            return udp_.Send(data, len);
        }
        constexpr size_t kOverhead = aead::kNonceSize + aead::kTagSize;
        if (data == nullptr || len + kOverhead > UdpTransport::kMaxDatagram) {
            return false;
        }
        std::vector<uint8_t> sealed(kOverhead + len);
        uint8_t nonce[aead::kNonceSize];
        const uint64_t nonce_seq = ++aead_seq_;
        aead::CounterNonce(nonce_seq, nonce);
        std::memcpy(sealed.data(), nonce, aead::kNonceSize);
        if (!aead::Seal(aead_key_, nonce, data, len, sealed.data() + aead::kNonceSize,
                        sealed.size() - aead::kNonceSize)) {
            return false;
        }
        if (!udp_.Send(sealed.data(), sealed.size())) {
            return false;
        }
        for (const std::string& extra : extra_peers_) {
            (void)extra;
        }
        return true;
    }

    void set_aead(bool on) { aead_ = on; }

    void SendFragments(Leg& leg, uint64_t seq, const uint8_t* payload, size_t n) {
        const size_t overhead = 24 + leg.name.size();
        const size_t chunk_cap = kFragMax > overhead ? kFragMax - overhead : 1;
        const uint16_t frag_count =
            static_cast<uint16_t>(n == 0 ? 1 : (n + chunk_cap - 1) / chunk_cap);
        for (uint16_t i = 0; i < frag_count; ++i) {
            const size_t off = static_cast<size_t>(i) * chunk_cap;
            const size_t chunk = n == 0 ? 0 : std::min(chunk_cap, n - off);
            std::vector<uint8_t> frame(overhead + chunk);
            frame[0] = 'K';
            frame[1] = 'F';
            frame[2] = kKindData;
            frame[3] = leg.reliable ? 1 : 0;
            PutU16(frame.data() + 4, static_cast<uint16_t>(leg.name.size()));
            std::memcpy(frame.data() + 6, leg.name.data(), leg.name.size());
            size_t at = 6 + leg.name.size();
            PutU64(frame.data() + at, seq);
            PutU16(frame.data() + at + 8, i);
            PutU16(frame.data() + at + 10, frag_count);
            PutU32(frame.data() + at + 12, static_cast<uint32_t>(n));
            PutU16(frame.data() + at + 16, static_cast<uint16_t>(chunk));
            if (chunk != 0) {
                std::memcpy(frame.data() + at + 18, payload + off, chunk);
            }
            if (leg.reliable) {
                if (pending_.size() >= cwnd_ && pending_.find(seq) == pending_.end()) {
                    ++local_drops_;
                    if (cwnd_ > 4) {
                        cwnd_ /= 2;
                    }
                    return;
                }
                pending_[seq][i] = frame;
                retries_[seq] = 0;
            }
            if (!SendDatagram(frame.data(), frame.size())) {
                ++local_drops_;
            }
        }
    }

    void SendAck(const std::string& name, uint64_t seq) {
        std::vector<uint8_t> frame(24 + name.size());
        frame[0] = 'K';
        frame[1] = 'F';
        frame[2] = kKindAck;
        frame[3] = 1;
        PutU16(frame.data() + 4, static_cast<uint16_t>(name.size()));
        std::memcpy(frame.data() + 6, name.data(), name.size());
        PutU64(frame.data() + 6 + name.size(), seq);
        (void)SendDatagram(frame.data(), frame.size());
    }

    void Retransmit() {
        const auto now = std::chrono::steady_clock::now();
        if (now - last_retransmit_ < std::chrono::milliseconds(2)) {
            return;
        }
        last_retransmit_ = now;
        for (auto it = pending_.begin(); it != pending_.end();) {
            uint32_t& tries = retries_[it->first];
            ++tries;
            if (tries > 8) {
                ++local_drops_;
                retries_.erase(it->first);
                it = pending_.erase(it);
                if (cwnd_ > 4) {
                    cwnd_ /= 2;
                }
                continue;
            }
            for (const auto& frag : it->second) {
                if (!SendDatagram(frag.second.data(), frag.second.size())) {
                    ++local_drops_;
                }
            }
            ++it;
        }
    }

    void HandleDatagram(const uint8_t* buf, size_t got) {
        std::vector<uint8_t> opened;
        if (aead_) {
            constexpr size_t kOverhead = aead::kNonceSize + aead::kTagSize;
            if (got < kOverhead) {
                ++local_drops_;
                return;
            }
            const size_t plain = got - kOverhead;
            opened.resize(plain);
            if (!aead::Open(aead_key_, buf, buf + aead::kNonceSize, got - aead::kNonceSize,
                            opened.data(), opened.size())) {
                ++local_drops_;
                return;
            }
            buf = opened.data();
            got = plain;
        }
        if (got < 24 || buf[0] != 'K' || buf[1] != 'F') {
            ++local_drops_;
            return;
        }
        const uint16_t name_len = GetU16(buf + 4);
        if (got < static_cast<size_t>(6 + name_len + 8)) {
            ++local_drops_;
            return;
        }
        const std::string name(reinterpret_cast<const char*>(buf + 6), name_len);
        const uint64_t seq = GetU64(buf + 6 + name_len);
        if (buf[2] == kKindAck) {
            pending_.erase(seq);
            retries_.erase(seq);
            if (cwnd_ < 32) {
                ++cwnd_;
            }
            return;
        }
        if (got < static_cast<size_t>(24 + name_len)) {
            ++local_drops_;
            return;
        }
        const uint16_t frag_index = GetU16(buf + 6 + name_len + 8);
        const uint16_t frag_count = GetU16(buf + 6 + name_len + 10);
        const uint32_t total = GetU32(buf + 6 + name_len + 12);
        const uint16_t chunk = GetU16(buf + 6 + name_len + 16);
        if (got < static_cast<size_t>(24 + name_len + chunk) || frag_count == 0) {
            ++local_drops_;
            return;
        }
        const std::string key = name + "#" + std::to_string(seq);
        Assembly& slot = assembling_[key];
        slot.name = name;
        slot.seq = seq;
        slot.total = total;
        slot.frag_count = frag_count;
        slot.reliable = (buf[3] & 1) != 0;
        slot.parts[frag_index].assign(buf + 24 + name_len, buf + 24 + name_len + chunk);
        if (slot.parts.size() != frag_count) {
            return;
        }
        std::vector<uint8_t> payload;
        payload.reserve(total);
        for (uint16_t i = 0; i < frag_count; ++i) {
            const auto it = slot.parts.find(i);
            if (it == slot.parts.end()) {
                return;
            }
            payload.insert(payload.end(), it->second.begin(), it->second.end());
        }
        if (payload.size() < total) {
            ++local_drops_;
            assembling_.erase(key);
            return;
        }
        payload.resize(total);
        bool published = false;
        for (Leg& leg : legs_) {
            if (leg.ingress != nullptr && leg.name == name) {
                if (!leg.ingress->PublishPadded(payload.data(), payload.size())) {
                    ++local_drops_;
                } else {
                    published = true;
                }
            }
        }
        if (slot.reliable) {
            SendAck(name, seq);
        }
        assembling_.erase(key);
        (void)published;
    }

    void Loop() {
        std::vector<uint8_t> buf(UdpTransport::kMaxDatagram);
        while (!stop_.load(std::memory_order_acquire)) {
            bool progressed = false;
            for (Leg& leg : legs_) {
                if (leg.egress == nullptr) {
                    continue;
                }
                std::vector<uint8_t> payload(leg.egress->payload_bytes());
                size_t n = 0;
                const dp::ReadStatus st =
                    leg.egress->ReadNext(payload.data(), payload.size(), nullptr, &n);
                if (st != dp::ReadStatus::kOk) {
                    continue;
                }
                SendFragments(leg, ++next_seq_, payload.data(), n);
                progressed = true;
            }
            Retransmit();
            size_t got = 0;
            if (udp_.Receive(buf.data(), buf.size(), &got)) {
                HandleDatagram(buf.data(), got);
                progressed = true;
            }
            if (!progressed) {
                bool waited = false;
                for (Leg& leg : legs_) {
                    if (leg.egress != nullptr && leg.egress->HasUnread()) {
                        waited = true;
                        break;
                    }
                }
                if (!waited) {
                    for (Leg& leg : legs_) {
                        if (leg.egress != nullptr) {
                            (void)leg.egress->WaitNotify(20000000ull);
                            waited = true;
                            break;
                        }
                    }
                }
                if (!waited) {
                    (void)udp_.WaitReadable(20);
                } else {
                    (void)udp_.WaitReadable(0);
                }
            }
        }
    }

    UdpTransport udp_;
    std::vector<Leg> legs_;
    std::vector<std::unique_ptr<Subscriber>> owned_;
    std::thread thread_;
    std::atomic<bool> stop_{true};
    uint64_t local_drops_ = 0;
    uint64_t next_seq_ = 0;
    uint64_t send_count_ = 0;
    uint32_t drop_every_ = 0;
    std::chrono::steady_clock::time_point last_retransmit_{};
    std::map<uint64_t, std::map<uint16_t, std::vector<uint8_t>>> pending_;
    std::map<uint64_t, uint32_t> retries_;
    uint32_t cwnd_ = 16;
    bool aead_ = false;
    uint8_t aead_key_[16]{};
    uint64_t aead_seq_ = 0;
    std::vector<std::string> extra_peers_;
    struct Assembly {
        std::string name;
        uint64_t seq = 0;
        uint32_t total = 0;
        uint16_t frag_count = 0;
        bool reliable = false;
        std::map<uint16_t, std::vector<uint8_t>> parts;
    };
    std::map<std::string, Assembly> assembling_;
};

}  // namespace keel::net
