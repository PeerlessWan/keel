// 设计稿对照表里可以在默认构建里测的部分：池、日志环、二进制图、域套接字、CLOCK_TAI。

#include "keel/graph_bin.h"
#include "keel/rec_rotate.h"
#include "keel/let.h"
#include "keel/log_ring.h"
#include "keel/net/uds_registry.h"
#include "keel/pool.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>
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

void TestPool() {
    std::printf("pool\n");
    keel::WorkPool pool(1, 1);
    std::mutex gate;
    gate.lock();
    std::atomic<int> ran{0};
    CHECK(pool.Submit([&] {
        std::lock_guard<std::mutex> lock(gate);
        ran.fetch_add(1);
    }));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(pool.Submit([] {}));
    CHECK(!pool.Submit([] {}));
    CHECK(pool.rejected() >= 1);
    gate.unlock();
}

void TestLog() {
    std::printf("log ring\n");
    keel::LogRing ring(2, true);
    CHECK(ring.Write("one"));
    CHECK(ring.Write("two"));
    CHECK(!ring.Write("three"));
    CHECK(ring.dropped() >= 1);
    std::string text;
    CHECK(ring.Read(&text));
    CHECK(text == "one" || text == "two");
    ring.SetEnabled(false);
    CHECK(!ring.Write("off"));
}

void TestRotate() {
    std::printf("rotate\n");
    keel::RecRotate rotate;
    rotate.max_bytes = 10;
    CHECK(rotate.Admit(6));
    CHECK(rotate.part == 0);
    CHECK(rotate.Admit(6));
    CHECK(rotate.part == 1);
    CHECK(rotate.written == 6);
}

void TestGraphBin() {
    std::printf("graph bin\n");
    keel::deploy::GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = "scan";
    channel.payload_bytes = 64;
    channel.history = 4;
    channel.delivery = keel::deploy::Delivery::kQueue;
    graph.channels.push_back(channel);
    keel::deploy::ComponentSpec component;
    component.name = "a";
    component.process = "p";
    graph.components.push_back(component);
    std::vector<uint8_t> bytes;
    CHECK(keel::SaveGraph(graph, &bytes));
    keel::deploy::GraphSpec loaded;
    CHECK(keel::LoadGraph(bytes.data(), bytes.size(), &loaded));
    CHECK(loaded.channels.size() == 1);
    CHECK(loaded.channels[0].name == "scan");
    CHECK(loaded.channels[0].delivery == keel::deploy::Delivery::kQueue);
    CHECK(loaded.components[0].process == "p");
    channel.delivery = keel::deploy::Delivery::kDropOldest;
    channel.header = true;
    channel.variable = true;
    channel.auth = keel::deploy::AuthMode::kMac64;
    channel.integrity = keel::deploy::Integrity::kOn;
    graph.channels[0] = channel;
    graph.components[0].let = true;
    graph.components[0].period_ms = 20.0;
    graph.components[0].inputs.push_back("scan");
    graph.time_base = "tai";
    graph.chain_deadline_ns = 5000000;
    CHECK(keel::SaveGraph(graph, &bytes));
    CHECK(keel::LoadGraph(bytes.data(), bytes.size(), &loaded));
    CHECK(loaded.channels[0].delivery == keel::deploy::Delivery::kDropOldest);
    CHECK(loaded.channels[0].header);
    CHECK(loaded.channels[0].auth == keel::deploy::AuthMode::kMac64);
    CHECK(loaded.components[0].let);
    CHECK(loaded.components[0].period_ms == 20.0);
    CHECK(loaded.components[0].inputs.size() == 1);
    CHECK(loaded.time_base == "tai");
    CHECK(loaded.chain_deadline_ns == 5000000);
    std::vector<uint8_t> v1 = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '1'};
    CHECK(!keel::LoadGraph(v1.data(), v1.size(), &loaded));
    keel::deploy::ExecutorSpec executor;
    executor.name = "io";
    executor.type = "pool";
    executor.cores.push_back(2);
    graph.executors.push_back(executor);
    keel::deploy::ServiceSpec service;
    service.name = "roi";
    service.method_id = 7;
    service.event_id = 0x8001;
    service.timeout_ns = 1000;
    graph.services.push_back(service);
    CHECK(keel::SaveGraph(graph, &bytes));
    CHECK(keel::LoadGraph(bytes.data(), bytes.size(), &loaded));
    CHECK(loaded.executors.size() == 1);
    CHECK(loaded.executors[0].type == "pool");
    CHECK(loaded.executors[0].cores.size() == 1);
    CHECK(loaded.services[0].method_id == 7);
    CHECK(loaded.services[0].timeout_ns == 1000);
    CHECK(!keel::LoadGraph(bytes.data(), bytes.size() - 4, &loaded));
}

void TestUds() {
    std::printf("uds\n");
    const char* path = "/tmp/keel-uds-scheme";
    keel::net::UdsRegistry registry;
    std::string error;
    CHECK(registry.Listen(path, &error));
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    CHECK(keel::net::UdsRegistry::Register(path, "scan"));
    CHECK(keel::net::UdsRegistry::Find(path, "scan"));
    CHECK(!keel::net::UdsRegistry::Find(path, "missing"));
}

void TestTai() {
    std::printf("tai\n");
    keel::LetExecutor executor(keel::LetExecutor::Config{});
    executor.SetTimeBase(keel::TimeBase::kTai);
    CHECK(executor.CurrentTimeNs() > 0);
}

}  // namespace

int main() {
    TestPool();
    TestLog();
    TestRotate();
    TestGraphBin();
    TestUds();
    TestTai();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("scheme_test ok\n");
    return 0;
}
