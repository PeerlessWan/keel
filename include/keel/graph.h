// Keel 组件依赖图与相位调度。应用从 keel::runtime::Runtime 进入。
// 单独构造 GraphRunner、不经过 Runtime 时，服务调用要自己在另一条线程里 Poll：
// 阻塞的 Call 与服务端 Step 不能挤在同一条相位线程上。
//
// executor.h 的 Executor 按注册顺序跑组件，scheduler.h 的 Scheduler 一个组件
// 一个线程——两者都不知道"谁必须在谁之前"。这个文件补的就是那一层：
//
//   NodeSpec      声明节点名、周期、after（这些节点必须在本次触发之前完成）
//   BuildSchedule 校验（引用 / 环 / 周期 / 跨进程）→ 分相位 + 深度
//   GraphRunner   按相位驱动 Component（单线程静态循环执行器）
//
// 三条决策（推导、反例与实测输出见 docs/18-graph.md）：
//
//   1. 相位 = 最长路径深度。Kahn 分层得到的层号恰好是"1 + 前驱最大层号"，
//      也就是关键路径下界：任何满足"每条边跨相位"的划分都至少需要这么多层，
//      所以层数已经是最少的，不可能再少。同一层内的节点互不依赖，可以并行；
//      跨层必须串行。层内节点按声明下标升序执行，保证同一份图每次算出来的
//      调度逐字段相同。
//
//   2. 依赖要求周期成整数倍（harmonic）。100 Hz 依赖 50 Hz 允许：20 ms 是
//      10 ms 的整数倍，共享 epoch 下触发点重合，相位顺序就能保证"上游先
//      完成"。100 Hz 依赖 30 Hz 拒绝：33.333 ms 与 10 ms 不成整数倍，触发点
//      相对漂移，最坏情况下上游触发点和下游触发点任意接近，"上游先完成"
//      退化成"没有保证"。不选择"对齐到最慢"——那会静默把用户声明的 100 Hz
//      改成 30 Hz，对控制环是功能性变更而不是优化。
//      基准拍取所有**本地**节点周期的 gcd，不是最小值：2 ms 与 3 ms 互不
//      依赖时最小周期 2 ms 不能整除 3 ms，执行器必然拒绝；gcd=1 ms 两者都
//      整除。gcd 是能同时表达全部本地周期的最大拍长，"构建成功 ⇒ 可执行"
//      靠它成立。跨进程节点不消费基准拍（门控是事件驱动的），不参与 gcd。
//
//   3. 跨进程依赖默认拒绝。本地拓扑序只包含本进程的节点，远端节点什么时候
//      完成本地根本看不见，排出来的相位只是"本进程内有效"的半张图。可以
//      显式降级成"等通道有新数据"（CrossProcessMode::kChannelGate）：这条边
//      不参与本地相位排序，只记进 Schedule::gates，运行期由调用方提供的等待
//      函数在 Step 之前挡一下。
//      每条边按 consumer 所在进程归属：本进程只为自己的消费者建门控。所有
//      节点的 after 名字都校验存在（远端节点拼错同样报错），重复的跨进程
//      after 只生成一个门控。
//
//   4. 服务调用（`ctx.Call()`）是**同步**依赖，所以它算依赖边，而且比 after 更严。
//      Call() 在调用方的 Step 里阻塞到服务端应答，因此：
//        - 它必须进图：`client --service--> server`，方向是 **server -> client**
//          （服务端必须在调用方之前完成本拍的 Step）。不进图就等于"服务端通过
//          通道依赖调用方"这种真实环在加载期检不出来。
//        - 相位不能同相位：服务端必须**严格更早**。同相位的先后只是"声明下标
//          恰好在前"的巧合，节点一重排就静默反转，而 Call() 会一直等到超时。
//        - 服务端周期必须整除调用方周期（服务端**不慢于**调用方）。比通道边更严：
//          通道允许上游慢（下游读上一帧），服务调用不允许——服务端慢一档意味着
//          有的拍它根本没跑，那一拍调用必然跨到下一拍（E_GRAPH_SERVICE_PERIOD）。
//        - 显式 timeout_ns 必须小于调用方自己的周期：一次超时就把整拍吃掉，后面
//          的相位全部顺延（E_GRAPH_SERVICE_TIMEOUT）。
//
//      但相位顺序**给不了"响应在同一拍返回"**：单线程执行器里调用方阻塞时服务端
//      不可能被调度，响应只能来自 tick 之外的线程（service.h 的 Poll 由应用或
//      runtime.h 的 poll 线程驱动）。相位顺序唯一能保证的是"服务端本拍的**状态
//      更新**发生在调用之前"。这条边界写在 docs/18-graph.md §3.4，不要读成"同拍
//      完成"。
//
// 未实现（明确记录，不假装有）：
//   - 相位内的多线程并行。Schedule 把"可并行的集合"算出来了，但 GraphRunner
//     仍然单线程按序跑（确定性优先）。跨线程的顺序保证要 barriered 线程池，
//     而屏障的唤醒延迟本身就是抖动源。
//   - 跨进程环检测。只看得到本进程的子图：A(本地) → B(远端) → A(本地) 这种环
//     在本地看不出来，必须由能同时看到两个进程的一方检查——deploy::Validate 就是
//     这一方（它看整张图，跨进程服务边也入图，见 docs/18-graph.md §3.4）。远端
//     节点的 after 只做名字存在性校验，不参与本地的相位/周期/环检查。
//   - 跨进程服务调用。Call() 是阻塞的，本地相位排不到远端节点，也没有"等一个
//     响应"的通道可以门控，所以 calls 指向远端节点一律拒绝（两种 CrossProcessMode
//     都一样）。跨进程的请求/响应请用异步通道对表达：本拍发、下一拍读。
//   - 门控等待函数本身。它要用 Subscriber / pal::Notifier，属于数据面；
//     docs/18-graph.md §6 给了配方，这里只留钩子。
//   - 门控失败只跳过 consumer 自己，不向下游传播"上游这一拍没跑"。相位顺序
//     保证的是"跑了就一定在前"，不是"这一拍一定跑了"；下游拿到的可能是上一
//     帧的数据，这个策略属于应用（见 GateWaitFn 的返回值语义）。
//   - 截止期惩罚、超期策略、运行期拓扑变更。本文件只做**观测**
//     （GraphRunnerStats 与 health()）：超期只计数，不降级/重启/重排；把观测
//     变成动作是 Watchdog / Supervisor / launch 层的事，见 docs/40-runner-health.md。

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "keel/executor.h"

namespace keel {

/// 跨进程依赖的处置方式。
enum class CrossProcessMode {
    kReject = 0,       // 默认：拒绝。本地拓扑序无法保证远端节点的完成时刻。
    kChannelGate = 1,  // 降级：记成"等通道有新数据"，不进本地相位排序。
};

/// 一个节点（组件）的调度规格。
///
/// `after` 是唯一产生排序边的字段：`a.after = {"b"}` 表示 b 必须在 a 的本次
/// 触发**之前**完成（边 b -> a）。`inputs` / `outputs` 不产生排序边——两个
/// 节点共享通道但没写 after 是合法的（跨帧反馈就是这样表达的），调度器不会
/// 替你猜。
///
/// `calls` 也产生排序边，而且约束更强：`a.calls = {{"pose", "b"}}` 表示 a 在自己
/// 的 Step 里**同步**调用 b 的服务，b 必须在 a 之前完成（边 b -> a），并且 b 的
/// 相位严格更早、b 的周期整除 a 的周期（见文件头第 4 条）。

/// 一条同步服务调用：本节点在自己的 Step 里调 `server` 的服务并阻塞等响应。
///
/// 字段与 `deploy::ServiceSpec` 的对应：`service` <- `name`（只有诊断用途，可为
/// 空串），`server` <- `server`，`timeout_ns` <- `timeout_ns`；`clients` 的每一项
/// 展开成"该节点的一条 calls"（`BindServiceCalls` 做这件事）。
///
/// 指针生命周期与 `after` 相同：必须比传给 BuildSchedule 的节点表活得久。
struct ServiceCallSpec {
    const char* service = nullptr;  // 服务名（诊断用）；空时诊断里用 server 名字代替
    const char* server = nullptr;   // 提供服务的节点名；必须在本图里
    uint64_t timeout_ns = 0;        // 调用方给的阻塞上限；0 = 未声明（不做静态检查）
};

struct NodeSpec {
    const char* name = nullptr;          // 非空，且整张图内唯一
    uint64_t period_ns = 0;              // 必须 > 0
    std::vector<const char*> after;      // 必须在本次触发之前完成的节点名
    std::vector<const char*> inputs;     // 本节点消费的通道（只用于跨进程门控选通道）
    std::vector<const char*> outputs;    // 本节点产出的通道（同上）
    std::vector<ServiceCallSpec> calls;  // 本节点同步调用的服务（边 server -> 本节点）
    /// 所在进程名。nullptr / "" 表示"跟随 GraphOptions::process"（调用方所在进程）。
    const char* process = nullptr;
};

/// 一条服务声明（`deploy::ServiceSpec` 在本层的纯数据副本）。
///
/// 存在的理由：`NodeSpec::calls` 是**按调用方**写的（与 after 同一视角），部署图
/// 是**按服务**写的（server + clients）。两种视角之间的映射只写一处，就是
/// `BindServiceCalls`，别让每个调用方各自展开一遍 clients。
struct ServiceRoute {
    const char* service = nullptr;     // 服务名（诊断用）
    const char* server = nullptr;      // 提供服务的节点名
    std::vector<const char*> clients;  // 调用它的节点名
    uint64_t timeout_ns = 0;           // 调用方默认超时（0 = 未声明）
};

/// BuildSchedule 的选项。
struct GraphOptions {
    /// 调用方所在进程名。nullptr 表示不分进程：所有节点都当本地节点，一条跨
    /// 进程边也不会出现（等价于单进程图）。
    const char* process = nullptr;
    /// 跨进程依赖怎么处理。默认拒绝。
    CrossProcessMode cross_process = CrossProcessMode::kReject;
};

/// 一条跨进程门控：consumer 在每次 Step 之前要等 producer 经由 channel 产出一帧
/// 新数据。
struct Gate {
    size_t consumer = 0;   // 本地节点下标
    std::string producer;  // 远端节点名（不在本地调度里）
    std::string channel;   // 用来判定"有新数据"的通道（consumer.inputs ∩ producer.outputs）
};

/// 跨进程节点在 Schedule::depth 里的取值。
constexpr size_t kUnscheduledNode = static_cast<size_t>(-1);

/// 构建调度的结果。
struct Schedule {
    /// 拓扑排序结果：同一相位内的节点可并行，相位之间串行。
    struct Phase {
        std::vector<size_t> nodes;  // 节点下标，升序
    };
    std::vector<Phase> phases;
    /// 每个节点的深度（相位下标 == depth）。跨进程节点（不参与本地调度）是
    /// kUnscheduledNode。
    std::vector<size_t> depth;
    /// 每个节点声明的周期，按输入下标对齐（执行器按它判断"这拍该不该跑"）。
    std::vector<uint64_t> period_ns;
    /// 每个节点的名字，按输入下标对齐（诊断与统计用）。
    std::vector<std::string> node_names;
    /// 展平的拓扑序：phases 依次拼接。同一相位内是声明下标升序。
    std::vector<size_t> order;
    /// 跨进程门控（只有 kChannelGate 模式才会非空）。
    std::vector<Gate> gates;
    /// 服务边：server 必须在 client 之前完成本拍（client --service--> server）。
    /// 只含本地边：calls 指向远端节点在构建期就被拒绝（见文件头"未实现"）。
    struct ServiceEdge {
        size_t client = 0;  // 调用方节点下标
        size_t server = 0;  // 提供服务端的节点下标
    };
    std::vector<ServiceEdge> service_edges;
    /// 基准拍 = 所有本地节点周期的最大公约数（gcd），不是最小周期。静态循环
    /// 执行器按它推进；gcd 保证每个本地周期都是它的整数倍（2 ms + 3 ms → 1 ms）。
    uint64_t base_period_ns = 0;

    /// 参与本地调度的节点数（= order.size()）。
    size_t local_count() const { return order.size(); }
    /// 节点总数（含跨进程节点）。
    size_t size() const { return depth.size(); }
    bool empty() const { return phases.empty(); }

    /// 这份调度能否被 GraphRunner 执行（不看组件指针、GateWaitFn 这类调用方参数）。
    ///
    /// 检查：非空、base_period_ns > 0、period_ns / node_names / depth 长度一致、
    /// phases 是本地节点的一个划分且 depth == 相位号、order == phases 拼接、
    /// 每个**本地**节点周期是 base 的整数倍、门控 consumer 是本地下标。
    /// 另外复核服务边的方向：两端都是本地节点，且 depth[server] < depth[client]
    /// （服务调用是同步的，服务端同相位或更晚都等于"等到超时"）。
    /// 跨进程节点不消费基准拍，不参与周期检查。
    ///
    /// 失败时 *error 的第一段与 GraphRunner::Create 用同一个错误码：
    ///   E_GRAPH_EMPTY / E_GRAPH_INVALID_PERIOD / E_GRAPH_RUNNER_PERIOD /
    ///   E_GRAPH_SCHEDULE_INCONSISTENT
    bool Runnable(std::string* error = nullptr) const;

    /// 诊断用的多行文本。测试与 CLI 都按这个格式断言/打印。
    std::string Describe() const;
};

/// 构建调度。有环、周期不成整数倍、依赖不存在 → 返回 nullopt 并写 *error。
///
/// error 的第一段是稳定错误码，测试与文档按它断言，不随文案变化：
///   E_GRAPH_INVALID_NODE / E_GRAPH_DUPLICATE_NODE / E_GRAPH_INVALID_PERIOD
///   E_GRAPH_UNKNOWN_DEP / E_GRAPH_CYCLE / E_GRAPH_PERIOD_NOT_HARMONIC
///   E_GRAPH_SERVICE_PERIOD / E_GRAPH_SERVICE_TIMEOUT
///   E_GRAPH_CROSS_PROCESS / E_GRAPH_CROSS_PROCESS_NO_CHANNEL / E_GRAPH_NO_LOCAL_NODE
///
/// 检查顺序：字段 → 引用 → 环 → 周期。返回**第一个**错误、不做聚合——图的错
/// 误经常互相掩盖（引用错了连边都不存在，谈周期没有意义）。
///
/// 成功时保证 Schedule::Runnable() 为真（跨进程门控还需要调用方提供等待函数，
/// 那是 GraphRunner::Create 的事）：base_period_ns 取本地周期的 gcd，每个本地
/// 周期都必然是它的整数倍。空图是唯一例外——可构建（0 个节点），但不可执行。
inline std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes,
                                             const GraphOptions& options,
                                             std::string* error = nullptr);

/// 单进程快捷入口：等价于 GraphOptions{}（所有节点都是本地节点）。
inline std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes,
                                             std::string* error = nullptr);

namespace detail {

/// 周期的人类可读形式："100 Hz" / "约 30.00 Hz"。
inline std::string GraphFreq(uint64_t period_ns) {
    if (period_ns == 0) {
        return "0 Hz";
    }
    if (1000000000ull % period_ns == 0) {
        return std::to_string(1000000000ull / period_ns) + " Hz";
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "约 %.2f Hz", 1e9 / static_cast<double>(period_ns));
    return std::string(buffer);
}

inline std::string GraphError(const char* code, const std::string& message) {
    std::string text = code;
    text += ": ";
    text += message;
    return text;
}

/// 两个周期是否成整数倍（相等也算）。
inline bool GraphHarmonic(uint64_t a, uint64_t b) {
    if (a == 0 || b == 0) {
        return false;
    }
    const uint64_t high = a > b ? a : b;
    const uint64_t low = a > b ? b : a;
    return high % low == 0;
}

/// 在 consumer.inputs 与 producer.outputs 里找第一条共同通道（按 consumer.inputs
/// 的声明顺序取，保证确定性）。找不到返回空串。
inline std::string GraphGateChannel(const std::vector<const char*>& inputs,
                                    const std::vector<const char*>& outputs) {
    for (const char* input : inputs) {
        if (input == nullptr || input[0] == '\0') {
            continue;
        }
        for (const char* output : outputs) {
            if (output != nullptr && std::string(input) == output) {
                return std::string(input);
            }
        }
    }
    return std::string();
}

inline std::string GraphJoin(const std::vector<std::string>& items, const char* separator) {
    std::string text;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            text += separator;
        }
        text += items[i];
    }
    return text;
}

}  // namespace detail

inline std::string Schedule::Describe() const {
    std::string text = "schedule: " + std::to_string(size()) + " 个节点（本地 " +
                       std::to_string(local_count()) + "）, " + std::to_string(phases.size()) +
                       " 个相位, base_period_ns=" + std::to_string(base_period_ns) + " (" +
                       detail::GraphFreq(base_period_ns) + "), " + std::to_string(gates.size()) +
                       " 个门控, " + std::to_string(service_edges.size()) + " 条服务边";
    for (size_t phase = 0; phase < phases.size(); ++phase) {
        text += "\n  phase " + std::to_string(phase) + ":";
        for (size_t node : phases[phase].nodes) {
            text += " " + std::to_string(node) + " " + node_names[node] +
                    "[period_ns=" + std::to_string(period_ns[node]) + "]";
        }
    }
    for (size_t node = 0; node < size(); ++node) {
        if (depth[node] != kUnscheduledNode) {
            continue;
        }
        text += "\n  remote: " + std::to_string(node) + " " + node_names[node] +
                "[period_ns=" + std::to_string(period_ns[node]) + "]，不参与本地相位排序";
    }
    for (const Gate& gate : gates) {
        text += "\n  gate: node " + std::to_string(gate.consumer) + " " +
                node_names[gate.consumer] + " <- " + gate.producer + " via \"" + gate.channel +
                "\"";
    }
    for (const ServiceEdge& edge : service_edges) {
        text += "\n  service: node " + std::to_string(edge.client) + " " + node_names[edge.client] +
                " --> node " + std::to_string(edge.server) + " " + node_names[edge.server] +
                "（同步调用，服务端必须在本拍更早的相位）";
    }
    return text;
}

inline bool Schedule::Runnable(std::string* error) const {
    auto bad = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    if (size() == 0 || order.empty() || phases.empty()) {
        return bad(detail::GraphError("E_GRAPH_EMPTY",
                                      "调度里没有可执行的节点；空图跑起来只会空转，直接拒绝"));
    }
    if (base_period_ns == 0) {
        return bad(detail::GraphError("E_GRAPH_INVALID_PERIOD",
                                      "Schedule::base_period_ns=0，无法推进基准拍"));
    }
    if (period_ns.size() != size() || node_names.size() != size()) {
        return bad(detail::GraphError(
            "E_GRAPH_SCHEDULE_INCONSISTENT",
            "period_ns / node_names 的长度与 depth 不一致（" + std::to_string(period_ns.size()) +
                " / " + std::to_string(node_names.size()) + " vs " + std::to_string(size()) +
                "）；手搓或反序列化的 Schedule 不可信，执行器不能按它索引"));
    }

    // phases 必须恰好是本地节点的一个划分：depth == 相位号，order == phases 拼接。
    size_t local = 0;
    for (size_t node = 0; node < size(); ++node) {
        if (depth[node] != kUnscheduledNode) {
            ++local;
        }
    }
    if (local != order.size()) {
        return bad(detail::GraphError("E_GRAPH_SCHEDULE_INCONSISTENT",
                                      "order.size()=" + std::to_string(order.size()) +
                                          " 与 depth 里的本地节点数 " + std::to_string(local) +
                                          " 不一致"));
    }
    std::vector<char> seen(size(), 0);
    size_t flat = 0;
    for (size_t phase = 0; phase < phases.size(); ++phase) {
        if (phases[phase].nodes.empty()) {
            return bad(detail::GraphError("E_GRAPH_SCHEDULE_INCONSISTENT",
                                          "相位 " + std::to_string(phase) + " 是空的"));
        }
        for (size_t node : phases[phase].nodes) {
            if (node >= size()) {
                return bad(detail::GraphError(
                    "E_GRAPH_SCHEDULE_INCONSISTENT",
                    "相位 " + std::to_string(phase) + " 里有越界节点下标 " + std::to_string(node)));
            }
            if (seen[node] != 0) {
                return bad(
                    detail::GraphError("E_GRAPH_SCHEDULE_INCONSISTENT",
                                       "节点 " + std::to_string(node) + " 在 phases 里出现了多次"));
            }
            if (depth[node] != phase) {
                return bad(detail::GraphError(
                    "E_GRAPH_SCHEDULE_INCONSISTENT",
                    "节点 " + std::to_string(node) + " 的 depth=" + std::to_string(depth[node]) +
                        " 与所在相位号 " + std::to_string(phase) + " 不一致"));
            }
            if (flat >= order.size() || order[flat] != node) {
                return bad(detail::GraphError("E_GRAPH_SCHEDULE_INCONSISTENT",
                                              "order 不是 phases 的依次拼接（第 " +
                                                  std::to_string(flat) + " 项应为节点 " +
                                                  std::to_string(node) + "）"));
            }
            seen[node] = 1;
            ++flat;
        }
    }
    if (flat != order.size()) {
        return bad(detail::GraphError("E_GRAPH_SCHEDULE_INCONSISTENT",
                                      "phases 展开后是 " + std::to_string(flat) +
                                          " 个节点，order.size()=" + std::to_string(order.size()) +
                                          "；两者必须一致"));
    }
    for (size_t node = 0; node < size(); ++node) {
        if ((depth[node] != kUnscheduledNode) != (seen[node] != 0)) {
            return bad(detail::GraphError(
                "E_GRAPH_SCHEDULE_INCONSISTENT",
                "节点 " + std::to_string(node) + " 的 depth 与它在 phases 里的归属不一致"));
        }
    }

    // 执行器的硬约束：本地节点的周期必须是基准拍的整数倍（跨进程节点不跑在
    // 本执行器上，不检查）。
    for (size_t node = 0; node < size(); ++node) {
        if (depth[node] == kUnscheduledNode) {
            continue;
        }
        const uint64_t period = period_ns[node];
        if (period == 0 || period % base_period_ns != 0) {
            return bad(detail::GraphError(
                "E_GRAPH_RUNNER_PERIOD",
                "节点 \"" + node_names[node] + "\" 的 period_ns=" + std::to_string(period) +
                    " 不是基准拍 " + std::to_string(base_period_ns) +
                    " 的整数倍；静态循环执行器按基准拍推进，表达不了非整数倍周期。"
                    "BuildSchedule 取本地周期 gcd 后不会出现这种情况；手搓/反序列化的 "
                    "Schedule 请自己保证，或改用每个组件独立线程的 Scheduler"));
        }
    }
    for (const Gate& gate : gates) {
        if (gate.consumer >= size() || depth[gate.consumer] == kUnscheduledNode) {
            return bad(
                detail::GraphError("E_GRAPH_SCHEDULE_INCONSISTENT",
                                   "门控的 consumer=" + std::to_string(gate.consumer) +
                                       " 不是本地节点下标；远端节点在本地没有组件，等不了门控"));
        }
        if (gate.producer.empty() || gate.channel.empty()) {
            return bad(detail::GraphError(
                "E_GRAPH_SCHEDULE_INCONSISTENT",
                "门控（consumer=" + std::to_string(gate.consumer) +
                    "）缺少 producer 或 channel；等待函数需要知道在等谁、等哪条通道"));
        }
    }
    // 服务边：两端都是本地节点，且服务端相位**严格更早**。服务调用在调用方 Step 里
    // 阻塞，服务端同相位（顺序只是声明下标）或更晚（这一拍根本没跑）都等于等到超时。
    for (const ServiceEdge& edge : service_edges) {
        if (edge.client >= size() || edge.server >= size()) {
            return bad(detail::GraphError(
                "E_GRAPH_SCHEDULE_INCONSISTENT",
                "服务边的下标越界（client=" + std::to_string(edge.client) + " server=" +
                    std::to_string(edge.server) + " size=" + std::to_string(size()) + "）"));
        }
        if (depth[edge.client] == kUnscheduledNode || depth[edge.server] == kUnscheduledNode) {
            return bad(detail::GraphError(
                "E_GRAPH_SCHEDULE_INCONSISTENT",
                "服务边 \"" + node_names[edge.client] + "\" -> \"" + node_names[edge.server] +
                    "\" 的端点不是本地节点；跨进程同步调用没有本地相位可排"));
        }
        if (depth[edge.server] >= depth[edge.client]) {
            return bad(detail::GraphError(
                "E_GRAPH_SCHEDULE_INCONSISTENT",
                "服务边 \"" + node_names[edge.client] + "\" --service--> \"" +
                    node_names[edge.server] +
                    "\" 不满足\"服务端相位严格更早\"：depth=" + std::to_string(depth[edge.server]) +
                    " vs " + std::to_string(depth[edge.client]) +
                    "；同步调用要求服务端在本拍先跑完，同相位/更晚都只能等到超时"));
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

inline std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes,
                                             const GraphOptions& options, std::string* error) {
    auto fail = [error](const std::string& message) -> std::optional<Schedule> {
        if (error != nullptr) {
            *error = message;
        }
        return std::nullopt;
    };

    const size_t count = nodes.size();
    const char* const local_process = options.process;

    auto is_local = [local_process](const NodeSpec& node) {
        if (local_process == nullptr) {
            return true;  // 不分进程：整张图都是本地
        }
        // 没写进程 = 跟随调用方；写了别的进程名 = 远端。
        return node.process == nullptr || node.process[0] == '\0' ||
               std::string(node.process) == local_process;
    };
    auto process_text = [](const NodeSpec& node) {
        return node.process == nullptr ? std::string("（未声明）") : std::string(node.process);
    };

    // ---- 1. 字段合法性 + 名字索引 -------------------------------------------
    std::vector<std::string> names(count);
    std::map<std::string, size_t> index;  // 节点名 -> 下标
    for (size_t i = 0; i < count; ++i) {
        const NodeSpec& node = nodes[i];
        if (node.name == nullptr || node.name[0] == '\0') {
            return fail(detail::GraphError("E_GRAPH_INVALID_NODE",
                                           "第 " + std::to_string(i + 1) +
                                               " 个节点的 name 为空（nullptr 或空串）；" +
                                               "after 只能按名字引用，名字必须非空"));
        }
        names[i] = node.name;
        const auto inserted = index.emplace(names[i], i);
        if (!inserted.second) {
            return fail(detail::GraphError("E_GRAPH_DUPLICATE_NODE",
                                           "节点名 \"" + names[i] + "\" 重复声明（第 " +
                                               std::to_string(inserted.first->second + 1) +
                                               " 个与第 " + std::to_string(i + 1) +
                                               " 个）；after 按名字解析，重名会让依赖静默指向"
                                               "错误的节点"));
        }
        if (node.period_ns == 0) {
            return fail(
                detail::GraphError("E_GRAPH_INVALID_PERIOD",
                                   "节点 \"" + names[i] + "\" 的 period_ns=0 非法；" +
                                       "相位调度需要一个非零的基准拍，0 会让执行器原地打转"));
        }
    }

    // ---- 2. 本地/远端划分 ---------------------------------------------------
    std::vector<char> local(count, 0);
    size_t local_count = 0;
    for (size_t i = 0; i < count; ++i) {
        local[i] = is_local(nodes[i]) ? 1 : 0;
        local_count += local[i] != 0 ? 1 : 0;
    }
    if (count != 0 && local_count == 0) {
        return fail(detail::GraphError(
            "E_GRAPH_NO_LOCAL_NODE",
            std::string("进程 \"") + (local_process == nullptr ? "" : local_process) +
                "\" 在节点表里没有任何节点；BuildSchedule 只能为当前进程排序"));
    }

    // ---- 3. 校验 after / calls 引用 + 解析本地边 -----------------------------
    // 引用存在性对**所有**节点校验，包括跨进程节点：远端节点的 after 不参与本地
    // 排序，但拼错一个名字就等于那条依赖静默消失。每条边的门控由 consumer 所在
    // 进程建立，本进程只为自己消费者的边负责。
    auto service_label = [](const ServiceCallSpec& call) {
        if (call.service != nullptr && call.service[0] != '\0') {
            return std::string(call.service);
        }
        return std::string(call.server == nullptr ? "（未命名服务）" : call.server);
    };
    for (size_t i = 0; i < count; ++i) {
        for (const char* dependency : nodes[i].after) {
            if (dependency == nullptr || dependency[0] == '\0') {
                return fail(detail::GraphError("E_GRAPH_UNKNOWN_DEP",
                                               "节点 \"" + names[i] +
                                                   "\" 的 after 里有一项是空指针/空串；" +
                                                   "after 只能写同一张图里的节点名"));
            }
            if (index.find(dependency) == index.end()) {
                return fail(detail::GraphError(
                    "E_GRAPH_UNKNOWN_DEP",
                    "节点 \"" + names[i] + "\" 的 after 引用了不存在的节点 \"" +
                        std::string(dependency) +
                        "\"；after 只能引用同一张图里的节点名（跨进程节点也按同一张表校验）"));
            }
        }
        for (size_t k = 0; k < nodes[i].calls.size(); ++k) {
            const ServiceCallSpec& call = nodes[i].calls[k];
            if (call.server == nullptr || call.server[0] == '\0') {
                return fail(detail::GraphError(
                    "E_GRAPH_UNKNOWN_DEP",
                    "节点 \"" + names[i] + "\" 的第 " + std::to_string(k + 1) +
                        " 条 calls 没有写 server（提供服务的节点名）：服务名 \"" +
                        service_label(call) +
                        "\" 只是诊断用的标签，真正建边的是 server -> 调用方"));
            }
            if (index.find(call.server) == index.end()) {
                return fail(detail::GraphError(
                    "E_GRAPH_UNKNOWN_DEP",
                    "节点 \"" + names[i] + "\" 调用的服务 \"" + service_label(call) +
                        "\" 声明了不存在的服务端节点 \"" + std::string(call.server) +
                        "\"；calls 的 server 只能引用同一张图里的节点名（跨进程节点也按同一张"
                        "表校验）"));
            }
        }
    }

    std::vector<std::vector<size_t>> predecessors(count);
    std::vector<std::vector<size_t>> successors(count);
    std::vector<Gate> gates;
    std::set<std::pair<size_t, size_t>> gate_keys;  // (consumer, producer) 去重
    // 服务边去重键 (client, server)：同一个服务端被两个服务引用只算一条边，
    // 而且 Schedule::service_edges 里不该出现两条一模一样的记录。
    std::set<std::pair<size_t, size_t>> service_keys;
    std::vector<Schedule::ServiceEdge> service_edges;
    for (size_t i = 0; i < count; ++i) {
        if (local[i] == 0) {
            continue;  // 远端节点的 after 只做名字校验，不参与本地排序
        }
        for (const char* dependency : nodes[i].after) {
            const auto found = index.find(dependency);
            const size_t producer = found->second;
            if (local[producer] != 0) {
                // 自环也在这里入图：让环检测统一报 "A -> A"，不另开错误码。
                predecessors[i].push_back(producer);
                successors[producer].push_back(i);
                continue;
            }
            if (options.cross_process == CrossProcessMode::kReject) {
                return fail(detail::GraphError(
                    "E_GRAPH_CROSS_PROCESS",
                    "节点 \"" + names[i] + "\"（进程 \"" + process_text(nodes[i]) +
                        "\"）依赖节点 \"" + names[producer] + "\"（进程 \"" +
                        process_text(nodes[producer]) +
                        "\"）：跨进程依赖不能用本地拓扑序保证——本地排出来的相位只覆盖本进程的"
                        "节点，远端什么时候跑完本地看不见。要么把两者放进同一进程，要么显式声明 "
                        "GraphOptions::cross_process = CrossProcessMode::kChannelGate，把这条边"
                        "降级成\"等通道有新数据\"的门控（不进相位排序，记进 Schedule::gates）"));
            }
            if (!gate_keys.emplace(i, producer).second) {
                continue;  // 同一个跨进程 after 写多遍只生成一个门控
            }
            const std::string channel =
                detail::GraphGateChannel(nodes[i].inputs, nodes[producer].outputs);
            if (channel.empty()) {
                return fail(detail::GraphError(
                    "E_GRAPH_CROSS_PROCESS_NO_CHANNEL",
                    "节点 \"" + names[i] + "\" 依赖跨进程节点 \"" + names[producer] +
                        "\"，但它的 inputs 与被依赖节点的 outputs 没有交集：门控必须指明用哪条"
                        "通道等新数据，否则运行期没有可等待的对象"));
            }
            Gate gate;
            gate.consumer = i;
            gate.producer = names[producer];
            gate.channel = channel;
            gates.push_back(std::move(gate));
        }
        // 服务边：client --service--> server，入图方向是 server -> client（服务端必须
        // 先完成本拍的 Step）。自环也照样入图：让环检测统一报 "A -> A"，与 after 一致。
        for (const ServiceCallSpec& call : nodes[i].calls) {
            const size_t server = index.find(call.server)->second;
            if (local[server] == 0) {
                // 同步调用跨进程：本地相位排不到远端，也没有"等一个响应"的通道可以
                // 门控（门控等的是"有一帧新数据"，不是"这次调用的答复"），所以两种
                // CrossProcessMode 都拒绝——静默放行等于宣称一条本进程保证不了的顺序。
                return fail(detail::GraphError(
                    "E_GRAPH_CROSS_PROCESS",
                    "节点 \"" + names[i] + "\"（进程 \"" + process_text(nodes[i]) +
                        "\"）同步调用远端节点 \"" + names[server] + "\"（进程 \"" +
                        process_text(nodes[server]) + "\"）的服务 \"" + service_label(call) +
                        "\"：Call() 在调用方 Step 里阻塞，本地相位排不到远端节点，而门控"
                        "（kChannelGate）等的是\"通道有一帧新数据\"，不是\"这次调用的答复\"。"
                        "把两端放进同一进程，或把这次调用改成异步请求/响应通道对（本拍发、"
                        "下一拍读）"));
            }
            predecessors[i].push_back(server);
            successors[server].push_back(i);
            if (service_keys.emplace(i, server).second) {
                Schedule::ServiceEdge edge;
                edge.client = i;
                edge.server = server;
                service_edges.push_back(edge);
            }
        }
        // 同一个 after 写两遍只算一条边，否则入度被重复计数、节点永远不 ready。
        std::sort(predecessors[i].begin(), predecessors[i].end());
        predecessors[i].erase(std::unique(predecessors[i].begin(), predecessors[i].end()),
                              predecessors[i].end());
    }
    for (size_t i = 0; i < count; ++i) {
        std::sort(successors[i].begin(), successors[i].end());
        successors[i].erase(std::unique(successors[i].begin(), successors[i].end()),
                            successors[i].end());
    }

    // ---- 4. Kahn 分层：层号 == 最长路径深度 --------------------------------
    std::vector<size_t> indegree(count, 0);
    std::vector<size_t> current;  // 当前层，升序
    for (size_t i = 0; i < count; ++i) {
        if (local[i] == 0) {
            continue;
        }
        indegree[i] = predecessors[i].size();
        if (indegree[i] == 0) {
            current.push_back(i);
        }
    }

    Schedule schedule;
    schedule.depth.assign(count, kUnscheduledNode);
    schedule.period_ns.resize(count);
    schedule.node_names = names;
    for (size_t i = 0; i < count; ++i) {
        schedule.period_ns[i] = nodes[i].period_ns;
    }

    size_t scheduled = 0;
    while (!current.empty()) {
        Schedule::Phase phase;
        phase.nodes = current;
        for (size_t node : phase.nodes) {
            schedule.depth[node] = schedule.phases.size();
            schedule.order.push_back(node);
            ++scheduled;
        }
        schedule.phases.push_back(std::move(phase));

        std::vector<size_t> next;
        for (size_t node : current) {  // 只对**本层**的后继消度，层号才是最长路径
            for (size_t next_node : successors[node]) {
                if (local[next_node] == 0) {
                    continue;
                }
                if (--indegree[next_node] == 0) {
                    next.push_back(next_node);
                }
            }
        }
        std::sort(next.begin(), next.end());
        current = std::move(next);
    }

    // ---- 5. 环：在残留子图里回溯一条真实路径 -------------------------------
    // 残图（indegree > 0）里的每个点必有残前驱（否则早被消掉了），所以沿前驱
    // 走必在 count 步内撞到重复节点，得到环。回溯是迭代的，100 万节点的链也
    // 不会爆栈。
    if (scheduled < local_count) {
        std::vector<size_t> residual;
        for (size_t i = 0; i < count; ++i) {
            if (local[i] != 0 && indegree[i] > 0) {
                residual.push_back(i);
            }
        }
        std::map<size_t, size_t> position;  // 节点 -> 在回溯路径里的位置
        std::vector<size_t> backward;       // backward[0] 最靠后，backward.back() 最靠前
        size_t cursor = residual.front();   // 最小下标，保证同一张图报同一个环
        for (;;) {
            if (!position.emplace(cursor, backward.size()).second) {
                break;  // 撞到路径里已有的节点：cursor 就是环的入口
            }
            backward.push_back(cursor);
            size_t previous = count;  // count 表示"没有残前驱"
            for (size_t candidate : predecessors[cursor]) {
                if (local[candidate] != 0 && indegree[candidate] > 0 &&
                    (previous == count || candidate < previous)) {
                    previous = candidate;
                }
            }
            if (previous == count) {
                break;
            }
            cursor = previous;
        }
        // 只取环段，反转成依赖方向（回溯得到的是"最靠后在前"），再旋转到最小
        // 下标开头，让同一张图报出同一条路径。
        std::vector<size_t> cycle(backward.begin() + static_cast<std::ptrdiff_t>(position[cursor]),
                                  backward.end());
        std::reverse(cycle.begin(), cycle.end());
        size_t first = 0;
        for (size_t i = 1; i < cycle.size(); ++i) {
            if (cycle[i] < cycle[first]) {
                first = i;
            }
        }
        std::rotate(cycle.begin(), cycle.begin() + static_cast<std::ptrdiff_t>(first), cycle.end());
        std::vector<std::string> path;
        path.reserve(cycle.size());
        for (size_t node : cycle) {
            path.push_back(names[node]);
        }
        const std::string printed = detail::GraphJoin(path, " -> ") + " -> " + path.front();
        // 环里哪些边是服务边：诊断必须说清楚"哪一步是同步阻塞"，否则用户会先去
        // 怀疑数据流，而真正卡住的是 Call()。
        std::vector<std::string> service_steps;
        for (size_t i = 0; i < cycle.size(); ++i) {
            const size_t from = cycle[i];
            const size_t to = cycle[(i + 1) % cycle.size()];
            if (service_keys.count({to, from}) != 0) {
                service_steps.push_back(names[from] + " --service--> " + names[to]);
            }
        }
        const std::string via = service_steps.empty() ? std::string()
                                                      : "；其中同步服务调用边：" +
                                                            detail::GraphJoin(service_steps, "、");
        // 含服务边时把"为什么无解"写清楚：Call() 阻塞要求被调方本拍先跑完，而
        // after/通道要求上游先跑完；"上游调下游"就是这个矛盾的具体形态。
        const std::string hint =
            service_steps.empty()
                ? std::string()
                : "。服务边的方向是 server -> client（服务端必须先完成本拍），所以"
                  "\"上游组件同步调用下游组件的服务\"在相位调度里不可能成立：要么反过来由"
                  "下游查询上游，要么把这次调用改成异步请求/响应通道对（本拍发、下一拍读），"
                  "要么把它移出实时环（配置/状态类服务）";
        if (cycle.size() == 1) {
            return fail(detail::GraphError(
                "E_GRAPH_CYCLE", "检测到自环：" + printed + via +
                                     "；节点不能 after 自己，也不能同步调用自己的服务——"
                                     "两者都是\"必须在本次触发前完成\"，自己等自己永远等不到"));
        }
        return fail(detail::GraphError(
            "E_GRAPH_CYCLE",
            "检测到依赖环：" + printed + "（" + std::to_string(cycle.size()) + " 个节点）" + via +
                hint +
                "；after 与服务调用都表示\"必须在本次触发前完成\"，同一帧内互相前置无解——"
                "必须打断环里的一条边，或者把其中一条改成跨帧（下一拍）的依赖"));
    }

    // ---- 6. 周期兼容性：每条本地边两端必须成整数倍 --------------------------
    for (size_t i = 0; i < count; ++i) {
        if (local[i] == 0) {
            continue;
        }
        for (size_t producer : predecessors[i]) {
            const uint64_t consumer_period = nodes[i].period_ns;
            const uint64_t producer_period = nodes[producer].period_ns;
            if (detail::GraphHarmonic(consumer_period, producer_period)) {
                continue;
            }
            const uint64_t high =
                consumer_period > producer_period ? consumer_period : producer_period;
            const uint64_t low =
                consumer_period > producer_period ? producer_period : consumer_period;
            return fail(detail::GraphError(
                "E_GRAPH_PERIOD_NOT_HARMONIC",
                "节点 \"" + names[i] + "\"（period_ns=" + std::to_string(consumer_period) + "，" +
                    detail::GraphFreq(consumer_period) + "）依赖 \"" + names[producer] +
                    "\"（period_ns=" + std::to_string(producer_period) + "，" +
                    detail::GraphFreq(producer_period) + "）：" + std::to_string(high) + " 不是 " +
                    std::to_string(low) + " 的整数倍（余 " + std::to_string(high % low) +
                    " ns）。共享 epoch 下两个周期的触发点会相对漂移，最坏情况下上游触发点与"
                    "下游触发点任意接近，\"上游先完成\"就退化成没有保证；把周期改成整数倍"
                    "（例如 100 Hz 配 50 Hz / 200 Hz），或把这条边降级成数据触发/跨进程门控"));
        }
    }

    // ---- 6.5 服务边的两条额外约束（比 after 更严）----------------------------
    // 通道边允许"上游慢"：下游读上一帧就行。服务调用不允许——它是同一个 Step 里
    // 阻塞等响应，服务端这一拍没跑就必然跨到下一拍（几百 ms 的等待，控制环不可
    // 接受）。所以两条：服务端周期整除调用方周期；阻塞上限小于调用方自己的周期。
    for (const Schedule::ServiceEdge& edge : service_edges) {
        const uint64_t client_period = nodes[edge.client].period_ns;
        const uint64_t server_period = nodes[edge.server].period_ns;
        if (client_period % server_period != 0) {
            return fail(detail::GraphError(
                "E_GRAPH_SERVICE_PERIOD",
                "节点 \"" + names[edge.client] + "\"（period_ns=" + std::to_string(client_period) +
                    "，" + detail::GraphFreq(client_period) + "）同步调用 \"" + names[edge.server] +
                    "\"（period_ns=" + std::to_string(server_period) + "，" +
                    detail::GraphFreq(server_period) +
                    "）：调用方周期不是服务端周期的整数倍，服务端比调用方慢。通道边可以"
                    "\"读上一帧\"，服务调用不行——服务端没跑的那一拍，调用只能等它下一拍，"
                    "阻塞时间直接变成整个服务端周期。把服务端做成和调用方同拍或更快"
                    "（例如调用方 50 Hz、服务端 100 Hz）"));
        }
        for (const ServiceCallSpec& call : nodes[edge.client].calls) {
            const size_t declared_server = index.find(call.server)->second;
            if (declared_server != edge.server || call.timeout_ns == 0) {
                continue;
            }
            if (call.timeout_ns >= client_period) {
                return fail(detail::GraphError(
                    "E_GRAPH_SERVICE_TIMEOUT",
                    "节点 \"" + names[edge.client] + "\" 调服务 \"" + service_label(call) +
                        "\" 的 timeout_ns=" + std::to_string(call.timeout_ns) +
                        " 不小于它自己的周期 " + std::to_string(client_period) +
                        " ns：Call() 是同步阻塞的，一次超时就会吃掉整拍，后面的相位全部"
                        "顺延（整拍超期 + 下游读到旧帧）。阻塞上限必须小于调用方周期；"
                        "要等更久就说明这个服务不该在这个拍里同步调"));
            }
        }
    }

    // ---- 7. 基准拍 = 本地周期的 gcd，并复核执行器约束 -----------------------
    // 不取最小周期：2 ms 与 3 ms 互不依赖时最小周期是 2 ms，3 ms 不是它的整数
    // 倍，GraphRunner::Create 必然拒绝。gcd 是能同时表达全部本地周期的最大拍长
    // （2 ms + 3 ms → 1 ms），这才是"构建成功 ⇒ 可执行"。跨进程节点不消费基准
    // 拍，不参与 gcd。
    if (local_count > 0) {
        uint64_t base = 0;
        for (size_t i = 0; i < count; ++i) {
            if (local[i] != 0) {
                base = std::gcd(base, nodes[i].period_ns);
            }
        }
        schedule.base_period_ns = base;
    }
    schedule.gates = std::move(gates);
    schedule.service_edges = std::move(service_edges);

    // 成功构建必须蕴含 Runnable()：周期取 gcd 后这一步不可能失败，真的失败说明
    // 上面的构造逻辑坏了，宁可在这里报错，也不要让调用方到 Create 才撞上。
    if (local_count > 0) {
        std::string run_error;
        if (!schedule.Runnable(&run_error)) {
            return fail(run_error);
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return schedule;
}

inline std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes,
                                             std::string* error) {
    return BuildSchedule(nodes, GraphOptions{}, error);
}

/// 把服务声明（服务名 / 服务端 / 客户端表）绑到节点表的 `calls` 上。
///
/// 这是 `deploy::ServiceSpec`（name / server / clients / timeout_ns）到本层的**唯一**
/// 映射：每个 client 追加一条 `calls{service, server, timeout_ns}`，于是
/// "client --service--> server" 变成 `server -> client` 的排序边。返回 false 表示
/// 有名字在节点表里找不到（*error 写明是谁）——静默跳过一条服务边，就是让
/// `E_GRAPH_CYCLE` 漏掉一个环，正是本函数存在的理由。
///
/// 指针生命周期：`routes` 里的字符串必须比 `nodes` 活得久（与 `NodeSpec::after`
/// 同一约定；`calls` 只存指针，不复制）。
///
/// 幂等性：**不**去重。同一个 (client, server) 被两条服务引用会得到两条 calls，
/// 但 BuildSchedule 会把它们折成一条边和一条 `Schedule::service_edges` 记录；两条
/// 服务各自的名字仍会出现在诊断里（用户需要知道自己写的是哪一条）。
inline bool BindServiceCalls(std::vector<NodeSpec>& nodes, const std::vector<ServiceRoute>& routes,
                             std::string* error = nullptr) {
    auto fail = [error](const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    };
    auto find_node = [&nodes](const char* name) -> NodeSpec* {
        if (name == nullptr || name[0] == '\0') {
            return nullptr;
        }
        for (NodeSpec& node : nodes) {
            if (node.name != nullptr && std::string(node.name) == name) {
                return &node;
            }
        }
        return nullptr;
    };
    for (const ServiceRoute& route : routes) {
        if (route.server == nullptr || route.server[0] == '\0') {
            return fail(detail::GraphError(
                "E_GRAPH_UNKNOWN_DEP",
                "服务 \"" + std::string(route.service == nullptr ? "（未命名）" : route.service) +
                    "\" 没有声明的 server：谁提供服务端都定不下来，服务边无处可建"));
        }
        if (find_node(route.server) == nullptr) {
            return fail(detail::GraphError(
                "E_GRAPH_UNKNOWN_DEP",
                "服务 \"" + std::string(route.service == nullptr ? route.server : route.service) +
                    "\" 的 server \"" + route.server + "\" 不在节点表里"));
        }
        for (const char* client : route.clients) {
            NodeSpec* node = find_node(client);
            if (node == nullptr) {
                return fail(detail::GraphError(
                    "E_GRAPH_UNKNOWN_DEP",
                    "服务 \"" +
                        std::string(route.service == nullptr ? route.server : route.service) +
                        "\" 的 client \"" + (client == nullptr ? "" : client) +
                        "\" 不在节点表里（空指针/空串同样按找不到处理）"));
            }
            ServiceCallSpec call;
            call.service = route.service;
            call.server = route.server;
            call.timeout_ns = route.timeout_ns;
            node->calls.push_back(call);
        }
    }
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

/// 单个节点的运行统计。
struct GraphNodeStats {
    std::string name;
    uint64_t steps = 0;
    uint64_t overruns = 0;     // 单步耗时超过该节点自己的周期
    uint64_t gate_misses = 0;  // 门控没等到新数据，本拍跳过
    uint64_t max_step_ns = 0;
    uint64_t total_step_ns = 0;

    double mean_us() const {
        return steps == 0
                   ? 0.0
                   : static_cast<double>(total_step_ns) / static_cast<double>(steps) / 1000.0;
    }
    double max_us() const { return static_cast<double>(max_step_ns) / 1000.0; }
};

/// 单拍进行到哪一步。外部看门狗用它区分"卡在组件 Step"与"卡在门控等待"：
/// 两者对 last_progress_ns 的影响相同（都不再推进），处置却完全不同——前者是
/// 组件故障，后者可能只是对端没出数据。
enum class GraphRunnerStage : uint8_t {
    kIdle = 0,  // Run / RunTicks 之外
    kTick = 1,  // 已进入一拍：相位之间，或刚跑完一拍
    kGate = 2,  // 正在等门控（对端数据），等待函数可能合法地阻塞很久
    kStep = 3,  // 正在跑某个组件的 Step
};

/// 状态名（日志 / 测试失败信息用）。
inline const char* GraphRunnerStageName(GraphRunnerStage stage) {
    switch (stage) {
        case GraphRunnerStage::kIdle:
            return "idle";
        case GraphRunnerStage::kTick:
            return "tick";
        case GraphRunnerStage::kGate:
            return "gate";
        case GraphRunnerStage::kStep:
            return "step";
    }
    return "unknown";
}

/// GraphRunner 的健康快照：整拍级 + 每节点。
///
/// 字段命名与语义和 Scheduler::Stats 对齐（steps / overruns / max_step_ns /
/// total_step_ns / mean_us() / max_us()）：上层工具不需要为两种执行器写两套
/// 读取逻辑。Scheduler 没有的字段是单线程执行器才需要的"整拍"视角：
///
///   ticks / deadline_misses / stalled_ticks  整拍计数
///   max_tick_ns                              最长整拍
///   last_tick_ns                             最后一拍**完成**时刻
///   last_progress_ns / stage / phase / node  心跳：最后一次进展在哪
///
/// `health()` 运行中取快照也安全（逐字段原子读；不同字段不保证同一瞬间，与
/// Scheduler::stats() 的约定一致）。所有时间戳都是 steady_clock 纳秒。
struct GraphRunnerStats {
    /// 与 stats() 同一个类型：每节点字段只定义一次，避免两份定义漂移。
    using PerNode = GraphNodeStats;

    uint64_t ticks = 0;
    uint64_t deadline_misses = 0;
    uint64_t steps = 0;                // Σ per_node.steps
    uint64_t overruns = 0;             // Σ per_node.overruns（单步 > 该节点自己的周期）
    uint64_t gate_misses = 0;          // Σ per_node.gate_misses
    uint64_t total_step_ns = 0;        // Σ per_node.total_step_ns
    uint64_t max_step_ns = 0;          // max per_node.max_step_ns
    uint64_t max_tick_ns = 0;          // 最长整拍（Tick 入口到出口，不含 Run 的睡眠）
    uint64_t stalled_ticks = 0;        // 整拍 > 2 × base_period_ns 的次数
    uint64_t last_tick_ns = 0;         // 最后一拍完成时刻；0 = 还没完整跑过一拍
    uint64_t last_progress_ns = 0;     // 最后一次心跳时刻；0 = 从未开始
    uint64_t phase = 0;                // stage 对应的相位号
    uint64_t node = kUnscheduledNode;  // stage 对应的节点下标；kUnscheduledNode = 无
    GraphRunnerStage stage = GraphRunnerStage::kIdle;
    bool running = false;           // Run / RunTicks 是否正在执行
    std::vector<PerNode> per_node;  // 与 components 对齐（本地节点下标升序）

    double mean_us() const {
        return steps == 0
                   ? 0.0
                   : static_cast<double>(total_step_ns) / static_cast<double>(steps) / 1000.0;
    }
    double max_us() const { return static_cast<double>(max_step_ns) / 1000.0; }

    /// 距最后一拍完成的年龄；last_tick_ns == 0（还没跑完过一拍）或 now 更早时 0。
    uint64_t tick_age_ns(uint64_t now_ns) const {
        return last_tick_ns != 0 && now_ns > last_tick_ns ? now_ns - last_tick_ns : 0;
    }

    /// 距最后一次心跳的年龄；语义同上。
    uint64_t progress_age_ns(uint64_t now_ns) const {
        return last_progress_ns != 0 && now_ns > last_progress_ns ? now_ns - last_progress_ns : 0;
    }

    /// 挂起判定：running 且最后一次进展距 now 超过 2 × period_ns。
    ///
    /// 取 last_tick_ns / last_progress_ns 的较大者：一拍跑完时两者都推进；卡在
    /// 一拍内部时只有 last_progress_ns 停在那里（tick 尚未完成）。running 为
    /// false（跑完了或还没开始）永远不算挂起——否则空闲的 runner 会被误判。
    ///
    /// 阈值是 2× 而不是 1×：正常唤醒抖动会让单拍略超 period，Run() 也允许落后
    /// 一拍再重新对齐；1× 会把普通抖动算成挂起，2× 意味着已经丢掉整整一拍。
    bool stalled(uint64_t now_ns, uint64_t period_ns) const {
        if (!running || period_ns == 0) {
            return false;
        }
        const uint64_t mark = last_progress_ns > last_tick_ns ? last_progress_ns : last_tick_ns;
        if (mark == 0 || now_ns <= mark) {
            return false;
        }
        const uint64_t age = now_ns - mark;
        // age > 2 × period，写成减法避免 period 接近 UINT64_MAX 时溢出。
        return age > period_ns && age - period_ns > period_ns;
    }
};

/// 门控等待函数。
///
/// 在 consumer 的 Step 之前调用；deadline_ns 是本拍（所有相位）的绝对截止时刻
/// （steady_clock 时间轴），0 表示"没有节拍约束"（RunTicks / 确定性回放）。
///
/// 返回值语义：
///   true  = 可以跑（等到了新数据，或明确选择"用上一帧继续跑"）
///   false = 本拍不跑，计入 gate_misses；控制环该跳一拍还是读老数据，只有应用
///           自己知道，所以这个策略放在等待函数里，不写死在执行器里。
using GateWaitFn = std::function<bool(const Gate& gate, uint64_t deadline_ns)>;

/// 静态循环执行器：按 Schedule 的相位驱动同进程组件。
///
/// 与 Scheduler 的关系：Scheduler 一个组件一个线程，没有顺序；GraphRunner
/// 一个线程按相位顺序跑，换来"上游先完成"这条保证。两者驱动的是同一个
/// Component 接口，同一批组件可以在两种模式下切换（但顺序保证不同，这点必须
/// 明确，见 docs/18-graph.md §7）。
class GraphRunner {
public:
    /// components 按**本地节点下标升序**一一对应（跨进程节点不占位，调用方也
    /// 实例化不了远端组件）。图里有门控时必须提供等待函数，否则拒绝创建：
    /// 少一个门控就等于按错误顺序跑，不能静默降级。
    static std::optional<GraphRunner> Create(const Schedule& schedule,
                                             std::vector<Component*> components,
                                             std::string* error = nullptr);
    static std::optional<GraphRunner> Create(const Schedule& schedule,
                                             std::vector<Component*> components,
                                             GateWaitFn gate_wait, std::string* error = nullptr);

    /// 按真实时间跑 duration，内部按**绝对**截止时刻推进基准拍。
    /// 返回 false 表示被打断：某个组件的 Step() 返回了 false。
    bool Run(std::chrono::milliseconds duration);

    /// 只跑逻辑拍、不做节拍等待（确定性测试与回放用）。语义与 Run 相同。
    bool RunTicks(uint64_t ticks);

    const Schedule& schedule() const { return schedule_; }
    uint64_t base_period_ns() const { return schedule_.base_period_ns; }
    uint64_t ticks() const { return ticks_; }
    uint64_t deadline_misses() const { return deadline_misses_; }
    const std::vector<GraphNodeStats>& stats() const { return stats_; }

    /// 健康快照：可以在 Run / RunTicks 执行期间从另一个线程调用。
    ///
    /// 与 stats() 的分工：
    ///   stats()    每节点明细，跑完后取；**不**与其他线程并发（与接入前一致）。
    ///   health()   整拍 + 每节点，逐字段原子读，运行中也能取（字段之间不保证
    ///              是同一瞬间）。挂起检测只需要它：last_tick_ns/last_progress_ns
    ///              的年龄超过 2×base_period_ns 且 running 为真，就说明没有进展。
    GraphRunnerStats health() const;

    /// 是否发布整拍级健康统计（默认 true）。
    ///
    /// 关闭后 `stats()` 的每节点统计照旧（与接入前行为一致），但 health() 的
    /// tick 级字段停止更新：省掉每拍 O(节点数) 的发布和心跳写，代价是外部再也
    /// 看不到挂起。用于热路径，以及测试里做"开/关统计"的开销对比。
    void SetStatsEnabled(bool enabled) { stats_enabled_ = enabled; }
    bool stats_enabled() const { return stats_enabled_; }

    void SetOverrunPolicy(const std::string& policy) { overrun_policy_ = policy; }
    const std::string& overrun_policy() const { return overrun_policy_; }

    void PrintStats(std::FILE* out = stdout) const;

private:
    GraphRunner() = default;

    /// 跑一拍。deadline_ns 传给门控等待函数；返回 false 表示组件要求停止。
    bool Tick(uint64_t deadline_ns);

    /// 每节点发布槽：热路径只写 plain stats_，每拍末尾拷进这些原子量。
    struct PublishedNodeStats {
        std::atomic<uint64_t> steps{0};
        std::atomic<uint64_t> overruns{0};
        std::atomic<uint64_t> gate_misses{0};
        std::atomic<uint64_t> max_step_ns{0};
        std::atomic<uint64_t> total_step_ns{0};
    };

    /// 整拍/心跳发布槽。整体堆分配：GraphRunner 必须可移动（Create 返回
    /// optional<GraphRunner>），而 std::atomic 不可拷贝/移动。
    struct HealthSlots {
        std::atomic<uint64_t> ticks{0};
        std::atomic<uint64_t> deadline_misses{0};
        std::atomic<uint64_t> steps{0};
        std::atomic<uint64_t> overruns{0};
        std::atomic<uint64_t> gate_misses{0};
        std::atomic<uint64_t> total_step_ns{0};
        std::atomic<uint64_t> max_step_ns{0};
        std::atomic<uint64_t> max_tick_ns{0};
        std::atomic<uint64_t> stalled_ticks{0};
        std::atomic<uint64_t> last_tick_ns{0};
        std::atomic<uint64_t> last_progress_ns{0};
        std::atomic<uint64_t> phase{0};
        std::atomic<uint64_t> node{kUnscheduledNode};
        std::atomic<GraphRunnerStage> stage{GraphRunnerStage::kIdle};
        std::atomic<bool> running{false};
        std::unique_ptr<PublishedNodeStats[]> nodes;
        size_t node_count = 0;
    };

    /// 心跳：只写原子量，不取时钟（时间戳由调用方给一个已经取过的值）。
    void Heartbeat(GraphRunnerStage stage, size_t phase, size_t node, uint64_t at_ns);
    /// 把本拍结束时的 plain 统计发布到原子槽（O(节点数)，每拍一次）。
    void Publish(uint64_t tick_end_ns);
    /// Run / RunTicks 的进入/退出：只动 running 与 stage，每次调用一次。
    /// at_ns 由调用方给一个已经取过的时长起点，避免为心跳多取一次时钟。
    void BeginRun(uint64_t at_ns);
    void EndRun();

    Schedule schedule_;
    std::vector<Component*> components_;              // 按本地节点升序
    std::vector<size_t> component_of_node_;           // 节点下标 -> components_ 下标
    std::vector<uint64_t> period_ticks_;              // 节点下标 -> 每多少拍触发一次
    std::vector<std::vector<size_t>> gates_by_node_;  // 节点下标 -> schedule_.gates 下标
    GateWaitFn gate_wait_;
    std::vector<GraphNodeStats> stats_;  // 与 components_ 对齐
    uint64_t ticks_ = 0;
    uint64_t deadline_misses_ = 0;
    uint64_t max_tick_ns_ = 0;
    uint64_t stalled_ticks_ = 0;
    bool stats_enabled_ = true;
    std::string overrun_policy_ = "count";
    std::unique_ptr<HealthSlots> health_slots_;
};

inline std::optional<GraphRunner> GraphRunner::Create(const Schedule& schedule,
                                                      std::vector<Component*> components,
                                                      std::string* error) {
    return Create(schedule, std::move(components), GateWaitFn{}, error);
}

inline std::optional<GraphRunner> GraphRunner::Create(const Schedule& schedule,
                                                      std::vector<Component*> components,
                                                      GateWaitFn gate_wait, std::string* error) {
    auto fail = [error](const std::string& message) -> std::optional<GraphRunner> {
        if (error != nullptr) {
            *error = message;
        }
        return std::nullopt;
    };

    // 执行器约束只在 Schedule::Runnable() 里实现一次：空图 / 基准拍 / 周期整数
    // 倍 / 相位自洽都由它判，Create 与 BuildSchedule 用同一套错误码，不会再出现
    // "构建期一个码、执行期另一个码"。
    std::string schedule_error;
    if (!schedule.Runnable(&schedule_error)) {
        return fail(schedule_error);
    }
    if (components.size() != schedule.local_count()) {
        return fail(detail::GraphError(
            "E_GRAPH_COMPONENT_COUNT",
            "组件数 " + std::to_string(components.size()) + " 与本地节点数 " +
                std::to_string(schedule.local_count()) +
                " 不一致；components 按本地节点下标升序一一对应（跨进程节点不占位）"));
    }
    for (size_t i = 0; i < components.size(); ++i) {
        if (components[i] == nullptr) {
            return fail(detail::GraphError("E_GRAPH_NULL_COMPONENT",
                                           "第 " + std::to_string(i) + " 个本地组件的指针是空的"));
        }
    }
    if (!schedule.gates.empty() && !gate_wait) {
        return fail(detail::GraphError(
            "E_GRAPH_GATE_NO_WAITER",
            "调度里有 " + std::to_string(schedule.gates.size()) +
                " 个跨进程门控，但没有提供 GateWaitFn：没有等待函数就只能按本地相位跑，等于"
                "把\"等对端\"这条约束静默丢掉。要么提供等待函数，要么用 "
                "CrossProcessMode::kReject 在构建期拒绝"));
    }

    GraphRunner runner;
    runner.schedule_ = schedule;
    runner.components_ = std::move(components);
    runner.gate_wait_ = std::move(gate_wait);
    runner.component_of_node_.assign(schedule.size(), kUnscheduledNode);
    runner.period_ticks_.assign(schedule.size(), 0);
    runner.gates_by_node_.resize(schedule.size());
    runner.stats_.resize(schedule.local_count());
    runner.health_slots_ = std::make_unique<HealthSlots>();
    runner.health_slots_->node_count = schedule.local_count();
    runner.health_slots_->nodes = std::make_unique<PublishedNodeStats[]>(schedule.local_count());

    size_t local_next = 0;
    for (size_t node = 0; node < schedule.size(); ++node) {
        if (schedule.depth[node] == kUnscheduledNode) {
            continue;  // 跨进程节点：本地没有组件实例
        }
        // Runnable() 已保证 period 非零、是 base 的整数倍，且本地节点数 == order
        // 长度 == stats_ 长度；这里只做映射与除法。
        runner.component_of_node_[node] = local_next;
        runner.period_ticks_[node] = schedule.period_ns[node] / schedule.base_period_ns;
        runner.stats_[local_next].name = schedule.node_names[node];
        ++local_next;
    }
    for (size_t gate = 0; gate < schedule.gates.size(); ++gate) {
        runner.gates_by_node_[schedule.gates[gate].consumer].push_back(gate);
    }
    if (error != nullptr) {
        error->clear();
    }
    return runner;
}

inline void GraphRunner::Heartbeat(GraphRunnerStage stage, size_t phase, size_t node,
                                   uint64_t at_ns) {
    HealthSlots& slots = *health_slots_;
    slots.stage.store(stage, std::memory_order_relaxed);
    slots.phase.store(phase, std::memory_order_relaxed);
    slots.node.store(node, std::memory_order_relaxed);
    slots.last_progress_ns.store(at_ns, std::memory_order_relaxed);
}

inline void GraphRunner::Publish(uint64_t tick_end_ns) {
    HealthSlots& slots = *health_slots_;
    uint64_t steps = 0;
    uint64_t overruns = 0;
    uint64_t gate_misses = 0;
    uint64_t total_step_ns = 0;
    uint64_t max_step_ns = 0;
    for (size_t i = 0; i < stats_.size(); ++i) {
        const GraphNodeStats& slot = stats_[i];
        steps += slot.steps;
        overruns += slot.overruns;
        gate_misses += slot.gate_misses;
        total_step_ns += slot.total_step_ns;
        if (slot.max_step_ns > max_step_ns) {
            max_step_ns = slot.max_step_ns;
        }
        PublishedNodeStats& published = slots.nodes[i];
        published.steps.store(slot.steps, std::memory_order_relaxed);
        published.overruns.store(slot.overruns, std::memory_order_relaxed);
        published.gate_misses.store(slot.gate_misses, std::memory_order_relaxed);
        published.max_step_ns.store(slot.max_step_ns, std::memory_order_relaxed);
        published.total_step_ns.store(slot.total_step_ns, std::memory_order_relaxed);
    }
    slots.ticks.store(ticks_, std::memory_order_relaxed);
    slots.deadline_misses.store(deadline_misses_, std::memory_order_relaxed);
    slots.steps.store(steps, std::memory_order_relaxed);
    slots.overruns.store(overruns, std::memory_order_relaxed);
    slots.gate_misses.store(gate_misses, std::memory_order_relaxed);
    slots.total_step_ns.store(total_step_ns, std::memory_order_relaxed);
    slots.max_step_ns.store(max_step_ns, std::memory_order_relaxed);
    slots.max_tick_ns.store(max_tick_ns_, std::memory_order_relaxed);
    slots.stalled_ticks.store(stalled_ticks_, std::memory_order_relaxed);
    // last_tick_ns 只在整拍**完成**时推进：挂起期间它不动，这正是外部判据。
    slots.last_tick_ns.store(tick_end_ns, std::memory_order_relaxed);
    slots.last_progress_ns.store(tick_end_ns, std::memory_order_relaxed);
    slots.phase.store(0, std::memory_order_relaxed);
    slots.node.store(kUnscheduledNode, std::memory_order_relaxed);
    slots.stage.store(GraphRunnerStage::kTick, std::memory_order_relaxed);
}

inline void GraphRunner::BeginRun(uint64_t at_ns) {
    if (!stats_enabled_ || health_slots_ == nullptr) {
        return;
    }
    // 心跳先写、再用 release 置 running：读方 acquire 到 running=true 时，
    // 一定已经能看到这个新心跳，不会把"刚启动"误判成"已经停了很久"。
    Heartbeat(GraphRunnerStage::kTick, 0, kUnscheduledNode, at_ns);
    health_slots_->running.store(true, std::memory_order_release);
}

inline void GraphRunner::EndRun() {
    if (!stats_enabled_ || health_slots_ == nullptr) {
        return;
    }
    health_slots_->stage.store(GraphRunnerStage::kIdle, std::memory_order_relaxed);
    health_slots_->running.store(false, std::memory_order_release);
}

inline bool GraphRunner::Tick(uint64_t deadline_ns) {
    const uint64_t tick_start = detail::SteadyNs();
    // 心跳只复用本函数**已经**取过的时钟：tick_start 与每步的 started/step_ns。
    // 进入相位、门控等待前后都不再调 clock_gettime，所以接入健康统计没有新增
    // 系统调用（开销只剩几个 relaxed store，见 docs/40-runner-health.md §6）。
    uint64_t heartbeat = tick_start;
    size_t phase_index = 0;
    if (stats_enabled_) {
        Heartbeat(GraphRunnerStage::kTick, 0, kUnscheduledNode, tick_start);
    }
    for (const Schedule::Phase& phase : schedule_.phases) {
        if (stats_enabled_) {
            // 相位入口也推进心跳：卡在第 3 个相位时，phase/node 能直接指出位置。
            Heartbeat(GraphRunnerStage::kTick, phase_index, kUnscheduledNode, heartbeat);
        }
        for (size_t node : phase.nodes) {
            const uint64_t every = period_ticks_[node];
            if (every == 0 || ticks_ % every != 0) {
                continue;  // 这一拍不该它跑（周期是基准拍的整数倍）
            }
            const size_t component_index = component_of_node_[node];
            bool gated = true;
            if (stats_enabled_ && !gates_by_node_[node].empty()) {
                // 等待函数可能合法地阻塞很久；先记下"在等门控、等哪个节点"，
                // 外部就不会把一次正常的长等待误认为组件挂了。
                Heartbeat(GraphRunnerStage::kGate, phase_index, node, heartbeat);
            }
            for (size_t gate : gates_by_node_[node]) {
                if (!gate_wait_(schedule_.gates[gate], deadline_ns)) {
                    gated = false;
                    break;
                }
            }
            if (!gated) {
                ++stats_[component_index].gate_misses;
                continue;  // 门控没等到新数据：本拍不跑
            }
            Component* component = components_[component_index];
            const uint64_t started = detail::SteadyNs();
            if (stats_enabled_) {
                // 进入 Step 之前写心跳：Step 挂起时外部看到的就是这个时刻。
                Heartbeat(GraphRunnerStage::kStep, phase_index, node, started);
            }
            const bool keep_running = component->Step();
            const uint64_t step_ns = detail::SteadyNs() - started;
            heartbeat = started + step_ns;  // Step 返回时刻（step_ns 已包含它）

            GraphNodeStats& slot = stats_[component_index];
            ++slot.steps;
            slot.total_step_ns += step_ns;
            if (step_ns > slot.max_step_ns) {
                slot.max_step_ns = step_ns;
            }
            if (step_ns > schedule_.period_ns[node]) {
                ++slot.overruns;
                if (overrun_policy_ == "report") {
                    std::fprintf(stderr, "keel: GraphRunner overrun component_index=%zu step_ns=%llu\n",
                                 component_index, static_cast<unsigned long long>(step_ns));
                } else if (overrun_policy_ == "abort") {
                    return false;
                }
            }
            if (!keep_running) {
                return false;  // 这一拍没有**完成**：last_tick_ns 不推进
            }
        }
        ++phase_index;
    }
    const uint64_t tick_ns = detail::SteadyNs() - tick_start;
    ++ticks_;
    if (tick_ns > schedule_.base_period_ns) {
        ++deadline_misses_;  // 整拍超期：相位排得再对也追不回来
    }
    if (tick_ns > max_tick_ns_) {
        max_tick_ns_ = tick_ns;
    }
    // 2× 基准拍才叫"停滞"：1× 是正常抖动与 Run() 允许的一拍落后（见 §4），
    // 2× 意味着这一拍至少丢掉了一个完整触发。
    const uint64_t period = schedule_.base_period_ns;
    if (tick_ns > period && tick_ns - period > period) {
        ++stalled_ticks_;
    }
    if (stats_enabled_) {
        Publish(tick_start + tick_ns);
    }
    return true;
}

inline bool GraphRunner::RunTicks(uint64_t ticks) {
    BeginRun(detail::SteadyNs());
    for (uint64_t i = 0; i < ticks; ++i) {
        if (!Tick(0)) {
            EndRun();
            return false;
        }
    }
    EndRun();
    return true;
}

inline bool GraphRunner::Run(std::chrono::milliseconds duration) {
    const uint64_t total_ns = static_cast<uint64_t>(duration.count()) * 1000000ull;
    const uint64_t start_ns = detail::SteadyNs();
    uint64_t next_ns = 0;
    BeginRun(start_ns);
    for (;;) {
        if (detail::SteadyNs() - start_ns >= total_ns) {
            break;
        }
        // 本拍的绝对截止时刻：整拍（所有相位）必须在这之前跑完。
        const uint64_t deadline_ns = detail::SteadyNs() + schedule_.base_period_ns;
        if (!Tick(deadline_ns)) {
            EndRun();
            return false;
        }
        next_ns += schedule_.base_period_ns;
        const uint64_t now_ns = detail::SteadyNs() - start_ns;
        if (now_ns < next_ns) {
            detail::SleepUntil(start_ns + next_ns);
        } else if (now_ns > next_ns + schedule_.base_period_ns) {
            next_ns = now_ns;  // 落后超过一拍：重新对齐，不追帧
        }
    }
    EndRun();
    return true;
}

inline GraphRunnerStats GraphRunner::health() const {
    GraphRunnerStats out;
    if (health_slots_ == nullptr) {
        return out;
    }
    const HealthSlots& slots = *health_slots_;
    // running 先读（acquire）：BeginRun 用 release 置 true，配对之后本次快照里
    // 的 last_progress_ns 至少是那一次进入的起点，不会把"刚启动"读成旧心跳。
    // 反过来，读到 false 时 stage/last_* 也已是收尾后的值（EndRun 同理）。
    out.running = slots.running.load(std::memory_order_acquire);
    out.ticks = slots.ticks.load(std::memory_order_relaxed);
    out.deadline_misses = slots.deadline_misses.load(std::memory_order_relaxed);
    out.steps = slots.steps.load(std::memory_order_relaxed);
    out.overruns = slots.overruns.load(std::memory_order_relaxed);
    out.gate_misses = slots.gate_misses.load(std::memory_order_relaxed);
    out.total_step_ns = slots.total_step_ns.load(std::memory_order_relaxed);
    out.max_step_ns = slots.max_step_ns.load(std::memory_order_relaxed);
    out.max_tick_ns = slots.max_tick_ns.load(std::memory_order_relaxed);
    out.stalled_ticks = slots.stalled_ticks.load(std::memory_order_relaxed);
    out.last_tick_ns = slots.last_tick_ns.load(std::memory_order_relaxed);
    out.last_progress_ns = slots.last_progress_ns.load(std::memory_order_relaxed);
    out.phase = slots.phase.load(std::memory_order_relaxed);
    out.node = slots.node.load(std::memory_order_relaxed);
    out.stage = slots.stage.load(std::memory_order_relaxed);
    // 名字在 Create 之后只读，和 Tick 写入的计数字段是不同成员；这里安全。
    out.per_node.resize(stats_.size());
    const size_t count = stats_.size() < slots.node_count ? stats_.size() : slots.node_count;
    for (size_t i = 0; i < count; ++i) {
        GraphNodeStats& node = out.per_node[i];
        node.name = stats_[i].name;
        const PublishedNodeStats& published = slots.nodes[i];
        node.steps = published.steps.load(std::memory_order_relaxed);
        node.overruns = published.overruns.load(std::memory_order_relaxed);
        node.gate_misses = published.gate_misses.load(std::memory_order_relaxed);
        node.max_step_ns = published.max_step_ns.load(std::memory_order_relaxed);
        node.total_step_ns = published.total_step_ns.load(std::memory_order_relaxed);
    }
    return out;
}

inline void GraphRunner::PrintStats(std::FILE* out) const {
    if (out == nullptr) {
        out = stdout;
    }
    std::fprintf(out, "%-16s %10s %10s %10s %12s %12s\n", "component", "steps", "overruns",
                 "gate_miss", "mean_us", "max_us");
    for (const GraphNodeStats& slot : stats_) {
        std::fprintf(out, "%-16s %10llu %10llu %10llu %12.2f %12.2f\n", slot.name.c_str(),
                     static_cast<unsigned long long>(slot.steps),
                     static_cast<unsigned long long>(slot.overruns),
                     static_cast<unsigned long long>(slot.gate_misses), slot.mean_us(),
                     slot.max_us());
    }
    std::fprintf(out,
                 "ticks=%llu base_period_ns=%llu deadline_misses=%llu max_tick_ns=%llu "
                 "stalled_ticks=%llu\n",
                 static_cast<unsigned long long>(ticks_),
                 static_cast<unsigned long long>(schedule_.base_period_ns),
                 static_cast<unsigned long long>(deadline_misses_),
                 static_cast<unsigned long long>(max_tick_ns_),
                 static_cast<unsigned long long>(stalled_ticks_));
}

}  // namespace keel
