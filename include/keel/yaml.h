// Keel 部署配置的极简 YAML 子集解析器（header-only）。
//
// 目标：把 docs/02-api.md 里那种 YAML 部署配置读成 `keel::deploy::GraphSpec`，
// 再交给 `deploy::Validate()` 做加载期校验。本文件只依赖标准库与 deployment.h，
// 不依赖 yaml-cpp、不依赖 PAL、不抛异常、不做任何运行期分配之外的事情。
//
// 为什么只做子集而不是完整 YAML：部署文件是**人写的、机器读的**，语法面很小；
// 完整 YAML 的复杂度（锚点、别名、标签、流式映射、多行标量、多文档、类型
// 解析器的各种历史包袱）对部署配置没有价值，却会带来"解析成功但语义不是你以为
// 的那样"的风险。本文件把**用不到的语法一律报错**，而不是静默接受或忽略——
// 一份写错的部署配置最危险的结局不是"加载失败"，而是"加载成功、行为不对"。
//
// 支持的语法（全部，没有隐含项）：
//
//     # 注释：`#` 出现在行首、或前面是空白、且不在引号内时，到行尾都是注释
//     version: 1                    # 顶层映射；缩进用空格，单位 2 或 4
//     channels:
//       - name: points              # 块列表；`- ` 后可以直接写一个映射
//         payload_bytes: 320
//         history: 8
//         delivery: latest
//         subscribers: 2
//         many: false               # 保留键：只能写 false（多发布者未实现；true 会在
//                                   #   deploy::Validate 报 E_MANY_UNSUPPORTED）
//         auth: mac64               # none | mac32 | mac64（默认 none）；密钥不进 YAML
//         integrity: on             # off | on（默认 off）：槽位 CRC-32C，段尾多一块数组
//     processes:
//       perception:                 # 映射的嵌套；键是裸词或带引号的字符串
//         cores: [0, 1]             # 行内列表，支持嵌套 [[1, 2], [3]]
//         memory_bytes: 1048576
//     components:
//       - name: detector
//         process: perception
//         period_ms: 20
//         inputs: [points]
//         outputs:
//           - objects               # 块列表与行内列表等价
//     executors:                    # 执行器：绑核 / 调度策略 / 优先级 / 线程栈
//       - name: rt
//         type: isolated
//         cores: [3]
//         policy: fifo
//         priority: 90
//       - name: mix                 # SCHED_DEADLINE：带宽用纳秒声明（隐式 deadline = period）
//         policy: deadline
//         deadline_runtime_ns: 200000   # 200 µs；内核下限 1024 ns
//         deadline_period_ns: 1000000   # 1 ms；period 默认允许 100 µs..4 s（宿主 sysctl）
//     component_executor:           # 组件 -> 执行器（写在 components[].executor 也行）
//       detector: rt
//     profiles:                     # 同一份图的多套部署参数（语义见 profile.h）
//       dev:
//         executor: dev_exec        # 引用 executors 里的名字
//         overrides:
//           detector.period_ms: 50  # <组件名>.<字段>: 值
//       prod:
//         executor: prod_exec
//         overrides: {}             # 唯一被放行的 flow mapping：空映射
//     degradations:                 # 降级链；语义层见 supervisor_config.h
//       - trigger: "imu.timeout"    # 触发源名，= Supervisor::Report() 的第一个参数
//         levels:                   # 链的每一步；方向由 from/to 决定
//           - from: normal
//             to: degraded
//             confirm_ms: 50
//             actions: [reduce_rate]  # 今天只能 1 个动作（§5.6、docs/19 §8.9）
//         recovery:                 # 可选：恢复规则，动作由应用在级别回调里执行
//           from: safe_stop
//           to: normal
//           hold_ms: 500
//           actions: [resume_rate]
//
// 明确**不支持**（出现即报错，绝不静默忽略）：
//
//     | / >            多行字符串（block scalar）
//     & / *            锚点与别名
//     !!               标签（含 `!<tag>`、`!`）
//     {a: b}           流式映射（flow mapping；只有**空**映射 `{}` 被放行）
//     --- / ...        文档分隔符（一个文件只能有一份顶层映射）
//     %YAML / %TAG     指令
//     多行标量           `key:` 换行后写一个裸标量
//     `?` 显式键        以及 `@`、反引号开头的保留字符
//     0x / 0b / 0o     非十进制整数（`0x10` 会报错，不会被当成字符串）
//     1_000            数字分隔符
//
// 缩进规则（这是本文件最"不 YAML"的地方，也是错误定位的主要来源）：
//
//   1. 缩进只能用空格；行首出现 Tab 直接报错（列号指向 Tab）。
//   2. 缩进单位取**首个缩进行的空格数**，只允许 2 或 4；整份文件统一。
//   3. 子块缩进必须恰好等于父级缩进 + 单位；多一格是"缩进跳级"，少一格是
//      "缩进不对齐"，两者都带行号报错。
//   4. `- key: value` 的映射缩进是 `-` 的列 + 2（对齐 `- ` 之后的第一个字符），
//      这是唯一不按单位走的缩进；它的子块仍然按"该映射缩进 + 单位"。
//   5. 同一映射/列表里的兄弟节点必须严格对齐；对不齐就是"缩进不对齐"。
//
// 标量类型推断（只对**未加引号**的标量生效；加了引号一律是字符串）：
//
//     字面量                 类型
//     --------------------   ----------------------------------------------
//     null / Null / NULL / ~ 空值（映射里写 `key:` 不带值也是空值）
//     true / True / TRUE     布尔
//     false / False / FALSE  布尔
//     [+-]?[0-9]+            64 位有符号整数；超出范围报错，不截断
//     [+-]?(digits[.digits]|[.digits])([eE][+-]?digits)?  双精度浮点
//     "8" / '8'              字符串（引号是"我要字符串"的显式信号）
//     其余裸词                字符串
//
//   因此 `8` 是整数、`"8"` 是字符串、`true` 是布尔、`1e3` 是浮点。以数字开头
//   又只由数字/符号组成的裸词（`0x10`、`1_000`、`4x4`）按数字处理并报错，而
//   不是悄悄降级成字符串——这类值一旦被当成字符串，只会推迟到语义层才炸。
//
// 错误模型：
//
//   * 行列号都从 1 起算；列号按字节计（与 config.h 一致，编辑器可跳转）。
//   * 语法错误由 Parse() 报；字段类型/取值/未知键由 ParseDeployment() 报；
//     两者共用 ParseError 与 `Format()`，输出形如：
//         `第 7 行第 3 列: 期望 ":"，实际是 "-"`
//   * 一次尽量报全：每类错误都尽量恢复后继续（跳过出错的块/字段），最多
//     kMaxErrors 条；失败时不返回半成品 GraphSpec。
//
// 与 config.h 的关系：
//
//   两套格式**并存**，互不影响：config.h 的 `keel::config` 继续解析行式 DSL，
//   本文件提供 `keel::yaml` 解析 YAML 子集。它们都产出 `deploy::GraphSpec`，
//   都交给同一个 `deploy::Validate()`；调用方选一种即可。
//
//   唯一的联系是 `degradations:`：它**复用** config.h 的 `config::DegradationSpec`
//   （只 include 那个 POD，不调用、也不修改它的行式解析器），于是 YAML 与行式
//   DSL 的降级声明在语义层是同一条路——`supcfg::Validate` / `supcfg::Build`
//   直接吃 `Deployment::degradations`，校验逻辑只有一份（见 §5.6）。
//
// 限制：单文件 4 MiB、单行 64 KiB、嵌套 32 层、单次最多 100 条错误。

#pragma once

#include "keel/config.h"
#include "keel/deployment.h"

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace keel::yaml {

/// 一条解析/映射错误。line / column 从 1 起算，column 按字节计。
struct ParseError {
    int line = 0;
    int column = 0;
    std::string message;
};

/// 节点类型。标量细分到 int / float / bool / string，是为了让映射层能在报错
/// 时说出"期望整数，实际是字符串"，而不是笼统的"类型不对"。
enum class NodeKind {
    kNull,
    kBool,
    kInt,
    kFloat,
    kString,
    kSequence,
    kMapping,
};

/// 一个解析出来的 YAML 节点。
///
/// 子节点直接按值持有（C++17 允许 `std::vector<Node>` 的元素类型在定义时尚未
/// 完整），因此复制/移动一份 Document 就是一次深拷贝，没有所有权与生命周期
/// 的坑。映射用平行数组保存键、键位置与值：`keys[i]` 对应 `values[i]`，键的
/// 位置单独留着，是为了"未知键/重复键"能精确指到键名所在的列。
struct Node {
    NodeKind kind = NodeKind::kNull;

    /// 该节点在源文本中的起始位置。
    int line = 0;
    int column = 0;

    /// 标量文本：kString 是解码后的值，其余是源文本里的词法形式（用于报错）。
    std::string text;

    long long integer = 0;  // kInt
    double number = 0.0;    // kFloat
    bool boolean = false;   // kBool

    std::vector<Node> items;  // kSequence

    // kMapping：键、键的行列、值。三者按相同下标一一对应。
    std::vector<std::string> keys;
    std::vector<int> key_lines;
    std::vector<int> key_columns;
    std::vector<Node> values;

    /// 映射的成员数 / 列表的元素数；标量返回 1。
    size_t size() const {
        if (kind == NodeKind::kMapping) {
            return keys.size();
        }
        if (kind == NodeKind::kSequence) {
            return items.size();
        }
        return 1;
    }
};

/// 一次语法解析的结果。root 是顶层映射。
struct Document {
    Node root;
};

/// Parse 的返回值。ok == false 时 errors 至少一条，document 为空。
struct ParseResult {
    bool ok = false;
    Document document;
    std::vector<ParseError> errors;
};

/// `profiles:` 里一条 override 的**原始**形态：键、值、行列号。
///
/// 停在这一层是刻意的：`key` 原样保留（"`detector.period_ms`"），值按 YAML 的
/// 类型推断结果留下（整数/浮点/布尔/字符串），但**没有任何字段被解释成
/// ComponentSpec 的成员**。白名单、`<组件名>.<字段>` 的拆分、类型检查与错误码
/// 都在 profile.h —— 那属于部署策略，不属于 YAML 语法。
struct ProfileOverrideSpec {
    std::string key;  // 原文的键，未拆分、未校验
    NodeKind kind = NodeKind::kNull;
    long long integer = 0;  // kind == kInt 时的值
    double number = 0.0;    // kind == kFloat 时的值
    std::string describe;   // 值的可读形式（"整数 50"），来自 DescribeNode，只用于诊断
    int key_line = 0;       // 键所在行列：错误要说清"是哪一行写错了"
    int key_column = 0;
    int value_line = 0;  // 值所在行列：类型错误指向值本身
    int value_column = 0;
};

/// `profiles:` 里一个 profile 的原始形态。
struct ProfileSpec {
    std::string name;
    int line = 0;  // profile 名所在行（审计与"可用 profile"列表用）
    int column = 0;
    std::string executor;   // 引用的 executor 名；空 = 这一层没写
    int executor_line = 0;  // executor 值所在行；0 = 没写
    std::vector<ProfileOverrideSpec> overrides;
};

/// 一条降级规则声明，**复用**行式 DSL 的那份 POD（`config::DegradationSpec`）。
///
/// 不另造一套类型是刻意的：同一份声明在语义层必须是同一个东西，否则
/// `supcfg::Validate` / `Build` 要么得写两份，要么得加一层转换，两条路都会漂移。
/// 本文件只从 config.h 拿这个 POD，不调用它的任何行式解析函数。
using DegradationSpec = config::DegradationSpec;

/// 部署配置：GraphSpec 加上 GraphSpec 装不下的部署字段。
///
/// `cores` 是设计稿里真实存在的部署约束，但 `deploy::GraphSpec` 没有核绑定
/// 字段（见 config.h 文件头对 `cores` 的说明）。这里保留在旁路表里，而不是
/// 解析完就丢掉：调用方可以从这里拿到核绑定去做装配，visitor 也不会因为
/// "解析器接受了但没人能读"而困惑。
/// `profiles` 同理由这里交出去：本层只保证"写成什么样、写在第几行"如实交出去，
/// 白名单与覆盖语义在 profile.h（见下）。
struct Deployment {
    int version = 1;
    deploy::GraphSpec graph;
    std::map<std::string, std::vector<int>> process_cores;

    /// 顶层 `degradations:` 块展开后的规则声明，按源顺序（`levels` 在前、
    /// `recovery` 在后）。每一项是**一条 `(from, to)` 规则**——与
    /// `config.h` 的 `ParseResult::degradations` 同类型，所以调用方可以直接
    /// `supcfg::Validate(deployment.degradations, actions, options)` /
    /// `supcfg::Build(...)`，中间没有任何转换。
    ///
    /// 本层只保证"写成什么样、写在第几行"如实交出去：级别名是否合法、动作是否
    /// 已注册、`(from,to)` 是否重复、`confirm_ms`/`hold_ms` 是否与
    /// `Supervisor::Options` 矛盾，全由 supervisor_config.h 的 Build 期校验判
    /// （与 channels/components 交给 `deploy::Validate` 的分工完全一致）。
    /// 没有 `degradations:` 块时为空，此时行为与加入本块之前逐字节一致。
    std::vector<DegradationSpec> degradations;

    /// 顶层 `profiles:` 块，按源顺序。没有这个块时为空。
    ///
    /// 为什么解析器只把它读成"原始形态"、不在这里解释：override 的键是
    /// `<组件名>.<字段>`，而"哪些字段允许被 profile 覆盖"是**部署策略**
    /// （白名单与其论证见 profile.h 文件头、docs/36-profiles.md §3），不是
    /// YAML 语法。这层与 profile.h 的分工是「语法/形状」对「语义/策略」：
    /// 这里负责把值、类型与行列号原样留下，覆盖、审计与重新校验在 profile.h。
    std::vector<ProfileSpec> profiles;
};

/// ParseDeployment 的返回值。
struct DeploymentResult {
    bool ok = false;
    Deployment deployment;
    std::vector<ParseError> errors;
};

/// 节点类型的中文名，用于错误信息。
inline const char* NodeKindName(NodeKind kind) {
    switch (kind) {
        case NodeKind::kNull:
            return "空值";
        case NodeKind::kBool:
            return "布尔值";
        case NodeKind::kInt:
            return "整数";
        case NodeKind::kFloat:
            return "浮点数";
        case NodeKind::kString:
            return "字符串";
        case NodeKind::kSequence:
            return "列表";
        case NodeKind::kMapping:
            return "映射";
    }
    return "未知节点";
}

/// 在映射里按键查找；不是映射或找不到时返回 nullptr。
inline const Node* FindMember(const Node& mapping, const std::string& key) {
    if (mapping.kind != NodeKind::kMapping) {
        return nullptr;
    }
    for (size_t index = 0; index < mapping.keys.size(); ++index) {
        if (mapping.keys[index] == key) {
            return &mapping.values[index];
        }
    }
    return nullptr;
}

/// 按下标取列表元素；越界返回 nullptr。
inline const Node* SequenceAt(const Node& sequence, size_t index) {
    if (sequence.kind != NodeKind::kSequence || index >= sequence.items.size()) {
        return nullptr;
    }
    return &sequence.items[index];
}

/// 把一条错误格式化成稳定的单行文本：
///
///     第 7 行第 3 列: 期望 ":"，实际是 "-"
inline std::string Format(const ParseError& error) {
    return "第 " + std::to_string(error.line) + " 行第 " + std::to_string(error.column) +
           " 列: " + error.message;
}

/// 多条错误，一行一条。
inline std::string Format(const std::vector<ParseError>& errors) {
    std::string text;
    for (const ParseError& error : errors) {
        text += Format(error);
        text += '\n';
    }
    return text;
}

namespace detail {

/// 单文件字节上限；超过直接拒绝（部署文件不该有 4 MiB）。
inline constexpr size_t kMaxInputBytes = 4u * 1024u * 1024u;

/// 单行字节上限；超过报错并终止（超长行通常是生成器或粘贴事故）。
inline constexpr size_t kMaxLineBytes = 65536;

/// 单次最多收集的错误条数；超出后继续解析但不再追加，避免错误风暴。
inline constexpr size_t kMaxErrors = 100;

/// 嵌套深度上限；部署配置正常不超过 4 层，这里留足余量。
inline constexpr size_t kMaxDepth = 32;

/// SCHED_DEADLINE 的内核边界，只用于拼错误消息，**不是**判定依据。
///
/// runtime 的下界是 `__checkparam_dl` 的固定粒度（实测 1023 ns 拒 / 1024 ns 过，
/// 与 period 无关）；period 的区间来自两个 sysctl，默认 100 µs .. 4 s，宿主可调。
/// 正因为它可调，YAML 层不拿 period 区间当判据（否则调过 sysctl 的机器会被误拒），
/// 只把边界写进消息；真正的区间校验在 Build 期（`E_EXECUTOR_DEADLINE_PERIOD_RANGE`）。
inline std::string DeadlineBoundsHint() {
    return "边界：runtime ≥ " + std::to_string(deploy::kMinDeadlineRuntimeNs) +
           " ns 且 runtime ≤ period（本实现取 deadline = period）；period 默认 ∈ [100 µs, "
           "4 s]，实际区间由宿主 sched_deadline_period_{min,max}_us 决定，Build 期按实际值校验";
}

/// 错误信息里的用户输入预览：避免把 64 KiB 的 token 塞进 message。
inline std::string Preview(const std::string& text, size_t limit = 40) {
    if (text.size() <= limit) {
        return text;
    }
    return text.substr(0, limit) + "...";
}

/// 带引号的预览，用于"实际是 xxx"。
inline std::string Quote(const std::string& text) {
    return "\"" + Preview(text) + "\"";
}

inline bool IsDigit(char ch) {
    return ch >= '0' && ch <= '9';
}

inline bool IsSpace(char ch) {
    return ch == ' ' || ch == '\t';
}

inline std::string Trim(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && IsSpace(text[begin])) {
        ++begin;
    }
    while (end > begin && IsSpace(text[end - 1])) {
        --end;
    }
    return text.substr(begin, end - begin);
}

/// 首个词（到空白为止），用于"期望 X，实际是 Y"里的 Y。
inline std::string FirstToken(const std::string& text) {
    size_t end = 0;
    while (end < text.size() && !IsSpace(text[end])) {
        ++end;
    }
    return text.substr(0, end);
}

inline std::string DescribeByte(unsigned char byte) {
    char buffer[8];
    std::snprintf(buffer, sizeof(buffer), "0x%02X", static_cast<unsigned int>(byte));
    return std::string(buffer);
}

/// 节点的可读描述，用于类型错误：`字符串 "abc"`、`整数 8`、`列表`。
inline std::string DescribeNode(const Node& node) {
    switch (node.kind) {
        case NodeKind::kNull:
            return "空值";
        case NodeKind::kBool:
            return node.boolean ? "布尔值 true" : "布尔值 false";
        case NodeKind::kInt:
            return "整数 " + node.text;
        case NodeKind::kFloat:
            return "浮点数 " + node.text;
        case NodeKind::kString:
            return "字符串 " + Quote(node.text);
        case NodeKind::kSequence:
            return "列表";
        case NodeKind::kMapping:
            return "映射";
    }
    return "未知节点";
}

/// 一行去注释、去尾部空白之后的内容。
struct Line {
    int number = 0;  // 物理行号，从 1 起算
    int indent = 0;  // 行首空格数
    std::string content;
};

class Parser {
public:
    ParseResult Run(const std::string& text) {
        ParseResult result;
        if (!Prepare(text)) {
            result.errors = std::move(errors_);
            return result;
        }
        if (lines_.empty()) {
            AddError(1, 1, "配置为空：没有任何键值对");
        } else if (lines_.front().indent != 0) {
            AddError(lines_.front().number, lines_.front().indent + 1,
                     "顶层内容不能缩进：第 " + std::to_string(lines_.front().number) + " 行缩进 " +
                         std::to_string(lines_.front().indent) + " 空格");
        } else if (InferIndentUnit()) {
            root_ = ParseBlock(0, static_cast<int>(kMaxDepth));
            if (root_.kind != NodeKind::kMapping) {
                if (errors_.empty()) {
                    AddError(root_.line, root_.column,
                             "顶层必须是映射（key: value），实际是" + DescribeNode(root_));
                }
            } else if (index_ < lines_.size()) {
                const Line& line = lines_[index_];
                AddError(line.number, line.indent + 1,
                         "缩进不对齐：第 " + std::to_string(line.number) + " 行缩进 " +
                             std::to_string(line.indent) +
                             " 空格，与任何外层块都不匹配（顶层缩进为 0）");
            }
        }
        result.ok = errors_.empty();
        if (result.ok) {
            result.document.root = std::move(root_);
        }
        result.errors = std::move(errors_);
        return result;
    }

private:
    // ---- 预处理 ------------------------------------------------------------

    bool Prepare(const std::string& text) {
        size_t position = 0;
        // 跳过 UTF-8 BOM，避免带 BOM 的文件第一行整体错位。
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            position = 3;
        }
        if (text.size() - position > kMaxInputBytes) {
            AddError(1, 1,
                     "输入有 " + std::to_string(text.size() - position) + " 字节，超过上限 " +
                         std::to_string(kMaxInputBytes) + " 字节");
            return false;
        }
        while (position < text.size()) {
            size_t end = position;
            while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
                ++end;
            }
            ++line_count_;
            if (end - position > kMaxLineBytes) {
                AddError(line_count_, static_cast<int>(kMaxLineBytes) + 1,
                         "第 " + std::to_string(line_count_) + " 行有 " +
                             std::to_string(end - position) + " 字节，超过单行上限 " +
                             std::to_string(kMaxLineBytes) + " 字节；该行已拒绝");
                return false;
            }
            if (!HandleLine(text.substr(position, end - position), line_count_)) {
                return false;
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
        return true;
    }

    bool HandleLine(const std::string& raw, int number) {
        size_t index = 0;
        while (index < raw.size() && raw[index] == ' ') {
            ++index;
        }
        const int indent = static_cast<int>(index);
        if (index < raw.size() && raw[index] == '\t') {
            AddError(number, indent + 1, "缩进中出现 Tab 字符；YAML 只允许空格缩进");
            return false;
        }
        // 控制字符一律拒绝：一份"看起来像文本"的配置不该把 NUL 带进名字里。
        for (size_t i = 0; i < raw.size(); ++i) {
            const unsigned char byte = static_cast<unsigned char>(raw[i]);
            if (byte == '\t') {
                continue;  // 行内分隔允许 Tab（缩进之外）
            }
            if (byte < 0x20 || byte == 0x7F) {
                AddError(number, static_cast<int>(i) + 1,
                         "出现非法控制字符（字节 " + DescribeByte(byte) + "）；配置只允许可见文本");
                return false;
            }
        }
        size_t content_end = raw.size();
        StripComment(raw, index, &content_end);
        while (content_end > index && IsSpace(raw[content_end - 1])) {
            --content_end;
        }
        if (content_end == index) {
            return true;  // 空行或纯注释
        }
        const std::string content = raw.substr(index, content_end - index);
        if (content == "---" || content.compare(0, 4, "--- ") == 0 || content == "..." ||
            content.compare(0, 4, "... ") == 0) {
            AddError(number, indent + 1,
                     "不支持文档分隔符 " + Quote(content) + "；一个文件只能有一份顶层映射");
            return false;
        }
        if (content[0] == '%') {
            AddError(number, indent + 1, "不支持 YAML 指令 " + Quote(FirstToken(content)));
            return false;
        }
        lines_.push_back(Line{number, indent, content});
        return true;
    }

    /// 去掉一行里的注释。引号不闭合时 content_end 保持行尾，由内联解析给出
    /// 精确的"字符串没有闭合"错误。
    static void StripComment(const std::string& raw, size_t content_start, size_t* content_end) {
        bool in_single = false;
        bool in_double = false;
        bool escaped = false;
        for (size_t i = content_start; i < raw.size(); ++i) {
            const char ch = raw[i];
            if (in_double) {
                if (escaped) {
                    escaped = false;
                } else if (ch == '\\') {
                    escaped = true;
                } else if (ch == '"') {
                    in_double = false;
                }
                continue;
            }
            if (in_single) {
                if (ch == '\'') {
                    if (i + 1 < raw.size() && raw[i + 1] == '\'') {
                        ++i;
                    } else {
                        in_single = false;
                    }
                }
                continue;
            }
            if ((ch == '"' || ch == '\'') && IsQuoteStart(raw, i, content_start)) {
                (ch == '"' ? in_double : in_single) = true;
                continue;
            }
            if (ch == '#' && (i == content_start || IsSpace(raw[i - 1]))) {
                *content_end = i;
                return;
            }
        }
        *content_end = raw.size();
    }

    /// 引号只有在"标量的开头"才开启字符串：`don't` 里的撇号不是引号。
    static bool IsQuoteStart(const std::string& raw, size_t index, size_t content_start) {
        if (index == content_start) {
            return true;
        }
        const char previous = raw[index - 1];
        return IsSpace(previous) || previous == ':' || previous == '-' || previous == '[' ||
               previous == ',' || previous == '{';
    }

    bool InferIndentUnit() {
        for (const Line& line : lines_) {
            if (line.indent == 0) {
                continue;
            }
            if (line.indent != 2 && line.indent != 4) {
                AddError(line.number, 1,
                         "缩进单位必须是 2 或 4 个空格：第 " + std::to_string(line.number) +
                             " 行是首个缩进行，缩进 " + std::to_string(line.indent) + " 空格");
                return false;
            }
            indent_unit_ = line.indent;
            return true;
        }
        return true;  // 没有任何缩进行：单位不影响结果
    }

    // ---- 语法 --------------------------------------------------------------

    Node ParseBlock(int indent, int depth) {
        if (depth <= 0) {
            const Line& line = lines_[index_];
            AddError(line.number, line.indent + 1,
                     "嵌套深度超过上限 " + std::to_string(kMaxDepth) + " 层");
            SkipBlock(indent);
            return MakeNode(NodeKind::kNull, line.number, line.indent + 1);
        }
        const Line& line = lines_[index_];
        if (StartsDash(line.content)) {
            return ParseSequence(indent, depth);
        }
        if (FindKeyColon(line.content) != std::string::npos) {
            return ParseMapping(indent, depth);
        }
        AddError(line.number, line.indent + 1,
                 "期望 \"key: value\" 或 \"- item\"，实际是 " + Quote(FirstToken(line.content)) +
                     "：不支持多行标量");
        SkipBlock(indent);
        return MakeNode(NodeKind::kNull, line.number, line.indent + 1);
    }

    Node ParseMapping(int indent, int depth) {
        Node node = MakeNode(NodeKind::kMapping, lines_[index_].number, lines_[index_].indent + 1);
        std::map<std::string, int> seen;  // 键 -> 首次出现的行号
        while (index_ < lines_.size()) {
            const Line& line = lines_[index_];
            if (line.indent < indent) {
                break;
            }
            if (line.indent > indent) {
                AddError(line.number, line.indent + 1,
                         "缩进不对齐：第 " + std::to_string(line.number) + " 行缩进 " +
                             std::to_string(line.indent) + " 空格，所在的映射缩进 " +
                             std::to_string(indent) + " 空格，缩进单位 " +
                             std::to_string(indent_unit_) + " 空格");
                SkipBlock(indent);
                continue;
            }
            if (StartsDash(line.content)) {
                AddError(line.number, line.indent + 1,
                         "期望 \":\"，实际是 \"-\"：列表项不能与映射键同级");
                SkipBlock(indent);
                continue;
            }
            const size_t colon = FindKeyColon(line.content);
            if (colon == std::string::npos) {
                AddError(line.number, line.indent + 1,
                         "期望 \":\"，实际是 " + Quote(FirstToken(line.content)));
                SkipBlock(indent);
                continue;
            }
            std::string key;
            int key_column = line.indent + 1;
            if (!ParseKey(line, colon, &key, &key_column)) {
                SkipBlock(indent);
                continue;
            }
            const auto inserted = seen.emplace(key, line.number);
            const bool duplicate = !inserted.second;
            if (duplicate) {
                AddError(line.number, key_column,
                         "重复的键 " + Quote(key) + "（首次出现在第 " +
                             std::to_string(inserted.first->second) + " 行）");
            }
            size_t value_offset = colon + 1;
            while (value_offset < line.content.size() && IsSpace(line.content[value_offset])) {
                ++value_offset;
            }
            const int value_column = line.indent + 1 + static_cast<int>(value_offset);
            Node value;
            if (value_offset < line.content.size()) {
                const size_t errors_before = errors_.size();
                value = ParseInline(line.content.substr(value_offset), line.number, value_column,
                                    depth - 1);
                const bool value_ok = errors_.size() == errors_before;
                ++index_;
                if (index_ < lines_.size() && lines_[index_].indent > indent) {
                    if (value_ok) {
                        const Line& extra = lines_[index_];
                        AddError(extra.number, extra.indent + 1,
                                 "字段 " + Quote(key) + " 已经有内联值，不能再有子块");
                    }
                    SkipBlock(indent);
                }
            } else {
                ++index_;
                if (index_ < lines_.size() && lines_[index_].indent > indent) {
                    value = ParseChild(indent, depth, key);
                } else {
                    value = MakeNode(NodeKind::kNull, line.number, value_column);
                }
            }
            if (!duplicate) {
                node.keys.push_back(std::move(key));
                node.key_lines.push_back(line.number);
                node.key_columns.push_back(key_column);
                node.values.push_back(std::move(value));
            }
        }
        return node;
    }

    Node ParseSequence(int indent, int depth) {
        Node node = MakeNode(NodeKind::kSequence, lines_[index_].number, lines_[index_].indent + 1);
        while (index_ < lines_.size()) {
            Line& line = lines_[index_];
            const int line_number = line.number;
            if (line.indent < indent) {
                break;
            }
            if (line.indent > indent) {
                AddError(line.number, line.indent + 1,
                         "缩进不对齐：第 " + std::to_string(line.number) + " 行缩进 " +
                             std::to_string(line.indent) + " 空格，所在的列表缩进 " +
                             std::to_string(indent) + " 空格，缩进单位 " +
                             std::to_string(indent_unit_) + " 空格");
                SkipBlock(indent);
                continue;
            }
            if (!StartsDash(line.content)) {
                AddError(line.number, line.indent + 1,
                         "期望 \"-\"，实际是 " + Quote(FirstToken(line.content)));
                SkipBlock(indent);
                continue;
            }
            size_t offset = 1;
            while (offset < line.content.size() && IsSpace(line.content[offset])) {
                ++offset;
            }
            if (offset >= line.content.size()) {
                ++index_;
                if (index_ < lines_.size() && lines_[index_].indent > indent) {
                    node.items.push_back(ParseChild(indent, depth, "列表项"));
                } else {
                    node.items.push_back(MakeNode(NodeKind::kNull, line_number, line.indent + 1));
                }
                continue;
            }
            const std::string rest = line.content.substr(offset);
            const int rest_column = line.indent + 1 + static_cast<int>(offset);
            if (StartsDash(rest) || FindKeyColon(rest) != std::string::npos) {
                // `- key: value` / `- - item`：把这一行就地改写成"从 rest 开始的
                // 块"，缩进取 rest 的实际列，后续行必须与它对齐。
                line.content = rest;
                line.indent = rest_column - 1;
                // 这里必须扣一层 depth：`- - - ...` 是每层一个列表容器，如果原样
                // 传 depth，ParseBlock -> ParseSequence 会无限递归（单行 64 KiB
                // 的 "- " 串就能栈溢出，见 docs/30 §2.3）。
                if (StartsDash(rest)) {
                    node.items.push_back(ParseBlock(line.indent, depth - 1));
                } else {
                    node.items.push_back(ParseMapping(line.indent, depth - 1));
                }
                continue;
            }
            const size_t errors_before = errors_.size();
            node.items.push_back(ParseInline(rest, line_number, rest_column, depth - 1));
            const bool value_ok = errors_.size() == errors_before;
            ++index_;
            if (index_ < lines_.size() && lines_[index_].indent > indent) {
                if (value_ok) {
                    const Line& extra = lines_[index_];
                    AddError(extra.number, extra.indent + 1, "列表项已经有内联值，不能再有子块");
                }
                SkipBlock(indent);
            }
        }
        return node;
    }

    /// 解析 `key:` 换行之后的子块，顺带检查缩进是否恰好深一层。
    Node ParseChild(int parent_indent, int depth, const std::string& owner) {
        const Line& line = lines_[index_];
        const int expected = parent_indent + indent_unit_;
        if (line.indent != expected) {
            const std::string where =
                "字段 " + Quote(owner) + " 之后应缩进 " + std::to_string(expected) + " 空格";
            const std::string actual = "，实际是 " + std::to_string(line.indent) + " 空格";
            if (line.indent > expected) {
                AddError(line.number, line.indent + 1,
                         "缩进跳级：" + where + "（父级 " + std::to_string(parent_indent) +
                             " + 缩进单位 " + std::to_string(indent_unit_) + "）" + actual);
            } else {
                AddError(line.number, line.indent + 1,
                         "缩进不对齐：" + where + actual + "（父级 " +
                             std::to_string(parent_indent) + "，缩进单位 " +
                             std::to_string(indent_unit_) + "）");
            }
            SkipBlock(parent_indent);
            return MakeNode(NodeKind::kNull, line.number, line.indent + 1);
        }
        return ParseBlock(expected, depth - 1);
    }

    /// 解析 `key:` 之后、或者 `- ` 之后的内联值：标量或行内列表。
    Node ParseInline(const std::string& raw, int line, int column, int depth) {
        const std::string text = Trim(raw);
        if (text.empty()) {
            return MakeNode(NodeKind::kNull, line, column);
        }
        const char first = text[0];
        switch (first) {
            case '[':
                return ParseFlowSequence(text, line, column, depth);
            case '{':
                // 只放行**空**映射 `{}`：这是人类写"这一层没有内容"最常用的写法
                // （`profiles.prod.overrides: {}`），语义上没有第二种解释。非空的
                // flow mapping 仍然报错——那会引入引号/嵌套/逗号的完整 YAML 面，
                // 而部署配置没有任何理由需要它。
                if (text == "{}") {
                    return MakeNode(NodeKind::kMapping, line, column);
                }
                AddError(line, column, "不支持 flow mapping（{a: b}）；请用缩进映射");
                return MakeNode(NodeKind::kNull, line, column);
            case '&':
                AddError(line, column, "不支持锚点（&name）");
                return MakeNode(NodeKind::kNull, line, column);
            case '*':
                AddError(line, column, "不支持别名（*name）");
                return MakeNode(NodeKind::kNull, line, column);
            case '!':
                AddError(line, column, "不支持标签（!!type / !type）");
                return MakeNode(NodeKind::kNull, line, column);
            case '|':
            case '>':
                AddError(line, column, "不支持多行字符串（| / >）；请用 \"...\" 写单行字符串");
                return MakeNode(NodeKind::kNull, line, column);
            case '@':
            case '`':
                AddError(line, column,
                         std::string("保留字符 \"") + first + "\" 不能出现在未加引号的标量开头");
                return MakeNode(NodeKind::kNull, line, column);
            case '?':
                AddError(line, column, "不支持显式键（? key）");
                return MakeNode(NodeKind::kNull, line, column);
            case '"':
            case '\'': {
                size_t index = 0;
                std::string value;
                if (!ParseQuoted(text, index, line, column, &value)) {
                    return MakeNode(NodeKind::kNull, line, column);
                }
                size_t rest = index;
                while (rest < text.size() && IsSpace(text[rest])) {
                    ++rest;
                }
                if (rest < text.size()) {
                    AddError(line, column + static_cast<int>(rest),
                             "字符串结束后还有多余内容 " + Quote(text.substr(rest)));
                    return MakeNode(NodeKind::kNull, line, column);
                }
                Node node = MakeNode(NodeKind::kString, line, column);
                node.text = std::move(value);
                return node;
            }
            default:
                break;
        }
        if (HasColonSpace(text)) {
            AddError(line, column,
                     "未加引号的字符串里出现 \":\"（后跟空白或行尾）；请用引号包起来");
            return MakeNode(NodeKind::kNull, line, column);
        }
        return ParseScalar(text, line, column);
    }

    Node ParseFlowSequence(const std::string& text, int line, int column, int depth) {
        Node node = MakeNode(NodeKind::kSequence, line, column);
        if (depth <= 0) {
            AddError(line, column, "嵌套深度超过上限 " + std::to_string(kMaxDepth) + " 层");
            return node;
        }
        size_t index = 1;
        while (true) {
            while (index < text.size() && IsSpace(text[index])) {
                ++index;
            }
            if (index >= text.size()) {
                AddError(line, column,
                         "行内列表缺少收尾的 \"]\"（开头在第 " + std::to_string(line) + " 行第 " +
                             std::to_string(column) + " 列）");
                node.kind = NodeKind::kNull;
                return node;
            }
            if (text[index] == ']') {
                ++index;
                size_t rest = index;
                while (rest < text.size() && IsSpace(text[rest])) {
                    ++rest;
                }
                if (rest < text.size()) {
                    AddError(line, column + static_cast<int>(rest),
                             "行内列表结束后还有多余内容 " + Quote(text.substr(rest)));
                }
                return node;
            }
            if (text[index] == ',') {
                AddError(line, column + static_cast<int>(index),
                         "行内列表出现空元素（多余的逗号）");
                node.kind = NodeKind::kNull;
                return node;
            }
            const int element_column = column + static_cast<int>(index);
            if (text[index] == '[') {
                const size_t close = MatchBracket(text, index);
                if (close == std::string::npos) {
                    AddError(line, column,
                             "行内列表缺少收尾的 \"]\"（开头在第 " + std::to_string(line) +
                                 " 行第 " + std::to_string(column) + " 列）");
                    node.kind = NodeKind::kNull;
                    return node;
                }
                node.items.push_back(ParseFlowSequence(text.substr(index, close - index + 1), line,
                                                       element_column, depth - 1));
                index = close + 1;
            } else if (text[index] == '{') {
                AddError(line, element_column, "不支持 flow mapping（{a: b}）；请用缩进映射");
                node.kind = NodeKind::kNull;
                return node;
            } else if (text[index] == '"' || text[index] == '\'') {
                std::string value;
                if (!ParseQuoted(text, index, line, column, &value)) {
                    node.kind = NodeKind::kNull;
                    return node;
                }
                Node item = MakeNode(NodeKind::kString, line, element_column);
                item.text = std::move(value);
                node.items.push_back(std::move(item));
            } else {
                const size_t start = index;
                while (index < text.size() && text[index] != ',' && text[index] != ']') {
                    ++index;
                }
                const std::string raw = Trim(text.substr(start, index - start));
                if (raw.empty()) {
                    AddError(line, element_column, "行内列表出现空元素（多余的逗号）");
                    node.kind = NodeKind::kNull;
                    return node;
                }
                if (raw.find('[') != std::string::npos || raw.find('{') != std::string::npos) {
                    AddError(line, element_column,
                             "行内列表的元素里不能再出现 \"[\" 或 \"{\"：" + Quote(raw));
                    node.kind = NodeKind::kNull;
                    return node;
                }
                node.items.push_back(ParseInline(raw, line, element_column, depth - 1));
            }
            while (index < text.size() && IsSpace(text[index])) {
                ++index;
            }
            if (index >= text.size()) {
                AddError(line, column,
                         "行内列表缺少收尾的 \"]\"（开头在第 " + std::to_string(line) + " 行第 " +
                             std::to_string(column) + " 列）");
                node.kind = NodeKind::kNull;
                return node;
            }
            if (text[index] == ',') {
                ++index;
                continue;
            }
            if (text[index] == ']') {
                ++index;
                size_t rest = index;
                while (rest < text.size() && IsSpace(text[rest])) {
                    ++rest;
                }
                if (rest < text.size()) {
                    AddError(line, column + static_cast<int>(rest),
                             "行内列表结束后还有多余内容 " + Quote(text.substr(rest)));
                }
                return node;
            }
            AddError(
                line, column + static_cast<int>(index),
                std::string("行内列表的元素之间要用 \",\" 分隔，实际是 \"") + text[index] + "\"");
            node.kind = NodeKind::kNull;
            return node;
        }
    }

    /// 找到与 text[open] == '[' 配对的 ']'；引号内的括号不算。
    static size_t MatchBracket(const std::string& text, size_t open) {
        int depth = 0;
        bool in_single = false;
        bool in_double = false;
        bool escaped = false;
        for (size_t i = open; i < text.size(); ++i) {
            const char ch = text[i];
            if (in_double) {
                if (escaped) {
                    escaped = false;
                } else if (ch == '\\') {
                    escaped = true;
                } else if (ch == '"') {
                    in_double = false;
                }
                continue;
            }
            if (in_single) {
                if (ch == '\'') {
                    if (i + 1 < text.size() && text[i + 1] == '\'') {
                        ++i;
                    } else {
                        in_single = false;
                    }
                }
                continue;
            }
            if (ch == '"') {
                in_double = true;
            } else if (ch == '\'') {
                in_single = true;
            } else if (ch == '[') {
                ++depth;
            } else if (ch == ']') {
                --depth;
                if (depth == 0) {
                    return i;
                }
            }
        }
        return std::string::npos;
    }

    /// 解析一个带引号的字符串；index 指向开引号，返回时指向收尾引号之后。
    bool ParseQuoted(const std::string& text, size_t& index, int line, int column,
                     std::string* out) {
        const char quote = text[index];
        const int quote_column = column + static_cast<int>(index);
        out->clear();
        ++index;
        while (index < text.size()) {
            const char ch = text[index];
            if (ch == quote) {
                if (quote == '\'' && index + 1 < text.size() && text[index + 1] == '\'') {
                    out->push_back('\'');
                    index += 2;
                    continue;
                }
                ++index;
                return true;
            }
            const unsigned char byte = static_cast<unsigned char>(ch);
            if (byte < 0x20 && ch != '\t') {
                AddError(line, column + static_cast<int>(index),
                         "字符串里有未转义的控制字符（字节 " + DescribeByte(byte) +
                             "）；请写成 \\t 或 \\xNN");
                return false;
            }
            if (ch == '\\' && quote == '"') {
                const int escape_column = column + static_cast<int>(index);
                ++index;
                if (index >= text.size()) {
                    AddError(line, escape_column, "字符串末尾的反斜杠缺少转义字符");
                    return false;
                }
                const char escaped = text[index];
                ++index;
                switch (escaped) {
                    case '\\':
                        out->push_back('\\');
                        break;
                    case '"':
                        out->push_back('"');
                        break;
                    case '/':
                        out->push_back('/');
                        break;
                    case 'n':
                        out->push_back('\n');
                        break;
                    case 't':
                        out->push_back('\t');
                        break;
                    case 'r':
                        out->push_back('\r');
                        break;
                    case '0':
                        out->push_back('\0');
                        break;
                    case 'a':
                        out->push_back('\a');
                        break;
                    case 'b':
                        out->push_back('\b');
                        break;
                    case 'f':
                        out->push_back('\f');
                        break;
                    case 'v':
                        out->push_back('\v');
                        break;
                    case 'x': {
                        unsigned int value = 0;
                        if (!ReadHex(text, &index, 2, &value)) {
                            AddError(line, escape_column, "\\x 后需要两位十六进制数字");
                            return false;
                        }
                        out->push_back(static_cast<char>(value));
                        break;
                    }
                    case 'u': {
                        unsigned int value = 0;
                        if (!ReadHex(text, &index, 4, &value)) {
                            AddError(line, escape_column, "\\u 后需要四位十六进制数字");
                            return false;
                        }
                        if (value >= 0xD800 && value <= 0xDFFF) {
                            AddError(line, escape_column,
                                     "不支持 \\u 代理对（emoji 请直接写成 UTF-8）");
                            return false;
                        }
                        AppendUtf8(value, out);
                        break;
                    }
                    default:
                        AddError(line, escape_column,
                                 std::string("字符串里有未知转义 \\") + escaped +
                                     "；支持 \\\\ \\\" \\n \\t \\r \\xNN \\uNNNN");
                        return false;
                }
                continue;
            }
            out->push_back(ch);
            ++index;
        }
        AddError(line, quote_column, "字符串没有闭合（缺少收尾的引号）");
        return false;
    }

    static bool ReadHex(const std::string& text, size_t* index, size_t digits, unsigned int* out) {
        if (*index + digits > text.size()) {
            return false;
        }
        unsigned int value = 0;
        for (size_t i = 0; i < digits; ++i) {
            const int nibble = HexNibble(text[*index + i]);
            if (nibble < 0) {
                return false;
            }
            value = (value << 4) | static_cast<unsigned int>(nibble);
        }
        *index += digits;
        *out = value;
        return true;
    }

    static int HexNibble(char ch) {
        if (ch >= '0' && ch <= '9') {
            return ch - '0';
        }
        if (ch >= 'a' && ch <= 'f') {
            return ch - 'a' + 10;
        }
        if (ch >= 'A' && ch <= 'F') {
            return ch - 'A' + 10;
        }
        return -1;
    }

    static void AppendUtf8(unsigned int code_point, std::string* out) {
        if (code_point < 0x80) {
            out->push_back(static_cast<char>(code_point));
        } else if (code_point < 0x800) {
            out->push_back(static_cast<char>(0xC0 | (code_point >> 6)));
            out->push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
        } else if (code_point < 0x10000) {
            out->push_back(static_cast<char>(0xE0 | (code_point >> 12)));
            out->push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
        } else {
            out->push_back(static_cast<char>(0xF0 | (code_point >> 18)));
            out->push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
            out->push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
        }
    }

    bool ParseKey(const Line& line, size_t colon, std::string* key, int* key_column) {
        const std::string raw = Trim(line.content.substr(0, colon));
        if (raw.empty()) {
            AddError(line.number, line.indent + 1, "键名为空");
            return false;
        }
        *key_column = line.indent + 1;
        if (raw[0] != '"' && raw[0] != '\'') {
            *key = raw;
            return true;
        }
        size_t index = 0;
        std::string value;
        if (!ParseQuoted(raw, index, line.number, *key_column, &value)) {
            return false;
        }
        size_t rest = index;
        while (rest < raw.size() && IsSpace(raw[rest])) {
            ++rest;
        }
        if (rest < raw.size()) {
            AddError(line.number, *key_column + static_cast<int>(rest),
                     "键名结束后还有多余内容 " + Quote(raw.substr(rest)));
            return false;
        }
        *key = std::move(value);
        return true;
    }

    /// 未加引号的标量：类型推断 + 数字解析。
    Node ParseScalar(const std::string& text, int line, int column) {
        Node node = MakeNode(NodeKind::kString, line, column);
        node.text = text;
        if (text == "null" || text == "Null" || text == "NULL" || text == "~") {
            node.kind = NodeKind::kNull;
            return node;
        }
        if (text == "true" || text == "True" || text == "TRUE") {
            node.kind = NodeKind::kBool;
            node.boolean = true;
            return node;
        }
        if (text == "false" || text == "False" || text == "FALSE") {
            node.kind = NodeKind::kBool;
            node.boolean = false;
            return node;
        }
        if (IsIntegerLiteral(text)) {
            if (!ParseInteger(text, line, column, &node.integer)) {
                return MakeNode(NodeKind::kNull, line, column);
            }
            node.kind = NodeKind::kInt;
            return node;
        }
        if (IsFloatLiteral(text)) {
            if (!ParseFloat(text, line, column, &node.number)) {
                return MakeNode(NodeKind::kNull, line, column);
            }
            node.kind = NodeKind::kFloat;
            return node;
        }
        if (HasRadixPrefix(text)) {
            AddError(line, column, "不支持 0x/0b/0o 进制的整数 " + Quote(text) + "；请写成十进制");
            return MakeNode(NodeKind::kNull, line, column);
        }
        if (HasDigitSeparator(text)) {
            AddError(line, column, "不支持数字分隔符 \"_\"：" + Quote(text));
            return MakeNode(NodeKind::kNull, line, column);
        }
        return node;
    }

    static bool IsIntegerLiteral(const std::string& text) {
        if (text.empty()) {
            return false;
        }
        size_t index = 0;
        if (text[index] == '+' || text[index] == '-') {
            ++index;
        }
        if (index >= text.size()) {
            return false;
        }
        for (; index < text.size(); ++index) {
            if (!IsDigit(text[index])) {
                return false;
            }
        }
        return true;
    }

    static bool IsFloatLiteral(const std::string& text) {
        if (text.empty()) {
            return false;
        }
        size_t index = 0;
        if (text[index] == '+' || text[index] == '-') {
            ++index;
        }
        size_t whole_digits = 0;
        while (index < text.size() && IsDigit(text[index])) {
            ++index;
            ++whole_digits;
        }
        size_t fraction_digits = 0;
        if (index < text.size() && text[index] == '.') {
            ++index;
            while (index < text.size() && IsDigit(text[index])) {
                ++index;
                ++fraction_digits;
            }
        }
        if (whole_digits + fraction_digits == 0) {
            return false;
        }
        if (index < text.size() && (text[index] == 'e' || text[index] == 'E')) {
            ++index;
            if (index < text.size() && (text[index] == '+' || text[index] == '-')) {
                ++index;
            }
            size_t exponent_digits = 0;
            while (index < text.size() && IsDigit(text[index])) {
                ++index;
                ++exponent_digits;
            }
            if (exponent_digits == 0) {
                return false;
            }
        }
        return index == text.size();
    }

    bool ParseInteger(const std::string& text, int line, int column, long long* out) {
        const bool negative = text[0] == '-';
        const size_t start = (text[0] == '-' || text[0] == '+') ? 1 : 0;
        unsigned long long magnitude = 0;
        const std::from_chars_result converted =
            std::from_chars(text.data() + start, text.data() + text.size(), magnitude);
        if (converted.ec == std::errc::result_out_of_range) {
            AddError(line, column, "整数 " + Quote(text) + " 超出 64 位有符号整数范围");
            return false;
        }
        if (converted.ec != std::errc() || converted.ptr != text.data() + text.size()) {
            AddError(line, column, "非法的整数 " + Quote(text));
            return false;
        }
        const unsigned long long limit =
            negative ? (1ULL << 63)
                     : static_cast<unsigned long long>(std::numeric_limits<long long>::max());
        if (magnitude > limit) {
            AddError(line, column, "整数 " + Quote(text) + " 超出 64 位有符号整数范围");
            return false;
        }
        if (negative) {
            // 避免 -(2^63) 直接转 long long 的实现定义行为。
            *out = magnitude == 0 ? 0 : -static_cast<long long>(magnitude - 1) - 1;
        } else {
            *out = static_cast<long long>(magnitude);
        }
        return true;
    }

    bool ParseFloat(const std::string& text, int line, int column, double* out) {
        // from_chars 不认前导 '+'（整数部分我们自己也剥掉了符号语义，这里只
        // 需要让词法通过），剥掉它不影响数值。
        const char* begin = text.data();
        const char* end = text.data() + text.size();
        if (begin < end && *begin == '+') {
            ++begin;
        }
        const std::from_chars_result converted =
            std::from_chars(begin, end, *out, std::chars_format::general);
        if (converted.ec == std::errc::result_out_of_range) {
            AddError(line, column, "浮点数 " + Quote(text) + " 超出 double 可表示范围");
            return false;
        }
        if (converted.ec != std::errc() || converted.ptr != end) {
            AddError(line, column, "非法的浮点数 " + Quote(text));
            return false;
        }
        return true;
    }

    static bool HasRadixPrefix(const std::string& text) {
        size_t index = 0;
        if (!text.empty() && (text[index] == '+' || text[index] == '-')) {
            ++index;
        }
        if (index + 2 > text.size() || text[index] != '0') {
            return false;
        }
        const char next = text[index + 1];
        return next == 'x' || next == 'X' || next == 'b' || next == 'B' || next == 'o' ||
               next == 'O';
    }

    static bool HasDigitSeparator(const std::string& text) {
        if (text.find('_') == std::string::npos) {
            return false;
        }
        size_t index = 0;
        if (!text.empty() && (text[index] == '+' || text[index] == '-')) {
            ++index;
        }
        if (index >= text.size() || !IsDigit(text[index])) {
            return false;
        }
        bool digit = false;
        for (; index < text.size(); ++index) {
            const char ch = text[index];
            if (IsDigit(ch)) {
                digit = true;
                continue;
            }
            if (ch == '_' || ch == '.' || ch == '+' || ch == '-' || ch == 'e' || ch == 'E') {
                continue;
            }
            return false;  // 出现别的字符：更像名字，交还给字符串
        }
        return digit;
    }

    static bool HasColonSpace(const std::string& text) {
        for (size_t index = 0; index < text.size(); ++index) {
            if (text[index] != ':') {
                continue;
            }
            if (index + 1 == text.size() || IsSpace(text[index + 1])) {
                return true;
            }
        }
        return false;
    }

    static bool StartsDash(const std::string& content) {
        return content == "-" || (content.size() >= 2 && content[0] == '-' && IsSpace(content[1]));
    }

    /// 找 `key:` 里的冒号：只在引号外、行内列表外，且冒号后是空白或行尾。
    static size_t FindKeyColon(const std::string& content) {
        bool in_single = false;
        bool in_double = false;
        bool escaped = false;
        int bracket_depth = 0;
        for (size_t index = 0; index < content.size(); ++index) {
            const char ch = content[index];
            if (in_double) {
                if (escaped) {
                    escaped = false;
                } else if (ch == '\\') {
                    escaped = true;
                } else if (ch == '"') {
                    in_double = false;
                }
                continue;
            }
            if (in_single) {
                if (ch == '\'') {
                    if (index + 1 < content.size() && content[index + 1] == '\'') {
                        ++index;
                    } else {
                        in_single = false;
                    }
                }
                continue;
            }
            if (ch == '"') {
                in_double = true;
            } else if (ch == '\'') {
                in_single = true;
            } else if (ch == '[') {
                ++bracket_depth;
            } else if (ch == ']') {
                if (bracket_depth > 0) {
                    --bracket_depth;
                }
            } else if (ch == ':' && bracket_depth == 0 &&
                       (index + 1 == content.size() || IsSpace(content[index + 1]))) {
                return index;
            }
        }
        return std::string::npos;
    }

    // ---- 辅助 --------------------------------------------------------------

    static Node MakeNode(NodeKind kind, int line, int column) {
        Node node;
        node.kind = kind;
        node.line = line;
        node.column = column;
        return node;
    }

    /// 跳过一个块：当前行加上所有缩进大于 indent 的后续行。至少前进一行。
    void SkipBlock(int indent) {
        if (index_ < lines_.size()) {
            ++index_;
        }
        while (index_ < lines_.size() && lines_[index_].indent > indent) {
            ++index_;
        }
    }

    void AddError(int line, int column, std::string message) {
        if (errors_.size() >= kMaxErrors) {
            return;
        }
        ParseError error;
        error.line = line < 1 ? 1 : line;
        error.column = column < 1 ? 1 : column;
        error.message = std::move(message);
        errors_.push_back(std::move(error));
    }

    std::vector<Line> lines_;
    size_t index_ = 0;
    int indent_unit_ = 2;
    int line_count_ = 0;
    Node root_;
    std::vector<ParseError> errors_;
};

// ---- 语义映射 --------------------------------------------------------------

/// 把 Document 映射成 Deployment。所有字段错误都带 key/value 的源位置。
class Mapper {
public:
    explicit Mapper(std::vector<ParseError>* errors) : errors_(errors) {}

    bool Map(const Node& root, Deployment* deployment) {
        deployment_ = deployment;
        *deployment_ = Deployment{};
        if (root.kind != NodeKind::kMapping) {
            Error(root.line, root.column,
                  "顶层必须是映射（key: value），实际是" + DescribeNode(root));
            return false;
        }
        for (size_t index = 0; index < root.keys.size(); ++index) {
            const std::string& key = root.keys[index];
            const Node& value = root.values[index];
            const int line = root.key_lines[index];
            const int column = root.key_columns[index];
            if (key == "version") {
                MapVersion(value, line, column);
            } else if (key == "channels") {
                MapChannels(value);
            } else if (key == "components") {
                MapComponents(value);
            } else if (key == "services") {
                MapServices(value);
            } else if (key == "processes") {
                MapProcesses(value);
            } else if (key == "executors") {
                MapExecutors(value);
            } else if (key == "component_executor") {
                MapComponentExecutorEntries(value);
            } else if (key == "cpu_threshold") {
                MapCpuThreshold(value, line, column);
            } else if (key == "profiles") {
                MapProfiles(value);
            } else if (key == "degradations") {
                MapDegradations(value);
            } else if (key == "watchdog") {
                MapWatchdog(value);
            } else if (key == "transport") {
                MapTransport(value);
            } else if (key == "time_base") {
                std::string text;
                if (ReadString(value, "", "time_base", &text)) {
                    if (text != "steady" && text != "tai" && text != "sim") {
                        Error(line, column, "time_base 只能是 steady、tai 或 sim");
                    } else {
                        deployment_->graph.time_base = text;
                    }
                }
            } else if (key == "chain_deadline_ns") {
                long long parsed = 0;
                if (ReadInt(value, "", "chain_deadline_ns", &parsed) && parsed >= 0) {
                    deployment_->graph.chain_deadline_ns = static_cast<uint64_t>(parsed);
                }
            } else if (key == "supervise_restarts") {
                long long parsed = 0;
                if (ReadInt(value, "", "supervise_restarts", &parsed) && parsed >= 0) {
                    deployment_->graph.supervise_restarts = static_cast<int>(parsed);
                }
            } else if (key == "udp_aead") {
                bool flag = false;
                if (ReadBool(value, "", "udp_aead", &flag)) {
                    deployment_->graph.udp_aead = flag;
                    deployment_->graph.udp_aead_declared = true;
                }
            } else if (key == "udp_peers") {
                (void)ReadStringList(value, "", "udp_peers", &deployment_->graph.udp_peers);
            } else if (key == "rtps_gateway") {
                bool flag = false;
                if (ReadBool(value, "", "rtps_gateway", &flag)) {
                    deployment_->graph.rtps_gateway = flag;
                }
            } else if (IsDesignOnlyKey(key)) {
                Error(line, column,
                      "顶层键 " + Quote(key) +
                          " 是设计稿（docs/01-architecture.md §5.3）的字段，当前 GraphSpec "
                          "没有对应结构，YAML 层不静默忽略；见 docs/23-yaml.md §6");
            } else {
                Error(line, column,
                      "未知的顶层键 " + Quote(key) +
                          "；支持的顶层键：version、channels、components、processes、"
                          "services、cpu_threshold、executors、component_executor、profiles、"
                          "degradations、watchdog、transport、time_base、udp_aead、udp_peers、"
                          "rtps_gateway");
            }
        }
        if (deployment_->graph.transport != deploy::GraphSpec::TransportKind::kShm &&
            !deployment_->graph.udp_aead_declared) {
            deployment_->graph.udp_aead = true;
        }
        return errors_->empty();
    }

private:
    void MapVersion(const Node& value, int line, int column) {
        long long version = 0;
        if (!ReadInt(value, "", "version", &version)) {
            return;
        }
        if (version != 1) {
            Error(line, column,
                  "不支持的配置版本 " + std::to_string(version) + "；本解析器只接受 version: 1");
            return;
        }
        deployment_->version = static_cast<int>(version);
    }

    void MapCpuThreshold(const Node& value, int line, int column) {
        double threshold = 0.0;
        if (!ReadNumber(value, "", "cpu_threshold", &threshold)) {
            return;
        }
        if (!(threshold > 0.0) || threshold > 1.0) {
            Error(line, column, "cpu_threshold 必须在 (0, 1] 内，实际是 " + value.text);
            return;
        }
        deployment_->graph.cpu_threshold = threshold;
    }

    void MapChannels(const Node& node) {
        if (node.kind != NodeKind::kSequence) {
            Error(node.line, node.column,
                  "\"channels\" 期望列表（每个元素形如 - name: ...），实际是" + DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.items.size(); ++index) {
            const Node& item = node.items[index];
            const std::string owner = "channels[" + std::to_string(index) + "]";
            if (item.kind != NodeKind::kMapping) {
                Error(item.line, item.column,
                      Quote(owner) + " 期望映射（- name: ...），实际是" + DescribeNode(item));
                continue;
            }
            CheckKeys(item, owner,
                      {"name", "payload_bytes", "history", "depth", "delivery", "subscribers", "many",
                       "merge_from",
                       "auth", "integrity", "lease_timeout_ns", "poison_after", "header", "variable",
                       "notify", "hugepage", "encrypt", "reliability", "durability", "qos_history",
                       "deadline_ns", "lifespan_ns", "liveliness_ns"});
            deploy::ChannelSpec channel;
            bool healthy = true;
            const Node* name = FindMember(item, "name");
            if (name == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"name\"");
                healthy = false;
            } else if (!ReadString(*name, owner, "name", &channel.name)) {
                healthy = false;
            }
            const Node* payload = FindMember(item, "payload_bytes");
            if (payload == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"payload_bytes\"");
                healthy = false;
            } else if (!ReadSize(*payload, owner, "payload_bytes", &channel.payload_bytes)) {
                healthy = false;
            }
            const Node* delivery = FindMember(item, "delivery");
            if (delivery == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"delivery\"");
                healthy = false;
            } else if (!ReadDelivery(*delivery, owner, "delivery", &channel.delivery)) {
                healthy = false;
            }
            const Node* history = FindMember(item, "history");
            const Node* depth = FindMember(item, "depth");
            if (history != nullptr && depth != nullptr) {
                size_t history_value = 0;
                size_t depth_value = 0;
                if (!ReadSize(*history, owner, "history", &history_value) ||
                    !ReadSize(*depth, owner, "depth", &depth_value)) {
                    healthy = false;
                } else if (history_value != depth_value) {
                    Error(item.line, item.column,
                          Quote(owner) + " 的 depth 与 history 必须相同，depth 是正式名字");
                    healthy = false;
                } else {
                    channel.history = depth_value;
                    channel.depth_declared = true;
                }
            } else if (depth != nullptr) {
                if (!ReadSize(*depth, owner, "depth", &channel.history)) {
                    healthy = false;
                } else {
                    channel.depth_declared = true;
                }
            } else if (history != nullptr) {
                if (!ReadSize(*history, owner, "history", &channel.history)) {
                    healthy = false;
                } else {
                    channel.depth_declared = true;
                }
            }
            if (const Node* subscribers = FindMember(item, "subscribers"); subscribers != nullptr) {
                if (!ReadSize(*subscribers, owner, "subscribers", &channel.subscribers)) {
                    healthy = false;
                }
            }
            if (const Node* many = FindMember(item, "many"); many != nullptr) {
                if (!ReadBool(*many, owner, "many", &channel.many)) {
                    healthy = false;
                }
            }
            if (const Node* merge = FindMember(item, "merge_from"); merge != nullptr) {
                if (!ReadStringList(*merge, owner, "merge_from", &channel.merge_from)) {
                    healthy = false;
                }
            }
            // 帧认证：YAML 只声明**模式**，密钥永不进 YAML（docs/38 §4 的结构性决定）。
            // 声明了 mac32/mac64 却没在装配层注入 16 B 密钥时，`Context::Build` 失败
            // （E_CONTEXT_AUTH_KEY_MISSING），不是静默降级成 none（context.h §2）。
            if (const Node* auth = FindMember(item, "auth"); auth != nullptr) {
                if (!ReadAuthMode(*auth, owner, "auth", &channel.auth)) {
                    healthy = false;
                }
            }
            // 槽位完整性校验：同样是逐通道声明，参与段布局与内存池核算。
            if (const Node* integrity = FindMember(item, "integrity"); integrity != nullptr) {
                if (!ReadIntegrity(*integrity, owner, "integrity", &channel.integrity)) {
                    healthy = false;
                }
            }
            if (const Node* lease = FindMember(item, "lease_timeout_ns"); lease != nullptr) {
                long long parsed = 0;
                if (!ReadInt(*lease, owner, "lease_timeout_ns", &parsed) || parsed < 0) {
                    healthy = false;
                } else {
                    channel.lease_timeout_ns = static_cast<uint64_t>(parsed);
                }
            }
            if (const Node* poison = FindMember(item, "poison_after"); poison != nullptr) {
                long long parsed = 0;
                if (!ReadInt(*poison, owner, "poison_after", &parsed) || parsed < 0 ||
                    parsed > 65535) {
                    healthy = false;
                } else {
                    channel.poison_after = static_cast<uint32_t>(parsed);
                }
            }
            if (const Node* header = FindMember(item, "header"); header != nullptr) {
                if (!ReadBool(*header, owner, "header", &channel.header)) {
                    healthy = false;
                }
            }
            auto read_qos_word = [&](const char* key, std::string* out) {
                const Node* node = FindMember(item, key);
                if (node == nullptr) {
                    return true;
                }
                channel.has_qos = true;
                return ReadString(*node, owner, key, out);
            };
            std::string reliability;
            std::string durability;
            std::string qos_history;
            if (!read_qos_word("reliability", &reliability) ||
                !read_qos_word("durability", &durability) ||
                !read_qos_word("qos_history", &qos_history)) {
                healthy = false;
            } else {
                if (!reliability.empty()) {
                    if (reliability == "reliable") {
                        channel.qos.reliability = Reliability::kReliable;
                    } else if (reliability == "best_effort") {
                        channel.qos.reliability = Reliability::kBestEffort;
                    } else {
                        Error(item.line, item.column, Quote(owner) + " reliability 只能是 reliable 或 best_effort");
                        healthy = false;
                    }
                }
                if (!durability.empty()) {
                    if (durability == "transient_local") {
                        channel.qos.durability = Durability::kTransientLocal;
                    } else if (durability == "volatile") {
                        channel.qos.durability = Durability::kVolatile;
                    } else {
                        Error(item.line, item.column,
                              Quote(owner) + " durability 只能是 volatile 或 transient_local");
                        healthy = false;
                    }
                }
                if (!qos_history.empty()) {
                    if (qos_history == "keep_all") {
                        channel.qos.history = History::kKeepAll;
                        if (channel.history == 0) {
                            Error(item.line, item.column, Quote(owner) + " keep_all 必须给出 history 上限");
                            healthy = false;
                        }
                    } else if (qos_history == "keep_last") {
                        channel.qos.history = History::kKeepLast;
                    } else {
                        Error(item.line, item.column, Quote(owner) + " qos_history 只能是 keep_last 或 keep_all");
                        healthy = false;
                    }
                }
            }
            if (const Node* deadline = FindMember(item, "deadline_ns"); deadline != nullptr) {
                long long parsed = 0;
                channel.has_qos = true;
                if (!ReadInt(*deadline, owner, "deadline_ns", &parsed) || parsed < 0) {
                    healthy = false;
                } else {
                    channel.qos.deadline_ns = static_cast<uint64_t>(parsed);
                }
            }
            if (const Node* lifespan = FindMember(item, "lifespan_ns"); lifespan != nullptr) {
                long long parsed = 0;
                channel.has_qos = true;
                if (!ReadInt(*lifespan, owner, "lifespan_ns", &parsed) || parsed < 0) {
                    healthy = false;
                } else {
                    channel.qos.lifespan_ns = static_cast<uint64_t>(parsed);
                }
            }
            if (const Node* liveliness = FindMember(item, "liveliness_ns"); liveliness != nullptr) {
                long long parsed = 0;
                channel.has_qos = true;
                if (!ReadInt(*liveliness, owner, "liveliness_ns", &parsed) || parsed < 0) {
                    healthy = false;
                } else {
                    channel.qos.liveliness_ns = static_cast<uint64_t>(parsed);
                }
            }
            const Node* variable = FindMember(item, "variable");
            const Node* header_node = FindMember(item, "header");
            if (variable != nullptr) {
                if (!ReadBool(*variable, owner, "variable", &channel.variable)) {
                    healthy = false;
                }
            }
            if (header_node != nullptr) {
                if (!ReadBool(*header_node, owner, "header", &channel.header)) {
                    healthy = false;
                }
            }
            if (variable == nullptr && header_node == nullptr) {
                channel.variable = true;
                channel.header = true;
            } else if (channel.variable && header_node == nullptr) {
                channel.header = true;
            }
            if (const Node* notify = FindMember(item, "notify"); notify != nullptr) {
                if (!ReadBool(*notify, owner, "notify", &channel.notify)) {
                    healthy = false;
                }
            }
            if (const Node* hugepage = FindMember(item, "hugepage"); hugepage != nullptr) {
                if (!ReadBool(*hugepage, owner, "hugepage", &channel.hugepage)) {
                    healthy = false;
                }
            }
            if (const Node* encrypt = FindMember(item, "encrypt"); encrypt != nullptr) {
                if (encrypt->kind == NodeKind::kBool) {
                    channel.encrypt = encrypt->boolean;
                } else {
                    std::string mode;
                    if (!ReadString(*encrypt, owner, "encrypt", &mode)) {
                        healthy = false;
                    } else if (mode == "aead" || mode == "on" || mode == "true") {
                        channel.encrypt = true;
                    } else if (mode == "none" || mode == "off" || mode == "false" || mode.empty()) {
                        channel.encrypt = false;
                    } else {
                        Error(encrypt->line, encrypt->column,
                              Quote(owner) + " 的 encrypt 只能是 none 或 aead");
                        healthy = false;
                    }
                }
            }
            if (channel.has_qos) {
                channel.qos.depth = channel.history == 0 ? 1 : channel.history;
            }
            if (healthy) {
                deployment_->graph.channels.push_back(std::move(channel));
            }
        }
    }

    void MapComponents(const Node& node) {
        if (node.kind != NodeKind::kSequence) {
            Error(
                node.line, node.column,
                "\"components\" 期望列表（每个元素形如 - name: ...），实际是" + DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.items.size(); ++index) {
            const Node& item = node.items[index];
            const std::string owner = "components[" + std::to_string(index) + "]";
            if (item.kind != NodeKind::kMapping) {
                Error(item.line, item.column,
                      Quote(owner) + " 期望映射（- name: ...），实际是" + DescribeNode(item));
                continue;
            }
            CheckKeys(item, owner,
                      {"name", "process", "period_ms", "wcet_us", "inputs", "outputs", "let",
                       "jitter_bound_ms", "latency_ms", "latency", "discipline", "trigger",
                       "input_delivery", "executor"});
            deploy::ComponentSpec component;
            bool healthy = true;
            const Node* name = FindMember(item, "name");
            if (name == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"name\"");
                healthy = false;
            } else if (!ReadString(*name, owner, "name", &component.name)) {
                healthy = false;
            }
            const Node* process = FindMember(item, "process");
            if (process == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"process\"");
                healthy = false;
            } else if (!ReadString(*process, owner, "process", &component.process)) {
                healthy = false;
            }
            const Node* period = FindMember(item, "period_ms");
            if (period == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"period_ms\"");
                healthy = false;
            } else if (!ReadNumber(*period, owner, "period_ms", &component.period_ms)) {
                healthy = false;
            }
            if (const Node* wcet = FindMember(item, "wcet_us"); wcet != nullptr) {
                if (!ReadNumber(*wcet, owner, "wcet_us", &component.wcet_us)) {
                    healthy = false;
                }
            }
            if (const Node* let = FindMember(item, "let"); let != nullptr) {
                if (!ReadBool(*let, owner, "let", &component.let)) {
                    healthy = false;
                }
            }
            if (const Node* jitter = FindMember(item, "jitter_bound_ms"); jitter != nullptr) {
                if (!ReadNumber(*jitter, owner, "jitter_bound_ms", &component.jitter_bound_ms)) {
                    healthy = false;
                }
            }
            if (const Node* latency = FindMember(item, "latency_ms"); latency != nullptr) {
                if (!ReadNumber(*latency, owner, "latency_ms", &component.latency_ms)) {
                    healthy = false;
                }
            }
            if (const Node* latency = FindMember(item, "latency"); latency != nullptr) {
                if (!ReadNumber(*latency, owner, "latency", &component.latency_ms)) {
                    healthy = false;
                }
            }
            if (const Node* discipline = FindMember(item, "discipline"); discipline != nullptr) {
                if (!ReadString(*discipline, owner, "discipline", &component.discipline)) {
                    healthy = false;
                } else if (component.discipline == "let") {
                    component.let = true;
                }
            }
            if (const Node* trigger = FindMember(item, "trigger"); trigger != nullptr) {
                if (!ReadString(*trigger, owner, "trigger", &component.trigger)) {
                    healthy = false;
                } else if (!component.trigger.empty() && component.trigger != "period" &&
                           component.trigger != "data") {
                    Error(trigger->line, trigger->column,
                          Quote(owner) + " 的 trigger 只能是 period 或 data");
                    healthy = false;
                }
            }
            if (const Node* inputs = FindMember(item, "inputs"); inputs != nullptr) {
                if (!ReadStringList(*inputs, owner, "inputs", &component.inputs)) {
                    healthy = false;
                }
            }
            if (const Node* outputs = FindMember(item, "outputs"); outputs != nullptr) {
                if (!ReadStringList(*outputs, owner, "outputs", &component.outputs)) {
                    healthy = false;
                }
            }
            if (const Node* delivery = FindMember(item, "input_delivery"); delivery != nullptr) {
                if (!MapInputDelivery(*delivery, owner, &component)) {
                    healthy = false;
                }
            }
            // `executor: rt`：写在这里比写进顶层 component_executor 更就近，因此是
            // 主推写法；两者写同一个组件会被 SetComponentExecutor 判成重复声明。
            if (const Node* executor = FindMember(item, "executor"); executor != nullptr) {
                std::string executor_name;
                if (name == nullptr || component.name.empty()) {
                    healthy = false;  // 没有 name 就无法建立映射（缺 name 已在上面报过）
                } else if (!ReadString(*executor, owner, "executor", &executor_name)) {
                    healthy = false;
                } else if (!SetComponentExecutor(component.name, executor_name, executor->line,
                                                 executor->column)) {
                    healthy = false;
                }
            }
            if (healthy) {
                deployment_->graph.components.push_back(std::move(component));
            }
        }
    }

    // ---- 服务：services ------------------------------------------------------

    /// `services:` —— 服务声明列表，字段与 `deploy::ServiceSpec` 一一对应。
    ///
    /// 为什么这一块必须存在于 YAML 层：`deploy::ServiceSpec` 不是一个可有可无的
    /// 装饰。服务占用的 2 × max_clients 条通道**不在** `channels` 里，预算
    /// （budget.h）与内存池校验（E_POOL_TOO_SMALL）都按这批派生段算账；没有服务
    /// 声明时 `Context::Build` 也不会建服务端/客户端，`ctx.Call()` 直接不可用。
    /// 也就是说：图能写服务之前，"同一份图驱动一个真进程"这条链上永远缺一段——
    /// 这正是本块被补上的原因（见 docs/37-keel-run.md §2.1）。
    ///
    /// 文件格式（每个字段都可选，只有 `name` 必填）：
    ///
    ///     services:
    ///       - name: calibrate        # 服务名，派生通道 svc.<name>.{req,resp}.<i>
    ///         server: detector       # 提供者组件名；不写 → Validate 报 E_SERVICE_NO_SERVER
    ///         clients: [camera]      # 允许调用的组件；不写 = 没有客户端能调
    ///         request_bytes: 16      # 不写 → 0 → E_SERVICE_ZERO_SIZE
    ///         response_bytes: 16
    ///         max_clients: 1         # 并发槽位数（1..64）
    ///         timeout_ns: 2000000    # ctx.Call() 的默认超时；0 → W_SERVICE_TIMEOUT_DEFAULT
    ///
    /// **刻意不支持** `request_type` / `response_type`：那两项是 `TypeId`
    /// （layout_hash + size + name），layout_hash 是 idl 生成器算出来的结构体布局
    /// 哈希，不是人手写的部署参数。让 YAML 能写它，等于让人手抄一个哈希——抄错的
    /// 后果恰好是"加载期校验通过、运行期 type_hash 对不上"。声明服务线格式请用
    /// 生成物（`<Type>_gen.h` 的 GraphSpec）或 C++ 直接构造 `GraphSpec`。
    ///
    /// 本层只判**形状**（列表/映射/标量类型）；语义判定（服务重名、server 引用了
    /// 不存在的组件、载荷为 0、name 与通道撞名、clients 超过 max_clients）仍然只由
    /// `deploy::Validate` 做——与 channels/components 的分工完全一致。
    void MapServices(const Node& node) {
        if (node.kind != NodeKind::kSequence) {
            Error(node.line, node.column,
                  "\"services\" 期望列表（每个元素形如 - name: ...），实际是" + DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.items.size(); ++index) {
            const Node& item = node.items[index];
            const std::string owner = "services[" + std::to_string(index) + "]";
            if (item.kind != NodeKind::kMapping) {
                Error(item.line, item.column,
                      Quote(owner) + " 期望映射（- name: ...），实际是" + DescribeNode(item));
                continue;
            }
            CheckKeys(item, owner,
                      {"name", "server", "clients", "request_bytes", "response_bytes",
                       "max_clients", "timeout_ns"});
            deploy::ServiceSpec service;
            bool healthy = true;
            const Node* name = FindMember(item, "name");
            if (name == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"name\"");
                healthy = false;
            } else if (!ReadString(*name, owner, "name", &service.name)) {
                healthy = false;
            }
            if (const Node* server = FindMember(item, "server"); server != nullptr) {
                if (!ReadString(*server, owner, "server", &service.server)) {
                    healthy = false;
                }
            }
            if (const Node* clients = FindMember(item, "clients"); clients != nullptr) {
                if (!ReadStringList(*clients, owner, "clients", &service.clients)) {
                    healthy = false;
                }
            }
            if (const Node* request = FindMember(item, "request_bytes"); request != nullptr) {
                if (!ReadSize(*request, owner, "request_bytes", &service.request_bytes)) {
                    healthy = false;
                }
            }
            if (const Node* response = FindMember(item, "response_bytes"); response != nullptr) {
                if (!ReadSize(*response, owner, "response_bytes", &service.response_bytes)) {
                    healthy = false;
                }
            }
            if (const Node* max_clients = FindMember(item, "max_clients"); max_clients != nullptr) {
                if (!ReadSize(*max_clients, owner, "max_clients", &service.max_clients)) {
                    healthy = false;
                }
            }
            if (const Node* timeout = FindMember(item, "timeout_ns"); timeout != nullptr) {
                if (!ReadUint64(*timeout, owner, "timeout_ns", &service.timeout_ns)) {
                    healthy = false;
                }
            }
            if (healthy) {
                deployment_->graph.services.push_back(std::move(service));
            }
        }
    }

    // ---- 执行器：executors / component_executor ------------------------------

    /// `executors:` —— 执行器列表。元素里的每个字段都可选，只有 name 必填。
    ///
    /// 为什么 type / policy 在这里就查一次（`Validate` 里还要再查一遍）：YAML 层
    /// 有行列号，能指着 `dedicated` 这个词说"第 12 行第 14 列错了"；`Validate`
    /// 只有 GraphSpec，只能说"某个执行器的 type 非法"。两层都查不是冗余——一层
    /// 服务于人写配置的体验，一层服务于程序化构造 GraphSpec 的调用方。
    ///
    /// `SCHED_DEADLINE` 的带宽走同一条分工：本层判"缺键 / 写 0 / 与 policy 矛盾 /
    /// runtime 越界"（都带行列号），`Validate` 再判一遍；period 的宿主区间
    /// （默认 100 µs .. 4 s，sysctl 可调）**只**在 Build 期判，见 CheckDeadlineBandwidth。
    void MapExecutors(const Node& node) {
        if (node.kind != NodeKind::kSequence) {
            Error(
                node.line, node.column,
                "\"executors\" 期望列表（每个元素形如 - name: ...），实际是" + DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.items.size(); ++index) {
            const Node& item = node.items[index];
            const std::string owner = "executors[" + std::to_string(index) + "]";
            if (item.kind != NodeKind::kMapping) {
                Error(item.line, item.column,
                      Quote(owner) + " 期望映射（- name: ...），实际是" + DescribeNode(item));
                continue;
            }
            CheckKeys(item, owner,
                      {"name", "type", "cores", "policy", "priority", "stack_kb", "nice",
                       "deadline_runtime_ns", "deadline_period_ns", "overrun_policy",
                       "poll_mode"});
            deploy::ExecutorSpec executor;
            bool healthy = true;
            const Node* name = FindMember(item, "name");
            if (name == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"name\"");
                healthy = false;
            } else if (!ReadString(*name, owner, "name", &executor.name)) {
                healthy = false;
            }
            if (const Node* type = FindMember(item, "type"); type != nullptr) {
                if (!ReadString(*type, owner, "type", &executor.type)) {
                    healthy = false;
                } else if (!deploy::IsValidExecutorType(executor.type)) {
                    Error(type->line, type->column,
                          Quote(owner) +
                              " 的字段 \"type\" 只能是 \"thread\" / \"isolated\" / \"pool\" / \"phase\"，"
                              "实际是 " +
                              Quote(executor.type));
                    healthy = false;
                }
            }
            const Node* policy = FindMember(item, "policy");
            bool policy_ok = true;
            if (policy != nullptr) {
                if (!ReadString(*policy, owner, "policy", &executor.policy)) {
                    policy_ok = false;
                } else if (!deploy::IsValidSchedulePolicy(executor.policy)) {
                    Error(policy->line, policy->column,
                          Quote(owner) +
                              " 的字段 \"policy\" 只能是 \"other\" / \"fifo\" / \"rr\" / "
                              "\"deadline\"，实际是 " +
                              Quote(executor.policy));
                    policy_ok = false;
                }
                if (!policy_ok) {
                    healthy = false;
                }
            }
            if (const Node* cores = FindMember(item, "cores"); cores != nullptr) {
                std::vector<int> parsed;
                if (ReadCores(*cores, owner, &parsed)) {
                    executor.cores = std::move(parsed);
                } else {
                    healthy = false;
                }
            }
            // priority / nice 是 int（nice 可为负），stack_kb 是非负 size_t。
            if (const Node* priority = FindMember(item, "priority"); priority != nullptr) {
                if (!ReadCInt(*priority, owner, "priority", &executor.priority)) {
                    healthy = false;
                }
            }
            if (const Node* nice = FindMember(item, "nice"); nice != nullptr) {
                if (!ReadCInt(*nice, owner, "nice", &executor.nice)) {
                    healthy = false;
                }
            }
            if (const Node* stack = FindMember(item, "stack_kb"); stack != nullptr) {
                if (!ReadSize(*stack, owner, "stack_kb", &executor.stack_kb)) {
                    healthy = false;
                }
            }
            // SCHED_DEADLINE 的两个带宽键。单位是**纳秒**，键名与 `ExecutorSpec` 的字段
            // 逐字相同（本块的 stack_kb / priority / nice 也都是同名字段），不另换单位：
            // runtime 的内核下限是 1024 ns，µs 表达不了这个值（字段注释里是同一个理由）。
            const Node* deadline_runtime = FindMember(item, "deadline_runtime_ns");
            const Node* deadline_period = FindMember(item, "deadline_period_ns");
            bool deadline_values_ok = true;
            if (deadline_runtime != nullptr &&
                !ReadUint64(*deadline_runtime, owner, "deadline_runtime_ns",
                            &executor.deadline_runtime_ns)) {
                deadline_values_ok = false;
            }
            if (deadline_period != nullptr &&
                !ReadUint64(*deadline_period, owner, "deadline_period_ns",
                            &executor.deadline_period_ns)) {
                deadline_values_ok = false;
            }
            if (!deadline_values_ok) {
                healthy = false;  // 类型/取值错误已经带行列号报过，不再做交叉判断
            } else if (!CheckDeadlineBandwidth(owner, policy, deadline_runtime, deadline_period,
                                               policy_ok, &executor)) {
                healthy = false;
            }
            if (const Node* overrun = FindMember(item, "overrun_policy"); overrun != nullptr) {
                if (!ReadString(*overrun, owner, "overrun_policy", &executor.overrun_policy)) {
                    healthy = false;
                } else if (!deploy::IsValidOverrunPolicy(executor.overrun_policy)) {
                    Error(overrun->line, overrun->column,
                          Quote(owner) +
                              " 的字段 \"overrun_policy\" 只能是 \"count\" / \"report\" / "
                              "\"abort\"，实际是 " +
                              Quote(executor.overrun_policy));
                    healthy = false;
                }
            }
            if (const Node* poll = FindMember(item, "poll_mode"); poll != nullptr) {
                if (!ReadString(*poll, owner, "poll_mode", &executor.poll_mode)) {
                    healthy = false;
                } else if (!deploy::IsValidPollMode(executor.poll_mode)) {
                    Error(poll->line, poll->column,
                          Quote(owner) +
                              " 的字段 \"poll_mode\" 只能是 \"adaptive\" / \"block\" / "
                              "\"spin\"，实际是 " +
                              Quote(executor.poll_mode));
                    healthy = false;
                }
            }
            if (healthy) {
                deployment_->graph.executors.push_back(std::move(executor));
            }
        }
    }

    /// `policy` 与两个 DL 带宽键的交叉校验。返回 false 表示这个执行器不能收。
    ///
    /// 只判**内核一定会拒、且与宿主无关**的三条（每条都带行列号）：
    ///
    ///   1. `policy: deadline` 缺键、或写 0 —— `__checkparam_dl` 对 0 直接 EINVAL
    ///      （0 在部署图里的含义是"没声明"，见 ExecutorSpec 的字段注释）；
    ///   2. 其它 policy 声明了非 0 带宽 —— 矛盾配置，与 `E_EXECUTOR_DEADLINE_CONFLICT`
    ///      同一条约定：写了就必须生效，不能静默丢弃；
    ///   3. `runtime > period` 或 `runtime < 1024 ns` —— 内核的固定规则，实测边界
    ///      见 docs/42-sched-attrs.md §11.2。
    ///
    /// period 的区间（默认 100 µs .. 4 s）**不在这里判**：那是宿主 sysctl，写死在
    /// 静态层会把调过 sysctl 的机器误拒（deployment.h 的两层校验约定），由 Build 期的
    /// `E_EXECUTOR_DEADLINE_PERIOD_RANGE` 按实际值判；本层只把边界写进错误消息。
    bool CheckDeadlineBandwidth(const std::string& owner, const Node* policy, const Node* runtime,
                                const Node* period, bool policy_ok,
                                deploy::ExecutorSpec* executor) {
        if (!policy_ok) {
            return true;  // policy 自己的错误（类型/取值）已经报过，别拿它做交叉判断
        }
        if (executor->policy != "deadline") {
            if (executor->deadline_runtime_ns == 0 && executor->deadline_period_ns == 0) {
                return true;  // 没写这两个键，或都写 0（0 = 不声明）：既有行为不变
            }
            const Node* where = runtime != nullptr ? runtime : period;
            Error(where->line, where->column,
                  Quote(owner) + " 的 policy=" + executor->policy +
                      " 却声明了 deadline_runtime_ns=" +
                      std::to_string(executor->deadline_runtime_ns) +
                      " / deadline_period_ns=" + std::to_string(executor->deadline_period_ns) +
                      "：这两个键只对 policy=deadline（SCHED_DEADLINE）有效，别的策略下"
                      "它们不会生效——把 policy 改成 deadline，或删掉这两个键（0 = 不声明）。" +
                      DeadlineBoundsHint());
            return false;
        }
        const int policy_line = policy != nullptr ? policy->line : 1;
        const int policy_column = policy != nullptr ? policy->column : 1;
        std::string missing;
        if (runtime == nullptr) {
            missing = "deadline_runtime_ns";
        }
        if (period == nullptr) {
            if (!missing.empty()) {
                missing += " 与 ";
            }
            missing += "deadline_period_ns";
        }
        if (!missing.empty()) {
            Error(policy_line, policy_column,
                  Quote(owner) + " 的 policy=deadline 缺少带宽声明 " + missing +
                      "（两个键必须同时写、单位纳秒、都 > 0）：内核按 runtime/period 分配 "
                      "DL 带宽，缺一个（或写 0）sched_setattr 会直接 EINVAL。" +
                      DeadlineBoundsHint());
            return false;
        }
        if (executor->deadline_runtime_ns == 0 || executor->deadline_period_ns == 0) {
            // 指到写成 0 的那一个键：告诉人该改哪一行，而不是整段执行器。
            const Node* zero = executor->deadline_runtime_ns == 0 ? runtime : period;
            Error(zero->line, zero->column,
                  Quote(owner) + " 的 policy=deadline 的带宽不能为 0：实际是 runtime=" +
                      std::to_string(executor->deadline_runtime_ns) +
                      " period=" + std::to_string(executor->deadline_period_ns) +
                      "。0 在部署图里的含义是「没声明」（内核 __checkparam_dl 对 0 直接 "
                      "EINVAL），两个都必须 > 0。" +
                      DeadlineBoundsHint());
            return false;
        }
        if (executor->deadline_runtime_ns > executor->deadline_period_ns) {
            Error(runtime->line, runtime->column,
                  Quote(owner) +
                      " 的 deadline_runtime_ns=" + std::to_string(executor->deadline_runtime_ns) +
                      " 大于 deadline_period_ns=" + std::to_string(executor->deadline_period_ns) +
                      "：内核要求 runtime ≤ deadline（本实现取 deadline = period），"
                      "sched_setattr 会返回 EINVAL；带宽比例是 runtime/period，不可能超过 "
                      "100%。" +
                      DeadlineBoundsHint());
            return false;
        }
        if (executor->deadline_runtime_ns < deploy::kMinDeadlineRuntimeNs) {
            Error(runtime->line, runtime->column,
                  Quote(owner) +
                      " 的 deadline_runtime_ns=" + std::to_string(executor->deadline_runtime_ns) +
                      " 低于内核下限 " + std::to_string(deploy::kMinDeadlineRuntimeNs) +
                      " ns（__checkparam_dl 的固定粒度：实测 1023 拒 / 1024 过，与 period "
                      "无关）：sched_setattr 会返回 EINVAL。" +
                      DeadlineBoundsHint());
            return false;
        }
        return true;
    }

    /// `component_executor:` —— 映射：组件名 → 执行器名。
    void MapComponentExecutorEntries(const Node& node) {
        if (node.kind != NodeKind::kMapping) {
            Error(
                node.line, node.column,
                "\"component_executor\" 期望映射（组件名: 执行器名），实际是" + DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.keys.size(); ++index) {
            const std::string& component = node.keys[index];
            const Node& value = node.values[index];
            if (component.empty()) {
                Error(node.key_lines[index], node.key_columns[index],
                      "component_executor 里的组件名不能为空");
                continue;
            }
            std::string executor;
            if (!ReadString(value, "component_executor", component.c_str(), &executor)) {
                continue;
            }
            SetComponentExecutor(component, executor, value.line, value.column);
        }
    }

    /// 记录一条"组件 → 执行器"。两种写法都走这里，因此能查出重复声明。
    ///
    /// 为什么两处同时写同一个组件是错误而不是"后者覆盖"：`components[].executor`
    /// 与顶层 `component_executor` 相隔几十行，覆盖语义会让"我在组件里明明写了
    /// prod_exec，为什么跑在 dev_exec 上"变成一个只能靠通读文件回答的问题。
    bool SetComponentExecutor(const std::string& component, const std::string& executor, int line,
                              int column) {
        const auto first = component_executor_lines_.find(component);
        if (first != component_executor_lines_.end()) {
            const auto current = deployment_->graph.component_executor.find(component);
            if (current != deployment_->graph.component_executor.end() &&
                current->second == executor) {
                return true;  // 同一个值写了两次（例如组件重复声明）：幂等，不报错
            }
            Error(line, column,
                  "组件 " + Quote(component) + " 的执行器被声明了两次（首次在第 " +
                      std::to_string(first->second) +
                      " 行）：components 里的 executor 与顶层 component_executor 只能选一种"
                      "写法，否则哪一条生效取决于书写顺序");
            return false;
        }
        component_executor_lines_.emplace(component, line);
        deployment_->graph.component_executor[component] = executor;
        return true;
    }

    bool MapInputDelivery(const Node& node, const std::string& owner,
                          deploy::ComponentSpec* component) {
        if (node.kind != NodeKind::kMapping) {
            Error(node.line, node.column,
                  Quote(owner) +
                      " 的字段 \"input_delivery\" 期望映射（通道名: latest|queue），"
                      "实际是" +
                      DescribeNode(node));
            return false;
        }
        bool healthy = true;
        for (size_t index = 0; index < node.keys.size(); ++index) {
            const std::string& channel = node.keys[index];
            if (channel.empty()) {
                Error(node.key_lines[index], node.key_columns[index],
                      "input_delivery 里的通道名不能为空");
                healthy = false;
                continue;
            }
            const Node& value = node.values[index];
            if (value.kind != NodeKind::kString) {
                Error(value.line, value.column,
                      Quote(owner) + " 的 input_delivery[" + Quote(channel) +
                          "] 期望 \"latest\" 或 \"queue\"，实际是" + DescribeNode(value));
                healthy = false;
                continue;
            }
            if (value.text != "latest" && value.text != "queue") {
                Error(value.line, value.column,
                      Quote(owner) + " 的 input_delivery[" + Quote(channel) +
                          "] 只能是 \"latest\" 或 \"queue\"，实际是" + Quote(value.text));
                healthy = false;
                continue;
            }
            const deploy::Delivery delivery =
                value.text == "queue" ? deploy::Delivery::kQueue : deploy::Delivery::kLatest;
            component->input_delivery[channel] = delivery;
        }
        return healthy;
    }

    void MapProcesses(const Node& node) {
        if (node.kind != NodeKind::kMapping) {
            Error(node.line, node.column,
                  "\"processes\" 期望映射（进程名: {memory_bytes, cores}），实际是" +
                      DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.keys.size(); ++index) {
            const std::string& name = node.keys[index];
            const Node& value = node.values[index];
            const std::string owner = "processes[" + name + "]";
            if (name.empty()) {
                Error(node.key_lines[index], node.key_columns[index], "进程名不能为空");
                continue;
            }
            if (value.kind != NodeKind::kMapping) {
                Error(value.line, value.column,
                      Quote(owner) + " 期望映射（memory_bytes / cores），实际是" +
                          DescribeNode(value));
                continue;
            }
            CheckKeys(value, owner, {"memory_bytes", "cores"});
            if (const Node* memory = FindMember(value, "memory_bytes"); memory != nullptr) {
                size_t bytes = 0;
                if (ReadSize(*memory, owner, "memory_bytes", &bytes)) {
                    deployment_->graph.process_pool_bytes[name] = bytes;
                }
            }
            if (const Node* cores = FindMember(value, "cores"); cores != nullptr) {
                std::vector<int> parsed;
                if (ReadCores(*cores, owner, &parsed)) {
                    deployment_->process_cores[name] = std::move(parsed);
                }
            }
        }
    }

    /// `profiles:` 块：`profile 名 -> {executor, overrides}`。
    ///
    /// 这里只落"形状"：一层映射、两个已知键、overrides 是 `键 -> 标量`。
    /// override 的键是不是 `<组件名>.<字段>`、那个字段允不允许被覆盖，一律交给
    /// profile.h —— 白名单是部署策略，写在解析器里会让它随策略变化而漂移。
    void MapProfiles(const Node& node) {
        if (node.kind != NodeKind::kMapping) {
            Error(node.line, node.column,
                  "\"profiles\" 期望映射（profile 名: {executor, overrides}），实际是" +
                      DescribeNode(node) + "；写法见 docs/36-profiles.md §2");
            return;
        }
        for (size_t index = 0; index < node.keys.size(); ++index) {
            const std::string& name = node.keys[index];
            const Node& value = node.values[index];
            const int line = node.key_lines[index];
            const int column = node.key_columns[index];
            if (name.empty()) {
                Error(line, column, "profile 名不能为空");
                continue;
            }
            if (value.kind != NodeKind::kMapping) {
                Error(value.line, value.column,
                      "profile " + Quote(name) + " 期望映射（executor / overrides），实际是" +
                          DescribeNode(value));
                continue;
            }
            const std::string owner = "profiles[" + name + "]";
            CheckKeys(value, owner, {"executor", "overrides"});
            ProfileSpec profile;
            profile.name = name;
            profile.line = line;
            profile.column = column;
            if (const Node* executor = FindMember(value, "executor"); executor != nullptr) {
                if (ReadString(*executor, owner, "executor", &profile.executor)) {
                    profile.executor_line = executor->line;
                }
            }
            if (const Node* overrides = FindMember(value, "overrides"); overrides != nullptr) {
                MapOverrides(*overrides, name, &profile);
            }
            deployment_->profiles.push_back(std::move(profile));
        }
    }

    /// `overrides:` 块：`<组件名>.<字段>: 标量`。
    ///
    /// 三种"这一层不改任何字段"的写法都接受：省略整个键、写成空值
    /// （`overrides:` 后面什么都不写）、写成空映射/空列表（`{}` / `[]`）。
    /// 它们语义完全相同，为写法差异报错只会让用户猜解析器的口味。
    void MapOverrides(const Node& node, const std::string& profile, ProfileSpec* out) {
        const std::string owner = "profiles[" + profile + "].overrides";
        if (node.kind == NodeKind::kNull) {
            return;
        }
        if (node.kind == NodeKind::kSequence && node.items.empty()) {
            return;
        }
        if (node.kind != NodeKind::kMapping) {
            Error(node.line, node.column,
                  Quote(owner) + " 期望映射（组件名.字段: 值），实际是" + DescribeNode(node));
            return;
        }
        for (size_t index = 0; index < node.keys.size(); ++index) {
            const std::string& key = node.keys[index];
            const Node& value = node.values[index];
            if (key.empty()) {
                Error(node.key_lines[index], node.key_columns[index],
                      Quote(owner) + " 里的键不能为空；期望 <组件名>.<字段>");
                continue;
            }
            // 值必须是标量。容器在这里报，是为了让"嵌套写错了"停在语法层；
            // 标量内部的类型（数字/布尔/字符串）留给 profile.h 按字段判。
            if (value.kind == NodeKind::kMapping || value.kind == NodeKind::kSequence) {
                Error(value.line, value.column,
                      Quote(owner) + " 的 " + Quote(key) +
                          " 期望标量值（数字/字符串/布尔），实际是" + DescribeNode(value));
                continue;
            }
            ProfileOverrideSpec override;
            override.key = key;
            override.kind = value.kind;
            override.integer = value.integer;
            override.number = value.number;
            override.describe = DescribeNode(value);
            override.key_line = node.key_lines[index];
            override.key_column = node.key_columns[index];
            override.value_line = value.line;
            override.value_column = value.column;
            out->overrides.push_back(std::move(override));
        }
    }

    // ---- 降级链：degradations -----------------------------------------------

    /// `degradations:` —— 降级链声明。每一项是一个触发源，展开成 1..N 条规则。
    ///
    ///     degradations:
    ///       - trigger: "imu.timeout"       # 触发源名，= Supervisor::Report() 的参数
    ///         levels:                      # 链的每一步；方向由 from/to 决定
    ///           - from: normal
    ///             to: degraded
    ///             confirm_ms: 50
    ///             actions: [reduce_rate]   # 今天只能 1 个动作，见下
    ///         recovery:                    # 可选：恢复规则
    ///           from: safe_stop
    ///           to: normal
    ///           hold_ms: 500
    ///           actions: [resume_rate]
    ///
    /// 为什么一个块会展开成多条 `config::DegradationSpec`：语义层的规则粒度是
    /// **一条 `(from, to)`**（`supcfg::Validate` 的重复判定、`Supervisor` 的
    /// `ActionForLevel` 都按这个粒度），而 YAML 的块粒度是**一个触发源**。
    /// 于是 `levels[i]` 与 `recovery` 各展开一条声明，行号分别指到自己的键。
    ///
    /// 为什么 `actions` 今天只接受 1 个名字：`Supervisor` 一次级别迁移只派发
    /// **一个**动作（`TryDegrade` 挑第一条 `to` 最大的规则，`ActionForLevel` 取
    /// 第一条 `to` 匹配的规则），而 `supcfg::Validate` 拒绝同一条 `(from, to)` 的
    /// 第二条规则。所以"同一级跑两个动作"只能由应用注册**一个**组合动作来实现；
    /// 列表形状保留下来，是为了将来引擎支持动作序列时语法不用改
    /// （论证见 docs/19-supervisor.md §8.9）。
    ///
    /// 本层只判**形状**（列表/映射/标量类型、键是否齐备、动作是不是只有一个）：
    /// 级别名是否合法、动作是否已注册、`(from,to)` 是否重复、`hold_ms` 是否与
    /// `Supervisor::Options::recovery_hold_ns` 矛盾，全部由 `supcfg::Validate` /
    /// `Build` 在 Build 期判（docs/23-yaml.md §5.6、docs/19-supervisor.md §8.8）。
    void MapTransport(const Node& node) {
        auto apply = [&](const std::string& kind) {
            if (kind == "shm") {
                deployment_->graph.transport = deploy::GraphSpec::TransportKind::kShm;
                return true;
            }
            if (kind == "udp") {
                deployment_->graph.transport = deploy::GraphSpec::TransportKind::kUdp;
                return true;
            }
            if (kind == "quic") {
#if defined(KEEL_WITH_NGTCP2)
                deployment_->graph.transport = deploy::GraphSpec::TransportKind::kQuic;
                return true;
#else
                Error(node.line, node.column, "transport: quic 未构建（KEEL_WITH_NGTCP2=OFF）");
                return false;
#endif
            }
            if (kind == "rdma") {
#if defined(KEEL_WITH_RDMA)
                deployment_->graph.transport = deploy::GraphSpec::TransportKind::kRdma;
                return true;
#else
                Error(node.line, node.column, "transport: rdma 未构建（KEEL_WITH_RDMA=OFF）");
                return false;
#endif
            }
            Error(node.line, node.column, "transport 只能是 shm、udp、quic 或 rdma，实际是 " + kind);
            return false;
        };
        if (node.kind == NodeKind::kString) {
            std::string kind;
            if (ReadString(node, "transport", "kind", &kind)) {
                apply(kind);
            }
            return;
        }
        if (node.kind != NodeKind::kMapping) {
            Error(node.line, node.column, "\"transport\" 期望 shm|udp 或映射（kind/bind/peer）");
            return;
        }
        CheckKeys(node, "transport", {"kind", "bind", "peer"});
        if (const Node* kind = FindMember(node, "kind"); kind != nullptr) {
            std::string text;
            if (ReadString(*kind, "transport", "kind", &text)) {
                apply(text);
            }
        } else {
            Error(node.line, node.column, "\"transport\" 缺少 kind");
        }
        if (const Node* bind = FindMember(node, "bind"); bind != nullptr) {
            ReadString(*bind, "transport", "bind", &deployment_->graph.udp_bind);
        }
        if (const Node* peer = FindMember(node, "peer"); peer != nullptr) {
            ReadString(*peer, "transport", "peer", &deployment_->graph.udp_peer);
        }
    }

    void MapWatchdog(const Node& node) {
        if (node.kind != NodeKind::kMapping) {
            Error(node.line, node.column,
                  "\"watchdog\" 期望映射（timeout_ns / fatal_after），实际是" + DescribeNode(node));
            return;
        }
        CheckKeys(node, "watchdog", {"timeout_ns", "fatal_after"});
        deploy::GraphSpec::WatchdogSpec spec;
        spec.enabled = true;
        if (const Node* timeout = FindMember(node, "timeout_ns"); timeout != nullptr) {
            long long parsed = 0;
            if (ReadInt(*timeout, "watchdog", "timeout_ns", &parsed) && parsed > 0) {
                spec.timeout_ns = static_cast<uint64_t>(parsed);
            }
        }
        if (const Node* fatal = FindMember(node, "fatal_after"); fatal != nullptr) {
            long long parsed = 0;
            if (ReadInt(*fatal, "watchdog", "fatal_after", &parsed) && parsed > 0 &&
                parsed <= 1000) {
                spec.fatal_after = static_cast<uint32_t>(parsed);
            }
        }
        if (spec.timeout_ns == 0) {
            Error(node.line, node.column, "\"watchdog.timeout_ns\" 必须是正整数（纳秒）");
            return;
        }
        deployment_->graph.watchdog = spec;
    }

    void MapDegradations(const Node& node) {
        // `degradations:` 后面什么都不写 = 没有降级链：与 profiles.overrides 的
        // 空值约定一致（省略、空值、空列表三种写法没有语义差别，为写法差异报错
        // 只会让用户猜解析器的口味）。
        if (node.kind == NodeKind::kNull) {
            return;
        }
        if (node.kind != NodeKind::kSequence) {
            Error(node.line, node.column,
                  "\"degradations\" 期望列表（每个元素形如 - trigger: ...），实际是" +
                      DescribeNode(node) + "；写法见 docs/23-yaml.md §5.6");
            return;
        }
        for (size_t index = 0; index < node.items.size(); ++index) {
            const Node& item = node.items[index];
            const std::string owner = "degradations[" + std::to_string(index) + "]";
            if (item.kind != NodeKind::kMapping) {
                Error(item.line, item.column,
                      Quote(owner) + " 期望映射（- trigger: ...），实际是" + DescribeNode(item));
                continue;
            }
            CheckKeys(item, owner, {"trigger", "levels", "recovery"});
            const Node* trigger = FindMember(item, "trigger");
            std::string name;
            if (trigger == nullptr) {
                Error(item.line, item.column, Quote(owner) + " 缺少必填键 \"trigger\"");
                continue;  // 没有触发源名，展开出的规则全部没有意义
            }
            if (!ReadString(*trigger, owner, "trigger", &name)) {
                continue;
            }
            MapChainLevels(item, owner, name);
            MapChainRecovery(item, owner, name);
        }
    }

    /// `levels:` —— 链的每一步，按声明顺序展开成降级/恢复规则。
    ///
    /// 方向不在这里判：`from < to` 是降级、`from > to` 是恢复，由
    /// `supcfg::Validate` 按 `Level` 的序号决定（本层不认识 Level，也不该认识——
    /// 认识它的唯一后果是"级别顺序"这件事有两份实现）。
    void MapChainLevels(const Node& item, const std::string& owner, const std::string& trigger) {
        const Node* levels = FindMember(item, "levels");
        if (levels == nullptr) {
            Error(item.line, item.column,
                  Quote(owner) + " 缺少必填键 \"levels\"：降级链至少要写一步（- from: ...）");
            return;
        }
        if (levels->kind != NodeKind::kSequence || levels->items.empty()) {
            Error(levels->line, levels->column,
                  Quote(owner) + " 的字段 \"levels\" 期望非空列表（- from: ...），实际是" +
                      DescribeNode(*levels));
            return;
        }
        for (size_t step = 0; step < levels->items.size(); ++step) {
            const Node& entry = levels->items[step];
            const std::string step_owner = owner + ".levels[" + std::to_string(step) + "]";
            DegradationSpec spec;
            if (!MapRuleEntry(entry, step_owner, trigger, entry.line, "confirm_ms", &spec)) {
                continue;
            }
            deployment_->degradations.push_back(std::move(spec));
        }
    }

    /// `recovery:` —— 可选的一条恢复规则。
    ///
    /// `hold_ms` 就是这条恢复规则作为"恢复"的确认窗：`supcfg::Validate` 要求它
    /// `<=` `Supervisor::Options::recovery_hold_ns`（静默期更短就会在申报的窗口
    /// 之前恢复，配置自相矛盾）。`Supervisor` 从不派发恢复动作，所以这条规则的
    /// 真正作用是把 `from` 与动作名交给应用（`supcfg::FindRecoveryRule`）；
    /// 动作名因此也是必填的，而且要和降级动作一样在 `ActionTable` 里注册。
    void MapChainRecovery(const Node& item, const std::string& owner, const std::string& trigger) {
        const Node* recovery = FindMember(item, "recovery");
        if (recovery == nullptr) {
            return;
        }
        // 规则自己的行：`recovery:` 键那一行（不是它的子块）。`supcfg::Validate`
        // 报"重复"时会引用这条规则的行号，指向"这条规则从哪开始写"才有用。
        const int block_line = KeyLine(item, "recovery", recovery->line);
        DegradationSpec spec;
        if (!MapRuleEntry(*recovery, owner + ".recovery", trigger, block_line, "hold_ms", &spec)) {
            return;
        }
        deployment_->degradations.push_back(std::move(spec));
    }

    /// 一条 `levels[i]` 或 `recovery` 条目 -> 一条 `config::DegradationSpec`。
    ///
    /// **行号怎么填**（这就是"YAML 声明要带行号进语义层"的全部答案）：
    ///   * `line` —— 这条规则从哪一行开始写：`levels[i]` 取条目自己的行，
    ///     `recovery` 取 `recovery:` 键所在行。`supcfg::Validate` 的重复错误
    ///     引用它（"与第 N 行的 ... 重复"），所以它必须指向**另一条规则**。
    ///   * `from_line` / `to_line` / `confirm_ms_line` —— 对应键所在行。
    ///   * `action_line` —— 动作名**值**所在行。块列表里每个名字独占一行，行内
    ///     列表里同一行不同列；无论如何都比"键所在行"更精确。
    /// 这 5 个字段没有列号，而 `supcfg::Validate` 报错时列固定为 1；YAML 的列号
    /// 优势用在**本层**的形状错误上（缺键、类型错、动作数不对都指到具体列）。
    bool MapRuleEntry(const Node& entry, const std::string& owner, const std::string& trigger,
                      int block_line, const char* window_key, DegradationSpec* spec) {
        if (entry.kind != NodeKind::kMapping) {
            Error(entry.line, entry.column,
                  Quote(owner) + " 期望映射（from / to / " + window_key + " / actions），实际是" +
                      DescribeNode(entry));
            return false;
        }
        CheckKeys(entry, owner, {"from", "to", window_key, "actions", "action"});
        spec->name = trigger;
        spec->line = block_line;
        bool healthy = true;
        if (!RequireString(entry, owner, "from", &spec->from_line, &spec->from)) {
            healthy = false;
        }
        if (!RequireString(entry, owner, "to", &spec->to_line, &spec->to)) {
            healthy = false;
        }
        uint64_t window = 0;
        if (!RequireUint64(entry, owner, window_key, &spec->confirm_ms_line, &window)) {
            healthy = false;
        }
        spec->confirm_ms = window;
        std::string action;
        if (!ReadSingleAction(entry, owner, &action, &spec->action_line)) {
            healthy = false;
        }
        spec->action = std::move(action);
        return healthy;
    }

    /// 读一条规则的动作名，同时给出它自己的行号。
    ///
    /// 两种等价写法：`actions: [name]`（列表，今天只接受 1 个元素）与
    /// `action: name`（标量，与 config.h 的 DSL 逐字同构）。列表里的每个名字都是
    /// 独立节点（块列表各占一行、行内列表同一行不同列），所以错误能指到**那个
    /// 名字**，而不是"controls 这个键"。
    bool ReadSingleAction(const Node& entry, const std::string& owner, std::string* name,
                          int* line) {
        const Node* actions = FindMember(entry, "actions");
        const Node* action = FindMember(entry, "action");
        if (actions != nullptr && action != nullptr) {
            Error(action->line, action->column,
                  Quote(owner) + " 同时写了 \"action\" 和 \"actions\"：两者等价，只写一个");
            return false;
        }
        if (action != nullptr) {
            *line = action->line;
            return ReadString(*action, owner, "action", name);
        }
        if (actions == nullptr) {
            Error(entry.line, entry.column,
                  Quote(owner) + " 缺少必填键 \"actions\"（形如 actions: [reduce_rate]）");
            return false;
        }
        if (actions->kind != NodeKind::kSequence) {
            Error(actions->line, actions->column,
                  Quote(owner) + " 的字段 \"actions\" 期望列表（[name]），实际是" +
                      DescribeNode(*actions) + "；单个动作也可以写成 action: name");
            return false;
        }
        if (actions->items.empty()) {
            Error(actions->line, actions->column,
                  Quote(owner) + " 的 \"actions\" 是空列表：每条规则必须有 1 个动作名");
            return false;
        }
        if (actions->items.size() > 1) {
            const Node& extra = actions->items[1];
            Error(extra.line, extra.column,
                  Quote(owner) + " 的 \"actions\" 有 " + std::to_string(actions->items.size()) +
                      " 个动作名，但 Supervisor 一次级别迁移只派发 1 个动作（TryDegrade 取"
                      "第一条 to 最大的规则，ActionForLevel 取第一条 to 匹配的规则），而且 "
                      "supcfg::Validate 拒绝同一条 (from, to) 的第二条规则；要同时做两件事，"
                      "请在代码里注册一个组合动作（例如 safe_stop_and_notify 内部先停车再通知），"
                      "这里引用它。见 docs/19-supervisor.md §8.9");
            return false;
        }
        *line = actions->items[0].line;
        return ReadString(actions->items[0], owner, "actions", name);
    }

    /// 映射里某个键所在的行；找不到时返回 fallback。
    static int KeyLine(const Node& mapping, const std::string& key, int fallback) {
        for (size_t index = 0; index < mapping.keys.size(); ++index) {
            if (mapping.keys[index] == key) {
                return mapping.key_lines[index];
            }
        }
        return fallback;
    }

    /// 读一个必填的字符串键：缺失、类型错、空串都报在那个键/值自己的位置上。
    bool RequireString(const Node& mapping, const std::string& owner, const char* key, int* line,
                       std::string* out) {
        const Node* value = FindMember(mapping, key);
        if (value == nullptr) {
            Error(mapping.line, mapping.column, Quote(owner) + " 缺少必填键 " + Quote(key));
            return false;
        }
        *line = value->line;
        return ReadString(*value, owner, key, out);
    }

    /// 读一个必填的非负整数键（`confirm_ms` / `hold_ms`）。
    ///
    /// 本层**不拒绝 0**：0 是"合法整数、语义非法"（等于绕过防抖），拒绝它是
    /// `supcfg::Validate` 的活。这里只保证类型对、不是负数。
    bool RequireUint64(const Node& mapping, const std::string& owner, const char* key, int* line,
                       uint64_t* out) {
        const Node* value = FindMember(mapping, key);
        if (value == nullptr) {
            Error(mapping.line, mapping.column, Quote(owner) + " 缺少必填键 " + Quote(key));
            return false;
        }
        *line = value->line;
        return ReadUint64(*value, owner, key, out);
    }

    bool ReadCores(const Node& value, const std::string& owner, std::vector<int>* out) {
        if (value.kind != NodeKind::kSequence) {
            Error(value.line, value.column,
                  Quote(owner) + " 的字段 \"cores\" 期望整数列表（[0, 1]），实际是" +
                      DescribeNode(value));
            return false;
        }
        bool healthy = true;
        for (size_t index = 0; index < value.items.size(); ++index) {
            const Node& item = value.items[index];
            if (item.kind != NodeKind::kInt) {
                Error(item.line, item.column,
                      Quote(owner) + " 的 cores 第 " + std::to_string(index + 1) +
                          " 项期望整数，实际是" + DescribeNode(item));
                healthy = false;
                continue;
            }
            if (item.integer < 0 || item.integer > 4096) {
                Error(item.line, item.column,
                      Quote(owner) + " 的核号 " + item.text + " 超出范围 [0, 4096]");
                healthy = false;
                continue;
            }
            out->push_back(static_cast<int>(item.integer));
        }
        return healthy;
    }

    void CheckKeys(const Node& mapping, const std::string& owner,
                   std::initializer_list<const char*> allowed) {
        for (size_t index = 0; index < mapping.keys.size(); ++index) {
            const std::string& key = mapping.keys[index];
            bool known = false;
            for (const char* candidate : allowed) {
                if (key == candidate) {
                    known = true;
                    break;
                }
            }
            if (known) {
                continue;
            }
            std::string list;
            for (const char* candidate : allowed) {
                if (!list.empty()) {
                    list += "、";
                }
                list += candidate;
            }
            Error(mapping.key_lines[index], mapping.key_columns[index],
                  Quote(owner) + " 里未知的键 " + Quote(key) + "；支持的键：" + list);
        }
    }

    static bool IsDesignOnlyKey(const std::string& key) {
        // `degradations` 曾经也在这里：它现在是真字段（§5.6），不再报"设计稿字段"。
        return key == "deployment" || key == "memory";
    }

    static std::string FieldLabel(const std::string& owner, const char* field) {
        if (owner.empty()) {
            return std::string("字段 \"") + field + "\"";
        }
        return Quote(owner) + " 的字段 \"" + field + "\"";
    }

    bool ReadString(const Node& value, const std::string& owner, const char* field,
                    std::string* out) {
        if (value.kind != NodeKind::kString) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望字符串，实际是" + DescribeNode(value));
            return false;
        }
        if (value.text.empty()) {
            Error(value.line, value.column, FieldLabel(owner, field) + " 不能是空字符串");
            return false;
        }
        *out = value.text;
        return true;
    }

    bool ReadBool(const Node& value, const std::string& owner, const char* field, bool* out) {
        if (value.kind != NodeKind::kBool) {
            Error(
                value.line, value.column,
                FieldLabel(owner, field) + " 期望布尔值 true/false，实际是" + DescribeNode(value));
            return false;
        }
        *out = value.boolean;
        return true;
    }

    bool ReadInt(const Node& value, const std::string& owner, const char* field, long long* out) {
        if (value.kind != NodeKind::kInt) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望整数，实际是" + DescribeNode(value));
            return false;
        }
        *out = value.integer;
        return true;
    }

    /// 32 位有符号整数（priority / nice）。先按 int64 读，再判是否装得进 int：
    /// 直接 static_cast 会让 `priority: 4294967296` 悄悄变成 0。
    bool ReadCInt(const Node& value, const std::string& owner, const char* field, int* out) {
        long long parsed = 0;
        if (!ReadInt(value, owner, field, &parsed)) {
            return false;
        }
        if (parsed < static_cast<long long>(std::numeric_limits<int>::min()) ||
            parsed > static_cast<long long>(std::numeric_limits<int>::max())) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 超出 32 位整数范围：" + value.text);
            return false;
        }
        *out = static_cast<int>(parsed);
        return true;
    }

    bool ReadNumber(const Node& value, const std::string& owner, const char* field, double* out) {
        if (value.kind == NodeKind::kInt) {
            *out = static_cast<double>(value.integer);
            return true;
        }
        if (value.kind == NodeKind::kFloat) {
            *out = value.number;
            return true;
        }
        Error(value.line, value.column,
              FieldLabel(owner, field) + " 期望数字（整数或浮点），实际是" + DescribeNode(value));
        return false;
    }

    bool ReadSize(const Node& value, const std::string& owner, const char* field, size_t* out) {
        if (value.kind != NodeKind::kInt) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望非负整数，实际是" + DescribeNode(value));
            return false;
        }
        if (value.integer < 0) {
            Error(value.line, value.column, FieldLabel(owner, field) + " 不能为负：" + value.text);
            return false;
        }
        const unsigned long long magnitude = static_cast<unsigned long long>(value.integer);
        const unsigned long long limit =
            static_cast<unsigned long long>(std::numeric_limits<size_t>::max());
        if (magnitude > limit) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 超出 size_t 上限 " + std::to_string(limit));
            return false;
        }
        *out = static_cast<size_t>(magnitude);
        return true;
    }

    /// 非负 64 位整数。与 ReadSize 分开是因为 `timeout_ns` 的类型是 `uint64_t`：
    /// 在 32 位目标上 `size_t` 装不下 5 s 的纳秒数，拿 size_t 中转会静默截断。
    bool ReadUint64(const Node& value, const std::string& owner, const char* field, uint64_t* out) {
        if (value.kind != NodeKind::kInt) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望非负整数，实际是" + DescribeNode(value));
            return false;
        }
        if (value.integer < 0) {
            Error(value.line, value.column, FieldLabel(owner, field) + " 不能为负：" + value.text);
            return false;
        }
        *out = static_cast<uint64_t>(value.integer);
        return true;
    }

    bool ReadDelivery(const Node& value, const std::string& owner, const char* field,
                      deploy::Delivery* out) {
        if (value.kind != NodeKind::kString) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望字符串 \"latest\" 或 \"queue\"，实际是" +
                      DescribeNode(value));
            return false;
        }
        if (value.text == "latest") {
            *out = deploy::Delivery::kLatest;
            return true;
        }
        if (value.text == "queue") {
            *out = deploy::Delivery::kQueue;
            return true;
        }
        if (value.text == "drop_oldest") {
            *out = deploy::Delivery::kDropOldest;
            return true;
        }
        Error(value.line, value.column,
              FieldLabel(owner, field) + " 只能是 \"latest\"、\"queue\" 或 \"drop_oldest\"，实际是 " +
                  Quote(value.text));
        return false;
    }

    /// 帧认证模式：`none` / `mac32` / `mac64`。
    ///
    /// 唯一映射入口是 `deploy::ParseAuthMode`（与 `config.h`、`Validate` 共用），本层
    /// 只负责"读出来 + 报错带行列号"。取值**区分大小写**：`MAC64`、`Mac64` 都拒绝——
    /// 这与 `delivery` / `policy` / `type` 的既有约定一致（全小写精确匹配），
    /// 而且同一个词在 C++ 部署图里只能是小写，两套格式不该有两种拼法。
    bool ReadAuthMode(const Node& value, const std::string& owner, const char* field,
                      deploy::AuthMode* out) {
        if (value.kind != NodeKind::kString) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) +
                      " 期望字符串 \"none\"、\"mac32\" 或 \"mac64\"，实际是" + DescribeNode(value));
            return false;
        }
        if (deploy::ParseAuthMode(value.text, out)) {
            return true;
        }
        Error(value.line, value.column,
              FieldLabel(owner, field) + " 只能是 \"none\"、\"mac32\" 或 \"mac64\"，实际是 " +
                  Quote(value.text) + "；取值区分大小写，只能写成小写");
        return false;
    }

    /// 槽位完整性校验开关：`off` / `on`。
    ///
    /// 和认证一样，映射交给 `deploy::ParseIntegrity`（唯一入口，大小写精确）。
    /// 刻意**不接受** `true` / `false`：本层的布尔字面量是给 `many` / `let` 用的，
    /// 而这里的两个取值是部署决策（付不付每槽 4 B CRC 与每帧两次 CRC），
    /// 写成 `on`/`off` 才与诊断、文档、`IntegrityName` 逐字一致。写错了会报错并
    /// 指出该写什么，而不是猜一个。
    bool ReadIntegrity(const Node& value, const std::string& owner, const char* field,
                       deploy::Integrity* out) {
        if (value.kind != NodeKind::kString) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望字符串 \"off\" 或 \"on\"，实际是" +
                      DescribeNode(value) + "；请写成 integrity: on / integrity: off");
            return false;
        }
        if (deploy::ParseIntegrity(value.text, out)) {
            return true;
        }
        Error(value.line, value.column,
              FieldLabel(owner, field) + " 只能是 \"off\" 或 \"on\"，实际是 " + Quote(value.text) +
                  "；取值区分大小写，只能写成小写（true/false 也不接受）");
        return false;
    }

    bool ReadStringList(const Node& value, const std::string& owner, const char* field,
                        std::vector<std::string>* out) {
        if (value.kind != NodeKind::kSequence) {
            Error(value.line, value.column,
                  FieldLabel(owner, field) + " 期望字符串列表（[a, b] 或 - a），实际是" +
                      DescribeNode(value));
            return false;
        }
        bool healthy = true;
        for (size_t index = 0; index < value.items.size(); ++index) {
            const Node& item = value.items[index];
            if (item.kind != NodeKind::kString) {
                Error(item.line, item.column,
                      FieldLabel(owner, field) + " 的第 " + std::to_string(index + 1) +
                          " 项期望字符串，实际是" + DescribeNode(item));
                healthy = false;
                continue;
            }
            if (item.text.empty()) {
                Error(item.line, item.column,
                      FieldLabel(owner, field) + " 的第 " + std::to_string(index + 1) +
                          " 项不能是空字符串");
                healthy = false;
                continue;
            }
            out->push_back(item.text);
        }
        return healthy;
    }

    void Error(int line, int column, std::string message) {
        if (errors_->size() >= kMaxErrors) {
            return;
        }
        ParseError error;
        error.line = line < 1 ? 1 : line;
        error.column = column < 1 ? 1 : column;
        error.message = std::move(message);
        errors_->push_back(std::move(error));
    }

    Deployment* deployment_ = nullptr;
    std::vector<ParseError>* errors_ = nullptr;
    /// 组件 → 首次声明执行器的行号，用于发现"两种写法同时写到同一个组件"。
    std::map<std::string, int> component_executor_lines_;
};

}  // namespace detail

/// 从字符串解析 YAML 子集，只做语法与缩进校验，不做字段语义校验。
/// 任何输入都不会抛异常或 abort；出错时返回 ok=false 并尽量一次报全。
inline ParseResult Parse(const std::string& text) {
    detail::Parser parser;
    return parser.Run(text);
}

/// 解析 YAML 子集并映射成 Deployment。语法错误与字段错误共用同一个错误列表，
/// 每条都带行列号；失败时 deployment 为空，不返回半成品。
inline DeploymentResult ParseDeployment(const std::string& text) {
    DeploymentResult result;
    ParseResult parsed = Parse(text);
    if (!parsed.ok) {
        result.errors = std::move(parsed.errors);
        return result;
    }
    detail::Mapper mapper(&result.errors);
    result.ok = mapper.Map(parsed.document.root, &result.deployment);
    if (!result.ok) {
        result.deployment = Deployment{};
    }
    return result;
}

/// 部署配置的便捷入口：解析 + 映射，成功时把 GraphSpec 写进 *graph。
///
/// 成功返回 true，`*graph` 可以直接交给 `deploy::Validate()`；失败返回 false，
/// `*errors` 至少一条（每条都带行列号），`*graph` 不被修改。
inline bool ParseDeploymentYaml(const std::string& text, deploy::GraphSpec* graph,
                                std::vector<ParseError>* errors) {
    std::vector<ParseError> local;
    std::vector<ParseError>* sink = errors != nullptr ? errors : &local;
    sink->clear();
    if (graph == nullptr) {
        sink->push_back(ParseError{1, 1, "输出参数 graph 是空指针"});
        return false;
    }
    DeploymentResult result = ParseDeployment(text);
    if (!result.ok) {
        *sink = std::move(result.errors);
        return false;
    }
    *graph = std::move(result.deployment.graph);
    return true;
}

}  // namespace keel::yaml
