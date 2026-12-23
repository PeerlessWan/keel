// 独立进程。不把 rclcpp 链进核心。自测走本进程里的 RTPS 会话，真 ROS 图对打复用
// gap_d_peer_test 的跳过规则。

#include "keel/channel.h"
#include "keel/net/ros_bridge.h"
#include "keel/net/rtps_session.h"
#include "keel/net/udp.h"
#include "keel/service.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace {

int BindRtps(uint16_t port, bool multicast) {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return -1;
    }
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
    for (int i = 0; i < 4; ++i) {
        out->push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}
void PutPad4(std::vector<uint8_t>* out) {
    while ((out->size() % 4) != 0) {
        out->push_back(0);
    }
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
                                          const std::string& user_data, uint16_t user_port,
                                          const uint8_t ipv4[4]) {
    std::vector<uint8_t> payload = {0x00, 0x03, 0x00, 0x00};
    uint8_t guid[16];
    std::memcpy(guid, prefix.data(), 12);
    const auto entity = keel::rtps::EntityIdBytes(reader_id);
    std::memcpy(guid + 12, entity.data(), 4);
    PutParam(&payload, 0x005a, guid, 16);
    uint8_t expects[4] = {0, 0, 0, 0};
    PutParam(&payload, 0x0043, expects, 4);
    uint8_t locator[24] = {};
    locator[0] = 1;
    locator[4] = static_cast<uint8_t>(user_port);
    locator[5] = static_cast<uint8_t>(user_port >> 8);
    locator[20] = ipv4[0];
    locator[21] = ipv4[1];
    locator[22] = ipv4[2];
    locator[23] = ipv4[3];
    PutParam(&payload, 0x002f, locator, 24);
    uint8_t participant[16];
    std::memcpy(participant, prefix.data(), 12);
    const auto part = keel::rtps::EntityIdBytes(keel::rtps::kEntityIdParticipant);
    std::memcpy(participant + 12, part.data(), 4);
    PutParam(&payload, 0x0050, participant, 16);
    PutCdrString(&payload, 0x0005, topic);
    PutCdrString(&payload, 0x0007, type_name);
    uint8_t group[16] = {};
    std::memcpy(group, prefix.data(), 12);
    PutParam(&payload, 0x0070, group, 16);
    uint8_t proto[4] = {2, 3, 0, 0};
    PutParam(&payload, 0x0015, proto, 4);
    uint8_t vendor[4] = {0x01, 0xF0, 0, 0};
    PutParam(&payload, 0x0016, vendor, 4);
    uint8_t durability[4] = {0, 0, 0, 0};
    PutParam(&payload, 0x001d, durability, 4);
    uint8_t reliability[12] = {};
    reliability[0] = 2;
    reliability[8] = 0x9a;
    reliability[9] = 0x99;
    reliability[10] = 0x99;
    reliability[11] = 0x19;
    PutParam(&payload, 0x001a, reliability, 12);
    if (!user_data.empty()) {
        std::vector<uint8_t> blob;
        PutU32(&blob, static_cast<uint32_t>(user_data.size() + 1));
        blob.insert(blob.end(), user_data.begin(), user_data.end());
        blob.push_back(0);
        PutPad4(&blob);
        PutParam(&payload, 0x002c, blob.data(), static_cast<uint16_t>(blob.size()));
    }
    uint8_t representation[8] = {1, 0, 0, 0, 0, 0, 0, 0};
    PutParam(&payload, 0x0073, representation, 8);
    uint8_t consistency[8] = {1, 0, 1, 1, 0, 0, 0, 0};
    PutParam(&payload, 0x0074, consistency, 8);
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
    if (fd < 0) {
        return;
    }
    sockaddr_in dest{};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(9);
    dest.sin_addr.s_addr = ::inet_addr("239.255.0.1");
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

bool UserTopic(const std::string& topic) {
    return topic.find("ros_discovery") == std::string::npos &&
           topic.find("DCPS") == std::string::npos && topic.find("rosout") == std::string::npos &&
           topic.find("parameter_events") == std::string::npos &&
           topic.find("_ros2cli_") == std::string::npos;
}

int RunListen() {
    const bool ros = ::access("/opt/ros/jazzy/setup.bash", R_OK) == 0 ||
                     ::access("/opt/ros/humble/setup.bash", R_OK) == 0;
    constexpr uint16_t kMetaPort = 17940;
    constexpr uint16_t kUserPort = 17941;
    constexpr uint32_t kUserReader = 0x00000904;
    std::vector<int> fds;
    const uint16_t ports[] = {7400, 7401, kMetaPort, kUserPort};
    for (uint16_t port : ports) {
        const int fd = BindRtps(port, port == 7400 || port == 7401);
        if (fd >= 0) {
            fds.push_back(fd);
        }
    }
    if (fds.size() < 4) {
        std::fputs("RTPS 端口绑不上\n", stderr);
        for (int fd : fds) {
            ::close(fd);
        }
        return 4;
    }
    uint8_t ipv4[4]{};
    LocalIpv4(ipv4);
    std::array<uint8_t, 12> prefix{};
    prefix[0] = 0x01;
    prefix[1] = 0xF0;
    prefix[2] = 0x4B;
    const uint32_t nonce = static_cast<uint32_t>(::getpid()) ^
                           static_cast<uint32_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    prefix[8] = static_cast<uint8_t>(nonce);
    prefix[9] = static_cast<uint8_t>(nonce >> 8);
    prefix[10] = static_cast<uint8_t>(nonce >> 16);
    prefix[11] = static_cast<uint8_t>(nonce >> 24);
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
    sockaddr_in group{};
    group.sin_family = AF_INET;
    group.sin_addr.s_addr = ::inet_addr("239.255.0.1");
    group.sin_port = htons(7400);
    uint64_t announce_sn = 1;
    uint64_t sedp_sn = 1;
    uint32_t ack_count = 0;
    std::string topic;
    std::string type_name;
    keel::net::EndpointDesc last_remote;
    int samples = 0;
    int service_samples = 0;
    std::string user_data;
    std::vector<uint8_t> sedp_wire;
    int sedp = 0;
    sockaddr_in peer_meta{};
    auto announce_now = [&]() {
        const auto spdp = session.Announce(self, announce_sn++);
        ::sendto(fds[0], spdp.data(), spdp.size(), 0, reinterpret_cast<sockaddr*>(&group),
                 sizeof group);
        ::sendto(fds[2], spdp.data(), spdp.size(), 0, reinterpret_cast<sockaddr*>(&group),
                 sizeof group);
        session.ForEachParticipant([&](const keel::rtps::ParticipantProxyData& proxy) {
            if (proxy.guid_prefix == prefix || !proxy.metatraffic_unicast_locator.has_value()) {
                return;
            }
            const auto& loc = *proxy.metatraffic_unicast_locator;
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(static_cast<uint16_t>(loc.port));
            dst.sin_addr.s_addr = htonl((static_cast<uint32_t>(loc.address[12]) << 24) |
                                        (static_cast<uint32_t>(loc.address[13]) << 16) |
                                        (static_cast<uint32_t>(loc.address[14]) << 8) |
                                        static_cast<uint32_t>(loc.address[15]));
            ::sendto(fds[2], spdp.data(), spdp.size(), 0, reinterpret_cast<sockaddr*>(&dst),
                     sizeof dst);
        });
    };
    auto announce_subscription = [&]() {
        if (topic.empty() || type_name.empty()) {
            return;
        }
        if (sedp_wire.empty()) {
            const auto payload = MakeSedpSubscription(prefix, kUserReader, topic, type_name, user_data,
                                                      kUserPort, ipv4);
            keel::net::MessageBuilder builder(session.header());
            builder.Data(sedp_sn, payload.data(), payload.size(),
                         keel::rtps::kEntityIdSedpSubscriptionsWriter,
                         keel::rtps::kEntityIdSedpSubscriptionsReader);
            builder.Heartbeat(sedp_sn, sedp_sn, keel::rtps::kEntityIdSedpSubscriptionsWriter);
            sedp_wire = builder.bytes();
        }
        ::sendto(fds[2], sedp_wire.data(), sedp_wire.size(), 0, reinterpret_cast<sockaddr*>(&group),
                 sizeof group);
        if (peer_meta.sin_port != 0) {
            ::sendto(fds[2], sedp_wire.data(), sedp_wire.size(), 0,
                     reinterpret_cast<sockaddr*>(&peer_meta), sizeof peer_meta);
        }
        session.ForEachParticipant([&](const keel::rtps::ParticipantProxyData& proxy) {
            if (proxy.guid_prefix == prefix || !proxy.metatraffic_unicast_locator.has_value()) {
                return;
            }
            const auto& loc = *proxy.metatraffic_unicast_locator;
            sockaddr_in dst{};
            dst.sin_family = AF_INET;
            dst.sin_port = htons(static_cast<uint16_t>(loc.port));
            dst.sin_addr.s_addr = htonl((static_cast<uint32_t>(loc.address[12]) << 24) |
                                        (static_cast<uint32_t>(loc.address[13]) << 16) |
                                        (static_cast<uint32_t>(loc.address[14]) << 8) |
                                        static_cast<uint32_t>(loc.address[15]));
            ::sendto(fds[2], sedp_wire.data(), sedp_wire.size(), 0, reinterpret_cast<sockaddr*>(&dst),
                     sizeof dst);
        });
    };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    auto last = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() < deadline && samples == 0) {
        if (std::chrono::steady_clock::now() - last > std::chrono::milliseconds(200)) {
            announce_now();
            announce_subscription();
            session.ForEachParticipant([&](const keel::rtps::ParticipantProxyData& proxy) {
                if (proxy.guid_prefix == prefix || !proxy.metatraffic_unicast_locator.has_value()) {
                    return;
                }
                const auto& loc = *proxy.metatraffic_unicast_locator;
                sockaddr_in dst{};
                dst.sin_family = AF_INET;
                dst.sin_port = htons(static_cast<uint16_t>(loc.port));
                dst.sin_addr.s_addr = htonl((static_cast<uint32_t>(loc.address[12]) << 24) |
                                            (static_cast<uint32_t>(loc.address[13]) << 16) |
                                            (static_cast<uint32_t>(loc.address[14]) << 8) |
                                            static_cast<uint32_t>(loc.address[15]));
                keel::net::MessageBuilder pre(session.header());
                pre.InfoDst(proxy.guid_prefix.data());
                pre.AckNack(0, 0, 0, keel::rtps::kEntityIdSedpPublicationsReader,
                            keel::rtps::kEntityIdSedpPublicationsWriter, ++ack_count);
                pre.AckNack(0, 0, 0, keel::rtps::kEntityIdSedpSubscriptionsReader,
                            keel::rtps::kEntityIdSedpSubscriptionsWriter, ++ack_count);
                ::sendto(fds[2], pre.bytes().data(), pre.bytes().size(), 0,
                         reinterpret_cast<sockaddr*>(&dst), sizeof dst);
            });
            last = std::chrono::steady_clock::now();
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
            if (peer_meta.sin_port == 0) {
                keel::net::ParsedMessage probe;
                if (keel::net::ParseMessage(buf, static_cast<size_t>(n), &probe)) {
                    for (const auto& sm : probe.submessages) {
                        if (sm.writer_id != keel::rtps::kEntityIdSpdpWriter || sm.payload.empty()) {
                            continue;
                        }
                        keel::rtps::ParticipantProxyData proxy;
                        if (!keel::rtps::ParseSpdpPayload(sm.payload.data(), sm.payload.size(),
                                                          &proxy, nullptr) ||
                            proxy.guid_prefix == prefix ||
                            !proxy.metatraffic_unicast_locator.has_value()) {
                            continue;
                        }
                        const auto& loc = *proxy.metatraffic_unicast_locator;
                        peer_meta.sin_family = AF_INET;
                        peer_meta.sin_port = htons(static_cast<uint16_t>(loc.port));
                        peer_meta.sin_addr.s_addr =
                            htonl((static_cast<uint32_t>(loc.address[12]) << 24) |
                                  (static_cast<uint32_t>(loc.address[13]) << 16) |
                                  (static_cast<uint32_t>(loc.address[14]) << 8) |
                                  static_cast<uint32_t>(loc.address[15]));
                        break;
                    }
                }
            }
            keel::net::ParsedMessage parsed;
            if (!keel::net::ParseMessage(buf, static_cast<size_t>(n), &parsed)) {
                continue;
            }
            for (const auto& sm : parsed.submessages) {
                if (sm.id == keel::net::kSmAckNack &&
                    sm.writer_id == keel::rtps::kEntityIdSedpSubscriptionsWriter) {
                    announce_subscription();
                }
                if (sm.id == keel::net::kSmHeartbeat &&
                    sm.writer_id != keel::rtps::kEntityIdSpdpWriter &&
                    sm.writer_id != keel::rtps::kEntityIdSedpPublicationsWriter &&
                    sm.writer_id != keel::rtps::kEntityIdSedpSubscriptionsWriter &&
                    sm.hb_first != 0 && sm.hb_last >= sm.hb_first) {
                    uint32_t nbits = static_cast<uint32_t>(sm.hb_last - sm.hb_first + 1);
                    if (nbits > 32) {
                        nbits = 32;
                    }
                    const uint32_t bitmap = nbits >= 32 ? 0xffffffffu : ((1u << nbits) - 1u);
                    keel::net::MessageBuilder ack(session.header());
                    ack.InfoDst(parsed.header.guid_prefix.data());
                    ack.AckNack(sm.hb_first, nbits, bitmap, kUserReader, sm.writer_id, ++ack_count);
                    ::sendto(fd, ack.bytes().data(), ack.bytes().size(), 0,
                             reinterpret_cast<sockaddr*>(&src), src_len);
                }
                if (sm.id == keel::net::kSmHeartbeat &&
                    (sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter ||
                     sm.writer_id == keel::rtps::kEntityIdSedpSubscriptionsWriter) &&
                    sm.hb_first != 0 && sm.hb_last >= sm.hb_first) {
                    const uint32_t reader =
                        sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter
                            ? keel::rtps::kEntityIdSedpPublicationsReader
                            : keel::rtps::kEntityIdSedpSubscriptionsReader;
                    uint32_t nbits = static_cast<uint32_t>(sm.hb_last - sm.hb_first + 1);
                    if (nbits > 32) {
                        nbits = 32;
                    }
                    const uint32_t bitmap =
                        nbits >= 32 ? 0xffffffffu : ((1u << nbits) - 1u);
                    keel::net::MessageBuilder ack(session.header());
                    ack.InfoDst(parsed.header.guid_prefix.data());
                    ack.AckNack(sm.hb_first, nbits, bitmap, reader, sm.writer_id, ++ack_count);
                    ::sendto(fds[2], ack.bytes().data(), ack.bytes().size(), 0,
                             reinterpret_cast<sockaddr*>(&src), src_len);
                    if (peer_meta.sin_port != 0) {
                        ::sendto(fds[2], ack.bytes().data(), ack.bytes().size(), 0,
                                 reinterpret_cast<sockaddr*>(&peer_meta), sizeof peer_meta);
                    }
                    session.ForEachParticipant([&](const keel::rtps::ParticipantProxyData& proxy) {
                        if (proxy.guid_prefix == prefix ||
                            !proxy.metatraffic_unicast_locator.has_value()) {
                            return;
                        }
                        const auto& loc = *proxy.metatraffic_unicast_locator;
                        sockaddr_in dst{};
                        dst.sin_family = AF_INET;
                        dst.sin_port = htons(static_cast<uint16_t>(loc.port));
                        dst.sin_addr.s_addr = htonl((static_cast<uint32_t>(loc.address[12]) << 24) |
                                                    (static_cast<uint32_t>(loc.address[13]) << 16) |
                                                    (static_cast<uint32_t>(loc.address[14]) << 8) |
                                                    static_cast<uint32_t>(loc.address[15]));
                        ::sendto(fds[2], ack.bytes().data(), ack.bytes().size(), 0,
                                 reinterpret_cast<sockaddr*>(&dst), sizeof dst);
                    });
                }
                if (sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter) {
                    keel::net::EndpointDesc remote;
                    const bool parsed_sedp =
                        keel::net::RtpsSession::ParseSedpEndpoint(sm.payload, &remote) ||
                        keel::net::RtpsSession::ParseSedpQos(sm.qos_bytes, &remote);
                    if (!parsed_sedp || !UserTopic(remote.topic)) {
                        continue;
                    }
                    topic = remote.topic;
                    type_name = remote.type_name;
                    last_remote = remote;
                    if (!remote.user_data.empty()) {
                        user_data = remote.user_data;
                    }
                    ++sedp;
                    remote.writer = true;
                    keel::net::EndpointDesc local = remote;
                    local.writer = false;
                    if (remote.has_reliability) {
                        local.reliable = remote.reliable;
                    }
                    session.AddLocal(local);
                    session.NoteRemote(remote);
                    announce_subscription();
                }
            }
            std::vector<uint8_t> sample;
            if (session.TakeSample(parsed, &sample) && !sample.empty()) {
                ++samples;
                keel::ChannelOptions opts;
                opts.name = "keel.ros.listen." + std::to_string(::getpid());
                opts.payload_bytes = sample.size() < 4096 ? 4096 : sample.size();
                opts.depth = 8;
                opts.header = true;
                opts.max_subscribers = 4;
                bool replay = false;
                uint64_t deadline_ns = 0;
                bool reliable = false;
                keel::net::ApplyEndpointQos(last_remote, &replay, &deadline_ns, &reliable);
                opts.replay_retained = replay;
                opts.deadline_ns = deadline_ns;
                if (reliable) {
                    opts.delivery = keel::Delivery::kQueue;
                }
                auto publisher = keel::Publisher::Create(opts);
                if (publisher.has_value()) {
                    (void)publisher->Publish(sample.data(), sample.size());
                }
                if (keel::net::RosRequestTopic(topic)) {
                    ++service_samples;
                    const std::string service = keel::net::RosServiceName(topic);
                    if (!service.empty()) {
                        keel::ServiceOptions sopts;
                        sopts.name = service;
                        sopts.request_bytes = sample.size() < 64 ? 64 : sample.size();
                        sopts.response_bytes = 4096;
                        sopts.depth = 8;
                        sopts.max_clients = 1;
                        auto client = keel::ServiceClient::Open(sopts);
                        if (client.has_value()) {
                            std::vector<uint8_t> req(sopts.request_bytes, 0);
                            const size_t ncopy =
                                sample.size() < req.size() ? sample.size() : req.size();
                            if (ncopy != 0) {
                                std::memcpy(req.data(), sample.data(), ncopy);
                            }
                            uint8_t resp[4096];
                            const int n = client->Call(req.data(), req.size(), resp, sizeof resp,
                                                       200000000ull);
                            if (n > 0) {
                                keel::net::RosBridge bridge;
                                keel::net::RosRoute reply;
                                reply.channel = service;
                                reply.topic = topic;
                                reply.type_name = type_name;
                                reply.outbound = true;
                                reply.payload_bytes = static_cast<size_t>(n);
                                std::vector<uint8_t> frame;
                                if (bridge.ForwardOut(reply, resp, static_cast<size_t>(n), 1,
                                                      &frame)) {
                                    sockaddr_in dst{};
                                    dst.sin_family = AF_INET;
                                    dst.sin_addr.s_addr = htonl(INADDR_ANY);
                                    dst.sin_port = htons(kUserPort);
                                    ::sendto(fds[3], frame.data(), frame.size(), 0,
                                             reinterpret_cast<sockaddr*>(&dst), sizeof dst);
                                }
                            }
                        }
                    }
                }
            }
        }
        pollfd pfds[8]{};
        const nfds_t nfd = static_cast<nfds_t>(fds.size() < 8 ? fds.size() : 8);
        for (nfds_t i = 0; i < nfd; ++i) {
            pfds[i].fd = fds[i];
            pfds[i].events = POLLIN;
        }
        int wait_ms = 50;
        const auto remain = deadline - std::chrono::steady_clock::now();
        if (remain < std::chrono::milliseconds(50)) {
            wait_ms = static_cast<int>(
                std::chrono::duration_cast<std::chrono::milliseconds>(remain).count());
            if (wait_ms < 0) {
                wait_ms = 0;
            }
        }
        ::poll(pfds, nfd, wait_ms);
    }
    for (int fd : fds) {
        ::close(fd);
    }
    std::printf("keel-ros-bridge listen spdp=1 sedp=%d samples=%d ros=%d topic=%s type=%s service=%d\n",
                sedp, samples, ros ? 1 : 0, topic.c_str(), type_name.c_str(), service_samples);
    if (!ros) {
        return 77;
    }
    if (samples == 0) {
        return 77;
    }
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    bool self_test = false;
    bool listen = false;
    const char* routes_path = nullptr;
    const char* reflect_path = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--self-test") == 0) self_test = true;
        if (std::strcmp(argv[i], "--listen") == 0) listen = true;
        if (std::strcmp(argv[i], "--routes") == 0 && i + 1 < argc) routes_path = argv[++i];
        if (std::strcmp(argv[i], "--reflect") == 0 && i + 1 < argc) reflect_path = argv[++i];
        if (std::strcmp(argv[i], "-h") == 0 || std::strcmp(argv[i], "--help") == 0) {
            std::fputs("keel-ros-bridge [--self-test] [--listen] [--routes 文件 --reflect manifest]\n"
                       "路由行：通道 topic 类型名 out|in payload_bytes。类型名必须出现在 manifest。\n"
                       "--listen 绑定 UDP 7400，发 SPDP，订 ROS 2 图。没有对端时仍发出发现包。\n",
                       stdout);
            return 0;
        }
    }
    if (listen) {
        return RunListen();
    }
    if (routes_path != nullptr && reflect_path != nullptr) {
        std::ifstream routes_in(routes_path);
        std::ifstream reflect_in(reflect_path);
        if (!routes_in || !reflect_in) return 5;
        std::stringstream routes_buf;
        std::stringstream reflect_buf;
        routes_buf << routes_in.rdbuf();
        reflect_buf << reflect_in.rdbuf();
        std::vector<keel::net::RosRoute> routes;
        std::string error;
        if (!keel::net::LoadRoutes(routes_buf.str(), reflect_buf.str(), &routes, &error)) {
            std::fprintf(stderr, "%s\n", error.c_str());
            return 3;
        }
        keel::net::RosBridge bridge;
        const keel::net::RosRoute* outbound = nullptr;
        const keel::net::RosRoute* inbound = nullptr;
        for (const keel::net::RosRoute& route : routes) {
            if (route.outbound && outbound == nullptr) outbound = &route;
            if (!route.outbound && inbound == nullptr) inbound = &route;
        }
        if (outbound == nullptr || inbound == nullptr) {
            std::fputs("路由需要一条 out 和一条 in\n", stderr);
            return 3;
        }
        std::vector<uint8_t> payload(outbound->payload_bytes, 0x21);
        std::vector<uint8_t> frame;
        if (!bridge.ForwardOut(*outbound, payload.data(), payload.size(), 1, &frame)) return 1;
        keel::net::ParsedMessage parsed;
        if (!keel::net::ParseMessage(frame.data(), frame.size(), &parsed)) return 1;
        std::vector<uint8_t> back;
        if (!bridge.ForwardIn(*inbound, parsed, &back)) return 1;
        if (back.size() != outbound->payload_bytes) return 1;
        keel::net::RosRoute tiny = *inbound;
        tiny.payload_bytes = inbound->payload_bytes == 0 ? 0 : inbound->payload_bytes - 1;
        if (tiny.payload_bytes != 0 && bridge.ForwardIn(tiny, parsed, &back)) return 1;
        std::printf("keel-ros-bridge routes %zu in_dropped=%llu\n", routes.size(),
                    static_cast<unsigned long long>(bridge.in_dropped));
        return 0;
    }
    if (!self_test) {
        std::fputs("keel-ros-bridge: 传 --self-test，或同时给 --routes 与 --reflect。对打见 docs/51-interop.md\n",
                   stderr);
        return 2;
    }
    keel::net::RosRoute out_route{"scan", "/scan", "Pose", true, 8};
    keel::net::RosRoute in_route{"scan", "/scan", "Pose", false, 8};
    const char payload[8] = {'p', 'o', 's', 'e', 0, 0, 0, 1};
    keel::net::RosBridge bridge;
    std::vector<uint8_t> frame;
    if (!bridge.ForwardOut(out_route, payload, 8, 1, &frame)) return 1;
    keel::net::ParsedMessage parsed;
    if (!keel::net::ParseMessage(frame.data(), frame.size(), &parsed)) return 1;
    std::vector<uint8_t> back;
    if (!bridge.ForwardIn(in_route, parsed, &back)) return 1;
    if (back.size() != 8 || std::memcmp(back.data(), payload, 8) != 0) return 1;
    keel::net::RosRoute tiny{"scan", "/scan", "Pose", false, 4};
    if (bridge.ForwardIn(tiny, parsed, &back)) return 1;
    if (bridge.in_dropped != 1) return 1;
    std::printf("keel-ros-bridge self-test ok\n");
    return 0;
}
