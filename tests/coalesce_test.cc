// 通知合并（coalescing）实测：对比"每条消息都唤醒"与"只唤醒一次、批量排空"。
//
// 背景：wakeup_test 测出单次跨进程唤醒 p50 ≈ 2.9 µs，而环本身只要几十纳秒。
// 若 10 kHz 的每条消息都唤醒一次，唤醒开销会成为唯一瓶颈。
//
// 关键前提：steady_clock 在 Linux 上就是 CLOCK_MONOTONIC，**是系统级时钟**，
// 两个进程的时间戳可比——所以这里可以测真正的单向延迟，
// 不需要往返。这一点在 shm_rtt_test 里保守了，这里用上。
//
// 退出判据：撕裂也是进度
// ---------------------------------------------------------------------------
// `Ring::ReadNext` 在 kTorn 路径上**照常推进 cursor**（ring_impl.h:406/416 的
// `slot->cursor.store(cur + 1, ...)`），即每撕裂一次消耗一个序号，但不写 lat[]。
// 子进程若按"成功帧数"退出（`handled < kSamples`），把环读空后 handled 会永久
// 小于 kSamples，随后去等一个写者永远不会再发布的"第 N 条成功帧" →
// Notifier::Wait 2 s 超时 → return 4。2026-12 在 aarch64 上正是这一条让全量
// 测试变红；x86 上 `taskset -c 3` 100% 复现，且 `handled + torn == kSamples`
// 精确闭合（docs/33-arm-verification.md §3）。
//
// 为什么这么改是对的（别把它读成"测试在替产品掩盖丢唤醒"）
// ---------------------------------------------------------------------------
// 产品侧的 `Notifier` 是 POSIX 命名信号量：`Signal()` = sem_post（计数 +1），
// `Wait()` = sem_timedwait（成功一次 -1）。**它是计数信号量，不丢**：不存在
// "已有一格未消费就吞掉下一次 post"的行为，post 会攒着，下一次 Wait 立即返回。
// 产品契约是"先 Publish、再 Signal"（notify.h:9-10），所以读者看到
// `pending != 0` 时，与之配对的那次 post 一定还没被消费完，数据也一定已经在
// 环里——读者不会带着数据睡死。
//
// 会丢的从来不是唤醒，而是**旧判据里的进度**：撕裂帧同样消耗一个序号，把它
// 排除在进度之外，读者就会在"环已读空"之后继续等一条不会发生的成功帧。所以
// 判据改成进度：`handled + torn < kSamples` 才继续等；drain 循环遇到 kTorn
// 不退出（cursor 已前进），一直读到 kEmpty 或进度闭合。
//
// 超时时打印 handled / torn / cursor / latest_seq，并给出"掉队 vs 丢唤醒"的
// 判定：cursor < latest_seq 表示环里还有没读的帧（读者掉队）；cursor 已追平
// latest_seq 却还欠成功帧，则在旧判据下是计数缺陷，不是丢唤醒。
//
// 确定性回归：主流程额外跑两组"父、子进程都绑到同一个核"的场景。单核争用下
// 读者必然掉队超过环深 256，kTorn 成为常态——修复前这两个场景 100% 超时
// （复现记录见 docs/33-arm-verification.md §3.3）。负向验证：把退出条件改回
// `handled < kSamples`，`taskset -c 3 ./coalesce_test` 立即重新挂掉。

#include "keel/dp/ring.h"
#include "keel/pal/notify.h"
#include "keel/pal/shm.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sched.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr size_t kSlots = 256;
constexpr size_t kSlotSize = 64;
constexpr size_t kReaders = 2;
constexpr uint64_t kSamples = 50000;  // 100 kHz x 0.5 s
constexpr uint64_t kRateHz = 100000;
constexpr uint64_t kTimeoutNs = 2000ull * 1000 * 1000;

using Clock = std::chrono::steady_clock;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

struct Shared {
    std::atomic<uint32_t> pending;  // 0→1 触发一次唤醒
    // 子进程退出时写入的终态，供父进程汇总（也是失败时的自证材料）。
    std::atomic<uint64_t> handled;
    std::atomic<uint64_t> torn;
    std::atomic<uint64_t> cursor;
    std::atomic<uint64_t> latest_seq;
    uint64_t ts[kSamples];   // 父进程的发布时刻
    uint64_t lat[kSamples];  // 子进程算出的单向延迟（只有成功帧才非 0）
};

long ProcessId() {
    return static_cast<long>(::getpid());
}

/// 当前进程允许使用的 CPU 数。1 表示已经被绑到单核（外部 taskset 或本测试自己绑的）。
int AllowedCpuCount() {
    cpu_set_t set;
    if (::sched_getaffinity(0, sizeof(set), &set) != 0)
        return 0;
    int n = 0;
    for (int i = 0; i < CPU_SETSIZE; ++i) {
        if (CPU_ISSET(i, &set))
            ++n;
    }
    return n;
}

/// 把当前进程绑到"允许集合里的第一个核"，析构时恢复。
///
/// fork 会继承亲和性，所以父进程在 fork 之前绑、子进程自动跟着绑——单核争用
/// 就是这么造出来的：写者忙等发布，读者一醒来就发现落后了成百上千帧。
class SingleCoreGuard {
public:
    SingleCoreGuard() = default;
    SingleCoreGuard(const SingleCoreGuard&) = delete;
    SingleCoreGuard& operator=(const SingleCoreGuard&) = delete;
    ~SingleCoreGuard() {
        if (active_) {
            ::sched_setaffinity(0, sizeof(saved_), &saved_);
        }
    }

    bool Pin() {
        if (::sched_getaffinity(0, sizeof(saved_), &saved_) != 0)
            return false;
        int cpu = -1;
        for (int i = 0; i < CPU_SETSIZE; ++i) {
            if (CPU_ISSET(i, &saved_)) {
                cpu = i;
                break;
            }
        }
        if (cpu < 0)
            return false;
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(cpu, &one);
        if (::sched_setaffinity(0, sizeof(one), &one) != 0)
            return false;
        cpu_ = cpu;
        active_ = true;
        return true;
    }

    int cpu() const { return cpu_; }

private:
    cpu_set_t saved_{};
    int cpu_ = -1;
    bool active_ = false;
};

int RunChild(const std::string& base, bool coalesce) {
    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);

    std::optional<keel::pal::ShmSegment> ring_seg, sh_seg;
    std::optional<keel::pal::Notifier> sig;
    for (int i = 0; i < 300; ++i) {
        ring_seg = keel::pal::ShmSegment::Open(base + ".ring", ring_bytes);
        sh_seg = keel::pal::ShmSegment::Open(base + ".sh", sizeof(Shared));
        sig = keel::pal::Notifier::Open(base + ".sig");
        if (ring_seg && sh_seg && sig)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!ring_seg || !sh_seg || !sig) {
        std::printf("[child] open failed\n");
        return 2;
    }

    keel::dp::Ring ring(ring_seg->data(), ring_seg->size(), kSlots, kSlotSize, kReaders, false);
    auto* sh = static_cast<Shared*>(sh_seg->data());

    auto me = ring.AttachReader();
    if (!me.has_value())
        return 3;

    std::vector<uint8_t> buf(kSlotSize);
    uint64_t handled = 0;
    uint64_t torn = 0;
    uint32_t wakeups = 0;
    const char* mode = coalesce ? "coalesce" : "naive";

    // 把子进程的终态写回共享内存：正常退出与超时路径都要写，父进程的汇总表
    // 和失败现场都依赖它。
    const auto publish_state = [&]() {
        sh->handled.store(handled, std::memory_order_release);
        sh->torn.store(torn, std::memory_order_release);
        sh->cursor.store(ring.reader_cursor(*me), std::memory_order_release);
        sh->latest_seq.store(ring.latest_seq(), std::memory_order_release);
    };

    // 进度 = 成功帧 + 撕裂跳过帧。两者各消耗一个序号（cursor 都前进 1），
    // 只数成功帧的旧判据会在"环已读空"之后永远等不到第 kSamples 条成功帧。
    while (handled + torn < kSamples) {
        if (!sig->Wait(kTimeoutNs)) {
            const uint64_t cursor = ring.reader_cursor(*me);
            const uint64_t latest = ring.latest_seq();
            const uint64_t progress = handled + torn;
            publish_state();
            std::printf(
                "[child] timeout: mode=%s handled=%llu torn=%llu progress=%llu cursor=%llu "
                "latest_seq=%llu wakeups=%u pending=%u affinity_cpus=%d\n",
                mode, static_cast<unsigned long long>(handled),
                static_cast<unsigned long long>(torn), static_cast<unsigned long long>(progress),
                static_cast<unsigned long long>(cursor), static_cast<unsigned long long>(latest),
                wakeups, sh->pending.load(std::memory_order_relaxed), AllowedCpuCount());
            // 掉队 vs 丢唤醒：一眼可分。
            if (cursor < latest) {
                std::printf(
                    "[child] verdict: behind by %llu frames (cursor < latest_seq) -> data is "
                    "still in the ring, no wakeup arrived\n",
                    static_cast<unsigned long long>(latest - cursor));
            } else {
                std::printf(
                    "[child] verdict: cursor == latest_seq == %llu, all published frames were "
                    "consumed; waiting for a success frame that will never be published\n",
                    static_cast<unsigned long long>(latest));
            }
            return 4;
        }
        ++wakeups;
        sh->pending.store(0, std::memory_order_release);

        for (;;) {
            uint64_t seq = 0;
            const keel::dp::ReadStatus st = ring.ReadNext(*me, buf.data(), buf.size(), &seq);
            if (st == keel::dp::ReadStatus::kEmpty)
                break;
            if (st != keel::dp::ReadStatus::kOk) {
                // kTorn：cursor 已经前进 1（ring_impl.h:406/416），这同样是一条
                // 进度。coalesce 继续排空；naive 的契约是"一条消息一次唤醒"，
                // 所以回外层等下一次唤醒。
                ++torn;
                if (!coalesce)
                    break;
                continue;
            }
            const uint64_t t0 = sh->ts[seq];
            const uint64_t now = NowNs();
            sh->lat[seq] = (t0 != 0 && now > t0) ? (now - t0) : 0;
            ++handled;
            if (!coalesce)
                break;
        }
    }

    publish_state();
    std::printf(
        "[child] mode=%-8s handled=%llu torn=%llu wakeups=%u cursor=%llu latest_seq=%llu "
        "affinity_cpus=%d\n",
        mode, static_cast<unsigned long long>(handled), static_cast<unsigned long long>(torn),
        wakeups, static_cast<unsigned long long>(ring.reader_cursor(*me)),
        static_cast<unsigned long long>(ring.latest_seq()), AllowedCpuCount());
    return 0;
}

struct Child {
    pid_t pid = -1;
    bool ok = false;
    bool Start(const char* exe, const std::string& base, bool coalesce) {
        pid = ::fork();
        if (pid < 0)
            return false;
        if (pid == 0) {
            ::execl(exe, exe, "child", base.c_str(), coalesce ? "1" : "0",
                    static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ok = true;
        return true;
    }
    int Wait() {
        if (!ok)
            return -1;
        int status = 0;
        ::waitpid(pid, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
};

struct RunResult {
    const char* mode = "";
    bool pin_ok = true;  // false = 环境不允许绑核，该回归场景被跳过
    int pin_cpu = -1;
    uint64_t signals = 0;
    int child_exit = -1;
    uint64_t observed = 0;    // 成功帧
    uint64_t torn = 0;        // 撕裂跳过帧
    uint64_t cursor = 0;      // 子进程退出时的读者游标
    uint64_t latest_seq = 0;  // 子进程退出时的写者序号
    double p50 = 0, p90 = 0, p99 = 0, max = 0;
};

RunResult RunOnce(const char* exe, bool coalesce, bool pin_single_core) {
    RunResult out;
    out.mode = coalesce ? "coalesce" : "naive";

    // 必须在 fork 之前绑核：子进程继承亲和性，父写子读才会在同一个核上抢。
    // 析构时恢复，避免把后面的场景一起绑死。
    SingleCoreGuard guard;
    if (pin_single_core) {
        if (!guard.Pin()) {
            const int err = errno;
            std::printf(
                "[parent] %s: single-core pin unavailable (errno=%d: %s); "
                "deterministic regression skipped\n",
                out.mode, err, std::strerror(err));
            out.pin_ok = false;
            return out;
        }
        out.pin_cpu = guard.cpu();
        out.mode = coalesce ? "coalesce-1c" : "naive-1c";
        std::printf("[parent] %s: parent and child both pinned to cpu %d (forced contention)\n",
                    out.mode, out.pin_cpu);
        std::fflush(stdout);
    }

    const std::string base = "keel_coal_" + std::to_string(static_cast<long long>(ProcessId())) +
                             "_" + std::to_string(static_cast<long long>(NowNs()));

    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);
    auto ring_seg = keel::pal::ShmSegment::Create(base + ".ring", ring_bytes);
    auto sh_seg = keel::pal::ShmSegment::Create(base + ".sh", sizeof(Shared));
    auto sig = keel::pal::Notifier::Create(base + ".sig");
    if (!ring_seg || !sh_seg || !sig) {
        std::printf("[parent] create failed\n");
        return out;
    }

    keel::dp::Ring ring(ring_seg->data(), ring_seg->size(), kSlots, kSlotSize, kReaders, true);
    auto* sh = static_cast<Shared*>(sh_seg->data());
    sh->pending.store(0, std::memory_order_relaxed);
    sh->handled.store(0, std::memory_order_relaxed);
    sh->torn.store(0, std::memory_order_relaxed);
    sh->cursor.store(0, std::memory_order_relaxed);
    sh->latest_seq.store(0, std::memory_order_relaxed);
    std::memset(sh->ts, 0, sizeof(sh->ts));
    std::memset(sh->lat, 0, sizeof(sh->lat));

    Child child;
    if (!child.Start(exe, base, coalesce)) {
        std::printf("[parent] spawn failed\n");
        return out;
    }

    const auto hs = Clock::now() + std::chrono::seconds(10);
    while (ring.attached_readers() == 0) {
        if (Clock::now() > hs) {
            std::printf("[parent] child never attached\n");
            return out;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::vector<uint8_t> msg(kSlotSize, 0x5A);
    const uint64_t period = 1000000000ull / kRateHz;
    uint64_t next = NowNs();

    for (uint64_t s = 0; s < kSamples; ++s) {
        next += period;
        sh->ts[s] = NowNs();
        while (ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kAllow) !=
               keel::dp::PublishStatus::kOk) {
            std::this_thread::yield();
        }

        if (coalesce) {
            if (sh->pending.fetch_add(1, std::memory_order_acq_rel) == 0) {
                sig->Signal();
                ++out.signals;
            }
        } else {
            sig->Signal();
            ++out.signals;
        }

        while (NowNs() < next) {
        }
    }

    out.child_exit = child.Wait();
    out.observed = sh->handled.load(std::memory_order_acquire);
    out.torn = sh->torn.load(std::memory_order_acquire);
    out.cursor = sh->cursor.load(std::memory_order_acquire);
    out.latest_seq = sh->latest_seq.load(std::memory_order_acquire);

    std::vector<uint64_t> v;
    v.reserve(static_cast<size_t>(out.observed));
    for (uint64_t i = 0; i < kSamples; ++i) {
        if (sh->lat[i] != 0)
            v.push_back(sh->lat[i]);
    }
    if (!v.empty()) {
        std::sort(v.begin(), v.end());
        auto pct = [&](double p) {
            return static_cast<double>(v[static_cast<size_t>(p * (v.size() - 1))]) / 1000.0;
        };
        out.p50 = pct(0.50);
        out.p90 = pct(0.90);
        out.p99 = pct(0.99);
        out.max = static_cast<double>(v.back()) / 1000.0;
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "child") == 0)
        return RunChild(argv[2], std::string(argv[3]) == "1");

    std::printf("keel notify coalescing test: 100 kHz publish, 64 B, depth %zu\n\n", kSlots);
    std::fflush(stdout);

    // 前两轮是原有的对比；后两轮把父子进程强制绑到同一个核——撕裂在单核争用
    // 下是常态，专门锁住"撕裂也要算进度"这个退出判据（修复前 100% 超时）。
    RunResult naive = RunOnce(argv[0], false, false);
    RunResult coal = RunOnce(argv[0], true, false);
    RunResult naive_1c = RunOnce(argv[0], false, true);
    RunResult coal_1c = RunOnce(argv[0], true, true);

    std::printf("\n%-12s %-9s %-7s %-9s %-9s %-9s %-9s %-9s\n", "mode", "observed", "torn",
                "signals", "p50_us", "p90_us", "p99_us", "max_us");
    for (const RunResult* r : {&naive, &coal, &naive_1c, &coal_1c}) {
        std::printf("%-12s %-9llu %-7llu %-9llu %-9.2f %-9.2f %-9.2f %-9.2f\n", r->mode,
                    static_cast<unsigned long long>(r->observed),
                    static_cast<unsigned long long>(r->torn),
                    static_cast<unsigned long long>(r->signals), r->p50, r->p90, r->p99, r->max);
    }

    bool ok = true;
    std::printf("\nchecks (closed = observed + torn == cursor == latest_seq == %llu):\n",
                static_cast<unsigned long long>(kSamples));
    for (const RunResult* r : {&naive, &coal, &naive_1c, &coal_1c}) {
        if (!r->pin_ok) {
            std::printf("[check] %-12s skipped: single-core pin unavailable\n", r->mode);
            continue;
        }
        const uint64_t progress = r->observed + r->torn;
        const bool closed =
            progress == kSamples && r->cursor == kSamples && r->latest_seq == kSamples;
        const char* status = !closed              ? "NOT-CLOSED"
                             : r->child_exit == 0 ? "closed"
                                                  : "accounting-closed, child-failed";
        std::printf("[check] %-12s progress=%-7llu cursor=%-7llu latest_seq=%-7llu exit=%d %s\n",
                    r->mode, static_cast<unsigned long long>(progress),
                    static_cast<unsigned long long>(r->cursor),
                    static_cast<unsigned long long>(r->latest_seq), r->child_exit, status);
        if (r->child_exit != 0 || !closed)
            ok = false;
    }

    std::printf(
        "\nconditions: 2 processes, named semaphore, Release; "
        "*-1c = parent+child pinned to one cpu (latencies there are not meaningful)\n");
    std::printf("child exits: naive=%d coalesce=%d naive-1c=%d coalesce-1c=%d\n", naive.child_exit,
                coal.child_exit, naive_1c.child_exit, coal_1c.child_exit);
    return ok ? 0 : 1;
}
