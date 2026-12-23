// Keel 核心 API 端到端测试：Publisher / Subscriber（外加 Executor 的最小契约）。
//
// 只走公开 API，不碰 dp::Ring：验证的是用户实际会写的那套代码能不能用。
//
// 新语义（channel.h）：
//   - Subscriber::Read() 按投递语义分派：kLatest → ReadLatest，kQueue → ReadNext。
//     所以要测"按序不丢"必须用 kQueue 通道；kLatest 只保证"看到最新"。
//   - ReadLatest() 可显式调用，忽略通道语义，一次性把游标推到最新。
//   - Subscriber::Open 用**段头记录的实际布局**校验，并先做参数校验（非法即 nullopt）。
//   - Subscriber 析构/移动会归还读槽。
//   - Publisher::PublishEx 区分环满（kFull）与载荷超限（kPayloadTooLarge）。
//
// 覆盖：
//   1. 64 B 基本往返（kLatest：Read 走 ReadLatest）
//   2. 内容与序号（kQueue：Read 走 ReadNext，按序不丢）
//   3. kLatest 慢读者：平滑跳帧、零 kTorn、一次读到最新；跟得上时不丢帧
//   4. kLatest 即使没发生覆盖也只给最新一帧
//   5. ReadLatest() 显式调用，忽略通道语义
//   6. kQueue 环满：PublishEx 区分 kFull / kPayloadTooLarge，读走一条后恢复
//   7. 布局错配：payload / depth / max_subscribers 任一不符都返回 nullopt
//   8. 两个订阅者各自独立读取；析构归还读槽后可再开一个
//   9. 订阅者析构 / 移动归还读槽（max_subscribers=1）
//  10. 同名 Publisher::Create 第二次失败；创建者销毁后名字可复用
//  11. 非法参数（Create 与 Open 都校验）、未初始化句柄、尺寸边界
//  12. Borrow/Release 零拷贝读（kQueue）
//  13. Executor：步数/统计/Step() 返回 false 时 Run 返回 false
//
// 每个用例用独立的通道名，避免共享内存段互相污染。
// 退出码 0 表示全部通过。

#include "keel/channel.h"
#include "keel/executor.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

constexpr size_t kPayload = 64;

using keel::ChannelOptions;
using keel::Delivery;
using keel::Publisher;
using keel::Subscriber;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;

/// 每次调用产生一个新通道名：同一进程内跑多轮、或与别的测试并行都不冲突。
std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return std::string("keel_api_") + tag + "_" + std::to_string(tick) + "_" +
           std::to_string(counter);
}

ChannelOptions MakeOptions(const std::string& name, size_t payload_bytes, size_t depth,
                           size_t max_subscribers, Delivery delivery) {
    ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload_bytes;
    opts.depth = depth;
    opts.max_subscribers = max_subscribers;
    opts.delivery = delivery;
    return opts;
}

/// 64 B 载荷：前 8 B 序号、接着 8 B 数值、其余用序号填充——
/// 这样"只对了前 16 B"的错误也能被抓住。
void MakePayload(uint8_t* out, uint64_t seq, uint64_t value) {
    std::memset(out, 0, kPayload);
    std::memcpy(out, &seq, sizeof(seq));
    std::memcpy(out + sizeof(seq), &value, sizeof(value));
    const uint8_t pattern = static_cast<uint8_t>(seq & 0xFFu);
    for (size_t i = 2 * sizeof(uint64_t); i < kPayload; ++i)
        out[i] = pattern;
}

bool PayloadMatches(const uint8_t* buf, uint64_t seq, uint64_t value) {
    uint64_t got_seq = 0;
    uint64_t got_value = 0;
    std::memcpy(&got_seq, buf, sizeof(got_seq));
    std::memcpy(&got_value, buf + sizeof(got_seq), sizeof(got_value));
    if (got_seq != seq || got_value != value) {
        std::printf("    payload header: seq=%llu value=%llu, want seq=%llu value=%llu\n",
                    static_cast<unsigned long long>(got_seq),
                    static_cast<unsigned long long>(got_value),
                    static_cast<unsigned long long>(seq), static_cast<unsigned long long>(value));
        return false;
    }
    const uint8_t pattern = static_cast<uint8_t>(seq & 0xFFu);
    for (size_t i = 2 * sizeof(uint64_t); i < kPayload; ++i) {
        if (buf[i] != pattern) {
            std::printf("    payload fill mismatch at byte %llu: %u != %u\n",
                        static_cast<unsigned long long>(i), static_cast<unsigned>(buf[i]),
                        static_cast<unsigned>(pattern));
            return false;
        }
    }
    return true;
}

// ----------------------------------------------------------------- 1. 基本往返

void TestBasicRoundTrip() {
    std::printf("[case] basic publish/subscribe round trip (64 B, kLatest)\n");
    const ChannelOptions opts = MakeOptions(UniqueName("basic"), kPayload, 8, 4, Delivery::kLatest);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    CHECK(pub->valid());
    CHECK(pub->name() == opts.name);
    CHECK(pub->payload_bytes() == kPayload);
    CHECK(pub->delivery() == Delivery::kLatest);
    CHECK(pub->published() == 0);
    CHECK(pub->subscribers() == 0);

    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;
    CHECK(sub->valid());
    CHECK(sub->name() == opts.name);
    CHECK(sub->payload_bytes() == kPayload);
    CHECK(pub->subscribers() == 1);

    uint8_t payload[kPayload];
    MakePayload(payload, 0, 1234);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(pub->published() == 1);

    uint8_t out[kPayload] = {};
    uint64_t seq = 999;
    // kLatest 通道上 Read() 走 ReadLatest：只有一帧时就是它。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 0);
    CHECK(PayloadMatches(out, 0, 1234));
    // 没有新数据时是 kEmpty（正常状态），不是错误。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);

    // out_seq 是可选参数：只关心数据时可以省略。
    MakePayload(payload, 1, 1235);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(sub->Read(out, sizeof(out)) == ReadStatus::kOk);
    CHECK(PayloadMatches(out, 1, 1235));
}

// ----------------------------------------------------------------- 2. 序号与内容

// 顺序读只在 kQueue 上成立（Read 走 ReadNext）。kLatest 的 Read 是"只给最新"。
void TestQueueSequenceAndContent() {
    std::printf("[case] kQueue: sequence numbers and payload survive multiple frames\n");
    constexpr uint64_t kCount = 3;
    const ChannelOptions opts = MakeOptions(UniqueName("seq"), kPayload, 8, 2, Delivery::kQueue);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t payload[kPayload];
    for (uint64_t i = 0; i < kCount; ++i) {
        MakePayload(payload, i, i * 10);
        CHECK(pub->Publish(payload, kPayload));
    }
    CHECK(pub->published() == kCount);

    uint8_t out[kPayload] = {};
    for (uint64_t i = 0; i < kCount; ++i) {
        uint64_t seq = 999;
        CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
        CHECK(seq == i);
        CHECK(PayloadMatches(out, i, i * 10));
    }
    uint64_t seq = 999;
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);
}

// ----------------------------------------------------------------- 3. kLatest 跳帧

// 慢读者：先一帧一读，然后读侧停住、写侧连灌 20 帧（depth=8，必然覆盖 12 帧）。
// 新语义：Read() 走 ReadLatest，一次调用直接给最新帧并返回 kOk——
// 中间的帧被整体跳过，不产生 kTorn，也不阻塞。
void TestLatestSlowReaderSkips() {
    std::printf("[case] kLatest: slow reader jumps straight to the newest frame\n");
    constexpr size_t kDepth = 8;
    constexpr uint64_t kOnline = 2;  // 跟得上时逐帧消费
    constexpr uint64_t kBurst = 20;  // 之后一次灌 20 帧
    const ChannelOptions opts =
        MakeOptions(UniqueName("latest"), kPayload, kDepth, 1, Delivery::kLatest);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t payload[kPayload];
    uint8_t out[kPayload] = {};
    uint64_t seq = 0;
    for (uint64_t i = 0; i < kOnline; ++i) {
        MakePayload(payload, i, i * 7);
        CHECK(pub->Publish(payload, kPayload));
        CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
        CHECK(seq == i);
        CHECK(PayloadMatches(out, i, i * 7));
    }

    // 读侧停住，写侧继续灌：环上只剩最后 8 帧。
    for (uint64_t i = kOnline; i < kOnline + kBurst; ++i) {
        MakePayload(payload, i, i * 7);
        // kLatest：写侧永不因"环满"失败。
        CHECK(pub->Publish(payload, kPayload));
    }
    CHECK(pub->published() == kOnline + kBurst);

    // 一次 Read 就该拿到最新帧；被跳过的帧不会再逐条吐出来。
    uint64_t ok = 0;
    uint64_t torn = 0;
    uint64_t first_seq = 0;
    for (int i = 0; i < 4; ++i) {
        const ReadStatus st = sub->Read(out, sizeof(out), &seq);
        if (st == ReadStatus::kEmpty)
            break;
        if (st == ReadStatus::kTorn) {
            ++torn;
            continue;
        }
        CHECK(st == ReadStatus::kOk);
        if (ok == 0)
            first_seq = seq;
        CHECK(PayloadMatches(out, seq, seq * 7));
        ++ok;
    }
    CHECK(ok == 1);                                                  // 整个积压一次读掉
    CHECK(torn == 0);                                                // 平滑跳帧，没有 kTorn
    CHECK(first_seq == kOnline + kBurst - 1);                        // 就是最新一帧
    CHECK(first_seq - kOnline == kBurst - 1);                        // 期间 19 帧被整体跳过
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);  // 游标已在 latest

    // 新帧到达后仍然只给最新，不会补发被跳过的历史。
    MakePayload(payload, kOnline + kBurst, (kOnline + kBurst) * 7);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == kOnline + kBurst);
    CHECK(PayloadMatches(out, seq, seq * 7));
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);
}

// 对照：即使没有发生覆盖（depth 足够大），kLatest 也只给最新一帧。
void TestLatestReturnsNewestFrame() {
    std::printf("[case] kLatest: newest frame wins even without overwrite\n");
    constexpr size_t kDepth = 8;
    constexpr uint64_t kCount = 4;  // < depth，环里 4 帧都在
    const ChannelOptions opts =
        MakeOptions(UniqueName("latest_ctl"), kPayload, kDepth, 1, Delivery::kLatest);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t payload[kPayload];
    for (uint64_t i = 0; i < kCount; ++i) {
        MakePayload(payload, i, i + 100);
        CHECK(pub->Publish(payload, kPayload));
    }

    uint8_t out[kPayload] = {};
    uint64_t seq = 999;
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == kCount - 1);  // 最新一帧，不是最早的 0
    CHECK(PayloadMatches(out, seq, seq + 100));
    // 游标已跳到 latest：旧帧不会再补发。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);
}

// ----------------------------------------------------------------- 4. 显式 ReadLatest

// ReadLatest() 不受 delivery 影响：kQueue 通道上也能强制"只取最新"，并把游标推到 latest。
void TestExplicitReadLatest() {
    std::printf("[case] explicit ReadLatest() ignores delivery semantics\n");
    const ChannelOptions opts =
        MakeOptions(UniqueName("read_latest"), kPayload, 8, 1, Delivery::kQueue);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t payload[kPayload];
    for (uint64_t i = 0; i < 3; ++i) {
        MakePayload(payload, i, i * 10);
        CHECK(pub->Publish(payload, kPayload));
    }

    uint8_t out[kPayload] = {};
    uint64_t seq = 999;
    // kQueue 上 Read() 按序：先给 seq 0。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 0);
    CHECK(PayloadMatches(out, 0, 0));

    // 显式 ReadLatest：跳过 1，直接给 2。
    CHECK(sub->ReadLatest(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 2);
    CHECK(PayloadMatches(out, 2, 20));
    // 游标被推到 latest，按序读没有旧帧可补。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);

    // 新帧到达后，按序读从 3 开始（旧帧不会补发）。
    MakePayload(payload, 3, 30);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 3);
    CHECK(PayloadMatches(out, 3, 30));
}

// ----------------------------------------------------------------- 5. kQueue 环满

void TestQueueFullAtDepth() {
    std::printf("[case] kQueue: kFull vs kPayloadTooLarge, and recovery after a read\n");
    constexpr size_t kDepth = 2;
    const ChannelOptions opts =
        MakeOptions(UniqueName("queue"), kPayload, kDepth, 1, Delivery::kQueue);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t payload[kPayload];
    uint8_t too_big[kPayload * 2] = {};
    uint8_t out[kPayload] = {};
    uint64_t seq = 999;

    // 载荷超限不是背压：PublishEx 必须明确报 kPayloadTooLarge，Publish 只能给 false。
    CHECK(pub->PublishEx(too_big, sizeof(too_big)) == PublishStatus::kPayloadTooLarge);
    CHECK(!pub->Publish(too_big, sizeof(too_big)));
    CHECK(pub->published() == 0);
    CHECK(pub->PublishEx(payload, kPayload - 1) == PublishStatus::kPayloadShort);
    CHECK(!pub->Publish(payload, kPayload - 1));
    CHECK(pub->published() == 0);

    MakePayload(payload, 0, 100);
    CHECK(pub->PublishEx(payload, kPayload) == PublishStatus::kOk);
    MakePayload(payload, 1, 101);
    CHECK(pub->PublishEx(payload, kPayload) == PublishStatus::kOk);

    // 环满：第 3 条必须被拒绝（kQueue 不覆盖未消费的槽），且能区分出是 kFull。
    MakePayload(payload, 2, 102);
    CHECK(pub->PublishEx(payload, kPayload) == PublishStatus::kFull);
    CHECK(!pub->Publish(payload, kPayload));
    CHECK(pub->published() == kDepth);  // 被拒绝的发布不推进序号

    // 读走一条，写者立刻恢复一格。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 0);
    CHECK(PayloadMatches(out, 0, 100));
    CHECK(pub->PublishEx(payload, kPayload) == PublishStatus::kOk);
    CHECK(pub->published() == 3);

    // 又只剩一个空槽（读者游标 1，最多能到 seq 2）。
    MakePayload(payload, 3, 103);
    CHECK(pub->PublishEx(payload, kPayload) == PublishStatus::kFull);

    // 把剩下两条读掉，写者恢复。
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 1);
    CHECK(PayloadMatches(out, 1, 101));
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 2);
    CHECK(PayloadMatches(out, 2, 102));
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);

    CHECK(pub->Publish(payload, kPayload));
    CHECK(pub->published() == 4);
}

// ----------------------------------------------------------------- 6. 布局错配

void TestLayoutMismatchRejected() {
    std::printf("[case] layout mismatch is rejected by Subscriber::Open\n");
    const ChannelOptions opts =
        MakeOptions(UniqueName("layout"), kPayload, 8, 4, Delivery::kLatest);
    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;

    // 不存在的通道：必须失败。
    const ChannelOptions missing =
        MakeOptions(UniqueName("no_such_channel"), kPayload, 8, 4, Delivery::kLatest);
    CHECK(!Subscriber::Open(missing).has_value());

    // 大幅错配：按本地布局算出的段尺寸远大于实际段，映射阶段就失败。
    const ChannelOptions huge_payload = MakeOptions(opts.name, 4096, 8, 4, Delivery::kLatest);
    CHECK(!Subscriber::Open(huge_payload).has_value());
    const ChannelOptions huge_depth = MakeOptions(opts.name, kPayload, 1024, 4, Delivery::kLatest);
    CHECK(!Subscriber::Open(huge_depth).has_value());

    // 同一份布局仍然能打开：上面的失败只来自错配，不是通道坏了。
    {
        auto good = Subscriber::Open(opts);
        CHECK(good.has_value());
    }

    // Subscriber::Open 必须拿**段头记录的实际布局**比对，而不是本地算出来的那份。
    // （曾经是自比较恒真，错配的订阅者会按错误 stride 静默读垃圾。）
    const auto payload_mismatch =
        Subscriber::Open(MakeOptions(opts.name, kPayload * 2, 8, 4, Delivery::kLatest));
    CHECK(!payload_mismatch.has_value());
    const auto depth_mismatch =
        Subscriber::Open(MakeOptions(opts.name, kPayload, 16, 4, Delivery::kLatest));
    CHECK(!depth_mismatch.has_value());

    // max_subscribers 错配：段头记的是 4，订阅者按 2 打开必须被拒绝。
    {
        const ChannelOptions fresh =
            MakeOptions(UniqueName("layout_subs"), kPayload, 8, 4, Delivery::kLatest);
        auto fresh_pub = Publisher::Create(fresh);
        CHECK(fresh_pub.has_value());
        if (!fresh_pub.has_value())
            return;
        const auto relaxed =
            Subscriber::Open(MakeOptions(fresh.name, kPayload, 8, 2, Delivery::kLatest));
        CHECK(!relaxed.has_value());
        const auto exact =
            Subscriber::Open(MakeOptions(fresh.name, kPayload, 8, 4, Delivery::kLatest));
        CHECK(exact.has_value());  // 精确匹配才成功
    }
}

// ----------------------------------------------------------------- 7. 两个订阅者

void TestTwoSubscribers() {
    std::printf("[case] two subscribers, max_subscribers=2, slot reuse after destruction\n");
    const ChannelOptions opts = MakeOptions(UniqueName("two"), kPayload, 8, 2, Delivery::kLatest);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto first = Subscriber::Open(opts);
    auto second = Subscriber::Open(opts);
    CHECK(first.has_value());
    CHECK(second.has_value());
    if (!first.has_value() || !second.has_value())
        return;
    CHECK(pub->subscribers() == 2);
    CHECK(first->id() != second->id());

    uint8_t payload[kPayload];
    uint8_t out[kPayload] = {};
    uint64_t seq = 999;

    MakePayload(payload, 0, 42);
    CHECK(pub->Publish(payload, kPayload));

    uint64_t seq_first = 999;
    uint64_t seq_second = 999;
    uint8_t out_first[kPayload] = {};
    uint8_t out_second[kPayload] = {};
    CHECK(first->Read(out_first, sizeof(out_first), &seq_first) == ReadStatus::kOk);
    CHECK(second->Read(out_second, sizeof(out_second), &seq_second) == ReadStatus::kOk);
    CHECK(seq_first == 0);
    CHECK(seq_second == 0);
    CHECK(PayloadMatches(out_first, 0, 42));
    CHECK(PayloadMatches(out_second, 0, 42));

    // 第一个读者读空不影响第二个：next 帧仍然能拿到。
    CHECK(first->Read(out, sizeof(out), &seq) == ReadStatus::kEmpty);
    MakePayload(payload, 1, 43);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(second->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 1);
    CHECK(PayloadMatches(out, 1, 43));

    // 析构立即归还读槽：销毁 second 后马上能再开一个（不用等租约超时）。
    second.reset();
    CHECK(pub->subscribers() == 1);
    auto third = Subscriber::Open(opts);
    CHECK(third.has_value());
    if (!third.has_value())
        return;
    CHECK(pub->subscribers() == 2);
    CHECK(third->id() != first->id());

    MakePayload(payload, 2, 44);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(first->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 2);  // first 的游标在 1，直接跳到最新一帧 2
    CHECK(PayloadMatches(out, 2, 44));
    CHECK(third->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 2);
    CHECK(PayloadMatches(out, 2, 44));

    // 两个槽都占着：第三个订阅者必须被拒绝。
    CHECK(pub->subscribers() == 2);
    CHECK(!Subscriber::Open(opts).has_value());

    // 失败的 Open 必须没有副作用：它内部的临时 Subscriber 不能把别人的 0 号槽 detach 掉。
    // （曾经无条件 detach，导致这里从 2 掉到 1。）
    CHECK(pub->subscribers() == 2);
}

// ------------------------------------------------- 8. 读槽生命周期（析构 / 移动）

void TestSubscriberSlotReclaimed() {
    std::printf("[case] Subscriber destructor and move release the reader slot\n");
    const ChannelOptions opts = MakeOptions(UniqueName("lease"), kPayload, 8, 1, Delivery::kLatest);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;

    uint8_t payload[kPayload];
    uint8_t out[kPayload] = {};
    uint64_t seq = 999;
    {
        auto sub = Subscriber::Open(opts);
        CHECK(sub.has_value());
        if (!sub.has_value())
            return;
        CHECK(pub->subscribers() == 1);
        MakePayload(payload, 0, 7);
        CHECK(pub->Publish(payload, kPayload));
        CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
        CHECK(seq == 0);
    }
    // 析构必须立刻归还槽位（新语义），而不是等租约超时。
    CHECK(pub->subscribers() == 0);

    // 槽位只有 1 个，马上重开必须成功。
    auto again = Subscriber::Open(opts);
    CHECK(again.has_value());
    if (!again.has_value())
        return;
    CHECK(pub->subscribers() == 1);

    // 移动构造：槽位跟着走，源对象置空，析构源对象不能重复 detach。
    Subscriber moved = std::move(*again);
    again.reset();
    CHECK(moved.valid());
    CHECK(pub->subscribers() == 1);

    // 移动赋值：目标接管槽位，源对象置空。
    Subscriber other;
    other = std::move(moved);
    CHECK(other.valid());
    CHECK(!moved.valid());
    CHECK(pub->subscribers() == 1);

    MakePayload(payload, 1, 8);
    CHECK(pub->Publish(payload, kPayload));
    CHECK(other.Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 1);
    CHECK(PayloadMatches(out, 1, 8));
}

// ----------------------------------------------------------------- 9. 重名

void TestDuplicateNameRejected() {
    std::printf("[case] duplicate channel name is rejected\n");
    const ChannelOptions opts = MakeOptions(UniqueName("dup"), kPayload, 8, 1, Delivery::kLatest);

    auto first = Publisher::Create(opts);
    CHECK(first.has_value());
    if (!first.has_value())
        return;

    // 同名第二次 Create 必须失败：不能接管别人已经建好的段。
    CHECK(!Publisher::Create(opts).has_value());
    // 参数不同也一样（名字就是段的身份）。
    const ChannelOptions other = MakeOptions(opts.name, kPayload * 2, 4, 1, Delivery::kLatest);
    CHECK(!Publisher::Create(other).has_value());

    // 创建者销毁后名字可以复用（析构会 shm_unlink）。
    first.reset();
    auto again = Publisher::Create(opts);
    CHECK(again.has_value());
    if (again.has_value())
        CHECK(again->published() == 0);  // 是新段，不是旧段的残留状态
}

// ----------------------------------------------------------------- 10. 参数与边界

void TestInvalidOptionsAndUninitializedHandles() {
    std::printf("[case] invalid options, uninitialized handles, size limits\n");
    const ChannelOptions base =
        MakeOptions(UniqueName("invalid"), kPayload, 8, 2, Delivery::kLatest);

    // Publisher::Create 的参数校验。
    ChannelOptions o = base;
    o.name.clear();
    CHECK(!Publisher::Create(o).has_value());
    o = base;
    o.depth = 3;  // 不是 2 的幂
    CHECK(!Publisher::Create(o).has_value());
    o = base;
    o.payload_bytes = 0;
    CHECK(!Publisher::Create(o).has_value());
    o = base;
    o.max_subscribers = 0;
    CHECK(!Publisher::Create(o).has_value());
    // 通道不存在时，订阅侧必须失败而不是拿到垃圾。
    CHECK(!Subscriber::Open(base).has_value());

    // 默认构造的句柄：全部退化路径都要安全。
    Publisher empty_pub;
    CHECK(!empty_pub.valid());
    uint8_t payload[kPayload] = {};
    CHECK(empty_pub.PublishEx(payload, kPayload) == PublishStatus::kNotInitialized);
    CHECK(!empty_pub.Publish(payload, kPayload));
    CHECK(empty_pub.published() == 0);
    CHECK(empty_pub.subscribers() == 0);

    Subscriber empty_sub;
    CHECK(!empty_sub.valid());
    uint8_t out[kPayload] = {};
    CHECK(empty_sub.Read(out, sizeof(out)) == ReadStatus::kNotInitialized);
    CHECK(empty_sub.ReadLatest(out, sizeof(out)) == ReadStatus::kNotInitialized);
    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    CHECK(empty_sub.Borrow(&borrowed, &borrowed_len) == ReadStatus::kNotInitialized);
    empty_sub.Release();  // 空句柄 Release 不应崩溃

    // 真实通道上的尺寸边界与 Open 参数校验。
    auto pub = Publisher::Create(base);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;

    // Subscriber::Open 必须自己校验参数（过去会一路走到 dp::Ring 的 abort）。
    ChannelOptions bad = base;
    bad.name.clear();
    CHECK(!Subscriber::Open(bad).has_value());
    bad = base;
    bad.depth = 3;
    CHECK(!Subscriber::Open(bad).has_value());
    bad = base;
    bad.payload_bytes = 0;
    CHECK(!Subscriber::Open(bad).has_value());
    bad = base;
    bad.max_subscribers = 0;
    CHECK(!Subscriber::Open(bad).has_value());

    auto sub = Subscriber::Open(base);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t too_big[kPayload * 2] = {};
    CHECK(pub->PublishEx(too_big, sizeof(too_big)) == PublishStatus::kPayloadTooLarge);
    CHECK(!pub->Publish(too_big, sizeof(too_big)));
    CHECK(pub->published() == 0);
    uint8_t too_small[kPayload / 2] = {};
    CHECK(sub->Read(too_small, sizeof(too_small)) == ReadStatus::kTooSmall);
    CHECK(sub->ReadLatest(too_small, sizeof(too_small)) == ReadStatus::kTooSmall);
    // 读缓冲不够时不消耗数据。
    MakePayload(payload, 0, 1);
    CHECK(pub->Publish(payload, kPayload));
    uint64_t seq = 999;
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 0);
    CHECK(PayloadMatches(out, 0, 1));
}

// ----------------------------------------------------------------- 11. Borrow/Release

void TestQueueBorrowAndRelease() {
    std::printf("[case] kQueue: Borrow/Release zero-copy read\n");
    constexpr size_t kDepth = 2;
    const ChannelOptions opts =
        MakeOptions(UniqueName("borrow"), kPayload, kDepth, 1, Delivery::kQueue);

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub.has_value())
        return;
    auto sub = Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (!sub.has_value())
        return;

    uint8_t payload[kPayload];
    MakePayload(payload, 0, 7);
    CHECK(pub->Publish(payload, kPayload));
    MakePayload(payload, 1, 8);
    CHECK(pub->Publish(payload, kPayload));

    const void* first = nullptr;
    size_t first_len = 0;
    uint64_t first_seq = 999;
    CHECK(sub->Borrow(&first, &first_len, &first_seq) == ReadStatus::kOk);
    CHECK(first != nullptr);
    CHECK(first_len == kPayload);
    CHECK(first_seq == 0);
    CHECK(PayloadMatches(static_cast<const uint8_t*>(first), 0, 7));

    // 未 Release 前游标不前进：再借一次还是同一条（零拷贝借用的语义）。
    const void* second = nullptr;
    size_t second_len = 0;
    uint64_t second_seq = 999;
    CHECK(sub->Borrow(&second, &second_len, &second_seq) == ReadStatus::kOk);
    CHECK(second == first);
    CHECK(second_seq == 0);
    CHECK(second_len == kPayload);

    // 借用期间水位挡住写者：depth=2 已经满了。
    MakePayload(payload, 2, 9);
    CHECK(pub->PublishEx(payload, kPayload) == PublishStatus::kFull);

    sub->Release();
    // 归还后写者恢复（被借的槽仍不能覆盖，但已有空位）。
    CHECK(pub->Publish(payload, kPayload));

    // 游标前进了一格：下一条是 seq 1。
    uint8_t out[kPayload] = {};
    uint64_t seq = 999;
    CHECK(sub->Read(out, sizeof(out), &seq) == ReadStatus::kOk);
    CHECK(seq == 1);
    CHECK(PayloadMatches(out, 1, 8));
}

// ----------------------------------------------------------------- 12. Executor

class CountingComponent final : public keel::Component {
public:
    explicit CountingComponent(uint64_t stop_after) : stop_after_(stop_after) {}

    bool Step() override {
        ++steps_;
        return steps_ < stop_after_;
    }

    uint64_t steps() const { return steps_; }

private:
    uint64_t stop_after_;
    uint64_t steps_ = 0;
};

void TestExecutor() {
    std::printf("[case] Executor: step counting, stats, stop on Step() == false\n");

    // 空执行器：Run 必须失败。
    keel::Executor empty;
    CHECK(empty.size() == 0);
    CHECK(!empty.Run(1000.0, std::chrono::milliseconds(10)));

    // Step() 返回 false：立即停止，Run 必须报"非正常结束"（不能假成功）。
    // 第 1、2 拍两个组件都跑（second 先拿到 2 步），第 3 拍 stopper 返回 false 后
    // 内层循环立刻结束，second 不再有机会执行。
    keel::Executor stopper;
    auto first = std::make_unique<CountingComponent>(3);
    auto second = std::make_unique<CountingComponent>(1000000);
    CountingComponent* first_raw = first.get();
    CountingComponent* second_raw = second.get();
    stopper.Add(std::move(first), "stopper");
    stopper.Add(std::move(second), "never_runs");
    CHECK(stopper.size() == 2);
    CHECK(!stopper.Run(1000.0, std::chrono::milliseconds(200)));
    CHECK(first_raw->steps() == 3);
    CHECK(second_raw->steps() == 2);  // 停止指令本身就发生在第 3 拍
    CHECK(stopper.stats().size() == 2);
    CHECK(stopper.stats()[0].name == "stopper");
    CHECK(stopper.stats()[0].steps == 3);
    CHECK(stopper.stats()[1].name == "never_runs");
    CHECK(stopper.stats()[1].steps == 2);

    // 正常跑满时长：步数、耗时统计都要有。200 ms @ 1000 Hz 名义 200 步；
    // 只有线程被长时间抢占才会少，低于一半就认为节拍器有问题。
    keel::Executor runner;
    auto tick = std::make_unique<CountingComponent>(1000000);
    CountingComponent* tick_raw = tick.get();
    runner.Add(std::move(tick), "ticker");
    CHECK(runner.Run(1000.0, std::chrono::milliseconds(200)));
    const uint64_t steps = tick_raw->steps();
    CHECK(steps >= 100);
    CHECK(steps <= 400);
    CHECK(runner.stats().size() == 1);
    CHECK(runner.stats()[0].name == "ticker");
    CHECK(runner.stats()[0].steps == steps);
    CHECK(runner.stats()[0].total_step_ns > 0);
    CHECK(runner.stats()[0].max_us() >= runner.stats()[0].mean_us());
    std::printf("    ticker: steps=%llu (nominal 200) mean_us=%.3f max_us=%.3f\n",
                static_cast<unsigned long long>(steps), runner.stats()[0].mean_us(),
                runner.stats()[0].max_us());
}

}  // namespace

int main() {
    std::printf("keel channel API tests\n");
    TestBasicRoundTrip();
    TestQueueSequenceAndContent();
    TestLatestSlowReaderSkips();
    TestLatestReturnsNewestFrame();
    TestExplicitReadLatest();
    TestQueueFullAtDepth();
    TestLayoutMismatchRejected();
    TestTwoSubscribers();
    TestSubscriberSlotReclaimed();
    TestDuplicateNameRejected();
    TestInvalidOptionsAndUninitializedHandles();
    TestQueueBorrowAndRelease();
    TestExecutor();

    if (g_failures == 0) {
        std::printf("PASS: all channel API tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
