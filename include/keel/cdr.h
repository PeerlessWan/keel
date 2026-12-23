// Keel CDR 编解码：把 keel 的零拷贝 POD（主机内存布局）与 DDS 的 CDR 线格式
// 互相转换，为网关接 DDS / ROS 2 提供第一层序列化能力。
//
// ---------------------------------------------------------------------------
// 为什么需要这一层
// ---------------------------------------------------------------------------
// keel 数据面的线上格式是"结构体内存布局直接映射"（见 idl.h）：发布者把结构体
// 原样写进共享内存，订阅者直接 reinterpret_cast。这个格式只对同端序、同 ABI、
// 同布局哈希的两端成立，而且**不是** DDS 的格式：
//
//   * DDS 的 CDR 是**大端或带标志的小端**，而 keel POD 是主机序（本项目只支持
//     小端主机，idl.h 用 static_assert 钉死）。
//   * CDR 有严格的对齐与填充，编码后的长度通常不等于 sizeof(T)。
//   * CDR 的 bool 占 1 字节且必须是 0/1；定长数组不写长度前缀；嵌套结构体按
//     CDR 规则逐字段重排，而不是整块 memcpy。
//
// 所以网关不能把共享内存槽位里的字节直接交给 DDS，也不能把 DDS 载荷直接
// reinterpret 成 POD。本文件是两者之间的**边界转换器**，只在网关进程使用，
// 不进入控制环。
//
// ---------------------------------------------------------------------------
// 线格式规则（实现依据：OMG CDR / DDS-XTypes 1.3 §7.4、DDSI-RTPS 2.3 §10）
// ---------------------------------------------------------------------------
// 1. 端序
//    * kXcdr1：classic CDR，对齐上限 8。ROS 2 / Fast DDS 默认的 CDR_LE 属于这一档。
//    * kXcdr2：PLAIN_CDR2，对齐上限 4（DDS-XTypes 1.3 的 MAXALIGN(VERSION2)=4）。
//    两种端序都支持：小端按主机序写出，大端逐值做字节序反转。浮点按 IEEE-754
//    位模式整体反转（float 反转 4 字节，double 反转 8 字节），不是逐字段处理。
//
// 2. 对齐
//    对齐是**相对 CDR 流起点**计算的偏移，不是相对 POD 地址。本文件的 Encode /
//    Decode 把 `buf` 的第 0 字节当作流起点；如果调用方要做 DDS 封装头
//    （4 字节 Encapsulation Header），应使用 EncodeEncapsulated / DecodeEncapsulated，
//    它们把载荷放在 buf+4，因此对齐原点正好是封装头结束处。
//
//    原语对齐（XCDR1）：1 字节 -> 1，2 字节 -> 2，4 字节 -> 4，8 字节 -> 8。
//    XCDR2 把所有对齐封顶到 4。结构体**不按整体对齐**：每个成员按自己的对齐写
//    到当前流偏移；数组元素之间也没有额外的结构体级填充，只有下一个成员自己的
//    对齐会引入 padding。这一点与 Cyclone DDS / Fast DDS 的生成代码一致，也是
//    "嵌套结构体线格式长度取决于它在流里的起始偏移"的原因。
//
// 3. 长度
//    CDR 不写定长数组的元素个数，也不写结构体总长度。字段按类型描述表的声明
//    顺序依次编码，字段之间只写对齐填充。因此：
//        EncodedSize(desc) != sizeof(T) 是常态。
//    例：{uint8_t a; uint64_t b;} 在 XCDR1 下是 1 + 7(pad) + 8 = 16；
//    在 XCDR2 下是 1 + 3(pad) + 8 = 12；而 sizeof 是 16。
//
// 4. 定长数组
//    TypeDesc 没有单独的"数组"标志。本文件沿用 idl.h / gen_idl 的约定：
//    FieldDesc::type_name 是**元素类型**，FieldDesc::size 是整个字段的字节数。
//    因此元素个数 = size / 元素类型宽度。嵌套结构体数组同理：元素个数 =
//    field.size / 嵌套类型 size。
//
// 5. 尾部填充
//    gen_idl 为了让 idl::Validate 的"字段恰好覆盖 [0, sizeof)"成立，会把 ABI 的
//    尾部填充生成成名为 `tail_padding` / `tail_padding1` ... 的 uint8 数组字段。
//    这些字节**不属于 CDR 线格式**，本文件按“名字 + 它是最后一个字段 + 覆盖到
//    类型末尾”识别并跳过它们。手写描述表如果有同名的真实数据字段，只要它不在
//    末尾/不覆盖到末尾，就会按普通数据编码；仍建议改名，名字就是约定。
//
// ---------------------------------------------------------------------------
// 嵌套类型注册
// ---------------------------------------------------------------------------
// TypeDesc 是扁平描述：字段只带 type_name 字符串，没有指向嵌套 TypeDesc 的指针。
// 因此嵌套结构体（以及结构体数组）需要先注册：
//
//     keel::cdr::RegisterType(kPoseDesc);
//     keel::cdr::RegisterType(kNavStateDesc);
//
// 注册表按 type_name 索引，保存 TypeDesc 的副本（字段表指针仍由调用方持有，必须
// 在进程生命周期内有效）。同名同布局重复注册是幂等的；同名不同布局返回 false，
// 绝不静默覆盖。注册表只用于**编译布局**，Encode / Decode 热路径不查表。
//
// 内建类型名直接识别，不需要注册：bool / char / byte / octet / int8 / uint8 /
// int16 / uint16 / int32 / uint32 / int64 / uint64 / float32 / float64（另外接受
// float / double 两个 DDS IDL 拼写）。
//
// ---------------------------------------------------------------------------
// 用法
// ---------------------------------------------------------------------------
// 最常用的是三个自由函数（每次调用都会校验并编译一遍布局，适合低频路径）：
//
//     std::byte buf[256];
//     const size_t n = keel::cdr::Encode(kTickDesc, &tick, buf, sizeof(buf));
//     if (n == 0) { /* 容量不足或描述非法 */ }
//     Tick out;
//     if (!keel::cdr::Decode(kTickDesc, buf, n, &out)) { /* 截断或描述非法 */ }
//
// 热路径应预先编译：
//
//     std::string error;
//     const auto codec = keel::cdr::Codec::Compile(kTickDesc, keel::cdr::kCdrLE, &error);
//     if (!codec.valid()) { /* error 说明原因 */ }
//     if (codec.Encode(&tick, buf, sizeof(buf)) == 0) { /* ... */ }
//
// Codec 编译后只读，可被多线程并发调用；全局注册表的注册 / 注销是互斥的。
// Encode 失败时返回 0 且**不写任何字节**；Decode 失败时返回 false 且**不写 POD**
// （长度先在入口检查，之后不会再有失败分支）。
//
// ---------------------------------------------------------------------------
// 没做什么（接真 DDS 前还需要补的）
// ---------------------------------------------------------------------------
// 本文件只覆盖**定长、无指针、可零拷贝**的类型。字符串、可变长 sequence、optional、
// union、enum、XCDR2 的 DHEADER / EMHEADER、key-only 序列化、TypeObject 一致性
// 校验都不在 TypeDesc 能表达的范围内。这些不是"以后顺手加"的细节：它们会改变
// 长度计算与跳过未知字段的规则，需要先扩展类型模型（或直接使用 DDS 厂商的
// 动态类型 / 代码生成）。详见 docs/32-cdr.md §11。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include "keel/idl.h"

namespace keel {
namespace cdr {

/// CDR 端序。kLittle 对应 DDS 的 CDR_LE（0x0001），kBig 对应 CDR_BE（0x0000）。
enum class Endianness : uint8_t {
    kLittle = 0,
    kBig = 1,
};

/// CDR 版本。XCDR1 的对齐上限是 8，XCDR2 是 4（DDS-XTypes 1.3 §7.4.1）。
enum class Version : uint8_t {
    kXcdr1 = 0,
    kXcdr2 = 1,
};

/// 编码参数。默认值刻意选 CDR_LE + XCDR1：这是 ROS 2 / Fast DDS 互操作的默认档位。
struct Encoding {
    Endianness endianness = Endianness::kLittle;
    Version version = Version::kXcdr1;
};

inline constexpr Encoding kCdrLE{Endianness::kLittle, Version::kXcdr1};
inline constexpr Encoding kCdrBE{Endianness::kBig, Version::kXcdr1};
inline constexpr Encoding kCdr2LE{Endianness::kLittle, Version::kXcdr2};
inline constexpr Encoding kCdr2BE{Endianness::kBig, Version::kXcdr2};

/// DDS 封装头长度。头部 4 字节：2 字节 representation identifier（**永远大端**）
/// + 2 字节 options。载荷从第 4 字节开始，对齐原点也在那里。
inline constexpr size_t kEncapsulationHeaderSize = 4;

namespace detail {

// 与 idl.h 相同的端序判定。这里不引用 idl::detail，避免两层的内部实现互相绑死。
#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
constexpr bool kHostLittleEndian = (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__);
#else
constexpr bool kHostLittleEndian = true;  // 未知平台：按小端假设（由下面的 static_assert 兜底）
#endif

// CDR 的 bool 是一个字节的 0/1。C++ 的 bool 在所有受支持 ABI 上也是 1 字节；
// 如果换到 bool 不是 1 字节的平台，这里应当编译失败，而不是悄悄编码错。
static_assert(sizeof(bool) == 1, "CDR bool 编码假设 C++ bool 占 1 字节");

constexpr uint32_t MaxAlignment(Version version) {
    return version == Version::kXcdr2 ? 4u : 8u;
}

constexpr uint16_t RepresentationId(Encoding enc) {
    if (enc.version == Version::kXcdr1) {
        return enc.endianness == Endianness::kLittle ? 0x0001u : 0x0000u;
    }
    return enc.endianness == Endianness::kLittle ? 0x0011u : 0x0010u;
}

constexpr uint16_t ByteSwap16(uint16_t value) {
    return static_cast<uint16_t>(((value & 0x00FFu) << 8) | ((value & 0xFF00u) >> 8));
}

constexpr uint32_t ByteSwap32(uint32_t value) {
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) |
           ((value & 0x00FF0000u) >> 8) | ((value & 0xFF000000u) >> 24);
}

constexpr uint64_t ByteSwap64(uint64_t value) {
    return ((value & 0x00000000000000FFull) << 56) | ((value & 0x000000000000FF00ull) << 40) |
           ((value & 0x0000000000FF0000ull) << 24) | ((value & 0x00000000FF000000ull) << 8) |
           ((value & 0x000000FF00000000ull) >> 8) | ((value & 0x0000FF0000000000ull) >> 24) |
           ((value & 0x00FF000000000000ull) >> 40) | ((value & 0xFF00000000000000ull) >> 56);
}

template <typename T>
inline T ToWire(T value, Endianness endianness) {
    static_assert(std::is_unsigned_v<T>, "ToWire 只接受无符号位模式");
    const bool same_order = (endianness == Endianness::kLittle) == kHostLittleEndian;
    if (same_order) {
        return value;
    }
    if constexpr (sizeof(T) == 2) {
        return static_cast<T>(ByteSwap16(static_cast<uint16_t>(value)));
    } else if constexpr (sizeof(T) == 4) {
        return static_cast<T>(ByteSwap32(static_cast<uint32_t>(value)));
    } else if constexpr (sizeof(T) == 8) {
        return static_cast<T>(ByteSwap64(static_cast<uint64_t>(value)));
    } else {
        static_assert(sizeof(T) == 2 || sizeof(T) == 4 || sizeof(T) == 8, "不支持的线格式宽度");
        return value;
    }
}

inline bool IsPowerOfTwo(uint32_t value) {
    return value != 0 && (value & (value - 1u)) == 0;
}

inline bool AlignUp(size_t* offset, uint32_t alignment) {
    if (!IsPowerOfTwo(alignment) || alignment > 8) {
        return false;
    }
    const size_t remainder = *offset % alignment;
    const size_t padding = remainder == 0 ? 0 : alignment - remainder;
    if (*offset > std::numeric_limits<size_t>::max() - padding) {
        return false;
    }
    *offset += padding;
    return true;
}

/// 线格式原语类别。符号 / 浮点语义不影响字节序反转：有符号整数和无符号整数
/// 都是同样的位模式，float / double 也按位模式整体反转。因此只需要按宽度分类。
enum class Kind : uint8_t {
    kAlign,
    kBytes1,  // uint8 / int8 / char / byte / octet
    kBytes2,  // uint16 / int16
    kBytes4,  // uint32 / int32 / float32
    kBytes8,  // uint64 / int64 / float64
    kBool,    // 1 字节，值必须规范化成 0/1
};

constexpr uint32_t WireSize(Kind kind) {
    switch (kind) {
        case Kind::kBytes1:
        case Kind::kBool:
            return 1;
        case Kind::kBytes2:
            return 2;
        case Kind::kBytes4:
            return 4;
        case Kind::kBytes8:
            return 8;
        case Kind::kAlign:
            break;
    }
    return 0;
}

constexpr uint32_t WireAlignment(Kind kind) {
    const uint32_t size = WireSize(kind);
    return size == 0 ? 1u : size;
}

inline bool ResolvePrimitive(const char* type_name, Kind* kind) {
    if (type_name == nullptr || kind == nullptr) {
        return false;
    }
    const auto is = [type_name](const char* text) { return std::strcmp(type_name, text) == 0; };
    if (is("uint8") || is("int8") || is("char") || is("byte") || is("octet")) {
        *kind = Kind::kBytes1;
        return true;
    }
    if (is("uint16") || is("int16")) {
        *kind = Kind::kBytes2;
        return true;
    }
    if (is("uint32") || is("int32") || is("float32") || is("float")) {
        *kind = Kind::kBytes4;
        return true;
    }
    if (is("uint64") || is("int64") || is("float64") || is("double")) {
        *kind = Kind::kBytes8;
        return true;
    }
    if (is("bool")) {
        *kind = Kind::kBool;
        return true;
    }
    return false;
}

/// gen_idl 生成的尾部填充字段：uint8 类型、名字是 tail_padding 或 tail_paddingN、
/// 并且确实是字段表里**最后一个**、覆盖到类型末尾的字段。只靠名字判断会把用户
/// 真正的同名字段静默丢掉，这里把"位置"也算进约定。
inline bool IsGeneratedTailPadding(const idl::TypeDesc& desc, size_t index) {
    if (index + 1 != desc.field_count) {
        return false;
    }
    const idl::FieldDesc& field = desc.fields[index];
    if (static_cast<uint64_t>(field.offset) + field.size != desc.size) {
        return false;
    }
    if (field.name == nullptr || field.type_name == nullptr) {
        return false;
    }
    if (std::strcmp(field.type_name, "uint8") != 0) {
        return false;
    }
    const char* prefix = "tail_padding";
    const char* p = field.name;
    while (*prefix != '\0') {
        if (*p != *prefix) {
            return false;
        }
        ++p;
        ++prefix;
    }
    if (*p == '\0') {
        return true;
    }
    while (*p >= '0' && *p <= '9') {
        ++p;
    }
    return *p == '\0';
}

template <typename T>
inline T LoadPod(const void* pod, size_t offset) {
    T value;
    std::memcpy(&value, static_cast<const std::byte*>(pod) + offset, sizeof(T));
    return value;
}

template <typename T>
inline void StorePod(void* pod, size_t offset, T value) {
    std::memcpy(static_cast<std::byte*>(pod) + offset, &value, sizeof(T));
}

// ---------------------------------------------------------------- 嵌套类型注册表
//
// 为什么用全局注册表：Encode / Decode 的签名只带一个 TypeDesc，嵌套字段的
// type_name 必须能在调用点之外解析成字段表。把注册做成"部署期一次、运行期只读"
// 的全局表，是最小的侵入方式；真要隔离，可以给每个网关进程单独编译一次 Codec，
// 之后热路径完全不碰注册表。

struct RegisteredType {
    std::string name;
    idl::TypeDesc desc;
};

struct Registry {
    std::mutex mutex;
    std::vector<RegisteredType> types;
};

inline Registry& GetRegistry() {
    static Registry registry;
    return registry;
}

/// 跨 DSO 自检锚点：名字是**契约**（`keel/dso.h` 的 `kCdrRegistryAnchor`，
/// `LoadPlugin` 在加载插件前用 `dlsym(RTLD_DEFAULT, ...)` 检查它）。
///
/// 为什么需要它：`GetRegistry()` 是 inline 的，宿主和每个插件各有一份注册表。只有
/// 宿主导出动态符号（`-rdynamic` / `ENABLE_EXPORTS`）时，插件里的 `RegisterType` /
/// `LookupRegisteredType` 才落到**同一张表**上；否则插件注册的嵌套类型宿主永远查
/// 不到，而**没有任何报错**。详见 `keel/dso.h`。
extern "C" __attribute__((weak, used)) void* keel_process_cdr_registry() {
    return &GetRegistry();
}

inline bool LookupRegisteredType(const char* name, idl::TypeDesc* out) {
    if (name == nullptr || out == nullptr) {
        return false;
    }
    Registry& registry = GetRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (const RegisteredType& entry : registry.types) {
        if (entry.name == name) {
            *out = entry.desc;
            return true;
        }
    }
    return false;
}

}  // namespace detail

/// 注册一个嵌套类型。成功返回 true；描述非法或同名不同布局返回 false。
///
/// `desc` 会被复制；`desc.fields` 指向的字段表必须比所有 Codec 活得久。注册表
/// 线程安全，但推荐在启动阶段一次性注册完，之后只读。
inline bool RegisterType(const idl::TypeDesc& desc) {
    std::string error;
    if (!idl::Validate(desc, &error)) {
        return false;
    }
    detail::Registry& registry = detail::GetRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (const detail::RegisteredType& entry : registry.types) {
        if (entry.name == desc.name) {
            return idl::SameLayout(entry.desc, desc);
        }
    }
    registry.types.push_back(detail::RegisteredType{std::string(desc.name), desc});
    return true;
}

/// 注销一个类型。返回是否真的删掉了一条。
inline bool UnregisterType(const char* name) {
    if (name == nullptr) {
        return false;
    }
    detail::Registry& registry = detail::GetRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (size_t i = 0; i < registry.types.size(); ++i) {
        if (registry.types[i].name == name) {
            registry.types.erase(registry.types.begin() + static_cast<std::ptrdiff_t>(i));
            return true;
        }
    }
    return false;
}

/// 清空注册表。主要给测试用；生产进程不要在多线程跑起来之后调用。
inline void ClearRegisteredTypes() {
    detail::Registry& registry = detail::GetRegistry();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.types.clear();
}

/// 预编译的 CDR 布局。Compile 之后只读，可多线程并发 Encode / Decode。
class Codec {
public:
    Codec() = default;

    /// 校验 TypeDesc、解析嵌套类型、把字段表展开成线格式操作序列。
    /// 失败时返回的 Codec `valid() == false`，原因写入 `error`（可为空）。
    static Codec Compile(const idl::TypeDesc& desc, Encoding enc = Encoding{},
                         std::string* error = nullptr) {
        Codec codec;
        codec.Build(desc, enc, error);
        return codec;
    }

    bool valid() const { return valid_; }

    /// 编码后的字节数。无效 Codec 返回 0。
    size_t encoded_size() const { return valid_ ? encoded_size_ : 0; }

    Encoding encoding() const { return encoding_; }

    /// 最近一次 Compile 失败的原因；成功时为空。
    const std::string& error() const { return error_; }

    /// 把 POD 编码到 buf。容量不足、参数为空或 Codec 无效时返回 0，且不写 buf。
    size_t Encode(const void* pod, std::byte* buf, size_t cap) const {
        if (!valid_ || pod == nullptr || buf == nullptr || cap < encoded_size_) {
            return 0;
        }
        const std::byte* source = static_cast<const std::byte*>(pod);
        size_t cursor = 0;
        for (const Op& op : ops_) {
            if (op.kind == detail::Kind::kAlign) {
                continue;
            }
            // CDR 规范只要求对齐，填充字节的取值"未指定"；这里统一写 0，保证
            // 相同输入产生逐字节相同的输出（也避免把栈上的旧字节漏到网线上）。
            if (op.stream_offset > cursor) {
                std::memset(buf + cursor, 0, op.stream_offset - cursor);
            }
            WriteOp(op, source, buf);
            cursor = op.stream_offset + static_cast<size_t>(detail::WireSize(op.kind)) * op.count;
        }
        return encoded_size_;
    }

    /// 从 buf 解码到 POD。len 小于编码长度、参数为空或 Codec 无效时返回 false，
    /// 且不写 POD。len 可以大于编码长度（网关的固定帧长会在尾部补 0），多余字节
    /// 被忽略。只写描述表覆盖的字段；POD 的 C++ padding 字节保持调用方原值，
    /// 所以不要用 memcmp 比较整个结构体。
    bool Decode(const std::byte* buf, size_t len, void* pod) const {
        if (!valid_ || buf == nullptr || pod == nullptr || len < encoded_size_) {
            return false;
        }
        std::byte* destination = static_cast<std::byte*>(pod);
        for (const Op& op : ops_) {
            if (op.kind == detail::Kind::kAlign) {
                continue;
            }
            ReadOp(op, buf, destination);
        }
        return true;
    }

private:
    struct Op {
        size_t stream_offset = 0;  // 数据在 CDR 流里的绝对偏移（相对 buf 起点）
        uint32_t pod_offset = 0;   // 数据在 POD 里的字节偏移
        uint32_t count = 0;        // 元素个数；标量为 1，定长数组为 N
        detail::Kind kind = detail::Kind::kAlign;
        uint8_t alignment = 1;  // 仅 kAlign 使用
    };

    /// 嵌套类型名栈，用来发现 A -> B -> A 这类环。TypeDesc 是扁平描述，环只可能
    /// 出现在注册表里（两个类型互相引用），运行期没有指针追逐。
    class NameStackGuard {
    public:
        NameStackGuard(std::vector<std::string>* stack, std::string name) : stack_(stack) {
            stack_->push_back(std::move(name));
        }
        ~NameStackGuard() { stack_->pop_back(); }

        NameStackGuard(const NameStackGuard&) = delete;
        NameStackGuard& operator=(const NameStackGuard&) = delete;

    private:
        std::vector<std::string>* stack_;
    };

    static constexpr size_t kMaxNesting = 64;
    static constexpr size_t kMaxPlanOps = 1u << 20;

    bool Fail(const std::string& message) {
        error_ = message;
        return false;
    }

    void Build(const idl::TypeDesc& desc, Encoding enc, std::string* error) {
        ops_.clear();
        name_stack_.clear();
        validated_.clear();
        encoded_size_ = 0;
        encoding_ = enc;
        error_.clear();
        valid_ = false;

        if (enc.endianness != Endianness::kLittle && enc.endianness != Endianness::kBig) {
            Fail("非法的 Endianness 枚举值");
            if (error != nullptr) {
                *error = error_;
            }
            return;
        }
        if (enc.version != Version::kXcdr1 && enc.version != Version::kXcdr2) {
            Fail("非法的 Version 枚举值");
            if (error != nullptr) {
                *error = error_;
            }
            return;
        }

        if (!BuildType(desc, 0, 0)) {
            if (error != nullptr) {
                *error = error_;
            }
            return;
        }
        if (ops_.empty()) {
            Fail("类型 '" + std::string(desc.name != nullptr ? desc.name : "<unnamed>") +
                 "' 没有可编码的数据字段（只有尾部填充？）");
            if (error != nullptr) {
                *error = error_;
            }
            return;
        }
        if (!Finalize()) {
            if (error != nullptr) {
                *error = error_;
            }
            return;
        }

        valid_ = true;
        error_.clear();
        if (error != nullptr) {
            error->clear();
        }
    }

    bool ValidateOnce(const idl::TypeDesc& desc) {
        if (desc.name == nullptr) {
            return Fail("类型名为空");
        }
        for (const std::string& name : validated_) {
            if (name == desc.name) {
                return true;
            }
        }
        std::string error;
        if (!idl::Validate(desc, &error)) {
            return Fail("类型 '" + std::string(desc.name) + "' 非法：" + error);
        }
        validated_.push_back(desc.name);
        return true;
    }

    bool BuildType(const idl::TypeDesc& desc, uint32_t base_pod_offset, size_t depth) {
        if (depth > kMaxNesting) {
            return Fail("嵌套深度超过 " + std::to_string(kMaxNesting) + "（循环引用或类型链过长）");
        }
        if (!ValidateOnce(desc)) {
            return false;
        }
        for (const std::string& ancestor : name_stack_) {
            if (ancestor == desc.name) {
                return Fail("嵌套类型出现环：'" + std::string(desc.name) +
                            "' 在自己的字段链里再次出现");
            }
        }
        NameStackGuard guard(&name_stack_, std::string(desc.name));

        const uint32_t max_alignment = detail::MaxAlignment(encoding_.version);
        bool produced_data = false;

        for (size_t i = 0; i < desc.field_count; ++i) {
            const idl::FieldDesc& field = desc.fields[i];
            if (detail::IsGeneratedTailPadding(desc, i)) {
                continue;  // CDR 不写尾部 ABI 填充
            }

            detail::Kind kind = detail::Kind::kAlign;
            if (detail::ResolvePrimitive(field.type_name, &kind)) {
                const uint32_t wire_size = detail::WireSize(kind);
                if (field.size == 0 || field.size % wire_size != 0) {
                    return Fail(FieldLabel(desc, i) + " 的 size=" + std::to_string(field.size) +
                                " 不是元素宽度 " + std::to_string(wire_size) + " 的整数倍");
                }
                const uint32_t count = field.size / wire_size;
                const uint64_t pod_offset = static_cast<uint64_t>(base_pod_offset) + field.offset;
                if (pod_offset > std::numeric_limits<uint32_t>::max() ||
                    field.size > std::numeric_limits<uint32_t>::max() - pod_offset) {
                    return Fail(FieldLabel(desc, i) + " 的 POD 偏移溢出 32 位");
                }
                const uint32_t effective_alignment = detail::WireAlignment(kind) < max_alignment
                                                         ? detail::WireAlignment(kind)
                                                         : max_alignment;
                if (!EmitAlign(effective_alignment)) {
                    return false;
                }
                if (!EmitScalar(kind, static_cast<uint32_t>(pod_offset), count)) {
                    return false;
                }
                produced_data = true;
                continue;
            }

            // 不是内建类型：按嵌套 TypeDesc 解析。
            idl::TypeDesc nested;
            if (!detail::LookupRegisteredType(field.type_name, &nested)) {
                return Fail(FieldLabel(desc, i) + " 的类型 '" +
                            std::string(field.type_name != nullptr ? field.type_name : "<null>") +
                            "' 不是内建类型，也没有 RegisterType");
            }
            if (nested.size == 0 || field.size == 0 || field.size % nested.size != 0) {
                return Fail(FieldLabel(desc, i) + " 的 size=" + std::to_string(field.size) +
                            " 不是嵌套类型 '" + std::string(nested.name) +
                            "' size=" + std::to_string(nested.size) + " 的整数倍");
            }
            const uint32_t element_count = field.size / nested.size;
            for (uint32_t element = 0; element < element_count; ++element) {
                const uint64_t pod_offset = static_cast<uint64_t>(base_pod_offset) + field.offset +
                                            static_cast<uint64_t>(element) * nested.size;
                if (pod_offset > std::numeric_limits<uint32_t>::max() ||
                    nested.size > std::numeric_limits<uint32_t>::max() - pod_offset) {
                    return Fail(FieldLabel(desc, i) + " 的 POD 偏移溢出 32 位");
                }
                // 嵌套结构体不做整体对齐：CDR 只要求每个成员按自己的对齐写到
                // 当前流偏移上（Cyclone DDS / Fast DDS 的生成代码都是这么做的）。
                // 结构体自身的 C++ alignof 不参与线格式。
                if (!BuildType(nested, static_cast<uint32_t>(pod_offset), depth + 1)) {
                    return false;
                }
                produced_data = true;
            }
        }

        if (!produced_data) {
            return Fail("类型 '" + std::string(desc.name) +
                        "' 没有可编码的数据字段（只有尾部填充？）");
        }
        return true;
    }

    bool EmitAlign(uint32_t alignment) {
        if (ops_.size() >= kMaxPlanOps) {
            return Fail("布局展开后的操作数超过上限（字段数组过大？）");
        }
        Op op;
        op.kind = detail::Kind::kAlign;
        op.alignment = static_cast<uint8_t>(alignment);
        ops_.push_back(op);
        return true;
    }

    bool EmitScalar(detail::Kind kind, uint32_t pod_offset, uint32_t count) {
        if (count == 0) {
            return Fail("内部错误：零长度线格式字段");
        }
        if (ops_.size() >= kMaxPlanOps) {
            return Fail("布局展开后的操作数超过上限（字段数组过大？）");
        }
        Op op;
        op.kind = kind;
        op.pod_offset = pod_offset;
        op.count = count;
        ops_.push_back(op);
        return true;
    }

    /// 把所有对齐与长度一次算好，存进 Op::stream_offset。编码 / 解码热路径因此
    /// 不需要再做取模，也保证了 Decode 的长度检查是唯一可能失败的关卡。
    bool Finalize() {
        size_t offset = 0;
        for (Op& op : ops_) {
            if (op.kind == detail::Kind::kAlign) {
                if (!detail::AlignUp(&offset, op.alignment)) {
                    return Fail("内部错误：对齐计算溢出");
                }
                continue;
            }
            op.stream_offset = offset;
            const uint64_t bytes = static_cast<uint64_t>(detail::WireSize(op.kind)) * op.count;
            if (bytes > std::numeric_limits<size_t>::max() - offset) {
                return Fail("编码长度溢出 size_t");
            }
            offset += static_cast<size_t>(bytes);
        }
        encoded_size_ = offset;
        return true;
    }

    void WriteOp(const Op& op, const std::byte* source, std::byte* destination) const {
        const std::byte* input = source + op.pod_offset;
        std::byte* output = destination + op.stream_offset;
        switch (op.kind) {
            case detail::Kind::kBytes1:
                std::memcpy(output, input, op.count);
                return;
            case detail::Kind::kBool:
                for (uint32_t i = 0; i < op.count; ++i) {
                    const uint8_t value = std::to_integer<uint8_t>(input[i]);
                    output[i] = static_cast<std::byte>(value != 0 ? 1 : 0);
                }
                return;
            case detail::Kind::kBytes2:
                for (uint32_t i = 0; i < op.count; ++i) {
                    const uint16_t value = detail::ToWire(detail::LoadPod<uint16_t>(input, i * 2u),
                                                          encoding_.endianness);
                    std::memcpy(output + i * 2u, &value, 2);
                }
                return;
            case detail::Kind::kBytes4:
                for (uint32_t i = 0; i < op.count; ++i) {
                    const uint32_t value = detail::ToWire(detail::LoadPod<uint32_t>(input, i * 4u),
                                                          encoding_.endianness);
                    std::memcpy(output + i * 4u, &value, 4);
                }
                return;
            case detail::Kind::kBytes8:
                for (uint32_t i = 0; i < op.count; ++i) {
                    const uint64_t value = detail::ToWire(detail::LoadPod<uint64_t>(input, i * 8u),
                                                          encoding_.endianness);
                    std::memcpy(output + i * 8u, &value, 8);
                }
                return;
            case detail::Kind::kAlign:
                return;
        }
    }

    void ReadOp(const Op& op, const std::byte* source, std::byte* destination) const {
        const std::byte* input = source + op.stream_offset;
        std::byte* output = destination + op.pod_offset;
        switch (op.kind) {
            case detail::Kind::kBytes1:
                std::memcpy(output, input, op.count);
                return;
            case detail::Kind::kBool:
                for (uint32_t i = 0; i < op.count; ++i) {
                    const bool value = std::to_integer<uint8_t>(input[i]) != 0;
                    std::memcpy(output + i, &value, 1);
                }
                return;
            case detail::Kind::kBytes2:
                for (uint32_t i = 0; i < op.count; ++i) {
                    uint16_t value;
                    std::memcpy(&value, input + i * 2u, 2);
                    value = detail::ToWire(value, encoding_.endianness);
                    std::memcpy(output + i * 2u, &value, 2);
                }
                return;
            case detail::Kind::kBytes4:
                for (uint32_t i = 0; i < op.count; ++i) {
                    uint32_t value;
                    std::memcpy(&value, input + i * 4u, 4);
                    value = detail::ToWire(value, encoding_.endianness);
                    std::memcpy(output + i * 4u, &value, 4);
                }
                return;
            case detail::Kind::kBytes8:
                for (uint32_t i = 0; i < op.count; ++i) {
                    uint64_t value;
                    std::memcpy(&value, input + i * 8u, 8);
                    value = detail::ToWire(value, encoding_.endianness);
                    std::memcpy(output + i * 8u, &value, 8);
                }
                return;
            case detail::Kind::kAlign:
                return;
        }
    }

    static std::string FieldLabel(const idl::TypeDesc& desc, size_t index) {
        std::string label = "类型 '" + std::string(desc.name != nullptr ? desc.name : "?") +
                            "' 的字段 #" + std::to_string(index);
        if (desc.fields != nullptr && desc.fields[index].name != nullptr) {
            label += " ('";
            label += desc.fields[index].name;
            label += "')";
        }
        return label;
    }

    std::vector<Op> ops_;
    std::vector<std::string> name_stack_;
    std::vector<std::string> validated_;
    size_t encoded_size_ = 0;
    Encoding encoding_{};
    std::string error_;
    bool valid_ = false;
};

/// 编码后的长度（用于预分配）。描述非法、嵌套类型未注册或参数非法时返回 0。
///
/// 注意：每次调用都会完整校验并展开布局；热路径请用 Codec::Compile 预编译。
inline size_t EncodedSize(const idl::TypeDesc& desc, Encoding enc) {
    const Codec codec = Codec::Compile(desc, enc, nullptr);
    return codec.valid() ? codec.encoded_size() : 0;
}

/// 四参数版本：默认 CDR_LE + XCDR1（ROS 2 / Fast DDS 的默认档位）。
inline size_t EncodedSize(const idl::TypeDesc& desc) {
    return EncodedSize(desc, Encoding{});
}

/// 把 POD 按 CDR 编码写入 buf。返回写入字节数；容量不足、描述非法或未注册嵌套
/// 类型时返回 0，且不写 buf。
inline size_t Encode(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap,
                     Encoding enc) {
    const Codec codec = Codec::Compile(desc, enc, nullptr);
    return codec.Encode(pod, buf, cap);
}

/// 四参数版本：`Encoding{}`（CDR_LE + XCDR1）。
inline size_t Encode(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap) {
    return Encode(desc, pod, buf, cap, Encoding{});
}

/// 从 CDR 解码到 POD。返回是否成功；截断、描述非法或参数为空时返回 false，
/// 且不写 POD。len 大于编码长度时忽略尾部多余字节。
inline bool Decode(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod,
                   Encoding enc) {
    const Codec codec = Codec::Compile(desc, enc, nullptr);
    return codec.Decode(buf, len, pod);
}

/// 四参数版本：`Encoding{}`（CDR_LE + XCDR1）。
inline bool Decode(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod) {
    return Decode(desc, buf, len, pod, Encoding{});
}

// ---------------------------------------------------------------------------
// DDS 封装头
// ---------------------------------------------------------------------------
// DDS 的序列化载荷前面有 4 字节 Encapsulation Header：
//   [0..1] representation identifier（大端：CDR_BE=0x0000 / CDR_LE=0x0001 /
//          CDR2_BE=0x0010 / CDR2_LE=0x0011）
//   [2..3] options（大端）。XCDR1 通常为 0；XCDR2 低 2 位表示尾部 padding 字节数。
// 载荷从第 4 字节开始，**对齐原点也在第 4 字节**。所以封装编码不是"先编码再拼
// 4 字节"，而是把载荷编码到 buf+4（这一点用 {uint64_t} 这种首字段 8 字节对齐的
// 类型最容易验证：如果从 buf 起算对齐，会多出 4 字节填充）。

/// 4 字节封装头 + 载荷的总长度。失败返回 0。
inline size_t EncapsulatedSize(const idl::TypeDesc& desc, Encoding enc = Encoding{}) {
    const Codec codec = Codec::Compile(desc, enc, nullptr);
    if (!codec.valid()) {
        return 0;
    }
    const size_t payload = codec.encoded_size();
    if (payload > std::numeric_limits<size_t>::max() - kEncapsulationHeaderSize) {
        return 0;
    }
    return kEncapsulationHeaderSize + payload;
}

/// 写封装头 + CDR 载荷。返回总字节数（>= 4）；容量不足或描述非法返回 0，且不写 buf。
inline size_t EncodeEncapsulated(const idl::TypeDesc& desc, const void* pod, std::byte* buf,
                                 size_t cap, Encoding enc = Encoding{}) {
    const Codec codec = Codec::Compile(desc, enc, nullptr);
    if (!codec.valid()) {
        return 0;
    }
    if (pod == nullptr || buf == nullptr) {
        return 0;  // 先检查，保证失败时一个字节都不写
    }
    const size_t payload = codec.encoded_size();
    if (payload > std::numeric_limits<size_t>::max() - kEncapsulationHeaderSize ||
        cap < kEncapsulationHeaderSize + payload) {
        return 0;
    }
    const uint16_t representation = detail::RepresentationId(enc);
    // identifier 与 options 都按大端写，且与载荷端序无关。
    buf[0] = static_cast<std::byte>((representation >> 8) & 0xFFu);
    buf[1] = static_cast<std::byte>(representation & 0xFFu);
    buf[2] = std::byte{0};
    buf[3] = std::byte{0};
    if (codec.Encode(pod, buf + kEncapsulationHeaderSize, cap - kEncapsulationHeaderSize) !=
        payload) {
        return 0;
    }
    return kEncapsulationHeaderSize + payload;
}

/// 读封装头 + CDR 载荷。成功返回 true；`enc` 非空时回填从封装头解析出的编码。
/// 未知 representation、头部截断或载荷截断返回 false，且不写 POD。
inline bool DecodeEncapsulated(const idl::TypeDesc& desc, const std::byte* buf, size_t len,
                               void* pod, Encoding* enc = nullptr) {
    if (buf == nullptr || len < kEncapsulationHeaderSize) {
        return false;
    }
    const uint16_t representation = static_cast<uint16_t>((std::to_integer<uint16_t>(buf[0]) << 8) |
                                                          std::to_integer<uint16_t>(buf[1]));
    Encoding decoded{};
    switch (representation) {
        case 0x0000u:
            decoded = kCdrBE;
            break;
        case 0x0001u:
            decoded = kCdrLE;
            break;
        case 0x0010u:
            decoded = kCdr2BE;
            break;
        case 0x0011u:
            decoded = kCdr2LE;
            break;
        default:
            return false;
    }
    // options 目前不参与解码：XCDR2 的低 2 位是尾部 padding 数，而 Decode 本身
    // 允许 len 大于编码长度，尾部 padding 会被自然忽略。
    const Codec codec = Codec::Compile(desc, decoded, nullptr);
    if (!codec.valid()) {
        return false;
    }
    if (!codec.Decode(buf + kEncapsulationHeaderSize, len - kEncapsulationHeaderSize, pod)) {
        return false;
    }
    if (enc != nullptr) {
        *enc = decoded;
    }
    return true;
}

/// 有界类型名。无上界的 string / sequence 直接拒绝，热路径不按元素分配。
enum class BoundedKind { kOther, kString, kSequence, kEnum, kOptional, kUnbounded };

struct BoundedType {
    BoundedKind kind = BoundedKind::kOther;
    uint32_t bound = 0;
    const char* element = "";
};

inline BoundedType ParseBoundedType(const char* type_name) {
    BoundedType out;
    if (type_name == nullptr) {
        return out;
    }
    const std::string text(type_name);
    if (text == "string" || text == "sequence") {
        out.kind = BoundedKind::kUnbounded;
        return out;
    }
    if (text == "enum") {
        out.kind = BoundedKind::kEnum;
        out.bound = 4;
        return out;
    }
    auto take_bound = [](const std::string& body, uint32_t* bound) {
        if (body.empty()) {
            return false;
        }
        char* end = nullptr;
        const unsigned long value = std::strtoul(body.c_str(), &end, 10);
        if (end == nullptr || *end != '\0' || value == 0 || value > 65535ul) {
            return false;
        }
        *bound = static_cast<uint32_t>(value);
        return true;
    };
    if (text.rfind("string<", 0) == 0 && text.back() == '>') {
        uint32_t bound = 0;
        if (!take_bound(text.substr(7, text.size() - 8), &bound)) {
            out.kind = BoundedKind::kUnbounded;
            return out;
        }
        out.kind = BoundedKind::kString;
        out.bound = bound;
        return out;
    }
    if (text.rfind("sequence<", 0) == 0 && text.back() == '>') {
        const std::string body = text.substr(9, text.size() - 10);
        const auto comma = body.rfind(',');
        if (comma == std::string::npos) {
            out.kind = BoundedKind::kUnbounded;
            return out;
        }
        uint32_t bound = 0;
        if (!take_bound(body.substr(comma + 1), &bound)) {
            out.kind = BoundedKind::kUnbounded;
            return out;
        }
        out.kind = BoundedKind::kSequence;
        out.bound = bound;
        return out;
    }
    if (text.rfind("optional<", 0) == 0 && text.back() == '>') {
        out.kind = BoundedKind::kOptional;
        out.bound = 1;
        return out;
    }
    return out;
}

/// 有界 string：uint32 长度 + 字节，不分配。bound 含结尾前的最大字符数。
inline bool EncodeBoundedString(uint8_t* out, size_t cap, size_t* written, const char* text,
                                uint32_t bound) {
    if (out == nullptr || written == nullptr || bound == 0) {
        return false;
    }
    const size_t n = text == nullptr ? 0 : std::strlen(text);
    if (n > bound || cap < 4 + n) {
        return false;
    }
    const uint32_t len = static_cast<uint32_t>(n);
    std::memcpy(out, &len, 4);
    if (n != 0) {
        std::memcpy(out + 4, text, n);
    }
    *written = 4 + n;
    return true;
}

inline bool DecodeBoundedString(const uint8_t* in, size_t len, uint32_t bound, char* out,
                                size_t out_cap, uint32_t* out_len) {
    if (in == nullptr || out == nullptr || out_len == nullptr || len < 4 || bound == 0) {
        return false;
    }
    uint32_t n = 0;
    std::memcpy(&n, in, 4);
    if (n > bound || 4u + n > len || out_cap < static_cast<size_t>(n) + 1) {
        return false;
    }
    if (n != 0) {
        std::memcpy(out, in + 4, n);
    }
    out[n] = '\0';
    *out_len = n;
    return true;
}

/// 未知成员的 DHEADER：只跳过声明的字节数，不解释内容。
inline bool SkipUnknownMember(size_t* offset, size_t len, uint32_t dheader) {
    if (offset == nullptr || *offset > len || dheader > len - *offset) {
        return false;
    }
    *offset += dheader;
    return true;
}

}  // namespace cdr
}  // namespace keel
