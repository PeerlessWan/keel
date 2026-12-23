// deployment_test.cc —— 加载期校验的回归测试。
//
// 覆盖 docs/01-architecture.md §5.3 的每一条校验项：合法图零诊断、每个错误码各触发
// 一次并断言诊断里带具体名字、LET 历史深度的边界（jitter=20ms / period=10ms ->
// depth_min=3）与 LET 输入禁止 latest、环检测（A→B→A 与自环）、CPU 利用率数值。
//
// 退出码 0 表示全部通过。

#include "keel/deployment.h"
#include "keel/dp/ring.h"  // 内存池核算用真实段布局，测试独立核对 RequiredBytes

#include <cstdint>
#include <cstring>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string>
#include <utility>
#include <vector>

namespace {

using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
using keel::deploy::Delivery;
using keel::deploy::Diagnostic;
using keel::deploy::GraphSpec;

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

#define CHECK(expr) Check((expr), #expr, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

ChannelSpec Channel(std::string name, size_t payload_bytes = 64, size_t history = 4,
                    Delivery delivery = Delivery::kQueue, size_t subscribers = 1,
                    bool many = false) {
    ChannelSpec channel;
    channel.name = std::move(name);
    channel.payload_bytes = payload_bytes;
    channel.history = history;
    channel.delivery = delivery;
    channel.subscribers = subscribers;
    channel.many = many;
    return channel;
}

ComponentSpec Component(std::string name, std::string process, std::vector<std::string> inputs,
                        std::vector<std::string> outputs, double period_ms = 10.0,
                        double wcet_us = 1000.0, bool let = false, double jitter_bound_ms = 0.0) {
    ComponentSpec component;
    component.name = std::move(name);
    component.process = std::move(process);
    component.inputs = std::move(inputs);
    component.outputs = std::move(outputs);
    component.period_ms = period_ms;
    component.wcet_us = wcet_us;
    component.let = let;
    component.jitter_bound_ms = jitter_bound_ms;
    return component;
}

GraphSpec MakeGraph(std::vector<ChannelSpec> channels, std::vector<ComponentSpec> components,
                    double cpu_threshold = keel::deploy::kDefaultCpuThreshold) {
    GraphSpec graph;
    graph.channels = std::move(channels);
    graph.components = std::move(components);
    graph.cpu_threshold = cpu_threshold;
    return graph;
}

// 断言某个 code 恰好出现一次、级别正确，并且 message 里含全部指定片段。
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

// ---------------------------------------------------------------- 1. 合法图

void TestValidPipeline() {
    const GraphSpec graph = MakeGraph(
        {Channel("scan", 256, 4, Delivery::kQueue), Channel("track", 128, 4, Delivery::kQueue),
         Channel("cmd", 32, 4, Delivery::kQueue)},
        {Component("lidar", "ecu", {}, {"scan"}, 10.0, 1000.0),
         Component("tracker", "ecu", {"scan"}, {"track"}, 10.0, 2000.0),
         Component("planner", "ecu", {"track"}, {"cmd"}, 10.0, 3000.0),
         Component("actuator", "ecu", {"cmd"}, {}, 20.0, 1000.0)});
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    if (!diagnostics.empty()) {
        std::printf("合法三级管线出现了诊断：\n%s", keel::deploy::Format(diagnostics).c_str());
    }
    CHECK(diagnostics.empty());
    CHECK(!keel::deploy::HasError(diagnostics));
    CHECK(keel::deploy::Format(diagnostics).empty());
    // 0.1 + 0.2 + 0.3 + 0.05 = 0.65
    CHECK(std::fabs(keel::deploy::CoreUtilization(graph, "ecu") - 0.65) < 1e-9);
}

void TestEmptyGraph() {
    const GraphSpec graph = MakeGraph({}, {});
    CHECK(keel::deploy::Validate(graph).empty());
    CHECK(keel::deploy::CoreUtilization(graph, "nobody") == 0.0);
}

// ---------------------------------------------------------------- 2. 错误码

void TestMultiPublisher() {
    // 默认（many=false）下多发布者就是错误：既有行为，不能回退。
    const GraphSpec graph = MakeGraph({Channel("out")}, {Component("lidar", "ecu", {}, {"out"}),
                                                         Component("camera", "ecu", {}, {"out"}),
                                                         Component("fusion", "ecu", {"out"}, {})});
    ExpectCode(keel::deploy::Validate(graph), "E_MULTI_PUBLISHER", Diagnostic::Level::kError,
               __LINE__, {"out", "lidar", "camera"});

    // many=true 以前是一条"校验放行条"：ExpectNoError 把"图上允许、运行期不存在"
    // 固化成了规格。现在它是错误——多发布者没有实现，声明即拒绝（docs/44 §6）。
    GraphSpec many = graph;
    many.channels[0].many = true;
    const std::vector<Diagnostic> many_diagnostics = keel::deploy::Validate(many);
    ExpectCode(many_diagnostics, "E_MANY_UNSUPPORTED", Diagnostic::Level::kError, __LINE__,
               {"out", "many", "未实现", "单写者", "拆成多条通道", "Merger", "lidar", "camera"});
    CHECK(keel::deploy::HasError(many_diagnostics));

    // many=true 但**只有 1 个发布者**也要报错：many 本身就是"我要多发布者"的声明，
    // 而那个能力不存在。不能因为"当下只有一个写者"就放行——先过校验、再挂第二个
    // 发布者，正是这张图骗过 CI 门禁的方式。
    const GraphSpec single = MakeGraph({Channel("solo")}, {Component("lidar", "ecu", {}, {"solo"}),
                                                           Component("sink", "ecu", {"solo"}, {})});
    GraphSpec single_many = single;
    single_many.channels[0].many = true;
    const std::vector<Diagnostic> single_diagnostics = keel::deploy::Validate(single_many);
    ExpectCode(single_diagnostics, "E_MANY_UNSUPPORTED", Diagnostic::Level::kError, __LINE__,
               {"solo", "many", "未实现", "拆成多条通道", "1 个发布者"});
    CHECK(keel::deploy::HasError(single_diagnostics));

    // 去掉 many 之后又是一张干净的图：证明拒绝来自"声明本身"，不是通道/组件布局。
    ExpectNoError(keel::deploy::Validate(single), __LINE__);
}

void TestNoPublisher() {
    const GraphSpec graph =
        MakeGraph({Channel("orphan")}, {Component("planner", "ecu", {"orphan"}, {})});
    ExpectCode(keel::deploy::Validate(graph), "E_NO_PUBLISHER", Diagnostic::Level::kError, __LINE__,
               {"planner", "orphan"});
}

void TestUnknownChannel() {
    // 输入侧引用了不存在的通道
    const GraphSpec input_side =
        MakeGraph({Channel("real")},
                  {Component("a", "ecu", {}, {"real"}), Component("b", "ecu", {"ghost"}, {})});
    ExpectCode(keel::deploy::Validate(input_side), "E_UNKNOWN_CHANNEL", Diagnostic::Level::kError,
               __LINE__, {"ghost", "组件 \"b\""});

    // 输出侧引用了不存在的通道
    const GraphSpec output_side =
        MakeGraph({Channel("real")}, {Component("c", "ecu", {}, {"ghost_out"})});
    ExpectCode(keel::deploy::Validate(output_side), "E_UNKNOWN_CHANNEL", Diagnostic::Level::kError,
               __LINE__, {"ghost_out", "组件 \"c\""});

    // 投递语义要求引用了不存在的通道
    GraphSpec requirement = MakeGraph({Channel("real")}, {Component("d", "ecu", {"real"}, {})});
    requirement.components[0].input_delivery["nope"] = Delivery::kLatest;
    ExpectCode(keel::deploy::Validate(requirement), "E_UNKNOWN_CHANNEL", Diagnostic::Level::kError,
               __LINE__, {"nope", "组件 \"d\""});
}

void TestDuplicateChannel() {
    const GraphSpec graph = MakeGraph({Channel("scan", 256, 4), Channel("scan", 256, 8)}, {});
    ExpectCode(keel::deploy::Validate(graph), "E_DUPLICATE_CHANNEL", Diagnostic::Level::kError,
               __LINE__, {"scan", "第 1 项与第 2 项"});
}

void TestDuplicateComponent() {
    const GraphSpec cross_process = MakeGraph({}, {Component("detector", "perception", {}, {}),
                                                   Component("detector", "control", {}, {})});
    ExpectCode(keel::deploy::Validate(cross_process), "E_DUPLICATE_COMPONENT",
               Diagnostic::Level::kError, __LINE__, {"detector", "perception", "control"});

    const GraphSpec same_process = MakeGraph({}, {Component("detector", "perception", {}, {}),
                                                  Component("detector", "perception", {}, {})});
    ExpectCode(keel::deploy::Validate(same_process), "E_DUPLICATE_COMPONENT",
               Diagnostic::Level::kError, __LINE__, {"detector", "perception"});
}

void TestDeliveryMismatch() {
    // 通道声明 latest，订阅者要求 queue
    GraphSpec conflicting = MakeGraph(
        {Channel("cmd", 32, 4, Delivery::kLatest)},
        {Component("planner", "ecu", {}, {"cmd"}), Component("controller", "ecu", {"cmd"}, {})});
    conflicting.components[1].input_delivery["cmd"] = Delivery::kQueue;
    ExpectCode(keel::deploy::Validate(conflicting), "E_DELIVERY_MISMATCH",
               Diagnostic::Level::kError, __LINE__, {"cmd", "组件 \"controller\""});

    // 两端一致时不报
    GraphSpec aligned = MakeGraph(
        {Channel("cmd", 32, 4, Delivery::kQueue)},
        {Component("planner", "ecu", {}, {"cmd"}), Component("controller", "ecu", {"cmd"}, {})});
    aligned.components[1].input_delivery["cmd"] = Delivery::kQueue;
    ExpectNoError(keel::deploy::Validate(aligned), __LINE__);
}

void TestInvalidTiming() {
    const GraphSpec zero_period = MakeGraph({}, {Component("stuck", "rt", {}, {}, 0.0, 1000.0)});
    ExpectCode(keel::deploy::Validate(zero_period), "E_INVALID_TIMING", Diagnostic::Level::kError,
               __LINE__, {"stuck", "period_ms=0"});

    const GraphSpec negative_wcet =
        MakeGraph({}, {Component("bad_wcet", "rt", {}, {}, 10.0, -1.0)});
    ExpectCode(keel::deploy::Validate(negative_wcet), "E_INVALID_TIMING", Diagnostic::Level::kError,
               __LINE__, {"bad_wcet", "wcet_us=-1"});

    const GraphSpec negative_jitter =
        MakeGraph({Channel("scan", 256, 4)},
                  {Component("lidar", "ecu", {}, {"scan"}),
                   Component("tracker", "ecu", {"scan"}, {}, 10.0, 1000.0, true, -5.0)});
    ExpectCode(keel::deploy::Validate(negative_jitter), "E_INVALID_TIMING",
               Diagnostic::Level::kError, __LINE__, {"tracker", "jitter_bound_ms=-5"});
}

// ---------------------------------------------------------------- 3. LET 边界

void TestLetHistory() {
    // depth_min = ceil(jitter / source_period) + 1
    CHECK(keel::deploy::LetDepthMin(20.0, 10.0) == static_cast<size_t>(3));
    CHECK(keel::deploy::LetDepthMin(20.0, 20.0) == static_cast<size_t>(2));
    CHECK(keel::deploy::LetDepthMin(5.0, 10.0) == static_cast<size_t>(2));  // ceil(0.5) = 1
    CHECK(keel::deploy::LetDepthMin(0.0, 10.0) == static_cast<size_t>(1));
    CHECK(keel::deploy::LetDepthMin(20.0, 0.0) == static_cast<size_t>(0));  // 无法推导

    // 装配取整：数据面环要求槽数是 2 的幂
    CHECK(keel::deploy::RoundUpPow2(0) == static_cast<size_t>(1));
    CHECK(keel::deploy::RoundUpPow2(1) == static_cast<size_t>(1));
    CHECK(keel::deploy::RoundUpPow2(3) == static_cast<size_t>(4));
    CHECK(keel::deploy::RoundUpPow2(4) == static_cast<size_t>(4));
    CHECK(keel::deploy::RoundUpPow2(5) == static_cast<size_t>(8));
    CHECK(keel::deploy::RoundUpPow2(std::numeric_limits<size_t>::max()) == static_cast<size_t>(0));

    // 源 10 ms 一帧，LET 输入允许 20 ms 抖动 -> depth_min = 3
    const auto make_graph = [](size_t history) {
        return MakeGraph({Channel("scan", 256, history, Delivery::kQueue)},
                         {Component("lidar", "ecu", {}, {"scan"}),
                          Component("tracker", "ecu", {"scan"}, {}, 10.0, 1000.0, true, 20.0)});
    };
    ExpectCode(keel::deploy::Validate(make_graph(2)), "E_LET_HISTORY_TOO_SHALLOW",
               Diagnostic::Level::kError, __LINE__,
               {"tracker", "scan", "history=2", "depth_min=3", "jitter_bound=20",
                "source_period=10", "向上取整到 4"});
    ExpectNoError(keel::deploy::Validate(make_graph(3)), __LINE__);  // 边界恰好够
    ExpectNoError(keel::deploy::Validate(make_graph(4)), __LINE__);

    // 源周期变成 20 ms：同样的 20 ms 抖动只需要 2 帧
    const auto make_slow_source = [](size_t history) {
        return MakeGraph({Channel("scan", 256, history, Delivery::kQueue)},
                         {Component("lidar", "ecu", {}, {"scan"}, 20.0, 1000.0),
                          Component("tracker", "ecu", {"scan"}, {}, 10.0, 1000.0, true, 20.0)});
    };
    ExpectCode(keel::deploy::Validate(make_slow_source(1)), "E_LET_HISTORY_TOO_SHALLOW",
               Diagnostic::Level::kError, __LINE__, {"scan", "depth_min=2"});
    ExpectNoError(keel::deploy::Validate(make_slow_source(2)), __LINE__);

    // 无抖动时 latest(1) 就够：回溯窗口为空，只需 t 时刻那一帧
    ExpectNoError(keel::deploy::Validate(MakeGraph(
                      {Channel("scan", 256, 1, Delivery::kQueue)},
                      {Component("lidar", "ecu", {}, {"scan"}),
                       Component("tracker", "ecu", {"scan"}, {}, 10.0, 1000.0, true, 0.0)})),
                  __LINE__);

    // jitter_bound 只对 LET 组件有意义：非 LET 组件不受历史深度约束
    ExpectNoError(keel::deploy::Validate(MakeGraph(
                      {Channel("scan", 256, 1, Delivery::kQueue)},
                      {Component("lidar", "ecu", {}, {"scan"}),
                       Component("filter", "ecu", {"scan"}, {}, 10.0, 1000.0, false, 20.0)})),
                  __LINE__);
}

void TestLetDeliveryLatest() {
    // LET 输入必须是 queue：latest 写者在写入时即覆盖旧帧，history 声明形同虚设。
    const GraphSpec latest =
        MakeGraph({Channel("scan", 256, 4, Delivery::kLatest)},
                  {Component("lidar", "ecu", {}, {"scan"}),
                   Component("tracker", "ecu", {"scan"}, {}, 10.0, 1000.0, true, 20.0)});
    ExpectCode(keel::deploy::Validate(latest), "E_LET_DELIVERY_LATEST", Diagnostic::Level::kError,
               __LINE__, {"scan", "tracker", "kLatest"});

    // 同一条边改成 queue 后通过
    GraphSpec queue = latest;
    queue.channels[0].delivery = Delivery::kQueue;
    CHECK(!keel::deploy::HasError(keel::deploy::Validate(queue)));

    // 非 LET 组件用 latest 是合法的（低延迟链路）
    const GraphSpec non_let =
        MakeGraph({Channel("scan", 256, 4, Delivery::kLatest)},
                  {Component("lidar", "ecu", {}, {"scan"}),
                   Component("filter", "ecu", {"scan"}, {}, 10.0, 1000.0, false, 20.0)});
    CHECK(keel::deploy::Validate(non_let).empty());

    // latest 与深度不足是两个独立根因，同时成立时各报一次
    const GraphSpec both =
        MakeGraph({Channel("scan", 256, 2, Delivery::kLatest)},
                  {Component("lidar", "ecu", {}, {"scan"}),
                   Component("tracker", "ecu", {"scan"}, {}, 10.0, 1000.0, true, 20.0)});
    const std::vector<Diagnostic> both_diagnostics = keel::deploy::Validate(both);
    ExpectCode(both_diagnostics, "E_LET_DELIVERY_LATEST", Diagnostic::Level::kError, __LINE__,
               {"scan", "tracker"});
    ExpectCode(both_diagnostics, "E_LET_HISTORY_TOO_SHALLOW", Diagnostic::Level::kError, __LINE__,
               {"scan", "tracker"});
}

// ---------------------------------------------------------------- 4. 环

void TestCycle() {
    // A -> B -> A
    const GraphSpec cycle =
        MakeGraph({Channel("ab"), Channel("ba")},
                  {Component("A", "ecu", {"ba"}, {"ab"}), Component("B", "ecu", {"ab"}, {"ba"})});
    ExpectCode(keel::deploy::Validate(cycle), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"A", "B", " -> "});

    // 自环同样是环
    const GraphSpec self_loop =
        MakeGraph({Channel("loop")}, {Component("self", "ecu", {"loop"}, {"loop"})});
    ExpectCode(keel::deploy::Validate(self_loop), "E_CYCLE", Diagnostic::Level::kError, __LINE__,
               {"self"});

    // 菱形 DAG 不是环
    const GraphSpec diamond =
        MakeGraph({Channel("ab"), Channel("ac"), Channel("bd"), Channel("cd")},
                  {Component("A", "ecu", {}, {"ab", "ac"}), Component("B", "ecu", {"ab"}, {"bd"}),
                   Component("C", "ecu", {"ac"}, {"cd"}), Component("D", "ecu", {"bd", "cd"}, {})});
    ExpectNoError(keel::deploy::Validate(diamond), __LINE__);
}

// ---------------------------------------------------------------- 5. CPU / 内存池

void TestCoreUtilization() {
    const GraphSpec graph =
        MakeGraph({}, {Component("half", "a", {}, {}, 10.0, 5000.0),     // 100 Hz × 5 ms = 0.5
                       Component("quarter", "a", {}, {}, 10.0, 2500.0),  // 0.25
                       Component("other", "b", {}, {}, 10.0, 1000.0)});  // 0.1
    CHECK(std::fabs(keel::deploy::CoreUtilization(graph, "a") - 0.75) < 1e-12);
    CHECK(std::fabs(keel::deploy::CoreUtilization(graph, "b") - 0.1) < 1e-12);
    CHECK(keel::deploy::CoreUtilization(graph, "missing") == 0.0);

    const GraphSpec single = MakeGraph({}, {Component("half", "a", {}, {}, 10.0, 5000.0)});
    CHECK(std::fabs(keel::deploy::CoreUtilization(single, "a") - 0.5) < 1e-12);
}

void TestCpuOverrun() {
    const GraphSpec hot = MakeGraph({}, {Component("hot", "rt", {}, {}, 10.0, 9500.0)});
    ExpectCode(keel::deploy::Validate(hot), "E_CPU_OVERRUN", Diagnostic::Level::kError, __LINE__,
               {"rt", "95%"});

    // 恰好 90% 不算超（阈值是严格大于）
    const GraphSpec edge = MakeGraph({}, {Component("edge", "rt", {}, {}, 10.0, 9000.0)});
    ExpectNoError(keel::deploy::Validate(edge), __LINE__);
    CHECK(std::fabs(keel::deploy::CoreUtilization(edge, "rt") - 0.9) < 1e-12);

    // 阈值可覆盖
    const GraphSpec custom = MakeGraph({}, {Component("half", "rt", {}, {}, 10.0, 6000.0)}, 0.5);
    ExpectCode(keel::deploy::Validate(custom), "E_CPU_OVERRUN", Diagnostic::Level::kError, __LINE__,
               {"rt", "60%", "50%"});
}

void TestPool() {
    GraphSpec graph = MakeGraph({Channel("scan", 256, 4, Delivery::kQueue, 2)},
                                {Component("lidar", "perception", {}, {"scan"}),
                                 Component("tracker", "perception", {"scan"}, {})});
    // 真实段布局：读者页、标记页、载荷页都按 4096 对齐。
    // depth=4、payload=256、读者=WithDebugReaders(2)=4 → 28672 B。
    // 旧公式 history × payload × subscribers = 4×256×2 = 2048 B，低估一个数量级。
    const size_t segment = keel::dp::Ring::RequiredBytes(4, 256, keel::dp::WithDebugReaders(2));
    CHECK(segment == static_cast<size_t>(28672));
    const std::string need = std::to_string(segment);

    graph.process_pool_bytes["perception"] = segment - 1;
    ExpectCode(keel::deploy::Validate(graph), "E_POOL_TOO_SMALL", Diagnostic::Level::kError,
               __LINE__, {"perception", "scan", need.c_str()});

    // 旧公式算出的 2048 B 在真实布局下远远不够：必须继续报错，不能静默放行。
    graph.process_pool_bytes["perception"] = 2048;
    ExpectCode(keel::deploy::Validate(graph), "E_POOL_TOO_SMALL", Diagnostic::Level::kError,
               __LINE__, {"perception", "scan", "28672"});

    graph.process_pool_bytes["perception"] = segment;  // 正好够
    ExpectNoError(keel::deploy::Validate(graph), __LINE__);

    graph.process_pool_bytes["perception"] = segment * 2;
    ExpectNoError(keel::deploy::Validate(graph), __LINE__);
}

// 已知低估的复现：payload=64 B、history=8、16 个订阅者的通道。
//   真实段按页对齐：读者 18 页后标记/载荷再对齐，合计 86016 B。
//   旧公式 = 8 × 64 × 16 = 8192 B
// 预算（budget_test [2]）与加载期校验必须对同一条通道给出同一个数字。
void TestPoolMatchesRealLayout() {
    const size_t segment = keel::dp::Ring::RequiredBytes(8, 64, keel::dp::WithDebugReaders(16));
    CHECK(segment == static_cast<size_t>(86016));
    CHECK(segment > static_cast<size_t>(8192) * 10);  // 旧公式 8192 B，真实段约 10.5 倍
    CHECK(segment < static_cast<size_t>(8192) * 11);

    GraphSpec graph = MakeGraph({Channel("wide_fanout", 64, 8, Delivery::kQueue, 16)},
                                {Component("camera", "perception", {}, {"wide_fanout"})});
    graph.process_pool_bytes["perception"] = 8192;  // 旧公式的答案
    ExpectCode(keel::deploy::Validate(graph), "E_POOL_TOO_SMALL", Diagnostic::Level::kError,
               __LINE__, {"wide_fanout", "86016"});

    graph.process_pool_bytes["perception"] = segment;
    ExpectNoError(keel::deploy::Validate(graph), __LINE__);
}

// ---------------------------------------------------------------- 6. 警告

void TestWarnings() {
    const GraphSpec unused = MakeGraph({Channel("unused", 64, 1, Delivery::kQueue)}, {});
    const std::vector<Diagnostic> unused_diagnostics = keel::deploy::Validate(unused);
    ExpectCode(unused_diagnostics, "W_CHANNEL_UNUSED", Diagnostic::Level::kWarning, __LINE__,
               {"unused"});
    CHECK(!keel::deploy::HasError(unused_diagnostics));
    CHECK(Contains(keel::deploy::Format(unused_diagnostics), "WARNING W_CHANNEL_UNUSED"));

    const GraphSpec dangling = MakeGraph({Channel("dead", 64, 1, Delivery::kQueue)},
                                         {Component("producer", "ecu", {}, {"dead"})});
    const std::vector<Diagnostic> dangling_diagnostics = keel::deploy::Validate(dangling);
    ExpectCode(dangling_diagnostics, "W_CHANNEL_UNCONSUMED", Diagnostic::Level::kWarning, __LINE__,
               {"dead", "producer"});
    CHECK(!keel::deploy::HasError(dangling_diagnostics));
}

void TestTypeWatchdogAndServiceBudget() {
    GraphSpec half = MakeGraph({Channel("frames")}, {Component("cam", "ecu", {}, {"frames"})});
    half.channels[0].type.layout_hash = 1;
    ExpectCode(keel::deploy::Validate(half), "E_TYPE_INVALID", Diagnostic::Level::kError, __LINE__,
               {"frames"});

    GraphSpec undeclared = MakeGraph({Channel("frames")}, {Component("cam", "ecu", {}, {"frames"})});
    keel::deploy::TypeId expected;
    expected.layout_hash = 1;
    expected.size = 64;
    expected.name = "Frame";
    undeclared.components[0].output_types["frames"] = expected;
    ExpectCode(keel::deploy::Validate(undeclared), "E_TYPE_UNDECLARED", Diagnostic::Level::kError,
               __LINE__, {"frames", "Frame"});

    GraphSpec unknown =
        MakeGraph({Channel("frames"), Channel("other")}, {Component("cam", "ecu", {}, {"frames"})});
    unknown.components[0].output_types["other"] = expected;
    ExpectCode(keel::deploy::Validate(unknown), "E_TYPE_UNKNOWN_PORT", Diagnostic::Level::kError,
               __LINE__, {"other"});

    GraphSpec dog = MakeGraph({Channel("frames")}, {Component("cam", "ecu", {}, {"frames"})});
    dog.watchdog.enabled = true;
    ExpectCode(keel::deploy::Validate(dog), "E_WATCHDOG_TIMEOUT", Diagnostic::Level::kError,
               __LINE__, {"timeout_ns=0"});

    GraphSpec slow = MakeGraph({Channel("frames")},
                               {Component("srv", "ecu", {}, {"frames"}, 10.0),
                                Component("cli", "ecu", {"frames"}, {}, 10.0)});
    keel::deploy::ServiceSpec service;
    service.name = "pose";
    service.server = "srv";
    service.clients = {"cli"};
    service.request_bytes = 16;
    service.response_bytes = 16;
    service.timeout_ns = 20000000ull;
    slow.services.push_back(service);
    ExpectCode(keel::deploy::Validate(slow), "E_GRAPH_SERVICE_TIMEOUT", Diagnostic::Level::kError,
               __LINE__, {"pose", "cli"});

    keel::dp::Ring ring(4, 16, 1);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());
    uint8_t full[16];
    uint8_t short_frame[8];
    uint8_t out[16];
    std::memset(full, 0x22, sizeof(full));
    std::memset(short_frame, 0x11, sizeof(short_frame));
    CHECK(ring.Publish(full, sizeof(full), keel::dp::Overwrite::kAllow) ==
          keel::dp::PublishStatus::kOk);
    CHECK(ring.Publish(short_frame, sizeof(short_frame), keel::dp::Overwrite::kAllow) ==
          keel::dp::PublishStatus::kOk);
    uint64_t seq = 0;
    CHECK(ring.ReadNext(*reader, out, sizeof(out), &seq) == keel::dp::ReadStatus::kOk);
    CHECK(ring.ReadNext(*reader, out, sizeof(out), &seq) == keel::dp::ReadStatus::kOk);
    CHECK(out[0] == 0x11);
    CHECK(out[7] == 0x11);
    CHECK(out[8] == 0);
    CHECK(out[15] == 0);
}

void TestMergeFromValidate() {
    ChannelSpec lidar = Channel("lidar", 64, 4, Delivery::kQueue, 2);
    ChannelSpec camera = Channel("camera", 64, 4, Delivery::kQueue, 2);
    ChannelSpec fused = Channel("fused", 16 + 2 * 64, 4, Delivery::kLatest, 1);
    fused.merge_from = {"lidar", "camera"};
    const GraphSpec ok = MakeGraph(
        {lidar, camera, fused},
        {Component("lidar_pub", "ecu", {}, {"lidar"}), Component("camera_pub", "ecu", {}, {"camera"}),
         Component("fusion", "ecu", {"fused"}, {})});
    ExpectNoError(keel::deploy::Validate(ok), __LINE__);

    GraphSpec with_pub = ok;
    with_pub.components.push_back(Component("other", "ecu", {}, {"fused"}));
    ExpectCode(keel::deploy::Validate(with_pub), "E_MERGE_PUBLISHER", Diagnostic::Level::kError,
               __LINE__, {"fused"});

    GraphSpec bad_layout = ok;
    bad_layout.channels[2].payload_bytes = 64;
    ExpectCode(keel::deploy::Validate(bad_layout), "E_MERGE_LAYOUT", Diagnostic::Level::kError,
               __LINE__, {"fused"});
}

void TestSubscriberCapacityAndEmptyProcess() {
    const GraphSpec tight =
        MakeGraph({Channel("scan", 64, 4, Delivery::kQueue, 1)},
                  {Component("lidar", "ecu", {}, {"scan"}), Component("a", "ecu", {"scan"}, {}),
                   Component("b", "ecu", {"scan"}, {})});
    ExpectCode(keel::deploy::Validate(tight), "E_SUBSCRIBER_CAPACITY", Diagnostic::Level::kError,
               __LINE__, {"scan", "subscribers"});

    GraphSpec empty_process =
        MakeGraph({Channel("scan")}, {Component("lidar", "", {}, {"scan"})});
    ExpectCode(keel::deploy::Validate(empty_process), "E_COMPONENT_PROCESS_EMPTY",
               Diagnostic::Level::kError, __LINE__, {"lidar", "process"});
}

}  // namespace

int main() {
    TestValidPipeline();
    TestEmptyGraph();
    TestMultiPublisher();
    TestNoPublisher();
    TestUnknownChannel();
    TestDuplicateChannel();
    TestDuplicateComponent();
    TestDeliveryMismatch();
    TestInvalidTiming();
    TestLetHistory();
    TestLetDeliveryLatest();
    TestCycle();
    TestCoreUtilization();
    TestCpuOverrun();
    TestPool();
    TestPoolMatchesRealLayout();
    TestWarnings();
    TestTypeWatchdogAndServiceBudget();
    TestMergeFromValidate();
    TestSubscriberCapacityAndEmptyProcess();

    if (g_failures != 0) {
        std::printf("%s 项检查中有 %s 项失败\n", std::to_string(g_checks).c_str(),
                    std::to_string(g_failures).c_str());
        return 1;
    }
    std::printf("全部 %s 项检查通过\n", std::to_string(g_checks).c_str());
    return 0;
}
