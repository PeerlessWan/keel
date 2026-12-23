// ports_test.cc —— 类型化端口层（include/keel/ports.h）的测试。
//
// 这组用例要钉住的不是"能拿到指针"，而是这层承诺的四条边界：
//
//   1. **声明即清单**：`ComponentPorts::Accesses()` 由端口自己生成，通道名、方向、
//      线格式在声明处只写一次；严格 Build 用的清单不可能与端口声明不一致。
//   2. **编译期 vs Build 期分得清**：`T` 不能零拷贝直读是 `static_assert`（编不过）；
//      同尺寸不同字段顺序的线格式错配是 **Build 期** `E_CONTEXT_TYPE_MISMATCH`
//      （错误信息里带两边的 layout_hash 与 size，能看出"不是尺寸问题"）。
//   3. **零拷贝写在类型层面闭合**：`OutputPort<Pose>::Loan()` 拿到的是 `Pose*`，
//      `capacity == sizeof(Pose)`，`Commit()` 不需要调用方填长度。
//   4. **Frame<T> 恰好归还一次**：逐帧读不漏帧、多调 `Release` 幂等、move 后源对象
//      为空、借用中析构等于归还；同时两个未归还的借用会被拒绝而不是静默丢帧。
//
// 另外覆盖：与 `ctx.Get<T>` / `ctx.Publish` 共存（不替代 Context）、Bind 期的五类
// 失败（名字/方向/换名重绑/尺寸/描述配错类型）、`kLatest` 通道上的类型化读。
//
// 编译期拒绝的复现（第 4 组用例，正常构建不会触发）：
//   g++ -std=c++17 -Iinclude -DKEEL_PORTS_SHOW_COMPILE_ERROR -fsyntax-only tests/ports_test.cc
// 预期输出里能看到 `KEEL_PORTS_ZERO_COPY_REASON` 的 static_assert 文本。
//
// 退出码 0 表示全部通过。

#include "keel/ports.h"

#include "keel/channel.h"
#include "keel/context.h"
#include "keel/deployment.h"
#include "keel/idl.h"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <unistd.h>

namespace {

using keel::ComponentContext;
using keel::Context;
using keel::PortAccess;
using keel::PortDirection;
using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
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

// ---------------------------------------------------------------- 线格式

/// 32 B，五个字段。字段顺序（= 布局）是这条通道的线格式。
struct Pose {
    uint64_t stamp_ns = 0;
    double x = 0.0;
    double y = 0.0;
    uint32_t flags = 0;
    uint32_t seq = 0;
};
static_assert(sizeof(Pose) == 32, "Pose 必须是 32 B（通道布局按它算）");
static_assert(keel::idl::IsZeroCopySafe<Pose>(), "Pose 必须能零拷贝直读");

constexpr keel::idl::FieldDesc kPoseFields[] = {
    KEEL_FIELD(Pose, stamp_ns), KEEL_FIELD(Pose, x),   KEEL_FIELD(Pose, y),
    KEEL_FIELD(Pose, flags),    KEEL_FIELD(Pose, seq),
};
constexpr keel::idl::TypeDesc kPoseType = keel::idl::MakeTypeDesc<Pose>("Pose", kPoseFields, 5);
static_assert(kPoseType.size == sizeof(Pose), "TypeDesc::size 必须等于 sizeof(Pose)");
// 编译期把"Pose 与它的线格式"钉在一起：desc.size 与 sizeof 不符时这一行就编不过。
KEEL_WIRE_TYPE(Pose, kPoseType);

/// 同尺寸（32 B）、字段换序。类型名故意也叫 "Pose"：差异只在布局，不在名字。
/// 这是"同尺寸不同布局"的标准反例（与 context_test 的 Sample/SampleSwapped 同构）。
struct PoseSwapped {
    double x = 0.0;
    double y = 0.0;
    uint64_t stamp_ns = 0;
    uint32_t flags = 0;
    uint32_t seq = 0;
};
static_assert(sizeof(PoseSwapped) == sizeof(Pose), "两个类型必须同尺寸");
static_assert(keel::idl::IsZeroCopySafe<PoseSwapped>(), "PoseSwapped 必须能零拷贝直读");

constexpr keel::idl::FieldDesc kPoseSwappedFields[] = {
    KEEL_FIELD(PoseSwapped, x),     KEEL_FIELD(PoseSwapped, y),   KEEL_FIELD(PoseSwapped, stamp_ns),
    KEEL_FIELD(PoseSwapped, flags), KEEL_FIELD(PoseSwapped, seq),
};
constexpr keel::idl::TypeDesc kPoseSwappedType =
    keel::idl::MakeTypeDesc<PoseSwapped>("Pose", kPoseSwappedFields, 5);
static_assert(kPoseSwappedType.size == kPoseType.size, "两个描述必须同尺寸");
static_assert(kPoseSwappedType.layout_hash != kPoseType.layout_hash,
              "字段换序必须改变 layout_hash，否则同尺寸错配挡不住");
KEEL_WIRE_TYPE(PoseSwapped, kPoseSwappedType);

/// 4 B：用来造"尺寸不符"的通道（Bind 期的 `payload_bytes != sizeof(T)` 分支）。
struct Tiny {
    uint32_t value = 0;
};
static_assert(keel::idl::IsZeroCopySafe<Tiny>(), "Tiny 必须能零拷贝直读");

constexpr keel::idl::FieldDesc kTinyFields[] = {KEEL_FIELD(Tiny, value)};
constexpr keel::idl::TypeDesc kTinyType = keel::idl::MakeTypeDesc<Tiny>("Tiny", kTinyFields, 1);
KEEL_WIRE_TYPE(Tiny, kTinyType);

/// 不是 trivially copyable：`InputPort<NotPod>` / `OutputPort<NotPod>` /
/// `ChannelLoan<NotPod>` 都会在**编译期**被 static_assert 拒绝。
struct NotPod {
    std::string name;
};
static_assert(!keel::idl::IsZeroCopySafe<NotPod>(), "NotPod 必须不可零拷贝直读");
static_assert(!keel::ports::IsWirePayload<NotPod>(), "NotPod 不是合法的端口载荷");
static_assert(keel::ports::IsWirePayload<Pose>(), "Pose 是合法的端口载荷");

/// 对齐超过 Ring 载荷区上限（64 B）：零拷贝 reinterpret_cast 可能非对齐。
struct alignas(128) OverAligned {
    uint64_t lanes[16];
};
static_assert(alignof(OverAligned) > 64, "OverAligned 的对齐必须超过 64 B");
static_assert(!keel::ports::IsWirePayload<OverAligned>(),
              "对齐超过 64 B 的类型不是合法的端口载荷（Ring 载荷区按 64 B 对齐）");

// 第 4 组用例：**故意编不过**的一行。正常构建不会看到它，复现命令见文件头。
#if defined(KEEL_PORTS_SHOW_COMPILE_ERROR)
keel::ports::InputPort<NotPod> kNeverCompiles;
#endif

// ---------------------------------------------------------------- 构造辅助

/// 每次生成唯一名字：段名就是通道名，测试之间、并发测试进程之间都不能撞。
std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    return std::string("keel_ports_") + tag + "_" +
           std::to_string(static_cast<uint64_t>(::getpid())) + "_" + std::to_string(counter);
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

/// 两个组件（writer -> channel -> reader）一条通道的最小图。
///
/// `declared` 是**图里**声明的线格式（不是端口声明的）：两者不一致正是第 3 组用例
/// 要制造的局面。组件侧也声明期望类型，免得 Build 多出一条 W_TYPE_UNCHECKED 警告。
GraphSpec MakePipeline(const std::string& process, const std::string& channel,
                       const keel::idl::TypeDesc& declared, keel::deploy::Delivery delivery,
                       size_t history, size_t subscribers) {
    ChannelSpec spec;
    spec.name = channel;
    keel::SetChannelType(spec, declared);
    spec.history = history;
    spec.delivery = delivery;
    spec.subscribers = subscribers;

    const keel::deploy::TypeId id = keel::TypeIdFrom(declared);
    ComponentSpec writer = MakeComponent("writer", process, {}, {channel});
    writer.output_types[channel] = id;
    ComponentSpec reader = MakeComponent("reader", process, {channel}, {});
    reader.input_types[channel] = id;

    GraphSpec graph;
    graph.channels = {spec};
    graph.components = {writer, reader};
    return graph;
}

// ---------------------------------------------------------------- 端口声明

struct WriterPorts final : keel::ports::ComponentPorts {
    explicit WriterPorts(const char* channel)
        : ComponentPorts("writer"), pose{*this, channel, &kPoseType} {}

    keel::ports::OutputPort<Pose> pose;
};

struct ReaderPorts final : keel::ports::ComponentPorts {
    explicit ReaderPorts(const char* channel)
        : ComponentPorts("reader"), pose{*this, channel, &kPoseType} {}

    keel::ports::InputPort<Pose> pose;
};

/// 端口声明的线格式与图里不同（同尺寸、字段换序）：Build 期拒绝用。
struct SwappedReaderPorts final : keel::ports::ComponentPorts {
    explicit SwappedReaderPorts(const char* channel)
        : ComponentPorts("reader"), pose{*this, channel, &kPoseSwappedType} {}

    keel::ports::InputPort<Pose> pose;
};

/// 端口声明的描述连尺寸都不对（`InputPort<Pose>` 配了 `Tiny` 的描述）：Bind 期拒绝用。
struct WrongDescReaderPorts final : keel::ports::ComponentPorts {
    explicit WrongDescReaderPorts(const char* channel)
        : ComponentPorts("reader"), pose{*this, channel, &kTinyType} {}

    keel::ports::InputPort<Pose> pose;
};

/// 图里声明的是 Tiny（4 B），端口是 Pose（32 B）：Bind 期"尺寸不符"用。
struct WriterPortsPoseOnTiny final : keel::ports::ComponentPorts {
    explicit WriterPortsPoseOnTiny(const char* channel)
        : ComponentPorts("writer"), pose{*this, channel, &kPoseType} {}

    keel::ports::OutputPort<Pose> pose;
};

struct ReaderPortsPoseOnTiny final : keel::ports::ComponentPorts {
    explicit ReaderPortsPoseOnTiny(const char* channel)
        : ComponentPorts("reader"), in{*this, channel, &kPoseType} {}

    keel::ports::InputPort<Pose> in;
};

/// 端口名故意写错：BindAll 的聚合错误用。
struct TypoPorts final : keel::ports::ComponentPorts {
    TypoPorts()
        : ComponentPorts("reader"),
          first{*this, "no_such_input_a"},
          second{*this, "no_such_input_b"} {}

    keel::ports::InputPort<Pose> first;
    keel::ports::InputPort<Pose> second;
};

Pose MakePose(uint64_t stamp, double x, double y, uint32_t flags, uint32_t seq) {
    Pose pose;
    pose.stamp_ns = stamp;
    pose.x = x;
    pose.y = y;
    pose.flags = flags;
    pose.seq = seq;
    return pose;
}

// ---------------------------------------------------------------- 1. 端到端

void TestEndToEndTypedPorts() {
    std::printf("[case] InputPort<Pose>/OutputPort<Pose>：Bind → Publish → Read，值逐字段正确\n");
    const std::string channel = UniqueName("pose");
    const GraphSpec graph =
        MakePipeline("p1", channel, kPoseType, keel::deploy::Delivery::kQueue, 4, 1);

    WriterPorts writer_ports(channel.c_str());
    ReaderPorts reader_ports(channel.c_str());

    // 声明即清单：数量/组件名/方向/类型都来自端口声明，没有手写 PortAccess。
    CHECK(writer_ports.size() == 1);
    CHECK(reader_ports.size() == 1);
    CHECK(writer_ports.component_name() != nullptr);
    CHECK(std::string(writer_ports.component_name()) == "writer");
    CHECK(Contains(writer_ports.Describe(), channel + "(输出):Pose"));
    CHECK(Contains(reader_ports.Describe(), channel + "(输入):Pose"));

    std::vector<PortAccess> accesses = writer_ports.Accesses();
    reader_ports.AppendAccesses(accesses);
    CHECK(accesses.size() == 2);
    CHECK(accesses[0].component == "writer");
    CHECK(accesses[0].channel == channel);
    CHECK(accesses[0].direction == PortDirection::kOutput);
    CHECK(accesses[0].type == &kPoseType);  // 描述指针原样交给 Build
    CHECK(accesses[1].component == "reader");
    CHECK(accesses[1].direction == PortDirection::kInput);
    CHECK(accesses[1].type == &kPoseType);

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p1", accesses, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    CHECK(error.empty());
    ComponentContext* writer = context->For("writer");
    ComponentContext* reader = context->For("reader");
    CHECK(writer != nullptr);
    CHECK(reader != nullptr);
    if (writer == nullptr || reader == nullptr) {
        return;
    }

    CHECK(!writer_ports.pose.bound());
    CHECK(!writer_ports.pose.Publish(MakePose(1, 0.0, 0.0, 0, 0)));  // 未 Bind 不能写
    CHECK(Contains(writer_ports.pose.last_error(),
                   "还没 Bind"));  // 错误信息说明是 Bind 期问题

    CHECK(writer_ports.BindAll(*writer, &error));
    CHECK(error.empty());
    CHECK(reader_ports.BindAll(*reader, &error));
    CHECK(error.empty());
    CHECK(writer_ports.pose.bound());
    CHECK(reader_ports.pose.bound());
    CHECK(writer_ports.pose.context() == writer);

    for (uint64_t i = 0; i < 3; ++i) {
        const Pose pose =
            MakePose(1000 + i, 1.0 + static_cast<double>(i), -2.0 - static_cast<double>(i),
                     0x10u + static_cast<uint32_t>(i), static_cast<uint32_t>(i));
        CHECK(writer_ports.pose.Publish(pose));
    }
    CHECK(writer_ports.pose.last_error().empty());

    keel::Frame<Pose> frame;
    for (uint64_t i = 0; i < 3; ++i) {
        CHECK(reader_ports.pose.Read(frame));
        CHECK(frame.seq() == i);  // 读一帧推进一格：既没漏也没重复
        CHECK(frame.bytes() == sizeof(Pose));
        CHECK(frame->stamp_ns == 1000 + i);
        CHECK(frame->x == 1.0 + static_cast<double>(i));
        CHECK(frame->y == -2.0 - static_cast<double>(i));
        CHECK(frame->flags == 0x10u + i);
        CHECK(frame->seq == i);
    }
    CHECK(!reader_ports.pose.Read(frame));          // 抽干了
    CHECK(reader_ports.pose.last_error().empty());  // 没有新帧不是错误
    std::printf("  严格清单 2 条 / 3 帧逐帧 seq 0→2 / 抽干后 last_error 为空\n");
}

// ---------------------------------------------------------------- 2. 零拷贝写

void TestTypedLoan() {
    std::printf(
        "[case] OutputPort<Pose>::Loan()：段内直写、capacity==sizeof(T)、Commit 不带长度\n");
    const std::string channel = UniqueName("loan");
    const GraphSpec graph =
        MakePipeline("p1", channel, kPoseType, keel::deploy::Delivery::kQueue, 4, 1);
    WriterPorts writer_ports(channel.c_str());
    ReaderPorts reader_ports(channel.c_str());

    std::vector<PortAccess> accesses = writer_ports.Accesses();
    reader_ports.AppendAccesses(accesses);
    std::string error;
    std::optional<Context> context = Context::Build(graph, "p1", accesses, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    CHECK(writer_ports.BindAll(*context->For("writer"), &error));
    CHECK(reader_ports.BindAll(*context->For("reader"), &error));

    // ---- 零拷贝写：拿到 Pose*，直接写字段 ----
    keel::ports::ChannelLoan<Pose> loan = writer_ports.pose.Loan();
    CHECK(static_cast<bool>(loan));
    CHECK(loan.error().empty());
    CHECK(loan.capacity() == sizeof(Pose));  // 槽位正好是一个 Pose
    CHECK(loan.seq() == 0);
    const size_t loan_capacity = loan.capacity();  // Commit 之后裸句柄会把 capacity 清零
    Pose* pose = loan.get();
    CHECK(pose != nullptr);
    pose->stamp_ns = 7777;
    pose->x = 3.5;
    pose->y = 4.5;
    pose->flags = 9;
    pose->seq = 11;
    CHECK(loan.Commit());
    CHECK(!static_cast<bool>(loan));  // 提交后句柄失效（类型没丢，尺寸也没丢）
    CHECK(!loan.Commit());            // 重复提交 false，不崩溃

    keel::Frame<Pose> frame;
    CHECK(reader_ports.pose.Read(frame));
    CHECK(frame->stamp_ns == 7777);
    CHECK(frame->x == 3.5);
    CHECK(frame->y == 4.5);
    CHECK(frame->flags == 9u);
    CHECK(frame->seq == 11u);
    CHECK(frame.seq() == 0);

    // ---- Discard：不产生帧、不推进序号 ----
    keel::ports::ChannelLoan<Pose> discarded = writer_ports.pose.Loan();
    CHECK(static_cast<bool>(discarded));
    discarded->stamp_ns = 1;
    discarded.Discard();
    CHECK(!static_cast<bool>(discarded));
    CHECK(!reader_ports.pose.Read(frame));  // 读者什么也看不到

    // ---- 未提交就析构 = Discard ----
    {
        keel::ports::ChannelLoan<Pose> abandoned = writer_ports.pose.Loan();
        CHECK(static_cast<bool>(abandoned));
        abandoned->stamp_ns = 2;
    }
    CHECK(!reader_ports.pose.Read(frame));

    // ---- 同一通道只允许一笔未完成的 loan：第二笔失败且原因可读 ----
    keel::ports::ChannelLoan<Pose> first = writer_ports.pose.Loan();
    CHECK(static_cast<bool>(first));
    keel::ports::ChannelLoan<Pose> second = writer_ports.pose.Loan();
    CHECK(!static_cast<bool>(second));
    CHECK(!second.error().empty());  // 失败原因跟着句柄一起回来
    CHECK(Contains(writer_ports.pose.last_error(), "kBusy"));
    // Discard 掉的两笔 loan 把槽位内容改成了垃圾（Ring 不会清零），所以这里必须
    // 完整写一遍再提交——否则读到的会是上一笔 Discard 留下的半截数据。
    *first = MakePose(4242, 8.0, 9.0, 5, 3);
    CHECK(first.Commit());

    // Discard 掉的 loan 没有推进序号：这一帧仍然是 seq=1。
    CHECK(reader_ports.pose.Read(frame));
    CHECK(frame.seq() == 1);
    CHECK(frame->stamp_ns == 4242);
    CHECK(frame->x == 8.0);
    CHECK(frame->seq == 3u);

    // ---- 端口未 Bind 时 Loan 返回空句柄，不崩溃 ----
    keel::ports::OutputPort<Pose> unbound;
    const keel::ports::ChannelLoan<Pose> never = unbound.Loan();
    CHECK(!static_cast<bool>(never));
    CHECK(Contains(unbound.last_error(), "还没 Bind"));
    std::printf("  段内直写 5 个字段 → 读者逐字段对上；容量=%zu；Discard/析构/重复提交都不产生帧\n",
                loan_capacity);
}

// ---------------------------------------------------------------- 3. Build 期类型错配

void TestSameSizeDifferentLayoutFailsAtBuild() {
    std::printf("[case] 同尺寸不同字段顺序 → **Build 期** E_CONTEXT_TYPE_MISMATCH（不是运行期）\n");
    const std::string channel = UniqueName("mismatch");
    const GraphSpec graph =
        MakePipeline("p1", channel, kPoseType, keel::deploy::Delivery::kQueue, 4, 1);

    // 图里是 Pose；端口声明的是 PoseSwapped（32 B 对 32 B，只有字段顺序不同）。
    WriterPorts writer_ports(channel.c_str());
    SwappedReaderPorts reader_ports(channel.c_str());
    std::vector<PortAccess> accesses = writer_ports.Accesses();
    reader_ports.AppendAccesses(accesses);
    CHECK(accesses.size() == 2);
    CHECK(accesses[1].type == &kPoseSwappedType);

    std::string error;
    std::optional<Context> context = Context::Build(graph, "p1", accesses, &error);
    CHECK(!context.has_value());  // ← 段一个都没建，失败在 Build 期
    CHECK(Contains(error, "E_CONTEXT_TYPE_MISMATCH"));
    // 两边的 layout_hash 都在错误信息里：能直接看出是布局不同而不是尺寸不同。
    CHECK(Contains(error, keel::ports::detail::Hex64(kPoseType.layout_hash)));
    CHECK(Contains(error, keel::ports::detail::Hex64(kPoseSwappedType.layout_hash)));
    CHECK(Contains(error, "size=32"));
    CHECK(!Contains(error, "size=4"));  // 尺寸一样：差的不是 size
    std::printf("  Build 拒绝：E_CONTEXT_TYPE_MISMATCH（size 都是 32，layout_hash 不同）\n");

    // 正向对照：同一个图，端口声明改成图里的类型就能 Build。
    WriterPorts good_writer(channel.c_str());
    ReaderPorts good_reader(channel.c_str());
    std::vector<PortAccess> good_accesses = good_writer.Accesses();
    good_reader.AppendAccesses(good_accesses);
    std::optional<Context> good = Context::Build(graph, "p1", good_accesses, &error);
    CHECK(good.has_value());
    if (!good.has_value()) {
        Fail(__FILE__, __LINE__, "正向对照 Build 失败：" + error);
    }

    // 清单里组件名空着 → Build 必须失败（不生成"碰巧通过"的清单）。
    std::vector<PortAccess> unnamed = writer_ports.Accesses("");
    ReaderPorts unnamed_reader(channel.c_str());
    unnamed_reader.AppendAccesses(unnamed, "");
    const std::optional<Context> rejected = Context::Build(graph, "p1", unnamed, &error);
    CHECK(!rejected.has_value());
    CHECK(Contains(error, "E_CONTEXT_UNKNOWN_COMPONENT"));
}

// ---------------------------------------------------------------- 4. 编译期拒绝

void TestCompileTimeRejectionIsStatic() {
    std::printf("[case] T 不可零拷贝直读 → **编译期**拒绝（static_assert，本用例只钉住判据）\n");
    // 判据：这三个谓词在编译期就有答案，`InputPort<T>`/`OutputPort<T>`/`ChannelLoan<T>`
    // 的类体内各有一份 static_assert，实例化即求值。
    CHECK(!keel::ports::IsWirePayload<NotPod>());
    CHECK(!keel::idl::IsZeroCopySafe<NotPod>());
    CHECK(keel::ports::IsWirePayload<Pose>());
    CHECK(!keel::ports::IsWirePayload<OverAligned>());  // 对齐超过 64 B 也拒绝

    // 真正被编译器拒绝的写法（打开 -DKEEL_PORTS_SHOW_COMPILE_ERROR 就能看到）：
    //
    //     keel::ports::InputPort<NotPod> bad{"chal", nullptr};
    //     error: static_assert failed: KEEL_PORTS_ZERO_COPY_REASON ...
    //
    // 之所以不在本文件里常驻这个负例：一个必须编不过的用例会让整份测试编不出来，
    // 只能靠"预期失败"的构建脚本表达；这里用一行宏开关替代，命令见文件头。
    std::printf(
        "  编译期判据成立（NotPod / OverAligned 都不合格）；负例见 "
        "-DKEEL_PORTS_SHOW_COMPILE_ERROR\n");
}

// ---------------------------------------------------------------- 5. Frame RAII

void TestFrameLifetime() {
    std::printf("[case] Frame<Pose>：恰好归还一次、幂等 Release、复用不跳帧、借用中析构不崩\n");
    const std::string channel = UniqueName("frame");
    const GraphSpec graph =
        MakePipeline("p1", channel, kPoseType, keel::deploy::Delivery::kQueue, 16, 1);
    WriterPorts writer_ports(channel.c_str());
    ReaderPorts reader_ports(channel.c_str());
    std::vector<PortAccess> accesses = writer_ports.Accesses();
    reader_ports.AppendAccesses(accesses);
    std::string error;
    std::optional<Context> context = Context::Build(graph, "p1", accesses, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    CHECK(writer_ports.BindAll(*context->For("writer"), &error));
    CHECK(reader_ports.BindAll(*context->For("reader"), &error));

    // 先发 10 帧（depth=16，够用）。seq 0..9。
    for (uint64_t i = 0; i < 10; ++i) {
        CHECK(writer_ports.pose.Publish(MakePose(100 + i, 0.0, 0.0, 0, static_cast<uint32_t>(i))));
    }

    // ---- 复用同一个 Frame 逐帧读：Read 会先归还上一帧，所以不会撞"上一帧还没归还" ----
    keel::Frame<Pose> frame;
    for (uint64_t i = 0; i < 4; ++i) {
        CHECK(reader_ports.pose.Read(frame));
        CHECK(frame.seq() == i);  // 严格连续：多归还一次就会跳帧
        CHECK(frame->stamp_ns == 100 + i);
    }

    // ---- Release 幂等：多调两次不会跳帧、不崩溃 ----
    CHECK(reader_ports.pose.Read(frame));
    CHECK(frame.seq() == 4);
    frame.Release();
    frame.Release();
    frame.Release();
    CHECK(!frame);  // 归还后为空
    CHECK(reader_ports.pose.Read(frame));
    CHECK(frame.seq() == 5);  // 没有因为重复 Release 跳到 6

    // ---- move：源对象变空（不再持有借用），目标负责归还 ----
    keel::Frame<Pose> moved(std::move(frame));
    CHECK(!frame);
    CHECK(moved.seq() == 5);
    frame = std::move(moved);
    CHECK(!moved);
    CHECK(frame.seq() == 5);
    frame.Release();

    // ---- 借用中析构 = 归还（不崩溃）；下一帧照常读得到 ----
    {
        keel::Frame<Pose> scoped;
        CHECK(reader_ports.pose.Read(scoped));
        CHECK(scoped.seq() == 6);
    }  // 析构归还
    CHECK(reader_ports.pose.Read(frame));
    CHECK(frame.seq() == 7);
    // 注意：frame 此刻还持着第 7 帧。后面要用 a/b 两个新 Frame 演示"同时两笔借用"，
    // 所以必须先把 frame 归还——同一订阅者只允许一个未归还的 Frame。
    frame.Release();
    CHECK(!frame);

    // ---- 同时两个未归还的借用：第二个被拒绝（不是静默丢帧） ----
    keel::Frame<Pose> a;
    keel::Frame<Pose> b;
    CHECK(reader_ports.pose.Read(a));
    CHECK(a.seq() == 8);
    CHECK(!reader_ports.pose.Read(b));
    CHECK(!reader_ports.pose.last_error().empty());
    CHECK(Contains(reader_ports.pose.last_error(), "还没归还"));
    a.Release();
    CHECK(reader_ports.pose.Read(b));  // 归还后立刻能借
    CHECK(b.seq() == 9);               // 只推进了一格：拒绝的那次没有偷走一帧
    b.Release();

    // ---- 借用期间销毁 Context 是**未定义**的（Frame 持有 Subscriber*）：
    //      正确做法是让所有 Frame 先离开作用域再销毁 Context。本函数里 frame 等
    //      局部对象都在 context 之后声明，析构顺序自动满足这条约定。
    CHECK(!frame);  // 已归还
    CHECK(!a);
    CHECK(!b);
    std::printf("  seq 0→9 连续无跳帧；重复 Release / move / 借用中析构都不漏还；双借用被拒\n");
}

// ---------------------------------------------------------------- 6. 与 Context 共存

void TestCoexistsWithRawContext() {
    std::printf(
        "[case] 与 ctx.Get<T>/ctx.Publish 共存；Bind 期五类失败（名字/方向/换名/尺寸/描述）分层\n");
    const std::string channel = UniqueName("coexist");
    const GraphSpec graph =
        MakePipeline("p1", channel, kPoseType, keel::deploy::Delivery::kQueue, 8, 1);
    WriterPorts writer_ports(channel.c_str());
    ReaderPorts reader_ports(channel.c_str());
    std::vector<PortAccess> accesses = writer_ports.Accesses();
    reader_ports.AppendAccesses(accesses);
    std::string error;
    std::optional<Context> context = Context::Build(graph, "p1", accesses, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        Fail(__FILE__, __LINE__, "Build 失败：" + error);
        return;
    }
    CHECK(writer_ports.BindAll(*context->For("writer"), &error));
    CHECK(reader_ports.BindAll(*context->For("reader"), &error));

    // 同一订阅者上，端口借用与 ctx.Get<T> 不能同时持有（BorrowFrame 的既有规则）。
    CHECK(writer_ports.pose.Publish(MakePose(1, 0.5, 0.25, 3, 1)));
    {
        keel::Frame<Pose> frame;
        CHECK(reader_ports.pose.Read(frame));
        CHECK(frame->stamp_ns == 1);
    }
    {
        keel::Frame<Pose> raw = context->For("reader")->Get<Pose>(channel.c_str());
        CHECK(!raw);                                         // 这一帧已经被端口读走了
        CHECK(context->For("reader")->LastError().empty());  // "没有新帧"不是错误
    }
    // 裸 API 发布、端口读：两条写法共享同一条通道，互不干扰。
    Pose pose = MakePose(2, 1.5, 2.5, 7, 2);
    CHECK(context->For("writer")->Publish(channel.c_str())->Publish(&pose, sizeof(pose)));
    {
        keel::Frame<Pose> frame;
        CHECK(reader_ports.pose.Read(frame));
        CHECK(frame->stamp_ns == 2);
        CHECK(frame->x == 1.5);
    }

    // ---- Bind 期失败 1：名字不在这个组件的输入里 ----
    keel::ports::InputPort<Pose> mistyped;
    CHECK(!mistyped.Bind(*context->For("reader"), "no_such_channel"));
    CHECK(Contains(mistyped.last_error(), "[Bind 期]"));
    CHECK(Contains(mistyped.last_error(), "没有名为"));
    CHECK(!mistyped.bound());

    // ---- Bind 期失败 2：方向反了（拿输入通道当输出端口绑） ----
    keel::ports::OutputPort<Pose> reversed;
    CHECK(!reversed.Bind(*context->For("reader"), channel.c_str()));
    CHECK(Contains(reversed.last_error(), "输出通道"));

    // ---- Bind 期失败 3：一个端口换名字重绑 ----
    keel::ports::InputPort<Pose> rename;
    CHECK(rename.Bind(*context->For("reader"), channel.c_str()));
    CHECK(rename.bound());
    CHECK(!rename.Bind(*context->For("reader"), "another_channel"));
    CHECK(Contains(rename.last_error(), "已在声明处绑定通道"));

    // ---- 未注册的端口也能用（轻模式）：名字在 Bind 时给，不参与 Accesses() ----
    keel::ports::InputPort<Pose> light;
    CHECK(light.context() == nullptr);
    CHECK(light.Bind(*context->For("reader"), channel.c_str()));
    CHECK(light.bound());

    // ---- kLatest 通道上的类型化读：钉槽后可以借用 ----
    const std::string latest = UniqueName("latest");
    const GraphSpec latest_graph =
        MakePipeline("p2", latest, kPoseType, keel::deploy::Delivery::kLatest, 4, 1);
    WriterPorts latest_writer(latest.c_str());
    ReaderPorts latest_reader(latest.c_str());
    std::vector<PortAccess> latest_accesses = latest_writer.Accesses();
    latest_reader.AppendAccesses(latest_accesses);
    std::optional<Context> latest_context =
        Context::Build(latest_graph, "p2", latest_accesses, &error);
    CHECK(latest_context.has_value());
    if (latest_context.has_value()) {
        CHECK(latest_writer.BindAll(*latest_context->For("writer"), &error));
        CHECK(latest_reader.BindAll(*latest_context->For("reader"), &error));
        CHECK(latest_writer.pose.Publish(MakePose(3, 0.0, 0.0, 0, 3)));
        keel::Frame<Pose> frame;
        CHECK(latest_reader.pose.Read(frame));
        CHECK(frame->stamp_ns == 3);
    }

    // ---- Bind 期失败 4：尺寸不符。图里声明 Tiny（4 B），端口是 Pose（32 B）。
    //      宽松 Build（不传清单）看不到端口的 sizeof(T)，因此这一层错误只能在 Bind 期
    //      暴露——这正好说明"为什么类型化端口必须配 Accesses() 一起用"。
    const std::string tiny = UniqueName("tiny");
    const GraphSpec tiny_graph =
        MakePipeline("p3", tiny, kTinyType, keel::deploy::Delivery::kQueue, 4, 1);
    WriterPortsPoseOnTiny tiny_writer(tiny.c_str());
    ReaderPortsPoseOnTiny tiny_reader(tiny.c_str());
    std::optional<Context> tiny_context = Context::Build(tiny_graph, "p3", &error);  // 宽松模式
    CHECK(tiny_context.has_value());
    if (tiny_context.has_value()) {
        CHECK(!tiny_reader.BindAll(*tiny_context->For("reader"), &error));
        CHECK(!tiny_reader.in.bound());
        CHECK(Contains(tiny_reader.in.last_error(), "[Bind 期]"));
        CHECK(Contains(tiny_reader.in.last_error(), "payload_bytes"));
        CHECK(Contains(tiny_reader.in.last_error(), "sizeof(T)=32"));
        CHECK(Contains(error, "端口绑定失败 1 / 1"));
        // 写侧同样拒绝：尺寸不符不会因为方向不同就放过。
        std::string writer_error;
        CHECK(!tiny_writer.BindAll(*tiny_context->For("writer"), &writer_error));
        CHECK(Contains(tiny_writer.pose.last_error(), "payload_bytes"));
    }

    // ---- Bind 期失败 5：描述配错了类型（InputPort<Pose> 配 Tiny 的描述）。
    //      通道声明的尺寸与 sizeof(Pose) 一致，所以"尺寸"这一关过得去；拦住它的是
    //      TypeDesc::size 与 sizeof(T) 的对照。同尺寸不同布局的对照**不在这里**，
    //      那是 Build 期 layout_hash 的活（见第 3 组用例）。
    const std::string wrong_channel = UniqueName("wrongdesc");
    const GraphSpec wrong_graph =
        MakePipeline("p4", wrong_channel, kPoseType, keel::deploy::Delivery::kQueue, 4, 1);
    WrongDescReaderPorts wrong(wrong_channel.c_str());
    std::optional<Context> wrong_context = Context::Build(wrong_graph, "p4", &error);  // 宽松模式
    CHECK(wrong_context.has_value());
    if (wrong_context.has_value()) {
        CHECK(!wrong.BindAll(*wrong_context->For("reader"), &error));
        CHECK(Contains(wrong.pose.last_error(), "描述配给了错误的类型"));
        CHECK(Contains(wrong.pose.last_error(), keel::ports::detail::Hex64(kTinyType.layout_hash)));
        CHECK(Contains(wrong.pose.last_error(), "sizeof(T)=32"));
    }

    // ---- BindAll 聚合：两个端口都错，两条原因都要报出来 ----
    const std::string typo_channel = UniqueName("typo");
    const GraphSpec typo_graph =
        MakePipeline("p5", typo_channel, kPoseType, keel::deploy::Delivery::kQueue, 4, 1);
    TypoPorts typo;
    CHECK(typo.size() == 2);
    std::optional<Context> typo_context = Context::Build(typo_graph, "p5", &error);  // 宽松模式
    CHECK(typo_context.has_value());
    if (typo_context.has_value()) {
        CHECK(!typo.BindAll(*typo_context->For("reader"), &error));
        CHECK(Contains(error, "端口绑定失败 2 / 2"));
        CHECK(Contains(error, "no_such_input_a"));
        CHECK(Contains(error, "no_such_input_b"));
    }
    std::printf("  端口/裸 API 混用同一通道；五类 Bind 失败各带层标签；kLatest 类型化读可借用\n");
}

}  // namespace

int main() {
    TestEndToEndTypedPorts();
    TestTypedLoan();
    TestSameSizeDifferentLayoutFailsAtBuild();
    TestCompileTimeRejectionIsStatic();
    TestFrameLifetime();
    TestCoexistsWithRawContext();

    if (g_failures == 0) {
        std::printf("\nports_test: 全部通过（%d 项断言）\n", g_checks);
        return 0;
    }
    std::printf("\nports_test: %d/%d 项断言失败\n", g_failures, g_checks);
    return 1;
}
