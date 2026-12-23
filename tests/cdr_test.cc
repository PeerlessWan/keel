// Keel CDR 编解码测试：往返、黄金字节、对齐、嵌套、定长数组、边界、非法描述、吞吐。
//
// 只依赖 keel/cdr.h 与 keel/idl.h，不依赖 PAL / 共享内存 / 线程，可独立运行。
//
// 覆盖（对应任务书的九条）：
//   1. 标量往返：uint8/16/32/64、int8/16/32/64、float、double、bool，LE/BE + XCDR1/XCDR2
//   2. 跨字节序：Python struct 生成的黄金字节（CDR_BE / CDR_LE）逐字节比对；
//      Decode 解析同一段字节，Encode 输出与它完全一致
//   3. 对齐：{uint8, uint64} 在 XCDR1 下 16（1+7+8），XCDR2 下 12（1+3+8）；
//      {uint32, uint64} 的 uint64 在偏移 4 时必须跳到 8（XCDR1）；另测 sizeof != CDR 长度
//   4. 嵌套结构体：递归字段、嵌套结构体对齐、结构体数组的逐元素对齐
//   5. 定长数组：float[8]、uint8[7]、结构体数组
//   6. 容量不足：Encode 返回 0，缓冲区一个字节都不改
//   7. 截断输入：Decode 返回 false，POD 一个字节都不改；尾部多余字节被忽略
//   8. 与 idl::Validate 一致：id 层非法 -> CDR 拒绝；id 层合法但 CDR 不支持的模型 -> 明确拒绝
//   9. 性能：1024 字节的 BigFrame 编解码吞吐（MB/s）
//
// 退出码 0 表示全部通过。

#include "keel/cdr.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

// 吞吐测量走单独的翻译单元（tests/cdr_bench_helper.cc），避免编译器把编解码
// 提到基准循环之外。这里只声明外部符号，看不到实现。
namespace keel_cdr_bench {

size_t Encode(const keel::cdr::Codec& codec, const void* pod, std::byte* buf, size_t cap);
bool Decode(const keel::cdr::Codec& codec, const std::byte* buf, size_t len, void* pod);
size_t EncodeFree(const keel::idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap,
                  keel::cdr::Encoding encoding);
bool DecodeFree(const keel::idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod,
                keel::cdr::Encoding encoding);

}  // namespace keel_cdr_bench

namespace cdr_test {

// ---------------------------------------------------------------- 被测类型

/// 所有标量各一个。声明的顺序刻意制造 C++ 布局空洞，用来区分 POD 偏移与 CDR 偏移。
struct Scalars {
    uint8_t u8;
    uint16_t u16;
    uint32_t u32;
    uint64_t u64;
    int8_t i8;
    int16_t i16;
    int32_t i32;
    int64_t i64;
    float f32;
    double f64;
    bool flag;
    uint8_t tail_padding[7];  // gen_idl 风格的尾部填充：CDR 必须跳过
};

/// sizeof=16，b 在 POD 里偏移 8。XCDR1 编码 16，XCDR2 编码 12。
struct AlignProbe {
    uint8_t a;
    uint64_t b;
};

/// 用于证明"uint64 在流偏移 4 时要跳到 8"（XCDR1），而 XCDR2 不跳。
struct OffsetProbe {
    uint32_t a;
    uint64_t b;
};

/// sizeof=8，但 CDR 只编码 a(4)+b(1)=5：尾部填充不属于线格式。
struct TailProbe {
    uint32_t a;
    uint8_t b;
    uint8_t tail_padding[3];
};

/// 真实数据字段碰巧叫 tail_padding：它不在字段表末尾，不能被当成 ABI 填充跳过。
struct PaddingNamedData {
    uint8_t tail_padding[2];
    uint8_t b;
};

/// 嵌套结构体。
struct Pose {
    float x;
    float y;
    float z;
    float w;
};

struct NavState {
    uint64_t stamp;
    Pose pose;
    uint32_t mode;
    uint8_t armed;
    uint8_t tail_padding[3];
};

/// 首字段是 uint8、但整体对齐是 8：用来验证嵌套结构体必须按"成员最大对齐"对齐，
/// 而不是简单地接着上一个字段写。
struct Inner {
    uint8_t a;
    uint16_t b;
    uint64_t c;
};

struct Outer {
    uint32_t tag;
    Inner inner;
};

/// CDR 长度 9、对齐 8：结构体编码长度不是对齐的倍数。数组不做元素级整体对齐，
/// 下一个元素的字段各自按自己的对齐写。
struct LongTail {
    uint64_t a;
    uint8_t b;
    uint8_t tail_padding[7];
};

struct LongTailPair {
    LongTail items[2];
};

/// 线格式长度不是对齐的倍数（a1 + pad7 + b8 + c1 = 17），且首字段只有 1 字节。
/// 数组的下一个元素**不会**先按 alignof(Weird)=8 对齐，而是从 17 开始写 a，
/// 再让 b 自己对齐到 24。这是 Cyclone DDS / Fast DDS 的实际行为。
struct Weird {
    uint8_t a;
    uint64_t b;
    uint8_t c;
    uint8_t tail_padding[7];
};

struct WeirdPair {
    Weird items[2];
};

/// 定长数组：float[8] 在 CDR 里不写长度前缀。
struct SensorFrame {
    uint64_t stamp;
    float samples[8];
    uint32_t channel;
    uint32_t dropped;
};

/// 1 KB 性能样本：sizeof=1024，CDR=1020（尾部 4 字节填充不编码）。
struct BigFrame {
    uint64_t seq;
    double samples[64];
    uint32_t status[64];
    uint8_t payload[240];
    uint32_t crc;
    uint8_t tail_padding[4];
};

/// 非法 / 边界描述用的小类型。
struct Dummy4 {
    uint32_t v;
};

struct Dummy8 {
    uint64_t v;
};

struct Six {
    uint8_t v[6];
};

/// 定长字节数组：元素对齐 1，编码就是 memcpy 语义。
struct ByteBlob {
    uint8_t bytes[7];
};

// ---------------------------------------------------------- 布局钉子（x86-64 / aarch64）

static_assert(sizeof(Scalars) == 56, "Scalars 的 sizeof 变了，黄金字节需要同步");
static_assert(alignof(Scalars) == 8, "Scalars 的 alignof 变了");
static_assert(offsetof(Scalars, u8) == 0, "Scalars.u8 offset");
static_assert(offsetof(Scalars, u16) == 2, "Scalars.u16 offset");
static_assert(offsetof(Scalars, u32) == 4, "Scalars.u32 offset");
static_assert(offsetof(Scalars, u64) == 8, "Scalars.u64 offset");
static_assert(offsetof(Scalars, i8) == 16, "Scalars.i8 offset");
static_assert(offsetof(Scalars, i16) == 18, "Scalars.i16 offset");
static_assert(offsetof(Scalars, i32) == 20, "Scalars.i32 offset");
static_assert(offsetof(Scalars, i64) == 24, "Scalars.i64 offset");
static_assert(offsetof(Scalars, f32) == 32, "Scalars.f32 offset");
static_assert(offsetof(Scalars, f64) == 40, "Scalars.f64 offset");
static_assert(offsetof(Scalars, flag) == 48, "Scalars.flag offset");
static_assert(offsetof(Scalars, tail_padding) == 49, "Scalars 尾部填充 offset");

static_assert(sizeof(AlignProbe) == 16, "AlignProbe 的 sizeof 变了");
static_assert(offsetof(AlignProbe, b) == 8, "AlignProbe.b offset");
static_assert(sizeof(OffsetProbe) == 16, "OffsetProbe 的 sizeof 变了");
static_assert(offsetof(OffsetProbe, b) == 8, "OffsetProbe.b offset");
static_assert(sizeof(TailProbe) == 8, "TailProbe 的 sizeof 变了");
static_assert(offsetof(TailProbe, tail_padding) == 5, "TailProbe 尾部填充 offset");
static_assert(sizeof(PaddingNamedData) == 3, "PaddingNamedData 的 sizeof 变了");

static_assert(sizeof(Pose) == 16, "Pose 的 sizeof 变了");
static_assert(sizeof(NavState) == 32, "NavState 的 sizeof 变了");
static_assert(offsetof(NavState, pose) == 8, "NavState.pose offset");
static_assert(sizeof(Inner) == 16, "Inner 的 sizeof 变了");
static_assert(sizeof(Outer) == 24, "Outer 的 sizeof 变了");
static_assert(offsetof(Outer, inner) == 8, "Outer.inner offset");
static_assert(sizeof(LongTail) == 16, "LongTail 的 sizeof 变了");
static_assert(sizeof(LongTailPair) == 32, "LongTailPair 的 sizeof 变了");
static_assert(sizeof(Weird) == 24, "Weird 的 sizeof 变了");
static_assert(sizeof(WeirdPair) == 48, "WeirdPair 的 sizeof 变了");
static_assert(sizeof(SensorFrame) == 48, "SensorFrame 的 sizeof 变了");
static_assert(sizeof(BigFrame) == 1024, "BigFrame 的 sizeof 变了");
static_assert(offsetof(BigFrame, crc) == 1016, "BigFrame.crc offset");
static_assert(offsetof(BigFrame, tail_padding) == 1020, "BigFrame 尾部填充 offset");

}  // namespace cdr_test

// 嵌套字段的 type_name 注册：必须在字段表之前、全局作用域。
namespace keel {
namespace idl {

template <>
struct TypeName<cdr_test::Pose> {
    static constexpr const char* value = "Pose";
};

template <>
struct TypeName<cdr_test::Inner> {
    static constexpr const char* value = "Inner";
};

template <>
struct TypeName<cdr_test::LongTail> {
    static constexpr const char* value = "LongTail";
};

template <>
struct TypeName<cdr_test::Weird> {
    static constexpr const char* value = "Weird";
};

}  // namespace idl
}  // namespace keel

namespace cdr_test {

template <typename T, size_t N>
constexpr size_t CountOf(const T (&)[N]) {
    return N;
}

// ---------------------------------------------------------------- 描述表

constexpr keel::idl::FieldDesc kScalarsFields[] = {
    KEEL_FIELD(Scalars, u8),  KEEL_FIELD(Scalars, u16),  KEEL_FIELD(Scalars, u32),
    KEEL_FIELD(Scalars, u64), KEEL_FIELD(Scalars, i8),   KEEL_FIELD(Scalars, i16),
    KEEL_FIELD(Scalars, i32), KEEL_FIELD(Scalars, i64),  KEEL_FIELD(Scalars, f32),
    KEEL_FIELD(Scalars, f64), KEEL_FIELD(Scalars, flag), KEEL_FIELD(Scalars, tail_padding),
};
constexpr keel::idl::TypeDesc kScalarsDesc =
    keel::idl::MakeTypeDesc<Scalars>("Scalars", kScalarsFields, CountOf(kScalarsFields));

constexpr keel::idl::FieldDesc kAlignFields[] = {
    KEEL_FIELD(AlignProbe, a),
    KEEL_FIELD(AlignProbe, b),
};
constexpr keel::idl::TypeDesc kAlignDesc =
    keel::idl::MakeTypeDesc<AlignProbe>("AlignProbe", kAlignFields, CountOf(kAlignFields));

constexpr keel::idl::FieldDesc kOffsetFields[] = {
    KEEL_FIELD(OffsetProbe, a),
    KEEL_FIELD(OffsetProbe, b),
};
constexpr keel::idl::TypeDesc kOffsetDesc =
    keel::idl::MakeTypeDesc<OffsetProbe>("OffsetProbe", kOffsetFields, CountOf(kOffsetFields));

constexpr keel::idl::FieldDesc kTailFields[] = {
    KEEL_FIELD(TailProbe, a),
    KEEL_FIELD(TailProbe, b),
    KEEL_FIELD(TailProbe, tail_padding),
};
constexpr keel::idl::TypeDesc kTailDesc =
    keel::idl::MakeTypeDesc<TailProbe>("TailProbe", kTailFields, CountOf(kTailFields));

constexpr keel::idl::FieldDesc kPaddingNamedFields[] = {
    KEEL_FIELD(PaddingNamedData, tail_padding),
    KEEL_FIELD(PaddingNamedData, b),
};
constexpr keel::idl::TypeDesc kPaddingNamedDesc = keel::idl::MakeTypeDesc<PaddingNamedData>(
    "PaddingNamedData", kPaddingNamedFields, CountOf(kPaddingNamedFields));

constexpr keel::idl::FieldDesc kPoseFields[] = {
    KEEL_FIELD(Pose, x),
    KEEL_FIELD(Pose, y),
    KEEL_FIELD(Pose, z),
    KEEL_FIELD(Pose, w),
};
constexpr keel::idl::TypeDesc kPoseDesc =
    keel::idl::MakeTypeDesc<Pose>("Pose", kPoseFields, CountOf(kPoseFields));

constexpr keel::idl::FieldDesc kNavFields[] = {
    KEEL_FIELD(NavState, stamp), KEEL_FIELD(NavState, pose),         KEEL_FIELD(NavState, mode),
    KEEL_FIELD(NavState, armed), KEEL_FIELD(NavState, tail_padding),
};
constexpr keel::idl::TypeDesc kNavDesc =
    keel::idl::MakeTypeDesc<NavState>("NavState", kNavFields, CountOf(kNavFields));

constexpr keel::idl::FieldDesc kInnerFields[] = {
    KEEL_FIELD(Inner, a),
    KEEL_FIELD(Inner, b),
    KEEL_FIELD(Inner, c),
};
constexpr keel::idl::TypeDesc kInnerDesc =
    keel::idl::MakeTypeDesc<Inner>("Inner", kInnerFields, CountOf(kInnerFields));

constexpr keel::idl::FieldDesc kOuterFields[] = {
    KEEL_FIELD(Outer, tag),
    KEEL_FIELD(Outer, inner),
};
constexpr keel::idl::TypeDesc kOuterDesc =
    keel::idl::MakeTypeDesc<Outer>("Outer", kOuterFields, CountOf(kOuterFields));

constexpr keel::idl::FieldDesc kLongTailFields[] = {
    KEEL_FIELD(LongTail, a),
    KEEL_FIELD(LongTail, b),
    KEEL_FIELD(LongTail, tail_padding),
};
constexpr keel::idl::TypeDesc kLongTailDesc =
    keel::idl::MakeTypeDesc<LongTail>("LongTail", kLongTailFields, CountOf(kLongTailFields));

constexpr keel::idl::FieldDesc kLongTailPairFields[] = {
    KEEL_FIELD(LongTailPair, items),
};
constexpr keel::idl::TypeDesc kLongTailPairDesc = keel::idl::MakeTypeDesc<LongTailPair>(
    "LongTailPair", kLongTailPairFields, CountOf(kLongTailPairFields));

constexpr keel::idl::FieldDesc kWeirdFields[] = {
    KEEL_FIELD(Weird, a),
    KEEL_FIELD(Weird, b),
    KEEL_FIELD(Weird, c),
    KEEL_FIELD(Weird, tail_padding),
};
constexpr keel::idl::TypeDesc kWeirdDesc =
    keel::idl::MakeTypeDesc<Weird>("Weird", kWeirdFields, CountOf(kWeirdFields));

constexpr keel::idl::FieldDesc kWeirdPairFields[] = {
    KEEL_FIELD(WeirdPair, items),
};
constexpr keel::idl::TypeDesc kWeirdPairDesc =
    keel::idl::MakeTypeDesc<WeirdPair>("WeirdPair", kWeirdPairFields, CountOf(kWeirdPairFields));

constexpr keel::idl::FieldDesc kSensorFields[] = {
    KEEL_FIELD(SensorFrame, stamp),
    KEEL_FIELD(SensorFrame, samples),
    KEEL_FIELD(SensorFrame, channel),
    KEEL_FIELD(SensorFrame, dropped),
};
constexpr keel::idl::TypeDesc kSensorDesc =
    keel::idl::MakeTypeDesc<SensorFrame>("SensorFrame", kSensorFields, CountOf(kSensorFields));

constexpr keel::idl::FieldDesc kBigFields[] = {
    KEEL_FIELD(BigFrame, seq),    KEEL_FIELD(BigFrame, samples),
    KEEL_FIELD(BigFrame, status), KEEL_FIELD(BigFrame, payload),
    KEEL_FIELD(BigFrame, crc),    KEEL_FIELD(BigFrame, tail_padding),
};
constexpr keel::idl::TypeDesc kBigDesc =
    keel::idl::MakeTypeDesc<BigFrame>("BigFrame", kBigFields, CountOf(kBigFields));

constexpr keel::idl::FieldDesc kDummy4Fields[] = {
    KEEL_FIELD(Dummy4, v),
};
constexpr keel::idl::TypeDesc kDummy4Desc =
    keel::idl::MakeTypeDesc<Dummy4>("Dummy4", kDummy4Fields, CountOf(kDummy4Fields));

constexpr keel::idl::FieldDesc kDummy8Fields[] = {
    KEEL_FIELD(Dummy8, v),
};
constexpr keel::idl::TypeDesc kDummy8Desc =
    keel::idl::MakeTypeDesc<Dummy8>("Dummy8", kDummy8Fields, CountOf(kDummy8Fields));

constexpr keel::idl::FieldDesc kSixFields[] = {
    KEEL_FIELD(Six, v),
};
constexpr keel::idl::TypeDesc kSixDesc =
    keel::idl::MakeTypeDesc<Six>("Six", kSixFields, CountOf(kSixFields));

constexpr keel::idl::FieldDesc kBlobFields[] = {
    KEEL_FIELD(ByteBlob, bytes),
};
constexpr keel::idl::TypeDesc kBlobDesc =
    keel::idl::MakeTypeDesc<ByteBlob>("ByteBlob", kBlobFields, CountOf(kBlobFields));

// ---------------------------------------------------------------- 断言工具

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_MSG(cond, message)                                                           \
    do {                                                                                   \
        if (!(cond)) {                                                                     \
            std::printf("  FAIL %s:%d  %s  [%s]\n", __FILE__, __LINE__, #cond, (message)); \
            ++g_failures;                                                                  \
        }                                                                                  \
    } while (0)

unsigned ByteAt(const std::byte* data, size_t offset) {
    return static_cast<unsigned>(std::to_integer<uint8_t>(data[offset]));
}

void PrintHex(const char* label, const uint8_t* data, size_t size) {
    std::printf("    %s:", label);
    for (size_t i = 0; i < size; ++i) {
        if (i % 12 == 0) {
            std::printf("\n      ");
        }
        std::printf("%02X ", static_cast<unsigned>(data[i]));
    }
    std::printf("\n");
}

void PrintHexBytes(const char* label, const std::byte* data, size_t size) {
    std::printf("    %s:", label);
    for (size_t i = 0; i < size; ++i) {
        if (i % 12 == 0) {
            std::printf("\n      ");
        }
        std::printf("%02X ", ByteAt(data, i));
    }
    std::printf("\n");
}

void CheckBytes(const char* label, const uint8_t* expected, const std::byte* actual, size_t size) {
    if (std::memcmp(expected, actual, size) == 0) {
        return;
    }
    ++g_failures;
    std::printf("  FAIL %s: 字节不一致（%llu 字节）\n", label,
                static_cast<unsigned long long>(size));
    PrintHex("expected", expected, size);
    PrintHexBytes("actual  ", actual, size);
}

bool SameBytes(const std::byte* a, const std::byte* b, size_t size) {
    return std::memcmp(a, b, size) == 0;
}

// ---------------------------------------------------------------- 样本填充

void FillScalars(Scalars* value) {
    value->u8 = 0xAB;
    value->u16 = 0x1234;
    value->u32 = 0x89ABCDEFu;
    value->u64 = 0x0123456789ABCDEFull;
    value->i8 = -128;
    value->i16 = -32768;
    value->i32 = -2147483647;
    value->i64 = -81985529216486895ll;  // -0x0123456789ABCDEF
    value->f32 = 1.5f;                  // 0x3FC00000
    value->f64 = -2.0;                  // 0xC000000000000000
    value->flag = true;
    for (size_t i = 0; i < sizeof(value->tail_padding); ++i) {
        value->tail_padding[i] = 0;
    }
}

void CheckScalarsEqual(const Scalars& expected, const Scalars& actual) {
    CHECK(expected.u8 == actual.u8);
    CHECK(expected.u16 == actual.u16);
    CHECK(expected.u32 == actual.u32);
    CHECK(expected.u64 == actual.u64);
    CHECK(expected.i8 == actual.i8);
    CHECK(expected.i16 == actual.i16);
    CHECK(expected.i32 == actual.i32);
    CHECK(expected.i64 == actual.i64);
    CHECK(expected.f32 == actual.f32);
    CHECK(expected.f64 == actual.f64);
    CHECK(expected.flag == actual.flag);
}

// ---------------------------------------------------------------- 黄金字节
//
// 由 Python 的 struct 模块生成（docs/32-cdr.md §5 记录了生成命令）：
//   u8=0xAB, u16=0x1234, u32=0x89ABCDEF, u64=0x0123456789ABCDEF,
//   i8=-128, i16=-32768, i32=-2147483647, i64=-0x0123456789ABCDEF,
//   f32=1.5f, f64=-2.0, flag=true, 尾部填充 7 字节不编码。
//
// XCDR1：49 字节。XCDR2 把 f64 的对齐从 8 降到 4，所以是 45 字节。

constexpr uint8_t kScalarsCdrBe[] = {
    0xAB, 0x00, 0x12, 0x34, 0x89, 0xAB, 0xCD, 0xEF, 0x01, 0x23, 0x45, 0x67, 0x89,
    0xAB, 0xCD, 0xEF, 0x80, 0x00, 0x80, 0x00, 0x80, 0x00, 0x00, 0x01, 0xFE, 0xDC,
    0xBA, 0x98, 0x76, 0x54, 0x32, 0x11, 0x3F, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
};
constexpr uint8_t kScalarsCdrLe[] = {
    0xAB, 0x00, 0x34, 0x12, 0xEF, 0xCD, 0xAB, 0x89, 0xEF, 0xCD, 0xAB, 0x89, 0x67,
    0x45, 0x23, 0x01, 0x80, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00, 0x80, 0x11, 0x32,
    0x54, 0x76, 0x98, 0xBA, 0xDC, 0xFE, 0x00, 0x00, 0xC0, 0x3F, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x01,
};
constexpr uint8_t kScalarsCdr2Be[] = {
    0xAB, 0x00, 0x12, 0x34, 0x89, 0xAB, 0xCD, 0xEF, 0x01, 0x23, 0x45, 0x67, 0x89, 0xAB, 0xCD,
    0xEF, 0x80, 0x00, 0x80, 0x00, 0x80, 0x00, 0x00, 0x01, 0xFE, 0xDC, 0xBA, 0x98, 0x76, 0x54,
    0x32, 0x11, 0x3F, 0xC0, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
};
constexpr uint8_t kScalarsCdr2Le[] = {
    0xAB, 0x00, 0x34, 0x12, 0xEF, 0xCD, 0xAB, 0x89, 0xEF, 0xCD, 0xAB, 0x89, 0x67, 0x45, 0x23,
    0x01, 0x80, 0x00, 0x00, 0x80, 0x01, 0x00, 0x00, 0x80, 0x11, 0x32, 0x54, 0x76, 0x98, 0xBA,
    0xDC, 0xFE, 0x00, 0x00, 0xC0, 0x3F, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xC0, 0x01,
};

static_assert(sizeof(kScalarsCdrBe) == 49, "XCDR1 BE 黄金字节长度");
static_assert(sizeof(kScalarsCdrLe) == 49, "XCDR1 LE 黄金字节长度");
static_assert(sizeof(kScalarsCdr2Be) == 45, "XCDR2 BE 黄金字节长度");
static_assert(sizeof(kScalarsCdr2Le) == 45, "XCDR2 LE 黄金字节长度");

struct Golden {
    keel::cdr::Encoding encoding;
    const uint8_t* bytes;
    size_t size;
    const char* label;
};

// ---------------------------------------------------------------- 1. 标量往返

void TestScalarRoundTrip() {
    std::printf("[case] 标量往返：11 种标量 × LE/BE × XCDR1/XCDR2\n");
    Scalars input;
    FillScalars(&input);

    const keel::cdr::Encoding encodings[] = {
        keel::cdr::kCdrLE,
        keel::cdr::kCdrBE,
        keel::cdr::kCdr2LE,
        keel::cdr::kCdr2BE,
    };
    for (const keel::cdr::Encoding& encoding : encodings) {
        std::string error;
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kScalarsDesc, encoding, &error);
        CHECK_MSG(codec.valid(), error.c_str());
        if (!codec.valid()) {
            continue;
        }
        CHECK(codec.encoded_size() == (encoding.version == keel::cdr::Version::kXcdr1 ? 49u : 45u));

        std::array<std::byte, 96> buffer{};
        const size_t written = codec.Encode(&input, buffer.data(), buffer.size());
        CHECK(written == codec.encoded_size());

        Scalars output{};
        CHECK(codec.Decode(buffer.data(), written, &output));
        CheckScalarsEqual(input, output);

        // 自由函数走的是"每次重新编译布局"的路径，结果必须与 Codec 一致。
        std::array<std::byte, 96> buffer_free{};
        const size_t written_free = keel::cdr::Encode(kScalarsDesc, &input, buffer_free.data(),
                                                      buffer_free.size(), encoding);
        CHECK(written_free == written);
        CHECK(SameBytes(buffer.data(), buffer_free.data(), written));
        Scalars output_free{};
        CHECK(keel::cdr::Decode(kScalarsDesc, buffer_free.data(), written_free, &output_free,
                                encoding));
        CheckScalarsEqual(input, output_free);
    }
}

// ---------------------------------------------------------------- 2. 黄金字节

void TestKnownBytes() {
    std::printf("[case] 跨字节序：Python 生成的 CDR 字节 → Decode；Encode → 同一段字节\n");
    Scalars input;
    FillScalars(&input);

    const Golden goldens[] = {
        {keel::cdr::kCdrBE, kScalarsCdrBe, sizeof(kScalarsCdrBe), "XCDR1 BE"},
        {keel::cdr::kCdrLE, kScalarsCdrLe, sizeof(kScalarsCdrLe), "XCDR1 LE"},
        {keel::cdr::kCdr2BE, kScalarsCdr2Be, sizeof(kScalarsCdr2Be), "XCDR2 BE"},
        {keel::cdr::kCdr2LE, kScalarsCdr2Le, sizeof(kScalarsCdr2Le), "XCDR2 LE"},
    };

    for (const Golden& golden : goldens) {
        std::string error;
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kScalarsDesc, golden.encoding, &error);
        CHECK_MSG(codec.valid(), error.c_str());
        if (!codec.valid()) {
            continue;
        }

        // (a) Decode 已知字节。
        Scalars decoded{};
        CHECK_MSG(
            codec.Decode(reinterpret_cast<const std::byte*>(golden.bytes), golden.size, &decoded),
            golden.label);
        CheckScalarsEqual(input, decoded);

        // (b) Encode 的输出必须逐字节等于黄金字节。
        std::array<std::byte, 64> buffer{};
        const size_t written = codec.Encode(&input, buffer.data(), buffer.size());
        CHECK(written == golden.size);
        CheckBytes(golden.label, golden.bytes, buffer.data(), golden.size);

        // (c) 尾部多余字节不影响解码（网关固定帧长会在右侧补 0）。
        std::array<std::byte, 64> padded{};
        std::memcpy(padded.data(), golden.bytes, golden.size);
        std::memset(padded.data() + golden.size, 0x5A, 8);
        Scalars decoded_padded{};
        CHECK(codec.Decode(padded.data(), golden.size + 8, &decoded_padded));
        CheckScalarsEqual(input, decoded_padded);
    }
}

// ---------------------------------------------------------------- 3. 对齐

void TestAlignment() {
    std::printf("[case] 对齐：XCDR1 {uint8,uint64}=16；XCDR2=12（任务书的 12 是 XCDR2 口径）\n");

    AlignProbe probe{0x12, 0x0102030405060708ull};
    {
        std::string error;
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kAlignDesc, keel::cdr::kCdrLE, &error);
        CHECK_MSG(codec.valid(), error.c_str());
        CHECK(codec.encoded_size() == 16);  // 1 + 7(pad) + 8
        CHECK(codec.encoded_size() != 12);  // 12 是 XCDR2

        std::array<std::byte, 32> buffer{};
        CHECK(codec.Encode(&probe, buffer.data(), buffer.size()) == 16);
        CHECK(ByteAt(buffer.data(), 0) == 0x12);
        for (size_t i = 1; i < 8; ++i) {
            CHECK(ByteAt(buffer.data(), i) == 0x00);
        }
        CHECK(ByteAt(buffer.data(), 8) == 0x08);  // uint64 从偏移 8 开始（LE 低字节）
        CHECK(ByteAt(buffer.data(), 15) == 0x01);
    }
    {
        std::string error;
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kAlignDesc, keel::cdr::kCdr2LE, &error);
        CHECK_MSG(codec.valid(), error.c_str());
        CHECK(codec.encoded_size() == 12);  // 1 + 3(pad) + 8：任务书里的 12
        std::array<std::byte, 32> buffer{};
        CHECK(codec.Encode(&probe, buffer.data(), buffer.size()) == 12);
        CHECK(ByteAt(buffer.data(), 0) == 0x12);
        for (size_t i = 1; i < 4; ++i) {
            CHECK(ByteAt(buffer.data(), i) == 0x00);
        }
        CHECK(ByteAt(buffer.data(), 4) == 0x08);
        CHECK(ByteAt(buffer.data(), 11) == 0x01);
    }

    std::printf("[case] uint64 在流偏移 4：XCDR1 跳到 8；XCDR2 留在 4\n");
    OffsetProbe offset{0x11223344u, 0x0102030405060708ull};
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kOffsetDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 16);
        std::array<std::byte, 32> buffer{};
        CHECK(codec.Encode(&offset, buffer.data(), buffer.size()) == 16);
        for (size_t i = 4; i < 8; ++i) {
            CHECK(ByteAt(buffer.data(), i) == 0x00);
        }
        CHECK(ByteAt(buffer.data(), 8) == 0x08);  // 跳过了 [4,8)
        CHECK(ByteAt(buffer.data(), 15) == 0x01);
        OffsetProbe decoded{};
        CHECK(codec.Decode(buffer.data(), buffer.size(), &decoded));
        CHECK(decoded.a == offset.a);
        CHECK(decoded.b == offset.b);
    }
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kOffsetDesc, keel::cdr::kCdr2LE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 12);
        std::array<std::byte, 32> buffer{};
        CHECK(codec.Encode(&offset, buffer.data(), buffer.size()) == 12);
        CHECK(ByteAt(buffer.data(), 4) == 0x08);  // XCDR2 不跳到 8
        CHECK(ByteAt(buffer.data(), 11) == 0x01);
    }

    std::printf("[case] CDR 长度 != sizeof：TailProbe sizeof=8，CDR=5\n");
    TailProbe tail{0x11223344u, 0x55, {0xEE, 0xEE, 0xEE}};
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kTailDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 5);
        CHECK(codec.encoded_size() != sizeof(TailProbe));
        std::array<std::byte, 16> buffer{};
        CHECK(codec.Encode(&tail, buffer.data(), buffer.size()) == 5);
        CHECK(ByteAt(buffer.data(), 0) == 0x44);
        CHECK(ByteAt(buffer.data(), 4) == 0x55);
        // 尾部填充里的 0xEE 不能被写进 CDR 流。
        for (size_t i = 5; i < buffer.size(); ++i) {
            CHECK(ByteAt(buffer.data(), i) == 0x00);
        }
        TailProbe decoded{};
        CHECK(codec.Decode(buffer.data(), 5, &decoded));
        CHECK(decoded.a == tail.a);
        CHECK(decoded.b == tail.b);
    }

    // 同名但不在末尾的真实数据字段不能被跳过。
    PaddingNamedData named{{0xAA, 0xBB}, 0xCC};
    {
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kPaddingNamedDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 3);
        std::array<std::byte, 8> buffer{};
        CHECK(codec.Encode(&named, buffer.data(), buffer.size()) == 3);
        CHECK(ByteAt(buffer.data(), 0) == 0xAA);
        CHECK(ByteAt(buffer.data(), 1) == 0xBB);
        CHECK(ByteAt(buffer.data(), 2) == 0xCC);
    }

    std::printf(
        "    sizeof 对比：Scalars %llu -> CDR1 %llu / CDR2 %llu；"
        "TailProbe %llu -> %llu；BigFrame %llu -> %llu\n",
        static_cast<unsigned long long>(sizeof(Scalars)),
        static_cast<unsigned long long>(keel::cdr::EncodedSize(kScalarsDesc, keel::cdr::kCdrLE)),
        static_cast<unsigned long long>(keel::cdr::EncodedSize(kScalarsDesc, keel::cdr::kCdr2LE)),
        static_cast<unsigned long long>(sizeof(TailProbe)),
        static_cast<unsigned long long>(keel::cdr::EncodedSize(kTailDesc, keel::cdr::kCdrLE)),
        static_cast<unsigned long long>(sizeof(BigFrame)),
        static_cast<unsigned long long>(keel::cdr::EncodedSize(kBigDesc, keel::cdr::kCdrLE)));
}

// ---------------------------------------------------------------- 4. 边界

void TestBounds() {
    std::printf("[case] 容量不足 / 截断输入 / 空指针：不越界、不改内存\n");
    AlignProbe probe{0x7E, 0x1122334455667788ull};
    const size_t need = keel::cdr::EncodedSize(kAlignDesc, keel::cdr::kCdrLE);
    CHECK(need == 16);

    std::array<std::byte, 32> guard;
    guard.fill(std::byte{0xA5});
    const std::array<std::byte, 32> before = guard;

    CHECK(keel::cdr::Encode(kAlignDesc, &probe, guard.data(), need - 1) == 0);
    CHECK(SameBytes(guard.data(), before.data(), guard.size()));
    CHECK(keel::cdr::Encode(kAlignDesc, &probe, guard.data(), 0) == 0);
    CHECK(SameBytes(guard.data(), before.data(), guard.size()));
    CHECK(keel::cdr::Encode(kAlignDesc, nullptr, guard.data(), guard.size()) == 0);
    CHECK(SameBytes(guard.data(), before.data(), guard.size()));
    CHECK(keel::cdr::Encode(kAlignDesc, &probe, nullptr, guard.size()) == 0);

    // 容量刚好：写满 16 字节，后面的哨兵一个都不能动。
    const size_t written = keel::cdr::Encode(kAlignDesc, &probe, guard.data(), guard.size());
    CHECK(written == need);
    for (size_t i = need; i < guard.size(); ++i) {
        CHECK(ByteAt(guard.data(), i) == 0xA5);
    }

    // 非对齐缓冲区：CDR 偏移是相对流起点的，不依赖 buf 的主机地址对齐。
    std::array<std::byte, 64> unaligned_storage{};
    std::byte* unaligned = unaligned_storage.data() + 1;
    CHECK(keel::cdr::Encode(kAlignDesc, &probe, unaligned, 32) == need);
    AlignProbe unaligned_decoded{};
    CHECK(keel::cdr::Decode(kAlignDesc, unaligned, need, &unaligned_decoded));
    CHECK(unaligned_decoded.a == probe.a);
    CHECK(unaligned_decoded.b == probe.b);

    // 截断解码：POD 必须保持原样（先做长度检查，之后没有失败分支）。
    AlignProbe decoded{};
    std::memset(&decoded, 0x5A, sizeof(decoded));
    const AlignProbe decoded_before = decoded;
    CHECK(!keel::cdr::Decode(kAlignDesc, guard.data(), need - 1, &decoded));
    CHECK(std::memcmp(&decoded, &decoded_before, sizeof(decoded)) == 0);
    CHECK(!keel::cdr::Decode(kAlignDesc, guard.data(), 0, &decoded));
    CHECK(std::memcmp(&decoded, &decoded_before, sizeof(decoded)) == 0);
    CHECK(!keel::cdr::Decode(kAlignDesc, nullptr, need, &decoded));
    CHECK(!keel::cdr::Decode(kAlignDesc, guard.data(), need, nullptr));

    // 正常解码 + 尾部多余字节。
    std::array<std::byte, 40> extra{};
    std::memcpy(extra.data(), guard.data(), need);
    std::memset(extra.data() + need, 0xCC, extra.size() - need);
    AlignProbe decoded_ok{};
    CHECK(keel::cdr::Decode(kAlignDesc, extra.data(), extra.size(), &decoded_ok));
    CHECK(decoded_ok.a == probe.a);
    CHECK(decoded_ok.b == probe.b);
}

// ---------------------------------------------------------------- 5. 非法描述

void CheckRejected(const char* label, const keel::idl::TypeDesc& desc, bool idl_should_accept) {
    std::string idl_error;
    const bool idl_ok = keel::idl::Validate(desc, &idl_error);
    if (idl_should_accept) {
        CHECK_MSG(idl_ok, (std::string(label) + ": idl::Validate 应接受: " + idl_error).c_str());
    } else {
        CHECK_MSG(!idl_ok, (std::string(label) + ": idl::Validate 应拒绝").c_str());
    }

    std::string cdr_error;
    const keel::cdr::Codec codec = keel::cdr::Codec::Compile(desc, keel::cdr::kCdrLE, &cdr_error);
    CHECK_MSG(!codec.valid(), (std::string(label) + ": CDR 应拒绝").c_str());
    CHECK_MSG(!cdr_error.empty(), label);
    CHECK(keel::cdr::EncodedSize(desc) == 0);

    std::array<std::byte, 128> buffer{};
    std::array<std::byte, 128> pod{};
    CHECK(keel::cdr::Encode(desc, pod.data(), buffer.data(), buffer.size()) == 0);
    CHECK(!keel::cdr::Decode(desc, buffer.data(), buffer.size(), pod.data()));
    std::printf("    %s -> 拒绝（%s）\n", label, cdr_error.c_str());
}

void TestInvalidDescriptions() {
    std::printf("[case] 非法 TypeDesc：与 idl::Validate 一致，拒绝而不是崩溃\n");

    // (a) 哈希过期：idl 层就会拒绝。
    {
        keel::idl::TypeDesc stale = kScalarsDesc;
        stale.layout_hash ^= 0x1ull;
        CheckRejected("哈希过期", stale, false);
    }
    // (b) 类型名为空。
    {
        const keel::idl::TypeDesc desc = {nullptr,
                                          static_cast<uint32_t>(sizeof(AlignProbe)),
                                          static_cast<uint32_t>(alignof(AlignProbe)),
                                          kAlignFields,
                                          CountOf(kAlignFields),
                                          kAlignDesc.layout_hash};
        CheckRejected("类型名为空", desc, false);
    }
    // (c) size 为 0。
    {
        const keel::idl::TypeDesc desc = {"Zero", 0u, 8u, kDummy8Fields, 1u, 0ull};
        CheckRejected("size 为 0", desc, false);
    }
    // (d) align 不是 2 的幂。
    {
        const keel::idl::TypeDesc desc = {"BadAlign", 24u, 3u, kScalarsFields, 5u, 0ull};
        CheckRejected("align 非 2 的幂", desc, false);
    }
    // (e) fields 为空。
    {
        const keel::idl::TypeDesc desc = {"NullFields", 8u, 8u, nullptr, 1u, 0ull};
        CheckRejected("fields 为空", desc, false);
    }
    // (f) 没有字段。
    {
        const keel::idl::TypeDesc desc = {"NoFields", 8u, 8u, nullptr, 0u, 0ull};
        CheckRejected("没有字段", desc, false);
    }
    // (g) 字段越界。
    {
        const keel::idl::FieldDesc fields[] = {
            {"a", 0u, 8u, "uint64"},
            {"b", 8u, 4u, "uint32"},  // 8 + 4 > 8
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Dummy8>("OutOfBounds", fields, CountOf(fields));
        CheckRejected("字段越界", desc, false);
    }
    // (h) 字段重叠。
    {
        const keel::idl::FieldDesc fields[] = {
            {"a", 0u, 8u, "uint64"},
            {"b", 4u, 4u, "uint32"},  // 与 a 的 [4,8) 重叠
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Dummy8>("Overlap", fields, CountOf(fields));
        CheckRejected("字段重叠", desc, false);
    }
    // (i) 覆盖不全。
    {
        const keel::idl::FieldDesc fields[] = {
            {"a", 0u, 4u, "uint32"},
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Dummy8>("Partial", fields, CountOf(fields));
        CheckRejected("覆盖不全", desc, false);
    }
    // (j) 字段名重复。
    {
        const keel::idl::FieldDesc fields[] = {
            {"a", 0u, 4u, "uint32"},
            {"a", 4u, 4u, "uint32"},
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Dummy8>("Duplicate", fields, CountOf(fields));
        CheckRejected("字段名重复", desc, false);
    }

    // (k) idl 合法但 CDR 不支持：未知类型名。
    {
        const keel::idl::FieldDesc fields[] = {
            {"a", 0u, 8u, "uint128"},
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Dummy8>("UnknownType", fields, CountOf(fields));
        CheckRejected("未知内建类型", desc, true);
    }
    // (l) idl 合法但 CDR 不支持：字段宽度不是元素宽度的整数倍。
    {
        const keel::idl::FieldDesc fields[] = {
            {"v", 0u, 6u, "uint32"},
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Six>("BadArrayWidth", fields, CountOf(fields));
        CheckRejected("数组宽度不整除", desc, true);
    }
    // (m) idl 合法但 CDR 不支持：嵌套类型未注册。
    {
        const keel::idl::FieldDesc fields[] = {
            {"inner", 0u, 4u, "NotRegistered"},
        };
        const keel::idl::TypeDesc desc =
            keel::idl::MakeTypeDesc<Dummy4>("Unregistered", fields, CountOf(fields));
        CheckRejected("嵌套类型未注册", desc, true);
    }

    // (n) 注册环：A 的字段是 B，B 的字段是 A。idl 层两个描述都自洽，CDR 必须拒绝。
    {
        const keel::idl::FieldDesc a_fields[] = {
            {"b", 0u, 4u, "CycleB"},
        };
        const keel::idl::FieldDesc b_fields[] = {
            {"a", 0u, 4u, "CycleA"},
        };
        const keel::idl::TypeDesc a_desc =
            keel::idl::MakeTypeDesc<Dummy4>("CycleA", a_fields, CountOf(a_fields));
        const keel::idl::TypeDesc b_desc =
            keel::idl::MakeTypeDesc<Dummy4>("CycleB", b_fields, CountOf(b_fields));
        CHECK(keel::cdr::RegisterType(a_desc));
        CHECK(keel::cdr::RegisterType(b_desc));
        std::string error;
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(a_desc, keel::cdr::kCdrLE, &error);
        CHECK(!codec.valid());
        CHECK_MSG(error.find("环") != std::string::npos, error.c_str());
        CHECK(keel::cdr::UnregisterType("CycleA"));
        CHECK(keel::cdr::UnregisterType("CycleB"));
    }

    // (o) 非法枚举值：不能越界访问，必须明确拒绝。
    {
        const keel::cdr::Encoding bad_endian{static_cast<keel::cdr::Endianness>(9),
                                             keel::cdr::Version::kXcdr1};
        CHECK(!keel::cdr::Codec::Compile(kAlignDesc, bad_endian).valid());
        const keel::cdr::Encoding bad_version{keel::cdr::Endianness::kLittle,
                                              static_cast<keel::cdr::Version>(9)};
        CHECK(!keel::cdr::Codec::Compile(kAlignDesc, bad_version).valid());
    }

    // (p) RegisterType 自己也要拒绝非法描述。
    {
        keel::idl::TypeDesc stale = kAlignDesc;
        stale.layout_hash ^= 0x2ull;
        CHECK(!keel::cdr::RegisterType(stale));
    }

    // 坏描述之后，正确描述仍然可用（没有全局污染）。
    CHECK(keel::cdr::EncodedSize(kAlignDesc, keel::cdr::kCdrLE) == 16);
}

// ---------------------------------------------------------------- 6. 注册表

constexpr keel::idl::FieldDesc kPoseAltFields[] = {
    {"x", 0u, 4u, "float32"},
    {"y", 4u, 4u, "float32"},
    {"z", 8u, 4u, "float32"},
    {"w", 12u, 4u, "uint32"},  // 与 Pose.w 的 float32 不同
};
constexpr keel::idl::TypeDesc kPoseAltDesc =
    keel::idl::MakeTypeDesc<Pose>("Pose", kPoseAltFields, CountOf(kPoseAltFields));

void TestRegistry() {
    std::printf("[case] 嵌套类型注册表：幂等、同名不同布局拒绝、注销后可感知\n");
    keel::cdr::ClearRegisteredTypes();

    CHECK(keel::cdr::RegisterType(kPoseDesc));
    CHECK(keel::cdr::RegisterType(kPoseDesc));  // 幂等
    CHECK(!keel::cdr::RegisterType(kPoseAltDesc));
    CHECK(keel::cdr::RegisterType(kInnerDesc));
    CHECK(keel::cdr::RegisterType(kLongTailDesc));
    CHECK(keel::cdr::RegisterType(kWeirdDesc));
    CHECK(keel::cdr::RegisterType(kNavDesc));  // 顶层也可注册，供更大的类型引用

    // 注销后，引用它的类型必须编译失败；重新注册后恢复。
    CHECK(keel::cdr::UnregisterType("Pose"));
    CHECK(!keel::cdr::UnregisterType("Pose"));
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kNavDesc, keel::cdr::kCdrLE);
        CHECK(!codec.valid());
    }
    CHECK(keel::cdr::RegisterType(kPoseDesc));
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kNavDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
    }
}

// ---------------------------------------------------------------- 7. 嵌套结构体

void TestNested() {
    std::printf("[case] 嵌套结构体：递归字段 + 成员逐个对齐（结构体不做整体对齐）\n");

    Pose pose{1.25f, -2.5f, 3.75f, 1.0f};
    NavState nav{0x0102030405060708ull, pose, 0x11223344u, 0x7F, {0xEE, 0xEE, 0xEE}};
    for (const keel::cdr::Encoding& encoding :
         {keel::cdr::kCdrLE, keel::cdr::kCdrBE, keel::cdr::kCdr2LE, keel::cdr::kCdr2BE}) {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kNavDesc, encoding);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 29);  // 8 + 16 + 4 + 1，尾部填充不编码
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&nav, buffer.data(), buffer.size()) == 29);
        NavState decoded{};
        CHECK(codec.Decode(buffer.data(), 29, &decoded));
        CHECK(decoded.stamp == nav.stamp);
        CHECK(decoded.pose.x == nav.pose.x);
        CHECK(decoded.pose.y == nav.pose.y);
        CHECK(decoded.pose.z == nav.pose.z);
        CHECK(decoded.pose.w == nav.pose.w);
        CHECK(decoded.mode == nav.mode);
        CHECK(decoded.armed == nav.armed);
    }

    // C++ 布局把 Inner 放在 Outer 的偏移 8（alignof(Inner)=8），但 CDR **不**
    // 对嵌套结构体做整体对齐：inner.a 直接写在 tag 之后的偏移 4，b 自己对齐到
    // 偏移 6，c 自己对齐到偏移 8。总长 16，而 sizeof(Outer) 是 24。
    // 这个行为与 Cyclone DDS / Fast DDS 的生成代码一致（结构体只是成员的拼接）。
    Outer outer{0x11223344u, Inner{0xAA, 0xBBCC, 0x0102030405060708ull}};
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kOuterDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 16);
        CHECK(codec.encoded_size() != sizeof(Outer));
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&outer, buffer.data(), buffer.size()) == 16);
        CHECK(ByteAt(buffer.data(), 4) == 0xAA);  // inner.a 紧接 tag
        CHECK(ByteAt(buffer.data(), 5) == 0x00);  // b 的对齐填充
        CHECK(ByteAt(buffer.data(), 6) == 0xCC);  // inner.b（LE）
        CHECK(ByteAt(buffer.data(), 8) == 0x08);  // inner.c 对齐到 8
        CHECK(ByteAt(buffer.data(), 15) == 0x01);
        Outer decoded{};
        CHECK(codec.Decode(buffer.data(), 16, &decoded));
        CHECK(decoded.tag == outer.tag);
        CHECK(decoded.inner.a == outer.inner.a);
        CHECK(decoded.inner.b == outer.inner.b);
        CHECK(decoded.inner.c == outer.inner.c);
    }
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kOuterDesc, keel::cdr::kCdr2LE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 16);
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&outer, buffer.data(), buffer.size()) == 16);
        CHECK(ByteAt(buffer.data(), 4) == 0xAA);
        CHECK(ByteAt(buffer.data(), 8) == 0x08);  // c 在 XCDR2 下也恰好对齐到 8
        Outer decoded{};
        CHECK(codec.Decode(buffer.data(), 16, &decoded));
        CHECK(decoded.inner.c == outer.inner.c);
    }
}

// ---------------------------------------------------------------- 8. 定长数组

void TestArrays() {
    std::printf("[case] 定长数组：float[8] / uint8[7] / 结构体数组（元素不做整体对齐）\n");

    SensorFrame frame{
        0x1122334455667788ull, {1.0f, -2.5f, 3.0f, 4.0f, 5.0f, 6.0f, 7.0f, 8.0f}, 9u, 10u};
    for (const keel::cdr::Encoding& encoding :
         {keel::cdr::kCdrLE, keel::cdr::kCdrBE, keel::cdr::kCdr2LE, keel::cdr::kCdr2BE}) {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kSensorDesc, encoding);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == sizeof(SensorFrame));  // 48：布局恰好无空洞
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&frame, buffer.data(), buffer.size()) == 48);
        SensorFrame decoded{};
        CHECK(codec.Decode(buffer.data(), 48, &decoded));
        CHECK(decoded.stamp == frame.stamp);
        for (size_t i = 0; i < 8; ++i) {
            CHECK(decoded.samples[i] == frame.samples[i]);
        }
        CHECK(decoded.channel == frame.channel);
        CHECK(decoded.dropped == frame.dropped);
    }

    // BE 黄金片段：float[0]=1.0f -> 3F 80 00 00，float[1]=-2.5f -> C0 20 00 00。
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kSensorDesc, keel::cdr::kCdrBE);
        CHECK(codec.valid());
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&frame, buffer.data(), buffer.size()) == 48);
        CHECK(ByteAt(buffer.data(), 8) == 0x3F);
        CHECK(ByteAt(buffer.data(), 9) == 0x80);
        CHECK(ByteAt(buffer.data(), 10) == 0x00);
        CHECK(ByteAt(buffer.data(), 11) == 0x00);
        CHECK(ByteAt(buffer.data(), 12) == 0xC0);
        CHECK(ByteAt(buffer.data(), 13) == 0x20);
        CHECK(ByteAt(buffer.data(), 14) == 0x00);
        CHECK(ByteAt(buffer.data(), 15) == 0x00);
    }

    ByteBlob blob{{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66}};
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kBlobDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 7);
        std::array<std::byte, 16> buffer{};
        CHECK(codec.Encode(&blob, buffer.data(), buffer.size()) == 7);
        CHECK(ByteAt(buffer.data(), 0) == 0x00);
        CHECK(ByteAt(buffer.data(), 6) == 0x66);
        ByteBlob decoded{};
        CHECK(codec.Decode(buffer.data(), 7, &decoded));
        CHECK(std::memcmp(blob.bytes, decoded.bytes, sizeof(blob.bytes)) == 0);
    }

    // 结构体数组：LongTail 编码长度 9、对齐 8；第二个元素必须从流偏移 16 开始。
    LongTailPair pair{{LongTail{0x0102030405060708ull, 0xAA, {0, 0, 0, 0, 0, 0, 0}},
                       LongTail{0x1112131415161718ull, 0xBB, {0, 0, 0, 0, 0, 0, 0}}}};
    {
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kLongTailPairDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 25);  // 9 + 7(pad) + 9
        CHECK(codec.encoded_size() != sizeof(LongTailPair));
        std::array<std::byte, 48> buffer{};
        CHECK(codec.Encode(&pair, buffer.data(), buffer.size()) == 25);
        CHECK(ByteAt(buffer.data(), 8) == 0xAA);
        CHECK(ByteAt(buffer.data(), 16) == 0x18);  // 第二个元素的 a 从 16 开始
        CHECK(ByteAt(buffer.data(), 23) == 0x11);
        CHECK(ByteAt(buffer.data(), 24) == 0xBB);
        for (size_t i = 9; i < 16; ++i) {
            CHECK(ByteAt(buffer.data(), i) == 0x00);
        }
        LongTailPair decoded{};
        CHECK(codec.Decode(buffer.data(), 25, &decoded));
        CHECK(decoded.items[0].a == pair.items[0].a);
        CHECK(decoded.items[0].b == pair.items[0].b);
        CHECK(decoded.items[1].a == pair.items[1].a);
        CHECK(decoded.items[1].b == pair.items[1].b);
    }
    {
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kLongTailPairDesc, keel::cdr::kCdr2LE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 21);  // 9 + 3(pad) + 9（对齐封顶 4）
        std::array<std::byte, 48> buffer{};
        CHECK(codec.Encode(&pair, buffer.data(), buffer.size()) == 21);
        CHECK(ByteAt(buffer.data(), 12) == 0x18);
        CHECK(ByteAt(buffer.data(), 20) == 0xBB);
        LongTailPair decoded{};
        CHECK(codec.Decode(buffer.data(), 21, &decoded));
        CHECK(decoded.items[1].a == pair.items[1].a);
    }

    // Weird 的线格式长度 17 不是 alignof(Weird)=8 的倍数。数组的第二个元素
    // 从 17 开始（a 就在 17），b 自己对齐到 24；不会先把元素对齐到 8。
    WeirdPair weird{{{0xAA, 0x0102030405060708ull, 0xBB, {0, 0, 0, 0, 0, 0, 0}},
                     {0xCC, 0x1112131415161718ull, 0xDD, {0, 0, 0, 0, 0, 0, 0}}}};
    {
        const keel::cdr::Codec codec = keel::cdr::Codec::Compile(kWeirdPairDesc, keel::cdr::kCdrLE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 33);  // 17 + 7(pad, b 自己的对齐) + 9
        CHECK(codec.encoded_size() != sizeof(WeirdPair));
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&weird, buffer.data(), buffer.size()) == 33);
        CHECK(ByteAt(buffer.data(), 16) == 0xBB);
        CHECK(ByteAt(buffer.data(), 17) == 0xCC);  // 第二个元素的 a，没有元素级对齐
        CHECK(ByteAt(buffer.data(), 24) == 0x18);  // 第二个元素的 b 才对到 8
        CHECK(ByteAt(buffer.data(), 32) == 0xDD);
        WeirdPair decoded{};
        CHECK(codec.Decode(buffer.data(), 33, &decoded));
        CHECK(decoded.items[0].a == weird.items[0].a);
        CHECK(decoded.items[0].b == weird.items[0].b);
        CHECK(decoded.items[0].c == weird.items[0].c);
        CHECK(decoded.items[1].a == weird.items[1].a);
        CHECK(decoded.items[1].b == weird.items[1].b);
        CHECK(decoded.items[1].c == weird.items[1].c);
    }
    {
        const keel::cdr::Codec codec =
            keel::cdr::Codec::Compile(kWeirdPairDesc, keel::cdr::kCdr2LE);
        CHECK(codec.valid());
        CHECK(codec.encoded_size() == 25);  // 13 + 3(pad) + 9
        std::array<std::byte, 64> buffer{};
        CHECK(codec.Encode(&weird, buffer.data(), buffer.size()) == 25);
        CHECK(ByteAt(buffer.data(), 13) == 0xCC);
        CHECK(ByteAt(buffer.data(), 16) == 0x18);
        CHECK(ByteAt(buffer.data(), 24) == 0xDD);
        WeirdPair decoded{};
        CHECK(codec.Decode(buffer.data(), 25, &decoded));
        CHECK(decoded.items[1].a == weird.items[1].a);
        CHECK(decoded.items[1].c == weird.items[1].c);
    }
}

// ---------------------------------------------------------------- 9. 封装头

void TestEncapsulation() {
    std::printf("[case] DDS 封装头：4 字节大端头，载荷对齐原点是 buf+4\n");

    Dummy8 value{0x0102030405060708ull};
    {
        const keel::cdr::Encoding enc = keel::cdr::kCdrLE;
        CHECK(keel::cdr::EncodedSize(kDummy8Desc, enc) == 8);
        CHECK(keel::cdr::EncapsulatedSize(kDummy8Desc, enc) == 12);
        std::array<std::byte, 16> buffer{};
        const size_t written =
            keel::cdr::EncodeEncapsulated(kDummy8Desc, &value, buffer.data(), buffer.size(), enc);
        CHECK(written == 12);
        CHECK(ByteAt(buffer.data(), 0) == 0x00);
        CHECK(ByteAt(buffer.data(), 1) == 0x01);  // CDR_LE
        CHECK(ByteAt(buffer.data(), 2) == 0x00);
        CHECK(ByteAt(buffer.data(), 3) == 0x00);
        CHECK(ByteAt(buffer.data(), 4) == 0x08);  // 载荷从 4 开始，不额外填充
        CHECK(ByteAt(buffer.data(), 11) == 0x01);
        Dummy8 decoded{};
        keel::cdr::Encoding detected{};
        CHECK(keel::cdr::DecodeEncapsulated(kDummy8Desc, buffer.data(), written, &decoded,
                                            &detected));
        CHECK(detected.endianness == keel::cdr::Endianness::kLittle);
        CHECK(detected.version == keel::cdr::Version::kXcdr1);
        CHECK(decoded.v == value.v);
    }
    {
        const keel::cdr::Encoding enc = keel::cdr::kCdrBE;
        std::array<std::byte, 16> buffer{};
        CHECK(keel::cdr::EncodeEncapsulated(kDummy8Desc, &value, buffer.data(), buffer.size(),
                                            enc) == 12);
        CHECK(ByteAt(buffer.data(), 0) == 0x00);
        CHECK(ByteAt(buffer.data(), 1) == 0x00);  // CDR_BE
        CHECK(ByteAt(buffer.data(), 4) == 0x01);
        CHECK(ByteAt(buffer.data(), 11) == 0x08);
    }
    {
        const keel::cdr::Encoding enc = keel::cdr::kCdr2LE;
        std::array<std::byte, 16> buffer{};
        CHECK(keel::cdr::EncodeEncapsulated(kDummy8Desc, &value, buffer.data(), buffer.size(),
                                            enc) == 12);
        CHECK(ByteAt(buffer.data(), 0) == 0x00);
        CHECK(ByteAt(buffer.data(), 1) == 0x11);  // CDR2_LE
    }

    // 对齐原点测试：AlignProbe 的 b 在 XCDR1 里要 8 字节对齐；相对载荷起点是偏移 8，
    // 相对整个封装缓冲区是 12。如果错误地从 buf 起算，b 会落在 8，总长只有 16。
    {
        AlignProbe probe{0x12, 0x0102030405060708ull};
        const keel::cdr::Encoding enc = keel::cdr::kCdrLE;
        CHECK(keel::cdr::EncapsulatedSize(kAlignDesc, enc) == 4 + 16);
        std::array<std::byte, 32> buffer{};
        const size_t written =
            keel::cdr::EncodeEncapsulated(kAlignDesc, &probe, buffer.data(), buffer.size(), enc);
        CHECK(written == 20);
        CHECK(ByteAt(buffer.data(), 4) == 0x12);   // a 在载荷偏移 0
        CHECK(ByteAt(buffer.data(), 12) == 0x08);  // b 在载荷偏移 8
        CHECK(ByteAt(buffer.data(), 19) == 0x01);
        AlignProbe decoded{};
        CHECK(keel::cdr::DecodeEncapsulated(kAlignDesc, buffer.data(), written, &decoded));
        CHECK(decoded.a == probe.a);
        CHECK(decoded.b == probe.b);
    }

    // 未知 representation、截断头、截断载荷、容量不足：全部拒绝且不改 POD。
    {
        AlignProbe decoded{};
        std::memset(&decoded, 0x5A, sizeof(decoded));
        const AlignProbe before = decoded;
        std::array<std::byte, 16> bad{};
        bad[0] = std::byte{0x00};
        bad[1] = std::byte{0x02};  // 未定义
        CHECK(!keel::cdr::DecodeEncapsulated(kAlignDesc, bad.data(), bad.size(), &decoded));
        CHECK(std::memcmp(&decoded, &before, sizeof(decoded)) == 0);
        CHECK(!keel::cdr::DecodeEncapsulated(kAlignDesc, bad.data(), 3, &decoded));
        CHECK(std::memcmp(&decoded, &before, sizeof(decoded)) == 0);

        std::array<std::byte, 19> truncated{};
        CHECK(keel::cdr::EncodeEncapsulated(kAlignDesc, &decoded, truncated.data(),
                                            truncated.size()) == 0);
        CHECK(!keel::cdr::DecodeEncapsulated(kAlignDesc, truncated.data(), truncated.size(),
                                             &decoded));
        CHECK(std::memcmp(&decoded, &before, sizeof(decoded)) == 0);

        std::array<std::byte, 32> guard;
        guard.fill(std::byte{0xA5});
        const std::array<std::byte, 32> guard_before = guard;
        CHECK(keel::cdr::EncodeEncapsulated(kAlignDesc, nullptr, guard.data(), guard.size()) == 0);
        CHECK(SameBytes(guard.data(), guard_before.data(), guard.size()));
        CHECK(keel::cdr::EncodeEncapsulated(kAlignDesc, &decoded, guard.data(), 19) == 0);
        CHECK(SameBytes(guard.data(), guard_before.data(), guard.size()));
    }
}

// ---------------------------------------------------------------- 10. 性能

/// 编译期钉住任务书要求的三个精确签名（不是“带默认参数所以能调”）。
void TestApiSignatures() {
    std::printf("[case] API 签名：四个参数的自由函数必须存在\n");
    using Desc = keel::idl::TypeDesc;
    size_t (*size_fn)(const Desc&) = &keel::cdr::EncodedSize;
    size_t (*encode_fn)(const Desc&, const void*, std::byte*, size_t) = &keel::cdr::Encode;
    bool (*decode_fn)(const Desc&, const std::byte*, size_t, void*) = &keel::cdr::Decode;
    CHECK(size_fn != nullptr);
    CHECK(encode_fn != nullptr);
    CHECK(decode_fn != nullptr);
    CHECK(size_fn(kAlignDesc) == 16);
}

void FillBigFrame(BigFrame* frame) {
    frame->seq = 0x0123456789ABCDEFull;
    for (size_t i = 0; i < 64; ++i) {
        frame->samples[i] = static_cast<double>(i) * 0.5 - 7.25;
        frame->status[i] = static_cast<uint32_t>(i * 2654435761u);
    }
    for (size_t i = 0; i < sizeof(frame->payload); ++i) {
        frame->payload[i] = static_cast<uint8_t>(i * 37u + 11u);
    }
    frame->crc = 0xDEADBEEFu;
    for (size_t i = 0; i < sizeof(frame->tail_padding); ++i) {
        frame->tail_padding[i] = 0;
    }
}

template <typename Fn>
double MeasureMbPerSecond(size_t bytes_per_call, uint32_t iterations, Fn fn) {
    const auto begin = std::chrono::steady_clock::now();
    for (uint32_t i = 0; i < iterations; ++i) {
        fn();
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    const auto end = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(end - begin).count();
    if (seconds <= 0.0) {
        return 0.0;
    }
    return static_cast<double>(bytes_per_call) * iterations / seconds / 1.0e6;
}

void TestPerformance() {
    std::printf("[case] 性能：1 KB BigFrame（sizeof=1024，CDR=1020）\n");
    BigFrame frame;
    FillBigFrame(&frame);

    constexpr uint32_t kIterations = 50000;
    constexpr uint32_t kFreeIterations = 10000;
    std::array<std::byte, 1024> buffer{};
    BigFrame decoded{};
    volatile uint64_t sink = 0;

    std::string error;
    const keel::cdr::Codec le = keel::cdr::Codec::Compile(kBigDesc, keel::cdr::kCdrLE, &error);
    const keel::cdr::Codec be = keel::cdr::Codec::Compile(kBigDesc, keel::cdr::kCdrBE, &error);
    CHECK_MSG(le.valid(), error.c_str());
    CHECK_MSG(be.valid(), error.c_str());
    if (!le.valid() || !be.valid()) {
        return;
    }
    CHECK(le.encoded_size() == 1020);
    CHECK(le.encoded_size() != sizeof(BigFrame));

    const double enc_le = MeasureMbPerSecond(le.encoded_size(), kIterations, [&] {
        const size_t n = keel_cdr_bench::Encode(le, &frame, buffer.data(), buffer.size());
        sink += n + ByteAt(buffer.data(), 0) + ByteAt(buffer.data(), 1019);
    });
    const double dec_le = MeasureMbPerSecond(le.encoded_size(), kIterations, [&] {
        const bool ok = keel_cdr_bench::Decode(le, buffer.data(), buffer.size(), &decoded);
        sink += static_cast<uint64_t>(ok) + decoded.crc + static_cast<uint64_t>(decoded.samples[0]);
    });
    const double enc_be = MeasureMbPerSecond(be.encoded_size(), kIterations, [&] {
        const size_t n = keel_cdr_bench::Encode(be, &frame, buffer.data(), buffer.size());
        sink += n + ByteAt(buffer.data(), 0) + ByteAt(buffer.data(), 1019);
    });
    const double dec_be = MeasureMbPerSecond(be.encoded_size(), kIterations, [&] {
        const bool ok = keel_cdr_bench::Decode(be, buffer.data(), buffer.size(), &decoded);
        sink += static_cast<uint64_t>(ok) + decoded.crc + static_cast<uint64_t>(decoded.samples[0]);
    });

    // 自由函数每次重新 Compile 布局，作为"低频路径"的对照。
    const double enc_free = MeasureMbPerSecond(1020, kFreeIterations, [&] {
        const size_t n = keel_cdr_bench::EncodeFree(kBigDesc, &frame, buffer.data(), buffer.size(),
                                                    keel::cdr::kCdrLE);
        sink += n + ByteAt(buffer.data(), 0);
    });
    const double dec_free = MeasureMbPerSecond(1020, kFreeIterations, [&] {
        const bool ok = keel_cdr_bench::DecodeFree(kBigDesc, buffer.data(), buffer.size(), &decoded,
                                                   keel::cdr::kCdrLE);
        sink += static_cast<uint64_t>(ok) + decoded.crc;
    });

    std::printf("    Codec  XCDR1 LE encode %10.1f MB/s  decode %10.1f MB/s\n", enc_le, dec_le);
    std::printf("    Codec  XCDR1 BE encode %10.1f MB/s  decode %10.1f MB/s\n", enc_be, dec_be);
    std::printf("    Free   XCDR1 LE encode %10.1f MB/s  decode %10.1f MB/s\n", enc_free, dec_free);
    std::printf("    sink=%llu\n", static_cast<unsigned long long>(sink));

    // 门槛刻意压得很低：只抓"退化成逐字节解释 / 意外每次分配巨量内存"这类病态回归。
    // sanitizer 插桩会把自由函数路径压到门槛以下，这不是产品吞吐。
#if !defined(KEEL_SANITIZER_BUILD) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_UNDEFINED__)
    CHECK(enc_le > 10.0);
    CHECK(dec_le > 10.0);
    CHECK(enc_be > 10.0);
    CHECK(dec_be > 10.0);
    CHECK(enc_free > 10.0);
    CHECK(dec_free > 10.0);
#endif
    CHECK(sink != 0);
}

}  // namespace cdr_test

int main() {
    std::printf("keel cdr codec tests\n");
    keel::cdr::ClearRegisteredTypes();
    cdr_test::TestScalarRoundTrip();
    cdr_test::TestKnownBytes();
    cdr_test::TestAlignment();
    cdr_test::TestBounds();
    cdr_test::TestInvalidDescriptions();
    cdr_test::TestRegistry();
    cdr_test::TestNested();
    cdr_test::TestArrays();
    cdr_test::TestEncapsulation();
    cdr_test::TestApiSignatures();
    cdr_test::TestPerformance();

    if (cdr_test::g_failures == 0) {
        std::printf("PASS: all cdr codec tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", cdr_test::g_failures);
    return 1;
}
