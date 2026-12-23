// budget_test.cc —— 资源预算模型的回归测试。
//
// 覆盖：
//   1. 3 通道 / 4 组件 / 2 进程的图：total_segment_bytes 与手算（RequiredBytes 求和）
//      逐字节一致，且通道、进程都被拆到具体名字；
//   2. 读者页占比：max_subscribers=16、payload=64 B、depth=8 的通道，读者页是载荷的
//      128 倍 —— 把“小消息省内存”这个误解钉在断言上；
//   3. CPU 利用率 = Σ(wcet_us / (period_ms × 1000))，100 Hz × 5 ms = 0.5；
//   4/5. Check 的内存超限（what == "memory"/"channel"）与 CPU 超限（what == "cpu"），
//      detail 必须带具体名字与数字，不能只说“超了”；
//   6. 全部通过时返回空 vector；
//   7. 空图：零预算、零违规、不崩溃；
//   8. 两条建模约定：history 取整到 2 的幂（与装配器建环一致）、重名通道只计一次；
//   9. 极端 history 饱和成“装不下”，不能因整数回绕报“装得下”。
//
// 退出码 0 表示全部通过。

#include "keel/budget.h"  // 内部已包含 ring.h（含 C4324 的局部压制）

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "keel/dp/ring.h"  // 已由 budget.h 包含；显式列出，因为测试用真实布局做手工核算

namespace {

using keel::BudgetViolation;
using keel::ResourceBudget;
using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
using keel::deploy::Delivery;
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

void CheckU64(uint64_t actual, uint64_t expected, const char* label, int line) {
    ++g_checks;
    if (actual != expected) {
        Fail(__FILE__, line,
             std::string(label) + " 期望 " + std::to_string(expected) + "，实际 " +
                 std::to_string(actual));
    }
}

void CheckNear(double actual, double expected, double tolerance, const char* label, int line) {
    ++g_checks;
    if (!(std::fabs(actual - expected) <= tolerance)) {
        Fail(__FILE__, line,
             std::string(label) + " 期望 " + std::to_string(expected) + "，实际 " +
                 std::to_string(actual));
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_U64(actual, expected) CheckU64((actual), (expected), #actual, __LINE__)
#define CHECK_NEAR(actual, expected, tolerance) \
    CheckNear((actual), (expected), (tolerance), #actual, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

ChannelSpec Channel(std::string name, size_t payload_bytes, size_t history,
                    Delivery delivery = Delivery::kQueue, size_t subscribers = 1) {
    ChannelSpec channel;
    channel.name = std::move(name);
    channel.payload_bytes = payload_bytes;
    channel.history = history;
    channel.delivery = delivery;
    channel.subscribers = subscribers;
    return channel;
}

ComponentSpec Component(std::string name, std::string process, std::vector<std::string> inputs,
                        std::vector<std::string> outputs, double period_ms = 10.0,
                        double wcet_us = 1000.0) {
    ComponentSpec component;
    component.name = std::move(name);
    component.process = std::move(process);
    component.inputs = std::move(inputs);
    component.outputs = std::move(outputs);
    component.period_ms = period_ms;
    component.wcet_us = wcet_us;
    return component;
}

GraphSpec MakeGraph(std::vector<ChannelSpec> channels, std::vector<ComponentSpec> components) {
    GraphSpec graph;
    graph.channels = std::move(channels);
    graph.components = std::move(components);
    return graph;
}

/// 一条通道的预算必须能被数据面的真实布局解释：
///   - segment_bytes == RequiredBytes(depth, payload, readers)（建段用的同一个函数）；
///   - payload_bytes == slot_count × slot_size；
///   - reader_bytes  == max_readers × kReaderStride（每读者一页）；
///   - 剩下的固定开销 == 头页 + 槽位标记 + 末尾 64 B 对齐填充。
void ExpectChannelLayout(const ResourceBudget::ChannelCost& cost, size_t depth, size_t payload,
                         size_t readers, int line) {
    const keel::dp::RingLayout layout = keel::dp::ComputeLayout(depth, payload, readers);
    const uint64_t required =
        static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(depth, payload, readers));
    ++g_checks;
    if (cost.segment_bytes != required) {
        Fail(__FILE__, line,
             "通道 \"" + cost.name + "\" 的 segment_bytes=" + std::to_string(cost.segment_bytes) +
                 "，RequiredBytes=" + std::to_string(required) + "（预算与实际分配漂移了）");
    }
    CheckU64(cost.payload_bytes,
             static_cast<uint64_t>(layout.slot_count) * static_cast<uint64_t>(layout.slot_size),
             "payload_bytes", line);
    CheckU64(cost.reader_bytes,
             static_cast<uint64_t>(layout.max_readers) *
                 static_cast<uint64_t>(keel::dp::detail::kReaderStride),
             "reader_bytes", line);

    // 载荷在 off_payload 之后连续排布，段尾按页对齐：所以
    // segment_bytes - payload_bytes 至少是 off_payload，且页填充不到一整页。
    const uint64_t before_payload = cost.segment_bytes - cost.payload_bytes;
    CHECK(before_payload >= static_cast<uint64_t>(layout.off_payload));
    CHECK(before_payload < static_cast<uint64_t>(layout.off_payload) +
                               static_cast<uint64_t>(keel::dp::detail::kPageSize));
    // 读者页之后是标记，再按页对齐才到载荷。
    const uint64_t marks_end =
        static_cast<uint64_t>(layout.off_readers) + cost.reader_bytes +
        static_cast<uint64_t>(layout.slot_count) *
            static_cast<uint64_t>(keel::dp::detail::kMarkStride);
    CHECK(marks_end <= static_cast<uint64_t>(layout.off_payload));
    CHECK(static_cast<uint64_t>(layout.off_payload) - marks_end <
          static_cast<uint64_t>(keel::dp::detail::kPageSize));
}

void PrintCost(const ResourceBudget::ChannelCost& cost) {
    const uint64_t fixed = cost.segment_bytes - cost.payload_bytes - cost.reader_bytes;
    std::printf("    %-10s 段 %6s B = 载荷 %5s + 读者页 %6s + 头/标记 %4s\n", cost.name.c_str(),
                std::to_string(cost.segment_bytes).c_str(),
                std::to_string(cost.payload_bytes).c_str(),
                std::to_string(cost.reader_bytes).c_str(), std::to_string(fixed).c_str());
}

/// 3 通道 / 4 组件 / 2 进程的基准图：
///
///   cam_drv(ecu) --cam(1024B,历史8,2读)--> lane_det(ecu) --lane(256B,历史16,3读)-->
///   planner(soc) --cmd(64B,历史4,1读)--> actuator(soc)
///
/// CPU：ecu = 2000/10000 + 3000/10000 = 0.5；soc = 4000/20000 + 500/5000 = 0.3。
GraphSpec MakePipeline() {
    return MakeGraph({Channel("cam", 1024, 8, Delivery::kQueue, 2),
                      Channel("lane", 256, 16, Delivery::kQueue, 3),
                      Channel("cmd", 64, 4, Delivery::kLatest, 1)},
                     {Component("cam_drv", "ecu", {}, {"cam"}, 10.0, 2000.0),
                      Component("lane_det", "ecu", {"cam"}, {"lane"}, 10.0, 3000.0),
                      Component("planner", "soc", {"lane"}, {"cmd"}, 20.0, 4000.0),
                      Component("actuator", "soc", {"cmd"}, {}, 5.0, 500.0)});
}

// ---------------------------------------------------------------------------
// [1] 真实布局公式：总量与 RequiredBytes 求和逐字节相等
// ---------------------------------------------------------------------------
void TestPipelineBudget() {
    std::printf("\n[1] 3 通道 / 4 组件 / 2 进程：总额 == Σ RequiredBytes\n");
    const GraphSpec graph = MakePipeline();
    // 预算要建在能通过加载期校验的图上，否则算的是“根本不存在的部署”。
    CHECK(keel::deploy::Validate(graph).empty());

    const ResourceBudget budget = keel::Compute(graph);
    CHECK_U64(budget.channels.size(), 3u);
    for (const ResourceBudget::ChannelCost& cost : budget.channels) {
        PrintCost(cost);
    }
    if (budget.channels.size() == 3) {
        // 声明顺序被保留：报错时能按图对号入座。
        CHECK(budget.channels[0].name == "cam");
        CHECK(budget.channels[1].name == "lane");
        CHECK(budget.channels[2].name == "cmd");
        ExpectChannelLayout(budget.channels[0], 8, 1024, keel::dp::WithDebugReaders(2), __LINE__);
        ExpectChannelLayout(budget.channels[1], 16, 256, keel::dp::WithDebugReaders(3), __LINE__);
        ExpectChannelLayout(budget.channels[2], 4, 64, keel::dp::WithDebugReaders(1), __LINE__);
    }

    // 手算：逐条问数据面要字节数再相加 —— 这就是 total_segment_bytes 的定义。
    // 读者数含 2 个调试槽，与建段相同。
    const uint64_t expected_segment =
        static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(8, 1024, keel::dp::WithDebugReaders(2))) +
        static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(16, 256, keel::dp::WithDebugReaders(3))) +
        static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(4, 64, keel::dp::WithDebugReaders(1)));
    CHECK_U64(budget.total_segment_bytes, expected_segment);
    // 这个图里载荷只占 12544 / 51200 ≈ 24.5%，其余全被头、读者页与标记吃掉。
    CHECK_U64(budget.total_payload_bytes, 8u * 1024u + 16u * 256u + 4u * 64u);
    CHECK(budget.total_payload_bytes * 100u < budget.total_segment_bytes * 30u);

    CHECK_U64(budget.processes.size(), 2u);
    if (budget.processes.size() == 2) {
        CHECK(budget.processes[0].process == "ecu");  // 首次出现顺序
        CHECK_NEAR(budget.processes[0].utilization, 0.5, 1e-12);
        CHECK_U64(budget.processes[0].component_count, 2u);
        CHECK(budget.processes[1].process == "soc");
        CHECK_NEAR(budget.processes[1].utilization, 0.3, 1e-12);
        CHECK_U64(budget.processes[1].component_count, 2u);
    }
    std::printf("    总计 %s B（载荷 %s B），ecu=0.5 soc=0.3\n",
                std::to_string(budget.total_segment_bytes).c_str(),
                std::to_string(budget.total_payload_bytes).c_str());
}

// ---------------------------------------------------------------------------
// [2] 读者页占比：16 读者 × 4 KB 远大于 8 槽 × 64 B 载荷
// ---------------------------------------------------------------------------
void TestReaderPageDominates() {
    std::printf("\n[2] 读者页占比：max_subscribers=16、payload=64 B、depth=8\n");
    const GraphSpec graph = MakeGraph({Channel("wide_fanout", 64, 8, Delivery::kQueue, 16)}, {});
    const ResourceBudget budget = keel::Compute(graph);
    CHECK_U64(budget.channels.size(), 1u);
    if (budget.channels.empty()) {
        return;
    }
    const ResourceBudget::ChannelCost& cost = budget.channels[0];
    PrintCost(cost);

    // 段 = 读者页对齐后的标记页 + 载荷页，合计 86016 B。
    CHECK_U64(cost.segment_bytes, 86016u);
    ExpectChannelLayout(cost, 8, 64, keel::dp::WithDebugReaders(16), __LINE__);
    CHECK_U64(cost.payload_bytes, 512u);
    CHECK_U64(cost.reader_bytes, 73728u);

    // 反直觉事实：读者页是载荷的 144 倍，占整段的 93%。
    CHECK(cost.reader_bytes > cost.payload_bytes);
    CHECK_U64(cost.reader_bytes / cost.payload_bytes, 144u);
    CHECK(cost.reader_bytes * 100u > cost.segment_bytes * 85u);

    // 换一条“载荷大、读者少”的通道做对照：此时读者页可以忽略，结论会翻转。
    const ResourceBudget wide =
        keel::Compute(MakeGraph({Channel("big_payload", 8192, 8, Delivery::kQueue, 2)}, {}));
    CHECK_U64(wide.channels.size(), 1u);
    if (!wide.channels.empty()) {
        CHECK(wide.channels[0].reader_bytes < wide.channels[0].payload_bytes);
    }
    std::printf(
        "    读者页/载荷 = 144 倍（含 2 个调试槽）；对照（8 KB 载荷、2 应用读者）读者页仍更小\n");
}

// ---------------------------------------------------------------------------
// [3] CPU 利用率：100 Hz × 5 ms = 0.5，同进程求和；非法时间参数不污染结果
// ---------------------------------------------------------------------------
void TestCpuUtilization() {
    std::printf("\n[3] CPU 利用率：100 Hz × 5 ms = 0.5\n");
    const GraphSpec graph = MakeGraph(
        {}, {Component("fast", "ecu", {}, {}, 10.0, 5000.0),        // 100 Hz × 5 ms = 0.5
             Component("faster", "ecu", {}, {}, 5.0, 1000.0),       // 200 Hz × 1 ms = 0.2
             Component("bad_period", "soc", {}, {}, 0.0, 1000.0),   // 非法：跳过而不是 inf
             Component("bad_wcet", "soc", {}, {}, 10.0, -500.0)});  // 非法：按 0 而不是负数
    const ResourceBudget budget = keel::Compute(graph);
    CHECK_U64(budget.channels.size(), 0u);
    CHECK_U64(budget.processes.size(), 2u);
    if (budget.processes.size() == 2) {
        CHECK_NEAR(budget.processes[0].utilization, 0.7, 1e-12);  // 0.5 + 0.2
        CHECK_U64(budget.processes[0].component_count, 2u);
        // period_ms <= 0 / wcet < 0 由 E_INVALID_TIMING 拒绝；预算不重复校验，
        // 但绝不能产出 inf/NaN/负数。
        CHECK(std::isfinite(budget.processes[1].utilization));
        CHECK(budget.processes[1].utilization == 0.0);
        CHECK_U64(budget.processes[1].component_count, 2u);
    }
    std::printf("    ecu = 0.5 + 0.2 = 0.7；非法时间参数贡献 0（不是 inf/负数）\n");
}

// ---------------------------------------------------------------------------
// [4] Check：内存超限，detail 必须带数字与最大通道名
// ---------------------------------------------------------------------------
void TestMemoryOverLimit() {
    std::printf("\n[4] Check 内存超限\n");
    const ResourceBudget budget = keel::Compute(MakePipeline());
    CHECK_U64(budget.total_segment_bytes, 90112u);          // 32768 + 32768 + 24576
    const uint64_t limit = budget.total_segment_bytes / 2;  // 25600，单条通道都还装得下

    CHECK(keel::Check(budget, budget.total_segment_bytes).empty());  // 恰好等于上限：通过
    const std::vector<BudgetViolation> violations = keel::Check(budget, limit);
    CHECK_U64(violations.size(), 1u);
    if (!violations.empty()) {
        CHECK(violations[0].what == "memory");
        CHECK(Contains(violations[0].detail, std::to_string(budget.total_segment_bytes)));
        CHECK(Contains(violations[0].detail, std::to_string(limit)));
        CHECK(Contains(violations[0].detail, std::to_string(budget.total_segment_bytes - limit)));
        CHECK(Contains(violations[0].detail, "cam"));  // 最大的通道（32768 B）被点名
        std::printf("    %s\n", violations[0].detail.c_str());
    }
}

// ---------------------------------------------------------------------------
// [5] Check：单条通道就装不下时额外点名（what == "channel"）
// ---------------------------------------------------------------------------
void TestChannelOverLimit() {
    std::printf("\n[5] Check 单条通道超限\n");
    const ResourceBudget budget = keel::Compute(MakePipeline());
    const uint64_t limit = 25000u;  // cam/lane 32768 超了，cmd 24576 没超
    const std::vector<BudgetViolation> violations = keel::Check(budget, limit);

    size_t memory_count = 0;
    size_t channel_count = 0;
    std::string names;
    for (const BudgetViolation& violation : violations) {
        if (violation.what == "memory") {
            ++memory_count;
        } else if (violation.what == "channel") {
            ++channel_count;
            names += violation.detail;
            CHECK(Contains(violation.detail, std::to_string(limit)));
            std::printf("    %s\n", violation.detail.c_str());
        }
    }
    CHECK_U64(memory_count, 1u);
    CHECK_U64(channel_count, 2u);
    CHECK(Contains(names, "cam"));
    CHECK(Contains(names, "lane"));
    CHECK(!Contains(names, "cmd"));  // 装得下的通道不该被点名
}

// ---------------------------------------------------------------------------
// [6] Check：CPU 超限，detail 带进程名与数字
// ---------------------------------------------------------------------------
void TestCpuOverLimit() {
    std::printf("\n[6] Check CPU 超限\n");
    const ResourceBudget budget = keel::Compute(MakePipeline());  // ecu 0.5、soc 0.3
    CHECK(keel::Check(budget, 1u << 20, 0.5).empty());            // 恰好等于阈值：通过

    const std::vector<BudgetViolation> violations = keel::Check(budget, 1u << 20, 0.4);
    CHECK_U64(violations.size(), 1u);
    if (!violations.empty()) {
        CHECK(violations[0].what == "cpu");
        CHECK(Contains(violations[0].detail, "ecu"));   // 具体进程名
        CHECK(Contains(violations[0].detail, "0.5"));   // 具体利用率
        CHECK(Contains(violations[0].detail, "40%"));   // 具体阈值
        CHECK(!Contains(violations[0].detail, "soc"));  // 未超限的进程不该出现
        std::printf("    %s\n", violations[0].detail.c_str());
    }

    // 阈值落在 (0, 1] 之外时回落到 90%（与 E_CPU_OVERRUN 同口径）：0.5 < 0.9，通过。
    CHECK(keel::Check(budget, 1u << 20, 0.0).empty());
    CHECK(keel::Check(budget, 1u << 20, 1.5).empty());
}

// ---------------------------------------------------------------------------
// [7] 全部通过：返回空 vector
// ---------------------------------------------------------------------------
void TestAllPass() {
    std::printf("\n[7] 全部通过 -> 空 vector\n");
    const ResourceBudget budget = keel::Compute(MakePipeline());
    CHECK(keel::Check(budget, 1u << 20).empty());
    CHECK(keel::Check(budget, 1u << 20, 0.9).empty());
    CHECK(keel::Check(budget, budget.total_segment_bytes, 0.9).empty());  // 卡着上限也能跑
    CHECK(keel::Check(budget, 0).empty());                                // 0 = 不限制内存
}

// ---------------------------------------------------------------------------
// [8] 空图：零预算、零违规、不崩溃
// ---------------------------------------------------------------------------
void TestEmptyGraph() {
    std::printf("\n[8] 空图\n");
    const GraphSpec empty;
    const ResourceBudget budget = keel::Compute(empty);
    CHECK(budget.channels.empty());
    CHECK(budget.processes.empty());
    CHECK_U64(budget.total_segment_bytes, 0u);
    CHECK_U64(budget.total_payload_bytes, 0u);
    CHECK(keel::Check(budget, 0).empty());
    CHECK(keel::Check(budget, 1).empty());
    CHECK(keel::Check(budget, 1u << 20, 0.1).empty());
}

// ---------------------------------------------------------------------------
// [9] history 取整到 2 的幂：预算必须跟装配器建环的口径一致
// ---------------------------------------------------------------------------
void TestDepthRounding() {
    std::printf("\n[9] history=3 -> 环深 4（2 的幂）\n");
    const ResourceBudget budget =
        keel::Compute(MakeGraph({Channel("odd", 100, 3, Delivery::kQueue, 2)}, {}));
    CHECK_U64(budget.channels.size(), 1u);
    if (budget.channels.empty()) {
        return;
    }
    const uint64_t with_rounding = static_cast<uint64_t>(
        keel::dp::Ring::RequiredBytes(4, 100, keel::dp::WithDebugReaders(2)));
    const uint64_t without_rounding =
        static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(3, 100, 2));
    CHECK_U64(budget.channels[0].segment_bytes, with_rounding);
    CHECK(budget.channels[0].segment_bytes != without_rounding);  // 两种口径确实不同
    CHECK_U64(budget.channels[0].payload_bytes, 4u * 100u);       // 4 个槽，不是 3 个
}

// ---------------------------------------------------------------------------
// [10] 重名通道只计一次：段名就是通道名，同一段只有一份分配
// ---------------------------------------------------------------------------
void TestDuplicateChannel() {
    std::printf("\n[10] 重名通道不重复计费\n");
    const ResourceBudget budget = keel::Compute(MakeGraph(
        {Channel("dup", 64, 8, Delivery::kQueue, 2), Channel("dup", 256, 8, Delivery::kQueue, 4),
         Channel("solo", 64, 8, Delivery::kQueue, 2)},
        {}));
    CHECK_U64(budget.channels.size(), 2u);
    if (budget.channels.size() == 2) {
        CHECK(budget.channels[0].name == "dup");
        CHECK(budget.channels[1].name == "solo");
        // 取首次声明（64 B / 2 读者），不是两次相加。
        CHECK_U64(budget.total_segment_bytes,
                  static_cast<uint64_t>(
                      keel::dp::Ring::RequiredBytes(8, 64, keel::dp::WithDebugReaders(2))) +
                      static_cast<uint64_t>(
                          keel::dp::Ring::RequiredBytes(8, 64, keel::dp::WithDebugReaders(2))));
    }
}

// ---------------------------------------------------------------------------
// [11] 极端 history：饱和成“装不下”，不能回绕成“装得下”
// ---------------------------------------------------------------------------
void TestSaturatedLayout() {
    std::printf("\n[11] 极端 history 饱和\n");
    const GraphSpec graph = MakeGraph(
        {Channel("absurd", 64, std::numeric_limits<size_t>::max(), Delivery::kQueue, 16)}, {});
    const ResourceBudget budget = keel::Compute(graph);
    CHECK_U64(budget.channels.size(), 1u);
    if (budget.channels.empty()) {
        return;
    }
    CHECK_U64(budget.channels[0].segment_bytes, std::numeric_limits<uint64_t>::max());
    const std::vector<BudgetViolation> violations = keel::Check(budget, 1u << 30);
    CHECK(!violations.empty());
    if (!violations.empty()) {
        CHECK(violations[0].what == "memory");
    }
}

}  // namespace

int main() {
    TestPipelineBudget();
    TestReaderPageDominates();
    TestCpuUtilization();
    TestMemoryOverLimit();
    TestChannelOverLimit();
    TestCpuOverLimit();
    TestAllPass();
    TestEmptyGraph();
    TestDepthRounding();
    TestDuplicateChannel();
    TestSaturatedLayout();

    if (g_failures != 0) {
        std::printf("\n[FAIL] %d / %d 项检查失败\n", g_failures, g_checks);
        return 1;
    }
    std::printf("\n全部 %d 项检查通过\n", g_checks);
    return 0;
}
