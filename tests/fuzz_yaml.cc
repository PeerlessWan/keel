// Keel YAML 子集解析器（include/keel/yaml.h）的模糊测试。
//
// 被测入口（三个都是"直接吃不可信文本"的公开 API）：
//   * keel::yaml::Parse(text)                      —— 语法 + 缩进 + 类型推断；
//   * keel::yaml::ParseDeployment(text)            —— 语法 + 字段映射；
//   * keel::yaml::ParseDeploymentYaml(text, graph) —— 失败不写 graph 的便捷入口。
//
// 为什么这个解析器最值得模糊：
//   它是仓库里唯一"手写、逐字节读、面向任意字节串"的解析器：所有下标运算
//   （substr / 列号 / 行尾 / 括号配对）都直接来自输入长度，一旦越界，代价恰好
//   落在部署配置的加载路径上——那是系统启动路径。而且它比 config.h 的解析器
//   新，边界条件还没被 370 项断言反复磨过。
//
// 三类变异策略（每类各占 1/3 迭代，命中数在摘要里列出）：
//   1. random-bytes：YAML 字符表 + 6% 真随机字节（非法 UTF-8 / 控制字符）；
//   2. bit-flip：从合法文档出发翻 1..4 个 bit；
//   3. structure：按 YAML 语法结构破坏（见 TextOp）：截断 / 删行 / 复制行 /
//      改缩进 / 并行 / 拆行 / 插入语法记号 / 深层嵌套 / 超长行 / 控制字节 /
//      CRLF 与孤立 CR。
//
// 断言的不变量（每条都对应文件里写明的契约，不是"看起来应该"）：
//   I1  ok == false 时 errors 至少一条；ok == true 时顶层是映射、errors 为空；
//   I2  错误条数不超过 kMaxErrors；每条错误的行列号落在源文本内、message 非空；
//   I3  文档写明的四类拒绝条件必须真的被拒绝：控制字节（除 \t）、行首 Tab、
//       超过 64 KiB 的行、超过 4 MiB 的输入；
//   I4  语法树自洽：映射的 keys/key_lines/key_columns/values 等长、键不重复、
//       列表只有 items、标量没有子节点；每个节点的行号指向真实行；
//   I5  标量交叉校验：kInt / kFloat / kBool 的取值必须与 libc 的 strtoll /
//       strtod 一致（独立实现；解析器自己用的是 from_chars）；
//   I6  Parse 与 ParseDeployment 的组合一致：Parse 失败时 ParseDeployment 必须
//       也失败且错误列表逐条相同；ParseDeployment.ok == errors.empty()；
//   I7  ParseDeploymentYaml 失败时不写 graph、空指针保护生效；
//   I8  确定性：同一输入解析两次，ok 与错误列表逐条相同；
//   I9  语义保持：只删掉"空行 / 纯注释行"的输入，判定、错误条数与每条的列号
//       必须逐条不变（注释行不参与块结构，它的缩进也不参与缩进单位推断）。
//
// 运行：
//   fuzz_yaml [--iters N] [--seed S] [--time 秒] [--corpus DIR]
//             [--replay FILE] [--demo-crash=segv|fpe|abort] [--plain-crash]
//   默认 50000 次 / seed=12345；长时间跑用 --iters 1000000 --time 600。
//   同一 seed 的第 N 个输入由 DeriveSeed(seed, N) 唯一决定，逐字节可复现。
//   失败输入落到 <corpus>/yaml/<seed>.bin（默认 build/fuzz/corpus），
//   崩溃时的输入与完整栈见 <corpus>/yaml/crash-report.log。
//
// I9 的前提：输入里不能有孤立 '\r'（否则行切分与重新拼接不是同一个文本），
// 含 '\r' 的输入直接跳过该项检查。

#include "keel/yaml.h"

#include "keel/deployment.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <vector>

#include "fuzz_common.h"
#include "fuzz_driver.h"

namespace {

using keel::yaml::Deployment;
using keel::yaml::DeploymentResult;
using keel::yaml::Node;
using keel::yaml::NodeKind;
using keel::yaml::Parse;
using keel::yaml::ParseDeployment;
using keel::yaml::ParseDeploymentYaml;
using keel::yaml::ParseError;
using keel::yaml::ParseResult;

/// 解析器写进文档的限制值。直接引用它们，避免测试与实现两处硬编码漂移。
constexpr size_t kInputLimit = keel::yaml::detail::kMaxInputBytes;
constexpr size_t kLineLimit = keel::yaml::detail::kMaxLineBytes;
constexpr size_t kErrorLimit = keel::yaml::detail::kMaxErrors;
constexpr size_t kDepthLimit = keel::yaml::detail::kMaxDepth;

// ---------------------------------------------------------------- 种子文档

/// 一份文档 + 它"应该不应该被接受"。
///
/// 合法种子是变异起点：自检会确认它们真的被接受（否则 fuzzer 可能在啃一堆
/// 本来就该失败的输入，"接受率"统计也失去意义）。病态种子列的是文件头写明的
/// "明确不支持"语法，一类一条，自检确认它们真的被拒绝而不是被静默放过。
///
/// 注意 Seed::text 是 std::string（由字面量数组长度构造），不是 const char*：
/// 第 24 个种子含 NUL，用 C 字符串会在 NUL 处截断，自检测到的就不是种子本身。
struct Seed {
    std::string text;
    bool expect_ok;

    /// 按**字面量的完整字节数**拷贝，而不是按 C 字符串。
    ///
    /// 种子 24 里有一个 NUL（`"a: 1\n\x00\n"`）：如果这里存 `const char*`，从它
    /// 构造 std::string 会在 NUL 处截断（实际只解析了 `"a: 1\n"`，当然 ok=true），
    /// 自检就会把"测试装置的截断"误报成"解析器接受了控制字节"。模板构造函数拿到
    /// 的是数组长度 N，N - 1 才是字面量的真实字节数（去掉结尾的 '\0'），种子里
    /// 的 NUL 因此能原样送到 Parse()。
    template <size_t N>
    Seed(const char (&literal)[N], bool ok) : text(literal, N - 1), expect_ok(ok) {}
};

const Seed kSeeds[] = {
    // 0. 完整部署配置（docs/02-api.md §5 的形态），同时用于 Validate 自检。
    {"# 机器人部署配置\n"
     "version: 1\n"
     "cpu_threshold: 0.85\n"
     "\n"
     "channels:\n"
     "  - name: points          # 点云通道\n"
     "    payload_bytes: 320\n"
     "    history: 8\n"
     "    delivery: queue\n"
     "    subscribers: 2\n"
     "    many: false\n"
     "  - name: objects\n"
     "    payload_bytes: 1024\n"
     "    history: 4\n"
     "    delivery: latest\n"
     "    subscribers: 1\n"
     "\n"
     "processes:\n"
     "  perception:\n"
     "    cores: [0, 1]\n"
     "    memory_bytes: 1048576\n"
     "  planning:\n"
     "    cores: [2]\n"
     "    memory_bytes: 1048576\n"
     "\n"
     "components:\n"
     "  - name: lidar\n"
     "    process: perception\n"
     "    period_ms: 10\n"
     "    wcet_us: 2000\n"
     "    outputs: [points]\n"
     "  - name: detector\n"
     "    process: perception\n"
     "    period_ms: 20\n"
     "    wcet_us: 5000\n"
     "    inputs: [points]\n"
     "    outputs: [objects]\n"
     "    input_delivery:\n"
     "      points: queue\n"
     "  - name: planner\n"
     "    process: planning\n"
     "    period_ms: 50\n"
     "    wcet_us: 5000\n"
     "    inputs: [objects]\n",
     true},
    // 1. 最小文档。
    {"version: 1\n", true},
    // 2. 注释 / 空行 / 行尾注释 / 引号内的 '#' / 注释行带缩进。
    {"# 头部注释\n"
     "\n"
     "version: 1   # 行尾注释\n"
     "name: \"a # 不是注释\"\n"
     "\n"
     "   \n"
     "list:\n"
     "  - a   # 列表项注释\n"
     "  # 整行注释，缩进 2\n"
     "  - b\n",
     true},
    // 3. 块列表与行内列表等价、嵌套行内列表、空列表。
    {"a:\n"
     "  - 1\n"
     "  - 2\n"
     "b: [[1, 2], [3]]\n"
     "c: [ ]\n"
     "d: [a, 'b', \"c\"]\n",
     true},
    // 4. 引号与转义（\n \t \xNN \uNNNN \\ \"），单引号的 '' 转义。
    {"s1: \"tab\\there\"\n"
     "s2: \"nl\\nhere\"\n"
     "s3: \"hex\\x41\"\n"
     "s4: \"u\\u4E2D\"\n"
     "s5: \"back\\\\slash\"\n"
     "s6: 'don''t'\n"
     "s7: \"\"\n",
     true},
    // 5. 数字边界与类型推断。
    {"i1: 0\n"
     "i2: -9223372036854775808\n"
     "i3: 9223372036854775807\n"
     "i4: +7\n"
     "f1: 0.5\n"
     "f2: -1.5e-3\n"
     "f3: .5\n"
     "f4: 1e3\n"
     "b1: true\n"
     "b2: FALSE\n"
     "n1: null\n"
     "n2: ~\n"
     "n3:\n",
     true},
    // 6. 缩进单位 = 4，以及 `- key: value` 的对齐写法。
    {"channels:\n"
     "    - name: a\n"
     "      payload_bytes: 64\n"
     "      delivery: latest\n",
     true},
    // 7. CRLF（整份文件用 \r\n）。
    {"version: 1\r\n"
     "channels:\r\n"
     "  - name: a\r\n"
     "    payload_bytes: 16\r\n"
     "    delivery: latest\r\n",
     true},
    // 8. BOM 开头。
    {"\xEF\xBB\xBFversion: 1\n", true},
    // 9. 非 ASCII 的键与值（合法 UTF-8 明文）。
    {"name: 点云\n"
     "描述: 中文值\n",
     true},

    // ---- 以下必须被拒绝：文件头"明确不支持"的语法，一条都不能静默放过 ----
    {"---\nversion: 1\n", false},        // 文档分隔符
    {"%YAML 1.2\nversion: 1\n", false},  // 指令
    {"a: &x 1\n", false},                // 锚点
    {"a: *x\n", false},                  // 别名
    {"a: !!str 1\n", false},             // 标签
    {"a: {b: 1}\n", false},              // flow mapping
    {"a: |\n  text\n", false},           // 多行字符串
    {"a: 0x10\n", false},                // 非十进制整数
    {"a: 1_000\n", false},               // 数字分隔符
    {"a:\n\tb: 1\n", false},             // Tab 缩进
    {"a: 1\n   b: 2\n", false},          // 缩进跳级（单位 2 却跳 3）
    {"a: 1\na: 2\n", false},             // 重复键
    {"a b\n", false},                    // 没有冒号
    {"a: 1\n- b\n", false},              // 列表项与映射键同级
    {"a: 1\n\x00\n", false},             // 控制字节
    {"a: [1, 2\n", false},               // 行内列表没闭合
    {"a: \"unterminated\n", false},      // 字符串没闭合
    // 27. 行内列表嵌套超过 32 层：`ParseSequence` 对 `- -` 曾原样传 depth，
    // 32 760 层会栈溢出（docs/30 §2.3）。40 层足以越过上限，作为确定性回归锚点。
    {"- - - - - - - - - - - - - - - - - - - - "
     "- - - - - - - - - - - - - - - - - - - - "
     "x\n",
     false},
};

constexpr size_t kSeedCount = sizeof kSeeds / sizeof kSeeds[0];

/// 完整部署配置在 kSeeds 里的下标（自检要用它跑 deploy::Validate）。
constexpr size_t kFullSeedIndex = 0;

// ---------------------------------------------------------------- 结构算子

/// 针对 YAML 语法的破坏手段：每一条都对应解析器里一个真实的判断分支。
enum class TextOp {
    kTruncateLines = 0,  ///< 按行截断（截掉尾部）
    kDeleteLine,         ///< 删掉某一行
    kDuplicateLine,      ///< 复制某一行（造重复键 / 重复列表项）
    kReindent,           ///< 某行缩进 +1..4 或 -1..4 空格
    kJoinLines,          ///< 把相邻两行并成一行
    kSplitLine,          ///< 在某行列处插入换行（拆成两行）
    kInsertToken,        ///< 插入一个语法记号（[ ] { } " ' # : - \ , --- & * ! | > ? @ Tab）
    kDeepDashNest,       ///< 单行 `- - - ...`（列表项嵌套，考察递归深度）
    kDeepKeyNest,        ///< 多层 `key:` 缩进（考察 kMaxDepth）
    kDeepFlowNest,       ///< 单行 `[[[[...]]]]`（行内列表嵌套）
    kLongLine,           ///< 超长行（考察 64 KiB 单行上限）
    kHugeInput,          ///< 超 4 MiB 输入（考察整文件上限）
    kControlByte,        ///< 插入控制字节 / 行首 Tab
    kCrlf,               ///< LF→CRLF，或插入孤立 CR
};

constexpr size_t kTextOpCount = 14;

const char* TextOpName(TextOp op) {
    switch (op) {
        case TextOp::kTruncateLines:
            return "truncate-lines";
        case TextOp::kDeleteLine:
            return "delete-line";
        case TextOp::kDuplicateLine:
            return "duplicate-line";
        case TextOp::kReindent:
            return "reindent";
        case TextOp::kJoinLines:
            return "join-lines";
        case TextOp::kSplitLine:
            return "split-line";
        case TextOp::kInsertToken:
            return "insert-token";
        case TextOp::kDeepDashNest:
            return "deep-dash-nest";
        case TextOp::kDeepKeyNest:
            return "deep-key-nest";
        case TextOp::kDeepFlowNest:
            return "deep-flow-nest";
        case TextOp::kLongLine:
            return "long-line";
        case TextOp::kHugeInput:
            return "huge-input";
        case TextOp::kControlByte:
            return "control-byte";
        case TextOp::kCrlf:
            return "crlf";
    }
    return "unknown";
}

// ---------------------------------------------------------------- 统计

struct YamlState {
    size_t syntax_ok = 0;        // 语法解析接受
    size_t syntax_rejected = 0;  // 语法解析拒绝
    size_t deploy_ok = 0;        // 语法 + 字段映射都成功
    size_t error_checks = 0;     // 检查过的错误条数
    size_t node_checks = 0;      // 检查过的语法树节点数
    size_t scalar_checks = 0;    // 标量交叉校验次数（strtoll / strtod）
    size_t contract_checks = 0;  // I3 覆盖到的"必须拒绝"输入数
    size_t determinism_checks = 0;
    size_t comment_checks = 0;  // I9 语义保持检查次数
    size_t max_input_bytes = 0;
    size_t max_errors_seen = 0;
    size_t newline_in_message = 0;  // 软指标：错误信息里出现换行（见 PrintStats）
    size_t control_in_name = 0;     // 软指标：映射出的名字里含控制字符
    size_t text_ops[kTextOpCount] = {};
};

// ---------------------------------------------------------------- 文本工具

/// 按解析器的方式切行：'\n'、"\r\n"、孤立 '\r' 都是行分隔符；末尾没有分隔符的
/// 最后一段也算一行；空输入是 0 行。
std::vector<std::string> SplitLines(const std::string& text) {
    std::vector<std::string> lines;
    size_t position = 0;
    while (position < text.size()) {
        size_t end = position;
        while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
            ++end;
        }
        lines.push_back(text.substr(position, end - position));
        if (end >= text.size()) {
            break;
        }
        if (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n') {
            position = end + 2;
        } else {
            position = end + 1;
        }
    }
    return lines;
}

/// 用 '\n' 重新拼回去（统一行尾；调用方只在需要"行结构"时使用）。
std::string JoinLines(const std::vector<std::string>& lines) {
    std::string text;
    for (const std::string& line : lines) {
        text += line;
        text += '\n';
    }
    return text;
}

/// 物理行数，与 SplitLines 的切分一致（空输入 0 行）。
///
/// 只数不切：这条路径每个迭代都走，不能为了数行把整个输入复制一遍。
size_t PhysicalLineCount(const std::string& text) {
    size_t count = 0;
    size_t position = 0;
    while (position < text.size()) {
        size_t end = position;
        while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
            ++end;
        }
        ++count;
        if (end >= text.size()) {
            break;
        }
        if (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n') {
            position = end + 2;
        } else {
            position = end + 1;
        }
    }
    return count;
}

/// 行里是否含控制字节（'\t' 除外；'\n'/'\r' 不进到行里）。
bool HasControlByte(const std::string& line) {
    for (const char ch : line) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (byte != '\t' && (byte < 0x20 || byte == 0x7F)) {
            return true;
        }
    }
    return false;
}

/// 输入是否命中文件头写明的"必须拒绝"条件（I3）：
/// 超过 4 MiB、任一行超过 64 KiB、行首 Tab、控制字节（'\t' 除外）。
bool InputViolatesContract(const std::string& text) {
    size_t start = 0;
    if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF) {
        start = 3;  // BOM 由解析器跳过，不参与长度与行内容判断
    }
    if (text.size() - start > kInputLimit) {
        return true;
    }
    size_t position = start;
    while (position < text.size()) {
        size_t end = position;
        while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
            ++end;
        }
        const std::string line = text.substr(position, end - position);
        if (line.size() > kLineLimit) {
            return true;
        }
        size_t first = 0;
        while (first < line.size() && line[first] == ' ') {
            ++first;
        }
        if (first < line.size() && line[first] == '\t') {
            return true;
        }
        if (HasControlByte(line)) {
            return true;
        }
        if (end >= text.size()) {
            break;
        }
        if (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n') {
            position = end + 2;
        } else {
            position = end + 1;
        }
    }
    return false;
}

/// 去掉"整行空白 / 首个非空格字符是 '#'"的行（I9 用）。
///
/// 只删"安全"的行：不含控制字节、不超长、行首不是 Tab——这些行本来就会让整份
/// 输入被拒绝，删掉它们会真的改变判定，不能算"语义不变"。返回是否删过。
bool StripCommentLines(const std::string& text, std::string* out, size_t* removed) {
    out->clear();
    *removed = 0;
    for (const std::string& line : SplitLines(text)) {
        size_t first = 0;
        while (first < line.size() && line[first] == ' ') {
            ++first;
        }
        const bool safe = !HasControlByte(line) && line.size() <= kLineLimit &&
                          !(first < line.size() && line[first] == '\t');
        const bool blank = first == line.size();
        const bool comment_only = !blank && line[first] == '#';
        if (safe && (blank || comment_only)) {
            ++*removed;
            continue;
        }
        *out += line;
        *out += '\n';
    }
    return *removed != 0;
}

/// 错误信息里的行号会随"删掉几行"整体前移，比较前把数字统一抹掉。
std::string NormalizeDigits(const std::string& text) {
    std::string normalized;
    bool in_digits = false;
    for (const char ch : text) {
        const bool digit = ch >= '0' && ch <= '9';
        if (digit) {
            if (!in_digits) {
                normalized += '#';
                in_digits = true;
            }
            continue;
        }
        in_digits = false;
        normalized += ch;
    }
    return normalized;
}

// ---------------------------------------------------------------- 变异

const char* const kYamlAlphabet = "abcXYZ0123456789 :,-[]{}\"'\\#|>&*!?%@`~._+/\n\t";

const char* const kTokens[] = {"[",  "]",  "{",   "}",   "\"", "'",  "#", ":", " - ",
                               "\\", ",",  "---", "&a",  "*a", "!!", "|", ">", "?",
                               "@",  "\t", "  ",  "a: ", "~",  "0",  "- "};
constexpr size_t kTokenCount = sizeof kTokens / sizeof kTokens[0];

/// 深层嵌套算子的层数：既有"刚好越过 kMaxDepth"的小值，也有顶到单行上限的大值。
size_t DeepNestLevels(fuzz::Rng& rng) {
    switch (rng.Below(10)) {
        case 0:
        case 1:
        case 2:
            return kDepthLimit - 2 + rng.Below(5);  // 30..34：跨过深度上限
        case 3:
            return rng.InRange(kDepthLimit * 2, 200);
        case 4:
            return rng.InRange(500, 2000);
        default:
            // 顶到单行上限：kMaxLineBytes 字节的 "- " 串 = 32768 层
            // 32764..32769 层：32767 层刚好是 65535 字节的合法单行（真的会递归
            // 下去），再多一层就越过单行上限、在预处理阶段就被拒（不递归）。
            return rng.InRange(kLineLimit / 2 - 4, kLineLimit / 2 + 1);
    }
}

/// 一次结构破坏。调用方已经从合法种子里挑好了起点。
void ApplyTextOp(fuzz::Rng& rng, TextOp op, std::string* text, YamlState* state) {
    ++state->text_ops[static_cast<size_t>(op)];
    fuzz::g_context.operation = TextOpName(op);
    std::vector<std::string> lines = SplitLines(*text);
    switch (op) {
        case TextOp::kTruncateLines: {
            if (lines.empty()) {
                return;
            }
            lines.resize(rng.Below(lines.size()));
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kDeleteLine: {
            if (lines.empty()) {
                return;
            }
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(rng.Below(lines.size())));
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kDuplicateLine: {
            if (lines.empty()) {
                return;
            }
            const size_t at = rng.Below(lines.size());
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at), lines[at]);
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kReindent: {
            if (lines.empty()) {
                return;
            }
            std::string& line = lines[rng.Below(lines.size())];
            size_t spaces = 0;
            while (spaces < line.size() && line[spaces] == ' ') {
                ++spaces;
            }
            const size_t delta = rng.InRange(1, 4);
            if (rng.Percent(50) && spaces >= delta) {
                line.erase(0, delta);
            } else {
                line.insert(0, delta, ' ');
            }
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kJoinLines: {
            if (lines.size() < 2) {
                return;
            }
            const size_t at = rng.Below(lines.size() - 1);
            lines[at] += rng.Percent(50) ? " " : "";
            lines[at] += lines[at + 1];
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(at + 1));
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kSplitLine: {
            if (lines.empty()) {
                return;
            }
            const size_t at = rng.Below(lines.size());
            std::string& line = lines[at];
            if (line.empty()) {
                return;
            }
            const size_t column = rng.Below(line.size());
            const std::string head = line.substr(0, column);
            const std::string tail = line.substr(column);
            line = head;
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(at + 1), tail);
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kInsertToken: {
            if (lines.empty()) {
                return;
            }
            std::string& line = lines[rng.Below(lines.size())];
            const char* token = kTokens[rng.Below(kTokenCount)];
            const size_t at = rng.Below(line.size() + 1);
            line.insert(at, token);
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kDeepDashNest: {
            // `- - - ... x`：全在**一行**里，解析器每层把剩余的 "- " 再交给
            // ParseBlock，考察它的递归深度是不是真的受 kMaxDepth 限制。
            const size_t levels = DeepNestLevels(rng);
            std::string nested;
            nested.reserve(levels * 2 + 2);
            for (size_t index = 0; index < levels; ++index) {
                nested += "- ";
            }
            nested += "x\n";
            *text = nested;
            return;
        }
        case TextOp::kDeepKeyNest: {
            // 多层 `key:` 缩进：每层缩进 + 单位，考察 kMaxDepth。
            //
            // 这里的输入长度是 O(levels²)：32768 层、每层再多 2/4 个空格，总共要
            // 构造 1–2 GB 的文本，单次迭代就要数秒（实测 2000 次迭代 163 s，
            // docs/30 §2.4）。深度上限只有 32 层，超过 512 层对"验证 kMaxDepth"
            // 没有新增覆盖，却把 ctest 拖成小时级；4 MiB 整文件上限由 kHugeInput
            // 单独覆盖，单行 64 KiB 上限由 kDeepDashNest / kLongLine 覆盖。
            const size_t levels = std::min<size_t>(DeepNestLevels(rng), 512);
            std::string nested;
            const size_t unit = rng.Percent(50) ? 2 : 4;
            for (size_t index = 0; index < levels; ++index) {
                nested.append(index * unit, ' ');
                nested += "k:\n";
            }
            nested.append(levels * unit, ' ');
            nested += "v: 1\n";
            *text = nested;
            return;
        }
        case TextOp::kDeepFlowNest: {
            const size_t levels = DeepNestLevels(rng);
            std::string nested = "k: ";
            nested.append(levels, '[');
            nested.append(levels, ']');
            nested += "\n";
            *text = nested;
            return;
        }
        case TextOp::kLongLine:
        case TextOp::kHugeInput: {
            // 单行长度贴着 64 KiB 上限（kMaxLineBytes 是"大于才拒绝"），
            // kHugeInput 直接把整份输入顶过 4 MiB。
            size_t line_bytes = 0;
            if (op == TextOp::kLongLine) {
                line_bytes = kLineLimit - 1 + rng.Below(3);  // 65535 / 65536 / 65537
                if (rng.Percent(20)) {
                    line_bytes = rng.InRange(kLineLimit * 2, kLineLimit * 4);
                }
            } else {
                line_bytes = rng.InRange(kInputLimit - 1, kInputLimit + 1);
            }
            std::string long_line = "k: ";
            long_line.append(line_bytes, static_cast<char>('a' + static_cast<int>(rng.Below(26))));
            long_line += "\n";
            *text = long_line;
            return;
        }
        case TextOp::kControlByte: {
            if (lines.empty()) {
                *text = "\x01\n";
                return;
            }
            const size_t at = rng.Below(lines.size());
            std::string& line = lines[at];
            if (rng.Percent(40)) {
                line.insert(line.begin(), '\t');  // 行首 Tab：缩进里不允许
            } else {
                static const char kControls[] = {'\0', '\x01', '\x02', '\x1F', '\x7F', '\v', '\f'};
                const char byte = kControls[rng.Below(sizeof kControls / sizeof kControls[0])];
                line.insert(rng.Below(line.size() + 1), 1, byte);
            }
            *text = JoinLines(lines);
            return;
        }
        case TextOp::kCrlf: {
            if (lines.empty()) {
                return;
            }
            const size_t mode = rng.Below(3);
            if (mode == 0) {
                // 整份改 CRLF
                std::string crlf;
                for (const std::string& line : lines) {
                    crlf += line;
                    crlf += "\r\n";
                }
                *text = crlf;
            } else if (mode == 1) {
                // 某个换行改成孤立 CR
                std::string joined = JoinLines(lines);
                for (size_t index = 0; index < joined.size(); ++index) {
                    if (joined[index] == '\n' && rng.Below(4) == 0) {
                        joined[index] = '\r';
                    }
                }
                *text = joined;
            } else {
                // 在行内插一个孤立 CR（变相拆行，行尾没有换行符）
                std::string& line = lines[rng.Below(lines.size())];
                line.insert(rng.Below(line.size() + 1), 1, '\r');
                *text = JoinLines(lines);
            }
            return;
        }
    }
}

/// 生成第 N 个输入。strategy 由驱动按 iteration % 3 轮转，与 fuzz_common 一致。
void PrepareYaml(fuzz::Rng& rng, fuzz::Strategy strategy, std::vector<uint8_t>* input,
                 void* state_pointer) {
    YamlState& state = *static_cast<YamlState*>(state_pointer);
    switch (strategy) {
        case fuzz::Strategy::kRandomBytes: {
            fuzz::g_context.operation = "random-yaml-chars";
            *input = fuzz::RandomText(rng, 512, kYamlAlphabet);
            return;
        }
        case fuzz::Strategy::kBitFlip: {
            const Seed& seed = kSeeds[rng.Below(kSeedCount)];
            std::string text = seed.text;
            std::vector<uint8_t> bytes(text.begin(), text.end());
            const size_t flipped = fuzz::FlipBits(rng, &bytes, 4);
            fuzz::g_context.operation = flipped == 0 ? "bit-flip(noop)" : "bit-flip";
            input->assign(bytes.begin(), bytes.end());
            return;
        }
        case fuzz::Strategy::kStructure: {
            const Seed& seed = kSeeds[rng.Below(kSeedCount)];
            std::string text = seed.text;
            const size_t rounds = rng.InRange(1, 2);
            for (size_t round = 0; round < rounds; ++round) {
                const TextOp op = static_cast<TextOp>(rng.Below(kTextOpCount));
                ApplyTextOp(rng, op, &text, &state);
            }
            input->assign(text.begin(), text.end());
            return;
        }
    }
    fuzz::g_context.operation = "unknown-strategy";
}

// ---------------------------------------------------------------- 不变量检查

/// I1 / I2：解析结果的自洽性与错误报告的位置合法性。
void CheckParseResult(const ParseResult& parsed, size_t lines, YamlState* state) {
    FUZZ_CHECK(parsed.errors.size() <= kErrorLimit);
    if (parsed.ok) {
        ++state->syntax_ok;
        FUZZ_CHECK(parsed.errors.empty());
        FUZZ_CHECK(parsed.document.root.kind == NodeKind::kMapping);
    } else {
        ++state->syntax_rejected;
        FUZZ_CHECK(!parsed.errors.empty());
    }
    state->max_errors_seen = std::max(state->max_errors_seen, parsed.errors.size());

    for (const ParseError& error : parsed.errors) {
        ++state->error_checks;
        FUZZ_CHECK(error.line >= 1);
        FUZZ_CHECK(static_cast<size_t>(error.line) <= lines);
        FUZZ_CHECK(error.column >= 1);
        FUZZ_CHECK(!error.message.empty());
        FUZZ_CHECK(!keel::yaml::Format(error).empty());
        if (error.message.find('\n') != std::string::npos) {
            // 软指标：Format 号称"稳定的单行文本"，而 '\n' 转义解码后能塞进
            // 引号字符串的值里，再被 DescribeNode 带进错误信息。只统计不判失败
            // ——它是可读性问题，不是崩溃（结论见 PrintStats 与文档）。
            ++state->newline_in_message;
        }
    }
}

/// I4 / I5：语法树自洽 + 标量与 libc 的独立实现交叉校验。
///
/// depth 是**容器层数**（映射 / 列表），标量与空值不增加层数：kMaxDepth 约束的
/// 是块嵌套层数，32 层容器的最后一个键可以挂一个 null / 标量叶子，节点路径因此
/// 最多 33 个节点。早先把叶子也算一层，会把解析器合法的 "32 层容器 + null 叶子"
/// 误报成超限（见 docs/30 §2.2）。
void CheckNode(const Node& node, size_t depth, size_t lines, YamlState* state) {
    FUZZ_CHECK(depth <= kDepthLimit);
    if (depth > kDepthLimit) {
        return;  // 已经记过失败；别再往下递归，否则 fuzzer 自己会栈溢出
    }
    const auto child_depth = [depth](const Node& child) {
        return child.kind == NodeKind::kMapping || child.kind == NodeKind::kSequence ? depth + 1
                                                                                     : depth;
    };
    ++state->node_checks;
    FUZZ_CHECK(node.line >= 1);
    FUZZ_CHECK(static_cast<size_t>(node.line) <= lines);
    FUZZ_CHECK(node.column >= 1);

    switch (node.kind) {
        case NodeKind::kMapping: {
            FUZZ_CHECK(node.items.empty());
            FUZZ_CHECK(!node.keys.empty());
            FUZZ_CHECK(node.keys.size() == node.values.size());
            FUZZ_CHECK(node.key_lines.size() == node.keys.size());
            FUZZ_CHECK(node.key_columns.size() == node.keys.size());
            std::set<std::string> seen;
            for (size_t index = 0; index < node.keys.size(); ++index) {
                // 重复键必须被丢弃（解析器报了错就不该留下第二份）
                FUZZ_CHECK(seen.insert(node.keys[index]).second);
                CheckNode(node.values[index], child_depth(node.values[index]), lines, state);
            }
            break;
        }
        case NodeKind::kSequence: {
            FUZZ_CHECK(node.keys.empty() && node.values.empty());
            FUZZ_CHECK(node.key_lines.empty() && node.key_columns.empty());
            // 空列表是合法输入（种子 3 的 `c: [ ]`），不能要求 items 非空；
            // 这里只要求列表不携带映射字段，结构见上方 I4。
            for (const Node& item : node.items) {
                CheckNode(item, child_depth(item), lines, state);
            }
            break;
        }
        case NodeKind::kNull: {
            FUZZ_CHECK(node.items.empty() && node.keys.empty() && node.values.empty());
            if (!node.text.empty()) {
                FUZZ_CHECK(node.text == "null" || node.text == "Null" || node.text == "NULL" ||
                           node.text == "~");
            }
            break;
        }
        case NodeKind::kBool: {
            FUZZ_CHECK(node.items.empty() && node.keys.empty());
            const bool expect_true =
                node.text == "true" || node.text == "True" || node.text == "TRUE";
            const bool expect_false =
                node.text == "false" || node.text == "False" || node.text == "FALSE";
            FUZZ_CHECK(expect_true || expect_false);
            FUZZ_CHECK(node.boolean == expect_true);
            break;
        }
        case NodeKind::kInt: {
            FUZZ_CHECK(node.items.empty() && node.keys.empty());
            errno = 0;
            char* end = nullptr;
            const long long reference = std::strtoll(node.text.c_str(), &end, 10);
            FUZZ_CHECK(errno == 0);
            FUZZ_CHECK(end != nullptr && *end == '\0');
            FUZZ_CHECK(reference == node.integer);
            ++state->scalar_checks;
            break;
        }
        case NodeKind::kFloat: {
            FUZZ_CHECK(node.items.empty() && node.keys.empty());
            char* end = nullptr;
            const double reference = std::strtod(node.text.c_str(), &end);
            FUZZ_CHECK(end != nullptr && *end == '\0');
            FUZZ_CHECK(reference == node.number);
            FUZZ_CHECK(std::signbit(reference) == std::signbit(node.number));
            ++state->scalar_checks;
            break;
        }
        case NodeKind::kString: {
            FUZZ_CHECK(node.items.empty() && node.keys.empty());
            break;
        }
    }
}

/// I6：Parse 与 ParseDeployment 的组合必须一致（语法不过时映射不能通过）。
void CheckComposition(const ParseResult& parsed, const DeploymentResult& deployed,
                      YamlState* state) {
    FUZZ_CHECK(deployed.ok == deployed.errors.empty());
    if (!parsed.ok) {
        FUZZ_CHECK(!deployed.ok);
        FUZZ_CHECK(deployed.errors.size() == parsed.errors.size());
        const size_t count = std::min(parsed.errors.size(), deployed.errors.size());
        for (size_t index = 0; index < count; ++index) {
            FUZZ_CHECK(deployed.errors[index].line == parsed.errors[index].line);
            FUZZ_CHECK(deployed.errors[index].column == parsed.errors[index].column);
            FUZZ_CHECK(deployed.errors[index].message == parsed.errors[index].message);
        }
        return;
    }
    if (!deployed.ok) {
        return;  // 语法通过、字段语义不通过：合法结果，mapper 会报错
    }
    ++state->deploy_ok;
    // 软指标：映射出的名字里含控制字符，说明"配置只允许可见文本"的检查被
    // 转义绕过了（"\x00" 之类的转义会解码成真的控制字符）。
    const auto scan = [state](const std::string& name) {
        for (const char ch : name) {
            const unsigned char byte = static_cast<unsigned char>(ch);
            if (byte < 0x20 || byte == 0x7F) {
                ++state->control_in_name;
                return;
            }
        }
    };
    for (const auto& channel : deployed.deployment.graph.channels) {
        scan(channel.name);
    }
    for (const auto& component : deployed.deployment.graph.components) {
        scan(component.name);
    }
}

/// I7：ParseDeploymentYaml 的失败语义（不写 graph）与空指针保护。
void CheckGraphEntry(const std::string& text, const DeploymentResult& deployed) {
    keel::deploy::GraphSpec graph;
    graph.channels.resize(1);
    graph.channels[0].name = "SENTINEL-不得被改写";
    std::vector<ParseError> errors;
    const bool ok = ParseDeploymentYaml(text, &graph, &errors);
    FUZZ_CHECK(ok == errors.empty());
    if (!ok) {
        FUZZ_CHECK(graph.channels.size() == 1);
        if (graph.channels.size() == 1) {
            FUZZ_CHECK(graph.channels[0].name == "SENTINEL-不得被改写");
        }
    } else {
        FUZZ_CHECK(deployed.ok);
        if (deployed.ok) {
            FUZZ_CHECK(graph.channels.size() == deployed.deployment.graph.channels.size());
        }
    }

    std::vector<ParseError> null_errors;
    const bool ok_null = ParseDeploymentYaml(text, nullptr, &null_errors);
    FUZZ_CHECK(!ok_null);
    FUZZ_CHECK(null_errors.size() == 1);
}

/// I8：同一输入解析两次必须逐字节一致。
void CheckDeterminism(const std::string& text, const ParseResult& parsed, YamlState* state) {
    ++state->determinism_checks;
    const ParseResult again = Parse(text);
    FUZZ_CHECK(again.ok == parsed.ok);
    FUZZ_CHECK(again.errors.size() == parsed.errors.size());
    const size_t count = std::min(again.errors.size(), parsed.errors.size());
    for (size_t index = 0; index < count; ++index) {
        FUZZ_CHECK(again.errors[index].line == parsed.errors[index].line);
        FUZZ_CHECK(again.errors[index].column == parsed.errors[index].column);
        FUZZ_CHECK(again.errors[index].message == parsed.errors[index].message);
    }
}

/// I9：只删掉空行 / 纯注释行，判定与错误列号不能变。
void CheckCommentLines(const std::string& text, const ParseResult& parsed, YamlState* state) {
    std::string stripped;
    size_t removed = 0;
    if (!StripCommentLines(text, &stripped, &removed)) {
        return;  // 没有可删的行，这项检查没有信息量
    }
    ++state->comment_checks;
    const ParseResult reduced = Parse(stripped);
    FUZZ_CHECK_MSG(reduced.ok == parsed.ok, "删掉空行/注释行改变了接受性");
    FUZZ_CHECK(reduced.errors.size() == parsed.errors.size());
    const size_t count = std::min(reduced.errors.size(), parsed.errors.size());
    for (size_t index = 0; index < count; ++index) {
        // 列号与行内容无关，删行不该动它；行号会整体前移，所以行号不比较，
        // 但错误文本里内嵌的行号要抹掉再比。
        FUZZ_CHECK(reduced.errors[index].column == parsed.errors[index].column);
        FUZZ_CHECK(NormalizeDigits(reduced.errors[index].message) ==
                   NormalizeDigits(parsed.errors[index].message));
    }
}

/// 一次迭代的全部断言。
void ExecuteYaml(void* state_pointer, const uint8_t* data, size_t size) {
    YamlState& state = *static_cast<YamlState*>(state_pointer);
    std::string text;
    if (size != 0) {
        text.assign(reinterpret_cast<const char*>(data), size);
    }
    state.max_input_bytes = std::max(state.max_input_bytes, text.size());
    const size_t lines = std::max<size_t>(PhysicalLineCount(text), 1);

    const ParseResult parsed = Parse(text);
    CheckParseResult(parsed, lines, &state);
    if (InputViolatesContract(text)) {
        ++state.contract_checks;
        FUZZ_CHECK_MSG(!parsed.ok,
                       "文件头写明的拒绝条件（控制字节/Tab 缩进/超长行/超 4 MiB）没有生效");
    }
    if (parsed.ok) {
        CheckNode(parsed.document.root, 1, lines, &state);
    }

    const DeploymentResult deployed = ParseDeployment(text);
    CheckComposition(parsed, deployed, &state);

    // 下面三项都要多跑一遍完整解析，按迭代号取样，把成本控制在 +1 倍以内。
    const uint64_t iteration = fuzz::g_context.iteration;
    if ((iteration & 7u) == 0) {
        CheckGraphEntry(text, deployed);
    }
    if ((iteration & 15u) == 4) {
        CheckDeterminism(text, parsed, &state);
    }
    if ((iteration & 15u) == 12 && text.find('\r') == std::string::npos) {
        CheckCommentLines(text, parsed, &state);
    }
}

// ---------------------------------------------------------------- 输出

void PrintStats(const YamlState& state) {
    const size_t total = state.syntax_ok + state.syntax_rejected;
    std::printf("\n解析结果分布：\n");
    std::printf("  语法接受     %zu 次（%.2f%%）\n", state.syntax_ok,
                total == 0
                    ? 0.0
                    : 100.0 * static_cast<double>(state.syntax_ok) / static_cast<double>(total));
    std::printf("  语法拒绝     %zu 次\n", state.syntax_rejected);
    std::printf("  映射成功     %zu 次（语法接受的输入里，字段语义也通过的）\n", state.deploy_ok);
    std::printf("  单次错误最多 %zu 条（上限 %zu）\n", state.max_errors_seen, kErrorLimit);
    std::printf("  最大输入     %zu 字节\n", state.max_input_bytes);
    std::printf("\n定点检查次数：\n");
    std::printf("  I2 错误记录逐条校验       %zu 条\n", state.error_checks);
    std::printf("  I3 拒绝条件覆盖           %zu 个输入\n", state.contract_checks);
    std::printf("  I4 语法树节点自洽         %zu 个\n", state.node_checks);
    std::printf("  I5 标量交叉校验           %zu 次\n", state.scalar_checks);
    std::printf("  I8 同输入二次解析一致     %zu 次\n", state.determinism_checks);
    std::printf("  I9 删空行/注释行语义不变  %zu 次\n", state.comment_checks);
    std::printf("\n结构算子分布：");
    for (size_t index = 0; index < kTextOpCount; ++index) {
        std::printf("%s%s=%zu", index == 0 ? "" : "  ", TextOpName(static_cast<TextOp>(index)),
                    state.text_ops[index]);
    }
    std::printf("\n");
    std::printf("\n软指标（只观测、不判失败）：\n");
    std::printf("  错误信息里出现换行       %zu 条（Format 号称单行文本）\n",
                state.newline_in_message);
    std::printf("  映射出的名字含控制字符   %zu 个（转义可以绕过可见文本检查）\n",
                state.control_in_name);
}

/// 自检：种子必须符合各自的期望，完整部署必须映射成功且 Validate 零诊断。
bool SelfCheck() {
    for (size_t index = 0; index < kSeedCount; ++index) {
        const ParseResult parsed = Parse(kSeeds[index].text);
        if (parsed.ok != kSeeds[index].expect_ok) {
            // 带上字节数：种子含 NUL 时，"5 字节"和"7 字节"是两种完全不同的输入，
            // 只打印种子下标会让人误判成解析器行为变化（见 docs/30 §2）。
            std::fprintf(stderr,
                         "fuzzer 自检失败：种子 %zu（%zu 字节）期望 ok=%d，实际 ok=%d\n错误：\n%s",
                         index, kSeeds[index].text.size(), kSeeds[index].expect_ok ? 1 : 0,
                         parsed.ok ? 1 : 0, keel::yaml::Format(parsed.errors).c_str());
            return false;
        }
    }
    const DeploymentResult deployed = ParseDeployment(kSeeds[kFullSeedIndex].text);
    if (!deployed.ok) {
        std::fprintf(stderr, "fuzzer 自检失败：完整部署配置映射失败\n%s",
                     keel::yaml::Format(deployed.errors).c_str());
        return false;
    }
    const std::vector<keel::deploy::Diagnostic> diagnostics =
        keel::deploy::Validate(deployed.deployment.graph);
    if (!diagnostics.empty()) {
        std::fprintf(stderr, "fuzzer 自检失败：完整部署配置应通过 Validate，实际有诊断\n%s",
                     keel::deploy::Format(diagnostics).c_str());
        return false;
    }
    return true;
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
    if (!SelfCheck()) {
        return 2;
    }

    fuzz::Corpus corpus("yaml", options);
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

    YamlState state;
    fuzz::CaseHooks hooks;
    hooks.prepare = &PrepareYaml;
    hooks.execute = &ExecuteYaml;
    hooks.state = &state;

    if (options.replay) {
        return fuzz::RunReplay(options, hooks, &corpus, "fuzz_yaml");
    }

    std::printf("==== Keel yaml 模糊测试（Parse / ParseDeployment）====\n");
    std::printf("限制：输入 %zu 字节、单行 %zu 字节、嵌套 %zu 层、错误 %zu 条\n", kInputLimit,
                kLineLimit, kDepthLimit, kErrorLimit);
    fuzz::PrintRunHeader("fuzz_yaml", options, corpus);

    const fuzz::RunOutcome outcome = fuzz::RunLongCases(options, hooks, &corpus, "fuzz_yaml");

    PrintStats(state);
    fuzz::PrintNotes();
    fuzz::PrintRunOutcome("fuzz_yaml", outcome, options, corpus);
    return fuzz::PrintSummary("fuzz_yaml", options.seed, outcome.iterations, outcome.elapsed_ms);
}
