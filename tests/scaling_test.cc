// 订阅者扩展比实测：1 / 2 / 4 / 8 / 16 读者下的延迟与扩展比。
//
// 这是"零 RMW"这条核心主张的直接检验：
//   - 若共享引用计数是瓶颈，读者数增加会引入 RMW 竞争，p99 应显著恶化
//   - 若水位方案成立，读者数增加只增加只读的缓存行，p99 应基本持平
//
// 判据（docs/19 §6.3.1）：16 订阅者相对 1 订阅者的 p99 倍率应 ≤ 1.2。
//
// 说明：本测试用**同进程多线程**，不是多进程。跨进程扩展比需要 N 个子进程，
// 留待后续；线程间的缓存行竞争已经能暴露 RMW 问题。

#include "keel/dp/ring.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>

namespace {

constexpr size_t kSlots = 16;
constexpr size_t kSlotSize = 64;
constexpr uint64_t kRateHz = 10000;
constexpr uint64_t kSamples = kRateHz / 2;  // 每次 0.5 s
constexpr int kRuns = 5;                    // docs/11 §6：5 次取中位

using Clock = std::chrono::steady_clock;

/// 把当前线程绑到指定核。失败不致命——只是回到未绑核的噪声状态。
/// 不绑核时 p99 由调度器抢占主导（~5 µs），会把扩展比彻底淹没。
bool PinToCore(unsigned core) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set) == 0;
}

struct CoreIdle {
    unsigned id = 0;
    double idle = 0;
};

bool ReadCpuCounters(std::vector<CoreIdle>* ids, std::vector<uint64_t>* idle,
                     std::vector<uint64_t>* total) {
    std::FILE* file = std::fopen("/proc/stat", "r");
    if (file == nullptr) {
        return false;
    }
    ids->clear();
    idle->clear();
    total->clear();
    char line[384];
    while (std::fgets(line, sizeof(line), file) != nullptr) {
        unsigned id = 0;
        unsigned long long user = 0, nice = 0, system = 0, idle_j = 0, iowait = 0, irq = 0,
                           softirq = 0, steal = 0;
        if (std::sscanf(line, "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu", &id, &user, &nice,
                        &system, &idle_j, &iowait, &irq, &softirq, &steal) != 9) {
            continue;
        }
        CoreIdle row;
        row.id = id;
        ids->push_back(row);
        idle->push_back(static_cast<uint64_t>(idle_j + iowait));
        total->push_back(static_cast<uint64_t>(user + nice + system + idle_j + iowait + irq +
                                               softirq + steal));
    }
    std::fclose(file);
    return !ids->empty();
}

/// 写者不要固定在核 0：那颗核收中断。按一小段空闲时间挑核，空闲多的在前。
/// 读不到 /proc/stat 时退回「写者 0、读者从 2 起」。
double Load1() {
    std::FILE* file = std::fopen("/proc/loadavg", "r");
    if (file == nullptr) {
        return -1;
    }
    double load = -1;
    if (std::fscanf(file, "%lf", &load) != 1) {
        load = -1;
    }
    std::fclose(file);
    return load;
}

std::vector<unsigned> PickCores(size_t need, double* min_idle) {
    std::vector<unsigned> fallback;
    if (min_idle != nullptr) {
        *min_idle = -1;
    }
    fallback.reserve(need);
    const unsigned hw = std::thread::hardware_concurrency();
    const unsigned limit = hw == 0 ? 1u : hw;
    for (size_t i = 0; i < need; ++i) {
        if (i == 0) {
            fallback.push_back(0);
        } else if (limit > static_cast<unsigned>(i + 1)) {
            fallback.push_back(static_cast<unsigned>(i + 1));
        } else {
            fallback.push_back(static_cast<unsigned>(i % limit));
        }
    }
    std::vector<CoreIdle> first_ids;
    std::vector<uint64_t> idle0, total0, idle1, total1;
    std::vector<CoreIdle> second_ids;
    if (!ReadCpuCounters(&first_ids, &idle0, &total0)) {
        return fallback;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (!ReadCpuCounters(&second_ids, &idle1, &total1) || second_ids.size() != first_ids.size()) {
        return fallback;
    }
    std::vector<CoreIdle> ranked;
    ranked.reserve(first_ids.size());
    for (size_t i = 0; i < first_ids.size(); ++i) {
        if (first_ids[i].id != second_ids[i].id || total1[i] <= total0[i]) {
            continue;
        }
        CoreIdle row;
        row.id = first_ids[i].id;
        row.idle = static_cast<double>(idle1[i] - idle0[i]) /
                   static_cast<double>(total1[i] - total0[i]);
        ranked.push_back(row);
    }
    if (ranked.size() < need) {
        return fallback;
    }
    std::sort(ranked.begin(), ranked.end(), [](const CoreIdle& a, const CoreIdle& b) {
        if (a.idle != b.idle) {
            return a.idle > b.idle;
        }
        return a.id > b.id;
    });
    std::vector<unsigned> cores;
    cores.reserve(need);
    double lowest = ranked[0].idle;
    for (size_t i = 0; i < need; ++i) {
        cores.push_back(ranked[i].id);
        lowest = std::min(lowest, ranked[i].idle);
    }
    if (min_idle != nullptr) {
        *min_idle = lowest;
    }
    return cores;
}

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

struct Result {
    size_t readers = 0;
    uint64_t samples = 0;
    double p50_us = 0;
    double p99_us = 0;
    double p999_us = 0;
};

Result RunOnce(size_t reader_count) {
    keel::dp::Ring ring(kSlots, kSlotSize, 16);
    std::vector<uint64_t> publish_ns(kSamples, 0);
    double min_idle = -1;
    const std::vector<unsigned> cores = PickCores(reader_count + 1, &min_idle);
    std::printf("pin readers=%zu load1=%.2f min_idle=%.3f cores", reader_count, Load1(), min_idle);
    for (unsigned core : cores) {
        std::printf(" %u", core);
    }
    std::printf("\n");

    std::atomic<bool> stop{false};
    std::vector<std::vector<uint64_t>> lat(reader_count);
    std::vector<std::thread> threads;
    threads.reserve(reader_count);

    for (size_t i = 0; i < reader_count; ++i) {
        threads.emplace_back([&, i] {
            // 一人一核。不要用取模——回卷会让读者落到写者的核上，
            // 16 读者时 p99 会从 3 µs 直接爆到 1.2 ms（实测）。
            PinToCore(cores[i + 1]);
            auto id = ring.AttachReader();
            if (!id)
                return;
            std::vector<uint8_t> buf(kSlotSize);
            lat[i].reserve(kSamples / 4);
            uint64_t last_touch = 0;
            uint32_t spins = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                uint64_t seq = 0;
                if (ring.ReadLatest(*id, buf.data(), buf.size(), &seq) ==
                    keel::dp::ReadStatus::kOk) {
                    const uint64_t t0 = publish_ns[seq];
                    const uint64_t now = NowNs();
                    if (t0 != 0 && now > t0)
                        lat[i].push_back(now - t0);
                }
                // 租约心跳大约 1 ms 一次。每次空轮询都读时钟会把自旋读者拖出缓存。
                if ((++spins & 1023u) == 0) {
                    const uint64_t now = NowNs();
                    if (now - last_touch >= 1000000ull) {
                        ring.Touch(*id);
                        last_touch = now;
                    }
                }
            }
        });
    }

    // 等所有读者挂上
    while (ring.attached_readers() < reader_count)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

    std::vector<uint8_t> msg(kSlotSize, 0x5A);
    PinToCore(cores[0]);
    const uint64_t period_ns = 1000000000ull / kRateHz;
    uint64_t next = NowNs();

    for (size_t s = 0; s < kSamples; ++s) {
        next += period_ns;
        publish_ns[s] = NowNs();
        while (ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kAllow) !=
               keel::dp::PublishStatus::kOk) {
            std::this_thread::yield();
        }
        // 自旋到下一个节拍，而不是 sleep_for：sleep 会让发布者被调度器挂起，
        // 在读者数很少时把读者也一起拖慢，导致基线不可比。
        while (NowNs() < next) {
        }
    }

    // 给读者一点时间把最后几帧读完
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    stop.store(true);
    for (auto& t : threads)
        t.join();

    // 取"最慢订阅者"的 p99 —— 扩展比要看最差的那个
    std::vector<uint64_t> worst;
    uint64_t total = 0;
    for (auto& v : lat) {
        total += v.size();
        if (v.empty())
            continue;
        std::sort(v.begin(), v.end());
        worst.push_back(v[static_cast<size_t>(0.99 * (v.size() - 1))]);
    }
    if (worst.empty())
        return {reader_count, 0, 0, 0, 0};
    std::sort(worst.begin(), worst.end());
    const uint64_t p99 = worst.back();

    // p50 / p999 用最慢订阅者的分布近似
    std::vector<uint64_t> all;
    for (auto& v : lat)
        all.insert(all.end(), v.begin(), v.end());
    if (all.empty())
        return {reader_count, total, 0, 0, 0};
    std::sort(all.begin(), all.end());
    auto pct = [&](double p) {
        return static_cast<double>(all[static_cast<size_t>(p * (all.size() - 1))]) / 1000.0;
    };

    Result r;
    r.readers = reader_count;
    r.samples = total;
    r.p50_us = pct(0.50);
    r.p99_us = static_cast<double>(p99) / 1000.0;
    r.p999_us = pct(0.999);
    return r;
}

}  // namespace

int main() {
    const size_t counts[] = {1, 2, 4, 8, 16};
    std::vector<Result> results;

    std::printf("keel scaling test: 10 kHz publish, 64 B, latest semantics, spin readers\n");
    std::printf("each run: %llu samples, worst-subscriber p99\n\n",
                static_cast<unsigned long long>(kSamples));

    for (size_t n : counts) {
        // 订阅者 + 发布者各占一个线程；核不够时 16 读者会把 VM 跑成超订，
        // p99 直接被调度抢占主导（实测 0.6 µs → 54 µs），不是算法问题。
        // 这种情况跳过并明说，不要用一个假的 FAIL 去指认实现。
        const unsigned hw = std::thread::hardware_concurrency();
        if (hw > 0 && n + 2 > hw) {
            std::printf("readers=%-3zu [skip] 需要 %zu 个核，本机只有 %u 个\n", n, n + 2, hw);
            continue;
        }
        std::vector<double> p50s, p99s, p999s;
        uint64_t samples = 0;
        for (int run = 0; run < kRuns; ++run) {
            const Result r = RunOnce(n);
            samples += r.samples;
            p50s.push_back(r.p50_us);
            p99s.push_back(r.p99_us);
            p999s.push_back(r.p999_us);
        }
        auto median = [](std::vector<double>& v) {
            std::sort(v.begin(), v.end());
            return v[v.size() / 2];
        };
        Result r;
        r.readers = n;
        r.samples = samples / static_cast<uint64_t>(kRuns);
        r.p50_us = median(p50s);
        r.p99_us = median(p99s);
        r.p999_us = median(p999s);
        results.push_back(r);
        std::printf("readers=%-3zu samples=%-8llu p50=%7.2f us  p99=%8.2f us  p99.9=%8.2f us\n",
                    r.readers, static_cast<unsigned long long>(r.samples), r.p50_us, r.p99_us,
                    r.p999_us);
    }

    bool saw_sixteen = false;
    for (const auto& r : results) {
        if (r.readers == 16) {
            saw_sixteen = true;
        }
    }
    if (!saw_sixteen) {
        std::printf("SKIP 16 subscribers: 本机核数不够跑这一档，不把跳过记成通过\n");
        return 77;
    }
    const double base = results.front().p99_us;
    std::printf("\n%-10s %-14s %-10s\n", "readers", "p99 (us)", "ratio vs 1");
    bool pass = true;
    for (const auto& r : results) {
        const double ratio = base > 0 ? r.p99_us / base : 0.0;
        std::printf("%-10zu %-14.2f %.2fx\n", r.readers, r.p99_us, ratio);
        if (r.readers == 16 && ratio > 1.2)
            pass = false;
    }

    std::printf("\ncriteria (docs/19 6.3.1): 16 subscribers p99 ratio <= 1.2x\n");
    std::printf("result: %s\n", pass ? "PASS" : "FAIL");
    return pass ? 0 : 1;
}
