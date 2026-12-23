// Keel IDL：类型布局描述、编译期布局哈希、运行期校验。
//
// 数据面不做序列化：发布者把结构体原样写进共享内存槽位，订阅者直接 reinterpret_cast。
// 于是**结构体的内存布局就是线上格式**。这带来三条硬约束：
//
//   1. 类型必须能零拷贝直读：trivially copyable + standard layout + trivially destructible。
//      IsZeroCopySafe<T>() 在编译期给出答案，紧挨着类型写死：
//          static_assert(keel::idl::IsZeroCopySafe<Quote>(), "Quote 不能零拷贝直读");
//   2. 布局必须可复现：类型名 + 每个字段的 (名字, offset, size, 类型名) 一起进 FNV-1a 64。
//      同名同布局 → 同哈希；改名 / 换序 / 改类型 / 增删字段 → 哈希必变（测试里用
//      static_assert 钉住）。哈希按"宽度 + 符号"命名内建类型，因此跨 OS/编译器可比。
//   3. 描述必须自洽：Validate() 抓字段越界、字段重叠、字段名重复、覆盖不全、哈希过期。
//
// ---------------------------------------------------------------------------
// 基本用法
// ---------------------------------------------------------------------------
//
//   struct Quote {
//       uint64_t seq;
//       double bid;
//       double ask;
//       uint32_t venue;
//       uint32_t flags;
//   };
//   static_assert(keel::idl::IsZeroCopySafe<Quote>(), "Quote 不能零拷贝直读");
//
//   constexpr keel::idl::FieldDesc kQuoteFields[] = {
//       KEEL_FIELD(Quote, seq),
//       KEEL_FIELD(Quote, bid),
//       KEEL_FIELD(Quote, ask),
//       KEEL_FIELD(Quote, venue),
//       KEEL_FIELD(Quote, flags),
//   };
//   constexpr keel::idl::TypeDesc kQuoteDesc =
//       keel::idl::MakeTypeDesc<Quote>("Quote", kQuoteFields, 5);
//
//   static_assert(kQuoteDesc.size == sizeof(Quote), "size 必须逐字节等于 sizeof");
//
//   // 部署握手：两端各自跑一遍，任何一条不成立就拒绝接入。
//   std::string error;
//   if (!keel::idl::Validate(kQuoteDesc, &error)) ...
//   if (!keel::idl::SameLayout(local_desc, remote_desc)) ...
//
// 通道的 payload_bytes 直接取 sizeof(Quote)（== TypeDesc::size），槽位里就不会有
// 未描述的尾巴。
//
// 线格式的额外规矩（Validate 查不出来，只能靠类型设计 + review）：
//   - 不放指针、引用成员：共享内存里存的是另一个进程的地址，跨进程无意义。
//     注意 IsZeroCopySafe 拦不住指针——指针可以平凡复制；这一层只能靠规矩。
//   - 不放位域：offsetof 对位域是 ill-formed，KEEL_FIELD 直接编不过。
//   - 不用 bool：取值的规范化与填充没有跨编译器保证，线格式用 uint8_t。
//   - 不加虚函数 / 继承 / 访问控制分叉：会破坏 standard layout，IsZeroCopySafe 会拦。
//   - 不用 #pragma pack 压缩：两端必须同 ABI；压缩还会引入非对齐访问。
//   - 字段按对齐从大到小排：省空间，并且让尾部没有填充（尾部填充见 Validate 的覆盖检查）。
//
// ---------------------------------------------------------------------------
// 端序与浮点（跨机通信的硬前提）
// ---------------------------------------------------------------------------
//
// 线格式就是主机内存布局，**Keel 不做字节序转换**。同端序机器（x86-64 / ARM64 LE）
// 可以直接共享同一个段；异构端序必须由网关 / 桥接进程在边界处转换后再按本机布局发布，
// 绝不能把大端写出的字节直接 reinterpret 成小端结构体。
// 下面两条 static_assert 把这个假设钉死：换到大端平台会直接编译失败，
// 而不是静默读出字节翻转的数字。
//
// ---------------------------------------------------------------------------
// 零拷贝直读 vs 跨版本兼容
// ---------------------------------------------------------------------------
//
// 零拷贝直读要求"读写双方对同一块字节的解释完全相同"，跨版本演进要求"新旧双方至少
// 能读懂彼此"——这两件事在**同一通道内**不可兼得。Keel 的取舍：
//
//   * 同一通道内布局逐字节固定：layout_hash 不同就是不同通道，握手直接拒绝。
//   * 版本升级走"新通道名 + 双写过渡"：新写者同时写旧通道（旧布局）与新通道（新布局），
//     旧读者不受影响；等旧读者下线后再撤掉旧通道。代价是过渡期多一份写入。
//   * 追加字段不值得赌：即使新字段追加在尾部、旧字段 offset 不变，sizeof 与
//     layout_hash 也会变；不想双写就显式做版本化载荷（固定前缀 + 版本号 + 变长体），
//     但那就不是零拷贝直读了。
//   * 不做"按字段名猜布局"的兼容层：错配被静默容忍，比直接拒绝危险得多。
//
// 换句话说：零拷贝直读把"布局兼容性"从运行期问题提前成了部署期问题，
// Validate / SameLayout 就是那道部署期门禁。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>

namespace keel {
namespace idl {

/// 类型是否满足零拷贝直读的要求（编译期可判定）。
template <typename T>
constexpr bool IsZeroCopySafe() {
    return std::is_trivially_copyable_v<T> && std::is_standard_layout_v<T> &&
           std::is_trivially_destructible_v<T>;
}

namespace detail {

// 支持的目标全是小端。有 __BYTE_ORDER__ 的编译器（GCC / Clang）直接取真值，
// 没有的按小端假设——这条假设由下面的 static_assert 兜底，不是默默忽略。
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
constexpr bool kHostIsLittleEndian = (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
#else
constexpr bool kHostIsLittleEndian = true;  // 未知平台：显式按小端假设，见下面的 static_assert
#endif

// FNV-1a 64 位常量。哈希只在这里定义一次，跨编译器 / 跨进程必须逐位一致。
constexpr uint64_t kFnvOffsetBasis = 0xcbf29ce484222325ull;
constexpr uint64_t kFnvPrime = 0x100000001b3ull;

/// 算法域串：以后改哈希算法就改这个版本号，所有 layout_hash 一起失效，
/// 部署校验会因此拒绝旧描述——宁可拒绝接入，也不要静默错配。
constexpr const char* kLayoutHashDomain = "keel.idl.layout.v1";

constexpr uint64_t Fnv1aByte(uint64_t h, uint8_t byte) {
    return (h ^ static_cast<uint64_t>(byte)) * kFnvPrime;
}

/// 哈希 C 字符串，**连结尾 '\0' 一起算**：相邻字符串拼接（字段名后紧跟类型名）
/// 因此不会出现 ("ab","c") 与 ("a","bc") 撞哈希。
constexpr uint64_t Fnv1aString(uint64_t h, const char* s) {
    if (s == nullptr) {
        return Fnv1aByte(h, 0xFFu);  // null 与空串必须可区分
    }
    while (*s != '\0') {
        h = Fnv1aByte(h, static_cast<uint8_t>(*s));
        ++s;
    }
    return Fnv1aByte(h, 0u);
}

/// 数值按**低字节先入**的固定 8 字节进哈希：与本机端序无关，
/// 所以同一份描述在 x86-64 / ARM64 上算出同一个 layout_hash。
constexpr uint64_t Fnv1aU64(uint64_t h, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        h = Fnv1aByte(h, static_cast<uint8_t>((v >> (i * 8)) & 0xFFull));
    }
    return h;
}

/// 算术类型的线格式名字：按**宽度 + 符号**命名，而不是按 C++ 拼写。
/// 这样 uint64_t 在不同 ABI 的底层拼写（unsigned long long / unsigned long）下
/// 都得到 "uint64"，layout_hash 才能跨平台比对。
template <typename T>
constexpr const char* ArithmeticTypeName() {
    if constexpr (std::is_same_v<T, bool>) {
        return "bool";
    } else if constexpr (std::is_same_v<T, char>) {
        return "char";
    } else if constexpr (std::is_same_v<T, float>) {
        return "float32";
    } else if constexpr (std::is_same_v<T, double>) {
        return "float64";
    } else if constexpr (std::is_floating_point_v<T>) {
        return "float_wide";  // long double 的宽度/语义各家不同，不要用在线上格式里
    } else if constexpr (std::is_signed_v<T>) {
        if constexpr (sizeof(T) == 1) {
            return "int8";
        } else if constexpr (sizeof(T) == 2) {
            return "int16";
        } else if constexpr (sizeof(T) == 4) {
            return "int32";
        } else if constexpr (sizeof(T) == 8) {
            return "int64";
        } else {
            return "int_big";
        }
    } else {
        if constexpr (sizeof(T) == 1) {
            return "uint8";
        } else if constexpr (sizeof(T) == 2) {
            return "uint16";
        } else if constexpr (sizeof(T) == 4) {
            return "uint32";
        } else if constexpr (sizeof(T) == 8) {
            return "uint64";
        } else {
            return "uint_big";
        }
    }
}

template <typename T, bool = std::is_arithmetic_v<T>>
struct TypeNameImpl {
    static constexpr const char* value = "pod";
};

template <typename T>
struct TypeNameImpl<T, true> {
    static constexpr const char* value = ArithmeticTypeName<T>();
};

}  // namespace detail

// 端序假设：同一份线格式在不同端序的机器之间**不能**直接 reinterpret。
// 这里只允许小端主机编译：大端平台要接 Keel，必须先在网关做字节序转换。
// 刻意用 static_assert 而不是运行期检查——这类错误一旦漏到线上就是静默的数值错误。
static_assert(detail::kHostIsLittleEndian,
              "Keel 线格式按本机内存布局直读，当前实现假设小端；大端平台需先实现网关转换");

// 浮点位模式也是线格式的一部分：非 IEEE-754 的平台不能直读。
static_assert(std::numeric_limits<float>::is_iec559 && std::numeric_limits<double>::is_iec559,
              "Keel 线格式假设 IEEE-754 float/double");

/// 字段描述：由 KEEL_FIELD 宏或显式代码声明。
struct FieldDesc {
    const char* name;
    uint32_t offset;
    uint32_t size;
    const char* type_name;
};

namespace detail {

/// KEEL_FIELD 的落地函数：把四个分量收成一个 FieldDesc。单独成函数是为了让宏体
/// 保持成普通调用表达式——聚合初始化写在宏里会被 clang-format 排得很乱。
constexpr FieldDesc MakeField(const char* name, uint32_t offset, uint32_t size,
                              const char* type_name) {
    return FieldDesc{name, offset, size, type_name};
}

}  // namespace detail

/// 类型描述。size / align 必须来自类型本身（用 MakeTypeDesc 生成就不会错），
/// fields 必须指向与 field_count 等长的 FieldDesc 数组。
struct TypeDesc {
    const char* name;
    uint32_t size;
    uint32_t align;
    const FieldDesc* fields;
    size_t field_count;
    uint64_t layout_hash;  // 由 name + 每个字段的 (name, offset, size, type) 计算
};

/// 编译期计算布局哈希（FNV-1a 64）。
///
/// 依次喂入：算法域串、类型名、字段数，然后逐字段 (name, offset, size, type_name)。
/// 所以：同名同布局 → 同哈希；改名 / 换序 / 改类型 / 增删字段 → 不同哈希。
/// 字符串连结尾 '\0' 一起哈希，数值固定 8 字节低字节先入，结果与主机端序无关。
constexpr uint64_t HashLayout(const char* type_name, const FieldDesc* fields, size_t n) {
    uint64_t h = detail::kFnvOffsetBasis;
    h = detail::Fnv1aString(h, detail::kLayoutHashDomain);
    h = detail::Fnv1aString(h, type_name);
    h = detail::Fnv1aU64(h, static_cast<uint64_t>(n));
    if (fields == nullptr) {
        return h;  // 非法描述，Validate 会拒绝；这里不能解引用空指针
    }
    for (size_t i = 0; i < n; ++i) {
        h = detail::Fnv1aString(h, fields[i].name);
        h = detail::Fnv1aU64(h, fields[i].offset);
        h = detail::Fnv1aU64(h, fields[i].size);
        h = detail::Fnv1aString(h, fields[i].type_name);
    }
    return h;
}

/// FieldDesc::type_name 的来源。内建类型自动命名；自定义类型默认 "pod"。
/// 想让诊断输出可读，在**字段表之前**显式特化（必须写在全局作用域，
/// 不能塞进匿名命名空间——特化必须在其模板所在的命名空间里）：
///
///   namespace keel { namespace idl {
///   template <>
///   struct TypeName<my::Pose> {
///       static constexpr const char* value = "Pose";
///   };
///   } }  // namespace keel::idl
template <typename T>
struct TypeName {
    static constexpr const char* value = detail::TypeNameImpl<T>::value;
};

/// std::byte 是线格式里表达"原始字节"的标准类型。
template <>
struct TypeName<std::byte> {
    static constexpr const char* value = "byte";
};

namespace detail {

/// 字段类型名：数组报元素类型（元素个数见 FieldDesc::size），
/// 嵌套 POD 走 TypeName 特化。
template <typename T>
constexpr const char* FieldTypeName() {
    using U = std::remove_reference_t<T>;
    if constexpr (std::is_array_v<U>) {
        return FieldTypeName<std::remove_extent_t<U>>();
    } else {
        return TypeName<std::remove_cv_t<U>>::value;
    }
}

}  // namespace detail

/// 由字段表生成 TypeDesc：size / align 取自 T 本身，layout_hash 由字段表算出。
/// 让"sizeof 与字段表"天然对齐，避免手写 TypeDesc 时漏改其中一个。
template <typename T>
constexpr TypeDesc MakeTypeDesc(const char* name, const FieldDesc* fields, size_t n) {
    static_assert(sizeof(T) <= static_cast<size_t>(std::numeric_limits<uint32_t>::max()),
                  "类型尺寸超出 uint32_t 能表达的线格式上限");
    const auto size = static_cast<uint32_t>(sizeof(T));
    const auto align = static_cast<uint32_t>(alignof(T));
    return TypeDesc{name, size, align, fields, n, HashLayout(name, fields, n)};
}

namespace detail {

inline std::string Hex64(uint64_t v) {
    char buf[24];
    std::snprintf(buf, sizeof(buf), "0x%016llx", static_cast<unsigned long long>(v));
    return std::string(buf);
}

inline std::string FieldLabel(const FieldDesc& f, size_t index) {
    std::string s = "字段 #";
    s += std::to_string(index);
    if (f.name != nullptr) {
        s += " ('";
        s += f.name;
        s += "')";
    }
    return s;
}

}  // namespace detail

/// 运行期把 TypeDesc 转成可读字符串（诊断与部署校验用）。
/// 只做格式化，不做校验：格式非法时用占位符，绝不崩溃。
inline std::string Describe(const TypeDesc& t) {
    std::string out;
    char head[160];

    std::snprintf(head, sizeof(head), "%s: size=%u align=%u fields=%llu layout_hash=",
                  t.name != nullptr ? t.name : "<unnamed>", static_cast<unsigned>(t.size),
                  static_cast<unsigned>(t.align), static_cast<unsigned long long>(t.field_count));
    out += head;
    out += detail::Hex64(t.layout_hash);
    out += '\n';

    if (t.fields == nullptr) {
        out += "  <无字段>\n";
        return out;
    }
    for (size_t i = 0; i < t.field_count; ++i) {
        const FieldDesc& f = t.fields[i];
        std::snprintf(head, sizeof(head),
                      "  [%llu] offset=%u size=%u type=", static_cast<unsigned long long>(i),
                      static_cast<unsigned>(f.offset), static_cast<unsigned>(f.size));
        out += head;
        out += f.type_name != nullptr ? f.type_name : "<unknown>";
        out += " name=";
        out += f.name != nullptr ? f.name : "<unnamed>";
        out += '\n';
    }
    return out;
}

/// 两个描述是否逐字段等价：类型名、size、align、字段数，以及每个字段的
/// (name, offset, size, type_name)。
///
/// layout_hash 是派生数据，不参与比较——它是"描述自身是否过期"的问题，
/// 交给 Validate 单独检查；这样 SameLayout 的语义不会被一个手滑的哈希掩盖。
inline bool SameLayout(const TypeDesc& a, const TypeDesc& b) {
    if (a.name == nullptr || b.name == nullptr) {
        return false;
    }
    if (std::strcmp(a.name, b.name) != 0) {
        return false;
    }
    if (a.size != b.size || a.align != b.align || a.field_count != b.field_count) {
        return false;
    }
    if (a.field_count == 0) {
        return true;
    }
    if (a.fields == nullptr || b.fields == nullptr) {
        return false;
    }
    for (size_t i = 0; i < a.field_count; ++i) {
        const FieldDesc& fa = a.fields[i];
        const FieldDesc& fb = b.fields[i];
        if (fa.name == nullptr || fb.name == nullptr) {
            return false;
        }
        if (std::strcmp(fa.name, fb.name) != 0) {
            return false;
        }
        if (fa.offset != fb.offset || fa.size != fb.size) {
            return false;
        }
        if (fa.type_name == nullptr || fb.type_name == nullptr) {
            if (fa.type_name != fb.type_name) {
                return false;
            }
            continue;
        }
        if (std::strcmp(fa.type_name, fb.type_name) != 0) {
            return false;
        }
    }
    return true;
}

/// 校验描述是否自洽。`error` 可为空；非空时失败会写入原因，成功会清空。
///
/// 抓这些错：
///   - 元数据非法：类型名为空、size 为 0、align 不是 2 的幂、size 不是 align 的倍数、
///     字段表为空、fields 为空指针。
///   - 字段越界：offset + size > TypeDesc::size（用 uint64 算，不怕 offset 接近 2^32）。
///   - 字段重叠：任意两个字段的区间相交；顺带查字段名重复（宏复制粘贴的典型错误）。
///   - 覆盖不全：字段的最大 offset + size 必须**恰好**等于 size。中间填充是 ABI 决定的，
///     允许存在；尾部不行——未描述的尾巴会让 size 与 sizeof 脱钩，布局哈希也就失去意义。
///     带尾部填充的类型请显式声明 padding 字段（例如 uint8_t reserved[3]）。
///   - 哈希过期：layout_hash != HashLayout(name, fields, field_count)（运行期检查）。
inline bool Validate(const TypeDesc& t, std::string* error) {
    std::string scratch;
    std::string& err = error != nullptr ? *error : scratch;
    err.clear();

    if (t.name == nullptr || t.name[0] == '\0') {
        err = "类型名为空";
        return false;
    }
    const std::string type_label = std::string("类型 '") + t.name + "'";

    if (t.size == 0) {
        err = type_label + " 的 size 为 0";
        return false;
    }
    if (t.align == 0 || (t.align & (t.align - 1u)) != 0) {
        err = type_label + " 的 align=" + std::to_string(t.align) + " 不是 2 的幂";
        return false;
    }
    if (t.size % t.align != 0) {
        err = type_label + " 的 size=" + std::to_string(t.size) +
              " 不是 align=" + std::to_string(t.align) + " 的整数倍";
        return false;
    }
    if (t.field_count == 0) {
        err = type_label + " 没有声明任何字段（字段表为空，无法覆盖类型）";
        return false;
    }
    if (t.fields == nullptr) {
        err = type_label + " 的 fields 为空指针，但 field_count=" + std::to_string(t.field_count);
        return false;
    }

    uint64_t covered = 0;
    for (size_t i = 0; i < t.field_count; ++i) {
        const FieldDesc& f = t.fields[i];
        if (f.name == nullptr || f.name[0] == '\0') {
            err = "字段 #" + std::to_string(i) + " 的名字为空";
            return false;
        }
        const std::string label = detail::FieldLabel(f, i);
        if (f.type_name == nullptr || f.type_name[0] == '\0') {
            err = label + " 缺少 type_name";
            return false;
        }
        if (f.size == 0) {
            err = label + " 的 size 为 0（线格式不接受零尺寸字段）";
            return false;
        }
        const uint64_t end = static_cast<uint64_t>(f.offset) + static_cast<uint64_t>(f.size);
        if (end > t.size) {
            err = label + " 越界：offset=" + std::to_string(f.offset) +
                  " size=" + std::to_string(f.size) + "，超过类型 size=" + std::to_string(t.size);
            return false;
        }
        if (end > covered) {
            covered = end;
        }
        // 逐对比较：字段少，O(n^2) 足够，且能同时查重叠与重名。
        for (size_t j = 0; j < i; ++j) {
            const FieldDesc& g = t.fields[j];
            if (std::strcmp(f.name, g.name) == 0) {
                err = label + " 与 " + detail::FieldLabel(g, j) + " 名字重复";
                return false;
            }
            const uint64_t g_end = static_cast<uint64_t>(g.offset) + static_cast<uint64_t>(g.size);
            if (static_cast<uint64_t>(f.offset) < g_end && static_cast<uint64_t>(g.offset) < end) {
                err = label + " 与 " + detail::FieldLabel(g, j) + " 重叠：[" +
                      std::to_string(f.offset) + "," + std::to_string(end) + ") vs [" +
                      std::to_string(g.offset) + "," + std::to_string(g_end) + ")";
                return false;
            }
        }
    }

    if (covered != t.size) {
        err = type_label + " 的 size=" + std::to_string(t.size) + " 与字段覆盖范围 [0," +
              std::to_string(covered) +
              ") 不一致：字段必须恰好覆盖整个类型"
              "（尾部填充请显式声明 padding 字段，如 uint8_t reserved[N]）";
        return false;
    }

    const uint64_t expected = HashLayout(t.name, t.fields, t.field_count);
    if (t.layout_hash != expected) {
        err = type_label + " 的 layout_hash=" + detail::Hex64(t.layout_hash) + " 与字段表算出的 " +
              detail::Hex64(expected) + " 不符（字段改过但没重新生成哈希？）";
        return false;
    }
    return true;
}

}  // namespace idl
}  // namespace keel

/// 字段描述宏：自动填 name / offset / size / type_name。
/// 用法是放进 constexpr 数组初始化列表，字段个数不限（数组本身没有参数个数上限）：
///
///   constexpr keel::idl::FieldDesc kFields[] = {
///       KEEL_FIELD(Quote, seq),
///       KEEL_FIELD(Quote, bid),
///   };
///
/// 约束：
///   - Type 不能带顶层逗号（模板类型请先 using 起别名）。
///   - member 必须是非静态数据成员，且不能是位域（offsetof 对位域 ill-formed，
///     这里会直接编译失败——这是刻意的，位域没有可移植的线格式）。
#define KEEL_FIELD(Type, member)                                     \
    ::keel::idl::detail::MakeField(                                  \
        #member, static_cast<uint32_t>(offsetof(Type, member)),      \
        static_cast<uint32_t>(sizeof(std::declval<Type&>().member)), \
        ::keel::idl::detail::FieldTypeName<decltype(std::declval<Type&>().member)>())
