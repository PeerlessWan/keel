// service_graph_test.cc —— 服务调用进依赖图（同步边）的回归测试。
//
// 背景（docs/28-graph.md §3.4、docs/56-service-spec.md §4）：
//   `ctx.Call()` 在调用方的 Step 里**同步阻塞**到服务端应答。所以
//   `client --service--> server` 是一条比通道边更强的依赖：
//     - 方向是 **server -> client**（服务端必须先完成本拍的 Step）；
//     - 服务端相位必须**严格更早**，同相位（顺序只是声明下标的巧合）不算；
//     - 服务端周期必须整除调用方周期（否则有的拍服务端根本没跑）；
//     - 显式 timeout_ns 必须小于调用方自己的周期（一次超时吃掉整拍）。
//   在这条边接进图之前，"A 调 B 的服务、B 又通过通道依赖 A" 这种真实环在
//   `E_CYCLE` 里完全看不见——本文件第一部分（graph.h）与第二部分
//   （deploy::Validate）各钉一遍。
//
// 覆盖：
//   graph.h        A --service--> B 的相位 / 与 after 混排 / 环（含服务边与服务边
//                  互调）/ 自环 / 坏引用 / 跨进程拒绝 / 服务端更慢 / 超时超周期 /
//                  Runnable() 复核服务边方向 / BindServiceCalls 映射 / 确定性
//   deploy::Validate 服务边 + 通道边构成环 / 纯服务互调环 / 服务自环 / 同向不误报 /
//                  跨进程环仍报 / 诊断点明哪几步是服务边
//
// 两个容易读反的地方（断言按这两个口径写）：
//   1. 环路径按**依赖边方向**打印（"X -> Y" = X 必须先于 Y），起点取环里下标最小
//      的节点。服务调用 a 调 b 的依赖边是 b -> a，所以"a 调 b、b 调 c、c after a"
//      的三节点环输出 a -> c -> b -> a；a -> b -> c -> a 是同一批节点的反向遍历，
//      其中 a -> b 这条边并不存在。
//   2. 跨进程分两层：单进程 BuildSchedule 拒绝跨进程**服务调用**（两种
//      CrossProcessMode 都拒绝，E_GRAPH_CROSS_PROCESS），但它只看得见本进程子图，
//      跨进程 after 环不在它的视野里；deploy::Validate 看整张图，把跨进程服务边也
//      算进环检测。这两个用例（TestServiceCrossProcess / TestValidateCrossProcessCycle）
//      各钉一条。
//
// 退出码 0 表示全部通过。

#include "keel/deployment.h"
#include "keel/graph.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
using keel::deploy::Delivery;
using keel::deploy::Diagnostic;
using keel::deploy::GraphSpec;
using keel::deploy::ServiceSpec;

int g_checks = 0;
int g_failures = 0;
const char* g_case = "<未开始>";

void Fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::printf("[FAIL] %s:%d [%s] %s\n", file, line, g_case, what.c_str());
}

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        Fail(__FILE__, line, std::string("断言失败: ") + expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

constexpr uint64_t k1ms = 1000000ull;
constexpr uint64_t k10ms = 10ull * k1ms;
constexpr uint64_t k20ms = 20ull * k1ms;

// ---------------------------------------------------------------- graph.h 工具

keel::ServiceCallSpec Call(const char* service, const char* server, uint64_t timeout_ns = 0) {
    keel::ServiceCallSpec call;
    call.service = service;
    call.server = server;
    call.timeout_ns = timeout_ns;
    return call;
}

keel::NodeSpec Node(const char* name, uint64_t period_ns,
                    std::vector<keel::ServiceCallSpec> calls = {},
                    std::vector<const char*> after = {}, const char* process = nullptr) {
    keel::NodeSpec node;
    node.name = name;
    node.period_ns = period_ns;
    node.calls = std::move(calls);
    node.after = std::move(after);
    node.process = process;
    return node;
}

std::optional<keel::Schedule> BuildOk(const std::vector<keel::NodeSpec>& nodes, int line) {
    std::string error = "<未调用>";
    const auto schedule = keel::BuildSchedule(nodes, &error);
    ++g_checks;
    if (!schedule.has_value()) {
        Fail(__FILE__, line, std::string("期望构建成功，实际失败：") + error);
        return std::nullopt;
    }
    // "构建成功 ⇒ 可执行"：BuildSchedule 的产物必须过 Runnable()。
    std::string run_error;
    ++g_checks;
    if (!schedule->Runnable(&run_error)) {
        Fail(__FILE__, line, std::string("构建成功但 Runnable() 为假：") + run_error);
        return std::nullopt;
    }
    return schedule;
}

void ExpectError(const std::vector<keel::NodeSpec>& nodes, const char* code,
                 std::initializer_list<const char*> needles, int line) {
    std::string error = "<未调用>";
    const auto schedule = keel::BuildSchedule(nodes, &error);
    ++g_checks;
    if (schedule.has_value()) {
        Fail(__FILE__, line, std::string("期望 ") + code + " 失败，实际构建成功");
        return;
    }
    if (error.rfind(code, 0) != 0) {
        Fail(__FILE__, line, std::string("期望错误码 ") + code + "，实际：" + error);
        return;
    }
    for (const char* needle : needles) {
        if (!Contains(error, needle)) {
            Fail(__FILE__, line, std::string(code) + " 的信息缺少 \"" + needle + "\"：" + error);
            return;
        }
    }
    std::printf("  [error] %s\n", error.c_str());
}

// ---------------------------------------------------------------- 1. 相位

// 只有服务边、没有 after：A 调 B 的服务 -> B 在相位 0，A 在相位 1。
void TestServiceOnlyPhases() {
    std::printf("== 只有服务边 A --service--> B\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "b")}),
        Node("b", k10ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == 2);
    CHECK(schedule->depth[1] == 0);  // b（服务端）
    CHECK(schedule->depth[0] == 1);  // a（调用方）
    CHECK(schedule->order == (std::vector<size_t>{1, 0}));
    CHECK(schedule->service_edges.size() == 1);
    if (schedule->service_edges.size() == 1) {
        CHECK(schedule->service_edges[0].client == 0);
        CHECK(schedule->service_edges[0].server == 1);
    }
    CHECK(schedule->gates.empty());
    std::printf("%s\n", schedule->Describe().c_str());
    CHECK(Contains(schedule->Describe(), "service: node 0 a --> node 1 b"));
}

// 服务边与 after 混排：c -> b（通道）-> a（服务端 c 提供）。
void TestServiceWithAfter() {
    std::printf("== 服务边 + after 混排\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "c")}),
        Node("b", k10ms, {}, {"c"}),
        Node("c", k10ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->depth[2] == 0);  // c
    CHECK(schedule->depth[0] == 1);  // a 调 c
    CHECK(schedule->depth[1] == 1);  // b after c
    CHECK(schedule->phases[1].nodes == (std::vector<size_t>{0, 1}));
}

// 同一个服务端被两条服务引用：只算一条边，但诊断里两条服务的名字都要能出现。
void TestDuplicateServiceEdges() {
    std::printf("== 两条服务指向同一个服务端\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "b"), Call("status", "b")}),
        Node("b", k10ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->service_edges.size() == 1);
    CHECK(schedule->phases.size() == 2);
}

// ---------------------------------------------------------------- 2. 环

// A 调 B 的服务，同时 B 又在 A 之后（等价于 B --channel--> A）：同帧无解。
void TestServiceThenAfterCycle() {
    std::printf("== 环：A --service--> B + B after A\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "b")}),
        Node("b", k10ms, {}, {"a"}),
    };
    ExpectError(nodes, "E_GRAPH_CYCLE", {"a -> b -> a", "2 个节点", "--service-->"}, __LINE__);
}

// 互相调服务：谁先跑谁就把另一半饿死。
void TestServiceMutualCycle() {
    std::printf("== 环：A --service--> B + B --service--> A\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "b")}),
        Node("b", k10ms, {Call("status", "a")}),
    };
    ExpectError(nodes, "E_GRAPH_CYCLE", {"a -> b -> a", "2 个节点", "--service-->"}, __LINE__);
}

// 三元环：a 调 b、b 调 c、c after a。
void TestServiceThreeNodeCycle() {
    std::printf("== 环：a --service--> b --service--> c after a\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("s1", "b")}),
        Node("b", k10ms, {Call("s2", "c")}),
        Node("c", k10ms, {}, {"a"}),
    };
    // 依赖边：c after a -> a -> c；b 调 c 的服务 -> c -> b；a 调 b 的服务 -> b -> a。
    // 所以按依赖方向走出来的环是 a -> c -> b -> a（起点 a 是环里下标最小的节点）。
    ExpectError(nodes, "E_GRAPH_CYCLE", {"a -> c -> b -> a", "3 个节点", "--service-->"}, __LINE__);
}

// 自环：自己调自己的服务，与 after 自己一样永远等不到。
void TestServiceSelfLoop() {
    std::printf("== 自环：a --service--> a\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "a")}),
        Node("b", k10ms),
    };
    ExpectError(nodes, "E_GRAPH_CYCLE", {"a -> a", "自环", "同步调用自己的服务"}, __LINE__);
}

// ---------------------------------------------------------------- 3. 坏引用

void TestServiceBadReferences() {
    std::printf("== 服务引用不存在的节点 / 没写 server\n");
    ExpectError({Node("a", k10ms, {Call("pose", "ghost")})}, "E_GRAPH_UNKNOWN_DEP",
                {"a", "pose", "ghost"}, __LINE__);
    ExpectError({Node("a", k10ms, {Call("pose", nullptr)})}, "E_GRAPH_UNKNOWN_DEP",
                {"a", "没有写 server", "pose"}, __LINE__);
    ExpectError({Node("a", k10ms, {Call("pose", "")})}, "E_GRAPH_UNKNOWN_DEP", {"没有写 server"},
                __LINE__);
    // 空服务名合法：诊断用 server 名字代替，边照样建。
    std::printf("== 空服务名仍能建边\n");
    const auto schedule = BuildOk({Node("a", k10ms, {Call("", "b")}), Node("b", k10ms)}, __LINE__);
    if (schedule) {
        CHECK(schedule->service_edges.size() == 1);
    }
}

// ---------------------------------------------------------------- 4. 跨进程

void TestServiceCrossProcess() {
    std::printf("== 跨进程服务调用：两种模式都拒绝\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "b")}, {}, "ecu"),
        Node("b", k10ms, {}, {}, "soc"),
    };
    // 单进程入口（BuildSchedule 的两参重载）等价于 GraphOptions{}：所有节点都当
    // 本地节点，NodeSpec::process 根本不参与判断。要看到跨进程边必须显式给
    // GraphOptions::process。这里模拟"在 ecu 上加载整张图"：a 本地、b 远端。
    keel::GraphOptions rejected;
    rejected.process = "ecu";
    std::string error = "<未调用>";
    const auto schedule = keel::BuildSchedule(nodes, rejected, &error);
    ++g_checks;
    if (schedule.has_value()) {
        Fail(__FILE__, __LINE__, "期望 E_GRAPH_CROSS_PROCESS，实际构建成功");
    } else if (error.rfind("E_GRAPH_CROSS_PROCESS", 0) != 0) {
        Fail(__FILE__, __LINE__, std::string("期望 E_GRAPH_CROSS_PROCESS，实际：") + error);
    } else if (!Contains(error, "同步调用") || !Contains(error, "异步请求/响应")) {
        Fail(__FILE__, __LINE__, std::string("跨进程服务边的诊断不够具体：") + error);
    } else {
        std::printf("  [error] %s\n", error.c_str());
    }
    // kChannelGate 也不能放行：门控等的是"通道有新数据"，不是"这次调用的答复"。
    keel::GraphOptions gated;
    gated.process = "ecu";
    gated.cross_process = keel::CrossProcessMode::kChannelGate;
    std::string gated_error = "<未调用>";
    const auto gated_schedule = keel::BuildSchedule(nodes, gated, &gated_error);
    ++g_checks;
    if (gated_schedule.has_value()) {
        Fail(__FILE__, __LINE__, "kChannelGate 不该放行跨进程服务边");
    } else if (gated_error.rfind("E_GRAPH_CROSS_PROCESS", 0) != 0) {
        Fail(__FILE__, __LINE__, std::string("期望 E_GRAPH_CROSS_PROCESS，实际：") + gated_error);
    }
}

// ---------------------------------------------------------------- 5. 周期与超时

void TestServicePeriodRules() {
    std::printf("== 服务端比调用方慢 -> E_GRAPH_SERVICE_PERIOD\n");
    // 调用方 10 ms、服务端 20 ms：服务端每两拍才跑一次，另一拍调用必然等下一拍。
    ExpectError({Node("a", k10ms, {Call("pose", "b")}), Node("b", k20ms)}, "E_GRAPH_SERVICE_PERIOD",
                {"a", "b", "不是服务端周期的整数倍"}, __LINE__);

    std::printf("== 服务端更快是合法的\n");
    const auto fast = BuildOk({Node("a", k20ms, {Call("pose", "b")}), Node("b", k10ms)}, __LINE__);
    if (fast) {
        CHECK(fast->base_period_ns == k10ms);
        CHECK(fast->depth[1] == 0);
        CHECK(fast->depth[0] == 1);
    }

    std::printf("== 服务端给 30 ms、调用方 10 ms 不成整数倍：通用码先报\n");
    ExpectError({Node("a", k10ms, {Call("pose", "b")}), Node("b", 1000000000ull / 30ull)},
                "E_GRAPH_PERIOD_NOT_HARMONIC", {"a", "b"}, __LINE__);
}

void TestServiceTimeoutRule() {
    std::printf("== timeout_ns >= 调用方周期 -> E_GRAPH_SERVICE_TIMEOUT\n");
    ExpectError({Node("a", k10ms, {Call("pose", "b", k10ms)}), Node("b", k10ms)},
                "E_GRAPH_SERVICE_TIMEOUT", {"a", "pose", "不小于它自己的周期"}, __LINE__);
    ExpectError({Node("a", k10ms, {Call("pose", "b", k20ms)}), Node("b", k10ms)},
                "E_GRAPH_SERVICE_TIMEOUT", {"a", "timeout_ns=20000000"}, __LINE__);

    std::printf("== timeout_ns 小于周期 / 未声明都合法\n");
    const auto ok =
        BuildOk({Node("a", k10ms, {Call("pose", "b", k1ms)}), Node("b", k10ms)}, __LINE__);
    CHECK(ok.has_value());
    const auto undeclared =
        BuildOk({Node("a", k10ms, {Call("pose", "b", 0)}), Node("b", k10ms)}, __LINE__);
    CHECK(undeclared.has_value());
}

// ---------------------------------------------------------------- 6. Runnable

// 手搓一张把服务边方向排反的 Schedule：Runnable() 必须拒绝。
void TestRunnableChecksServiceDirection() {
    std::printf("== 手搓 Schedule：服务边方向排反\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {Call("pose", "b")}),
        Node("b", k10ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    // 只把服务边两端对调：depth / phases / order 仍然自洽，唯一被破坏的就是
    // "服务端相位严格更早"。先换 depth 会先撞上结构一致性检查，根本走不到方向检查。
    keel::Schedule tampered = *schedule;
    CHECK(tampered.service_edges.size() == 1);
    if (tampered.service_edges.size() == 1) {
        std::swap(tampered.service_edges[0].client, tampered.service_edges[0].server);
    }
    std::string error;
    CHECK(!tampered.Runnable(&error));
    CHECK(error.rfind("E_GRAPH_SCHEDULE_INCONSISTENT", 0) == 0);
    CHECK(Contains(error, "--service-->"));
    CHECK(Contains(error, "严格更早"));
    std::printf("  [runnable] %s\n", error.c_str());

    // 手搓一条指向不存在节点的服务边同样拒绝。
    keel::Schedule broken = *schedule;
    broken.service_edges.push_back(keel::Schedule::ServiceEdge{0, 99});
    std::string broken_error;
    CHECK(!broken.Runnable(&broken_error));
    CHECK(broken_error.rfind("E_GRAPH_SCHEDULE_INCONSISTENT", 0) == 0);
}

// ---------------------------------------------------------------- 7. 映射

// 部署层的"服务 -> (server, clients)"写法绑到 NodeSpec 上。
void TestBindServiceCalls() {
    std::printf("== BindServiceCalls：clients 展开成 calls\n");
    std::vector<keel::NodeSpec> nodes = {
        Node("planner", k10ms),
        Node("actuator", k10ms),
        Node("tracker", k10ms),
    };
    const std::vector<keel::ServiceRoute> routes = {
        {"pose", "tracker", {"planner", "actuator"}, k1ms},
    };
    std::string error = "<未调用>";
    CHECK(keel::BindServiceCalls(nodes, routes, &error));
    CHECK(error.empty());
    CHECK(nodes[0].calls.size() == 1);
    CHECK(nodes[1].calls.size() == 1);
    CHECK(nodes[2].calls.empty());
    if (nodes[0].calls.size() == 1) {
        CHECK(std::string(nodes[0].calls[0].service) == "pose");
        CHECK(std::string(nodes[0].calls[0].server) == "tracker");
        CHECK(nodes[0].calls[0].timeout_ns == k1ms);
    }
    const auto schedule = BuildOk(nodes, __LINE__);
    if (schedule) {
        CHECK(schedule->service_edges.size() == 2);
        CHECK(schedule->depth[2] == 0);  // tracker 是服务端
        CHECK(schedule->depth[0] == 1);
        CHECK(schedule->depth[1] == 1);
    }

    std::printf("== BindServiceCalls：名字找不到不静默跳过\n");
    std::vector<keel::NodeSpec> sparse = {Node("planner", k10ms)};
    const std::vector<keel::ServiceRoute> bad_server = {{"pose", "ghost", {"planner"}, 0}};
    error = "<未调用>";
    CHECK(!keel::BindServiceCalls(sparse, bad_server, &error));
    CHECK(error.rfind("E_GRAPH_UNKNOWN_DEP", 0) == 0);
    CHECK(Contains(error, "ghost"));

    const std::vector<keel::ServiceRoute> bad_client = {{"pose", "planner", {"ghost"}, 0}};
    error = "<未调用>";
    CHECK(!keel::BindServiceCalls(sparse, bad_client, &error));
    CHECK(error.rfind("E_GRAPH_UNKNOWN_DEP", 0) == 0);
    CHECK(Contains(error, "ghost"));

    const std::vector<keel::ServiceRoute> no_server = {{"pose", "", {"planner"}, 0}};
    error = "<未调用>";
    CHECK(!keel::BindServiceCalls(sparse, no_server, &error));
    CHECK(Contains(error, "没有声明的 server"));
}

// ---------------------------------------------------------------- 8. 确定性

void TestServiceDeterminism() {
    std::printf("== 确定性：同一份输入连跑三次逐字段相同\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("planner", k10ms, {Call("pose", "tracker")}),
        Node("actuator", k10ms, {Call("pose", "tracker"), Call("status", "planner")}),
        Node("tracker", k10ms),
    };
    const auto first = BuildOk(nodes, __LINE__);
    if (!first) {
        return;
    }
    const auto second = keel::BuildSchedule(nodes, nullptr);
    const auto third = keel::BuildSchedule(nodes, nullptr);
    CHECK(second.has_value() && third.has_value());
    if (!second || !third) {
        return;
    }
    CHECK(second->depth == first->depth);
    CHECK(second->order == first->order);
    CHECK(second->Describe() == first->Describe());
    CHECK(third->Describe() == first->Describe());
    // 服务边按 (client, server) 记录，顺序稳定。
    // 三条 calls：planner 调 tracker（pose）、actuator 调 tracker（pose）；
    // actuator 还调 planner 的 status，所以 planner 也是服务端，共三条边。
    CHECK(first->service_edges.size() == 3);
    if (first->service_edges.size() == 3) {
        CHECK(first->service_edges[0].client == 0);  // planner -> tracker（pose）
        CHECK(first->service_edges[0].server == 2);
        CHECK(first->service_edges[1].client == 1);  // actuator -> tracker（pose）
        CHECK(first->service_edges[1].server == 2);
        CHECK(first->service_edges[2].client == 1);  // actuator -> planner（status）
        CHECK(first->service_edges[2].server == 0);
    }
}

// ---------------------------------------------------------------- 9. deploy::Validate

ChannelSpec Channel(std::string name, size_t payload_bytes = 64, size_t history = 4,
                    size_t subscribers = 1) {
    ChannelSpec channel;
    channel.name = std::move(name);
    channel.payload_bytes = payload_bytes;
    channel.history = history;
    channel.delivery = Delivery::kQueue;
    channel.subscribers = subscribers;
    return channel;
}

ComponentSpec Component(std::string name, std::string process, std::vector<std::string> inputs,
                        std::vector<std::string> outputs, double period_ms = 10.0) {
    ComponentSpec component;
    component.name = std::move(name);
    component.process = std::move(process);
    component.inputs = std::move(inputs);
    component.outputs = std::move(outputs);
    component.period_ms = period_ms;
    component.wcet_us = 100.0;  // 单核利用率 1%，不触发 E_CPU_OVERRUN
    return component;
}

ServiceSpec Service(std::string name, std::string server, std::vector<std::string> clients,
                    size_t request_bytes = 32, size_t response_bytes = 32,
                    uint64_t timeout_ns = 1000000ull) {
    ServiceSpec service;
    service.name = std::move(name);
    service.server = std::move(server);
    service.clients = std::move(clients);
    service.request_bytes = request_bytes;
    service.response_bytes = response_bytes;
    service.max_clients = 2;
    service.timeout_ns = timeout_ns;
    return service;
}

GraphSpec MakeGraph(std::vector<ChannelSpec> channels, std::vector<ComponentSpec> components,
                    std::vector<ServiceSpec> services) {
    GraphSpec graph;
    graph.channels = std::move(channels);
    graph.components = std::move(components);
    graph.services = std::move(services);
    return graph;
}

// 断言 code 恰好出现一次、级别正确，且 message 含全部片段。
void ExpectCode(const std::vector<Diagnostic>& diagnostics, const char* code,
                Diagnostic::Level level, int line, std::initializer_list<const char*> needles) {
    ++g_checks;
    size_t matches = 0;
    const Diagnostic* found = nullptr;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code != code) {
            continue;
        }
        if (found == nullptr) {
            found = &diagnostic;
        }
        ++matches;
    }
    if (matches != 1 || found == nullptr) {
        Fail(__FILE__, line,
             std::string("期望 ") + code + " 恰好出现 1 次，实际 " + std::to_string(matches) +
                 " 次；实际诊断：\n" + keel::deploy::Format(diagnostics));
        return;
    }
    if (found->level != level) {
        Fail(__FILE__, line, std::string(code) + " 的 level 不符合期望");
    }
    for (const char* needle : needles) {
        if (!Contains(found->message, needle)) {
            Fail(__FILE__, line,
                 std::string(code) + " 的诊断缺少 \"" + needle + "\"：" + found->message);
        }
    }
    std::printf("  [diag] %s\n", found->message.c_str());
}

void ExpectNoError(const std::vector<Diagnostic>& diagnostics, int line) {
    ++g_checks;
    if (keel::deploy::HasError(diagnostics)) {
        Fail(__FILE__, line, "期望零 error，实际：\n" + keel::deploy::Format(diagnostics));
    }
}

// 服务边 + 通道边构成环。
//
// 边的方向容易写反：服务边是 **server -> client**（服务端先跑完），通道边是
// **publisher -> consumer**。所以"A 调 B 的服务（B -> A）+ B 消费 A 的通道
// （A -> B）"才是环：两条边的方向相反。夹具按这个写——A 的 outputs 里写 ab、
// B 的 inputs 里写 ab；反过来（A 订阅、B 发布）就是两条同向边，根本不是环。
void TestValidateMixedCycle() {
    std::printf("== Validate：服务边 + 通道边构成环\n");
    const GraphSpec graph = MakeGraph(
        {Channel("ab")}, {Component("A", "p", {}, {"ab"}), Component("B", "p", {"ab"}, {})},
        {Service("pose", "B", {"A"})});
    ExpectCode(keel::deploy::Validate(graph), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"A -> B -> A", "B --service--> A", "同步服务调用边"});

    // 同向则不是环：B 发布 ab、A 订阅（B -> A），A 调 B 的服务（B -> A）——两条边
    // 同向。这正是"下游查询上游"的合法形态（也是真机部署里唯一能成立的形态）。
    std::printf("== Validate：服务边与通道边同向 -> 不是环\n");
    const GraphSpec acyclic = MakeGraph(
        {Channel("ba")}, {Component("B", "p", {}, {"ba"}), Component("A", "p", {"ba"}, {})},
        {Service("pose", "B", {"A"})});
    ExpectNoError(keel::deploy::Validate(acyclic), __LINE__);
}

void TestValidateServiceCycles() {
    std::printf("== Validate：互相调服务\n");
    const GraphSpec mutual =
        MakeGraph({}, {Component("A", "p", {}, {}), Component("B", "p", {}, {})},
                  {Service("s1", "A", {"B"}), Service("s2", "B", {"A"})});
    ExpectCode(keel::deploy::Validate(mutual), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"A -> B -> A", "--service-->"});

    std::printf("== Validate：服务自环（server 自己也在 clients 里）\n");
    const GraphSpec self =
        MakeGraph({}, {Component("A", "p", {}, {})}, {Service("s1", "A", {"A"})});
    ExpectCode(keel::deploy::Validate(self), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"A -> A", "--service-->"});

    std::printf("== Validate：三角服务环\n");
    const GraphSpec triple = MakeGraph(
        {}, {Component("A", "p", {}, {}), Component("B", "p", {}, {}), Component("C", "p", {}, {})},
        {Service("s1", "A", {"B"}), Service("s2", "B", {"C"}), Service("s3", "C", {"A"})});
    ExpectCode(keel::deploy::Validate(triple), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"A -> B -> C -> A", "3 个节点", "同步服务调用边"});
}

// 跨进程的混合环：本层看整张图，仍然报（相位无法把两个进程排进同一拍）。
void TestValidateCrossProcessCycle() {
    std::printf("== Validate：跨进程混合环仍然报\n");
    const GraphSpec graph = MakeGraph(
        {Channel("ab")}, {Component("A", "p1", {}, {"ab"}), Component("B", "p2", {"ab"}, {})},
        {Service("pose", "B", {"A"})});
    ExpectCode(keel::deploy::Validate(graph), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"A -> B -> A", "--service-->"});
}

// 服务声明本身坏掉时（无 server / 未知 client）不该再多报一条 E_CYCLE：
// 根因已经报过，重复报只会让人以为有两个问题。
void TestValidateCrossProcessSyncRpc() {
    std::printf("== Validate：同机跨进程同步 RPC 拒绝\n");
    const GraphSpec cross = MakeGraph(
        {}, {Component("A", "p1", {}, {}), Component("B", "p2", {}, {})},
        {Service("pose", "B", {"A"})});
    ExpectCode(keel::deploy::Validate(cross), "E_GRAPH_CROSS_PROCESS", Diagnostic::Level::kError,
               __LINE__, {"pose", "A", "B", "异步请求/响应"});

    const GraphSpec local = MakeGraph(
        {}, {Component("A", "p", {}, {}), Component("B", "p", {}, {})},
        {Service("pose", "B", {"A"})});
    ExpectNoError(keel::deploy::Validate(local), __LINE__);

    const GraphSpec async_channel = MakeGraph(
        {Channel("pose_req")},
        {Component("A", "p1", {}, {"pose_req"}), Component("B", "p2", {"pose_req"}, {})},
        {});
    ExpectNoError(keel::deploy::Validate(async_channel), __LINE__);
    for (const Diagnostic& diagnostic : keel::deploy::Validate(async_channel)) {
        ++g_checks;
        if (diagnostic.code == "E_GRAPH_CROSS_PROCESS") {
            Fail(__FILE__, __LINE__, "跨进程异步通道不该报 E_GRAPH_CROSS_PROCESS");
            break;
        }
    }
}

void TestValidateCycleNotDuplicatedOnBadService() {
    std::printf("== Validate：服务声明本身坏掉时不多报 E_CYCLE\n");
    const GraphSpec no_server = MakeGraph(
        {Channel("ab")}, {Component("A", "p", {"ab"}, {}), Component("B", "p", {}, {"ab"})},
        {Service("pose", "", {"A"})});
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(no_server);
    ExpectCode(diagnostics, "E_SERVICE_NO_SERVER", Diagnostic::Level::kError, __LINE__, {"pose"});
    for (const Diagnostic& diagnostic : diagnostics) {
        ++g_checks;
        if (diagnostic.code == "E_CYCLE") {
            Fail(__FILE__, __LINE__, "无 server 的服务不该建出一条凭空的服务边");
            break;
        }
    }

    const GraphSpec unknown_client = MakeGraph(
        {Channel("ab")}, {Component("A", "p", {"ab"}, {}), Component("B", "p", {}, {"ab"})},
        {Service("pose", "B", {"ghost"})});
    const std::vector<Diagnostic> diagnostics2 = keel::deploy::Validate(unknown_client);
    ExpectCode(diagnostics2, "E_SERVICE_UNKNOWN_CLIENT", Diagnostic::Level::kError, __LINE__,
               {"ghost"});
}

}  // namespace

int main() {
    struct CaseEntry {
        const char* name;
        void (*run)();
    };
    const CaseEntry cases[] = {
        {"只有服务边", TestServiceOnlyPhases},
        {"服务边 + after", TestServiceWithAfter},
        {"重复服务边", TestDuplicateServiceEdges},
        {"服务边成环", TestServiceThenAfterCycle},
        {"互调服务", TestServiceMutualCycle},
        {"三元服务环", TestServiceThreeNodeCycle},
        {"服务自环", TestServiceSelfLoop},
        {"坏引用", TestServiceBadReferences},
        {"跨进程服务边", TestServiceCrossProcess},
        {"服务端更慢", TestServicePeriodRules},
        {"超时超周期", TestServiceTimeoutRule},
        {"Runnable 复核服务边", TestRunnableChecksServiceDirection},
        {"BindServiceCalls", TestBindServiceCalls},
        {"确定性", TestServiceDeterminism},
        {"Validate 混合环", TestValidateMixedCycle},
        {"Validate 服务环", TestValidateServiceCycles},
        {"Validate 跨进程环", TestValidateCrossProcessCycle},
        {"Validate 坏服务不多报", TestValidateCycleNotDuplicatedOnBadService},
        {"Validate 跨进程同步 RPC", TestValidateCrossProcessSyncRpc},
    };
    for (const CaseEntry& entry : cases) {
        g_case = entry.name;
        entry.run();
    }

    if (g_failures != 0) {
        std::printf("%s 项检查中有 %s 项失败\n", std::to_string(g_checks).c_str(),
                    std::to_string(g_failures).c_str());
        return 1;
    }
    std::printf("全部 %s 项检查通过\n", std::to_string(g_checks).c_str());
    return 0;
}
