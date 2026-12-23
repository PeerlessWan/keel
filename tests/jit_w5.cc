// tests/jit_w5.cc —— M-JIT-02：W5 混合关键性负载下的控制环周期抖动。
//
// 为什么需要这个文件：M-JIT-01 的 `scheduler_test --tick-probe` 只测空载单线程节拍，
// 而 M-JIT-02 的定义是"W5 混合负载下 1 kHz 控制环的周期偏差"。空载 tick 抖动不能
// 替代它：负载对固定节拍的影响不在 hrtimer 本身，而在"被抢走之后多久回来"。
//
// W5 的负载构成（catalog 的 W5 = "1 kHz RT control loop + 4 background stress workers"，
// docs/14 只给了 W5 的用途、没给内部拓扑，这里把两处合起来定义）：
//
//   sensor    100 Hz --[scan    kQueue 64]--> perception 50 Hz
//   perception 50 Hz --[objects kQueue 16]--> control    100 Hz
//   control   100 Hz --[cmd     kLatest  8]--> ctrl1k    1000 Hz   <-- M-JIT-02 的测点
//   ctrl1k   1000 Hz --[out     kLatest  8]--> （执行器，无读者）
//   data10k 10000 Hz --[data    kLatest  8, 4 KB]--> reader（自旋消费者）
//   + N 个 CPU 忙线程 + M 个内存延迟线程（大数组随机指针追逐）
//
// 每一拍记录进入 Step() 的时刻，抖动 = |相邻两拍间隔 - 标称周期|，与 M-JIT-01
// 的口径一致（catalog："相邻两次投递间隔与标称周期的偏差绝对值"）。
//
// 四个刻意的设计选择，都会影响结论，写在这里以免读报告的人误解：
//
//   1. 数据面用进程内 `keel::dp::Ring`，不走 `Publisher/Subscriber`。
//      本文件测的是**调度器节拍**，不是通道 API；不建 /dev/shm 段的直接好处是
//      多机/多 agent 并发跑不会互相踩段名（shared-vm 上这是真问题）。环形本身
//      仍是生产路径，含 E2E Seal/Verify 与 10 kHz 通道的 4 KB 拷贝。
//   2. 组件默认各钉一颗核（核数 < 8 时自动放弃钉核）。钉核**不是隔离**：没有
//      isolcpus 时内核照样能把别的线程放上来，`own` 档就是专门把忙线程放到被测核上。
//   3. 忙线程是自建的，不是 stress-ng：目标机通常没装（本机就没有），而且"可控
//      数量"比"跑的是哪个压测工具"更重要。忙线程每 200 次循环进一次内核
//      （SYS_gettid），模拟真实进程偶尔的系统调用，而不是纯 ALU 死循环。
//   4. 压力线程先起、调度器后起：控制环一上电就在负载下，避免"先空跑一段"的
//      乐观偏差；前 kSkipSamples 拍照常丢弃。
//
// 用法：
//   ./jit_w5 --gate                              # ctest 用：自适应门禁（见下）
//   ./jit_w5                                     # 全量：9 档 × 3 轮 × 100 s
//   ./jit_w5 --plan smoke                        # 人工快速看数：2 档 × 1 轮 × 3 s
//   ./jit_w5 --plan 0/0/iso,4/0/own --seconds 30 --rounds 3
//   ./jit_w5 --plan full --seconds 90 --rounds 3 > run.log
//
// ctest 门禁（--gate）判的不是绝对抖动，而是**加载后相对空载基线的放大倍数**：
//
//   * 交错跑 3 轮「空载 0/0/iso」与「加载 4/0/iso」，每轮 2 s；
//   * 每轮取 ctrl1k 的 jitter p95，**同一轮的空载/加载配对**比较（两轮相邻跑，
//     整机突发对它们同向影响）；
//   * 判据：每轮 loaded_p95 <= max(3 × max(idle_p95, 2 µs), idle_p95 + 15 µs)，
//     3 轮里最多 1 轮超限（多数通过）；
//   * 空载基线本身吵到分辨不了 100 µs（p95 > 25 µs）、外部负载 > 60%、
//     load1 > 核数、核数 < 8 或 cgroup 限额压住压力线程时，打印 `[skip]`
//     并 exit 0——这是"测量前提不成立"，不是"通过"；
//   * `--inject-delay-us 100` 是判据的阳性对照：只在加载档、每 32 拍在记录时刻
//     之前忙等 100 µs，模拟"负载下控制环唤醒晚 100 µs"的真回归，用来证明判据
//     会报红（见 docs/30 §3）。
//
// 档位写法 `忙线程数/内存线程数/scope`：
//   iso —— 忙线程钉在**非保留核**上（模拟 catalog 的"隔离核 + 4 个 stress-ng
//          占满非隔离核"，这是在拿不到 isolcpus 的机器上能做到的最接近近似）
//   own —— 忙线程优先钉到**保留核**（第 1 个就钉控制环那颗），模拟"共享机、
//          没有任何核是留给你的"
//
// 输出：每轮一段人读表格 + 一行 `ROUND {...}` JSON；每档结束一行 `LEVEL {...}`
// JSON（多轮样本合并后重算分位数，不是对各轮分位数取平均）。这两个前缀是给
// tools/ 和 docs/20-latency-criteria.md 抄数用的，别手工改。
//
// 退出码：0 = 测量模式每档样本都够 / 门禁通过或明确 skip；
//         1 = 门禁判红或测量模式有档位样本不足/启动失败；2 = 参数错。

#include "keel/dp/ring.h"
#include "keel/e2e.h"
#include "keel/executor.h"
#include "keel/scheduler.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

namespace {

// ---------------------------------------------------------------- 0. 常量与帧

constexpr double kSensorRateHz = 100.0;
constexpr double kPerceptionRateHz = 50.0;
constexpr double kControlRateHz = 100.0;
constexpr double kCtrlRateHz = 1000.0;   // M-JIT-02 的测点
constexpr double kDataRateHz = 10000.0;  // 高频数据通道

constexpr size_t kSmallSlotBytes = 64;   // scan/objects/cmd/out 的槽位（缓存行对齐）
constexpr size_t kDataSlotBytes = 4096;  // 10 kHz 通道的槽位
constexpr size_t kScanDepth = 64;
constexpr size_t kObjectsDepth = 16;
constexpr size_t kCmdDepth = 8;
constexpr size_t kOutDepth = 8;
constexpr size_t kDataDepth = 8;

// E2E 的 data_id：四条通道各一个，串线必须能被 Checker 抓到。
constexpr uint16_t kScanDataId = 0x0201;
constexpr uint16_t kObjectsDataId = 0x0202;
constexpr uint16_t kCmdDataId = 0x0203;
constexpr uint16_t kOutDataId = 0x0204;

struct ScanFrame {
    uint64_t stamp_ns;
    uint64_t frame_id;
    uint32_t points;
    float energy;
};
struct ObjectsFrame {
    uint64_t stamp_ns;
    uint64_t scan_frame_id;
    uint32_t count;
    float nearest_range;
};
struct CmdFrame {
    uint64_t stamp_ns;
    uint64_t seq;
    double command;
};
struct OutFrame {
    uint64_t stamp_ns;
    uint32_t seq;
    int32_t command_q16;
};
static_assert(sizeof(ScanFrame) == 24, "scan 帧 24 B");
static_assert(sizeof(ObjectsFrame) == 24, "objects 帧 24 B");
static_assert(sizeof(CmdFrame) == 24, "cmd 帧 24 B");
static_assert(sizeof(OutFrame) == 16, "out 帧 16 B");

// 一条通道的帧长 = E2E 头 + 载荷。Reader 按这个长度校验，不能拿槽位容量去校验
// （多出来的槽位尾部字节不在 CRC 覆盖范围内，放行就是一条不受保护的旁路）。
constexpr size_t kScanFrameBytes = keel::e2e::kHeaderSize + sizeof(ScanFrame);
constexpr size_t kObjectsFrameBytes = keel::e2e::kHeaderSize + sizeof(ObjectsFrame);
constexpr size_t kCmdFrameBytes = keel::e2e::kHeaderSize + sizeof(CmdFrame);
constexpr size_t kOutFrameBytes = keel::e2e::kHeaderSize + sizeof(OutFrame);

// 每个组件丢掉的前 N 拍：线程创建、首次触页、调度器刚启动那一段是瞬态。
constexpr size_t kSkipSamples = 100;
// 判"超期"的第二把尺：M-JIT-02 的目标 100 µs。各组件通用，便于横向比较"谁先
// 受影响"——1 kHz 的 100 µs 是 10% 周期，100 Hz 的 100 µs 是 1% 周期。
constexpr double kYardstickUs = 100.0;

// ---- 门禁（--gate）的判据参数 ---------------------------------------------
//
// 共享 CI 上"绝对 p99 <= 100 µs"必然红：同一份代码在 load 15 / 整机 busy 99.6%
// 的机器上空载 p99 可以从 0.5 µs 跳到 49 µs（见 docs/30 §3 的实测表）。所以门禁
// 只看"加载档相对同一个进程刚测出的空载基线放大了多少"，并用两道前提把不可判的
// 环境挡在门外：
//   1. 空载基线 p99 中位数 > kGateBaselineUsableUs：100 µs 的回归淹没在噪声里；
//   2. 外部负载（整机 busy 扣掉本进程）> kGateEnvBusyPct 或 load1 > 核数：
//      基线本身不可信。
// 这两条命中时打 [skip] 并 exit 0，而不是把噪声判成红/绿。
constexpr int kGateSecondsDefault = 2;    // 每轮每档时长（ctest 总时长约 13 s）
constexpr int kGateRoundsDefault = 3;     // 3 轮配对多数，抗单轮突发
constexpr size_t kGateInjectPeriod = 32;  // 阳性对照：每 32 拍注入一次

// 空载 p95 超过 25 µs（2.5% 周期）时，"100 µs 回归"最多把 p95 推到 ~125 µs，
// 落在 3 倍判据的噪声带里，测不准。共享机上这不是"环坏了"的证据：实测外部
// busy 45% 时，一个 20 ms 的 CFS 时间片就能把 2 s 窗口的 p99 推到 1 ms
// （docs/30 §3.4），此时判红是拿环境当回归。所以一律 skip——把"测不准"明确
// 标出来，而不是给一个检测不到 100 µs 的绿色。
constexpr double kGateBaselineUsableUs = 25.0;
// 整机 busy 里扣掉本进程后的"外部占用"上限；load1 上限按每核 1.0 折算。
constexpr double kGateEnvBusyPct = 60.0;
constexpr double kGateEnvLoadPerCpu = 1.0;

// 放大判据（逐轮配对）：loaded_p95 <= max(kGateMaxAmplification × max(idle_p95, floor),
//                                        idle_p95 + kGateMinExcessUs)；
// 3 轮里最多 1 轮违规。用配对多数而不是合并 p99/中位数，理由见 PrintGate 里的注释。
// floor 防止空载 p99 是 0.1 µs 时把 1 µs 的抖动算成 10 倍；15 µs 的加性余量
// 是"安静机器上的噪声带"——实测正确代码加载/空载比在 0.04–1.9 倍之间
// （docs/30 §3.3），3 倍 + 15 µs 留了足够余量，同时 100 µs 的注入仍远超上限。
constexpr double kGateMaxAmplification = 3.0;
constexpr double kGateBaselineFloorUs = 2.0;
constexpr double kGateMinExcessUs = 15.0;

// 控制环单步耗时中位数：1 kHz 环每拍只读一帧 + 一次 P 控制（实测 ~0.15 µs）。
// 它是"抖动来自调度、不是来自环自己算不完"的前提。注意它只管 Step 内部的
// 工作量；阳性对照的延迟发生在记录进入时刻之前，因此不会污染这个数。
constexpr double kGateStepP50Us = 20.0;
// 门禁要求每轮至少拿到 80% 的期望样本；低于它就是 harness 没按节拍跑。
constexpr double kGateSampleRatio = 0.8;
// 加载档相对空载档的进程 CPU 增量下限：确认 4 个忙线程真的在跑。
constexpr double kGateStressCpuPct = 150.0;

// ---------------------------------------------------------------- 1. 时间与 CPU

uint64_t NowNs() {
    return keel::detail::SteadyNs();
}

uint64_t ThreadCpuNs() {
    struct timespec ts{};
    if (::clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

uint64_t ProcCpuNs() {
    struct rusage usage{};
    if (::getrusage(RUSAGE_SELF, &usage) != 0) {
        return 0;
    }
    return (static_cast<uint64_t>(usage.ru_utime.tv_sec) +
            static_cast<uint64_t>(usage.ru_stime.tv_sec)) *
               1000000000ull +
           (static_cast<uint64_t>(usage.ru_utime.tv_usec) +
            static_cast<uint64_t>(usage.ru_stime.tv_usec)) *
               1000ull;
}

struct SystemCpu {
    uint64_t busy_ticks = 0;
    uint64_t total_ticks = 0;
};

/// 整机 CPU 占用（/proc/stat 第一行）。steal 也算 busy：被宿主抢走的时间对
/// 被测进程同样是"拿不到核"。
SystemCpu ReadSystemCpu() {
    SystemCpu out;
    std::FILE* file = std::fopen("/proc/stat", "r");
    if (file == nullptr) {
        return out;
    }
    unsigned long long user = 0;
    unsigned long long nice = 0;
    unsigned long long sys = 0;
    unsigned long long idle = 0;
    unsigned long long iowait = 0;
    unsigned long long irq = 0;
    unsigned long long softirq = 0;
    unsigned long long steal = 0;
    const int got = std::fscanf(file, "cpu %llu %llu %llu %llu %llu %llu %llu %llu", &user, &nice,
                                &sys, &idle, &iowait, &irq, &softirq, &steal);
    std::fclose(file);
    if (got < 4) {
        return out;
    }
    out.total_ticks = user + nice + sys + idle + iowait + irq + softirq + steal;
    out.busy_ticks = out.total_ticks - idle - iowait;
    return out;
}

double Load1() {
    double load[3] = {0.0, 0.0, 0.0};
    if (::getloadavg(load, 3) < 1) {
        return 0.0;
    }
    return load[0];
}

/// 读一个 sysfs/procfs 小文本文件（去掉尾部空白），失败返回空串。
std::string ReadSmallFile(const char* path) {
    std::FILE* file = std::fopen(path, "r");
    if (file == nullptr) {
        return std::string();
    }
    char buffer[128] = {0};
    const size_t got = std::fread(buffer, 1, sizeof(buffer) - 1, file);
    std::fclose(file);
    std::string text(buffer, got);
    while (!text.empty() && (text.back() == '\n' || text.back() == ' ' || text.back() == '\t')) {
        text.pop_back();
    }
    return text;
}

struct Frequency {
    double min_mhz = 0.0;
    double median_mhz = 0.0;
    double max_mhz = 0.0;
    std::string source = "none";
};

double Median(std::vector<double>* values) {
    if (values->empty()) {
        return 0.0;
    }
    std::sort(values->begin(), values->end());
    return (*values)[values->size() / 2];
}

/// CPU 频率：x86 读 /proc/cpuinfo 的 "cpu MHz"；ARM 通常没有这一行，改读 cpufreq
/// 的 scaling_cur_freq。两个都没有就老实报 0（KVM 里常见，因为频率归宿主管）。
Frequency ReadFrequency(int cores) {
    Frequency out;
    std::vector<double> mhz;
    if (std::FILE* file = std::fopen("/proc/cpuinfo", "r")) {
        char line[256];
        while (std::fgets(line, sizeof(line), file) != nullptr) {
            if (std::strncmp(line, "cpu MHz", 7) != 0) {
                continue;
            }
            const char* colon = std::strchr(line, ':');
            if (colon == nullptr) {
                continue;
            }
            mhz.push_back(std::strtod(colon + 1, nullptr));
        }
        std::fclose(file);
    }
    if (!mhz.empty()) {
        out.min_mhz = *std::min_element(mhz.begin(), mhz.end());
        out.max_mhz = *std::max_element(mhz.begin(), mhz.end());
        out.median_mhz = Median(&mhz);
        out.source = "/proc/cpuinfo";
        return out;
    }
    for (int core = 0; core < cores; ++core) {
        const std::string path =
            "/sys/devices/system/cpu/cpu" + std::to_string(core) + "/cpufreq/scaling_cur_freq";
        const std::string text = ReadSmallFile(path.c_str());
        if (text.empty()) {
            continue;
        }
        mhz.push_back(std::strtod(text.c_str(), nullptr) / 1000.0);
    }
    if (!mhz.empty()) {
        out.min_mhz = *std::min_element(mhz.begin(), mhz.end());
        out.max_mhz = *std::max_element(mhz.begin(), mhz.end());
        out.median_mhz = Median(&mhz);
        out.source = "cpufreq/scaling_cur_freq";
    }
    return out;
}

// ---------------------------------------------------------------- 2. 统计

/// 分位数取"最近秩"：index = ceil(q*n)-1。样本不足时退到最后一个。
double QuantileSorted(const std::vector<uint64_t>& sorted, double q) {
    if (sorted.empty()) {
        return 0.0;
    }
    double index = std::ceil(q * static_cast<double>(sorted.size())) - 1.0;
    if (index < 0.0) {
        index = 0.0;
    }
    size_t at = static_cast<size_t>(index);
    if (at >= sorted.size()) {
        at = sorted.size() - 1;
    }
    return static_cast<double>(sorted[at]);
}

struct Stats {
    std::string name;
    double rate_hz = 0.0;
    uint64_t samples = 0;
    double jitter_p50_us = 0.0;
    double jitter_p90_us = 0.0;
    double jitter_p95_us = 0.0;
    double jitter_p99_us = 0.0;
    double jitter_p999_us = 0.0;
    double jitter_max_us = 0.0;
    double interval_mean_us = 0.0;
    double interval_max_us = 0.0;
    double step_p50_us = 0.0;
    double step_p99_us = 0.0;
    double step_max_us = 0.0;
    double phase_p99_us = 0.0;
    double phase_max_us = 0.0;
    uint64_t skipped_periods = 0;  // 丢掉的整周期数（间隔 >= 1.5 个周期）
    uint64_t late_cycles = 0;      // 发生"整拍丢掉"的次数
    uint64_t over_yardstick = 0;   // |间隔-周期| > 100 µs
    uint64_t over_period = 0;      // |间隔-周期| > 一个周期
    double cpu_ns = 0.0;           // 采样窗口内的线程 CPU 时间
    double window_ns = 0.0;        // 该统计口径对应的墙钟时长
    int core = -1;
    bool fifo = false;

    double cpu_pct() const { return window_ns > 0.0 ? 100.0 * cpu_ns / window_ns : 0.0; }
};

struct ComponentRunResult {
    std::string name;
    double rate_hz = 0.0;
    std::vector<uint64_t> stamps;
    std::vector<uint64_t> durations;
    double cpu_ns = 0.0;
    std::string counters;
    int core = -1;
    bool fifo = false;
};

Stats ComputeStats(const ComponentRunResult& run, double window_ns) {
    Stats stats;
    stats.name = run.name;
    stats.rate_hz = run.rate_hz;
    stats.core = run.core;
    stats.fifo = run.fifo;
    stats.cpu_ns = run.cpu_ns;
    stats.window_ns = window_ns;

    const double period_ns = 1e9 / run.rate_hz;
    const size_t begin = std::min(kSkipSamples, run.stamps.size());
    if (run.stamps.size() <= begin + 1u) {
        return stats;
    }
    stats.samples = run.stamps.size() - begin;

    std::vector<uint64_t> intervals;
    std::vector<uint64_t> jitter;
    std::vector<uint64_t> phases;
    std::vector<uint64_t> steps;
    intervals.reserve(stats.samples);
    jitter.reserve(stats.samples);
    phases.reserve(stats.samples);
    steps.reserve(stats.samples);

    const uint64_t base = run.stamps[begin];
    uint64_t sum_interval = 0;
    for (size_t i = begin; i < run.stamps.size(); ++i) {
        const uint64_t delta = run.stamps[i] - run.stamps[i - 1u];
        const double signed_jitter = static_cast<double>(delta) - period_ns;
        const uint64_t abs_jitter = static_cast<uint64_t>(std::fabs(signed_jitter));
        const double phase =
            static_cast<double>(run.stamps[i] - base) - static_cast<double>(i - begin) * period_ns;
        intervals.push_back(delta);
        jitter.push_back(abs_jitter);
        phases.push_back(static_cast<uint64_t>(std::fabs(phase)));
        sum_interval += delta;
        if (abs_jitter > static_cast<uint64_t>(kYardstickUs * 1000.0)) {
            ++stats.over_yardstick;
        }
        if (abs_jitter > static_cast<uint64_t>(period_ns)) {
            ++stats.over_period;
        }
        if (static_cast<double>(delta) >= 1.5 * period_ns) {
            const double ratio = static_cast<double>(delta) / period_ns;
            const uint64_t whole = static_cast<uint64_t>(std::llround(ratio));
            stats.skipped_periods += whole == 0u ? 1u : whole - 1u;
            ++stats.late_cycles;
        }
    }
    for (size_t i = begin; i < run.durations.size(); ++i) {
        steps.push_back(run.durations[i]);
    }

    std::sort(intervals.begin(), intervals.end());
    std::sort(jitter.begin(), jitter.end());
    std::sort(phases.begin(), phases.end());
    std::sort(steps.begin(), steps.end());

    stats.jitter_p50_us = QuantileSorted(jitter, 0.50) / 1000.0;
    stats.jitter_p90_us = QuantileSorted(jitter, 0.90) / 1000.0;
    stats.jitter_p95_us = QuantileSorted(jitter, 0.95) / 1000.0;
    stats.jitter_p99_us = QuantileSorted(jitter, 0.99) / 1000.0;
    stats.jitter_p999_us = QuantileSorted(jitter, 0.999) / 1000.0;
    stats.jitter_max_us = static_cast<double>(jitter.empty() ? 0u : jitter.back()) / 1000.0;
    stats.interval_mean_us =
        static_cast<double>(sum_interval) / 1000.0 / static_cast<double>(intervals.size());
    stats.interval_max_us = static_cast<double>(intervals.empty() ? 0u : intervals.back()) / 1000.0;
    stats.step_p50_us = QuantileSorted(steps, 0.50) / 1000.0;
    stats.step_p99_us = QuantileSorted(steps, 0.99) / 1000.0;
    stats.step_max_us = static_cast<double>(steps.empty() ? 0u : steps.back()) / 1000.0;
    stats.phase_p99_us = QuantileSorted(phases, 0.99) / 1000.0;
    stats.phase_max_us = static_cast<double>(phases.empty() ? 0u : phases.back()) / 1000.0;
    return stats;
}

void PrintStatsLine(const Stats& stats) {
    std::printf(
        "  %-10s %6.0f Hz n=%-8llu jitter_us p50=%-8.3f p90=%-8.3f p99=%-9.3f p99.9=%-10.3f "
        "max=%-10.3f\n",
        stats.name.c_str(), stats.rate_hz, static_cast<unsigned long long>(stats.samples),
        stats.jitter_p50_us, stats.jitter_p90_us, stats.jitter_p99_us, stats.jitter_p999_us,
        stats.jitter_max_us);
    std::printf(
        "             skip=%-4llu late=%-4llu over100us=%-6llu overP=%-5llu step_us "
        "p50=%-6.2f p99=%-8.2f max=%-8.2f phase_p99=%-9.2f cpu=%5.2f%% core=%d fifo=%d %s\n",
        static_cast<unsigned long long>(stats.skipped_periods),
        static_cast<unsigned long long>(stats.late_cycles),
        static_cast<unsigned long long>(stats.over_yardstick),
        static_cast<unsigned long long>(stats.over_period), stats.step_p50_us, stats.step_p99_us,
        stats.step_max_us, stats.phase_p99_us, stats.cpu_pct(), stats.core, stats.fifo ? 1 : 0,
        stats.name.c_str());
}

void PrintStatsJson(std::FILE* out, const Stats& stats) {
    std::fprintf(out,
                 "\"%s\":{\"rate_hz\":%.0f,\"samples\":%llu,"
                 "\"jitter_us\":{\"p50\":%.3f,\"p90\":%.3f,\"p95\":%.3f,\"p99\":%.3f,"
                 "\"p999\":%.3f,\"max\":%.3f},"
                 "\"interval_us\":{\"mean\":%.3f,\"max\":%.3f},"
                 "\"step_us\":{\"p50\":%.3f,\"p99\":%.3f,\"max\":%.3f},"
                 "\"phase_us\":{\"p99\":%.3f,\"max\":%.3f},"
                 "\"skipped\":%llu,\"late_cycles\":%llu,\"over_100us\":%llu,\"over_period\":%llu,"
                 "\"cpu_pct\":%.2f,\"core\":%d,\"fifo\":%d}",
                 stats.name.c_str(), stats.rate_hz, static_cast<unsigned long long>(stats.samples),
                 stats.jitter_p50_us, stats.jitter_p90_us, stats.jitter_p95_us, stats.jitter_p99_us,
                 stats.jitter_p999_us, stats.jitter_max_us, stats.interval_mean_us,
                 stats.interval_max_us, stats.step_p50_us, stats.step_p99_us, stats.step_max_us,
                 stats.phase_p99_us, stats.phase_max_us,
                 static_cast<unsigned long long>(stats.skipped_periods),
                 static_cast<unsigned long long>(stats.late_cycles),
                 static_cast<unsigned long long>(stats.over_yardstick),
                 static_cast<unsigned long long>(stats.over_period), stats.cpu_pct(), stats.core,
                 stats.fifo ? 1 : 0);
}

// ---------------------------------------------------------------- 3. 绑核

bool PinThisThread(int core) {
    if (core < 0 || core >= CPU_SETSIZE) {
        return false;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(core, &set);
    return ::sched_setaffinity(0, sizeof(set), &set) == 0;
}

int NCpu() {
    const long n = ::sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? static_cast<int>(n) : 1;
}

// ---------------------------------------------------------------- 4. 压力线程

/// 单环随机指针追逐的置换表。
///
/// 为什么必须是**单环**：随机置换平均有 ln(n) 个环，16 M 项时约 16 个。落在短环
/// 上的追逐线程只会反复读几行，一点压力都没有，却看起来"跑满了"。用 Sattolo
/// 算法（Fisher-Yates 的变体，j ∈ [0, i)）就地构造单环置换，保证每个线程迟早
/// 走遍整个数组。
class MemCycle {
public:
    explicit MemCycle(size_t bytes) {
        size_t entries = bytes / sizeof(uint32_t);
        if (entries < 4096u) {
            entries = 4096u;
        }
        size_t power = 1u;
        while (power < entries) {
            power <<= 1u;
        }
        entries = power;
        mask_ = static_cast<uint32_t>(entries - 1u);
        next_.resize(entries);
        for (size_t i = 0; i < entries; ++i) {
            next_[i] = static_cast<uint32_t>(i);
        }
        uint64_t state = 0x9e3779b97f4a7c15ull;  // 固定种子：报告可复现
        for (size_t i = entries - 1u; i >= 1u; --i) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            const size_t j = static_cast<size_t>(state % i);  // j < i -> 单环
            std::swap(next_[i], next_[j]);
        }
    }

    uint32_t mask() const { return mask_; }
    const uint32_t* data() const { return next_.data(); }
    size_t bytes() const { return next_.size() * sizeof(uint32_t); }

private:
    uint32_t mask_ = 0;
    std::vector<uint32_t> next_;
};

std::atomic<uint64_t> g_sink{0};

/// cycle == nullptr：CPU 忙线程；否则：内存延迟线程。
void StressLoop(const MemCycle* cycle, std::atomic<bool>* stop, uint64_t seed) {
    if (cycle != nullptr) {
        // 4 条独立链：单链被访存延迟卡死（约 80 ns/次），4 条才能把并发未命中
        // 拉起来，形成真正的内存子系统压力。
        const uint32_t mask = cycle->mask();
        const uint32_t* next = cycle->data();
        uint32_t i0 = static_cast<uint32_t>(seed * 2654435761u) & mask;
        uint32_t i1 = (i0 + 0x01234567u) & mask;
        uint32_t i2 = (i0 + 0x89abcdefu) & mask;
        uint32_t i3 = (i0 + 0x5a5a5a5au) & mask;
        uint64_t acc = 0;
        while (!stop->load(std::memory_order_relaxed)) {
            for (int i = 0; i < 256; ++i) {
                i0 = next[i0];
                i1 = next[i1];
                i2 = next[i2];
                i3 = next[i3];
                acc += static_cast<uint64_t>(i0 ^ i1 ^ i2 ^ i3);
            }
        }
        g_sink.fetch_add(acc, std::memory_order_relaxed);
        return;
    }

    // CPU 忙线程：ALU + 每 200 次一小段"进内核"。纯 ALU 死循环不碰调度器的
    // 时钟中断路径，测不出后台进程的真实干扰。
    uint64_t x = seed | 1u;
    uint64_t acc = 0;
    while (!stop->load(std::memory_order_relaxed)) {
        for (int i = 0; i < 200; ++i) {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            acc += x;
        }
        acc += static_cast<uint64_t>(::syscall(SYS_gettid));
    }
    g_sink.fetch_add(acc, std::memory_order_relaxed);
}

// ---------------------------------------------------------------- 5. 探针组件

/// 每个组件记录自己每一拍进入 Step() 的时刻与单步耗时。
///
/// 只写自己的 vector（单线程写），不做原子、运行期不分配：reserve 在构造时做完。
class Probe : public keel::Component {
public:
    explicit Probe(size_t reserve) {
        stamps_.reserve(reserve);
        durations_.reserve(reserve);
    }

    bool Step() final {
        BeforeSample();
        const uint64_t entry = NowNs();
        if (stamps_.empty()) {
            cpu_first_ns_ = ThreadCpuNs();
        }
        Work();
        const uint64_t exit = NowNs();
        stamps_.push_back(entry);
        durations_.push_back(exit - entry);
        ++steps_;
        // 线程 CPU 每 512 拍采一次：clock_gettime 是 syscall/vDSO，10 kHz 每拍都
        // 采会污染测量本身；最后一次采样与真值最多差 512 拍（10 kHz 下 51 ms）。
        if ((steps_ & 511u) == 0u) {
            cpu_last_ns_ = ThreadCpuNs();
        }
        return true;
    }

    std::vector<uint64_t>& stamps() { return stamps_; }
    std::vector<uint64_t>& durations() { return durations_; }

    /// 采样窗口内的线程 CPU 时间（ns）。
    uint64_t cpu_ns() const {
        return cpu_last_ns_ > cpu_first_ns_ ? cpu_last_ns_ - cpu_first_ns_ : 0u;
    }

    /// 各组件自己的诊断计数，一行文本，直接进报告（"rejects=3 drained=1200"）。
    virtual std::string counters() const { return std::string(); }

protected:
    /// 记录进入时刻之前执行。默认空；门禁的阳性对照（--inject-delay-us）用它在
    /// 时间戳之前忙等，模拟"线程晚 100 µs 才被调度到"的真实回归。
    virtual void BeforeSample() {}

    virtual void Work() = 0;

private:
    std::vector<uint64_t> stamps_;
    std::vector<uint64_t> durations_;
    uint64_t steps_ = 0;
    uint64_t cpu_first_ns_ = 0;
    uint64_t cpu_last_ns_ = 0;
};

class SensorProbe final : public Probe {
public:
    explicit SensorProbe(keel::dp::Ring* ring) : Probe(4096), ring_(ring) {}

    std::string counters() const override {
        return "frames=" + std::to_string(frame_id_) + " rejects=" + std::to_string(rejects_) +
               " seal_errors=" + std::to_string(seal_errors_);
    }

protected:
    void Work() override {
        ScanFrame frame{};
        frame.stamp_ns = NowNs();
        frame.frame_id = frame_id_;
        frame.points = static_cast<uint32_t>(64u + frame_id_ % 64u);
        frame.energy = 0.5f;

        uint8_t buffer[kScanFrameBytes];
        const size_t sealed = keel::e2e::Seal(buffer, sizeof(buffer), &frame, sizeof(frame),
                                              kScanDataId, static_cast<uint32_t>(frame_id_));
        if (sealed == 0u) {
            ++seal_errors_;
            return;
        }
        if (ring_->Publish(buffer, sealed, keel::dp::Overwrite::kForbid) !=
            keel::dp::PublishStatus::kOk) {
            ++rejects_;  // 下游没排空：kQueue 语义下这是背压，不是错误
            return;
        }
        ++frame_id_;
    }

private:
    keel::dp::Ring* ring_;
    uint64_t frame_id_ = 0;
    uint64_t rejects_ = 0;
    uint64_t seal_errors_ = 0;
};

class PerceptionProbe final : public Probe {
public:
    PerceptionProbe(keel::dp::Ring* input, uint32_t reader, keel::dp::Ring* output)
        : Probe(2048), input_(input), reader_(reader), output_(output), checker_(kScanDataId, 0) {}

    std::string counters() const override {
        return "drained=" + std::to_string(drained_total_) +
               " verified=" + std::to_string(verified_) +
               " read_errors=" + std::to_string(read_errors_) +
               " rejects=" + std::to_string(rejects_);
    }

protected:
    void Work() override {
        uint8_t buffer[kSmallSlotBytes];
        uint64_t drained = 0;
        ObjectsFrame objects{};
        for (;;) {
            uint64_t seq = 0;
            const keel::dp::ReadStatus status =
                input_->ReadNext(reader_, buffer, sizeof(buffer), &seq);
            if (status == keel::dp::ReadStatus::kEmpty) {
                break;
            }
            if (status != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                break;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const keel::e2e::Verdict verdict =
                checker_.Verify(buffer, kScanFrameBytes, &payload, &payload_len);
            if (verdict != keel::e2e::Verdict::kOk && verdict != keel::e2e::Verdict::kLost) {
                continue;
            }
            if (payload_len != sizeof(ScanFrame)) {
                continue;
            }
            ScanFrame scan{};
            std::memcpy(&scan, payload, sizeof(scan));
            ++verified_;
            objects.stamp_ns = scan.stamp_ns;
            objects.scan_frame_id = scan.frame_id;
            objects.count = scan.energy >= 0.55f ? 1u + scan.frame_id % 3u : 0u;
            objects.nearest_range = 1.0f + 0.25f * static_cast<float>(scan.frame_id % 5u);
            ++drained;
            if (drained >= 8u) {
                break;
            }
        }
        drained_total_ += drained;
        if (drained == 0u) {
            return;  // 50 Hz 消费者对 100 Hz 生产者：一半的拍本来就没有新数据
        }
        uint8_t out[kObjectsFrameBytes];
        const size_t sealed = keel::e2e::Seal(out, sizeof(out), &objects, sizeof(objects),
                                              kObjectsDataId, static_cast<uint32_t>(seq_));
        if (sealed == 0u) {
            return;
        }
        if (output_->Publish(out, sealed, keel::dp::Overwrite::kForbid) ==
            keel::dp::PublishStatus::kOk) {
            ++seq_;
        } else {
            ++rejects_;
        }
    }

private:
    keel::dp::Ring* input_;
    uint32_t reader_;
    keel::dp::Ring* output_;
    keel::e2e::Checker checker_;
    uint64_t drained_total_ = 0;
    uint64_t verified_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t rejects_ = 0;
    uint32_t seq_ = 0;
};

class ControlProbe final : public Probe {
public:
    ControlProbe(keel::dp::Ring* input, uint32_t reader, keel::dp::Ring* output)
        : Probe(4096),
          input_(input),
          reader_(reader),
          output_(output),
          checker_(kObjectsDataId, 0) {}

    std::string counters() const override {
        return "cmd=" + std::to_string(seq_) + " empty=" + std::to_string(empty_cycles_) +
               " read_errors=" + std::to_string(read_errors_);
    }

protected:
    void Work() override {
        uint8_t buffer[kSmallSlotBytes];
        bool have_objects = false;
        ObjectsFrame objects{};
        for (;;) {
            uint64_t seq = 0;
            const keel::dp::ReadStatus status =
                input_->ReadNext(reader_, buffer, sizeof(buffer), &seq);
            if (status == keel::dp::ReadStatus::kEmpty) {
                break;
            }
            if (status != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                break;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const keel::e2e::Verdict verdict =
                checker_.Verify(buffer, kObjectsFrameBytes, &payload, &payload_len);
            if (verdict != keel::e2e::Verdict::kOk && verdict != keel::e2e::Verdict::kLost) {
                continue;
            }
            if (payload_len != sizeof(ObjectsFrame)) {
                continue;
            }
            std::memcpy(&objects, payload, sizeof(objects));
            have_objects = true;
        }
        if (have_objects) {
            target_ = objects;
            have_target_ = true;
        } else {
            ++empty_cycles_;
        }
        const double range = have_target_ ? static_cast<double>(target_.nearest_range) : 2.0;
        const double command = 1.0 * (2.0 - range);

        CmdFrame cmd{};
        cmd.stamp_ns = NowNs();
        cmd.seq = seq_;
        cmd.command = command;
        uint8_t out[kCmdFrameBytes];
        const size_t sealed = keel::e2e::Seal(out, sizeof(out), &cmd, sizeof(cmd), kCmdDataId,
                                              static_cast<uint32_t>(seq_));
        if (sealed == 0u) {
            return;
        }
        if (output_->Publish(out, sealed, keel::dp::Overwrite::kAllow) ==
            keel::dp::PublishStatus::kOk) {
            ++seq_;
        }
    }

private:
    keel::dp::Ring* input_;
    uint32_t reader_;
    keel::dp::Ring* output_;
    keel::e2e::Checker checker_;
    ObjectsFrame target_{};
    uint64_t read_errors_ = 0;
    uint64_t empty_cycles_ = 0;
    uint32_t seq_ = 0;
    bool have_target_ = false;
};

/// M-JIT-02 的测点：1 kHz 控制环。
///
/// 每拍只做"读最新一帧 + 一次 P 控制 + 发一条 16 B 指令"，工作量在 1 µs 以内，
/// 所以测到的间隔偏差基本就是"调度器让不让它按时跑"，而不是"它自己算不完"。
class CtrlLoopProbe final : public Probe {
public:
    /// inject_delay_us > 0：阳性对照。只应在加载档启用，每 kGateInjectPeriod 拍
    /// 在记录"进入 Step 的时刻"之前忙等 inject_delay_us，模拟负载相关的唤醒延迟
    /// 回归。它不改变 Step 的工作量（记录时刻之后就结束），所以只有"相邻间隔"
    /// 判据能看见它——这正是门禁要验证的东西。
    CtrlLoopProbe(keel::dp::Ring* input, uint32_t reader, keel::dp::Ring* output,
                  int inject_delay_us)
        : Probe(400000),
          input_(input),
          reader_(reader),
          output_(output),
          inject_delay_us_(inject_delay_us) {}

    std::string counters() const override {
        return "out=" + std::to_string(out_seq_) + " torn=" + std::to_string(torn_) +
               " frames=" + std::to_string(frames_);
    }

protected:
    void BeforeSample() override {
        if (inject_delay_us_ <= 0) {
            return;
        }
        if ((++inject_tick_ % kGateInjectPeriod) != 0u) {
            return;
        }
        const uint64_t until = NowNs() + static_cast<uint64_t>(inject_delay_us_) * 1000ull;
        while (NowNs() < until) {
            // 忙等：模拟被调度器拖住，而不是主动让出 CPU。
        }
    }

    void Work() override {
        uint8_t buffer[kSmallSlotBytes];
        uint64_t seq = 0;
        const keel::dp::ReadStatus status =
            input_->ReadLatest(reader_, buffer, sizeof(buffer), &seq);
        if (status == keel::dp::ReadStatus::kOk) {
            CmdFrame cmd{};
            std::memcpy(&cmd, buffer + keel::e2e::kHeaderSize, sizeof(cmd));
            command_q16_ = static_cast<int32_t>(cmd.command * 65536.0);
            ++frames_;
        } else if (status == keel::dp::ReadStatus::kTorn) {
            ++torn_;  // kLatest 通道上被覆盖：记下来，用上一拍的值
        }

        OutFrame out_frame{};
        out_frame.stamp_ns = NowNs();
        out_frame.seq = out_seq_;
        out_frame.command_q16 = command_q16_;
        uint8_t out[kOutFrameBytes];
        const size_t sealed =
            keel::e2e::Seal(out, sizeof(out), &out_frame, sizeof(out_frame), kOutDataId, out_seq_);
        if (sealed == 0u) {
            return;
        }
        if (output_->Publish(out, sealed, keel::dp::Overwrite::kAllow) ==
            keel::dp::PublishStatus::kOk) {
            ++out_seq_;
        }
    }

private:
    keel::dp::Ring* input_;
    uint32_t reader_;
    keel::dp::Ring* output_;
    int32_t command_q16_ = 0;
    uint64_t torn_ = 0;
    uint64_t frames_ = 0;
    uint32_t out_seq_ = 0;
    int inject_delay_us_ = 0;
    uint64_t inject_tick_ = 0;
};

/// 10 kHz 高频数据通道的发布端：每拍塞 4 KB。
class Data10kProbe final : public Probe {
public:
    explicit Data10kProbe(keel::dp::Ring* ring) : Probe(1200000), ring_(ring) {
        std::memset(payload_, 0, sizeof(payload_));
    }

    std::string counters() const override { return "frames=" + std::to_string(seq_); }

protected:
    void Work() override {
        std::memset(payload_, static_cast<int>(seq_ & 0xffu), sizeof(payload_));
        payload_[0] = static_cast<uint8_t>(seq_);
        if (ring_->Publish(payload_, sizeof(payload_), keel::dp::Overwrite::kAllow) ==
            keel::dp::PublishStatus::kOk) {
            ++seq_;
        }
    }

private:
    keel::dp::Ring* ring_;
    uint8_t payload_[kDataSlotBytes];
    uint64_t seq_ = 0;
};

void DataReaderLoop(keel::dp::Ring* ring, uint32_t reader, std::atomic<bool>* stop,
                    std::atomic<uint64_t>* frames, int core) {
    if (core >= 0) {
        PinThisThread(core);
    }
    std::vector<uint8_t> buffer(kDataSlotBytes);
    uint64_t last_seq = 0;
    uint64_t local = 0;
    while (!stop->load(std::memory_order_relaxed)) {
        const uint64_t seq = ring->latest_seq();
        if (seq == last_seq) {
            continue;  // 自旋：10 kHz 通道的消费者不睡（睡了就丢掉全部帧）
        }
        uint64_t got = 0;
        const keel::dp::ReadStatus status =
            ring->ReadLatest(reader, buffer.data(), buffer.size(), &got);
        if (status == keel::dp::ReadStatus::kOk) {
            last_seq = got;
            ++local;
        }
    }
    frames->store(local, std::memory_order_relaxed);
}

// ---------------------------------------------------------------- 6. 档位与运行

struct Level {
    int busy = 0;
    int mem = 0;
    bool own = false;  // true: 忙线程钉到保留核（含控制环那颗）

    std::string label() const {
        return "busy" + std::to_string(busy) + "_mem" + std::to_string(mem) + "_" +
               (own ? "own" : "iso");
    }
};

struct CorePlan {
    int ctrl = -1;
    int data = -1;
    int sensor = -1;
    int perception = -1;
    int control = -1;
    int reader = -1;
    std::vector<int> reserved;    // 上面几个里 >= 0 的
    std::vector<int> background;  // 非保留核

    static CorePlan Build(int ncpu) {
        CorePlan plan;
        if (ncpu < 8) {
            // 核太少：钉核只会制造假象，全部交给 CFS，并在输出里注明。
            return plan;
        }
        plan.ctrl = ncpu - 1;
        plan.data = ncpu - 2;
        plan.sensor = ncpu - 3;
        plan.perception = ncpu - 4;
        plan.control = ncpu - 5;
        plan.reader = ncpu - 6;
        plan.reserved = {plan.ctrl,       plan.data,    plan.sensor,
                         plan.perception, plan.control, plan.reader};
        for (int core = 0; core < ncpu; ++core) {
            if (std::find(plan.reserved.begin(), plan.reserved.end(), core) ==
                plan.reserved.end()) {
                plan.background.push_back(core);
            }
        }
        return plan;
    }

    int BackgroundCore(size_t index) const {
        if (background.empty()) {
            return -1;
        }
        return background[index % background.size()];
    }

    /// own 档：前 |reserved| 个线程依次钉到保留核（第 1 个就是控制环那颗）。
    int OwnCore(size_t index) const {
        if (reserved.empty()) {
            return -1;
        }
        if (index < reserved.size()) {
            return reserved[index];
        }
        return BackgroundCore(index - reserved.size());
    }
};

struct RoundResult {
    Level level;
    int round = 0;
    double wall_s = 0.0;
    double load1_before = 0.0;
    double load1_after = 0.0;
    double sys_busy_pct = 0.0;
    double proc_cpu_pct = 0.0;
    double freq_median_mhz = 0.0;
    double freq_max_mhz = 0.0;
    uint64_t reader_frames = 0;
    uint64_t sched_overruns = 0;
    bool ok = false;
    std::vector<ComponentRunResult> components;
    std::vector<Stats> stats;
};

class Harness {
public:
    Harness(const Level& level, const CorePlan& plan, int seconds, size_t mem_mb,
            int inject_delay_us)
        : level_(level),
          plan_(plan),
          seconds_(seconds),
          mem_bytes_(mem_mb * 1024ull * 1024ull),
          inject_delay_us_(inject_delay_us) {
        scan_.reset(new keel::dp::Ring(kScanDepth, kSmallSlotBytes, 2));
        objects_.reset(new keel::dp::Ring(kObjectsDepth, kSmallSlotBytes, 2));
        cmd_.reset(new keel::dp::Ring(kCmdDepth, kSmallSlotBytes, 2));
        out_.reset(new keel::dp::Ring(kOutDepth, kSmallSlotBytes, 2));
        data_.reset(new keel::dp::Ring(kDataDepth, kDataSlotBytes, 2));
        perception_reader_ = scan_->AttachReader().value_or(0);
        control_reader_ = objects_->AttachReader().value_or(0);
        ctrl1k_reader_ = cmd_->AttachReader().value_or(0);
        data_reader_ = data_->AttachReader().value_or(0);
    }

    ~Harness() {
        scan_->DetachReader(perception_reader_);
        objects_->DetachReader(control_reader_);
        cmd_->DetachReader(ctrl1k_reader_);
        data_->DetachReader(data_reader_);
    }

    Harness(const Harness&) = delete;
    Harness& operator=(const Harness&) = delete;

    RoundResult Run(int round) {
        RoundResult result;
        result.level = level_;
        result.round = round;

        std::vector<keel::ScheduleConfig> configs(5);
        configs[0].name = "sensor";
        configs[0].rate_hz = kSensorRateHz;
        configs[0].core = plan_.sensor;
        configs[1].name = "perception";
        configs[1].rate_hz = kPerceptionRateHz;
        configs[1].core = plan_.perception;
        configs[2].name = "control";
        configs[2].rate_hz = kControlRateHz;
        configs[2].core = plan_.control;
        configs[3].name = "ctrl1k";
        configs[3].rate_hz = kCtrlRateHz;
        configs[3].core = plan_.ctrl;
        configs[3].priority = 80;  // 非 root 会 EPERM：结果是 fifo=0，照实报
        configs[4].name = "data10k";
        configs[4].rate_hz = kDataRateHz;
        configs[4].core = plan_.data;

        keel::Scheduler scheduler(configs);
        std::vector<Probe*> probes;
        {
            auto sensor = std::make_unique<SensorProbe>(scan_.get());
            auto perception =
                std::make_unique<PerceptionProbe>(scan_.get(), perception_reader_, objects_.get());
            auto control =
                std::make_unique<ControlProbe>(objects_.get(), control_reader_, cmd_.get());
            // 阳性对照只注入到有压力线程的档位：空载档必须保持干净基线，否则
            // "加载后放大"就无从比较（见文件头 --gate 说明）。
            const int inject = (level_.busy + level_.mem) > 0 ? inject_delay_us_ : 0;
            auto ctrl1k =
                std::make_unique<CtrlLoopProbe>(cmd_.get(), ctrl1k_reader_, out_.get(), inject);
            auto data = std::make_unique<Data10kProbe>(data_.get());
            probes = {sensor.get(), perception.get(), control.get(), ctrl1k.get(), data.get()};
            if (!scheduler.SetComponent(0, std::move(sensor)) ||
                !scheduler.SetComponent(1, std::move(perception)) ||
                !scheduler.SetComponent(2, std::move(control)) ||
                !scheduler.SetComponent(3, std::move(ctrl1k)) ||
                !scheduler.SetComponent(4, std::move(data))) {
                std::fprintf(stderr, "[error] SetComponent 失败\n");
                return result;
            }
        }

        // 压力线程先起、调度器后起：控制环一上电就在负载下。
        MemCycle* cycle = level_.mem > 0 ? &mem_cycle() : nullptr;
        std::atomic<bool> stop{false};
        std::vector<std::thread> stress;
        for (int i = 0; i < level_.busy; ++i) {
            const int core = level_.own ? plan_.OwnCore(static_cast<size_t>(i))
                                        : plan_.BackgroundCore(static_cast<size_t>(i));
            stress.emplace_back([&stop, cycle, i, core] {
                if (core >= 0) {
                    PinThisThread(core);
                }
                StressLoop(nullptr, &stop, static_cast<uint64_t>(i) * 2654435761ull + 1ull);
            });
        }
        for (int i = 0; i < level_.mem; ++i) {
            const int core = level_.own ? plan_.OwnCore(static_cast<size_t>(level_.busy + i))
                                        : plan_.BackgroundCore(static_cast<size_t>(i));
            stress.emplace_back([&stop, cycle, i, core] {
                if (core >= 0) {
                    PinThisThread(core);
                }
                StressLoop(cycle, &stop, static_cast<uint64_t>(i) * 0x9e3779b9ull + 7ull);
            });
        }

        std::atomic<bool> reader_stop{false};
        std::atomic<uint64_t> reader_frames{0};
        std::thread reader([this, &reader_stop, &reader_frames] {
            DataReaderLoop(data_.get(), data_reader_, &reader_stop, &reader_frames, plan_.reader);
        });

        const double load_before = Load1();
        const SystemCpu cpu_before = ReadSystemCpu();
        const uint64_t proc_before = ProcCpuNs();
        const uint64_t wall_begin = NowNs();

        if (!scheduler.Start()) {
            std::fprintf(stderr, "[error] Scheduler::Start() 失败\n");
            reader_stop.store(true);
            reader.join();
            stop.store(true);
            for (std::thread& thread : stress) {
                thread.join();
            }
            return result;
        }
        std::this_thread::sleep_for(
            std::chrono::milliseconds(static_cast<int64_t>(seconds_) * 1000));
        scheduler.Stop();

        const uint64_t wall_ns = NowNs() - wall_begin;
        const SystemCpu cpu_after = ReadSystemCpu();
        const uint64_t proc_after = ProcCpuNs();

        reader_stop.store(true);
        reader.join();
        stop.store(true);
        for (std::thread& thread : stress) {
            thread.join();
        }

        result.wall_s = static_cast<double>(wall_ns) / 1e9;
        result.load1_before = load_before;
        result.load1_after = Load1();
        const uint64_t total_ticks = cpu_after.total_ticks - cpu_before.total_ticks;
        result.sys_busy_pct =
            total_ticks == 0u
                ? 0.0
                : 100.0 * static_cast<double>(cpu_after.busy_ticks - cpu_before.busy_ticks) /
                      static_cast<double>(total_ticks);
        result.proc_cpu_pct =
            100.0 * static_cast<double>(proc_after - proc_before) / static_cast<double>(wall_ns);
        result.reader_frames = reader_frames.load();
        const Frequency freq = ReadFrequency(NCpu());
        result.freq_median_mhz = freq.median_mhz;
        result.freq_max_mhz = freq.max_mhz;

        const std::vector<keel::Scheduler::Stats> sched_stats = scheduler.stats();
        for (size_t i = 0; i < probes.size(); ++i) {
            ComponentRunResult component;
            component.name = configs[i].name;
            component.rate_hz = configs[i].rate_hz;
            component.cpu_ns = static_cast<double>(probes[i]->cpu_ns());
            component.counters = probes[i]->counters();
            component.stamps = std::move(probes[i]->stamps());
            component.durations = std::move(probes[i]->durations());
            if (i < sched_stats.size()) {
                component.core = sched_stats[i].core_actual;
                component.fifo = sched_stats[i].priority_applied;
                result.sched_overruns += sched_stats[i].overruns;
            }
            result.components.push_back(std::move(component));
        }
        for (const ComponentRunResult& component : result.components) {
            result.stats.push_back(ComputeStats(component, static_cast<double>(wall_ns)));
        }
        result.ok = true;
        return result;
    }

private:
    MemCycle& mem_cycle() {
        if (!mem_cycle_) {
            mem_cycle_.reset(new MemCycle(mem_bytes_));
        }
        return *mem_cycle_;
    }

    Level level_;
    CorePlan plan_;
    int seconds_ = 60;
    size_t mem_bytes_ = 128ull * 1024 * 1024;
    int inject_delay_us_ = 0;
    std::unique_ptr<MemCycle> mem_cycle_;

    std::unique_ptr<keel::dp::Ring> scan_;
    std::unique_ptr<keel::dp::Ring> objects_;
    std::unique_ptr<keel::dp::Ring> cmd_;
    std::unique_ptr<keel::dp::Ring> out_;
    std::unique_ptr<keel::dp::Ring> data_;
    uint32_t perception_reader_ = 0;
    uint32_t control_reader_ = 0;
    uint32_t ctrl1k_reader_ = 0;
    uint32_t data_reader_ = 0;
};

// ---------------------------------------------------------------- 7. 汇总与打印

/// 一个档位的累积结果。
///
/// 为什么要把样本从 RoundResult 里"抽走"再合并：一轮 100 s 的 10 kHz 组件有 100 万
/// 个样本，9 档 × 3 轮全留在内存里要 500 MB。抽走之后 RoundResult 只剩统计量。
/// 分位数必须在合并后的样本上重算——对各轮的分位数取平均是错的（这不是"分位数
/// 可平均"的分布）。
struct LevelAccumulator {
    Level level;
    std::vector<ComponentRunResult> pooled;
    std::vector<RoundResult> rounds;
    double wall_s = 0.0;
};

void Absorb(LevelAccumulator* accumulator, RoundResult* round) {
    if (accumulator->pooled.empty()) {
        accumulator->pooled.resize(round->components.size());
        for (size_t i = 0; i < round->components.size(); ++i) {
            accumulator->pooled[i].name = round->components[i].name;
            accumulator->pooled[i].rate_hz = round->components[i].rate_hz;
            accumulator->pooled[i].core = round->components[i].core;
            accumulator->pooled[i].fifo = round->components[i].fifo;
        }
    }
    for (size_t i = 0; i < round->components.size() && i < accumulator->pooled.size(); ++i) {
        ComponentRunResult& source = round->components[i];
        ComponentRunResult& target = accumulator->pooled[i];
        target.stamps.insert(target.stamps.end(), source.stamps.begin(), source.stamps.end());
        target.durations.insert(target.durations.end(), source.durations.begin(),
                                source.durations.end());
        target.cpu_ns += source.cpu_ns;
        target.core = source.core;
        target.fifo = source.fifo;
        std::vector<uint64_t>().swap(source.stamps);
        std::vector<uint64_t>().swap(source.durations);
    }
    accumulator->wall_s += round->wall_s;
}

std::vector<Stats> ComputePooledStats(const LevelAccumulator& accumulator) {
    std::vector<Stats> stats;
    stats.reserve(accumulator.pooled.size());
    for (const ComponentRunResult& component : accumulator.pooled) {
        stats.push_back(ComputeStats(component, accumulator.wall_s * 1e9));
    }
    return stats;
}

void PrintRound(const RoundResult& round, int index, int total) {
    std::printf("\n--- %s round %d/%d：%.1f s，忙线程 %d，内存线程 %d ---\n",
                round.level.label().c_str(), index, total, round.wall_s, round.level.busy,
                round.level.mem);
    std::printf(
        "  load1 %.2f -> %.2f  整机 busy %.1f%%  本进程 CPU %.1f%%（= %.2f 核）  "
        "freq %.0f/%.0f MHz  sched_overruns %llu  10k 读者帧 %llu\n",
        round.load1_before, round.load1_after, round.sys_busy_pct, round.proc_cpu_pct,
        round.proc_cpu_pct / 100.0, round.freq_median_mhz, round.freq_max_mhz,
        static_cast<unsigned long long>(round.sched_overruns),
        static_cast<unsigned long long>(round.reader_frames));
    for (const Stats& stats : round.stats) {
        PrintStatsLine(stats);
    }
    for (const ComponentRunResult& component : round.components) {
        if (!component.counters.empty()) {
            std::printf("             %-10s %s\n", component.name.c_str(),
                        component.counters.c_str());
        }
    }
}

void PrintRoundJson(const RoundResult& round, int index) {
    std::printf("ROUND {\"level\":\"%s\",\"round\":%d,", round.level.label().c_str(), index);
    std::printf(
        "\"wall_s\":%.3f,\"load1_before\":%.2f,\"load1_after\":%.2f,\"sys_busy_pct\":%.2f,"
        "\"proc_cpu_pct\":%.2f,\"freq_median_mhz\":%.1f,\"freq_max_mhz\":%.1f,"
        "\"sched_overruns\":%llu,\"reader_frames\":%llu,\"comps\":{",
        round.wall_s, round.load1_before, round.load1_after, round.sys_busy_pct, round.proc_cpu_pct,
        round.freq_median_mhz, round.freq_max_mhz,
        static_cast<unsigned long long>(round.sched_overruns),
        static_cast<unsigned long long>(round.reader_frames));
    for (size_t i = 0; i < round.stats.size(); ++i) {
        if (i != 0u) {
            std::printf(",");
        }
        PrintStatsJson(stdout, round.stats[i]);
    }
    std::printf("}}\n");
}

int PrintLevel(const LevelAccumulator& accumulator, bool warn_thin) {
    if (accumulator.rounds.empty()) {
        return 0;
    }
    const Level& level = accumulator.level;
    const double n = static_cast<double>(accumulator.rounds.size());
    double load_before = 0.0;
    double load_after = 0.0;
    double sys_busy = 0.0;
    double proc_cpu = 0.0;
    double freq_median = 0.0;
    double freq_max = 0.0;
    for (const RoundResult& round : accumulator.rounds) {
        load_before += round.load1_before;
        load_after += round.load1_after;
        sys_busy += round.sys_busy_pct;
        proc_cpu += round.proc_cpu_pct;
        freq_median += round.freq_median_mhz;
        freq_max += round.freq_max_mhz;
    }

    const std::vector<Stats> pooled = ComputePooledStats(accumulator);
    int thin = 0;
    std::printf("\n=== LEVEL %s（%zu 轮样本合并后重算分位数）===\n", level.label().c_str(),
                accumulator.rounds.size());
    for (const Stats& item : pooled) {
        PrintStatsLine(item);
        // p99.9 至少要有 1 万样本才谈得上统计意义（100 Hz × 90 s = 9000，本来就薄）。
        if (warn_thin && item.samples < 10000u) {
            std::printf("             [thin] %s 只有 %llu 个样本，p99.9 统计意义不足\n",
                        item.name.c_str(), static_cast<unsigned long long>(item.samples));
            ++thin;
        }
    }
    std::printf("LEVEL {\"level\":\"%s\",\"busy\":%d,\"mem\":%d,\"own\":%s,\"rounds\":%zu,",
                level.label().c_str(), level.busy, level.mem, level.own ? "true" : "false",
                accumulator.rounds.size());
    std::printf(
        "\"load1_before\":%.2f,\"load1_after\":%.2f,\"sys_busy_pct\":%.1f,"
        "\"proc_cpu_pct\":%.1f,\"freq_median_mhz\":%.0f,\"freq_max_mhz\":%.0f,\"comps\":{",
        load_before / n, load_after / n, sys_busy / n, proc_cpu / n, freq_median / n, freq_max / n);
    for (size_t i = 0; i < pooled.size(); ++i) {
        if (i != 0u) {
            std::printf(",");
        }
        PrintStatsJson(stdout, pooled[i]);
    }
    std::printf("},\"per_round\":[");
    for (size_t r = 0; r < accumulator.rounds.size(); ++r) {
        const RoundResult& round = accumulator.rounds[r];
        if (r != 0u) {
            std::printf(",");
        }
        std::printf("{\"round\":%d,\"load1\":%.2f,\"sys_busy_pct\":%.1f", round.round,
                    round.load1_before, round.sys_busy_pct);
        for (const Stats& item : round.stats) {
            std::printf(",\"%s_p999\":%.3f,\"%s_skip\":%llu", item.name.c_str(),
                        item.jitter_p999_us, item.name.c_str(),
                        static_cast<unsigned long long>(item.skipped_periods));
        }
        std::printf("}");
    }
    std::printf("]}\n");
    std::fflush(stdout);
    return thin;
}

// ---------------------------------------------------------------- 8. 参数

struct Options {
    std::vector<Level> plan;
    int seconds = 100;
    int rounds = 3;
    size_t mem_mb = 128;
    std::string order = "interleave";
    bool gate = false;        // ctest 门禁：判加载/空载的放大倍数
    int inject_delay_us = 0;  // 阳性对照：加载档每 32 拍注入的唤醒延迟
};

bool ParseLevel(const std::string& token, Level* out) {
    int busy = 0;
    int mem = 0;
    char scope[8] = {0};
    if (std::sscanf(token.c_str(), "%d/%d/%7s", &busy, &mem, scope) != 3) {
        return false;
    }
    if (busy < 0 || busy > 64 || mem < 0 || mem > 16) {
        return false;
    }
    const std::string scope_text(scope);
    if (scope_text != "iso" && scope_text != "own") {
        return false;
    }
    out->busy = busy;
    out->mem = mem;
    out->own = scope_text == "own";
    return true;
}

bool ParsePlan(const std::string& text, std::vector<Level>* out) {
    size_t begin = 0;
    while (begin <= text.size()) {
        size_t end = text.find(',', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string token = text.substr(begin, end - begin);
        if (!token.empty()) {
            Level level;
            if (!ParseLevel(token, &level)) {
                std::fprintf(stderr, "档位写法不对：%s（应为 忙/内存/iso|own）\n", token.c_str());
                return false;
            }
            out->push_back(level);
        }
        if (end == text.size()) {
            break;
        }
        begin = end + 1;
    }
    return !out->empty();
}

void PrintUsage() {
    std::printf(
        "jit_w5 —— M-JIT-02 / W5 控制环抖动\n"
        "  --gate          自适应门禁：3 轮 × 2 s 空载/加载交替，判放大倍数；\n"
        "                  环境不满足时打印 [skip] 并 exit 0\n"
        "  --inject-delay-us <µs>  阳性对照（仅 --gate）：加载档每 32 拍在记录时刻\n"
        "                  前忙等指定微秒数，用于验证判据会报红\n"
        "  --plan <档位>   smoke | full | 逗号分隔的 忙/内存/iso|own\n"
        "  --seconds <s>   每轮时长（默认 100）\n"
        "  --rounds <n>    每档轮数（默认 3）\n"
        "  --mem-mb <mb>   内存压力数组大小（默认 128）\n"
        "  --order <顺序>  interleave（默认，各档交错跑）| level（一档连跑）\n"
        "  --list          只打印将要跑的档位\n");
}

// ---------------------------------------------------------------- 8.5 门禁判决

/// 一个档位在门禁口径下的汇总。
///
/// 判决用"每轮 p99 的中位数"而不是合并样本的 p99：共享机上偶尔一整轮被别的
/// 进程打断，合并 p99 会被这一轮拖走；中位数要求 3 轮里至少 2 轮一致，单轮
/// 突发不改变判决。合并统计仍然打印，供人看整体分布。
struct GateLevel {
    const char* role = "";
    const LevelAccumulator* accumulator = nullptr;
    std::vector<double> round_p95_us;
    std::vector<double> round_p99_us;
    std::vector<double> round_step_p50_us;
    double median_p95_us = 0.0;
    double median_p99_us = 0.0;
    double median_step_p50_us = 0.0;
    Stats pooled;
    size_t min_round_samples = 0;
    double mean_sys_busy_pct = 0.0;
    double mean_proc_cpu_pct = 0.0;
    double mean_load1_before = 0.0;
    double external_busy_pct = 0.0;
    bool ok = true;
    std::string why;
};

/// 从一轮里找 ctrl1k 的统计；没有就返回 nullptr。
const Stats* FindCtrl1k(const std::vector<Stats>& stats) {
    for (const Stats& item : stats) {
        if (item.name == "ctrl1k") {
            return &item;
        }
    }
    return nullptr;
}

GateLevel SummarizeGateLevel(const char* role, const LevelAccumulator& accumulator, int ncpu,
                             size_t min_samples) {
    GateLevel out;
    out.role = role;
    out.accumulator = &accumulator;
    if (accumulator.rounds.empty()) {
        out.ok = false;
        out.why = "一轮都没跑成";
        return out;
    }

    const std::vector<Stats> pooled = ComputePooledStats(accumulator);
    const Stats* pooled_ctrl = FindCtrl1k(pooled);
    if (pooled_ctrl == nullptr) {
        out.ok = false;
        out.why = "合并统计里没有 ctrl1k";
        return out;
    }
    out.pooled = *pooled_ctrl;

    bool first = true;
    for (const RoundResult& round : accumulator.rounds) {
        const Stats* ctrl = FindCtrl1k(round.stats);
        if (ctrl == nullptr) {
            out.ok = false;
            out.why = "某一轮没有 ctrl1k 统计";
            return out;
        }
        out.round_p95_us.push_back(ctrl->jitter_p95_us);
        out.round_p99_us.push_back(ctrl->jitter_p99_us);
        out.round_step_p50_us.push_back(ctrl->step_p50_us);
        out.min_round_samples =
            first ? ctrl->samples : std::min(out.min_round_samples, ctrl->samples);
        first = false;
        out.mean_sys_busy_pct += round.sys_busy_pct;
        out.mean_proc_cpu_pct += round.proc_cpu_pct;
        out.mean_load1_before += round.load1_before;
        if (ctrl->samples < min_samples) {
            out.ok = false;
            out.why = "某一轮 ctrl1k 只有 " + std::to_string(ctrl->samples) + " 个样本（下限 " +
                      std::to_string(min_samples) + "）：调度器没有按节拍运行";
            return out;
        }
    }

    const double rounds = static_cast<double>(accumulator.rounds.size());
    out.mean_sys_busy_pct /= rounds;
    out.mean_proc_cpu_pct /= rounds;
    out.mean_load1_before /= rounds;
    // 整机 busy 是"所有核"的口径，proc_cpu_pct 是"单核百分比"；扣掉本进程的贡献
    // 才是外部负载。ncpu >= 1，除零由调用方排除。
    out.external_busy_pct =
        std::max(0.0, out.mean_sys_busy_pct - out.mean_proc_cpu_pct / static_cast<double>(ncpu));
    out.median_p95_us = Median(&out.round_p95_us);
    out.median_p99_us = Median(&out.round_p99_us);
    out.median_step_p50_us = Median(&out.round_step_p50_us);
    return out;
}

void PrintGateLevel(const GateLevel& level) {
    std::printf(
        "  %-4s %-14s 轮=%zu  样本/轮>=%-5zu  p95中位=%9.3f µs  p99中位=%9.3f µs  "
        "p99合并=%9.3f  "
        "step_p50=%6.3f  本进程CPU=%6.1f%%  整机busy=%5.1f%%  外部busy=%5.1f%%  load1=%.2f\n",
        level.role, level.accumulator->level.label().c_str(), level.accumulator->rounds.size(),
        level.min_round_samples, level.median_p95_us, level.median_p99_us,
        level.pooled.jitter_p99_us, level.median_step_p50_us, level.mean_proc_cpu_pct,
        level.mean_sys_busy_pct, level.external_busy_pct, level.mean_load1_before);
    std::printf("       各轮 p95 =");
    for (const double value : level.round_p95_us) {
        std::printf(" %.3f", value);
    }
    std::printf(" µs\n");
    std::printf("       各轮 p99 =");
    for (const double value : level.round_p99_us) {
        std::printf(" %.3f", value);
    }
    std::printf(" µs\n");
}

/// 人读文本里的定点小数（std::to_string(double) 会带 6 位，报告里太吵）。
std::string Fixed(double value, int decimals = 1) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.*f", decimals, value);
    return std::string(buffer);
}

/// 门禁判决。返回进程退出码：0 = pass/skip，1 = fail。
int PrintGate(const Options& options, const std::vector<LevelAccumulator>& accums, int ncpu) {
    if (accums.size() != 2) {
        std::fprintf(stderr, "[error] 门禁需要恰好 2 个档位（空载/加载），实际 %zu 个\n",
                     accums.size());
        return 1;
    }
    const size_t expected_samples = static_cast<size_t>(options.seconds) * 1000u;
    const size_t min_samples =
        static_cast<size_t>(static_cast<double>(expected_samples) * kGateSampleRatio);
    const GateLevel idle = SummarizeGateLevel("空载", accums[0], ncpu, min_samples);
    const GateLevel loaded = SummarizeGateLevel("加载", accums[1], ncpu, min_samples);

    std::printf("\n=== GATE：M-JIT-02 自适应判据（判放大倍数，不判绝对抖动）===\n");
    PrintGateLevel(idle);
    PrintGateLevel(loaded);

    std::string verdict = "pass";
    std::string reason;
    std::string detail;
    const auto fail = [&verdict, &reason, &detail](const std::string& name,
                                                   const std::string& text) {
        verdict = "fail";
        reason = name;
        detail = text;
    };
    const auto skip = [&verdict, &reason, &detail](const std::string& name,
                                                   const std::string& text) {
        verdict = "skip";
        reason = name;
        detail = text;
    };

    const double baseline_us = std::max(idle.median_p95_us, kGateBaselineFloorUs);
    const double limit_us =
        std::max(kGateMaxAmplification * baseline_us, idle.median_p95_us + kGateMinExcessUs);
    const double amplification = loaded.median_p95_us / baseline_us;

    // 逐轮配对 + p95 判决。两个理由都是实测（docs/30 §3.2/§3.4）：
    //
    //   1. 配对：同一轮的 idle/loaded 在时间上相邻，整机 2 ms 级突发通常只污染
    //      其中一轮；用合并 p99 / 三轮中位数时 8 次里假红过 1 次（空载中位 9 µs、
    //      加载某轮 124 µs，而另一轮空载 p99 也被推到 999 µs）。
    //   2. p95：一个 20 ms 的 CFS 时间片在 1 kHz × 2 s 窗口里只影响约 1% 的间隔，
    //      却足以把 p99 从 5 µs 推到 1 ms——这是宿主抢占，不是负载放大。100 µs
    //      注入影响 6.25% 的间隔（每 32 拍注入一次、每次影响前后两个间隔），
    //      p95 仍然稳稳落在 100 µs 上。所以判 p95，p99 继续报告但不用来判红。
    //   3. 多数轮通过（3 轮允许 1 轮）：单轮突发不改变判决。
    std::vector<double> round_limits_us;
    size_t violations = 0;
    const size_t paired = std::min(idle.round_p95_us.size(), loaded.round_p95_us.size());
    for (size_t index = 0; index < paired; ++index) {
        const double idle_i = idle.round_p95_us[index];
        const double limit_i =
            std::max(kGateMaxAmplification * std::max(idle_i, kGateBaselineFloorUs),
                     idle_i + kGateMinExcessUs);
        round_limits_us.push_back(limit_i);
        if (loaded.round_p95_us[index] > limit_i) {
            ++violations;
        }
    }
    // 严格多数通过：n 轮里最多 (n-1)/2 轮违规；默认 3 轮 -> 最多 1 轮。
    const size_t violations_allowed = paired == 0 ? 0 : (paired - 1) / 2;

    std::printf("  逐轮配对（同一轮的空载/加载相邻跑，抗整机突发）：\n");
    for (size_t index = 0; index < paired; ++index) {
        std::printf("    r%zu  空载 p95=%9.3f µs  加载 p95=%9.3f µs  上限=%9.3f µs  %s\n",
                    index + 1, idle.round_p95_us[index], loaded.round_p95_us[index],
                    round_limits_us[index],
                    loaded.round_p95_us[index] > round_limits_us[index] ? "VIOLATION" : "ok");
    }

    if (!idle.ok) {
        fail("harness-idle", idle.why);
    } else if (!loaded.ok) {
        fail("harness-loaded", loaded.why);
    } else if (idle.median_step_p50_us > kGateStepP50Us ||
               loaded.median_step_p50_us > kGateStepP50Us) {
        // 自身计算变成瓶颈时，"抖动是调度造成的"这个前提不成立；这条对环境不敏感
        // （实测整机 busy 99.6% 时 p50 仍是 0.15 µs），所以放在 skip 之前判红。
        fail("harness-step", "控制环单步耗时中位数 空载 " + Fixed(idle.median_step_p50_us, 2) +
                                 " µs / 加载 " + Fixed(loaded.median_step_p50_us, 2) +
                                 " µs，超过 " + Fixed(kGateStepP50Us, 1) +
                                 " µs：环自身算不完，不是调度抖动");
    } else if (ncpu < 8) {
        skip("env-ncpu",
             "只有 " + std::to_string(ncpu) + " 核：无法把压力线程放在被测核之外，测量前提不成立");
    } else if (idle.external_busy_pct > kGateEnvBusyPct ||
               idle.mean_load1_before > static_cast<double>(ncpu) * kGateEnvLoadPerCpu) {
        skip("env-busy", "外部负载过高（外部 CPU " + Fixed(idle.external_busy_pct, 1) +
                             "%，load1 " + Fixed(idle.mean_load1_before, 2) + "，核数 " +
                             std::to_string(ncpu) + "）：空载基线不可信");
    } else if (idle.median_p95_us > kGateBaselineUsableUs) {
        skip("baseline-noisy", "空载 p95 中位数 " + Fixed(idle.median_p95_us, 1) + " µs > " +
                                   Fixed(kGateBaselineUsableUs, 1) +
                                   " µs：分辨不了 100 µs 级回归（环境噪声，不是判据放宽）");
    } else if (loaded.mean_proc_cpu_pct - idle.mean_proc_cpu_pct < kGateStressCpuPct) {
        skip("stress-cpu", "加载档本进程 CPU 只比空载多 " +
                               Fixed(loaded.mean_proc_cpu_pct - idle.mean_proc_cpu_pct, 1) +
                               "%（< " + Fixed(kGateStressCpuPct, 1) +
                               "%）：压力线程没真的跑起来（cgroup 限额？）");
    } else if (violations > violations_allowed) {
        fail("amplification", "逐轮配对 " + std::to_string(paired) + " 轮里有 " +
                                  std::to_string(violations) + " 轮加载 p95 超过同轮上限（允许 " +
                                  std::to_string(violations_allowed) +
                                  " 轮）：负载把控制环抖动放大到不可接受");
    }

    if (verdict == "pass") {
        detail = "逐轮配对 " + std::to_string(paired) + " 轮里 " +
                 std::to_string(paired - violations) + " 轮通过（允许 " +
                 std::to_string(violations_allowed) + " 轮违规）；p95 中位 加载/空载 " +
                 Fixed(loaded.median_p95_us, 1) + "/" + Fixed(idle.median_p95_us, 1) +
                 " µs（p99 中位 " + Fixed(loaded.median_p99_us, 1) + "/" +
                 Fixed(idle.median_p99_us, 1) + " µs），放大 " + Fixed(amplification, 2) + " 倍";
    }

    const char* tag = verdict == "pass" ? "[PASS]" : (verdict == "skip" ? "[skip]" : "[FAIL]");
    std::printf("\n  %s %s\n", tag, detail.c_str());
    std::printf(
        "  判据：每轮 loaded_p95 <= max(%.1f × max(idle_p95, %.1f µs), idle_p95 + %.1f µs)；"
        "%zu 轮中最多 %zu 轮超限（中位上限 %.3f µs，中位放大 %.2f 倍）；阳性对照注入 %d µs\n",
        kGateMaxAmplification, kGateBaselineFloorUs, kGateMinExcessUs, paired, violations_allowed,
        limit_us, amplification, options.inject_delay_us);

    // 给 tools/ 与 docs 抄数用；字段只增不改。
    std::printf(
        "GATE {\"verdict\":\"%s\",\"reason\":\"%s\",\"ncpu\":%d,\"seconds\":%d,"
        "\"rounds\":%zu,\"inject_delay_us\":%d,"
        "\"idle\":{\"p95_us\":%.3f,\"p99_us\":%.3f,\"pooled_p99_us\":%.3f,\"step_p50_us\":%.3f,"
        "\"samples_min\":%zu,\"external_busy_pct\":%.2f,\"proc_cpu_pct\":%.2f,\"load1\":%.2f},"
        "\"loaded\":{\"p95_us\":%.3f,\"p99_us\":%.3f,\"pooled_p99_us\":%.3f,\"step_p50_us\":%.3f,"
        "\"samples_min\":%zu,\"external_busy_pct\":%.2f,\"proc_cpu_pct\":%.2f,\"load1\":%.2f},"
        "\"baseline_us\":%.3f,\"limit_us\":%.3f,\"amplification\":%.3f,"
        "\"violations\":%zu,\"violations_allowed\":%zu,\"paired_rounds\":%zu,\"per_round\":[",
        verdict.c_str(), reason.c_str(), ncpu, options.seconds, accums[0].rounds.size(),
        options.inject_delay_us, idle.median_p95_us, idle.median_p99_us, idle.pooled.jitter_p99_us,
        idle.median_step_p50_us, idle.min_round_samples, idle.external_busy_pct,
        idle.mean_proc_cpu_pct, idle.mean_load1_before, loaded.median_p95_us, loaded.median_p99_us,
        loaded.pooled.jitter_p99_us, loaded.median_step_p50_us, loaded.min_round_samples,
        loaded.external_busy_pct, loaded.mean_proc_cpu_pct, loaded.mean_load1_before, baseline_us,
        limit_us, amplification, violations, violations_allowed, paired);
    for (size_t index = 0; index < paired; ++index) {
        std::printf(
            "%s{\"idle_p95_us\":%.3f,\"loaded_p95_us\":%.3f,\"limit_us\":%.3f,"
            "\"idle_p99_us\":%.3f,\"loaded_p99_us\":%.3f}",
            index == 0u ? "" : ",", idle.round_p95_us[index], loaded.round_p95_us[index],
            round_limits_us[index], idle.round_p99_us[index], loaded.round_p99_us[index]);
    }
    std::printf("]}\n");
    std::fflush(stdout);
    return verdict == "fail" ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    bool list_only = false;
    bool plan_given = false;
    bool seconds_given = false;
    bool rounds_given = false;
    bool order_given = false;
    bool inject_given = false;
    std::string plan_text = "full";

    for (int i = 1; i < argc; ++i) {
        const std::string arg(argv[i]);
        if (arg == "--help" || arg == "-h") {
            PrintUsage();
            return 0;
        }
        if (arg == "--list") {
            list_only = true;
            continue;
        }
        if (arg == "--gate") {
            options.gate = true;
            continue;
        }
        if (arg == "--inject-delay-us" && i + 1 < argc) {
            options.inject_delay_us = std::atoi(argv[++i]);
            inject_given = true;
            if (options.inject_delay_us < 0 || options.inject_delay_us > 5000) {
                std::fprintf(stderr, "--inject-delay-us 必须在 0..5000 µs 之间\n");
                return 2;
            }
            continue;
        }
        if (arg == "--plan" && i + 1 < argc) {
            plan_text = argv[++i];
            plan_given = true;
            continue;
        }
        if (arg == "--seconds" && i + 1 < argc) {
            options.seconds = std::atoi(argv[++i]);
            seconds_given = true;
            continue;
        }
        if (arg == "--rounds" && i + 1 < argc) {
            options.rounds = std::atoi(argv[++i]);
            rounds_given = true;
            continue;
        }
        if (arg == "--mem-mb" && i + 1 < argc) {
            options.mem_mb = static_cast<size_t>(std::atoi(argv[++i]));
            continue;
        }
        if (arg == "--order" && i + 1 < argc) {
            options.order = argv[++i];
            order_given = true;
            if (options.order != "interleave" && options.order != "level") {
                std::fprintf(stderr, "--order 只能是 interleave 或 level\n");
                return 2;
            }
            continue;
        }
        std::fprintf(stderr, "无法识别的参数：%s\n", arg.c_str());
        PrintUsage();
        return 2;
    }

    if (options.gate) {
        if (plan_given) {
            std::fprintf(stderr, "--gate 与 --plan 互斥：门禁的档位组合是固定的\n");
            return 2;
        }
        if (order_given && options.order != "interleave") {
            std::fprintf(stderr, "--gate 要求 --order interleave（交错跑才能摊平突发噪声）\n");
            return 2;
        }
        if (!seconds_given) {
            options.seconds = kGateSecondsDefault;
        }
        if (!rounds_given) {
            options.rounds = kGateRoundsDefault;
        }
        options.plan = {Level{0, 0, false}, Level{4, 0, false}};
    } else if (inject_given) {
        std::fprintf(stderr, "--inject-delay-us 只能与 --gate 一起用（它是判据的阳性对照）\n");
        return 2;
    } else if (plan_text == "smoke") {
        // ctest 只跑两档、一轮：证明 harness 能跑通、样本够，不看数字。
        options.plan = {Level{0, 0, false}, Level{4, 0, false}};
        if (options.seconds == 100) {
            options.seconds = 3;
        }
        if (options.rounds == 3) {
            options.rounds = 1;
        }
    } else if (plan_text == "full") {
        // 9 档：空载基线 -> CPU 忙线程 1/2/4/8（iso，只在非保留核上压）
        //       -> 纯内存 -> CPU+内存；own 1/4（忙线程直接占住控制核）。
        options.plan = {
            Level{0, 0, false}, Level{1, 0, false}, Level{2, 0, false},
            Level{4, 0, false}, Level{8, 0, false}, Level{0, 1, false},
            Level{4, 1, false}, Level{1, 0, true},  Level{4, 0, true},
        };
    } else if (!ParsePlan(plan_text, &options.plan)) {
        return 2;
    }

    if (options.seconds < 1 || options.rounds < 1) {
        std::fprintf(stderr, "--seconds/--rounds 必须 >= 1\n");
        return 2;
    }

    const int ncpu = NCpu();
    const CorePlan core_plan = CorePlan::Build(ncpu);
    const Frequency freq = ReadFrequency(ncpu);
    const std::string governor_text =
        ReadSmallFile("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");

    std::printf("keel jit_w5 —— W5 混合负载控制环抖动（M-JIT-02）\n");
    std::printf(
        "  环境：%d 核；钉核 ctrl1k=%d data=%d sensor=%d perception=%d control=%d reader=%d\n",
        ncpu, core_plan.ctrl, core_plan.data, core_plan.sensor, core_plan.perception,
        core_plan.control, core_plan.reader);
    if (core_plan.reserved.empty()) {
        std::printf("  [注意] 核数 < 8：不钉核，全部交给 CFS\n");
    }
    std::printf("  频率：%s（中位 %.0f MHz，最大 %.0f MHz）；governor=%s；内核 %s\n",
                freq.source.c_str(), freq.median_mhz, freq.max_mhz,
                governor_text.empty() ? "n/a" : governor_text.c_str(),
                ReadSmallFile("/proc/sys/kernel/osrelease").c_str());
    std::printf("  计划：%zu 档 × %d 轮 × %d s；load1 %.2f；内存数组 %zu MB\n", options.plan.size(),
                options.rounds, options.seconds, Load1(), options.mem_mb);
    for (const Level& level : options.plan) {
        std::printf("    - %-18s 忙线程 %d，内存线程 %d\n", level.label().c_str(), level.busy,
                    level.mem);
    }
    std::printf("\n");
    std::fflush(stdout);
    if (list_only) {
        return 0;
    }

    int problems = 0;

    // 执行顺序：默认把同一轮的各档连在一起跑（interleave）。
    //
    // 共享机上"这一档跑的那 90 s 里别人在编译什么"是最大的误差源，同一档的 3 轮
    // 连着跑会把这份噪声全算到该档头上。交错之后每档的样本散布在整个测量窗口里，
    // 档与档之间的差别才可比。`--order level` 保留旧的"一档连跑"便于对照。
    std::vector<std::pair<size_t, int>> schedule;
    if (options.order == "level") {
        for (size_t index = 0; index < options.plan.size(); ++index) {
            for (int round = 1; round <= options.rounds; ++round) {
                schedule.emplace_back(index, round);
            }
        }
    } else {
        for (int round = 1; round <= options.rounds; ++round) {
            for (size_t index = 0; index < options.plan.size(); ++index) {
                schedule.emplace_back(index, round);
            }
        }
    }

    std::vector<LevelAccumulator> accums(options.plan.size());
    for (size_t index = 0; index < options.plan.size(); ++index) {
        accums[index].level = options.plan[index];
    }

    for (const std::pair<size_t, int>& item : schedule) {
        LevelAccumulator& accumulator = accums[item.first];
        Harness harness(accumulator.level, core_plan, options.seconds, options.mem_mb,
                        options.inject_delay_us);
        RoundResult result = harness.Run(item.second);
        PrintRound(result, item.second, options.rounds);
        std::fflush(stdout);
        if (!result.ok) {
            ++problems;
            continue;
        }
        PrintRoundJson(result, item.second);
        std::fflush(stdout);
        Absorb(&accumulator, &result);
        accumulator.rounds.push_back(std::move(result));
    }

    for (LevelAccumulator& accumulator : accums) {
        if (accumulator.rounds.empty()) {
            std::printf("\n[error] 档位 %s 一轮都没跑成\n", accumulator.level.label().c_str());
            ++problems;
            continue;
        }
        problems += PrintLevel(accumulator, !options.gate);
    }

    if (options.gate) {
        return PrintGate(options, accums, ncpu);
    }
    std::printf("\n完成：%d 个问题\n", problems);
    return problems == 0 ? 0 : 1;
}
