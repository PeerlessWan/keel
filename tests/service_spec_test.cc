// service_spec_test.cc —— 部署层服务声明（deploy::ServiceSpec）的回归测试。
//
// 覆盖三件事：
//
//   1. **服务段进预算，且手算可核对**。一条服务占 2 × max_clients 条段（每个客户端
//      槽位一对 req/resp），段字节数按数据面的真实布局展开：
//
//          段 = 头页(4096) + 读者页(1 × 4096) + 槽位标记(depth × 64)
//               + depth × (32 B 头 + 载荷)，按 64 B 向上取整
//
//      depth 是服务模块的固定值 8（ServiceOptions::depth 的默认值），头 32 B 是
//      ReqHeader/RespHeader。断言里的每个数都写成这种展开式的结果，而不是"调一次
//      同一个函数再把结果抄一遍"——后者只能证明函数被调用了，证明不了算得对。
//
//   2. 七个服务码各触发一次，并断言诊断里带具体服务名 / 组件名 / 数字：
//        E_SERVICE_NO_SERVER / E_SERVICE_DUPLICATE / E_SERVICE_ZERO_SIZE /
//        E_SERVICE_TOO_MANY_CLIENTS / E_SERVICE_UNKNOWN_CLIENT /
//        E_SERVICE_NAME_COLLIDES_CHANNEL / W_SERVICE_TIMEOUT_DEFAULT
//
//   3. 服务名与通道名的撞名判定：服务通道与普通通道共用同一个 /dev/shm 段命名空间，
//      而 PAL 会把 '/' 改写成 '.'，所以 "svc/pose/req/0" 与 "svc.pose.req.0" 落到
//      同一个段 "/keel.ch.svc.pose.req.0"（src/pal/shm_posix.cc 的 Sanitize）。
//
// 另外用 static_assert 与"行为探针"把 deployment.h 复制的服务模块常量钉在
// service.h 上：任何一边改了而另一边没跟上，这里编译/断言失败，而不是"悄悄算错预算"。
//
// 用法：
//   service_spec_test            —— 跑全部用例，退出码 0 表示通过
//   service_spec_test --dump     —— 打印每个用例图的真实诊断文本（docs/56 引用的
//                                   就是这份输出；改文案时先看这里再改文档）
//
// 退出码 0 表示全部通过。

#include "keel/budget.h"
#include "keel/deployment.h"
#include "keel/dp/ring.h"  // 段布局常量：预算手算要用同一套公式核对
#include "keel/service.h"  // 服务模块的硬上限与派生通道名：static_assert 钉住

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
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

// ---------------------------------------------------------------- 常量对齐
//
// deployment.h 不 include service.h（它要能在只有 dp::Ring 布局函数的环境里跑，
// 见该文件头），所以把服务模块的硬上限复制了一份。这里每一项都钉住：
//   - 三个 constexpr 直接 static_assert；
//   - 名字上限（service.h 的 ValidOptions 里写死的 96）没有具名常量，改用"行为探针"
//     ——用 kMaxServiceNameBytes 长的名字配 ValidOptions 必须恰好通过，多 1 B 必须被拒。

static_assert(keel::deploy::kServiceHeaderBytes == sizeof(keel::service_detail::ReqHeader),
              "kServiceHeaderBytes 必须等于服务模块的 ReqHeader 尺寸");
static_assert(keel::deploy::kServiceHeaderBytes == sizeof(keel::service_detail::RespHeader),
              "kServiceHeaderBytes 必须等于服务模块的 RespHeader 尺寸");
static_assert(keel::deploy::kMaxServiceClients == keel::service_detail::kMaxClients,
              "kMaxServiceClients 必须等于 service_detail::kMaxClients");
static_assert(keel::deploy::kMaxServicePayloadBytes == keel::service_detail::kMaxPayloadBytes,
              "kMaxServicePayloadBytes 必须等于 service_detail::kMaxPayloadBytes");

int g_checks = 0;
int g_failures = 0;

void Fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::printf("[FAIL] %s:%d %s\n", file, line, what.c_str());
}

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        Fail(__FILE__, line, std::string("断言失败: ") + expression);
    }
}

/// 数值断言。两边都收 uint64_t（size_t 传进来会隐式加宽），避免 -Wsign-compare。
void CheckEq(uint64_t actual, uint64_t expected, const char* what, int line) {
    ++g_checks;
    if (actual != expected) {
        Fail(__FILE__, line,
             std::string(what) + "：期望 " + std::to_string(expected) + "，实际 " +
                 std::to_string(actual));
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_EQ(actual, expected) CheckEq((actual), (expected), #actual " == " #expected, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------- 造图小工具

ChannelSpec Channel(std::string name, size_t payload_bytes = 64, size_t history = 4,
                    Delivery delivery = Delivery::kQueue, size_t subscribers = 1) {
    ChannelSpec channel;
    channel.name = std::move(name);
    channel.payload_bytes = payload_bytes;
    channel.history = history;
    channel.delivery = delivery;
    channel.subscribers = subscribers;
    return channel;
}

ComponentSpec Component(std::string name, std::string process, std::vector<std::string> inputs,
                        std::vector<std::string> outputs) {
    ComponentSpec component;
    component.name = std::move(name);
    component.process = std::move(process);
    component.inputs = std::move(inputs);
    component.outputs = std::move(outputs);
    return component;
}

ServiceSpec Service(std::string name, std::string server, std::vector<std::string> clients,
                    size_t request_bytes = 64, size_t response_bytes = 32, size_t max_clients = 2,
                    uint64_t timeout_ns = 1000000ull) {
    ServiceSpec service;
    service.name = std::move(name);
    service.server = std::move(server);
    service.clients = std::move(clients);
    service.request_bytes = request_bytes;
    service.response_bytes = response_bytes;
    service.max_clients = max_clients;
    service.timeout_ns = timeout_ns;
    return service;
}

// ---------------------------------------------------------------- 图夹具
//
// 每个错误码一个夹具，全部从 BaseGraph() 只改一处得来——这样"多出来的那条诊断"
// 一定是被改的那一处造成的，不是夹具本身的噪声。`--dump` 也复用这一批夹具，
// 保证 docs/56 引用的输出与测试断言的是同一张图。

/// 三级管线（4 个组件、2 个进程）+ 2 条服务。本身只有一条警告
/// （status 的 timeout_ns=0），是"合法图"的基线。
///
///   通道（payload / history）：scan 256/4、track 128/4、cmd 32/4
///   服务：pose（tracker 提供，planner+actuator 调用，64/32 B，2 个槽位，1 ms）
///         status（tracker 提供，planner 调用，128/16 B，1 个槽位，超时不声明）
///
/// 两条服务的服务端都在**数据流上游**（tracker 在 planner 之前、planner 在
/// actuator 之前）。这不是随意的：服务边是 `server -> client`（`ctx.Call()` 同步
/// 阻塞，服务端必须先跑完），所以"上游提供一个服务、下游调用它"才不会和通道边
/// 构成环。原先 status 写成 actuator 提供、planner 调用（下游提供、上游调用）时，
/// 它与 planner --cmd--> actuator 正好反向，是一张**真实的同拍环**——在服务边接进
/// `E_CYCLE` 之前没人发现（见 docs/56-service-spec.md §4）。夹具因此改成"谁在下游
/// 谁调用"。
GraphSpec BaseGraph() {
    GraphSpec graph;
    graph.channels = {Channel("scan", 256, 4, Delivery::kQueue),
                      Channel("track", 128, 4, Delivery::kQueue),
                      Channel("cmd", 32, 4, Delivery::kQueue)};
    graph.components = {
        Component("lidar", "ecu", {}, {"scan"}), Component("tracker", "ecu", {"scan"}, {"track"}),
        Component("planner", "soc", {"track"}, {"cmd"}), Component("actuator", "soc", {"cmd"}, {})};
    graph.services = {Service("pose", "tracker", {"planner", "actuator"}, 64, 32, 2, 1000000ull),
                      Service("status", "tracker", {"planner"}, 128, 16, 1, 0)};
    return graph;
}

GraphSpec GraphNoServer() {
    GraphSpec graph = BaseGraph();
    graph.services[0].server.clear();
    return graph;
}

GraphSpec GraphUnknownServer() {
    GraphSpec graph = BaseGraph();
    graph.services[0].server = "trackr";
    return graph;
}

GraphSpec GraphDuplicateService() {
    GraphSpec graph = BaseGraph();
    graph.services.push_back(Service("pose", "tracker", {"planner"}, 64, 32, 1));
    return graph;
}

GraphSpec GraphDuplicateNormalized() {
    GraphSpec graph;
    graph.components = {Component("srv", "p", {}, {}), Component("cli", "p", {}, {})};
    graph.services = {Service("pose/imu", "srv", {"cli"}, 64, 32, 1),
                      Service("pose.imu", "srv", {"cli"}, 64, 32, 1)};
    return graph;
}

GraphSpec GraphZeroRequest() {
    GraphSpec graph = BaseGraph();
    graph.services[0].request_bytes = 0;
    return graph;
}

GraphSpec GraphZeroResponse() {
    GraphSpec graph = BaseGraph();
    graph.services[0].response_bytes = 0;
    return graph;
}

GraphSpec GraphTooManyClients() {
    GraphSpec graph = BaseGraph();
    graph.services[0].clients = {"planner", "actuator", "lidar"};
    return graph;
}

GraphSpec GraphUnknownClient() {
    GraphSpec graph = BaseGraph();
    graph.services[0].clients = {"planner", "planer"};
    return graph;
}

GraphSpec GraphCollidesChannel() {
    GraphSpec graph = BaseGraph();
    graph.channels.push_back(Channel("svc.pose.req.1", 64, 4, Delivery::kQueue));
    graph.components.push_back(Component("spare", "ecu", {}, {"svc.pose.req.1"}));
    return graph;
}

/// 只有一条服务、没有任何通道：池子正好 24576 + 24576 = 49152 B。
GraphSpec GraphPoolServiceOnly() {
    GraphSpec graph;
    graph.components = {Component("srv", "p", {}, {}), Component("cli", "p", {}, {})};
    graph.services = {Service("cfg", "srv", {"cli"}, 64, 32, 1)};
    graph.process_pool_bytes["p"] = 49151;
    return graph;
}

/// 同上，但服务端与客户端分属两个进程（验证段的归属口径）。
GraphSpec GraphPoolSplit() {
    GraphSpec graph;
    graph.components = {Component("srv", "p", {}, {}), Component("cli", "q", {}, {})};
    graph.services = {Service("cfg", "srv", {"cli"}, 64, 32, 1)};
    graph.process_pool_bytes["p"] = 24575;  // 响应段 24576
    graph.process_pool_bytes["q"] = 24575;  // 请求段 24576
    return graph;
}

// ---------------------------------------------------------------- 诊断断言

/// 断言 code 恰好出现一次、级别正确，且 message 含全部指定片段。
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
}

void ExpectNoError(const std::vector<Diagnostic>& diagnostics, int line) {
    ++g_checks;
    if (keel::deploy::HasError(diagnostics)) {
        Fail(__FILE__, line, "期望没有 error 级诊断，实际：\n" + keel::deploy::Format(diagnostics));
    }
}

size_t CountCode(const std::vector<Diagnostic>& diagnostics, const char* code) {
    size_t count = 0;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code) {
            ++count;
        }
    }
    return count;
}

// ---------------------------------------------------------------- 1. 常量对齐

void TestConstantsMatchServiceModule() {
    // ServiceOptions 的默认值不能用 constexpr 取（C++17 的 std::string 不是字面量
    // 类型），只能在运行期对一次。
    const keel::ServiceOptions defaults;
    CHECK_EQ(defaults.depth, keel::deploy::kServiceChannelDepth);
    CHECK_EQ(defaults.request_bytes, size_t{64});
    CHECK_EQ(defaults.response_bytes, size_t{64});
    CHECK_EQ(defaults.max_clients, size_t{4});  // 服务模块默认 4；ServiceSpec 默认 1（见下）

    // 名字上限：长度恰好等于 kMaxServiceNameBytes 时服务模块接受，多 1 B 拒绝。
    keel::ServiceOptions opts;
    opts.request_bytes = 64;
    opts.response_bytes = 32;
    opts.max_clients = 1;
    opts.name = std::string(keel::deploy::kMaxServiceNameBytes, 'n');
    CHECK(keel::service_detail::ValidOptions(opts));
    opts.name.push_back('n');
    CHECK(!keel::service_detail::ValidOptions(opts));

    // max_clients 上限与载荷上限同样用行为探针钉住。
    opts.name = "probe";
    opts.max_clients = keel::deploy::kMaxServiceClients;
    CHECK(keel::service_detail::ValidOptions(opts));
    opts.max_clients = keel::deploy::kMaxServiceClients + 1;
    CHECK(!keel::service_detail::ValidOptions(opts));
    opts.max_clients = 1;
    opts.request_bytes = keel::deploy::kMaxServicePayloadBytes;
    CHECK(keel::service_detail::ValidOptions(opts));
    opts.request_bytes = keel::deploy::kMaxServicePayloadBytes + 1;
    CHECK(!keel::service_detail::ValidOptions(opts));

    // 派生通道名逐字一致：deployment.h 的 ServiceChannelName 与服务模块的
    // ReqChannel/RespChannel::name 必须是同一个字符串（预算按名字算段）。
    keel::ServiceOptions named;
    named.name = "pose";
    named.request_bytes = 64;
    named.response_bytes = 32;
    named.max_clients = 4;
    const ServiceSpec spec = Service("pose", "srv", {}, 64, 32, 4);
    for (size_t slot = 0; slot < 3; ++slot) {
        const auto req = keel::service_detail::ReqChannel(named, slot);
        const auto resp = keel::service_detail::RespChannel(named, slot);
        CHECK(req.name == keel::deploy::ServiceChannelName("pose", "req", slot));
        CHECK(resp.name == keel::deploy::ServiceChannelName("pose", "resp", slot));
        // 槽位布局：32 B 头 + 载荷；depth 固定；单读者（服务端/客户端各一个）。
        CHECK_EQ(req.payload_bytes, keel::deploy::kServiceHeaderBytes + size_t{64});
        CHECK_EQ(resp.payload_bytes, keel::deploy::kServiceHeaderBytes + size_t{32});
        CHECK_EQ(req.depth, keel::deploy::kServiceChannelDepth);
        CHECK_EQ(resp.depth, keel::deploy::kServiceChannelDepth);
        CHECK_EQ(req.max_subscribers, size_t{1});
        CHECK_EQ(resp.max_subscribers, size_t{1});
        CHECK(req.delivery == keel::Delivery::kQueue);    // 请求：按序、不覆盖未读
        CHECK(resp.delivery == keel::Delivery::kLatest);  // 响应：写者永不阻塞
        // 服务模块实际建出来的名字，必须被 deployment.h 认成同一条服务通道。
        const keel::deploy::ServiceChannelMatch req_match =
            keel::deploy::MatchServiceChannel(req.name, spec);
        CHECK(req_match.matched);
        CHECK_EQ(req_match.slot, slot);
        CHECK(std::string(req_match.kind) == "req");
        const keel::deploy::ServiceChannelMatch resp_match =
            keel::deploy::MatchServiceChannel(resp.name, spec);
        CHECK(resp_match.matched);
        CHECK_EQ(resp_match.slot, slot);
        CHECK(std::string(resp_match.kind) == "resp");
    }
}

// ---------------------------------------------------------------- 2. 合法两服务图

void TestValidTwoServices() {
    const GraphSpec graph = BaseGraph();
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);

    // 只有 status 的 timeout_ns=0 警告，没有 error。
    CHECK_EQ(diagnostics.size(), size_t{1});
    ExpectNoError(diagnostics, __LINE__);
    ExpectCode(diagnostics, "W_SERVICE_TIMEOUT_DEFAULT", Diagnostic::Level::kWarning, __LINE__,
               {"status", "timeout_ns=0", "显式"});

    // ---- 预算：手算 ----
    //
    // 通道段（depth = RoundUpPow2(history) = 4，1 个应用读者 + 2 个调试读者）：
    //   读者页、标记、载荷按 4096 对齐后，这三条小载荷通道都是 24576 B。
    //   小计 73728
    const uint64_t kScanBytes = 24576;
    const uint64_t kTrackBytes = 24576;
    const uint64_t kCmdBytes = 24576;
    const uint64_t kChannelBytes = 73728;

    // 服务段（depth = 8，1 个应用读者 + 2 个调试读者）：页对齐后同样是 24576。
    const uint64_t kPoseReqBytes = 24576;
    const uint64_t kPoseRespBytes = 24576;
    const uint64_t kStatusReqBytes = 24576;
    const uint64_t kStatusRespBytes = 24576;

    // 每条服务：2 × max_clients 条段（每个槽位一对 req/resp）。
    //   pose   2 × (24576 + 24576) = 98304，4 条段
    //   status 1 × (24576 + 24576) = 49152，2 条段
    const uint64_t kPoseBytes = 98304;
    const uint64_t kStatusBytes = 49152;

    // deployment.h 的段字节函数必须与上面的展开式一致（预算与校验共用它）。
    CHECK_EQ(keel::deploy::ServiceChannelSegmentBytes(64), kPoseReqBytes);
    CHECK_EQ(keel::deploy::ServiceChannelSegmentBytes(32), kPoseRespBytes);
    CHECK_EQ(keel::deploy::ServiceChannelSegmentBytes(128), kStatusReqBytes);
    CHECK_EQ(keel::deploy::ServiceChannelSegmentBytes(16), kStatusRespBytes);
    // 载荷 0 的段仍按页对齐到 24576（证明头算在槽位里，但段长被页对齐抬平）
    CHECK_EQ(keel::deploy::ServiceChannelSegmentBytes(0), uint64_t{24576});

    const keel::ResourceBudget budget = keel::Compute(graph);
    CHECK_EQ(budget.channels.size(), size_t{3});
    CHECK_EQ(budget.services.size(), size_t{2});
    if (budget.channels.size() == 3) {
        CHECK(budget.channels[0].name == "scan");
        CHECK_EQ(budget.channels[0].segment_bytes, kScanBytes);
        CHECK(budget.channels[1].name == "track");
        CHECK_EQ(budget.channels[1].segment_bytes, kTrackBytes);
        CHECK(budget.channels[2].name == "cmd");
        CHECK_EQ(budget.channels[2].segment_bytes, kCmdBytes);
    }
    if (budget.services.size() == 2) {
        CHECK(budget.services[0].name == "pose");
        CHECK_EQ(budget.services[0].request_segment_bytes, kPoseReqBytes);
        CHECK_EQ(budget.services[0].response_segment_bytes, kPoseRespBytes);
        CHECK_EQ(budget.services[0].segment_bytes, kPoseBytes);
        CHECK_EQ(budget.services[0].segments, size_t{4});  // 2 × max_clients=2

        CHECK(budget.services[1].name == "status");
        CHECK_EQ(budget.services[1].request_segment_bytes, kStatusReqBytes);
        CHECK_EQ(budget.services[1].response_segment_bytes, kStatusRespBytes);
        CHECK_EQ(budget.services[1].segment_bytes, kStatusBytes);
        CHECK_EQ(budget.services[1].segments, size_t{2});  // 2 × max_clients=1
    }

    // 总计 = 73728（通道）+ 98304 + 49152（服务）= 221184
    CHECK_EQ(budget.total_segment_bytes, kChannelBytes + kPoseBytes + kStatusBytes);
    // 载荷 = 4×256 + 4×128 + 4×32 = 1664
    //      + pose (2×8×96 + 2×8×64 = 2560) + status (8×160 + 8×48 = 1664) = 5888
    CHECK_EQ(budget.total_payload_bytes, uint64_t{5888});

    // 预算门：恰好等于总量通过，少 1 B 就报 memory。
    CHECK(keel::Check(budget, budget.total_segment_bytes).empty());
    const std::vector<keel::BudgetViolation> violations =
        keel::Check(budget, budget.total_segment_bytes - 1);
    CHECK_EQ(violations.size(), size_t{1});
    if (!violations.empty()) {
        CHECK(violations[0].what == "memory");
        // 服务段真的在 total 里：超限说明里要点出服务占用。
        CHECK(Contains(violations[0].detail, "服务"));
        CHECK(Contains(violations[0].detail, std::to_string(kPoseBytes + kStatusBytes)));
    }

    // 两个进程的 CPU 都远低于 90%：ecu 0.1+0.1、soc 0.1+0.1（默认 1000 us / 10 ms）。
    CHECK(keel::Check(budget, 0, 0.9).empty());
}

// ---------------------------------------------------------------- 3. 七个错误码

void TestNoServer() {
    // (a) 没声明 server
    ExpectCode(keel::deploy::Validate(GraphNoServer()), "E_SERVICE_NO_SERVER",
               Diagnostic::Level::kError, __LINE__, {"pose", "server", "Context::Build"});

    // (b) server 引用了不存在的组件：诊断必须同时给出坏名字与可用组件
    ExpectCode(keel::deploy::Validate(GraphUnknownServer()), "E_SERVICE_NO_SERVER",
               Diagnostic::Level::kError, __LINE__, {"pose", "trackr", "lidar", "tracker"});
}

void TestDuplicateService() {
    // (a) 同一服务名声明两次
    ExpectCode(keel::deploy::Validate(GraphDuplicateService()), "E_SERVICE_DUPLICATE",
               Diagnostic::Level::kError, __LINE__, {"pose", "重名"});

    // (b) 规范化后同名：'/' 会被 PAL 改写成 '.'，两者派生出的段完全相同
    ExpectCode(keel::deploy::Validate(GraphDuplicateNormalized()), "E_SERVICE_DUPLICATE",
               Diagnostic::Level::kError, __LINE__,
               {"pose.imu", "pose/imu", "规范化后都是", "派生出的段名完全一样"});
}

void TestZeroSize() {
    // (a) request_bytes = 0
    ExpectCode(keel::deploy::Validate(GraphZeroRequest()), "E_SERVICE_ZERO_SIZE",
               Diagnostic::Level::kError, __LINE__, {"pose", "request_bytes=0"});

    // (b) response_bytes = 0
    ExpectCode(keel::deploy::Validate(GraphZeroResponse()), "E_SERVICE_ZERO_SIZE",
               Diagnostic::Level::kError, __LINE__, {"pose", "response_bytes=0"});
}

void TestTooManyClients() {
    // 3 个客户端但只有 2 对槽位：第 3 个 ServiceClient::Open 必然拿到 nullopt。
    ExpectCode(keel::deploy::Validate(GraphTooManyClients()), "E_SERVICE_TOO_MANY_CLIENTS",
               Diagnostic::Level::kError, __LINE__,
               {"pose", "3 个客户端", "max_clients=2", "planner", "lidar", "nullopt"});

    // 重复列同一个组件只占一个槽位（按去重后的个数判），不该误报。
    GraphSpec dedup = BaseGraph();
    dedup.services[1].clients = {"planner", "planner"};
    dedup.services[1].max_clients = 1;
    ExpectNoError(keel::deploy::Validate(dedup), __LINE__);

    // 声明的客户端少于槽位是合法的：多出来的槽位留给运行期才出现的客户端。
    GraphSpec spare = BaseGraph();
    spare.services[1].max_clients = 4;
    ExpectNoError(keel::deploy::Validate(spare), __LINE__);
}

void TestUnknownClient() {
    // (a) 引用了不存在的组件
    ExpectCode(keel::deploy::Validate(GraphUnknownClient()), "E_SERVICE_UNKNOWN_CLIENT",
               Diagnostic::Level::kError, __LINE__, {"pose", "planer", "planner"});

    // (b) 空组件名：同样找不到组件，但原因是"没写"而不是"拼错"，单独一句诊断
    GraphSpec empty = BaseGraph();
    empty.services[0].clients = {"planner", ""};
    ExpectCode(keel::deploy::Validate(empty), "E_SERVICE_UNKNOWN_CLIENT", Diagnostic::Level::kError,
               __LINE__, {"pose", "空组件名"});
}

void TestNameCollidesChannel() {
    // (a) 通道名正好等于服务派生出的 req 通道名：两者是同一个共享内存段，两个 Create
    //     里必有一个失败（O_EXCL）。
    ExpectCode(keel::deploy::Validate(GraphCollidesChannel()), "E_SERVICE_NAME_COLLIDES_CHANNEL",
               Diagnostic::Level::kError, __LINE__,
               {"svc.pose.req.1", "pose", "第 1 号", "请求", "keel.ch.svc.pose.req.1"});

    // (b) 写法不同、规范化后同名：PAL 把 '/' 改写成 '.'，段名一样。
    GraphSpec slashes = BaseGraph();
    slashes.channels.push_back(Channel("svc/pose/resp/0", 64, 4, Delivery::kQueue));
    slashes.components.push_back(Component("spare", "ecu", {}, {"svc/pose/resp/0"}));
    ExpectCode(keel::deploy::Validate(slashes), "E_SERVICE_NAME_COLLIDES_CHANNEL",
               Diagnostic::Level::kError, __LINE__, {"svc/pose/resp/0", "pose", "第 0 号", "响应"});

    // (c) 相近但不同的名字不该误报：槽位号 >= max_clients（服务不会建它）、前导零
    //     （不是派生名）、wake 是命名信号量（不在段命名空间里）、前缀只差一个字符。
    GraphSpec fine = BaseGraph();
    const char* const harmless[] = {"svc.pose.req.2",  "svc.pose.req.00", "svc.pose.wake.0",
                                    "svc.poser.req.0", "svc.pose.req.",   "x.svc.pose.req.0"};
    for (const char* name : harmless) {
        fine.channels.push_back(Channel(name, 64, 4, Delivery::kQueue));
        fine.components.push_back(Component(std::string("spare_") + name, "ecu", {}, {name}));
    }
    const std::vector<Diagnostic> no_collision = keel::deploy::Validate(fine);
    ExpectNoError(no_collision, __LINE__);
    CHECK_EQ(CountCode(no_collision, "E_SERVICE_NAME_COLLIDES_CHANNEL"), size_t{0});
}

void TestOptionsInvalid() {
    // 空服务名
    GraphSpec empty = BaseGraph();
    empty.services[0].name.clear();
    ExpectCode(keel::deploy::Validate(empty), "E_SERVICE_OPTIONS_INVALID",
               Diagnostic::Level::kError, __LINE__, {"服务名不能为空"});

    // 名字超过服务模块的 96 B 上限
    GraphSpec long_name = BaseGraph();
    long_name.services[0].name = std::string(keel::deploy::kMaxServiceNameBytes + 1, 'x');
    ExpectCode(keel::deploy::Validate(long_name), "E_SERVICE_OPTIONS_INVALID",
               Diagnostic::Level::kError, __LINE__, {"超过服务模块上限", "96"});

    // max_clients = 0：一对槽位都建不出来
    GraphSpec zero_slots = BaseGraph();
    zero_slots.services[0].clients.clear();
    zero_slots.services[0].max_clients = 0;
    ExpectCode(keel::deploy::Validate(zero_slots), "E_SERVICE_OPTIONS_INVALID",
               Diagnostic::Level::kError, __LINE__, {"max_clients=0", "64"});

    // max_clients 超过服务模块上限 64
    GraphSpec too_many = BaseGraph();
    too_many.services[0].clients.clear();
    too_many.services[0].max_clients = keel::deploy::kMaxServiceClients + 1;
    ExpectCode(keel::deploy::Validate(too_many), "E_SERVICE_OPTIONS_INVALID",
               Diagnostic::Level::kError, __LINE__, {"max_clients=65", "kMaxClients"});

    // 载荷超过服务模块上限（1 MiB）：一旦建段就必失败
    GraphSpec huge = BaseGraph();
    huge.services[0].request_bytes = keel::deploy::kMaxServicePayloadBytes + 1;
    ExpectCode(keel::deploy::Validate(huge), "E_SERVICE_OPTIONS_INVALID", Diagnostic::Level::kError,
               __LINE__, {"request_bytes=", "超过服务模块上限", "1048576"});
}

void TestTimeoutWarning() {
    // 0 = 部署图不提供默认值：警告（不是错误），但必须逐条点名。
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(BaseGraph());
    ExpectCode(diagnostics, "W_SERVICE_TIMEOUT_DEFAULT", Diagnostic::Level::kWarning, __LINE__,
               {"status", "timeout_ns=0", "kCallBadArgument"});
    CHECK(!keel::deploy::HasError(diagnostics));

    // 显式给了超时就没有这条警告；两条服务都给了 -> 零诊断。
    GraphSpec explicit_timeout = BaseGraph();
    explicit_timeout.services[0].timeout_ns = 5000000ull;
    explicit_timeout.services[1].timeout_ns = 2000000ull;
    const std::vector<Diagnostic> clean = keel::deploy::Validate(explicit_timeout);
    CHECK(clean.empty());
    CHECK(!keel::deploy::HasError(clean));
}

// ---------------------------------------------------------------- 4. 内存池

void TestPoolIncludesServices() {
    // 只有一条服务、没有任何通道：池子正好 24576 + 24576 = 49152 B。
    GraphSpec graph = GraphPoolServiceOnly();
    graph.process_pool_bytes["p"] = 49152;
    ExpectNoError(keel::deploy::Validate(graph), __LINE__);

    // 少 1 B：服务段没有被漏算，超限说明里要点名服务与它的字节数。
    ExpectCode(keel::deploy::Validate(GraphPoolServiceOnly()), "E_POOL_TOO_SMALL",
               Diagnostic::Level::kError, __LINE__, {"p", "49151", "49152", "cfg", "响应段"});

    // 归属：服务端进程建 max_clients 条响应段，客户端进程各建 1 条请求段。
    GraphSpec split = GraphPoolSplit();
    split.process_pool_bytes["p"] = 24575;
    split.process_pool_bytes["q"] = 24576;
    ExpectCode(keel::deploy::Validate(split), "E_POOL_TOO_SMALL", Diagnostic::Level::kError,
               __LINE__, {"p", "24576", "响应段"});

    GraphSpec split_client = GraphPoolSplit();
    split_client.process_pool_bytes["p"] = 24576;
    split_client.process_pool_bytes["q"] = 24575;
    ExpectCode(keel::deploy::Validate(split_client), "E_POOL_TOO_SMALL", Diagnostic::Level::kError,
               __LINE__, {"q", "24576", "请求段"});

    // 两边都刚好够：通过。
    GraphSpec exact = GraphPoolSplit();
    exact.process_pool_bytes["p"] = 24576;
    exact.process_pool_bytes["q"] = 24576;
    ExpectNoError(keel::deploy::Validate(exact), __LINE__);

    // 预算与加载期校验同口径：同一张图上服务段合计 = 49152 = 24576 + 24576。
    const keel::ResourceBudget budget = keel::Compute(exact);
    CHECK_EQ(budget.services.size(), size_t{1});
    if (!budget.services.empty()) {
        CHECK_EQ(budget.services[0].segment_bytes, uint64_t{49152});
        CHECK_EQ(budget.services[0].request_segment_bytes, uint64_t{24576});
        CHECK_EQ(budget.services[0].response_segment_bytes, uint64_t{24576});
    }
}

void TestBudgetDedupesDuplicateServices() {
    // 重名服务在预算里只算一次（同一批段只有一份分配；重名本身由
    // E_SERVICE_DUPLICATE 拒绝，但预算不能因此虚高一倍）。
    const keel::ResourceBudget budget = keel::Compute(GraphDuplicateService());
    CHECK_EQ(budget.services.size(), size_t{2});  // pose + status

    // 规范化后同名（"pose/imu" 与 "pose.imu"）同样只算一次——去重键与 Validate 判
    // 重名同一口径，否则这两个名字会把同一批段算两遍。
    const keel::ResourceBudget same = keel::Compute(GraphDuplicateNormalized());
    CHECK_EQ(same.services.size(), size_t{1});
    if (!same.services.empty()) {
        CHECK_EQ(same.services[0].segment_bytes, uint64_t{49152});
    }
    CHECK_EQ(same.total_segment_bytes, uint64_t{49152});
}

// ---------------------------------------------------------------- 5. 撞名判定

void TestMatchServiceChannel() {
    const ServiceSpec spec = Service("pose", "srv", {}, 64, 32, 4);

    struct Case {
        const char* name;
        bool matched;
        const char* kind;
        size_t slot;
    };
    const Case cases[] = {
        {"svc.pose.req.0", true, "req", 0},
        {"svc.pose.req.3", true, "req", 3},
        {"svc.pose.resp.2", true, "resp", 2},
        {"/svc/pose/req/1", true, "req", 1},  // PAL 规范化后同名
        {"//svc/pose/resp/3", true, "resp", 3},
        {"svc.pose.req.4", false, "req", 0},   // 槽位 4 不在 [0, max_clients)
        {"svc.pose.req.00", false, "req", 0},  // 前导零不是派生名
        {"svc.pose.req", false, "req", 0},     // 没有槽位号
        {"svc.pose.req.", false, "req", 0},
        {"svc.pose.req.x", false, "req", 0},
        {"svc.pose.req.0.extra", false, "req", 0},
        {"svc.pose.wake.0", false, "req", 0},  // 命名信号量，不在段命名空间里
        {"svc.poser.req.0", false, "req", 0},  // 前缀是 "svc.pose." 而不是 "svc.poser"
        {"svc.pose", false, "req", 0},
        {"keel.ch.svc.pose.req.0", false, "req", 0},                // 段名本身不是通道名
        {"svc.pose.req.99999999999999999999999", false, "req", 0},  // 溢出按非槽位号
    };
    for (const Case& item : cases) {
        const keel::deploy::ServiceChannelMatch match =
            keel::deploy::MatchServiceChannel(item.name, spec);
        ++g_checks;
        if (match.matched != item.matched) {
            Fail(__FILE__, __LINE__,
                 std::string("MatchServiceChannel(\"") + item.name + "\") 的 matched 期望 " +
                     (item.matched ? "true" : "false") + "，实际 " +
                     (match.matched ? "true" : "false"));
            continue;
        }
        if (!item.matched) {
            continue;
        }
        CHECK(std::string(match.kind) == item.kind);
        CHECK_EQ(match.slot, item.slot);
    }

    // max_clients=0（非法配置，另有 E_SERVICE_OPTIONS_INVALID）时任何名字都不匹配。
    const ServiceSpec zero = Service("pose", "srv", {}, 64, 32, 0);
    CHECK(!keel::deploy::MatchServiceChannel("svc.pose.req.0", zero).matched);

    // NormalizedShmName 与 PAL 的 Sanitize 同形：去前导 '/'、内部 '/' -> '.'。
    CHECK(keel::deploy::NormalizedShmName("/svc/pose/req/0") == "svc.pose.req.0");
    CHECK(keel::deploy::NormalizedShmName("svc.pose.req.0") == "svc.pose.req.0");
    CHECK(keel::deploy::NormalizedShmName("//svc//pose") == "svc..pose");
}

// ---------------------------------------------------------------- dump 模式

struct DumpCase {
    const char* title;
    GraphSpec (*build)();
};

void Dump() {
    // docs/56-service-spec.md 引用的就是这份输出：文案改了先看这里再改文档。
    const DumpCase cases[] = {
        {"合法图：两条服务（只有 status 的 timeout_ns=0 警告）", BaseGraph},
        {"E_SERVICE_NO_SERVER：没声明 server", GraphNoServer},
        {"E_SERVICE_NO_SERVER：引用不存在的组件", GraphUnknownServer},
        {"E_SERVICE_DUPLICATE：同名服务声明两次", GraphDuplicateService},
        {"E_SERVICE_DUPLICATE：'/' 与 '.' 规范化后同名", GraphDuplicateNormalized},
        {"E_SERVICE_ZERO_SIZE：request_bytes=0", GraphZeroRequest},
        {"E_SERVICE_ZERO_SIZE：response_bytes=0", GraphZeroResponse},
        {"E_SERVICE_TOO_MANY_CLIENTS：3 个客户端 / 2 对槽位", GraphTooManyClients},
        {"E_SERVICE_UNKNOWN_CLIENT：拼错的客户端名", GraphUnknownClient},
        {"E_SERVICE_NAME_COLLIDES_CHANNEL：通道名就是服务通道名", GraphCollidesChannel},
        {"E_POOL_TOO_SMALL：服务段也算进内存池", GraphPoolServiceOnly},
        {"E_POOL_TOO_SMALL：服务端与客户端分属两个进程", GraphPoolSplit},
    };
    for (const DumpCase& item : cases) {
        std::printf("== %s ==\n%s", item.title,
                    keel::deploy::Format(keel::deploy::Validate(item.build())).c_str());
    }
    const keel::ResourceBudget budget = keel::Compute(BaseGraph());
    std::printf("== 预算（合法图）==\n");
    std::printf("channels: %s 条\n", std::to_string(budget.channels.size()).c_str());
    for (const keel::ResourceBudget::ChannelCost& channel : budget.channels) {
        std::printf("  %-6s 段 %s B（载荷 %s B、读者页 %s B）\n", channel.name.c_str(),
                    std::to_string(channel.segment_bytes).c_str(),
                    std::to_string(channel.payload_bytes).c_str(),
                    std::to_string(channel.reader_bytes).c_str());
    }
    std::printf("services: %s 条\n", std::to_string(budget.services.size()).c_str());
    for (const keel::ResourceBudget::ServiceCost& service : budget.services) {
        std::printf("  %-6s %s 条段 = %s B（req %s B + resp %s B）\n", service.name.c_str(),
                    std::to_string(service.segments).c_str(),
                    std::to_string(service.segment_bytes).c_str(),
                    std::to_string(service.request_segment_bytes).c_str(),
                    std::to_string(service.response_segment_bytes).c_str());
    }
    std::printf("total_segment_bytes = %s B，total_payload_bytes = %s B\n",
                std::to_string(budget.total_segment_bytes).c_str(),
                std::to_string(budget.total_payload_bytes).c_str());
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--dump") == 0) {
        Dump();
        return 0;
    }

    TestConstantsMatchServiceModule();
    TestValidTwoServices();
    TestNoServer();
    TestDuplicateService();
    TestZeroSize();
    TestTooManyClients();
    TestUnknownClient();
    TestNameCollidesChannel();
    TestOptionsInvalid();
    TestTimeoutWarning();
    TestPoolIncludesServices();
    TestBudgetDedupesDuplicateServices();
    TestMatchServiceChannel();

    if (g_failures != 0) {
        std::printf("%s 项检查中 %s 项失败\n", std::to_string(g_checks).c_str(),
                    std::to_string(g_failures).c_str());
        return 1;
    }
    std::printf("全部 %s 项检查通过\n", std::to_string(g_checks).c_str());
    return 0;
}
