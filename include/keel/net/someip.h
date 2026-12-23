// SOME/IP 最小集：头、请求/响应/通知、SD 的 Offer/Find/Subscribe/SubscribeAck、
// TTL，以及 SOME/IP-TP 分片。单片仍受 kSomeipMaxDatagram 约束。

#pragma once

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace keel::net {

inline constexpr uint16_t kSomeipSdPort = 30490;
inline constexpr size_t kSomeipHeaderBytes = 16;
inline constexpr size_t kSomeipMaxDatagram = 1400;

enum class SomeipType : uint8_t { kRequest = 0x00, kRequestNoReturn = 0x01, kNotification = 0x02,
                                   kResponse = 0x80, kError = 0x81 };

struct SomeipHeader {
    uint16_t service_id = 0;
    uint16_t method_id = 0;
    uint32_t length = 8;
    uint16_t client_id = 0;
    uint16_t session_id = 0;
    uint8_t protocol_version = 1;
    uint8_t interface_version = 1;
    SomeipType type = SomeipType::kRequest;
    uint8_t return_code = 0;
};

inline void StoreBe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v >> 8);
    p[1] = static_cast<uint8_t>(v);
}
inline void StoreBe32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * (3 - i)));
}
inline uint16_t LoadBe16(const uint8_t* p) {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}
inline uint32_t LoadBe32(const uint8_t* p) {
    return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}

inline constexpr uint8_t kSomeipTpFlag = 0x20;
inline constexpr size_t kSomeipTpHeaderBytes = 4;
inline constexpr size_t kSomeipTpChunk =
    ((kSomeipMaxDatagram - kSomeipHeaderBytes - kSomeipTpHeaderBytes) / 16) * 16;

inline bool EncodeSomeip(const SomeipHeader& header, const void* payload, size_t len,
                         std::vector<uint8_t>* out) {
    if (out == nullptr) {
        return false;
    }
    if (kSomeipHeaderBytes + len > kSomeipMaxDatagram) {
        return false;
    }
    out->assign(kSomeipHeaderBytes + len, 0);
    uint8_t* p = out->data();
    StoreBe16(p, header.service_id);
    StoreBe16(p + 2, header.method_id);
    StoreBe32(p + 4, static_cast<uint32_t>(8 + len));
    StoreBe16(p + 8, header.client_id);
    StoreBe16(p + 10, header.session_id);
    p[12] = header.protocol_version;
    p[13] = header.interface_version;
    p[14] = static_cast<uint8_t>(header.type);
    p[15] = header.return_code;
    if (len != 0 && payload != nullptr) std::memcpy(p + 16, payload, len);
    return true;
}

inline bool DecodeSomeip(const uint8_t* in, size_t n, SomeipHeader* header, const uint8_t** payload,
                         size_t* payload_len) {
    if (in == nullptr || header == nullptr || n < kSomeipHeaderBytes) {
        return false;
    }
    header->service_id = LoadBe16(in);
    header->method_id = LoadBe16(in + 2);
    header->length = LoadBe32(in + 4);
    if (header->length < 8 || 8 + header->length > n + 8) return false;
    const size_t body = header->length - 8;
    if (kSomeipHeaderBytes + body > n) return false;
    header->client_id = LoadBe16(in + 8);
    header->session_id = LoadBe16(in + 10);
    header->protocol_version = in[12];
    header->interface_version = in[13];
    header->type = static_cast<SomeipType>(in[14]);
    header->return_code = in[15];
    if (payload) *payload = in + 16;
    if (payload_len) *payload_len = body;
    return true;
}

enum class SdEntry : uint8_t {
    kFind = 0x00,
    kOffer = 0x01,
    kSubscribe = 0x06,
    kSubscribeAck = 0x07
};

inline bool EncodeSomeipTp(const SomeipHeader& header, const void* payload, size_t len,
                           std::vector<std::vector<uint8_t>>* frames) {
    if (frames == nullptr) {
        return false;
    }
    frames->clear();
    if (len <= kSomeipMaxDatagram - kSomeipHeaderBytes) {
        std::vector<uint8_t> one;
        if (!EncodeSomeip(header, payload, len, &one)) {
            return false;
        }
        frames->push_back(std::move(one));
        return true;
    }
    const uint8_t* bytes = static_cast<const uint8_t*>(payload);
    size_t offset = 0;
    while (offset < len) {
        const size_t chunk = std::min(kSomeipTpChunk, len - offset);
        const bool more = offset + chunk < len;
        std::vector<uint8_t> body(kSomeipTpHeaderBytes + chunk);
        const uint32_t word = (static_cast<uint32_t>(offset / 16) << 4) | (more ? 1u : 0u);
        StoreBe32(body.data(), word);
        if (chunk != 0 && bytes != nullptr) {
            std::memcpy(body.data() + kSomeipTpHeaderBytes, bytes + offset, chunk);
        }
        SomeipHeader tp = header;
        tp.type = static_cast<SomeipType>(static_cast<uint8_t>(header.type) | kSomeipTpFlag);
        std::vector<uint8_t> frame;
        if (!EncodeSomeip(tp, body.data(), body.size(), &frame)) {
            return false;
        }
        frames->push_back(std::move(frame));
        offset += chunk;
    }
    return !frames->empty();
}

struct SomeipTpAssembly {
    std::vector<uint8_t> bytes;
    bool complete = false;

    bool Push(const uint8_t* in, size_t n) {
        SomeipHeader header;
        const uint8_t* payload = nullptr;
        size_t payload_len = 0;
        if (!DecodeSomeip(in, n, &header, &payload, &payload_len) || payload == nullptr ||
            payload_len < kSomeipTpHeaderBytes) {
            return false;
        }
        if ((static_cast<uint8_t>(header.type) & kSomeipTpFlag) == 0) {
            bytes.assign(payload, payload + payload_len);
            complete = true;
            return true;
        }
        const uint32_t word = LoadBe32(payload);
        const size_t offset = static_cast<size_t>(word >> 4) * 16;
        const bool more = (word & 1u) != 0;
        const size_t chunk = payload_len - kSomeipTpHeaderBytes;
        if (bytes.size() < offset + chunk) {
            bytes.resize(offset + chunk);
        }
        std::memcpy(bytes.data() + offset, payload + kSomeipTpHeaderBytes, chunk);
        complete = !more;
        return true;
    }
};

struct SdPhase {
    uint32_t initial_delay_ms;
    uint32_t repetitions;
    uint32_t period_ms;
};

inline SdPhase FixedSdPhase() { return SdPhase{30, 3, 1000}; }

struct SomeipEndpoint {
    uint16_t service_id = 0;
    uint16_t method_id = 0;
    uint16_t event_id = 0;
    size_t payload_bytes = 0;
    bool offered = false;
    bool subscribed = false;
    uint64_t unknown_service = 0;
    uint64_t bad_length = 0;

    uint32_t sd_ttl_s = 3;
    bool subscribe_acked = false;

    bool Start(std::string* error) const {
        if (payload_bytes > 1024 * 1024) {
            if (error) {
                *error = "SOME/IP 载荷超过 1 MiB";
            }
            return false;
        }
        return true;
    }

    bool OnMessage(const uint8_t* in, size_t n, std::vector<uint8_t>* response) {
        SomeipHeader header;
        const uint8_t* payload = nullptr;
        size_t len = 0;
        if (!DecodeSomeip(in, n, &header, &payload, &len)) {
            ++bad_length;
            return false;
        }
        if (header.service_id != service_id && header.service_id != 0xFFFF) {
            ++unknown_service;
            return false;
        }
        if (header.service_id == 0xFFFF) {
            if (payload == nullptr || len < 8) {
                ++bad_length;
                return false;
            }
            const uint32_t entries_len = LoadBe32(payload + 4);
            if (entries_len < 16 || 8 + entries_len > len) {
                ++bad_length;
                return false;
            }
            const auto entry = static_cast<SdEntry>(payload[8]);
            if (entry == SdEntry::kOffer) {
                offered = true;
            } else if (entry == SdEntry::kSubscribe) {
                subscribed = true;
                uint8_t ack[24] = {};
                StoreBe32(ack + 4, 16);
                ack[8] = static_cast<uint8_t>(SdEntry::kSubscribeAck);
                StoreBe32(ack + 12, sd_ttl_s);
                SomeipHeader resp = header;
                resp.type = SomeipType::kNotification;
                subscribe_acked = true;
                return EncodeSomeip(resp, ack, sizeof ack, response);
            } else if (entry == SdEntry::kSubscribeAck) {
                subscribe_acked = true;
            } else if (entry == SdEntry::kFind && offered) {
                uint8_t offer[24] = {};
                StoreBe32(offer + 4, 16);
                offer[8] = static_cast<uint8_t>(SdEntry::kOffer);
                SomeipHeader resp = header;
                resp.type = SomeipType::kNotification;
                return EncodeSomeip(resp, offer, sizeof offer, response);
            }
            return true;
        }
        if (header.type == SomeipType::kRequest) {
            if (method_id != 0 && header.method_id != method_id) {
                return false;
            }
            SomeipHeader resp = header;
            resp.type = SomeipType::kResponse;
            resp.return_code = 0;
            return EncodeSomeip(resp, payload, len, response);
        }
        if (header.type == SomeipType::kNotification && header.method_id == event_id) {
            return true;
        }
        return false;
    }
};

}  // namespace keel::net
