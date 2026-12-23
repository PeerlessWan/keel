// graph_test.cc —— 组件依赖图 / 相位调度的回归测试。
//
// 覆盖 include/keel/graph.h 的全部承诺：
//   1. 线性链 A->B->C  → 3 个相位，顺序正确
//   2. 菱形 A->B, A->C, B->D, C->D → B、C 同相位（相位总数是 3，不是 2：见用例注释）
//   3. 环 A->B->C->A / A<->B / 自环 → 报错且信息含完整环路径
//   4. 依赖不存在的节点 → 报错
//   5. 周期成整数倍才能依赖：100 Hz 依赖 50 Hz 通过，依赖 30 Hz 拒绝；
//      base_period_ns 取本地周期 gcd（2 ms + 3 ms → 1 ms，构建成功且可执行）
//   6. 跨进程依赖：默认拒绝；kChannelGate 降级成通道门控；远端 after 也校验
//      名字存在，重复的跨进程 after 只生成一个门控
//   7. 100 个节点的随机 DAG → 用独立实现的检查器验证（DFS 拓扑序 + 最长路径 DP）
//   8. 空图 / 单节点 → 行为明确（空图可构建不可执行；单节点一个相位）
//   9. 确定性：同一份输入连跑三次，逐字段与 Describe 文本完全相同
//
// 另外覆盖：重名/空名/0 周期、重复 after、通道不产生排序边、200 节点深链、
// 声明顺序无关性、GraphRunner 的相位顺序 / 周期跳拍 / 门控 / 提前停止 / 参数校验。
//
// 判据全部是"结构正确"而不是"跑得快"：相位与深度是纯逻辑，测试不依赖时序，
// 只有最后两个 Run(duration) 用例受机器速度影响，判据给了宽区间。
//
// 每条失败都会打印 [FAIL] 文件:行号 [用例名] 断言，构建类失败还会带上
// Schedule::Describe() 或真实错误信息，不输出裸 "FAIL"。
//
// 退出码 0 表示全部通过。

#include "keel/graph.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <initializer_list>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {

int g_checks = 0;
int g_failures = 0;
const char* g_case = "<未开始>";

// 失败行带上用例名：单独跑某个用例时不用去数行号，CI 日志也能直接定位。
void Fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::printf("[FAIL] %s:%d [%s] %s\n", file, line, g_case, what.c_str());
}

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        Fail(__FILE__, line, std::string("断言失败: ") + expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

constexpr uint64_t k1ms = 1000000ull;
constexpr uint64_t k2ms = 2ull * k1ms;
constexpr uint64_t k10ms = 10ull * k1ms;
constexpr uint64_t k20ms = 20ull * k1ms;
constexpr uint64_t kPeriod100Hz = k10ms;                 // 100 Hz
constexpr uint64_t kPeriod50Hz = k20ms;                  // 50 Hz
constexpr uint64_t kPeriod30Hz = 1000000000ull / 30ull;  // 30 Hz -> 33333333 ns

keel::NodeSpec Node(const char* name, uint64_t period_ns, std::vector<const char*> after = {},
                    std::vector<const char*> inputs = {}, std::vector<const char*> outputs = {},
                    const char* process = nullptr) {
    keel::NodeSpec node;
    node.name = name;
    node.period_ns = period_ns;
    node.after = std::move(after);
    node.inputs = std::move(inputs);
    node.outputs = std::move(outputs);
    node.process = process;
    return node;
}

std::string Join(const std::vector<std::string>& items, const char* separator) {
    std::string text;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            text += separator;
        }
        text += items[i];
    }
    return text;
}

// ---------------------------------------------------------------- 独立检查器
//
// 刻意不复用 graph.h 的 Kahn 分层：这里用递归 DFS 求拓扑序，再用最长路径 DP
// 重算深度，两边只有完全一致才算通过。检查项：
//   - depth / period_ns / node_names / order 的长度与输入一致
//   - phases 是本地节点的一个划分（每个节点恰好一次、相位非空、depth == 相位号）
//   - order == phases 依次拼接
//   - 每条本地边（after）跨相位：depth[上游] < depth[下游]
//   - 同一相位内没有边（本地边集合与深度差等价，但这里显式再查一次）
//   - order 是拓扑序（每条边在上游之后）
//   - depth == 最长路径长度，相位数 == max(depth)+1（即相位划分是最少的）
bool CheckSchedule(const std::vector<keel::NodeSpec>& nodes, const keel::Schedule& schedule,
                   std::string* why) {
    auto bad = [why](const std::string& text) {
        if (why != nullptr) {
            *why = text;
        }
        return false;
    };
    const size_t count = nodes.size();
    if (schedule.size() != count) {
        return bad("depth.size() != nodes.size()");
    }
    if (schedule.period_ns.size() != count || schedule.node_names.size() != count) {
        return bad("period_ns / node_names 长度与 nodes 不一致");
    }
    for (size_t i = 0; i < count; ++i) {
        if (schedule.period_ns[i] != nodes[i].period_ns) {
            return bad("period_ns[" + std::to_string(i) + "] 与输入不一致");
        }
        if (schedule.node_names[i] != nodes[i].name) {
            return bad("node_names[" + std::to_string(i) + "] 与输入不一致");
        }
    }

    std::map<std::string, size_t> index;
    for (size_t i = 0; i < count; ++i) {
        index[nodes[i].name] = i;
    }

    std::vector<char> local(count, 0);
    size_t local_count = 0;
    for (size_t i = 0; i < count; ++i) {
        local[i] = schedule.depth[i] != keel::kUnscheduledNode ? 1 : 0;
        local_count += local[i] != 0 ? 1u : 0u;
    }
    if (schedule.local_count() != local_count) {
        return bad("local_count() 与 depth 里的本地节点数不一致");
    }

    // phases 必须是本地节点的一个划分。
    std::vector<size_t> phase_of(count, keel::kUnscheduledNode);
    size_t seen = 0;
    for (size_t phase = 0; phase < schedule.phases.size(); ++phase) {
        if (schedule.phases[phase].nodes.empty()) {
            return bad("存在空相位 phase " + std::to_string(phase));
        }
        for (size_t node : schedule.phases[phase].nodes) {
            if (node >= count) {
                return bad("相位里出现越界节点下标");
            }
            if (local[node] == 0) {
                return bad("跨进程节点出现在本地相位里");
            }
            if (phase_of[node] != keel::kUnscheduledNode) {
                return bad("节点 " + std::to_string(node) + " 出现在多个相位里");
            }
            if (schedule.depth[node] != phase) {
                return bad("depth 与相位号不一致");
            }
            phase_of[node] = phase;
            ++seen;
        }
    }
    if (seen != local_count) {
        return bad("相位没有覆盖全部本地节点");
    }

    std::vector<size_t> flatten;
    for (const keel::Schedule::Phase& phase : schedule.phases) {
        flatten.insert(flatten.end(), phase.nodes.begin(), phase.nodes.end());
    }
    if (flatten != schedule.order) {
        return bad("order 与 phases 的拼接不一致");
    }

    // 依赖边：跨相位、且 order 里上游在前。
    std::vector<size_t> position(count, keel::kUnscheduledNode);
    for (size_t i = 0; i < schedule.order.size(); ++i) {
        if (schedule.order[i] >= count) {
            return bad("order 里出现越界节点下标");
        }
        position[schedule.order[i]] = i;
    }
    for (size_t i = 0; i < count; ++i) {
        if (local[i] == 0) {
            continue;
        }
        for (const char* dependency : nodes[i].after) {
            const auto found = index.find(dependency == nullptr ? "" : dependency);
            if (found == index.end()) {
                return bad("检查器找不到依赖名");
            }
            const size_t producer = found->second;
            if (local[producer] == 0) {
                continue;  // 跨进程边不参与本地排序
            }
            if (schedule.depth[producer] >= schedule.depth[i]) {
                return bad("边 " + std::string(nodes[producer].name) + " -> " + nodes[i].name +
                           " 没有跨相位");
            }
            if (position[producer] >= position[i]) {
                return bad("边 " + std::string(nodes[producer].name) + " -> " + nodes[i].name +
                           " 在 order 里逆序");
            }
        }
    }
    // 同一相位内不能有边（显式再查一遍，别只依赖深度差）。
    for (const keel::Schedule::Phase& phase : schedule.phases) {
        for (size_t consumer : phase.nodes) {
            for (const char* dependency : nodes[consumer].after) {
                const auto found = index.find(dependency == nullptr ? "" : dependency);
                if (found == index.end()) {
                    return bad("检查器找不到依赖名");
                }
                for (size_t other : phase.nodes) {
                    if (found->second == other && local[other] != 0) {
                        return bad("同一相位内存在依赖边");
                    }
                }
            }
        }
    }

    // 独立拓扑序：递归 DFS 后序（上游先入栈）。
    std::vector<size_t> color(count, 0);  // 0=未访问 1=在栈上 2=完成
    std::vector<size_t> topo;
    bool cyclic = false;
    std::function<void(size_t)> visit = [&](size_t node) {
        color[node] = 1;
        for (const char* dependency : nodes[node].after) {
            const auto found = index.find(dependency == nullptr ? "" : dependency);
            const size_t producer = found->second;
            if (local[producer] == 0) {
                continue;
            }
            if (color[producer] == 1) {
                cyclic = true;
                return;
            }
            if (color[producer] == 0) {
                visit(producer);
            }
        }
        color[node] = 2;
        topo.push_back(node);
    };
    for (size_t i = 0; i < count; ++i) {
        if (local[i] != 0 && color[i] == 0) {
            visit(i);
        }
    }
    if (cyclic) {
        return bad("检查器在被测调度里发现了环");
    }
    if (topo.size() != local_count) {
        return bad("独立拓扑序没有覆盖全部本地节点");
    }

    // 最长路径 DP：深度必须等于"1 + 上游最大深度"。
    std::vector<size_t> longest(count, 0);
    for (size_t node : topo) {
        for (const char* dependency : nodes[node].after) {
            const auto found = index.find(dependency == nullptr ? "" : dependency);
            const size_t producer = found->second;
            if (local[producer] == 0) {
                continue;
            }
            longest[node] = std::max(longest[node], longest[producer] + 1);
        }
    }
    for (size_t i = 0; i < count; ++i) {
        if (local[i] != 0 && schedule.depth[i] != longest[i]) {
            return bad("节点 " + std::to_string(i) + " 的深度不是最长路径长度");
        }
    }
    size_t phase_count = 0;
    for (size_t i = 0; i < count; ++i) {
        if (local[i] != 0) {
            phase_count = std::max(phase_count, schedule.depth[i] + 1);
        }
    }
    if (schedule.phases.size() != phase_count) {
        return bad("相位数不是最小（应为最长路径长度 + 1）");
    }
    return true;
}

// 成功构建 + 独立检查。返回调度供用例继续断言；失败时打印原因并返回空。
std::optional<keel::Schedule> BuildOk(const std::vector<keel::NodeSpec>& nodes, int line) {
    std::string error = "<未调用>";
    std::optional<keel::Schedule> schedule = keel::BuildSchedule(nodes, &error);
    ++g_checks;
    if (!schedule.has_value()) {
        Fail(__FILE__, line, std::string("期望构建成功，实际失败：") + error);
        return std::nullopt;
    }
    std::string why;
    ++g_checks;
    if (!CheckSchedule(nodes, *schedule, &why)) {
        Fail(__FILE__, line, std::string("独立检查器不通过：") + why + "\n" + schedule->Describe());
        return std::nullopt;
    }
    // "构建成功 ⇒ 可执行"：任何 BuildSchedule 的产物都必须通过 Runnable()。
    // 这条不变式正是 2 ms + 3 ms 用例要钉住的漏洞。
    ++g_checks;
    std::string run_error;
    if (!schedule->Runnable(&run_error)) {
        Fail(__FILE__, line, std::string("构建成功但 Schedule::Runnable() 为假：") + run_error);
        return std::nullopt;
    }
    return schedule;
}

// 期望失败：错误码前缀必须匹配，且信息里含全部片段。顺带把真实错误打出来，
// 文档里的错误信息就是从这些行抄的。
void ExpectError(const std::vector<keel::NodeSpec>& nodes, const keel::GraphOptions& options,
                 const char* code, std::initializer_list<const char*> needles, int line) {
    std::string error = "<未调用>";
    const std::optional<keel::Schedule> schedule = keel::BuildSchedule(nodes, options, &error);
    ++g_checks;
    if (schedule.has_value()) {
        Fail(__FILE__, line, std::string("期望 ") + code + " 失败，实际构建成功");
        return;
    }
    if (error.rfind(code, 0) != 0) {
        Fail(__FILE__, line, std::string("期望错误码 ") + code + "，实际：" + error);
        return;
    }
    for (const char* needle : needles) {
        if (error.find(needle) == std::string::npos) {
            Fail(__FILE__, line, std::string(code) + " 的信息缺少 \"" + needle + "\"：" + error);
            return;
        }
    }
    std::printf("  [error] %s\n", error.c_str());
}

void ExpectError(const std::vector<keel::NodeSpec>& nodes, const char* code,
                 std::initializer_list<const char*> needles, int line) {
    ExpectError(nodes, keel::GraphOptions{}, code, needles, line);
}

// ---------------------------------------------------------------- 1. 线性链
void TestLinearChain() {
    std::printf("== 线性链 A->B->C\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms, {}, {}, {"scan"}),
        Node("b", k10ms, {"a"}, {"scan"}, {"track"}),
        Node("c", k10ms, {"b"}, {"track"}, {"cmd"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == 3);
    CHECK(schedule->depth == (std::vector<size_t>{0, 1, 2}));
    CHECK(schedule->order == (std::vector<size_t>{0, 1, 2}));
    CHECK(schedule->base_period_ns == k10ms);
    CHECK(schedule->gates.empty());
    CHECK(schedule->local_count() == 3);
    CHECK(schedule->phases[0].nodes == (std::vector<size_t>{0}));
    CHECK(schedule->phases[1].nodes == (std::vector<size_t>{1}));
    CHECK(schedule->phases[2].nodes == (std::vector<size_t>{2}));
    std::printf("%s\n", schedule->Describe().c_str());
}

// 声明顺序与依赖方向无关：反过来声明，深度必须按名字一致。
void TestLinearChainDeclarationOrder() {
    std::printf("== 线性链（倒序声明）\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("c", k10ms, {"b"}),
        Node("b", k10ms, {"a"}),
        Node("a", k10ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == 3);
    CHECK(schedule->depth[0] == 2);  // c
    CHECK(schedule->depth[1] == 1);  // b
    CHECK(schedule->depth[2] == 0);  // a
    CHECK(schedule->order == (std::vector<size_t>{2, 1, 0}));
    CHECK(schedule->phases[0].nodes == (std::vector<size_t>{2}));
}

// ---------------------------------------------------------------- 2. 菱形
void TestDiamond() {
    std::printf("== 菱形 A->B, A->C, B->D, C->D\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms),
        Node("b", k10ms, {"a"}),
        Node("c", k10ms, {"a"}),
        Node("d", k10ms, {"b", "c"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    // 最长路径 A->B->D 有 3 个节点，所以相位是 A | B,C | D 三层。
    // 任务书写的"2 个相位"与最长路径分层无关：若 B、C 之外还要把 A、D 压进
    // 同一相位，就会违反 A->B->D 的顺序。这里守住真正的性质：B、C 同相位。
    CHECK(schedule->phases.size() == 3);
    CHECK(schedule->depth == (std::vector<size_t>{0, 1, 1, 2}));
    CHECK(schedule->phases[1].nodes == (std::vector<size_t>{1, 2}));
    CHECK(schedule->phases[0].nodes == (std::vector<size_t>{0}));
    CHECK(schedule->phases[2].nodes == (std::vector<size_t>{3}));
    CHECK(schedule->order == (std::vector<size_t>{0, 1, 2, 3}));
    std::printf("%s\n", schedule->Describe().c_str());
}

// ---------------------------------------------------------------- 3. 环
void TestCycle() {
    std::printf("== 环 A->B->C->A\n");
    const std::vector<keel::NodeSpec> three = {
        Node("a", k10ms, {"c"}),
        Node("b", k10ms, {"a"}),
        Node("c", k10ms, {"b"}),
    };
    ExpectError(three, "E_GRAPH_CYCLE", {"a -> b -> c -> a", "3 个节点"}, __LINE__);

    // 环外还有一个入度为 0 的节点：消元会先干掉它，环路径不能带上它。
    std::printf("== 环 + 环外节点\n");
    const std::vector<keel::NodeSpec> with_isolated = {
        Node("x", k10ms),        Node("a", k10ms, {"d"}), Node("b", k10ms, {"a"}),
        Node("c", k10ms, {"b"}), Node("d", k10ms, {"c"}),
    };
    // 环外的 x 不入路径：报的必须是真实环，不是"涉及节点集合"。
    ExpectError(with_isolated, "E_GRAPH_CYCLE", {"a -> b -> c -> d -> a", "4 个节点"}, __LINE__);

    std::printf("== 二元环 A<->B\n");
    const std::vector<keel::NodeSpec> two = {
        Node("a", k10ms, {"b"}),
        Node("b", k10ms, {"a"}),
    };
    ExpectError(two, "E_GRAPH_CYCLE", {"a -> b -> a", "2 个节点"}, __LINE__);

    std::printf("== 自环 A->A\n");
    const std::vector<keel::NodeSpec> self = {
        Node("a", k10ms, {"a"}),
        Node("b", k10ms),
    };
    ExpectError(self, "E_GRAPH_CYCLE", {"a -> a", "自环"}, __LINE__);
}

// ---------------------------------------------------------------- 4. 坏引用/坏字段
void TestBadNodes() {
    std::printf("== 依赖不存在的节点\n");
    const std::vector<keel::NodeSpec> unknown = {
        Node("a", k10ms),
        Node("b", k10ms, {"ghost"}),
    };
    ExpectError(unknown, "E_GRAPH_UNKNOWN_DEP", {"b", "ghost"}, __LINE__);

    std::printf("== 重复声明节点名\n");
    ExpectError({Node("a", k10ms), Node("a", k10ms)}, "E_GRAPH_DUPLICATE_NODE",
                {"重复声明", "2 个"}, __LINE__);

    std::printf("== 空名字 / 0 周期\n");
    ExpectError({Node("a", k10ms), Node("", k10ms)}, "E_GRAPH_INVALID_NODE",
                {"第 2 个节点", "name 为空"}, __LINE__);
    ExpectError({Node("z", 0)}, "E_GRAPH_INVALID_PERIOD", {"period_ns=0", "z"}, __LINE__);
    ExpectError({Node("z", k10ms), keel::NodeSpec{}}, "E_GRAPH_INVALID_NODE",
                {"第 2 个节点", "name 为空"}, __LINE__);
}

// 同一个 after 写两遍只算一条边：入度被重复计数会让节点永远不 ready。
void TestDuplicateAfter() {
    std::printf("== 重复 after\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms),
        Node("b", k10ms, {"a", "a", "a"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == 2);
    CHECK(schedule->depth == (std::vector<size_t>{0, 1}));
}

// ---------------------------------------------------------------- 5. 周期兼容性
void TestPeriodCompatibility() {
    std::printf("== 100 Hz 依赖 50 Hz（20 ms 是 10 ms 的整数倍）\n");
    const std::vector<keel::NodeSpec> harmonic = {
        Node("sensor", kPeriod50Hz),
        Node("perception", kPeriod100Hz, {"sensor"}),
    };
    const auto accepted = BuildOk(harmonic, __LINE__);
    if (!accepted) {
        return;
    }
    CHECK(accepted->phases.size() == 2);
    CHECK(accepted->base_period_ns == kPeriod100Hz);

    std::printf("== 50 Hz 依赖 100 Hz（上游更快，同样成整数倍）\n");
    const std::vector<keel::NodeSpec> fast_upstream = {
        Node("sensor", kPeriod100Hz),
        Node("control", kPeriod50Hz, {"sensor"}),
    };
    const auto faster = BuildOk(fast_upstream, __LINE__);
    if (faster) {
        CHECK(faster->phases.size() == 2);
        CHECK(faster->base_period_ns == kPeriod100Hz);
    }

    std::printf("== 100 Hz 依赖 30 Hz（不成整数倍 → 拒绝）\n");
    const std::vector<keel::NodeSpec> inharmonic = {
        Node("sensor", kPeriod30Hz),
        Node("perception", kPeriod100Hz, {"sensor"}),
    };
    ExpectError(inharmonic, "E_GRAPH_PERIOD_NOT_HARMONIC",
                {"33333333", "10000000", "余 3333333", "整数倍"}, __LINE__);

    // 同周期的依赖当然通过。
    const std::vector<keel::NodeSpec> equal = {
        Node("a", kPeriod100Hz),
        Node("b", kPeriod100Hz, {"a"}),
    };
    if (const auto same = BuildOk(equal, __LINE__)) {
        CHECK(same->phases.size() == 2);
    }
}

// ---------------------------------------------------------------- 6. 跨进程
void TestCrossProcess() {
    const std::vector<keel::NodeSpec> nodes = {
        Node("detector", k10ms, {}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {"detector"}, {"scan"}, {"cmd"}, "control"),
    };
    keel::GraphOptions local;  // process = nullptr：所有节点都当本地（单进程图）
    keel::GraphOptions gateway;
    gateway.process = "control";
    gateway.cross_process = keel::CrossProcessMode::kChannelGate;

    std::printf("== 跨进程依赖（默认拒绝）\n");
    keel::GraphOptions reject;
    reject.process = "control";
    ExpectError(nodes, reject, "E_GRAPH_CROSS_PROCESS",
                {"planner", "detector", "perception", "control", "kChannelGate"}, __LINE__);

    std::printf("== 跨进程依赖（降级成通道门控）\n");
    std::string error = "<未调用>";
    const auto schedule = keel::BuildSchedule(nodes, gateway, &error);
    CHECK(schedule.has_value());
    if (!schedule) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(schedule->gates.size() == 1);
    CHECK(schedule->local_count() == 1);
    CHECK(schedule->size() == 2);
    CHECK(schedule->depth[0] == keel::kUnscheduledNode);  // detector 是远端
    CHECK(schedule->depth[1] == 0);                       // planner 从相位 0 开始
    CHECK(schedule->phases.size() == 1);
    CHECK(schedule->gates[0].consumer == 1);
    CHECK(schedule->gates[0].producer == "detector");
    CHECK(schedule->gates[0].channel == "scan");
    std::printf("%s\n", schedule->Describe().c_str());

    // 同一个跨进程 after 写两遍只生成一个门控：重复门控会让等待函数被调两次，
    // 第二帧"没等到"就白扣一次 gate_misses。
    std::printf("== 重复的跨进程 after 只生成一个门控\n");
    const std::vector<keel::NodeSpec> duplicated = {
        Node("detector", k10ms, {}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {"detector", "detector"}, {"scan"}, {"cmd"}, "control"),
    };
    error = "<未调用>";
    const auto deduped = keel::BuildSchedule(duplicated, gateway, &error);
    CHECK(deduped.has_value());
    if (!deduped) {
        std::printf("  error: %s\n", error.c_str());
    } else {
        CHECK(deduped->gates.size() == 1);
        CHECK(deduped->gates[0].consumer == 1);
        CHECK(deduped->gates[0].producer == "detector");
        CHECK(deduped->gates[0].channel == "scan");
    }

    // 远端节点的 after 不参与本地排序，但名字存在性照样校验：拼错一个名字等于
    // 那条远端依赖静默消失，构建期必须报出来。
    std::printf("== 远端节点的 after 也校验引用存在\n");
    const std::vector<keel::NodeSpec> remote_typo = {
        Node("detector", k10ms, {"ghost"}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {"detector"}, {"scan"}, {"cmd"}, "control"),
    };
    ExpectError(remote_typo, gateway, "E_GRAPH_UNKNOWN_DEP", {"detector", "ghost"}, __LINE__);

    // 校验存在性不等于把远端消费者的边搬进本进程：远端节点依赖本地节点时，
    // 门控由远端进程自己建，本进程不生成 gate。
    std::printf("== 远端消费者的边不在本进程建门控\n");
    const std::vector<keel::NodeSpec> remote_consumer = {
        Node("detector", k10ms, {"planner"}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {}, {"scan"}, {"cmd"}, "control"),
    };
    error = "<未调用>";
    const auto remote_schedule = keel::BuildSchedule(remote_consumer, gateway, &error);
    CHECK(remote_schedule.has_value());
    if (!remote_schedule) {
        std::printf("  error: %s\n", error.c_str());
    } else {
        CHECK(remote_schedule->gates.empty());
        CHECK(remote_schedule->depth[0] == keel::kUnscheduledNode);
        CHECK(remote_schedule->depth[1] == 0);
    }

    // 远端周期与本地不成整数倍也不该报错：门控是事件驱动的，不靠相位对齐。
    std::printf("== 门控边不检查周期整数倍\n");
    const std::vector<keel::NodeSpec> mixed = {
        Node("detector", kPeriod30Hz, {}, {}, {"scan"}, "perception"),
        Node("planner", kPeriod100Hz, {"detector"}, {"scan"}, {"cmd"}, "control"),
    };
    error = "<未调用>";
    const auto gated = keel::BuildSchedule(mixed, gateway, &error);
    CHECK(gated.has_value());
    if (!gated) {
        std::printf("  error: %s\n", error.c_str());
    }

    std::printf("== 跨进程依赖但两端口径没有共同通道\n");
    const std::vector<keel::NodeSpec> no_channel = {
        Node("detector", k10ms, {}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {"detector"}, {"track"}, {"cmd"}, "control"),
    };
    ExpectError(no_channel, gateway, "E_GRAPH_CROSS_PROCESS_NO_CHANNEL",
                {"planner", "detector", "inputs", "outputs"}, __LINE__);

    // process = nullptr 时不区分进程：节点自带的 process 字段被忽略，边照常排序。
    std::printf("== process=nullptr 时所有节点都当本地\n");
    error = "<未调用>";
    const auto single = keel::BuildSchedule(nodes, local, &error);
    CHECK(single.has_value());
    if (single) {
        CHECK(single->phases.size() == 2);
        CHECK(single->gates.empty());
        CHECK(single->depth == (std::vector<size_t>{0, 1}));
    }

    // 当前进程在节点表里一个节点都没有。
    std::printf("== 当前进程没有节点\n");
    const std::vector<keel::NodeSpec> remote_only = {
        Node("detector", k10ms, {}, {}, {"scan"}, "perception"),
    };
    ExpectError(remote_only, gateway, "E_GRAPH_NO_LOCAL_NODE", {"control"}, __LINE__);
}

// ---------------------------------------------------------------- 7. 随机 DAG
struct XorShift {
    uint64_t state = 0x9E3779B97F4A7C15ull;

    uint64_t Next() {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        return state;
    }
    uint64_t Below(uint64_t bound) { return Next() % bound; }
};

std::string NodeName(size_t logical) {
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "n%zu", logical);
    return std::string(buffer);
}

// 100 个节点的随机 DAG：逻辑序 i<j 之间以 12% 概率连边（构造上无环），
// 声明顺序随机打乱，再按名字建图。每个种子都跑独立检查器。
void TestRandomDag() {
    std::printf("== 100 节点随机 DAG（20 个种子）\n");
    const size_t count = 100;
    std::vector<std::string> names(count);
    for (size_t i = 0; i < count; ++i) {
        names[i] = NodeName(i);
    }

    size_t edge_total = 0;
    size_t phase_total = 0;
    for (uint64_t seed = 1; seed <= 20; ++seed) {
        XorShift rng;
        rng.state = seed * 0x9E3779B97F4A7C15ull;
        // after[j] = j 的上游（逻辑下标）
        std::vector<std::vector<size_t>> after(count);
        for (size_t j = 0; j < count; ++j) {
            for (size_t i = 0; i < j; ++i) {
                if (rng.Below(100) < 12) {
                    after[j].push_back(i);
                }
            }
        }
        // 声明顺序：n-1 .. 0 的随机排列（用 Fisher-Yates 洗牌）。
        std::vector<size_t> order(count);
        for (size_t i = 0; i < count; ++i) {
            order[i] = i;
        }
        for (size_t i = count; i > 1; --i) {
            const size_t pick = static_cast<size_t>(rng.Below(i));
            std::swap(order[i - 1], order[pick]);
        }

        std::vector<keel::NodeSpec> nodes(count);
        std::vector<std::vector<const char*>> after_ptrs(count);
        for (size_t position = 0; position < count; ++position) {
            const size_t logical = order[position];
            after_ptrs[position].reserve(after[logical].size());
            for (size_t upstream : after[logical]) {
                after_ptrs[position].push_back(names[upstream].c_str());
            }
            nodes[position] = Node(names[logical].c_str(), k10ms, after_ptrs[position]);
            edge_total += after_ptrs[position].size();
        }

        std::string error = "<未调用>";
        const auto schedule = keel::BuildSchedule(nodes, &error);
        ++g_checks;
        if (!schedule.has_value()) {
            Fail(__FILE__, __LINE__, "随机 DAG 构建失败：" + error);
            continue;
        }
        std::string why;
        ++g_checks;
        if (!CheckSchedule(nodes, *schedule, &why)) {
            Fail(__FILE__, __LINE__,
                 "随机 DAG(seed=" + std::to_string(seed) + ") 独立检查不通过：" + why);
            continue;
        }
        phase_total += schedule->phases.size();

        // 相位划分只取决于图结构：换成逻辑序声明，深度必须逐个相同。
        std::vector<keel::NodeSpec> identity(count);
        std::vector<std::vector<const char*>> identity_ptrs(count);
        for (size_t j = 0; j < count; ++j) {
            identity_ptrs[j].reserve(after[j].size());
            for (size_t upstream : after[j]) {
                identity_ptrs[j].push_back(names[upstream].c_str());
            }
            identity[j] = Node(names[j].c_str(), k10ms, identity_ptrs[j]);
        }
        const auto sorted = keel::BuildSchedule(identity, &error);
        ++g_checks;
        if (!sorted.has_value()) {
            Fail(__FILE__, __LINE__, "同一 DAG 按逻辑序声明时构建失败：" + error);
            continue;
        }
        ++g_checks;
        bool same_depth = true;
        for (size_t position = 0; position < count; ++position) {
            const size_t logical = order[position];
            if (schedule->depth[position] != sorted->depth[logical]) {
                same_depth = false;
                Fail(__FILE__, __LINE__,
                     "声明顺序改变了深度：seed=" + std::to_string(seed) + " 节点 " +
                         names[logical] + " A=" + std::to_string(schedule->depth[position]) +
                         " B=" + std::to_string(sorted->depth[logical]));
                break;
            }
        }
        CHECK(same_depth);

        // 同一张图重复构建，结果必须逐字段相同。
        const auto again = keel::BuildSchedule(nodes, &error);
        ++g_checks;
        if (!again.has_value() || again->depth != schedule->depth ||
            again->Describe() != schedule->Describe()) {
            Fail(__FILE__, __LINE__, "同一张图两次构建结果不同");
        }
    }
    std::printf("  20 个种子共 %zu 条边，平均 %.2f 个相位\n", edge_total,
                static_cast<double>(phase_total) / 20.0);
}

// ---------------------------------------------------------------- 8. 其它结构
void TestIndependentNodes() {
    std::printf("== 互不依赖的节点同相位\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k10ms),
        Node("b", kPeriod50Hz),
        Node("c", k10ms),
        Node("d", k10ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == 1);
    CHECK(schedule->phases[0].nodes == (std::vector<size_t>{0, 1, 2, 3}));
    CHECK(schedule->depth == (std::vector<size_t>{0, 0, 0, 0}));
    CHECK(schedule->base_period_ns == k10ms);  // 基准拍取最快的那一个
}

// 通道不产生排序边：共享通道但没有 after 的两个节点仍在同一相位。
// 这是有意的——跨帧反馈就是"读了通道但不排在上游之后"。
void TestChannelsDoNotOrder() {
    std::printf("== 通道不产生排序边\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("producer", k10ms, {}, {}, {"scan"}),
        Node("consumer", k10ms, {}, {"scan"}, {}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == 1);
    CHECK(schedule->depth == (std::vector<size_t>{0, 0}));
}

void TestEmptyGraph() {
    std::printf("== 空图\n");
    std::string error = "<未调用>";
    const std::vector<keel::NodeSpec> nodes;
    const auto schedule = keel::BuildSchedule(nodes, &error);
    CHECK(schedule.has_value());
    CHECK(error.empty());
    if (schedule) {
        CHECK(schedule->phases.empty());
        CHECK(schedule->size() == 0);
        CHECK(schedule->local_count() == 0);
        CHECK(schedule->order.empty());
        CHECK(schedule->empty());
        CHECK(schedule->base_period_ns == 0);
        // 空图的 Describe 必须能直接打印，不能越界访问 phases[0]。
        CHECK(schedule->Describe().find("0 个节点") != std::string::npos);
    }
}

void TestSingleNode() {
    std::printf("== 单节点\n");
    const auto schedule = BuildOk({Node("only", k10ms)}, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->size() == 1);
    CHECK(schedule->local_count() == 1);
    CHECK(schedule->phases.size() == 1);
    CHECK(schedule->phases[0].nodes == (std::vector<size_t>{0}));
    CHECK(schedule->depth == (std::vector<size_t>{0}));
    CHECK(schedule->order == (std::vector<size_t>{0}));
    CHECK(schedule->base_period_ns == k10ms);
    CHECK(schedule->gates.empty());
    CHECK(!schedule->empty());  // 有相位，不算空图
    std::printf("%s\n", schedule->Describe().c_str());
}

// 同一份输入连跑三次，逐字段必须完全相同：相位划分、顺序、周期、名字、
// 基准拍、门控，连 Describe 的文本也一致（CLI / 日志按它比对）。
void TestDeterminism() {
    std::printf("== 同一输入连跑三次\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("imu", 5ull * k1ms),
        Node("camera", k10ms, {"imu"}),
        Node("lidar", k20ms),
        Node("fusion", k20ms, {"camera", "lidar"}),
        Node("control", k10ms, {"fusion"}),
        Node("logger", k20ms),
    };
    const auto first = BuildOk(nodes, __LINE__);
    if (!first) {
        return;
    }
    const std::string first_text = first->Describe();
    for (int run = 2; run <= 3; ++run) {
        std::string error = "<未调用>";
        const auto again = keel::BuildSchedule(nodes, &error);
        ++g_checks;
        if (!again.has_value()) {
            Fail(__FILE__, __LINE__, "第 " + std::to_string(run) + " 次构建失败：" + error);
            continue;
        }
        ++g_checks;
        const bool same =
            again->depth == first->depth && again->order == first->order &&
            again->period_ns == first->period_ns && again->node_names == first->node_names &&
            again->base_period_ns == first->base_period_ns &&
            again->phases.size() == first->phases.size() &&
            again->gates.size() == first->gates.size() && again->Describe() == first_text;
        if (!same) {
            Fail(__FILE__, __LINE__,
                 "第 " + std::to_string(run) + " 次构建与第 1 次不同：\n--- 第 " +
                     std::to_string(run) + " 次 ---\n" + again->Describe() + "\n--- 第 1 次 ---\n" +
                     first_text);
        }
        for (size_t phase = 0; phase < first->phases.size() && phase < again->phases.size();
             ++phase) {
            ++g_checks;
            if (again->phases[phase].nodes != first->phases[phase].nodes) {
                Fail(__FILE__, __LINE__,
                     "第 " + std::to_string(run) + " 次构建的相位 " + std::to_string(phase) +
                         " 节点集合与第 1 次不同");
            }
        }
    }
}

// 深链：阶段划分与环检测都是迭代实现，200 层不该爆栈。
void TestDeepChain() {
    std::printf("== 200 节点深链\n");
    const size_t count = 200;
    std::vector<std::string> names(count);
    for (size_t i = 0; i < count; ++i) {
        names[i] = NodeName(i);
    }
    std::vector<keel::NodeSpec> nodes(count);
    for (size_t i = 0; i < count; ++i) {
        std::vector<const char*> after;
        if (i > 0) {
            after.push_back(names[i - 1].c_str());
        }
        nodes[i] = Node(names[i].c_str(), k10ms, after);
    }
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->phases.size() == count);
    ++g_checks;
    for (size_t i = 0; i < count; ++i) {
        if (schedule->depth[i] != i || schedule->order[i] != i) {
            Fail(__FILE__, __LINE__, "深链的顺序不对：节点 " + std::to_string(i));
            break;
        }
    }
}

// ---------------------------------------------------------------- 9. GraphRunner
class Recorder : public keel::Component {
public:
    Recorder(std::vector<std::string>* log, std::string tag, int stop_at = 0)
        : log_(log), tag_(std::move(tag)), stop_at_(stop_at) {}

    bool Step() override {
        log_->push_back(tag_);
        ++steps_;
        if (stop_at_ > 0 && steps_ >= static_cast<uint64_t>(stop_at_)) {
            return false;
        }
        return true;
    }

    uint64_t steps() const { return steps_; }

private:
    std::vector<std::string>* log_;
    std::string tag_;
    int stop_at_ = 0;
    uint64_t steps_ = 0;
};

// 回归：2 ms 与 3 ms 两个互不依赖的节点。
//
// 旧实现把 base_period_ns 取成本地最小周期 2 ms，3 ms % 2 ms != 0，于是
// BuildSchedule 成功、GraphRunner::Create 必然报 E_GRAPH_RUNNER_PERIOD——
// "能构建但不能执行"。取 gcd 后 base=1 ms，两者都整除，Runnable() 为真。
void TestGcdBasePeriod() {
    std::printf("== 2 ms + 3 ms 互不依赖：base 取 gcd 而不是最小周期\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("two_ms", k2ms),
        Node("three_ms", 3ull * k1ms),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->base_period_ns == k1ms);  // gcd(2 ms, 3 ms) = 1 ms
    CHECK(schedule->phases.size() == 1);      // 互不依赖，同相位
    CHECK(schedule->Runnable());
    std::string error;
    CHECK(schedule->Runnable(&error));
    CHECK(error.empty());
    std::printf("%s\n", schedule->Describe().c_str());

    // 构建成功 == 可执行：执行器要能创建，并真的按 1 ms 基准拍驱动两个节点。
    std::vector<std::string> log;
    Recorder two(&log, "two_ms");
    Recorder three(&log, "three_ms");
    error = "<未调用>";
    auto runner = keel::GraphRunner::Create(*schedule, {&two, &three}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(runner->base_period_ns() == k1ms);
    // 0..5 拍：two_ms 在 0/2/4 跑，three_ms 在 0/3 跑，且同一拍内按下标升序。
    CHECK(runner->RunTicks(6));
    CHECK(two.steps() == 3);
    CHECK(three.steps() == 2);
    CHECK(Join(log, ",") == "two_ms,three_ms,two_ms,three_ms,two_ms");
}

void TestRunnerOrder() {
    std::printf("== GraphRunner 按相位顺序驱动\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k1ms),
        Node("b", k1ms, {"a"}),
        Node("c", k1ms, {"b"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    std::vector<std::string> log;
    Recorder a(&log, "a");
    Recorder b(&log, "b");
    Recorder c(&log, "c");
    std::string error = "<未调用>";
    auto runner = keel::GraphRunner::Create(*schedule, {&a, &b, &c}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(runner->base_period_ns() == k1ms);
    CHECK(runner->RunTicks(1));
    CHECK(Join(log, ",") == "a,b,c");
    CHECK(runner->ticks() == 1);
    CHECK(runner->stats().size() == 3);
    CHECK(runner->stats()[0].name == "a");
    CHECK(runner->stats()[0].steps == 1);
    CHECK(runner->stats()[2].steps == 1);

    CHECK(runner->RunTicks(2));
    CHECK(runner->ticks() == 3);
    CHECK(a.steps() == 3);
    CHECK(c.steps() == 3);
    CHECK(log.size() == 9);
    CHECK(Join(log, ",") == "a,b,c,a,b,c,a,b,c");
    runner->PrintStats(stdout);
}

void TestRunnerPeriodSkip() {
    std::printf("== GraphRunner 周期跳拍（2 ms 上游 + 1 ms 下游）\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("slow", k2ms),
        Node("fast", k1ms, {"slow"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    CHECK(schedule->base_period_ns == k1ms);
    std::vector<std::string> log;
    Recorder slow(&log, "slow");
    Recorder fast(&log, "fast");
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&slow, &fast}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(runner->RunTicks(4));
    // 上游每 2 拍跑一次，且它跑的那一拍一定排在下游前面。
    CHECK(Join(log, ",") == "slow,fast,fast,slow,fast,fast");
    CHECK(slow.steps() == 2);
    CHECK(fast.steps() == 4);
    CHECK(runner->ticks() == 4);
}

void TestRunnerGate() {
    std::printf("== GraphRunner 门控\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("detector", k10ms, {}, {}, {"scan"}, "perception"),
        Node("planner", k10ms, {"detector"}, {"scan"}, {"cmd"}, "control"),
    };
    keel::GraphOptions options;
    options.process = "control";
    options.cross_process = keel::CrossProcessMode::kChannelGate;
    std::string error = "<未调用>";
    const auto schedule = keel::BuildSchedule(nodes, options, &error);
    CHECK(schedule.has_value());
    if (!schedule) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    std::vector<std::string> log;
    Recorder planner(&log, "planner");

    // 没有等待函数就必须拒绝：门控是"等对端"这条约束的唯一载体。
    std::string missing;
    const auto refused = keel::GraphRunner::Create(*schedule, {&planner}, &missing);
    CHECK(!refused.has_value());
    CHECK(missing.rfind("E_GRAPH_GATE_NO_WAITER", 0) == 0);
    std::printf("  [error] %s\n", missing.c_str());

    int calls = 0;
    int gates_seen = 0;
    keel::GateWaitFn waiter = [&](const keel::Gate& gate, uint64_t deadline_ns) {
        ++calls;
        if (gate.channel == "scan" && gate.producer == "detector") {
            ++gates_seen;
        }
        CHECK(deadline_ns == 0);  // RunTicks 没有节拍约束
        return calls != 2;        // 第二拍"没有新数据"
    };
    error = "<未调用>";
    auto runner = keel::GraphRunner::Create(*schedule, {&planner}, waiter, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(runner->RunTicks(3));
    CHECK(calls == 3);
    CHECK(gates_seen == 3);
    CHECK(planner.steps() == 2);  // 第二拍被门控挡掉
    CHECK(runner->stats()[0].gate_misses == 1);
    CHECK(Join(log, ",") == "planner,planner");
    runner->PrintStats(stdout);
}

void TestRunnerStop() {
    std::printf("== GraphRunner 提前停止\n");
    const std::vector<keel::NodeSpec> nodes = {
        Node("a", k1ms),
        Node("b", k1ms, {"a"}),
    };
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    std::vector<std::string> log;
    Recorder a(&log, "a", /*stop_at=*/2);
    Recorder b(&log, "b");
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&a, &b}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(!runner->RunTicks(5));  // 第二拍 a 要求停
    CHECK(a.steps() == 2);
    CHECK(b.steps() == 1);  // 停的那一拍下游不再跑（顺序保证的另一面）
    CHECK(Join(log, ",") == "a,b,a");
    CHECK(runner->ticks() == 1);
}

void TestRunnerArguments() {
    std::printf("== GraphRunner 参数校验\n");
    const std::vector<keel::NodeSpec> three = {
        Node("a", k1ms),
        Node("b", k1ms),
        Node("c", k1ms),
    };
    const auto schedule = BuildOk(three, __LINE__);
    if (!schedule) {
        return;
    }
    std::vector<std::string> log;
    Recorder a(&log, "a");
    Recorder b(&log, "b");

    std::string error;
    auto too_few = keel::GraphRunner::Create(*schedule, {&a, &b}, &error);
    CHECK(!too_few.has_value());
    CHECK(error.rfind("E_GRAPH_COMPONENT_COUNT", 0) == 0);
    std::printf("  [error] %s\n", error.c_str());

    error = "<未调用>";
    auto with_null = keel::GraphRunner::Create(*schedule, {&a, nullptr, &b}, &error);
    CHECK(!with_null.has_value());
    CHECK(error.rfind("E_GRAPH_NULL_COMPONENT", 0) == 0);

    // gcd 之后 BuildSchedule 的产物不可能违反"周期是 base 整数倍"，E_GRAPH_RUNNER_PERIOD
    // 只剩手搓/反序列化的 Schedule 能触发。这里手工把 base 改成 2 ms，验证
    // Runnable() 与 Create 用的是同一个错误码（两处判定收敛到一处实现）。
    std::printf("== 手搓 Schedule：基准拍不整除周期\n");
    const std::vector<keel::NodeSpec> mixed = {
        Node("two_ms", k2ms),
        Node("three_ms", 3ull * k1ms),
    };
    const auto mixed_schedule = BuildOk(mixed, __LINE__);
    if (mixed_schedule) {
        keel::Schedule tampered = *mixed_schedule;
        tampered.base_period_ns = k2ms;  // 3 ms 不是 2 ms 的整数倍
        std::string run_error;
        CHECK(!tampered.Runnable(&run_error));
        CHECK(run_error.rfind("E_GRAPH_RUNNER_PERIOD", 0) == 0);
        std::printf("  [runnable] %s\n", run_error.c_str());

        Recorder first(&log, "two_ms");
        Recorder second(&log, "three_ms");
        error = "<未调用>";
        auto refuses = keel::GraphRunner::Create(tampered, {&first, &second}, &error);
        CHECK(!refuses.has_value());
        CHECK(error.rfind("E_GRAPH_RUNNER_PERIOD", 0) == 0);
        std::printf("  [error] %s\n", error.c_str());
    }

    std::printf("== 空图不能执行\n");
    std::string empty_error;
    const std::vector<keel::NodeSpec> none;
    const auto empty_schedule = keel::BuildSchedule(none, &empty_error);
    CHECK(empty_schedule.has_value());
    if (empty_schedule) {
        std::string why;
        CHECK(!empty_schedule->Runnable(&why));
        CHECK(why.rfind("E_GRAPH_EMPTY", 0) == 0);
        error = "<未调用>";
        auto refuses = keel::GraphRunner::Create(*empty_schedule, {}, &error);
        CHECK(!refuses.has_value());
        CHECK(error.rfind("E_GRAPH_EMPTY", 0) == 0);
    }
}

void TestRunnerWallClock() {
    std::printf("== GraphRunner Run(duration)\n");
    const std::vector<keel::NodeSpec> nodes = {Node("tick", k1ms)};
    const auto schedule = BuildOk(nodes, __LINE__);
    if (!schedule) {
        return;
    }
    std::vector<std::string> log;
    Recorder tick(&log, "tick");
    std::string error;
    auto runner = keel::GraphRunner::Create(*schedule, {&tick}, &error);
    CHECK(runner.has_value());
    if (!runner) {
        std::printf("  error: %s\n", error.c_str());
        return;
    }
    CHECK(runner->Run(std::chrono::milliseconds(0)));
    CHECK(runner->ticks() == 0);
    CHECK(runner->Run(std::chrono::milliseconds(5)));
    // 1 ms 基准拍跑 5 ms：理想 5 拍，给 3..8 的容差（机器被抢占时也只多不少）。
    CHECK(runner->ticks() >= 3);
    CHECK(runner->ticks() <= 8);
    std::printf("  5 ms 跑了 %llu 拍\n", static_cast<unsigned long long>(runner->ticks()));
}

}  // namespace

int main() {
    struct CaseEntry {
        const char* name;
        void (*run)();
    };
    const CaseEntry cases[] = {
        {"线性链", TestLinearChain},
        {"线性链（倒序声明）", TestLinearChainDeclarationOrder},
        {"菱形", TestDiamond},
        {"环与自环", TestCycle},
        {"坏字段与坏引用", TestBadNodes},
        {"重复 after", TestDuplicateAfter},
        {"周期兼容", TestPeriodCompatibility},
        {"跨进程", TestCrossProcess},
        {"随机 DAG", TestRandomDag},
        {"独立节点", TestIndependentNodes},
        {"通道不建边", TestChannelsDoNotOrder},
        {"空图", TestEmptyGraph},
        {"单节点", TestSingleNode},
        {"确定性", TestDeterminism},
        {"深链", TestDeepChain},
        {"gcd 基准拍", TestGcdBasePeriod},
        {"Runner 相位顺序", TestRunnerOrder},
        {"Runner 周期跳拍", TestRunnerPeriodSkip},
        {"Runner 门控", TestRunnerGate},
        {"Runner 提前停止", TestRunnerStop},
        {"Runner 参数校验", TestRunnerArguments},
        {"Runner 墙钟运行", TestRunnerWallClock},
    };
    for (const CaseEntry& entry : cases) {
        g_case = entry.name;
        entry.run();
    }

    if (g_failures != 0) {
        std::printf("%s 项检查中有 %s 项失败\n", std::to_string(g_checks).c_str(),
                    std::to_string(g_failures).c_str());
        return 1;
    }
    std::printf("全部 %s 项检查通过\n", std::to_string(g_checks).c_str());
    return 0;
}
