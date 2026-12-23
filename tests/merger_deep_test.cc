// Merger（多写者汇聚）深层验收：时间对齐窗口、窗口边界、掉队写者、时间戳倒退、
// 跨进程、并发写者、撕裂输入。与 merger_test.cc 的分工：
//
//   - merger_test  验证"装配契约 + 基本对齐 + 不堆积"（8 个用例，两个写者为主）；
//   - 本文件验证**边界与失败模式**，每条用例对应 docs/68-merger.md 里的一条设计
//     边界，尤其是 merger_test 没有触发的路径：
//
//   1. 3 路，时间戳错开 0 / 1 / 10 / 11 个周期：哪些帧被合并、哪一帧被丢掉、
//      丢掉之后剩下的帧还能不能等到掉队者；
//   2. 窗口边界：恰好 == window 合并（闭区间），恰好 window + 1 ns 不合并，
//      以及"方向无关"（谁是新的一侧不影响判定）；
//   3. window == 0：退化成"只合并同一次 Poll 里一起读到的帧"，跨 Poll 必超期；
//   4. 写者掉队 100 ms（窗口 50 ms）：Poll 不阻塞、不拿旧帧凑数、超期会丢弃，
//      恢复后只用新帧重新对齐；
//   5. 时间戳倒退：照常参与对齐（merged_ts 会倒退），超窗时丢最旧，
//      Stats::regressed 计数（这是"时钟回拨"与"传感器掉线"的唯一区分信号）；
//   6. 跨进程：父进程一个写者、子进程一个写者，合并结果逐字节正确；
//   7. 并发：3 个写线程同时写，合并帧的每个槽位都必须是**某一帧的完整拷贝**，
//      下游读不到 kTorn；
//   8. 撕裂输入：depth=1 的输入在 ReadLatest 上必然撕裂，半帧绝不能发布；
//   9. 单路：退化为"加 16 B 头的转发"，每轮一帧；一次 Poll 前灌多帧只取最新。
//
// 断言分两类：
//   - **内容断言**：逐字节确定（槽位时间戳、帧内序号、填充图案、头字段）；
//   - **计数断言**：统计量的精确值（merged / unpaired / skipped / regressed）。
// 只有"墙钟等待预算"相关的断言用宽区间：调度抖动不可控，但区间仍然写成
// "阻塞实现不可能满足"——例如 50 次 Poll 的总耗时必须 < 1 s，而"每轮等满
// 50 ms 窗口"的实现至少 2.5 s。
//
// 帧内序号由 PublishFrame 逐路 +1 生成：merger 的 skipped 用环形缓冲序号差统计，
// 测试若让同一路的序号跳号，会被自己计成"跳过一帧"——那不是被测代码的错。
//
// 每个用例使用独立通道名（共享内存段名唯一），互不污染。
// 退出码 0 表示全部通过。

#include "keel/channel.h"
#include "keel/merger.h"

#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstddef>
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

#define CHECK_MSG(cond, ...)                                              \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s: ", __FILE__, __LINE__, #cond); \
            std::printf(__VA_ARGS__);                                     \
            std::printf("\n");                                            \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

constexpr size_t kPayload = 64;               // 单路载荷（前 8 B 时间戳，8..15 序号）
constexpr size_t kDepth = 8;                  // 输入通道默认槽位数
constexpr size_t kSubs = 2;                   // 输入通道读者槽位：Merger 占 1
constexpr uint64_t kPeriod = 1000ull * 1000;  // 1 ms：用例里的"传感器周期"

using keel::ChannelOptions;
using keel::Delivery;
using keel::Merger;
using keel::MergerOptions;
using keel::Publisher;
using keel::Subscriber;
using keel::dp::ReadStatus;

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

void SleepMs(uint64_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

/// 每次调用产生一个新通道名：同一进程内跑多轮、或多个用例并行都不冲突。
std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    return std::string("keel_mrgd_") + tag + "_" + std::to_string(::getpid()) + "_" +
           std::to_string(NowNs()) + "_" + std::to_string(counter);
}

// 帧内多字节字段一律小端（与 merger.h 的约定一致）。
void StoreLe64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[static_cast<size_t>(i)] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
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

/// 帧体填充：由**帧序号**决定，所以"两帧拼出来的半帧"必然在某个字节上对不上。
/// 这比填固定 tag 强：固定 tag 只能发现"两路串了"，发现不了"同一路的新旧两帧拼了"。
uint8_t PatternByte(uint64_t seq, size_t i) {
    return static_cast<uint8_t>(((seq * 131u) + (i * 7u)) & 0xFFu);
}

void MakeFrame(uint8_t* out, size_t len, uint64_t ts_ns, uint64_t seq) {
    std::memset(out, 0, len);
    StoreLe64(out, ts_ns);
    StoreLe64(out + 8, seq);
    for (size_t i = 16; i < len; ++i) {
        out[i] = PatternByte(seq, i);
    }
}

struct Frame {
    uint64_t ts = 0;
    uint64_t seq = 0;
};

/// 解一路槽位：时间戳 + 序号 + 全帧填充必须自洽。返回 false 即"半帧"。
bool DecodeSlot(const uint8_t* slot, size_t len, Frame* out) {
    if (slot == nullptr || out == nullptr || len < 16) {
        return false;
    }
    out->ts = LoadLe64(slot);
    out->seq = LoadLe64(slot + 8);
    for (size_t i = 16; i < len; ++i) {
        if (slot[i] != PatternByte(out->seq, i)) {
            std::printf("    slot is mixed at byte %llu (ts=%llu seq=%llu)\n",
                        static_cast<unsigned long long>(i),
                        static_cast<unsigned long long>(out->ts),
                        static_cast<unsigned long long>(out->seq));
            return false;
        }
    }
    return true;
}

struct MergedFrame {
    uint64_t ts = 0;
    uint32_t stride = 0;
    uint32_t count = 0;
    const uint8_t* body = nullptr;
};

bool DecodeMerged(const uint8_t* buf, size_t len, MergedFrame* out) {
    if (buf == nullptr || out == nullptr || len < Merger::kHeaderBytes) {
        return false;
    }
    out->ts = LoadLe64(buf);
    out->stride = LoadLe32(buf + 8);
    out->count = LoadLe32(buf + 12);
    if (out->stride == 0 || out->count == 0) {
        return false;
    }
    const size_t body = static_cast<size_t>(out->stride) * out->count;
    if (Merger::kHeaderBytes + body != len) {
        return false;
    }
    out->body = buf + Merger::kHeaderBytes;
    return true;
}

bool CheckShape(const MergedFrame& merged, size_t expect_count) {
    if (merged.stride != kPayload) {
        std::printf("    stride=%u, want %llu\n", static_cast<unsigned>(merged.stride),
                    static_cast<unsigned long long>(kPayload));
        return false;
    }
    if (merged.count != expect_count || merged.body == nullptr) {
        std::printf("    count=%u, want %llu\n", static_cast<unsigned>(merged.count),
                    static_cast<unsigned long long>(expect_count));
        return false;
    }
    return true;
}

/// 逐字节校验：每路槽位必须是 expected[i] 那一帧，合并时刻必须是各槽位最大值，
/// 且时间差不超过窗口。
bool CheckMergedExact(const MergedFrame& merged, uint64_t window, const Frame* expected,
                      size_t n) {
    if (!CheckShape(merged, n)) {
        return false;
    }
    uint64_t oldest = 0;
    uint64_t newest = 0;
    for (size_t i = 0; i < n; ++i) {
        Frame got;
        if (!DecodeSlot(merged.body + i * merged.stride, merged.stride, &got)) {
            std::printf("    slot %llu is not a complete frame\n",
                        static_cast<unsigned long long>(i));
            return false;
        }
        if (got.ts != expected[i].ts || got.seq != expected[i].seq) {
            std::printf("    slot %llu ts/seq = %llu/%llu, want %llu/%llu\n",
                        static_cast<unsigned long long>(i),
                        static_cast<unsigned long long>(got.ts),
                        static_cast<unsigned long long>(got.seq),
                        static_cast<unsigned long long>(expected[i].ts),
                        static_cast<unsigned long long>(expected[i].seq));
            return false;
        }
        if (i == 0 || got.ts < oldest) {
            oldest = got.ts;
        }
        if (i == 0 || got.ts > newest) {
            newest = got.ts;
        }
    }
    if (merged.ts != newest) {
        std::printf("    merged ts=%llu, want max slot ts=%llu\n",
                    static_cast<unsigned long long>(merged.ts),
                    static_cast<unsigned long long>(newest));
        return false;
    }
    if (newest - oldest > window) {
        std::printf("    span=%llu exceeds window %llu\n",
                    static_cast<unsigned long long>(newest - oldest),
                    static_cast<unsigned long long>(window));
        return false;
    }
    return true;
}

/// 不预设内容，只校验"这一帧是自洽的"：每槽完整、合并时刻是最大槽位时间戳、
/// 时间差在窗口内。并发/撕裂用例用它。
bool CheckMergedConsistent(const MergedFrame& merged, size_t n, uint64_t window, Frame* slots) {
    if (!CheckShape(merged, n)) {
        return false;
    }
    uint64_t oldest = 0;
    uint64_t newest = 0;
    for (size_t i = 0; i < n; ++i) {
        if (!DecodeSlot(merged.body + i * merged.stride, merged.stride, &slots[i])) {
            std::printf("    slot %llu is not a complete frame\n",
                        static_cast<unsigned long long>(i));
            return false;
        }
        if (i == 0 || slots[i].ts < oldest) {
            oldest = slots[i].ts;
        }
        if (i == 0 || slots[i].ts > newest) {
            newest = slots[i].ts;
        }
    }
    if (merged.ts != newest) {
        std::printf("    merged ts=%llu, want max slot ts=%llu\n",
                    static_cast<unsigned long long>(merged.ts),
                    static_cast<unsigned long long>(newest));
        return false;
    }
    if (newest - oldest > window) {
        std::printf("    span=%llu exceeds window %llu\n",
                    static_cast<unsigned long long>(newest - oldest),
                    static_cast<unsigned long long>(window));
        return false;
    }
    return true;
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

MergerOptions MakeMergerOptions(const char* tag, uint64_t window_ns) {
    MergerOptions opts;
    opts.output_channel = UniqueName(tag);
    opts.payload_bytes = kPayload;
    opts.depth = 16;
    opts.sync_window_ns = window_ns;
    return opts;
}

/// 一路输入：通道名 + 建通道用的布局 + 发布端 + 下一帧序号。
struct InputPort {
    std::string name;
    ChannelOptions opts;
    Publisher publisher;
    uint64_t next_seq = 0;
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

/// 发布一帧，返回这一帧的序号。序号每路 +1（连续）：merger 的 skipped 用环形缓冲
/// 序号差统计，测试必须喂连续的序号，否则缺口会被计成"跳过了中间帧"。
uint64_t PublishFrame(InputPort* port, uint64_t ts_ns) {
    const uint64_t seq = port->next_seq++;
    uint8_t frame[kPayload];
    MakeFrame(frame, kPayload, ts_ns, seq);
    CHECK_MSG(port->publisher.Publish(frame, kPayload), "publish 失败（%s）",
              port->name.c_str());
    return seq;
}

std::optional<Subscriber> OpenOutput(const Merger& merger) {
    return Subscriber::Open(merger.output_options());
}

/// 以普通订阅者身份读一帧合并结果。返回 kOk 表示解码成功。
ReadStatus ReadMerged(Subscriber* sub, std::vector<uint8_t>* buf, MergedFrame* frame) {
    buf->assign(sub->payload_bytes(), 0);
    const ReadStatus st = sub->Read(buf->data(), buf->size());
    if (st != ReadStatus::kOk) {
        return st;
    }
    return DecodeMerged(buf->data(), buf->size(), frame) ? ReadStatus::kOk
                                                        : ReadStatus::kTooSmall;
}

// ------------------------------------------------- 1. 三路的时间戳偏移

void TestThreeWriterOffsets() {
    std::printf("[case] 3 writers, offsets 0/1/10/11 periods (window = 10 periods)\n");
    auto a = MakeInputPort("off_a");
    auto b = MakeInputPort("off_b");
    auto c = MakeInputPort("off_c");
    CHECK(a.has_value());
    CHECK(b.has_value());
    CHECK(c.has_value());
    if (!a.has_value() || !b.has_value() || !c.has_value()) {
        return;
    }
    a->next_seq = 100;
    b->next_seq = 200;
    c->next_seq = 300;

    const uint64_t window = 10 * kPeriod;  // 10 ms
    auto merger = Merger::Create(MakeMergerOptions("off_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->AddInput(c->name, c->opts));
    CHECK(merger->Poll() == 0);  // 隐式 Start

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame expect[3];

    // (a) 偏移 0：三路同一时刻，一次 Poll 合并。
    {
        const uint64_t t = 100 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t);
        const uint64_t sc = PublishFrame(&*c, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t, sb};
        expect[2] = Frame{t, sc};
        CHECK(CheckMergedExact(merged, window, expect, 3));
        CHECK(merger->stats().merged == 1);
        CHECK(merger->stats().unpaired == 0);
        CHECK(merger->stats().skipped == 0);
        CHECK(merger->stats().regressed == 0);
    }

    // (b) 偏移 1 个周期：仍在窗口内，合并时刻取最大值（A 是最旧的）。
    {
        const uint64_t t = 200 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t + 1 * kPeriod);
        const uint64_t sc = PublishFrame(&*c, t + 1 * kPeriod);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t + 1 * kPeriod, sb};
        expect[2] = Frame{t + 1 * kPeriod, sc};
        CHECK(CheckMergedExact(merged, window, expect, 3));
        CHECK(merged.ts == t + 1 * kPeriod);
        CHECK(merger->stats().merged == 2);
        CHECK(merger->stats().unpaired == 0);
    }

    // (c) 偏移恰好 10 个周期 == window：闭区间，仍然合并。
    {
        const uint64_t t = 300 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t + 5 * kPeriod);
        const uint64_t sc = PublishFrame(&*c, t + 10 * kPeriod);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t + 5 * kPeriod, sb};
        expect[2] = Frame{t + 10 * kPeriod, sc};
        CHECK(CheckMergedExact(merged, window, expect, 3));
        CHECK(merged.ts == t + 10 * kPeriod);
        CHECK(merger->stats().merged == 3);
        CHECK(merger->stats().unpaired == 0);
    }

    // (d) 偏移 11 个周期 > window：丢掉最旧的 A（unpaired+1），B/C 留着等它。
    uint64_t sb_pending = 0;
    uint64_t sc_pending = 0;
    {
        const uint64_t t = 400 * kPeriod;
        PublishFrame(&*a, t);
        sb_pending = PublishFrame(&*b, t + 11 * kPeriod);
        sc_pending = PublishFrame(&*c, t + 11 * kPeriod);
        CHECK(merger->Poll() == 0);
        CHECK(merger->stats().merged == 3);
        CHECK(merger->stats().unpaired == 1);
        CHECK(merger->stats().skipped == 0);
        buf.assign(buf.size(), 0);
        CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);  // 没有输出
    }

    // (d') A 追上来（用同一个时刻）：B/C 还在，立刻合并，且槽位是新帧而不是被丢的旧帧。
    {
        const uint64_t t = 400 * kPeriod + 11 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};  // 新帧（旧帧 seq = sa - 1 已被丢掉）
        expect[1] = Frame{t, sb_pending};
        expect[2] = Frame{t, sc_pending};
        CHECK(CheckMergedExact(merged, window, expect, 3));
        CHECK(merger->stats().merged == 4);
        CHECK(merger->stats().unpaired == 1);
        CHECK(merger->stats().skipped == 0);
    }

    // (e) 永久错位：每轮 A 落后 11 个周期 -> 每轮丢 A，B/C 被下一轮顶掉。
    //     3 轮后 unpaired +3、skipped +4（第 1 轮 B/C 没有旧帧可顶），merged 不变。
    {
        const uint64_t merged_before = merger->stats().merged;
        const uint64_t unpaired_before = merger->stats().unpaired;
        const uint64_t skipped_before = merger->stats().skipped;
        for (uint64_t r = 0; r < 3; ++r) {
            const uint64_t t = 500 * kPeriod + r * 11 * kPeriod;
            PublishFrame(&*a, t);
            PublishFrame(&*b, t + 11 * kPeriod);
            PublishFrame(&*c, t + 11 * kPeriod);
            CHECK(merger->Poll() == 0);
        }
        CHECK(merger->stats().merged == merged_before);
        CHECK(merger->stats().unpaired == unpaired_before + 3);
        CHECK(merger->stats().skipped == skipped_before + 4);
        buf.assign(buf.size(), 0);
        CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
    }
}

// --------------------------------------------- 2. 窗口边界（== window / +1 ns）

void TestWindowBoundaryExactAndOneNanosecondOver() {
    std::printf("[case] window boundary: exactly == window merges, window+1ns does not\n");
    auto a = MakeInputPort("wb_a");
    auto b = MakeInputPort("wb_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }
    a->next_seq = 10;
    b->next_seq = 20;

    const uint64_t window = 10 * kPeriod;
    auto merger = Merger::Create(MakeMergerOptions("wb_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame expect[2];

    // (a) 差恰好 window：闭区间 -> 合并。
    {
        const uint64_t t = 1000 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t + window);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t + window, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merger->stats().merged == 1);
        CHECK(merger->stats().unpaired == 0);
    }

    // (b) 差 window + 1 ns：不合并，丢最旧的 A（unpaired+1），B 留着。
    uint64_t sb_pending = 0;
    {
        const uint64_t t = 2000 * kPeriod;
        PublishFrame(&*a, t);
        sb_pending = PublishFrame(&*b, t + window + 1);
        CHECK(merger->Poll() == 0);
        CHECK(merger->stats().merged == 1);
        CHECK(merger->stats().unpaired == 1);
        buf.assign(buf.size(), 0);
        CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
    }

    // (c) A 补一帧到 B 的 1 ns 之内：留下的 B 立刻派上用场。
    {
        const uint64_t t = 2000 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t + window);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t + window, sa};
        expect[1] = Frame{t + window + 1, sb_pending};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merger->stats().merged == 2);
        CHECK(merger->stats().unpaired == 1);
    }

    // (d) 方向无关：新的一侧在前，判定只看 |差|。
    {
        const uint64_t t = 3000 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t + 1);
        const uint64_t sb = PublishFrame(&*b, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t + 1, sa};
        expect[1] = Frame{t, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merged.ts == t + 1);  // 合并时刻是最大值，与 AddInput 顺序无关
        CHECK(merger->stats().merged == 3);
        CHECK(merger->stats().unpaired == 1);
        CHECK(merger->stats().skipped == 0);
    }
}

// ------------------------------------------------- 3. window == 0 的退化语义

void TestZeroWindow() {
    std::printf("[case] zero window: only frames read in the same Poll can merge\n");
    auto a = MakeInputPort("zw_a");
    auto b = MakeInputPort("zw_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }
    a->next_seq = 10;
    b->next_seq = 20;

    auto merger = Merger::Create(MakeMergerOptions("zw_out", 0));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame expect[2];

    // (a) 同一轮读到、时间戳相同 -> 合并（span == 0 <= 0）。
    {
        const uint64_t t = 5000 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t, sb};
        CHECK(CheckMergedExact(merged, 0, expect, 2));
    }

    // (b) 分两轮到：A 的帧在下一轮已经"等超 0 ns"，被丢弃（unpaired+1）。
    {
        const uint64_t t = 6000 * kPeriod;
        PublishFrame(&*a, t);
        CHECK(merger->Poll() == 0);  // A 待合并，B 没有
        SleepMs(1);                  // 保证 now - arrival > 0
        PublishFrame(&*b, t);
        CHECK(merger->Poll() == 0);  // A 超期，B 单帧不产出
        CHECK(merger->stats().unpaired == 1);
        CHECK(merger->stats().merged == 1);
        buf.assign(buf.size(), 0);
        CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
    }

    // (c) 再同一轮到齐 -> 恢复合并（B 在 (b) 留下的待合并帧被新帧顶掉，计 skipped）。
    {
        const uint64_t t = 7000 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t, sb};
        CHECK(CheckMergedExact(merged, 0, expect, 2));
        CHECK(merger->stats().skipped == 1);
    }

    // (d) 差 1 ns 也超窗（窗口是 0）：丢最旧的 A。
    {
        const uint64_t t = 8000 * kPeriod;
        PublishFrame(&*a, t);
        PublishFrame(&*b, t + 1);
        CHECK(merger->Poll() == 0);
        CHECK(merger->stats().unpaired == 2);
        CHECK(merger->stats().merged == 2);
        CHECK(merger->stats().skipped == 1);
    }
}

// ------------------------------------------------------- 4. 写者掉队 100 ms

void TestStalledWriter() {
    std::printf("[case] one writer stalls 100 ms (window 50 ms): no block, no stale fill\n");
    auto a = MakeInputPort("st_a");
    auto b = MakeInputPort("st_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }
    a->next_seq = 10;
    b->next_seq = 100;

    const uint64_t window = 50 * kPeriod;  // 50 ms
    auto merger = Merger::Create(MakeMergerOptions("st_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame expect[2];

    // 基线：两路对齐。
    {
        const uint64_t t = 100 * kPeriod;
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merger->stats().merged == 1);
    }

    // B 每 2 ms 一帧、每轮 Poll，A 一帧不发，持续 100 ms（= 2 个窗口）。
    // 断言三件事：不产出、不阻塞、B 的帧没有堆起来（unpaired/skipped 增长）。
    const uint64_t merged_before = merger->stats().merged;
    const uint64_t dropped_before = merger->stats().unpaired + merger->stats().skipped;
    uint64_t ts_b = 100 * kPeriod;
    uint64_t last_b_seq = 0;
    const uint64_t loop_start = NowNs();
    for (uint64_t i = 0; i < 50; ++i) {
        ts_b += 2 * kPeriod;
        last_b_seq = PublishFrame(&*b, ts_b);
        CHECK(merger->Poll() == 0);  // 缺一路：每轮都必须立即返回 0
        SleepMs(2);
    }
    const uint64_t loop_ns = NowNs() - loop_start;
    CHECK(merger->stats().merged == merged_before);
    CHECK(merger->stats().unpaired + merger->stats().skipped > dropped_before);
    // "等满窗口"的实现：50 轮 × 50 ms = 2.5 s。给 10 倍余量只证明"不是阻塞语义"。
    CHECK_MSG(loop_ns < 1000ull * 1000 * 1000, "50 轮 Poll 用了 %llu ms，疑似阻塞等待窗口",
              static_cast<unsigned long long>(loop_ns / 1000000));
    buf.assign(buf.size(), 0);
    CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);

    // A 用"当前"时间戳恢复：一个 Poll 内合上，且槽位是**新帧**。
    {
        const uint64_t sa = PublishFrame(&*a, ts_b);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{ts_b, sa};
        expect[1] = Frame{ts_b, last_b_seq};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merger->stats().merged == merged_before + 1);
    }

    // A 用"掉队期间该发但没发"的旧时间戳恢复（落后 82 ms > 50 ms）：
    // 不合并，丢 A；B 的新帧不受影响。这证明它不会拿旧帧凑数。
    {
        const uint64_t t = ts_b + 2 * kPeriod;
        const uint64_t unpaired_before = merger->stats().unpaired;
        const uint64_t sb = PublishFrame(&*b, t);
        PublishFrame(&*a, t - 82 * kPeriod);
        CHECK(merger->Poll() == 0);
        CHECK(merger->stats().unpaired == unpaired_before + 1);
        CHECK(merger->stats().merged == merged_before + 1);
        buf.assign(buf.size(), 0);
        CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
        // 追上来 -> 立刻合并。
        const uint64_t sa = PublishFrame(&*a, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
    }

    // 有 pending 的 A 停发超过窗口：先超期丢弃，随后 B 来也不能把它"复活"。
    {
        const uint64_t t = ts_b + 10 * kPeriod;
        const uint64_t unpaired_before = merger->stats().unpaired;
        PublishFrame(&*a, t);
        CHECK(merger->Poll() == 0);  // A 待合并
        CHECK(merger->stats().unpaired == unpaired_before);
        SleepMs(60);  // > 50 ms 窗口
        PublishFrame(&*b, t);
        CHECK(merger->Poll() == 0);  // A 已超期
        CHECK(merger->stats().unpaired == unpaired_before + 1);
        CHECK_MSG(merger->stats().merged == merged_before + 2, "merged=%llu",
                  static_cast<unsigned long long>(merger->stats().merged));
    }
}

// --------------------------------------------------- 5. 写者时间戳倒退

void TestTimestampRegression() {
    std::printf("[case] timestamp regression: accepted (merged ts can go back), counted\n");
    auto a = MakeInputPort("rg_a");
    auto b = MakeInputPort("rg_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }
    a->next_seq = 10;
    b->next_seq = 20;

    const uint64_t window = 100 * kPeriod;  // 100 ms
    auto merger = Merger::Create(MakeMergerOptions("rg_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame expect[2];

    // 基线。
    const uint64_t t = 1000 * kPeriod;
    {
        const uint64_t sa = PublishFrame(&*a, t);
        const uint64_t sb = PublishFrame(&*b, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        expect[1] = Frame{t, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merged.ts == t);
        CHECK(merger->stats().regressed == 0);
    }

    // 整体回拨 5~10 ms，仍在窗口内：照常合并，但 merged_ts **比上一帧小**。
    // 这是下游必须知道的：输出时间戳不单调。
    {
        const uint64_t sa = PublishFrame(&*a, t - 10 * kPeriod);
        const uint64_t sb = PublishFrame(&*b, t - 5 * kPeriod);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t - 10 * kPeriod, sa};
        expect[1] = Frame{t - 5 * kPeriod, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK_MSG(merged.ts < t, "merged_ts=%llu 应小于上一帧 %llu",
                  static_cast<unsigned long long>(merged.ts),
                  static_cast<unsigned long long>(t));
        CHECK(merger->stats().regressed == 2);  // A、B 各倒退一帧
    }

    // 单路大幅回拨（900 ms）：时间差超窗 -> 它是最旧的，被丢掉（unpaired+1）。
    {
        PublishFrame(&*a, t - 900 * kPeriod);
        const uint64_t sb = PublishFrame(&*b, t + 50 * kPeriod);
        CHECK(merger->Poll() == 0);
        CHECK(merger->stats().unpaired == 1);
        CHECK(merger->stats().merged == 2);
        CHECK(merger->stats().regressed == 3);  // 只有 A 这一帧倒退
        buf.assign(buf.size(), 0);
        CHECK(sub->Read(buf.data(), buf.size()) == ReadStatus::kEmpty);
        // 追上来（A 越过 B 的 1050 ms）：融合恢复。
        const uint64_t sa = PublishFrame(&*a, t + 100 * kPeriod);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t + 100 * kPeriod, sa};
        expect[1] = Frame{t + 50 * kPeriod, sb};
        CHECK(CheckMergedExact(merged, window, expect, 2));
        CHECK(merged.ts == t + 100 * kPeriod);
        CHECK(merger->stats().merged == 3);
        CHECK(merger->stats().unpaired == 1);
        CHECK(merger->stats().regressed == 3);  // 恢复帧不倒退
        CHECK(merger->stats().skipped == 0);
    }
}

// ------------------------------------------------------------- 6. 跨进程

bool ReadExact(int fd, void* buf, size_t len) {
    auto* p = static_cast<uint8_t*>(buf);
    size_t got = 0;
    while (got < len) {
        const ssize_t n = ::read(fd, p + got, len - got);
        if (n <= 0) {
            return false;
        }
        got += static_cast<size_t>(n);
    }
    return true;
}

bool WriteExact(int fd, const void* buf, size_t len) {
    const auto* p = static_cast<const uint8_t*>(buf);
    size_t put = 0;
    while (put < len) {
        const ssize_t n = ::write(fd, p + put, len - put);
        if (n <= 0) {
            return false;
        }
        put += static_cast<size_t>(n);
    }
    return true;
}

void TestCrossProcessWriters() {
    std::printf("[case] two processes, one writer each: merged frame is byte-correct\n");
    constexpr int kRounds = 3;
    constexpr uint64_t kParentSeq = 10;
    constexpr uint64_t kChildSeq = 100;

    const std::string child_channel = UniqueName("xp_b");
    const ChannelOptions child_opts =
        MakeChannel(child_channel, kPayload, kDepth, kSubs, Delivery::kLatest);

    int ready[2] = {-1, -1};
    int cmd[2] = {-1, -1};
    int ack[2] = {-1, -1};
    CHECK(::pipe(ready) == 0);
    CHECK(::pipe(cmd) == 0);
    CHECK(::pipe(ack) == 0);

    const pid_t pid = ::fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        // ---- 子进程：只创建并写自己的通道，绝不碰父进程的 A / 输出通道。
        ::close(ready[0]);
        ::close(cmd[1]);
        ::close(ack[0]);
        int code = 0;
        {
            auto pub = Publisher::Create(child_opts);
            if (!pub.has_value()) {
                code = 2;
            } else if (!WriteExact(ready[1], "R", 1)) {
                code = 3;
            } else {
                for (int r = 0; r < kRounds && code == 0; ++r) {
                    uint64_t ts = 0;
                    if (!ReadExact(cmd[0], &ts, sizeof ts)) {
                        code = 4;
                        break;
                    }
                    uint8_t frame[kPayload];
                    MakeFrame(frame, kPayload, ts, kChildSeq + static_cast<uint64_t>(r));
                    if (!pub->Publish(frame, kPayload)) {
                        code = 5;
                        break;
                    }
                    if (!WriteExact(ack[1], "A", 1)) {
                        code = 6;
                        break;
                    }
                }
            }
        }  // pub 析构：unlink 段（父进程的映射仍然有效）
        ::_exit(code);
    }

    ::close(ready[1]);
    ::close(cmd[0]);
    ::close(ack[1]);
    ::alarm(20);  // 握手/子进程出问题时不要挂死整个 ctest

    char handshake = 0;
    CHECK(ReadExact(ready[0], &handshake, 1));  // 等子进程把 B 段建出来

    auto a = MakeInputPort("xp_a");
    CHECK(a.has_value());
    if (!a.has_value()) {
        ::close(ready[0]);
        ::close(cmd[1]);
        ::close(ack[0]);
        ::alarm(0);
        return;
    }
    a->next_seq = kParentSeq;

    auto merger = Merger::Create(MakeMergerOptions("xp_out", 50 * kPeriod));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        ::alarm(0);
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(child_channel, child_opts));  // 子进程建的段，父进程打开
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (sub.has_value()) {
        std::vector<uint8_t> buf;
        MergedFrame merged;
        Frame expect[2];
        for (int r = 0; r < kRounds; ++r) {
            const uint64_t ts = 5000 * kPeriod + static_cast<uint64_t>(r) * kPeriod;
            const uint64_t sa = PublishFrame(&*a, ts);
            CHECK(WriteExact(cmd[1], &ts, sizeof ts));
            char ack_byte = 0;
            CHECK(ReadExact(ack[0], &ack_byte, 1));  // 子进程已经发布
            CHECK(merger->Poll() == 1);
            CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
            expect[0] = Frame{ts, sa};
            expect[1] = Frame{ts, kChildSeq + static_cast<uint64_t>(r)};
            CHECK(CheckMergedExact(merged, 50 * kPeriod, expect, 2));
            CHECK(merged.ts == ts);
        }
        CHECK(merger->stats().merged == kRounds);
        CHECK(merger->stats().unpaired == 0);
        CHECK(merger->stats().skipped == 0);
    }

    int status = 0;
    CHECK(::waitpid(pid, &status, 0) == pid);
    CHECK(WIFEXITED(status));
    if (WIFEXITED(status)) {
        CHECK_MSG(WEXITSTATUS(status) == 0, "child exit=%d", WEXITSTATUS(status));
    }
    ::alarm(0);
    ::close(ready[0]);
    ::close(cmd[1]);
    ::close(ack[0]);
}

// ------------------------------------- 7. 并发写者：合并帧的每个槽位必须完整

struct WriterArgs {
    Publisher* publisher = nullptr;
    std::atomic<bool>* stop = nullptr;
    std::atomic<uint64_t>* published = nullptr;
};

void RunWriter(const WriterArgs& args) {
    uint8_t frame[kPayload];
    uint64_t seq = 0;
    while (!args.stop->load(std::memory_order_relaxed)) {
        MakeFrame(frame, kPayload, NowNs(), seq);
        if (args.publisher->Publish(frame, kPayload)) {
            args.published->fetch_add(1, std::memory_order_relaxed);
        }
        ++seq;
    }
}

void TestConcurrentWritersNeverTearMergedFrames() {
    std::printf("[case] 3 concurrent writers: every merged slot is a complete frame\n");
    auto a = MakeInputPort("cc_a");
    auto b = MakeInputPort("cc_b");
    auto c = MakeInputPort("cc_c");
    CHECK(a.has_value());
    CHECK(b.has_value());
    CHECK(c.has_value());
    if (!a.has_value() || !b.has_value() || !c.has_value()) {
        return;
    }

    const uint64_t window = 10 * kPeriod;
    auto merger = Merger::Create(MakeMergerOptions("cc_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->AddInput(c->name, c->opts));
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> published{0};
    const WriterArgs args_a{&a->publisher, &stop, &published};
    const WriterArgs args_b{&b->publisher, &stop, &published};
    const WriterArgs args_c{&c->publisher, &stop, &published};
    std::thread ta(RunWriter, args_a);
    std::thread tb(RunWriter, args_b);
    std::thread tc(RunWriter, args_c);

    uint64_t merged_frames = 0;
    uint64_t corrupt = 0;
    uint64_t output_torn = 0;
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame slots[3];
    const uint64_t deadline = NowNs() + 300ull * 1000 * 1000;
    while (NowNs() < deadline) {
        if (merger->Poll() != 1) {
            continue;
        }
        ++merged_frames;
        const ReadStatus st = ReadMerged(&*sub, &buf, &merged);
        if (st == ReadStatus::kTorn) {
            ++output_torn;
            continue;
        }
        if (st != ReadStatus::kOk) {
            ++corrupt;
            continue;
        }
        if (!CheckMergedConsistent(merged, 3, window, slots)) {
            ++corrupt;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    ta.join();
    tb.join();
    tc.join();

    std::printf("    published=%llu merged=%llu torn(input a/b/c)=%llu/%llu/%llu\n",
                static_cast<unsigned long long>(published.load()),
                static_cast<unsigned long long>(merged_frames),
                static_cast<unsigned long long>(a->publisher.ring()->torn_count()),
                static_cast<unsigned long long>(b->publisher.ring()->torn_count()),
                static_cast<unsigned long long>(c->publisher.ring()->torn_count()));
    CHECK(published.load() > 0);
    CHECK_MSG(merged_frames > 0, "300 ms 内一帧都没合并出来");
    CHECK_MSG(corrupt == 0, "%llu 个合并帧含半帧/不自洽槽位",
              static_cast<unsigned long long>(corrupt));
    // 输出通道是单写者（Merger）+ 同一线程读，下游**不可能**读到撕裂帧。
    CHECK_MSG(output_torn == 0, "下游读到 %llu 个 kTorn",
              static_cast<unsigned long long>(output_torn));
}

// ------------------------------------------- 8. 撕裂输入：半帧绝不能发布

void TestTornInputNeverEmitsHalfFrame() {
    std::printf("[case] depth=1 input tears on ReadLatest: a half frame never reaches output\n");
    // depth=1 是合法配置（2 的幂），也是唯一能让 ReadLatest 高频撕裂的输入深度：
    // 读写共用唯一槽位。此时若"撕裂读之后仍沿用上一轮的待合并帧"，就会把
    // 新旧混合的半帧当成旧帧发布出去——本用例专门打这条路径。
    auto a = MakeInputPort("torn_a", Delivery::kLatest, /*depth=*/1);
    auto b = MakeInputPort("torn_b");
    CHECK(a.has_value());
    CHECK(b.has_value());
    if (!a.has_value() || !b.has_value()) {
        return;
    }

    const uint64_t window = 1000 * kPeriod;  // 1 s：本用例不依赖超期丢帧
    auto merger = Merger::Create(MakeMergerOptions("torn_out", window));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->AddInput(b->name, b->opts));
    CHECK(merger->Poll() == 0);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> published{0};
    std::thread flood([&] {
        uint8_t frame[kPayload];
        uint64_t seq = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            MakeFrame(frame, kPayload, NowNs(), seq);
            if (a->publisher.Publish(frame, kPayload)) {
                published.fetch_add(1, std::memory_order_relaxed);
            }
            ++seq;
        }
    });

    // 节奏：偶数轮只 Poll（让 A 的待合并帧跨轮存活），奇数轮才发 B。
    // 这样"A 上一轮 pending + 本轮撕裂读"就会走到 Emit，正是缺陷的触发路径。
    uint64_t merged_frames = 0;
    uint64_t corrupt = 0;
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame slots[2];
    uint64_t b_seq = 0;
    const uint64_t deadline = NowNs() + 3000ull * 1000 * 1000;
    for (uint64_t i = 0; merged_frames < 2000 && NowNs() < deadline; ++i) {
        if ((i % 2) != 0) {
            const uint64_t ts = NowNs();
            uint8_t frame[kPayload];
            MakeFrame(frame, kPayload, ts, b_seq++);
            CHECK_MSG(b->publisher.Publish(frame, kPayload), "publish 失败（%s）",
                      b->name.c_str());
        }
        if (merger->Poll() != 1) {
            continue;
        }
        ++merged_frames;
        if (ReadMerged(&*sub, &buf, &merged) != ReadStatus::kOk) {
            ++corrupt;
            continue;
        }
        if (!CheckMergedConsistent(merged, 2, window, slots)) {
            ++corrupt;
        }
    }
    stop.store(true, std::memory_order_relaxed);
    flood.join();

    const uint64_t torn_a = a->publisher.ring()->torn_count();
    std::printf("    a_published=%llu torn(a)=%llu torn(b)=%llu merged=%llu corrupt=%llu\n",
                static_cast<unsigned long long>(published.load()),
                static_cast<unsigned long long>(torn_a),
                static_cast<unsigned long long>(b->publisher.ring()->torn_count()),
                static_cast<unsigned long long>(merged_frames),
                static_cast<unsigned long long>(corrupt));
    CHECK(published.load() > 0);
    // torn > 0 证明这条路径确实被走到了；不成立说明用例没打到点上。
    CHECK_MSG(torn_a > 0, "depth=1 输入没有发生撕裂读，用例没打到点上");
    CHECK_MSG(merged_frames > 0, "没有产出合并帧，用例没打到点上");
    CHECK_MSG(corrupt == 0, "%llu 个合并帧含半帧", static_cast<unsigned long long>(corrupt));
}

// ------------------------------------------------------------ 9. 单路退化

void TestSingleInputIsPassThrough() {
    std::printf("[case] single input: pass-through with header, newest frame wins\n");
    auto a = MakeInputPort("one_a");
    CHECK(a.has_value());
    if (!a.has_value()) {
        return;
    }
    a->next_seq = 1;

    auto merger = Merger::Create(MakeMergerOptions("one_out", 10 * kPeriod));
    CHECK(merger.has_value());
    if (!merger.has_value()) {
        return;
    }
    CHECK(merger->AddInput(a->name, a->opts));
    CHECK(merger->Poll() == 0);
    CHECK(merger->output_options().payload_bytes == Merger::kHeaderBytes + kPayload);

    auto sub = OpenOutput(*merger);
    CHECK(sub.has_value());
    if (!sub.has_value()) {
        return;
    }
    std::vector<uint8_t> buf;
    MergedFrame merged;
    Frame expect[1];

    const uint64_t t = 9000 * kPeriod;
    {
        const uint64_t sa = PublishFrame(&*a, t);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t, sa};
        CHECK(CheckMergedExact(merged, 10 * kPeriod, expect, 1));
        CHECK(merged.ts == t);
    }
    {
        const uint64_t sa = PublishFrame(&*a, t + kPeriod);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t + kPeriod, sa};
        CHECK(CheckMergedExact(merged, 10 * kPeriod, expect, 1));
    }

    // 一次 Poll 前连发两帧：只取最新（ReadLatest），旧的那帧计 skipped。
    {
        PublishFrame(&*a, t + 2 * kPeriod);
        const uint64_t sa = PublishFrame(&*a, t + 3 * kPeriod);
        CHECK(merger->Poll() == 1);
        CHECK(ReadMerged(&*sub, &buf, &merged) == ReadStatus::kOk);
        expect[0] = Frame{t + 3 * kPeriod, sa};
        CHECK(CheckMergedExact(merged, 10 * kPeriod, expect, 1));
        CHECK(merger->stats().merged == 3);
        CHECK(merger->stats().skipped == 1);
        CHECK(merger->stats().unpaired == 0);
        CHECK(merger->stats().regressed == 0);
    }
}

}  // namespace

int main() {
    std::printf("keel merger deep tests\n");
    TestThreeWriterOffsets();
    TestWindowBoundaryExactAndOneNanosecondOver();
    TestZeroWindow();
    TestStalledWriter();
    TestTimestampRegression();
    TestCrossProcessWriters();
    TestConcurrentWritersNeverTearMergedFrames();
    TestTornInputNeverEmitsHalfFrame();
    TestSingleInputIsPassThrough();

    if (g_failures == 0) {
        std::printf("PASS: all merger deep tests passed\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}
