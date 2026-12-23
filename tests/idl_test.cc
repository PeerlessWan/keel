// Keel IDL 布局模块测试：类型布局描述、编译期哈希、运行期校验。
//
// 只走公开 API（keel/idl.h），不依赖 PAL / 共享内存 / 线程，可独立编译运行。
//
// 覆盖（对应任务的六条）：
//   1. 三个示例类型（POD / 含数组 / 含嵌套 POD）+ 8 字段结构：宏声明字段，Validate 全过
//   2. IsZeroCopySafe：POD 为 true；含 std::string 为 false；非 standard layout 为 false
//   3. 哈希稳定性：同一布局两次相等；改名 / 换序 / 加字段 / 少字段 / 改类型名 -> 哈希改变
//      （尽量用 static_assert，证明哈希真的是编译期常量）
//   4. Validate 抓：字段越界、字段重叠、覆盖不全、字段名重复、哈希过期、元数据非法
//   5. Describe：输出包含所有字段名与 offset，且每个字段只出现一次
//   6. TypeDesc.size == sizeof(T)，align == alignof(T)（static_assert + 运行期双重确认）
//
// 另外钉住：layout_hash 的黄金值。它跨编译器 / 跨平台必须稳定，算法或字段表一变
// 这里就编译失败——这是两代进程"线上格式是否相同"的最终裁判。
//
// 退出码 0 表示全部通过。

#include "keel/idl.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>

namespace idl_test {

// ---------------------------------------------------------------- 被描述的类型

/// 示例 1：纯 POD，字段按对齐从大到小排，尾部恰好收口（8 + 8 + 4 + 4 = 24）。
struct Tick {
    uint64_t seq;
    double price;
    uint32_t symbol;
    uint32_t flags;
};

/// 示例 2：含数组。samples[8] 占 32 字节，宏报元素类型 float32，长度看 size。
struct SensorFrame {
    uint64_t stamp_ns;
    float samples[8];
    uint32_t channel;
    uint32_t dropped;
};

/// 示例 3 的内层：嵌套 POD。字段少，但 offsetof / 嵌套对齐都由编译器决定。
struct Pose {
    float x;
    float y;
    float z;
    float w;
};

/// 示例 3：含嵌套 POD。reserved 是显式填充：尾部必须收口，Validate 才认。
struct NavState {
    uint64_t stamp_ns;
    Pose pose;
    uint32_t mode_flags;
    uint8_t armed;
    uint8_t reserved[3];
};

/// 8 个字段：验证 KEEL_FIELD 不是固定参数个数的宏（数组初始化列表天然不限个数）。
struct Wide8 {
    uint32_t f0;
    uint32_t f1;
    uint32_t f2;
    uint32_t f3;
    uint32_t f4;
    uint32_t f5;
    uint32_t f6;
    uint32_t f7;
};

/// 反例：含 std::string —— 不可平凡复制，不能零拷贝直读。
struct WithString {
    std::string text;
};

/// 反例：访问控制不同 -> 非 standard layout（但仍然可平凡复制）。
class MixedAccess {
public:
    uint32_t a;

private:
    uint32_t b;
};

// ------------------------------------------------------- 编译期零拷贝安全检查

static_assert(keel::idl::IsZeroCopySafe<Tick>(), "Tick 必须能零拷贝直读");
static_assert(keel::idl::IsZeroCopySafe<SensorFrame>(), "SensorFrame 必须能零拷贝直读");
static_assert(keel::idl::IsZeroCopySafe<Pose>(), "Pose 必须能零拷贝直读");
static_assert(keel::idl::IsZeroCopySafe<NavState>(), "NavState 必须能零拷贝直读");
static_assert(keel::idl::IsZeroCopySafe<Wide8>(), "Wide8 必须能零拷贝直读");

// 反例：把下面的 `!` 去掉会立刻编译失败——这就是"含 std::string 的结构不能直读"的守门人。
static_assert(!keel::idl::IsZeroCopySafe<WithString>(), "含 std::string 成员的结构不可零拷贝直读");
static_assert(std::is_trivially_copyable_v<MixedAccess>, "MixedAccess 只差在 standard layout");
static_assert(!std::is_standard_layout_v<MixedAccess>, "MixedAccess 必须不是 standard layout");
static_assert(!keel::idl::IsZeroCopySafe<MixedAccess>(), "非 standard layout 不可零拷贝直读");

}  // namespace idl_test

// 自定义类型名注册：让 NavState::pose 的 type_name 显示 "Pose" 而不是默认的 "pod"。
// 必须写在引用它的字段表**之前**，且位于全局作用域（TypeName 属于 keel::idl）。
namespace keel {
namespace idl {

template <>
struct TypeName<idl_test::Pose> {
    static constexpr const char* value = "Pose";
};

}  // namespace idl
}  // namespace keel

namespace idl_test {

template <typename T, size_t N>
constexpr size_t CountOf(const T (&)[N]) {
    return N;
}

// ------------------------------------------------------------ 格式与字段表：Pose

constexpr keel::idl::FieldDesc kPoseFields[] = {
    KEEL_FIELD(Pose, x),
    KEEL_FIELD(Pose, y),
    KEEL_FIELD(Pose, z),
    KEEL_FIELD(Pose, w),
};
constexpr keel::idl::TypeDesc kPoseDesc =
    keel::idl::MakeTypeDesc<Pose>("Pose", kPoseFields, CountOf(kPoseFields));
static_assert(kPoseDesc.size == sizeof(Pose), "TypeDesc.size 必须等于 sizeof(Pose)");
static_assert(kPoseDesc.align == alignof(Pose), "TypeDesc.align 必须等于 alignof(Pose)");

// ------------------------------------------------------------ 格式与字段表：Tick

constexpr keel::idl::FieldDesc kTickFields[] = {
    KEEL_FIELD(Tick, seq),
    KEEL_FIELD(Tick, price),
    KEEL_FIELD(Tick, symbol),
    KEEL_FIELD(Tick, flags),
};
constexpr keel::idl::TypeDesc kTickDesc =
    keel::idl::MakeTypeDesc<Tick>("Tick", kTickFields, CountOf(kTickFields));

static_assert(kTickDesc.size == sizeof(Tick), "TypeDesc.size 必须等于 sizeof(Tick)");
static_assert(kTickDesc.align == alignof(Tick), "TypeDesc.align 必须等于 alignof(Tick)");
static_assert(kTickDesc.field_count == 4, "Tick 应有 4 个字段");
static_assert(kTickDesc.fields == kTickFields, "TypeDesc.fields 必须指向字段表");
static_assert(kTickDesc.layout_hash == keel::idl::HashLayout("Tick", kTickFields, 4),
              "TypeDesc.layout_hash 必须由字段表算出");
// 黄金值：Tick 的 (类型名 + 字段表) 算出的哈希必须逐位等于这个常量。
// 它跨编译器 / 跨平台稳定（内建类型按宽度+符号命名，数值低字节先入），
// 所以两代进程部署校验时比的就是这个数；一旦这里编译失败，说明哈希算法或字段表变了，
// 旧部署会因此拒绝接入——必须走通道版本升级，不能当没事发生。
static_assert(kTickDesc.layout_hash == 0x17207bc96067a6eaull,
              "layout_hash 黄金值变了：算法或 Tick 字段表被改过");
// 下面这些手写 offset 的变体表要用到真实布局，先钉死（x64 ABI：8/8/4/4）。
static_assert(kTickFields[0].offset == 0 && kTickFields[1].offset == 8 &&
                  kTickFields[2].offset == 16 && kTickFields[3].offset == 20,
              "Tick 的字段 offset 变了：请同步修改测试里的手写变体表");

// 同一布局的另一份独立描述：内容一字不差。
constexpr keel::idl::FieldDesc kTickFieldsCopy[] = {
    KEEL_FIELD(Tick, seq),
    KEEL_FIELD(Tick, price),
    KEEL_FIELD(Tick, symbol),
    KEEL_FIELD(Tick, flags),
};

// 只改一个字段名：内存字节完全一样，但语义变了 —— 哈希必须变。
constexpr keel::idl::FieldDesc kTickRenamedFields[] = {
    {"seq_no", 0u, 8u, "uint64"},
    {"price", 8u, 8u, "float64"},
    {"symbol", 16u, 4u, "uint32"},
    {"flags", 20u, 4u, "uint32"},
};

// 换序：每个字段的 offset 没变，但"谁是谁"的声明顺序变了 —— 字段表顺序也是契约。
constexpr keel::idl::FieldDesc kTickReorderedFields[] = {
    KEEL_FIELD(Tick, price),
    KEEL_FIELD(Tick, seq),
    KEEL_FIELD(Tick, symbol),
    KEEL_FIELD(Tick, flags),
};

// 少一个字段。
constexpr keel::idl::FieldDesc kTickMissingFields[] = {
    KEEL_FIELD(Tick, seq),
    KEEL_FIELD(Tick, price),
    KEEL_FIELD(Tick, symbol),
};

// 多一个字段（描述层面故意越界，只用来比哈希，不进 Validate）。
constexpr keel::idl::FieldDesc kTickExtraFields[] = {
    KEEL_FIELD(Tick, seq),   KEEL_FIELD(Tick, price),    KEEL_FIELD(Tick, symbol),
    KEEL_FIELD(Tick, flags), {"tail", 24u, 1u, "uint8"},
};

// 同一个 offset 上，类型从 float64 改成 uint64：字节数一样，解释完全不同。
constexpr keel::idl::FieldDesc kTickRetypedFields[] = {
    KEEL_FIELD(Tick, seq),
    {"price", 8u, 8u, "uint64"},
    KEEL_FIELD(Tick, symbol),
    KEEL_FIELD(Tick, flags),
};

// 哈希的编译期契约。
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) ==
                  keel::idl::HashLayout("Tick", kTickFields, 4),
              "同一份字段表算两次必须相等");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) ==
                  keel::idl::HashLayout("Tick", kTickFieldsCopy, 4),
              "同一布局的两份独立描述必须同哈希");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) !=
                  keel::idl::HashLayout("Tick", kTickRenamedFields, 4),
              "改字段名必须改变哈希");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) !=
                  keel::idl::HashLayout("Tick", kTickReorderedFields, 4),
              "字段顺序变化必须改变哈希");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) !=
                  keel::idl::HashLayout("Tick", kTickMissingFields, 3),
              "少字段必须改变哈希");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) !=
                  keel::idl::HashLayout("Tick", kTickExtraFields, 5),
              "多字段必须改变哈希");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) !=
                  keel::idl::HashLayout("Tick", kTickRetypedFields, 4),
              "字段类型名变化必须改变哈希");
static_assert(keel::idl::HashLayout("Tick", kTickFields, 4) !=
                  keel::idl::HashLayout("TickV2", kTickFields, 4),
              "类型名也是布局契约的一部分");

// ------------------------------------------------------- 格式与字段表：SensorFrame

constexpr keel::idl::FieldDesc kSensorFields[] = {
    KEEL_FIELD(SensorFrame, stamp_ns),
    KEEL_FIELD(SensorFrame, samples),
    KEEL_FIELD(SensorFrame, channel),
    KEEL_FIELD(SensorFrame, dropped),
};
constexpr keel::idl::TypeDesc kSensorDesc =
    keel::idl::MakeTypeDesc<SensorFrame>("SensorFrame", kSensorFields, CountOf(kSensorFields));
static_assert(kSensorDesc.size == sizeof(SensorFrame), "TypeDesc.size 必须等于 sizeof");
static_assert(kSensorDesc.align == alignof(SensorFrame), "TypeDesc.align 必须等于 alignof");
static_assert(kSensorFields[1].size == sizeof(float) * 8, "数组字段的 size 必须是整个数组");

// ---------------------------------------------------------- 格式与字段表：NavState

constexpr keel::idl::FieldDesc kNavFields[] = {
    KEEL_FIELD(NavState, stamp_ns),   KEEL_FIELD(NavState, pose),
    KEEL_FIELD(NavState, mode_flags), KEEL_FIELD(NavState, armed),
    KEEL_FIELD(NavState, reserved),
};
constexpr keel::idl::TypeDesc kNavDesc =
    keel::idl::MakeTypeDesc<NavState>("NavState", kNavFields, CountOf(kNavFields));
static_assert(kNavDesc.size == sizeof(NavState), "TypeDesc.size 必须等于 sizeof");
static_assert(kNavFields[1].offset == offsetof(NavState, pose), "嵌套字段的 offset 必须来自编译器");

// ------------------------------------------------------------ 格式与字段表：Wide8

constexpr keel::idl::FieldDesc kWideFields[] = {
    KEEL_FIELD(Wide8, f0), KEEL_FIELD(Wide8, f1), KEEL_FIELD(Wide8, f2), KEEL_FIELD(Wide8, f3),
    KEEL_FIELD(Wide8, f4), KEEL_FIELD(Wide8, f5), KEEL_FIELD(Wide8, f6), KEEL_FIELD(Wide8, f7),
};
constexpr keel::idl::TypeDesc kWideDesc =
    keel::idl::MakeTypeDesc<Wide8>("Wide8", kWideFields, CountOf(kWideFields));
static_assert(kWideDesc.field_count == 8, "KEEL_FIELD 必须支持 8 字段结构");
static_assert(kWideFields[7].offset == 28, "第 8 个字段的 offset 必须是 28");
static_assert(kWideDesc.size == sizeof(Wide8), "TypeDesc.size 必须等于 sizeof");

}  // namespace idl_test

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

bool Contains(const std::string& haystack, const char* needle) {
    return std::strstr(haystack.c_str(), needle) != nullptr;
}

size_t CountOccurrences(const std::string& haystack, const char* needle) {
    const size_t len = std::strlen(needle);
    size_t count = 0;
    for (size_t pos = haystack.find(needle); pos != std::string::npos;
         pos = haystack.find(needle, pos + len)) {
        ++count;
    }
    return count;
}

#define CHECK_CONTAINS(haystack, needle)                                                    \
    do {                                                                                    \
        if (!Contains((haystack), (needle))) {                                              \
            std::printf("  FAIL %s:%d  输出里缺少 \"%s\"\n", __FILE__, __LINE__, (needle)); \
            ++g_failures;                                                                   \
        }                                                                                   \
    } while (0)

// 1. 编译期零拷贝判定的运行期对照（static_assert 已在文件顶部）。
void TestZeroCopyTrait() {
    std::printf("[case] IsZeroCopySafe：POD 通过，std::string / 非标准布局被拒\n");
    CHECK(keel::idl::IsZeroCopySafe<idl_test::Tick>());
    CHECK(keel::idl::IsZeroCopySafe<idl_test::SensorFrame>());
    CHECK(keel::idl::IsZeroCopySafe<idl_test::Pose>());
    CHECK(keel::idl::IsZeroCopySafe<idl_test::NavState>());
    CHECK(keel::idl::IsZeroCopySafe<idl_test::Wide8>());

    CHECK(!keel::idl::IsZeroCopySafe<idl_test::WithString>());
    CHECK(!std::is_trivially_copyable_v<idl_test::WithString>);
    CHECK(!keel::idl::IsZeroCopySafe<idl_test::MixedAccess>());
    CHECK(std::is_trivially_copyable_v<idl_test::MixedAccess>);
    CHECK(!std::is_standard_layout_v<idl_test::MixedAccess>);
}

// 2. 三个示例类型 + 8 字段类型：Validate 全过，元数据与 sizeof/offsetof 一致。
void TestValidateExamples() {
    std::printf("[case] 示例类型 Validate 全过，size 与 sizeof 一致\n");
    std::string err = "stale";
    CHECK(keel::idl::Validate(idl_test::kTickDesc, &err));
    CHECK(err.empty());  // 成功必须清空错误串
    CHECK(keel::idl::Validate(idl_test::kSensorDesc, nullptr));
    CHECK(keel::idl::Validate(idl_test::kNavDesc, nullptr));
    CHECK(keel::idl::Validate(idl_test::kPoseDesc, nullptr));
    CHECK(keel::idl::Validate(idl_test::kWideDesc, nullptr));

    using idl_test::kTickDesc;
    CHECK(kTickDesc.size == static_cast<uint32_t>(sizeof(idl_test::Tick)));
    CHECK(kTickDesc.align == static_cast<uint32_t>(alignof(idl_test::Tick)));
    CHECK(kTickDesc.field_count == 4);
    CHECK(idl_test::kSensorDesc.size == static_cast<uint32_t>(sizeof(idl_test::SensorFrame)));
    CHECK(idl_test::kNavDesc.size == static_cast<uint32_t>(sizeof(idl_test::NavState)));
    CHECK(idl_test::kPoseDesc.size == static_cast<uint32_t>(sizeof(idl_test::Pose)));
    CHECK(idl_test::kWideDesc.size == static_cast<uint32_t>(sizeof(idl_test::Wide8)));

    // 8 字段结构逐个 offset：宏展开出来的就是编译器算的 offset。
    for (uint32_t i = 0; i < 8; ++i) {
        CHECK(idl_test::kWideFields[i].offset == i * 4);
        CHECK(idl_test::kWideFields[i].size == 4);
        CHECK(std::strcmp(idl_test::kWideFields[i].type_name, "uint32") == 0);
    }

    // 宏填出的 offset / size / type_name。
    CHECK(idl_test::kTickFields[2].offset == offsetof(idl_test::Tick, symbol));
    CHECK(idl_test::kTickFields[2].size == sizeof(uint32_t));
    CHECK(std::strcmp(idl_test::kTickFields[0].type_name, "uint64") == 0);
    CHECK(std::strcmp(idl_test::kTickFields[1].type_name, "float64") == 0);
    CHECK(std::strcmp(idl_test::kTickFields[2].type_name, "uint32") == 0);

    // 数组字段：type_name 是元素类型，size 是整个数组。
    CHECK(std::strcmp(idl_test::kSensorFields[1].type_name, "float32") == 0);
    CHECK(idl_test::kSensorFields[1].size == static_cast<uint32_t>(sizeof(float) * 8));
    CHECK(idl_test::kSensorFields[1].offset == offsetof(idl_test::SensorFrame, samples));

    // 嵌套 POD：TypeName 特化生效，offset 来自 offsetof。
    CHECK(std::strcmp(idl_test::kNavFields[1].type_name, "Pose") == 0);
    CHECK(idl_test::kNavFields[1].offset == offsetof(idl_test::NavState, pose));
    CHECK(std::strcmp(idl_test::kNavFields[3].type_name, "uint8") == 0);
    CHECK(idl_test::kNavFields[4].size == 3);
}

// 3. 哈希稳定性：编译期已用 static_assert 钉住，这里再验证运行期路径。
void TestHashStability() {
    std::printf("[case] 布局哈希：同布局相等，改名/换序/增删/改类型名都变\n");
    using idl_test::CountOf;
    using keel::idl::HashLayout;

    const uint64_t tick = HashLayout("Tick", idl_test::kTickFields, CountOf(idl_test::kTickFields));
    CHECK(tick == idl_test::kTickDesc.layout_hash);
    CHECK(tick == HashLayout("Tick", idl_test::kTickFields, CountOf(idl_test::kTickFields)));
    CHECK(tick ==
          HashLayout("Tick", idl_test::kTickFieldsCopy, CountOf(idl_test::kTickFieldsCopy)));
    CHECK(tick != HashLayout("Tick", idl_test::kTickRenamedFields, 4));
    CHECK(tick != HashLayout("Tick", idl_test::kTickReorderedFields, 4));
    CHECK(tick != HashLayout("Tick", idl_test::kTickMissingFields, 3));
    CHECK(tick != HashLayout("Tick", idl_test::kTickExtraFields, 5));
    CHECK(tick != HashLayout("Tick", idl_test::kTickRetypedFields, 4));
    CHECK(tick != HashLayout("TickV2", idl_test::kTickFields, 4));
    CHECK(tick !=
          HashLayout("SensorFrame", idl_test::kSensorFields, CountOf(idl_test::kSensorFields)));
    // 空字段表 / 空类型名也不崩（Validate 会拒绝，但哈希本身要定义良好）。
    CHECK(HashLayout(nullptr, nullptr, 0) == HashLayout(nullptr, nullptr, 0));
    CHECK(HashLayout("", nullptr, 3) != HashLayout(nullptr, nullptr, 3));

    std::printf("    Tick layout_hash=0x%016llx\n", static_cast<unsigned long long>(tick));
}

// 4. Validate 必须抓住的每一类错误。
void TestValidateRejects() {
    std::printf("[case] Validate 抓越界 / 重叠 / 覆盖不全 / 重名 / 哈希过期 / 元数据非法\n");
    using idl_test::CountOf;
    std::string err;

    // 注意：GCC 13 打开 -fsanitize=undefined 后，常量求值中"函数局部 static
    // 对象的地址 == nullptr"不被当作常量表达式（HashLayout 的空指针检查会
    // 触发）。这些描述符本来就是非法输入，只在运行期喂给 Validate，所以用
    // const 而不是 constexpr 求值；MakeTypeDesc 的 constexpr 能力由
    // namespace 作用域的 kTickDesc 等用例继续覆盖。

    // (a) 字段越界：offset + size 超过 TypeDesc::size。
    {
        static constexpr keel::idl::FieldDesc kOob[] = {
            KEEL_FIELD(idl_test::Tick, seq),
            KEEL_FIELD(idl_test::Tick, price),
            KEEL_FIELD(idl_test::Tick, symbol),
            {"ghost", 20u, 8u, "uint64"},  // 20 + 8 > 24
        };
        const auto d = keel::idl::MakeTypeDesc<idl_test::Tick>("TickOob", kOob, CountOf(kOob));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "越界");
    }
    // (a2) offset 接近 2^32 也不能溢出绕过。
    {
        static constexpr keel::idl::FieldDesc kHugeOffset[] = {
            {"huge", 0xFFFFFFF0u, 0x20u, "uint64"},
        };
        const auto d =
            keel::idl::MakeTypeDesc<idl_test::Tick>("TickHuge", kHugeOffset, CountOf(kHugeOffset));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "越界");
    }
    // (b) 字段重叠：seq 占 [0,8)，price 从 4 开始，两者在 [4,8) 相交。
    {
        static constexpr keel::idl::FieldDesc kOverlap[] = {
            {"seq", 0u, 8u, "uint64"},
            {"price", 4u, 8u, "float64"},
            {"symbol", 16u, 4u, "uint32"},
            {"flags", 20u, 4u, "uint32"},
        };
        const auto d =
            keel::idl::MakeTypeDesc<idl_test::Tick>("TickOverlap", kOverlap, CountOf(kOverlap));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "重叠");
    }
    // (c) 覆盖不全：少声明一个字段，size 仍是 24，字段只覆盖到 20。
    {
        static constexpr keel::idl::FieldDesc kPartial[] = {
            KEEL_FIELD(idl_test::Tick, seq),
            KEEL_FIELD(idl_test::Tick, price),
            KEEL_FIELD(idl_test::Tick, symbol),
        };
        const auto d =
            keel::idl::MakeTypeDesc<idl_test::Tick>("TickPartial", kPartial, CountOf(kPartial));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "覆盖");
    }
    // (c2) size 声明的比字段覆盖范围大：同样算覆盖不全。
    {
        constexpr keel::idl::TypeDesc kTooLarge = {
            "TickTooLarge",
            static_cast<uint32_t>(sizeof(idl_test::Tick)) + 8u,
            static_cast<uint32_t>(alignof(idl_test::Tick)),
            idl_test::kTickFields,
            CountOf(idl_test::kTickFields),
            keel::idl::HashLayout("TickTooLarge", idl_test::kTickFields,
                                  CountOf(idl_test::kTickFields))};
        CHECK(!keel::idl::Validate(kTooLarge, &err));
        CHECK_CONTAINS(err, "覆盖");
    }
    // (d) 哈希过期：字段表没动，但 layout_hash 被改过。
    {
        keel::idl::TypeDesc stale = idl_test::kTickDesc;
        stale.layout_hash ^= 0x1ull;
        CHECK(!keel::idl::Validate(stale, &err));
        CHECK_CONTAINS(err, "哈希");
    }
    // (e) 字段名重复：宏复制粘贴的典型错误。
    {
        static constexpr keel::idl::FieldDesc kDup[] = {
            {"seq", 0u, 4u, "uint32"},
            {"seq", 4u, 4u, "uint32"},
        };
        const keel::idl::TypeDesc kDupDesc = {
            "Dup", 8u, 4u, kDup, CountOf(kDup), keel::idl::HashLayout("Dup", kDup, CountOf(kDup))};
        CHECK(!keel::idl::Validate(kDupDesc, &err));
        CHECK_CONTAINS(err, "重复");
    }
    // (f) 零尺寸字段。
    {
        static constexpr keel::idl::FieldDesc kZero[] = {
            KEEL_FIELD(idl_test::Tick, seq),   {"ghost", 8u, 0u, "uint8"},
            KEEL_FIELD(idl_test::Tick, price), KEEL_FIELD(idl_test::Tick, symbol),
            KEEL_FIELD(idl_test::Tick, flags),
        };
        const auto d =
            keel::idl::MakeTypeDesc<idl_test::Tick>("TickZero", kZero, CountOf(kZero));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "size 为 0");
    }
    // (g) 缺 type_name / 空名字。
    {
        static constexpr keel::idl::FieldDesc kNoType[] = {
            KEEL_FIELD(idl_test::Tick, seq),
            KEEL_FIELD(idl_test::Tick, price),
            KEEL_FIELD(idl_test::Tick, symbol),
            {"flags", 20u, 4u, nullptr},
        };
        const auto d =
            keel::idl::MakeTypeDesc<idl_test::Tick>("TickNoType", kNoType, CountOf(kNoType));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "type_name");
    }
    {
        static constexpr keel::idl::FieldDesc kEmptyName[] = {
            {"", 0u, 24u, "pod"},
        };
        const auto d = keel::idl::MakeTypeDesc<idl_test::Tick>("TickEmptyName", kEmptyName,
                                                              CountOf(kEmptyName));
        CHECK(!keel::idl::Validate(d, &err));
        CHECK_CONTAINS(err, "名字为空");
    }
    // (h) 元数据非法：类型名为空 / size 为 0 / align 不是 2 的幂 / fields 为空 / 无字段。
    {
        constexpr keel::idl::TypeDesc kNoName = {nullptr,
                                                 static_cast<uint32_t>(sizeof(idl_test::Tick)),
                                                 static_cast<uint32_t>(alignof(idl_test::Tick)),
                                                 idl_test::kTickFields,
                                                 CountOf(idl_test::kTickFields),
                                                 idl_test::kTickDesc.layout_hash};
        CHECK(!keel::idl::Validate(kNoName, &err));
        CHECK_CONTAINS(err, "类型名为空");
    }
    {
        const keel::idl::TypeDesc kZeroSize = {"Tick", 0u, 8u, idl_test::kTickFields, 4, 0ull};
        CHECK(!keel::idl::Validate(kZeroSize, &err));
        CHECK_CONTAINS(err, "size 为 0");
    }
    {
        const keel::idl::TypeDesc kBadAlign = {"Tick", 24u, 3u, idl_test::kTickFields, 4, 0ull};
        CHECK(!keel::idl::Validate(kBadAlign, &err));
        CHECK_CONTAINS(err, "align");
    }
    {
        const keel::idl::TypeDesc kNullFields = {"Tick", 24u, 8u, nullptr, 4, 0ull};
        CHECK(!keel::idl::Validate(kNullFields, &err));
        CHECK_CONTAINS(err, "fields");
    }
    {
        const keel::idl::TypeDesc kNoFields = {"Tick", 24u, 8u, nullptr, 0, 0ull};
        CHECK(!keel::idl::Validate(kNoFields, &err));
        CHECK_CONTAINS(err, "没有声明任何字段");
    }
    // 坏描述之后，正确描述仍然通过（Validate 无全局状态）。
    CHECK(keel::idl::Validate(idl_test::kTickDesc, &err));
    CHECK(err.empty());
}

// 5. Describe：可读、包含所有字段名与 offset、每个字段只出现一次。
void TestDescribe() {
    std::printf("[case] Describe 输出包含类型、字段名、offset，且确定\n");
    const std::string tick = keel::idl::Describe(idl_test::kTickDesc);
    CHECK_CONTAINS(tick, "Tick");
    CHECK_CONTAINS(tick, "size=24");
    CHECK_CONTAINS(tick, "align=8");
    CHECK_CONTAINS(tick, "fields=4");
    CHECK_CONTAINS(tick, "layout_hash=0x");
    CHECK_CONTAINS(tick, "offset=0");
    CHECK_CONTAINS(tick, "offset=8");
    CHECK_CONTAINS(tick, "offset=16");
    CHECK_CONTAINS(tick, "offset=20");
    CHECK_CONTAINS(tick, "type=uint64");
    CHECK_CONTAINS(tick, "type=float64");
    CHECK_CONTAINS(tick, "type=uint32");
    // 每个字段恰好出现一次，且字段行数与 field_count 一致。
    CHECK(CountOccurrences(tick, "name=") == 4);
    CHECK(CountOccurrences(tick, "name=seq") == 1);
    CHECK(CountOccurrences(tick, "name=price") == 1);
    CHECK(CountOccurrences(tick, "name=symbol") == 1);
    CHECK(CountOccurrences(tick, "name=flags") == 1);
    // 同一描述两次输出必须逐字节相同（诊断日志可比对）。
    CHECK(keel::idl::Describe(idl_test::kTickDesc) == tick);

    const std::string frame = keel::idl::Describe(idl_test::kSensorDesc);
    CHECK_CONTAINS(frame, "SensorFrame");
    CHECK_CONTAINS(frame, "samples");
    CHECK_CONTAINS(frame, "offset=8");
    CHECK_CONTAINS(frame, "size=32");
    CHECK_CONTAINS(frame, "channel");
    CHECK_CONTAINS(frame, "offset=40");

    const std::string nav = keel::idl::Describe(idl_test::kNavDesc);
    CHECK_CONTAINS(nav, "NavState");
    CHECK_CONTAINS(nav, "pose");
    CHECK_CONTAINS(nav, "type=Pose");
    CHECK_CONTAINS(nav, "offset=8");
    CHECK_CONTAINS(nav, "reserved");

    // 非法描述只做格式化，不崩溃。
    const keel::idl::TypeDesc empty = {nullptr, 0u, 0u, nullptr, 0u, 0ull};
    const std::string empty_text = keel::idl::Describe(empty);
    CHECK(!empty_text.empty());
    CHECK_CONTAINS(empty_text, "<unnamed>");
    CHECK_CONTAINS(empty_text, "<无字段>");
}

// 6. SameLayout：逐字段等价；哈希是派生数据，不参与比较。
void TestSameLayout() {
    std::printf("[case] SameLayout 逐字段比较：名字/顺序/size/类型任一不同即不等价\n");
    using idl_test::CountOf;
    using keel::idl::MakeTypeDesc;
    using keel::idl::SameLayout;

    CHECK(SameLayout(idl_test::kTickDesc, idl_test::kTickDesc));
    keel::idl::TypeDesc copy = idl_test::kTickDesc;
    CHECK(SameLayout(idl_test::kTickDesc, copy));

    CHECK(!SameLayout(idl_test::kTickDesc,
                      MakeTypeDesc<idl_test::Tick>("TickV2", idl_test::kTickFields,
                                                   CountOf(idl_test::kTickFields))));
    CHECK(!SameLayout(idl_test::kTickDesc,
                      MakeTypeDesc<idl_test::Tick>("Tick", idl_test::kTickRenamedFields,
                                                   CountOf(idl_test::kTickRenamedFields))));
    CHECK(!SameLayout(idl_test::kTickDesc,
                      MakeTypeDesc<idl_test::Tick>("Tick", idl_test::kTickReorderedFields,
                                                   CountOf(idl_test::kTickReorderedFields))));
    CHECK(!SameLayout(idl_test::kTickDesc,
                      MakeTypeDesc<idl_test::Tick>("Tick", idl_test::kTickMissingFields,
                                                   CountOf(idl_test::kTickMissingFields))));
    CHECK(!SameLayout(idl_test::kTickDesc,
                      MakeTypeDesc<idl_test::Tick>("Tick", idl_test::kTickRetypedFields,
                                                   CountOf(idl_test::kTickRetypedFields))));
    CHECK(!SameLayout(idl_test::kTickDesc, idl_test::kSensorDesc));

    // layout_hash 过期不影响"字段是否等价"的判断：这是 Validate 的职责。
    keel::idl::TypeDesc stale = idl_test::kTickDesc;
    stale.layout_hash ^= 0x1ull;
    CHECK(SameLayout(idl_test::kTickDesc, stale));
    CHECK(!keel::idl::Validate(stale, nullptr));  // 同一对象 Validate 必须拒绝

    // 空字段表 / 空名字不崩溃。
    const keel::idl::TypeDesc a = {nullptr, 0u, 0u, nullptr, 0u, 0ull};
    const keel::idl::TypeDesc b = {nullptr, 0u, 0u, nullptr, 0u, 0ull};
    CHECK(!SameLayout(a, b));
}

}  // namespace

int main() {
    std::printf("keel idl layout tests\n");
    TestZeroCopyTrait();
    TestValidateExamples();
    TestHashStability();
    TestValidateRejects();
    TestDescribe();
    TestSameLayout();

    if (g_failures == 0) {
        std::printf("PASS: all idl layout tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
