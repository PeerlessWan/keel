// Phase A：注钥、双钥、重放、毒化、清段、发现、租约、短载荷、内置动作、参数、看门狗。

#include "keel/context.h"
#include "keel/discovery.h"
#include "keel/e2e.h"
#include "keel/e2e_auth.h"
#include "keel/pal/process.h"
#include "keel/pal/shm.h"
#include "keel/param.h"
#include "keel/runtime.h"
#include "keel/scheduler.h"
#include "keel/service.h"
#include "keel/supervisor_actions.h"
#include "keel/supervisor_config.h"
#include "keel/yaml.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <type_traits>
#include <string>
#include <thread>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

std::string Unique(const char* tag) {
    static uint64_t n = 0;
    return std::string("gapa") + tag + std::to_string(++n);
}

void FillKey(std::byte* key, uint8_t seed) {
    for (size_t i = 0; i < keel::e2e::kAuthKeySize; ++i) {
        key[i] = std::byte{static_cast<uint8_t>(seed + i)};
    }
}

size_t SealBody(uint8_t* buf, size_t cap, const char* payload) {
    return keel::e2e::Seal(buf, cap, payload, std::strlen(payload), 7, 1);
}

void TestNoneUnchanged() {
    std::printf("none wire unchanged\n");
    uint8_t buf[64] = {};
    const size_t n = SealBody(buf, sizeof buf, "abcd");
    CHECK(n == 16);
    uint8_t copy[64];
    std::memcpy(copy, buf, n);
    keel::e2e::AuthMaterial material;
    auto auth = keel::e2e::Authenticator::Create(keel::e2e::AuthMode::kNone, material);
    CHECK(auth.ok());
    CHECK(auth.TagSize() == 0);
    CHECK(auth.Seal(buf, n));
    CHECK(std::memcmp(buf, copy, n) == 0);
    CHECK(auth.Verify(buf, n));
}

void TestDualKeyAndReplay() {
    std::printf("dual key and replay\n");
    std::byte current[16];
    std::byte previous[16];
    FillKey(current, 1);
    FillKey(previous, 9);

    uint8_t old_frame[64] = {};
    const size_t body = SealBody(old_frame, sizeof old_frame, "old!");
    keel::e2e::AuthMaterial old_material;
    old_material.key = previous;
    old_material.key_len = 16;
    old_material.key_id_enabled = true;
    old_material.key_id = 1;
    old_material.boot_epoch = 11;
    auto old_auth = keel::e2e::Authenticator::Create(keel::e2e::AuthMode::kMac64, old_material);
    CHECK(old_auth.Seal(old_frame, body));

    uint8_t new_frame[64] = {};
    const size_t body2 = SealBody(new_frame, sizeof new_frame, "new!");
    keel::e2e::AuthMaterial material;
    material.key = current;
    material.key_len = 16;
    material.previous = previous;
    material.previous_len = 16;
    material.key_id_enabled = true;
    material.key_id = 2;
    material.boot_epoch = 11;
    auto auth = keel::e2e::Authenticator::Create(keel::e2e::AuthMode::kMac64, material);
    CHECK(auth.TagSize() == keel::e2e::kAuthTagSizeMac64 + 1);
    CHECK(auth.Seal(new_frame, body2));
    CHECK(new_frame[body2] == 2);
    CHECK(auth.Verify(new_frame, body2 + auth.TagSize()));
    CHECK(auth.Verify(old_frame, body + old_auth.TagSize()));

    keel::e2e::AuthMaterial restarted = material;
    restarted.boot_epoch = 12;
    auto after = keel::e2e::Authenticator::Create(keel::e2e::AuthMode::kMac64, restarted);
    CHECK(!after.Verify(new_frame, body2 + auth.TagSize()));
    CHECK(!after.Verify(old_frame, body + old_auth.TagSize()));
}

void TestLeaseAndKeyring() {
    std::printf("lease and keyring\n");
    static_assert(!std::is_copy_constructible<keel::AuthKeyring>::value, "keyring is not copyable");
    const std::string name = Unique("lease");
    keel::AuthKeyring keys;
    CHECK(keys.SetHex(name, "00112233445566778899aabbccddeeff"));
    CHECK(keys.SetPreviousHex(name, "ffeeddccbbaa99887766554433221100"));
    CHECK(keys.EnableKeyId(name, 1));
    keys.SetBootEpoch(42);
    keel::deploy::ChannelSpec channel;
    channel.name = name;
    channel.payload_bytes = 8;
    channel.history = 4;
    channel.auth = keel::deploy::AuthMode::kMac64;
    channel.lease_timeout_ns = 123456789ull;
    const keel::ChannelOptions options = keel::ChannelOptionsFrom(channel, &keys);
    CHECK(options.lease_timeout_ns == 123456789ull);
    CHECK(options.auth_key != nullptr);
    CHECK(options.auth_prev_key != nullptr);
    CHECK(options.auth_key_id);
    CHECK(options.auth_key_id_value == 1);
    CHECK(options.auth_boot_epoch == 42);
}

void TestParamRange() {
    std::printf("param range\n");
    keel::ParamSet params("p");
    keel::ParamSet::ParamAttr attr;
    attr.min_value = 0;
    attr.max_value = 10;
    attr.required = true;
    attr.description = "gain";
    params.Declare("gain", 1.0, attr);
    keel::ParamSet::ParamAttr locked;
    locked.read_only = true;
    params.Declare("serial", 3.0, locked);
    CHECK(!params.RequiredSatisfied());
    auto bad = params.Begin();
    bad.Set("gain", 11.0);
    CHECK(!bad.Commit());
    auto readonly = params.Begin();
    readonly.Set("serial", 4.0);
    CHECK(!readonly.Commit());
    auto ok = params.Begin();
    ok.Set("gain", 4.0);
    CHECK(ok.Commit());
    CHECK(params.RequiredSatisfied());
}

void TestBuiltinActionsAndLevels() {
    std::printf("builtin actions and level coverage\n");
    keel::ParamSet params("p");
    params.Declare("rate", 1.0);
    keel::supcfg::BuiltinHooks hooks;
    hooks.params = &params;
    std::string switched;
    std::string activated;
    hooks.switch_input = [&](const std::string& name) {
        switched = name;
        return true;
    };
    hooks.activate = [&](const std::string& name) {
        activated = name;
        return true;
    };
    keel::supcfg::ActionTable table;
    CHECK(keel::supcfg::RegisterBuiltinAction(&table, "set_param:rate=2.5", hooks));
    CHECK(keel::supcfg::RegisterBuiltinAction(&table, "switch_input:camera", hooks));
    CHECK(keel::supcfg::RegisterBuiltinAction(&table, "activate:radar", hooks));
    for (const auto& entry : table.entries()) {
        CHECK(entry.second);
        CHECK(entry.second(keel::Level::kDegraded));
    }
    CHECK(switched == "camera");
    CHECK(activated == "radar");

    keel::config::DegradationSpec jump;
    jump.name = "imu";
    jump.from = "normal";
    jump.to = "safe_stop";
    jump.action = "activate:radar";
    jump.confirm_ms = 10;
    keel::Supervisor::Options options;
    const auto rejected = keel::supcfg::Validate({jump}, table, options);
    CHECK(!rejected.ok);
    bool mentioned = false;
    for (const auto& error : rejected.errors) {
        if (error.message.find("degraded") != std::string::npos) {
            mentioned = true;
        }
    }
    CHECK(mentioned);
    options.require_level_coverage = false;
    CHECK(keel::supcfg::Validate({jump}, table, options).ok);
}

void TestWatchdogYaml() {
    std::printf("watchdog yaml\n");
    const char* text =
        "version: 1\n"
        "channels:\n"
        "  - name: c\n"
        "    payload_bytes: 8\n"
        "    delivery: latest\n"
        "    lease_timeout_ns: 5000000\n"
        "components:\n"
        "  - name: a\n"
        "    process: p\n"
        "    outputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n"
        "watchdog:\n"
        "  timeout_ns: 1000000\n"
        "  fatal_after: 2\n";
    const keel::yaml::DeploymentResult parsed = keel::yaml::ParseDeployment(text);
    if (!parsed.ok) {
        for (const auto& error : parsed.errors) {
            std::printf("  yaml %d:%d %s\n", error.line, error.column, error.message.c_str());
        }
    }
    CHECK(parsed.ok);
    if (!parsed.ok) {
        return;
    }
    CHECK(parsed.deployment.graph.watchdog.enabled);
    CHECK(parsed.deployment.graph.watchdog.timeout_ns == 1000000ull);
    CHECK(parsed.deployment.graph.watchdog.fatal_after == 2u);
    CHECK(parsed.deployment.graph.channels.size() == 1u);
    CHECK(parsed.deployment.graph.channels[0].lease_timeout_ns == 5000000ull);

    const keel::yaml::DeploymentResult pool = keel::yaml::ParseDeployment(
        "version: 1\nmemory:\n  pool:\n    chunk_sizes: [64]\n");
    CHECK(!pool.ok);
}

keel::deploy::GraphSpec TwoProcessGraph(const std::string& channel, const std::string& writer,
                                        const std::string& reader) {
    keel::deploy::GraphSpec graph;
    keel::deploy::ChannelSpec spec;
    spec.name = channel;
    spec.payload_bytes = 8;
    spec.history = 4;
    spec.subscribers = 1;
    spec.delivery = keel::deploy::Delivery::kQueue;
    spec.lease_timeout_ns = 30ull * 1000 * 1000;
    graph.channels.push_back(spec);
    keel::deploy::ComponentSpec source;
    source.name = "source";
    source.process = writer;
    source.outputs = {channel};
    source.period_ms = 10;
    source.wcet_us = 100;
    keel::deploy::ComponentSpec sink;
    sink.name = "sink";
    sink.process = reader;
    sink.inputs = {channel};
    sink.period_ms = 10;
    sink.wcet_us = 100;
    graph.components.push_back(source);
    graph.components.push_back(sink);
    return graph;
}

void TestDiscoveryWait() {
    std::printf("discovery wait\n");
    const std::string channel = Unique("disc");
    const keel::deploy::GraphSpec graph = TwoProcessGraph(channel, "writer", "reader");
    auto registry = keel::disc::Registry::OpenOrCreate("keel.disc." + channel, 8);
    CHECK(registry != nullptr);
    if (registry == nullptr) {
        return;
    }
    keel::ContextOptions options;
    options.discovery = registry.get();
    std::string error;
    const auto started = std::chrono::steady_clock::now();
    auto missing = keel::Context::Build(graph, "reader", options, &error);
    const auto waited = std::chrono::steady_clock::now() - started;
    CHECK(!missing.has_value());
    CHECK(error.find("E_CONTEXT_SUBSCRIBER_OPEN") != std::string::npos);
    CHECK(waited >= std::chrono::milliseconds(20));

    const std::string live = Unique("live");
    keel::deploy::GraphSpec ready = TwoProcessGraph(live, "writer", "reader");
    ready.channels[0].lease_timeout_ns = 200ull * 1000 * 1000;
    auto live_registry = keel::disc::Registry::OpenOrCreate("keel.disc." + live, 8);
    CHECK(live_registry != nullptr);
    std::atomic<bool> hold{true};
    std::thread publisher([&] {
        keel::ChannelOptions pub;
        pub.name = live;
        pub.payload_bytes = 8;
        pub.depth = 4;
        pub.max_subscribers = 1;
        pub.delivery = keel::Delivery::kQueue;
        auto created = keel::Publisher::Create(pub);
        if (created.has_value() && live_registry != nullptr) {
            live_registry->Register(keel::disc::FromOptions(pub));
        }
        while (hold.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    });
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    keel::ContextOptions live_options;
    live_options.discovery = live_registry.get();
    std::string live_error;
    auto context = keel::Context::Build(ready, "reader", live_options, &live_error);
    hold.store(false);
    publisher.join();
    CHECK(context.has_value());
    if (!context.has_value()) {
        std::printf("  discovery build: %s\n", live_error.c_str());
    }
}

void TestPoisonAndReclaim() {
    std::printf("poison and reclaim\n");
    const std::string name = Unique("poi");
    std::byte key_a[16];
    std::byte key_b[16];
    FillKey(key_a, 3);
    FillKey(key_b, 30);
    keel::ChannelOptions writer;
    writer.name = name;
    writer.payload_bytes = 16;
    writer.depth = 4;
    writer.max_subscribers = 1;
    writer.auth = keel::e2e::AuthMode::kMac64;
    writer.auth_key = key_a;
    writer.auth_key_size = 16;
    auto publisher = keel::Publisher::Create(writer);
    CHECK(publisher.has_value());
    if (!publisher.has_value()) {
        return;
    }
    keel::ChannelOptions reader = writer;
    reader.auth_key = key_b;
    reader.poison_after = 1;
    auto subscriber = keel::Subscriber::Open(reader);
    CHECK(subscriber.has_value());
    if (!subscriber.has_value()) {
        return;
    }
    const char payload[] = "0123456789abcdef";
    CHECK(publisher->Publish(payload, 16));
    uint8_t out[16] = {};
    const keel::dp::ReadStatus status = subscriber->Read(out, sizeof out);
    if (status != keel::dp::ReadStatus::kPoisoned) {
        std::printf("  poison status %d rejections %llu\n", static_cast<int>(status),
                    static_cast<unsigned long long>(subscriber->auth_rejections()));
    }
    CHECK(status == keel::dp::ReadStatus::kPoisoned);
    CHECK(subscriber->poisoned());
    CHECK(publisher->PublishEx(payload, 16) == keel::dp::PublishStatus::kPoisoned);
}

void TestReclaimLeavesLiveAndDropsDead() {
    std::printf("reclaim dead owner\n");
    const std::string dead_name = Unique("reap");
    const std::string live_name = Unique("keep");
    {
        auto dead = keel::pal::ShmSegment::Create("keel.ch." + dead_name, sizeof(keel::dp::RingHeader));
        auto live = keel::pal::ShmSegment::Create("keel.ch." + live_name, sizeof(keel::dp::RingHeader));
        CHECK(dead.has_value());
        CHECK(live.has_value());
        if (!dead.has_value() || !live.has_value()) {
            return;
        }
        auto* dead_header = new (dead->data()) keel::dp::RingHeader();
        dead_header->magic.store(keel::dp::detail::kMagic, std::memory_order_release);
        dead_header->writer_pid.store(2147483001ull, std::memory_order_release);
        auto* live_header = new (live->data()) keel::dp::RingHeader();
        live_header->magic.store(keel::dp::detail::kMagic, std::memory_order_release);
        live_header->writer_pid.store(keel::pal::CurrentProcessId(), std::memory_order_release);
        dead->Relinquish();
        live->Relinquish();
    }
    keel::deploy::GraphSpec graph;
    keel::deploy::ChannelSpec dead_channel;
    dead_channel.name = dead_name;
    keel::deploy::ChannelSpec live_channel;
    live_channel.name = live_name;
    graph.channels.push_back(dead_channel);
    graph.channels.push_back(live_channel);
    keel::runtime::ReclaimDeadChannelSegments(graph);
    CHECK(!keel::pal::ShmSegment::Open("keel.ch." + dead_name, sizeof(keel::dp::RingHeader)).has_value());
    auto still = keel::pal::ShmSegment::Open("keel.ch." + live_name, sizeof(keel::dp::RingHeader));
    CHECK(still.has_value());
    if (still.has_value()) {
        still->Adopt();
        still->Unlink();
    }
}

void TestShortServicePayload() {
    std::printf("short service payload\n");
    keel::ServiceOptions options;
    options.name = Unique("svc");
    options.request_bytes = 16;
    options.response_bytes = 4;
    options.request_type.layout_hash = 0x1111;
    options.request_type.size = 16;
    options.request_type.name = "Req";
    auto server = keel::ServiceServer::Create(options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler([](const void*, size_t, void* out, size_t cap) {
        if (cap >= 4) {
            std::memset(out, 1, 4);
        }
        return size_t{4};
    });
    std::atomic<bool> run{true};
    std::thread poller([&] {
        while (run.load()) {
            if (server->Poll() == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    });
    auto client = keel::ServiceClient::Open(options);
    CHECK(client.has_value());
    if (client.has_value()) {
        uint8_t req[4] = {};
        uint8_t resp[4] = {};
        const keel::CallResult result = client->CallEx(req, sizeof req, resp, sizeof resp, 200000000ull);
        CHECK(result.status == keel::CallStatus::kTypeMismatch);
        CHECK(server->type_mismatches() >= 1);
    }
    run.store(false);
    poller.join();
}

void TestLayoutHash() {
    std::printf("layout hash\n");
    const std::string name = Unique("hash");
    keel::deploy::GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = name;
    channel.payload_bytes = 8;
    channel.history = 4;
    channel.subscribers = 1;
    channel.delivery = keel::deploy::Delivery::kQueue;
    channel.type.layout_hash = 0x111;
    channel.type.size = 8;
    channel.type.name = "Sample";
    graph.channels.push_back(channel);
    keel::deploy::ComponentSpec source;
    source.name = "source";
    source.process = "ecu";
    source.outputs = {name};
    source.period_ms = 10;
    source.wcet_us = 100;
    keel::deploy::ComponentSpec sink;
    sink.name = "sink";
    sink.process = "ecu";
    sink.inputs = {name};
    sink.period_ms = 10;
    sink.wcet_us = 100;
    graph.components.push_back(source);
    graph.components.push_back(sink);
    std::string error;
    auto context = keel::Context::Build(graph, "ecu", &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        std::printf("  build: %s\n", error.c_str());
        return;
    }
    struct Sample {
        uint64_t value;
    };
    keel::idl::TypeDesc wrong{};
    wrong.name = "Sample";
    wrong.size = 8;
    wrong.align = 8;
    wrong.layout_hash = 0x222;
    auto* reader = context->For("sink");
    CHECK(reader != nullptr);
    if (reader == nullptr) {
        return;
    }
    auto frame = reader->Get<Sample>(name.c_str(), &wrong);
    CHECK(!frame);
    CHECK(reader->LastError().find("layout_hash") != std::string::npos);

    keel::idl::TypeDesc right = wrong;
    right.layout_hash = 0x111;
    reader->Get<Sample>(name.c_str(), &right);
    CHECK(reader->LastError().empty());
}

void TestOverrunDefault() {
    keel::ScheduleConfig config;
    CHECK(config.overrun_policy == keel::ScheduleConfig::OverrunPolicy::kCount);
    CHECK(config.abort_flag == nullptr);
}

}  // namespace

int main() {
    TestNoneUnchanged();
    TestDualKeyAndReplay();
    TestLeaseAndKeyring();
    TestParamRange();
    TestBuiltinActionsAndLevels();
    TestWatchdogYaml();
    TestDiscoveryWait();
    TestPoisonAndReclaim();
    TestReclaimLeavesLiveAndDropsDead();
    TestShortServicePayload();
    TestLayoutHash();
    TestOverrunDefault();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_a_test ok\n");
    return 0;
}
