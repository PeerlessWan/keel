// Keel 部署配置的解析与序列化（header-only）。
//
// 目标：把一份人写的文本部署配置变成 `keel::deploy::GraphSpec`，再交给
// `deploy::Validate()` 做加载期校验。本文件只依赖标准库与 deployment.h，
// 不依赖 PAL / 数据面，装配器、`keel analyze` 与 CI 共用同一套解析语义。
//
// 语法（行式，键值必须独占一行；缩进不参与语义，建议 4 空格）：
//
//     # 以 # 开始的是注释（引号外任意位置）
//
//     channel points {              # 块头：channel <名字> {
//         payload_bytes: 262144     # 必填：单条消息最大字节数（十进制非负整数）
//         history: 4                # 可选：历史深度，默认 1
//         delivery: queue           # 必填：latest | queue
//         subscribers: 2            # 可选：订阅者数，默认 1
//         many: false               # 保留键：只能写 false（多发布者未实现，true 见
//                                   #   deploy::Validate 的 E_MANY_UNSUPPORTED）
//         auth: mac64               # 可选：帧认证 none | mac32 | mac64，默认 none
//         integrity: on             # 可选：槽位 CRC-32C 校验 off | on，默认 off
//     }
//
//     component detector {          # 块头：component <名字> {
//         process: perception       # 必填：所在进程
//         inputs: [points]          # 可选：输入通道列表，缺省为空
//         outputs: [objects]        # 可选：输出通道列表，缺省为空
//         period_ms: 20             # 必填：执行周期（毫秒）
//         wcet_us: 5000             # 必填：最坏执行时间（微秒）
//         let: true                 # 可选：是否 LET 组件，默认 false
//         jitter_bound_ms: 2.5      # 可选：LET 输入抖动上界，默认 0
//         latency_ms: 10            # 可选：LET 逻辑延迟，默认 0 表示等于 period_ms
//         input_delivery: points queue   # 可选、可重复：订阅方对某通道的语义要求
//     }
//
//     deploy {                      # 全文件最多一个 deploy 块
//         cpu_threshold: 0.9        # 可选：单核利用率阈值，默认 0.9
//         process perception {      # 进程声明（可重复，名字不可重复）
//             memory_pool_bytes: 268435456   # 必填：该进程的内存池字节数
//         }
//     }
//
//     degradation perception.fatal {  # 块头：degradation <触发源名> {
//         from: normal                # 必填：级别名 normal | degraded | safe_stop | emergency
//         to: safe_stop               # 必填：级别名
//         confirm_ms: 200             # 必填：确认窗口（毫秒，十进制非负整数）
//         action: limit_speed         # 必填：动作名（应用在 Build 期注册）
//     }
//
// 设计约定：
//
// 1. **未知键报错，不静默忽略**。拼错 `payload_bytes` 会同时报“未知键”与
//    “缺少必填键”，配置系统最经典的事故源在这里被堵死。
// 2. **重复定义报错**：同名 channel / component / process、块内重复的键、
//    input_delivery 重复指定通道、列表里重复的元素，全部拒绝。
// 3. **数值不截断**：整数走 from_chars，超过 size_t 报错；浮点超过 double
//    范围也报错。浮点接受 `nan` / `inf` / `-inf`，保证 Serialize/Parse 对
//    “任意可表示 GraphSpec”都能往返（语义合法性由 deploy::Validate 判定，
//    解析器不重复实现一套会漂移的范围校验）。
// 4. **不抛异常、不 abort**：任何输入（空文件、乱码、超长行、未闭合花括号、
//    非法 UTF-8、嵌入 NUL）都返回 ok=false 并给出行列号。单行上限
//    kMaxLineBytes、单文件上限 kMaxFileBytes、单次最多收集 kMaxErrors 条错误。
// 5. **一次尽量报全**：块内错误逐行恢复；未知/畸形块整体跳过直到配对的 `}`；
//    未闭合的块在文件末尾逐层报告。失败的块不会写进 graph，graph 里只有
//    完好的块，避免调用方拿到半成品。
// 6. **往返一致**：Serialize 显式输出每个字段（含默认值），浮点用
//    to_chars 的最短往返表示，因此只要至少声明一个 channel/component、
//    名字非空、必填字段齐备，Parse(Serialize(g)) 与 g 逐字段相等（NaN 因
//    IEEE 语义不等于自身，是唯一无法用 == 断言的例外）。
// 7. **策略与图分开校验**：`degradation` 块只保证语法与“键齐备、值的形式对”，
//    级别名是否合法、动作是否已注册、（from, to）是否重复这些**需要应用信息**
//    （动作表、Supervisor 的运行参数）的语义校验放在 supervisor_config.h 的
//    Build 期——与“解析器不重复实现一套会漂移的范围校验、语义交给
//    deploy::Validate”是同一条约定。因此降级声明放在 ParseResult::degradations
//    而不是 GraphSpec 里：GraphSpec 是图，降级规则是策略。
//
// 关于通道的 `auth` / `integrity`（2026-12-16 接入本格式）：取值与语义**逐字对齐**
// YAML 的同名键，字符串 → 枚举的映射都走 deployment.h 的 `ParseAuthMode` /
// `ParseIntegrity`（唯一入口，大小写精确）。两条约定：
//
//   - **写错就报错，不降级**：`auth: mac65` 不会悄悄变成 `none`，`integrity: true`
//     也不会被当成 `on`（`on`/`off` 才是 `IntegrityName` 与诊断里的词，一个概念
//     只留一种拼法）。理由与“未知键报错”同源：一个“以为开了认证”的部署图比一张
//     拒绝加载的图危险得多。
//   - **密钥永不进本文件**：这里只声明模式。声明了 mac32/mac64 却没在装配层注入
//     密钥时，`Context::Build` 直接失败（`E_CONTEXT_AUTH_KEY_MISSING`），不会静默
//     降级成 none（见 docs/46 §2、context.h §2）。
//
// 两者都**参与段布局**：auth 的开销在槽位内（e2e 头 12 B + tag），integrity 的在
// 段尾（`AlignUp(depth × 4, 64)` B 的 CRC 数组），所以内存池核算（E_POOL_TOO_SMALL）
// 与建段走同一个口径。默认值（none / off）下布局与加这两个键之前逐字节一致。
//
// 关于 `cores` / `executors`：`GraphSpec` 现在**有**执行器字段
// （`executors` / `component_executor`，见 docs/35-deploy-cores.md），但本行式
// 格式还没有接入它们（接入的是 YAML 那条路径，见 yaml.h）。所以这里仍然不支持
// `cores` / `executors`：写了会报未知键，而不是静默丢弃。静默丢弃一项真实的部署
// 约束比报错危险得多；"结构有了但本格式没接"同样要说清楚，否则读注释的人会以为
// YAML 支持就等于本格式支持。
//
// 本体量与列号均从 1 起算；列号按字节计（UTF-8 中文占多字节），足以让编辑器
// 跳到正确位置。

#pragma once

#include "keel/deployment.h"

#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <initializer_list>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

namespace keel::config {

/// 一条解析错误。line / column 从 1 起算，column 按字节计。
struct ParseError {
    int line = 0;
    int column = 0;
    std::string message;
};

/// 一条 `degradation <触发源名> { ... }` 块的**原始**声明。
///
/// 值全部保持文本/整数形式：from / to 是级别名，action 是动作名，confirm_ms 是毫秒。
/// 语义校验（级别名合法、动作已在 Build 期注册、同一条 (from, to) 不重复、
/// confirm_ms > 0、恢复期与 Supervisor 的 recovery_hold_ns 是否自相矛盾）不在这里做，
/// 见文件头设计约定第 7 条；校验与构建在 supervisor_config.h。
///
/// 每个键单独记行号：一个块有 4 个值，语义错误只报“第 12 行错了”等于没说。
struct DegradationSpec {
    std::string name;         // 块名 = 触发源名，如 "perception.fatal"
    std::string from;         // 级别名
    std::string to;           // 级别名
    std::string action;       // 动作名（应用在 Build 期注册）
    uint64_t confirm_ms = 0;  // 确认窗口（毫秒）
    int line = 0;             // 块头所在行
    int from_line = 0;        // 下面四个是各键所在行
    int to_line = 0;
    int confirm_ms_line = 0;
    int action_line = 0;
};

/// Parse / ParseFile 的返回值。
///
/// ok == false 时 errors 至少一条；graph 只包含**完全没有错误**的完整块，
/// 失败块不会写入，调用方不应把 graph 当成半成品继续使用。
struct ParseResult {
    bool ok = false;
    deploy::GraphSpec graph;
    /// `degradation` 块的原始声明（按出现顺序）。与 graph 一样：只有完好无损的块
    /// 才会出现在这里；语义校验见 supervisor_config.h。
    std::vector<DegradationSpec> degradations;
    std::vector<ParseError> errors;
};

namespace detail {

/// 单行字节上限；超过即报错并跳过该行（防御超长行导致的病态耗时）。
inline constexpr size_t kMaxLineBytes = 65536;

/// 单文件字节上限；ParseFile 对更大的文件直接拒绝。
inline constexpr size_t kMaxFileBytes = 16u * 1024u * 1024u;

/// 单次解析最多收集的错误条数；超出后继续解析但不再追加，避免错误风暴。
inline constexpr size_t kMaxErrors = 100;

/// 块嵌套深度上限。语法上最多 deploy -> process 两层，这里留足余量。
inline constexpr size_t kMaxBlockDepth = 8;

/// 错误信息里的用户输入预览：避免把 64 KiB 的超长 token 塞进 message。
inline std::string Preview(const std::string& text, size_t limit = 48) {
    if (text.size() <= limit) {
        return text;
    }
    return text.substr(0, limit) + "...";
}

enum class TokenKind {
    kBare,    // 裸词：键名、数字、true/false、latest/queue、裸名字
    kString,  // 双引号字符串，允许空格、#、:、[]{} 等
    kLBrace,
    kRBrace,
    kLBracket,
    kRBracket,
    kComma,
    kColon,
};

struct Token {
    TokenKind kind = TokenKind::kBare;
    std::string text;
    int column = 1;
};

/// 一个正在解析的块（含 deploy 内嵌套的 process 与“跳过”占位块）。
struct OpenBlock {
    enum class Kind {
        kChannel,
        kComponent,
        kDeploy,
        kProcess,
        kDegradation,
        kDiscard,  // 未知/畸形块：只数花括号，直到配对 } 为止
    };

    Kind kind = Kind::kDiscard;
    std::string name;
    int line = 1;           // 块头所在行
    int column = 1;         // 块关键字所在列
    int brace_column = 1;   // 块头 { 所在列
    int depth = 1;          // 仅 kDiscard 使用：当前花括号深度
    size_t error_mark = 0;  // 块头出现前的错误数；用于判断该块是否干净
    bool duplicate = false;

    std::set<std::string> keys;
    std::map<std::string, int> key_lines;

    deploy::ChannelSpec channel;
    deploy::ComponentSpec component;
    DegradationSpec degradation;
    size_t pool_bytes = 0;
};

class Parser {
public:
    void Run(const std::string& text) {
        size_t position = 0;
        // 跳过 UTF-8 BOM，避免带 BOM 的文件第一行整体错位。
        if (text.size() >= 3 && static_cast<unsigned char>(text[0]) == 0xEF &&
            static_cast<unsigned char>(text[1]) == 0xBB &&
            static_cast<unsigned char>(text[2]) == 0xBF) {
            position = 3;
        }
        while (position < text.size()) {
            size_t end = position;
            while (end < text.size() && text[end] != '\n' && text[end] != '\r') {
                ++end;
            }
            ++line_count_;
            HandleLine(text.substr(position, end - position), line_count_);
            if (end >= text.size()) {
                break;
            }
            if (text[end] == '\r' && end + 1 < text.size() && text[end + 1] == '\n') {
                position = end + 2;
            } else {
                position = end + 1;
            }
        }
        Finish();
    }

    ParseResult Take() { return std::move(result_); }

private:
    void HandleLine(const std::string& line, int line_number) {
        if (line.size() > kMaxLineBytes) {
            AddError(line_number, static_cast<int>(kMaxLineBytes) + 1,
                     "第 " + std::to_string(line_number) + " 行有 " + std::to_string(line.size()) +
                         " 字节，超过单行上限 " + std::to_string(kMaxLineBytes) +
                         " 字节；该行已忽略");
            return;
        }
        std::vector<Token> tokens;
        if (!TokenizeLine(line, line_number, tokens)) {
            return;  // 词法已出错：整行丢弃，错误已记录
        }
        if (tokens.empty()) {
            return;
        }
        DispatchLine(tokens, line_number);
    }

    /// 行内词法分析。返回 false 表示该行有词法错误，调用方应整行丢弃。
    bool TokenizeLine(const std::string& line, int line_number, std::vector<Token>& tokens) {
        bool healthy = true;
        size_t index = 0;
        while (index < line.size()) {
            const unsigned char byte = static_cast<unsigned char>(line[index]);
            if (byte == ' ' || byte == '\t') {
                ++index;
                continue;
            }
            if (byte == '#') {
                break;  // 引号外任意位置的 # 都开始注释
            }
            const int column = static_cast<int>(index) + 1;
            if (byte == '"') {
                Token token;
                token.kind = TokenKind::kString;
                token.column = column;
                ++index;
                bool closed = false;
                while (index < line.size()) {
                    const char current = line[index];
                    if (current == '"') {
                        ++index;
                        closed = true;
                        break;
                    }
                    if (current == '\\') {
                        const int escape_column = static_cast<int>(index) + 1;
                        ++index;
                        if (index >= line.size()) {
                            AddError(line_number, escape_column, "字符串末尾的反斜杠缺少转义字符");
                            healthy = false;
                            break;
                        }
                        const char escaped = line[index];
                        ++index;
                        if (!AppendEscape(escaped, line, index, token.text)) {
                            AddError(line_number, escape_column,
                                     std::string("字符串里有未知转义 \\") + escaped +
                                         "；支持 \\\\、\\\"、\\n、\\t、\\r、\\xNN");
                            healthy = false;
                        }
                        continue;
                    }
                    // 引号内允许 UTF-8 原始字节，但控制字符必须写成转义，
                    // 否则一份“看起来像文本”的配置可能把 NUL 带进名字里。
                    const unsigned char current_byte = static_cast<unsigned char>(current);
                    if (current_byte < 0x20 || current_byte == 0x7F) {
                        AddError(line_number, static_cast<int>(index) + 1,
                                 "字符串里有未转义的控制字符（字节 0x" + HexByte(current_byte) +
                                     "）；请写成 \\n、\\t 或 \\xNN");
                        healthy = false;
                    }
                    token.text.push_back(current);
                    ++index;
                }
                if (!closed) {
                    AddError(line_number, column, "字符串没有闭合（缺少收尾的双引号）");
                    healthy = false;
                }
                tokens.push_back(std::move(token));
                continue;
            }
            if (IsDelimiter(byte)) {
                Token token;
                token.column = column;
                switch (byte) {
                    case '{':
                        token.kind = TokenKind::kLBrace;
                        token.text = "{";
                        break;
                    case '}':
                        token.kind = TokenKind::kRBrace;
                        token.text = "}";
                        break;
                    case '[':
                        token.kind = TokenKind::kLBracket;
                        token.text = "[";
                        break;
                    case ']':
                        token.kind = TokenKind::kRBracket;
                        token.text = "]";
                        break;
                    case ',':
                        token.kind = TokenKind::kComma;
                        token.text = ",";
                        break;
                    case ':':
                        token.kind = TokenKind::kColon;
                        token.text = ":";
                        break;
                    default:
                        healthy = false;  // IsDelimiter 与 switch 必须同步
                        break;
                }
                tokens.push_back(std::move(token));
                ++index;
                continue;
            }
            // 裸词：直到空白或结构字符为止。
            const size_t start = index;
            while (index < line.size()) {
                const unsigned char current = static_cast<unsigned char>(line[index]);
                if (current == ' ' || current == '\t' || IsDelimiter(current)) {
                    break;
                }
                if (current < 0x20 || current == 0x7F) {
                    AddError(
                        line_number, static_cast<int>(index) + 1,
                        "出现非法控制字符（字节 0x" + HexByte(current) + "）；配置只允许可见文本");
                    healthy = false;
                    ++index;
                    continue;
                }
                ++index;
            }
            if (index > start) {
                Token token;
                token.kind = TokenKind::kBare;
                token.text = line.substr(start, index - start);
                token.column = column;
                tokens.push_back(std::move(token));
            }
        }
        return healthy;
    }

    bool AppendEscape(char escaped, const std::string& line, size_t& index, std::string& out) {
        switch (escaped) {
            case '\\':
                out.push_back('\\');
                return true;
            case '"':
                out.push_back('"');
                return true;
            case 'n':
                out.push_back('\n');
                return true;
            case 't':
                out.push_back('\t');
                return true;
            case 'r':
                out.push_back('\r');
                return true;
            case 'x': {
                if (index + 2 > line.size()) {
                    return false;
                }
                const int high = HexValue(line[index]);
                const int low = HexValue(line[index + 1]);
                if (high < 0 || low < 0) {
                    return false;
                }
                out.push_back(static_cast<char>((high << 4) | low));
                index += 2;
                return true;
            }
            default:
                return false;
        }
    }

    static bool IsDelimiter(unsigned char byte) {
        switch (byte) {
            case ' ':
            case '\t':
            case '{':
            case '}':
            case '[':
            case ']':
            case ',':
            case ':':
            case '"':
            case '#':
                return true;
            default:
                return false;
        }
    }

    static int HexValue(char value) {
        if (value >= '0' && value <= '9') {
            return value - '0';
        }
        if (value >= 'a' && value <= 'f') {
            return value - 'a' + 10;
        }
        if (value >= 'A' && value <= 'F') {
            return value - 'A' + 10;
        }
        return -1;
    }

    static std::string HexByte(unsigned char value) {
        const char* digits = "0123456789ABCDEF";
        std::string text;
        text.push_back(digits[(value >> 4) & 0x0F]);
        text.push_back(digits[value & 0x0F]);
        return text;
    }

    // ---- 调度：顶层 / 块内 / 跳过模式 --------------------------------------

    void DispatchLine(const std::vector<Token>& tokens, int line_number) {
        if (!blocks_.empty()) {
            OpenBlock& top = blocks_.back();
            if (top.kind == OpenBlock::Kind::kDiscard) {
                SkipDiscard(tokens);
                return;
            }
            if (tokens[0].kind == TokenKind::kRBrace) {
                if (tokens.size() > 1) {
                    AddError(line_number, tokens[1].column, "} 之后不能再有其他内容");
                }
                CloseBlock();
                return;
            }
            if (top.kind == OpenBlock::Kind::kDeploy) {
                ParseDeployBody(tokens, line_number);
                return;
            }
            if (tokens[0].kind == TokenKind::kBare && IsBlockKeyword(tokens[0].text) &&
                (tokens.size() < 2 || tokens[1].kind != TokenKind::kColon)) {
                AddError(line_number, tokens[0].column,
                         "块 \"" + tokens[0].text + "\" 不能嵌套在 " + BlockKindName(top.kind) +
                             " 块里");
                MaybePushDiscard(tokens, line_number);
                return;
            }
            ParseKeyLine(tokens, line_number, top.kind);
            return;
        }
        ParseTopLevel(tokens, line_number);
    }

    void SkipDiscard(const std::vector<Token>& tokens) {
        for (const Token& token : tokens) {
            if (token.kind == TokenKind::kLBrace) {
                ++blocks_.back().depth;
            } else if (token.kind == TokenKind::kRBrace) {
                --blocks_.back().depth;
                if (blocks_.back().depth <= 0) {
                    blocks_.pop_back();
                    return;
                }
            }
        }
    }

    /// 行尾是 `{` 的错误语句大概率是一个畸形块头：跳过它的整个块体，
    /// 避免块内每一行都再报一次错（错误级联）。
    void MaybePushDiscard(const std::vector<Token>& tokens, int line_number) {
        if (tokens.empty() || tokens.back().kind != TokenKind::kLBrace) {
            return;
        }
        for (const Token& token : tokens) {
            if (token.kind == TokenKind::kColon) {
                return;  // 形如 "key: {" 的值错误，不是块头
            }
        }
        if (blocks_.size() >= kMaxBlockDepth) {
            return;
        }
        OpenBlock block;
        block.kind = OpenBlock::Kind::kDiscard;
        block.line = line_number;
        block.column = tokens.back().column;
        block.brace_column = tokens.back().column;
        block.depth = 1;
        blocks_.push_back(std::move(block));
    }

    void ParseTopLevel(const std::vector<Token>& tokens, int line_number) {
        const Token& first = tokens[0];
        if (first.kind == TokenKind::kRBrace) {
            AddError(line_number, first.column, "多余的 }：没有与之配对的块");
            return;
        }
        if (first.kind != TokenKind::kBare) {
            AddError(line_number, first.column, "顶层语句必须以 channel、component 或 deploy 开头");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (first.text == "deploy") {
            ParseDeployHeader(tokens, line_number);
            return;
        }
        if (first.text == "channel" || first.text == "component") {
            ParseObjectHeader(tokens, line_number, first.text == "channel");
            return;
        }
        if (first.text == "degradation") {
            ParseDegradationHeader(tokens, line_number);
            return;
        }
        AddError(
            line_number, first.column,
            "未知块类型 \"" + Preview(first.text) +
                "\"；顶层只支持 channel、component、degradation、deploy");
        MaybePushDiscard(tokens, line_number);
    }

    // ---- 块头 --------------------------------------------------------------

    void ParseObjectHeader(const std::vector<Token>& tokens, int line_number, bool is_channel) {
        const std::string keyword = is_channel ? "channel" : "component";
        if (tokens.size() < 3 || tokens[2].kind != TokenKind::kLBrace) {
            AddError(line_number, tokens[0].column,
                     "块头应写成 `" + keyword + " <名字> {`，且 { 必须写在同一行");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        const Token& name_token = tokens[1];
        if (name_token.kind != TokenKind::kBare && name_token.kind != TokenKind::kString) {
            AddError(line_number, name_token.column, "块名必须是裸词或双引号字符串");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (name_token.text.empty()) {
            AddError(line_number, name_token.column, keyword + " 的名字不能为空");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (tokens.size() > 3) {
            AddError(line_number, tokens[3].column,
                     "块头 { 之后不能再有其他内容（每个键独占一行）");
        }
        if (blocks_.size() >= kMaxBlockDepth) {
            AddError(line_number, tokens[0].column, "块嵌套层数超过上限");
            MaybePushDiscard(tokens, line_number);
            return;
        }

        OpenBlock block;
        block.kind = is_channel ? OpenBlock::Kind::kChannel : OpenBlock::Kind::kComponent;
        block.name = name_token.text;
        block.line = line_number;
        block.column = tokens[0].column;
        block.brace_column = tokens[2].column;
        block.error_mark = result_.errors.size();
        if (is_channel) {
            block.channel.name = block.name;
        } else {
            block.component.name = block.name;
        }

        std::map<std::string, int>& declared = is_channel ? channel_lines_ : component_lines_;
        const auto inserted = declared.emplace(block.name, line_number);
        if (!inserted.second) {
            block.duplicate = true;
            AddError(line_number, name_token.column,
                     "重复的 " + keyword + " 名字 \"" + Preview(block.name) + "\"：第 " +
                         std::to_string(inserted.first->second) + " 行已经声明过");
        }
        blocks_.push_back(std::move(block));
    }

    void ParseDeployHeader(const std::vector<Token>& tokens, int line_number) {
        if (tokens.size() < 2 || tokens[1].kind != TokenKind::kLBrace) {
            AddError(line_number, tokens[0].column,
                     "deploy 块头应写成 `deploy {`（deploy 不带名字）");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (tokens.size() > 2) {
            AddError(line_number, tokens[2].column,
                     "块头 { 之后不能再有其他内容（每个键独占一行）");
        }
        if (deploy_seen_) {
            AddError(line_number, tokens[0].column,
                     "deploy 块只能出现一次：第 " + std::to_string(deploy_line_) + " 行已经声明过");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        deploy_seen_ = true;
        deploy_line_ = line_number;

        OpenBlock block;
        block.kind = OpenBlock::Kind::kDeploy;
        block.line = line_number;
        block.column = tokens[0].column;
        block.brace_column = tokens[1].column;
        block.error_mark = result_.errors.size();
        blocks_.push_back(std::move(block));
    }

    void ParseProcessHeader(const std::vector<Token>& tokens, int line_number) {
        if (tokens.size() < 3 || tokens[2].kind != TokenKind::kLBrace) {
            AddError(line_number, tokens[0].column,
                     "process 块头应写成 `process <进程名> {`，且 { 必须写在同一行");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        const Token& name_token = tokens[1];
        if (name_token.kind != TokenKind::kBare && name_token.kind != TokenKind::kString) {
            AddError(line_number, name_token.column, "进程名必须是裸词或双引号字符串");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (name_token.text.empty()) {
            AddError(line_number, name_token.column, "process 的名字不能为空");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (tokens.size() > 3) {
            AddError(line_number, tokens[3].column,
                     "块头 { 之后不能再有其他内容（每个键独占一行）");
        }
        if (blocks_.size() >= kMaxBlockDepth) {
            AddError(line_number, tokens[0].column, "块嵌套层数超过上限");
            MaybePushDiscard(tokens, line_number);
            return;
        }

        OpenBlock block;
        block.kind = OpenBlock::Kind::kProcess;
        block.name = name_token.text;
        block.line = line_number;
        block.column = tokens[0].column;
        block.brace_column = tokens[2].column;
        block.error_mark = result_.errors.size();
        const auto inserted = process_lines_.emplace(block.name, line_number);
        if (!inserted.second) {
            block.duplicate = true;
            AddError(line_number, name_token.column,
                     "重复的 process 名字 \"" + Preview(block.name) + "\"：第 " +
                         std::to_string(inserted.first->second) + " 行已经声明过");
        }
        blocks_.push_back(std::move(block));
    }

    /// `degradation <触发源名> {`。
    ///
    /// 与 channel / component 不同，**同名的 degradation 块是合法的**：一个触发源
    /// 可以有多条规则（normal -> safe_stop 与 safe_stop -> emergency），块名就是
    /// 触发源名，不唯一才是常态。真正的重复判定在 supervisor_config.h 的 Build 期
    /// （同一条 from -> to 只能有一条规则），因为那需要先解析级别名才能比较。
    void ParseDegradationHeader(const std::vector<Token>& tokens, int line_number) {
        if (tokens.size() < 3 || tokens[2].kind != TokenKind::kLBrace) {
            AddError(line_number, tokens[0].column,
                     "块头应写成 `degradation <触发源名> {`，且 { 必须写在同一行");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        const Token& name_token = tokens[1];
        if (name_token.kind != TokenKind::kBare && name_token.kind != TokenKind::kString) {
            AddError(line_number, name_token.column, "degradation 的触发源名必须是裸词或双引号字符串");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (name_token.text.empty()) {
            AddError(line_number, name_token.column, "degradation 的触发源名不能为空");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (tokens.size() > 3) {
            AddError(line_number, tokens[3].column,
                     "块头 { 之后不能再有其他内容（每个键独占一行）");
        }
        if (blocks_.size() >= kMaxBlockDepth) {
            AddError(line_number, tokens[0].column, "块嵌套层数超过上限");
            MaybePushDiscard(tokens, line_number);
            return;
        }

        OpenBlock block;
        block.kind = OpenBlock::Kind::kDegradation;
        block.name = name_token.text;
        block.line = line_number;
        block.column = tokens[0].column;
        block.brace_column = tokens[2].column;
        block.error_mark = result_.errors.size();
        block.degradation.name = block.name;
        block.degradation.line = line_number;
        blocks_.push_back(std::move(block));
    }

    // ---- 块体 --------------------------------------------------------------

    void ParseDeployBody(const std::vector<Token>& tokens, int line_number) {
        const Token& first = tokens[0];
        if (first.kind == TokenKind::kBare && first.text == "process") {
            ParseProcessHeader(tokens, line_number);
            return;
        }
        if (first.kind == TokenKind::kBare && first.text == "cpu_threshold") {
            ParseKeyLine(tokens, line_number, OpenBlock::Kind::kDeploy);
            return;
        }
        AddError(line_number, first.column, "deploy 块内只允许 cpu_threshold 键和 process 子块");
        MaybePushDiscard(tokens, line_number);
    }

    void ParseKeyLine(const std::vector<Token>& tokens, int line_number, OpenBlock::Kind kind) {
        const Token& key_token = tokens[0];
        if (key_token.kind != TokenKind::kBare) {
            AddError(line_number, key_token.column, "键名必须是裸词（不能加引号）");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        if (tokens.size() < 2 || tokens[1].kind != TokenKind::kColon) {
            AddError(line_number, key_token.column,
                     "键 \"" + Preview(key_token.text) + "\" 后缺少冒号，应写成 `键: 值`");
            MaybePushDiscard(tokens, line_number);
            return;
        }
        OpenBlock& block = blocks_.back();
        if (!IsAllowedKey(kind, key_token.text)) {
            AddError(line_number, key_token.column,
                     "未知键 \"" + Preview(key_token.text) + "\"；" + BlockKindName(kind) +
                         " 块允许的键：" + AllowedKeys(kind));
            MaybePushDiscard(tokens, line_number);
            return;
        }
        // input_delivery 是唯一允许重复出现的键：一行只能表达一个「通道 + 语义」，
        // 组件有多个输入时必须能写多行。同通道重复由 ParseInputDeliveryValue 拒绝。
        const bool repeatable =
            kind == OpenBlock::Kind::kComponent && key_token.text == "input_delivery";
        const bool first_occurrence = block.keys.insert(key_token.text).second;
        if (!first_occurrence && !repeatable) {
            const auto first_line = block.key_lines.find(key_token.text);
            AddError(line_number, key_token.column,
                     "重复的键 \"" + Preview(key_token.text) + "\"；首次声明在第 " +
                         std::to_string(first_line == block.key_lines.end() ? line_number
                                                                            : first_line->second) +
                         " 行");
            return;
        }
        if (first_occurrence) {
            block.key_lines[key_token.text] = line_number;
        }

        const std::string& key = key_token.text;
        if (kind == OpenBlock::Kind::kChannel) {
            ParseChannelKey(tokens, key, line_number, block);
        } else if (kind == OpenBlock::Kind::kComponent) {
            ParseComponentKey(tokens, key, line_number, block);
        } else if (kind == OpenBlock::Kind::kDeploy) {
            double value = 0.0;
            if (ParseDoubleValue(tokens, 2, key, line_number, value)) {
                result_.graph.cpu_threshold = value;
            }
        } else if (kind == OpenBlock::Kind::kDegradation) {
            ParseDegradationKey(tokens, key, line_number, block);
        } else {
            // kProcess（kDiscard 不会走到这里：整块由 SkipDiscard 消费）
            size_t value = 0;
            if (ParseSizeValue(tokens, 2, key, line_number, value)) {
                block.pool_bytes = value;
            }
        }
    }

    void ParseChannelKey(const std::vector<Token>& tokens, const std::string& key, int line_number,
                         OpenBlock& block) {
        if (key == "payload_bytes") {
            size_t value = 0;
            if (ParseSizeValue(tokens, 2, key, line_number, value)) {
                block.channel.payload_bytes = value;
            }
        } else if (key == "history") {
            size_t value = 0;
            if (ParseSizeValue(tokens, 2, key, line_number, value)) {
                block.channel.history = value;
            }
        } else if (key == "subscribers") {
            size_t value = 0;
            if (ParseSizeValue(tokens, 2, key, line_number, value)) {
                block.channel.subscribers = value;
            }
        } else if (key == "delivery") {
            deploy::Delivery value = deploy::Delivery::kLatest;
            if (ParseDeliveryValue(tokens, 2, key, line_number, value)) {
                block.channel.delivery = value;
            }
        } else if (key == "many") {
            bool value = false;
            if (ParseBoolValue(tokens, 2, key, line_number, value)) {
                block.channel.many = value;
            }
        } else if (key == "auth") {
            // 与 YAML 的 `auth:` 逐字同义：只声明模式，密钥由装配层注入（docs/46 §2）。
            deploy::AuthMode value = deploy::AuthMode::kNone;
            if (ParseAuthModeValue(tokens, 2, key, line_number, value)) {
                block.channel.auth = value;
            }
        } else if (key == "integrity") {
            deploy::Integrity value = deploy::Integrity::kOff;
            if (ParseIntegrityValue(tokens, 2, key, line_number, value)) {
                block.channel.integrity = value;
            }
        } else if (key == "header") {
            bool value = false;
            if (ParseBoolValue(tokens, 2, key, line_number, value)) {
                block.channel.header = value;
            }
        } else if (key == "variable") {
            bool value = false;
            if (ParseBoolValue(tokens, 2, key, line_number, value)) {
                block.channel.variable = value;
            }
        } else if (key == "notify") {
            bool value = false;
            if (ParseBoolValue(tokens, 2, key, line_number, value)) {
                block.channel.notify = value;
            }
        } else if (key == "hugepage") {
            bool value = false;
            if (ParseBoolValue(tokens, 2, key, line_number, value)) {
                block.channel.hugepage = value;
            }
        }
    }

    void ParseComponentKey(const std::vector<Token>& tokens, const std::string& key,
                           int line_number, OpenBlock& block) {
        if (key == "process") {
            std::string value;
            if (ParseNameValue(tokens, 2, key, line_number, value)) {
                block.component.process = std::move(value);
            }
        } else if (key == "inputs") {
            std::vector<std::string> value;
            if (ParseNameListValue(tokens, 2, key, line_number, value)) {
                block.component.inputs = std::move(value);
            }
        } else if (key == "outputs") {
            std::vector<std::string> value;
            if (ParseNameListValue(tokens, 2, key, line_number, value)) {
                block.component.outputs = std::move(value);
            }
        } else if (key == "period_ms") {
            double value = 0.0;
            if (ParseDoubleValue(tokens, 2, key, line_number, value)) {
                block.component.period_ms = value;
            }
        } else if (key == "wcet_us") {
            double value = 0.0;
            if (ParseDoubleValue(tokens, 2, key, line_number, value)) {
                block.component.wcet_us = value;
            }
        } else if (key == "jitter_bound_ms") {
            double value = 0.0;
            if (ParseDoubleValue(tokens, 2, key, line_number, value)) {
                block.component.jitter_bound_ms = value;
            }
        } else if (key == "latency_ms") {
            double value = 0.0;
            if (ParseDoubleValue(tokens, 2, key, line_number, value)) {
                block.component.latency_ms = value;
            }
        } else if (key == "let") {
            bool value = false;
            if (ParseBoolValue(tokens, 2, key, line_number, value)) {
                block.component.let = value;
            }
        } else if (key == "input_delivery") {
            ParseInputDeliveryValue(tokens, line_number, block);
        }
    }

    void ParseDegradationKey(const std::vector<Token>& tokens, const std::string& key,
                             int line_number, OpenBlock& block) {
        if (key == "from" || key == "to" || key == "action") {
            std::string value;
            if (!ParseNameValue(tokens, 2, key, line_number, value)) {
                return;
            }
            // 级别名/动作名在这里都只是"文本"：合法级别名与动作是否注册属于
            // supervisor_config.h 的 Build 期校验（本文件不认识 Level，也不该认识）。
            if (key == "from") {
                block.degradation.from = std::move(value);
            } else if (key == "to") {
                block.degradation.to = std::move(value);
            } else {
                block.degradation.action = std::move(value);
            }
            return;
        }
        if (key == "confirm_ms") {
            size_t value = 0;
            if (ParseSizeValue(tokens, 2, key, line_number, value)) {
                block.degradation.confirm_ms = static_cast<uint64_t>(value);
            }
        }
    }

    bool IsAllowedKey(OpenBlock::Kind kind, const std::string& key) const {
        switch (kind) {
            case OpenBlock::Kind::kChannel:
                return key == "payload_bytes" || key == "history" || key == "delivery" ||
                       key == "subscribers" || key == "many" || key == "auth" || key == "integrity" ||
                       key == "header" || key == "variable" || key == "notify" || key == "hugepage";
            case OpenBlock::Kind::kComponent:
                return key == "process" || key == "inputs" || key == "outputs" ||
                       key == "period_ms" || key == "wcet_us" || key == "let" ||
                       key == "jitter_bound_ms" || key == "latency_ms" || key == "input_delivery";
            case OpenBlock::Kind::kDeploy:
                return key == "cpu_threshold";
            case OpenBlock::Kind::kProcess:
                return key == "memory_pool_bytes";
            case OpenBlock::Kind::kDegradation:
                return key == "from" || key == "to" || key == "confirm_ms" || key == "action";
            case OpenBlock::Kind::kDiscard:
                return false;
        }
        return false;
    }

    std::string AllowedKeys(OpenBlock::Kind kind) const {
        switch (kind) {
            case OpenBlock::Kind::kChannel:
                return "payload_bytes、history、delivery、subscribers、many、auth、integrity、"
                       "header、variable、notify、hugepage";
            case OpenBlock::Kind::kComponent:
                return "process、inputs、outputs、period_ms、wcet_us、let、jitter_bound_ms、"
                       "latency_ms、input_delivery";
            case OpenBlock::Kind::kDeploy:
                return "cpu_threshold";
            case OpenBlock::Kind::kProcess:
                return "memory_pool_bytes";
            case OpenBlock::Kind::kDegradation:
                return "from、to、confirm_ms、action";
            case OpenBlock::Kind::kDiscard:
                return "";
        }
        return "";
    }

    std::string BlockKindName(OpenBlock::Kind kind) const {
        switch (kind) {
            case OpenBlock::Kind::kChannel:
                return "channel";
            case OpenBlock::Kind::kComponent:
                return "component";
            case OpenBlock::Kind::kDeploy:
                return "deploy";
            case OpenBlock::Kind::kProcess:
                return "process";
            case OpenBlock::Kind::kDegradation:
                return "degradation";
            case OpenBlock::Kind::kDiscard:
                return "未知块";
        }
        return "块";
    }

    std::string DescribeBlock(const OpenBlock& block) const {
        const std::string kind = BlockKindName(block.kind);
        if (block.name.empty()) {
            return kind;
        }
        return kind + " \"" + Preview(block.name) + "\"";
    }

    bool IsBlockKeyword(const std::string& text) const {
        return text == "channel" || text == "component" || text == "deploy" || text == "process" ||
               text == "degradation";
    }

    // ---- 值解析 ------------------------------------------------------------

    bool ExpectValueToken(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                          int line_number, bool allow_string, const Token*& token_out) {
        if (tokens.size() <= begin) {
            AddError(line_number, tokens.back().column, "键 \"" + key + "\" 缺少值");
            return false;
        }
        if (tokens.size() > begin + 1) {
            AddError(line_number, tokens[begin + 1].column,
                     "键 \"" + key + "\" 的值后面还有多余内容");
            return false;
        }
        const Token& token = tokens[begin];
        const bool kind_ok =
            token.kind == TokenKind::kBare || (allow_string && token.kind == TokenKind::kString);
        if (!kind_ok) {
            AddError(line_number, token.column,
                     "键 \"" + key + "\" 的值形式不对" +
                         (allow_string ? "：需要裸词或双引号字符串" : "：需要不带引号的裸词"));
            return false;
        }
        token_out = &token;
        return true;
    }

    bool ParseSizeValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                        int line_number, size_t& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, false, token)) {
            return false;
        }
        bool digits_only = !token->text.empty();
        for (char ch : token->text) {
            if (ch < '0' || ch > '9') {
                digits_only = false;
                break;
            }
        }
        if (!digits_only) {
            AddError(
                line_number, token->column,
                "键 \"" + key + "\" 需要非负十进制整数，实际是 \"" + Preview(token->text) + "\"");
            return false;
        }
        uint64_t parsed = 0;
        const std::from_chars_result converted =
            std::from_chars(token->text.data(), token->text.data() + token->text.size(), parsed);
        if (converted.ec != std::errc() ||
            converted.ptr != token->text.data() + token->text.size()) {
            AddError(line_number, token->column,
                     "键 \"" + key + "\" 的整数 \"" + Preview(token->text) +
                         "\" 超出 size_t 表示范围（最大 " +
                         std::to_string(std::numeric_limits<size_t>::max()) + "）");
            return false;
        }
        if (parsed > static_cast<uint64_t>(std::numeric_limits<size_t>::max())) {
            AddError(line_number, token->column,
                     "键 \"" + key + "\" 的整数 \"" + Preview(token->text) +
                         "\" 超出 size_t 表示范围（最大 " +
                         std::to_string(std::numeric_limits<size_t>::max()) + "）");
            return false;
        }
        value = static_cast<size_t>(parsed);
        return true;
    }

    bool ParseDoubleValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                          int line_number, double& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, false, token)) {
            return false;
        }
        std::string text = token->text;
        if (!text.empty() && text[0] == '+') {
            text.erase(0, 1);  // from_chars 不认前导 +，配置里允许
        }
        std::string lower = text;
        for (char& ch : lower) {
            if (ch >= 'A' && ch <= 'Z') {
                ch = static_cast<char>(ch - 'A' + 'a');
            }
        }
        if (lower == "inf" || lower == "infinity") {
            value = std::numeric_limits<double>::infinity();
            return true;
        }
        if (lower == "-inf" || lower == "-infinity") {
            value = -std::numeric_limits<double>::infinity();
            return true;
        }
        if (lower == "nan") {
            value = std::numeric_limits<double>::quiet_NaN();
            return true;
        }
        double parsed = 0.0;
        const std::from_chars_result converted = std::from_chars(
            text.data(), text.data() + text.size(), parsed, std::chars_format::general);
        if (converted.ec == std::errc::result_out_of_range) {
            AddError(
                line_number, token->column,
                "键 \"" + key + "\" 的数值 \"" + Preview(token->text) + "\" 超出 double 表示范围");
            return false;
        }
        if (converted.ec != std::errc() || converted.ptr != text.data() + text.size()) {
            AddError(line_number, token->column,
                     "键 \"" + key + "\" 的数值 \"" + Preview(token->text) + "\" 不是合法数字");
            return false;
        }
        value = parsed;
        return true;
    }

    bool ParseBoolValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                        int line_number, bool& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, false, token)) {
            return false;
        }
        if (token->text == "true") {
            value = true;
            return true;
        }
        if (token->text == "false") {
            value = false;
            return true;
        }
        AddError(
            line_number, token->column,
            "键 \"" + key + "\" 只接受 true 或 false，实际是 \"" + Preview(token->text) + "\"");
        return false;
    }

    bool ParseDeliveryValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                            int line_number, deploy::Delivery& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, false, token)) {
            return false;
        }
        if (token->text == "latest") {
            value = deploy::Delivery::kLatest;
            return true;
        }
        if (token->text == "queue") {
            value = deploy::Delivery::kQueue;
            return true;
        }
        AddError(line_number, token->column,
                 "键 \"" + key + "\" 的取值 \"" + Preview(token->text) +
                     "\" 非法；只允许 latest 或 queue");
        return false;
    }

    /// `auth: none|mac32|mac64`。映射交给 `deploy::ParseAuthMode`（唯一入口）。
    ///
    /// 单独写一个函数而不是用通用的字符串键：认证模式是枚举，写成 `if/else if`
    /// 就会在 deployment.h 增加第四种模式时出现"解析器不认识、校验器认识"的漂移。
    /// 失败时**不改 *value**（与 ParseAuthMode 的约定一致）：调用方已经报过错，
    /// 这里再把枚举改写成 kNone 等于把"以为开了认证"悄悄降级。
    bool ParseAuthModeValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                            int line_number, deploy::AuthMode& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, false, token)) {
            return false;
        }
        deploy::AuthMode parsed = value;
        if (!deploy::ParseAuthMode(token->text, &parsed)) {
            AddError(line_number, token->column,
                     "键 \"" + key + "\" 的取值 \"" + Preview(token->text) +
                         "\" 非法；只允许 none、mac32 或 mac64（区分大小写，只能写成小写）");
            return false;
        }
        value = parsed;
        return true;
    }

    /// `integrity: off|on`。映射交给 `deploy::ParseIntegrity`（唯一入口）。
    ///
    /// 刻意**不接受** `true` / `false`：本格式的布尔字面量是给 `many` / `let` 用的，
    /// 而 `off`/`on` 是 `IntegrityName`、YAML 与诊断里逐字一致的写法。写成
    /// `true` 会被当成非法取值报错，而不是猜一个（与 yaml.h 的同名键同一决策）。
    bool ParseIntegrityValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                             int line_number, deploy::Integrity& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, false, token)) {
            return false;
        }
        deploy::Integrity parsed = value;
        if (!deploy::ParseIntegrity(token->text, &parsed)) {
            AddError(line_number, token->column,
                     "键 \"" + key + "\" 的取值 \"" + Preview(token->text) +
                         "\" 非法；只允许 off 或 on（true/false 也不接受）");
            return false;
        }
        value = parsed;
        return true;
    }

    bool ParseNameValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                        int line_number, std::string& value) {
        const Token* token = nullptr;
        if (!ExpectValueToken(tokens, begin, key, line_number, true, token)) {
            return false;
        }
        if (token->text.empty()) {
            AddError(line_number, token->column, "键 \"" + key + "\" 的值不能为空");
            return false;
        }
        value = token->text;
        return true;
    }

    bool ParseNameListValue(const std::vector<Token>& tokens, size_t begin, const std::string& key,
                            int line_number, std::vector<std::string>& value) {
        if (tokens.size() <= begin || tokens[begin].kind != TokenKind::kLBracket) {
            AddError(line_number, tokens.back().column,
                     "键 \"" + key + "\" 的值必须是形如 [a, b] 的列表");
            return false;
        }
        std::vector<std::string> names;
        size_t index = begin + 1;
        if (index < tokens.size() && tokens[index].kind == TokenKind::kRBracket) {
            ++index;
        } else {
            for (;;) {
                if (index >= tokens.size()) {
                    AddError(line_number, tokens.back().column, "键 \"" + key + "\" 的列表缺少 ]");
                    return false;
                }
                const Token& token = tokens[index];
                if (token.kind == TokenKind::kRBracket) {
                    AddError(line_number, token.column, "键 \"" + key + "\" 的列表末尾多了逗号");
                    return false;
                }
                if (token.kind != TokenKind::kBare && token.kind != TokenKind::kString) {
                    AddError(line_number, token.column, "键 \"" + key + "\" 的列表元素必须是名字");
                    return false;
                }
                if (token.text.empty()) {
                    AddError(line_number, token.column, "键 \"" + key + "\" 的列表元素不能为空");
                    return false;
                }
                if (std::find(names.begin(), names.end(), token.text) != names.end()) {
                    AddError(
                        line_number, token.column,
                        "键 \"" + key + "\" 的列表里重复出现元素 \"" + Preview(token.text) + "\"");
                    return false;
                }
                names.push_back(token.text);
                ++index;
                if (index >= tokens.size()) {
                    AddError(line_number, tokens.back().column, "键 \"" + key + "\" 的列表缺少 ]");
                    return false;
                }
                if (tokens[index].kind == TokenKind::kComma) {
                    ++index;
                    continue;
                }
                if (tokens[index].kind == TokenKind::kRBracket) {
                    ++index;
                    break;
                }
                AddError(line_number, tokens[index].column,
                         "键 \"" + key + "\" 的列表元素之间需要逗号或 ]");
                return false;
            }
        }
        if (index != tokens.size()) {
            AddError(line_number, tokens[index].column,
                     "键 \"" + key + "\" 的列表 ] 之后不能再有其他内容");
            return false;
        }
        value = std::move(names);
        return true;
    }

    void ParseInputDeliveryValue(const std::vector<Token>& tokens, int line_number,
                                 OpenBlock& block) {
        if (tokens.size() < 4) {
            AddError(line_number, tokens.back().column,
                     "键 \"input_delivery\" 需要两个值：通道名 + latest|queue");
            return;
        }
        if (tokens.size() > 4) {
            AddError(line_number, tokens[4].column, "键 \"input_delivery\" 的值后面还有多余内容");
            return;
        }
        const Token& name_token = tokens[2];
        if ((name_token.kind != TokenKind::kBare && name_token.kind != TokenKind::kString) ||
            name_token.text.empty()) {
            AddError(line_number, name_token.column, "input_delivery 的通道名必须是非空名字");
            return;
        }
        deploy::Delivery delivery = deploy::Delivery::kLatest;
        if (!ParseDeliveryValue(tokens, 3, "input_delivery", line_number, delivery)) {
            return;
        }
        if (block.component.input_delivery.find(name_token.text) !=
            block.component.input_delivery.end()) {
            AddError(line_number, name_token.column,
                     "input_delivery 重复指定通道 \"" + Preview(name_token.text) + "\"");
            return;
        }
        block.component.input_delivery[name_token.text] = delivery;
    }

    // ---- 收尾 --------------------------------------------------------------

    void RequireKeys(const OpenBlock& block, std::initializer_list<const char*> keys) {
        for (const char* key : keys) {
            if (block.keys.find(key) != block.keys.end()) {
                continue;
            }
            AddError(block.line, block.column,
                     BlockKindName(block.kind) + " \"" + Preview(block.name) + "\" 缺少必填键 \"" +
                         key + "\"");
        }
    }

    /// 某个键所在行；键缺失时退回块头行（错误信息总要有行号）。
    static int KeyLine(const OpenBlock& block, const char* key) {
        const auto found = block.key_lines.find(key);
        return found == block.key_lines.end() ? block.line : found->second;
    }

    void CloseBlock() {
        OpenBlock block = std::move(blocks_.back());
        blocks_.pop_back();
        if (block.kind == OpenBlock::Kind::kDiscard || block.kind == OpenBlock::Kind::kDeploy) {
            return;
        }
        if (block.duplicate) {
            return;
        }
        if (block.kind == OpenBlock::Kind::kChannel) {
            RequireKeys(block, {"payload_bytes", "delivery"});
        } else if (block.kind == OpenBlock::Kind::kComponent) {
            RequireKeys(block, {"process", "period_ms", "wcet_us"});
        } else if (block.kind == OpenBlock::Kind::kDegradation) {
            RequireKeys(block, {"from", "to", "confirm_ms", "action"});
        } else {
            RequireKeys(block, {"memory_pool_bytes"});
        }
        // 有错误的块整体丢弃：graph 里不出现半成品。
        if (result_.errors.size() > block.error_mark) {
            return;
        }
        if (block.kind == OpenBlock::Kind::kChannel) {
            const bool header_set = block.key_lines.find("header") != block.key_lines.end();
            const bool variable_set = block.key_lines.find("variable") != block.key_lines.end();
            if (!header_set && !variable_set) {
                block.channel.header = true;
                block.channel.variable = true;
            } else if (block.channel.variable && !header_set) {
                block.channel.header = true;
            }
            result_.graph.channels.push_back(std::move(block.channel));
        } else if (block.kind == OpenBlock::Kind::kComponent) {
            result_.graph.components.push_back(std::move(block.component));
        } else if (block.kind == OpenBlock::Kind::kDegradation) {
            // 键的行号随声明一起带走：语义错误（级别名、动作未注册）在 Build 期
            // 才判定，那时只有这份声明可用，必须能指到具体是哪一行写错了。
            block.degradation.from_line = KeyLine(block, "from");
            block.degradation.to_line = KeyLine(block, "to");
            block.degradation.confirm_ms_line = KeyLine(block, "confirm_ms");
            block.degradation.action_line = KeyLine(block, "action");
            result_.degradations.push_back(std::move(block.degradation));
        } else {
            result_.graph.process_pool_bytes[block.name] = block.pool_bytes;
        }
    }

    void Finish() {
        for (size_t index = blocks_.size(); index > 0; --index) {
            const OpenBlock& block = blocks_[index - 1];
            if (block.kind == OpenBlock::Kind::kDiscard) {
                continue;
            }
            AddError(block.line, block.brace_column,
                     "块 " + DescribeBlock(block) + " 的 { 没有对应的 }（文件到第 " +
                         std::to_string(line_count_ + 1) + " 行结束）");
        }
        blocks_.clear();
        if (result_.graph.channels.empty() && result_.graph.components.empty() &&
            result_.errors.empty()) {
            AddError(1, 1, "配置为空：没有声明任何 channel 或 component 块");
        }
        result_.ok = result_.errors.empty();
    }

    void AddError(int line, int column, std::string message) {
        if (result_.errors.size() >= kMaxErrors) {
            return;
        }
        ParseError error;
        error.line = line < 1 ? 1 : line;
        error.column = column < 1 ? 1 : column;
        error.message = std::move(message);
        result_.errors.push_back(std::move(error));
    }

    ParseResult result_;
    std::vector<OpenBlock> blocks_;
    std::map<std::string, int> channel_lines_;
    std::map<std::string, int> component_lines_;
    std::map<std::string, int> process_lines_;
    bool deploy_seen_ = false;
    int deploy_line_ = 0;
    int line_count_ = 0;
};

// ---- 序列化辅助 -----------------------------------------------------------

inline bool IsBareName(const std::string& name) {
    if (name.empty()) {
        return false;
    }
    for (char ch : name) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        const bool alnum = (byte >= '0' && byte <= '9') || (byte >= 'A' && byte <= 'Z') ||
                           (byte >= 'a' && byte <= 'z');
        if (!alnum && byte != '_' && byte != '.' && byte != '-' && byte != '/') {
            return false;
        }
    }
    return true;
}

/// 名字能裸写就裸写，否则加双引号并按解析器支持的转义输出。
inline std::string QuoteName(const std::string& name) {
    if (IsBareName(name)) {
        return name;
    }
    std::string text = "\"";
    for (char ch : name) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        switch (ch) {
            case '\\':
                text += "\\\\";
                break;
            case '"':
                text += "\\\"";
                break;
            case '\n':
                text += "\\n";
                break;
            case '\r':
                text += "\\r";
                break;
            case '\t':
                text += "\\t";
                break;
            default:
                if (byte < 0x20 || byte == 0x7F) {
                    char escape[8];
                    std::snprintf(escape, sizeof(escape), "\\x%02X",
                                  static_cast<unsigned int>(byte));
                    text += escape;
                } else {
                    text.push_back(ch);
                }
                break;
        }
    }
    text += '"';
    return text;
}

/// 最短且能精确往返的 double 文本。to_chars 的 general 格式不带精度参数时
/// 就是“能唯一还原该值的最短表示”。
inline std::string FormatDouble(double value) {
    if (std::isnan(value)) {
        return "nan";
    }
    if (std::isinf(value)) {
        return value > 0.0 ? "inf" : "-inf";
    }
    char buffer[64];
    const std::to_chars_result converted =
        std::to_chars(buffer, buffer + sizeof(buffer), value, std::chars_format::general);
    if (converted.ec != std::errc()) {
        return "0";  // 64 字节足够任何 double 的最短表示，此分支不可达
    }
    return std::string(buffer, converted.ptr);
}

inline std::string FormatNameList(const std::vector<std::string>& names) {
    std::string text = "[";
    for (size_t index = 0; index < names.size(); ++index) {
        if (index != 0) {
            text += ", ";
        }
        text += QuoteName(names[index]);
    }
    text += "]";
    return text;
}

inline const char* FormatDelivery(deploy::Delivery delivery) {
    return delivery == deploy::Delivery::kQueue ? "queue" : "latest";
}

}  // namespace detail

/// 从字符串解析。任何输入都不会抛异常或 abort；出错时返回 ok=false 并尽量
/// 一次报全所有独立错误。
inline ParseResult Parse(const std::string& text) {
    detail::Parser parser;
    parser.Run(text);
    return parser.Take();
}

/// 从文件解析。文件打不开、过大或读失败时返回带错误的结果，不抛异常。
inline ParseResult ParseFile(const std::string& path) {
    ParseResult result;
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file.is_open()) {
        result.errors.push_back(ParseError{1, 1, "无法打开配置文件 \"" + path + "\""});
        return result;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff length = static_cast<std::streamoff>(file.tellg());
    if (length < 0) {
        result.errors.push_back(ParseError{1, 1, "无法读取配置文件 \"" + path + "\" 的长度"});
        return result;
    }
    if (length > static_cast<std::streamoff>(detail::kMaxFileBytes)) {
        result.errors.push_back(ParseError{1, 1,
                                           "配置文件 \"" + path + "\" 有 " +
                                               std::to_string(length) + " 字节，超过上限 " +
                                               std::to_string(detail::kMaxFileBytes) + " 字节"});
        return result;
    }
    file.seekg(0, std::ios::beg);
    std::string text(static_cast<size_t>(length), '\0');
    if (length > 0) {
        file.read(text.data(), static_cast<std::streamsize>(length));
        if (file.gcount() != static_cast<std::streamsize>(length)) {
            result.errors.push_back(ParseError{1, 1, "读取配置文件 \"" + path + "\" 失败"});
            return result;
        }
    }
    return Parse(text);
}

/// 把 GraphSpec 序列化成规范文本：每个字段都显式写出（默认值也写），
/// 因此 Parse(Serialize(g)) 与 g 逐字段相等。输出顺序固定：
/// channels 按 vector 顺序、components 按 vector 顺序、process_pool_bytes 按名字排序。
inline std::string Serialize(const deploy::GraphSpec& graph) {
    std::string text;
    text += "# 由 keel::config::Serialize 生成的规范配置，可用 keel::config::Parse 读回。\n";
    text += "# 所有字段（含默认值）都显式输出，保证往返一致。\n\n";

    for (const deploy::ChannelSpec& channel : graph.channels) {
        text += "channel " + detail::QuoteName(channel.name) + " {\n";
        text += "    payload_bytes: " + std::to_string(channel.payload_bytes) + "\n";
        text += "    history: " + std::to_string(channel.history) + "\n";
        text += "    delivery: ";
        text += detail::FormatDelivery(channel.delivery);
        text += "\n";
        text += "    subscribers: " + std::to_string(channel.subscribers) + "\n";
        text += "    many: ";
        text += channel.many ? "true\n" : "false\n";
        // 安全开关也显式写出（含默认值），与其余字段同一约定。非法枚举值
        // （static_cast<AuthMode>(7)）会输出成 `unknown`，Parse 会拒绝它——这是
        // 刻意的：deploy::Validate 已经用 E_AUTH_MODE_INVALID 挡过一次，序列化层
        // 不该再把它悄悄写成 none。
        text += "    auth: ";
        text += deploy::AuthModeName(channel.auth);
        text += "\n";
        text += "    integrity: ";
        text += deploy::IntegrityName(channel.integrity);
        text += "\n";
        text += "    header: ";
        text += channel.header ? "true\n" : "false\n";
        text += "    variable: ";
        text += channel.variable ? "true\n" : "false\n";
        text += "    notify: ";
        text += channel.notify ? "true\n" : "false\n";
        text += "    hugepage: ";
        text += channel.hugepage ? "true\n" : "false\n";
        text += "}\n\n";
    }

    for (const deploy::ComponentSpec& component : graph.components) {
        text += "component " + detail::QuoteName(component.name) + " {\n";
        text += "    process: " + detail::QuoteName(component.process) + "\n";
        text += "    inputs: " + detail::FormatNameList(component.inputs) + "\n";
        text += "    outputs: " + detail::FormatNameList(component.outputs) + "\n";
        text += "    period_ms: " + detail::FormatDouble(component.period_ms) + "\n";
        text += "    wcet_us: " + detail::FormatDouble(component.wcet_us) + "\n";
        text += "    let: ";
        text += component.let ? "true\n" : "false\n";
        text += "    jitter_bound_ms: " + detail::FormatDouble(component.jitter_bound_ms) + "\n";
        text += "    latency_ms: " + detail::FormatDouble(component.latency_ms) + "\n";
        for (const auto& entry : component.input_delivery) {
            text += "    input_delivery: " + detail::QuoteName(entry.first) + " ";
            text += detail::FormatDelivery(entry.second);
            text += "\n";
        }
        text += "}\n\n";
    }

    text += "deploy {\n";
    text += "    cpu_threshold: " + detail::FormatDouble(graph.cpu_threshold) + "\n";
    for (const auto& entry : graph.process_pool_bytes) {
        text += "    process " + detail::QuoteName(entry.first) + " {\n";
        text += "        memory_pool_bytes: " + std::to_string(entry.second) + "\n";
        text += "    }\n";
    }
    text += "}\n";
    return text;
}

/// 把降级规则声明序列化成可与 Parse 往返的文本。
///
/// `Serialize(GraphSpec)` 只输出图（GraphSpec 里没有策略字段），所以一份完整
/// 配置的规范化输出是 `Serialize(graph) + SerializeDegradations(degradations)`：
/// 前者保证图的往返，后者保证策略的往返。注意 Parse 要求配置里至少有一个
/// channel / component（否则报“配置为空”），因此纯策略文件不能单独 Parse 回来，
/// 往返时仍要带一个图块——这是既有的“配置 = 一张图 + 可选策略”约定。
inline std::string SerializeDegradations(const std::vector<DegradationSpec>& degradations) {
    std::string text;
    if (!degradations.empty()) {
        text += "# 降级规则（keel::config::SerializeDegradations 生成），可用 Parse 读回。\n\n";
    }
    for (const DegradationSpec& spec : degradations) {
        text += "degradation " + detail::QuoteName(spec.name) + " {\n";
        text += "    from: " + detail::QuoteName(spec.from) + "\n";
        text += "    to: " + detail::QuoteName(spec.to) + "\n";
        text += "    confirm_ms: " + std::to_string(spec.confirm_ms) + "\n";
        text += "    action: " + detail::QuoteName(spec.action) + "\n";
        text += "}\n\n";
    }
    return text;
}

}  // namespace keel::config
