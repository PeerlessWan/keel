// 中间件缺口补齐的回归：drop_oldest、lifespan、晚加入重放、keep_all、
// UDP 可靠 QoS 拒绝、header+auth、变长必须带 header。

#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/qos.h"
#include "keel/yaml.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                                 \
    do {                                                                            \
        if (!(cond)) {                                                              \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond);           \
            ++g_failures;                                                           \
        }                                                                           \
    } while (0)

std::string Unique(const char* tag) {
    static int serial = 0;
    return std::string("gapfill.") + tag + "." + std::to_string(static_cast<long long>(::getpid())) +
           "." + std::to_string(++serial);
}

bool HasCode(const std::vector<keel::deploy::Diagnostic>& diagnostics, const char* code) {
    for (const keel::deploy::Diagnostic& item : diagnostics) {
        if (item.code == code) {
            return true;
        }
    }
    return false;
}

keel::deploy::GraphSpec MinimalGraph(keel::deploy::ChannelSpec channel) {
    keel::deploy::GraphSpec graph;
    graph.channels.push_back(std::move(channel));
    keel::deploy::ComponentSpec producer;
    producer.name = "pub";
    producer.process = "p";
    producer.outputs = {graph.channels[0].name};
    producer.period_ms = 10;
    producer.wcet_us = 100;
    keel::deploy::ComponentSpec consumer;
    consumer.name = "sub";
    consumer.process = "p";
    consumer.inputs = {graph.channels[0].name};
    consumer.period_ms = 10;
    consumer.wcet_us = 100;
    graph.components = {producer, consumer};
    return graph;
}

void TestDropOldest() {
    keel::ChannelOptions opts;
    opts.name = Unique("drop");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kDropOldest;
    auto publisher = keel::Publisher::Create(opts);
    auto subscriber = keel::Subscriber::Open(opts);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    for (uint64_t i = 0; i < 6; ++i) {
        CHECK(publisher->Publish(&i, sizeof(i)));
    }
    uint64_t value = 0;
    CHECK(subscriber->Read(&value, sizeof(value)) == keel::dp::ReadStatus::kOk);
    CHECK(value >= 2);

    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    CHECK(subscriber->Borrow(&borrowed, &borrowed_len) == keel::dp::ReadStatus::kOk);
    const uint64_t held = *static_cast<const uint64_t*>(borrowed);
    for (uint64_t i = 10; i < 16; ++i) {
        (void)publisher->PublishEx(&i, sizeof(i));
    }
    CHECK(*static_cast<const uint64_t*>(borrowed) == held);
    subscriber->Release();
}

void TestLifespan() {
    keel::ChannelOptions opts;
    opts.name = Unique("life");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    opts.lifespan_ns = 20ull * 1000 * 1000;
    auto publisher = keel::Publisher::Create(opts);
    auto subscriber = keel::Subscriber::Open(opts);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    const uint64_t value = 7;
    CHECK(publisher->Publish(&value, sizeof(value)));
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    uint64_t out = 0;
    CHECK(subscriber->Read(&out, sizeof(out)) != keel::dp::ReadStatus::kOk);
    CHECK(subscriber->lifespan_drops() >= 1);
}

void TestTransientReplay() {
    keel::ChannelOptions opts;
    opts.name = Unique("replay");
    opts.payload_bytes = 8;
    opts.depth = 8;
    opts.max_subscribers = 2;
    opts.delivery = keel::Delivery::kQueue;
    opts.replay_retained = true;
    auto publisher = keel::Publisher::Create(opts);
    CHECK(publisher.has_value());
    if (!publisher.has_value()) {
        return;
    }
    for (uint64_t i = 1; i <= 3; ++i) {
        CHECK(publisher->Publish(&i, sizeof(i)));
    }
    auto late = keel::Subscriber::Open(opts);
    CHECK(late.has_value());
    if (!late.has_value()) {
        return;
    }
    uint64_t first = 0;
    CHECK(late->Read(&first, sizeof(first)) == keel::dp::ReadStatus::kOk);
    CHECK(first == 1);
}

void TestHeaderAuthAndOversize() {
    std::vector<std::byte> key(keel::e2e::kAuthKeySize, std::byte{0x5a});
    keel::ChannelOptions opts;
    opts.name = Unique("ha");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    opts.auth = keel::e2e::AuthMode::kMac32;
    opts.auth_key = key.data();
    opts.auth_key_size = key.size();
    auto publisher = keel::Publisher::Create(opts);
    auto subscriber = keel::Subscriber::Open(opts);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    const uint32_t value = 42;
    CHECK(publisher->Publish(&value, sizeof(value)));
    uint32_t out = 0;
    size_t n = 0;
    CHECK(subscriber->Read(&out, sizeof(out), nullptr, &n) == keel::dp::ReadStatus::kOk);
    CHECK(out == 42);
    CHECK(n == sizeof(value));
    uint8_t too_big[16] = {};
    CHECK(publisher->PublishEx(too_big, sizeof(too_big)) == keel::dp::PublishStatus::kPayloadTooLarge);
    CHECK(publisher->oversize_rejects() >= 1);
}

void TestChainDeadlineDrops() {
    keel::ChannelOptions opts;
    opts.name = Unique("chain");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    opts.chain_deadline_ns = 20ull * 1000 * 1000;
    auto publisher = keel::Publisher::Create(opts);
    auto subscriber = keel::Subscriber::Open(opts);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    const uint64_t value = 9;
    CHECK(publisher->Publish(&value, sizeof(value)));
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    uint64_t out = 0;
    CHECK(subscriber->Read(&out, sizeof(out)) != keel::dp::ReadStatus::kOk);
    CHECK(subscriber->chain_deadline_misses() >= 1);
}

void TestValidateGates() {
    {
        keel::deploy::ChannelSpec channel;
        channel.name = "c";
        channel.payload_bytes = 8;
        channel.history = 4;
        channel.has_qos = true;
        channel.qos.history = keel::History::kKeepAll;
        channel.depth_declared = false;
        CHECK(HasCode(keel::deploy::Validate(MinimalGraph(channel)), "E_KEEP_ALL_UNBOUNDED"));
        channel.depth_declared = true;
        CHECK(!HasCode(keel::deploy::Validate(MinimalGraph(channel)), "E_KEEP_ALL_UNBOUNDED"));
    }
    {
        keel::deploy::ChannelSpec channel;
        channel.name = "c";
        channel.payload_bytes = 8;
        channel.history = 4;
        channel.has_qos = true;
        channel.qos.reliability = keel::Reliability::kReliable;
        keel::deploy::GraphSpec graph = MinimalGraph(channel);
        graph.transport = keel::deploy::GraphSpec::TransportKind::kUdp;
        CHECK(!HasCode(keel::deploy::Validate(graph), "E_QOS_TRANSPORT"));
        channel.qos.durability = keel::Durability::kTransientLocal;
        graph = MinimalGraph(channel);
        graph.transport = keel::deploy::GraphSpec::TransportKind::kUdp;
        CHECK(HasCode(keel::deploy::Validate(graph), "E_QOS_TRANSPORT"));
    }
    {
        keel::deploy::ChannelSpec channel;
        channel.name = "c";
        channel.payload_bytes = 8;
        channel.history = 4;
        channel.variable = true;
        channel.header = false;
        CHECK(HasCode(keel::deploy::Validate(MinimalGraph(channel)), "E_VARIABLE_HEADER"));
    }
    {
        keel::deploy::ChannelSpec channel;
        channel.name = "c";
        channel.payload_bytes = 8;
        channel.history = 4;
        channel.has_qos = true;
        channel.qos.lifespan_ns = 1000;
        channel.header = false;
        CHECK(HasCode(keel::deploy::Validate(MinimalGraph(channel)), "E_LIFESPAN_HEADER"));
    }
    {
        keel::deploy::ChannelSpec channel;
        channel.name = "c";
        channel.payload_bytes = 8;
        channel.history = 4;
        keel::deploy::GraphSpec graph = MinimalGraph(channel);
        graph.chain_deadline_ns = 1000000;
        CHECK(HasCode(keel::deploy::Validate(graph), "E_CHAIN_HEADER"));
    }
}

void TestYamlDepthAlias() {
    const char* text =
        "version: 1\n"
        "channels:\n"
        "  - name: c\n"
        "    payload_bytes: 8\n"
        "    delivery: queue\n"
        "    depth: 8\n"
        "components:\n"
        "  - name: a\n"
        "    process: p\n"
        "    outputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n";
    const auto parsed = keel::yaml::ParseDeployment(text);
    CHECK(parsed.ok);
    if (parsed.ok) {
        CHECK(parsed.deployment.graph.channels[0].history == 8);
        CHECK(parsed.deployment.graph.channels[0].depth_declared);
    }
}

}  // namespace

int main() {
    TestDropOldest();
    TestLifespan();
    TestChainDeadlineDrops();
    TestTransientReplay();
    TestHeaderAuthAndOversize();
    TestValidateGates();
    TestYamlDepthAlias();
    if (g_failures != 0) {
        std::printf("FAIL gap_fill %d\n", g_failures);
        return 1;
    }
    std::printf("PASS gap_fill\n");
    return 0;
}
