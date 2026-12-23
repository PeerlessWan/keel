// 数据面帧认证（include/keel/channel.h 的 auth 接线）：把 e2e_auth.h 的
// SipHash-2-4 标签接到 Publisher/Subscriber 的收发路径上。
//
// 背景：docs/38 的认证层做完了、12 个用例全过，但 channel.h / ports.h / gateway.h
// 都不知道它存在——产品上 F04（"知道 DataID 且重算 CRC"的伪造帧被接受）仍然开着。
// 本文件验的是**接线之后产品上还开着吗**，不是算法本身（算法已由 e2e_auth_test 覆盖）。
//
// 覆盖（与 docs/46-channel-auth.md 的 §3/§4/§5/§6 一一对应）：
//   1. mac64 / mac32 正常往返：写端 Seal、读端 Verify，载荷逐字节一致；
//      Borrow 走"原地验证"，载荷长度由帧头给出；
//   2. F04 伪造帧（DataID 正确 + CRC 合法 + 无密钥）→ 丢弃 + auth_rejections+1，
//      且载荷一个字节都不交付；剪贴别人合法标签的攻击同样被拒；
//   3. 无标签帧进认证通道 → 丢弃（fail-closed），绝不回退 kNone，也不推进交付；
//   4. auth: none → 段字节数、Publish/Read 行为与加认证之前逐字节一致
//      （零拷贝 Loan 仍可用、out_bytes 仍是整槽）；
//   5. 密钥错误 → 全丢 + 计数（不是静默超时），诊断文案直接指向"密钥不一致"；
//   6. 单向开启 = 全丢，但在 Open/Create 阶段就诊断出对端 auth 模式（三种方向）；
//   7. 性能：1 KB / 64 KB 的开/关对比 + "什么帧大小以下可以开"的判据；
//   8. 认证配置的 fail-closed 拒绝（缺钥/短钥/kNone 带钥/超长载荷）；
//   9. 部署层校验（E_AUTH_MODE_INVALID / E_AUTH_PAYLOAD_TOO_LARGE /
//      W_AUTH_MAC32_WEAK）与内存池核算（认证开销进预算）；
//  10. 与 E2E CRC 的关系：**开启认证后接收路径不再跑 Checker/CRC**——本文件用
//      "CRC 故意写坏但 MAC 合法"的帧被接受来钉住这个决策（docs/46 §5）；
//  11. Context::Build 的密钥注入（AuthKeyring）与缺钥拒绝
//      （E_CONTEXT_AUTH_KEY_MISSING）。
//
// 攻击者模型：测试里用 `Injector` 直接映射段 + 构造 dp::Ring 往环里写任意字节。
// 这等价于"能向总线注入帧"——数据面没有总线，能写段就是能注入帧的最强形态；
// 不这么做就只能测"自己的写端签的帧自己读得回来"，证明不了 F04。
//
// 每个用例用独立的通道名，避免 /dev/shm 段互相污染。退出码 0 表示全部通过。

#include "keel/channel.h"
#include "keel/context.h"
#include "keel/deployment.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

using keel::ChannelOptions;
using keel::Delivery;
using keel::Publisher;
using keel::Subscriber;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::e2e::AuthMode;

constexpr std::byte kSentinel{0xAA};
constexpr size_t kKeySize = keel::e2e::kAuthKeySize;

// ---------------------------------------------------------------- 通用工具

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return std::string("keel_auth_") + tag + "_" + std::to_string(tick) + "_" +
           std::to_string(counter);
}

/// 一把确定的 16 B 密钥（不同 seed 产生不同钥，用于"两端密钥不一致"）。
std::array<std::byte, kKeySize> MakeKey(uint8_t seed) {
    std::array<std::byte, kKeySize> key{};
    for (size_t i = 0; i < key.size(); ++i) {
        key[i] = static_cast<std::byte>(static_cast<uint8_t>(seed + 0x11u * (i + 1)));
    }
    return key;
}

ChannelOptions MakeOptions(const std::string& name, size_t payload_bytes, size_t depth,
                           size_t readers, Delivery delivery, AuthMode auth,
                           const std::byte* key = nullptr, size_t key_size = 0) {
    ChannelOptions options;
    options.name = name;
    options.payload_bytes = payload_bytes;
    options.depth = depth;
    options.max_subscribers = readers;
    options.delivery = delivery;
    options.lease_timeout_ns = 20ull * 1000 * 1000;  // 测试里不需要 200 ms 的租约
    options.auth = auth;
    options.auth_key = key;
    options.auth_key_size = key_size;
    return options;
}

/// 与 channel.h 的 `detail::SlotBytes` 同口径：认证帧的槽位 = 载荷 + e2e 头 + tag。
size_t SlotBytes(const ChannelOptions& options) {
    return options.payload_bytes + keel::detail::AuthFrameOverhead(options.auth);
}

void Fill(uint8_t* buffer, size_t len, uint8_t seed) {
    for (size_t i = 0; i < len; ++i) {
        buffer[i] = static_cast<uint8_t>(seed + i);
    }
}

/// 攻击者视图：直接映射已存在的段并构造一个 `dp::Ring`，可以往环里写**任意**
/// 字节（合法帧、伪造帧、无标签帧、长度字段被改过的帧）。
///
/// 它不持有任何密钥，也不走 Publisher::Publish 的认证路径——这正是 F04 的
/// 攻击者能力：知道线格式、能注入帧。
class Injector {
public:
    static std::optional<Injector> Open(const ChannelOptions& options) {
        const size_t slot = SlotBytes(options);
        auto segment = keel::pal::ShmSegment::Open(
            keel::detail::SegmentName(options.name),
            keel::dp::Ring::RequiredBytes(options.depth, slot,
                                          keel::dp::WithDebugReaders(options.max_subscribers)));
        if (!segment.has_value()) {
            return std::nullopt;
        }
        Injector injector;
        injector.segment_ = std::move(*segment);
        injector.ring_ = std::make_unique<keel::dp::Ring>(
            injector.segment_.data(), injector.segment_.size(), options.depth, slot,
            keel::dp::WithDebugReaders(options.max_subscribers), /*init=*/false);
        if (!injector.ring_->initialized()) {
            return std::nullopt;
        }
        return injector;
    }

    bool Publish(const void* data, size_t len) {
        return ring_->Publish(data, len, keel::dp::Overwrite::kAllow) == PublishStatus::kOk;
    }

private:
    keel::pal::ShmSegment segment_;
    std::unique_ptr<keel::dp::Ring> ring_;
};

// ---------------------------------------------------------------- 1. 正常往返

/// mac64：写端 Seal、读端 Verify，9 种载荷长度全部逐字节一致；Borrow 也能用。
void Mac64RoundTrip() {
    std::printf("Mac64RoundTrip\n");
    const auto key = MakeKey(0x21);
    const std::string name = UniqueName("mac64_rt");
    const ChannelOptions options =
        MakeOptions(name, 64, 8, 2, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());

    auto publisher = Publisher::Create(options);
    CHECK(publisher.has_value());
    if (!publisher.has_value()) {
        return;
    }
    auto subscriber = Subscriber::Open(options);
    CHECK(subscriber.has_value());
    if (!subscriber.has_value()) {
        return;
    }

    CHECK(publisher->auth_mode() == AuthMode::kMac64);
    CHECK(subscriber->auth_mode() == AuthMode::kMac64);
    CHECK(publisher->slot_bytes() == 64 + 12 + 8);
    CHECK(subscriber->slot_bytes() == 64 + 12 + 8);

    const size_t lengths[] = {0, 1, 2, 7, 8, 12, 13, 63, 64};
    uint64_t expected_accepted = 0;
    for (const size_t len : lengths) {
        uint8_t payload[64];
        Fill(payload, sizeof payload, static_cast<uint8_t>(0x30 + len));
        CHECK(publisher->Publish(payload, len) == true);

        uint8_t out[64 + 16];
        std::memset(out, static_cast<int>(kSentinel), sizeof out);
        size_t got = 999;
        uint64_t seq = 0;
        const ReadStatus status = subscriber->Read(out, 64, &seq, &got);
        CHECK(status == ReadStatus::kOk);
        CHECK(got == len);
        CHECK(std::memcmp(out, payload, len) == 0);
        // 认证通道只写"帧里声明的载荷长度"，多出来的字节保持调用方原值。
        CHECK(out[len] == static_cast<uint8_t>(kSentinel));
        ++expected_accepted;
    }
    CHECK(subscriber->auth_stats().accepted == expected_accepted);
    CHECK(subscriber->auth_rejections() == 0);

    // 零拷贝 Borrow：先原地验签，再把载荷指针交出来（长度来自帧头）。
    uint8_t payload[20];
    Fill(payload, sizeof payload, 0x77);
    CHECK(publisher->Publish(payload, sizeof payload) == true);
    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    CHECK(subscriber->Borrow(&borrowed, &borrowed_len) == ReadStatus::kOk);
    CHECK(borrowed != nullptr);
    CHECK(borrowed_len == sizeof payload);
    CHECK(borrowed != nullptr && std::memcmp(borrowed, payload, sizeof payload) == 0);
    subscriber->Release();
    CHECK(subscriber->auth_stats().accepted == expected_accepted + 1);

    // 写侧零拷贝在认证通道上**不支持**：标签必须覆盖最终字节，而 Loan 在 Commit
    // 时没有"写了多少载荷"的概念（docs/46 §6）。
    CHECK(!publisher->LoanSlot(16).has_value());
    Publisher::Loan loan;
    CHECK(publisher->LoanSlotEx(16, &loan) == keel::dp::LoanStatus::kInvalidArgument);
}

/// mac32：同一套路径，槽位少 4 B（认证模式参与段布局）。
void Mac32RoundTrip() {
    std::printf("Mac32RoundTrip\n");
    const auto key = MakeKey(0x31);
    const std::string name = UniqueName("mac32_rt");
    const ChannelOptions options =
        MakeOptions(name, 32, 4, 1, Delivery::kLatest, AuthMode::kMac32, key.data(), key.size());

    auto publisher = Publisher::Create(options);
    CHECK(publisher.has_value());
    auto subscriber = Subscriber::Open(options);
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }

    // mac32 与 mac64 的区别只在 tag 的字节数与布局上（4 vs 8）。
    CHECK(publisher->slot_bytes() == 32 + 12 + 4);
    CHECK(subscriber->slot_bytes() == 32 + 12 + 4);

    uint8_t payload[32];
    Fill(payload, sizeof payload, 0x40);
    CHECK(publisher->Publish(payload, sizeof payload));
    uint8_t out[32];
    size_t got = 0;
    CHECK(subscriber->Read(out, sizeof out, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == sizeof payload);
    CHECK(std::memcmp(out, payload, sizeof payload) == 0);

    // 同一份部署图、同一把钥，只把模式换成 mac64：段布局不同 → 打开失败。
    // （这是"模式参与段布局"的直接后果，见 OneWayEnableDiagnosis。）
    const ChannelOptions mac64 =
        MakeOptions(name, 32, 4, 1, Delivery::kLatest, AuthMode::kMac64, key.data(), key.size());
    std::string error;
    CHECK(!Subscriber::Open(mac64, &error).has_value());
    CHECK(Contains(error, "mac32"));
}

// ---------------------------------------------------------------- 2. F04 伪造帧

/// F04：攻击者知道 DataID、能重算 CRC、能注入帧，但**没有密钥**。
/// 旧防线（e2e::Checker）会接受；认证层必须丢弃、计数、且一个字节都不交付。
void ForgedFrameWithValidCrc() {
    std::printf("ForgedFrameWithValidCrc\n");
    const auto key = MakeKey(0x51);
    const std::string name = UniqueName("forged");
    const ChannelOptions options =
        MakeOptions(name, 64, 8, 1, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());

    auto publisher = Publisher::Create(options);
    auto subscriber = Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }

    // 先确认链路是通的（否则"被拒"可能只是通道坏了）。
    uint8_t good[16];
    Fill(good, sizeof good, 0x01);
    CHECK(publisher->Publish(good, sizeof good));
    uint8_t out[64];
    size_t got = 999;
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == sizeof good);

    auto injector = Injector::Open(options);
    CHECK(injector.has_value());
    if (!injector.has_value()) {
        return;
    }

    // 攻击者掌握的全部知识：通道名派生的 DataID + 线格式 + 下一个序号。
    const uint16_t data_id = keel::detail::AuthDataId(name);
    const uint32_t next_seq = 1;
    uint8_t evil[8];
    Fill(evil, sizeof evil, 0xC0);
    uint8_t forged[128];
    const size_t forged_len =
        keel::e2e::Seal(forged, sizeof forged, evil, sizeof evil, data_id, next_seq);
    CHECK(forged_len == 12 + sizeof evil);

    // 旧防线接受它 —— 这就是 F04 的"静默损坏：E2E 无认证"。
    const uint8_t* naive_payload = nullptr;
    size_t naive_len = 0;
    keel::e2e::Checker naive(data_id, next_seq);
    CHECK(naive.Verify(forged, forged_len, &naive_payload, &naive_len) == keel::e2e::Verdict::kOk);
    CHECK(naive_len == sizeof evil);

    // 注入 → 认证层拒绝：丢弃 + 计数 + 不交付。
    CHECK(injector->Publish(forged, forged_len));
    std::memset(out, static_cast<int>(kSentinel), sizeof out);
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kTorn);
    CHECK(got == 0);
    CHECK(subscriber->auth_rejections() == 1);
    CHECK(subscriber->auth_stats().rejected_bad_tag == 1);
    CHECK(subscriber->auth_stats().accepted == 1);     // 只有那帧真的
    CHECK(out[0] == static_cast<uint8_t>(kSentinel));  // 一个字节都没交付

    // 剪贴标签：用**真钥**签另一帧，把它的 8 B 标签贴到伪造帧尾部。
    // MAC 覆盖整帧（含 seq / data_id / length / payload），所以换帧必失败。
    uint8_t other_payload[16];
    Fill(other_payload, sizeof other_payload, 0xEE);
    uint8_t other[128];
    const size_t other_len = keel::e2e::Seal(other, sizeof other, other_payload,
                                             sizeof other_payload, data_id, next_seq);
    const keel::e2e::Authenticator signer =
        keel::e2e::Authenticator::Create(AuthMode::kMac64, key.data(), key.size());
    CHECK(signer.ok());
    CHECK(signer.Seal(other, other_len));
    std::memcpy(forged + forged_len, other + other_len, signer.TagSize());
    CHECK(injector->Publish(forged, forged_len + signer.TagSize()));
    std::memset(out, static_cast<int>(kSentinel), sizeof out);
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kTorn);
    CHECK(subscriber->auth_rejections() == 2);
    CHECK(out[0] == static_cast<uint8_t>(kSentinel));

    // 攻击帧不推进任何"已接受"计数，真实帧仍然照常工作。
    CHECK(publisher->Publish(good, sizeof good));
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == sizeof good);
    CHECK(subscriber->auth_stats().accepted == 2);
    std::printf("    forged_len=%zu rejected=%llu accepted=%llu\n", forged_len,
                static_cast<unsigned long long>(subscriber->auth_rejections()),
                static_cast<unsigned long long>(subscriber->auth_stats().accepted));
}

// ---------------------------------------------------------------- 3. 无标签帧

/// 声明了认证的通道收到**没有标签**的帧（对端没开认证 / 灰度降级）：
/// 必须丢弃 + 计数，**绝不回退 kNone 把载荷交出去**。
///
/// 为什么无标签帧落在 rejected_bad_tag：认证帧的长度由 e2e 头的 length 给出，
/// "没有标签"与"标签字段是垃圾"在长度上不可区分（那 8 个字节本来就在槽位里，
/// 只是内容不是合法标签）。区分它们需要额外元数据，而多一种可被伪造的元数据
/// 只会扩大攻击面——关键是两者都被拒。见 channel.h 的 AuthStats 注释。
void UntaggedFrameRejected() {
    std::printf("UntaggedFrameRejected\n");
    const auto key = MakeKey(0x61);
    const std::string name = UniqueName("untagged");
    const ChannelOptions options =
        MakeOptions(name, 64, 8, 1, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());

    auto publisher = Publisher::Create(options);
    auto subscriber = Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    auto injector = Injector::Open(options);
    CHECK(injector.has_value());
    if (!injector.has_value()) {
        return;
    }

    // 无标签帧：一帧完全合法的 e2e 帧（CRC 正确、DataID 正确），只是尾部没有 tag。
    const uint16_t data_id = keel::detail::AuthDataId(name);
    uint8_t payload[64];
    Fill(payload, sizeof payload, 0x5A);
    uint8_t untagged[128];
    const size_t untagged_len =
        keel::e2e::Seal(untagged, sizeof untagged, payload, sizeof payload, data_id, 0);
    CHECK(untagged_len == 12 + sizeof payload);
    // 另一套旧防线会把它当完美帧接受。
    const uint8_t* naive_payload = nullptr;
    size_t naive_len = 0;
    keel::e2e::Checker naive(data_id, 0);
    CHECK(naive.Verify(untagged, untagged_len, &naive_payload, &naive_len) ==
          keel::e2e::Verdict::kOk);

    CHECK(injector->Publish(untagged, untagged_len));
    uint8_t out[64];
    std::memset(out, static_cast<int>(kSentinel), sizeof out);
    size_t got = 999;
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kTorn);
    CHECK(got == 0);
    CHECK(subscriber->auth_stats().accepted == 0);
    CHECK(subscriber->auth_rejections() == 1);
    CHECK(subscriber->auth_stats().rejected_bad_tag == 1);
    // fail-closed 的关键断言：载荷**一个字节都没有**被交给调用方。
    for (size_t i = 0; i < sizeof out; ++i) {
        CHECK(out[i] == static_cast<uint8_t>(kSentinel));
    }
    // 此刻的计数形态就是"对端在发无标签帧"：accepted=0、只有 bad_tag。
    std::printf("    %s\n", keel::AuthDiagnosis(subscriber->auth_stats(), options.auth).c_str());

    // 同一个通道上真正签过名的帧照常交付：拒绝是"这一帧"，不是"整条通道坏了"。
    CHECK(publisher->Publish(payload, 16));
    std::memset(out, static_cast<int>(kSentinel), sizeof out);
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == 16);
    CHECK(std::memcmp(out, payload, 16) == 0);
    CHECK(subscriber->auth_stats().accepted == 1);
}

// ---------------------------------------------------------------- 4. none 逐字节一致

/// `auth: none` 必须与加认证之前**逐字节一致**：
///   - 槽位开销 0（段字节数就是老公式）；
///   - Read 交出的仍是整个槽位（`out_bytes == payload_bytes`）；
///   - 零拷贝 Loan 仍然可用；
///   - 没有认证密钥也能建起来（默认关闭）。
void NoneIsByteIdentical() {
    std::printf("NoneIsByteIdentical\n");
    // 两层（部署层 / 数据面）的认证开销必须一致，且 kNone 恰好为 0。
    CHECK(keel::detail::AuthFrameOverhead(AuthMode::kNone) == 0);
    CHECK(keel::detail::AuthFrameOverhead(AuthMode::kMac32) == 12 + 4);
    CHECK(keel::detail::AuthFrameOverhead(AuthMode::kMac64) == 12 + 8);
    CHECK(keel::deploy::AuthFrameOverhead(keel::deploy::AuthMode::kNone) == 0);
    CHECK(keel::deploy::AuthFrameOverhead(keel::deploy::AuthMode::kMac32) == 12 + 4);
    CHECK(keel::deploy::AuthFrameOverhead(keel::deploy::AuthMode::kMac64) == 12 + 8);
    CHECK(keel::deploy::kAuthMaxPayloadBytes == keel::e2e::kMaxPayloadSize);

    const std::string name = UniqueName("none");
    const ChannelOptions options = MakeOptions(name, 256, 8, 2, Delivery::kQueue, AuthMode::kNone);
    CHECK(keel::detail::SlotBytes(options) == options.payload_bytes);

    auto publisher = Publisher::Create(options);
    auto subscriber = Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    CHECK(publisher->auth_mode() == AuthMode::kNone);
    CHECK(subscriber->auth_rejections() == 0);

    // 段字节数就是老公式：没有 e2e 头、没有 tag、没有额外数组。
    auto segment = keel::pal::ShmSegment::Open(keel::detail::SegmentName(name),
                                               keel::dp::Ring::RequiredBytes(
                                                   8, 256, keel::dp::WithDebugReaders(2)));
    CHECK(segment.has_value());
    if (segment.has_value()) {
        const auto info = keel::dp::Ring::Inspect(segment->data(), segment->size());
        CHECK(info.valid);
        CHECK(info.slot_size == 256);
    }

    // 载荷逐字节一致；out_bytes 仍是整槽（与加认证之前完全一样）。
    uint8_t payload[256];
    Fill(payload, sizeof payload, 0x13);
    CHECK(publisher->Publish(payload, sizeof payload));
    uint8_t out[256];
    size_t got = 0;
    CHECK(subscriber->Read(out, sizeof out, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == sizeof out);
    CHECK(std::memcmp(out, payload, sizeof payload) == 0);

    // 定长 none 通道要求写满 payload_bytes；短写返回失败，槽位保持上一帧。
    CHECK(!publisher->Publish(nullptr, 0));
    CHECK(publisher->PublishEx(nullptr, 0) == PublishStatus::kPayloadShort);
    CHECK(subscriber->Read(out, sizeof out, nullptr, &got) == ReadStatus::kEmpty);

    // 零拷贝写：none 通道上仍然可用（认证通道上被拒，见 Mac64RoundTrip）。
    auto loan = publisher->LoanSlot(32);
    CHECK(loan.has_value());
    if (loan.has_value()) {
        CHECK(loan->capacity == 256);
        std::memcpy(loan->data, payload, 32);
        CHECK(publisher->Commit(*loan));
        CHECK(subscriber->Read(out, sizeof out, nullptr, &got) == ReadStatus::kOk);
        CHECK(got == sizeof out);
    }

    // 反向 fail-closed：auth=kNone 却给了 16 B 密钥 → 拒绝建（"以为在保护"）。
    const auto key = MakeKey(0x71);
    const ChannelOptions lying =
        MakeOptions(name, 256, 8, 2, Delivery::kQueue, AuthMode::kNone, key.data(), key.size());
    std::string error;
    CHECK(!Publisher::Create(lying, keel::RecoveryPolicy::kFailIfExists, &error).has_value());
    CHECK(Contains(error, "kNone"));
    CHECK(!Subscriber::Open(lying, &error).has_value());
    CHECK(Contains(error, "kNone"));
}

// ---------------------------------------------------------------- 5. 密钥错误

/// 两端密钥不同：布局对得上（Open 成功），但一帧也验不过。
/// 必须是"全丢 + 可计数 + 有明确诊断"，不是静默超时。
void WrongKeyAllDropped() {
    std::printf("WrongKeyAllDropped\n");
    const auto writer_key = MakeKey(0x81);
    const auto reader_key = MakeKey(0x82);
    const std::string name = UniqueName("wrongkey");
    const ChannelOptions writer_options = MakeOptions(
        name, 64, 8, 1, Delivery::kQueue, AuthMode::kMac64, writer_key.data(), writer_key.size());
    const ChannelOptions reader_options = MakeOptions(
        name, 64, 8, 1, Delivery::kQueue, AuthMode::kMac64, reader_key.data(), reader_key.size());

    auto publisher = Publisher::Create(writer_options);
    auto subscriber = Subscriber::Open(reader_options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());  // 密钥不同**不会**让 Open 失败：布局是一样的
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    CHECK(subscriber->auth_mode() == AuthMode::kMac64);

    constexpr size_t kFrames = 5;
    uint8_t payload[16];
    Fill(payload, sizeof payload, 0x90);
    for (size_t i = 0; i < kFrames; ++i) {
        CHECK(publisher->Publish(payload, sizeof payload));
        uint8_t out[64];
        std::memset(out, static_cast<int>(kSentinel), sizeof out);
        size_t got = 999;
        CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kTorn);
        CHECK(got == 0);
        CHECK(out[0] == static_cast<uint8_t>(kSentinel));
    }
    CHECK(subscriber->auth_stats().accepted == 0);
    CHECK(subscriber->auth_stats().rejected_bad_tag == kFrames);
    CHECK(subscriber->auth_rejections() == kFrames);

    const std::string diagnosis =
        keel::AuthDiagnosis(subscriber->auth_stats(), subscriber->auth_mode());
    CHECK(Contains(diagnosis, "密钥不一致"));
    CHECK(Contains(diagnosis, std::to_string(kFrames)));
    std::printf("    %s\n", diagnosis.c_str());

    // 换回写端的钥重开一个订阅者：同一段上的帧立刻全部通过（证明只差密钥）。
    // 先归还读槽：max_subscribers=1，不关掉旧订阅者就没有空槽位（这是既有的
    // 读者容量语义，不是认证的行为）。
    subscriber->Close();
    auto fixed = Subscriber::Open(writer_options);
    CHECK(fixed.has_value());
    if (fixed.has_value()) {
        // 新读者从 `latest_seq` 开始（AttachReader 的既有语义），所以再发一帧，
        // 它必须能读回来——证明同一段上"只差密钥"，不是通道坏了。
        CHECK(publisher->Publish(payload, sizeof payload));
        uint8_t out[64];
        size_t got = 0;
        CHECK(fixed->Read(out, 64, nullptr, &got) == ReadStatus::kOk);
        CHECK(got == sizeof payload);
        CHECK(std::memcmp(out, payload, sizeof payload) == 0);
        CHECK(fixed->auth_rejections() == 0);
    }
}

// ---------------------------------------------------------------- 6. 单向开启

/// 单向开启 = 全丢，但**必须在第一帧之前**就能诊断出来。
///
/// 手段：认证模式参与段布局（槽位 = payload + 12 + tag），所以两端模式不同时
/// `Subscriber::Open` / `Publisher::Create` 在段头校验处失败，并从对端段的槽位
/// 大小反推对端模式（`detail::InferPeerAuth`）。三个方向都覆盖。
void OneWayEnableDiagnosis() {
    std::printf("OneWayEnableDiagnosis\n");
    const auto key = MakeKey(0x91);

    // (a) 写端 none、读端 mac64：段比本端期望的小 → Open 直接失败 + 探测。
    {
        const std::string name = UniqueName("oneway_a");
        const ChannelOptions none_options =
            MakeOptions(name, 256, 8, 2, Delivery::kQueue, AuthMode::kNone);
        auto publisher = Publisher::Create(none_options);
        CHECK(publisher.has_value());
        if (publisher.has_value()) {
            uint8_t hello[256] = {};
            std::memcpy(hello, "hello", 5);
            CHECK(publisher->Publish(hello, sizeof hello));  // 写端完全正常：它不知道对端在丢帧
            const ChannelOptions auth_options = MakeOptions(
                name, 256, 8, 2, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());
            std::string error;
            auto subscriber = Subscriber::Open(auth_options, &error);
            CHECK(!subscriber.has_value());
            CHECK(Contains(error, "auth=none"));
            CHECK(Contains(error, "推断"));
            std::printf("    (a) %s\n", error.c_str());
        }
    }

    // (b) 写端 mac64、读端 none：段比本端期望的大 → 布局校验失败 + 探测。
    {
        const std::string name = UniqueName("oneway_b");
        const ChannelOptions auth_options = MakeOptions(name, 256, 8, 2, Delivery::kQueue,
                                                        AuthMode::kMac64, key.data(), key.size());
        auto publisher = Publisher::Create(auth_options);
        CHECK(publisher.has_value());
        if (publisher.has_value()) {
            const ChannelOptions none_options =
                MakeOptions(name, 256, 8, 2, Delivery::kQueue, AuthMode::kNone);
            std::string error;
            auto subscriber = Subscriber::Open(none_options, &error);
            CHECK(!subscriber.has_value());
            CHECK(Contains(error, "mac64"));
            CHECK(Contains(error, "推断"));
            std::printf("    (b) %s\n", error.c_str());
        }
    }

    // (c) 同名段已存在（写端 none）时用 mac64 去 Create：接管路径报同一件事。
    {
        const std::string name = UniqueName("oneway_c");
        const ChannelOptions none_options =
            MakeOptions(name, 256, 8, 2, Delivery::kQueue, AuthMode::kNone);
        auto publisher = Publisher::Create(none_options);
        CHECK(publisher.has_value());
        if (publisher.has_value()) {
            const ChannelOptions auth_options = MakeOptions(
                name, 256, 8, 2, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());
            std::string error;
            auto second =
                Publisher::Create(auth_options, keel::RecoveryPolicy::kReclaimDeadWriter, &error);
            CHECK(!second.has_value());
            CHECK(Contains(error, "auth=none"));
            std::printf("    (c) %s\n", error.c_str());
        }
    }

    // (d) 边界：密钥不同**不**是单向开启，布局一样、Open 成功——见 WrongKeyAllDropped。
    //     这里只确认"布局相同 ⇒ 不做 layout 诊断"。
    {
        const std::string name = UniqueName("oneway_d");
        const auto other_key = MakeKey(0x92);
        const ChannelOptions writer_options =
            MakeOptions(name, 64, 4, 1, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());
        const ChannelOptions reader_options = MakeOptions(
            name, 64, 4, 1, Delivery::kQueue, AuthMode::kMac64, other_key.data(), other_key.size());
        auto publisher = Publisher::Create(writer_options);
        CHECK(publisher.has_value());
        std::string error;
        auto subscriber = Subscriber::Open(reader_options, &error);
        CHECK(subscriber.has_value());  // 只能靠运行期计数发现（WrongKeyAllDropped）
        CHECK(error.empty());
    }
}

// ---------------------------------------------------------------- 7. 认证配置拒绝

void AuthConfigRejects() {
    std::printf("AuthConfigRejects\n");
    const auto key = MakeKey(0xA1);
    std::string error;

    // mac64 但没给密钥 / 密钥只有 15 B：装配期拒绝（fail-closed，绝不"无钥照跑"）。
    for (const size_t bad_size : {size_t{0}, size_t{1}, size_t{15}}) {
        const ChannelOptions bad = MakeOptions(UniqueName("badkey"), 64, 4, 1, Delivery::kQueue,
                                               AuthMode::kMac64, key.data(), bad_size);
        CHECK(!Publisher::Create(bad, keel::RecoveryPolicy::kFailIfExists, &error).has_value());
        CHECK(Contains(error, "16 B"));
        CHECK(!Subscriber::Open(bad, &error).has_value());
        CHECK(Contains(error, "16 B"));
    }
    // 空密钥指针（key_size 对但 key == nullptr）。
    {
        const ChannelOptions bad = MakeOptions(UniqueName("nullkey"), 64, 4, 1, Delivery::kQueue,
                                               AuthMode::kMac64, nullptr, key.size());
        CHECK(!Publisher::Create(bad, keel::RecoveryPolicy::kFailIfExists, &error).has_value());
    }
    // 超过 16 位长度上限（65535）的载荷在认证通道上建不出来。
    {
        const ChannelOptions bad =
            MakeOptions(UniqueName("bigpayload"), 65536, 4, 1, Delivery::kQueue, AuthMode::kMac64,
                        key.data(), key.size());
        CHECK(!Publisher::Create(bad, keel::RecoveryPolicy::kFailIfExists, &error).has_value());
        CHECK(Contains(error, "65535"));
        CHECK(!Subscriber::Open(bad, &error).has_value());
        CHECK(Contains(error, "65535"));
    }
    // 15 B 密钥不解锁任何东西，但 16 B 可以；17 B 只取前 16 B（与 e2e_auth 一致）。
    {
        std::array<std::byte, kKeySize + 1> longer{};
        std::memcpy(longer.data(), key.data(), key.size());
        longer[kKeySize] = std::byte{0x5C};
        const ChannelOptions ok = MakeOptions(UniqueName("longkey"), 64, 4, 1, Delivery::kQueue,
                                              AuthMode::kMac64, longer.data(), longer.size());
        CHECK(Publisher::Create(ok).has_value());
    }

    // ParseAuthKeyHex：合法 32 hex / 分隔符 / 0x 前缀 / 太短 / 非法字符。
    {
        std::array<std::byte, kKeySize> parsed{};
        CHECK(keel::ParseAuthKeyHex("000102030405060708090a0b0c0d0e0f", parsed.data()));
        CHECK(parsed[0] == std::byte{0x00});
        CHECK(parsed[15] == std::byte{0x0F});
        CHECK(keel::ParseAuthKeyHex("00:01:02:03:04:05:06:07:08:09:0a:0b:0c:0d:0e:0f",
                                    parsed.data()));
        CHECK(parsed[9] == std::byte{0x09});
        CHECK(keel::ParseAuthKeyHex("0x101112131415161718191a1b1c1d1e1f", parsed.data()));
        CHECK(parsed[0] == std::byte{0x10});
        std::array<std::byte, kKeySize> untouched{};
        std::memset(untouched.data(), 0x3C, untouched.size());
        CHECK(!keel::ParseAuthKeyHex("00010203", untouched.data()));
        CHECK(untouched[0] == std::byte{0x3C});  // 失败不改 out
        CHECK(!keel::ParseAuthKeyHex("000102030405060708090a0b0c0d0e0g", untouched.data()));
        CHECK(!keel::ParseAuthKeyHex("", untouched.data()));
    }

    // AuthKeyring：Set/Find/Describe/Clear；密钥本体不出现在诊断里。
    {
        keel::AuthKeyring keys;
        CHECK(keys.size() == 0);
        CHECK(!keys.Set("scan", nullptr, 16));
        CHECK(!keys.Set("", key.data(), key.size()));
        CHECK(keys.SetHex("scan", "000102030405060708090a0b0c0d0e0f"));
        CHECK(keys.size() == 1);
        size_t size = 0;
        const std::byte* found = keys.Find("scan", &size);
        CHECK(found != nullptr && size == kKeySize);
        CHECK(found != nullptr && found[0] == std::byte{0x00});
        CHECK(keys.Find("missing", &size) == nullptr && size == 0);
        CHECK(!Contains(keys.Describe(), "0001020304050607"));
        CHECK(Contains(keys.Describe(), "scan"));
        keys.Clear();
        CHECK(keys.size() == 0);
        CHECK(keys.Find("scan", &size) == nullptr);
    }

    // 部署层：非法枚举值不会被降级成 none。
    {
        CHECK(!keel::deploy::IsValidAuthMode(static_cast<keel::deploy::AuthMode>(9)));
        keel::deploy::AuthMode mode = keel::deploy::AuthMode::kMac32;
        CHECK(!keel::deploy::ParseAuthMode("mac128", &mode));
        CHECK(mode == keel::deploy::AuthMode::kMac32);  // 失败保持原值，绝不改成 none
        CHECK(keel::deploy::ParseAuthMode("none", &mode));
        CHECK(mode == keel::deploy::AuthMode::kNone);
    }
}

// ---------------------------------------------------------------- 8. 部署层校验

bool HasCode(const std::vector<keel::deploy::Diagnostic>& diagnostics, const std::string& code,
             bool error_level) {
    for (const auto& diagnostic : diagnostics) {
        const bool level_ok = error_level
                                  ? diagnostic.level == keel::deploy::Diagnostic::Level::kError
                                  : diagnostic.level == keel::deploy::Diagnostic::Level::kWarning;
        if (diagnostic.code == code && level_ok) {
            return true;
        }
    }
    return false;
}

void DeploymentValidation() {
    std::printf("DeploymentValidation\n");
    constexpr const char* kProcess = "ecu";

    keel::deploy::GraphSpec graph;
    keel::deploy::ComponentSpec source;
    source.name = "src";
    source.process = kProcess;
    source.outputs = {"bad_mode", "big", "weak", "plain"};
    graph.components.push_back(source);
    keel::deploy::ComponentSpec sink;
    sink.name = "sink";
    sink.process = kProcess;
    sink.inputs = {"bad_mode", "big", "weak", "plain"};
    graph.components.push_back(sink);

    keel::deploy::ChannelSpec bad_mode;
    bad_mode.name = "bad_mode";
    bad_mode.payload_bytes = 64;
    bad_mode.auth = static_cast<keel::deploy::AuthMode>(9);
    graph.channels.push_back(bad_mode);

    keel::deploy::ChannelSpec too_big;
    too_big.name = "big";
    too_big.payload_bytes = 70000;
    too_big.auth = keel::deploy::AuthMode::kMac32;
    graph.channels.push_back(too_big);

    keel::deploy::ChannelSpec weak;
    weak.name = "weak";
    weak.payload_bytes = 1024;
    weak.auth = keel::deploy::AuthMode::kMac32;
    graph.channels.push_back(weak);

    keel::deploy::ChannelSpec plain;
    plain.name = "plain";
    plain.payload_bytes = 70000;  // 不认证的通道没有 16 位长度限制
    graph.channels.push_back(plain);

    const auto diagnostics = keel::deploy::Validate(graph);
    CHECK(HasCode(diagnostics, "E_AUTH_MODE_INVALID", true));
    CHECK(HasCode(diagnostics, "E_AUTH_PAYLOAD_TOO_LARGE", true));
    CHECK(HasCode(diagnostics, "W_AUTH_MAC32_WEAK", false));
    // 只有"big"会因为 16 位长度报错；"plain" 同样是 70000 B 但没有认证，不该报。
    size_t too_large = 0;
    for (const auto& diagnostic : diagnostics) {
        if (diagnostic.code == "E_AUTH_PAYLOAD_TOO_LARGE") {
            ++too_large;
            CHECK(Contains(diagnostic.message, "\"big\""));
        }
    }
    CHECK(too_large == 1);
    std::printf("    %s", keel::deploy::Format(diagnostics).c_str());

    // 内存池核算：认证开销进预算（槽位 = payload + 12 + tag）。
    {
        keel::deploy::GraphSpec pool;
        keel::deploy::ComponentSpec writer;
        writer.name = "writer";
        writer.process = kProcess;
        writer.outputs = {"signed"};
        pool.components.push_back(writer);
        keel::deploy::ChannelSpec channel;
        channel.name = "signed";
        channel.payload_bytes = 1024;
        channel.history = 4;
        channel.subscribers = 2;
        channel.delivery = keel::deploy::Delivery::kQueue;
        channel.auth = keel::deploy::AuthMode::kMac64;
        pool.channels.push_back(channel);

        const size_t slot = 1024 + keel::deploy::AuthFrameOverhead(channel.auth);
        const size_t segment =
            keel::dp::Ring::RequiredBytes(4, slot, keel::dp::WithDebugReaders(2));
        const size_t without_auth =
            keel::dp::Ring::RequiredBytes(4, 1024, keel::dp::WithDebugReaders(2));
        CHECK(segment > without_auth);

        pool.process_pool_bytes[kProcess] = segment;
        CHECK(!HasCode(keel::deploy::Validate(pool), "E_POOL_TOO_SMALL", true));

        pool.process_pool_bytes[kProcess] = segment - 1;
        CHECK(HasCode(keel::deploy::Validate(pool), "E_POOL_TOO_SMALL", true));
        // 刚好按"不含认证开销"的旧口径给预算 → 现在不够了（这正是误差的来源）。
        pool.process_pool_bytes[kProcess] = without_auth;
        CHECK(HasCode(keel::deploy::Validate(pool), "E_POOL_TOO_SMALL", true));
    }
}

// ---------------------------------------------------------------- 9. Context 注入

keel::deploy::GraphSpec MakeAuthGraph(const std::string& channel_name) {
    keel::deploy::GraphSpec graph;
    keel::deploy::ComponentSpec source;
    source.name = "src";
    source.process = "ecu";
    source.outputs = {channel_name};
    graph.components.push_back(source);
    keel::deploy::ComponentSpec sink;
    sink.name = "sink";
    sink.process = "ecu";
    sink.inputs = {channel_name};
    graph.components.push_back(sink);

    keel::deploy::ChannelSpec channel;
    channel.name = channel_name;
    channel.payload_bytes = 32;
    channel.history = 2;
    channel.subscribers = 1;
    channel.delivery = keel::deploy::Delivery::kQueue;
    channel.auth = keel::deploy::AuthMode::kMac64;
    graph.channels.push_back(channel);
    return graph;
}

void ContextInjection() {
    std::printf("ContextInjection\n");
    const std::string channel_name = UniqueName("ctx");
    const keel::deploy::GraphSpec graph = MakeAuthGraph(channel_name);

    // 没有注入密钥：Build 必须失败，并指名 E_CONTEXT_AUTH_KEY_MISSING。
    {
        std::string error;
        auto context = keel::Context::Build(graph, "ecu", &error);
        CHECK(!context.has_value());
        CHECK(Contains(error, "E_CONTEXT_AUTH_KEY_MISSING"));
        CHECK(Contains(error, channel_name));
    }

    // 注入密钥：Build 成功，Publish/Read 走认证路径。
    keel::AuthKeyring keys;
    CHECK(keys.SetHex(channel_name, "0f0e0d0c0b0a09080706050403020100"));
    keel::ContextOptions context_options;
    context_options.auth_keys = &keys;

    std::string error;
    auto context = keel::Context::Build(graph, "ecu", context_options, &error);
    CHECK(context.has_value());
    if (!context.has_value()) {
        std::printf("    build error: %s\n", error.c_str());
        return;
    }
    keel::ComponentContext* source = context->For("src");
    keel::ComponentContext* sink = context->For("sink");
    CHECK(source != nullptr);
    CHECK(sink != nullptr);
    if (source == nullptr || sink == nullptr) {
        return;
    }
    Publisher* publisher = source->Publish(channel_name.c_str());
    Subscriber* subscriber = sink->Subscribe(channel_name.c_str());
    CHECK(publisher != nullptr);
    CHECK(subscriber != nullptr);
    if (publisher == nullptr || subscriber == nullptr) {
        return;
    }
    CHECK(publisher->auth_mode() == AuthMode::kMac64);
    CHECK(subscriber->auth_mode() == AuthMode::kMac64);

    uint8_t payload[32];
    Fill(payload, sizeof payload, 0x22);
    CHECK(publisher->Publish(payload, sizeof payload));
    uint8_t out[32];
    size_t got = 0;
    CHECK(subscriber->Read(out, sizeof out, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == sizeof payload);
    CHECK(std::memcmp(out, payload, sizeof payload) == 0);

    // 部署推导：auth 与密钥都从"图 + keyring"来，不重复声明。
    const keel::ChannelOptions derived = keel::ChannelOptionsFrom(graph.channels[0], &keys);
    CHECK(derived.auth == AuthMode::kMac64);
    CHECK(derived.auth_key != nullptr);
    CHECK(derived.auth_key_size == kKeySize);
    const keel::ChannelOptions bare = keel::ChannelOptionsFrom(graph.channels[0]);
    CHECK(bare.auth == AuthMode::kMac64);
    CHECK(bare.auth_key == nullptr);  // 没 keyring 就留空 → Create/Open fail-closed
}

// ---------------------------------------------------------------- 10. 与 CRC 的关系

/// 决策（docs/46 §5）：MAC 覆盖整帧（含 CRC 字段），所以**开了认证就不再跑
/// e2e::Checker/CRC**。这个用例用"CRC 故意写坏、但 MAC 合法"的帧来钉住它：
///   - 旧防线（Checker）会报 kBadCrc；
///   - 认证通道接受并交付。
/// 发送侧的 CRC 仍然写（帧保持是合法 e2e 帧，便于抓包/离线工具），但不重复校验。
void CrcNotRecheckedWhenMacCoversIt() {
    std::printf("CrcNotRecheckedWhenMacCoversIt\n");
    const auto key = MakeKey(0xB1);
    const std::string name = UniqueName("crc");
    const ChannelOptions options =
        MakeOptions(name, 64, 8, 1, Delivery::kQueue, AuthMode::kMac64, key.data(), key.size());
    auto publisher = Publisher::Create(options);
    auto subscriber = Subscriber::Open(options);
    auto injector = Injector::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    CHECK(injector.has_value());
    if (!publisher.has_value() || !subscriber.has_value() || !injector.has_value()) {
        return;
    }

    const uint16_t data_id = keel::detail::AuthDataId(name);
    uint8_t payload[16];
    Fill(payload, sizeof payload, 0x44);
    uint8_t frame[128];
    const size_t frame_len = keel::e2e::Seal(frame, sizeof frame, payload, sizeof payload, data_id,
                                             /*seq=*/0);
    CHECK(frame_len == 12 + sizeof payload);

    // 篡改载荷、**不修 CRC**，再用真钥重算 MAC（攻击者做不到；这里模拟"持钥方
    // 的写端自己出了 bug"或"上游 CRC 算错"）。
    frame[keel::e2e::kHeaderSize + 3] ^= 0x01;
    const keel::e2e::Authenticator signer =
        keel::e2e::Authenticator::Create(AuthMode::kMac64, key.data(), key.size());
    CHECK(signer.ok());
    CHECK(signer.Seal(frame, frame_len));

    // 旧防线：CRC 不符 → kBadCrc。
    const uint8_t* naive_payload = nullptr;
    size_t naive_len = 0;
    keel::e2e::Checker checker(data_id, 0);
    CHECK(checker.Verify(frame, frame_len, &naive_payload, &naive_len) ==
          keel::e2e::Verdict::kBadCrc);

    // 认证通道：MAC 合法 → 接受（不重算 CRC）。这就是"MAC 已经覆盖了 CRC 覆盖的
    // 每一个字节"的直接后果，也是性能决策的依据：读端不付第二次 CRC 的钱。
    CHECK(injector->Publish(frame, frame_len + signer.TagSize()));
    uint8_t out[64];
    size_t got = 0;
    CHECK(subscriber->Read(out, 64, nullptr, &got) == ReadStatus::kOk);
    CHECK(got == sizeof payload);
    // 交付的是"被改了 1 位"的载荷：前 3 字节与第 4 字节之后都没变，第 4 字节翻转。
    CHECK(std::memcmp(out, payload, 3) == 0);
    CHECK(out[3] == static_cast<uint8_t>(payload[3] ^ 0x01));
    CHECK(std::memcmp(out + 4, payload + 4, sizeof(payload) - 4) == 0);
    CHECK(subscriber->auth_rejections() == 0);
}

// ---------------------------------------------------------------- 11. 性能

struct PerfNumbers {
    double none_ns = 0.0;
    double mac_ns = 0.0;
};

/// 端到端（Publish + Read）每帧耗时：同一进程、同一条环、热缓存、单线程。
/// 取 3 次试验的最小值（共享 CI 上最小值比平均值稳）。
double MeasureRoundTrip(size_t payload_bytes, AuthMode mode, const std::byte* key, size_t frames) {
    // kNone **不能**带密钥（Authenticator::Create 会拒绝），认证模式必须带。
    const std::byte* effective_key = mode == AuthMode::kNone ? nullptr : key;
    const size_t effective_key_size = mode == AuthMode::kNone ? 0 : kKeySize;
    const ChannelOptions options =
        MakeOptions(UniqueName("perf"), payload_bytes, 8, 1, Delivery::kQueue, mode, effective_key,
                    effective_key_size);
    auto publisher = Publisher::Create(options);
    auto subscriber = Subscriber::Open(options);
    if (!publisher.has_value() || !subscriber.has_value()) {
        return 0.0;
    }
    std::vector<uint8_t> payload(payload_bytes, 0x5A);
    std::vector<uint8_t> out(payload_bytes, 0);
    uint64_t checksum = 0;

    // 预热：把页、段、缓存都摸热。
    for (size_t i = 0; i < 64; ++i) {
        publisher->Publish(payload.data(), payload.size());
        size_t got = 0;
        if (subscriber->Read(out.data(), out.size(), nullptr, &got) == ReadStatus::kOk) {
            checksum += out[0];
        }
    }

    double best = 0.0;
    for (int trial = 0; trial < 3; ++trial) {
        const auto start = std::chrono::steady_clock::now();
        for (size_t i = 0; i < frames; ++i) {
            payload[0] = static_cast<uint8_t>(i);
            publisher->Publish(payload.data(), payload.size());
            size_t got = 0;
            if (subscriber->Read(out.data(), out.size(), nullptr, &got) == ReadStatus::kOk) {
                checksum += out[0];
            }
        }
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        const double ns = elapsed * 1e9 / static_cast<double>(frames);
        if (best == 0.0 || ns < best) {
            best = ns;
        }
    }
    if (checksum == 0xFFFFFFFFull) {  // 防止编译器把整段循环优化掉
        std::printf("    (checksum sink)\n");
    }
    return best;
}

void PerformanceOverhead() {
    std::printf("PerformanceOverhead\n");
    const auto key = MakeKey(0xC1);
    // 65535 而不是 65536：认证帧的 length 字段是 16 位，单帧上限就是 65535 B。
    const size_t sizes[] = {1024, 65535};
    const size_t frames[] = {20000, 512};
    PerfNumbers numbers[2];

    for (size_t i = 0; i < 2; ++i) {
        numbers[i].none_ns = MeasureRoundTrip(sizes[i], AuthMode::kNone, nullptr, frames[i]);
        numbers[i].mac_ns = MeasureRoundTrip(sizes[i], AuthMode::kMac64, key.data(), frames[i]);
        const double delta = numbers[i].mac_ns - numbers[i].none_ns;
        const double ratio =
            numbers[i].none_ns > 0.0 ? numbers[i].mac_ns / numbers[i].none_ns : 0.0;
        std::printf("    %6zu B: none %9.1f ns/frame   mac64 %9.1f ns/frame   (+%.1f ns, %.1fx)\n",
                    sizes[i], numbers[i].none_ns, numbers[i].mac_ns, delta, ratio);
    }

    // 判据：认证的每帧开销 ≈ a + b·L（固定开销 + 每字节）。用两个实测点拟合。
    const double delta_small = numbers[0].mac_ns - numbers[0].none_ns;
    const double delta_large = numbers[1].mac_ns - numbers[1].none_ns;
    const double bytes_small = static_cast<double>(sizes[0]);
    const double bytes_large = static_cast<double>(sizes[1]);
    const double b = (delta_large - delta_small) / (bytes_large - bytes_small);
    const double a = delta_small - b * bytes_small;
    std::printf("    模型：auth 每帧 ≈ %.0f ns + %.3f ns/B（%.2f GB/s 的每字节成本）\n",
                a < 0.0 ? 0.0 : a, b, b > 0.0 ? 1.0 / b : 0.0);

    // 判据（1% 单核预算 = 0.01 s / R）：delta(L) <= 0.01*1e9/R ⇒ L <= (预算 - a)/b。
    const double rates[] = {100.0, 1000.0, 10000.0};
    for (const double rate : rates) {
        const double budget_ns = 0.01 * 1e9 / rate;  // 每帧可用的认证预算（1% 单核）
        double max_bytes = b > 0.0 ? (budget_ns - (a > 0.0 ? a : 0.0)) / b : 0.0;
        if (max_bytes < 0.0) {
            max_bytes = 0.0;
        }
        if (max_bytes > static_cast<double>(keel::e2e::kMaxPayloadSize)) {
            max_bytes = static_cast<double>(keel::e2e::kMaxPayloadSize);
        }
        std::printf("    判据：R=%6.0f Hz、预算 1%% 单核（%.0f ns/帧）→ 载荷 <= %.0f B\n", rate,
                    budget_ns, max_bytes);
    }
    std::printf(
        "    注：认证帧的 16 位 length 把单帧上限定在 %zu B，所以判据只在 <=64 KB 内"
        "有意义；10 kHz 控制环的安全区是 1 KB 量级（见 docs/46 §6）\n",
        keel::e2e::kMaxPayloadSize);

    // 只做"灾难性回归"守卫（共享 CI 的绝对时间不可比）：64 KB 比 1 KB 贵、
    // 1 KB 单帧认证开销 < 100 µs、64 KB < 5 ms。
    CHECK(delta_large > delta_small);
    CHECK(delta_small < 100000.0);
    CHECK(delta_large < 5000000.0);
    CHECK(numbers[0].mac_ns > numbers[0].none_ns);  // 开认证一定更贵：不假装免费
}

}  // namespace

int main() {
    std::printf("keel channel_auth_test\n");
    Mac64RoundTrip();
    Mac32RoundTrip();
    ForgedFrameWithValidCrc();
    UntaggedFrameRejected();
    NoneIsByteIdentical();
    WrongKeyAllDropped();
    OneWayEnableDiagnosis();
    AuthConfigRejects();
    DeploymentValidation();
    ContextInjection();
    CrcNotRecheckedWhenMacCoversIt();
    PerformanceOverhead();

    if (g_failures == 0) {
        std::printf("channel_auth_test: all cases passed\n");
        return 0;
    }
    std::printf("channel_auth_test: %d failure(s)\n", g_failures);
    return 1;
}
