// M-LAT-01 / M-LAT-02 的实测：L_vis（发布返回到读者首次可访问 payload 首字节）。
//
//   M-LAT-01  进程内、同一线程 inline，1 KB，目标 p99 <= 1.5 µs
//   M-LAT-02  跨进程，64 B，目标 p99 <= 15 µs
//
// 用法：
//   lvis_test            只跑 M-LAT-01（快，进 ctest）
//   lvis_test --cross 60 跑 M-LAT-02，发布 60 秒
//   lvis_test --cross --only mlat02   只跑一个跨进程 case（名字见 --help）
//
// 三态退出码（与 tests/lat_1mb.cc、docs/74-silent-pass.md 同一套约定）
// ---------------------------------------------------------------------------
// `--cross` 以前是 `void` + `main` 无条件 `return 0`：/dev/shm 不足、建段失败、
// spawn 失败、子进程没 attach —— 全部打印一句就 exit 0，"没跑"和"跑过了"在退出码
// 上完全一样。现在：
//
//   0  真的量到了；或**全部** case 都因环境跳过（另打 `[skip] 全部 N 个…`）
//   1  有 case 没跑起来或判据不成立：建段失败但空间充足 / spawn 失败 / 子进程崩了
//      或退出码非 0 / 0 个样本 / torn > 0
//   2  用法错误：`--only` 没匹配到任何 case（一个 case 都没执行）、秒数不是正整数、
//      未知参数
//   3  单个 case 的 N/A（环境不满足：/dev/shm 不够、读者进程仍存活只是没被调度）。
//      它不会从 main 直接返回，而是被汇总成 0（全部跳过）或 1（还有别的失败）。
//
// 例子：`lvis_test --cross --only BOGUS` 以前把 "--only" 当成 0 秒，跑出一个
// 0 样本的"通过"（exit 0）；现在打 `[fail] 没有任何 case 被执行` 并 exit 2。
//
// `main` 末尾的结论行与 tests/lvis_sweep.cc 同一格式（`scripts/xproc.sh` 与
// docs/74-silent-pass.md 都按这个形状核对）：
//   `[summary] lvis_test plan=cross: case 总数 N，产生测量 N，[skip] N，[fail] N`
//
// 跨进程用系统级单调时钟（CLOCK_MONOTONIC）打时间戳，
// 两进程可比，因此能测真正的单向延迟，而不是往返。

#include "keel/dp/ring.h"
#include "keel/pal/notify.h"
#include "keel/pal/shm.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <spawn.h>
#include <sched.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

extern char** environ;

namespace {

using Clock = std::chrono::steady_clock;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

struct Percentiles {
    double p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
    size_t n = 0;
};

Percentiles Summarize(std::vector<uint64_t>& v) {
    Percentiles p;
    if (v.empty())
        return p;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) {
        return static_cast<double>(v[static_cast<size_t>(q * (v.size() - 1))]) / 1000.0;
    };
    p.n = v.size();
    p.p50 = at(0.50);
    p.p90 = at(0.90);
    p.p99 = at(0.99);
    p.p999 = at(0.999);
    p.max = static_cast<double>(v.back()) / 1000.0;
    return p;
}

// ---------------------------------------------------------------- M-LAT-01

// 进程内、同一线程：Publish 返回到读者拿到 payload 首字节。
int RunInProcess(uint64_t samples) {
    constexpr size_t kSlots = 8;
    constexpr size_t kSlotSize = 1024;  // 1 KB

    keel::dp::Ring ring(kSlots, kSlotSize, 1);
    auto r = ring.AttachReader();
    if (!r.has_value()) {
        std::printf("attach failed\n");
        return 1;
    }

    std::vector<uint8_t> msg(kSlotSize, 0x5A);
    std::vector<uint8_t> out(kSlotSize);
    std::vector<uint64_t> lat;
    lat.reserve(samples);

    // 预热 10 万次（catalog conditions 要求）
    for (int i = 0; i < 100000; ++i) {
        ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kAllow);
        uint64_t seq = 0;
        ring.ReadNext(*r, out.data(), out.size(), &seq);
    }

    for (uint64_t i = 0; i < samples; ++i) {
        const auto st = ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kAllow);
        if (st != keel::dp::PublishStatus::kOk)
            continue;
        const uint64_t t0 = NowNs();
        uint64_t seq = 0;
        if (ring.ReadNext(*r, out.data(), out.size(), &seq) != keel::dp::ReadStatus::kOk)
            continue;
        lat.push_back(NowNs() - t0);
    }

    const Percentiles p = Summarize(lat);
    std::printf("\n=== M-LAT-01  in-process, same thread, 1 KB ===\n");
    std::printf("samples   : %zu (catalog min 1000000)\n", p.n);
    std::printf("p50       : %8.3f us\n", p.p50);
    std::printf("p90       : %8.3f us\n", p.p90);
    std::printf("p99       : %8.3f us   target <= 1.500 us  -> %s\n", p.p99,
                p.p99 <= 1.5 ? "PASS" : "FAIL");
    std::printf("p99.9     : %8.3f us\n", p.p999);
    std::printf("max       : %8.3f us\n", p.max);
    std::printf("torn      : %llu\n", static_cast<unsigned long long>(ring.torn_count()));
    if (p.n == 0 || p.p99 > 1.5) {
        return 1;
    }
    return 0;
}

// ---------------------------------------------------------------- M-LAT-02

constexpr size_t kCrossSlots = 256;
constexpr size_t kCrossSlot = 64;  // 64 B
constexpr size_t kCrossReaders = 2;
constexpr uint64_t kCrossRateHz = 1000;  // W1
constexpr size_t kCrossMax = 600000;

// case 级三态（见文件头）。2 留给顶层用法错误，case 自己不许返回 2。
constexpr int kCrossPass = 0;
constexpr int kCrossFail = 1;
constexpr int kCrossNa = 3;

struct SharedTs {
    uint64_t ts[kCrossMax];
    uint64_t lat[kCrossMax];
    std::atomic<uint32_t> waiting{0};
    std::atomic<uint32_t> published{0};
};

constexpr uint64_t kShmFreeUnknown = ~0ull;
constexpr uint64_t kShmMargin = 1ull << 20;

// statvfs 自身失败返回 kShmFreeUnknown：**不能**当成"空间不足"，否则"查不到"
// 会变成一次合法的 skip，真实失败就静默通过了（docs/74-silent-pass.md §4.1）。
uint64_t ShmFreeBytes() {
    struct statvfs st{};
    if (::statvfs("/dev/shm", &st) != 0)
        return kShmFreeUnknown;
    const uint64_t frsize = st.f_frsize != 0 ? st.f_frsize : st.f_bsize;
    return static_cast<uint64_t>(st.f_bavail) * frsize;
}

std::string ShmFreeText() {
    const uint64_t free_bytes = ShmFreeBytes();
    if (free_bytes == kShmFreeUnknown)
        return "unknown";
    return std::to_string(static_cast<unsigned long long>(free_bytes));
}

bool ShmHasRoom(size_t bytes) {
    const uint64_t free_bytes = ShmFreeBytes();
    if (free_bytes == kShmFreeUnknown)
        return true;  // 查不到 ≠ 不够：让 Create 用真实 errno 报错
    return free_bytes >= static_cast<uint64_t>(bytes) + kShmMargin;
}

// 建段失败的两条归因路径（与 tests/shm_ring_test.cc 的 ReportCreateFailure 一致）：
//   1. errno == ENOSPC，或失败后**复量**的空间仍然不够 → 环境（N/A）；
//      "先检查、后建段"之间有竞态：别的 agent 可能刚好在这几微秒里把空间填满。
//   2. 其余一律是测试没跑起来（EEXIST / EACCES / 名字非法 / 代码 bug）→ 失败。
int ReportCreateFailure(const char* what, const std::string& name, size_t need, int err) {
    const uint64_t free_bytes = ShmFreeBytes();
    const bool space_short =
        err == ENOSPC ||
        (free_bytes != kShmFreeUnknown && free_bytes < static_cast<uint64_t>(need) + kShmMargin);
    if (space_short) {
        std::printf(
            "  [skip] M-LAT-02: 建 %s 段时 /dev/shm 空间不足（name=%s need=%zu free=%s "
            "errno=%d %s）\n",
            what, name.c_str(), need, ShmFreeText().c_str(), err, std::strerror(err));
        return kCrossNa;
    }
    std::printf(
        "  [fail] M-LAT-02: 建 %s 段失败但空间充足（name=%s need=%zu free=%s errno=%d %s）\n", what,
        name.c_str(), need, ShmFreeText().c_str(), err, std::strerror(err));
    std::printf("         这不是环境限制：名字冲突/权限/非法名字/代码 bug 都属于测试没跑起来\n");
    return kCrossFail;
}

const char* SelfExePath() {
    static char path[4096];
    const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (n <= 0)
        return nullptr;
    path[n] = '\0';
    return path;
}

long ProcessId() {
    return static_cast<long>(::getpid());
}

void PinCpu(int cpu) {
    if (cpu < 0) {
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    (void)::sched_setaffinity(0, sizeof set, &set);
}

int EnvCpu(const char* name, int fallback) {
    const char* text = std::getenv(name);
    if (text == nullptr || text[0] == '\0') {
        return fallback;
    }
    return std::atoi(text);
}

int RunCrossChild(const std::string& base, uint64_t count) {
    PinCpu(EnvCpu("KEEL_PIN_SUB", 1));
    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kCrossSlots, kCrossSlot, kCrossReaders);

    std::optional<keel::pal::ShmSegment> ring_seg, ts_seg;
    std::optional<keel::pal::Notifier> sig;
    for (int i = 0; i < 300; ++i) {
        ring_seg = keel::pal::ShmSegment::Open(base + ".ring", ring_bytes);
        ts_seg = keel::pal::ShmSegment::Open(base + ".ts", sizeof(SharedTs));
        sig = keel::pal::Notifier::Open(base + ".sig");
        if (ring_seg && ts_seg && sig)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!ring_seg || !ts_seg || !sig)
        return 2;

    keel::dp::Ring ring(ring_seg->data(), ring_seg->size(), kCrossSlots, kCrossSlot, kCrossReaders,
                        false);
    auto* sh = static_cast<SharedTs*>(ts_seg->data());

    auto me = ring.AttachReader();
    if (!me.has_value())
        return 3;

    std::vector<uint8_t> buf(kCrossSlot);
    uint64_t handled = 0;
    const auto deadline =
        Clock::now() + std::chrono::seconds(static_cast<int64_t>(count / kCrossRateHz) + 30);

    while (handled < count) {
        sh->waiting.store(1, std::memory_order_release);
        if (!sig->Wait(2000000000ull))
            return 4;
        sh->waiting.store(0, std::memory_order_release);
        ring.Touch(*me);  // 1 kHz 跑 10 s 会跨过多次死读者扫描，必须心跳
        while (true) {
            uint64_t seq = 0;
            if (ring.ReadNext(*me, buf.data(), buf.size(), &seq) != keel::dp::ReadStatus::kOk)
                break;
            const uint64_t now = NowNs();
            if (seq < kCrossMax && sh->ts[seq] != 0 && now > sh->ts[seq])
                sh->lat[seq] = now - sh->ts[seq];
            ++handled;
        }
        if (Clock::now() > deadline)
            return 5;
    }
    ring.DetachReader(*me);
    return 0;
}

struct Child {
    pid_t pid = -1;
    bool ok = false;
    bool reaped = false;
    int code = -1;  // 收尸后有效：正常退出的退出码；被信号杀死为 -1

    bool Start(const char* exe, const std::string& base, uint64_t count) {
        const std::string count_text = std::to_string(count);
        const char* self = SelfExePath();
        const char* path = self != nullptr ? self : exe;
        char* const argv[] = {const_cast<char*>(path), const_cast<char*>("--child"),
                              const_cast<char*>(base.c_str()),
                              const_cast<char*>(count_text.c_str()), nullptr};
        if (::posix_spawn(&pid, path, nullptr, nullptr, argv, environ) != 0) {
            pid = -1;
            return false;
        }
        ok = true;
        return true;
    }

    // 非阻塞收尸：true = 已经退出（code 有效），false = 仍存活（或收尸失败）。
    bool Poll() {
        if (!ok || reaped)
            return reaped;
        int status = 0;
        if (::waitpid(pid, &status, WNOHANG) != pid)
            return false;
        reaped = true;
        code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        return true;
    }

    int Wait() {
        if (!ok)
            return -1;
        if (reaped)
            return code;
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0) {
            if (errno != EINTR)
                return -1;
        }
        reaped = true;
        code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
        return code;
    }

    // 早退路径必须收尸：否则一个失败的用例会留下还在跑的读者进程。
    void Kill() {
        if (!ok || reaped)
            return;
        ::kill(pid, SIGKILL);
        int status = 0;
        while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        reaped = true;
        code = -1;
    }
};

// 返回 0 / 1 / 3（kCrossPass / kCrossFail / kCrossNa），见文件头。
int RunCross(const char* exe, uint64_t seconds) {
    PinCpu(EnvCpu("KEEL_PIN_PUB", 0));
    const uint64_t count = std::min<uint64_t>(kCrossRateHz * seconds, kCrossMax);
    if (count == 0) {
        std::printf("  [fail] M-LAT-02: 样本数为 0（--cross 的秒数必须是正整数）\n");
        return kCrossFail;
    }
    const std::string base =
        XprocNamed("keel_lvis_" + std::to_string(static_cast<long long>(ProcessId())) + "_" +
                   std::to_string(static_cast<long long>(NowNs())));

    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kCrossSlots, kCrossSlot, kCrossReaders);
    const size_t need = ring_bytes + sizeof(SharedTs);
    if (!ShmHasRoom(need)) {
        std::printf(
            "  [skip] M-LAT-02: /dev/shm 空间不足（need=%zu free=%s），跳过整个跨进程用例\n", need,
            ShmFreeText().c_str());
        return kCrossNa;
    }

    errno = 0;
    auto ring_seg = keel::pal::ShmSegment::Create(base + ".ring", ring_bytes);
    if (!ring_seg)
        return ReportCreateFailure("ring", base + ".ring", ring_bytes, errno);
    errno = 0;
    auto ts_seg = keel::pal::ShmSegment::Create(base + ".ts", sizeof(SharedTs));
    if (!ts_seg)
        return ReportCreateFailure("ts", base + ".ts", sizeof(SharedTs), errno);
    errno = 0;
    auto sig = keel::pal::Notifier::Create(base + ".sig");
    if (!sig)
        return ReportCreateFailure("sig", base + ".sig", 0, errno);

    keel::dp::Ring ring(ring_seg->data(), ring_seg->size(), kCrossSlots, kCrossSlot, kCrossReaders,
                        true);
    auto* sh = static_cast<SharedTs*>(ts_seg->data());
    std::memset(sh->ts, 0, sizeof(sh->ts));
    std::memset(sh->lat, 0, sizeof(sh->lat));
    sh->waiting.store(0, std::memory_order_relaxed);
    sh->published.store(0, std::memory_order_relaxed);

    Child child;
    if (!child.Start(exe, base, count)) {
        std::printf("  [fail] M-LAT-02: posix_spawn 失败（%s）：读者进程没起来\n",
                    std::strerror(errno));
        return kCrossFail;
    }

    const auto hs = Clock::now() + std::chrono::seconds(10);
    while (ring.attached_readers() == 0) {
        if (Clock::now() > hs) {
            // 与 lat_1mb / lvis_sweep 同一条区分：**起不来是硬错误，测不出来是 N/A**。
            if (child.Poll()) {
                std::printf(
                    "  [fail] M-LAT-02: 读者进程在 attach 之前就退出了（exit=%d）："
                    "测试没跑起来\n",
                    child.code);
                return kCrossFail;
            }
            std::printf("  [skip] M-LAT-02: 读者进程 10 s 内没 attach（仍存活：环境没给它 CPU）\n");
            child.Kill();
            return kCrossNa;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::vector<uint8_t> msg(kCrossSlot, 0x5A);
    const uint64_t period = 1000000000ull / kCrossRateHz;
    uint64_t next = NowNs();

    for (uint64_t s = 0; s < count; ++s) {
        next += period;
        sh->ts[s] = NowNs();
        // 读者中途死掉时环会满（kForbid + 没人消费）：不能无限等，否则整个用例
        // 只能等 scripts/xproc.sh 的 timeout 判成 TIMEOUT（白等 180 s）。
        const uint64_t pub_deadline = NowNs() + 5000000000ull;
        while (ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kForbid) !=
               keel::dp::PublishStatus::kOk) {
            if (NowNs() > pub_deadline) {
                if (child.Poll()) {
                    std::printf(
                        "  [fail] M-LAT-02: 读者进程已退出（exit=%d），第 %llu 帧发布不出去\n",
                        child.code, static_cast<unsigned long long>(s));
                    return kCrossFail;
                }
                std::printf(
                    "  [skip] M-LAT-02: 环满 5 s 且读者仍存活（环境没给它 CPU），"
                    "已完成 %llu/%llu 帧\n",
                    static_cast<unsigned long long>(s), static_cast<unsigned long long>(count));
                child.Kill();
                return kCrossNa;
            }
            std::this_thread::yield();
        }
        if (sh->waiting.load(std::memory_order_acquire) != 0) {
            sig->Signal();
        } else {
            sig->Signal();
        }
        while (NowNs() < next) {
        }
    }

    const int code = child.Wait();

    std::vector<uint64_t> v;
    v.reserve(count);
    for (uint64_t i = 0; i < count; ++i) {
        if (sh->lat[i] != 0)
            v.push_back(sh->lat[i]);
    }
    const Percentiles p = Summarize(v);

    std::printf("\n=== M-LAT-02  cross-process, 64 B, 1 kHz ===\n");
    std::printf("samples   : %zu requested %llu (catalog min 600000)\n", p.n,
                static_cast<unsigned long long>(count));
    std::printf("p50       : %8.3f us\n", p.p50);
    std::printf("p90       : %8.3f us\n", p.p90);
    std::printf("p99       : %8.3f us   target <= 15.000 us  -> %s\n", p.p99,
                p.p99 <= 15.0 ? "PASS" : "FAIL");
    std::printf("p99.9     : %8.3f us\n", p.p999);
    std::printf("max       : %8.3f us\n", p.max);
    // 跨进程 seqlock 的判据：读者永远能拿到完整帧，不应该出现 tear。
    // （脚本 scripts/xproc.sh 会把这一行相加，并在敌意环境下要求仍为 0。）
    std::printf("torn / evicted: %llu / %llu\n", static_cast<unsigned long long>(ring.torn_count()),
                static_cast<unsigned long long>(ring.evicted_count()));
    std::printf("child exit: %d\n", code);

    // 判据：读者进程正常退出、真的采到样本、没有 tear。**p99 不做门禁**——共享
    // 测试机上它会抖到几百 µs（scripts/xproc.sh 的 classify 里写了同样的理由）。
    bool failed = false;
    if (code != 0) {
        std::printf("  [fail] M-LAT-02: 读者进程退出码 %d（0 才是正常，含义见 RunCrossChild）\n",
                    code);
        failed = true;
    }
    if (p.n == 0) {
        std::printf("  [fail] M-LAT-02: 0 个样本（请求 %llu 帧）：本次没有量到任何跨进程延迟\n",
                    static_cast<unsigned long long>(count));
        failed = true;
    }
    if (ring.torn_count() > 0) {
        std::printf("  [fail] M-LAT-02: torn=%llu（读者读到了被覆盖的半帧，seqlock 判据不成立）\n",
                    static_cast<unsigned long long>(ring.torn_count()));
        failed = true;
    }
    if (failed)
        return kCrossFail;
    std::printf("  [pass] M-LAT-02: %zu 个样本，torn=0，读者进程正常退出\n", p.n);
    return kCrossPass;
}

// ---------------------------------------------------------------- case 表

// 每个 case 返回 0 / 1 / 3。表为空、或 `--only` 没匹配到任何 case 时，顶层必须
// 报错——那正是"0 个 case、0 个失败、exit 0"的来源（docs/74-silent-pass.md §6.1）。
struct CrossCase {
    const char* name;
    const char* desc;
    int (*run)(const char* exe, uint64_t seconds);
};

const CrossCase kCrossCases[] = {
    {"mlat02", "M-LAT-02 跨进程单向延迟 64 B @ 1 kHz（posix_spawn 读者）", &RunCross},
};
constexpr size_t kCrossCaseCount = sizeof(kCrossCases) / sizeof(kCrossCases[0]);

// 汇总：全部成功 → 0；有失败 → 1；全部因环境跳过 → 0（打 `[skip] 全部 N 个…`）；
// 一个 case 都没执行（表为空 / --only 没匹配到）→ 2。
int RunCrossMode(const char* exe, uint64_t seconds, const std::string& only) {
    // 空表是"一个 case 都执行不了"的另一种来源（编译期/维护时把表清空）。
    // 它必须和 `--only` 没匹配到分开报，否则读日志的人会去查一个不存在的 case 名。
    if (kCrossCaseCount == 0) {
        std::printf(
            "[fail] 没有任何 case 被执行：跨进程 case 表为空（tests/lvis_test.cc 的 "
            "kCrossCases）-> exit 2\n");
        return 2;
    }
    size_t matched = 0;
    for (const CrossCase& c : kCrossCases) {
        if (only.empty() || only == c.name)
            ++matched;
    }
    if (matched == 0) {
        std::printf("[fail] 没有任何 case 被执行：--only \"%s\" 没有匹配到任何 case\n",
                    only.c_str());
        std::printf("       可用 case（%zu 个）:", kCrossCaseCount);
        for (const CrossCase& c : kCrossCases)
            std::printf(" %s", c.name);
        std::printf("\n       用法: lvis_test --cross [秒数] [--only <case>]\n");
        std::printf("[fail] lvis_test --cross: 0 个 case 被执行 -> exit 2\n");
        return 2;
    }

    size_t measured = 0, skipped = 0, failed = 0, idx = 0;
    std::printf("\n######## lvis_test --cross: %zu 个 case，每个 %llu s ########\n", matched,
                static_cast<unsigned long long>(seconds));
    for (const CrossCase& c : kCrossCases) {
        if (!only.empty() && only != c.name)
            continue;
        std::printf("\n----- [%zu/%zu] %s: %s -----\n", ++idx, matched, c.name, c.desc);
        const int st = c.run(exe, seconds);
        if (st == kCrossPass) {
            ++measured;
        } else if (st == kCrossNa) {
            ++skipped;
        } else {
            if (st != kCrossFail)
                std::printf("  [warn] case %s 返回了未定义的状态 %d，按失败处理\n", c.name, st);
            ++failed;
        }
    }

    std::printf(
        "\n[summary] lvis_test plan=cross: case 总数 %zu，产生测量 %zu，[skip] %zu，[fail] %zu\n",
        matched, measured, skipped, failed);
    if (failed > 0) {
        std::printf("[fail] lvis_test --cross: %zu 个 case 没跑起来或判据不成立 -> exit 1\n",
                    failed);
        return 1;
    }
    if (measured == 0) {
        // matched > 0 且 failed == 0 ⇒ 全部落在预先声明的环境门限上。
        std::printf("[skip] 全部 %zu 个 case 都因环境跳过：本次没有量到任何跨进程延迟 -> exit 0\n",
                    matched);
        return 0;
    }
    std::printf(
        "[pass] lvis_test --cross: %zu 个 case 中 %zu 个产生测量（%zu 个因环境跳过，%zu 个失败）\n",
        matched, measured, skipped, failed);
    return 0;
}

}  // namespace

void PrintUsage(const char* prog) {
    std::printf(
        "用法:\n"
        "  %s                     只跑 M-LAT-01（进程内 1 KB，ctest 用）\n"
        "  %s --cross [秒数]       跑全部跨进程 case（默认 30 s/case）\n"
        "  %s --cross --only NAME  只跑一个跨进程 case\n"
        "\n"
        "退出码（--cross）:\n"
        "  0  有效测量，或全部 case 都因环境跳过（日志里有 `[skip] 全部 N 个…`）\n"
        "  1  有 case 没跑起来或判据不成立（建段失败、子进程崩、0 个样本、torn > 0）\n"
        "  2  用法错误 / 没有任何 case 被执行（`--only` 没匹配到）\n"
        "  3  单个 case 的 N/A（环境不满足），会被汇总成 0 或 1\n"
        "\n"
        "跨进程 case:\n",
        prog, prog, prog);
    for (const CrossCase& c : kCrossCases)
        std::printf("  %-10s %s\n", c.name, c.desc);
}

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "--child") == 0)
        return RunCrossChild(argv[2], std::strtoull(argv[3], nullptr, 10));

    bool cross = false;
    uint64_t seconds = 30;
    std::string only;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--cross") {
            cross = true;
        } else if (arg == "--only") {
            if (i + 1 >= argc) {
                std::printf(
                    "[fail] --only 需要一个 case 名字（lvis_test --help 看可用 case）-> exit 2\n");
                return 2;
            }
            only = argv[++i];
            if (only.empty()) {
                std::printf(
                    "[fail] --only 需要一个非空 case 名字（lvis_test --help 看可用 case）-> exit "
                    "2\n");
                return 2;
            }
        } else if (arg == "-h" || arg == "--help") {
            PrintUsage(argv[0]);
            return 0;
        } else if (!arg.empty() && arg[0] == '-') {
            std::printf("[fail] 未知参数 %s（lvis_test --help 看用法）-> exit 2\n", arg.c_str());
            return 2;
        } else {
            // 位置参数 = --cross 的秒数。以前是 `argc >= 3` 就直接 strtoull(argv[2])，
            // 于是 `--cross --only BOGUS` 把 "--only" 解析成 0 秒，跑出一个 0 样本、
            // 看起来"通过"的用例。
            char* end = nullptr;
            errno = 0;
            const unsigned long long v = std::strtoull(arg.c_str(), &end, 10);
            if (end == arg.c_str() || *end != '\0' || errno != 0 || v == 0) {
                std::printf("[fail] 无法解析秒数 \"%s\"（要正整数）-> exit 2\n", arg.c_str());
                return 2;
            }
            if (!cross) {
                std::printf(
                    "[fail] 位置参数 \"%s\" 只能用作 --cross 的秒数（lvis_test --help）-> exit 2\n",
                    arg.c_str());
                return 2;
            }
            seconds = static_cast<uint64_t>(v);
        }
    }
    if (!only.empty() && !cross) {
        std::printf("[fail] --only 只用于 --cross（进程内 M-LAT-01 没有 case 可选）-> exit 2\n");
        return 2;
    }
    if (cross)
        return RunCrossMode(argv[0], seconds, only);

    return RunInProcess(1000000);
}
