// context_call_test.cc —— ctx.Call()：部署图驱动的服务调用。
//
// 这个测试要证明的不是"能调通一次"，而是 Call 相对裸 ServiceClient 多出来的四条
// 约束（也是它值得存在的理由）：
//   1. 来源唯一：ServiceOptions 全部从 deploy::ServiceSpec 推导，组件代码不写
//      服务名/槽大小/max_clients；两端 Build 同一个 GraphSpec 就必然一致。
//   2. 超时没有隐藏默认值：显式 timeout_ns > Spec 的 timeout_ns；两者都 0 时
//      返回 kNotBound，不会悄悄用 service.h 的 100 ms 默认实参。
//   3. 权限：只有 ServiceSpec::clients 里列出的组件能调；不在列表里 → kNotClient。
//   4. 尺寸：请求不得超过 Spec、响应缓冲区不得小于 Spec 声明的最大响应；不满足
//      在发请求之前拒绝（kTooSmall），服务端不会看到不合规请求。
//
// 另外钉住装配决策：
//   - 客户端在 Build 期 Open（服务端没起 → Build 失败，错误里点名进程）；
//   - 每个客户端组件独占一个 ServiceClient 槽位（两个组件并发调用不串包）；
//   - 服务端由 Context 建、由应用 Poll（Context 不建线程）。
//
// 退出码 0 = 全部通过。

#include "keel/context.h"

#include "keel/deployment.h"
#include "keel/service.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <unistd.h>

namespace {

using keel::ComponentContext;
using keel::ContextCallResult;
using keel::deploy::ComponentSpec;
using keel::deploy::GraphSpec;
using keel::deploy::ServiceSpec;

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("[FAIL] %s:%d %s\n", __FILE__, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

uint64_t NowNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

/// 每次调用一个新服务名：同一进程内跑多轮、或与别的 ctest 并行都不冲突。
std::string UniqueName(const char* tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
    return std::string("keel_ctxcall_") + tag + "_" +
           std::to_string(static_cast<unsigned long long>(::getpid())) + "_" +
           std::to_string(static_cast<unsigned long long>(n));
}

ComponentSpec MakeComponent(const std::string& name, const std::string& process) {
    ComponentSpec component;
    component.name = name;
    component.process = process;
    component.period_ms = 250.0;  // 大于用例里最长的 200 ms 调用超时
    component.wcet_us = 100.0;    // 远低于 90% 的单核阈值
    return component;
}

struct ClientSpec {
    std::string component;
    std::string process;
};

struct ServiceGraphOptions {
    std::string service;
    std::string server = "srv";
    std::string server_process = "srv_p";
    std::vector<ClientSpec> clients{{"cli", "cli_p"}};
    uint64_t timeout_ns = 0;
    size_t request_bytes = 64;
    size_t response_bytes = 64;
    size_t max_clients = 1;
};

GraphSpec MakeServiceGraph(const ServiceGraphOptions& options) {
    GraphSpec graph;
    graph.components.push_back(MakeComponent(options.server, options.server_process));
    ServiceSpec service;
    service.name = options.service;
    service.server = options.server;
    service.request_bytes = options.request_bytes;
    service.response_bytes = options.response_bytes;
    service.max_clients = options.max_clients;
    service.timeout_ns = options.timeout_ns;
    for (const ClientSpec& client : options.clients) {
        graph.components.push_back(MakeComponent(client.component, client.process));
        service.clients.push_back(client.component);
    }
    graph.services.push_back(service);
    return graph;
}

/// 测试 handler：原样回显（长度 = min(request, response_capacity)）。
size_t EchoHandler(const void* request, size_t request_bytes, void* response,
                   size_t response_capacity) {
    const size_t bytes = request_bytes < response_capacity ? request_bytes : response_capacity;
    if (bytes != 0) {
        std::memcpy(response, request, bytes);
    }
    return bytes;
}

/// 后台轮询线程：代替真实部署里服务端组件的 Poll 循环。
class Poller {
public:
    explicit Poller(keel::ServiceServer& server) : server_(server), thread_([this] { Loop(); }) {}
    ~Poller() { Stop(); }

    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    void Stop() {
        running_.store(false, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    /// 等到服务端挂接的槽位数达到 expected（服务端 Poll 时 Attach req 段）。
    bool WaitClients(size_t expected) {
        const uint64_t deadline = NowNs() + 2000000000ull;
        while (server_.clients() != expected) {
            if (NowNs() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        return true;
    }

private:
    void Loop() {
        while (running_.load(std::memory_order_relaxed)) {
            if (server_.Poll() == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    }

    keel::ServiceServer& server_;
    std::atomic<bool> running_{true};
    std::thread thread_;
};

const keel::ContextCallResult::Status kOk = ContextCallResult::Status::kOk;
const keel::ContextCallResult::Status kTimeout = ContextCallResult::Status::kTimeout;
const keel::ContextCallResult::Status kTooSmall = ContextCallResult::Status::kTooSmall;
const keel::ContextCallResult::Status kServerError = ContextCallResult::Status::kServerError;
const keel::ContextCallResult::Status kNotBound = ContextCallResult::Status::kNotBound;
const keel::ContextCallResult::Status kNotClient = ContextCallResult::Status::kNotClient;

// ---------------------------------------------------------------------------
// 1. 基本往返：服务端 Build → 客户端 Build → Call → Poll → 响应
// ---------------------------------------------------------------------------

void TestRoundTrip() {
    std::printf("[1] 基本往返：Build 两端 -> Call -> Poll -> 响应\n");
    ServiceGraphOptions options;
    options.service = UniqueName("roundtrip");
    options.timeout_ns = 200000000ull;  // 200 ms（部署图给的调用默认超时）
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, options.server_process.c_str(), &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        std::printf("  server build error: %s\n", error.c_str());
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        std::printf("  client build error: %s\n", error.c_str());
        return;
    }
    CHECK(client_context->service_server(options.service.c_str()) == nullptr);

    ComponentContext* client = client_context->For("cli");
    CHECK(client != nullptr);
    if (client == nullptr) {
        return;
    }

    char response[64] = {};
    const char request[] = "hello";
    const ContextCallResult result = client->Call(options.service.c_str(), request,
                                                  sizeof request - 1, response, sizeof response);
    CHECK(result.status == kOk);
    CHECK(result.ok());
    CHECK(result.response_bytes == sizeof request - 1);
    CHECK(std::memcmp(response, request, sizeof request - 1) == 0);
    CHECK(client->LastError().empty());
    CHECK(client->AccessErrors() == 0);
    CHECK(poller.WaitClients(1));
    CHECK(server->handled() == 1);
}

// ---------------------------------------------------------------------------
// 2. 权限：不在 clients 里 → kNotClient；未知服务 → kNotBound
// ---------------------------------------------------------------------------

void TestPermissionAndUnknownService() {
    std::printf("[2] 权限：不在 clients 里 -> kNotClient；未知服务 -> kNotBound\n");
    ServiceGraphOptions options;
    options.service = UniqueName("perm");
    GraphSpec graph = MakeServiceGraph(options);
    graph.components.push_back(MakeComponent("other", "other_p"));

    std::string error;
    auto other_context = keel::Context::Build(graph, "other_p", &error);
    CHECK(other_context.has_value());
    if (!other_context.has_value()) {
        std::printf("  build error: %s\n", error.c_str());
        return;
    }
    ComponentContext* other = other_context->For("other");
    CHECK(other != nullptr);
    if (other == nullptr) {
        return;
    }

    uint32_t request = 7;
    uint32_t response = 0;
    ContextCallResult result = other->Call(options.service.c_str(), &request, sizeof request,
                                           &response, sizeof response, 1000000000ull);
    CHECK(result.status == kNotClient);
    CHECK(other->AccessErrors() == 1);
    CHECK(Contains(other->LastError(), "clients"));
    CHECK(Contains(other->LastError(), options.service));

    result = other->Call("no_such_service", &request, sizeof request, &response, sizeof response,
                         1000000000ull);
    CHECK(result.status == kNotBound);
    CHECK(other->AccessErrors() == 2);
    CHECK(Contains(other->LastError(), "不在部署图"));
    CHECK(Contains(other->LastError(), options.service));  // 诊断列出可用服务

    result =
        other->Call(nullptr, &request, sizeof request, &response, sizeof response, 1000000000ull);
    CHECK(result.status == kNotBound);
    CHECK(other->AccessErrors() == 3);
    CHECK(Contains(other->LastError(), "服务名不能为空"));
}

// ---------------------------------------------------------------------------
// 3. 超时：服务端不 Poll → kTimeout
// ---------------------------------------------------------------------------

void TestTimeoutWithoutPoll() {
    std::printf("[3] 超时：服务端不 Poll -> kTimeout\n");
    ServiceGraphOptions options;
    options.service = UniqueName("timeout");
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        std::printf("  server build error: %s\n", error.c_str());
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    server->SetHandler(EchoHandler);

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        std::printf("  client build error: %s\n", error.c_str());
        return;
    }
    ComponentContext* client = client_context->For("cli");
    CHECK(client != nullptr);
    if (client == nullptr) {
        return;
    }

    char response[64] = {};
    const uint64_t start = NowNs();
    ContextCallResult result =
        client->Call(options.service.c_str(), "x", 1, response, sizeof response, 50000000ull);
    const uint64_t elapsed = NowNs() - start;
    CHECK(result.status == kTimeout);
    CHECK(result.response_bytes == 0);
    CHECK(elapsed >= 40000000ull);  // 真的等到了 deadline，不是立刻返回
    CHECK(elapsed < 2000000000ull);
    CHECK(Contains(client->LastError(), "没有响应"));

    // 服务端开始 Poll 后恢复。上一条超时请求还没发布（在等 req 读者挂接），
    // 因此不会留下迟到响应污染这一次。
    Poller poller(*server);
    result =
        client->Call(options.service.c_str(), "x", 1, response, sizeof response, 2000000000ull);
    CHECK(result.status == kOk);
    CHECK(result.response_bytes == 1);
    CHECK(response[0] == 'x');
}

// ---------------------------------------------------------------------------
// 4. 服务端没启动 → Build 失败，错误点名服务端进程；启动后重试能成功
// ---------------------------------------------------------------------------

void TestServerNotStarted() {
    std::printf("[4] 服务端没启动 -> Build 失败（E_CONTEXT_SERVICE_CLIENT_OPEN）\n");
    ServiceGraphOptions options;
    options.service = UniqueName("noserver");
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto early_client = keel::Context::Build(graph, "cli_p", &error);
    CHECK(!early_client.has_value());
    CHECK(Contains(error, "E_CONTEXT_SERVICE_CLIENT_OPEN"));
    CHECK(Contains(error, options.service));
    CHECK(Contains(error, options.server_process));  // 诊断指名服务端进程
    CHECK(Contains(error, "resp"));                  // 说明缺的是 resp 段/信号量

    // 服务端先 Build，再重试客户端 Build：失败的 Open 不能留下残留 req 段，
    // 否则 max_clients=1 时第二次 Open 会跳过槽位 0 而失败。
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        std::printf("  server build error: %s\n", error.c_str());
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        std::printf("  retry build error: %s\n", error.c_str());
        return;
    }
    ComponentContext* client = client_context->For("cli");
    CHECK(client != nullptr);
    if (client == nullptr) {
        return;
    }
    char response[64] = {};
    const ContextCallResult result =
        client->Call(options.service.c_str(), "retry", 5, response, sizeof response, 2000000000ull);
    CHECK(result.status == kOk);
    CHECK(result.response_bytes == 5);
    CHECK(std::memcmp(response, "retry", 5) == 0);
}

// ---------------------------------------------------------------------------
// 5. 尺寸契约：请求/响应缓冲区与 Spec 不符 → kTooSmall，请求不发出
// ---------------------------------------------------------------------------

void TestSizeContract() {
    std::printf("[5] 尺寸：请求超限 / 响应缓冲区不足 -> kTooSmall，请求不发出\n");
    ServiceGraphOptions options;
    options.service = UniqueName("size");
    options.request_bytes = 16;
    options.response_bytes = 32;
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        std::printf("  server build error: %s\n", error.c_str());
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    std::atomic<uint64_t> handled{0};
    server->SetHandler([&handled](const void* request, size_t request_bytes, void* response,
                                  size_t response_capacity) -> size_t {
        handled.fetch_add(1, std::memory_order_relaxed);
        const size_t bytes = request_bytes < response_capacity ? request_bytes : response_capacity;
        if (bytes != 0) {
            std::memcpy(response, request, bytes);
        }
        return bytes;
    });
    Poller poller(*server);

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        std::printf("  client build error: %s\n", error.c_str());
        return;
    }
    ComponentContext* client = client_context->For("cli");
    CHECK(client != nullptr);
    if (client == nullptr) {
        return;
    }

    uint8_t request[32] = {};
    request[0] = 1;
    request[1] = 2;
    request[2] = 3;
    request[3] = 4;
    uint8_t response[64] = {};

    // 1. 请求超过部署图的 request_bytes。
    ContextCallResult result = client->Call(options.service.c_str(), request, 17, response,
                                            sizeof response, 1000000000ull);
    CHECK(result.status == kTooSmall);
    CHECK(Contains(client->LastError(), "request_bytes"));

    // 2. 响应缓冲区小于部署图的 response_bytes（即使本次实际响应可能更短）。
    result = client->Call(options.service.c_str(), request, 4, response, 31, 1000000000ull);
    CHECK(result.status == kTooSmall);
    CHECK(Contains(client->LastError(), "response_bytes"));

    // 3. request=nullptr 但长度非 0。
    result =
        client->Call(options.service.c_str(), nullptr, 4, response, sizeof response, 1000000000ull);
    CHECK(result.status == kTooSmall);
    CHECK(Contains(client->LastError(), "request=nullptr"));

    // 4. response=nullptr 但容量非 0。
    result =
        client->Call(options.service.c_str(), request, 4, nullptr, sizeof response, 1000000000ull);
    CHECK(result.status == kTooSmall);
    CHECK(Contains(client->LastError(), "response=nullptr"));

    // 四次都必须在发请求之前拒绝：服务端一次都没被调用。
    CHECK(handled.load() == 0);

    // 5. 正向：更短的请求合法（<= Spec），缓冲区恰好等于 Spec。
    result = client->Call(options.service.c_str(), request, 4, response, 32, 2000000000ull);
    CHECK(result.status == kOk);
    CHECK(result.response_bytes == 4);
    CHECK(response[0] == 1 && response[3] == 4);

    // 6. 缓冲区比 Spec 大也合法；超出 Spec.response_bytes 的部分不能被写。
    std::memset(response, 0xAA, sizeof response);
    result =
        client->Call(options.service.c_str(), request, 4, response, sizeof response, 2000000000ull);
    CHECK(result.status == kOk);
    CHECK(result.response_bytes == 4);
    CHECK(response[32] == 0xAA);
    CHECK(handled.load() == 2);
}

// ---------------------------------------------------------------------------
// 6. 两个客户端并发调用：各自拿到自己的响应（不串包）
// ---------------------------------------------------------------------------

void TestConcurrentClients() {
    std::printf("[6] 两个客户端并发调用 -> 各自响应不串包\n");
    ServiceGraphOptions options;
    options.service = UniqueName("twocli");
    options.clients = {{"cli_a", "cli_p"}, {"cli_b", "cli_p"}};
    options.max_clients = 2;
    options.request_bytes = 16;
    options.response_bytes = 16;
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        std::printf("  server build error: %s\n", error.c_str());
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        std::printf("  client build error: %s\n", error.c_str());
        return;
    }
    ComponentContext* client_a = client_context->For("cli_a");
    ComponentContext* client_b = client_context->For("cli_b");
    CHECK(client_a != nullptr);
    CHECK(client_b != nullptr);
    if (client_a == nullptr || client_b == nullptr) {
        return;
    }

    struct Payload {
        uint32_t id = 0;
        uint32_t seq = 0;
        uint32_t pad0 = 0;
        uint32_t pad1 = 0;
    };
    static_assert(sizeof(Payload) == 16, "Payload 必须是 16 B");

    // 两个槽位都要被服务端挂上：每个组件一个 ServiceClient、一个 req 段。
    CHECK(poller.WaitClients(2));
    CHECK(server->clients() == 2);

    constexpr int kIterations = 100;
    std::atomic<int> failures{0};
    const auto worker = [&](ComponentContext* client, uint32_t base) {
        int local_failures = 0;
        for (int i = 0; i < kIterations; ++i) {
            Payload request;
            request.id = base + static_cast<uint32_t>(i);
            request.seq = static_cast<uint32_t>(i);
            Payload response;
            const ContextCallResult result =
                client->Call(options.service.c_str(), &request, sizeof request, &response,
                             sizeof response, 2000000000ull);
            if (result.status != kOk || result.response_bytes != sizeof request) {
                ++local_failures;
                continue;
            }
            if (response.id != request.id || response.seq != request.seq) {
                ++local_failures;  // 串包：拿到了另一个客户端的响应
            }
        }
        failures.fetch_add(local_failures, std::memory_order_relaxed);
    };

    std::thread first(worker, client_a, 1000u);
    std::thread second(worker, client_b, 2000u);
    first.join();
    second.join();

    CHECK(failures.load() == 0);
    CHECK(server->handled() == 2 * static_cast<uint64_t>(kIterations));
}

// ---------------------------------------------------------------------------
// 7. 超时来源：Spec 与调用都为 0 → kNotBound；Spec 有值 → 用 Spec
// ---------------------------------------------------------------------------

void TestTimeoutPolicy() {
    std::printf("[7] 超时：两个来源都 0 -> kNotBound（不静默用默认值）\n");
    {
        ServiceGraphOptions options;
        options.service = UniqueName("notimeout");
        options.timeout_ns = 0;  // 部署图没给
        const GraphSpec graph = MakeServiceGraph(options);

        std::string error;
        auto server_context = keel::Context::Build(graph, "srv_p", &error);
        CHECK(server_context.has_value());
        if (!server_context.has_value()) {
            return;
        }
        keel::ServiceServer* server = server_context->service_server(options.service.c_str());
        CHECK(server != nullptr);
        if (server == nullptr) {
            return;
        }
        std::atomic<uint64_t> handled{0};
        server->SetHandler([&handled](const void*, size_t, void*, size_t) -> size_t {
            handled.fetch_add(1, std::memory_order_relaxed);
            return 0;
        });

        auto client_context = keel::Context::Build(graph, "cli_p", &error);
        CHECK(client_context.has_value());
        if (!client_context.has_value()) {
            return;
        }
        ComponentContext* client = client_context->For("cli");
        CHECK(client != nullptr);
        if (client == nullptr) {
            return;
        }

        uint32_t request = 1;
        uint8_t response[64] = {};
        // 第六个参数用默认值 0：部署图也没给 → 必须直接拒绝，不能等 100 ms 再超时。
        const uint64_t start = NowNs();
        ContextCallResult result = client->Call(options.service.c_str(), &request, sizeof request,
                                                &response, sizeof response);
        const uint64_t elapsed = NowNs() - start;
        CHECK(result.status == kNotBound);
        CHECK(result.response_bytes == 0);
        CHECK(elapsed < 500000000ull);  // 立刻返回，没有悄悄用某个默认超时
        CHECK(Contains(client->LastError(), "timeout_ns"));
        CHECK(client->AccessErrors() == 0);  // 配置错误不是访问权限错误

        // 启动 Poller 后再看：被拒绝的调用根本没有发布请求。
        Poller poller(*server);
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        CHECK(handled.load() == 0);

        // 显式给超时就能调（同一张图、同一个服务，只换调用参数）。
        result = client->Call(options.service.c_str(), &request, sizeof request, &response,
                              sizeof response, 2000000000ull);
        CHECK(result.status == kOk);
        CHECK(result.response_bytes == 0);  // handler 返回空响应
    }

    std::printf("[7b] 超时：调用为 0 时用 Spec 的 timeout_ns\n");
    {
        ServiceGraphOptions options;
        options.service = UniqueName("spectimeout");
        options.timeout_ns = 50000000ull;  // 50 ms
        const GraphSpec graph = MakeServiceGraph(options);

        std::string error;
        auto server_context = keel::Context::Build(graph, "srv_p", &error);
        CHECK(server_context.has_value());
        if (!server_context.has_value()) {
            return;
        }
        keel::ServiceServer* server = server_context->service_server(options.service.c_str());
        CHECK(server != nullptr);
        if (server == nullptr) {
            return;
        }
        server->SetHandler(EchoHandler);

        auto client_context = keel::Context::Build(graph, "cli_p", &error);
        CHECK(client_context.has_value());
        if (!client_context.has_value()) {
            return;
        }
        ComponentContext* client = client_context->For("cli");
        CHECK(client != nullptr);
        if (client == nullptr) {
            return;
        }

        char response[64] = {};
        const uint64_t start = NowNs();
        ContextCallResult result =
            client->Call(options.service.c_str(), "x", 1, response, sizeof response, 0);
        const uint64_t elapsed = NowNs() - start;
        CHECK(result.status == kTimeout);
        CHECK(elapsed >= 40000000ull);  // 确实用了 Spec 的 50 ms
        CHECK(elapsed < 2000000000ull);

        Poller poller(*server);
        result = client->Call(options.service.c_str(), "x", 1, response, sizeof response, 0);
        CHECK(result.status == kOk);
        CHECK(result.response_bytes == 1);
        CHECK(response[0] == 'x');
    }
}

// ---------------------------------------------------------------------------
// 8. 服务端没有 handler → kServerError（而不是假成功/超时）
// ---------------------------------------------------------------------------

void TestServerError() {
    std::printf("[8] 服务端没有 handler -> kServerError\n");
    ServiceGraphOptions options;
    options.service = UniqueName("srvfail");
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    Poller poller(*server);  // 故意不 SetHandler

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        return;
    }
    ComponentContext* client = client_context->For("cli");
    CHECK(client != nullptr);
    if (client == nullptr) {
        return;
    }
    char response[64] = {};
    const ContextCallResult result =
        client->Call(options.service.c_str(), "x", 1, response, sizeof response, 2000000000ull);
    CHECK(result.status == kServerError);
    CHECK(Contains(client->LastError(), "SetHandler"));
    CHECK(server->rejected() == 0);  // 不是请求头非法，是"没有处理器"
}

// ---------------------------------------------------------------------------
// 9. 服务端 handler 返回超过 Spec：被截断 → kServerError（不冒充完整成功）
// ---------------------------------------------------------------------------

void TestOversizeResponse() {
    std::printf("[9] handler 返回超过 response_bytes -> 截断 + kServerError\n");
    ServiceGraphOptions options;
    options.service = UniqueName("oversize");
    options.request_bytes = 16;
    options.response_bytes = 16;
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    server->SetHandler([](const void* request, size_t request_bytes, void* response,
                          size_t response_capacity) -> size_t {
        const size_t bytes = request_bytes < response_capacity ? request_bytes : response_capacity;
        if (bytes != 0) {
            std::memcpy(response, request, bytes);
        }
        return response_capacity + 8;  // 违约：声称写了超过部署图的 response_bytes
    });
    Poller poller(*server);

    auto client_context = keel::Context::Build(graph, "cli_p", &error);
    CHECK(client_context.has_value());
    if (!client_context.has_value()) {
        return;
    }
    ComponentContext* client = client_context->For("cli");
    CHECK(client != nullptr);
    if (client == nullptr) {
        return;
    }

    uint8_t request[4] = {1, 2, 3, 4};
    uint8_t response[32] = {};
    const ContextCallResult result = client->Call(options.service.c_str(), request, sizeof request,
                                                  response, sizeof response, 2000000000ull);
    CHECK(result.status == kServerError);
    CHECK(result.response_bytes == options.response_bytes);  // 截断后的长度
    CHECK(response[0] == 1 && response[3] == 4);             // 前缀仍然可读
    CHECK(Contains(client->LastError(), "response_bytes"));
    CHECK(Contains(client->LastError(), "截断"));
    CHECK(server->handled() == 1);
    CHECK(server->rejected() == 0);
}

// ---------------------------------------------------------------------------
// 10. 槽位满：max_clients 个槽位都被占用 → 客户端 Build 失败；释放后重试成功
// ---------------------------------------------------------------------------

void TestSlotsFull() {
    std::printf("[10] max_clients 槽位占满 -> Build 失败；释放后重试成功\n");
    ServiceGraphOptions options;
    options.service = UniqueName("slots");
    options.clients = {{"cli_a", "cli_a_p"}, {"cli_b", "cli_b_p"}};
    options.max_clients = 2;
    const GraphSpec graph = MakeServiceGraph(options);

    std::string error;
    auto server_context = keel::Context::Build(graph, "srv_p", &error);
    CHECK(server_context.has_value());
    if (!server_context.has_value()) {
        return;
    }
    keel::ServiceServer* server = server_context->service_server(options.service.c_str());
    CHECK(server != nullptr);
    if (server == nullptr) {
        return;
    }
    server->SetHandler(EchoHandler);

    // cli_a 占槽位 0；再手工占掉槽位 1，模拟"另一个客户端的进程还活着"。
    auto client_a_context = keel::Context::Build(graph, "cli_a_p", &error);
    CHECK(client_a_context.has_value());
    if (!client_a_context.has_value()) {
        return;
    }
    std::optional<keel::ServiceClient> blocker =
        keel::ServiceClient::Open(keel::ServiceOptionsFrom(graph.services.front()));
    CHECK(blocker.has_value());
    if (!blocker.has_value()) {
        return;
    }

    // 槽位满：Open 扫描完 max_clients 个槽位后返回 nullopt，Build 必须拒绝。
    auto client_b_context = keel::Context::Build(graph, "cli_b_p", &error);
    CHECK(!client_b_context.has_value());
    CHECK(Contains(error, "E_CONTEXT_SERVICE_CLIENT_OPEN"));
    CHECK(Contains(error, options.service));
    CHECK(Contains(error, "max_clients"));

    // 释放槽位 1 后，同一个进程名可以重试成功（失败的 Build 不留残留段）。
    blocker.reset();
    client_b_context = keel::Context::Build(graph, "cli_b_p", &error);
    CHECK(client_b_context.has_value());
    if (!client_b_context.has_value()) {
        std::printf("  retry build error: %s\n", error.c_str());
        return;
    }
    ComponentContext* client_b = client_b_context->For("cli_b");
    CHECK(client_b != nullptr);
    if (client_b == nullptr) {
        return;
    }
    Poller poller(*server);
    char response[64] = {};
    const ContextCallResult result =
        client_b->Call(options.service.c_str(), "ok", 2, response, sizeof response, 2000000000ull);
    CHECK(result.status == kOk);
    CHECK(result.response_bytes == 2);
    CHECK(std::memcmp(response, "ok", 2) == 0);
}

}  // namespace

int main() {
    TestRoundTrip();
    TestPermissionAndUnknownService();
    TestTimeoutWithoutPoll();
    TestServerNotStarted();
    TestSizeContract();
    TestConcurrentClients();
    TestTimeoutPolicy();
    TestServerError();
    TestOversizeResponse();
    TestSlotsFull();

    if (g_failures == 0) {
        std::printf("\ncontext_call_test: 全部通过（%d 项断言）\n", g_checks);
        return 0;
    }
    std::printf("\ncontext_call_test: %d/%d 项断言失败\n", g_failures, g_checks);
    return 1;
}
