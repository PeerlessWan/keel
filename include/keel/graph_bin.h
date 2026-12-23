// 二进制部署图。keel-run 看到 KEELBIN2/KEELBIN3 就只读这份，不再解析 YAML。
// KEELBIN1 是瘦格式，丢掉 period/let/QoS/auth，不能当完整图启动。
// 当前写出魔数是 KEELBIN3，并带上 discipline 与 poll_mode。

#pragma once

#include "keel/deployment.h"

#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace keel {

inline constexpr char kGraphBinMagicV1[8] = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '1'};
inline constexpr char kGraphBinMagicV2[8] = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '2'};
inline constexpr char kGraphBinMagic[8] = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '3'};

inline bool LooksLikeGraphBin(const void* data, size_t n) {
    if (data == nullptr || n < 8) {
        return false;
    }
    return std::memcmp(data, kGraphBinMagic, 8) == 0 || std::memcmp(data, kGraphBinMagicV2, 8) == 0 ||
           std::memcmp(data, kGraphBinMagicV1, 8) == 0;
}

inline bool IsGraphBinV1(const void* data, size_t n) {
    return data != nullptr && n >= 8 && std::memcmp(data, kGraphBinMagicV1, 8) == 0;
}

inline bool IsGraphBinV2(const void* data, size_t n) {
    return data != nullptr && n >= 8 && std::memcmp(data, kGraphBinMagicV2, 8) == 0;
}

inline bool IsGraphBinV3(const void* data, size_t n) {
    return data != nullptr && n >= 8 && std::memcmp(data, kGraphBinMagic, 8) == 0;
}

/// 拓扑来自图文件，执行器与进程池来自部署文件。运行时仍只看见一份 GraphSpec。
inline deploy::GraphSpec MergeGraphDeploy(deploy::GraphSpec graph, const deploy::GraphSpec& deploy) {
    if (!deploy.executors.empty()) {
        graph.executors = deploy.executors;
    }
    if (!deploy.component_executor.empty()) {
        graph.component_executor = deploy.component_executor;
    }
    if (!deploy.process_pool_bytes.empty()) {
        graph.process_pool_bytes = deploy.process_pool_bytes;
    }
    if (deploy.cpu_threshold > 0.0 && deploy.cpu_threshold <= 1.0) {
        graph.cpu_threshold = deploy.cpu_threshold;
    }
    if (deploy.watchdog.enabled || deploy.watchdog.timeout_ns != 0) {
        graph.watchdog = deploy.watchdog;
    }
    if (deploy.transport != deploy::GraphSpec::TransportKind::kShm || !deploy.udp_peer.empty()) {
        graph.transport = deploy.transport;
        graph.udp_bind = deploy.udp_bind;
        graph.udp_peer = deploy.udp_peer;
    }
    if (!deploy.time_base.empty()) {
        graph.time_base = deploy.time_base;
    }
    if (deploy.udp_aead_declared) {
        graph.udp_aead = deploy.udp_aead;
        graph.udp_aead_declared = true;
    }
    if (deploy.rtps_gateway) {
        graph.rtps_gateway = true;
    }
    if (!deploy.udp_peers.empty()) {
        graph.udp_peers = deploy.udp_peers;
    }
    if (deploy.chain_deadline_ns != 0) {
        graph.chain_deadline_ns = deploy.chain_deadline_ns;
    }
    if (deploy.supervise_restarts != 0) {
        graph.supervise_restarts = deploy.supervise_restarts;
    }
    return graph;
}

inline void AppendU8(std::vector<uint8_t>* out, uint8_t value) { out->push_back(value); }

inline void AppendU32(std::vector<uint8_t>* out, uint32_t value) {
    for (int i = 0; i < 4; ++i) out->push_back(static_cast<uint8_t>(value >> (8 * i)));
}

inline void AppendU64(std::vector<uint8_t>* out, uint64_t value) {
    for (int i = 0; i < 8; ++i) out->push_back(static_cast<uint8_t>(value >> (8 * i)));
}

inline void AppendF64(std::vector<uint8_t>* out, double value) {
    uint64_t bits = 0;
    static_assert(sizeof(bits) == sizeof(value), "f64 bits");
    std::memcpy(&bits, &value, sizeof(bits));
    AppendU64(out, bits);
}

inline void AppendStr(std::vector<uint8_t>* out, const std::string& text) {
    AppendU32(out, static_cast<uint32_t>(text.size()));
    out->insert(out->end(), text.begin(), text.end());
}

inline void AppendBool(std::vector<uint8_t>* out, bool value) { AppendU8(out, value ? 1 : 0); }

inline uint8_t DeliveryCode(deploy::Delivery delivery) {
    switch (delivery) {
        case deploy::Delivery::kQueue:
            return 1;
        case deploy::Delivery::kDropOldest:
            return 2;
        case deploy::Delivery::kLatest:
        default:
            return 0;
    }
}

inline deploy::Delivery DeliveryFromCode(uint8_t code) {
    if (code == 1) return deploy::Delivery::kQueue;
    if (code == 2) return deploy::Delivery::kDropOldest;
    return deploy::Delivery::kLatest;
}

inline void AppendTypeId(std::vector<uint8_t>* out, const deploy::TypeId& type) {
    AppendU64(out, type.layout_hash);
    AppendU32(out, type.size);
    AppendStr(out, type.name);
}

inline void AppendQos(std::vector<uint8_t>* out, const Qos& qos) {
    AppendU8(out, static_cast<uint8_t>(qos.reliability));
    AppendU8(out, static_cast<uint8_t>(qos.durability));
    AppendU8(out, static_cast<uint8_t>(qos.history));
    AppendU32(out, static_cast<uint32_t>(qos.depth));
    AppendU64(out, qos.deadline_ns);
    AppendU64(out, qos.lifespan_ns);
    AppendU64(out, qos.liveliness_ns);
}

inline void AppendStringList(std::vector<uint8_t>* out, const std::vector<std::string>& items) {
    AppendU32(out, static_cast<uint32_t>(items.size()));
    for (const std::string& item : items) {
        AppendStr(out, item);
    }
}

inline void AppendDeliveryMap(std::vector<uint8_t>* out,
                              const std::map<std::string, deploy::Delivery>& items) {
    AppendU32(out, static_cast<uint32_t>(items.size()));
    for (const auto& entry : items) {
        AppendStr(out, entry.first);
        AppendU8(out, DeliveryCode(entry.second));
    }
}

inline void AppendTypeMap(std::vector<uint8_t>* out, const std::map<std::string, deploy::TypeId>& items) {
    AppendU32(out, static_cast<uint32_t>(items.size()));
    for (const auto& entry : items) {
        AppendStr(out, entry.first);
        AppendTypeId(out, entry.second);
    }
}

inline bool SaveGraph(const deploy::GraphSpec& graph, std::vector<uint8_t>* out) {
    if (out == nullptr) return false;
    out->assign(kGraphBinMagic, kGraphBinMagic + 8);
    AppendU32(out, 3);

    AppendU32(out, static_cast<uint32_t>(graph.channels.size()));
    for (const deploy::ChannelSpec& channel : graph.channels) {
        AppendStr(out, channel.name);
        AppendU32(out, static_cast<uint32_t>(channel.payload_bytes));
        AppendU32(out, static_cast<uint32_t>(channel.history));
        AppendBool(out, channel.depth_declared);
        AppendU8(out, DeliveryCode(channel.delivery));
        AppendU32(out, static_cast<uint32_t>(channel.subscribers));
        AppendBool(out, channel.many);
        AppendTypeId(out, channel.type);
        AppendU8(out, static_cast<uint8_t>(channel.auth));
        AppendU8(out, static_cast<uint8_t>(channel.integrity));
        AppendU64(out, channel.lease_timeout_ns);
        AppendU32(out, channel.poison_after);
        AppendBool(out, channel.header);
        AppendBool(out, channel.variable);
        AppendBool(out, channel.notify);
        AppendBool(out, channel.hugepage);
        AppendBool(out, channel.has_qos);
        AppendQos(out, channel.qos);
        AppendStringList(out, channel.merge_from);
    }

    AppendU32(out, static_cast<uint32_t>(graph.components.size()));
    for (const deploy::ComponentSpec& component : graph.components) {
        AppendStr(out, component.name);
        AppendStr(out, component.process);
        AppendStringList(out, component.inputs);
        AppendStringList(out, component.outputs);
        AppendBool(out, component.let);
        AppendF64(out, component.period_ms);
        AppendF64(out, component.wcet_us);
        AppendF64(out, component.jitter_bound_ms);
        AppendDeliveryMap(out, component.input_delivery);
        AppendTypeMap(out, component.input_types);
        AppendTypeMap(out, component.output_types);
        AppendTypeMap(out, component.service_request_types);
        AppendTypeMap(out, component.service_response_types);
        AppendF64(out, component.latency_ms);
        AppendStr(out, component.discipline);
    }

    AppendU32(out, static_cast<uint32_t>(graph.executors.size()));
    for (const deploy::ExecutorSpec& executor : graph.executors) {
        AppendStr(out, executor.name);
        AppendStr(out, executor.type);
        AppendU32(out, static_cast<uint32_t>(executor.cores.size()));
        for (int core : executor.cores) {
            AppendU32(out, static_cast<uint32_t>(core));
        }
        AppendStr(out, executor.policy);
        AppendU32(out, static_cast<uint32_t>(executor.priority));
        AppendU32(out, static_cast<uint32_t>(executor.stack_kb));
        AppendU32(out, static_cast<uint32_t>(executor.nice));
        AppendU64(out, executor.deadline_runtime_ns);
        AppendU64(out, executor.deadline_period_ns);
        AppendStr(out, executor.overrun_policy);
        AppendStr(out, executor.poll_mode);
    }

    AppendU32(out, static_cast<uint32_t>(graph.services.size()));
    for (const deploy::ServiceSpec& service : graph.services) {
        AppendStr(out, service.name);
        AppendStr(out, service.server);
        AppendStringList(out, service.clients);
        AppendU32(out, static_cast<uint32_t>(service.request_bytes));
        AppendU32(out, static_cast<uint32_t>(service.response_bytes));
        AppendU32(out, static_cast<uint32_t>(service.max_clients));
        AppendU64(out, service.timeout_ns);
        AppendTypeId(out, service.request_type);
        AppendTypeId(out, service.response_type);
        AppendU32(out, service.method_id);
        AppendU32(out, service.event_id);
    }

    AppendF64(out, graph.cpu_threshold);
    AppendU32(out, static_cast<uint32_t>(graph.process_pool_bytes.size()));
    for (const auto& entry : graph.process_pool_bytes) {
        AppendStr(out, entry.first);
        AppendU64(out, static_cast<uint64_t>(entry.second));
    }
    AppendU32(out, static_cast<uint32_t>(graph.component_executor.size()));
    for (const auto& entry : graph.component_executor) {
        AppendStr(out, entry.first);
        AppendStr(out, entry.second);
    }
    AppendBool(out, graph.watchdog.enabled);
    AppendU64(out, graph.watchdog.timeout_ns);
    AppendU32(out, graph.watchdog.fatal_after);
    AppendU8(out, static_cast<uint8_t>(graph.transport));
    AppendStr(out, graph.udp_bind);
    AppendStr(out, graph.udp_peer);
    AppendStr(out, graph.time_base);
    AppendU64(out, graph.chain_deadline_ns);
    AppendU32(out, static_cast<uint32_t>(graph.supervise_restarts));
    AppendBool(out, graph.udp_aead);
    AppendStringList(out, graph.udp_peers);
    AppendBool(out, graph.rtps_gateway);
    AppendBool(out, graph.udp_aead_declared);
    AppendU32(out, static_cast<uint32_t>(graph.channels.size()));
    for (const deploy::ChannelSpec& channel : graph.channels) {
        AppendBool(out, channel.encrypt);
    }
    AppendU32(out, static_cast<uint32_t>(graph.components.size()));
    for (const deploy::ComponentSpec& component : graph.components) {
        AppendStr(out, component.trigger);
    }
    return true;
}

inline bool LoadGraph(const uint8_t* data, size_t n, deploy::GraphSpec* graph) {
    if (data == nullptr || graph == nullptr || n < 12) {
        return false;
    }
    if (std::memcmp(data, kGraphBinMagicV1, 8) == 0) {
        return false;
    }
    const bool v3 = std::memcmp(data, kGraphBinMagic, 8) == 0;
    const bool v2 = std::memcmp(data, kGraphBinMagicV2, 8) == 0;
    if (!v3 && !v2) {
        return false;
    }
    size_t at = 8;
    auto need = [&](size_t k) { return at + k <= n; };
    auto u8 = [&](uint8_t* value) {
        if (!need(1)) return false;
        *value = data[at++];
        return true;
    };
    auto u32 = [&](uint32_t* value) {
        if (!need(4)) return false;
        *value = 0;
        for (int i = 0; i < 4; ++i) *value |= static_cast<uint32_t>(data[at + i]) << (8 * i);
        at += 4;
        return true;
    };
    auto u64 = [&](uint64_t* value) {
        if (!need(8)) return false;
        *value = 0;
        for (int i = 0; i < 8; ++i) *value |= static_cast<uint64_t>(data[at + i]) << (8 * i);
        at += 8;
        return true;
    };
    auto f64 = [&](double* value) {
        uint64_t bits = 0;
        if (!u64(&bits)) return false;
        std::memcpy(value, &bits, sizeof(bits));
        return true;
    };
    auto boolean = [&](bool* value) {
        uint8_t raw = 0;
        if (!u8(&raw)) return false;
        *value = raw != 0;
        return true;
    };
    auto str = [&](std::string* text) {
        uint32_t len = 0;
        if (!u32(&len) || !need(len)) return false;
        text->assign(reinterpret_cast<const char*>(data + at), len);
        at += len;
        return true;
    };
    auto type_id = [&](deploy::TypeId* type) {
        return u64(&type->layout_hash) && u32(&type->size) && str(&type->name);
    };
    auto qos = [&](Qos* value) {
        uint8_t reliability = 0;
        uint8_t durability = 0;
        uint8_t history = 0;
        uint32_t depth = 0;
        if (!u8(&reliability) || !u8(&durability) || !u8(&history) || !u32(&depth) ||
            !u64(&value->deadline_ns) || !u64(&value->lifespan_ns) || !u64(&value->liveliness_ns)) {
            return false;
        }
        value->reliability = static_cast<Reliability>(reliability);
        value->durability = static_cast<Durability>(durability);
        value->history = static_cast<History>(history);
        value->depth = depth;
        return true;
    };
    auto string_list = [&](std::vector<std::string>* items) {
        uint32_t count = 0;
        if (!u32(&count)) return false;
        items->clear();
        items->reserve(count);
        for (uint32_t i = 0; i < count; ++i) {
            std::string item;
            if (!str(&item)) return false;
            items->push_back(std::move(item));
        }
        return true;
    };
    auto delivery_map = [&](std::map<std::string, deploy::Delivery>* items) {
        uint32_t count = 0;
        if (!u32(&count)) return false;
        items->clear();
        for (uint32_t i = 0; i < count; ++i) {
            std::string key;
            uint8_t code = 0;
            if (!str(&key) || !u8(&code)) return false;
            (*items)[key] = DeliveryFromCode(code);
        }
        return true;
    };
    auto type_map = [&](std::map<std::string, deploy::TypeId>* items) {
        uint32_t count = 0;
        if (!u32(&count)) return false;
        items->clear();
        for (uint32_t i = 0; i < count; ++i) {
            std::string key;
            deploy::TypeId type;
            if (!str(&key) || !type_id(&type)) return false;
            (*items)[key] = std::move(type);
        }
        return true;
    };

    uint32_t version = 0;
    if (!u32(&version) || (v3 && version != 3) || (v2 && version != 2)) return false;

    uint32_t channels = 0;
    if (!u32(&channels)) return false;
    graph->channels.clear();
    for (uint32_t i = 0; i < channels; ++i) {
        deploy::ChannelSpec channel;
        uint32_t payload = 0;
        uint32_t history = 0;
        uint8_t delivery = 0;
        uint32_t subscribers = 0;
        uint8_t auth = 0;
        uint8_t integrity = 0;
        if (!str(&channel.name) || !u32(&payload) || !u32(&history) ||
            !boolean(&channel.depth_declared) || !u8(&delivery) || !u32(&subscribers) ||
            !boolean(&channel.many) || !type_id(&channel.type) || !u8(&auth) || !u8(&integrity) ||
            !u64(&channel.lease_timeout_ns) || !u32(&channel.poison_after) ||
            !boolean(&channel.header) || !boolean(&channel.variable) || !boolean(&channel.notify) ||
            !boolean(&channel.hugepage) || !boolean(&channel.has_qos) || !qos(&channel.qos)) {
            return false;
        }
        if (v3 && !string_list(&channel.merge_from)) {
            return false;
        }
        channel.payload_bytes = payload;
        channel.history = history;
        channel.delivery = DeliveryFromCode(delivery);
        channel.subscribers = subscribers;
        channel.auth = static_cast<deploy::AuthMode>(auth);
        channel.integrity = static_cast<deploy::Integrity>(integrity);
        graph->channels.push_back(std::move(channel));
    }

    uint32_t components = 0;
    if (!u32(&components)) return false;
    graph->components.clear();
    for (uint32_t i = 0; i < components; ++i) {
        deploy::ComponentSpec component;
        if (!str(&component.name) || !str(&component.process) || !string_list(&component.inputs) ||
            !string_list(&component.outputs) || !boolean(&component.let) ||
            !f64(&component.period_ms) || !f64(&component.wcet_us) ||
            !f64(&component.jitter_bound_ms) || !delivery_map(&component.input_delivery) ||
            !type_map(&component.input_types) || !type_map(&component.output_types) ||
            !type_map(&component.service_request_types) ||
            !type_map(&component.service_response_types) || !f64(&component.latency_ms)) {
            return false;
        }
        if (v3 && !str(&component.discipline)) {
            return false;
        }
        graph->components.push_back(std::move(component));
    }

    uint32_t executors = 0;
    if (!u32(&executors)) return false;
    graph->executors.clear();
    for (uint32_t i = 0; i < executors; ++i) {
        deploy::ExecutorSpec executor;
        uint32_t cores = 0;
        uint32_t priority = 0;
        uint32_t stack_kb = 0;
        uint32_t nice = 0;
        if (!str(&executor.name) || !str(&executor.type) || !u32(&cores)) return false;
        for (uint32_t c = 0; c < cores; ++c) {
            uint32_t core = 0;
            if (!u32(&core)) return false;
            executor.cores.push_back(static_cast<int>(core));
        }
        if (!str(&executor.policy) || !u32(&priority) || !u32(&stack_kb) || !u32(&nice) ||
            !u64(&executor.deadline_runtime_ns) || !u64(&executor.deadline_period_ns) ||
            !str(&executor.overrun_policy)) {
            return false;
        }
        if (v3 && !str(&executor.poll_mode)) {
            return false;
        }
        executor.priority = static_cast<int>(priority);
        executor.stack_kb = stack_kb;
        executor.nice = static_cast<int>(nice);
        graph->executors.push_back(std::move(executor));
    }

    uint32_t services = 0;
    if (!u32(&services)) return false;
    graph->services.clear();
    for (uint32_t i = 0; i < services; ++i) {
        deploy::ServiceSpec service;
        uint32_t request_bytes = 0;
        uint32_t response_bytes = 0;
        uint32_t max_clients = 0;
        if (!str(&service.name) || !str(&service.server) || !string_list(&service.clients) ||
            !u32(&request_bytes) || !u32(&response_bytes) || !u32(&max_clients) ||
            !u64(&service.timeout_ns) || !type_id(&service.request_type) ||
            !type_id(&service.response_type) || !u32(&service.method_id) ||
            !u32(&service.event_id)) {
            return false;
        }
        service.request_bytes = request_bytes;
        service.response_bytes = response_bytes;
        service.max_clients = max_clients;
        graph->services.push_back(std::move(service));
    }

    if (!f64(&graph->cpu_threshold)) return false;
    uint32_t pools = 0;
    if (!u32(&pools)) return false;
    graph->process_pool_bytes.clear();
    for (uint32_t i = 0; i < pools; ++i) {
        std::string name;
        uint64_t bytes = 0;
        if (!str(&name) || !u64(&bytes)) return false;
        graph->process_pool_bytes[name] = static_cast<size_t>(bytes);
    }
    uint32_t bindings = 0;
    if (!u32(&bindings)) return false;
    graph->component_executor.clear();
    for (uint32_t i = 0; i < bindings; ++i) {
        std::string component;
        std::string executor;
        if (!str(&component) || !str(&executor)) return false;
        graph->component_executor[component] = executor;
    }
    uint8_t transport = 0;
    uint32_t supervise = 0;
    if (!boolean(&graph->watchdog.enabled) || !u64(&graph->watchdog.timeout_ns) ||
        !u32(&graph->watchdog.fatal_after) || !u8(&transport) || !str(&graph->udp_bind) ||
        !str(&graph->udp_peer) || !str(&graph->time_base) || !u64(&graph->chain_deadline_ns) ||
        !u32(&supervise)) {
        return false;
    }
    graph->transport = static_cast<deploy::GraphSpec::TransportKind>(transport);
    graph->supervise_restarts = static_cast<int>(supervise);
    if (v3) {
        if (!boolean(&graph->udp_aead) || !string_list(&graph->udp_peers)) {
            return false;
        }
    }
    if (at < n) {
        if (!boolean(&graph->rtps_gateway) || !boolean(&graph->udp_aead_declared)) {
            return false;
        }
        uint32_t encrypt_n = 0;
        if (!u32(&encrypt_n) || encrypt_n != graph->channels.size()) {
            return false;
        }
        for (uint32_t i = 0; i < encrypt_n; ++i) {
            if (!boolean(&graph->channels[i].encrypt)) {
                return false;
            }
        }
        uint32_t trigger_n = 0;
        if (!u32(&trigger_n) || trigger_n != graph->components.size()) {
            return false;
        }
        for (uint32_t i = 0; i < trigger_n; ++i) {
            if (!str(&graph->components[i].trigger)) {
                return false;
            }
        }
    }
    if (graph->transport != deploy::GraphSpec::TransportKind::kShm && !graph->udp_aead_declared) {
        graph->udp_aead = true;
    }
    return at == n;
}

}  // namespace keel
