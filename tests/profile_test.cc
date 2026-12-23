// profile_test.cc —— 部署 profile（同一份图、多套部署）的回归测试。
//
// 覆盖（对应 docs/60-profiles.md 的 §2–§7）：
//   1. 一份图 + 2 个 profile：各自 Validate 通过，且生成的图确实不同（周期/executor）；
//      基础图本身不被修改（每次 Create 都是独立的副本）；
//   2. profile 不存在：错误列出所有可用名字与行号；没有 profiles 块：专门的错误码；
//   3. 白名单外的字段：delivery / payload_bytes / process / inputs 全部拒绝，
//      错误里带行号与白名单；
//   4. override 破坏不变量：周期改到 CPU 超载、改成 0、LET 抖动改到历史深度不足
//      —— 覆盖后重跑 Validate 必须失败，且错误指明 profile 名与底层 E_* 码；
//   5. overrides() 审计：from/to、from == to、空 overrides、executor、警告透传；
//   6. 没有 profiles 块时行为与现在一致（空名字 Create == ParseDeploymentYaml）；
//   7. 形状与语法边界：overrides 的 {} / 空值 / [] 等价、一次报全多条错误、
//      值类型、键格式、组件不存在、executor 引用、Names() 只做语法解析。
//
// 退出码 0 表示全部通过。

#include "keel/profile.h"

#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <vector>

namespace {

using keel::Profile;
using keel::deploy::Diagnostic;
using keel::deploy::GraphSpec;
using keel::deploy::HasError;
using keel::deploy::Validate;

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

#define CHECK(expr) Check((expr), #expr, __LINE__)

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

/// 组件周期；组件不存在时返回 -1（测试里用不到"合法负数周期"）。
double PeriodOf(const GraphSpec& graph, const std::string& name) {
    for (const keel::deploy::ComponentSpec& component : graph.components) {
        if (component.name == name) {
            return component.period_ms;
        }
    }
    return -1.0;
}

size_t CountWarnings(const std::vector<Diagnostic>& diagnostics) {
    size_t warnings = 0;
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.level == Diagnostic::Level::kWarning) {
            ++warnings;
        }
    }
    return warnings;
}

/// 组件绑到的执行器名；没绑返回空串（不用 map::at：测试里不抛异常）。
std::string BoundExecutor(const GraphSpec& graph, const std::string& component) {
    const auto found = graph.component_executor.find(component);
    return found == graph.component_executor.end() ? std::string() : found->second;
}

/// Create 必须成功；失败时打印完整的 *error（错误信息本身就是被测产品）。
std::optional<Profile> CreateOk(const std::string& text, const char* name, int line) {
    std::string error;
    std::optional<Profile> profile = Profile::Create(text.c_str(), name, &error);
    ++g_checks;
    if (!profile.has_value()) {
        Fail(__FILE__, line, "期望 Create 成功，实际失败：\n" + error);
    }
    return profile;
}

/// Create 必须失败，且错误里出现 code；返回错误正文供继续断言。
std::string CreateError(const std::string& text, const char* name, const std::string& code,
                        int line) {
    std::string error;
    std::optional<Profile> profile = Profile::Create(text.c_str(), name, &error);
    ++g_checks;
    if (profile.has_value()) {
        Fail(__FILE__, line, "期望 Create 失败（" + code + "），实际成功");
        return error;
    }
    ++g_checks;
    if (!Contains(error, code)) {
        Fail(__FILE__, line, "期望错误码 " + code + "，实际错误：\n" + error);
    }
    return error;
}

// ---------------------------------------------------------------- 夹具

/// 两个组件的正式夹具：points(queue) -> detector，detector -> objects。
/// objects 没有订阅者，所以基础图自带一条 W_CHANNEL_UNCONSUMED 警告——审计要能
/// 把覆盖后的警告状态如实带出来，所以这里故意不消掉它。
std::string TwoProfilesText() {
    return JoinLines({
        "version: 1",                       // 1
        "channels:",                        // 2
        "  - name: points",                 // 3
        "    payload_bytes: 64",            // 4
        "    delivery: queue",              // 5
        "    history: 2",                   // 6
        "  - name: objects",                // 7
        "    payload_bytes: 64",            // 8
        "    delivery: latest",             // 9
        "components:",                      // 10
        "  - name: lidar",                  // 11
        "    process: perception",          // 12
        "    period_ms: 20",                // 13
        "    wcet_us: 2000",                // 14
        "    outputs: [points]",            // 15
        "  - name: detector",               // 16
        "    process: perception",          // 17
        "    period_ms: 20",                // 18
        "    wcet_us: 4000",                // 19
        "    inputs: [points]",             // 20
        "    outputs: [objects]",           // 21
        "profiles:",                        // 22
        "  dev:",                           // 23
        "    executor: dev_exec",           // 24
        "    overrides:",                   // 25
        "      detector.period_ms: 50",     // 26
        "  prod:",                          // 27
        "    executor: prod_exec",          // 28
        "    overrides: {}",                // 29
    });
}

/// 与 TwoProfilesText 完全相同，只是没有 profiles 块（向后兼容对照）。
std::string NoProfilesText() {
    return JoinLines({
        "version: 1",
        "channels:",
        "  - name: points",
        "    payload_bytes: 64",
        "    delivery: queue",
        "    history: 2",
        "  - name: objects",
        "    payload_bytes: 64",
        "    delivery: latest",
        "components:",
        "  - name: lidar",
        "    process: perception",
        "    period_ms: 20",
        "    wcet_us: 2000",
        "    outputs: [points]",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    wcet_us: 4000",
        "    inputs: [points]",
        "    outputs: [objects]",
    });
}

/// 只够跑一条 override 的最小合法图；`override_lines` 会被拼在 overrides 下面。
/// 第 14 行是第一条 override（测试按行号断言错误定位）。
std::string MinimalText(const std::string& profile_name,
                        std::initializer_list<const char*> override_lines) {
    std::vector<const char*> lines = {
        "version: 1",             // 1
        "channels:",              // 2
        "  - name: a",            // 3
        "    payload_bytes: 8",   // 4
        "    delivery: latest",   // 5
        "components:",            // 6
        "  - name: c",            // 7
        "    process: p",         // 8
        "    period_ms: 20",      // 9
        "    wcet_us: 4000",      // 10
        "    outputs: [a]",       // 11
        "profiles:",              // 12
    };
    std::string text;
    for (const char* line : lines) {
        text += line;
        text += '\n';
    }
    text += "  " + profile_name + ":\n";      // 13
    text += "    overrides:\n";               // 14 之前：形状行
    for (const char* line : override_lines) {
        text += "      ";
        text += line;
        text += '\n';
    }
    return text;
}

// ---------------------------------------------------------------- 1. 两套部署

void TestTwoProfiles() {
    const std::string text = TwoProfilesText();

    // 基础图必须自己合法（否则 Create 会把基础图的账算到 profile 头上）。
    GraphSpec base;
    std::vector<keel::yaml::ParseError> errors;
    CHECK(keel::yaml::ParseDeploymentYaml(text, &base, &errors));
    CHECK(!HasError(Validate(base)));
    CHECK(PeriodOf(base, "detector") == 20.0);

    const std::optional<Profile> dev = CreateOk(text, "dev", __LINE__);
    const std::optional<Profile> prod = CreateOk(text, "prod", __LINE__);
    if (!dev.has_value() || !prod.has_value()) {
        return;
    }

    // 各自重新校验通过（error 级为空）。
    CHECK(!HasError(Validate(dev->graph())));
    CHECK(!HasError(Validate(prod->graph())));
    // 两份图确实不同：周期与 executor 都不同——这正是"同一份图，多种部署"。
    CHECK(PeriodOf(dev->graph(), "detector") == 50.0);
    CHECK(PeriodOf(prod->graph(), "detector") == 20.0);
    CHECK(dev->executor() == "dev_exec");
    CHECK(prod->executor() == "prod_exec");
    CHECK(dev->name() == "dev");
    CHECK(dev->overrides().size() == 1);
    CHECK(prod->overrides().empty());
    // 只有 detector 被改，别的组件保持基础值。
    CHECK(PeriodOf(dev->graph(), "lidar") == 20.0);
    CHECK(dev->graph().channels.size() == base.channels.size());
    // 每次 Create 都是独立副本：基础图没被改。
    CHECK(PeriodOf(base, "detector") == 20.0);
    // 覆盖后的 warning 与原图一致（objects 没人订阅）。
    CHECK(CountWarnings(dev->diagnostics()) == 1);
    CHECK(CountWarnings(prod->diagnostics()) == 1);
}

// ---------------------------------------------------------------- 2. 选不中 profile

void TestUnknownProfile() {
    const std::string text = TwoProfilesText();
    const std::string error = CreateError(text, "staging", "E_PROFILE_UNKNOWN", __LINE__);
    // 必须列出所有可用名字，并带行号（部署时"到底有哪些"是第一个问题）。
    CHECK(Contains(error, "dev"));
    CHECK(Contains(error, "prod"));
    CHECK(Contains(error, "第 23 行"));
    CHECK(Contains(error, "第 27 行"));
    CHECK(Contains(error, "大小写敏感"));

    // 大小写不同也算不存在（不做模糊匹配）。
    CreateError(text, "DEV", "E_PROFILE_UNKNOWN", __LINE__);

    // 文档里根本没有 profiles 块：单独的错误码，而不是"名字不存在"。
    const std::string none =
        CreateError(NoProfilesText(), "dev", "E_PROFILE_NO_PROFILES", __LINE__);
    CHECK(Contains(none, "profiles"));

    // Names() 只做语法解析：图里有语义错误也能列名字。
    std::string names_error;
    const std::vector<std::string> names = Profile::Names(text.c_str(), &names_error);
    CHECK(names_error.empty());
    CHECK(names.size() == 2);
    if (names.size() == 2) {
        CHECK(names[0] == "dev");
        CHECK(names[1] == "prod");
    }
    CHECK(Profile::Names(NoProfilesText().c_str(), nullptr).empty());

    // 语法错的文件：Names 报 E_PROFILE_YAML，Create 报 E_PROFILE_YAML 并带行号。
    const std::string broken = JoinLines({
        "version: 1",
        "channels:",
        "\t- name: a",
    });
    std::string broken_error;
    CHECK(Profile::Names(broken.c_str(), &broken_error).empty());
    CHECK(Contains(broken_error, "E_PROFILE_YAML"));
    const std::string create_error = CreateError(broken, "dev", "E_PROFILE_YAML", __LINE__);
    CHECK(Contains(create_error, "第 3 行"));

    // 空指针参数。
    std::string null_error;
    CHECK(!Profile::Create(nullptr, "dev", &null_error).has_value());
    CHECK(Contains(null_error, "E_PROFILE_BAD_ARGUMENT"));
    // error 指针可以为 nullptr（不强制调用方接收错误文本）。
    CHECK(!Profile::Create(text.c_str(), "staging", nullptr).has_value());
}

// ---------------------------------------------------------------- 3. 白名单

void TestWhitelist() {
    // 三项白名单字段都能改。
    for (const char* field : {"period_ms", "wcet_us", "jitter_bound_ms"}) {
        const std::string text = MinimalText("dev", {});
        std::string with_override = text;
        with_override += "      c.";
        with_override += field;
        with_override += ": 5\n";
        const std::optional<Profile> profile = CreateOk(with_override, "dev", __LINE__);
        if (!profile.has_value()) {
            continue;
        }
        CHECK(profile->overrides().size() == 1);
        if (profile->overrides().size() == 1) {
            CHECK(profile->overrides()[0].component == "c");
            CHECK(profile->overrides()[0].field == std::string(field));
            CHECK(profile->overrides()[0].to == "5");
        }
    }

    // 白名单之外：通道字段 + 组件结构字段。全部拒绝，且错误里带行号与白名单。
    for (const char* key : {"c.delivery", "c.payload_bytes", "c.process", "c.inputs", "c.name",
                            "a.payload_bytes", "c.let"}) {
        std::string text = MinimalText("dev", {});
        text += "      ";
        text += key;
        text += ": 1\n";
        // 15 行：MinimalText 的 13 行 + overrides 一条 = 第 15 行才怪；
        // 实际行号见下面的显式断言，这里只钉错误码与字段名。
        const std::string error = CreateError(text, "dev", "E_PROFILE_FIELD_NOT_ALLOWED", __LINE__);
        CHECK(Contains(error, key));
        CHECK(Contains(error, "period_ms"));
        CHECK(Contains(error, "docs/60-profiles.md"));
    }

    // 行号必须精确指向写错的那一行。MinimalText 的第 15 行是第一条 override。
    std::string text = MinimalText("dev", {});
    text += "      c.delivery: queue\n";
    const std::string error = CreateError(text, "dev", "E_PROFILE_FIELD_NOT_ALLOWED", __LINE__);
    CHECK(Contains(error, "第 15 行"));

    // 键格式：没有点、点开头、点结尾。
    for (const char* key : {"detector", ".period_ms", "detector."}) {
        std::string bad = MinimalText("dev", {});
        bad += "      ";
        bad += key;
        bad += ": 5\n";
        CreateError(bad, "dev", "E_PROFILE_BAD_KEY", __LINE__);
    }

    // 组件不存在：列出可用组件。
    std::string unknown = MinimalText("dev", {});
    unknown += "      nosuch.period_ms: 5\n";
    const std::string unknown_error =
        CreateError(unknown, "dev", "E_PROFILE_UNKNOWN_COMPONENT", __LINE__);
    CHECK(Contains(unknown_error, "nosuch"));
    CHECK(Contains(unknown_error, "可用的组件：c"));

    // 组件名里允许有 '.'：按最后一个点拆分。
    std::string dotted = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: latest",
        "components:",
        "  - name: perception.detector",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 4000",
        "    outputs: [a]",
        "profiles:",
        "  dev:",
        "    overrides:",
        "      perception.detector.period_ms: 40",
    });
    const std::optional<Profile> dotted_profile = CreateOk(dotted, "dev", __LINE__);
    if (dotted_profile.has_value()) {
        CHECK(dotted_profile->overrides().size() == 1);
        if (dotted_profile->overrides().size() == 1) {
            CHECK(dotted_profile->overrides()[0].component == "perception.detector");
            CHECK(dotted_profile->overrides()[0].field == "period_ms");
        }
        CHECK(PeriodOf(dotted_profile->graph(), "perception.detector") == 40.0);
    }

    // 值必须是数字：字符串 "5" 不隐式转换（YAML 的引号是"我要字符串"的信号）。
    std::string quoted = MinimalText("dev", {});
    quoted += "      c.period_ms: \"5\"\n";
    const std::string value_error = CreateError(quoted, "dev", "E_PROFILE_BAD_VALUE", __LINE__);
    CHECK(Contains(value_error, "期望数字"));
    CHECK(Contains(value_error, "字符串"));
    CHECK(Contains(value_error, "第 15 行"));

    // 布尔、空值同样拒绝。
    std::string boolean = MinimalText("dev", {});
    boolean += "      c.period_ms: true\n";
    CreateError(boolean, "dev", "E_PROFILE_BAD_VALUE", __LINE__);
    std::string null_value = MinimalText("dev", {});
    null_value += "      c.period_ms:\n";
    CreateError(null_value, "dev", "E_PROFILE_BAD_VALUE", __LINE__);

    // 一次报全：两条坏 override 一起出现，两条错误都要在。
    std::string two = MinimalText("dev", {});
    two += "      c.delivery: queue\n";
    two += "      nosuch.period_ms: 5\n";
    const std::string both = CreateError(two, "dev", "E_PROFILE_FIELD_NOT_ALLOWED", __LINE__);
    CHECK(Contains(both, "E_PROFILE_UNKNOWN_COMPONENT"));
}

// ---------------------------------------------------------------- 4. 覆盖破坏不变量

void TestInvariantBroken() {
    // (a) 周期改小 -> 单核利用率超阈值（E_CPU_OVERRUN）。
    //     wcet 4000 us / period 4 ms = 100%，超过默认 90%。
    std::string overrun = MinimalText("fast", {});
    overrun += "      c.period_ms: 4\n";
    const std::string overrun_error =
        CreateError(overrun, "fast", "E_PROFILE_INVALID_GRAPH", __LINE__);
    CHECK(Contains(overrun_error, "fast"));
    CHECK(Contains(overrun_error, "E_CPU_OVERRUN"));
    CHECK(Contains(overrun_error, "c.period_ms: 20 -> 4"));
    // 覆盖后的图确实没通过：错误的来源是 Validate，而不是 Create 自己编的。
    CHECK(Contains(overrun_error, "deploy::Validate"));

    // (b) 周期改成 0 -> E_INVALID_TIMING（同一个入口，不同的不变量）。
    std::string zero = MinimalText("broken", {});
    zero += "      c.period_ms: 0\n";
    const std::string zero_error = CreateError(zero, "broken", "E_PROFILE_INVALID_GRAPH", __LINE__);
    CHECK(Contains(zero_error, "E_INVALID_TIMING"));

    // (c) LET 抖动改大 -> 历史深度不足（E_LET_HISTORY_TOO_SHALLOW）。
    //     源周期 10 ms、jitter 2 ms -> depth_min = 2，history 2 刚好够；
    //     jitter 改成 30 ms -> depth_min = 4 > 2，读不到该读的旧帧。
    const std::string let_text = JoinLines({
        "version: 1",
        "channels:",
        "  - name: points",
        "    payload_bytes: 64",
        "    delivery: queue",
        "    history: 2",
        "components:",
        "  - name: lidar",
        "    process: perception",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "    outputs: [points]",
        "  - name: tracker",
        "    process: perception",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "    let: true",
        "    jitter_bound_ms: 2",
        "    inputs: [points]",
        "profiles:",
        "  jittery:",
        "    overrides:",
        "      tracker.jitter_bound_ms: 30",
    });
    // 先确认这套图本身是合法的（history=2 恰好满足 depth_min=2）。
    GraphSpec let_base;
    std::vector<keel::yaml::ParseError> errors;
    CHECK(keel::yaml::ParseDeploymentYaml(let_text, &let_base, &errors));
    CHECK(!HasError(Validate(let_base)));
    const std::string let_error =
        CreateError(let_text, "jittery", "E_PROFILE_INVALID_GRAPH", __LINE__);
    CHECK(Contains(let_error, "E_LET_HISTORY_TOO_SHALLOW"));
    CHECK(Contains(let_error, "jittery"));
    CHECK(Contains(let_error, "tracker.jitter_bound_ms: 2 -> 30"));

    // (d) 基础图本身不合法：报 E_PROFILE_BASE_INVALID，不把账算到 profile 头上。
    const std::string base_bad = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: latest",
        "components:",
        "  - name: c1",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 1000",
        "    outputs: [a]",
        "  - name: c2",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 1000",
        "    outputs: [a]",
        "profiles:",
        "  dev:",
        "    overrides:",
        "      c1.period_ms: 40",
    });
    const std::string base_error = CreateError(base_bad, "dev", "E_PROFILE_BASE_INVALID", __LINE__);
    CHECK(!Contains(base_error, "E_PROFILE_INVALID_GRAPH"));
    CHECK(Contains(base_error, "E_MULTI_PUBLISHER"));
}

// ---------------------------------------------------------------- 5. 审计

void TestAudit() {
    const std::optional<Profile> dev = CreateOk(TwoProfilesText(), "dev", __LINE__);
    if (!dev.has_value()) {
        return;
    }
    // 把审计文本原样打出来：docs/60-profiles.md §5 的样例取自这段输出，
    // 任何人跑一次测试就能核对文档没有漂。
    std::printf("---- Audit() 原样输出 ----\n%s----\n", dev->Audit().c_str());
    const std::string audit = dev->Audit();
    CHECK(Contains(audit, "profile \"dev\""));
    CHECK(Contains(audit, "第 23 行声明"));
    CHECK(Contains(audit, "executor: \"dev_exec\""));
    CHECK(Contains(audit, "覆盖 1 处"));
    CHECK(Contains(audit, "detector.period_ms: 20 -> 50"));
    CHECK(Contains(audit, "0 error，1 warning"));
    CHECK(Contains(audit, "W_CHANNEL_UNCONSUMED"));
    // 审计里不能出现没被写过的组件（误报会直接误导事故排查）。
    CHECK(!Contains(audit, "lidar.period_ms"));

    // overrides() 的逐字段内容：component / field / from / to。
    CHECK(dev->overrides().size() == 1);
    if (dev->overrides().size() == 1) {
        const Profile::Override& entry = dev->overrides()[0];
        CHECK(entry.component == "detector");
        CHECK(entry.field == "period_ms");
        CHECK(entry.from == "20");  // 紧凑文本形式：20.0 打成 "20"
        CHECK(entry.to == "50");
    }

    // 没有 overrides 的 profile：审计要说"与基础图逐字段相同"。
    const std::optional<Profile> prod = CreateOk(TwoProfilesText(), "prod", __LINE__);
    if (prod.has_value()) {
        const std::string prod_audit = prod->Audit();
        CHECK(Contains(prod_audit, "没有应用任何 override"));
        CHECK(Contains(prod_audit, "executor: \"prod_exec\""));
        CHECK(prod_audit.find("->") == std::string::npos);
    }

    // 显式写了但值没变（from == to）：审计必须标出来，不能假装改过了。
    const std::string same = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: latest",
        "components:",
        "  - name: c",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 4000",
        "    outputs: [a]",
        "profiles:",
        "  noop:",
        "    overrides:",
        "      c.period_ms: 20",
    });
    const std::optional<Profile> noop = CreateOk(same, "noop", __LINE__);
    if (noop.has_value()) {
        CHECK(noop->overrides().size() == 1);
        CHECK(Contains(noop->Audit(), "c.period_ms: 20 -> 20（与基础图相同，无实际变化）"));
    }

    // 基础图（空名字）的审计：说清"没有选 profile"，不冒充某个 profile。
    const std::optional<Profile> base = CreateOk(TwoProfilesText(), "", __LINE__);
    if (base.has_value()) {
        const std::string base_audit = base->Audit();
        CHECK(Contains(base_audit, "基础图（没有选 profile）"));
        CHECK(Contains(base_audit, "deploy::Validate：0 error，1 warning"));
    }
}

// ---------------------------------------------------------------- 6. 向后兼容

void TestBackwardCompatible() {
    const std::string text = NoProfilesText();

    // 解析器行为不变：没有 profiles 块的文档照旧解析成功、Validate 通过。
    GraphSpec parsed;
    std::vector<keel::yaml::ParseError> errors;
    CHECK(keel::yaml::ParseDeploymentYaml(text, &parsed, &errors));
    CHECK(errors.empty());
    CHECK(!HasError(Validate(parsed)));

    // 空名字 = 不带 profile 加载：图与 ParseDeploymentYaml 的结果一致。
    const std::optional<Profile> base = CreateOk(text, "", __LINE__);
    const std::optional<Profile> null_name = CreateOk(text, nullptr, __LINE__);
    if (base.has_value() && null_name.has_value()) {
        CHECK(base->name().empty());
        CHECK(base->overrides().empty());
        CHECK(base->executor().empty());
        CHECK(base->graph().components.size() == parsed.components.size());
        CHECK(base->graph().channels.size() == parsed.channels.size());
        CHECK(PeriodOf(base->graph(), "detector") == PeriodOf(parsed, "detector"));
        // 诊断也逐字相同（同一个 Validate、同一份图）。
        CHECK(keel::deploy::Format(Validate(base->graph())) ==
              keel::deploy::Format(Validate(parsed)));
        // nullptr 与 "" 同义。
        CHECK(null_name->graph().components.size() == base->graph().components.size());
    }

    // 文档没有任何 profiles 块时也不许凭空造出一条覆盖。
    if (base.has_value()) {
        CHECK(base->Audit().find("->") == std::string::npos);
    }
}

// ---------------------------------------------------------------- 7. 形状边界

void TestShapes() {
    // overrides 的三种"空"写法等价：省略、空值、{} / []。
    const std::string header = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: latest",
        "components:",
        "  - name: c",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 4000",
        "    outputs: [a]",
        "profiles:",
        "  dev:",
    });
    const std::string variants[] = {
        header + "    executor: dev_exec\n",
        header + "    executor: dev_exec\n    overrides:\n",
        header + "    executor: dev_exec\n    overrides: {}\n",
        header + "    executor: dev_exec\n    overrides: []\n",
    };
    for (const std::string& text : variants) {
        const std::optional<Profile> profile = CreateOk(text, "dev", __LINE__);
        if (!profile.has_value()) {
            continue;
        }
        CHECK(profile->overrides().empty());
        CHECK(profile->executor() == "dev_exec");
        CHECK(profile->graph().components.size() == 1);
    }

    // profiles 必须是映射；profile 必须是映射；overrides 必须是映射。
    CreateError(JoinLines({"version: 1", "profiles: []"}), "dev", "E_PROFILE_YAML", __LINE__);
    CreateError(JoinLines({"version: 1", "profiles:", "  dev: []"}), "dev", "E_PROFILE_YAML",
                __LINE__);
    CreateError(JoinLines({"version: 1", "profiles:", "  dev:", "    overrides: [1]"}),
                "dev", "E_PROFILE_YAML", __LINE__);

    // 未知的 profile 键（比如把 overrides 拼成 override）：报错，不静默忽略。
    const std::string typo = JoinLines({
        "version: 1",
        "profiles:",
        "  dev:",
        "    override:",
        "      c.period_ms: 40",
    });
    const std::string typo_error = CreateError(typo, "dev", "E_PROFILE_YAML", __LINE__);
    CHECK(Contains(typo_error, "未知的键"));
    CHECK(Contains(typo_error, "overrides"));

    // override 的值不能是容器（形状层就该拦住，不必等到类型检查）。
    const std::string nested = JoinLines({
        "version: 1",
        "profiles:",
        "  dev:",
        "    overrides:",
        "      c.period_ms:",
        "        - 40",
    });
    const std::string nested_error = CreateError(nested, "dev", "E_PROFILE_YAML", __LINE__);
    CHECK(Contains(nested_error, "期望标量值"));

    // executor 引用：executors 块不存在时不做校验（不误报）……
    const std::string free_standing = header + "    executor: any_name\n";
    const std::optional<Profile> free_profile = CreateOk(free_standing, "dev", __LINE__);
    if (free_profile.has_value()) {
        CHECK(free_profile->executor() == "any_name");
    }
}

// ---------------------------------------------------------------- 8. 执行器物化

/// 手工构造的图：两个组件、两个执行器，用来单测 ApplyExecutor。
///
/// 为什么不走 YAML：`executors:` 块的解析属于部署层（`ExecutorSpec`），本文件
/// 只消费 `GraphSpec::executors`；单测直接构造图，就不会被"YAML 分支还没落地"
/// 挡住，也不会在对方改动时变红。
GraphSpec ExecutorFixture() {
    GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = "a";
    channel.payload_bytes = 8;
    channel.delivery = keel::deploy::Delivery::kLatest;
    graph.channels.push_back(channel);

    keel::deploy::ComponentSpec lidar;
    lidar.name = "lidar";
    lidar.process = "p";
    lidar.period_ms = 20.0;
    lidar.wcet_us = 1000.0;
    lidar.outputs = {"a"};
    graph.components.push_back(lidar);

    keel::deploy::ComponentSpec detector;
    detector.name = "detector";
    detector.process = "p";
    detector.period_ms = 20.0;
    detector.wcet_us = 1000.0;
    detector.inputs = {"a"};
    graph.components.push_back(detector);

    keel::deploy::ExecutorSpec dev;
    dev.name = "dev_exec";
    dev.type = "thread";
    dev.policy = "other";
    graph.executors.push_back(dev);

    keel::deploy::ExecutorSpec prod;
    prod.name = "prod_exec";
    prod.type = "isolated";
    // 写成 assign 而不是 `prod.cores = {3};`：GCC 13.3 在 -O2 + -fsanitize=address,undefined
    // 下内联 vector::operator=(initializer_list) 会误报
    //   error: __builtin_memmove ... forming offset 4 is out of the bounds [0, 4]
    //          of object with type 'const int [1]' [-Werror=array-bounds=]
    // -Werror 把它变成编译错误，ASan+UBSan 构建直接编不过（TSan / 普通构建不受影响）。
    // 运行期 ASan 对两种写法都零报告，语义相同；见 docs/73-sanitizers-round2.md §3。
    prod.cores.assign(1, 3);
    prod.policy = "fifo";
    prod.priority = 80;
    graph.executors.push_back(prod);
    return graph;
}

void TestExecutorBinding() {
    using keel::profile_detail::ApplyExecutor;

    // (a) 默认执行器：没有显式映射的组件全部绑过去。
    GraphSpec graph = ExecutorFixture();
    std::vector<Profile::Override> overrides;
    std::vector<Diagnostic> warnings;
    std::string error;
    CHECK(ApplyExecutor(&graph, "dev_exec", "profile \"dev\" ", &overrides, &warnings, &error));
    CHECK(error.empty());
    CHECK(warnings.empty());
    CHECK(graph.component_executor.size() == 2);
    CHECK(graph.component_executor["lidar"] == "dev_exec");
    CHECK(graph.component_executor["detector"] == "dev_exec");
    // executors 不裁剪：没被引用的 prod_exec 留着，由 Validate 发 W_EXECUTOR_UNUSED。
    // 裁剪不会省预算（ExecutorStackBytes 按引用计数算，count==0 跳过），却会把
    // "声明了但这次没用到"抹成"根本没声明"。
    CHECK(graph.executors.size() == 2);
    CHECK(overrides.size() == 2);
    if (overrides.size() == 2) {
        CHECK(overrides[0].component == "lidar");
        CHECK(overrides[0].field == "executor");
        CHECK(overrides[0].to == "dev_exec");
        CHECK(!overrides[0].from.empty());
    }
    CHECK(!HasError(Validate(graph)));

    // (b) 显式逐组件映射优先：detector 已经绑到 prod_exec，profile 只补 lidar。
    GraphSpec mixed = ExecutorFixture();
    mixed.component_executor["detector"] = "prod_exec";
    std::vector<Profile::Override> mixed_overrides;
    std::vector<Diagnostic> mixed_warnings;
    std::string mixed_error;
    CHECK(ApplyExecutor(&mixed, "dev_exec", "profile \"dev\" ", &mixed_overrides, &mixed_warnings,
                        &mixed_error));
    CHECK(mixed.component_executor["detector"] == "prod_exec");
    CHECK(mixed.component_executor["lidar"] == "dev_exec");
    CHECK(mixed.executors.size() == 2);
    CHECK(mixed_overrides.size() == 1);
    CHECK(!HasError(Validate(mixed)));

    // (c) 名字拼错：拦住并列出可用执行器（后果是"生产悄悄用默认策略跑"）。
    GraphSpec typo = ExecutorFixture();
    std::vector<Profile::Override> typo_overrides;
    std::vector<Diagnostic> typo_warnings;
    std::string typo_error;
    CHECK(!ApplyExecutor(&typo, "prodexec", "profile \"prod\" ", &typo_overrides, &typo_warnings,
                         &typo_error));
    CHECK(Contains(typo_error, "E_PROFILE_UNKNOWN_EXECUTOR"));
    CHECK(Contains(typo_error, "dev_exec"));
    CHECK(Contains(typo_error, "prod_exec"));
    CHECK(typo.component_executor.empty());  // 失败不留半成品

    // (d) 所有组件都显式映射：profile 的 executor 没生效 -> 警告，但不阻断。
    GraphSpec full = ExecutorFixture();
    full.component_executor["lidar"] = "prod_exec";
    full.component_executor["detector"] = "prod_exec";
    std::vector<Profile::Override> full_overrides;
    std::vector<Diagnostic> full_warnings;
    std::string full_error;
    CHECK(ApplyExecutor(&full, "dev_exec", "profile \"dev\" ", &full_overrides, &full_warnings,
                        &full_error));
    CHECK(full_overrides.empty());
    CHECK(full_warnings.size() == 1);
    if (full_warnings.size() == 1) {
        CHECK(full_warnings[0].code == "W_PROFILE_EXECUTOR_UNUSED");
        CHECK(full_warnings[0].level == Diagnostic::Level::kWarning);
    }
    CHECK(full.executors.size() == 2);  // 声明过的都留着（dev_exec 没人引用 -> 警告）

    // (e) 图里没有 executors 块：只透传名字，不物化、不报错（向后兼容）。
    GraphSpec bare = ExecutorFixture();
    bare.executors.clear();
    std::vector<Profile::Override> bare_overrides;
    std::vector<Diagnostic> bare_warnings;
    std::string bare_error;
    CHECK(ApplyExecutor(&bare, "dev_exec", "profile \"dev\" ", &bare_overrides, &bare_warnings,
                        &bare_error));
    CHECK(bare_error.empty());
    CHECK(bare.component_executor.empty());
    CHECK(bare_overrides.empty());
    CHECK(bare_warnings.empty());
}

// ---------------------------------------------------------------- 9. 执行器端到端

/// 带 `executors:` 块的图：dev = 普通线程不绑核，prod = 独占核 3 + SCHED_FIFO。
std::string ExecutorProfileText() {
    return JoinLines({
        "version: 1",                // 1
        "channels:",                 // 2
        "  - name: a",               // 3
        "    payload_bytes: 8",      // 4
        "    delivery: latest",      // 5
        "components:",               // 6
        "  - name: c",               // 7
        "    process: p",            // 8
        "    period_ms: 20",         // 9
        "    wcet_us: 1000",         // 10
        "    outputs: [a]",          // 11
        "executors:",                // 12
        "  - name: dev_exec",        // 13
        "    type: thread",          // 14
        "    policy: other",         // 15
        "  - name: prod_exec",       // 16
        "    type: isolated",        // 17
        "    cores: [3]",            // 18
        "    policy: fifo",          // 19
        "    priority: 80",          // 20
        "profiles:",                 // 21
        "  dev:",                    // 22
        "    executor: dev_exec",    // 23
        "  prod:",                   // 24
        "    executor: prod_exec",   // 25
        "    overrides:",            // 26
        "      c.period_ms: 10",     // 27
    });
}

void TestExecutorEndToEnd() {
    const std::string text = ExecutorProfileText();

    const std::optional<Profile> dev = CreateOk(text, "dev", __LINE__);
    if (dev.has_value()) {
        // 物化：组件被绑到 profile 的执行器上，装配器不需要知道 profile 存在。
        CHECK(dev->graph().component_executor.size() == 1);
        CHECK(BoundExecutor(dev->graph(), "c") == "dev_exec");
        // 不裁剪：声明过的执行器都留在图里（prod_exec 由 Validate 发 W_EXECUTOR_UNUSED）。
        CHECK(dev->graph().executors.size() == 2);
        // 审计要能说出"哪个组件挪到了哪个执行器"。
        bool saw_executor = false;
        for (const Profile::Override& entry : dev->overrides()) {
            if (entry.component == "c" && entry.field == "executor" && entry.to == "dev_exec") {
                saw_executor = true;
            }
        }
        CHECK(saw_executor);
        CHECK(Contains(dev->Audit(), "c.executor:"));
        CHECK(Contains(dev->Audit(), "dev_exec"));
        CHECK(!HasError(Validate(dev->graph())));
    }

    const std::optional<Profile> prod = CreateOk(text, "prod", __LINE__);
    if (prod.has_value()) {
        CHECK(BoundExecutor(prod->graph(), "c") == "prod_exec");
        CHECK(PeriodOf(prod->graph(), "c") == 10.0);
        CHECK(prod->overrides().size() == 2);  // 1 条 executor 绑定 + 1 条 period_ms
        CHECK(!HasError(Validate(prod->graph())));
    }

    // 拼错执行器名：端到端拦住（这正是 profile 要消灭的事故——生产悄悄用默认策略跑）。
    std::string typo = ExecutorProfileText();
    const std::string wanted = "    executor: dev_exec";
    const size_t at = typo.find(wanted);
    if (at != std::string::npos) {
        typo.replace(at, wanted.size(), "    executor: dev-exe");
    }
    const std::string typo_error = CreateError(typo, "dev", "E_PROFILE_UNKNOWN_EXECUTOR", __LINE__);
    CHECK(Contains(typo_error, "prod_exec"));

    // 显式 component_executor 优先于 profile 的默认执行器。
    std::string explicit_text = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: latest",
        "components:",
        "  - name: c",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 1000",
        "    outputs: [a]",
        "executors:",
        "  - name: dev_exec",
        "  - name: prod_exec",
        "    type: isolated",
        "    cores: [3]",
        "component_executor:",
        "  c: prod_exec",
        "profiles:",
        "  dev:",
        "    executor: dev_exec",
    });
    const std::optional<Profile> explicit_profile = CreateOk(explicit_text, "dev", __LINE__);
    if (explicit_profile.has_value()) {
        CHECK(BoundExecutor(explicit_profile->graph(), "c") == "prod_exec");
        // profile 的 executor 一个组件都没绑上：不阻断，但要有警告。
        bool saw_unused = false;
        for (const Diagnostic& diagnostic : explicit_profile->diagnostics()) {
            if (diagnostic.code == "W_PROFILE_EXECUTOR_UNUSED") {
                saw_unused = true;
            }
        }
        CHECK(saw_unused);
        CHECK(!HasError(Validate(explicit_profile->graph())));
    }
}

// ---------------------------------------------------------------- 10. 覆盖拼接

void TestApplyDetails() {
    // 多条覆盖：按书写顺序应用，互不干扰；同组件不同字段都要落到图上。
    const std::string text = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: queue",
        "    history: 2",
        "components:",
        "  - name: c",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 4000",
        "    outputs: [a]",
        "profiles:",
        "  dev:",
        "    overrides:",
        "      c.period_ms: 40",
        "      c.wcet_us: 2000.5",
    });
    const std::optional<Profile> profile = CreateOk(text, "dev", __LINE__);
    if (!profile.has_value()) {
        return;
    }
    CHECK(profile->overrides().size() == 2);
    const GraphSpec& graph = profile->graph();
    CHECK(PeriodOf(graph, "c") == 40.0);
    if (graph.components.size() == 1) {
        CHECK(graph.components[0].wcet_us == 2000.5);
        CHECK(graph.components[0].process == "p");  // 没被覆盖的字段原样保留
        CHECK(graph.components[0].outputs.size() == 1);
    }
    CHECK(graph.channels.size() == 1);
    if (graph.channels.size() == 1) {
        CHECK(graph.channels[0].payload_bytes == 8);
        CHECK(graph.channels[0].history == 2);
        CHECK(graph.channels[0].delivery == keel::deploy::Delivery::kQueue);
    }
    if (profile->overrides().size() == 2) {
        CHECK(profile->overrides()[1].from == "4000");
        CHECK(profile->overrides()[1].to == "2000.5");
    }
    // 浮点覆盖也要求覆盖后的图合法（2000.5 us / 40 ms = 5%）。
    CHECK(!HasError(Validate(graph)));
}

// ---------------------------------------------------------------- 文档样例

/// 打印 docs/60-profiles.md 引用的诊断原文（手动跑 `./profile_test --dump`）。
///
/// 不放进 ctest：正常路径只断言、不刷屏。文档里的错误样例必须能这样复核——
/// 否则改一句文案，文档就开始骗人。
void DumpSamples() {
    const auto dump = [](const char* label, const std::string& text, const char* profile) {
        std::string error;
        const std::optional<Profile> result = Profile::Create(text.c_str(), profile, &error);
        std::printf("---- %s ----\n%s", label, error.c_str());
        if (result.has_value()) {
            std::printf("（没有失败：profile \"%s\"，%zu 处覆盖）\n", result->name().c_str(),
                        result->overrides().size());
        }
        std::printf("\n");
    };

    std::string audit_error;
    const std::optional<Profile> dev =
        Profile::Create(TwoProfilesText().c_str(), "dev", &audit_error);
    std::printf("---- Audit() ----\n");
    if (dev.has_value()) {
        std::printf("%s", dev->Audit().c_str());
    } else {
        std::printf("%s", audit_error.c_str());
    }
    std::printf("\n");

    dump("E_PROFILE_UNKNOWN", TwoProfilesText(), "staging");
    dump("E_PROFILE_NO_PROFILES", NoProfilesText(), "dev");

    std::string unsupported = MinimalText("dev", {});
    unsupported += "      c.delivery: queue\n";
    dump("E_PROFILE_FIELD_NOT_ALLOWED", unsupported, "dev");

    std::string overrun = MinimalText("fast", {});
    overrun += "      c.period_ms: 4\n";
    dump("E_PROFILE_INVALID_GRAPH（周期改小 -> E_CPU_OVERRUN）", overrun, "fast");

    std::string let_break = JoinLines({
        "version: 1",
        "channels:",
        "  - name: points",
        "    payload_bytes: 64",
        "    delivery: queue",
        "    history: 2",
        "components:",
        "  - name: lidar",
        "    process: perception",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "    outputs: [points]",
        "  - name: tracker",
        "    process: perception",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "    let: true",
        "    jitter_bound_ms: 2",
        "    inputs: [points]",
        "profiles:",
        "  jittery:",
        "    overrides:",
        "      tracker.jitter_bound_ms: 30",
    });
    dump("E_PROFILE_INVALID_GRAPH（LET 抖动改大 -> E_LET_HISTORY_TOO_SHALLOW）", let_break,
         "jittery");

    const std::string executor_typo = JoinLines({
        "version: 1",
        "channels:",
        "  - name: a",
        "    payload_bytes: 8",
        "    delivery: latest",
        "components:",
        "  - name: c",
        "    process: p",
        "    period_ms: 20",
        "    wcet_us: 1000",
        "    outputs: [a]",
        "executors:",
        "  - name: dev_exec",
        "  - name: prod_exec",
        "    type: isolated",
        "    cores: [3]",
        "profiles:",
        "  dev:",
        "    executor: dev-exec",
    });
    dump("E_PROFILE_UNKNOWN_EXECUTOR", executor_typo, "dev");
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--dump") {
        DumpSamples();
        return 0;
    }
    struct Case {
        const char* name;
        void (*run)();
    };
    const Case cases[] = {
        {"两套部署：一份图 + 两个 profile", TestTwoProfiles},
        {"选不中 profile / Names()", TestUnknownProfile},
        {"覆盖白名单", TestWhitelist},
        {"覆盖破坏不变量 -> 重新校验失败", TestInvariantBroken},
        {"审计输出", TestAudit},
        {"没有 profiles 块时向后兼容", TestBackwardCompatible},
        {"YAML 形状与边界", TestShapes},
        {"执行器物化（默认执行器 / 显式优先 / 不裁剪）", TestExecutorBinding},
        {"执行器端到端（executors 块 + profile）", TestExecutorEndToEnd},
        {"覆盖的应用细节", TestApplyDetails},
    };
    std::printf("== keel::Profile 部署 profile 测试 ==\n");
    for (const Case& item : cases) {
        const int before = g_failures;
        item.run();
        std::printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", item.name);
    }
    std::printf("检查 %d 项，失败 %d 项\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
