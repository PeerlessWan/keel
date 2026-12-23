// 类型化端口层（Config 的可用形态）：组件在**声明处**说清自己要哪条通道、线格式是什么。
//
// 解决的问题（docs/27-context.md §4.4、§8；docs/02-api.md §14 U-05）：
// `Context` 要求调用方另写一份 `std::vector<PortAccess>`，里面是
// `{组件名, 通道名, 方向, TypeDesc*}`。三样东西都要与图里、代码里各写一遍：
//
//     std::vector<keel::PortAccess> ports = {
//         {"perception", "scan", keel::PortDirection::kInput, &kPoseType},
//     };
//     auto ctx = keel::Context::Build(graph, "perception", ports, &error);
//     if (auto frame = ctx->Get<Pose>("scan")) { ... }   // 名字又写了一遍
//
// 这份清单是**手抄**的：组件代码里到底读哪条通道、读成什么类型，编译器不知道，
// Build 也不知道；`PortAccess::type` 更是"声明可以撒谎"（与
// `ComponentSpec::input_types` 同一个信任模型，见 §4.3）。
//
// 本层把"通道名 + 方向 + 线格式 + C++ 类型"收进**同一个变量**：
//
//     struct PerceptionPorts final : keel::ports::ComponentPorts {
//         keel::ports::InputPort<Pose> scan{*this, "scan", &kPoseType};
//         keel::ports::OutputPort<Tracks> tracks{*this, "tracks", &kTracksType};
//     };
//
//     PerceptionPorts ports;                                       // ① 声明（各写一次）
//     auto ctx = keel::Context::Build(graph, "perception",          // ② Build 期校验
//                                     ports.Accesses(), &error);
//     if (!ctx) { log(error); return 4; }                           //    名字/方向/layout_hash
//     if (!ports.BindAll(*ctx, &error)) { log(error); return 2; }    // ③ Bind 期（段已就绪）
//     keel::Frame<Pose> frame;
//     while (ports.scan.Read(frame)) { Process(*frame); }            // ④ 零拷贝读
//     ports.tracks.Publish(tracks);                                 //    或零拷贝写：
//     if (auto loan = ports.tracks.Loan()) { Fill(loan.get()); loan.Commit(); }
//
// `Accesses()` 由端口自己生成：**清单不可能与端口声明不一致**，因为它们是同一份。
// 这是本层相对 `PortAccess` 手写清单唯一不可替代的东西（见 §9 的结论）。
//
// ---------------------------------------------------------------------------
// 编译期能做到哪一步（重点，不要误读）
// ---------------------------------------------------------------------------
//
// `InputPort<Pose>` 里的 `Pose` 是编译期已知的，但**部署图里的类型是运行期的**
// （`deploy::ChannelSpec::type` 来自 YAML/代码建图，Build 才看到）。所以：
//
// clang-format off
// | 层 | 能检查什么 | 检查不了什么 |
// |---|---|---|
// | **编译期** | ① `T` 可零拷贝直读（trivially copyable + standard layout + trivially destructible）；② `alignof(T) <= 64`（Ring 载荷区对齐上限，见下）；③ `KEEL_WIRE_TYPE(T, desc)` 让 `desc.size == sizeof(T)` 也在编译期成立 | `T` 的字段布局本身（C++17 没有反射，`MakeTypeDesc` 的字段表是手写的）；`T` 与**这条通道**声明的线格式是否一致（通道是运行期数据） |
// | **Build 期** | ④ 通道存在、方向对、属于这个组件、**清单不多不少**；⑤ `PortAccess::type` 自身自洽（`idl::Validate`）；⑥ `layout_hash` + `size` 与 `ChannelSpec::type` 逐项相等——**同尺寸不同字段顺序唯一能被拦住的地方** | 字段表本身是否如实描述了 `T`（声明可以撒谎，机器只保证声明之间不矛盾） |
// | **Bind 期** | ⑦ 名字/方向能在这个组件上解析出来（Build 已保证，兜底）；⑧ 通道 `payload_bytes == sizeof(T)`；⑨ `TypeDesc::size == sizeof(T)`（描述配错了类型） | `layout_hash`（Bind 期拿不到图的线格式；`ComponentContext` 不暴露它） |
// | **运行期** | ⑩ `Borrow`/`Loan` 的尺寸、交付语义、未归还借用；⑪ `ChannelLoan<T>` 的 `capacity == sizeof(T)` | 任何与 `T` 的布局有关的事 |
// clang-format on
//
// 换句话说：**编译期证明的是"`T` 有资格上线"，不是"`T` 就是线上那个类型"。**
// 后者需要代码生成（`idlgen`）把部署图的类型变成 C++ 类型，或者在 C++ 里用
// 非类型模板参数把 TypeDesc 提到编译期——两者都不是这一层能顺手做掉的
// （理由见文件末尾 "没有做的事"）。
//
// ---------------------------------------------------------------------------
// 三条硬保证
// ---------------------------------------------------------------------------
//
// 1. **零拷贝写在类型层面闭合**：`OutputPort<T>` 在 Bind 期要求
//    `payload_bytes == sizeof(T)`，于是 `Loan()` 拿到的槽位容量恰好是 `sizeof(T)`，
//    `Commit()` 发布的字节数由 `T` 决定而不是由调用方填数字。`ChannelLoan<T>`
//    再把 `capacity == sizeof(T)` 复核一遍（防"从别处接管的裸句柄"），不符就丢弃
//    并给出原因——宁可不发布，也不发布一个尺寸与 `T` 不配的帧。
//
// 2. **`Frame<T>` 恰好归还一次**：`Frame` 的 `Release()` 幂等（move 后原对象为空），
//    `InputPort::Read(Frame<T>&)` 会先归还 `out` 里那一帧再借下一帧，所以
//    `while (port.Read(frame))` 这种复用写法不会撞上 "上一帧还没归还" 也不会漏还。
//    借用期间**不能销毁 `Subscriber`**（由 `Context` 拥有），因此 `Frame` 的生命周期
//    必须完全落在 `Context` 之内：先让所有 `Frame` 离开作用域，再销毁 `Context`。
//    这条是 `Frame` 的既有约定（context.h），本层没有改变它，只是把它说清楚。
//
// 3. **错误信息带层标签**：编译期拒绝是 `static_assert`（信息里写明"编译期"）；
//    Build 期拒绝是 `E_CONTEXT_TYPE_*`（信息里同时给两边的 `size` 与 `layout_hash`）；
//    Bind 期拒绝是本层的 `[Bind 期]` 前缀 + 具体差在哪（名字/方向/`sizeof(T)`/
//    `payload_bytes`/`TypeDesc::size`）。三种失败对使用者意味着完全不同的修法，
//    不能混成一个 "bind failed"。
//
// ---------------------------------------------------------------------------
// 为什么在 namespace keel::ports 里，而不是直接在 keel::
// ---------------------------------------------------------------------------
//
// 设计稿写的是 `keel::ChannelLoan<T>`（类型化零拷贝写句柄），但 `keel::ChannelLoan`
// 已经被 `context.h` 的**非模板**裸句柄占用（docs/26-loan.md、context_test 的
// `TestLoanThroughContext` 都按这个名字断言）。C++ 不允许同名类模板与非模板类共存，
// 而改掉已有的公开名字会破坏既有代码。所以整层放进 `keel::ports`：
// `ports::ChannelLoan<T>` 与 `keel::ChannelLoan` 各自成立，`InputPort`/`OutputPort`/
// `ComponentPorts` 也一并在同一个命名空间里，读起来是一套东西。
//
// ---------------------------------------------------------------------------
// 与 Context 的关系（本层不替代它）
// ---------------------------------------------------------------------------
//
// 本层**没有**新增运行期能力，也没有自己的段/通道/注册表：
//   - 端口名/方向/类型的权威来源仍然是 `GraphSpec`（`ComponentSpec::inputs/outputs`
//     与 `ChannelSpec::type`），Build 仍然只走 `Context::Build` 一条路；
//   - `Read` 就是 `ComponentContext::BorrowFrame`，`Publish` 就是 `Publisher::PublishEx`，
//     `Loan` 就是 `ComponentContext::Loan`；多出来的只有类型和"一次声明、三处复用"；
//   - 不 Bind 也能用（`InputPort` 可以在任意时刻 `Bind(ctx, "scan")`），所以它可以
//     与现有 `ctx.Get<T>` / `ctx.Publish` 混用，逐步迁移。
//
// 没有做的事（明确记录，不假装有）：
//   - **不做代码生成**：字段表仍然手写（`KEEL_FIELD`）。要"编译期证明 T 就是线格式"
//     必须上 `idlgen`，那需要生成器 + 构建步骤 + 与 `Component::Step()` 生命周期的
//     整合，不是这一层能顺手做掉的。
//   - **不自动发现端口**：C++17 没有反射，`ComponentPorts` 只能看到"构造时把自己注册
//     进来的端口"。成员声明里忘了写 `*this` 的端口不会被遍历到；此时严格 Build 会因为
//     `E_CONTEXT_MISSING_ACCESS`（图里有、清单里没有）**大声失败**，不会静默放过。
//   - **不接管端口生命周期**：端口是组件的成员，`ComponentPorts` 只借它们的指针；
//     **`ComponentPorts` 必须活得比端口长**（这一句原来写反了：写成"端口活得比集合
//     长"正好是危险方向，`~PortBase` 会去摘一块已经析构的链表）。正常的声明顺序
//     ——`ComponentPorts` 作基类、端口作成员——自动满足正确方向：成员先析构并
//     自己摘链，基类最后析构。反方向（集合先没了）现在也不会 UAF：
//     `~ComponentPorts` 会把每个端口的 owner 指针置空，见下面的实现。
//   - **不做跨进程类型握手**：那需要段头里存 `layout_hash`（数据面改动），
//     本层沿用 Build 期校验 + 订阅端 `Subscriber::Open` 的既有布局检查。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "keel/channel.h"
#include "keel/context.h"
#include "keel/status.h"
#include "keel/deployment.h"
#include "keel/idl.h"

namespace keel {
namespace ports {

// ---------------------------------------------------------------- 编译期约束

/// 编译期：`T` 能不能作为类型化端口的载荷。
///
/// 两条：① 零拷贝直读（`idl::IsZeroCopySafe`，与 `Get<T>` 同一口径）；
/// ② `alignof(T)` 不超过 Ring 载荷区的对齐上限。第二条不是洁癖：`dp::Ring` 的载荷
/// 区按 `dp::detail::kMarkStride`（64 B）对齐，槽位偏移是 `sizeof(T)` 的整数倍，
/// 所以只要 `alignof(T) <= 64` 且 `payload_bytes == sizeof(T)`，`reinterpret_cast<T*>`
/// 就一定是自然对齐的。放宽这一条等于允许非对齐访问——在 ARM64 上是真会出错的。
template <typename T>
constexpr bool IsWirePayload() {
    return idl::IsZeroCopySafe<T>() && alignof(T) <= dp::detail::kMarkStride;
}

/// 编译期拒绝的理由，供 static_assert 复用（信息里点明"编译期"）。
#define KEEL_PORTS_ZERO_COPY_REASON                                            \
    "类型化端口的 T 必须能零拷贝直读：trivially copyable + standard layout + " \
    "trivially destructible（共享内存里直接 reinterpret_cast，不做序列化）。"  \
    "这是**编译期拒绝**，不是 Build 期：改 T 的定义或改用原始字节访问"

namespace detail {

/// `dp::PublishStatus` 的可读名字（`OutputPort::Publish` 失败时写进端口错误）。
inline const char* PublishStatusName(dp::PublishStatus status) {
    switch (status) {
        case dp::PublishStatus::kOk:
            return "kOk";
        case dp::PublishStatus::kFull:
            return "kFull（kQueue 环满：读者还占着槽位，退避重试是正常用法）";
        case dp::PublishStatus::kPayloadTooLarge:
            return "kPayloadTooLarge（载荷超过通道的 payload_bytes：T 与通道尺寸不符）";
        case dp::PublishStatus::kPayloadShort:
            return "kPayloadShort（定长通道要求写满 payload_bytes）";
        case dp::PublishStatus::kNotInitialized:
            return "kNotInitialized（通道未就绪）";
        case dp::PublishStatus::kPoisoned:
            return "kPoisoned（通道已毒化锁存，拒绝继续发布）";
    }
    return "unknown";
}

inline std::string Num(size_t value) {
    return std::to_string(value);
}

/// 类型名（诊断用）：`TypeDesc::name` 可能为空。
inline std::string TypeLabel(const idl::TypeDesc* type) {
    if (type == nullptr) {
        return "<未声明线格式>";
    }
    return type->name != nullptr ? std::string("\"") + type->name + "\"" : std::string("<无名>");
}

/// 十六进制布局哈希（与 idl 的诊断同格式）。
inline std::string Hex64(uint64_t value) {
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "0x%016llx", static_cast<unsigned long long>(value));
    return std::string(buffer);
}

}  // namespace detail

// ---------------------------------------------------------------- 端口基类

class ComponentPorts;

/// 端口基类（非模板）：名字、方向、线格式、`sizeof(T)`，以及 Bind 状态。
///
/// 存在的理由只有两个：
///   - `ComponentPorts` 要在一个链表上遍历"这个组件的所有端口"，而链表节点不能是
///     模板（`InputPort<Pose>` 与 `OutputPort<Tracks>` 是不同类型）；
///   - Bind / 错误处理 / 访问清单只需要这些与 `T` 无关的信息，放在基类里只写一遍。
///
/// 不拥有通道，也不拥有 `ComponentContext`：两者都由 `Context` 拥有，端口只借指针。
class PortBase {
public:
    PortBase(const PortBase&) = delete;
    PortBase& operator=(const PortBase&) = delete;
    PortBase(PortBase&&) = delete;
    PortBase& operator=(PortBase&&) = delete;

    /// 声明处的通道名（通常是字符串字面量）。未命名的端口返回 nullptr。
    const char* name() const noexcept { return name_; }

    PortDirection direction() const noexcept { return direction_; }

    /// 声明处的线格式（可能为空：不声明类型的端口只按 `sizeof(T)` 校验）。
    const idl::TypeDesc* type() const noexcept { return type_; }

    /// `sizeof(T)`。
    size_t element_bytes() const noexcept { return element_bytes_; }

    /// 是否已经 `Bind` 到一个 `ComponentContext`。
    bool bound() const noexcept { return context_ != nullptr; }

    /// Bind 时的上下文（未 Bind 时为空）。生命周期由 `Context` 保证。
    ComponentContext* context() const noexcept { return context_; }

    /// 该端口最近一次操作失败的原因（成功或"没有新帧"时为空）。
    ///
    /// 消息前缀标明了拒绝发生的层：`[Bind 期]` / `[读]` / `[写]` / `[零拷贝]`。
    /// **编译期**拒绝没有运行期消息（是 `static_assert`）；**Build 期**拒绝在
    /// `Context::Build` 的 `error` 里（`E_CONTEXT_*`）。
    const std::string& last_error() const noexcept { return error_; }

    /// 用声明时的名字绑定。见 `InputPort::Bind` / `OutputPort::Bind`。
    bool BindTo(ComponentContext& ctx);

    /// 显式绑定：给"未在声明处注册"的端口补一个通道名，然后同 `BindTo`。
    bool BindExplicit(ComponentContext& ctx, const char* channel);

protected:
    /// 未注册、未命名的端口：只能靠 `Bind(ctx, "通道名")` 使用。
    ///
    /// 方向和 `sizeof(T)` 必须由派生类在这一层就填好：默认构造的端口不经过注册构造
    /// 函数，若让它们落回成员默认值（kInput / 0），一个 `OutputPort<T>` 会变成
    /// "按输入方向去 Bind、且尺寸恒为 0"——两个 bug 都只会在运行期才暴露。
    PortBase(PortDirection direction, size_t element_bytes)
        : direction_(direction), element_bytes_(element_bytes) {}

    /// 声明式端口：构造时把自己挂进 `owner` 的遍历链表。
    ///
    /// `type` 必须指向**静态存储期**的对象（通常是 `constexpr` 的 `idl::TypeDesc`），
    /// 端口只保存指针，不复制描述。
    PortBase(ComponentPorts* owner, const char* channel, PortDirection direction,
             const idl::TypeDesc* type, size_t element_bytes);

    /// 从 owner 的链表上摘掉自己（端口先于 `ComponentPorts` 析构是正常顺序）。
    ~PortBase();

    /// 记录错误并返回 false（`Fail(...) { return false; }` 的用法）。
    bool Fail(std::string message);

    /// 只设置错误、不返回（把 `ComponentContext::LastError()` 转存到本端口）。
    void SetError(std::string message) { error_ = std::move(message); }

    void ClearError() noexcept { error_.clear(); }

    /// 输出端口 Bind 后缓存的发布端（热路径不再按名字查表）。
    /// 只在 `direction_ == kOutput` 时非空；地址在 `Context` 生命周期内稳定
    /// （`Context` 可移动，但 `Impl` 由 `unique_ptr` 持有，`Publisher` 不搬家）。
    Publisher* publisher_ = nullptr;
    Subscriber* subscriber_ = nullptr;
    bool outstanding_ = false;

private:
    friend class ComponentPorts;

    ComponentPorts* owner_ = nullptr;
    PortBase* next_ = nullptr;  // 侵入式单链表，遍历顺序 == 声明顺序
    const char* name_ = nullptr;
    const idl::TypeDesc* type_ = nullptr;
    PortDirection direction_ = PortDirection::kInput;
    size_t element_bytes_ = 0;
    ComponentContext* context_ = nullptr;
    std::string error_;
};

// ---------------------------------------------------------------- 端口集合

/// 组件的端口集合：一次性 `BindAll`，并生成严格 Build 用的访问清单。
///
/// 用法是继承 + 成员声明（C++17 没有反射，只能靠成员构造时自注册）：
///
///     struct PerceptionPorts final : keel::ports::ComponentPorts {
///         keel::ports::InputPort<Pose> scan{*this, "scan", &kPoseType};
///         keel::ports::OutputPort<Tracks> tracks{*this, "tracks", &kTracksType};
///     };
///
/// 注意 `*this`：端口在自己的构造函数里把自己挂到基类链表上，遍历顺序就是成员声明
/// 顺序（`ComponentPorts` 是基类，一定先于成员构造完成）。端口与集合**不可拷贝、
/// 不可移动**：链表里存的是成员地址，搬走集合就等于留一排悬垂节点。
///
/// 忘了写 `*this` 的端口不会被遍历到，因此也不会出现在 `Accesses()` 里：此时严格
/// Build 报 `E_CONTEXT_MISSING_ACCESS`（图里有、清单里没有），**不会静默放过**。
class ComponentPorts {
public:
    /// `component` 是部署图里的组件名（`ComponentSpec::name`），用于 `Accesses()`。
    explicit ComponentPorts(const char* component = nullptr) : component_(component) {}
    ComponentPorts(const ComponentPorts&) = delete;
    ComponentPorts& operator=(const ComponentPorts&) = delete;
    ComponentPorts(ComponentPorts&&) = delete;
    ComponentPorts& operator=(ComponentPorts&&) = delete;

    /// 正常顺序下这趟遍历是空的（端口是派生类的成员，先于基类析构并已经自己摘链）。
    /// 端口比集合活得久时（本该避免，但代价只有 O(n)）它把每个端口的 owner 清掉，
    /// 于是端口析构退化成"没有 owner 可摘"，而不是对一块已释放内存做链表删除——
    /// 后者是 ASan 只在集合分配在堆上时才抓得到的 use-after-free。
    ~ComponentPorts() {
        for (PortBase* port = head_; port != nullptr; port = port->next_) {
            port->owner_ = nullptr;
        }
        head_ = nullptr;
        tail_ = nullptr;
    }

    /// 声明处给的组件名（可能为空）。
    const char* component_name() const noexcept { return component_; }

    /// 已声明的端口个数。
    size_t size() const noexcept;

    /// 按（名字, 方向）找端口；`name == nullptr` 返回 nullptr。诊断/测试用。
    PortBase* Find(const char* name, PortDirection direction) const noexcept;

    /// 未知方向的同名端口（诊断用：能区分"没有这个端口"与"方向写反了"）。
    PortBase* FindAnyDirection(const char* name) const noexcept;

    /// 逐个绑定所有已声明端口：**全部尝试**，把每条失败原因都收进 `error`。
    ///
    /// 已成功的端口保持绑定（不因为别的端口失败而回滚）：这与 Build 的"任一步失败就
    /// 返回 nullopt"不同，因为 Bind 失败只可能是 Build 之后图/段被改动过，属于装配
    /// 期的硬错误，多报几条能直接定位。
    bool BindAll(ComponentContext& ctx, std::string* error = nullptr);

    /// 严格 Build 用的代码侧访问清单（一个组件一份）。
    ///
    /// `component` 为空时用构造时给的组件名。空名字会让 Build 报
    /// `E_CONTEXT_UNKNOWN_COMPONENT`——这是刻意的：宁可 Build 失败，也不要生成一份
    /// 组件名为空的清单去"碰巧通过"。
    std::vector<PortAccess> Accesses(const char* component = nullptr) const;

    /// 把本组件的清单追加进 `out`（一个进程多个组件时先合并，再交给 Build）。
    ///
    ///     std::vector<keel::PortAccess> accesses;
    ///     sensor_ports.AppendAccesses(accesses);
    ///     filter_ports.AppendAccesses(accesses);
    ///     Context::Build(graph, "ecu", accesses, &error);
    void AppendAccesses(std::vector<PortAccess>& out, const char* component = nullptr) const;

    /// 一行诊断，例如 `perception: scan(输入):Pose、tracks(输出):Tracks`。
    std::string Describe() const;

private:
    friend class PortBase;

    void Register(PortBase* port) noexcept;
    void Unregister(PortBase* port) noexcept;

    const char* component_ = nullptr;
    PortBase* head_ = nullptr;
    PortBase* tail_ = nullptr;
};

// ---------------------------------------------------------------- 端口基类的实现

inline PortBase::PortBase(ComponentPorts* owner, const char* channel, PortDirection direction,
                          const idl::TypeDesc* type, size_t element_bytes)
    : owner_(owner),
      name_(channel),
      type_(type),
      direction_(direction),
      element_bytes_(element_bytes) {
    if (owner_ != nullptr) {
        owner_->Register(this);
    }
}

inline PortBase::~PortBase() {
    if (owner_ != nullptr) {
        owner_->Unregister(this);
        owner_ = nullptr;
    }
}

inline bool PortBase::Fail(std::string message) {
    error_ = std::move(message);
    return false;
}

inline bool PortBase::BindTo(ComponentContext& ctx) {
    // 重新 Bind 是允许的（例如换了一个 Context 做测试），旧状态一律作废。
    context_ = nullptr;
    publisher_ = nullptr;
    subscriber_ = nullptr;
    outstanding_ = false;

    if (name_ == nullptr || name_[0] == '\0') {
        return Fail(
            "[Bind 期] 端口没有声明通道名：用 Bind(ctx, \"通道名\") 显式绑定，"
            "或在声明处写 <InputPort<T> port{ports, \"通道名\", &kType}>");
    }

    const std::string label =
        std::string("端口 \"") + name_ + "\"（" + PortDirectionName(direction_) + "）";

    if (direction_ == PortDirection::kOutput) {
        Publisher* publisher = ctx.Publish(name_);
        if (publisher == nullptr) {
            // Publish 已经把"没有这个输出通道 / 可用通道有哪些"写进 LastError。
            return Fail("[Bind 期] " + label + " 绑定失败：" + ctx.LastError());
        }
        if (publisher->payload_bytes() != element_bytes_) {
            return Fail("[Bind 期] " + label + " 的 sizeof(T)=" + detail::Num(element_bytes_) +
                        " 与通道 \"" + name_ +
                        "\" 的 payload_bytes=" + detail::Num(publisher->payload_bytes()) +
                        " 不符：类型化端口要求两者相等（零拷贝写的提交字节数由 T 决定）。"
                        "这不是 layout_hash 问题——尺寸都不一致，Build 期也不会接受");
        }
        publisher_ = publisher;
    } else {
        Subscriber* subscriber = ctx.Subscribe(name_);
        if (subscriber == nullptr) {
            return Fail("[Bind 期] " + label + " 绑定失败：" + ctx.LastError());
        }
        if (subscriber->payload_bytes() != element_bytes_) {
            return Fail("[Bind 期] " + label + " 的 sizeof(T)=" + detail::Num(element_bytes_) +
                        " 与通道 \"" + name_ +
                        "\" 的 payload_bytes=" + detail::Num(subscriber->payload_bytes()) +
                        " 不符：类型化端口要求两者相等（零拷贝读的槽位必须正好是一个 T）");
        }
        subscriber_ = subscriber;
    }

    // 描述配错了类型：`InputPort<Cmd>{*this, "cmd", &kPoseType}` 这种复制粘贴错误。
    // 只能比 size —— 描述里的字段布局与 T 的成员在 C++17 里无从对照（没有反射）。
    // 同尺寸不同布局在这里查不出来，那是 Build 期 layout_hash 的活（本层看不到图的线格式）。
    if (type_ != nullptr && type_->size != element_bytes_) {
        return Fail(
            "[Bind 期] " + label + " 声明了线格式 " + detail::TypeLabel(type_) + "（layout_hash=" +
            detail::Hex64(type_->layout_hash) + "，size=" + detail::Num(type_->size) +
            "），但 sizeof(T)=" + detail::Num(element_bytes_) +
            " 不符：描述配给了错误的类型（描述与 T 的绑定只能在运行期查，编译期只能比 size）");
    }

    context_ = &ctx;
    ClearError();
    return true;
}

inline bool PortBase::BindExplicit(ComponentContext& ctx, const char* channel) {
    if (channel == nullptr || channel[0] == '\0') {
        return Fail("[Bind 期] Bind(ctx, nullptr)：通道名不能为空");
    }
    if (name_ != nullptr && std::strcmp(name_, channel) != 0) {
        return Fail("[Bind 期] 端口已在声明处绑定通道 \"" + std::string(name_) +
                    "\"，不能再绑到 \"" + std::string(channel) +
                    "\"：一个端口对应一条通道，改名请改声明");
    }
    name_ = channel;
    return BindTo(ctx);
}

// ---------------------------------------------------------------- 端口集合的实现

inline void ComponentPorts::Register(PortBase* port) noexcept {
    port->next_ = nullptr;
    if (tail_ == nullptr) {
        head_ = port;
    } else {
        tail_->next_ = port;
    }
    tail_ = port;
}

inline void ComponentPorts::Unregister(PortBase* port) noexcept {
    PortBase* previous = nullptr;
    for (PortBase* current = head_; current != nullptr; current = current->next_) {
        if (current == port) {
            if (previous == nullptr) {
                head_ = current->next_;
            } else {
                previous->next_ = current->next_;
            }
            if (tail_ == current) {
                tail_ = previous;
            }
            return;
        }
        previous = current;
    }
}

inline size_t ComponentPorts::size() const noexcept {
    size_t count = 0;
    for (const PortBase* port = head_; port != nullptr; port = port->next_) {
        ++count;
    }
    return count;
}

inline PortBase* ComponentPorts::Find(const char* name, PortDirection direction) const noexcept {
    if (name == nullptr) {
        return nullptr;
    }
    for (PortBase* port = head_; port != nullptr; port = port->next_) {
        if (port->direction() == direction && port->name() != nullptr &&
            std::strcmp(port->name(), name) == 0) {
            return port;
        }
    }
    return nullptr;
}

inline PortBase* ComponentPorts::FindAnyDirection(const char* name) const noexcept {
    if (name == nullptr) {
        return nullptr;
    }
    for (PortBase* port = head_; port != nullptr; port = port->next_) {
        if (port->name() != nullptr && std::strcmp(port->name(), name) == 0) {
            return port;
        }
    }
    return nullptr;
}

inline bool ComponentPorts::BindAll(ComponentContext& ctx, std::string* error) {
    std::string failures;
    size_t bound = 0;
    size_t failed = 0;
    for (PortBase* port = head_; port != nullptr; port = port->next_) {
        if (port->BindTo(ctx)) {
            ++bound;
            continue;
        }
        ++failed;
        if (!failures.empty()) {
            failures += '\n';
        }
        failures += port->last_error();
    }
    if (failed != 0) {
        if (error != nullptr) {
            *error = "端口绑定失败 " + detail::Num(failed) + " / " + detail::Num(bound + failed) +
                     "（组件 \"" + (ctx.ComponentName() != nullptr ? ctx.ComponentName() : "") +
                     "\"）：\n" + failures;
        }
        return false;
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

inline void ComponentPorts::AppendAccesses(std::vector<PortAccess>& out,
                                           const char* component) const {
    const char* name = component != nullptr ? component : component_;
    for (PortBase* port = head_; port != nullptr; port = port->next_) {
        PortAccess access;
        access.component = name != nullptr ? name : "";
        access.channel = port->name() != nullptr ? port->name() : "";
        access.direction = port->direction();
        access.type = port->type();
        out.push_back(std::move(access));
    }
}

inline std::vector<PortAccess> ComponentPorts::Accesses(const char* component) const {
    std::vector<PortAccess> accesses;
    accesses.reserve(size());
    AppendAccesses(accesses, component);
    return accesses;
}

inline std::string ComponentPorts::Describe() const {
    std::string text = component_ != nullptr ? component_ : "<未命名组件>";
    text += ": ";
    if (head_ == nullptr) {
        text += "（没有声明端口）";
        return text;
    }
    bool first = true;
    for (const PortBase* port = head_; port != nullptr; port = port->next_) {
        if (!first) {
            text += "、";
        }
        first = false;
        text += port->name() != nullptr ? port->name() : "<未命名>";
        text += port->direction() == PortDirection::kOutput ? "(输出)" : "(输入)";
        if (port->type() != nullptr) {
            text += ":";
            text += port->type()->name != nullptr ? port->type()->name : "<无名>";
        }
    }
    return text;
}

// ---------------------------------------------------------------- 类型化零拷贝写句柄

/// `OutputPort<T>::Loan()` 的返回值：类型化零拷贝写句柄。
///
/// 相对裸 `keel::ChannelLoan`，多出来的只有三件事：
///   1. **载荷类型化**：`get()` 是 `T*`，写字段不需要 `memcpy`，也不需要自己算长度；
///   2. **尺寸自证**：构造时复核 `capacity == sizeof(T)`。`OutputPort<T>::Bind` 已经
///      要求 `payload_bytes == sizeof(T)`，所以正常路径一定成立；这条复核是针对
///      "从别处接管的裸句柄"的兜底——不成立就**丢弃**，宁可不发布也不发布错尺寸；
///   3. **Commit 不带尺寸**：发布多少字节由 `T` 决定（Ring 的槽位是定长的，
///      `Commit` 发布的就是整槽），所以这里没有"传错长度"这一类错误。
///
/// 生命周期与裸句柄完全一致：未 `Commit` 就析构 = `Discard`（不产生帧、不推进序号）；
/// 只能移动，不能拷贝。
template <typename T>
class ChannelLoan {
public:
    static_assert(idl::IsZeroCopySafe<T>(), KEEL_PORTS_ZERO_COPY_REASON);
    static_assert(alignof(T) <= dp::detail::kMarkStride,
                  "ChannelLoan<T>：alignof(T) 超过 Ring 载荷区的对齐上限（64 B）——"
                  "reinterpret_cast<T*> 可能是非对齐访问");

    ChannelLoan() = default;

    /// 接管一个裸句柄。容量与 `sizeof(T)` 不符时丢弃，原因留在 `error()`。
    explicit ChannelLoan(keel::ChannelLoan raw) : raw_(std::move(raw)) {
        if (!raw_.valid()) {
            return;  // 流控失败（kFull/kBusy）或端口未 Bind：原因在端口/Context 的 LastError
        }
        if (raw_.capacity() < sizeof(T)) {
            error_ = "[零拷贝] 槽位容量 " + detail::Num(raw_.capacity()) +
                     " < sizeof(T)=" + detail::Num(sizeof(T)) + "：写不下一个 T，已丢弃这笔 loan";
            raw_.Discard();
            return;
        }
        if (raw_.capacity() > sizeof(T)) {
            // 槽位比 T 大：Commit 出去的会是 capacity 字节，与 T 的线格式尺寸不符。
            // 读侧会按 sizeof(T) 校验槽位大小而拒绝，宁可在写侧就不发布。
            error_ = "[零拷贝] 槽位容量 " + detail::Num(raw_.capacity()) +
                     " > sizeof(T)=" + detail::Num(sizeof(T)) +
                     "：Commit 会发布 capacity 字节，与 T 的线格式尺寸不符，已丢弃这笔 loan";
            raw_.Discard();
        }
    }

    ChannelLoan(const ChannelLoan&) = delete;
    ChannelLoan& operator=(const ChannelLoan&) = delete;
    ChannelLoan(ChannelLoan&&) noexcept = default;
    ChannelLoan& operator=(ChannelLoan&&) noexcept = default;
    /// 未提交即析构 = Discard（由裸句柄的析构完成，不产生帧）。
    ~ChannelLoan() = default;

    /// 合法且可写：既没 Commit/Discard，容量也通过了 `sizeof(T)` 复核。
    explicit operator bool() const noexcept { return raw_.valid(); }

    /// 段内载荷（零拷贝）。句柄失效后返回 nullptr。
    T* get() noexcept { return raw_.valid() ? reinterpret_cast<T*>(raw_.data()) : nullptr; }
    const T* get() const noexcept {
        return raw_.valid() ? reinterpret_cast<const T*>(raw_.data()) : nullptr;
    }
    T* operator->() noexcept { return get(); }
    const T* operator->() const noexcept { return get(); }
    T& operator*() noexcept { return *get(); }
    const T& operator*() const noexcept { return *get(); }

    /// 槽位容量（正常路径恒等于 `sizeof(T)`）。
    size_t capacity() const noexcept { return raw_.capacity(); }

    /// 提交后（未提交时是"将要"）得到的序号。
    uint64_t seq() const noexcept { return raw_.seq(); }

    /// 发布这一帧。重复提交 / 已被 Publish 作废 / 宿主已销毁时返回 false（不崩溃）。
    bool Commit() { return raw_.Commit(); }

    /// 放弃这一帧（幂等）。不调用也可以：析构会自动放弃。
    void Discard() noexcept { raw_.Discard(); }

    /// 容量复核失败的原因（空表示没有失败）。
    const std::string& error() const noexcept { return error_; }

    /// 一个"带回失败原因的空句柄"：`OutputPort::Loan()` 失败时用它把原因交给调用方。
    ///
    /// 不接管任何资源，`operator bool` 为 false。有了它，调用方不必再去翻
    /// `port.last_error()` 才能知道为什么没借到槽位（两处内容相同）。
    static ChannelLoan Failed(std::string reason) {
        ChannelLoan loan;
        loan.error_ = std::move(reason);
        return loan;
    }

private:
    keel::ChannelLoan raw_;
    std::string error_;
};

// ---------------------------------------------------------------- 输出端口

/// 类型化输出端口：`Publish(const T&)` 或 `Loan()` 零拷贝写。
///
/// 只接受本组件的**输出**通道：`Bind` 走 `ComponentContext::Publish`，所以
/// 方向写反/名字拼错在这里就失败（并且 `AccessErrors()` 会计数），而不是等到第一帧。
template <typename T>
class OutputPort final : public PortBase {
public:
    static_assert(idl::IsZeroCopySafe<T>(), KEEL_PORTS_ZERO_COPY_REASON);
    static_assert(alignof(T) <= dp::detail::kMarkStride,
                  "OutputPort<T>：alignof(T) 超过 Ring 载荷区的对齐上限（64 B）——"
                  "reinterpret_cast<T*> 可能是非对齐访问");

    /// 未注册、未命名的输出端口：方向和 `sizeof(T)` 必须在基类就定下来。
    OutputPort() : PortBase(PortDirection::kOutput, sizeof(T)) {}

    /// 声明式构造：挂进 `owner` 的遍历链表（`owner` 必须是本对象的基类子对象）。
    explicit OutputPort(ComponentPorts& owner, const char* channel,
                        const idl::TypeDesc* type = nullptr)
        : PortBase(&owner, channel, PortDirection::kOutput, type, sizeof(T)) {}

    /// 显式绑定（未注册端口的形态；也用于"换一个 Context 重新 Bind"）。
    bool Bind(ComponentContext& ctx, const char* channel) { return BindExplicit(ctx, channel); }

    /// 用声明处的名字绑定。
    bool Bind(ComponentContext& ctx) { return BindTo(ctx); }

    /// 发布一条：一次拷贝进环（`Publisher::PublishEx`），载荷就是 `T` 的内存布局。
    ///
    /// 失败原因写进 `last_error()`：`kFull` 是 kQueue 的背压（退避重试，不是错误），
    /// `kPayloadTooLarge` 说明 `T` 与通道尺寸不符（Bind 期已拦，走到这里说明段被换过）。
    Outcome Publish(const T& value) {
        if (!bound()) {
            Fail("[写] 端口 \"" + Name() +
                 "\" 还没 Bind：先 Bind(ctx) 或 Bind(ctx, \"通道名\")");
            return Outcome{Status::kInvalid};
        }
        if (publisher_ == nullptr) {
            Fail("[写] 端口 \"" + Name() + "\" 没有发布端（Bind 没有真正成功？）");
            return Outcome{Status::kInvalid};
        }
        const dp::PublishStatus status = publisher_->PublishEx(&value, sizeof(T));
        if (status != dp::PublishStatus::kOk) {
            Fail("[写] 通道 \"" + Name() + "\" 发布失败：" +
                 detail::PublishStatusName(status));
            if (status == dp::PublishStatus::kPayloadTooLarge) {
                return Outcome{Status::kRejected};
            }
            if (status == dp::PublishStatus::kFull) {
                return Outcome{Status::kRejected};
            }
            return Outcome{Status::kInvalid};
        }
        ClearError();
        return Outcome{Status::kOk};
    }

    /// 失败（环满 / 上一笔没提交 / 端口未 Bind）返回一个"空句柄"（`operator bool` 为
    /// false，`error()` 与 `last_error()` 有同一份原因），不抛异常、不崩溃。
    ChannelLoan<T> Loan() {
        if (!bound()) {
            const std::string reason =
                "[零拷贝] 端口 \"" + Name() + "\" 还没 Bind：先 Bind(ctx) 或 Bind(ctx, \"通道名\")";
            Fail(reason);
            return ChannelLoan<T>::Failed(reason);
        }
        if (publisher_ == nullptr) {
            const std::string reason =
                "[零拷贝] 端口 \"" + Name() + "\" 没有发布端（Bind 没有真正成功？）";
            Fail(reason);
            return ChannelLoan<T>::Failed(reason);
        }
        // 走 ComponentContext::Loan：流控错误文案与 ctx.Loan 完全一致，不另写一份。
        std::optional<keel::ChannelLoan> raw = context()->Loan(NameOrPlaceholder());
        if (!raw.has_value()) {
            const std::string reason = context()->LastError();
            Fail(reason);
            return ChannelLoan<T>::Failed(reason);
        }
        ChannelLoan<T> loan(std::move(*raw));
        if (!loan) {
            SetError(loan.error());
        } else {
            ClearError();
        }
        return loan;
    }

private:
    const char* NameOrPlaceholder() const { return name() != nullptr ? name() : "<未命名>"; }
    std::string Name() const { return NameOrPlaceholder(); }
};

// ---------------------------------------------------------------- 输入端口

/// 类型化输入端口：`Read(Frame<T>&)` 零拷贝借用一条，析构/重新 Read 自动归还。
///
/// 只接受本组件的**输入**通道。两条额外的运行期规则来自 `BorrowFrame`（本层不复制、
/// 不放松）：通道必须是 `kQueue` 语义（零拷贝借用期间写者可能覆盖槽位，`kLatest` 上
/// 没有定义），且必须在部署图里声明了线格式（`ChannelSpec::type`，否则 `sizeof(T)`
/// 没有可比对的对象）。**它们只在第一次 `Read` 时才被检查**——Bind 期拿不到通道的
/// 交付语义与线格式（`ComponentContext` 不暴露它们），失败原因原样放在 `last_error()`。
template <typename T>
class InputPort final : public PortBase {
public:
    static_assert(idl::IsZeroCopySafe<T>(), KEEL_PORTS_ZERO_COPY_REASON);
    static_assert(alignof(T) <= dp::detail::kMarkStride,
                  "InputPort<T>：alignof(T) 超过 Ring 载荷区的对齐上限（64 B）——"
                  "reinterpret_cast<T*> 可能是非对齐访问");

    /// 未注册、未命名的输入端口：方向和 `sizeof(T)` 必须在基类就定下来。
    InputPort() : PortBase(PortDirection::kInput, sizeof(T)) {}

    explicit InputPort(ComponentPorts& owner, const char* channel,
                       const idl::TypeDesc* type = nullptr)
        : PortBase(&owner, channel, PortDirection::kInput, type, sizeof(T)) {}

    bool Bind(ComponentContext& ctx, const char* channel) { return BindExplicit(ctx, channel); }

    bool Bind(ComponentContext& ctx) { return BindTo(ctx); }

    /// 借出下一条帧。`true` = 借到了（`out` 里是段内指针，离开作用域自动归还）。
    ///
    /// `false` 有两种含义，用 `last_error()` 区分：
    ///   - 空：**没有新帧**（`kEmpty`），不是错误；
    ///   - 非空：失败原因（未 Bind / kLatest / 通道没声明线格式 / 上一帧未归还 / 段布局
    ///     与 `sizeof(T)` 不符）。
    ///
    /// `out` 里若还有一帧未归还，会**先归还**再借下一帧，所以
    /// `while (port.Read(frame)) { use(*frame); }` 这种复用写法是正确且推荐的。
    Outcome Read(Frame<T>& out) {
        if (!bound() || subscriber_ == nullptr) {
            Fail("[读] 端口 \"" + Name() +
                 "\" 还没 Bind：先 Bind(ctx) 或 Bind(ctx, \"通道名\")");
            return Outcome{Status::kInvalid};
        }
        out.Release();
        if (outstanding_) {
            Fail("[读] 端口 \"" + Name() + "\" 上一帧还没归还");
            return Outcome{Status::kRejected};
        }
        const Delivery delivery = subscriber_->delivery();
        if (delivery != Delivery::kQueue && delivery != Delivery::kDropOldest &&
            delivery != Delivery::kLatest) {
            Fail("[读] 端口 \"" + Name() + "\" 的投递语义不支持零拷贝借用");
            return Outcome{Status::kRejected};
        }
        const uint64_t deadline_before = subscriber_->deadline_misses();
        const uint64_t chain_before = subscriber_->chain_deadline_misses();
        const void* data = nullptr;
        size_t bytes = 0;
        uint64_t seq = 0;
        const dp::ReadStatus status = subscriber_->Borrow(&data, &bytes, &seq);
        if (status == dp::ReadStatus::kEmpty) {
            ClearError();
            return Outcome{Status::kEmpty};
        }
        if (status != dp::ReadStatus::kOk || data == nullptr) {
            Fail("[读] 端口 \"" + Name() + "\" 借用失败");
            return Outcome{Status::kRejected};
        }
        const bool sized = subscriber_->header_enabled() ? bytes <= sizeof(T) : bytes == sizeof(T);
        if (!sized) {
            subscriber_->Release();
            Fail("[读] 端口 \"" + Name() + "\" 的槽位大小与 sizeof(T) 不符");
            return Outcome{Status::kTypeMismatch};
        }
        if (context() != nullptr && (subscriber_->deadline_misses() != deadline_before ||
                                     subscriber_->chain_deadline_misses() != chain_before)) {
            (void)context()->Counter("deadline_misses").Add(1);
            (void)context()->ReportHealth();
        }
        outstanding_ = true;
        out = Frame<T>(BorrowedFrame{data, bytes, seq, subscriber_, &outstanding_});
        ClearError();
        return Outcome{Status::kOk};
    }

private:
    const char* NameOrPlaceholder() const { return name() != nullptr ? name() : "<未命名>"; }
    std::string Name() const { return NameOrPlaceholder(); }
};

inline Status MapReadStatus(dp::ReadStatus status) {
    switch (status) {
        case dp::ReadStatus::kOk:
            return Status::kOk;
        case dp::ReadStatus::kEmpty:
            return Status::kEmpty;
        case dp::ReadStatus::kTooSmall:
            return Status::kTypeMismatch;
        default:
            return Status::kRejected;
    }
}

inline Status MapPublishStatus(dp::PublishStatus status) {
    switch (status) {
        case dp::PublishStatus::kOk:
            return Status::kOk;
        case dp::PublishStatus::kPayloadTooLarge:
        case dp::PublishStatus::kFull:
            return Status::kRejected;
        default:
            return Status::kInvalid;
    }
}

inline Status MapLoanStatus(dp::LoanStatus status) {
    switch (status) {
        case dp::LoanStatus::kOk:
            return Status::kOk;
        case dp::LoanStatus::kFull:
        case dp::LoanStatus::kBusy:
            return Status::kRejected;
        default:
            return Status::kInvalid;
    }
}

}  // namespace ports
}  // namespace keel

// ---------------------------------------------------------------------------
// KEEL_WIRE_TYPE(Type, desc)：把"T 与它的线格式描述"在**编译期**钉在一起。
// ---------------------------------------------------------------------------
//
// 在命名空间作用域里、紧跟 TypeDesc 之后写一行：
//
//     constexpr keel::idl::TypeDesc kPoseType =
//         keel::idl::MakeTypeDesc<Pose>("Pose", kPoseFields, 5);
//     KEEL_WIRE_TYPE(Pose, kPoseType);
//
// 它做两件编译期检查：`desc.size == sizeof(Type)`（把 A 的描述配给 B 是最常见的
// 复制粘贴错误），以及 `Type` 可零拷贝直读。**它不能**校验字段表是否如实描述了
// `Type`——`offsetof` 只在 `KEEL_FIELD` 那一侧，编译器看不到"字段表 == 结构体"这个
// 命题。这条边界在 docs/27-context.md §4.4 里已经说清楚，本宏不假装跨过去。
//
// 为什么不是 `static_assert(desc.size == sizeof(Type))` 直接写：没有区别，只是让
// "描述与类型绑定"在代码里有一个可搜索的名字，review 时能看到"这个类型声明了线格式"。
#define KEEL_WIRE_TYPE(Type, desc)                                                          \
    static_assert((desc).size == sizeof(Type),                                              \
                  "KEEL_WIRE_TYPE：TypeDesc::size 与 sizeof(Type) 不符（描述配错了类型）"); \
    static_assert(::keel::idl::IsZeroCopySafe<Type>(),                                      \
                  "KEEL_WIRE_TYPE：Type 不能零拷贝直读（trivially copyable + standard layout）")
