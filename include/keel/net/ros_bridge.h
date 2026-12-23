// ROS 2 桥的转发核。进程 keel-ros-bridge 调用它。不链接 rclcpp，也不进 keel 核心。
// 每条路由有自己的 payload_bytes。类型名来自调用方（--reflect 的 manifest），不在这里猜哈希。

#pragma once

#include "keel/cdr.h"
#include "keel/net/rtps_session.h"

#include <cstdlib>

#include <array>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace keel::net {

struct RosRoute {
    std::string channel;
    std::string topic;
    std::string type_name;
    bool outbound = true;
    size_t payload_bytes = 0;
};

inline bool RosRequestTopic(const std::string& topic) {
    return topic.find("rq/") != std::string::npos || topic.find("/Request") != std::string::npos ||
           topic.find("Request") != std::string::npos;
}

inline std::string RosServiceName(const std::string& topic) {
    std::string name = topic;
    while (!name.empty() && name.front() == '/') {
        name.erase(name.begin());
    }
    if (name.rfind("rq/", 0) == 0) {
        name = name.substr(3);
    }
    if (name.rfind("rr/", 0) == 0) {
        name = name.substr(3);
    }
    const char* suffixes[] = {"Request", "Reply", "/Request", "/Reply"};
    for (const char* suffix : suffixes) {
        const size_t n = std::strlen(suffix);
        if (name.size() > n && name.compare(name.size() - n, n, suffix) == 0) {
            name.resize(name.size() - n);
            break;
        }
    }
    while (!name.empty() && name.back() == '/') {
        name.pop_back();
    }
    return name;
}

inline void ApplyEndpointQos(const EndpointDesc& endpoint, bool* replay_retained, uint64_t* deadline_ns,
                             bool* reliable) {
    if (replay_retained != nullptr) {
        *replay_retained = endpoint.has_durability && endpoint.durability != 0;
    }
    if (deadline_ns != nullptr && endpoint.has_deadline) {
        *deadline_ns = endpoint.deadline_ns;
    }
    if (reliable != nullptr && endpoint.has_reliability) {
        *reliable = endpoint.reliable;
    }
}

struct RosBridge {
    uint64_t in_dropped = 0;
    uint64_t out_frames = 0;

    bool ForwardOut(const RosRoute& route, const void* payload, size_t len, uint64_t sn,
                    std::vector<uint8_t>* rtps) {
        if (rtps == nullptr || route.payload_bytes == 0 || len > route.payload_bytes) {
            ++in_dropped;
            return false;
        }
        std::array<uint8_t, 12> prefix{};
        MessageBuilder builder(rtps::Header{});
        (void)prefix;
        builder.InfoTs(0, 0);
        std::vector<uint8_t> encapsulated(4 + len);
        const size_t wrote = rtps::SerializeEncapsulatedPayload(
            encapsulated.data(), encapsulated.size(), rtps::Encapsulation{}, payload, len);
        if (wrote == 0 || !builder.Data(sn, encapsulated.data(), wrote, 0x102)) {
            ++in_dropped;
            return false;
        }
        *rtps = builder.bytes();
        ++out_frames;
        return true;
    }

    bool ForwardIn(const RosRoute& route, const ParsedMessage& message, std::vector<uint8_t>* keel_bytes) {
        if (keel_bytes == nullptr) return false;
        for (const ParsedSubmessage& sm : message.submessages) {
            if (sm.id != rtps::kSubmessageIdData && sm.id != kSmDataFrag) continue;
            const void* cdr = nullptr;
            size_t cdr_len = 0;
            if (sm.payload.size() >= 4 &&
                rtps::ParseEncapsulatedPayload(sm.payload.data(), sm.payload.size(), nullptr, &cdr,
                                               &cdr_len)) {
                if (cdr_len > route.payload_bytes) {
                    ++in_dropped;
                    return false;
                }
                keel_bytes->assign(static_cast<const uint8_t*>(cdr),
                                   static_cast<const uint8_t*>(cdr) + cdr_len);
                return true;
            }
            if (sm.payload.size() > route.payload_bytes) {
                ++in_dropped;
                return false;
            }
            *keel_bytes = sm.payload;
            return true;
        }
        ++in_dropped;
        return false;
    }
};

inline bool LoadRoutes(const std::string& routes, const std::string& reflect,
                       std::vector<RosRoute>* out, std::string* error) {
    if (out == nullptr) return false;
    out->clear();
    std::istringstream lines(routes);
    std::string line;
    while (std::getline(lines, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream row(line);
        RosRoute route;
        std::string direction;
        if (!(row >> route.channel >> route.topic >> route.type_name >> direction >> route.payload_bytes)) {
            if (error != nullptr) *error = "路由行字段不够";
            return false;
        }
        route.outbound = direction == "out";
        if (keel::cdr::ParseBoundedType(route.type_name.c_str()).kind ==
            keel::cdr::BoundedKind::kUnbounded) {
            if (error != nullptr) *error = "无界 CDR 类型拒绝：" + route.type_name;
            return false;
        }
        if (reflect.find(route.type_name) == std::string::npos) {
            if (error != nullptr) *error = "类型名不在 reflect manifest 里";
            return false;
        }
        out->push_back(route);
    }
    return !out->empty();
}

}  // namespace keel::net
