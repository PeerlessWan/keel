// yaml_degradation_test.cc —— YAML 部署图里的降级链（`degradations:`）端到端测试。
//
// 这一层要钉死的是"两套配置格式在语义层是同一条路"：
//
//     YAML `degradations:` -> yaml::Deployment::degradations
//         （= config::DegradationSpec，行式 DSL 那一份）-> supcfg::Validate
//         -> supcfg::Build -> Supervisor
//
// 因此本测试分六组：
//   ① 解析：一个触发源展开成"每一步一条 + 恢复一条"的声明，5 个行号字段逐个核对
//      （行号是语义层唯一能指回源文件的线索，错一格整条错误就指错地方）；
//   ② 整链：Validate 通过 -> Build 成功 -> Supervisor 收到规则 -> 真的按规则降级
//      与恢复（假时钟，不睡真实时间）；恢复动作能通过 FindRecoveryRule 取回；
//   ③ 拒绝：非法级别名 / confirm_ms=0 / 动作未注册 / from==to / 重复 (from,to)，
//      每条错误都断言**YAML 里的行号**；
//   ④ 不写 `degradations:`：空表、0 条规则、graph 与原行为一致；
//   ⑤ 与 config.h 行式 DSL 的同一份规则：两边 Validate/Build 的结果逐字段相等
//      （这是"校验逻辑只有一份"的机器证据）；
//   ⑥ 本层的形状错误（多动作、空 actions、缺键、未知键、类型错）带行列号。
//
// 时间：Build 出来的 Supervisor 用注入的假时钟驱动（Options::now），确认窗与静默期
// 都可以精确推进，跑起来是毫秒级。动作在 Supervisor 自己的线程里跑，所以每个用例
// 都用 WaitForActions() 等它真的返回，再 Tick 回收结果——与 supervisor_config_test
// 同一条约定（见 docs/73-sanitizers-round2.md §6.8）。
//
// 退出码 0 表示全部通过。

#include "keel/supervisor_config.h"
#include "keel/yaml.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

namespace {

using keel::Level;
using keel::Supervisor;
using keel::config::DegradationSpec;
using keel::supcfg::ActionTable;
using keel::supcfg::FindRecoveryRule;
using keel::supcfg::Result;
using keel::supcfg::Rule;
using keel::yaml::DeploymentResult;
using keel::yaml::ParseDeployment;
using keel::yaml::ParseError;
// 语义层的错误是 config::ParseError（supcfg::Result 的定义），与 YAML 层的
// ParseError 同构但不同型：两套错误共用一个打印器，类型却必须分清。
using SemanticError = keel::config::ParseError;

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

void CheckEq(long long lhs, long long rhs, const char* expression, int line) {
    ++g_checks;
    if (lhs != rhs) {
        Fail(__FILE__, line,
             std::string(expression) + " （" + std::to_string(lhs) + " != " + std::to_string(rhs) +
                 "）");
    }
}

void CheckStr(const std::string& lhs, const std::string& rhs, const char* expression, int line) {
    ++g_checks;
    if (lhs != rhs) {
        Fail(__FILE__, line, std::string(expression) + " （\"" + lhs + "\" != \"" + rhs + "\"）");
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)
#define CHECK_EQ(lhs, rhs) \
    CheckEq(static_cast<long long>(lhs), static_cast<long long>(rhs), #lhs " == " #rhs, __LINE__)
#define CHECK_STR(lhs, rhs) CheckStr((lhs), (rhs), #lhs " == " #rhs, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string JoinLines(std::initializer_list<const char*> lines) {
    std::string text;
    for (const char* line : lines) {
        text += line;
        text += '\n';
    }
    return text;
}

std::string FormatYamlErrors(const std::vector<ParseError>& errors) {
    std::string text;
    for (const ParseError& error : errors) {
        text += "  第 " + std::to_string(error.line) + " 行第 " + std::to_string(error.column) +
                " 列: " + error.message + "\n";
    }
    if (text.empty()) {
        text = "  （没有错误）\n";
    }
    return text;
}

std::string FormatSemanticErrors(const Result& result) {
    std::string text;
    for (const SemanticError& error : result.errors) {
        text += "  第 " + std::to_string(error.line) + " 行: " + error.message + "\n";
    }
    if (text.empty()) {
        text = "  （没有错误）\n";
    }
    return text;
}

void ExpectYamlOk(const DeploymentResult& result, int test_line) {
    ++g_checks;
    if (!result.ok) {
        Fail(__FILE__, test_line, "期望 YAML 解析成功，错误：\n" + FormatYamlErrors(result.errors));
    }
}

/// 第一条 message 含 needle 的 YAML 层错误的行号；没有返回 -1。
int YamlErrorLineWith(const DeploymentResult& result, const std::string& needle) {
    for (const ParseError& error : result.errors) {
        if (Contains(error.message, needle)) {
            return error.line;
        }
    }
    return -1;
}

/// 第一条 message 含 needle 的语义层错误的行号；没有返回 -1。
///
/// 断言行号而不是文案：文案会改，行号不会——而"错误指到 YAML 的第几行"正是这次
/// 接线（把 YAML 行号填进 config::DegradationSpec）的全部价值。
int SemanticErrorLineWith(const Result& result, const std::string& needle) {
    for (const SemanticError& error : result.errors) {
        if (Contains(error.message, needle)) {
            return error.line;
        }
    }
    return -1;
}

std::string SemanticErrorTextWith(const Result& result, const std::string& needle) {
    for (const SemanticError& error : result.errors) {
        if (Contains(error.message, needle)) {
            return error.message;
        }
    }
    return std::string();
}

// ------------------------------------------------------------------ 夹具

/// 动作执行计数。动作跑在 Supervisor 的动作线程里，`counter` 必须活到动作返回
/// （每个用例都 WaitForActions + Tick 回收，见文件头）。
Supervisor::Action CountingAction(std::atomic<uint64_t>* counter) {
    return [counter](Level) {
        counter->fetch_add(1, std::memory_order_relaxed);
        return true;
    };
}

/// 假时钟：确认窗 / 静默期都按它算，测试自己推进。
std::atomic<uint64_t> g_now_ns{1'000'000};

Supervisor::Options FastOptions(uint64_t recovery_hold_ns) {
    Supervisor::Options options;
    options.recovery_hold_ns = recovery_hold_ns;
    options.action_timeout_ns = 0;  // 假时钟会大幅跳，不让动作"超时"
    options.confirmation_from = Level::kSafeStop;
    options.max_inflight_actions = 2;
    options.now = []() { return g_now_ns.load(std::memory_order_relaxed); };
    return options;
}

/// 一份完整的部署图 + 降级链，行号靠注释钉住（断言里直接写数字）。
///
/// 链的形状：imu.timeout 触发，normal -> degraded（50 ms）-> safe_stop（100 ms），
/// 恢复规则 safe_stop -> normal（hold 500 ms）。
std::string ChainYaml() {
    return JoinLines({
        "version: 1",                      // 1
        "channels:",                       // 2
        "  - name: points",                // 3
        "    payload_bytes: 64",           // 4
        "    delivery: queue",             // 5
        "    subscribers: 1",              // 6
        "processes:",                      // 7
        "  perception:",                   // 8
        "    memory_bytes: 1048576",       // 9
        "components:",                     // 10
        "  - name: detector",              // 11
        "    process: perception",         // 12
        "    period_ms: 10",               // 13
        "    outputs: [points]",           // 14
        "degradations:",                   // 15
        "  - trigger: \"imu.timeout\"",    // 16
        "    levels:",                     // 17
        "      - from: normal",            // 18
        "        to: degraded",            // 19
        "        confirm_ms: 50",          // 20
        "        actions: [reduce_rate]",  // 21
        "      - from: degraded",          // 22
        "        to: safe_stop",           // 23
        "        confirm_ms: 100",         // 24
        "        actions: [safe_stop]",    // 25
        "    recovery:",                   // 26
        "      from: safe_stop",           // 27
        "      to: normal",                // 28
        "      hold_ms: 500",              // 29
        "      actions: [resume_rate]",    // 30
    });
}

/// 三个动作都在表里，分别计数。
ActionTable ChainActions(std::atomic<uint64_t>* reduce, std::atomic<uint64_t>* stop,
                         std::atomic<uint64_t>* resume) {
    ActionTable actions;
    actions.Add("reduce_rate", CountingAction(reduce));
    actions.Add("safe_stop", CountingAction(stop));
    actions.Add("resume_rate", CountingAction(resume));
    return actions;
}

// ------------------------------------------------------------------ ① 解析

void TestParseFields() {
    const DeploymentResult parsed = ParseDeployment(ChainYaml());
    ExpectYamlOk(parsed, __LINE__);
    const std::vector<DegradationSpec>& specs = parsed.deployment.degradations;
    CHECK_EQ(specs.size(), 3);
    if (specs.size() != 3) {
        return;
    }

    // 第一步：条目行 = `- from: normal` 那一行；每个键各自的行号单独记。
    CHECK_STR(specs[0].name, "imu.timeout");
    CHECK_STR(specs[0].from, "normal");
    CHECK_STR(specs[0].to, "degraded");
    CHECK_STR(specs[0].action, "reduce_rate");
    CHECK_EQ(specs[0].confirm_ms, 50);
    CHECK_EQ(specs[0].line, 18);
    CHECK_EQ(specs[0].from_line, 18);
    CHECK_EQ(specs[0].to_line, 19);
    CHECK_EQ(specs[0].confirm_ms_line, 20);
    CHECK_EQ(specs[0].action_line, 21);

    // 第二步同理：行号必须跟着自己的键走，不是整块复用一个行号。
    CHECK_STR(specs[1].from, "degraded");
    CHECK_STR(specs[1].to, "safe_stop");
    CHECK_STR(specs[1].action, "safe_stop");
    CHECK_EQ(specs[1].confirm_ms, 100);
    CHECK_EQ(specs[1].line, 22);
    CHECK_EQ(specs[1].from_line, 22);
    CHECK_EQ(specs[1].to_line, 23);
    CHECK_EQ(specs[1].confirm_ms_line, 24);
    CHECK_EQ(specs[1].action_line, 25);

    // 恢复规则：块行取 `recovery:` 键所在行，窗口来自 hold_ms。
    CHECK_STR(specs[2].name, "imu.timeout");
    CHECK_STR(specs[2].from, "safe_stop");
    CHECK_STR(specs[2].to, "normal");
    CHECK_STR(specs[2].action, "resume_rate");
    CHECK_EQ(specs[2].confirm_ms, 500);
    CHECK_EQ(specs[2].line, 26);
    CHECK_EQ(specs[2].from_line, 27);
    CHECK_EQ(specs[2].to_line, 28);
    CHECK_EQ(specs[2].confirm_ms_line, 29);
    CHECK_EQ(specs[2].action_line, 30);

    // 与 `action:` 标量写法等价（DSL 同构）：换一种写法，spec 一模一样。
    const DeploymentResult scalar = ParseDeployment(JoinLines({
        "version: 1",                    // 1
        "degradations:",                 // 2
        "  - trigger: \"imu.timeout\"",  // 3
        "    levels:",                   // 4
        "      - from: normal",          // 5
        "        to: degraded",          // 6
        "        confirm_ms: 50",        // 7
        "        action: reduce_rate",   // 8
    }));
    ExpectYamlOk(scalar, __LINE__);
    CHECK_EQ(scalar.deployment.degradations.size(), 1);
    if (scalar.deployment.degradations.size() == 1) {
        CHECK_STR(scalar.deployment.degradations[0].action, "reduce_rate");
        CHECK_EQ(scalar.deployment.degradations[0].action_line, 8);
    }
}

// ------------------------------------------------------------------ ② 整链

void TestChainToSupervisor() {
    const DeploymentResult parsed = ParseDeployment(ChainYaml());
    ExpectYamlOk(parsed, __LINE__);
    std::atomic<uint64_t> reduce{0};
    std::atomic<uint64_t> stop{0};
    std::atomic<uint64_t> resume{0};
    const ActionTable actions = ChainActions(&reduce, &stop, &resume);
    // 静默期与 YAML 的 hold_ms 相等：这是文档推荐的接法（见 docs/40-yaml.md §5.6）。
    const Supervisor::Options options = FastOptions(500ull * 1000 * 1000);

    // Validate：3 条声明 -> 2 条降级规则（下发给 Supervisor）+ 1 条恢复规则。
    const Result validated =
        keel::supcfg::Validate(parsed.deployment.degradations, actions, options);
    CHECK(validated.ok);
    if (!validated.ok) {
        std::printf("%s", FormatSemanticErrors(validated).c_str());
    }
    CHECK_EQ(validated.rules.size(), 3);
    CHECK_EQ(validated.degradation_rules, 2);
    CHECK_EQ(validated.recovery_rules, 1);
    CHECK_EQ(validated.rules[0].confirm_ns, 50ull * 1000 * 1000);
    CHECK_EQ(validated.rules[1].confirm_ns, 100ull * 1000 * 1000);
    CHECK_EQ(validated.rules[2].confirm_ns, 500ull * 1000 * 1000);
    CHECK(!validated.rules[0].is_recovery());
    CHECK(validated.rules[2].is_recovery());

    // Build：Supervisor 收到 2 条规则 + 1 个触发源（恢复规则不下发，见 docs/29 §4.3）。
    g_now_ns.store(1'000'000);
    const Result built = keel::supcfg::Build(parsed.deployment.degradations, actions, {}, options);
    CHECK(built.ok);
    CHECK(built.supervisor != nullptr);
    if (!built.supervisor) {
        return;
    }
    Supervisor& supervisor = *built.supervisor;
    CHECK_EQ(supervisor.rule_count(), 2);
    CHECK_EQ(supervisor.trigger_count(), 1);

    // 规则真的生效：报告 -> 过 50 ms 确认窗 -> degraded，动作 reduce_rate 执行。
    CHECK(supervisor.Report("imu.timeout", false));
    supervisor.Tick();
    CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kNormal));
    g_now_ns.fetch_add(60ull * 1000 * 1000);
    supervisor.Tick();
    CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kDegraded));
    CHECK_EQ(supervisor.stats().transitions, 1);
    CHECK(supervisor.WaitForActions(5ull * 1000 * 1000 * 1000));
    CHECK_EQ(reduce.load(), 1);
    supervisor.Tick();
    CHECK_EQ(supervisor.stats().action_ok, 1);
    CHECK_EQ(supervisor.stats().action_missing, 0);  // Validate 过的动作不会缺失

    // 再上一级：degraded -> safe_stop（100 ms）。
    g_now_ns.fetch_add(5ull * 1000 * 1000);
    supervisor.Tick();  // 进确认窗
    g_now_ns.fetch_add(120ull * 1000 * 1000);
    supervisor.Tick();
    CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kSafeStop));
    CHECK(supervisor.WaitForActions(5ull * 1000 * 1000 * 1000));
    CHECK_EQ(stop.load(), 1);
    supervisor.Tick();
    CHECK_EQ(supervisor.stats().action_ok, 2);

    // 恢复：Supervisor 不派发恢复动作，动作名由应用自己从 FindRecoveryRule 取回。
    const Rule* recovery = FindRecoveryRule(built.rules, Level::kSafeStop);
    CHECK(recovery != nullptr);
    if (recovery != nullptr) {
        CHECK_STR(recovery->action, "resume_rate");
        CHECK_STR(recovery->trigger, "imu.timeout");
        CHECK_EQ(recovery->confirm_ns, 500ull * 1000 * 1000);
    }

    // 恢复由"静默期 + 确认门"驱动：静默期够了还要人工确认才能离开 safe_stop。
    CHECK(supervisor.Clear("imu.timeout"));
    g_now_ns.fetch_add(600ull * 1000 * 1000);
    supervisor.Tick();  // 起静默期
    g_now_ns.fetch_add(600ull * 1000 * 1000);
    supervisor.Tick();  // 静默期（500 ms）够了，但还没人工确认 -> 不动
    CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kSafeStop));
    CHECK(supervisor.ConfirmRecovery());
    supervisor.Tick();
    CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kDegraded));
    CHECK_EQ(supervisor.stats().recoveries, 1);
    CHECK_EQ(resume.load(), 0);  // 恢复动作不由 Supervisor 执行，应用才执行它
}

/// `hold_ms` 与 `recovery_hold_ns` 谁说了算：**运行期参数**。
///
/// YAML 的 `hold_ms` 只是"恢复规则的申报确认窗"，它的作用是被 `supcfg::Validate`
/// 拿去和 `Options::recovery_hold_ns` 比一次（必须 <=），既不能把静默期改短，也不会
/// 被自动写进 Options——一条规则改全局静默期会让别的规则跟着变。
void TestRecoveryHoldPrecedence() {
    std::atomic<uint64_t> reduce{0};
    std::atomic<uint64_t> stop{0};
    std::atomic<uint64_t> resume{0};
    const ActionTable actions = ChainActions(&reduce, &stop, &resume);
    const DeploymentResult parsed = ParseDeployment(ChainYaml());
    ExpectYamlOk(parsed, __LINE__);

    // ① 申报 500 ms、运行期 1 s：恢复不早于 1 s（申报值不能把静默期改短）。
    {
        const Supervisor::Options options = FastOptions(1ull * 1000 * 1000 * 1000);
        const Result built =
            keel::supcfg::Build(parsed.deployment.degradations, actions, {}, options);
        CHECK(built.ok);
        CHECK(built.supervisor != nullptr);
        if (!built.supervisor) {
            return;
        }
        Supervisor& supervisor = *built.supervisor;
        g_now_ns.store(1'000'000);
        CHECK(supervisor.Report("imu.timeout", false));
        supervisor.Tick();
        g_now_ns.fetch_add(60ull * 1000 * 1000);
        supervisor.Tick();
        g_now_ns.fetch_add(5ull * 1000 * 1000);
        supervisor.Tick();
        g_now_ns.fetch_add(120ull * 1000 * 1000);
        supervisor.Tick();
        CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kSafeStop));
        CHECK(supervisor.WaitForActions(5ull * 1000 * 1000 * 1000));
        supervisor.Tick();

        CHECK(supervisor.Clear("imu.timeout"));
        supervisor.Tick();  // 静默期从这一拍开始
        g_now_ns.fetch_add(600ull * 1000 * 1000);
        CHECK(supervisor.ConfirmRecovery());
        supervisor.Tick();
        CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kSafeStop));
        // 申报窗口（500 ms）早就过了，但运行期静默期（1 s）还没到。
        CHECK_EQ(supervisor.stats().recoveries, 0);
        g_now_ns.fetch_add(500ull * 1000 * 1000);
        supervisor.Tick();
        CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kDegraded));
        CHECK_EQ(supervisor.stats().recoveries, 1);
    }

    // ② 申报 1500 ms、运行期 1 s：自相矛盾，Build 期拒绝并指到 `hold_ms` 那一行。
    {
        const std::string too_long = JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
            "    recovery:",                   // 9
            "      from: degraded",            // 10
            "      to: normal",                // 11
            "      hold_ms: 1500",             // 12
            "      actions: [resume_rate]",    // 13
        });
        const DeploymentResult long_hold = ParseDeployment(too_long);
        ExpectYamlOk(long_hold, __LINE__);
        const Result validated = keel::supcfg::Validate(long_hold.deployment.degradations, actions,
                                                        FastOptions(1ull * 1000 * 1000 * 1000));
        CHECK(!validated.ok);
        CHECK_EQ(SemanticErrorLineWith(validated, "recovery_hold_ns"), 12);
        CHECK(Contains(SemanticErrorTextWith(validated, "recovery_hold_ns"), "1000000000"));
    }
}

// ------------------------------------------------------------------ ③ 拒绝

void TestRejectsWithYamlLines() {
    std::atomic<uint64_t> fired{0};
    ActionTable actions;
    actions.Add("reduce_rate", CountingAction(&fired));
    const Supervisor::Options options = FastOptions(500ull * 1000 * 1000);

    // ① 非法级别名：from 与 to 各自指到自己那一行，并列出全部合法取值。
    {
        const std::string text = JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: Normal",            // 5
            "        to: worse",               // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
        });
        const DeploymentResult parsed = ParseDeployment(text);
        ExpectYamlOk(parsed, __LINE__);  // YAML 层不认识级别名：形状是对的
        const Result validated =
            keel::supcfg::Validate(parsed.deployment.degradations, actions, options);
        CHECK(!validated.ok);
        CHECK_EQ(SemanticErrorLineWith(validated, "的 from 值"), 5);
        CHECK_EQ(SemanticErrorLineWith(validated, "的 to 值"), 6);
        const std::string message = SemanticErrorTextWith(validated, "的 from 值");
        CHECK(Contains(message, "normal"));
        CHECK(Contains(message, "degraded"));
        CHECK(Contains(message, "safe_stop"));
        CHECK(Contains(message, "emergency"));
        CHECK_EQ(validated.rules.size(), 0);  // 有错的规则不进规则表
    }

    // ② confirm_ms == 0：类型是对的，语义由 Build 期拒绝（指到 confirm_ms 那一行）。
    {
        const std::string text = JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm_ms: 0",           // 7
            "        actions: [reduce_rate]",  // 8
        });
        const DeploymentResult parsed = ParseDeployment(text);
        ExpectYamlOk(parsed, __LINE__);
        const Result validated =
            keel::supcfg::Validate(parsed.deployment.degradations, actions, options);
        CHECK(!validated.ok);
        CHECK_EQ(SemanticErrorLineWith(validated, "confirm_ms=0"), 7);
    }

    // ③ 动作没在动作表里注册：指到**动作名**那一行（YAML 的 actions 列表里，名字
    //    才是"值"，键只有 actions 一个）。
    {
        const std::string text = JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels:",                   // 4
            "      - from: normal",          // 5
            "        to: degraded",          // 6
            "        confirm_ms: 50",        // 7
            "        actions:",              // 8
            "          - notify_operator",   // 9
        });
        const DeploymentResult parsed = ParseDeployment(text);
        ExpectYamlOk(parsed, __LINE__);
        CHECK_EQ(parsed.deployment.degradations.size(), 1);
        if (parsed.deployment.degradations.size() == 1) {
            CHECK_EQ(parsed.deployment.degradations[0].action_line, 9);  // 块列表：独占一行
        }
        const Result validated =
            keel::supcfg::Validate(parsed.deployment.degradations, actions, options);
        CHECK(!validated.ok);
        CHECK_EQ(SemanticErrorLineWith(validated, "没有在动作表里注册"), 9);
        CHECK(Contains(SemanticErrorTextWith(validated, "没有在动作表里注册"), "action_missing"));
    }

    // ④ from == to：级间迁移必须有方向，指到 to 那一行。
    {
        const std::string text = JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: degraded",          // 5
            "        to: degraded",            // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
        });
        const DeploymentResult parsed = ParseDeployment(text);
        ExpectYamlOk(parsed, __LINE__);
        const Result validated =
            keel::supcfg::Validate(parsed.deployment.degradations, actions, options);
        CHECK(!validated.ok);
        CHECK_EQ(SemanticErrorLineWith(validated, "级间迁移必须有方向"), 6);
    }

    // ⑤ 重复的 (from, to)：第二条指向**第一条所在行**，且只有第一条进规则表。
    {
        const std::string text = JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
            "      - from: normal",            // 9
            "        to: degraded",            // 10
            "        confirm_ms: 80",          // 11
            "        actions: [reduce_rate]",  // 12
        });
        const DeploymentResult parsed = ParseDeployment(text);
        ExpectYamlOk(parsed, __LINE__);
        const Result validated =
            keel::supcfg::Validate(parsed.deployment.degradations, actions, options);
        CHECK(!validated.ok);
        CHECK_EQ(SemanticErrorLineWith(validated, "重复"), 9);
        CHECK(Contains(SemanticErrorTextWith(validated, "重复"), "第 5 行"));
        CHECK_EQ(validated.rules.size(), 1);
    }
}

// ------------------------------------------------------------------ ④ 不写 degradations

void TestWithoutDegradations() {
    // 一份没有 degradations 块的部署图：解析结果里表是空的，graph 照旧。
    const std::string base = JoinLines({
        "version: 1",                 // 1
        "channels:",                  // 2
        "  - name: points",           // 3
        "    payload_bytes: 64",      // 4
        "    delivery: queue",        // 5
        "processes:",                 // 6
        "  perception:",              // 7
        "    memory_bytes: 1048576",  // 8
        "components:",                // 9
        "  - name: detector",         // 10
        "    process: perception",    // 11
        "    period_ms: 10",          // 12
    });
    const DeploymentResult without = ParseDeployment(base);
    ExpectYamlOk(without, __LINE__);
    CHECK(without.deployment.degradations.empty());

    // 三种"没有降级链"的写法等价：不写、`degradations: []`、`degradations:`（空值）。
    for (const char* suffix : {"degradations: []\n", "degradations:\n"}) {
        const DeploymentResult parsed = ParseDeployment(base + suffix);
        ExpectYamlOk(parsed, __LINE__);
        CHECK(parsed.deployment.degradations.empty());
        CHECK_EQ(parsed.deployment.graph.channels.size(), without.deployment.graph.channels.size());
        CHECK_EQ(parsed.deployment.graph.components.size(),
                 without.deployment.graph.components.size());
    }

    // 空表进语义层是"没有规则"，不是错误：Build 出一个 0 规则的 Supervisor，
    // 与加入本块之前逐字节一致（supervisor_config_test 的 ⑬ 同一条约定）。
    std::atomic<uint64_t> fired{0};
    ActionTable actions;
    actions.Add("reduce_rate", CountingAction(&fired));
    const Result built = keel::supcfg::Build(without.deployment.degradations, actions, {},
                                             FastOptions(500ull * 1000 * 1000));
    CHECK(built.ok);
    CHECK(built.supervisor != nullptr);
    if (built.supervisor) {
        CHECK_EQ(built.supervisor->rule_count(), 0);
        CHECK_EQ(built.supervisor->trigger_count(), 0);
        CHECK_EQ(built.supervisor->stats().invalid_rules, 0);
        CHECK(!built.supervisor->Report("imu.timeout", false));  // 没有声明过这个触发源
        CHECK_EQ(built.supervisor->stats().unknown_triggers, 1);
    }
}

// ------------------------------------------------------------------ ⑤ 与行式 DSL 一致

/// 把一份已 Build 的链按固定脚本驱动一遍，返回每一步之后的级别。
///
/// 用来比较"YAML 声明"与"行式 DSL 声明"构造出来的 Supervisor 是否**行为**相同
/// （只比 rule_count 只能证明条数相同，比不过参数接线）。
std::vector<int> DriveChain(Supervisor* supervisor) {
    std::vector<int> levels;
    if (supervisor == nullptr) {
        return levels;
    }
    g_now_ns.store(1'000'000);
    supervisor->Report("imu.timeout", false);
    supervisor->Tick();
    levels.push_back(static_cast<int>(supervisor->level()));
    g_now_ns.fetch_add(60ull * 1000 * 1000);
    supervisor->Tick();
    levels.push_back(static_cast<int>(supervisor->level()));
    supervisor->WaitForActions(5ull * 1000 * 1000 * 1000);
    supervisor->Tick();
    g_now_ns.fetch_add(5ull * 1000 * 1000);
    supervisor->Tick();
    g_now_ns.fetch_add(120ull * 1000 * 1000);
    supervisor->Tick();
    levels.push_back(static_cast<int>(supervisor->level()));
    supervisor->WaitForActions(5ull * 1000 * 1000 * 1000);
    supervisor->Tick();
    supervisor->Clear("imu.timeout");
    supervisor->Tick();
    g_now_ns.fetch_add(600ull * 1000 * 1000);
    supervisor->ConfirmRecovery();
    supervisor->Tick();
    levels.push_back(static_cast<int>(supervisor->level()));
    return levels;
}

void TestMatchesLineDsl() {
    // 行式 DSL 的同一份规则（与 ChainYaml 的三条一一对应）。
    const std::string dsl_text = JoinLines({
        "channel points {",           // 1
        "    payload_bytes: 64",      // 2
        "    delivery: queue",        // 3
        "}",                          // 4
        "component detector {",       // 5
        "    process: perception",    // 6
        "    period_ms: 10",          // 7
        "    wcet_us: 1000",          // 8（config.h 把 wcet_us 定为必填键）
        "}",                          // 9
        "degradation imu.timeout {",  // 10
        "    from: normal",           // 11
        "    to: degraded",           // 12
        "    confirm_ms: 50",         // 13
        "    action: reduce_rate",    // 14
        "}",                          // 15
        "degradation imu.timeout {",  // 16
        "    from: degraded",         // 17
        "    to: safe_stop",          // 18
        "    confirm_ms: 100",        // 19
        "    action: safe_stop",      // 20
        "}",                          // 21
        "degradation imu.timeout {",  // 22
        "    from: safe_stop",        // 23
        "    to: normal",             // 24
        "    confirm_ms: 500",        // 25
        "    action: resume_rate",    // 26
        "}",                          // 27
    });
    const DeploymentResult yaml_parsed = ParseDeployment(ChainYaml());
    ExpectYamlOk(yaml_parsed, __LINE__);
    const keel::config::ParseResult dsl_parsed = keel::config::Parse(dsl_text);
    CHECK(dsl_parsed.ok);
    if (!dsl_parsed.ok) {
        return;
    }

    // ① 两侧的声明逐字段相同（行号当然不同：YAML 与 DSL 的行布局不是一回事）。
    CHECK_EQ(yaml_parsed.deployment.degradations.size(), 3);
    CHECK_EQ(dsl_parsed.degradations.size(), 3);
    if (yaml_parsed.deployment.degradations.size() != 3 || dsl_parsed.degradations.size() != 3) {
        return;
    }
    for (size_t index = 0; index < 3; ++index) {
        const DegradationSpec& yaml_spec = yaml_parsed.deployment.degradations[index];
        const DegradationSpec& dsl_spec = dsl_parsed.degradations[index];
        CHECK_STR(yaml_spec.name, dsl_spec.name);
        CHECK_STR(yaml_spec.from, dsl_spec.from);
        CHECK_STR(yaml_spec.to, dsl_spec.to);
        CHECK_STR(yaml_spec.action, dsl_spec.action);
        CHECK_EQ(yaml_spec.confirm_ms, dsl_spec.confirm_ms);
    }

    // ② 语义层结果逐字段相同：Validate 是同一个函数，规则表必须一模一样。
    std::atomic<uint64_t> reduce{0};
    std::atomic<uint64_t> stop{0};
    std::atomic<uint64_t> resume{0};
    const ActionTable actions = ChainActions(&reduce, &stop, &resume);
    const Supervisor::Options options = FastOptions(500ull * 1000 * 1000);
    const Result yaml_validated =
        keel::supcfg::Validate(yaml_parsed.deployment.degradations, actions, options);
    const Result dsl_validated = keel::supcfg::Validate(dsl_parsed.degradations, actions, options);
    CHECK(yaml_validated.ok);
    CHECK(dsl_validated.ok);
    CHECK_EQ(yaml_validated.rules.size(), dsl_validated.rules.size());
    CHECK_EQ(yaml_validated.degradation_rules, dsl_validated.degradation_rules);
    CHECK_EQ(yaml_validated.recovery_rules, dsl_validated.recovery_rules);
    if (yaml_validated.rules.size() == dsl_validated.rules.size()) {
        for (size_t index = 0; index < yaml_validated.rules.size(); ++index) {
            const Rule& lhs = yaml_validated.rules[index];
            const Rule& rhs = dsl_validated.rules[index];
            CHECK_STR(lhs.trigger, rhs.trigger);
            CHECK_EQ(static_cast<int>(lhs.from), static_cast<int>(rhs.from));
            CHECK_EQ(static_cast<int>(lhs.to), static_cast<int>(rhs.to));
            CHECK_EQ(lhs.confirm_ns, rhs.confirm_ns);
            CHECK_STR(lhs.action, rhs.action);
            CHECK(lhs.is_recovery() == rhs.is_recovery());
        }
    }

    // ③ Build 出的 Supervisor 行为相同：同样的脚本驱动，级别轨迹逐步相等。
    const Result yaml_built =
        keel::supcfg::Build(yaml_parsed.deployment.degradations, actions, {}, options);
    const Result dsl_built = keel::supcfg::Build(dsl_parsed.degradations, actions, {}, options);
    CHECK(yaml_built.ok);
    CHECK(dsl_built.ok);
    if (!yaml_built.supervisor || !dsl_built.supervisor) {
        return;
    }
    CHECK_EQ(yaml_built.supervisor->rule_count(), dsl_built.supervisor->rule_count());
    CHECK_EQ(yaml_built.supervisor->trigger_count(), dsl_built.supervisor->trigger_count());
    const std::vector<int> yaml_levels = DriveChain(yaml_built.supervisor.get());
    const std::vector<int> dsl_levels = DriveChain(dsl_built.supervisor.get());
    CHECK_EQ(yaml_levels.size(), 4);
    CHECK(yaml_levels == dsl_levels);
    if (yaml_levels == dsl_levels) {
        // 轨迹本身也要是预期的：normal -> degraded -> safe_stop -> degraded。
        CHECK_EQ(yaml_levels[0], static_cast<int>(Level::kNormal));
        CHECK_EQ(yaml_levels[1], static_cast<int>(Level::kDegraded));
        CHECK_EQ(yaml_levels[2], static_cast<int>(Level::kSafeStop));
        CHECK_EQ(yaml_levels[3], static_cast<int>(Level::kDegraded));
    }
}

// ------------------------------------------------------------------ ⑥ 本层形状错误

void TestShapeErrors() {
    // 一份合法的单步链，用来做"只坏一处"的底稿：第 7 行是动作数相关的行。
    //
    // ① 一级两个动作：拒绝（Supervisor 一次迁移只派发一个动作），错误指到第二个
    //    名字，文案要说清原因和做法。
    {
        const std::string text = JoinLines({
            "version: 1",                                       // 1
            "degradations:",                                    // 2
            "  - trigger: \"imu.timeout\"",                     // 3
            "    levels:",                                      // 4
            "      - from: normal",                             // 5
            "        to: degraded",                             // 6
            "        confirm_ms: 50",                           // 7
            "        actions: [reduce_rate, notify_operator]",  // 8
        });
        const DeploymentResult parsed = ParseDeployment(text);
        CHECK(!parsed.ok);
        CHECK_EQ(YamlErrorLineWith(parsed, "只派发 1 个动作"), 8);
        CHECK(Contains(FormatYamlErrors(parsed.errors), "组合动作"));
        CHECK(Contains(FormatYamlErrors(parsed.errors), "(from, to)"));
        CHECK(parsed.deployment.degradations.empty());  // 失败不返回半成品
    }

    // ② 空动作列表 / 动作名类型错 / 同时写 action 与 actions。
    {
        const DeploymentResult empty_list = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels:",                   // 4
            "      - from: normal",          // 5
            "        to: degraded",          // 6
            "        confirm_ms: 50",        // 7
            "        actions: []",           // 8
        }));
        CHECK(!empty_list.ok);
        CHECK_EQ(YamlErrorLineWith(empty_list, "空列表"), 8);

        const DeploymentResult wrong_type = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels:",                   // 4
            "      - from: normal",          // 5
            "        to: degraded",          // 6
            "        confirm_ms: 50",        // 7
            "        actions: reduce_rate",  // 8（应该是列表）
        }));
        CHECK(!wrong_type.ok);
        CHECK_EQ(YamlErrorLineWith(wrong_type, "期望列表"), 8);

        const DeploymentResult both = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels:",                   // 4
            "      - from: normal",          // 5
            "        to: degraded",          // 6
            "        confirm_ms: 50",        // 7
            "        action: reduce_rate",   // 8
            "        actions: [safe_stop]",  // 9
        }));
        CHECK(!both.ok);
        CHECK_EQ(YamlErrorLineWith(both, "同时写了"), 8);
    }

    // ③ 缺键：trigger / levels / confirm_ms / actions 各有各的文案。
    {
        const DeploymentResult no_trigger = ParseDeployment(JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - levels:",                     // 3
            "      - from: normal",            // 4
            "        to: degraded",            // 5
            "        confirm_ms: 50",          // 6
            "        actions: [reduce_rate]",  // 7
        }));
        CHECK(!no_trigger.ok);
        CHECK_EQ(YamlErrorLineWith(no_trigger, "缺少必填键 \"trigger\""), 3);

        const DeploymentResult no_levels = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
        }));
        CHECK(!no_levels.ok);
        CHECK_EQ(YamlErrorLineWith(no_levels, "缺少必填键 \"levels\""), 3);

        const DeploymentResult no_window = ParseDeployment(JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        actions: [reduce_rate]",  // 7
        }));
        CHECK(!no_window.ok);
        CHECK_EQ(YamlErrorLineWith(no_window, "缺少必填键 \"confirm_ms\""), 5);

        const DeploymentResult no_action = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels:",                   // 4
            "      - from: normal",          // 5
            "        to: degraded",          // 6
            "        confirm_ms: 50",        // 7
        }));
        CHECK(!no_action.ok);
        CHECK_EQ(YamlErrorLineWith(no_action, "缺少必填键 \"actions\""), 5);
    }

    // ④ 形状：degradations 不是列表 / 元素不是映射 / levels 空 / 元素不是映射 /
    //    未知键（含 recovery 里写 confirm_ms——恢复窗口的键叫 hold_ms）。
    {
        const DeploymentResult not_list = ParseDeployment(JoinLines({
            "version: 1",       // 1
            "degradations: 3",  // 2
        }));
        CHECK(!not_list.ok);
        CHECK_EQ(YamlErrorLineWith(not_list, "\"degradations\" 期望列表"), 2);

        const DeploymentResult item_scalar = ParseDeployment(JoinLines({
            "version: 1",     // 1
            "degradations:",  // 2
            "  - 3",          // 3
        }));
        CHECK(!item_scalar.ok);
        CHECK_EQ(YamlErrorLineWith(item_scalar, "期望映射"), 3);

        const DeploymentResult empty_levels = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels: []",                // 4
        }));
        CHECK(!empty_levels.ok);
        CHECK_EQ(YamlErrorLineWith(empty_levels, "期望非空列表"), 4);

        const DeploymentResult level_scalar = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    levels:",                   // 4
            "      - 3",                     // 5
        }));
        CHECK(!level_scalar.ok);
        CHECK_EQ(YamlErrorLineWith(level_scalar, "期望映射"), 5);

        const DeploymentResult unknown_key = ParseDeployment(JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm: 50",             // 7（拼错的 confirm_ms）
            "        actions: [reduce_rate]",  // 8
        }));
        CHECK(!unknown_key.ok);
        CHECK_EQ(YamlErrorLineWith(unknown_key, "未知的键"), 7);
        CHECK(Contains(FormatYamlErrors(unknown_key.errors), "confirm"));

        const DeploymentResult recovery_window = ParseDeployment(JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
            "    recovery:",                   // 9
            "      from: degraded",            // 10
            "      to: normal",                // 11
            "      confirm_ms: 500",           // 12（恢复窗口必须写 hold_ms）
            "      actions: [resume_rate]",    // 13
        }));
        CHECK(!recovery_window.ok);
        CHECK_EQ(YamlErrorLineWith(recovery_window, "未知的键"), 12);
        CHECK(Contains(FormatYamlErrors(recovery_window.errors), "hold_ms"));

        const DeploymentResult recovery_no_hold = ParseDeployment(JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"imu.timeout\"",    // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
            "    recovery:",                   // 9
            "      from: degraded",            // 10
            "      to: normal",                // 11
            "      actions: [resume_rate]",    // 12
        }));
        CHECK(!recovery_no_hold.ok);
        CHECK_EQ(YamlErrorLineWith(recovery_no_hold, "缺少必填键 \"hold_ms\""), 10);

        const DeploymentResult empty_trigger = ParseDeployment(JoinLines({
            "version: 1",                      // 1
            "degradations:",                   // 2
            "  - trigger: \"\"",               // 3
            "    levels:",                     // 4
            "      - from: normal",            // 5
            "        to: degraded",            // 6
            "        confirm_ms: 50",          // 7
            "        actions: [reduce_rate]",  // 8
        }));
        CHECK(!empty_trigger.ok);
        CHECK_EQ(YamlErrorLineWith(empty_trigger, "不能是空字符串"), 3);

        const DeploymentResult unknown_item_key = ParseDeployment(JoinLines({
            "version: 1",                    // 1
            "degradations:",                 // 2
            "  - trigger: \"imu.timeout\"",  // 3
            "    steps:",                    // 4（拼错的 levels）
        }));
        CHECK(!unknown_item_key.ok);
        CHECK_EQ(YamlErrorLineWith(unknown_item_key, "未知的键"), 4);
    }
}

}  // namespace

int main() {
    std::printf("== YAML 降级链（degradations:）测试 ==\n");
    TestParseFields();
    TestChainToSupervisor();
    TestRecoveryHoldPrecedence();
    TestRejectsWithYamlLines();
    TestWithoutDegradations();
    TestMatchesLineDsl();
    TestShapeErrors();

    std::printf("\n=== yaml_degradation_test: %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
