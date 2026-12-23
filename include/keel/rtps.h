// Keel 的 RTPS 线格式（最小子集）：20 字节 Header + 一个 DATA 子消息 + SPDP 公告。
//
// ---------------------------------------------------------------------------
// 这个文件解决什么问题
// ---------------------------------------------------------------------------
// gateway_cdr.h 的 CdrBridge 产出的是**裸 CDR 字节**：没有 RTPS 头、没有子消息
// 头、没有 SerializedPayload 的 4 字节封装头。真实 DDS 实现（Fast DDS / Cyclone
// DDS / RTI）在 UDP 上收到的东西是
//
//     RTPS Header（20 B）| SubmessageHeader（4 B）| DATA 内容（20 B + 载荷）
//
// 本文件把「CDR 载荷」补成「一条可以被 RTPS 接收方解析的 Message」，并把收到的
// Message 拆回 CDR 载荷；再加上 **SPDP participant 发现**（详见下一节）。它只覆盖
// RTPS 2.3 的**最小可互通子集**：
//
//   * RTPS Header（§9.4.4）：magic "RTPS" + version + vendorId + guidPrefix；
//   * DATA 子消息（§9.4.5.3）的固定部分：extraFlags / octetsToInlineQos /
//     readerId / writerId / writerSN / serializedPayload；
//   * SerializedPayload 的 4 字节封装头（§10.2，DDS-XTypes 1.3 §7.6.3.1.2）。
//   * SPDP：内置端点 / 端口常量、ParticipantProxy 的 ParameterList 编解码、
//     以及把它装进一条 DATA 的 SerializeSpdp / ParseSpdp。
//
// 本文件覆盖线格式最小子集。SEDP、可靠重传、DATA_FRAG 与多子消息在
// `rtps_session.h` / `keel_net` 会话层。安全子消息仍不在范围内。
//
// ---------------------------------------------------------------------------
// 三处必须按规范、不能按直觉写的地方（也是本文件与任务书草稿的差异）
// ---------------------------------------------------------------------------
// 1. 子消息头的 octetsToNextHeader **跟随 E 位**，不是「永远小端」。
//    §9.4.5.1.2 只规定 E 是「submessage 内容用的端序」，§9.4.5.1.3 又把
//    octetsToNextHeader 定义成 CDR ushort；两者合起来意味着 E=0 时这 2 个
//    字节是**大端**。Cyclone DDS 的接收路径（q_receive.c / ddsi_receive.c）就是
//    先读 E，再 `ddsrt_bswap2u(octetsToNextHeader)`；Wireshark 的 RTPS 解析器
//    也按 flags 决定这 2 字节的端序。任务书里「头和子消息头永远是 LE」的说法
//    只对 id/flags 两个单字节字段成立。本文件按规范实现，测试用 BE 帧的
//    黄金字节把这一点钉死。
//
// 2. inline QoS 缺失时 octetsToInlineQos **不是 0**。§9.4.5.3.3：
//    「If the inlineQos SubmessageElement is not present (i.e., the
//    InlineQosFlag is not set), then octetsToInlineQos contains the offset to
//    the next field after the inlineQos.」没有 inline QoS 时它就该是
//    readerId(4) + writerId(4) + writerSN(8) = **16**；Q 位才是「有没有」的
//    标志。0 会让 payload 落在 readerId 上，任何按规范实现的接收方都会判
//    malformed。本文件的写入恒为 16；读取时用 octetsToInlineQos 跳过对端可能
//    追加的固定字段（>= 16 且 4 的倍数），而不是假定 16。
//
// 3. RTPS Header 是 20 字节：4 magic + 2 version（major/minor 各 1 字节）+
//    2 vendorId + 12 guidPrefix。任务书草稿里的 uint16 version、12 字节
//    vendorId、16 字节 guidPrefix 会把它撑成 36 字节，和「20 字节」自相矛盾。
//    这里按规范把字段宽度定死，并用 static_assert 钉住「4 B magic 常量 +
//    16 B 字段 = 20 B」这个账。
//
// 另外，EntityId_t 是 4 个**不透明字节**（3 字节 key + 1 字节 kind），不是
// 主机整数：reader_id / writer_id 用 uint32_t 承载，但语义是「按线序把 4 个
// 字节大端打包」——0 就是 ENTITYID_UNKNOWN，0x00000102 的线上字节是
// 00 00 01 02（不是 02 01 00 00）。MakeEntityId / EntityIdBytes 是这层语义的
// 唯一入口。
//
// ---------------------------------------------------------------------------
// 线格式（本文件写出的字节，§9.4.4 + §9.4.5.1 + §9.4.5.3）
// ---------------------------------------------------------------------------
//  偏移  长度  内容
//  0     4     'R' 'T' 'P' 'S'
//  4     1     protocolVersion.major（默认 2）
//  5     1     protocolVersion.minor（默认 3）
//  6     2     vendorId（Keel 占位 0x01,0xF0）
//  8     12    guidPrefix
//  ------------------------------------------------------------------
//  20    1     submessageId = 0x15 (DATA)
//  21    1     flags = E | (D ? 0x04 : 0)          E=0x01 小端，Q=0x02，D=0x04，K=0x08
//  22    2     octetsToNextHeader（跟随 E；内容长度，> 0xFFFF 时写 0 = 最后一条）
//  24    2     extraFlags = 0（§9.4.5.3.2 要求本版本置零）
//  26    2     octetsToInlineQos = 16（§9.4.5.3.3）
//  28    4     readerId（4 个不透明字节）
//  32    4     writerId
//  36    8     writerSN（跟随 E）
//  44    n     serializedPayload = 4 字节封装头 + CDR 载荷 + 0 填充到 4 的倍数
//
// 子消息内容长度 = 20 + n；整帧 = 24 + 内容长度。§9.4.1 要求每条子消息相对
// Message 起点 4 字节对齐，所以 20 字节头 + 4 字节子消息头之后，载荷必须补齐
// 到 4 的倍数。补的 0 属于 serializedPayload（没有单独的长度字段），接收方按
// XCDR1 的规则忽略尾部多余字节（cdr::Decode 正是这么做的）。
//
// ---------------------------------------------------------------------------
// SPDP 的线格式（§9.6.1 / §9.6.2 / §9.4.2.11 / §10.3）
// ---------------------------------------------------------------------------
// 一条 SPDP 公告就是一条普通的 RTPS Message，没有专用子消息：
//
//   Header(20) | DATA 子消息 | serializedPayload
//                              = 封装头(4) + ParameterList
//
//   * DATA：writerId = ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER
//     （00 01 00 C2），readerId = ENTITYID_UNKNOWN，D=1、Q=0、K=0；
//   * serializedPayload：封装头 scheme = PL_CDR_LE(0x0003) 或 PL_CDR_BE(0x0002)
//     （§10.3 表 10.1：发现内置端点的载荷只能用 PL_CDR，不能用裸 CDR_LE）；
//   * ParameterList：每个参数 = PID(2) + length(2) + value(length)，value 从
//     4 字节边界开始，length 含 CDR 填充、恒为 4 的倍数，列表以
//     PID_SENTINEL = {0x0001, 0x0000} 结束（§9.4.2.11）。
//
// 三处必须按规范、不能按直觉写的地方：
//
// 1. PID / length 的端序**跟随封装头声明的 CDR 端序**，不是「永远小端」。
//    §10.3 表 10.1 明说 PL_CDR_LE 的「parameter list and its parameters」都用
//    小端 CDR 编码，PL_CDR_BE 用大端。互通事实上只用 PL_CDR_LE（本文件的
//    写入端也是），所以「PID/length 是小端」在实践中成立——但成立的原因是
//    封装头写了 PL_CDR_LE，而不是 PID 自己规定了端序。本文件写出 LE，两种
//    都能读。注意别和封装头 identifier 混淆：那个自己永远是**大端**
//    （§10.2 / DDS-XTypes 1.3 §7.6.3.1.2），否则无法自描述。
//
// 2. PID_SENTINEL 是 {PID = 0x0001, length 忽略}。没有它必须拒绝整条消息
//    （§9.4.2.11 的 ParameterList 以 sentinel 定界，SPDP/SEDP 载荷都带）。
//    sentinel 的 length 按实现惯例写 0；读时忽略它（Wireshark 的 RTPS 解析器
//    注释原文：「PID_SENTINEL should ignore any value of parameter length」）。
//
// 3. length 是「从 length 之后数到下一个 PID 的字节数」，而每个 PID 都从 4 字节
//    边界开始，所以它**恒为 4 的倍数**，CDR 填充算在 length 里。§9.4.2.11 还
//    要求每个参数 value 的 CDR 流「逻辑重置」（不再有前导填充），因此 value
//    紧接在 length 之后。同一个 PID 可以重复出现，表示「同一字段的多个值」
//    （locator 列表就是这么编的）。
//
// 另一个容易漏的：PID 的 bit 0x4000 是 must-understand（§9.4.2.11 表 9.6）：
// 置位且不认识 → 整条消息作废；不置位 → 跳过该参数继续。bit 0x8000 是厂商
// 私有区间。本文件的解析器按这条规则处理未知 PID。
//
// ---------------------------------------------------------------------------
// 失败语义
// ---------------------------------------------------------------------------
// SerializeData / SerializeEncapsulation / SerializeEncapsulatedPayload：
//   返回写出的字节数；**任何失败都返回 0，且一个字节都不写**（先算尺寸、
//   检查容量，再落笔）。可选 error 出参给出静态字符串原因。
// ParseData / ParseEncapsulation / ParseEncapsulatedPayload：
//   成功返回 true 并写满输出；失败返回 false，**不修改输出**（先解析到局部
//   变量，最后一次性赋值）。输出指针（DataSubmessage::payload）指向调用方
//   的输入缓冲，生命周期由调用方保证。
//
// 一帧只允许「Header + 恰好一个 DATA 子消息」：declare 的长度必须刚好覆盖
// 剩余字节；多子消息（INFO_TS / INFO_DST / PAD）与尾部垃圾都会明确拒绝，
// 而不是静默截断。这是最小子集的边界，不是疏忽。

#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>

namespace keel {
namespace rtps {

// ---------------------------------------------------------------------------
// 常量
// ---------------------------------------------------------------------------

/// DATA 子消息的 submessageId（§9.4.5.3 表；RTPS 2.3 的取值表里 DATA = 0x15）。
inline constexpr uint8_t kSubmessageIdData = 0x15;

/// RTPS Header 长度（§9.4.4）：4 magic + 1 major + 1 minor + 2 vendorId + 12 guidPrefix。
inline constexpr size_t kHeaderSize = 20;

/// 子消息头长度（§9.4.5.1）：id(1) + flags(1) + octetsToNextHeader(2)。
inline constexpr size_t kSubmessageHeaderSize = 4;

/// DATA 子消息固定字段长度（§9.4.5.3）：
/// extraFlags(2) + octetsToInlineQos(2) + readerId(4) + writerId(4) + writerSN(8)。
inline constexpr size_t kDataFieldsSize = 20;

/// DATA 内容开头的两个 2 字节字段（extraFlags + octetsToInlineQos）的长度。
/// octetsToInlineQos 是从这两个字段**之后**一个字节开始数的（§9.4.5.3.3）。
inline constexpr size_t kDataPrefixSize = 4;

/// EntityId_t 的线宽（§9.3.1）：3 字节 entityKey + 1 字节 entityKind。
inline constexpr size_t kEntityIdSize = 4;

/// 没有 inline QoS 时 octetsToInlineQos 的值（§9.4.5.3.3）：
/// 从该字段之后一个字节数到 serializedPayload，即 readerId + writerId + writerSN。
inline constexpr size_t kDataInlineQosNone = 16;

/// ENTITYID_UNKNOWN 的 4 个字节全 0。
inline constexpr uint32_t kEntityIdUnknown = 0;

/// 一帧（Header + DATA）的最小长度：没有载荷的 DATA。
inline constexpr size_t kMinFrameSize = kHeaderSize + kSubmessageHeaderSize + kDataFieldsSize;

/// 子消息内容的端序，也是 flags 的 E 位（§9.4.5.1.2：E=0 大端，E=1 小端）。
enum class Endianness : uint8_t {
    kBig = 0,
    kLittle = 1,
};

// ---------------------------------------------------------------------------
// EntityId_t：4 个不透明字节，按大端打包进 uint32
// ---------------------------------------------------------------------------

/// 把 4 个线序字节（key0,key1,key2,kind）打包成 DataSubmessage 用的 uint32。
/// 例：MakeEntityId(0x00, 0x00, 0x01, 0x02) == 0x00000102，线上字节 00 00 01 02。
constexpr uint32_t MakeEntityId(uint8_t key0, uint8_t key1, uint8_t key2, uint8_t kind) noexcept {
    return (static_cast<uint32_t>(key0) << 24) | (static_cast<uint32_t>(key1) << 16) |
           (static_cast<uint32_t>(key2) << 8) | static_cast<uint32_t>(kind);
}

/// MakeEntityId 的逆：按 b0..b3 的顺序返回 4 个线序字节。
constexpr std::array<uint8_t, kEntityIdSize> EntityIdBytes(uint32_t entity_id) noexcept {
    return {static_cast<uint8_t>((entity_id >> 24) & 0xFFu),
            static_cast<uint8_t>((entity_id >> 16) & 0xFFu),
            static_cast<uint8_t>((entity_id >> 8) & 0xFFu),
            static_cast<uint8_t>(entity_id & 0xFFu)};
}

// ---------------------------------------------------------------------------
// SPDP 的内置端点 / 端口（§9.3.2 表 9.4、§8.5.3.3、§9.6.1.3）
// ---------------------------------------------------------------------------

/// ENTITYID_PARTICIPANT（§9.3.2 表 9.4）：线上 4 字节 00 00 01 C1。
inline constexpr uint32_t kEntityIdParticipant = MakeEntityId(0x00, 0x00, 0x01, 0xC1);

/// SPDP 的内置 writer / reader（§8.5.3.3）：00 01 00 C2 / 00 01 00 C7。
inline constexpr uint32_t kEntityIdSpdpWriter = MakeEntityId(0x00, 0x01, 0x00, 0xC2);
inline constexpr uint32_t kEntityIdSpdpReader = MakeEntityId(0x00, 0x01, 0x00, 0xC7);

/// SEDP 的内置 writer / reader（00 00 03 xx / 00 00 04 xx）。本文件**不实现**
/// SEDP，列出它们只是为了把 BuiltinEndpointSet 的位和 entityId 对上。
inline constexpr uint32_t kEntityIdSedpPublicationsWriter = MakeEntityId(0x00, 0x00, 0x03, 0xC2);
inline constexpr uint32_t kEntityIdSedpPublicationsReader = MakeEntityId(0x00, 0x00, 0x03, 0xC7);
inline constexpr uint32_t kEntityIdSedpSubscriptionsWriter = MakeEntityId(0x00, 0x00, 0x04, 0xC2);
inline constexpr uint32_t kEntityIdSedpSubscriptionsReader = MakeEntityId(0x00, 0x00, 0x04, 0xC7);

/// WLP（participant message，liveliness）的内置 writer / reader：00 02 00 C2 / C7。
inline constexpr uint32_t kEntityIdParticipantMessageWriter = MakeEntityId(0x00, 0x02, 0x00, 0xC2);
inline constexpr uint32_t kEntityIdParticipantMessageReader = MakeEntityId(0x00, 0x02, 0x00, 0xC7);

/// BuiltinEndpointSet_t 的位（§9.3.2 表 9.4；2.2 的表号是 9.4，2.3 里是 9.12）。
/// 「我有某个内置端点」= 对应位为 1；对端据此决定要不要给这个 participant 发
/// SEDP / WLP 流量。bit 0/1 就是「我有 SPDP 的 writer / reader」。
inline constexpr uint32_t kDiscBuiltinEndpointParticipantAnnouncer = 0x00000001u;
inline constexpr uint32_t kDiscBuiltinEndpointParticipantDetector = 0x00000002u;
inline constexpr uint32_t kDiscBuiltinEndpointPublicationsAnnouncer = 0x00000004u;
inline constexpr uint32_t kDiscBuiltinEndpointPublicationsDetector = 0x00000008u;
inline constexpr uint32_t kDiscBuiltinEndpointSubscriptionsAnnouncer = 0x00000010u;
inline constexpr uint32_t kDiscBuiltinEndpointSubscriptionsDetector = 0x00000020u;
inline constexpr uint32_t kBuiltinEndpointParticipantMessageWriter = 0x00000400u;
inline constexpr uint32_t kBuiltinEndpointParticipantMessageReader = 0x00000800u;

/// 只做 SPDP 的 participant：bits 0|1（有公告 writer，也有公告 reader）。
inline constexpr uint32_t kBuiltinEndpointSetSpdp = 0x00000003u;
/// SPDP + SEDP（bits 0..5）：真 DDS participant 至少广告这么多。
inline constexpr uint32_t kBuiltinEndpointSetDiscovery = 0x0000003Fu;

/// §9.6.1.3 的端口映射参数。这是「tunable parameters」的**默认值**，也是
/// 开箱互通必须用的那一组。端口表达式：
///   内置多播 = PB + DG * domainId + d0      （SPDP 公告的默认目的地）
///   内置单播 = PB + DG * domainId + d1 + PG * participantId
///   用户多播 = PB + DG * domainId + d2
///   用户单播 = PB + DG * domainId + d3 + PG * participantId
inline constexpr uint32_t kPortBase = 7400;             // PB
inline constexpr uint32_t kDomainIdGain = 250;          // DG
inline constexpr uint32_t kParticipantIdGain = 2;       // PG
inline constexpr uint32_t kBuiltinMulticastOffset = 0;  // d0
inline constexpr uint32_t kBuiltinUnicastOffset = 10;   // d1
inline constexpr uint32_t kUserMulticastOffset = 1;     // d2
inline constexpr uint32_t kUserUnicastOffset = 11;      // d3

/// SPDP_WELL_KNOWN_MULTICAST_PORT = PB + DG * domainId + d0（§9.6.1.3）。
/// 返回 uint32_t：domainId 大到端口越过 65535 时由调用方处理（DDS 的合法
/// domainId 范围远小于那个）。
constexpr uint32_t SpdpMulticastPort(uint32_t domain_id) noexcept {
    return static_cast<uint32_t>(kPortBase + static_cast<uint64_t>(kDomainIdGain) * domain_id +
                                 kBuiltinMulticastOffset);
}

/// SPDP_WELL_KNOWN_UNICAST_PORT = PB + DG * domainId + d1 + PG * participantId。
constexpr uint32_t SpdpUnicastPort(uint32_t domain_id, uint32_t participant_id) noexcept {
    return static_cast<uint32_t>(kPortBase + static_cast<uint64_t>(kDomainIdGain) * domain_id +
                                 kBuiltinUnicastOffset +
                                 static_cast<uint64_t>(kParticipantIdGain) * participant_id);
}

/// 用户流量（SEDP / 用户数据）的多播端口 = PB + DG * domainId + d2。
constexpr uint32_t UserMulticastPort(uint32_t domain_id) noexcept {
    return static_cast<uint32_t>(kPortBase + static_cast<uint64_t>(kDomainIdGain) * domain_id +
                                 kUserMulticastOffset);
}

/// 用户流量的单播端口 = PB + DG * domainId + d3 + PG * participantId。
constexpr uint32_t UserUnicastPort(uint32_t domain_id, uint32_t participant_id) noexcept {
    return static_cast<uint32_t>(kPortBase + static_cast<uint64_t>(kDomainIdGain) * domain_id +
                                 kUserUnicastOffset +
                                 static_cast<uint64_t>(kParticipantIdGain) * participant_id);
}

// ---------------------------------------------------------------------------
// RTPS Header（§9.4.4）
// ---------------------------------------------------------------------------

/// RTPS 2.3 的 20 字节头。注意：4 字节 magic 是常量，不占结构体存储；结构体
/// 只装 magic 之后的 16 字节字段（version 2 + vendorId 2 + guidPrefix 12），
/// 线上写出的整段头仍是 20 字节（kHeaderSize）。
///
/// 头里**没有多字节整数**：version 是 {major, minor} 两个 octet，vendorId 是
/// 2 个 octet，guidPrefix 是 12 个 octet。整段头因此不存在端序选择：无论对端
/// 按大端还是小端解释，字节位置都一样。
struct Header {
    static constexpr char kMagic[4] = {'R', 'T', 'P', 'S'};

    /// 协议版本。默认 2.3；ParseData 只接受 major == 2 的报文。
    uint8_t protocol_version_major = 2;
    uint8_t protocol_version_minor = 3;

    /// VendorId_t（2 字节）。0x01F0 是**未注册的占位值**：0x01xx 是 OMG 分配的
    /// 厂商块，接真 DDS 之前必须换成正式分配值（它不是互通的前提，但会出现在
    /// 对端的日志和发现数据里）。§9.3.1.5 还要求 guidPrefix 前 2 字节等于
    /// vendorId；本文件不强制（Header 由调用方填），只在文档里提醒。
    std::array<uint8_t, 2> vendor_id{{0x01, 0xF0}};

    /// GuidPrefix_t（12 字节）。0 不是合法部署值：同一个 DDS 域里必须唯一。
    std::array<uint8_t, 12> guid_prefix{};

    friend bool operator==(const Header& lhs, const Header& rhs) noexcept {
        return lhs.protocol_version_major == rhs.protocol_version_major &&
               lhs.protocol_version_minor == rhs.protocol_version_minor &&
               lhs.vendor_id == rhs.vendor_id && lhs.guid_prefix == rhs.guid_prefix;
    }
    friend bool operator!=(const Header& lhs, const Header& rhs) noexcept { return !(lhs == rhs); }
};

static_assert(sizeof(Header) == kHeaderSize - sizeof(Header::kMagic),
              "RTPS Header 字段必须是 16 字节（magic 是常量，线上头共 20 字节）");
static_assert(Header::kMagic[0] == 'R' && Header::kMagic[3] == 'S', "RTPS magic 写错了");

// ---------------------------------------------------------------------------
// Encapsulation Header（§10.2，DDS-XTypes 1.3 §7.6.3.1.2）
// ---------------------------------------------------------------------------

/// serializedPayload 开头的 4 字节封装头。
///
/// 线序：[0..1] = scheme（**永远大端**，它自己就是端序的自描述），
///       [2..3] = options（同样大端）。
///
/// scheme 取值（DDS-XTypes 1.3 §7.6.3.1.2 / RTPS 2.3 §10.5）：
///   CDR_BE     0x0000      PL_CDR_BE   0x0002
///   CDR_LE     0x0001      PL_CDR_LE   0x0003
///   CDR2_BE    0x0010      CDR2_LE     0x0011
/// 0x0001 是 **CDR_LE**（经典 CDR 小端），不是 PL_CDR_LE；任务书草稿把 0x0001
/// 注释成 PL_CDR_LE 是笔误。CdrBridge 产出的是纯 CDR 载荷，所以这里配 0x0001。
///
/// options 在 XCDR2 里低 2 位表示尾部 padding 字节数；XCDR1 发送方写 0。
/// 本子集只写 0，读取时不解释 options（只原样回填）。
struct Encapsulation {
    static constexpr size_t kSize = 4;

    static constexpr uint16_t kCdrBe = 0x0000;
    static constexpr uint16_t kCdrLe = 0x0001;
    static constexpr uint16_t kPlCdrBe = 0x0002;
    static constexpr uint16_t kPlCdrLe = 0x0003;
    static constexpr uint16_t kCdr2Be = 0x0010;
    static constexpr uint16_t kCdr2Le = 0x0011;

    uint16_t scheme = kCdrLe;
    uint16_t options = 0;

    friend bool operator==(const Encapsulation& lhs, const Encapsulation& rhs) noexcept {
        return lhs.scheme == rhs.scheme && lhs.options == rhs.options;
    }
    friend bool operator!=(const Encapsulation& lhs, const Encapsulation& rhs) noexcept {
        return !(lhs == rhs);
    }
};

static_assert(sizeof(Encapsulation) == Encapsulation::kSize, "封装头必须是 4 字节");

// ---------------------------------------------------------------------------
// ParameterList 的 PID（§9.4.2.11、§9.6.2.2 表 9.19）与 SPDP 的值类型
// ---------------------------------------------------------------------------

inline constexpr uint16_t kPidPad = 0x0000;                          // 纯填充
inline constexpr uint16_t kPidSentinel = 0x0001;                     // 列表结束
inline constexpr uint16_t kPidParticipantLeaseDuration = 0x0002;     // Duration_t
inline constexpr uint16_t kPidDomainId = 0x000F;                     // DomainId_t
inline constexpr uint16_t kPidProtocolVersion = 0x0015;              // ProtocolVersion_t
inline constexpr uint16_t kPidVendorId = 0x0016;                     // VendorId_t
inline constexpr uint16_t kPidDefaultUnicastLocator = 0x0031;        // Locator_t
inline constexpr uint16_t kPidMetatrafficUnicastLocator = 0x0032;    // Locator_t
inline constexpr uint16_t kPidMetatrafficMulticastLocator = 0x0033;  // Locator_t
inline constexpr uint16_t kPidExpectsInlineQos = 0x0043;             // boolean
inline constexpr uint16_t kPidDefaultMulticastLocator = 0x0048;      // Locator_t
inline constexpr uint16_t kPidParticipantGuid = 0x0050;              // GUID_t
inline constexpr uint16_t kPidBuiltinEndpointSet = 0x0058;           // BuiltinEndpointSet_t

/// ParameterId 的两个高位语义（§9.4.2.11 表 9.6）。
inline constexpr uint16_t kPidVendorSpecificFlag = 0x8000;
inline constexpr uint16_t kPidMustUnderstandFlag = 0x4000;

/// RTPS `Duration_t`（§9.3.2）：{int32 seconds, uint32 fraction}，fraction 的
/// 单位是 2^-32 秒。`DURATION_INFINITE = {0x7FFFFFFF, 0xFFFFFFFF}`。
struct Duration {
    int32_t seconds = 0;
    uint32_t fraction = 0;

    friend bool operator==(const Duration& lhs, const Duration& rhs) noexcept {
        return lhs.seconds == rhs.seconds && lhs.fraction == rhs.fraction;
    }
    friend bool operator!=(const Duration& lhs, const Duration& rhs) noexcept {
        return !(lhs == rhs);
    }
};
static_assert(sizeof(Duration) == 8, "Duration_t 必须是 8 字节");

inline constexpr Duration kDurationZero{0, 0};
inline constexpr Duration kDurationInfinite{0x7FFFFFFF, 0xFFFFFFFF};
/// §9.6.2.2 表 9.19 给 PID_PARTICIPANT_LEASE_DURATION 的默认值就是 {100, 0}。
inline constexpr Duration kDefaultLeaseDuration{100, 0};

/// 0x7FFFFFFF 秒及以上按 DURATION_INFINITE 处理（与生态实现一致）。
constexpr bool IsInfiniteDuration(const Duration& duration) noexcept {
    return duration.seconds >= kDurationInfinite.seconds;
}

/// Duration_t → 纳秒。无穷 / 负数返回 uint64 最大值（饱和）。
constexpr uint64_t DurationToNanoseconds(const Duration& duration) noexcept {
    if (duration.seconds < 0 || IsInfiniteDuration(duration)) {
        return std::numeric_limits<uint64_t>::max();
    }
    // fraction < 2^32，乘 1e9 之后仍在 uint64 里。
    return static_cast<uint64_t>(duration.seconds) * 1000000000ull +
           ((static_cast<uint64_t>(duration.fraction) * 1000000000ull) >> 32);
}

/// 纳秒 → Duration_t（四舍五入到 2^-32 秒）。超过可表示范围返回 DURATION_INFINITE。
constexpr Duration DurationFromNanoseconds(uint64_t nanoseconds) noexcept {
    constexpr uint64_t kNanosecondsPerSecond = 1000000000ull;
    // 0x7FFFFFFE 秒 + 999999999 ns 是本实现能表示的最大有限值。
    constexpr uint64_t kMaxFinite =
        0x7FFFFFFEull * kNanosecondsPerSecond + (kNanosecondsPerSecond - 1);
    if (nanoseconds > kMaxFinite) {
        return kDurationInfinite;
    }
    Duration duration;
    duration.seconds = static_cast<int32_t>(nanoseconds / kNanosecondsPerSecond);
    const uint64_t remainder = nanoseconds % kNanosecondsPerSecond;
    // (remainder << 32) < 2^62，加 0.5 的偏移做四舍五入。
    duration.fraction = static_cast<uint32_t>(((remainder << 32) + kNanosecondsPerSecond / 2) /
                                              kNanosecondsPerSecond);
    return duration;
}

/// RTPS `Locator_t`（§9.3.2）：{int32 kind, uint32 port, octet address[16]}，24 字节。
/// UDPv4 的 kind = 1，IPv4 地址放在 address 的**后 4 字节**、前 12 字节为 0
/// （实现交叉：Fast DDS 与 Cyclone 都这么放；规范只说 address 是 16 个 octet）。
inline constexpr int32_t kLocatorKindUdpV4 = 1;
inline constexpr int32_t kLocatorKindUdpV6 = 2;
inline constexpr size_t kLocatorSize = 24;

struct Locator {
    int32_t kind = kLocatorKindUdpV4;
    uint32_t port = 0;
    std::array<uint8_t, 16> address{};

    friend bool operator==(const Locator& lhs, const Locator& rhs) noexcept {
        return lhs.kind == rhs.kind && lhs.port == rhs.port && lhs.address == rhs.address;
    }
    friend bool operator!=(const Locator& lhs, const Locator& rhs) noexcept {
        return !(lhs == rhs);
    }
};
static_assert(sizeof(Locator) == kLocatorSize, "Locator_t 必须是 24 字节");

/// 造一个 UDPv4 locator：address 前 12 字节为 0，后 4 字节是 a.b.c.d。
constexpr Locator MakeUdpV4Locator(uint32_t port, uint8_t a, uint8_t b, uint8_t c,
                                   uint8_t d) noexcept {
    Locator locator;
    locator.kind = kLocatorKindUdpV4;
    locator.port = port;
    locator.address[12] = a;
    locator.address[13] = b;
    locator.address[14] = c;
    locator.address[15] = d;
    return locator;
}

/// DDS `ParticipantBuiltinTopicData` / RTPS `ParticipantProxy` 在本子集里的线
/// 表示：每个字段对应 ParameterList 里的一个 PID（注释里写的是 PID 与规范位置）。
/// 编码 / 解码见 SerializeSpdpParameterList / ParseSpdpParameterList。
struct ParticipantProxyData {
    /// PID_PARTICIPANT_GUID(0x0050) 的前 12 字节；线上还要接 ENTITYID_PARTICIPANT。
    /// §9.3.1.5 要求前 2 字节等于 vendorId，并且同一域内唯一。
    std::array<uint8_t, 12> guid_prefix{};

    /// PID_DOMAIN_ID(0x000f)：DomainId_t = uint32。
    uint32_t domain_id = 0;

    /// PID_PARTICIPANT_LEASE_DURATION(0x0002)：Duration_t。对端超过这个时间
    /// 没再收到公告，就认为本 participant 掉线。
    Duration lease_duration = kDefaultLeaseDuration;

    /// PID_BUILTIN_ENDPOINT_SET(0x0058)：BuiltinEndpointSet_t 位图。
    uint32_t available_builtin_endpoints = kBuiltinEndpointSetSpdp;

    /// PID_PROTOCOL_VERSION(0x0015)：ProtocolVersion_t = {octet, octet}。
    uint8_t protocol_version_major = 2;
    uint8_t protocol_version_minor = 3;

    /// PID_VENDORID(0x0016)：VendorId_t = 2 octet。
    std::array<uint8_t, 2> vendor_id{{0x01, 0xF0}};

    /// PID_EXPECTS_INLINE_QOS(0x0043)：boolean。为 false 时不写进列表——它的
    /// 默认值就是 false（§9.6.2.2 表 9.19），省 8 字节。
    bool expects_inline_qos = false;

    /// PID_METATRAFFIC_UNICAST_LOCATOR(0x0032)：对端往这里发 SEDP。
    std::optional<Locator> metatraffic_unicast_locator;

    /// PID_DEFAULT_UNICAST_LOCATOR(0x0031)：对端往这里发用户数据。
    std::optional<Locator> default_unicast_locator;

    friend bool operator==(const ParticipantProxyData& lhs,
                           const ParticipantProxyData& rhs) noexcept {
        return lhs.guid_prefix == rhs.guid_prefix && lhs.domain_id == rhs.domain_id &&
               lhs.lease_duration == rhs.lease_duration &&
               lhs.available_builtin_endpoints == rhs.available_builtin_endpoints &&
               lhs.protocol_version_major == rhs.protocol_version_major &&
               lhs.protocol_version_minor == rhs.protocol_version_minor &&
               lhs.vendor_id == rhs.vendor_id && lhs.expects_inline_qos == rhs.expects_inline_qos &&
               lhs.metatraffic_unicast_locator == rhs.metatraffic_unicast_locator &&
               lhs.default_unicast_locator == rhs.default_unicast_locator;
    }
    friend bool operator!=(const ParticipantProxyData& lhs,
                           const ParticipantProxyData& rhs) noexcept {
        return !(lhs == rhs);
    }
};

// ---------------------------------------------------------------------------
// DATA 子消息（§9.4.5.3）
// ---------------------------------------------------------------------------

/// 一个 DATA 子消息的可写 / 可读视图。
///
/// payload 指向 **serializedPayload**：它已经包含 4 字节封装头（用
/// SerializeEncapsulatedPayload 从裸 CDR 拼出来）。payload_len == 0 表示没有
/// 载荷（D=0，例如 dispose / 心跳式空 DATA）；payload == nullptr 且
/// payload_len != 0 是参数错误。
///
/// sequence_number 是 SequenceNumber_t 的 64 位值。规范把它描述成
/// {int32 high, uint32 low}，但按 E 位整体编码后等价于一个 64 位整数：
/// 小端写 low 在前，大端写 high 在前。本文件按 64 位整数处理，不拆高低位。
struct DataSubmessage {
    /// EntityId_t（4 个不透明字节，大端打包）；0 == ENTITYID_UNKNOWN。
    uint32_t reader_id = kEntityIdUnknown;
    uint32_t writer_id = kEntityIdUnknown;
    uint64_t sequence_number = 0;
    const void* payload = nullptr;
    size_t payload_len = 0;

    /// 子消息内容的端序，写进 flags 的 E 位，并决定 octetsToNextHeader /
    /// extraFlags / octetsToInlineQos / writerSN 的字节序。与 payload 内部
    /// 封装头声明的 CDR 端序**互相独立**（一个是 RTPS 封装，一个是 CDR 本体）。
    Endianness endian = Endianness::kLittle;
};

/// 一帧（Header + DATA）的字节数；参数非法返回 0。与 SerializeData 的返回值一致，
/// 便于调用方在不写的情况下先算缓冲大小。
inline size_t DataFrameSize(const DataSubmessage& data) noexcept;

/// 写 Header + DATA。返回整帧字节数；失败返回 0 且不写 out。
/// 失败原因（可选，静态字符串）：out 为空、version.major != 2、payload 与
/// payload_len 不自洽、尺寸溢出、cap 不足。out 与 payload 不得重叠。
inline size_t SerializeData(void* out, size_t cap, const Header& header, const DataSubmessage& data,
                            const char** error = nullptr) noexcept;

/// 解析 Header + DATA。成功返回 true；失败返回 false 且不写 header / data。
/// 只接受「Header + 恰好一个 DATA」；以下都明确拒绝（原因写 error）：
/// magic 不符、major != 2、不是 DATA、Q=1、D=1&&K=1、K=1、extraFlags != 0、
/// octetsToInlineQos < 16 或不是 4 的倍数、长度不自洽（截断 / 尾部多余字节）、
/// D=1 但载荷装不下封装头、D=0 却带了载荷。
inline bool ParseData(const void* in, size_t len, Header* header, DataSubmessage* data,
                      const char** error = nullptr) noexcept;

// ---------------------------------------------------------------------------
// SPDP：ParameterList 编解码 + participant 公告
// ---------------------------------------------------------------------------

/// 一个参数（PID + length + value）在线上占的字节数 = 4 + 4 字节对齐后的 value
/// 长度。value 超过 0xFFFC（length 字段能表示的最大 4 的倍数）时返回 0。
inline size_t ParameterSize(size_t value_len) noexcept;

/// 写一个参数：PID(2) + length(2) + value + 0 填充到 4 的倍数。length **含填充**
/// （§9.4.2.11：每个 PID 都从 4 字节边界开始，所以 length 恒为 4 的倍数）。
/// 返回写出的字节数；失败（out 空 / cap 不足 / value 空但 len 非 0 / len 过大）
/// 返回 0 且**一个字节都不写**。
inline size_t SerializeParameter(void* out, size_t cap, uint16_t pid, const void* value,
                                 size_t value_len, Endianness endian) noexcept;

/// ParseParameter 的结果。value 指向输入缓冲内部，生命周期由调用方保证；
/// next 是下一个参数的起点（= offset + 4 + 4 字节对齐后的 length）。
struct ParameterView {
    uint16_t pid = 0;
    uint16_t length = 0;  // 线上 length 原值（规范要求是 4 的倍数）
    const uint8_t* value = nullptr;
    size_t next = 0;
};

/// 从 ParameterList 的 offset 处读一个参数头；以下都返回 false 且不写 view：
/// 指针为空、offset 处不足 4 字节、length 指到列表外。不解释 PID。
inline bool ParseParameter(const void* list, size_t list_len, size_t offset, Endianness endian,
                           ParameterView* view) noexcept;

/// ParticipantProxy 的 ParameterList 字节数（含 PID_SENTINEL）；失败返回 0。
inline size_t SpdpParameterListSize(const ParticipantProxyData& proxy) noexcept;

/// 写 ParticipantProxy 的 ParameterList（含 sentinel）。返回字节数；失败返回 0
/// 且不写 out。endian 决定 PID / length / 数值的字节序（PL_CDR_LE → kLittle）。
inline size_t SerializeSpdpParameterList(void* out, size_t cap, const ParticipantProxyData& proxy,
                                         Endianness endian, const char** error = nullptr) noexcept;

/// 解析 ParticipantProxy 的 ParameterList。规则：
///   * 必须以 PID_SENTINEL 结束，否则拒绝（没有 sentinel = 截断）；
///   * 缺失的 PID 保留默认值（§9.6.2.2：「if a ParameterId is expected but not
///     present, the protocol will assume the default value」）；
///   * PID_PARTICIPANT_GUID 必须存在（它是 participant 的身份，也是 DATA 的 key）；
///   * 未知 PID：bit 0x4000（must-understand）置位则拒绝，否则跳过（表 9.6）；
///   * PID_PAD 与重复 PID 都跳过 / 后者覆盖前者（§9.4.2.11：重复 PID 表示
///     「同一字段的多个值」，本子集只保留最后一个 locator）。
/// 失败返回 false 且不写 proxy。
inline bool ParseSpdpParameterList(const void* in, size_t len, ParticipantProxyData* proxy,
                                   Endianness endian, const char** error = nullptr) noexcept;

/// [封装头][ParameterList] 的字节数；失败返回 0。
inline size_t SpdpPayloadSize(const ParticipantProxyData& proxy) noexcept;

/// 本子集能写出的最大 SPDP payload：封装头 4 + 固定参数 80 + 两个 locator 56 +
/// sentinel 4。新增字段时必须同步这个常量（SerializeSpdp 里有防御检查）。
inline constexpr size_t kMaxSpdpPayloadSize =
    Encapsulation::kSize + (8 + 8 + 20 + 12 + 8 + 8 + 8 + 8) + 2 * (4 + kLocatorSize) + 4;

/// 写 serializedPayload：4 字节封装头（PL_CDR_LE / PL_CDR_BE）+ ParameterList。
/// 返回字节数；失败返回 0 且不写 out。
inline size_t SerializeSpdpPayload(void* out, size_t cap, const ParticipantProxyData& proxy,
                                   Endianness endian, const char** error = nullptr) noexcept;

/// 解析 serializedPayload。封装必须是 PL_CDR_LE(0x0003) 或 PL_CDR_BE(0x0002)
/// （§10.3 表 10.1：发现内置端点只能用 PL_CDR），端序由 scheme 决定。
inline bool ParseSpdpPayload(const void* in, size_t len, ParticipantProxyData* proxy,
                             const char** error = nullptr) noexcept;

/// 一条完整 SPDP 帧（Header + DATA + payload）的字节数；失败返回 0。
inline size_t SpdpFrameSize(const ParticipantProxyData& proxy) noexcept;

/// 写一条完整的 SPDP 公告：Header + DATA(writerId = ENTITYID_SPDP_BUILTIN_
/// PARTICIPANT_WRITER, readerId = ENTITYID_UNKNOWN, D=1, E=1) + PL_CDR_LE 载荷。
/// sequence_number 是 SPDP writer 的 SN，每发一次加一（公告是普通 best-effort
/// DATA，重复发送同一条会把 SN 推进）。返回整帧字节数；失败返回 0 且不写 out。
inline size_t SerializeSpdp(void* out, size_t cap, const Header& header,
                            const ParticipantProxyData& proxy, uint64_t sequence_number,
                            const char** error = nullptr) noexcept;

/// 解析一条 SPDP 公告。writerId 必须是 ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER，
/// 载荷必须是 PL_CDR_LE / PL_CDR_BE 的 ParameterList。成功返回 true 并写满
/// header / proxy / sequence_number（后两个可传 nullptr）；失败返回 false 且
/// 不写输出。注意：底层 ParseData 只接受「Header + 恰好一个 DATA」，对端若先
/// 发 INFO_TS 会被拒绝（见 docs/76-rtps.md §9）。
inline bool ParseSpdp(const void* in, size_t len, Header* header, ParticipantProxyData* proxy,
                      uint64_t* sequence_number, const char** error = nullptr) noexcept;

// ---------------------------------------------------------------------------
// 封装头读写的便捷函数
// ---------------------------------------------------------------------------

/// 写 4 字节封装头，返回 4；out 为空或 cap < 4 返回 0（不写）。
inline size_t SerializeEncapsulation(void* out, size_t cap, const Encapsulation& enc) noexcept;

/// 读 4 字节封装头；len < 4 或指针为空返回 false（不写 out）。
/// 不校验 scheme：未知表示由上层决定是否接受。
inline bool ParseEncapsulation(const void* in, size_t len, Encapsulation* out) noexcept;

/// 写 [封装头][cdr 载荷]，返回 4 + cdr_len；失败返回 0（不写）。
/// 这是 CdrBridge 的裸 CDR 输出变成 serializedPayload 的那一步。
inline size_t SerializeEncapsulatedPayload(void* out, size_t cap, const Encapsulation& enc,
                                           const void* cdr, size_t cdr_len) noexcept;

/// 拆 [封装头][cdr 载荷]：enc / cdr / cdr_len 都可为空（不需要的输出跳过）。
/// payload_len < 4 或 payload 为空返回 false。cdr 指向输入内部，长度 = payload_len - 4
/// （可能包含对端补的 0，CDR 解码允许尾部多余字节）。
inline bool ParseEncapsulatedPayload(const void* payload, size_t payload_len, Encapsulation* enc,
                                     const void** cdr, size_t* cdr_len) noexcept;

// ---------------------------------------------------------------------------
// 实现
// ---------------------------------------------------------------------------

namespace detail {

inline void StoreU16(uint8_t* out, uint16_t value, Endianness endian) noexcept {
    if (endian == Endianness::kLittle) {
        out[0] = static_cast<uint8_t>(value & 0xFFu);
        out[1] = static_cast<uint8_t>((value >> 8) & 0xFFu);
    } else {
        out[0] = static_cast<uint8_t>((value >> 8) & 0xFFu);
        out[1] = static_cast<uint8_t>(value & 0xFFu);
    }
}

inline uint16_t LoadU16(const uint8_t* in, Endianness endian) noexcept {
    if (endian == Endianness::kLittle) {
        return static_cast<uint16_t>(static_cast<uint16_t>(in[0]) |
                                     (static_cast<uint16_t>(in[1]) << 8));
    }
    return static_cast<uint16_t>((static_cast<uint16_t>(in[0]) << 8) |
                                 static_cast<uint16_t>(in[1]));
}

inline void StoreU32(uint8_t* out, uint32_t value, Endianness endian) noexcept {
    for (size_t i = 0; i < 4; ++i) {
        const size_t shift = endian == Endianness::kLittle ? i * 8 : (3 - i) * 8;
        out[i] = static_cast<uint8_t>((value >> shift) & 0xFFu);
    }
}

inline uint32_t LoadU32(const uint8_t* in, Endianness endian) noexcept {
    uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
        const size_t shift = endian == Endianness::kLittle ? i * 8 : (3 - i) * 8;
        value |= static_cast<uint32_t>(in[i]) << shift;
    }
    return value;
}

inline void StoreU64(uint8_t* out, uint64_t value, Endianness endian) noexcept {
    for (size_t i = 0; i < 8; ++i) {
        const size_t shift = endian == Endianness::kLittle ? i * 8 : (7 - i) * 8;
        out[i] = static_cast<uint8_t>((value >> shift) & 0xFFu);
    }
}

inline uint64_t LoadU64(const uint8_t* in, Endianness endian) noexcept {
    uint64_t value = 0;
    for (size_t i = 0; i < 8; ++i) {
        const size_t shift = endian == Endianness::kLittle ? i * 8 : (7 - i) * 8;
        value |= static_cast<uint64_t>(in[i]) << shift;
    }
    return value;
}

/// EntityId_t 是 4 个不透明字节，端序无关：直接按 b0..b3 落盘 / 读回。
inline void StoreEntityId(uint8_t* out, uint32_t entity_id) noexcept {
    const std::array<uint8_t, kEntityIdSize> bytes = EntityIdBytes(entity_id);
    std::memcpy(out, bytes.data(), bytes.size());
}

inline uint32_t LoadEntityId(const uint8_t* in) noexcept {
    return (static_cast<uint32_t>(in[0]) << 24) | (static_cast<uint32_t>(in[1]) << 16) |
           (static_cast<uint32_t>(in[2]) << 8) | static_cast<uint32_t>(in[3]);
}

struct Layout {
    size_t payload_len = 0;  // 实际载荷（不含补齐）
    size_t padding = 0;      // 补齐到 4 的倍数的 0 字节数
    size_t serialized = 0;   // payload_len + padding
    size_t content = 0;      // DATA 子消息内容长度 = kDataFieldsSize + serialized
    size_t total = 0;        // 整帧长度 = kHeaderSize + kSubmessageHeaderSize + content
};

/// 校验 payload / payload_len 并要求尺寸不溢出；失败返回 false。
inline bool ComputeLayout(const void* payload, size_t payload_len, Layout* layout) noexcept {
    if (layout == nullptr) {
        return false;
    }
    if (payload == nullptr) {
        if (payload_len != 0) {
            return false;  // 指针为空却给了非零长度：调用方参数错误
        }
        payload_len = 0;
    }
    const size_t padding = (4 - (payload_len % 4)) % 4;
    if (payload_len > std::numeric_limits<size_t>::max() - padding) {
        return false;
    }
    const size_t serialized = payload_len + padding;
    if (serialized > std::numeric_limits<size_t>::max() - kDataFieldsSize) {
        return false;
    }
    const size_t content = kDataFieldsSize + serialized;
    if (content > std::numeric_limits<size_t>::max() - (kHeaderSize + kSubmessageHeaderSize)) {
        return false;
    }
    layout->payload_len = payload_len;
    layout->padding = padding;
    layout->serialized = serialized;
    layout->content = content;
    layout->total = kHeaderSize + kSubmessageHeaderSize + content;
    return true;
}

/// 4 字节对齐（§9.4.2.11：每个 Parameter 的 PID 都从 4 字节边界开始）。
constexpr size_t AlignUp4(size_t value) noexcept {
    return (value + 3u) & ~static_cast<size_t>(3u);
}

/// 只数长度、不落笔的 sink。与 ByteSink 走同一份编码代码，尺寸不会和字节走偏。
struct CountingSink {
    size_t total = 0;
    bool ok = true;

    void Bytes(const void* /*data*/, size_t len) noexcept {
        if (len > std::numeric_limits<size_t>::max() - total) {
            ok = false;
            return;
        }
        total += len;
    }
    void Zero(size_t len) noexcept { Bytes(nullptr, len); }
};

/// 真正写字节的 sink。cap 不够时置 ok=false；调用方都是「先算尺寸、再落笔」，
/// 所以不会出现写了一半个参数的状态。
struct ByteSink {
    uint8_t* out = nullptr;
    size_t cap = 0;
    size_t pos = 0;
    bool ok = true;

    void Bytes(const void* data, size_t len) noexcept {
        if (!ok || len == 0) {
            return;
        }
        if (data == nullptr || pos > cap || len > cap - pos) {
            ok = false;
            return;
        }
        std::memcpy(out + pos, data, len);
        pos += len;
    }
    void Zero(size_t len) noexcept {
        if (!ok || len == 0) {
            return;
        }
        if (pos > cap || len > cap - pos) {
            ok = false;
            return;
        }
        std::memset(out + pos, 0, len);
        pos += len;
    }
};

/// error 出参统一写成静态字符串；返回值分别是 0 / false。
inline size_t SpdpFail(const char** error, const char* reason) noexcept {
    if (error != nullptr) {
        *error = reason;
    }
    return 0;
}

inline bool SpdpFailBool(const char** error, const char* reason) noexcept {
    if (error != nullptr) {
        *error = reason;
    }
    return false;
}

template <class Sink>
inline void PutU16(Sink& sink, uint16_t value, Endianness endian) noexcept {
    uint8_t bytes[2];
    StoreU16(bytes, value, endian);
    sink.Bytes(bytes, sizeof(bytes));
}

/// 写一个参数：PID + length（= 4 字节对齐后的 value 长度）+ value + 0 填充。
template <class Sink>
inline void PutFixedParameter(Sink& sink, uint16_t pid, const void* value, size_t value_len,
                              Endianness endian) noexcept {
    const size_t padded = AlignUp4(value_len);
    PutU16(sink, pid, endian);
    PutU16(sink, static_cast<uint16_t>(padded), endian);
    sink.Bytes(value, value_len);
    sink.Zero(padded - value_len);
}

inline void StoreLocator(uint8_t* out, const Locator& locator, Endianness endian) noexcept {
    StoreU32(out, static_cast<uint32_t>(locator.kind), endian);
    StoreU32(out + 4, locator.port, endian);
    std::memcpy(out + 8, locator.address.data(), locator.address.size());
}

inline Locator LoadLocator(const uint8_t* in, Endianness endian) noexcept {
    Locator locator;
    locator.kind = static_cast<int32_t>(LoadU32(in, endian));
    locator.port = LoadU32(in + 4, endian);
    std::memcpy(locator.address.data(), in + 8, locator.address.size());
    return locator;
}

/// 写 ParticipantProxy 的 ParameterList（含 sentinel）。参数顺序固定，方便黄金
/// 字节对照：protocolVersion / vendorId / participantGuid / metatraffic 单播 /
/// default 单播 / leaseDuration / builtinEndpointSet / domainId /
/// [expectsInlineQos] / sentinel。
template <class Sink>
inline bool WriteSpdpParameters(Sink& sink, const ParticipantProxyData& proxy,
                                Endianness endian) noexcept {
    {
        const uint8_t value[2] = {proxy.protocol_version_major, proxy.protocol_version_minor};
        PutFixedParameter(sink, kPidProtocolVersion, value, sizeof(value), endian);
    }
    {
        const uint8_t value[2] = {proxy.vendor_id[0], proxy.vendor_id[1]};
        PutFixedParameter(sink, kPidVendorId, value, sizeof(value), endian);
    }
    {
        uint8_t value[12 + kEntityIdSize] = {};
        std::memcpy(value, proxy.guid_prefix.data(), proxy.guid_prefix.size());
        StoreEntityId(value + proxy.guid_prefix.size(), kEntityIdParticipant);
        PutFixedParameter(sink, kPidParticipantGuid, value, sizeof(value), endian);
    }
    if (proxy.metatraffic_unicast_locator.has_value()) {
        uint8_t value[kLocatorSize] = {};
        StoreLocator(value, *proxy.metatraffic_unicast_locator, endian);
        PutFixedParameter(sink, kPidMetatrafficUnicastLocator, value, sizeof(value), endian);
    }
    if (proxy.default_unicast_locator.has_value()) {
        uint8_t value[kLocatorSize] = {};
        StoreLocator(value, *proxy.default_unicast_locator, endian);
        PutFixedParameter(sink, kPidDefaultUnicastLocator, value, sizeof(value), endian);
    }
    {
        uint8_t value[8] = {};
        StoreU32(value, static_cast<uint32_t>(proxy.lease_duration.seconds), endian);
        StoreU32(value + 4, proxy.lease_duration.fraction, endian);
        PutFixedParameter(sink, kPidParticipantLeaseDuration, value, sizeof(value), endian);
    }
    {
        uint8_t value[4] = {};
        StoreU32(value, proxy.available_builtin_endpoints, endian);
        PutFixedParameter(sink, kPidBuiltinEndpointSet, value, sizeof(value), endian);
    }
    {
        uint8_t value[4] = {};
        StoreU32(value, proxy.domain_id, endian);
        PutFixedParameter(sink, kPidDomainId, value, sizeof(value), endian);
    }
    if (proxy.expects_inline_qos) {
        const uint8_t value[4] = {1, 0, 0, 0};
        PutFixedParameter(sink, kPidExpectsInlineQos, value, sizeof(value), endian);
    }
    PutU16(sink, kPidSentinel, endian);
    PutU16(sink, 0, endian);
    return sink.ok;
}

}  // namespace detail

inline size_t DataFrameSize(const DataSubmessage& data) noexcept {
    detail::Layout layout;
    if (!detail::ComputeLayout(data.payload, data.payload_len, &layout)) {
        return 0;
    }
    return layout.total;
}

inline size_t SerializeEncapsulation(void* out, size_t cap, const Encapsulation& enc) noexcept {
    if (out == nullptr || cap < Encapsulation::kSize) {
        return 0;
    }
    uint8_t* const p = static_cast<uint8_t*>(out);
    // identifier 与 options 都用大端：identifier 自己就是端序自描述，必须先于
    // 载荷被解释；options 与它同一套字节序（XTypes 1.3 §7.6.3.1.2）。
    p[0] = static_cast<uint8_t>((enc.scheme >> 8) & 0xFFu);
    p[1] = static_cast<uint8_t>(enc.scheme & 0xFFu);
    p[2] = static_cast<uint8_t>((enc.options >> 8) & 0xFFu);
    p[3] = static_cast<uint8_t>(enc.options & 0xFFu);
    return Encapsulation::kSize;
}

inline bool ParseEncapsulation(const void* in, size_t len, Encapsulation* out) noexcept {
    if (in == nullptr || out == nullptr || len < Encapsulation::kSize) {
        return false;
    }
    const uint8_t* const p = static_cast<const uint8_t*>(in);
    Encapsulation enc;
    enc.scheme =
        static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | static_cast<uint16_t>(p[1]));
    enc.options =
        static_cast<uint16_t>((static_cast<uint16_t>(p[2]) << 8) | static_cast<uint16_t>(p[3]));
    *out = enc;
    return true;
}

inline size_t SerializeEncapsulatedPayload(void* out, size_t cap, const Encapsulation& enc,
                                           const void* cdr, size_t cdr_len) noexcept {
    if (out == nullptr || (cdr == nullptr && cdr_len != 0)) {
        return 0;
    }
    if (cdr_len > std::numeric_limits<size_t>::max() - Encapsulation::kSize) {
        return 0;
    }
    const size_t total = Encapsulation::kSize + cdr_len;
    if (cap < total) {
        return 0;
    }
    uint8_t* const p = static_cast<uint8_t*>(out);
    if (SerializeEncapsulation(p, cap, enc) == 0) {
        return 0;
    }
    if (cdr_len != 0) {
        std::memcpy(p + Encapsulation::kSize, cdr, cdr_len);
    }
    return total;
}

inline bool ParseEncapsulatedPayload(const void* payload, size_t payload_len, Encapsulation* enc,
                                     const void** cdr, size_t* cdr_len) noexcept {
    if (payload == nullptr || payload_len < Encapsulation::kSize) {
        return false;
    }
    const uint8_t* const p = static_cast<const uint8_t*>(payload);
    Encapsulation enc_value;
    if (!ParseEncapsulation(p, payload_len, &enc_value)) {
        return false;
    }
    if (enc != nullptr) {
        *enc = enc_value;
    }
    if (cdr != nullptr) {
        *cdr = p + Encapsulation::kSize;
    }
    if (cdr_len != nullptr) {
        *cdr_len = payload_len - Encapsulation::kSize;
    }
    return true;
}

inline size_t SerializeData(void* out, size_t cap, const Header& header, const DataSubmessage& data,
                            const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    const auto fail = [error](const char* reason) -> size_t {
        if (error != nullptr) {
            *error = reason;
        }
        return 0;
    };

    if (out == nullptr) {
        return fail("RTPS: out 为空");
    }
    if (data.endian != Endianness::kLittle && data.endian != Endianness::kBig) {
        return fail("RTPS: DataSubmessage::endian 非法");
    }
    if (header.protocol_version_major != 2) {
        return fail("RTPS: 只写 protocolVersion.major == 2");
    }
    detail::Layout layout;
    if (!detail::ComputeLayout(data.payload, data.payload_len, &layout)) {
        return fail("RTPS: payload / payload_len 不自洽或尺寸溢出");
    }
    if (cap < layout.total) {
        return fail("RTPS: 输出缓冲不足");
    }

    uint8_t* const frame = static_cast<uint8_t*>(out);
    std::memcpy(frame, Header::kMagic, sizeof(Header::kMagic));
    frame[4] = header.protocol_version_major;
    frame[5] = header.protocol_version_minor;
    frame[6] = header.vendor_id[0];
    frame[7] = header.vendor_id[1];
    std::memcpy(frame + 8, header.guid_prefix.data(), header.guid_prefix.size());

    uint8_t* const sub = frame + kHeaderSize;
    uint8_t flags = data.endian == Endianness::kLittle ? 0x01u : 0x00u;
    if (layout.serialized != 0) {
        flags |= 0x04u;  // D
    }
    // §9.4.5.1.3：最后一条子消息的内容超过 65535 字节时写 0，由整帧长度定界。
    const uint16_t octets_to_next =
        layout.content > 0xFFFFu ? 0u : static_cast<uint16_t>(layout.content);
    sub[0] = kSubmessageIdData;
    sub[1] = flags;
    detail::StoreU16(sub + 2, octets_to_next, data.endian);
    detail::StoreU16(sub + 4, 0, data.endian);  // §9.4.5.3.2 extraFlags：本版本必须为 0
    detail::StoreU16(sub + 6, static_cast<uint16_t>(kDataInlineQosNone), data.endian);
    detail::StoreEntityId(sub + 8, data.reader_id);
    detail::StoreEntityId(sub + 12, data.writer_id);
    detail::StoreU64(sub + 16, data.sequence_number, data.endian);
    // 载荷从「子消息头 + 固定字段」之后开始：sub 指向子消息头，内容从 sub + 4 起。
    uint8_t* const payload_out = sub + kSubmessageHeaderSize + kDataFieldsSize;
    if (layout.payload_len != 0) {
        std::memcpy(payload_out, data.payload, layout.payload_len);
    }
    if (layout.padding != 0) {
        std::memset(payload_out + layout.payload_len, 0, layout.padding);
    }
    return layout.total;
}

inline bool ParseData(const void* in, size_t len, Header* header, DataSubmessage* data,
                      const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    const auto fail = [error](const char* reason) -> bool {
        if (error != nullptr) {
            *error = reason;
        }
        return false;
    };

    if (in == nullptr || header == nullptr || data == nullptr) {
        return fail("RTPS: 输入或输出指针为空");
    }
    if (len < kHeaderSize + kSubmessageHeaderSize) {
        return fail("RTPS: 连 Header + 子消息头都装不下（截断）");
    }
    const uint8_t* const frame = static_cast<const uint8_t*>(in);
    if (std::memcmp(frame, Header::kMagic, sizeof(Header::kMagic)) != 0) {
        return fail("RTPS: magic 不是 \"RTPS\"");
    }
    if (frame[4] != 2) {
        return fail("RTPS: protocolVersion.major 不是 2");
    }

    Header parsed_header;
    parsed_header.protocol_version_major = frame[4];
    parsed_header.protocol_version_minor = frame[5];
    parsed_header.vendor_id = {{frame[6], frame[7]}};
    std::memcpy(parsed_header.guid_prefix.data(), frame + 8, parsed_header.guid_prefix.size());

    const uint8_t* const sub = frame + kHeaderSize;
    if (sub[0] != kSubmessageIdData) {
        return fail("RTPS: 第一个子消息不是 DATA（本子集不支持其它子消息）");
    }
    const uint8_t flags = sub[1];
    const Endianness endian = (flags & 0x01u) != 0 ? Endianness::kLittle : Endianness::kBig;
    const bool has_inline_qos = (flags & 0x02u) != 0;
    const bool has_data = (flags & 0x04u) != 0;
    const bool has_key = (flags & 0x08u) != 0;
    if (has_inline_qos) {
        return fail("RTPS: DATA 带 inline QoS（Q=1），本子集不解析参数列表");
    }
    if (has_data && has_key) {
        return fail("RTPS: D=1 且 K=1 是规范禁止的组合");
    }
    if (has_key) {
        return fail("RTPS: key-only 载荷（K=1）不在本子集内");
    }

    // §9.4.5.1.3：内容长度，0 表示「本条是最后一条，延伸到 Message 末尾」。
    const size_t available = len - kHeaderSize - kSubmessageHeaderSize;
    const uint16_t declared = detail::LoadU16(sub + 2, endian);
    size_t content_len = 0;
    if (declared == 0) {
        content_len = available;
    } else {
        content_len = declared;
        if (content_len > available) {
            return fail("RTPS: 子消息声明长度超过帧剩余字节（截断）");
        }
        if (content_len != available) {
            return fail("RTPS: DATA 之后还有多余字节（本子集只接受单 DATA 帧）");
        }
    }
    if (content_len < kDataFieldsSize) {
        return fail("RTPS: DATA 内容短于固定字段（20 字节）");
    }

    // §9.4.5.3.2：extraFlags 在本版本必须全 0。
    if (detail::LoadU16(sub + 4, endian) != 0) {
        return fail("RTPS: extraFlags != 0（本版本未定义任何扩展位）");
    }
    // §9.4.5.3.3：从该字段之后一个字节到 inlineQos / 载荷起点的偏移；无 inline
    // QoS 时指向 payload，基线 16。要按对端给的值跳过未知的固定字段。
    const uint16_t octets_to_inline = detail::LoadU16(sub + 6, endian);
    if (octets_to_inline < kDataInlineQosNone) {
        return fail("RTPS: octetsToInlineQos < 16（会与 readerId 重叠）");
    }
    if ((octets_to_inline % 4u) != 0) {
        return fail("RTPS: octetsToInlineQos 不是 4 的倍数");
    }
    // 内容起点 + extraFlags/octetsToInlineQos 自身（4 B）+ 对端给的偏移。
    const size_t payload_offset = kDataPrefixSize + static_cast<size_t>(octets_to_inline);
    if (payload_offset > content_len) {
        return fail("RTPS: octetsToInlineQos 超出子消息内容");
    }
    const size_t payload_len = content_len - payload_offset;
    if (has_data && payload_len < Encapsulation::kSize) {
        return fail("RTPS: D=1 但载荷装不下 4 字节封装头");
    }
    if (!has_data && payload_len != 0) {
        return fail("RTPS: D=0 却带了载荷字节");
    }

    DataSubmessage parsed;
    parsed.reader_id = detail::LoadEntityId(sub + 8);
    parsed.writer_id = detail::LoadEntityId(sub + 12);
    parsed.sequence_number = detail::LoadU64(sub + 16, endian);
    // payload_offset 是相对子消息内容起点的偏移；sub 指向子消息头，所以要再加 4。
    parsed.payload =
        has_data ? static_cast<const void*>(sub + kSubmessageHeaderSize + payload_offset) : nullptr;
    parsed.payload_len = has_data ? payload_len : 0;
    parsed.endian = endian;

    *header = parsed_header;
    *data = parsed;
    return true;
}

// ---------------------------------------------------------------------------
// SPDP 的实现
// ---------------------------------------------------------------------------

inline size_t ParameterSize(size_t value_len) noexcept {
    // length 是 ushort 且必须是 4 的倍数：能表示的最大值是 0xFFFC。
    if (value_len > 0xFFFCu) {
        return 0;
    }
    return 4 + detail::AlignUp4(value_len);
}

inline size_t SerializeParameter(void* out, size_t cap, uint16_t pid, const void* value,
                                 size_t value_len, Endianness endian) noexcept {
    if (out == nullptr || (value == nullptr && value_len != 0)) {
        return 0;
    }
    const size_t total = ParameterSize(value_len);
    if (total == 0 || cap < total) {
        return 0;
    }
    detail::ByteSink sink;
    sink.out = static_cast<uint8_t*>(out);
    sink.cap = cap;
    detail::PutFixedParameter(sink, pid, value, value_len, endian);
    return sink.ok ? sink.pos : 0;
}

inline bool ParseParameter(const void* list, size_t list_len, size_t offset, Endianness endian,
                           ParameterView* view) noexcept {
    if (list == nullptr || view == nullptr || offset > list_len || list_len - offset < 4) {
        return false;
    }
    const uint8_t* const base = static_cast<const uint8_t*>(list);
    const uint16_t pid = detail::LoadU16(base + offset, endian);
    const uint16_t length = detail::LoadU16(base + offset + 2, endian);
    // 规范说 length 一定是 4 的倍数；这里仍向上取整，兼容把填充排除在 length
    // 之外的实现。规范输入上取整是恒等操作。
    const size_t padded = detail::AlignUp4(static_cast<size_t>(length));
    if (padded > list_len - offset - 4) {
        return false;
    }
    ParameterView parsed;
    parsed.pid = pid;
    parsed.length = length;
    parsed.value = base + offset + 4;
    parsed.next = offset + 4 + padded;
    *view = parsed;
    return true;
}

inline size_t SpdpParameterListSize(const ParticipantProxyData& proxy) noexcept {
    detail::CountingSink sink;
    if (!detail::WriteSpdpParameters(sink, proxy, Endianness::kLittle)) {
        return 0;
    }
    return sink.total;
}

inline size_t SerializeSpdpParameterList(void* out, size_t cap, const ParticipantProxyData& proxy,
                                         Endianness endian, const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    if (out == nullptr) {
        return detail::SpdpFail(error, "SPDP: out 为空");
    }
    const size_t total = SpdpParameterListSize(proxy);
    if (total == 0) {
        return detail::SpdpFail(error, "SPDP: 参数列表尺寸溢出");
    }
    if (cap < total) {
        return detail::SpdpFail(error, "SPDP: 输出缓冲不足");
    }
    detail::ByteSink sink;
    sink.out = static_cast<uint8_t*>(out);
    sink.cap = cap;
    if (!detail::WriteSpdpParameters(sink, proxy, endian) || !sink.ok || sink.pos != total) {
        return detail::SpdpFail(error, "SPDP: 参数列表编码失败");
    }
    return sink.pos;
}

inline bool ParseSpdpParameterList(const void* in, size_t len, ParticipantProxyData* proxy,
                                   Endianness endian, const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    if (in == nullptr || proxy == nullptr) {
        return detail::SpdpFailBool(error, "SPDP: 输入或输出为空");
    }
    const uint8_t* const base = static_cast<const uint8_t*>(in);
    ParticipantProxyData parsed;
    bool saw_guid = false;
    size_t offset = 0;
    while (true) {
        if (offset > len || len - offset < 4) {
            return detail::SpdpFailBool(error, "SPDP: 参数列表截断（缺少 PID_SENTINEL？）");
        }
        const uint16_t pid = detail::LoadU16(base + offset, endian);
        if (pid == kPidSentinel) {
            // sentinel 的 length 按规范忽略（Wireshark 解析器同样忽略）。它之后
            // 只允许 RTPS 层的 0 填充。
            for (size_t i = offset + 4; i < len; ++i) {
                if (base[i] != 0) {
                    return detail::SpdpFailBool(error, "SPDP: PID_SENTINEL 之后还有非 0 字节");
                }
            }
            break;
        }
        ParameterView view;
        if (!ParseParameter(base, len, offset, endian, &view)) {
            return detail::SpdpFailBool(error, "SPDP: 参数的 length 越界（截断或损坏）");
        }
        if (pid == kPidPad) {
            offset = view.next;
            continue;
        }
        switch (pid) {
            case kPidProtocolVersion:
                if (view.length < 2) {
                    return detail::SpdpFailBool(error, "SPDP: PID_PROTOCOL_VERSION 的 length < 2");
                }
                parsed.protocol_version_major = view.value[0];
                parsed.protocol_version_minor = view.value[1];
                break;
            case kPidVendorId:
                if (view.length < 2) {
                    return detail::SpdpFailBool(error, "SPDP: PID_VENDORID 的 length < 2");
                }
                parsed.vendor_id = {{view.value[0], view.value[1]}};
                break;
            case kPidParticipantGuid:
                if (view.length < 16) {
                    return detail::SpdpFailBool(error, "SPDP: PID_PARTICIPANT_GUID 的 length < 16");
                }
                // 后 4 字节是 EntityId。规范要求是 ENTITYID_PARTICIPANT；本实现
                // 只取前缀、不校验它（宽松，见 docs/76-rtps.md §10）。
                std::memcpy(parsed.guid_prefix.data(), view.value, parsed.guid_prefix.size());
                saw_guid = true;
                break;
            case kPidParticipantLeaseDuration:
                if (view.length < 8) {
                    return detail::SpdpFailBool(
                        error, "SPDP: PID_PARTICIPANT_LEASE_DURATION 的 length < 8");
                }
                parsed.lease_duration.seconds =
                    static_cast<int32_t>(detail::LoadU32(view.value, endian));
                parsed.lease_duration.fraction = detail::LoadU32(view.value + 4, endian);
                break;
            case kPidBuiltinEndpointSet:
                if (view.length < 4) {
                    return detail::SpdpFailBool(error,
                                                "SPDP: PID_BUILTIN_ENDPOINT_SET 的 length < 4");
                }
                parsed.available_builtin_endpoints = detail::LoadU32(view.value, endian);
                break;
            case kPidDomainId:
                if (view.length < 4) {
                    return detail::SpdpFailBool(error, "SPDP: PID_DOMAIN_ID 的 length < 4");
                }
                parsed.domain_id = detail::LoadU32(view.value, endian);
                break;
            case kPidExpectsInlineQos:
                if (view.length < 1) {
                    return detail::SpdpFailBool(error, "SPDP: PID_EXPECTS_INLINE_QOS 为空");
                }
                parsed.expects_inline_qos = view.value[0] != 0;
                break;
            case kPidMetatrafficUnicastLocator:
            case kPidDefaultUnicastLocator:
                if (view.length < kLocatorSize) {
                    return detail::SpdpFailBool(error, "SPDP: locator 参数的 length < 24");
                }
                if (pid == kPidMetatrafficUnicastLocator) {
                    parsed.metatraffic_unicast_locator = detail::LoadLocator(view.value, endian);
                } else {
                    parsed.default_unicast_locator = detail::LoadLocator(view.value, endian);
                }
                break;
            default:
                // §9.4.2.11 表 9.6：bit 0x4000 = 不认识就必须报错；否则跳过。
                if ((pid & kPidMustUnderstandFlag) != 0) {
                    return detail::SpdpFailBool(
                        error, "SPDP: 不认识的 must-understand 参数（PID 的 0x4000 位）");
                }
                break;
        }
        offset = view.next;
    }
    if (!saw_guid) {
        return detail::SpdpFailBool(error, "SPDP: 缺少 PID_PARTICIPANT_GUID");
    }
    *proxy = parsed;
    return true;
}

inline size_t SpdpPayloadSize(const ParticipantProxyData& proxy) noexcept {
    const size_t list_len = SpdpParameterListSize(proxy);
    if (list_len == 0) {
        return 0;
    }
    return Encapsulation::kSize + list_len;
}

inline size_t SerializeSpdpPayload(void* out, size_t cap, const ParticipantProxyData& proxy,
                                   Endianness endian, const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    if (out == nullptr) {
        return detail::SpdpFail(error, "SPDP: out 为空");
    }
    const size_t list_len = SpdpParameterListSize(proxy);
    if (list_len == 0) {
        return detail::SpdpFail(error, "SPDP: 参数列表尺寸溢出");
    }
    const size_t total = Encapsulation::kSize + list_len;
    if (cap < total) {
        return detail::SpdpFail(error, "SPDP: 输出缓冲不足");
    }
    Encapsulation enc;
    enc.scheme = endian == Endianness::kLittle ? Encapsulation::kPlCdrLe : Encapsulation::kPlCdrBe;
    enc.options = 0;
    if (SerializeEncapsulation(out, cap, enc) != Encapsulation::kSize) {
        return detail::SpdpFail(error, "SPDP: 封装头写入失败");
    }
    uint8_t* const body = static_cast<uint8_t*>(out) + Encapsulation::kSize;
    if (SerializeSpdpParameterList(body, cap - Encapsulation::kSize, proxy, endian, error) !=
        list_len) {
        return 0;  // error 已由 SerializeSpdpParameterList 设置
    }
    return total;
}

inline bool ParseSpdpPayload(const void* in, size_t len, ParticipantProxyData* proxy,
                             const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    Encapsulation enc;
    const void* body = nullptr;
    size_t body_len = 0;
    if (!ParseEncapsulatedPayload(in, len, &enc, &body, &body_len)) {
        return detail::SpdpFailBool(error, "SPDP: 载荷装不下 4 字节封装头");
    }
    Endianness endian = Endianness::kLittle;
    if (enc.scheme == Encapsulation::kPlCdrLe) {
        endian = Endianness::kLittle;
    } else if (enc.scheme == Encapsulation::kPlCdrBe) {
        endian = Endianness::kBig;
    } else {
        return detail::SpdpFailBool(error, "SPDP: 封装不是 PL_CDR_LE / PL_CDR_BE");
    }
    // representation_options 由发送方置 0、接收方忽略（§10.3），这里不检查。
    return ParseSpdpParameterList(body, body_len, proxy, endian, error);
}

inline size_t SpdpFrameSize(const ParticipantProxyData& proxy) noexcept {
    const size_t payload_len = SpdpPayloadSize(proxy);
    if (payload_len == 0) {
        return 0;
    }
    return kHeaderSize + kSubmessageHeaderSize + kDataFieldsSize + detail::AlignUp4(payload_len);
}

inline size_t SerializeSpdp(void* out, size_t cap, const Header& header,
                            const ParticipantProxyData& proxy, uint64_t sequence_number,
                            const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    if (out == nullptr) {
        return detail::SpdpFail(error, "SPDP: out 为空");
    }
    const size_t payload_len = SpdpPayloadSize(proxy);
    if (payload_len == 0) {
        return detail::SpdpFail(error, "SPDP: payload 尺寸溢出");
    }
    if (payload_len > kMaxSpdpPayloadSize) {
        return detail::SpdpFail(error, "SPDP: payload 超出内部缓冲（kMaxSpdpPayloadSize 未同步）");
    }
    uint8_t payload[kMaxSpdpPayloadSize] = {};
    if (SerializeSpdpPayload(payload, sizeof(payload), proxy, Endianness::kLittle, error) !=
        payload_len) {
        return 0;  // error 已由 SerializeSpdpPayload 设置
    }
    DataSubmessage data;
    data.reader_id = kEntityIdUnknown;
    data.writer_id = kEntityIdSpdpWriter;
    data.sequence_number = sequence_number;
    data.payload = payload;
    data.payload_len = payload_len;
    data.endian = Endianness::kLittle;
    return SerializeData(out, cap, header, data, error);
}

inline bool ParseSpdp(const void* in, size_t len, Header* header, ParticipantProxyData* proxy,
                      uint64_t* sequence_number, const char** error) noexcept {
    if (error != nullptr) {
        *error = nullptr;
    }
    if (in == nullptr || header == nullptr || proxy == nullptr) {
        return detail::SpdpFailBool(error, "SPDP: 输入或输出为空");
    }
    Header parsed_header;
    DataSubmessage data;
    if (!ParseData(in, len, &parsed_header, &data, error)) {
        return false;
    }
    if (data.writer_id != kEntityIdSpdpWriter) {
        return detail::SpdpFailBool(error,
                                    "SPDP: writerId 不是 ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER");
    }
    if (data.payload == nullptr || data.payload_len == 0) {
        return detail::SpdpFailBool(error, "SPDP: DATA 没有载荷");
    }
    ParticipantProxyData parsed_proxy;
    if (!ParseSpdpPayload(data.payload, data.payload_len, &parsed_proxy, error)) {
        return false;
    }
    *header = parsed_header;
    *proxy = parsed_proxy;
    if (sequence_number != nullptr) {
        *sequence_number = data.sequence_number;
    }
    return true;
}

}  // namespace rtps
}  // namespace keel
