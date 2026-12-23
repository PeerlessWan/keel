// CdrBridge（gateway_cdr.h）的测试：Keel 通道 ↔ 裸 CDR 字节流的最小闭环。
//
// 规格与决策见 docs/34-gateway-cdr.md。覆盖：
//   1. 端到端：通道 → CDR → 通道，逐字节等于原值（含 24 字节 POD / 21 字节线格式）
//   2. 跨端序：LE / BE 各自编码、与 cdr::Encode 参考字节比对、再解码回 POD
//   3. XCDR1 vs XCDR2：{uint8,uint64} 的 16 vs 12 字节黄金字节
//   4. 尺寸不匹配：出方向通道过宽、入方向目标通道过宽、入方向超过对端帧上限
//   5. 截断输入：len < wire_bytes → decode_errors，不越界、不发布
//   6. 嵌套结构体（Pose / Pose[2]）往返
//   7. bool 规范化：POD 非 0/1 → 线上 0/1；线上非 0/1 → POD 0/1
//   8. 入方向环满 → publish_drops；描述表被改坏 → validate_errors
//   9. 吞吐：1 KB 与 64 KB 的出 / 入方向 MB/s、帧/s，对比纯 memcpy
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
// 退出码 0 表示全部通过。

#include "keel/gateway_cdr.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "xproc_tag.h"

// 吞吐测量放在单独翻译单元（tests/gateway_cdr_bench_helper.cc）：CdrBridge 的
// Pump* 是 header-only inline 函数，同 TU 的基准循环可能被编译器优化掉。
namespace keel_gw_cdr_bench {

size_t PumpOut(keel::CdrBridge& bridge, keel::Subscriber& src, std::byte* out, size_t cap);
bool PumpIn(keel::CdrBridge& bridge, keel::Publisher& dst, const std::byte* in, size_t len);
void Copy(void* dst, const void* src, size_t n);

}  // namespace keel_gw_cdr_bench

namespace gateway_cdr_test {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_EQ(a, b)                                                                             \
    do {                                                                                           \
        const long long va = static_cast<long long>(a);                                            \
        const long long vb = static_cast<long long>(b);                                            \
        if (va != vb) {                                                                            \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, va, \
                        vb);                                                                       \
            ++g_failures;                                                                          \
        }                                                                                          \
    } while (0)

constexpr size_t kMaxSubscribers = 4;

std::string UniqueName(const std::string& tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return XprocNamed("gwcdr_" + tag + "_" + std::to_string(tick) + "_" + std::to_string(counter));
}

keel::ChannelOptions MakeChannelOptions(const std::string& name, size_t payload_bytes, size_t depth,
                                        keel::Delivery delivery = keel::Delivery::kQueue) {
    keel::ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload_bytes;
    opts.depth = depth;
    opts.max_subscribers = kMaxSubscribers;
    opts.delivery = delivery;
    return opts;
}

// ------------------------------------------------------------------ 被测类型

/// sizeof=24，CDR=21：尾部 3 字节 ABI 填充不编码。
struct Tick {
    uint64_t seq;
    double price;
    uint32_t venue;
    uint8_t flags;
    uint8_t tail_padding[3];
};

/// sizeof=16。XCDR1 线格式 16（1 + 7 pad + 8），XCDR2 线格式 12（1 + 3 pad + 8）。
struct AlignProbe {
    uint8_t a;
    uint64_t b;
};

/// sizeof=8，bool 字段在 POD / CDR 里都是 1 字节。
struct StatusFrame {
    uint32_t id;
    bool armed;
    bool ready;
    uint16_t mode;
};

struct Pose {
    float x;
    float y;
    float z;
    float w;
};

/// sizeof=48，CDR=45（尾部 3 字节不编码；两个 Pose 共 32 字节）。
struct NavState {
    uint64_t stamp;
    Pose poses[2];
    uint32_t mode;
    uint8_t armed;
    uint8_t tail_padding[3];
};

/// 1 KB 性能样本：sizeof=1024，CDR=1020。
struct Bench1K {
    uint64_t seq;
    double samples[64];
    uint32_t status[64];
    uint8_t payload[240];
    uint32_t crc;
    uint8_t tail_padding[4];
};

/// 64 KB 性能样本：sizeof=65536，CDR=65536。
struct Bench64K {
    uint64_t seq;
    double samples[4096];
    uint32_t status[4096];
    uint8_t payload[16376];
};

static_assert(sizeof(Tick) == 24, "Tick 的 sizeof 变了");
static_assert(sizeof(AlignProbe) == 16, "AlignProbe 的 sizeof 变了");
static_assert(sizeof(StatusFrame) == 8, "StatusFrame 的 sizeof 变了");
static_assert(sizeof(NavState) == 48, "NavState 的 sizeof 变了");
static_assert(sizeof(Bench1K) == 1024, "Bench1K 的 sizeof 变了");
static_assert(sizeof(Bench64K) == 65536, "Bench64K 的 sizeof 变了");
static_assert(offsetof(Tick, tail_padding) == 21, "Tick.tail_padding offset");
static_assert(offsetof(NavState, poses) == 8, "NavState.poses offset");

}  // namespace gateway_cdr_test

// KEEL_FIELD(NavState, poses) 的 type_name 取自 TypeName<Pose>；必须在定义
// kNavFields 之前特化，否则 cdr::Codec 会把嵌套类型当成未注册的 "pod"。
namespace keel {
namespace idl {

template <>
struct TypeName<gateway_cdr_test::Pose> {
    static constexpr const char* value = "Pose";
};

}  // namespace idl
}  // namespace keel

namespace gateway_cdr_test {

template <typename T, size_t N>
constexpr size_t CountOf(const T (&)[N]) {
    return N;
}

constexpr keel::idl::FieldDesc kTickFields[] = {
    KEEL_FIELD(Tick, seq),   KEEL_FIELD(Tick, price),        KEEL_FIELD(Tick, venue),
    KEEL_FIELD(Tick, flags), KEEL_FIELD(Tick, tail_padding),
};
constexpr keel::idl::TypeDesc kTickDesc =
    keel::idl::MakeTypeDesc<Tick>("Tick", kTickFields, CountOf(kTickFields));

constexpr keel::idl::FieldDesc kAlignFields[] = {
    KEEL_FIELD(AlignProbe, a),
    KEEL_FIELD(AlignProbe, b),
};
constexpr keel::idl::TypeDesc kAlignDesc =
    keel::idl::MakeTypeDesc<AlignProbe>("AlignProbe", kAlignFields, CountOf(kAlignFields));

constexpr keel::idl::FieldDesc kStatusFields[] = {
    KEEL_FIELD(StatusFrame, id),
    KEEL_FIELD(StatusFrame, armed),
    KEEL_FIELD(StatusFrame, ready),
    KEEL_FIELD(StatusFrame, mode),
};
constexpr keel::idl::TypeDesc kStatusDesc =
    keel::idl::MakeTypeDesc<StatusFrame>("StatusFrame", kStatusFields, CountOf(kStatusFields));

constexpr keel::idl::FieldDesc kPoseFields[] = {
    KEEL_FIELD(Pose, x),
    KEEL_FIELD(Pose, y),
    KEEL_FIELD(Pose, z),
    KEEL_FIELD(Pose, w),
};
constexpr keel::idl::TypeDesc kPoseDesc =
    keel::idl::MakeTypeDesc<Pose>("Pose", kPoseFields, CountOf(kPoseFields));

constexpr keel::idl::FieldDesc kNavFields[] = {
    KEEL_FIELD(NavState, stamp), KEEL_FIELD(NavState, poses),        KEEL_FIELD(NavState, mode),
    KEEL_FIELD(NavState, armed), KEEL_FIELD(NavState, tail_padding),
};
constexpr keel::idl::TypeDesc kNavDesc =
    keel::idl::MakeTypeDesc<NavState>("NavState", kNavFields, CountOf(kNavFields));

constexpr keel::idl::FieldDesc kBench1KFields[] = {
    KEEL_FIELD(Bench1K, seq),     KEEL_FIELD(Bench1K, samples), KEEL_FIELD(Bench1K, status),
    KEEL_FIELD(Bench1K, payload), KEEL_FIELD(Bench1K, crc),     KEEL_FIELD(Bench1K, tail_padding),
};
constexpr keel::idl::TypeDesc kBench1KDesc =
    keel::idl::MakeTypeDesc<Bench1K>("Bench1K", kBench1KFields, CountOf(kBench1KFields));

constexpr keel::idl::FieldDesc kBench64KFields[] = {
    KEEL_FIELD(Bench64K, seq),
    KEEL_FIELD(Bench64K, samples),
    KEEL_FIELD(Bench64K, status),
    KEEL_FIELD(Bench64K, payload),
};
constexpr keel::idl::TypeDesc kBench64KDesc =
    keel::idl::MakeTypeDesc<Bench64K>("Bench64K", kBench64KFields, CountOf(kBench64KFields));

// ------------------------------------------------------------------ 工具

std::optional<keel::CdrBridge> CreateBridge(
    const keel::idl::TypeDesc& desc, size_t max_payload_bytes,
    keel::cdr::Endianness endian = keel::cdr::Endianness::kLittle,
    keel::cdr::Version version = keel::cdr::Version::kXcdr1, bool verify_after_decode = true) {
    std::string error;
    keel::CdrBridge::Config cfg;
    cfg.type = &desc;
    cfg.max_payload_bytes = max_payload_bytes;
    cfg.endian = endian;
    cfg.version = version;
    cfg.verify_after_decode = verify_after_decode;
    std::optional<keel::CdrBridge> bridge = keel::CdrBridge::Create(cfg, &error);
    if (!bridge.has_value()) {
        std::printf("  bridge create failed: %s\n", error.c_str());
    }
    return bridge;
}

/// 独立参考编码器：用来证明桥的输出不是自证的。
std::vector<std::byte> MakeWire(const keel::idl::TypeDesc& desc, const void* pod,
                                keel::cdr::Encoding encoding) {
    const size_t size = keel::cdr::EncodedSize(desc, encoding);
    std::vector<std::byte> wire(size, std::byte{0});
    if (size == 0) {
        return wire;
    }
    const size_t written = keel::cdr::Encode(desc, pod, wire.data(), wire.size(), encoding);
    if (written != size) {
        wire.clear();
    }
    return wire;
}

Tick MakeTick() {
    Tick tick;
    std::memset(&tick, 0, sizeof(tick));
    tick.seq = 0x0123456789ABCDEFull;
    tick.price = 123.5;
    tick.venue = 0x12345678u;
    tick.flags = 0xABu;
    return tick;
}

keel::dp::ReadStatus ReadTick(keel::Subscriber& sub, Tick* out) {
    std::memset(out, 0, sizeof(*out));
    return sub.ReadNext(out, sizeof(*out));
}

// ------------------------------------------------------------------ 用例

// [1] Create 的配置校验：每个失败分支都要有可读原因，成功后 error 清空。
void TestCreateErrors() {
    std::printf("[case] Create 配置校验\n");

    std::string error = "stale";
    std::optional<keel::CdrBridge> none =
        keel::CdrBridge::Create(keel::CdrBridge::Config{}, &error);
    CHECK(!none.has_value());
    CHECK(!error.empty());
    CHECK(error.find("type") != std::string::npos);

    keel::CdrBridge::Config cfg;
    cfg.type = &kTickDesc;
    cfg.max_payload_bytes = 0;
    CHECK(!keel::CdrBridge::Create(cfg, &error).has_value());
    CHECK(error.find("max_payload_bytes") != std::string::npos);

    cfg.max_payload_bytes = 20;  // Tick 的 CDR 长度是 21
    CHECK(!keel::CdrBridge::Create(cfg, &error).has_value());
    CHECK(error.find("max_payload_bytes") != std::string::npos);

    cfg.max_payload_bytes = 64;
    cfg.endian = static_cast<keel::cdr::Endianness>(9);
    CHECK(!keel::CdrBridge::Create(cfg, &error).has_value());
    CHECK(error.find("endian") != std::string::npos);

    cfg.endian = keel::cdr::Endianness::kLittle;
    cfg.version = static_cast<keel::cdr::Version>(9);
    CHECK(!keel::CdrBridge::Create(cfg, &error).has_value());
    CHECK(error.find("version") != std::string::npos);

    cfg.version = keel::cdr::Version::kXcdr1;
    keel::idl::TypeDesc bad = kTickDesc;
    bad.layout_hash ^= 1ull;
    cfg.type = &bad;
    CHECK(!keel::CdrBridge::Create(cfg, &error).has_value());
    CHECK(error.find("描述非法") != std::string::npos);

    // 嵌套类型没注册：Create 必须拒绝，而不是运行期解码出垃圾。
    keel::cdr::ClearRegisteredTypes();
    cfg.type = &kNavDesc;
    cfg.max_payload_bytes = 128;
    CHECK(!keel::CdrBridge::Create(cfg, &error).has_value());
    CHECK(error.find("Pose") != std::string::npos);

    CHECK(keel::cdr::RegisterType(kPoseDesc));
    error = "stale";
    std::optional<keel::CdrBridge> ok = keel::CdrBridge::Create(cfg, &error);
    CHECK(ok.has_value());
    CHECK(error.empty());
    if (ok.has_value()) {
        CHECK_EQ(ok->pod_bytes(), sizeof(NavState));
        CHECK_EQ(ok->wire_bytes(), 45);
        CHECK(ok->valid());
        CHECK(ok->healthy());
        CHECK_EQ(ok->max_payload_bytes(), 128);
        CHECK(ok->encoding().version == keel::cdr::Version::kXcdr1);
    }
}

// [2] 端到端：通道 → CDR → 通道，逐字节等于原值。
void TestEndToEnd() {
    std::printf("[case] 端到端通道 ↔ CDR ↔ 通道\n");
    const std::string src_name = UniqueName("e2e_src");
    const std::string dst_name = UniqueName("e2e_dst");

    auto src_pub = keel::Publisher::Create(MakeChannelOptions(src_name, sizeof(Tick), 8));
    auto src_sub = keel::Subscriber::Open(MakeChannelOptions(src_name, sizeof(Tick), 8));
    auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(Tick), 8));
    auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(Tick), 8));
    CHECK(src_pub.has_value());
    CHECK(src_sub.has_value());
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!src_pub || !src_sub || !dst_pub || !dst_sub) {
        return;
    }

    auto bridge = CreateBridge(kTickDesc, 64);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }

    // 三个尺寸必须分开记：POD 24、CDR 21、对端上限 64。
    CHECK_EQ(bridge->pod_bytes(), sizeof(Tick));
    CHECK_EQ(bridge->wire_bytes(), 21);
    CHECK_EQ(bridge->max_payload_bytes(), 64);
    CHECK(bridge->wire_bytes() != bridge->pod_bytes());

    const Tick tick = MakeTick();
    CHECK(src_pub->Publish(&tick, sizeof(tick)));

    std::array<std::byte, 64> wire{};
    const size_t n = bridge->PumpOutbound(*src_sub, wire.data(), wire.size());
    CHECK_EQ(n, 21);
    CHECK_EQ(bridge->stats().bytes_out, 21);

    // 独立参考编码器：桥的输出必须逐字节等于 cdr::Encode。
    const std::vector<std::byte> reference = MakeWire(kTickDesc, &tick, keel::cdr::kCdrLE);
    CHECK_EQ(reference.size(), n);
    if (reference.size() == n) {
        CHECK(std::memcmp(wire.data(), reference.data(), n) == 0);
    }

    CHECK(bridge->PumpInbound(*dst_pub, wire.data(), n));
    Tick out;
    CHECK(ReadTick(*dst_sub, &out) == keel::dp::ReadStatus::kOk);
    CHECK(std::memcmp(&out, &tick, sizeof(tick)) == 0);

    const keel::CdrBridge::Stats stats = bridge->stats();
    CHECK_EQ(stats.outbound_frames, 1);
    CHECK_EQ(stats.inbound_frames, 1);
    CHECK_EQ(stats.outbound_dropped, 0);
    CHECK_EQ(stats.inbound_dropped, 0);
    CHECK_EQ(stats.decode_errors, 0);
    CHECK_EQ(stats.size_mismatches, 0);
    CHECK_EQ(stats.validate_errors, 0);
    CHECK_EQ(stats.bytes_out, 21);
    CHECK_EQ(stats.bytes_in, 21);

    // 空队列：PumpOutbound 返回 0，不阻塞；目标通道也没有多出来的帧。
    CHECK_EQ(bridge->PumpOutbound(*src_sub, wire.data(), wire.size()), 0);
    Tick extra;
    CHECK(dst_sub->ReadNext(&extra, sizeof(extra)) == keel::dp::ReadStatus::kEmpty);

    // PrintStats 是运维接口：关键字段要能被同一套脚本 grep 到。
    std::FILE* file = std::tmpfile();
    if (file != nullptr) {
        bridge->PrintStats(file);
        std::rewind(file);
        char line[512] = {};
        bool saw_header = false;
        bool saw_out = false;
        bool saw_in = false;
        while (std::fgets(line, static_cast<int>(sizeof(line)), file) != nullptr) {
            if (std::strstr(line, "pod_bytes=24") != nullptr &&
                std::strstr(line, "wire_bytes=21") != nullptr) {
                saw_header = true;
            }
            if (std::strstr(line, "outbound_frames=1") != nullptr)
                saw_out = true;
            if (std::strstr(line, "inbound_frames=1") != nullptr)
                saw_in = true;
        }
        std::fclose(file);
        CHECK(saw_header);
        CHECK(saw_out);
        CHECK(saw_in);
    }
}

// [3] 跨端序：同一份主机小端 POD，LE / BE 两条线格式各自往返。
void TestCrossEndian() {
    std::printf("[case] 跨端序 LE / BE\n");
    const Tick tick = MakeTick();

    const auto run_case = [&tick](keel::cdr::Encoding encoding,
                                  std::vector<std::byte>* saved_wire) {
        const std::string src_name =
            UniqueName(encoding.endianness == keel::cdr::Endianness::kLittle ? "endian_le_src"
                                                                             : "endian_be_src");
        const std::string dst_name =
            UniqueName(encoding.endianness == keel::cdr::Endianness::kLittle ? "endian_le_dst"
                                                                             : "endian_be_dst");

        auto src_pub = keel::Publisher::Create(MakeChannelOptions(src_name, sizeof(Tick), 8));
        auto src_sub = keel::Subscriber::Open(MakeChannelOptions(src_name, sizeof(Tick), 8));
        auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(Tick), 8));
        auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(Tick), 8));
        CHECK(src_pub.has_value());
        CHECK(src_sub.has_value());
        CHECK(dst_pub.has_value());
        CHECK(dst_sub.has_value());
        if (!src_pub || !src_sub || !dst_pub || !dst_sub) {
            return;
        }

        auto bridge = CreateBridge(kTickDesc, 64, encoding.endianness, encoding.version);
        CHECK(bridge.has_value());
        if (!bridge) {
            return;
        }

        CHECK(src_pub->Publish(&tick, sizeof(tick)));
        std::vector<std::byte> wire(64);
        const size_t n = bridge->PumpOutbound(*src_sub, wire.data(), wire.size());
        CHECK_EQ(n, 21);
        wire.resize(n);

        // 参考编码器代表“对端”：线格式字节必须完全一致，而不是自证。
        const std::vector<std::byte> reference = MakeWire(kTickDesc, &tick, encoding);
        CHECK_EQ(reference.size(), n);
        if (reference.size() == n) {
            CHECK(std::memcmp(wire.data(), reference.data(), n) == 0);
        }

        // 入方向：把**独立参考编码器**产生的线格式字节解码回主机小端 POD，
        // 排除“编码器和解码器互相自证”的可能。
        CHECK(bridge->PumpInbound(*dst_pub, reference.data(), reference.size()));
        Tick out;
        CHECK(ReadTick(*dst_sub, &out) == keel::dp::ReadStatus::kOk);
        CHECK(std::memcmp(&out, &tick, sizeof(tick)) == 0);

        *saved_wire = std::move(wire);
    };

    std::vector<std::byte> le_wire;
    std::vector<std::byte> be_wire;
    run_case(keel::cdr::kCdrLE, &le_wire);
    run_case(keel::cdr::kCdrBE, &be_wire);

    CHECK_EQ(le_wire.size(), 21);
    CHECK_EQ(be_wire.size(), 21);
    if (le_wire.size() == 21 && be_wire.size() == 21) {
        CHECK(std::memcmp(le_wire.data(), be_wire.data(), 21) != 0);
        // Tick.seq = 0x0123456789ABCDEF，首字段无填充。
        CHECK_EQ(std::to_integer<uint8_t>(le_wire[0]), 0xEF);
        CHECK_EQ(std::to_integer<uint8_t>(le_wire[7]), 0x01);
        CHECK_EQ(std::to_integer<uint8_t>(be_wire[0]), 0x01);
        CHECK_EQ(std::to_integer<uint8_t>(be_wire[7]), 0xEF);
    }

    // 反面控制：把 LE 字节按 BE 解，值必须不同。桥不猜端序，配置必须与对端
    // 一致；这条断言就是“没有自动识别”的证据，也是 docs/34 §7 的遗留项。
    if (le_wire.size() == 21) {
        Tick wrong;
        std::memset(&wrong, 0, sizeof(wrong));
        CHECK(keel::cdr::Decode(kTickDesc, le_wire.data(), le_wire.size(), &wrong,
                                keel::cdr::kCdrBE));
        CHECK(std::memcmp(&wrong, &tick, sizeof(tick)) != 0);
    }
}

// [4] XCDR1 vs XCDR2 的对齐差异：{uint8,uint64} 是 16 vs 12 字节。
void TestXcdrVersionAlignment() {
    std::printf("[case] XCDR1 / XCDR2 对齐差异\n");
    const std::string src_name = UniqueName("xcdr_src");

    auto src_pub = keel::Publisher::Create(MakeChannelOptions(src_name, sizeof(AlignProbe), 8));
    auto src_sub_v1 = keel::Subscriber::Open(MakeChannelOptions(src_name, sizeof(AlignProbe), 8));
    auto src_sub_v2 = keel::Subscriber::Open(MakeChannelOptions(src_name, sizeof(AlignProbe), 8));
    CHECK(src_pub.has_value());
    CHECK(src_sub_v1.has_value());
    CHECK(src_sub_v2.has_value());
    if (!src_pub || !src_sub_v1 || !src_sub_v2) {
        return;
    }

    auto v1 =
        CreateBridge(kAlignDesc, 64, keel::cdr::Endianness::kLittle, keel::cdr::Version::kXcdr1);
    auto v2 =
        CreateBridge(kAlignDesc, 64, keel::cdr::Endianness::kLittle, keel::cdr::Version::kXcdr2);
    CHECK(v1.has_value());
    CHECK(v2.has_value());
    if (!v1 || !v2) {
        return;
    }
    CHECK_EQ(v1->pod_bytes(), 16);
    CHECK_EQ(v2->pod_bytes(), 16);
    CHECK_EQ(v1->wire_bytes(), 16);
    CHECK_EQ(v2->wire_bytes(), 12);
    CHECK(v2->wire_bytes() != v2->pod_bytes());

    AlignProbe probe;
    std::memset(&probe, 0, sizeof(probe));
    probe.a = 0x12;
    probe.b = 0x0102030405060708ull;
    CHECK(src_pub->Publish(&probe, sizeof(probe)));

    std::array<std::byte, 64> wire1{};
    std::array<std::byte, 64> wire2{};
    const size_t n1 = v1->PumpOutbound(*src_sub_v1, wire1.data(), wire1.size());
    const size_t n2 = v2->PumpOutbound(*src_sub_v2, wire2.data(), wire2.size());
    CHECK_EQ(n1, 16);
    CHECK_EQ(n2, 12);

    constexpr uint8_t kExpectedXcdr1Le[16] = {
        0x12, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
    };
    constexpr uint8_t kExpectedXcdr2Le[12] = {
        0x12, 0x00, 0x00, 0x00, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
    };
    CHECK(std::memcmp(wire1.data(), kExpectedXcdr1Le, sizeof(kExpectedXcdr1Le)) == 0);
    CHECK(std::memcmp(wire2.data(), kExpectedXcdr2Le, sizeof(kExpectedXcdr2Le)) == 0);

    const std::string dst1_name = UniqueName("xcdr_v1_dst");
    const std::string dst2_name = UniqueName("xcdr_v2_dst");
    auto dst1_pub = keel::Publisher::Create(MakeChannelOptions(dst1_name, sizeof(AlignProbe), 8));
    auto dst1_sub = keel::Subscriber::Open(MakeChannelOptions(dst1_name, sizeof(AlignProbe), 8));
    auto dst2_pub = keel::Publisher::Create(MakeChannelOptions(dst2_name, sizeof(AlignProbe), 8));
    auto dst2_sub = keel::Subscriber::Open(MakeChannelOptions(dst2_name, sizeof(AlignProbe), 8));
    CHECK(dst1_pub.has_value());
    CHECK(dst1_sub.has_value());
    CHECK(dst2_pub.has_value());
    CHECK(dst2_sub.has_value());
    if (!dst1_pub || !dst1_sub || !dst2_pub || !dst2_sub) {
        return;
    }

    CHECK(v1->PumpInbound(*dst1_pub, wire1.data(), n1));
    CHECK(v2->PumpInbound(*dst2_pub, wire2.data(), n2));
    AlignProbe out1;
    AlignProbe out2;
    std::memset(&out1, 0xAA, sizeof(out1));
    std::memset(&out2, 0xAA, sizeof(out2));
    CHECK(dst1_sub->ReadNext(&out1, sizeof(out1)) == keel::dp::ReadStatus::kOk);
    CHECK(dst2_sub->ReadNext(&out2, sizeof(out2)) == keel::dp::ReadStatus::kOk);
    CHECK(std::memcmp(&out1, &probe, sizeof(probe)) == 0);
    CHECK(std::memcmp(&out2, &probe, sizeof(probe)) == 0);
}

// [5] 嵌套结构体（含结构体数组）往返。
void TestNestedStruct() {
    std::printf("[case] 嵌套结构体往返\n");
    CHECK(keel::cdr::RegisterType(kPoseDesc));

    const std::string src_name = UniqueName("nested_src");
    const std::string dst_name = UniqueName("nested_dst");
    auto src_pub = keel::Publisher::Create(MakeChannelOptions(src_name, sizeof(NavState), 8));
    auto src_sub = keel::Subscriber::Open(MakeChannelOptions(src_name, sizeof(NavState), 8));
    auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(NavState), 8));
    auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(NavState), 8));
    CHECK(src_pub.has_value());
    CHECK(src_sub.has_value());
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!src_pub || !src_sub || !dst_pub || !dst_sub) {
        return;
    }

    auto bridge = CreateBridge(kNavDesc, 128);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }
    CHECK_EQ(bridge->pod_bytes(), sizeof(NavState));
    CHECK_EQ(bridge->wire_bytes(), 45);

    NavState nav;
    std::memset(&nav, 0, sizeof(nav));
    nav.stamp = 0xFEDCBA9876543210ull;
    nav.poses[0] = Pose{1.0f, -2.0f, 3.5f, 1.0f};
    nav.poses[1] = Pose{-4.25f, 5.0f, -6.75f, 0.5f};
    nav.mode = 7;
    nav.armed = 1;

    CHECK(src_pub->Publish(&nav, sizeof(nav)));
    std::array<std::byte, 128> wire{};
    const size_t n = bridge->PumpOutbound(*src_sub, wire.data(), wire.size());
    CHECK_EQ(n, 45);

    const std::vector<std::byte> reference = MakeWire(kNavDesc, &nav, keel::cdr::kCdrLE);
    CHECK_EQ(reference.size(), n);
    if (reference.size() == n) {
        CHECK(std::memcmp(wire.data(), reference.data(), n) == 0);
    }

    CHECK(bridge->PumpInbound(*dst_pub, wire.data(), n));
    NavState out;
    std::memset(&out, 0xAA, sizeof(out));
    CHECK(dst_sub->ReadNext(&out, sizeof(out)) == keel::dp::ReadStatus::kOk);
    CHECK(std::memcmp(&out, &nav, sizeof(nav)) == 0);
}

// [6] bool 规范化：出方向非 0/1 → 0/1；入方向非 0/1 → POD 0/1。
void TestBoolCanonicalization() {
    std::printf("[case] bool 规范化\n");
    const std::string src_name = UniqueName("bool_src");
    const std::string dst_name = UniqueName("bool_dst");
    auto src_pub = keel::Publisher::Create(MakeChannelOptions(src_name, sizeof(StatusFrame), 8));
    auto src_sub = keel::Subscriber::Open(MakeChannelOptions(src_name, sizeof(StatusFrame), 8));
    auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(StatusFrame), 8));
    auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(StatusFrame), 8));
    CHECK(src_pub.has_value());
    CHECK(src_sub.has_value());
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!src_pub || !src_sub || !dst_pub || !dst_sub) {
        return;
    }

    auto bridge = CreateBridge(kStatusDesc, 64);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }

    // 直接发布原始字节：bool 的 POD 字节故意写 0x7F / 0x00，不构造非法 bool 对象。
    std::array<std::byte, 8> raw{};
    raw[0] = std::byte{0x78};
    raw[1] = std::byte{0x56};
    raw[2] = std::byte{0x34};
    raw[3] = std::byte{0x12};
    raw[4] = std::byte{0x7F};  // armed：非 0/1
    raw[5] = std::byte{0x00};  // ready：false
    raw[6] = std::byte{0x34};
    raw[7] = std::byte{0x12};
    CHECK(src_pub->Publish(raw.data(), raw.size()));

    std::array<std::byte, 64> wire{};
    const size_t n = bridge->PumpOutbound(*src_sub, wire.data(), wire.size());
    CHECK_EQ(n, 8);
    CHECK_EQ(std::to_integer<uint8_t>(wire[4]), 0x01);
    CHECK_EQ(std::to_integer<uint8_t>(wire[5]), 0x00);
    CHECK_EQ(std::to_integer<uint8_t>(wire[0]), 0x78);
    CHECK_EQ(std::to_integer<uint8_t>(wire[6]), 0x34);

    // 入方向：线上故意写 0x02 / 0xFF。cdr::Decode 把非 0 都解成 true，写回
    // POD 的 bool 字节只能是 0/1。
    std::array<std::byte, 8> dirty{};
    std::memcpy(dirty.data(), wire.data(), dirty.size());
    dirty[4] = std::byte{0x02};
    dirty[5] = std::byte{0xFF};
    CHECK(bridge->PumpInbound(*dst_pub, dirty.data(), dirty.size()));

    std::array<std::byte, 8> out{};
    CHECK(dst_sub->ReadNext(out.data(), out.size()) == keel::dp::ReadStatus::kOk);
    CHECK_EQ(std::to_integer<uint8_t>(out[4]), 0x01);
    CHECK_EQ(std::to_integer<uint8_t>(out[5]), 0x01);
    CHECK_EQ(std::to_integer<uint8_t>(out[0]), 0x78);
    CHECK_EQ(std::to_integer<uint8_t>(out[1]), 0x56);
    CHECK_EQ(std::to_integer<uint8_t>(out[2]), 0x34);
    CHECK_EQ(std::to_integer<uint8_t>(out[3]), 0x12);
    CHECK_EQ(std::to_integer<uint8_t>(out[6]), 0x34);
    CHECK_EQ(std::to_integer<uint8_t>(out[7]), 0x12);

    const keel::CdrBridge::Stats stats = bridge->stats();
    CHECK_EQ(stats.decode_errors, 0);
    CHECK_EQ(stats.validate_errors, 0);
}

// [7] 尺寸不匹配：通道宽度 != type->size 时拒绝读取、不丢帧、计数一次。
void TestOutboundLayoutMismatch() {
    std::printf("[case] 出方向通道宽度不匹配\n");
    auto bridge = CreateBridge(kTickDesc, 64);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }

    const std::string wrong_name = UniqueName("mismatch_out_wrong");
    auto wrong_pub = keel::Publisher::Create(MakeChannelOptions(wrong_name, sizeof(Tick) + 8, 8));
    auto wrong_sub = keel::Subscriber::Open(MakeChannelOptions(wrong_name, sizeof(Tick) + 8, 8));
    CHECK(wrong_pub.has_value());
    CHECK(wrong_sub.has_value());
    if (!wrong_pub || !wrong_sub) {
        return;
    }

    const Tick tick = MakeTick();
    std::array<std::byte, sizeof(Tick) + 8> wrong_frame{};
    std::memcpy(wrong_frame.data(), &tick, sizeof(tick));
    CHECK(wrong_pub->Publish(wrong_frame.data(), wrong_frame.size()));

    std::array<std::byte, 64> wire{};
    CHECK_EQ(bridge->PumpOutbound(*wrong_sub, wire.data(), wire.size()), 0);
    CHECK_EQ(bridge->stats().size_mismatches, 1);
    CHECK_EQ(bridge->stats().outbound_frames, 0);
    CHECK_EQ(bridge->stats().outbound_dropped, 0);
    CHECK(!bridge->healthy());

    // 关键：错配时**没有消费帧**。帧还在环里，修好配置后仍能读到。
    std::array<std::byte, sizeof(Tick) + 8> still_there{};
    CHECK(wrong_sub->ReadNext(still_there.data(), still_there.size()) == keel::dp::ReadStatus::kOk);
    CHECK_EQ(std::memcmp(still_there.data(), &tick, sizeof(tick)), 0);

    // 同一个桥换成宽度正确的源：latched 的 healthy 自动恢复。
    const std::string right_name = UniqueName("mismatch_out_right");
    auto right_pub = keel::Publisher::Create(MakeChannelOptions(right_name, sizeof(Tick), 8));
    auto right_sub = keel::Subscriber::Open(MakeChannelOptions(right_name, sizeof(Tick), 8));
    CHECK(right_pub.has_value());
    CHECK(right_sub.has_value());
    if (!right_pub || !right_sub) {
        return;
    }
    CHECK(right_pub->Publish(&tick, sizeof(tick)));
    // 缓冲小于 wire_bytes：不消费帧、计入 size_mismatches，换大缓冲后仍能成功。
    CHECK_EQ(bridge->PumpOutbound(*right_sub, wire.data(), 20), 0);
    CHECK_EQ(bridge->stats().size_mismatches, 2);
    CHECK_EQ(bridge->stats().outbound_frames, 0);
    CHECK_EQ(bridge->PumpOutbound(*right_sub, wire.data(), wire.size()), 21);
    CHECK_EQ(bridge->stats().outbound_frames, 1);
    CHECK_EQ(bridge->stats().size_mismatches, 2);  // 通道错配只计一次 + 一次 cap 不足
    CHECK(bridge->healthy());
}

// [8] 入方向尺寸：目标通道过宽、输入超过对端上限都计 size_mismatches；
//     尾部填充（len > wire_bytes）则必须接受。
void TestInboundSizePolicies() {
    std::printf("[case] 入方向尺寸策略\n");
    auto bridge = CreateBridge(kTickDesc, 64);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }
    const Tick tick = MakeTick();
    const std::vector<std::byte> wire = MakeWire(kTickDesc, &tick, keel::cdr::kCdrLE);
    CHECK_EQ(wire.size(), 21);
    if (wire.size() != 21) {
        return;
    }

    // 目标通道过宽：不能把 24 字节 POD 发布到 32 字节槽位（尾部无类型）。
    const std::string wrong_name = UniqueName("mismatch_in_wrong");
    auto wrong_pub = keel::Publisher::Create(MakeChannelOptions(wrong_name, sizeof(Tick) + 8, 8));
    auto wrong_sub = keel::Subscriber::Open(MakeChannelOptions(wrong_name, sizeof(Tick) + 8, 8));
    CHECK(wrong_pub.has_value());
    CHECK(wrong_sub.has_value());
    if (!wrong_pub || !wrong_sub) {
        return;
    }
    CHECK(!bridge->PumpInbound(*wrong_pub, wire.data(), wire.size()));
    CHECK_EQ(bridge->stats().size_mismatches, 1);
    CHECK_EQ(bridge->stats().inbound_dropped, 1);
    std::array<std::byte, sizeof(Tick) + 8> unused{};
    CHECK(wrong_sub->ReadNext(unused.data(), unused.size()) == keel::dp::ReadStatus::kEmpty);

    // 输入超过 max_payload_bytes：拒绝且不越界。
    const std::string dst_name = UniqueName("mismatch_in_ok");
    auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(Tick), 8));
    auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(Tick), 8));
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!dst_pub || !dst_sub) {
        return;
    }
    std::vector<std::byte> oversized(65, std::byte{0});
    std::memcpy(oversized.data(), wire.data(), wire.size());
    CHECK(!bridge->PumpInbound(*dst_pub, oversized.data(), oversized.size()));
    CHECK_EQ(bridge->stats().size_mismatches, 2);
    CHECK_EQ(bridge->stats().inbound_dropped, 2);

    // 固定帧补 0：len=64 > wire=21 但 <= max，必须解码成功；bytes_in 计输入长度。
    std::vector<std::byte> padded(64, std::byte{0});
    std::memcpy(padded.data(), wire.data(), wire.size());
    CHECK(bridge->PumpInbound(*dst_pub, padded.data(), padded.size()));
    Tick out;
    CHECK(ReadTick(*dst_sub, &out) == keel::dp::ReadStatus::kOk);
    CHECK(std::memcmp(&out, &tick, sizeof(tick)) == 0);

    const keel::CdrBridge::Stats stats = bridge->stats();
    CHECK_EQ(stats.inbound_frames, 1);
    CHECK_EQ(stats.inbound_dropped, 2);
    CHECK_EQ(stats.size_mismatches, 2);
    CHECK_EQ(stats.decode_errors, 0);
    CHECK_EQ(stats.bytes_in, 64);
}

// [9] 截断输入：len < wire_bytes → decode_errors，且一个字节都不发布。
void TestTruncatedInbound() {
    std::printf("[case] 截断 CDR 输入\n");
    auto bridge = CreateBridge(kTickDesc, 64);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }
    const Tick tick = MakeTick();
    const std::vector<std::byte> wire = MakeWire(kTickDesc, &tick, keel::cdr::kCdrLE);
    CHECK_EQ(wire.size(), 21);
    if (wire.size() != 21) {
        return;
    }

    const std::string dst_name = UniqueName("truncated_dst");
    auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(Tick), 8));
    auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(Tick), 8));
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!dst_pub || !dst_sub) {
        return;
    }

    CHECK(!bridge->PumpInbound(*dst_pub, nullptr, wire.size()));
    CHECK(!bridge->PumpInbound(*dst_pub, wire.data(), 0));
    CHECK(!bridge->PumpInbound(*dst_pub, wire.data(), 1));
    CHECK(!bridge->PumpInbound(*dst_pub, wire.data(), wire.size() - 1));
    CHECK(!bridge->PumpInbound(*dst_pub, wire.data(), wire.size() - 2));

    const keel::CdrBridge::Stats stats = bridge->stats();
    CHECK_EQ(stats.decode_errors, 5);
    CHECK_EQ(stats.inbound_dropped, 5);
    CHECK_EQ(stats.size_mismatches, 0);
    CHECK_EQ(stats.inbound_frames, 0);
    CHECK_EQ(stats.bytes_in, 0);

    Tick out;
    CHECK(dst_sub->ReadNext(&out, sizeof(out)) == keel::dp::ReadStatus::kEmpty);
}

// [10] 入方向环满：publish_drops 计数，排空后可继续。
void TestInboundRingFull() {
    std::printf("[case] 入方向环满\n");
    auto bridge = CreateBridge(kTickDesc, 64);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }
    const Tick tick = MakeTick();
    const std::vector<std::byte> wire = MakeWire(kTickDesc, &tick, keel::cdr::kCdrLE);
    CHECK_EQ(wire.size(), 21);
    if (wire.size() != 21) {
        return;
    }

    const std::string dst_name = UniqueName("full_dst");
    auto dst_pub = keel::Publisher::Create(MakeChannelOptions(dst_name, sizeof(Tick), 2));
    auto dst_sub = keel::Subscriber::Open(MakeChannelOptions(dst_name, sizeof(Tick), 2));
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!dst_pub || !dst_sub) {
        return;
    }

    CHECK(bridge->PumpInbound(*dst_pub, wire.data(), wire.size()));
    CHECK(bridge->PumpInbound(*dst_pub, wire.data(), wire.size()));
    CHECK(!bridge->PumpInbound(*dst_pub, wire.data(), wire.size()));  // depth=2 已满

    const keel::CdrBridge::Stats blocked = bridge->stats();
    CHECK_EQ(blocked.inbound_frames, 2);
    CHECK_EQ(blocked.inbound_dropped, 1);
    CHECK_EQ(blocked.publish_drops, 1);
    CHECK_EQ(blocked.decode_errors, 0);

    Tick out;
    CHECK(ReadTick(*dst_sub, &out) == keel::dp::ReadStatus::kOk);
    CHECK(std::memcmp(&out, &tick, sizeof(tick)) == 0);
    CHECK(ReadTick(*dst_sub, &out) == keel::dp::ReadStatus::kOk);

    CHECK(bridge->PumpInbound(*dst_pub, wire.data(), wire.size()));
    CHECK_EQ(bridge->stats().inbound_frames, 3);
    CHECK_EQ(bridge->stats().publish_drops, 1);
    CHECK(ReadTick(*dst_sub, &out) == keel::dp::ReadStatus::kOk);
    CHECK(std::memcmp(&out, &tick, sizeof(tick)) == 0);
}

// [11] verify_after_decode：描述表在 Create 之后被改坏 → validate_errors；
//      关闭校验的桥仍然发布（用来证明该开关真的生效）。
void TestValidateAfterDecode() {
    std::printf("[case] 解码后描述校验\n");
    keel::idl::FieldDesc mutable_fields[] = {
        KEEL_FIELD(StatusFrame, id),
        KEEL_FIELD(StatusFrame, armed),
        KEEL_FIELD(StatusFrame, ready),
        KEEL_FIELD(StatusFrame, mode),
    };
    const keel::idl::TypeDesc desc = keel::idl::MakeTypeDesc<StatusFrame>(
        "StatusFrameMutable", mutable_fields, CountOf(mutable_fields));

    auto verifying =
        CreateBridge(desc, 64, keel::cdr::Endianness::kLittle, keel::cdr::Version::kXcdr1, true);
    auto trusting =
        CreateBridge(desc, 64, keel::cdr::Endianness::kLittle, keel::cdr::Version::kXcdr1, false);
    CHECK(verifying.has_value());
    CHECK(trusting.has_value());
    if (!verifying || !trusting) {
        return;
    }

    StatusFrame frame;
    std::memset(&frame, 0, sizeof(frame));
    frame.id = 0x12345678u;
    frame.armed = true;
    frame.ready = false;
    frame.mode = 0x0A0Bu;
    const std::vector<std::byte> wire = MakeWire(desc, &frame, keel::cdr::kCdrLE);
    CHECK_EQ(wire.size(), 8);
    if (wire.size() != 8) {
        return;
    }

    const std::string verify_dst_name = UniqueName("validate_dst");
    const std::string trust_dst_name = UniqueName("novalidate_dst");
    auto verify_pub =
        keel::Publisher::Create(MakeChannelOptions(verify_dst_name, sizeof(StatusFrame), 8));
    auto verify_sub =
        keel::Subscriber::Open(MakeChannelOptions(verify_dst_name, sizeof(StatusFrame), 8));
    auto trust_pub =
        keel::Publisher::Create(MakeChannelOptions(trust_dst_name, sizeof(StatusFrame), 8));
    auto trust_sub =
        keel::Subscriber::Open(MakeChannelOptions(trust_dst_name, sizeof(StatusFrame), 8));
    CHECK(verify_pub.has_value());
    CHECK(verify_sub.has_value());
    CHECK(trust_pub.has_value());
    CHECK(trust_sub.has_value());
    if (!verify_pub || !verify_sub || !trust_pub || !trust_sub) {
        return;
    }

    CHECK(verifying->PumpInbound(*verify_pub, wire.data(), wire.size()));
    CHECK(trusting->PumpInbound(*trust_pub, wire.data(), wire.size()));
    std::array<std::byte, sizeof(StatusFrame)> first{};
    CHECK(verify_sub->ReadNext(first.data(), first.size()) == keel::dp::ReadStatus::kOk);
    CHECK(trust_sub->ReadNext(first.data(), first.size()) == keel::dp::ReadStatus::kOk);

    // Create 时已经复制了 TypeDesc 结构体，但字段表指针仍指向 mutable_fields。
    // 改字段偏移后：描述与编译时布局不再一致。
    mutable_fields[0].offset += 1;

    CHECK(!verifying->PumpInbound(*verify_pub, wire.data(), wire.size()));
    const keel::CdrBridge::Stats verify_stats = verifying->stats();
    CHECK_EQ(verify_stats.inbound_frames, 1);
    CHECK_EQ(verify_stats.inbound_dropped, 1);
    CHECK_EQ(verify_stats.validate_errors, 1);
    CHECK_EQ(verify_stats.decode_errors, 0);
    std::array<std::byte, sizeof(StatusFrame)> none{};
    CHECK(verify_sub->ReadNext(none.data(), none.size()) == keel::dp::ReadStatus::kEmpty);

    // 关闭校验的桥不查描述表，仍然用 Create 时编译好的计划解码并发布。
    CHECK(trusting->PumpInbound(*trust_pub, wire.data(), wire.size()));
    const keel::CdrBridge::Stats trust_stats = trusting->stats();
    CHECK_EQ(trust_stats.inbound_frames, 2);
    CHECK_EQ(trust_stats.validate_errors, 0);
    StatusFrame out;
    CHECK(trust_sub->ReadNext(&out, sizeof(out)) == keel::dp::ReadStatus::kOk);
    CHECK_EQ(out.id, frame.id);
    CHECK(out.armed);
    CHECK(!out.ready);
    CHECK_EQ(out.mode, frame.mode);

    mutable_fields[0].offset -= 1;  // 还原，避免影响后续用例（本函数局部变量）
}

// [12] 吞吐：1 KB / 64 KB 的出 / 入方向，对比纯 memcpy。
template <typename Fn>
double MeasureMbPerSecond(size_t bytes_per_call, size_t iterations, Fn&& fn) {
    const auto begin = std::chrono::steady_clock::now();
    for (size_t i = 0; i < iterations; ++i) {
        fn();
        std::atomic_signal_fence(std::memory_order_seq_cst);
    }
    const auto end = std::chrono::steady_clock::now();
    const double seconds = std::chrono::duration<double>(end - begin).count();
    if (seconds <= 0.0) {
        return 0.0;
    }
    return static_cast<double>(bytes_per_call) * static_cast<double>(iterations) / seconds / 1.0e6;
}

template <typename T>
void BenchFrame(const char* label, const keel::idl::TypeDesc& desc, size_t iterations,
                size_t warmup) {
    constexpr size_t kPayload = sizeof(T);
    const std::string src_name = UniqueName(std::string("bench_") + label + "_src");
    const std::string dst_name = UniqueName(std::string("bench_") + label + "_dst");

    auto src_pub = keel::Publisher::Create(MakeChannelOptions(src_name, kPayload, 8));
    auto src_sub = keel::Subscriber::Open(MakeChannelOptions(src_name, kPayload, 8));
    auto dst_pub =
        keel::Publisher::Create(MakeChannelOptions(dst_name, kPayload, 8, keel::Delivery::kLatest));
    CHECK(src_pub.has_value());
    CHECK(src_sub.has_value());
    CHECK(dst_pub.has_value());
    if (!src_pub || !src_sub || !dst_pub) {
        return;
    }

    auto bridge = CreateBridge(desc, kPayload, keel::cdr::Endianness::kLittle,
                               keel::cdr::Version::kXcdr1, true);
    CHECK(bridge.has_value());
    if (!bridge) {
        return;
    }

    // 出 / 入方向都用同一份源数据；0x5A 填充足以让每个字段都有非零值，
    // 而且不会引入 bool / NaN 之外的语义依赖（这两个类型都没有 bool）。
    std::vector<std::byte> pod(kPayload, std::byte{0x5A});
    std::vector<std::byte> wire(bridge->wire_bytes(), std::byte{0});
    std::vector<std::byte> copy_src(kPayload, std::byte{0x5A});
    std::vector<std::byte> copy_dst(kPayload, std::byte{0});

    size_t out_total = 0;
    for (size_t i = 0; i < warmup; ++i) {
        CHECK(src_pub->Publish(pod.data(), pod.size()));
        out_total += keel_gw_cdr_bench::PumpOut(*bridge, *src_sub, wire.data(), wire.size());
    }
    CHECK_EQ(out_total, warmup * wire.size());

    const double out_mbps = MeasureMbPerSecond(kPayload, iterations, [&] {
        src_pub->Publish(pod.data(), pod.size());
        out_total += keel_gw_cdr_bench::PumpOut(*bridge, *src_sub, wire.data(), wire.size());
    });
    CHECK_EQ(out_total, (warmup + iterations) * wire.size());

    size_t in_total = 0;
    for (size_t i = 0; i < warmup; ++i) {
        if (keel_gw_cdr_bench::PumpIn(*bridge, *dst_pub, wire.data(), wire.size()))
            ++in_total;
    }
    CHECK_EQ(in_total, warmup);

    auto no_verify = CreateBridge(desc, kPayload, keel::cdr::Endianness::kLittle,
                                  keel::cdr::Version::kXcdr1, false);
    CHECK(no_verify.has_value());
    size_t in_verify_total = 0;
    const double in_mbps_verify = MeasureMbPerSecond(kPayload, iterations, [&] {
        if (keel_gw_cdr_bench::PumpIn(*bridge, *dst_pub, wire.data(), wire.size()))
            ++in_verify_total;
    });

    size_t in_total_nv = 0;
    const double in_mbps_nv =
        no_verify ? MeasureMbPerSecond(kPayload, iterations,
                                       [&] {
                                           if (keel_gw_cdr_bench::PumpIn(*no_verify, *dst_pub,
                                                                         wire.data(), wire.size()))
                                               ++in_total_nv;
                                       })
                  : 0.0;
    CHECK_EQ(in_verify_total, iterations);
    if (no_verify) {
        CHECK_EQ(in_total_nv, iterations);
    }

    const double copy_mbps = MeasureMbPerSecond(kPayload, iterations, [&] {
        keel_gw_cdr_bench::Copy(copy_dst.data(), copy_src.data(), copy_dst.size());
    });

    const double out_fps = out_mbps * 1.0e6 / static_cast<double>(kPayload);
    const double in_fps = in_mbps_verify * 1.0e6 / static_cast<double>(kPayload);
    std::printf(
        "  %-4s pod=%llu wire=%llu  out %8.1f MB/s (%8.0f fps)  in %8.1f MB/s (%8.0f fps)  "
        "in(no-verify) %8.1f MB/s  memcpy %8.1f MB/s  ratio out=%.2fx in=%.2fx\n",
        label, static_cast<unsigned long long>(kPayload),
        static_cast<unsigned long long>(wire.size()), out_mbps, out_fps, in_mbps_verify, in_fps,
        in_mbps_nv, copy_mbps, out_mbps / copy_mbps, in_mbps_verify / copy_mbps);

    // 门槛压得很低：只抓“每帧重新编译 / 每帧分配 / 意外退化”这类病态回归。
    // sanitizer 插桩会把入站校验路径压到门槛以下，这不是产品吞吐。
#if !defined(KEEL_SANITIZER_BUILD) && !defined(__SANITIZE_ADDRESS__) && \
    !defined(__SANITIZE_THREAD__) && !defined(__SANITIZE_UNDEFINED__)
    CHECK(out_mbps > 10.0);
    CHECK(in_mbps_verify > 10.0);
    CHECK(copy_mbps > 50.0);
    if (no_verify) {
        CHECK(in_mbps_nv > 10.0);
    }
#endif
}

void TestThroughput() {
    std::printf("[case] 吞吐 1 KB / 64 KB\n");
    BenchFrame<Bench1K>("1K", kBench1KDesc, 20000, 200);
    BenchFrame<Bench64K>("64K", kBench64KDesc, 2000, 20);
}

}  // namespace gateway_cdr_test

int main() {
    std::printf("keel gateway_cdr tests\n");
    using namespace gateway_cdr_test;

    // Create 校验用例会清空并重新注册嵌套类型；先跑它，后续用例共用注册表。
    TestCreateErrors();
    TestEndToEnd();
    TestCrossEndian();
    TestXcdrVersionAlignment();
    TestNestedStruct();
    TestBoolCanonicalization();
    TestOutboundLayoutMismatch();
    TestInboundSizePolicies();
    TestTruncatedInbound();
    TestInboundRingFull();
    TestValidateAfterDecode();
    TestThroughput();

    if (g_failures == 0) {
        std::printf("PASS: all gateway_cdr tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
