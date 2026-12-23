// deploy_cores_test.cc —— 执行器（绑核 / 调度策略 / 优先级）从 YAML 到真实绑核。
//
// 这是 `deploy::ExecutorSpec`（include/keel/deployment.h）与
// `keel::BuildSchedulePlan`（include/keel/executor_plan.h）的端到端验收：
//
//   1. 一份含 2 个执行器的 YAML → ParseDeployment → Validate 零诊断 →
//      BuildSchedulePlan → Scheduler **真的绑到核上**（rt_test 的手法：
//      自检 scheduler.stats() 的 core_actual；非 root / cpuset 受限时 [skip]）
//   2. 五类错误的各一例：执行器不存在、核号越界（**只能在 Build 期**）、
//      核冲突、非法 policy、stack_kb 太大
//   3. fifo + 非 root → W_EXECUTOR_FIFO_UNPRIVILEGED **警告而非错误**
//   4. 映射层：pool 轮转绑核、rr/nice/stack_kb **如实映射**进 ScheduleConfig、
//      wcet → budget_ns（原来那三条 "Scheduler 表达不了" 警告已随落地退场，
//      见 docs/66-sched-attrs.md）
//   5. 线程栈核算，以及"栈不进内存池预算"这条决策的反向证明
//   6. 无执行器的图不产生任何 E_EXECUTOR_* / W_EXECUTOR_* 诊断（不与既有测试冲突）
//
// 判据分两类，严格区分：
//   - **实现坏了**（校验漏报、映射出错、决策被改）→ CHECK 失败，退出码 1；
//   - **能力不可用**（非 root 设不了 SCHED_FIFO、容器 cpuset 里绑不上核）→
//     打印 [skip]，不算失败。这与 rt_test / jit_w5 的约定一致。
//
// 退出码 0 表示全部通过。

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "keel/deployment.h"
#include "keel/executor_plan.h"
#include "keel/yaml.h"

namespace {

using keel::SchedulePlan;
using keel::deploy::Diagnostic;
using keel::deploy::ExecutorHost;
using keel::deploy::ExecutorPlan;
using keel::deploy::ExecutorSpec;
using keel::deploy::GraphSpec;
using keel::deploy::ScheduleBinding;
using keel::deploy::SchedulePolicy;

int g_checks = 0;
int g_failures = 0;
int g_skips = 0;

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("[FAIL] %s:%d %s\n", __FILE__, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        const long long value_a = static_cast<long long>(a);                                   \
        const long long value_b = static_cast<long long>(b);                                   \
        ++g_checks;                                                                            \
        if (value_a != value_b) {                                                              \
            ++g_failures;                                                                      \
            std::printf("[FAIL] %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        value_a, value_b);                                                     \
        }                                                                                      \
    } while (0)

void Skip(const std::string& why) {
    ++g_skips;
    std::printf("       [skip] %s\n", why.c_str());
}

// ---------------------------------------------------------------- 小工具

std::string JoinLines(const std::vector<std::string>& lines) {
    std::string text;
    for (const std::string& line : lines) {
        text += line;
        text += '\n';
    }
    return text;
}

const Diagnostic* FindDiagnostic(const std::vector<Diagnostic>& diagnostics,
                                 const std::string& code) {
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code) {
            return &diagnostic;
        }
    }
    return nullptr;
}

bool HasDiagnostic(const std::vector<Diagnostic>& diagnostics, const std::string& code) {
    return FindDiagnostic(diagnostics, code) != nullptr;
}

/// 按 message 子串找第一条解析错误（yaml::ParseError 没有 code，只能按文案找）。
const keel::yaml::ParseError* FindParseError(const std::vector<keel::yaml::ParseError>& errors,
                                             const std::string& needle) {
    for (const keel::yaml::ParseError& error : errors) {
        if (error.message.find(needle) != std::string::npos) {
            return &error;
        }
    }
    return nullptr;
}

/// 断言某条诊断存在，且（可选）message 含 needle。
bool ExpectDiagnostic(const std::vector<Diagnostic>& diagnostics, const std::string& code,
                      const std::string& needle, int line) {
    ++g_checks;
    const Diagnostic* found = FindDiagnostic(diagnostics, code);
    if (found == nullptr) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 缺少诊断 %s；实际诊断：\n%s", __FILE__, line, code.c_str(),
                    keel::deploy::Format(diagnostics).c_str());
        return false;
    }
    if (!needle.empty() && found->message.find(needle) == std::string::npos) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 诊断 %s 的文案里没有 \"%s\"：%s\n", __FILE__, line, code.c_str(),
                    needle.c_str(), found->message.c_str());
        return false;
    }
    return true;
}

#define EXPECT_DIAGNOSTICS(diagnostics, code, needle) \
    ExpectDiagnostic((diagnostics), (code), (needle), __LINE__)

/// 断言没有 error 级诊断（警告可以有）。
bool ExpectNoError(const std::vector<Diagnostic>& diagnostics, int line) {
    ++g_checks;
    if (keel::deploy::HasError(diagnostics)) {
        ++g_failures;
        std::printf("[FAIL] %s:%d 期望没有 error 级诊断，实际：\n%s", __FILE__, line,
                    keel::deploy::Format(diagnostics).c_str());
        return false;
    }
    return true;
}

#define EXPECT_NO_ERROR(diagnostics) ExpectNoError((diagnostics), __LINE__)

/// 一条最小图：1 个通道 + 1 个组件，不绑核。执行器相关用例都在它上面加字段。
GraphSpec MinimalGraph() {
    GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = "points";
    channel.payload_bytes = 320;
    channel.delivery = keel::deploy::Delivery::kLatest;
    graph.channels.push_back(channel);

    keel::deploy::ComponentSpec component;
    component.name = "detector";
    component.process = "perception";
    component.period_ms = 20.0;
    component.wcet_us = 1000.0;
    component.outputs.push_back("points");
    graph.components.push_back(component);
    return graph;
}

ExecutorSpec MakeExecutor(const std::string& name, const std::string& type,
                          const std::vector<int>& cores, const std::string& policy = "other",
                          int priority = 0) {
    ExecutorSpec executor;
    executor.name = name;
    executor.type = type;
    executor.cores = cores;
    executor.policy = policy;
    executor.priority = priority;
    return executor;
}

/// 只在 Step() 里数步数的空组件：本测试关心的是线程落在哪个核上，不是业务。
class CountingComponent : public keel::Component {
public:
    bool Step() override {
        ++steps;
        return true;
    }
    uint64_t steps = 0;
};

// ---------------------------------------------------------------- 1. 端到端绑核

void TestEndToEndPinning() {
    std::printf("[1] 2 个执行器的 YAML -> Validate -> ScheduleConfig -> 真实绑核\n");

    const unsigned hw = std::thread::hardware_concurrency();
    std::printf("       hardware_concurrency=%u\n", hw);
    if (hw < 2) {
        Skip("逻辑核少于 2 个，无法构造两套不同的绑核");
        return;
    }
    // 取首尾两颗核：任何 cpuset 只要有两颗核，至少有一颗能绑上。
    const int core_rt = static_cast<int>(hw) - 1;
    const int core_io = 0;

    const std::string yaml = JoinLines({
        "version: 1",
        "channels:",
        "  - name: points",
        "    payload_bytes: 320",
        "    delivery: latest",
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    wcet_us: 400",
        "    outputs: [points]",
        "    executor: rt",
        "  - name: tracker",
        "    process: perception",
        "    period_ms: 10",
        "    wcet_us: 200",
        "    inputs: [points]",
        "    executor: io",
        "executors:",
        "  - name: rt",
        "    type: isolated",
        "    cores: [" + std::to_string(core_rt) + "]",
        "    policy: fifo",
        "    priority: 80",
        "    stack_kb: 256",
        "  - name: io",
        "    type: thread",
        "    cores: [" + std::to_string(core_io) + "]",
        "    policy: other",
    });

    keel::yaml::DeploymentResult parsed = keel::yaml::ParseDeployment(yaml);
    ++g_checks;
    if (!parsed.ok) {
        ++g_failures;
        std::printf("[FAIL] YAML 解析失败：\n%s", keel::yaml::Format(parsed.errors).c_str());
        return;
    }
    const GraphSpec& graph = parsed.deployment.graph;
    CHECK(graph.executors.size() == 2);
    CHECK(graph.component_executor.size() == 2);
    CHECK(graph.component_executor.at("detector") == "rt");
    CHECK(graph.component_executor.at("tracker") == "io");
    if (graph.executors.size() == 2) {
        CHECK(graph.executors[0].name == "rt");
        CHECK(graph.executors[0].type == "isolated");
        CHECK(graph.executors[0].cores.size() == 1);
        CHECK(graph.executors[0].cores[0] == core_rt);
        CHECK(graph.executors[0].policy == "fifo");
        CHECK(graph.executors[0].priority == 80);
        CHECK(graph.executors[0].stack_kb == 256);
        CHECK(graph.executors[1].nice == 0);
    }

    // 这份图必须**零诊断**通过：通道有发布者也有订阅者，利用率 0.05，
    // 没有 LET、没有服务、没有内存池声明。多一条诊断都说明新校验误报了。
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(diagnostics.empty());
    if (!diagnostics.empty()) {
        std::printf("       Validate 实际诊断：\n%s", keel::deploy::Format(diagnostics).c_str());
    }

    // ---- 映射成 ScheduleConfig -------------------------------------------------
    const SchedulePlan plan = keel::BuildSchedulePlan(graph, keel::QueryExecutorHost());
    EXPECT_NO_ERROR(plan.diagnostics);
    CHECK(plan.configs.size() == graph.components.size());
    CHECK(plan.bindings.size() == graph.components.size());
    if (plan.configs.size() != 2) {
        return;
    }
    std::printf("       detector -> core=%d rate=%.1f prio=%d budget_ns=%llu\n",
                plan.configs[0].core, plan.configs[0].rate_hz, plan.configs[0].priority,
                static_cast<unsigned long long>(plan.configs[0].budget_ns));
    std::printf("       tracker  -> core=%d rate=%.1f prio=%d budget_ns=%llu\n",
                plan.configs[1].core, plan.configs[1].rate_hz, plan.configs[1].priority,
                static_cast<unsigned long long>(plan.configs[1].budget_ns));

    CHECK(plan.configs[0].name == "detector");
    CHECK(plan.configs[0].core == core_rt);
    CHECK(plan.configs[0].rate_hz == 50.0);      // 1000 / period_ms=20
    CHECK(plan.configs[0].priority == 80);       // fifo 如实映射
    CHECK(plan.configs[0].budget_ns == 400000);  // wcet_us 400 -> 400 µs
    CHECK(plan.configs[1].name == "tracker");
    CHECK(plan.configs[1].core == core_io);
    CHECK(plan.configs[1].rate_hz == 100.0);  // 1000 / period_ms=10
    CHECK(plan.configs[1].priority == 0);     // policy=other -> 不提升优先级

    // stack_kb 现在真的落进 ScheduleConfig（Scheduler 在 pthread_create 之前写
    // pthread_attr_setstacksize）；映射层不再有"表达不了"的警告。
    CHECK(plan.configs[0].stack_kb == 256);
    CHECK(!HasDiagnostic(plan.diagnostics, "W_EXECUTOR_UNSUPPORTED"));

    // ---- 真的跑起来，看线程落在哪个核上 ---------------------------------------
    keel::Scheduler scheduler(plan.configs);
    for (size_t i = 0; i < plan.configs.size(); ++i) {
        scheduler.SetComponent(i, std::make_unique<CountingComponent>());
    }
    ++g_checks;
    if (!scheduler.Start()) {
        ++g_failures;
        std::printf("[FAIL] Scheduler::Start 失败\n");
        return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
    scheduler.Stop();

    size_t pinned = 0;
    for (size_t i = 0; i < stats.size(); ++i) {
        const int expected = plan.configs[i].core;
        std::printf(
            "       %-9s steps=%llu core_actual=%d (期望 %d) priority_applied=%d errno=%d\n",
            stats[i].name.c_str(), static_cast<unsigned long long>(stats[i].steps),
            stats[i].core_actual, expected, static_cast<int>(stats[i].priority_applied),
            stats[i].priority_error);
        CHECK(stats[i].steps > 0);  // 线程真的跑起来了
        if (stats[i].core_actual == expected) {
            ++pinned;
        } else {
            // 绑核失败在容器 / cpuset 受限时是常态，不是实现坏了（见 rt.h 文件头）。
            Skip("核 " + std::to_string(expected) + " 未绑上（cpuset 受限？），跳过绑核断言");
            CHECK_EQ(stats[i].core_actual, -1);  // 失败必须是"没绑上"，不能是绑到别的核
        }
    }
    std::printf("       pinned %zu/%zu\n", pinned, stats.size());

    // 非 root 下 fifo 必然 EPERM：要么生效，要么有 errno 说明原因，不许静默。
    if (!stats.empty()) {
        CHECK(stats[0].priority_applied || stats[0].priority_error != 0 ||
              keel::QueryExecutorHost().privileged);
    }
}

// ---------------------------------------------------------------- 2. 五类错误

void TestUnknownExecutor() {
    std::printf("[2.1] 错误：component_executor 引用了不存在的执行器\n");
    GraphSpec graph = MinimalGraph();
    graph.executors.push_back(MakeExecutor("rt", "thread", {0}));
    graph.component_executor["detector"] = "rtx";  // 拼错一个字母

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    CHECK(keel::deploy::HasError(diagnostics));
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_UNKNOWN", "rtx");
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_UNKNOWN", "rt");  // 消息里给可用执行器
    // 指错执行器不该顺手把被引用的那个执行器报成"没人用"——rt 确实没人用了，
    // 所以这里反过来验证 W_EXECUTOR_UNUSED 会出现（它是警告，不是错误）。
    EXPECT_DIAGNOSTICS(diagnostics, "W_EXECUTOR_UNUSED", "rt");

    // 引用了不存在的组件同样要拒绝。
    GraphSpec bad_component = MinimalGraph();
    bad_component.executors.push_back(MakeExecutor("rt", "thread", {0}));
    bad_component.component_executor["detectro"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(bad_component), "E_EXECUTOR_UNKNOWN_COMPONENT",
                       "detectro");
}

void TestCoreOutOfRangeIsBuildOnly() {
    std::printf("[2.2] 错误：核号越界——只能在 Build 期查（分层证明）\n");
    GraphSpec graph = MinimalGraph();
    graph.executors.push_back(MakeExecutor("rt", "thread", {99}));
    graph.component_executor["detector"] = "rt";

    // 层 1：静态校验**必须放过**它。核号 99 在 128 核机器上完全合法，
    // Validate 不知道这张图将来跑在哪台机器上。
    const std::vector<Diagnostic> static_diagnostics = keel::deploy::Validate(graph);
    EXPECT_NO_ERROR(static_diagnostics);
    CHECK(!HasDiagnostic(static_diagnostics, "E_EXECUTOR_CORE_OUT_OF_RANGE"));

    // 层 2：给出宿主核数后必须拒绝。
    ExecutorHost host;
    host.core_count = 4;
    host.privileged = true;
    const ExecutorPlan plan = keel::deploy::BuildExecutorPlan(graph, host);
    EXPECT_DIAGNOSTICS(plan.diagnostics, "E_EXECUTOR_CORE_OUT_OF_RANGE", "99");
    EXPECT_DIAGNOSTICS(plan.diagnostics, "E_EXECUTOR_CORE_OUT_OF_RANGE", "4");

    // core_count == 0 表示"核数未知"：跳过上界校验，而不是把所有核都判成越界。
    ExecutorHost unknown;
    unknown.core_count = 0;
    unknown.privileged = true;
    const ExecutorPlan unknown_plan = keel::deploy::BuildExecutorPlan(graph, unknown);
    EXPECT_NO_ERROR(unknown_plan.diagnostics);

    // 静态上界（>= 4096）反过来属于层 1：那种核号在任何真实机器上都不存在。
    GraphSpec absurd = MinimalGraph();
    absurd.executors.push_back(MakeExecutor("rt", "thread", {5000}));
    absurd.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(absurd), "E_EXECUTOR_CORE_INVALID", "5000");
}

void TestCoreConflict() {
    std::printf("[2.3] 错误：同一个核被两个 isolated 执行器绑定\n");
    GraphSpec graph = MinimalGraph();
    graph.executors.push_back(MakeExecutor("rt_a", "isolated", {3}));
    graph.executors.push_back(MakeExecutor("rt_b", "isolated", {3}));
    graph.component_executor["detector"] = "rt_a";

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_CORE_CONFLICT", "isolated");
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_CORE_CONFLICT", "rt_a");
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_CORE_CONFLICT", "rt_b");

    // isolated 与普通 thread 抢同一颗核也算冲突（隔离性不成立）。
    GraphSpec mixed = MinimalGraph();
    mixed.executors.push_back(MakeExecutor("rt", "isolated", {2}));
    mixed.executors.push_back(MakeExecutor("io", "thread", {2}));
    mixed.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(mixed), "E_EXECUTOR_CORE_CONFLICT", "核 2");

    // 两个 thread 共用一颗核是**合法**的：内核会分时，这不是部署错误。
    GraphSpec shared = MinimalGraph();
    shared.executors.push_back(MakeExecutor("io_a", "thread", {1}));
    shared.executors.push_back(MakeExecutor("io_b", "thread", {1}));
    shared.component_executor["detector"] = "io_a";
    EXPECT_NO_ERROR(keel::deploy::Validate(shared));

    // 同一个执行器里重复列同一个核：轮转绑核的命中顺序会依赖列表长度。
    GraphSpec duplicate = MinimalGraph();
    duplicate.executors.push_back(MakeExecutor("pool", "pool", {2, 2, 3}));
    duplicate.component_executor["detector"] = "pool";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(duplicate), "E_EXECUTOR_CORE_DUPLICATE", "2");
}

void TestInvalidPolicy() {
    std::printf("[2.4] 错误：非法 policy\n");
    GraphSpec graph = MinimalGraph();
    ExecutorSpec executor = MakeExecutor("rt", "isolated", {1}, "SCHED_FIFO", 80);
    graph.executors.push_back(executor);
    graph.component_executor["detector"] = "rt";

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_POLICY", "SCHED_FIFO");
    // policy 非法时不再连带报 priority 不相容：那是同一个根因的两种说法。
    CHECK(!HasDiagnostic(diagnostics, "E_EXECUTOR_PRIORITY"));

    // YAML 层也要在**解析期**报错，并且指着 policy 这个词的行列号。
    const keel::yaml::DeploymentResult parsed = keel::yaml::ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    policy: SCHED_FIFO",
    }));
    ++g_checks;
    if (parsed.ok) {
        ++g_failures;
        std::printf("[FAIL] 非法 policy 竟然解析成功了\n");
        return;
    }
    const keel::yaml::ParseError* error = FindParseError(parsed.errors, "policy");
    CHECK(error != nullptr);
    if (error != nullptr) {
        CHECK(error->line == 3);
        CHECK(error->message.find("other") != std::string::npos);
    }
}

void TestStackTooLarge() {
    std::printf("[2.5] 错误：stack_kb 太大\n");
    GraphSpec graph = MinimalGraph();
    ExecutorSpec executor = MakeExecutor("rt", "thread", {1});
    executor.stack_kb = 2 * 1024 * 1024;  // 2 GiB / 线程
    graph.executors.push_back(executor);
    graph.component_executor["detector"] = "rt";

    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_STACK", "2097152");
    EXPECT_DIAGNOSTICS(diagnostics, "E_EXECUTOR_STACK", "1048576");  // 上界写进消息

    // 下界同样拒绝：小于 PTHREAD_STACK_MIN 的栈 pthread_create 直接失败。
    GraphSpec tiny = MinimalGraph();
    ExecutorSpec pinned = MakeExecutor("rt", "thread", {1});
    pinned.stack_kb = 4;
    tiny.executors.push_back(pinned);
    tiny.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(tiny), "E_EXECUTOR_STACK", "4");

    // 0 = 用平台默认栈，合法。
    GraphSpec default_stack = MinimalGraph();
    default_stack.executors.push_back(MakeExecutor("rt", "thread", {1}));
    default_stack.component_executor["detector"] = "rt";
    EXPECT_NO_ERROR(keel::deploy::Validate(default_stack));
}

// ---------------------------------------------------------------- 3. fifo 非 root

void TestFifoUnprivileged() {
    std::printf("[3] fifo + 非特权进程 -> 警告而非错误\n");
    GraphSpec graph = MinimalGraph();
    graph.executors.push_back(MakeExecutor("rt", "isolated", {1}, "fifo", 80));
    graph.component_executor["detector"] = "rt";

    // 静态校验对 fifo 本身没意见（策略合法、优先级落在 1..99）。
    const std::vector<Diagnostic> static_diagnostics = keel::deploy::Validate(graph);
    EXPECT_NO_ERROR(static_diagnostics);
    CHECK(!HasDiagnostic(static_diagnostics, "W_EXECUTOR_FIFO_UNPRIVILEGED"));

    // Build 期：无特权 -> 恰好一条警告，且**没有** error。
    ExecutorHost unprivileged;
    unprivileged.core_count = 8;
    unprivileged.privileged = false;
    const ExecutorPlan plan = keel::deploy::BuildExecutorPlan(graph, unprivileged);
    EXPECT_NO_ERROR(plan.diagnostics);
    EXPECT_DIAGNOSTICS(plan.diagnostics, "W_EXECUTOR_FIFO_UNPRIVILEGED", "CAP_SYS_NICE");
    // 警告不是错误：绑定照旧产出，core 仍然是 1（绑核不受权限影响）。
    CHECK(plan.bindings.size() == 1);
    CHECK(plan.bindings[0].core == 1);
    CHECK(plan.bindings[0].policy == SchedulePolicy::kFifo);
    CHECK(plan.bindings[0].priority == 80);

    // 有特权 -> 不报这条警告。
    ExecutorHost privileged;
    privileged.core_count = 8;
    privileged.privileged = true;
    const ExecutorPlan privileged_plan = keel::deploy::BuildExecutorPlan(graph, privileged);
    CHECK(!HasDiagnostic(privileged_plan.diagnostics, "W_EXECUTOR_FIFO_UNPRIVILEGED"));

    // 真机：当前进程是不是 root 决定这条警告该不该出现。两种结果都对，
    // 只要和 QueryExecutorHost().privileged 一致。
    const ExecutorHost real_host = keel::QueryExecutorHost();
    std::printf("       QueryExecutorHost: core_count=%zu privileged=%d\n", real_host.core_count,
                static_cast<int>(real_host.privileged));
    const ExecutorPlan real_plan = keel::deploy::BuildExecutorPlan(graph, real_host);
    const bool warn = HasDiagnostic(real_plan.diagnostics, "W_EXECUTOR_FIFO_UNPRIVILEGED");
    CHECK_EQ(warn, !real_host.privileged);
    if (!real_host.privileged) {
        Skip("当前进程非 root：fifo 的 EPERM 降级是设计行为（见 pal/rt.h 文件头）");
    }
}

// ---------------------------------------------------------------- 4. 映射细节

void TestMappingDetails() {
    std::printf("[4] 映射细节：pool 轮转 / rr / nice / wcet\n");
    GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = "points";
    channel.payload_bytes = 64;
    channel.delivery = keel::deploy::Delivery::kLatest;
    graph.channels.push_back(channel);

    // 4 个组件挤在一个 4 核 pool 上：应该轮转绑到 0、1、2、3。
    for (int i = 0; i < 4; ++i) {
        keel::deploy::ComponentSpec component;
        component.name = "c" + std::to_string(i);
        component.process = "p";
        component.period_ms = 10.0;
        component.wcet_us = 100.0 * static_cast<double>(i + 1);
        graph.components.push_back(component);
        graph.component_executor[component.name] = "pool";
    }
    graph.executors.push_back(MakeExecutor("pool", "pool", {0, 1, 2, 3}));
    EXPECT_NO_ERROR(keel::deploy::Validate(graph));

    ExecutorHost host;
    host.core_count = 8;
    host.privileged = true;
    const SchedulePlan plan = keel::BuildSchedulePlan(graph, host);
    EXPECT_NO_ERROR(plan.diagnostics);
    CHECK(plan.bindings.size() == 4);
    if (plan.bindings.size() == 4) {
        for (size_t i = 0; i < plan.bindings.size(); ++i) {
            CHECK(plan.bindings[i].core == static_cast<int>(i));
            // wcet_us × 1000 → budget_ns；映射层不许把这条关系改掉。
            CHECK(plan.configs[i].budget_ns ==
                  static_cast<uint64_t>(100.0 * static_cast<double>(i + 1) * 1000.0));
        }
    }

    // 空 cores = 不绑核。core 必须是 -1（不是 0）：0 是"绑到 0 号核"。
    GraphSpec unpinned = MinimalGraph();
    unpinned.executors.push_back(MakeExecutor("plain", "thread", {}));
    unpinned.component_executor["detector"] = "plain";
    EXPECT_NO_ERROR(keel::deploy::Validate(unpinned));
    const SchedulePlan unpinned_plan = keel::BuildSchedulePlan(unpinned, host);
    CHECK(unpinned_plan.configs.size() == 1);
    if (!unpinned_plan.configs.empty()) {
        CHECK(unpinned_plan.configs[0].core == -1);
    }

    // policy=rr：如实映射成 SchedPolicy::kRr（不再被压成 FIFO），priority 保留。
    GraphSpec rr = MinimalGraph();
    rr.executors.push_back(MakeExecutor("rr_exec", "thread", {2}, "rr", 50));
    rr.component_executor["detector"] = "rr_exec";
    const SchedulePlan rr_plan = keel::BuildSchedulePlan(rr, host);
    CHECK(!HasDiagnostic(rr_plan.diagnostics, "W_EXECUTOR_UNSUPPORTED"));
    CHECK(rr_plan.configs.size() == 1);
    if (!rr_plan.configs.empty()) {
        CHECK(rr_plan.configs[0].policy == keel::SchedPolicy::kRr);
        CHECK(rr_plan.configs[0].priority == 50);
    }

    // nice：如实映射（0 表示不改；只有 SCHED_OTHER 有效）。
    GraphSpec nice = MinimalGraph();
    ExecutorSpec nice_exec = MakeExecutor("nice_exec", "thread", {2});
    nice_exec.nice = -10;
    nice.executors.push_back(nice_exec);
    nice.component_executor["detector"] = "nice_exec";
    const SchedulePlan nice_plan = keel::BuildSchedulePlan(nice, host);
    CHECK(!HasDiagnostic(nice_plan.diagnostics, "W_EXECUTOR_UNSUPPORTED"));
    CHECK(nice_plan.configs.size() == 1);
    if (!nice_plan.configs.empty()) {
        CHECK(nice_plan.configs[0].policy == keel::SchedPolicy::kOther);
        CHECK(nice_plan.configs[0].nice == -10);
    }

    // fifo + nice 是矛盾配置：静态校验就拒绝（实时类根本不看 nice）。
    GraphSpec conflict = MinimalGraph();
    ExecutorSpec conflict_exec = MakeExecutor("rt_nice", "thread", {2}, "fifo", 50);
    conflict_exec.nice = -10;
    conflict.executors.push_back(conflict_exec);
    conflict.component_executor["detector"] = "rt_nice";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(conflict), "E_EXECUTOR_NICE_CONFLICT", "nice");

    // 没被任何组件引用的执行器：不重复报三条"字段不生效"，只报 W_EXECUTOR_UNUSED。
    GraphSpec unused = MinimalGraph();
    ExecutorSpec unused_exec = MakeExecutor("idle", "thread", {2}, "rr", 10);
    unused_exec.nice = 5;
    unused_exec.stack_kb = 128;
    unused.executors.push_back(unused_exec);
    const std::vector<Diagnostic> unused_static = keel::deploy::Validate(unused);
    EXPECT_DIAGNOSTICS(unused_static, "W_EXECUTOR_UNUSED", "idle");
    const SchedulePlan unused_plan = keel::BuildSchedulePlan(unused, host);
    CHECK(!HasDiagnostic(unused_plan.diagnostics, "W_EXECUTOR_UNSUPPORTED"));

    // 内核号边界：priority 与 policy 的相容性。
    GraphSpec fifo_no_priority = MinimalGraph();
    fifo_no_priority.executors.push_back(MakeExecutor("rt", "thread", {1}, "fifo", 0));
    fifo_no_priority.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(fifo_no_priority), "E_EXECUTOR_PRIORITY", "fifo");

    GraphSpec other_with_priority = MinimalGraph();
    other_with_priority.executors.push_back(MakeExecutor("io", "thread", {1}, "other", 50));
    other_with_priority.component_executor["detector"] = "io";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(other_with_priority), "E_EXECUTOR_PRIORITY", "0");
}

// ---------------------------------------------------------------- 5. 预算决策

void TestStackBudgetDecision() {
    std::printf("[5] 线程栈核算，以及「栈不进内存池预算」的反向证明\n");
    GraphSpec graph = MinimalGraph();
    graph.component_executor["detector"] = "rt";
    for (int i = 0; i < 3; ++i) {
        keel::deploy::ComponentSpec component;
        component.name = "c" + std::to_string(i);
        component.process = "perception";
        component.period_ms = 10.0;
        graph.components.push_back(component);
        graph.component_executor[component.name] = "rt";
    }
    ExecutorSpec executor = MakeExecutor("rt", "thread", {1});
    executor.stack_kb = 256;
    graph.executors.push_back(executor);

    const std::map<std::string, size_t> counts = keel::deploy::ExecutorThreadCounts(graph);
    CHECK(counts.size() == 1);
    CHECK(counts.count("rt") == 1 && counts.at("rt") == 4);  // detector + 3
    // 256 KiB × 4 条线程 = 1 MiB，换成字节再乘 1024。
    CHECK(keel::deploy::ExecutorStackBytes(graph) == 256 * 4 * 1024);

    // stack_kb == 0 表示"用平台默认"，核算时按 8 MiB 算，而不是当 0 白送。
    GraphSpec default_stack = MinimalGraph();
    default_stack.executors.push_back(MakeExecutor("rt", "thread", {1}));
    default_stack.component_executor["detector"] = "rt";
    CHECK(keel::deploy::ExecutorStackBytes(default_stack) == 8192 * 1024);
    // 显式给默认值时结果一致（默认参数不能改变语义）。
    CHECK(keel::deploy::ExecutorStackBytes(default_stack, 8192) ==
          keel::deploy::ExecutorStackBytes(default_stack));

    // 决策：`stack_kb × 线程数` **不进** process_pool_bytes 的段预算。
    // 反向证明：声明一个刚好等于段字节数的池，即便栈总量是几十 MiB 也不该报
    // E_POOL_TOO_SMALL —— 池是按 /dev/shm 段算的，线程栈是进程私有地址空间。
    GraphSpec sized;
    keel::deploy::ChannelSpec channel;
    channel.name = "points";
    channel.payload_bytes = 320;
    channel.delivery = keel::deploy::Delivery::kLatest;
    sized.channels.push_back(channel);
    keel::deploy::ComponentSpec component;
    component.name = "detector";
    component.process = "perception";
    component.period_ms = 20.0;
    component.outputs.push_back("points");
    sized.components.push_back(component);
    ExecutorSpec big_stack = MakeExecutor("rt", "thread", {1});
    big_stack.stack_kb = 64 * 1024;  // 64 MiB × 1 线程
    sized.executors.push_back(big_stack);
    sized.component_executor["detector"] = "rt";
    sized.process_pool_bytes["perception"] = keel::deploy::detail::PoolSegmentBytes(
        channel.history, channel.payload_bytes, keel::deploy::EffectiveReaders(channel));
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(sized);
    CHECK(!HasDiagnostic(diagnostics, "E_POOL_TOO_SMALL"));
    // 但栈确实算得出来：64 MiB。
    CHECK(keel::deploy::ExecutorStackBytes(sized) == 64 * 1024 * 1024);
}

// ---------------------------------------------------------------- 6. 不冲突

void TestNoExecutorNoDiagnostics() {
    std::printf("[6] 没有执行器的图：不产生任何执行器诊断\n");
    const GraphSpec graph = MinimalGraph();
    CHECK(graph.executors.empty());
    CHECK(graph.component_executor.empty());
    // MinimalGraph 有一条没人订阅的通道（W_CHANNEL_UNCONSUMED），所以只断言
    // "没有 error"，并逐条确认没有任何执行器相关诊断。
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    EXPECT_NO_ERROR(diagnostics);
    CHECK(!HasDiagnostic(diagnostics, "W_EXECUTOR_UNUSED"));
    for (const Diagnostic& diagnostic : diagnostics) {
        CHECK(diagnostic.code.compare(0, 11, "E_EXECUTOR_") != 0 &&
              diagnostic.code.compare(0, 11, "W_EXECUTOR_") != 0);
    }
    CHECK(keel::deploy::ExecutorStackBytes(graph) == 0);
    CHECK(keel::deploy::ExecutorThreadCounts(graph).empty());

    // 没有执行器但声明了 component_executor：仍然是悬空引用，必须拒绝。
    GraphSpec dangling = MinimalGraph();
    dangling.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(dangling), "E_EXECUTOR_UNKNOWN", "（无）");

    // 空执行器名单独报一个码，别让诊断里出现空引号。
    GraphSpec unnamed = MinimalGraph();
    unnamed.executors.push_back(MakeExecutor("", "thread", {1}));
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(unnamed), "E_EXECUTOR_NAME", "");
}

// ---------------------------------------------------------------- 7. YAML 语法

void TestYamlSyntax() {
    std::printf("[7] YAML 语法：executors / component_executor / 重复声明\n");

    // 两种写法等价：components[].executor 与顶层 component_executor。
    const keel::yaml::DeploymentResult block = keel::yaml::ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    type: isolated",
        "    cores: [3]",
        "    policy: fifo",
        "    priority: 90",
        "    stack_kb: 512",
        "    nice: -5",
        "component_executor:",
        "  detector: rt",
    }));
    ++g_checks;
    if (!block.ok) {
        ++g_failures;
        std::printf("[FAIL] 合法 executors 块解析失败：\n%s",
                    keel::yaml::Format(block.errors).c_str());
        return;
    }
    const GraphSpec& graph = block.deployment.graph;
    CHECK(graph.executors.size() == 1);
    if (graph.executors.size() == 1) {
        const ExecutorSpec& executor = graph.executors[0];
        CHECK(executor.name == "rt");
        CHECK(executor.type == "isolated");
        CHECK(executor.cores.size() == 1 && executor.cores[0] == 3);
        CHECK(executor.policy == "fifo");
        CHECK(executor.priority == 90);
        CHECK(executor.stack_kb == 512);
        CHECK(executor.nice == -5);
    }
    CHECK(graph.component_executor.size() == 1);
    CHECK(graph.component_executor.count("detector") == 1);

    // 默认值：只写 name 的执行器 = thread / 不绑核 / other / priority 0 / 默认栈。
    const keel::yaml::DeploymentResult minimal =
        keel::yaml::ParseDeployment(JoinLines({"executors:", "  - name: plain"}));
    CHECK(minimal.ok);
    if (minimal.ok && minimal.deployment.graph.executors.size() == 1) {
        const ExecutorSpec& executor = minimal.deployment.graph.executors[0];
        CHECK(executor.type == "thread");
        CHECK(executor.cores.empty());
        CHECK(executor.policy == "other");
        CHECK(executor.priority == 0);
        CHECK(executor.stack_kb == 0);
        CHECK(executor.nice == 0);
    }

    // 缺少 name / 未知键 / 类型错误都要带行号报出来。
    const keel::yaml::DeploymentResult missing_name =
        keel::yaml::ParseDeployment(JoinLines({"executors:", "  - type: thread"}));
    CHECK(!missing_name.ok);
    CHECK(FindParseError(missing_name.errors, "缺少必填键 \"name\"") != nullptr);

    const keel::yaml::DeploymentResult unknown_key = keel::yaml::ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    affinity: 2",
    }));
    CHECK(!unknown_key.ok);
    CHECK(FindParseError(unknown_key.errors, "未知的键 \"affinity\"") != nullptr);
    CHECK(FindParseError(unknown_key.errors, "stack_kb") != nullptr);

    const keel::yaml::DeploymentResult bad_type = keel::yaml::ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    type: dedicated",
    }));
    CHECK(!bad_type.ok);
    CHECK(FindParseError(bad_type.errors, "dedicated") != nullptr);

    // cores 的静态范围（与 Validate 的 kMaxCoreIndex 同一口径）。
    const keel::yaml::DeploymentResult absurd_core = keel::yaml::ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    cores: [5000]",
    }));
    CHECK(!absurd_core.ok);
    CHECK(FindParseError(absurd_core.errors, "4096") != nullptr);

    // 两处写法同时写同一个组件：拒绝，而不是"后者覆盖"。
    const keel::yaml::DeploymentResult conflict = keel::yaml::ParseDeployment(JoinLines({
        "components:",
        "  - name: detector",
        "    process: p",
        "    period_ms: 10",
        "    executor: rt",
        "executors:",
        "  - name: rt",
        "  - name: io",
        "component_executor:",
        "  detector: io",
    }));
    CHECK(!conflict.ok);
    CHECK(FindParseError(conflict.errors, "执行器被声明了两次") != nullptr);

    // executors 不是列表 / component_executor 不是映射：形状错误也要有指引。
    const keel::yaml::DeploymentResult bad_shape =
        keel::yaml::ParseDeployment(JoinLines({"executors: 5"}));
    CHECK(!bad_shape.ok);
    CHECK(FindParseError(bad_shape.errors, "期望列表") != nullptr);
}

// ---------------------------------------------------------------- 8. 校验全表

void TestExecutorValidationTable() {
    std::printf("[8] 执行器校验全表（结构类错误的逐个覆盖）\n");

    // 重名。
    GraphSpec duplicate = MinimalGraph();
    duplicate.executors.push_back(MakeExecutor("rt", "thread", {0}));
    duplicate.executors.push_back(MakeExecutor("rt", "thread", {1}));
    duplicate.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(duplicate), "E_EXECUTOR_DUPLICATE", "rt");

    // 非法 type。
    GraphSpec bad_type = MinimalGraph();
    bad_type.executors.push_back(MakeExecutor("rt", "dedicated", {0}));
    bad_type.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(bad_type), "E_EXECUTOR_TYPE", "dedicated");

    // isolated 必须恰好一颗核。
    GraphSpec isolated_many = MinimalGraph();
    isolated_many.executors.push_back(MakeExecutor("rt", "isolated", {1, 2}));
    isolated_many.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(isolated_many), "E_EXECUTOR_CORES", "isolated");

    GraphSpec isolated_none = MinimalGraph();
    isolated_none.executors.push_back(MakeExecutor("rt", "isolated", {}));
    isolated_none.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(isolated_none), "E_EXECUTOR_CORES", "isolated");

    // thread 最多一颗核。
    GraphSpec thread_many = MinimalGraph();
    thread_many.executors.push_back(MakeExecutor("rt", "thread", {1, 2}));
    thread_many.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(thread_many), "E_EXECUTOR_CORES", "pool");

    // 负核号。
    GraphSpec negative = MinimalGraph();
    negative.executors.push_back(MakeExecutor("rt", "thread", {-1}));
    negative.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(negative), "E_EXECUTOR_CORE_INVALID", "-1");

    // nice 越界。
    GraphSpec bad_nice = MinimalGraph();
    ExecutorSpec nice = MakeExecutor("rt", "thread", {0});
    nice.nice = 30;
    bad_nice.executors.push_back(nice);
    bad_nice.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(bad_nice), "E_EXECUTOR_NICE", "30");

    // priority 越界（实时策略的 1..99）。
    GraphSpec bad_priority = MinimalGraph();
    bad_priority.executors.push_back(MakeExecutor("rt", "thread", {0}, "fifo", 120));
    bad_priority.component_executor["detector"] = "rt";
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(bad_priority), "E_EXECUTOR_PRIORITY", "120");

    // 空执行器名。
    GraphSpec unnamed = MinimalGraph();
    unnamed.executors.push_back(MakeExecutor("", "thread", {0}));
    EXPECT_DIAGNOSTICS(keel::deploy::Validate(unnamed), "E_EXECUTOR_NAME", "");
}

void Run(const char* name, void (*test)()) {
    const int before = g_failures;
    test();
    std::printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
}

}  // namespace

int main() {
    std::printf("== Keel 执行器（绑核 / 调度策略）测试 ==\n");
    Run("端到端：YAML -> Validate -> ScheduleConfig -> 真实绑核", TestEndToEndPinning);
    Run("错误：执行器不存在", TestUnknownExecutor);
    Run("错误：核号越界（Build 期）", TestCoreOutOfRangeIsBuildOnly);
    Run("错误：核冲突", TestCoreConflict);
    Run("错误：非法 policy", TestInvalidPolicy);
    Run("错误：stack_kb 太大", TestStackTooLarge);
    Run("fifo + 非特权 -> 警告", TestFifoUnprivileged);
    Run("映射细节：pool / rr / nice / wcet", TestMappingDetails);
    Run("预算决策：栈不进内存池", TestStackBudgetDecision);
    Run("无执行器的图零诊断", TestNoExecutorNoDiagnostics);
    Run("YAML 语法", TestYamlSyntax);
    Run("校验全表", TestExecutorValidationTable);

    std::printf("\n检查 %d 项，失败 %d 项，跳过 %d 项\n", g_checks, g_failures, g_skips);
    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
