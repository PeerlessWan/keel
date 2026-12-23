// M-LAT-03 / M-LAT-04 / M-LAT-08 补测：跨进程 1 MB 的 L_vis、L_full、带 E2E 校验。
//
// 为什么必须单独测 1 MB
// ---------------------------------------------------------------------------
// 64 B 的 L_vis 只受"seqlock 标记翻转 + 唤醒"支配（docs/20：自旋 0.52 µs、阻塞
// 20–60 µs）。1 MB 多出三件与载荷大小相关的事：
//   1. 写侧 memcpy：`Publish` 要先把 1 MB 拷进环。实测 40.4 µs（docs/16 §实测），
//      已经超过 M-LAT-03 的 15 µs 目标——**拷贝型路径在物理上就不可能达标**。
//   2. 读侧 memcpy：`Read`/`ReadLatest` 把 1 MB 拷出环，又是一次 40 µs 量级的搬运，
//      这才是 M-LAT-04（L_full）的主体。
//   3. 载荷校验：E2E 的 CRC-32C 查表实现只有 0.4 GB/s，1 MB 要 2.6 ms，
//      与 115 µs 的目标差 20 倍以上。
//
// 所以本工具把三件事拆开测，并且让它们跑在同一个环、同一台机器、同一批进程上：
//
//   L_vis   = 写者"数据已就绪"到读者能看到新帧首字节
//   L_full  = 写者"提交"到读者拿到完整 1 MB
//   L_e2e   = 写者"提交"到读者校验完 1 MB（M-LAT-08）
//
// 三个路径（M-LAT-03 的自变量）
// ---------------------------------------------------------------------------
//   publish          Publish(memcpy)：拷贝发生在 Publish 调用内部，因此**算进 L_vis**
//   loan             LoanSlot 直接写进槽位 + Commit：拷贝发生在 Commit 之前
//   loan-latest      同上，但通道是 kLatest（读者 ReadLatest 拷出）
//
// 关键口径（这是本文件最重要的约定）
// ---------------------------------------------------------------------------
// `Publish` 的入参指针指向应用自己的缓冲，数据在调用前就"就绪"；`Loan` 则要求
// 应用先往槽位里写 1 MB，写完之后数据才就绪。为了让两条路径可比，每个样本记两个
// 时间戳：
//
//   ts_ready   数据在应用侧就绪：Publish 路径 = 调用 Publish 之前
//                                Loan    路径 = LoanSlot 成功后、开始写载荷之前
//   ts_commit  即将调用 Publish/Commit 之前（此时帧的字节已经全部写好）
//
// 于是：
//   L_vis   = t_vis  - ts_commit   ← 中间件的"交付"成本，M-LAT-03 的定义
//   L_total = t_vis  - ts_ready    ← 从"数据在应用侧存在"算起，含应用自己的那次写
//
// 对 Publish 路径两者相等（拷贝就在 Publish 里）；对 Loan 路径 L_total ≈ 写 1 MB
// 的带宽成本 + L_vis。**只报 L_vis 会掩盖"应用仍要写 1 MB"这件事**，所以两个都报。
//
// 拓扑与计时
// ---------------------------------------------------------------------------
// 父进程 = 写者：先 Publisher::Create 共享内存段，再 fork。
// 子进程 = 读者：**按名字 shm_open 重新打开**同一个段（不是继承父进程的映射），
//                校验段头布局、AttachReader，然后在自己的核上等新帧。
// 父子各自 taskset 到不同核；时间戳都用 CLOCK_MONOTONIC（同一时间域）。
//
// 每轮（round）S 个样本，默认 10 Hz（W2）、500 样本 ≈ 50 s；多轮取中位数。
//
// 读者模态
//   spin    一直轮询 latest_seq（独占核、不进内核）——测中间件的地板
//   notify  sem_wait/sem_post（默认配置）——测"真实部署"的成本
// 两个模态必须成对报告：docs/20 已经证明同一链路两者能差 100 倍。
//
// E2E 路径的三个额外约定
//   1. `e2e::kMaxPayloadSize` 是 65535，1 MB 必须切成 16 个 64 KiB 帧
//      （12 B 头 + 65524 B 载荷），整帧刚好 1 MiB。这是 P11/P1 的长度字段决定的，
//      不是本工具的发明。
//   2. 现有 `e2e::Seal` 的签名会把载荷 memcpy 进输出缓冲，和 Loan 的零拷贝冲突。
//      因此主路径用本文件里的 `SealAllInPlace()` 直接在 loan 槽位里写头 + 算 CRC
//      （启动自检保证它与 `e2e::Seal` 逐字节相同），另有一条 `seal-copy` 对照
//      走现有 API，用来量化这次拷贝的代价。
//   3. CRC 分两种实现：`table` 用 `e2e::Crc32c`（现有实现，0.4 GB/s）；
//      `hw` 用 SSE4.2 `crc32` 指令（4 帧交错，见 Crc32cSse42Frames4）。
//      两者结果相同，吞吐差一个数量级——这正是 M-LAT-08 判据的关键。
//
// 用法
// ---------------------------------------------------------------------------
//   lat_1mb --plan selftest     # 自检：SealInPlace == e2e::Seal、CRC 交叉验证
//   lat_1mb --plan crc          # CRC-32C 吞吐：查表 vs SSE4.2
//   lat_1mb --plan smoke        # ctest 用，约 20 s
//   lat_1mb --plan main         # 8 个档 × 5 轮 × 500 样本（约 35 min）
//   lat_1mb --plan extra        # E2E 隔离档 + 现有 Seal API 对照
//   lat_1mb --case loan-queue-spin --rounds 10 --json /tmp/x.json
//
// 三态退出码（与 tools/bench_gate.py 的 0/1/3 对齐）
// ---------------------------------------------------------------------------
//   0  有效测量（每轮都过了预先声明的静默门限，且计数器没报错）
//   1  测量过程本身失败：读者没起来、Publish 失败、E2E 校验不过、子进程异常退出
//   2  用法错误
//   3  **N/A：无法有效测量**——找不到两个足够闲的核，或每轮的静默门限都没过。
//      这时打印 `N/A: <原因>`，**不写 --json**（不留下可被引用的数字），退出码 3。
//      例外：`--plan smoke`（ctest 的注册方式）在 N/A 时打印 `[skip]` 并 exit 0，
//      因为 ctest 只认 0/非 0，而"环境不满足"不该把 CI 判红；`--gate` 覆盖这个例外，
//      任何 N/A 都 exit 3。
//
// 为什么必须有 3：这台机器上"测出来了"和"测不出来"是两种事实。以前没有一轮过门限时
// 只是把 AGG 标成 INCONCLUSIVE 然后 exit 0——rk3588 上 8 个核被 qcar/soak 占着、
// 两档都 valid=0/1，CI 却是绿的，数字却被下游当成可用。三态把这条歧义消掉。
//
// 只支持 Linux：依赖 shm_open / sched_setaffinity / sem_wait / clock_gettime。

#include <dirent.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "keel/channel.h"
#include "keel/e2e.h"
#include "keel/pal/shm.h"

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <nmmintrin.h>
#define KEEL_HAVE_X86_SSE42 1
#else
#define KEEL_HAVE_X86_SSE42 0
#endif

namespace {

using keel::ChannelOptions;
using keel::Delivery;
using keel::Publisher;
using keel::dp::ReadStatus;

// ------------------------------------------------------------------ 常量

constexpr size_t kPayload = 1u << 20;  // 1 MiB
constexpr size_t kDepth = 4;           // 2 的幂；kQueue 下 4 个槽足够 10 Hz 用
constexpr size_t kMaxReaders = 2;
constexpr size_t kMaxSamples = 8192;  // 单次调用的总样本上限
constexpr uint64_t kLeaseNs = 500ull * 1000 * 1000;
constexpr int kRtPriority = 80;
constexpr uint64_t kDefaultPeriodNs = 100ull * 1000 * 1000;  // W2 = 10 Hz

// E2E 分片：12 B 头 + 65524 B 载荷 = 65536 B；16 片正好 1 MiB。
constexpr size_t kFrameBytes = 65536;
constexpr size_t kFrameCount = kPayload / kFrameBytes;
constexpr size_t kFramePayload = kFrameBytes - keel::e2e::kHeaderSize;
static_assert(kFrameCount * kFrameBytes == kPayload, "16 个 64 KiB 帧必须正好拼成 1 MiB");
static_assert(kFramePayload <= keel::e2e::kMaxPayloadSize, "单片载荷必须放进 16 bit 长度字段");

// 16 片共享同一组 data_id，便于读者按片独立维护 Checker。
constexpr uint16_t kFirstDataId = 0x100;

// ------------------------------------------------------------------ 时钟

uint64_t NowNs() {
    struct timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

void SleepNs(uint64_t ns) {
    struct timespec ts{};
    ts.tv_sec = static_cast<time_t>(ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(ns % 1000000000ull);
    nanosleep(&ts, nullptr);
}

void CpuRelax() {
#if defined(__x86_64__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield" ::: "memory");
#endif
}

// ------------------------------------------------------------------ 进程统计

uint64_t ProcCpuNs() {
    struct timespec ts{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0)
        return 0;
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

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
    char buf[1024];
    const size_t n = std::fread(buf, 1, sizeof(buf) - 1, f);
    std::fclose(f);
    buf[n] = '\0';
    std::string s(buf);
    while (!s.empty() && (s.back() == '\n' || s.back() == ' ' || s.back() == '\t'))
        s.pop_back();
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t'))
        s.erase(s.begin());
    return s;
}

double LoadAvg1() {
    double v = 0;
    if (std::sscanf(ReadFileTrim("/proc/loadavg").c_str(), "%lf", &v) != 1)
        return 0;
    return v;
}

double CpuPressure10() {
    double v = -1;
    if (std::sscanf(ReadFileTrim("/proc/pressure/cpu").c_str(), "some avg10=%lf", &v) != 1)
        return -1;
    return v;
}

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
        steal = v[7];
    }
    std::fclose(f);
    return steal;
}

double UptimeS() {
    double v = 0;
    if (std::sscanf(ReadFileTrim("/proc/uptime").c_str(), "%lf", &v) != 1)
        v = 0;
    return v;
}

int NumCpus() {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

struct CpuTimes {
    uint64_t busy = 0;   // user+nice+system+irq+softirq+steal
    uint64_t total = 0;  // busy + idle + iowait
};

std::vector<CpuTimes> ReadCpuTimes() {
    std::vector<CpuTimes> out(static_cast<size_t>(NumCpus()));
    FILE* f = std::fopen("/proc/stat", "r");
    if (f == nullptr)
        return out;
    char line[512];
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::strncmp(line, "cpu", 3) != 0 || line[3] < '0' || line[3] > '9')
            continue;
        const int cpu = std::atoi(line + 3);
        if (cpu < 0 || static_cast<size_t>(cpu) >= out.size())
            continue;
        unsigned long long v[10] = {0};
        if (std::sscanf(line + 3, "%*d %llu %llu %llu %llu %llu %llu %llu %llu %llu %llu", &v[0],
                        &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]) < 10)
            continue;
        // user nice system idle iowait irq softirq steal ...
        const uint64_t busy = v[0] + v[1] + v[2] + v[5] + v[6] + v[7];
        out[static_cast<size_t>(cpu)].busy = busy;
        out[static_cast<size_t>(cpu)].total = busy + v[3] + v[4];
    }
    std::fclose(f);
    return out;
}

// SMT 兄弟集合。拿不到 topology 时退化成"只有自己"。
uint32_t SiblingMask(int cpu) {
    char path[160];
    std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list",
                  cpu);
    FILE* f = std::fopen(path, "r");
    if (f == nullptr)
        return 1u << cpu;
    char buf[160];
    const bool ok = std::fgets(buf, sizeof(buf), f) != nullptr;
    std::fclose(f);
    if (!ok)
        return 1u << cpu;
    uint32_t mask = 0;
    const char* p = buf;
    while (*p != '\0') {
        while (*p != '\0' && (*p < '0' || *p > '9'))
            ++p;
        if (*p == '\0')
            break;
        char* end = nullptr;
        long a = std::strtol(p, &end, 10);
        p = end;
        long b = a;
        if (*p == '-') {
            ++p;
            b = std::strtol(p, &end, 10);
            p = end;
        }
        for (long i = a; i <= b && i < 32; ++i)
            mask |= 1u << i;
    }
    return mask != 0 ? mask : (1u << cpu);
}

// 共享机上固定用 cpu4/cpu5 会被别的 agent 踩到。每次开测前反复采样 /proc/stat
// 的 400 ms 增量，直到找到两个都足够闲、且不是 SMT 兄弟的核；找到就 pin 上去，
// 两个进程各占满一个核。**这是预先声明的环境门限**：等不到就**快速失败**（默认
// 10 s，见 --pick-timeout）并返回 ok=false——调用方必须据此报 N/A 并 exit 3，
// 而不是拿噪声当结果。原来这里等 90 s 然后"用最好的那对开跑"，那两个档的每一轮
// 又各自 gate 超时，最后打出 INCONCLUSIVE 却 exit 0。
// load1 只能看不能等（整机负载常年 > 10），所以判据是"我们要用的两个核闲不闲"，
// 不是整机 load。
struct CpuPair {
    bool ok = false;        // 两个核的忙碌率都在 max_busy 以内
    int pub = 0;            // 写者核
    int read = 1;           // 读者核
    double busy_pub = 1.0;  // 返回的这对核的忙碌率（超时时是等待期内最好的一对）
    double busy_read = 1.0;
    double waited_s = 0;
    int attempts = 0;
};

CpuPair PickQuietCpus(double max_busy, int timeout_s) {
    const int n = NumCpus();
    const uint64_t t0 = NowNs();
    CpuPair out;
    // 初值必须是"任何一次尝试都能改进"的值（单核 frac ∈ [0,1] ⇒ score ∈ [0,2]）。
    // 原来写的是 2.0，于是**所有核都 100% 忙**（score 恰好 2.0，不满足 < 2.0）时
    // 一次都不会记录：超时分支返回一个空 vector，main 里 pair[0] 越界 → SIGSEGV
    // （实测 16 核全满时 exit 139）。这正好是最需要报 N/A 的那台机器。
    double best_score = 3.0;
    for (;;) {
        const std::vector<CpuTimes> a = ReadCpuTimes();
        SleepNs(400ull * 1000 * 1000);
        const std::vector<CpuTimes> b = ReadCpuTimes();
        ++out.attempts;
        std::vector<std::pair<double, int>> ranked;
        ranked.reserve(static_cast<size_t>(n));
        for (int i = 0; i < n; ++i) {
            const uint64_t dt = b[static_cast<size_t>(i)].total - a[static_cast<size_t>(i)].total;
            const uint64_t db = b[static_cast<size_t>(i)].busy - a[static_cast<size_t>(i)].busy;
            const double frac = dt > 0 ? static_cast<double>(db) / static_cast<double>(dt) : 1.0;
            ranked.emplace_back(frac, i);
        }
        std::sort(ranked.begin(), ranked.end());
        std::vector<int> picked;
        double busy_pub = 1.0, busy_read = 1.0;
        uint32_t used = 0;
        for (const auto& e : ranked) {
            const uint32_t sib = SiblingMask(e.second);
            if ((used & sib) != 0)
                continue;
            if (picked.empty())
                busy_pub = e.first;
            else
                busy_read = e.first;
            picked.push_back(e.second);
            used |= sib;
            if (picked.size() == 2)
                break;
        }
        while (picked.size() < 2)
            picked.push_back(static_cast<int>(picked.size()));
        const double score = busy_pub + busy_read;
        // 记住等待期内最好的一对。忙碌率必须跟着这对一起记——原来打印的是**最后一次**
        // 尝试的数，与真正返回的 best 对不上，读日志的人会以为它拿了个 90% 的核。
        if (score < best_score) {
            best_score = score;
            out.pub = picked[0];
            out.read = picked[1];
            out.busy_pub = busy_pub;
            out.busy_read = busy_read;
        }
        out.waited_s = static_cast<double>(NowNs() - t0) / 1e9;
        if (busy_pub <= max_busy && busy_read <= max_busy) {
            out.ok = true;
            out.pub = picked[0];
            out.read = picked[1];
            out.busy_pub = busy_pub;
            out.busy_read = busy_read;
            std::printf(
                "  cpu pick : pub=cpu%d (busy %.0f%%)  read=cpu%d (busy %.0f%%)  wait=%.1fs\n",
                out.pub, out.busy_pub * 100.0, out.read, out.busy_read * 100.0, out.waited_s);
            return out;
        }
        if (NowNs() - t0 > static_cast<uint64_t>(timeout_s) * 1000000000ull) {
            out.ok = false;
            std::printf(
                "  cpu pick : N/A - %d 次尝试、%.0fs 内找不到两个 busy <= %.0f%% 的核"
                "（最好的一对 pub=cpu%d %.0f%% / read=cpu%d %.0f%%）\n",
                out.attempts, out.waited_s, max_busy * 100.0, out.pub, out.busy_pub * 100.0,
                out.read, out.busy_read * 100.0);
            return out;
        }
        SleepNs(600ull * 1000 * 1000);
    }
}

// 只看"我要用的两个核"的忙碌率。每轮开跑前调用一次（此时读者已挂起、写者也没在
// 自旋），因此测到的就是别人的负载。
bool CpusQuiet(int pub, int read, double max_busy, double* busy_pub, double* busy_read) {
    const std::vector<CpuTimes> a = ReadCpuTimes();
    SleepNs(400ull * 1000 * 1000);
    const std::vector<CpuTimes> b = ReadCpuTimes();
    const auto frac = [&](int cpu) {
        if (cpu < 0 || static_cast<size_t>(cpu) >= a.size())
            return 1.0;
        const uint64_t dt = b[static_cast<size_t>(cpu)].total - a[static_cast<size_t>(cpu)].total;
        const uint64_t db = b[static_cast<size_t>(cpu)].busy - a[static_cast<size_t>(cpu)].busy;
        return dt > 0 ? static_cast<double>(db) / static_cast<double>(dt) : 1.0;
    };
    *busy_pub = frac(pub);
    *busy_read = frac(read);
    return *busy_pub <= max_busy && *busy_read <= max_busy;
}

std::string CpuModel() {
    FILE* f = std::fopen("/proc/cpuinfo", "r");
    if (f == nullptr)
        return "-";
    char line[512];
    std::string out = "-";
    while (std::fgets(line, sizeof(line), f) != nullptr) {
        if (std::strncmp(line, "model name", 10) == 0) {
            const char* colon = std::strchr(line, ':');
            if (colon != nullptr) {
                out = colon + 1;
                while (!out.empty() && (out.front() == ' ' || out.front() == '\t'))
                    out.erase(out.begin());
                while (!out.empty() && (out.back() == '\n' || out.back() == ' '))
                    out.pop_back();
            }
            break;
        }
    }
    std::fclose(f);
    return out;
}

std::string KernelVersion() {
    struct utsname u{};
    if (uname(&u) != 0)
        return "-";
    return std::string(u.release);
}

int PinToCpu(int cpu) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    return sched_setaffinity(0, sizeof(set), &set);
}

int TryRealtime() {
    struct sched_param sp{};
    sp.sched_priority = kRtPriority;
    if (sched_setscheduler(0, SCHED_FIFO, &sp) != 0)
        return errno;
    return 0;
}

int TryMlockall() {
    if (mlockall(MCL_CURRENT | MCL_FUTURE) == 0)
        return 0;
    return errno;
}

uint64_t CurrentTimerslack() {
    unsigned long long v = 0;
    if (std::sscanf(ReadFileTrim("/proc/self/timerslack_ns").c_str(), "%llu", &v) != 1)
        return 0;
    return static_cast<uint64_t>(v);
}

std::string ShmStat() {
    struct statvfs vfs{};
    if (statvfs("/dev/shm", &vfs) != 0)
        return "-";
    const double total_mb =
        static_cast<double>(vfs.f_blocks) * static_cast<double>(vfs.f_frsize) / 1024.0 / 1024.0;
    const double free_mb =
        static_cast<double>(vfs.f_bavail) * static_cast<double>(vfs.f_frsize) / 1024.0 / 1024.0;
    char buf[160];
    std::snprintf(buf, sizeof(buf), "total=%.0fMB free=%.0fMB", total_mb, free_mb);
    return std::string(buf);
}

std::string ListKeelShm() {
    DIR* d = opendir("/dev/shm");
    if (d == nullptr)
        return "-";
    size_t count = 0;
    std::string first;
    struct dirent* e = nullptr;
    while ((e = readdir(d)) != nullptr) {
        if (std::strncmp(e->d_name, "keel.ch.", 8) != 0)
            continue;
        ++count;
        if (first.empty())
            first = e->d_name;
    }
    closedir(d);
    if (count == 0)
        return "none";
    char buf[256];
    std::snprintf(buf, sizeof(buf), "%zu segment(s), first=%s", count, first.c_str());
    return std::string(buf);
}

// ------------------------------------------------------------------ 统计

struct Summary {
    size_t n = 0;
    double p50 = 0, p90 = 0, p99 = 0, p999 = 0, max = 0, mean = 0;
    double gt10 = 0, gt100 = 0, gt1ms = 0;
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
    uint64_t sum = 0;
    size_t over10 = 0, over100 = 0, over1ms = 0;
    for (uint64_t x : v) {
        sum += x;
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
    s.mean = static_cast<double>(sum) / static_cast<double>(v.size()) / 1000.0;
    s.gt10 = static_cast<double>(over10) / static_cast<double>(v.size());
    s.gt100 = static_cast<double>(over100) / static_cast<double>(v.size());
    s.gt1ms = static_cast<double>(over1ms) / static_cast<double>(v.size());
    return s;
}

double Median(std::vector<double> v) {
    if (v.empty())
        return 0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

// ------------------------------------------------------------------ 配置

enum class Path { kPublish, kLoan };
enum class DeliveryMode { kQueue, kLatest };
enum class Modality { kSpin, kNotify };
enum class FullMode { kCopy, kTouch, kNone };
enum class CrcMode { kNone, kTable, kHw };

struct Config {
    std::string channel;
    std::string label;
    Path path = Path::kLoan;
    DeliveryMode delivery = DeliveryMode::kQueue;
    Modality modality = Modality::kSpin;
    FullMode full = FullMode::kCopy;
    CrcMode crc = CrcMode::kNone;
    bool seal_copy = false;  // E2E：true = 走现有 e2e::Seal（多一次 memcpy）
    int rounds = 5;
    int samples = 500;
    int cpu_pub = 4;
    int cpu_read = 5;
    uint64_t period_ns = kDefaultPeriodNs;
    double max_load = 6.0;  // 每轮开跑前等 load1 降到这个值以下（0 = 不等待）
    double max_cpu_busy = 0.25;
    int gate_timeout_s = 45;
};

const char* PathName(Path p) {
    return p == Path::kPublish ? "publish" : "loan";
}
const char* DeliveryName(DeliveryMode d) {
    return d == DeliveryMode::kQueue ? "queue" : "latest";
}
const char* ModalityName(Modality m) {
    return m == Modality::kSpin ? "spin" : "notify";
}
const char* FullName(FullMode f) {
    switch (f) {
        case FullMode::kCopy:
            return "copy";
        case FullMode::kTouch:
            return "touch";
        case FullMode::kNone:
            return "none";
    }
    return "?";
}
const char* CrcName(CrcMode c) {
    switch (c) {
        case CrcMode::kNone:
            return "none";
        case CrcMode::kTable:
            return "table";
        case CrcMode::kHw:
            return "hw";
    }
    return "?";
}

struct Preset {
    const char* name;
    Path path;
    DeliveryMode delivery;
    Modality modality;
    FullMode full;
    CrcMode crc;
    bool seal_copy;
    int rounds_override;  // 0 = 用计划默认
};

// 顺序与外层脚本/文档里的编号一致；不要随意重排。
const Preset kPresets[] = {
    {"publish-queue-spin", Path::kPublish, DeliveryMode::kQueue, Modality::kSpin, FullMode::kCopy,
     CrcMode::kNone, false, 0},
    {"publish-queue-notify", Path::kPublish, DeliveryMode::kQueue, Modality::kNotify,
     FullMode::kCopy, CrcMode::kNone, false, 0},
    {"loan-queue-spin", Path::kLoan, DeliveryMode::kQueue, Modality::kSpin, FullMode::kCopy,
     CrcMode::kNone, false, 0},
    {"loan-queue-spin-touch", Path::kLoan, DeliveryMode::kQueue, Modality::kSpin, FullMode::kTouch,
     CrcMode::kNone, false, 0},
    {"loan-latest-spin", Path::kLoan, DeliveryMode::kLatest, Modality::kSpin, FullMode::kCopy,
     CrcMode::kNone, false, 0},
    {"loan-queue-notify", Path::kLoan, DeliveryMode::kQueue, Modality::kNotify, FullMode::kCopy,
     CrcMode::kNone, false, 0},
    {"loan-queue-notify-e2e", Path::kLoan, DeliveryMode::kQueue, Modality::kNotify, FullMode::kNone,
     CrcMode::kTable, false, 0},
    {"loan-queue-notify-e2e-hw", Path::kLoan, DeliveryMode::kQueue, Modality::kNotify,
     FullMode::kNone, CrcMode::kHw, false, 0},
    {"loan-queue-spin-e2e", Path::kLoan, DeliveryMode::kQueue, Modality::kSpin, FullMode::kNone,
     CrcMode::kTable, false, 3},
    {"publish-queue-notify-e2e-seal", Path::kPublish, DeliveryMode::kQueue, Modality::kNotify,
     FullMode::kNone, CrcMode::kTable, true, 2},
    {"loan-queue-spin-e2e-hw", Path::kLoan, DeliveryMode::kQueue, Modality::kSpin, FullMode::kNone,
     CrcMode::kHw, false, 0},
};
constexpr size_t kPresetCount = sizeof(kPresets) / sizeof(kPresets[0]);

// ------------------------------------------------------------------ 共享控制块

struct alignas(64) Shared {
    alignas(64) sem_t sem;
    std::atomic<uint32_t> reader_ready{0};
    std::atomic<uint32_t> stop{0};
    /// 0 = 读者在两轮之间挂起（让出核，供门限测量）；1 = 本轮进行中。
    std::atomic<uint32_t> round_active{0};
    std::atomic<uint64_t> total{0};
    std::atomic<uint64_t> handled{0};
    std::atomic<uint64_t> missed{0};
    std::atomic<uint64_t> torn{0};
    std::atomic<uint64_t> mismatched{0};
    std::atomic<uint64_t> bad_verify{0};
    std::atomic<int32_t> reader_rc{0};
    std::atomic<int32_t> rt_errno{0};
    std::atomic<int32_t> mlock_errno{0};
    std::atomic<int32_t> pin_errno{0};
    std::atomic<uint64_t> rd_wall_ns{0};
    std::atomic<uint64_t> rd_cpu_ns{0};
    std::atomic<uint64_t> rd_ctxsw{0};
    std::atomic<uint64_t> rd_migrations{0};
    std::atomic<uint64_t> rd_sleep_hits{0};
    std::atomic<uint64_t> rd_spin_hits{0};

    alignas(64) uint64_t ts_ready[kMaxSamples];
    uint64_t ts_commit[kMaxSamples];
    uint64_t prep_ns[kMaxSamples];
    uint64_t lat_vis[kMaxSamples];
    uint64_t lat_total[kMaxSamples];
    uint64_t lat_full[kMaxSamples];
    uint64_t lat_verify[kMaxSamples];
    uint8_t have_vis[kMaxSamples];
    uint8_t have_full[kMaxSamples];
    uint8_t have_verify[kMaxSamples];
};

void PreTouchBytes(void* p, size_t bytes) {
    auto* q = static_cast<volatile uint8_t*>(p);
    for (size_t off = 0; off < bytes; off += 4096)
        q[off] = static_cast<uint8_t>(off);
}

// 把环的载荷区整块摸一遍：1 MB × 4 槽 = 4 MB，不预缺页的话前几个样本会各自
// 吃掉上千次缺页（首轮实测 prep p50 53.5 µs，远高于稳态的 ~40 µs）。
// 写者与读者各做一次：写者填页，读者补自己的 PTE。
void PreTouchRing(const std::string& channel) {
    const size_t bytes =
        keel::dp::Ring::RequiredBytes(kDepth, kPayload, keel::dp::WithDebugReaders(kMaxReaders));
    auto seg = keel::pal::ShmSegment::Open(keel::detail::SegmentName(channel), bytes);
    if (!seg.has_value())
        return;
    const auto layout =
        keel::dp::ComputeLayout(kDepth, kPayload, keel::dp::WithDebugReaders(kMaxReaders));
    PreTouchBytes(static_cast<std::byte*>(seg->data()) + layout.off_payload, kDepth * kPayload);
}

// ------------------------------------------------------------------ CRC-32C

// 硬件 CRC 是否可用。默认 false：非 x86 或老 CPU 上所有路径都退回查表。
bool g_hw_crc = false;

uint32_t CrcTable(const void* p, size_t n) {
    return keel::e2e::Crc32c(p, n);
}

#if KEEL_HAVE_X86_SSE42
// SSE4.2 crc32q 单链：8 B/次，延迟 3 周期。够用，但不是最快。
__attribute__((target("sse4.2"))) uint32_t Crc32cSse42Chain(uint32_t seed, const uint8_t* p,
                                                            size_t n) {
    uint64_t c = static_cast<uint64_t>(seed ^ 0xFFFFFFFFu);
    while (n >= 8) {
        uint64_t v = 0;
        std::memcpy(&v, p, 8);
        c = _mm_crc32_u64(c, v);
        p += 8;
        n -= 8;
    }
    uint32_t c32 = static_cast<uint32_t>(c);
    while (n > 0) {
        c32 = _mm_crc32_u8(c32, *p);
        ++p;
        --n;
    }
    return static_cast<uint32_t>(c32 ^ 0xFFFFFFFFu);
}

// 4 帧交错：4 条独立链可以把 crc32q 的吞吐打满（每周期 1 条 = 8 B/cycle），
// 不需要 CRC 合并（combine）那套 GF(2) 矩阵。E2E 的 16 片正好按 4 组处理。
__attribute__((target("sse4.2"))) void Crc32cSse42Frames4(const uint8_t* const* frames,
                                                          uint32_t* out) {
    uint64_t c0 = 0xFFFFFFFFu, c1 = 0xFFFFFFFFu, c2 = 0xFFFFFFFFu, c3 = 0xFFFFFFFFu;
    size_t i = keel::e2e::kCrcFieldSize;  // crc 字段自身不在输入里
    for (; i + 8 <= kFrameBytes; i += 8) {
        uint64_t v0 = 0, v1 = 0, v2 = 0, v3 = 0;
        std::memcpy(&v0, frames[0] + i, 8);
        std::memcpy(&v1, frames[1] + i, 8);
        std::memcpy(&v2, frames[2] + i, 8);
        std::memcpy(&v3, frames[3] + i, 8);
        c0 = _mm_crc32_u64(c0, v0);
        c1 = _mm_crc32_u64(c1, v1);
        c2 = _mm_crc32_u64(c2, v2);
        c3 = _mm_crc32_u64(c3, v3);
    }
    uint32_t r0 = static_cast<uint32_t>(c0), r1 = static_cast<uint32_t>(c1);
    uint32_t r2 = static_cast<uint32_t>(c2), r3 = static_cast<uint32_t>(c3);
    for (; i < kFrameBytes; ++i) {
        r0 = _mm_crc32_u8(r0, frames[0][i]);
        r1 = _mm_crc32_u8(r1, frames[1][i]);
        r2 = _mm_crc32_u8(r2, frames[2][i]);
        r3 = _mm_crc32_u8(r3, frames[3][i]);
    }
    out[0] = r0 ^ 0xFFFFFFFFu;
    out[1] = r1 ^ 0xFFFFFFFFu;
    out[2] = r2 ^ 0xFFFFFFFFu;
    out[3] = r3 ^ 0xFFFFFFFFu;
}
#endif

uint32_t CrcHw(const void* p, size_t n) {
#if KEEL_HAVE_X86_SSE42
    if (g_hw_crc)
        return Crc32cSse42Chain(0, static_cast<const uint8_t*>(p), n);
#endif
    return CrcTable(p, n);
}

using CrcFn = uint32_t (*)(const void*, size_t);

CrcFn CrcFor(CrcMode mode) {
    return mode == CrcMode::kHw ? CrcHw : CrcTable;
}

// ------------------------------------------------------------------ E2E 分片

// 单片封帧：与 e2e::Seal 的线上布局完全一致（启动自检逐字节比对）。
void SealFrameInPlace(uint8_t* frame, const void* payload, size_t len, uint16_t data_id,
                      uint32_t seq, CrcFn crc) {
    keel::e2e::detail::StoreLe32(frame + 0, 0);
    keel::e2e::detail::StoreLe32(frame + 4, seq);
    keel::e2e::detail::StoreLe16(frame + 8, data_id);
    keel::e2e::detail::StoreLe16(frame + 10, static_cast<uint16_t>(len));
    if (len != 0)
        std::memcpy(frame + keel::e2e::kHeaderSize, payload, len);
    const uint32_t c = crc(frame + 4, keel::e2e::kHeaderSize + len - 4);
    keel::e2e::detail::StoreLe32(frame, c);
}

// 把 1 MiB 切成 16 片，直接写进目标缓冲（loan 槽位或应用缓冲），无中间拷贝。
// src 与 dst 必须不重叠。
void SealAllInPlace(std::byte* dst, const std::byte* src, CrcFn crc, uint32_t seq) {
    auto* base = reinterpret_cast<uint8_t*>(dst);
    const auto* p = reinterpret_cast<const uint8_t*>(src);
    for (size_t f = 0; f < kFrameCount; ++f) {
        SealFrameInPlace(base + f * kFrameBytes, p + f * kFramePayload, kFramePayload,
                         static_cast<uint16_t>(kFirstDataId + f), seq, crc);
    }
}

// 校验 1 MiB 的 16 片（SSE4.2 4 帧交错；无硬件指令时退回查表）。
bool VerifyFramesHw(const uint8_t* base, uint32_t seq) {
    const uint8_t* frames[kFrameCount];
    for (size_t f = 0; f < kFrameCount; ++f) {
        frames[f] = base + f * kFrameBytes;
        if (keel::e2e::detail::LoadLe16(frames[f] + 10) != kFramePayload)
            return false;
        if (keel::e2e::detail::LoadLe16(frames[f] + 8) != static_cast<uint16_t>(kFirstDataId + f))
            return false;
        if (keel::e2e::detail::LoadLe32(frames[f] + 4) != seq)
            return false;
    }
#if KEEL_HAVE_X86_SSE42
    if (g_hw_crc) {
        for (size_t f = 0; f < kFrameCount; f += 4) {
            uint32_t crcs[4] = {0, 0, 0, 0};
            Crc32cSse42Frames4(&frames[f], crcs);
            for (size_t j = 0; j < 4; ++j) {
                if (crcs[j] != keel::e2e::detail::LoadLe32(frames[f + j]))
                    return false;
            }
        }
        return true;
    }
#endif
    for (size_t f = 0; f < kFrameCount; ++f) {
        if (CrcTable(frames[f] + 4, kFrameBytes - 4) != keel::e2e::detail::LoadLe32(frames[f]))
            return false;
    }
    return true;
}

// ------------------------------------------------------------------ 读侧

// 返回进程退出码；统计写回 sh。子进程用 _exit 退出，不跑任何析构。
int RunReader(const Config& cfg, Shared* sh, const std::string& channel) {
    const std::string seg_name = keel::detail::SegmentName(channel);
    const size_t bytes =
        keel::dp::Ring::RequiredBytes(kDepth, kPayload, keel::dp::WithDebugReaders(kMaxReaders));

    if (PinToCpu(cfg.cpu_read) != 0)
        sh->pin_errno.store(errno, std::memory_order_relaxed);
    sh->mlock_errno.store(TryMlockall(), std::memory_order_relaxed);
    sh->rt_errno.store(TryRealtime(), std::memory_order_relaxed);

    auto seg = keel::pal::ShmSegment::Open(seg_name, bytes);
    if (!seg.has_value()) {
        std::printf("  [reader] open %s failed: %s\n", seg_name.c_str(), std::strerror(errno));
        return 11;
    }
    const auto info = keel::dp::Ring::Inspect(seg->data(), seg->size());
    if (!info.valid || info.slot_count != kDepth || info.slot_size != kPayload ||
        info.max_readers != keel::dp::WithDebugReaders(kMaxReaders)) {
        std::printf("  [reader] layout mismatch\n");
        return 12;
    }
    keel::dp::Ring ring(seg->data(), seg->size(), kDepth, kPayload,
                        keel::dp::WithDebugReaders(kMaxReaders), false);
    if (!ring.initialized())
        return 13;
    PreTouchRing(channel);
    auto id = ring.AttachReader();
    if (!id.has_value())
        return 14;
    const uint32_t me = *id;

    // 读者本地的拷出缓冲：先摸一遍，避免测量区间里缺页。
    std::vector<std::byte> copy_buf;
    if (cfg.full == FullMode::kCopy)
        copy_buf.assign(kPayload, std::byte{0});

    std::vector<keel::e2e::Checker> checkers;
    if (cfg.crc != CrcMode::kNone) {
        checkers.reserve(kFrameCount);
        for (size_t f = 0; f < kFrameCount; ++f)
            checkers.emplace_back(static_cast<uint16_t>(kFirstDataId + f), 0);
    }

    const uint64_t total = sh->total.load(std::memory_order_acquire);
    sh->reader_ready.store(1, std::memory_order_release);

    uint64_t handled = 0, missed = 0, torn = 0, mismatched = 0, bad_verify = 0;
    uint64_t spin_hits = 0, sleep_hits = 0, migrations = 0;
    uint64_t expected = 0;
    uint64_t empty_polls = 0;
    uint32_t last_cpu = 0xFFFFFFFFu;
    bool armed_sleep = false;

    // CPU% / ctxt 只统计"本轮真的在跑"的窗口：轮间门限时读者是挂起的，
    // 把那段算进去会把 spin 档的 CPU% 拉低、把 ctx/msg 拉高（首版踩过）。
    uint64_t active_ns = 0, active_cpu_ns = 0, active_ctxsw = 0;
    uint64_t act_t0 = 0, act_cpu0 = 0, act_ctx0 = 0;
    bool active = false;
    const auto enter_active = [&]() {
        if (!active) {
            active = true;
            act_t0 = NowNs();
            act_cpu0 = ProcCpuNs();
            act_ctx0 = CtxSwitches();
        }
    };
    const auto leave_active = [&]() {
        if (active) {
            active_ns += NowNs() - act_t0;
            active_cpu_ns += ProcCpuNs() - act_cpu0;
            active_ctxsw += CtxSwitches() - act_ctx0;
            active = false;
        }
    };

    while (handled < total) {
        if (sh->stop.load(std::memory_order_relaxed) != 0)
            break;
        if (sh->round_active.load(std::memory_order_acquire) == 0) {
            // 轮间挂起：让出核，父进程才能在门限窗口里看到"这个核上还有没有别人"。
            leave_active();
            SleepNs(200ull * 1000);
            continue;
        }
        enter_active();

        const uint64_t published = ring.latest_seq();
        if (published <= expected) {
            if (cfg.modality == Modality::kNotify) {
                armed_sleep = true;
                const int rc = sem_wait(&sh->sem);
                if (rc != 0 && errno != EINTR) {
                    std::printf("  [reader] sem_wait: %s\n", std::strerror(errno));
                    break;
                }
            } else {
                ++empty_polls;
                if ((empty_polls & 8191u) == 0)
                    ring.Touch(me);
                CpuRelax();
            }
            continue;
        }

        // kLatest 允许跳过中间帧；kQueue 按序消费，不跳过。
        if (cfg.delivery == DeliveryMode::kLatest && published - 1 > expected) {
            missed += published - 1 - expected;
            expected = published - 1;
        }
        const uint64_t seq = expected;
        const uint64_t t_vis = NowNs();

        const uint32_t cpu = static_cast<uint32_t>(sched_getcpu());
        if (last_cpu != 0xFFFFFFFFu && cpu != last_cpu)
            ++migrations;
        last_cpu = cpu;

        uint64_t t_full = 0;
        bool have_full = false;
        bool good = true;

        if (cfg.full == FullMode::kCopy) {
            uint64_t got = 0;
            const ReadStatus st = cfg.delivery == DeliveryMode::kLatest
                                      ? ring.ReadLatest(me, copy_buf.data(), copy_buf.size(), &got)
                                      : ring.ReadNext(me, copy_buf.data(), copy_buf.size(), &got);
            t_full = NowNs();
            if (st == ReadStatus::kEmpty) {
                // 帧在判定与读取之间被消费掉（极少见）：跳到最新，别原地打转。
                expected = ring.latest_seq();
                good = false;
            } else if (st != ReadStatus::kOk) {
                ++torn;
                good = false;
            } else if (got != seq) {
                ++mismatched;
                good = false;
            } else {
                have_full = true;
            }
        } else if (cfg.full == FullMode::kTouch) {
            const void* p = nullptr;
            size_t len = 0;
            uint64_t got = 0;
            const ReadStatus st = ring.BorrowNext(me, &p, &len, &got);
            if (st == ReadStatus::kEmpty) {
                expected = ring.latest_seq();
                good = false;
            } else if (st != ReadStatus::kOk) {
                ++torn;
                good = false;
            } else if (got != seq) {
                ++mismatched;
                good = false;
                ring.ReleaseBorrow(me);
            } else {
                const auto* q = static_cast<const uint64_t*>(p);
                uint64_t sum = 0;
                for (size_t i = 0; i < len / sizeof(uint64_t); ++i)
                    sum += q[i];
                t_full = NowNs();
                ring.ReleaseBorrow(me);
                if (sum == 0x5A5A5A5A5A5A5A5Aull)  // 防优化；正常数据不会命中
                    ++mismatched;
                have_full = true;
            }
        } else if (cfg.crc != CrcMode::kNone) {
            const void* p = nullptr;
            size_t len = 0;
            uint64_t got = 0;
            const ReadStatus st = ring.BorrowNext(me, &p, &len, &got);
            if (st == ReadStatus::kEmpty) {
                expected = ring.latest_seq();
                good = false;
            } else if (st != ReadStatus::kOk) {
                ++torn;
                good = false;
            } else if (got != seq) {
                ++mismatched;
                good = false;
                ring.ReleaseBorrow(me);
            } else {
                const auto* base = static_cast<const uint8_t*>(p);
                bool ok = true;
                if (cfg.crc == CrcMode::kHw) {
                    ok = VerifyFramesHw(base, static_cast<uint32_t>(seq));
                } else {
                    for (size_t f = 0; f < kFrameCount; ++f) {
                        const uint8_t* payload = nullptr;
                        size_t payload_len = 0;
                        const auto v = checkers[f].Verify(base + f * kFrameBytes, kFrameBytes,
                                                          &payload, &payload_len);
                        if (v != keel::e2e::Verdict::kOk)
                            ok = false;
                    }
                }
                t_full = NowNs();
                ring.ReleaseBorrow(me);
                if (!ok)
                    ++bad_verify;
                sh->lat_verify[seq] = t_full - sh->ts_commit[seq];
                sh->have_verify[seq] = ok ? 1 : 0;
            }
        }

        if (good) {
            sh->lat_vis[seq] = t_vis - sh->ts_commit[seq];
            sh->lat_total[seq] = t_vis - sh->ts_ready[seq];
            sh->have_vis[seq] = 1;
            if (have_full) {
                sh->lat_full[seq] = t_full - sh->ts_commit[seq];
                sh->have_full[seq] = 1;
            }
            if (armed_sleep)
                ++sleep_hits;
            else
                ++spin_hits;
            armed_sleep = false;
            ++handled;
        }
        expected = seq + 1;
        ring.Touch(me);
    }

    sh->handled.store(handled, std::memory_order_relaxed);
    sh->missed.store(missed, std::memory_order_relaxed);
    sh->torn.store(torn, std::memory_order_relaxed);
    sh->mismatched.store(mismatched, std::memory_order_relaxed);
    sh->bad_verify.store(bad_verify, std::memory_order_relaxed);
    leave_active();
    sh->rd_wall_ns.store(active_ns, std::memory_order_relaxed);
    sh->rd_cpu_ns.store(active_cpu_ns, std::memory_order_relaxed);
    sh->rd_ctxsw.store(active_ctxsw, std::memory_order_relaxed);
    sh->rd_migrations.store(migrations, std::memory_order_relaxed);
    sh->rd_spin_hits.store(spin_hits, std::memory_order_relaxed);
    sh->rd_sleep_hits.store(sleep_hits, std::memory_order_relaxed);
    ring.DetachReader(me);
    return 0;
}

// ------------------------------------------------------------------ 写侧

struct RoundStats {
    int round = 0;
    size_t expected = 0;
    size_t n_vis = 0;
    size_t n_full = 0;
    size_t n_verify = 0;
    Summary vis, total, full, verify, prep;
    double load_before = 0;
    double load_after = 0;
    double gate_wait_s = 0;
    bool gate_ok = false;
    uint64_t overruns = 0;
    uint64_t missed = 0;
};

struct ConfigResult {
    std::string label;
    Config cfg;
    std::vector<RoundStats> rounds;
    Summary vis_agg, total_agg, full_agg, verify_agg, prep_agg;
    double vis_p99_med = 0, vis_p99_min = 0, vis_p99_max = 0;
    double total_p99_med = 0, full_p99_med = 0, verify_p99_med = 0, prep_p99_med = 0;
    uint64_t handled = 0, requested = 0, missed = 0, torn = 0, mismatched = 0, bad_verify = 0;
    uint64_t overruns = 0, publish_fail = 0;
    double reader_cpu_pct = 0;
    double ctx_per_msg = 0;
    double achieved_hz = 0;
    double wall_s = 0;
    double load_before = 0, load_after = 0;
    int rt_errno = 0, rt_errno_reader = 0, mlock_errno = 0, pin_errno = 0;
    uint64_t migrations = 0;
    bool child_ok = false;
    int valid_rounds = 0;
    /// 非空 = 这一档**没有**产生可引用的数字（环境不满足）。顶层据此 exit 3 / [skip]。
    std::string na_reason;
};

std::vector<uint64_t> Collect(int round, size_t per_round, const uint64_t* arr,
                              const uint8_t* flag) {
    std::vector<uint64_t> v;
    v.reserve(per_round);
    const size_t base = static_cast<size_t>(round) * per_round;
    for (size_t i = 0; i < per_round; ++i) {
        const size_t s = base + i;
        if (flag == nullptr || flag[s] != 0)
            v.push_back(arr[s]);
    }
    return v;
}

RoundStats ComputeRound(const Config& cfg, const Shared* sh, int round, double load_before,
                        double load_after, bool gate_ok, double gate_wait, uint64_t overruns) {
    RoundStats r;
    r.round = round;
    r.expected = static_cast<size_t>(cfg.samples);
    r.load_before = load_before;
    r.load_after = load_after;
    r.gate_ok = gate_ok;
    r.gate_wait_s = gate_wait;
    r.overruns = overruns;
    const size_t base = static_cast<size_t>(round) * r.expected;

    std::vector<uint64_t> vis, total, full, verify, prep;
    vis.reserve(r.expected);
    total.reserve(r.expected);
    full.reserve(r.expected);
    verify.reserve(r.expected);
    prep.reserve(r.expected);
    for (size_t i = 0; i < r.expected; ++i) {
        const size_t s = base + i;
        prep.push_back(sh->prep_ns[s]);
        if (sh->have_vis[s] == 0) {
            ++r.missed;
            continue;
        }
        vis.push_back(sh->lat_vis[s]);
        total.push_back(sh->lat_total[s]);
        if (sh->have_full[s] != 0)
            full.push_back(sh->lat_full[s]);
        if (sh->have_verify[s] != 0)
            verify.push_back(sh->lat_verify[s]);
    }
    r.n_vis = vis.size();
    r.n_full = full.size();
    r.n_verify = verify.size();
    r.vis = Summarize(std::move(vis));
    r.total = Summarize(std::move(total));
    r.full = Summarize(std::move(full));
    r.verify = Summarize(std::move(verify));
    r.prep = Summarize(std::move(prep));
    return r;
}

void PrintSummaryLine(const char* tag, const Summary& s) {
    if (s.n == 0) {
        std::printf("  %-7s n=0", tag);
        return;
    }
    std::printf("  %-7s n=%-4zu p50=%8.2f p99=%8.2f p99.9=%9.2f max=%10.2f", tag, s.n, s.p50, s.p99,
                s.p999, s.max);
}

bool RunConfig(const Config& cfg_in, ConfigResult* out) {
    Config cfg = cfg_in;
    const size_t total = static_cast<size_t>(cfg.rounds) * static_cast<size_t>(cfg.samples);
    if (total > kMaxSamples) {
        std::printf("  [config] %s: %zu samples > %zu, increase kMaxSamples\n", cfg.label.c_str(),
                    total, kMaxSamples);
        return false;
    }

    ChannelOptions opts;
    opts.name = cfg.channel;
    opts.payload_bytes = kPayload;
    opts.depth = kDepth;
    opts.max_subscribers = kMaxReaders;
    opts.delivery = cfg.delivery == DeliveryMode::kQueue ? Delivery::kQueue : Delivery::kLatest;
    opts.lease_timeout_ns = kLeaseNs;

    auto pub = Publisher::Create(opts);
    if (!pub.has_value()) {
        std::printf("  [config] %s: Publisher::Create failed: %s\n", cfg.label.c_str(),
                    std::strerror(errno));
        return false;
    }

    const size_t sh_bytes = sizeof(Shared);
    Shared* sh = static_cast<Shared*>(
        mmap(nullptr, sh_bytes, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
    if (sh == MAP_FAILED) {
        std::printf("  [config] mmap Shared failed: %s\n", std::strerror(errno));
        return false;
    }
    new (sh) Shared();
    sem_init(&sh->sem, 1, 0);
    sh->total.store(total, std::memory_order_relaxed);
    PreTouchBytes(sh, sh_bytes);
    PreTouchRing(cfg.channel);

    ConfigResult res;
    res.label = cfg.label;
    res.cfg = cfg;
    res.requested = total;
    res.load_before = LoadAvg1();

    if (PinToCpu(cfg.cpu_pub) != 0)
        res.pin_errno = errno;
    res.rt_errno = TryRealtime();
    res.mlock_errno = TryMlockall();

    std::vector<std::byte> src(kPayload);
    {
        uint64_t x = 0x1234567890ABCDEFull;
        auto* q = reinterpret_cast<uint8_t*>(src.data());
        for (size_t i = 0; i < kPayload; ++i) {
            x = x * 6364136223846793005ull + 1442695040888963407ull;
            q[i] = static_cast<uint8_t>(x >> 56);
        }
    }
    std::vector<std::byte> sealed(kPayload);

    std::vector<double> round_load_before(static_cast<size_t>(cfg.rounds), 0.0);
    std::vector<double> round_load_after(static_cast<size_t>(cfg.rounds), 0.0);
    std::vector<double> round_gate_wait(static_cast<size_t>(cfg.rounds), 0.0);
    std::vector<uint8_t> round_gate_ok(static_cast<size_t>(cfg.rounds), 0);
    std::vector<uint64_t> round_overruns(static_cast<size_t>(cfg.rounds), 0);

    const uint64_t wall0 = NowNs();
    const pid_t child = fork();
    if (child == 0) {
        alarm(900);
        const int rc = RunReader(cfg, sh, cfg.channel);
        std::fflush(stdout);
        _exit(rc);
    }
    if (child < 0) {
        std::printf("  [config] fork failed: %s\n", std::strerror(errno));
        munmap(sh, sh_bytes);
        return false;
    }

    bool ready = false;
    for (int i = 0; i < 500; ++i) {
        if (sh->reader_ready.load(std::memory_order_acquire) != 0) {
            ready = true;
            break;
        }
        SleepNs(1000000);
    }
    if (!ready) {
        std::printf("  [config] %s: reader never became ready\n", cfg.label.c_str());
        kill(child, SIGKILL);
        int st = 0;
        waitpid(child, &st, 0);
        munmap(sh, sh_bytes);
        return false;
    }
    SleepNs(20ull * 1000 * 1000);

    uint64_t hard_deadline = NowNs() + total * cfg.period_ns * 2ull + 30000000000ull;
    uint64_t next = NowNs() + cfg.period_ns;
    uint64_t overruns = 0;
    uint64_t publish_fail = 0;
    uint64_t gate_total_ns = 0;
    const uint64_t pub_wall0 = NowNs();
    const CrcFn crc = CrcFor(cfg.crc);
    bool aborted = false;
    // 连续多少轮过不了门限就收工。再等下去只是把同一个失败乘上轮数：rk3588 上
    // "每档 90 s 的 cpu pick + 每轮 10 s 的 gate" 就是这么把 2 个档拖成 208 s 的。
    constexpr int kMaxGateMisses = 2;
    int gate_misses = 0;
    int gate_rounds_ok = 0;
    bool gate_gave_up = false;
    double gate_busy_best_pub = 1.0, gate_busy_best_read = 1.0;

    for (size_t s = 0; s < total; ++s) {
        if (s % static_cast<size_t>(cfg.samples) == 0) {
            const size_t round_idx = s / static_cast<size_t>(cfg.samples);
            // 轮间门限：读者挂起 → 只看我们要用的两个核忙不忙 → 静了才开跑。
            // **预先声明**：gate 超时的轮次仍然记账但不参与判定（见文档）。
            sh->round_active.store(0, std::memory_order_release);
            SleepNs(20ull * 1000 * 1000);  // 等读者真正挂起
            const uint64_t w0 = NowNs();
            bool gate_ok = false;
            double bp = 1.0, br = 1.0;
            for (;;) {
                gate_ok = CpusQuiet(cfg.cpu_pub, cfg.cpu_read, cfg.max_cpu_busy, &bp, &br);
                gate_busy_best_pub = std::min(gate_busy_best_pub, bp);
                gate_busy_best_read = std::min(gate_busy_best_read, br);
                if (gate_ok && (cfg.max_load <= 0 || LoadAvg1() <= cfg.max_load))
                    break;
                if (NowNs() - w0 > static_cast<uint64_t>(cfg.gate_timeout_s) * 1000000000ull)
                    break;
                SleepNs(500ull * 1000 * 1000);
            }
            round_gate_ok[round_idx] = gate_ok;
            round_gate_wait[round_idx] = static_cast<double>(NowNs() - w0) / 1e9;
            gate_total_ns += (NowNs() - w0) + 22ull * 1000 * 1000;  // 等待 + 两次固定 sleep
            if (gate_ok) {
                ++gate_rounds_ok;
                gate_misses = 0;
            } else {
                ++gate_misses;
                std::printf(
                    "  [gate] round %zu timeout %.0fs: pub=cpu%d %.0f%% read=cpu%d %.0f%%\n",
                    round_idx, round_gate_wait[round_idx], cfg.cpu_pub, bp * 100.0, cfg.cpu_read,
                    br * 100.0);
                if (gate_misses >= kMaxGateMisses) {
                    // 这一轮**不开跑**：门限没过的轮次产出的数字已经预先判定不可用，
                    // 再花 samples × period 去跑它没有意义。直接收工，由顶层报 N/A。
                    gate_gave_up = true;
                    aborted = true;
                    std::printf("  [gate] %d 轮连续过不了门限，提前收工（后面的轮次不会更好）\n",
                                gate_misses);
                    break;
                }
            }
            sh->round_active.store(1, std::memory_order_release);
            SleepNs(2ull * 1000 * 1000);
            round_load_before[round_idx] = LoadAvg1();
            next = NowNs() + cfg.period_ns;
            hard_deadline = NowNs() + (total - s) * cfg.period_ns * 2ull + 30000000000ull;
        }

        for (;;) {
            const uint64_t now = NowNs();
            if (now >= next)
                break;
            if (now > hard_deadline) {
                aborted = true;
                break;
            }
        }
        if (aborted)
            break;
        {
            const uint64_t now = NowNs();
            if (now > next + cfg.period_ns) {
                ++overruns;
                ++round_overruns[s / static_cast<size_t>(cfg.samples)];
                next = now;
            }
            next += cfg.period_ns;
        }

        const uint64_t t_ready = NowNs();
        uint64_t t_commit = 0;
        bool ok = false;

        if (cfg.path == Path::kPublish) {
            const std::byte* data = src.data();
            if (cfg.crc != CrcMode::kNone) {
                SealAllInPlace(sealed.data(), src.data(), crc, static_cast<uint32_t>(s));
                data = sealed.data();
            }
            t_commit = NowNs();
            ok = pub->Publish(data, kPayload);
            while (!ok && NowNs() < hard_deadline) {
                // kQueue 环满：读者还在读上一帧。Publish 的 kFull 无副作用，直接重试。
                std::this_thread::yield();
                ok = pub->Publish(data, kPayload);
            }
        } else {
            // 用 LoanSlotEx + 栈上句柄，而不是 LoanSlot 的 optional：
            // GCC 13 在 -O2 -Werror 下会对 optional<Loan> 的析构路径报
            // -Wmaybe-uninitialized（只发生在整个调用链被内联时），这是编译器误报，
            // 但本仓库要求零警告，所以绕开它。
            Publisher::Loan loan;
            keel::dp::LoanStatus st = pub->LoanSlotEx(kPayload, &loan);
            while (st != keel::dp::LoanStatus::kOk && NowNs() < hard_deadline) {
                std::this_thread::yield();
                st = pub->LoanSlotEx(kPayload, &loan);
            }
            if (st == keel::dp::LoanStatus::kOk) {
                if (cfg.crc != CrcMode::kNone)
                    SealAllInPlace(loan.data, src.data(), crc, static_cast<uint32_t>(s));
                else
                    std::memcpy(loan.data, src.data(), kPayload);
                t_commit = NowNs();
                ok = pub->Commit(loan);
            }
            if (t_commit == 0)
                t_commit = NowNs();
        }

        sh->ts_ready[s] = t_ready;
        sh->ts_commit[s] = t_commit;
        sh->prep_ns[s] = t_commit - t_ready;
        if (!ok)
            ++publish_fail;

        if (cfg.modality == Modality::kNotify)
            sem_post(&sh->sem);

        if ((s + 1) % static_cast<size_t>(cfg.samples) == 0)
            round_load_after[s / static_cast<size_t>(cfg.samples)] = LoadAvg1();
    }
    const uint64_t pub_wall_ns = NowNs() - pub_wall0;

    // 等读者把样本收完；收不完也要停，别把整批数据拖死。提前收工时读者永远收不满
    // total，直接跳过这段等待（原来会白等 6000 × 2 ms = 12 s）。
    bool complete = false;
    if (!aborted) {
        for (int i = 0; i < 6000; ++i) {
            if (sh->handled.load(std::memory_order_relaxed) >= total) {
                complete = true;
                break;
            }
            if (NowNs() > hard_deadline)
                break;
            SleepNs(2000000);
        }
    }
    sh->stop.store(1, std::memory_order_relaxed);
    sem_post(&sh->sem);

    int status = 0;
    int code = -999;
    for (int i = 0; i < 3000; ++i) {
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

    res.child_ok = (code == 0 && complete);
    res.handled = sh->handled.load(std::memory_order_relaxed);
    res.missed = sh->missed.load(std::memory_order_relaxed);
    res.torn = sh->torn.load(std::memory_order_relaxed);
    res.mismatched = sh->mismatched.load(std::memory_order_relaxed);
    res.bad_verify = sh->bad_verify.load(std::memory_order_relaxed);
    res.overruns = overruns;
    res.publish_fail = publish_fail;
    res.rt_errno_reader = sh->rt_errno.load(std::memory_order_relaxed);
    if (res.mlock_errno == 0)
        res.mlock_errno = sh->mlock_errno.load(std::memory_order_relaxed);
    if (res.pin_errno == 0)
        res.pin_errno = sh->pin_errno.load(std::memory_order_relaxed);
    res.migrations = sh->rd_migrations.load(std::memory_order_relaxed);
    res.wall_s = static_cast<double>(NowNs() - wall0) / 1e9;

    const uint64_t rd_cpu = sh->rd_cpu_ns.load(std::memory_order_relaxed);
    const uint64_t rd_wall = sh->rd_wall_ns.load(std::memory_order_relaxed);
    const uint64_t ctx = sh->rd_ctxsw.load(std::memory_order_relaxed);
    res.reader_cpu_pct =
        rd_wall > 0 ? 100.0 * static_cast<double>(rd_cpu) / static_cast<double>(rd_wall) : 0;
    res.ctx_per_msg =
        res.handled > 0 ? static_cast<double>(ctx) / static_cast<double>(res.handled) : 0;
    res.achieved_hz = pub_wall_ns > gate_total_ns
                          ? static_cast<double>(res.handled) * 1e9 /
                                static_cast<double>(pub_wall_ns - gate_total_ns)
                          : 0;

    // 每轮统计（子进程已退出，父进程统一读，无竞争）。
    for (int r = 0; r < cfg.rounds; ++r) {
        RoundStats rs = ComputeRound(
            cfg, sh, r, round_load_before[static_cast<size_t>(r)],
            round_load_after[static_cast<size_t>(r)], round_gate_ok[static_cast<size_t>(r)] != 0,
            round_gate_wait[static_cast<size_t>(r)], round_overruns[static_cast<size_t>(r)]);
        res.rounds.push_back(rs);
        if (rs.gate_ok && rs.overruns == 0)
            ++res.valid_rounds;
    }
    res.load_after = LoadAvg1();

    // 三态：一轮都没过门限 → 这一档"测不出来"，不是"测出来很好"。把原因写清楚，
    // 顶层据此 exit 3（--plan smoke 例外：[skip] + exit 0）。数字照旧打印在下面供
    // 诊断，但**不落盘**，也不允许被当成结论引用。
    if (res.valid_rounds == 0) {
        char why[400];
        if (gate_rounds_ok == 0) {
            std::snprintf(why, sizeof(why),
                          "静默门限 %d 轮一次都没过：两个核的忙碌率没有低于 %.0f%%"
                          "（等待期内最好的一对 cpu%d %.0f%% / cpu%d %.0f%%；每轮预算 %d s%s）",
                          cfg.rounds, cfg.max_cpu_busy * 100.0, cfg.cpu_pub,
                          gate_busy_best_pub * 100.0, cfg.cpu_read, gate_busy_best_read * 100.0,
                          cfg.gate_timeout_s, gate_gave_up ? "，已提前收工" : "");
        } else {
            std::snprintf(
                why, sizeof(why), "过门限的轮次全被写者错拍污染：ovr=%llu（%d/%d 轮过门限）",
                static_cast<unsigned long long>(res.overruns), gate_rounds_ok, cfg.rounds);
        }
        res.na_reason = why;
    }

    // 跨轮聚合：先对每轮取分位数，再对轮取中位数（任务要求"每轮取中位"）。
    // 只取"门限通过且写者没被饿死"的轮次；一轮都没有时退回全体并标 INCONCLUSIVE。
    const bool use_all = res.valid_rounds == 0;
    std::vector<double> v99, t99, f99, e99, p99s;
    std::vector<uint64_t> all_vis, all_total, all_full, all_verify, all_prep;
    for (const RoundStats& r : res.rounds) {
        if (!use_all && (!r.gate_ok || r.overruns != 0))
            continue;  // 预先声明：gate 超时或写者被饿死的轮次不进判定
        v99.push_back(r.vis.p99);
        t99.push_back(r.total.p99);
        if (r.full.n > 0)
            f99.push_back(r.full.p99);
        if (r.verify.n > 0)
            e99.push_back(r.verify.p99);
        p99s.push_back(r.prep.p99);

        const size_t per = static_cast<size_t>(cfg.samples);
        for (uint64_t x : Collect(r.round, per, sh->lat_vis, sh->have_vis))
            all_vis.push_back(x);
        for (uint64_t x : Collect(r.round, per, sh->lat_total, sh->have_vis))
            all_total.push_back(x);
        for (uint64_t x : Collect(r.round, per, sh->lat_full, sh->have_full))
            all_full.push_back(x);
        for (uint64_t x : Collect(r.round, per, sh->lat_verify, sh->have_verify))
            all_verify.push_back(x);
        for (uint64_t x : Collect(r.round, per, sh->prep_ns, nullptr))
            all_prep.push_back(x);
    }
    res.vis_p99_med = Median(v99);
    res.total_p99_med = Median(t99);
    res.full_p99_med = Median(f99);
    res.verify_p99_med = Median(e99);
    res.prep_p99_med = Median(p99s);
    if (!v99.empty()) {
        res.vis_p99_min = *std::min_element(v99.begin(), v99.end());
        res.vis_p99_max = *std::max_element(v99.begin(), v99.end());
    }
    res.vis_agg = Summarize(std::move(all_vis));
    res.total_agg = Summarize(std::move(all_total));
    res.full_agg = Summarize(std::move(all_full));
    res.verify_agg = Summarize(std::move(all_verify));
    res.prep_agg = Summarize(std::move(all_prep));

    for (const RoundStats& r : res.rounds) {
        std::printf("  round %-2d", r.round);
        PrintSummaryLine("L_vis", r.vis);
        std::printf("\n");
        if (r.n_full > 0) {
            std::printf("           ");
            PrintSummaryLine("L_full", r.full);
            std::printf("\n");
        }
        if (r.n_verify > 0) {
            std::printf("           ");
            PrintSummaryLine("L_e2e", r.verify);
            std::printf("\n");
        }
        std::printf(
            "           prep p50=%.2f p99=%.2f  missed=%llu  load1=%.2f->%.2f  gate=%.1fs %s\n",
            r.prep.p50, r.prep.p99, static_cast<unsigned long long>(r.missed), r.load_before,
            r.load_after, r.gate_wait_s,
            (r.gate_ok && r.overruns == 0) ? "[valid]" : "[INVALID: gate/ovr]");
    }
    std::printf(
        "  AGG       %s valid=%d/%d  L_vis p99(med)=%.2f [%.2f..%.2f]  L_total p99(med)=%.2f  ",
        use_all ? "N/A（数字不可引用）" : "ok", res.valid_rounds, cfg.rounds, res.vis_p99_med,
        res.vis_p99_min, res.vis_p99_max, res.total_p99_med);
    if (res.full_agg.n > 0)
        std::printf("L_full p99(med)=%.2f  ", res.full_p99_med);
    if (res.verify_agg.n > 0)
        std::printf("L_e2e p99(med)=%.2f  ", res.verify_p99_med);
    std::printf("prep p99(med)=%.2f\n", res.prep_p99_med);
    std::printf(
        "            handled=%llu/%zu missed=%llu torn=%llu mismatch=%llu bad_verify=%llu "
        "ovr=%llu pfail=%llu cpu=%.1f%% ctx/msg=%.3f hz=%.1f wall=%.1fs rt=%d/%d mlock=%d "
        "migr=%llu\n",
        static_cast<unsigned long long>(res.handled), total,
        static_cast<unsigned long long>(res.missed), static_cast<unsigned long long>(res.torn),
        static_cast<unsigned long long>(res.mismatched),
        static_cast<unsigned long long>(res.bad_verify),
        static_cast<unsigned long long>(res.overruns),
        static_cast<unsigned long long>(res.publish_fail), res.reader_cpu_pct, res.ctx_per_msg,
        res.achieved_hz, res.wall_s, res.rt_errno, res.rt_errno_reader, res.mlock_errno,
        static_cast<unsigned long long>(res.migrations));
    if (!res.na_reason.empty())
        std::printf("  N/A: %s\n", res.na_reason.c_str());

    sem_destroy(&sh->sem);
    munmap(sh, sh_bytes);
    *out = std::move(res);
    return true;
}

// ------------------------------------------------------------------ JSON

void JsonString(FILE* f, const std::string& s) {
    std::fputc('"', f);
    for (char c : s) {
        if (c == '"' || c == '\\')
            std::fputc('\\', f);
        std::fputc(c, f);
    }
    std::fputc('"', f);
}

void JsonSummary(FILE* f, const Summary& s) {
    std::fprintf(f,
                 "{\"n\":%zu,\"p50\":%.3f,\"p90\":%.3f,\"p99\":%.3f,\"p99_9\":%.3f,\"max\":%.3f,"
                 "\"mean\":%.3f,\"gt10us\":%.5f,\"gt100us\":%.5f,\"gt1ms\":%.6f}",
                 s.n, s.p50, s.p90, s.p99, s.p999, s.max, s.mean, s.gt10, s.gt100, s.gt1ms);
}

void WriteJson(const std::string& path, const std::vector<ConfigResult>& results,
               const std::string& env_json) {
    if (path.empty())
        return;
    FILE* f = std::fopen(path.c_str(), "w");
    if (f == nullptr) {
        std::printf("cannot write %s: %s\n", path.c_str(), std::strerror(errno));
        return;
    }
    std::fprintf(f, "{\n  \"tool\": \"lat_1mb\",\n  \"payload_bytes\": %zu,\n  \"env\": %s,\n",
                 kPayload, env_json.c_str());
    std::fprintf(f, "  \"configs\": [\n");
    for (size_t i = 0; i < results.size(); ++i) {
        const ConfigResult& r = results[i];
        const Config& c = r.cfg;
        std::fprintf(f, "    {\"label\": ");
        JsonString(f, r.label);
        std::fprintf(f,
                     ", \"path\": \"%s\", \"delivery\": \"%s\", \"modality\": \"%s\", "
                     "\"full\": \"%s\", \"crc\": \"%s\", \"seal_copy\": %s, "
                     "\"rounds_requested\": %d, \"samples_per_round\": %d, \"period_ns\": %llu, "
                     "\"cpu_pub\": %d, \"cpu_read\": %d,\n",
                     PathName(c.path), DeliveryName(c.delivery), ModalityName(c.modality),
                     FullName(c.full), CrcName(c.crc), c.seal_copy ? "true" : "false", c.rounds,
                     c.samples, static_cast<unsigned long long>(c.period_ns), c.cpu_pub,
                     c.cpu_read);
        std::fprintf(
            f,
            "     \"requests\": %llu, \"handled\": %llu, \"missed\": %llu, "
            "\"torn\": %llu, \"mismatched\": %llu, \"bad_verify\": %llu, "
            "\"overruns\": %llu, \"publish_fail\": %llu, \"child_ok\": %s, "
            "\"valid_rounds\": %d, \"inconclusive\": %s,\n",
            static_cast<unsigned long long>(r.requested),
            static_cast<unsigned long long>(r.handled), static_cast<unsigned long long>(r.missed),
            static_cast<unsigned long long>(r.torn), static_cast<unsigned long long>(r.mismatched),
            static_cast<unsigned long long>(r.bad_verify),
            static_cast<unsigned long long>(r.overruns),
            static_cast<unsigned long long>(r.publish_fail), r.child_ok ? "true" : "false",
            r.valid_rounds, r.valid_rounds == 0 ? "true" : "false");
        std::fprintf(f,
                     "     \"reader_cpu_pct\": %.2f, \"ctx_per_msg\": %.4f, \"achieved_hz\": %.1f, "
                     "\"wall_s\": %.3f, \"load_before\": %.2f, \"load_after\": %.2f, "
                     "\"rt_errno_pub\": %d, \"rt_errno_reader\": %d, \"mlock_errno\": %d, "
                     "\"pin_errno\": %d, \"migrations\": %llu,\n",
                     r.reader_cpu_pct, r.ctx_per_msg, r.achieved_hz, r.wall_s, r.load_before,
                     r.load_after, r.rt_errno, r.rt_errno_reader, r.mlock_errno, r.pin_errno,
                     static_cast<unsigned long long>(r.migrations));
        std::fprintf(f,
                     "     \"agg\": {\"vis_p99_med\": %.3f, \"vis_p99_min\": %.3f, "
                     "\"vis_p99_max\": %.3f, \"total_p99_med\": %.3f, \"full_p99_med\": %.3f, "
                     "\"verify_p99_med\": %.3f, \"prep_p99_med\": %.3f, \"vis\": ",
                     r.vis_p99_med, r.vis_p99_min, r.vis_p99_max, r.total_p99_med, r.full_p99_med,
                     r.verify_p99_med, r.prep_p99_med);
        JsonSummary(f, r.vis_agg);
        std::fprintf(f, ", \"total\": ");
        JsonSummary(f, r.total_agg);
        std::fprintf(f, ", \"full\": ");
        JsonSummary(f, r.full_agg);
        std::fprintf(f, ", \"verify\": ");
        JsonSummary(f, r.verify_agg);
        std::fprintf(f, ", \"prep\": ");
        JsonSummary(f, r.prep_agg);
        std::fprintf(f, "},\n     \"rounds\": [\n");
        for (size_t k = 0; k < r.rounds.size(); ++k) {
            const RoundStats& rs = r.rounds[k];
            std::fprintf(f,
                         "       {\"round\": %d, \"n\": %zu, \"n_full\": %zu, \"n_verify\": %zu, "
                         "\"missed\": %llu, \"load1_before\": %.2f, \"load1_after\": %.2f, "
                         "\"gate_s\": %.2f, \"gate_ok\": %s, \"overruns\": %llu, \"vis\": ",
                         rs.round, rs.n_vis, rs.n_full, rs.n_verify,
                         static_cast<unsigned long long>(rs.missed), rs.load_before, rs.load_after,
                         rs.gate_wait_s, rs.gate_ok ? "true" : "false",
                         static_cast<unsigned long long>(rs.overruns));
            JsonSummary(f, rs.vis);
            std::fprintf(f, ", \"total\": ");
            JsonSummary(f, rs.total);
            std::fprintf(f, ", \"full\": ");
            JsonSummary(f, rs.full);
            std::fprintf(f, ", \"verify\": ");
            JsonSummary(f, rs.verify);
            std::fprintf(f, ", \"prep\": ");
            JsonSummary(f, rs.prep);
            std::fprintf(f, "}%s\n", k + 1 == r.rounds.size() ? "" : ",");
        }
        std::fprintf(f, "     ]}%s\n", i + 1 == results.size() ? "" : ",");
    }
    std::fprintf(f, "  ]\n}\n");
    std::fclose(f);
    std::printf("json written: %s (%zu configs)\n", path.c_str(), results.size());
}

// ------------------------------------------------------------------ 自检

int SelfTest() {
    int checks = 0;
    int fails = 0;
    auto check = [&](bool ok, const char* what) {
        ++checks;
        if (!ok) {
            ++fails;
            std::printf("  FAIL %s\n", what);
        }
    };

    std::vector<std::byte> payload(kFramePayload);
    for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = static_cast<std::byte>(i * 37u + 11u);

    // [1] SealFrameInPlace 与 e2e::Seal 逐字节相同，且 Checker 接受。
    for (size_t len : {size_t{0}, size_t{1}, size_t{13}, size_t{1024}, kFramePayload}) {
        std::vector<uint8_t> a(kFrameBytes, 0);
        std::vector<uint8_t> b(kFrameBytes, 0);
        const size_t n = keel::e2e::Seal(a.data(), a.size(), payload.data(), len, 0x77, 42);
        check(n == keel::e2e::kHeaderSize + len, "e2e::Seal 返回值");
        SealFrameInPlace(b.data(), payload.data(), len, 0x77, 42, CrcTable);
        check(std::memcmp(a.data(), b.data(), n) == 0, "SealFrameInPlace == e2e::Seal");
        keel::e2e::Checker chk(0x77, 42);
        const uint8_t* p = nullptr;
        size_t plen = 0;
        check(chk.Verify(b.data(), n, &p, &plen) == keel::e2e::Verdict::kOk,
              "Checker 接受封好的帧");
        check(plen == len, "Checker 交出的长度");
    }

    // [2] 16 片 1 MiB：Checker 逐片通过。
    std::vector<std::byte> big(kPayload);
    for (size_t i = 0; i < big.size(); ++i)
        big[i] = static_cast<std::byte>(i * 131u + 7u);
    std::vector<std::byte> sealed(kPayload);
    SealAllInPlace(sealed.data(), big.data(), CrcTable, 0);
    {
        std::vector<keel::e2e::Checker> checkers;
        checkers.reserve(kFrameCount);
        for (size_t f = 0; f < kFrameCount; ++f)
            checkers.emplace_back(static_cast<uint16_t>(kFirstDataId + f), 0);
        bool all_ok = true;
        for (size_t f = 0; f < kFrameCount; ++f) {
            const auto* base = reinterpret_cast<const uint8_t*>(sealed.data());
            const uint8_t* p = nullptr;
            size_t plen = 0;
            if (checkers[f].Verify(base + f * kFrameBytes, kFrameBytes, &p, &plen) !=
                keel::e2e::Verdict::kOk)
                all_ok = false;
        }
        check(all_ok, "16 片 Checker 全部通过");
    }

    // [3] 表实现 vs 硬件实现（值必须相同）。
    if (g_hw_crc) {
        std::vector<std::byte> hw(kPayload);
        SealAllInPlace(hw.data(), big.data(), CrcHw, 0);
        check(std::memcmp(sealed.data(), hw.data(), kPayload) == 0,
              "表 CRC == SSE4.2 CRC（16 片）");
        check(VerifyFramesHw(reinterpret_cast<const uint8_t*>(sealed.data()), 0),
              "VerifyFramesHw 接受表实现封的帧");
    } else {
        std::printf("  [skip] 本机无 SSE4.2，硬件 CRC 交叉验证跳过\n");
    }

    std::printf("\nselftest: %d/%d checks passed\n", checks - fails, checks);
    return fails == 0 ? 0 : 1;
}

// ------------------------------------------------------------------ CRC 吞吐

struct CrcProbe {
    bool hw = false;
    double table_gbs = 0, hw1_gbs = 0, hw4_gbs = 0;
    double table_us = 0, hw1_us = 0, hw4_us = 0;
    bool agree = true;
};

CrcProbe RunCrcProbe(int iters) {
    CrcProbe r;
    r.hw = g_hw_crc;
    std::vector<uint8_t> buf(kPayload);
    for (size_t i = 0; i < buf.size(); ++i)
        buf[i] = static_cast<uint8_t>(i * 29u + 5u);

    std::vector<double> t_table, t_hw1, t_hw4;
    std::vector<uint32_t> table_crcs(kFrameCount, 0), hw1_crcs(kFrameCount, 0),
        hw4_crcs(kFrameCount, 0);
    for (int it = 0; it < iters; ++it) {
        uint64_t t0 = NowNs();
        for (size_t f = 0; f < kFrameCount; ++f)
            table_crcs[f] = CrcTable(buf.data() + f * kFrameBytes + 4, kFrameBytes - 4);
        t_table.push_back(static_cast<double>(NowNs() - t0));

#if KEEL_HAVE_X86_SSE42
        if (r.hw) {
            t0 = NowNs();
            for (size_t f = 0; f < kFrameCount; ++f)
                hw1_crcs[f] =
                    Crc32cSse42Chain(0, buf.data() + f * kFrameBytes + 4, kFrameBytes - 4);
            t_hw1.push_back(static_cast<double>(NowNs() - t0));

            t0 = NowNs();
            const uint8_t* frames[kFrameCount];
            for (size_t f = 0; f < kFrameCount; ++f)
                frames[f] = buf.data() + f * kFrameBytes;
            for (size_t f = 0; f < kFrameCount; f += 4)
                Crc32cSse42Frames4(&frames[f], &hw4_crcs[f]);
            t_hw4.push_back(static_cast<double>(NowNs() - t0));
        }
#else
        (void)it;
#endif
    }

    const double table_ns = Median(t_table);
    r.table_us = table_ns / 1000.0;
    r.table_gbs = table_ns > 0 ? static_cast<double>(kPayload) / table_ns : 0;
    if (r.hw) {
        for (size_t f = 0; f < kFrameCount; ++f) {
            if (table_crcs[f] != hw1_crcs[f] || table_crcs[f] != hw4_crcs[f])
                r.agree = false;
        }
        const double hw1_ns = Median(t_hw1);
        const double hw4_ns = Median(t_hw4);
        r.hw1_us = hw1_ns / 1000.0;
        r.hw4_us = hw4_ns / 1000.0;
        r.hw1_gbs = hw1_ns > 0 ? static_cast<double>(kPayload) / hw1_ns : 0;
        r.hw4_gbs = hw4_ns > 0 ? static_cast<double>(kPayload) / hw4_ns : 0;
    }
    std::printf("CRC-32C over 1 MiB (16 × 64 KiB frames, %d iterations, median):\n", iters);
    std::printf("  table (e2e::Crc32c)      : %8.2f us  = %6.2f GB/s\n", r.table_us, r.table_gbs);
    if (r.hw) {
        std::printf("  SSE4.2 crc32q single    : %8.2f us  = %6.2f GB/s\n", r.hw1_us, r.hw1_gbs);
        std::printf("  SSE4.2 crc32q 4-way     : %8.2f us  = %6.2f GB/s\n", r.hw4_us, r.hw4_gbs);
        std::printf("  cross-check (three impls agree): %s\n", r.agree ? "yes" : "NO");
    }
    return r;
}

// ------------------------------------------------------------------ 计划

struct PlanSpec {
    std::vector<int> presets;
    int rounds = 5;
    int samples = 500;
};

PlanSpec BuildPlan(const std::string& name) {
    PlanSpec p;
    if (name == "smoke") {
        p.presets = {2, 6};
        p.rounds = 1;
        p.samples = 30;
    } else if (name == "main") {
        p.presets = {0, 1, 2, 3, 4, 5, 6, 7};
        p.rounds = 5;
        p.samples = 500;
    } else if (name == "extra") {
        p.presets = {8, 9, 10};
        p.rounds = 5;
        p.samples = 500;
    } else if (name == "all") {
        p.presets = {0, 1, 2, 3, 4, 5, 6, 7, 8, 9};
        p.rounds = 5;
        p.samples = 500;
    } else {
        p.presets = {2};
    }
    return p;
}

std::string EnvJson(const std::string& kernel, const std::string& cpu, int ncpu, double load_before,
                    double load_after, const std::string& shm_before) {
    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  "{\"kernel\": \"%s\", \"cpu\": \"%s\", \"ncpu\": %d, \"load1_before\": %.2f, "
                  "\"load1_after\": %.2f, \"dev_shm_before\": \"%s\", \"dev_shm_after\": \"%s\", "
                  "\"keel_shm\": \"%s\", \"timerslack_ns\": %llu, \"psi_cpu_avg10\": %.2f, "
                  "\"hw_crc\": %s}",
                  kernel.c_str(), cpu.c_str(), ncpu, load_before, load_after, shm_before.c_str(),
                  ShmStat().c_str(), ListKeelShm().c_str(),
                  static_cast<unsigned long long>(CurrentTimerslack()), CpuPressure10(),
                  g_hw_crc ? "true" : "false");
    return std::string(buf);
}

void PrintEnv() {
    std::printf("keel lat_1mb — 跨进程 1 MB 的 L_vis / L_full / E2E\n");
    std::printf("  kernel   : %s\n", KernelVersion().c_str());
    std::printf("  cpu      : %s / %d vCPU\n", CpuModel().c_str(), NumCpus());
    std::printf("  loadavg  : %.2f  psi_cpu=%.2f  steal=%llu ticks  uptime=%.0f s\n", LoadAvg1(),
                CpuPressure10(), static_cast<unsigned long long>(StealTicks()), UptimeS());
    std::printf("  /dev/shm : %s  keel segments: %s\n", ShmStat().c_str(), ListKeelShm().c_str());
    std::printf("  timerslack: %llu ns\n", static_cast<unsigned long long>(CurrentTimerslack()));
    std::printf("  hw crc32c : %s\n", g_hw_crc ? "SSE4.2 available" : "not available (table only)");
}

// 三态收尾：N/A 时**不留下任何可被引用的数字**。
//   - `--json` 指定的文件如果本次已经写过，删掉（只删自己写过的，不碰别人的账本）；
//   - `--gate` 一律 exit 3；
//   - `--plan smoke`（ctest 的注册方式）打印 `[skip]` 并 exit 0——"环境不满足"不该把
//     CI 判红，但必须留下可 grep 的痕迹，不能悄悄当通过；
//   - 其余（main / extra / all / --case）exit 3。
int ReportNa(const std::string& why, bool gate_mode, bool ctest_plan, const std::string& json_path,
             bool wrote_json) {
    std::printf("\nN/A: %s\n", why.c_str());
    if (wrote_json && !json_path.empty()) {
        if (std::remove(json_path.c_str()) == 0)
            std::printf("json removed: %s（环境不满足时不留下可引用的数字）\n", json_path.c_str());
        else
            std::printf("json kept: %s（删除失败：%s）\n", json_path.c_str(), std::strerror(errno));
    }
    if (gate_mode) {
        std::printf("[gate] N/A（无法有效测量）-> exit 3\n");
        return 3;
    }
    if (ctest_plan) {
        std::printf("[skip] lat_1mb: 环境不满足，ctest 意义上的跳过 -> exit 0\n");
        return 0;
    }
    std::printf("lat_1mb: N/A（无法有效测量）-> exit 3\n");
    return 3;
}

}  // namespace

int main(int argc, char** argv) {
    std::string plan = "main";
    std::string only_case;
    std::string json_path;
    int rounds_override = 0;
    int samples_override = 0;
    int cpu_pub = -1;  // -1 = 开测前自动挑一对最闲的核（全批共用）
    int cpu_read = -1;
    double max_load = 0.0;
    double max_cpu_busy = 0.25;   // 自动挑核的门限：两个核的忙碌率都要低于它
    int cpu_gate_timeout_s = 45;  // 每轮开跑前等静默窗口的预算
    int pick_timeout_s = 10;      // 找两个闲核的预算：等不到就快速失败报 N/A
    bool gate_mode = false;       // --gate：N/A 一律 exit 3（覆盖 smoke 的 [skip] 例外）
    double rate_hz = 10.0;        // W2 = 10 Hz；诊断档可用 1 kHz 拿更多样本

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto value = [&]() -> const char* {
            if (i + 1 >= argc) {
                std::printf("%s needs a value\n", a.c_str());
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--plan") {
            plan = value();
        } else if (a == "--case") {
            only_case = value();
        } else if (a == "--json") {
            json_path = value();
        } else if (a == "--rounds") {
            rounds_override = std::atoi(value());
        } else if (a == "--samples") {
            samples_override = std::atoi(value());
        } else if (a == "--cpu-pub") {
            cpu_pub = std::atoi(value());
        } else if (a == "--cpu-read") {
            cpu_read = std::atoi(value());
        } else if (a == "--max-load") {
            max_load = std::atof(value());
        } else if (a == "--max-cpu-busy") {
            max_cpu_busy = std::atof(value());
        } else if (a == "--cpu-gate-timeout") {
            cpu_gate_timeout_s = std::atoi(value());
        } else if (a == "--pick-timeout") {
            pick_timeout_s = std::atoi(value());
        } else if (a == "--rate-hz") {
            rate_hz = std::atof(value());
        } else if (a == "--gate") {
            gate_mode = true;
        } else if (a == "--help" || a == "-h") {
            std::printf(
                "usage: lat_1mb [--plan selftest|crc|smoke|main|extra|all] [--case NAME]\n"
                "               [--rounds N] [--samples N] [--json PATH]\n"
                "               [--cpu-pub N] [--cpu-read N] [--max-load L]\n"
                "               [--max-cpu-busy F] [--cpu-gate-timeout S] [--pick-timeout S]\n"
                "               [--rate-hz H] [--gate]\n"
                "exit: 0=有效测量 1=有效测量但完整性失败 2=用法错误\n"
                "      3=N/A（环境不满足，无法有效测量；--plan smoke 改为 [skip] + exit 0，\n"
                "        --gate 一律 exit 3）\n");
            return 0;
        } else {
            std::printf("unknown argument: %s\n", a.c_str());
            return 2;
        }
    }

#if KEEL_HAVE_X86_SSE42
    g_hw_crc = __builtin_cpu_supports("sse4.2") != 0;
#endif

    if (plan == "selftest")
        return SelfTest();
    if (plan == "crc") {
        const CrcProbe p = RunCrcProbe(11);
        if (json_path.empty())
            return p.agree ? 0 : 1;
        FILE* f = std::fopen(json_path.c_str(), "w");
        if (f != nullptr) {
            std::fprintf(f,
                         "{\"tool\": \"lat_1mb_crc\", \"hw\": %s, \"table_gbs\": %.3f, "
                         "\"hw1_gbs\": %.3f, \"hw4_gbs\": %.3f, \"table_us\": %.2f, "
                         "\"hw1_us\": %.2f, \"hw4_us\": %.2f, \"agree\": %s}\n",
                         p.hw ? "true" : "false", p.table_gbs, p.hw1_gbs, p.hw4_gbs, p.table_us,
                         p.hw1_us, p.hw4_us, p.agree ? "true" : "false");
            std::fclose(f);
        }
        return p.agree ? 0 : 1;
    }

    const PlanSpec spec = BuildPlan(plan);
    const int rounds = rounds_override > 0 ? rounds_override : spec.rounds;
    const int samples = samples_override > 0 ? samples_override : spec.samples;
    if (rounds <= 0 || samples <= 0) {
        std::printf("rounds/samples must be positive\n");
        return 2;
    }

    PrintEnv();
    const double load_before = LoadAvg1();
    const std::string kernel = KernelVersion();
    const std::string cpu = CpuModel();
    const int ncpu = NumCpus();
    const std::string shm_before = ShmStat();

    // 自动挑核**只做一次**，全批共用。原来每个档都重新挑一次，把等待乘上了档数：
    // rk3588 上 smoke 的 2 个档 = 2 × 90 s，光挑核就 180 s。
    CpuPair pair;
    if (cpu_pub >= 0 && cpu_read >= 0) {
        pair.ok = true;
        pair.pub = cpu_pub;
        pair.read = cpu_read;
        pair.busy_pub = 0;
        pair.busy_read = 0;
        std::printf("  cpu pick : 用 --cpu-pub %d / --cpu-read %d（不做门限挑选）\n", cpu_pub,
                    cpu_read);
    } else {
        pair = PickQuietCpus(max_cpu_busy, pick_timeout_s);
    }
    if (!pair.ok) {
        char why[400];
        std::snprintf(why, sizeof(why),
                      "找不到两个 busy <= %.0f%% 的核：%d 次尝试 / %.0fs 内最好的一对是 "
                      "cpu%d %.0f%% / cpu%d %.0f%%（--max-cpu-busy 与 --pick-timeout 可调）",
                      max_cpu_busy * 100.0, pair.attempts, pair.waited_s, pair.pub,
                      pair.busy_pub * 100.0, pair.read, pair.busy_read * 100.0);
        return ReportNa(why, gate_mode, plan == "smoke", json_path, /*wrote_json=*/false);
    }

    std::vector<ConfigResult> results;
    std::string na_reason;   // 第一档 N/A 的原因（有它就不写 JSON，退出码按三态）
    bool hard_fail = false;  // 某一档起不来：硬错误，退出码 1（不能被当成 [skip]）
    bool wrote_json = false;
    size_t idx = 0;
    for (int preset : spec.presets) {
        if (preset < 0 || static_cast<size_t>(preset) >= kPresetCount)
            continue;
        const Preset& p = kPresets[preset];
        Config cfg;
        cfg.channel = "lat1mb." + std::to_string(static_cast<long long>(getpid())) + "." +
                      std::to_string(static_cast<unsigned long long>(NowNs() % 1000000ull)) + "." +
                      std::to_string(preset);
        cfg.path = p.path;
        cfg.delivery = p.delivery;
        cfg.modality = p.modality;
        cfg.full = p.full;
        cfg.crc = p.crc;
        cfg.seal_copy = p.seal_copy;
        cfg.rounds = (p.rounds_override > 0 && rounds_override == 0) ? p.rounds_override : rounds;
        cfg.samples = samples;
        cfg.cpu_pub = pair.pub;
        cfg.cpu_read = pair.read;
        cfg.max_load = max_load;
        cfg.max_cpu_busy = max_cpu_busy;
        cfg.gate_timeout_s = cpu_gate_timeout_s;
        if (rate_hz > 0)
            cfg.period_ns = static_cast<uint64_t>(1e9 / rate_hz);
        if (cfg.samples < 100)
            cfg.gate_timeout_s = 10;  // smoke 不为了门限等太久
        cfg.label = std::string(p.name) + " [" + PathName(p.path) + "/" + DeliveryName(p.delivery) +
                    "/" + ModalityName(p.modality) + "/full=" + FullName(p.full) +
                    "/crc=" + CrcName(p.crc) + "]";
        if (!only_case.empty() && only_case != p.name)
            continue;
        if (cfg.crc == CrcMode::kHw && !g_hw_crc)
            std::printf("  [warn] 本机无 SSE4.2：%s 将退回查表 CRC\n", p.name);

        std::printf("\n[%zu/%zu] %s  %d rounds × %d samples @ %.0f Hz\n", ++idx,
                    only_case.empty() ? spec.presets.size() : size_t{1}, cfg.label.c_str(),
                    cfg.rounds, cfg.samples, 1e9 / static_cast<double>(cfg.period_ns));
        std::fflush(stdout);
        ConfigResult r;
        if (RunConfig(cfg, &r)) {
            if (!r.na_reason.empty() && na_reason.empty())
                na_reason = cfg.label + ": " + r.na_reason;
            results.push_back(std::move(r));
        } else {
            // RunConfig 失败是硬错误（建不出段、fork 失败、读者没起来），不是"环境
            // 不满足"，所以判 FAIL（exit 1）而不是 N/A——否则真实回归会被 ctest 当成
            // [skip] 跳过。
            std::printf("  [FAIL] %s: 起不来（见上面的 [config] 行）\n", cfg.label.c_str());
            hard_fail = true;
            results.clear();
            break;
        }
        WriteJson(json_path, results,
                  EnvJson(kernel, cpu, ncpu, load_before, LoadAvg1(), shm_before));
        wrote_json = wrote_json || !json_path.empty();
        std::fflush(stdout);
    }

    std::printf("\n/dev/shm after: %s  keel segments: %s\n", ShmStat().c_str(),
                ListKeelShm().c_str());

    if (results.empty() && na_reason.empty()) {
        std::printf("\nno config ran（--case 没有匹配到任何档？）\n");
        return 2;
    }
    if (hard_fail) {
        std::printf("\nlat_1mb: FAILED（有一档起不来，见上面的 [config] 行）-> exit 1\n");
        return 1;
    }
    if (!na_reason.empty())
        return ReportNa(na_reason, gate_mode, plan == "smoke", json_path, wrote_json);

    bool ok = true;
    for (const ConfigResult& r : results) {
        if (!r.child_ok || r.publish_fail > 0)
            ok = false;
        if (r.cfg.crc != CrcMode::kNone && r.bad_verify > 0)
            ok = false;
    }
    if (ok) {
        std::printf("\n%s\n", gate_mode ? "[gate] PASS（有效测量）-> exit 0" : "lat_1mb: OK");
    } else {
        std::printf("\n%s\n", "lat_1mb: FAILED (see counters above) -> exit 1");
    }
    return ok ? 0 : 1;
}
