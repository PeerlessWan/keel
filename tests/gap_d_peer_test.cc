// 可选 RTPS 对打。没有 Cyclone DDS 或 Fast DDS 时必须跳过，不能算通过。
// 二进制在场时必须订到对端发布的 16 字节定长样本。topic 和 type 从 SEDP 读取。

#include "keel/net/rtps_session.h"

#include <csignal>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace {

const char* FindPeer() {
    const char* paths[] = {"/usr/bin/ddsperf", "/usr/local/bin/ddsperf", "/usr/bin/fastdds",
                           "/usr/local/bin/fastdds"};
    for (const char* path : paths) {
        if (::access(path, X_OK) == 0) return path;
    }
    return nullptr;
}

int BindUdp(uint16_t port, bool multicast) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int reuse = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
#ifdef SO_REUSEPORT
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, &reuse, sizeof reuse);
#endif
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        ::close(fd);
        return -1;
    }
    if (multicast) {
        ip_mreq membership{};
        membership.imr_multiaddr.s_addr = ::inet_addr("239.255.0.1");
        membership.imr_interface.s_addr = htonl(INADDR_ANY);
        ::setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof membership);
    }
    return fd;
}

void PutU16(std::vector<uint8_t>* out, uint16_t v) {
    out->push_back(static_cast<uint8_t>(v));
    out->push_back(static_cast<uint8_t>(v >> 8));
}
void PutU32(std::vector<uint8_t>* out, uint32_t v) {
    for (int i = 0; i < 4; ++i) out->push_back(static_cast<uint8_t>(v >> (8 * i)));
}
void PutPad4(std::vector<uint8_t>* out) {
    while ((out->size() % 4) != 0) out->push_back(0);
}
void PutParam(std::vector<uint8_t>* out, uint16_t pid, const uint8_t* value, uint16_t len) {
    PutU16(out, pid);
    PutU16(out, len);
    out->insert(out->end(), value, value + len);
    PutPad4(out);
}
void PutCdrString(std::vector<uint8_t>* out, uint16_t pid, const std::string& text) {
    std::vector<uint8_t> value;
    PutU32(&value, static_cast<uint32_t>(text.size() + 1));
    value.insert(value.end(), text.begin(), text.end());
    value.push_back(0);
    PutPad4(&value);
    PutParam(out, pid, value.data(), static_cast<uint16_t>(value.size()));
}

std::vector<uint8_t> MakeSedpSubscription(const std::array<uint8_t, 12>& prefix, uint32_t reader_id,
                                          const std::string& topic, const std::string& type_name,
                                          uint16_t user_port, const uint8_t ipv4[4]) {
    std::vector<uint8_t> payload = {0x00, 0x03, 0x00, 0x00};
    uint8_t guid[16];
    std::memcpy(guid, prefix.data(), 12);
    const auto entity = keel::rtps::EntityIdBytes(reader_id);
    std::memcpy(guid + 12, entity.data(), 4);
    PutCdrString(&payload, 0x0005, topic);
    PutCdrString(&payload, 0x0007, type_name);
    uint8_t reliability[12] = {};
    reliability[0] = 2;
    reliability[4] = 10;
    PutParam(&payload, 0x001a, reliability, 12);
    uint8_t proto[4] = {2, 1, 0, 0};
    PutParam(&payload, 0x0015, proto, 4);
    uint8_t vendor[4] = {0x01, 0xF0, 0, 0};
    PutParam(&payload, 0x0016, vendor, 4);
    PutParam(&payload, 0x005a, guid, 16);
    uint8_t locator[24] = {};
    locator[0] = 1;
    locator[4] = static_cast<uint8_t>(user_port);
    locator[5] = static_cast<uint8_t>(user_port >> 8);
    locator[20] = ipv4[0];
    locator[21] = ipv4[1];
    locator[22] = ipv4[2];
    locator[23] = ipv4[3];
    PutParam(&payload, 0x002f, locator, 24);
    uint8_t expects[4] = {1, 0, 0, 0};
    PutParam(&payload, 0x800c, expects, 4);
    uint8_t sentinel[4] = {0x01, 0x00, 0x00, 0x00};
    payload.insert(payload.end(), sentinel, sentinel + 4);
    return payload;
}

void LocalIpv4(uint8_t out[4]) {
    out[0] = 127;
    out[1] = 0;
    out[2] = 0;
    out[3] = 1;
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return;
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(9);
    dest.sin_addr.s_addr = ::inet_addr("172.30.2.34");
    if (::connect(fd, reinterpret_cast<sockaddr*>(&dest), sizeof dest) == 0) {
        sockaddr_in local{};
        socklen_t n = sizeof local;
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&local), &n) == 0) {
            const uint32_t ip = ntohl(local.sin_addr.s_addr);
            out[0] = static_cast<uint8_t>(ip >> 24);
            out[1] = static_cast<uint8_t>(ip >> 16);
            out[2] = static_cast<uint8_t>(ip >> 8);
            out[3] = static_cast<uint8_t>(ip);
        }
    }
    ::close(fd);
}

}  // namespace

int main() {
    const char* peer = FindPeer();
    if (peer == nullptr) {
        std::printf("SKIP need=cyclonedds|fastdds\n");
        return 77;
    }

    // 不占用 7410+ 的标准 participant 端口，避免把 ddsperf 挤到别的端口。
    // 本端用独立单播口，并写进 SPDP locator，让对端把 SEDP / 用户数据发过来。
    constexpr uint16_t kMetaPort = 17450;
    constexpr uint16_t kUserPort = 17451;
    std::vector<int> fds;
    const uint16_t ports[] = {7400, 7401, kMetaPort, kUserPort};
    for (uint16_t port : ports) {
        const int fd = BindUdp(port, port == 7400 || port == 7401);
        if (fd >= 0) {
            fds.push_back(fd);
        }
    }
    if (fds.size() < 4) {
        std::printf("发现端口绑不上\n");
        return 1;
    }

    uint8_t ipv4[4]{};
    LocalIpv4(ipv4);

    std::array<uint8_t, 12> prefix{};
    prefix[0] = 0x01;
    prefix[1] = 0xF0;
    prefix[2] = 0x4B;
    keel::net::RtpsSession session(prefix);
    keel::rtps::ParticipantProxyData self;
    self.guid_prefix = prefix;
    self.domain_id = 0;
    self.lease_duration.seconds = 10;
    self.available_builtin_endpoints = keel::rtps::kBuiltinEndpointSetDiscovery;
    self.metatraffic_unicast_locator =
        keel::rtps::MakeUdpV4Locator(kMetaPort, ipv4[0], ipv4[1], ipv4[2], ipv4[3]);
    self.default_unicast_locator =
        keel::rtps::MakeUdpV4Locator(kUserPort, ipv4[0], ipv4[1], ipv4[2], ipv4[3]);
    uint64_t announce_sn = 1;
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_addr.s_addr = ::inet_addr("239.255.0.1");
    group.sin_port = htons(7400);
    auto announce_now = [&]() {
        const auto announce = session.Announce(self, announce_sn++);
        if (announce.empty()) return;
        ::sendto(fds[0], announce.data(), announce.size(), 0, reinterpret_cast<sockaddr*>(&group),
                 sizeof group);
        ::sendto(fds[2], announce.data(), announce.size(), 0, reinterpret_cast<sockaddr*>(&group),
                 sizeof group);
    };
    announce_now();

    const pid_t child = ::fork();
    if (child == 0) {
        if (std::strstr(peer, "ddsperf") != nullptr) {
            ::execl(peer, peer, "-D", "2", "pub", "size", "16", static_cast<char*>(nullptr));
        } else {
            ::execl(peer, peer, "pub", "-n", "1", "-s", "16", static_cast<char*>(nullptr));
        }
        _exit(127);
    }

    bool matched = false;
    bool got_sample = false;
    std::string topic;
    std::string type_name;
    size_t sample_bytes = 0;
    uint32_t ack_count = 0;
    uint64_t sedp_sub_sn = 1;
    constexpr uint32_t kUserReader = 0x00000907;
    sockaddr_in peer_meta{};
    auto announce_subscription = [&]() {
        if (topic.empty() || type_name.empty()) return;
        const auto payload =
            MakeSedpSubscription(prefix, kUserReader, topic, type_name, kUserPort, ipv4);
        keel::net::MessageBuilder builder(session.header());
        const uint64_t sn = sedp_sub_sn++;
        builder.Data(sn, payload.data(), payload.size(),
                     keel::rtps::kEntityIdSedpSubscriptionsWriter,
                     keel::rtps::kEntityIdSedpSubscriptionsReader);
        builder.Heartbeat(sn, sn, keel::rtps::kEntityIdSedpSubscriptionsWriter);
        ::sendto(fds[2], builder.bytes().data(), builder.bytes().size(), 0,
                 reinterpret_cast<sockaddr*>(&group), sizeof group);
        if (peer_meta.sin_port != 0) {
            ::sendto(fds[2], builder.bytes().data(), builder.bytes().size(), 0,
                     reinterpret_cast<sockaddr*>(&peer_meta), sizeof peer_meta);
        }
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(4);
    auto last_announce = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < deadline && !got_sample) {
        if (std::chrono::steady_clock::now() - last_announce > std::chrono::milliseconds(200)) {
            announce_now();
            announce_subscription();
            last_announce = std::chrono::steady_clock::now();
        }
        for (int fd : fds) {
            uint8_t buf[65535];
            sockaddr_in src{};
            socklen_t src_len = sizeof src;
            const ssize_t n = ::recvfrom(fd, buf, sizeof buf, MSG_DONTWAIT,
                                         reinterpret_cast<sockaddr*>(&src), &src_len);
            if (n <= 0) {
                continue;
            }
            const uint64_t now_ns = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now().time_since_epoch())
                    .count());
            session.NoteSpdp(buf, static_cast<size_t>(n), now_ns);
            if (peer_meta.sin_port == 0 && fd == fds[2]) {
                peer_meta = src;
            }
            keel::net::ParsedMessage parsed;
            if (!keel::net::ParseMessage(buf, static_cast<size_t>(n), &parsed)) {
                continue;
            }
            for (const auto& sm : parsed.submessages) {
                if (sm.id == keel::net::kSmHeartbeat &&
                    (sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter ||
                     sm.writer_id == keel::rtps::kEntityIdSedpSubscriptionsWriter) &&
                    sm.hb_first != 0 && sm.hb_last >= sm.hb_first) {
                    const uint32_t reader =
                        sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter
                            ? keel::rtps::kEntityIdSedpPublicationsReader
                            : keel::rtps::kEntityIdSedpSubscriptionsReader;
                    uint32_t nbits = static_cast<uint32_t>(sm.hb_last - sm.hb_first + 1);
                    if (nbits > 32) nbits = 32;
                    const uint32_t bitmap = nbits >= 32 ? 0xffffffffu : ((1u << nbits) - 1u);
                    keel::net::MessageBuilder ack(session.header());
                    ack.InfoDst(parsed.header.guid_prefix.data());
                    ack.AckNack(sm.hb_first, nbits, bitmap, reader, sm.writer_id, ++ack_count);
                    ::sendto(fd, ack.bytes().data(), ack.bytes().size(), 0,
                             reinterpret_cast<sockaddr*>(&src), src_len);
                }
                if (sm.id != keel::rtps::kSubmessageIdData) {
                    if (sm.id == keel::net::kSmHeartbeat &&
                        sm.writer_id != keel::rtps::kEntityIdSpdpWriter &&
                        sm.writer_id != keel::rtps::kEntityIdSedpPublicationsWriter &&
                        sm.writer_id != keel::rtps::kEntityIdSedpSubscriptionsWriter &&
                        sm.hb_first != 0 && sm.hb_last >= sm.hb_first) {
                        uint32_t nbits = static_cast<uint32_t>(sm.hb_last - sm.hb_first + 1);
                        if (nbits > 32) nbits = 32;
                        const uint32_t bitmap = nbits >= 32 ? 0xffffffffu : ((1u << nbits) - 1u);
                        keel::net::MessageBuilder ack(session.header());
                        ack.InfoDst(parsed.header.guid_prefix.data());
                        ack.AckNack(sm.hb_first, nbits, bitmap, kUserReader, sm.writer_id,
                                    ++ack_count);
                        ::sendto(fd, ack.bytes().data(), ack.bytes().size(), 0,
                                 reinterpret_cast<sockaddr*>(&src), src_len);
                    }
                    continue;
                }
                if (sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter) {
                    keel::net::EndpointDesc remote;
                    if (!keel::net::RtpsSession::ParseSedpEndpoint(sm.payload, &remote)) {
                        continue;
                    }
                    remote.writer = true;
                    if (remote.topic.find("Data") == std::string::npos) {
                        continue;
                    }
                    topic = remote.topic;
                    type_name = remote.type_name;
                    session.AddLocal({remote.topic, remote.type_name, false, {}});
                    matched = session.NoteRemote(remote);
                    if (matched) announce_subscription();
                }
            }
            if (!matched) {
                continue;
            }
            std::vector<uint8_t> sample;
            if (!session.TakeSample(parsed, &sample)) {
                continue;
            }
            bool user = false;
            for (const auto& sm : parsed.submessages) {
                if (sm.id == keel::rtps::kSubmessageIdData &&
                    sm.writer_id != keel::rtps::kEntityIdSedpPublicationsWriter &&
                    sm.writer_id != keel::rtps::kEntityIdSedpSubscriptionsWriter &&
                    sm.writer_id != keel::rtps::kEntityIdSpdpWriter) {
                    user = true;
                }
                if (sm.id == keel::net::kSmDataFrag) {
                    user = true;
                }
            }
            if (user && sample.size() == 16) {
                got_sample = true;
                sample_bytes = sample.size();
                break;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    ::kill(child, SIGTERM);
    int status = 0;
    ::waitpid(child, &status, 0);
    for (int fd : fds) {
        ::close(fd);
    }
    if (!got_sample) {
        std::printf("对端二进制在，但没有订到 16 字节样本 topic=%s type=%s matched=%d\n",
                    topic.c_str(), type_name.c_str(), matched ? 1 : 0);
        return 1;
    }
    std::printf("subscribed topic=%s type=%s bytes=%zu\n", topic.c_str(), type_name.c_str(),
                sample_bytes);
    return 0;
}
