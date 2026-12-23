// M-LAT-02 重测：跨进程 L_vis 的「模态 × 唤醒间隔 × 绑核 × 优先级」扫描。
//
// 为什么要重测而不是再跑一遍数字
// ---------------------------------------------------------------------------
// 现行判据是「1 kHz、64 B、p99 <= 15 µs」，但它没有说**读者是靠什么被叫醒的**。
// 同一个环上，读者至少可以：
//
//   spin  纯自旋：一直占着一个核轮询 latest_seq，不进内核、不睡、不上下文切换
//   sem   阻塞：sem_wait / sem_post（glibc 在无竞争时走 futex_wait / futex_wake）
//   futex 裸 futex：跳过 sem_t 的信号量语义，直接 FUTEX_WAIT / FUTEX_WAKE
//   hybrid 先旋后睡：自旋 spin_budget，没等到才睡
//   fspin  先旋后睡（裸 futex 版）
//   phase 相位锁定：按标称周期算出下一条的到达时刻，睡到 (到达 - budget/2)，
//         再自旋 budget 等它 —— 这才是严格意义上的「先睡后自旋」
//
// 这六种模态的 p99 能差两个数量级，把它们混在一个「15 µs」下面，判据既可能
// 假通过（只报自旋）也可能假失败（只报睡眠）。所以本工具把模态作为**自变量**
// 扫出来，让判据能按模态分别取值。
//
// 拓扑（fork，单写者单读者，共享内存环）
// ---------------------------------------------------------------------------
//   父进程 = 生产者：按 period 对拍（默认忙等；--pace sleep 改用绝对时刻睡眠）
//                     Publish(kForbid) 成功后 Signal()（spin 模态不发信号）
//   子进程 = 消费者：按模态等消息，ReadNext 返回 kOk 之后立刻打时间戳
//
// 每个样本记两个差值（都用 CLOCK_MONOTONIC，两个进程同源）：
//
//   lat  = t_read - ts            端到端 L_vis（含生产者的背压等待 + 环内排队）
//   wake = lat - producer_block   纯粹「发布成功 → 读者拿到」的可见/唤醒延迟
//
// 另外记录读者的资源消耗，这是和延迟同等重要的另一半判据：
//   cpu%   /proc/self/stat 的 (utime+stime) 差分 ÷ 窗口墙钟（任务书要求的口径）
//   cpuNs% 同一窗口的 CLOCK_PROCESS_CPUTIME_ID 差分（tick=10 ms 在 <1% 的组合
//          上分辨不出来，用纳秒口径交叉验证）
//   ctxt   每消息的自愿上下文切换次数（≈ 真的睡了几次）
//   sleep_fraction  有多少比例的消息是「睡醒后拿到的」，其余是自旋期间拿到的
//
// 用法
// ---------------------------------------------------------------------------
//   lvis_sweep --plan smoke     # 自检，约 10 s
//   lvis_sweep --plan quick     # CI 用，约 1 min
//   lvis_sweep --plan grid      # 主扫描：4 间隔 × 4 模态 × 3 绑核 = 48 组
//   lvis_sweep --plan budgets   # 自旋预算扫描（回答「自旋值不值」）
//   lvis_sweep --plan slack     # timer slack 0 / 1 ns 的对照（「没有 RT 权限」的价格）
//   lvis_sweep --plan noise     # 读者核上塞忙线程：尾部归因
//   lvis_sweep --plan extras    # 定时器底噪 / RT 尝试 / 长跑 / futex / 睡眠对拍
//   lvis_sweep --plan all --json out.json
//
// 三态退出约定（见 docs/48-silent-pass.md，与 lat_1mb / jit_w5 的 0/非 0 对齐）
// ---------------------------------------------------------------------------
//   0   **跑了并产生了测量**，或**环境确实不满足**：后者打印 `[skip] <原因>` 并
//       计入跳过数；如果**全部** case 都跳过，末尾会打一行
//       `[skip] 全部 N 个 case 都因环境跳过`——ctest 仍是绿的，但日志里不再有
//       "什么都没跑"却看起来像"跑过了"的歧义。
//   1   **测试没跑起来**（mmap/fork 失败、读者进程在就绪前退出、环初始化失败）或
//       **没测到东西**（一个 case 都没执行）。绝不能因为"我没跑"而报通过。
//   2   参数错误。
//
// 关键区别：**"环境确实不支持" ≠ "我以为的代码路径没被执行"**。前者可以 skip，
// 后者必须报错。以前的 `RunCase` 在读者没就绪时只 printf 一行 `[skip]` 就 return，
// 既不计数也不影响退出码，`main` 又无条件 `return 0`——于是"4 个 smoke 档一个都
// 没跑"和"4 个档全跑过了"在 ctest 里是同一个绿。
//
// 只支持 Linux：依赖 sched_setaffinity / sem_wait / futex / clock_nanosleep /
// /proc/self/*。项目本身也只支持 Linux。

#include "keel/dp/ring.h"

#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__) && defined(SYS_futex)
#include <linux/futex.h>
#define KEEL_HAVE_FUTEX 1
#else
#define KEEL_HAVE_FUTEX 0
#endif

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <new>
#include <string>
#include <thread>
#include <vector>

namespace {

// ------------------------------------------------------------------ 常量

constexpr size_t kSlots = 256;
constexpr size_t kSlotSize = 64;  // W1 载荷
constexpr size_t kMaxReaders = 2;
constexpr size_t kMaxSamples = 300000;
constexpr int kRtPriority = 80;

// ------------------------------------------------------------------ 时钟

// 全部用 CLOCK_MONOTONIC：跨进程同源，且 clock_nanosleep(TIMER_ABSTIME) 只接受
// MONOTONIC/REALTIME/BOOTTIME，不接受 MONOTONIC_RAW。用同一个钟才能把相位锁定
// 的绝对截止时间和样本时间戳放在一起算。
uint64_t NowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void SleepUntil(uint64_t deadline_ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(deadline_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(deadline_ns % 1000000000ull);
    // TIMER_ABSTIME：不累积相对睡眠的误差；被信号打断就当作已到期。
    clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, nullptr);
}

void SleepNs(uint64_t ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(ns % 1000000000ull);
    nanosleep(&ts, nullptr);
}

// ------------------------------------------------------------------ futex

#if KEEL_HAVE_FUTEX
int FutexWait(std::atomic<uint32_t>* word, uint32_t expected) {
    return static_cast<int>(::syscall(SYS_futex, reinterpret_cast<long>(word),
                                      static_cast<long>(FUTEX_WAIT), static_cast<long>(expected),
                                      0L, 0L, 0L));
}
int FutexWake(std::atomic<uint32_t>* word) {
    return static_cast<int>(::syscall(SYS_futex, reinterpret_cast<long>(word),
                                      static_cast<long>(FUTEX_WAKE), 1L, 0L, 0L, 0L));
}
#endif

// ------------------------------------------------------------------ 进程自身统计

uint64_t ProcCpuNs() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
        return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// /proc/self/stat 的 utime+stime（tick，CLK_TCK 通常是 100 → 10 ms 分辨率）。
// comm 里可能有空格和右括号，所以从最后一个 ')' 之后开始解析。
// 字段顺序：state ppid pgrp session tty_nr tpgid flags minflt cminflt majflt cmajflt
//           utime stime ...
uint64_t ProcCpuTicks() {
    FILE* f = std::fopen("/proc/self/stat", "r");
    if (f == nullptr)
        return 0;
    char buf[4096];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    char* p = std::strrchr(buf, ')');
    if (p == nullptr)
        return 0;
    ++p;  // 跳过 ')'
    // 跳过 state / ppid / pgrp / session / tty_nr / tpgid / flags / minflt /
    // cminflt / majflt / cmajflt 共 11 个字段，第 12、13 个就是 utime、stime。
    // 不用 sscanf：`%*lu` 这种「抑制赋值 + 长度修饰」会触发 -Wformat。
    for (int skip = 0; skip < 11; ++skip) {
        while (*p == ' ')
            ++p;
        while (*p != ' ' && *p != '\0')
            ++p;
    }
    while (*p == ' ')
        ++p;
    char* end = nullptr;
    const unsigned long long utime = std::strtoull(p, &end, 10);
    if (end == p)
        return 0;
    const unsigned long long stime = std::strtoull(end, nullptr, 10);
    return static_cast<uint64_t>(utime) + static_cast<uint64_t>(stime);
}

// 自愿上下文切换次数 ≈ 读者真正睡着的次数。
uint64_t CtxSwitches() {
    FILE* f = std::fopen("/proc/self/status", "r");
    if (f == nullptr)
        return 0;
    char line[512];
    uint64_t v = 0;
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::strncmp(line, "voluntary_ctxt_switches:", 24) == 0) {
            v = std::strtoull(line + 24, nullptr, 10);
            break;
        }
    }
    std::fclose(f);
    return v;
}

std::string ReadFileTrim(const char* path) {
    FILE* f = std::fopen(path, "r");
    if (f == nullptr)
        return "-";
    char buf[512];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' '))
        s.pop_back();
    return s;
}

double LoadAvg1() {
    double v = 0;
    if (std::sscanf(ReadFileTrim("/proc/loadavg").c_str(), "%lf", &v) != 1)
        return 0;
    return v;
}

// /proc/pressure/cpu 的 some avg10（PSI 不可用时返回 -1）。
double CpuPressure10() {
    const std::string s = ReadFileTrim("/proc/pressure/cpu");
    double v = -1;
    if (std::sscanf(s.c_str(), "some avg10=%lf", &v) != 1)
        return -1;
    return v;
}

// /proc/stat 首行的 steal（tick）。KVM 上它表示宿主没把这个 vCPU 给客户机。
uint64_t StealTicks() {
    FILE* f = std::fopen("/proc/stat", "r");
    if (f == nullptr)
        return 0;
    char line[512];
    unsigned long long v[10] = {0};
    uint64_t steal = 0;
    if (std::fgets(line, sizeof(line), f) != nullptr &&
        std::sscanf(line, "cpu %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0], &v[1],
                    &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]) >= 8) {
        steal = v[7];  // user nice system idle iowait irq softirq steal
    }
    std::fclose(f);
    return steal;
}

double UptimeS() {
    FILE* f = std::fopen("/proc/uptime", "r");
    if (f == nullptr)
        return 0;
    double v = 0;
    if (std::fscanf(f, "%lf", &v) != 1)
        v = 0;
    std::fclose(f);
    return v;
}

int NumCpus() {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

int PinToCpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set);
}

// 返回 0 表示成功，否则 errno。非 root 且 RLIMIT_RTPRIO=0 时是 EPERM。
int TryRealtime() {
    struct sched_param sp{};
    sp.sched_priority = kRtPriority;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
        return errno;
    return 0;
}

// ------------------------------------------------------------------ 参数

// /proc/self/timerslack_ns 的初值。PR_SET_TIMERSLACK 是**进程级**属性、且会被
// fork 继承，所以每个 case 都必须显式恢复，否则前一个 case 调过的值会泄漏到后面
// （第一版就踩了这个坑：一次 ts1 之后，后续所有 case 都悄悄变成了 slack=1）。
uint64_t g_orig_timerslack = 50000;

uint64_t ReadTimerslack() {
    FILE* f = std::fopen("/proc/self/timerslack_ns", "r");
    if (f == nullptr)
        return 50000;
    unsigned long long v = 0;
    if (std::fscanf(f, "%llu", &v) != 1)
        v = 50000;
    std::fclose(f);
    return v == 0 ? 1 : static_cast<uint64_t>(v);
}

// 显式设置本进程的 slack（fork 后子进程继承）。
void ApplyTimerslack(uint64_t want_ns) {
    const uint64_t v = want_ns != 0 ? want_ns : g_orig_timerslack;
    prctl(PR_SET_TIMERSLACK, v);
}

enum class Mode { kSpin, kSem, kFutex, kHybrid, kFutexSpin, kPhase };
enum class Pin { kNone, kSame, kDiff };
enum class Pace { kBusy, kSleep };

const char* ModeName(Mode m) {
    switch (m) {
        case Mode::kSpin:
            return "spin";
        case Mode::kSem:
            return "sem";
        case Mode::kFutex:
            return "futex";
        case Mode::kHybrid:
            return "hybrid";
        case Mode::kFutexSpin:
            return "fspin";
        case Mode::kPhase:
            return "phase";
    }
    return "?";
}

const char* PinName(Pin p) {
    switch (p) {
        case Pin::kNone:
            return "none";
        case Pin::kSame:
            return "same";
        case Pin::kDiff:
            return "diff";
    }
    return "?";
}

std::string PeriodName(uint64_t ns) {
    char b[32];
    if (ns % 1000000 == 0)
        std::snprintf(b, sizeof(b), "%llums", static_cast<unsigned long long>(ns / 1000000));
    else
        std::snprintf(b, sizeof(b), "%lluus", static_cast<unsigned long long>(ns / 1000));
    return std::string(b);
}

bool UsesFutex(Mode m) {
    return m == Mode::kFutex || m == Mode::kFutexSpin;
}

bool SleepsAtAll(Mode m) {
    return m != Mode::kSpin;
}

struct Config {
    uint64_t period_ns = 1000000;
    uint64_t samples = 4000;
    uint64_t warmup = 200;
    Mode mode = Mode::kSpin;
    Pin pin = Pin::kDiff;
    Pace pace = Pace::kBusy;
    bool rt = false;
    uint64_t spin_budget_ns = 50000;  // hybrid / fspin / phase 的自旋预算
    uint64_t timerslack_ns = 0;       // 非 0 时调 prctl(PR_SET_TIMERSLACK)（只影响定时器睡眠）
    int noise_threads = 0;            // 额外占住读者那个核的忙线程数（尾延迟实验）
    int cpu_pub = 4;
    int cpu_read = 5;
    const char* tag = "";
};

// ------------------------------------------------------------------ 共享区

struct alignas(64) Shared {
    // 两个唤醒原语都放在共享段：sem 给 sem 模态，futex_word 给裸 futex 模态。
    alignas(64) sem_t sem;
    alignas(64) std::atomic<uint32_t> futex_word{0};

    std::atomic<uint32_t> reader_ready{0};
    std::atomic<uint32_t> stop{0};
    std::atomic<uint64_t> total{0};
    std::atomic<uint64_t> handled{0};
    std::atomic<uint64_t> torn{0};
    std::atomic<int32_t> reader_exit{0};
    std::atomic<int32_t> rt_errno{0};
    std::atomic<int32_t> mlock_errno{0};
    std::atomic<uint64_t> rd_wall_ns{0};
    std::atomic<uint64_t> rd_cpu_ns{0};
    std::atomic<uint64_t> rd_cpu_ticks{0};
    std::atomic<uint64_t> rd_ctxsw{0};
    std::atomic<uint64_t> rd_migrations{0};
    std::atomic<uint64_t> rd_spin_hits{0};
    std::atomic<uint64_t> rd_sleep_hits{0};
    std::atomic<int32_t> slack_errno{0};
    std::atomic<int32_t> slack_applied{0};

    alignas(64) uint64_t ts[kMaxSamples];  // 生产者：Publish 之前的时间戳
    uint64_t lat[kMaxSamples];             // 消费者：t_read - ts
    uint32_t pub_block_ns[kMaxSamples];    // 生产者：卡在 Publish 里的时间
    uint8_t done[kMaxSamples];             // 消费者：该样本是否已处理
};

// 把整段预缺页挪到计时区间之外。MAP_SHARED 在 fork 后是两个进程的同一份物理
// 页，所以只在 fork 之前写一遍就够（父进程写，子进程的 PTE 直接继承）。
void PreTouchBytes(void* p, size_t bytes) {
    auto* q = static_cast<volatile uint8_t*>(p);
    for (size_t off = 0; off < bytes; off += 4096)
        q[off] = static_cast<uint8_t>(off);
}

// ------------------------------------------------------------------ 统计

struct Summary {
    size_t n = 0;
    double p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0;
    double frac_gt_10us = 0, frac_gt_100us = 0, frac_gt_1ms = 0;
};

double PctOf(const std::vector<uint64_t>& sorted, double q) {
    if (sorted.empty())
        return 0;
    const size_t i = static_cast<size_t>(q * static_cast<double>(sorted.size() - 1));
    return static_cast<double>(sorted[i]) / 1000.0;  // ns -> µs
}

Summary Summarize(std::vector<uint64_t> v) {
    Summary s;
    s.n = v.size();
    if (v.empty())
        return s;
    size_t over10 = 0, over100 = 0, over1ms = 0;
    for (uint64_t x : v) {
        if (x > 10000)
            ++over10;
        if (x > 100000)
            ++over100;
        if (x > 1000000)
            ++over1ms;
    }
    std::sort(v.begin(), v.end());
    s.p50 = PctOf(v, 0.50);
    s.p90 = PctOf(v, 0.90);
    s.p99 = PctOf(v, 0.99);
    s.p999 = PctOf(v, 0.999);
    s.max = static_cast<double>(v.back()) / 1000.0;
    s.frac_gt_10us = static_cast<double>(over10) / static_cast<double>(v.size());
    s.frac_gt_100us = static_cast<double>(over100) / static_cast<double>(v.size());
    s.frac_gt_1ms = static_cast<double>(over1ms) / static_cast<double>(v.size());
    return s;
}

// ------------------------------------------------------------------ 一行结果

struct Result {
    std::string label;
    Mode mode = Mode::kSpin;
    Pin pin = Pin::kNone;
    Pace pace = Pace::kBusy;
    bool rt = false;
    uint64_t period_ns = 0;
    uint64_t requested = 0;
    uint64_t handled = 0;
    uint64_t overruns = 0;
    uint64_t torn = 0;
    uint64_t evicted = 0;
    uint64_t migrations = 0;
    uint64_t ctx_total = 0;
    uint64_t sleep_hits = 0;
    uint64_t spin_hits = 0;
    Summary lat;
    Summary wake;
    double pub_block_p50_us = 0;
    double pub_block_p99_us = 0;
    double reader_cpu_pct = 0;     // /proc/self/stat 口径（主口径）
    double reader_cpu_ns_pct = 0;  // CLOCK_PROCESS_CPUTIME_ID 口径（交叉验证）
    double reader_cpu_ms = 0;
    double pub_cpu_pct = 0;
    double ctx_per_msg = 0;
    double sleep_fraction = 0;
    double achieved_hz = 0;
    double wall_s = 0;
    double load1_before = 0;
    double load1_after = 0;
    double psi_cpu = 0;
    double uptime_s = 0;
    uint64_t steal_delta = 0;
    int rt_errno_child = 0;
    int rt_errno_parent = 0;
    int mlock_errno = 0;
    int slack_applied = 0;
    int slack_errno = 0;
    uint64_t timerslack_ns = 0;
    int noise_threads = 0;
    int child_code = 0;
};

std::vector<Result> g_results;

// 三态计数（见文件头）。每个 RunCase 进来先 ++g_cases_total，退出前要么 push 一个
// Result（跑了），要么记一次 skip/fail。main 末尾据此决定退出码和结论行。
int g_cases_total = 0;
int g_cases_skipped = 0;
int g_cases_failed = 0;
std::vector<std::string> g_case_notes;  // 跳过/失败的明细行（含 [skip] / [fail] 前缀）

void PrintHeader() {
    std::printf("%-30s %8s %8s %8s %9s %10s %9s %8s %7s %8s %8s %6s %5s\n", "case", "n", "p50",
                "p99", "p99.9", "max", "wake50", "wake99", "cpu%", "ctxt", "hz", "ovr", "torn");
    std::printf("%-30s %8s %8s %8s %9s %10s %9s %8s %7s %8s %8s %6s %5s\n",
                "------------------------------", "--------", "--------", "--------", "---------",
                "----------", "---------", "--------", "-------", "--------", "--------", "------",
                "-----");
    std::fflush(stdout);
}

void PrintResult(const Result& r) {
    std::printf("%-30s %8llu %8.2f %8.2f %9.2f %10.2f %9.2f %8.2f %7.1f %8.3f %8.0f %6llu %5llu\n",
                r.label.c_str(), static_cast<unsigned long long>(r.lat.n), r.lat.p50, r.lat.p99,
                r.lat.p999, r.lat.max, r.wake.p50, r.wake.p99, r.reader_cpu_pct, r.ctx_per_msg,
                r.achieved_hz, static_cast<unsigned long long>(r.overruns),
                static_cast<unsigned long long>(r.torn));
    if (r.child_code != 0 || r.torn != 0 || r.overruns != 0) {
        std::printf(
            "%-30s   [flags] child=%d torn=%llu ovr=%llu evicted=%llu sleep=%.3f rt=%d/%d\n", "",
            r.child_code, static_cast<unsigned long long>(r.torn),
            static_cast<unsigned long long>(r.overruns), static_cast<unsigned long long>(r.evicted),
            r.sleep_fraction, r.rt_errno_child, r.rt_errno_parent);
    }
    std::fflush(stdout);
}

void JsonEscape(const std::string& in, std::string* out) {
    for (char c : in) {
        if (c == '"' || c == '\\')
            out->push_back('\\');
        out->push_back(c);
    }
}

void WriteJson(const std::string& path) {
    if (path.empty())
        return;
    FILE* f = std::fopen(path.c_str(), "w");
    if (f == nullptr) {
        std::printf("cannot write %s: %s\n", path.c_str(), std::strerror(errno));
        return;
    }
    std::fprintf(f, "[\n");
    for (size_t i = 0; i < g_results.size(); ++i) {
        const Result& r = g_results[i];
        std::string label;
        JsonEscape(r.label, &label);
        std::fprintf(
            f,
            "  {\"label\": \"%s\", \"mode\": \"%s\", \"pin\": \"%s\", \"pace\": \"%s\", "
            "\"rt\": %s, \"period_ns\": %llu, \"requested\": %llu, \"handled\": %llu, "
            "\"n\": %llu, \"overruns\": %llu, \"torn\": %llu, \"evicted\": %llu, "
            "\"migrations\": %llu, \"ctx_total\": %llu, "
            "\"p50_us\": %.3f, \"p90_us\": %.3f, \"p99_us\": %.3f, \"p999_us\": %.3f, "
            "\"max_us\": %.3f, \"frac_gt_10us\": %.5f, \"frac_gt_100us\": %.5f, "
            "\"frac_gt_1ms\": %.5f, "
            "\"wake_p50_us\": %.3f, \"wake_p99_us\": %.3f, \"wake_p999_us\": %.3f, "
            "\"wake_max_us\": %.3f, \"wake_frac_gt_100us\": %.5f, \"wake_frac_gt_1ms\": %.5f, "
            "\"pub_block_p50_us\": %.3f, \"pub_block_p99_us\": %.3f, "
            "\"reader_cpu_pct\": %.2f, \"reader_cpu_ns_pct\": %.2f, \"reader_cpu_ms\": %.2f, "
            "\"pub_cpu_pct\": %.2f, \"ctx_per_msg\": %.4f, \"sleep_fraction\": %.4f, "
            "\"spin_hits\": %llu, \"sleep_hits\": %llu, \"achieved_hz\": %.1f, \"wall_s\": %.3f, "
            "\"load1_before\": %.2f, \"load1_after\": %.2f, \"psi_cpu\": %.2f, "
            "\"uptime_s\": %.1f, \"steal_delta\": %llu, "
            "\"rt_errno_child\": %d, \"rt_errno_parent\": %d, \"mlock_errno\": %d, "
            "\"timerslack_ns\": %llu, \"slack_applied\": %d, \"slack_errno\": %d, "
            "\"noise_threads\": %d, "
            "\"child_code\": %d}%s\n",
            label.c_str(), ModeName(r.mode), PinName(r.pin),
            r.pace == Pace::kBusy ? "busy" : "sleep", r.rt ? "true" : "false",
            static_cast<unsigned long long>(r.period_ns),
            static_cast<unsigned long long>(r.requested),
            static_cast<unsigned long long>(r.handled), static_cast<unsigned long long>(r.lat.n),
            static_cast<unsigned long long>(r.overruns), static_cast<unsigned long long>(r.torn),
            static_cast<unsigned long long>(r.evicted),
            static_cast<unsigned long long>(r.migrations),
            static_cast<unsigned long long>(r.ctx_total), r.lat.p50, r.lat.p90, r.lat.p99,
            r.lat.p999, r.lat.max, r.lat.frac_gt_10us, r.lat.frac_gt_100us, r.lat.frac_gt_1ms,
            r.wake.p50, r.wake.p99, r.wake.p999, r.wake.max, r.wake.frac_gt_100us,
            r.wake.frac_gt_1ms, r.pub_block_p50_us, r.pub_block_p99_us, r.reader_cpu_pct,
            r.reader_cpu_ns_pct, r.reader_cpu_ms, r.pub_cpu_pct, r.ctx_per_msg, r.sleep_fraction,
            static_cast<unsigned long long>(r.spin_hits),
            static_cast<unsigned long long>(r.sleep_hits), r.achieved_hz, r.wall_s, r.load1_before,
            r.load1_after, r.psi_cpu, r.uptime_s, static_cast<unsigned long long>(r.steal_delta),
            r.rt_errno_child, r.rt_errno_parent, r.mlock_errno,
            static_cast<unsigned long long>(r.timerslack_ns), r.slack_applied, r.slack_errno,
            r.noise_threads, r.child_code, i + 1 == g_results.size() ? "" : ",");
    }
    std::fprintf(f, "]\n");
    std::fclose(f);
    std::printf("\njson written: %s (%zu cases)\n", path.c_str(), g_results.size());
}

// ------------------------------------------------------------------ 消费者

std::atomic<int> g_sigusr1_hits{0};

void OnSigUsr1(int) {
    g_sigusr1_hits.fetch_add(1, std::memory_order_relaxed);
}

void InstallSigUsr1() {
    struct sigaction sa{};
    sa.sa_handler = OnSigUsr1;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;  // 不加 SA_RESTART：要让 sem_wait / futex 返回 EINTR
    sigaction(SIGUSR1, &sa, nullptr);
}

// 消费者主循环。返回进程退出码：0 正常，非 0 表示失败。
int RunReader(const Config& cfg, Shared* sh, void* ring_mem, size_t ring_bytes) {
    if (cfg.pin != Pin::kNone && PinToCpu(cfg.cpu_read) != 0)
        return 10;
    if (cfg.rt)
        sh->rt_errno.store(TryRealtime(), std::memory_order_relaxed);

    // timer slack：clock_nanosleep 的 hrtimer 默认带 current->timer_slack_ns（50 µs）
    // 的松弛量，而且内核只对 **RT 任务**把 slack 清成 0。没有 RT 权限的普通任务
    // 因此天然付出最多 50 µs 的额外唤醒延迟。这里把它压到 1 ns 作为对照。
    if (cfg.timerslack_ns != 0) {
        if (prctl(PR_SET_TIMERSLACK, cfg.timerslack_ns) != 0)
            sh->slack_errno.store(errno, std::memory_order_relaxed);
        else
            sh->slack_applied.store(1, std::memory_order_relaxed);
    }

    // catalog 的 conditions 里有 mlockall：这里只探测权限，不真锁（真锁住会改变
    // 页的驻留行为，把「域无关」的对照也一起改掉）。
    if (mlockall(MCL_CURRENT) == 0)
        munlockall();
    else
        sh->mlock_errno.store(errno, std::memory_order_relaxed);

    InstallSigUsr1();
    alarm(180);  // 看门狗：任何卡死 180 s 后由 SIGALRM 杀掉

    keel::dp::Ring ring(ring_mem, ring_bytes, kSlots, kSlotSize, kMaxReaders, false);
    if (!ring.initialized())
        return 11;
    auto me_opt = ring.AttachReader();
    if (!me_opt.has_value())
        return 12;
    const uint32_t me = *me_opt;

    const uint64_t total = sh->total.load(std::memory_order_acquire);
    std::vector<uint8_t> buf(kSlotSize);
    uint64_t handled = 0;
    uint64_t last_ts = 0;  // 最近一帧的生产者时间戳（相位锁定用）
    uint64_t spin_hits = 0;
    uint64_t sleep_hits = 0;
    uint64_t migrations = 0;
    uint64_t empty_polls = 0;
    uint8_t last_cpu = 255;
    bool armed_sleep = false;  // 上一次拿消息之前是否进过内核睡眠

    // 告诉生产者「可以开始了」——必须在 attach 之后、生产者发布之前。
    sh->reader_ready.store(1, std::memory_order_release);

    const uint64_t wall0 = NowNs();
    const uint64_t cpu0 = ProcCpuNs();
    const uint64_t ticks0 = ProcCpuTicks();
    const uint64_t ctx0 = CtxSwitches();

    // 处理当前环里所有可读的消息；返回处理条数。
    auto drain = [&]() -> uint64_t {
        uint64_t got = 0;
        uint64_t seq = 0;
        while (handled < total &&
               ring.ReadNext(me, buf.data(), buf.size(), &seq) == keel::dp::ReadStatus::kOk) {
            const uint64_t now = NowNs();
            const uint8_t cpu = static_cast<uint8_t>(sched_getcpu());
            if (seq < kMaxSamples) {
                sh->lat[seq] = now - sh->ts[seq];
                sh->done[seq] = 1;
                last_ts = sh->ts[seq];
            }
            if (cpu != last_cpu) {
                if (last_cpu != 255)
                    ++migrations;
                last_cpu = cpu;
            }
            ++handled;
            ++got;
        }
        if (got > 0) {
            if (armed_sleep)
                sleep_hits += got;
            else
                spin_hits += got;
            armed_sleep = false;
            // 保活：租约 100 ms，超了会被写者驱逐，水位就会漏掉本读者。Touch 只写
            // 自己那一行 cache line，无锁、不跨核。
            ring.Touch(me);
        }
        return got;
    };

    // sem 舌阻塞等一次。返回 false 表示该退出。
    auto wait_sem = [&]() -> bool {
        armed_sleep = true;
        const int rc = sem_wait(&sh->sem);
        if (rc != 0 && errno == EINTR)
            return sh->stop.load(std::memory_order_relaxed) == 0;
        return true;
    };

    // 裸 futex 阻塞等一次（没有信号量语义，也就没有 glibc 的原子计数）。
    auto wait_futex = [&]() -> bool {
        armed_sleep = true;
#if KEEL_HAVE_FUTEX
        const uint32_t v = sh->futex_word.load(std::memory_order_acquire);
        const int rc = FutexWait(&sh->futex_word, v);
        if (rc != 0 && errno == EINTR)
            return sh->stop.load(std::memory_order_relaxed) == 0;
#else
        SleepNs(cfg.period_ns);
#endif
        return true;
    };

    auto wait_any = [&]() -> bool { return UsesFutex(cfg.mode) ? wait_futex() : wait_sem(); };

    // hybrid / fspin：先自旋 spin_budget，再安全地转入睡眠。
    auto spin_then_sleep = [&]() -> bool {
        const uint64_t spin0 = NowNs();
        while (NowNs() - spin0 < cfg.spin_budget_ns) {
            if (drain() > 0)
                return true;
            if (sh->stop.load(std::memory_order_relaxed) != 0)
                return false;
        }
        // 安全顺序：排空令牌 → 再看一次环 → 才睡。反过来会丢唤醒。
        if (!UsesFutex(cfg.mode)) {
            while (sem_trywait(&sh->sem) == 0) {
            }
        }
        if (drain() > 0)
            return true;
        return wait_any();
    };

    while (handled < total && sh->stop.load(std::memory_order_relaxed) == 0) {
        switch (cfg.mode) {
            case Mode::kSpin:
                // 空转时每 8192 次轮询打一次心跳（租约 100 ms，不能更稀）。
                if (drain() == 0 && (++empty_polls & 8191u) == 0)
                    ring.Touch(me);
                break;

            case Mode::kSem:
                if (drain() == 0 && !wait_sem())
                    goto done;
                break;

            case Mode::kFutex:
                if (drain() == 0 && !wait_futex())
                    goto done;
                break;

            case Mode::kHybrid:
            case Mode::kFutexSpin:
                if (!spin_then_sleep())
                    goto done;
                break;

            case Mode::kPhase: {
                if (drain() > 0)
                    break;
                // 相位锁定必须有上一帧的时间戳；第一帧只能阻塞。
                if (handled == 0) {
                    if (!wait_any())
                        goto done;
                    break;
                }
                // last_ts 是生产者写的时间戳，两个进程同一个 CLOCK_MONOTONIC。
                const uint64_t half = cfg.spin_budget_ns / 2;
                const uint64_t target = last_ts + cfg.period_ns;
                const uint64_t spin_start = target > half ? target - half : 0;
                const uint64_t now = NowNs();
                if (spin_start > now) {
                    armed_sleep = true;
                    SleepUntil(spin_start);
                }
                const uint64_t spin_end = target + half;
                bool got = false;
                while (NowNs() < spin_end) {
                    if (drain() > 0) {
                        got = true;
                        break;
                    }
                    if (sh->stop.load(std::memory_order_relaxed) != 0)
                        break;
                }
                if (got)
                    break;
                // 窗口内没来：说明这一轮没跟上（或生产者慢了），退回阻塞等。
                if (!UsesFutex(cfg.mode)) {
                    while (sem_trywait(&sh->sem) == 0) {
                    }
                }
                if (drain() > 0)
                    break;
                if (!wait_any())
                    goto done;
                break;
            }
        }
    }

done:
    sh->handled.store(handled, std::memory_order_relaxed);
    sh->rd_spin_hits.store(spin_hits, std::memory_order_relaxed);
    sh->rd_sleep_hits.store(sleep_hits, std::memory_order_relaxed);
    sh->rd_wall_ns.store(NowNs() - wall0, std::memory_order_relaxed);
    sh->rd_cpu_ns.store(ProcCpuNs() - cpu0, std::memory_order_relaxed);
    sh->rd_cpu_ticks.store(ProcCpuTicks() - ticks0, std::memory_order_relaxed);
    sh->rd_ctxsw.store(CtxSwitches() - ctx0, std::memory_order_relaxed);
    sh->rd_migrations.store(migrations, std::memory_order_relaxed);
    ring.DetachReader(me);
    alarm(0);
    return 0;
}

// ------------------------------------------------------------------ 生产者

void Signal(const Config& cfg, Shared* sh) {
    if (!SleepsAtAll(cfg.mode))
        return;  // 纯自旋读者不看任何信号
    if (UsesFutex(cfg.mode)) {
        sh->futex_word.fetch_add(1, std::memory_order_release);
#if KEEL_HAVE_FUTEX
        FutexWake(&sh->futex_word);
#endif
    } else {
        sem_post(&sh->sem);
    }
}

int PublishWait(keel::dp::Ring* ring, const uint8_t* msg, uint64_t deadline_ns,
                uint64_t* blocked_ns) {
    const uint64_t t0 = NowNs();
    for (;;) {
        const keel::dp::PublishStatus st =
            ring->Publish(msg, kSlotSize, keel::dp::Overwrite::kForbid);
        if (st == keel::dp::PublishStatus::kOk) {
            *blocked_ns = NowNs() - t0;
            return 0;
        }
        if (NowNs() > deadline_ns)
            return 1;
        std::this_thread::yield();
    }
}

/// 表格里的 case 名：模态/绑核/周期[/对拍][/噪声][/slack][/RT][/自旋预算][/tag]。
///
/// 单独抽出来是因为"读者没起来"的分支要在**还没算出任何结果**的时候就把名字打
/// 出来——那时 r.label 还没拼好。名字进 `[skip]` / `[fail]` 行，才能 grep 到是
/// 哪一个组合没跑。
std::string CaseLabel(const Config& cfg) {
    std::string label =
        std::string(ModeName(cfg.mode)) + "/" + PinName(cfg.pin) + "/" + PeriodName(cfg.period_ns);
    if (cfg.pace == Pace::kSleep)
        label += "/psleep";
    if (cfg.noise_threads > 0)
        label += "/noise" + std::to_string(cfg.noise_threads);
    if (cfg.timerslack_ns != 0)
        label += "/ts" + std::to_string(cfg.timerslack_ns);
    if (cfg.rt)
        label += "/fifo";
    if (cfg.mode == Mode::kHybrid || cfg.mode == Mode::kFutexSpin || cfg.mode == Mode::kPhase)
        label += "/b" + std::to_string(cfg.spin_budget_ns / 1000);
    if (cfg.tag[0] != '\0')
        label += std::string("/") + cfg.tag;
    return label;
}

// 跑一个组合：fork 出消费者，自己在父进程里当生产者。
void RunCase(const Config& cfg_in) {
    Config cfg = cfg_in;
    if (cfg.pin == Pin::kSame)
        cfg.cpu_read = cfg.cpu_pub;  // 同核：两个进程钉在同一个 CPU 上

    ++g_cases_total;

    Result r;
    r.mode = cfg.mode;
    r.pin = cfg.pin;
    r.pace = cfg.pace;
    r.rt = cfg.rt;
    r.period_ns = cfg.period_ns;
    r.requested = cfg.samples;

    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kMaxReaders);
    void* ring_mem =
        mmap(nullptr, ring_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    Shared* sh = static_cast<Shared*>(
        mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    if (ring_mem == MAP_FAILED || sh == MAP_FAILED) {
        std::printf("[fail] lvis_sweep: mmap 失败: %s（测试没跑起来）\n", std::strerror(errno));
        std::exit(1);
    }
    new (sh) Shared();
    sem_init(&sh->sem, 1, 0);

    keel::dp::Ring ring(ring_mem, ring_bytes, kSlots, kSlotSize, kMaxReaders, true);
    if (!ring.initialized()) {
        std::printf("[fail] lvis_sweep: 环初始化失败（测试没跑起来）\n");
        std::exit(1);
    }

    const uint64_t total = cfg.warmup + cfg.samples;
    if (total > kMaxSamples) {
        std::printf("[fail] lvis_sweep: 样本数超上限 %llu > %zu（用例表写错了）\n",
                    static_cast<unsigned long long>(total), kMaxSamples);
        std::exit(1);
    }
    sh->total.store(total, std::memory_order_relaxed);

    // 预缺页放在 fork 之前：MAP_SHARED 是同一份物理页，父子共享 PTE。
    PreTouchBytes(sh, sizeof(Shared));

    if (cfg.pin != Pin::kNone)
        PinToCpu(cfg.cpu_pub);
    // 每个 case 都显式设一遍（含「恢复默认」）：生产者若用 sleep 对拍，它的 slack
    // 会直接变成到达时刻的抖动，从而决定相位锁定需要多宽的自旋窗。
    ApplyTimerslack(cfg.timerslack_ns);

    const double load_before = LoadAvg1();
    const double uptime = UptimeS();
    const double psi = CpuPressure10();
    const uint64_t steal0 = StealTicks();
    const uint64_t wall_t0 = NowNs();

    const pid_t child = fork();
    if (child == 0) {
        const int rc = RunReader(cfg, sh, ring_mem, ring_bytes);
        _exit(rc);
    }
    if (child < 0) {
        std::printf("[fail] lvis_sweep: fork 失败: %s（测试没跑起来）\n", std::strerror(errno));
        std::exit(1);
    }

    int rt_parent_errno = 0;
    if (cfg.rt)
        rt_parent_errno = TryRealtime();

    // 等消费者挂上（子进程 attach 完才置位）。
    bool ready = false;
    for (int i = 0; i < 500; ++i) {
        if (sh->reader_ready.load(std::memory_order_acquire) != 0) {
            ready = true;
            break;
        }
        SleepNs(1000000);
    }
    if (!ready) {
        // "读者没就绪"有两种完全不同的原因，必须分开对待（见文件头的三态约定）：
        //   - 子进程**已经退出**（rc != 0）→ 它没能 attach / 环没初始化 / 绑核失败
        //     → **测试没跑起来**，计数成 fail，退出码非 0；
        //   - 子进程还活着但 500 ms 没等到 CPU → 环境没给时间片 → 合法 `[skip]`。
        // 以前两种都只打一行 `[skip]` 就 return，于是"一个都没跑"永远是绿的。
        const std::string label = CaseLabel(cfg);
        int status = 0;
        const pid_t got = waitpid(child, &status, WNOHANG);
        if (got == child) {
            const int rc = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
            std::printf("%-30s  [fail] 读者进程在就绪前退出 rc=%d（测试没跑起来）\n", label.c_str(),
                        rc);
            std::printf(
                "  [fail] 退出码含义见 RunReader：10=绑核失败 11=环初始化失败 "
                "12=AttachReader 失败\n");
            ++g_cases_failed;
            g_case_notes.push_back(label +
                                   "：[fail] 读者进程在就绪前退出 rc=" + std::to_string(rc));
            return;
        }
        kill(child, SIGKILL);
        int st = 0;
        waitpid(child, &st, 0);
        std::printf("%-30s  [skip] 读者 500 ms 内没就绪（子进程仍存活：环境没给它 CPU）\n",
                    label.c_str());
        ++g_cases_skipped;
        g_case_notes.push_back(label + "：[skip] 读者 500 ms 内没就绪（环境没给它 CPU）");
        return;
    }
    SleepNs(20000000);  // 20 ms 让子进程真正进入循环（CPU 口径的窗口要对齐）

    // 尾延迟实验：往**读者那个核**上再塞 N 个忙线程，看 p50 与 p99.9 各自怎么动。
    // 这是「p99 是调度器属性还是中间件属性」的判据：如果 p50 不动而 p99.9 涨 10×，
    // 那么尾部属于调度器，不属于环。
    std::atomic<uint32_t> noise_stop{0};
    std::vector<std::thread> noise;
    for (int i = 0; i < cfg.noise_threads; ++i) {
        noise.emplace_back([&noise_stop, cpu = cfg.cpu_read]() {
            cpu_set_t set;
            CPU_ZERO(&set);
            CPU_SET(cpu, &set);
            sched_setaffinity(0, sizeof(set), &set);
            volatile uint64_t x = 1;
            while (noise_stop.load(std::memory_order_relaxed) == 0)
                x = x * 6364136223846793005ull + 1442695040888963407ull;
        });
    }

    std::vector<uint8_t> msg(kSlotSize, 0x5A);
    const uint64_t wall_cap =
        std::min<uint64_t>(cfg.period_ns * cfg.samples * 2ull + 10000000000ull, 120000000000ull);
    const uint64_t hard_deadline = NowNs() + wall_cap;
    uint64_t next = NowNs() + cfg.period_ns;
    uint64_t overruns = 0;
    bool aborted = false;
    const uint64_t cpu_pub0 = ProcCpuNs();
    const uint64_t pub_wall0 = NowNs();

    for (uint64_t s = 0; s < total; ++s) {
        if (cfg.pace == Pace::kBusy) {
            for (;;) {  // 忙等对拍：到达时刻最准，代价是发布者占满一个核
                const uint64_t now = NowNs();
                if (now >= next)
                    break;
                if (now > hard_deadline) {
                    aborted = true;
                    break;
                }
            }
        } else {
            SleepUntil(next);
        }
        if (aborted)
            break;
        const uint64_t now = NowNs();
        if (now > next + cfg.period_ns) {
            ++overruns;
            next = now;  // 落后太多就重新对齐，避免追赶式突发
        }
        next += cfg.period_ns;

        const uint64_t t0 = NowNs();
        sh->ts[s] = t0;
        uint64_t blocked = 0;
        if (PublishWait(&ring, msg.data(), hard_deadline, &blocked) != 0) {
            aborted = true;
            break;
        }
        sh->pub_block_ns[s] = static_cast<uint32_t>(std::min<uint64_t>(blocked, 0xFFFFFFFFu));
        Signal(cfg, sh);
    }
    const uint64_t pub_wall_ns = NowNs() - pub_wall0;
    const uint64_t cpu_pub_ns = ProcCpuNs() - cpu_pub0;

    noise_stop.store(1, std::memory_order_relaxed);
    for (auto& t : noise)
        t.join();

    // 等消费者把手里的消息收完
    if (!aborted) {
        for (int i = 0; i < 4000; ++i) {
            if (sh->handled.load(std::memory_order_relaxed) >= total)
                break;
            SleepNs(2000000);
        }
    }
    sh->stop.store(1, std::memory_order_relaxed);
    kill(child, SIGUSR1);  // 叫醒可能还在 sem_wait / futex 里的消费者
    Signal(cfg, sh);

    int status = 0;
    int code = -999;
    for (int i = 0; i < 5000; ++i) {
        const pid_t got = waitpid(child, &status, WNOHANG);
        if (got == child) {
            code = WIFEXITED(status) ? WEXITSTATUS(status) : -WTERMSIG(status);
            break;
        }
        if (got < 0) {
            code = -1;
            break;
        }
        SleepNs(2000000);
    }
    if (code == -999) {
        kill(child, SIGKILL);
        waitpid(child, &status, 0);
        code = -2;
    }

    const uint64_t wall_ns = NowNs() - wall_t0;
    r.child_code = code;
    r.rt_errno_child = sh->rt_errno.load(std::memory_order_relaxed);
    r.rt_errno_parent = rt_parent_errno;
    r.mlock_errno = sh->mlock_errno.load(std::memory_order_relaxed);
    r.overruns = overruns;
    r.torn = ring.torn_count();
    r.evicted = ring.evicted_count();
    r.migrations = sh->rd_migrations.load(std::memory_order_relaxed);
    r.handled = sh->handled.load(std::memory_order_relaxed);
    r.sleep_hits = sh->rd_sleep_hits.load(std::memory_order_relaxed);
    r.spin_hits = sh->rd_spin_hits.load(std::memory_order_relaxed);
    r.slack_applied = sh->slack_applied.load(std::memory_order_relaxed);
    r.slack_errno = sh->slack_errno.load(std::memory_order_relaxed);
    r.timerslack_ns = cfg.timerslack_ns;
    r.noise_threads = cfg.noise_threads;
    r.wall_s = static_cast<double>(wall_ns) / 1e9;
    r.load1_before = load_before;
    r.load1_after = LoadAvg1();
    r.psi_cpu = psi;
    r.uptime_s = uptime;
    r.steal_delta = StealTicks() - steal0;

    const uint64_t rd_cpu_ns = sh->rd_cpu_ns.load(std::memory_order_relaxed);
    const uint64_t rd_wall_ns = sh->rd_wall_ns.load(std::memory_order_relaxed);
    const uint64_t rd_ticks = sh->rd_cpu_ticks.load(std::memory_order_relaxed);
    const long clk_tck = sysconf(_SC_CLK_TCK);
    r.ctx_total = sh->rd_ctxsw.load(std::memory_order_relaxed);
    r.reader_cpu_ms =
        clk_tck > 0 ? static_cast<double>(rd_ticks) * 1000.0 / static_cast<double>(clk_tck) : 0;
    // 主口径：/proc/self/stat 的 utime+stime ÷ 读者自己的墙钟窗口
    r.reader_cpu_pct =
        rd_wall_ns > 0 ? 100.0 * r.reader_cpu_ms * 1e6 / static_cast<double>(rd_wall_ns) : 0;
    r.reader_cpu_ns_pct =
        rd_wall_ns > 0 ? 100.0 * static_cast<double>(rd_cpu_ns) / static_cast<double>(rd_wall_ns)
                       : 0;
    r.ctx_per_msg =
        r.handled > 0 ? static_cast<double>(r.ctx_total) / static_cast<double>(r.handled) : 0;
    r.sleep_fraction =
        r.handled > 0 ? static_cast<double>(r.sleep_hits) / static_cast<double>(r.handled) : 0;
    r.achieved_hz = pub_wall_ns > 0
                        ? static_cast<double>(r.handled) * 1e9 / static_cast<double>(pub_wall_ns)
                        : 0;
    r.pub_cpu_pct = pub_wall_ns > 0
                        ? 100.0 * static_cast<double>(cpu_pub_ns) / static_cast<double>(pub_wall_ns)
                        : 0;

    // 统计（只取预热之后）
    std::vector<uint64_t> latv, wakev, blockv;
    latv.reserve(cfg.samples);
    wakev.reserve(cfg.samples);
    blockv.reserve(cfg.samples);
    for (uint64_t s = cfg.warmup; s < total; ++s) {
        if (sh->done[s] == 0)
            continue;  // 没被处理（提前中止 / 丢样本）
        latv.push_back(sh->lat[s]);
        const uint64_t blocked = sh->pub_block_ns[s];
        wakev.push_back(sh->lat[s] > blocked ? sh->lat[s] - blocked : 0);
        blockv.push_back(blocked);
    }
    r.lat = Summarize(std::move(latv));
    r.wake = Summarize(std::move(wakev));
    std::sort(blockv.begin(), blockv.end());
    r.pub_block_p50_us = PctOf(blockv, 0.50);
    r.pub_block_p99_us = PctOf(blockv, 0.99);

    r.label = CaseLabel(cfg);

    sem_destroy(&sh->sem);
    munmap(sh, sizeof(Shared));
    munmap(ring_mem, ring_bytes);

    PrintResult(r);
    g_results.push_back(r);
}

// ------------------------------------------------------------------ 定时器底噪

// 纯 clock_nanosleep(TIMER_ABSTIME) 的唤醒过冲：不涉及任何 IPC，测的是
// 「定时器 + 调度器唤醒」的地板。任何睡眠型读者都不可能低于它。
void RunTimerFloor(uint64_t period_ns, uint64_t samples, Pin pin, int cpu, uint64_t timerslack_ns) {
    if (pin != Pin::kNone && PinToCpu(cpu) != 0)
        std::printf("  [timer] pin failed\n");
    int slack_errno = 0;
    if (prctl(PR_SET_TIMERSLACK, timerslack_ns != 0 ? timerslack_ns : g_orig_timerslack) != 0)
        slack_errno = errno;

    std::vector<uint64_t> v;
    v.reserve(samples);
    uint64_t target = NowNs() + period_ns;
    const uint64_t wall0 = NowNs();
    const uint64_t ticks0 = ProcCpuTicks();
    const uint64_t cpu0 = ProcCpuNs();
    const uint64_t ctx0 = CtxSwitches();
    uint64_t overruns = 0;
    for (uint64_t i = 0; i < samples; ++i) {
        SleepUntil(target);
        const uint64_t now = NowNs();
        v.push_back(now - target);
        target += period_ns;
        if (now > target) {
            ++overruns;
            target = now + period_ns;  // 落后就重新对齐
        }
    }
    const uint64_t wall_ns = NowNs() - wall0;
    const uint64_t cpu_ns = ProcCpuNs() - cpu0;
    const uint64_t ticks = ProcCpuTicks() - ticks0;
    const long clk_tck = sysconf(_SC_CLK_TCK);

    Result r;
    r.label = std::string("timer/floor/") + PinName(pin) + "/" + PeriodName(period_ns);
    if (timerslack_ns != 0)
        r.label += "/ts" + std::to_string(timerslack_ns);
    r.mode = Mode::kSem;
    r.pin = pin;
    r.period_ns = period_ns;
    r.requested = samples;
    r.handled = samples;
    r.overruns = overruns;
    r.lat = Summarize(std::move(v));
    r.wake = r.lat;  // 无 IPC，lat 就是唤醒过冲本身
    r.wall_s = static_cast<double>(wall_ns) / 1e9;
    r.reader_cpu_ms = clk_tck > 0 ? static_cast<double>(ticks) * 1000.0 / clk_tck : 0;
    r.reader_cpu_pct =
        wall_ns > 0 ? 100.0 * r.reader_cpu_ms * 1e6 / static_cast<double>(wall_ns) : 0;
    r.reader_cpu_ns_pct =
        wall_ns > 0 ? 100.0 * static_cast<double>(cpu_ns) / static_cast<double>(wall_ns) : 0;
    r.ctx_total = CtxSwitches() - ctx0;
    r.ctx_per_msg =
        samples > 0 ? static_cast<double>(r.ctx_total) / static_cast<double>(samples) : 0;
    r.achieved_hz = r.wall_s > 0 ? static_cast<double>(samples) / r.wall_s : 0;
    r.sleep_hits = samples;
    r.sleep_fraction = 1.0;
    r.timerslack_ns = timerslack_ns;
    r.slack_applied = timerslack_ns != 0 && slack_errno == 0 ? 1 : 0;
    r.slack_errno = slack_errno;
    PrintResult(r);
    g_results.push_back(r);
}

// ------------------------------------------------------------------ 进程内对照

// 与 M-LAT-01 同口径：同一线程 inline，1 KB。只作为「环本身有多快」的对照。
void RunInProcControl(uint64_t samples) {
    constexpr size_t kBytes = 1024;
    constexpr size_t kSlotsInProc = 8;
    keel::dp::Ring ring(kSlotsInProc, kBytes, 1);
    auto rd = ring.AttachReader();
    if (!rd.has_value()) {
        // 进程内对照是 extras 里唯一一条"环本身有多快"的基准；它 attach 失败说明
        // 前面的结果没有对照可解释，不能悄悄跳过。
        std::printf("[fail] lvis_sweep: 进程内对照 AttachReader 失败（测试没跑起来）\n");
        ++g_cases_failed;
        g_case_notes.push_back("inproc/1KB/same-thread：[fail] AttachReader 失败");
        return;
    }
    std::vector<uint8_t> msg(kBytes, 0x5A);
    std::vector<uint8_t> out(kBytes);
    for (int i = 0; i < 20000; ++i) {  // 预热
        ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kAllow);
        uint64_t seq = 0;
        ring.ReadNext(*rd, out.data(), out.size(), &seq);
    }
    std::vector<uint64_t> v;
    v.reserve(samples);
    for (uint64_t i = 0; i < samples; ++i) {
        if (ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kAllow) !=
            keel::dp::PublishStatus::kOk)
            continue;
        const uint64_t t0 = NowNs();
        uint64_t seq = 0;
        if (ring.ReadNext(*rd, out.data(), out.size(), &seq) != keel::dp::ReadStatus::kOk)
            continue;
        v.push_back(NowNs() - t0);
    }
    Result res;
    res.label = "inproc/1KB/same-thread";
    res.mode = Mode::kSpin;
    res.pin = Pin::kNone;
    res.lat = Summarize(std::move(v));
    res.wake = res.lat;
    res.handled = res.lat.n;
    res.requested = samples;
    res.spin_hits = res.lat.n;
    PrintResult(res);
    g_results.push_back(res);
}

// ------------------------------------------------------------------ 组合表

uint64_t SamplesFor(uint64_t period_ns) {
    if (period_ns <= 15000)
        return 30000;  // 0.3 s
    if (period_ns <= 150000)
        return 15000;  // 1.5 s
    if (period_ns <= 1500000)
        return 5000;  // 5 s
    return 1500;      // 15 s
}

Config MakeCase(uint64_t period_ns, Mode mode, Pin pin, bool rt) {
    Config c;
    c.period_ns = period_ns;
    c.mode = mode;
    c.pin = pin;
    c.rt = rt;
    c.samples = SamplesFor(period_ns);
    if (pin == Pin::kSame) {
        // 同核时读者只能等生产者让出 CPU（CFS 时间片），样本多了纯属浪费。
        c.samples = std::min<uint64_t>(c.samples, period_ns >= 5000000 ? 600 : 2000);
    }
    c.warmup = std::min<uint64_t>(1000, std::max<uint64_t>(50, c.samples / 20));
    return c;
}

std::vector<Config> BuildSmoke() {
    std::vector<Config> v;
    for (Mode m : {Mode::kSpin, Mode::kSem, Mode::kHybrid, Mode::kPhase}) {
        Config c = MakeCase(1000000, m, Pin::kDiff, false);
        c.samples = 1500;
        c.warmup = 100;
        v.push_back(c);
    }
    return v;
}

std::vector<Config> BuildQuick() {
    std::vector<Config> v;
    for (Mode m : {Mode::kSpin, Mode::kSem, Mode::kHybrid, Mode::kPhase})
        for (Pin pin : {Pin::kNone, Pin::kDiff}) {
            Config c = MakeCase(1000000, m, pin, false);
            c.samples = 3000;
            v.push_back(c);
        }
    return v;
}

// 主扫描：4 间隔 × 4 模态 × 3 绑核 = 48 组
std::vector<Config> BuildGrid() {
    const std::vector<uint64_t> periods = {10000, 100000, 1000000, 10000000};
    const std::vector<Mode> modes = {Mode::kSpin, Mode::kSem, Mode::kHybrid, Mode::kPhase};
    const std::vector<Pin> pins = {Pin::kNone, Pin::kSame, Pin::kDiff};
    std::vector<Config> v;
    for (uint64_t p : periods)
        for (Mode m : modes)
            for (Pin pin : pins)
                v.push_back(MakeCase(p, m, pin, false));
    return v;
}

// 自旋预算扫描：1 ms / 不同核 / 三个睡眠型模态，看「自旋买到了什么」
std::vector<Config> BuildBudgets() {
    std::vector<Config> v;
    const uint64_t budgets_us[] = {0, 1, 2, 5, 10, 20, 50, 100, 200, 500};
    for (Mode m : {Mode::kHybrid, Mode::kPhase}) {
        for (uint64_t b : budgets_us) {
            Config c = MakeCase(1000000, m, Pin::kDiff, false);
            c.spin_budget_ns = b * 1000ull;
            if (b == 0)
                c.spin_budget_ns = 1;  // 0 会被当成「不自旋」，仍要走一遍
            v.push_back(c);
        }
    }
    return v;
}

// timer slack 对照：睡眠型模态在「默认 50 µs slack」与「slack=1 ns」下的差别。
// clock_nanosleep 的 hrtimer 带 current->timer_slack_ns 的松弛，而内核只对 RT
// 任务把 slack 清零 —— 所以这一项正是「有没有 RT 权限」的直接价格。
std::vector<Config> BuildSlack(uint64_t slack_ns) {
    std::vector<Config> v;
    for (Mode m : {Mode::kSem, Mode::kHybrid, Mode::kPhase}) {
        for (uint64_t p : {100000ull, 1000000ull}) {
            Config c = MakeCase(p, m, Pin::kDiff, false);
            c.samples = p == 1000000 ? 4000 : 15000;
            c.timerslack_ns = slack_ns;
            v.push_back(c);
        }
    }
    return v;
}

// 尾延迟归因：读者那个核上再多 N 个忙线程。p50 基本不动、p99.9 暴涨 = 尾部
// 属于调度器；两者一起涨 = 属于数据面。
std::vector<Config> BuildNoise(int noise) {
    std::vector<Config> v;
    for (Mode m : {Mode::kSpin, Mode::kSem, Mode::kHybrid, Mode::kPhase}) {
        Config c = MakeCase(1000000, m, Pin::kDiff, false);
        c.samples = 5000;
        c.noise_threads = noise;
        v.push_back(c);
    }
    return v;
}

// 机器标定：同一组参数换 CPU 对，判断「跨核唤醒 30 µs」是机器属性还是被别的
// 负载污染。用同一台机器上别的 agent 常占的 (4,5) 与更低负载的核做对照。
std::vector<Config> BuildPair() {
    std::vector<Config> v;
    for (Mode m : {Mode::kSpin, Mode::kSem, Mode::kPhase}) {
        Config c = MakeCase(1000000, m, Pin::kDiff, false);
        c.samples = 4000;
        c.timerslack_ns = 1;  // 让 phase 看到真实的定时器唤醒成本
        v.push_back(c);
    }
    Config s = MakeCase(1000000, Mode::kSem, Pin::kSame, false);
    s.samples = 4000;
    v.push_back(s);
    return v;
}

// 定稿表：横评六种模态的「同条件」数字（1 kHz / 64 B / 不同核 / 各 2 万样本）。
// 每组都显式恢复 slack，避免上一组的 PR_SET_TIMERSLACK 泄漏过来。
std::vector<Config> BuildFinal() {
    std::vector<Config> v;
    const uint64_t kSamples = 20000;
    auto add = [&](Mode m, uint64_t budget, uint64_t slack) {
        Config c = MakeCase(1000000, m, Pin::kDiff, false);
        c.samples = kSamples;
        c.warmup = 500;
        if (budget != 0)
            c.spin_budget_ns = budget;
        c.timerslack_ns = slack;
        v.push_back(c);
    };
    add(Mode::kSpin, 0, 0);        // 纯自旋（参照）
    add(Mode::kSem, 0, 0);         // 阻塞等待（默认）
    add(Mode::kHybrid, 50000, 0);  // 先旋后睡 50 µs
    add(Mode::kPhase, 200000, 0);  // 相位锁定 200 µs（默认 slack）
    add(Mode::kPhase, 200000, 1);  // 相位锁定 200 µs + slack=1
    add(Mode::kPhase, 50000, 1);   // 相位锁定 50 µs + slack=1
    return v;
}

// ------------------------------------------------------------------ 环境

void PrintEnv() {
    const std::string gov = ReadFileTrim("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
    struct rlimit rt_rl{};
    struct rlimit mem_rl{};
    getrlimit(RLIMIT_RTPRIO, &rt_rl);
    getrlimit(RLIMIT_MEMLOCK, &mem_rl);

    std::printf("== lvis_sweep（M-LAT-02 重测）==\n");
    std::printf("kernel   : %s\n", ReadFileTrim("/proc/sys/kernel/osrelease").c_str());
    std::printf("preempt  : %s\n", ReadFileTrim("/sys/kernel/debug/sched/preempt").c_str());
    std::printf("cpus     : %d\n", NumCpus());
    std::printf("uptime   : %.0f s\n", UptimeS());
    std::printf("loadavg  : %s\n", ReadFileTrim("/proc/loadavg").c_str());
    std::printf("psi_cpu  : %s\n", ReadFileTrim("/proc/pressure/cpu").c_str());
    std::printf("steal    : %llu ticks (累计)\n", static_cast<unsigned long long>(StealTicks()));
    std::printf("gov      : %s\n", gov.c_str());
    std::printf("rtprio   : soft=%llu hard=%llu (0 = 非 root 不能 SCHED_FIFO)\n",
                static_cast<unsigned long long>(rt_rl.rlim_cur),
                static_cast<unsigned long long>(rt_rl.rlim_max));
    std::printf("memlock  : soft=%llu hard=%llu\n",
                static_cast<unsigned long long>(mem_rl.rlim_cur),
                static_cast<unsigned long long>(mem_rl.rlim_max));
    std::printf("clk_tck  : %llu\n", static_cast<unsigned long long>(sysconf(_SC_CLK_TCK)));
    std::printf("slack    : %llu ns（/proc/self/timerslack_ns，非 RT 任务的定时器松弛）\n",
                static_cast<unsigned long long>(ReadTimerslack()));
    std::printf("futex    : %s\n", KEEL_HAVE_FUTEX ? "yes" : "no");
    std::printf("uid      : %llu\n", static_cast<unsigned long long>(getuid()));
    std::printf("cmdline  : %s\n\n", ReadFileTrim("/proc/cmdline").c_str());
    std::fflush(stdout);
}

[[noreturn]] void Usage() {
    std::printf(
        "usage: lvis_sweep [--plan smoke|quick|grid|budgets|slack|noise|extras|all]\n"
        "                  [--json PATH] [--cpu-pub N] [--cpu-read N] [--budget US]\n"
        "                  [--timerslack NS]\n");
    std::exit(2);
}

}  // namespace

int main(int argc, char** argv) {
    std::string plan = "quick";
    std::string json_path;
    int cpu_pub = 4;
    int cpu_read = 5;
    uint64_t budget_ns = 50000;
    uint64_t timerslack_ns = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::printf("missing value for %s\n", what);
                Usage();
            }
            return argv[++i];
        };
        if (a == "--plan")
            plan = next("--plan");
        else if (a == "--json")
            json_path = next("--json");
        else if (a == "--cpu-pub")
            cpu_pub = std::atoi(next("--cpu-pub").c_str());
        else if (a == "--cpu-read")
            cpu_read = std::atoi(next("--cpu-read").c_str());
        else if (a == "--budget")
            budget_ns = static_cast<uint64_t>(std::atoll(next("--budget").c_str())) * 1000ull;
        else if (a == "--timerslack")
            timerslack_ns = static_cast<uint64_t>(std::atoll(next("--timerslack").c_str()));
        else if (a == "-h" || a == "--help")
            Usage();
        else {
            std::printf("unknown argument: %s\n", a.c_str());
            Usage();
        }
    }
    if (cpu_pub >= NumCpus() || cpu_read >= NumCpus() || cpu_pub < 0 || cpu_read < 0) {
        std::printf("bad cpu ids: pub=%d read=%d (nproc=%d)\n", cpu_pub, cpu_read, NumCpus());
        return 2;
    }
    PrintEnv();
    g_orig_timerslack = ReadTimerslack();

    std::vector<Config> cases;
    bool extras = false;
    if (plan == "smoke") {
        cases = BuildSmoke();
    } else if (plan == "quick") {
        cases = BuildQuick();
    } else if (plan == "grid") {
        cases = BuildGrid();
    } else if (plan == "budgets") {
        cases = BuildBudgets();
    } else if (plan == "slack") {
        cases = BuildSlack(timerslack_ns);
    } else if (plan == "noise") {
        cases = BuildNoise(1);
    } else if (plan == "pair") {
        cases = BuildPair();
    } else if (plan == "final") {
        cases = BuildFinal();
    } else if (plan == "extras") {
        extras = true;
    } else if (plan == "all") {
        cases = BuildGrid();
        extras = true;
    } else {
        std::printf("unknown plan: %s\n", plan.c_str());
        return 2;
    }

    for (auto& c : cases) {
        c.cpu_pub = cpu_pub;
        c.cpu_read = cpu_read;
        if (timerslack_ns != 0)
            c.timerslack_ns = timerslack_ns;
        if (c.spin_budget_ns == 50000)
            c.spin_budget_ns = budget_ns;  // --budget 只改默认值，不改扫描出来的预算
    }

    if (!cases.empty()) {
        PrintHeader();
        for (const Config& c : cases)
            RunCase(c);
    }

    // ------------------------------------------------------------ 额外实验
    if (extras) {
        std::printf("\n== 定时器底噪（纯 clock_nanosleep，无 IPC）==\n");
        PrintHeader();
        RunTimerFloor(100000, 20000, Pin::kNone, cpu_read, 0);
        RunTimerFloor(1000000, 10000, Pin::kNone, cpu_read, 0);
        RunTimerFloor(1000000, 10000, Pin::kDiff, cpu_read, 0);
        RunTimerFloor(10000000, 1000, Pin::kDiff, cpu_read, 0);
        RunTimerFloor(1000000, 10000, Pin::kDiff, cpu_read, 1);

        std::printf("\n== 裸 futex vs sem（1 ms，不同核）==\n");
        PrintHeader();
        {
            Config a = MakeCase(1000000, Mode::kFutex, Pin::kDiff, false);
            a.samples = 5000;
            RunCase(a);
            Config b = MakeCase(1000000, Mode::kFutexSpin, Pin::kDiff, false);
            b.samples = 5000;
            b.spin_budget_ns = budget_ns;
            RunCase(b);
        }

        std::printf("\n== SCHED_FIFO 尝试（非 root 会 EPERM，如实记录）==\n");
        PrintHeader();
        {
            std::vector<Config> rt_cases;
            for (Mode m : {Mode::kSpin, Mode::kSem, Mode::kHybrid, Mode::kPhase}) {
                Config c = MakeCase(1000000, m, Pin::kDiff, true);
                c.samples = 3000;
                rt_cases.push_back(c);
            }
            for (auto& c : rt_cases) {
                c.cpu_pub = cpu_pub;
                c.cpu_read = cpu_read;
                RunCase(c);
            }
        }

        std::printf("\n== 睡眠型发布者（--pace sleep）：排除「发布者占满核」的干扰 ==\n");
        PrintHeader();
        {
            for (Mode m : {Mode::kSem, Mode::kHybrid}) {
                Config c = MakeCase(1000000, m, Pin::kNone, false);
                c.pace = Pace::kSleep;
                c.samples = 3000;
                RunCase(c);
            }
            // 同核 + 发布者入睡：读者才拿得到 CPU
            Config c = MakeCase(1000000, Mode::kSem, Pin::kSame, false);
            c.pace = Pace::kSleep;
            c.samples = 1500;
            RunCase(c);
            Config d = MakeCase(1000000, Mode::kSpin, Pin::kSame, false);
            d.pace = Pace::kSleep;
            d.samples = 1500;
            RunCase(d);
        }

        std::printf("\n== 长跑：给 p99.9 / p99.99 足够样本（1 ms，不同核）==\n");
        PrintHeader();
        {
            Config a = MakeCase(1000000, Mode::kSem, Pin::kDiff, false);
            a.samples = 20000;
            a.warmup = 500;
            RunCase(a);
            Config b = MakeCase(1000000, Mode::kHybrid, Pin::kDiff, false);
            b.samples = 10000;
            b.warmup = 500;
            RunCase(b);
            Config c = MakeCase(1000000, Mode::kPhase, Pin::kDiff, false);
            c.samples = 10000;
            c.warmup = 500;
            RunCase(c);
            // 相位锁定 + 200 µs 预算的长跑：这是新判据的候选配置，尾部必须看清。
            Config d = MakeCase(1000000, Mode::kPhase, Pin::kDiff, false);
            d.samples = 20000;
            d.warmup = 500;
            d.spin_budget_ns = 200000;
            d.timerslack_ns = 1;
            RunCase(d);
            // 同一配置但不调 slack：证明「预算足够宽时 slack 可以被预算吸收」。
            Config f = d;
            f.timerslack_ns = 0;
            RunCase(f);
            // 10 kHz 下同样的思路：预算必须小于半个周期，所以要靠 slack=1。
            Config g = MakeCase(100000, Mode::kPhase, Pin::kDiff, false);
            g.samples = 10000;
            g.spin_budget_ns = 20000;
            g.timerslack_ns = 1;
            RunCase(g);
            Config e = MakeCase(1000000, Mode::kSpin, Pin::kDiff, false);
            e.samples = 20000;
            e.warmup = 500;
            e.timerslack_ns = 1;
            RunCase(e);
        }

        std::printf("\n== 两端都用定时器（发布者也 sleep 对拍）==\n");
        PrintHeader();
        {
            // 现实控制环：发布者用 clock_nanosleep 定周期，读者相位锁定。
            Config a = MakeCase(1000000, Mode::kPhase, Pin::kDiff, false);
            a.pace = Pace::kSleep;
            a.samples = 4000;
            a.timerslack_ns = 1;
            RunCase(a);
            Config b = a;  // 同样的模态，但都不调 slack（默认 50 µs 松弛）
            b.timerslack_ns = 0;
            RunCase(b);
            Config c = MakeCase(1000000, Mode::kSem, Pin::kDiff, false);
            c.pace = Pace::kSleep;
            c.samples = 4000;
            c.timerslack_ns = 1;
            RunCase(c);
        }

        std::printf("\n== 进程内对照（环本身有多快）==\n");
        PrintHeader();
        RunInProcControl(200000);
    }

    WriteJson(json_path);

    // ---------------------------------------------------------------- 三态结论
    // 这一段就是这次修的缺陷：以前 main 无条件 `return 0`，于是"一个 case 都没跑"
    // 也是绿的。现在每个 RunCase 都必须落到"产生了一条测量"或"记一次 skip/fail"
    // 二者之一，结论行和退出码由计数决定。
    const int ran = g_cases_total - g_cases_skipped - g_cases_failed;
    std::printf("\n[summary] lvis_sweep plan=%s: case 总数 %d，产生测量 %d，[skip] %d，[fail] %d\n",
                plan.c_str(), g_cases_total, ran, g_cases_skipped, g_cases_failed);
    for (const std::string& note : g_case_notes)
        std::printf("  %s\n", note.c_str());
    if (g_cases_failed != 0) {
        std::printf("[fail] lvis_sweep: %d 个 case 没跑起来或判据不成立 -> exit 1\n",
                    g_cases_failed);
        return 1;
    }
    if (g_cases_total == 0) {
        std::printf("[fail] lvis_sweep: plan=%s 没有产生任何 case（什么都没测）-> exit 1\n",
                    plan.c_str());
        return 1;
    }
    if (g_cases_skipped == g_cases_total) {
        std::printf("[skip] 全部 %d 个 case 都因环境跳过：本次没有产生任何测量 -> exit 0\n",
                    g_cases_total);
        return 0;
    }
    if (g_cases_skipped != 0) {
        std::printf("[pass] lvis_sweep: %d/%d 个 case 产生了测量，%d 个因环境跳过（见上）\n", ran,
                    g_cases_total, g_cases_skipped);
        return 0;
    }
    std::printf("[pass] lvis_sweep: 全部 %d 个 case 都产生了测量\n", g_cases_total);
    return 0;
}
