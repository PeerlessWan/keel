// Keel .kidl 生成器（keel-gen）：把一份声明式的 .kidl 编译成类型、通道、部署图与
// manifest.json。
//
// 与 tools/gen_idl.cc 的关系：那个工具处理"裸 schema"（只有 struct），本工具处理
// .kidl（package + struct + component + channel）。结构体 / 字段表 / TypeDesc /
// 布局钉子的生成逻辑与 gen_idl.cc 同源（同样的 ABI 模型、同样的尾部填充处理），
// 但 gen_idl.cc 明确保持不动，所以这里是独立实现——两份代码的产物都由
// static_assert 与各自的端到端测试钉住，不共享内部头文件。
//
// .kidl 比裸 schema 多出来的三样东西：
//   1. package：一个文件描述一个逻辑命名空间；channel 的 publisher / subscribers
//      只能引用同一 package 里声明过的 component。
//   2. channel：把"线格式类型 + 槽位大小 + 历史深度 + 投递语义 + 发布者/订阅者"
//      写成一条声明，生成 deploy::ChannelSpec。
//   3. component：声明参与部署图的组件（周期 / wcet / 进程），供 channel 引用，
//      并在 graph_gen.h 里聚成一张 deploy::GraphSpec。
//
// 生成的产物（每个 struct 一个头文件 + 三个聚合文件）：
//   <Type>_gen.h     struct + FieldDesc 表 + TypeDesc + 布局钉子
//   channels_gen.h   每条 channel：constexpr ChannelDecl + deploy::ChannelSpec 工厂
//   graph_gen.h      deploy::GraphSpec（通道 + 组件），可直接交给 deploy::Validate
//   manifest.json    类型名 -> { size, align, layout_hash }，给下游工具用
//
// 三条硬规矩：
//   * channel 的 payload 必须等于线格式的 sizeof。生成器**不检查**它，而是在生成的
//     channels_gen.h 里写 static_assert(sizeof(T) == payload)：对不上就编译失败。
//     生成器自己检查会把"编译期门禁"降级成"生成期报错"——静态断言连手工改生成物
//     都能拦住，生成器检查拦不住。
//   * publisher / subscribers 引用的组件必须在同一 package 里定义过，否则生成期报错
//     （带行号）。这是生成器比 deploy::Validate 强的地方：后者只按名字查表，
//     名字在 .kidl 里根本没声明时它只会报"没有发布者"这类二手症状。
//   * layout_hash 复用 idl.h 的算法（FNV-1a 64 + 固定算法域串）。每个类型头里都有一条
//     static_assert(kXxx_desc.layout_hash == <生成器算出的值>)：manifest.json 与 idl.h
//     的哈希实现一旦漂移，编译立刻失败。
//
// 幂等：不写时间戳 / 主机名 / 绝对路径；行尾固定 LF；所有顺序都取自 .kidl 的声明顺序。
// 同一份 .kidl 重复生成逐字节相同（tests/kidl_test.sh 生成到两个目录比 SHA256，
// 顺带证明产物与输出目录无关）。
//
// 退出码：0 成功；1 .kidl 有错（stderr 是 <文件>:<行>: 错误: 原因）；2 参数 / IO 错误。

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "keel/graph_bin.h"
#include "keel/layout_compat.h"
#include "keel/yaml.h"

namespace {

constexpr int kExitOk = 0;
constexpr int kExitKidl = 1;
constexpr int kExitUsage = 2;

constexpr const char* kTool = "keel-gen";

// 定义在代码生成段；解析期拼 package 名字时就要用，所以先声明。
std::string Join(const std::vector<std::string>& parts, const char* separator);
std::string Capitalize(const std::string& text);

// 与 include/keel/idl.h 的 detail::kLayoutHashDomain 必须逐字节一致。
// 改哈希算法域 = 所有 layout_hash 一起失效，这是刻意的版本闸门。
constexpr const char* kLayoutHashDomain = "keel.idl.layout.v1";
constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001b3ull;

// ---------------------------------------------------------------- 诊断与选项

/// 单条诊断。生成期报错必须带行号，否则等于没报。
struct Diagnostic {
    uint32_t line = 0;
    std::string message;
};

struct Options {
    std::string input;
    std::string out_dir;
    std::string ns;  // 空 = 由 package 推导
    std::string check_compat;
    std::string graph_yaml;
    std::string deploy_yaml;
    std::string emit_bin;
    bool reflect = false;
    bool aot = false;
    bool rust = false;
    bool help = false;
};

// ---------------------------------------------------------------- 内建类型表
//
// size / align 取"标量的 align 等于其宽度、bool 是 1/1"这套规则；x86-64 SysV 与
// AAPCS64 在下面这些标量上没有分歧，所以同一份 .kidl 在两种架构上算出的
// layout_hash 逐字节相同。生成的头文件里每个字段都有一对 static_assert 钉住这些
// 假设，换 ABI 会编译失败，不会静默错位。

struct Primitive {
    const char* schema_name;
    const char* cpp_name;
    uint64_t size;
    uint64_t align;
};

constexpr Primitive kPrimitives[] = {
    {"bool", "bool", 1, 1},
    {"int8", "std::int8_t", 1, 1},
    {"int16", "std::int16_t", 2, 2},
    {"int32", "std::int32_t", 4, 4},
    {"int64", "std::int64_t", 8, 8},
    {"uint8", "std::uint8_t", 1, 1},
    {"uint16", "std::uint16_t", 2, 2},
    {"uint32", "std::uint32_t", 4, 4},
    {"uint64", "std::uint64_t", 8, 8},
    {"float", "float", 4, 4},
    {"double", "double", 8, 8},
};

constexpr size_t kPrimitiveCount = sizeof(kPrimitives) / sizeof(kPrimitives[0]);

/// 内建类型名 -> kPrimitives 下标；找不到返回 kPrimitiveCount（调用方必须检查）。
size_t PrimitiveIndex(const char* schema_name) {
    for (size_t i = 0; i < kPrimitiveCount; ++i) {
        if (std::strcmp(kPrimitives[i].schema_name, schema_name) == 0) {
            return i;
        }
    }
    return kPrimitiveCount;
}

/// 生成代码用 std:: 引用标准库、用 keel::idl / keel::deploy 引用 Keel 头文件。
/// .kidl 里的类型名与 --namespace 段如果叫这两个名字，限定名会解析到别的实体上，
/// 生成出编不过的代码。解析期直接拒绝。
constexpr const char* kShadowedNames[] = {"std", "keel"};
constexpr size_t kShadowedNameCount = sizeof(kShadowedNames) / sizeof(kShadowedNames[0]);

bool IsShadowedName(const std::string& name) {
    for (size_t i = 0; i < kShadowedNameCount; ++i) {
        if (name == kShadowedNames[i]) {
            return true;
        }
    }
    return false;
}

/// C++ 关键字：类型名 / 字段名 / 命名空间段用了就会生成编不过的代码，解析期拒绝。
constexpr const char* kCppKeywords[] = {
    "alignas",       "alignof",     "and",
    "and_eq",        "asm",         "auto",
    "bitand",        "bitor",       "bool",
    "break",         "case",        "catch",
    "char",          "char8_t",     "char16_t",
    "char32_t",      "class",       "compl",
    "concept",       "const",       "consteval",
    "constexpr",     "constinit",   "const_cast",
    "continue",      "co_await",    "co_return",
    "co_yield",      "decltype",    "default",
    "delete",        "do",          "double",
    "dynamic_cast",  "else",        "enum",
    "explicit",      "export",      "extern",
    "false",         "float",       "for",
    "friend",        "goto",        "if",
    "inline",        "int",         "long",
    "mutable",       "namespace",   "new",
    "noexcept",      "not",         "not_eq",
    "nullptr",       "operator",    "or",
    "or_eq",         "private",     "protected",
    "public",        "register",    "reinterpret_cast",
    "requires",      "return",      "short",
    "signed",        "sizeof",      "static",
    "static_assert", "static_cast", "struct",
    "switch",        "template",    "this",
    "thread_local",  "throw",       "true",
    "try",           "typedef",     "typeid",
    "typename",      "union",       "unsigned",
    "using",         "virtual",     "void",
    "volatile",      "wchar_t",     "while",
    "xor",           "xor_eq",
};

constexpr size_t kCppKeywordCount = sizeof(kCppKeywords) / sizeof(kCppKeywords[0]);

bool IsCppKeyword(const std::string& text) {
    for (size_t i = 0; i < kCppKeywordCount; ++i) {
        if (std::strcmp(kCppKeywords[i], text.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

/// 生成代码自己占用的名字。类型名撞上它们会与生成物冲突（文件或命名空间），
/// 报一条明确错误，而不是让用户去猜"为什么头文件互相覆盖"。
const char* ReservedTypeNameConflict(const std::string& name) {
    if (name == "gen") {
        return "与生成代码里的 gen 命名空间冲突";
    }
    if (name == "channels") {
        return "会与生成的 channels_gen.h 文件重名";
    }
    if (name == "graph") {
        return "会与生成的 graph_gen.h 文件重名";
    }
    return nullptr;
}

// ---------------------------------------------------------------- 数据模型

/// 字段类型：内建类型（查 kPrimitives）或 .kidl 里更早定义好的结构体。
struct TypeRef {
    bool is_primitive = true;
    size_t index = 0;
};

struct Field {
    std::string name;
    TypeRef type;
    uint64_t array_len = 1;
    bool is_array = false;
    uint32_t line = 0;
    uint64_t offset = 0;  // 由布局模型算出，仅用于生成 static_assert
    uint64_t size = 0;
    bool padding = false;  // 生成器补的尾部对齐填充
    bool bounded = false;
    bool is_string = false;
};

struct StructDef {
    std::string name;
    uint32_t line = 0;
    std::vector<Field> fields;
    uint64_t size = 0;
    uint64_t align = 1;
    uint64_t tail_padding = 0;
};

struct Package {
    std::string name;  // 点分形式，如 robot.perception
    std::vector<std::string> segments;
    uint32_t line = 0;
};

struct ComponentDecl {
    std::string name;
    uint32_t line = 0;
    std::string process = "main";
    double period_ms = 10.0;
    std::string period_ms_text = "10.0";
    double wcet_us = 1000.0;
    std::string wcet_us_text = "1000.0";
};

enum class DeliveryMode { kLatest, kQueue };

struct ChannelDecl {
    std::string name;
    uint32_t line = 0;
    std::string type_name;
    bool has_payload = false;
    uint64_t payload = 0;
    uint32_t payload_line = 0;
    uint64_t history = 1;
    DeliveryMode delivery = DeliveryMode::kLatest;
    std::string publisher;
    uint32_t publisher_line = 0;
    std::vector<std::string> subscribers;
    std::vector<uint32_t> subscriber_lines;
};

struct KidlFile {
    Package package;
    std::vector<StructDef> structs;
    std::vector<ComponentDecl> components;
    std::vector<ChannelDecl> channels;
};

/// 查找结果用这个哨兵表示"没找到"。**不能**用 size() 当哨兵：空容器时 size()==0
/// 与"第 0 项"无法区分，第一次定义 struct 时会被误判成重复定义。
constexpr size_t kNotFound = static_cast<size_t>(-1);

size_t FindStructIndex(const std::vector<StructDef>& structs, const std::string& name) {
    for (size_t i = 0; i < structs.size(); ++i) {
        if (structs[i].name == name) {
            return i;
        }
    }
    return kNotFound;
}

size_t FindComponentIndex(const std::vector<ComponentDecl>& components, const std::string& name) {
    for (size_t i = 0; i < components.size(); ++i) {
        if (components[i].name == name) {
            return i;
        }
    }
    return kNotFound;
}

uint64_t RoundUp(uint64_t value, uint64_t align) {
    return align == 0 ? value : (value + align - 1) / align * align;
}

uint64_t SizeOf(const TypeRef& type, const std::vector<StructDef>& structs) {
    return type.is_primitive ? kPrimitives[type.index].size : structs[type.index].size;
}

uint64_t AlignOf(const TypeRef& type, const std::vector<StructDef>& structs) {
    return type.is_primitive ? kPrimitives[type.index].align : structs[type.index].align;
}

std::string CppTypeName(const TypeRef& type, const std::vector<StructDef>& structs) {
    return type.is_primitive ? kPrimitives[type.index].cpp_name : structs[type.index].name;
}

/// 字段进 layout_hash 的 type_name：内建类型按"宽度 + 符号"命名（float -> float32），
/// 数组报元素类型，嵌套结构体报结构体名。必须与 idl.h 的 FieldTypeName 一致。
std::string FieldTypeName(const TypeRef& type, const std::vector<StructDef>& structs) {
    if (!type.is_primitive) {
        return structs[type.index].name;
    }
    const std::string name = kPrimitives[type.index].schema_name;
    if (name == "float") {
        return "float32";
    }
    if (name == "double") {
        return "float64";
    }
    return name;
}

// ---------------------------------------------------------------- 哈希
//
// 逐字节复刻 idl.h 的 HashLayout：
//   域串 -> 类型名 -> 字段数 -> 每字段 (name, offset, size, type_name)
// 字符串连结尾 '\0' 一起算；数值固定 8 字节低字节先入，因此与主机端序无关。
// manifest.json 用的就是这个值；每个类型头里的 static_assert 会把它与
// idl.h::MakeTypeDesc 实际算出的 layout_hash 钉在一起。

uint64_t Fnv1aByte(uint64_t hash, uint8_t byte) {
    return (hash ^ static_cast<uint64_t>(byte)) * kFnvPrime;
}

uint64_t Fnv1aString(uint64_t hash, const std::string& text) {
    for (size_t i = 0; i < text.size(); ++i) {
        hash = Fnv1aByte(hash, static_cast<uint8_t>(text[i]));
    }
    return Fnv1aByte(hash, 0u);  // 连结尾 '\0' 一起算，防止相邻字符串拼接撞哈希
}

uint64_t Fnv1aU64(uint64_t hash, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        hash = Fnv1aByte(hash, static_cast<uint8_t>((value >> (i * 8)) & 0xFFull));
    }
    return hash;
}

uint64_t HashLayout(const StructDef& def, const std::vector<StructDef>& structs) {
    uint64_t hash = kFnvOffsetBasis;
    hash = Fnv1aString(hash, kLayoutHashDomain);
    hash = Fnv1aString(hash, def.name);
    hash = Fnv1aU64(hash, static_cast<uint64_t>(def.fields.size()));
    for (size_t i = 0; i < def.fields.size(); ++i) {
        const Field& field = def.fields[i];
        hash = Fnv1aString(hash, field.name);
        hash = Fnv1aU64(hash, field.offset);
        hash = Fnv1aU64(hash, field.size);
        hash = Fnv1aString(hash, FieldTypeName(field.type, structs));
    }
    return hash;
}

// ---------------------------------------------------------------- 词法分析

bool IsIdentStart(char c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || c == '_';
}

bool IsDigit(char c) {
    return c >= '0' && c <= '9';
}

bool IsIdentChar(char c) {
    return IsIdentStart(c) || IsDigit(c);
}

bool IsIdentifier(const std::string& text) {
    if (text.empty() || !IsIdentStart(text[0])) {
        return false;
    }
    for (size_t i = 1; i < text.size(); ++i) {
        if (!IsIdentChar(text[i])) {
            return false;
        }
    }
    return true;
}

enum class TokenKind { kIdent, kNumber, kPunct, kEnd };

struct Token {
    TokenKind kind = TokenKind::kEnd;
    std::string text;
    uint32_t line = 1;
};

bool IsPunctChar(char c) {
    return c == '{' || c == '}' || c == '[' || c == ']' || c == ';' || c == ':' || c == ',' ||
           c == '.' || c == '-' || c == '+' || c == '<' || c == '=' || c == '>';
}

/// 切词。注释支持 // 行注释与 /* 块注释 */，空白不限；不认识的字符直接报错。
bool Tokenize(const std::string& text, std::vector<Token>* tokens, Diagnostic* diag) {
    size_t i = 0;
    uint32_t line = 1;
    while (i < text.size()) {
        const char c = text[i];
        if (c == '\n') {
            ++line;
            ++i;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
            ++i;
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '/') {
            while (i < text.size() && text[i] != '\n') {
                ++i;
            }
            continue;
        }
        if (c == '/' && i + 1 < text.size() && text[i + 1] == '*') {
            const uint32_t start_line = line;
            i += 2;
            bool closed = false;
            while (i < text.size()) {
                if (text[i] == '*' && i + 1 < text.size() && text[i + 1] == '/') {
                    i += 2;
                    closed = true;
                    break;
                }
                if (text[i] == '\n') {
                    ++line;
                }
                ++i;
            }
            if (!closed) {
                diag->line = start_line;
                diag->message = "块注释没有闭合（缺 '*/'）";
                return false;
            }
            continue;
        }
        if (IsIdentStart(c)) {
            Token token;
            token.kind = TokenKind::kIdent;
            token.line = line;
            while (i < text.size() && IsIdentChar(text[i])) {
                token.text += text[i];
                ++i;
            }
            tokens->push_back(std::move(token));
            continue;
        }
        if (IsDigit(c)) {
            Token token;
            token.kind = TokenKind::kNumber;
            token.line = line;
            while (i < text.size() && IsDigit(text[i])) {
                token.text += text[i];
                ++i;
            }
            // 小数：只有 '.' 后面还有数字才并进同一个 token，否则 '.' 留给 package 路径。
            if (i + 1 < text.size() && text[i] == '.' && IsDigit(text[i + 1])) {
                token.text += '.';
                ++i;
                while (i < text.size() && IsDigit(text[i])) {
                    token.text += text[i];
                    ++i;
                }
            }
            tokens->push_back(std::move(token));
            continue;
        }
        if (IsPunctChar(c)) {
            Token token;
            token.kind = TokenKind::kPunct;
            token.line = line;
            token.text = std::string(1, c);
            tokens->push_back(std::move(token));
            ++i;
            continue;
        }
        diag->line = line;
        diag->message = std::string("非法字符 '") + c + "'";
        return false;
    }

    Token end;
    end.kind = TokenKind::kEnd;
    end.line = line;
    tokens->push_back(std::move(end));
    return true;
}

/// 十进制整数转 uint64，溢出即失败（不静默截断）。
bool ParseDecimal(const std::string& digits, uint64_t* value) {
    uint64_t v = 0;
    for (size_t i = 0; i < digits.size(); ++i) {
        const uint64_t digit = static_cast<uint64_t>(digits[i] - '0');
        if (v > (std::numeric_limits<uint64_t>::max() - digit) / 10u) {
            return false;
        }
        v = v * 10u + digit;
    }
    *value = v;
    return true;
}

/// 十进制小数（component 的 period_ms / wcet_us），只接受非负、有限值。
bool ParseDouble(const std::string& text, double* value) {
    char* end = nullptr;
    const double parsed = std::strtod(text.c_str(), &end);
    if (end == text.c_str() || *end != '\0' || !std::isfinite(parsed) || parsed < 0.0) {
        return false;
    }
    *value = parsed;
    return true;
}

// ---------------------------------------------------------------- 语法分析

/// 递归下降解析 .kidl：
///
///   file      := package { decl }
///   package   := 'package' IDENT { '.' IDENT } ';'
///   decl      := struct | component | channel
///   struct    := 'struct' IDENT '{' { field } '}' [ ';' ]
///   field     := type [ '[' INT ']' ] IDENT ';'
///   component := 'component' IDENT '{' { comp_opt } '}' [ ';' ]
///   comp_opt  := ( 'period_ms' | 'wcet_us' ) ':' NUMBER ';'
///              | 'process' ':' IDENT ';'
///   channel   := 'channel' IDENT ':' IDENT '{' { chan_opt } '}' [ ';' ]
///   chan_opt  := 'payload' ':' INT ';'
///              | 'history' ':' INT ';'
///              | 'delivery' ':' ( 'latest' | 'queue' ) ';'
///              | 'publisher' ':' IDENT ';'
///              | 'subscribers' ':' '[' [ IDENT { ',' IDENT } ] ']' ';'
///
/// 结构体必须"先定义后使用"（与 gen_idl.cc 一致）：布局在解析期一次算完，不需要
/// 拓扑排序，也不接受前置声明与循环引用。channel 的线格式类型同理。component
/// 允许先引用后声明——解析完整个文件再统一解析名字，因为组件之间没有布局依赖。
class Parser {
public:
    Parser(const std::string& text, KidlFile* file) : text_(text), file_(file) {}

    bool Run(Diagnostic* diag) {
        if (!Tokenize(text_, &tokens_, diag)) {
            return false;
        }
        if (!ParsePackage(diag)) {
            return false;
        }
        while (Peek().kind != TokenKind::kEnd) {
            const Token& token = Peek();
            if (token.kind != TokenKind::kIdent) {
                return Fail(diag, token.line,
                            "顶层声明必须以 package / struct / component / channel 开头，实际是 '" +
                                DescribeToken(token) + "'");
            }
            if (token.text == "struct") {
                if (!ParseStruct(diag)) {
                    return false;
                }
            } else if (token.text == "component") {
                if (!ParseComponent(diag)) {
                    return false;
                }
            } else if (token.text == "channel") {
                if (!ParseChannel(diag)) {
                    return false;
                }
            } else if (token.text == "package") {
                return Fail(diag, token.line,
                            "package 只能声明一次（一个 .kidl 文件只描述一个 package）");
            } else {
                return Fail(diag, token.line,
                            "未知的顶层关键字 '" + token.text +
                                "'（支持 package / struct / component / channel）");
            }
        }
        if (file_->structs.empty()) {
            return Fail(diag, file_->package.line,
                        "package '" + file_->package.name + "' 里没有任何 struct（空 .kidl？）");
        }
        return ResolveReferences(diag);
    }

private:
    const Token& Peek() const { return tokens_[pos_ < tokens_.size() ? pos_ : tokens_.size() - 1]; }

    const Token& Advance() {
        const Token& token = Peek();
        if (pos_ < tokens_.size()) {
            ++pos_;
        }
        return token;
    }

    bool AcceptPunct(const char* text) {
        if (Peek().kind == TokenKind::kPunct && Peek().text == text) {
            Advance();
            return true;
        }
        return false;
    }

    bool Fail(Diagnostic* diag, uint32_t line, const std::string& message) {
        diag->line = line;
        diag->message = message;
        return false;
    }

    static std::string DescribeToken(const Token& token) {
        switch (token.kind) {
            case TokenKind::kIdent:
            case TokenKind::kNumber:
            case TokenKind::kPunct:
                return token.text;
            case TokenKind::kEnd:
                break;
        }
        return "<文件结尾>";
    }

    bool ParsePackage(Diagnostic* diag) {
        const Token& keyword = Peek();
        if (keyword.kind != TokenKind::kIdent || keyword.text != "package") {
            return Fail(diag, keyword.line,
                        "缺少 package 声明：文件的第一条声明必须是 'package <名字>;'"
                        "（例如 package robot.perception;）");
        }
        Advance();

        const Token& first = Peek();
        if (first.kind != TokenKind::kIdent) {
            return Fail(diag, first.line,
                        "package 后面必须是名字，实际是 '" + DescribeToken(first) + "'");
        }
        std::vector<std::string> segments;
        segments.push_back(first.text);
        Advance();
        while (AcceptPunct(".")) {
            const Token& segment = Peek();
            if (segment.kind != TokenKind::kIdent) {
                return Fail(diag, segment.line,
                            "package 的段名必须是标识符，实际是 '" + DescribeToken(segment) + "'");
            }
            segments.push_back(segment.text);
            Advance();
        }
        for (size_t i = 0; i < segments.size(); ++i) {
            if (IsCppKeyword(segments[i])) {
                return Fail(diag, first.line,
                            "package 段 '" + segments[i] + "' 是 C++ 关键字，无法映射成命名空间");
            }
            if (IsShadowedName(segments[i])) {
                return Fail(diag, first.line,
                            "package 段 '" + segments[i] +
                                "' 会与标准库 / Keel 的命名空间冲突（生成代码用 " + segments[i] +
                                ":: 引用依赖）");
            }
        }
        if (!AcceptPunct(";")) {
            return Fail(diag, Peek().line,
                        "package 声明缺少分号 ';'（实际是 '" + DescribeToken(Peek()) + "'）");
        }

        file_->package.segments = segments;
        file_->package.name = Join(segments, ".");
        file_->package.line = first.line;
        return true;
    }

    /// 类型名 -> TypeRef。只认内建类型和"已经定义完"的结构体。
    bool ResolveType(const Token& token, TypeRef* type, Diagnostic* diag) {
        for (size_t i = 0; i < kPrimitiveCount; ++i) {
            if (token.text == kPrimitives[i].schema_name) {
                type->is_primitive = true;
                type->index = i;
                return true;
            }
        }
        const size_t index = FindStructIndex(file_->structs, token.text);
        if (index != kNotFound) {
            type->is_primitive = false;
            type->index = index;
            return true;
        }
        std::string known;
        for (size_t i = 0; i < kPrimitiveCount; ++i) {
            if (!known.empty()) {
                known += ", ";
            }
            known += kPrimitives[i].schema_name;
        }
        return Fail(diag, token.line,
                    "未知类型 '" + token.text + "'（内建类型: " + known +
                        "；嵌套结构体必须先定义，不支持前置声明与循环引用");
    }

    /// channel 的线格式必须是已定义的 struct，不能是内建类型。
    bool ResolveChannelType(const Token& token, Diagnostic* diag) {
        const size_t index = FindStructIndex(file_->structs, token.text);
        if (index != kNotFound) {
            return true;
        }
        if (PrimitiveIndex(token.text.c_str()) < kPrimitiveCount) {
            return Fail(diag, token.line,
                        "channel 的线格式必须是 struct 类型（'" + token.text + "' 是内建类型）");
        }
        return Fail(diag, token.line,
                    "channel 的线格式类型 '" + token.text + "' 未定义（必须先写 struct " +
                        token.text + " { ... }，且放在 channel 之前）");
    }

    bool ParseStruct(Diagnostic* diag) {
        Advance();  // struct

        const Token& name_token = Peek();
        if (name_token.kind != TokenKind::kIdent) {
            return Fail(diag, name_token.line,
                        "struct 后面必须是类型名，实际是 '" + DescribeToken(name_token) + "'");
        }
        const std::string name = name_token.text;
        Advance();

        if (IsCppKeyword(name)) {
            return Fail(diag, name_token.line, "类型名 '" + name + "' 是 C++ 关键字");
        }
        if (IsShadowedName(name)) {
            return Fail(diag, name_token.line,
                        "类型名 '" + name + "' 会遮蔽生成代码里的 " + name + ":: 命名空间");
        }
        if (const char* conflict = ReservedTypeNameConflict(name)) {
            return Fail(diag, name_token.line, "类型名 '" + name + "' " + conflict);
        }
        for (size_t i = 0; i < kPrimitiveCount; ++i) {
            if (name == kPrimitives[i].schema_name) {
                return Fail(diag, name_token.line, "类型名 '" + name + "' 与内建类型重名");
            }
        }
        const size_t existing = FindStructIndex(file_->structs, name);
        if (existing != kNotFound) {
            return Fail(diag, name_token.line,
                        "重复定义类型 '" + name + "'（第一次定义在第 " +
                            std::to_string(file_->structs[existing].line) + " 行）");
        }
        if (!AcceptPunct("{")) {
            return Fail(diag, Peek().line, "类型 '" + name + "' 缺少 '{'");
        }

        StructDef def;
        def.name = name;
        def.line = name_token.line;

        while (!AcceptPunct("}")) {
            const Token& first = Peek();
            if (first.kind == TokenKind::kEnd) {
                return Fail(diag, first.line, "类型 '" + name + "' 缺少 '}'");
            }
            if (first.kind != TokenKind::kIdent) {
                return Fail(diag, first.line,
                            "字段声明必须以类型名开头，实际是 '" + DescribeToken(first) + "'");
            }

            Field field;
            field.line = first.line;
            if (first.text == "string") {
                field.is_string = true;
                field.type.is_primitive = true;
                field.type.index = PrimitiveIndex("uint8");
            } else if (!ResolveType(first, &field.type, diag)) {
                return false;
            }
            Advance();

            // 数组长度写在**类型**后面（float[360] ranges），与 .kidl 的书写形式一致，
            // 生成的结构体则转成 C++ 的 float ranges[360]。
            if (AcceptPunct("[")) {
                if (Peek().kind == TokenKind::kPunct && Peek().text == "<") {
                    Advance();
                    if (!AcceptPunct("=")) {
                        return Fail(diag, Peek().line, "变长上限要写成 [<=N]");
                    }
                    const Token& bound_token = Peek();
                    uint64_t bound = 0;
                    if (bound_token.kind != TokenKind::kNumber ||
                        !ParseDecimal(bound_token.text, &bound) || bound == 0) {
                        return Fail(diag, bound_token.line, "变长上限必须是 >= 1 的整数");
                    }
                    Advance();
                    if (!AcceptPunct("]")) {
                        return Fail(diag, Peek().line, "变长声明缺少 ']'");
                    }
                    field.bounded = true;
                    field.is_array = true;
                    field.array_len = bound;
                } else {
                const Token& length_token = Peek();
                if (length_token.kind == TokenKind::kPunct && length_token.text == "-") {
                    return Fail(diag, length_token.line, "数组长度不能为负");
                }
                if (length_token.kind != TokenKind::kNumber) {
                    return Fail(
                        diag, length_token.line,
                        "数组长度必须是十进制整数，实际是 '" + DescribeToken(length_token) + "'");
                }
                if (length_token.text.find('.') != std::string::npos) {
                    return Fail(diag, length_token.line,
                                "数组长度必须是整数，不能是小数 '" + length_token.text + "'");
                }
                uint64_t length = 0;
                if (!ParseDecimal(length_token.text, &length)) {
                    return Fail(diag, length_token.line,
                                "数组长度 '" + length_token.text + "' 超出 uint64 范围");
                }
                if (length == 0) {
                    return Fail(diag, length_token.line,
                                "数组长度必须 >= 1（零长度数组没有线格式）");
                }
                Advance();

                const uint64_t element_size = SizeOf(field.type, file_->structs);
                if (element_size != 0 &&
                    length > std::numeric_limits<uint32_t>::max() / element_size) {
                    return Fail(diag, length_token.line,
                                "数组太大：" + length_token.text + " * " +
                                    std::to_string(element_size) +
                                    " 字节超出 uint32_t 能表达的线格式上限");
                }
                field.array_len = length;
                field.is_array = true;

                if (!AcceptPunct("]")) {
                    return Fail(diag, Peek().line, "数组声明缺少 ']'");
                }
                }
            }

            const Token& field_name = Peek();
            if (field_name.kind != TokenKind::kIdent) {
                return Fail(diag, field_name.line,
                            "类型 '" + first.text + "' 后面必须是字段名，实际是 '" +
                                DescribeToken(field_name) + "'");
            }
            field.name = field_name.text;
            Advance();

            if (IsCppKeyword(field.name)) {
                return Fail(diag, field_name.line, "字段名 '" + field.name + "' 是 C++ 关键字");
            }
            if (Peek().kind == TokenKind::kPunct && Peek().text == "[") {
                Advance();
                if (!AcceptPunct("<") || !AcceptPunct("=")) {
                    return Fail(diag, Peek().line,
                                "字段名后面的数组只能是有上限变长：'" + field.name + "[<=N]'");
                }
                const Token& length_token = Peek();
                uint64_t length = 0;
                if (length_token.kind != TokenKind::kNumber ||
                    !ParseDecimal(length_token.text, &length) || length == 0) {
                    return Fail(diag, length_token.line, "变长上限必须是 >= 1 的整数");
                }
                Advance();
                if (!AcceptPunct("]")) {
                    return Fail(diag, Peek().line, "变长声明缺少 ']'");
                }
                field.bounded = true;
                field.is_array = true;
                field.array_len = length;
            }
            if (field.is_string && !field.bounded) {
                return Fail(diag, field.line, "string 必须写成 string name[<=N]");
            }
            for (size_t i = 0; i < def.fields.size(); ++i) {
                if (def.fields[i].name == field.name) {
                    return Fail(diag, field_name.line,
                                "类型 '" + name + "' 里字段名 '" + field.name +
                                    "' 重复（第一次出现在第 " + std::to_string(def.fields[i].line) +
                                    " 行）");
                }
            }

            if (!AcceptPunct(";")) {
                return Fail(diag, field.line,
                            "字段 '" + field.name + "' 后缺少分号 ';'（下一个记号是 '" +
                                DescribeToken(Peek()) + "'，在第 " + std::to_string(Peek().line) +
                                " 行）");
            }
            if (field.bounded) {
                Field count;
                count.name = field.name + "_count";
                count.type.is_primitive = true;
                count.type.index = PrimitiveIndex("uint32");
                count.line = field.line;
                def.fields.push_back(std::move(count));
            }
            def.fields.push_back(std::move(field));
        }
        AcceptPunct(";");  // '}' 后的分号可有可无

        if (def.fields.empty()) {
            return Fail(diag, def.line,
                        "类型 '" + name + "' 没有字段：空类型无法描述线格式（Validate 也会拒绝）");
        }
        if (!Layout(&def, diag)) {
            return false;
        }
        file_->structs.push_back(std::move(def));
        return true;
    }

    /// 按目标 ABI 排一遍布局，并把尾部对齐填充补成一个显式字段。
    bool Layout(StructDef* def, Diagnostic* diag) {
        uint64_t offset = 0;
        uint64_t align = 1;
        for (Field& field : def->fields) {
            const uint64_t field_align = AlignOf(field.type, file_->structs);
            const uint64_t element_size = SizeOf(field.type, file_->structs);
            const uint64_t field_size = element_size * field.array_len;
            if (field_align > align) {
                align = field_align;
            }
            offset = RoundUp(offset, field_align);
            if (offset + field_size > std::numeric_limits<uint32_t>::max()) {
                return Fail(diag, field.line,
                            "类型 '" + def->name + "' 超出 uint32_t 能表达的线格式上限");
            }
            field.offset = offset;
            field.size = field_size;
            offset += field_size;
        }

        const uint64_t total = RoundUp(offset, align);
        if (total > std::numeric_limits<uint32_t>::max()) {
            return Fail(diag, def->line, "类型 '" + def->name + "' 的 size 超出 uint32_t 上限");
        }
        def->align = align;
        def->size = total;
        def->tail_padding = total - offset;
        if (def->tail_padding == 0) {
            return true;
        }

        // 填充字段名字要避开已有字段名，否则生成的结构体重复定义成员。
        std::string padding_name = "tail_padding";
        int suffix = 1;
        while (HasField(*def, padding_name)) {
            padding_name = "tail_padding" + std::to_string(suffix);
            ++suffix;
        }

        Field padding;
        padding.name = padding_name;
        padding.type.is_primitive = true;
        padding.type.index = PrimitiveIndex("uint8");
        if (padding.type.index >= kPrimitiveCount) {
            return Fail(diag, def->line, "内部错误：内建类型表里找不到 uint8");
        }
        padding.array_len = def->tail_padding;
        padding.is_array = true;
        padding.line = def->line;
        padding.offset = offset;
        padding.size = def->tail_padding;
        padding.padding = true;
        def->fields.push_back(std::move(padding));
        return true;
    }

    static bool HasField(const StructDef& def, const std::string& name) {
        for (size_t i = 0; i < def.fields.size(); ++i) {
            if (def.fields[i].name == name) {
                return true;
            }
        }
        return false;
    }

    /// 读一个必须是非负整数的选项值，返回其 token（调用方决定怎么用）。
    bool ReadIntegerOption(const std::string& label, uint64_t* value, uint32_t* line,
                           Diagnostic* diag) {
        const Token& token = Peek();
        *line = token.line;
        if (token.kind == TokenKind::kPunct && token.text == "-") {
            return Fail(diag, token.line, label + " 不能为负");
        }
        if (token.kind != TokenKind::kNumber) {
            return Fail(diag, token.line,
                        label + " 必须是十进制整数，实际是 '" + DescribeToken(token) + "'");
        }
        if (token.text.find('.') != std::string::npos) {
            return Fail(diag, token.line, label + " 必须是整数，不能是小数 '" + token.text + "'");
        }
        if (!ParseDecimal(token.text, value)) {
            return Fail(diag, token.line, label + " '" + token.text + "' 超出 uint64 范围");
        }
        Advance();
        return true;
    }

    /// 读一个必须是非负小数的选项值，返回规范化后的 C++ 字面量文本。
    bool ReadNumberOption(const std::string& label, double* value, std::string* text,
                          Diagnostic* diag) {
        const Token& token = Peek();
        if (token.kind == TokenKind::kPunct && token.text == "-") {
            return Fail(diag, token.line, label + " 不能为负");
        }
        if (token.kind != TokenKind::kNumber) {
            return Fail(diag, token.line,
                        label + " 必须是十进制数，实际是 '" + DescribeToken(token) + "'");
        }
        if (!ParseDouble(token.text, value)) {
            return Fail(diag, token.line, label + " '" + token.text + "' 不是合法的非负数");
        }
        // 保留 .kidl 里的写法；没有小数点时补 ".0"，保证生成的是 double 字面量。
        *text = token.text;
        if (text->find('.') == std::string::npos) {
            *text += ".0";
        }
        Advance();
        return true;
    }

    bool ParseComponent(Diagnostic* diag) {
        Advance();  // component

        const Token& name_token = Peek();
        if (name_token.kind != TokenKind::kIdent) {
            return Fail(diag, name_token.line,
                        "component 后面必须是组件名，实际是 '" + DescribeToken(name_token) + "'");
        }
        const size_t existing = FindComponentIndex(file_->components, name_token.text);
        if (existing != kNotFound) {
            return Fail(diag, name_token.line,
                        "component '" + name_token.text + "' 重复定义（第一次在第 " +
                            std::to_string(file_->components[existing].line) + " 行）");
        }

        ComponentDecl component;
        component.name = name_token.text;
        component.line = name_token.line;
        Advance();

        if (!AcceptPunct("{")) {
            return Fail(diag, Peek().line,
                        "component '" + component.name + "' 缺少 '{'（写法：component " +
                            component.name + " { period_ms: 10; }）");
        }

        bool has_period = false;
        bool has_wcet = false;
        bool has_process = false;
        while (!AcceptPunct("}")) {
            const Token& key = Peek();
            if (key.kind == TokenKind::kEnd) {
                return Fail(diag, key.line, "component '" + component.name + "' 缺少 '}'");
            }
            if (key.kind != TokenKind::kIdent) {
                return Fail(diag, key.line,
                            "component 选项必须以选项名开头，实际是 '" + DescribeToken(key) +
                                "'（支持 period_ms / wcet_us / process）");
            }
            const std::string key_text = key.text;
            const uint32_t key_line = key.line;
            Advance();
            if (!AcceptPunct(":")) {
                return Fail(diag, Peek().line,
                            "component 选项 '" + key_text + "' 后面缺少 ':'（写法：" + key_text +
                                ": <值>;）");
            }

            if (key_text == "period_ms") {
                if (has_period) {
                    return Fail(diag, key_line,
                                "component '" + component.name + "' 的 period_ms 重复声明");
                }
                has_period = true;
                if (!ReadNumberOption("period_ms", &component.period_ms, &component.period_ms_text,
                                      diag)) {
                    return false;
                }
                if (!(component.period_ms > 0.0)) {
                    return Fail(diag, key_line,
                                "component '" + component.name +
                                    "' 的 period_ms 必须大于 0（deploy::Validate 会以 "
                                    "E_INVALID_TIMING 拒绝）");
                }
            } else if (key_text == "wcet_us") {
                if (has_wcet) {
                    return Fail(diag, key_line,
                                "component '" + component.name + "' 的 wcet_us 重复声明");
                }
                has_wcet = true;
                if (!ReadNumberOption("wcet_us", &component.wcet_us, &component.wcet_us_text,
                                      diag)) {
                    return false;
                }
            } else if (key_text == "process") {
                if (has_process) {
                    return Fail(diag, key_line,
                                "component '" + component.name + "' 的 process 重复声明");
                }
                has_process = true;
                const Token& value = Peek();
                if (value.kind != TokenKind::kIdent) {
                    return Fail(diag, value.line,
                                "process 必须是标识符，实际是 '" + DescribeToken(value) + "'");
                }
                component.process = value.text;
                Advance();
            } else {
                return Fail(diag, key_line,
                            "component '" + component.name + "' 的未知选项 '" + key_text +
                                "'（支持 period_ms / wcet_us / process）");
            }

            if (!AcceptPunct(";")) {
                return Fail(diag, key_line,
                            "component 选项 '" + key_text + "' 后缺少分号 ';'（下一个记号是 '" +
                                DescribeToken(Peek()) + "'，在第 " + std::to_string(Peek().line) +
                                " 行）");
            }
        }
        AcceptPunct(";");  // '}' 后的分号可有可无
        file_->components.push_back(std::move(component));
        return true;
    }

    bool ParseChannel(Diagnostic* diag) {
        Advance();  // channel

        const Token& name_token = Peek();
        if (name_token.kind != TokenKind::kIdent) {
            return Fail(diag, name_token.line,
                        "channel 后面必须是通道名，实际是 '" + DescribeToken(name_token) + "'");
        }
        for (size_t i = 0; i < file_->channels.size(); ++i) {
            if (file_->channels[i].name == name_token.text) {
                return Fail(diag, name_token.line,
                            "channel '" + name_token.text + "' 重复声明（第一次在第 " +
                                std::to_string(file_->channels[i].line) + " 行）");
            }
        }

        ChannelDecl channel;
        channel.name = name_token.text;
        channel.line = name_token.line;
        Advance();

        if (!AcceptPunct(":")) {
            return Fail(
                diag, Peek().line,
                "channel '" + channel.name + "' 缺少 ':'（写法：channel <名字> : <类型> { ... }）");
        }
        const Token& type_token = Peek();
        if (type_token.kind != TokenKind::kIdent) {
            return Fail(diag, type_token.line,
                        "channel '" + channel.name + "' 的线格式类型必须是标识符，实际是 '" +
                            DescribeToken(type_token) + "'");
        }
        if (!ResolveChannelType(type_token, diag)) {
            return false;
        }
        channel.type_name = type_token.text;
        Advance();

        if (!AcceptPunct("{")) {
            return Fail(diag, Peek().line,
                        "channel '" + channel.name + "' 缺少 '{'（写法：channel " + channel.name +
                            " : " + channel.type_name + " { ... }）");
        }

        bool has_payload = false;
        bool has_history = false;
        bool has_delivery = false;
        bool has_publisher = false;
        bool has_subscribers = false;
        while (!AcceptPunct("}")) {
            const Token& key = Peek();
            if (key.kind == TokenKind::kEnd) {
                return Fail(diag, key.line, "channel '" + channel.name + "' 缺少 '}'");
            }
            if (key.kind != TokenKind::kIdent) {
                return Fail(diag, key.line,
                            "channel 选项必须以选项名开头，实际是 '" + DescribeToken(key) +
                                "'（支持 payload / history / delivery / publisher / subscribers）");
            }
            const std::string key_text = key.text;
            const uint32_t key_line = key.line;
            Advance();
            if (!AcceptPunct(":")) {
                return Fail(diag, Peek().line,
                            "channel 选项 '" + key_text + "' 后面缺少 ':'（写法：" + key_text +
                                ": <值>;）");
            }

            if (key_text == "payload") {
                if (has_payload) {
                    return Fail(diag, key_line,
                                "channel '" + channel.name + "' 的 payload 重复声明");
                }
                has_payload = true;
                uint64_t value = 0;
                uint32_t value_line = 0;
                if (!ReadIntegerOption("payload", &value, &value_line, diag)) {
                    return false;
                }
                if (value == 0) {
                    return Fail(
                        diag, value_line,
                        "channel '" + channel.name +
                            "' 的 payload 不能为 0（deploy::Validate 会以 E_INVALID_PAYLOAD "
                            "拒绝）");
                }
                if (value > std::numeric_limits<uint32_t>::max()) {
                    return Fail(diag, value_line,
                                "channel '" + channel.name +
                                    "' 的 payload=" + std::to_string(value) +
                                    " 超出 uint32 上限（idl.h 的 TypeDesc.size 是 uint32_t）");
                }
                channel.has_payload = true;
                channel.payload = value;
                channel.payload_line = value_line;
            } else if (key_text == "history") {
                if (has_history) {
                    return Fail(diag, key_line,
                                "channel '" + channel.name + "' 的 history 重复声明");
                }
                has_history = true;
                uint32_t value_line = 0;
                if (!ReadIntegerOption("history", &channel.history, &value_line, diag)) {
                    return false;
                }
                if (channel.history == 0) {
                    return Fail(
                        diag, value_line,
                        "channel '" + channel.name + "' 的 history 不能为 0（至少要保留一帧）");
                }
            } else if (key_text == "delivery") {
                if (has_delivery) {
                    return Fail(diag, key_line,
                                "channel '" + channel.name + "' 的 delivery 重复声明");
                }
                has_delivery = true;
                const Token& value = Peek();
                if (value.kind != TokenKind::kIdent) {
                    return Fail(
                        diag, value.line,
                        "delivery 必须是 latest 或 queue，实际是 '" + DescribeToken(value) + "'");
                }
                if (value.text == "latest") {
                    channel.delivery = DeliveryMode::kLatest;
                } else if (value.text == "queue") {
                    channel.delivery = DeliveryMode::kQueue;
                } else {
                    return Fail(diag, value.line,
                                "未知的 delivery '" + value.text + "'（只支持 latest / queue）");
                }
                Advance();
            } else if (key_text == "publisher") {
                if (has_publisher) {
                    return Fail(diag, key_line,
                                "channel '" + channel.name + "' 的 publisher 重复声明");
                }
                has_publisher = true;
                const Token& value = Peek();
                if (value.kind != TokenKind::kIdent) {
                    return Fail(diag, value.line,
                                "publisher 必须是组件名，实际是 '" + DescribeToken(value) + "'");
                }
                channel.publisher = value.text;
                channel.publisher_line = value.line;
                Advance();
            } else if (key_text == "subscribers") {
                if (has_subscribers) {
                    return Fail(diag, key_line,
                                "channel '" + channel.name + "' 的 subscribers 重复声明");
                }
                has_subscribers = true;
                if (!AcceptPunct("[")) {
                    return Fail(diag, Peek().line,
                                "subscribers 必须是列表：subscribers: [组件名, ...];（实际是 '" +
                                    DescribeToken(Peek()) + "'）");
                }
                if (!AcceptPunct("]")) {
                    for (;;) {
                        const Token& value = Peek();
                        if (value.kind != TokenKind::kIdent) {
                            return Fail(diag, value.line,
                                        "subscribers 里必须是组件名，实际是 '" +
                                            DescribeToken(value) + "'");
                        }
                        for (size_t i = 0; i < channel.subscribers.size(); ++i) {
                            if (channel.subscribers[i] == value.text) {
                                return Fail(diag, value.line,
                                            "channel '" + channel.name +
                                                "' 的 subscribers 里组件 '" + value.text +
                                                "' 重复（第 " +
                                                std::to_string(channel.subscriber_lines[i]) +
                                                " 行已经写过）");
                            }
                        }
                        channel.subscribers.push_back(value.text);
                        channel.subscriber_lines.push_back(value.line);
                        Advance();
                        if (AcceptPunct("]")) {
                            break;
                        }
                        if (!AcceptPunct(",")) {
                            return Fail(diag, Peek().line,
                                        "subscribers 列表缺少 ',' 或 ']'，实际是 '" +
                                            DescribeToken(Peek()) + "'");
                        }
                        if (Peek().kind == TokenKind::kPunct && Peek().text == "]") {
                            return Fail(diag, Peek().line,
                                        "subscribers 列表里多了一个逗号（末尾不能有 ','）");
                        }
                    }
                }
            } else {
                return Fail(diag, key_line,
                            "channel '" + channel.name + "' 的未知选项 '" + key_text +
                                "'（支持 payload / history / delivery / publisher / subscribers）");
            }

            if (!AcceptPunct(";")) {
                return Fail(diag, key_line,
                            "channel 选项 '" + key_text + "' 后缺少分号 ';'（下一个记号是 '" +
                                DescribeToken(Peek()) + "'，在第 " + std::to_string(Peek().line) +
                                " 行）");
            }
        }
        AcceptPunct(";");  // '}' 后的分号可有可无

        if (!has_publisher) {
            return Fail(
                diag, channel.line,
                "channel '" + channel.name +
                    "' 没有 publisher：部署图需要知道谁发布这条通道（publisher: <组件名>;）");
        }
        file_->channels.push_back(std::move(channel));
        return true;
    }

    /// 解析完整个文件后统一检查 channel 引用的组件。
    bool ResolveReferences(Diagnostic* diag) {
        for (size_t i = 0; i < file_->channels.size(); ++i) {
            const ChannelDecl& channel = file_->channels[i];
            if (FindComponentIndex(file_->components, channel.publisher) == kNotFound) {
                return Fail(diag, channel.publisher_line,
                            "channel '" + channel.name + "' 的 publisher 组件 '" +
                                channel.publisher + "' 没有在 package '" + file_->package.name +
                                "' 里定义（同一 package 里写 component " + channel.publisher +
                                " { ... }）");
            }
            for (size_t j = 0; j < channel.subscribers.size(); ++j) {
                const std::string& name = channel.subscribers[j];
                if (FindComponentIndex(file_->components, name) == kNotFound) {
                    return Fail(diag, channel.subscriber_lines[j],
                                "channel '" + channel.name + "' 的 subscribers 引用了组件 '" +
                                    name + "'，但它没有在 package '" + file_->package.name +
                                    "' 里定义（subscribers 只能引用同一 package 的 component）");
                }
                if (name == channel.publisher) {
                    return Fail(diag, channel.subscriber_lines[j],
                                "组件 '" + name + "' 不能订阅自己发布的通道 '" + channel.name +
                                    "'（deploy::Validate 的调度环检查会以 E_CYCLE 拒绝自环）");
                }
            }
        }
        // 生成的 C++ 标识符由名字派生（k<Name>_decl / Make<Name>ChannelSpec /
        // Make<Name>Component）。只差首字母大小写的两个名字会派生出同一个标识符，
        // 生成物必然编不过；在生成期带行号拒绝，比让用户去读 C++ 的重定义错误强。
        for (size_t i = 0; i < file_->channels.size(); ++i) {
            for (size_t j = 0; j < i; ++j) {
                if (Capitalize(file_->channels[i].name) == Capitalize(file_->channels[j].name)) {
                    return Fail(diag, file_->channels[i].line,
                                "channel '" + file_->channels[i].name + "' 与 '" +
                                    file_->channels[j].name +
                                    "' 只差首字母大小写：两者会生成同一个 C++ 标识符 k" +
                                    Capitalize(file_->channels[i].name) + "_decl（第 " +
                                    std::to_string(file_->channels[j].line) + " 行已经用过）");
                }
            }
        }
        for (size_t i = 0; i < file_->components.size(); ++i) {
            for (size_t j = 0; j < i; ++j) {
                if (Capitalize(file_->components[i].name) ==
                    Capitalize(file_->components[j].name)) {
                    return Fail(diag, file_->components[i].line,
                                "component '" + file_->components[i].name + "' 与 '" +
                                    file_->components[j].name +
                                    "' 只差首字母大小写：两者会生成同一个 C++ 标识符 Make" +
                                    Capitalize(file_->components[i].name) + "Component（第 " +
                                    std::to_string(file_->components[j].line) + " 行已经用过）");
                }
            }
        }
        return true;
    }

    const std::string& text_;
    KidlFile* file_;
    std::vector<Token> tokens_;
    size_t pos_ = 0;
};

// ---------------------------------------------------------------- 代码生成

std::string Join(const std::vector<std::string>& parts, const char* separator) {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            out += separator;
        }
        out += parts[i];
    }
    return out;
}

std::string ToMacroCase(const std::string& text) {
    std::string out;
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c >= 'a' && c <= 'z') {
            out += static_cast<char>(c - 'a' + 'A');
        } else if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) {
            out += c;
        } else {
            out += '_';
        }
    }
    return out;
}

/// 标识符首字母大写：channel points -> kPoints_decl / MakePointsChannelSpec。
/// .kidl 里的名字按惯例是小写开头的（它们同时是通道名 / 组件名，直接进部署图），
/// 而 C++ 的常量与函数按惯例大写开头；生成器负责这一层转换，作者不用两份命名。
std::string Capitalize(const std::string& text) {
    std::string out = text;
    if (!out.empty() && out[0] >= 'a' && out[0] <= 'z') {
        out[0] = static_cast<char>(out[0] - 'a' + 'A');
    }
    return out;
}

void AddLine(std::string* out, const std::string& text = std::string()) {
    *out += text;
    *out += '\n';
}

std::string Hex64(uint64_t value) {
    char buffer[24];
    std::snprintf(buffer, sizeof(buffer), "0x%016llx", static_cast<unsigned long long>(value));
    return std::string(buffer);
}

std::string HexLiteral(uint64_t value) {
    return Hex64(value) + "ull";
}

/// 生成 C++ 字符串字面量（含引号）。名字都是标识符，这里只防手滑与奇怪的文件名。
std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '"' || c == '\\') {
            out += '\\';
            out += c;
        } else if (c == '\n') {
            out += "\\n";
        } else {
            out += c;
        }
    }
    out += '"';
    return out;
}

/// JSON 字符串字面量。.kidl 里的标识符不需要转义，但 source 是文件名，稳妥处理。
std::string JsonQuote(const std::string& text) {
    std::string out = "\"";
    for (size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char escape[8];
                    std::snprintf(escape, sizeof(escape), "\\u%04x", static_cast<unsigned>(c));
                    out += escape;
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    out += '"';
    return out;
}

std::string JoinedQuoted(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out += ", ";
        }
        out += Quote(items[i]);
    }
    return out;
}

std::string JoinedJson(const std::vector<std::string>& items) {
    std::string out;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            out += ", ";
        }
        out += JsonQuote(items[i]);
    }
    return out;
}

/// 文件头注释：只写"怎么重新生成"，不写时间戳 / 绝对路径，保证幂等。
/// --out-dir 写成 <目录> 占位符，所以生成物与输出目录无关。
void AddFileHeader(std::string* out, const std::string& source_file,
                   const std::vector<std::string>& ns, const std::vector<std::string>& detail) {
    AddLine(out, "// 由 tools/keel_gen.cc 从 " + source_file + " 生成，请勿手工修改。");
    AddLine(out, "//");
    AddLine(out, "// 重新生成：");
    AddLine(out, "//   keel-gen --input " + source_file + " --out-dir <目录> --namespace " +
                     Join(ns, "::"));
    AddLine(out, "//");
    for (size_t i = 0; i < detail.size(); ++i) {
        AddLine(out, "// " + detail[i]);
    }
    AddLine(out);
}

std::string GuardFor(const std::vector<std::string>& ns, const std::string& file_name) {
    return "KEEL_GEN_KIDL_" + ToMacroCase(Join(ns, "_") + "_" + file_name) + "_";
}

/// 每个 struct 一个头文件：结构体 + TypeName 特化 + 字段表 + TypeDesc + 布局钉子。
std::string BuildTypeHeader(const StructDef& def, const KidlFile& file,
                            const std::string& source_file, const std::vector<std::string>& ns) {
    const std::string ns_cxx = Join(ns, "::");
    const std::string file_name = def.name + "_gen.h";
    const std::string guard = GuardFor(ns, file_name);
    const std::string qualified = "::" + ns_cxx + "::" + def.name;
    const uint64_t layout_hash = HashLayout(def, file.structs);

    std::vector<std::string> detail;
    detail.push_back("本文件是 " + def.name + " 的类型定义：字段顺序与 .kidl 完全一致。");
    detail.push_back("尾部对齐填充已显式补成字段，因为 keel::idl::Validate 要求字段表恰好覆盖");
    detail.push_back("[0, sizeof)。");

    std::string out;
    AddFileHeader(&out, source_file, ns, detail);
    AddLine(&out, "#pragma once");
    AddLine(&out, "#ifndef " + guard);
    AddLine(&out, "#define " + guard);
    AddLine(&out);
    AddLine(&out, "#include <cstddef>");
    AddLine(&out, "#include <cstdint>");
    AddLine(&out, "#include <utility>");
    AddLine(&out);
    AddLine(&out, "#include \"keel/idl.h\"");

    // 嵌套类型要先完整定义，并且它的 TypeName 特化必须早于本类型的字段表。
    std::vector<std::string> dependencies;
    for (size_t i = 0; i < def.fields.size(); ++i) {
        const Field& field = def.fields[i];
        if (field.type.is_primitive) {
            continue;
        }
        const std::string& dependency = file.structs[field.type.index].name;
        bool seen = false;
        for (size_t j = 0; j < dependencies.size(); ++j) {
            if (dependencies[j] == dependency) {
                seen = true;
                break;
            }
        }
        if (!seen) {
            dependencies.push_back(dependency);
        }
    }
    if (!dependencies.empty()) {
        AddLine(&out);
        for (size_t i = 0; i < dependencies.size(); ++i) {
            AddLine(&out, "#include \"" + dependencies[i] + "_gen.h\"");
        }
    }
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 类型定义");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace " + ns_cxx + " {");
    AddLine(&out);

    AddLine(&out, "// " + def.name + "：.kidl 第 " + std::to_string(def.line) +
                      " 行；布局模型 size=" + std::to_string(def.size) +
                      " align=" + std::to_string(def.align) + "，尾部填充 " +
                      std::to_string(def.tail_padding) + " 字节。");
    AddLine(&out, "struct " + def.name + " {");
    for (size_t i = 0; i < def.fields.size(); ++i) {
        const Field& field = def.fields[i];
        std::string line = "    " + CppTypeName(field.type, file.structs) + " " + field.name;
        if (field.is_array) {
            line += "[" + std::to_string(field.array_len) + "]";
        }
        line += ";";
        if (field.padding) {
            line += "  // 尾部对齐填充：字段表必须覆盖到 sizeof";
        }
        AddLine(&out, line);
    }
    AddLine(&out, "};");
    AddLine(&out);
    AddLine(&out, "}  // namespace " + ns_cxx);
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 类型名注册：让嵌套字段的 type_name 显示结构体名，而不是默认的 \"pod\"。");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace keel::idl {");
    AddLine(&out);
    AddLine(&out, "template <>");
    AddLine(&out, "struct TypeName<" + qualified + "> {");
    AddLine(&out, "    static constexpr const char* value = " + Quote(def.name) + ";");
    AddLine(&out, "};");
    AddLine(&out);
    AddLine(&out, "}  // namespace keel::idl");
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 字段描述表 + 布局校验");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace " + ns_cxx + " {");
    AddLine(&out);

    const std::string field_count = std::to_string(def.fields.size());
    const std::string last_index = std::to_string(def.fields.size() - 1);

    AddLine(&out, "// " + def.name + " 的字段表（顺序与 .kidl 一致）。");
    AddLine(&out, "constexpr keel::idl::FieldDesc k" + def.name + "_fields[] = {");
    for (size_t i = 0; i < def.fields.size(); ++i) {
        AddLine(&out, "    KEEL_FIELD(" + def.name + ", " + def.fields[i].name + "),");
    }
    AddLine(&out, "};");
    AddLine(&out, "constexpr keel::idl::TypeDesc k" + def.name + "_desc =");
    AddLine(&out, "    keel::idl::MakeTypeDesc<" + def.name + ">(" + Quote(def.name) + ", k" +
                      def.name + "_fields, " + field_count + ");");
    AddLine(&out);
    AddLine(&out, "// 布局钉子：下面是生成器按目标 ABI 算出的值，编译器算不出同样的结果就编译");
    AddLine(&out, "// 失败——ABI 假设错了必须停在构建期，不能拖到部署校验甚至线上错位。");
    for (size_t i = 0; i < def.fields.size(); ++i) {
        const Field& field = def.fields[i];
        const std::string label = def.name + "." + field.name;
        AddLine(&out, "static_assert(offsetof(" + def.name + ", " + field.name +
                          ") == " + std::to_string(field.offset) + "u, " +
                          Quote(label + ": offset 与生成器布局模型不符") + ");");
        AddLine(&out, "static_assert(sizeof(std::declval<" + def.name + "&>()." + field.name +
                          ") == " + std::to_string(field.size) + "u, " +
                          Quote(label + ": size 与生成器布局模型不符") + ");");
    }
    AddLine(&out);
    AddLine(&out, "// 描述与类型本身自洽：size / align / 字段数 / 覆盖范围 / 零拷贝直读。");
    AddLine(&out, "static_assert(k" + def.name + "_desc.size == sizeof(" + def.name + "),");
    AddLine(&out, "              " +
                      Quote(def.name + ": TypeDesc.size 必须等于 sizeof(" + def.name + ")") + ");");
    AddLine(&out, "static_assert(k" + def.name + "_desc.align == alignof(" + def.name + "),");
    AddLine(&out, "              " +
                      Quote(def.name + ": TypeDesc.align 必须等于 alignof(" + def.name + ")") +
                      ");");
    AddLine(&out, "static_assert(k" + def.name + "_desc.field_count == " + field_count + "u,");
    AddLine(&out,
            "              " + Quote(def.name + ": 字段表条目数必须等于 " + field_count) + ");");
    AddLine(&out, "static_assert(k" + def.name + "_fields[" + last_index + "].offset + k" +
                      def.name + "_fields[" + last_index + "].size == sizeof(" + def.name + "),");
    AddLine(&out, "              " +
                      Quote(def.name + ": 字段表必须覆盖 [0, sizeof) 整个类型（尾部填充已补齐）") +
                      ");");
    AddLine(&out, "static_assert(keel::idl::IsZeroCopySafe<" + def.name + ">(),");
    AddLine(&out, "              " + Quote(def.name + ": 必须满足零拷贝直读") + ");");
    AddLine(&out);
    AddLine(&out, "// 生成器算出的 layout_hash 必须与 idl.h::MakeTypeDesc 实际算出的值一致：");
    AddLine(&out, "// manifest.json 里的哈希来自生成器的布局模型，这条断言把两份实现钉在一起。");
    AddLine(&out,
            "static_assert(k" + def.name + "_desc.layout_hash == " + HexLiteral(layout_hash) + ",");
    AddLine(&out, "              " +
                      Quote(def.name +
                            ": 生成器算出的 layout_hash 与 idl.h::HashLayout 不符（manifest.json "
                            "会因此过期）") +
                      ");");
    AddLine(&out);
    AddLine(&out, "}  // namespace " + ns_cxx);
    AddLine(&out);
    AddLine(&out, "#endif  // " + guard);
    return out;
}

/// 每条 channel：编译期 ChannelDecl + deploy::ChannelSpec 工厂。
std::string BuildChannelsHeader(const KidlFile& file, const std::string& source_file,
                                const std::vector<std::string>& ns) {
    const std::string ns_cxx = Join(ns, "::");
    const std::string guard = GuardFor(ns, "channels_gen.h");

    std::vector<std::string> detail;
    detail.push_back("每条 channel 一个 constexpr ChannelDecl + 一个 inline const ChannelSpec；");
    detail.push_back("后者派生自前者（ChannelSpec 含 std::string / std::vector，C++17 里不是");
    detail.push_back("字面类型，写不出 constexpr，见 docs/55-kidl.md）。");
    detail.push_back(
        "channel 的 payload 与 sizeof 的对应关系是编译期 static_assert：对不上就编译失败。");

    std::string out;
    AddFileHeader(&out, source_file, ns, detail);
    AddLine(&out, "#pragma once");
    AddLine(&out, "#ifndef " + guard);
    AddLine(&out, "#define " + guard);
    AddLine(&out);
    AddLine(&out, "#include <cstddef>");
    AddLine(&out);
    AddLine(&out, "#include \"keel/deployment.h\"");
    AddLine(&out, "#include \"keel/idl.h\"");

    // 只 include 真正被 channel 用到的类型头，顺序 = struct 声明顺序。
    for (size_t i = 0; i < file.structs.size(); ++i) {
        bool used = false;
        for (size_t j = 0; j < file.channels.size(); ++j) {
            if (file.channels[j].type_name == file.structs[i].name) {
                used = true;
                break;
            }
        }
        if (used) {
            AddLine(&out, "#include \"" + file.structs[i].name + "_gen.h\"");
        }
    }
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 通道声明");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace " + ns_cxx + " {");
    AddLine(&out, "namespace gen {");
    AddLine(&out);
    AddLine(&out, "/// 一条通道的编译期声明，字段与 keel::deploy::ChannelSpec 一一对应。");
    AddLine(&out, "struct ChannelDecl {");
    AddLine(&out, "    const char* name;                // 通道名");
    AddLine(&out, "    std::size_t payload_bytes;       // 槽位大小，必须等于 type->size");
    AddLine(&out, "    std::size_t history;             // 保留的历史深度");
    AddLine(&out, "    keel::deploy::Delivery delivery; // latest / queue");
    AddLine(&out, "    const char* publisher;           // 发布组件名");
    AddLine(&out, "    const char* const* subscribers;  // 订阅组件名数组（可为 nullptr）");
    AddLine(&out, "    std::size_t subscriber_count;    // 订阅者数量");
    AddLine(&out, "    const keel::idl::TypeDesc* type; // 线格式（布局哈希在里面）");
    AddLine(&out, "};");
    AddLine(&out);
    AddLine(&out, "/// 用 idl 的 TypeDesc 快照出部署层的 TypeId。");
    AddLine(&out, "inline keel::deploy::TypeId MakeTypeId(const keel::idl::TypeDesc& desc) {");
    AddLine(&out, "    return keel::deploy::TypeId{desc.layout_hash, desc.size, desc.name};");
    AddLine(&out, "}");
    AddLine(&out);

    for (size_t i = 0; i < file.channels.size(); ++i) {
        const ChannelDecl& channel = file.channels[i];
        const std::string prefix = "k" + Capitalize(channel.name);
        AddLine(&out, "// " + channel.name + "：.kidl 第 " + std::to_string(channel.line) +
                          " 行；线格式 " + channel.type_name + "。");
        if (!channel.subscribers.empty()) {
            AddLine(&out, "constexpr const char* " + prefix + "_subscribers[] = {" +
                              JoinedQuoted(channel.subscribers) + "};");
        }
        AddLine(&out, "constexpr ChannelDecl " + prefix + "_decl = {");
        AddLine(&out, "    " + Quote(channel.name) + ",");
        if (channel.has_payload) {
            AddLine(&out, "    " + std::to_string(channel.payload) + "ull,");
        } else {
            AddLine(&out,
                    "    sizeof(" + channel.type_name + "),  // payload 未声明：按 sizeof 填");
        }
        AddLine(&out, "    " + std::to_string(channel.history) + "ull,");
        AddLine(&out,
                "    keel::deploy::Delivery::" +
                    std::string(channel.delivery == DeliveryMode::kLatest ? "kLatest" : "kQueue") +
                    ",");
        AddLine(&out, "    " + Quote(channel.publisher) + ",");
        if (channel.subscribers.empty()) {
            AddLine(&out, "    nullptr,");
            AddLine(&out, "    0u,");
        } else {
            AddLine(&out, "    " + prefix + "_subscribers,");
            AddLine(&out, "    " + std::to_string(channel.subscribers.size()) + "u,");
        }
        AddLine(&out, "    &k" + channel.type_name + "_desc,");
        AddLine(&out, "};");
        AddLine(&out);

        if (channel.has_payload) {
            AddLine(&out,
                    "// payload 是槽位大小，必须等于线格式的实际字节数。对不上就让编译失败——");
            AddLine(&out, "// 这种错误不能拖到部署期（deploy::Validate 的 E_TYPE_SIZE_MISMATCH");
            AddLine(&out, "// 只是第二道门，而手工改出来的生成物连这道门都躲得过）。");
            AddLine(&out, "static_assert(sizeof(" + channel.type_name +
                              ") == " + std::to_string(channel.payload) + "u,");
            AddLine(&out, "              " +
                              Quote(source_file + ":" + std::to_string(channel.payload_line) +
                                    ": 通道 '" + channel.name + "' 的 payload=" +
                                    std::to_string(channel.payload) + " 与 sizeof(" +
                                    channel.type_name + ") 不一致：槽位大小必须等于线格式尺寸") +
                              ");");
            AddLine(&out);
        }

        AddLine(&out, "/// 由编译期声明构造 deploy::ChannelSpec（ChannelSpec 不是字面类型）。");
        AddLine(&out, "inline keel::deploy::ChannelSpec Make" + Capitalize(channel.name) +
                          "ChannelSpec() {");
        AddLine(&out, "    keel::deploy::ChannelSpec spec;");
        AddLine(&out, "    spec.name = " + prefix + "_decl.name;");
        AddLine(&out, "    spec.payload_bytes = " + prefix + "_decl.payload_bytes;");
        AddLine(&out, "    spec.history = " + prefix + "_decl.history;");
        AddLine(&out, "    spec.delivery = " + prefix + "_decl.delivery;");
        AddLine(&out, "    spec.subscribers = " + prefix + "_decl.subscriber_count;");
        AddLine(&out, "    spec.type = MakeTypeId(*" + prefix + "_decl.type);");
        bool variable = false;
        for (const StructDef& def : file.structs) {
            if (def.name != channel.type_name) {
                continue;
            }
            for (const Field& item : def.fields) {
                if (item.bounded) {
                    variable = true;
                }
            }
        }
        if (variable) {
            AddLine(&out, "    spec.header = true;");
            AddLine(&out, "    spec.variable = true;");
        }
        AddLine(&out, "    return spec;");
        AddLine(&out, "}");
        AddLine(&out);
        AddLine(&out, "/// 该通道的 deploy::ChannelSpec 常量。ChannelSpec 含 std::string /");
        AddLine(&out, "/// std::vector，C++17 里不是字面类型，所以只能 inline const（动态初始化");
        AddLine(&out, "/// 一次），写不出 constexpr；编译期可用的那份是 " + prefix + "_decl。");
        AddLine(&out, "/// 在别的全局对象的动态初始化里读它会有初始化顺序问题——那种场景请直接");
        AddLine(&out, "/// 调 Make" + Capitalize(channel.name) + "ChannelSpec()。");
        AddLine(&out, "inline const keel::deploy::ChannelSpec " + prefix + "_spec = Make" +
                          Capitalize(channel.name) + "ChannelSpec();");
        AddLine(&out);
    }

    AddLine(&out, "}  // namespace gen");
    AddLine(&out, "}  // namespace " + ns_cxx);
    AddLine(&out);
    AddLine(&out, "#endif  // " + guard);
    return out;
}

/// 整张图：组件 + 通道 -> deploy::GraphSpec。
std::string BuildGraphHeader(const KidlFile& file, const std::string& source_file,
                             const std::vector<std::string>& ns) {
    const std::string ns_cxx = Join(ns, "::");
    const std::string guard = GuardFor(ns, "graph_gen.h");

    std::vector<std::string> detail;
    detail.push_back("整张部署图：同一 package 的 channel 与 component 聚成一个");
    detail.push_back("keel::deploy::GraphSpec，可以直接交给 deploy::Validate 校验。");
    detail.push_back("组件的 inputs / outputs 与期望类型都由 channel 反推，不存在两处手写不一致。");

    std::string out;
    AddFileHeader(&out, source_file, ns, detail);
    AddLine(&out, "#pragma once");
    AddLine(&out, "#ifndef " + guard);
    AddLine(&out, "#define " + guard);
    AddLine(&out);
    AddLine(&out, "#include <string>");
    AddLine(&out, "#include <vector>");
    AddLine(&out);
    AddLine(&out, "#include \"channels_gen.h\"");
    AddLine(&out, "#include \"keel/deployment.h\"");
    AddLine(&out);
    AddLine(&out, "namespace " + ns_cxx + " {");
    AddLine(&out, "namespace gen {");
    AddLine(&out);
    AddLine(&out,
            "/// .kidl 的 package（与生成代码的 C++ 命名空间解耦：--namespace 可以覆盖后者）。");
    AddLine(&out, "inline constexpr const char* kPackageName = " + Quote(file.package.name) + ";");
    AddLine(&out);

    for (size_t i = 0; i < file.components.size(); ++i) {
        const ComponentDecl& component = file.components[i];
        std::vector<std::string> inputs;
        std::vector<std::string> outputs;
        std::vector<std::string> input_types;
        std::vector<std::string> output_types;
        for (size_t j = 0; j < file.channels.size(); ++j) {
            const ChannelDecl& channel = file.channels[j];
            if (channel.publisher == component.name) {
                outputs.push_back(channel.name);
                output_types.push_back(channel.type_name);
            }
            for (size_t k = 0; k < channel.subscribers.size(); ++k) {
                if (channel.subscribers[k] == component.name) {
                    inputs.push_back(channel.name);
                    input_types.push_back(channel.type_name);
                    break;
                }
            }
        }

        AddLine(&out, "// " + component.name + "：.kidl 第 " + std::to_string(component.line) +
                          " 行；period_ms=" + component.period_ms_text + "，wcet_us=" +
                          component.wcet_us_text + "，进程 " + component.process + "。");
        AddLine(&out, "inline keel::deploy::ComponentSpec Make" + Capitalize(component.name) +
                          "Component() {");
        AddLine(&out, "    keel::deploy::ComponentSpec component;");
        AddLine(&out, "    component.name = " + Quote(component.name) + ";");
        AddLine(&out, "    component.process = " + Quote(component.process) + ";");
        AddLine(&out, "    component.period_ms = " + component.period_ms_text + ";");
        AddLine(&out, "    component.wcet_us = " + component.wcet_us_text + ";");
        for (size_t j = 0; j < inputs.size(); ++j) {
            AddLine(&out, "    component.inputs.push_back(" + Quote(inputs[j]) + ");");
            AddLine(&out, "    component.input_types.emplace(" + Quote(inputs[j]) +
                              ", MakeTypeId(*k" + Capitalize(inputs[j]) + "_decl.type));");
        }
        for (size_t j = 0; j < outputs.size(); ++j) {
            AddLine(&out, "    component.outputs.push_back(" + Quote(outputs[j]) + ");");
            AddLine(&out, "    component.output_types.emplace(" + Quote(outputs[j]) +
                              ", MakeTypeId(*k" + Capitalize(outputs[j]) + "_decl.type));");
        }
        AddLine(&out, "    return component;");
        AddLine(&out, "}");
        AddLine(&out);
    }

    AddLine(&out, "/// 整张图的规格；每次调用返回一份新的 GraphSpec。");
    AddLine(&out, "inline keel::deploy::GraphSpec MakeGraphSpec() {");
    AddLine(&out, "    keel::deploy::GraphSpec graph;");
    if (!file.channels.empty()) {
        AddLine(&out, "    // 通道按 .kidl 的声明顺序加入，保证同一份 .kidl 生成的图逐字段相同。");
        for (size_t i = 0; i < file.channels.size(); ++i) {
            AddLine(&out, "    graph.channels.push_back(Make" + Capitalize(file.channels[i].name) +
                              "ChannelSpec());");
        }
    }
    if (!file.components.empty()) {
        AddLine(&out, "    // 组件按 .kidl 的声明顺序加入。");
        for (size_t i = 0; i < file.components.size(); ++i) {
            AddLine(&out, "    graph.components.push_back(Make" +
                              Capitalize(file.components[i].name) + "Component());");
        }
    }
    AddLine(&out, "    return graph;");
    AddLine(&out, "}");
    AddLine(&out);
    AddLine(&out, "/// 整张图的常量形式。GraphSpec 含 std::vector / std::string，C++17 里不是");
    AddLine(&out, "/// 字面类型，所以这里只能是 inline const（动态初始化一次），不是 constexpr；");
    AddLine(&out,
            "/// 需要在别的全局对象的动态初始化里用它时，直接调 MakeGraphSpec() 避开初始化顺序。");
    AddLine(&out, "inline const keel::deploy::GraphSpec kGraphSpec = MakeGraphSpec();");
    AddLine(&out);
    AddLine(&out, "}  // namespace gen");
    AddLine(&out, "}  // namespace " + ns_cxx);
    AddLine(&out);
    AddLine(&out, "#endif  // " + guard);
    return out;
}

/// manifest.json：类型名 -> { size, align, layout_hash }，另外附上通道与组件，
/// 方便下游工具在不编译 C++ 的情况下知道部署图的形状。成员按字母序、类型按声明序，
/// 同一份 .kidl 的输出逐字节相同。
std::string BuildManifest(const KidlFile& file, const std::string& source_file,
                          const std::vector<std::string>& ns) {
    std::string out;
    AddLine(&out, "{");
    AddLine(&out, "  \"format\": \"keel.kidl.manifest.v1\",");
    AddLine(&out, "  \"package\": " + JsonQuote(file.package.name) + ",");
    AddLine(&out, "  \"namespace\": " + JsonQuote(Join(ns, "::")) + ",");
    AddLine(&out, "  \"source\": " + JsonQuote(source_file) + ",");

    AddLine(&out, "  \"types\": {");
    for (size_t i = 0; i < file.structs.size(); ++i) {
        const StructDef& def = file.structs[i];
        AddLine(&out, "    " + JsonQuote(def.name) + ": {");
        AddLine(&out, "      \"align\": " + std::to_string(def.align) + ",");
        AddLine(&out, "      \"layout_hash\": \"" + Hex64(HashLayout(def, file.structs)) + "\",");
        AddLine(&out, "      \"size\": " + std::to_string(def.size) + ",");
        AddLine(&out, "      \"fields\": [");
        bool first_field = true;
        for (const Field& field : def.fields) {
            if (field.padding) {
                continue;
            }
            AddLine(&out, std::string(first_field ? "" : ",") + "        {\"name\": " +
                              JsonQuote(field.name) + ", \"offset\": " + std::to_string(field.offset) +
                              ", \"size\": " + std::to_string(field.size) + ", \"type\": " +
                              JsonQuote(FieldTypeName(field.type, file.structs)) + "}");
            first_field = false;
        }
        AddLine(&out, "      ]");
        AddLine(&out, "    }" + std::string(i + 1 == file.structs.size() ? "" : ","));
    }
    AddLine(&out, "  },");

    AddLine(&out, "  \"channels\": {");
    for (size_t i = 0; i < file.channels.size(); ++i) {
        const ChannelDecl& channel = file.channels[i];
        uint64_t payload = channel.payload;
        if (!channel.has_payload) {
            const size_t index = FindStructIndex(file.structs, channel.type_name);
            payload = index == kNotFound ? 0 : file.structs[index].size;
        }
        AddLine(&out, "    " + JsonQuote(channel.name) + ": {");
        AddLine(&out,
                "      \"delivery\": " +
                    JsonQuote(channel.delivery == DeliveryMode::kLatest ? "latest" : "queue") +
                    ",");
        AddLine(&out, "      \"history\": " + std::to_string(channel.history) + ",");
        AddLine(&out, "      \"payload\": " + std::to_string(payload) + ",");
        AddLine(&out, "      \"publisher\": " + JsonQuote(channel.publisher) + ",");
        AddLine(&out, "      \"subscribers\": [" + JoinedJson(channel.subscribers) + "],");
        AddLine(&out, "      \"type\": " + JsonQuote(channel.type_name));
        AddLine(&out, "    }" + std::string(i + 1 == file.channels.size() ? "" : ","));
    }
    AddLine(&out, "  },");

    AddLine(&out, "  \"components\": {");
    for (size_t i = 0; i < file.components.size(); ++i) {
        const ComponentDecl& component = file.components[i];
        AddLine(&out, "    " + JsonQuote(component.name) + ": {");
        AddLine(&out, "      \"period_ms\": " + component.period_ms_text + ",");
        AddLine(&out, "      \"process\": " + JsonQuote(component.process) + ",");
        AddLine(&out, "      \"wcet_us\": " + component.wcet_us_text);
        AddLine(&out, "    }" + std::string(i + 1 == file.components.size() ? "" : ","));
    }
    AddLine(&out, "  }");
    AddLine(&out, "}");
    return out;
}

// ---------------------------------------------------------------- 命令行

void PrintUsage(std::FILE* stream) {
    std::fputs(
        "keel-gen —— Keel .kidl 代码生成器：.kidl -> C++ 类型 + 通道 + 部署图 + manifest\n"
        "\n"
        "用法：\n"
        "  keel-gen --input <文件.kidl> --out-dir <目录> [--namespace <名字>]\n"
        "\n"
        "参数：\n"
        "  --input <路径>     输入 .kidl（UTF-8，可带 BOM，// 与 /* */ 注释）\n"
        "  --out-dir <目录>   输出目录；不存在会自动创建\n"
        "  --namespace <名字> C++ 命名空间，支持 'a.b' / 'a::b' 多级；默认由 package 推导\n"
        "  --check-compat <旧 manifest>  只允许尾部追加字段；插字段或改偏移则失败\n"
        "  --reflect          额外写出 reflect.json（类型名、哈希、字段偏移）\n"
        "  --aot              额外写出 aot_graph.cc（静态装配单元）\n"
        "  --rust             额外写出 layout.rs（布局常量）\n"
        "  --graph <拓扑.yaml> --deploy <部署.yaml> --emit-bin <文件>\n"
        "                     把图和部署合成 KEELBIN2，不解析进正在跑的进程\n"
        "  -h, --help         打印本帮助\n"
        "\n"
        ".kidl 语法（摘要）：\n"
        "  package robot.perception;\n"
        "  struct Pose { double x; double y; uint32 flags; };\n"
        "  component detector { period_ms: 10; wcet_us: 200; process: perception; };\n"
        "  channel points : Scan {\n"
        "    payload: 1488;            // 必须等于 sizeof(Scan)，否则编译失败\n"
        "    history: 8;\n"
        "    delivery: latest;         // latest | queue\n"
        "    publisher: detector;\n"
        "    subscribers: [planner, recorder];\n"
        "  };\n"
        "  类型：bool int8 int16 int32 int64 uint8 uint16 uint32 uint64 float double\n"
        "        + 已定义的 struct + 定长数组 T[N]\n"
        "\n"
        "生成物：<Type>_gen.h、channels_gen.h、graph_gen.h、manifest.json\n"
        "\n"
        "退出码：0 成功；1 .kidl 有错（错误带 <文件>:<行>: 前缀）；2 参数 / IO 错误\n",
        stream);
}

/// 解析一个 "--flag value" 或 "--flag=value" 形式的参数。
bool ReadOptionValue(const std::string& name, const std::string& inline_value, int argc,
                     char** argv, int* index, std::string* value, std::string* error) {
    if (!inline_value.empty()) {
        *value = inline_value;
        return true;
    }
    if (*index + 1 >= argc) {
        *error = name + " 缺少取值";
        return false;
    }
    ++(*index);
    *value = argv[*index];
    return true;
}

bool ParseArgs(int argc, char** argv, Options* options, std::string* error) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            options->help = true;
            return true;
        }
        const size_t equals = arg.find('=');
        const std::string name = equals == std::string::npos ? arg : arg.substr(0, equals);
        const std::string inline_value =
            equals == std::string::npos ? std::string() : arg.substr(equals + 1);

        std::string* target = nullptr;
        if (name == "--input") {
            target = &options->input;
        } else if (name == "--out-dir") {
            target = &options->out_dir;
        } else if (name == "--namespace") {
            target = &options->ns;
        } else if (name == "--check-compat") {
            target = &options->check_compat;
        } else if (name == "--reflect") {
            options->reflect = true;
            continue;
        } else if (name == "--aot") {
            options->aot = true;
            continue;
        } else if (name == "--rust") {
            options->rust = true;
            continue;
        } else if (name == "--graph") {
            target = &options->graph_yaml;
        } else if (name == "--deploy") {
            target = &options->deploy_yaml;
        } else if (name == "--emit-bin") {
            target = &options->emit_bin;
        } else {
            *error = "未知参数 '" + arg + "'";
            return false;
        }
        if (!ReadOptionValue(name, inline_value, argc, argv, &i, target, error)) {
            return false;
        }
    }
    if (!options->emit_bin.empty()) {
        if (options->graph_yaml.empty() || options->deploy_yaml.empty()) {
            *error = "合成二进制需要 --graph 和 --deploy";
            return false;
        }
        const auto ends = [](const std::string& path, const char* suffix) {
            const size_t n = std::strlen(suffix);
            return path.size() >= n && path.compare(path.size() - n, n, suffix) == 0;
        };
        if (!ends(options->graph_yaml, ".kgraph.yaml") || !ends(options->deploy_yaml, ".kdep.yaml")) {
            *error = "拓扑文件要以 .kgraph.yaml 结尾，部署文件要以 .kdep.yaml 结尾";
            return false;
        }
        return true;
    }
    if (options->input.empty()) {
        *error = "必须指定 --input";
        return false;
    }
    if (options->out_dir.empty()) {
        *error = "必须指定 --out-dir";
        return false;
    }
    return true;
}

bool ParseNamespace(const std::string& text, std::vector<std::string>* ns, std::string* error) {
    ns->clear();
    std::string normalized;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == ':' && i + 1 < text.size() && text[i + 1] == ':') {
            normalized += '.';
            ++i;
        } else {
            normalized += text[i];
        }
    }

    std::string current;
    for (size_t i = 0; i <= normalized.size(); ++i) {
        if (i == normalized.size() || normalized[i] == '.') {
            if (current.empty()) {
                *error = "命名空间 '" + text + "' 里有空段（检查多余的 '.' 或 '::'）";
                return false;
            }
            if (!IsIdentifier(current)) {
                *error = "命名空间段 '" + current + "' 不是合法的 C++ 标识符";
                return false;
            }
            if (IsCppKeyword(current)) {
                *error = "命名空间段 '" + current + "' 是 C++ 关键字";
                return false;
            }
            if (IsShadowedName(current)) {
                *error = "命名空间段 '" + current + "' 会与标准库 / Keel 的命名空间冲突";
                return false;
            }
            ns->push_back(current);
            current.clear();
        } else {
            current += normalized[i];
        }
    }
    if (ns->empty()) {
        *error = "命名空间不能为空";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 文件读写

bool ReadFile(const std::string& path, std::string* text, std::string* error) {
    std::ifstream in(path.c_str(), std::ios::in | std::ios::binary);
    if (!in) {
        *error = "打不开 .kidl 文件 '" + path + "'";
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (in.bad()) {
        *error = "读取 .kidl 文件 '" + path + "' 失败";
        return false;
    }
    *text = buffer.str();
    return true;
}

/// 去掉 UTF-8 BOM：有的编辑器「另存为 UTF-8」时会加上 BOM。
void StripBom(std::string* text) {
    if (text->size() >= 3 && static_cast<unsigned char>((*text)[0]) == 0xEF &&
        static_cast<unsigned char>((*text)[1]) == 0xBB &&
        static_cast<unsigned char>((*text)[2]) == 0xBF) {
        text->erase(0, 3);
    }
}

bool WriteFile(const std::filesystem::path& path, const std::string& content, std::string* error) {
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            *error = "创建目录 '" + parent.string() + "' 失败: " + ec.message();
            return false;
        }
    }

    // 二进制模式：行尾保持 LF，不随平台变成 CRLF，输出才能逐字节复现。
    std::ofstream out(path.string().c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out) {
        *error = "无法写入 '" + path.string() + "'";
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
        *error = "写入 '" + path.string() + "' 失败（磁盘满 / 只读？）";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 主流程

uint64_t ParseHex64(const std::string& text) {
    uint64_t value = 0;
    for (char ch : text) {
        value <<= 4;
        if (ch >= '0' && ch <= '9') {
            value |= static_cast<uint64_t>(ch - '0');
        } else if (ch >= 'a' && ch <= 'f') {
            value |= static_cast<uint64_t>(ch - 'a' + 10);
        } else if (ch >= 'A' && ch <= 'F') {
            value |= static_cast<uint64_t>(ch - 'A' + 10);
        }
    }
    return value;
}

bool LoadOldType(const std::string& text, const std::string& name, keel::TypeLayout* out) {
    const std::string key = "\"" + name + "\"";
    const size_t at = text.find(key);
    if (at == std::string::npos) {
        return false;
    }
    const size_t open = text.find('{', at);
    if (open == std::string::npos) {
        return false;
    }
    int depth = 0;
    size_t end = open;
    for (; end < text.size(); ++end) {
        if (text[end] == '{') {
            ++depth;
        } else if (text[end] == '}') {
            --depth;
            if (depth == 0) {
                break;
            }
        }
    }
    const std::string block = text.substr(open, end - open + 1);
    out->name = name;
    const auto hash_key = block.find("\"layout_hash\"");
    if (hash_key != std::string::npos) {
        const size_t quote = block.find('"', block.find(':', hash_key) + 1);
        const size_t quote_end = block.find('"', quote + 1);
        if (quote != std::string::npos && quote_end != std::string::npos) {
            out->layout_hash = ParseHex64(block.substr(quote + 1, quote_end - quote - 1));
        }
    }
    const auto size_key = block.find("\"size\"");
    if (size_key != std::string::npos) {
        out->size = static_cast<uint64_t>(std::strtoull(block.c_str() + block.find(':', size_key) + 1,
                                                        nullptr, 10));
    }
    const auto fields_key = block.find("\"fields\"");
    if (fields_key == std::string::npos) {
        return true;
    }
    size_t cursor = fields_key;
    while ((cursor = block.find("\"name\"", cursor + 1)) != std::string::npos) {
        keel::FieldLayout field;
        const size_t q1 = block.find('"', block.find(':', cursor) + 1);
        const size_t q2 = block.find('"', q1 + 1);
        if (q1 == std::string::npos || q2 == std::string::npos) {
            break;
        }
        field.name = block.substr(q1 + 1, q2 - q1 - 1);
        const size_t offset_key = block.find("\"offset\"", q2);
        const size_t size_field = block.find("\"size\"", offset_key);
        if (offset_key == std::string::npos || size_field == std::string::npos) {
            break;
        }
        field.offset = static_cast<uint64_t>(
            std::strtoull(block.c_str() + block.find(':', offset_key) + 1, nullptr, 10));
        field.size = static_cast<uint64_t>(
            std::strtoull(block.c_str() + block.find(':', size_field) + 1, nullptr, 10));
        out->fields.push_back(std::move(field));
        cursor = size_field;
    }
    return true;
}

keel::TypeLayout LayoutOf(const StructDef& def, const std::vector<StructDef>& structs) {
    keel::TypeLayout layout;
    layout.name = def.name;
    layout.size = def.size;
    layout.layout_hash = HashLayout(def, structs);
    for (const Field& field : def.fields) {
        if (field.padding) {
            continue;
        }
        layout.fields.push_back(keel::FieldLayout{field.name, field.offset, field.size});
    }
    return layout;
}

int Run(int argc, char** argv) {
    Options options;
    std::string error;
    if (!ParseArgs(argc, argv, &options, &error)) {
        std::fprintf(stderr, "%s: %s\n\n", kTool, error.c_str());
        PrintUsage(stderr);
        return kExitUsage;
    }
    if (options.help) {
        PrintUsage(stdout);
        return kExitOk;
    }
    if (!options.emit_bin.empty()) {
        std::string graph_text;
        std::string deploy_text;
        if (!ReadFile(options.graph_yaml, &graph_text, &error) ||
            !ReadFile(options.deploy_yaml, &deploy_text, &error)) {
            std::fprintf(stderr, "%s: %s\n", kTool, error.c_str());
            return kExitUsage;
        }
        const keel::yaml::DeploymentResult graph = keel::yaml::ParseDeployment(graph_text);
        const keel::yaml::DeploymentResult deploy = keel::yaml::ParseDeployment(deploy_text);
        if (!graph.ok || !deploy.ok) {
            std::fprintf(stderr, "%s: 图或部署解析失败\n", kTool);
            return kExitKidl;
        }
        const keel::deploy::GraphSpec merged =
            keel::MergeGraphDeploy(graph.deployment.graph, deploy.deployment.graph);
        std::vector<uint8_t> bytes;
        if (!keel::SaveGraph(merged, &bytes)) return kExitUsage;
        std::ofstream out(options.emit_bin, std::ios::binary);
        if (!out) return kExitUsage;
        out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
        return out ? kExitOk : kExitUsage;
    }

    std::string text;
    if (!ReadFile(options.input, &text, &error)) {
        std::fprintf(stderr, "%s: %s\n", kTool, error.c_str());
        return kExitUsage;
    }
    StripBom(&text);

    KidlFile file;
    Diagnostic diag;
    Parser parser(text, &file);
    if (!parser.Run(&diag)) {
        std::fprintf(stderr, "%s: %s:%u: 错误: %s\n", kTool, options.input.c_str(),
                     static_cast<unsigned>(diag.line), diag.message.c_str());
        return kExitKidl;
    }

    // C++ 命名空间：--namespace 优先，否则由 package 推导。
    std::vector<std::string> ns;
    if (!options.ns.empty()) {
        if (!ParseNamespace(options.ns, &ns, &error)) {
            std::fprintf(stderr, "%s: %s\n", kTool, error.c_str());
            return kExitUsage;
        }
    } else {
        ns = file.package.segments;
    }

    const std::string source_file = std::filesystem::path(options.input).filename().string();

    // 全部在内存里生成完再落盘：解析失败绝不留下半成品。
    std::vector<std::pair<std::string, std::string>> outputs;
    for (size_t i = 0; i < file.structs.size(); ++i) {
        outputs.push_back({file.structs[i].name + "_gen.h",
                           BuildTypeHeader(file.structs[i], file, source_file, ns)});
    }
    outputs.push_back({"channels_gen.h", BuildChannelsHeader(file, source_file, ns)});
    outputs.push_back({"graph_gen.h", BuildGraphHeader(file, source_file, ns)});
    const std::string manifest = BuildManifest(file, source_file, ns);
    outputs.push_back({"manifest.json", manifest});
    if (options.reflect) {
        outputs.push_back({"reflect.json", manifest});
    }
    if (options.aot) {
        std::string aot = "// 由 keel-gen --aot 生成。静态装配单元，运行时路径仍保留。\n";
        aot += "#include \"graph_gen.h\"\n";
        aot += "namespace {\n";
        for (size_t i = 0; i < file.channels.size(); ++i) {
            aot += "constexpr const char* kAotChannel" + std::to_string(i) + " = \"" +
                   file.channels[i].name + "\";\n";
        }
        aot += "}  // namespace\n";
        aot += "extern \"C\" const keel::deploy::GraphSpec* keel_aot_graph() {\n";
        aot += "  static const keel::deploy::GraphSpec graph = MakeGraphSpec();\n";
        aot += "  (void)kAotChannel0;\n";
        aot += "  return &graph;\n}\n";
        if (file.channels.empty()) {
            aot = "// 由 keel-gen --aot 生成。静态装配单元，运行时路径仍保留。\n";
            aot += "#include \"graph_gen.h\"\n";
            aot += "extern \"C\" const keel::deploy::GraphSpec* keel_aot_graph() {\n";
            aot += "  static const keel::deploy::GraphSpec graph = MakeGraphSpec();\n";
            aot += "  return &graph;\n}\n";
        }
        outputs.push_back({"aot_graph.cc", aot});
    }
    if (options.rust) {
        std::string rust = "// 由 keel-gen --rust 生成。\n";
        for (const StructDef& def : file.structs) {
            rust += "pub const " + def.name + "_SIZE: usize = " + std::to_string(def.size) + ";\n";
        }
        outputs.push_back({"layout.rs", rust});
    }
    if (!options.check_compat.empty()) {
        std::string old_text;
        if (!ReadFile(options.check_compat, &old_text, &error)) {
            std::fprintf(stderr, "%s: %s\n", kTool, error.c_str());
            return kExitUsage;
        }
        for (const StructDef& def : file.structs) {
            keel::TypeLayout older;
            if (!LoadOldType(old_text, def.name, &older)) {
                std::fprintf(stderr, "%s: 旧 manifest 里没有类型 %s\n", kTool, def.name.c_str());
                return kExitKidl;
            }
            std::string why;
            if (!keel::AppendOnlyCompatible(older, LayoutOf(def, file.structs), &why)) {
                std::fprintf(stderr, "%s: %s: %s\n", kTool, def.name.c_str(), why.c_str());
                return kExitKidl;
            }
        }
    }

    const std::filesystem::path out_dir(options.out_dir);
    for (size_t i = 0; i < outputs.size(); ++i) {
        if (!WriteFile(out_dir / outputs[i].first, outputs[i].second, &error)) {
            std::fprintf(stderr, "%s: %s\n", kTool, error.c_str());
            return kExitUsage;
        }
    }

    std::printf("%s: %s -> %s（%s 个类型、%s 个组件、%s 条通道，namespace %s，%s 个文件）\n", kTool,
                options.input.c_str(), options.out_dir.c_str(),
                std::to_string(file.structs.size()).c_str(),
                std::to_string(file.components.size()).c_str(),
                std::to_string(file.channels.size()).c_str(), Join(ns, "::").c_str(),
                std::to_string(outputs.size()).c_str());
    return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return Run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "%s: 内部错误: %s\n", kTool, e.what());
        return kExitUsage;
    } catch (...) {
        std::fprintf(stderr, "%s: 内部错误（未知异常）\n", kTool);
        return kExitUsage;
    }
}
