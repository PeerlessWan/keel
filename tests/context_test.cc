// context_test.cc —— Context / ComponentContext 的加载期校验与数据面测试。
//
// 这个测试要证明的不是"能拿到指针"，而是 Context 层的四条承诺：
//
//   1. 单一事实来源：ChannelOptions 只能从 GraphSpec 推导（payload/depth/读者上限/
//      投递语义各一条断言），组件代码不写 ChannelOptions；
//   2. 拼写错误在 Build 阶段失败：严格模式（PortAccess 清单）把代码里的名字带进
//      Build，错一个字符就返回 nullopt，错误信息列出可用通道；
//   3. Validate 与装配不分叉：每一类图错误都同时被 deploy::Validate 与
//      Context::Build 拒绝，Build 的错误字符串包含 Validate 的每个 error code；
//   4. 类型在加载期校验：同尺寸不同布局（Sample 的字段换序）也会被
//      E_TYPE_MISMATCH 拒绝，而不是运行期读垃圾。
//
//   5. 组件运行期能力（2026-12-15 晚补齐，每项一个用例）：`ctx.Loan` 零拷贝写、
//      `ctx.ReportHealth` 心跳、`ctx.Counter/Gauge` 指标前缀、`ctx.ShouldAbort`
//      停止信号（真的能停 `Executor::Run`）、`ctx.Get<T>` 类型化借用。
//
// 另外覆盖：W_CHANNEL_UNCONSUMED / W_CHANNEL_UNUSED 警告保留、两个进程各自 Build
// 同一份 spec 后通道对接、参数版本语义与直接 ParamSet 一致、Build 失败时段的清理。
//
// 退出码 0 表示全部通过。

#include "keel/context.h"

#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/executor.h"
#include "keel/health.h"
#include "keel/idl.h"
#include "keel/metrics.h"
#include "keel/pal/clock.h"
#include "keel/param.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using keel::ChannelOptions;
using keel::ComponentContext;
using keel::Context;
using keel::Delivery;
using keel::ParamSet;
using keel::PortAccess;
using keel::PortDirection;
using keel::Publisher;
using keel::Subscriber;
using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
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

// ---------------------------------------------------------------- 测试类型

/// 线格式：16 B，两个字段。Sample 与 SampleSwapped 的尺寸完全相同、布局不同，
/// 用来证明类型校验不是"只比 payload_bytes"。
struct Sample {
    uint64_t seq = 0;
    uint64_t stamp_ns = 0;
};
static_assert(sizeof(Sample) == 16, "Sample 必须是 16 B");
static_assert(keel::idl::IsZeroCopySafe<Sample>(), "Sample 必须能零拷贝直读");

constexpr keel::idl::FieldDesc kSampleFields[] = {
    KEEL_FIELD(Sample, seq),
    KEEL_FIELD(Sample, stamp_ns),
};
constexpr keel::idl::TypeDesc kSampleType =
    keel::idl::MakeTypeDesc<Sample>("Sample", kSampleFields, 2);
static_assert(kSampleType.size == sizeof(Sample), "TypeDesc::size 必须等于 sizeof(Sample)");

/// 同尺寸、字段换序。类型名故意也叫 "Sample"：两边的差异只在布局，不在名字，
/// 这样测试抓的是布局哈希，而不是"名字不同所以哈希不同"。
struct SampleSwapped {
    uint64_t stamp_ns = 0;
    uint64_t seq = 0;
};
static_assert(sizeof(SampleSwapped) == sizeof(Sample), "两个类型必须同尺寸");
static_assert(keel::idl::IsZeroCopySafe<SampleSwapped>(), "SampleSwapped 必须能零拷贝直读");

constexpr keel::idl::FieldDesc kSampleSwappedFields[] = {
    KEEL_FIELD(SampleSwapped, stamp_ns),
    KEEL_FIELD(SampleSwapped, seq),
};
constexpr keel::idl::TypeDesc kSampleSwappedType =
    keel::idl::MakeTypeDesc<SampleSwapped>("Sample", kSampleSwappedFields, 2);
static_assert(kSampleSwappedType.size == kSampleType.size, "两个类型必须同尺寸");
static_assert(kSampleSwappedType.layout_hash != kSampleType.layout_hash,
              "字段换序必须改变 layout_hash，否则类型校验挡不住同尺寸错配");

// ---------------------------------------------------------------- 构造辅助

/// 每次生成唯一名字：段名就是通道名，测试之间、并发测试进程之间都不能撞。
std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    return std::string("keel_ctx_") + tag + "_" +
           std::to_string(static_cast<uint64_t>(::getpid())) + "_" + std::to_string(counter);
}

ChannelSpec MakeChannel(const std::string& name, const keel::idl::TypeDesc& type, size_t history,
                        keel::deploy::Delivery delivery, size_t subscribers, bool many = false) {
    ChannelSpec channel;
    channel.name = name;
    keel::SetChannelType(channel, type);
    channel.history = history;
    channel.delivery = delivery;
    channel.subscribers = subscribers;
    channel.many = many;
    return channel;
}

ComponentSpec MakeComponent(std::string name, std::string process, std::vector<std::string> inputs,
                            std::vector<std::string> outputs) {
    ComponentSpec component;
    component.name = std::move(name);
    component.process = std::move(process);
    component.inputs = std::move(inputs);
    component.outputs = std::move(outputs);
    component.period_ms = 10.0;
    component.wcet_us = 100.0;
    return component;
}

/// 让组件对它的每个端口声明期望类型（测试里所有通道都是 kSampleType）。
void ExpectAllPorts(ComponentSpec* component, const keel::idl::TypeDesc& type) {
    const keel::deploy::TypeId id = keel::TypeIdFrom(type);
    for (const std::string& name : component->inputs) {
        component->input_types[name] = id;
    }
    for (const std::string& name : component->outputs) {
        component->output_types[name] = id;
    }
}

/// 从图里生成代码侧访问清单（正常情况下应该与图完全一致）。
std::vector<PortAccess> PortsFor(const GraphSpec& graph, const std::string& process) {
    std::vector<PortAccess> ports;
    for (const ComponentSpec& component : graph.components) {
        if (component.process != process) {
            continue;
        }
        for (const std::string& name : component.inputs) {
            ports.push_back(PortAccess{component.name, name, PortDirection::kInput});
        }
        for (const std::string& name : component.outputs) {
            ports.push_back(PortAccess{component.name, name, PortDirection::kOutput});
        }
    }
    return ports;
}

keel::dp::ReadStatus ReadUntil(Subscriber& subscriber, void* out, size_t len, int attempts) {
    for (int i = 0; i < attempts; ++i) {
        const keel::dp::ReadStatus status = subscriber.Read(out, len);
        if (status != keel::dp::ReadStatus::kEmpty) {
            return status;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return keel::dp::ReadStatus::kEmpty;
}

/// 三条通道、两组件的部署图：sensor -> raw -> filter -> filtered -> sink。
GraphSpec MakePipeline(const std::string& process, const std::string& raw,
                       const std::string& filtered) {
    GraphSpec graph;
    graph.channels = {
        MakeChannel(raw, kSampleType, 3, keel::deploy::Delivery::kQueue, 1),
        MakeChannel(filtered, kSampleType, 4, keel::deploy::Delivery::kQueue, 1),
    };
    ComponentSpec sensor = MakeComponent("sensor", process, {}, {raw});
    ComponentSpec filter = MakeComponent("filter", process, {raw}, {filtered});
    ComponentSpec sink = MakeComponent("sink", process, {filtered}, {});
    ExpectAllPorts(&sensor, kSampleType);
    ExpectAllPorts(&filter, kSampleType);
    ExpectAllPorts(&sink, kSampleType);
    graph.components = {sensor, filter, sink};
    return graph;
}

// ---------------------------------------------------------------- 1. 三组件两通道

void TestThreeComponentsTwoChannels() {
    std::printf("[case] 3 components / 2 channels：Build -> 按名字取通道 -> 数据能通\n");
    const std::string raw = UniqueName("raw");
    const std::string filtered = UniqueName("filtered");
    const GraphSpec graph = MakePipeline("p1", raw, filtered);

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p1", PortsFor(graph, "p1"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    CHECK(error.empty());
    CHECK(context->process_name() == "p1");
    CHECK(context->diagnostics().empty());
    CHECK(context->For("missing") == nullptr);
    CHECK(context->For("sensor") != nullptr);

    // ---- 单一事实来源：ChannelOptions 的每个字段都能从 ChannelSpec 推出来 ----
    const ChannelOptions options = keel::ChannelOptionsFrom(graph.channels[0]);
    CHECK(options.name == raw);
    CHECK(options.payload_bytes == sizeof(Sample));
    CHECK(options.depth == 4);  // history=3 向上取整到 2 的幂
    CHECK(options.max_subscribers == 1);
    CHECK(options.delivery == keel::Delivery::kQueue);
    // lease_timeout_ns 没有 GraphSpec 来源，必须保持 ChannelOptions 的默认值。
    CHECK(options.lease_timeout_ns == ChannelOptions{}.lease_timeout_ns);

    ComponentContext* sensor = context->For("sensor");
    ComponentContext* filter = context->For("filter");
    ComponentContext* sink = context->For("sink");
    CHECK(sensor != nullptr && filter != nullptr && sink != nullptr);
    if (sensor == nullptr || filter == nullptr || sink == nullptr) {
        return;
    }
    CHECK(std::string(sensor->ComponentName()) == "sensor");
    const uint64_t first_now = sensor->NowNs();
    const uint64_t second_now = sensor->NowNs();
    CHECK(first_now != 0);
    CHECK(second_now >= first_now);  // 同一单调时间轴，不倒退

    // Build 已经建好段：同一通道不能再次 Create（证明"运行期不会因为建段才失败"）。
    CHECK(!Publisher::Create(options).has_value());

    // ---- 访问限制：只能访问本组件在 GraphSpec 里声明的端口 ----
    CHECK(sensor->Publish(raw.c_str()) != nullptr);
    CHECK(sensor->Publish(filtered.c_str()) == nullptr);
    CHECK(sensor->AccessErrors() == 1);
    CHECK(Contains(sensor->LastError(), filtered));
    CHECK(Contains(sensor->LastError(), raw));  // 错误里列出可用输出通道
    // 成功访问清空 LastError，失败计数保留。
    CHECK(sensor->Publish(raw.c_str()) != nullptr);
    CHECK(sensor->LastError().empty());
    CHECK(sensor->AccessErrors() == 1);

    Publisher* raw_out = sensor->Publish(raw.c_str());
    Subscriber* raw_in = filter->Subscribe(raw.c_str());
    Publisher* filtered_out = filter->Publish(filtered.c_str());
    Subscriber* filtered_in = sink->Subscribe(filtered.c_str());
    CHECK(raw_out != nullptr && raw_in != nullptr && filtered_out != nullptr &&
          filtered_in != nullptr);
    if (raw_out == nullptr || raw_in == nullptr || filtered_out == nullptr ||
        filtered_in == nullptr) {
        return;
    }

    Sample first;
    first.seq = 7;
    first.stamp_ns = 12345;
    CHECK(raw_out->Publish(&first, sizeof(first)));

    Sample got;
    const keel::dp::ReadStatus status = ReadUntil(*raw_in, &got, sizeof(got), 100);
    CHECK(status == keel::dp::ReadStatus::kOk);
    CHECK(got.seq == 7);
    CHECK(got.stamp_ns == 12345);

    got.stamp_ns += 1;
    CHECK(filtered_out->Publish(&got, sizeof(got)));
    Sample final;
    CHECK(ReadUntil(*filtered_in, &final, sizeof(final), 100) == keel::dp::ReadStatus::kOk);
    CHECK(final.seq == 7);
    CHECK(final.stamp_ns == 12346);

    // 参数是进程级的一份：三个视图返回同一个对象。
    CHECK(&sensor->Params() == &context->Params());
    CHECK(&filter->Params() == &context->Params());
    CHECK(&sink->Params() == &context->Params());
}

// ---------------------------------------------------------------- 2. 拼写错误

void TestTypoFailsAtBuild() {
    std::printf("[case] 拼错的通道名：Build 阶段失败，错误含可用通道名\n");
    const std::string raw = UniqueName("raw");
    const std::string filtered = UniqueName("filtered");
    const GraphSpec graph = MakePipeline("p2", raw, filtered);

    std::vector<PortAccess> ports = PortsFor(graph, "p2");
    const std::string typo = filtered + "_typo";
    bool replaced = false;
    for (PortAccess& port : ports) {
        if (port.component == "filter" && port.direction == PortDirection::kOutput) {
            port.channel = typo;
            replaced = true;
        }
    }
    CHECK(replaced);

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p2", ports, &error);
    CHECK(!context.has_value());
    CHECK(Contains(error, "E_CONTEXT_UNKNOWN_CHANNEL"));
    CHECK(Contains(error, "E_CONTEXT_MISSING_ACCESS"));
    CHECK(Contains(error, typo));
    CHECK(Contains(error, "可用通道"));
    CHECK(Contains(error, raw));
    CHECK(Contains(error, filtered));

    // 校验阶段就失败，没有留下任何段：同一个通道现在还能被正常创建（会被析构回收）。
    const auto probe = Publisher::Create(keel::ChannelOptionsFrom(graph.channels[0]));
    CHECK(probe.has_value());

    // 部署图自己写错（组件 output 引用了未声明的通道）：宽松 Build 也必须失败。
    GraphSpec bad = graph;
    bad.components[1].outputs[0] = filtered + "_also_typo";
    std::string spec_error;
    std::optional<Context> bad_context = Context::Build(bad, "p2", &spec_error);
    CHECK(!bad_context.has_value());
    CHECK(Contains(spec_error, "E_UNKNOWN_CHANNEL"));
    CHECK(Contains(spec_error, "可用通道"));
    CHECK(Contains(spec_error, raw));

    // 清单里组件名拼错：错误信息列出可用组件。
    std::vector<PortAccess> bad_ports = PortsFor(graph, "p2");
    bad_ports.push_back(PortAccess{"sensorr", raw, PortDirection::kOutput});
    std::string component_error;
    std::optional<Context> component_context =
        Context::Build(graph, "p2", bad_ports, &component_error);
    CHECK(!component_context.has_value());
    CHECK(Contains(component_error, "E_CONTEXT_UNKNOWN_COMPONENT"));
    CHECK(Contains(component_error, "sensor"));
}

// ---------------------------------------------------------------- 3. 警告

void TestWarningsPreserved() {
    std::printf("[case] 声明但无人订阅/使用的通道：warning 保留，不阻止 Build\n");
    const std::string used = UniqueName("used");
    const std::string dead = UniqueName("dead");
    const std::string unused = UniqueName("unused");

    GraphSpec graph;
    graph.channels = {
        MakeChannel(used, kSampleType, 2, keel::deploy::Delivery::kQueue, 1),
        // 有发布者、没有订阅者：W_CHANNEL_UNCONSUMED。
        MakeChannel(dead, kSampleType, 2, keel::deploy::Delivery::kQueue, 0),
        // 没有发布者、也没有订阅者：W_CHANNEL_UNUSED。
        MakeChannel(unused, kSampleType, 2, keel::deploy::Delivery::kLatest, 0),
    };
    ComponentSpec source = MakeComponent("source", "p3", {}, {used, dead});
    ComponentSpec sink = MakeComponent("sink", "p3", {used}, {});
    ExpectAllPorts(&source, kSampleType);
    ExpectAllPorts(&sink, kSampleType);
    graph.components = {source, sink};

    const std::vector<Diagnostic> validated = keel::deploy::Validate(graph);
    CHECK(!keel::deploy::HasError(validated));

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p3", PortsFor(graph, "p3"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }

    size_t unconsumed = 0;
    size_t unused_count = 0;
    for (const Diagnostic& diagnostic : context->diagnostics()) {
        if (diagnostic.code == "W_CHANNEL_UNCONSUMED") {
            ++unconsumed;
            CHECK(diagnostic.level == Diagnostic::Level::kWarning);
            CHECK(Contains(diagnostic.message, dead));
        }
        if (diagnostic.code == "W_CHANNEL_UNUSED") {
            ++unused_count;
            CHECK(diagnostic.level == Diagnostic::Level::kWarning);
            CHECK(Contains(diagnostic.message, unused));
        }
    }
    CHECK(unconsumed == 1);
    CHECK(unused_count == 1);
    CHECK(!keel::deploy::HasError(context->diagnostics()));

    // 有发布者但没人订阅的通道仍然在 Build 里建好，只是没有读者。
    Publisher* dead_publisher = context->For("source")->Publish(dead.c_str());
    CHECK(dead_publisher != nullptr);
    if (dead_publisher != nullptr) {
        CHECK(dead_publisher->subscribers() == 0);
    }
}

// ---------------------------------------------------------------- 3b. 共享输入

void TestSharedInputHasIndependentReaders() {
    std::printf("[case] 同一进程两个组件订阅同一条通道：各自独立游标，互不偷帧\n");
    const std::string shared = UniqueName("shared");
    GraphSpec graph;
    graph.channels = {
        MakeChannel(shared, kSampleType, 8, keel::deploy::Delivery::kQueue, 2),
    };
    ComponentSpec publisher = MakeComponent("publisher", "p3b", {}, {shared});
    ComponentSpec first = MakeComponent("first", "p3b", {shared}, {});
    ComponentSpec second = MakeComponent("second", "p3b", {shared}, {});
    ExpectAllPorts(&publisher, kSampleType);
    ExpectAllPorts(&first, kSampleType);
    ExpectAllPorts(&second, kSampleType);
    graph.components = {publisher, first, second};

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p3b", PortsFor(graph, "p3b"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }

    Publisher* out = context->For("publisher")->Publish(shared.c_str());
    Subscriber* first_in = context->For("first")->Subscribe(shared.c_str());
    Subscriber* second_in = context->For("second")->Subscribe(shared.c_str());
    CHECK(out != nullptr && first_in != nullptr && second_in != nullptr);
    if (out == nullptr || first_in == nullptr || second_in == nullptr) {
        return;
    }
    // 两个组件必须拿到不同的 Subscriber（不同的读者槽位/游标）。
    CHECK(first_in != second_in);

    constexpr int kFrames = 3;
    for (int i = 0; i < kFrames; ++i) {
        Sample sample;
        sample.seq = static_cast<uint64_t>(i);
        sample.stamp_ns = sample.seq * 10 + 1;
        CHECK(out->Publish(&sample, sizeof(sample)));
    }

    // 两个读者都应当完整看到 3 帧。共享同一个 Subscriber 时，先读的一方会推进
    // 游标，另一方看到的帧数会少——这正是这个用例要钉住的错误。
    for (int reader = 0; reader < 2; ++reader) {
        Subscriber& subscriber = reader == 0 ? *first_in : *second_in;
        for (int i = 0; i < kFrames; ++i) {
            Sample sample;
            const keel::dp::ReadStatus status = ReadUntil(subscriber, &sample, sizeof(sample), 100);
            CHECK(status == keel::dp::ReadStatus::kOk);
            CHECK(sample.seq == static_cast<uint64_t>(i));
        }
        Sample extra;
        CHECK(subscriber.Read(&extra, sizeof(extra)) == keel::dp::ReadStatus::kEmpty);
    }
}

// ---------------------------------------------------------------- 4. 类型

void TestTypeMismatch() {
    std::printf("[case] 类型不匹配：同尺寸不同布局也在 Build 阶段失败\n");
    const std::string points = UniqueName("points");

    // 通道按 PointCloud 建，组件按另一个同尺寸布局读。
    GraphSpec mismatch;
    mismatch.channels = {MakeChannel(points, kSampleType, 4, keel::deploy::Delivery::kQueue, 1)};
    ComponentSpec reader = MakeComponent("reader", "p4", {points}, {});
    reader.input_types[points] = keel::TypeIdFrom(kSampleSwappedType);
    mismatch.components = {reader};

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(mismatch);
    size_t mismatches = 0;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == "E_TYPE_MISMATCH") {
            ++mismatches;
            CHECK(Contains(diagnostic.message, points));
            CHECK(Contains(diagnostic.message, "reader"));
            CHECK(Contains(diagnostic.message, "Sample"));
        }
    }
    CHECK(mismatches == 1);
    CHECK(keel::deploy::HasError(diagnostics));

    std::string error;
    std::optional<Context> context =
        Context::Build(mismatch, "p4", PortsFor(mismatch, "p4"), &error);
    CHECK(!context.has_value());
    CHECK(Contains(error, "E_TYPE_MISMATCH"));
    CHECK(Contains(error, points));

    // 通道类型与 payload_bytes 不一致：类型本身是坏的，不能进装配。
    GraphSpec size_mismatch;
    ChannelSpec bad_channel =
        MakeChannel(points + "_size", kSampleType, 4, keel::deploy::Delivery::kQueue, 1);
    bad_channel.payload_bytes = sizeof(Sample) + 8;
    size_mismatch.channels = {bad_channel};
    ComponentSpec writer = MakeComponent("writer", "p4", {}, {bad_channel.name});
    writer.output_types[bad_channel.name] = keel::TypeIdFrom(kSampleType);
    size_mismatch.components = {writer};
    CHECK(keel::deploy::HasError(keel::deploy::Validate(size_mismatch)));
    std::string size_error;
    CHECK(!Context::Build(size_mismatch, "p4", PortsFor(size_mismatch, "p4"), &size_error)
               .has_value());
    CHECK(Contains(size_error, "E_TYPE_SIZE_MISMATCH"));

    // 正向对照：类型一致时 Build 成功（否则上面的失败说明不了问题）。
    GraphSpec matching;
    const std::string good = points + "_ok";
    matching.channels = {MakeChannel(good, kSampleType, 4, keel::deploy::Delivery::kQueue, 1)};
    ComponentSpec good_writer = MakeComponent("good_writer", "p4", {}, {good});
    ExpectAllPorts(&good_writer, kSampleType);
    matching.components = {good_writer};
    std::string good_error;
    std::optional<Context> good_context =
        Context::Build(matching, "p4", PortsFor(matching, "p4"), &good_error);
    CHECK(good_context.has_value());
    if (!good_context.has_value()) {
        Fail(__FILE__, __LINE__, "类型匹配的图 Build 失败：" + good_error);
    }
}

// ---------------------------------------------------------------- 5. 两个进程

/// 父进程 Build tx 并发布 kFrames 帧；子进程在 fork 之后独立 Build rx 并接收。
/// 两边都只通过同一份 GraphSpec 和通道名对接，不共享任何 ChannelOptions。
void TestTwoProcesses() {
    std::printf("[case] 两个进程各自 Build 同一份 spec：通道对接、数据能通\n");
    const std::string wire = UniqueName("wire");
    GraphSpec graph;
    graph.channels = {
        MakeChannel(wire, kSampleType, 32, keel::deploy::Delivery::kQueue, 1),
    };
    ComponentSpec tx = MakeComponent("tx", "tx_proc", {}, {wire});
    ComponentSpec rx = MakeComponent("rx", "rx_proc", {wire}, {});
    ExpectAllPorts(&tx, kSampleType);
    ExpectAllPorts(&rx, kSampleType);
    graph.components = {tx, rx};

    const std::vector<PortAccess> tx_ports = PortsFor(graph, "tx_proc");
    const std::vector<PortAccess> rx_ports = PortsFor(graph, "rx_proc");
    constexpr int kFrames = 24;

    int ready_pipe[2] = {-1, -1};
    int attached_pipe[2] = {-1, -1};
    int result_pipe[2] = {-1, -1};
    CHECK(::pipe(ready_pipe) == 0);
    CHECK(::pipe(attached_pipe) == 0);
    CHECK(::pipe(result_pipe) == 0);

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid < 0) {
        return;
    }

    if (pid == 0) {
        // 子进程：等父进程建好发布段，再 Build 自己的订阅端。
        ::close(ready_pipe[1]);
        ::close(attached_pipe[0]);
        ::close(result_pipe[0]);
        char go = 0;
        int code = 10;
        char attached = 'F';
        if (::read(ready_pipe[0], &go, 1) == 1 && go == 1) {
            std::string error;
            std::optional<Context> child_context =
                Context::Build(graph, "rx_proc", rx_ports, &error);
            if (!child_context.has_value()) {
                code = 11;
            } else if (child_context->For("tx") != nullptr) {
                code = 12;  // 别的进程的组件不应该在本进程有视图
            } else {
                Subscriber* subscriber = child_context->For("rx")->Subscribe(wire.c_str());
                if (subscriber == nullptr) {
                    code = 13;
                } else {
                    // AttachReader 把读者游标放在"当前最新帧"上：必须先挂上再让父进程
                    // 发布，否则父进程先写出的帧对这个新读者来说属于历史，永远读不到。
                    attached = 'A';
                    const ssize_t attached_written = ::write(attached_pipe[1], &attached, 1);
                    (void)attached_written;
                    int received = 0;
                    const std::chrono::steady_clock::time_point deadline =
                        std::chrono::steady_clock::now() + std::chrono::seconds(10);
                    while (received < kFrames && std::chrono::steady_clock::now() < deadline) {
                        Sample sample;
                        const keel::dp::ReadStatus status =
                            subscriber->Read(&sample, sizeof(sample));
                        if (status == keel::dp::ReadStatus::kOk) {
                            const uint64_t expected_seq = static_cast<uint64_t>(received);
                            if (sample.seq != expected_seq ||
                                sample.stamp_ns != expected_seq * 10 + 1) {
                                code = 14;
                                break;
                            }
                            ++received;
                        } else if (status == keel::dp::ReadStatus::kEmpty) {
                            std::this_thread::sleep_for(std::chrono::milliseconds(1));
                        } else {
                            code = 15;
                            break;
                        }
                    }
                    if (code == 10 && received == kFrames) {
                        code = 0;
                    } else if (code == 10) {
                        code = 16;
                    }
                }
            }
        } else {
            code = 17;
        }
        if (attached != 'A') {
            const ssize_t attached_written = ::write(attached_pipe[1], &attached, 1);
            (void)attached_written;
        }
        const char result = static_cast<char>(code);
        const ssize_t written = ::write(result_pipe[1], &result, 1);
        (void)written;
        ::close(ready_pipe[0]);
        ::close(attached_pipe[1]);
        ::close(result_pipe[1]);
        ::_exit(code);
    }

    // 父进程：先 Build（建发布段），再通知子进程。
    ::close(ready_pipe[0]);
    ::close(attached_pipe[1]);
    ::close(result_pipe[1]);
    std::string error;
    std::optional<Context> context = Context::Build(graph, "tx_proc", tx_ports, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "tx Build 失败：" + error);
    }
    const char go = context.has_value() ? 1 : 0;
    CHECK(::write(ready_pipe[1], &go, 1) == 1);
    ::close(ready_pipe[1]);

    char attached = 0;
    CHECK(::read(attached_pipe[0], &attached, 1) == 1);
    ::close(attached_pipe[0]);

    int sent = 0;
    if (context.has_value() && attached == 'A') {
        Publisher* publisher = context->For("tx")->Publish(wire.c_str());
        CHECK(publisher != nullptr);
        if (publisher != nullptr) {
            while (sent < kFrames) {
                Sample sample;
                sample.seq = static_cast<uint64_t>(sent);
                sample.stamp_ns = sample.seq * 10 + 1;
                const keel::dp::PublishStatus status =
                    publisher->PublishEx(&sample, sizeof(sample));
                if (status == keel::dp::PublishStatus::kOk) {
                    ++sent;
                } else if (status == keel::dp::PublishStatus::kFull) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                } else {
                    Fail(__FILE__, __LINE__, "发布返回非 kOk/kFull");
                    break;
                }
            }
        }
    }

    char result = -1;
    CHECK(::read(result_pipe[0], &result, 1) == 1);
    ::close(result_pipe[0]);
    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    CHECK(result == 0);
    CHECK(sent == kFrames);
    if (WIFEXITED(status) && WEXITSTATUS(status) != 0) {
        Fail(__FILE__, __LINE__, "子进程退出码 " + std::to_string(WEXITSTATUS(status)));
    }
}

// ---------------------------------------------------------------- 6. 参数

void TestParamsThroughContext() {
    std::printf("[case] 参数通过 Context 访问：版本语义与直接 ParamSet 一致\n");
    const std::string out = UniqueName("param_out");
    GraphSpec graph;
    graph.channels = {MakeChannel(out, kSampleType, 2, keel::deploy::Delivery::kQueue, 0)};
    ComponentSpec component = MakeComponent("owner", "p6", {}, {out});
    ExpectAllPorts(&component, kSampleType);
    graph.components = {component};

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p6", PortsFor(graph, "p6"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }

    ParamSet& via_context = context->For("owner")->Params();
    CHECK(&via_context == &context->Params());
    via_context.Declare("gain", 1.0);
    via_context.Declare("threshold", 0.5);

    // 直接持有 ParamSet 的对照组：同样的声明、同样的提交序列。
    ParamSet direct("direct");
    direct.Declare("gain", 1.0);
    direct.Declare("threshold", 0.5);

    CHECK(via_context.version() == direct.version());
    CHECK(via_context.Get("gain") == direct.Get("gain"));
    CHECK(via_context.Read().version() == direct.Read().version());

    const double gains[] = {2.0, 3.5};
    for (double gain : gains) {
        ParamSet::Transaction via_transaction = via_context.Begin();
        via_transaction.Set("gain", gain);
        ParamSet::Transaction direct_transaction = direct.Begin();
        direct_transaction.Set("gain", gain);

        CHECK(via_transaction.Commit());
        CHECK(direct_transaction.Commit());
        // 重复提交同一个事务：两边都必须失败，且不改版本号。
        CHECK(!via_transaction.Commit());
        CHECK(!direct_transaction.Commit());

        CHECK(via_context.version() == direct.version());
        CHECK(via_context.Get("gain") == gain);
        CHECK(via_context.Get("gain") == direct.Get("gain"));

        ParamSet::Snapshot via_snapshot = via_context.Read();
        ParamSet::Snapshot direct_snapshot = direct.Read();
        CHECK(via_snapshot.version() == direct_snapshot.version());
        CHECK(via_snapshot.Get("gain") == direct_snapshot.Get("gain"));
        CHECK(via_snapshot.Get("threshold") == direct_snapshot.Get("threshold"));
    }

    const uint64_t before_failure = via_context.version();
    {
        ParamSet::Transaction via_transaction = via_context.Begin();
        via_transaction.Set("missing", 1.0);
        CHECK(!via_transaction.Commit());
        CHECK(!via_transaction.error().empty());
    }
    {
        ParamSet::Transaction direct_transaction = direct.Begin();
        direct_transaction.Set("missing", 1.0);
        CHECK(!direct_transaction.Commit());
    }
    CHECK(via_context.version() == before_failure);
    CHECK(via_context.version() == direct.version());

    // Context 不包装 ParamSet：从 Context 提交，组件视图立即看到同样的版本与值。
    const uint64_t before = via_context.version();
    {
        ParamSet::Transaction transaction = context->Params().Begin();
        transaction.Set("threshold", 0.75);
        CHECK(transaction.Commit());
    }
    CHECK(via_context.version() == before + 1);
    CHECK(via_context.Get("threshold") == 0.75);
    CHECK(context->For("owner")->Params().version() == via_context.version());
}

// ---------------------------------------------------------------- 7. 不分叉

void ExpectBuildRejects(const GraphSpec& graph, const std::string& process, const char* label) {
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    if (!keel::deploy::HasError(diagnostics)) {
        Fail(__FILE__, __LINE__, std::string(label) + "：期望 deploy::Validate 报 error");
        return;
    }
    std::string error;
    const std::optional<Context> context = Context::Build(graph, process.c_str(), &error);
    CHECK(!context.has_value());
    if (context.has_value()) {
        Fail(__FILE__, __LINE__, std::string(label) + "：Validate 有 error 但 Build 成功");
        return;
    }
    // Build 不吞掉任何一条图错误：每个 Validate error code 都出现在错误字符串里。
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.level == Diagnostic::Level::kError && !Contains(error, diagnostic.code)) {
            Fail(__FILE__, __LINE__,
                 std::string(label) + "：Build 错误里缺少 " + diagnostic.code + "：\n" + error);
        }
    }
}

void TestValidateAndBuildNeverDiverge() {
    std::printf("[case] Validate 与装配不分叉：图 error 一律在 Build 阶段拒绝\n");
    const std::string a = UniqueName("a");
    const std::string b = UniqueName("b");

    // 未知通道。
    {
        GraphSpec graph;
        graph.channels = {MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 1)};
        graph.components = {MakeComponent("c", "p7", {}, {a + "_ghost"})};
        ExpectBuildRejects(graph, "p7", "E_UNKNOWN_CHANNEL");
    }
    // 输入没有发布者。
    {
        GraphSpec graph;
        graph.channels = {MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 1)};
        graph.components = {MakeComponent("c", "p7", {a}, {})};
        ExpectBuildRejects(graph, "p7", "E_NO_PUBLISHER");
    }
    // 投递语义冲突。
    {
        GraphSpec graph;
        graph.channels = {MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kLatest, 1)};
        ComponentSpec consumer = MakeComponent("c", "p7", {a}, {});
        consumer.input_delivery[a] = keel::deploy::Delivery::kQueue;
        graph.components = {MakeComponent("p", "p7", {}, {a}), consumer};
        ExpectBuildRejects(graph, "p7", "E_DELIVERY_MISMATCH");
    }
    // 周期非法。
    {
        GraphSpec graph;
        graph.channels = {MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 0)};
        ComponentSpec component = MakeComponent("c", "p7", {}, {a});
        component.period_ms = 0.0;
        graph.components = {component};
        ExpectBuildRejects(graph, "p7", "E_INVALID_TIMING");
    }
    // payload_bytes == 0（新建的加载期检查）。
    {
        GraphSpec graph;
        ChannelSpec channel = MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 0);
        channel.payload_bytes = 0;
        graph.channels = {channel};
        graph.components = {MakeComponent("c", "p7", {}, {a})};
        ExpectBuildRejects(graph, "p7", "E_INVALID_PAYLOAD");
    }
    // history == 0（新建的加载期检查）。
    {
        GraphSpec graph;
        ChannelSpec channel = MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 0);
        channel.history = 0;
        graph.channels = {channel};
        graph.components = {MakeComponent("c", "p7", {}, {a})};
        ExpectBuildRejects(graph, "p7", "E_INVALID_HISTORY");
    }
    // 同步调度环：a_out -> b_in，b_out -> a_in。
    {
        GraphSpec graph;
        graph.channels = {
            MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 1),
            MakeChannel(b, kSampleType, 2, keel::deploy::Delivery::kQueue, 1),
        };
        graph.components = {MakeComponent("x", "p7", {b}, {a}), MakeComponent("y", "p7", {a}, {b})};
        ExpectBuildRejects(graph, "p7", "E_CYCLE");
    }
    // 类型不匹配。
    {
        GraphSpec graph;
        graph.channels = {MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 1)};
        ComponentSpec component = MakeComponent("c", "p7", {}, {a});
        component.output_types[a] = keel::TypeIdFrom(kSampleSwappedType);
        graph.components = {component};
        ExpectBuildRejects(graph, "p7", "E_TYPE_MISMATCH");
    }
    // 反向：只有 warning 的图 Build 必须成功（否则"拒绝"没有区分度）。
    {
        GraphSpec graph;
        graph.channels = {MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 0)};
        graph.components = {MakeComponent("c", "p7", {}, {a})};
        CHECK(!keel::deploy::HasError(keel::deploy::Validate(graph)));
        std::string error;
        std::optional<Context> context = Context::Build(graph, "p7", &error);
        CHECK(context.has_value());
        if (!context.has_value()) {
            Fail(__FILE__, __LINE__, "只有 warning 的图 Build 失败：" + error);
        }
    }
}

// ---------------------------------------------------------------- 8. 装配失败

void TestAssemblyFailuresAreStillBuildFailures() {
    std::printf("[case] 段冲突/发布者缺席：都表现为 Build 失败，且失败会清理已建的段\n");
    const std::string channel_name = UniqueName("assembly");
    GraphSpec graph;
    graph.channels = {
        MakeChannel(channel_name, kSampleType, 4, keel::deploy::Delivery::kQueue, 1),
    };
    ComponentSpec component = MakeComponent("owner", "p8", {}, {channel_name});
    ExpectAllPorts(&component, kSampleType);
    graph.components = {component};

    // 先占住段名：Build 必须报 E_CONTEXT_PUBLISHER_CREATE，而不是等到 Step 才发现。
    std::optional<Publisher> squatter =
        Publisher::Create(keel::ChannelOptionsFrom(graph.channels[0]));
    CHECK(squatter.has_value());
    std::string error;
    std::optional<Context> blocked = Context::Build(graph, "p8", PortsFor(graph, "p8"), &error);
    CHECK(!blocked.has_value());
    CHECK(Contains(error, "E_CONTEXT_PUBLISHER_CREATE"));
    CHECK(Contains(error, channel_name));

    // 释放后同一个图必须能 Build —— 证明失败路径没有留下半成品。
    squatter.reset();
    std::string retry_error;
    std::optional<Context> context =
        Context::Build(graph, "p8", PortsFor(graph, "p8"), &retry_error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "重试 Build 失败：" + retry_error);
    }

    // 进程名拼错：错误信息列出可用进程。
    std::string process_error;
    std::optional<Context> no_process =
        Context::Build(graph, "p8_typo", PortsFor(graph, "p8"), &process_error);
    CHECK(!no_process.has_value());
    CHECK(Contains(process_error, "E_CONTEXT_UNKNOWN_PROCESS"));
    CHECK(Contains(process_error, "p8"));

    // 只有订阅端的进程：发布者进程还没 Build 时，Build 阶段就失败并点明原因。
    const std::string late = UniqueName("late");
    GraphSpec consumer_graph;
    consumer_graph.channels = {
        MakeChannel(late, kSampleType, 2, keel::deploy::Delivery::kQueue, 1),
    };
    consumer_graph.components = {
        MakeComponent("pub", "p8_pub", {}, {late}),
        MakeComponent("sub", "p8_sub", {late}, {}),
    };
    std::string open_error;
    std::optional<Context> consumer_context = Context::Build(consumer_graph, "p8_sub", &open_error);
    CHECK(!consumer_context.has_value());
    CHECK(Contains(open_error, "E_CONTEXT_SUBSCRIBER_OPEN"));
    CHECK(Contains(open_error, late));
}

// ---------------------------------------------------------------- 9. 推导细节

void TestDerivationRules() {
    std::printf("[case] ChannelOptions 推导：depth 取整、读者下限、delivery 映射\n");
    ChannelSpec spec;
    spec.name = "derive";
    keel::SetChannelType(spec, kSampleType);
    spec.history = 5;
    spec.subscribers = 0;
    spec.delivery = keel::deploy::Delivery::kLatest;
    const ChannelOptions options = keel::ChannelOptionsFrom(spec);
    CHECK(options.name == "derive");
    CHECK(options.payload_bytes == sizeof(Sample));
    CHECK(options.depth == 8);            // RoundUpPow2(5)
    CHECK(options.max_subscribers == 1);  // subscribers=0 的有效值
    CHECK(options.delivery == keel::Delivery::kLatest);

    spec.history = 1;
    spec.subscribers = 7;
    spec.delivery = keel::deploy::Delivery::kQueue;
    const ChannelOptions second = keel::ChannelOptionsFrom(spec);
    CHECK(second.depth == 1);
    CHECK(second.max_subscribers == 7);
    CHECK(second.delivery == keel::Delivery::kQueue);

    // 与 Validate 的内存池口径一致：depth 与读者数就是这两个数。
    CHECK(keel::deploy::RoundUpPow2(spec.history) == second.depth);
    CHECK(keel::deploy::EffectiveReaders(spec) == second.max_subscribers);
}

// ---------------------------------------------------------------- 10. ctx.Loan

void TestLoanThroughContext() {
    std::printf("[case] ctx.Loan：零拷贝写不持有 Publisher；流控失败不计访问错误\n");
    const std::string raw = UniqueName("loan_raw");
    GraphSpec graph;
    graph.channels = {MakeChannel(raw, kSampleType, 4, keel::deploy::Delivery::kQueue, 1)};
    ComponentSpec writer = MakeComponent("writer", "p10", {}, {raw});
    ComponentSpec reader = MakeComponent("reader", "p10", {raw}, {});
    ExpectAllPorts(&writer, kSampleType);
    ExpectAllPorts(&reader, kSampleType);
    graph.components = {writer, reader};

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p10", PortsFor(graph, "p10"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    ComponentContext* writer_view = context->For("writer");
    ComponentContext* reader_view = context->For("reader");
    CHECK(writer_view != nullptr && reader_view != nullptr);
    if (writer_view == nullptr || reader_view == nullptr) {
        return;
    }
    Subscriber* in = reader_view->Subscribe(raw.c_str());
    CHECK(in != nullptr);
    if (in == nullptr) {
        return;
    }

    // ---- 1. 正常路径：写进段内载荷，Commit 之后读者读到；不经过任何 memcpy ----
    std::optional<keel::ChannelLoan> loan = writer_view->Loan(raw.c_str());
    CHECK(loan.has_value());
    if (!loan.has_value()) {
        Fail(__FILE__, __LINE__, "Loan 失败：" + writer_view->LastError());
        return;
    }
    CHECK(loan->valid());
    CHECK(loan->data() != nullptr);
    CHECK(loan->capacity() == sizeof(Sample));
    CHECK(loan->seq() == 0);
    Sample outgoing;
    outgoing.seq = 41;
    outgoing.stamp_ns = 4200;
    std::memcpy(loan->data(), &outgoing, sizeof(outgoing));
    CHECK(loan->Commit());
    CHECK(!loan->Commit());  // 句柄一次性：重复提交返回 false，不崩溃
    CHECK(!loan->valid());

    Sample got;
    CHECK(ReadUntil(*in, &got, sizeof(got), 100) == keel::dp::ReadStatus::kOk);
    CHECK(got.seq == 41);
    CHECK(got.stamp_ns == 4200);

    // ---- 2. Discard：槽位作废，读者读不到，序号不推进 ----
    std::optional<keel::ChannelLoan> discarded = writer_view->Loan(raw.c_str());
    CHECK(discarded.has_value());
    if (discarded.has_value()) {
        const uint64_t seq_before = discarded->seq();
        discarded->Discard();
        CHECK(in->Read(&got, sizeof(got)) == keel::dp::ReadStatus::kEmpty);
        std::optional<keel::ChannelLoan> reused = writer_view->Loan(raw.c_str());
        CHECK(reused.has_value());
        if (reused.has_value()) {
            CHECK(reused->seq() == seq_before);  // Discard 不推进 seq
            reused->Discard();
        }
    }

    // ---- 3. 未提交即析构 = Discard（Publisher::Loan 的既有语义） ----
    {
        std::optional<keel::ChannelLoan> abandoned = writer_view->Loan(raw.c_str());
        CHECK(abandoned.has_value());
    }
    CHECK(in->Read(&got, sizeof(got)) == keel::dp::ReadStatus::kEmpty);

    // ---- 4. 方向/拼写错误：计入 AccessErrors，错误含可用通道 ----
    const uint64_t reader_errors = reader_view->AccessErrors();
    CHECK(!reader_view->Loan(raw.c_str()).has_value());  // reader 没有输出通道
    CHECK(reader_view->AccessErrors() == reader_errors + 1);
    CHECK(Contains(reader_view->LastError(), "可用输出通道"));
    CHECK(Contains(reader_view->LastError(), "reader"));

    // ---- 5. kBusy：上一笔没提交时再借 —— 流控失败，**不**计入 AccessErrors ----
    std::optional<keel::ChannelLoan> held = writer_view->Loan(raw.c_str());
    CHECK(held.has_value());
    const uint64_t flow_errors = writer_view->AccessErrors();
    CHECK(!writer_view->Loan(raw.c_str()).has_value());
    CHECK(writer_view->AccessErrors() == flow_errors);
    CHECK(Contains(writer_view->LastError(), "kBusy"));
    held->Discard();

    // Loan(nullptr) 也是访问错误。
    const uint64_t null_errors = writer_view->AccessErrors();
    CHECK(!writer_view->Loan(nullptr).has_value());
    CHECK(writer_view->AccessErrors() == null_errors + 1);
}

// ---------------------------------------------------------------- 11. 心跳

void TestHealthThroughContext() {
    std::printf("[case] ctx.ReportHealth：Context 建 Watchdog，组件只打心跳\n");
    const std::string out = UniqueName("health_out");
    GraphSpec graph;
    graph.channels = {MakeChannel(out, kSampleType, 2, keel::deploy::Delivery::kQueue, 0)};
    ComponentSpec first = MakeComponent("first", "p11", {}, {out});
    // 第二个组件没有端口：一条通道只能有一个发布者（E_MULTI_PUBLISHER），而这里
    // 要的是"两个组件各自有心跳槽"，不是两条数据路径。
    ComponentSpec second = MakeComponent("second", "p11", {}, {});
    ExpectAllPorts(&first, kSampleType);
    graph.components = {first, second};

    // 没有配置 ContextOptions：不建 Watchdog，ReportHealth() 恒 false。
    {
        std::string plain_error;
        std::optional<Context> plain =
            Context::Build(graph, "p11", PortsFor(graph, "p11"), &plain_error);
        CHECK(plain.has_value());
        if (plain.has_value()) {
            CHECK(plain->watchdog() == nullptr);
            CHECK(!plain->For("first")->ReportHealth());
        } else {
            Fail(__FILE__, __LINE__, "无选项 Build 失败：" + plain_error);
        }
    }  // 析构后段被回收，下面才能用同一份图重建

    keel::ContextOptions options;
    options.health_timeout_ns = 50ull * 1000 * 1000;  // 50 ms
    options.health_fatal_after = 3;
    std::string error;
    std::optional<Context> context =
        Context::Build(graph, "p11", PortsFor(graph, "p11"), options, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    keel::Watchdog* watchdog = context->watchdog();
    CHECK(watchdog != nullptr);
    CHECK(watchdog->size() == 2);
    ComponentContext* first_view = context->For("first");
    ComponentContext* second_view = context->For("second");
    CHECK(first_view != nullptr && second_view != nullptr);
    if (watchdog == nullptr || first_view == nullptr || second_view == nullptr) {
        return;
    }

    CHECK(first_view->ReportHealth());
    CHECK(second_view->ReportHealth());
    // 槽位顺序 == 本进程组件顺序，槽位名 == 组件名：组件不需要知道自己的下标。
    CHECK(watchdog->record(0).name == "first");
    CHECK(watchdog->record(1).name == "second");
    CHECK(watchdog->record(0).beats == 1);
    CHECK(watchdog->record(1).beats == 1);
    CHECK(watchdog->state(0) == keel::HealthState::kOk);

    // 超期一个窗口 → degraded；连续 fatal_after 个窗口 → fatal。
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    watchdog->Check();
    CHECK(watchdog->state(0) == keel::HealthState::kDegraded);
    CHECK(watchdog->state(1) == keel::HealthState::kDegraded);
    CHECK(second_view->ReportHealth());
    watchdog->Check();
    CHECK(watchdog->state(1) == keel::HealthState::kOk);  // 心跳恢复
    watchdog->Check();
    CHECK(watchdog->state(0) == keel::HealthState::kFatal);
}

// ---------------------------------------------------------------- 12. 指标

void TestMetricsThroughContext() {
    std::printf("[case] ctx.Counter/Gauge：透到 Registry，名字自动加组件前缀\n");
    const std::string a = UniqueName("metric_a");
    const std::string b = UniqueName("metric_b");
    GraphSpec graph;
    graph.channels = {
        MakeChannel(a, kSampleType, 2, keel::deploy::Delivery::kQueue, 0),
        MakeChannel(b, kSampleType, 2, keel::deploy::Delivery::kQueue, 0),
    };
    ComponentSpec sensor = MakeComponent("sensor", "p12", {}, {a});
    ComponentSpec filter = MakeComponent("filter", "p12", {}, {b});
    ExpectAllPorts(&sensor, kSampleType);
    ExpectAllPorts(&filter, kSampleType);
    graph.components = {sensor, filter};

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p12", PortsFor(graph, "p12"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    ComponentContext* sensor_view = context->For("sensor");
    ComponentContext* filter_view = context->For("filter");
    CHECK(sensor_view != nullptr && filter_view != nullptr);
    if (sensor_view == nullptr || filter_view == nullptr) {
        return;
    }

    // 两个组件的同名计数器必须是两个对象（前缀防止互相覆盖）。
    keel::Counter& sensor_frames = sensor_view->Counter("frames");
    keel::Counter& filter_frames = filter_view->Counter("frames");
    CHECK(&sensor_frames != &filter_frames);
    CHECK(&sensor_frames == &sensor_view->Counter("frames"));  // 同名重复取返回同一对象
    sensor_frames.Add(2);
    filter_frames.Add(5);

    const std::string json = context->metrics().ToJson();
    CHECK(Contains(json, "\"sensor.frames\":2"));
    CHECK(Contains(json, "\"filter.frames\":5"));
    CHECK(!Contains(json, "\"frames\""));  // 没有裸名字：前缀是强制的

    // Gauge：同一个前缀规则，可 Set 可 Add（负增量也导出）。
    keel::Gauge& depth = sensor_view->Gauge("queue_depth");
    CHECK(&depth == &sensor_view->Gauge("queue_depth"));
    depth.Set(7.5);
    depth.Add(-0.5);
    CHECK(depth.value() == 7.0);
    CHECK(Contains(context->metrics().ToJson(), "\"sensor.queue_depth\":7.000"));

    // Histogram：同样的前缀规则（Registry 本来就有，只是没挂在 ctx 上）。
    keel::Histogram& latency = sensor_view->Histogram("step_latency");
    CHECK(&latency == &sensor_view->Histogram("step_latency"));
    latency.Record(1000);
    latency.Record(2000);
    CHECK(Contains(context->metrics().ToJson(), "\"sensor.step_latency\":{\"count\":2"));

    // 进程级指标不经组件，与组件级同名不冲突。
    keel::Counter& process_wide = context->metrics().Counter("frames");
    process_wide.Add(1);
    CHECK(&process_wide != &sensor_frames);
    CHECK(Contains(context->metrics().ToJson(), "\"frames\":1"));

    // Counter(nullptr) 按空名字处理：注册名就是前缀，不崩溃。
    CHECK(&sensor_view->Counter(nullptr) == &sensor_view->Counter(""));
}

// ---------------------------------------------------------------- 13. 停止信号

/// 只做一件事：Step() 里查 ctx.ShouldAbort()，为 true 就返回 false 停执行器。
class AbortableComponent : public keel::Component {
public:
    explicit AbortableComponent(ComponentContext* ctx) : ctx_(ctx) {}

    bool Step() override {
        ++steps;
        if (ctx_->ShouldAbort()) {
            return false;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
        return true;
    }

    uint64_t steps = 0;

private:
    ComponentContext* ctx_ = nullptr;
};

void TestShouldAbortStopsExecutor() {
    std::printf("[case] ctx.ShouldAbort：绑定 std::atomic<bool>，真的能停 Executor::Run\n");
    GraphSpec graph;
    graph.components = {MakeComponent("worker", "p13", {}, {})};

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p13", PortsFor(graph, "p13"), &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    ComponentContext* view = context->For("worker");
    CHECK(view != nullptr);
    if (view == nullptr) {
        return;
    }

    // 没有绑定标志：ShouldAbort() 恒 false（不是"随机停止"）。
    CHECK(!view->ShouldAbort());
    CHECK(!context->ShouldAbort());

    std::atomic<bool> stop{false};
    context->BindStopFlag(&stop);
    CHECK(!view->ShouldAbort());
    AbortableComponent* component = new AbortableComponent(view);
    keel::Executor executor;
    executor.Add(std::unique_ptr<keel::Component>(component), "worker");

    const std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
    std::thread runner([&executor] { (void)executor.Run(200.0, std::chrono::milliseconds(800)); });
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    stop.store(true);
    runner.join();
    const std::chrono::milliseconds elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);

    CHECK(component->steps > 0);   // 真的跑过
    CHECK(elapsed.count() < 700);  // 远早于 800 ms 的 Run 时限就停了
    CHECK(context->ShouldAbort());
    CHECK(view->ShouldAbort());
    context->BindStopFlag(nullptr);  // 解绑
    CHECK(!view->ShouldAbort());
}

// ---------------------------------------------------------------- 14. Get<T>

void TestGetTypedFrame() {
    std::printf("[case] ctx.Get<T>：类型化零拷贝借用（sizeof 校验 + Build 期 layout 校验）\n");
    const std::string raw = UniqueName("get_raw");
    GraphSpec graph;
    graph.channels = {MakeChannel(raw, kSampleType, 4, keel::deploy::Delivery::kQueue, 1)};
    ComponentSpec writer = MakeComponent("writer", "p14", {}, {raw});
    ComponentSpec reader = MakeComponent("reader", "p14", {raw}, {});
    ExpectAllPorts(&writer, kSampleType);
    ExpectAllPorts(&reader, kSampleType);
    graph.components = {writer, reader};

    // 严格清单 + 代码侧声明线格式：layout_hash 在 Build 阶段与通道比对。
    std::vector<PortAccess> ports = PortsFor(graph, "p14");
    for (PortAccess& port : ports) {
        port.type = &kSampleType;
    }
    std::string error;
    std::optional<Context> context = Context::Build(graph, "p14", ports, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    ComponentContext* writer_view = context->For("writer");
    ComponentContext* reader_view = context->For("reader");
    CHECK(writer_view != nullptr && reader_view != nullptr);
    if (writer_view == nullptr || reader_view == nullptr) {
        return;
    }
    Publisher* out = writer_view->Publish(raw.c_str());
    CHECK(out != nullptr);
    if (out == nullptr) {
        return;
    }

    // 没有新帧：空 Frame，LastError 为空（kEmpty 不是错误）。
    {
        auto empty = reader_view->Get<Sample>(raw.c_str());
        CHECK(!empty);
        CHECK(reader_view->LastError().empty());
    }

    for (uint64_t i = 0; i < 2; ++i) {
        Sample sample;
        sample.seq = i;
        sample.stamp_ns = i * 10 + 3;
        CHECK(out->Publish(&sample, sizeof(sample)));
    }

    // ---- 逐帧借用：直接读段内载荷，离开作用域自动归还 ----
    {
        auto frame = reader_view->Get<Sample>(raw.c_str());
        CHECK(static_cast<bool>(frame));
        if (frame) {
            CHECK(frame.seq() == 0);
            CHECK(frame.bytes() == sizeof(Sample));
            CHECK(frame->seq == 0);
            CHECK(frame->stamp_ns == 3);
            CHECK((*frame).stamp_ns == 3);
            CHECK(frame.get() != nullptr);
            // 借用中再借一次必须被拒绝：两次 Release 会白跳一帧。
            auto nested = reader_view->Get<Sample>(raw.c_str());
            CHECK(!nested);
            CHECK(Contains(reader_view->LastError(), "还没归还"));
        }
    }
    {
        auto frame = reader_view->Get<Sample>(raw.c_str());
        CHECK(static_cast<bool>(frame));
        if (frame) {
            CHECK(frame.seq() == 1);  // 上一帧已归还，游标前进了一格
            CHECK(frame->seq == 1);
            frame.Release();  // 显式归还，析构不再重复 Release
        }
    }
    {
        auto none = reader_view->Get<Sample>(raw.c_str());
        CHECK(!none);
        CHECK(reader_view->LastError().empty());
    }

    // ---- sizeof(T) 与通道声明的类型不符：拒绝（8 B vs 16 B） ----
    {
        struct Tiny {
            uint64_t v;
        };
        static_assert(keel::idl::IsZeroCopySafe<Tiny>(), "Tiny 必须能零拷贝直读");
        const uint64_t errors_before = reader_view->AccessErrors();
        auto wrong = reader_view->Get<Tiny>(raw.c_str());
        CHECK(!wrong);
        CHECK(reader_view->AccessErrors() == errors_before + 1);
        CHECK(Contains(reader_view->LastError(), "sizeof(T)"));
        CHECK(Contains(reader_view->LastError(), "Sample"));
    }

    // ---- kLatest 通道：钉槽后 Get<T>() 可以借用 ----
    {
        const std::string latest = UniqueName("get_latest");
        GraphSpec latest_graph;
        latest_graph.channels = {
            MakeChannel(latest, kSampleType, 2, keel::deploy::Delivery::kLatest, 1)};
        ComponentSpec latest_writer = MakeComponent("writer", "p14b", {}, {latest});
        ComponentSpec latest_reader = MakeComponent("reader", "p14b", {latest}, {});
        ExpectAllPorts(&latest_writer, kSampleType);
        ExpectAllPorts(&latest_reader, kSampleType);
        latest_graph.components = {latest_writer, latest_reader};
        std::string latest_error;
        std::optional<Context> latest_context =
            Context::Build(latest_graph, "p14b", PortsFor(latest_graph, "p14b"), &latest_error);
        CHECK(latest_context.has_value());
        if (latest_context.has_value()) {
            ComponentContext* latest_writer_view = latest_context->For("writer");
            ComponentContext* latest_view = latest_context->For("reader");
            CHECK(latest_writer_view != nullptr);
            CHECK(latest_view != nullptr);
            if (latest_writer_view != nullptr && latest_view != nullptr) {
                Sample sample;
                sample.seq = 7;
                sample.stamp_ns = 11;
                CHECK(latest_writer_view->Publish(latest.c_str())->Publish(&sample, sizeof(sample)));
                auto frame = latest_view->Get<Sample>(latest.c_str());
                CHECK(static_cast<bool>(frame));
                if (frame) {
                    CHECK(frame->seq == 7);
                }
            }
        } else {
            Fail(__FILE__, __LINE__, "kLatest 图 Build 失败：" + latest_error);
        }
    }

    // ---- 通道没有声明线格式：Get<T>() 拒绝（没有可比对的 size） ----
    {
        const std::string bare = UniqueName("get_bare");
        ChannelSpec bare_channel;
        bare_channel.name = bare;
        bare_channel.payload_bytes = sizeof(Sample);  // 故意不调 SetChannelType
        bare_channel.history = 2;
        bare_channel.delivery = keel::deploy::Delivery::kQueue;
        bare_channel.subscribers = 1;
        GraphSpec bare_graph;
        bare_graph.channels = {bare_channel};
        // 不能调 ExpectAllPorts：组件声明期望类型而通道没有类型是 E_TYPE_UNDECLARED。
        bare_graph.components = {MakeComponent("writer", "p14c", {}, {bare}),
                                 MakeComponent("reader", "p14c", {bare}, {})};
        std::string bare_error;
        std::optional<Context> bare_context =
            Context::Build(bare_graph, "p14c", PortsFor(bare_graph, "p14c"), &bare_error);
        CHECK(bare_context.has_value());
        if (bare_context.has_value()) {
            ComponentContext* bare_view = bare_context->For("reader");
            CHECK(bare_view != nullptr);
            if (bare_view != nullptr) {
                auto frame = bare_view->Get<Sample>(bare.c_str());
                CHECK(!frame);
                CHECK(Contains(bare_view->LastError(), "没有声明线格式"));
            }
        } else {
            Fail(__FILE__, __LINE__, "无类型图 Build 失败：" + bare_error);
        }
    }
}

// ---------------------------------------------------------------- 15. 类型化端口

void TestTypedPortChecksAtBuild() {
    std::printf("[case] PortAccess::type：代码侧 TypeDesc 在 Build 阶段与通道比对\n");
    const std::string raw = UniqueName("typed_raw");
    GraphSpec graph;
    graph.channels = {MakeChannel(raw, kSampleType, 2, keel::deploy::Delivery::kQueue, 0)};
    ComponentSpec writer = MakeComponent("writer", "p15", {}, {raw});
    ExpectAllPorts(&writer, kSampleType);
    graph.components = {writer};

    // ---- 1. 代码侧声明与通道声明不一致（同尺寸、字段换序）→ Build 失败 ----
    std::vector<PortAccess> ports = PortsFor(graph, "p15");
    CHECK(ports.size() == 1);
    for (PortAccess& port : ports) {
        port.type = &kSampleSwappedType;
    }
    std::string mismatch_error;
    std::optional<Context> mismatch = Context::Build(graph, "p15", ports, &mismatch_error);
    CHECK(!mismatch.has_value());
    CHECK(Contains(mismatch_error, "E_CONTEXT_TYPE_MISMATCH"));
    CHECK(Contains(mismatch_error, raw));
    CHECK(Contains(mismatch_error, "Sample"));

    // ---- 2. TypeDesc 自身过期（哈希与字段表不符）→ E_CONTEXT_TYPE_INVALID ----
    keel::idl::TypeDesc stale = kSampleType;
    stale.layout_hash ^= 1u;
    std::vector<PortAccess> stale_ports = PortsFor(graph, "p15");
    for (PortAccess& port : stale_ports) {
        port.type = &stale;
    }
    std::string stale_error;
    std::optional<Context> stale_context = Context::Build(graph, "p15", stale_ports, &stale_error);
    CHECK(!stale_context.has_value());
    CHECK(Contains(stale_error, "E_CONTEXT_TYPE_INVALID"));

    // ---- 3. 通道没有声明线格式而清单声明了 → E_CONTEXT_TYPE_UNDECLARED ----
    ChannelSpec bare_channel;
    const std::string bare = UniqueName("typed_bare");
    bare_channel.name = bare;
    bare_channel.payload_bytes = sizeof(Sample);
    bare_channel.history = 2;
    bare_channel.delivery = keel::deploy::Delivery::kQueue;
    bare_channel.subscribers = 0;
    GraphSpec bare_graph;
    bare_graph.channels = {bare_channel};
    bare_graph.components = {MakeComponent("writer", "p15b", {}, {bare})};
    std::vector<PortAccess> bare_ports = PortsFor(bare_graph, "p15b");
    for (PortAccess& port : bare_ports) {
        port.type = &kSampleType;
    }
    std::string undeclared_error;
    std::optional<Context> undeclared =
        Context::Build(bare_graph, "p15b", bare_ports, &undeclared_error);
    CHECK(!undeclared.has_value());
    CHECK(Contains(undeclared_error, "E_CONTEXT_TYPE_UNDECLARED"));

    // ---- 4. 正向对照：声明一致时 Build 成功（否则上面的拒绝没有区分度） ----
    std::vector<PortAccess> good_ports = PortsFor(graph, "p15");
    for (PortAccess& port : good_ports) {
        port.type = &kSampleType;
    }
    std::string good_error;
    std::optional<Context> good = Context::Build(graph, "p15", good_ports, &good_error);
    CHECK(good.has_value());
    if (!good.has_value()) {
        Fail(__FILE__, __LINE__, "类型一致时 Build 失败：" + good_error);
    }
}

// ---------------------------------------------------------------- 16. many 契约

void TestManyRejectedWithoutPrevalidation() {
    std::printf("[case] many=true + 1 发布者：调用方不先 Validate，Build 也必须拒绝\n");
    const std::string out = UniqueName("many_out");
    GraphSpec graph;
    graph.channels = {MakeChannel(out, kSampleType, 2, keel::deploy::Delivery::kQueue, 1, true)};
    graph.components = {MakeComponent("solo", "p16", {}, {out})};

    // 关键：这里**故意**不先调用 deploy::Validate，直接 Build。Build 的第一步
    // 就是 Validate；公共 API 没有"只装配、不校验"的重载。
    std::string error;
    const std::optional<Context> context = Context::Build(graph, "p16", &error);
    CHECK(!context.has_value());
    CHECK(Contains(error, "E_MANY_UNSUPPORTED"));
    CHECK(Contains(error, "many=true"));
    CHECK(Contains(error, out));
    CHECK(Contains(error, "1 个发布者"));
    CHECK(Contains(error, "Merger"));
    // 1 个发布者不是 E_CONTEXT_MULTI_WRITER 的形状：诊断必须指向 many 本身，
    // 而不是"装配层发现两个写者"。Validate 已报 many 时也不叠加 Context 守卫。
    CHECK(!Contains(error, "E_CONTEXT_MULTI_WRITER"));
    CHECK(!Contains(error, "E_CONTEXT_MANY_UNSUPPORTED"));

    // 事后对照：Validate 对同一张图的判据与 Build 一致（不是两套规则）。
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(keel::deploy::HasError(diagnostics));
    CHECK(Contains(keel::deploy::Format(diagnostics), "E_MANY_UNSUPPORTED"));

    // 正向对照：只把 many 改成 false，同一张图必须能 Build（拒绝来自声明本身）。
    GraphSpec ok_graph = graph;
    ok_graph.channels[0].many = false;
    std::string ok_error;
    std::optional<Context> ok_context = Context::Build(ok_graph, "p16", &ok_error);
    CHECK(ok_context.has_value());
    if (!ok_context.has_value()) {
        Fail(__FILE__, __LINE__, "many=false 的同一张图 Build 失败：" + ok_error);
    }
}

}  // namespace

int main() {
    TestThreeComponentsTwoChannels();
    TestTypoFailsAtBuild();
    TestWarningsPreserved();
    TestSharedInputHasIndependentReaders();
    TestTypeMismatch();
    TestTwoProcesses();
    TestParamsThroughContext();
    TestValidateAndBuildNeverDiverge();
    TestAssemblyFailuresAreStillBuildFailures();
    TestDerivationRules();
    TestLoanThroughContext();
    TestHealthThroughContext();
    TestMetricsThroughContext();
    TestShouldAbortStopsExecutor();
    TestGetTypedFrame();
    TestTypedPortChecksAtBuild();
    TestManyRejectedWithoutPrevalidation();

    if (g_failures == 0) {
        std::printf("\ncontext_test: 全部通过（%d 项断言）\n", g_checks);
        return 0;
    }
    std::printf("\ncontext_test: %d/%d 项断言失败\n", g_failures, g_checks);
    return 1;
}
