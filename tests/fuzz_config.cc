// Keel 部署配置解析模块（include/keel/config.h）的模糊测试。
//
// 被测入口：`keel::config::Parse(text)` —— 它吃的是**不可信文本**（人写的配置、
// 也可能来自被篡改的部署包），承诺"任何输入都返回结构体，不抛异常、不 abort"。
//
// 三类变异策略（各占 1/3 迭代）：
//   1. 随机字节：从"配置语法字符表"里随机取字符，掺少量真正的随机字节
//      （非法 UTF-8、控制字符、NUL）；
//   2. 位翻转：从一份合法配置出发翻 1..4 个 bit；
//   3. 结构破坏：截断 / 插入片段 / 删除区间 / 复制整行 / 数字改大改小
//      （对应"长度字段改大/改小"：payload_bytes、period_ms 这类数值字段）/
//      追加深层花括号 / 打断引号。
//
// 断言的不变量：
//   I1 ok 与 errors 严格对应：ok == true 必须 errors 为空，ok == false 必须至少一条；
//   I2 每条错误的 line / column >= 1、message 非空，错误条数不超过 kMaxErrors；
//   I3 graph 里**永远**不出现空名字（通道名、组件名、组件所在进程、inputs /
//      outputs 元素、input_delivery 的通道名）——即使 ok == false，半成品也不许
//      带空名混进 graph；
//   I4 ok == true 时：通道名互不重复、组件名互不重复（重复定义必须报错）；
//   I5 往返一致：ok == true 时 Parse(Serialize(graph)) 必须仍为 ok，且逐字段相等
//      （NaN 按 IEEE 语义单独比较）；
//   I6 病态输入（1 MB 单行、10000 层花括号、空文件、纯 NUL、超长行、非法
//      UTF-8、BOM、CRLF……）不能崩、不能挂死。
//
// 运行：fuzz_config [--iters N] [--seed S] [--time 秒] [--corpus DIR]
//                   [--replay FILE] [--demo-crash=segv|fpe|abort]
//   默认 50000 次 / seed=12345；长时间跑用 --iters 3000000 --time 600。
//   同一 seed 的第 N 个输入由 DeriveSeed(seed, N) 唯一决定，逐字节可复现。
//   失败输入落到 <corpus>/config/<seed>.bin（默认 build/fuzz/corpus），
//   崩溃时的输入与完整栈见 <corpus>/config/crash-report.log。

#include "keel/config.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "fuzz_common.h"
#include "fuzz_driver.h"

namespace {

using keel::config::ParseResult;

/// 合法样本：覆盖 channel / component / deploy / process 四类块与所有可选键。
const char* const kSampleConfig =
    "# Keel 示例部署配置（fuzz_config 的合法样本）\n"
    "\n"
    "channel points {\n"
    "    payload_bytes: 262144\n"
    "    history: 4\n"
    "    delivery: queue\n"
    "    subscribers: 2\n"
    "    many: false\n"
    "}\n"
    "\n"
    "channel objects {\n"
    "    payload_bytes: 4096\n"
    "    delivery: latest\n"
    "}\n"
    "\n"
    "component detector {\n"
    "    process: perception\n"
    "    inputs: [points]\n"
    "    outputs: [objects]\n"
    "    period_ms: 20\n"
    "    wcet_us: 5000\n"
    "    let: false\n"
    "    jitter_bound_ms: 2.5\n"
    "    input_delivery: points queue\n"
    "}\n"
    "\n"
    "component tracker {\n"
    "    process: perception\n"
    "    inputs: [objects]\n"
    "    outputs: [points]\n"
    "    period_ms: 40.5\n"
    "    wcet_us: 9000\n"
    "}\n"
    "\n"
    "deploy {\n"
    "    cpu_threshold: 0.9\n"
    "    process perception {\n"
    "        memory_pool_bytes: 268435456\n"
    "    }\n"
    "}\n";

/// 随机文本用的字母表：配置语法里的关键字、结构字符、数字与引号。
const char* const kAlphabet =
    "channel component deploy process payload_bytes history delivery subscribers many "
    "inputs outputs period_ms wcet_us let jitter_bound_ms input_delivery cpu_threshold "
    "memory_pool_bytes latest queue true false "
    "\"{}[]:, #\\\n\r\t0123456789.-+eExnaif_. ";

/// 结构破坏可以插入的片段。
const char* const kSnippets[] = {
    "{",
    "}",
    "[",
    "]",
    ":",
    ",",
    "\"",
    "\\",
    "#",
    "\n",
    "\r\n",
    "channel x {\n",
    "component y {\n",
    "deploy {\n",
    "process z {\n",
    "payload_bytes: 999999999999999999999999999\n",
    "period_ms: nan\n",
    "wcet_us: -1\n",
    "inputs: [a, b]\n",
    "input_delivery: a queue\n",
    "memory_pool_bytes: 0\n",
    "\"\\xFF\"",
    "\"unterminated",
    "\t\t\t",
};

constexpr size_t kSnippetCount = sizeof kSnippets / sizeof kSnippets[0];

// ---------------------------------------------------------------- 统计

struct SpecialResult {
    std::string name;
    size_t bytes = 0;
    double milliseconds = 0.0;
    bool survived = true;
};

struct ConfigState {
    // ---- 主循环统计 ----
    size_t ok_count = 0;
    size_t rejected_count = 0;
    size_t total_errors = 0;
    size_t max_errors = 0;
    size_t channels_seen = 0;
    size_t components_seen = 0;
    size_t roundtrips = 0;
    size_t roundtrip_field_checks = 0;
    size_t name_checks = 0;
    size_t duplicate_checks = 0;

    // ---- 病态输入 ----
    std::vector<SpecialResult> specials;

    // ---- 结构破坏算子使用情况 ----
    size_t text_op_counts[8] = {};
};

// ---------------------------------------------------------------- 定点检查

bool SameDouble(double left, double right) {
    if (std::isnan(left) || std::isnan(right)) {
        return std::isnan(left) && std::isnan(right);
    }
    return left == right;
}

/// I3/I4：graph 里的名字必须非空；ok 时还不许重名。
void CheckGraphNames(ConfigState& state, const ParseResult& result) {
    std::set<std::string> channel_names;
    std::set<std::string> component_names;
    for (const keel::deploy::ChannelSpec& channel : result.graph.channels) {
        ++state.name_checks;
        FUZZ_CHECK_MSG(!channel.name.empty(), "graph 里出现了空名字的 channel");
        if (result.ok) {
            ++state.duplicate_checks;
            FUZZ_CHECK_MSG(channel_names.insert(channel.name).second,
                           "ok=true 但通道名重复了：" + channel.name);
        }
    }
    for (const keel::deploy::ComponentSpec& component : result.graph.components) {
        ++state.name_checks;
        FUZZ_CHECK_MSG(!component.name.empty(), "graph 里出现了空名字的 component");
        FUZZ_CHECK_MSG(!component.process.empty(),
                       "component \"" + component.name + "\" 的 process 为空");
        for (const std::string& name : component.inputs) {
            FUZZ_CHECK_MSG(!name.empty(), "inputs 里出现了空通道名");
        }
        for (const std::string& name : component.outputs) {
            FUZZ_CHECK_MSG(!name.empty(), "outputs 里出现了空通道名");
        }
        for (const auto& entry : component.input_delivery) {
            FUZZ_CHECK_MSG(!entry.first.empty(), "input_delivery 里出现了空通道名");
        }
        if (result.ok) {
            ++state.duplicate_checks;
            FUZZ_CHECK_MSG(component_names.insert(component.name).second,
                           "ok=true 但组件名重复了：" + component.name);
        }
    }
}

/// I5：Parse(Serialize(graph)) 必须仍为 ok，且逐字段相等。
void CheckRoundTrip(ConfigState& state, const ParseResult& result, size_t text_bytes) {
    // 只在解析成功、且原文不大时做（序列化 + 二次解析是 2 倍开销）。
    if (!result.ok || text_bytes > 8192) {
        return;
    }
    ++state.roundtrips;
    const std::string serialized = keel::config::Serialize(result.graph);
    const ParseResult again = keel::config::Parse(serialized);
    if (!again.ok) {
        std::string detail = "Serialize 生成的规范文本无法 Parse 回来：";
        if (!again.errors.empty()) {
            detail += again.errors.front().message;
        }
        detail += "\n---- 序列化文本 ----\n" + serialized;
        FUZZ_FAIL(detail);
        return;
    }

    const keel::deploy::GraphSpec& before = result.graph;
    const keel::deploy::GraphSpec& after = again.graph;
    ++state.roundtrip_field_checks;
    FUZZ_CHECK_MSG(before.channels.size() == after.channels.size(), "往返后 channel 数量不一致");
    FUZZ_CHECK_MSG(before.components.size() == after.components.size(),
                   "往返后 component 数量不一致");
    FUZZ_CHECK_MSG(SameDouble(before.cpu_threshold, after.cpu_threshold),
                   "往返后 cpu_threshold 不一致");
    FUZZ_CHECK_MSG(before.process_pool_bytes == after.process_pool_bytes,
                   "往返后 process_pool_bytes 不一致");

    const size_t channels = std::min(before.channels.size(), after.channels.size());
    for (size_t index = 0; index < channels; ++index) {
        const keel::deploy::ChannelSpec& left = before.channels[index];
        const keel::deploy::ChannelSpec& right = after.channels[index];
        ++state.roundtrip_field_checks;
        FUZZ_CHECK_MSG(left.name == right.name, "往返后通道名不一致");
        FUZZ_CHECK_MSG(left.payload_bytes == right.payload_bytes,
                       "往返后 payload_bytes 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.history == right.history, "往返后 history 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.delivery == right.delivery,
                       "往返后 delivery 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.subscribers == right.subscribers,
                       "往返后 subscribers 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.many == right.many, "往返后 many 不一致（" + left.name + "）");
    }

    const size_t components = std::min(before.components.size(), after.components.size());
    for (size_t index = 0; index < components; ++index) {
        const keel::deploy::ComponentSpec& left = before.components[index];
        const keel::deploy::ComponentSpec& right = after.components[index];
        ++state.roundtrip_field_checks;
        FUZZ_CHECK_MSG(left.name == right.name, "往返后组件名不一致");
        FUZZ_CHECK_MSG(left.process == right.process, "往返后 process 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.inputs == right.inputs, "往返后 inputs 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.outputs == right.outputs, "往返后 outputs 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(SameDouble(left.period_ms, right.period_ms),
                       "往返后 period_ms 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(SameDouble(left.wcet_us, right.wcet_us),
                       "往返后 wcet_us 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.let == right.let, "往返后 let 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(SameDouble(left.jitter_bound_ms, right.jitter_bound_ms),
                       "往返后 jitter_bound_ms 不一致（" + left.name + "）");
        FUZZ_CHECK_MSG(left.input_delivery == right.input_delivery,
                       "往返后 input_delivery 不一致（" + left.name + "）");
    }
}

// ---------------------------------------------------------------- 文本结构破坏

/// 找一段连续数字并替换成 replacement；找不到数字时退化成插入。
bool ReplaceNumber(fuzz::Rng& rng, std::string* text, const char* replacement) {
    if (text->empty()) {
        return false;
    }
    const size_t start = rng.Below(text->size());
    size_t begin = 0;
    bool found = false;
    for (size_t offset = 0; offset < text->size(); ++offset) {
        const size_t at = (start + offset) % text->size();
        if ((*text)[at] >= '0' && (*text)[at] <= '9') {
            begin = at;
            found = true;
            break;
        }
    }
    if (!found) {
        text->insert(rng.Below(text->size() + 1), replacement);
        return true;
    }
    size_t end = begin;
    while (end < text->size() && (*text)[end] >= '0' && (*text)[end] <= '9') {
        ++end;
    }
    text->replace(begin, end - begin, replacement);
    return true;
}

/// 在随机位置复制一整行（制造重复键 / 重复块）。
bool DuplicateLine(fuzz::Rng& rng, std::string* text) {
    if (text->empty()) {
        return false;
    }
    const size_t at = rng.Below(text->size());
    size_t begin = text->rfind('\n', at);
    begin = (begin == std::string::npos) ? 0 : begin + 1;
    size_t end = text->find('\n', at);
    if (end == std::string::npos) {
        end = text->size();
    }
    if (end <= begin) {
        return false;
    }
    const std::string line = text->substr(begin, end - begin + 1);
    text->insert(end + 1 > text->size() ? text->size() : end + 1, line);
    return true;
}

const char* const kTextOpNames[8] = {"truncate",       "insert-snippet", "delete-range",
                                     "duplicate-line", "grow-number",    "shrink-number",
                                     "deep-braces",    "break-quote"};

/// 结构破坏（文本版）：返回算子下标（见 kTextOpNames）。
size_t MutateText(fuzz::Rng& rng, std::string* text) {
    const size_t op = rng.Below(8);
    switch (op) {
        case 0: {  // 截断（保证变短）
            if (!text->empty()) {
                text->resize(rng.Below(text->size()));
            }
            break;
        }
        case 1: {  // 插入片段
            const std::string snippet = kSnippets[rng.Below(kSnippetCount)];
            text->insert(rng.Below(text->size() + 1), snippet);
            break;
        }
        case 2: {  // 删除一段
            if (text->size() >= 2) {
                const size_t begin = rng.Below(text->size());
                const size_t count = rng.InRange(1, text->size() - begin);
                text->erase(begin, count);
            }
            break;
        }
        case 3: {  // 复制整行
            if (!DuplicateLine(rng, text)) {
                text->insert(rng.Below(text->size() + 1), kSnippets[rng.Below(kSnippetCount)]);
            }
            break;
        }
        case 4: {  // 数字改大（长度/尺寸字段涨到溢出 size_t）
            static const char* const kHuge[] = {"999999999999999999999999999",
                                                "18446744073709551616",  // 2^64
                                                "4294967296", "65536", "1e999"};
            ReplaceNumber(rng, text, kHuge[rng.Below(sizeof kHuge / sizeof kHuge[0])]);
            break;
        }
        case 5: {  // 数字改小（含负数、0）
            static const char* const kTiny[] = {"0", "-1", "1", "0.000001", "-0"};
            ReplaceNumber(rng, text, kTiny[rng.Below(sizeof kTiny / sizeof kTiny[0])]);
            break;
        }
        case 6: {  // 追加深层花括号（10000 层的定点用例在病态输入里）
            const size_t depth = rng.InRange(1, 64);
            text->append(depth, '{');
            break;
        }
        default: {  // 打断引号 / 转义
            static const char* const kQuoteBreakers[] = {"\"", "\\", "\"\\x", "\\x",
                                                         "\"unterminated"};
            text->insert(
                rng.Below(text->size() + 1),
                kQuoteBreakers[rng.Below(sizeof kQuoteBreakers / sizeof kQuoteBreakers[0])]);
            break;
        }
    }
    return op;
}

// ---------------------------------------------------------------- 变异

void PrepareConfig(fuzz::Rng& rng, fuzz::Strategy strategy, std::vector<uint8_t>* input,
                   void* state_pointer) {
    ConfigState& state = *static_cast<ConfigState*>(state_pointer);
    const std::string sample(kSampleConfig);
    switch (strategy) {
        case fuzz::Strategy::kRandomBytes: {
            *input = fuzz::RandomText(rng, 256, kAlphabet);
            fuzz::g_context.operation = "random";
            break;
        }
        case fuzz::Strategy::kBitFlip: {
            std::vector<uint8_t> bytes(
                reinterpret_cast<const uint8_t*>(sample.data()),
                reinterpret_cast<const uint8_t*>(sample.data()) + sample.size());
            fuzz::FlipBits(rng, &bytes, 4);
            *input = std::move(bytes);
            fuzz::g_context.operation = "flip-bits";
            break;
        }
        case fuzz::Strategy::kStructure: {
            std::string text = sample;
            // 偶尔从"随机文本"起步再破坏，避免结构破坏永远只在合法骨架附近打转
            if (rng.Percent(25)) {
                const std::vector<uint8_t> random_text = fuzz::RandomText(rng, 128, kAlphabet);
                text.assign(reinterpret_cast<const char*>(random_text.data()), random_text.size());
            }
            const size_t operation = MutateText(rng, &text);
            ++state.text_op_counts[operation];
            fuzz::g_context.operation = kTextOpNames[operation];
            input->assign(reinterpret_cast<const uint8_t*>(text.data()),
                          reinterpret_cast<const uint8_t*>(text.data()) + text.size());
            break;
        }
    }
    fuzz::SetInput(input->data(), input->size());
}

// ---------------------------------------------------------------- 断言主逻辑

void ExecuteConfig(void* state_pointer, const uint8_t* data, size_t size) {
    ConfigState& state = *static_cast<ConfigState*>(state_pointer);
    const std::string text(reinterpret_cast<const char*>(data), size);

    const ParseResult result = keel::config::Parse(text);

    // I1：ok 与 errors 严格对应
    if (result.ok) {
        ++state.ok_count;
        FUZZ_CHECK_MSG(result.errors.empty(), "ok=true 却带了错误");
    } else {
        ++state.rejected_count;
        FUZZ_CHECK_MSG(!result.errors.empty(), "ok=false 却没有给出任何错误");
    }

    // I2：错误条数与行列号
    state.total_errors += result.errors.size();
    state.max_errors = std::max(state.max_errors, result.errors.size());
    FUZZ_CHECK_MSG(result.errors.size() <= keel::config::detail::kMaxErrors,
                   "错误条数超过 kMaxErrors 上限");
    for (const keel::config::ParseError& error : result.errors) {
        FUZZ_CHECK_MSG(error.line >= 1, "错误行号小于 1");
        FUZZ_CHECK_MSG(error.column >= 1, "错误列号小于 1");
        FUZZ_CHECK_MSG(!error.message.empty(), "错误信息为空");
    }

    // I3 / I4：graph 内容
    state.channels_seen += result.graph.channels.size();
    state.components_seen += result.graph.components.size();
    CheckGraphNames(state, result);

    // I5：往返一致（只在部分迭代上做，控制耗时）
    if (fuzz::g_context.iteration % 4 == 0) {
        CheckRoundTrip(state, result, size);
    }
}

// ---------------------------------------------------------------- 病态输入

std::vector<std::pair<std::string, std::string>> BuildSpecialCases() {
    const std::string sample(kSampleConfig);
    std::vector<std::pair<std::string, std::string>> cases;

    cases.emplace_back("空文件", std::string());
    cases.emplace_back("只有 NUL 字节", std::string(4096, '\0'));
    cases.emplace_back("1 MB 单行（无换行）", std::string(1024 * 1024, 'a'));
    cases.emplace_back("1 MB 单行全 '{'", std::string(1024 * 1024, '{'));
    cases.emplace_back("1 MB 单行全 '#'", "#" + std::string(1024 * 1024, '#'));
    cases.emplace_back("10000 层花括号（单行）", std::string(10000, '{'));
    cases.emplace_back("10000 层花括号（每行一个）", [] {
        std::string text;
        for (size_t index = 0; index < 10000; ++index) {
            text += "{\n";
        }
        return text;
    }());
    cases.emplace_back("10000 层嵌套 channel", [] {
        std::string text;
        for (size_t index = 0; index < 10000; ++index) {
            text += "channel a {\n";
        }
        return text;
    }());
    cases.emplace_back("10000 层嵌套 deploy/process", [] {
        std::string text;
        for (size_t index = 0; index < 5000; ++index) {
            text += "deploy {\n";
            text += "process p {\n";
        }
        return text;
    }());
    cases.emplace_back("10000 个多余的 '}'", [] {
        std::string text;
        for (size_t index = 0; index < 10000; ++index) {
            text += "}\n";
        }
        return text;
    }());
    cases.emplace_back("10 万空行", std::string(100000, '\n'));
    cases.emplace_back("70 KB 单行（超过 kMaxLineBytes）", std::string(70000, 'x') + "\n");
    cases.emplace_back("非法 UTF-8", std::string("\xFF\xFE\x80\x81 channel \xC0\xAF {\n"));
    cases.emplace_back("BOM + 合法配置", "\xEF\xBB\xBF" + sample);
    cases.emplace_back("CRLF 行尾", [&sample] {
        std::string text;
        for (char ch : sample) {
            if (ch == '\n') {
                text += "\r\n";
            } else {
                text.push_back(ch);
            }
        }
        return text;
    }());
    cases.emplace_back("嵌入 NUL 的合法配置",
                       [] { return std::string("channel a {\0\n}\n", 15); }());
    cases.emplace_back("未闭合字符串", "channel \"abc {\n payload_bytes: 1\n");
    cases.emplace_back("只有 deploy 块头", "deploy {\n");
    cases.emplace_back("超长名字（64 KB 单行）", "channel " + std::string(64000, 'n') + " {\n}\n");
    cases.emplace_back("全是逗号/冒号", std::string(1000, ',') + std::string(1000, ':'));
    return cases;
}

void RunSpecialCases(ConfigState& state) {
    std::vector<std::pair<std::string, std::string>> cases = BuildSpecialCases();
    for (const auto& entry : cases) {
        SpecialResult special;
        special.name = entry.first;
        special.bytes = entry.second.size();

        fuzz::BeginIteration(0, 0, fuzz::Strategy::kStructure);
        fuzz::g_context.operation = entry.first.c_str();
        fuzz::SetInput(reinterpret_cast<const uint8_t*>(entry.second.data()), entry.second.size());

        fuzz::Invocation invocation;
        invocation.execute = &ExecuteConfig;
        invocation.state = &state;
        invocation.input = reinterpret_cast<const uint8_t*>(entry.second.data());
        invocation.size = entry.second.size();

        fuzz::Stopwatch stopwatch;
        special.survived = fuzz::RunGuardedCase(invocation);
        special.milliseconds = stopwatch.Milliseconds();
        state.specials.push_back(std::move(special));
    }
}

// ---------------------------------------------------------------- 输出

void PrintSpecialCases(const ConfigState& state) {
    std::printf("\n病态输入（聚一次，硬性要求：不崩、不挂死）：\n");
    for (const SpecialResult& special : state.specials) {
        std::printf("  [%s] %-34s %9zu 字节  %8.2f ms\n", special.survived ? "OK  " : "CRASH",
                    special.name.c_str(), special.bytes, special.milliseconds);
    }
}

void PrintStats(const ConfigState& state) {
    std::printf("\n解析结果分布：\n");
    std::printf("  ok=true  %zu 次\n", state.ok_count);
    std::printf("  ok=false %zu 次\n", state.rejected_count);
    std::printf("  错误总条数 %zu（单次最多 %zu 条，上限 %zu）\n", state.total_errors,
                state.max_errors, keel::config::detail::kMaxErrors);
    std::printf("  进入 graph 的 channel %zu 个、component %zu 个\n", state.channels_seen,
                state.components_seen);
    std::printf("\n定点检查次数：\n");
    std::printf("  I3 名字非空检查          %zu\n", state.name_checks);
    std::printf("  I4 重名检查              %zu\n", state.duplicate_checks);
    std::printf("  I5 往返一致（次）        %zu，逐字段比较 %zu 次\n", state.roundtrips,
                state.roundtrip_field_checks);
    std::printf("  结构破坏算子分布：");
    for (size_t index = 0; index < sizeof kTextOpNames / sizeof kTextOpNames[0]; ++index) {
        std::printf("%s%s=%zu", index == 0 ? "" : "  ", kTextOpNames[index],
                    state.text_op_counts[index]);
    }
    std::printf("\n");
}

}  // namespace

int main(int argc, char** argv) {
    fuzz::InstallCrashHandler();
    const fuzz::LongOptions options = fuzz::ParseLongOptions(argc, argv);
    if (!options.valid) {
        std::fprintf(stderr, "参数错误：%s\n\n", options.error.c_str());
        fuzz::PrintLongUsage(argv[0]);
        return 2;
    }
    if (options.help) {
        fuzz::PrintLongUsage(argv[0]);
        return 0;
    }

    fuzz::Corpus corpus("config", options);
    if (!corpus.Prepare()) {
        std::fprintf(stderr, "语料目录不可用：%s\n", corpus.error().c_str());
        return 2;
    }
    if (!options.plain_crash) {
        fuzz::InstallCrashReporter();
    }
    if (!options.demo_crash.empty()) {
        fuzz::RunCrashDemo(options, corpus);  // 不返回：进程以信号退出
    }

    ConfigState state;
    fuzz::CaseHooks hooks;
    hooks.prepare = &PrepareConfig;
    hooks.execute = &ExecuteConfig;
    hooks.state = &state;

    if (options.replay) {
        return fuzz::RunReplay(options, hooks, &corpus, "fuzz_config");
    }

    std::printf("==== Keel config 模糊测试（config::Parse）====\n");
    fuzz::PrintRunHeader("fuzz_config", options, corpus);

    RunSpecialCases(state);
    const fuzz::RunOutcome outcome = fuzz::RunLongCases(options, hooks, &corpus, "fuzz_config");

    PrintSpecialCases(state);
    PrintStats(state);
    fuzz::PrintNotes();
    fuzz::PrintRunOutcome("fuzz_config", outcome, options, corpus);
    return fuzz::PrintSummary("fuzz_config", options.seed, outcome.iterations,
                              outcome.elapsed_ms);
}
