// Keel IDL 生成器：从一份极简 schema 生成 C++ 结构体 + keel::idl 字段描述表。
//
// 为什么需要它：keel/idl.h 要求每个线格式类型手写一份 FieldDesc 表，并且
// TypeDesc.size == sizeof(T)、字段恰好覆盖 [0, sizeof)、layout_hash 与字段表一致。
// 手写这些表既枯燥又容易漏改——加一个字段忘了进表，Validate 只会在部署时拒绝，
// 或者更糟：字段表少覆盖几个字节，但 offset / size 全都"看起来对"。生成器把
// 结构体定义和字段表从同一份 schema 一次性产出，两边不可能不一致。
//
// 每个 struct 生成四样东西：
//   1. struct 定义（字段顺序与 schema 完全一致）
//   2. constexpr keel::idl::FieldDesc k<Name>_fields[]（KEEL_FIELD 逐字段展开，
//      offset / size / type_name 全部由编译器算，生成器不猜）
//   3. constexpr keel::idl::TypeDesc k<Name>_desc（MakeTypeDesc<Name>，
//      size / align / layout_hash 由编译器与字段表算出）
//   4. static_assert 钉子：逐字段的 offsetof / sizeof、TypeDesc 与 sizeof 的一致性、
//      字段表覆盖到 sizeof、IsZeroCopySafe
//
// 关键设计：尾部填充必须显式声明成字段。
//   Validate 要求 max(offset + size) == TypeDesc::size，即字段表要覆盖到结构体的
//   最后一个字节。而 ABI 会在结构体尾部补对齐填充，这部分不属于任何字段——所以
//   "字段按 schema 原样生成"的结构体几乎必然过不了 Validate（schema 不可能预知
//   ABI 的填充量）。生成器因此自己按目标 ABI 算一遍布局，把尾部填充显式生成成
//   std::uint8_t <名字>[N] 字段并放进字段表。算错会怎样？每个字段都有一对
//   static_assert（offsetof / sizeof 对模型值），模型与编译器不一致就是编译错误：
//   错误停在构建期，不会变成线上错位。中间填充（字段之间）不需要显式声明，
//   Validate 允许空洞，只禁止"未描述的尾巴"。
//
// 幂等：输出不写时间戳、不写绝对路径、行尾统一 LF、类型顺序 = schema 顺序、
//   所有名字都由 schema 推导。同一份 schema 重复生成，输出逐字节相同
//   （tests/gen_idl_test.sh 用文件哈希比对验证）。
//
// 线格式注意事项（生成器只管布局，不管语义）：
//   * bool 的取值规范化与填充没有跨编译器保证（见 idl.h 的线格式规矩），
//     schema 里用了 bool 会得到一条 warning，建议改用 uint8。
//   * 数组是定长的，长度是类型布局的一部分：把 float[360] 改成 float[720]
//     等于换了一个类型，layout_hash 会变——这是刻意的，零拷贝直读不做兼容层。
//
// 退出码：0 成功；1 schema 有错（stderr 带 <文件>:<行>:）；2 参数 / 文件 IO 错误。

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <limits>
#include <sstream>
#include <string>
#include <vector>

namespace {

constexpr int kExitOk = 0;
constexpr int kExitSchema = 1;
constexpr int kExitUsage = 2;

// ---------------------------------------------------------------- 诊断与选项

/// 单条诊断。schema 报错必须带行号，否则等于没报。
struct Diagnostic {
    uint32_t line = 0;
    std::string message;
};

struct Options {
    std::string schema;
    std::string out;
    std::string ns = "keel_gen";
    bool help = false;
};

// ---------------------------------------------------------------- 内建类型表
//
// size / align 取"标量的 align 等于其宽度、bool 是 1/1"这套规则；x86-64 SysV 与
// AAPCS64（aarch64）在下面这些标量上没有分歧，所以同一份 schema 在两种架构上
// 算出的 layout_hash 逐字节相同（实测见 tools/gen_idl.md）。
// 分歧只出现在 long double / __int128 / pack 这些生成器不接受的类型上。
// 生成的头文件里每个字段都有一对 static_assert 钉住这些假设，换 ABI 会编译失败。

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

/// 生成代码把 std:: 当标准库、把 keel::idl 当外部依赖来用。schema 里出现同名类型
/// （或 --namespace 就叫这个名字）会让限定名解析到别的实体上，生成出编不过的代码——
/// 实测 `struct keel` 会让 `keel::idl::FieldDesc` 变成 `demo::keel::idl::FieldDesc`。
/// 这类名字在解析期就拒绝，比让用户去读生成文件里的 C2039 强。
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

/// C++ 关键字：字段名 / 类型名用了就会生成编不过的代码，解析期直接拒绝。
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

// ---------------------------------------------------------------- 数据模型

/// 字段类型：内建类型（查 kPrimitives）或 schema 里更早定义好的结构体。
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
};

struct StructDef {
    std::string name;
    uint32_t line = 0;
    std::vector<Field> fields;
    uint64_t size = 0;
    uint64_t align = 1;
    uint64_t tail_padding = 0;
};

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

bool IsCppKeyword(const std::string& text) {
    for (size_t i = 0; i < kCppKeywordCount; ++i) {
        if (std::strcmp(kCppKeywords[i], text.c_str()) == 0) {
            return true;
        }
    }
    return false;
}

enum class TokenKind { kIdent, kNumber, kPunct, kEnd };

struct Token {
    TokenKind kind = TokenKind::kEnd;
    std::string text;
    uint32_t line = 1;
};

bool IsPunctChar(char c) {
    return c == '{' || c == '}' || c == '[' || c == ']' || c == ';' || c == '-' || c == '+' ||
           c == '.';
}

/// 切词。注释支持 // 行注释与 /* 块注释 */，空白不限；不认识的字符直接报错，
/// 免得把一个错字当成"合法但被忽略"的东西悄悄放过去。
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

/// 十进制字面量转 uint64，溢出即失败（不静默截断）。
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

// ---------------------------------------------------------------- 语法分析

/// 递归下降解析 schema：
///
///   file     := { struct_def }
///   struct   := 'struct' IDENT '{' { field } '}' [ ';' ]
///   field    := type [ '[' INT ']' ] IDENT ';'
///   type     := IDENT        （内建类型名，或更早定义的结构体名）
///
/// 数组长度写在类型后面（float[360] ranges），不是 C 的 float ranges[360]：
/// 这样"类型 + 长度"是一个整体，读 schema 时看到的宽度就是线格式的宽度。
///
/// 结构体必须"先定义后使用"：这样生成的 C++ 里类型总是已经完整，
/// 布局也能在解析期一次算完（不需要拓扑排序，也不接受循环引用）。
class Parser {
public:
    Parser(const std::string& text, std::vector<StructDef>* structs)
        : text_(text), structs_(structs) {}

    bool Run(Diagnostic* diag) {
        if (!Tokenize(text_, &tokens_, diag)) {
            return false;
        }
        while (Peek().kind != TokenKind::kEnd) {
            if (!ParseStruct(diag)) {
                return false;
            }
        }
        if (structs_->empty()) {
            diag->line = 1;
            diag->message = "schema 里没有任何 struct（空文件？）";
            return false;
        }
        return true;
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

    /// 类型名 -> TypeRef。只认内建类型和"已经定义完"的结构体。
    bool ResolveType(const Token& token, TypeRef* type, Diagnostic* diag) {
        for (size_t i = 0; i < kPrimitiveCount; ++i) {
            if (token.text == kPrimitives[i].schema_name) {
                type->is_primitive = true;
                type->index = i;
                return true;
            }
        }
        for (size_t i = 0; i < structs_->size(); ++i) {
            if ((*structs_)[i].name == token.text) {
                type->is_primitive = false;
                type->index = i;
                return true;
            }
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

    bool ParseStruct(Diagnostic* diag) {
        const Token& keyword = Peek();
        if (keyword.kind != TokenKind::kIdent || keyword.text != "struct") {
            return Fail(diag, keyword.line,
                        "期望 'struct'，实际是 '" + DescribeToken(keyword) +
                            "'（顶层只支持 'struct <名字> { ... }'）");
        }
        Advance();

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
        for (size_t i = 0; i < kPrimitiveCount; ++i) {
            if (name == kPrimitives[i].schema_name) {
                return Fail(diag, name_token.line, "类型名 '" + name + "' 与内建类型重名");
            }
        }
        for (size_t i = 0; i < structs_->size(); ++i) {
            if ((*structs_)[i].name == name) {
                return Fail(diag, name_token.line,
                            "重复定义类型 '" + name + "'（第一次定义在第 " +
                                std::to_string((*structs_)[i].line) + " 行）");
            }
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
            if (!ResolveType(first, &field.type, diag)) {
                return false;
            }
            Advance();

            // 数组长度写在**类型**后面（float[360] ranges），与 schema 的书写形式一致，
            // 生成的结构体则转成 C++ 的 float ranges[360]。
            if (AcceptPunct("[")) {
                const Token& length_token = Peek();
                if (length_token.kind == TokenKind::kPunct && length_token.text == "-") {
                    return Fail(diag, length_token.line, "数组长度不能为负");
                }
                if (length_token.kind != TokenKind::kNumber) {
                    return Fail(
                        diag, length_token.line,
                        "数组长度必须是十进制整数，实际是 '" + DescribeToken(length_token) + "'");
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

                const uint64_t element_size = SizeOf(field.type, *structs_);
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
                return Fail(diag, Peek().line,
                            "数组长度要写在类型后面：'" + first.text + "[N] " + field.name +
                                "'，而不是 C 风格的 '" + first.text + " " + field.name + "[N]'");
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
                return Fail(diag, Peek().line,
                            "字段 '" + field.name + "' 后缺少分号 ';'（实际是 '" +
                                DescribeToken(Peek()) + "'）");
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
        structs_->push_back(std::move(def));
        return true;
    }

    /// 按目标 ABI 排一遍布局，并把尾部对齐填充补成一个显式字段。
    bool Layout(StructDef* def, Diagnostic* diag) {
        uint64_t offset = 0;
        uint64_t align = 1;
        for (Field& field : def->fields) {
            const uint64_t field_align = AlignOf(field.type, *structs_);
            const uint64_t element_size = SizeOf(field.type, *structs_);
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

        // 填充字段名字要避开 schema 里已有的字段名，否则生成的结构体重复定义成员。
        std::string padding_name = "tail_padding";
        int suffix = 1;
        while (HasField(*def, padding_name)) {
            padding_name = "tail_padding" + std::to_string(suffix);
            ++suffix;
        }

        Field padding;
        padding.name = padding_name;
        padding.type.is_primitive = true;
        // 填充用 uint8（align 1），插在尾部不会引入额外对齐。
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

    const std::string& text_;
    std::vector<StructDef>* structs_;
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

void AddLine(std::string* out, const std::string& text = std::string()) {
    *out += text;
    *out += '\n';
}

/// 生成头文件的正文。顺序是刻意的：
///   文件头注释 -> include -> 全部结构体 -> 全部 TypeName 特化 -> 全部字段表
/// 结构体全部先出，特化才能引用它们；特化又必须早于任何字段表，否则嵌套字段的
/// type_name 会退化成默认的 "pod"。
std::string BuildHeader(const std::vector<StructDef>& structs, const Options& options,
                        const std::vector<std::string>& ns) {
    const std::string schema_file = std::filesystem::path(options.schema).filename().string();
    const std::string out_file = std::filesystem::path(options.out).filename().string();
    const std::string ns_dotted = Join(ns, ".");
    const std::string ns_qualified = Join(ns, "::");
    const std::string guard = "KEEL_GEN_IDL_" + ToMacroCase(Join(ns, "_") + "_" + out_file) + "_";

    std::string out;

    // 文件头注释：只写"怎么重新生成"，不写时间戳 / 绝对路径，保证幂等。
    AddLine(&out, "// 由 tools/gen_idl.cc 从 " + schema_file + " 生成，请勿手工修改。");
    AddLine(&out, "//");
    AddLine(&out, "// 重新生成：");
    AddLine(&out,
            "//   gen_idl --schema " + schema_file + " --out <本文件> --namespace " + ns_dotted);
    AddLine(&out, "//");
    AddLine(&out, "// 结构体字段顺序与 schema 完全一致；每个类型都自带字段表与布局钉子。");
    AddLine(&out, "// 尾部对齐填充已显式补成 <名字>[N] 字段，因为 keel::idl::Validate 要求");
    AddLine(&out, "// 字段表恰好覆盖 [0, sizeof)。");
    AddLine(&out);
    AddLine(&out, "#pragma once");
    AddLine(&out, "#ifndef " + guard);
    AddLine(&out, "#define " + guard);
    AddLine(&out);
    AddLine(&out, "#include <cstddef>");
    AddLine(&out, "#include <cstdint>");
    AddLine(&out, "#include <utility>");
    AddLine(&out);
    AddLine(&out, "#include \"keel/idl.h\"");
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 类型定义");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace " + ns_qualified + " {");
    AddLine(&out);

    for (size_t i = 0; i < structs.size(); ++i) {
        const StructDef& def = structs[i];
        AddLine(&out, "// " + def.name + "：schema 第 " + std::to_string(def.line) +
                          " 行；布局模型 size=" + std::to_string(def.size) +
                          " align=" + std::to_string(def.align) + "，尾部填充 " +
                          std::to_string(def.tail_padding) + " 字节。");
        AddLine(&out, "struct " + def.name + " {");
        for (size_t j = 0; j < def.fields.size(); ++j) {
            const Field& field = def.fields[j];
            std::string line = "    " + CppTypeName(field.type, structs) + " " + field.name;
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
    }

    AddLine(&out, "}  // namespace " + ns_qualified);
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 类型名注册：让嵌套字段的 type_name 显示结构体名，而不是默认的 \"pod\"。");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace keel {");
    AddLine(&out, "namespace idl {");
    AddLine(&out);
    for (size_t i = 0; i < structs.size(); ++i) {
        const StructDef& def = structs[i];
        AddLine(&out, "template <>");
        AddLine(&out, "struct TypeName<" + ns_qualified + "::" + def.name + "> {");
        AddLine(&out, "    static constexpr const char* value = \"" + def.name + "\";");
        AddLine(&out, "};");
        AddLine(&out);
    }
    AddLine(&out, "}  // namespace idl");
    AddLine(&out, "}  // namespace keel");
    AddLine(&out);
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out, "// 字段描述表 + 布局校验");
    AddLine(&out, "// ---------------------------------------------------------------------------");
    AddLine(&out);
    AddLine(&out, "namespace " + ns_qualified + " {");
    AddLine(&out);

    for (size_t i = 0; i < structs.size(); ++i) {
        const StructDef& def = structs[i];
        const std::string field_count = std::to_string(def.fields.size());
        const std::string last_index = std::to_string(def.fields.size() - 1);

        AddLine(&out, "// " + def.name + " 的字段表（顺序与 schema 一致）。");
        AddLine(&out, "constexpr keel::idl::FieldDesc k" + def.name + "_fields[] = {");
        for (size_t j = 0; j < def.fields.size(); ++j) {
            AddLine(&out, "    KEEL_FIELD(" + def.name + ", " + def.fields[j].name + "),");
        }
        AddLine(&out, "};");
        AddLine(&out, "constexpr keel::idl::TypeDesc k" + def.name + "_desc =");
        AddLine(&out, "    keel::idl::MakeTypeDesc<" + def.name + ">(\"" + def.name + "\", k" +
                          def.name + "_fields, " + field_count + ");");
        AddLine(&out);
        AddLine(&out, "// 布局钉子：下面是生成器按目标 ABI 算出的值，编译器算不出同样的结果就编译");
        AddLine(&out, "// 失败——ABI 假设错了必须停在构建期，不能拖到部署校验甚至线上错位。");
        for (size_t j = 0; j < def.fields.size(); ++j) {
            const Field& field = def.fields[j];
            const std::string label = def.name + "." + field.name;
            AddLine(&out, "static_assert(offsetof(" + def.name + ", " + field.name +
                              ") == " + std::to_string(field.offset) + "u, \"" + label +
                              ": offset 与生成器布局模型不符\");");
            AddLine(&out, "static_assert(sizeof(std::declval<" + def.name + "&>()." + field.name +
                              ") == " + std::to_string(field.size) + "u, \"" + label +
                              ": size 与生成器布局模型不符\");");
        }
        AddLine(&out);
        AddLine(&out, "// 描述与类型本身自洽：size / align / 字段数 / 覆盖范围 / 零拷贝直读。");
        AddLine(&out, "static_assert(k" + def.name + "_desc.size == sizeof(" + def.name + "),");
        AddLine(&out, "              \"" + def.name + ": TypeDesc.size 必须等于 sizeof(" +
                          def.name + ")\");");
        AddLine(&out, "static_assert(k" + def.name + "_desc.align == alignof(" + def.name + "),");
        AddLine(&out, "              \"" + def.name + ": TypeDesc.align 必须等于 alignof(" +
                          def.name + ")\");");
        AddLine(&out, "static_assert(k" + def.name + "_desc.field_count == " + field_count + "u,");
        AddLine(&out,
                "              \"" + def.name + ": 字段表条目数必须等于 " + field_count + "\");");
        AddLine(&out, "static_assert(k" + def.name + "_fields[" + last_index + "].offset + k" +
                          def.name + "_fields[" + last_index + "].size == sizeof(" + def.name +
                          "),");
        AddLine(&out, "              \"" + def.name +
                          ": 字段表必须覆盖 [0, sizeof) 整个类型（尾部填充已补齐）\");");
        AddLine(&out, "static_assert(keel::idl::IsZeroCopySafe<" + def.name + ">(),");
        AddLine(&out, "              \"" + def.name + ": 必须满足零拷贝直读\");");
        AddLine(&out);
    }

    AddLine(&out, "}  // namespace " + ns_qualified);
    AddLine(&out);
    AddLine(&out, "#endif  // " + guard);
    return out;
}

// ---------------------------------------------------------------- 命令行

void PrintUsage(std::FILE* stream) {
    std::fputs(
        "gen_idl —— Keel IDL 代码生成器：schema -> C++ 结构体 + keel::idl 字段描述表\n"
        "\n"
        "用法：\n"
        "  gen_idl --schema <文件> --out <文件> [--namespace <名字>]\n"
        "\n"
        "参数：\n"
        "  --schema <路径>     输入 schema（UTF-8，可带 BOM，// 与 /* */ 注释）\n"
        "  --out <路径>        输出头文件；目录不存在会自动创建\n"
        "  --namespace <名字>  生成代码的命名空间，支持 'a.b' / 'a::b' 多级；默认 keel_gen\n"
        "  -h, --help          打印本帮助\n"
        "\n"
        "schema 语法：\n"
        "  struct Pose {\n"
        "    double x;\n"
        "    float[360] ranges;\n"
        "    Pose origin;        // 嵌套类型必须先定义\n"
        "  }\n"
        "  类型：bool int8 int16 int32 int64 uint8 uint16 uint32 uint64 float double\n"
        "        + 已定义的结构体名 + 定长数组 T[N]\n"
        "\n"
        "退出码：0 成功；1 schema 有错（错误带 <文件>:<行>: 前缀）；2 参数 / IO 错误\n",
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
        if (name == "--schema") {
            target = &options->schema;
        } else if (name == "--out") {
            target = &options->out;
        } else if (name == "--namespace") {
            target = &options->ns;
        } else {
            *error = "未知参数 '" + arg + "'";
            return false;
        }
        if (!ReadOptionValue(name, inline_value, argc, argv, &i, target, error)) {
            return false;
        }
    }
    if (options->schema.empty()) {
        *error = "必须指定 --schema";
        return false;
    }
    if (options->out.empty()) {
        *error = "必须指定 --out";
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
        *error = "打不开 schema 文件 '" + path + "'";
        return false;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    if (in.bad()) {
        *error = "读取 schema 文件 '" + path + "' 失败";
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

bool WriteFile(const std::string& path, const std::string& content, std::string* error) {
    const std::filesystem::path target(path);
    const std::filesystem::path parent = target.parent_path();
    if (!parent.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            *error = "创建目录 '" + parent.string() + "' 失败: " + ec.message();
            return false;
        }
    }

    // 二进制模式：行尾保持 LF，不随平台变成 CRLF，输出才能逐字节复现。
    std::ofstream out(target.string().c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
    if (!out) {
        *error = "无法写入 '" + path + "'";
        return false;
    }
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    out.close();
    if (!out) {
        *error = "写入 '" + path + "' 失败（磁盘满 / 只读？）";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 主流程

/// bool 出现在线格式里是个坑（取值规范化与填充没有跨编译器保证），
/// 只警告不报错：schema 的作者可能就是想实测一下。
void WarnRiskyTypes(const std::vector<StructDef>& structs, const Options& options) {
    for (size_t i = 0; i < structs.size(); ++i) {
        const StructDef& def = structs[i];
        for (size_t j = 0; j < def.fields.size(); ++j) {
            const Field& field = def.fields[j];
            if (field.type.is_primitive &&
                std::strcmp(kPrimitives[field.type.index].schema_name, "bool") == 0) {
                std::fprintf(stderr,
                             "gen_idl: %s:%u: 警告: 字段 '%s.%s' 用了 bool（线格式建议改用 "
                             "uint8：bool 的取值规范化与填充没有跨编译器保证）\n",
                             options.schema.c_str(), static_cast<unsigned>(field.line),
                             def.name.c_str(), field.name.c_str());
            }
        }
    }
}

int Run(int argc, char** argv) {
    Options options;
    std::string error;
    if (!ParseArgs(argc, argv, &options, &error)) {
        std::fprintf(stderr, "gen_idl: %s\n\n", error.c_str());
        PrintUsage(stderr);
        return kExitUsage;
    }
    if (options.help) {
        PrintUsage(stdout);
        return kExitOk;
    }

    std::vector<std::string> ns;
    if (!ParseNamespace(options.ns, &ns, &error)) {
        std::fprintf(stderr, "gen_idl: %s\n", error.c_str());
        return kExitUsage;
    }

    std::string text;
    if (!ReadFile(options.schema, &text, &error)) {
        std::fprintf(stderr, "gen_idl: %s\n", error.c_str());
        return kExitUsage;
    }
    StripBom(&text);

    std::vector<StructDef> structs;
    Diagnostic diag;
    Parser parser(text, &structs);
    if (!parser.Run(&diag)) {
        std::fprintf(stderr, "gen_idl: %s:%u: 错误: %s\n", options.schema.c_str(),
                     static_cast<unsigned>(diag.line), diag.message.c_str());
        return kExitSchema;
    }

    const std::string header = BuildHeader(structs, options, ns);
    if (!WriteFile(options.out, header, &error)) {
        std::fprintf(stderr, "gen_idl: %s\n", error.c_str());
        return kExitUsage;
    }

    uint64_t total_bytes = 0;
    for (size_t i = 0; i < structs.size(); ++i) {
        total_bytes += structs[i].size;
    }
    WarnRiskyTypes(structs, options);
    std::printf("gen_idl: %s -> %s（%s 个类型，size 合计 %s 字节，namespace %s）\n",
                options.schema.c_str(), options.out.c_str(), std::to_string(structs.size()).c_str(),
                std::to_string(total_bytes).c_str(), Join(ns, ".").c_str());
    return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return Run(argc, argv);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "gen_idl: 内部错误: %s\n", e.what());
        return kExitUsage;
    } catch (...) {
        std::fprintf(stderr, "gen_idl: 内部错误（未知异常）\n");
        return kExitUsage;
    }
}
