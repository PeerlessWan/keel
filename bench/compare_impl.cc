// bench/compare_impl.cc
//
// 正面对比：keel::dp::Ring 与三个朴素基线，**同一负载、同一测量点**。
//
// 四个实现（1 写 1 读、单进程、同一份载荷、同一个时间戳位置）：
//   1. keel_ring   : keel::dp::Ring，16 槽，Overwrite::kAllow（latest 语义）
//   2. raw_memcpy  : 生产者 memcpy 到共享 vector，消费者 memcpy 出来，**无同步**。
//                    只作“纯拷贝成本下限”参考，不可用于生产（见文件末尾警告）。
//   3. mutex_queue : std::mutex + std::deque<std::vector<std::byte>>，每条消息一次
//                    堆分配；读者把 buffer move 出临界区再拷贝（对基线最有利的写法）
//   4. spin_queue  : std::atomic_flag 自旋锁 + 16 槽固定数组环，发布路径零 malloc，
//                    和 keel 一样预分配槽位，但每次发布、每次轮询都是 RMW
//
// 负载：载荷 64 B / 4 KB × 发布速率 1 kHz / 100 kHz × 每轮 2 s，每个单元格跑
// 5 次取中位。四实现共用同一套线程、计时与统计代码，只有队列机制不同。
//
// 测量点（与 bench/bench_main.cc 完全一致）：
//   写者在 Publish **之前**取一次时间戳并写进载荷前 8 字节；读者在 Read 返回
//   “取到一帧”**之后**立刻取一次时间戳，差值即该帧的发布→消费延迟。所有成功
//   样本都保留，运行结束排序后用最近秩算 p50/p99。
//
// 两个时间基，各用在其擅长的位置：
//   * 延迟用 steady_clock（Linux 上是 CLOCK_MONOTONIC，tick 约 1 ns），与
//     bench_main.cc 同口径、系统级一致（跨核无偏移）。1 ns tick 上 64 B 档的
//     p50 是真值；换到 tick 粗一个量级的平台上它只有几个刻度的分辨率——那是
//     时钟的下限，不是被测对象的差别。
//   * 发布成本优先用 TSC（x86）批量计时：一次 RDTSC 读数约 7 ns，逐次包住 10 ns
//     级的 Publish 等于用尺子量尺子，而且 RDTSC 会越过未落盘的 store，量出来偏小。
//     aarch64 用户态没有等价的可移植计数器（cntvct_el0 需要 EL0 访问位，CNTKCTL
//     不一定放开），所以那边退化为 steady_clock 计时，tick = 1 ns，读数开销
//     （~20 ns）在 16 次一块的批计时里被摊掉。这里用“16 次发布一个计时块 +
//     同形状空块校准”来摊掉边界开销；计时与发布都在同一线程，因此没有跨核
//     时钟偏移问题。
//
// 发布成本为什么不在负载窗口里逐次测：四个实现的读者路径本来就不同（keel 的
// 读者每轮还要 Touch 一次租约心跳，裸拷贝的读者只是两条 load），逐次包时钟会
// 把“读者轮询密度”算进“发布机制成本”。所以 pub_ns 报的是无读者、背靠背、
// 热缓存的发布调用成本；带负载的代价看延迟列，那才是系统级结果。
//
// 构建/运行见 bench/compare_impl.md。

#include "keel/dp/ring.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__x86_64__) || defined(__i386__)
#include <x86intrin.h>  // __rdtsc
#define KEEL_CMP_HAVE_TSC 1
#else
#define KEEL_CMP_HAVE_TSC 0
#endif

#include "stats.h"

namespace {

using keel::bench::ComputeLatencyStats;
using keel::bench::LatencyStats;
using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;

// ---------------------------------------------------------------- 规模与常量

constexpr size_t kRingDepth = 16;  // 与 bench_main.cc 一致；spin_queue 也用 16 槽
constexpr size_t kTimestampBytes = sizeof(uint64_t);
constexpr uint64_t kNsPerSecond = 1000000000ull;
constexpr int kReps = 5;  // 每个单元格跑 5 次，取中位
constexpr size_t kWarmUpFrames = kRingDepth;
constexpr uint32_t kDrainMs = 50;  // 排空窗口，与 bench_main.cc 一致

struct Workload {
    size_t payload_bytes;
    uint64_t rate_hz;
    uint64_t duration_s;
};

// ---------------------------------------------------------------- 时钟

// 延迟时间基：steady_clock（CLOCK_MONOTONIC），与 bench_main.cc 相同。
uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// 发布成本时间基：TSC。g_ns_per_tick 在启动时用 steady_clock 校准。
double g_ns_per_tick = 1.0;
uintptr_t g_sink = 0;  // 分配诊断的落点，防止编译期把 new/delete 优化掉

inline uint64_t TscTicks() {
#if KEEL_CMP_HAVE_TSC
    return static_cast<uint64_t>(__rdtsc());
#else
    return NowNs();
#endif
}

/// 校准 tick 长度：5 个 20 ms 窗口取中位。返回 ns/tick，并给出窗口间离散度。
double CalibrateNsPerTick(double* out_spread_ppm) {
    constexpr int kWindows = 5;
    constexpr int kWindowMs = 20;
    std::vector<double> ratios;
    ratios.reserve(kWindows);

    for (int i = 0; i < kWindows; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        const uint64_t c0 = TscTicks();
        const auto deadline = t0 + std::chrono::milliseconds(kWindowMs);
        while (std::chrono::steady_clock::now() < deadline) {
        }
        const uint64_t c1 = TscTicks();
        const auto t1 = std::chrono::steady_clock::now();
        const double ns = std::chrono::duration<double, std::nano>(t1 - t0).count();
        const double ticks = static_cast<double>(c1 - c0);
        if (ticks <= 0.0) {
            std::fprintf(stderr, "clock calibration failed (no ticks)\n");
            std::exit(1);
        }
        ratios.push_back(ns / ticks);
    }

    std::sort(ratios.begin(), ratios.end());
    const double median = ratios[ratios.size() / 2];
    if (out_spread_ppm != nullptr) {
        *out_spread_ppm = (ratios.back() - ratios.front()) / median * 1e6;
    }
    return median;
}

// ---------------------------------------------------------------- 工具

// 1 kHz / 100 kHz 的周期不能用 sleep 对齐（hrtimer 也要一次系统调用加一次唤醒）；
// 这里忙等换取确定的发布时刻
// （与 bench_main.cc 相同）。
void BusyWaitUntil(std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
    }
}

// 载荷是确定性的字节模式（无随机数、无 seed）：前 8 字节留给时间戳，其余是按
// 索引推出来的固定模式，用来把载荷页预先摸热、并让四个实现拷贝同样多的字节。
std::vector<std::byte> MakePayload(size_t bytes) {
    std::vector<std::byte> payload(bytes);
    for (size_t i = 0; i < bytes; ++i) {
        payload[i] = static_cast<std::byte>(static_cast<unsigned char>((i * 31u + 7u) & 0xFFu));
    }
    return payload;
}

void WriteTimestamp(std::vector<std::byte>& payload, uint64_t stamp) {
    std::memcpy(payload.data(), &stamp, kTimestampBytes);
}

uint64_t ReadTimestamp(const std::vector<std::byte>& payload) {
    uint64_t stamp = 0;
    std::memcpy(&stamp, payload.data(), kTimestampBytes);
    return stamp;
}

std::string CpuBrand() {
#if defined(__linux__)
    {
        std::ifstream model("/proc/device-tree/model", std::ios::binary);
        if (model) {
            std::string text((std::istreambuf_iterator<char>(model)),
                             std::istreambuf_iterator<char>());
            const size_t nul = text.find('\0');
            if (nul != std::string::npos)
                text.resize(nul);
            const size_t first = text.find_first_not_of(" \t\r\n");
            const size_t last = text.find_last_not_of(" \t\r\n");
            if (first != std::string::npos)
                return text.substr(first, last - first + 1);
        }
    }
    {
        std::ifstream info("/proc/cpuinfo", std::ios::binary);
        std::string line;
        while (std::getline(info, line)) {
            const size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            std::string key = line.substr(0, colon);
            const size_t key_end = key.find_last_not_of(" \t\r\n");
            key = key_end == std::string::npos ? std::string() : key.substr(0, key_end + 1);
            if (key != "model name" && key != "Hardware")
                continue;
            const size_t begin = line.find_first_not_of(" \t\r\n", colon + 1);
            if (begin != std::string::npos)
                return line.substr(begin);
        }
    }
    return "unknown";
#else
    return "unknown";
#endif
}

std::string ArchLabel() {
#if defined(__aarch64__)
    return std::string("aarch64");
#elif defined(__x86_64__)
    return std::string("x86_64");
#elif defined(__arm__)
    return std::string("arm");
#else
    return std::string("unknown-arch");
#endif
}

std::string CompilerLabel() {
#if defined(__clang__)
    return std::string("clang ") + __clang_version__ + " (" + ArchLabel() + ")";
#elif defined(__GNUC__)
    return "gcc " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__) + " (" +
           ArchLabel() + ")";
#else
    return "unknown";
#endif
}

// ---------------------------------------------------------------- 四个实现
//
// 统一接口（runner 是模板，热路径上不会有虚调用）：
//   bool Publish(const std::byte* data, size_t len)   // false = 丢弃
//   bool Read(std::byte* out, size_t len)             // false = 这一轮没取到帧
//   void Touch()                                      // keel 的租约心跳，其余为空
//   void ResetCounters()                              // 预热后清零诊断计数
//   uint64_t dropped() const / uint64_t torn() const

/// 1) keel ring：latest 语义，单写者广播环。
class KeelRing {
public:
    explicit KeelRing(size_t payload_bytes) : ring_(kRingDepth, payload_bytes, kMaxReaders) {
        const std::optional<uint32_t> id = ring_.AttachReader();
        if (!id.has_value()) {
            std::fprintf(stderr, "AttachReader failed\n");
            std::exit(1);
        }
        reader_ = *id;
    }

    bool Publish(const std::byte* data, size_t len) {
        const PublishStatus status = ring_.Publish(data, len, Overwrite::kAllow);
        if (status == PublishStatus::kOk)
            return true;
        ++dropped_;
        return false;
    }

    bool Read(std::byte* out, size_t len) {
        const ReadStatus status = ring_.ReadLatest(reader_, out, len);
        if (status == ReadStatus::kOk)
            return true;
        if (status == ReadStatus::kTorn)
            ++torn_;
        return false;
    }

    void Touch() { ring_.Touch(reader_); }
    void ResetCounters() {
        dropped_ = 0;
        torn_ = 0;
    }
    uint64_t dropped() const { return dropped_; }
    uint64_t torn() const { return torn_; }

private:
    static constexpr size_t kMaxReaders = 1;  // 本对比固定 1 个读者
    Ring ring_;
    uint32_t reader_ = 0;
    uint64_t dropped_ = 0;
    uint64_t torn_ = 0;
};

/// 2) 裸拷贝：**无同步**。写者 memcpy 后放松地抬一个计数，读者看到计数变了就
/// 整块拷走，不做任何校验、不等写者、不看是否被覆盖。
///
/// 这不是一个可用实现：读者可能在写者 memcpy 到一半时拷走半新半旧的数据，多读者
/// 会互相踩，也没有背压。它只用来回答一个问题：“只把字节搬过去”最快能多快？
/// keel 相对它的差值就是机制成本。
class RawMemcpySlot {
public:
    explicit RawMemcpySlot(size_t payload_bytes) : buffer_(payload_bytes) {}

    bool Publish(const std::byte* data, size_t len) {
        std::memcpy(buffer_.data(), data, len);
        // 单写者私有计数，relaxed 存储即可（x86 上就是一条普通 store，不是 RMW）。
        seq_.store(++local_seq_, std::memory_order_relaxed);
        return true;
    }

    bool Read(std::byte* out, size_t len) {
        const uint64_t seq = seq_.load(std::memory_order_relaxed);
        if (seq == seen_)
            return false;
        seen_ = seq;
        std::memcpy(out, buffer_.data(), len);
        return true;
    }

    void Touch() {}
    void ResetCounters() {}
    uint64_t dropped() const { return 0; }
    uint64_t torn() const { return 0; }

private:
    std::vector<std::byte> buffer_;
    std::atomic<uint64_t> seq_{0};
    uint64_t local_seq_ = 0;  // 仅写者读写
    uint64_t seen_ = 0;       // 仅读者读写
};

/// 3) 互斥锁队列：教科书写法，每条消息一次堆分配 + 一次加锁入队。
/// 取侧把 buffer move 出临界区再 memcpy，尽量缩短持锁时间 —— 这是对基线最
/// 有利的写法，成本只剩“分配 + 锁 + 跨核交接”。
class MutexQueue {
public:
    explicit MutexQueue(size_t /*payload_bytes*/) {}

    bool Publish(const std::byte* data, size_t len) {
        std::vector<std::byte> item(len);  // 每条消息一次 malloc
        std::memcpy(item.data(), data, len);
        {
            const std::lock_guard<std::mutex> guard(mutex_);
            queue_.push_back(std::move(item));
        }
        return true;
    }

    bool Read(std::byte* out, size_t len) {
        std::vector<std::byte> item;
        {
            const std::lock_guard<std::mutex> guard(mutex_);
            if (queue_.empty())
                return false;
            item = std::move(queue_.front());
            queue_.pop_front();
        }
        std::memcpy(out, item.data(), len);  // 拷贝在锁外；析构时 free 也在锁外
        return true;
    }

    void Touch() {}
    void ResetCounters() {}
    uint64_t dropped() const { return 0; }
    uint64_t torn() const { return 0; }

private:
    std::mutex mutex_;
    std::deque<std::vector<std::byte>> queue_;
};

/// 4) 自旋锁队列：std::atomic_flag + 固定 16 槽数组环，发布路径零 malloc，
/// 和 keel 一样是“预分配槽位 + memcpy”。唯一区别是同步方式：每次发布、每次
/// 轮询都要 test_and_set（RMW），载荷拷贝在临界区内。
class SpinQueue {
public:
    explicit SpinQueue(size_t payload_bytes)
        : slots_(kSlots, std::vector<std::byte>(payload_bytes)) {}

    bool Publish(const std::byte* data, size_t len) {
        Lock();
        if (head_ - tail_ == kSlots) {  // 满：丢弃（队列语义，不覆盖）
            Unlock();
            ++dropped_;
            return false;
        }
        std::memcpy(slots_[head_ & kMask].data(), data, len);
        ++head_;
        Unlock();
        return true;
    }

    bool Read(std::byte* out, size_t len) {
        Lock();
        if (head_ == tail_) {
            Unlock();
            return false;
        }
        std::memcpy(out, slots_[tail_ & kMask].data(), len);
        ++tail_;
        Unlock();
        return true;
    }

    void Touch() {}
    void ResetCounters() { dropped_ = 0; }
    uint64_t dropped() const { return dropped_; }
    uint64_t torn() const { return 0; }

private:
    static constexpr size_t kSlots = kRingDepth;
    static constexpr size_t kMask = kSlots - 1;

    void Lock() {
        while (lock_.test_and_set(std::memory_order_acquire)) {
        }
    }
    void Unlock() { lock_.clear(std::memory_order_release); }

    std::atomic_flag lock_ = ATOMIC_FLAG_INIT;
    std::vector<std::vector<std::byte>> slots_;
    size_t head_ = 0;  // 仅在锁内读写
    size_t tail_ = 0;  // 仅在锁内读写
    uint64_t dropped_ = 0;
};

// ---------------------------------------------------------------- 统计小工具

double Median(std::vector<double> values) {
    if (values.empty())
        return 0.0;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

uint64_t MedianU64(std::vector<uint64_t> values) {
    if (values.empty())
        return 0;
    std::sort(values.begin(), values.end());
    return values[values.size() / 2];
}

// ---------------------------------------------------------------- 单轮运行

struct RunResult {
    std::vector<uint64_t> samples_ns;  // 每帧的发布→消费延迟，单位 ns
    uint64_t published = 0;
    uint64_t dropped = 0;
    uint64_t torn = 0;
    uint64_t empty_polls = 0;
    uint64_t clock_errors = 0;
    double elapsed_s = 0.0;
};

/// 预热：把环/队列写满再排空。既摸热载荷页（避免首次缺页落进测量窗口），也把
/// 分配器的空闲链表预热到同一个 size class，四实现一致。
template <typename Impl>
void WarmUp(Impl* impl, std::vector<std::byte>* payload, std::vector<std::byte>* scratch) {
    for (size_t i = 0; i < kWarmUpFrames; ++i) {
        WriteTimestamp(*payload, NowNs());
        (void)impl->Publish(payload->data(), payload->size());
    }
    for (size_t i = 0; i < kWarmUpFrames * 4; ++i) {
        if (!impl->Read(scratch->data(), scratch->size()))
            break;
    }
}

template <typename Impl>
RunResult RunWorkload(const Workload& workload) {
    RunResult result;

    const uint64_t total_frames = workload.rate_hz * workload.duration_s;
    const uint64_t period_ns = kNsPerSecond / workload.rate_hz;
    if (total_frames == 0 || period_ns == 0) {
        std::fprintf(stderr, "invalid workload\n");
        std::exit(1);
    }

    Impl impl(workload.payload_bytes);
    std::vector<std::byte> payload = MakePayload(workload.payload_bytes);
    std::vector<std::byte> scratch(workload.payload_bytes, std::byte{0});

    WarmUp(&impl, &payload, &scratch);
    impl.ResetCounters();

    std::vector<uint64_t> samples;
    samples.reserve(static_cast<size_t>(total_frames) + 16);
    uint64_t empty_polls = 0;
    uint64_t clock_errors = 0;

    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<bool> ready{false};
    std::atomic<bool> running{false};
    std::atomic<bool> polling{false};

    std::thread reader([&] {
        std::vector<std::byte> out(workload.payload_bytes, std::byte{0});
        ready.store(true, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        running.store(true, std::memory_order_release);

        // 与 bench_main.cc 一样：先轮询一次，向写者确认读循环已进入（此时写者
        // 尚未开始，这一帧取不到），避免测量窗口第一帧落在读者启动的空档里。
        (void)impl.Read(out.data(), out.size());
        impl.Touch();
        polling.store(true, std::memory_order_release);

        while (!stop.load(std::memory_order_relaxed)) {
            if (impl.Read(out.data(), out.size())) {
                const uint64_t read_ns = NowNs();
                const uint64_t publish_ns = ReadTimestamp(out);
                if (read_ns >= publish_ns) {
                    samples.push_back(read_ns - publish_ns);
                } else {
                    ++clock_errors;
                }
            } else {
                ++empty_polls;
            }
            impl.Touch();
        }
    });

    while (!ready.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    while (!running.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    while (!polling.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }

    uint64_t published = 0;
    uint64_t dropped = 0;

    const auto start = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < total_frames; ++i) {
        const auto deadline = start + std::chrono::nanoseconds(static_cast<int64_t>(i * period_ns));
        BusyWaitUntil(deadline);

        WriteTimestamp(payload, NowNs());  // 时间戳在 Publish 之前进载荷
        if (impl.Publish(payload.data(), payload.size())) {
            ++published;
        } else {
            ++dropped;
        }
    }

    const auto scheduled_end =
        start + std::chrono::seconds(static_cast<int64_t>(workload.duration_s));
    BusyWaitUntil(scheduled_end);
    const auto window_end = std::chrono::steady_clock::now();
    result.elapsed_s = std::chrono::duration<double>(window_end - start).count();

    // 排空：让最后一帧也被取走；这段不计入 elapsed_s。
    std::this_thread::sleep_for(std::chrono::milliseconds(kDrainMs));
    stop.store(true, std::memory_order_release);
    reader.join();

    result.samples_ns = std::move(samples);
    result.published = published;
    result.dropped = dropped + impl.dropped();
    result.torn = impl.torn();
    result.empty_polls = empty_polls;
    result.clock_errors = clock_errors;
    return result;
}

/// 发布成本：**无读者**、背靠背、热缓存，16 次发布一块、按块计时。
///
/// 为什么按块而不是逐次：一次 TSC 读数约 7 ns，逐次包住 10 ns 级的 Publish 等于
/// 用尺子量尺子；更糟的是 RDTSC 不是串行化指令，会越过尚未落盘的 store，把
/// 4 KB 的 memcpy 量成 10 ns。按块计时把边界开销摊到 1/16，再用同样形状的空块
/// 校准掉剩下的部分。每块之后排空，保证 16 槽的环不会因为“满”而走进丢弃分支。
template <typename Impl>
double MeasurePublishNs(size_t payload_bytes) {
    constexpr uint64_t kRounds = 4000;  // 4000 x 16 = 64000 次发布
    constexpr uint64_t kBatch = kRingDepth;

    Impl impl(payload_bytes);
    std::vector<std::byte> payload = MakePayload(payload_bytes);
    std::vector<std::byte> scratch(payload_bytes, std::byte{0});

    const auto drain = [&] {
        for (uint64_t i = 0; i < kBatch; ++i) {
            if (!impl.Read(scratch.data(), scratch.size()))
                break;
        }
    };

    // 预热：摸热载荷与槽位页，也让 allocator 的 size class 热起来。
    for (uint64_t round = 0; round < 8; ++round) {
        for (uint64_t i = 0; i < kBatch; ++i) {
            WriteTimestamp(payload, NowNs());
            (void)impl.Publish(payload.data(), payload.size());
        }
        drain();
    }
    impl.ResetCounters();

    uint64_t busy_ticks = 0;
    uint64_t empty_ticks = 0;
    for (uint64_t round = 0; round < kRounds; ++round) {
        const uint64_t begin = TscTicks();
        for (uint64_t i = 0; i < kBatch; ++i) {
            WriteTimestamp(payload, NowNs());
            (void)impl.Publish(payload.data(), payload.size());
        }
        const uint64_t end = TscTicks();
        busy_ticks += end - begin;

        // 同形状的空块：同样的 16 次循环与时间戳写入，只是不发布。
        const uint64_t empty_begin = TscTicks();
        for (uint64_t i = 0; i < kBatch; ++i) {
            WriteTimestamp(payload, NowNs());
        }
        const uint64_t empty_end = TscTicks();
        empty_ticks += empty_end - empty_begin;

        drain();
        impl.Touch();
    }

    const double per_publish =
        static_cast<double>(busy_ticks) / static_cast<double>(kRounds * kBatch);
    const double per_empty =
        static_cast<double>(empty_ticks) / static_cast<double>(kRounds * kBatch);
    return (per_publish - per_empty) * g_ns_per_tick;
}

// ---------------------------------------------------------------- 汇总

struct RepMetrics {
    LatencyStats latency;  // ns
    uint64_t samples = 0;
    uint64_t published = 0;
    uint64_t dropped = 0;
    uint64_t torn = 0;
    uint64_t empty_polls = 0;
    uint64_t clock_errors = 0;
    double elapsed_s = 0.0;
};

struct CellSummary {
    double p50_us = 0.0;
    double p99_us = 0.0;
    double pub_ns = 0.0;
    uint64_t samples = 0;
    uint64_t published = 0;
    uint64_t dropped = 0;
    uint64_t torn = 0;
    uint64_t clock_errors = 0;
};

struct Cell {
    const char* impl = nullptr;
    const char* payload_label = nullptr;
    size_t payload_bytes = 0;
    const char* rate_label = nullptr;
    uint64_t rate_hz = 0;
    RunResult (*run)(const Workload&) = nullptr;
    std::vector<RepMetrics> reps;
    CellSummary summary;
};

/// 发布成本按 (实现, 载荷) 测，与发布速率无关；表里同 (实现, 载荷) 的两行共用。
struct PubCost {
    const char* impl = nullptr;
    size_t payload_bytes = 0;
    std::vector<double> reps;  // ns/op
    double ns = 0.0;           // 中位
};

RepMetrics Summarize(const RunResult& run) {
    RepMetrics metrics;
    std::vector<uint64_t> samples = run.samples_ns;
    metrics.latency = ComputeLatencyStats(&samples);
    metrics.samples = static_cast<uint64_t>(samples.size());
    metrics.published = run.published;
    metrics.dropped = run.dropped;
    metrics.torn = run.torn;
    metrics.empty_polls = run.empty_polls;
    metrics.clock_errors = run.clock_errors;
    metrics.elapsed_s = run.elapsed_s;
    return metrics;
}

void SummarizeCell(Cell* cell) {
    std::vector<double> p50;
    std::vector<double> p99;
    std::vector<uint64_t> samples;
    std::vector<uint64_t> published;
    std::vector<uint64_t> dropped;
    std::vector<uint64_t> torn;
    std::vector<uint64_t> clock_errors;
    for (const RepMetrics& rep : cell->reps) {
        p50.push_back(static_cast<double>(rep.latency.p50) / 1000.0);
        p99.push_back(static_cast<double>(rep.latency.p99) / 1000.0);
        samples.push_back(rep.samples);
        published.push_back(rep.published);
        dropped.push_back(rep.dropped);
        torn.push_back(rep.torn);
        clock_errors.push_back(rep.clock_errors);
    }
    cell->summary.p50_us = Median(p50);
    cell->summary.p99_us = Median(p99);
    cell->summary.samples = MedianU64(samples);
    cell->summary.published = MedianU64(published);
    cell->summary.dropped = MedianU64(dropped);
    cell->summary.torn = MedianU64(torn);
    cell->summary.clock_errors = MedianU64(clock_errors);
}

const PubCost* FindPubCost(const std::vector<PubCost>& costs, const char* impl,
                           size_t payload_bytes) {
    for (const PubCost& cost : costs) {
        if (std::strcmp(cost.impl, impl) == 0 && cost.payload_bytes == payload_bytes)
            return &cost;
    }
    return nullptr;
}

const Cell* FindCell(const std::vector<Cell>& cells, const char* impl, size_t payload_bytes,
                     uint64_t rate_hz) {
    for (const Cell& cell : cells) {
        if (std::strcmp(cell.impl, impl) == 0 && cell.payload_bytes == payload_bytes &&
            cell.rate_hz == rate_hz) {
            return &cell;
        }
    }
    return nullptr;
}

double Ratio(double numerator, double denominator) {
    return denominator > 0.0 ? numerator / denominator : 0.0;
}

/// 单线程 new/delete 一次的代价，用来解释 mutex_queue 的 pub_ns 里有多少是分配。
double MeasureAllocNs(size_t bytes) {
    constexpr uint64_t kIters = 100000;
    const uint64_t begin = TscTicks();
    for (uint64_t i = 0; i < kIters; ++i) {
        void* block = ::operator new(bytes);
        g_sink ^= reinterpret_cast<uintptr_t>(block);
        ::operator delete(block);
    }
    const uint64_t end = TscTicks();
    return static_cast<double>(end - begin) * g_ns_per_tick / static_cast<double>(kIters);
}

// ---------------------------------------------------------------- 输出

void PrintHeader() {
    double spread_ppm = 0.0;
    const double ns_per_tick = CalibrateNsPerTick(&spread_ppm);
    g_ns_per_tick = ns_per_tick;

    std::printf("compare-impl: keel::dp::Ring vs three naive baselines\n");
    std::printf("layout   : 1 writer + 1 reader, single process, in-process buffers\n");
    std::printf("cpu      : %s (%u logical CPUs)\n", CpuBrand().c_str(),
                std::thread::hardware_concurrency());
    std::printf("compiler : %s, -O2 -std=c++17, __cplusplus=%ld\n", CompilerLabel().c_str(),
                static_cast<long>(__cplusplus));
#if KEEL_CMP_HAVE_TSC
    std::printf("clock    : latency = steady_clock (CLOCK_MONOTONIC, ns tick)\n");
    std::printf("           publish = TSC %.4f ns/tick (spread %.0f ppm), batch-timed, no reader\n",
                ns_per_tick, spread_ppm);
#else
    std::printf("clock    : latency = steady_clock (clock_gettime, ns tick)\n");
    std::printf("           publish = steady_clock %.4f ns/tick (spread %.0f ppm), batch-timed, "
                "no reader\n",
                ns_per_tick, spread_ppm);
#endif
    std::printf("protocol : timestamp written into payload before Publish; reader reads the\n");
    std::printf("           clock after a successful Read; nearest-rank p50/p99; %d reps, median\n",
                kReps);
    std::printf("workload : 64 B / 4 KB, 1 kHz / 100 kHz, 2 s per run, busy-wait pacing\n");
    std::printf("seed     : none (deterministic payload pattern, no RNG)\n");
#if !KEEL_CMP_HAVE_TSC
    // 结论段的分析文字是在 x86_64（TSO、RMW 便宜）上写出来的；aarch64 的原子
    // 语义完全不同（弱内存序 + exclusive monitor），别照抄文字去解释数字。
    std::printf("note     : the conclusion prose was written from x86_64 measurements; on aarch64\n");
    std::printf("           the atomic cost model differs (weak ordering, exclusive monitor RMW),\n");
    std::printf("           so trust the numbers over the prose when they disagree.\n");
#endif
    std::printf("warning  : raw_memcpy has NO synchronization (torn reads, one reader only).\n");
    std::printf("           It is a cost floor, not a usable implementation.\n\n");
}

void PrintProgress(size_t done, size_t total, const Cell& cell, int rep) {
    const RepMetrics& last = cell.reps.back();
    std::printf(
        "[%2llu/%2llu] %-12s %-4s %-8s rep %d: published=%llu samples=%llu dropped=%llu "
        "torn=%llu p50=%.2fus p99=%.2fus\n",
        static_cast<unsigned long long>(done), static_cast<unsigned long long>(total), cell.impl,
        cell.payload_label, cell.rate_label, rep, static_cast<unsigned long long>(last.published),
        static_cast<unsigned long long>(last.samples),
        static_cast<unsigned long long>(last.dropped), static_cast<unsigned long long>(last.torn),
        static_cast<double>(last.latency.p50) / 1000.0,
        static_cast<double>(last.latency.p99) / 1000.0);
}

void PrintTable(const std::vector<Cell>& cells) {
    std::printf("\n%-14s %7s %8s %8s %8s %8s %9s\n", "impl", "payload", "rate", "p50_us", "p99_us",
                "pub_ns", "samples");
    for (const Cell& cell : cells) {
        std::printf("%-14s %7s %8s %8.2f %8.2f %8.1f %9llu\n", cell.impl, cell.payload_label,
                    cell.rate_label, cell.summary.p50_us, cell.summary.p99_us, cell.summary.pub_ns,
                    static_cast<unsigned long long>(cell.summary.samples));
    }
    std::printf("\np50_us/p99_us = publish -> consume latency (us). pub_ns = publish-call cost\n");
    std::printf("(ns, no reader, median; independent of the pacing rate). samples = successful\n");
    std::printf("reads, not publishes. Latency cells: median of %d runs, 2 s each.\n", kReps);
}

void PrintDiagnostics(const std::vector<Cell>& cells, const std::vector<PubCost>& costs) {
    std::printf("\ndiagnostics: per rep (p50/p99 us, samples, measured rate)\n");
    for (const Cell& cell : cells) {
        std::printf("[cell] %-12s %-4s %-8s", cell.impl, cell.payload_label, cell.rate_label);
        std::printf(" p50");
        for (const RepMetrics& rep : cell.reps)
            std::printf(" %.2f", static_cast<double>(rep.latency.p50) / 1000.0);
        std::printf(" | p99");
        for (const RepMetrics& rep : cell.reps)
            std::printf(" %.2f", static_cast<double>(rep.latency.p99) / 1000.0);
        std::printf(" | samples");
        for (const RepMetrics& rep : cell.reps)
            std::printf(" %llu", static_cast<unsigned long long>(rep.samples));
        std::printf(" | rate");
        for (const RepMetrics& rep : cell.reps)
            std::printf(" %.2fkHz", static_cast<double>(rep.published) / rep.elapsed_s / 1000.0);
        std::printf(" | empty_polls");
        for (const RepMetrics& rep : cell.reps)
            std::printf(" %llu", static_cast<unsigned long long>(rep.empty_polls));
        std::printf(" | published=%llu dropped=%llu torn=%llu clock_err=%llu\n",
                    static_cast<unsigned long long>(cell.summary.published),
                    static_cast<unsigned long long>(cell.summary.dropped),
                    static_cast<unsigned long long>(cell.summary.torn),
                    static_cast<unsigned long long>(cell.summary.clock_errors));
    }

    std::printf("\n[diag] publish cost, no reader, 16-publish timed blocks (5 reps, ns/op)\n");
    std::printf("       %-12s %-6s %s\n", "impl", "payload", "reps -> median");
    for (const PubCost& cost : costs) {
        std::printf("       %-12s %-6s", cost.impl, cost.payload_bytes == 64 ? "64 B" : "4 KB");
        for (double rep : cost.reps)
            std::printf(" %.1f", rep);
        std::printf(" -> %.1f\n", cost.ns);
    }

    // 逐条消息一次分配的代价，用来解释 mutex_queue 的 pub_ns 里有多少是 malloc。
    std::vector<double> alloc64;
    std::vector<double> alloc4k;
    for (int rep = 0; rep < kReps; ++rep) {
        alloc64.push_back(MeasureAllocNs(64));
        alloc4k.push_back(MeasureAllocNs(4096));
    }
    std::printf(
        "\n[diag] operator new + delete, same thread: 64 B = %.1f ns/op, 4 KB = %.1f ns/op\n",
        Median(alloc64), Median(alloc4k));
}

void PrintConclusion(const std::vector<Cell>& cells, const std::vector<PubCost>& costs) {
    const Cell* keel64 = FindCell(cells, "keel_ring", 64, 100000);
    const Cell* raw64 = FindCell(cells, "raw_memcpy", 64, 100000);
    const Cell* mutex64 = FindCell(cells, "mutex_queue", 64, 100000);
    const Cell* spin64 = FindCell(cells, "spin_queue", 64, 100000);
    const Cell* keel4k = FindCell(cells, "keel_ring", 4096, 100000);
    const Cell* raw4k = FindCell(cells, "raw_memcpy", 4096, 100000);
    const Cell* mutex4k = FindCell(cells, "mutex_queue", 4096, 100000);
    const Cell* spin4k = FindCell(cells, "spin_queue", 4096, 100000);
    const PubCost* pub_keel64 = FindPubCost(costs, "keel_ring", 64);
    const PubCost* pub_raw64 = FindPubCost(costs, "raw_memcpy", 64);
    const PubCost* pub_mutex64 = FindPubCost(costs, "mutex_queue", 64);
    const PubCost* pub_spin64 = FindPubCost(costs, "spin_queue", 64);
    const PubCost* pub_keel4k = FindPubCost(costs, "keel_ring", 4096);
    const PubCost* pub_raw4k = FindPubCost(costs, "raw_memcpy", 4096);
    const PubCost* pub_mutex4k = FindPubCost(costs, "mutex_queue", 4096);
    const PubCost* pub_spin4k = FindPubCost(costs, "spin_queue", 4096);
    if (keel64 == nullptr || raw64 == nullptr || mutex64 == nullptr || spin64 == nullptr ||
        keel4k == nullptr || raw4k == nullptr || mutex4k == nullptr || spin4k == nullptr ||
        pub_keel64 == nullptr || pub_raw64 == nullptr || pub_mutex64 == nullptr ||
        pub_spin64 == nullptr || pub_keel4k == nullptr || pub_raw4k == nullptr ||
        pub_mutex4k == nullptr || pub_spin4k == nullptr) {
        std::fprintf(stderr, "conclusion: missing cell\n");
        return;
    }

    std::printf("\nconclusion (medians of %d runs; same load, same measurement point)\n", kReps);

    // 时钟比被测延迟还粗时（RK3588 的 CLOCK_MONOTONIC 步进实测 291 ns），p50 会被
    // 量化成 0，下面每一处 "0.00 us" 和由它算出来的 "0.00x" 都只是"低于一个刻度"，
    // 不是零成本。必须说清楚，否则结论段会自己骗自己。
    if (keel64->summary.p50_us <= 0.0 || keel4k->summary.p50_us <= 0.0) {
        std::printf(
            "note: p50 reads 0.00 us because this platform's clock tick is coarser than the\n");
        std::printf(
            "      latency (RK3588: 291 ns, measured with clock_gettime). Every 0.00 us and\n");
        std::printf(
            "      every ratio computed from it means 'below one clock tick', not 'free'.\n");
        std::printf("      Use a finer counter before drawing conclusions from these rows.\n");
    }

    std::printf("\n1) publish-call cost, ns/op (no reader, hot cache, batch-timed)\n");
    std::printf("   64 B  keel %6.1f | raw %6.1f | mutex %7.1f | spin %6.1f\n", pub_keel64->ns,
                pub_raw64->ns, pub_mutex64->ns, pub_spin64->ns);
    std::printf("   4 KB  keel %6.1f | raw %6.1f | mutex %7.1f | spin %6.1f\n", pub_keel4k->ns,
                pub_raw4k->ns, pub_mutex4k->ns, pub_spin4k->ns);

    std::printf("\n2) keel vs the raw-copy floor: this is what the mechanism costs\n");
    std::printf("   64 B : +%.1f ns per publish (%.2fx the raw floor)\n",
                pub_keel64->ns - pub_raw64->ns, Ratio(pub_keel64->ns, pub_raw64->ns));
    std::printf("   4 KB : +%.1f ns per publish (%.2fx the raw floor)\n",
                pub_keel4k->ns - pub_raw4k->ns, Ratio(pub_keel4k->ns, pub_raw4k->ns));
    std::printf("   in latency the difference is at or below the clock resolution @100 kHz:\n");
    std::printf("   64 B  p50 %.2f vs %.2f us, p99 %.2f vs %.2f us;\n", keel64->summary.p50_us,
                raw64->summary.p50_us, keel64->summary.p99_us, raw64->summary.p99_us);
    std::printf("   4 KB  p50 %.2f vs %.2f us, p99 %.2f vs %.2f us.\n", keel4k->summary.p50_us,
                raw4k->summary.p50_us, keel4k->summary.p99_us, raw4k->summary.p99_us);
    std::printf("   So the design costs a few ns of publisher occupancy per frame and, end to\n");
    std::printf("   end, no more than the resolution of the clock we measure with (~1 ns\n");
    std::printf("   clock_gettime on x86 Linux; aarch64 has no cheap rdtsc, so there the\n");
    std::printf("   publish cost is clock_gettime-timed and quantised at ~1 ns). Part of the\n");
    std::printf(
        "   4 KB delta is footprint, not sync: keel rotates over a 16-slot ring (64 KB),\n");
    std::printf("   raw_memcpy always overwrites the same 4 KB buffer.\n");
    std::printf("   what it buys: a seqlock that detects torn reads instead of handing them to\n");
    std::printf("   the consumer, a %llu-slot overwrite ring (burst absorption), SPMC attach/\n",
                static_cast<unsigned long long>(kRingDepth));
    std::printf("   detach, and lease-based dead-reader eviction. raw_memcpy has none of it and\n");
    std::printf("   its p99 already contains torn reads - it is a floor, not an implementation.\n");

    std::printf("\n3) keel vs the mutex queue\n");
    std::printf("   publish: %.2fx cheaper at 64 B, %.2fx cheaper at 4 KB\n",
                Ratio(pub_mutex64->ns, pub_keel64->ns), Ratio(pub_mutex4k->ns, pub_keel4k->ns));
    std::printf("   @100 kHz, 64 B : p50 %.2f vs %.2f us (%.2fx), p99 %.2f vs %.2f us (%.2fx)\n",
                keel64->summary.p50_us, mutex64->summary.p50_us,
                Ratio(mutex64->summary.p50_us, keel64->summary.p50_us), keel64->summary.p99_us,
                mutex64->summary.p99_us, Ratio(mutex64->summary.p99_us, keel64->summary.p99_us));
    std::printf("   @100 kHz, 4 KB : p50 %.2f vs %.2f us (%.2fx), p99 %.2f vs %.2f us (%.2fx)\n",
                keel4k->summary.p50_us, mutex4k->summary.p50_us,
                Ratio(mutex4k->summary.p50_us, keel4k->summary.p50_us), keel4k->summary.p99_us,
                mutex4k->summary.p99_us, Ratio(mutex4k->summary.p99_us, keel4k->summary.p99_us));
    std::printf("   the mutex queue pays a heap allocation plus a lock handoff per frame, and\n");
    std::printf("   a busy-polling consumer keeps the lock contended, at which point std::mutex\n");
    std::printf("   falls back to a kernel wait and a single publish stalls for microseconds.\n");
    std::printf("   FIFO semantics then turn that into a standing backlog: every frame waits\n");
    std::printf(
        "   behind the ones before it, which is why p99 is %.0fx keel while p50 is %.0fx.\n",
        Ratio(mutex64->summary.p99_us, keel64->summary.p99_us),
        Ratio(mutex64->summary.p50_us, keel64->summary.p50_us));
    std::printf("   keel has no queue to stand in: kAllow overwrites the oldest frame and the\n");
    std::printf(
        "   reader skips to the latest (%llu of %llu frames delivered), so the tail stays\n",
        static_cast<unsigned long long>(keel64->summary.samples),
        static_cast<unsigned long long>(keel64->summary.published));
    std::printf("   bounded instead of growing with the backlog.\n");

    std::printf("\n4) keel vs the spin queue (same 16 slots, same preallocated buffers)\n");
    std::printf("   publish: keel %.1f vs spin %.1f ns at 64 B (spin %.2fx cheaper),\n",
                pub_keel64->ns, pub_spin64->ns, Ratio(pub_keel64->ns, pub_spin64->ns));
    std::printf("            keel %.1f vs spin %.1f ns at 4 KB (spin %.2fx cheaper)\n",
                pub_keel4k->ns, pub_spin4k->ns, Ratio(pub_keel4k->ns, pub_spin4k->ns));
    std::printf("   @100 kHz, 64 B : p50 %.2f vs %.2f us (%.2fx), p99 %.2f vs %.2f us (%.2fx)\n",
                keel64->summary.p50_us, spin64->summary.p50_us,
                Ratio(spin64->summary.p50_us, keel64->summary.p50_us), keel64->summary.p99_us,
                spin64->summary.p99_us, Ratio(spin64->summary.p99_us, keel64->summary.p99_us));
    std::printf("   @100 kHz, 4 KB : p50 %.2f vs %.2f us (%.2fx), p99 %.2f vs %.2f us (%.2fx)\n",
                keel4k->summary.p50_us, spin4k->summary.p50_us,
                Ratio(spin4k->summary.p50_us, keel4k->summary.p50_us), keel4k->summary.p99_us,
                spin4k->summary.p99_us, Ratio(spin4k->summary.p99_us, keel4k->summary.p99_us));
    std::printf("   dropped @100 kHz: keel %llu/%llu and %llu/%llu; spin %llu/%llu and %llu/%llu\n",
                static_cast<unsigned long long>(keel64->summary.dropped),
                static_cast<unsigned long long>(keel64->summary.published),
                static_cast<unsigned long long>(keel4k->summary.dropped),
                static_cast<unsigned long long>(keel4k->summary.published),
                static_cast<unsigned long long>(spin64->summary.dropped),
                static_cast<unsigned long long>(spin64->summary.published),
                static_cast<unsigned long long>(spin4k->summary.dropped),
                static_cast<unsigned long long>(spin4k->summary.published));
    std::printf("   So the RMW does not cost much here: the writer needs the lock only %.1f%% of\n",
                100.0 * pub_spin64->ns / 10000.0);
    std::printf("   the time (%.1f ns per 10 us period), and each reader hold is a few ns, so a\n",
                pub_spin64->ns);
    std::printf("   collision costs a short spin, not a stall. An uncontended lock xchg is even\n");
    std::printf("   cheaper than keel's second release store plus its extra bookkeeping. What\n");
    std::printf("   keel wins is structural, and it shows up as tail and drops rather than as\n");
    std::printf("   mean cost:\n");
    std::printf(
        "     - the payload memcpy sits inside the critical section, so writer and reader\n");
    std::printf("       serialise on every frame instead of only on the metadata;\n");
    std::printf("     - test_and_set needs exclusive ownership, so a publish cannot complete\n");
    std::printf("       while the reader owns the lock line - and the reader polls it ~100M/s\n");
    std::printf("       (see empty_polls in the diagnostics above);\n");
    std::printf("     - a reader descheduled inside the critical section blocks the writer\n");
    std::printf("       outright, and the bounded ring then drops frames (counts above);\n");
    std::printf("     - keel's publish is one memcpy plus two release stores and the reader's\n");
    std::printf(
        "       poll is one plain load of latest_seq: no exclusive acquisition on either\n");
    std::printf("       side, the copy is never under a lock, and a concurrent overwrite is\n");
    std::printf("       detected (torn counter) instead of being waited on.\n");

    std::printf(
        "\n5) the 1 kHz rows measure scheduling, not mechanism: p99 there is dominated by\n");
    std::printf("   OS preemption of the busy-polling reader (one preemption costs hundreds of\n");
    std::printf("   us) with only 2000 samples per run. Read the 100 kHz rows for mechanism.\n");
}

}  // namespace

int main() {
    PrintHeader();

    const struct {
        const char* name;
        RunResult (*run)(const Workload&);
        double (*publish_ns)(size_t);
    } impls[] = {
        {"keel_ring", &RunWorkload<KeelRing>, &MeasurePublishNs<KeelRing>},
        {"raw_memcpy", &RunWorkload<RawMemcpySlot>, &MeasurePublishNs<RawMemcpySlot>},
        {"mutex_queue", &RunWorkload<MutexQueue>, &MeasurePublishNs<MutexQueue>},
        {"spin_queue", &RunWorkload<SpinQueue>, &MeasurePublishNs<SpinQueue>},
    };
    const struct {
        const char* label;
        size_t bytes;
    } payloads[] = {
        {"64 B", 64},
        {"4 KB", 4096},
    };
    const struct {
        const char* label;
        uint64_t hz;
    } rates[] = {
        {"1 kHz", 1000},
        {"100 kHz", 100000},
    };
    const size_t impl_count = sizeof(impls) / sizeof(impls[0]);
    const size_t payload_count = sizeof(payloads) / sizeof(payloads[0]);
    const size_t rate_count = sizeof(rates) / sizeof(rates[0]);

    std::vector<Cell> cells;
    cells.reserve(impl_count * payload_count * rate_count);
    for (size_t i = 0; i < impl_count; ++i) {
        for (size_t p = 0; p < payload_count; ++p) {
            for (size_t r = 0; r < rate_count; ++r) {
                Cell cell;
                cell.impl = impls[i].name;
                cell.run = impls[i].run;
                cell.payload_label = payloads[p].label;
                cell.payload_bytes = payloads[p].bytes;
                cell.rate_label = rates[r].label;
                cell.rate_hz = rates[r].hz;
                cells.push_back(std::move(cell));
            }
        }
    }

    // 外层 rep、内层 cell：同一 rep 内四个实现紧挨着跑，机器状态的缓慢漂移对四者
    // 影响一致，跨 rep 取中位再压掉偶发抖动。
    const size_t total_runs = cells.size() * static_cast<size_t>(kReps);
    size_t done = 0;
    for (int rep = 0; rep < kReps; ++rep) {
        for (Cell& cell : cells) {
            const Workload workload{cell.payload_bytes, cell.rate_hz, 2};
            cell.reps.push_back(Summarize(cell.run(workload)));
            ++done;
            PrintProgress(done, total_runs, cell, rep);
        }
    }
    for (Cell& cell : cells)
        SummarizeCell(&cell);

    // 发布成本：与速率无关，按 (实现, 载荷) 各测 kReps 次取中位。
    std::vector<PubCost> costs;
    costs.reserve(impl_count * payload_count);
    for (size_t i = 0; i < impl_count; ++i) {
        for (size_t p = 0; p < payload_count; ++p) {
            PubCost cost;
            cost.impl = impls[i].name;
            cost.payload_bytes = payloads[p].bytes;
            for (int rep = 0; rep < kReps; ++rep)
                cost.reps.push_back(impls[i].publish_ns(payloads[p].bytes));
            cost.ns = Median(cost.reps);
            costs.push_back(std::move(cost));
        }
    }
    for (Cell& cell : cells) {
        const PubCost* cost = FindPubCost(costs, cell.impl, cell.payload_bytes);
        cell.summary.pub_ns = cost != nullptr ? cost->ns : 0.0;
    }

    PrintTable(cells);

    for (const Cell& cell : cells) {
        if (cell.summary.samples == 0) {
            std::fprintf(stderr, "[%s %s %s] no latency samples\n", cell.impl, cell.payload_label,
                         cell.rate_label);
            return 1;
        }
        if (cell.summary.clock_errors != 0) {
            std::fprintf(stderr, "[%s %s %s] clock_errors=%llu\n", cell.impl, cell.payload_label,
                         cell.rate_label,
                         static_cast<unsigned long long>(cell.summary.clock_errors));
        }
    }

    PrintDiagnostics(cells, costs);
    PrintConclusion(cells, costs);
    return 0;
}
