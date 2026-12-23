// Keel 部署描述与加载期校验（header-only）。
//
// 对应 docs/01-architecture.md §5.3「加载期校验项」：进程启动前先校验整张图，
// 任一 error 级诊断都意味着**拒绝启动**；诊断必须带具体通道名/组件名，能直接定位，
// 而不是运行期静默降级。本文件只依赖标准库与数据面的**布局函数**
// （dp::Ring::RequiredBytes），不依赖 PAL 与运行期状态；装配器、`keel analyze`
// 与 CI 可以共用。
//
// 稳定错误码（测试与文档按 code 断言，不随文案变化）：
//
//   E_UNKNOWN_CHANNEL          input/output 引用了未在 channels 中声明的通道
//   E_DUPLICATE_CHANNEL        同一通道名声明了两次
//   E_DUPLICATE_COMPONENT      同一组件名出现在两个进程（重复实例化）
//   E_INVALID_TIMING           period_ms <= 0 / wcet_us < 0 / jitter_bound_ms < 0
//   E_MULTI_PUBLISHER          通道有多个 output（多发布者未实现）
//   E_MANY_UNSUPPORTED         通道声明了 many=true（多发布者未实现，声明即拒绝）
//   E_NO_PUBLISHER             组件的 input 通道没有任何发布者
//   E_SUBSCRIBER_CAPACITY      subscribers 小于图上实际订阅该通道的组件数
//   E_COMPONENT_PROCESS_EMPTY  组件的 process 为空
//   E_DELIVERY_MISMATCH        同一通道同时被要求 kLatest 与 kQueue
//   E_LET_DELIVERY_LATEST      LET 输入通道使用 kLatest，history 声明形同虚设
//   E_LET_HISTORY_TOO_SHALLOW  LET 输入通道的 history < depth_min
//   E_LET_CROSS_PROCESS        两端都是 LET 且不在同一进程
//   E_CPU_OVERRUN              进程单核利用率 > 阈值（默认 90%）
//   E_POOL_TOO_SMALL           声明的内存池 < 该进程发布通道的真实段字节数之和
//                              （头页 + 每读者一页的读者槽位 + 槽位标记 + 载荷，
//                              与建段用的 dp::Ring::RequiredBytes 同口径）
//   E_CYCLE                    组件同步依赖构成环：通道边（发布者 -> 订阅者）或
//                              服务边（server -> client）都算依赖；诊断里会点明
//                              环上哪几步是同步服务调用
//   E_INVALID_PAYLOAD          payload_bytes == 0（数据面建不出段）
//   E_INVALID_HISTORY          history == 0，或大到无法向上取整到 2 的幂
//   E_TYPE_SIZE_MISMATCH       通道的 type.size 与 payload_bytes 不一致
//   E_TYPE_INVALID             TypeId 只填了一部分（哈希/size/名字必须同时给）
//   E_TYPE_UNDECLARED          组件声明了期望类型，但通道没有声明类型，无法校验
//   E_TYPE_UNKNOWN_PORT        组件的 input_types/output_types 引用了不在 inputs/outputs 的通道
//   E_TYPE_MISMATCH            组件期望的线格式与通道声明的线格式不一致
//   E_AUTH_MODE_INVALID        ChannelSpec::auth 不是 none/mac32/mac64（不会降级成 none）
//   E_AUTH_PAYLOAD_TOO_LARGE   auth != none 且 payload_bytes > 65535（认证帧 16 位长度装不下）
//   E_INTEGRITY_MODE_INVALID   ChannelSpec::integrity 不是 off/on（不会降级成 off）
//   E_WATCHDOG_TIMEOUT         watchdog 已启用但 timeout_ns == 0（每个组件都会立刻超期）
//   E_GRAPH_SERVICE_PERIOD     服务调用方周期不是服务端周期的整数倍
//   E_GRAPH_SERVICE_TIMEOUT    服务 timeout_ns 不小于调用方周期
//   W_CHANNEL_UNCONSUMED       （警告）通道有发布者但没有订阅者
//   W_CHANNEL_UNUSED           （警告）通道既没有发布者也没有订阅者
//   W_TYPE_UNCHECKED           （警告）通道声明了类型，但组件未声明期望类型
//   W_AUTH_MAC32_WEAK          （警告）auth: mac32 是降级安全档（4 B 标签、无 key id）
//
// 多发布者（2026-12-16 定案：**承认未实现**，不再放行）：
//   `ChannelSpec::many` 此前是一张"校验放行条"——`many == true` 时 `Validate` 跳过
//   `E_MULTI_PUBLISHER`。但数据面是单写者环（docs/15 §3），运行期从来没有多发布者
//   实现：`Context::Build` 必然用 `E_CONTEXT_MULTI_WRITER` 拒绝，而只跑 `Validate`
//   的工具链（`keel-cli` 的部署检查与导出、`budget::Compute`、任何 CI 门禁）会把
//   这张图当成合法——**校验层在替一个不存在的能力背书**。
//   现在两种写法都报 error，且都不给"声明一下就放行"的出口：
//     - `many == true`（无论这条通道有几个发布者）→ `E_MANY_UNSUPPORTED`
//     - `many == false` 且 ≥ 2 个发布者            → `E_MULTI_PUBLISHER`
//   正确做法是**拆成多条通道 + 显式汇聚组件**（`merger.h` 的 `Merger`：N 条单写者
//   通道 → 1 条单写者通道）；代价是一次对齐等待 + 每路一次拷贝，换来"环永远单写者"。
//   为什么不是 warning：`keel-cli` 与 CI 只按 error 判失败，warning 等于放行。
//   为什么保留字段：删掉会让旧 YAML/文本里的 `many:` 变成"未知键"，把"能力未实现"
//   报成"格式错误"，也破坏 `ChannelSpec` 的源码/二进制兼容。
//
// 帧认证（ChannelSpec::auth，2026-12-16 补）：
//   部署图只声明**模式**，密钥永不进图（docs/62 §4）。认证模式参与段布局——数据面
//   的槽位是 payload_bytes + 12 + tag——因此内存池核算（E_POOL_TOO_SMALL）按同一
//   口径加钱；`auth: none` 时开销恰好为 0，与加认证之前的图逐字节一致。
//   校验规则、与 E2E CRC 的关系、性能判据见 docs/72-channel-auth.md。
//
// 槽位完整性校验（ChannelSpec::integrity，2026-12-16 补）：
//   与帧认证**正交**：认证开销在槽位**内**（slot_bytes = payload + e2e 头 + tag），
//   CRC 数组在段**尾**（`AlignUp(depth × 4, 64)` B），槽位大小不变。打开后环层在
//   发布时记一次 CRC-32C、读取/借用时校验一次，坏帧返回 `dp::ReadStatus::kCorrupt`
//   且不交付（docs/71）。内存池核算（E_POOL_TOO_SMALL）直接调
//   `dp::Ring::RequiredBytes(depth, payload, readers, integrity)`——与建段同一个函数，
//   所以"校验通过但建段失败"在结构上不可能发生；`integrity: off` 时布局与核算都与
//   加这个字段之前逐字节一致（默认值就是 off）。
//   两端必须一致：开关记在段头，不一致时 Subscriber::Open 直接失败，不会降级。
//
//   E_SERVICE_NO_SERVER        服务的 server 为空，或引用的组件不存在
//   E_SERVICE_DUPLICATE        服务重名（规范化后同名也算：服务通道在 /dev/shm 里是同一批段）
//   E_SERVICE_ZERO_SIZE        request_bytes / response_bytes 为 0（服务模块建不出零尺寸槽位）
//   E_SERVICE_TOO_MANY_CLIENTS clients 的个数超过 max_clients（槽位对不够，第 N+1 个 Open
//   必然失败） E_SERVICE_UNKNOWN_CLIENT   clients 引用了不存在的组件
//   E_SERVICE_NAME_COLLIDES_CHANNEL
//                              普通通道名与服务派生出的 req/resp 通道同名（同一个段名）
//   E_SERVICE_OPTIONS_INVALID  参数超出服务模块的可建范围（名字长度 / max_clients / 载荷上限）
//   W_SERVICE_TIMEOUT_DEFAULT  （警告）timeout_ns == 0：调用方必须自己显式给超时
//
// 服务调用进依赖图（2026-12-16 补）：
//
//   `server` / `clients` **产生依赖边**：`server -> client`（服务端必须先完成本拍）。
//   `ctx.Call()` 在调用方的 Step 里同步阻塞，所以一条服务边和一条通道边一样，都是
//   "同帧内必须先完成"的约束，参与 §10 的 `E_CYCLE`。只用通道边建图会漏掉
//   "A 调 B 的服务、B 又通过通道依赖 A" 这类真实存在的环——那正是这条边接进图
//   之前 `E_CYCLE` 检不出来的东西。
//
//   三处与通道边的差别：
//     1. **方向**：通道边是 publisher -> consumer，服务边是 server -> client。
//        两者都与"数据/请求流向"一致，但服务边写反（client -> server）会把每条
//        服务调用都报成环。
//     2. **相位规则更严**（在 graph.h 的 `BuildSchedule` 里判，不在本层）：服务端
//        必须**严格更早**、服务端周期必须整除调用方周期、显式 `timeout_ns` 必须
//        小于调用方周期。本层只有 `period_ms`，拿不到 `Call()` 的超时，所以那三条
//        留在能同时看到它们的那一层——两处不重复判，也不互相矛盾。
//     3. **跨进程**：`graph.h` 拒绝跨进程服务边（本地相位排不到远端，门控等的是
//        "一条通道有新帧"而不是"这次调用的答复"）；本层仍然把跨进程服务边算进
//        环检测——本层看的是整张图，环跨两个进程的线程，宁可报出来让人判。
//
// 服务的线格式（2026-12 补，与通道层 E_TYPE_* 同一套语义）：
//
//   E_SERVICE_TYPE_INVALID       type 只填了一部分（哈希/size/名字必须同时给）
//   E_SERVICE_TYPE_SIZE_MISMATCH request_type.size != request_bytes（或响应方向）
//   E_SERVICE_TYPE_MISMATCH      组件声明的服务线格式与服务的声明不一致（逐字段比对
//                                layout_hash + size：同尺寸换序也能拒绝）
//   E_SERVICE_TYPE_UNDECLARED    组件声明了期望类型，但服务没有声明该方向的类型
//   E_SERVICE_TYPE_UNKNOWN       组件的服务类型声明引用了未声明的服务，或组件既不是
//                                该服务的 server 也不在 clients 里
//   W_SERVICE_TYPE_UNCHECKED     （警告）服务声明了类型，但某个参与方没有声明期望类型
//
// 执行器（绑定/优先级，见下文的"校验分两层"）：
//
//   E_EXECUTOR_NAME            执行器名字为空
//   E_EXECUTOR_DUPLICATE       同一个执行器名声明了两次（component_executor 会指向哪个？）
//   E_EXECUTOR_TYPE            type 不是 thread / isolated / pool
//   E_EXECUTOR_POLICY          policy 不是 other / fifo / rr / deadline
//   E_EXECUTOR_PRIORITY        priority 与 policy 不相容（fifo/rr 要求 1..99，other 要求 0）
//   E_EXECUTOR_NICE            nice 落在 [-20, 19] 之外
//   E_EXECUTOR_NICE_CONFLICT   policy 是 fifo/rr 却给了非零 nice：实时类根本不看 nice
//   E_EXECUTOR_STACK           stack_kb 非零且不在 [16, 1048576]（PTHREAD_STACK_MIN .. 1 GiB）
//   E_EXECUTOR_DEADLINE        policy=deadline 的 deadline_runtime_ns/period_ns 缺失、
//                              为 0、runtime > period，或 runtime < 内核下限 1024 ns
//   E_EXECUTOR_DEADLINE_CONFLICT  policy 不是 deadline 却声明了 deadline_* 字段
//   E_EXECUTOR_CORE_INVALID    核号为负或超过静态上界 kMaxCoreIndex（4096）
//   E_EXECUTOR_CORE_DUPLICATE  同一个执行器的 cores 里重复列了同一个核
//   E_EXECUTOR_CORES           isolated 必须恰好 1 个核；thread 最多 1 个核（要多个核请用 pool）
//   E_EXECUTOR_CORE_CONFLICT   一个核被多个执行器绑定，且其中至少一个是 isolated
//   E_EXECUTOR_UNKNOWN         component_executor 引用了不存在的执行器（或执行器名为空）
//   E_EXECUTOR_UNKNOWN_COMPONENT  component_executor 的键不是图里的组件
//   W_EXECUTOR_UNUSED          （警告）执行器声明了但没有任何组件引用
//
//   只有 Build 期才知道的两项（因此**不**在 Validate 里）：
//   E_EXECUTOR_CORE_OUT_OF_RANGE  核号 >= 宿主逻辑核数（ExecutorHost::core_count）
//   E_EXECUTOR_DEADLINE_PERIOD_RANGE  period 超出宿主的
//                                 [sched_deadline_period_min_us, _max_us]（默认 100 µs .. 4 s）
//   W_EXECUTOR_FIFO_UNPRIVILEGED  （警告）请求 fifo/rr/deadline 但进程没有 CAP_SYS_NICE
//   W_EXECUTOR_DEADLINE_CORE_BW   （警告）同一颗核上的 DL 带宽之和 > 100%：内核会准入
//                                 （它的分母是 root domain 的 0.95 × CPU 数），但单核上
//                                 跑不下，保证不成立
//
//   映射期（executor_plan.h）已经**没有**"表达不了"的字段：rr / nice / stack_kb
//   全部落地（栈在 pthread_create 之前写 pthread_attr_t，nice 在线程入口
//   setpriority，rr 如实映射成 SCHED_RR）。原先的 W_EXECUTOR_UNSUPPORTED 随之
//   退场，见 docs/66-sched-attrs.md。
//
//   SCHED_DEADLINE（2026-12 补）是这套执行器里**唯一**不能走创建期的策略：
//   runtime/deadline/period 只存在于 sched_setattr 的 sched_attr 里，POSIX 的
//   sched_param 装不下。所以执行器层只负责声明与**校验**（带宽自洽、宿主 period
//   上下限、单核带宽和），落地顺序与代价见 docs/66 §11 与 include/keel/scheduler.h。
//
// LET 历史深度的推导（docs §5.3、docs/07 §2.6）：
//
//   LET 组件在逻辑时刻 t 必须读到「t 或之前最近的一帧」，而不是最新帧。上游相对
//   逻辑时刻最多迟到 jitter_bound，这段回溯窗口长度即 jitter_bound；源端每
//   source_period 发布一帧，窗口内最多新覆盖 ceil(jitter_bound / source_period) 帧；
//   再加上 t 时刻要读的那一帧本身，环的深度至少为
//
//       depth_min = ceil(jitter_bound / source_period) + 1
//
//   history < depth_min 时，要读的旧帧已被写入覆盖 —— LET 读不到应读样本却不报错，
//   确定性悄悄失效。因此在加载期直接拒绝（E_LET_HISTORY_TOO_SHALLOW）。
//
//   另外两种"确定性悄悄失效"的写法也一并拒绝：
//   - LET 输入落在 kLatest 通道上（E_LET_DELIVERY_LATEST）：latest 写者在写入时
//     就覆盖旧帧，环里根本留不住回溯窗口，history=N 的声明是假的。
//   - 数据面的环要求 slot_count 是 2 的幂（include/keel/dp/ring_impl.h），因此装配器
//     必须把部署层深度向上取整到 2 的幂（depth_min=3 -> 环深 4）。校验本身不强制
//     幂次（部署层深度与数据面槽位数是两件事），只在拒绝诊断里点明取整结果，
//     避免"加载期通过、建环失败"。
//
// 线格式类型（可选扩展）：
//
//   ChannelSpec::type 与 ComponentSpec::input_types/output_types 是 2026-12 为
//   Context 装配层补的。GraphSpec 原本只有 payload_bytes，两个同为 24 B 的结构体
//   无法区分；type 用 idl.h 的布局哈希（类型名 + 每字段的 name/offset/size/type）
//   标识线格式，因此"尺寸相同、布局不同"也能在加载期拒绝。部署层不依赖 idl.h：
//   TypeId 只是纯数据快照，由 context.h 的 TypeIdFrom(idl::TypeDesc) 生成。
//
//   服务载荷走的是**同一套规则**（2026-12-16 补）：
//     - 服务侧契约：ServiceSpec::request_type / response_type；
//     - 组件侧期望：ComponentSpec::service_request_types / service_response_types
//       （服务端 = handler 的入参/出参，客户端 = 它会发/会收的载荷）；
//     - 两者逐字段比对，不一致报 E_SERVICE_TYPE_MISMATCH——**在加载期**，
//       不是第一次 Call 的时候。两个服务都声明 request_bytes=32（一个 Pose、
//       一个 Twist）本身不冲突（不同服务、不同段），真正要挡的是"同一个服务
//       两端按不同布局解释同一段内存"，而那只可能来自组件侧的错误声明。
//
//   为什么服务不用 uint64_t 哈希而用完整的 TypeId：与 ChannelSpec::type 一字不差，
//   诊断里能打出类型名；尺寸（size）是第二道校验维度；"省 16 B 内存"在部署图里
//   没有任何意义（它不落线格式，只在进程启动前活几毫秒）。

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

// 内存池核算必须与建段用同一套布局公式（头页 + 读者页 + 槽位标记 + 载荷）。
// 自己乘一遍 history × payload × subscribers 会漏掉全部固定开销：读者页每读者独占
// 一页 4 KB，小消息 × 多订阅者时低估可达 8 倍以上（见 budget.h 文件头）。
//
// ring.h 用 alignas(64) 让槽位独占缓存行，这是数据面的设计意图（避免假共享），
// 不是可以「优化掉」的填充。
#include "keel/dp/ring.h"
#include "keel/qos.h"

namespace keel::deploy {

/// 单核利用率阈值默认值：90%（docs/01-architecture.md §5.3）。
inline constexpr double kDefaultCpuThreshold = 0.9;

/// 投递语义。与数据面的 keel::Delivery 同构；部署层保留独立枚举，避免公开类型
/// 随数据面头文件演进（内存池核算只借用了 dp::Ring 的布局函数）。
enum class Delivery {
    kLatest,      // 只保留最新一帧；慢读者跳帧
    kQueue,       // 不覆盖未消费的槽；写者在满处等待
    kDropOldest,  // 写者不阻塞；只丢还没被借用的最旧槽
};

/// 通道帧认证模式（`e2e_auth.h` 的 SipHash-2-4 标签）。
///
/// 与 `Delivery` 同一个理由保留独立枚举：部署层不 include `e2e_auth.h`（它要能被
/// 装配器、`keel analyze` 与 CI 在只有 `dp::Ring` 布局函数的环境里使用）。
/// 字符串形式就是 YAML / 诊断里的 `none` / `mac32` / `mac64`，由
/// `ParseAuthMode` 唯一映射。
///
/// **部署图只声明模式，不声明密钥**：密钥一旦写进部署图，就会被复制、打印、进
/// 日志、进版本库——那等于公开 SipHash 的 128 位密钥（docs/62 §4 明确禁止）。
/// 密钥由装配层注入，见 `context.h` 的 `AuthKeyring` 与 docs/72 §2 的威胁模型。
enum class AuthMode {
    kNone,   ///< 不认证：帧与加认证之前逐字节一致（数据面不加 e2e 头、不加 tag）
    kMac32,  ///< 4 B 标签（SipHash-2-4 截断到低 32 位）：省 4 B 带宽，抗穷举 2^32
    kMac64,  ///< 8 B 标签（完整 SipHash-2-4）：推荐档
};

/// 认证模式的稳定文本形式，与 YAML 里写的词完全一致。
inline const char* AuthModeName(AuthMode mode) {
    switch (mode) {
        case AuthMode::kNone:
            return "none";
        case AuthMode::kMac32:
            return "mac32";
        case AuthMode::kMac64:
            return "mac64";
    }
    return "unknown";
}

/// 认证模式是否合法（防止有人 `static_cast<AuthMode>(7)`）。
inline bool IsValidAuthMode(AuthMode mode) {
    return mode == AuthMode::kNone || mode == AuthMode::kMac32 || mode == AuthMode::kMac64;
}

/// 字符串 -> 认证模式。未知文本返回 false 并**保持 *out 不变**：调用方已经报过
/// `E_AUTH_MODE_INVALID`，这里不能悄悄改写成 kNone 把错误藏起来（那等于降级）。
inline bool ParseAuthMode(const std::string& text, AuthMode* out) {
    if (out == nullptr) {
        return false;
    }
    if (text == "none") {
        *out = AuthMode::kNone;
        return true;
    }
    if (text == "mac32") {
        *out = AuthMode::kMac32;
        return true;
    }
    if (text == "mac64") {
        *out = AuthMode::kMac64;
        return true;
    }
    return false;
}

/// 认证帧在环槽位里额外占用的字节：e2e 头 12 B + tag。kNone 恰好为 0。
///
/// 这是 `channel.h` 的 `detail::AuthFrameOverhead` 在部署层的**同口径**副本：
/// 部署层要独立算内存池（E_POOL_TOO_SMALL），不能反过来 include 数据面头文件。
/// `tests/channel_auth_test.cc` 用 static_assert 把两份钉在同一个值上。
inline size_t AuthFrameOverhead(AuthMode mode) {
    switch (mode) {
        case AuthMode::kNone:
            return 0;
        case AuthMode::kMac32:
            return 12 + 4;
        case AuthMode::kMac64:
            return 12 + 8;
    }
    return 0;
}

/// 认证帧的 16 位长度字段能表示的最大载荷（`e2e::kMaxPayloadSize`）。
///
/// 部署层不 include e2e.h，所以这里写常量；`tests/channel_auth_test.cc` 用
/// static_assert 与 `keel::e2e::kMaxPayloadSize` 对齐。
inline constexpr size_t kAuthMaxPayloadBytes = 0xFFFF;

/// 槽位完整性校验模式（环层 CRC-32C，见 docs/71-ring-integrity.md）。
///
/// 与 `AuthMode` 同一个理由保留独立枚举：部署层不 include `channel.h`（那是数据面
/// 模块），所以把 `ChannelOptions::integrity` 的两态镜像成部署层的纯数据。字符串
/// 形式就是 YAML / 诊断里的 `off` / `on`，由 `ParseIntegrity` 唯一映射。
///
/// **它参与段布局**：打开后段尾多一块 `AlignUp(depth × 4, 64)` 的 CRC-32C 数组，
/// 槽位大小不变（CRC 是独立数组，不是槽位内字段）。因此内存池核算必须按同一个
/// 开关加钱，否则 `E_POOL_TOO_SMALL` 会漏报。关闭时布局与关闭之前逐字节一致。
///
/// 与 `auth` 正交：`auth` 解决"这一帧是谁发的/有没有被改"，`integrity` 解决
/// "段里这一槽被动过没有"；两者可以同开（docs/71 §5 讨论了两份 CRC 的重复付费）。
enum class Integrity {
    kOff,  ///< 不存 CRC、不校验（默认）：段布局与热路径与关闭之前逐字节一致
    kOn,   ///< 每槽 4 B CRC-32C（段尾独立数组），发布时写、读取/借用时验
};

/// 完整性开关的稳定文本形式，与 YAML 里写的词完全一致。
inline const char* IntegrityName(Integrity mode) {
    switch (mode) {
        case Integrity::kOff:
            return "off";
        case Integrity::kOn:
            return "on";
    }
    return "unknown";
}

/// 开关是否合法（防止有人 `static_cast<Integrity>(7)`）。
inline bool IsValidIntegrity(Integrity mode) {
    return mode == Integrity::kOff || mode == Integrity::kOn;
}

/// 字符串 -> 完整性开关。与 `ParseAuthMode` 同一约定：未知文本返回 false 并
/// **保持 *out 不变**（调用方已经报过 `E_INTEGRITY_MODE_INVALID`），绝不悄悄
/// 当成 `kOff`——那等于把"以为开了校验"的图降级成不校验。
inline bool ParseIntegrity(const std::string& text, Integrity* out) {
    if (out == nullptr) {
        return false;
    }
    if (text == "off") {
        *out = Integrity::kOff;
        return true;
    }
    if (text == "on") {
        *out = Integrity::kOn;
        return true;
    }
    return false;
}

/// 线格式标识：IDL 布局哈希 + 类型尺寸 + 类型名。
///
/// 部署层刻意不依赖 idl.h（装配器、`keel analyze` 与 CI 共用本文件），所以这里
/// 只保存 `idl::TypeDesc` 的纯数据快照；`context.h` 的 `TypeIdFrom` 负责生成。
///
/// 为什么不能只比 payload_bytes：两个 24 B 的结构体（例如 ScanFrame 与
/// ObjectsFrame）尺寸相同、布局完全不同，只比尺寸会把它们当成同一种类型。
/// idl.h 的 layout_hash 把类型名与每个字段的 (name, offset, size, type) 一起
/// 哈希，改名 / 换序 / 改类型 / 增删字段都会变，且跨编译器、跨平台逐位一致。
struct TypeId {
    uint64_t layout_hash = 0;  // idl::HashLayout 的结果
    uint32_t size = 0;         // idl::TypeDesc::size（即 sizeof(T)）
    std::string name;          // idl::TypeDesc::name，仅用于诊断

    /// 三项都齐全才算声明了类型；部分填写是错误（E_TYPE_INVALID）。
    bool valid() const { return layout_hash != 0 && size != 0 && !name.empty(); }

    /// 完全未填写。未声明类型是合法的，表示"这一端不参与类型校验"。
    bool empty() const { return layout_hash == 0 && size == 0 && name.empty(); }
};

/// 一条通道的部署规格。
struct ChannelSpec {
    std::string name;
    size_t payload_bytes = 64;  // 单条消息的最大尺寸（字节）
    size_t history = 1;         // 保留的历史深度；YAML 的 depth 写进这里，history 是别名
    bool depth_declared = false;  // YAML 或调用方显式给过 depth/history
    Delivery delivery = Delivery::kLatest;
    size_t subscribers = 1;  // 订阅者数量，用于内存池核算
    /// 多发布者声明（**保留字段：声明成 true 就报错**）。
    ///
    /// 它曾经是"多发布者需显式声明 many"的放行开关：`Validate` 见到 true 就跳过
    /// `E_MULTI_PUBLISHER`。现在**反过来了**——多发布者没有实现，声明它本身就是错误：
    ///
    ///   - `many == true`（哪怕只有一个发布者）→ `E_MANY_UNSUPPORTED`；
    ///   - `many == false` 且 ≥ 2 个发布者      → `E_MULTI_PUBLISHER`。
    ///
    /// 为什么保留而不是删：数据面是单写者环（docs/15 §3），一个环只有一个写者，
    /// 两个发布者写同一段既没有互斥、到达顺序也不确定——要支持多写者得付出 RMW 与
    /// 不确定语义的代价，那是整个数据面性能论证的地基（docs/14 §2、§4.6）。
    /// 在实现之前，正确做法是**拆成多条通道 + 显式汇聚组件**（`merger.h` 的
    /// `Merger`：N 条单写者通道 → 1 条单写者通道）。
    ///
    /// 字段不删的两个理由：
    ///   1. **诊断质量**：旧 YAML/文本里的 `many:` 若变成"未知键"，用户看到的是
    ///      "格式错误"，而不是"多发布者未实现，请拆通道"；
    ///   2. **兼容**：`ChannelSpec` 是公开结构体（`keel_cli`、`keel analyze`、CI
    ///      与用户配置都在用），删字段会让源码不兼容。
    /// 因此它现在的语义是"**只接受 false**"：留着是为了给旧配置一条能读到正确诊断
    /// 的路径，不是因为多发布者还能打开。
    bool many = false;
    /// 多源汇聚：非空时本通道是 Merger 输出，列出的通道是单写者输入。
    std::vector<std::string> merge_from;

    /// 线格式标识（可选）。设置后必须与 payload_bytes 一致；建议用
    /// context.h 的 SetChannelType(channel, TypeDesc) 一次写入两者。
    TypeId type;

    /// 帧认证模式（可选，默认 `none`）。设置后**参与段布局**：数据面的槽位是
    /// `payload_bytes + 12 + tag`（e2e 头 + 载荷 + 标签），内存池核算按同一个
    /// 口径加钱（E_POOL_TOO_SMALL 不会低估）。
    ///
    /// 三条校验规则（`Validate`）：
    ///   - 非法枚举值 → `E_AUTH_MODE_INVALID`；
    ///   - `mac32/mac64` 且 `payload_bytes > 65535` → `E_AUTH_PAYLOAD_TOO_LARGE`
    ///     （认证帧的 length 字段是 16 位，装不下更大的载荷）；
    ///   - `mac32` → `W_AUTH_MAC32_WEAK` 警告（32 位标签的伪造成功率约 2^-32，
    ///     对"每秒 10 万帧"的攻击者不是安全裕度，见 docs/72 §7）。
    ///
    /// **密钥不在部署图里**：这里只声明"这条通道要认证"。密钥由
    /// `ContextOptions::auth_keys`（`AuthKeyring`）在 Build 期注入；声明了认证却
    /// 没给密钥是 Build 失败（`E_CONTEXT_AUTH_KEY_MISSING`），不是静默降级。
    AuthMode auth = AuthMode::kNone;

    /// 槽位完整性校验（可选，默认 `off`）。打开后**参与段布局**：段尾多一块
    /// `AlignUp(depth × 4, 64)` 的 CRC-32C 数组（槽位大小不变），内存池核算按同一个
    /// 开关加钱（`E_POOL_TOO_SMALL` 不会低估）。
    ///
    /// 校验规则（`Validate`）：
    ///   - 非法枚举值 → `E_INTEGRITY_MODE_INVALID`（不会降级成 `off`）。
    ///
    /// 与 `auth` 正交、可同开：`auth` 的开销在槽位内，`integrity` 的在段尾。
    /// **两端必须一致**：开关记在段头，不一致时 `Subscriber::Open` 直接失败
    /// （`channel.h` 的诊断会写出"段头 integrity=on，本端 integrity=off"），
    /// 绝不降级成"不校验"。为什么默认关、什么时候该开，见 docs/71 §4-§6。
    Integrity integrity = Integrity::kOff;

    /// 读者租约（纳秒）。0 = 用 ChannelOptions 的默认值（200 ms）。
    uint64_t lease_timeout_ns = 0;

    /// 连续损坏达到这个次数后通道进入 poisoned。0 表示不锁存。
    uint32_t poison_after = 0;

    /// 消息头。默认关，关着的时候槽里的字节与打开之前一致。
    bool header = false;
    bool variable = false;  // 有上限变长载荷；为 true 时必须 header
    bool notify = false;
    bool hugepage = false;
    /// 载荷加密。默认关。`aead` 与 Loan 互斥；密钥不进 YAML。
    bool encrypt = false;

    /// 为 true 时装配按 qos 投影投递语义与深度。keep_all 仍用 history 做上限。
    bool has_qos = false;
    Qos qos;
};

/// 一个组件的部署规格。
struct ComponentSpec {
    std::string name;
    std::string process;               // 所在进程
    std::vector<std::string> inputs;   // 输入通道名
    std::vector<std::string> outputs;  // 输出通道名
    bool let = false;                  // 是否 LET（逻辑执行时间）组件
    double period_ms = 10.0;           // 执行周期
    double wcet_us = 1000.0;           // 最坏执行时间估计
    double jitter_bound_ms = 0.0;      // 仅 LET 组件有意义：输入允许的最大抖动
    /// 执行纪律：空 / immediate / let / tt。空时沿用 `let` 布尔。
    std::string discipline;
    /// 触发：空 / period / data。`data` 在输入 WaitNotify 后跑一拍。
    std::string trigger;

    /// 组件对某条输入通道的投递语义要求（通道名 → 期望语义）。
    /// 只对 inputs 中列出的通道生效；未列出的输入不施加语义约束，
    /// 因此 E_DELIVERY_MISMATCH 只在声明之间真的冲突时触发。
    std::map<std::string, Delivery> input_delivery;

    /// 组件代码期望的输入/输出线格式（通道名 → 类型）。只对 inputs/outputs 中
    /// 列出的通道生效；声明后加载期会与通道声明的类型逐字段比对
    /// （E_TYPE_MISMATCH），因此"代码按 PointCloud 读、通道按 ObjectsFrame 建"
    /// 不再是运行期才发现的静默错误。
    std::map<std::string, TypeId> input_types;
    std::map<std::string, TypeId> output_types;

    /// 组件在该服务上看到的请求/响应线格式（服务名 → 类型）。
    ///
    /// 与 input_types/output_types 同构，只是把"通道"换成"服务"：
    ///   - 服务端组件声明 handler 的**入参**类型（request）与**出参**类型（response）；
    ///   - 客户端组件声明它会发（request）与会收（response）的载荷类型。
    ///
    /// 加载期与 ServiceSpec 的 request_type/response_type 逐字段比（layout_hash +
    /// size），不一致报 E_SERVICE_TYPE_MISMATCH。这是**唯一**能在加载期发现
    /// "两个 32 B 结构体布局不同"的地方：服务声明本身只是一份契约，写错的是
    /// 组件代码（或另一端用的另一份图），运行期的 type_hash 比对要等到第一次 Call。
    ///
    /// 只对该服务的参与方（server 或 clients 中的组件）生效；未参与却在表里声明
    /// 是 E_SERVICE_TYPE_UNKNOWN（拼错服务名/组件名不会被静默忽略）。
    std::map<std::string, TypeId> service_request_types;
    std::map<std::string, TypeId> service_response_types;

    /// LET 逻辑延迟。0 表示等于 period_ms。放在末尾，旧字段偏移不变。
    double latency_ms = 0.0;
};

/// 一条服务的部署规格（部署图里的"服务声明"）。
///
/// 为什么需要它：服务调用的布局参数（服务名、请求/响应槽大小、并发客户端数）不在
/// GraphSpec 里时，`ServiceOptions` 只能由应用手写，于是
///   - `Validate` 看不见服务，服务段不占预算（E_POOL_TOO_SMALL 低估）；
///   - `Context::Build` 没有来源，`ctx.Call()` 做不出来；
///   - 服务通道不在 `channels` 里，`E_CHANNEL_*` 系列错误码全部够不着。
///
/// 字段与 `ServiceOptions`（include/keel/service.h）的对应关系：
///
/// | ServiceSpec | ServiceOptions | 说明 |
/// |---|---|---|
/// | `name` | `name` | 服务名，派生通道名 `svc.<name>.req.<i>` / `.resp.<i>` |
/// | `request_bytes` | `request_bytes` | 单次请求最大载荷；0 非法（E_SERVICE_ZERO_SIZE） |
/// | `response_bytes` | `response_bytes` | 单次响应最大载荷；0 非法 |
/// | `request_type` | `request_type` | 请求线格式（可选）；size 必须等于 request_bytes |
/// | `response_type` | `response_type` | 响应线格式（可选）；size 必须等于 response_bytes |
/// | `max_clients` | `max_clients` | req/resp 槽位对数；服务模块上限 64 |
/// | `timeout_ns` | —— | 见下：调用方默认超时，0 表示"部署图不提供默认值" |
/// | `server` / `clients` | —— | 部署层独有：谁建服务端、谁允许调用 |
///
/// 三个字段的**默认值**是刻意选的"没填就报错"，而不是"没填就猜一个"：
///   - `request_bytes` / `response_bytes` 默认 0 → E_SERVICE_ZERO_SIZE。零尺寸槽位
///     建不出段（service.h 的 ValidOptions 直接拒绝），默认给 64 只会让"忘了填"
///     变成"悄悄用了 64 B、上线截断"。
///   - `timeout_ns` 默认 0 → W_SERVICE_TIMEOUT_DEFAULT 警告（见下）。
///   - `server` 默认空串 → E_SERVICE_NO_SERVER。用 `std::string` 而不是
///     `const char*`/`std::optional<std::string>`：GraphSpec 是会被复制、会被配置
///     解析器逐项填写的值对象，裸指针在这里等于要求调用方保证生命周期
///     （`spec.server = name.c_str()` 悬垂后 Validate 读到的是垃圾）；而"空串"与
///     "未设置"在语义上本来就是同一件事——都没指向任何组件，同一个错误码。
///
/// **刻意不暴露**的三个 ServiceOptions 字段：
///   - `depth`：服务通道的槽位数不是部署决策（部署层只关心"占多少段"），保留
///     ServiceOptions 的默认 8；预算用 kServiceChannelDepth 与之对齐，并由测试钉住。
///   - `client_idle_ns`：客户端异常退出后多久能重连是运行期策略，不影响预算与校验。
///   - 租约：同上，服务通道的租约由服务模块内部固定（5 s）。
///
/// `timeout_ns` 为什么没有"合理默认值"：设计稿要求调用方必须显式声明超时，
/// 0 表示**没声明**——加载期给 W_SERVICE_TIMEOUT_DEFAULT 警告，运行期
/// `Call()` 若也没收到显式超时就直接拒绝（kCallBadArgument），而不是悄悄拿一个
/// 没人审过的数字当超时。
///
/// 类型是**可选**的（与 ChannelSpec::type 一致）：空 = 这一端不参与类型校验，
/// 行为与加类型之前逐位一致。声明后有两种强制：
///   1. size 必须等于对应的 *_bytes（E_SERVICE_TYPE_SIZE_MISMATCH）——槽位大小就是
///      消息大小，两个数分开写迟早不一致（建议用 context.h 的 SetServiceRequestType
///      / SetServiceResponseType / SetServiceTypes 一次写入两者）；
///   2. 每个参与方都可以用 ComponentSpec::service_request_types /
///      service_response_types 声明它在这一端期望的类型，加载期逐字段比对
///      （E_SERVICE_TYPE_MISMATCH）；参与方不声明只给 W_SERVICE_TYPE_UNCHECKED
///      警告（允许按原始字节收发，但"没报错"不等于"类型对得上"）。
struct ServiceSpec {
    std::string name;                  // 服务名
    std::string server;                // 提供者组件名；空 = 没声明（E_SERVICE_NO_SERVER）
    std::vector<std::string> clients;  // 消费者组件名（允许重复，按去重后的个数算槽位）
    size_t request_bytes = 0;          // 单次请求最大载荷
    size_t response_bytes = 0;         // 单次响应最大载荷
    size_t max_clients = 1;            // 同时可用的客户端数，即 req/resp 槽位对数
    uint64_t timeout_ns = 0;           // 0 = 必须由调用方显式给（设计稿要求）

    /// 请求/响应线格式（可选）。与 ChannelSpec::type 是同一个 TypeId 结构。
    /// 空 = 不校验；设置后三项必须齐全且 size 与 *_bytes 一致。
    TypeId request_type;
    TypeId response_type;

    /// SOME/IP 映射。0 = 没声明。二进制配置会把这两个数和 timeout_ns 一起带走。
    uint32_t method_id = 0;
    uint32_t event_id = 0;
};

// ---------------------------------------------------------------- 执行器：绑核与优先级
//
// `executors` 解决的是「同一份图，换一套部署参数」。在此之前，绑核与实时优先级
// 只能写死在 `ScheduleConfig`（include/keel/scheduler.h）里，于是"开发机不绑核、
// 测试机绑核、产线独占核 + SCHED_FIFO"必须改代码重新编译。执行器把这件事变成
// 部署图的一部分：组件引用执行器，执行器描述这一组线程跑在哪些核上、用什么策略。
//
// =====================================================================
// 校验分两层（本结构最重要的约定）
// =====================================================================
//
//   层 1：`Validate(graph)` / `ValidateExecutors(executors)` —— **纯静态**
//     只看 GraphSpec 自己，与宿主无关，可以离线跑（`keel analyze`、CI、代码生成）。
//     查：重名 / 类型 / 策略 / 取值范围 / 核号静态上界 / 核冲突 / 引用是否悬空。
//     查不了：**核号是否真的存在**——那取决于宿主机的逻辑核数，是运行期信息。
//
//   层 2：`BuildExecutorPlan(graph, host)` —— **Build 期**
//     需要 ExecutorHost（逻辑核数 + 有无 CAP_SYS_NICE），只能在装配前跑。
//     查：核号 >= 宿主逻辑核数（E_EXECUTOR_CORE_OUT_OF_RANGE）；
//     报：无特权进程请求 fifo/rr（W_EXECUTOR_FIFO_UNPRIVILEGED，警告而非错误）。
//     产出：每个组件一条 ScheduleBinding（include/keel/executor_plan.h 把它映射成
//     `ScheduleConfig`）。
//
// 为什么不能把层 2 塞进层 1：
//   - `Validate` 要求可离线、可跨机——CI 上用 2 核容器校验一张 8 核产线图是常规
//     用法，把"图引用了 core 3"在 Validate 里判成错误会让这张图永远校验不过；
//   - 反过来在 Validate 里"按本机核数放宽"等于让校验结论取决于在哪台机器上跑，
//     同一个提交在两台机器上一个绿一个红，是最难排查的一类 CI 失败。
//   所以：**能离线判的进 Validate，要问宿主机的进 BuildExecutorPlan**。

/// 调度策略。对应 Linux 的调度类：
///
///   kOther → SCHED_OTHER（CFS，普通分时，任何用户可用）
///   kFifo  → SCHED_FIFO （实时、先到先服务、不降级；需 CAP_SYS_NICE）
///   kRr    → SCHED_RR   （实时、同优先级时间片轮转；需 CAP_SYS_NICE）
///   kDeadline → SCHED_DEADLINE（CBS 带宽：runtime/period，隐式 deadline = period；
///              需 CAP_SYS_NICE）。它没有 sched_priority，带宽由
///              deadline_runtime_ns / deadline_period_ns 两个字段描述。
///
/// `ExecutorSpec::policy` 用字符串保存（YAML 直接落文本，也便于诊断原样回显），
/// 但这个枚举是**装配侧**的落点：字符串比较散落在各处时，"fifo" 与 "FIFO" 迟早
/// 变成两种行为。`ParsePolicy` 是唯一的字符串 → 枚举入口。
enum class SchedulePolicy {
    kOther,
    kFifo,
    kRr,
    kDeadline,
};

/// 策略的稳定文本形式，与 YAML 里写的词完全一致。
inline const char* PolicyName(SchedulePolicy policy) {
    switch (policy) {
        case SchedulePolicy::kOther:
            return "other";
        case SchedulePolicy::kFifo:
            return "fifo";
        case SchedulePolicy::kRr:
            return "rr";
        case SchedulePolicy::kDeadline:
            return "deadline";
    }
    return "other";
}

/// 字符串 → 策略。未知文本返回 false 并保持 *out 不变（调用方已经报过
/// E_EXECUTOR_POLICY，这里不能再改写成 other 把错误藏起来）。
inline bool ParsePolicy(const std::string& text, SchedulePolicy* out) {
    if (text == "other") {
        *out = SchedulePolicy::kOther;
        return true;
    }
    if (text == "fifo") {
        *out = SchedulePolicy::kFifo;
        return true;
    }
    if (text == "rr") {
        *out = SchedulePolicy::kRr;
        return true;
    }
    if (text == "deadline") {
        *out = SchedulePolicy::kDeadline;
        return true;
    }
    return false;
}

/// 是否是实时策略（需要 CAP_SYS_NICE，且会抢占普通线程）。
///
/// deadline 也算：它同样抢占 CFS，同样不看 nice。区别是**权限入口更窄**——DL 只
/// 认 CAP_SYS_NICE，`RLIMIT_RTPRIO` 对它无效（那是 fifo/rr 的后门）。
inline bool IsRealtimePolicy(const std::string& policy) {
    return policy == "fifo" || policy == "rr" || policy == "deadline";
}

/// `ExecutorSpec::type` 的合法取值。YAML 层与 `Validate` 共用这一份：两处各写一遍
/// 字符串，加第四种类型时必然有一处忘记更新，然后"解析器接受、校验拒绝"。
inline bool IsValidExecutorType(const std::string& type) {
    return type == "thread" || type == "isolated" || type == "pool" || type == "phase";
}

/// `ExecutorSpec::policy` 的合法取值，同上。
inline bool IsValidSchedulePolicy(const std::string& policy) {
    return policy == "other" || policy == "fifo" || policy == "rr" || policy == "deadline";
}

inline bool IsValidOverrunPolicy(const std::string& policy) {
    return policy == "count" || policy == "report" || policy == "abort";
}

inline bool IsValidDiscipline(const std::string& discipline) {
    return discipline.empty() || discipline == "immediate" || discipline == "let" ||
           discipline == "tt";
}

inline bool IsValidPollMode(const std::string& mode) {
    return mode.empty() || mode == "adaptive" || mode == "block" || mode == "spin";
}

inline bool ComponentIsLet(const ComponentSpec& component) {
    return component.let || component.discipline == "let";
}

inline bool ComponentIsTt(const ComponentSpec& component) {
    return component.discipline == "tt";
}

/// 线程栈的下界：Linux 的 PTHREAD_STACK_MIN 是 16 KiB（含 TLS 与保护页开销后
/// 实际可用更少）。再小 pthread_create 直接返回 EINVAL。
inline constexpr size_t kMinExecutorStackKb = 16;

/// 线程栈的静态上界：1 GiB。超过它不可能是笔误之外的任何东西（8 MiB 的默认栈
/// 已经能跑完绝大多数组件），而 1 GiB × 若干线程会直接撞上 RLIMIT_AS。
inline constexpr size_t kMaxExecutorStackKb = 1024 * 1024;

/// 实时优先级的合法区间（SCHED_FIFO / SCHED_RR 的 sched_priority 是 1..99）。
inline constexpr int kMinRealtimePriority = 1;
inline constexpr int kMaxRealtimePriority = 99;

/// SCHED_DEADLINE 的 runtime 下界（纳秒）。
///
/// 内核 `__checkparam_dl` 拒绝更小的 runtime（实测 1023 ns -> EINVAL、1024 ns ->
/// 通过，**与 period 无关**：100 µs 与 4 s 的 period 上边界一样）。它不是 sysctl
/// 而是内核里的固定粒度，所以两层校验都按这个常量判。与
/// `pal::kMinDeadlineRuntimeNs` 同值，`executor_plan.h` 用 static_assert 钉住。
inline constexpr uint64_t kMinDeadlineRuntimeNs = 1024;

/// nice 的合法区间（内核的 [-20, 19]）。
inline constexpr int kMinNice = -20;
inline constexpr int kMaxNice = 19;

/// 核号的静态上界（不含）。Validate 只能查到这一步：真实核数要问宿主
/// （ExecutorHost::core_count），见文件头的"校验分两层"。
/// 取 4096 与 yaml.h 解析 cores 列表时的范围一致：再大的核号在任何真实机器上
/// 都不存在，属于输入错误而不是"本机核少"。
inline constexpr int kMaxCoreIndex = 4096;

/// 线程栈未声明时参与核算的默认值：glibc 的默认 pthread 栈大小（8 MiB）。
/// "没有声明"不等于"不占内存"，核算栈总量时必须给一个可解释的数。
inline constexpr size_t kDefaultThreadStackKb = 8192;

/// 一个执行器的部署规格。
///
/// 字段语义：
///
/// | 字段 | 含义 | 校验层 |
/// |---|---|---|
/// | `name` | 执行器名，`component_executor` 用它引用 | 静态（非空 + 不重名） |
/// | `type` | `thread` / `isolated` / `pool`（见下） | 静态 |
/// | `cores` | 期望绑定的核号；空 = 不绑核 | 静态（静态上界/重复/冲突）+ Build（核数） |
/// | `policy` | `other` / `fifo` / `rr` | 静态 |
/// | `priority` | `sched_priority`：fifo/rr 取 1..99，other 必须 0 | 静态 |
/// | `deadline_runtime_ns` / `deadline_period_ns` | `policy: deadline` 的带宽声明（纳秒，隐式
/// deadline = period） | 静态（自洽）+ Build（宿主 period 上下限、单核带宽和） | | `stack_kb` |
/// 线程栈 KiB；0 = 用平台默认 | 静态（区间） | | `nice` | `-20..19`；0 = 不改；**只对 `other`
/// 有效** | 静态（区间 + 与 policy 的相容性） |
///
/// 三种 `type` 的语义差别（不是同义词，选错了会在校验里被指出来）：
///
///   `thread`   —— 一组普通线程，最多绑 1 个核。广义默认值。
///   `isolated` —— **独占** 1 个核。必须恰好 1 个核（E_EXECUTOR_CORES），且该核
///                 不允许被任何其它执行器绑定（E_EXECUTOR_CORE_CONFLICT）——
///                 "隔离"的全部价值就在于没有别人抢这颗核。
///   `pool`     —— 多条线程共享一组核。核集合可以任意大；Scheduler 是"每组件一条
///                 线程"（没有真正的线程池），装配时按组件声明顺序**轮转**绑核，
///                 让这些线程摊开在池的核集合上（见 BuildExecutorPlan）。
struct ExecutorSpec {
    std::string name;
    std::string type = "thread";   // thread | isolated | pool
    std::vector<int> cores;        // 空 = 不绑核
    std::string policy = "other";  // other | fifo | rr | deadline
    int priority = 0;              // sched_priority（仅 fifo/rr 有意义）
    size_t stack_kb = 0;           // 0 = 平台默认（核算时按 kDefaultThreadStackKb）
    /// -20..19；0 = 不改。只有 policy=other（SCHED_OTHER）能设：实时类不看 nice，
    /// 同时给两者是矛盾配置（E_EXECUTOR_NICE_CONFLICT）。
    int nice = 0;

    /// SCHED_DEADLINE 的带宽声明（纳秒，**隐式 deadline = period**）。
    ///
    /// 只在 `policy: deadline` 时生效，此时两者都必须 > 0 且
    /// `kMinDeadlineRuntimeNs <= runtime <= period`（E_EXECUTOR_DEADLINE）。
    /// 其它 policy 给了这两个字段是**矛盾配置**（E_EXECUTOR_DEADLINE_CONFLICT），
    /// 与「fifo + 非零 nice」同一条约定：写了就必须生效，不能静默丢弃。
    ///
    /// 为什么用纳秒而不是 µs/ms：DL 的 period 允许细到 100 µs（内核下限
    /// `sched_deadline_period_min_us`），而 runtime 的下界是 1024 ns；用浮点的
    /// µs 表示会在 `0.2 µs` 这类值上引入舍入，纳秒是内核自己的单位，也便于与
    /// `ScheduleConfig::deadline_*_ns` 逐位对齐。
    uint64_t deadline_runtime_ns = 0;
    uint64_t deadline_period_ns = 0;

    /// 超期策略：count / report / abort。默认 count，与 Scheduler 默认一致。
    std::string overrun_policy = "count";

    /// 等待策略：空 / adaptive / block / spin。pool 禁止 spin。
    std::string poll_mode;
};

/// 整张逻辑图的部署描述。
struct GraphSpec {
    std::vector<ChannelSpec> channels;
    std::vector<ComponentSpec> components;
    /// 服务声明。服务占用的通道**不**出现在 channels 里：它们是服务模块按
    /// `svc.<name>.req.<i>` / `.resp.<i>` 自己派生的，布局由 ServiceSpec 决定；
    /// 预算（budget.h）与内存池校验（E_POOL_TOO_SMALL）都按这批派生段算账。
    std::vector<ServiceSpec> services;

    /// 单核利用率阈值；取 (0, 1] 之外的值时回落到 kDefaultCpuThreshold。
    double cpu_threshold = kDefaultCpuThreshold;

    /// 各进程声明的内存池字节数；未声明（或声明 0）的进程跳过内存池校验，
    /// 避免对「纯进程内 arena」部署误报。
    std::map<std::string, size_t> process_pool_bytes;

    /// 执行器声明（绑核 / 调度策略 / 优先级 / 线程栈）。
    ///
    /// 空 = 这张图不描述任何绑核意图：所有组件按 `ScheduleConfig` 的默认值跑
    /// （不绑核、SCHED_OTHER）。空不是错误——进程内单线程部署本来就够用。
    std::vector<ExecutorSpec> executors;

    /// 组件 → 执行器名。没有列在这里的组件走默认调度（不绑核、SCHED_OTHER）。
    ///
    /// 为什么是"组件 → 执行器"而不是执行器里列组件：组件是图的骨架（`components`
    /// 已经在那里），执行器是附加属性；反过来写会让"组件属于哪个执行器"散落在
    /// 多份列表里，删一个组件要同时改两处。用 map 还有一个好处：一个组件最多
    /// 命中一个执行器，重复声明在结构上就表达不出来（YAML 的重复键另有报错）。
    std::map<std::string, std::string> component_executor;

    /// 看门狗。enabled 为 false 时运行时不建 Watchdog（与 health_timeout_ns == 0 相同）。
    struct WatchdogSpec {
        bool enabled = false;
        uint64_t timeout_ns = 0;
        uint32_t fatal_after = 3;
    };
    WatchdogSpec watchdog;

    /// 跨机字节传输。shm 是今天的路径；udp 由桥进程搬运，不进 Step()。
    enum class TransportKind { kShm, kUdp, kQuic, kRdma };
    TransportKind transport = TransportKind::kShm;
    std::string udp_bind = "127.0.0.1:0";
    std::string udp_peer;
    /// LET 时钟。steady、tai 或 sim。空与 steady 相同。
    std::string time_base;

    /// UDP 可选 AEAD。本机 SHM 默认关。跨机剖面默认开；打开后校验失败丢弃，不回退明文。
    bool udp_aead = false;
    /// YAML 是否显式写过 udp_aead。未写时跨机剖面默认打开。
    bool udp_aead_declared = false;

    /// 跨机静态 peer 之外的显式 peer 表。不做 mDNS。
    std::vector<std::string> udp_peers;

    /// RTPS 网关。部署开关；环境变量 KEEL_RTPS_GATEWAY=1 仍可打开。
    bool rtps_gateway = false;

    /// 链级截止期。0 = 不检查。设置后相关通道必须开 header。
    uint64_t chain_deadline_ns = 0;

    /// keel-run --supervise 时，单个部署进程退出后的重启次数。默认 0：不重启。
    int supervise_restarts = 0;
};

/// 一条诊断。
struct Diagnostic {
    enum class Level { kError, kWarning };

    Level level = Level::kError;
    std::string code;     // 稳定错误码，如 "E_MULTI_PUBLISHER"
    std::string message;  // 人类可读，含具体通道名/组件名
};

/// 是否包含 error 级诊断；为真时调用方**必须拒绝启动**。
inline bool HasError(const std::vector<Diagnostic>& diagnostics);

/// 诊断的稳定文本形式，一行一条，供 CLI / 日志打印。
inline std::string Format(const std::vector<Diagnostic>& diagnostics);

/// LET 输入所需的最小历史深度：
///
///     depth_min = ceil(jitter_bound_ms / source_period_ms) + 1
///
/// 返回 0 表示参数非法（source_period_ms <= 0、jitter 为负或 NaN），无法推导。
inline size_t LetDepthMin(double jitter_bound_ms, double source_period_ms);

/// 向上取整到不小于 value 的最小 2 的幂（数据面的环要求 slot_count 是 2 的幂）。
/// value == 0 返回 1；value 超过 size_t 可表示的最大 2 的幂时返回 0（无法表示）。
inline size_t RoundUpPow2(size_t value);

/// 单个进程的单核利用率：Σ(wcet_us / (period_ms × 1000))。
///
/// GraphSpec 不含核绑定（那是 deployment 侧信息），因此这是「把进程内所有组件压在
/// 一颗核上」的保守口径。period_ms <= 0 的组件已由 E_INVALID_TIMING 拒绝，不参与
/// 求和，避免 inf/NaN 污染结果；未知进程返回 0.0。
inline double CoreUtilization(const GraphSpec& graph, const std::string& process);

/// 校验整张图。返回空表示通过；error 级存在时必须拒绝启动。
inline std::vector<Diagnostic> Validate(const GraphSpec& graph);

/// 只校验一层执行器声明（`executors` + `graph.component_executor`）。
///
/// 抽成独立函数有两个用处：
///   1. `Validate(graph)` 内部调它一次（用 `graph.executors`）；
///   2. YAML 层的 `profiles` 有一套**没被选中**的执行器集合，也需要在解析期校验
///      （写错的 profile 不该等到切过去才发现）。传进来即可，不必构造假的 GraphSpec。
///
/// 注意它只做层 1（静态）校验：核号是否存在、有没有权限设 FIFO 都是 Build 期的事，
/// 见文件头的"校验分两层"。
inline std::vector<Diagnostic> ValidateExecutors(const GraphSpec& graph,
                                                 const std::vector<ExecutorSpec>& executors);

/// Build 期才知道的宿主事实。由调用方填充（`include/keel/executor_plan.h` 的
/// `QueryExecutorHost()` 用 `hardware_concurrency` + `geteuid` 填），本文件**不**
/// 探测任何运行期信息——这样 `Validate`/`ValidateExecutors` 在 CI 上仍然是纯函数。
struct ExecutorHost {
    /// 宿主逻辑核数。0 = 未知：跳过核号上界校验。
    ///
    /// 为什么"未知"是跳过而不是报错：`hardware_concurrency()` 在受限容器里、
    /// 或在拿不到 cpuset 的平台上确实可能返回 0。因为探测失败就拒绝一整张图，
    /// 比放过一个越界核号更糟——后者在 `sched_setaffinity` 时会失败并降级成
    /// "没绑上"（scheduler.h 的既有语义），而前者让部署直接起不来。
    size_t core_count = 0;

    /// 当前进程能否设置 SCHED_FIFO / SCHED_RR / SCHED_DEADLINE（通常等价于
    /// euid == 0 或有 CAP_SYS_NICE）。false 时请求它们只产生
    /// W_EXECUTOR_FIFO_UNPRIVILEGED 警告，**不是**错误。
    ///
    /// 为什么不是错误：实时策略是"尽力而为"的部署意图（与 pal/rt.h 的
    /// "失败不致命"同一约定）。非 root 的开发机上同一份图必须能跑起来，
    /// 只是达不到实时性——把这件事变成启动失败，等于要求开发者用 root 跑测试。
    bool privileged = false;

    /// 宿主内核允许的 DL period 区间（纳秒），读自
    /// `/proc/sys/kernel/sched_deadline_period_{min,max}_us`（默认 100 µs .. 4 s）。
    /// 0 = 未知（读不到）→ 跳过区间校验。
    ///
    /// 为什么要问宿主：这两个是**可调**的 sysctl（root 可以改），写死在 Validate
    /// 里既会让「调过 sysctl 的机器」被误拒，也会让「没调过的机器」放过必然
    /// EINVAL 的图。与 core_count 同一条分层原则：能离线判的进 Validate，要问
    /// 宿主机的进 BuildExecutorPlan。
    uint64_t deadline_period_min_ns = 0;
    uint64_t deadline_period_max_ns = 0;
};

/// 一个组件最终的调度绑定（Build 期的产物，纯数据，不依赖 scheduler.h）。
///
/// 与 `keel::ScheduleConfig`（include/keel/scheduler.h）的字段对应关系：
///
/// | ScheduleBinding | ScheduleConfig | 说明 |
/// |---|---|---|
/// | `component` | `name` | 组件名即统计名 |
/// | `rate_hz` | `rate_hz` | `1000 / period_ms`（组件周期就是线程节拍） |
/// | `core` | `core` | -1 = 不绑核 |
/// | `policy` | `policy` | other / fifo / rr / deadline 一一对应（`deploy::SchedulePolicy`
/// → `keel::SchedPolicy`） | | `priority` | `priority` | other/deadline 一律 0；fifo/rr 取
/// 执行器的 priority | | `nice` | `nice` | 只有 SCHED_OTHER 有效；实时类 + 非零 nice 由
/// Validate 拒绝 | | `deadline_runtime_ns` / `deadline_period_ns` | 同名 | 只在
/// policy=deadline 时非零；DL 是**唯一**运行期落地的一项（sched_setattr） | | `stack_kb` |
/// `stack_kb` | 写进 pthread_attr_t（必须在 pthread_create 之前） | | `wcet_us` | `budget_ns`
/// | ×1000；0 = 不限制（wcet 未知时不假装有预算） |
///
/// `policy` / `nice` / `stack_kb` 以前是"`ScheduleConfig` 装不下"的三项，现在
/// 全部有落点（见 executor_plan.h 的映射表与 docs/66-sched-attrs.md）：
/// 策略如实映射、栈走创建期 pthread_attr_t、nice 在线程入口 setpriority。
struct ScheduleBinding {
    std::string component;      // 组件名
    std::string executor;       // 命中的执行器名；空 = 该组件没有映射到执行器
    size_t executor_index = 0;  // 在 graph.executors 里的下标（executor 为空时无意义）
    SchedulePolicy policy = SchedulePolicy::kOther;
    int core = -1;  // -1 = 不绑核
    int priority = 0;
    uint64_t deadline_runtime_ns = 0;  // 只在 policy == kDeadline 时非零
    uint64_t deadline_period_ns = 0;
    int nice = 0;
    size_t stack_kb = 0;
    double rate_hz = 1000.0;
    double wcet_us = 0.0;
    std::string overrun_policy = "count";
    std::string poll_mode;
    uint64_t slot_offset_ns = 0;
};

/// BuildExecutorPlan 的返回值。
struct ExecutorPlan {
    /// 每个组件一条，**与 graph.components 一一对应、同序**——下标相同即可
    /// 直接配给 `Scheduler::SetComponent(index, ...)`。
    std::vector<ScheduleBinding> bindings;

    /// Build 期诊断（E_EXECUTOR_CORE_OUT_OF_RANGE / W_EXECUTOR_FIFO_UNPRIVILEGED）。
    /// 与 `Validate` 的诊断同构，调用方用同一个 `HasError` 判是否拒绝启动。
    std::vector<Diagnostic> diagnostics;
};

/// 把执行器声明落成"每组件一条绑定"，并做 Build 期校验（需要宿主信息）。
///
/// 选核规则：
///   - `cores` 为空 → `core = -1`（不绑核）；
///   - `isolated` / `thread` → 取 `cores.front()`（这两类已被校验为最多 1 个核）；
///   - `pool` → 按组件在该执行器内的声明序号**轮转**取核：第 n 条线程取
///     `cores[n % cores.size()]`。
///
/// `pool` 为什么是轮转而不是"全部不绑"或"全部绑第一个核"：Scheduler 是
/// "每组件一条线程"，没有真正的线程池，所以"共享一组核"只能靠**每线程绑一个
/// 不同的核**来近似——这正是池想达到的效果（把负载摊开）。绑第一个核会把池退化成
/// 单核（比不绑核还糟，因为内核失去了迁移的自由），全部不绑又让 cores 声明变成
/// 装饰。轮转是唯一既尊重声明、又不假装有线程池的映射，且是确定性的
/// （同样的图 → 同样的核），便于复现。
inline ExecutorPlan BuildExecutorPlan(const GraphSpec& graph, const ExecutorHost& host);

/// 每个执行器上的线程数（键是执行器名）。
///
/// 口径：Scheduler 每个组件一条线程，因此线程数 = 引用该执行器的组件数；
/// `pool` 也一样（Scheduler 没有线程池）。没有任何组件引用的执行器计 0。
inline std::map<std::string, size_t> ExecutorThreadCounts(const GraphSpec& graph);

/// 线程栈总量：Σ(每个执行器 stack_kb × 该执行器上的线程数)，单位 KiB。
///
/// `stack_kb == 0` 按 default_stack_kb（glibc 默认 8 MiB）参与核算：
/// "没声明栈大小"不等于"不占地址空间"，核算时假装是 0 会让栈这一项永远显得免费。
///
/// **决策：这笔账不进内存池预算（E_POOL_TOO_SMALL / process_pool_bytes）。**
/// 理由见文件末尾 `ExecutorStackBytes` 的实现处与 docs/59-deploy-cores.md §6：
/// 池是 `/dev/shm` 段（跨进程、tmpfs、受 RLIMIT_MEMLOCK/配额约束），线程栈是
/// 进程私有地址空间（虚拟保留、按需提交、受 RLIMIT_STACK/RLIMIT_AS 约束），
/// 两者混在一起会让 `E_POOL_TOO_SMALL` 指向错误的对象。这里只负责**算得出来**，
/// 由 CI / doctor 决定阈值。
inline size_t ExecutorStackBytes(const GraphSpec& graph,
                                 size_t default_stack_kb = kDefaultThreadStackKb);

namespace detail {

/// 数值的紧凑文本形式：20.0 -> "20"，0.5 -> "0.5"，NaN/inf 有明确写法。
inline std::string Num(double value) {
    if (std::isnan(value)) {
        return "NaN";
    }
    if (std::isinf(value)) {
        return value > 0.0 ? "inf" : "-inf";
    }
    const double magnitude = std::fabs(value);
    if (magnitude != 0.0 && (magnitude < 1e-6 || magnitude >= 1e15)) {
        // 极端量级用科学计数法，避免 1e-308 被定点写法显示成 "0"。
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.6g", value);
        return std::string(buffer);
    }
    std::string text = std::to_string(value);
    const size_t dot = text.find('.');
    if (dot != std::string::npos) {
        size_t last = text.find_last_not_of('0');
        if (last == dot) {
            --last;  // 小数部分全是 0，连小数点一起删
        }
        text.erase(last + 1);
    }
    return text;
}

inline std::string Join(const std::vector<std::string>& items, const std::string& separator) {
    std::string text;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            text += separator;
        }
        text += items[i];
    }
    return text;
}

inline Diagnostic Error(std::string code, std::string message) {
    return Diagnostic{Diagnostic::Level::kError, std::move(code), std::move(message)};
}

inline Diagnostic Warning(std::string code, std::string message) {
    return Diagnostic{Diagnostic::Level::kWarning, std::move(code), std::move(message)};
}

/// 按首次出现顺序列出进程名。
inline std::vector<std::string> ProcessNames(const GraphSpec& graph) {
    std::vector<std::string> names;
    for (const ComponentSpec& component : graph.components) {
        if (std::find(names.begin(), names.end(), component.process) == names.end()) {
            names.push_back(component.process);
        }
    }
    return names;
}

inline std::vector<std::string> ComponentNames(const GraphSpec& graph,
                                               const std::vector<size_t>& indices) {
    std::vector<std::string> names;
    names.reserve(indices.size());
    for (size_t index : indices) {
        names.push_back(graph.components[index].name);
    }
    return names;
}

inline size_t SaturatingAdd(size_t a, size_t b) {
    if (a > std::numeric_limits<size_t>::max() - b) {
        return std::numeric_limits<size_t>::max();
    }
    return a + b;
}

inline size_t SaturatingMul(size_t a, size_t b) {
    if (a == 0 || b == 0) {
        return 0;
    }
    if (a > std::numeric_limits<size_t>::max() / b) {
        return std::numeric_limits<size_t>::max();
    }
    return a * b;
}

inline std::string Hex64(uint64_t v) {
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "0x%016llx", static_cast<unsigned long long>(v));
    return std::string(buffer);
}

}  // namespace detail

inline bool HasError(const std::vector<Diagnostic>& diagnostics) {
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.level == Diagnostic::Level::kError) {
            return true;
        }
    }
    return false;
}

inline std::string Format(const std::vector<Diagnostic>& diagnostics) {
    std::string text;
    for (const Diagnostic& diagnostic : diagnostics) {
        text += diagnostic.level == Diagnostic::Level::kError ? "ERROR " : "WARNING ";
        text += diagnostic.code;
        text += ": ";
        text += diagnostic.message;
        text += '\n';
    }
    return text;
}

inline size_t LetDepthMin(double jitter_bound_ms, double source_period_ms) {
    // !(x >= 0) / !(x > 0) 的写法同时挡住 NaN。
    if (!(jitter_bound_ms >= 0.0) || !(source_period_ms > 0.0)) {
        return 0;
    }
    const double depth = std::ceil(jitter_bound_ms / source_period_ms) + 1.0;
    constexpr double kMax = static_cast<double>(std::numeric_limits<size_t>::max());
    if (!(depth < kMax)) {
        return std::numeric_limits<size_t>::max();  // 异常大的 jitter：饱和而非截断
    }
    return static_cast<size_t>(depth);
}

inline size_t RoundUpPow2(size_t value) {
    if (value <= 1) {
        return 1;
    }
    size_t rounded = 1;
    while (rounded < value) {
        if (rounded > std::numeric_limits<size_t>::max() / 2) {
            return 0;  // 超过 size_t 能表示的最大 2 的幂
        }
        rounded <<= 1;
    }
    return rounded;
}

/// 通道的读者上限口径：subscribers == 0 视为 1（建不出 0 读者的段）。
/// 内存池核算、`budget.h` 与 `Context` 装配共用这一条，避免三处各写一遍。
inline size_t EffectiveReaders(const ChannelSpec& channel) {
    return channel.subscribers == 0 ? 1 : channel.subscribers;
}

namespace detail {

/// 内存池核算的布局参数上界。与 budget.h 的 kMaxLayoutArg 同值：超过就按“装不下”
/// 饱和，而不是让 RequiredBytes 内部的 size_t 乘加回绕成一个很小的数、把超限的图
/// 伪装成装得下。
inline constexpr size_t kMaxPoolLayoutArg = size_t{1} << 20;

/// 一条通道的段字节数：直接问数据面要，与 Publisher::Create / Subscriber::Open 建段
/// 用的是同一个函数（budget.h 的 Compute 也是这个口径）。
///
/// depth 取 RoundUpPow2(history)：数据面的环要求槽位数是 2 的幂，装配器建环时向上
/// 取整；内存池若按未取整的逻辑深度算，history=3 的通道会少算一槽，预算与真实分配
/// 从此漂移。
///
/// payload_bytes == 0 / subscribers == 0 建不出段，按 1 计（与 budget.h 同约定）。
///
/// `integrity` 必须与建段时的开关一致：打开后段尾多一块 `AlignUp(depth × 4, 64)` 的
/// CRC-32C 数组，段更长（槽位大小不变）。算少了就是"加载期校验通过、建段失败"，
/// 所以这里不自己乘一遍公式，而是把 `dp::Ring::RequiredBytes` 的第四个参数透传——
/// 预算与真实分配**共用一个函数**，结构上不可能漂移（docs/71 §5）。
inline size_t PoolSegmentBytes(size_t history, size_t payload_bytes, size_t subscribers,
                               bool integrity = false) {
    const size_t depth = RoundUpPow2(history);
    if (depth == 0) {
        return std::numeric_limits<size_t>::max();  // 无法表示的 2 的幂：按装不下算
    }
    const size_t payload = payload_bytes == 0 ? 1 : payload_bytes;
    // 段上还有固定的调试读者页。CPU 利用率不看读者数，但这几页是真的共享内存。
    const size_t readers = dp::WithDebugReaders(subscribers == 0 ? 1 : subscribers);
    if (depth > kMaxPoolLayoutArg || payload > kMaxPoolLayoutArg || readers > kMaxPoolLayoutArg ||
        readers == static_cast<size_t>(-1)) {
        return std::numeric_limits<size_t>::max();
    }
    return dp::Ring::RequiredBytes(depth, payload, readers, integrity);
}

/// 完整性校验在一条段上额外占的字节数：`AlignUp(depth × 4, 64)`（depth 已取整到
/// 2 的幂）。kOff 恰好为 0——诊断里说"开了校验多付多少"时，关闭的通道一分不加。
///
/// 实现是两个 `PoolSegmentBytes` 相减，而不是自己写一遍对齐规则：对齐常量（64）
/// 只在 ring.h 里存在一处，这里抄一遍迟早不一致。
inline size_t IntegritySegmentOverhead(size_t history, size_t payload_bytes, size_t subscribers) {
    const size_t with = PoolSegmentBytes(history, payload_bytes, subscribers, true);
    const size_t without = PoolSegmentBytes(history, payload_bytes, subscribers, false);
    if (with == std::numeric_limits<size_t>::max() ||
        without == std::numeric_limits<size_t>::max()) {
        return 0;  // 装不下的参数：开销没有意义（E_INVALID_HISTORY 已单独拒绝）
    }
    return with - without;
}

/// 组件名 -> components 下标（取首次声明）。重名由 E_DUPLICATE_COMPONENT 单独拒绝，
/// 这里只需要一个稳定的查找表。
inline std::map<std::string, size_t> ComponentIndex(const GraphSpec& graph) {
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < graph.components.size(); ++i) {
        index.emplace(graph.components[i].name, i);
    }
    return index;
}

}  // namespace detail

// ---------------------------------------------------------------- 服务：布局与命名

// 服务模块（include/keel/service.h）的硬上限与布局常量。deployment.h 不 include
// service.h：那是建立在 channel.h 之上的模块，而本文件要能被装配器、`keel analyze`
// 与 CI 在只有 dp::Ring 布局函数的环境里使用。因此这几个数字在这里复制一份，
// 由 tests/service_spec_test.cc 的 static_assert 钉住——任何一边改动而另一边没跟上，
// 测试编译就失败（不是"悄悄算错预算"）。
inline constexpr size_t kServiceHeaderBytes = 32;  // sizeof(ReqHeader) / sizeof(RespHeader)
inline constexpr size_t kServiceChannelDepth = 8;  // ServiceOptions::depth 的默认值
inline constexpr size_t kMaxServiceClients = 64;   // service_detail::kMaxClients
inline constexpr size_t kMaxServicePayloadBytes = size_t{1} << 20;  // kMaxPayloadBytes
inline constexpr size_t kMaxServiceNameBytes = 96;                  // ValidOptions 的名字上限

/// PAL 对共享内存名的规范化，照抄 src/pal/shm_posix.cc 的 Sanitize 主体：
/// 去掉前导 '/'、内部 '/' 换成 '.'。服务通道与普通通道共用同一个 `/dev/shm`
/// 命名空间，因此"会不会撞名"必须按**规范化后**的名字判断：
/// `svc/pose/req/0` 与 `svc.pose.req.0` 落到同一个段 `keel.ch.svc.pose.req.0`。
inline std::string NormalizedShmName(const std::string& name) {
    size_t i = 0;
    while (i < name.size() && name[i] == '/') {
        ++i;
    }
    std::string body;
    body.reserve(name.size() - i);
    for (; i < name.size(); ++i) {
        body.push_back(name[i] == '/' ? '.' : name[i]);
    }
    return body;
}

/// 服务派生出的通道名，与 service.h 的 ReqChannel / RespChannel **逐字一致**：
/// `svc.<服务名>.req.<槽位>` / `svc.<服务名>.resp.<槽位>`。测试用
/// `service_detail::ReqChannel(...).name` 钉住这一条（预算按名字算段，名字错一位
/// 预算就整体漂移）。
inline std::string ServiceChannelName(const std::string& service, const char* kind, size_t slot) {
    return "svc." + service + "." + kind + "." + std::to_string(slot);
}

/// 一条服务通道的段字节数：与服务模块建段的参数同口径
/// （service_detail::ReqChannel/RespChannel：depth 个槽位、每槽 32 B 头 + 载荷、
/// max_subscribers = 1）。深度不存在"向上取整"的问题——服务模块直接要求 2 的幂，
/// 默认 8 就是 2 的幂。
inline size_t ServiceChannelSegmentBytes(size_t payload_bytes) {
    const size_t slot = detail::SaturatingAdd(kServiceHeaderBytes, payload_bytes);
    return detail::PoolSegmentBytes(kServiceChannelDepth, slot, 1);
}

/// 服务请求方向的一条段（每个客户端槽位一条）。
inline size_t ServiceRequestSegmentBytes(const ServiceSpec& service) {
    return ServiceChannelSegmentBytes(service.request_bytes);
}

/// 服务响应方向的一条段（每个客户端槽位一条，由服务端建）。
inline size_t ServiceResponseSegmentBytes(const ServiceSpec& service) {
    return ServiceChannelSegmentBytes(service.response_bytes);
}

/// 普通通道名与服务派生通道的撞名结果（供诊断指名道姓地报"第几号、哪个方向"）。
struct ServiceChannelMatch {
    bool matched = false;
    const char* kind = "req";  // "req" / "resp"
    size_t slot = 0;
};

/// 判断通道名是否正好是某条服务在槽位 [0, max_clients) 上的 req/resp 通道名。
///
/// 为什么是"派生名"而不是"服务名 == 通道名"：`keel.ch.<channel>` 与
/// `keel.ch.svc.<service>.req.<i>` 是两个不同的段名，服务名本身**永远不会**与通道名
/// 撞；真正会撞的是"把服务通道名当普通通道声明"。`wake.<i>` 是命名信号量
/// （/dev/shm/sem.keel.sem.*），与段名不共用一个前缀，撞不上，故不参与本判定。
inline ServiceChannelMatch MatchServiceChannel(const std::string& channel_name,
                                               const ServiceSpec& service) {
    ServiceChannelMatch match;
    const std::string channel = NormalizedShmName(channel_name);
    const std::string prefix = NormalizedShmName("svc." + service.name + ".");
    if (channel.size() <= prefix.size() || channel.compare(0, prefix.size(), prefix) != 0) {
        return match;
    }
    const std::string rest = channel.substr(prefix.size());
    const char* const kinds[] = {"req", "resp"};
    for (const char* kind : kinds) {
        const std::string head = std::string(kind) + ".";
        if (rest.size() <= head.size() || rest.compare(0, head.size(), head) != 0) {
            continue;
        }
        const std::string digits = rest.substr(head.size());
        if (digits.size() > 20) {  // size_t 最多 20 位十进制，再长必然是别的名字
            continue;
        }
        if (digits.size() > 1 && digits[0] == '0') {
            // 前导零不是派生名：服务建的是 "svc.pose.req.0"，而 "svc.pose.req.00"
            // 在 /dev/shm 里是另一条段（"keel.ch.svc.pose.req.00"）。把它判成撞名
            // 会让一张本来能跑的图拒绝启动——校验的误报同样要修。
            continue;
        }
        size_t slot = 0;
        bool numeric = true;
        for (const char c : digits) {
            if (c < '0' || c > '9') {
                numeric = false;
                break;
            }
            const size_t digit = static_cast<size_t>(c - '0');
            if (slot > (std::numeric_limits<size_t>::max() - digit) / 10) {
                numeric = false;  // 溢出：按"不是槽位号"处理
                break;
            }
            slot = slot * 10 + digit;
        }
        if (numeric && slot < service.max_clients) {
            match.matched = true;
            match.kind = kind;
            match.slot = slot;
            return match;
        }
    }
    return match;
}

inline double CoreUtilization(const GraphSpec& graph, const std::string& process) {
    double total = 0.0;
    for (const ComponentSpec& component : graph.components) {
        if (component.process != process) {
            continue;
        }
        if (!(component.period_ms > 0.0)) {
            continue;  // E_INVALID_TIMING 已拒绝，避免 inf/NaN
        }
        const double wcet_us = component.wcet_us > 0.0 ? component.wcet_us : 0.0;
        total += wcet_us / (component.period_ms * 1000.0);
    }
    return total;
}

// ---------------------------------------------------------------- 执行器：层 1 校验

namespace detail {

/// 核号列表的文本形式：[2, 3] -> "2、3"。诊断里要说清是哪几个核越界/冲突。
inline std::string CoreList(const std::vector<int>& cores) {
    std::vector<std::string> items;
    items.reserve(cores.size());
    for (int core : cores) {
        items.push_back(std::to_string(core));
    }
    return Join(items, "、");
}

/// 执行器名 → 下标（首次声明）。重名由 E_EXECUTOR_DUPLICATE 单独拒绝。
inline std::map<std::string, size_t> ExecutorIndex(const std::vector<ExecutorSpec>& executors) {
    std::map<std::string, size_t> index;
    for (size_t i = 0; i < executors.size(); ++i) {
        index.emplace(executors[i].name, i);
    }
    return index;
}

}  // namespace detail

inline std::vector<Diagnostic> ValidateExecutors(const GraphSpec& graph,
                                                 const std::vector<ExecutorSpec>& executors) {
    std::vector<Diagnostic> diagnostics;
    const std::map<std::string, size_t> index = detail::ExecutorIndex(executors);

    std::vector<std::string> available_names;
    available_names.reserve(executors.size());
    for (const ExecutorSpec& executor : executors) {
        available_names.push_back(executor.name);
    }
    const std::string available =
        available_names.empty() ? "（无）" : detail::Join(available_names, "、");

    // ---- a. 单个执行器：名字 / 类型 / 策略 / 取值范围 / 核号静态合法性 ---------
    for (size_t i = 0; i < executors.size(); ++i) {
        const ExecutorSpec& executor = executors[i];
        const std::string label = "执行器 \"" + executor.name + "\"";

        if (executor.name.empty()) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_NAME", "第 " + std::to_string(i + 1) +
                                       " 个执行器的名字为空：component_executor 用名字引用执行器，"
                                       "空名字谁都指不到"));
        } else {
            const auto inserted = index.find(executor.name);
            if (inserted != index.end() && inserted->second != i) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_DUPLICATE",
                    label + " 与第 " + std::to_string(inserted->second + 1) + " 个执行器重名（第 " +
                        std::to_string(i + 1) +
                        " 项）；一个执行器名只能声明一次，否则 component_executor 指向哪一套"
                        "参数取决于遍历顺序"));
            }
        }

        if (!IsValidExecutorType(executor.type)) {
            diagnostics.push_back(
                detail::Error("E_EXECUTOR_TYPE", label + " 的 type=\"" + executor.type +
                                                     "\" 非法：只能是 thread / isolated / pool"));
        }

        const bool policy_ok = IsValidSchedulePolicy(executor.policy);
        if (!policy_ok) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_POLICY", label + " 的 policy=\"" + executor.policy +
                                         "\" 非法：只能是 other / fifo / rr / deadline"));
        }
        if (!IsValidOverrunPolicy(executor.overrun_policy)) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_OVERRUN", label + " 的 overrun_policy=\"" + executor.overrun_policy +
                                          "\" 非法：只能是 count / report / abort"));
        }
        if (!IsValidPollMode(executor.poll_mode)) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_POLL", label + " 的 poll_mode=\"" + executor.poll_mode +
                                       "\" 非法：只能是 adaptive / block / spin"));
        } else if (executor.type == "pool" && executor.poll_mode == "spin") {
            diagnostics.push_back(detail::Error(
                "E_POOL_SPIN", label + " 是 pool，禁止 poll_mode: spin（忙等）"));
        } else if (executor.policy == "other") {
            // SCHED_OTHER 下 sched_priority 必须为 0；写个 85 不是"以后再改策略"，
            // 而是"我以为它有实时优先级"——运行期 pthread_setschedparam 会直接 EINVAL。
            if (executor.priority != 0) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_PRIORITY",
                    label + " 的 policy=other 但 priority=" + std::to_string(executor.priority) +
                        "：SCHED_OTHER 的 sched_priority 必须为 0（要实时优先级就把 policy "
                        "写成 fifo / rr / deadline）"));
            }
        } else if (executor.policy == "deadline") {
            // DL 没有 sched_priority：内核 __checkparam_dl 对非零值直接 EINVAL。
            // 写 priority 的人多半以为「DL 也需要优先级」——那是 fifo/rr 的语义。
            if (executor.priority != 0) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_PRIORITY",
                    label + " 的 policy=deadline 但 priority=" + std::to_string(executor.priority) +
                        "：SCHED_DEADLINE 没有 sched_priority（内核要求 0，非零直接 "
                        "EINVAL），带宽请用 deadline_runtime_ns / deadline_period_ns 声明"));
            }
        } else if (executor.priority < kMinRealtimePriority ||
                   executor.priority > kMaxRealtimePriority) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_PRIORITY",
                label + " 的 policy=" + executor.policy + " 要求 priority 落在 [" +
                    std::to_string(kMinRealtimePriority) + ", " +
                    std::to_string(kMaxRealtimePriority) + "]，实际是 " +
                    std::to_string(executor.priority) +
                    "；0 不是「低优先级」，而是「没设优先级」（pthread_setschedparam 会 EINVAL）"));
        }

        if (executor.nice < kMinNice || executor.nice > kMaxNice) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_NICE", label + " 的 nice=" + std::to_string(executor.nice) +
                                       " 超出内核允许的 [" + std::to_string(kMinNice) + ", " +
                                       std::to_string(kMaxNice) + "]：setpriority 会 EINVAL"));
        } else if (executor.nice != 0 && IsRealtimePolicy(executor.policy)) {
            // nice 是 CFS（SCHED_OTHER）的权重；实时类按调度类选队，完全不看它。
            // 两个字段同时写不是"更细致的调优"，而是作者相信 nice 会生效——静默
            // 丢掉它就是让部署图说谎。所以判**错误**而不是警告（与 E_EXECUTOR_PRIORITY
            // 把 other + 非零 priority 判成错误是同一条约定）。
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_NICE_CONFLICT",
                label + " 的 policy=" + executor.policy +
                    " 与 nice=" + std::to_string(executor.nice) +
                    " 矛盾：nice 是 SCHED_OTHER（CFS）的权重，实时类（fifo/rr/deadline）按调度类"
                    "分派、根本不看 nice。删掉 nice（0 = 不改），或把 policy 改成 other"));
        }

        // ---- DL 的带宽声明 ----------------------------------------------------
        // 三条判据，全部是「内核一定会拒」的确定性错误（不是环境限制）：
        //   runtime/period 缺失（0）     -> EINVAL（__checkparam_dl 要求两者非 0）
        //   runtime > period             -> EINVAL
        //   runtime < 1024 ns            -> EINVAL（内核的固定粒度，实测边界）
        // period 的宿主上下限（100 µs .. 4 s）**不在这里判**：那是 sysctl，属于
        // Build 期（E_EXECUTOR_DEADLINE_PERIOD_RANGE），见文件头的"校验分两层"。
        if (executor.policy == "deadline") {
            if (executor.deadline_runtime_ns == 0 || executor.deadline_period_ns == 0) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_DEADLINE",
                    label +
                        " 的 policy=deadline 必须同时声明 deadline_runtime_ns 与 "
                        "deadline_period_ns（都 > 0，单位纳秒），实际是 runtime=" +
                        std::to_string(executor.deadline_runtime_ns) +
                        " period=" + std::to_string(executor.deadline_period_ns) +
                        "：DL 的带宽就是 runtime/period，0 会被内核当「没声明」直接 EINVAL"));
            } else if (executor.deadline_runtime_ns > executor.deadline_period_ns) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_DEADLINE",
                    label +
                        " 的 deadline_runtime_ns=" + std::to_string(executor.deadline_runtime_ns) +
                        " 大于 deadline_period_ns=" + std::to_string(executor.deadline_period_ns) +
                        "：内核要求 runtime <= deadline（本实现取 deadline = period），"
                        "sched_setattr 会返回 EINVAL。带宽比例是 runtime/period，不会超过 100%"));
            } else if (executor.deadline_runtime_ns < kMinDeadlineRuntimeNs) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_DEADLINE",
                    label +
                        " 的 deadline_runtime_ns=" + std::to_string(executor.deadline_runtime_ns) +
                        " 低于内核下限 " + std::to_string(kMinDeadlineRuntimeNs) +
                        " ns（`__checkparam_dl` 的固定粒度，实测 1023 拒 / 1024 过，"
                        "与 period 无关）：sched_setattr 会返回 EINVAL"));
            }
        } else if (executor.deadline_runtime_ns != 0 || executor.deadline_period_ns != 0) {
            // 与 fifo + nice 同一条约定：写了却不生效的字段等于让部署图说谎。
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_DEADLINE_CONFLICT",
                label + " 的 policy=" + executor.policy + " 却声明了 deadline_runtime_ns=" +
                    std::to_string(executor.deadline_runtime_ns) +
                    " / deadline_period_ns=" + std::to_string(executor.deadline_period_ns) +
                    "：这两个字段只对 policy=deadline（SCHED_DEADLINE）有效，别的策略下"
                    "它们不会生效。把 policy 改成 deadline，或删掉这两个字段（0 = 不声明）"));
        }

        if (executor.stack_kb != 0 &&
            (executor.stack_kb < kMinExecutorStackKb || executor.stack_kb > kMaxExecutorStackKb)) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_STACK",
                label + " 的 stack_kb=" + std::to_string(executor.stack_kb) + " 超出 [" +
                    std::to_string(kMinExecutorStackKb) + ", " +
                    std::to_string(kMaxExecutorStackKb) +
                    "] KiB 范围：小于 PTHREAD_STACK_MIN 线程创建直接失败，大于 1 GiB 必然是"
                    "笔误（0 表示用平台默认栈）"));
        }

        std::set<int> seen_cores;
        std::vector<int> duplicated;
        for (int core : executor.cores) {
            if (core < 0 || core >= kMaxCoreIndex) {
                diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_CORE_INVALID",
                    label + " 的核号 " + std::to_string(core) + " 非法：必须在 [0, " +
                        std::to_string(kMaxCoreIndex - 1) +
                        "] 内（核号从 0 起；-1 不是「不绑核」，不绑核请留空 cores）"));
            }
            if (!seen_cores.insert(core).second &&
                std::find(duplicated.begin(), duplicated.end(), core) == duplicated.end()) {
                duplicated.push_back(core);
            }
        }
        if (!duplicated.empty()) {
            diagnostics.push_back(
                detail::Error("E_EXECUTOR_CORE_DUPLICATE",
                              label + " 的 cores 里重复列了核 " + detail::CoreList(duplicated) +
                                  "：重复项会让轮转绑核的命中顺序依赖列表长度，请删掉重复的核号"));
        }

        // 类型与核数的关系。"isolated" 必须恰好一颗核（隔离单核才有意义），
        // "thread" 最多一颗（多颗是池的语义，Scheduler 侧无法表达"任选其一"）。
        if (executor.type == "isolated" && executor.cores.size() != 1) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_CORES",
                label + " 是 isolated 但声明了 " + std::to_string(executor.cores.size()) +
                    " 个核（" + (executor.cores.empty() ? "空" : detail::CoreList(executor.cores)) +
                    "）：isolated 的含义是独占**一颗**核，请只写一个，或用 type: pool"));
        }
        if (executor.type == "thread" && executor.cores.size() > 1) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_CORES",
                label + " 是 thread 但声明了 " + std::to_string(executor.cores.size()) + " 个核（" +
                    detail::CoreList(executor.cores) +
                    "）：thread 是「每组件一条线程、绑一颗核」，要多核请用 type: pool"));
        }
    }

    // ---- b. 跨执行器：核冲突 ---------------------------------------------------
    // 判据：一个核被 >= 2 个执行器绑定，且其中至少一个是 isolated。
    // isolated 的全部价值是"这颗核只跑我"，所以哪怕对方是 thread/pool 也算冲突；
    // 而两个 thread 共用一颗核是合法的（内核会分时），不报错。
    std::map<int, std::vector<size_t>> by_core;  // 核号 -> 绑定它的执行器下标
    for (size_t i = 0; i < executors.size(); ++i) {
        std::set<int> unique;
        for (int core : executors[i].cores) {
            if (unique.insert(core).second) {
                by_core[core].push_back(i);
            }
        }
    }
    for (const auto& entry : by_core) {
        const std::vector<size_t>& owners = entry.second;
        if (owners.size() < 2) {
            continue;
        }
        const bool has_isolated = std::any_of(owners.begin(), owners.end(), [&](size_t i) {
            return executors[i].type == "isolated";
        });
        if (!has_isolated) {
            continue;
        }
        std::vector<std::string> described;
        described.reserve(owners.size());
        for (size_t owner : owners) {
            described.push_back("\"" + executors[owner].name + "\"（" + executors[owner].type +
                                "）");
        }
        diagnostics.push_back(
            detail::Error("E_EXECUTOR_CORE_CONFLICT",
                          "核 " + std::to_string(entry.first) + " 被多个执行器同时绑定：" +
                              detail::Join(described, "、") +
                              "；isolated 要求独占这颗核，与别的执行器重叠时隔离性不成立"
                              "（拆开核号，或把 isolated 改成 thread）"));
    }

    // ---- c. 引用：component_executor ------------------------------------------
    std::set<std::string> component_names;
    for (const ComponentSpec& component : graph.components) {
        component_names.insert(component.name);
    }
    std::map<std::string, size_t> referenced;  // 执行器名 -> 引用它的组件数
    for (const auto& entry : graph.component_executor) {
        if (component_names.find(entry.first) == component_names.end()) {
            diagnostics.push_back(
                detail::Error("E_EXECUTOR_UNKNOWN_COMPONENT",
                              "component_executor 里的 \"" + entry.first + "\" 不是图里的组件" +
                                  "（它引用的执行器是 \"" + entry.second +
                                  "\"）；组件名必须与 components 里的 name 逐字一致"));
            continue;
        }
        if (entry.second.empty()) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_UNKNOWN",
                "组件 \"" + entry.first + "\" 的执行器名为空；可用执行器：" + available));
            continue;
        }
        if (index.find(entry.second) == index.end()) {
            diagnostics.push_back(detail::Error(
                "E_EXECUTOR_UNKNOWN", "组件 \"" + entry.first + "\" 引用了不存在的执行器 \"" +
                                          entry.second + "\"；可用执行器：" + available));
            continue;
        }
        ++referenced[entry.second];
    }

    // ---- d. 警告：执行器没人用 -------------------------------------------------
    for (size_t i = 0; i < executors.size(); ++i) {
        const ExecutorSpec& executor = executors[i];
        if (executor.name.empty()) {
            continue;  // E_EXECUTOR_NAME 已拒绝，不重复报
        }
        const auto owner = index.find(executor.name);
        if (owner == index.end() || owner->second != i) {
            continue;  // 重名只对首次声明报一次
        }
        if (referenced.find(executor.name) != referenced.end()) {
            continue;
        }
        diagnostics.push_back(detail::Warning(
            "W_EXECUTOR_UNUSED", "执行器 \"" + executor.name +
                                     "\" 没有任何组件引用：它的绑核/策略参数不会生效（写 "
                                     "component_executor 或删掉它）"));
    }

    return diagnostics;
}

namespace detail {

/// 执行器给"第 ordinal 条线程"分配的核，见 ScheduleBinding 上方的选核规则。
inline int SelectCore(const ExecutorSpec& executor, size_t ordinal) {
    if (executor.cores.empty()) {
        return -1;
    }
    if (executor.type == "pool" && executor.cores.size() > 1) {
        return executor.cores[ordinal % executor.cores.size()];
    }
    return executor.cores.front();
}

}  // namespace detail

inline ExecutorPlan BuildExecutorPlan(const GraphSpec& graph, const ExecutorHost& host) {
    ExecutorPlan plan;
    const std::map<std::string, size_t> index = detail::ExecutorIndex(graph.executors);
    std::vector<size_t> assigned(graph.executors.size(), 0);  // 每个执行器已分出的线程数

    plan.bindings.reserve(graph.components.size());
    uint64_t tt_cursor_ns = 0;
    for (const ComponentSpec& component : graph.components) {
        ScheduleBinding binding;
        binding.component = component.name;
        // period_ms > 0 由 E_INVALID_TIMING 保证；这里仍然守一次，避免有人跳过
        // Validate 直接调 Build 时拿到 inf。
        binding.rate_hz = component.period_ms > 0.0 ? 1000.0 / component.period_ms : 1000.0;
        binding.wcet_us = component.wcet_us > 0.0 ? component.wcet_us : 0.0;

        const auto mapped = graph.component_executor.find(component.name);
        if (mapped != graph.component_executor.end()) {
            const auto found = index.find(mapped->second);
            if (found != index.end()) {
                const ExecutorSpec& executor = graph.executors[found->second];
                binding.executor = executor.name;
                binding.executor_index = found->second;
                binding.core = detail::SelectCore(executor, assigned[found->second]);
                ++assigned[found->second];
                // 未知策略保持 kOther（E_EXECUTOR_POLICY 已经报过，不在这里改写结论）；
                // priority 跟着**解析结果**走而不是跟着原字符串，避免"policy 非法但
                // priority 非 0"这种自相矛盾的绑定流到映射层。
                if (!ParsePolicy(executor.policy, &binding.policy)) {
                    binding.policy = SchedulePolicy::kOther;
                }
                // other/deadline 的 sched_priority 恒为 0（前者由内核要求，后者根本没有
                // 优先级）；fifo/rr 取执行器的值。
                binding.priority = (binding.policy == SchedulePolicy::kOther ||
                                    binding.policy == SchedulePolicy::kDeadline)
                                       ? 0
                                       : executor.priority;
                // DL 的带宽声明只在 deadline 下流下去：其它策略即使写了（Validates 报
                // E_EXECUTOR_DEADLINE_CONFLICT）也不能出现在绑定里，否则映射层会把一个
                // 不会生效的字段当成生效的。
                if (binding.policy == SchedulePolicy::kDeadline) {
                    binding.deadline_runtime_ns = executor.deadline_runtime_ns;
                    binding.deadline_period_ns = executor.deadline_period_ns;
                }
                binding.nice = executor.nice;
                binding.stack_kb = executor.stack_kb;
                binding.overrun_policy = executor.overrun_policy;
                binding.poll_mode = executor.poll_mode;
            }
        }
        if (ComponentIsTt(component)) {
            binding.slot_offset_ns = tt_cursor_ns;
            const uint64_t slot_ns = static_cast<uint64_t>(
                (component.wcet_us > 0.0 ? component.wcet_us : 100.0) * 1000.0);
            tt_cursor_ns += slot_ns == 0 ? 100000ull : slot_ns;
        }
        plan.bindings.push_back(std::move(binding));
    }

    // ---- 层 2 之一：核号是否真的存在 ------------------------------------------
    if (host.core_count > 0) {
        for (const ExecutorSpec& executor : graph.executors) {
            std::vector<int> out_of_range;
            for (int core : executor.cores) {
                if (core < 0 || static_cast<size_t>(core) >= host.core_count) {
                    out_of_range.push_back(core);
                }
            }
            if (out_of_range.empty()) {
                continue;
            }
            plan.diagnostics.push_back(detail::Error(
                "E_EXECUTOR_CORE_OUT_OF_RANGE",
                "执行器 \"" + executor.name + "\" 绑定的核 " + detail::CoreList(out_of_range) +
                    " 不存在：宿主逻辑核数是 " + std::to_string(host.core_count) +
                    "，合法核号是 [0, " + std::to_string(host.core_count - 1) +
                    "]（这条只能在 Build 期查：核数是运行期信息，Validate 时不知道这张图"
                    "将来跑在哪台机器上）"));
        }
    }

    // ---- 层 2 之二：无特权进程请求实时策略 -------------------------------------
    if (!host.privileged) {
        for (const ExecutorSpec& executor : graph.executors) {
            if (!IsRealtimePolicy(executor.policy)) {
                continue;
            }
            if (executor.policy != "deadline" && (executor.priority < kMinRealtimePriority ||
                                                  executor.priority > kMaxRealtimePriority)) {
                continue;  // 优先级非法已由 E_EXECUTOR_PRIORITY 拒绝（错误优先于警告）
            }
            const bool deadline = executor.policy == "deadline";
            std::string message = "执行器 \"" + executor.name + "\" 请求 policy=" + executor.policy;
            if (deadline) {
                message += "（runtime=" + std::to_string(executor.deadline_runtime_ns) +
                           " ns / period=" + std::to_string(executor.deadline_period_ns) + " ns）";
            } else {
                message += " priority=" + std::to_string(executor.priority);
            }
            message +=
                "，但当前进程没有 CAP_SYS_NICE（不是 root）："
                "线程保持 SCHED_OTHER 运行——这不是错误，实时性达不到而已"
                "（要让请求生效，用 root 或给二进制 setcap cap_sys_nice+ep）";
            if (deadline) {
                message += "；DL 只认 CAP_SYS_NICE，RLIMIT_RTPRIO 对它无效";
            }
            plan.diagnostics.push_back(detail::Warning("W_EXECUTOR_FIFO_UNPRIVILEGED", message));
        }
    }

    // ---- 层 2 之三：DL 的 period 是否落在宿主允许的区间 -----------------------
    if (host.deadline_period_min_ns > 0 || host.deadline_period_max_ns > 0) {
        for (const ExecutorSpec& executor : graph.executors) {
            if (executor.policy != "deadline" || executor.deadline_period_ns == 0) {
                continue;
            }
            const uint64_t period = executor.deadline_period_ns;
            if ((host.deadline_period_min_ns > 0 && period < host.deadline_period_min_ns) ||
                (host.deadline_period_max_ns > 0 && period > host.deadline_period_max_ns)) {
                plan.diagnostics.push_back(detail::Error(
                    "E_EXECUTOR_DEADLINE_PERIOD_RANGE",
                    "执行器 \"" + executor.name +
                        "\" 的 deadline_period_ns=" + std::to_string(period) + " 超出宿主允许的 [" +
                        std::to_string(host.deadline_period_min_ns) + ", " +
                        std::to_string(host.deadline_period_max_ns) +
                        "] ns（读自 /proc/sys/kernel/sched_deadline_period_{min,max}_us，"
                        "默认 100 µs .. 4 s）：sched_setattr 会返回 EINVAL。这条只能在 "
                        "Build 期查——那两个 sysctl 是宿主可调的"));
            }
        }
    }

    // ---- 层 2 之四：同一颗核上的 DL 带宽是否超过 100% -------------------------
    //
    // 内核**不会**因此拒绝：DL 的准入分母是 root domain 的全部 CPU
    // （0.95 × CPU 数），所以两颗核上各 100% 也能过。但一颗核上两个 DL 线程各
    // 60% 时，CBS 无论如何排不出这个时间表——保证在这颗核上不成立，会稳定丢周期。
    // 判据说到底是「runtime 是上界而不是需求」，所以只警告不拒绝（见 docs/66 §11.3）。
    {
        std::map<int, double> bandwidth_by_core;  // 核号 -> Σ(runtime/period)
        std::map<int, std::vector<std::string>> owners_by_core;
        for (const ScheduleBinding& binding : plan.bindings) {
            if (binding.policy != SchedulePolicy::kDeadline || binding.core < 0 ||
                binding.deadline_period_ns == 0) {
                continue;  // 未绑核的 DL 线程不知道会落哪颗核：不猜
            }
            const double bandwidth = static_cast<double>(binding.deadline_runtime_ns) /
                                     static_cast<double>(binding.deadline_period_ns);
            bandwidth_by_core[binding.core] += bandwidth;
            owners_by_core[binding.core].push_back(binding.component);
        }
        for (const auto& entry : bandwidth_by_core) {
            if (entry.second <= 1.0) {
                continue;
            }
            char ratio[32];
            std::snprintf(ratio, sizeof(ratio), "%.1f%%", entry.second * 100.0);
            const std::vector<std::string>& owners = owners_by_core[entry.first];
            plan.diagnostics.push_back(detail::Warning(
                "W_EXECUTOR_DEADLINE_CORE_BW",
                "核 " + std::to_string(entry.first) + " 上的 DL 带宽之和是 " + ratio +
                    "（超过 100%）：" + detail::Join(owners, "、") +
                    "。内核会准入（它的分母是 root domain 的 0.95 × CPU 数，不是单核），"
                    "但一颗核上排不下这么多带宽——这些线程不再有「每周期拿到 runtime」的"
                    "保证。runtime 是最坏占用，不是需求：要么把它们拆到不同核，要么承认"
                    "这里只是「尽力而为」"));
        }
    }

    return plan;
}

inline std::map<std::string, size_t> ExecutorThreadCounts(const GraphSpec& graph) {
    const std::map<std::string, size_t> index = detail::ExecutorIndex(graph.executors);
    std::map<std::string, size_t> counts;
    for (const ExecutorSpec& executor : graph.executors) {
        counts.emplace(executor.name, 0);
    }
    for (const auto& entry : graph.component_executor) {
        const auto found = index.find(entry.second);
        if (found != index.end()) {
            ++counts[graph.executors[found->second].name];
        }
    }
    return counts;
}

inline size_t ExecutorStackBytes(const GraphSpec& graph, size_t default_stack_kb) {
    const std::map<std::string, size_t> counts = ExecutorThreadCounts(graph);
    const std::map<std::string, size_t> index = detail::ExecutorIndex(graph.executors);
    size_t total = 0;
    for (size_t i = 0; i < graph.executors.size(); ++i) {
        const ExecutorSpec& executor = graph.executors[i];
        const auto owner = index.find(executor.name);
        if (owner == index.end() || owner->second != i) {
            continue;  // 重名只算一次（E_EXECUTOR_DUPLICATE 已拒绝）
        }
        const auto count = counts.find(executor.name);
        if (count == counts.end() || count->second == 0) {
            continue;  // 没有线程就没有栈
        }
        const size_t stack_kb = executor.stack_kb == 0 ? default_stack_kb : executor.stack_kb;
        total = detail::SaturatingAdd(total, detail::SaturatingMul(stack_kb, count->second));
    }
    // KiB -> 字节。饱和处理：这张图已经大到没有意义，不该在这里回绕成小数。
    return detail::SaturatingMul(total, 1024);
}

inline std::vector<Diagnostic> Validate(const GraphSpec& graph) {
    std::vector<Diagnostic> diagnostics;

    if (graph.watchdog.enabled && graph.watchdog.timeout_ns == 0) {
        diagnostics.push_back(detail::Error(
            "E_WATCHDOG_TIMEOUT",
            "watchdog 已启用但 timeout_ns=0：每个组件第一次检查都会被当成超期。"
            "timeout_ns 必须是正的纳秒数；不需要看门狗时不要启用它"));
    }

    // ---- 1. 通道表：重名与索引 ------------------------------------------------
    std::map<std::string, size_t> channel_index;  // 通道名 -> channels 下标（取首次声明）
    for (size_t i = 0; i < graph.channels.size(); ++i) {
        const ChannelSpec& channel = graph.channels[i];
        const auto inserted = channel_index.emplace(channel.name, i);
        if (!inserted.second) {
            diagnostics.push_back(detail::Error(
                "E_DUPLICATE_CHANNEL", "通道 \"" + channel.name + "\" 被重复声明（第 " +
                                           std::to_string(inserted.first->second + 1) + " 项与第 " +
                                           std::to_string(i + 1) +
                                           " 项）；一个通道只能有一条规格"));
        }
        // 建段参数：Publisher::Create / Subscriber::Open 对这几项直接拒绝
        // （channel.h），必须在加载期拦住，否则错误会推迟到 Build/Open 才出现。
        if (channel.payload_bytes == 0) {
            diagnostics.push_back(detail::Error(
                "E_INVALID_PAYLOAD",
                "通道 \"" + channel.name + "\" 的 payload_bytes=0 非法：数据面建不出零尺寸的槽"));
        }
        // 帧认证：模式本身 + 与 16 位长度字段的相容性 + 降级档告警。校验在**加载期**
        // 完成，所以"图里写了 mac64 却建不出段"不会拖到 Build/Open 才暴露。
        if (!IsValidAuthMode(channel.auth)) {
            diagnostics.push_back(detail::Error(
                "E_AUTH_MODE_INVALID",
                "通道 \"" + channel.name +
                    "\" 的 auth=" + std::to_string(static_cast<int>(channel.auth)) +
                    " 不是 none/mac32/mac64 之一；未知模式不会被降级成 none（那等于悄悄"
                    "关掉认证），必须在图里改成三选一"));
        } else if (channel.auth != AuthMode::kNone) {
            // e2e 帧头只有 16 位 length：更大的载荷连帧都拼不出来（数据面的
            // Publisher::Create 会拒绝），必须在加载期指名。
            if (channel.payload_bytes > kAuthMaxPayloadBytes) {
                diagnostics.push_back(detail::Error(
                    "E_AUTH_PAYLOAD_TOO_LARGE",
                    "通道 \"" + channel.name + "\" 的 auth=" + AuthModeName(channel.auth) +
                        " 要求 payload_bytes <= " + std::to_string(kAuthMaxPayloadBytes) +
                        "（认证帧的 length 字段是 16 位），实际 " +
                        std::to_string(channel.payload_bytes) +
                        "；请拆分载荷，或这条通道改用 auth: none"));
            }
            if (channel.auth == AuthMode::kMac32) {
                diagnostics.push_back(detail::Warning(
                    "W_AUTH_MAC32_WEAK",
                    "通道 \"" + channel.name +
                        "\" 使用 auth: mac32（4 B 标签）：伪造成功率约 2^-32，且没有 key id/"
                        "轮换。它省下的 4 B 带宽换不到性能（截断是免费的，见 docs/62 §6）；"
                        "除非链路带宽是硬约束，否则建议 mac64"));
            }
        }
        if (channel.history == 0) {
            diagnostics.push_back(
                detail::Error("E_INVALID_HISTORY",
                              "通道 \"" + channel.name + "\" 的 history=0 非法：至少要保留一帧"));
        } else if (RoundUpPow2(channel.history) == 0) {
            diagnostics.push_back(detail::Error(
                "E_INVALID_HISTORY",
                "通道 \"" + channel.name + "\" 的 history=" + std::to_string(channel.history) +
                    " 太大：无法向上取整到 2 的幂（数据面要求环深是 2 的幂）"));
        }
        // 完整性开关：枚举非法值不降级成 off（与 E_AUTH_MODE_INVALID 同一条约定）。
        // 取值本身没有额外约束——CRC 数组在段尾，槽位大小不变，不触发载荷上限。
        if (!IsValidIntegrity(channel.integrity)) {
            diagnostics.push_back(detail::Error(
                "E_INTEGRITY_MODE_INVALID",
                "通道 \"" + channel.name +
                    "\" 的 integrity=" + std::to_string(static_cast<int>(channel.integrity)) +
                    " 不是 off/on 之一；未知取值不会被降级成 off（那等于悄悄关掉槽位校验），"
                    "必须在图里改成二选一"));
        }
        // 类型标识：要么完全没写（不参与类型校验），要么三项齐全且与 payload 一致。
        if (!channel.type.empty() && !channel.type.valid()) {
            diagnostics.push_back(detail::Error(
                "E_TYPE_INVALID", "通道 \"" + channel.name +
                                      "\" 的 type 只填了一部分：layout_hash=" +
                                      detail::Hex64(channel.type.layout_hash) +
                                      " size=" + std::to_string(channel.type.size) + " name=\"" +
                                      channel.type.name + "\"；三项必须同时给出"));
        } else if (channel.type.valid() && channel.payload_bytes != channel.type.size) {
            diagnostics.push_back(detail::Error(
                "E_TYPE_SIZE_MISMATCH",
                "通道 \"" + channel.name +
                    "\" 的 payload_bytes=" + std::to_string(channel.payload_bytes) + " 与 type \"" +
                    channel.type.name + "\" 的 size=" + std::to_string(channel.type.size) +
                    " 不一致：槽位大小就是消息大小，二者必须是同一个数（用 context.h 的 "
                    "SetChannelType 一次写入）"));
        }
    }
    // ---- 2. 引用检查 + 发布者/订阅者索引 --------------------------------------
    std::map<std::string, std::vector<size_t>> publishers;  // 通道名 -> 组件下标
    std::map<std::string, std::vector<size_t>> consumers;

    // 组件声明的期望类型：与通道声明的类型逐字段比对（名字/哈希/尺寸）。
    // 只校验 inputs/outputs 中列出的通道；其余声明由下一条 E_TYPE_UNKNOWN_PORT 报告。
    const auto check_expected_types = [&](const ComponentSpec& component,
                                          const std::map<std::string, TypeId>& declared,
                                          const std::vector<std::string>& ports,
                                          const char* direction) {
        for (const auto& entry : declared) {
            const std::string& name = entry.first;
            const TypeId& expected = entry.second;
            const auto channel_it = channel_index.find(name);
            if (channel_it == channel_index.end()) {
                diagnostics.push_back(detail::Error(
                    "E_UNKNOWN_CHANNEL", "组件 \"" + component.name + "\" 的" + direction +
                                             "类型声明引用了未声明的通道 \"" + name + "\""));
                continue;
            }
            if (std::find(ports.begin(), ports.end(), name) == ports.end()) {
                diagnostics.push_back(detail::Error(
                    "E_TYPE_UNKNOWN_PORT", "组件 \"" + component.name + "\" 的" + direction +
                                               "类型声明包含通道 \"" + name +
                                               "\"，但它不在该组件的" + direction + "列表里"));
                continue;
            }
            if (!expected.valid()) {
                diagnostics.push_back(detail::Error(
                    "E_TYPE_INVALID",
                    "组件 \"" + component.name + "\" 对通道 \"" + name + "\" 的" + direction +
                        "类型只填了一部分：layout_hash=" + detail::Hex64(expected.layout_hash) +
                        " size=" + std::to_string(expected.size) + " name=\"" + expected.name +
                        "\"；三项必须同时给出"));
                continue;
            }
            const ChannelSpec& channel = graph.channels[channel_it->second];
            if (!channel.type.valid()) {
                diagnostics.push_back(detail::Error(
                    "E_TYPE_UNDECLARED", "组件 \"" + component.name + "\" 声明了" + direction +
                                             "通道 \"" + name + "\" 的期望类型 \"" + expected.name +
                                             "\"，但通道本身没有声明 type，无法在加载期校验"));
                continue;
            }
            if (expected.layout_hash != channel.type.layout_hash ||
                expected.size != channel.type.size) {
                diagnostics.push_back(detail::Error(
                    "E_TYPE_MISMATCH",
                    "通道 \"" + name + "\" 的类型与组件 \"" + component.name + "\" 的" + direction +
                        "期望不一致：通道是 \"" + channel.type.name +
                        "\"（size=" + std::to_string(channel.type.size) + " layout_hash=" +
                        detail::Hex64(channel.type.layout_hash) + "），组件期望 \"" +
                        expected.name + "\"（size=" + std::to_string(expected.size) +
                        " layout_hash=" + detail::Hex64(expected.layout_hash) + "）"));
            }
        }
    };

    // 另一半：通道声明了类型、组件没声明期望类型。不是错误（允许按原始字节访问），
    // 但要明确告诉用户"这一端的类型没有被校验"，避免把"没报错"误当成"类型对得上"。
    const auto warn_unchecked_types =
        [&](const ComponentSpec& component, const std::map<std::string, TypeId>& declared,
            const std::vector<std::string>& ports, const char* direction) {
            std::set<std::string> seen;
            for (const std::string& name : ports) {
                if (!seen.insert(name).second) {
                    continue;
                }
                const auto channel_it = channel_index.find(name);
                if (channel_it == channel_index.end() ||
                    !graph.channels[channel_it->second].type.valid()) {
                    continue;
                }
                if (declared.find(name) != declared.end()) {
                    continue;
                }
                diagnostics.push_back(detail::Warning(
                    "W_TYPE_UNCHECKED", "通道 \"" + name + "\" 声明了类型 \"" +
                                            graph.channels[channel_it->second].type.name +
                                            "\"，但组件 \"" + component.name + "\" 没有声明" +
                                            direction + "期望类型：这一端的类型兼容性未被校验"));
            }
        };

    for (size_t ci = 0; ci < graph.components.size(); ++ci) {
        const ComponentSpec& component = graph.components[ci];
        std::set<std::string> declared_outputs;
        for (const std::string& name : component.outputs) {
            if (channel_index.find(name) == channel_index.end()) {
                diagnostics.push_back(detail::Error(
                    "E_UNKNOWN_CHANNEL", "组件 \"" + component.name + "\" 的输出通道 \"" + name +
                                             "\" 未在 channels 中声明"));
                continue;
            }
            if (!declared_outputs.insert(name).second) {
                continue;  // 同一组件重复写同一条输出只算一次
            }
            publishers[name].push_back(ci);
        }
        std::set<std::string> declared_inputs;
        for (const std::string& name : component.inputs) {
            if (channel_index.find(name) == channel_index.end()) {
                diagnostics.push_back(detail::Error(
                    "E_UNKNOWN_CHANNEL", "组件 \"" + component.name + "\" 的输入通道 \"" + name +
                                             "\" 未在 channels 中声明"));
                continue;
            }
            if (!declared_inputs.insert(name).second) {
                continue;
            }
            consumers[name].push_back(ci);
        }
        for (const auto& entry : component.input_delivery) {
            if (channel_index.find(entry.first) == channel_index.end()) {
                diagnostics.push_back(detail::Error("E_UNKNOWN_CHANNEL",
                                                    "组件 \"" + component.name +
                                                        "\" 的投递语义要求引用了未声明的通道 \"" +
                                                        entry.first + "\""));
            }
        }
        check_expected_types(component, component.input_types, component.inputs, "输入");
        check_expected_types(component, component.output_types, component.outputs, "输出");
        warn_unchecked_types(component, component.input_types, component.inputs, "输入");
        warn_unchecked_types(component, component.output_types, component.outputs, "输出");
    }

    // ---- 2.5 服务声明：重名 / 引用 / 尺寸 / 命名冲突 ---------------------------
    // 服务段不在 channels 里（名字是服务模块派生的），所以这里的每一条都必须自己
    // 校验：漏一条就意味着"加载期通过、Build/建段时才失败"。
    const std::map<std::string, size_t> component_index = detail::ComponentIndex(graph);
    std::vector<std::string> component_names;
    component_names.reserve(graph.components.size());
    for (const ComponentSpec& component : graph.components) {
        component_names.push_back(component.name);
    }
    const std::string available_components =
        component_names.empty() ? "（无）" : detail::Join(component_names, "、");
    std::map<std::string, size_t> service_index;  // 规范化服务名 -> services 下标（首次声明）
    for (size_t si = 0; si < graph.services.size(); ++si) {
        const ServiceSpec& service = graph.services[si];

        // 名字：服务模块的 ValidOptions 要求非空且不超过 96 B，超了 ServiceServer::Create
        // 直接返回 nullopt——那是"运行期才发现"的经典路径，必须在这里拦住。
        if (service.name.empty()) {
            diagnostics.push_back(detail::Error("E_SERVICE_OPTIONS_INVALID",
                                                "服务名不能为空（第 " + std::to_string(si + 1) +
                                                    " 项）；服务模块会拒绝空名字的服务端"));
        } else if (service.name.size() > kMaxServiceNameBytes) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_OPTIONS_INVALID",
                "服务名 \"" + service.name + "\" 长 " + std::to_string(service.name.size()) +
                    " B，超过服务模块上限 " + std::to_string(kMaxServiceNameBytes) +
                    " B：ServiceServer::Create 会直接拒绝（名字要拼进 svc.<name>.req.<i>）"));
        }

        // 重名：按**规范化后**的名字判。PAL 把 '/' 改写成 '.'，所以 "a/b" 与 "a.b"
        // 派生出的段名完全相同——两个服务端里后建的那个必然 Create 失败。
        const std::string service_key = NormalizedShmName(service.name);
        const auto inserted = service_index.emplace(service_key, si);
        if (!inserted.second) {
            const size_t first = inserted.first->second;
            const std::string& first_name = graph.services[first].name;
            // 解释只在"字面不同、规范化后相同"时才给。判据要看**两边**：先声明的是
            // "pose/imu"、后声明的是 "pose.imu" 时，后者自己已经是规范化形式
            // （service_key == service.name），只看它会把解释整段吞掉，用户看到
            // 的是"pose.imu 与 pose/imu 重名"却不明白为什么会撞。
            std::string normalized;
            if (service_key != service.name || NormalizedShmName(first_name) != first_name) {
                normalized = "（PAL 把 '/' 改写成 '.'，两者规范化后都是 \"" + service_key +
                             "\"，派生出的段名完全一样）";
            }
            diagnostics.push_back(detail::Error(
                "E_SERVICE_DUPLICATE", "服务 \"" + service.name + "\" 与第 " +
                                           std::to_string(first + 1) + " 项 \"" + first_name +
                                           "\" 重名" + normalized +
                                           "；一个服务名只能声明一次，服务通道名在 /dev/shm 里"
                                           "是同一批段（svc.<name>.req.<i>）"));
        }

        // server：必须是图里存在的组件。空串单独报，别让诊断里出现空引号。
        if (service.server.empty()) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_NO_SERVER", "服务 \"" + service.name +
                                           "\" 没有声明 server（提供者组件名）：Context::Build "
                                           "不知道谁该建服务端，客户端也永远等不到响应"));
        } else {
            const auto server_it = component_index.find(service.server);
            if (server_it == component_index.end()) {
                diagnostics.push_back(
                    detail::Error("E_SERVICE_NO_SERVER",
                                  "服务 \"" + service.name + "\" 的 server 引用了不存在的组件 \"" +
                                      service.server + "\"；可用组件：" + available_components));
            }
        }

        // clients：必须存在；空名字单独点出来（它同样找不到组件，但原因是拼写不是引用）。
        std::vector<std::string> distinct_clients;
        for (const std::string& client : service.clients) {
            if (client.empty()) {
                diagnostics.push_back(detail::Error(
                    "E_SERVICE_UNKNOWN_CLIENT", "服务 \"" + service.name +
                                                    "\" 的 clients 里有空组件名：空名字不指向任何"
                                                    "组件"));
                continue;
            }
            if (component_index.find(client) == component_index.end()) {
                diagnostics.push_back(detail::Error(
                    "E_SERVICE_UNKNOWN_CLIENT", "服务 \"" + service.name + "\" 的客户端 \"" +
                                                    client + "\" 不在部署图的组件里；可用组件：" +
                                                    available_components));
                continue;
            }
            if (std::find(distinct_clients.begin(), distinct_clients.end(), client) ==
                distinct_clients.end()) {
                distinct_clients.push_back(client);
                const auto client_it = component_index.find(client);
                const auto server_it = component_index.find(service.server);
                if (client_it != component_index.end() && server_it != component_index.end()) {
                    const ComponentSpec& caller = graph.components[client_it->second];
                    const ComponentSpec& provider = graph.components[server_it->second];
                    const auto period_ns = [](double period_ms) -> uint64_t {
                        if (!(period_ms > 0)) {
                            return 0;
                        }
                        const double ns = period_ms * 1000000.0;
                        if (ns >= static_cast<double>(~uint64_t{0})) {
                            return 0;
                        }
                        return static_cast<uint64_t>(ns);
                    };
                    const uint64_t client_period = period_ns(caller.period_ms);
                    const uint64_t server_period = period_ns(provider.period_ms);
                    if (client_period != 0 && server_period != 0 &&
                        client_period % server_period != 0) {
                        diagnostics.push_back(detail::Error(
                            "E_GRAPH_SERVICE_PERIOD",
                            "组件 \"" + client + "\"（period " + std::to_string(caller.period_ms) +
                                " ms）同步调用 \"" + service.server + "\"（period " +
                                std::to_string(provider.period_ms) +
                                " ms）：调用方周期不是服务端周期的整数倍。服务调用不能像通道那样"
                                "读上一帧"));
                    }
                    if (service.timeout_ns != 0 && client_period != 0 &&
                        service.timeout_ns >= client_period) {
                        diagnostics.push_back(detail::Error(
                            "E_GRAPH_SERVICE_TIMEOUT",
                            "服务 \"" + service.name + "\" 的 timeout_ns=" +
                                std::to_string(service.timeout_ns) + " 不小于调用方 \"" + client +
                                "\" 的周期 " + std::to_string(client_period) +
                                " ns：一次超时会吃掉整拍。阻塞上限必须小于调用方周期"));
                    }
                }
            }
        }

        // max_clients：每个客户端独占一对 req/resp 槽位。槽位不够时第 N+1 个
        // ServiceClient::Open 只会在运行期拿到 nullopt，这里按去重后的客户端个数判。
        if (distinct_clients.size() > service.max_clients) {
            const std::string list = detail::Join(distinct_clients, "、");
            diagnostics.push_back(
                detail::Error("E_SERVICE_TOO_MANY_CLIENTS",
                              "服务 \"" + service.name + "\" 声明了 " +
                                  std::to_string(distinct_clients.size()) + " 个客户端（" + list +
                                  "），但 max_clients=" + std::to_string(service.max_clients) +
                                  "：每个客户端独占一对 req/resp 槽位，第 " +
                                  std::to_string(service.max_clients + 1) +
                                  " 个客户端的 Open 必然失败（返回 nullopt）"));
        }

        // 槽位大小：0 建不出段；超过服务模块上限同样建不出来。
        if (service.request_bytes == 0) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_ZERO_SIZE", "服务 \"" + service.name +
                                           "\" 的 request_bytes=0 非法：服务模块建不出零尺寸的"
                                           "请求槽位"));
        }
        if (service.response_bytes == 0) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_ZERO_SIZE", "服务 \"" + service.name +
                                           "\" 的 response_bytes=0 非法：服务模块建不出零尺寸的"
                                           "响应槽位"));
        }
        if (service.request_bytes > kMaxServicePayloadBytes) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_OPTIONS_INVALID",
                "服务 \"" + service.name +
                    "\" 的 request_bytes=" + std::to_string(service.request_bytes) +
                    " 超过服务模块上限 " + std::to_string(kMaxServicePayloadBytes) + " B"));
        }
        if (service.response_bytes > kMaxServicePayloadBytes) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_OPTIONS_INVALID",
                "服务 \"" + service.name +
                    "\" 的 response_bytes=" + std::to_string(service.response_bytes) +
                    " 超过服务模块上限 " + std::to_string(kMaxServicePayloadBytes) + " B"));
        }
        if (service.max_clients == 0 || service.max_clients > kMaxServiceClients) {
            diagnostics.push_back(detail::Error(
                "E_SERVICE_OPTIONS_INVALID",
                "服务 \"" + service.name +
                    "\" 的 max_clients=" + std::to_string(service.max_clients) +
                    " 非法：服务模块要求落在 (0, " + std::to_string(kMaxServiceClients) +
                    "] 内（0 建不出任何槽位，上限来自 service_detail::kMaxClients）"));
        }

        // 线格式：与通道层（E_TYPE_INVALID / E_TYPE_SIZE_MISMATCH）同一套规则。
        // 类型是可选的：空 = 这一端不参与校验；填了就必须自洽。
        const auto check_service_type = [&](const TypeId& type, size_t bytes, const char* direction,
                                            const char* bytes_field) {
            if (type.empty()) {
                return;
            }
            if (!type.valid()) {
                diagnostics.push_back(detail::Error(
                    "E_SERVICE_TYPE_INVALID",
                    "服务 \"" + service.name + "\" 的 " + direction +
                        "_type 只填了一部分：layout_hash=" + detail::Hex64(type.layout_hash) +
                        " size=" + std::to_string(type.size) + " name=\"" + type.name +
                        "\"；三项必须同时给出"));
                return;
            }
            // bytes == 0 已由 E_SERVICE_ZERO_SIZE 报过，不重复同一个根因。
            if (bytes != 0 && type.size != bytes) {
                diagnostics.push_back(detail::Error(
                    "E_SERVICE_TYPE_SIZE_MISMATCH",
                    "服务 \"" + service.name + "\" 的 " + bytes_field + "=" +
                        std::to_string(bytes) + " 与 " + direction + "_type \"" + type.name +
                        "\" 的 size=" + std::to_string(type.size) +
                        " 不一致：槽位大小就是消息大小，二者必须是同一个数（用 context.h 的 "
                        "SetServiceRequestType / SetServiceResponseType 一次写入两者）"));
            }
        };
        check_service_type(service.request_type, service.request_bytes, "request", "request_bytes");
        check_service_type(service.response_type, service.response_bytes, "response",
                           "response_bytes");

        // 超时：0 表示部署图不提供默认值。不是错误——调用方仍可以显式给——但必须
        // 在加载期说出来，否则运行期第一次 Call 才拿到 kCallBadArgument。
        if (service.timeout_ns == 0) {
            diagnostics.push_back(detail::Warning(
                "W_SERVICE_TIMEOUT_DEFAULT", "服务 \"" + service.name +
                                                 "\" 的 timeout_ns=0：部署图没有给默认超时，"
                                                 "每次 Call 都必须显式传 timeout_ns，否则调用会被"
                                                 "拒绝（kCallBadArgument）"));
        }

        // 命名空间：服务通道与普通通道共用 /dev/shm 的段命名空间。只看首次声明的通道
        // （重名通道已由 E_DUPLICATE_CHANNEL 拒绝，重复报会让同一个根因出现多次）。
        for (size_t ci2 = 0; ci2 < graph.channels.size(); ++ci2) {
            const ChannelSpec& channel = graph.channels[ci2];
            const auto primary = channel_index.find(channel.name);
            if (primary == channel_index.end() || primary->second != ci2) {
                continue;
            }
            const ServiceChannelMatch match = MatchServiceChannel(channel.name, service);
            if (!match.matched) {
                continue;
            }
            const std::string derived = ServiceChannelName(service.name, match.kind, match.slot);
            const std::string segment = "keel.ch." + NormalizedShmName(channel.name);
            diagnostics.push_back(detail::Error(
                "E_SERVICE_NAME_COLLIDES_CHANNEL",
                "通道 \"" + channel.name + "\" 与服务 \"" + service.name + "\" 的第 " +
                    std::to_string(match.slot) + " 号" +
                    (std::string(match.kind) == "req" ? "请求" : "响应") + "通道 \"" + derived +
                    "\" 同名：两者是同一个共享内存段 \"/" + segment +
                    "\"（PAL 会把 '/' 改写成 '.'，所以写法不同也可能撞），两个 Create 里必然有一个"
                    "失败（O_EXCL）。请给普通通道改名——svc.<服务名>.{req,resp}.<槽位> 是服务模块"
                    "保留的名字"));
        }
    }

    // ---- 2.55 服务的线格式：组件侧的期望 vs 服务侧的声明 ------------------------
    // 服务声明本身只是一份契约：`request_bytes: 32` 的两条服务（一条 Pose、一条
    // Twist）互不相干，真正会出事的是"同一个服务的两端按不同布局解释同一段内存"。
    // 布局是代码决定的，所以组件要像声明 input_types/output_types 那样，声明它在这
    // 个服务上看到的类型；加载期逐字段比对（与通道层 E_TYPE_* 完全同构）。
    //
    // 这一节回答的是"同尺寸不同布局能不能在 Build 期挡住"：能。Pose 与 PoseSwapped
    // 都是 32 B，request_bytes 也都是 32，只有 layout_hash 不同——到这里就被拒绝，
    // 不需要等第一次 Call 的 type_hash 运行期比对。
    std::vector<std::string> service_names;
    service_names.reserve(graph.services.size());
    for (const ServiceSpec& service : graph.services) {
        service_names.push_back(service.name);
    }
    const std::string available_services =
        service_names.empty() ? "（无）" : detail::Join(service_names, "、");

    const auto find_service = [&](const std::string& name) -> const ServiceSpec* {
        const auto found = service_index.find(NormalizedShmName(name));
        return found == service_index.end() ? nullptr : &graph.services[found->second];
    };
    const auto is_service_participant = [](const ServiceSpec& service,
                                           const std::string& component) {
        if (service.server == component) {
            return true;
        }
        return std::find(service.clients.begin(), service.clients.end(), component) !=
               service.clients.end();
    };
    // 组件表里的键按**规范化后**的服务名匹配：PAL 把 '/' 改写成 '.'，所以
    // "pose/imu" 与 "pose.imu" 在运行期是同一条服务（ServiceSpec::name 也按它判重）。
    const auto has_service_expectation = [](const std::map<std::string, TypeId>& declared,
                                            const std::string& service_name) {
        const std::string key = NormalizedShmName(service_name);
        for (const auto& entry : declared) {
            if (NormalizedShmName(entry.first) == key) {
                return true;
            }
        }
        return false;
    };

    for (size_t ci3 = 0; ci3 < graph.components.size(); ++ci3) {
        const ComponentSpec& component = graph.components[ci3];
        const auto primary = component_index.find(component.name);
        if (primary == component_index.end() || primary->second != ci3) {
            continue;  // 重名组件：E_DUPLICATE_COMPONENT 已拒绝，只按首次声明报一次
        }

        const auto check_service_expectations = [&](const std::map<std::string, TypeId>& declared,
                                                    bool request) {
            const char* direction = request ? "请求" : "响应";
            const char* map_name = request ? "service_request_types" : "service_response_types";
            const char* field_name = request ? "request_type" : "response_type";
            for (const auto& entry : declared) {
                const std::string& name = entry.first;
                const TypeId& expected = entry.second;
                if (!expected.valid()) {
                    diagnostics.push_back(detail::Error(
                        "E_SERVICE_TYPE_INVALID",
                        "组件 \"" + component.name + "\" 的 " + map_name + " 对服务 \"" + name +
                            "\" 的" + direction +
                            "类型只填了一部分：layout_hash=" + detail::Hex64(expected.layout_hash) +
                            " size=" + std::to_string(expected.size) + " name=\"" + expected.name +
                            "\"；三项必须同时给出"));
                    continue;
                }
                const ServiceSpec* service = find_service(name);
                if (service == nullptr) {
                    diagnostics.push_back(detail::Error(
                        "E_SERVICE_TYPE_UNKNOWN", "组件 \"" + component.name + "\" 的 " + map_name +
                                                      " 声明了未声明的服务 \"" + name +
                                                      "\"；可用服务：" + available_services));
                    continue;
                }
                if (!is_service_participant(*service, component.name)) {
                    diagnostics.push_back(detail::Error(
                        "E_SERVICE_TYPE_UNKNOWN",
                        "组件 \"" + component.name + "\" 的 " + map_name + " 声明了服务 \"" +
                            service->name + "\"，但它既不是该服务的 server（\"" + service->server +
                            "\"）也不在 clients 里：这个声明永远不会生效（没有任何载荷会经它"
                            "流过）"));
                    continue;
                }
                const TypeId& actual = request ? service->request_type : service->response_type;
                if (actual.empty()) {
                    diagnostics.push_back(
                        detail::Error("E_SERVICE_TYPE_UNDECLARED",
                                      "组件 \"" + component.name + "\" 为服务 \"" + service->name +
                                          "\" 声明了" + direction + "类型 \"" + expected.name +
                                          "\"，但服务"
                                          "本身没有声明 " +
                                          field_name +
                                          "：加载期无法校验这一端（要么在 ServiceSpec 里补上"
                                          "类型，要么删掉组件的期望）"));
                    continue;
                }
                if (!actual.valid()) {
                    // 服务侧那个 TypeId 只填了一半：E_SERVICE_TYPE_INVALID 已经报过，
                    // 根因只有一个（把类型补全），这里不再叠一条 UNDECLARED。
                    continue;
                }
                if (actual.layout_hash == expected.layout_hash && actual.size == expected.size) {
                    continue;
                }
                const std::string size_note =
                    actual.size == expected.size
                        ? "；两者尺寸相同（" + std::to_string(actual.size) +
                              " B）但布局不同——按字节数永远看不出这种错"
                        : "；两者尺寸也不同（" + std::to_string(actual.size) + " B vs " +
                              std::to_string(expected.size) + " B），连段都对不上";
                diagnostics.push_back(detail::Error(
                    "E_SERVICE_TYPE_MISMATCH",
                    "服务 \"" + service->name + "\" 的" + direction + "类型与组件 \"" +
                        component.name + "\" 的期望不一致：服务声明 \"" + actual.name +
                        "\"（size=" + std::to_string(actual.size) +
                        " layout_hash=" + detail::Hex64(actual.layout_hash) + "），组件期望 \"" +
                        expected.name + "\"（size=" + std::to_string(expected.size) +
                        " layout_hash=" + detail::Hex64(expected.layout_hash) + "）" + size_note));
            }
        };
        check_service_expectations(component.service_request_types, true);
        check_service_expectations(component.service_response_types, false);
    }

    // 另一半：服务声明了类型、参与方却没声明期望。不是错误（允许按原始字节收发），
    // 但必须明确告诉用户"这一端的类型兼容性没有被校验"，避免把"没报错"当成"对得上"
    // （与通道层的 W_TYPE_UNCHECKED 同一套理由）。
    for (size_t si2 = 0; si2 < graph.services.size(); ++si2) {
        const ServiceSpec& service = graph.services[si2];
        const auto first = service_index.find(NormalizedShmName(service.name));
        if (first == service_index.end() || first->second != si2) {
            continue;  // 重名服务：E_SERVICE_DUPLICATE 已拒绝，只按首次声明报一次
        }
        if (!service.request_type.valid() && !service.response_type.valid()) {
            continue;  // 没声明类型（或部分填写已被 E_SERVICE_TYPE_INVALID 拒绝）
        }
        std::vector<std::string> participants;
        if (!service.server.empty()) {
            participants.push_back(service.server);
        }
        for (const std::string& client : service.clients) {
            if (!client.empty() &&
                std::find(participants.begin(), participants.end(), client) == participants.end()) {
                participants.push_back(client);
            }
        }
        for (const std::string& name : participants) {
            const auto component_it = component_index.find(name);
            if (component_it == component_index.end()) {
                continue;  // 引用不存在：E_SERVICE_NO_SERVER / E_SERVICE_UNKNOWN_CLIENT 已报
            }
            const ComponentSpec& component = graph.components[component_it->second];
            std::vector<std::string> directions;
            if (service.request_type.valid() &&
                !has_service_expectation(component.service_request_types, service.name)) {
                directions.push_back("请求");
            }
            if (service.response_type.valid() &&
                !has_service_expectation(component.service_response_types, service.name)) {
                directions.push_back("响应");
            }
            if (directions.empty()) {
                continue;
            }
            diagnostics.push_back(detail::Warning(
                "W_SERVICE_TYPE_UNCHECKED",
                "服务 \"" + service.name + "\" 声明了" + detail::Join(directions, "与") +
                    "类型，但组件 \"" + component.name +
                    "\" 没有在 service_request_types / service_response_types 里声明期望类型："
                    "这一端的类型兼容性未被校验"));
        }
    }

    // ---- 2.6 执行器：结构 / 引用 / 核冲突 --------------------------------------
    // 只做层 1（纯静态）校验，见文件头的「校验分两层」。核号是否存在、有没有权限
    // 设 SCHED_FIFO 要到 BuildExecutorPlan 才知道（那里有 ExecutorHost）。
    {
        const std::vector<Diagnostic> executor_diagnostics =
            ValidateExecutors(graph, graph.executors);
        for (const Diagnostic& diagnostic : executor_diagnostics) {
            diagnostics.push_back(diagnostic);
        }
    }

    // ---- 3. 组件重复实例化 / 空 process ---------------------------------------
    for (size_t i = 0; i < graph.components.size(); ++i) {
        const ComponentSpec& component = graph.components[i];
        if (component.process.empty()) {
            diagnostics.push_back(detail::Error(
                "E_COMPONENT_PROCESS_EMPTY",
                "组件 \"" + component.name +
                    "\" 的 process 为空：部署进程名必须非空，否则装配不知道把它放进哪个 Context"));
        }
        std::vector<size_t> same;  // 同名组件下标（含自己）
        for (size_t j = 0; j < graph.components.size(); ++j) {
            if (graph.components[j].name == component.name) {
                same.push_back(j);
            }
        }
        if (same.size() < 2 || same.front() != i) {
            continue;  // 同名组件的多份声明只在首次出现时报告一次
        }
        std::vector<std::string> process_names;
        for (size_t index : same) {
            const std::string& process = graph.components[index].process;
            if (std::find(process_names.begin(), process_names.end(), process) ==
                process_names.end()) {
                process_names.push_back(process);
            }
        }
        if (process_names.size() > 1) {
            diagnostics.push_back(detail::Error(
                "E_DUPLICATE_COMPONENT", "组件 \"" + component.name + "\" 被重复实例化到 " +
                                             std::to_string(process_names.size()) + " 个进程（" +
                                             detail::Join(process_names, "、") +
                                             "）；同一组件只能属于一个进程"));
        } else {
            diagnostics.push_back(detail::Error("E_DUPLICATE_COMPONENT",
                                                "组件 \"" + component.name + "\" 在进程 \"" +
                                                    process_names.front() + "\" 内被重复声明 " +
                                                    std::to_string(same.size()) + " 次"));
        }
    }

    // ---- 4. 时间参数合法性 ----------------------------------------------------
    for (const ComponentSpec& component : graph.components) {
        if (!(component.period_ms > 0.0)) {
            diagnostics.push_back(detail::Error(
                "E_INVALID_TIMING", "组件 \"" + component.name +
                                        "\" 的 period_ms=" + detail::Num(component.period_ms) +
                                        " 非法：必须大于 0，否则利用率不可计算"));
        }
        if (component.wcet_us < 0.0) {
            diagnostics.push_back(detail::Error(
                "E_INVALID_TIMING", "组件 \"" + component.name + "\" 的 wcet_us=" +
                                        detail::Num(component.wcet_us) + " 非法：不能为负"));
        }
        if (ComponentIsLet(component) && component.jitter_bound_ms < 0.0) {
            diagnostics.push_back(detail::Error(
                "E_INVALID_TIMING", "LET 组件 \"" + component.name + "\" 的 jitter_bound_ms=" +
                                        detail::Num(component.jitter_bound_ms) +
                                        " 非法：不能为负"));
        }
        if (!IsValidDiscipline(component.discipline)) {
            diagnostics.push_back(detail::Error(
                "E_DISCIPLINE", "组件 \"" + component.name + "\" 的 discipline=\"" +
                                    component.discipline +
                                    "\" 非法：只能是 immediate / let / tt"));
        }
        if (component.discipline == "let" && !component.let) {
            diagnostics.push_back(detail::Warning(
                "W_DISCIPLINE_LET",
                "组件 \"" + component.name + "\" 写了 discipline: let，按 LET 装配"));
        }
        if (component.discipline == "tt" && component.let) {
            diagnostics.push_back(detail::Error(
                "E_DISCIPLINE_CONFLICT",
                "组件 \"" + component.name + "\" 同时声明 let 与 discipline: tt"));
        }
    }

    // let → tt：TT 时隙必须与 LET 周期对齐，否则加载期拒绝。
    {
        std::map<std::string, size_t> producer_of;
        for (size_t i = 0; i < graph.components.size(); ++i) {
            for (const std::string& output : graph.components[i].outputs) {
                producer_of.emplace(output, i);
            }
        }
        for (const ComponentSpec& consumer : graph.components) {
            if (!ComponentIsTt(consumer)) {
                continue;
            }
            for (const std::string& input : consumer.inputs) {
                const auto prod = producer_of.find(input);
                if (prod == producer_of.end()) {
                    continue;
                }
                const ComponentSpec& producer = graph.components[prod->second];
                if (!ComponentIsLet(producer)) {
                    continue;
                }
                const double let_ms =
                    producer.latency_ms > 0.0 ? producer.latency_ms : producer.period_ms;
                const double tt_ms = consumer.period_ms;
                const double ratio = tt_ms > 0.0 ? let_ms / tt_ms : 0.0;
                const double nearest = static_cast<double>(static_cast<int>(ratio + 0.5));
                if (tt_ms <= 0.0 || nearest < 1.0 || ratio - nearest > 1e-6 ||
                    nearest - ratio > 1e-6) {
                    diagnostics.push_back(detail::Error(
                        "E_LET_TT_UNALIGNED",
                        "LET 组件 \"" + producer.name + "\" 到 TT 组件 \"" + consumer.name +
                            "\" 的时隙未对齐：L=" + detail::Num(let_ms) + " ms，TT 周期=" +
                            detail::Num(tt_ms) + " ms"));
                }
            }
        }
    }

    // ---- 5. 发布者：多发布者 / 无发布者 ---------------------------------------
    // 多发布者**没有实现**：数据面是单写者环（docs/15 §3），一个环只有一个写者，
    // 两个发布者写同一段既没有互斥、到达顺序也不确定，所以这两种写法都拒绝：
    //   - `many == true`            → E_MANY_UNSUPPORTED：声明了一个不存在的能力；
    //   - `many == false` 且 ≥ 2 个发布者 → E_MULTI_PUBLISHER：默认规则被违反。
    // 必须是 error 而不是 warning：`keel-cli` 的部署检查/导出与只跑 Validate 的 CI
    // 门禁只数 error，warning 等于放行（docs/68 §6.3）。一条通道只报一条：many=true
    // 就是根因，此时不再叠一条 E_MULTI_PUBLISHER（与 E_TYPE_* 的"根因只报一次"同例）。
    for (size_t i = 0; i < graph.channels.size(); ++i) {
        const ChannelSpec& channel = graph.channels[i];
        const auto primary = channel_index.find(channel.name);
        if (primary == channel_index.end() || primary->second != i) {
            continue;
        }
        const auto pub = publishers.find(channel.name);
        std::vector<std::string> names;
        if (pub != publishers.end()) {
            names = detail::ComponentNames(graph, pub->second);
        }
        if (!channel.merge_from.empty()) {
            if (!names.empty()) {
                diagnostics.push_back(detail::Error(
                    "E_MERGE_PUBLISHER",
                    "汇聚输出通道 \"" + channel.name +
                        "\" 不能再挂普通发布者（" + detail::Join(names, "、") +
                        "）：写者只能是 Merger"));
            }
            size_t source_payload = 0;
            bool source_payload_set = false;
            for (const std::string& source : channel.merge_from) {
                const auto source_it = channel_index.find(source);
                if (source_it == channel_index.end()) {
                    diagnostics.push_back(detail::Error(
                        "E_UNKNOWN_CHANNEL",
                        "通道 \"" + channel.name + "\" 的 merge_from 引用了未声明通道 \"" +
                            source + "\""));
                    continue;
                }
                const size_t payload = graph.channels[source_it->second].payload_bytes;
                if (!source_payload_set) {
                    source_payload = payload;
                    source_payload_set = true;
                } else if (payload != source_payload) {
                    diagnostics.push_back(detail::Error(
                        "E_MERGE_LAYOUT",
                        "通道 \"" + channel.name + "\" 的 merge_from 输入尺寸不一致"));
                }
            }
            if (source_payload_set) {
                const size_t expect = 16 + channel.merge_from.size() * source_payload;
                if (channel.payload_bytes != expect) {
                    diagnostics.push_back(detail::Error(
                        "E_MERGE_LAYOUT",
                        "汇聚输出通道 \"" + channel.name + "\" 的 payload_bytes 必须是 " +
                            std::to_string(expect) + "（16 + 路数 × 单路尺寸）"));
                }
            }
            continue;
        }
        if (channel.many) {
            std::string actual;
            if (names.empty()) {
                actual = "本图这条通道的发布者数为 0";
            } else {
                actual = "本图这条通道实际有 " + std::to_string(names.size()) + " 个发布者（" +
                         detail::Join(names, "、") + "）";
            }
            diagnostics.push_back(detail::Error(
                "E_MANY_UNSUPPORTED",
                "通道 \"" + channel.name +
                    "\" 声明了 many=true，但多发布者未实现：数据面是单写者环（一个环只有一个"
                    "写者，多写者既没有互斥、到达顺序也不确定），Context 无法装配。请拆成多条"
                    "通道，再用显式汇聚组件（merger.h 的 Merger）合并；" +
                    actual + "。many 字段只为兼容旧配置而保留，只能写 false"));
            continue;
        }
        if (names.size() < 2) {
            continue;
        }
        diagnostics.push_back(detail::Error(
            "E_MULTI_PUBLISHER",
            "通道 \"" + channel.name + "\" 有 " + std::to_string(names.size()) + " 个发布者（" +
                detail::Join(names, "、") +
                "）；多发布者未实现（数据面是单写者环）：请拆成多条通道 + 显式汇聚组件"
                "（merger.h 的 Merger），而不是声明 many"));
    }

    // subscribers 是读者槽与内存池核算口径。图上实际订阅组件多于这个数时，
    // 订阅端会在 AttachReader 失败——必须在 L1 拦住，不能拖到 Build。
    for (size_t i = 0; i < graph.channels.size(); ++i) {
        const ChannelSpec& channel = graph.channels[i];
        const auto primary = channel_index.find(channel.name);
        if (primary == channel_index.end() || primary->second != i) {
            continue;
        }
        const auto con = consumers.find(channel.name);
        size_t consumer_count = con == consumers.end() ? 0 : con->second.size();
        for (const ChannelSpec& other : graph.channels) {
            for (const std::string& source : other.merge_from) {
                if (source == channel.name) {
                    ++consumer_count;
                    break;
                }
            }
        }
        const size_t capacity = EffectiveReaders(channel);
        if (consumer_count > capacity) {
            diagnostics.push_back(detail::Error(
                "E_SUBSCRIBER_CAPACITY",
                "通道 \"" + channel.name + "\" 有 " + std::to_string(consumer_count) +
                    " 个订阅组件，但 subscribers=" + std::to_string(channel.subscribers) +
                    "（有效读者上限 " + std::to_string(capacity) +
                    "）；subscribers 必须覆盖图上全部订阅者"));
        }
    }

    for (const ComponentSpec& component : graph.components) {
        std::set<std::string> seen_inputs;
        for (const std::string& name : component.inputs) {
            if (channel_index.find(name) == channel_index.end()) {
                continue;  // 已在第 2 步报 E_UNKNOWN_CHANNEL
            }
            if (!seen_inputs.insert(name).second) {
                continue;
            }
            const auto pub = publishers.find(name);
            const auto channel_it = channel_index.find(name);
            const bool merged = channel_it != channel_index.end() &&
                                !graph.channels[channel_it->second].merge_from.empty();
            if (!merged && (pub == publishers.end() || pub->second.empty())) {
                diagnostics.push_back(detail::Error(
                    "E_NO_PUBLISHER", "组件 \"" + component.name + "\" 的输入通道 \"" + name +
                                          "\" 没有任何组件发布"));
            }
        }
    }

    // ---- 6. 投递语义冲突（QoS 两端兼容） --------------------------------------
    // 需求有两个来源：通道声明本身 + 每个订阅者组件对该输入声明的语义要求。
    // 两者不能同时出现 kLatest 与 kQueue，否则一端 latest 一跳帧、另一端起队列，
    // 语义在运行期必然不一致。
    for (size_t i = 0; i < graph.channels.size(); ++i) {
        const ChannelSpec& channel = graph.channels[i];
        const auto primary = channel_index.find(channel.name);
        if (primary == channel_index.end() || primary->second != i) {
            continue;
        }
        std::vector<std::string> latest_from;
        std::vector<std::string> queue_from;
        (channel.delivery == Delivery::kLatest ? latest_from : queue_from).push_back("通道声明");
        const auto con = consumers.find(channel.name);
        if (con != consumers.end()) {
            for (size_t ci : con->second) {
                const ComponentSpec& component = graph.components[ci];
                const auto required = component.input_delivery.find(channel.name);
                if (required == component.input_delivery.end()) {
                    continue;
                }
                (required->second == Delivery::kLatest ? latest_from : queue_from)
                    .push_back("组件 \"" + component.name + "\"");
            }
        }
        if (latest_from.empty() || queue_from.empty()) {
            continue;
        }
        diagnostics.push_back(detail::Error(
            "E_DELIVERY_MISMATCH", "通道 \"" + channel.name + "\" 的投递语义冲突：kLatest 来自 " +
                                       detail::Join(latest_from, "、") + "，kQueue 来自 " +
                                       detail::Join(queue_from, "、")));
    }

    // ---- 7. LET 输入的历史深度 ------------------------------------------------
    // depth_min = ceil(jitter_bound / source_period) + 1，推导见文件头。
    // source_period 取上游发布者的周期；图上找不到发布者时（同图另有 E_NO_PUBLISHER）
    // 退化为 LET 组件自身周期，仍然做深度检查，避免"因为图残缺而放过"。
    for (const ComponentSpec& component : graph.components) {
        if (!ComponentIsLet(component)) {
            continue;
        }
        std::set<std::string> seen_inputs;
        for (const std::string& name : component.inputs) {
            const auto channel_it = channel_index.find(name);
            if (channel_it == channel_index.end() || !seen_inputs.insert(name).second) {
                continue;
            }
            const ChannelSpec& channel = graph.channels[channel_it->second];
            // kLatest 下写者写入即覆盖旧帧，回溯窗口留不住，history 声明是假的。
            if (channel.delivery == Delivery::kLatest) {
                diagnostics.push_back(detail::Error(
                    "E_LET_DELIVERY_LATEST",
                    "LET 组件 \"" + component.name + "\" 的输入通道 \"" + channel.name +
                        "\" 使用 kLatest 投递：写者会在写入时覆盖旧帧，history=" +
                        std::to_string(channel.history) + " 的声明无效；LET 输入必须是 kQueue"));
            }
            double source_period_ms = component.period_ms;
            const auto pub = publishers.find(name);
            if (pub != publishers.end() && !pub->second.empty()) {
                source_period_ms = graph.components[pub->second.front()].period_ms;
                const ComponentSpec& producer = graph.components[pub->second.front()];
                if (ComponentIsLet(producer) && producer.process != component.process &&
                    graph.time_base != "tai") {
                    diagnostics.push_back(detail::Error(
                        "E_LET_CROSS_PROCESS",
                        "LET 组件 \"" + component.name + "\" 与 \"" + producer.name +
                            "\" 不在同一进程：跨进程 LET 需要 time_base: tai"));
                }
            }
            const size_t depth_min = LetDepthMin(component.jitter_bound_ms, source_period_ms);
            if (depth_min == 0 || channel.history >= depth_min) {
                continue;  // 0 表示时间参数非法，已由 E_INVALID_TIMING 报出
            }
            // 数据面环要求槽数是 2 的幂，部署层深度只是逻辑需求；装配时需取整。
            std::string rounding;
            if (const size_t ring_depth = RoundUpPow2(depth_min); ring_depth != 0) {
                rounding = "；装配时环深度需向上取整到 " + std::to_string(ring_depth) +
                           "（2 的幂，避免运行期建环失败）";
            }
            diagnostics.push_back(
                detail::Error("E_LET_HISTORY_TOO_SHALLOW",
                              "LET 组件 \"" + component.name + "\" 的输入通道 \"" + channel.name +
                                  "\" 历史深度不足：history=" + std::to_string(channel.history) +
                                  " < depth_min=" + std::to_string(depth_min) +
                                  "（ceil(jitter_bound=" + detail::Num(component.jitter_bound_ms) +
                                  "ms / source_period=" + detail::Num(source_period_ms) +
                                  "ms) + 1）" + rounding));
        }
    }

    // ---- 8. 每核 CPU 利用率 ---------------------------------------------------
    // GraphSpec 不含核绑定，按"同进程所有组件压在一颗核"的保守口径判定。
    const double threshold = (graph.cpu_threshold > 0.0 && graph.cpu_threshold <= 1.0)
                                 ? graph.cpu_threshold
                                 : kDefaultCpuThreshold;
    for (const std::string& process : detail::ProcessNames(graph)) {
        const double utilization = CoreUtilization(graph, process);
        if (utilization <= threshold + 1e-12) {
            continue;
        }
        diagnostics.push_back(
            detail::Error("E_CPU_OVERRUN", "进程 \"" + process + "\" 单核利用率 " +
                                               detail::Num(utilization * 100.0) + "% 超过阈值 " +
                                               detail::Num(threshold * 100.0) + "%"));
    }

    // ---- 9. 内存池容量 --------------------------------------------------------
    // 需要量 = Σ(该进程要真实建出来的段字节数)，归属到"发布该通道/服务的组件所在进程"。
    // 段字节数取 dp::Ring::RequiredBytes(RoundUpPow2(history), payload, readers)：
    // 头页、每读者一页的读者槽位、槽位标记与载荷都在里面。旧写法
    // history × payload × subscribers 只算载荷，漏掉全部固定开销（小消息 × 多订阅者
    // 时低估 8 倍以上），校验通过、上线却建段失败——这正是本文件开头说的“加载期
    // 通过、运行期失败”，必须与建段用同一套公式。
    // 服务段也在这笔账里（见下面的服务循环）：服务通道不是 channels，但确实是
    // 本进程 Publisher::Create 出来的段。
    // 只校验显式声明了内存池的进程，避免对纯进程内 arena 部署误报。
    for (const std::string& process : detail::ProcessNames(graph)) {
        const auto declared = graph.process_pool_bytes.find(process);
        if (declared == graph.process_pool_bytes.end() || declared->second == 0) {
            continue;
        }
        size_t required = 0;
        std::vector<std::string> parts;
        for (size_t i = 0; i < graph.channels.size(); ++i) {
            const ChannelSpec& channel = graph.channels[i];
            const auto primary = channel_index.find(channel.name);
            if (primary == channel_index.end() || primary->second != i) {
                continue;
            }
            const auto pub = publishers.find(channel.name);
            if (pub == publishers.end()) {
                continue;
            }
            bool published_here = false;
            for (size_t ci : pub->second) {
                if (graph.components[ci].process == process) {
                    published_here = true;
                    break;
                }
            }
            if (!published_here) {
                continue;
            }
            // 认证帧的槽位是 payload + 12 + tag：与数据面建段用同一个口径，
            // 否则开了认证的图会低估内存池（E_POOL_TOO_SMALL 漏报）。
            const size_t payload =
                detail::SaturatingAdd(channel.payload_bytes, AuthFrameOverhead(channel.auth));
            const size_t readers = EffectiveReaders(channel);
            // 槽位 CRC 在**段尾**（不在槽位里），所以它不进 payload，而是让整个段的
            // 布局多一块 AlignUp(depth×4,64)。开关透传给建段用的同一个函数。
            const bool integrity = channel.integrity == Integrity::kOn;
            const size_t segment =
                detail::PoolSegmentBytes(channel.history, payload, readers, integrity);
            required = detail::SaturatingAdd(required, segment);
            std::string note;
            if (channel.auth != AuthMode::kNone) {
                note += "（含认证开销 " + std::to_string(AuthFrameOverhead(channel.auth)) + " B）";
            }
            if (integrity) {
                note += "（含槽位 CRC 数组 +" +
                        std::to_string(
                            detail::IntegritySegmentOverhead(channel.history, payload, readers)) +
                        " B）";
            }
            parts.push_back("\"" + channel.name + "\" " +
                            std::to_string(RoundUpPow2(channel.history)) + " 槽 × " +
                            std::to_string(payload) + " B" + note + " × " +
                            std::to_string(readers) + " 读者 = " + std::to_string(segment) + " B");
        }
        // 服务段也是本进程要真实建出来的段，必须进同一个池子：
        //   - 服务端进程建 max_clients 条响应段（ServiceServer::Create 里
        //     Publisher::Create(RespChannel)）；
        //   - 每个客户端组件建 1 条请求段（ServiceClient::Open 里
        //     Publisher::Create(ReqChannel) 就是槽位分配，所以是"一个客户端一条"）。
        // 反过来开的那些（服务端 Subscriber::Open 请求段、客户端 Open 响应段）只是
        // 映射已存在的段，不新增 shm 分配。唤醒信号量是内核对象，与通道段同一套
        // 核算口径之外（budget.h 文件头已说明不建模内核对象）。
        for (size_t si = 0; si < graph.services.size(); ++si) {
            const ServiceSpec& service = graph.services[si];
            const auto primary = service_index.find(NormalizedShmName(service.name));
            if (primary == service_index.end() || primary->second != si) {
                continue;  // 重名服务只算一次（E_SERVICE_DUPLICATE 已拒绝）
            }
            const size_t slots = service.max_clients;
            if (!service.server.empty()) {
                const auto server_it = component_index.find(service.server);
                if (server_it != component_index.end() &&
                    graph.components[server_it->second].process == process && slots != 0) {
                    const size_t one = ServiceResponseSegmentBytes(service);
                    const size_t bytes = detail::SaturatingMul(slots, one);
                    required = detail::SaturatingAdd(required, bytes);
                    parts.push_back("服务 \"" + service.name + "\" 的 " + std::to_string(slots) +
                                    " 条响应段 × " + std::to_string(one) +
                                    " B = " + std::to_string(bytes) + " B");
                }
            }
            std::set<std::string> charged_clients;
            for (const std::string& client : service.clients) {
                const auto client_it = component_index.find(client);
                if (client_it == component_index.end()) {
                    continue;  // 已在 2.5 报 E_SERVICE_UNKNOWN_CLIENT
                }
                if (graph.components[client_it->second].process != process) {
                    continue;
                }
                if (!charged_clients.insert(client).second) {
                    continue;  // 同一组件重复列两次只建一个客户端
                }
                const size_t one = ServiceRequestSegmentBytes(service);
                required = detail::SaturatingAdd(required, one);
                parts.push_back("服务 \"" + service.name + "\" 的客户端 \"" + client +
                                "\" 建 1 条请求段 = " + std::to_string(one) + " B");
            }
        }
        if (required <= declared->second) {
            continue;
        }
        diagnostics.push_back(
            detail::Error("E_POOL_TOO_SMALL", "进程 \"" + process + "\" 声明的内存池 " +
                                                  std::to_string(declared->second) +
                                                  " B 不足：需要 " + std::to_string(required) +
                                                  " B（" + detail::Join(parts, "、") + "）"));
    }

    // ---- 10. 调度环 -----------------------------------------------------------
    // 依赖边有两类，都表示"同帧内必须先完成"：
    //   通道边：每个发布者 -> 该通道的每个订阅者（异步投递，但相位上仍然上游先跑）；
    //   服务边：server -> client（`ctx.Call()` 是**同步阻塞**的，服务端必须在本拍
    //           先跑完状态更新，否则调用方只能等到超时）。
    // 只用通道边建图会漏掉"服务端通过通道依赖调用方"这种真实存在的环——那正是
    // 服务调用接进依赖图之前 `E_CYCLE` 检不出来的那一类。
    const size_t component_count = graph.components.size();
    std::vector<std::set<size_t>> successors(component_count);
    for (const ChannelSpec& channel : graph.channels) {
        const auto pub = publishers.find(channel.name);
        const auto con = consumers.find(channel.name);
        if (pub == publishers.end() || con == consumers.end()) {
            continue;
        }
        for (size_t publisher : pub->second) {
            for (size_t consumer : con->second) {
                successors[publisher].insert(consumer);
            }
        }
    }
    // 服务边。方向是 server -> client（服务端先完成），与"谁调用谁"相反——写反了
    // 会把每一条服务调用都报成环，也会让真正的环漏过去。
    // 名字已在 2.5 校验过（E_SERVICE_NO_SERVER / E_SERVICE_UNKNOWN_CLIENT），这里
    // 只建存在的边；自环（server 自己也在 clients 里）照样入图，由环检测统一报。
    std::set<std::pair<size_t, size_t>> service_edges;  // (server, client)
    for (const ServiceSpec& service : graph.services) {
        if (service.server.empty()) {
            continue;
        }
        const auto server = component_index.find(service.server);
        if (server == component_index.end()) {
            continue;
        }
        for (const std::string& client : service.clients) {
            const auto consumer = component_index.find(client);
            if (consumer == component_index.end()) {
                continue;
            }
            successors[server->second].insert(consumer->second);
            service_edges.emplace(server->second, consumer->second);
        }
    }

    std::vector<size_t> indegree(component_count, 0);
    for (const std::set<size_t>& next : successors) {
        for (size_t node : next) {
            ++indegree[node];
        }
    }
    std::vector<size_t> ready;
    ready.reserve(component_count);
    for (size_t i = 0; i < component_count; ++i) {
        if (indegree[i] == 0) {
            ready.push_back(i);
        }
    }
    for (size_t head = 0; head < ready.size(); ++head) {
        const size_t node = ready[head];
        for (size_t next : successors[node]) {
            if (--indegree[next] == 0) {
                ready.push_back(next);
            }
        }
    }
    if (ready.size() < component_count) {
        // 残图：indegree > 0 的节点。每个残点必有残前驱（否则早已被消元），
        // 因此沿前驱回溯必在 component_count 步内撞到重复节点，得到一条环。
        std::vector<std::vector<size_t>> predecessors(component_count);
        std::vector<size_t> residual;
        for (size_t i = 0; i < component_count; ++i) {
            if (indegree[i] > 0) {
                residual.push_back(i);
            }
        }
        for (size_t node : residual) {
            for (size_t next : successors[node]) {
                if (indegree[next] > 0) {
                    predecessors[next].push_back(node);
                }
            }
        }
        std::map<size_t, size_t> position;  // 组件下标 -> 在回溯路径中的位置
        std::vector<size_t> backward;
        size_t current = residual.front();
        bool repeated = false;
        for (size_t step = 0; step <= component_count; ++step) {
            if (!position.emplace(current, backward.size()).second) {
                repeated = true;
                break;
            }
            backward.push_back(current);
            size_t next = component_count;  // component_count 表示"无残前驱"
            for (size_t candidate : predecessors[current]) {
                next = std::min(next, candidate);
            }
            if (next == component_count) {
                break;
            }
            current = next;
        }
        if (repeated) {
            // 回溯是沿**前驱**走的：backward = [起点, 它的前驱, 前驱的前驱, ...]。
            // 直接按这个顺序打印，每条箭头都是真实依赖边的反向（环仍然闭合，但
            // 方向错了：A -> B -> C -> A 会被印成 A -> C -> B -> A，"A -> C"
            // 在图里根本不存在）。保留起点、把其余部分再翻一次，就得到沿后继走的
            // 顺序，每一步都是图里真实存在的依赖边（与 graph.h 的 E_GRAPH_CYCLE
            // 同一口径，也才能让下面 (server, client) 的服务边判断命中）。
            std::vector<size_t> indices;
            for (size_t i = backward.size(); i > position[current]; --i) {
                indices.push_back(backward[i - 1]);
            }
            std::reverse(indices.begin(), indices.end());
            std::reverse(indices.begin() + 1, indices.end());
            // 起点固定成环里下标最小的节点：残图里回溯的落点可能只是环的入口，
            // 旋转之后同一张图无论从哪个残点开始都报同一条路径（graph.h 同规则）。
            size_t first = 0;
            for (size_t i = 1; i < indices.size(); ++i) {
                if (indices[i] < indices[first]) {
                    first = i;
                }
            }
            std::rotate(indices.begin(), indices.begin() + static_cast<std::ptrdiff_t>(first),
                        indices.end());
            std::vector<std::string> cycle;
            cycle.reserve(indices.size());
            for (size_t index : indices) {
                cycle.push_back(graph.components[index].name);
            }
            // 环上哪些边是服务调用：Call() 是阻塞的，这一点决定"改哪里"。
            std::vector<std::string> service_steps;
            for (size_t i = 0; i < indices.size(); ++i) {
                const size_t from = indices[i];
                const size_t to = indices[(i + 1) % indices.size()];
                if (service_edges.count({from, to}) != 0) {
                    service_steps.push_back(graph.components[from].name + " --service--> " +
                                            graph.components[to].name);
                }
            }
            const std::string via = service_steps.empty() ? std::string()
                                                          : "；其中同步服务调用边：" +
                                                                detail::Join(service_steps, "、");
            // 含服务边时把"为什么这是架构限制而不是配置错误"写进诊断：最常见的
            // 形态是"上游组件同步调下游组件的服务"（请求一个提示/查询一次状态），
            // 它在相位模型里**永远**无解，用户照着直觉写就会踩到。
            const std::string hint =
                service_steps.empty()
                    ? std::string()
                    : "。注意方向：服务边是 server -> client（服务端必须先完成本拍），"
                      "而通道边是 publisher -> consumer。所以\"上游组件同步调用下游组件的"
                      "服务\"（想在同拍内问下游要一个结果）在相位调度里**不可能成立**："
                      "Call() 阻塞要求服务端本拍先跑完，数据流又要求上游先跑完。三条出路："
                      "① 反过来——由下游查询上游（服务端在上游）；② 改成异步请求/响应"
                      "通道对（本拍发、下一拍读，控制环通常这样写）；③ 把这次调用移到"
                      "实时环之外（配置/状态类服务由非实时线程调用）";
            bool let_feedback = service_steps.empty() && !indices.empty();
            double sigma_ms = 0.0;
            for (size_t index : indices) {
                const ComponentSpec& node = graph.components[index];
                if (!ComponentIsLet(node)) {
                    let_feedback = false;
                    break;
                }
                const double own_ms = node.period_ms > 0.0 ? node.period_ms : 10.0;
                sigma_ms += node.latency_ms > 0.0 ? node.latency_ms : own_ms;
            }
            if (let_feedback) {
                diagnostics.push_back(detail::Warning(
                    "W_LET_FEEDBACK_LOOP",
                    "LET 跨帧反馈环：" + detail::Join(cycle, " -> ") + " -> " + cycle.front() +
                        "，ΣL=" + detail::Num(sigma_ms) +
                        " ms。同拍组合环仍拒绝；本环因每段 LET 延迟跨帧，加载期放行"));
            } else {
                diagnostics.push_back(detail::Error(
                    "E_CYCLE", "检测到同步调度环：" + detail::Join(cycle, " -> ") + " -> " +
                                   cycle.front() + "（" + std::to_string(indices.size()) +
                                   " 个节点）" + via + hint +
                                   "；同帧内互相依赖无解，必须打断其中一条边"
                                   "（服务调用是阻塞的：调用方会在自己的 Step 里一直等到超时）"));
            }
        } else {
            bool let_feedback = !residual.empty();
            double sigma_ms = 0.0;
            for (size_t index : residual) {
                const ComponentSpec& node = graph.components[index];
                if (!ComponentIsLet(node)) {
                    let_feedback = false;
                    break;
                }
                const double own_ms = node.period_ms > 0.0 ? node.period_ms : 10.0;
                sigma_ms += node.latency_ms > 0.0 ? node.latency_ms : own_ms;
            }
            if (let_feedback) {
                diagnostics.push_back(detail::Warning(
                    "W_LET_FEEDBACK_LOOP",
                    "LET 跨帧反馈环，涉及组件：" +
                        detail::Join(detail::ComponentNames(graph, residual), "、") + "，ΣL=" +
                        detail::Num(sigma_ms) + " ms"));
            } else {
                diagnostics.push_back(detail::Error(
                    "E_CYCLE", "检测到同步调度环，涉及组件：" +
                                   detail::Join(detail::ComponentNames(graph, residual), "、")));
            }
        }
    }

    // ---- 11. 警告：通道无人使用 ----------------------------------------------
    for (size_t i = 0; i < graph.channels.size(); ++i) {
        const ChannelSpec& channel = graph.channels[i];
        const auto primary = channel_index.find(channel.name);
        if (primary == channel_index.end() || primary->second != i) {
            continue;
        }
        const auto con = consumers.find(channel.name);
        if (con != consumers.end() && !con->second.empty()) {
            continue;
        }
        const auto pub = publishers.find(channel.name);
        if (pub == publishers.end() || pub->second.empty()) {
            diagnostics.push_back(detail::Warning(
                "W_CHANNEL_UNUSED",
                "通道 \"" + channel.name + "\" 既没有发布者也没有订阅者，可能是一条无用声明"));
            continue;
        }
        diagnostics.push_back(
            detail::Warning("W_CHANNEL_UNCONSUMED",
                            "通道 \"" + channel.name + "\" 由组件 " +
                                detail::Join(detail::ComponentNames(graph, pub->second), "、") +
                                " 发布，但没有任何组件订阅"));
    }

    if (graph.transport == GraphSpec::TransportKind::kUdp) {
        for (const ChannelSpec& channel : graph.channels) {
            if (!channel.has_qos) {
                continue;
            }
            if (channel.qos.durability == Durability::kTransientLocal) {
                diagnostics.push_back(detail::Error(
                    "E_QOS_TRANSPORT",
                    "通道 \"" + channel.name +
                        "\" 的 QoS 要求 transient_local，transport: udp 本轮不做跨机历史补发。"
                        "同机请用 shm"));
            }
        }
    }
    for (const ChannelSpec& channel : graph.channels) {
        if (channel.has_qos && channel.qos.history == History::kKeepAll &&
            (!channel.depth_declared || channel.history == 0)) {
            diagnostics.push_back(detail::Error(
                "E_KEEP_ALL_UNBOUNDED",
                "通道 \"" + channel.name +
                    "\" 的 keep_all 没有 depth：环必须有上限，缺了就拒绝启动"));
        }
        if (channel.variable && !channel.header) {
            diagnostics.push_back(detail::Error(
                "E_VARIABLE_HEADER",
                "通道 \"" + channel.name + "\" 声明了变长载荷，必须同时 header: true"));
        }
        if (channel.has_qos && channel.qos.lifespan_ns != 0 && !channel.header) {
            diagnostics.push_back(detail::Error(
                "E_LIFESPAN_HEADER",
                "通道 \"" + channel.name + "\" 打开了 lifespan，必须同时 header: true"));
        }
    }
    for (const ExecutorSpec& executor : graph.executors) {
        if (executor.type == "phase") {
            diagnostics.push_back(detail::Warning(
                "W_PHASE_OVERRUN",
                "执行器 \"" + executor.name +
                    "\" 是相位模式：一个组件超期会挡住同线程后面的相位，做不到线程间隔离"));
        }
    }
    bool any_let = false;
    for (const ComponentSpec& component : graph.components) {
        if (ComponentIsLet(component)) {
            any_let = true;
        }
    }
    if (any_let) {
        diagnostics.push_back(detail::Warning(
            "W_LET_SHARED_THREAD",
            "本进程的 LET 组件共用一条线程：一个组件超期会挡住同线程后面的相位"));
    }
    if (graph.chain_deadline_ns != 0) {
        for (const ChannelSpec& channel : graph.channels) {
            if (!channel.header) {
                diagnostics.push_back(detail::Error(
                    "E_CHAIN_HEADER",
                    "图设置了 chain_deadline_ns，通道 \"" + channel.name + "\" 必须 header: true"));
            }
        }
        std::vector<std::vector<size_t>> next(graph.components.size());
        for (size_t i = 0; i < graph.components.size(); ++i) {
            for (const std::string& output : graph.components[i].outputs) {
                for (size_t j = 0; j < graph.components.size(); ++j) {
                    const auto& inputs = graph.components[j].inputs;
                    if (std::find(inputs.begin(), inputs.end(), output) != inputs.end()) {
                        next[i].push_back(j);
                    }
                }
            }
        }
        uint64_t longest = 0;
        for (size_t start = 0; start < graph.components.size(); ++start) {
            std::vector<size_t> stack;
            std::vector<size_t> path;
            std::vector<size_t> edge(graph.components.size(), 0);
            std::vector<uint8_t> on(graph.components.size(), 0);
            stack.push_back(start);
            while (!stack.empty()) {
                const size_t node = stack.back();
                if (edge[node] == 0 && !on[node]) {
                    on[node] = 1;
                    path.push_back(node);
                    uint64_t sum = 0;
                    for (size_t id : path) {
                        const double wcet = graph.components[id].wcet_us;
                        if (wcet > 0) {
                            sum += static_cast<uint64_t>(wcet * 1000.0);
                        }
                    }
                    if (sum > longest) {
                        longest = sum;
                    }
                }
                if (edge[node] < next[node].size()) {
                    const size_t child = next[node][edge[node]++];
                    if (!on[child]) {
                        stack.push_back(child);
                    }
                } else {
                    if (!path.empty() && path.back() == node) {
                        path.pop_back();
                    }
                    on[node] = 0;
                    edge[node] = 0;
                    stack.pop_back();
                }
            }
        }
        if (longest > graph.chain_deadline_ns) {
            diagnostics.push_back(detail::Error(
                "E_CHAIN_DEADLINE",
                "最长路径上的 wcet 之和 " + std::to_string(longest) +
                    " ns 超过 chain_deadline_ns=" + std::to_string(graph.chain_deadline_ns)));
        }
    }

    if (graph.transport != GraphSpec::TransportKind::kShm || !graph.udp_peer.empty()) {
        for (const ServiceSpec& service : graph.services) {
            diagnostics.push_back(detail::Error(
                "E_RPC_CROSS_HOST",
                "跨机图上的同步 RPC \"" + service.name + "\" 本轮拒绝；同机 RPC 保持可用"));
        }
    }

    for (const ServiceSpec& service : graph.services) {
        if (service.server.empty()) {
            continue;
        }
        const auto server_it = component_index.find(service.server);
        if (server_it == component_index.end()) {
            continue;
        }
        const std::string& server_process = graph.components[server_it->second].process;
        for (const std::string& client : service.clients) {
            const auto client_it = component_index.find(client);
            if (client_it == component_index.end()) {
                continue;
            }
            const std::string& client_process = graph.components[client_it->second].process;
            if (!client_process.empty() && !server_process.empty() &&
                client_process != server_process) {
                diagnostics.push_back(detail::Error(
                    "E_GRAPH_CROSS_PROCESS",
                    "同步 RPC \"" + service.name + "\" 的客户端 \"" + client + "\"（进程 \"" +
                        client_process + "\"）与服务端 \"" + service.server + "\"（进程 \"" +
                        server_process + "\"）不在同一进程；跨进程请改用异步请求/响应通道对"));
            }
        }
    }

    if (!graph.time_base.empty() && graph.time_base != "steady" && graph.time_base != "tai" &&
        graph.time_base != "sim") {
        diagnostics.push_back(detail::Error("E_TIME_BASE_INVALID",
                                            "time_base 只能是 steady、tai 或 sim"));
    }

    for (const ChannelSpec& channel : graph.channels) {
        if (channel.encrypt && channel.payload_bytes == 0) {
            diagnostics.push_back(detail::Error(
                "E_ENCRYPT_PAYLOAD", "通道 \"" + channel.name + "\" 打开 encrypt 但 payload_bytes=0"));
        }
        if (channel.encrypt && channel.auth != AuthMode::kNone) {
            diagnostics.push_back(detail::Error(
                "E_ENCRYPT_AUTH",
                "通道 \"" + channel.name + "\" 不能同时打开 encrypt 与帧认证"));
        }
    }
    for (const ComponentSpec& component : graph.components) {
        if (!component.trigger.empty() && component.trigger != "period" &&
            component.trigger != "data") {
            diagnostics.push_back(detail::Error(
                "E_TRIGGER_INVALID",
                "组件 \"" + component.name + "\" 的 trigger 只能是 period 或 data"));
        }
        if (component.trigger == "data" && component.inputs.empty()) {
            diagnostics.push_back(detail::Error(
                "E_TRIGGER_NO_INPUT",
                "组件 \"" + component.name + "\" 声明 trigger: data，但没有输入通道"));
        }
    }

    return diagnostics;
}

}  // namespace keel::deploy
