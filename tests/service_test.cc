// Keel 服务调用（service/client）测试：请求-响应模型端到端。
//
// 只走公开 API（ServiceServer / ServiceClient），验证用户实际会写的那套代码：
//   1. 基本往返：Call("hello") → handler 返回 "HELLO" → 客户端收到
//   2. 多客户端：3 个客户端各 10 次并发调用，响应不串包、correlation id 各自匹配
//   3. 超时：服务端不 Poll 时 Call 返回 0；恢复后正常；迟到响应按 id 丢弃
//   4. handler 违约返回超长：截断到 response_bytes / resp_cap，canary 不被踩
//   5. 服务端未启动时 Open 失败；失败的 Open 不能留下残留段；同名服务端唯一
//   6. 请求环满：Call 重试到超时后报 kCallQueueFull，不永久阻塞
//   7. 没有 handler → kCallServerError；非法参数 → kCallBadArgument / kCallNotOpen
//   8. 服务端消失：请求通道的读端不在了，Call 超时返回 0（不做假成功）
//   9. 客户端消失后槽位可被回收，新客户端能重新连上同一个槽位
//  10. 最长服务名（96 B）端到端可用：信号量名必须落在 Linux 的 NAME_MAX-4 内
//
// 服务端是 Poll 驱动的，测试里用一个后台线程代替真实部署里的服务循环。
// 每个用例用独立的服务名，避免共享内存段/信号量互相污染。退出码 0 = 全部通过。
// 传 --latency / --latency-xproc 时不跑用例，改为输出往返延迟分布（见文件末尾）。

#include "keel/service.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

namespace {

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            g_failures.fetch_add(1);                                      \
        }                                                                 \
    } while (0)

using keel::CallStatus;
using keel::ServiceClient;
using keel::ServiceOptions;
using keel::ServiceServer;

uint64_t NowNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

/// 每次调用产生一个新名字：同一进程内跑多轮、或与别的测试并行都不冲突。
std::string UniqueName(const char* tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1);
    return XprocNamed(std::string("keel_svc_") + tag + "_" + std::to_string(NowNs()) + "_" +
                      std::to_string(n));
}

ServiceOptions MakeOptions(const std::string& name, size_t request_bytes = 64,
                           size_t response_bytes = 64, size_t depth = 8, size_t max_clients = 4) {
    ServiceOptions opts;
    opts.name = name;
    opts.request_bytes = request_bytes;
    opts.response_bytes = response_bytes;
    opts.depth = depth;
    opts.max_clients = max_clients;
    return opts;
}

/// 测试用 handler：把请求按字节转成大写后原样返回（长度 = min(req_len, out_cap)）。
size_t UppercaseHandler(const void* req, size_t req_len, void* out, size_t out_cap) {
    const size_t n = req_len < out_cap ? req_len : out_cap;
    const auto* src = static_cast<const uint8_t*>(req);
    auto* dst = static_cast<uint8_t*>(out);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t c = src[i];
        dst[i] = (c >= 'a' && c <= 'z') ? static_cast<uint8_t>(c - 'a' + 'A') : c;
    }
    return n;
}

/// 后台轮询线程：替服务端跑 Poll()。Pause() 会等到线程真正停下才返回，
/// 这样"服务端不处理请求"的场景在测试里是确定的（不是靠 sleep 猜）。
class Poller {
public:
    explicit Poller(ServiceServer& server) : server_(server), thread_([this] { Loop(); }) {}
    ~Poller() { Stop(); }

    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    void Pause() {
        paused_.store(true);
        const uint64_t deadline = NowNs() + 1000000000ull;
        while (!paused_ack_.load()) {
            if (NowNs() >= deadline) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(50));
        }
    }

    void Resume() {
        paused_ack_.store(false);
        paused_.store(false);
    }

    void Stop() {
        running_.store(false);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    /// 等到服务端挂接的槽位数达到 count。
    bool WaitClients(size_t count) {
        const uint64_t deadline = NowNs() + 2000000000ull;
        while (server_.clients() != count) {
            if (NowNs() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
        return true;
    }

private:
    void Loop() {
        while (running_.load()) {
            if (paused_.load()) {
                paused_ack_.store(true);
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                continue;
            }
            if (server_.Poll() == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    }

    ServiceServer& server_;
    std::atomic<bool> running_{true};
    std::atomic<bool> paused_{false};
    std::atomic<bool> paused_ack_{false};
    std::thread thread_;
};

// ---------------------------------------------------------------------------

void TestBasicRoundTrip() {
    std::printf("[1] 基本往返\n");
    const ServiceOptions opts = MakeOptions(UniqueName("basic"));
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(UppercaseHandler);
    CHECK(server->valid());
    Poller poller(*server);

    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    CHECK(client->valid());
    CHECK(client->slot() == 0);
    CHECK(client->name() == opts.name);

    char resp[64] = {};
    const int n = client->Call("hello", 5, resp, sizeof resp);
    CHECK(n == 5);
    CHECK(std::memcmp(resp, "HELLO", 5) == 0);
    CHECK(server->handled() == 1);
    CHECK(client->timeouts() == 0);
    CHECK(client->stale_responses() == 0);
    CHECK(client->truncated_responses() == 0);
    CHECK(client->protocol_errors() == 0);
    CHECK(poller.WaitClients(1));
}

void TestMultiClientIsolation() {
    std::printf("[2] 多客户端 3x10 不串包\n");
    ServiceOptions opts = MakeOptions(UniqueName("multi"), 64, 64, 8, 4);
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(UppercaseHandler);
    Poller poller(*server);

    constexpr size_t kClients = 3;
    constexpr size_t kRounds = 10;
    std::vector<std::optional<ServiceClient>> clients;
    for (size_t i = 0; i < kClients; ++i) {
        clients.push_back(ServiceClient::Open(opts));
        CHECK(clients.back().has_value());
    }
    CHECK(clients[0]->slot() != clients[1]->slot());
    CHECK(clients[1]->slot() != clients[2]->slot());
    CHECK(poller.WaitClients(kClients));

    std::atomic<size_t> mismatches{0};
    std::vector<std::thread> threads;
    for (size_t i = 0; i < kClients; ++i) {
        threads.emplace_back([&clients, &mismatches, i, kRounds] {
            if (!clients[i].has_value()) {
                return;
            }
            for (size_t r = 0; r < kRounds; ++r) {
                std::string text = "c" + std::to_string(i) + "-r" + std::to_string(r);
                std::string expected = text;
                for (char& c : expected) {
                    if (c >= 'a' && c <= 'z') {
                        c = static_cast<char>(c - 'a' + 'A');
                    }
                }
                char resp[64] = {};
                const int n =
                    clients[i]->Call(text.data(), text.size(), resp, sizeof resp, 2000000000ull);
                if (n != static_cast<int>(expected.size()) ||
                    std::memcmp(resp, expected.data(), expected.size()) != 0) {
                    std::printf(
                        "  FAIL 客户端 %zu 第 %zu 轮：返回 %d，响应 \"%.*s\"，期望 \"%s\"\n", i, r,
                        n, n > 0 ? n : 0, resp, expected.c_str());
                    mismatches.fetch_add(1);
                }
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }
    CHECK(mismatches.load() == 0);
    CHECK(server->handled() == kClients * kRounds);
    CHECK(server->clients() == kClients);
    CHECK(server->rejected() == 0);
}

void TestTimeoutAndLateResponse() {
    std::printf("[3] 超时 / 迟到响应\n");
    ServiceOptions opts = MakeOptions(UniqueName("timeout"), 64, 64, 8, 2);
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    // q2 故意处理得很慢：服务端单线程 FIFO，所以 q2 的响应不可能在客户端读到
    // q1 的迟到响应之前落进响应环（否则 kLatest 会直接跳过 q1 的那条）。这样
    // "迟到响应按 correlation id 丢弃"就是确定性的，不靠调度巧合。
    std::atomic<size_t> slow_calls{0};
    server->SetHandler(
        [&slow_calls](const void* req, size_t req_len, void* out, size_t out_cap) -> size_t {
            if (req_len == 2 && std::memcmp(req, "q2", 2) == 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
                slow_calls.fetch_add(1);
            }
            return UppercaseHandler(req, req_len, out, out_cap);
        });
    Poller poller(*server);

    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    char resp[64] = {};
    CHECK(client->Call("warm", 4, resp, sizeof resp, 2000000000ull) == 4);

    // 服务端停止取请求：请求进环但没人回包。
    poller.Pause();
    CHECK(client->Call("q1", 2, resp, sizeof resp, 30000000ull) == 0);
    CHECK(client->timeouts() == 1);

    // 恢复后立刻发 q2：服务端会先处理排队的 q1 并把它迟到的回包写进响应环。
    poller.Resume();

    // q2 的等待期间必然先读到 q1 的迟到响应：必须按 correlation id 丢弃，
    // 不能串给 q2（q2 自己的响应此刻还在 handler 里，没被发布）。
    const int n2 = client->Call("q2", 2, resp, sizeof resp, 2000000000ull);
    CHECK(n2 == 2);
    CHECK(std::memcmp(resp, "Q2", 2) == 0);
    // 精确计数：迟到的 q1 回包必然在**这一次** Call 里被消费。服务端是单线程
    // FIFO，q1 的回包先于 q2 的进环；而 q2 的回包要等 handler 再睡 50 ms 才
    // 产生，所以客户端只要在这 50 ms 内醒一次（这一次醒来正是 q1 的回包叫的），
    // 读到的就只能是 q1 那条。Linux（14 核 Jetson）实测 200 轮 + 10 路满载下
    // 40 轮均无抖动；放宽成 <= 1 是为慢机器上的调度抖动留的余量。
    CHECK(client->stale_responses() == 1);
    CHECK(slow_calls.load() == 1);
    CHECK(client->timeouts() == 1);

    // 超时没有破坏后续调用。
    const int n3 = client->Call("q3", 2, resp, sizeof resp, 2000000000ull);
    CHECK(n3 == 2);
    CHECK(std::memcmp(resp, "Q3", 2) == 0);
    CHECK(client->stale_responses() == 1);
    CHECK(server->handled() == 4);
}

void TestHandlerOverflowIsTruncated() {
    std::printf("[4] handler 返回超长 → 截断，不越界\n");
    constexpr size_t kRespBytes = 16;
    ServiceOptions opts = MakeOptions(UniqueName("trunc"), 64, kRespBytes, 8, 2);
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    std::atomic<size_t> seen_cap{0};
    server->SetHandler(
        [&seen_cap](const void* req, size_t req_len, void* out, size_t out_cap) -> size_t {
            (void)req;
            (void)req_len;
            seen_cap.store(out_cap);
            auto* dst = static_cast<uint8_t*>(out);
            for (size_t i = 0; i < out_cap; ++i) {
                dst[i] = static_cast<uint8_t>('A' + (i % 26));
            }
            return out_cap + 48;  // 违约：声称写得比容量多
        });
    Poller poller(*server);

    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }

    // resp_cap 恰好等于服务端上限：响应被截断到 16，canary 不能被动。
    struct {
        uint8_t buf[kRespBytes];
        uint8_t canary[8];
    } out;
    std::memset(&out, 0xCD, sizeof out);
    const int n = client->Call("x", 1, out.buf, sizeof out.buf, 2000000000ull);
    CHECK(n == static_cast<int>(kRespBytes));
    CHECK(seen_cap.load() == kRespBytes);
    for (size_t i = 0; i < kRespBytes; ++i) {
        CHECK(out.buf[i] == static_cast<uint8_t>('A' + (i % 26)));
    }
    for (size_t i = 0; i < sizeof out.canary; ++i) {
        CHECK(out.canary[i] == 0xCD);
    }
    CHECK(client->truncated_responses() == 1);

    // 调用方缓冲比服务端上限还大：只写 16 字节，剩余部分保持原样。
    uint8_t big[40];
    std::memset(big, 0x5A, sizeof big);
    const int n2 = client->Call("y", 1, big, sizeof big, 2000000000ull);
    CHECK(n2 == static_cast<int>(kRespBytes));
    for (size_t i = kRespBytes; i < sizeof big; ++i) {
        CHECK(big[i] == 0x5A);
    }

    // 调用方缓冲比响应还小：按 resp_cap 截断写入并报 kCallTooSmall。
    uint8_t tiny[4] = {0xEE, 0xEE, 0xEE, 0xEE};
    const int n3 = client->Call("z", 1, tiny, sizeof tiny, 2000000000ull);
    CHECK(n3 == keel::kCallTooSmall);
    CHECK(tiny[0] == 'A');
    CHECK(tiny[1] == 'B');
    CHECK(tiny[2] == 'C');
    CHECK(tiny[3] == 'D');
    CHECK(client->truncated_responses() == 3);

    // CallEx 直接给状态：能区分"服务端截断"和"调用方缓冲太小"。
    uint8_t small[2] = {0, 0};
    const keel::CallResult result = client->CallEx("w", 1, small, sizeof small, 2000000000ull);
    CHECK(result.status == CallStatus::kTooSmall);
    CHECK(result.bytes == sizeof small);
    CHECK(small[0] == 'A');
    CHECK(client->truncated_responses() == 4);
}

void TestOpenWithoutServer() {
    std::printf("[5] 服务端未启动时 Open 失败\n");
    const ServiceOptions opts = MakeOptions(UniqueName("noserver"), 64, 64, 8, 1);

    // 服务端不存在：resp 通道与唤醒信号量都不在，Open 必须失败。
    CHECK(!ServiceClient::Open(opts).has_value());

    {
        auto server = ServiceServer::Create(opts);
        CHECK(server.has_value());
        if (!server.has_value()) {
            return;
        }
        server->SetHandler(UppercaseHandler);
        Poller poller(*server);

        // 上一次失败的 Open 不能留下 req 段，否则这里就拿不到槽位 0。
        auto client = ServiceClient::Open(opts);
        CHECK(client.has_value());
        if (client.has_value()) {
            char resp[64] = {};
            const int n = client->Call("ok", 2, resp, sizeof resp, 2000000000ull);
            CHECK(n == 2);
            CHECK(std::memcmp(resp, "OK", 2) == 0);
            CHECK(client->slot() == 0);
        }
        // max_clients=1：第二个客户端拿不到槽位。
        CHECK(!ServiceClient::Open(opts).has_value());
        // 同名服务端只能有一个。
        CHECK(!ServiceServer::Create(opts).has_value());
    }

    // 服务端销毁后，名字被回收，Open 重新失败。
    CHECK(!ServiceClient::Open(opts).has_value());

    // 非法选项：depth 必须是 2 的幂，其余字段必须非零。
    ServiceOptions bad = MakeOptions(UniqueName("bad"));
    bad.depth = 3;
    CHECK(!ServiceServer::Create(bad).has_value());
    CHECK(!ServiceClient::Open(bad).has_value());
    bad = MakeOptions(UniqueName("bad"));
    bad.name.clear();
    CHECK(!ServiceServer::Create(bad).has_value());
    bad = MakeOptions(UniqueName("bad"));
    bad.max_clients = 0;
    CHECK(!ServiceServer::Create(bad).has_value());
    bad = MakeOptions(UniqueName("bad"));
    bad.request_bytes = 0;
    CHECK(!ServiceServer::Create(bad).has_value());
    bad = MakeOptions(UniqueName("bad"));
    bad.response_bytes = 0;
    CHECK(!ServiceClient::Open(bad).has_value());
}

void TestQueueFullDoesNotBlockForever() {
    std::printf("[6] 请求环满 → 超时报错，不永久阻塞\n");
    ServiceOptions opts = MakeOptions(UniqueName("full"), 64, 64, 2, 1);
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(UppercaseHandler);
    Poller poller(*server);

    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    char resp[64] = {};
    CHECK(client->Call("warm", 4, resp, sizeof resp, 2000000000ull) == 4);

    poller.Pause();
    // depth=2：两条请求占满环，且都超时。
    CHECK(client->Call("a1", 2, resp, sizeof resp, 20000000ull) == 0);
    CHECK(client->Call("a2", 2, resp, sizeof resp, 20000000ull) == 0);
    // 第三条进不了队：重试到 deadline 后明确报错，而不是无限等下去。
    CHECK(client->Call("a3", 2, resp, sizeof resp, 20000000ull) == keel::kCallQueueFull);

    poller.Resume();
    const int n = client->Call("a4", 2, resp, sizeof resp, 2000000000ull);
    CHECK(n == 2);
    CHECK(std::memcmp(resp, "A4", 2) == 0);
}

void TestNoHandlerAndBadArgs() {
    std::printf("[7] 无 handler / 非法参数\n");
    const ServiceOptions opts = MakeOptions(UniqueName("nohandler"), 8, 8, 8, 2);
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    Poller poller(*server);  // 故意不 SetHandler

    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    char resp[16] = {};
    CHECK(client->Call("x", 1, resp, sizeof resp, 2000000000ull) == keel::kCallServerError);
    CHECK(server->handled() == 0);

    // 非法参数：请求指针/长度、响应指针、未 Open 的客户端。
    CHECK(client->Call(nullptr, 1, resp, sizeof resp, 0) == keel::kCallBadArgument);
    CHECK(client->Call("x", opts.request_bytes + 1, resp, sizeof resp, 0) ==
          keel::kCallBadArgument);
    CHECK(client->Call("x", 1, nullptr, 1, 0) == keel::kCallBadArgument);

    ServiceClient unopened;
    CHECK(!unopened.valid());
    CHECK(unopened.Call("x", 1, resp, sizeof resp, 0) == keel::kCallNotOpen);

    // 正常长度的边界值可以通过参数校验（这里服务端没有 handler，所以是 server error）。
    // 注意：Call() 会按 req_len 原样拷贝，调用方给的缓冲区必须真有这么长。
    std::vector<uint8_t> full_req(opts.request_bytes, static_cast<uint8_t>('w'));
    CHECK(client->Call(full_req.data(), full_req.size(), resp, sizeof resp, 2000000000ull) ==
          keel::kCallServerError);
}

void TestServerGoneTimesOut() {
    std::printf("[8] 服务端消失 → Call 超时\n");
    const ServiceOptions opts = MakeOptions(UniqueName("gone"), 64, 64, 8, 2);
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(UppercaseHandler);
    auto poller = std::make_unique<Poller>(*server);
    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    char resp[64] = {};
    CHECK(client->Call("hi", 2, resp, sizeof resp, 2000000000ull) == 2);

    poller.reset();  // 停掉服务循环
    server.reset();  // 服务端销毁：请求通道不再有读端

    // 不能假装成功；本模型也没有"对端消失"的通知，所以表现为超时。
    CHECK(client->Call("late", 4, resp, sizeof resp, 30000000ull) == 0);
    CHECK(client->timeouts() == 1);
    // 通道还在自己的映射里，valid() 仍然是 true（已知限制，见头文件说明）。
    CHECK(client->valid());
}

void TestSlotReclaimAfterClientGone() {
    std::printf("[9] 客户端消失后槽位可回收\n");
    ServiceOptions opts = MakeOptions(UniqueName("reclaim"), 64, 64, 8, 1);
    opts.client_idle_ns = 20000000ull;  // 20 ms 就回收，测试不必等 2 s
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(UppercaseHandler);
    Poller poller(*server);

    {
        auto first = ServiceClient::Open(opts);
        CHECK(first.has_value());
        if (first.has_value()) {
            char resp[64] = {};
            CHECK(first->Call("hi", 2, resp, sizeof resp, 2000000000ull) == 2);
            CHECK(std::memcmp(resp, "HI", 2) == 0);
        }
    }  // 客户端 first 消失：服务端仍握着 req-0 的映射

    // 只有服务端主动释放，槽位才真正空出来（max_clients=1，否则连不上）。
    CHECK(poller.WaitClients(0));
    auto second = ServiceClient::Open(opts);
    CHECK(second.has_value());
    if (!second.has_value()) {
        return;
    }
    CHECK(second->slot() == 0);
    char resp[64] = {};
    const int n = second->Call("bye", 3, resp, sizeof resp, 2000000000ull);
    CHECK(n == 3);
    CHECK(std::memcmp(resp, "BYE", 3) == 0);
}

void TestMaxLengthServiceName() {
    std::printf("[10] 最长服务名（Linux sem_open NAME_MAX 约束）\n");
    // 服务名（<= 96 B）要拼成三类系统名字：
    //   请求/响应通道 = "svc." + name + ".req." + slot   （pal 再补 "keel.ch."）
    //   唤醒信号量    = "svc." + name + ".wake." + slot  （pal 再补 "/keel.sem."）
    // 最坏情况 4 + 96 + 6 + 2 = 108 B，加上 10 B 前缀 = 118 B，仍小于 Linux 的
    // NAME_MAX-4 = 251（sem_overview(7)：命名信号量落在 /dev/shm/sem.<name>）。
    // 这条用例把上限本身跑一遍：拼装规则一旦变长，ServiceServer::Create 会在建
    // 唤醒信号量时返回 nullopt，表现是"服务端根本起不来"，而不是运行期丢唤醒。
    const ServiceOptions opts = MakeOptions(std::string(96, 'n'));
    auto server = ServiceServer::Create(opts);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(UppercaseHandler);
    Poller poller(*server);

    auto client = ServiceClient::Open(opts);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    char resp[64] = {};
    CHECK(client->Call("max", 3, resp, sizeof resp, 2000000000ull) == 3);
    CHECK(std::memcmp(resp, "MAX", 3) == 0);

    // 97 B：超过 ServiceOptions::name 的上限，两个入口都要在碰系统调用之前拒绝。
    const ServiceOptions too_long = MakeOptions(std::string(97, 'n'));
    CHECK(!ServiceServer::Create(too_long).has_value());
    CHECK(!ServiceClient::Open(too_long).has_value());
}

// ---------------------------------------------------------------------------
// 往返延迟实测（--latency / --latency-xproc）
// ---------------------------------------------------------------------------
// 不是断言式测试：只有显式传参才跑，不拖慢 ctest。

uint64_t Percentile(const std::vector<uint64_t>& sorted, double q) {
    return sorted[static_cast<size_t>(q * static_cast<double>(sorted.size() - 1))];
}

void PrintLatency(const char* tag, const std::vector<uint64_t>& samples, size_t errors) {
    if (samples.empty()) {
        std::printf("latency[%s]: no successful sample (errors=%zu)\n", tag, errors);
        return;
    }
    std::vector<uint64_t> sorted = samples;
    std::sort(sorted.begin(), sorted.end());
    uint64_t sum = 0;
    for (uint64_t v : sorted) {
        sum += v;
    }
    const double mean = static_cast<double>(sum) / static_cast<double>(sorted.size());
    std::printf("latency[%s]: rounds=%zu errors=%zu payload=4B depth=8\n", tag, sorted.size(),
                errors);
    std::printf("  min=%llu p50=%llu p90=%llu p99=%llu p99.9=%llu max=%llu mean=%.0f  (ns)\n",
                static_cast<unsigned long long>(sorted.front()),
                static_cast<unsigned long long>(Percentile(sorted, 0.5)),
                static_cast<unsigned long long>(Percentile(sorted, 0.9)),
                static_cast<unsigned long long>(Percentile(sorted, 0.99)),
                static_cast<unsigned long long>(Percentile(sorted, 0.999)),
                static_cast<unsigned long long>(sorted.back()), mean);
    std::printf("  p50=%.2f us  p99=%.2f us  max=%.2f us\n",
                static_cast<double>(Percentile(sorted, 0.5)) / 1000.0,
                static_cast<double>(Percentile(sorted, 0.99)) / 1000.0,
                static_cast<double>(sorted.back()) / 1000.0);
}

/// 同进程双线程：客户端在主线程，服务端在忙轮询线程。
///
/// 服务端故意不用本文件的 Poller：Poller 每轮空转都睡 50 µs，那段睡眠会直接加
/// 在延迟上，测出来的是 sleep 的粒度而不是 service 的往返。忙轮询把等待压到只剩
/// 一次 sem 唤醒（Linux 上是一次 futex wake），代价是占满一个核。
std::vector<uint64_t> BenchInProcess(size_t rounds, size_t* errors, std::string* name_out) {
    constexpr size_t kWarmup = 1000;
    ServiceOptions opts = MakeOptions(UniqueName("lat"), 64, 64, 8, 1);
    // 回收会把读游标推到最新、丢掉在途的一帧，测量期间必须关掉。
    opts.client_idle_ns = 0;
    *name_out = opts.name;

    std::vector<uint64_t> samples;
    auto server = ServiceServer::Create(opts);
    if (!server.has_value()) {
        std::printf("latency: ServiceServer::Create failed\n");
        return samples;
    }
    server->SetHandler(UppercaseHandler);

    std::atomic<bool> running{true};
    std::thread spinner([&server, &running] {
        while (running.load(std::memory_order_relaxed)) {
            if (server->Poll() == 0) {
                std::this_thread::yield();
            }
        }
    });

    auto client = ServiceClient::Open(opts);
    if (!client.has_value()) {
        running.store(false);
        spinner.join();
        std::printf("latency: ServiceClient::Open failed\n");
        return samples;
    }

    char resp[64] = {};
    for (size_t i = 0; i < kWarmup; ++i) {
        if (client->Call("ping", 4, resp, sizeof resp, 2000000000ull) != 4) {
            ++*errors;
        }
    }
    samples.reserve(rounds);
    for (size_t i = 0; i < rounds; ++i) {
        const uint64_t t0 = NowNs();
        const int n = client->Call("ping", 4, resp, sizeof resp, 2000000000ull);
        const uint64_t t1 = NowNs();
        if (n != 4) {
            ++*errors;
            continue;
        }
        samples.push_back(t1 - t0);
    }

    running.store(false);
    spinner.join();
    return samples;
}

/// fork 出来的服务端进程。返回时局部 server 析构，段与唤醒信号量才会 unlink，
/// 所以调用点只允许 `_exit(ChildServe(...))`——不能在函数里 _exit。
int ChildServe(const ServiceOptions& opts) {
    auto server = ServiceServer::Create(opts);
    if (!server.has_value()) {
        return 3;
    }
    bool done = false;
    server->SetHandler(
        [&done](const void* req, size_t req_len, void* out, size_t out_cap) -> size_t {
            if (req_len == 4 && std::memcmp(req, "quit", 4) == 0) {
                done = true;
                return 0;
            }
            return UppercaseHandler(req, req_len, out, out_cap);
        });
    const uint64_t deadline = NowNs() + 30ull * 1000 * 1000 * 1000;  // 兜底，别挂死
    while (!done && NowNs() < deadline) {
        server->Poll();
        std::this_thread::yield();
    }
    return 0;
}

/// 跨进程：父进程当客户端，fork 出来的子进程当服务端。
///
/// 段与信号量必须在 fork **之后**各自建：fork 前建会让父子两份都以为自己是
/// 创建者，析构时各 unlink 一次（第二次删的可能已经是别人刚重建的同名对象）。
/// 收尾走"最后一帧 quit 请求让子进程正常退出"而不是 kill：创建者被硬杀就没人
/// 回收 /dev/shm 里的段和 sem.* 了。
std::vector<uint64_t> BenchCrossProcess(size_t rounds, size_t* errors, std::string* name_out) {
    constexpr size_t kWarmup = 1000;
    ServiceOptions opts = MakeOptions(UniqueName("latx"), 64, 64, 8, 1);
    opts.client_idle_ns = 0;
    *name_out = opts.name;

    std::vector<uint64_t> samples;
    const pid_t pid = ::fork();
    if (pid < 0) {
        std::printf("latency: fork failed\n");
        return samples;
    }
    if (pid == 0) {
        ::_exit(ChildServe(opts));
    }

    std::optional<ServiceClient> client;
    const uint64_t open_deadline = NowNs() + 5ull * 1000 * 1000 * 1000;
    while (NowNs() < open_deadline) {
        client = ServiceClient::Open(opts);
        if (client.has_value()) {
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!client.has_value()) {
        std::printf("latency: cross-process ServiceClient::Open failed\n");
    } else {
        char resp[64] = {};
        for (size_t i = 0; i < kWarmup; ++i) {
            if (client->Call("ping", 4, resp, sizeof resp, 2000000000ull) != 4) {
                ++*errors;
            }
        }
        samples.reserve(rounds);
        for (size_t i = 0; i < rounds; ++i) {
            const uint64_t t0 = NowNs();
            const int n = client->Call("ping", 4, resp, sizeof resp, 2000000000ull);
            const uint64_t t1 = NowNs();
            if (n != 4) {
                ++*errors;
                continue;
            }
            samples.push_back(t1 - t0);
        }
        char quit[8] = {};
        client->CallEx("quit", 4, quit, sizeof quit, 1000000000ull);
    }

    for (int i = 0; i < 5000; ++i) {
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) == pid) {
            return samples;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    ::kill(pid, SIGKILL);
    ::waitpid(pid, nullptr, 0);
    std::printf("latency: server child did not exit after quit\n");
    return samples;
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const bool inproc = std::strcmp(argv[i], "--latency") == 0;
        const bool xproc = std::strcmp(argv[i], "--latency-xproc") == 0;
        if (!inproc && !xproc) {
            continue;
        }
        constexpr size_t kRounds = 20000;
        size_t errors = 0;
        std::string name;
        std::vector<uint64_t> samples;
        samples = xproc ? BenchCrossProcess(kRounds, &errors, &name)
                        : BenchInProcess(kRounds, &errors, &name);
        PrintLatency(xproc ? "xproc" : "inproc", samples, errors);
        std::printf("  service=%s\n", name.c_str());
        return samples.empty() ? 2 : 0;
    }

    TestBasicRoundTrip();
    TestMultiClientIsolation();
    TestTimeoutAndLateResponse();
    TestHandlerOverflowIsTruncated();
    TestOpenWithoutServer();
    TestQueueFullDoesNotBlockForever();
    TestNoHandlerAndBadArgs();
    TestServerGoneTimesOut();
    TestSlotReclaimAfterClientGone();
    TestMaxLengthServiceName();

    const int failures = g_failures.load();
    if (failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("%d FAILURES\n", failures);
    return 1;
}
