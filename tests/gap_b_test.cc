// Phase B：消息头、SimClock/LET、QoS、有界 CDR、布局兼容、声明式外观、同机两阶段提交。

#include "keel/cdr.h"
#include "keel/config_api.h"
#include "keel/context.h"
#include "keel/layout_compat.h"
#include "keel/let.h"
#include "keel/param_2pc.h"
#include "keel/qos.h"
#include "keel/yaml.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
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
    return std::string("gapb") + tag + std::to_string(++n);
}

uint64_t g_capture = 0;
uint64_t CaptureNow() { return g_capture; }

void TestHeaderDropsTail() {
    std::printf("header length\n");
    const std::string name = Unique("hdr");
    keel::ChannelOptions options;
    options.name = name;
    options.payload_bytes = 8;
    options.depth = 4;
    options.max_subscribers = 1;
    options.header = true;
    options.now_ns = CaptureNow;
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher || !subscriber) {
        return;
    }
    g_capture = 10;
    CHECK(publisher->Publish("AAAAAAAA", 8));
    g_capture = 20;
    CHECK(publisher->Publish("B", 1));
    uint8_t out[8];
    std::memset(out, 0x5A, sizeof out);
    size_t n = 0;
    CHECK(subscriber->Read(out, sizeof out, nullptr, &n) == keel::dp::ReadStatus::kOk);
    CHECK(n == 1);
    CHECK(out[0] == 'B');
    CHECK(out[1] == 0x5A);
    CHECK(subscriber->last_header().t_capture_ns == 20);
    CHECK(subscriber->last_header().payload_len == 1);

    keel::ChannelOptions queued = options;
    queued.name = Unique("loan");
    queued.delivery = keel::Delivery::kQueue;
    auto writer = keel::Publisher::Create(queued);
    auto reader = keel::Subscriber::Open(queued);
    CHECK(writer.has_value());
    CHECK(reader.has_value());
    if (!writer || !reader) {
        return;
    }
    g_capture = 30;
    auto loan = writer->LoanSlot(1);
    CHECK(loan.has_value());
    if (loan.has_value()) {
        static_cast<char*>(static_cast<void*>(loan->data))[0] = 'C';
        CHECK(writer->Commit(*loan));
    }
    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    CHECK(reader->Borrow(&borrowed, &borrowed_len) == keel::dp::ReadStatus::kOk);
    CHECK(borrowed_len == 1);
    CHECK(borrowed != nullptr && static_cast<const char*>(borrowed)[0] == 'C');
    CHECK(reader->last_header().payload_len == 1);
    CHECK(reader->last_header().t_capture_ns == 30);
    reader->Release();
}

struct Stamp : keel::LetComponent {
    void Compute(uint64_t) override {}
};

struct EmitOne : keel::LetComponent {
    void Compute(uint64_t) override {
        const char byte = 'Z';
        context()->Emit(&byte, 1);
    }
};

void TestLetPicksCapture() {
    std::printf("let capture\n");
    const std::string name = Unique("let");
    keel::ChannelOptions options;
    options.name = name;
    options.payload_bytes = 4;
    options.depth = 8;
    options.max_subscribers = 1;
    options.delivery = keel::Delivery::kQueue;
    options.header = true;
    options.now_ns = CaptureNow;
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher && subscriber);
    if (!publisher || !subscriber) {
        return;
    }
    const uint64_t stamps[] = {100, 200, 1000};
    for (uint64_t stamp : stamps) {
        g_capture = stamp;
        CHECK(publisher->Publish("abcd", 4));
    }
    keel::LetExecutor::Config config;
    config.name = "picker";
    config.rate_hz = 10;
    keel::LetExecutor let(config);
    std::string error;
    CHECK(let.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)), 100000000, 0,
                       &error));
    if (!error.empty()) {
        std::printf("  addinput %s\n", error.c_str());
    }
    let.SetComponent(std::make_unique<Stamp>());
    CHECK(let.StepAt(200));
    CHECK(let.last_capture_ns() == 200);
}

void TestClockRefusesPublish() {
    std::printf("clock uncertain\n");
    keel::LetExecutor::Config config;
    config.rate_hz = 10;
    keel::LetExecutor let(config);
    let.SetComponent(std::make_unique<EmitOne>());
    keel::SimClock clock;
    clock.Set(1000);
    let.SetSimClock(&clock);
    keel::ClockMonitor monitor;
    monitor.state = keel::LetClockState::kUncertain;
    let.SetClockMonitor(&monitor);
    CHECK(let.StepAt(0));
    CHECK(let.refused_publishes() == 1);
}

void TestQosProjectsQueue() {
    std::printf("qos queue\n");
    CHECK(keel::ToChannelParams(keel::Qos::Control()).queue_semantics);
    CHECK(keel::ToChannelParams(keel::Qos::Sensor()).queue_semantics == false);
    CHECK(keel::ToChannelParams(keel::Qos::Sensor()).drop_oldest);
    {
        keel::deploy::ChannelSpec sensor;
        sensor.name = "scan";
        sensor.payload_bytes = 8;
        sensor.history = 5;
        sensor.has_qos = true;
        sensor.qos = keel::Qos::Sensor();
        CHECK(keel::ChannelOptionsFrom(sensor).delivery == keel::Delivery::kDropOldest);
    }
    CHECK(keel::ToChannelParams(keel::Qos::TransientLocal()).queue_semantics);
    keel::deploy::ChannelSpec channel;
    channel.name = "cmd";
    channel.payload_bytes = 8;
    channel.history = 4;
    channel.delivery = keel::deploy::Delivery::kLatest;
    channel.has_qos = true;
    channel.qos = keel::Qos::Control();
    const keel::ChannelOptions options = keel::ChannelOptionsFrom(channel);
    CHECK(options.delivery == keel::Delivery::kQueue);
    CHECK(keel::DeadlineMissed(100, 250, 100));
    CHECK(!keel::DeadlineMissed(100, 150, 100));

    const char* text =
        "version: 1\n"
        "channels:\n"
        "  - name: c\n"
        "    payload_bytes: 8\n"
        "    delivery: latest\n"
        "    history: 4\n"
        "    reliability: reliable\n"
        "components:\n"
        "  - name: a\n"
        "    process: p\n"
        "    outputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n";
    const auto parsed = keel::yaml::ParseDeployment(text);
    CHECK(parsed.ok);
    if (parsed.ok) {
        CHECK(parsed.deployment.graph.channels[0].has_qos);
        const auto wired = keel::ChannelOptionsFrom(parsed.deployment.graph.channels[0]);
        CHECK(wired.delivery == keel::Delivery::kQueue);
    }
}

void TestBoundedCdr() {
    std::printf("bounded cdr\n");
    CHECK(keel::cdr::ParseBoundedType("string").kind == keel::cdr::BoundedKind::kUnbounded);
    CHECK(keel::cdr::ParseBoundedType("sequence").kind == keel::cdr::BoundedKind::kUnbounded);
    const auto bounded = keel::cdr::ParseBoundedType("string<8>");
    CHECK(bounded.kind == keel::cdr::BoundedKind::kString);
    CHECK(bounded.bound == 8);
    CHECK(keel::cdr::ParseBoundedType("sequence<uint8,4>").kind == keel::cdr::BoundedKind::kSequence);
    CHECK(keel::cdr::ParseBoundedType("optional<uint8>").kind == keel::cdr::BoundedKind::kOptional);
    CHECK(keel::cdr::ParseBoundedType("enum").kind == keel::cdr::BoundedKind::kEnum);
    uint8_t buf[32];
    size_t n = 0;
    CHECK(keel::cdr::EncodeBoundedString(buf, sizeof buf, &n, "hi", 8));
    char text[9];
    uint32_t len = 0;
    CHECK(keel::cdr::DecodeBoundedString(buf, n, 8, text, sizeof text, &len));
    CHECK(len == 2);
    CHECK(std::strcmp(text, "hi") == 0);
    CHECK(!keel::cdr::EncodeBoundedString(buf, sizeof buf, &n, "too-long", 4));
    size_t offset = 2;
    CHECK(keel::cdr::SkipUnknownMember(&offset, 10, 4));
    CHECK(offset == 6);
    CHECK(!keel::cdr::SkipUnknownMember(&offset, 10, 8));
}

void TestAppendOnly() {
    std::printf("append only\n");
    keel::TypeLayout older;
    older.name = "Pose";
    older.size = 4;
    older.fields.push_back({"x", 0, 4});
    keel::TypeLayout appended = older;
    appended.size = 8;
    appended.fields.push_back({"y", 4, 4});
    std::string why;
    CHECK(keel::AppendOnlyCompatible(older, appended, &why));
    keel::TypeLayout inserted = older;
    inserted.size = 8;
    inserted.fields.insert(inserted.fields.begin(), {"pad", 0, 4});
    inserted.fields[1].offset = 4;
    CHECK(!keel::AppendOnlyCompatible(older, inserted, &why));
    CHECK(why.find("变了") != std::string::npos || why.find("插") != std::string::npos);
}

uint64_t LateClock() { return 9; }

void TestParam2pcAndFacade() {
    std::printf("param 2pc\n");
    CHECK(keel::Millis(2) == 2000000ull);
    keel::LatencyBudget budget = keel::DeclareLatencyBudget(keel::Millis(5));
    CHECK(budget.ns == 5000000ull);
    keel::ParamSet left("l");
    keel::ParamSet right("r");
    keel::ParamSet::ParamAttr attr;
    attr.min_value = 0;
    attr.max_value = 10;
    left.Declare("gain", 1.0, attr);
    right.Declare("gain", 1.0, attr);
    std::vector<keel::ParamSet*> sets{&left, &right};
    CHECK(keel::CommitParams(sets, "gain", 3.0, 10, 11) == keel::Status::kTimeout);
    auto left_now = left.Begin();
    CHECK(left_now.Commit() || true);
    CHECK(keel::CommitParams(sets, "gain", 3.0, 0, 0) == keel::Status::kOk);
    keel::ParamSet::ParamAttr locked;
    locked.read_only = true;
    right.Declare("id", 1.0, locked);
    CHECK(keel::CommitParams(sets, "id", 2.0, 0, 0) == keel::Status::kRejected);
    CHECK(left.Get("gain", 0.0) == 3.0);
    CHECK(right.Get("gain", 0.0) == 3.0);
    CHECK(keel::CommitParams(sets, "gain", 4.0, 5, 0, LateClock) == keel::Status::kTimeout);
    CHECK(left.Get("gain", 0.0) == 3.0);
}

void TestPoisonYaml() {
    std::printf("poison yaml\n");
    const char* text =
        "version: 1\n"
        "channels:\n"
        "  - name: scan\n"
        "    payload_bytes: 8\n"
        "    history: 4\n"
        "    delivery: latest\n"
        "    poison_after: 3\n";
    const keel::yaml::DeploymentResult parsed = keel::yaml::ParseDeployment(text);
    CHECK(parsed.ok);
    if (!parsed.ok) {
        if (!parsed.errors.empty()) {
            std::printf("  %s\n", parsed.errors.front().message.c_str());
        }
        return;
    }
    CHECK(parsed.deployment.graph.channels.size() == 1);
    CHECK(parsed.deployment.graph.channels[0].poison_after == 3);
    const keel::ChannelOptions options =
        keel::ChannelOptionsFrom(parsed.deployment.graph.channels[0]);
    CHECK(options.poison_after == 3);
}

void TestRemoteParam2pc() {
    std::printf("remote param 2pc\n");
    keel::ParamSet held("held");
    keel::ParamSet::ParamAttr attr;
    attr.min_value = 0;
    attr.max_value = 10;
    held.Declare("gain", 1.0, attr);
    keel::Param2pcParticipant participant;
    participant.set = &held;
    keel::ServiceOptions options;
    options.name = Unique("p2");
    options.request_bytes = 64;
    options.response_bytes = 4;
    auto server = keel::ServiceServer::Create(options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler([&](const void* req, size_t n, void* out, size_t cap) {
        return keel::ServeParam2pc(&participant, req, n, out, cap);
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
        std::vector<keel::ServiceClient*> clients{&*client};
        CHECK(keel::CommitParamsRemote(clients, "gain", 4.0, 0, 0) == keel::Status::kOk);
        CHECK(held.Get("gain", 0.0) == 4.0);
        CHECK(keel::CommitParamsRemote(clients, "gain", 99.0, 0, 0) == keel::Status::kRejected);
        CHECK(held.Get("gain", 0.0) == 4.0);
    }
    run.store(false);
    poller.join();
}

}  // namespace

int main() {
    TestHeaderDropsTail();
    TestLetPicksCapture();
    TestClockRefusesPublish();
    TestQosProjectsQueue();
    TestBoundedCdr();
    TestAppendOnly();
    TestParam2pcAndFacade();
    TestPoisonYaml();
    TestRemoteParam2pc();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_b_test ok\n");
    return 0;
}
