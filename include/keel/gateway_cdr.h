// Keel 网关的 CDR 边界：把「通道里的零拷贝 POD」与「对端的 CDR 字节流」接起来。
//
// ---------------------------------------------------------------------------
// 为什么单独成文件，而不是塞进 Gateway
// ---------------------------------------------------------------------------
// 设计稿把 DDS 定位成**网关**而不是 transport（docs/01-architecture.md §12.2、
// docs/16-dependencies.md §8）：发现、线程池、QoS、CVE 面留在网关进程，核心进程
// 不链接 DDS。Gateway（gateway.h）因此只做路由、固定帧长和统计，**不理解类型**；
// cdr.h 只做 POD ↔ CDR 的编解码，**不理解通道**。两者之间的接缝此前是空的：
//
//   * Gateway 把整槽 payload_bytes 原样交给 IPeerTransport，类型转换被推给
//     transport 实现；
//   * cdr.h 的输入是一个裸 POD 指针，没人负责从通道取帧、把结果发布回通道；
//   * 于是“DDS 是网关”在代码里找不到一个可单测的落点。
//
// CdrBridge 就是这个落点：它持有**一个**类型的编译后 CDR 布局，一侧是 Keel
// 通道（Subscriber / Publisher），另一侧是裸 CDR 字节缓冲。它不依赖
// IPeerTransport，也不改变 Gateway 的类型无关性；一个网关进程可以选择
//
//   1. 直接用 CdrBridge 做“通道 ↔ 对端字节流”的转换（本文件覆盖的闭环），或
//   2. 继续用 Gateway 做多 topic 路由，把 cdr::Codec 放进 transport 实现
//      （docs/32-cdr.md §4.2 的配方）。
//
// 两条路共用同一套尺寸规则和失败语义；本文件的测试是那套规则的参考实现。
//
// ---------------------------------------------------------------------------
// 三个尺寸，必须分开记
// ---------------------------------------------------------------------------
// 下面三个量经常被混为一谈，实际**没有固定的相等关系**：
//
//   pod_bytes          = type->size                  （C++ 的 sizeof(T)，通道槽宽）
//   wire_bytes         = codec.encoded_size()        （CDR 载荷长度，含对齐填充）
//   max_payload_bytes  = 对端允许的最大一帧          （配置项，不含封装头）
//
// 关系（Create / Pump* 每次都会检查，不满足就计数拒绝，绝不截断）：
//
//   * pod_bytes == channel.payload_bytes —— 出方向的源通道、入方向的目标通道都
//     必须逐字节等于 type->size。通道宽了，多出来的字节没有类型，编码时只能
//     丢掉，属于静默截断；通道窄了，连一个 POD 都放不下。两者都拒绝。
//   * wire_bytes <= max_payload_bytes —— Create 时检查。这是对端帧上限。
//   * wire_bytes <= cap —— PumpOutbound 的出缓冲必须装得下整帧 CDR。
//   * wire_bytes <= len <= max_payload_bytes —— PumpInbound 接受的输入区间。
//     len 大于 wire_bytes 是允许的：固定帧长的网关会在尾部补 0，cdr::Decode
//     明确忽略尾部多余字节。len 小于 wire_bytes 是**截断**，计入 decode_errors。
//
// 特别注意：pod_bytes 与 wire_bytes **没有固定的大小关系**。
// {uint8_t a; uint64_t b;} 的 sizeof=16，XCDR1 也是 16，XCDR2 只有 12；
// {uint32_t tag; Inner inner;} 这种嵌套布局的 CDR 长度可以远小于 sizeof。
// 对常规 MakeTypeDesc 布局，CDR 通常 <= sizeof（尾部 ABI 填充不编码）；
// 但 TypeDesc 是通用描述表，手工描述 packed 布局时 CDR 也可能更大。
// 因此实现里没有任何 “wire == pod” 或 “wire < pod” 的假设。
//
// ---------------------------------------------------------------------------
// bool 的决策
// ---------------------------------------------------------------------------
// C++ 的 bool 是 1 字节，CDR 的 boolean 也是 1 字节，但合法值只有 0/1：
//
//   * 出方向：POD 槽位里 bool 字段的字节可能是任何值（例如别的写者直接 memcpy
//     了 0x7F）。cdr::Codec 的 kBool 操作把**任何非 0 字节规范化为 0x01**，
//     0 写成 0x00。所以线上永远只有 0/1，不会把对端的 bool 弄脏。
//   * 入方向：线上字节 0x00 → false，**任何非 0 字节 → true**；cdr.h 在写回
//     POD 时只写 0/1。即对端写 0x02/0xFF 这类不合规值时，桥选择“宽容解码 +
//     本地规范化”，而不是丢帧。理由：CDR 只规定 0/1，没有规定必须保留非法位
//     模式；把对端的表示 bug 变成静默丢帧，比把它读成 true 更危险。严格拒绝
//     需要按线格式扫描 bool 位置，而 TypeDesc 不暴露“计划”（Codec 的 op 序列
//     是私有实现），不属于本层能可靠做的事。
//   * verify_after_decode **不检查 bool 值**：它检查的是类型描述（fields /
//     offset / size / layout_hash），见下。
//
// ---------------------------------------------------------------------------
// 端序
// ---------------------------------------------------------------------------
// Keel 的 POD 恒为主机小端（idl.h 用 static_assert 钉死）；CDR 线格式由
// Config::endian 决定，kLittle / kBig 都支持。出方向把主机小端 POD 编成指定
// 端序，入方向把指定端序的字节解回主机小端；浮点按 IEEE-754 位模式整体反转，
// 由 cdr.h 负责。桥不做端序猜测：没有 DDS 封装头就没有可靠的自描述，两个方向
// 必须用同一份 Config；需要自动识别 CDR_BE/CDR_LE 时应在外层解析 4 字节
// Encapsulation Header（cdr::DecodeEncapsulated），本层只接收裸载荷。
//
// ---------------------------------------------------------------------------
// 失败语义（一条都不许静默）
// ---------------------------------------------------------------------------
// 每个事件都有专属计数器，且入 / 出方向还有 dropped 总数：
//
//   事件                                     计数
//   ---------------------------------------- -------------------------------
//   出：源通道 payload_bytes != type->size     size_mismatches（不消费帧）
//   出：cap < wire_bytes                       size_mismatches（不消费帧）
//   出：读到 kTorn（被写者覆盖）               outbound_dropped + torn_frames
//   出：codec.Encode 意外返回 0                outbound_dropped + encode_errors
//   入：in == nullptr 或 len == 0              inbound_dropped + decode_errors
//   入：len < wire_bytes（截断）               inbound_dropped + decode_errors
//   入：len > max_payload_bytes                inbound_dropped + size_mismatches
//   入：目标通道 payload_bytes != type->size   inbound_dropped + size_mismatches
//   入：codec.Decode 返回 false                inbound_dropped + decode_errors
//   入：verify_after_decode 且 Validate 失败   inbound_dropped + validate_errors
//   入：目标环满 / Publisher 失效              inbound_dropped + publish_drops
//
// 不变量：出方向**被 ReadNext 消费掉的帧**要么进 outbound_frames，要么进
// outbound_dropped；入方向**每次带非空输入的 PumpInbound** 要么进
// inbound_frames，要么进 inbound_dropped。size_mismatches 等是 dropped 的
// 原因细分，不是另一笔账。
//
// 布局错配（源通道宽度 != type->size）是部署期错误：桥**不读取、不丢帧**，
// 只计一次 size_mismatches 并把 healthy() 置 false；调用方修好通道后继续用
// （下一次宽度正确的调用会自动解除）或重建桥。这样既不会把帧悄悄扔掉，也不会
// 让同一个配置错误在轮询循环里刷爆计数器。
//
// ---------------------------------------------------------------------------
// verify_after_decode 到底校验什么
// ---------------------------------------------------------------------------
// idl::Validate 的输入是 TypeDesc，不是 POD 的字段值：它查越界、重叠、覆盖、
// 重名和 layout_hash。Create 已经强制校验过一次；打开 verify_after_decode 后，
// **每帧解码后再校验一次描述表**，用来抓“Create 之后有人改了字段表 / 描述被
// 复用成别的布局”这类生命周期错误。它不能替代取值域校验——TypeDesc 表达不了
// 值域，bool 的规范化如上所述由 cdr.h 完成。
//
// 这个检查是 O(字段数²) 的字符串比较；热路径可把它关掉（默认开，按任务书），
// 关掉后解码路径只剩 memcpy + 字节序翻转 + 发布。
//
// ---------------------------------------------------------------------------
// 线程与分配
// ---------------------------------------------------------------------------
// CdrBridge 与 Gateway 一样是**单线程对象**：stats / 缓冲 / 游标不共享。Codec
// 编译后只读，但本类没有为并发调用做同步。
// Create 之后 Pump* 不分配内存：POD 缓冲在 Create 时按 pod_bytes 一次分配，
// 输出直接写调用方的 out；每帧只有一次通道拷贝 + 一次 CDR 编 / 解码。
//
// 用法：
//
//   std::string error;
//   auto bridge = keel::CdrBridge::Create({{&kTickDesc, 4096}}, &error);
//   if (!bridge) { /* error 说明是尺寸、描述还是端序问题 */ }
//
//   std::byte wire[256];
//   const size_t n = bridge->PumpOutbound(src_sub, wire, sizeof(wire));
//   if (n != 0) peer.Send(wire, n);
//
//   if (bridge->PumpInbound(dst_pub, incoming.data(), incoming.size())) {
//       // 已按 type->size 发布到 dst_pub
//   }

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "keel/cdr.h"
#include "keel/channel.h"
#include "keel/gateway.h"
#include "keel/idl.h"

namespace keel {

/// 一个类型的 Keel 通道 ↔ 裸 CDR 载荷双向桥。
///
/// 生命周期：Create 成功后固定一个 TypeDesc 副本和一份编译后的 Codec；
/// TypeDesc::fields 指向的字段表仍由调用方持有，必须比本对象活得久（与
/// cdr::RegisterType 的约定相同）。Create 会立即 idl::Validate 一次，之后
/// verify_after_decode 打开时每帧再校验一次。
class CdrBridge {
public:
    struct Config {
        /// 线格式的类型描述。不能为空；Create 会复制结构体本身，字段表指针
        /// 仍由调用方持有。
        const idl::TypeDesc* type = nullptr;

        /// 对端允许的最大一帧 CDR 载荷字节数（不含 DDS 封装头 / 传输头）。
        /// 必须 >= codec.encoded_size()；0 表示未配置，Create 会拒绝。
        size_t max_payload_bytes = 0;

        /// CDR 线格式端序。主机是小端（idl.h 钉死），kBig 时逐值反转。
        cdr::Endianness endian = cdr::Endianness::kLittle;

        /// CDR 版本。kXcdr1 对齐上限 8，kXcdr2 上限 4；两者编码长度可能不同。
        cdr::Version version = cdr::Version::kXcdr1;

        /// 每帧解码后是否重新 idl::Validate 类型描述。它校验的是描述表而不是
        /// 字段值，见文件头。热路径可关。
        bool verify_after_decode = true;
    };

    /// 统计。所有字段都是单线程累加的绝对值。
    struct Stats {
        /// 成功编码并写入 out 的出方向帧数。
        uint64_t outbound_frames = 0;
        /// 成功解码并发布到目标通道的入方向帧数。
        uint64_t inbound_frames = 0;

        /// 入方向因截断 / 解码失败被拒绝的帧数（含 in == nullptr、len == 0）。
        uint64_t decode_errors = 0;
        /// 尺寸关系不成立被拒绝的次数：出方向源通道 / 入方向目标通道的宽度
        /// != type->size、出方向 cap < wire、入方向 len > max_payload_bytes。
        /// **不是** CDR 截断（那走 decode_errors）。
        uint64_t size_mismatches = 0;
        /// verify_after_decode 打开时 idl::Validate 失败的帧数。
        uint64_t validate_errors = 0;

        /// 成功写出的 CDR 字节数（wire bytes，不含封装头）。
        uint64_t bytes_out = 0;
        /// 成功接受的 CDR 输入字节数（按调用方给的 len 计，含对端尾部填充）。
        uint64_t bytes_in = 0;

        // ---- 下面是对账用的细分，和 Gateway 的 dropped 口径一致 ----
        /// 出方向已读但没能写出的帧（torn + 编码失败）。
        uint64_t outbound_dropped = 0;
        /// 入方向已收到但没能发布的帧（所有失败原因之和）。
        uint64_t inbound_dropped = 0;
        /// outbound_dropped 中因 kTorn（写到一半被覆盖）被跳过的帧。
        uint64_t torn_frames = 0;
        /// outbound_dropped 中 codec.Encode 返回 0 的帧（正常路径不应发生）。
        uint64_t encode_errors = 0;
        /// inbound_dropped 中目标环满 / Publisher 无效的帧。
        uint64_t publish_drops = 0;
    };

    /// 校验配置并编译 CDR 布局。失败返回 nullopt；error 非空时写入具体原因
    /// （成功时清空）。失败不留半初始化对象。
    static std::optional<CdrBridge> Create(const Config& cfg, std::string* error = nullptr) {
        CdrBridge bridge;
        if (!bridge.Init(cfg, error)) {
            return std::nullopt;
        }
        return bridge;
    }

    /// 默认构造的对象 valid() == false，所有 Pump* 立即返回 0/false。
    CdrBridge() = default;

    /// POD 与 CDR 的长度都来自同一份 TypeDesc；本类不做跨类型的复用。
    CdrBridge(const CdrBridge&) = default;
    CdrBridge& operator=(const CdrBridge&) = default;
    CdrBridge(CdrBridge&&) noexcept = default;
    CdrBridge& operator=(CdrBridge&&) noexcept = default;
    ~CdrBridge() = default;

    bool valid() const { return valid_; }

    /// 是否处于可工作状态：Create 成功，且最近一次出方向没有发现通道布局
    /// 错配。错配过一次后会保持 false，直到用宽度正确的 Subscriber 调用。
    bool healthy() const { return valid_ && !source_layout_mismatch_; }

    /// 通道槽宽，等于 type->size。
    size_t pod_bytes() const { return pod_bytes_; }

    /// CDR 载荷长度，等于 codec.encoded_size()。与 pod_bytes 无固定关系。
    size_t wire_bytes() const { return wire_bytes_; }

    /// 对端帧上限（配置值）。
    size_t max_payload_bytes() const { return max_payload_bytes_; }

    /// 实际使用的编码（包含版本与端序）。
    cdr::Encoding encoding() const { return codec_.encoding(); }

    /// Create 时复制的类型描述。fields 指针仍指向调用方的字段表。
    const idl::TypeDesc& type() const { return type_; }

    /// 最近一次 Create 失败的原因；成功后为空。运行期错误不写这里，走 stats。
    const std::string& error() const { return error_; }

    /// 出方向：从 src 读**一帧**，按配置编码进 out。
    ///
    /// 返回写入的字节数（恒等于 wire_bytes()）；0 表示本轮没有写出任何字节：
    /// 没有新帧、缓冲不够、通道布局错配或编码失败——具体原因看 stats()。
    /// 被 kTorn 跳过的帧会计数并继续尝试下一帧，避免一次覆盖就提前结束排空。
    /// 不分配内存，不阻塞。
    size_t PumpOutbound(Subscriber& src, std::byte* out, size_t cap) {
        if (!valid_ || out == nullptr || !src.valid()) {
            return 0;
        }
        if (cap < wire_bytes_) {
            ++stats_.size_mismatches;
            return 0;
        }

        // 通道宽度必须逐字节等于 type->size。宽了会丢掉未描述字节，窄了连
        // 一个 POD 都放不下；两种情况下都拒绝读取，不消费也不丢帧。
        if (src.payload_bytes() != pod_bytes_) {
            if (!source_layout_mismatch_) {
                source_layout_mismatch_ = true;
                ++stats_.size_mismatches;
            }
            return 0;
        }
        source_layout_mismatch_ = false;

        for (size_t attempt = 0; attempt < kMaxTornFramesPerPump; ++attempt) {
            const dp::ReadStatus status = src.ReadNext(pod_buf_.data(), pod_buf_.size());
            if (status == dp::ReadStatus::kEmpty) {
                return 0;
            }
            if (status == dp::ReadStatus::kTorn) {
                ++stats_.outbound_dropped;
                ++stats_.torn_frames;
                continue;
            }
            if (status != dp::ReadStatus::kOk) {
                // kTooSmall / kNotInitialized 是句柄或布局错误，继续循环只会
                // 空转。入口已经检查过宽度与 valid()，这里只可能是底层失效。
                return 0;
            }

            const size_t written = codec_.Encode(pod_buf_.data(), out, cap);
            if (written != wire_bytes_) {
                // 正常路径不可能发生：Create 已校验描述，入口已校验容量。
                // 仍然计数，绝不把半帧交给对端。
                ++stats_.outbound_dropped;
                ++stats_.encode_errors;
                return 0;
            }
            ++stats_.outbound_frames;
            stats_.bytes_out += written;
            return written;
        }
        return 0;
    }

    /// 入方向：把一段裸 CDR 载荷解码成 POD，发布到 dst。
    ///
    /// 返回 true 仅表示**已经发布**。任何失败都会落进 inbound_dropped 的某个
    /// 细分计数器，不会静默丢弃，也不会写半解码的 POD。
    ///
    /// 接受 len >= wire_bytes()（对端固定帧补 0 的情况）；len > max 或 len <
    /// wire 分别计 size_mismatches / decode_errors。
    bool PumpInbound(Publisher& dst, const std::byte* in, size_t len) {
        if (!valid_) {
            return false;
        }
        if (in == nullptr || len == 0) {
            ++stats_.inbound_dropped;
            ++stats_.decode_errors;
            return false;
        }
        if (!dst.valid()) {
            ++stats_.inbound_dropped;
            ++stats_.publish_drops;
            return false;
        }
        if (dst.payload_bytes() != pod_bytes_) {
            ++stats_.inbound_dropped;
            ++stats_.size_mismatches;
            return false;
        }
        if (len > max_payload_bytes_) {
            ++stats_.inbound_dropped;
            ++stats_.size_mismatches;
            return false;
        }
        if (len < wire_bytes_) {
            ++stats_.inbound_dropped;
            ++stats_.decode_errors;
            return false;
        }

        // Decode 只写描述表覆盖的字段，C++ padding 保持原值。发布前清零，
        // 保证：1) 不把上一帧的 padding 泄漏进共享内存；2) 同样的线格式输入
        // 产生逐字节相同的 POD（padding 全 0），便于测试和复现。
        std::memset(pod_buf_.data(), 0, pod_buf_.size());
        if (!codec_.Decode(in, len, pod_buf_.data())) {
            ++stats_.inbound_dropped;
            ++stats_.decode_errors;
            return false;
        }
        if (verify_after_decode_ && !idl::Validate(type_, &validate_error_)) {
            // 描述表在 Create 之后被改过，或字段表指针生命周期已结束。
            // 解码本身成功了，但不再信任这份布局描述。
            ++stats_.inbound_dropped;
            ++stats_.validate_errors;
            return false;
        }

        const dp::PublishStatus status = dst.PublishEx(pod_buf_.data(), pod_buf_.size());
        if (status != dp::PublishStatus::kOk) {
            ++stats_.inbound_dropped;
            ++stats_.publish_drops;
            return false;
        }
        ++stats_.inbound_frames;
        stats_.bytes_in += len;
        return true;
    }

    Stats stats() const { return stats_; }

    /// 统计汇总。格式与 Gateway::PrintStats 一致，便于同一套运维脚本采集。
    void PrintStats(std::FILE* out = stdout) const {
        if (out == nullptr) {
            out = stdout;
        }
        const char* type_name = type_.name != nullptr ? type_.name : "(none)";
        std::fprintf(out,
                     "cdr_bridge %s  pod_bytes=%llu wire_bytes=%llu max_payload_bytes=%llu "
                     "encoding=%s/%s state=%s\n",
                     type_name, static_cast<unsigned long long>(pod_bytes_),
                     static_cast<unsigned long long>(wire_bytes_),
                     static_cast<unsigned long long>(max_payload_bytes_),
                     endian_ == cdr::Endianness::kLittle ? "LE" : "BE",
                     version_ == cdr::Version::kXcdr1 ? "XCDR1" : "XCDR2",
                     healthy() ? "healthy" : (valid_ ? "layout_mismatch" : "invalid"));
        std::fprintf(out,
                     "  outbound_frames=%llu inbound_frames=%llu outbound_dropped=%llu "
                     "inbound_dropped=%llu\n",
                     static_cast<unsigned long long>(stats_.outbound_frames),
                     static_cast<unsigned long long>(stats_.inbound_frames),
                     static_cast<unsigned long long>(stats_.outbound_dropped),
                     static_cast<unsigned long long>(stats_.inbound_dropped));
        std::fprintf(out,
                     "  decode_errors=%llu size_mismatches=%llu validate_errors=%llu "
                     "torn_frames=%llu encode_errors=%llu publish_drops=%llu\n",
                     static_cast<unsigned long long>(stats_.decode_errors),
                     static_cast<unsigned long long>(stats_.size_mismatches),
                     static_cast<unsigned long long>(stats_.validate_errors),
                     static_cast<unsigned long long>(stats_.torn_frames),
                     static_cast<unsigned long long>(stats_.encode_errors),
                     static_cast<unsigned long long>(stats_.publish_drops));
        std::fprintf(out, "  bytes_out=%llu bytes_in=%llu\n",
                     static_cast<unsigned long long>(stats_.bytes_out),
                     static_cast<unsigned long long>(stats_.bytes_in));
    }

private:
    /// 一次 PumpOutbound 内最多跳过的 torn 帧数。防止写者持续超车时把一次
    /// 调用拖成无限循环；剩余帧留给下一轮。
    static constexpr size_t kMaxTornFramesPerPump = 4096;

    bool Fail(const std::string& message, std::string* error) {
        error_ = message;
        if (error != nullptr) {
            *error = error_;
        }
        return false;
    }

    bool Init(const Config& cfg, std::string* error) {
        valid_ = false;
        pod_bytes_ = 0;
        wire_bytes_ = 0;
        source_layout_mismatch_ = false;
        stats_ = Stats{};
        pod_buf_.clear();
        validate_error_.clear();
        error_.clear();
        max_payload_bytes_ = 0;
        endian_ = cdr::Endianness::kLittle;
        version_ = cdr::Version::kXcdr1;
        verify_after_decode_ = true;
        type_ = idl::TypeDesc{};

        if (cfg.type == nullptr) {
            return Fail("CdrBridge::Config::type 为空", error);
        }
        if (cfg.max_payload_bytes == 0) {
            return Fail("CdrBridge::Config::max_payload_bytes 为 0（未配置对端帧上限）", error);
        }
        if (cfg.endian != cdr::Endianness::kLittle && cfg.endian != cdr::Endianness::kBig) {
            return Fail("CdrBridge::Config::endian 是非法枚举值", error);
        }
        if (cfg.version != cdr::Version::kXcdr1 && cfg.version != cdr::Version::kXcdr2) {
            return Fail("CdrBridge::Config::version 是非法枚举值", error);
        }

        std::string detail;
        if (!idl::Validate(*cfg.type, &detail)) {
            return Fail("类型 '" + std::string(cfg.type->name != nullptr ? cfg.type->name : "?") +
                            "' 的描述非法：" + detail,
                        error);
        }

        const cdr::Encoding encoding{cfg.endian, cfg.version};
        cdr::Codec codec = cdr::Codec::Compile(*cfg.type, encoding, &detail);
        if (!codec.valid()) {
            return Fail("类型 '" + std::string(cfg.type->name) + "' 的 CDR 布局编译失败：" + detail,
                        error);
        }

        const size_t pod = static_cast<size_t>(cfg.type->size);
        const size_t wire = codec.encoded_size();
        if (wire == 0) {
            return Fail("类型 '" + std::string(cfg.type->name) + "' 的 CDR 编码长度为 0", error);
        }
        if (wire > cfg.max_payload_bytes) {
            return Fail("类型 '" + std::string(cfg.type->name) + "' 的 CDR 长度 " +
                            std::to_string(wire) +
                            " 超过 max_payload_bytes=" + std::to_string(cfg.max_payload_bytes),
                        error);
        }

        max_payload_bytes_ = cfg.max_payload_bytes;
        endian_ = cfg.endian;
        version_ = cfg.version;
        verify_after_decode_ = cfg.verify_after_decode;
        type_ = *cfg.type;
        codec_ = std::move(codec);
        pod_bytes_ = pod;
        wire_bytes_ = wire;
        pod_buf_.assign(pod_bytes_, std::byte{0});
        valid_ = true;
        error_.clear();
        if (error != nullptr) {
            error->clear();
        }
        return true;
    }

    size_t max_payload_bytes_ = 0;
    cdr::Endianness endian_ = cdr::Endianness::kLittle;
    cdr::Version version_ = cdr::Version::kXcdr1;
    bool verify_after_decode_ = true;
    idl::TypeDesc type_{};
    cdr::Codec codec_{};
    size_t pod_bytes_ = 0;
    size_t wire_bytes_ = 0;
    std::vector<std::byte> pod_buf_;
    std::string error_;
    std::string validate_error_;

    /// 出方向最近一次看到的布局是否错配。错配时不消费帧，只计一次；换成正确
    /// 宽度的 Subscriber 后自动解除。
    bool source_layout_mismatch_ = false;

    Stats stats_{};
    bool valid_ = false;
};

}  // namespace keel
