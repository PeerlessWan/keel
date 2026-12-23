// Keel 运行期上下文（Context / ComponentContext）——把部署图装配成真实通道。
//
// 解决的问题（docs/25-api-drift.md §5.2、docs/02-api.md §14 U-05）：
// 设计稿有 28 处 ctx./cfg. 调用点，实现里只有一个无参的 Component::Step()。
// 每个组件各自调用 Publisher::Create / Subscriber::Open，意味着：
//   - 同一组通道参数要在部署图与组件代码里各写一遍（robot_app.cc 的 ChannelDef
//     与 ChannelSpec 就是两份），typo 只能靠人眼；
//   - 部署层的 payload/depth/delivery 与真正建出来的 ChannelOptions 没有任何
//     机器可校验的对应关系，deploy::Validate 只能校验纸面；
//   - 建段失败被推迟到组件构造/第一次发布，错误现场离原因很远。
//
// 本文件把"谁在哪个进程、用哪条通道、什么方向"收进一次 Build：
//
//     auto graph = MakeGraph();                       // 唯一的事实来源
//     auto ctx = keel::Context::Build(graph, "ecu", Ports(), &error);
//     if (!ctx) { log(error); return 4; }             // 拼写/类型/装配错误都在这里
//     auto* sensor = ctx->For("sensor");
//     sensor->Publish("scan")->Publish(&frame, sizeof(frame));
//
// 三条硬约束（也是本层存在的理由）：
//
//   1. **单一事实来源**：通道参数只来自 deploy::ChannelSpec，推导集中在
//      ChannelOptionsFrom()。组件代码不写 ChannelOptions，也不调 Create/Open。
//      GraphSpec 与 ChannelOptions 之间不再有第二份手抄。
//
//   2. **加载期失败**：Build 先跑 deploy::Validate（与 keel analyze / CI 同一套
//      规则），再补装配特有的检查（进程是否存在、单写者、读者容量、代码侧访问
//      清单）。**任何** error 都返回 nullopt；Build 成功时所有段已经建好/打开，
//      运行期 Publish/Subscribe 只做名字查表，不会因为"建段失败"才报错。
//
//   3. **类型可校验**：GraphSpec 原本只有 payload_bytes，两个同为 24 B 的结构体
//      无法区分。deploy::ChannelSpec::type 与 ComponentSpec::input_types /
//      output_types 用 idl.h 的 layout_hash 标识线格式；deploy::Validate 在加载期
//      比对，尺寸相同但字段布局不同也会被 E_TYPE_MISMATCH 拒绝。
//
// 代码侧拼写：C++17 没有反射，Build 看不到组件代码里的字符串字面量。要让
// Publish("scna") 在 Build 阶段失败，代码必须把自己的访问清单交给 Build：
//
//     std::vector<keel::PortAccess> ports = {
//         {"sensor", "scan", keel::PortDirection::kOutput},
//     };
//     Context::Build(graph, "ecu", ports, &error);
//
// 这是严格模式：清单必须与图里该进程组件的 inputs/outputs 完全一致，多一个、
// 少一个、方向不对、名字拼错都拒绝。建议通道名用同一组 constexpr 常量同时填
// 图和清单（typo 会变成编译错误）。不带清单的 Build 重载只校验图本身；此时
// Publish 一个未声明的名字会在运行期返回 nullptr 并记录 LastError()——这是
// 兜底，不是推荐路径。
//
// 组件运行期能力（2026-12-15 晚补齐；每一项都有 context_test 的用例）：
//
//   - `Loan`：`ctx.Loan(channel)` 透出 `Publisher::LoanSlotEx/Commit`，组件不必自己
//     持有 Publisher。未提交即析构等价于 Discard（`Publisher::Loan` 的既有约定）。
//   - `ReportHealth`：`ContextOptions::health_timeout_ns > 0` 时 Context 为本进程每个
//     组件建一个 Watchdog 槽，`ctx.ReportHealth()` 就是 `Watchdog::Beat`。组件不保存
//     Watchdog 指针，也不必知道自己的槽位下标。
//   - `Counter`/`Gauge`：透到 Context 拥有的 metrics::Registry，注册名自动加
//     `"<组件名>."` 前缀（两个组件的同名计数器不会撞）。
//   - `ShouldAbort`：读 `Context::BindStopFlag(std::atomic<bool>*)` 绑定的停止标志。
//     executor.h 的 `Executor` 自己没有停止标志，约定见 Context::BindStopFlag 注释。
//   - `Get<T>`：类型化零拷贝借用（`Subscriber::Borrow` + `Frame<T>`）。能校验什么、
//     不能校验什么见下面 §"类型化读取的边界"以及 docs/27-context.md §4.4。
//   - `Call`：按部署图里的 `deploy::ServiceSpec` 调服务。超时、权限、尺寸三条规则
//     都收在 Build/调用两处（见下面 §"服务调用"）。
//
// 类型化读取的边界（诚实说明）：C++17 没有反射，`Get<T>()` 无法从 `T` 自身推出字段
// 布局。不传 TypeDesc 时运行期只比 sizeof(T)，layout_hash 在 Build 阶段靠
// `PortAccess::type` 比对。传入 TypeDesc 时，BorrowFrameChecked 再比一次
// layout_hash 与 size；哈希为 0 则保持旧行为。同尺寸不同布局、又没交出 TypeDesc
// 时，运行期仍然查不出来。
//
// 服务调用（2026-12-16 补齐；deploy::ServiceSpec 落地后不再阻塞）：
//
//   Build 按部署图里的 services 装配两端：
//     - 服务端组件属于本进程 → 建 `ServiceServer`，用 `Context::service_server(name)`
//       取出来（应用负责 SetHandler 与 Poll）；
//     - `clients` 里属于本进程的每个组件 → **各建一个** `ServiceClient`。每个实例
//       独占一个槽位（`ServiceClient::Open` 的 Create req 段就是槽位分配），与
//       `ServiceSpec::max_clients` 的语义一致：一个进程里两个组件调用同一服务不是
//       共享一个客户端的两个线程，而是两个客户端、两个槽位。
//
//   `ctx.Call(...)` 只做三件事：按服务名查绑定、解析超时、把请求交给 ServiceClient。
//   三条必须解决的语义：
//     1. 超时：显式 `timeout_ns` > `ServiceSpec::timeout_ns`；两者都 0 → 返回
//        `kNotBound` 并写明诊断，**绝不**静默使用 100 ms 之类的默认值。
//     2. 权限：只有 `ServiceSpec::clients` 里的组件能调该服务，否则 `kNotClient`。
//        服务端组件自己不在 clients 里时也不能调（服务端不是特殊客户端）。
//     3. 尺寸：`request_bytes <= ServiceSpec::request_bytes` 且
//        `response_capacity >= ServiceSpec::response_bytes`；不满足直接 `kTooSmall`，
//        请求不会发出去（不会让服务端按错误尺寸截断/读越界）。
//     4. 线格式（2026-12-16 起，与通道层对齐）：`ServiceSpec::request_type` /
//        `response_type` 由 `ServiceOptionsFrom` 原样带进 `ServiceOptions`；加载期
//        `deploy::Validate` 已经比对过组件侧的期望（`E_SERVICE_TYPE_MISMATCH`），
//        运行期两端还会比请求/响应头里的 `type_hash`（同尺寸不同布局只有这一层能
//        发现）。不符时返回 `kTypeMismatch`，协议版本不同返回 `kVersionMismatch`；
//        两者都**不会**把对方的字节当成自己的类型解释。
//
//   **Poll 的驱动权在应用**：Context 不建线程（与 `Watchdog::Check()`、executor.h 的
//   既有约定一致），也不替应用决定轮询频率。服务端组件应在自己的 `Step()`（或专用
//   IO 线程）里调用 `ctx->service_server(name)->Poll()`；service.h 要求 Poll 始终由
//   同一个线程调用，Context 无法替调用方满足这条约束。
//
//   失败语义（`ContextCallResult::Status`）：kOk / kTimeout / kQueueFull / kTooSmall /
//   kServerError / kNotBound / kNotClient / kTypeMismatch / kVersionMismatch。具体到
//   service.h 的映射与诊断见 docs/27-context.md §2.5（状态表）与 §8（与设计稿的差距）；
//   服务载荷类型这一层见 docs/65-service-type.md。
//
// 未实现（明确记录，不假装有）：
//   - ChannelSpec.lease_timeout_ns 为 0 时仍用 ChannelOptions 的默认租约（200 ms）。
//     非 0 时 ChannelOptionsFrom 原样传入。
//   - 没有多发布者：数据面是单写者环，`ChannelSpec::many` 声明成 true 会在
//     `deploy::Validate` 就被 `E_MANY_UNSUPPORTED` 拒绝。Build 第一步**无条件**
//     调用 Validate（构造函数私有，Build 是唯一装配入口），所以公共 API 没有
//     "绕过 Validate 直接 Build"的路径；装配层只保留契约守卫
//     `E_CONTEXT_MANY_UNSUPPORTED`（Validate 回归时才可达）与多发布者兜底
//     `E_CONTEXT_MULTI_WRITER`。
//   - 发现是可选的：ContextOptions.discovery 非空时，订阅端在租约内等待发布端
//     登记并建段；指针为空时仍要求段已经存在（单进程测试不睡眠）。
//   - 没有 Config（设计稿的声明式容器）：类型化端口在 ports.h 里（`ports::InputPort<T>`
//     / `ports::OutputPort<T>` / `ports::ComponentPorts`，见 docs/27-context.md §4.5），
//     但参数仍是一个进程一份 ParamSet，不是每组件一份；QoS/时钟也不在 Config 里。
//   - 服务载荷的类型只校验"声明的类型"：`ServiceSpec::request_type/response_type`
//     为空时（旧图）这一端不参与校验，两端都不声明就与升版本前完全一致。运行期
//     只能比 `type_hash`——如果画图的人两个方向都没声明，服务层没有别的信息来源。
//
// 线程模型：Build/For/Params 在启动阶段单线程调用；ComponentContext 的生命周期
// 覆盖 Context。Params()/NowNs()/ShouldAbort() 可多线程调用；Counter()/Gauge() 第一次
// 调用会往 Registry 的 map 里插节点，只应在初始化阶段做（之后缓存引用）；
// 同一个 ComponentContext 的 Publish/Subscribe/Loan/BorrowFrame/Call/LastError 不保证
// 线程安全（一个组件一个上下文）；不同组件的 Call 可以并发（各自持有独立的
// ServiceClient）。ServiceServer 的 Poll 必须由同一个线程调用（service.h 的约束）。

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#if defined(__linux__)
#include <sys/mman.h>
#endif
#include <chrono>
#include <map>
#include <memory>
#include <thread>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/hsm.h"
#include "keel/discovery.h"
#include "keel/merger.h"
#include "keel/health.h"
#include "keel/idl.h"
#include "keel/metrics.h"
#include "keel/pal/clock.h"
#include "keel/param.h"
#include "keel/service.h"
#include "keel/status.h"

namespace keel {

// ---------------------------------------------------------------- 类型标识

/// 从 IDL 类型描述生成部署层的类型快照。
///
/// 用法（类型描述由 MakeTypeDesc 在编译期生成，不需要运行期反射）：
///
///     constexpr idl::FieldDesc kFields[] = {KEEL_FIELD(PointCloud, stamp), ...};
///     constexpr idl::TypeDesc kPointCloud =
///         idl::MakeTypeDesc<PointCloud>("PointCloud", kFields, 2);
///     ChannelSpec channel;
///     keel::SetChannelType(channel, kPointCloud);   // 同时写 type 与 payload_bytes
inline deploy::TypeId TypeIdFrom(const idl::TypeDesc& type) {
    deploy::TypeId id;
    id.layout_hash = type.layout_hash;
    id.size = type.size;
    if (type.name != nullptr) {
        id.name = type.name;
    }
    return id;
}

/// 一次写入通道的线格式：type 与 payload_bytes 必须相等，分开写迟早不一致。
inline void SetChannelType(deploy::ChannelSpec& channel, const idl::TypeDesc& type) {
    channel.type = TypeIdFrom(type);
    channel.payload_bytes = type.size;
}

/// 一次写入服务的请求线格式：request_type 与 request_bytes 必须相等，分开写迟早
/// 不一致（与 SetChannelType 同一约定）。服务端与客户端都从这一份 ServiceSpec 推导
/// ServiceOptions，因此两端拿到的类型必然相同。
inline void SetServiceRequestType(deploy::ServiceSpec& service, const idl::TypeDesc& type) {
    service.request_type = TypeIdFrom(type);
    service.request_bytes = type.size;
}

/// 一次写入服务的响应线格式：response_type 与 response_bytes 同时写。
inline void SetServiceResponseType(deploy::ServiceSpec& service, const idl::TypeDesc& type) {
    service.response_type = TypeIdFrom(type);
    service.response_bytes = type.size;
}

/// 请求 + 响应一次写全。只声明一个方向也合法（另一个方向不校验）。
inline void SetServiceTypes(deploy::ServiceSpec& service, const idl::TypeDesc& request,
                            const idl::TypeDesc& response) {
    SetServiceRequestType(service, request);
    SetServiceResponseType(service, response);
}

// ---------------------------------------------------------------- 认证密钥

/// 十六进制字符 -> 半字节；非法字符返回 -1。
inline int HexNibble(char c) {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

/// 把 32 个十六进制字符解析成 16 B 认证密钥（`e2e::kAuthKeySize`）。
///
/// 允许 `0x` 前缀，以及 `:`/`-`/`_`/空白作为分隔（`00:11:22:…` 这类写法直接可用）。
/// 长度不是恰好 32 个十六进制数字、或出现非法字符时返回 false 且**不改 out**
/// （不留下半截密钥——半截密钥比没有密钥更糟）。
///
/// 为什么只提供"解析"、不提供"读取"：**从哪里读密钥是供应流程的策略**。本库
/// 不读文件、不读环境变量（与 e2e_auth.h 的约定一致，docs/62 §4）。应用启动时
/// 自己决定读 0600 文件、环境变量还是 KMS，把结果交给 `AuthKeyring::Set`。
inline bool ParseAuthKeyHex(const std::string& text, std::byte* out) {
    if (out == nullptr) {
        return false;
    }
    size_t i = 0;
    if (text.size() >= 2 && text[0] == '0' && (text[1] == 'x' || text[1] == 'X')) {
        i = 2;
    }
    std::array<std::byte, e2e::kAuthKeySize> key{};
    size_t nibbles = 0;
    for (; i < text.size(); ++i) {
        const char c = text[i];
        if (c == ':' || c == '-' || c == '_' || c == ' ' || c == '\t' || c == '\n' || c == '\r') {
            continue;
        }
        const int value = HexNibble(c);
        if (value < 0 || nibbles >= 2 * e2e::kAuthKeySize) {
            return false;
        }
        const size_t index = nibbles / 2;
        key[index] = (nibbles % 2 == 0)
                         ? static_cast<std::byte>(value << 4)
                         : static_cast<std::byte>(static_cast<int>(key[index]) | value);
        ++nibbles;
    }
    if (nibbles != 2 * e2e::kAuthKeySize) {
        return false;
    }
    for (size_t k = 0; k < key.size(); ++k) {
        out[k] = key[k];
    }
    return true;
}

/// 认证密钥环：通道名 -> 16 B 密钥。**装配层**（不是部署图）注入。
///
/// 为什么不放部署图（本层最重要的决策）：部署图会被复制、打印进诊断、进日志、
/// 进版本库、进 CI 缓存。密钥一旦在那里，SipHash 的 128 位密钥就等于公开——
/// docs/62 §4 明确禁止。因此：
///   - 部署图只写"这条通道要认证"（`ChannelSpec::auth`）；
///   - 密钥在进程启动时由供应流程读入（0600 密钥文件 / 环境变量 / KMS），
///     放进 `AuthKeyring`，通过 `ContextOptions::auth_keys` 交给 Build；
///   - Build 期解析每条认证通道的密钥，缺一条就**拒绝启动**
///     （`E_CONTEXT_AUTH_KEY_MISSING`），绝不降级成 `auth: none`。
///
/// 威胁模型与三种来源的取舍见 docs/72 §2（表：环境变量 / 文件 / KMS 各自挡住
/// 什么、向谁暴露）。要点：环境变量对**同 uid 的任何进程**可见
/// （`/proc/<pid>/environ`），只适合开发机；产线用 0600 root 文件或 KMS。
///
/// 生命周期：AuthKeyring 必须比 Context 活得久。`Authenticator::Create` 只把
/// 前 16 字节读成 k0/k1，之后不再引用这里的指针。
class AuthKeyring {
public:
    AuthKeyring() = default;
    AuthKeyring(const AuthKeyring&) = delete;
    AuthKeyring& operator=(const AuthKeyring&) = delete;
    AuthKeyring(AuthKeyring&& other) noexcept { MoveFrom(other); }
    AuthKeyring& operator=(AuthKeyring&& other) noexcept {
        if (this != &other) {
            Clear();
            MoveFrom(other);
        }
        return *this;
    }
    ~AuthKeyring() { Clear(); }

    /// 写入/覆盖一条通道的密钥。`key_size` 必须 >= 16（SipHash 的密钥空间就是
    /// 128 位；多余字节不增加强度也不削弱强度，只取前 16 字节）。
    /// 空通道名 / 空指针 / 短密钥返回 false（不写入）。
    bool Set(const std::string& channel, const std::byte* key, size_t key_size) {
        if (channel.empty() || key == nullptr || key_size < e2e::kAuthKeySize) {
            return false;
        }
        Entry entry;
        for (size_t i = 0; i < entry.bytes.size(); ++i) {
            entry.bytes[i] = key[i];
        }
        keys_[channel] = entry;
        if (!LockRegion(channel, /*previous=*/false)) {
            WipeEntry(channel);
            keys_.erase(channel);
            return false;
        }
        return true;
    }

    /// 上一把钥，供轮换窗口。当前钥必须已经 Set。短钥 / 未知通道返回 false。
    bool SetPrevious(const std::string& channel, const std::byte* key, size_t key_size) {
        if (key == nullptr || key_size < e2e::kAuthKeySize) {
            return false;
        }
        const auto it = keys_.find(channel);
        if (it == keys_.end()) {
            return false;
        }
        for (size_t i = 0; i < it->second.previous.size(); ++i) {
            it->second.previous[i] = key[i];
        }
        it->second.has_previous = true;
        if (!LockRegion(channel, /*previous=*/true)) {
            WipePrevious(it->second);
            it->second.has_previous = false;
            return false;
        }
        return true;
    }

    bool SetPreviousHex(const std::string& channel, const std::string& hex) {
        std::array<std::byte, e2e::kAuthKeySize> bytes{};
        if (!ParseAuthKeyHex(hex, bytes.data())) {
            return false;
        }
        return SetPrevious(channel, bytes.data(), bytes.size());
    }

    /// 打开线上 key id（标签前 1 字节）。默认关，线格式不变。
    bool EnableKeyId(const std::string& channel, uint8_t key_id) {
        const auto it = keys_.find(channel);
        if (it == keys_.end()) {
            return false;
        }
        it->second.key_id_enabled = true;
        it->second.key_id = key_id;
        return true;
    }

    /// 非 0 时所有通道的 MAC 都混入这个 epoch（不写到线上）。
    void SetBootEpoch(uint64_t epoch) { boot_epoch_ = epoch; }
    uint64_t boot_epoch() const { return boot_epoch_; }

    /// 从十六进制字符串写入（32 个 hex 字符 = 16 B），见 `ParseAuthKeyHex`。
    bool SetHex(const std::string& channel, const std::string& hex) {
        std::array<std::byte, e2e::kAuthKeySize> bytes{};
        if (!ParseAuthKeyHex(hex, bytes.data())) {
            return false;
        }
        return Set(channel, bytes.data(), bytes.size());
    }

    /// 查找一条通道的密钥。返回 nullptr 表示**没有注入**（Build 会因此拒绝启动）。
    const std::byte* Find(const std::string& channel, size_t* key_size) const {
        const auto it = keys_.find(channel);
        if (it == keys_.end()) {
            if (key_size != nullptr) {
                *key_size = 0;
            }
            return nullptr;
        }
        if (key_size != nullptr) {
            *key_size = it->second.bytes.size();
        }
        return it->second.bytes.data();
    }

    const std::byte* FindPrevious(const std::string& channel, size_t* key_size) const {
        const auto it = keys_.find(channel);
        if (it == keys_.end() || !it->second.has_previous) {
            if (key_size != nullptr) {
                *key_size = 0;
            }
            return nullptr;
        }
        if (key_size != nullptr) {
            *key_size = it->second.previous.size();
        }
        return it->second.previous.data();
    }

    bool KeyIdEnabled(const std::string& channel) const {
        const auto it = keys_.find(channel);
        return it != keys_.end() && it->second.key_id_enabled;
    }

    uint8_t KeyId(const std::string& channel) const {
        const auto it = keys_.find(channel);
        return it == keys_.end() ? 0 : it->second.key_id;
    }

    bool Contains(const std::string& channel) const { return keys_.find(channel) != keys_.end(); }
    size_t size() const { return keys_.size(); }

    /// 诊断：只列通道名（**绝不打印密钥本体，也不打印指纹**——指纹在多设备
    /// 同钥的场景下会帮攻击者确认"哪些设备共用了同一把钥"）。
    std::string Describe() const {
        if (keys_.empty()) {
            return "（空：没有注入任何认证密钥）";
        }
        std::string text;
        for (const auto& entry : keys_) {
            if (!text.empty()) {
                text += "、";
            }
            text += entry.first;
        }
        return text + "（共 " + std::to_string(keys_.size()) + " 条；密钥本体不打印）";
    }

    /// 清零并清空（析构时自动调用）。尽力而为：挡不住 core dump / swap，见
    /// docs/62 §4。
    void Clear() {
        for (auto& entry : keys_) {
            UnlockEntry(entry.second);
            WipeBytes(entry.second.bytes);
            WipeBytes(entry.second.previous);
            entry.second.has_previous = false;
            entry.second.current_locked = false;
            entry.second.previous_locked = false;
        }
        keys_.clear();
    }

private:
    struct Entry {
        std::array<std::byte, e2e::kAuthKeySize> bytes{};
        std::array<std::byte, e2e::kAuthKeySize> previous{};
        bool has_previous = false;
        bool key_id_enabled = false;
        uint8_t key_id = 0;
        bool current_locked = false;
        bool previous_locked = false;
    };

    static void WipeBytes(std::array<std::byte, e2e::kAuthKeySize>& bytes) {
        volatile std::byte* p = bytes.data();
        for (size_t i = 0; i < bytes.size(); ++i) {
            p[i] = std::byte{0};
        }
    }

    void WipePrevious(Entry& entry) { WipeBytes(entry.previous); }

    void WipeEntry(const std::string& channel) {
        const auto it = keys_.find(channel);
        if (it == keys_.end()) {
            return;
        }
        UnlockEntry(it->second);
        WipeBytes(it->second.bytes);
        WipeBytes(it->second.previous);
    }

    /// 当前钥和上一把钥分开锁。mlock 失败则注钥失败，不把没锁页的密钥留在进程里。
    bool LockRegion(const std::string& channel, bool previous) {
        const auto it = keys_.find(channel);
        if (it == keys_.end()) {
            return false;
        }
        bool* flag = previous ? &it->second.previous_locked : &it->second.current_locked;
        std::byte* ptr = previous ? it->second.previous.data() : it->second.bytes.data();
        if (*flag) {
            return true;
        }
#if defined(__linux__)
        if (::mlock(ptr, e2e::kAuthKeySize) != 0) {
            return false;
        }
#else
        (void)ptr;
#endif
        *flag = true;
        return true;
    }

    static void UnlockEntry(Entry& entry) {
#if defined(__linux__)
        if (entry.current_locked) {
            ::munlock(entry.bytes.data(), entry.bytes.size());
        }
        if (entry.previous_locked) {
            ::munlock(entry.previous.data(), entry.previous.size());
        }
#else
        (void)entry;
#endif
    }

    void MoveFrom(AuthKeyring& other) {
        keys_ = std::move(other.keys_);
        boot_epoch_ = other.boot_epoch_;
        other.boot_epoch_ = 0;
        other.keys_.clear();
    }

    std::map<std::string, Entry> keys_;
    uint64_t boot_epoch_ = 0;
};

/// 部署层的认证模式 -> 数据面的 `e2e::AuthMode`。两边枚举刻意同构，映射只写一处。
///
/// 非法值（`static_cast<deploy::AuthMode>(7)`）返回 kNone，但这条路走不到：
/// `deploy::Validate` 已经用 `E_AUTH_MODE_INVALID` 拒绝，而 `Build` 先跑 Validate。
inline e2e::AuthMode ToAuthMode(deploy::AuthMode mode) {
    switch (mode) {
        case deploy::AuthMode::kNone:
            return e2e::AuthMode::kNone;
        case deploy::AuthMode::kMac32:
            return e2e::AuthMode::kMac32;
        case deploy::AuthMode::kMac64:
            return e2e::AuthMode::kMac64;
    }
    return e2e::AuthMode::kNone;
}

// ---------------------------------------------------------------- 推导规则

/// GraphSpec -> ChannelOptions 的**唯一**推导函数。
///
/// | ChannelOptions 字段 | 来源 |
/// |---|---|
/// | name | ChannelSpec::name |
/// | payload_bytes | ChannelSpec::payload_bytes（与 type.size 相等，Validate 保证） |
/// | depth | RoundUpPow2(ChannelSpec::history)：数据面要求槽位数是 2 的幂 |
/// | max_subscribers | EffectiveReaders(ChannelSpec)：subscribers == 0 视为 1 |
/// | delivery | deploy::Delivery 同值映射到 keel::Delivery |
/// | lease_timeout_ns | ChannelSpec::lease_timeout_ns；0 保留 ChannelOptions 默认值 |
/// | auth | deploy::AuthMode 同值映射到 e2e::AuthMode |
/// | auth_key / auth_key_size | `keys->Find(ChannelSpec::name)`；**缺密钥就留空** |
/// | integrity | deploy::Integrity 同值映射到 keel::Integrity（默认 off） |
///
/// depth 与 max_subscribers 的取整/下限口径和 deploy::Validate 的内存池核算
/// （E_POOL_TOO_SMALL）完全一致：同一份图算出来的预算就是同一份图建出来的段。
/// `integrity` 也一样：它参与段布局，`E_POOL_TOO_SMALL` 按同一个开关加钱。
inline ChannelOptions ChannelOptionsFrom(const deploy::ChannelSpec& channel,
                                         const AuthKeyring* keys = nullptr,
                                         uint64_t chain_deadline_ns = 0,
                                         uint32_t clock_id = 0) {
    ChannelOptions options;
    options.name = channel.name;
    options.payload_bytes = channel.payload_bytes;
    options.depth = deploy::RoundUpPow2(channel.history);
    options.max_subscribers = deploy::EffectiveReaders(channel);
    if (channel.delivery == deploy::Delivery::kQueue) {
        options.delivery = Delivery::kQueue;
    } else if (channel.delivery == deploy::Delivery::kDropOldest) {
        options.delivery = Delivery::kDropOldest;
    } else {
        options.delivery = Delivery::kLatest;
    }
    options.auth = ToAuthMode(channel.auth);
    // 槽位完整性校验：deploy::Integrity 同值映射到 keel::Integrity。开关在段尾
    // （CRC 数组），与 auth 正交、可同开；段头会记下它，两端不一致时 Open 失败。
    options.integrity =
        channel.integrity == deploy::Integrity::kOn ? Integrity::kOn : Integrity::kOff;
    // 密钥：**只从 keyring 取，绝不在这里编一个**。找不到就留空，让
    // Publisher::Create / Subscriber::Open 在装配期 fail-closed 拒绝
    // （调用方应先跑 deploy::Validate 与 Build 的 E_CONTEXT_AUTH_KEY_MISSING）。
    // auth == kNone 时连查都不查：Authenticator::Create 要求 kNone 必须不带密钥，
    // 顺手传一把钥进去会让 Create 失败（"以为在保护"的写法要被拒绝）。
    if (options.auth != e2e::AuthMode::kNone && keys != nullptr) {
        size_t key_size = 0;
        const std::byte* key = keys->Find(channel.name, &key_size);
        options.auth_key = key;
        options.auth_key_size = key_size;
        size_t prev_size = 0;
        options.auth_prev_key = keys->FindPrevious(channel.name, &prev_size);
        options.auth_prev_key_size = prev_size;
        options.auth_key_id = keys->KeyIdEnabled(channel.name);
        options.auth_key_id_value = keys->KeyId(channel.name);
        options.auth_boot_epoch = keys->boot_epoch();
    }
    if (channel.lease_timeout_ns != 0) {
        options.lease_timeout_ns = channel.lease_timeout_ns;
    }
    options.poison_after = channel.poison_after;
    options.header = channel.header || channel.variable;
    options.notify = channel.notify;
    options.hugepage = channel.hugepage;
        if (channel.has_qos) {
        const ChannelParams projected = ToChannelParams(channel.qos);
        const size_t logical = channel.history == 0 ? 1 : channel.history;
        options.depth = deploy::RoundUpPow2(logical);
        options.delivery =
            projected.queue_semantics ? Delivery::kQueue : Delivery::kDropOldest;
        options.deadline_ns = channel.qos.deadline_ns;
        options.lifespan_ns = channel.qos.lifespan_ns;
        if (options.lifespan_ns != 0) {
            options.header = true;
        }
        if (channel.qos.liveliness_ns != 0) {
            options.lease_timeout_ns = channel.qos.liveliness_ns;
        }
        options.replay_retained = channel.qos.durability == Durability::kTransientLocal;
    }
    if (chain_deadline_ns != 0) {
        options.chain_deadline_ns = chain_deadline_ns;
        options.header = true;
    }
    options.encrypt = channel.encrypt;
    if (channel.encrypt && keys != nullptr) {
        size_t key_size = 0;
        const std::byte* key = keys->Find(channel.name, &key_size);
        options.encrypt_key = key;
        options.encrypt_key_size = key_size;
    }
    if (channel.encrypt && (options.encrypt_key == nullptr || options.encrypt_key_size < 16)) {
        static uint8_t hsm_key[16];
        if (TryLoadPkcs11Key(hsm_key, sizeof hsm_key)) {
            options.encrypt_key = reinterpret_cast<const std::byte*>(hsm_key);
            options.encrypt_key_size = 16;
        }
    }
    options.clock_id = clock_id;
    if (clock_id == 2u) {
        options.now_ns = []() -> uint64_t {
            uint64_t ns = 0;
            return pal::TryTaiNs(&ns) ? ns : 0;
        };
        options.header = true;
    }
    return options;
}

inline bool IsMergeSource(const deploy::GraphSpec& spec, const std::string& name) {
    for (const deploy::ChannelSpec& channel : spec.channels) {
        for (const std::string& source : channel.merge_from) {
            if (source == name) {
                return true;
            }
        }
    }
    return false;
}

inline std::string MergeOwnerProcess(const deploy::GraphSpec& spec,
                                     const deploy::ChannelSpec& channel) {
    for (const deploy::ComponentSpec& component : spec.components) {
        for (const std::string& input : component.inputs) {
            if (input == channel.name) {
                return component.process;
            }
        }
    }
    for (const std::string& source : channel.merge_from) {
        for (const deploy::ComponentSpec& component : spec.components) {
            for (const std::string& output : component.outputs) {
                if (output == source) {
                    return component.process;
                }
            }
        }
    }
    return spec.components.empty() ? std::string() : spec.components.front().process;
}

inline ChannelOptions ChannelOptionsFromGraph(const deploy::GraphSpec& spec,
                                              const deploy::ChannelSpec& channel,
                                              const AuthKeyring* keys = nullptr,
                                              uint64_t chain_deadline_ns = 0,
                                              uint32_t clock_id = 0) {
    ChannelOptions options = ChannelOptionsFrom(channel, keys, chain_deadline_ns, clock_id);
    if (IsMergeSource(spec, channel.name)) {
        options.max_subscribers += 1;
    }
    return options;
}

/// GraphSpec.services -> ServiceOptions 的**唯一**推导函数（与 ChannelOptionsFrom
/// 同一套"部署层是唯一事实来源"的规则）。
///
/// | ServiceOptions 字段 | 来源 | 说明 |
/// |---|---|---|
/// | `name` | `ServiceSpec::name` | 派生 `svc.<name>.{req,resp}.<slot>` |
/// | `request_bytes` / `response_bytes` | `ServiceSpec` 同名字段 | Validate 保证 > 0 且 <= 1 MiB |
/// | `request_type` / `response_type` | `ServiceSpec` 同名字段 | 可选；size 与字节数一致 |
/// | `max_clients` | `ServiceSpec::max_clients` | 槽位对数；每客户端一个槽位 |
/// | `depth` | `deploy::kServiceChannelDepth` | 部署层刻意不暴露（服务通道的槽位数不是部署决策） |
/// | `client_idle_ns` | 不推导 | 保留 ServiceOptions 默认 2 s：异常退出后的回收策略 |
///
/// `ServiceSpec::timeout_ns` 不在这里：它不是服务模块的字段，而是 `ctx.Call()` 的
/// 默认超时，运行期由 `ComponentContext::Call` 解析（显式 > Spec > 拒绝）。
inline ServiceOptions ServiceOptionsFrom(const deploy::ServiceSpec& service) {
    ServiceOptions options;
    options.name = service.name;
    options.request_bytes = service.request_bytes;
    options.response_bytes = service.response_bytes;
    // 类型跟着字节数一起推导：两端（服务端 / 各客户端）用的都是这一份 ServiceSpec，
    // 所以 Build 出来的 ServiceOptions 在类型上也必然一致。空 TypeId 原样传下去
    // （= 不校验），这是"旧的、不带类型的部署图仍然能跑"的唯一入口。
    options.request_type = service.request_type;
    options.response_type = service.response_type;
    options.depth = deploy::kServiceChannelDepth;
    options.max_clients = service.max_clients;
    return options;
}

// ---------------------------------------------------------------- 组件视图

/// 端口方向。与 ComponentSpec::inputs/outputs 的划分一致。
enum class PortDirection {
    kInput,
    kOutput,
};

inline const char* PortDirectionName(PortDirection direction) {
    return direction == PortDirection::kOutput ? "输出" : "输入";
}

/// 代码侧的一条通道访问声明（严格 Build 用）。
///
/// 只声明"代码会按这个名字、这个方向访问"，不重复声明布局参数——布局参数的
/// 唯一来源仍然是 GraphSpec。Build 会把它与图中该组件的 inputs/outputs 对齐。
struct PortAccess {
    std::string component;
    std::string channel;
    PortDirection direction = PortDirection::kInput;

    /// 代码侧声明的线格式（可选）。
    ///
    /// 非空时 Build 做两件事：① `idl::Validate(*type)` 抓描述自身过期（哈希过期、
    /// 字段越界、字段重叠）；② 与通道的 `ChannelSpec::type` 比 layout_hash 与 size。
    /// 任一不符都是 Build 失败（E_CONTEXT_TYPE_INVALID / E_CONTEXT_TYPE_UNDECLARED /
    /// E_CONTEXT_TYPE_MISMATCH）。
    ///
    /// 空表示"这一端不声明类型"：Build 不校验代码侧布局，`Get<T>()` 只按部署图声明
    /// 的通道类型比 sizeof(T)（若部署图也没声明类型，`Get<T>()` 直接拒绝）。
    const idl::TypeDesc* type = nullptr;
};

// ---------------------------------------------------------------- 服务调用结果

/// `ComponentContext::Call()` 的返回值。
///
/// 为什么没有直接叫 `keel::CallResult`：`include/keel/service.h` 已经用这个名字
/// 表示 `ServiceClient::CallEx()` 的结果（`CallStatus status; size_t bytes`）。
/// 那是运行期服务模块的细粒度结果，本结构是"部署图绑定之后"的结果——两者字段与
/// 状态集合都不同，合并不了，而 service.h 是既有公开 API，不能为这一层改名。
/// 因此上下文层用 `ContextCallResult`；语义按设计稿的 7 个状态。
struct ContextCallResult {
    enum class Status {
        kOk,               // 成功；response_bytes 是实际响应长度
        kTimeout,          // 截止时间内没等到响应（服务端没启动/没 Poll/卡住）
        kQueueFull,        // 请求环一直满到截止时间（服务端在 Poll 但取不走或处理不过来）
        kTooSmall,         // 请求/响应尺寸与部署图不符；请求未发出
        kServerError,      // 服务端明确报错（无 handler / 请求头非法 / 响应头非法）
        kNotBound,         // 没有可用的绑定：服务不存在、超时两个来源都是 0
        kNotClient,        // 本组件不在该服务的 clients 列表里（无权限）
        kTypeMismatch,     // 请求/响应的线格式与对端声明的 TypeId 不符
        kVersionMismatch,  // 对端协议版本不同（新旧版本二进制混跑）
    };

    Status status = Status::kNotBound;
    /// kOk 时是响应长度；底层截断（kTooSmall）时是实际写入的长度；Context 预检
    /// 拒绝尺寸时为 0（请求没有发出）。
    size_t response_bytes = 0;

    bool ok() const { return status == Status::kOk; }
};

// ---------------------------------------------------------------- 零拷贝写句柄

/// `ComponentContext::Loan()` 的返回值：自带提交能力的零拷贝写句柄。
///
/// 语义完全是 `Publisher::Loan` 的转手，多出来的只有 `Commit()`/`Discard()`：
/// 组件不需要保存 `Publisher*`。未提交就析构等价于 Discard（`Publisher::Loan` 的
/// 既有约定：docs/09-code-quality.md）。只能移动，不能拷贝。
class ChannelLoan {
public:
    ChannelLoan() = default;
    ChannelLoan(Publisher* owner, Publisher::Loan loan) : owner_(owner), loan_(std::move(loan)) {}

    ChannelLoan(const ChannelLoan&) = delete;
    ChannelLoan& operator=(const ChannelLoan&) = delete;
    ChannelLoan(ChannelLoan&&) noexcept = default;
    ChannelLoan& operator=(ChannelLoan&&) noexcept = default;
    /// 未提交即析构 = Discard（由 Publisher::Loan 的析构完成）。
    ~ChannelLoan() = default;

    /// 可写载荷（段内地址，零拷贝）。`capacity()` 等于通道的 payload_bytes。
    std::byte* data() noexcept { return loan_.data; }
    const std::byte* data() const noexcept { return loan_.data; }
    size_t capacity() const noexcept { return loan_.capacity; }

    /// 提交后这一帧会得到的序号（尚未提交时是"将要"的序号）。
    uint64_t seq() const noexcept { return loan_.seq(); }

    /// 还能提交：既没 Commit/Discard，宿主也还活着。
    bool valid() const noexcept { return owner_ != nullptr && loan_.valid(); }

    /// 发布这一帧。重复提交 / 已被 Publish 作废 / 宿主已销毁时返回 false（不崩溃）。
    bool Commit() {
        if (owner_ == nullptr) {
            return false;
        }
        const bool committed = owner_->Commit(loan_);
        owner_ = nullptr;  // 句柄一次性：失败也不允许再试
        return committed;
    }

    /// 放弃这一帧（幂等）。不调用也可以：析构会自动放弃。
    void Discard() noexcept {
        if (owner_ != nullptr) {
            owner_->Discard(loan_);
            owner_ = nullptr;
        }
    }

private:
    Publisher* owner_ = nullptr;
    Publisher::Loan loan_;
};

// ---------------------------------------------------------------- 类型化借用

/// 借出的一帧的裸信息。`subscriber == nullptr` 表示没有借到。
///
/// 由 `ComponentContext::BorrowFrame()` 返回；正常代码用 `Get<T>()`，不直接用这个。
struct BorrowedFrame {
    const void* data = nullptr;
    size_t bytes = 0;
    uint64_t seq = 0;
    Subscriber* subscriber = nullptr;
    bool* outstanding = nullptr;  // 视图的"借用中"标志，Frame 归还时清零
};

/// 类型化借用的一帧（零拷贝）。析构自动归还槽位。
///
///     if (auto frame = ctx.Get<PointCloud>("scan")) {
///         use(*frame);          // 直接读段内载荷，不经过 memcpy
///     }                         // 离开作用域归还
///
/// 为什么同时只允许一个未归还的 Frame：`dp::Ring::BorrowNext` 把读者游标留在原处，
/// 第二笔借用会指向同一个槽位；两次 Release 又会白跳一帧。Context 在视图里记录
/// "借用中"并在第二次借用时拒绝（写进 LastError），而不是静默丢帧。
template <typename T>
class Frame {
public:
    Frame() = default;
    explicit Frame(const BorrowedFrame& raw) : raw_(raw) {}

    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;
    Frame(Frame&& other) noexcept : raw_(other.raw_) { other.raw_ = BorrowedFrame{}; }
    Frame& operator=(Frame&& other) noexcept {
        if (this != &other) {
            Release();
            raw_ = other.raw_;
            other.raw_ = BorrowedFrame{};
        }
        return *this;
    }
    ~Frame() { Release(); }

    /// 是否借到了一帧。
    explicit operator bool() const noexcept { return raw_.data != nullptr; }

    const T* get() const noexcept { return static_cast<const T*>(raw_.data); }
    const T* operator->() const noexcept { return get(); }
    const T& operator*() const noexcept { return *get(); }
    size_t bytes() const noexcept { return raw_.bytes; }
    uint64_t seq() const noexcept { return raw_.seq; }

    /// 归还槽位（幂等）。不调用也可以：析构会自动归还。
    void Release() noexcept {
        if (raw_.subscriber == nullptr) {
            return;
        }
        raw_.subscriber->Release();
        if (raw_.outstanding != nullptr) {
            *raw_.outstanding = false;
        }
        raw_ = BorrowedFrame{};
    }

private:
    BorrowedFrame raw_;
};

inline Status MapCallStatus(CallStatus status) {
    switch (status) {
        case CallStatus::kOk:
            return Status::kOk;
        case CallStatus::kTimeout:
            return Status::kTimeout;
        case CallStatus::kTypeMismatch:
            return Status::kTypeMismatch;
        case CallStatus::kInvalidArgument:
            return Status::kInvalid;
        default:
            return Status::kRejected;
    }
}

/// 组件运行期能看到的全部东西。由 Context 派生，组件不自己 new 通道。
///
/// 生命周期：Build 成功后由 Context 持有，直到 Context 析构。组件只保存指针。
class ComponentContext {
public:
    virtual ~ComponentContext() = default;

    /// 按部署图里的名字取发布端。只有 ComponentSpec::outputs 里的通道可发布。
    ///
    /// 返回 nullptr 表示这个名字不是本组件的输出通道（拼错/方向不对/未声明），
    /// 同时把原因写进 LastError()。Build 成功后通道一定已经建好，nullptr 只可能
    /// 是"访问了不该访问的名字"，不会是"段没建出来"。
    virtual Publisher* publisher(const char* channel) = 0;

    /// 旧名字。新代码用 publisher()。
    Publisher* Publish(const char* channel) { return publisher(channel); }

    /// 按部署图里的名字取订阅端。只有 ComponentSpec::inputs 里的通道可订阅。
    /// 失败语义与 Publish 相同。
    virtual Subscriber* Subscribe(const char* channel) = 0;

    /// 按服务名调用（同步、阻塞到响应或超时）。请求/响应尺寸由部署图的
    /// `deploy::ServiceSpec` 决定，见下面的 §"服务调用"。
    ///
    /// 服务名按 `deploy::NormalizedShmName` 规范化后匹配（PAL 会把 '/' 改写成 '.'，
    /// 所以 `pose/imu` 与 `pose.imu` 指向同一条服务；部署层也按规范化名判重）。
    ///
    /// `timeout_ns` 的解析顺序：
    ///   1. 显式 `timeout_ns != 0` → 用它（可以比 Spec 的默认值更长/更短）；
    ///   2. 否则用 `ServiceSpec::timeout_ns`；
    ///   3. 两者都是 0 → 返回 `kNotBound`，`LastError()` 说明部署图与调用都没给超时。
    /// **没有任何隐藏默认值**：不会悄悄用 service.h `Call()` 的 100 ms 默认实参。
    ///
    /// 权限：只有 `ServiceSpec::clients` 里列出的组件能调；否则 `kNotClient`，
    /// `AccessErrors()` 计数。服务端组件自己不在 clients 里时同样不能调。
    ///
    /// 尺寸契约（在发请求之前检查，失败返回 `kTooSmall`，请求不会到达服务端）：
    ///   - `request_bytes <= ServiceSpec::request_bytes`；
    ///   - `response_capacity >= ServiceSpec::response_bytes`。后者是部署图的
    ///     "最坏响应"承诺：接受更小的缓冲区就等于允许一次合法的响应被静默截断。
    ///     更大的容量合法（多出来的字节不会被写）。
    ///
    /// 类型契约（两层，缺一不可）：
    ///   - **Build 期**：`ServiceSpec::request_type/response_type` 与组件声明的期望
    ///     （`ComponentSpec::service_request_types/service_response_types`）逐字段比对，
    ///     不一致 Build 失败（`E_SERVICE_TYPE_MISMATCH`）——同尺寸换序（Pose /
    ///     PoseSwapped 都是 32 B）在这里被拦住，不花一次调用；
    ///   - **运行期**：请求/响应头里的 `type_hash` 与两端声明的 `TypeId` 不符 →
    ///     `kTypeMismatch`；协议版本不同 → `kVersionMismatch`。对端字节不会被按本端
    ///     布局解释（详见 docs/65-service-type.md）。
    ///
    /// 线程：同一个 `ComponentContext` 的 `Call` 不能并发（`ServiceClient` 非线程
    /// 安全，与 Publish/Loan 的边界一致）；不同组件的 `Call` 可以并发，因为它们
    /// 持有各自独立的 `ServiceClient` 与槽位。
    virtual ContextCallResult Call(const char* service, const void* request, size_t request_bytes,
                                   void* response, size_t response_capacity,
                                   uint64_t timeout_ns = 0) = 0;

    /// 零拷贝写：预留一个槽位直接写，写完 `Commit()`。
    ///
    /// 透出 `Publisher::LoanSlotEx`：组件不需要保存 `Publisher*`。失败返回 nullopt，
    /// 原因写进 `LastError()`，两种情况分开计：
    ///   - 名字不是本组件的输出通道 → **计入** `AccessErrors()`（与 Publish 同一套判定）；
    ///   - 通道忙（已有一笔未完成）/ kQueue 环满 / 载荷超限 → **不**计入
    ///     `AccessErrors()`：这是流控，不是访问错误，退避重试是正常用法。
    virtual std::optional<ChannelLoan> Loan(const char* channel) = 0;

    /// 类型化零拷贝读的底层：借出下一条帧，`sizeof(T)` 由调用方给。用 `Get<T>()`。
    ///
    /// 只支持 kQueue 通道。失败时返回 `data == nullptr` 的 `BorrowedFrame` 并写
    /// `LastError()`；"没有新帧"（kEmpty）不算错误，`LastError()` 会被清空。
    virtual BorrowedFrame BorrowFrame(const char* channel, size_t element_bytes) = 0;

    /// `layout_hash != 0` 时必须与通道声明的哈希一致；`declared_size != 0` 时必须等于
    /// `element_bytes`。两者都为 0 时与 `BorrowFrame` 相同。
    virtual BorrowedFrame BorrowFrameChecked(const char* channel, size_t element_bytes,
                                             uint64_t layout_hash, uint32_t declared_size) {
        (void)layout_hash;
        (void)declared_size;
        return BorrowFrame(channel, element_bytes);
    }

    /// `BorrowFrame` 的类型化包装：`if (auto frame = ctx.Get<Sample>("raw")) ...`。
    ///
    /// **能校验的**：`T` 必须能零拷贝直读（编译期 static_assert）；`sizeof(T)` 必须
    /// 等于部署图为该通道声明的类型尺寸（运行期，借用时）；若严格模式下
    /// `PortAccess::type` 声明了类型，`layout_hash` 在 **Build 阶段** 已与通道的
    /// 线格式比对过。
    ///
    /// **不能校验的**：`T` 的字段布局本身。C++17 没有反射，`sizeof` 相同、字段换序的
    /// 类型（Sample / SampleSwapped）在运行期无法区分——要么在 `PortAccess::type`
    /// 里声明 TypeDesc 让 Build 拦住，要么接受这个风险。详见 docs/27-context.md §4.4。
    template <typename T>
    Frame<T> Get(const char* channel, const idl::TypeDesc* type = nullptr) {
        static_assert(idl::IsZeroCopySafe<T>(),
                      "Get<T>() 的 T 必须能零拷贝直读（trivially copyable + standard layout）");
        const uint64_t hash = type != nullptr ? type->layout_hash : 0;
        const uint32_t declared = type != nullptr ? type->size : 0;
        return Frame<T>(BorrowFrameChecked(channel, sizeof(T), hash, declared));
    }

    /// 心跳：透出 `Watchdog::Beat`，组件不需要自己保存 Watchdog 指针。
    ///
    /// 返回 false 表示没有配置看门狗（`ContextOptions::health_timeout_ns == 0`）
    /// 或本组件没有心跳槽位——这两种都是装配问题，不是"心跳丢了"。
    virtual bool ReportHealth() = 0;

    /// 具名计数器（`Counter::Add`）。返回的引用在 Context 生命周期内有效。
    ///
    /// 注册名**自动加 `"<组件名>."` 前缀**：组件 `sensor` 的 `Counter("frames")` 是
    /// `"sensor.frames"`，组件 `filter` 的同名计数器是 `"filter.frames"`，不会互相
    /// 覆盖。`name == nullptr` 按空名字处理（注册名就是前缀本身），不报错。
    ///
    /// 注册会往 `metrics::Registry` 的 map 里插节点：只在初始化阶段取一次并缓存引用，
    /// 不要每帧调用。
    virtual ::keel::Counter& Counter(const char* name) = 0;

    /// 具名 Gauge（当前值，可 Set 可 Add）。前缀规则与 Counter 相同。
    virtual ::keel::Gauge& Gauge(const char* name) = 0;

    /// 具名直方图（`Histogram::Record(ns)`）。前缀规则与 Counter 相同。
    virtual ::keel::Histogram& Histogram(const char* name) = 0;

    /// 执行器停止信号：`Context::BindStopFlag()` 绑定的标志为 true 时返回 true。
    /// 没有绑定标志时恒为 false。任意线程可读（atomic acquire）。
    virtual bool ShouldAbort() const = 0;

    /// 本进程的参数集（所有组件共享一份）。语义就是 ParamSet 本身：Get/Read/
    /// Begin/Commit/version 的行为与直接持有 ParamSet 完全一致，Context 不包装、
    /// 不改版本号。
    virtual ParamSet& Params() = 0;

    /// 单调时钟（纳秒）。与 pal::MonotonicNs() 同一时间轴，跨进程可直接相减。
    virtual uint64_t NowNs() const = 0;

    /// 部署图里的组件名。返回的指针在 Context 生命周期内稳定。
    virtual const char* ComponentName() const = 0;

    /// 最近一次 Publish/Subscribe 失败的诊断（成功访问后清空）。
    /// 返回引用，下一次访问前有效；包含可用通道列表。
    virtual const std::string& LastError() const = 0;

    /// Publish/Subscribe/Loan/BorrowFrame 因名字、方向或类型被拒绝的累计次数。
    /// 流控失败（Loan 的环满/忙、Borrow 的 kEmpty）不计入。
    virtual uint64_t AccessErrors() const = 0;
};

// ---------------------------------------------------------------- 上下文

/// `Context` 的可选能力。默认值（全 0）与补齐这些能力之前的 Build 行为逐位一致：
/// 不创建 Watchdog，不装配任何额外东西。
struct ContextOptions {
    /// 看门狗超时（纳秒）。0 = 不创建 Watchdog：`ReportHealth()` 恒返回 false。
    /// 大于 0 时 Context 为**本进程的每个组件**建一个心跳槽，槽位名就是组件名。
    uint64_t health_timeout_ns = 0;

    /// 连续多少个监控窗口超期升级为 kFatal（0 按 1；与 Watchdog 的语义一致）。
    uint32_t health_fatal_after = 3;

    /// 认证密钥环（**不拥有**，必须比 Context 活得久）。0 = 没有注入任何密钥。
    ///
    /// 部署图只声明 `ChannelSpec::auth`，密钥只从这里来（docs/62 §4 禁止密钥进
    /// 部署图）。声明了认证的通道在这里找不到 16 B 密钥时，Build 失败
    /// （`E_CONTEXT_AUTH_KEY_MISSING`）——**不会**降级成 `auth: none`。
    ///
    /// 典型来源（应用自己读，本库不读文件/环境变量）：
    ///   - 产线：0600 root 拥有的密钥文件，在降权之前读入；
    ///   - 开发机：`keys.SetHex("scan", std::getenv("KEEL_AUTH_KEY_SCAN"))`；
    ///   - 强模型：KMS/HSM 在 provisioning 时下发到 tmpfs。
    /// 威胁模型见 docs/72 §2。
    const AuthKeyring* auth_keys = nullptr;

    /// 非空时：发布端 Build 成功后 Register，订阅端打开失败则在租约内轮询 Find。
    /// 不拥有。空 = 不发现，订阅端立刻失败（与旧行为一致）。
    disc::Registry* discovery = nullptr;

    /// transport: udp 时，本进程只订阅的通道由本进程建段，转发线程负责写入。
    /// 默认关。同机共享内存路径不受影响。
    bool udp_ingress = false;
};

/// 从 GraphSpec 构建的上下文工厂：一次解析，组件按名字取，不再手写 ChannelOptions。
///
/// 一个进程一个 Context。Build 只装配 `process_name` 名下的组件：
///   - 这些组件的 outputs 在本进程建发布段（Publisher::Create）；
///   - 这些组件的 inputs 在本进程打开订阅（Subscriber::Open）。
/// 同一条通道的发布端可能属于另一个进程，因此**发布者进程必须先 Build**，
/// 否则订阅端在这里拿到 E_CONTEXT_SUBSCRIBER_OPEN（而不是跑到一半才发现）。
/// 同理，服务端组件所在的进程必须先 Build，否则客户端在这里拿到
/// E_CONTEXT_SERVICE_CLIENT_OPEN。
///
/// **GraphSpec 必须比 Context 活得久**：组件视图直接指向图里的 ComponentSpec，
/// Call 的绑定直接指向 ServiceSpec（都不复制）。这与 `deploy::Validate` 的
/// 值语义不冲突——Context 只保存指针，因为图在进程生命周期内是只读常量。
///
/// **Build 自带校验**：第一步无条件调用 `deploy::Validate`；调用方不需要先跑它，
/// 也不存在"只装配、不校验"的公共入口（构造函数私有，四个 Build 重载都走
/// `BuildImpl`）。装配段追加的检查只针对 Validate 看不到的事实（密钥、读者容量、
/// 段能否建/开、代码侧访问清单），不复制图规则。`context_test` 的
/// `TestValidateAndBuildNeverDiverge` 与 `TestManyRejectedWithoutPrevalidation`
/// 钉住这条契约。
class Context {
public:
    Context(Context&&) noexcept;
    Context& operator=(Context&&) noexcept;
    Context(const Context&) = delete;
    Context& operator=(const Context&) = delete;
    ~Context();

    /// 宽松模式：只校验部署图与装配能力。
    ///
    /// 图里的每个 error 都会让 Build 失败（与 deploy::Validate 同一套结果），
    /// 警告保留在 diagnostics() 里。代码侧的字面量拼写不在本重载的校验范围内：
    /// 需要"拼错的通道名在 Build 阶段失败"时用下面的 PortAccess 重载。
    static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name,
                                        std::string* error);

    /// 严格模式：额外校验代码侧的访问清单。
    ///
    /// `accesses` 可以是全进程共享的清单（别的进程的条目会被忽略，由那个进程
    /// 自己校验）。对本进程的每个组件，清单必须与 ComponentSpec 的 inputs/outputs
    /// **完全一致**：多一条、少一条、方向不对、通道名不在 channels 里都让 Build
    /// 失败。错误信息带可用通道名，能直接定位拼写。
    static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name,
                                        const std::vector<PortAccess>& accesses,
                                        std::string* error);

    /// 带可选能力的宽松 / 严格 Build（`ContextOptions` 见上）。
    static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name,
                                        const ContextOptions& options, std::string* error);

    static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name,
                                        const std::vector<PortAccess>& accesses,
                                        const ContextOptions& options, std::string* error);

    /// 取一个组件视图。组件不存在或不属于本进程时返回 nullptr。
    ComponentContext* For(const char* component_name);

    /// 取本进程建的服务端（按规范化服务名查）。三种情况返回 nullptr：
    /// 服务不存在、该服务的 `server` 组件不属于本进程、Context 已被 move 走。
    ///
    /// Context 只负责**建**服务端，不负责驱动：
    ///   - 应用在第一次 Poll 之前调用 `SetHandler()`（service.h 的约束）；
    ///   - 应用在自己的线程里周期性调用 `Poll()`（Context 不建线程）。
    ///
    /// 返回的指针在 Context 生命周期内稳定（服务端对象由 Context 通过
    /// `unique_ptr` 持有），即使 Context 被 move 也不失效。
    /// 调用方必须**先停止 Poll 线程、再销毁 Context**：服务端对象归 Context 所有，
    /// 析构之后这个指针就悬垂了。
    ServiceServer* service_server(const char* service);

    /// 本进程持有的发布端（组件输出，或 udp 入站代理）。没有则 nullptr。
    Publisher* publisher(const char* channel);

    /// 本进程持有的 Merger 跑一轮。没有汇聚时返回 0。
    size_t PollMergers();
    bool has_mergers() const;

    /// 本进程的参数集。所有 ComponentContext::Params() 返回同一个对象。
    ParamSet& Params();

    /// 绑定执行器的停止标志（不拥有；传 nullptr 解绑）。任意线程可读写。
    ///
    /// executor.h 的 `Executor` 自己没有停止标志：`Component::Step()` 只能通过返回
    /// false 停止整个执行器，外部线程无法让它提前退出。本轮**没有**改 executor.h
    /// （改它要动组件接口与 tests/examples/src 里 8 个使用点），而是约定：
    ///
    ///     std::atomic<bool> stop{false};
    ///     ctx->BindStopFlag(&stop);                       // 主线程/信号处理器
    ///     // 组件里：
    ///     bool MyComponent::Step() { if (ctx->ShouldAbort()) return false; ... }
    ///
    /// 于是"外部请求停止"与"执行器停止"就接上了，代价只有一行 Step 判断。
    /// `TestShouldAbortStopsExecutor` 用真的 `Executor::Run` 钉住这个约定。
    void BindStopFlag(std::atomic<bool>* flag);

    /// 与组件视图的 ShouldAbort() 同值（应用主循环也能查）。
    bool ShouldAbort() const;

    /// 本进程的指标注册表（Context 拥有，按进程一份）。
    /// 组件视图的 Counter()/Gauge() 都注册到这里；导出用 `metrics().ToJson()`。
    ::keel::Registry& metrics();

    /// 看门狗（未配置 `ContextOptions::health_timeout_ns` 时为 nullptr）。
    ///
    /// **调用方**负责周期性 `Check()`：Context 不建监控线程，也不替应用决定超期后
    /// 做什么（Watchdog 只上报状态）。槽位顺序与 Build 时本进程组件的顺序一致，
    /// 槽位名就是组件名。
    Watchdog* watchdog();

    const std::string& process_name() const;

    /// Build 成功时保留的诊断（只可能是警告，例如 W_CHANNEL_UNCONSUMED）。
    /// Build 失败时返回空向量；失败原因在 error 字符串里。
    const std::vector<deploy::Diagnostic>& diagnostics() const;

    /// 是否持有有效装配（被 move 走之后为 false）。
    bool valid() const { return impl_ != nullptr; }

private:
    struct Impl;

    static std::optional<Context> BuildImpl(const deploy::GraphSpec& spec, const char* process_name,
                                            const std::vector<PortAccess>* accesses,
                                            const ContextOptions& context_options,
                                            std::string* error);

    explicit Context(std::unique_ptr<Impl> impl);

    std::unique_ptr<Impl> impl_;
};

namespace context_detail {

inline std::string Join(const std::vector<std::string>& items) {
    if (items.empty()) {
        return "（无）";
    }
    std::string text;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            text += "、";
        }
        text += items[i];
    }
    return text;
}

inline std::vector<std::string> ChannelNames(const deploy::GraphSpec& spec) {
    std::vector<std::string> names;
    names.reserve(spec.channels.size());
    for (const deploy::ChannelSpec& channel : spec.channels) {
        if (std::find(names.begin(), names.end(), channel.name) == names.end()) {
            names.push_back(channel.name);
        }
    }
    return names;
}

inline std::vector<std::string> ComponentNames(const deploy::GraphSpec& spec) {
    std::vector<std::string> names;
    names.reserve(spec.components.size());
    for (const deploy::ComponentSpec& component : spec.components) {
        names.push_back(component.name);
    }
    return names;
}

inline std::vector<std::string> ServiceNames(const deploy::GraphSpec& spec) {
    std::vector<std::string> names;
    names.reserve(spec.services.size());
    for (const deploy::ServiceSpec& service : spec.services) {
        names.push_back(service.name);
    }
    return names;
}

inline deploy::Diagnostic Error(std::string code, std::string message) {
    return deploy::Diagnostic{deploy::Diagnostic::Level::kError, std::move(code),
                              std::move(message)};
}

/// 诊断列表里是否已有某个稳定错误码。
///
/// Build 用它实现"一条根因只报一条"：`deploy::Validate` 已经拒绝的图错误，
/// 装配层的契约守卫不再叠一条同义诊断（与 Validate 自己的去重口径一致）。
inline bool HasErrorCode(const std::vector<deploy::Diagnostic>& diagnostics, const char* code) {
    for (const deploy::Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code) {
            return true;
        }
    }
    return false;
}

/// `dp::LoanStatus` 的可读名字（`ctx.Loan()` 失败时写进 LastError）。
inline const char* LoanStatusName(dp::LoanStatus status) {
    switch (status) {
        case dp::LoanStatus::kOk:
            return "kOk";
        case dp::LoanStatus::kBusy:
            return "kBusy（已有一笔未提交的 loan）";
        case dp::LoanStatus::kPayloadTooLarge:
            return "kPayloadTooLarge（超过通道的 payload_bytes）";
        case dp::LoanStatus::kFull:
            return "kFull（kQueue 环满：槽位还被读者占着）";
        case dp::LoanStatus::kNotInitialized:
            return "kNotInitialized（通道未就绪）";
        case dp::LoanStatus::kStale:
            return "kStale（句柄已失效）";
        case dp::LoanStatus::kOwnerGone:
            return "kOwnerGone（发布端已销毁）";
        case dp::LoanStatus::kInvalidArgument:
            return "kInvalidArgument";
    }
    return "unknown";
}

/// `dp::ReadStatus` 的可读名字（`Get<T>()` 失败时写进 LastError）。
inline const char* ReadStatusName(dp::ReadStatus status) {
    switch (status) {
        case dp::ReadStatus::kOk:
            return "kOk";
        case dp::ReadStatus::kEmpty:
            return "kEmpty（没有新帧）";
        case dp::ReadStatus::kTooSmall:
            return "kTooSmall（调用方缓冲区太小）";
        case dp::ReadStatus::kTorn:
            return "kTorn（帧被写者覆盖，内容不完整）";
        case dp::ReadStatus::kCorrupt:
            // 槽位完整性校验（ring.h，docs/71）检出坏数据：与 kTorn（竞争覆盖）
            // 不同，这是"帧真的坏了"，调用方的缓冲区一个字节都没被写。
            return "kCorrupt（槽位 CRC 校验失败，数据已损坏）";
        case dp::ReadStatus::kPoisoned:
            return "kPoisoned（连续损坏后通道已锁存，后续帧不再交付）";
        case dp::ReadStatus::kNotInitialized:
            return "kNotInitialized（通道未就绪）";
    }
    return "unknown";
}

/// `keel::CallStatus`（service.h）的可读名字（底层失败时写进 LastError）。
inline const char* ServiceStatusName(CallStatus status) {
    switch (status) {
        case CallStatus::kOk:
            return "kOk";
        case CallStatus::kTimeout:
            return "kTimeout";
        case CallStatus::kInvalidArgument:
            return "kInvalidArgument";
        case CallStatus::kNotOpen:
            return "kNotOpen（客户端未 Open）";
        case CallStatus::kPublishFailed:
            return "kPublishFailed（请求通道不可用）";
        case CallStatus::kQueueFull:
            return "kQueueFull（请求环满）";
        case CallStatus::kTooSmall:
            return "kTooSmall（响应超过缓冲区）";
        case CallStatus::kNoServer:
            return "kNoServer（响应通道不可用）";
        case CallStatus::kServerError:
            return "kServerError（服务端报错）";
        case CallStatus::kTypeMismatch:
            return "kTypeMismatch（载荷线格式不符）";
        case CallStatus::kVersionMismatch:
            return "kVersionMismatch（协议版本不同）";
    }
    return "unknown";
}

/// `ContextCallResult::Status`（本层 9 个状态）的可读名字。
///
/// 与上面的 `ServiceStatusName(CallStatus)` **不是**同一套状态集合：那一套是
/// service.h 运行期的细粒度结果，这一套是"部署图绑定之后"的结果（见
/// `ContextCallResult` 的注释）。两套有多对同名的枚举值（kOk / kTimeout /
/// kQueueFull / kTooSmall / kServerError / kTypeMismatch / kVersionMismatch），
/// 但语义层次不同，所以按类型重载、分开取名——`runtime.h` 的组件探针拿到的是
/// 「绑定之后」的结果，必须走这一支，不能借用底层的名字。
inline const char* ServiceStatusName(ContextCallResult::Status status) {
    switch (status) {
        case ContextCallResult::Status::kOk:
            return "kOk";
        case ContextCallResult::Status::kTimeout:
            return "kTimeout（截止时间内没等到响应）";
        case ContextCallResult::Status::kQueueFull:
            return "kQueueFull（请求环一直满到截止时间）";
        case ContextCallResult::Status::kTooSmall:
            return "kTooSmall（请求/响应尺寸与部署图不符）";
        case ContextCallResult::Status::kServerError:
            return "kServerError（服务端明确报错）";
        case ContextCallResult::Status::kNotBound:
            return "kNotBound（没有可用的绑定）";
        case ContextCallResult::Status::kNotClient:
            return "kNotClient（本组件不在该服务的 clients 列表里）";
        case ContextCallResult::Status::kTypeMismatch:
            return "kTypeMismatch（线格式与对端 TypeId 不符）";
        case ContextCallResult::Status::kVersionMismatch:
            return "kVersionMismatch（协议版本不同）";
    }
    return "unknown";
}

inline std::string DescribeOptions(const ChannelOptions& options) {
    std::string text = "payload_bytes=" + std::to_string(options.payload_bytes) +
                       " depth=" + std::to_string(options.depth) +
                       " max_subscribers=" + std::to_string(options.max_subscribers) + " delivery=";
    text += options.delivery == Delivery::kQueue ? "kQueue" : "kLatest";
    if (options.auth != e2e::AuthMode::kNone) {
        text += " auth=";
        text += e2e::AuthModeName(options.auth);
        text += " slot_bytes=" + std::to_string(options.payload_bytes +
                                                keel::detail::AuthFrameOverhead(options.auth));
    }
    return text;
}

template <typename Pointer>
inline std::string PortNames(const std::map<std::string, Pointer>& ports) {
    std::vector<std::string> names;
    names.reserve(ports.size());
    for (const auto& entry : ports) {
        names.push_back(entry.first);
    }
    return Join(names);
}

/// Build 失败时的尾巴：把可用的名字全列出来，拼写错误不需要再去翻文件。
inline std::string AvailableSummary(const deploy::GraphSpec& spec) {
    std::string text;
    text += "可用通道：" + Join(ChannelNames(spec)) + "\n";
    text += "可用组件：" + Join(ComponentNames(spec)) + "\n";
    text += "可用服务：" + Join(ServiceNames(spec)) + "\n";
    text += "可用进程：" + Join(deploy::detail::ProcessNames(spec)) + "\n";
    return text;
}

}  // namespace context_detail

struct Context::Impl {
    /// 没有心跳槽位（没有配置 Watchdog）。
    static constexpr size_t kNoHealthSlot = static_cast<size_t>(-1);

    /// 一条输出通道的视图。
    struct OutputPort {
        Publisher* publisher = nullptr;
    };

    /// 一条输入通道的视图。
    struct InputPort {
        Subscriber* subscriber = nullptr;
        Delivery delivery = Delivery::kLatest;
        deploy::TypeId type;    // 部署图声明的线格式（未声明时为空）
        bool borrowed = false;  // 有一帧 Frame 尚未归还
    };

    /// 一个组件到一条服务的绑定。指针分别指向 Context 持有的 ServiceClient 与
    /// 调用方 GraphSpec 里的 ServiceSpec（生命周期与 View::spec 相同）。
    struct ServiceBinding {
        ServiceClient* client = nullptr;
        const deploy::ServiceSpec* spec = nullptr;
    };

    /// 单个组件的视图。输出/输入各一张"名字 -> 端口"表，查表即校验。
    struct View final : ComponentContext {
        Impl* owner = nullptr;
        const deploy::ComponentSpec* spec = nullptr;
        std::map<std::string, OutputPort> outputs;
        std::map<std::string, InputPort> inputs;
        /// 本组件可调用的服务：规范化服务名 -> 绑定。
        std::map<std::string, ServiceBinding> services;
        std::string metric_prefix;  // "<组件名>."，Counter/Gauge 的前缀
        size_t health_slot = kNoHealthSlot;
        std::string last_error;
        uint64_t access_errors = 0;

        View(Impl* owner_in, const deploy::ComponentSpec* spec_in)
            : owner(owner_in), spec(spec_in), metric_prefix(spec_in->name + ".") {}

        Publisher* publisher(const char* channel) override {
            OutputPort* port = FindOutput(channel, "Publish");
            return port == nullptr ? nullptr : port->publisher;
        }

        Subscriber* Subscribe(const char* channel) override {
            InputPort* port = FindInput(channel, "Subscribe");
            return port == nullptr ? nullptr : port->subscriber;
        }

        ContextCallResult Call(const char* service, const void* request, size_t request_bytes,
                               void* response, size_t response_capacity,
                               uint64_t timeout_ns) override {
            using Status = ContextCallResult::Status;
            if (service == nullptr) {
                Fail("Call(nullptr)：服务名不能为空；本组件可调用的服务：" + BoundServiceNames());
                return {Status::kNotBound, 0};
            }
            const std::string key = deploy::NormalizedShmName(service);
            const auto binding_it = services.find(key);
            if (binding_it == services.end()) {
                const auto declared = owner->all_services.find(key);
                if (declared == owner->all_services.end()) {
                    Fail("服务 \"" + std::string(service) + "\" 不在部署图里；本组件可调用：" +
                         BoundServiceNames() + "；部署图声明的服务：" + AllServiceNames() +
                         "。检查拼写，或把该服务加进 GraphSpec::services");
                    return {Status::kNotBound, 0};
                }
                Fail("组件 \"" + spec->name + "\" 不在服务 \"" + declared->second->name +
                     "\" 的 clients 里：部署图只允许 clients 中列出的组件调用该服务"
                     "（服务端组件也不例外）；该服务的 clients：" +
                     context_detail::Join(declared->second->clients));
                return {Status::kNotClient, 0};
            }

            ServiceClient& client = *binding_it->second.client;
            const deploy::ServiceSpec& declared = *binding_it->second.spec;

            // 1. 超时：显式 > Spec；两个都 0 就拒绝，绝不悄悄用默认值。
            const uint64_t effective_timeout = timeout_ns != 0 ? timeout_ns : declared.timeout_ns;
            if (effective_timeout == 0) {
                // 配置错误，不是访问权限问题：只写诊断，不计 AccessErrors。
                last_error =
                    "服务 \"" + declared.name +
                    "\" 的部署 timeout_ns=0，本次 Call 也没有显式给 timeout_ns：拒绝调用"
                    "（不会静默使用 100 ms 之类的默认值）。请在 ServiceSpec::timeout_ns 或 "
                    "Call 的 timeout_ns 参数里显式声明超时";
                return {Status::kNotBound, 0};
            }

            // 2. 尺寸契约：发请求之前就拒绝，服务端不会看到不合规的请求。
            if (request == nullptr && request_bytes != 0) {
                last_error =
                    "Call(\"" + declared.name +
                    "\") 的 request=nullptr 但 request_bytes=" + std::to_string(request_bytes) +
                    "：无效参数，请求未发出";
                return {Status::kTooSmall, 0};
            }
            if (request_bytes > declared.request_bytes) {
                last_error =
                    "Call(\"" + declared.name +
                    "\") 的 request_bytes=" + std::to_string(request_bytes) +
                    " 超过部署图声明的 request_bytes=" + std::to_string(declared.request_bytes) +
                    "：请求未发出";
                return {Status::kTooSmall, 0};
            }
            if (response == nullptr && response_capacity != 0) {
                last_error = "Call(\"" + declared.name +
                             "\") 的 response=nullptr 但 response_capacity=" +
                             std::to_string(response_capacity) + "：无效参数，请求未发出";
                return {Status::kTooSmall, 0};
            }
            if (response_capacity < declared.response_bytes) {
                last_error =
                    "Call(\"" + declared.name +
                    "\") 的 response_capacity=" + std::to_string(response_capacity) +
                    " 小于部署图声明的 response_bytes=" + std::to_string(declared.response_bytes) +
                    "：合法响应可能装不下，拒绝调用（请求未发出）。"
                    "缓冲区至少要与 Spec 声明的最大响应一样大";
                return {Status::kTooSmall, 0};
            }

            // 3. 交给 ServiceClient。状态映射见 docs/27-context.md §2.5。
            //    truncated_responses() 是 service.h 对"handler 返回超过 response_bytes"
            //    的计数：服务端会把它截断后按 kOk 发回，客户端只能靠这个计数器发现
            //    违约。部署层的 response_bytes 是硬承诺，违约要报 kServerError，
            //    不能把截断后的前缀冒充完整成功。
            const uint64_t truncated_before = client.truncated_responses();
            const ::keel::CallResult raw = client.CallEx(request, request_bytes, response,
                                                         response_capacity, effective_timeout);
            const bool server_truncated = client.truncated_responses() != truncated_before;
            switch (raw.status) {
                case CallStatus::kOk:
                    if (server_truncated) {
                        last_error =
                            "服务 \"" + declared.name +
                            "\" 的服务端 handler 返回超过部署图声明的 "
                            "response_bytes=" +
                            std::to_string(declared.response_bytes) + "：响应已被服务端截断到 " +
                            std::to_string(raw.bytes) +
                            " 字节（kServerError）。这是 handler 违约，不是调用方缓冲区太小";
                        return {Status::kServerError, raw.bytes};
                    }
                    last_error.clear();
                    return {Status::kOk, raw.bytes};
                case CallStatus::kTimeout:
                    last_error = "服务 \"" + declared.name + "\" 在 " +
                                 std::to_string(effective_timeout) +
                                 " ns 内没有响应：服务端可能没启动、没 Poll，或处理卡住";
                    return {Status::kTimeout, 0};
                case CallStatus::kQueueFull:
                    last_error = "服务 \"" + declared.name + "\" 的请求环一直满到截止时间（" +
                                 std::to_string(effective_timeout) +
                                 " ns）：服务端没有取走请求（没 Poll 或处理不过来）";
                    return {Status::kQueueFull, 0};
                case CallStatus::kTooSmall:
                    // 预检保证 response_capacity >= response_bytes，正常到不了这里；
                    // 真到了说明服务端用了另一套 ServiceOptions（布局与部署图不一致）。
                    last_error = "服务 \"" + declared.name + "\" 的响应长度 " +
                                 std::to_string(raw.bytes) +
                                 " 超过 response_capacity=" + std::to_string(response_capacity) +
                                 "：已按容量截断。按部署图 response_bytes=" +
                                 std::to_string(declared.response_bytes) +
                                 " 预检本不该发生——检查服务端是否用了另一套 ServiceOptions";
                    return {Status::kTooSmall, raw.bytes};
                case CallStatus::kServerError:
                    last_error = "服务 \"" + declared.name +
                                 "\" 报错：服务端没有 SetHandler、请求头非法、响应头不合法，"
                                 "或 handler 返回超过 response_bytes";
                    return {Status::kServerError, 0};
                case CallStatus::kTypeMismatch:
                    last_error =
                        "服务 \"" + declared.name + "\" 的载荷线格式不符：部署图声明的请求类型 \"" +
                        declared.request_type.name +
                        "\"（size=" + std::to_string(declared.request_type.size) +
                        "）、响应类型 \"" + declared.response_type.name +
                        "\"（size=" + std::to_string(declared.response_type.size) +
                        "），对端头部里的 type_hash 与之不同。两个 32 B 的结构体换序只有这条路径"
                        "能发现；两端必须由同一份 GraphSpec 的 ServiceSpec 推导"
                        "（加载期的 E_SERVICE_TYPE_MISMATCH 本应提前拦住）";
                    return {Status::kTypeMismatch, 0};
                case CallStatus::kVersionMismatch:
                    last_error =
                        "服务 \"" + declared.name +
                        "\" 的对端协议版本不同：service.h 的线格式已从 v1 升到 v2（请求/响应头"
                        "最后 8 字节从 sent_ns 改成 type_hash）。对端多半是旧版二进制，或运行着"
                        "上一轮没退干净的进程；v1/v2 不能混跑";
                    return {Status::kVersionMismatch, 0};
                case CallStatus::kInvalidArgument:
                    // 上面的预检已经覆盖了 CallEx 的全部参数非法条件，理论不可达。
                    last_error = "服务 \"" + declared.name +
                                 "\" 的底层 CallEx 拒绝了参数（kInvalidArgument）："
                                 "Context 预检与 service.h 的口径不一致";
                    return {Status::kTooSmall, 0};
                case CallStatus::kNotOpen:
                case CallStatus::kPublishFailed:
                case CallStatus::kNoServer:
                    break;  // 绑定已失效：归入 kNotBound
            }
            last_error = "服务 \"" + declared.name + "\" 的底层客户端不可用（" +
                         context_detail::ServiceStatusName(raw.status) +
                         "）：绑定已失效（客户端未 Open / 通道被销毁）";
            return {Status::kNotBound, 0};
        }

        std::optional<ChannelLoan> Loan(const char* channel) override {
            OutputPort* port = FindOutput(channel, "Loan");
            if (port == nullptr) {
                return std::nullopt;
            }
            Publisher& publisher = *port->publisher;
            Publisher::Loan raw;
            const dp::LoanStatus status = publisher.LoanSlotEx(publisher.payload_bytes(), &raw);
            if (status != dp::LoanStatus::kOk) {
                // 流控失败不是访问错误：不动 access_errors，退避重试是正常用法。
                last_error = "通道 \"" + std::string(channel) + "\" 的 Loan 失败：" +
                             context_detail::LoanStatusName(status) +
                             "。kQueue 通道环满时退避重试；kBusy 说明上一笔 loan 还没 "
                             "Commit/Discard";
                return std::nullopt;
            }
            last_error.clear();
            return ChannelLoan(&publisher, std::move(raw));
        }

        BorrowedFrame BorrowFrame(const char* channel, size_t element_bytes) override {
            return BorrowFrameChecked(channel, element_bytes, 0, 0);
        }

        BorrowedFrame BorrowFrameChecked(const char* channel, size_t element_bytes,
                                         uint64_t layout_hash, uint32_t declared_size) override {
            InputPort* port = FindInput(channel, "Get");
            if (port == nullptr) {
                return BorrowedFrame{};
            }
            const std::string name(channel);
            if (!port->type.valid()) {
                Fail("通道 \"" + name +
                     "\" 没有声明线格式（ChannelSpec::type）：Get<T>() 无法校验 sizeof(T)。"
                     "请用 SetChannelType 建图，或改用 Subscribe()->Read() 拷出");
                return BorrowedFrame{};
            }
            if (element_bytes != port->type.size) {
                Fail("Get<T>() 的 sizeof(T)=" + std::to_string(element_bytes) + " 与通道 \"" +
                     name + "\" 声明的类型 \"" + port->type.name +
                     "\" 的 size=" + std::to_string(port->type.size) +
                     " 不一致；同尺寸不同布局只能靠 PortAccess::type 在 Build 阶段拦住");
                return BorrowedFrame{};
            }
            if (declared_size != 0 && declared_size != element_bytes) {
                Fail("Get<T>() 传入的 TypeDesc::size=" + std::to_string(declared_size) +
                     " 与 sizeof(T)=" + std::to_string(element_bytes) + " 不一致");
                return BorrowedFrame{};
            }
            if (layout_hash != 0 && layout_hash != port->type.layout_hash) {
                Fail("Get<T>() 的 layout_hash 与通道 \"" + name + "\" 声明的类型 \"" +
                     port->type.name + "\" 不一致：同尺寸不同字段布局被拒绝");
                return BorrowedFrame{};
            }
            if (port->delivery != Delivery::kQueue && port->delivery != Delivery::kDropOldest &&
                port->delivery != Delivery::kLatest) {
                Fail("通道 \"" + name + "\" 的投递语义不支持零拷贝借用");
                return BorrowedFrame{};
            }
            if (port->borrowed) {
                Fail("通道 \"" + name +
                     "\" 上一帧还没归还：同一个订阅者同时只能有一个 Frame（先让上一个 "
                     "Frame 离开作用域）");
                return BorrowedFrame{};
            }

            const uint64_t deadline_before = port->subscriber->deadline_misses();
            const uint64_t chain_before = port->subscriber->chain_deadline_misses();
            const void* data = nullptr;
            size_t bytes = 0;
            uint64_t seq = 0;
            const dp::ReadStatus status = port->subscriber->Borrow(&data, &bytes, &seq);
            if (status == dp::ReadStatus::kEmpty) {
                last_error.clear();  // 没有新帧不是错误
                return BorrowedFrame{};
            }
            if (status != dp::ReadStatus::kOk) {
                last_error = "通道 \"" + name + "\" 的 Borrow 返回 " +
                             context_detail::ReadStatusName(status) +
                             "：这一帧被写者覆盖或订阅者没打开";
                return BorrowedFrame{};
            }
            const bool sized =
                port->subscriber->header_enabled() ? bytes <= element_bytes : bytes == element_bytes;
            if (!sized) {
                port->subscriber->Release();  // 还回去再报错，不留悬挂占用
                Fail("通道 \"" + name + "\" 的槽位大小 " + std::to_string(bytes) +
                     " 与 sizeof(T)=" + std::to_string(element_bytes) +
                     " 不一致（段头布局与部署图不符）");
                return BorrowedFrame{};
            }
            if (port->subscriber->deadline_misses() != deadline_before ||
                port->subscriber->chain_deadline_misses() != chain_before) {
                (void)Counter("deadline_misses").Add(1);
                (void)ReportHealth();
            }
            port->borrowed = true;
            last_error.clear();
            return BorrowedFrame{data, bytes, seq, port->subscriber, &port->borrowed};
        }

        bool ReportHealth() override {
            if (owner->watchdog == nullptr || health_slot == kNoHealthSlot) {
                return false;
            }
            return owner->watchdog->Beat(health_slot);
        }

        ::keel::Counter& Counter(const char* name) override {
            return owner->registry.Counter(metric_prefix + (name != nullptr ? name : ""));
        }

        ::keel::Gauge& Gauge(const char* name) override {
            return owner->registry.Gauge(metric_prefix + (name != nullptr ? name : ""));
        }

        ::keel::Histogram& Histogram(const char* name) override {
            return owner->registry.Histogram(metric_prefix + (name != nullptr ? name : ""));
        }

        bool ShouldAbort() const override {
            return owner->stop_flag != nullptr && owner->stop_flag->load(std::memory_order_acquire);
        }

        ParamSet& Params() override { return owner->params; }

        uint64_t NowNs() const override { return pal::MonotonicNs(); }

        const char* ComponentName() const override { return spec->name.c_str(); }

        const std::string& LastError() const override { return last_error; }

        uint64_t AccessErrors() const override { return access_errors; }

        /// 本组件实际拿到绑定的服务（诊断用）。
        std::string BoundServiceNames() const {
            std::vector<std::string> names;
            names.reserve(services.size());
            for (const auto& entry : services) {
                const auto declared = owner->all_services.find(entry.first);
                names.push_back(declared == owner->all_services.end() ? entry.first
                                                                      : declared->second->name);
            }
            return context_detail::Join(names);
        }

        /// 部署图声明的全部服务（诊断用）。
        std::string AllServiceNames() const {
            std::vector<std::string> names;
            names.reserve(owner->all_services.size());
            for (const auto& entry : owner->all_services) {
                names.push_back(entry.second->name);
            }
            return context_detail::Join(names);
        }

        /// 名字查表。未命中时写 LastError 并计入 AccessErrors。
        OutputPort* FindOutput(const char* channel, const char* operation) {
            if (channel == nullptr) {
                Fail(std::string(operation) + "(nullptr)");
                return nullptr;
            }
            const auto found = outputs.find(channel);
            if (found == outputs.end()) {
                Fail("组件 \"" + spec->name + "\" 没有名为 \"" + channel +
                     "\" 的输出通道；可用输出通道：" + context_detail::PortNames(outputs) +
                     "。检查拼写，或把该通道加进部署图里这个组件的 outputs");
                return nullptr;
            }
            last_error.clear();
            return &found->second;
        }

        InputPort* FindInput(const char* channel, const char* operation) {
            if (channel == nullptr) {
                Fail(std::string(operation) + "(nullptr)");
                return nullptr;
            }
            const auto found = inputs.find(channel);
            if (found == inputs.end()) {
                Fail("组件 \"" + spec->name + "\" 没有名为 \"" + channel +
                     "\" 的输入通道；可用输入通道：" + context_detail::PortNames(inputs) +
                     "。检查拼写，或把该通道加进部署图里这个组件的 inputs");
                return nullptr;
            }
            last_error.clear();
            return &found->second;
        }

        void Fail(std::string message) {
            last_error = std::move(message);
            ++access_errors;
        }
    };

    explicit Impl(std::string process) : process_name(std::move(process)), params(process_name) {}

    std::string process_name;
    ParamSet params;
    /// 本进程的指标注册表（Counter/Gauge 都落在这里）。
    Registry registry;
    /// 可选看门狗：ContextOptions::health_timeout_ns == 0 时为空。
    std::unique_ptr<Watchdog> watchdog;
    /// 执行器停止标志（不拥有；BindStopFlag 绑定）。
    std::atomic<bool>* stop_flag = nullptr;
    std::vector<deploy::Diagnostic> diagnostics;
    // 发布端：一条通道一个（数据面单写者）。
    std::map<std::string, std::unique_ptr<Publisher>> publishers;
    // 订阅端：**每个组件、每条输入通道一个**。不能按通道共享：每个 Subscriber
    // 持有独立的读者游标与读者槽位，两个组件共用一个订阅者会互相偷帧。
    std::vector<std::unique_ptr<Subscriber>> subscribers;
    // 服务端：只包含"server 组件属于本进程"的服务。规范化服务名 -> 服务端。
    std::map<std::string, std::unique_ptr<ServiceServer>> service_servers;
    std::vector<Merger> mergers;
    // 客户端：**每个组件、每条服务一个**。ServiceClient::Open 抢一个槽位，两个组件
    // 共享一个实例会互相偷响应（ServiceClient 非线程安全）；槽位语义也要求一组件一个。
    std::map<std::string, std::map<std::string, std::unique_ptr<ServiceClient>>> service_clients;
    // 部署图声明的全部服务（规范化名 -> 声明）。用于把"服务不存在"（kNotBound）与
    // "存在但本组件不在 clients"（kNotClient）分开；指向调用方的 GraphSpec。
    std::map<std::string, const deploy::ServiceSpec*> all_services;
    std::vector<std::unique_ptr<View>> views;
    std::map<std::string, View*> view_by_name;
};

inline Context::Context(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}

inline Context::Context(Context&&) noexcept = default;
inline Context& Context::operator=(Context&&) noexcept = default;
inline Context::~Context() = default;

inline std::optional<Context> Context::Build(const deploy::GraphSpec& spec,
                                             const char* process_name, std::string* error) {
    return BuildImpl(spec, process_name, nullptr, ContextOptions{}, error);
}

inline std::optional<Context> Context::Build(const deploy::GraphSpec& spec,
                                             const char* process_name,
                                             const std::vector<PortAccess>& accesses,
                                             std::string* error) {
    return BuildImpl(spec, process_name, &accesses, ContextOptions{}, error);
}

inline std::optional<Context> Context::Build(const deploy::GraphSpec& spec,
                                             const char* process_name,
                                             const ContextOptions& options, std::string* error) {
    return BuildImpl(spec, process_name, nullptr, options, error);
}

inline std::optional<Context> Context::Build(const deploy::GraphSpec& spec,
                                             const char* process_name,
                                             const std::vector<PortAccess>& accesses,
                                             const ContextOptions& options, std::string* error) {
    return BuildImpl(spec, process_name, &accesses, options, error);
}

inline ComponentContext* Context::For(const char* component_name) {
    if (impl_ == nullptr || component_name == nullptr) {
        return nullptr;
    }
    const auto found = impl_->view_by_name.find(component_name);
    return found == impl_->view_by_name.end() ? nullptr : found->second;
}

inline ServiceServer* Context::service_server(const char* service) {
    if (impl_ == nullptr || service == nullptr) {
        return nullptr;
    }
    const auto found = impl_->service_servers.find(deploy::NormalizedShmName(service));
    return found == impl_->service_servers.end() ? nullptr : found->second.get();
}

inline Publisher* Context::publisher(const char* channel) {
    if (impl_ == nullptr || channel == nullptr) {
        return nullptr;
    }
    const auto found = impl_->publishers.find(channel);
    return found == impl_->publishers.end() ? nullptr : found->second.get();
}

inline size_t Context::PollMergers() {
    if (impl_ == nullptr) {
        return 0;
    }
    size_t merged = 0;
    for (Merger& merger : impl_->mergers) {
        merged += merger.Poll();
    }
    return merged;
}

inline bool Context::has_mergers() const {
    return impl_ != nullptr && !impl_->mergers.empty();
}

inline ParamSet& Context::Params() {
    return impl_->params;
}

inline void Context::BindStopFlag(std::atomic<bool>* flag) {
    if (impl_ != nullptr) {
        impl_->stop_flag = flag;
    }
}

inline bool Context::ShouldAbort() const {
    return impl_ != nullptr && impl_->stop_flag != nullptr &&
           impl_->stop_flag->load(std::memory_order_acquire);
}

inline ::keel::Registry& Context::metrics() {
    // 被 move 走的 Context 没有 impl_：给一个进程内唯一的空表兜底，
    // 不返回悬垂引用（与 diagnostics() 的兜底同一套路）。
    static Registry kUnbound;
    return impl_ != nullptr ? impl_->registry : kUnbound;
}

inline Watchdog* Context::watchdog() {
    return impl_ != nullptr ? impl_->watchdog.get() : nullptr;
}

inline const std::string& Context::process_name() const {
    static const std::string kEmpty;
    return impl_ != nullptr ? impl_->process_name : kEmpty;
}

inline const std::vector<deploy::Diagnostic>& Context::diagnostics() const {
    static const std::vector<deploy::Diagnostic> kEmpty;
    return impl_ != nullptr ? impl_->diagnostics : kEmpty;
}

inline std::optional<Context> Context::BuildImpl(const deploy::GraphSpec& spec,
                                                 const char* process_name,
                                                 const std::vector<PortAccess>* accesses,
                                                 const ContextOptions& context_options,
                                                 std::string* error) {
    if (error != nullptr) {
        error->clear();
    }
    if (process_name == nullptr || process_name[0] == '\0') {
        if (error != nullptr) {
            *error = "Context::Build: process_name 不能为空";
        }
        return std::nullopt;
    }
    const std::string process(process_name);

    // ---- 1. 图校验：与 keel analyze / CI 用同一套规则，绝不另写一份 -------------
    std::vector<deploy::Diagnostic> diagnostics = deploy::Validate(spec);
    std::vector<std::string> processes = deploy::detail::ProcessNames(spec);
    if (std::find(processes.begin(), processes.end(), process) == processes.end()) {
        diagnostics.push_back(context_detail::Error(
            "E_CONTEXT_UNKNOWN_PROCESS",
            "进程 \"" + process + "\" 不在部署图中；可用进程：" + context_detail::Join(processes)));
    }

    // 通道索引取首次声明（重名已由 E_DUPLICATE_CHANNEL 拒绝）。
    std::map<std::string, size_t> channel_index;
    for (size_t i = 0; i < spec.channels.size(); ++i) {
        channel_index.emplace(spec.channels[i].name, i);
    }

    std::vector<size_t> process_components;
    for (size_t i = 0; i < spec.components.size(); ++i) {
        if (spec.components[i].process == process) {
            process_components.push_back(i);
        }
    }
    // 组件名 -> 下标（取首次声明）。重名由 E_DUPLICATE_COMPONENT 拒绝，Build 在
    // 下面服务装配之前已经返回；这里只需要一个稳定查找表。
    const std::map<std::string, size_t> component_index = deploy::detail::ComponentIndex(spec);

    // 全局发布者/订阅者（按组件去重）。只用于装配能力检查，不替代 Validate。
    std::map<std::string, std::vector<size_t>> publishers;
    std::map<std::string, std::vector<size_t>> consumers;
    for (size_t ci = 0; ci < spec.components.size(); ++ci) {
        const deploy::ComponentSpec& component = spec.components[ci];
        std::set<std::string> seen_outputs;
        for (const std::string& name : component.outputs) {
            if (channel_index.find(name) == channel_index.end() ||
                !seen_outputs.insert(name).second) {
                continue;
            }
            publishers[name].push_back(ci);
        }
        std::set<std::string> seen_inputs;
        for (const std::string& name : component.inputs) {
            if (channel_index.find(name) == channel_index.end() ||
                !seen_inputs.insert(name).second) {
                continue;
            }
            consumers[name].push_back(ci);
        }
    }

    // ---- 2. 装配能力：Validate 管不到的"能不能真的建出来" ---------------------
    for (size_t i = 0; i < spec.channels.size(); ++i) {
        const deploy::ChannelSpec& channel = spec.channels[i];
        const auto primary = channel_index.find(channel.name);
        if (primary == channel_index.end() || primary->second != i) {
            continue;
        }

        // `many=true` 的唯一判据在 `deploy::Validate`（E_MANY_UNSUPPORTED）：Build
        // 的第一步就是它，正常路径到这里时 diagnostics 里已经有那条 error。这里不
        // 重写规则，只做**契约守卫**——若哪天 Validate 的 many 规则被删掉/回归，
        // 装配层也不能把"声明了不存在能力"的图悄悄装出来。已经有
        // E_MANY_UNSUPPORTED 时不叠加第二条。
        if (channel.many && !context_detail::HasErrorCode(diagnostics, "E_MANY_UNSUPPORTED")) {
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_MANY_UNSUPPORTED",
                "通道 \"" + channel.name +
                    "\" 声明了 many=true，但多发布者未实现：数据面是单写者环（一个环只有"
                    "一个写者），Context 无法装配。请拆成多条通道 + 显式汇聚组件"
                    "（merger.h 的 Merger）；many 字段只能写 false"));
        }

        // 数据面是单写者环（docs/15 §3）。Validate 已在部署层用 E_MULTI_PUBLISHER /
        // E_MANY_UNSUPPORTED 拦过，Build 又无条件调用 Validate，所以这里正常路径
        // 不会触发。保留它是装配层的最后一道防线——硬装配两个 Publisher 写同一个
        // 段时，先建的那个赢、后建的 Create 失败，且写者之间没有任何互斥。错误
        // 文案与部署层一致（拆通道 + 显式汇聚组件）。
        const auto pub = publishers.find(channel.name);
        if (pub != publishers.end() && pub->second.size() > 1 &&
            !context_detail::HasErrorCode(diagnostics, "E_MULTI_PUBLISHER") &&
            !context_detail::HasErrorCode(diagnostics, "E_MANY_UNSUPPORTED")) {
            std::vector<std::string> names;
            for (size_t ci : pub->second) {
                names.push_back(spec.components[ci].name);
            }
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_MULTI_WRITER",
                "通道 \"" + channel.name + "\" 有 " + std::to_string(names.size()) + " 个发布者（" +
                    context_detail::Join(names) +
                    "）；数据面是单写者环，Context 无法装配多发布者。请拆成多条通道"));
        }

        // 读者槽位是按 subscribers 预分配的（内存池核算也用同一个数）。图上实际
        // 订阅组件多于这个数时，订阅端会在 AttachReader 处失败——在 Build 就说清楚。
        const auto con = consumers.find(channel.name);
        const size_t consumer_count = con == consumers.end() ? 0 : con->second.size();
        const size_t capacity = deploy::EffectiveReaders(channel);
        if (consumer_count > capacity &&
            !context_detail::HasErrorCode(diagnostics, "E_SUBSCRIBER_CAPACITY")) {
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_SUBSCRIBER_CAPACITY",
                "通道 \"" + channel.name + "\" 有 " + std::to_string(consumer_count) +
                    " 个订阅组件，但 subscribers=" + std::to_string(channel.subscribers) +
                    "（有效读者上限 " + std::to_string(capacity) +
                    "）；订阅端会因没有读者槽位而打开失败。subscribers 同时是内存池"
                    "核算口径，必须覆盖图上全部订阅者"));
        }

        // 帧认证：图里声明了 auth，装配层就必须给出 16 B 密钥。缺密钥是**启动
        // 失败**，不是"悄悄不认证"——后者会让一张以为开了认证的图跑在 F04 的
        // 敞口上（docs/52）。部署图永远不含密钥本身（docs/62 §4）。
        if (deploy::IsValidAuthMode(channel.auth) && channel.auth != deploy::AuthMode::kNone) {
            size_t key_size = 0;
            const std::byte* key = context_options.auth_keys == nullptr
                                       ? nullptr
                                       : context_options.auth_keys->Find(channel.name, &key_size);
            if (key == nullptr || key_size < e2e::kAuthKeySize) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_AUTH_KEY_MISSING",
                    "通道 \"" + channel.name + "\" 声明了 auth=" +
                        deploy::AuthModeName(channel.auth) + "，但装配层没有为它注入 16 B 密钥" +
                        (context_options.auth_keys == nullptr
                             ? "（没有提供 ContextOptions::auth_keys）"
                             : "（AuthKeyring 里没有这条通道；已注入的通道：" +
                                   context_options.auth_keys->Describe() + "）") +
                        "。密钥不进部署图（docs/62 §4），请在进程启动时从密钥文件/"
                        "环境变量/KMS 读到后放进 AuthKeyring；**不会**降级成 auth=none"));
            }
        }
        if (channel.encrypt) {
            size_t key_size = 0;
            const std::byte* key = context_options.auth_keys == nullptr
                                       ? nullptr
                                       : context_options.auth_keys->Find(channel.name, &key_size);
            if (key == nullptr || key_size < 16) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_ENCRYPT_KEY_MISSING",
                    "通道 \"" + channel.name +
                        "\" 声明了 encrypt: aead，但装配层没有注入 16 B 密钥。密钥不进 YAML"));
            }
        }
    }

    // ---- 3. 代码侧访问清单（严格模式） ----------------------------------------
    if (accesses != nullptr) {
        // (component, channel, direction) 去重；direction 1 = output, 0 = input。
        std::set<std::tuple<std::string, std::string, int>> seen;
        for (const PortAccess& access : *accesses) {
            const deploy::ComponentSpec* component = nullptr;
            for (const deploy::ComponentSpec& candidate : spec.components) {
                if (candidate.name == access.component) {
                    component = &candidate;
                    break;
                }
            }
            if (component == nullptr) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_UNKNOWN_COMPONENT",
                    "访问清单引用了不存在的组件 \"" + access.component + "\"；可用组件：" +
                        context_detail::Join(context_detail::ComponentNames(spec))));
                continue;
            }
            // 全进程共享的清单：别的进程的条目由那个进程的 Build 校验。
            if (component->process != process) {
                continue;
            }

            if (channel_index.find(access.channel) == channel_index.end()) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_UNKNOWN_CHANNEL",
                    "组件 \"" + component->name + "\" 的访问清单引用了未声明的通道 \"" +
                        access.channel + "\"；可用通道：" +
                        context_detail::Join(context_detail::ChannelNames(spec))));
                continue;
            }

            const bool want_output = access.direction == PortDirection::kOutput;
            const std::vector<std::string>& ports =
                want_output ? component->outputs : component->inputs;
            if (std::find(ports.begin(), ports.end(), access.channel) == ports.end()) {
                const std::vector<std::string>& opposite =
                    want_output ? component->inputs : component->outputs;
                const bool listed_opposite =
                    std::find(opposite.begin(), opposite.end(), access.channel) != opposite.end();
                std::string why =
                    listed_opposite
                        ? "部署图把它列为该组件的" +
                              std::string(PortDirectionName(want_output ? PortDirection::kInput
                                                                        : PortDirection::kOutput)) +
                              "通道"
                        : "部署图没有为它声明这个方向的端口";
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_PORT_DIRECTION",
                    "组件 \"" + component->name + "\" 的访问清单把通道 \"" + access.channel +
                        "\" 声明为" + PortDirectionName(access.direction) + "，但" + why));
            }

            const int direction = want_output ? 1 : 0;
            if (!seen.insert(std::make_tuple(access.component, access.channel, direction)).second) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_DUPLICATE_ACCESS",
                    "组件 \"" + component->name + "\" 重复声明了通道 \"" + access.channel +
                        "\" 的" + PortDirectionName(access.direction) + "访问"));
            }

            // 代码侧声明的线格式（可选）：与通道声明比一次。这是"用 TypeDesc 校验"的
            // 唯一位置——C++17 没有反射，运行期只能比 sizeof，layout_hash 必须在这里比。
            if (access.type != nullptr) {
                const deploy::ChannelSpec& channel =
                    spec.channels[channel_index.at(access.channel)];
                std::string idl_error;
                if (!idl::Validate(*access.type, &idl_error)) {
                    diagnostics.push_back(context_detail::Error(
                        "E_CONTEXT_TYPE_INVALID",
                        "组件 \"" + component->name + "\" 为通道 \"" + access.channel +
                            "\" 声明的 TypeDesc 自身非法（" + idl_error +
                            "）：layout_hash 过期或字段表不自洽，先修描述再谈比对"));
                } else if (channel.type.empty()) {
                    diagnostics.push_back(context_detail::Error(
                        "E_CONTEXT_TYPE_UNDECLARED",
                        "组件 \"" + component->name + "\" 的访问清单为通道 \"" + access.channel +
                            "\" 声明了类型 \"" + access.type->name +
                            "\"，但部署图没有为这条通道声明线格式（ChannelSpec::type）："
                            "没有可比对的对象。要么去掉 PortAccess::type，要么用 "
                            "SetChannelType 建图"));
                } else if (channel.type.layout_hash != access.type->layout_hash ||
                           channel.type.size != access.type->size) {
                    diagnostics.push_back(context_detail::Error(
                        "E_CONTEXT_TYPE_MISMATCH",
                        "组件 \"" + component->name + "\" 为通道 \"" + access.channel +
                            "\" 声明的类型 \"" + access.type->name +
                            "\"（layout_hash=" + idl::detail::Hex64(access.type->layout_hash) +
                            "，size=" + std::to_string(access.type->size) +
                            "）与部署图声明的线格式 \"" + channel.type.name +
                            "\"（layout_hash=" + idl::detail::Hex64(channel.type.layout_hash) +
                            "，size=" + std::to_string(channel.type.size) +
                            "）不一致；同尺寸不同布局（字段换序）也会在这里被拒绝"));
                }
            }
        }

        // 完整性：图里该进程组件的每个端口都必须在清单里出现。少一条就意味着
        // "代码里的某个字符串"没进入 Build 的视野，严格模式也就不严格了。
        for (size_t ci : process_components) {
            const deploy::ComponentSpec& component = spec.components[ci];
            const auto require = [&](const std::vector<std::string>& ports,
                                     PortDirection direction) {
                std::set<std::string> distinct;
                for (const std::string& name : ports) {
                    if (!distinct.insert(name).second) {
                        continue;
                    }
                    const int encoded = direction == PortDirection::kOutput ? 1 : 0;
                    if (seen.find(std::make_tuple(component.name, name, encoded)) == seen.end()) {
                        diagnostics.push_back(context_detail::Error(
                            "E_CONTEXT_MISSING_ACCESS",
                            "组件 \"" + component.name + "\" 的" + PortDirectionName(direction) +
                                "通道 \"" + name +
                                "\" 没有出现在访问清单里；严格 Build 无法校验代码里"
                                "未登记的名字"));
                    }
                }
            };
            require(component.inputs, PortDirection::kInput);
            require(component.outputs, PortDirection::kOutput);
        }
    }

    if (deploy::HasError(diagnostics)) {
        if (error != nullptr) {
            *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
        }
        return std::nullopt;
    }

    // ---- 4. 建段：先把本进程要发布的全建好，再打开本进程要订阅的 --------------
    std::set<std::string> needed_outputs;
    for (size_t ci : process_components) {
        const deploy::ComponentSpec& component = spec.components[ci];
        for (const std::string& name : component.outputs) {
            needed_outputs.insert(name);
        }
    }

    auto impl = std::make_unique<Impl>(process);
    impl->diagnostics = diagnostics;

    // 可选看门狗：为本进程每个组件建一个心跳槽，槽位名就是组件名。没有配置
    // （health_timeout_ns == 0）时不创建任何对象，ReportHealth() 恒返回 false。
    if (context_options.health_timeout_ns != 0) {
        std::vector<std::string> names;
        names.reserve(process_components.size());
        for (size_t ci : process_components) {
            names.push_back(spec.components[ci].name);
        }
        impl->watchdog = std::make_unique<Watchdog>(names, context_options.health_timeout_ns,
                                                    context_options.health_fatal_after);
    }

    for (size_t i = 0; i < spec.channels.size(); ++i) {
        const deploy::ChannelSpec& channel = spec.channels[i];
        const auto primary = channel_index.find(channel.name);
        if (primary == channel_index.end() || primary->second != i) {
            continue;
        }
        if (needed_outputs.find(channel.name) == needed_outputs.end()) {
            continue;
        }

        const ChannelOptions options = ChannelOptionsFromGraph(
            spec, channel, context_options.auth_keys, spec.chain_deadline_ns,
            spec.time_base == "tai" ? 2u : 0u);
        std::string reason;
        auto publisher = Publisher::Create(options, RecoveryPolicy::kReclaimDeadWriter, &reason);
        if (!publisher.has_value()) {
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_PUBLISHER_CREATE",
                "创建通道 \"" + channel.name + "\" 的发布端失败（" +
                    context_detail::DescribeOptions(options) +
                    "）：同名段已存在（上一轮进程未退出？）或系统资源不足。发布端独占建段，"
                    "同一个通道不能有两个 Create" +
                    (reason.empty() ? std::string() : "。具体原因：" + reason)));
            if (error != nullptr) {
                *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
            }
            return std::nullopt;
        }
        impl->publishers.emplace(channel.name, std::make_unique<Publisher>(std::move(*publisher)));
        if (context_options.discovery != nullptr) {
            context_options.discovery->Register(disc::FromOptions(options));
        }
    }

    if (context_options.udp_ingress) {
        std::set<std::string> needed_inputs;
        for (size_t ci : process_components) {
            for (const std::string& name : spec.components[ci].inputs) {
                needed_inputs.insert(name);
            }
        }
        for (const std::string& name : needed_inputs) {
            if (needed_outputs.count(name) != 0 || impl->publishers.count(name) != 0) {
                continue;
            }
            const auto channel_it = channel_index.find(name);
            if (channel_it == channel_index.end()) {
                continue;
            }
            const ChannelOptions options =
                ChannelOptionsFromGraph(spec, spec.channels[channel_it->second],
                                        context_options.auth_keys, spec.chain_deadline_ns,
                                        spec.time_base == "tai" ? 2u : 0u);
            std::string reason;
            auto publisher = Publisher::Create(options, RecoveryPolicy::kReclaimDeadWriter, &reason);
            if (!publisher.has_value()) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_PUBLISHER_CREATE",
                    "UDP 入站通道 \"" + name + "\" 建段失败" +
                        (reason.empty() ? std::string() : "：" + reason)));
                if (error != nullptr) {
                    *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
                }
                return std::nullopt;
            }
            impl->publishers.emplace(name, std::make_unique<Publisher>(std::move(*publisher)));
        }
    }

    // ---- 4.4 merge_from：本进程拥有的汇聚输出由 Merger 建段 --------------------
    for (const deploy::ChannelSpec& channel : spec.channels) {
        if (channel.merge_from.empty()) {
            continue;
        }
        if (MergeOwnerProcess(spec, channel) != process) {
            continue;
        }
        const auto source_it = channel_index.find(channel.merge_from.front());
        if (source_it == channel_index.end()) {
            continue;
        }
        MergerOptions mopts;
        mopts.output_channel = channel.name;
        mopts.payload_bytes = spec.channels[source_it->second].payload_bytes;
        mopts.depth = deploy::RoundUpPow2(channel.history);
        mopts.max_subscribers = deploy::EffectiveReaders(channel);
        if (channel.delivery == deploy::Delivery::kQueue) {
            mopts.delivery = Delivery::kQueue;
        } else if (channel.delivery == deploy::Delivery::kDropOldest) {
            mopts.delivery = Delivery::kDropOldest;
        } else {
            mopts.delivery = Delivery::kLatest;
        }
        mopts.output_layout = ChannelOptionsFromGraph(
            spec, channel, context_options.auth_keys, spec.chain_deadline_ns,
            spec.time_base == "tai" ? 2u : 0u);
        auto merger = Merger::Create(mopts);
        if (!merger.has_value()) {
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_MERGER", "通道 \"" + channel.name + "\" 的 Merger 配置非法"));
            if (error != nullptr) {
                *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
            }
            return std::nullopt;
        }
        for (const std::string& source : channel.merge_from) {
            const auto src = channel_index.find(source);
            if (src == channel_index.end()) {
                continue;
            }
            ChannelOptions in_opts = ChannelOptionsFromGraph(
                spec, spec.channels[src->second], context_options.auth_keys, spec.chain_deadline_ns,
                spec.time_base == "tai" ? 2u : 0u);
            if (!merger->AddInput(source, in_opts)) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_MERGER",
                    "通道 \"" + channel.name + "\" 无法接入汇聚输入 \"" + source +
                        "\"（输入段可能尚未由对端进程建好）"));
                if (error != nullptr) {
                    *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
                }
                return std::nullopt;
            }
        }
        merger->Poll();
        if (!merger->output_ready()) {
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_MERGER", "通道 \"" + channel.name + "\" 的 Merger 未能建立输出段"));
            if (error != nullptr) {
                *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
            }
            return std::nullopt;
        }
        if (context_options.discovery != nullptr) {
            context_options.discovery->Register(disc::FromOptions(merger->output_options()));
        }
        impl->mergers.push_back(std::move(*merger));
    }

    // ---- 4.5 服务：先建本进程的服务端，再打开本进程的客户端 --------------------
    // 顺序不可交换：客户端 Open 需要 resp 段与唤醒信号量已存在（service.h 的
    // 生命周期约定）。同一进程里"服务端组件 + 客户端组件"都有的服务也按这个顺序。
    //
    // 为什么 Build 期建而不是 Call 期懒建：
    //   - 建段/抢槽位是部署错误（服务端没起、槽位满、布局不一致），必须在启动时拒绝，
    //     不能等到第一次 Call 才失败；
    //   - 运行期 Call 若还要 Open，就可能在实时路径上做 shm_open/Create，阻塞且不可控。
    for (const deploy::ServiceSpec& service : spec.services) {
        impl->all_services.emplace(deploy::NormalizedShmName(service.name), &service);
    }
    for (const deploy::ServiceSpec& service : spec.services) {
        if (service.server.empty()) {
            continue;  // Validate 已报 E_SERVICE_NO_SERVER，Build 不会走到这里
        }
        const auto server_it = component_index.find(service.server);
        if (server_it == component_index.end()) {
            continue;  // Validate 已报 E_SERVICE_NO_SERVER
        }
        if (spec.components[server_it->second].process != process) {
            continue;  // 服务端在别的进程：由那个进程的 Build 建
        }
        const ServiceOptions options = ServiceOptionsFrom(service);
        auto server = ServiceServer::Create(options);
        if (!server.has_value()) {
            diagnostics.push_back(context_detail::Error(
                "E_CONTEXT_SERVICE_SERVER_CREATE",
                "服务 \"" + service.name +
                    "\" 的服务端创建失败（ServiceServer::Create 返回 nullopt）：同名服务端"
                    "已在运行（上一轮进程未退出？），或 resp 段/唤醒信号量创建失败。服务端"
                    "必须独占这批段（service.h 的 O_EXCL 语义）"));
            if (error != nullptr) {
                *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
            }
            return std::nullopt;
        }
        impl->service_servers.emplace(deploy::NormalizedShmName(service.name),
                                      std::make_unique<ServiceServer>(std::move(*server)));
    }
    for (const deploy::ServiceSpec& service : spec.services) {
        std::set<std::string> opened;  // clients 里同名组件只开一个客户端
        for (const std::string& client_name : service.clients) {
            if (!opened.insert(client_name).second) {
                continue;
            }
            const auto client_it = component_index.find(client_name);
            if (client_it == component_index.end()) {
                continue;  // Validate 已报 E_SERVICE_UNKNOWN_CLIENT
            }
            if (spec.components[client_it->second].process != process) {
                continue;  // 该客户端属于别的进程
            }
            const ServiceOptions options = ServiceOptionsFrom(service);
            auto client = ServiceClient::Open(options);
            if (!client.has_value()) {
                // 区分两种根因，诊断直接指向下一步该做什么。
                std::string hint;
                const auto server_it = component_index.find(service.server);
                if (server_it != component_index.end() &&
                    spec.components[server_it->second].process != process) {
                    hint = "服务端组件 \"" + service.server + "\" 属于进程 \"" +
                           spec.components[server_it->second].process +
                           "\"：先确认那个进程已经 Build（ServiceServer::Create 建出 resp "
                           "段与唤醒信号量后，客户端才能 Open）；若它已经 Build，则 "
                           "max_clients=" +
                           std::to_string(service.max_clients) +
                           " 个槽位可能已被别的客户端占满，或残留 req 段的布局与当前部署"
                           "不一致";
                } else {
                    hint = "服务端组件 \"" + service.server +
                           "\" 在本进程且服务端已创建，"
                           "Open 仍失败说明 max_clients=" +
                           std::to_string(service.max_clients) +
                           " 个槽位已被别的进程（或上一轮未退出的进程）占满，或残留 req 段"
                           "的布局与当前部署不一致";
                }
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_SERVICE_CLIENT_OPEN",
                    "服务 \"" + service.name + "\" 的客户端组件 \"" + client_name +
                        "\" Open 失败（request_bytes=" + std::to_string(service.request_bytes) +
                        " response_bytes=" + std::to_string(service.response_bytes) +
                        " max_clients=" + std::to_string(service.max_clients) + "）：" + hint));
                if (error != nullptr) {
                    *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
                }
                return std::nullopt;
            }
            impl->service_clients[client_name][deploy::NormalizedShmName(service.name)] =
                std::make_unique<ServiceClient>(std::move(*client));
        }
    }

    // ---- 5. 组件视图：只挂该组件在 GraphSpec 里声明的端口 ----------------------
    for (size_t slot = 0; slot < process_components.size(); ++slot) {
        const size_t ci = process_components[slot];
        const deploy::ComponentSpec& component = spec.components[ci];
        auto view = std::make_unique<Impl::View>(impl.get(), &component);
        if (impl->watchdog != nullptr) {
            view->health_slot = slot;  // 槽位顺序 == 构造 Watchdog 时的名字顺序
        }
        // 服务绑定：Build 期已经 Open 好的客户端，运行期 Call 只查表。
        const auto client_found = impl->service_clients.find(component.name);
        if (client_found != impl->service_clients.end()) {
            for (const auto& entry : client_found->second) {
                const auto declared = impl->all_services.find(entry.first);
                if (declared == impl->all_services.end()) {
                    continue;  // 到不了：服务客户端的 key 一定来自同一张表
                }
                view->services.emplace(entry.first,
                                       Impl::ServiceBinding{entry.second.get(), declared->second});
            }
        }
        for (const std::string& name : component.outputs) {
            const auto found = impl->publishers.find(name);
            if (found != impl->publishers.end()) {
                view->outputs.emplace(name, Impl::OutputPort{found->second.get()});
            }
        }
        // 每个组件、每条输入通道单独打开一个订阅者。多个组件订阅同一条通道时，
        // 它们需要各自的读者游标；共享一个 Subscriber 会让两个组件互相偷帧。
        std::set<std::string> opened_inputs;
        for (const std::string& name : component.inputs) {
            if (!opened_inputs.insert(name).second) {
                continue;  // 同一组件重复写同一条输入只开一个读者
            }
            const auto channel_it = channel_index.find(name);
            if (channel_it == channel_index.end()) {
                continue;  // Validate 已报 E_UNKNOWN_CHANNEL，这里到不了
            }
            const deploy::ChannelSpec& channel = spec.channels[channel_it->second];
            const ChannelOptions options = ChannelOptionsFromGraph(
                spec, channel, context_options.auth_keys, spec.chain_deadline_ns,
                spec.time_base == "tai" ? 2u : 0u);
            std::string reason;
            auto subscriber = Subscriber::Open(options, &reason);
            if (!subscriber.has_value() && context_options.discovery != nullptr) {
                const uint64_t budget_ns =
                    options.lease_timeout_ns == 0 ? 200ull * 1000 * 1000 : options.lease_timeout_ns;
                const auto deadline =
                    std::chrono::steady_clock::now() + std::chrono::nanoseconds(budget_ns);
                while (!subscriber.has_value() && std::chrono::steady_clock::now() < deadline) {
                    if (context_options.discovery->Find(name).has_value()) {
                        subscriber = Subscriber::Open(options, &reason);
                    }
                    if (!subscriber.has_value()) {
                        std::this_thread::sleep_for(std::chrono::milliseconds(2));
                    }
                }
            }
            if (!subscriber.has_value()) {
                diagnostics.push_back(context_detail::Error(
                    "E_CONTEXT_SUBSCRIBER_OPEN",
                    "组件 \"" + component.name + "\" 打开通道 \"" + name + "\" 的订阅端失败（" +
                        context_detail::DescribeOptions(options) +
                        "）：段不存在（发布者进程还没 Build？）、读者槽位已满，或段头布局与"
                        "部署图不一致。订阅端只映射，不建段" +
                        (reason.empty() ? std::string() : "。具体原因：" + reason)));
                if (error != nullptr) {
                    *error = deploy::Format(diagnostics) + context_detail::AvailableSummary(spec);
                }
                return std::nullopt;
            }
            auto stored = std::make_unique<Subscriber>(std::move(*subscriber));
            Impl::InputPort port;
            port.subscriber = stored.get();
            port.delivery = options.delivery;
            port.type = channel.type;  // 部署图声明的线格式（可能为空）
            view->inputs.emplace(name, port);
            impl->subscribers.push_back(std::move(stored));
        }
        Impl::View* raw = view.get();
        impl->views.push_back(std::move(view));
        impl->view_by_name.emplace(component.name, raw);
    }

    return Context(std::move(impl));
}

}  // namespace keel
