// include/keel/rtps.h 的验收：RTPS Header + DATA 子消息 + 封装头。
//
// 规格与决策见 docs/49-rtps.md。覆盖：
//   1. 常量与结构体尺寸：Header 必须正好 20 B
//   2. Header 逐字节：magic / version 2.3 / vendorId / guidPrefix
//   3. 整帧黄金字节（LE）：id / flags / octetsToNextHeader / extraFlags /
//      octetsToInlineQos / EntityId / writerSN / 载荷，逐字节核
//   4. BE 帧的 framing 端序：octetsToNextHeader、extraFlags、octetsToInlineQos、
//      writerSN 全部大端；EntityId 不受 E 影响
//   5. Round-trip：Serialize -> Parse -> 字段相等，再 Serialize 逐字节相同
//   6. 封装头：CDR_BE / CDR_LE / PL_CDR_* / CDR2_* 的字节，与 cdr.h 交叉核对
//   7. 载荷补齐到 4 字节：Serialize 补 0、Parse 报告补齐后的长度、再写回原样
//   8. 截断：0..N-1 每个长度都返回 false，且不写输出
//   9. 缓冲不足：Serialize 返回 0 且一个字节都不写（canary 检查）
//  10. 畸形帧：Q=1 / D=1&&K=1 / K=1 / extraFlags!=0 / octetsToInlineQos 非法 /
//      D=0 带载荷 / 载荷装不下封装头 / magic / version / 子消息类型
//  11. octetsToInlineQos > 16：按对端给的偏移跳过未知字段（前向兼容）
//  12. 内容 > 65535：octetsToNextHeader 写 0，按整帧长度回读
//  13. EntityId 的 4 字节不透明语义
//  14. 与 CdrBridge 串联：通道 -> CDR -> RTPS -> 解析 -> CDR -> 通道（LE + BE）
//  15. 1 KB 载荷的封装 / 解封成本（只打印，门槛很低，抓病态回归）
//  16. SPDP 常量：端口映射 / 内置端点 entityId 与位图 / PID 值 / Duration 换算
//  17. ParameterList 的单个参数：PID 与 length 的端序、length 含 CDR 填充、
//      4 字节对齐、PID_SENTINEL、截断与 length 越界
//  18. ParticipantProxy 的黄金字节：最小集（LE + BE）与带 locator 的完整载荷
//  19. SPDP 整帧黄金字节与 round-trip：Serialize -> Parse -> 字段相等 -> 再
//      Serialize 逐字节相同；locator / expectsInlineQos / 重复 PID 语义
//  20. SPDP 的失败路径：缺 sentinel、截断、超长 length、未知 PID
//      （must-understand 位）、错 writerId、错封装、缓冲不足
//  21. lease_duration 的 fraction 边界（0、0x80000000、0xFFFFFFFF、INFINITE）
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。

#include "keel/rtps.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "keel/cdr.h"
#include "keel/channel.h"
#include "keel/gateway_cdr.h"
#include "keel/idl.h"
#include "xproc_tag.h"

namespace rtps_test {

int g_failures = 0;

// 吞吐用例的落点，防止循环被优化掉。
volatile size_t g_sink = 0;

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

using Bytes = std::vector<uint8_t>;
using keel::rtps::DataSubmessage;
using keel::rtps::Duration;
using keel::rtps::Encapsulation;
using keel::rtps::Endianness;
using keel::rtps::Header;
using keel::rtps::Locator;
using keel::rtps::ParameterView;
using keel::rtps::ParticipantProxyData;

// ------------------------------------------------------------------ 工具

bool SameBytes(const void* a, const void* b, size_t n) {
    return a != nullptr && b != nullptr && std::memcmp(a, b, n) == 0;
}

void Dump(const char* label, const void* data, size_t n) {
    const uint8_t* p = static_cast<const uint8_t*>(data);
    std::printf("  %-22s (%2zu):", label, n);
    for (size_t i = 0; i < n; ++i) {
        std::printf(" %02X", static_cast<unsigned>(p[i]));
    }
    std::printf("\n");
}

// CHECK 失败时才有用的逐字节比较：不通过就把两边的十六进制打出来。
void ExpectBytes(const char* what, const void* actual, const void* expected, size_t n, int line) {
    if (SameBytes(actual, expected, n)) {
        return;
    }
    std::printf("  FAIL %s:%d  bytes mismatch: %s\n", __FILE__, line, what);
    Dump("actual", actual, n);
    Dump("expected", expected, n);
    ++g_failures;
}

#define CHECK_BYTES(actual, expected, n) ExpectBytes(#actual, (actual), (expected), (n), __LINE__)

Header MakeHeader() {
    Header header;
    header.protocol_version_major = 2;
    header.protocol_version_minor = 3;
    header.vendor_id = {{0x01, 0xF0}};
    for (size_t i = 0; i < header.guid_prefix.size(); ++i) {
        header.guid_prefix[i] = static_cast<uint8_t>(0xA0 + i);
    }
    return header;
}

DataSubmessage MakeData(const void* payload, size_t payload_len, Endianness endian) {
    DataSubmessage data;
    data.reader_id = keel::rtps::kEntityIdUnknown;
    data.writer_id = keel::rtps::MakeEntityId(0x00, 0x00, 0x01, 0x02);
    data.sequence_number = 0x0102030405060708ull;
    data.payload = payload;
    data.payload_len = payload_len;
    data.endian = endian;
    return data;
}

Encapsulation Enc(uint16_t scheme, uint16_t options = 0) {
    Encapsulation enc;
    enc.scheme = scheme;
    enc.options = options;
    return enc;
}

/// 4 字节封装头 + 8 字节假载荷的 serializedPayload。
std::array<uint8_t, 12> MakePayloadLe() {
    return {{0x00, 0x01, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88}};
}

std::string UniqueName(const std::string& tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return XprocNamed("rtps_" + tag + "_" + std::to_string(tick) + "_" + std::to_string(counter));
}

/// 与 cdr.h 交叉核对封装头用的扁平类型。
struct Flat {
    uint32_t a;
    float b;
};
constexpr keel::idl::FieldDesc kFlatFields[] = {KEEL_FIELD(Flat, a), KEEL_FIELD(Flat, b)};
constexpr keel::idl::TypeDesc kFlatDesc = keel::idl::MakeTypeDesc<Flat>("Flat", kFlatFields, 2);

// ------------------------------------------------------------------ 1. 尺寸

void TestSizes() {
    std::printf("[case] 结构体 / 常量尺寸\n");
    // 4 字节 magic 是常量，不占结构体存储；线上整段头 = 4 + 16 = 20 字节。
    static_assert(sizeof(Header) == 16, "Header 字段必须是 16 字节");
    static_assert(sizeof(Encapsulation) == 4, "Encapsulation 必须是 4 字节");
    CHECK_EQ(sizeof(Header), 16);
    CHECK_EQ(sizeof(Encapsulation), 4);
    CHECK_EQ(keel::rtps::kHeaderSize, 20);
    CHECK_EQ(keel::rtps::kSubmessageHeaderSize, 4);
    CHECK_EQ(keel::rtps::kDataFieldsSize, 20);
    CHECK_EQ(keel::rtps::kDataInlineQosNone, 16);
    CHECK_EQ(keel::rtps::kMinFrameSize, 44);
    CHECK_EQ(Header::kMagic[0], 'R');
    CHECK_EQ(Header::kMagic[1], 'T');
    CHECK_EQ(Header::kMagic[2], 'P');
    CHECK_EQ(Header::kMagic[3], 'S');
    // 默认值：2.3 + Keel 占位 vendorId。
    Header defaults;
    CHECK_EQ(defaults.protocol_version_major, 2);
    CHECK_EQ(defaults.protocol_version_minor, 3);
    CHECK_EQ(defaults.vendor_id[0], 0x01);
    CHECK_EQ(defaults.vendor_id[1], 0xF0);
}

// ------------------------------------------------------------------ 2. Header 逐字节

void TestHeaderBytes() {
    std::printf("[case] Header 逐字节：magic + version 2.3 + vendorId + guidPrefix\n");
    const Header header = MakeHeader();
    const std::array<uint8_t, 4> payload = {{0x00, 0x01, 0x00, 0x00}};
    DataSubmessage data;
    data.payload = payload.data();
    data.payload_len = payload.size();

    uint8_t frame[64];
    const size_t n = keel::rtps::SerializeData(frame, sizeof(frame), header, data, nullptr);
    CHECK_EQ(n, 20u + 4u + 24u);  // Header + 子消息头 + DATA(20 固定 + 4 载荷)

    const uint8_t expected[20] = {
        'R',  'T',  'P',  'S',  // magic
        0x02, 0x03,             // protocolVersion 2.3：major/minor 各 1 字节
        0x01, 0xF0,             // vendorId（Keel 占位）
        0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB,
    };
    CHECK_BYTES(frame, expected, sizeof(expected));

    // 头里的 version 不是 uint16：2.3 的字节是 02 03，不是 00 02 00 03。
    CHECK_EQ(frame[4], 0x02);
    CHECK_EQ(frame[5], 0x03);
    CHECK_EQ(frame[6], 0x01);
    CHECK_EQ(frame[7], 0xF0);

    Header parsed;
    DataSubmessage parsed_data;
    CHECK(keel::rtps::ParseData(frame, n, &parsed, &parsed_data, nullptr));
    CHECK(parsed == header);
    CHECK_EQ(parsed_data.payload_len, payload.size());

    // 任务书草稿的 4 参数签名也必须可用（error 是带默认值的可选参数）。
    CHECK_EQ(keel::rtps::SerializeData(frame, sizeof(frame), header, data), n);
    Header parsed4;
    DataSubmessage data4;
    CHECK(keel::rtps::ParseData(frame, n, &parsed4, &data4));
    CHECK(parsed4 == header);
}

// ------------------------------------------------------------------ 3. 整帧黄金字节（LE）

void TestGoldenFrameLe() {
    std::printf("[case] 整帧黄金字节（LE）：子消息头 + 固定字段 + 载荷\n");
    std::array<uint8_t, 4> payload = {{0x00, 0x01, 0x00, 0x00}};

    Header header;  // 全 0 前缀，方便对照
    header.guid_prefix = {};
    DataSubmessage data;
    data.reader_id = keel::rtps::kEntityIdUnknown;
    data.writer_id = keel::rtps::MakeEntityId(0x00, 0x00, 0x01, 0x02);
    data.sequence_number = 0x0102030405060708ull;
    data.payload = payload.data();
    data.payload_len = payload.size();
    data.endian = Endianness::kLittle;

    uint8_t frame[64];
    const size_t n = keel::rtps::SerializeData(frame, sizeof(frame), header, data, nullptr);
    CHECK_EQ(n, 48u);

    // Header(20) | 子消息头(4) | extraFlags+octetsToInlineQos(4) | reader(4) |
    // writer(4) | writerSN(8) | payload(4)。
    // clang-format off
    // Header(20) | 子消息头(4) | 固定字段(20) | payload(4)
    const uint8_t expected[48] = {
        'R',  'T',  'P',  'S',  0x02, 0x03, 0x01, 0xF0, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x15, 0x05, 0x18, 0x00,
        0x00, 0x00, 0x10, 0x00,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x02,
        0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
        0x00, 0x01, 0x00, 0x00,
    };
    // clang-format on
    CHECK_BYTES(frame, expected, sizeof(expected));
    Dump("frame", frame, n);

    // 同一帧按 BE 写：E=0，所有多字节字段反过来，EntityId 不变。
    data.endian = Endianness::kBig;
    const size_t nb = keel::rtps::SerializeData(frame, sizeof(frame), header, data, nullptr);
    CHECK_EQ(nb, 48u);
    // clang-format off
    // 同一帧按 BE 写：E=0，多字节字段反过来，EntityId 不变。
    const uint8_t expected_be[48] = {
        'R',  'T',  'P',  'S',  0x02, 0x03, 0x01, 0xF0, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x15, 0x04, 0x00, 0x18,
        0x00, 0x00, 0x00, 0x10,
        0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x01, 0x02,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x00, 0x01, 0x00, 0x00,
    };
    // clang-format on
    CHECK_BYTES(frame, expected_be, sizeof(expected_be));
    Dump("frame(BE)", frame, nb);
}

// ------------------------------------------------------------------ 4. Round-trip

void TestRoundTrip() {
    std::printf("[case] Round-trip：LE / BE 两套端序\n");
    const std::array<uint8_t, 12> payload = MakePayloadLe();
    const Header header = MakeHeader();

    for (Endianness endian : {Endianness::kLittle, Endianness::kBig}) {
        const DataSubmessage data = MakeData(payload.data(), payload.size(), endian);
        Bytes frame(keel::rtps::DataFrameSize(data));
        CHECK_EQ(frame.size(), 20u + 4u + 20u + 12u);

        const char* error = "stale";
        const size_t n =
            keel::rtps::SerializeData(frame.data(), frame.size(), header, data, &error);
        CHECK_EQ(n, frame.size());
        CHECK(error == nullptr);

        Header parsed_header;
        DataSubmessage parsed;
        error = "stale";
        CHECK(keel::rtps::ParseData(frame.data(), frame.size(), &parsed_header, &parsed, &error));
        CHECK(error == nullptr);
        CHECK(parsed_header == header);
        CHECK_EQ(parsed.reader_id, data.reader_id);
        CHECK_EQ(parsed.writer_id, data.writer_id);
        CHECK_EQ(parsed.sequence_number, data.sequence_number);
        CHECK_EQ(parsed.payload_len, payload.size());
        CHECK(parsed.endian == endian);
        CHECK(SameBytes(parsed.payload, payload.data(), payload.size()));

        // 对称：Parse 出来的字段再写一遍，逐字节相同。
        Bytes again(frame.size());
        CHECK_EQ(
            keel::rtps::SerializeData(again.data(), again.size(), parsed_header, parsed, nullptr),
            frame.size());
        CHECK(SameBytes(again.data(), frame.data(), frame.size()));
    }
}

// ------------------------------------------------------------------ 5. 封装头

void TestEncapsulation() {
    std::printf("[case] Encapsulation：4 字节、大端 scheme/options、与 cdr.h 对齐\n");
    struct Case {
        uint16_t scheme;
        uint16_t options;
        uint8_t bytes[4];
    };
    const Case cases[] = {
        {Encapsulation::kCdrBe, 0, {0x00, 0x00, 0x00, 0x00}},
        {Encapsulation::kCdrLe, 0, {0x00, 0x01, 0x00, 0x00}},
        {Encapsulation::kPlCdrBe, 0, {0x00, 0x02, 0x00, 0x00}},
        {Encapsulation::kPlCdrLe, 0, {0x00, 0x03, 0x00, 0x00}},
        {Encapsulation::kCdr2Be, 0, {0x00, 0x10, 0x00, 0x00}},
        {Encapsulation::kCdr2Le, 0, {0x00, 0x11, 0x00, 0x00}},
        {Encapsulation::kCdrLe, 0x0102, {0x00, 0x01, 0x01, 0x02}},
    };
    for (const Case& c : cases) {
        uint8_t out[4] = {0xEE, 0xEE, 0xEE, 0xEE};
        CHECK_EQ(keel::rtps::SerializeEncapsulation(out, sizeof(out), Enc(c.scheme, c.options)), 4);
        CHECK_BYTES(out, c.bytes, 4);

        Encapsulation parsed;
        CHECK(keel::rtps::ParseEncapsulation(out, sizeof(out), &parsed));
        CHECK_EQ(parsed.scheme, c.scheme);
        CHECK_EQ(parsed.options, c.options);
    }

    // 容量 0..3：返回 0 且不写。
    for (size_t cap = 0; cap < 4; ++cap) {
        uint8_t out[4] = {0xEE, 0xEE, 0xEE, 0xEE};
        CHECK_EQ(keel::rtps::SerializeEncapsulation(out, cap, Enc(Encapsulation::kCdrLe)), 0);
        for (size_t i = 0; i < sizeof(out); ++i) {
            CHECK_EQ(out[i], 0xEE);
        }
    }

    // 截断输入：0..3 都失败，且不写输出。
    const uint8_t wire[4] = {0x00, 0x01, 0x00, 0x00};
    for (size_t len = 0; len < 4; ++len) {
        Encapsulation parsed;
        parsed.scheme = 0xDEAD;
        parsed.options = 0xBEEF;
        CHECK(!keel::rtps::ParseEncapsulation(wire, len, &parsed));
        CHECK_EQ(parsed.scheme, 0xDEAD);
        CHECK_EQ(parsed.options, 0xBEEF);
    }

    // 与 cdr.h 的参考实现交叉核对：同一份表示标识必须写出同样的 4 个字节。
    // 这是两个独立实现之间的一致性证据，不是自证。
    Flat flat{0x11223344u, 1.5f};
    const struct {
        keel::cdr::Encoding encoding;
        uint16_t scheme;
    } references[] = {
        {keel::cdr::kCdrLE, Encapsulation::kCdrLe},
        {keel::cdr::kCdrBE, Encapsulation::kCdrBe},
    };
    for (const auto& ref : references) {
        std::byte encoded[64] = {};
        const size_t n =
            keel::cdr::EncodeEncapsulated(kFlatDesc, &flat, encoded, sizeof(encoded), ref.encoding);
        CHECK(n > 4);
        uint8_t ours[4] = {};
        CHECK_EQ(keel::rtps::SerializeEncapsulation(ours, sizeof(ours), Enc(ref.scheme)), 4);
        CHECK_BYTES(ours, encoded, 4);
    }

    // 拼接 [封装头][CDR] 与拆包。
    const uint8_t cdr[5] = {0xAA, 0xBB, 0xCC, 0xDD, 0xEE};
    uint8_t payload[16] = {};
    CHECK_EQ(keel::rtps::SerializeEncapsulatedPayload(payload, sizeof(payload),
                                                      Enc(Encapsulation::kCdrLe), cdr, sizeof(cdr)),
             9);
    CHECK_EQ(payload[0], 0x00);
    CHECK_EQ(payload[1], 0x01);
    CHECK(SameBytes(payload + 4, cdr, sizeof(cdr)));

    Encapsulation enc_out;
    const void* body = nullptr;
    size_t body_len = 0;
    CHECK(keel::rtps::ParseEncapsulatedPayload(payload, 9, &enc_out, &body, &body_len));
    CHECK(enc_out == Enc(Encapsulation::kCdrLe));
    CHECK_EQ(body_len, sizeof(cdr));
    CHECK(SameBytes(body, cdr, sizeof(cdr)));
    CHECK(!keel::rtps::ParseEncapsulatedPayload(payload, 3, &enc_out, &body, &body_len));
}

// ------------------------------------------------------------------ 6. 补齐到 4 字节

void TestPadding() {
    std::printf("[case] 载荷补齐到 4 字节 + Parse 报告补齐后的长度\n");
    // payload = [封装头 4][CDR 3] = 7 字节 -> 补 1 个 0 到 8。
    const uint8_t payload[7] = {0x00, 0x01, 0x00, 0x00, 0xAA, 0xBB, 0xCC};
    const Header header = MakeHeader();
    DataSubmessage data = MakeData(payload, sizeof(payload), Endianness::kLittle);

    CHECK_EQ(keel::rtps::DataFrameSize(data), 20u + 4u + 20u + 8u);
    uint8_t frame[64];
    const size_t n = keel::rtps::SerializeData(frame, sizeof(frame), header, data, nullptr);
    CHECK_EQ(n, 52u);
    // content = 20 + 8 = 28（0x1C），载荷区 7 字节数据 + 1 字节 0。
    CHECK_EQ(frame[22], 0x1C);
    CHECK_EQ(frame[23], 0x00);
    CHECK_EQ(frame[44 + 7], 0x00);

    DataSubmessage parsed;
    Header parsed_header;
    CHECK(keel::rtps::ParseData(frame, n, &parsed_header, &parsed, nullptr));
    CHECK_EQ(parsed.payload_len, 8u);  // 包含 1 字节补齐：RTPS 没有独立长度字段
    CHECK_EQ(static_cast<const uint8_t*>(parsed.payload)[7], 0x00);

    // 用 Parse 出来的长度再写一遍：应当逐字节相同（补齐已成事实）。
    uint8_t again[64];
    CHECK_EQ(keel::rtps::SerializeData(again, sizeof(again), parsed_header, parsed, nullptr), n);
    CHECK(SameBytes(again, frame, n));

    // 5 字节载荷 -> 补 3。
    data.payload_len = 5;
    data.payload = payload;
    CHECK_EQ(keel::rtps::DataFrameSize(data), 20u + 4u + 20u + 8u);
    CHECK_EQ(keel::rtps::SerializeData(frame, sizeof(frame), header, data, nullptr), 52u);
    CHECK_EQ(frame[22], 0x1C);
    // 5 字节载荷占 44..48，49..51 是补齐的 0。
    CHECK_EQ(frame[44 + 4], payload[4]);
    CHECK_EQ(frame[44 + 5], 0x00);
    CHECK_EQ(frame[44 + 6], 0x00);
    CHECK_EQ(frame[44 + 7], 0x00);
}

// ------------------------------------------------------------------ 7. 截断

void TestTruncation() {
    std::printf("[case] 截断：0..N-1 全部拒绝，且不写输出\n");
    const std::array<uint8_t, 8> payload = {{0x00, 0x01, 0x00, 0x00, 1, 2, 3, 4}};
    const Header header = MakeHeader();
    const DataSubmessage data = MakeData(payload.data(), payload.size(), Endianness::kLittle);

    uint8_t frame[64];
    const size_t n = keel::rtps::SerializeData(frame, sizeof(frame), header, data, nullptr);
    CHECK_EQ(n, 52u);

    for (size_t len = 0; len < n; ++len) {
        Header parsed_header;
        parsed_header.protocol_version_major = 0xEE;
        parsed_header.protocol_version_minor = 0xEE;
        parsed_header.guid_prefix.fill(0xEE);
        DataSubmessage parsed;
        parsed.sequence_number = 0xDEADBEEFull;
        parsed.payload = reinterpret_cast<const void*>(static_cast<uintptr_t>(0x1234));
        parsed.payload_len = 0xEEEE;

        const char* error = "stale";
        CHECK(!keel::rtps::ParseData(frame, len, &parsed_header, &parsed, &error));
        CHECK(error != nullptr);
        // 失败不写输出。
        CHECK_EQ(parsed_header.protocol_version_major, 0xEE);
        CHECK_EQ(parsed_header.protocol_version_minor, 0xEE);
        CHECK_EQ(parsed_header.guid_prefix[0], 0xEE);
        CHECK_EQ(parsed.sequence_number, 0xDEADBEEFull);
        CHECK_EQ(parsed.payload_len, 0xEEEE);
        CHECK(parsed.payload == reinterpret_cast<const void*>(static_cast<uintptr_t>(0x1234)));
    }

    // 声明长度与整帧不一致：少了（截断）和多了（尾部多余字节）都要拒绝。
    Header parsed_header;
    DataSubmessage parsed;
    CHECK(!keel::rtps::ParseData(frame, n - 1, &parsed_header, &parsed, nullptr));

    uint8_t extended[64];
    std::memcpy(extended, frame, n);
    extended[n] = 0x00;
    CHECK(!keel::rtps::ParseData(extended, n + 1, &parsed_header, &parsed, nullptr));
}

// ------------------------------------------------------------------ 8. 缓冲不足

void TestBufferTooSmall() {
    std::printf("[case] 缓冲不足：返回 0 且一个字节都不写\n");
    const std::array<uint8_t, 12> payload = MakePayloadLe();
    const Header header = MakeHeader();
    const DataSubmessage data = MakeData(payload.data(), payload.size(), Endianness::kBig);

    const size_t need = keel::rtps::DataFrameSize(data);
    CHECK_EQ(need, 56u);  // 20 + 4 + 20 + 12

    std::vector<uint8_t> buffer(need + 16, 0xAA);
    for (size_t cap = 0; cap < need; ++cap) {
        const char* error = "stale";
        CHECK_EQ(keel::rtps::SerializeData(buffer.data(), cap, header, data, &error), 0);
        CHECK(error != nullptr);
        for (size_t i = 0; i < buffer.size(); ++i) {
            CHECK_EQ(buffer[i], 0xAA);  // 连前 cap 个字节都没有写
        }
    }

    // 正好够：成功，且 canary 不被踩。
    CHECK_EQ(keel::rtps::SerializeData(buffer.data(), need, header, data, nullptr), need);
    for (size_t i = need; i < buffer.size(); ++i) {
        CHECK_EQ(buffer[i], 0xAA);
    }

    // 参数不自洽：payload 为空但给了长度。
    DataSubmessage bad = data;
    bad.payload = nullptr;
    CHECK_EQ(keel::rtps::SerializeData(buffer.data(), buffer.size(), header, bad, nullptr), 0);
    // payload 非空但长度为 0：视为没有载荷（D=0），合法。
    bad.payload = payload.data();
    bad.payload_len = 0;
    CHECK_EQ(keel::rtps::SerializeData(buffer.data(), buffer.size(), header, bad, nullptr),
             20u + 4u + 20u);
    // out 为空。
    CHECK_EQ(keel::rtps::SerializeData(nullptr, buffer.size(), header, data, nullptr), 0);
    // version.major != 2。
    Header bad_header = header;
    bad_header.protocol_version_major = 1;
    CHECK_EQ(keel::rtps::SerializeData(buffer.data(), buffer.size(), bad_header, data, nullptr), 0);
}

// ------------------------------------------------------------------ 9. 畸形帧

/// 手工拼一帧：Header + DATA，内容字段按调用方给的参数写。用于构造本实现
/// 拒绝的畸形帧（正常路径用 SerializeData）。
Bytes MakeRawFrame(uint8_t flags, uint16_t octets_to_next, uint16_t extra_flags,
                   uint16_t octets_to_inline, uint32_t reader_id, uint32_t writer_id,
                   uint64_t sequence_number, const Bytes& tail, bool little_endian) {
    const auto put16 = [little_endian](Bytes* out, uint16_t value) {
        if (little_endian) {
            out->push_back(static_cast<uint8_t>(value & 0xFFu));
            out->push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
        } else {
            out->push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
            out->push_back(static_cast<uint8_t>(value & 0xFFu));
        }
    };
    const auto put32 = [](Bytes* out, uint32_t value) {
        out->push_back(static_cast<uint8_t>((value >> 24) & 0xFFu));
        out->push_back(static_cast<uint8_t>((value >> 16) & 0xFFu));
        out->push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
        out->push_back(static_cast<uint8_t>(value & 0xFFu));
    };
    const auto put64 = [little_endian](Bytes* out, uint64_t value) {
        for (size_t i = 0; i < 8; ++i) {
            const size_t shift = little_endian ? i * 8 : (7 - i) * 8;
            out->push_back(static_cast<uint8_t>((value >> shift) & 0xFFu));
        }
    };

    Bytes frame;
    frame.insert(frame.end(), {'R', 'T', 'P', 'S', 0x02, 0x03, 0x01, 0xF0});
    frame.resize(20, 0x00);  // guidPrefix 全 0
    frame.push_back(keel::rtps::kSubmessageIdData);
    frame.push_back(flags);
    put16(&frame, octets_to_next);
    put16(&frame, extra_flags);
    put16(&frame, octets_to_inline);
    put32(&frame, reader_id);
    put32(&frame, writer_id);
    put64(&frame, sequence_number);
    frame.insert(frame.end(), tail.begin(), tail.end());
    return frame;
}

void TestMalformedFrames() {
    std::printf("[case] 畸形帧：每个拒绝理由都要有，且不写输出\n");
    struct Case {
        const char* what;
        Bytes frame;
        const char* error_hint;  // 期望 error 里出现的子串（nullptr 表示不检查）
    };
    const Bytes payload4 = {0x00, 0x01, 0x00, 0x00};
    std::vector<Case> cases;

    // Q=1：带 inline QoS，本子集不解析参数列表。
    cases.push_back(
        {"Q=1", MakeRawFrame(0x01 | 0x02 | 0x04, 20, 0, 16, 0, 0, 1, {}, true), "inline QoS"});
    // D=1 且 K=1：规范禁止。
    cases.push_back(
        {"D=1,K=1", MakeRawFrame(0x01 | 0x04 | 0x08, 24, 0, 16, 0, 0, 1, payload4, true), "K=1"});
    // 只有 key。
    cases.push_back({"K=1", MakeRawFrame(0x01 | 0x08, 20, 0, 16, 0, 0, 1, {}, true), "key"});
    // extraFlags != 0。
    cases.push_back({"extraFlags=1", MakeRawFrame(0x01 | 0x04, 24, 1, 16, 0, 0, 1, payload4, true),
                     "extraFlags"});
    // octetsToInlineQos 小于 16：payload 会压在 readerId 上。
    cases.push_back({"inlineQos=12", MakeRawFrame(0x01 | 0x04, 24, 0, 12, 0, 0, 1, payload4, true),
                     "octetsToInlineQos"});
    // 不是 4 的倍数。
    cases.push_back({"inlineQos=18", MakeRawFrame(0x01 | 0x04, 24, 0, 18, 0, 0, 1, payload4, true),
                     "octetsToInlineQos"});
    // D=0 却带载荷。
    cases.push_back(
        {"D=0 with bytes", MakeRawFrame(0x01, 24, 0, 16, 0, 0, 1, payload4, true), "D=0"});
    // D=1 但载荷只有 3 字节（装不下 4 字节封装头）。
    cases.push_back({"short payload",
                     MakeRawFrame(0x01 | 0x04, 23, 0, 16, 0, 0, 1, {1, 2, 3}, true), "封装头"});
    // magic / version / 子消息类型。
    {
        Bytes frame = MakeRawFrame(0x01 | 0x04, 24, 0, 16, 0, 0, 1, payload4, true);
        frame[0] = 'X';
        cases.push_back({"bad magic", frame, "magic"});
    }
    {
        Bytes frame = MakeRawFrame(0x01 | 0x04, 24, 0, 16, 0, 0, 1, payload4, true);
        frame[4] = 1;
        cases.push_back({"version 1", frame, "protocolVersion"});
    }
    {
        Bytes frame = MakeRawFrame(0x01 | 0x04, 24, 0, 16, 0, 0, 1, payload4, true);
        frame[20] = 0x12;  // INFO_TS
        cases.push_back({"first submessage != DATA", frame, "DATA"});
    }
    // BE 帧同样能触发：octetsToInlineQos 按 BE 读成 0x1200 -> 拒绝。
    cases.push_back({"BE bad inlineQos", MakeRawFrame(0x04, 24, 0, 18, 0, 0, 1, payload4, false),
                     "octetsToInlineQos"});

    for (const Case& c : cases) {
        Header header;
        header.protocol_version_major = 0xEE;
        DataSubmessage data;
        data.sequence_number = 0xDEADBEEFull;
        data.payload_len = 0xEEEE;
        const char* error = nullptr;
        const bool ok =
            keel::rtps::ParseData(c.frame.data(), c.frame.size(), &header, &data, &error);
        if (ok) {
            std::printf("  FAIL 畸形帧被接受：%s\n", c.what);
            Dump("frame", c.frame.data(), c.frame.size());
            ++g_failures;
            continue;
        }
        if (error == nullptr) {
            std::printf("  FAIL 畸形帧没有 error：%s\n", c.what);
            ++g_failures;
        } else if (c.error_hint != nullptr && std::strstr(error, c.error_hint) == nullptr) {
            std::printf("  FAIL 畸形帧 error 不含 \"%s\"：%s -> %s\n", c.error_hint, c.what, error);
            ++g_failures;
        }
        CHECK_EQ(header.protocol_version_major, 0xEE);
        CHECK_EQ(data.payload_len, 0xEEEE);
    }

    // 合法但没有载荷（D=0）：content 20 字节，Parse 返回 payload=nullptr / len=0。
    const Bytes no_payload = MakeRawFrame(0x01, 20, 0, 16, 0, 0, 7, {}, true);
    Header header;
    DataSubmessage data;
    CHECK(keel::rtps::ParseData(no_payload.data(), no_payload.size(), &header, &data, nullptr));
    CHECK(data.payload == nullptr);
    CHECK_EQ(data.payload_len, 0u);
    CHECK_EQ(data.sequence_number, 7u);
    CHECK(data.endian == Endianness::kLittle);

    // 前向兼容：octetsToInlineQos > 16 时按对端给的偏移跳过未知固定字段。
    // 内容 = 4 + 20 + 4 = 28：20 字节固定 + 4 字节未知扩展 + 4 字节载荷。
    const Bytes forward = MakeRawFrame(0x01 | 0x04, 28, 0, 20, 0x00000000u, 0x00000102u, 0x11u,
                                       {0xDE, 0xAD, 0xBE, 0xEF, 0x00, 0x01, 0x00, 0x00}, true);
    CHECK_EQ(forward.size(), 20u + 4u + 28u);
    CHECK(keel::rtps::ParseData(forward.data(), forward.size(), &header, &data, nullptr));
    CHECK_EQ(data.payload_len, 4u);
    CHECK(SameBytes(data.payload, payload4.data(), payload4.size()));
    CHECK_EQ(static_cast<const uint8_t*>(data.payload)[0], 0x00);
    CHECK_EQ(static_cast<const uint8_t*>(data.payload)[1], 0x01);
}

// ------------------------------------------------------------------ 10. 大载荷 / 长度 0

void TestLargePayload() {
    std::printf("[case] 内容 > 65535：octetsToNextHeader 写 0，按整帧长度回读\n");
    const Header header = MakeHeader();

    // 65512 + 20 = 65532 <= 65535：写真实长度。
    {
        Bytes payload(65512, 0x5A);
        payload[0] = 0x00;
        payload[1] = 0x01;
        DataSubmessage data;
        data.payload = payload.data();
        data.payload_len = payload.size();
        const size_t need = keel::rtps::DataFrameSize(data);
        CHECK_EQ(need, 20u + 4u + 20u + 65512u);
        Bytes frame(need);
        CHECK_EQ(keel::rtps::SerializeData(frame.data(), frame.size(), header, data, nullptr),
                 need);
        // octetsToNextHeader = 65532 = 0xFFFC，LE 字节 FC FF。
        CHECK_EQ(frame[22], 0xFC);
        CHECK_EQ(frame[23], 0xFF);

        Header parsed_header;
        DataSubmessage parsed;
        CHECK(keel::rtps::ParseData(frame.data(), frame.size(), &parsed_header, &parsed, nullptr));
        CHECK_EQ(parsed.payload_len, payload.size());
        CHECK(SameBytes(parsed.payload, payload.data(), payload.size()));
    }

    // 65516 + 20 = 65536 > 65535：octetsToNextHeader 写 0。
    {
        Bytes payload(65516, 0xA5);
        payload[0] = 0x00;
        payload[1] = 0x01;
        DataSubmessage data;
        data.payload = payload.data();
        data.payload_len = payload.size();
        const size_t need = keel::rtps::DataFrameSize(data);
        Bytes frame(need);
        CHECK_EQ(keel::rtps::SerializeData(frame.data(), frame.size(), header, data, nullptr),
                 need);
        CHECK_EQ(frame[22], 0x00);
        CHECK_EQ(frame[23], 0x00);
        CHECK_EQ(frame[21], 0x05);  // E|D

        Header parsed_header;
        DataSubmessage parsed;
        CHECK(keel::rtps::ParseData(frame.data(), frame.size(), &parsed_header, &parsed, nullptr));
        CHECK_EQ(parsed.payload_len, payload.size());
        CHECK(SameBytes(parsed.payload, payload.data(), payload.size()));

        Bytes again(need);
        CHECK_EQ(
            keel::rtps::SerializeData(again.data(), again.size(), parsed_header, parsed, nullptr),
            need);
        CHECK(SameBytes(again.data(), frame.data(), need));
    }

    // 长度 0 但整帧不够 44 字节：拒绝（不能把空内容当合法 DATA）。
    Bytes tiny(40, 0x00);
    std::memcpy(tiny.data(), "RTPS", 4);
    tiny[4] = 2;
    tiny[20] = keel::rtps::kSubmessageIdData;
    tiny[21] = 0x01;
    Header parsed_header;
    DataSubmessage parsed;
    CHECK(!keel::rtps::ParseData(tiny.data(), tiny.size(), &parsed_header, &parsed, nullptr));
}

// ------------------------------------------------------------------ 11. EntityId

void TestEntityId() {
    std::printf("[case] EntityId：4 个不透明字节，端序无关\n");
    CHECK_EQ(keel::rtps::kEntityIdUnknown, 0u);
    CHECK_EQ(keel::rtps::MakeEntityId(0x00, 0x00, 0x00, 0x00), keel::rtps::kEntityIdUnknown);
    CHECK_EQ(keel::rtps::MakeEntityId(0x00, 0x00, 0x01, 0x02), 0x00000102u);
    const auto bytes = keel::rtps::EntityIdBytes(0x00000102u);
    CHECK_EQ(bytes[0], 0x00);
    CHECK_EQ(bytes[1], 0x00);
    CHECK_EQ(bytes[2], 0x01);
    CHECK_EQ(bytes[3], 0x02);

    const std::array<uint8_t, 4> payload = {{0x00, 0x01, 0x00, 0x00}};
    for (Endianness endian : {Endianness::kLittle, Endianness::kBig}) {
        DataSubmessage data;
        data.reader_id = keel::rtps::MakeEntityId(0x00, 0x00, 0x00, 0xC7);
        data.writer_id = keel::rtps::MakeEntityId(0x00, 0x00, 0x01, 0xC2);
        data.payload = payload.data();
        data.payload_len = payload.size();
        data.endian = endian;
        uint8_t frame[64];
        CHECK_EQ(keel::rtps::SerializeData(frame, sizeof(frame), MakeHeader(), data, nullptr), 48u);
        // 28..31 = readerId，32..35 = writerId；两种端序下字节完全相同。
        CHECK_EQ(frame[28], 0x00);
        CHECK_EQ(frame[29], 0x00);
        CHECK_EQ(frame[30], 0x00);
        CHECK_EQ(frame[31], 0xC7);
        CHECK_EQ(frame[32], 0x00);
        CHECK_EQ(frame[33], 0x00);
        CHECK_EQ(frame[34], 0x01);
        CHECK_EQ(frame[35], 0xC2);

        Header header;
        DataSubmessage parsed;
        CHECK(keel::rtps::ParseData(frame, 48, &header, &parsed, nullptr));
        CHECK_EQ(parsed.reader_id, data.reader_id);
        CHECK_EQ(parsed.writer_id, data.writer_id);
    }
}

// ------------------------------------------------------------------ 12. 与 CdrBridge 串联

/// sizeof=12；CDR = 4 + 4 + 1 = 9（不是 4 的倍数，正好逼出 RTPS 的补齐路径）。
struct ChainFrame {
    uint32_t id;
    float value;
    uint8_t flag;
    uint8_t tail_padding[3];
};
static_assert(sizeof(ChainFrame) == 12, "ChainFrame 的 sizeof 变了");

constexpr keel::idl::FieldDesc kChainFields[] = {
    KEEL_FIELD(ChainFrame, id),
    KEEL_FIELD(ChainFrame, value),
    KEEL_FIELD(ChainFrame, flag),
    KEEL_FIELD(ChainFrame, tail_padding),
};
constexpr keel::idl::TypeDesc kChainDesc =
    keel::idl::MakeTypeDesc<ChainFrame>("ChainFrame", kChainFields, 4);

keel::ChannelOptions MakeOptions(const std::string& name) {
    keel::ChannelOptions options;
    options.name = name;
    options.payload_bytes = sizeof(ChainFrame);
    options.depth = 8;
    options.max_subscribers = 4;
    return options;
}

void TestCdrBridgeChain() {
    std::printf("[case] 串联：通道 -> CDR -> RTPS -> 解析 -> CDR -> 通道（LE + BE）\n");
    const std::string src_name = UniqueName("src");
    const std::string dst_name = UniqueName("dst");
    auto src_pub = keel::Publisher::Create(MakeOptions(src_name));
    auto src_sub = keel::Subscriber::Open(MakeOptions(src_name));
    auto dst_pub = keel::Publisher::Create(MakeOptions(dst_name));
    auto dst_sub = keel::Subscriber::Open(MakeOptions(dst_name));
    CHECK(src_pub.has_value());
    CHECK(src_sub.has_value());
    CHECK(dst_pub.has_value());
    CHECK(dst_sub.has_value());
    if (!src_pub || !src_sub || !dst_pub || !dst_sub) {
        return;
    }

    std::string create_error;
    keel::CdrBridge::Config cfg;
    cfg.type = &kChainDesc;
    cfg.max_payload_bytes = 64;
    cfg.endian = keel::cdr::Endianness::kLittle;
    cfg.version = keel::cdr::Version::kXcdr1;

    ChainFrame in;
    in.id = 0xDEADBEEFu;
    in.value = 123.5f;
    in.flag = 0x5A;
    in.tail_padding[0] = in.tail_padding[1] = in.tail_padding[2] = 0;

    const Header header = MakeHeader();
    for (Endianness submessage_endian : {Endianness::kLittle, Endianness::kBig}) {
        const keel::cdr::Encoding encoding =
            submessage_endian == Endianness::kLittle ? keel::cdr::kCdrLE : keel::cdr::kCdrBE;
        keel::CdrBridge::Config loop_cfg = cfg;
        loop_cfg.endian = encoding.endianness;
        auto loop_bridge = keel::CdrBridge::Create(loop_cfg, &create_error);
        CHECK(loop_bridge.has_value());
        if (!loop_bridge) {
            std::printf("  bridge create failed: %s\n", create_error.c_str());
            return;
        }
        CHECK_EQ(loop_bridge->wire_bytes(), 9u);

        CHECK(src_pub->Publish(&in, sizeof(in)));
        std::array<std::byte, 64> cdr{};
        const size_t cdr_len = loop_bridge->PumpOutbound(*src_sub, cdr.data(), cdr.size());
        CHECK_EQ(cdr_len, 9u);

        // 独立参考：cdr::EncodeEncapsulated 同时给出封装头 + 载荷，用来证明
        // rtps::SerializeEncapsulatedPayload 的输出不是自证的。
        std::byte reference[64] = {};
        const size_t reference_len =
            keel::cdr::EncodeEncapsulated(kChainDesc, &in, reference, sizeof(reference), encoding);
        CHECK_EQ(reference_len, 13u);

        const Encapsulation enc = submessage_endian == Endianness::kLittle
                                      ? Enc(Encapsulation::kCdrLe)
                                      : Enc(Encapsulation::kCdrBe);
        uint8_t payload[64] = {};
        const size_t payload_len = keel::rtps::SerializeEncapsulatedPayload(
            payload, sizeof(payload), enc, cdr.data(), cdr_len);
        CHECK_EQ(payload_len, 13u);
        CHECK_BYTES(payload, reference, reference_len);

        DataSubmessage data;
        data.reader_id = keel::rtps::kEntityIdUnknown;
        data.writer_id = keel::rtps::MakeEntityId(0x00, 0x00, 0x01, 0xC2);
        data.sequence_number = 42;
        data.payload = payload;
        data.payload_len = payload_len;
        data.endian = submessage_endian;

        const char* wire_error = nullptr;
        uint8_t frame[128];
        const size_t frame_len =
            keel::rtps::SerializeData(frame, sizeof(frame), header, data, &wire_error);
        CHECK_EQ(frame_len, 20u + 4u + 20u + 16u);  // 13 -> 补 3 字节到 16
        CHECK(wire_error == nullptr);

        Header parsed_header;
        DataSubmessage parsed;
        CHECK(keel::rtps::ParseData(frame, frame_len, &parsed_header, &parsed, &wire_error));
        CHECK(wire_error == nullptr);
        CHECK(parsed_header == header);
        CHECK_EQ(parsed.sequence_number, 42u);
        CHECK(parsed.endian == submessage_endian);
        CHECK_EQ(parsed.payload_len, 16u);  // 13 + 3 字节补齐

        Encapsulation parsed_enc;
        const void* body = nullptr;
        size_t body_len = 0;
        CHECK(keel::rtps::ParseEncapsulatedPayload(parsed.payload, parsed.payload_len, &parsed_enc,
                                                   &body, &body_len));
        CHECK(parsed_enc == enc);
        CHECK_EQ(body_len, 12u);  // 9 字节 CDR + 3 字节 0 补齐
        CHECK(loop_bridge->PumpInbound(*dst_pub, static_cast<const std::byte*>(body), body_len));

        ChainFrame out;
        std::memset(&out, 0, sizeof(out));
        CHECK(dst_sub->ReadNext(&out, sizeof(out)) == keel::dp::ReadStatus::kOk);
        CHECK_EQ(out.id, in.id);
        CHECK_EQ(out.flag, in.flag);
        CHECK(std::memcmp(&out, &in, sizeof(in)) == 0);
        CHECK_EQ(loop_bridge->stats().inbound_frames, 1u);
        CHECK_EQ(loop_bridge->stats().decode_errors, 0u);
    }
}

// ------------------------------------------------------------------ 13. 吞吐

void TestOverhead() {
    std::printf("[case] 1 KB 载荷的封装 / 解封成本（只打印，门槛很低）\n");
    constexpr size_t kPayload = 1020;  // 4 的倍数
    std::vector<uint8_t> payload(kPayload, 0x5A);
    payload[0] = 0x00;
    payload[1] = 0x01;
    payload[2] = 0x00;
    payload[3] = 0x00;

    const Header header = MakeHeader();
    DataSubmessage data;
    data.writer_id = keel::rtps::MakeEntityId(0x00, 0x00, 0x01, 0x02);
    data.sequence_number = 1;
    data.payload = payload.data();
    data.payload_len = payload.size();

    std::vector<uint8_t> frame(keel::rtps::DataFrameSize(data), 0x00);
    CHECK_EQ(frame.size(), 20u + 4u + 20u + kPayload);
    CHECK_EQ(keel::rtps::SerializeData(frame.data(), frame.size(), header, data, nullptr),
             frame.size());

    constexpr size_t kIterations = 200000;
    size_t sink = 0;
    const auto start = std::chrono::steady_clock::now();
    for (size_t i = 0; i < kIterations; ++i) {
        Header parsed_header;
        DataSubmessage parsed;
        sink += keel::rtps::SerializeData(frame.data(), frame.size(), header, data, nullptr);
        if (keel::rtps::ParseData(frame.data(), frame.size(), &parsed_header, &parsed, nullptr)) {
            sink += parsed.payload_len;
        }
    }
    const auto stop = std::chrono::steady_clock::now();
    g_sink = sink;

    const double seconds = std::chrono::duration<double>(stop - start).count();
    const double frames_per_second = static_cast<double>(kIterations) / seconds;
    const double mb_per_second = frames_per_second * static_cast<double>(frame.size()) / 1.0e6;
    std::printf(
        "  payload=%zu frame=%zu  %.1f ns/frame  %.1f Mframe/s  %.1f MB/s (serialize+parse)\n",
        kPayload, frame.size(), seconds * 1.0e9 / static_cast<double>(kIterations),
        frames_per_second / 1.0e6, mb_per_second);
    CHECK_EQ(sink, kIterations * (frame.size() + kPayload));
    CHECK(mb_per_second > 50.0);
}

// ------------------------------------------------------------------ 14. SPDP 常量

void TestSpdpConstants() {
    std::printf("[case] SPDP 常量：端口 / 内置端点 / PID / Duration\n");
    using namespace keel::rtps;

    // §9.6.1.3：PB + DG * domainId + d0 / d1 + PG * participantId / d2 / d3。
    CHECK_EQ(kPortBase, 7400);
    CHECK_EQ(kDomainIdGain, 250);
    CHECK_EQ(kParticipantIdGain, 2);
    CHECK_EQ(SpdpMulticastPort(0), 7400);
    CHECK_EQ(SpdpMulticastPort(1), 7650);
    CHECK_EQ(SpdpMulticastPort(42), 17900);
    CHECK_EQ(SpdpUnicastPort(0, 0), 7410);
    CHECK_EQ(SpdpUnicastPort(0, 1), 7412);
    CHECK_EQ(SpdpUnicastPort(42, 3), 17916);
    CHECK_EQ(UserMulticastPort(0), 7401);
    CHECK_EQ(UserUnicastPort(0, 0), 7411);
    CHECK_EQ(UserUnicastPort(42, 3), 17917);

    // 内置端点的 entityId：4 个不透明字节（§9.3.2 表 9.4 / §8.5.3.3）。
    const auto participant = EntityIdBytes(kEntityIdParticipant);
    CHECK_EQ(participant[0], 0x00);
    CHECK_EQ(participant[1], 0x00);
    CHECK_EQ(participant[2], 0x01);
    CHECK_EQ(participant[3], 0xC1);
    const auto spdp_writer = EntityIdBytes(kEntityIdSpdpWriter);
    CHECK_EQ(spdp_writer[0], 0x00);
    CHECK_EQ(spdp_writer[1], 0x01);
    CHECK_EQ(spdp_writer[2], 0x00);
    CHECK_EQ(spdp_writer[3], 0xC2);
    const auto spdp_reader = EntityIdBytes(kEntityIdSpdpReader);
    CHECK_EQ(spdp_reader[3], 0xC7);
    const auto sedp_pub = EntityIdBytes(kEntityIdSedpPublicationsWriter);
    CHECK_EQ(sedp_pub[2], 0x03);
    CHECK_EQ(sedp_pub[3], 0xC2);
    const auto sedp_sub = EntityIdBytes(kEntityIdSedpSubscriptionsReader);
    CHECK_EQ(sedp_sub[2], 0x04);
    CHECK_EQ(sedp_sub[3], 0xC7);
    const auto message_writer = EntityIdBytes(kEntityIdParticipantMessageWriter);
    CHECK_EQ(message_writer[1], 0x02);
    CHECK_EQ(message_writer[3], 0xC2);

    // BuiltinEndpointSet_t 的位（§9.3.2 表 9.4）
    CHECK_EQ(kDiscBuiltinEndpointParticipantAnnouncer, 0x00000001u);
    CHECK_EQ(kDiscBuiltinEndpointParticipantDetector, 0x00000002u);
    CHECK_EQ(kDiscBuiltinEndpointPublicationsAnnouncer, 0x00000004u);
    CHECK_EQ(kDiscBuiltinEndpointPublicationsDetector, 0x00000008u);
    CHECK_EQ(kDiscBuiltinEndpointSubscriptionsAnnouncer, 0x00000010u);
    CHECK_EQ(kDiscBuiltinEndpointSubscriptionsDetector, 0x00000020u);
    CHECK_EQ(kBuiltinEndpointParticipantMessageWriter, 0x00000400u);
    CHECK_EQ(kBuiltinEndpointParticipantMessageReader, 0x00000800u);
    CHECK_EQ(kBuiltinEndpointSetSpdp, 0x00000003u);
    CHECK_EQ(kBuiltinEndpointSetDiscovery, 0x0000003Fu);
    CHECK_EQ(kDiscBuiltinEndpointParticipantAnnouncer | kDiscBuiltinEndpointParticipantDetector,
             kBuiltinEndpointSetSpdp);
    // SPDP 的 writer/reader 恰好是 bit 0/1 对应的两个端点。
    CHECK_EQ(kBuiltinEndpointSetDiscovery & ~kBuiltinEndpointSetSpdp,
             kDiscBuiltinEndpointPublicationsAnnouncer | kDiscBuiltinEndpointPublicationsDetector |
                 kDiscBuiltinEndpointSubscriptionsAnnouncer |
                 kDiscBuiltinEndpointSubscriptionsDetector);

    // PID（§9.6.2.2 表 9.19、§9.4.2.11 表 9.6）
    CHECK_EQ(kPidPad, 0x0000);
    CHECK_EQ(kPidSentinel, 0x0001);
    CHECK_EQ(kPidParticipantLeaseDuration, 0x0002);
    CHECK_EQ(kPidDomainId, 0x000F);
    CHECK_EQ(kPidProtocolVersion, 0x0015);
    CHECK_EQ(kPidVendorId, 0x0016);
    CHECK_EQ(kPidDefaultUnicastLocator, 0x0031);
    CHECK_EQ(kPidMetatrafficUnicastLocator, 0x0032);
    CHECK_EQ(kPidMetatrafficMulticastLocator, 0x0033);
    CHECK_EQ(kPidExpectsInlineQos, 0x0043);
    CHECK_EQ(kPidParticipantGuid, 0x0050);
    CHECK_EQ(kPidBuiltinEndpointSet, 0x0058);
    CHECK_EQ(kPidVendorSpecificFlag, 0x8000);
    CHECK_EQ(kPidMustUnderstandFlag, 0x4000);

    // Duration_t（§9.3.2）：fraction 的单位是 2^-32 秒。
    CHECK_EQ(sizeof(Duration), 8u);
    CHECK_EQ(kDurationInfinite.seconds, 0x7FFFFFFF);
    CHECK_EQ(kDurationInfinite.fraction, 0xFFFFFFFFu);
    CHECK(keel::rtps::IsInfiniteDuration(kDurationInfinite));
    CHECK(!keel::rtps::IsInfiniteDuration(kDefaultLeaseDuration));
    CHECK_EQ(kDefaultLeaseDuration.seconds, 100u);
    CHECK_EQ(kDefaultLeaseDuration.fraction, 0u);
    CHECK_EQ(keel::rtps::DurationToNanoseconds({0, 0}), 0u);
    CHECK_EQ(keel::rtps::DurationToNanoseconds({1, 0}), 1000000000u);
    CHECK_EQ(keel::rtps::DurationToNanoseconds({2, 0}), 2000000000u);
    CHECK_EQ(keel::rtps::DurationToNanoseconds({0, 0x80000000u}), 500000000u);
    CHECK_EQ(keel::rtps::DurationToNanoseconds({0, 0xFFFFFFFFu}), 999999999u);
    CHECK(keel::rtps::DurationToNanoseconds(kDurationInfinite) ==
          std::numeric_limits<uint64_t>::max());
    const Duration tenth = keel::rtps::DurationFromNanoseconds(100000000);
    CHECK_EQ(tenth.seconds, 0);
    CHECK_EQ(tenth.fraction, 0x1999999Au);  // 0.1 s = 0.1 * 2^32 = 429496729.6
    const Duration half = keel::rtps::DurationFromNanoseconds(500000000);
    CHECK_EQ(half.seconds, 0);
    CHECK_EQ(half.fraction, 0x80000000u);
    CHECK(keel::rtps::DurationFromNanoseconds(UINT64_MAX) == kDurationInfinite);

    // Locator_t（§9.3.2）：24 字节，UDPv4 的地址在后 4 字节。
    CHECK_EQ(kLocatorSize, 24u);
    CHECK_EQ(sizeof(Locator), 24u);
    const Locator locator = keel::rtps::MakeUdpV4Locator(7400, 192, 168, 0, 1);
    CHECK_EQ(locator.kind, 1);
    CHECK_EQ(locator.port, 7400u);
    for (size_t i = 0; i < 12; ++i) {
        CHECK_EQ(locator.address[i], 0x00);
    }
    CHECK_EQ(locator.address[12], 192);
    CHECK_EQ(locator.address[13], 168);
    CHECK_EQ(locator.address[14], 0);
    CHECK_EQ(locator.address[15], 1);
}

// ------------------------------------------------------------------ 15. 单个参数

void TestSpdpParameterBytes() {
    std::printf("[case] ParameterList 单参数：PID/length 端序、填充、sentinel\n");
    using namespace keel::rtps;

    uint8_t buf[32];
    const uint8_t two[2] = {0x02, 0x03};

    // LE：PID 15 00、length 04 00（value 2 字节 + 2 字节 CDR 填充）。
    std::memset(buf, 0xAA, sizeof(buf));
    CHECK_EQ(SerializeParameter(buf, sizeof(buf), kPidProtocolVersion, two, 2, Endianness::kLittle),
             8u);
    // clang-format off
    const uint8_t expect_le[8] = {0x15, 0x00, 0x04, 0x00, 0x02, 0x03, 0x00, 0x00};
    // clang-format on
    CHECK_BYTES(buf, expect_le, sizeof(expect_le));
    for (size_t i = 8; i < sizeof(buf); ++i) {
        CHECK_EQ(buf[i], 0xAA);  // 只写该写的那 8 字节
    }

    // BE：PID 00 15、length 00 04。PID/length 跟随封装头声明的 CDR 端序。
    CHECK_EQ(SerializeParameter(buf, sizeof(buf), kPidProtocolVersion, two, 2, Endianness::kBig),
             8u);
    // clang-format off
    const uint8_t expect_be[8] = {0x00, 0x15, 0x00, 0x04, 0x02, 0x03, 0x00, 0x00};
    // clang-format on
    CHECK_BYTES(buf, expect_be, sizeof(expect_be));

    // 4 字节 value：本来就是 4 的倍数，没有额外填充。
    const uint8_t four[4] = {0x01, 0x02, 0x03, 0x04};
    CHECK_EQ(
        SerializeParameter(buf, sizeof(buf), kPidBuiltinEndpointSet, four, 4, Endianness::kLittle),
        8u);
    // clang-format off
    const uint8_t expect_four[8] = {0x58, 0x00, 0x04, 0x00, 0x01, 0x02, 0x03, 0x04};
    // clang-format on
    CHECK_BYTES(buf, expect_four, sizeof(expect_four));

    // 1 字节 value（boolean）：length 是 4，后面 3 个 0 是 CDR 填充。
    const uint8_t one[1] = {0x01};
    CHECK_EQ(
        SerializeParameter(buf, sizeof(buf), kPidExpectsInlineQos, one, 1, Endianness::kLittle),
        8u);
    // clang-format off
    const uint8_t expect_one[8] = {0x43, 0x00, 0x04, 0x00, 0x01, 0x00, 0x00, 0x00};
    // clang-format on
    CHECK_BYTES(buf, expect_one, sizeof(expect_one));

    // 空 value：只有 4 字节头（PID_SENTINEL 就长这样）。
    CHECK_EQ(SerializeParameter(buf, sizeof(buf), kPidSentinel, nullptr, 0, Endianness::kLittle),
             4u);
    // clang-format off
    const uint8_t expect_sentinel[4] = {0x01, 0x00, 0x00, 0x00};
    // clang-format on
    CHECK_BYTES(buf, expect_sentinel, sizeof(expect_sentinel));

    // 尺寸表：4 + 4 字节对齐后的 value 长度。
    CHECK_EQ(ParameterSize(0), 4u);
    CHECK_EQ(ParameterSize(1), 8u);
    CHECK_EQ(ParameterSize(2), 8u);
    CHECK_EQ(ParameterSize(4), 8u);
    CHECK_EQ(ParameterSize(5), 12u);
    CHECK_EQ(ParameterSize(0xFFFC), 0x10000u);
    CHECK_EQ(ParameterSize(0xFFFD), 0u);  // length 字段装不下 0x10000

    // 失败路径：cap 不足时一个字节都不写。
    for (size_t cap = 0; cap < 8; ++cap) {
        std::memset(buf, 0xAA, sizeof(buf));
        CHECK_EQ(SerializeParameter(buf, cap, kPidProtocolVersion, two, 2, Endianness::kLittle), 0);
        for (size_t i = 0; i < sizeof(buf); ++i) {
            CHECK_EQ(buf[i], 0xAA);
        }
    }
    CHECK_EQ(
        SerializeParameter(buf, sizeof(buf), kPidProtocolVersion, nullptr, 2, Endianness::kLittle),
        0);
    CHECK_EQ(
        SerializeParameter(nullptr, sizeof(buf), kPidProtocolVersion, two, 2, Endianness::kLittle),
        0);
    CHECK_EQ(
        SerializeParameter(buf, sizeof(buf), kPidProtocolVersion, two, 0xFFFD, Endianness::kLittle),
        0);

    // ParseParameter：读回 PID / length / value / next。
    // clang-format off
    const uint8_t list[12] = {0x15, 0x00, 0x04, 0x00, 0x02, 0x03, 0x00, 0x00,
                              0x01, 0x00, 0x00, 0x00};
    // clang-format on
    ParameterView view;
    CHECK(ParseParameter(list, sizeof(list), 0, Endianness::kLittle, &view));
    CHECK_EQ(view.pid, 0x0015);
    CHECK_EQ(view.length, 4);
    CHECK_EQ(view.next, 8u);
    CHECK_EQ(view.value[0], 0x02);
    CHECK_EQ(view.value[1], 0x03);
    CHECK(ParseParameter(list, sizeof(list), 8, Endianness::kLittle, &view));
    CHECK_EQ(view.pid, 0x0001);
    CHECK_EQ(view.next, 12u);
    // 截断：offset 处不足 4 字节、或 length 指到列表外。
    CHECK(!ParseParameter(list, 3, 0, Endianness::kLittle, &view));
    CHECK(!ParseParameter(list, 11, 8, Endianness::kLittle, &view));
    // clang-format off
    const uint8_t overrun[8] = {0x15, 0x00, 0x08, 0x00, 0x02, 0x03, 0x00, 0x00};
    // clang-format on
    CHECK(!ParseParameter(overrun, sizeof(overrun), 0, Endianness::kLittle, &view));
    CHECK(!ParseParameter(nullptr, 12, 0, Endianness::kLittle, &view));
    CHECK(!ParseParameter(list, sizeof(list), 0, Endianness::kLittle, nullptr));
}

// ------------------------------------------------------------------ 16. SPDP 黄金字节

ParticipantProxyData SpdpMinimalProxy() {
    ParticipantProxyData proxy;
    for (size_t i = 0; i < proxy.guid_prefix.size(); ++i) {
        proxy.guid_prefix[i] = static_cast<uint8_t>(0x01 + i);
    }
    return proxy;  // domain 0、lease {100,0}、endpoints 0x03、vendor 01 F0
}

ParticipantProxyData SpdpFullProxy() {
    ParticipantProxyData proxy = SpdpMinimalProxy();
    proxy.domain_id = 42;
    proxy.lease_duration = Duration{300, 0x1999999Au};
    proxy.available_builtin_endpoints = keel::rtps::kBuiltinEndpointSetDiscovery;
    proxy.metatraffic_unicast_locator =
        keel::rtps::MakeUdpV4Locator(keel::rtps::SpdpUnicastPort(42, 3), 192, 168, 1, 10);
    proxy.default_unicast_locator =
        keel::rtps::MakeUdpV4Locator(keel::rtps::UserUnicastPort(42, 3), 192, 168, 1, 10);
    return proxy;
}

/// 最小 ParticipantProxy 的 ParameterList + PL_CDR_LE 封装头（72 字节）。
const uint8_t kSpdpMinimalPayloadLe[72] = {
    // 封装头：scheme = PL_CDR_LE {0x00,0x03}（§10.3 表 10.1），options = 0
    0x00,
    0x03,
    0x00,
    0x00,
    // PID_PROTOCOL_VERSION(0x0015) len 4
    0x15,
    0x00,
    0x04,
    0x00,
    0x02,
    0x03,
    0x00,
    0x00,
    // PID_VENDORID(0x0016) len 4
    0x16,
    0x00,
    0x04,
    0x00,
    0x01,
    0xF0,
    0x00,
    0x00,
    // PID_PARTICIPANT_GUID(0x0050) len 16：prefix 01..0C + ENTITYID_PARTICIPANT
    0x50,
    0x00,
    0x10,
    0x00,
    0x01,
    0x02,
    0x03,
    0x04,
    0x05,
    0x06,
    0x07,
    0x08,
    0x09,
    0x0A,
    0x0B,
    0x0C,
    0x00,
    0x00,
    0x01,
    0xC1,
    // PID_PARTICIPANT_LEASE_DURATION(0x0002) len 8：{100, 0}
    0x02,
    0x00,
    0x08,
    0x00,
    0x64,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    // PID_BUILTIN_ENDPOINT_SET(0x0058) len 4：0x03（只有 SPDP）
    0x58,
    0x00,
    0x04,
    0x00,
    0x03,
    0x00,
    0x00,
    0x00,
    // PID_DOMAIN_ID(0x000f) len 4：0
    0x0F,
    0x00,
    0x04,
    0x00,
    0x00,
    0x00,
    0x00,
    0x00,
    // PID_SENTINEL：{0x0001, 0x0000}
    0x01,
    0x00,
    0x00,
    0x00,
};

/// 同上，但封装头是 PL_CDR_BE {0x00,0x02}：PID / length / 数值全部大端。
const uint8_t kSpdpMinimalPayloadBe[72] = {
    0x00, 0x02, 0x00, 0x00, 0x00, 0x15, 0x00, 0x04, 0x02, 0x03, 0x00, 0x00, 0x00, 0x16, 0x00,
    0x04, 0x01, 0xF0, 0x00, 0x00, 0x00, 0x50, 0x00, 0x10, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
    0x07, 0x08, 0x09, 0x0A, 0x0B, 0x0C, 0x00, 0x00, 0x01, 0xC1, 0x00, 0x02, 0x00, 0x08, 0x00,
    0x00, 0x00, 0x64, 0x00, 0x00, 0x00, 0x00, 0x00, 0x58, 0x00, 0x04, 0x00, 0x00, 0x00, 0x03,
    0x00, 0x0F, 0x00, 0x04, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00,
};

void TestSpdpParameterListGolden() {
    std::printf("[case] ParticipantProxy 黄金字节：最小集（LE + BE）\n");
    using namespace keel::rtps;
    const ParticipantProxyData proxy = SpdpMinimalProxy();

    CHECK_EQ(SpdpParameterListSize(proxy), 68u);  // 72 - 4 字节封装头
    CHECK_EQ(SpdpPayloadSize(proxy), 72u);
    CHECK_EQ(SpdpFrameSize(proxy), 20u + 4u + 20u + 72u);

    uint8_t payload[128];
    std::memset(payload, 0xAA, sizeof(payload));
    CHECK_EQ(SerializeSpdpPayload(payload, sizeof(payload), proxy, Endianness::kLittle, nullptr),
             72u);
    CHECK_BYTES(payload, kSpdpMinimalPayloadLe, sizeof(kSpdpMinimalPayloadLe));
    for (size_t i = 72; i < sizeof(payload); ++i) {
        CHECK_EQ(payload[i], 0xAA);
    }
    Dump("spdp payload(LE)", payload, 72);

    CHECK_EQ(SerializeSpdpPayload(payload, sizeof(payload), proxy, Endianness::kBig, nullptr), 72u);
    CHECK_BYTES(payload, kSpdpMinimalPayloadBe, sizeof(kSpdpMinimalPayloadBe));
    Dump("spdp payload(BE)", payload, 72);

    // 两种端序都能解析回同一组字段。
    ParticipantProxyData parsed;
    CHECK(ParseSpdpPayload(kSpdpMinimalPayloadLe, sizeof(kSpdpMinimalPayloadLe), &parsed, nullptr));
    CHECK(parsed == proxy);
    CHECK(ParseSpdpPayload(kSpdpMinimalPayloadBe, sizeof(kSpdpMinimalPayloadBe), &parsed, nullptr));
    CHECK(parsed == proxy);
}

void TestSpdpFrameGolden() {
    std::printf("[case] SPDP 整帧黄金字节：Header + DATA + PL_CDR_LE 载荷\n");
    using namespace keel::rtps;
    const ParticipantProxyData proxy = SpdpFullProxy();
    const Header header = MakeHeader();

    // 完整载荷 128 字节：最小集 72 + 两个 locator（各 28）。
    // clang-format off
    const uint8_t expected_payload[128] = {
        0x00, 0x03, 0x00, 0x00,
        0x15, 0x00, 0x04, 0x00, 0x02, 0x03, 0x00, 0x00,
        0x16, 0x00, 0x04, 0x00, 0x01, 0xF0, 0x00, 0x00,
        0x50, 0x00, 0x10, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
        0x09, 0x0A, 0x0B, 0x0C, 0x00, 0x00, 0x01, 0xC1,
        // PID_METATRAFFIC_UNICAST_LOCATOR(0x0032) len 24：port 0x45FC = 17916
        0x32, 0x00, 0x18, 0x00, 0x01, 0x00, 0x00, 0x00, 0xFC, 0x45, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0xA8, 0x01, 0x0A,
        // PID_DEFAULT_UNICAST_LOCATOR(0x0031) len 24：port 0x45FD = 17917
        0x31, 0x00, 0x18, 0x00, 0x01, 0x00, 0x00, 0x00, 0xFD, 0x45, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xC0, 0xA8, 0x01, 0x0A,
        // PID_PARTICIPANT_LEASE_DURATION(0x0002) len 8：{300, 0x1999999A}
        0x02, 0x00, 0x08, 0x00, 0x2C, 0x01, 0x00, 0x00, 0x9A, 0x99, 0x99, 0x19,
        // PID_BUILTIN_ENDPOINT_SET(0x0058) len 4：0x3F（SPDP + SEDP）
        0x58, 0x00, 0x04, 0x00, 0x3F, 0x00, 0x00, 0x00,
        // PID_DOMAIN_ID(0x000f) len 4：42
        0x0F, 0x00, 0x04, 0x00, 0x2A, 0x00, 0x00, 0x00,
        0x01, 0x00, 0x00, 0x00,
    };
    // Header(20) | 子消息头(4) | 固定字段(20)
    const uint8_t expected_prefix[44] = {
        'R',  'T',  'P',  'S',  0x02, 0x03, 0x01, 0xF0,  // magic + 2.3 + vendor
        0xA0, 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xAB,
        0x15, 0x05, 0x94, 0x00,  // DATA, flags = E|D, octetsToNextHeader = 148
        0x00, 0x00,              // extraFlags
        0x10, 0x00,              // octetsToInlineQos = 16
        0x00, 0x00, 0x00, 0x00,  // readerId = ENTITYID_UNKNOWN
        0x00, 0x01, 0x00, 0xC2,  // writerId = ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER
        0x07, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // writerSN = 7
    };
    // clang-format on

    CHECK_EQ(SpdpPayloadSize(proxy), 128u);
    CHECK_EQ(SpdpFrameSize(proxy), sizeof(expected_prefix) + sizeof(expected_payload));

    uint8_t frame[256];
    std::memset(frame, 0xAA, sizeof(frame));
    const size_t n = keel::rtps::SerializeSpdp(frame, sizeof(frame), header, proxy, 7, nullptr);
    CHECK_EQ(n, 172u);
    CHECK_BYTES(frame, expected_prefix, sizeof(expected_prefix));
    CHECK_BYTES(frame + sizeof(expected_prefix), expected_payload, sizeof(expected_payload));
    Dump("spdp frame", frame, n);

    // ParseData 看这一帧：D=1、载荷长度 = 128。
    Header parsed_header;
    DataSubmessage parsed_data;
    CHECK(keel::rtps::ParseData(frame, n, &parsed_header, &parsed_data, nullptr));
    CHECK(parsed_header == header);
    CHECK_EQ(parsed_data.writer_id, keel::rtps::kEntityIdSpdpWriter);
    CHECK_EQ(parsed_data.reader_id, keel::rtps::kEntityIdUnknown);
    CHECK_EQ(parsed_data.sequence_number, 7u);
    CHECK_EQ(parsed_data.payload_len, 128u);
    CHECK_BYTES(parsed_data.payload, expected_payload, sizeof(expected_payload));

    // ParseSpdp 再走一遍：字段全等。
    ParticipantProxyData parsed_proxy;
    uint64_t sequence_number = 0;
    const char* error = "stale";
    CHECK(keel::rtps::ParseSpdp(frame, n, &parsed_header, &parsed_proxy, &sequence_number, &error));
    CHECK(error == nullptr);
    CHECK_EQ(sequence_number, 7u);
    CHECK(parsed_proxy == proxy);
}

// ------------------------------------------------------------------ 17. round-trip

void TestSpdpRoundTrip() {
    std::printf("[case] SPDP round-trip：payload（LE/BE）+ 整帧 + 再写逐字节相同\n");
    using namespace keel::rtps;
    const ParticipantProxyData proxies[] = {SpdpMinimalProxy(), SpdpFullProxy()};

    for (const ParticipantProxyData& proxy : proxies) {
        for (Endianness endian : {Endianness::kLittle, Endianness::kBig}) {
            Bytes payload(SpdpPayloadSize(proxy));
            const size_t written =
                SerializeSpdpPayload(payload.data(), payload.size(), proxy, endian, nullptr);
            CHECK_EQ(written, payload.size());

            ParticipantProxyData parsed;
            const char* error = "stale";
            CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, &error));
            CHECK(error == nullptr);
            CHECK(parsed == proxy);

            Bytes again(payload.size());
            CHECK_EQ(SerializeSpdpPayload(again.data(), again.size(), parsed, endian, nullptr),
                     payload.size());
            CHECK(SameBytes(again.data(), payload.data(), payload.size()));
        }

        // 整帧：协议固定用 PL_CDR_LE + E=1。
        Bytes frame(SpdpFrameSize(proxy));
        const Header header = MakeHeader();
        CHECK_EQ(SerializeSpdp(frame.data(), frame.size(), header, proxy, 3, nullptr),
                 frame.size());

        Header parsed_header;
        ParticipantProxyData parsed_proxy;
        uint64_t sequence_number = 0;
        CHECK(ParseSpdp(frame.data(), frame.size(), &parsed_header, &parsed_proxy, &sequence_number,
                        nullptr));
        CHECK(parsed_header == header);
        CHECK(parsed_proxy == proxy);
        CHECK_EQ(sequence_number, 3u);

        Bytes again(frame.size());
        CHECK_EQ(SerializeSpdp(again.data(), again.size(), parsed_header, parsed_proxy,
                               sequence_number, nullptr),
                 frame.size());
        CHECK(SameBytes(again.data(), frame.data(), frame.size()));
    }

    // expectsInlineQos = true 时要多一个参数，并且能原样回来。
    ParticipantProxyData with_qos = SpdpMinimalProxy();
    with_qos.expects_inline_qos = true;
    Bytes payload(SpdpPayloadSize(with_qos));
    CHECK_EQ(SpdpPayloadSize(with_qos), 72u + 8u);
    CHECK_EQ(SerializeSpdpPayload(payload.data(), payload.size(), with_qos, Endianness::kLittle,
                                  nullptr),
             payload.size());
    ParticipantProxyData parsed;
    CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
    CHECK(parsed == with_qos);
    CHECK(parsed.expects_inline_qos);
}

// ------------------------------------------------------------------ 18. 缺 sentinel

void SpdpAppendU16(Bytes* out, uint16_t value) {
    out->push_back(static_cast<uint8_t>(value & 0xFFu));
    out->push_back(static_cast<uint8_t>((value >> 8) & 0xFFu));
}

/// 按 (PID, value) 手工拼一个 LE 的 ParameterList；value 补齐到 4 字节，length
/// 写补齐后的值（§9.4.2.11）。
Bytes SpdpMakeList(const std::vector<std::pair<uint16_t, Bytes>>& params, bool sentinel) {
    Bytes list;
    for (const auto& param : params) {
        const size_t padded = (param.second.size() + 3u) & ~static_cast<size_t>(3u);
        SpdpAppendU16(&list, param.first);
        SpdpAppendU16(&list, static_cast<uint16_t>(padded));
        list.insert(list.end(), param.second.begin(), param.second.end());
        while ((list.size() % 4) != 0) {
            list.push_back(0x00);
        }
    }
    if (sentinel) {
        SpdpAppendU16(&list, keel::rtps::kPidSentinel);
        SpdpAppendU16(&list, 0);
    }
    return list;
}

/// 加 4 字节封装头（默认 PL_CDR_LE；0x0002 是 PL_CDR_BE）。
Bytes SpdpEncapsulate(const Bytes& list, uint16_t scheme = 0x0003) {
    Bytes payload = {static_cast<uint8_t>((scheme >> 8) & 0xFFu),
                     static_cast<uint8_t>(scheme & 0xFFu), 0x00, 0x00};
    payload.insert(payload.end(), list.begin(), list.end());
    return payload;
}

/// 16 字节 GUID：12 字节前缀 + ENTITYID_PARTICIPANT。
Bytes SpdpGuidValue(uint8_t tag) {
    Bytes guid(16, tag);
    guid[12] = 0x00;
    guid[13] = 0x00;
    guid[14] = 0x01;
    guid[15] = 0xC1;
    return guid;
}

Bytes SpdpRequiredParams() {
    return SpdpMakeList({{keel::rtps::kPidProtocolVersion, Bytes{0x02, 0x03}},
                         {keel::rtps::kPidParticipantGuid, SpdpGuidValue(0x11)}},
                        true);
}

void TestSpdpSentinelRequired() {
    std::printf("[case] PID_SENTINEL：没有 sentinel 的输入必须拒绝\n");
    using namespace keel::rtps;

    // 只有封装头、没有任何参数。
    const Bytes empty = SpdpEncapsulate(Bytes{});
    ParticipantProxyData proxy;
    proxy.domain_id = 0xDEADBEEFu;
    const char* error = nullptr;
    CHECK(!ParseSpdpPayload(empty.data(), empty.size(), &proxy, &error));
    CHECK(error != nullptr && std::strstr(error, "PID_SENTINEL") != nullptr);
    CHECK_EQ(proxy.domain_id, 0xDEADBEEFu);  // 失败不写输出

    // 参数完整但少了 sentinel：最后一个参数正好吃到 payload 末尾。
    const Bytes no_sentinel = SpdpEncapsulate(SpdpMakeList(
        {{kPidProtocolVersion, Bytes{0x02, 0x03}}, {kPidParticipantGuid, SpdpGuidValue(0x11)}},
        false));
    CHECK(!ParseSpdpPayload(no_sentinel.data(), no_sentinel.size(), &proxy, &error));
    CHECK(error != nullptr && std::strstr(error, "PID_SENTINEL") != nullptr);

    // 把 sentinel 换成一个真参数（相当于提前截断）：剩下的字节不足以构成完整
    // 参数头 → 同样拒绝。
    Bytes truncated = SpdpRequiredParams();
    truncated.resize(truncated.size() - 4);
    SpdpAppendU16(&truncated, kPidDomainId);
    truncated.push_back(0x04);
    truncated.push_back(0x00);
    truncated.push_back(0x00);  // 只给 3 字节 value，length 说 4
    const Bytes short_list = SpdpEncapsulate(truncated);
    CHECK(!ParseSpdpPayload(short_list.data(), short_list.size(), &proxy, &error));

    // 反向证据：同一份列表补上 sentinel 就能解析。
    const Bytes with_sentinel = SpdpEncapsulate(SpdpMakeList(
        {{kPidProtocolVersion, Bytes{0x02, 0x03}}, {kPidParticipantGuid, SpdpGuidValue(0x11)}},
        true));
    CHECK(ParseSpdpPayload(with_sentinel.data(), with_sentinel.size(), &proxy, nullptr));
    CHECK_EQ(proxy.guid_prefix[0], 0x11);
}

// ------------------------------------------------------------------ 19. 截断

void TestSpdpTruncation() {
    std::printf("[case] SPDP 截断：0..N-1 每个长度都拒绝且不写输出\n");
    using namespace keel::rtps;
    const ParticipantProxyData proxy = SpdpFullProxy();

    Bytes payload(SpdpPayloadSize(proxy));
    CHECK_EQ(
        SerializeSpdpPayload(payload.data(), payload.size(), proxy, Endianness::kLittle, nullptr),
        payload.size());
    const ParticipantProxyData untouched = SpdpMinimalProxy();

    for (size_t len = 0; len < payload.size(); ++len) {
        ParticipantProxyData parsed = untouched;
        const char* error = nullptr;
        CHECK(!ParseSpdpPayload(payload.data(), len, &parsed, &error));
        CHECK(error != nullptr);
        CHECK(parsed == untouched);
    }

    Bytes frame(SpdpFrameSize(proxy));
    CHECK_EQ(SerializeSpdp(frame.data(), frame.size(), MakeHeader(), proxy, 1, nullptr),
             frame.size());
    for (size_t len = 0; len < frame.size(); ++len) {
        Header header;
        header.protocol_version_major = 0xEE;
        ParticipantProxyData parsed = untouched;
        uint64_t sequence_number = 0xEEEE;
        CHECK(!ParseSpdp(frame.data(), len, &header, &parsed, &sequence_number, nullptr));
        CHECK_EQ(header.protocol_version_major, 0xEE);
        CHECK(parsed == untouched);
        CHECK_EQ(sequence_number, 0xEEEEu);
    }
}

// ------------------------------------------------------------------ 20. 畸形输入

void TestSpdpMalformed() {
    std::printf("[case] SPDP 畸形：未知 PID / 超长 length / 错 writerId / 错封装\n");
    using namespace keel::rtps;

    const Bytes protocol{0x02, 0x03};
    const Bytes guid = SpdpGuidValue(0x22);
    const Bytes endpoints{0x03, 0x00, 0x00, 0x00};

    // 未知的厂商私有 PID（bit 0x8000）：跳过，其余字段照常解析。
    {
        const Bytes list = SpdpMakeList({{kPidProtocolVersion, protocol},
                                         {kPidParticipantGuid, guid},
                                         {kPidBuiltinEndpointSet, endpoints},
                                         {0x8001, Bytes{0xDE, 0xAD, 0xBE, 0xEF}}},
                                        true);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
        CHECK_EQ(parsed.guid_prefix[0], 0x22);
        CHECK_EQ(parsed.available_builtin_endpoints, 0x03u);
    }
    // 未知且置了 must-understand 位（0x4000）：拒绝。
    {
        const Bytes list = SpdpMakeList({{kPidProtocolVersion, protocol},
                                         {kPidParticipantGuid, guid},
                                         {0x4001, Bytes{0x01, 0x02, 0x03, 0x04}}},
                                        true);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!ParseSpdpPayload(payload.data(), payload.size(), &parsed, &error));
        CHECK(error != nullptr && std::strstr(error, "must-understand") != nullptr);
    }
    // PID_PAD：跳过。value 里放垃圾也不影响解析。
    {
        const Bytes list =
            SpdpMakeList({{kPidPad, Bytes(8, 0xAA)}, {kPidParticipantGuid, guid}}, true);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
        CHECK_EQ(parsed.guid_prefix[0], 0x22);
    }
    // length 超出剩余字节：不越界，直接拒绝。
    {
        Bytes list = {0x50, 0x00, 0xFF, 0x00};  // PID_PARTICIPANT_GUID + length 0xFFFC
        list.resize(4 + 20, 0x00);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!ParseSpdpPayload(payload.data(), payload.size(), &parsed, &error));
        CHECK(error != nullptr && std::strstr(error, "length") != nullptr);
    }
    // 缺少 PID_PARTICIPANT_GUID：拒绝（身份都没有，不能建 participant）。
    {
        const Bytes list = SpdpMakeList({{kPidProtocolVersion, protocol}}, true);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!ParseSpdpPayload(payload.data(), payload.size(), &parsed, &error));
        CHECK(error != nullptr && std::strstr(error, "PID_PARTICIPANT_GUID") != nullptr);
    }
    // sentinel 的 length 按规范忽略：写 4 也照常结束（后面 4 个 0 是填充）。
    {
        Bytes list = SpdpMakeList({{kPidParticipantGuid, guid}}, false);
        SpdpAppendU16(&list, kPidSentinel);
        SpdpAppendU16(&list, 4);
        list.insert(list.end(), 4, 0x00);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
        CHECK_EQ(parsed.guid_prefix[0], 0x22);
    }
    // sentinel 之后不允许有非 0 字节。
    {
        Bytes payload = SpdpEncapsulate(SpdpMakeList({{kPidParticipantGuid, guid}}, true));
        payload.push_back(0xAA);
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!ParseSpdpPayload(payload.data(), payload.size(), &parsed, &error));
        CHECK(error != nullptr && std::strstr(error, "PID_SENTINEL") != nullptr);
    }
    // 重复 PID：后者覆盖前者（§9.4.2.11 允许重复，本子集保留最后一个）。
    {
        const Bytes list = SpdpMakeList({{kPidParticipantGuid, guid},
                                         {kPidDomainId, Bytes{0x01, 0x00, 0x00, 0x00}},
                                         {kPidDomainId, Bytes{0x02, 0x00, 0x00, 0x00}}},
                                        true);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
        CHECK_EQ(parsed.domain_id, 2u);
    }
    // 重复 locator：重复 PID = 同一字段的多个值，本子集只留最后一个。
    {
        const Bytes locator_one(24, 0x01);
        const Bytes locator_two(24, 0x02);
        const Bytes list = SpdpMakeList({{kPidParticipantGuid, guid},
                                         {kPidMetatrafficUnicastLocator, locator_one},
                                         {kPidMetatrafficUnicastLocator, locator_two}},
                                        true);
        const Bytes payload = SpdpEncapsulate(list);
        ParticipantProxyData parsed;
        CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
        CHECK(parsed.metatraffic_unicast_locator.has_value());
        CHECK_EQ(parsed.metatraffic_unicast_locator->address[0], 0x02);
        CHECK(!parsed.default_unicast_locator.has_value());
    }
    // 非 PL_CDR 的封装（CDR_LE = 0x0001）不是发现载荷的合法表示（§10.3）。
    {
        const Bytes payload =
            SpdpEncapsulate(SpdpMakeList({{kPidParticipantGuid, guid}}, true), 0x0001);
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!ParseSpdpPayload(payload.data(), payload.size(), &parsed, &error));
        CHECK(error != nullptr && std::strstr(error, "PL_CDR") != nullptr);
    }
    // 空载荷。
    {
        ParticipantProxyData parsed;
        CHECK(!ParseSpdpPayload(nullptr, 0, &parsed, nullptr));
        const uint8_t three[3] = {0x00, 0x03, 0x00};
        CHECK(!ParseSpdpPayload(three, sizeof(three), &parsed, nullptr));
    }

    // 整帧层：writerId 不是 SPDP writer → 拒绝。
    {
        const ParticipantProxyData proxy = SpdpMinimalProxy();
        Bytes frame(SpdpFrameSize(proxy));
        CHECK_EQ(SerializeSpdp(frame.data(), frame.size(), MakeHeader(), proxy, 1, nullptr),
                 frame.size());
        frame[32] = 0x00;
        frame[33] = 0x00;  // writerId 改成 00 00 00 C2
        Header header;
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!ParseSpdp(frame.data(), frame.size(), &header, &parsed, nullptr, &error));
        CHECK(error != nullptr && std::strstr(error, "writerId") != nullptr);
    }
    // 整帧层：载荷不是 PL_CDR → 拒绝。
    {
        const ParticipantProxyData proxy = SpdpMinimalProxy();
        Bytes frame(SpdpFrameSize(proxy));
        CHECK_EQ(SerializeSpdp(frame.data(), frame.size(), MakeHeader(), proxy, 1, nullptr),
                 frame.size());
        frame[44] = 0x00;  // scheme 从 0x0003 改成 0x0001（CDR_LE）
        frame[45] = 0x01;
        Header header;
        ParticipantProxyData parsed;
        CHECK(!ParseSpdp(frame.data(), frame.size(), &header, &parsed, nullptr, nullptr));
    }
    // 整帧层：D=0（没有载荷）也要拒绝，而不是当成空公告。
    {
        DataSubmessage empty;
        empty.writer_id = keel::rtps::kEntityIdSpdpWriter;
        empty.sequence_number = 1;
        uint8_t frame[64];
        const size_t n =
            keel::rtps::SerializeData(frame, sizeof(frame), MakeHeader(), empty, nullptr);
        CHECK_EQ(n, keel::rtps::kMinFrameSize);
        Header header;
        ParticipantProxyData parsed;
        const char* error = nullptr;
        CHECK(!keel::rtps::ParseSpdp(frame, n, &header, &parsed, nullptr, &error));
        CHECK(error != nullptr && std::strstr(error, "载荷") != nullptr);
    }
}

// ------------------------------------------------------------------ 21. lease 边界

void TestSpdpLeaseDuration() {
    std::printf("[case] lease_duration 的 fraction 边界（0 / 0x80000000 / 0xFFFFFFFF）\n");
    using namespace keel::rtps;
    struct Case {
        Duration lease;
        uint8_t value[8];  // 参数 value 的线序（LE）
    };
    const Case cases[] = {
        {{0, 0}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}},
        {{0, 0x80000000u}, {0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x80}},
        {{0, 0xFFFFFFFFu}, {0x00, 0x00, 0x00, 0x00, 0xFF, 0xFF, 0xFF, 0xFF}},
        {{1, 0x00000001u}, {0x01, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00}},
        {{kDurationInfinite.seconds, kDurationInfinite.fraction},
         {0xFF, 0xFF, 0xFF, 0x7F, 0xFF, 0xFF, 0xFF, 0xFF}},
    };

    for (const Case& c : cases) {
        ParticipantProxyData proxy = SpdpMinimalProxy();
        proxy.lease_duration = c.lease;
        Bytes payload(SpdpPayloadSize(proxy));
        CHECK_EQ(SerializeSpdpPayload(payload.data(), payload.size(), proxy, Endianness::kLittle,
                                      nullptr),
                 payload.size());
        // 最小集的固定前缀是 4 + 8 + 8 + 20 = 40 字节；lease 参数头在 40..43，
        // value 在 44..51（顺序见 WriteSpdpParameters）。
        CHECK_EQ(payload[40], 0x02);
        CHECK_EQ(payload[41], 0x00);
        CHECK_EQ(payload[42], 0x08);
        CHECK_EQ(payload[43], 0x00);
        CHECK_BYTES(payload.data() + 44, c.value, sizeof(c.value));

        ParticipantProxyData parsed;
        CHECK(ParseSpdpPayload(payload.data(), payload.size(), &parsed, nullptr));
        CHECK(parsed.lease_duration == c.lease);
    }
    // INFINITE 的语义：0x7FFFFFFF 秒及以上都算无穷。
    CHECK(IsInfiniteDuration(Duration{0x7FFFFFFF, 0}));
    CHECK(!IsInfiniteDuration(Duration{0x7FFFFFFE, 0xFFFFFFFFu}));
}

// ------------------------------------------------------------------ 22. 缓冲不足

void TestSpdpBufferTooSmall() {
    std::printf("[case] SPDP 缓冲不足：返回 0 且一个字节都不写\n");
    using namespace keel::rtps;
    const ParticipantProxyData proxy = SpdpFullProxy();
    const Header header = MakeHeader();

    const size_t need = SpdpFrameSize(proxy);
    CHECK_EQ(need, 172u);
    std::vector<uint8_t> frame(need + 8, 0xAA);
    for (size_t cap = 0; cap < need; ++cap) {
        const char* error = "stale";
        CHECK_EQ(SerializeSpdp(frame.data(), cap, header, proxy, 1, &error), 0);
        CHECK(error != nullptr);
        for (size_t i = 0; i < frame.size(); ++i) {
            CHECK_EQ(frame[i], 0xAA);
        }
    }
    CHECK_EQ(SerializeSpdp(frame.data(), need, header, proxy, 1, nullptr), need);
    for (size_t i = need; i < frame.size(); ++i) {
        CHECK_EQ(frame[i], 0xAA);  // canary 不被踩
    }

    const size_t payload_need = SpdpPayloadSize(proxy);
    CHECK_EQ(payload_need, 128u);
    std::vector<uint8_t> payload(payload_need + 8, 0xAA);
    for (size_t cap = 0; cap < payload_need; ++cap) {
        CHECK_EQ(SerializeSpdpPayload(payload.data(), cap, proxy, Endianness::kLittle, nullptr), 0);
        for (size_t i = 0; i < payload.size(); ++i) {
            CHECK_EQ(payload[i], 0xAA);
        }
    }
    const size_t list_need = SpdpParameterListSize(proxy);
    CHECK_EQ(list_need, 124u);
    std::vector<uint8_t> list(list_need + 8, 0xAA);
    for (size_t cap = 0; cap < list_need; ++cap) {
        CHECK_EQ(SerializeSpdpParameterList(list.data(), cap, proxy, Endianness::kLittle, nullptr),
                 0);
        for (size_t i = 0; i < list.size(); ++i) {
            CHECK_EQ(list[i], 0xAA);
        }
    }
    // out 为空 / 输出指针为空。
    CHECK_EQ(SerializeSpdp(nullptr, 256, header, proxy, 1, nullptr), 0);
    CHECK_EQ(SerializeSpdpPayload(nullptr, 256, proxy, Endianness::kLittle, nullptr), 0);
    CHECK_EQ(SerializeSpdpParameterList(nullptr, 256, proxy, Endianness::kLittle, nullptr), 0);
}

}  // namespace rtps_test

int main() {
    std::printf("keel rtps tests\n");
    using namespace rtps_test;

    TestSizes();
    TestHeaderBytes();
    TestGoldenFrameLe();
    TestRoundTrip();
    TestEncapsulation();
    TestPadding();
    TestTruncation();
    TestBufferTooSmall();
    TestMalformedFrames();
    TestLargePayload();
    TestEntityId();
    TestCdrBridgeChain();
    TestOverhead();
    TestSpdpConstants();
    TestSpdpParameterBytes();
    TestSpdpParameterListGolden();
    TestSpdpFrameGolden();
    TestSpdpRoundTrip();
    TestSpdpSentinelRequired();
    TestSpdpTruncation();
    TestSpdpMalformed();
    TestSpdpLeaseDuration();
    TestSpdpBufferTooSmall();

    if (g_failures == 0) {
        std::printf("PASS: all rtps tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
