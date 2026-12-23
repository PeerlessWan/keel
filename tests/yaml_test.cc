// yaml_test.cc —— keel::yaml 极简 YAML 子集解析器的回归测试。
//
// 覆盖：
//   1. 一份完整合法部署配置：逐字段核对 GraphSpec / Deployment，并喂给
//      deploy::Validate() 零诊断；
//   2. 八类必须带行号的错误：tab 缩进、缩进跳级、缺冒号、重复键、类型不匹配、
//      未知顶层键、未闭合的行内列表、非法缩进对齐；
//   3. 边界：空文件、只有注释、只有一个键、超长行、CRLF / 孤立 CR、UTF-8 BOM；
//   4. 行内列表与块列表等价（含引号内含逗号的元素）；
//   5. 数字边界：负数、64 位溢出、0x10 / 0b / 数字分隔符、浮点溢出；
//   6. 类型推断：8 / "8" / true / 1e3 / .5 / null；
//   7. 明确不支持的语法逐个报错：| > & * !! { } --- % ? @ 反引号；
//   8. 注释、引号、转义、空值、未知嵌套键、设计稿字段；
//   9. ParseDeploymentYaml 的成功/失败语义（失败不写 graph、空指针保护）；
//  10. 缩进单位推断（2 / 4 / 非法值）与 4 空格风格；
//  11. 通道的 `auth` / `integrity`：显式值、默认值（none/off）、非法值与大小写、
//      段字节数与 ring 实际布局的对账、E_POOL_TOO_SMALL 的开关口径。
//  12. 执行器 `policy: deadline` 的两个带宽键：合法值 → Validate → BuildExecutorPlan
//      → ToScheduleConfig 全链路；缺键 / 与 policy 矛盾 / runtime 越界（带行列号）；
//      不写这两个键时既有 executors 行为不变；period 的宿主区间留给 Build 期。
//
// 退出码 0 表示全部通过。

#include "keel/yaml.h"

#include "keel/dp/ring.h"
#include "keel/executor_plan.h"

#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

using keel::deploy::AuthMode;
using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
using keel::deploy::Delivery;
using keel::deploy::Diagnostic;
using keel::deploy::GraphSpec;
using keel::deploy::Integrity;
using keel::yaml::Deployment;
using keel::yaml::DeploymentResult;
using keel::yaml::Node;
using keel::yaml::NodeKind;
using keel::yaml::Parse;
using keel::yaml::ParseDeployment;
using keel::yaml::ParseDeploymentYaml;
using keel::yaml::ParseError;
using keel::yaml::ParseResult;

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

std::string ToCrlf(const std::string& text) {
    std::string crlf;
    for (char ch : text) {
        if (ch == '\n') {
            crlf += "\r\n";
        } else {
            crlf += ch;
        }
    }
    return crlf;
}

std::string FormatErrors(const std::vector<ParseError>& errors) {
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

const ParseError* FindError(const std::vector<ParseError>& errors, const std::string& needle) {
    for (const ParseError& error : errors) {
        if (Contains(error.message, needle)) {
            return &error;
        }
    }
    return nullptr;
}

void ExpectParseOk(const ParseResult& result, int test_line) {
    ++g_checks;
    if (!result.ok || !result.errors.empty()) {
        Fail(__FILE__, test_line,
             "期望语法解析成功，实际 ok=" + std::string(result.ok ? "true" : "false") +
                 "，错误：\n" + FormatErrors(result.errors));
    }
}

void ExpectDeployOk(const DeploymentResult& result, int test_line) {
    ++g_checks;
    if (!result.ok || !result.errors.empty()) {
        Fail(__FILE__, test_line,
             "期望解析+映射成功，实际 ok=" + std::string(result.ok ? "true" : "false") +
                 "，错误：\n" + FormatErrors(result.errors));
    }
}

// 断言存在一条 message 含 needle 的错误；line/column 大于 0 时逐项核对。
void ExpectErrorAt(const std::vector<ParseError>& errors, const char* needle, int line, int column,
                   int test_line) {
    ++g_checks;
    const ParseError* error = FindError(errors, needle);
    if (error == nullptr) {
        Fail(__FILE__, test_line,
             std::string("期望出现含 \"") + needle + "\" 的错误，实际错误：\n" +
                 FormatErrors(errors));
        return;
    }
    if (error->line != line) {
        Fail(__FILE__, test_line,
             std::string("含 \"") + needle + "\" 的错误行号是 " + std::to_string(error->line) +
                 "，期望 " + std::to_string(line) + "；错误：\n" + FormatErrors(errors));
    }
    if (column > 0 && error->column != column) {
        Fail(__FILE__, test_line,
             std::string("含 \"") + needle + "\" 的错误列号是 " + std::to_string(error->column) +
                 "，期望 " + std::to_string(column) + "；错误：\n" + FormatErrors(errors));
    }
    if (error->column <= 0) {
        Fail(__FILE__, test_line, std::string("含 \"") + needle + "\" 的错误列号非正");
    }
}

void ExpectParseErrorAt(const ParseResult& result, const char* needle, int line, int column,
                        int test_line) {
    ++g_checks;
    if (result.ok) {
        Fail(__FILE__, test_line,
             std::string("期望语法解析失败于第 ") + std::to_string(line) + " 行（含 \"" + needle +
                 "\"），实际成功");
        return;
    }
    ExpectErrorAt(result.errors, needle, line, column, test_line);
}

void ExpectDeployErrorAt(const DeploymentResult& result, const char* needle, int line, int column,
                         int test_line) {
    ++g_checks;
    if (result.ok) {
        Fail(__FILE__, test_line,
             std::string("期望解析+映射失败于第 ") + std::to_string(line) + " 行（含 \"" + needle +
                 "\"），实际成功");
        return;
    }
    ExpectErrorAt(result.errors, needle, line, column, test_line);
}

const Node* Member(const Node& mapping, const char* key) {
    return keel::yaml::FindMember(mapping, key);
}

bool SameStrings(const std::vector<std::string>& left, const std::vector<std::string>& right) {
    if (left.size() != right.size()) {
        return false;
    }
    for (size_t index = 0; index < left.size(); ++index) {
        if (left[index] != right[index]) {
            return false;
        }
    }
    return true;
}

// ---- 1. 完整合法配置 ------------------------------------------------------

std::string FullDeploymentText() {
    return JoinLines({
        "# 完整部署配置：覆盖 version / cpu_threshold / channels / processes / components。",
        "",
        "version: 1",
        "cpu_threshold: 0.85",
        "",
        "channels:",
        "  - name: points          # 点云通道",
        "    payload_bytes: 320",
        "    history: 8",
        "    delivery: queue",
        "    subscribers: 2",
        "    many: false",
        "  - name: objects",
        "    payload_bytes: 1024",
        "    history: 4",
        "    delivery: latest",
        "    subscribers: 1",
        "",
        "processes:",
        "  perception:",
        "    cores: [0, 1]",
        "    memory_bytes: 1048576",
        "  planning:",
        "    cores: [2]",
        "    memory_bytes: 1048576",
        "",
        "components:",
        "  - name: lidar",
        "    process: perception",
        "    period_ms: 10",
        "    wcet_us: 2000",
        "    outputs: [points]",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    wcet_us: 5000",
        "    inputs: [points]",
        "    outputs: [objects]",
        "    input_delivery:",
        "      points: queue",
        "  - name: planner",
        "    process: planning",
        "    period_ms: 50",
        "    wcet_us: 5000",
        "    inputs: [objects]",
    });
}

void TestCompleteDeployment() {
    const std::string text = FullDeploymentText();
    const ParseResult parsed = Parse(text);
    ExpectParseOk(parsed, __LINE__);
    CHECK(parsed.document.root.kind == NodeKind::kMapping);

    const DeploymentResult result = ParseDeployment(text);
    ExpectDeployOk(result, __LINE__);
    if (!result.ok) {
        return;
    }
    const Deployment& deployment = result.deployment;
    const GraphSpec& graph = deployment.graph;

    CHECK(deployment.version == 1);
    CHECK(graph.cpu_threshold == 0.85);

    CHECK(graph.channels.size() == 2);
    if (graph.channels.size() == 2) {
        const ChannelSpec& points = graph.channels[0];
        CHECK(points.name == "points");
        CHECK(points.payload_bytes == 320);
        CHECK(points.history == 8);
        CHECK(points.delivery == Delivery::kQueue);
        CHECK(points.subscribers == 2);
        CHECK(!points.many);

        const ChannelSpec& objects = graph.channels[1];
        CHECK(objects.name == "objects");
        CHECK(objects.payload_bytes == 1024);
        CHECK(objects.history == 4);
        CHECK(objects.delivery == Delivery::kLatest);
        CHECK(objects.subscribers == 1);
        CHECK(!objects.many);
    }

    CHECK(graph.process_pool_bytes.size() == 2);
    CHECK(graph.process_pool_bytes.count("perception") == 1);
    CHECK(graph.process_pool_bytes.count("planning") == 1);
    if (graph.process_pool_bytes.count("perception") == 1) {
        CHECK(graph.process_pool_bytes.at("perception") == 1048576);
    }
    if (graph.process_pool_bytes.count("planning") == 1) {
        CHECK(graph.process_pool_bytes.at("planning") == 1048576);
    }

    // cores 不在 GraphSpec 里，但解析器把它保留在 Deployment 的旁路表中，
    // 不是"读到了又丢掉"。
    CHECK(deployment.process_cores.size() == 2);
    const auto perception_cores = deployment.process_cores.find("perception");
    CHECK(perception_cores != deployment.process_cores.end());
    if (perception_cores != deployment.process_cores.end()) {
        CHECK(perception_cores->second.size() == 2);
        CHECK(perception_cores->second[0] == 0);
        CHECK(perception_cores->second[1] == 1);
    }
    const auto planning_cores = deployment.process_cores.find("planning");
    CHECK(planning_cores != deployment.process_cores.end());
    if (planning_cores != deployment.process_cores.end()) {
        CHECK(planning_cores->second.size() == 1);
        CHECK(planning_cores->second[0] == 2);
    }

    CHECK(graph.components.size() == 3);
    if (graph.components.size() == 3) {
        const ComponentSpec& lidar = graph.components[0];
        CHECK(lidar.name == "lidar");
        CHECK(lidar.process == "perception");
        CHECK(lidar.period_ms == 10.0);
        CHECK(lidar.wcet_us == 2000.0);
        CHECK(lidar.inputs.empty());
        CHECK(SameStrings(lidar.outputs, {"points"}));

        const ComponentSpec& detector = graph.components[1];
        CHECK(detector.name == "detector");
        CHECK(SameStrings(detector.inputs, {"points"}));
        CHECK(SameStrings(detector.outputs, {"objects"}));
        CHECK(detector.input_delivery.size() == 1);
        CHECK(detector.input_delivery.count("points") == 1);
        if (detector.input_delivery.count("points") == 1) {
            CHECK(detector.input_delivery.at("points") == Delivery::kQueue);
        }

        const ComponentSpec& planner = graph.components[2];
        CHECK(planner.name == "planner");
        CHECK(planner.process == "planning");
        CHECK(planner.period_ms == 50.0);
        CHECK(SameStrings(planner.inputs, {"objects"}));
        CHECK(planner.outputs.empty());
    }

    // 映射结果必须能直接通过加载期校验（连警告都不该有）。
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
    ++g_checks;
    if (!diagnostics.empty()) {
        Fail(__FILE__, __LINE__,
             "映射出的 GraphSpec 应零诊断，实际：\n" + keel::deploy::Format(diagnostics));
    }
}

// ---- 2. 八类必须带行号的错误 ----------------------------------------------

// 任务书里的示例片段：语法必须全部支持（cores / 无 wcet_us / 行内列表）。
// 它本身漏声明了 objects 通道，所以 Validate 会拒绝——这是图的问题，不是解析器
// 替它补一个通道。解析器只保证"读得懂"，语义完整性由 Validate 判定。
void TestTaskSample() {
    const DeploymentResult result = ParseDeployment(JoinLines({
        "# 注释",
        "version: 1",
        "channels:",
        "  - name: points",
        "    payload_bytes: 320",
        "    history: 8",
        "    delivery: latest",
        "    subscribers: 2",
        "processes:",
        "  perception:",
        "    cores: [0, 1]",
        "    memory_bytes: 1048576",
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    inputs: [points]",
        "    outputs: [objects]",
    }));
    ExpectDeployOk(result, __LINE__);
    CHECK(result.deployment.graph.channels.size() == 1);
    CHECK(result.deployment.graph.components.size() == 1);
    if (!result.deployment.graph.components.empty()) {
        CHECK(result.deployment.graph.components[0].wcet_us == 1000.0);  // 默认值
    }
    CHECK(result.deployment.process_cores.count("perception") == 1);
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(result.deployment.graph);
    CHECK(keel::deploy::HasError(diagnostics));
}

void TestTabIndent() {
    const ParseResult result = Parse(JoinLines({
        "channels:",
        "\t- name: points",
        "    payload_bytes: 320",
    }));
    ExpectParseErrorAt(result, "Tab", 2, 1, __LINE__);
}

void TestIndentJump() {
    const ParseResult result = Parse(JoinLines({
        "processes:",
        "  perception:",
        "      cores: [0, 1]",
    }));
    ExpectParseErrorAt(result, "缩进跳级", 3, 7, __LINE__);

    // 父级缩进 4 空格，子块直接跳到 8 空格（应为 6）：这是"跳过一层"的典型写法。
    const ParseResult eight = Parse(JoinLines({
        "processes:",
        "  perception:",
        "    cores:",
        "        - 0",
    }));
    ExpectParseErrorAt(eight, "缩进跳级", 4, 9, __LINE__);
}

void TestMissingColon() {
    const ParseResult result = Parse(JoinLines({
        "processes:",
        "  perception:",
        "  - core0",
    }));
    ExpectParseErrorAt(result, "期望 \":\"，实际是 \"-\"", 3, 3, __LINE__);

    const ParseResult top = Parse(JoinLines({
        "version: 1",
        "channels",
        "  - name: points",
    }));
    ExpectParseErrorAt(top, "期望 \":\"，实际是 \"channels\"", 2, 1, __LINE__);
}

void TestDuplicateKey() {
    const ParseResult result = Parse(JoinLines({
        "channels:",
        "  - name: points",
        "    history: 8",
        "    history: 4",
    }));
    ExpectParseErrorAt(result, "重复的键 \"history\"", 4, 5, __LINE__);
    ExpectErrorAt(result.errors, "首次出现在第 3 行", 4, 5, __LINE__);
}

void TestTypeMismatch() {
    const DeploymentResult result = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: \"320\"",
        "    delivery: latest",
    }));
    ExpectDeployErrorAt(result, "期望非负整数", 3, 20, __LINE__);
    ExpectErrorAt(result.errors, "\"channels[0]\"", 3, 20, __LINE__);
    ExpectErrorAt(result.errors, "字符串 \"320\"", 3, 20, __LINE__);
}

void TestUnknownTopLevelKey() {
    const DeploymentResult result = ParseDeployment(JoinLines({
        "version: 1",
        "chanels: []",
    }));
    ExpectDeployErrorAt(result, "未知的顶层键 \"chanels\"", 2, 1, __LINE__);
    ExpectErrorAt(result.errors, "支持的顶层键", 2, 1, __LINE__);
}

void TestUnclosedFlowSequence() {
    const ParseResult result = Parse(JoinLines({
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    inputs: [points, objects",
    }));
    ExpectParseErrorAt(result, "缺少收尾的 \"]\"", 5, 13, __LINE__);
    ExpectErrorAt(result.errors, "第 5 行第 13 列", 5, 13, __LINE__);
}

void TestMisalignedIndent() {
    // 从 4 空格退回 3 空格：与任何外层块都对不上。
    const ParseResult result = Parse(JoinLines({
        "processes:",
        "  perception:",
        "    cores: [0, 1]",
        "   memory_bytes: 1",
    }));
    ExpectParseErrorAt(result, "缩进不对齐", 4, 4, __LINE__);

    // 子块缩进 5 空格，既不是 4 也不是 6：报"缩进跳级"并指出实际值。
    const ParseResult jump = Parse(JoinLines({
        "processes:",
        "  perception:",
        "     cores: [0, 1]",
    }));
    ExpectParseErrorAt(jump, "实际是 5 空格", 3, 6, __LINE__);
}

// ---- 3. 边界 --------------------------------------------------------------

void TestEmptyAndCommentOnly() {
    const ParseResult empty = Parse("");
    ExpectParseErrorAt(empty, "配置为空", 1, 1, __LINE__);

    const ParseResult comments = Parse(JoinLines({
        "# 只有注释",
        "",
        "   # 缩进的注释",
        "",
    }));
    ExpectParseErrorAt(comments, "配置为空", 1, 1, __LINE__);

    const ParseResult blank = Parse("\n\n\n");
    ExpectParseErrorAt(blank, "配置为空", 1, 1, __LINE__);
}

void TestSingleKey() {
    const ParseResult parsed = Parse("version: 1\n");
    ExpectParseOk(parsed, __LINE__);
    CHECK(parsed.document.root.kind == NodeKind::kMapping);
    CHECK(parsed.document.root.keys.size() == 1);

    const DeploymentResult result = ParseDeployment("version: 1\n");
    ExpectDeployOk(result, __LINE__);
    CHECK(result.deployment.version == 1);
    CHECK(result.deployment.graph.channels.empty());
    CHECK(result.deployment.graph.components.empty());
    CHECK(keel::deploy::Validate(result.deployment.graph).empty());
}

void TestCrLfAndBomAndLoneCr() {
    const std::string text = FullDeploymentText();
    const DeploymentResult crlf = ParseDeployment(ToCrlf(text));
    ExpectDeployOk(crlf, __LINE__);
    CHECK(crlf.deployment.graph.channels.size() == 2);
    CHECK(crlf.deployment.graph.components.size() == 3);

    const DeploymentResult bom = ParseDeployment("\xEF\xBB\xBFversion: 1\n");
    ExpectDeployOk(bom, __LINE__);
    CHECK(bom.deployment.version == 1);

    const DeploymentResult lone_cr = ParseDeployment(
        "version: 1\rchannels:\r  - name: points\r    payload_bytes: 16\r    delivery: latest\r");
    ExpectDeployOk(lone_cr, __LINE__);
    CHECK(lone_cr.deployment.graph.channels.size() == 1);
    if (!lone_cr.deployment.graph.channels.empty()) {
        CHECK(lone_cr.deployment.graph.channels[0].payload_bytes == 16);
    }
}

void TestOverlongLine() {
    std::string text = "version: 1\n";
    text += "key: ";
    text += std::string(70000, 'a');
    text += '\n';
    const ParseResult result = Parse(text);
    ExpectParseErrorAt(result, "超过单行上限", 2,
                       static_cast<int>(keel::yaml::detail::kMaxLineBytes) + 1, __LINE__);
}

void TestIndentUnitInference() {
    // 首个缩进行是 4 空格：整份文件按 4 空格单位解析。
    const DeploymentResult four = ParseDeployment(JoinLines({
        "channels:",
        "    - name: points",
        "      payload_bytes: 320",
        "      delivery: queue",
        "      history: 4",
        "components:",
        "    - name: detector",
        "      process: perception",
        "      period_ms: 20",
        "      inputs:",
        "          - points",
    }));
    ExpectDeployOk(four, __LINE__);
    CHECK(four.deployment.graph.channels.size() == 1);
    CHECK(four.deployment.graph.components.size() == 1);

    // 3 空格既不是 2 也不是 4：明确报"缩进单位"。
    const ParseResult three = Parse(JoinLines({
        "version: 1",
        "channels:",
        "   - name: points",
    }));
    ExpectParseErrorAt(three, "缩进单位必须是 2 或 4 个空格", 3, 1, __LINE__);

    // 4 空格单位下，子块缩进 8 空格是"少一层"（应为 10），必须报错。
    const ParseResult wrong = Parse(JoinLines({
        "components:",
        "    - name: detector",
        "      process: perception",
        "      period_ms: 20",
        "      inputs:",
        "        - points",
    }));
    ExpectParseErrorAt(wrong, "缩进不对齐", 6, 9, __LINE__);
}

// ---- 4. 行内列表与块列表等价 ----------------------------------------------

void TestFlowAndBlockListsEquivalent() {
    const std::string header = JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 64",
        "    delivery: latest",
        "  - name: objects",
        "    payload_bytes: 128",
        "    delivery: latest",
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
    });
    const DeploymentResult flow =
        ParseDeployment(header + "    inputs: [points, objects]\n    outputs: [objects]\n");
    const DeploymentResult block = ParseDeployment(
        header + "    inputs:\n      - points\n      - objects\n    outputs:\n      - objects\n");
    ExpectDeployOk(flow, __LINE__);
    ExpectDeployOk(block, __LINE__);
    if (flow.ok && block.ok) {
        CHECK(flow.deployment.graph.components.size() == 1);
        CHECK(block.deployment.graph.components.size() == 1);
        if (!flow.deployment.graph.components.empty() &&
            !block.deployment.graph.components.empty()) {
            CHECK(SameStrings(flow.deployment.graph.components[0].inputs,
                              block.deployment.graph.components[0].inputs));
            CHECK(SameStrings(flow.deployment.graph.components[0].outputs,
                              block.deployment.graph.components[0].outputs));
        }
    }

    // 引号里的逗号是元素内容，不是分隔符；空列表 [] 是合法的空值。
    const DeploymentResult quoted = ParseDeployment(JoinLines({
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    inputs: [\"a, b\", 'c']",
        "    outputs: []",
    }));
    ExpectDeployOk(quoted, __LINE__);
    if (quoted.ok && !quoted.deployment.graph.components.empty()) {
        const ComponentSpec& component = quoted.deployment.graph.components[0];
        CHECK(component.inputs.size() == 2);
        if (component.inputs.size() == 2) {
            CHECK(component.inputs[0] == "a, b");
            CHECK(component.inputs[1] == "c");
        }
        CHECK(component.outputs.empty());
    }
}

// ---- 5. 数字边界 ----------------------------------------------------------

void TestNumberBoundaries() {
    // 负数：size_t 字段拒绝。
    const DeploymentResult negative = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: -1",
        "    delivery: latest",
    }));
    ExpectDeployErrorAt(negative, "不能为负", 3, 20, __LINE__);

    // 64 位溢出：解析阶段就拒绝，不截断。
    const ParseResult overflow = Parse(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 99999999999999999999",
        "    delivery: latest",
    }));
    ExpectParseErrorAt(overflow, "超出 64 位有符号整数范围", 3, 20, __LINE__);

    // 负数溢出。
    const ParseResult negative_overflow = Parse(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: -99999999999999999999",
        "    delivery: latest",
    }));
    ExpectParseErrorAt(negative_overflow, "超出 64 位有符号整数范围", 3, 20, __LINE__);

    // 0x10 不是字符串，也不是 16，而是明确报错。
    const ParseResult radix = Parse(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 0x10",
        "    delivery: latest",
    }));
    ExpectParseErrorAt(radix, "不支持 0x/0b/0o 进制", 3, 20, __LINE__);

    const ParseResult binary = Parse("version: 0b101\n");
    ExpectParseErrorAt(binary, "不支持 0x/0b/0o 进制", 1, 10, __LINE__);

    const ParseResult separator = Parse("version: 1_000\n");
    ExpectParseErrorAt(separator, "不支持数字分隔符", 1, 10, __LINE__);

    // 浮点溢出。
    const ParseResult float_overflow = Parse("cpu_threshold: 1e400\n");
    ExpectParseErrorAt(float_overflow, "超出 double 可表示范围", 1, 16, __LINE__);

    // 恰好落在 long long 边界上的值仍然合法。
    const ParseResult max_int = Parse("version: 9223372036854775807\n");
    ExpectParseOk(max_int, __LINE__);
    const ParseResult min_int = Parse("version: -9223372036854775808\n");
    ExpectParseOk(min_int, __LINE__);
    const Node* max_node = Member(max_int.document.root, "version");
    CHECK(max_node != nullptr);
    if (max_node != nullptr) {
        CHECK(max_node->kind == NodeKind::kInt);
        CHECK(max_node->integer == 9223372036854775807LL);
    }
    const Node* min_node = Member(min_int.document.root, "version");
    CHECK(min_node != nullptr);
    if (min_node != nullptr) {
        CHECK(min_node->integer == (-9223372036854775807LL - 1));
    }
}

// ---- 6. 类型推断 ----------------------------------------------------------

void TestTypeInference() {
    const ParseResult result = Parse(R"(
ints:
  value: 8
strings:
  value: "8"
bools:
  value: true
floats:
  value: 1e3
small:
  value: .5
trailing:
  value: 2.
nulls:
  value: null
tilde:
  value: ~
negative:
  value: -5
plus:
  value: +5
plain:
  value: latest
)");
    ExpectParseOk(result, __LINE__);
    const Node& root = result.document.root;

    const Node* ints = Member(root, "ints");
    CHECK(ints != nullptr && ints->kind == NodeKind::kMapping);
    if (ints != nullptr) {
        const Node* value = Member(*ints, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kInt);
        if (value != nullptr) {
            CHECK(value->integer == 8);
            CHECK(value->text == "8");
        }
    }

    const Node* strings = Member(root, "strings");
    CHECK(strings != nullptr && strings->kind == NodeKind::kMapping);
    if (strings != nullptr) {
        const Node* value = Member(*strings, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kString);
        if (value != nullptr) {
            CHECK(value->text == "8");
        }
    }

    const Node* bools = Member(root, "bools");
    CHECK(bools != nullptr && bools->kind == NodeKind::kMapping);
    if (bools != nullptr) {
        const Node* value = Member(*bools, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kBool);
        if (value != nullptr) {
            CHECK(value->boolean);
        }
    }

    const Node* floats = Member(root, "floats");
    CHECK(floats != nullptr && floats->kind == NodeKind::kMapping);
    if (floats != nullptr) {
        const Node* value = Member(*floats, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kFloat);
        if (value != nullptr) {
            CHECK(value->number == 1000.0);
        }
    }

    const Node* small = Member(root, "small");
    CHECK(small != nullptr);
    if (small != nullptr) {
        const Node* value = Member(*small, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kFloat);
        if (value != nullptr) {
            CHECK(value->number == 0.5);
        }
    }

    const Node* trailing = Member(root, "trailing");
    CHECK(trailing != nullptr);
    if (trailing != nullptr) {
        const Node* value = Member(*trailing, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kFloat);
        if (value != nullptr) {
            CHECK(value->number == 2.0);
        }
    }

    const Node* nulls = Member(root, "nulls");
    CHECK(nulls != nullptr);
    if (nulls != nullptr) {
        const Node* value = Member(*nulls, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kNull);
    }

    const Node* tilde = Member(root, "tilde");
    CHECK(tilde != nullptr);
    if (tilde != nullptr) {
        const Node* value = Member(*tilde, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kNull);
    }

    const Node* negative = Member(root, "negative");
    CHECK(negative != nullptr);
    if (negative != nullptr) {
        const Node* value = Member(*negative, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kInt);
        if (value != nullptr) {
            CHECK(value->integer == -5);
        }
    }

    const Node* plus = Member(root, "plus");
    CHECK(plus != nullptr);
    if (plus != nullptr) {
        const Node* value = Member(*plus, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kInt);
        if (value != nullptr) {
            CHECK(value->integer == 5);
        }
    }

    const Node* plain = Member(root, "plain");
    CHECK(plain != nullptr);
    if (plain != nullptr) {
        const Node* value = Member(*plain, "value");
        CHECK(value != nullptr && value->kind == NodeKind::kString);
        if (value != nullptr) {
            CHECK(value->text == "latest");
        }
    }

    // 布尔值在字段位置被拒绝时，错误信息要说清是布尔，而不是"类型不对"。
    const DeploymentResult wrong = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: true",
        "    delivery: latest",
    }));
    ExpectDeployErrorAt(wrong, "期望非负整数，实际是布尔值 true", 3, 20, __LINE__);
}

// ---- 7. 明确不支持的语法 --------------------------------------------------

void TestUnsupportedSyntax() {
    struct Case {
        const char* name;
        const char* text;
        const char* needle;
        int line;
    };
    const Case cases[] = {
        {"块标量 |", "version: 1\nchannels: |\n  - name: x\n", "不支持多行字符串", 2},
        {"块标量 >", "version: 1\nchannels: >\n  - name: x\n", "不支持多行字符串", 2},
        {"锚点 &", "version: 1\nchannels: &channels\n", "不支持锚点", 2},
        {"别名 *", "version: 1\nchannels: *channels\n", "不支持别名", 2},
        {"标签 !!", "version: 1\nchannels: !!seq\n", "不支持标签", 2},
        {"流式映射 {", "version: 1\nchannels: {a: b}\n", "不支持 flow mapping", 2},
        {"文档分隔符 ---", "version: 1\n---\nchannels: []\n", "不支持文档分隔符", 2},
        {"文档结束 ...", "version: 1\n...\n", "不支持文档分隔符", 2},
        {"指令 %YAML", "%YAML 1.2\nversion: 1\n", "不支持 YAML 指令", 1},
        {"显式键 ?", "version: ? key\n", "不支持显式键", 1},
        {"保留字符 @", "version: @x\n", "保留字符", 1},
        {"保留字符 `", "version: `x\n", "保留字符", 1},
    };
    for (const Case& item : cases) {
        const ParseResult result = Parse(item.text);
        ++g_checks;
        if (result.ok) {
            Fail(__FILE__, __LINE__, std::string("期望 ") + item.name + " 报错，实际解析成功");
            continue;
        }
        ExpectErrorAt(result.errors, item.needle, item.line, 0, __LINE__);
    }

    // 行内列表里的元素同样要守住边界：锚点、以及未加引号的 ": "。
    const ParseResult anchor = Parse("version: 1\nchannels: [&a]\n");
    ExpectParseErrorAt(anchor, "不支持锚点", 2, 12, __LINE__);
    const ParseResult colon = Parse("version: 1\nchannels: [a: b]\n");
    ExpectParseErrorAt(colon, "未加引号的字符串里出现", 2, 12, __LINE__);
}

// ---- 8. 注释、引号、转义、空值 --------------------------------------------

void TestCommentsQuotesAndEscapes() {
    const ParseResult result = Parse(JoinLines({
        "# 顶层注释",
        "",
        "components:                 # 行尾注释",
        "  - name: \"a # b: c\"      # 引号里的 # 和 : 是内容",
        "    process: 'it''s'        # 单引号里 '' 表示一个撇号",
        "    period_ms: 20",
        "    inputs:",
        "      - \"x\\ty\"",
        "      - \"a\\x41b\\u00e9\"",
        "",
        "# 末尾注释",
    }));
    ExpectParseOk(result, __LINE__);
    const Node& root = result.document.root;
    const Node* components = Member(root, "components");
    CHECK(components != nullptr && components->kind == NodeKind::kSequence);
    if (components == nullptr || components->items.size() != 1) {
        return;
    }
    const Node& item = components->items[0];
    const Node* name = Member(item, "name");
    CHECK(name != nullptr && name->kind == NodeKind::kString);
    if (name != nullptr) {
        CHECK(name->text == "a # b: c");
    }
    const Node* process = Member(item, "process");
    CHECK(process != nullptr && process->kind == NodeKind::kString);
    if (process != nullptr) {
        CHECK(process->text == "it's");
    }
    const Node* inputs = Member(item, "inputs");
    CHECK(inputs != nullptr && inputs->kind == NodeKind::kSequence);
    if (inputs != nullptr && inputs->items.size() == 2) {
        CHECK(inputs->items[0].text == "x\ty");
        CHECK(inputs->items[1].text == "aAb\xC3\xA9");
    }

    // 未闭合的字符串、未知转义都要报错并带行号。
    const ParseResult unclosed = Parse(JoinLines({
        "version: 1",
        "channels: \"abc",
    }));
    ExpectParseErrorAt(unclosed, "字符串没有闭合", 2, 11, __LINE__);

    const ParseResult bad_escape = Parse(JoinLines({
        "version: 1",
        "channels: \"a\\q\"",
    }));
    ExpectParseErrorAt(bad_escape, "未知转义 \\q", 2, 13, __LINE__);

    // 未加引号的字符串里出现 ": " 会被 YAML 当成嵌套映射，这里明确拒绝。
    const ParseResult colon = Parse(JoinLines({
        "version: 1",
        "channels: a: b",
    }));
    ExpectParseErrorAt(colon, "未加引号的字符串里出现", 2, 11, __LINE__);
}

void TestNullValueAndUnknownNestedKey() {
    const DeploymentResult null_value = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes:",
        "    delivery: latest",
    }));
    ExpectDeployErrorAt(null_value, "期望非负整数，实际是空值", 3, 19, __LINE__);

    const DeploymentResult unknown = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 16",
        "    delivery: latest",
        "    histroy: 8",
    }));
    ExpectDeployErrorAt(unknown, "未知的键 \"histroy\"", 5, 5, __LINE__);
    ExpectErrorAt(unknown.errors, "支持的键：name、payload_bytes、history", 5, 5, __LINE__);

    const DeploymentResult empty_process = ParseDeployment(JoinLines({
        "processes:",
        "  \"\":",
        "    cores: []",
    }));
    ExpectDeployErrorAt(empty_process, "进程名不能为空", 2, 3, __LINE__);
}

void TestDesignOnlyKeys() {
    // `profiles` / `executors` / `transport` / `watchdog` / `degradations` 都已经实现
    // （见 docs/40-yaml.md §5）。IsDesignOnlyKey 现在只剩 `deployment` 与 `memory`。
    const DeploymentResult result = ParseDeployment(JoinLines({
        "version: 1",
        "memory: {}",
    }));
    ExpectDeployErrorAt(result, "设计稿", 2, 1, __LINE__);
    ExpectErrorAt(result.errors, "memory", 2, 1, __LINE__);

    // `profiles` 现在是真键：写错形状要报形状错误（带行列号），而不是"设计稿字段"。
    const DeploymentResult shape = ParseDeployment(JoinLines({
        "version: 1",
        "profiles: []",
    }));
    ExpectDeployErrorAt(shape, "期望映射", 2, 11, __LINE__);

    // `executors` 同理：它由部署层接手，形状错误在那一层报。
    const DeploymentResult executors = ParseDeployment(JoinLines({
        "version: 1",
        "executors:",
    }));
    // 列号由部署层决定（本文件不钉它），只钉"报的是形状错误"。
    ExpectDeployErrorAt(executors, "期望列表", 2, 0, __LINE__);
}

// ---- 9. ParseDeploymentYaml 的语义 ----------------------------------------

void TestParseDeploymentYamlApi() {
    GraphSpec graph;
    std::vector<ParseError> errors;
    const bool ok = ParseDeploymentYaml(FullDeploymentText(), &graph, &errors);
    CHECK(ok);
    CHECK(errors.empty());
    CHECK(graph.channels.size() == 2);
    CHECK(keel::deploy::Validate(graph).empty());

    // 空 errors 指针也要能工作（只要 graph 有效）。
    GraphSpec another;
    CHECK(ParseDeploymentYaml(FullDeploymentText(), &another, nullptr));
    CHECK(another.components.size() == 3);

    // graph 为空指针：返回 false，并且错误写进 errors。
    std::vector<ParseError> null_errors;
    CHECK(!ParseDeploymentYaml("version: 1\n", nullptr, &null_errors));
    CHECK(null_errors.size() == 1);
    if (!null_errors.empty()) {
        CHECK(null_errors[0].line == 1);
        CHECK(Contains(null_errors[0].message, "graph 是空指针"));
    }

    // 失败时不能写半成品：graph 保持调用前的值。
    GraphSpec guarded;
    ChannelSpec sentinel;
    sentinel.name = "sentinel";
    guarded.channels.push_back(sentinel);
    std::vector<ParseError> failure_errors;
    CHECK(!ParseDeploymentYaml("channels:\n  - payload_bytes: 1\n", &guarded, &failure_errors));
    CHECK(!failure_errors.empty());
    CHECK(guarded.channels.size() == 1);
    CHECK(guarded.channels[0].name == "sentinel");

    // Format 的稳定格式。
    if (!failure_errors.empty()) {
        const std::string formatted = keel::yaml::Format(failure_errors);
        CHECK(Contains(formatted, "第 2 行第 5 列: "));
        CHECK(formatted[formatted.size() - 1] == '\n');
    }
}

// ---- 10. 多错误一次报全与错误上限 ----------------------------------------

void TestMultipleErrors() {
    const DeploymentResult result = ParseDeployment(JoinLines({
        "version: 9",
        "chanels: []",
        "channels: 5",
    }));
    ++g_checks;
    if (result.ok || result.errors.size() < 3) {
        Fail(__FILE__, __LINE__,
             "期望一次报出至少 3 条错误，实际：\n" + FormatErrors(result.errors));
        return;
    }
    ExpectErrorAt(result.errors, "不支持的配置版本 9", 1, 1, __LINE__);
    ExpectErrorAt(result.errors, "未知的顶层键 \"chanels\"", 2, 1, __LINE__);
    ExpectErrorAt(result.errors, "\"channels\" 期望列表", 3, 11, __LINE__);
}

// ---- 11. 通道的帧认证与槽位完整性 ------------------------------------------

bool HasDiagnosticCode(const std::vector<Diagnostic>& diagnostics, const std::string& code) {
    for (const Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.code == code) {
            return true;
        }
    }
    return false;
}

/// 一条通道的段字节数（与部署层/建段同一个口径），供"预算 vs ring 布局"对账用。
size_t SegmentBytesOf(const ChannelSpec& channel, bool integrity) {
    return keel::deploy::detail::PoolSegmentBytes(
        channel.history, channel.payload_bytes, keel::deploy::EffectiveReaders(channel), integrity);
}

void TestChannelAuthAndIntegrity() {
    // ---- (1) 显式声明：两个键都落到 ChannelSpec 上，值与 YAML 逐字对应 ----------
    const DeploymentResult declared = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 1024",
        "    history: 8",
        "    delivery: latest",
        "    subscribers: 2",
        "    auth: mac64",
        "    integrity: on",
    }));
    ExpectDeployOk(declared, __LINE__);
    if (declared.ok && declared.deployment.graph.channels.size() == 1) {
        const ChannelSpec& points = declared.deployment.graph.channels[0];
        CHECK(points.auth == AuthMode::kMac64);
        CHECK(points.integrity == Integrity::kOn);
        // 声明本身不产生 error（图里没有组件，只有 W_CHANNEL_UNUSED 警告）。
        CHECK(!keel::deploy::HasError(keel::deploy::Validate(declared.deployment.graph)));
    } else {
        ++g_checks;
        Fail(__FILE__, __LINE__, "期望解析出 1 条通道");
    }

    // mac32 也接受（它只是降级安全档，由 Validate 给 W_AUTH_MAC32_WEAK 警告）。
    const DeploymentResult mac32 = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 64",
        "    delivery: latest",
        "    auth: mac32",
    }));
    ExpectDeployOk(mac32, __LINE__);
    if (mac32.ok && !mac32.deployment.graph.channels.empty()) {
        CHECK(mac32.deployment.graph.channels[0].auth == AuthMode::kMac32);
        CHECK(mac32.deployment.graph.channels[0].integrity == Integrity::kOff);
        CHECK(
            HasDiagnosticCode(keel::deploy::Validate(mac32.deployment.graph), "W_AUTH_MAC32_WEAK"));
    }

    // ---- (2) 不写 = none / off：与加这两个键之前逐字段一致 --------------------
    const DeploymentResult omitted = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 1024",
        "    history: 8",
        "    delivery: latest",
        "    subscribers: 2",
    }));
    ExpectDeployOk(omitted, __LINE__);
    if (omitted.ok && omitted.deployment.graph.channels.size() == 1) {
        const ChannelSpec& points = omitted.deployment.graph.channels[0];
        // 手工构造的"旧行为基线"：只填 YAML 里写了的五个字段，其余全是默认值。
        ChannelSpec baseline;
        baseline.name = "points";
        baseline.payload_bytes = 1024;
        baseline.history = 8;
        baseline.delivery = Delivery::kLatest;
        baseline.subscribers = 2;
        CHECK(points.name == baseline.name);
        CHECK(points.payload_bytes == baseline.payload_bytes);
        CHECK(points.history == baseline.history);
        CHECK(points.delivery == baseline.delivery);
        CHECK(points.subscribers == baseline.subscribers);
        CHECK(points.many == baseline.many);
        CHECK(points.type.empty() == baseline.type.empty());
        CHECK(points.auth == AuthMode::kNone);
        CHECK(points.integrity == Integrity::kOff);
        CHECK(points.auth == baseline.auth);
        CHECK(points.integrity == baseline.integrity);
        // 默认值不改变校验结论：与"加这两个键之前"那张图逐字符相同的诊断。
        // （图里没有组件，所以两边都只有 W_CHANNEL_UNUSED 警告，仍然逐字相同。）
        GraphSpec baseline_graph;
        baseline_graph.channels.push_back(baseline);
        CHECK(!keel::deploy::HasError(keel::deploy::Validate(omitted.deployment.graph)));
        CHECK(keel::deploy::Format(keel::deploy::Validate(omitted.deployment.graph)) ==
              keel::deploy::Format(keel::deploy::Validate(baseline_graph)));
        // 默认值不改变预算：段字节数与"没有 integrity 参数"的老调用一致。
        CHECK(SegmentBytesOf(points, false) ==
              keel::deploy::detail::PoolSegmentBytes(points.history, points.payload_bytes,
                                                     keel::deploy::EffectiveReaders(points)));
    } else {
        ++g_checks;
        Fail(__FILE__, __LINE__, "期望解析出 1 条通道（默认值用例）");
    }

    // ---- (3) 非法值：报错带行号，绝不降级 -------------------------------------
    const DeploymentResult bad_auth = ParseDeployment(JoinLines({
        "channels:",
        "  - name: points",
        "    payload_bytes: 64",
        "    delivery: latest",
        "    auth: sha256",
    }));
    ExpectDeployErrorAt(bad_auth, "\"auth\" 只能是", 5, 11, __LINE__);

    // 未知模式不能被悄悄当成 none（那等于关掉认证）。
    if (bad_auth.ok || bad_auth.deployment.graph.channels.size() != 0) {
        ++g_checks;
        Fail(__FILE__, __LINE__, "非法 auth 不该产出任何通道（不降级）");
    }

    const auto auth_with = [](const std::string& value) {
        return ParseDeployment(
            "channels:\n  - name: points\n    payload_bytes: 64\n"
            "    delivery: latest\n    auth: " +
            value + "\n");
    };
    const auto integrity_with = [](const std::string& value) {
        return ParseDeployment(
            "channels:\n  - name: points\n    payload_bytes: 64\n"
            "    delivery: latest\n    integrity: " +
            value + "\n");
    };

    // ---- (4) 大小写：**拒绝**。决策理由是与 delivery/policy/type 的全小写精确匹配
    //          一致，且同一个词在 C++ 部署图里只能是小写——两套格式不该有两种拼法。
    const DeploymentResult upper_auth = auth_with("MAC64");
    ExpectDeployErrorAt(upper_auth, "只能写成小写", 5, 11, __LINE__);
    const DeploymentResult mixed_auth = auth_with("Mac64");
    ExpectDeployErrorAt(mixed_auth, "只能写成小写", 5, 11, __LINE__);
    const DeploymentResult quoted_auth = auth_with("\"mac64\"");
    ExpectDeployOk(quoted_auth, __LINE__);  // 加引号仍是字符串，值本身合法
    if (quoted_auth.ok && !quoted_auth.deployment.graph.channels.empty()) {
        CHECK(quoted_auth.deployment.graph.channels[0].auth == AuthMode::kMac64);
    }

    const DeploymentResult bad_integrity = integrity_with("onn");
    ExpectDeployErrorAt(bad_integrity, "\"integrity\" 只能是", 5, 16, __LINE__);
    const DeploymentResult upper_integrity = integrity_with("ON");
    ExpectDeployErrorAt(upper_integrity, "只能写成小写", 5, 16, __LINE__);
    // `true` 是布尔字面量：错误要说清写 off/on，而不是让它冒充布尔。
    const DeploymentResult bool_integrity = integrity_with("true");
    ExpectDeployErrorAt(bool_integrity, "期望字符串 \"off\" 或 \"on\"", 5, 16, __LINE__);
    ExpectErrorAt(bool_integrity.errors, "integrity: on", 5, 16, __LINE__);

    // ---- (5) 段字节数与 ring 的实际布局对账 -----------------------------------
    // 三组 (history, payload, subscribers)。段长在应用读者之外再加 2 个调试读者页，
    // 读者/标记/载荷/段尾都按 4096 对齐：(8,64,1) 24576、(4,256,2) 28672、(8,64,16) 86016。
    // 开 integrity 后 CRC 数组另起一页，这三组都再多 4096 B。
    // 任何一处口径漂移都会让"图校验通过、建段失败"重新变成可能。
    struct SegmentCase {
        const char* name;
        int payload;
        int history;
        int subscribers;
        size_t off;
        size_t on;
    };
    const SegmentCase cases[] = {
        {"a", 64, 8, 1, 24576, 28672},
        {"b", 256, 4, 2, 28672, 32768},
        {"c", 64, 8, 16, 86016, 90112},
    };
    std::string layout_yaml = "channels:\n";
    for (const SegmentCase& item : cases) {
        for (int on = 0; on < 2; ++on) {
            layout_yaml +=
                std::string("  - name: ") + item.name + (on == 0 ? "_off" : "_on") + "\n";
            layout_yaml += "    payload_bytes: " + std::to_string(item.payload) + "\n";
            layout_yaml += "    history: " + std::to_string(item.history) + "\n";
            layout_yaml += "    delivery: queue\n";
            layout_yaml += "    subscribers: " + std::to_string(item.subscribers) + "\n";
            layout_yaml += on == 0 ? "    integrity: off\n" : "    integrity: on\n";
        }
    }
    const DeploymentResult layout = ParseDeployment(layout_yaml);
    ExpectDeployOk(layout, __LINE__);
    const size_t case_count = sizeof(cases) / sizeof(cases[0]);
    if (layout.ok && layout.deployment.graph.channels.size() == case_count * 2) {
        const GraphSpec& graph = layout.deployment.graph;
        for (size_t i = 0; i < case_count; ++i) {
            const ChannelSpec& off = graph.channels[i * 2];
            const ChannelSpec& on = graph.channels[i * 2 + 1];
            CHECK(off.integrity == Integrity::kOff);
            CHECK(on.integrity == Integrity::kOn);
            CHECK(SegmentBytesOf(off, false) == cases[i].off);
            CHECK(SegmentBytesOf(on, true) == cases[i].on);
            // 与建段用的是**同一个函数**：构造参数相同就必须得到同一个数字。
            CHECK(keel::dp::Ring::RequiredBytes(
                      keel::deploy::RoundUpPow2(off.history), off.payload_bytes,
                      keel::dp::WithDebugReaders(keel::deploy::EffectiveReaders(off)),
                      false) == cases[i].off);
            CHECK(keel::dp::Ring::RequiredBytes(
                      keel::deploy::RoundUpPow2(on.history), on.payload_bytes,
                      keel::dp::WithDebugReaders(keel::deploy::EffectiveReaders(on)),
                      true) == cases[i].on);
            // 关闭时一分不加，打开时是页对齐后的段长差。
            CHECK(keel::deploy::detail::IntegritySegmentOverhead(
                      off.history, off.payload_bytes, keel::deploy::EffectiveReaders(off)) ==
                  cases[i].on - cases[i].off);
        }
    } else {
        ++g_checks;
        Fail(__FILE__, __LINE__, "期望解析出 6 条通道（3 组 × 开/关，布局对账用例）");
    }

    // ---- (6) E_POOL_TOO_SMALL 按开关的口径：24576 够 off，不够 on -------------
    const auto pool_graph = [](const char* mode) {
        return ParseDeployment(std::string("version: 1\n") +
                               "channels:\n"
                               "  - name: points\n"
                               "    payload_bytes: 64\n"
                               "    history: 8\n"
                               "    delivery: queue\n"
                               "    subscribers: 1\n    integrity: " +
                               mode + "\n" +
                               "processes:\n"
                               "  perception:\n"
                               "    memory_bytes: 24576\n"
                               "components:\n"
                               "  - name: lidar\n"
                               "    process: perception\n"
                               "    period_ms: 10\n"
                               "    outputs: [points]\n"
                               "  - name: planner\n"
                               "    process: perception\n"
                               "    period_ms: 10\n"
                               "    inputs: [points]\n");
    };
    const DeploymentResult pool_off = pool_graph("off");
    ExpectDeployOk(pool_off, __LINE__);
    if (pool_off.ok) {
        const std::vector<Diagnostic> diagnostics =
            keel::deploy::Validate(pool_off.deployment.graph);
        ++g_checks;
        if (HasDiagnosticCode(diagnostics, "E_POOL_TOO_SMALL")) {
            Fail(__FILE__, __LINE__,
                 "integrity: off 时 24576 B 恰好够用，不该报 E_POOL_TOO_SMALL：\n" +
                     keel::deploy::Format(diagnostics));
        }
    }
    const DeploymentResult pool_on = pool_graph("on");
    ExpectDeployOk(pool_on, __LINE__);
    if (pool_on.ok) {
        const std::vector<Diagnostic> diagnostics =
            keel::deploy::Validate(pool_on.deployment.graph);
        ++g_checks;
        if (!HasDiagnosticCode(diagnostics, "E_POOL_TOO_SMALL")) {
            Fail(__FILE__, __LINE__,
                 "integrity: on 时 24576 B 不够 CRC 页，必须报 E_POOL_TOO_SMALL：\n" +
                     keel::deploy::Format(diagnostics));
        }
        const std::string text = keel::deploy::Format(diagnostics);
        CHECK(Contains(text, "28672"));  // 需要 28672 B（24576 + 4096）
        CHECK(Contains(text, "含槽位 CRC 数组 +4096 B"));
    }

    // ---- (7) 非法枚举不会被降级：C++ 侧 static_cast 也要在加载期拒绝 -----------
    GraphSpec illegal;
    ChannelSpec invalid;
    invalid.name = "points";
    invalid.payload_bytes = 16;
    invalid.delivery = Delivery::kQueue;
    invalid.auth = static_cast<AuthMode>(9);
    invalid.integrity = static_cast<Integrity>(7);
    illegal.channels.push_back(invalid);
    const std::vector<Diagnostic> illegal_diagnostics = keel::deploy::Validate(illegal);
    CHECK(HasDiagnosticCode(illegal_diagnostics, "E_AUTH_MODE_INVALID"));
    CHECK(HasDiagnosticCode(illegal_diagnostics, "E_INTEGRITY_MODE_INVALID"));

    // ---- (8) 文本映射：原因子唯一，失败时不改 *out（不降级成 off） -------------
    CHECK(std::string(keel::deploy::IntegrityName(Integrity::kOff)) == "off");
    CHECK(std::string(keel::deploy::IntegrityName(Integrity::kOn)) == "on");
    Integrity parsed = Integrity::kOn;
    CHECK(keel::deploy::ParseIntegrity("off", &parsed));
    CHECK(parsed == Integrity::kOff);
    CHECK(!keel::deploy::ParseIntegrity("ON", &parsed));
    CHECK(parsed == Integrity::kOff);  // 失败保持原值（调用方已经报过错）
    CHECK(!keel::deploy::ParseIntegrity("on", nullptr));
}

// ---- 12. 执行器 policy=deadline 的带宽键 ----------------------------------

// `deadline_runtime_ns` / `deadline_period_ns` 是 YAML 表达 SCHED_DEADLINE 的唯一入口：
// 两个键必须与 `policy: deadline` 同时出现，且 runtime ∈ [1024 ns, period]。这里按
// "合法 / 缺参数 / 冲突 / 越界 / 类型错 / 不写" 六类钉住 YAML 层的判据与行列号，再
// 把合法用例一路推到 `ToScheduleConfig`（调度层实际吃的结构）。
void TestMergeFromYaml() {
    const DeploymentResult parsed = ParseDeployment(JoinLines({
        "channels:",
        "  - name: lidar",
        "    payload_bytes: 64",
        "    history: 4",
        "    delivery: queue",
        "    subscribers: 2",
        "  - name: camera",
        "    payload_bytes: 64",
        "    history: 4",
        "    delivery: queue",
        "    subscribers: 2",
        "  - name: fused",
        "    payload_bytes: 144",
        "    history: 4",
        "    delivery: latest",
        "    subscribers: 1",
        "    merge_from: [lidar, camera]",
        "components:",
        "  - name: lidar_pub",
        "    process: ecu",
        "    outputs: [lidar]",
        "    period_ms: 10",
        "    wcet_us: 100",
        "  - name: camera_pub",
        "    process: ecu",
        "    outputs: [camera]",
        "    period_ms: 10",
        "    wcet_us: 100",
        "  - name: fusion",
        "    process: ecu",
        "    inputs: [fused]",
        "    period_ms: 10",
        "    wcet_us: 100",
    }));
    ExpectDeployOk(parsed, __LINE__);
    if (parsed.ok && parsed.deployment.graph.channels.size() == 3) {
        CHECK(parsed.deployment.graph.channels[2].merge_from.size() == 2);
        CHECK(parsed.deployment.graph.channels[2].merge_from[0] == "lidar");
        CHECK(!keel::deploy::HasError(keel::deploy::Validate(parsed.deployment.graph)));
    }
}

void TestExecutorDeadlineBandwidth() {
    // ---- (1) 合法：runtime=200 µs / period=1 ms（隐式 deadline = period）--------
    const DeploymentResult valid = ParseDeployment(JoinLines({
        "version: 1",
        "executors:",
        "  - name: mix",
        "    type: isolated",
        "    cores: [2]",
        "    policy: deadline",
        "    deadline_runtime_ns: 200000",
        "    deadline_period_ns: 1000000",
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    executor: mix",
    }));
    ExpectDeployOk(valid, __LINE__);
    if (valid.ok) {
        const GraphSpec& graph = valid.deployment.graph;
        CHECK(graph.executors.size() == 1);
        if (graph.executors.size() == 1) {
            const keel::deploy::ExecutorSpec& spec = graph.executors[0];
            CHECK(spec.name == "mix");
            CHECK(spec.policy == "deadline");
            CHECK(spec.priority == 0);  // DL 没有 sched_priority，没写就是 0
            CHECK(spec.deadline_runtime_ns == 200000);
            CHECK(spec.deadline_period_ns == 1000000);
        }
        const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(graph);
        CHECK(!keel::deploy::HasError(diagnostics));

        // 装配层：执行器 → 每组件一条绑定 → ScheduleConfig（调度层真正消费的结构）。
        // 空 ExecutorHost（核数未知、无特权）只会产生警告，不影响带宽映射。
        const keel::deploy::ExecutorPlan plan =
            keel::deploy::BuildExecutorPlan(graph, keel::deploy::ExecutorHost{});
        CHECK(!keel::deploy::HasError(plan.diagnostics));
        CHECK(plan.bindings.size() == 1);
        if (plan.bindings.size() == 1) {
            const keel::deploy::ScheduleBinding& binding = plan.bindings[0];
            CHECK(binding.component == "detector");
            CHECK(binding.executor == "mix");
            CHECK(binding.policy == keel::deploy::SchedulePolicy::kDeadline);
            CHECK(binding.core == 2);
            CHECK(binding.priority == 0);
            CHECK(binding.deadline_runtime_ns == 200000);
            CHECK(binding.deadline_period_ns == 1000000);

            const keel::ScheduleConfig config = keel::ToScheduleConfig(binding);
            CHECK(config.policy == keel::SchedPolicy::kDeadline);
            CHECK(config.priority == 0);
            CHECK(config.deadline_runtime_ns == 200000);
            CHECK(config.deadline_period_ns == 1000000);
            // 调度层的静态校验也接受这组参数（两层判据不漂移）。
            CHECK(keel::ScheduleConfigError(config).empty());
        }
    }

    // ---- (2) 缺参数：policy: deadline 只写了一个/一个没写 ----------------------
    // 错误指向 `policy` 的值（第 3 行第 13 列）：这里才是"要么补两个键、要么改策略"的地方。
    const DeploymentResult missing_period = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
        "    deadline_runtime_ns: 200000",
    }));
    ExpectDeployErrorAt(missing_period, "缺少带宽声明 deadline_period_ns", 3, 13, __LINE__);
    // 错误消息必须带上内核边界（任务要求；period 的默认区间只作提示，不是判据）。
    ExpectErrorAt(missing_period.errors, "[100 µs, 4 s]", 3, 13, __LINE__);
    ExpectErrorAt(missing_period.errors, "1024 ns", 3, 13, __LINE__);

    const DeploymentResult missing_both = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
    }));
    ExpectDeployErrorAt(missing_both, "缺少带宽声明 deadline_runtime_ns 与 deadline_period_ns", 3,
                        13, __LINE__);

    // ---- (3) 冲突：policy 不是 deadline 却给了非 0 带宽 -----------------------
    // 指向第一个带宽键的值（第 5 行第 26 列），而不是 policy 那一行：矛盾字段在这里。
    const DeploymentResult conflict = ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    policy: fifo",
        "    priority: 80",
        "    deadline_runtime_ns: 200000",
        "    deadline_period_ns: 1000000",
    }));
    ExpectDeployErrorAt(conflict, "只对 policy=deadline", 5, 26, __LINE__);
    ExpectErrorAt(conflict.errors, "100 µs", 5, 26, __LINE__);

    // `policy: other`（默认）+ 显式写 0：0 的含义是"不声明"，与 Validate 的
    // E_EXECUTOR_DEADLINE_CONFLICT 口径一致，不该报错。
    const DeploymentResult zero_ok = ParseDeployment(JoinLines({
        "executors:",
        "  - name: plain",
        "    deadline_runtime_ns: 0",
        "    deadline_period_ns: 0",
    }));
    ExpectDeployOk(zero_ok, __LINE__);

    // ---- (4) 越界：内核一定会 EINVAL 的两条静态规则（带行列号）-----------------
    const DeploymentResult too_small = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
        "    deadline_runtime_ns: 1023",
        "    deadline_period_ns: 1000000",
    }));
    ExpectDeployErrorAt(too_small, "低于内核下限 1024 ns", 4, 26, __LINE__);

    const DeploymentResult runtime_exceeds_period = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
        "    deadline_runtime_ns: 2000000",
        "    deadline_period_ns: 1000000",
    }));
    ExpectDeployErrorAt(runtime_exceeds_period, "大于 deadline_period_ns", 4, 26, __LINE__);

    // period < 100 µs 的图在 YAML 层是**合法**的：100 µs 是宿主 sysctl 的默认值，
    // 不是内核固定粒度（调过 sched_deadline_period_min_us 的机器可以更小）。所以
    // YAML / Validate 都放行，真正的区间判定在 Build 期、按宿主实际值给
    // E_EXECUTOR_DEADLINE_PERIOD_RANGE —— 这正是 deployment.h 的两层分工。
    const DeploymentResult tiny_period = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
        "    deadline_runtime_ns: 20000",
        "    deadline_period_ns: 99000",
        "components:",
        "  - name: detector",
        "    process: perception",
        "    period_ms: 20",
        "    executor: mix",
    }));
    ExpectDeployOk(tiny_period, __LINE__);
    if (tiny_period.ok) {
        keel::deploy::ExecutorHost host;
        host.core_count = 16;
        host.deadline_period_min_ns = 100000;      // 100 µs
        host.deadline_period_max_ns = 4000000000;  // 4 s
        const keel::deploy::ExecutorPlan plan =
            keel::deploy::BuildExecutorPlan(tiny_period.deployment.graph, host);
        CHECK(HasDiagnosticCode(plan.diagnostics, "E_EXECUTOR_DEADLINE_PERIOD_RANGE"));
    }

    // ---- (5) 类型错 / 负数：仍然走 ReadUint64 的统一文案（带行列号）------------
    const DeploymentResult not_integer = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
        "    deadline_runtime_ns: 1ms",
        "    deadline_period_ns: 1000000",
    }));
    ExpectDeployErrorAt(not_integer, "期望非负整数", 4, 26, __LINE__);

    const DeploymentResult negative = ParseDeployment(JoinLines({
        "executors:",
        "  - name: mix",
        "    policy: deadline",
        "    deadline_runtime_ns: -5",
        "    deadline_period_ns: 1000000",
    }));
    ExpectDeployErrorAt(negative, "不能为负", 4, 26, __LINE__);

    // ---- (6) 不写这两个键：既有 executors 行为逐字段不变 ----------------------
    const DeploymentResult legacy = ParseDeployment(JoinLines({
        "executors:",
        "  - name: rt",
        "    type: isolated",
        "    cores: [3]",
        "    policy: fifo",
        "    priority: 90",
        "    stack_kb: 256",
        "    nice: 0",
    }));
    ExpectDeployOk(legacy, __LINE__);
    if (legacy.ok && legacy.deployment.graph.executors.size() == 1) {
        keel::deploy::ExecutorSpec baseline;
        baseline.name = "rt";
        baseline.type = "isolated";
        // 不用 `= {3}`：GCC 13 + ASan 会把 `vector<int>::operator=(initializer_list)`
        // 的单元素拷贝误报成 -Warray-bounds（-Werror 下直接编译失败）。
        baseline.cores.push_back(3);
        baseline.policy = "fifo";
        baseline.priority = 90;
        baseline.stack_kb = 256;
        baseline.nice = 0;
        const keel::deploy::ExecutorSpec& spec = legacy.deployment.graph.executors[0];
        CHECK(spec.name == baseline.name);
        CHECK(spec.type == baseline.type);
        CHECK(spec.cores == baseline.cores);
        CHECK(spec.policy == baseline.policy);
        CHECK(spec.priority == baseline.priority);
        CHECK(spec.stack_kb == baseline.stack_kb);
        CHECK(spec.nice == baseline.nice);
        // 新增字段的默认值就是"没声明"（0），不会凭空产生带宽。
        CHECK(spec.deadline_runtime_ns == 0);
        CHECK(spec.deadline_period_ns == 0);
        CHECK(!keel::deploy::HasError(keel::deploy::Validate(legacy.deployment.graph)));
    }
}

void Run(const char* name, void (*test)()) {
    const int before = g_failures;
    test();
    std::printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
}

}  // namespace

int main() {
    std::printf("== keel::yaml 极简 YAML 子集解析器测试 ==\n");
    Run("完整合法配置字段核对 + Validate", TestCompleteDeployment);
    Run("任务书示例片段", TestTaskSample);
    Run("tab 缩进", TestTabIndent);
    Run("缩进跳级", TestIndentJump);
    Run("缺少冒号", TestMissingColon);
    Run("重复键", TestDuplicateKey);
    Run("类型不匹配", TestTypeMismatch);
    Run("未知顶层键", TestUnknownTopLevelKey);
    Run("未闭合的行内列表", TestUnclosedFlowSequence);
    Run("非法缩进对齐", TestMisalignedIndent);
    Run("空文件/只有注释", TestEmptyAndCommentOnly);
    Run("只有一个键", TestSingleKey);
    Run("CRLF / BOM / 孤立 CR", TestCrLfAndBomAndLoneCr);
    Run("超长行", TestOverlongLine);
    Run("缩进单位推断", TestIndentUnitInference);
    Run("行内列表与块列表等价", TestFlowAndBlockListsEquivalent);
    Run("数字边界", TestNumberBoundaries);
    Run("类型推断", TestTypeInference);
    Run("明确不支持的语法", TestUnsupportedSyntax);
    Run("注释/引号/转义", TestCommentsQuotesAndEscapes);
    Run("空值与未知嵌套键", TestNullValueAndUnknownNestedKey);
    Run("设计稿字段", TestDesignOnlyKeys);
    Run("ParseDeploymentYaml API", TestParseDeploymentYamlApi);
    Run("多错误一次报全", TestMultipleErrors);
    Run("通道 auth / integrity", TestChannelAuthAndIntegrity);
    Run("merge_from 解析与校验", TestMergeFromYaml);
    Run("执行器 policy: deadline 带宽", TestExecutorDeadlineBandwidth);
    std::printf("检查 %d 项，失败 %d 项\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
