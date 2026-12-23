// 同机对打缺的五条测法（Keel 一侧）。
//
// 不新增指标，不判 catalog 的 PASS/FAIL，不写 measured.json。
// 16 订阅者的延迟需要读者数 + 2 个核；核不够就把它跳过，进程退出 77。
// 段字节不依赖核数，1/4/16 都打印。
//
// 默认过载窗口是 1 秒。`--full` 才跑目录里的 60 秒。

#include "keel/channel.h"
#include "keel/dp/ring.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <thread>
#include <vector>

#include <sched.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace {

using keel::ChannelOptions;
using keel::Delivery;
using keel::Publisher;
using keel::Subscriber;
using keel::dp::LoanStatus;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;

int g_failures = 0;
int g_seq = 0;

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

uint64_t ThreadCpuNs() {
    timespec ts{};
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void Fail(const char* what) {
    std::printf("FAIL %s\n", what);
    ++g_failures;
}

ChannelOptions MakeOptions(const std::string& name, size_t payload, size_t depth, size_t readers,
                           Delivery delivery) {
    ChannelOptions o;
    o.name = name;
    o.payload_bytes = payload;
    o.depth = depth;
    o.max_subscribers = readers;
    o.delivery = delivery;
    return o;
}

std::string FreshName(const char* tag) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "cmp%d%s%d", static_cast<int>(::getpid()), tag, g_seq++);
    return buf;
}

struct Shared {
    std::atomic<uint32_t> ready;
    std::atomic<uint32_t> go;
    std::atomic<uint32_t> stop;
    uint64_t p50_ns;
    uint64_t p99_ns;
    uint64_t samples;
    uint64_t observed;
    uint64_t cpu_ns;
    uint64_t wall_ns;
    uint64_t slept_ns;
    uint32_t measure_copy;
    uint64_t full_p50_ns;
    uint64_t full_p99_ns;
    uint64_t copy_p50_ns;
    uint64_t copy_p99_ns;
    uint32_t pin_pair;
    uint32_t writer_cpu;
    uint32_t reader_cpu;
};

Shared* MapShared() {
    void* p = ::mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1,
                     0);
    if (p == MAP_FAILED) {
        return nullptr;
    }
    auto* s = new (p) Shared();
    s->ready.store(0, std::memory_order_relaxed);
    s->go.store(0, std::memory_order_relaxed);
    s->stop.store(0, std::memory_order_relaxed);
    return s;
}

void UnmapShared(Shared* s) {
    if (s != nullptr) {
        ::munmap(s, sizeof(Shared));
    }
}

uint64_t Percentile(std::vector<uint64_t>& v, double q) {
    if (v.empty()) {
        return 0;
    }
    std::sort(v.begin(), v.end());
    const size_t i = static_cast<size_t>(q * static_cast<double>(v.size() - 1));
    return v[i];
}

void PaceUntil(uint64_t due) {
    for (;;) {
        const uint64_t now = NowNs();
        if (now >= due) {
            return;
        }
        const uint64_t left = due - now;
        if (left > 200000ull) {
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
}

struct Row {
    uint64_t samples = 0;
    uint64_t p50_ns = 0;
    uint64_t p99_ns = 0;
    double cpu_pct = 0;
    double sleep_fraction = 0;
    uint64_t published = 0;
    uint64_t observed = 0;
    uint64_t fulls = 0;
    uint64_t copy_p50_ns = 0;
    uint64_t copy_p99_ns = 0;
};

void PrintRow(const char* kind, const char* extra, const Row& row) {
    std::printf(
        "%s %s samples=%llu p50_us=%.3f p99_us=%.3f cpu_pct=%.2f sleep_fraction=%.3f "
        "published=%llu observed=%llu fulls=%llu\n",
        kind, extra, static_cast<unsigned long long>(row.samples),
        static_cast<double>(row.p50_ns) / 1000.0, static_cast<double>(row.p99_ns) / 1000.0,
        row.cpu_pct, row.sleep_fraction, static_cast<unsigned long long>(row.published),
        static_cast<unsigned long long>(row.observed), static_cast<unsigned long long>(row.fulls));
}

bool PublishStamped(Publisher& pub, std::vector<std::byte>& scratch, bool loan, bool fill_first) {
    if (loan && fill_first) {
        auto slot = pub.LoanSlot(scratch.size());
        if (!slot.has_value() || slot->data == nullptr) {
            return false;
        }
        std::memcpy(slot->data, scratch.data(), scratch.size());
        // memcpy 返回时 64 KB 的写还可能在写缓冲里。先排空再打点，
        // 否则可见时间里含着这次排空，和读者真正等到的首字节不是同一刻。
        std::atomic_thread_fence(std::memory_order_release);
        const uint64_t stamp = NowNs();
        std::memcpy(slot->data, &stamp, sizeof(stamp));
        return pub.Commit(*slot);
    }
    const uint64_t stamp = NowNs();
    if (loan) {
        auto slot = pub.LoanSlot(scratch.size());
        if (!slot.has_value() || slot->data == nullptr) {
            return false;
        }
        std::memcpy(slot->data, scratch.data(), scratch.size());
        std::memcpy(slot->data, &stamp, sizeof(stamp));
        return pub.Commit(*slot);
    }
    std::memcpy(scratch.data(), &stamp, sizeof(stamp));
    return pub.Publish(scratch.data(), scratch.size());
}

void PinCurrent(uint32_t core) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    ::sched_setaffinity(0, sizeof(set), &set);
    // 测量线程尽量离开普通时间片。没权限就保持原策略，不把这一次当失败。
    sched_param param{};
    param.sched_priority = 10;
    ::sched_setscheduler(0, SCHED_FIFO, &param);
}

// 只在测量窗口里钉核。函数返回前把亲和性和调度策略放回去，
// 否则后面的满速和速率探针会继承这一颗核，读者和写者挤在一起。
struct AffinityRestore {
    cpu_set_t previous{};
    sched_param old_param{};
    int old_policy = SCHED_OTHER;
    bool restore = false;
    bool restore_sched = false;

    void Pin(uint32_t core) {
        if (::sched_getaffinity(0, sizeof(previous), &previous) == 0) {
            restore = true;
        }
        old_policy = ::sched_getscheduler(0);
        if (::sched_getparam(0, &old_param) == 0 && old_policy >= 0) {
            restore_sched = true;
        }
        PinCurrent(core);
    }

    ~AffinityRestore() {
        if (restore_sched) {
            ::sched_setscheduler(0, old_policy, &old_param);
        }
        if (restore) {
            ::sched_setaffinity(0, sizeof(previous), &previous);
        }
    }
};

// cpu 的超线程兄弟。钉一对时避开同一颗物理核，否则两个测量线程互相抢执行单元。
bool SharesCore(unsigned a, unsigned b) {
    char path[160];
    std::snprintf(path, sizeof(path),
                  "/sys/devices/system/cpu/cpu%u/topology/thread_siblings_list", a);
    std::FILE* file = std::fopen(path, "r");
    if (file == nullptr) {
        return false;
    }
    char buf[256];
    const bool got = std::fgets(buf, sizeof(buf), file) != nullptr;
    std::fclose(file);
    if (!got) {
        return false;
    }
    const char* p = buf;
    while (*p != '\0') {
        char* end = nullptr;
        const unsigned long first = std::strtoul(p, &end, 10);
        if (end == p) {
            break;
        }
        unsigned long last = first;
        p = end;
        if (*p == '-') {
            last = std::strtoul(p + 1, &end, 10);
            p = end;
        }
        if (b >= first && b <= last) {
            return true;
        }
        if (*p == ',') {
            ++p;
        }
    }
    return false;
}

// 20 ms 里空闲从高到低的核。前 n 颗都高于 80% 才钉，避免把一对线程钉到忙核上。
bool QuietCores(size_t n, std::vector<uint32_t>* cores, std::vector<double>* idle) {
    auto read = [](std::vector<unsigned>* ids, std::vector<uint64_t>* idle,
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
            unsigned long long user = 0, nicev = 0, system = 0, idle_j = 0, iowait = 0, irq = 0,
                               softirq = 0, steal = 0;
            if (std::sscanf(line, "cpu%u %llu %llu %llu %llu %llu %llu %llu %llu", &id, &user, &nicev,
                            &system, &idle_j, &iowait, &irq, &softirq, &steal) != 9) {
                continue;
            }
            ids->push_back(id);
            idle->push_back(static_cast<uint64_t>(idle_j + iowait));
            total->push_back(static_cast<uint64_t>(user + nicev + system + idle_j + iowait + irq +
                                                   softirq + steal));
        }
        std::fclose(file);
        return ids->size() >= 2;
    };
    std::vector<unsigned> ids0, ids1;
    std::vector<uint64_t> idle0, total0, idle1, total1;
    if (!read(&ids0, &idle0, &total0)) {
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (!read(&ids1, &idle1, &total1) || ids1.size() != ids0.size()) {
        return false;
    }
    struct Rank {
        unsigned id;
        double idle;
    };
    std::vector<Rank> ranked;
    for (size_t i = 0; i < ids0.size(); ++i) {
        if (ids0[i] != ids1[i] || total1[i] <= total0[i]) {
            continue;
        }
        ranked.push_back(
            Rank{ids0[i], static_cast<double>(idle1[i] - idle0[i]) /
                              static_cast<double>(total1[i] - total0[i])});
    }
    if (ranked.size() < 2) {
        return false;
    }
    std::sort(ranked.begin(), ranked.end(), [](const Rank& a, const Rank& b) {
        if (a.idle != b.idle) {
            return a.idle > b.idle;
        }
        return a.id > b.id;
    });
    if (ranked.size() < n) {
        return false;
    }
    cores->clear();
    idle->clear();
    auto take = [&](bool physical_only) {
        for (const Rank& r : ranked) {
            if (cores->size() == n || r.idle <= 0.80) {
                break;
            }
            bool clash = false;
            if (physical_only) {
                for (uint32_t chosen : *cores) {
                    if (SharesCore(chosen, r.id)) {
                        clash = true;
                        break;
                    }
                }
            }
            if (clash) {
                continue;
            }
            bool already = false;
            for (uint32_t chosen : *cores) {
                if (chosen == r.id) {
                    already = true;
                    break;
                }
            }
            if (already) {
                continue;
            }
            cores->push_back(r.id);
            idle->push_back(r.idle);
        }
    };
    take(true);
    if (cores->size() < n) {
        take(false);
    }
    return cores->size() == n;
}

bool QuietPair(uint32_t* writer, uint32_t* reader, double* idle_w, double* idle_r) {
    std::vector<uint32_t> cores;
    std::vector<double> idle;
    const bool quiet = QuietCores(2, &cores, &idle);
    if (cores.size() >= 2) {
        *writer = cores[0];
        *reader = cores[1];
        *idle_w = idle[0];
        *idle_r = idle[1];
    }
    return quiet;
}

void ReaderProcess(Shared* shared, const ChannelOptions& opt, bool borrow) {
    if (shared->pin_pair != 0) {
        PinCurrent(shared->reader_cpu);
    }
    auto sub = Subscriber::Open(opt);
    if (!sub.has_value()) {
        shared->samples = 0;
        shared->ready.store(1, std::memory_order_release);
        _exit(2);
    }
    shared->ready.store(1, std::memory_order_release);
    std::vector<std::byte> buf(opt.payload_bytes);
    std::vector<uint64_t> samples;
    std::vector<uint64_t> full_samples;
    std::vector<uint64_t> copy_samples;
    samples.reserve(4096);
    while (shared->go.load(std::memory_order_acquire) == 0) {
    }
    const uint64_t cpu0 = ThreadCpuNs();
    const uint64_t wall0 = NowNs();
    uint64_t last_seq = 0;
    uint64_t observed = 0;
    while (shared->stop.load(std::memory_order_acquire) == 0) {
        if (borrow) {
            const void* data = nullptr;
            size_t len = 0;
            uint64_t seq = 0;
            const ReadStatus st = sub->Borrow(&data, &len, &seq);
            if (st != ReadStatus::kOk || data == nullptr || len < sizeof(uint64_t)) {
                if (st == ReadStatus::kOk) {
                    sub->Release();
                }
                continue;
            }
            uint64_t stamp = 0;
            std::memcpy(&stamp, data, sizeof(stamp));
            const uint64_t t1 = NowNs();
            uint64_t t_full = t1;
            // 目的缓冲在进循环前已经按页触碰过。这里再分配 1 MB 会把 mmap
            // 和缺页算进 L_full，跨进程 p99 会被这一次分配抬过拷贝本身。
            if (shared->measure_copy != 0 && len > 0 && len <= buf.size()) {
                const uint64_t copy_begin = NowNs();
                std::memcpy(buf.data(), data, len);
                t_full = NowNs();
                if (seq != last_seq && t_full >= copy_begin) {
                    copy_samples.push_back(t_full - copy_begin);
                }
                if (seq != last_seq && t_full >= stamp) {
                    full_samples.push_back(t_full - stamp);
                }
            }
            sub->Release();
            if (seq != last_seq && t1 >= stamp) {
                samples.push_back(t1 - stamp);
                last_seq = seq;
                ++observed;
            }
        } else {
            uint64_t seq = 0;
            const ReadStatus st =
                sub->ReadLatest(buf.data(), buf.size(), &seq);
            if (st != ReadStatus::kOk || seq == last_seq) {
                continue;
            }
            uint64_t stamp = 0;
            std::memcpy(&stamp, buf.data(), sizeof(stamp));
            const uint64_t t1 = NowNs();
            if (t1 >= stamp) {
                samples.push_back(t1 - stamp);
                last_seq = seq;
                ++observed;
            }
        }
    }
    const uint64_t cpu1 = ThreadCpuNs();
    const uint64_t wall1 = NowNs();
    // 借出路径的前几十条还在填 TLB。分位从第 64 条之后算。
    if (borrow && samples.size() > 64) {
        samples.erase(samples.begin(), samples.begin() + 64);
        if (full_samples.size() > 64) {
            full_samples.erase(full_samples.begin(), full_samples.begin() + 64);
        }
        if (copy_samples.size() > 64) {
            copy_samples.erase(copy_samples.begin(), copy_samples.begin() + 64);
        }
    }
    shared->p50_ns = Percentile(samples, 0.50);
    shared->p99_ns = Percentile(samples, 0.99);
    shared->full_p50_ns = Percentile(full_samples, 0.50);
    shared->full_p99_ns = Percentile(full_samples, 0.99);
    shared->copy_p50_ns = Percentile(copy_samples, 0.50);
    shared->copy_p99_ns = Percentile(copy_samples, 0.99);
    shared->samples = samples.size();
    shared->observed = observed;
    shared->cpu_ns = cpu1 - cpu0;
    shared->wall_ns = wall1 > wall0 ? wall1 - wall0 : 1;
    shared->slept_ns = 0;
    _exit(0);
}

Row RunCross(size_t payload, uint64_t rate_hz, double seconds, uint64_t max_msgs, bool loan,
             Row* copy_out = nullptr) {
    Row row;
    Shared* shared = MapShared();
    if (shared == nullptr) {
        Fail("mmap");
        return row;
    }
    const Delivery delivery = loan ? Delivery::kQueue : Delivery::kLatest;
    const std::string name = FreshName(loan ? "L" : "P");
    ChannelOptions opt = MakeOptions(name, payload, 16, 1, delivery);
    auto pub = Publisher::Create(opt);
    if (!pub.has_value()) {
        Fail("publisher");
        UnmapShared(shared);
        return row;
    }
    shared->measure_copy = (copy_out != nullptr) ? 1u : 0u;
    shared->pin_pair = 0;
    if (loan) {
        uint32_t writer_cpu = 0;
        uint32_t reader_cpu = 0;
        double idle_w = -1;
        double idle_r = -1;
        const bool quiet = QuietPair(&writer_cpu, &reader_cpu, &idle_w, &idle_r);
        std::printf("pin_loan bytes=%zu applied=%d writer=%u reader=%u idle_w=%.3f idle_r=%.3f\n",
                    payload, quiet ? 1 : 0, writer_cpu, reader_cpu, idle_w, idle_r);
        if (quiet) {
            shared->pin_pair = 1;
            shared->writer_cpu = writer_cpu;
            shared->reader_cpu = reader_cpu;
        }
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        Fail("fork");
        UnmapShared(shared);
        return row;
    }
    if (pid == 0) {
        ReaderProcess(shared, opt, loan);
    }

    std::vector<std::byte> scratch(payload, std::byte{0x5A});
    const uint64_t wait_ready = NowNs() + 5000000000ull;
    while (shared->ready.load(std::memory_order_acquire) == 0 && NowNs() < wait_ready) {
    }
    if (shared->ready.load(std::memory_order_acquire) == 0) {
        shared->stop.store(1, std::memory_order_release);
        ::waitpid(pid, nullptr, 0);
        Fail("reader ready");
        UnmapShared(shared);
        return row;
    }
    AffinityRestore affinity;
    if (shared->pin_pair != 0) {
        affinity.Pin(shared->writer_cpu);
        std::printf("pin_sched policy=%d\n", ::sched_getscheduler(0));
    }
    shared->go.store(1, std::memory_order_release);
    const uint64_t start = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    // 借出可见时间连续发。按 1 秒摊开会把写者睡进 C-state，醒来的那几微秒
    // 会变成 p99，和槽位本身的可见时间混在一起。
    // 1 MB 还要在借用期间把整槽拷出去。连续发会把队列堆满，可见时间就变成
    // 排队时间。那一列仍按窗口摊开。64 KB 只看首字节，连续发。
    const bool tight = loan && rate_hz == 0 && copy_out == nullptr;
    const uint64_t spread = !tight && max_msgs > 1 ? (deadline - start) / max_msgs : 0;
    uint64_t sent = 0;
    while (NowNs() < deadline && sent < max_msgs) {
        if (rate_hz > 0) {
            PaceUntil(start + (sent * 1000000000ull) / rate_hz);
        } else if (spread > 0) {
            PaceUntil(start + sent * spread);
        }
        if (PublishStamped(*pub, scratch, loan, loan)) {
            ++sent;
        }
    }
    if (!tight) {
        while (NowNs() < deadline) {
        }
    }
    shared->stop.store(1, std::memory_order_release);
    int status = 0;
    ::waitpid(pid, &status, 0);
    row.published = sent;
    row.observed = shared->observed;
    row.samples = shared->samples;
    row.p50_ns = shared->p50_ns;
    row.p99_ns = shared->p99_ns;
    if (shared->wall_ns > 0) {
        row.cpu_pct = 100.0 * static_cast<double>(shared->cpu_ns) / static_cast<double>(shared->wall_ns);
        row.sleep_fraction =
            static_cast<double>(shared->slept_ns) / static_cast<double>(shared->wall_ns);
    }
    if (copy_out != nullptr) {
        *copy_out = row;
        copy_out->p50_ns = shared->full_p50_ns;
        copy_out->p99_ns = shared->full_p99_ns;
        copy_out->copy_p50_ns = shared->copy_p50_ns;
        copy_out->copy_p99_ns = shared->copy_p99_ns;
    }
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || row.samples == 0) {
        Fail("cross-process samples");
    }
    UnmapShared(shared);
    return row;
}

Row RunInProcess(size_t payload, bool loan, uint64_t samples_target, Row* copy_out = nullptr) {
    Row row;
    const Delivery delivery = loan ? Delivery::kQueue : Delivery::kLatest;
    const std::string name = FreshName(loan ? "iL" : "iP");
    ChannelOptions opt = MakeOptions(name, payload, 16, 1, delivery);
    auto pub = Publisher::Create(opt);
    auto sub = Subscriber::Open(opt);
    if (!pub.has_value() || !sub.has_value()) {
        Fail("inproc channel");
        return row;
    }
    std::vector<std::byte> scratch(payload, std::byte{0x11});
    std::vector<std::byte> buf(payload);
    std::vector<uint64_t> samples;
    std::vector<uint64_t> full_samples;
    std::vector<uint64_t> copy_samples;
    samples.reserve(static_cast<size_t>(samples_target));
    const uint64_t cpu0 = ThreadCpuNs();
    const uint64_t wall0 = NowNs();
    for (uint64_t i = 0; i < samples_target; ++i) {
        if (!PublishStamped(*pub, scratch, loan, loan)) {
            continue;
        }
        ++row.published;
        uint64_t seq = 0;
        uint64_t stamp = 0;
        if (loan) {
            const void* data = nullptr;
            size_t len = 0;
            if (sub->Borrow(&data, &len, &seq) != ReadStatus::kOk || data == nullptr) {
                continue;
            }
            std::memcpy(&stamp, data, sizeof(stamp));
            const uint64_t t1 = NowNs();
            if (copy_out != nullptr && len > 0 && len <= buf.size()) {
                const uint64_t copy_begin = NowNs();
                std::memcpy(buf.data(), data, len);
                const uint64_t t_full = NowNs();
                if (t_full >= copy_begin) {
                    copy_samples.push_back(t_full - copy_begin);
                }
                if (t_full >= stamp) {
                    full_samples.push_back(t_full - stamp);
                }
            }
            sub->Release();
            if (t1 >= stamp) {
                samples.push_back(t1 - stamp);
            }
        } else {
            if (sub->ReadLatest(buf.data(), buf.size(), &seq) != ReadStatus::kOk) {
                continue;
            }
            std::memcpy(&stamp, buf.data(), sizeof(stamp));
            const uint64_t t1 = NowNs();
            if (t1 >= stamp) {
                samples.push_back(t1 - stamp);
            }
        }
    }
    const uint64_t cpu1 = ThreadCpuNs();
    const uint64_t wall1 = NowNs();
    if (loan && samples.size() > 64) {
        samples.erase(samples.begin(), samples.begin() + 64);
        if (full_samples.size() > 64) {
            full_samples.erase(full_samples.begin(), full_samples.begin() + 64);
        }
        if (copy_samples.size() > 64) {
            copy_samples.erase(copy_samples.begin(), copy_samples.begin() + 64);
        }
    }
    row.samples = samples.size();
    row.observed = samples.size();
    row.p50_ns = Percentile(samples, 0.50);
    row.p99_ns = Percentile(samples, 0.99);
    if (copy_out != nullptr) {
        *copy_out = row;
        copy_out->samples = full_samples.size();
        copy_out->p50_ns = Percentile(full_samples, 0.50);
        copy_out->p99_ns = Percentile(full_samples, 0.99);
        copy_out->copy_p50_ns = Percentile(copy_samples, 0.50);
        copy_out->copy_p99_ns = Percentile(copy_samples, 0.99);
    }
    const uint64_t wall = wall1 > wall0 ? wall1 - wall0 : 1;
    row.cpu_pct = 100.0 * static_cast<double>(cpu1 - cpu0) / static_cast<double>(wall);
    row.sleep_fraction = 0;
    if (row.samples == 0) {
        Fail("inproc samples");
    }
    return row;
}

bool RunScale(size_t readers, Row* out) {
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw > 0 && readers + 2 > hw) {
        std::printf("scale readers=%zu skip need_cores=%zu have=%u\n", readers, readers + 2, hw);
        return false;
    }
    const std::string name = FreshName("S");
    ChannelOptions opt = MakeOptions(name, 64, 16, readers, Delivery::kLatest);
    auto pub = Publisher::Create(opt);
    if (!pub.has_value()) {
        Fail("scale publisher");
        return false;
    }
    std::vector<Row> rows(readers);
    std::vector<std::thread> threads;
    std::atomic<uint32_t> go{0};
    std::atomic<uint32_t> stop{0};
    for (size_t i = 0; i < readers; ++i) {
        threads.emplace_back([&, i] {
            auto sub = Subscriber::Open(opt);
            if (!sub.has_value()) {
                Fail("scale subscriber");
                return;
            }
            std::vector<std::byte> buf(64);
            std::vector<uint64_t> samples;
            while (go.load(std::memory_order_acquire) == 0) {
            }
            const uint64_t cpu0 = ThreadCpuNs();
            const uint64_t wall0 = NowNs();
            uint64_t last = 0;
            while (stop.load(std::memory_order_acquire) == 0) {
                uint64_t seq = 0;
                if (sub->ReadLatest(buf.data(), buf.size(), &seq) != ReadStatus::kOk || seq == last) {
                    continue;
                }
                uint64_t stamp = 0;
                std::memcpy(&stamp, buf.data(), sizeof(stamp));
                const uint64_t t1 = NowNs();
                if (t1 >= stamp) {
                    samples.push_back(t1 - stamp);
                    last = seq;
                }
            }
            const uint64_t wall = NowNs() > wall0 ? NowNs() - wall0 : 1;
            rows[i].samples = samples.size();
            rows[i].p50_ns = Percentile(samples, 0.50);
            rows[i].p99_ns = Percentile(samples, 0.99);
            rows[i].cpu_pct =
                100.0 * static_cast<double>(ThreadCpuNs() - cpu0) / static_cast<double>(wall);
            rows[i].sleep_fraction = 0;
        });
    }
    go.store(1, std::memory_order_release);
    std::vector<std::byte> scratch(64, std::byte{0x22});
    const uint64_t start = NowNs();
    uint64_t sent = 0;
    while (NowNs() < start + 200000000ull) {
        if (PublishStamped(*pub, scratch, false, false)) {
            ++sent;
        }
    }
    stop.store(1, std::memory_order_release);
    for (auto& t : threads) {
        t.join();
    }
    Row worst;
    worst.published = sent;
    for (const Row& r : rows) {
        if (r.samples == 0) {
            Fail("scale samples");
            return false;
        }
        if (r.p99_ns >= worst.p99_ns) {
            worst = r;
            worst.published = sent;
        }
    }
    *out = worst;
    return true;
}

// 队列借用：每个读者 BorrowNext 只读前 8 字节时间戳再 Release。
// latest 通道不能这样借用，慢读者会看到被覆盖的槽。
bool RunScaleBorrow(size_t payload, size_t readers, Row* out) {
    const unsigned hw = std::thread::hardware_concurrency();
    if (hw > 0 && readers + 2 > hw) {
        std::printf("scale_borrow bytes=%zu readers=%zu skip need_cores=%zu have=%u\n", payload,
                    readers, readers + 2, hw);
        return false;
    }
    const std::string name = FreshName("Q");
    ChannelOptions opt = MakeOptions(name, payload, 4, readers, Delivery::kQueue);
    auto pub = Publisher::Create(opt);
    if (!pub.has_value()) {
        Fail("scale_borrow publisher");
        return false;
    }
    std::vector<uint32_t> cores;
    std::vector<double> idle;
    const bool pinned = QuietCores(readers + 1, &cores, &idle);
    const double min_idle = idle.empty() ? -1.0 : idle.back();
    std::printf("pin_borrow bytes=%zu readers=%zu applied=%d cores=%zu min_idle=%.3f\n", payload,
                readers, pinned ? 1 : 0, cores.size(), min_idle);
    std::vector<Row> rows(readers);
    std::vector<std::thread> threads;
    std::atomic<uint32_t> ready{0};
    std::atomic<uint32_t> go{0};
    std::atomic<uint32_t> stop{0};
    for (size_t i = 0; i < readers; ++i) {
        threads.emplace_back([&, i] {
            if (pinned) {
                PinCurrent(cores[i + 1]);
            }
            auto sub = Subscriber::Open(opt);
            if (!sub.has_value()) {
                Fail("scale_borrow subscriber");
                ready.fetch_add(1, std::memory_order_release);
                return;
            }
            ready.fetch_add(1, std::memory_order_release);
            std::vector<uint64_t> samples;
            while (go.load(std::memory_order_acquire) == 0) {
            }
            uint64_t last = ~uint64_t{0};
            while (stop.load(std::memory_order_acquire) == 0) {
                const void* data = nullptr;
                size_t len = 0;
                uint64_t seq = 0;
                const ReadStatus st = sub->Borrow(&data, &len, &seq);
                if (st != ReadStatus::kOk) {
                    continue;
                }
                if (data == nullptr || len < sizeof(uint64_t)) {
                    sub->Release();
                    continue;
                }
                uint64_t stamp = 0;
                std::memcpy(&stamp, data, sizeof(stamp));
                const uint64_t t1 = NowNs();
                sub->Release();
                if (seq != last && t1 >= stamp) {
                    samples.push_back(t1 - stamp);
                    last = seq;
                }
            }
            rows[i].samples = samples.size();
            rows[i].p50_ns = Percentile(samples, 0.50);
            rows[i].p99_ns = Percentile(samples, 0.99);
        });
    }
    const uint64_t wait_ready = NowNs() + 2000000000ull;
    while (ready.load(std::memory_order_acquire) < readers && NowNs() < wait_ready) {
    }
    if (ready.load(std::memory_order_acquire) < readers) {
        stop.store(1, std::memory_order_release);
        go.store(1, std::memory_order_release);
        for (auto& t : threads) {
            t.join();
        }
        Fail("scale_borrow ready");
        return false;
    }
    go.store(1, std::memory_order_release);
    AffinityRestore affinity;
    if (pinned) {
        affinity.Pin(cores[0]);
    }
    std::vector<std::byte> scratch(payload, std::byte{0x5A});
    const uint64_t start = NowNs();
    uint64_t sent = 0;
    uint64_t fulls = 0;
    while (NowNs() < start + 200000000ull) {
        Publisher::Loan slot;
        const LoanStatus st = pub->LoanSlotEx(scratch.size(), &slot);
        if (st == LoanStatus::kFull) {
            ++fulls;
            continue;
        }
        if (st != LoanStatus::kOk || slot.data == nullptr) {
            continue;
        }
        std::memcpy(slot.data, scratch.data(), scratch.size());
        std::atomic_thread_fence(std::memory_order_release);
        const uint64_t stamp = NowNs();
        std::memcpy(slot.data, &stamp, sizeof(stamp));
        if (pub->Commit(slot)) {
            ++sent;
        }
    }
    stop.store(1, std::memory_order_release);
    for (auto& t : threads) {
        t.join();
    }
    Row worst;
    worst.published = sent;
    worst.fulls = fulls;
    std::printf("scale_borrow_detail bytes=%zu readers=%zu", payload, readers);
    for (const Row& r : rows) {
        std::printf(" p99_us=%.3f", static_cast<double>(r.p99_ns) / 1000.0);
    }
    std::printf("\n");
    for (const Row& r : rows) {
        if (r.samples == 0) {
            Fail("scale_borrow samples");
            return false;
        }
        if (r.p99_ns >= worst.p99_ns) {
            worst = r;
            worst.published = sent;
            worst.observed = r.samples;
            worst.fulls = fulls;
        }
    }
    *out = worst;
    return true;
}

Row RunOverload(double seconds) {
    Row row;
    const std::string name = FreshName("O");
    ChannelOptions opt = MakeOptions(name, 64, 16, 1, Delivery::kLatest);
    auto pub = Publisher::Create(opt);
    auto sub = Subscriber::Open(opt);
    if (!pub.has_value() || !sub.has_value()) {
        Fail("overload channel");
        return row;
    }
    std::atomic<uint32_t> go{0};
    std::atomic<uint32_t> stop{0};
    std::vector<uint64_t> samples;
    uint64_t observed = 0;
    uint64_t slept_ns = 0;
    uint64_t cpu_ns = 0;
    uint64_t wall_ns = 1;
    std::thread reader([&] {
        std::vector<std::byte> buf(64);
        while (go.load(std::memory_order_acquire) == 0) {
        }
        const uint64_t cpu0 = ThreadCpuNs();
        const uint64_t wall0 = NowNs();
        uint64_t last = 0;
        while (stop.load(std::memory_order_acquire) == 0) {
            uint64_t seq = 0;
            if (sub->ReadLatest(buf.data(), buf.size(), &seq) == ReadStatus::kOk && seq != last) {
                uint64_t stamp = 0;
                std::memcpy(&stamp, buf.data(), sizeof(stamp));
                const uint64_t t1 = NowNs();
                if (t1 >= stamp) {
                    samples.push_back(t1 - stamp);
                }
                last = seq;
                ++observed;
                const uint64_t sleep_begin = NowNs();
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                slept_ns += NowNs() - sleep_begin;
            }
        }
        wall_ns = NowNs() > wall0 ? NowNs() - wall0 : 1;
        cpu_ns = ThreadCpuNs() - cpu0;
    });
    go.store(1, std::memory_order_release);
    std::vector<std::byte> scratch(64, std::byte{0x33});
    const uint64_t start = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    uint64_t sent = 0;
    while (NowNs() < deadline) {
        PaceUntil(start + sent * 100000ull);  // 10 kHz，读者约 5 kHz
        if (PublishStamped(*pub, scratch, false, false)) {
            ++sent;
        }
    }
    stop.store(1, std::memory_order_release);
    reader.join();
    row.published = sent;
    row.observed = observed;
    row.samples = samples.size();
    const size_t q = samples.empty() ? 0 : samples.size() / 4;
    if (q > 0) {
        std::vector<uint64_t> head(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(q));
        std::vector<uint64_t> tail(samples.end() - static_cast<std::ptrdiff_t>(q), samples.end());
        row.p50_ns = Percentile(head, 0.99);
        row.p99_ns = Percentile(tail, 0.99);
    }
    row.cpu_pct = 100.0 * static_cast<double>(cpu_ns) / static_cast<double>(wall_ns);
    row.sleep_fraction = static_cast<double>(slept_ns) / static_cast<double>(wall_ns);
    if (row.samples == 0 || row.published < row.observed) {
        Fail("overload accounting");
    }
    return row;
}

Row RunQueueFull(double seconds) {
    Row row;
    const std::string name = FreshName("Q");
    ChannelOptions opt = MakeOptions(name, 64, 8, 1, Delivery::kQueue);
    auto pub = Publisher::Create(opt);
    auto sub = Subscriber::Open(opt);
    if (!pub.has_value() || !sub.has_value()) {
        Fail("queue channel");
        return row;
    }
    std::atomic<uint32_t> go{0};
    std::atomic<uint32_t> stop{0};
    std::thread reader([&] {
        std::vector<std::byte> buf(64);
        while (go.load(std::memory_order_acquire) == 0) {
        }
        while (stop.load(std::memory_order_acquire) == 0) {
            uint64_t seq = 0;
            if (sub->ReadNext(buf.data(), buf.size(), &seq) == ReadStatus::kOk) {
                ++row.observed;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(500));
        }
    });
    go.store(1, std::memory_order_release);
    std::vector<std::byte> scratch(64, std::byte{0x44});
    const uint64_t deadline = NowNs() + static_cast<uint64_t>(seconds * 1e9);
    while (NowNs() < deadline) {
        const PublishStatus st = pub->PublishEx(scratch.data(), scratch.size());
        if (st == PublishStatus::kOk) {
            ++row.published;
        } else if (st == PublishStatus::kFull) {
            ++row.fulls;
        }
    }
    stop.store(1, std::memory_order_release);
    reader.join();
    row.samples = row.fulls;
    if (row.fulls == 0) {
        Fail("queue produced no kFull");
    }
    return row;
}

Row RunFlat(size_t payload, double seconds) {
    Row row;
    Shared* shared = MapShared();
    if (shared == nullptr) {
        Fail("mmap");
        return row;
    }
    const std::string name = FreshName("F");
    const size_t depth = payload >= 1024 ? 128 : 1024;
    ChannelOptions opt = MakeOptions(name, payload, depth, 1, Delivery::kQueue);
    auto pub = Publisher::Create(opt);
    if (!pub.has_value()) {
        Fail("flat publisher");
        UnmapShared(shared);
        return row;
    }
    const pid_t pid = ::fork();
    if (pid < 0) {
        Fail("fork");
        UnmapShared(shared);
        return row;
    }
    if (pid == 0) {
        auto sub = Subscriber::Open(opt);
        shared->ready.store(1, std::memory_order_release);
        if (!sub.has_value()) {
            _exit(2);
        }
        while (shared->go.load(std::memory_order_acquire) == 0) {
        }
        uint64_t got = 0;
        for (;;) {
            const void* data = nullptr;
            size_t len = 0;
            uint64_t seq = 0;
            if (sub->Borrow(&data, &len, &seq) == ReadStatus::kOk) {
                ++got;
                sub->Release();
                continue;
            }
            if (shared->stop.load(std::memory_order_acquire) != 0) {
                break;
            }
        }
        shared->observed = got;
        shared->samples = got;
        _exit(0);
    }
    const uint64_t wait_ready = NowNs() + 5000000000ull;
    while (shared->ready.load(std::memory_order_acquire) == 0 && NowNs() < wait_ready) {
    }
    shared->go.store(1, std::memory_order_release);
    std::vector<std::byte> scratch(payload, std::byte{0x5A});
    const uint64_t start = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    uint64_t sent = 0;
    while (NowNs() < deadline) {
        for (int n = 0; n < 128; ++n) {
            auto slot = pub->LoanSlot(payload);
            if (!slot.has_value() || slot->data == nullptr) {
                continue;
            }
            std::memcpy(slot->data, scratch.data(), payload);
            if (pub->Commit(*slot)) {
                ++sent;
            }
        }
    }
    const uint64_t wall = NowNs() - start;
    shared->stop.store(1, std::memory_order_release);
    int status = 0;
    ::waitpid(pid, &status, 0);
    row.published = sent;
    row.observed = shared->observed;
    row.samples = shared->samples;
    const double wall_s = wall > 0 ? static_cast<double>(wall) / 1e9 : seconds;
    const uint64_t lost = row.published > row.observed ? row.published - row.observed : 0;
    std::printf(
        "flat_%zuB loan+borrow seconds=%.3f published=%llu observed=%llu lost=%llu pub_per_s=%.0f "
        "recv_per_s=%.0f\n",
        payload, wall_s, static_cast<unsigned long long>(row.published),
        static_cast<unsigned long long>(row.observed), static_cast<unsigned long long>(lost),
        static_cast<double>(row.published) / wall_s, static_cast<double>(row.observed) / wall_s);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0 || row.observed == 0) {
        Fail("flat samples");
    }
    UnmapShared(shared);
    return row;
}

}  // namespace

int main(int argc, char** argv) {
    bool full = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--full") == 0) {
            full = true;
        }
    }

    const size_t payloads[] = {64, 1024, 65536, 1048576};
    for (size_t payload : payloads) {
        const bool loan = payload >= 65536;
        const bool measure_copy = payload >= 1048576;
        const uint64_t n = payload >= 1048576 ? 400 : payload >= 65536 ? 4000 : 2000;
        Row copy;
        const Row row = RunInProcess(payload, loan, n, measure_copy ? &copy : nullptr);
        char extra[80];
        std::snprintf(extra, sizeof(extra), "bytes=%zu path=%s", payload, loan ? "lvis" : "publish");
        PrintRow("payload_inproc", extra, row);
        if (measure_copy) {
            std::snprintf(extra, sizeof(extra), "bytes=%zu path=schedcopy", payload);
            PrintRow("payload_inproc", extra, copy);
            copy.p50_ns = copy.copy_p50_ns;
            copy.p99_ns = copy.copy_p99_ns;
            std::snprintf(extra, sizeof(extra), "bytes=%zu path=memcpy", payload);
            PrintRow("payload_inproc", extra, copy);
        }
    }
    for (size_t payload : payloads) {
        const bool loan = payload >= 65536;
        const bool measure_copy = payload >= 1048576;
        // 64 KB / 1 MB 借出是连续发送。样本要够多，p99 才不是一两次中断。
        const uint64_t cap = payload >= 1048576 ? 200 : payload >= 65536 ? 8192 : 400;
        const double seconds = payload >= 1048576 ? 1.0 : payload >= 65536 ? 2.0 : 0.20;
        Row copy;
        const Row row = RunCross(payload, 0, seconds, cap, loan, measure_copy ? &copy : nullptr);
        char extra[80];
        std::snprintf(extra, sizeof(extra), "bytes=%zu path=%s", payload, loan ? "lvis" : "publish");
        PrintRow("payload_xproc", extra, row);
        if (measure_copy) {
            std::snprintf(extra, sizeof(extra), "bytes=%zu path=schedcopy", payload);
            PrintRow("payload_xproc", extra, copy);
            copy.p50_ns = copy.copy_p50_ns;
            copy.p99_ns = copy.copy_p99_ns;
            std::snprintf(extra, sizeof(extra), "bytes=%zu path=memcpy", payload);
            PrintRow("payload_xproc", extra, copy);
        }
    }

    auto msgs_for = [](uint64_t rate, double seconds) {
        const double n = static_cast<double>(rate) * seconds;
        if (n < 1.0) {
            return static_cast<uint64_t>(1);
        }
        if (n > 2000000.0) {
            return static_cast<uint64_t>(2000000);
        }
        return static_cast<uint64_t>(n) + 1;
    };
    const Row baseline = RunCross(64, 1000, 0.25, msgs_for(1000, 0.25), false);
    PrintRow("rate_64B", "hz=1000 role=baseline", baseline);
    uint64_t sat = 1000;
    const uint64_t probes[] = {5000, 20000, 50000, 100000, 200000, 500000, 1000000, 2000000,
                               5000000};
    for (uint64_t rate : probes) {
        const Row probe = RunCross(64, rate, 0.15, msgs_for(rate, 0.15), false);
        const double achieved =
            probe.observed / 0.15;
        char extra[80];
        std::snprintf(extra, sizeof(extra), "hz=%llu role=probe achieved=%.0f",
                      static_cast<unsigned long long>(rate), achieved);
        PrintRow("rate_64B", extra, probe);
        if (baseline.p99_ns > 0 && probe.p99_ns <= baseline.p99_ns * 2 &&
            achieved >= 0.5 * static_cast<double>(rate)) {
            sat = rate;
        } else {
            break;
        }
    }
    const uint64_t half = sat / 2 == 0 ? sat : sat / 2;
    const Row half_row = RunCross(64, half, 0.25, msgs_for(half, 0.25), false);
    const Row sat_row = RunCross(64, sat, 0.25, msgs_for(sat, 0.25), false);
    char half_extra[64];
    char sat_extra[64];
    std::snprintf(half_extra, sizeof(half_extra), "hz=%llu role=half",
                  static_cast<unsigned long long>(half));
    std::snprintf(sat_extra, sizeof(sat_extra), "hz=%llu role=sat",
                  static_cast<unsigned long long>(sat));
    PrintRow("rate_64B", half_extra, half_row);
    PrintRow("rate_64B", sat_extra, sat_row);
    (void)RunFlat(64, 1.0);
    (void)RunFlat(1024, 1.0);

    const size_t readers[] = {1, 4, 16};
    size_t prev = 0;
    for (size_t n : readers) {
        const size_t bytes = keel::dp::Ring::RequiredBytes(8, 64, keel::dp::WithDebugReaders(n));
        std::printf("segment readers=%zu bytes=%zu\n", n, bytes);
        if (bytes <= prev || bytes == 0) {
            Fail("segment bytes");
        }
        prev = bytes;
    }

    bool saw_sixteen = false;
    for (size_t n : readers) {
        Row row;
        if (!RunScale(n, &row)) {
            continue;
        }
        if (n == 16) {
            saw_sixteen = true;
        }
        char extra[32];
        std::snprintf(extra, sizeof(extra), "readers=%zu", n);
        PrintRow("scale", extra, row);
    }

    const size_t borrow_payloads[] = {65536, 1048576};
    const size_t borrow_readers[] = {1, 4, 8};
    uint64_t borrow_base_p99[2] = {0, 0};
    bool borrow_skipped = false;
    for (size_t pi = 0; pi < 2; ++pi) {
        for (size_t n : borrow_readers) {
            Row row;
            if (!RunScaleBorrow(borrow_payloads[pi], n, &row)) {
                borrow_skipped = true;
                continue;
            }
            if (n == 1) {
                borrow_base_p99[pi] = row.p99_ns;
            }
            const double ratio =
                borrow_base_p99[pi] == 0 ? 0.0
                                         : static_cast<double>(row.p99_ns) /
                                               static_cast<double>(borrow_base_p99[pi]);
            char extra[96];
            std::snprintf(extra, sizeof(extra), "bytes=%zu readers=%zu ratio=%.3f",
                          borrow_payloads[pi], n, ratio);
            PrintRow("scale_borrow", extra, row);
        }
    }
    const double window = full ? 60.0 : 1.0;
    const Row over = RunOverload(window);
    PrintRow("overload_latest", full ? "window=60s" : "window=1s", over);
    std::printf("overload_latest dropped=%llu p99_head_us=%.3f p99_tail_us=%.3f\n",
                static_cast<unsigned long long>(over.published - over.observed),
                static_cast<double>(over.p50_ns) / 1000.0, static_cast<double>(over.p99_ns) / 1000.0);
    const Row queue = RunQueueFull(full ? 2.0 : 0.4);
    PrintRow("overload_queue", "kFull", queue);

    if (g_failures != 0) {
        std::printf("cmp_sweep failures=%d\n", g_failures);
        return 1;
    }
    if (!saw_sixteen || borrow_skipped) {
        std::printf("SKIP subscribers: 本机核数不够跑 16 读者或队列借用的 8 读者\n");
        return 77;
    }
    std::printf("cmp_sweep ok\n");
    return 0;
}
