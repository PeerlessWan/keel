// Keel QoS 契约模型与两端兼容性判定（header-only）。
//
// 对应 docs/01-architecture.md §4.3「QoS 契约（6 个维度，不是 20 个）」与 §5.3
// 「QoS 契约两端兼容」。DDS 有 22 个策略，这里只保留能被加载期静态校验、且不兼容
// 能用一句人话讲清楚的那几个：reliability / durability / history（含 depth）/
// deadline / lifespan / liveliness。
//
// 本文件只做**契约判定**，不做传输实现，也不依赖 PAL 与数据面：装配器、keel analyze
// 与 CI 共用同一份判定，不兼容即拒绝启动（docs §5.3），而不是运行期静默降级。
// 把 QoS 落到数据面是 ToChannelParams 的事，那一步是有损的，损失写在它的注释里。
//
// 判定方向：CheckCompatibility(offered, requested)，offered 是发布端声明，
// requested 是订阅端要求。reliable 发布者可以满足 best_effort 订阅者，反过来不行。
//
// 时间字段统一用纳秒（*_ns）。0 的含义**按方向和字段**不同，这是本文件最容易读错
// 的地方：
//   - requested.deadline_ns == 0：订阅方不设截止期，任何提供方都满足。
//   - offered.deadline_ns   == 0：发布方不承诺截止期（等价 DDS 的无限期），
//     满足不了任何有限 deadline 请求。
// liveliness_ns 同理；lifespan_ns 不参与两端判定（它约束样本自身的时效，不是契约）。

#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace keel {

/// 可靠性：样本丢了要不要重传。
enum class Reliability {
    kBestEffort,  // 不重传；丢就丢了
    kReliable,    // 重传直到送达或超时
};

/// 持久性：晚加入的订阅者能不能收到加入之前的历史样本。
enum class Durability {
    kVolatile,        // 只投递给已存在的订阅者
    kTransientLocal,  // 发布者保留历史，晚加入者可以补收（地图、标定）
};

/// 历史：保留多少样本。
enum class History {
    kKeepLast,  // 只保留最近 depth 条
    kKeepAll,   // 保留全部未消费样本（深度无界）
};

/// 一条通道的两端 QoS 声明。默认值是最弱的一档（best_effort / volatile /
/// keep_last(1)），与 DDS 的默认一致：不声明就不承诺任何东西。
struct Qos {
    Reliability reliability = Reliability::kBestEffort;
    Durability durability = Durability::kVolatile;
    History history = History::kKeepLast;
    size_t depth = 1;            // 仅 keep_last 有意义：保留的样本条数
    uint64_t deadline_ns = 0;    // 期望的最大发布间隔；0 = 不设
    uint64_t lifespan_ns = 0;    // 样本最大有效期；0 = 无限
    uint64_t liveliness_ns = 0;  // 发布者存活租期；0 = 不设

    static Qos Sensor() {
        Qos q;
        q.reliability = Reliability::kBestEffort;
        q.history = History::kKeepLast;
        q.depth = 5;
        return q;
    }
    static Qos Control() {
        Qos q;
        q.reliability = Reliability::kReliable;
        q.history = History::kKeepLast;
        q.depth = 10;
        q.deadline_ns = 10ull * 1000 * 1000;
        return q;
    }
    static Qos Derived() {
        Qos q;
        q.reliability = Reliability::kReliable;
        q.history = History::kKeepLast;
        q.depth = 1;
        return q;
    }
    static Qos TransientLocal() {
        Qos q;
        q.reliability = Reliability::kReliable;
        q.durability = Durability::kTransientLocal;
        q.history = History::kKeepLast;
        q.depth = 1;
        return q;
    }
};

/// deadline 超期只用于上报。返回 true 表示该记一笔，不在这里重传。
inline bool DeadlineMissed(uint64_t previous_publish_ns, uint64_t now_ns, uint64_t deadline_ns) {
    if (deadline_ns == 0 || previous_publish_ns == 0 || now_ns < previous_publish_ns) {
        return false;
    }
    return now_ns - previous_publish_ns > deadline_ns;
}

/// 一条两端不兼容。field 是稳定的字段名（测试与日志按它断言），detail 给人看。
struct Incompatibility {
    std::string field;   // "reliability" / "durability" / "deadline" ...
    std::string detail;  // 人类可读，含两端取值
};

/// 判定 offered 能否满足 requested（DDS 的 Requested/Offered 兼容性）。
///
/// 规则（与 docs §4.3 / §5.3 一致，检查顺序固定为 reliability → durability →
/// deadline → liveliness → history → depth）：
///
///   reliability  requested=reliable 而 offered=best_effort
///   durability   requested=transient_local 而 offered=volatile
///   deadline     requested>0 且 offered==0（无限期）或 offered>requested
///   liveliness   同 deadline
///   history      requested=keep_all 而 offered=keep_last
///   depth        requested.depth > offered.depth
///
/// 返回空表示兼容；允许多条不兼容同时返回（一次报全，避免修一条重启一次）。
inline std::vector<Incompatibility> CheckCompatibility(const Qos& offered, const Qos& requested);

/// 把 QoS 转成一行摘要（诊断用）。字段名与 Qos 成员一致，时间统一为纳秒整数，
/// 不做单位换算：日志里 grep 得到，也不会出现 1.5e+07 这种看不清的写法。
inline std::string ToString(const Qos& q);

/// keep_all 在数据面上的映射值（哨兵）。
///
/// keep_all 语义上要求"保留全部历史"，深度无上界；而数据面的环必须定长。这里用
/// size_t 最大值表示"无界"，调用方看到它必须显式拒绝或给出部署上限，**不能**直接
/// 拿去建环。用哨兵而不是报错，是因为 ChannelParams 没有错误通道，且 header-only
/// 层不应替调用方决定"拒绝启动"还是"截断到某个上限"。
inline constexpr size_t kKeepAllDepth = std::numeric_limits<size_t>::max();

/// 从 QoS 推导出数据面需要的通道参数（depth、delivery 的 bool 形式）。
struct ChannelParams {
    size_t depth = 1;
    bool queue_semantics = false;  // true 时用 kQueue（环满则背压）
    bool drop_oldest = false;      // best_effort + keep_last：丢最旧的未借用槽
};

/// 把 QoS 投影到数据面通道参数。
///
///   depth            keep_last → max(1, q.depth)（0 视为未声明，环不允许 0 槽）；
///                    keep_all  → kKeepAllDepth（无界哨兵）
///   queue_semantics  reliable / keep_all / transient_local 任一成立 → true
///
/// `queue_semantics` 为 true 表示数据面必须用 kQueue（不覆盖未消费的槽、写者在满处
/// 等待）。reliable 要求不丢样本；keep_all 要求不覆盖历史；transient_local 要求
/// 历史留得住——三者都只能是 kQueue。`drop_oldest` 为 true 时 best_effort + keep_last
/// 走丢最旧未借用槽，不再投影成 kLatest。
///
/// 这个投影是**有损**的，下列语义不进入 ChannelParams：
///   - deadline / liveliness：需要在事件层（超期告警、失联检测）另行落实；
///   - lifespan：需要在投递前按样本时间戳丢弃，ChannelParams 表达不了；
///   - durability 的晚加入者历史回放：kQueue 只保证"不覆盖"，不保证发现层会把
///     历史样本重放给新订阅者；
///   - reliability 的跨机重传：进程内通道恒可靠，跨机由传输层负责。
///
/// depth 是**逻辑深度**，不是环的槽位数：数据面要求 slot_count 是 2 的幂
/// （include/keel/dp/ring.h），装配器仍需用 deploy::RoundUpPow2 取整。
inline ChannelParams ToChannelParams(const Qos& q);

namespace detail {

inline const char* QosReliabilityName(Reliability value) {
    switch (value) {
        case Reliability::kBestEffort:
            return "best_effort";
        case Reliability::kReliable:
            return "reliable";
    }
    return "unknown";
}

inline const char* QosDurabilityName(Durability value) {
    switch (value) {
        case Durability::kVolatile:
            return "volatile";
        case Durability::kTransientLocal:
            return "transient_local";
    }
    return "unknown";
}

inline const char* QosHistoryName(History value) {
    switch (value) {
        case History::kKeepLast:
            return "keep_last";
        case History::kKeepAll:
            return "keep_all";
    }
    return "unknown";
}

}  // namespace detail

inline std::vector<Incompatibility> CheckCompatibility(const Qos& offered, const Qos& requested) {
    std::vector<Incompatibility> problems;

    if (requested.reliability == Reliability::kReliable &&
        offered.reliability == Reliability::kBestEffort) {
        problems.push_back(Incompatibility{
            "reliability", "请求方要求 reliable，提供方仅提供 best_effort：样本丢失后不会重传"});
    }

    if (requested.durability == Durability::kTransientLocal &&
        offered.durability == Durability::kVolatile) {
        problems.push_back(Incompatibility{"durability",
                                           "请求方要求 transient_local，提供方只有 volatile："
                                           "晚加入的订阅者收不到历史样本"});
    }

    if (requested.deadline_ns > 0) {
        if (offered.deadline_ns == 0) {
            problems.push_back(Incompatibility{
                "deadline", "请求方要求 deadline_ns=" + std::to_string(requested.deadline_ns) +
                                "，提供方未设置 deadline（0 表示无限期）：无法保证发布间隔"});
        } else if (offered.deadline_ns > requested.deadline_ns) {
            problems.push_back(Incompatibility{
                "deadline", "请求方要求 deadline_ns=" + std::to_string(requested.deadline_ns) +
                                "，提供方 deadline_ns=" + std::to_string(offered.deadline_ns) +
                                " 更长（发布更慢）：可能持续错过截止期"});
        }
    }

    if (requested.liveliness_ns > 0) {
        if (offered.liveliness_ns == 0) {
            problems.push_back(Incompatibility{
                "liveliness",
                "请求方要求 liveliness_ns=" + std::to_string(requested.liveliness_ns) +
                    "，提供方未设置 liveliness（0 表示无限期）：无法保证发布者存活检测"});
        } else if (offered.liveliness_ns > requested.liveliness_ns) {
            problems.push_back(Incompatibility{
                "liveliness",
                "请求方要求 liveliness_ns=" + std::to_string(requested.liveliness_ns) +
                    "，提供方 liveliness_ns=" + std::to_string(offered.liveliness_ns) +
                    " 更长（租期更宽松）：失联判定会晚于请求方预期"});
        }
    }

    if (requested.history == History::kKeepAll && offered.history == History::kKeepLast) {
        problems.push_back(
            Incompatibility{"history",
                            "请求方要求 keep_all（保留全部历史），提供方只有 keep_last："
                            "未消费的历史样本会被覆盖丢失"});
    }

    // depth 按契约表逐字比较原始字段，不因 history=keep_all 而跳过：加载期宁可多报
    // 一条可解释的冲突，也不静默假设两端对 depth 的理解一致（keep_all 的"无界深度"
    // 只是 ToChannelParams 的投影，不改变这里的字面比较）。
    if (requested.depth > offered.depth) {
        problems.push_back(Incompatibility{
            "depth", "请求方要求 depth=" + std::to_string(requested.depth) + "，提供方 depth=" +
                         std::to_string(offered.depth) + " 更浅：请求方的缓冲深度得不到满足"});
    }

    return problems;
}

inline std::string ToString(const Qos& q) {
    std::string text = "reliability=";
    text += detail::QosReliabilityName(q.reliability);
    text += " durability=";
    text += detail::QosDurabilityName(q.durability);
    text += " history=";
    text += detail::QosHistoryName(q.history);
    text += " depth=" + std::to_string(q.depth);
    text += " deadline_ns=" + std::to_string(q.deadline_ns);
    text += " lifespan_ns=" + std::to_string(q.lifespan_ns);
    text += " liveliness_ns=" + std::to_string(q.liveliness_ns);
    return text;
}

inline ChannelParams ToChannelParams(const Qos& q) {
    ChannelParams params;
    params.queue_semantics = q.reliability == Reliability::kReliable ||
                             q.history == History::kKeepAll ||
                             q.durability == Durability::kTransientLocal;
    params.drop_oldest = !params.queue_semantics;
    if (q.history == History::kKeepAll) {
        params.depth = kKeepAllDepth;
    } else {
        // depth=0 是"未声明"：数据面的环至少 1 个槽，按 1 处理而不是把非法值传下去。
        params.depth = q.depth == 0 ? 1 : q.depth;
    }
    return params;
}

}  // namespace keel
