// RTPS 会话。线格式常量仍在 rtps.h；这里是状态：多子消息、SPDP 租约、
// SEDP 匹配、有界重传、分片。不包含套接字。

#pragma once

#include "keel/rtps.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <string>
#include <vector>

namespace keel::net {

inline constexpr uint8_t kSmPad = 0x01;
inline constexpr uint8_t kSmAckNack = 0x06;
inline constexpr uint8_t kSmHeartbeat = 0x07;
inline constexpr uint8_t kSmGap = 0x08;
inline constexpr uint8_t kSmInfoTs = 0x09;
inline constexpr uint8_t kSmInfoDst = 0x0e;
inline constexpr uint8_t kSmDataFrag = 0x16;
inline constexpr uint8_t kSmNackFrag = 0x12;
inline constexpr uint8_t kSmHeartbeatFrag = 0x13;

struct ParsedSubmessage {
    uint8_t id = 0;
    uint8_t flags = 0;
    uint32_t info_ts_sec = 0;
    uint32_t info_ts_fraction = 0;
    bool has_ts = false;
    uint8_t dst_prefix[12]{};
    bool has_dst = false;
    uint64_t writer_sn = 0;
    uint32_t writer_id = 0;
    std::vector<uint8_t> payload;
    std::vector<uint8_t> qos_bytes;
    bool inline_qos = false;
    bool qos_rejected = false;
    bool reliable = false;
    uint32_t deadline_ns = 0;
    uint32_t fragment_starting = 0;
    uint16_t fragments_in_sub = 0;
    uint16_t fragment_size = 0;
    uint32_t sample_size = 0;
    uint64_t ack_base = 0;
    uint32_t ack_bits = 0;
    uint64_t hb_first = 0;
    uint64_t hb_last = 0;
    uint64_t gap_start = 0;
    uint64_t gap_base = 0;
};

struct ParsedMessage {
    rtps::Header header{};
    std::vector<ParsedSubmessage> submessages;
    uint32_t info_ts_sec = 0;
    bool has_ts = false;
};

inline void StoreU16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
}
inline void StoreU32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
inline void StoreU64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
}
inline uint16_t LoadU16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}
inline uint32_t LoadU32(const uint8_t* p) {
    uint32_t v = 0;
    for (int i = 0; i < 4; ++i) v |= static_cast<uint32_t>(p[i]) << (8 * i);
    return v;
}
inline uint64_t LoadU64(const uint8_t* p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
    return v;
}
inline uint16_t LoadU16Endian(const uint8_t* p, bool little) {
    return little ? LoadU16(p) : static_cast<uint16_t>((p[0] << 8) | p[1]);
}
inline uint32_t LoadU32Endian(const uint8_t* p, bool little) {
    if (little) return LoadU32(p);
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) | static_cast<uint32_t>(p[3]);
}
inline uint64_t LoadU64Endian(const uint8_t* p, bool little) {
    if (little) return LoadU64(p);
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | p[i];
    return v;
}
/// RTPS SequenceNumber_t：先 high（int32）再 low（uint32），各自跟随子消息端序。
inline void StoreSeq(uint8_t* p, uint64_t sn) {
    StoreU32(p, static_cast<uint32_t>(sn >> 32));
    StoreU32(p + 4, static_cast<uint32_t>(sn));
}
inline uint64_t LoadSeq(const uint8_t* p, bool little) {
    const uint32_t high = LoadU32Endian(p, little);
    const uint32_t low = LoadU32Endian(p + 4, little);
    return (static_cast<uint64_t>(high) << 32) | low;
}

class MessageBuilder {
public:
    explicit MessageBuilder(const rtps::Header& header) {
        bytes_.resize(rtps::kHeaderSize);
        bytes_[0] = 'R';
        bytes_[1] = 'T';
        bytes_[2] = 'P';
        bytes_[3] = 'S';
        bytes_[4] = header.protocol_version_major;
        bytes_[5] = header.protocol_version_minor;
        bytes_[6] = header.vendor_id[0];
        bytes_[7] = header.vendor_id[1];
        std::memcpy(bytes_.data() + 8, header.guid_prefix.data(), 12);
    }

    void InfoTs(uint32_t seconds, uint32_t fraction) { Append(kSmInfoTs, 8, [&](uint8_t* p) {
        StoreU32(p, seconds);
        StoreU32(p + 4, fraction);
    }); }
    void InfoDst(const uint8_t prefix[12]) { Append(kSmInfoDst, 12, [&](uint8_t* p) {
        std::memcpy(p, prefix, 12);
    }); }
    void Pad(size_t n) { Append(kSmPad, n, [&](uint8_t* p) { std::memset(p, 0, n); }); }

    bool Data(uint64_t sn, const void* payload, size_t len, uint32_t writer_id,
              uint32_t reader_id = 0) {
        const size_t body = 20 + len;
        const size_t at = bytes_.size();
        if (!Append(rtps::kSubmessageIdData, body, [&](uint8_t* p) {
                StoreU16(p, 0);
                StoreU16(p + 2, 16);
                rtps::detail::StoreEntityId(p + 4, reader_id);
                rtps::detail::StoreEntityId(p + 8, writer_id);
                StoreSeq(p + 12, sn);
                if (len != 0 && payload != nullptr) std::memcpy(p + 20, payload, len);
            })) {
            return false;
        }
        // DATA 的 D 位表示 serializedPayload 在场。只写 E 位时对端按无载荷样本处理。
        if (len != 0) bytes_[at + 1] = static_cast<uint8_t>(0x01 | 0x04);
        return true;
    }

    /// 只写 reliability 与 deadline。Q 位置位，其余参数不放。
    bool DataQos(uint64_t sn, const void* payload, size_t len, uint32_t writer_id, bool reliable,
                 uint32_t deadline_ns) {
        uint8_t params[40];
        size_t n = 0;
        auto pid = [&](uint16_t id, const uint8_t* value, uint16_t value_len) {
            StoreU16(params + n, id);
            StoreU16(params + n + 2, value_len);
            std::memcpy(params + n + 4, value, value_len);
            n += 4u + value_len;
        };
        uint8_t reliability[4];
        StoreU32(reliability, reliable ? 2u : 1u);
        pid(0x001A, reliability, 4);
        uint8_t deadline[8] = {};
        StoreU32(deadline, deadline_ns / 1000000000u);
        StoreU32(deadline + 4, deadline_ns % 1000000000u);
        pid(0x0023, deadline, 8);
        StoreU16(params + n, 0x0001);
        StoreU16(params + n + 2, 0);
        n += 4;
        const size_t body = 20 + n + len;
        const size_t at = bytes_.size();
        if (!Append(rtps::kSubmessageIdData, body, [&](uint8_t* p) {
                StoreU16(p, 0);
                StoreU16(p + 2, 16);
                rtps::detail::StoreEntityId(p + 4, 0);
                rtps::detail::StoreEntityId(p + 8, writer_id);
                StoreSeq(p + 12, sn);
                std::memcpy(p + 20, params, n);
                if (len != 0 && payload != nullptr) std::memcpy(p + 20 + n, payload, len);
            })) {
            return false;
        }
        bytes_[at + 1] = static_cast<uint8_t>(0x01 | 0x02 | (len != 0 ? 0x04 : 0));
        return true;
    }

    bool DataFrag(uint64_t sn, uint32_t start, uint16_t count, uint16_t frag_size, uint32_t sample,
                  const void* bytes, size_t len, uint32_t writer_id) {
        const size_t body = 32 + len;
        return Append(kSmDataFrag, body, [&](uint8_t* p) {
            StoreU16(p, 0);
            StoreU16(p + 2, 28);
            rtps::detail::StoreEntityId(p + 4, 0);
            rtps::detail::StoreEntityId(p + 8, writer_id);
            StoreSeq(p + 12, sn);
            StoreU32(p + 20, start);
            StoreU16(p + 24, count);
            StoreU16(p + 26, frag_size);
            StoreU32(p + 28, sample);
            if (len && bytes) std::memcpy(p + 32, bytes, len);
        });
    }

    void Heartbeat(uint64_t first, uint64_t last, uint32_t writer_id) {
        Append(kSmHeartbeat, 28, [&](uint8_t* p) {
            rtps::detail::StoreEntityId(p, 0);
            rtps::detail::StoreEntityId(p + 4, writer_id);
            StoreSeq(p + 8, first);
            StoreSeq(p + 16, last);
            StoreU32(p + 24, 1);
        });
    }
    void AckNack(uint64_t base, uint32_t num_bits, uint32_t bitmap, uint32_t reader_id,
                 uint32_t writer_id, uint32_t count) {
        const size_t words = num_bits == 0 ? 0 : ((num_bits + 31u) / 32u);
        const size_t body = 24 + words * 4;
        Append(kSmAckNack, body, [&](uint8_t* p) {
            rtps::detail::StoreEntityId(p, reader_id);
            rtps::detail::StoreEntityId(p + 4, writer_id);
            StoreSeq(p + 8, base);
            StoreU32(p + 16, num_bits);
            for (size_t i = 0; i < words; ++i) {
                // 调用方 bitmap 按 bit0=bitmapBase。RTPS 把 bit0 放在 32 位字的最高位，
                // 再按子消息 E=1 做小端落盘，所以 nbits=5 的线上字节是 00 00 00 f8。
                const uint32_t logical = i == 0 ? bitmap : 0xffffffffu;
                uint32_t word = 0;
                for (uint32_t bit = 0; bit < 32; ++bit) {
                    if ((logical & (1u << bit)) != 0) {
                        word |= 0x80000000u >> bit;
                    }
                }
                StoreU32(p + 20 + i * 4, word);
            }
            StoreU32(p + 20 + words * 4, count);
        }, 0x01);
    }
    void HeartbeatFrag(uint64_t sn, uint32_t last_frag, uint32_t writer_id) {
        Append(kSmHeartbeatFrag, 20, [&](uint8_t* p) {
            rtps::detail::StoreEntityId(p, 0);
            rtps::detail::StoreEntityId(p + 4, writer_id);
            StoreSeq(p + 8, sn);
            StoreU32(p + 16, last_frag);
        });
    }
    void Gap(uint64_t start, uint64_t base, uint32_t writer_id) {
        Append(kSmGap, 24, [&](uint8_t* p) {
            rtps::detail::StoreEntityId(p, 0);
            rtps::detail::StoreEntityId(p + 4, writer_id);
            StoreSeq(p + 8, start);
            StoreSeq(p + 16, base);
        });
    }

    const std::vector<uint8_t>& bytes() const { return bytes_; }

private:
    template <typename F>
    bool Append(uint8_t id, size_t body, F fill, uint8_t flags = 0x01) {
        if (body > 0xfffc) return false;
        const size_t at = bytes_.size();
        bytes_.resize(at + 4 + body);
        bytes_[at] = id;
        bytes_[at + 1] = flags;
        StoreU16(bytes_.data() + at + 2, static_cast<uint16_t>(body));
        fill(bytes_.data() + at + 4);
        return true;
    }
    std::vector<uint8_t> bytes_;
};

inline bool ParseMessage(const uint8_t* in, size_t len, ParsedMessage* out) {
    if (out == nullptr || in == nullptr || len < rtps::kHeaderSize) return false;
    if (std::memcmp(in, "RTPS", 4) != 0 || in[4] != 2) return false;
    out->header.protocol_version_major = in[4];
    out->header.protocol_version_minor = in[5];
    out->header.vendor_id = {in[6], in[7]};
    std::memcpy(out->header.guid_prefix.data(), in + 8, 12);
    size_t at = rtps::kHeaderSize;
    while (at + 4 <= len) {
        ParsedSubmessage sm;
        sm.id = in[at];
        sm.flags = in[at + 1];
        const bool little = (in[at + 1] & 0x01) != 0;
        uint16_t declared = LoadU16Endian(in + at + 2, little);
        size_t body = declared;
        // RTPS：octetsToNextHeader == 0 表示本条是最后一子消息，长度由报文尾定界。
        if (declared == 0) {
            body = len - (at + 4);
        } else if (at + 4 + body > len) {
            return false;
        }
        const uint8_t* p = in + at + 4;
        if (sm.id == kSmInfoTs && body >= 8) {
            sm.has_ts = true;
            sm.info_ts_sec = LoadU32Endian(p, little);
            sm.info_ts_fraction = LoadU32Endian(p + 4, little);
            out->has_ts = true;
            out->info_ts_sec = sm.info_ts_sec;
        } else if (sm.id == kSmInfoDst && body >= 12) {
            sm.has_dst = true;
            std::memcpy(sm.dst_prefix, p, 12);
        } else if (sm.id == rtps::kSubmessageIdData && body >= 20) {
            const uint16_t to_inline = LoadU16Endian(p + 2, little);
            const size_t fields_end = 4u + static_cast<size_t>(to_inline);
            if (fields_end < 20 || fields_end > body) {
                return false;
            }
            sm.writer_id = rtps::detail::LoadEntityId(p + 8);
            sm.writer_sn = LoadSeq(p + 12, little);
            const bool qos = (in[at + 1] & 0x02) != 0;
            size_t payload_at = fields_end;
            if (qos) {
                sm.inline_qos = true;
                size_t cursor = fields_end;
                while (cursor + 4 <= body) {
                    const uint16_t pid = LoadU16Endian(p + cursor, little);
                    const uint16_t plen = LoadU16Endian(p + cursor + 2, little);
                    if (pid == 0x0001) {
                        cursor += 4;
                        break;
                    }
                    const size_t padded = (static_cast<size_t>(plen) + 3u) & ~size_t{3};
                    if (cursor + 4 + padded > body) {
                        sm.qos_rejected = true;
                        break;
                    }
                    const uint16_t bare = static_cast<uint16_t>(pid & 0x3fff);
                    if ((pid & 0x4000) != 0 && bare != 0x001A && bare != 0x0023) {
                        sm.qos_rejected = true;
                    } else if (bare == 0x001A && plen >= 4) {
                        sm.reliable = LoadU32Endian(p + cursor + 4, little) == 2;
                    } else if (bare == 0x0023 && plen >= 8) {
                        const uint32_t sec = LoadU32Endian(p + cursor + 4, little);
                        const uint32_t frac = LoadU32Endian(p + cursor + 8, little);
                        sm.deadline_ns = sec * 1000000000u + frac;
                    }
                    cursor += 4u + padded;
                }
                payload_at = cursor;
                if (fields_end < payload_at && payload_at <= body) {
                    sm.qos_bytes.assign(p + fields_end, p + payload_at);
                }
            }
            const bool has_data = (in[at + 1] & 0x04) != 0;
            if (has_data && payload_at < body) sm.payload.assign(p + payload_at, p + body);
        } else if (sm.id == kSmDataFrag && body >= 32) {
            sm.writer_id = rtps::detail::LoadEntityId(p + 8);
            sm.writer_sn = LoadSeq(p + 12, little);
            sm.fragment_starting = LoadU32Endian(p + 20, little);
            sm.fragments_in_sub = LoadU16Endian(p + 24, little);
            sm.fragment_size = LoadU16Endian(p + 26, little);
            sm.sample_size = LoadU32Endian(p + 28, little);
            sm.payload.assign(p + 32, p + body);
        } else if (sm.id == kSmHeartbeat && body >= 28) {
            sm.writer_id = rtps::detail::LoadEntityId(p + 4);
            sm.hb_first = LoadSeq(p + 8, little);
            sm.hb_last = LoadSeq(p + 16, little);
        } else if (sm.id == kSmAckNack && body >= 20) {
            sm.writer_id = rtps::detail::LoadEntityId(p + 4);
            sm.ack_base = LoadSeq(p + 8, little);
            sm.ack_bits = LoadU32Endian(p + 16, little);
        } else if (sm.id == kSmGap && body >= 24) {
            sm.writer_id = rtps::detail::LoadEntityId(p + 4);
            sm.gap_start = LoadSeq(p + 8, little);
            sm.gap_base = LoadSeq(p + 16, little);
        } else if (sm.id == kSmNackFrag && body >= 28) {
            sm.writer_id = rtps::detail::LoadEntityId(p + 4);
            sm.writer_sn = LoadSeq(p + 8, little);
            sm.fragment_starting = LoadU32Endian(p + 16, little);
            sm.fragments_in_sub = LoadU16Endian(p + 20, little);
        } else if (sm.id == kSmHeartbeatFrag && body >= 28) {
            sm.writer_id = rtps::detail::LoadEntityId(p + 4);
            sm.writer_sn = LoadSeq(p + 8, little);
            sm.fragment_starting = LoadU32Endian(p + 16, little);
        }
        out->submessages.push_back(std::move(sm));
        if (declared == 0) break;
        at += 4 + body;
        at = (at + 3u) & ~size_t{3};
    }
    return !out->submessages.empty();
}

struct ParticipantLease {
    rtps::ParticipantProxyData proxy;
    uint64_t last_seen_ns = 0;
};

struct EndpointDesc {
    std::string topic;
    std::string type_name;
    bool writer = false;
    std::string user_data;
    bool has_reliability = false;
    bool reliable = false;
    bool has_durability = false;
    uint32_t durability = 0;
    bool has_deadline = false;
    uint64_t deadline_ns = 0;
};

inline bool QosCompatible(const EndpointDesc& local, const EndpointDesc& remote) {
    const EndpointDesc& writer = local.writer ? local : remote;
    const EndpointDesc& reader = local.writer ? remote : local;
    if (reader.has_reliability && reader.reliable && writer.has_reliability && !writer.reliable) {
        return false;
    }
    if (reader.has_durability && writer.has_durability && writer.durability < reader.durability) {
        return false;
    }
    if (reader.has_deadline && writer.has_deadline && writer.deadline_ns > reader.deadline_ns &&
        reader.deadline_ns != 0) {
        return false;
    }
    return true;
}

class RtpsSession {
public:
    explicit RtpsSession(std::array<uint8_t, 12> prefix, size_t cache_limit = 8, size_t mtu = 1200)
        : cache_limit_(cache_limit), mtu_(mtu) {
        header_.guid_prefix = prefix;
        header_.vendor_id = {0x01, 0xF0};
    }

    const rtps::Header& header() const { return header_; }
    uint64_t match_failures() const { return match_failures_; }
    uint64_t send_failures() const { return send_failures_; }

    std::vector<uint8_t> Announce(const rtps::ParticipantProxyData& self, uint64_t sn) {
        std::vector<uint8_t> buf(4096);
        const size_t n = rtps::SerializeSpdp(buf.data(), buf.size(), header_, self, sn, nullptr);
        buf.resize(n);
        return buf;
    }

    void NoteSpdp(const uint8_t* bytes, size_t len, uint64_t now_ns) {
        auto accept = [&](const rtps::ParticipantProxyData& proxy) {
            const std::string key(proxy.guid_prefix.begin(), proxy.guid_prefix.end());
            participants_[key] = ParticipantLease{proxy, now_ns};
        };
        ParsedMessage parsed;
        if (ParseMessage(bytes, len, &parsed)) {
            for (const ParsedSubmessage& sm : parsed.submessages) {
                if (sm.id != rtps::kSubmessageIdData ||
                    sm.writer_id != rtps::kEntityIdSpdpWriter || sm.payload.empty()) {
                    continue;
                }
                rtps::ParticipantProxyData proxy;
                if (rtps::ParseSpdpPayload(sm.payload.data(), sm.payload.size(), &proxy, nullptr)) {
                    accept(proxy);
                    return;
                }
            }
        }
        rtps::Header header;
        rtps::ParticipantProxyData proxy;
        if (!rtps::ParseSpdp(bytes, len, &header, &proxy, nullptr, nullptr)) return;
        accept(proxy);
    }

    size_t Expire(uint64_t now_ns) {
        size_t removed = 0;
        for (auto it = participants_.begin(); it != participants_.end();) {
            const uint64_t lease = it->second.proxy.lease_duration.seconds * 1000000000ull;
            if (lease != 0 && now_ns > it->second.last_seen_ns &&
                now_ns - it->second.last_seen_ns > lease) {
                it = participants_.erase(it);
                ++removed;
            } else {
                ++it;
            }
        }
        return removed;
    }

    size_t participants() const { return participants_.size(); }

    template <typename Fn>
    void ForEachParticipant(Fn&& fn) const {
        for (const auto& item : participants_) {
            fn(item.second.proxy);
        }
    }

    void AddLocal(const EndpointDesc& endpoint) { local_.push_back(endpoint); }

    /// topic 与 type 都相同才匹配。失败计数，不静默丢。
    bool NoteRemote(const EndpointDesc& remote) {
        for (const EndpointDesc& local : local_) {
            if (local.writer == remote.writer) continue;
            if (local.topic == remote.topic && local.type_name == remote.type_name) {
                if (!QosCompatible(local, remote)) {
                    ++match_failures_;
                    std::fprintf(stderr, "SEDP QoS 不兼容 topic=%s type=%s\n", remote.topic.c_str(),
                                 remote.type_name.c_str());
                    return false;
                }
                matched_.push_back(remote);
                return true;
            }
        }
        ++match_failures_;
        std::fprintf(stderr, "SEDP 不匹配 topic=%s type=%s\n", remote.topic.c_str(),
                     remote.type_name.c_str());
        return false;
    }

    size_t matches() const { return matched_.size(); }

    /// 可靠发送。缓存满返回空（失败），不无限增长。
    std::vector<uint8_t> WriteReliable(const void* payload, size_t len, uint32_t writer_id) {
        if (cache_.size() >= cache_limit_) {
            ++send_failures_;
            return {};
        }
        const uint64_t sn = ++next_sn_;
        cache_.push_back(Cached{sn, std::vector<uint8_t>(static_cast<const uint8_t*>(payload),
                                                         static_cast<const uint8_t*>(payload) + len)});
        MessageBuilder builder(header_);
        if (len > mtu_) {
            size_t off = 0;
            uint32_t frag = 1;
            auto* bytes = static_cast<const uint8_t*>(payload);
            while (off < len) {
                const size_t n = std::min(mtu_, len - off);
                builder.DataFrag(sn, frag, 1, static_cast<uint16_t>(mtu_), static_cast<uint32_t>(len),
                                 bytes + off, n, writer_id);
                builder.HeartbeatFrag(sn, frag, writer_id);
                off += n;
                ++frag;
            }
        } else {
            builder.Data(sn, payload, len, writer_id);
        }
        builder.Heartbeat(cache_.front().sn, cache_.back().sn, writer_id);
        return builder.bytes();
    }

    void OnAck(uint64_t base) {
        while (!cache_.empty() && cache_.front().sn < base) cache_.pop_front();
    }

    std::vector<uint8_t> GapFor(uint64_t start, uint64_t base, uint32_t writer_id) {
        MessageBuilder builder(header_);
        builder.Gap(start, base, writer_id);
        return builder.bytes();
    }

    bool Reassemble(const ParsedMessage& message, std::vector<uint8_t>* sample) {
        std::map<uint32_t, std::vector<uint8_t>> frags;
        uint32_t total = 0;
        uint64_t sn = 0;
        for (const ParsedSubmessage& sm : message.submessages) {
            if (sm.id != kSmDataFrag) continue;
            frags[sm.fragment_starting] = sm.payload;
            total = sm.sample_size;
            sn = sm.writer_sn;
        }
        if (frags.empty() || total == 0) return false;
        std::vector<uint8_t> out;
        for (uint32_t i = 1;; ++i) {
            const auto it = frags.find(i);
            if (it == frags.end()) return false;
            out.insert(out.end(), it->second.begin(), it->second.end());
            if (out.size() >= total) break;
        }
        out.resize(total);
        if (sample) *sample = std::move(out);
        (void)sn;
        return true;
    }

    size_t cached() const { return cache_.size(); }

    /// 从 ParameterList 读 topic / type。list 不含封装头。
    static bool ParseSedpList(const uint8_t* list, size_t list_len, rtps::Endianness endian,
                              EndpointDesc* out) {
        if (out == nullptr || list == nullptr) {
            return false;
        }
        size_t offset = 0;
        EndpointDesc parsed;
        bool saw_topic = false;
        bool saw_type = false;
        while (offset + 4 <= list_len) {
            rtps::ParameterView view;
            if (!rtps::ParseParameter(list, list_len, offset, endian, &view)) {
                break;
            }
            const uint16_t bare = static_cast<uint16_t>(view.pid & 0x3fffu);
            if (bare == rtps::kPidSentinel) {
                break;
            }
            if ((bare == 0x0005 || bare == 0x0007) && view.length >= 4 && view.value != nullptr) {
                const uint32_t n = endian == rtps::Endianness::kLittle
                                       ? LoadU32(view.value)
                                       : (static_cast<uint32_t>(view.value[0]) << 24 |
                                          static_cast<uint32_t>(view.value[1]) << 16 |
                                          static_cast<uint32_t>(view.value[2]) << 8 |
                                          static_cast<uint32_t>(view.value[3]));
                const size_t padded = (static_cast<size_t>(view.length) + 3u) & ~size_t{3};
                if (n == 0 || n > 1024 || 4u + n > padded) {
                    offset = view.next;
                    continue;
                }
                std::string text(reinterpret_cast<const char*>(view.value + 4), n);
                if (!text.empty() && text.back() == '\0') {
                    text.pop_back();
                }
                if (bare == 0x0005) {
                    parsed.topic = std::move(text);
                    saw_topic = true;
                } else {
                    parsed.type_name = std::move(text);
                    saw_type = true;
                }
            }
            if (bare == 0x001A && view.length >= 4 && view.value != nullptr) {
                const uint32_t kind = endian == rtps::Endianness::kLittle
                                          ? LoadU32(view.value)
                                          : LoadU32Endian(view.value, false);
                parsed.has_reliability = true;
                parsed.reliable = kind >= 2;
            }
            if (bare == 0x001D && view.length >= 4 && view.value != nullptr) {
                parsed.has_durability = true;
                parsed.durability = endian == rtps::Endianness::kLittle
                                        ? LoadU32(view.value)
                                        : LoadU32Endian(view.value, false);
            }
            if (bare == 0x0023 && view.length >= 8 && view.value != nullptr) {
                const uint32_t sec = endian == rtps::Endianness::kLittle
                                         ? LoadU32(view.value)
                                         : LoadU32Endian(view.value, false);
                const uint32_t frac = endian == rtps::Endianness::kLittle
                                          ? LoadU32(view.value + 4)
                                          : LoadU32Endian(view.value + 4, false);
                parsed.has_deadline = true;
                parsed.deadline_ns = static_cast<uint64_t>(sec) * 1000000000ull + frac;
            }
            if (bare == 0x002c && view.length >= 4 && view.value != nullptr) {
                const uint32_t n = endian == rtps::Endianness::kLittle
                                       ? LoadU32(view.value)
                                       : (static_cast<uint32_t>(view.value[0]) << 24 |
                                          static_cast<uint32_t>(view.value[1]) << 16 |
                                          static_cast<uint32_t>(view.value[2]) << 8 |
                                          static_cast<uint32_t>(view.value[3]));
                if (n > 0 && n <= 1024 && 4u + n <= view.length) {
                    parsed.user_data.assign(reinterpret_cast<const char*>(view.value + 4), n);
                    if (!parsed.user_data.empty() && parsed.user_data.back() == '\0') {
                        parsed.user_data.pop_back();
                    }
                }
            }
            offset = view.next;
        }
        if (!saw_topic || !saw_type) {
            return false;
        }
        *out = std::move(parsed);
        return true;
    }

    /// 从 SEDP DATA 载荷读 topic / type。读不到返回 false。
    static bool ParseSedpEndpoint(const std::vector<uint8_t>& payload, EndpointDesc* out) {
        if (out == nullptr || payload.size() < 4) {
            return false;
        }
        rtps::Encapsulation enc;
        if (!rtps::ParseEncapsulation(payload.data(), payload.size(), &enc)) {
            return false;
        }
        const uint8_t* list = payload.data() + rtps::Encapsulation::kSize;
        const size_t list_len = payload.size() - rtps::Encapsulation::kSize;
        const bool little = enc.scheme == 0x0003 || enc.scheme == 0x0001 || enc.scheme == 0x0011;
        const rtps::Endianness endian =
            little ? rtps::Endianness::kLittle : rtps::Endianness::kBig;
        if (ParseSedpList(list, list_len, endian, out)) {
            return true;
        }
        const rtps::Endianness other =
            little ? rtps::Endianness::kBig : rtps::Endianness::kLittle;
        if (ParseSedpList(list, list_len, other, out)) {
            return true;
        }
        return ParseSedpList(payload.data(), payload.size(), rtps::Endianness::kLittle, out);
    }

    static bool ParseSedpQos(const std::vector<uint8_t>& qos, EndpointDesc* out) {
        return ParseSedpList(qos.data(), qos.size(), rtps::Endianness::kLittle, out);
    }

    /// 取出一条用户样本。DATA 直接交；DATA_FRAG 收齐后交。
    bool TakeSample(const ParsedMessage& message, std::vector<uint8_t>* sample) {
        for (const ParsedSubmessage& sm : message.submessages) {
            if (sm.id == rtps::kSubmessageIdData && !sm.payload.empty() &&
                sm.writer_id != rtps::kEntityIdSpdpWriter &&
                sm.writer_id != rtps::kEntityIdSedpPublicationsWriter &&
                sm.writer_id != rtps::kEntityIdSedpSubscriptionsWriter) {
                if (sample != nullptr) {
                    *sample = sm.payload;
                    if (sample->size() >= 4) {
                        rtps::Encapsulation enc;
                        if (rtps::ParseEncapsulation(sample->data(), sample->size(), &enc) &&
                            (enc.scheme == 0x0001 || enc.scheme == 0x0000 || enc.scheme == 0x0003 ||
                             enc.scheme == 0x0002)) {
                            sample->erase(sample->begin(), sample->begin() + 4);
                        }
                    }
                }
                return true;
            }
        }
        return Reassemble(message, sample);
    }

private:
    struct Cached {
        uint64_t sn = 0;
        std::vector<uint8_t> payload;
    };
    rtps::Header header_{};
    size_t cache_limit_ = 8;
    size_t mtu_ = 1200;
    uint64_t next_sn_ = 0;
    uint64_t match_failures_ = 0;
    uint64_t send_failures_ = 0;
    std::map<std::string, ParticipantLease> participants_;
    std::vector<EndpointDesc> local_;
    std::vector<EndpointDesc> matched_;
    std::deque<Cached> cache_;
};

}  // namespace keel::net
