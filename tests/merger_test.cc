// Merger（多写者汇聚）测试：时间对齐、窗外丢弃、缺路、防堆积、输出可用性。
//
// 覆盖：
//   1. 两路时间戳一致 -> 正常合并；输出头/长度/两路内容都对
//   2. 时间差在窗口内 -> 合并；超窗 -> 不合并、unpaired 增、丢最旧留最新；
//      时间差恰好等于窗口 -> 合并（闭区间）
//   3. 只有一路有数据 -> 不输出、不阻塞；新帧顶掉旧帧计 skipped；
//      等待超过窗口 -> 丢弃并计 unpaired
//   4. 单路高频 + 单路低频 -> 高频帧按 skipped 丢弃，输出不堆积（没有隐藏缓冲）
//   5. 三路输入缺一路 -> 不输出；补齐后合并，输出按 AddInput 顺序排列
//   6. 输出是普通通道 -> 多个订阅者都读得到；布局错配被拒
//   7. 装配期校验 -> Create 参数、AddInput 的重复/尺寸/自环、Start 之后冻结
//   8. 上游是 kQueue（不覆盖未消费帧）-> Merger 只取最新帧并释放水位，
//      不反压上游；被跳过的积压按 skipped 计
//
// 每个用例使用独立的通道名（共享内存段名唯一），互不污染。
// 时间相关的断言只依赖"Poll 间隔远小于 sync_window_ns"，不做精确计时断言。
// 退出码 0 表示全部通过。

#include "keel/merger.h"
#include "keel/channel.h"
#include "keel/context.h"
#include "keel/deployment.h"
#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <utility>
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

constexpr size_t kPayload = 64;  // 单路载荷字节数（前 8 B 是时间戳）
constexpr size_t kDepth = 8;
constexpr size_t kSubs = 2;  // 输入通道的读者槽位：Merger 占 1 个
constexpr uint64_t kWindowNs = 50ull * 1000 * 1000;

using keel::ChannelOptions;
using keel::Delivery;
using keel::Merger;
using keel::MergerOptions;
using keel::Publisher;
using keel::Subscriber;
using keel::dp::ReadStatus;

/// 每次调用产生一个新通道名：同一进程内跑多轮、或与别的测试并行都不冲突。
std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return std::string("keel_mrg_") + tag + "_" + std::to_string(tick) + "_" +
           std::to_string(counter);
}

ChannelOptions MakeChannel(const std::string& name, size_t payload_bytes, size_t depth,
                           size_t max_subscribers, Delivery delivery) {
    ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload_bytes;
    opts.depth = depth;
    opts.max_subscribers = max_subscribers;
    opts.delivery = delivery;
    return opts;
}

// 帧内的多字节字段一律小端（与 merger.h 的约定一致）。
void StoreLe64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
    }
}

uint64_t LoadLe64(const uint8_t* p) {
    return static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) | (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) | (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) | (static_cast<uint64_t>(p[7]) << 56);
}

uint32_t LoadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

/// 造一帧：前 8 B 是时间戳（小端），其余全部填 tag。这样"输出里出现的是哪一路
/// 的哪一帧"可以逐字节验证，而不只是看长度对不对。
void MakeFrame(uint8_t* out, size_t len, uint64_t ts_ns, uint8_t tag) {
    std::memset(out, tag, len);
    StoreLe64(out, ts_ns);
}

bool SlotMatches(const uint8_t* slot, size_t stride, uint64_t ts_ns, uint8_t tag) {
    const uint64_t got_ts = LoadLe64(slot);
    if (got_ts != ts_ns) {
        std::printf("    slot ts=%llu, want %llu\n", static_cast<unsigned long long>(got_ts),
                    static_cast<unsigned long long>(ts_ns));
        return false;
    }
    for (size_t i = 8; i < stride; ++i) {
        if (slot[i] != tag) {
            std::printf("    slot fill mismatch at byte %llu: %u != %u\n",
                        static_cast<unsigned long long>(i), static_cast<unsigned>(slot[i]),
                        static_cast<unsigned>(tag));
            return false;
        }
    }
    return true;
}

MergerOptions MakeMergerOptions(const char* tag, uint64_t window_ns) {
    MergerOptions opts;
    opts.output_channel = UniqueName(tag);
    opts.payload_bytes = kPayload;
    opts.depth = kDepth;
    opts.sync_window_ns = window_ns;
    return opts;
}

struct MergedFrame {
    uint64_t ts_ns = 0;
    uint32_t stride = 0;
    uint32_t count = 0;
    const uint8_t* body = nullptr;
};

/// 按 merger.h 的格式解析一帧；长度必须与头自洽。
bool DecodeMerged(const uint8_t* buf, size_t len, MergedFrame* out) {
    if (buf == nullptr || out == nullptr || len < Merger::kHeaderBytes) {
        return false;
    }
    out->ts_ns = LoadLe64(buf);
    out->stride = LoadLe32(buf + 8);
    out->count = LoadLe32(buf + 12);
    if (out->stride == 0 || out->count == 0) {
        return false;
    }
    const size_t body_bytes = static_cast<size_t>(out->stride) * out->count;
    if (Merger::kHeaderBytes + body_bytes != len) {
        return false;
    }
    out->body = buf + Merger::kHeaderBytes;
    return true;
}

struct SlotKey {
    uint64_t ts_ns;
    uint8_t tag;
};

/// 校验一处合并帧：合并时刻、路数、每路槽位的时间戳与内容。
template <size_t N>
bool CheckMerged(const MergedFrame& merged, uint64_t expect_ts, const SlotKey (&slots)[N]) {
    if (merged.ts_ns != expect_ts) {
        std::printf("    merged ts=%llu, want %llu\n",
                    static_cast<unsigned long long>(merged.ts_ns),
                    static_cast<unsigned long long>(expect_ts));
        return false;
    }
    if (merged.stride != kPayload) {
        std::printf("    stride=%u, want %llu\n", static_cast<unsigned>(merged.stride),
                    static_cast<unsigned long long>(kPayload));
        return false;
    }
    if (merged.count != N || merged.body == nullptr) {
        std::printf("    count=%u, want %llu\n", static_cast<unsigned>(merged.count),
                    static_cast<unsigned long long>(N));
        return false;
    }
    for (size_t i = 0; i < N; ++i) {
        if (!SlotMatches(merged.body + i * merged.stride, merged.stride, slots[i].ts_ns,
                         slots[i].tag)) {
            std::printf("    slot %llu of merged frame mismatched\n",
                        static_cast<unsigned long long>(i));
            return false;
        }
    }
    return true;
}

/// 一路输入：通道名 + 建通道用的布局 + 发布端。
/// 布局要留着：AddInput 需要与建立通道时**完全一致**的 ChannelOptions。
struct InputPort {
    std::string name;
    ChannelOptions opts;
    Publisher publisher;
};

std::optional<InputPort> MakeInputPort(const char* tag, Delivery delivery = Delivery::kLatest,
                                       size_t depth = kDepth) {
    InputPort port;
    port.name = UniqueName(tag);
    port.opts = MakeChannel(port.name, kPayload, depth, kSubs, delivery);
    auto pub = Publisher::Create(port.opts);
    if (!pub.has_value()) {
        return std::nullopt;
    }
    port.publisher = std::move(*pub);
    return port;
}

std::optional<Subscriber> OpenOutput(const Merger& merger) {
    return Subscriber::Open(merger.output_options());
}

/// 以普通订阅者身份读一帧合并结果。
bool ReadMerged(Subscriber* sub, std::vector<uint8_t>* buf, MergedFrame* frame) {
    if (sub == nullptr || buf == nullptr || frame == nullptr) {
        return false;
    }
    buf->assign(sub->payload_bytes(), 0);
    if (sub->Read(buf->data(), buf->size()) != ReadStatus::kOk) {
        return false;
    }
    return DecodeMerged(buf->data(), buf->size(), frame);
}

// ----------------------------------------------------------------- 1. 同时刻合并

void TestTwoInputsSameTimestamp() {
    std::printf("[case] two inputs, identical timestamps -> one merged frame, both payloads\n");
    auto a = MakeInputPort("same_a");
    auto b = MakeInputPort("same_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    const MergerOptions opts = MakeMergerOptions("same_out", kWindowNs);
    auto merger = Merger::Create(opts);
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }

    CHECK(!merger->started());
    CHECK(!merger->output_ready());
    // 输出布局依赖输入路数：Start 之前输出段还不存在，订阅者必须打不开。
    CHECK(!Subscriber::Open(merger->output_options()).has_value());

    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->input_count() == 2);
    CHECK(merger->options().sync_window_ns == kWindowNs);

    const ChannelOptions out_opts = merger->output_options();
    CHECK(out_opts.name == opts.output_channel);
    CHECK(out_opts.payload_bytes == Merger::kHeaderBytes + 2 * kPayload);
    CHECK(out_opts.depth == opts.depth);
    CHECK(out_opts.max_subscribers == Merger::kOutputMaxSubscribers);
    CHECK(out_opts.delivery == Delivery::kLatest);

    CHECK(merger->Poll() == 0);  // 隐式 Start
    CHECK(merger->started());
    CHECK(merger->output_ready());

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    const uint64_t ts = 1000000000ull;
    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    MakeFrame(frame_a, kPayload, ts, 0xA1);
    MakeFrame(frame_b, kPayload, ts, 0xB2);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));

    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().unpaired == 0);
    CHECK(merger->stats().skipped == 0);

    std::vector<uint8_t> buf;
    MergedFrame merged;
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey expected[] = {{ts, 0xA1}, {ts, 0xB2}};
    CHECK(CheckMerged(merged, ts, expected));

    // 只有一帧：再读必须是 kEmpty，不能重复吐同一帧。
    buf.assign(buf.size(), 0);
    CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
}

// ----------------------------------------------------------------- 2. 对齐窗口

void TestWindowAlignment() {
    std::printf("[case] sync window: inside merges, outside drops the oldest as unpaired\n");
    auto a = MakeInputPort("win_a");
    auto b = MakeInputPort("win_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    auto merger = Merger::Create(MakeMergerOptions("win_out", kWindowNs));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);  // Start

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    std::vector<uint8_t> buf;
    MergedFrame merged;

    // (a) 差 25 ms < 50 ms：合并，合并时刻取两路的最大值。
    MakeFrame(frame_a, kPayload, 100000000ull, 0xA1);
    MakeFrame(frame_b, kPayload, 125000000ull, 0xB2);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey within[] = {{100000000ull, 0xA1}, {125000000ull, 0xB2}};
    CHECK(CheckMerged(merged, 125000000ull, within));
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().unpaired == 0);
    CHECK(merger->stats().skipped == 0);

    // (b) 差 80 ms > 50 ms：不合并；最旧的 A 被丢（unpaired+1），B 留着等。
    MakeFrame(frame_a, kPayload, 300000000ull, 0xA3);
    MakeFrame(frame_b, kPayload, 380000000ull, 0xB4);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 0);
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().unpaired == 1);
    CHECK(merger->stats().skipped == 0);
    buf.assign(buf.size(), 0);
    CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);  // 没有输出

    // (c) B(380 ms) 还在等：补一帧 A(370 ms) 立刻对齐。
    //     能合上说明留下的是最新的 B，而不是被丢掉的那一帧。
    MakeFrame(frame_a, kPayload, 370000000ull, 0xA5);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey recovered[] = {{370000000ull, 0xA5}, {380000000ull, 0xB4}};
    CHECK(CheckMerged(merged, 380000000ull, recovered));

    // (d) 时间差恰好等于窗口：闭区间，仍然合并。
    MakeFrame(frame_a, kPayload, 1000000000ull, 0xA6);
    MakeFrame(frame_b, kPayload, 1000000000ull + kWindowNs, 0xB7);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey boundary[] = {{1000000000ull, 0xA6}, {1000000000ull + kWindowNs, 0xB7}};
    CHECK(CheckMerged(merged, 1000000000ull + kWindowNs, boundary));

    CHECK(merger->stats().merged == 3);
    CHECK(merger->stats().unpaired == 1);
    CHECK(merger->stats().skipped == 0);
}

// ----------------------------------------------------------------- 3. 只有一路

void TestSingleInputDoesNotBlock() {
    std::printf("[case] only one input has data: no output, no blocking, stale frame dropped\n");
    auto a = MakeInputPort("one_a");
    auto b = MakeInputPort("one_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    const uint64_t window = 20ull * 1000 * 1000;  // 20 ms
    auto merger = Merger::Create(MakeMergerOptions("one_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);  // Start

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    std::vector<uint8_t> buf;
    MergedFrame merged;

    MakeFrame(frame_a, kPayload, 5000000ull, 0xA1);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(merger->Poll() == 0);  // 不输出，也不阻塞
    CHECK(merger->stats().merged == 0);
    CHECK(merger->stats().unpaired == 0);  // 本轮刚读入：至少给一个完整窗口
    buf.assign(sub->payload_bytes(), 0);
    CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);

    // 新帧顶掉还没配对的旧帧：算 skipped（"被新帧挤掉"），不是 unpaired。
    MakeFrame(frame_a, kPayload, 10000000ull, 0xA2);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(merger->Poll() == 0);
    CHECK(merger->stats().skipped == 1);
    CHECK(merger->stats().unpaired == 0);

    // 另一路一直没数据：等待超过窗口后丢弃并计入 unpaired，内存不积压。
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(merger->Poll() == 0);
    CHECK(merger->stats().unpaired == 1);
    CHECK(merger->stats().skipped == 1);
    CHECK(merger->stats().merged == 0);

    // 补齐另一路后恢复正常：被丢掉的帧不会补发，新的一对正常合并。
    MakeFrame(frame_a, kPayload, 20000000ull, 0xA3);
    MakeFrame(frame_b, kPayload, 20000000ull, 0xB3);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().unpaired == 1);
    CHECK(merger->stats().skipped == 1);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey expected[] = {{20000000ull, 0xA3}, {20000000ull, 0xB3}};
    CHECK(CheckMerged(merged, 20000000ull, expected));
}

// ------------------------------------------------- 4. 高频不堆积（内存有界）

void TestHighRateDoesNotPileUp() {
    std::printf("[case] fast input + slow input: backlog is skipped, nothing piles up\n");
    auto a = MakeInputPort("fast_a");
    auto b = MakeInputPort("fast_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    // 窗口给得足够大，让"failing"只可能来自实现缓冲，而不是墙钟抖动。
    const uint64_t window = 500ull * 1000 * 1000;  // 500 ms
    auto merger = Merger::Create(MakeMergerOptions("fast_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);  // Start

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    std::vector<uint8_t> buf;
    MergedFrame merged;

    // 基线：两路各一帧，建立序号基线并完成一次合并。
    MakeFrame(frame_a, kPayload, 0, 0xA1);
    MakeFrame(frame_b, kPayload, 0, 0xB2);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 1);

    // 低频路静默，高频路连灌 200 帧（间隔 1 ms，跨度 200 ms < 窗口）。
    constexpr uint64_t kFlood = 200;
    for (uint64_t i = 1; i <= kFlood; ++i) {
        MakeFrame(frame_a, kPayload, i * 1000000ull, 0xA1);
        CHECK(a->publisher.Publish(frame_a, kPayload));
    }
    CHECK(merger->Poll() == 0);  // 缺一路：不产出，也不阻塞

    // 只有最新一帧被留下来：中间 199 帧计入 skipped，而不是缓冲起来。
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().skipped == kFlood - 1);
    CHECK(merger->stats().unpaired == 0);
    CHECK(merger->stats().skipped + merger->stats().unpaired >= kFlood - 1);

    // 低频路补一帧（与高频最新帧差 5 ms，落在窗口内）：立刻合并且只有一帧。
    MakeFrame(frame_b, kPayload, kFlood * 1000000ull - 5000000ull, 0xB3);
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 2);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey expected[] = {{kFlood * 1000000ull, 0xA1},
                                {kFlood * 1000000ull - 5000000ull, 0xB3}};
    CHECK(CheckMerged(merged, kFlood * 1000000ull, expected));

    // 不再有隐藏积压：连 Poll 多次都不产出，计数也不再涨。
    for (int i = 0; i < 4; ++i) {
        CHECK(merger->Poll() == 0);
    }
    CHECK(merger->stats().merged == 2);
    CHECK(merger->stats().skipped == kFlood - 1);
    CHECK(merger->stats().unpaired == 0);
    CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
}

// --------------------------------------------------------- 5. 三路缺一路

void TestThreeInputsMissingOne() {
    std::printf("[case] three inputs, one silent -> no output; all three -> merged in order\n");
    auto a = MakeInputPort("tri_a");
    auto b = MakeInputPort("tri_b");
    auto c = MakeInputPort("tri_c");
    CHECK(a.has_value());
    CHECK(b.has_value());
    CHECK(c.has_value());
    if (!a.has_value() || !b.has_value() || !c.has_value()) {
        return;
    }

    const uint64_t window = 20ull * 1000 * 1000;  // 20 ms
    auto merger = Merger::Create(MakeMergerOptions("tri_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->AddInput(c->name, c->opts));
    CHECK(merger->Poll() == 0);  // Start
    CHECK(merger->output_options().payload_bytes == Merger::kHeaderBytes + 3 * kPayload);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    uint8_t frame_c[kPayload];
    std::vector<uint8_t> buf;
    MergedFrame merged;

    // 只有两路有数据：不输出。
    MakeFrame(frame_a, kPayload, 1000000000ull, 0xA1);
    MakeFrame(frame_b, kPayload, 1000000000ull, 0xB2);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 0);
    CHECK(merger->stats().merged == 0);
    CHECK(merger->stats().unpaired == 0);  // 本轮刚读入
    buf.assign(sub->payload_bytes(), 0);
    CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);

    // 缺的那一路一直不来：两帧各自超期丢弃，各计一次 unpaired。
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    CHECK(merger->Poll() == 0);
    CHECK(merger->stats().unpaired == 2);
    CHECK(merger->stats().merged == 0);

    // 三路补齐：立刻合并，输出体按 AddInput 顺序排列。
    MakeFrame(frame_a, kPayload, 2000000000ull, 0xA3);
    MakeFrame(frame_b, kPayload, 2000000000ull, 0xB4);
    MakeFrame(frame_c, kPayload, 2000000000ull, 0xC5);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(c->publisher.Publish(frame_c, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().unpaired == 2);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey expected[] = {
        {2000000000ull, 0xA3}, {2000000000ull, 0xB4}, {2000000000ull, 0xC5}};
    CHECK(CheckMerged(merged, 2000000000ull, expected));
}

// --------------------------------------------------- 6. 输出是普通通道

void TestOutputIsOrdinaryChannel() {
    std::printf("[case] output is an ordinary channel: several subscribers, layout checked\n");
    auto a = MakeInputPort("sub_a");
    auto b = MakeInputPort("sub_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    auto merger = Merger::Create(MakeMergerOptions("sub_out", kWindowNs));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);  // Start

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];

    // 合并 #1：此时还没有订阅者。
    MakeFrame(frame_a, kPayload, 0, 0xA1);
    MakeFrame(frame_b, kPayload, 0, 0xB2);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);

    const ChannelOptions out_opts = merger->output_options();
    auto s1 = Subscriber::Open(out_opts);
    auto s2 = Subscriber::Open(out_opts);
    CHECK(s1.has_value());
    CHECK(s2.has_value());
    if (!s1.has_value() || !s2.has_value()) {
        return;
    }
    CHECK(s1->id() != s2->id());

    // 打开时游标在 latest：要读到数据必须先有新的一帧输出。
    MakeFrame(frame_a, kPayload, 1000000ull, 0xA3);
    MakeFrame(frame_b, kPayload, 1000000ull, 0xB4);
    CHECK(a->publisher.Publish(frame_a, kPayload));
    CHECK(b->publisher.Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);

    MergedFrame m1;
    MergedFrame m2;
    std::vector<uint8_t> buf1;
    std::vector<uint8_t> buf2;
    CHECK(ReadMerged(&*s1, &buf1, &m1));
    CHECK(ReadMerged(&*s2, &buf2, &m2));
    const SlotKey expected[] = {{1000000ull, 0xA3}, {1000000ull, 0xB4}};
    CHECK(CheckMerged(m1, 1000000ull, expected));
    CHECK(CheckMerged(m2, 1000000ull, expected));
    CHECK(buf1 == buf2);  // 两个订阅者拿到的是同一帧

    // 第三个订阅者在两帧之后才打开：kLatest 不补历史，等下一帧。
    auto s3 = Subscriber::Open(out_opts);
    CHECK(s3.has_value());
    if (s3.has_value()) {
        MakeFrame(frame_a, kPayload, 2000000ull, 0xA5);
        MakeFrame(frame_b, kPayload, 2000000ull, 0xB6);
        CHECK(a->publisher.Publish(frame_a, kPayload));
        CHECK(b->publisher.Publish(frame_b, kPayload));
        CHECK(merger->Poll() == 1);
        MergedFrame m3;
        std::vector<uint8_t> buf3;
        CHECK(ReadMerged(&*s3, &buf3, &m3));
        const SlotKey third[] = {{2000000ull, 0xA5}, {2000000ull, 0xB6}};
        CHECK(CheckMerged(m3, 2000000ull, third));
    }

    // 布局错配一律打不开：段头记录的实际布局必须完全匹配。
    ChannelOptions wrong = out_opts;
    wrong.payload_bytes += 8;
    CHECK(!Subscriber::Open(wrong).has_value());
    wrong = out_opts;
    wrong.depth *= 2;
    CHECK(!Subscriber::Open(wrong).has_value());
    wrong = out_opts;
    wrong.max_subscribers -= 1;
    CHECK(!Subscriber::Open(wrong).has_value());
}

// --------------------------------------------------------- 7. 装配期校验

void TestOptionsAndWiring() {
    std::printf("[case] assembly-time validation: options, duck typing, freeze after Start\n");
    const MergerOptions base = MakeMergerOptions("val_out", kWindowNs);

    MergerOptions bad = base;
    bad.output_channel.clear();
    CHECK(!Merger::Create(bad).has_value());

    bad = base;
    bad.payload_bytes = 7;  // 装不下 8 B 时间戳
    CHECK(!Merger::Create(bad).has_value());

    bad = base;
    bad.payload_bytes = 0;
    CHECK(!Merger::Create(bad).has_value());

    bad = base;
    bad.depth = 3;  // 不是 2 的幂
    CHECK(!Merger::Create(bad).has_value());

    bad = base;
    bad.depth = 0;
    CHECK(!Merger::Create(bad).has_value());

    // 默认构造的 Merger 是惰性的：退化路径必须安全，不能崩。
    Merger idle;
    CHECK(!idle.started());
    CHECK(!idle.output_ready());
    const ChannelOptions some =
        MakeChannel(UniqueName("val_in"), kPayload, kDepth, kSubs, Delivery::kLatest);
    CHECK(!idle.AddInput(some.name, some));  // 没配输出通道
    CHECK(idle.Poll() == 0);
    CHECK(!idle.started());
    CHECK(!idle.output_ready());
    CHECK(idle.stats().merged == 0);

    auto a = MakeInputPort("val_a");
    auto b = MakeInputPort("val_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    auto merger = Merger::Create(base);
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }

    // 输入通道不存在 -> 失败（Subscriber::Open 会拒绝）。
    const ChannelOptions missing =
        MakeChannel(UniqueName("val_missing"), kPayload, kDepth, kSubs, Delivery::kLatest);
    CHECK(!merger->AddInput(missing.name, missing));
    // 空名字。
    CHECK(!merger->AddInput("", a->opts));
    // channel_name 与 in_opts.name 打架。
    CHECK(!merger->AddInput(UniqueName("val_alias"), a->opts));
    // 载荷尺寸与输出定长槽不一致。
    ChannelOptions wide = a->opts;
    wide.payload_bytes = kPayload * 2;
    CHECK(!merger->AddInput(a->name, wide));
    // 自环：把输出通道当输入（即使输出段还没建，也必须在 Open 之前拒掉）。
    const ChannelOptions self =
        MakeChannel(base.output_channel, kPayload, kDepth, kSubs, Delivery::kLatest);
    CHECK(!merger->AddInput(base.output_channel, self));
    // 失败的装配不能留下半加入的输入。
    CHECK(merger->input_count() == 0);

    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(!merger->AddInput(a->name, a->opts));  // 重名
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->input_count() == 2);

    // Start 之前可以继续加；Start 之后输入集合冻结。
    const ChannelOptions prospective = merger->output_options();
    CHECK(prospective.payload_bytes == Merger::kHeaderBytes + 2 * kPayload);
    CHECK(prospective.depth == base.depth);
    CHECK(prospective.delivery == Delivery::kLatest);

    CHECK(merger->Poll() == 0);  // Start
    CHECK(merger->started());
    CHECK(merger->output_ready());

    auto c = MakeInputPort("val_c");
    CHECK(c.has_value());
    if (c.has_value()) {
        CHECK(!merger->AddInput(c->name, c->opts));
    }
    CHECK(merger->input_count() == 2);

    // 输出通道重名（别的发布者先占了）：Start 失败，Poll 恒返回 0，且不崩。
    {
        const MergerOptions taken = MakeMergerOptions("val_taken", kWindowNs);
        auto blocker = Publisher::Create(
            MakeChannel(taken.output_channel, Merger::kHeaderBytes + kPayload, kDepth,
                        Merger::kOutputMaxSubscribers, Delivery::kLatest));
        CHECK(blocker.has_value());

        auto blocked = Merger::Create(taken);
        CHECK(blocked.has_value());
        if (blocked.has_value()) {
            CHECK(blocked->AddInput(a->name, a->opts));  // 1 路 -> 输出槽 80 B
            CHECK(blocked->Poll() == 0);
            CHECK(blocked->started());
            CHECK(!blocked->output_ready());
            CHECK(blocked->Poll() == 0);  // 失败后保持惰性
        }
    }
}

// --------------------------------------------- 8. kQueue 上游不反压

void TestQueueInputDoesNotBackPressure() {
    std::printf("[case] kQueue upstream: merger reads newest and releases the watermark\n");
    // kQueue 通道不覆盖未消费的帧：水位卡住时写者的 Publish 会失败。Merger 必须
    // 把游标推到 latest，否则一个"只看最新帧"的消费者会把上游整个卡死。
    constexpr size_t kSmallDepth = 4;
    auto a = MakeInputPort("q_a", Delivery::kQueue, kSmallDepth);
    auto b = MakeInputPort("q_b", Delivery::kQueue, kSmallDepth);
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    auto merger = Merger::Create(MakeMergerOptions("q_out", kWindowNs));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);  // Start

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    std::vector<uint8_t> buf;
    MergedFrame merged;

    // 把两个环都灌满（depth = 4）。
    for (uint64_t i = 0; i < kSmallDepth; ++i) {
        MakeFrame(frame_a, kPayload, i * 1000000ull, 0xA1);
        MakeFrame(frame_b, kPayload, i * 1000000ull, 0xB2);
        CHECK(a->publisher.Publish(frame_a, kPayload));
        CHECK(b->publisher.Publish(frame_b, kPayload));
    }
    // 环满：第 5 帧必须被拒（这就是下面"Merger 释放了水位"的对照）。
    MakeFrame(frame_a, kPayload, 900000000ull, 0xA1);
    CHECK(!a->publisher.Publish(frame_a, kPayload));

    // 一次合并后，两路游标都被推到 latest，水位释放。
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().skipped == 0);  // 首次读取只建立基线，不回溯
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey first[] = {{(kSmallDepth - 1) * 1000000ull, 0xA1},
                             {(kSmallDepth - 1) * 1000000ull, 0xB2}};
    CHECK(CheckMerged(merged, (kSmallDepth - 1) * 1000000ull, first));

    // 再灌满一轮必须全部成功——失败就说明 Merger 把上游卡住了。
    for (uint64_t i = 1; i <= kSmallDepth; ++i) {
        MakeFrame(frame_a, kPayload, 10000000ull + i * 1000000ull, 0xA3);
        MakeFrame(frame_b, kPayload, 10000000ull + i * 1000000ull, 0xB4);
        CHECK(a->publisher.Publish(frame_a, kPayload));
        CHECK(b->publisher.Publish(frame_b, kPayload));
    }
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 2);
    // 第二轮前 3 帧被跳过（每路 3 帧），按序号差计入 skipped。
    CHECK(merger->stats().skipped == 6);
    CHECK(ReadMerged(&*sub, &buf, &merged));
    const SlotKey second[] = {{10000000ull + kSmallDepth * 1000000ull, 0xA3},
                              {10000000ull + kSmallDepth * 1000000ull, 0xB4}};
    CHECK(CheckMerged(merged, 10000000ull + kSmallDepth * 1000000ull, second));
}

void TestEmptyPollDoesNotFreeze() {
    std::printf("[case] empty Poll before AddInput must not freeze the merger\n");
    auto a = MakeInputPort("empty_a");
    auto b = MakeInputPort("empty_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }
    auto merger = Merger::Create(MakeMergerOptions("empty_out", kWindowNs));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->Poll() == 0);
    CHECK(!merger->started());
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);
    CHECK(merger->started());
    CHECK(merger->output_ready());
}

void TestCorruptIsNotEmpty() {
    const std::string in_a = UniqueName("ca");
    const std::string in_b = UniqueName("cb");
    ChannelOptions opts_a = MakeChannel(in_a, kPayload, kDepth, kSubs, Delivery::kLatest);
    ChannelOptions opts_b = MakeChannel(in_b, kPayload, kDepth, kSubs, Delivery::kLatest);
    opts_a.integrity = keel::Integrity::kOn;
    opts_b.integrity = keel::Integrity::kOn;
    auto pub_a = Publisher::Create(opts_a);
    auto pub_b = Publisher::Create(opts_b);
    CHECK(pub_a.has_value());
    CHECK(pub_b.has_value());
    if (!pub_a.has_value() || !pub_b.has_value()) {
        return;
    }
    MergerOptions mopts = MakeMergerOptions("corrupt", kWindowNs);
    auto merger = Merger::Create(mopts);
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(in_a, opts_a));
    CHECK(merger->AddInput(in_b, opts_b));

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    MakeFrame(frame_a, kPayload, 1000, 0xA1);
    MakeFrame(frame_b, kPayload, 1000, 0xB1);
    CHECK(pub_a->Publish(frame_a, kPayload));
    CHECK(pub_b->Publish(frame_b, kPayload));
    CHECK(merger->Poll() == 1);
    CHECK(merger->stats().merged == 1);
    CHECK(merger->stats().corrupt == 0);

    MakeFrame(frame_a, kPayload, 2000, 0xA2);
    CHECK(pub_a->Publish(frame_a, kPayload));
    const size_t readers = keel::dp::WithDebugReaders(kSubs);
    const size_t bytes =
        keel::dp::Ring::RequiredBytes(kDepth, kPayload, readers, true);
    auto seg = keel::pal::ShmSegment::Open(keel::detail::SegmentName(in_a), bytes);
    CHECK(seg.has_value());
    if (seg.has_value()) {
        const keel::dp::RingLayout layout =
            keel::dp::ComputeLayout(kDepth, kPayload, readers, true);
        // 第二帧序号是 1，落在槽 1；翻槽 0 只会改到已经消费过的旧帧。
        const size_t slot = 1u & (kDepth - 1u);
        static_cast<std::byte*>(seg->data())[layout.off_payload + slot * kPayload + 8] ^=
            std::byte{0x01};
    }
    CHECK(merger->Poll() == 0);
    CHECK(merger->stats().corrupt >= 1);
    CHECK(merger->stats().merged == 1);
}

void TestMergeFromRuntime() {
    const std::string lidar = UniqueName("rt_lidar");
    const std::string camera = UniqueName("rt_camera");
    const std::string fused = UniqueName("rt_fused");

    keel::deploy::ChannelSpec lidar_ch;
    lidar_ch.name = lidar;
    lidar_ch.payload_bytes = kPayload;
    lidar_ch.history = kDepth;
    lidar_ch.delivery = keel::deploy::Delivery::kQueue;
    lidar_ch.subscribers = 2;
    keel::deploy::ChannelSpec camera_ch = lidar_ch;
    camera_ch.name = camera;
    keel::deploy::ChannelSpec fused_ch;
    fused_ch.name = fused;
    fused_ch.payload_bytes = 16 + 2 * kPayload;
    fused_ch.history = kDepth;
    fused_ch.delivery = keel::deploy::Delivery::kLatest;
    fused_ch.subscribers = 1;
    fused_ch.merge_from = {lidar, camera};

    keel::deploy::ComponentSpec lidar_pub;
    lidar_pub.name = "lidar_pub";
    lidar_pub.process = "ecu";
    lidar_pub.outputs = {lidar};
    lidar_pub.period_ms = 10;
    lidar_pub.wcet_us = 100;
    keel::deploy::ComponentSpec camera_pub = lidar_pub;
    camera_pub.name = "camera_pub";
    camera_pub.outputs = {camera};
    keel::deploy::ComponentSpec fusion;
    fusion.name = "fusion";
    fusion.process = "ecu";
    fusion.inputs = {fused};
    fusion.period_ms = 10;
    fusion.wcet_us = 100;

    keel::deploy::GraphSpec graph;
    graph.channels = {lidar_ch, camera_ch, fused_ch};
    graph.components = {lidar_pub, camera_pub, fusion};

    std::string error;
    auto ctx = keel::Context::Build(graph, "ecu", &error);
    CHECK(ctx.has_value());
    if (!ctx.has_value()) {
        std::printf("    Build failed: %s\n", error.c_str());
        return;
    }
    CHECK(ctx->has_mergers());
    auto* lidar_comp = ctx->For("lidar_pub");
    auto* camera_comp = ctx->For("camera_pub");
    auto* fusion_in = ctx->For("fusion");
    CHECK(lidar_comp != nullptr);
    CHECK(camera_comp != nullptr);
    CHECK(fusion_in != nullptr);
    if (lidar_comp == nullptr || camera_comp == nullptr || fusion_in == nullptr) {
        return;
    }
    auto* lidar_out = lidar_comp->Publish(lidar.c_str());
    auto* camera_out = camera_comp->Publish(camera.c_str());
    CHECK(lidar_out != nullptr);
    CHECK(camera_out != nullptr);
    if (lidar_out == nullptr || camera_out == nullptr) {
        return;
    }

    uint8_t frame_a[kPayload];
    uint8_t frame_b[kPayload];
    MakeFrame(frame_a, kPayload, 1000, 0xA1);
    MakeFrame(frame_b, kPayload, 1000, 0xB1);
    CHECK(lidar_out->Publish(frame_a, kPayload));
    CHECK(camera_out->Publish(frame_b, kPayload));
    CHECK(ctx->PollMergers() == 1);

    uint8_t merged[16 + 2 * kPayload] = {};
    auto* sub = fusion_in->Subscribe(fused.c_str());
    CHECK(sub != nullptr);
    if (sub == nullptr) {
        return;
    }
    uint64_t seq = 0;
    CHECK(sub->Read(merged, sizeof(merged), &seq) == ReadStatus::kOk);
    CHECK(LoadLe64(merged) == 1000);
}

}  // namespace

int main() {
    std::printf("keel merger tests\n");
    TestTwoInputsSameTimestamp();
    TestWindowAlignment();
    TestSingleInputDoesNotBlock();
    TestHighRateDoesNotPileUp();
    TestThreeInputsMissingOne();
    TestOutputIsOrdinaryChannel();
    TestOptionsAndWiring();
    TestQueueInputDoesNotBackPressure();
    TestEmptyPollDoesNotFreeze();
    TestCorruptIsNotEmpty();
    TestMergeFromRuntime();

    if (g_failures == 0) {
        std::printf("PASS: all merger tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
