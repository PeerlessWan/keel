// 字节通道逃生舱，不是产品路径。产品路径是部署图加 Runtime::Assemble。
//
// Keel 三级管线示例：Publisher → Subscriber → Publisher → Subscriber，由 Executor 驱动。
//
//   ① L1.producer : 每拍发布一条 64 B 帧（seq 递增，value = seq）
//   ② L2.relay    : 订阅 ①，校验后把 value 改成 2 * seq，转发到第二条通道
//   ③ L3.consumer : 订阅 ②，校验 (seq, 2 * seq, 校验和, 填充) 并统计端到端帧数
//
// 两条通道都用 kQueue：本示例关心"一帧不丢"，队列语义正好提供了背压
// （kLatest 会覆盖慢读者的帧，端到端计数就会小于生产数）。
// 三级的 Step() 在同一个线程里按顺序执行，因此不需要任何锁或额外线程。
//
// 构建（仓库根目录；也可以直接 `cmake --build build/linux --target pipeline`）：
//   mkdir -p build/api && g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude examples/pipeline.cc src/pal/shm_posix.cc src/pal/notify_posix.cc src/pal/clock_posix.cc src/pal/rt_posix.cc -pthread -o build/api/pipeline
// 运行：
//   ./build/api/pipeline
//
// 退出码 0：自检通过（生产数 == 消费数、序号连续、载荷逐字节一致）。

#include "keel/channel.h"
#include "keel/executor.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace {

constexpr size_t kFrameBytes = 64;
constexpr size_t kDepth = 8;  // 8 帧 ≈ 8 ms 缓冲；同拍消费，够用
constexpr double kRateHz = 1000.0;
constexpr int kSeconds = 2;
// 名义上应跑满 2000 拍；只有时间片被抢得厉害才会少，低于一半就认为执行器有问题。
constexpr uint64_t kMinFrames = 1000;

/// 64 B 消息：序号 + 数值 + 校验和 + 填充（填充也用来验证整帧都被拷过）。
struct Frame {
    uint64_t seq = 0;
    uint64_t value = 0;
    uint64_t check = 0;
    uint8_t pad[40] = {};
};
static_assert(sizeof(Frame) == kFrameBytes, "frame must be exactly 64 bytes");

uint64_t Checksum(uint64_t seq, uint64_t value) {
    return (seq * 0x9E3779B97F4A7C15ull) ^ (value + 0x2545F4914F6CDD1Dull);
}

void FillFrame(Frame* f, uint64_t seq, uint64_t value) {
    f->seq = seq;
    f->value = value;
    f->check = Checksum(seq, value);
    std::memset(f->pad, static_cast<int>(seq & 0xFFu), sizeof(f->pad));
}

bool PadMatches(const Frame& f) {
    const uint8_t expect = static_cast<uint8_t>(f.seq & 0xFFu);
    for (size_t i = 0; i < sizeof(f.pad); ++i) {
        if (f.pad[i] != expect)
            return false;
    }
    return true;
}

unsigned long long U(uint64_t v) {
    return static_cast<unsigned long long>(v);
}

// ------------------------------------------------------------------ ① 生产

class Producer final : public keel::Component {
public:
    bool Open(const keel::ChannelOptions& opts) {
        auto pub = keel::Publisher::Create(opts);
        if (!pub.has_value())
            return false;
        pub_ = std::move(*pub);
        return true;
    }

    bool Step() override {
        Frame f;
        FillFrame(&f, next_seq_, next_seq_);  // L1 语义：value == seq
        if (!pub_.Publish(&f, sizeof(f))) {
            // kQueue 环满。本示例同拍消费，正常不会发生；不推进序号，下一拍重试。
            ++publish_rejects_;
            return true;
        }
        ++next_seq_;
        return true;
    }

    uint64_t produced() const { return next_seq_; }
    uint64_t published() const { return pub_.published(); }
    uint64_t publish_rejects() const { return publish_rejects_; }
    size_t subscribers() const { return pub_.subscribers(); }

private:
    keel::Publisher pub_;
    uint64_t next_seq_ = 0;
    uint64_t publish_rejects_ = 0;
};

// ------------------------------------------------------------------ ② 转换

class Relay final : public keel::Component {
public:
    bool Open(const keel::ChannelOptions& in_opts, const keel::ChannelOptions& out_opts) {
        auto sub = keel::Subscriber::Open(in_opts);
        if (!sub.has_value())
            return false;
        in_ = std::move(*sub);
        auto pub = keel::Publisher::Create(out_opts);
        if (!pub.has_value())
            return false;
        out_ = std::move(*pub);
        return true;
    }

    bool Step() override {
        for (;;) {
            Frame f;
            uint64_t seq = 0;
            const keel::dp::ReadStatus st = in_.Read(&f, sizeof(f), &seq);
            if (st == keel::dp::ReadStatus::kEmpty)
                break;
            if (st != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                // kTorn 会自己推进游标（kQueue 下不该出现）；其它状态重试无意义。
                if (st != keel::dp::ReadStatus::kTorn) {
                    failed_ = true;
                    break;
                }
                continue;
            }

            ++received_;
            if (seq != f.seq)
                ++seq_mismatch_;  // 环的序号必须等于载荷里的序号
            if (f.check != Checksum(f.seq, f.value))
                ++payload_mismatch_;
            if (f.value != f.seq)
                ++value_mismatch_;  // L1 的语义：value == seq
            if (f.seq != expected_in_)
                ++gaps_;  // kQueue 语义：序号必须连续
            expected_in_ = f.seq + 1;
            last_in_seq_ = f.seq;

            Frame out;
            FillFrame(&out, f.seq, f.value * 2);  // L2 的转换：数值翻倍
            if (!out_.Publish(&out, sizeof(out))) {
                ++publish_rejects_;  // 背压：本示例不应发生
            } else {
                ++forwarded_;
            }
        }
        return !failed_;
    }

    /// Run 结束后把环里剩下的帧抽干（不计入执行器统计）。
    bool Drain() { return Step(); }

    uint64_t received() const { return received_; }
    uint64_t forwarded() const { return forwarded_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t seq_mismatch() const { return seq_mismatch_; }
    uint64_t payload_mismatch() const { return payload_mismatch_; }
    uint64_t value_mismatch() const { return value_mismatch_; }
    uint64_t publish_rejects() const { return publish_rejects_; }
    uint64_t read_errors() const { return read_errors_; }
    uint64_t last_in_seq() const { return last_in_seq_; }

private:
    keel::Subscriber in_;
    keel::Publisher out_;
    uint64_t received_ = 0;
    uint64_t forwarded_ = 0;
    uint64_t gaps_ = 0;
    uint64_t seq_mismatch_ = 0;
    uint64_t payload_mismatch_ = 0;
    uint64_t value_mismatch_ = 0;
    uint64_t publish_rejects_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t expected_in_ = 0;
    uint64_t last_in_seq_ = 0;
    bool failed_ = false;
};

// ------------------------------------------------------------------ ③ 统计

class Consumer final : public keel::Component {
public:
    bool Open(const keel::ChannelOptions& opts) {
        auto sub = keel::Subscriber::Open(opts);
        if (!sub.has_value())
            return false;
        in_ = std::move(*sub);
        return true;
    }

    bool Step() override {
        for (;;) {
            Frame f;
            uint64_t seq = 0;
            const keel::dp::ReadStatus st = in_.Read(&f, sizeof(f), &seq);
            if (st == keel::dp::ReadStatus::kEmpty)
                break;
            if (st != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                if (st != keel::dp::ReadStatus::kTorn) {
                    failed_ = true;
                    break;
                }
                continue;
            }

            ++received_;
            if (seq != f.seq)
                ++seq_mismatch_;
            if (f.check != Checksum(f.seq, f.value))
                ++payload_mismatch_;
            if (!PadMatches(f))
                ++payload_mismatch_;
            if (f.value != f.seq * 2)
                ++value_mismatch_;  // 端到端语义：值必须是序号的两倍
            if (f.seq != expected_)
                ++gaps_;
            expected_ = f.seq + 1;
            last_seq_ = f.seq;
        }
        return !failed_;
    }

    /// Run 结束后把环里剩下的帧抽干。
    bool Drain() { return Step(); }

    uint64_t received() const { return received_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t seq_mismatch() const { return seq_mismatch_; }
    uint64_t payload_mismatch() const { return payload_mismatch_; }
    uint64_t value_mismatch() const { return value_mismatch_; }
    uint64_t read_errors() const { return read_errors_; }
    uint64_t last_seq() const { return last_seq_; }

private:
    keel::Subscriber in_;
    uint64_t received_ = 0;
    uint64_t gaps_ = 0;
    uint64_t seq_mismatch_ = 0;
    uint64_t payload_mismatch_ = 0;
    uint64_t value_mismatch_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t expected_ = 0;
    uint64_t last_seq_ = 0;
    bool failed_ = false;
};

}  // namespace

int main() {
    // 通道名就是共享内存段名：别的进程用同样的名字和布局就能订阅这条管线。
    keel::ChannelOptions raw_opts;
    raw_opts.name = "keel.example.pipeline.raw";
    raw_opts.payload_bytes = sizeof(Frame);
    raw_opts.depth = kDepth;
    raw_opts.max_subscribers = 4;
    raw_opts.delivery = keel::Delivery::kQueue;

    keel::ChannelOptions doubled_opts = raw_opts;
    doubled_opts.name = "keel.example.pipeline.doubled";

    auto producer = std::make_unique<Producer>();
    auto relay = std::make_unique<Relay>();
    auto consumer = std::make_unique<Consumer>();
    Producer* producer_ptr = producer.get();
    Relay* relay_ptr = relay.get();
    Consumer* consumer_ptr = consumer.get();

    std::printf("keel 3-stage pipeline: %llu B frames, %g Hz, %d s\n", U(sizeof(Frame)), kRateHz,
                kSeconds);
    std::printf("  channel 1: %s (queue, depth %llu)\n", raw_opts.name.c_str(), U(kDepth));
    std::printf("  channel 2: %s (queue, depth %llu)\n", doubled_opts.name.c_str(), U(kDepth));

    if (!producer->Open(raw_opts)) {
        std::printf("FAILED: cannot create channel '%s' (another run still alive?)\n",
                    raw_opts.name.c_str());
        return 2;
    }
    if (!relay->Open(raw_opts, doubled_opts)) {
        std::printf("FAILED: relay cannot open '%s' / create '%s'\n", raw_opts.name.c_str(),
                    doubled_opts.name.c_str());
        return 3;
    }
    if (!consumer->Open(doubled_opts)) {
        std::printf("FAILED: consumer cannot open '%s'\n", doubled_opts.name.c_str());
        return 4;
    }
    if (producer_ptr->subscribers() != 1) {
        std::printf("FAILED: raw channel has %llu subscribers, want 1\n",
                    U(producer_ptr->subscribers()));
        return 5;
    }

    keel::Executor executor;
    executor.Add(std::move(producer), "L1.producer");
    executor.Add(std::move(relay), "L2.relay");
    executor.Add(std::move(consumer), "L3.consumer");

    const auto started = std::chrono::steady_clock::now();
    const bool ran = executor.Run(kRateHz, std::chrono::milliseconds(kSeconds * 1000));
    const double elapsed_s =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

    // 停表后再把环里剩下的帧抽干，端到端计数才完整。
    for (int i = 0; i < 1000; ++i) {
        const uint64_t before = relay_ptr->forwarded() + consumer_ptr->received();
        relay_ptr->Drain();
        consumer_ptr->Drain();
        if (relay_ptr->forwarded() + consumer_ptr->received() == before)
            break;
    }

    std::printf("\n--- executor stats (%.1f ms wall clock) ---\n", elapsed_s * 1000.0);
    executor.PrintStats();

    std::printf("\n--- per stage ---\n");
    std::printf("L1 producer : produced=%llu published=%llu rejects=%llu subscribers=%llu\n",
                U(producer_ptr->produced()), U(producer_ptr->published()),
                U(producer_ptr->publish_rejects()), U(producer_ptr->subscribers()));
    std::printf("L2 relay    : received=%llu forwarded=%llu rejects=%llu last_in_seq=%llu\n",
                U(relay_ptr->received()), U(relay_ptr->forwarded()),
                U(relay_ptr->publish_rejects()), U(relay_ptr->last_in_seq()));
    std::printf(
        "              gaps=%llu seq_mismatch=%llu payload_mismatch=%llu "
        "value_mismatch=%llu read_errors=%llu\n",
        U(relay_ptr->gaps()), U(relay_ptr->seq_mismatch()), U(relay_ptr->payload_mismatch()),
        U(relay_ptr->value_mismatch()), U(relay_ptr->read_errors()));
    std::printf("L3 consumer : received=%llu last_seq=%llu\n", U(consumer_ptr->received()),
                U(consumer_ptr->last_seq()));
    std::printf(
        "              gaps=%llu seq_mismatch=%llu payload_mismatch=%llu "
        "value_mismatch=%llu read_errors=%llu\n",
        U(consumer_ptr->gaps()), U(consumer_ptr->seq_mismatch()),
        U(consumer_ptr->payload_mismatch()), U(consumer_ptr->value_mismatch()),
        U(consumer_ptr->read_errors()));

    const uint64_t produced = producer_ptr->produced();
    const uint64_t consumed = consumer_ptr->received();
    const uint64_t lost = produced >= consumed ? produced - consumed : 0;
    std::printf("\n--- end to end ---\n");
    std::printf("produced=%llu consumed=%llu lost=%llu last_seq=%llu\n", U(produced), U(consumed),
                U(lost), U(consumer_ptr->last_seq()));
    if (elapsed_s > 0.0) {
        std::printf("effective rate: %.1f frames/s over %.3f s\n",
                    static_cast<double>(produced) / elapsed_s, elapsed_s);
    }

    const std::vector<keel::ComponentStats>& stats = executor.stats();
    bool ok = ran;
    ok = ok && stats.size() == 3;
    ok = ok && produced >= kMinFrames;
    ok = ok && producer_ptr->published() == produced;
    ok = ok && producer_ptr->publish_rejects() == 0;
    ok = ok && relay_ptr->received() == produced;
    ok = ok && relay_ptr->forwarded() == consumed;
    ok = ok && relay_ptr->publish_rejects() == 0;
    ok = ok && consumed == produced;
    ok = ok && lost == 0;
    ok = ok && consumer_ptr->last_seq() + 1 == produced;
    ok = ok && relay_ptr->gaps() == 0 && consumer_ptr->gaps() == 0;
    ok = ok && relay_ptr->seq_mismatch() == 0 && consumer_ptr->seq_mismatch() == 0;
    ok = ok && relay_ptr->payload_mismatch() == 0 && consumer_ptr->payload_mismatch() == 0;
    ok = ok && relay_ptr->value_mismatch() == 0 && consumer_ptr->value_mismatch() == 0;
    ok = ok && relay_ptr->read_errors() == 0 && consumer_ptr->read_errors() == 0;
    // 每一拍生产一条：执行器步数必须和生产数对得上。
    ok = ok && stats[0].steps == produced && stats[1].steps == produced &&
         stats[2].steps == produced;

    std::printf("\nRESULT: %s\n",
                ok ? "OK (lossless, contiguous, payload verified)" : "FAILED (see counters above)");
    return ok ? 0 : 1;
}
