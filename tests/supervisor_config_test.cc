// supervisor_config_test.cc —— 降级链配置层（include/keel/supervisor_config.h）的回归测试。
//
// 这一层坐在 config.h（只做语法）与 supervisor.h（只做执行）之间，负责三件事：
//   ① 把 config::DegradationSpec 的文本值翻成 Level / 纳秒；
//   ② 在 **Build 期**拒绝坏配置（级别名、confirm_ms 上下界、动作未注册、from == to、
//      重复的 (from, to)、恢复期与 recovery_hold_ns 自相矛盾），错误带行号；
//   ③ 把动作表注册到 Supervisor 上并构造它（配置规则在前、手工规则在后）。
//
// 因此本测试要钉死的是"拒绝得对、拒绝得全、行号准"，而不是"能构造出来"：
//   - ParseLevelName / ActionTable 的基础契约（大小写敏感、空名字、同名覆盖）；
//   - Validate 的每一条拒绝理由各一个用例，断言错误条数、行号与关键文案；
//   - 有错的规则**不进规则表**（否则第二条会被一条根本不会生效的规则挡住）；
//   - Build 的规则顺序、恢复规则不下发给 Supervisor、动作真的注册到 Supervisor 上
//     （判据是降级时动作被执行，而不是"构造没崩"）；
//   - config::Parse -> supcfg::Build 的整链：语法错原样透传、语义错在 Build 期拒绝。
//
// 时间：Build 出来的 Supervisor 用注入的假时钟（Options::now）驱动，确认窗口与
// 静默期都可以精确推进，不依赖真实等待，跑起来是毫秒级。
//
// 退出码 0 表示全部通过。

#include "keel/supervisor_config.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

using keel::DegradationRule;
using keel::Level;
using keel::Supervisor;
using keel::config::DegradationSpec;
using keel::config::ParseError;
using keel::supcfg::ActionTable;
using keel::supcfg::Result;
using keel::supcfg::Rule;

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

/// 第一条 message 含 needle 的错误的行号；没有这样的错误返回 -1。
///
/// 用行号而不是 message 全文做断言：文案会改，行号不会——而"错误指向哪一行"正是
/// 配置层相对运行期 stats().action_missing 的全部价值。
int ErrorLineWith(const Result& result, const std::string& needle) {
    for (const ParseError& error : result.errors) {
        if (Contains(error.message, needle)) {
            return error.line;
        }
    }
    return -1;
}

/// 第一条 message 含 needle 的错误文案；没有返回空串。
std::string ErrorTextWith(const Result& result, const std::string& needle) {
    for (const ParseError& error : result.errors) {
        if (Contains(error.message, needle)) {
            return error.message;
        }
    }
    return std::string();
}

// ------------------------------------------------------------------ 夹具

/// 统计动作被执行了多少次。Build 出来的 Supervisor 在**自己的动作线程**里跑它。
///
/// 因此 `counter` 必须活到动作线程返回：调用方要么显式 `WaitForActions()`（见 TestBuild
/// ④），要么依赖 `~Supervisor` 的有界等待。这一步漏掉就是 UAF——`docs/73-sanitizers-round2.md`
/// §6.8 记的正是这条：动作线程写的一直是已被下一个用例复用的栈帧。
Supervisor::Action CountingAction(std::atomic<uint64_t>* counter) {
    return [counter](Level) {
        counter->fetch_add(1, std::memory_order_relaxed);
        return true;
    };
}

/// 一份填满必填字段的原始声明。行号默认全相等，需要单独断言的用例再逐键覆盖。
DegradationSpec Spec(const char* name, const char* from, const char* to, uint64_t confirm_ms,
                     const char* action, int line) {
    DegradationSpec spec;
    spec.name = name;
    spec.from = from;
    spec.to = to;
    spec.action = action;
    spec.confirm_ms = confirm_ms;
    spec.line = line;
    spec.from_line = line;
    spec.to_line = line;
    spec.confirm_ms_line = line;
    spec.action_line = line;
    return spec;
}

/// 假时钟：确认窗口 / 静默期都按它算，测试自己推进（不 sleep 等真实时间）。
std::atomic<uint64_t> g_now_ns{1'000'000};

Supervisor::Options FastOptions(uint64_t recovery_hold_ns = 100ull * 1000 * 1000) {
    Supervisor::Options options;
    options.recovery_hold_ns = recovery_hold_ns;
    options.action_timeout_ns = 0;  // 假时钟会大幅跳，不让动作"超时"
    options.confirmation_from = Level::kSafeStop;
    options.max_inflight_actions = 2;
    options.now = []() { return g_now_ns.load(std::memory_order_relaxed); };
    return options;
}

/// 一份通过校验的两规则声明：normal -> degraded（降级）+ degraded -> normal（恢复）。
std::vector<DegradationSpec> TwoRuleSpecs() {
    return {Spec("perception.fatal", "normal", "degraded", 200, "limit", 3),
            Spec("perception.recovered", "degraded", "normal", 50, "back_off", 9)};
}

ActionTable TwoRuleActions(std::atomic<uint64_t>* fired) {
    ActionTable actions;
    actions.Add("limit", CountingAction(fired));
    actions.Add("back_off", CountingAction(fired));
    return actions;
}

// ------------------------------------------------------------------ ParseLevelName

void TestParseLevelName() {
    const Level all[] = {Level::kNormal, Level::kDegraded, Level::kSafeStop, Level::kEmergency};
    for (const Level level : all) {
        // 从错值开始：成功时必须被写入，不能"碰巧相等"。
        Level parsed = Level::kEmergency == level ? Level::kNormal : Level::kEmergency;
        CHECK(keel::supcfg::ParseLevelName(keel::LevelName(level), parsed));
        CHECK_EQ(static_cast<int>(parsed), static_cast<int>(level));
    }

    // 大小写敏感、不做模糊匹配：配置是给人读的，`safeStop` / `Safe_Stop` 这类拼写
    // 悄悄变成合法输入，只会把拼错藏起来。
    const char* rejected[] = {"",          "Normal",    "NORMAL",    "safeStop",
                              "Safe_Stop", "safe-stop", "degraded ", " emergency",
                              "unknown",   "0",         "normal\n"};
    for (const char* text : rejected) {
        Level parsed = Level::kDegraded;
        CHECK(!keel::supcfg::ParseLevelName(text, parsed));
        CHECK_EQ(static_cast<int>(parsed), static_cast<int>(Level::kDegraded));  // 失败不改 out
    }
}

// ------------------------------------------------------------------ ActionTable

void TestActionTable() {
    std::atomic<uint64_t> fired{0};
    ActionTable table;
    CHECK_EQ(table.size(), 0);

    // 空名字被忽略（配置里也不可能引用空动作名：解析期就拒绝空值）。
    table.Add("", CountingAction(&fired));
    CHECK_EQ(table.size(), 0);
    CHECK(!table.Has(""));

    table.Add("limit", CountingAction(&fired));
    CHECK(table.Has("limit"));
    CHECK(table.Implemented("limit"));
    CHECK_EQ(table.size(), 1);

    // 只登记名字：静态分析用，Build 遇到会拒绝。
    table.AddName("static_only");
    CHECK(table.Has("static_only"));
    CHECK(!table.Implemented("static_only"));
    CHECK_EQ(table.size(), 2);

    // 同名重复登记以最后一次为准（与 Supervisor::OnAction 一致），不新增条目。
    table.Add("static_only", CountingAction(&fired));
    CHECK_EQ(table.size(), 2);
    CHECK(table.Implemented("static_only"));

    // 反过来：AddName 覆盖已有实现 -> 变回"只有名字"。
    table.AddName("limit");
    CHECK(table.Has("limit"));
    CHECK(!table.Implemented("limit"));
    CHECK_EQ(table.size(), 2);
    CHECK(!table.Has("missing"));

    // entries() 保持登记顺序（Build 按这个顺序注册动作）。
    CHECK_EQ(table.entries().size(), 2);
    CHECK_STR(table.entries()[0].first, "limit");
    CHECK_STR(table.entries()[1].first, "static_only");
}

// ------------------------------------------------------------------ Validate：通过

void TestValidateAccepts() {
    std::atomic<uint64_t> fired{0};
    const ActionTable actions = TwoRuleActions(&fired);
    const Result result = keel::supcfg::Validate(TwoRuleSpecs(), actions, FastOptions());

    CHECK(result.ok);
    CHECK_EQ(result.errors.size(), 0);
    CHECK(!result.supervisor);  // Validate 不构造 Supervisor、不执行任何动作
    CHECK_EQ(result.rules.size(), 2);
    CHECK_EQ(result.degradation_rules, 1);
    CHECK_EQ(result.recovery_rules, 1);

    CHECK_STR(result.rules[0].trigger, "perception.fatal");
    CHECK_EQ(static_cast<int>(result.rules[0].from), static_cast<int>(Level::kNormal));
    CHECK_EQ(static_cast<int>(result.rules[0].to), static_cast<int>(Level::kDegraded));
    CHECK_EQ(result.rules[0].confirm_ns, 200ull * 1000 * 1000);  // confirm_ms -> ns
    CHECK_STR(result.rules[0].action, "limit");
    CHECK(!result.rules[0].is_recovery());

    CHECK(result.rules[1].is_recovery());
    CHECK_EQ(static_cast<int>(result.rules[1].from), static_cast<int>(Level::kDegraded));
    CHECK_EQ(static_cast<int>(result.rules[1].to), static_cast<int>(Level::kNormal));
    CHECK_EQ(result.rules[1].confirm_ns, 50ull * 1000 * 1000);

    // 同一个触发源可以有多条规则（降级 + 恢复），只要 (from, to) 不重复。
    const std::vector<DegradationSpec> same_trigger = {
        Spec("thermal", "normal", "degraded", 100, "limit", 3),
        Spec("thermal", "degraded", "normal", 50, "back_off", 8)};
    const Result same = keel::supcfg::Validate(same_trigger, actions, FastOptions());
    CHECK(same.ok);
    CHECK_EQ(same.rules.size(), 2);
}

// ------------------------------------------------------------------ Validate：拒绝

void TestValidateRejects() {
    std::atomic<uint64_t> fired{0};
    ActionTable actions = TwoRuleActions(&fired);
    actions.AddName("static_only");
    const Supervisor::Options options = FastOptions(100ull * 1000 * 1000);  // 静默期 100 ms

    // ① 块名（触发源）为空：报在块头那一行。
    {
        const Result result = keel::supcfg::Validate(
            {Spec("", "normal", "degraded", 10, "limit", 5)}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "缺少触发源名"), 5);
        CHECK_EQ(result.rules.size(), 0);
    }

    // ② from / to 不是合法级别名：各自指向**键所在行**，并列出全部合法取值。
    {
        DegradationSpec spec = Spec("bad_levels", "Normal", "worse", 10, "limit", 7);
        spec.from_line = 8;
        spec.to_line = 9;
        const Result result = keel::supcfg::Validate({spec}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 2);
        CHECK_EQ(ErrorLineWith(result, "的 from 值"), 8);
        CHECK_EQ(ErrorLineWith(result, "的 to 值"), 9);
        const std::string message = ErrorTextWith(result, "的 from 值");
        CHECK(Contains(message, "normal"));
        CHECK(Contains(message, "degraded"));
        CHECK(Contains(message, "safe_stop"));
        CHECK(Contains(message, "emergency"));
    }

    // ③ confirm_ms == 0：0 表示下一拍立刻降级，等于绕过防抖。
    {
        DegradationSpec spec = Spec("no_window", "normal", "degraded", 0, "limit", 7);
        spec.confirm_ms_line = 10;
        const Result result = keel::supcfg::Validate({spec}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "confirm_ms=0"), 10);
    }

    // ④ confirm_ms 换算成纳秒会溢出 uint64：拒绝而不是截断。
    {
        const uint64_t too_big = std::numeric_limits<uint64_t>::max() / 1000000ull + 1;
        DegradationSpec spec = Spec("too_long", "normal", "degraded", too_big, "limit", 7);
        spec.confirm_ms_line = 11;
        const Result result = keel::supcfg::Validate({spec}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "太大"), 11);
        CHECK(Contains(ErrorTextWith(result, "太大"), "溢出"));
    }

    // ⑤ 动作没在动作表里注册：这是"配置写了、代码忘了注册"的启动期拦截。
    {
        DegradationSpec spec = Spec("no_action", "normal", "degraded", 10, "missing", 7);
        spec.action_line = 12;
        const Result result = keel::supcfg::Validate({spec}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "没有在动作表里注册"), 12);
        CHECK(Contains(ErrorTextWith(result, "没有在动作表里注册"), "action_missing"));
    }

    // ⑥ 只登记了名字、没有实现：AddName 只能用于静态校验。
    {
        const Result result = keel::supcfg::Validate(
            {Spec("name_only", "normal", "degraded", 10, "static_only", 7)}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "只登记了名字"), 7);
    }

    // ⑦ from == to：级间迁移必须有方向。
    {
        DegradationSpec spec = Spec("no_direction", "degraded", "degraded", 10, "limit", 7);
        spec.to_line = 9;
        const Result result = keel::supcfg::Validate({spec}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "级间迁移必须有方向"), 9);
    }

    // ⑧ 重复的 (from, to)：第二条指向**第一条规则所在行**，且只有第一条进规则表。
    {
        const std::vector<DegradationSpec> specs = {
            Spec("first", "normal", "degraded", 10, "limit", 3),
            Spec("second", "normal", "degraded", 10, "limit", 4)};
        const Result result = keel::supcfg::Validate(specs, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "重复"), 4);
        CHECK(Contains(ErrorTextWith(result, "重复"), "第 3 行"));
        CHECK_EQ(result.rules.size(), 1);  // 有错的规则不进规则表
        CHECK_STR(result.rules[0].trigger, "first");
    }

    // ⑨ 恢复规则声明的确认窗比 Supervisor 的静默期还长：静默期一到就会恢复，
    //    配置等于自相矛盾（这是"恢复语义在应用侧"这条设计最容易踩的坑）。
    {
        DegradationSpec spec = Spec("recover_too_slow", "degraded", "normal", 200, "back_off", 5);
        spec.confirm_ms_line = 8;
        const Result result = keel::supcfg::Validate({spec}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(result, "recovery_hold_ns"), 8);
        CHECK(Contains(ErrorTextWith(result, "recovery_hold_ns"), "100000000"));
    }

    // ⑩ 边界：恢复规则的确认窗**等于**静默期是允许的（判据是 >，不是 >=）。
    {
        const Result result = keel::supcfg::Validate(
            {Spec("recover_exact", "degraded", "normal", 100, "back_off", 5)}, actions, options);
        CHECK(result.ok);
        CHECK_EQ(result.rules.size(), 1);
        CHECK(result.rules[0].is_recovery());
    }

    // ⑪ 一次尽量报全：同一条规则上的四个独立错误都要报出来（不能只报第一个）。
    {
        const Result result = keel::supcfg::Validate(
            {Spec("many", "Normal", "worse", 0, "missing", 7)}, actions, options);
        CHECK(!result.ok);
        CHECK_EQ(result.errors.size(), 4);
        CHECK_EQ(result.rules.size(), 0);
        CHECK_EQ(result.degradation_rules, 0);
        CHECK_EQ(result.recovery_rules, 0);
    }

    // ⑫ 行号兜底：块/键行号缺失（0）时错误行号必须 >= 1，否则"第 0 行"没法看。
    {
        const Result result =
            keel::supcfg::Validate({Spec("", "", "", 0, "missing", 0)}, actions, options);
        CHECK(!result.ok);
        CHECK(!result.errors.empty());
        for (const ParseError& error : result.errors) {
            CHECK(error.line >= 1);
            CHECK(error.column >= 1);
        }
    }

    // ⑬ 空声明表：没有规则不是错误，ok == errors.empty() 的内部约定要继续成立。
    {
        const Result result = keel::supcfg::Validate({}, actions, options);
        CHECK(result.ok);
        CHECK_EQ(result.errors.size(), 0);
        CHECK_EQ(result.rules.size(), 0);
    }
}

// ------------------------------------------------------------------ Build

void TestBuild() {
    std::atomic<uint64_t> fired{0};
    const ActionTable actions = TwoRuleActions(&fired);
    const Supervisor::Options options = FastOptions();

    // ① 配置规则在前、手工规则在后；恢复规则不下发给 Supervisor。
    {
        const std::vector<DegradationRule> manual = {
            DegradationRule{"manual.overheat", Level::kNormal, Level::kEmergency, 0, "limit"}};
        const Result built = keel::supcfg::Build(TwoRuleSpecs(), actions, manual, options);
        CHECK(built.ok);
        CHECK(built.supervisor != nullptr);
        CHECK_EQ(built.rules.size(), 2);  // 配置两条都在 Result 里（含恢复规则）
        CHECK_EQ(built.degradation_rules, 1);
        CHECK_EQ(built.recovery_rules, 1);
        if (built.supervisor) {
            CHECK_EQ(built.supervisor->rule_count(), 2);  // 1 条降级配置 + 1 条手工
            CHECK_EQ(built.supervisor->trigger_count(), 2);
            // 手工规则也被注册：老代码里的编程接口没有被配置挤掉。
            CHECK(built.supervisor->Report("manual.overheat", false));
            // 恢复规则的触发源**没有**下发给 Supervisor：它的动作由应用在级别回调里执行。
            CHECK(!built.supervisor->Report("perception.recovered", false));
        }
    }

    // ② Validate 失败时 Build 不构造任何东西（半成品配置不许变成一条降级链）。
    {
        const Result built = keel::supcfg::Build(
            {Spec("bad", "Normal", "degraded", 10, "limit", 3)}, actions, {}, options);
        CHECK(!built.ok);
        CHECK(!built.supervisor);
        CHECK_EQ(built.errors.size(), 1);
        CHECK_EQ(built.rules.size(), 0);
    }

    // ③ 手工规则不做语义校验（代码就是唯一真相），非法规则交给 Supervisor 丢弃计数。
    {
        const std::vector<DegradationRule> invalid = {
            DegradationRule{"manual.invalid", Level::kDegraded, Level::kNormal, 0, "limit"}};
        const Result built = keel::supcfg::Build(TwoRuleSpecs(), actions, invalid, options);
        CHECK(built.ok);
        CHECK(built.supervisor != nullptr);
        if (built.supervisor) {
            CHECK_EQ(built.supervisor->stats().invalid_rules, 1);
        }
    }

    // ④ 配置里的动作真的注册到了 Supervisor 上：报告 -> 过确认窗 -> 迁移 -> 动作执行。
    {
        g_now_ns.store(1'000'000);
        std::atomic<uint64_t> executed{0};
        ActionTable one;
        one.Add("limit", CountingAction(&executed));
        const Result built = keel::supcfg::Build(
            {Spec("perception.fatal", "normal", "degraded", 200, "limit", 3)}, one, {}, options);
        CHECK(built.ok);
        CHECK(built.supervisor != nullptr);
        if (built.supervisor) {
            Supervisor& supervisor = *built.supervisor;
            CHECK(supervisor.Report("perception.fatal", false));
            supervisor.Tick();  // 只进入确认窗口，级别不动
            CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kNormal));
            CHECK_EQ(supervisor.stats().transitions, 0);

            g_now_ns.fetch_add(250ull * 1000 * 1000);  // 越过 200 ms 确认窗
            supervisor.Tick();
            CHECK_EQ(static_cast<int>(supervisor.level()), static_cast<int>(Level::kDegraded));
            CHECK_EQ(supervisor.stats().transitions, 1);

            // 动作在自己的线程里跑：用 Supervisor::WaitForActions 等它**真的返回**，再
            // Tick 一拍回收结果。以前这里是"轮询 executed + 睡 1 ms"——那只是概率，不是
            // 同步（动作线程返回前，main 线程的栈帧就可能被后续用例复用）。
            CHECK(supervisor.WaitForActions(5ull * 1000 * 1000 * 1000));
            CHECK_EQ(executed.load(), 1);
            CHECK_EQ(supervisor.stats().action_ok, 0);  // Wait 只等，不回收
            supervisor.Tick();
            CHECK_EQ(supervisor.stats().action_ok, 1);
            CHECK_EQ(supervisor.stats().action_missing, 0);  // Validate 过的动作不会缺失
        }
    }
}

// ------------------------------------------------------------------ Build(ParseResult) / 整链

void TestParseToBuild() {
    std::atomic<uint64_t> fired{0};
    const ActionTable actions = TwoRuleActions(&fired);
    const Supervisor::Options options = FastOptions();

    // 行号写死在字符串里，才能断言"错误指向哪一行"。
    const std::string text =
        "channel points {\n"                // 1
        "    payload_bytes: 262144\n"       // 2
        "    delivery: queue\n"             // 3
        "}\n"                               // 4
        "\n"                                // 5
        "degradation perception.fatal {\n"  // 6
        "    from: normal\n"                // 7
        "    to: degraded\n"                // 8
        "    confirm_ms: 200\n"             // 9
        "    action: limit\n"               // 10
        "}\n";                              // 11

    // ① 解析期只保证语法与键齐备，值的形式留给配置层。
    const keel::config::ParseResult parsed = keel::config::Parse(text);
    CHECK(parsed.ok);
    CHECK_EQ(parsed.degradations.size(), 1);
    if (!parsed.degradations.empty()) {
        const DegradationSpec& spec = parsed.degradations[0];
        CHECK_STR(spec.name, "perception.fatal");
        CHECK_STR(spec.from, "normal");
        CHECK_STR(spec.to, "degraded");
        CHECK_STR(spec.action, "limit");
        CHECK_EQ(spec.confirm_ms, 200);
        CHECK_EQ(spec.line, 6);
        CHECK_EQ(spec.from_line, 7);
        CHECK_EQ(spec.to_line, 8);
        CHECK_EQ(spec.confirm_ms_line, 9);
        CHECK_EQ(spec.action_line, 10);
    }

    // ② 整链：解析通过 -> Build 通过 -> Supervisor 里有一条规则。
    {
        const Result built = keel::supcfg::Build(parsed, actions, {}, options);
        CHECK(built.ok);
        CHECK(built.supervisor != nullptr);
        if (built.supervisor) {
            CHECK_EQ(built.supervisor->rule_count(), 1);
        }
        CHECK_EQ(built.rules.size(), 1);
        CHECK_EQ(built.rules[0].confirm_ns, 200ull * 1000 * 1000);
    }

    // ③ "语法对、语义错"：解析器放行，配置层在 Build 期拒绝——这正是分层的意义。
    {
        const std::string zero_window =
            "channel c {\n"
            "    payload_bytes: 8\n"
            "    delivery: queue\n"
            "}\n"
            "degradation perception.fatal {\n"
            "    from: normal\n"
            "    to: degraded\n"
            "    confirm_ms: 0\n"
            "    action: limit\n"
            "}\n";
        const keel::config::ParseResult accepted = keel::config::Parse(zero_window);
        CHECK(accepted.ok);  // 0 是合法整数，解析器不管它的语义
        const Result built = keel::supcfg::Build(accepted, actions, {}, options);
        CHECK(!built.ok);
        CHECK(!built.supervisor);
        CHECK_EQ(built.errors.size(), 1);
        CHECK_EQ(ErrorLineWith(built, "confirm_ms=0"), 8);
    }

    // ④ 解析失败：Build(ParseResult) 原样透传解析器的错误，一条都不改、不构造。
    {
        const keel::config::ParseResult broken = keel::config::Parse("channel half {\n");
        CHECK(!broken.ok);
        CHECK(!broken.errors.empty());
        const Result built = keel::supcfg::Build(broken, actions, {}, options);
        CHECK(!built.ok);
        CHECK(!built.supervisor);
        CHECK_EQ(built.errors.size(), broken.errors.size());
        if (!built.errors.empty() && !broken.errors.empty()) {
            CHECK_STR(built.errors[0].message, broken.errors[0].message);
            CHECK_EQ(built.errors[0].line, broken.errors[0].line);
        }
    }

    // ⑤ 内部约定兜底：ok == false 却没有任何错误时，也要给一条说得清的错误，
    //    而不是返回一个"失败了但没有原因"的结果。
    {
        keel::config::ParseResult empty_failure;
        empty_failure.ok = false;
        const Result built = keel::supcfg::Build(empty_failure, actions, {}, options);
        CHECK(!built.ok);
        CHECK_EQ(built.errors.size(), 1);
        CHECK(Contains(ErrorTextWith(built, "没有给出任何错误信息"), "解析失败"));
        CHECK(!built.supervisor);
    }
}

// ------------------------------------------------------------------ FindRecoveryRule

void TestFindRecoveryRule() {
    std::atomic<uint64_t> fired{0};
    const Result built =
        keel::supcfg::Build(TwoRuleSpecs(), TwoRuleActions(&fired), {}, FastOptions());
    CHECK(built.ok);
    CHECK_EQ(built.rules.size(), 2);

    // 离开 degraded（向更轻的方向）时该执行 back_off。
    const Rule* recovery = keel::supcfg::FindRecoveryRule(built.rules, Level::kDegraded);
    CHECK(recovery != nullptr);
    if (recovery != nullptr) {
        CHECK_STR(recovery->trigger, "perception.recovered");
        CHECK_STR(recovery->action, "back_off");
        CHECK(recovery->is_recovery());
    }

    // 降级规则不是恢复规则：从 normal 出发没有恢复动作。
    CHECK(keel::supcfg::FindRecoveryRule(built.rules, Level::kNormal) == nullptr);
    CHECK(keel::supcfg::FindRecoveryRule(built.rules, Level::kSafeStop) == nullptr);
    CHECK(keel::supcfg::FindRecoveryRule(built.rules, Level::kEmergency) == nullptr);

    // 空规则表不崩。
    const std::vector<Rule> empty;
    CHECK(keel::supcfg::FindRecoveryRule(empty, Level::kNormal) == nullptr);
}

}  // namespace

int main() {
    TestParseLevelName();
    TestActionTable();
    TestValidateAccepts();
    TestValidateRejects();
    TestBuild();
    TestParseToBuild();
    TestFindRecoveryRule();

    std::printf("\n=== supervisor_config_test: %d checks, %d failures ===\n", g_checks, g_failures);
    return g_failures == 0 ? 0 : 1;
}
