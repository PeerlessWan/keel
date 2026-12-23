// config_test.cc —— keel::config 部署配置解析器的回归测试。
//
// 覆盖：
//   1. 一份完整合法配置的字段逐项核对（channel / component / process 三层）；
//   2. Serialize -> Parse 往返与序列化幂等；
//   3. 每类错误各一次并断言行号：未闭合花括号、未知键、重复定义、缺失必填键、
//      整数/浮点溢出、非法 delivery、空文件、多余 }、词法错误、列表错误；
//   4. 多个独立错误一次报全；
//   5. 注释、空行、CRLF、UTF-8 BOM、引号内的 #；
//   6. 解析结果直接喂给 deploy::Validate() 零诊断；
//   7. ParseFile 的文件不存在 / 正常读取 / 空文件行为；
//   8. 通道安全开关 `auth` / `integrity`：取值映射、默认值、非法取值与重复键，
//      以及"mac32 会触发 W_AUTH_MAC32_WEAK"这条与 deploy::Validate 的衔接。
//
// 退出码 0 表示全部通过。

#include "keel/config.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <string>
#include <vector>

namespace {

using keel::config::Parse;
using keel::config::ParseError;
using keel::config::ParseFile;
using keel::config::ParseResult;
using keel::config::Serialize;
using keel::deploy::AuthMode;
using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
using keel::deploy::Delivery;
using keel::deploy::Diagnostic;
using keel::deploy::GraphSpec;
using keel::deploy::Integrity;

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

std::string FormatErrors(const ParseResult& result) {
    std::string text;
    for (const ParseError& error : result.errors) {
        text += "  第 " + std::to_string(error.line) + " 行第 " + std::to_string(error.column) +
                " 列: " + error.message + "\n";
    }
    if (text.empty()) {
        text = "  （没有错误）\n";
    }
    return text;
}

const ParseError* FindError(const ParseResult& result, const std::string& needle) {
    for (const ParseError& error : result.errors) {
        if (Contains(error.message, needle)) {
            return &error;
        }
    }
    return nullptr;
}

void ExpectOk(const ParseResult& result, int test_line) {
    ++g_checks;
    if (!result.ok || !result.errors.empty()) {
        Fail(__FILE__, test_line,
             "期望解析成功，实际 ok=" + std::string(result.ok ? "true" : "false") + "，错误：\n" +
                 FormatErrors(result));
    }
}

// 断言存在一条 message 含 needle 的错误，且行号等于 line。
void ExpectErrorAt(const ParseResult& result, const char* needle, int line, int test_line) {
    ++g_checks;
    const ParseError* error = FindError(result, needle);
    if (error == nullptr) {
        Fail(__FILE__, test_line,
             std::string("期望出现含 \"") + needle + "\" 的错误，实际错误：\n" +
                 FormatErrors(result));
        return;
    }
    if (error->line != line) {
        Fail(__FILE__, test_line,
             std::string("含 \"") + needle + "\" 的错误行号是 " + std::to_string(error->line) +
                 "，期望 " + std::to_string(line) + "；错误：\n" + FormatErrors(result));
    }
    if (error->column <= 0) {
        Fail(__FILE__, test_line, std::string("含 \"") + needle + "\" 的错误列号非正");
    }
}

bool SameGraph(const GraphSpec& left, const GraphSpec& right) {
    if (left.cpu_threshold != right.cpu_threshold ||
        left.process_pool_bytes != right.process_pool_bytes) {
        return false;
    }
    if (left.channels.size() != right.channels.size() ||
        left.components.size() != right.components.size()) {
        return false;
    }
    for (size_t index = 0; index < left.channels.size(); ++index) {
        const ChannelSpec& a = left.channels[index];
        const ChannelSpec& b = right.channels[index];
        if (a.name != b.name || a.payload_bytes != b.payload_bytes || a.history != b.history ||
            a.delivery != b.delivery || a.subscribers != b.subscribers || a.many != b.many ||
            a.auth != b.auth || a.integrity != b.integrity) {
            return false;
        }
    }
    for (size_t index = 0; index < left.components.size(); ++index) {
        const ComponentSpec& a = left.components[index];
        const ComponentSpec& b = right.components[index];
        if (a.name != b.name || a.process != b.process || a.inputs != b.inputs ||
            a.outputs != b.outputs || a.let != b.let || a.period_ms != b.period_ms ||
            a.wcet_us != b.wcet_us || a.jitter_bound_ms != b.jitter_bound_ms ||
            a.input_delivery != b.input_delivery) {
            return false;
        }
    }
    return true;
}

// ---- 1. 完整合法配置 ------------------------------------------------------

void TestCompleteConfig() {
    const std::string text = JoinLines({
        "# 完整合法配置：覆盖 channel / component / deploy 三层。",
        "",
        "channel points {",
        "    payload_bytes: 262144   # 256 KiB",
        "    history: 4",
        "    delivery: queue",
        "    subscribers: 2",
        "    many: false",
        "}",
        "",
        "channel objects {",
        "    payload_bytes: 4096",
        "    history: 2",
        "    delivery: latest",
        "    subscribers: 1",
        "    many: true",
        "    auth: mac64",
        "    integrity: on",
        "}",
        "",
        "component detector {",
        "    process: perception",
        "    inputs: [points]",
        "    outputs: [objects]",
        "    period_ms: 20",
        "    wcet_us: 5000",
        "    let: true",
        "    jitter_bound_ms: 2.5",
        "    input_delivery: points queue",
        "}",
        "",
        "component sink {",
        "    process: planner",
        "    inputs: [objects]",
        "    outputs: []",
        "    period_ms: 100",
        "    wcet_us: 10000",
        "}",
        "",
        "deploy {",
        "    cpu_threshold: 0.75",
        "    process perception {",
        "        memory_pool_bytes: 268435456",
        "    }",
        "    process planner {",
        "        memory_pool_bytes: 16777216",
        "    }",
        "}",
    });

    const ParseResult result = Parse(text);
    ExpectOk(result, __LINE__);
    CHECK(result.errors.empty());
    if (result.graph.channels.size() != 2 || result.graph.components.size() != 2) {
        Fail(__FILE__, __LINE__, "层数不符：\n" + FormatErrors(result));
        return;
    }

    const ChannelSpec& points = result.graph.channels[0];
    CHECK(points.name == "points");
    CHECK(points.payload_bytes == 262144);
    CHECK(points.history == 4);
    CHECK(points.delivery == Delivery::kQueue);
    CHECK(points.subscribers == 2);
    CHECK(!points.many);
    // 没写就是默认值：auth=none、integrity=off（与加这两个键之前行为一致）。
    CHECK(points.auth == AuthMode::kNone);
    CHECK(points.integrity == Integrity::kOff);

    const ChannelSpec& objects = result.graph.channels[1];
    CHECK(objects.name == "objects");
    CHECK(objects.payload_bytes == 4096);
    CHECK(objects.history == 2);
    CHECK(objects.delivery == Delivery::kLatest);
    CHECK(objects.subscribers == 1);
    CHECK(objects.many);
    CHECK(objects.auth == AuthMode::kMac64);
    CHECK(objects.integrity == Integrity::kOn);

    const ComponentSpec& detector = result.graph.components[0];
    CHECK(detector.name == "detector");
    CHECK(detector.process == "perception");
    CHECK(detector.inputs.size() == 1 && detector.inputs[0] == "points");
    CHECK(detector.outputs.size() == 1 && detector.outputs[0] == "objects");
    CHECK(detector.period_ms == 20.0);
    CHECK(detector.wcet_us == 5000.0);
    CHECK(detector.let);
    CHECK(detector.jitter_bound_ms == 2.5);
    CHECK(detector.input_delivery.size() == 1);
    if (detector.input_delivery.size() == 1) {
        const auto found = detector.input_delivery.find("points");
        CHECK(found != detector.input_delivery.end());
        if (found != detector.input_delivery.end()) {
            CHECK(found->second == Delivery::kQueue);
        }
    }

    const ComponentSpec& sink = result.graph.components[1];
    CHECK(sink.name == "sink");
    CHECK(sink.process == "planner");
    CHECK(sink.inputs.size() == 1 && sink.inputs[0] == "objects");
    CHECK(sink.outputs.empty());
    CHECK(sink.period_ms == 100.0);
    CHECK(sink.wcet_us == 10000.0);
    CHECK(!sink.let);
    CHECK(sink.jitter_bound_ms == 0.0);
    CHECK(sink.input_delivery.empty());

    CHECK(result.graph.cpu_threshold == 0.75);
    CHECK(result.graph.process_pool_bytes.size() == 2);
    if (result.graph.process_pool_bytes.size() == 2) {
        const auto perception = result.graph.process_pool_bytes.find("perception");
        const auto planner = result.graph.process_pool_bytes.find("planner");
        CHECK(perception != result.graph.process_pool_bytes.end() &&
              perception->second == 268435456);
        CHECK(planner != result.graph.process_pool_bytes.end() && planner->second == 16777216);
    }
}

// ---- 2. 往返 --------------------------------------------------------------

void TestRoundTrip() {
    GraphSpec graph;
    graph.cpu_threshold = 0.85;
    graph.process_pool_bytes["perception"] = 268435456;
    graph.process_pool_bytes["planner"] = 0;

    ChannelSpec points;
    points.name = "points";
    points.payload_bytes = 262144;
    points.history = 4;
    points.delivery = Delivery::kQueue;
    points.subscribers = 2;
    points.many = false;
    points.auth = AuthMode::kMac32;
    graph.channels.push_back(points);

    ChannelSpec objects;
    objects.name = "objects";
    objects.payload_bytes = 4096;
    objects.history = 2;
    objects.delivery = Delivery::kQueue;
    objects.subscribers = 1;
    objects.many = true;
    objects.integrity = Integrity::kOn;
    graph.channels.push_back(objects);

    // 带空格和 # 的名字必须被序列化成带引号字符串，并原样读回。
    ChannelSpec odd;
    odd.name = "raw #1";
    odd.payload_bytes = 17;
    odd.history = 1;
    odd.delivery = Delivery::kLatest;
    odd.subscribers = 0;
    odd.many = true;
    graph.channels.push_back(odd);

    ComponentSpec detector;
    detector.name = "detector";
    detector.process = "perception";
    detector.inputs = {"points", "raw #1"};
    detector.outputs = {"objects"};
    detector.period_ms = 20.0;
    detector.wcet_us = 5000.0;
    detector.let = true;
    detector.jitter_bound_ms = 2.5;
    detector.input_delivery["points"] = Delivery::kQueue;
    detector.input_delivery["raw #1"] = Delivery::kLatest;
    graph.components.push_back(detector);

    ComponentSpec sink;
    sink.name = "sink";
    sink.process = "planner";
    sink.inputs = {"objects"};
    sink.period_ms = 100.0;
    sink.wcet_us = 10000.0;
    graph.components.push_back(sink);

    const std::string text = Serialize(graph);
    const ParseResult result = Parse(text);
    ExpectOk(result, __LINE__);
    if (!SameGraph(graph, result.graph)) {
        const ParseResult reparsed = Parse(Serialize(result.graph));
        Fail(__FILE__, __LINE__,
             "往返后 GraphSpec 不等价；再次序列化后的解析错误：\n" + FormatErrors(reparsed));
    }
    CHECK(SameGraph(graph, result.graph));
    CHECK(Serialize(result.graph) == text);  // 规范文本幂等

    // 引号、反斜杠、# 混合的名字：Serialize 必须转义，Parse 必须原样读回。
    GraphSpec escaped_graph;
    ChannelSpec weird;
    weird.name = "a\"b\\c#d";
    weird.payload_bytes = 1;
    weird.delivery = Delivery::kLatest;
    escaped_graph.channels.push_back(weird);
    const ParseResult escaped = Parse(Serialize(escaped_graph));
    ExpectOk(escaped, __LINE__);
    CHECK(escaped.graph.channels.size() == 1);
    if (escaped.graph.channels.size() == 1) {
        CHECK(escaped.graph.channels[0].name == weird.name);
    }
}

// ---- 3. 结构错误 ----------------------------------------------------------

void TestUnclosedBrace() {
    const std::string text = JoinLines({
        "channel points {",
        "    payload_bytes: 4096",
        "    delivery: queue",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    ExpectErrorAt(result, "没有对应的 }", 1, __LINE__);
    CHECK(result.errors.size() == 1);
    const ParseError* error = FindError(result, "没有对应的 }");
    CHECK(error != nullptr && error->column == 16);
    CHECK(result.graph.channels.empty());
}

void TestUnknownKey() {
    const std::string text = JoinLines({
        "channel points {",
        "    paylod_bytes: 262144",
        "    delivery: queue",
        "}",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    ExpectErrorAt(result, "未知键", 2, __LINE__);
    ExpectErrorAt(result, "paylod_bytes", 2, __LINE__);
    // 拼错的键还会让必填键缺失：同一次输入报出两个独立错误。
    ExpectErrorAt(result, "缺少必填键", 1, __LINE__);
    CHECK(result.errors.size() == 2);
    CHECK(result.graph.channels.empty());
    const ParseError* error = FindError(result, "未知键");
    CHECK(error != nullptr && error->column == 5);

    // GraphSpec 没有核绑定字段：`cores` 必须报未知键，不能被静默丢弃。
    const ParseResult cores = Parse(JoinLines({
        "deploy {",
        "    process p {",
        "        cores: [2, 3]",
        "        memory_pool_bytes: 1024",
        "    }",
        "}",
    }));
    CHECK(!cores.ok);
    ExpectErrorAt(cores, "未知键 \"cores\"", 3, __LINE__);
}

void TestDuplicateDefinitions() {
    const std::string text = JoinLines({
        "channel shared {",
        "    payload_bytes: 64",
        "    delivery: latest",
        "}",
        "",
        "channel shared {",
        "    payload_bytes: 64",
        "    delivery: latest",
        "}",
        "",
        "component dup {",
        "    process: p",
        "    period_ms: 10",
        "    wcet_us: 100",
        "}",
        "",
        "component dup {",
        "    process: p",
        "    period_ms: 10",
        "    wcet_us: 100",
        "}",
        "",
        "deploy {",
        "    process worker {",
        "        memory_pool_bytes: 1024",
        "    }",
        "    process worker {",
        "        memory_pool_bytes: 2048",
        "    }",
        "}",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    ExpectErrorAt(result, "重复的 channel 名字", 6, __LINE__);
    ExpectErrorAt(result, "重复的 component 名字", 17, __LINE__);
    ExpectErrorAt(result, "重复的 process 名字", 27, __LINE__);
    CHECK(result.errors.size() == 3);
    CHECK(result.graph.channels.size() == 1);
    CHECK(result.graph.components.size() == 1);
    CHECK(result.graph.process_pool_bytes.size() == 1);
    if (result.graph.process_pool_bytes.size() == 1) {
        const auto worker = result.graph.process_pool_bytes.find("worker");
        CHECK(worker != result.graph.process_pool_bytes.end() && worker->second == 1024);
    }

    const ParseResult duplicate_key = Parse(JoinLines({
        "channel a {",
        "    payload_bytes: 64",
        "    payload_bytes: 128",
        "    delivery: latest",
        "}",
    }));
    CHECK(!duplicate_key.ok);
    ExpectErrorAt(duplicate_key, "重复的键", 3, __LINE__);
    CHECK(duplicate_key.errors.size() == 1);
    CHECK(duplicate_key.graph.channels.empty());

    // input_delivery 允许写多行（每个输入一行），但同一个通道不能指定两次。
    const ParseResult duplicate_input_delivery = Parse(JoinLines({
        "component c {",
        "    process: p",
        "    period_ms: 10",
        "    wcet_us: 100",
        "    input_delivery: a queue",
        "    input_delivery: a latest",
        "}",
    }));
    CHECK(!duplicate_input_delivery.ok);
    ExpectErrorAt(duplicate_input_delivery, "重复指定通道", 6, __LINE__);
    CHECK(duplicate_input_delivery.errors.size() == 1);
    CHECK(duplicate_input_delivery.graph.components.empty());
}

void TestMissingRequired() {
    const std::string text = JoinLines({
        "channel c {",
        "    history: 4",
        "}",
        "",
        "component d {",
        "    inputs: []",
        "}",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    ExpectErrorAt(result, "缺少必填键 \"payload_bytes\"", 1, __LINE__);
    ExpectErrorAt(result, "缺少必填键 \"delivery\"", 1, __LINE__);
    ExpectErrorAt(result, "缺少必填键 \"process\"", 5, __LINE__);
    ExpectErrorAt(result, "缺少必填键 \"period_ms\"", 5, __LINE__);
    ExpectErrorAt(result, "缺少必填键 \"wcet_us\"", 5, __LINE__);
    CHECK(result.errors.size() == 5);
    CHECK(result.graph.channels.empty());
    CHECK(result.graph.components.empty());
}

void TestNumericErrors() {
    const std::string text = JoinLines({
        "channel big {",
        "    payload_bytes: 999999999999999999999",
        "    history: -1",
        "    delivery: queue",
        "}",
        "",
        "component timer {",
        "    process: p",
        "    period_ms: 1e999",
        "    wcet_us: 10",
        "}",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    ExpectErrorAt(result, "超出 size_t", 2, __LINE__);
    ExpectErrorAt(result, "非负十进制整数", 3, __LINE__);
    ExpectErrorAt(result, "超出 double", 9, __LINE__);
    CHECK(result.errors.size() == 3);
    CHECK(result.graph.channels.empty());
    CHECK(result.graph.components.empty());
}

void TestInvalidDelivery() {
    const ParseResult result = Parse(JoinLines({
        "channel c {",
        "    payload_bytes: 64",
        "    delivery: fifo",
        "}",
    }));
    CHECK(!result.ok);
    ExpectErrorAt(result, "delivery", 3, __LINE__);
    ExpectErrorAt(result, "fifo", 3, __LINE__);
    ExpectErrorAt(result, "latest 或 queue", 3, __LINE__);
    CHECK(result.errors.size() == 1);
    CHECK(result.graph.channels.empty());
}

void TestEmptyInput() {
    const ParseResult empty = Parse("");
    CHECK(!empty.ok);
    CHECK(empty.errors.size() == 1);
    if (empty.errors.size() == 1) {
        CHECK(empty.errors[0].line == 1);
        CHECK(empty.errors[0].column == 1);
        CHECK(Contains(empty.errors[0].message, "配置为空"));
    }
    CHECK(empty.graph.channels.empty());
    CHECK(empty.graph.components.empty());

    const ParseResult comments_only = Parse("# 只有注释\n\n    \n\t\n");
    CHECK(!comments_only.ok);
    ExpectErrorAt(comments_only, "配置为空", 1, __LINE__);

    const ParseResult deploy_only = Parse(JoinLines({
        "deploy {",
        "    cpu_threshold: 0.5",
        "}",
    }));
    CHECK(!deploy_only.ok);
    ExpectErrorAt(deploy_only, "配置为空", 1, __LINE__);
}

// ---- 4. 多个错误一次报全 --------------------------------------------------

void TestMultipleErrors() {
    const std::string text = JoinLines({
        "channel first {",
        "    payload_bytes: 1024",
        "    delivery: fifo",
        "}",
        "",
        "channel third {",
        "    mystery: 1",
        "    payload_bytes: 64",
        "    delivery: queue",
        "}",
        "",
        "component lonely {",
        "    process: p",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "    inputs: [a, b",
        "}",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    CHECK(result.errors.size() >= 3);
    ExpectErrorAt(result, "fifo", 3, __LINE__);
    ExpectErrorAt(result, "mystery", 7, __LINE__);
    ExpectErrorAt(result, "列表缺少 ]", 16, __LINE__);
    CHECK(result.graph.channels.empty());
    CHECK(result.graph.components.empty());
}

// ---- 5. 注释、引号内的 #、结构恢复 ---------------------------------------

void TestCommentsAndQuotedHash() {
    const std::string text = JoinLines({
        "# 顶层注释",
        "channel \"raw#points\" {    # 名字里有 #，必须加引号",
        "    payload_bytes: 256     # 64 的 4 倍",
        "    history: 1",
        "    delivery: latest       # 这里写 queue 也只是注释",
        "    subscribers: 1",
        "}",
        "",
        "component \"det#ector\" {",
        "    process: \"perception#fast\"",
        "    inputs: [\"raw#points\"]",
        "    outputs: []",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "}",
        "",
        "deploy {  # deploy 也可以有行尾注释",
        "    process \"perception#fast\" {",
        "        memory_pool_bytes: 4096",
        "    }",
        "}",
    });
    const ParseResult result = Parse(text);
    ExpectOk(result, __LINE__);
    if (result.graph.channels.size() != 1 || result.graph.components.size() != 1) {
        Fail(__FILE__, __LINE__, "层数不符：\n" + FormatErrors(result));
        return;
    }
    CHECK(result.graph.channels[0].name == "raw#points");
    CHECK(result.graph.channels[0].delivery == Delivery::kLatest);
    CHECK(result.graph.components[0].name == "det#ector");
    CHECK(result.graph.components[0].process == "perception#fast");
    CHECK(result.graph.components[0].inputs.size() == 1);
    if (result.graph.components[0].inputs.size() == 1) {
        CHECK(result.graph.components[0].inputs[0] == "raw#points");
    }
    CHECK(result.graph.process_pool_bytes.size() == 1);
    if (result.graph.process_pool_bytes.size() == 1) {
        const auto pool = result.graph.process_pool_bytes.find("perception#fast");
        CHECK(pool != result.graph.process_pool_bytes.end() && pool->second == 4096);
    }
}

void TestStructuralRecovery() {
    const std::string text = JoinLines({
        "widget unsupported {",  // 1: 未知块，整块跳过
        "    payload_bytes: 1",  // 2: 不应单独报错
        "}",                     // 3
        "channel ok {",          // 4: 后续块应正常解析
        "    payload_bytes: 64",
        "    delivery: queue",
        "}",
        "}",               // 8: 多余的 }
        "channel broken",  // 9: 块头缺少 {
        "    payload_bytes: 64",
        "    delivery: queue",
    });
    const ParseResult result = Parse(text);
    CHECK(!result.ok);
    ExpectErrorAt(result, "未知块类型", 1, __LINE__);
    ExpectErrorAt(result, "多余的 }", 8, __LINE__);
    ExpectErrorAt(result, "块头", 9, __LINE__);
    CHECK(result.graph.channels.size() == 1);
    if (result.graph.channels.size() == 1) {
        CHECK(result.graph.channels[0].name == "ok");
        CHECK(result.graph.channels[0].payload_bytes == 64);
        CHECK(result.graph.channels[0].delivery == Delivery::kQueue);
    }
}

// ---- 6. 健壮性 ------------------------------------------------------------

void TestRobustness() {
    // 超长行：必须报错，不能崩溃或静默接受。
    std::string long_line = "channel x {\n";
    long_line += std::string(70000, 'a');
    long_line += "\n}\n";
    const ParseResult long_result = Parse(long_line);
    CHECK(!long_result.ok);
    ExpectErrorAt(long_result, "超过单行上限", 2, __LINE__);

    // 二进制乱码（含 NUL）：不崩溃，返回带行列号的错误。
    const ParseResult binary = Parse(std::string("\x00\x01\x02", 3));
    CHECK(!binary.ok);
    CHECK(!binary.errors.empty());
    ExpectErrorAt(binary, "控制字符", 1, __LINE__);

    // 未闭合字符串。
    const ParseResult quote = Parse(JoinLines({
        "channel \"points {",
        "    payload_bytes: 64",
        "}",
    }));
    CHECK(!quote.ok);
    ExpectErrorAt(quote, "字符串没有闭合", 1, __LINE__);

    // 引号内的原始控制字符必须报错；显式 \xNN 转义则允许。
    std::string quoted_control = "channel \"a";
    quoted_control.push_back(static_cast<char>(0x01));
    quoted_control += "b\" {\n    payload_bytes: 64\n    delivery: queue\n}\n";
    const ParseResult raw_control = Parse(quoted_control);
    CHECK(!raw_control.ok);
    ExpectErrorAt(raw_control, "未转义的控制字符", 1, __LINE__);

    const ParseResult escaped_control = Parse(JoinLines({
        "channel \"a\\x01b\" {",
        "    payload_bytes: 1",
        "    delivery: latest",
        "}",
    }));
    ExpectOk(escaped_control, __LINE__);
    CHECK(escaped_control.graph.channels.size() == 1);
    if (escaped_control.graph.channels.size() == 1) {
        const std::string& name = escaped_control.graph.channels[0].name;
        CHECK(name.size() == 3);
        CHECK(name.size() == 3 && name[1] == static_cast<char>(0x01));
    }

    // 键与冒号之间缺冒号。
    const ParseResult colon = Parse(JoinLines({
        "channel a {",
        "    payload_bytes 64",
        "    delivery: queue",
        "}",
    }));
    CHECK(!colon.ok);
    ExpectErrorAt(colon, "缺少冒号", 2, __LINE__);
    ExpectErrorAt(colon, "缺少必填键 \"payload_bytes\"", 1, __LINE__);

    // 列表末尾多逗号。
    const ParseResult trailing_comma = Parse(JoinLines({
        "component c {",
        "    process: p",
        "    period_ms: 10",
        "    wcet_us: 100",
        "    inputs: [a,]",
        "}",
    }));
    CHECK(!trailing_comma.ok);
    ExpectErrorAt(trailing_comma, "列表末尾多了逗号", 5, __LINE__);

    // 标量后面多写一个值。
    const ParseResult extra_value = Parse(JoinLines({
        "channel a {",
        "    payload_bytes: 64 128",
        "    delivery: queue",
        "}",
    }));
    CHECK(!extra_value.ok);
    ExpectErrorAt(extra_value, "多余内容", 2, __LINE__);

    // 值需要裸词，带引号的数字应被拒绝。
    const ParseResult quoted_number = Parse(JoinLines({
        "channel a {",
        "    payload_bytes: \"64\"",
        "    delivery: queue",
        "}",
    }));
    CHECK(!quoted_number.ok);
    ExpectErrorAt(quoted_number, "需要不带引号的裸词", 2, __LINE__);

    // 确定性伪随机字节串：含 NUL、控制字符、孤立花括号/引号/冒号等。
    // 解析器对任何输入都不得崩溃或抛异常；ok == false 时必须有错误可看。
    uint32_t seed = 0x51ED270Bu;
    for (int iteration = 0; iteration < 200; ++iteration) {
        seed = seed * 1664525u + 1013904223u;
        const size_t length = static_cast<size_t>((seed >> 8) % 64);
        std::string random_text;
        random_text.reserve(length);
        for (size_t index = 0; index < length; ++index) {
            seed = seed * 1664525u + 1013904223u;
            const unsigned char byte = static_cast<unsigned char>((seed >> 16) & 0xFFu);
            random_text.push_back(static_cast<char>(byte));
        }
        const ParseResult fuzz = Parse(random_text);
        CHECK(fuzz.ok || !fuzz.errors.empty());
    }
}

// ---- 7. ParseFile ---------------------------------------------------------

void TestFileInput() {
    const ParseResult missing = ParseFile("__keel_config_missing__.cfg");
    CHECK(!missing.ok);
    CHECK(!missing.errors.empty());
    if (!missing.errors.empty()) {
        CHECK(missing.errors[0].line == 1);
        CHECK(missing.errors[0].column == 1);
        CHECK(Contains(missing.errors[0].message, "无法打开配置文件"));
    }

    const char* path = "config_test.tmp.cfg";
    {
        std::ofstream out(path, std::ios::binary);
        CHECK(out.good());
        // UTF-8 BOM + CRLF：解析器必须容忍的两种“隐形字节”。
        out.put(static_cast<char>(0xEF));
        out.put(static_cast<char>(0xBB));
        out.put(static_cast<char>(0xBF));
        out << "channel file_input {\r\n"
               "    payload_bytes: 128\r\n"
               "    delivery: queue\r\n"
               "}\r\n"
               "component file_component {\r\n"
               "    process: p\r\n"
               "    period_ms: 10\r\n"
               "    wcet_us: 1000\r\n"
               "}\r\n";
        CHECK(out.good());
    }
    const ParseResult from_file = ParseFile(path);
    (void)std::remove(path);
    ExpectOk(from_file, __LINE__);
    CHECK(from_file.graph.channels.size() == 1);
    CHECK(from_file.graph.components.size() == 1);
    if (!from_file.ok) {
        Fail(__FILE__, __LINE__, "临时配置文件解析失败：\n" + FormatErrors(from_file));
    }

    // 空文件：ParseFile 也要返回带行号的结构化错误，而不是 ok。
    {
        std::ofstream out(path, std::ios::binary);
        CHECK(out.good());
    }
    const ParseResult empty_file = ParseFile(path);
    (void)std::remove(path);
    CHECK(!empty_file.ok);
    CHECK(!empty_file.errors.empty());
    ExpectErrorAt(empty_file, "配置为空", 1, __LINE__);
}

// ---- 8. 与 deploy::Validate 的衔接 ---------------------------------------

void TestValidateIntegration() {
    const std::string text = JoinLines({
        "channel raw {",
        "    payload_bytes: 256",
        "    history: 1",
        "    delivery: latest",
        "    subscribers: 1",
        "}",
        "",
        "channel objects {",
        "    payload_bytes: 4096",
        "    history: 2",
        "    delivery: queue",
        "    subscribers: 1",
        "}",
        "",
        "component source {",
        "    process: perception",
        "    inputs: []",
        "    outputs: [raw]",
        "    period_ms: 10",
        "    wcet_us: 1000",
        "}",
        "",
        "component detector {",
        "    process: perception",
        "    inputs: [raw]",
        "    outputs: [objects]",
        "    period_ms: 20",
        "    wcet_us: 4000",
        "}",
        "",
        "component sink {",
        "    process: planner",
        "    inputs: [objects]",
        "    outputs: []",
        "    period_ms: 50",
        "    wcet_us: 5000",
        "}",
        "",
        "deploy {",
        "    process perception {",
        "        memory_pool_bytes: 268435456",
        "    }",
        "    process planner {",
        "        memory_pool_bytes: 8388608",
        "    }",
        "}",
    });
    const ParseResult result = Parse(text);
    ExpectOk(result, __LINE__);
    const std::vector<Diagnostic> diagnostics = keel::deploy::Validate(result.graph);
    ++g_checks;
    if (!diagnostics.empty()) {
        Fail(
            __FILE__, __LINE__,
            "合法配置经 deploy::Validate 不应有诊断，实际：\n" + keel::deploy::Format(diagnostics));
    }
}

// ---- 9. 通道安全开关（auth / integrity） ----------------------------------
//
// 这两个键与 YAML 的同名键逐字同义（映射都走 deploy::ParseAuthMode /
// ParseIntegrity）。本组断言三件事：
//   1. 取值能落到 ChannelSpec 上，且不写就是 none / off；
//   2. 写错（大小写、true/false、拼错模式）**报错而不是降级**——"以为开了认证"
//      比"配置被拒绝"危险得多；
//   3. 解析结果经 deploy::Validate 得到的是同一个枚举（mac32 → W_AUTH_MAC32_WEAK），
//      即解析器与校验器没有各写一套值表。
void TestChannelSecurityKeys() {
    // 正例：两个键各取一个非默认值。
    {
        const ParseResult result = Parse(JoinLines({
            "channel guarded {",
            "    payload_bytes: 4096",
            "    delivery: queue",
            "    auth: mac32",
            "    integrity: on",
            "}",
            "component source {",
            "    process: p",
            "    outputs: [guarded]",
            "    period_ms: 10",
            "    wcet_us: 1000",
            "}",
            "component sink {",
            "    process: p",
            "    inputs: [guarded]",
            "    period_ms: 10",
            "    wcet_us: 1000",
            "}",
        }));
        ExpectOk(result, __LINE__);
        if (result.graph.channels.size() == 1) {
            CHECK(result.graph.channels[0].auth == AuthMode::kMac32);
            CHECK(result.graph.channels[0].integrity == Integrity::kOn);
        } else {
            Fail(__FILE__, __LINE__, "通道数不是 1：\n" + FormatErrors(result));
        }
        // mac32 是降级安全档：校验器必须给出 W_AUTH_MAC32_WEAK。这条同时证明
        // "解析器写进图谱的枚举"就是校验器认识的那一个（两处各写一套值表时会露馅）。
        bool weak_warning = false;
        for (const Diagnostic& diagnostic : keel::deploy::Validate(result.graph)) {
            if (diagnostic.code == "W_AUTH_MAC32_WEAK") {
                weak_warning = true;
            }
        }
        CHECK(weak_warning);
    }

    // 不写：默认 none / off，且序列化里显式写出默认值（规范化输出约定）。
    {
        const ParseResult result = Parse(JoinLines({
            "channel plain {",
            "    payload_bytes: 64",
            "    delivery: latest",
            "}",
        }));
        ExpectOk(result, __LINE__);
        CHECK(result.graph.channels.size() == 1);
        if (result.graph.channels.size() == 1) {
            CHECK(result.graph.channels[0].auth == AuthMode::kNone);
            CHECK(result.graph.channels[0].integrity == Integrity::kOff);
        }
        const std::string text = Serialize(result.graph);
        CHECK(Contains(text, "auth: none"));
        CHECK(Contains(text, "integrity: off"));
    }

    // 负例：模式拼错。行号必须指到值所在的那一行，且整个 channel 块被丢弃
    // （不返回半成品：auth 留在默认 none 上会让调用方以为"这条通道不认证"）。
    {
        const ParseResult result = Parse(JoinLines({
            "channel broken {",
            "    payload_bytes: 64",
            "    delivery: latest",
            "    auth: mac65",
            "}",
        }));
        CHECK(!result.ok);
        ExpectErrorAt(result, "auth", 4, __LINE__);
        ExpectErrorAt(result, "none、mac32 或 mac64", 4, __LINE__);
        CHECK(result.graph.channels.empty());
    }

    // 负例：integrity 只认 off / on。大小写敏感，布尔字面量也不接受——一个概念
    // 只留一种拼法（与 yaml.h 的同名键同一决策）。
    for (const char* bad : {"    integrity: true", "    integrity: ON", "    integrity: 1"}) {
        const ParseResult result = Parse(JoinLines({
            "channel a {",
            "    payload_bytes: 64",
            "    delivery: latest",
            bad,
        }));
        CHECK(!result.ok);
        const ParseError* error = FindError(result, "只允许 off 或 on");
        CHECK(error != nullptr);
        if (error != nullptr) {
            CHECK(error->line == 4);
        }
    }

    // 重复声明同一个键：与其它键同一套规则（重复的键一律拒绝）。
    {
        const ParseResult result = Parse(JoinLines({
            "channel a {",
            "    payload_bytes: 64",
            "    delivery: latest",
            "    auth: none",
            "    auth: mac64",
            "}",
        }));
        CHECK(!result.ok);
        ExpectErrorAt(result, "重复的键", 5, __LINE__);
    }
}

void Run(const char* name, void (*test)()) {
    const int before = g_failures;
    test();
    std::printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
}

}  // namespace

int main() {
    std::printf("== keel::config 部署配置解析器测试 ==\n");
    Run("完整合法配置字段核对", TestCompleteConfig);
    Run("Serialize/Parse 往返", TestRoundTrip);
    Run("未闭合花括号", TestUnclosedBrace);
    Run("未知键导致缺键", TestUnknownKey);
    Run("重复 channel/component/process/键", TestDuplicateDefinitions);
    Run("缺失必填字段", TestMissingRequired);
    Run("数值溢出与非法整数", TestNumericErrors);
    Run("非法 delivery 取值", TestInvalidDelivery);
    Run("空文件/纯注释/仅 deploy", TestEmptyInput);
    Run("多个错误一次报全", TestMultipleErrors);
    Run("注释与引号内的 #", TestCommentsAndQuotedHash);
    Run("未知块整体跳过与恢复", TestStructuralRecovery);
    Run("超长行/乱码/字符串/列表错误", TestRobustness);
    Run("ParseFile 文件与空文件", TestFileInput);
    Run("解析结果喂给 deploy::Validate", TestValidateIntegration);
    Run("通道安全开关 auth/integrity", TestChannelSecurityKeys);
    std::printf("检查 %d 项，失败 %d 项\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
