// Keel 对端网关抽象层：把“Keel 通道 ↔ 外部中间件”的边界做成可测试接口。
//
// 定位（docs/01-architecture.md §12.2、docs/16-dependencies.md §8）：
//   - 网关是**进程外**边界，不放在控制环中间。DDS / ROS 2 的发现、线程池、
//     分配器与 CVE 面都留在网关进程里，核心进程不链接对端实现。
//   - 本文件只做字节转发、配置校验与统计，不理解 CDR / IDL / QoS。类型转换与
//     QoS 映射由 IPeerTransport 的具体实现及配置层负责。这里提供的是一个可注入、
//     可单测的接缝，并先把 M-LAT-10（网关单跳附加延迟）的单帧上限量出来。
//   - 通道 ↔ CDR 字节流的类型化边界在 gateway_cdr.h 的 CdrBridge：它不改本文件
//     的类型无关性，但把“DDS 是网关”从抽象口号落成一个可单测的组件。本文件
//     刻意不 include cdr.h，避免所有网关用户为序列化付编译成本。
//
// 方向语义（不变量，改动前先读）：
//   - outbound：Keel → 对端。每个 mapping 打开一个 Subscriber，用 ReadNext 排空
//     积压，再调用 transport->Send。
//   - inbound：对端 → Keel。每个 mapping 创建一个 Publisher，transport->Poll 取
//     一帧后写入对应通道。
//   两个方向都是 **best-effort**：不重试、不阻塞、不把失败包装成成功。
//   out_dropped / in_dropped 必须如实计数，见 GatewayStats 的注释。
//
// 固定帧长（重要）：
//   Keel 通道只记录 slot 大小，不记录每次写入的实际长度；Subscriber 读出的永远
//   是 payload_bytes 字节。因此网关约定帧长为 cfg.payload_bytes：
//     - 出方向：把整槽 payload_bytes 字节原样交给 transport。
//     - 入方向：对端 payload 短于 payload_bytes 时右侧补 0；长于则丢弃并计入
//       in_dropped。需要保留真实长度的协议应把长度编码在载荷内（例如 CDR 头或
//       E2E 头），网关不改写载荷字节。
//   这条约定是当前 channel.h 的接口直接决定的；换成变长帧需要先给通道加长度
//   元数据，而不是在网关里偷偷截断。
//   另外，当前 GatewayConfig 只给一组 payload_bytes / depth，所有映射共用；
//   真实 ROS 2 / DDS 的不同 topic 往往尺寸不同，后续需要把布局下放到 per-route
//   配置，而不是让整个网关迁就最大的那一路。
//
// 线程模型：
//   Gateway 是单线程对象（数据面单写者 / 单读者）。Start / Poll / stats /
//   PrintStats 必须在同一线程调用；不要把 Gateway 当线程安全容器使用。
//   IPeerTransport::Poll 与 Send 也不得阻塞：Poll 没数据立即返回 false，
//   Send 在队列满 / 连接断时返回 false，由网关计数。

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "keel/channel.h"

namespace keel {

/// 外部协议适配器的抽象。真实实现会是 DDS/ROS 2，测试里用假实现。
///
/// 为什么是抽象类而不是模板：见 Gateway 的类注释。简单说，传输后端要在运行期
/// 按部署配置选择（Fast DDS / ROS 2 / 假实现），并且必须能跨编译单元只暴露一个
/// 稳定接口；模板会把 Gateway 的循环按后端复制一遍，破坏这个接缝。
class IPeerTransport {
public:
    virtual ~IPeerTransport() = default;

    /// 把一段字节发到对端。返回 false 表示失败（连接断、队列满）。
    /// `data` 只在本次调用期间有效：实现若要异步发送必须自己拷贝。
    virtual bool Send(const std::string& topic, const void* data, size_t len) = 0;

    /// 轮询对端来的一条。返回 false 表示当前没有数据。
    /// `out` 由实现写入，返回时应已填充。实现不得阻塞。
    virtual bool Poll(std::string* topic, std::vector<uint8_t>* payload) = 0;

    /// 传输层标识，用于统计与诊断。返回的字符串生命周期应覆盖 Gateway。
    virtual const char* name() const = 0;
};

struct GatewayConfig {
    /// 诊断名。空名不参与路由，也不导致 Start 失败；通道名 / topic 名则不允许为空。
    std::string name;

    /// 出方向：Keel 通道名 -> 对端 topic
    std::vector<std::pair<std::string, std::string>> outbound;

    /// 入方向：对端 topic -> Keel 通道名
    std::vector<std::pair<std::string, std::string>> inbound;

    /// 单帧字节数。Keel 通道没有 per-frame 长度，见文件头“固定帧长”。
    size_t payload_bytes = 64;

    /// Keel 侧槽位数，必须是 2 的幂，且必须与已存在通道的实际布局一致。
    size_t depth = 8;

    /// 单帧转换预算。出方向一帧从 ReadNext 到 Send 返回超过它计一次 overrun；
    /// 0 表示不做预算判定（仍会记录 max_latency_ns）。单位 ns。
    uint64_t budget_ns = 0;
};

/// 网关统计。所有字段都是单线程累加的绝对值，不是速率。
struct GatewayStats {
    /// 成功交给 transport 的出方向帧数（Send 返回 true）。
    uint64_t out_frames = 0;

    /// 出方向丢失：Send 失败，或通道里的帧在读取前已被覆盖（ReadNext 返回 kTorn）。
    /// “读到但没送出去”的帧一定会落在这里，不允许静默跳过。
    uint64_t out_dropped = 0;

    /// 成功写入 Keel 通道的入方向帧数。
    uint64_t in_frames = 0;

    /// 入方向丢失：未知 topic、载荷超长，或目标通道环满（kQueue 下 PublishEx 返回
    /// kFull）。transport 已经交出来的帧只要没能写进通道就计一次。
    uint64_t in_dropped = 0;

    /// 出方向单帧耗时超过 cfg.budget_ns 的次数；budget_ns == 0 时恒为 0。
    uint64_t overruns = 0;

    /// 出方向观测到的最大单帧耗时（ReadNext 开始 → Send 返回）。
    /// 失败帧同样记录：失败也可能很慢。M-LAT-10 的 p99 需要直方图，这里先给
    /// 上界，避免为了统计在热路径上引入分配。
    uint64_t max_latency_ns = 0;

    // 口径提醒：从网关挂上读槽之后发布的出方向帧，最终一定落在 out_frames 或
    // out_dropped 之一。Start 之前已发布的帧不会重放，也不计入任何一边。
};

/// 网关：一头接 Keel 通道，一头接 IPeerTransport。
///
/// 为什么 IPeerTransport 是抽象类而不是模板参数：
///   1. 后端在运行期由部署配置决定，网关进程需要“一个二进制 + 多个后端实现”；
///      `unique_ptr<IPeerTransport>` 让具体 DDS 类型不出现在 Gateway 的签名里。
///   2. 测试只需要注入 FakeTransport，不必为每种假实现实例化一份 Gateway，
///      也不会让测试与真实 DDS 头文件产生编译依赖。
///   3. 每帧一次虚调用（约几 ns）相对 500 µs 的 M-LAT-10 目标是噪声；换来的是
///      稳定 ABI、可动态加载和清晰的进程边界。
///   模板（或 CRTP）能在理论上省掉这次虚调用，但会把后端类型泄漏到 Gateway 的
///   每个调用点，并使运行期选择、单独编译与故障注入都变复杂，不划算。
class Gateway {
public:
    /// 接管 transport。配置此时还不生效，Start() 才建通道句柄。
    Gateway(GatewayConfig cfg, std::unique_ptr<IPeerTransport> transport)
        : cfg_(std::move(cfg)), transport_(std::move(transport)) {}

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    /// 建好 Keel 侧通道句柄。返回 false 表示配置非法（通道名重复、空名等）或
    /// 通道状态不满足要求：
    ///   - 出方向通道必须已存在，且 payload_bytes / depth 与实际布局一致；
    ///   - 入方向通道必须尚不存在（由本网关创建）；
    ///   - transport 不能为空。
    ///
    /// 校验失败不会留下仍在使用的句柄：已打开的 Subscriber 会归还读槽，已创建的
    /// Publisher 会关闭映射（段名的回收语义由 PAL 决定）。成功后再次调用是幂等的。
    bool Start() {
        if (started_)
            return true;
        if (transport_ == nullptr)
            return false;
        if (!ValidateConfig())
            return false;

        frame_.assign(cfg_.payload_bytes, 0);
        in_payload_.reserve(cfg_.payload_bytes);  // 入方向热路径不再反复扩容

        outbound_.reserve(cfg_.outbound.size());
        for (const auto& mapping : cfg_.outbound) {
            auto sub = Subscriber::Open(MakeChannelOptions(mapping.first));
            if (!sub.has_value()) {
                ResetRoutes();
                return false;
            }
            outbound_.push_back(OutboundRoute{mapping.second, std::move(*sub)});
        }

        inbound_.reserve(cfg_.inbound.size());
        for (const auto& mapping : cfg_.inbound) {
            auto pub = Publisher::Create(MakeChannelOptions(mapping.second));
            if (!pub.has_value()) {
                ResetRoutes();
                return false;
            }
            inbound_.push_back(InboundRoute{mapping.first, std::move(*pub)});
        }

        started_ = true;
        return true;
    }

    /// 推进一轮：把 Keel 通道里积压的帧发出去，把对端来的帧写进 Keel 通道。
    /// 返回本轮处理的帧数。
    ///
    /// “处理”包括被丢弃的帧：从通道读到但 Send 失败、从 transport 取到但写不进
    /// 通道，都算处理过一次。没有数据时立即返回 0，不 sleep、不 spin。
    /// 每个方向每轮最多处理 kMaxFramesPerPoll 帧，保证 Poll 的耗时只与当前积压
    /// 有关，不被持续输入的 transport 拖成无限循环；剩余帧留到下一轮。
    size_t Poll() {
        if (!started_)
            return 0;
        size_t processed = PollOutbound();
        processed += PollInbound();
        return processed;
    }

    const GatewayStats& stats() const { return stats_; }

    /// 打印汇总。没有 p99：那需要直方图，属于 metrics 层，见 docs/11-metrics.md。
    void PrintStats(std::FILE* out = stdout) const {
        if (out == nullptr)
            out = stdout;
        const char* transport_name = transport_ != nullptr ? transport_->name() : nullptr;
        std::fprintf(out, "gateway %s  transport=%s  state=%s\n",
                     cfg_.name.empty() ? "(unnamed)" : cfg_.name.c_str(),
                     transport_name != nullptr ? transport_name : "(none)",
                     started_ ? "started" : "stopped");
        std::fprintf(out,
                     "  out_frames=%llu out_dropped=%llu in_frames=%llu in_dropped=%llu "
                     "overruns=%llu max_latency_ns=%llu (%.2f us)\n",
                     static_cast<unsigned long long>(stats_.out_frames),
                     static_cast<unsigned long long>(stats_.out_dropped),
                     static_cast<unsigned long long>(stats_.in_frames),
                     static_cast<unsigned long long>(stats_.in_dropped),
                     static_cast<unsigned long long>(stats_.overruns),
                     static_cast<unsigned long long>(stats_.max_latency_ns),
                     static_cast<double>(stats_.max_latency_ns) / 1000.0);
    }

    /// 网关自身是否健康（传输层失败不计入，只看配置与通道状态）。
    /// 未 Start、transport 为空、或任一侧句柄失效都返回 false。环满 / Send 失败
    /// 属于 best-effort 的正常损耗，只进统计，不改变健康状态。
    bool healthy() const {
        if (!started_ || transport_ == nullptr)
            return false;
        for (const OutboundRoute& route : outbound_) {
            if (!route.subscriber.valid())
                return false;
        }
        for (const InboundRoute& route : inbound_) {
            if (!route.publisher.valid())
                return false;
        }
        return true;
    }

private:
    using Clock = std::chrono::steady_clock;

    /// 入方向每轮、出方向每条路由每轮的处理上限。防止 transport 永远有数据时
    /// Poll 不返回；100 帧级别的积压一次就能排空（测试与常见网关轮询周期都远低于此）。
    static constexpr size_t kMaxFramesPerPoll = 4096;

    /// Keel 通道布局参数，必须与通道创建者一致。GatewayConfig 没有这个字段，
    /// 因此统一用 ChannelOptions 的默认值 4；出方向通道若用了别的值，
    /// Subscriber::Open 会因布局不匹配而失败（Start 返回 false）。
    /// 入方向通道由网关创建，外部 Subscriber 也必须用 max_subscribers=4 打开。
    static constexpr size_t kMaxSubscribers = 4;

    struct OutboundRoute {
        std::string topic;
        Subscriber subscriber;
    };

    struct InboundRoute {
        std::string topic;
        Publisher publisher;
    };

    static bool IsPowerOfTwo(size_t v) { return v != 0 && (v & (v - 1)) == 0; }

    static bool Contains(const std::vector<std::string>& values, const std::string& value) {
        for (const std::string& item : values) {
            if (item == value)
                return true;
        }
        return false;
    }

    /// 配置必须在**产生任何副作用之前**全部校验完。
    ///
    /// 拒绝规则：
    ///   - 空通道名 / 空 topic；
    ///   - 同一通道名出现在出方向和入方向（语义冲突）；
    ///   - 任一方向内部重复通道名（映射不唯一）；
    ///   - 任意重复 topic（包括跨方向）。跨方向同 topic 会形成
    ///     Keel→对端→Keel 的回环，必须在配置期拒绝，而不是运行期靠丢帧兜底。
    bool ValidateConfig() const {
        if (cfg_.payload_bytes == 0 || cfg_.payload_bytes > std::numeric_limits<uint32_t>::max()) {
            return false;
        }
        if (!IsPowerOfTwo(cfg_.depth) || cfg_.depth > std::numeric_limits<uint32_t>::max()) {
            return false;
        }

        std::vector<std::string> channels;
        std::vector<std::string> topics;
        channels.reserve(cfg_.outbound.size() + cfg_.inbound.size());
        topics.reserve(cfg_.outbound.size() + cfg_.inbound.size());

        for (const auto& mapping : cfg_.outbound) {
            if (mapping.first.empty() || mapping.second.empty())
                return false;
            if (Contains(channels, mapping.first) || Contains(topics, mapping.second))
                return false;
            channels.push_back(mapping.first);
            topics.push_back(mapping.second);
        }
        for (const auto& mapping : cfg_.inbound) {
            if (mapping.first.empty() || mapping.second.empty())
                return false;
            if (Contains(topics, mapping.first) || Contains(channels, mapping.second))
                return false;
            channels.push_back(mapping.second);
            topics.push_back(mapping.first);
        }
        return true;
    }

    ChannelOptions MakeChannelOptions(const std::string& name) const {
        ChannelOptions opts;
        opts.name = name;
        opts.payload_bytes = cfg_.payload_bytes;
        opts.depth = cfg_.depth;
        opts.max_subscribers = kMaxSubscribers;
        // 入方向用 kQueue：环满时 PublishEx 返回 kFull，网关才能如实计 in_dropped。
        // 出方向虽然显式调用 ReadNext（不受 delivery 影响），这里也保持 kQueue，
        // 表达“网关排空 FIFO、不静默跳帧”的意图。
        opts.delivery = Delivery::kQueue;
        return opts;
    }

    void ResetRoutes() {
        outbound_.clear();
        inbound_.clear();
        frame_.clear();
    }

    static uint64_t ElapsedNs(Clock::time_point begin, Clock::time_point end) {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count());
    }

    /// 出方向：逐路由排空当前积压。用 ReadNext 而不是 Read，是为了让每一帧都有
    /// 明确归宿：kOk 去 Send，kTorn（已被写者覆盖）计 out_dropped。若在 kLatest
    /// 通道上调用 Read，网关会静默跳到最新帧，统计就无法满足
    /// out_frames + out_dropped == Start 之后发布的帧数。
    size_t PollOutbound() {
        size_t processed = 0;
        for (OutboundRoute& route : outbound_) {
            for (size_t i = 0; i < kMaxFramesPerPoll; ++i) {
                const Clock::time_point begin = Clock::now();
                const dp::ReadStatus status =
                    route.subscriber.ReadNext(frame_.data(), frame_.size());
                if (status == dp::ReadStatus::kEmpty)
                    break;
                if (status != dp::ReadStatus::kOk) {
                    if (status == dp::ReadStatus::kTorn) {
                        ++stats_.out_dropped;
                        ++processed;
                        continue;
                    }
                    // kTooSmall / kNotInitialized 是配置或句柄错误，继续循环只会空转。
                    break;
                }

                const bool sent = transport_->Send(route.topic, frame_.data(), frame_.size());
                const uint64_t elapsed_ns = ElapsedNs(begin, Clock::now());
                if (elapsed_ns > stats_.max_latency_ns)
                    stats_.max_latency_ns = elapsed_ns;
                if (cfg_.budget_ns != 0 && elapsed_ns > cfg_.budget_ns)
                    ++stats_.overruns;

                if (sent)
                    ++stats_.out_frames;
                else
                    ++stats_.out_dropped;
                ++processed;
            }
        }
        return processed;
    }

    /// 入方向：transport 每交出一帧，先路由再写入。未知 topic 和超长载荷都不
    /// 截断、不猜测，直接计 in_dropped。
    size_t PollInbound() {
        if (inbound_.empty())
            return 0;  // 没有入方向路由就不要消费 transport，避免无谓丢帧计数

        size_t processed = 0;
        for (size_t i = 0; i < kMaxFramesPerPoll; ++i) {
            in_topic_.clear();
            in_payload_.clear();
            if (!transport_->Poll(&in_topic_, &in_payload_))
                break;
            ++processed;

            InboundRoute* route = FindInbound(in_topic_);
            if (route == nullptr || in_payload_.size() > frame_.size()) {
                ++stats_.in_dropped;
                continue;
            }

            // 固定帧长：尾部补 0，真实字节原样拷入，不改写内容。
            const size_t len = in_payload_.size();
            if (len < frame_.size())
                std::memset(frame_.data() + len, 0, frame_.size() - len);
            if (len != 0)
                std::memcpy(frame_.data(), in_payload_.data(), len);

            const dp::PublishStatus status =
                route->publisher.PublishEx(frame_.data(), frame_.size());
            if (status == dp::PublishStatus::kOk)
                ++stats_.in_frames;
            else
                ++stats_.in_dropped;
        }
        return processed;
    }

    InboundRoute* FindInbound(const std::string& topic) {
        for (InboundRoute& route : inbound_) {
            if (route.topic == topic)
                return &route;
        }
        return nullptr;
    }

    GatewayConfig cfg_;
    std::unique_ptr<IPeerTransport> transport_;

    std::vector<OutboundRoute> outbound_;
    std::vector<InboundRoute> inbound_;

    /// 出方向读缓冲；大小恒为 cfg_.payload_bytes。入方向复用它构造固定帧。
    std::vector<uint8_t> frame_;
    std::string in_topic_;
    std::vector<uint8_t> in_payload_;

    GatewayStats stats_;
    bool started_ = false;
};

}  // namespace keel
