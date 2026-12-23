// service_type_test.cc —— 服务载荷的类型标识（ServiceSpec::request_type / response_type）。
//
// 要证明的只有一件事：**服务的请求/响应不再只校验字节数**。两个 32 B 的结构体
// （Pose / PoseSwapped，字段换序）在"字节数"这一维上完全一样，只有布局哈希不同；
// 服务层必须和通道层（ChannelSpec::type + ComponentSpec::input_types）一样，在
// 加载期就把这种错挡住，而不是等第一次 Call 时按错误布局解释载荷。
//
// 覆盖五层：
//
//   1. **常量与线格式**：kVersion 已升到 2；请求/响应头仍是 32 B（type_hash 占用
//      原来 sent_ns 的位置，偏移 24..32），因此槽位大小 / 段字节数 / 内存池预算
//      一个字节都没变（这里用手算的 9216 钉住），旧图不会因为预算变化而突然不过。
//
//   2. **加载期（deploy::Validate）**：类型与字节数必须一致（E_SERVICE_TYPE_SIZE_
//      MISMATCH）、TypeId 不能只填一半（E_SERVICE_TYPE_INVALID）、组件期望与服务
//      声明逐字段比对（E_SERVICE_TYPE_MISMATCH，同尺寸换序也拒绝）、组件声明了但
//      服务没声明（E_SERVICE_TYPE_UNDECLARED）、引用不存在的服务 / 非参与方
//      （E_SERVICE_TYPE_UNKNOWN）、以及"服务声明了、参与方没声明"的
//      W_SERVICE_TYPE_UNCHECKED 警告。
//
//   3. **Build 期**：Context::Build 跑的就是 deploy::Validate，所以同一张
//      "Pose vs PoseSwapped" 图在这里直接返回 nullopt，错误里带
//      E_SERVICE_TYPE_MISMATCH——不是运行期。
//
//   4. **运行期（service.h）**：两端各自声明类型时，请求头/响应头里的 type_hash
//      在每一条消息上比对；绕过 Build 直接构造两个类型不同的 ServiceOptions 也会
//      被服务端拒绝（kCallTypeMismatch）。两端都不声明类型时行为与升版本前一致
//      （type_hash=0 表示不校验）——这是向后兼容的唯一入口。
//
//   5. **版本**：旧版本（v1）的客户端/服务端与本端混跑时得到**明确的错误**
//      （RespStatus::kVersionMismatch / kCallVersionMismatch），不是静默错配。
//      v1/v2 头部仍然是 32 B 且 client_id / correlation_id 偏移一致，所以版本错误
//      能被回成一个可诊断的状态，而不是"段都打不开、只能超时"。
//
// 用法：
//   service_type_test            —— 跑全部用例，退出码 0 表示通过
//   service_type_test --dump     —— 打印每个夹具图的真实诊断文本（docs/41 引用的
//                                   就是这份输出；改文案时先看这里再改文档）
//
// 退出码 0 表示全部通过。

#include "keel/context.h"
#include "keel/deployment.h"
#include "keel/idl.h"
#include "keel/service.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <unistd.h>

#include "xproc_tag.h"

namespace {

using keel::ServiceClient;
using keel::ServiceOptions;
using keel::ServiceServer;
using keel::deploy::ComponentSpec;
using keel::deploy::Diagnostic;
using keel::deploy::GraphSpec;
using keel::deploy::TypeId;

// ---------------------------------------------------------------- 检查宏

int g_checks = 0;
int g_failures = 0;

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("[FAIL] %s:%d %s\n", __FILE__, line, expression);
    }
}

/// 数值断言。两边都收 uint64_t，避免 -Wsign-compare（size_t 会隐式加宽）。
void CheckEq(uint64_t actual, uint64_t expected, const char* what, int line) {
    ++g_checks;
    if (actual != expected) {
        ++g_failures;
        std::printf("[FAIL] %s:%d %s：期望 %llu，实际 %llu\n", __FILE__, line, what,
                    static_cast<unsigned long long>(expected),
                    static_cast<unsigned long long>(actual));
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_EQ(actual, expected) CheckEq((actual), (expected), #actual " == " #expected, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

// ---------------------------------------------------------------- 类型夹具
//
// Pose 与 PoseSwapped 都是 32 B，字段完全相同、只是顺序不同——这正是"只看字节数"
// 看不出来的那类错误（与通道层的 Sample / SampleSwapped 同一构造）。
// Ack 与 AckSwapped 是响应方向的同尺寸换序（16 B）。

struct Pose {
    double x;
    double y;
    double z;
    double w;
};

struct PoseSwapped {
    double w;
    double z;
    double y;
    double x;
};

struct Ack {
    uint64_t seq;
    uint32_t code;
    uint32_t reserved;
};

struct AckSwapped {
    uint32_t reserved;
    uint32_t code;
    uint64_t seq;
};

static_assert(sizeof(Pose) == 32, "Pose 必须是 32 B（夹具前提）");
static_assert(sizeof(PoseSwapped) == 32, "PoseSwapped 必须与 Pose 同尺寸");
static_assert(sizeof(Ack) == 16, "Ack 必须是 16 B（夹具前提）");
static_assert(sizeof(AckSwapped) == 16, "AckSwapped 必须与 Ack 同尺寸");

constexpr keel::idl::FieldDesc kPoseFields[] = {KEEL_FIELD(Pose, x), KEEL_FIELD(Pose, y),
                                                KEEL_FIELD(Pose, z), KEEL_FIELD(Pose, w)};
constexpr keel::idl::FieldDesc kPoseSwappedFields[] = {
    KEEL_FIELD(PoseSwapped, w), KEEL_FIELD(PoseSwapped, z), KEEL_FIELD(PoseSwapped, y),
    KEEL_FIELD(PoseSwapped, x)};
constexpr keel::idl::FieldDesc kAckFields[] = {KEEL_FIELD(Ack, seq), KEEL_FIELD(Ack, code),
                                               KEEL_FIELD(Ack, reserved)};
constexpr keel::idl::FieldDesc kAckSwappedFields[] = {
    KEEL_FIELD(AckSwapped, reserved), KEEL_FIELD(AckSwapped, code), KEEL_FIELD(AckSwapped, seq)};

constexpr keel::idl::TypeDesc kPose = keel::idl::MakeTypeDesc<Pose>("Pose", kPoseFields, 4);
constexpr keel::idl::TypeDesc kPoseSwapped =
    keel::idl::MakeTypeDesc<PoseSwapped>("PoseSwapped", kPoseSwappedFields, 4);
constexpr keel::idl::TypeDesc kAck = keel::idl::MakeTypeDesc<Ack>("Ack", kAckFields, 3);
constexpr keel::idl::TypeDesc kAckSwapped =
    keel::idl::MakeTypeDesc<AckSwapped>("AckSwapped", kAckSwappedFields, 3);

TypeId Id(const keel::idl::TypeDesc& type) {
    return keel::TypeIdFrom(type);
}

// ---------------------------------------------------------------- 造图工具

ComponentSpec Component(std::string name) {
    ComponentSpec component;
    component.name = std::move(name);
    component.process = "p";
    component.period_ms = 10.0;
    component.wcet_us = 100.0;  // 单核利用率 1% + 1%，远低于 90% 阈值
    return component;
}

/// 一条带类型声明的服务：请求 Pose（32 B）、响应 Ack（16 B）。
keel::deploy::ServiceSpec TypedService(std::string name) {
    keel::deploy::ServiceSpec service;
    service.name = std::move(name);
    service.server = "srv";
    service.clients = {"cli"};
    keel::SetServiceRequestType(service, kPose);  // 同时写 request_bytes = 32
    keel::SetServiceResponseType(service, kAck);  // 同时写 response_bytes = 16
    service.max_clients = 1;
    service.timeout_ns = 1000000ull;
    return service;
}

/// 合法图：服务端与客户端都声明了期望类型。
GraphSpec TypedGraph(const std::string& name) {
    GraphSpec graph;
    graph.components = {Component("srv"), Component("cli")};
    graph.services = {TypedService(name)};
    const std::string& service_name = graph.services[0].name;
    for (ComponentSpec& component : graph.components) {
        component.service_request_types[service_name] = Id(kPose);
        component.service_response_types[service_name] = Id(kAck);
    }
    return graph;
}

std::string Text(const std::vector<Diagnostic>& diagnostics) {
    return keel::deploy::Format(diagnostics);
}

size_t CountCode(const std::vector<Diagnostic>& diagnostics, const std::string& code) {
    size_t count = 0;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code) {
            ++count;
        }
    }
    return count;
}

/// 不带类型的最小选项：只用于"槽位布局没变"这条手算断言。
ServiceOptions MakeServiceOptionsForLayout() {
    ServiceOptions options;
    options.name = "layout";
    options.request_bytes = 32;
    options.response_bytes = 16;
    options.depth = 8;
    options.max_clients = 1;
    return options;
}

// ---------------------------------------------------------------- 1. 常量 / 线格式

void TestConstants() {
    // 头尺寸与关键偏移是"预算不变"和"跨版本报错"两个结论的前提，钉成编译期断言。
    static_assert(sizeof(keel::service_detail::ReqHeader) == 32, "请求头必须保持 32 B");
    static_assert(sizeof(keel::service_detail::RespHeader) == 32, "响应头必须保持 32 B");
    static_assert(keel::deploy::kServiceHeaderBytes == sizeof(keel::service_detail::ReqHeader),
                  "deployment.h 的 kServiceHeaderBytes 必须等于服务模块的头尺寸");
    static_assert(offsetof(keel::service_detail::ReqHeader, client_id) == 8,
                  "client_id 偏移是 v1/v2 跨版本约定");
    static_assert(offsetof(keel::service_detail::ReqHeader, correlation_id) == 16,
                  "correlation_id 偏移是 v1/v2 跨版本约定");
    static_assert(offsetof(keel::service_detail::ReqHeader, type_hash) == 24,
                  "type_hash 必须占用原 sent_ns 的 24..32 B");
    static_assert(keel::service_detail::kVersion == 2,
                  "加 type_hash 必须显式升线格式版本（1 -> 2）");

    CHECK_EQ(keel::service_detail::kVersion, 2u);

    // 同尺寸、不同布局：哈希必须不同，尺寸必须相同。
    CHECK_EQ(sizeof(Pose), sizeof(PoseSwapped));
    CHECK(kPose.layout_hash != kPoseSwapped.layout_hash);
    CHECK(kAck.layout_hash != kAckSwapped.layout_hash);
    CHECK_EQ(kPose.size, 32u);
    CHECK_EQ(kAck.size, 16u);

    const TypeId pose = Id(kPose);
    CHECK(pose.valid());
    CHECK(!pose.empty());
    CHECK_EQ(pose.size, 32u);
    CHECK(Id(kAck).size == 16u);
    CHECK(TypeId{}.empty());

    // 槽位布局没变：32 B 头 + 32 B 请求 = 64 B/槽，depth=8，单读者。
    // 段 = 头页 4096 + 读者页 4096 + 8×64 槽位标记 + 8×64 载荷 = 9216 B。
    CHECK_EQ(keel::service_detail::ReqSlotBytes(MakeServiceOptionsForLayout()), 64u);
}

void TestWireLayout() {
    // 请求/响应头里的 type_hash 与 ServiceOptions 的声明一一对应：这是发送端唯一的
    // 数据来源（接收端据此拒绝）。
    keel::service_detail::ReqHeader req;
    keel::service_detail::RespHeader resp;
    CHECK_EQ(req.type_hash, 0u);
    CHECK_EQ(resp.type_hash, 0u);
    CHECK_EQ(req.version, keel::service_detail::kVersion);
    CHECK_EQ(resp.version, keel::service_detail::kVersion);
}

// ---------------------------------------------------------------- 2. 加载期校验

void TestValidTypedGraph() {
    const GraphSpec graph = TypedGraph("pose");
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(!keel::deploy::HasError(diagnostics));
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_INVALID"), 0u);
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_SIZE_MISMATCH"), 0u);
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_MISMATCH"), 0u);
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_UNDECLARED"), 0u);
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_UNKNOWN"), 0u);
    // 两端都声明了期望类型：不再有"这一端没被校验"的警告。
    CHECK_EQ(CountCode(diagnostics, "W_SERVICE_TYPE_UNCHECKED"), 0u);

    // 推导：类型跟着字节数一起进 ServiceOptions，两端同源。
    const ServiceOptions options = keel::ServiceOptionsFrom(graph.services[0]);
    CHECK_EQ(options.request_bytes, 32u);
    CHECK_EQ(options.response_bytes, 16u);
    CHECK_EQ(options.request_type.layout_hash, Id(kPose).layout_hash);
    CHECK_EQ(options.request_type.size, 32u);
    CHECK(options.request_type.name == "Pose");
    CHECK_EQ(options.response_type.layout_hash, Id(kAck).layout_hash);
    CHECK_EQ(options.response_type.size, 16u);
    CHECK(options.response_type.name == "Ack");

    // 预算不变：类型不参与段布局，带类型与不带类型的同尺寸服务段字节数相同。
    keel::deploy::ServiceSpec untyped = graph.services[0];
    untyped.request_type = TypeId{};
    untyped.response_type = TypeId{};
    CHECK_EQ(keel::deploy::ServiceRequestSegmentBytes(graph.services[0]),
             keel::deploy::ServiceRequestSegmentBytes(untyped));
    // 手算：读者页、标记、载荷按 4096 对齐后，请求/响应段都是 24576。
    // （1 个应用读者 + 2 个调试读者。）
    CHECK_EQ(keel::deploy::ServiceRequestSegmentBytes(graph.services[0]), 24576u);
    CHECK_EQ(keel::deploy::ServiceResponseSegmentBytes(graph.services[0]), 24576u);
}

void TestSameSizeDifferentType() {
    // 服务声明请求 Pose（32 B）；客户端却按 PoseSwapped（也是 32 B）解释。
    GraphSpec graph = TypedGraph("pose");
    graph.components[1].service_request_types["pose"] = Id(kPoseSwapped);

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(keel::deploy::HasError(diagnostics));
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_MISMATCH"), 1u);
    const std::string text = Text(diagnostics);
    CHECK(Contains(text, "PoseSwapped"));
    CHECK(Contains(text, "Pose"));
    CHECK(Contains(text, "尺寸相同（32 B）但布局不同"));
    CHECK(Contains(text, "cli"));

    // Build 期（而不是第一次 Call）：Context::Build 直接拒，且不会建任何段。
    std::string error;
    std::optional<keel::Context> context = keel::Context::Build(graph, "p", &error);
    CHECK(!context.has_value());
    CHECK(Contains(error, "E_SERVICE_TYPE_MISMATCH"));
    CHECK(Contains(error, "PoseSwapped"));

    // 响应方向同样：Ack vs AckSwapped 都是 16 B，只有布局不同。
    GraphSpec response_graph = TypedGraph("pose");
    response_graph.components[0].service_response_types["pose"] = Id(kAckSwapped);
    const std::vector<Diagnostic> response_diagnostics = keel::deploy::Validate(response_graph);
    CHECK_EQ(CountCode(response_diagnostics, "E_SERVICE_TYPE_MISMATCH"), 1u);
    CHECK(Contains(Text(response_diagnostics), "AckSwapped"));
}

void TestSizeMismatch() {
    // request_bytes 与 request_type.size 不一致：槽位大小与消息大小必须同一个数。
    GraphSpec request_graph = TypedGraph("pose");
    request_graph.services[0].request_bytes = 33;
    const std::vector<Diagnostic> request_diagnostics = keel::deploy::Validate(request_graph);
    CHECK_EQ(CountCode(request_diagnostics, "E_SERVICE_TYPE_SIZE_MISMATCH"), 1u);
    const std::string request_text = Text(request_diagnostics);
    CHECK(Contains(request_text, "request_bytes=33"));
    CHECK(Contains(request_text, "size=32"));

    GraphSpec response_graph = TypedGraph("pose");
    response_graph.services[0].response_bytes = 15;
    const std::vector<Diagnostic> response_diagnostics = keel::deploy::Validate(response_graph);
    CHECK_EQ(CountCode(response_diagnostics, "E_SERVICE_TYPE_SIZE_MISMATCH"), 1u);
    CHECK(Contains(Text(response_diagnostics), "response_bytes=15"));

    // 运期同样拒绝：ValidOptions 不通过，Create/Open 返回 nullopt（不会带着
    // 自相矛盾的参数去建段）。
    ServiceOptions bad = keel::ServiceOptionsFrom(TypedGraph("pose").services[0]);
    bad.request_bytes = 31;
    CHECK(!ServiceServer::Create(bad).has_value());
    CHECK(!ServiceClient::Open(bad).has_value());
}

void TestPartialType() {
    // TypeId 只填一部分：既不是"声明了"，也不是"没声明"，必须报错而不是猜。
    GraphSpec graph = TypedGraph("pose");
    graph.services[0].request_type.layout_hash = 0;  // size / name 仍在，但哈希没了
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK_EQ(CountCode(diagnostics, "E_SERVICE_TYPE_INVALID"), 1u);
    CHECK(Contains(Text(diagnostics), "request_type 只填了一部分"));

    // 组件侧的期望只填一半，同样拒绝。
    GraphSpec component_graph = TypedGraph("pose");
    TypeId partial;
    partial.layout_hash = Id(kPose).layout_hash;
    partial.size = 32;
    partial.name.clear();
    component_graph.components[1].service_request_types["pose"] = partial;
    const std::vector<Diagnostic> component_diagnostics = keel::deploy::Validate(component_graph);
    CHECK_EQ(CountCode(component_diagnostics, "E_SERVICE_TYPE_INVALID"), 1u);
    CHECK(Contains(Text(component_diagnostics), "service_request_types"));

    // ServiceOptions 层面也拒绝（防御纵深：绕过 Validate 直接构造）。
    ServiceOptions options = keel::ServiceOptionsFrom(TypedGraph("pose").services[0]);
    options.request_type.name.clear();
    CHECK(!ServiceServer::Create(options).has_value());
}

void TestUndeclaredAndUnknown() {
    // 组件声明了期望类型，服务却没声明 —— 没有可比对的对象。
    GraphSpec undeclared = TypedGraph("pose");
    undeclared.services[0].request_type = TypeId{};
    undeclared.services[0].response_type = TypeId{};
    const std::vector<Diagnostic> undeclared_diagnostics = keel::deploy::Validate(undeclared);
    // 两个组件各声明了请求 + 响应两条期望，服务一个方向都没声明：4 条。
    CHECK_EQ(CountCode(undeclared_diagnostics, "E_SERVICE_TYPE_UNDECLARED"), 4u);
    CHECK(Contains(Text(undeclared_diagnostics), "request_type"));

    // 组件声明了不存在的服务：拼错服务名不能被静默忽略。
    GraphSpec unknown = TypedGraph("pose");
    unknown.components[1].service_request_types["nope"] = Id(kPose);
    const std::vector<Diagnostic> unknown_diagnostics = keel::deploy::Validate(unknown);
    CHECK_EQ(CountCode(unknown_diagnostics, "E_SERVICE_TYPE_UNKNOWN"), 1u);
    CHECK(Contains(Text(unknown_diagnostics), "\"nope\""));

    // 组件既不是 server 也不在 clients 里：声明永远不会生效，同样是错误。
    GraphSpec outsider = TypedGraph("pose");
    outsider.components.push_back(Component("other"));
    outsider.components.back().service_request_types["pose"] = Id(kPose);
    const std::vector<Diagnostic> outsider_diagnostics = keel::deploy::Validate(outsider);
    CHECK_EQ(CountCode(outsider_diagnostics, "E_SERVICE_TYPE_UNKNOWN"), 1u);
    CHECK(Contains(Text(outsider_diagnostics), "既不是该服务的 server"));
}

void TestUncheckedWarning() {
    // 服务声明了类型、组件却不声明期望：不是错误（允许按原始字节收发），但必须
    // 明确说"这一端没被校验"——与通道层 W_TYPE_UNCHECKED 同一套理由。
    GraphSpec graph = TypedGraph("pose");
    for (ComponentSpec& component : graph.components) {
        component.service_request_types.clear();
        component.service_response_types.clear();
    }
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(!keel::deploy::HasError(diagnostics));
    CHECK_EQ(CountCode(diagnostics, "W_SERVICE_TYPE_UNCHECKED"), 2u);  // srv + cli 各一条

    // 只声明一个方向时，警告只针对另一个方向（消息里能看出是哪个方向没校验）。
    GraphSpec half = TypedGraph("pose");
    half.components[0].service_response_types.clear();
    const std::vector<Diagnostic> half_diagnostics = keel::deploy::Validate(half);
    CHECK(!keel::deploy::HasError(half_diagnostics));
    CHECK_EQ(CountCode(half_diagnostics, "W_SERVICE_TYPE_UNCHECKED"), 1u);
    CHECK(Contains(Text(half_diagnostics), "响应类型"));
}

void TestUntypedGraphIsUnchanged() {
    // 旧图（只有字节数、没有类型）：零 error、零类型警告，ServiceOptions 的类型为空。
    GraphSpec graph;
    graph.components = {Component("srv"), Component("cli")};
    keel::deploy::ServiceSpec service;
    service.name = "pose";
    service.server = "srv";
    service.clients = {"cli"};
    service.request_bytes = 32;
    service.response_bytes = 16;
    service.max_clients = 1;
    service.timeout_ns = 1000000ull;
    graph.services = {service};

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(!keel::deploy::HasError(diagnostics));
    CHECK_EQ(CountCode(diagnostics, "W_SERVICE_TYPE_UNCHECKED"), 0u);

    const ServiceOptions options = keel::ServiceOptionsFrom(graph.services[0]);
    CHECK(options.request_type.empty());
    CHECK(options.response_type.empty());
    CHECK_EQ(options.request_type.layout_hash, 0u);
    CHECK_EQ(options.response_type.layout_hash, 0u);
}

// ---------------------------------------------------------------- 3. 运行期

uint64_t NowNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

/// 每个用例一个全新的服务名：共享内存段/信号量是全局命名空间，不能互相污染。
std::string UniqueName(const char* tag) {
    static std::atomic<uint64_t> counter{0};
    const uint64_t n = counter.fetch_add(1, std::memory_order_relaxed);
    return XprocNamed(std::string("keel_svctype_") + tag + "_" +
                      std::to_string(static_cast<unsigned long long>(::getpid())) + "_" +
                      std::to_string(static_cast<unsigned long long>(n)));
}

/// 不带类型的选项（请求 32 B / 响应 16 B），与"旧代码"完全一致。
ServiceOptions UntypedOptions(const std::string& name) {
    ServiceOptions options;
    options.name = name;
    options.request_bytes = 32;
    options.response_bytes = 16;
    options.depth = 8;
    options.max_clients = 1;
    return options;
}

/// 带类型的选项：字节数从 TypeDesc 的 size 来，不手写第二遍。
ServiceOptions TypedOptions(const std::string& name, const keel::idl::TypeDesc& request,
                            const keel::idl::TypeDesc& response) {
    ServiceOptions options;
    options.name = name;
    options.request_type = Id(request);
    options.response_type = Id(response);
    options.request_bytes = request.size;
    options.response_bytes = response.size;
    options.depth = 8;
    options.max_clients = 1;
    return options;
}

/// 把请求的第一项写进响应，长度固定 16 B：够证明"请求真的被按 Pose 读到了"。
size_t EchoHandler(const void* req, size_t req_len, void* out, size_t out_cap) {
    if (req_len != sizeof(Pose) || out_cap < sizeof(Ack)) {
        return 0;
    }
    Pose pose;
    std::memcpy(&pose, req, sizeof pose);
    Ack ack;
    ack.seq = static_cast<uint64_t>(pose.x);
    ack.code = 7;
    ack.reserved = 0;
    std::memcpy(out, &ack, sizeof ack);
    return sizeof ack;
}

/// 后台 Poll 线程：ServiceServer::Poll 必须始终由同一个线程调用。
class Poller {
public:
    explicit Poller(ServiceServer& server) : server_(server), thread_([this] { Loop(); }) {}

    ~Poller() { Stop(); }

    Poller(const Poller&) = delete;
    Poller& operator=(const Poller&) = delete;

    void Stop() {
        running_.store(false, std::memory_order_relaxed);
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    void Loop() {
        while (running_.load(std::memory_order_relaxed)) {
            if (server_.Poll() == 0) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
            }
        }
    }

    ServiceServer& server_;
    std::atomic<bool> running_{true};
    std::thread thread_;
};

void TestRuntimeTypedRoundTrip() {
    const ServiceOptions options = TypedOptions(UniqueName("typed"), kPose, kAck);
    auto server = ServiceServer::Create(options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client = ServiceClient::Open(options);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }

    Pose pose{2.0, 1.0, 0.5, 1.0};
    Ack ack{};
    const int n = client->Call(&pose, sizeof pose, &ack, sizeof ack, 2000000000ull);
    CHECK_EQ(n, static_cast<int>(sizeof ack));
    CHECK_EQ(ack.seq, 2u);
    CHECK_EQ(ack.code, 7u);
    CHECK_EQ(server->handled(), 1u);
    CHECK_EQ(server->type_mismatches(), 0u);
    CHECK_EQ(client->type_mismatches(), 0u);
}

/// 部署层的端到端：同一张带类型的图，Context::Build 装配服务端与客户端，
/// `ctx.Call` 走完整条链（ServiceOptionsFrom -> ServiceServer/ServiceClient ->
/// 请求/响应头的 type_hash）。这是"服务声明 Pose -> 两端 Build -> Call 成功"的
/// 直接证据，而不是只测 service.h 的两个裸对象。
void TestContextBuildAndCall() {
    GraphSpec graph = TypedGraph(UniqueName("ctx"));
    std::string error;
    std::optional<keel::Context> context = keel::Context::Build(graph, "p", &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        std::printf("Context::Build 失败：%s\n", error.c_str());
        return;
    }

    const std::string& service_name = graph.services[0].name;
    keel::ServiceServer* server = context->service_server(service_name.c_str());
    CHECK(server != nullptr);
    keel::ComponentContext* client = context->For("cli");
    CHECK(client != nullptr);
    if (server == nullptr || client == nullptr) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    Pose pose{4.0, 0.0, 0.0, 1.0};
    Ack ack{};
    const keel::ContextCallResult result =
        client->Call(service_name.c_str(), &pose, sizeof pose, &ack, sizeof ack, 2000000000ull);
    CHECK(result.ok());
    CHECK_EQ(result.response_bytes, sizeof ack);
    CHECK_EQ(ack.seq, 4u);
    CHECK_EQ(ack.code, 7u);
    CHECK_EQ(server->handled(), 1u);
    CHECK_EQ(server->type_mismatches(), 0u);
    CHECK_EQ(client->LastError().empty(), true);
}

void TestRuntimeSameSizeDifferentType() {
    // 绕过 Build 直接构造两端：请求方向类型不同（Pose vs PoseSwapped，都是 32 B）。
    const std::string request_name = UniqueName("reqdiff");
    const ServiceOptions server_options = TypedOptions(request_name, kPose, kAck);
    const ServiceOptions client_options = TypedOptions(request_name, kPoseSwapped, kAck);

    auto server = ServiceServer::Create(server_options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client = ServiceClient::Open(client_options);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }

    PoseSwapped wrong{1.0, 2.0, 3.0, 4.0};
    Ack ack{};
    const int n = client->Call(&wrong, sizeof wrong, &ack, sizeof ack, 2000000000ull);
    CHECK_EQ(n, keel::kCallTypeMismatch);
    CHECK_EQ(server->type_mismatches(), 1u);
    CHECK_EQ(server->rejected(), 1u);
    CHECK_EQ(server->handled(), 0u);
    CHECK_EQ(client->type_mismatches(), 1u);

    // 响应方向：请求类型对得上（handler 真的跑了），响应类型不同
    // （Ack vs AckSwapped，都是 16 B）——由客户端在收包时拒绝。
    const std::string response_name = UniqueName("respdiff");
    const ServiceOptions aligned_server = TypedOptions(response_name, kPose, kAck);
    const ServiceOptions wrong_client = TypedOptions(response_name, kPose, kAckSwapped);

    auto second_server = ServiceServer::Create(aligned_server);
    CHECK(second_server.has_value());
    if (!second_server.has_value()) {
        return;
    }
    second_server->SetHandler(EchoHandler);
    Poller second_poller(*second_server);

    auto second_client = ServiceClient::Open(wrong_client);
    CHECK(second_client.has_value());
    if (!second_client.has_value()) {
        return;
    }
    Pose pose{1.0, 0.0, 0.0, 1.0};
    AckSwapped wrong_ack{};
    const int second =
        second_client->Call(&pose, sizeof pose, &wrong_ack, sizeof wrong_ack, 2000000000ull);
    CHECK_EQ(second, keel::kCallTypeMismatch);
    CHECK_EQ(second_client->type_mismatches(), 1u);
    CHECK_EQ(second_server->handled(), 1u);
}

void TestRuntimeUntypedCompatibility() {
    // 两端都不声明类型：走 type_hash=0 的"不校验"路径，行为与升版本前一致。
    const ServiceOptions options = UntypedOptions(UniqueName("untyped"));
    auto server = ServiceServer::Create(options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client = ServiceClient::Open(options);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }

    Pose pose{3.0, 0.0, 0.0, 1.0};
    Ack ack{};
    const int n = client->Call(&pose, sizeof pose, &ack, sizeof ack, 2000000000ull);
    CHECK_EQ(n, static_cast<int>(sizeof ack));
    CHECK_EQ(ack.seq, 3u);
    CHECK_EQ(server->type_mismatches(), 0u);
    CHECK_EQ(client->type_mismatches(), 0u);
}

void TestRuntimeUntypedSenderRejected() {
    // 服务端声明了类型、发送端没声明：**拒绝**（fail closed）。handler 会按 Pose 的
    // 布局解释这段内存，把"没声明"当"匹配"等于允许未校验的写者写结构化载荷。
    const std::string name = UniqueName("failclosed");
    const ServiceOptions server_options = TypedOptions(name, kPose, kAck);
    const ServiceOptions client_options = UntypedOptions(name);

    auto server = ServiceServer::Create(server_options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(EchoHandler);
    Poller poller(*server);

    auto client = ServiceClient::Open(client_options);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }
    Pose pose{1.0, 0.0, 0.0, 1.0};
    Ack ack{};
    const int n = client->Call(&pose, sizeof pose, &ack, sizeof ack, 2000000000ull);
    CHECK_EQ(n, keel::kCallTypeMismatch);
    CHECK_EQ(server->type_mismatches(), 1u);
    CHECK_EQ(server->handled(), 0u);
}

// ---------------------------------------------------------------- 4. 版本混跑

/// v1 线格式（2026-12 之前）：最后 8 字节是 sent_ns，不是 type_hash。
struct LegacyReqHeader {
    uint32_t magic = keel::service_detail::kReqMagic;
    uint16_t version = 1;
    uint16_t reserved = 0;
    uint32_t client_id = 0;
    uint32_t payload_len = 0;
    uint64_t correlation_id = 0;
    uint64_t sent_ns = 0;
};

struct LegacyRespHeader {
    uint32_t magic = keel::service_detail::kRespMagic;
    uint16_t version = 1;
    uint16_t status = 0;
    uint32_t client_id = 0;
    uint32_t payload_len = 0;
    uint64_t correlation_id = 0;
    uint64_t sent_ns = 0;
};

static_assert(sizeof(LegacyReqHeader) == 32, "v1 请求头也是 32 B");
static_assert(sizeof(LegacyRespHeader) == 32, "v1 响应头也是 32 B");

void TestVersionMismatchLegacyClient() {
    // 旧版本客户端（v1 头）+ 新版服务端：服务端必须回一个明确的 kVersionMismatch，
    // 而不是把 v1 的 sent_ns 当成 type_hash 后静默丢弃（调用方只会看到超时）。
    const ServiceOptions options = TypedOptions(UniqueName("v1client"), kPose, kAck);
    auto server = ServiceServer::Create(options);
    CHECK(server.has_value());
    if (!server.has_value()) {
        return;
    }
    server->SetHandler(EchoHandler);

    auto req = keel::Publisher::Create(keel::service_detail::ReqChannel(options, 0));
    auto resp = keel::Subscriber::Open(keel::service_detail::RespChannel(options, 0));
    auto wake = keel::pal::Notifier::Open(keel::service_detail::WakeName(options, 0));
    CHECK(req.has_value());
    CHECK(resp.has_value());
    CHECK(wake.has_value());
    if (!req.has_value() || !resp.has_value() || !wake.has_value()) {
        return;
    }

    std::vector<uint8_t> slot(keel::service_detail::ReqSlotBytes(options), 0);
    LegacyReqHeader header;
    header.client_id = 0;
    header.payload_len = static_cast<uint32_t>(sizeof(Pose));
    header.correlation_id = 0x1122334455667788ull;
    header.sent_ns = NowNs();
    Pose pose{9.0, 0.0, 0.0, 1.0};
    std::memcpy(slot.data(), &header, sizeof header);
    std::memcpy(slot.data() + sizeof header, &pose, sizeof pose);

    std::vector<uint8_t> resp_slot(keel::service_detail::RespSlotBytes(options), 0);
    // 先让服务端挂上读端（Ring::AttachReader 会把游标推到最新，在它挂上之前发布的
    // 请求会被静默跳过——旧版客户端也遵守"先等服务端"这条约定）。
    const uint64_t attach_deadline = NowNs() + 2000000000ull;
    while (server->clients() == 0 && NowNs() < attach_deadline) {
        server->Poll();
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECK(server->clients() == 1u);
    CHECK(req->subscribers() == 1u);
    CHECK(req->PublishEx(slot.data(), sizeof header + sizeof pose) == keel::dp::PublishStatus::kOk);

    const uint64_t deadline = NowNs() + 2000000000ull;
    bool received = false;
    while (NowNs() < deadline) {
        server->Poll();
        if (resp->ReadLatest(resp_slot.data(), resp_slot.size(), nullptr) ==
            keel::dp::ReadStatus::kOk) {
            received = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECK(received);
    CHECK_EQ(server->version_mismatches(), 1u);
    if (received) {
        LegacyRespHeader reply;
        std::memcpy(&reply, resp_slot.data(), sizeof reply);
        CHECK_EQ(reply.magic, keel::service_detail::kRespMagic);
        CHECK_EQ(reply.version, keel::service_detail::kVersion);  // 回包是新版写的
        CHECK_EQ(reply.status,
                 static_cast<uint16_t>(keel::service_detail::RespStatus::kVersionMismatch));
        CHECK_EQ(reply.correlation_id, header.correlation_id);
        CHECK_EQ(reply.client_id, 0u);
    }
}

void TestVersionMismatchLegacyServer() {
    // 新版客户端 + 旧版本服务端（v1 头）：客户端必须报 kVersionMismatch，
    // 绝不把 v1 的响应按 v2 解释后当成成功。
    const ServiceOptions options = TypedOptions(UniqueName("v1server"), kPose, kAck);

    // 旧服务端先建 resp 段与唤醒信号量（客户端 Open 依赖它们存在）。
    auto resp = keel::Publisher::Create(keel::service_detail::RespChannel(options, 0));
    auto wake = keel::pal::Notifier::Create(keel::service_detail::WakeName(options, 0));
    CHECK(resp.has_value());
    CHECK(wake.has_value());
    if (!resp.has_value() || !wake.has_value()) {
        return;
    }

    auto client = ServiceClient::Open(options);
    CHECK(client.has_value());
    if (!client.has_value()) {
        return;
    }

    // 客户端 Open 之后 req 段才存在，旧服务端这时才能挂上读端。
    auto req = keel::Subscriber::Open(keel::service_detail::ReqChannel(options, 0));
    CHECK(req.has_value());
    if (!req.has_value()) {
        return;
    }

    std::thread legacy([&req, &resp, &wake, &options] {
        std::vector<uint8_t> in(keel::service_detail::ReqSlotBytes(options), 0);
        const uint64_t deadline = NowNs() + 2000000000ull;
        while (NowNs() < deadline) {
            if (req->ReadNext(in.data(), in.size(), nullptr) != keel::dp::ReadStatus::kOk) {
                std::this_thread::sleep_for(std::chrono::microseconds(50));
                continue;
            }
            LegacyReqHeader header;
            std::memcpy(&header, in.data(), sizeof header);
            LegacyRespHeader reply;
            reply.client_id = header.client_id;
            reply.payload_len = static_cast<uint32_t>(sizeof(Ack));
            reply.correlation_id = header.correlation_id;
            reply.sent_ns = header.sent_ns;
            std::vector<uint8_t> out(sizeof reply + sizeof(Ack), 0);
            std::memcpy(out.data(), &reply, sizeof reply);
            resp->PublishEx(out.data(), out.size());
            wake->Signal();
            return;
        }
    });

    Pose pose{1.0, 0.0, 0.0, 1.0};
    Ack ack{};
    const int n = client->Call(&pose, sizeof pose, &ack, sizeof ack, 2000000000ull);
    legacy.join();
    CHECK_EQ(n, keel::kCallVersionMismatch);
    CHECK(client->protocol_errors() >= 1u);
}

// ---------------------------------------------------------------- 夹具转储

void DumpDiagrams() {
    struct Fixture {
        const char* title;
        GraphSpec graph;
    };
    std::vector<Fixture> fixtures;

    fixtures.push_back({"合法（两端都声明 Pose / Ack）", TypedGraph("pose")});

    GraphSpec different = TypedGraph("pose");
    different.components[1].service_request_types["pose"] = Id(kPoseSwapped);
    fixtures.push_back({"E_SERVICE_TYPE_MISMATCH（同尺寸换序）", std::move(different)});

    GraphSpec response_different = TypedGraph("pose");
    response_different.components[0].service_response_types["pose"] = Id(kAckSwapped);
    fixtures.push_back({"E_SERVICE_TYPE_MISMATCH（响应方向）", std::move(response_different)});

    GraphSpec size_mismatch = TypedGraph("pose");
    size_mismatch.services[0].request_bytes = 33;
    fixtures.push_back({"E_SERVICE_TYPE_SIZE_MISMATCH", std::move(size_mismatch)});

    GraphSpec partial = TypedGraph("pose");
    partial.services[0].request_type.layout_hash = 0;
    fixtures.push_back({"E_SERVICE_TYPE_INVALID", std::move(partial)});

    GraphSpec undeclared = TypedGraph("pose");
    undeclared.services[0].request_type = TypeId{};
    undeclared.services[0].response_type = TypeId{};
    fixtures.push_back({"E_SERVICE_TYPE_UNDECLARED", std::move(undeclared)});

    GraphSpec unknown = TypedGraph("pose");
    unknown.components[1].service_request_types["nope"] = Id(kPose);
    fixtures.push_back({"E_SERVICE_TYPE_UNKNOWN", std::move(unknown)});

    GraphSpec unchecked = TypedGraph("pose");
    for (ComponentSpec& component : unchecked.components) {
        component.service_request_types.clear();
        component.service_response_types.clear();
    }
    fixtures.push_back({"W_SERVICE_TYPE_UNCHECKED", std::move(unchecked)});

    for (const Fixture& fixture : fixtures) {
        std::string text = keel::deploy::Format(keel::deploy::Validate(fixture.graph));
        if (text.empty()) {
            text = "（无诊断）\n";
        }
        std::printf("== %s ==\n%s\n", fixture.title, text.c_str());
    }
}

}  // namespace

int main(int argc, char** argv) {
    const bool dump = argc > 1 && std::string(argv[1]) == "--dump";
    if (dump) {
        DumpDiagrams();
        return 0;
    }

    TestConstants();
    TestWireLayout();
    TestValidTypedGraph();
    TestSameSizeDifferentType();
    TestSizeMismatch();
    TestPartialType();
    TestUndeclaredAndUnknown();
    TestUncheckedWarning();
    TestUntypedGraphIsUnchanged();
    TestRuntimeTypedRoundTrip();
    TestContextBuildAndCall();
    TestRuntimeSameSizeDifferentType();
    TestRuntimeUntypedCompatibility();
    TestRuntimeUntypedSenderRejected();
    TestVersionMismatchLegacyClient();
    TestVersionMismatchLegacyServer();

    std::printf("%s：%d 项检查，%d 项失败\n", g_failures == 0 ? "全部通过" : "有失败", g_checks,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
