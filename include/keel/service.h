// Keel 服务调用（service/client）：在通道之上构造请求-响应模型。
//
// 数据面原语（channel.h）只有单向 pub/sub，且 ring 是**单写者 / 多读者**（SPMC）。
// 服务调用需要方向相反的两条流，因此本模块用成对的通道表达：
//
//   客户端 i  --Publish-->  req.<i>  --Read-->  服务端
//   服务端    --Publish-->  resp.<i> --Read-->  客户端 i
//
// 为什么是"每槽位一对"而不是"全局一对"：ring 只允许一个写者
// （ring.h 不变量 1）。若 N 个客户端进程共用一条 req 通道，就会有 N 个写者同时推进
// latest_seq，直接破坏单写者不变量（丢帧、读到撕裂的槽）。所以请求方向的写者必须
// "一个客户端一个"。槽位分配不需要额外的分配器：客户端用 Publisher::Create(req.<i>)
// 抢占——Create 对已存在的名字失败，这天然就是一把跨进程的分布式锁。
//
// 响应方向由槽位号固定配对：resp.<i> 只有槽位 i 的客户端读，服务端也只有槽位 i 的
// 请求写。两边不共享任何环形缓冲，所以**多客户端在结构上就不可能串包**；
// correlation id 是第二道保险，负责"同一客户端内"的迟到响应（超时后晚到的回包）。
//
// 术语：Correlation ID 是客户端自己的单调计数器（不复用、不回退）。客户端不保存
// 待处理表，因此超时不会泄漏任何 ID 或内存：迟到的响应只会因 id 不匹配被丢弃。
//
// 线程模型：
//   - ServiceServer 非线程安全，Poll() 必须始终由同一个线程调用（数据面单写者）。
//   - ServiceClient 非线程安全；并发客户端 = 多个 ServiceClient 实例。
//   - Call() 阻塞（带超时），Poll() 非阻塞。
//
// 生命周期：客户端 Open 在 200 ms 租约内等待服务端把 resp 通道与唤醒信号量建好；
// 超时仍没有则返回 nullopt。客户端先死时，服务端持有 req 段的映射会让
// 名字继续存在；ServiceOptions::client_idle_ns 到期后服务端主动释放该槽位（best
// effort，见 Poll 的注释），新客户端才能接管同一个槽位。
//
// 线格式版本：**v1 → v2（2026-12，随服务载荷 TypeId 一起升）**。
//
// 请求/响应头各加了一个 64 位 `type_hash`（`deploy::TypeId::layout_hash`；0 = 发送端
// 没有声明类型）。头部仍然是 32 B——新字段占用原来 `sent_ns` 的位置（偏移 24..32），
// 于是槽位大小、段字节数与内存池预算**完全不变**；`sent_ns` 被移除（客户端从来没有
// 读过它，往返时长客户端自己打点即可）。
//
// 为什么是"换字段"而不是把头加长到 40 B：
//   1. 加长会让每槽 +8 B，deployment.h 的 kServiceHeaderBytes、内存池预算与
//      docs/33 的手算表全部要跟着改，换来的信息却是零；
//   2. 新旧版本仍能读出对方的 client_id / correlation_id（这两个字段的偏移在
//      v1/v2 一致，ReqHeader 下面的 static_assert 钉住），所以"版本不符"可以回一个
//      明确的 kVersionMismatch，而不是连段都打不开、只能以超时收场。
//
// 兼容性规则（类型部分）：
//   - 两端都不声明类型（TypeId 为空 → type_hash = 0）→ 行为与升版本前逐位一致；
//   - 任一端声明了类型 → **接收端**要求发送端的 type_hash 相等；发送端为 0 也拒绝
//     （fail closed：handler 会按声明的布局解释这段内存，"没声明"不能当"匹配"）；
//   - 版本不符 → 服务端回 RespStatus::kVersionMismatch，客户端对 version != kVersion
//     的响应返回 CallStatus::kVersionMismatch。两端都不会把它误当成功。

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "keel/channel.h"
// ServiceOptions 里的请求/响应线格式就是部署层的 deploy::TypeId（与
// ChannelSpec::type 是同一个结构，见 deployment.h）。deployment.h 不 include 本文件，
// 依赖方向是单向的，不会成环。
#include "keel/deployment.h"

namespace keel {

/// 服务描述。服务端与客户端必须给**完全相同**的 request_bytes / response_bytes /
/// depth / max_clients / request_type / response_type：通道布局由它们决定，不一致时
/// Subscriber::Open 会拒绝连接（比静默按错误 stride 读垃圾要好）；尺寸相同但类型
/// 不同时 Open 察觉不了，靠头部 type_hash 在收包时拒绝（见 ServeRequest / CallEx）。
struct ServiceOptions {
    std::string name;            // 服务名，用作通道名前缀
    size_t request_bytes = 64;   // 单次请求最大载荷
    size_t response_bytes = 64;  // 单次响应最大载荷
    size_t depth = 8;            // 每条通道的槽位数，必须是 2 的幂
    size_t max_clients = 4;      // 同时可用的客户端数，即 req/resp 通道对的数量
    /// 槽位空闲多久后可被服务端回收（纳秒）。只影响"客户端异常退出后能否重连"，
    /// 0 表示不回收（槽位会一直占着，直到服务端重启）。
    uint64_t client_idle_ns = 2000000000ull;

    /// 请求/响应线格式（可选）。结构就是 deploy::TypeId（layout_hash + size + name），
    /// 与 ChannelSpec::type 完全一致——"省几个字节"不值得让两层用两套标识。
    ///
    ///   - 空（三项全 0/空）= 不校验：收发两端都不比对 type_hash，行为与升版本前一致；
    ///   - 设置后必须三项齐全，且 size == request_bytes / response_bytes，否则
    ///     ValidOptions 拒绝（Create/Open 返回 nullopt，不会带着错误参数建段）；
    ///   - 接收端声明了类型时，发送端的 type_hash 必须与它相等（发送端 0 也拒绝）。
    deploy::TypeId request_type;
    deploy::TypeId response_type;
};

/// Call() 的结果细分。`Call()` 只返回长度，需要区分"超时 / 空响应 / 截断"时用
/// `CallEx()`。
enum class CallStatus {
    kOk,               // 成功，bytes 为响应长度（可能是截断后的长度）
    kTimeout,          // 超时：没在 deadline 内等到响应（服务端没起来/没在 Poll）
    kInvalidArgument,  // 参数非法
    kNotOpen,          // 客户端未 Open
    kPublishFailed,    // 请求发布失败（通道未初始化等，非环满）
    kQueueFull,        // 请求环满且一直等到超时：服务端没来取
    kTooSmall,         // resp_cap 小于响应长度，已按 resp_cap 截断写入
    kNoServer,         // 响应通道不可用
    kServerError,      // 服务端报错（未设置 handler / 请求被拒 / 响应头非法）
    kTypeMismatch,     // 请求或响应的线格式与对端声明的 TypeId 不符
    kVersionMismatch,  // 对端协议版本不同（新旧版本二进制混跑）
};

/// 一次调用的完整结果。
struct CallResult {
    CallStatus status = CallStatus::kInvalidArgument;
    size_t bytes = 0;
};

/// Call() 的负返回码。>= 0 为响应字节数，0 为超时。
constexpr int kCallBadArgument = -1;
constexpr int kCallNotOpen = -2;
constexpr int kCallPublishFailed = -3;
constexpr int kCallQueueFull = -4;
constexpr int kCallTooSmall = -5;
constexpr int kCallNoServer = -6;
constexpr int kCallServerError = -7;
constexpr int kCallTypeMismatch = -8;
constexpr int kCallVersionMismatch = -9;

namespace service_detail {

constexpr uint32_t kReqMagic = 0x4B535651u;   // "KSVQ"
constexpr uint32_t kRespMagic = 0x4B535652u;  // "KSVR"
/// 线格式版本。**v2 起请求/响应头带 type_hash**（v1 的 24..32 B 是 sent_ns）。
///
/// 为什么必须显式升：同一段共享内存上，旧二进制会把 type_hash 当成时间戳（它只回显、
/// 不参与判断），新二进制会把旧时间戳当成类型哈希——不升版本的话两端都"看起来能跑"，
/// 类型校验被一个随机时间戳静默绕过。升版本后旧端被明确拒绝，不会静默错配。
///
/// 为什么是 2 而不是直接 100/日期：版本是**线格式**的代数，只增不改；v1 与 v2 的
/// 唯一差别就是头部最后 8 字节的语义，3 留给下一次真正的布局变化。
constexpr uint16_t kVersion = 2;
constexpr size_t kMaxClients = 64;
constexpr size_t kMaxPayloadBytes = 1u << 20;
constexpr size_t kMaxRequestsPerSlotPerPoll = 64;
constexpr uint64_t kLeaseTimeoutNs = 5ull * 1000 * 1000 * 1000;

/// 客户端还没出现时，服务端多久重试一次挂接请求通道。
constexpr uint64_t kAttachRetryNs = 1ull * 1000 * 1000;
/// 请求环满时的重试间隔（不无限阻塞）。
constexpr uint64_t kQueueFullRetryNs = 50ull * 1000;
/// 单次唤醒最长睡眠：到点后重新校验 deadline，避免长时间睡死。
constexpr uint64_t kWaitSliceNs = 100ull * 1000 * 1000;

/// 响应状态位。
enum class RespStatus : uint16_t {
    kOk = 0,
    kTruncated = 1,        // handler 返回长度 > out_cap，已截断
    kNoHandler = 2,        // 服务端没有 SetHandler
    kBadRequest = 3,       // 请求头非法（payload_len 越界等）
    kVersionMismatch = 4,  // 请求头的协议版本与本端不同（旧版/新版混跑）
    kTypeMismatch = 5,     // 请求的 type_hash 与本端声明的 request_type 不符
};

/// 请求头：定长 32 B，直接压在通道槽位开头，载荷紧随其后。
///
/// 偏移是线格式的一部分（v1/v2 的 client_id / correlation_id 偏移刻意保持一致，
/// 见下面的 static_assert）：服务端因此能从**任意版本**的请求头里读出这两个字段，
/// 把"版本不符"回成一个明确的错误，而不是丢弃后让调用方超时。
struct ReqHeader {
    uint32_t magic = kReqMagic;
    uint16_t version = kVersion;
    uint16_t reserved = 0;
    uint32_t client_id = 0;       // 槽位号，服务端据此校验没串槽
    uint32_t payload_len = 0;     // 载荷字节数（<= request_bytes）
    uint64_t correlation_id = 0;  // 客户端单调 ID，响应原样回显
    /// 请求线格式的 layout_hash；0 = 发送端没有声明类型（接收端声明了就拒绝）。
    /// v1 的这个位置是 sent_ns（客户端发送时刻，只被服务端回显、从未被读取）。
    uint64_t type_hash = 0;
};

/// 响应头：定长 32 B，与请求头同构，便于对照排错。
struct RespHeader {
    uint32_t magic = kRespMagic;
    uint16_t version = kVersion;
    uint16_t status = 0;  // RespStatus
    uint32_t client_id = 0;
    uint32_t payload_len = 0;
    uint64_t correlation_id = 0;  // 回显请求的 ID
    /// 响应线格式的 layout_hash；0 = 服务端没有声明响应类型（客户端声明了就拒绝）。
    uint64_t type_hash = 0;
};

static_assert(sizeof(ReqHeader) == 32, "request header must stay 32 bytes");
static_assert(sizeof(RespHeader) == 32, "response header must stay 32 bytes");
static_assert(std::is_trivially_copyable<ReqHeader>::value, "header must be trivially copyable");
static_assert(std::is_trivially_copyable<RespHeader>::value, "header must be trivially copyable");
// 跨版本回包的前提：v1/v2 的这两个字段偏移一致。改布局时先想清楚"旧端还能不能
// 被明确拒绝"——偏移一乱，版本不符就只能丢弃 + 超时。
static_assert(offsetof(ReqHeader, client_id) == 8, "client_id 偏移是跨版本约定");
static_assert(offsetof(ReqHeader, correlation_id) == 16, "correlation_id 偏移是跨版本约定");
static_assert(offsetof(RespHeader, client_id) == 8, "client_id 偏移是跨版本约定");
static_assert(offsetof(RespHeader, correlation_id) == 16, "correlation_id 偏移是跨版本约定");

/// 单调时钟。这里用 steady_clock 而不是 pal::MonotonicNs()：本头文件是只依赖
/// channel.h 与 deployment.h（两者都是 header-only）的纯头文件实现，而 pal 的
/// 时钟实现在单独的 .cc 里（本仓库的 libstdc++ 里 steady_clock 就是
/// CLOCK_MONOTONIC，见 pal/clock.h 的映射说明）。只用于超时/时长，不做跨机比较。
inline uint64_t NowNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

inline uint64_t AddSaturated(uint64_t a, uint64_t b) {
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    return a > kMax - b ? kMax : a + b;
}

/// 一个方向的类型声明是否可用：要么完全没写（不校验），要么三项齐全且与槽位
/// 字节数一致。部分填写与"尺寸和槽位对不上"都在这里拒绝——建出一个 type.size
/// 与 payload 不一致的段，等于让 handler 按错误长度解释载荷。
inline bool ValidType(const deploy::TypeId& type, size_t payload_bytes) {
    if (type.empty()) {
        return true;
    }
    return type.valid() && type.size == payload_bytes;
}

inline bool ValidOptions(const ServiceOptions& opts) {
    const bool name_ok = !opts.name.empty() && opts.name.size() <= 96;
    const bool req_ok = opts.request_bytes > 0 && opts.request_bytes <= kMaxPayloadBytes;
    const bool resp_ok = opts.response_bytes > 0 && opts.response_bytes <= kMaxPayloadBytes;
    const bool depth_ok = detail::PowerOfTwo(opts.depth) && opts.depth <= kMaxPayloadBytes;
    const bool clients_ok = opts.max_clients > 0 && opts.max_clients <= kMaxClients;
    const bool req_type_ok = ValidType(opts.request_type, opts.request_bytes);
    const bool resp_type_ok = ValidType(opts.response_type, opts.response_bytes);
    return name_ok && req_ok && resp_ok && depth_ok && clients_ok && req_type_ok && resp_type_ok;
}

inline size_t ReqSlotBytes(const ServiceOptions& opts) {
    return sizeof(ReqHeader) + opts.request_bytes;
}

inline size_t RespSlotBytes(const ServiceOptions& opts) {
    return sizeof(RespHeader) + opts.response_bytes;
}

/// 请求通道：客户端写、服务端读。kQueue 保证"按序、不覆盖未读请求"。
inline ChannelOptions ReqChannel(const ServiceOptions& opts, size_t slot) {
    ChannelOptions ch;
    ch.name = "svc." + opts.name + ".req." + std::to_string(slot);
    ch.payload_bytes = ReqSlotBytes(opts);
    ch.depth = opts.depth;
    ch.max_subscribers = 1;
    ch.delivery = Delivery::kQueue;
    ch.lease_timeout_ns = kLeaseTimeoutNs;
    return ch;
}

/// 响应通道：服务端写、客户端读。kLatest 保证"写者永不阻塞"——客户端超时后
/// 放弃的旧响应会被最新的覆盖，服务端不会因为没人读而卡在 Publish 上。
inline ChannelOptions RespChannel(const ServiceOptions& opts, size_t slot) {
    ChannelOptions ch;
    ch.name = "svc." + opts.name + ".resp." + std::to_string(slot);
    ch.payload_bytes = RespSlotBytes(opts);
    ch.depth = opts.depth;
    ch.max_subscribers = 1;
    ch.delivery = Delivery::kLatest;
    ch.lease_timeout_ns = kLeaseTimeoutNs;
    return ch;
}

/// 唤醒信号量：每个槽位一个。共用一个会丢唤醒——命名信号量一次只叫醒一个等待者，
/// 叫错人时真正该醒的客户端会一直睡到超时。
inline std::string WakeName(const ServiceOptions& opts, size_t slot) {
    return "svc." + opts.name + ".wake." + std::to_string(slot);
}

}  // namespace service_detail

/// 服务端。单线程使用：Poll() 必须始终由同一个线程调用。
class ServiceServer {
public:
    /// 处理函数：读 req，把响应写进 out（容量 out_cap），返回**实际写入的字节数**。
    /// 返回 0 表示空响应；返回 > out_cap 视为违约，服务端会截断到 out_cap。
    /// 必须不抛异常。
    using Handler =
        std::function<size_t(const void* req, size_t req_len, void* out, size_t out_cap)>;

    ServiceServer() = default;
    ServiceServer(const ServiceServer&) = delete;
    ServiceServer& operator=(const ServiceServer&) = delete;
    ServiceServer(ServiceServer&&) noexcept = default;
    ServiceServer& operator=(ServiceServer&&) noexcept = default;

    /// 创建服务端：建 max_clients 条响应通道 + max_clients 个唤醒信号量。
    /// 名字已被占用、参数非法、或资源创建失败时返回 nullopt。
    static std::optional<ServiceServer> Create(const ServiceOptions& opts);

    /// 非阻塞：取走每个槽位已到达的请求，逐一处理并写回响应。返回本次处理的请求数。
    /// 单个槽位每次最多处理 kMaxRequestsPerSlotPerPoll 条，剩下的留给下一次 Poll。
    size_t Poll();

    /// 设置处理函数。必须在开始 Poll 之前调用（之后调用不是线程安全的）。
    void SetHandler(Handler h) { handler_ = std::move(h); }

    /// 累计成功处理的请求数（已发布响应的）。
    uint64_t handled() const {
        return stats_ != nullptr ? stats_->handled.load(std::memory_order_relaxed) : 0;
    }

    /// 当前已挂接的客户端槽位数。
    size_t clients() const {
        return stats_ != nullptr
                   ? static_cast<size_t>(stats_->clients.load(std::memory_order_relaxed))
                   : 0;
    }

    /// 被丢弃的请求数（头非法 / client_id 与槽位不符）。
    uint64_t rejected() const {
        return stats_ != nullptr ? stats_->rejected.load(std::memory_order_relaxed) : 0;
    }

    /// 因载荷线格式不符被拒绝的请求数（本端声明了 request_type 才可能非零）。
    uint64_t type_mismatches() const {
        return stats_ != nullptr ? stats_->type_mismatches.load(std::memory_order_relaxed) : 0;
    }

    /// 因协议版本不符被拒绝的请求数（旧/新版本二进制混跑）。
    uint64_t version_mismatches() const {
        return stats_ != nullptr ? stats_->version_mismatches.load(std::memory_order_relaxed) : 0;
    }

    bool valid() const { return stats_ != nullptr && !slots_.empty(); }
    const std::string& name() const { return opts_.name; }

private:
    struct Slot {
        Subscriber req;      // 服务端是请求通道的读者
        Publisher resp;      // 服务端是响应通道的写者
        pal::Notifier wake;  // 唤醒该槽位的客户端
        uint64_t last_active_ns = 0;
        uint64_t next_try_ns = 0;
    };

    /// 计数器可能被别的线程读（测试/监控），因此放原子；用 unique_ptr 持有是为了
    /// 让 ServiceServer 仍然可移动（std::atomic 不可移动）。
    struct Stats {
        std::atomic<uint64_t> handled{0};
        std::atomic<uint64_t> rejected{0};
        std::atomic<uint64_t> clients{0};
        std::atomic<uint64_t> torn{0};
        std::atomic<uint64_t> type_mismatches{0};
        std::atomic<uint64_t> version_mismatches{0};
    };

    void Attach(size_t index, uint64_t now);
    size_t ServeSlot(size_t index);
    void ServeRequest(size_t index);
    void Respond(size_t index, const service_detail::ReqHeader& req_hdr, uint16_t status,
                 size_t payload_len);

    ServiceOptions opts_;
    std::vector<Slot> slots_;
    std::vector<uint8_t> req_buf_;
    std::vector<uint8_t> resp_buf_;
    Handler handler_;
    std::unique_ptr<Stats> stats_;
};

/// 客户端。每个实例一个线程使用；N 个客户端并发就是 N 个实例。
class ServiceClient {
public:
    ServiceClient() = default;
    ServiceClient(const ServiceClient&) = delete;
    ServiceClient& operator=(const ServiceClient&) = delete;
    ServiceClient(ServiceClient&&) noexcept = default;
    ServiceClient& operator=(ServiceClient&&) noexcept = default;

    /// 打开客户端：抢一个空槽位（Create 请求通道）并接上响应通道与唤醒信号量。
    /// 服务端尚未出现时在租约内等待；超时仍没有 → nullopt。槽位已满 → nullopt。
    static std::optional<ServiceClient> Open(const ServiceOptions& opts);

    /// 发请求并阻塞等响应。
    ///
    /// 返回：
    ///   > 0  响应字节数（handler 违约被截断时是截断后的长度）
    ///   = 0  超时；handler 返回 0 字节的响应也是 0（要区分请用 CallEx）
    ///   < 0  错误码，见 kCall*：
    ///        kCallBadArgument / kCallNotOpen / kCallPublishFailed /
    ///        kCallQueueFull / kCallTooSmall / kCallNoServer / kCallServerError /
    ///        kCallTypeMismatch / kCallVersionMismatch
    ///
    /// 超时后请求仍可能被服务端执行（本模型没有取消机制），其迟到响应会被下一个
    /// Call 按 correlation id 丢弃。超时不产生任何待处理表项，因此不会泄漏 ID。
    int Call(const void* req, size_t req_len, void* resp, size_t resp_cap,
             uint64_t timeout_ns = 100000000ull);

    /// 带状态的版本：区分超时 / 空响应 / 截断。`bytes` 在 kOk、kTooSmall 时有效。
    CallResult CallEx(const void* req, size_t req_len, void* resp, size_t resp_cap,
                      uint64_t timeout_ns);

    bool valid() const { return req_.valid() && resp_.valid(); }
    const std::string& name() const { return opts_.name; }
    size_t slot() const { return slot_; }
    uint64_t timeouts() const { return timeouts_; }
    /// 收到的迟到响应数（correlation id 不匹配，已丢弃）。
    uint64_t stale_responses() const { return stale_; }
    /// 服务端报告"handler 输出被截断"的响应数。
    uint64_t truncated_responses() const { return truncated_; }
    /// 响应头非法（magic / version / client_id / payload_len 越界）的次数。
    uint64_t protocol_errors() const { return protocol_; }
    /// 响应线格式与本端声明的 response_type 不符的次数（同尺寸换序只有这里能发现）。
    uint64_t type_mismatches() const { return type_mismatches_; }

private:
    ServiceOptions opts_;
    size_t slot_ = 0;
    Publisher req_;
    Subscriber resp_;
    pal::Notifier wake_;
    std::vector<uint8_t> req_buf_;
    std::vector<uint8_t> resp_buf_;
    uint64_t next_id_ = 1;
    uint64_t timeouts_ = 0;
    uint64_t stale_ = 0;
    uint64_t truncated_ = 0;
    uint64_t protocol_ = 0;
    uint64_t type_mismatches_ = 0;
};

// ---------------------------------------------------------------------------
// ServiceServer
// ---------------------------------------------------------------------------

inline std::optional<ServiceServer> ServiceServer::Create(const ServiceOptions& opts) {
    if (!service_detail::ValidOptions(opts)) {
        return std::nullopt;
    }
    ServiceServer srv;
    srv.opts_ = opts;
    srv.stats_ = std::make_unique<Stats>();
    srv.slots_.resize(opts.max_clients);
    srv.req_buf_.resize(service_detail::ReqSlotBytes(opts));
    srv.resp_buf_.resize(service_detail::RespSlotBytes(opts));
    for (size_t i = 0; i < opts.max_clients; ++i) {
        // 先建响应通道：客户端 Open 靠它判断"服务端在不在"。
        auto resp = Publisher::Create(service_detail::RespChannel(opts, i));
        if (!resp.has_value()) {
            return std::nullopt;  // 同名服务端已在跑，或段创建失败
        }
        srv.slots_[i].resp = std::move(*resp);
        auto wake = pal::Notifier::Create(service_detail::WakeName(opts, i));
        if (!wake.has_value()) {
            return std::nullopt;
        }
        srv.slots_[i].wake = std::move(*wake);
    }
    return srv;
}

inline size_t ServiceServer::Poll() {
    if (!valid()) {
        return 0;
    }
    size_t done = 0;
    const uint64_t now = service_detail::NowNs();
    for (size_t i = 0; i < slots_.size(); ++i) {
        Slot& slot = slots_[i];
        if (!slot.req.valid()) {
            // 客户端还没来：按 kAttachRetryNs 的节奏重试，不在热点上反复 Create/Open。
            if (now >= slot.next_try_ns) {
                Attach(i, now);
            }
            if (!slot.req.valid()) {
                continue;
            }
        }
        const size_t served = ServeSlot(i);
        done += served;
        if (served != 0) {
            slot.last_active_ns = now;
            continue;
        }
        if (opts_.client_idle_ns != 0 && now - slot.last_active_ns >= opts_.client_idle_ns) {
            // 空闲回收（best effort）：先放掉本端映射，再看名字是否还活着。
            //   - 客户端已死：本句柄是最后一个，名字随之消失，槽位真正空出来；
            //   - 客户端还活着：它自己保持着一个句柄，名字仍在，下次 Poll 重新挂上。
            // 代价：重新挂接时 Ring::AttachReader 会把游标推到最新，因此**恰好**
            // 在这个窗口里发布的一条请求可能被跳过。这是"没有租约/心跳"的代价，
            // 见文件头的说明；阈值默认 2 s，只在长时间静默后触发。
            slot.req = Subscriber{};
            slot.next_try_ns = now;
            stats_->clients.fetch_sub(1, std::memory_order_relaxed);
        }
    }
    return done;
}

inline void ServiceServer::Attach(size_t index, uint64_t now) {
    Slot& slot = slots_[index];
    slot.next_try_ns = service_detail::AddSaturated(now, service_detail::kAttachRetryNs);
    auto req = Subscriber::Open(service_detail::ReqChannel(opts_, index));
    if (!req.has_value()) {
        return;  // 该槽位还没有客户端（或布局和服务端不一致）
    }
    slot.req = std::move(*req);
    slot.last_active_ns = now;
    stats_->clients.fetch_add(1, std::memory_order_relaxed);
}

inline size_t ServiceServer::ServeSlot(size_t index) {
    Slot& slot = slots_[index];
    size_t served = 0;
    for (size_t k = 0; k < service_detail::kMaxRequestsPerSlotPerPoll; ++k) {
        const dp::ReadStatus rs = slot.req.ReadNext(req_buf_.data(), req_buf_.size(), nullptr);
        if (rs == dp::ReadStatus::kTorn) {
            // 已被写者覆盖（正常流程不会发生：kQueue + 单客户端一条在途请求）。
            stats_->torn.fetch_add(1, std::memory_order_relaxed);
            continue;  // 游标已前进，直接跳过这一条
        }
        if (rs != dp::ReadStatus::kOk) {
            break;  // kEmpty / kTooSmall / kNotInitialized
        }
        ServeRequest(index);
        ++served;
    }
    return served;
}

inline void ServiceServer::ServeRequest(size_t index) {
    service_detail::ReqHeader req_hdr;
    std::memcpy(&req_hdr, req_buf_.data(), sizeof req_hdr);
    if (req_hdr.magic != service_detail::kReqMagic) {
        // 连 magic 都不对：没有任何可信字段（含 correlation id），回包只会污染
        // 客户端，直接丢。
        stats_->rejected.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (req_hdr.client_id != static_cast<uint32_t>(index)) {
        // 槽位号不符：可能是别的槽位的段被当成了自己的，correlation id 也不可信。
        stats_->rejected.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (req_hdr.version != service_detail::kVersion) {
        // 版本不符：v1/v2 的 client_id 与 correlation_id 偏移一致（ReqHeader 的
        // static_assert），所以这两个字段仍然可信——回一个明确的 kVersionMismatch，
        // 而不是丢弃后让调用方等到超时（"静默错配"最难排查）。
        stats_->rejected.fetch_add(1, std::memory_order_relaxed);
        stats_->version_mismatches.fetch_add(1, std::memory_order_relaxed);
        Respond(index, req_hdr, static_cast<uint16_t>(service_detail::RespStatus::kVersionMismatch),
                0);
        return;
    }
    if (req_hdr.payload_len > opts_.request_bytes) {
        // 声明越界：不读载荷，回一个明确的 bad request（id 可信）。
        stats_->rejected.fetch_add(1, std::memory_order_relaxed);
        Respond(index, req_hdr, static_cast<uint16_t>(service_detail::RespStatus::kBadRequest), 0);
        return;
    }
    // 载荷线格式：本端声明了 request_type 才校验。发送端 type_hash=0（它没有声明
    // 类型）同样算不符——handler 会按本端声明的布局解释这段内存，把"没声明"当
    // "匹配"等于允许一个未校验的写者往结构化载荷里写任意字节。
    if (opts_.request_type.layout_hash != 0 &&
        (req_hdr.type_hash != opts_.request_type.layout_hash ||
         (opts_.request_type.size != 0 && req_hdr.payload_len < opts_.request_type.size))) {
        stats_->rejected.fetch_add(1, std::memory_order_relaxed);
        stats_->type_mismatches.fetch_add(1, std::memory_order_relaxed);
        Respond(index, req_hdr, static_cast<uint16_t>(service_detail::RespStatus::kTypeMismatch),
                0);
        return;
    }
    if (!handler_) {
        Respond(index, req_hdr, static_cast<uint16_t>(service_detail::RespStatus::kNoHandler), 0);
        return;
    }
    uint16_t status = static_cast<uint16_t>(service_detail::RespStatus::kOk);
    const size_t out_cap = opts_.response_bytes;
    size_t out_len = handler_(req_buf_.data() + sizeof req_hdr, req_hdr.payload_len,
                              resp_buf_.data() + sizeof(service_detail::RespHeader), out_cap);
    if (out_len > out_cap) {
        // handler 违约（声称写了超过容量）：截断，绝不按它说的长度去读/发。
        out_len = out_cap;
        status = static_cast<uint16_t>(service_detail::RespStatus::kTruncated);
    }
    stats_->handled.fetch_add(1, std::memory_order_relaxed);
    Respond(index, req_hdr, status, out_len);
}

inline void ServiceServer::Respond(size_t index, const service_detail::ReqHeader& req_hdr,
                                   uint16_t status, size_t payload_len) {
    service_detail::RespHeader resp_hdr;
    resp_hdr.status = status;
    resp_hdr.client_id = static_cast<uint32_t>(index);
    resp_hdr.payload_len = static_cast<uint32_t>(payload_len);
    resp_hdr.correlation_id = req_hdr.correlation_id;
    // 响应方向同理：服务端声明了 response_type 才写非零哈希，客户端据此校验
    // （客户端声明了 response_type 时，0 会被它当成不符）。
    resp_hdr.type_hash = opts_.response_type.layout_hash;
    std::memcpy(resp_buf_.data(), &resp_hdr, sizeof resp_hdr);
    Slot& slot = slots_[index];
    // kLatest 通道：写者永不阻塞（环满时覆盖最旧），因此 Poll 保持非阻塞。
    if (sizeof resp_hdr + payload_len < resp_buf_.size()) {
        std::memset(resp_buf_.data() + sizeof resp_hdr + payload_len, 0,
                    resp_buf_.size() - sizeof resp_hdr - payload_len);
    }
    slot.resp.PublishEx(resp_buf_.data(), resp_buf_.size());
    // 先发布数据、再 Signal（notify.h 的约定）。
    slot.wake.Signal();
}

// ---------------------------------------------------------------------------
// ServiceClient
// ---------------------------------------------------------------------------

inline std::optional<ServiceClient> ServiceClient::Open(const ServiceOptions& opts) {
    if (!service_detail::ValidOptions(opts)) {
        return std::nullopt;
    }
    const uint64_t deadline = service_detail::NowNs() + 200000000ull;
    for (;;) {
    for (size_t i = 0; i < opts.max_clients; ++i) {
        // 槽位分配就是"Create 请求通道"：同名 Create 在跨进程层面是原子的，因此
        // 两个客户端不可能同时拿到槽位 i，也不需要额外的分配器或注册中心。
        auto req = Publisher::Create(service_detail::ReqChannel(opts, i));
        if (!req.has_value()) {
            continue;  // 槽位已被占用（或残留段还没回收）
        }
        auto resp = Subscriber::Open(service_detail::RespChannel(opts, i));
        if (!resp.has_value()) {
            // 服务端还没起来：丢掉本次 req 段，在租约内再试。
            req.reset();
            continue;
        }
        auto wake = pal::Notifier::Open(service_detail::WakeName(opts, i));
        if (!wake.has_value()) {
            req.reset();
            continue;
        }
        ServiceClient client;
        client.opts_ = opts;
        client.slot_ = i;
        client.req_ = std::move(*req);
        client.resp_ = std::move(*resp);
        client.wake_ = std::move(*wake);
        client.req_buf_.resize(service_detail::ReqSlotBytes(opts));
        client.resp_buf_.resize(service_detail::RespSlotBytes(opts));
        return client;
    }
    if (service_detail::NowNs() >= deadline) {
        return std::nullopt;
    }
    timespec ts{};
    ts.tv_nsec = 1000000;
    nanosleep(&ts, nullptr);
    }
}

inline CallResult ServiceClient::CallEx(const void* req, size_t req_len, void* resp,
                                        size_t resp_cap, uint64_t timeout_ns) {
    if (!valid()) {
        return {CallStatus::kNotOpen, 0};
    }
    if ((req == nullptr && req_len != 0) || req_len > opts_.request_bytes) {
        return {CallStatus::kInvalidArgument, 0};
    }
    if (resp == nullptr && resp_cap != 0) {
        return {CallStatus::kInvalidArgument, 0};
    }

    auto* out = static_cast<uint8_t*>(resp);
    const uint64_t deadline = service_detail::AddSaturated(service_detail::NowNs(), timeout_ns);
    const uint64_t correlation_id = next_id_++;

    service_detail::ReqHeader req_hdr;
    req_hdr.client_id = static_cast<uint32_t>(slot_);
    req_hdr.payload_len = static_cast<uint32_t>(req_len);
    req_hdr.correlation_id = correlation_id;
    // 发送端声明类型时才写非零哈希；接收端据此校验（见 ServeRequest）。
    req_hdr.type_hash = opts_.request_type.layout_hash;
    std::memcpy(req_buf_.data(), &req_hdr, sizeof req_hdr);
    if (req_len != 0) {
        std::memcpy(req_buf_.data() + sizeof req_hdr, req, req_len);
    }

    // 先等读端挂上再发：Ring::AttachReader 把游标推到最新，在它挂上之前发布的
    // 请求会被静默跳过。服务端不在时这里自然走到超时。
    while (req_.subscribers() == 0) {
        if (service_detail::NowNs() >= deadline) {
            ++timeouts_;
            return {CallStatus::kTimeout, 0};
        }
        std::this_thread::sleep_for(std::chrono::microseconds(20));
    }

    // 丢弃上一个（已超时的）调用残留的唤醒计数，之后收到的信号都属于本次调用。
    wake_.Drain();

    for (;;) {
        if (sizeof req_hdr + req_len < req_buf_.size()) {
            std::memset(req_buf_.data() + sizeof req_hdr + req_len, 0,
                        req_buf_.size() - sizeof req_hdr - req_len);
        }
        const dp::PublishStatus ps = req_.PublishEx(req_buf_.data(), req_buf_.size());
        if (ps == dp::PublishStatus::kOk) {
            break;
        }
        if (ps != dp::PublishStatus::kFull) {
            return {CallStatus::kPublishFailed, 0};
        }
        // 环满：重试到 deadline，绝不无限阻塞（服务端可能整个没在 Poll）。
        if (service_detail::NowNs() >= deadline) {
            return {CallStatus::kQueueFull, 0};
        }
        std::this_thread::sleep_for(std::chrono::nanoseconds(service_detail::kQueueFullRetryNs));
    }

    for (;;) {
        const dp::ReadStatus rs = resp_.ReadLatest(resp_buf_.data(), resp_buf_.size(), nullptr);
        if (rs == dp::ReadStatus::kOk) {
            service_detail::RespHeader resp_hdr;
            std::memcpy(&resp_hdr, resp_buf_.data(), sizeof resp_hdr);
            if (resp_hdr.magic != service_detail::kRespMagic) {
                ++protocol_;
                return {CallStatus::kServerError, 0};
            }
            if (resp_hdr.version != service_detail::kVersion) {
                // 对端是另一个线格式版本（例如旧版服务端回 v1 头）：明确报错，
                // 绝不把它的字段按 v2 解释后当成成功响应。
                ++protocol_;
                return {CallStatus::kVersionMismatch, 0};
            }
            if (resp_hdr.client_id != static_cast<uint32_t>(slot_)) {
                ++protocol_;
                return {CallStatus::kServerError, 0};
            }
            if (resp_hdr.correlation_id != correlation_id) {
                // 上一条超时请求的迟到响应：不是我的，丢弃并继续等自己的。
                ++stale_;
                continue;
            }
            if (resp_hdr.payload_len > opts_.response_bytes) {
                ++protocol_;
                return {CallStatus::kServerError, 0};
            }
            // 响应线格式：本端声明了 response_type 才校验。同尺寸不同布局
            // （Pose / PoseSwapped）在这里被拒绝——这是运行期唯一能发现它的地方
            // （Build 期靠 deploy::Validate 的 E_SERVICE_TYPE_MISMATCH）。
            const uint16_t status = resp_hdr.status;
            const bool short_typed =
                opts_.response_type.size != 0 &&
                status == static_cast<uint16_t>(service_detail::RespStatus::kOk) &&
                resp_hdr.payload_len < opts_.response_type.size;
            if (opts_.response_type.layout_hash != 0 &&
                (resp_hdr.type_hash != opts_.response_type.layout_hash || short_typed)) {
                ++type_mismatches_;
                return {CallStatus::kTypeMismatch, 0};
            }
            if (status == static_cast<uint16_t>(service_detail::RespStatus::kNoHandler) ||
                status == static_cast<uint16_t>(service_detail::RespStatus::kBadRequest)) {
                return {CallStatus::kServerError, 0};
            }
            if (status == static_cast<uint16_t>(service_detail::RespStatus::kTypeMismatch)) {
                ++type_mismatches_;
                return {CallStatus::kTypeMismatch, 0};
            }
            if (status == static_cast<uint16_t>(service_detail::RespStatus::kVersionMismatch)) {
                return {CallStatus::kVersionMismatch, 0};
            }
            const size_t len = resp_hdr.payload_len;
            if (status == static_cast<uint16_t>(service_detail::RespStatus::kTruncated)) {
                ++truncated_;  // 服务端侧截断：即使下面因缓冲不够也照样记账
            }
            if (len > resp_cap) {
                // 调用方缓冲太小：按 resp_cap 截断写入并报错（长度已给在 bytes 里）。
                if (resp_cap != 0) {
                    std::memcpy(out, resp_buf_.data() + sizeof resp_hdr, resp_cap);
                }
                return {CallStatus::kTooSmall, resp_cap};
            }
            if (len != 0) {
                std::memcpy(out, resp_buf_.data() + sizeof resp_hdr, len);
            }
            return {CallStatus::kOk, len};
        }
        if (rs == dp::ReadStatus::kNotInitialized) {
            return {CallStatus::kNoServer, 0};
        }
        // kEmpty / kTorn / kTooSmall：还没到，睡到下一个截止点再试。
        const uint64_t now = service_detail::NowNs();
        if (now >= deadline) {
            ++timeouts_;
            return {CallStatus::kTimeout, 0};
        }
        wake_.Wait(std::min(deadline - now, service_detail::kWaitSliceNs));
    }
}

inline int ServiceClient::Call(const void* req, size_t req_len, void* resp, size_t resp_cap,
                               uint64_t timeout_ns) {
    const CallResult result = CallEx(req, req_len, resp, resp_cap, timeout_ns);
    switch (result.status) {
        case CallStatus::kOk:
            return result.bytes > static_cast<size_t>(std::numeric_limits<int>::max())
                       ? std::numeric_limits<int>::max()
                       : static_cast<int>(result.bytes);
        case CallStatus::kTimeout:
            return 0;
        case CallStatus::kInvalidArgument:
            return kCallBadArgument;
        case CallStatus::kNotOpen:
            return kCallNotOpen;
        case CallStatus::kPublishFailed:
            return kCallPublishFailed;
        case CallStatus::kQueueFull:
            return kCallQueueFull;
        case CallStatus::kTooSmall:
            return kCallTooSmall;
        case CallStatus::kNoServer:
            return kCallNoServer;
        case CallStatus::kServerError:
            return kCallServerError;
        case CallStatus::kTypeMismatch:
            return kCallTypeMismatch;
        case CallStatus::kVersionMismatch:
            return kCallVersionMismatch;
    }
    return kCallServerError;
}

}  // namespace keel
