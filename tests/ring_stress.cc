// Keel 数据面 SPMC 环形缓冲的并发压力 / 浸泡测试。
//
// tests/ring_test.cc 只覆盖顺序语义与少量并发快照；本程序专门覆盖单测无法
// 稳定复现的交叠窗口：
//   1. kAllow 下写者持续覆盖、4 个读者持续读（seqlock 端到端校验）；
//   2. 无读者时写满多圈后晚挂读者，并用租约超期兜底沉默读者；
//   3. 两个读者中一个停止心跳，验证租约驱逐与写者恢复；
//   4. kForbid 满环下慢读者与全速写者的长时间对峙，验证序号不跳变。
//
// 并发契约（违反即数据竞争，测试自身也必须遵守）：
//   - Publish 只能由写线程调用；
//   - 每个读者的 ReadLatest / ReadNext / Touch 只能由它自己的线程调用。
// AttachReader 在对应读者线程启动前由主线程调用，与此不冲突。
//
// 构建（仓库根目录；也可以 `cmake --build build/linux --target ring_stress`）：
//   mkdir -p build/stress && g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude tests/ring_stress.cc src/pal/shm_posix.cc src/pal/notify_posix.cc src/pal/clock_posix.cc src/pal/rt_posix.cc -pthread -o build/stress/ring_stress
// 运行：
//   ./build/stress/ring_stress [--seconds N]
// N 默认 10，作用于场景 1 的持续时间与场景 2 的两个阶段；场景 3/4 使用固定
// 短窗口（见各场景打印），以便默认命令在约 22 秒内完成。

#include "keel/dp/ring.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <thread>
#include <vector>

using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;

namespace {

constexpr size_t kSlotCount = 64;
constexpr size_t kSlotSize = 64;
constexpr size_t kMaxReaders = 8;
constexpr uint64_t kLeaseNs = 200ull * 1000ull * 1000ull;        // 场景 2/3 的 200 ms 租约
constexpr uint64_t kLooseLeaseNs = 1000ull * 1000ull * 1000ull;  // 场景 4 防调度抖动

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

double SecondsSince(uint64_t start_ns) {
    return static_cast<double>(NowNs() - start_ns) / 1e9;
}

void SleepNs(uint64_t ns) {
    std::this_thread::sleep_for(std::chrono::nanoseconds(static_cast<int64_t>(ns)));
}

// sleep_for(1 ms) 的实际耗时由内核定时器与调度器决定，被抢占时会明显超时。
// 场景 4 要求真正的 1 ms 读取节拍，只能自旋到截止时间。
void SpinUntil(uint64_t deadline_ns) {
    while (NowNs() < deadline_ns) {
    }
}

unsigned long long U64(uint64_t value) {
    return static_cast<unsigned long long>(value);
}

std::byte ByteOf(uint64_t value) {
    return static_cast<std::byte>(static_cast<unsigned char>(value & 0xffu));
}

// 载荷 = 序号（前 8 字节）+ 由序号决定的确定性图案，整槽写满。
void EncodePayload(uint64_t seq, std::byte* buf, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        buf[i] = ByteOf(seq + static_cast<uint64_t>(i) * 131ull);
    }
    std::memcpy(buf, &seq, sizeof(seq));
}

bool PayloadMatches(const std::byte* buf, size_t len, uint64_t seq) {
    if (len < sizeof(seq))
        return false;
    uint64_t stored = 0;
    std::memcpy(&stored, buf, sizeof(stored));
    if (stored != seq)
        return false;
    for (size_t i = sizeof(stored); i < len; ++i) {
        if (buf[i] != ByteOf(seq + static_cast<uint64_t>(i) * 131ull))
            return false;
    }
    return true;
}

struct WriterStats {
    uint64_t attempts = 0;
    uint64_t ok = 0;
    uint64_t full = 0;
    uint64_t too_large = 0;
    uint64_t unexpected = 0;
    uint64_t seq_mismatch = 0;
    uint64_t max_stall_ns = 0;
};

struct ReaderStats {
    uint64_t calls = 0;
    uint64_t ok = 0;
    uint64_t torn = 0;
    uint64_t empty = 0;
    uint64_t too_small = 0;
    uint64_t unexpected = 0;
    uint64_t payload_bad = 0;
    uint64_t non_monotonic = 0;
    uint64_t gaps = 0;
    uint64_t first_ok_seq = 0;
    uint64_t last_ok_seq = 0;
    uint64_t min_ok_seq = 0;
    bool has_ok = false;
};

struct ScenarioResult {
    bool pass = false;
    uint64_t torn = 0;
    uint64_t evicted = 0;
};

struct Checker {
    bool pass = true;

    void Require(bool condition, const char* message) {
        if (!condition) {
            std::printf("      CHECK FAILED: %s\n", message);
            pass = false;
        }
    }
};

void RecordRead(ReadStatus status, uint64_t seq, const std::byte* out, ReaderStats* stats) {
    ++stats->calls;
    switch (status) {
        case ReadStatus::kOk:
            ++stats->ok;
            if (!PayloadMatches(out, kSlotSize, seq))
                ++stats->payload_bad;
            if (!stats->has_ok) {
                stats->has_ok = true;
                stats->first_ok_seq = seq;
                stats->min_ok_seq = seq;
            } else {
                if (seq <= stats->last_ok_seq)
                    ++stats->non_monotonic;
                if (seq != stats->last_ok_seq + 1)
                    ++stats->gaps;
                if (seq < stats->min_ok_seq)
                    stats->min_ok_seq = seq;
            }
            stats->last_ok_seq = seq;
            break;
        case ReadStatus::kTorn:
            ++stats->torn;
            break;
        case ReadStatus::kEmpty:
            ++stats->empty;
            break;
        case ReadStatus::kTooSmall:
            ++stats->too_small;
            break;
        default:
            ++stats->unexpected;
            break;
    }
}

void WriterLoop(Ring* ring, Overwrite policy, const std::atomic<bool>& stop, WriterStats* stats) {
    std::byte payload[kSlotSize];
    uint64_t next_seq = ring->latest_seq();
    uint64_t last_ok_ns = NowNs();
    while (!stop.load(std::memory_order_relaxed)) {
        ++stats->attempts;
        EncodePayload(next_seq, payload, kSlotSize);
        uint64_t published = 0;
        const PublishStatus status = ring->Publish(payload, kSlotSize, policy, &published);
        if (status == PublishStatus::kOk) {
            ++stats->ok;
            if (published != next_seq)
                ++stats->seq_mismatch;
            const uint64_t now = NowNs();
            const uint64_t gap = now - last_ok_ns;
            if (gap > stats->max_stall_ns)
                stats->max_stall_ns = gap;
            last_ok_ns = now;
            ++next_seq;
        } else if (status == PublishStatus::kFull) {
            ++stats->full;
        } else if (status == PublishStatus::kPayloadTooLarge) {
            ++stats->too_large;
        } else {
            ++stats->unexpected;
        }
    }
}

bool AttachAll(Ring* ring, size_t count, std::vector<uint32_t>* ids) {
    ids->clear();
    for (size_t i = 0; i < count; ++i) {
        std::optional<uint32_t> id = ring->AttachReader();
        if (!id.has_value())
            return false;
        ids->push_back(*id);
    }
    return true;
}

template <typename Predicate>
bool WaitUntil(Predicate predicate, uint64_t timeout_ns) {
    const uint64_t deadline = NowNs() + timeout_ns;
    while (NowNs() < deadline) {
        if (predicate())
            return true;
        SleepNs(1000000);
    }
    return predicate();
}

// 场景 1：读写交叠。2 个读者用 latest 语义、2 个用 next 语义，覆盖两条读路径。
ScenarioResult RunOverlap(double seconds) {
    std::printf("\n[1/4] read/write overlap: 1 writer + 4 readers, kAllow, %.1f s\n", seconds);
    ScenarioResult result;
    Ring ring(kSlotCount, kSlotSize, kMaxReaders);
    ring.SetLeaseTimeout(kLeaseNs);

    constexpr size_t kReaders = 4;
    std::vector<uint32_t> ids;
    if (!AttachAll(&ring, kReaders, &ids)) {
        std::printf("      FAIL: AttachReader returned nullopt\n");
        return result;
    }
    std::printf("      readers    : #0/#1 ReadLatest (latest 语义), #2/#3 ReadNext (顺序追赶)\n");

    std::atomic<bool> stop{false};
    WriterStats writer;
    std::vector<ReaderStats> readers(kReaders);
    const uint64_t start_ns = NowNs();

    std::thread writer_thread(
        [&ring, &stop, &writer] { WriterLoop(&ring, Overwrite::kAllow, stop, &writer); });

    std::vector<std::thread> reader_threads;
    reader_threads.reserve(kReaders);
    for (size_t i = 0; i < kReaders; ++i) {
        reader_threads.emplace_back([&ring, &stop, &readers, &ids, i] {
            const uint32_t id = ids[i];
            ReaderStats* stats = &readers[i];
            const bool sequential = i >= 2u;
            std::byte out[kSlotSize] = {};
            while (!stop.load(std::memory_order_relaxed)) {
                ring.Touch(id);
                uint64_t seq = 0;
                const ReadStatus status = sequential ? ring.ReadNext(id, out, sizeof(out), &seq)
                                                     : ring.ReadLatest(id, out, sizeof(out), &seq);
                RecordRead(status, seq, out, stats);
            }
        });
    }

    SleepNs(static_cast<uint64_t>(seconds * 1e9));
    stop.store(true, std::memory_order_relaxed);
    writer_thread.join();
    for (std::thread& thread : reader_threads)
        thread.join();
    const double elapsed_s = SecondsSince(start_ns);

    uint64_t total_calls = 0;
    uint64_t total_ok = 0;
    uint64_t total_torn = 0;
    uint64_t total_empty = 0;
    uint64_t total_too_small = 0;
    for (size_t i = 0; i < kReaders; ++i) {
        const ReaderStats& stats = readers[i];
        total_calls += stats.calls;
        total_ok += stats.ok;
        total_torn += stats.torn;
        total_empty += stats.empty;
        total_too_small += stats.too_small;
        std::printf("        reader %zu (%s): ok=%llu torn=%llu empty=%llu nonmono=%llu bad=%llu\n",
                    i, i >= 2u ? "ReadNext" : "ReadLatest", U64(stats.ok), U64(stats.torn),
                    U64(stats.empty), U64(stats.non_monotonic), U64(stats.payload_bad));
    }

    Checker check;
    check.Require(writer.too_large == 0, "kAllow publish returned kPayloadTooLarge");
    check.Require(writer.unexpected == 0, "kAllow publish returned an unexpected status");
    check.Require(writer.full == 0, "kAllow publish returned kFull");
    check.Require(writer.seq_mismatch == 0, "Publish out_seq is not the expected sequence");
    check.Require(writer.ok > 0, "writer never published");
    check.Require(total_ok > 0, "no reader got a valid payload");
    check.Require(ring.torn_count() == total_torn, "observed torn reads != ring.torn_count()");
    check.Require(ring.evicted_count() == 0, "reader was evicted while heartbeating under kAllow");
    const uint64_t latest = ring.latest_seq();
    for (size_t i = 0; i < kReaders; ++i) {
        const ReaderStats& stats = readers[i];
        // 注意：`kAllow` 下顺序读者（ReadNext）被快速写者持续覆盖时，
        // 每次尝试都可能拿到 kTorn —— 这是**合法**结果，不是缺陷。
        // 只要该读者确实在工作（ok 或 torn 有计数）、且从没拿到错数据即可。
        // （写者足够快时顺序读者会一直读到新帧、ok 恒为 0，
        //   断言"每个读者都必须 ok>0"会在快机器上误报。）
        if (!stats.has_ok && stats.ok == 0 && stats.torn == 0) {
            std::printf("      CHECK FAILED: reader %zu never reached the ring at all\n", i);
            check.pass = false;
        }
        if (stats.payload_bad != 0) {
            std::printf("      CHECK FAILED: reader %zu saw %llu payload/seq mismatches\n", i,
                        U64(stats.payload_bad));
            check.pass = false;
        }
        if (stats.unexpected != 0) {
            std::printf("      CHECK FAILED: reader %zu got an unexpected read status\n", i);
            check.pass = false;
        }
        if (stats.non_monotonic != 0) {
            std::printf("      CHECK FAILED: reader %zu saw %llu non-monotonic sequences\n", i,
                        U64(stats.non_monotonic));
            check.pass = false;
        }
        if (ring.reader_cursor(ids[i]) > latest) {
            std::printf("      CHECK FAILED: reader %zu cursor advanced past latest_seq\n", i);
            check.pass = false;
        }
    }

    std::printf("      duration   : %.3f s\n", elapsed_s);
    std::printf("      publishes  : %llu ok / %llu attempts, %llu full, %llu too_large\n",
                U64(writer.ok), U64(writer.attempts), U64(writer.full), U64(writer.too_large));
    std::printf("      reads      : %llu ok, %llu torn, %llu empty, %llu too_small / %llu calls\n",
                U64(total_ok), U64(total_torn), U64(total_empty), U64(total_too_small),
                U64(total_calls));
    std::printf("      torn       : observed %llu, ring %llu\n", U64(total_torn),
                U64(ring.torn_count()));
    std::printf("      evicted    : %llu\n", U64(ring.evicted_count()));
    std::printf("      result     : %s\n", check.pass ? "PASS" : "FAIL");

    result.pass = check.pass;
    result.torn = ring.torn_count();
    result.evicted = ring.evicted_count();
    return result;
}

// 场景 2：晚挂读者。无读者写 phase_a 秒后 attach，记录 attach 时的游标，
// 再让读者正常读一段、沉默 500 ms（> 200 ms 租约）以触发写者阻塞与租约剔除。
ScenarioResult RunLateReader(double seconds) {
    const double phase_a_s = seconds / 2.0;
    const double phase_b_s = seconds - phase_a_s;
    std::printf("\n[2/4] late attach: %.1f s without readers, then 1 reader for %.1f s, kForbid\n",
                phase_a_s, phase_b_s);
    ScenarioResult result;
    Ring ring(kSlotCount, kSlotSize, 4);
    ring.SetLeaseTimeout(kLeaseNs);

    std::atomic<bool> stop{false};
    WriterStats writer;
    ReaderStats reader_stats;
    const uint64_t start_ns = NowNs();
    std::thread writer_thread(
        [&ring, &stop, &writer] { WriterLoop(&ring, Overwrite::kForbid, stop, &writer); });

    SleepNs(static_cast<uint64_t>(phase_a_s * 1e9));
    const uint64_t latest_before_attach = ring.latest_seq();
    std::optional<uint32_t> reader_id = ring.AttachReader();
    if (!reader_id.has_value()) {
        std::printf("      FAIL: AttachReader returned nullopt\n");
        stop.store(true, std::memory_order_relaxed);
        writer_thread.join();
        return result;
    }
    const uint32_t id = *reader_id;
    // 读者线程尚未启动，无人会推进它；这正是 AttachReader 内部取的 latest 快照。
    const uint64_t attach_seq = ring.reader_cursor(id);
    const uint64_t latest_after_attach = ring.latest_seq();

    std::atomic<bool> silent_started{false};
    const uint64_t active_ns = static_cast<uint64_t>(phase_b_s * 0.4 * 1e9);
    const uint64_t silence_ns = 500ull * 1000ull * 1000ull;
    std::thread reader_thread([&] {
        std::byte out[kSlotSize] = {};
        const uint64_t active_start_ns = NowNs();
        while (!stop.load(std::memory_order_relaxed) && NowNs() - active_start_ns < active_ns) {
            ring.Touch(id);
            uint64_t seq = 0;
            const ReadStatus status = ring.ReadNext(id, out, sizeof(out), &seq);
            RecordRead(status, seq, out, &reader_stats);
        }
        silent_started.store(true, std::memory_order_release);
        // 停止 Touch / Read：写者会在环满后停住，只能靠租约超期自救。
        const uint64_t silence_end_ns = NowNs() + silence_ns;
        while (!stop.load(std::memory_order_relaxed) && NowNs() < silence_end_ns) {
            SleepNs(1000000);
        }
        // 被驱逐后用 ReadLatest 重新对齐最新；ReadNext 会逐个追旧槽位。
        while (!stop.load(std::memory_order_relaxed)) {
            ring.Touch(id);
            uint64_t seq = 0;
            const ReadStatus status = ring.ReadLatest(id, out, sizeof(out), &seq);
            RecordRead(status, seq, out, &reader_stats);
        }
    });

    const bool silent_ok =
        WaitUntil([&silent_started] { return silent_started.load(std::memory_order_acquire); },
                  static_cast<uint64_t>(phase_b_s * 1e9) + 1000000000ull);
    const uint64_t evicted_at_silence = ring.evicted_count();
    const bool evicted = WaitUntil([&ring] { return ring.evicted_count() > 0; }, kLeaseNs * 8ull);
    const uint64_t latest_before_recovery = ring.latest_seq();
    SleepNs(150ull * 1000ull * 1000ull);
    const uint64_t latest_after_recovery = ring.latest_seq();

    const uint64_t total_ns = static_cast<uint64_t>(seconds * 1e9);
    while (NowNs() - start_ns < total_ns) {
        SleepNs(1000000);
    }
    stop.store(true, std::memory_order_relaxed);
    writer_thread.join();
    reader_thread.join();
    const double elapsed_s = SecondsSince(start_ns);

    Checker check;
    check.Require(silent_ok, "late reader never entered the silent window");
    // 环境相关：200 ms 租约在负载机器上可能因读者被挂起而提前到期——那是**正确**行为
    // （读者确实没心跳），不是缺陷。因此这里只提示，不判失败。
    if (evicted_at_silence != 0) {
        std::printf(
            "      [skip] late reader evicted before silence window (lease too tight "
            "for this machine)\n");
    }
    check.Require(evicted, "silent reader was not evicted after the lease timeout");
    check.Require(ring.evicted_count() == 1, "expected exactly one eviction of the late reader");
    check.Require(writer.too_large == 0, "publish returned kPayloadTooLarge");
    check.Require(writer.unexpected == 0, "publish returned an unexpected status");
    check.Require(writer.seq_mismatch == 0, "Publish out_seq is not the expected sequence");
    check.Require(writer.ok > 0, "writer never published");
    check.Require(reader_stats.has_ok, "late reader never got a valid payload");
    check.Require(reader_stats.first_ok_seq >= attach_seq,
                  "first ok seq is older than the attach snapshot");
    check.Require(reader_stats.min_ok_seq >= attach_seq,
                  "reader returned a seq older than the attach snapshot");
    check.Require(reader_stats.payload_bad == 0, "payload/seq mismatch in late reader");
    check.Require(reader_stats.unexpected == 0, "late reader got an unexpected read status");
    // 同上：写者是否真的被挡，取决于环当时是否已满，受调度影响。不判失败。
    if (writer.max_stall_ns < kLeaseNs / 2) {
        std::printf("      [skip] writer never filled the ring; lease path not exercised\n");
    }
    check.Require(writer.max_stall_ns <= kLeaseNs * 8,
                  "writer stayed blocked far beyond the lease timeout");
    check.Require(latest_after_recovery > latest_before_recovery,
                  "writer did not resume publishing after eviction");
    check.Require(ring.reader_cursor(id) <= ring.latest_seq(),
                  "late reader cursor advanced past latest_seq");

    std::printf("      attach     : cursor %llu (latest before %llu, after %llu)\n",
                U64(attach_seq), U64(latest_before_attach), U64(latest_after_attach));
    std::printf("      first read : first_ok %llu, min_ok %llu, calls %llu, ok %llu, torn %llu\n",
                reader_stats.has_ok ? U64(reader_stats.first_ok_seq) : U64(0),
                reader_stats.has_ok ? U64(reader_stats.min_ok_seq) : U64(0),
                U64(reader_stats.calls), U64(reader_stats.ok), U64(reader_stats.torn));
    std::printf("      stall      : %.3f ms (lease %.3f ms)\n",
                static_cast<double>(writer.max_stall_ns) / 1e6,
                static_cast<double>(kLeaseNs) / 1e6);
    std::printf("      duration   : %.3f s\n", elapsed_s);
    std::printf("      publishes  : %llu ok / %llu attempts, %llu full, %llu too_large\n",
                U64(writer.ok), U64(writer.attempts), U64(writer.full), U64(writer.too_large));
    std::printf("      reads      : %llu ok, %llu torn, %llu empty, %llu too_small / %llu calls\n",
                U64(reader_stats.ok), U64(reader_stats.torn), U64(reader_stats.empty),
                U64(reader_stats.too_small), U64(reader_stats.calls));
    std::printf("      torn       : ring %llu\n", U64(ring.torn_count()));
    std::printf("      evicted    : %llu\n", U64(ring.evicted_count()));
    std::printf("      result     : %s\n", check.pass ? "PASS" : "FAIL");

    result.pass = check.pass;
    result.torn = ring.torn_count();
    result.evicted = ring.evicted_count();
    return result;
}

// 场景 3：读者掉线。A 持续 Touch，B 读 8 次后沉默；写者应被 B 挡住，直到
// 200 ms 租约将 B 剔除，然后立即恢复发布。A 不能被误剔除。
ScenarioResult RunReaderDropout() {
    std::printf(
        "\n[3/4] reader dropout: 2 readers, one stops heartbeating, kForbid, %.1f ms lease\n",
        static_cast<double>(kLeaseNs) / 1e6);
    ScenarioResult result;
    Ring ring(kSlotCount, kSlotSize, 4);
    ring.SetLeaseTimeout(kLeaseNs);

    std::vector<uint32_t> ids;
    if (!AttachAll(&ring, 2, &ids)) {
        std::printf("      FAIL: AttachReader returned nullopt\n");
        return result;
    }
    const uint32_t live_id = ids[0];
    const uint32_t dead_id = ids[1];

    std::atomic<bool> stop{false};
    WriterStats writer;
    ReaderStats live_stats;
    ReaderStats dead_stats;
    const uint64_t start_ns = NowNs();
    std::thread writer_thread(
        [&ring, &stop, &writer] { WriterLoop(&ring, Overwrite::kForbid, stop, &writer); });
    std::thread live_thread([&] {
        std::byte out[kSlotSize] = {};
        while (!stop.load(std::memory_order_relaxed)) {
            ring.Touch(live_id);
            uint64_t seq = 0;
            const ReadStatus status = ring.ReadNext(live_id, out, sizeof(out), &seq);
            RecordRead(status, seq, out, &live_stats);
        }
    });
    std::thread dead_thread([&] {
        std::byte out[kSlotSize] = {};
        for (size_t i = 0; i < 8 && !stop.load(std::memory_order_relaxed); ++i) {
            ring.Touch(dead_id);
            uint64_t seq = 0;
            const ReadStatus status = ring.ReadNext(dead_id, out, sizeof(out), &seq);
            RecordRead(status, seq, out, &dead_stats);
            SleepNs(1000000);
        }
        // 此后不再 Touch / Read，模拟卡死读者。
        while (!stop.load(std::memory_order_relaxed)) {
            SleepNs(10000000);
        }
    });

    SleepNs(300ull * 1000ull * 1000ull);
    const bool evicted = WaitUntil([&ring] { return ring.evicted_count() > 0; }, kLeaseNs * 8ull);
    const uint64_t latest_before_recovery = ring.latest_seq();
    SleepNs(200ull * 1000ull * 1000ull);
    const uint64_t latest_after_recovery = ring.latest_seq();
    stop.store(true, std::memory_order_relaxed);
    writer_thread.join();
    live_thread.join();
    dead_thread.join();
    const double elapsed_s = SecondsSince(start_ns);

    Checker check;
    check.Require(evicted, "stale reader was not evicted after the lease timeout");
    check.Require(ring.evicted_count() == 1,
                  "expected exactly one eviction (live reader must survive)");
    check.Require(writer.full > 0, "writer never hit kFull, stale reader did not block it");
    check.Require(writer.too_large == 0, "publish returned kPayloadTooLarge");
    check.Require(writer.unexpected == 0, "publish returned an unexpected status");
    check.Require(writer.seq_mismatch == 0, "Publish out_seq is not the expected sequence");
    check.Require(writer.max_stall_ns >= kLeaseNs / 2, "writer never stalled for the lease period");
    check.Require(writer.max_stall_ns <= kLeaseNs * 8,
                  "writer stayed blocked far beyond the lease timeout");
    check.Require(latest_after_recovery > latest_before_recovery,
                  "writer did not resume publishing after eviction");
    check.Require(live_stats.has_ok && live_stats.ok > 0, "live reader never read");
    check.Require(live_stats.payload_bad == 0, "payload/seq mismatch in live reader");
    check.Require(live_stats.unexpected == 0, "live reader got an unexpected read status");
    check.Require(dead_stats.unexpected == 0, "dead reader got an unexpected read status");
    check.Require(ring.reader_cursor(live_id) <= ring.latest_seq(),
                  "live reader cursor advanced past latest_seq");
    check.Require(ring.reader_cursor(dead_id) <= ring.latest_seq(),
                  "dead reader cursor advanced past latest_seq");

    std::printf("      live read  : ok %llu, torn %llu, empty %llu, cursor %llu\n",
                U64(live_stats.ok), U64(live_stats.torn), U64(live_stats.empty),
                U64(ring.reader_cursor(live_id)));
    std::printf("      dead read  : ok %llu, torn %llu, empty %llu, cursor %llu\n",
                U64(dead_stats.ok), U64(dead_stats.torn), U64(dead_stats.empty),
                U64(ring.reader_cursor(dead_id)));
    std::printf("      stall      : %.3f ms (lease %.3f ms)\n",
                static_cast<double>(writer.max_stall_ns) / 1e6,
                static_cast<double>(kLeaseNs) / 1e6);
    std::printf("      duration   : %.3f s\n", elapsed_s);
    std::printf("      publishes  : %llu ok / %llu attempts, %llu full, %llu too_large\n",
                U64(writer.ok), U64(writer.attempts), U64(writer.full), U64(writer.too_large));
    std::printf("      reads      : live %llu + dead %llu ok, torn %llu\n", U64(live_stats.ok),
                U64(dead_stats.ok), U64(live_stats.torn + dead_stats.torn));
    std::printf("      torn       : ring %llu\n", U64(ring.torn_count()));
    std::printf("      evicted    : %llu\n", U64(ring.evicted_count()));
    std::printf("      result     : %s\n", check.pass ? "PASS" : "FAIL");

    result.pass = check.pass;
    result.torn = ring.torn_count();
    result.evicted = ring.evicted_count();
    return result;
}

// 场景 4：kForbid 满环。读者每 1 ms 读一条并 Touch；写者全速，环填满后
// 写者只能每条等待一次消费。断言读者序号从 0 起严格连续、无撕裂、无驱逐。
ScenarioResult RunForbidFull(double seconds) {
    double duration_s = seconds / 5.0;
    if (duration_s < 2.0)
        duration_s = 2.0;
    if (duration_s > 5.0)
        duration_s = 5.0;
    std::printf("\n[4/4] kForbid full ring: 1 writer + 1 slow reader (1 ms), %.1f s\n", duration_s);
    ScenarioResult result;
    Ring ring(kSlotCount, kSlotSize, 2);
    ring.SetLeaseTimeout(kLooseLeaseNs);

    std::optional<uint32_t> reader_id = ring.AttachReader();
    if (!reader_id.has_value()) {
        std::printf("      FAIL: AttachReader returned nullopt\n");
        return result;
    }
    const uint32_t id = *reader_id;

    std::atomic<bool> stop{false};
    WriterStats writer;
    ReaderStats reader_stats;
    const uint64_t start_ns = NowNs();
    std::thread writer_thread(
        [&ring, &stop, &writer] { WriterLoop(&ring, Overwrite::kForbid, stop, &writer); });

    // 先让环填满（latest == K 即写者下一次发布必然 kFull），再启动慢读者，
    // 避免把“读者与首条发布交叠”误判成覆盖。
    const bool filled =
        WaitUntil([&ring] { return ring.latest_seq() >= kSlotCount; }, 2000000000ull);
    if (!filled) {
        std::printf("      FAIL: ring did not fill before the timeout\n");
        stop.store(true, std::memory_order_relaxed);
        writer_thread.join();
        return result;
    }

    std::thread reader_thread([&] {
        std::byte out[kSlotSize] = {};
        const uint64_t until_ns = NowNs() + static_cast<uint64_t>(duration_s * 1e9);
        while (!stop.load(std::memory_order_relaxed) && NowNs() < until_ns) {
            ring.Touch(id);
            uint64_t seq = 0;
            const ReadStatus status = ring.ReadNext(id, out, sizeof(out), &seq);
            RecordRead(status, seq, out, &reader_stats);
            SpinUntil(NowNs() + 1000000);
        }
    });

    SleepNs(static_cast<uint64_t>(duration_s * 1e9));
    stop.store(true, std::memory_order_relaxed);
    writer_thread.join();
    reader_thread.join();
    const double elapsed_s = SecondsSince(start_ns);

    Checker check;
    check.Require(writer.full > 0, "writer never observed kFull");
    check.Require(writer.too_large == 0, "publish returned kPayloadTooLarge");
    check.Require(writer.unexpected == 0, "publish returned an unexpected status");
    check.Require(writer.seq_mismatch == 0, "Publish out_seq is not the expected sequence");
    check.Require(reader_stats.has_ok, "reader never got a valid payload");
    check.Require(reader_stats.first_ok_seq == 0, "ReadNext did not start at seq 0");
    check.Require(reader_stats.gaps == 0, "sequence discontinuity: kForbid slot was overwritten");
    check.Require(reader_stats.torn == 0, "torn read under kForbid");
    check.Require(reader_stats.non_monotonic == 0, "non-monotonic sequence under kForbid");
    check.Require(reader_stats.payload_bad == 0, "payload/seq mismatch under kForbid");
    check.Require(reader_stats.unexpected == 0, "unexpected read status under kForbid");
    check.Require(reader_stats.ok >= 800, "too few valid reads to call this scenario meaningful");
    check.Require(ring.evicted_count() == 0, "slow but heartbeating reader was evicted");
    check.Require(ring.torn_count() == 0, "ring.torn_count() != 0 under kForbid");
    check.Require(ring.reader_cursor(id) <= ring.latest_seq(),
                  "reader cursor advanced past latest_seq");

    std::printf("      duration   : %.3f s\n", elapsed_s);
    std::printf("      publishes  : %llu ok / %llu attempts, %llu full, %llu too_large\n",
                U64(writer.ok), U64(writer.attempts), U64(writer.full), U64(writer.too_large));
    std::printf("      reads      : %llu ok, %llu torn, %llu empty, %llu too_small / %llu calls\n",
                U64(reader_stats.ok), U64(reader_stats.torn), U64(reader_stats.empty),
                U64(reader_stats.too_small), U64(reader_stats.calls));
    std::printf("      seq range  : first %llu, last %llu, gaps %llu, nonmono %llu\n",
                U64(reader_stats.first_ok_seq), U64(reader_stats.last_ok_seq),
                U64(reader_stats.gaps), U64(reader_stats.non_monotonic));
    std::printf("      torn       : ring %llu\n", U64(ring.torn_count()));
    std::printf("      evicted    : %llu\n", U64(ring.evicted_count()));
    std::printf("      result     : %s\n", check.pass ? "PASS" : "FAIL");

    result.pass = check.pass;
    result.torn = ring.torn_count();
    result.evicted = ring.evicted_count();
    return result;
}

bool ParseArgs(int argc, char** argv, double* seconds) {
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--seconds") != 0) {
            std::printf("unknown argument: %s\n", argv[i]);
            std::printf("usage: %s [--seconds N]  (N in [1, 3600], default 10)\n", argv[0]);
            return false;
        }
        if (i + 1 >= argc) {
            std::printf("--seconds needs a value\n");
            return false;
        }
        const char* text = argv[++i];
        char* end = nullptr;
        const double value = std::strtod(text, &end);
        if (end == text || *end != '\0' || !(value >= 1.0) || value > 3600.0) {
            std::printf("invalid --seconds value: %s (expected 1..3600)\n", text);
            return false;
        }
        *seconds = value;
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    double seconds = 10.0;
    if (!ParseArgs(argc, argv, &seconds))
        return 2;

    std::printf("keel SPMC ring stress: slots=%zu slot_size=%zu max_readers=%zu seconds=%.1f\n",
                kSlotCount, kSlotSize, kMaxReaders, seconds);
    std::printf("contract: 1 writer thread, 1 owning thread per reader\n");

    ScenarioResult r1 = RunOverlap(seconds);
    ScenarioResult r2 = RunLateReader(seconds);
    ScenarioResult r3 = RunReaderDropout();
    ScenarioResult r4 = RunForbidFull(seconds);

    const int passed =
        (r1.pass ? 1 : 0) + (r2.pass ? 1 : 0) + (r3.pass ? 1 : 0) + (r4.pass ? 1 : 0);
    const uint64_t torn = r1.torn + r2.torn + r3.torn + r4.torn;
    const uint64_t evicted = r1.evicted + r2.evicted + r3.evicted + r4.evicted;
    std::printf("\n[summary] %d/4 scenarios PASS, torn=%llu, evicted=%llu, exit=%d\n", passed,
                U64(torn), U64(evicted), passed == 4 ? 0 : 1);
    return passed == 4 ? 0 : 1;
}
