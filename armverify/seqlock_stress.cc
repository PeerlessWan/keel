// 47 · 读侧 LoadLoad 屏障的压力探针（配套 docs/26-arm-barrier-verify.md）。
//
// 目的：构造「多读者 + 写者高速覆盖 + 读者校验帧内自洽」的窗口，看是否存在
// **标记复验通过、但载荷自相矛盾**的帧——也就是 seqlock 的漏检（false negative）。
// 漏检是缺 dmb ishld 时唯一可能的错误方向：载荷读被推迟到第二次 marks 读之后，
// 复验读到旧值，而 memcpy 已经把新旧两帧混在一起。
//
// 用法：
//   ./seqlock_stress --seconds 60 [--slot-bytes 8192] [--slots 4]
//   ./seqlock_stress --selftest
//
// 判据：bad == 0。bad 是「ReadLatest/ReadNext 返回 kOk，但载荷里 8 字节字不全
// 等于该帧序号」的次数。torn 是写者在拷贝期间改过标记、被正确复验抓住的次数，
// 它衡量窗口被命中的频率（torn 越大，bad==0 的说服力越强）。
#define _GNU_SOURCE
#include "keel/dp/ring.h"

#include <sched.h>
#include <unistd.h>

#include <atomic>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

namespace {

using Clock = std::chrono::steady_clock;
using keel::dp::Overwrite;
using keel::dp::ReadStatus;
using keel::dp::Ring;

constexpr size_t kMaxSlotBytes = 1u << 20;
constexpr int kReaders = 4;

struct Stats {
    uint64_t ok = 0;
    uint64_t torn = 0;
    uint64_t empty = 0;
    uint64_t bad = 0;
    uint64_t bad_head_tail = 0;
    uint64_t max_lag = 0;  // latest_seq - seq（读到的那一帧有多旧）
};

void Pin(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0)
        std::printf("  [warn] sched_setaffinity(cpu=%d) failed\n", cpu);
}

// 一帧的全部字都等于 seq。任何「旧帧的字 + 新帧的字」的混合都会被抓到。
bool Validate(const uint64_t* words, size_t n, uint64_t seq, size_t* first_bad,
              uint64_t* got) {
    for (size_t i = 0; i < n; ++i) {
        if (words[i] != seq) {
            *first_bad = i;
            *got = words[i];
            return false;
        }
    }
    return true;
}

struct Args {
    int seconds = 60;
    size_t slot_bytes = 8192;
    size_t slots = 4;
};

void ReaderLoop(Ring* ring, int mode, int cpu, Clock::time_point deadline, Stats* st,
                std::atomic<uint64_t>* bad_events) {
    Pin(cpu);
    const auto attached = ring->AttachReader();
    if (!attached.has_value()) {
        std::printf("  [warn] reader attach failed (cpu=%d)\n", cpu);
        return;
    }
    const uint32_t id = *attached;
    const size_t words = ring->slot_size() / sizeof(uint64_t);
    std::vector<uint64_t> out(words, 0);

    uint64_t iters = 0;
    while (Clock::now() < deadline) {
        // 每 4096 次续一次租约：默认 lease 100 ms，否则写者的 EvictDeadReaders 会
        // 把这个读者踢掉（踢掉不影响正确性，但会让读者统计口径变味）。
        if ((iters & 0xFFFu) == 0) {
            ring->Touch(id);
        }
        ++iters;

        uint64_t seq = 0;
        const ReadStatus s = (mode == 0) ? ring->ReadLatest(id, out.data(), ring->slot_size(), &seq)
                                         : ring->ReadNext(id, out.data(), ring->slot_size(), &seq);
        switch (s) {
            case ReadStatus::kOk: {
                ++st->ok;
                size_t first_bad = 0;
                uint64_t got = 0;
                if (!Validate(out.data(), words, seq, &first_bad, &got)) {
                    ++st->bad;
                    if (out.front() != out.back())
                        ++st->bad_head_tail;
                    if (bad_events->fetch_add(1, std::memory_order_relaxed) < 8) {
                        std::printf(
                            "  [BAD] reader=%u seq=%llu word[%zu]=%llu head=%llu tail=%llu\n",
                            id, static_cast<unsigned long long>(seq),
                            static_cast<unsigned long long>(first_bad),
                            static_cast<unsigned long long>(got),
                            static_cast<unsigned long long>(out.front()),
                            static_cast<unsigned long long>(out.back()));
                    }
                }
                const uint64_t latest = ring->latest_seq();
                if (latest > seq && latest - seq > st->max_lag)
                    st->max_lag = latest - seq;
                break;
            }
            case ReadStatus::kTorn:
                ++st->torn;
                break;
            case ReadStatus::kEmpty:
                ++st->empty;
                // ReadNext 的空转本来就会立刻再试；ReadLatest 会一直空转等新帧。
                break;
            default:
                break;
        }
    }
    ring->DetachReader(id);
}

bool SelfTest() {
    const size_t n = 64;
    std::vector<uint64_t> frame(n, 7);
    size_t first_bad = 0;
    uint64_t got = 0;
    const bool good = Validate(frame.data(), n, 7, &first_bad, &got);
    frame[13] = 8;  // 模拟半新半旧的载荷
    const bool bad = Validate(frame.data(), n, 7, &first_bad, &got);
    std::printf("selftest: good_frame=%s corrupt_frame=%s first_bad=%zu got=%llu -> %s\n",
                good ? "accepted" : "rejected", bad ? "accepted" : "rejected", first_bad,
                static_cast<unsigned long long>(got),
                (good && !bad && first_bad == 13 && got == 8) ? "PASS" : "FAIL");
    return good && !bad && first_bad == 13 && got == 8;
}

}  // namespace

int main(int argc, char** argv) {
    Args args;
    bool selftest = false;
    for (int i = 1; i < argc; ++i) {
        const char* a = argv[i];
        auto next = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::printf("missing value for %s\n", a);
                std::exit(2);
            }
            return argv[++i];
        };
        if (std::strcmp(a, "--selftest") == 0)
            selftest = true;
        else if (std::strcmp(a, "--seconds") == 0)
            args.seconds = std::atoi(next());
        else if (std::strcmp(a, "--slot-bytes") == 0)
            args.slot_bytes = static_cast<size_t>(std::atoll(next()));
        else if (std::strcmp(a, "--slots") == 0)
            args.slots = static_cast<size_t>(std::atoll(next()));
        else {
            std::printf("usage: %s [--seconds N] [--slot-bytes N] [--slots N] [--selftest]\n",
                        argv[0]);
            return 2;
        }
    }
    if (selftest)
        return SelfTest() ? 0 : 1;

    if (args.slot_bytes == 0 || args.slot_bytes > kMaxSlotBytes ||
        (args.slot_bytes % sizeof(uint64_t)) != 0 || args.slots < 2 ||
        (args.slots & (args.slots - 1)) != 0) {
        std::printf("bad geometry\n");
        return 2;
    }

    Ring ring(args.slots, args.slot_bytes, kReaders + 1);
    const int ncpu = static_cast<int>(sysconf(_SC_NPROCESSORS_ONLN));
    const size_t words = args.slot_bytes / sizeof(uint64_t);

    std::printf("== seqlock read-barrier stress ==\n");
    std::printf("cpus=%d slots=%zu slot_bytes=%zu readers=%d seconds=%d\n", ncpu, args.slots,
                args.slot_bytes, kReaders, args.seconds);

    Stats stats[kReaders];
    std::atomic<uint64_t> bad_events{0};
    const auto deadline = Clock::now() + std::chrono::seconds(args.seconds);

    Pin(0);  // 写者独占一个核
    std::vector<std::thread> threads;
    for (int i = 0; i < kReaders; ++i) {
        const int mode = (i < 2) ? 0 : 1;  // 0=ReadLatest, 1=ReadNext
        const int cpu = (ncpu > 1) ? (1 + i) % ncpu : 0;
        threads.emplace_back([&, i, mode, cpu] { ReaderLoop(&ring, mode, cpu, deadline, &stats[i], &bad_events); });
    }

    // 写者：高速覆盖（kAllow），每帧所有字都写成 seq，读者据此校验。
    std::vector<uint64_t> frame(words, 0);
    uint64_t published = 0;
    const auto t0 = Clock::now();
    while (Clock::now() < deadline) {
        std::fill(frame.begin(), frame.end(), published);
        if (ring.Publish(frame.data(), args.slot_bytes, Overwrite::kAllow) !=
            keel::dp::PublishStatus::kOk) {
            std::printf("  [warn] publish failed at seq=%llu\n",
                        static_cast<unsigned long long>(published));
            break;
        }
        ++published;
    }
    for (auto& t : threads)
        t.join();
    const double secs =
        std::chrono::duration<double>(Clock::now() - t0).count();

    uint64_t ok = 0, torn = 0, empty = 0, bad = 0, head_tail_bad = 0, max_lag = 0;
    for (int i = 0; i < kReaders; ++i) {
        std::printf("reader%d %-10s ok=%llu torn=%llu empty=%llu bad=%llu max_lag=%llu\n", i,
                    i < 2 ? "latest" : "next", static_cast<unsigned long long>(stats[i].ok),
                    static_cast<unsigned long long>(stats[i].torn),
                    static_cast<unsigned long long>(stats[i].empty),
                    static_cast<unsigned long long>(stats[i].bad),
                    static_cast<unsigned long long>(stats[i].max_lag));
        ok += stats[i].ok;
        torn += stats[i].torn;
        empty += stats[i].empty;
        bad += stats[i].bad;
        head_tail_bad += stats[i].bad_head_tail;
        if (stats[i].max_lag > max_lag)
            max_lag = stats[i].max_lag;
    }
    std::printf("writer    published=%llu (%.0f k/s) latest_seq=%llu\n",
                static_cast<unsigned long long>(published),
                static_cast<double>(published) / secs / 1000.0,
                static_cast<unsigned long long>(ring.latest_seq()));
    std::printf("ring      torn=%llu (shared counter)\n",
                static_cast<unsigned long long>(ring.torn_count()));
    std::printf("totals    ok=%llu torn=%llu empty=%llu bad=%llu bad_head_tail=%llu max_lag=%llu "
                "elapsed=%.1fs\n",
                static_cast<unsigned long long>(ok), static_cast<unsigned long long>(torn),
                static_cast<unsigned long long>(empty), static_cast<unsigned long long>(bad),
                static_cast<unsigned long long>(head_tail_bad),
                static_cast<unsigned long long>(max_lag), secs);
    std::printf("verdict   %s\n", bad == 0 ? "PASS (no inconsistent frame accepted)"
                                           : "FAIL (inconsistent frame accepted)");
    return bad == 0 ? 0 : 3;
}
