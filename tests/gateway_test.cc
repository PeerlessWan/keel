// Keel 对端网关抽象层的测试。
//
// 规格见 docs/01-architecture.md §12.2、docs/16-dependencies.md §8 与
// docs/11-metrics.md（M-LAT-10，网关单跳附加延迟 p99 ≤ 500 µs）。
//
// 覆盖：
//   1. 出方向：100 帧从 Keel 通道到假 transport，内容、topic、顺序一致
//   2. 入方向：假 transport 的 100 帧写入 Keel 通道，内容一致
//   3. 双向同时工作，互不干扰
//   4. transport Send 失败：out_dropped 增加、不崩溃，恢复后继续发
//   5. 没有数据时 Poll 返回 0，耗时 < 1 ms（不阻塞、不空转）
//   6. 配置非法：同名通道跨方向、空名、重复 channel/topic、非法布局参数
//   7. 统计准确：out_frames + out_dropped == 已发布帧数（含 kLatest 覆盖丢帧）
//   8. 入方向丢失：未知 topic、超长载荷、目标环满都如实计 in_dropped
//   9. budget_ns：单帧超时计 overrun，并记录 max_latency_ns
//  10. 固定帧长：入方向短载荷右侧补 0，超长载荷丢弃
//  11. Start 的通道状态检查：通道缺失、布局错配、入方向段已存在都拒绝
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
// 退出码 0 表示全部通过。

#include "keel/gateway.h"
#include "keel/e2e.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "xproc_tag.h"

namespace {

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

/// 每次调用产生一个新通道名：同一进程内跑多轮、或与别的测试并行都不冲突。
std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return XprocNamed(std::string("gw_test_") + tag + "_" + std::to_string(tick) + "_" +
                      std::to_string(counter));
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

/// 一帧对端数据。假 transport 会保留 CRC，用来验证网关没有改写载荷字节。
struct Frame {
    std::string topic;
    std::vector<uint8_t> payload;
    uint32_t crc = 0;
};

/// 可控的对端：内置接收队列、发送记录，以及可注入的失败/延迟。
class FakeTransport : public keel::IPeerTransport {
public:
    bool Send(const std::string& topic, const void* data, size_t len) override {
        if (send_delay.count() != 0)
            std::this_thread::sleep_for(send_delay);
        if (fail_next != 0) {
            --fail_next;
            return false;
        }

        Frame frame;
        frame.topic = topic;
        const auto* bytes = static_cast<const uint8_t*>(data);
        if (len != 0)
            frame.payload.assign(bytes, bytes + len);
        frame.crc = keel::e2e::Crc32c(data, len);
        sent.push_back(std::move(frame));
        return true;
    }

    bool Poll(std::string* topic, std::vector<uint8_t>* payload) override {
        ++poll_calls;
        if (incoming.empty())
            return false;
        *topic = std::move(incoming.front().topic);
        *payload = std::move(incoming.front().payload);
        incoming.pop_front();
        return true;
    }

    const char* name() const override { return "fake"; }

    void Push(const std::string& topic, const std::vector<uint8_t>& payload) {
        Frame frame;
        frame.topic = topic;
        frame.payload = payload;
        frame.crc = keel::e2e::Crc32c(payload.data(), payload.size());
        incoming.push_back(std::move(frame));
    }

    std::deque<Frame> incoming;
    std::vector<Frame> sent;

    /// 接下来这么多次 Send 直接失败（模拟连接断 / 队列满）。
    size_t fail_next = 0;
    /// 每次 Send 的模拟耗时，用于预算测试。
    std::chrono::milliseconds send_delay{0};
    size_t poll_calls = 0;
};

/// 确定性载荷：前 8 B 是序号，其余字节随序号变化，防止只校验前几个字节。
void FillPayload(std::vector<uint8_t>* out, size_t size, uint64_t seq) {
    out->resize(size);
    for (size_t i = 0; i < size; ++i)
        (*out)[i] = static_cast<uint8_t>((seq + i) & 0xFFu);
    if (size >= sizeof(seq))
        std::memcpy(out->data(), &seq, sizeof(seq));
}

bool PayloadMatches(const std::vector<uint8_t>& payload, uint64_t seq) {
    if (payload.size() < sizeof(seq))
        return false;
    uint64_t got = 0;
    std::memcpy(&got, payload.data(), sizeof(got));
    if (got != seq)
        return false;
    for (size_t i = sizeof(seq); i < payload.size(); ++i) {
        if (payload[i] != static_cast<uint8_t>((seq + i) & 0xFFu))
            return false;
    }
    return true;
}

uint32_t ExpectedCrc(const std::vector<uint8_t>& payload) {
    return keel::e2e::Crc32c(payload.data(), payload.size());
}

// ------------------------------------------------------------------ 用例

// [1] 出方向：100 帧，顺序与内容都要对。
void TestOutbound100() {
    std::printf("[1] 出方向 100 帧\n");
    constexpr size_t kPayload = 64;
    constexpr size_t kDepth = 128;
    constexpr size_t kFrames = 100;
    const std::string channel = UniqueName("out100");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-out100";
    cfg.outbound.push_back({channel, "peer/out"});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(!gateway.healthy());
    CHECK(gateway.Start());
    CHECK(gateway.healthy());

    for (size_t i = 0; i < kFrames; ++i) {
        std::vector<uint8_t> frame;
        FillPayload(&frame, kPayload, static_cast<uint64_t>(i));
        CHECK(publisher->Publish(frame.data(), frame.size()));
    }

    CHECK_EQ(gateway.Poll(), kFrames);
    CHECK_EQ(transport->sent.size(), kFrames);
    for (size_t i = 0; i < transport->sent.size(); ++i) {
        CHECK(transport->sent[i].topic == "peer/out");
        CHECK_EQ(transport->sent[i].payload.size(), kPayload);
        CHECK(PayloadMatches(transport->sent[i].payload, static_cast<uint64_t>(i)));
        std::vector<uint8_t> expected;
        FillPayload(&expected, kPayload, static_cast<uint64_t>(i));
        CHECK_EQ(transport->sent[i].crc, ExpectedCrc(expected));
    }

    const keel::GatewayStats& stats = gateway.stats();
    CHECK_EQ(stats.out_frames, kFrames);
    CHECK_EQ(stats.out_dropped, 0);
    CHECK_EQ(stats.in_frames, 0);
    CHECK_EQ(stats.in_dropped, 0);
    CHECK_EQ(gateway.Poll(), 0);
}

// [2] 入方向：100 帧写入 Keel 通道，内容与顺序都要对。
void TestInbound100() {
    std::printf("[2] 入方向 100 帧\n");
    constexpr size_t kPayload = 32;
    constexpr size_t kDepth = 128;
    constexpr size_t kFrames = 100;
    const std::string channel = UniqueName("in100");

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-in100";
    cfg.inbound.push_back({"peer/in", channel});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());
    CHECK(gateway.healthy());

    auto subscriber = keel::Subscriber::Open(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(subscriber.has_value());
    if (!subscriber)
        return;

    for (size_t i = 0; i < kFrames; ++i) {
        std::vector<uint8_t> payload;
        FillPayload(&payload, kPayload, static_cast<uint64_t>(i));
        transport->Push("peer/in", payload);
    }

    CHECK_EQ(gateway.Poll(), kFrames);
    const keel::GatewayStats& stats = gateway.stats();
    CHECK_EQ(stats.in_frames, kFrames);
    CHECK_EQ(stats.in_dropped, 0);
    CHECK_EQ(stats.out_frames, 0);
    CHECK_EQ(stats.out_dropped, 0);

    std::vector<uint8_t> got(kPayload);  // 初始化为 0，读取必须完整覆写整槽
    for (size_t i = 0; i < kFrames; ++i) {
        CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kOk);
        CHECK(PayloadMatches(got, static_cast<uint64_t>(i)));
    }
    CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kEmpty);
}

// [3] 双向同时工作：出方向和入方向各 10 帧，互不串扰。
void TestBidirectional() {
    std::printf("[3] 双向同时工作\n");
    constexpr size_t kPayload = 16;
    constexpr size_t kDepth = 16;
    constexpr size_t kFrames = 10;
    const std::string out_channel = UniqueName("bi_out");
    const std::string in_channel = UniqueName("bi_in");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(out_channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-bidirectional";
    cfg.outbound.push_back({out_channel, "peer/a"});
    cfg.inbound.push_back({"peer/b", in_channel});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    auto subscriber = keel::Subscriber::Open(
        MakeChannelOptions(in_channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(subscriber.has_value());
    if (!subscriber)
        return;

    for (size_t i = 0; i < kFrames; ++i) {
        std::vector<uint8_t> out_frame;
        FillPayload(&out_frame, kPayload, static_cast<uint64_t>(i));
        CHECK(publisher->Publish(out_frame.data(), out_frame.size()));

        std::vector<uint8_t> in_frame;
        FillPayload(&in_frame, kPayload, static_cast<uint64_t>(i));
        transport->Push("peer/b", in_frame);
    }

    CHECK_EQ(gateway.Poll(), kFrames * 2);
    const keel::GatewayStats& stats = gateway.stats();
    CHECK_EQ(stats.out_frames, kFrames);
    CHECK_EQ(stats.out_dropped, 0);
    CHECK_EQ(stats.in_frames, kFrames);
    CHECK_EQ(stats.in_dropped, 0);

    CHECK_EQ(transport->sent.size(), kFrames);
    for (size_t i = 0; i < transport->sent.size(); ++i) {
        CHECK(transport->sent[i].topic == "peer/a");
        CHECK(PayloadMatches(transport->sent[i].payload, static_cast<uint64_t>(i)));
    }

    std::vector<uint8_t> got(kPayload, 0xAA);
    for (size_t i = 0; i < kFrames; ++i) {
        CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kOk);
        CHECK(PayloadMatches(got, static_cast<uint64_t>(i)));
    }
}

// [4] transport Send 失败：丢帧计数、不崩溃；恢复后继续发。
void TestSendFailure() {
    std::printf("[4] transport 发送失败\n");
    constexpr size_t kPayload = 16;
    constexpr size_t kDepth = 16;
    constexpr size_t kFailFrames = 5;
    constexpr size_t kOkFrames = 3;
    const std::string channel = UniqueName("send_fail");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-send-fail";
    cfg.outbound.push_back({channel, "peer/fail"});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    const auto publish_one = [&publisher, kPayload](size_t seq) {
        std::vector<uint8_t> frame;
        FillPayload(&frame, kPayload, static_cast<uint64_t>(seq));
        CHECK(publisher->Publish(frame.data(), frame.size()));
    };

    for (size_t i = 0; i < kFailFrames; ++i)
        publish_one(i);

    transport->fail_next = kFailFrames;
    CHECK_EQ(gateway.Poll(), kFailFrames);
    CHECK_EQ(gateway.stats().out_frames, 0);
    CHECK_EQ(gateway.stats().out_dropped, kFailFrames);
    CHECK_EQ(transport->sent.size(), 0);
    CHECK(gateway.healthy());  // 传输层失败不算网关自身不健康

    for (size_t i = kFailFrames; i < kFailFrames + kOkFrames; ++i)
        publish_one(i);

    CHECK_EQ(gateway.Poll(), kOkFrames);
    CHECK_EQ(gateway.stats().out_frames, kOkFrames);
    CHECK_EQ(gateway.stats().out_dropped, kFailFrames);
    CHECK_EQ(transport->sent.size(), kOkFrames);
    for (size_t i = 0; i < transport->sent.size(); ++i) {
        CHECK(PayloadMatches(transport->sent[i].payload, static_cast<uint64_t>(kFailFrames + i)));
    }
}

// [5] 没数据时 Poll 立即返回 0，不阻塞。
void TestPollNonBlocking() {
    std::printf("[5] 没数据时 Poll 不阻塞\n");
    constexpr size_t kPayload = 8;
    constexpr size_t kDepth = 8;
    const std::string out_channel = UniqueName("idle_out");
    const std::string in_channel = UniqueName("idle_in");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(out_channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-idle";
    cfg.outbound.push_back({out_channel, "peer/idle"});
    cfg.inbound.push_back({"peer/none", in_channel});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    // 预热一次，避免把首次调用里的惰性初始化算进计时。
    CHECK_EQ(gateway.Poll(), 0);
    transport->poll_calls = 0;

    const auto begin = std::chrono::steady_clock::now();
    const size_t processed = gateway.Poll();
    const auto end = std::chrono::steady_clock::now();
    const double elapsed_ms = std::chrono::duration<double, std::milli>(end - begin).count();

    CHECK_EQ(processed, 0);
    CHECK(elapsed_ms < 1.0);
    CHECK_EQ(transport->poll_calls, 1);
    CHECK_EQ(gateway.stats().out_frames, 0);
    CHECK_EQ(gateway.stats().in_frames, 0);
}

// [6] 配置非法 / 通道状态错误：全部在 Start 阶段拒绝。
void TestInvalidConfig() {
    std::printf("[6] 配置校验\n");

    const auto expect_failure = [](const keel::GatewayConfig& cfg) {
        keel::Gateway gateway(cfg, std::make_unique<FakeTransport>());
        CHECK(!gateway.Start());
        CHECK(!gateway.healthy());
    };

    keel::GatewayConfig base;
    base.name = "gw-invalid";
    base.payload_bytes = 16;
    base.depth = 8;

    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({"same_channel", "peer/a"});
        cfg.inbound.push_back({"peer/b", "same_channel"});
        expect_failure(cfg);  // 同名通道跨方向
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({"", "peer/a"});
        expect_failure(cfg);  // 空通道名
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({"ch", ""});
        expect_failure(cfg);  // 空 topic
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.inbound.push_back({"peer/a", ""});
        expect_failure(cfg);  // 空通道名
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({"ch", "peer/a"});
        cfg.outbound.push_back({"ch", "peer/b"});
        expect_failure(cfg);  // 出方向重复通道
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.inbound.push_back({"peer/a", "ch"});
        cfg.inbound.push_back({"peer/b", "ch"});
        expect_failure(cfg);  // 入方向重复通道
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({"ch1", "peer/a"});
        cfg.outbound.push_back({"ch2", "peer/a"});
        expect_failure(cfg);  // 出方向重复 topic
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.inbound.push_back({"peer/a", "ch1"});
        cfg.inbound.push_back({"peer/a", "ch2"});
        expect_failure(cfg);  // 入方向重复 topic
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({"ch1", "peer/a"});
        cfg.inbound.push_back({"peer/a", "ch2"});
        expect_failure(cfg);  // 跨方向重复 topic：会形成回环
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.payload_bytes = 0;
        expect_failure(cfg);
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.depth = 0;
        expect_failure(cfg);
    }
    {
        keel::GatewayConfig cfg = base;
        cfg.depth = 3;  // 非 2 的幂
        expect_failure(cfg);
    }

    {
        keel::Gateway gateway(base, nullptr);  // 合法配置 + 空传输
        CHECK(!gateway.Start());
        CHECK(!gateway.healthy());
    }

    {
        keel::GatewayConfig cfg = base;
        cfg.outbound.push_back({UniqueName("missing"), "peer/missing"});
        keel::Gateway gateway(cfg, std::make_unique<FakeTransport>());
        CHECK(!gateway.Start());  // 出方向通道不存在
        CHECK(!gateway.healthy());
    }

    {
        const std::string channel = UniqueName("layout_mismatch");
        auto publisher =
            keel::Publisher::Create(MakeChannelOptions(channel, 16, 8, keel::Delivery::kQueue));
        CHECK(publisher.has_value());
        if (publisher) {
            keel::GatewayConfig cfg = base;
            cfg.depth = 16;  // 实际段是 8，布局错配
            cfg.outbound.push_back({channel, "peer/mismatch"});
            keel::Gateway gateway(cfg, std::make_unique<FakeTransport>());
            CHECK(!gateway.Start());
            CHECK(!gateway.healthy());
        }
    }

    {
        const std::string channel = UniqueName("in_exists");
        auto publisher =
            keel::Publisher::Create(MakeChannelOptions(channel, 16, 8, keel::Delivery::kQueue));
        CHECK(publisher.has_value());
        if (publisher) {
            keel::GatewayConfig cfg = base;
            cfg.inbound.push_back({"peer/exists", channel});
            keel::Gateway gateway(cfg, std::make_unique<FakeTransport>());
            CHECK(!gateway.Start());  // 入方向通道已存在，不能重复创建
            CHECK(!gateway.healthy());
        }
    }
}

// [7] 统计口径：发 100 帧、失败 37 帧，out_frames + out_dropped 必须等于 100。
void TestStatsAccounting() {
    std::printf("[7] 统计口径\n");
    constexpr size_t kPayload = 16;
    constexpr size_t kDepth = 128;
    constexpr size_t kFrames = 100;
    constexpr size_t kFailFrames = 37;
    const std::string channel = UniqueName("stats");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-stats";
    cfg.outbound.push_back({channel, "peer/stats"});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    for (size_t i = 0; i < kFrames; ++i) {
        std::vector<uint8_t> frame;
        FillPayload(&frame, kPayload, static_cast<uint64_t>(i));
        CHECK(publisher->Publish(frame.data(), frame.size()));
    }

    transport->fail_next = kFailFrames;
    CHECK_EQ(gateway.Poll(), kFrames);
    CHECK_EQ(transport->sent.size(), kFrames - kFailFrames);

    const keel::GatewayStats& stats = gateway.stats();
    CHECK_EQ(stats.out_frames, kFrames - kFailFrames);
    CHECK_EQ(stats.out_dropped, kFailFrames);
    CHECK_EQ(stats.out_frames + stats.out_dropped, publisher->published());

    CHECK_EQ(gateway.Poll(), 0);
    CHECK_EQ(gateway.stats().out_frames, kFrames - kFailFrames);
    CHECK_EQ(gateway.stats().out_dropped, kFailFrames);

    // PrintStats 只是诊断输出，但格式要在 M-LAT-10 的脚本里可用。
    std::FILE* file = std::tmpfile();
    if (file != nullptr) {
        gateway.PrintStats(file);
        std::rewind(file);
        char line[512] = {};
        bool saw_out = false;
        bool saw_transport = false;
        while (std::fgets(line, static_cast<int>(sizeof(line)), file) != nullptr) {
            if (std::strstr(line, "out_frames=63") != nullptr &&
                std::strstr(line, "out_dropped=37") != nullptr) {
                saw_out = true;
            }
            if (std::strstr(line, "transport=fake") != nullptr)
                saw_transport = true;
        }
        std::fclose(file);
        CHECK(saw_out);
        CHECK(saw_transport);
    }
}

// [8] kLatest 通道的覆盖丢帧：网关用 ReadNext 逐帧清算，不静默跳到最新。
void TestLatestOverwriteAccounting() {
    std::printf("[8] kLatest 覆盖丢帧统计\n");
    constexpr size_t kPayload = 16;
    constexpr size_t kDepth = 8;
    constexpr size_t kFrames = 100;
    const std::string channel = UniqueName("latest");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kLatest));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-latest";
    cfg.outbound.push_back({channel, "peer/latest"});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    for (size_t i = 0; i < kFrames; ++i) {
        std::vector<uint8_t> frame;
        FillPayload(&frame, kPayload, static_cast<uint64_t>(i));
        CHECK(publisher->Publish(frame.data(), frame.size()));
    }

    CHECK_EQ(gateway.Poll(), kFrames);
    const keel::GatewayStats& stats = gateway.stats();
    // depth=8：最后 8 帧还在环里，其余 92 帧在读到前已经被覆盖。
    CHECK_EQ(stats.out_frames, kDepth);
    CHECK_EQ(stats.out_dropped, kFrames - kDepth);
    CHECK_EQ(stats.out_frames + stats.out_dropped, publisher->published());
    CHECK_EQ(transport->sent.size(), kDepth);
    for (size_t i = 0; i < transport->sent.size(); ++i) {
        CHECK(PayloadMatches(transport->sent[i].payload,
                             static_cast<uint64_t>(kFrames - kDepth + i)));
    }
}

// [9] budget_ns：超时计 overrun，并记录最大单帧耗时。
void TestBudgetOverrun() {
    std::printf("[9] 单帧预算与延迟\n");
    constexpr size_t kPayload = 8;
    constexpr size_t kDepth = 8;
    const std::string channel = UniqueName("budget");

    auto publisher = keel::Publisher::Create(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(publisher.has_value());
    if (!publisher)
        return;

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();
    transport->send_delay = std::chrono::milliseconds(2);

    keel::GatewayConfig cfg;
    cfg.name = "gw-budget";
    cfg.outbound.push_back({channel, "peer/budget"});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;
    cfg.budget_ns = 1'000'000;  // 1 ms

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    std::vector<uint8_t> frame;
    FillPayload(&frame, kPayload, 0);
    CHECK(publisher->Publish(frame.data(), frame.size()));

    CHECK_EQ(gateway.Poll(), 1);
    CHECK_EQ(gateway.stats().out_frames, 1);
    CHECK_EQ(gateway.stats().overruns, 1);
    CHECK(gateway.stats().max_latency_ns >= 1'000'000);
}

// [10] 入方向固定帧长：短载荷补 0；未知 topic / 超长载荷计入 in_dropped。
void TestInboundDropsAndPadding() {
    std::printf("[10] 入方向丢弃与补零\n");
    constexpr size_t kPayload = 8;
    constexpr size_t kDepth = 8;
    const std::string channel = UniqueName("in_drop");

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-in-drop";
    cfg.inbound.push_back({"peer/in", channel});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    auto subscriber = keel::Subscriber::Open(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(subscriber.has_value());
    if (!subscriber)
        return;

    std::vector<uint8_t> normal;
    FillPayload(&normal, kPayload, 1);
    transport->Push("peer/in", normal);

    std::vector<uint8_t> unknown;
    FillPayload(&unknown, kPayload, 2);
    transport->Push("peer/unknown", unknown);

    std::vector<uint8_t> oversize;
    FillPayload(&oversize, kPayload + 1, 3);
    transport->Push("peer/in", oversize);

    std::vector<uint8_t> short_payload;
    FillPayload(&short_payload, 4, 4);
    transport->Push("peer/in", short_payload);

    CHECK_EQ(gateway.Poll(), 4);
    const keel::GatewayStats& stats = gateway.stats();
    CHECK_EQ(stats.in_frames, 2);   // normal + short_payload（补零后）
    CHECK_EQ(stats.in_dropped, 2);  // unknown + oversize

    std::vector<uint8_t> got(kPayload, 0xAA);
    CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kOk);
    CHECK(PayloadMatches(got, 1));

    std::fill(got.begin(), got.end(), static_cast<uint8_t>(0xAA));
    CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kOk);
    bool prefix_ok = true;
    for (size_t i = 0; i < short_payload.size(); ++i) {
        if (got[i] != short_payload[i])
            prefix_ok = false;
    }
    bool tail_zero = true;
    for (size_t i = short_payload.size(); i < got.size(); ++i) {
        if (got[i] != 0)
            tail_zero = false;
    }
    CHECK(prefix_ok);
    CHECK(tail_zero);
    CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kEmpty);
}

// [11] 入方向环满：写不进去的帧必须计 in_dropped，不能假装成功。
void TestInboundFull() {
    std::printf("[11] 入方向环满\n");
    constexpr size_t kPayload = 8;
    constexpr size_t kDepth = 4;
    constexpr size_t kFrames = 10;
    const std::string channel = UniqueName("in_full");

    auto owned = std::make_unique<FakeTransport>();
    FakeTransport* transport = owned.get();

    keel::GatewayConfig cfg;
    cfg.name = "gw-in-full";
    cfg.inbound.push_back({"peer/full", channel});
    cfg.payload_bytes = kPayload;
    cfg.depth = kDepth;

    keel::Gateway gateway(cfg, std::move(owned));
    CHECK(gateway.Start());

    auto subscriber = keel::Subscriber::Open(
        MakeChannelOptions(channel, kPayload, kDepth, keel::Delivery::kQueue));
    CHECK(subscriber.has_value());
    if (!subscriber)
        return;

    for (size_t i = 0; i < kFrames; ++i) {
        std::vector<uint8_t> payload;
        FillPayload(&payload, kPayload, static_cast<uint64_t>(i));
        transport->Push("peer/full", payload);
    }

    CHECK_EQ(gateway.Poll(), kFrames);
    const keel::GatewayStats& stats = gateway.stats();
    CHECK_EQ(stats.in_frames, kDepth);
    CHECK_EQ(stats.in_dropped, kFrames - kDepth);
    CHECK_EQ(stats.in_frames + stats.in_dropped, kFrames);

    std::vector<uint8_t> got(kPayload);
    for (size_t i = 0; i < kDepth; ++i) {
        CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kOk);
        CHECK(PayloadMatches(got, static_cast<uint64_t>(i)));
    }
    CHECK(subscriber->ReadNext(got.data(), got.size()) == keel::dp::ReadStatus::kEmpty);
}

}  // namespace

int main() {
    std::printf("keel gateway tests\n");
    TestOutbound100();
    TestInbound100();
    TestBidirectional();
    TestSendFailure();
    TestPollNonBlocking();
    TestInvalidConfig();
    TestStatsAccounting();
    TestLatestOverwriteAccounting();
    TestBudgetOverrun();
    TestInboundDropsAndPadding();
    TestInboundFull();

    if (g_failures == 0) {
        std::printf("PASS: all gateway tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
