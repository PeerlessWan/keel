// 故障注入矩阵 F01–F10 的实现与可观测性断言。
//
// 规格见 docs/19-test-matrix.md §4.1（以该表为准）与 docs/10-verification.md §3.1。
// 报告与实测数字见 docs/52-fault-matrix.md。
//
// 这个文件不是"把故障注入器跑一遍"，而是对每条故障回答四个问题：
//   ① 怎么注入（可复现：固定 seed / 真实子进程 / 真实资源耗尽）；
//   ② 系统多久发现（测到第一个可观测信号的时间，单位毫秒）；
//   ③ 发现的是什么（哪个计数器 / 哪个状态 / 哪次级别迁移）；
//   ④ 有没有静默损坏（数据错了但没人发现）——这是最关键的一列。
//
// 注入手段分三类：
//   - 发布路径上的字节变换：keel::fault::Injector（drop / corrupt / duplicate）；
//   - 真实资源故障：填满 kQueue 环（背压）、真实子进程 SIGKILL、SIGSTOP 冻结的
//     对端进程、真实 CPU 饱和线程、ClockMonitor 的注入式时间源；
//   - 应用层策略：Watchdog → Supervisor 的降级链、E2E Checker 的判定统计。
//
// 进程模型（F06 / F10）：
//   父进程建控制段（普通 /dev/shm 段，存握手与诊断计数）→ fork → execl
//   ("/proc/self/exe", "--child", ...)。子进程只靠段名重新 Open 通道/注册表，
//   与 loan_xproc_test.cc 的进程模型一致。
//
// 清理：每个用例用 ShmCleaner（RAII）在退出时 shm_unlink 自己创建的全部名字；
// main 末尾再扫一遍 /dev/shm，确认没有任何本次 run id 的残留。
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。
//
// 三态退出约定（见 docs/74-silent-pass.md，与 lat_1mb / jit_w5 的 0/非 0 对齐）
// ---------------------------------------------------------------------------
//   0   **跑了并通过**，或**环境确实不满足**（某条判据预先声明了环境门限）：
//       后者打印 `[skip] <原因>`、在汇总表里显示 SKIP，并在末尾单独列出"跳过了
//       哪些、为什么"——**跳过不等于通过**，汇总行必须写清 N skipped。
//   1   **跑起来了但判据不成立**（g_failures > 0）或 /dev/shm 有本次 run 的残留。
//   2   用法错误（未知参数 / --only 没匹配到任何用例 → 什么都没跑）。
//
// 关键区别：**"环境确实不支持" ≠ "我以为的代码路径没被执行"**。从前 g_skips 只
// 打印、不进返回值也不进结论行，于是"F09 根本没验证"和"F01–F10 全过"看起来一样。
//
// 运行：
//   ./build/linux/fault_matrix_test                 # 全量（约 15 s）
//   ./build/linux/fault_matrix_test --quick         # 缩短 F05 挂起与 F10 分区
//   ./build/linux/fault_matrix_test --only F07      # 只跑一条（定位用）
//   ./build/linux/fault_matrix_test --child ...     # 内部使用（fork+execl）

#include "keel/channel.h"
#include "keel/discovery.h"
#include "keel/dp/ring.h"
#include "keel/e2e.h"
#include "keel/executor.h"
#include "keel/fault.h"
#include "keel/graph.h"
#include "keel/health.h"
#include "keel/merger.h"
#include "keel/pal/clock.h"
#include "keel/pal/process.h"
#include "keel/pal/shm.h"
#include "keel/scheduler.h"
#include "keel/supervisor.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using keel::ChannelOptions;
using keel::Delivery;
using keel::Level;
using keel::Publisher;
using keel::Subscriber;
using keel::Supervisor;
using keel::Watchdog;

// ------------------------------------------------------------------ 断言与报告

int g_checks = 0;
int g_failures = 0;
const char* g_case = "init";
const char* g_only = nullptr;  // --only Fxx

void CheckImpl(bool ok, const char* file, int line, const char* expr, const char* fmt, ...)
    __attribute__((format(printf, 5, 6)));

void CheckImpl(bool ok, const char* file, int line, const char* expr, const char* fmt, ...) {
    ++g_checks;
    if (ok) {
        return;
    }
    ++g_failures;
    char detail[512];
    detail[0] = '\0';
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(detail, sizeof detail, fmt, ap);
    va_end(ap);
    if (detail[0] != '\0') {
        std::printf("  FAIL [%s] %s:%d  %s  (%s)\n", g_case, file, line, expr, detail);
    } else {
        std::printf("  FAIL [%s] %s:%d  %s\n", g_case, file, line, expr);
    }
}

unsigned long long U(uint64_t value) {
    return static_cast<unsigned long long>(value);
}

/// 相等断言。两边一律折算成无符号整型再比：本文件的比较对象都是计数、枚举和
/// 布尔，折算后既能统一打印，也避免 `size_t` 与 `int` 混比触发 -Wsign-compare
/// （整树 -Werror 下那就是编译失败）。
template <typename A, typename B>
void CheckEqImpl(const A& lhs, const B& rhs, const char* file, int line, const char* left_expr,
                 const char* right_expr) {
    const unsigned long long left = static_cast<unsigned long long>(lhs);
    const unsigned long long right = static_cast<unsigned long long>(rhs);
    ++g_checks;
    if (left == right) {
        return;
    }
    ++g_failures;
    std::printf("  FAIL [%s] %s:%d  %s == %s  (%llu != %llu)\n", g_case, file, line, left_expr,
                right_expr, left, right);
}

#define CHECK(cond) CheckImpl((cond), __FILE__, __LINE__, #cond, "%s", "")
#define CHECKF(cond, ...) CheckImpl((cond), __FILE__, __LINE__, #cond, __VA_ARGS__)
#define CHECK_EQ(lhs, rhs) CheckEqImpl((lhs), (rhs), __FILE__, __LINE__, #lhs, #rhs)

/// 一条用例的结论（main 末尾汇总成矩阵表）。
struct CaseSummary {
    /// 构造函数而不是聚合体：`ReportCase({"F10", ...})` 这类花括号初始化有十几处，
    /// 直接加一个数据成员会触发 -Wmissing-field-initializers（-Werror 下直接编译
    /// 失败）。带默认实参的构造函数让调用点保持原样，同时给 skipped 用例留出
    /// "为什么跳过"的位置。
    CaseSummary(std::string id_in, std::string fault_in, double detect_ms_in, std::string signal_in,
                std::string silent_in, std::string recovery_in, bool skipped_in = false,
                std::string skip_reason_in = {})
        : id(std::move(id_in)),
          fault(std::move(fault_in)),
          detect_ms(detect_ms_in),
          signal(std::move(signal_in)),
          silent(std::move(silent_in)),
          recovery(std::move(recovery_in)),
          skipped(skipped_in),
          skip_reason(std::move(skip_reason_in)) {}

    std::string id;
    std::string fault;
    double detect_ms = -1.0;  // < 0 表示没有观察到可观测信号
    std::string signal;
    std::string silent;  // 静默损坏结论
    std::string recovery;
    /// 环境分辨不出这条判据（例如共享测试机已被别的负载压满）：不算失败，
    /// 汇总表里显示 SKIP，并在末尾单独列出"跳过了哪些、为什么"。
    bool skipped = false;
    /// skipped 的原因（进汇总表的 SKIP 明细；为空时也要给个占位说明）。
    std::string skip_reason;
};

std::vector<CaseSummary> g_summaries;
int g_undetected = 0;  // "注入了但系统毫无反应"的用例数
int g_skips = 0;       // 因环境不可分辨而跳过的用例数

void ReportCase(const CaseSummary& summary) {
    g_summaries.push_back(summary);
    if (summary.skipped) {
        ++g_skips;
        return;
    }
    if (summary.detect_ms < 0.0) {
        ++g_undetected;
        CheckImpl(false, __FILE__, __LINE__, "injected but never detected", "case %s: %s",
                  summary.id.c_str(), summary.fault.c_str());
    }
}

// ------------------------------------------------------------------ 时间

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

double MsBetween(uint64_t start_ns, uint64_t end_ns) {
    if (start_ns == 0 || end_ns == 0 || end_ns < start_ns) {
        return -1.0;
    }
    return static_cast<double>(end_ns - start_ns) / 1e6;
}

void SleepMs(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// ------------------------------------------------------------------ 名字与清理

std::string RunId() {
    return std::to_string(static_cast<long long>(::getpid()));
}

std::string ChanName(const char* tag) {
    return "fm." + RunId() + "." + tag;
}

std::string CtlName(const char* tag) {
    return "fm." + RunId() + ".ctl." + tag;
}

std::string RegName(const char* tag) {
    return "fm." + RunId() + ".reg." + tag;
}

std::string SegNameForChannel(const std::string& channel) {
    return "keel.ch." + channel;
}

/// 用例级清理：析构时无条件 shm_unlink 这些名字。
///
/// 为什么不用 pal::ShmSegment：它的 Unlink() 只在 owner_ 为真时生效，而测试
/// 有时只 Open 了段（例如被 SIGKILL 的子进程留下的段）。清理必须按名字进行。
class ShmCleaner {
public:
    explicit ShmCleaner(std::vector<std::string> names) : names_(std::move(names)) {}
    ~ShmCleaner() {
        for (const std::string& name : names_) {
            ::shm_unlink(("/" + name).c_str());
        }
    }
    ShmCleaner(const ShmCleaner&) = delete;
    ShmCleaner& operator=(const ShmCleaner&) = delete;

    void Add(const std::string& name) { names_.push_back(name); }

private:
    std::vector<std::string> names_;
};

ChannelOptions MakeOptions(const std::string& name, size_t payload_bytes, size_t depth,
                           Delivery delivery, size_t max_subscribers = 2,
                           uint64_t lease_timeout_ns = 1000ull * 1000 * 1000) {
    ChannelOptions options;
    options.name = name;
    options.payload_bytes = payload_bytes;
    options.depth = depth;
    options.max_subscribers = max_subscribers;
    options.delivery = delivery;
    options.lease_timeout_ns = lease_timeout_ns;
    return options;
}

// ------------------------------------------------------------------ E2E 统计

/// 一帧的线上总长 = 12 B 头 + 244 B 载荷。通道的 payload_bytes 就是它。
constexpr size_t kFrameBytes = keel::e2e::kHeaderSize + 244;
constexpr size_t kPayloadBytes = kFrameBytes - keel::e2e::kHeaderSize;
constexpr uint16_t kDataId = 0x4B01;
constexpr uint16_t kPeerDataId = 0x4B02;
constexpr uint16_t kStandbyDataId = 0x4B03;

void FillPayload(uint8_t* payload, size_t len, uint64_t tag) {
    for (size_t i = 0; i < len; ++i) {
        payload[i] = static_cast<uint8_t>(((tag * 131u) + (i * 17u) + (i >> 3)) & 0xFFu);
    }
}

bool PayloadMatches(const uint8_t* payload, size_t len, uint64_t tag) {
    for (size_t i = 0; i < len; ++i) {
        if (payload[i] != static_cast<uint8_t>(((tag * 131u) + (i * 17u) + (i >> 3)) & 0xFFu)) {
            return false;
        }
    }
    return true;
}

/// 封一帧（含 12 B E2E 头）。返回写入字节数，必须等于 kFrameBytes。
size_t SealFrame(uint8_t* out, size_t cap, uint64_t tag, uint16_t data_id, uint32_t seq) {
    uint8_t payload[kPayloadBytes];
    FillPayload(payload, sizeof payload, tag);
    return keel::e2e::Seal(out, cap, payload, sizeof payload, data_id, seq);
}

/// E2E 判定分类计数。`gap` 是所有 kLost 帧的序号跳跃之和——它必须等于注入的
/// 丢弃帧数，否则说明有帧既没被注入也没被 E2E 看见（静默丢失）。
struct E2eTally {
    keel::e2e::Checker checker;
    uint64_t ok = 0;
    uint64_t lost = 0;
    uint64_t gap = 0;
    uint64_t duplicate = 0;
    uint64_t reordered = 0;
    uint64_t bad_crc = 0;
    uint64_t bad_id = 0;
    uint64_t truncated = 0;
    uint64_t accepted = 0;

    explicit E2eTally(uint16_t data_id, uint32_t initial_seq = 0) : checker(data_id, initial_seq) {}

    keel::e2e::Verdict Verify(const uint8_t* frame, size_t frame_len, const uint8_t** payload,
                              size_t* payload_len) {
        const uint32_t expected = checker.expected_seq();
        const uint32_t seq = keel::e2e::detail::LoadLe32(frame + 4);
        const keel::e2e::Verdict verdict = checker.Verify(frame, frame_len, payload, payload_len);
        switch (verdict) {
            case keel::e2e::Verdict::kOk:
                ++ok;
                ++accepted;
                break;
            case keel::e2e::Verdict::kLost:
                ++lost;
                gap += static_cast<uint64_t>(seq - expected);
                ++accepted;
                break;
            case keel::e2e::Verdict::kDuplicate:
                ++duplicate;
                break;
            case keel::e2e::Verdict::kReordered:
                ++reordered;
                break;
            case keel::e2e::Verdict::kBadCrc:
                ++bad_crc;
                break;
            case keel::e2e::Verdict::kBadDataId:
                ++bad_id;
                break;
            case keel::e2e::Verdict::kTruncated:
                ++truncated;
                break;
        }
        return verdict;
    }
};

const char* ReadStatusName(keel::dp::ReadStatus status) {
    switch (status) {
        case keel::dp::ReadStatus::kOk:
            return "kOk";
        case keel::dp::ReadStatus::kEmpty:
            return "kEmpty";
        case keel::dp::ReadStatus::kTooSmall:
            return "kTooSmall";
        case keel::dp::ReadStatus::kTorn:
            return "kTorn";
        case keel::dp::ReadStatus::kCorrupt:
            return "kCorrupt";
        case keel::dp::ReadStatus::kNotInitialized:
            return "kNotInitialized";
        case keel::dp::ReadStatus::kPoisoned:
            return "kPoisoned";
    }
    return "?";
}

// ------------------------------------------------------------------ Watchdog/Supervisor 接线

/// 把看门狗的 slot 接到 Supervisor 的一个触发源上。每 Monitor() 一次 = Check + Tick。
/// 返回值只用于诊断：本拍是否发生了状态迁移（不代表级别迁移）。
bool FeedSupervisor(Watchdog& watchdog, size_t slot, const char* trigger, Supervisor& supervisor) {
    watchdog.Check();
    if (watchdog.state(slot) == keel::HealthState::kOk) {
        supervisor.Clear(trigger);
    } else {
        supervisor.Report(trigger, false);
    }
    const Level before = supervisor.level();
    supervisor.Tick();
    return supervisor.level() != before;
}

std::vector<keel::DegradationRule> OneStepChain(const char* trigger, Level to, uint64_t confirm_ns,
                                                const char* action) {
    return {keel::DegradationRule{trigger, Level::kNormal, to, confirm_ns, action}};
}

Supervisor::Options FastSupervisorOptions() {
    Supervisor::Options options;
    options.action_timeout_ns = 100ull * 1000 * 1000;
    options.recovery_hold_ns = 100ull * 1000 * 1000;
    options.confirmation_from = Level::kSafeStop;
    options.max_inflight_actions = 4;
    return options;
}

// ------------------------------------------------------------------ 子进程

constexpr uint64_t kCtlMagic = 0x464D43544C303031ull;  // "FMCTL001"
constexpr int kHandshakeTimeoutMs = 15000;

/// 父子进程共享的控制块（放在普通 /dev/shm 段里，不放进通道段）。
struct alignas(64) ChildCtl {
    std::atomic<uint64_t> magic{0};
    std::atomic<uint64_t> ready{0};
    std::atomic<uint64_t> pid{0};
    std::atomic<uint64_t> stop{0};
    std::atomic<uint64_t> published{0};
    std::atomic<uint64_t> reclaimed{0};
    std::atomic<uint64_t> reregisters{0};
    std::atomic<uint64_t> error{0};
    /// F06b：子进程把"我确实死在写入中途"这个事实写进共享段（1 = 已挂上 loan）。
    std::atomic<uint64_t> loan_marks{0};
};

void ResetCtl(ChildCtl* ctl) {
    ctl->ready.store(0, std::memory_order_relaxed);
    ctl->pid.store(0, std::memory_order_relaxed);
    ctl->stop.store(0, std::memory_order_relaxed);
    ctl->published.store(0, std::memory_order_relaxed);
    ctl->reclaimed.store(0, std::memory_order_relaxed);
    ctl->reregisters.store(0, std::memory_order_relaxed);
    ctl->error.store(0, std::memory_order_relaxed);
    ctl->loan_marks.store(0, std::memory_order_relaxed);
    ctl->magic.store(kCtlMagic, std::memory_order_release);
}

bool CreateCtl(const std::string& name, keel::pal::ShmSegment* segment, ChildCtl** out) {
    auto segment_value = keel::pal::ShmSegment::Create(name, sizeof(ChildCtl));
    if (!segment_value.has_value()) {
        return false;
    }
    auto* ctl = new (segment_value->data()) ChildCtl;
    ResetCtl(ctl);
    *segment = std::move(*segment_value);
    *out = ctl;
    return true;
}

struct CtlHandle {
    keel::pal::ShmSegment segment;
    ChildCtl* ctl = nullptr;
};

std::optional<CtlHandle> AttachCtl(const std::string& name, int timeout_ms = kHandshakeTimeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        auto segment = keel::pal::ShmSegment::Open(name, sizeof(ChildCtl));
        if (segment.has_value()) {
            auto* ctl = static_cast<ChildCtl*>(segment->data());
            if (ctl->magic.load(std::memory_order_acquire) == kCtlMagic) {
                CtlHandle handle;
                handle.segment = std::move(*segment);
                handle.ctl = ctl;
                return handle;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return std::nullopt;
        }
        SleepMs(1);
    }
}

/// 子进程句柄：析构时确保不会留下孤儿进程（SIGKILL + waitpid）。
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess() { KillAndReap(nullptr); }
    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool Spawn(const char* mode, const std::string& channel, const std::string& ctl,
               const std::string& registry) {
        pid_ = ::fork();
        if (pid_ < 0) {
            return false;
        }
        if (pid_ == 0) {
            // /proc/self/exe 是 Linux 上唯一可靠的自身路径；execl 不搜索 PATH。
            ::execl("/proc/self/exe", "/proc/self/exe", "--child", mode, channel.c_str(),
                    ctl.c_str(), registry.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        return true;
    }

    bool Poll(int* code) {
        if (exited_) {
            if (code != nullptr) {
                *code = code_;
            }
            return true;
        }
        if (pid_ <= 0) {
            return false;
        }
        int status = 0;
        const pid_t result = ::waitpid(pid_, &status, WNOHANG);
        if (result <= 0) {
            return false;
        }
        code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        exited_ = true;
        if (code != nullptr) {
            *code = code_;
        }
        return true;
    }

    bool Wait(int* code, int timeout_ms) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (Poll(code)) {
                return true;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                KillAndReap(code);
                return false;
            }
            SleepMs(1);
        }
    }

    bool KillAndReap(int* code) {
        if (exited_) {
            if (code != nullptr) {
                *code = code_;
            }
            return true;
        }
        if (pid_ > 0) {
            ::kill(pid_, SIGKILL);
        }
        int status = 0;
        const pid_t result = ::waitpid(pid_, &status, 0);
        if (result < 0) {
            return false;
        }
        code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        exited_ = true;
        if (code != nullptr) {
            *code = code_;
        }
        return true;
    }

    pid_t pid() const { return pid_; }
    bool exited() const { return exited_; }

private:
    pid_t pid_ = -1;
    bool exited_ = false;
    int code_ = -1;
};

bool WaitCtlReady(ChildCtl* ctl, ChildProcess* child, int timeout_ms = kHandshakeTimeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (ctl->ready.load(std::memory_order_acquire) == 0) {
        int code = 0;
        if (child != nullptr && child->Poll(&code)) {
            std::printf("  [%s] child exited (%d) before ready\n", g_case, code);
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("  [%s] child timeout waiting for ready\n", g_case);
            return false;
        }
        SleepMs(1);
    }
    return true;
}

// ------------------------------------------------------------------ CPU  burner

/// 真实 CPU 饱和：N 个不睡眠的线程。只用于 F09，析构时保证 join。
class CpuBurners {
public:
    ~CpuBurners() { Stop(); }

    void Start(int count) {
        Stop();
        stop_.store(false, std::memory_order_release);
        threads_.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i) {
            threads_.emplace_back([this, i]() {
                uint64_t x = 0x9E3779B97F4A7C15ull ^ static_cast<uint64_t>(i + 1);
                while (!stop_.load(std::memory_order_acquire)) {
                    for (int k = 0; k < 4096; ++k) {
                        x ^= x << 7;
                        x ^= x >> 9;
                        x ^= x << 8;
                    }
                    asm volatile("" : "+r"(x));  // 防止整段循环被优化掉
                }
                sink_.store(x, std::memory_order_relaxed);
            });
        }
    }

    void Stop() {
        stop_.store(true, std::memory_order_release);
        for (std::thread& thread : threads_) {
            if (thread.joinable()) {
                thread.join();
            }
        }
        threads_.clear();
    }

private:
    std::atomic<bool> stop_{false};
    std::atomic<uint64_t> sink_{0};
    std::vector<std::thread> threads_;
};

// ------------------------------------------------------------------ F01 丢帧

void RunF01Loss() {
    g_case = "F01";
    std::printf("\n[F01] 通道丢帧 1%%：Injector(drop1, seed=42) + E2E 序号\n");
    const std::string channel = ChanName("loss");
    ShmCleaner cleaner({SegNameForChannel(channel)});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 8, Delivery::kQueue);

    keel::fault::Injector injector(keel::fault::Preset("drop1"), 42);
    Watchdog watchdog({"publisher"}, 50ull * 1000 * 1000, 3);
    Supervisor supervisor(OneStepChain("publisher.stall", Level::kDegraded, 0, "degrade"),
                          FastSupervisorOptions());
    std::atomic<uint64_t> degrade_actions{0};
    supervisor.OnAction("degrade", [&degrade_actions](Level) {
        degrade_actions.fetch_add(1, std::memory_order_relaxed);
        return true;
    });

    bool recovered = false;
    uint64_t injected_drops = 0;
    uint64_t holes = 0;
    uint64_t empty_polls = 0;
    uint64_t unexpected_reads = 0;
    uint64_t first_drop_ns = 0;
    uint64_t first_lost_ns = 0;
    E2eTally tally(kDataId);

    {
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F01", "通道丢帧 1%", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }
        const uint64_t torn_before = publisher->ring()->torn_count();
        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];

        for (uint32_t seq = 0; seq < 2000; ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            CHECK_EQ(sealed, kFrameBytes);
            size_t len = sealed;
            const bool passed = injector.BeforePublish(frame, &len);
            if (!passed) {
                ++injected_drops;
                if (first_drop_ns == 0) {
                    first_drop_ns = NowNs();
                }
            } else {
                CHECK(publisher->Publish(frame, len));
            }

            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            const uint64_t read_ns = NowNs();
            if (status == keel::dp::ReadStatus::kEmpty) {
                // 被丢的帧正好是当前最新帧：读者还没东西可读。
                ++empty_polls;
                continue;
            }
            if (status == keel::dp::ReadStatus::kTorn) {
                // 理论上不该发生：丢帧发生在写者发布**之前**，环的序号是连着的
                // （写者根本没写那一帧），读者游标不会跨过任何槽位。
                ++holes;
                continue;
            }
            if (status != keel::dp::ReadStatus::kOk) {
                ++unexpected_reads;
                CHECKF(status == keel::dp::ReadStatus::kOk, "read -> %s", ReadStatusName(status));
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            if (verdict == keel::e2e::Verdict::kLost && first_lost_ns == 0 && first_drop_ns != 0) {
                first_lost_ns = read_ns;
            }
            if (verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) {
                CHECK(payload != nullptr);
                CHECK_EQ(payload_len, kPayloadBytes);
                // 载荷里的 tag 是**发送侧**的帧号（E2E seq），不是环序号——丢帧之后
                // 两者就不再相等，用环序号校验会把"正确丢帧"误判成载荷错。
                CHECK(PayloadMatches(
                    payload, payload_len,
                    static_cast<uint64_t>(keel::e2e::detail::LoadLe32(read_buffer + 4))));
            } else {
                CHECK(payload == nullptr);
            }
            // 心跳每帧都打：1% 丢帧不该让看门狗误判。
            CHECK(watchdog.Beat(0));
            FeedSupervisor(watchdog, 0, "publisher.stall", supervisor);
        }

        // 收尾：补一帧固定 seq=2000 的干净帧，闭合末尾可能剩下的洞。
        // 注意不能用 expected_seq() 当 seq：被丢的尾帧会被"重新发明"，
        // 序号间隙就消失了，等于测试自己抹掉了丢帧证据。
        {
            const uint32_t tail_seq = 2000;
            const size_t sealed = SealFrame(frame, sizeof frame, tail_seq, kDataId, tail_seq);
            CHECK(publisher->Publish(frame, sealed));
            for (int attempt = 0; attempt < 6; ++attempt) {
                uint64_t ring_seq = 0;
                const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
                if (status == keel::dp::ReadStatus::kEmpty) {
                    ++empty_polls;
                    continue;
                }
                if (status == keel::dp::ReadStatus::kTorn) {
                    ++holes;
                    continue;
                }
                CHECKF(status == keel::dp::ReadStatus::kOk, "tail read -> %s",
                       ReadStatusName(status));
                if (status != keel::dp::ReadStatus::kOk) {
                    break;
                }
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                CHECKF(verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost,
                       "tail verdict %s", VerdictName(verdict));
                break;
            }
        }

        const uint64_t torn_after_loss = publisher->ring()->torn_count();
        const uint64_t lost_at_end = tally.lost;
        const uint64_t gap_at_end = tally.gap;
        const double detect_ms = MsBetween(first_drop_ns, first_lost_ns);

        std::printf("  注入: drop1 seed=42 -> dropped=%llu（2000 帧 × 1%% 期望 ≈20）\n",
                    U(injected_drops));
        std::printf(
            "  发现: E2E kLost=%llu gap_sum=%llu；环 torn 增=%llu（丢帧发生在发布之前，"
            "环序号连续）；空读=%llu；误读=%llu\n",
            U(lost_at_end), U(gap_at_end), U(torn_after_loss - torn_before), U(empty_polls),
            U(unexpected_reads));
        std::printf("  延迟: 丢帧 -> 第一个 kLost %.3f ms（这是丢帧唯一的可观测面）\n", detect_ms);

        CHECKF(injected_drops >= 8 && injected_drops <= 45,
               "drop1 命中数应约 1%%（8..45），实际 %llu", U(injected_drops));
        CHECK_EQ(gap_at_end, injected_drops);  // 每帧丢失都被序号间隙数出来
        CHECKF(lost_at_end <= injected_drops, "kLost=%llu 不应超过丢帧数 %llu", U(lost_at_end),
               U(injected_drops));
        // 丢帧发生在**写者发布之前**：那一帧的字节从来没进过环，环的序号是连续的，
        // 读者游标也不会跨过任何槽位——所以洞里没有洞、torn 不涨。丢帧唯一的可观测
        // 面是 E2E 的序号间隙（上一行的 gap_at_end == injected_drops）。
        // （旧断言是 holes == injected_drops / torn 增量 == injected_drops，
        //  前提不成立：环的 seq 由写者自己推进，丢一帧不会让读者游标跨过槽位。）
        CHECK_EQ(holes, 0);
        CHECK_EQ(torn_after_loss - torn_before, 0);
        CHECK_EQ(unexpected_reads, 0);
        CHECK_EQ(tally.bad_crc, 0);
        CHECK_EQ(tally.duplicate, 0);
        CHECK_EQ(tally.reordered, 0);
        CHECK_EQ(tally.bad_id, 0);

        // 1% 丢帧是"计数，不降级"：看门狗与 Supervisor 都不许动。
        CHECK(watchdog.all_ok());
        CHECK_EQ(watchdog.record(0).missed_windows, 0);
        CHECK(supervisor.level() == Level::kNormal);
        CHECK_EQ(supervisor.stats().transitions, 0);
        CHECK_EQ(degrade_actions, 0);

        // 恢复：注入器关掉，序号从 expected 继续，必须全部 kOk 且不再有洞。
        keel::fault::Injector clean(keel::fault::Preset("none"), 42);
        uint32_t seq = tally.checker.expected_seq();
        const uint64_t torn_before_recovery = publisher->ring()->torn_count();
        uint64_t recovered_frames = 0;
        for (int i = 0; i < 300; ++i, ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            size_t len = sealed;
            CHECK(clean.BeforePublish(frame, &len));
            CHECK(publisher->Publish(frame, len));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "recovery read -> %s",
                   ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "recovery verdict %s", VerdictName(verdict));
            ++recovered_frames;
        }
        CHECK_EQ(recovered_frames, 300);
        CHECK_EQ(publisher->ring()->torn_count() - torn_before_recovery, 0);
        CHECK_EQ(tally.bad_crc, 0);
        recovered = true;
    }

    ReportCase({"F01", "通道丢帧 1%", MsBetween(first_drop_ns, first_lost_ns),
                "E2E kLost（gap_sum=丢帧数）+ 环 torn 洞计数；看门狗/级别全程不动",
                "无（丢帧全部被序号间隙数出；环里没有洞、torn 不涨——丢帧只对 E2E 可见）",
                recovered ? "关掉注入后 300 帧全部 kOk" : "FAILED"});
}

// ------------------------------------------------------------------ F02 位翻转

void RunF02BitFlip() {
    g_case = "F02";
    std::printf("\n[F02] 位翻转：Injector(corrupt@bit=100, seed=7) + E2E CRC\n");
    const std::string channel = ChanName("bitflip");
    ShmCleaner cleaner({SegNameForChannel(channel)});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 8, Delivery::kQueue);

    keel::fault::Injector injector(keel::fault::Preset("corrupt@100"), 7);
    bool recovered = false;
    uint64_t injected = 0;
    uint64_t raw_corrupted = 0;
    uint64_t first_inject_ns = 0;
    uint64_t first_detect_ns = 0;
    E2eTally tally(kDataId);

    {
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F02", "位翻转", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }
        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];

        for (uint32_t seq = 0; seq < 200; ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            size_t len = sealed;
            CHECK(injector.BeforePublish(frame, &len));
            if (injector.last_outcome() == keel::fault::Outcome::kCorrupted) {
                ++injected;
                if (first_inject_ns == 0) {
                    first_inject_ns = NowNs();
                }
            }
            CHECK(publisher->Publish(frame, len));

            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "ring read -> %s", ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            if (!PayloadMatches(read_buffer + keel::e2e::kHeaderSize, kPayloadBytes, seq)) {
                ++raw_corrupted;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            if (verdict == keel::e2e::Verdict::kBadCrc && first_detect_ns == 0 && injected != 0) {
                first_detect_ns = NowNs();
            }
            CHECKF(verdict == keel::e2e::Verdict::kBadCrc, "verdict %s（帧 %u）",
                   VerdictName(verdict), seq);
            CHECK(payload == nullptr);
            CHECK_EQ(payload_len, 0);
            CHECK_EQ(tally.bad_crc, injected);
        }

        std::printf("  注入: 200 帧全部翻 bit 100（载荷第 1 字节的 bit 4）\n");
        std::printf("  发现: 环层原样交付坏帧 %llu 次；E2E kBadCrc=%llu；接受 0 次\n",
                    U(raw_corrupted), U(tally.bad_crc));
        std::printf("  延迟: 翻转 -> 第一个 kBadCrc %.3f ms（同一次读取内）\n",
                    MsBetween(first_inject_ns, first_detect_ns));

        CHECK_EQ(injected, 200);
        CHECK_EQ(raw_corrupted, injected);  // 环层没有载荷校验：坏字节被原样交给读者
        CHECK_EQ(tally.bad_crc, injected);
        CHECK_EQ(tally.accepted, 0);
        CHECK_EQ(tally.lost, 0);
        CHECK_EQ(tally.duplicate, 0);
        CHECK_EQ(tally.truncated, 0);
        CHECK_EQ(publisher->ring()->torn_count(), 0);

        // 恢复：坏帧不推进 expected_seq，干净帧从 0 重新开始即可对上。
        keel::fault::Injector clean(keel::fault::Preset("none"), 7);
        uint32_t seq = tally.checker.expected_seq();
        CHECK_EQ(seq, 0);
        uint64_t recovered_frames = 0;
        for (int i = 0; i < 100; ++i, ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            size_t len = sealed;
            CHECK(clean.BeforePublish(frame, &len));
            CHECK(publisher->Publish(frame, len));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "recovery read -> %s",
                   ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "recovery verdict %s", VerdictName(verdict));
            ++recovered_frames;
        }
        CHECK_EQ(recovered_frames, 100);
        CHECK_EQ(tally.bad_crc, injected);
        recovered = true;
    }

    ReportCase({"F02", "位翻转", MsBetween(first_inject_ns, first_detect_ns),
                "E2E kBadCrc=200/200；环 torn=0、无任何计数器；接受 0 次",
                "有（若消费者不接 E2E，坏载荷会被环静默交付；环层无 CRC）",
                recovered ? "关掉注入后 100 帧 kOk" : "FAILED"});
}

// ------------------------------------------------------------------ F03 重放 / 重复

struct FrameBuf {
    uint8_t bytes[kFrameBytes];
};

void RunF03Replay() {
    g_case = "F03";
    std::printf("\n[F03] 重放旧帧 + 重复投递：E2E 序号状态机\n");
    const std::string channel = ChanName("replay");
    ShmCleaner cleaner({SegNameForChannel(channel)});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 8, Delivery::kQueue);

    bool recovered = false;
    uint64_t first_replay_ns = 0;
    uint64_t first_detect_ns = 0;
    E2eTally tally(kDataId);
    uint64_t replay_rejected = 0;
    uint64_t duplicate_from_injector = 0;
    uint64_t duplicate_detected = 0;

    {
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F03", "重放旧帧", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }
        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];
        std::vector<FrameBuf> sent(20);

        for (uint32_t seq = 0; seq < sent.size(); ++seq) {
            const size_t sealed = SealFrame(sent[seq].bytes, kFrameBytes, seq, kDataId, seq);
            CHECK_EQ(sealed, kFrameBytes);
            CHECK(publisher->Publish(sent[seq].bytes, sealed));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "seed read -> %s", ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "seed verdict %s", VerdictName(verdict));
        }
        CHECK_EQ(tally.ok, sent.size());
        CHECK_EQ(tally.checker.expected_seq(), 20);

        // 重放旧帧 seq=5：倒退超过 1 帧 → kReordered，且不交载荷。
        first_replay_ns = NowNs();
        CHECK(publisher->Publish(sent[5].bytes, kFrameBytes));
        {
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "replay read -> %s",
                   ReadStatusName(status));
            if (status == keel::dp::ReadStatus::kOk) {
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                first_detect_ns = NowNs();
                CHECKF(verdict == keel::e2e::Verdict::kReordered, "旧帧 verdict %s",
                       VerdictName(verdict));
                CHECK(payload == nullptr);
                CHECK_EQ(payload_len, 0);
                ++replay_rejected;
            }
        }
        CHECK_EQ(tally.checker.expected_seq(), 20);

        // 重放刚刚被接受的那一帧 seq=19：kDuplicate，且不推进 expected。
        CHECK(publisher->Publish(sent[19].bytes, kFrameBytes));
        {
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "dup replay read -> %s",
                   ReadStatusName(status));
            if (status == keel::dp::ReadStatus::kOk) {
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                CHECKF(verdict == keel::e2e::Verdict::kDuplicate, "最新帧重放 verdict %s",
                       VerdictName(verdict));
                CHECK(payload == nullptr);
                ++replay_rejected;
            }
        }
        CHECK_EQ(tally.checker.expected_seq(), 20);

        // 恢复：下一个正确序号必须被接受。
        {
            const size_t sealed = SealFrame(frame, sizeof frame, 20, kDataId, 20);
            CHECK(publisher->Publish(frame, sealed));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "resume read -> %s",
                   ReadStatusName(status));
            if (status == keel::dp::ReadStatus::kOk) {
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                CHECKF(verdict == keel::e2e::Verdict::kOk, "resume verdict %s",
                       VerdictName(verdict));
            }
        }

        // 注入器 duplicate10：调用方必须按 kDuplicated 标记真发两次。
        keel::fault::Injector injector(keel::fault::Preset("duplicate10"), 11);
        uint32_t seq = tally.checker.expected_seq();
        const uint64_t expected_before = tally.checker.expected_seq();
        for (int i = 0; i < 200; ++i, ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            size_t len = sealed;
            CHECK(injector.BeforePublish(frame, &len));
            const bool duplicate = injector.last_outcome() == keel::fault::Outcome::kDuplicated;
            CHECK(publisher->Publish(frame, len));
            if (duplicate) {
                ++duplicate_from_injector;
                CHECK(publisher->Publish(frame, len));
            }
            uint64_t ring_seq = 0;
            auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "dup phase read -> %s",
                   ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "dup phase verdict %s",
                   VerdictName(verdict));
            if (duplicate) {
                status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
                CHECKF(status == keel::dp::ReadStatus::kOk, "dup copy read -> %s",
                       ReadStatusName(status));
                if (status != keel::dp::ReadStatus::kOk) {
                    continue;
                }
                payload = nullptr;
                payload_len = 0;
                verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                CHECKF(verdict == keel::e2e::Verdict::kDuplicate, "重复帧 verdict %s",
                       VerdictName(verdict));
                CHECK(payload == nullptr);
                ++duplicate_detected;
            }
        }
        CHECK_EQ(tally.checker.expected_seq(), expected_before + 200);
        CHECK_EQ(duplicate_detected, duplicate_from_injector);
        CHECKF(duplicate_from_injector >= 10 && duplicate_from_injector <= 35,
               "duplicate10 命中数应约 20（10..35），实际 %llu", U(duplicate_from_injector));
        CHECK_EQ(tally.bad_crc, 0);
        CHECK_EQ(tally.lost, 0);
        CHECK_EQ(replay_rejected, 2);

        // 恢复：100 帧干净帧，序号连续。
        const uint32_t resume_seq = tally.checker.expected_seq();
        uint64_t recovered_frames = 0;
        for (uint32_t i = 0; i < 100; ++i) {
            const uint32_t current = resume_seq + i;
            const size_t sealed = SealFrame(frame, sizeof frame, current, kDataId, current);
            CHECK(publisher->Publish(frame, sealed));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "final read -> %s", ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "final verdict %s", VerdictName(verdict));
            ++recovered_frames;
        }
        CHECK_EQ(recovered_frames, 100);
        recovered = true;
    }

    ReportCase({"F03", "重放旧帧 / 重复投递", MsBetween(first_replay_ns, first_detect_ns),
                "E2E kReordered（旧帧）/ kDuplicate（最新帧重放）/ kDuplicate（10% 重复）",
                "无（重放与重复都被序号状态机挡下，载荷不交出；但环层无感知）",
                recovered ? "重放被拒后下一个正确序号 kOk；100 帧恢复干净" : "FAILED"});
}

// ------------------------------------------------------------------ F04 伪装源

void RunF04Spoof() {
    g_case = "F04";
    std::printf("\n[F04] 伪装源：改写 / 伪造 DataID\n");
    const std::string channel = ChanName("spoof");
    ShmCleaner cleaner({SegNameForChannel(channel)});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 8, Delivery::kQueue);

    bool recovered = false;
    uint64_t spoof_events = 0;
    uint64_t forged_accepted = 0;
    uint64_t first_spoof_ns = 0;
    uint64_t first_detect_ns = 0;
    E2eTally tally(kDataId);

    {
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F04", "伪装源", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }

        Supervisor supervisor(OneStepChain("e2e.spoof", Level::kDegraded, 0, "security"),
                              FastSupervisorOptions());
        int security_actions = 0;
        supervisor.OnAction("security", [&security_actions](Level) {
            ++security_actions;
            return true;
        });

        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];
        first_spoof_ns = NowNs();

        auto read_and_verify = [&](keel::e2e::Verdict* out_verdict) {
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "read -> %s", ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                *out_verdict = keel::e2e::Verdict::kTruncated;
                return;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            *out_verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            if (*out_verdict == keel::e2e::Verdict::kBadDataId && first_detect_ns == 0) {
                first_detect_ns = NowNs();
            }
            if (*out_verdict == keel::e2e::Verdict::kBadDataId) {
                ++spoof_events;
                CHECK(payload == nullptr);
                CHECK_EQ(payload_len, 0);
                supervisor.Report("e2e.spoof", false);
                supervisor.Tick();
            }
        };

        // 基线：本通道的一帧被接受。
        {
            const size_t sealed = SealFrame(frame, sizeof frame, 0, kDataId, 0);
            CHECK(publisher->Publish(frame, sealed));
            keel::e2e::Verdict verdict = keel::e2e::Verdict::kTruncated;
            read_and_verify(&verdict);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "baseline verdict %s", VerdictName(verdict));
        }

        // 4a：另一条通道的合法帧（DataID 不符，CRC 自洽）。
        {
            const size_t sealed = SealFrame(frame, sizeof frame, 1, 0x9999, 1);
            CHECK(publisher->Publish(frame, sealed));
            keel::e2e::Verdict verdict = keel::e2e::Verdict::kTruncated;
            read_and_verify(&verdict);
            CHECKF(verdict == keel::e2e::Verdict::kBadDataId, "另一通道 verdict %s",
                   VerdictName(verdict));
        }

        // 4b：只改 DataID 字段、不修 CRC —— DataID 判定必须先于 CRC，否则伪装
        // 会退化成普通的 kBadCrc，安全事件就丢了。
        {
            const size_t sealed = SealFrame(frame, sizeof frame, 1, kDataId, 1);
            frame[8] = 0x99;
            frame[9] = 0x99;
            CHECK(publisher->Publish(frame, sealed));
            keel::e2e::Verdict verdict = keel::e2e::Verdict::kTruncated;
            read_and_verify(&verdict);
            CHECKF(verdict == keel::e2e::Verdict::kBadDataId, "改 ID verdict %s",
                   VerdictName(verdict));
        }
        CHECK_EQ(spoof_events, 2);
        CHECK(supervisor.level() == Level::kDegraded);
        // 动作跑在 Supervisor 自己的线程里，Tick 只轮询结果。
        for (int i = 0; i < 100 && security_actions == 0; ++i) {
            supervisor.Tick();
            SleepMs(1);
        }
        CHECK_EQ(security_actions, 1);

        // 4c：知道 DataID、且能重算 CRC 的攻击者。E2E 是完整性校验不是认证，
        // 这一帧会被接受——这是 docs/52 §5 记录的已知残余风险，不是测试写错了。
        {
            const size_t sealed = SealFrame(frame, sizeof frame, 2, kDataId, 1);
            CHECK(publisher->Publish(frame, sealed));
            keel::e2e::Verdict verdict = keel::e2e::Verdict::kTruncated;
            read_and_verify(&verdict);
            if (verdict == keel::e2e::Verdict::kOk) {
                ++forged_accepted;
            }
            CHECKF(verdict == keel::e2e::Verdict::kOk,
                   "已知 DataID 的伪造帧当前应被接受（记录现状），实际 %s", VerdictName(verdict));
        }

        // 恢复：安全事件解除，级别回到 normal。
        supervisor.Clear("e2e.spoof");
        for (int i = 0; i < 400 && supervisor.level() != Level::kNormal; ++i) {
            supervisor.Tick();
            SleepMs(1);
        }
        CHECK(supervisor.level() == Level::kNormal);
        CHECK_EQ(supervisor.stats().recoveries, 1);

        // 100 帧干净帧，序号接在被接受的伪造帧之后。
        const uint32_t resume = tally.checker.expected_seq();
        uint64_t recovered_frames = 0;
        for (uint32_t i = 0; i < 100; ++i) {
            const uint32_t current = resume + i;
            const size_t sealed = SealFrame(frame, sizeof frame, 3 + i, kDataId, current);
            CHECK(publisher->Publish(frame, sealed));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "final read -> %s", ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "final verdict %s", VerdictName(verdict));
            ++recovered_frames;
        }
        CHECK_EQ(recovered_frames, 100);
        CHECK_EQ(tally.bad_crc, 0);
        recovered = true;
        std::printf(
            "  发现: kBadDataId=%llu（改写/异通道全部拒绝）；伪造（知 DataID+重算 CRC）"
            "被接受=%llu；安全事件动作=%d，级别一度=%s\n",
            U(tally.bad_id), U(forged_accepted), security_actions,
            keel::LevelName(Level::kDegraded));
        std::printf("  延迟: 首个伪装帧 -> 第一个 kBadDataId %.3f ms（同一次读取内）\n",
                    MsBetween(first_spoof_ns, first_detect_ns));
    }

    ReportCase({"F04", "伪装源（改 DataID）", MsBetween(first_spoof_ns, first_detect_ns),
                "E2E kBadDataId=2；Supervisor 降级 + security 动作",
                "部分：改写/异通道 100% 检出；知道 DataID 且重算 CRC 的伪造被接受（E2E 无认证）",
                recovered ? "清除事件后级别回 normal，100 帧恢复干净" : "FAILED"});
}

// ------------------------------------------------------------------ F05 组件挂起

struct HangShared {
    std::atomic<bool> hang{false};
    std::atomic<uint64_t> hang_done_ns{0};
    std::atomic<uint64_t> sensor_steps{0};
    std::atomic<uint64_t> sensor_full{0};
    std::atomic<uint64_t> planner_steps{0};
};

class SensorComponent : public keel::Component {
public:
    SensorComponent(Publisher* publisher, Watchdog* watchdog, size_t slot, HangShared* shared)
        : publisher_(publisher), watchdog_(watchdog), slot_(slot), shared_(shared) {}

    bool Step() override {
        uint8_t frame[kFrameBytes];
        const uint32_t seq = static_cast<uint32_t>(seq_);
        const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
        if (publisher_->Publish(frame, sealed)) {
            ++seq_;
            shared_->sensor_steps.fetch_add(1, std::memory_order_relaxed);
        } else {
            shared_->sensor_full.fetch_add(1, std::memory_order_relaxed);
        }
        watchdog_->Beat(slot_);
        return true;
    }

private:
    Publisher* publisher_;
    Watchdog* watchdog_;
    size_t slot_;
    HangShared* shared_;
    uint32_t seq_ = 0;
};

class PlannerComponent : public keel::Component {
public:
    PlannerComponent(Watchdog* watchdog, size_t slot, int hang_ms, HangShared* shared)
        : watchdog_(watchdog), slot_(slot), hang_ms_(hang_ms), shared_(shared) {}

    bool Step() override {
        // 先心跳再干活：挂起发生在这次 Step 内部，监控方看到的是"心跳停了"。
        watchdog_->Beat(slot_);
        shared_->planner_steps.fetch_add(1, std::memory_order_relaxed);
        if (shared_->hang.exchange(false, std::memory_order_acq_rel)) {
            const uint64_t started = NowNs();
            std::this_thread::sleep_for(std::chrono::milliseconds(hang_ms_));
            shared_->hang_done_ns.store(NowNs() - started, std::memory_order_relaxed);
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
        return true;
    }

private:
    Watchdog* watchdog_;
    size_t slot_;
    int hang_ms_;
    HangShared* shared_;
};

struct HangConsumer {
    E2eTally tally{kDataId};
    uint64_t torn = 0;
    uint64_t empty = 0;
    uint64_t unexpected = 0;
};

void ConsumeHang(Subscriber* subscriber, std::atomic<bool>* stop, HangConsumer* out) {
    uint8_t buffer[kFrameBytes];
    while (!stop->load(std::memory_order_acquire)) {
        uint64_t ring_seq = 0;
        const auto status = subscriber->Read(buffer, sizeof buffer, &ring_seq);
        if (status == keel::dp::ReadStatus::kOk) {
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = out->tally.Verify(buffer, kFrameBytes, &payload, &payload_len);
            if (verdict != keel::e2e::Verdict::kOk && verdict != keel::e2e::Verdict::kLost) {
                ++out->unexpected;
            }
        } else if (status == keel::dp::ReadStatus::kTorn) {
            ++out->torn;
        } else {
            ++out->empty;
            SleepMs(1);
        }
    }
}

void RunF05Hang(bool quick) {
    g_case = "F05";
    const int hang_ms = quick ? 800 : 3000;
    std::printf("\n[F05] 组件挂起 %d ms：Scheduler（每组件一线程）+ Watchdog + Supervisor\n",
                hang_ms);
    const std::string channel = ChanName("hang");
    ShmCleaner cleaner({SegNameForChannel(channel)});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 1024, Delivery::kQueue);

    bool recovered = false;
    // 下面 5 个是**跨线程**的。原来是普通变量，两侧只靠 sleep_for 错开 —— TSan 报
    //   data race: Write of size 8 ... by thread T2 (#0 RunF05Hang 回调)
    //              Previous read ... by main thread (RunF05Hang 轮询)
    // 与本仓库 docs/30 §6.2 判定为**真问题**的那条是同一类（"只用 sleep 同步"）。
    //
    // 这里必须分清两种收尾，别混：
    //   - **级别回调**在 monitor 线程的 Tick 里跑，主线程在 join 之前就要读它的结果
    //     （等 safe_stop_ns），这是真并发观察 —— 只能用原子量。
    //   - **动作**在 Supervisor 自己的线程里跑，它的收尾不该由主线程发明一套 sleep
    //     轮询：下面用 supervisor.WaitForActions()，返回时动作线程已经返回
    //     （happens-before），所以之后读 actions 这类计数是安全的。
    std::atomic<uint64_t> degrade_ns{0};
    std::atomic<uint64_t> safe_stop_ns{0};
    std::atomic<uint64_t> normal_ns{0};
    uint64_t hang_started_ns = 0;
    uint64_t sensor_steps_before_hang = 0;
    uint64_t sensor_steps_after_hang = 0;
    uint64_t sensor_steps_during_hang = 0;
    uint64_t sensor_window_ns = 0;
    std::atomic<bool> saw_fatal{false};
    uint64_t watchdog_missed = 0;
    uint64_t planner_overruns = 0;
    std::atomic<uint64_t> actions{0};
    HangConsumer consumer_stats;

    {
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F05", "组件挂起", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }

        HangShared shared;
        Watchdog watchdog({"sensor", "planner"}, 100ull * 1000 * 1000, 3);
        Supervisor supervisor(
            {keel::DegradationRule{"component.hang", Level::kNormal, Level::kDegraded, 0,
                                   "degrade"},
             keel::DegradationRule{"component.hang", Level::kDegraded, Level::kSafeStop,
                                   100ull * 1000 * 1000, "safe_stop"}},
            FastSupervisorOptions());
        supervisor.OnAction("degrade", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        supervisor.OnAction("safe_stop", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        supervisor.SetLevelCallback([&](Level from, Level to) {
            const uint64_t now = NowNs();
            // 只记**第一次降级**（from < to）。恢复路径同样会进入 kDegraded
            // （SafeStop -> Degraded），若不设护栏，恢复时刻会覆盖降级时刻，
            // L1 检测时延就会被量成"挂起时长 + 静默期"而不是"watchdog 超时"。
            if (to == Level::kDegraded && from < to &&
                degrade_ns.load(std::memory_order_relaxed) == 0) {
                degrade_ns.store(now, std::memory_order_release);
            } else if (to == Level::kSafeStop) {
                safe_stop_ns.store(now, std::memory_order_release);
            } else if (to == Level::kNormal) {
                normal_ns.store(now, std::memory_order_release);
            }
        });

        std::atomic<bool> monitor_stop{false};
        std::thread monitor([&]() {
            keel::HealthState last = keel::HealthState::kOk;
            while (!monitor_stop.load(std::memory_order_acquire)) {
                watchdog.Check();
                const keel::HealthState state = watchdog.state(1);
                if (state == keel::HealthState::kFatal) {
                    saw_fatal.store(true, std::memory_order_relaxed);
                }
                if (state != last) {
                    if (state == keel::HealthState::kOk) {
                        supervisor.Clear("component.hang");
                    } else {
                        supervisor.Report("component.hang", false);
                    }
                    last = state;
                }
                supervisor.Tick();
                if (supervisor.level() >= Level::kSafeStop &&
                    watchdog.state(1) == keel::HealthState::kOk) {
                    supervisor.ConfirmRecovery();
                }
                SleepMs(5);
            }
        });
        std::atomic<bool> consumer_stop{false};
        std::thread consumer([&]() { ConsumeHang(&*subscriber, &consumer_stop, &consumer_stats); });

        std::vector<keel::ScheduleConfig> configs(2);
        configs[0].name = "sensor";
        configs[0].rate_hz = 100.0;
        configs[0].budget_ns = 20ull * 1000 * 1000;
        configs[1].name = "planner";
        configs[1].rate_hz = 100.0;
        configs[1].budget_ns = 20ull * 1000 * 1000;

        std::vector<std::unique_ptr<keel::Component>> components;
        components.push_back(std::make_unique<SensorComponent>(&*publisher, &watchdog, 0, &shared));
        components.push_back(std::make_unique<PlannerComponent>(&watchdog, 1, hang_ms, &shared));

        keel::Scheduler scheduler(configs);
        CHECK(scheduler.SetComponent(0, std::move(components[0])));
        CHECK(scheduler.SetComponent(1, std::move(components[1])));
        CHECK(scheduler.Start());

        SleepMs(300);
        CHECK(watchdog.all_ok());
        CHECK(supervisor.level() == Level::kNormal);
        sensor_steps_before_hang = shared.sensor_steps.load(std::memory_order_relaxed);

        hang_started_ns = NowNs();
        shared.hang.store(true, std::memory_order_release);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
        while (safe_stop_ns.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < deadline) {
            SleepMs(2);
        }
        sensor_steps_after_hang = shared.sensor_steps.load(std::memory_order_relaxed);
        sensor_steps_during_hang = sensor_steps_after_hang - sensor_steps_before_hang;
        sensor_window_ns = NowNs() - hang_started_ns;

        const auto recovery_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(hang_ms + 4000);
        while (supervisor.level() != Level::kNormal &&
               std::chrono::steady_clock::now() < recovery_deadline) {
            SleepMs(2);
        }

        monitor_stop.store(true, std::memory_order_release);
        monitor.join();
        // 等降级动作收尾。monitor 已经 join，此后不会再有新动作被派发，所以这里返回
        // 时两级动作的线程都已经返回，下面读 actions 才有 happens-before。
        // （以前这里是"睡 2 ms 最多 200 次，等 actions 涨到 2"——那是概率，不是同步，
        //   而且它挡不住"计数已经涨了、动作线程还没返回"的窗口。）
        CHECKF(supervisor.WaitForActions(5ull * 1000 * 1000 * 1000),
               "降级动作线程未在 5 s 内收尾");
        consumer_stop.store(true, std::memory_order_release);
        consumer.join();
        scheduler.Stop();

        const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
        for (const keel::Scheduler::Stats& item : stats) {
            if (item.name == "planner") {
                planner_overruns = item.overruns;
            }
        }
        watchdog.Check();
        watchdog_missed = watchdog.record(1).missed_windows;

        const double level1_ms =
            MsBetween(hang_started_ns, degrade_ns.load(std::memory_order_acquire));
        const double level2_ms =
            MsBetween(hang_started_ns, safe_stop_ns.load(std::memory_order_acquire));
        const double recovery_ms = MsBetween(safe_stop_ns.load(std::memory_order_acquire),
                                             normal_ns.load(std::memory_order_acquire));
        std::printf("  注入: planner Step 内 sleep %d ms（Scheduler 独立线程）\n", hang_ms);
        std::printf(
            "  发现: 看门狗 kDegraded %.3f ms / kFatal=%d；Supervisor L1 %.3f ms、"
            "L2(safe_stop) %.3f ms；missed_windows=%llu；planner overruns=%llu\n",
            MsBetween(hang_started_ns, degrade_ns.load(std::memory_order_acquire)),
            saw_fatal.load(std::memory_order_acquire) ? 1 : 0, level1_ms, level2_ms,
            U(watchdog_missed), U(planner_overruns));
        std::printf(
            "  全链: 挂起期间 sensor 仍跑了 %llu 步（100.0 Hz 下观测窗 %.0f ms 期望 ≈ %llu）\n",
            U(sensor_steps_during_hang), static_cast<double>(sensor_window_ns) / 1e6,
            U(sensor_window_ns * 100 / 1000000000ull));
        std::printf("  数据: kOk=%llu kLost=%llu gap=%llu torn=%llu bad=%llu full=%llu\n",
                    U(consumer_stats.tally.ok), U(consumer_stats.tally.lost),
                    U(consumer_stats.tally.gap), U(consumer_stats.torn),
                    U(consumer_stats.unexpected), U(shared.sensor_full.load()));
        std::printf("  恢复: 级别回 normal 用时 %.3f ms（含人工确认），动作执行 %llu 次\n",
                    recovery_ms, U(actions.load(std::memory_order_acquire)));

        CHECK(degrade_ns.load(std::memory_order_acquire) != 0);
        CHECK(safe_stop_ns.load(std::memory_order_acquire) != 0);
        CHECKF(level1_ms >= 0.0 && level1_ms < 500.0, "L1 检测 %.3f ms 应 < 500 ms", level1_ms);
        CHECKF(level2_ms >= 0.0 && level2_ms < 1800.0, "L2 检测 %.3f ms 应 < 1800 ms", level2_ms);
        CHECKF(saw_fatal.load(std::memory_order_acquire), "3 s 无心跳应把看门狗推到 kFatal");
        CHECKF(watchdog_missed >= 3, "missed_windows=%llu 应 >= 3", U(watchdog_missed));
        CHECKF(planner_overruns >= 1, "planner overruns=%llu 应 >= 1", U(planner_overruns));
        // "不拖垮全链"：独立线程调度下，挂起的 planner 不阻止 sensor 继续跑。
        //
        // 观测窗在"L2 检出"那一拍就关闭了（约 200 ms，远早于 hang_ms），所以期望
        // 步数必须按**实测窗口**算；按 hang_ms 算会把窗口自身当成丢步。
        const uint64_t expected_sensor = sensor_window_ns * 100 / 1000000000ull;
        CHECKF(sensor_steps_during_hang >= expected_sensor / 3,
               "挂起期间 sensor 只跑了 %llu 步（观测窗 %.0f ms，期望 ≈ %llu）",
               U(sensor_steps_during_hang), static_cast<double>(sensor_window_ns) / 1e6,
               U(expected_sensor));
        CHECK_EQ(shared.sensor_full.load(), 0);
        CHECK_EQ(consumer_stats.torn, 0);
        CHECK_EQ(consumer_stats.unexpected, 0);
        CHECK_EQ(consumer_stats.tally.bad_crc, 0);
        CHECK_EQ(consumer_stats.tally.gap, 0);
        CHECKF(consumer_stats.tally.accepted > 50, "消费帧数 %llu 太少",
               U(consumer_stats.tally.accepted));
        CHECK(supervisor.level() == Level::kNormal);
        CHECKF(actions >= 2, "两级动作应各执行一次，实际 %llu", U(actions));
        CHECK(watchdog.state(1) == keel::HealthState::kOk);
        recovered = true;
    }

    ReportCase({"F05", "组件挂起（3 s）", MsBetween(hang_started_ns, degrade_ns),
                "Watchdog kDegraded→kFatal（missed_windows≥3）；Supervisor L1→L2(safe_stop)；"
                "planner overruns+1；sensor 照常跑",
                "无（数据通道 0 torn / 0 CRC 错；但单线程 GraphRunner 变体全链停摆，见 F05b）",
                recovered ? "心跳恢复后经确认逐级回 normal" : "FAILED"});
}

class GraphSensor : public keel::Component {
public:
    explicit GraphSensor(std::atomic<uint64_t>* steps) : steps_(steps) {}
    bool Step() override {
        steps_->fetch_add(1, std::memory_order_relaxed);
        return true;
    }

private:
    std::atomic<uint64_t>* steps_;
};

class GraphPlanner : public keel::Component {
public:
    GraphPlanner(std::atomic<uint64_t>* steps, std::atomic<bool>* hang, int hang_ms)
        : steps_(steps), hang_(hang), hang_ms_(hang_ms) {}
    bool Step() override {
        steps_->fetch_add(1, std::memory_order_relaxed);
        if (hang_->exchange(false, std::memory_order_acq_rel)) {
            SleepMs(hang_ms_);
        }
        return true;
    }

private:
    std::atomic<uint64_t>* steps_;
    std::atomic<bool>* hang_;
    int hang_ms_;
};

/// F05 的对照：同样的挂起放进单线程 GraphRunner。
///
/// 单线程执行器被卡在 Step 里时没有任何线程能继续写计数，所以"挂起可见性"不能
/// 靠计数器增长，只能靠**心跳时间戳的年龄**：health() 的 last_tick_ns /
/// last_progress_ns 在挂起期间冻结，外部线程按 2×period 判定；返回后
/// max_step_ns / max_tick_ns 记下这次阻塞，overruns / stalled_ticks 追认。
void RunF05GraphRunner(bool quick) {
    g_case = "F05b";
    const int hang_ms = quick ? 400 : 500;
    std::printf("\n[F05b] 同一挂起放进单线程 GraphRunner：全链停摆、外部心跳检出与返回后追认\n");

    std::atomic<uint64_t> sensor_steps{0};
    std::atomic<uint64_t> planner_steps{0};
    std::atomic<bool> hang{false};
    GraphSensor sensor(&sensor_steps);
    GraphPlanner planner(&planner_steps, &hang, hang_ms);

    std::vector<keel::NodeSpec> nodes(2);
    nodes[0].name = "sensor";
    nodes[0].period_ns = 10ull * 1000 * 1000;
    nodes[1].name = "planner";
    nodes[1].period_ns = 10ull * 1000 * 1000;
    nodes[1].after.push_back("sensor");

    std::string error;
    const auto schedule = keel::BuildSchedule(nodes, &error);
    CHECKF(schedule.has_value(), "BuildSchedule: %s", error.c_str());
    if (!schedule.has_value()) {
        ReportCase({"F05b", "GraphRunner 挂起", -1.0, "无（调度未建立）", "未知", "未验证"});
        return;
    }
    std::vector<keel::Component*> components{&sensor, &planner};
    auto runner = keel::GraphRunner::Create(*schedule, components, &error);
    CHECKF(runner.has_value(), "GraphRunner::Create: %s", error.c_str());
    if (!runner.has_value()) {
        ReportCase({"F05b", "GraphRunner 挂起", -1.0, "无（执行器未建立）", "未知", "未验证"});
        return;
    }

    CHECK(runner->RunTicks(20));
    CHECK_EQ(runner->deadline_misses(), 0);
    const keel::GraphRunnerStats before = runner->health();
    CHECK_EQ(before.ticks, 20);
    CHECK(before.last_tick_ns != 0);
    CHECK(!before.running);
    const uint64_t sensor_before = sensor_steps.load();
    const uint64_t planner_before = planner_steps.load();

    // 外部看门狗：只读 health()，不碰 runner 的任何状态。
    std::atomic<bool> stop_watch{false};
    std::atomic<bool> detected{false};
    std::atomic<uint64_t> detect_ns{0};
    std::atomic<uint64_t> detect_phase{0};
    std::atomic<uint64_t> detect_node{0};
    std::atomic<int> detect_stage{static_cast<int>(keel::GraphRunnerStage::kIdle)};
    std::thread watcher([&] {
        uint64_t mark = 0;
        bool have_mark = false;
        while (!stop_watch.load(std::memory_order_acquire)) {
            const keel::GraphRunnerStats snapshot = runner->health();
            if (snapshot.running && snapshot.last_tick_ns != 0) {
                if (!have_mark || snapshot.last_tick_ns != mark) {
                    mark = snapshot.last_tick_ns;
                    have_mark = true;
                } else if (NowNs() - mark > 2 * schedule->base_period_ns) {
                    detect_ns.store(NowNs(), std::memory_order_relaxed);
                    detect_phase.store(snapshot.phase, std::memory_order_relaxed);
                    detect_node.store(snapshot.node, std::memory_order_relaxed);
                    detect_stage.store(static_cast<int>(snapshot.stage), std::memory_order_relaxed);
                    detected.store(true, std::memory_order_release);
                    break;
                }
            }
            SleepMs(1);
        }
    });

    hang.store(true, std::memory_order_release);
    const uint64_t started = NowNs();
    CHECK(runner->RunTicks(1));  // 这一拍会在 planner 里停住 hang_ms
    const double blocked_ms = MsBetween(started, NowNs());
    stop_watch.store(true, std::memory_order_release);
    watcher.join();
    const keel::GraphRunnerStats after = runner->health();
    const uint64_t sensor_after = sensor_steps.load();
    const uint64_t planner_after = planner_steps.load();
    const double detect_ms = MsBetween(started, detect_ns.load());

    std::printf(
        "  单拍阻塞: %.3f ms；外部在 %.3f ms 检出（阈值 2×period=%.0f ms），"
        "位置 stage=%s phase=%llu node=%llu\n",
        blocked_ms, detect_ms, static_cast<double>(2 * schedule->base_period_ns) / 1e6,
        keel::GraphRunnerStageName(keel::GraphRunnerStage::kStep), U(detect_phase.load()),
        U(detect_node.load()));
    std::printf(
        "  返回后追认: overruns+%llu max_step=%.3f ms max_tick=%.3f ms "
        "stalled_ticks+%llu deadline_misses+%llu\n",
        U(after.overruns), static_cast<double>(after.max_step_ns) / 1e6,
        static_cast<double>(after.max_tick_ns) / 1e6, U(after.stalled_ticks),
        U(runner->deadline_misses()));
    std::printf("  相位推进: sensor +%llu, planner +%llu（整条链被这一个组件卡住）\n",
                U(sensor_after - sensor_before), U(planner_after - planner_before));

    CHECKF(blocked_ms >= static_cast<double>(hang_ms) * 0.9, "阻塞 %.3f ms 应 ≥ %d ms", blocked_ms,
           hang_ms);
    // 挂起**期间**就可见：外部在整拍返回之前按心跳年龄检出，并能定位到组件。
    CHECK(detected.load(std::memory_order_acquire));
    CHECKF(detect_ms > 0.0 && detect_ms < blocked_ms, "检出 %.3f ms 应落在 (0, %.3f) 内", detect_ms,
           blocked_ms);
    CHECK_EQ(static_cast<int>(keel::GraphRunnerStage::kStep), detect_stage.load());
    CHECK_EQ(detect_phase.load(), 1);  // planner 在相位 1（sensor 之后）
    CHECK_EQ(detect_node.load(), 1);   // 节点下标 1 = planner
    // 500 ms 的停顿只值 1 次 deadline miss；挂起期间没有任何计数可观测。
    CHECK_EQ(runner->deadline_misses(), 1);
    CHECK(after.overruns >= 1);
    CHECKF(after.max_step_ns >= static_cast<uint64_t>(hang_ms) * 900000ull,
           "max_step_ns=%llu 应 ≥ %d ms", U(after.max_step_ns), hang_ms);
    CHECK(after.max_tick_ns >= static_cast<uint64_t>(hang_ms) * 900000ull);
    CHECK(after.stalled_ticks >= 1);
    CHECK(after.per_node[1].overruns >= 1);  // 归因到 planner，而不是整张图
    CHECK(after.last_tick_ns > before.last_tick_ns);
    CHECK_EQ(sensor_after - sensor_before, 1);
    CHECK_EQ(planner_after - planner_before, 1);

    CHECK(runner->RunTicks(20));
    CHECK_EQ(runner->deadline_misses(), 1);

    ReportCase({"F05b", "GraphRunner 单线程挂起", detect_ms,
                "health() 心跳（last_tick_ns/last_progress_ns）冻结 >2×period；外部定位 "
                "stage=step phase=1 node=1（planner）；返回后 max_step_ns/max_tick_ns 记下阻塞，"
                "overruns/stalled_ticks 追认",
                "无（挂起期间外部按心跳年龄可见；返回后 max_step_ns 给出挂起时长）",
                "挂起结束后继续跑；后续 20 拍 deadline_misses 不再增长"});
}

// ------------------------------------------------------------------ F06 SIGKILL

std::optional<Subscriber> OpenSubscriberRetry(const ChannelOptions& options, ChildProcess* child,
                                              int timeout_ms = kHandshakeTimeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        auto subscriber = Subscriber::Open(options);
        if (subscriber.has_value()) {
            return subscriber;
        }
        int code = 0;
        if (child != nullptr && child->Poll(&code)) {
            std::printf("  [%s] child exited (%d) before channel appeared\n", g_case, code);
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return std::nullopt;
        }
        SleepMs(1);
    }
}

void RunF06Sigkill() {
    g_case = "F06";
    std::printf("\n[F06] 写者进程 SIGKILL：真子进程 + 心跳 + 段接管\n");
    const std::string channel = ChanName("sigkill");
    const std::string ctl_name = CtlName("sigkill");
    ShmCleaner cleaner({SegNameForChannel(channel), ctl_name});
    const ChannelOptions options =
        MakeOptions(channel, kFrameBytes, 16, Delivery::kQueue, 2, 2ull * 1000 * 1000);

    bool recovered = false;
    uint64_t kill_ns = 0;
    // 跨线程：**级别回调**在 monitor 线程的 Tick 里跑，主线程在下面的轮询里等
    // degraded_ns 变非 0 —— 这是真并发观察，只能用原子量（原来是普通变量、只靠 sleep
    // 错开，TSan 报 data race，与 F05 同一类）。**动作**的收尾不在这里轮询：monitor
    // join 之后用 supervisor.WaitForActions() 等它真的返回（happens-before）。
    std::atomic<uint64_t> degraded_ns{0};
    uint64_t alive_gone_ns = 0;
    std::atomic<uint64_t> normal_ns{0};
    uint64_t received = 0;
    uint64_t frames_before_kill = 0;
    uint64_t empty_during_outage = 0;
    uint64_t reclaimed = 0;
    uint64_t torn = 0;
    E2eTally tally(kDataId);

    {
        keel::pal::ShmSegment ctl_segment;
        ChildCtl* ctl = nullptr;
        CHECK(CreateCtl(ctl_name, &ctl_segment, &ctl));
        if (ctl == nullptr) {
            ReportCase({"F06", "进程 SIGKILL", -1.0, "无（控制段未建立）", "未知", "未验证"});
            return;
        }

        ChildProcess child;
        CHECK(child.Spawn("sigkill_pub", channel, ctl_name, "-"));
        CHECK(WaitCtlReady(ctl, &child));
        auto subscriber = OpenSubscriberRetry(options, &child);
        CHECK(subscriber.has_value());
        if (!subscriber.has_value()) {
            ReportCase({"F06", "进程 SIGKILL", -1.0, "无（订阅端未打开）", "未知", "未验证"});
            return;
        }

        Watchdog watchdog({"publisher"}, 30ull * 1000 * 1000, 3);
        Supervisor supervisor(OneStepChain("publisher.stall", Level::kDegraded, 0, "degrade"),
                              FastSupervisorOptions());
        std::atomic<uint64_t> actions{0};
        supervisor.OnAction("degrade", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        supervisor.SetLevelCallback([&](Level from, Level to) {
            const uint64_t now = NowNs();
            // 只记第一次降级（from < to）：恢复路径不会经过 kDegraded（本用例只有
            // Normal -> Degraded 一条规则），但子进程在收尾时正常退出会被监控线程
            // 看成第二次"写者消失"，那一次不许覆盖首次检测时刻。
            if (to == Level::kDegraded && from < to &&
                degraded_ns.load(std::memory_order_relaxed) == 0) {
                degraded_ns.store(now, std::memory_order_release);
            } else if (to == Level::kNormal) {
                normal_ns.store(now, std::memory_order_release);
            }
        });

        std::atomic<bool> monitor_stop{false};
        std::atomic<bool> alive_seen{false};
        std::thread monitor([&]() {
            bool was_alive = true;
            while (!monitor_stop.load(std::memory_order_acquire)) {
                const uint64_t pid = ctl->pid.load(std::memory_order_acquire);
                const bool alive = pid != 0 && keel::pal::ProcessAlive(pid);
                if (alive) {
                    alive_seen.store(true);
                }
                if (alive != was_alive) {
                    if (alive) {
                        watchdog.Beat(0);
                        supervisor.Clear("publisher.stall");
                    } else {
                        supervisor.Report("publisher.stall", false);
                    }
                    was_alive = alive;
                }
                if (alive) {
                    watchdog.Beat(0);
                }
                watchdog.Check();
                supervisor.Tick();
                SleepMs(3);
            }
        });

        uint8_t read_buffer[kFrameBytes];
        auto drain = [&](int duration_ms, bool count_empty) {
            const auto deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(duration_ms);
            while (std::chrono::steady_clock::now() < deadline) {
                uint64_t ring_seq = 0;
                const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
                if (status == keel::dp::ReadStatus::kOk) {
                    const uint8_t* payload = nullptr;
                    size_t payload_len = 0;
                    const auto verdict =
                        tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                    CHECKF(
                        verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost,
                        "drain verdict %s", VerdictName(verdict));
                    ++received;
                } else if (status == keel::dp::ReadStatus::kTorn) {
                    ++torn;
                } else if (count_empty && status == keel::dp::ReadStatus::kEmpty) {
                    ++empty_during_outage;
                }
                SleepMs(1);
            }
        };

        drain(500, false);
        const uint64_t published_before_kill = ctl->published.load(std::memory_order_acquire);
        frames_before_kill = received;
        CHECKF(frames_before_kill > 20, "SIGKILL 前只收到 %llu 帧", U(frames_before_kill));

        kill_ns = NowNs();
        int child_code = 0;
        CHECK(child.KillAndReap(&child_code));
        CHECKF(child_code == 128 + SIGKILL, "child exit code %d", child_code);

        const auto degrade_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
        while (degraded_ns.load(std::memory_order_acquire) == 0 &&
               std::chrono::steady_clock::now() < degrade_deadline) {
            SleepMs(1);
        }
        const uint64_t after_kill = NowNs();
        CHECKF(!keel::pal::ProcessAlive(ctl->pid.load(std::memory_order_acquire)),
               "写者进程应已死亡");
        alive_gone_ns = after_kill;

        // 故障期间：没有新帧，读者只能拿到 kEmpty；不允许重复交付旧帧。
        drain(150, true);
        CHECKF(empty_during_outage > 0, "故障期间应有 kEmpty，实际 %llu", U(empty_during_outage));

        // 重启：新写者接管旧段（kReclaimDeadWriter），序号从段头 latest_seq 继续。
        //
        // 先记下"重启前的 E2E 间隙"：读者是在写者开始发布之后才 Attach 的，第一帧
        // （seq 0）在订阅之前就已经发布，于是 E2E 状态机的 expected_seq=0 看到的
        // 第一帧是 seq 1/2——这是**晚加入**的固有现象，不是崩溃边界丢帧。真正要
        // 判的是"跨过这次崩溃，间隙有没有继续增长"。
        const uint64_t gap_before_restart = tally.gap;
        ctl->ready.store(0, std::memory_order_release);
        ChildProcess restarted;
        CHECK(restarted.Spawn("sigkill_pub", channel, ctl_name, "-"));
        CHECK(WaitCtlReady(ctl, &restarted));
        reclaimed = ctl->reclaimed.load(std::memory_order_acquire);
        CHECK_EQ(reclaimed, 1);
        SleepMs(50);
        drain(700, false);

        // 恢复：级别在写者心跳恢复 + 静默期后回到 normal。
        const auto recovery_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(2000);
        while (supervisor.level() != Level::kNormal &&
               std::chrono::steady_clock::now() < recovery_deadline) {
            SleepMs(2);
        }

        // 收尾顺序要紧：先停监控线程，再停正常退出的子进程。反过来的话，监控线程
        // 会把"子进程按请求退出"也看成写者消失（这是它的正确行为），级别断言就成了
        // 对调度顺序的赌博。
        monitor_stop.store(true, std::memory_order_release);
        monitor.join();
        // 等降级动作收尾（以前是"睡 2 ms 最多 100 次，等 actions 变成非 0"）。
        // monitor 已 join ⇒ 不会再有新动作；Wait 返回 ⇒ 动作线程已经返回。
        CHECKF(supervisor.WaitForActions(5ull * 1000 * 1000 * 1000),
               "降级动作线程未在 5 s 内收尾");
        ctl->stop.store(1, std::memory_order_release);
        int exit_code = 0;
        CHECK(restarted.Wait(&exit_code, 5000));
        CHECK_EQ(exit_code, 0);

        std::printf("  注入: 子进程 pid=%ld 在发布 %llu 帧后 SIGKILL\n",
                    static_cast<long>(child.pid()), U(published_before_kill));
        std::printf(
            "  发现: ProcessAlive=false %.3f ms；心跳超期 -> 级别 %s：%.3f ms；"
            "故障期 kEmpty=%llu\n",
            MsBetween(kill_ns, alive_gone_ns), keel::LevelName(Level::kDegraded),
            MsBetween(kill_ns, degraded_ns.load(std::memory_order_acquire)),
            U(empty_during_outage));
        std::printf(
            "  数据: 前段 %llu 帧、全程 %llu 帧；kOk=%llu kLost=%llu gap=%llu"
            "（重启前 %llu）torn=%llu bad=%llu\n",
            U(frames_before_kill), U(received), U(tally.ok), U(tally.lost), U(tally.gap),
            U(gap_before_restart), U(torn), U(tally.bad_crc));
        std::printf("  恢复: 新写者接管段 reclaimed=%llu；级别回 normal 用时 %.3f ms\n",
                    U(reclaimed),
                    MsBetween(degraded_ns.load(std::memory_order_acquire),
                              normal_ns.load(std::memory_order_acquire)));

        CHECK(degraded_ns.load(std::memory_order_acquire) != 0);
        CHECKF(MsBetween(kill_ns, degraded_ns.load(std::memory_order_acquire)) < 500.0,
               "SIGKILL 检测 %.3f ms 应 < 500 ms",
               MsBetween(kill_ns, degraded_ns.load(std::memory_order_acquire)));
        CHECKF(frames_before_kill > 20, "前段帧数 %llu 太少", U(frames_before_kill));
        CHECKF(received > frames_before_kill, "重启后没有收到新帧（%llu -> %llu）",
               U(frames_before_kill), U(received));
        CHECK_EQ(torn, 0);
        CHECK_EQ(tally.bad_crc, 0);
        CHECK_EQ(tally.duplicate, 0);
        // 崩溃边界不允许**新增**丢帧：新写者用段头 latest_seq 续号，跨过这次 SIGKILL
        // 的 E2E 间隙必须保持不变（重启前已有的那 1~2 帧是读者晚加入造成的）。
        CHECKF(tally.gap == gap_before_restart,
               "崩溃边界新增了 %llu 个序号间隙（重启前 %llu、最终 %llu）",
               U(tally.gap - gap_before_restart), U(gap_before_restart), U(tally.gap));
        CHECK(supervisor.level() == Level::kNormal);
        CHECKF(actions.load(std::memory_order_acquire) >= 1, "降级动作应执行过，实际 %llu",
               U(actions.load(std::memory_order_acquire)));
        recovered = true;
    }

    ReportCase({"F06", "进程 SIGKILL",
                MsBetween(kill_ns, degraded_ns.load(std::memory_order_acquire)),
                "ProcessAlive=false；Watchdog 心跳超期 -> Supervisor degraded；故障期 kEmpty；"
                "重启 reclaimed=1",
                "无（跨过 SIGKILL 的 E2E 间隙不增长、torn=0、bad_crc=0：崩溃边界没有数据错乱；"
                "重启前已有的 1~2 帧间隙是读者晚加入，不是崩溃丢帧）",
                recovered ? "新写者接管同名段并续号，级别回 normal" : "FAILED"});
}

// ------------------------------------------------------------------ F06b 写者死在 loan 中途

/// F06 的补充：写者不是"在两次发布之间"被杀，而是**死在一次写入的中途**。
///
/// 这是崩溃边界上最难的一种：槽位标记已经置成"写入中"（奇数），载荷只写了一
/// 半，进程就没了。此时环里必须满足两条：
///   ① 半截数据绝不能被当成一帧交付（读者拿到的只能是 kEmpty）；
///   ② 接管者用**同一个 seq** 覆盖这个槽位后，读者拿到的是新帧，不是"半截旧帧"。
/// 违反任一条，就是一次静默损坏。
void RunF06bLoanDeath() {
    g_case = "F06b";
    std::printf("\n[F06b] 写者死在 loan 中途：半截载荷 + 奇数槽位标记\n");
    const std::string channel = ChanName("loan_death");
    const std::string ctl_name = CtlName("loan_death");
    ShmCleaner cleaner({SegNameForChannel(channel), ctl_name});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 16, Delivery::kQueue);

    bool recovered = false;
    uint64_t detect_ns = 0;
    uint64_t empty_reads = 0;
    uint64_t ghost_frames = 0;
    uint64_t reclaimed = 0;
    uint64_t torn = 0;
    E2eTally tally(kDataId);

    {
        keel::pal::ShmSegment ctl_segment;
        ChildCtl* ctl = nullptr;
        CHECK(CreateCtl(ctl_name, &ctl_segment, &ctl));
        if (ctl == nullptr) {
            ReportCase(
                {"F06b", "写者死在 loan 中途", -1.0, "无（控制段未建立）", "未知", "未验证"});
            return;
        }

        ChildProcess child;
        CHECK(child.Spawn("loan_die", channel, ctl_name, "-"));
        CHECK(WaitCtlReady(ctl, &child));

        // 子进程在 ready 之后才做 LoanSlot，所以这里挂读者不会和"写入中"竞争。
        auto subscriber = OpenSubscriberRetry(options, &child);
        CHECK(subscriber.has_value());
        if (!subscriber.has_value()) {
            ReportCase(
                {"F06b", "写者死在 loan 中途", -1.0, "无（订阅端未打开）", "未知", "未验证"});
            return;
        }

        int child_code = 0;
        CHECK(child.Wait(&child_code, 5000));
        CHECKF(child_code == 128 + SIGKILL, "child exit code %d（应为 SIGKILL=%d）", child_code,
               128 + SIGKILL);
        CHECK_EQ(ctl->loan_marks.load(std::memory_order_acquire), 1);  // 奇数标记留在段里

        // ① 半截帧不可见：latest_seq 没推进，读者只能看到 kEmpty。
        uint8_t read_buffer[kFrameBytes];
        const auto started = NowNs();
        for (int i = 0; i < 20; ++i) {
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            if (status == keel::dp::ReadStatus::kEmpty) {
                ++empty_reads;
            } else {
                ++ghost_frames;  // 任何非 kEmpty 都是"半截数据被交付"
            }
            SleepMs(1);
        }
        detect_ns = NowNs() - started;
        CHECK_EQ(empty_reads, 20);
        CHECK_EQ(ghost_frames, 0);

        // ② 接管：新写者以同一 seq 覆盖，读者拿到的是完整新帧。
        auto publisher = Publisher::Create(options);
        CHECK(publisher.has_value());
        if (!publisher.has_value()) {
            ReportCase({"F06b", "写者死在 loan 中途", -1.0, "无（接管失败）", "未知", "未验证"});
            return;
        }
        reclaimed = publisher->reclaimed() ? 1u : 0u;
        CHECK_EQ(reclaimed, 1);
        CHECK_EQ(publisher->published(), 0);  // 死写者没有推进序号

        uint64_t delivered = 0;
        uint32_t seq = 0;
        for (int i = 0; i < 50; ++i, ++seq) {
            uint8_t frame[kFrameBytes];
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            CHECK(publisher->Publish(frame, sealed));
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(status == keel::dp::ReadStatus::kOk, "接管后 read -> %s",
                   ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict = tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "接管后 verdict %s", VerdictName(verdict));
            const uint32_t frame_seq = keel::e2e::detail::LoadLe32(read_buffer + 4);
            CHECKF(PayloadMatches(payload, payload_len, frame_seq),
                   "第 %u 帧载荷与新写者不一致（半截旧数据被交付）", seq);
            ++delivered;
        }
        torn = publisher->ring()->torn_count();
        std::printf("  注入: 子进程 LoanSlot 后写 0xAA 半帧 -> SIGKILL（标记停在写入中）\n");
        std::printf(
            "  发现: latest_seq 未推进 -> 读者 kEmpty=%llu 次 / 幽灵帧=%llu 次；"
            "观测 %.3f ms\n",
            U(empty_reads), U(ghost_frames), static_cast<double>(detect_ns) / 1e6);
        std::printf(
            "  恢复: 新写者 reclaimed=%llu、首发 seq 覆盖奇数标记；%llu 帧全部 kOk，"
            "torn=%llu、bad_crc=%llu、gap=%llu\n",
            U(reclaimed), U(delivered), U(torn), U(tally.bad_crc), U(tally.gap));
        CHECK_EQ(delivered, 50);
        CHECK_EQ(torn, 0);
        CHECK_EQ(tally.bad_crc, 0);
        CHECK_EQ(tally.gap, 0);
        recovered = true;
    }

    ReportCase({"F06b", "写者死在 loan 中途（半帧）", static_cast<double>(detect_ns) / 1e6,
                "latest_seq 不推进 -> kEmpty；奇数标记被同 seq 覆盖；torn/evicted 不变",
                "无（半截载荷从未被交付；覆盖后逐字节校验通过）",
                recovered ? "接管者 reclaimed=1，50 帧全部 kOk" : "FAILED"});
}

// ------------------------------------------------------------------ F07 槽位池耗尽

const char* PublishStatusName(keel::dp::PublishStatus status) {
    switch (status) {
        case keel::dp::PublishStatus::kOk:
            return "kOk";
        case keel::dp::PublishStatus::kPayloadTooLarge:
            return "kPayloadTooLarge";
        case keel::dp::PublishStatus::kPayloadShort:
            return "kPayloadShort";
        case keel::dp::PublishStatus::kFull:
            return "kFull";
        case keel::dp::PublishStatus::kNotInitialized:
            return "kNotInitialized";
        case keel::dp::PublishStatus::kPoisoned:
            return "kPoisoned";
    }
    return "?";
}

void RunF07PoolExhaustion() {
    g_case = "F07";
    std::printf("\n[F07] 槽位池耗尽：缩小池（depth=4）+ 租约驱逐 + 读者槽位上限\n");

    bool recovered = false;
    double detect_ms = -1.0;
    uint64_t full_events = 0;
    uint64_t silent_overwrites = 0;
    uint64_t evicted = 0;
    uint64_t resurrected_torn = 0;
    uint64_t resurrected_bad = 0;
    uint64_t resurrected_accepted = 0;
    uint64_t publish_after_drain = 0;
    uint64_t second_reader_rejected = 0;

    // ---- 7a：depth=4 填满 -> 显式 kFull（背压），不是崩溃也不是静默覆盖
    {
        const std::string channel = ChanName("pool");
        ShmCleaner cleaner({SegNameForChannel(channel)});
        const ChannelOptions options = MakeOptions(channel, kFrameBytes, 4, Delivery::kQueue);
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F07", "槽位池耗尽", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }

        Watchdog watchdog({"publisher"}, 50ull * 1000 * 1000, 3);
        Supervisor supervisor(OneStepChain("publisher.stall", Level::kDegraded, 0, "degrade"),
                              FastSupervisorOptions());
        std::atomic<uint64_t> actions{0};
        supervisor.OnAction("degrade", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });

        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];
        // 池只有 4 个槽：写满 4 帧，第 5 帧必须被拒绝。
        for (uint32_t seq = 0; seq < 4; ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            CHECK_EQ(publisher->PublishEx(frame, sealed), keel::dp::PublishStatus::kOk);
        }
        const uint64_t latest_at_full = publisher->published();
        const uint64_t before_ns = NowNs();
        const size_t sealed = SealFrame(frame, sizeof frame, 4, kDataId, 4);
        const auto status = publisher->PublishEx(frame, sealed);
        const uint64_t after_ns = NowNs();
        CHECKF(status == keel::dp::PublishStatus::kFull, "第 5 帧 -> %s",
               PublishStatusName(status));
        if (status == keel::dp::PublishStatus::kFull) {
            ++full_events;
            detect_ms = MsBetween(before_ns, after_ns);
        }
        // 被拒绝时环**不许**前进：latest_seq 不变 = 没有静默覆盖。
        if (publisher->published() != latest_at_full) {
            ++silent_overwrites;
        }
        CHECK_EQ(publisher->published(), latest_at_full);
        CHECK_EQ(publisher->ring()->torn_count(), 0);

        // 背压不该被当成故障：看门狗与 Supervisor 全程不动。
        CHECK(watchdog.Beat(0));
        watchdog.Check();
        supervisor.Tick();
        CHECK(watchdog.all_ok());
        CHECK(supervisor.level() == Level::kNormal);
        CHECK_EQ(actions.load(), 0);

        // 排水后写者恢复：池"耗尽"是可恢复的背压，不是永久失效。
        E2eTally pool_tally(kDataId);
        for (uint32_t i = 0; i < 4; ++i) {
            uint64_t ring_seq = 0;
            const auto read_status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(read_status == keel::dp::ReadStatus::kOk, "排水 read -> %s",
                   ReadStatusName(read_status));
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict =
                pool_tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            CHECKF(verdict == keel::e2e::Verdict::kOk, "排水 verdict %s", VerdictName(verdict));
            const uint32_t frame_seq = keel::e2e::detail::LoadLe32(read_buffer + 4);
            CHECK(PayloadMatches(payload, payload_len, frame_seq));
        }
        for (uint32_t seq = 4; seq < 12; ++seq) {
            const size_t again = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            const auto pub_status = publisher->PublishEx(frame, again);
            CHECKF(pub_status == keel::dp::PublishStatus::kOk, "排水后 seq=%u -> %s", seq,
                   PublishStatusName(pub_status));
            if (pub_status == keel::dp::PublishStatus::kOk) {
                ++publish_after_drain;
            }
            uint64_t ring_seq = 0;
            const auto read_status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECKF(read_status == keel::dp::ReadStatus::kOk, "排水后 read -> %s",
                   ReadStatusName(read_status));
            if (read_status == keel::dp::ReadStatus::kOk) {
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict =
                    pool_tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                CHECKF(verdict == keel::e2e::Verdict::kOk, "排水后 verdict %s",
                       VerdictName(verdict));
            }
        }
        CHECK_EQ(publish_after_drain, 8);
        CHECK_EQ(publisher->ring()->torn_count(), 0);
        recovered = true;
    }

    // ---- 7b：读者卡住不心跳 -> 租约超期 -> evicted 计数 + 写者恢复可写
    {
        const std::string channel = ChanName("lease");
        ShmCleaner cleaner({SegNameForChannel(channel)});
        const ChannelOptions options =
            MakeOptions(channel, kFrameBytes, 8, Delivery::kQueue, 2, 100ull * 1000 * 1000);
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F07", "槽位池耗尽", -1.0, "无（租约通道未建立）", "未知", "未验证"});
            return;
        }

        E2eTally lease_tally(kDataId);
        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];
        for (uint32_t seq = 0; seq < 8; ++seq) {
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            CHECK_EQ(publisher->PublishEx(frame, sealed), keel::dp::PublishStatus::kOk);
        }
        // 读者只消费 2 帧，然后"卡死"（不再 Touch，模拟 SIGSTOP / 死循环）。
        for (uint32_t i = 0; i < 2; ++i) {
            uint64_t ring_seq = 0;
            const auto read_status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            CHECK(read_status == keel::dp::ReadStatus::kOk);
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            lease_tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
        }
        // 池深 8、读者只消费了 2 帧：环里已有 6 帧在飞，只剩 2 个槽（水位 = 游标 +
        // 池深 = 10，seq 8/9 能写、seq 10 开始被挡）。必须先把这 2 个槽写满，背压才
        // 真正成立——否则"被挡住"这条断言永远不成立，后面依赖它的驱逐/复活断言也
        // 一起失去意义。
        for (uint32_t seq = 8; seq < 10; ++seq) {
            const size_t filler = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            CHECK_EQ(publisher->PublishEx(frame, filler), keel::dp::PublishStatus::kOk);
        }
        // 租约还在：环真满了，写者被水位挡住，返回 kFull。
        const size_t sealed = SealFrame(frame, sizeof frame, 10, kDataId, 10);
        const auto blocked = publisher->PublishEx(frame, sealed);
        CHECKF(blocked == keel::dp::PublishStatus::kFull, "租约有效时 -> %s",
               PublishStatusName(blocked));
        if (blocked == keel::dp::PublishStatus::kFull) {
            ++full_events;
        }
        CHECK_EQ(publisher->ring()->evicted_count(), 0);

        // 跨过租约（100 ms）后，下一次扫描必须驱逐死读者，写者恢复可写。
        SleepMs(160);
        uint64_t unblocked = 0;
        for (int attempt = 0; attempt < 8; ++attempt) {
            const auto status = publisher->PublishEx(frame, sealed);
            if (status == keel::dp::PublishStatus::kOk) {
                ++unblocked;
                break;
            }
            CHECKF(status == keel::dp::PublishStatus::kFull, "驱逐后仍 -> %s",
                   PublishStatusName(status));
            SleepMs(5);
        }
        evicted = publisher->ring()->evicted_count();
        CHECK_EQ(unblocked, 1);
        CHECK_EQ(evicted, 1);

        // 被驱逐的读者如果"复活"继续读：错过的帧已经被覆盖，必须报 kTorn / 序号间隙，
        // 绝不允许把新帧当旧帧、把旧帧当新帧静默交付。
        for (int i = 0; i < 16; ++i) {
            uint64_t ring_seq = 0;
            const auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            if (status == keel::dp::ReadStatus::kTorn) {
                ++resurrected_torn;
                continue;
            }
            if (status == keel::dp::ReadStatus::kEmpty) {
                break;
            }
            CHECKF(status == keel::dp::ReadStatus::kOk, "复活 read -> %s", ReadStatusName(status));
            if (status != keel::dp::ReadStatus::kOk) {
                continue;
            }
            const uint8_t* payload = nullptr;
            size_t payload_len = 0;
            const auto verdict =
                lease_tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
            const uint32_t frame_seq = keel::e2e::detail::LoadLe32(read_buffer + 4);
            if (verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) {
                ++resurrected_accepted;
                if (!PayloadMatches(payload, payload_len, frame_seq)) {
                    ++resurrected_bad;
                }
            }
        }
        std::printf("  注入: depth=4 填满 / 租约 100 ms 读者停读 / max_subscribers=1\n");
        std::printf("  发现: kFull=%llu 次（同步状态码）；evicted=%llu；写者恢复=%llu\n",
                    U(full_events), U(evicted), U(unblocked));
        std::printf(
            "  数据: 池满时 latest_seq 不前进（静默覆盖=%llu）；复活读者 kTorn=%llu、"
            "可交付=%llu、载荷错=%llu\n",
            U(silent_overwrites), U(resurrected_torn), U(resurrected_accepted), U(resurrected_bad));
        CHECK_EQ(silent_overwrites, 0);
        CHECKF(resurrected_torn >= 1, "复活读者应至少看到 1 次 kTorn（被覆盖的旧槽），实际 %llu",
               U(resurrected_torn));
        CHECK_EQ(resurrected_bad, 0);
    }

    // ---- 7c：读者槽位上限（max_subscribers=1）-> 第二个订阅者被拒绝
    {
        const std::string channel = ChanName("readers");
        ShmCleaner cleaner({SegNameForChannel(channel)});
        const ChannelOptions options = MakeOptions(channel, kFrameBytes, 8, Delivery::kQueue, 1);
        auto publisher = Publisher::Create(options);
        auto first = Subscriber::Open(options);
        auto second = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(first.has_value());
        CHECK(!second.has_value());
        if (!second.has_value()) {
            ++second_reader_rejected;
        }
        CHECK_EQ(second_reader_rejected, 1);
        // 拒绝而不是崩溃；第一个订阅者仍然可用。
        uint8_t frame[kFrameBytes];
        uint8_t read_buffer[kFrameBytes];
        const size_t sealed = SealFrame(frame, sizeof frame, 0, kDataId, 0);
        CHECK(publisher->Publish(frame, sealed));
        uint64_t ring_seq = 0;
        CHECK(first->Read(read_buffer, sizeof read_buffer, &ring_seq) == keel::dp::ReadStatus::kOk);
    }

    std::printf("  结论: 背压=显式 kFull、驱逐=evicted+1、读者槽位=Open 失败；三者都不崩\n");
    ReportCase({"F07", "槽位池耗尽（缩小池）", detect_ms,
                "PublishEx=kFull（同步）/ evicted_count+1 / 第二个 Subscriber::Open=nullopt；"
                "latest_seq 不前进、torn=0",
                "无（池满时环不前进；复活读者读到被覆盖槽位时 kTorn，载荷逐字节校验通过）",
                recovered ? "排空后 8 帧、驱逐后写者恢复、第一订阅者继续可用" : "FAILED"});
}

// ------------------------------------------------------------------ F08 时钟跳变

/// 可注入的时钟源：单调轴每次采样走 1 ms，墙钟轴额外叠加 extra_wall_ns。
/// 两者共用同一个起点，于是 extra_wall_ns 就是"墙钟被拨动了多少"。
struct FakeClockSource {
    std::atomic<uint64_t> mono_ns{1'000'000'000ull};
    std::atomic<uint64_t> extra_wall_ns{0};

    keel::pal::ClockMonitor::Reading Read() {
        const uint64_t mono =
            mono_ns.fetch_add(1'000'000ull, std::memory_order_relaxed) + 1'000'000ull;
        return {mono, mono + extra_wall_ns.load(std::memory_order_relaxed)};
    }
};

void RunF08ClockJump() {
    g_case = "F08";
    std::printf("\n[F08] 墙钟前跳 250 ms：ClockMonitor 检测 + 汇聚层用坏时钟的后果\n");

    bool recovered = false;
    uint64_t jump_ns = 0;
    uint64_t detect_ns = 0;
    uint64_t degrade_ns = 0;
    uint64_t normal_ns = 0;
    uint64_t max_seen_jump_ns = 0;
    uint64_t anomalies = 0;
    uint64_t samples = 0;
    uint64_t offset_before = 0;
    uint64_t offset_after = 0;
    uint64_t merged_clean = 0;
    uint64_t merged_skewed = 0;
    uint64_t merged_resumed = 0;
    uint64_t unpaired_clean = 0;
    uint64_t unpaired_skewed = 0;

    // ---- 8a：时钟健康度监控本身
    {
        FakeClockSource source;
        keel::pal::ClockMonitor::Config config;
        config.max_jump_ns = 1ull * 1000 * 1000;  // 1 ms
        keel::pal::ClockMonitor monitor(config, [&source]() { return source.Read(); });

        Supervisor supervisor(OneStepChain("clock.jump", Level::kDegraded, 0, "clock_untrusted"),
                              FastSupervisorOptions());
        std::atomic<uint64_t> actions{0};
        supervisor.OnAction("clock_untrusted", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });

        // 应用层只做了"把健康度接到 Supervisor"这一层胶水；产品代码里没有这条线，
        // 见 docs/52-fault-matrix.md §5 的缺陷 D-F08-1。
        for (int i = 0; i < 200; ++i) {
            if (i == 60) {
                // 墙钟一次前跳 250 ms（单调轴不受影响）
                source.extra_wall_ns.store(250ull * 1000 * 1000, std::memory_order_relaxed);
                jump_ns = NowNs();
            }
            const bool anomaly = monitor.Sample();
            const auto& status = monitor.status();
            if (anomaly && status.jumped_forward) {
                if (detect_ns == 0 && jump_ns != 0 && i >= 60) {
                    detect_ns = NowNs();
                    supervisor.Report("clock.jump", false);
                }
                max_seen_jump_ns = status.max_seen_jump_ns;
                anomalies = status.anomalies;
                offset_after = static_cast<uint64_t>(status.last_offset_ns);
            }
            if (i == 59) {
                offset_before = static_cast<uint64_t>(status.last_offset_ns);
            }
            supervisor.Tick();
            if (degrade_ns == 0 && supervisor.level() == Level::kDegraded) {
                degrade_ns = NowNs();
            }
            SleepMs(1);
        }
        samples = monitor.status().samples;
        CHECK_EQ(samples, 200);
        CHECKF(anomalies >= 1, "anomalies=%llu 应 >= 1", U(anomalies));
        CHECKF(max_seen_jump_ns >= 250ull * 1000 * 1000, "max_seen_jump_ns=%llu 应 >= 250 ms",
               U(max_seen_jump_ns));
        CHECK(degrade_ns != 0);
        CHECK_EQ(actions.load(), 1);
        CHECK(offset_after > offset_before);
        CHECKF(offset_after - offset_before >= 240ull * 1000 * 1000,
               "offset 应跳了 250 ms，实际 %llu", U(offset_after - offset_before));

        // 恢复：墙钟不再跳，异常标志下一采样即清零（anomalies 是累计值）。
        //
        // 级别恢复要过 Supervisor 的 recovery_hold_ns（FastSupervisorOptions 是
        // 100 ms），所以窗口必须长于静默期：固定 40 拍（约 40 ms）等不到恢复，
        // 那时 normal_ns 一定是 0——这不是产品没恢复，是观测窗太短。
        for (int i = 0; i < 400; ++i) {
            monitor.Sample();
            supervisor.Clear("clock.jump");
            supervisor.Tick();
            if (normal_ns == 0 && supervisor.level() == Level::kNormal) {
                normal_ns = NowNs();
            }
            if (normal_ns != 0 && i >= 80) {
                break;  // 恢复后再多采几十拍，确认 anomalies 不再增长
            }
            SleepMs(1);
        }
        CHECK(!monitor.status().jumped_forward);
        CHECK_EQ(monitor.status().anomalies, anomalies);  // 不再新增
        CHECK(normal_ns != 0);
        recovered = true;
    }

    // ---- 8b：下游真的拿坏时钟去融合会怎样（Merger + 一路时间戳被拨 250 ms）
    {
        const std::string out_channel = ChanName("fused");
        const std::string ch_a = ChanName("clock_a");
        const std::string ch_b = ChanName("clock_b");
        ShmCleaner cleaner(
            {SegNameForChannel(out_channel), SegNameForChannel(ch_a), SegNameForChannel(ch_b)});

        constexpr size_t kInputBytes = 64;
        const ChannelOptions opts_a = MakeOptions(ch_a, kInputBytes, 8, Delivery::kLatest);
        const ChannelOptions opts_b = MakeOptions(ch_b, kInputBytes, 8, Delivery::kLatest);
        auto pub_a = Publisher::Create(opts_a);
        auto pub_b = Publisher::Create(opts_b);
        CHECK(pub_a.has_value());
        CHECK(pub_b.has_value());
        if (!pub_a.has_value() || !pub_b.has_value()) {
            ReportCase({"F08", "时钟跳变 250 ms", -1.0, "无（输入通道未建立）", "未知", "未验证"});
            return;
        }

        keel::MergerOptions merger_options;
        merger_options.output_channel = out_channel;
        merger_options.payload_bytes = kInputBytes;
        merger_options.depth = 16;
        merger_options.sync_window_ns = 20ull * 1000 * 1000;  // 20 ms
        auto merger = keel::Merger::Create(merger_options);
        CHECK(merger.has_value());
        if (!merger.has_value()) {
            ReportCase({"F08", "时钟跳变 250 ms", -1.0, "无（汇聚器未建立）", "未知", "未验证"});
            return;
        }
        CHECK(merger->AddInput(ch_a, opts_a));
        CHECK(merger->AddInput(ch_b, opts_b));

        uint8_t input[kInputBytes];
        std::memset(input, 0x5A, sizeof input);
        uint64_t stamp = 5'000'000'000ull;  // 任意起点的"传感器时间戳"
        auto store_stamp = [&input](uint64_t value) {
            for (int i = 0; i < 8; ++i) {
                input[static_cast<size_t>(i)] = static_cast<uint8_t>((value >> (8 * i)) & 0xFFu);
            }
        };

        // 阶段 1：两路时间戳对齐（相差 1 ms）-> 正常融合
        for (int i = 0; i < 60; ++i) {
            stamp += 2ull * 1000 * 1000;  // 2 ms / 轮
            store_stamp(stamp);
            CHECK(pub_a->Publish(input, sizeof input));
            store_stamp(stamp + 1ull * 1000 * 1000);
            CHECK(pub_b->Publish(input, sizeof input));
            merger->Poll();
            SleepMs(2);
        }
        merged_clean = merger->stats().merged;
        unpaired_clean = merger->stats().unpaired;
        CHECKF(merged_clean > 20, "对齐阶段 merged=%llu 应 > 20", U(merged_clean));

        // 阶段 2：B 路时间戳前跳 250 ms（= 那一路的时钟被拨了），远超 20 ms 融合窗
        const uint64_t merged_mark = merger->stats().merged;
        const uint64_t unpaired_mark = merger->stats().unpaired;
        for (int i = 0; i < 60; ++i) {
            stamp += 2ull * 1000 * 1000;
            store_stamp(stamp);
            CHECK(pub_a->Publish(input, sizeof input));
            store_stamp(stamp + 250ull * 1000 * 1000);
            CHECK(pub_b->Publish(input, sizeof input));
            merger->Poll();
            SleepMs(2);
        }
        merged_skewed = merger->stats().merged - merged_mark;
        unpaired_skewed = merger->stats().unpaired - unpaired_mark;
        CHECKF(merged_skewed == 0, "时钟错位时不应产出融合帧，实际 %llu", U(merged_skewed));
        CHECKF(unpaired_skewed > 20, "unpaired=%llu 应显著增长（每轮丢弃最旧帧）",
               U(unpaired_skewed));

        // 阶段 3：时钟恢复（两路重新对齐）-> 融合恢复
        const uint64_t merged_resume_mark = merger->stats().merged;
        for (int i = 0; i < 60; ++i) {
            stamp += 2ull * 1000 * 1000;
            store_stamp(stamp);
            CHECK(pub_a->Publish(input, sizeof input));
            store_stamp(stamp + 1ull * 1000 * 1000);
            CHECK(pub_b->Publish(input, sizeof input));
            merger->Poll();
            SleepMs(2);
        }
        merged_resumed = merger->stats().merged - merged_resume_mark;
        CHECKF(merged_resumed > 10, "时钟恢复后 merged=%llu 应恢复", U(merged_resumed));

        std::printf("  注入: 单调轴正常、墙钟轴一次 +250 ms（max_jump=1 ms）\n");
        std::printf(
            "  发现: ClockMonitor jumped_forward=1、max_seen_jump=%llu ms、anomalies=%llu"
            "（采样 %llu 次）\n",
            U(max_seen_jump_ns / 1000000), U(anomalies), U(samples));
        std::printf(
            "  延迟: 跳变 -> 检出 %.3f ms（同步检测，等于采样周期）；"
            "检出 -> Supervisor 降级 %.3f ms\n",
            MsBetween(jump_ns, detect_ns), MsBetween(detect_ns, degrade_ns));
        std::printf(
            "  融合: 对齐 merged=%llu/unpaired=%llu；错位 merged=%llu/unpaired=%llu；"
            "恢复 merged=%llu\n",
            U(merged_clean), U(unpaired_clean), U(merged_skewed), U(unpaired_skewed),
            U(merged_resumed));
        // 关键结论：融合层"拒绝融合"而不是"用坏时钟凑一对"——数据没错，但输出停摆。
        std::printf(
            "  WARN: 融合层只报 unpaired（无法与'传感器掉线'区分），没有时钟健康度输入；"
            "产品侧也没有任何代码消费 ClockMonitor（缺陷 D-F08-1）\n");
    }

    ReportCase(
        {"F08", "时钟跳变 250 ms", MsBetween(jump_ns, detect_ns),
         "ClockMonitor jumped_forward / anomalies+1 / max_seen_jump≈250 ms / "
         "last_offset 永久偏移；Merger merged 归零、unpaired 增长",
         "有（融合输出静默停摆：merged=0 但没有任何'时钟异常'信号，只有 unpaired）",
         recovered ? "墙钟不再跳后标志清零、级别回 normal；时间戳重新对齐后融合恢复" : "FAILED"});
}

// ------------------------------------------------------------------ F09 CPU 饱和

/// 真实 CPU 饱和下的组件：每步忙等 spin_ns（模拟真实工作量），然后发布一帧。
class SaturatingSensor : public keel::Component {
public:
    SaturatingSensor(Publisher* publisher, Watchdog* watchdog, size_t slot, uint64_t spin_ns,
                     std::atomic<uint64_t>* steps, std::atomic<uint64_t>* full)
        : publisher_(publisher),
          watchdog_(watchdog),
          slot_(slot),
          spin_ns_(spin_ns),
          steps_(steps),
          full_(full) {}

    bool Step() override {
        const uint64_t until = NowNs() + spin_ns_;
        while (NowNs() < until) {
            // 真实占用 CPU：模拟 100 µs 级的感知步
        }
        uint8_t frame[kFrameBytes];
        const uint32_t seq = static_cast<uint32_t>(seq_);
        const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
        if (publisher_->Publish(frame, sealed)) {
            ++seq_;
            steps_->fetch_add(1, std::memory_order_relaxed);
        } else {
            full_->fetch_add(1, std::memory_order_relaxed);
        }
        watchdog_->Beat(slot_);
        return true;
    }

private:
    Publisher* publisher_;
    Watchdog* watchdog_;
    size_t slot_;
    uint64_t spin_ns_;
    std::atomic<uint64_t>* steps_;
    std::atomic<uint64_t>* full_;
    uint32_t seq_ = 0;
};

void RunF09CpuSaturation() {
    g_case = "F09";
    const int cores = static_cast<int>(std::thread::hardware_concurrency());
    std::printf("\n[F09] CPU 饱和：%d 个忙线程压 300 ms，看调度迟到/预算超限与丢帧\n", cores + 2);
    const std::string channel = ChanName("cpu");
    ShmCleaner cleaner({SegNameForChannel(channel)});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 1024, Delivery::kQueue);

    bool recovered = false;
    uint64_t late_base_ns = 0;
    uint64_t late_sat_ns = 0;
    uint64_t late_rec_ns = 0;
    bool timing_skipped = false;
    uint64_t overruns_base = 0;
    uint64_t overruns_sat = 0;
    uint64_t degrade_ns = 0;
    uint64_t normal_ns = 0;
    uint64_t saturated_at_ns = 0;
    uint64_t publish_full = 0;
    uint64_t consumed = 0;
    std::atomic<uint64_t> actions{0};
    std::atomic<uint64_t> bad_payload{0};
    std::atomic<uint64_t> bad_verdict{0};
    std::atomic<uint64_t> consume_ok{0};
    E2eTally tally(kDataId);

    {
        auto publisher = Publisher::Create(options);
        auto subscriber = Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value()) {
            ReportCase({"F09", "CPU 饱和", -1.0, "无（通道未建立）", "未知", "未验证"});
            return;
        }

        Watchdog watchdog({"sensor"}, 100ull * 1000 * 1000, 3);
        Supervisor supervisor(OneStepChain("cpu.saturated", Level::kDegraded, 0, "throttle"),
                              FastSupervisorOptions());
        supervisor.OnAction("throttle", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });
        supervisor.SetLevelCallback([&](Level, Level to) {
            if (to == Level::kDegraded && degrade_ns == 0) {
                degrade_ns = NowNs();
            } else if (to == Level::kNormal && normal_ns == 0) {
                normal_ns = NowNs();
            }
        });

        std::atomic<uint64_t> steps{0};
        std::atomic<uint64_t> full{0};
        std::vector<keel::ScheduleConfig> configs(1);
        configs[0].name = "sensor";
        configs[0].rate_hz = 300.0;
        configs[0].budget_ns = 200ull * 1000;  // 200 µs

        keel::Scheduler scheduler(configs);
        CHECK(scheduler.SetComponent(
            0, std::make_unique<SaturatingSensor>(&*publisher, &watchdog, 0, 100ull * 1000, &steps,
                                                  &full)));
        CHECK(scheduler.Start());

        std::atomic<bool> stop{false};
        std::thread consumer([&]() {
            uint8_t buffer[kFrameBytes];
            while (!stop.load(std::memory_order_acquire)) {
                uint64_t ring_seq = 0;
                const auto status = subscriber->Read(buffer, sizeof buffer, &ring_seq);
                if (status != keel::dp::ReadStatus::kOk) {
                    SleepMs(1);
                    continue;
                }
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict = tally.Verify(buffer, kFrameBytes, &payload, &payload_len);
                if (verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) {
                    const uint32_t frame_seq = keel::e2e::detail::LoadLe32(buffer + 4);
                    if (!PayloadMatches(payload, payload_len, frame_seq)) {
                        bad_payload.fetch_add(1, std::memory_order_relaxed);
                    }
                    consume_ok.fetch_add(1, std::memory_order_relaxed);
                } else {
                    bad_verdict.fetch_add(1, std::memory_order_relaxed);
                }
                ++consumed;
            }
        });

        // 采样：把"调度迟到"接到 Supervisor，这就是应用层的"预算超限 -> 告警"。
        //
        // 判据用**本阶段的平均迟到**，不用 max_late_ns：后者是 Scheduler 的累计
        // 最大值（永不重置），第一次抖动就把上限钉死，无法表达"饱和之后更差"。
        // 均值用 total_late_ns / steps 的差分算，只覆盖本阶段。
        struct PhaseMark {
            uint64_t steps = 0;
            uint64_t late_ns = 0;
        };
        auto mark_phase = [&]() {
            PhaseMark mark;
            const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
            if (!stats.empty()) {
                mark.steps = stats[0].steps;
                mark.late_ns = stats[0].total_late_ns;
            }
            return mark;
        };
        // 告警门槛：空载基线的 2 倍（基线接近 0 时用 1 µs 做纯数值下限）。绝对迟到
        // 在共享测试机上没有可比性，与 jit_w5 的判据同构——判"相对放大倍数"。
        uint64_t alarm_threshold_ns = 0;
        auto sample = [&](const PhaseMark& mark, uint64_t* overruns) -> uint64_t {
            uint64_t mean_late = 0;
            const std::vector<keel::Scheduler::Stats> stats = scheduler.stats();
            if (!stats.empty()) {
                const keel::Scheduler::Stats& slot = stats[0];
                const uint64_t steps = slot.steps - mark.steps;
                const uint64_t late = slot.total_late_ns - mark.late_ns;
                mean_late = steps == 0 ? 0 : late / steps;
                *overruns = slot.overruns;
                if (alarm_threshold_ns != 0 && mean_late > alarm_threshold_ns) {
                    supervisor.Report("cpu.saturated", false);
                }
            }
            watchdog.Check();
            supervisor.Tick();
            return mean_late;
        };

        // 基线
        const PhaseMark base_mark = mark_phase();
        const auto base_start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - base_start < std::chrono::milliseconds(250)) {
            uint64_t over = 0;
            late_base_ns = std::max(late_base_ns, sample(base_mark, &over));
            overruns_base = std::max(overruns_base, over);
            SleepMs(10);
        }
        CHECK(supervisor.level() == Level::kNormal);
        // 阈值 = 空载基线的 2 倍；基线本身接近 0 时用 1 µs 做纯数值下限（不是性能主张）。
        alarm_threshold_ns = std::max<uint64_t>(2 * late_base_ns, 1000);

        // 饱和：真实忙线程，数量 = 逻辑核数 + 2（过订阅）
        CpuBurners burners;
        burners.Start(cores + 2);
        saturated_at_ns = NowNs();
        const PhaseMark sat_mark = mark_phase();
        const auto sat_start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - sat_start < std::chrono::milliseconds(300)) {
            uint64_t over = 0;
            late_sat_ns = std::max(late_sat_ns, sample(sat_mark, &over));
            overruns_sat = std::max(overruns_sat, over);
            SleepMs(5);
        }
        burners.Stop();

        // 恢复：饱和结束后迟到不再增长，级别回 normal
        const PhaseMark rec_mark = mark_phase();
        const auto rec_start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now() - rec_start < std::chrono::milliseconds(400)) {
            uint64_t over = 0;
            late_rec_ns = std::max(late_rec_ns, sample(rec_mark, &over));
            SleepMs(5);
        }
        supervisor.Clear("cpu.saturated");
        for (int i = 0; i < 200 && supervisor.level() != Level::kNormal; ++i) {
            supervisor.Tick();
            SleepMs(1);
        }

        stop.store(true, std::memory_order_release);
        consumer.join();
        scheduler.Stop();
        publish_full = full.load(std::memory_order_relaxed);

        const uint64_t steps_done = steps.load(std::memory_order_relaxed);
        std::printf("  注入: %d 个忙线程（核数 %d + 2）持续 300 ms\n", cores + 2, cores);
        std::printf(
            "  发现: 平均迟到 基线 %.3f ms -> 饱和 %.3f ms（%.1f×）-> 恢复 %.3f ms；"
            "告警门槛 %.3f ms；overruns %llu -> %llu；"
            "每步预算 0.2 ms\n",
            static_cast<double>(late_base_ns) / 1e6, static_cast<double>(late_sat_ns) / 1e6,
            late_base_ns == 0
                ? 0.0
                : static_cast<double>(late_sat_ns) / static_cast<double>(late_base_ns),
            static_cast<double>(late_rec_ns) / 1e6, static_cast<double>(alarm_threshold_ns) / 1e6,
            U(overruns_base), U(overruns_sat));
        std::printf(
            "  数据: 发布 %llu 步、消费 %llu 帧；kOk=%llu kLost=%llu gap=%llu "
            "bad_crc=%llu torn=%llu 发布失败(kFull)=%llu\n",
            U(steps_done), U(consumed), U(tally.ok), U(tally.lost), U(tally.gap), U(tally.bad_crc),
            U(publisher->ring()->torn_count()), U(publish_full));
        std::printf(
            "  恢复: 饱和结束 -> 迟到停止增长；降级 %.3f ms、回 normal %.3f ms、动作 %llu 次\n",
            MsBetween(saturated_at_ns, degrade_ns), MsBetween(degrade_ns, normal_ns),
            U(actions.load()));

        // 判据：饱和期的平均迟到超过"空载基线的 2 倍"（也就是告警门槛）。
        // 计时判据是否可分辨：注入后平均迟到没超过门槛（= 基线的 2×）说明这台机器
        // 连"相对放大"都测不出来（例如别的 agent 已经把核压满）。按 jit_w5 的约定
        // 打 [skip]，不让环境噪声变成假失败；数据完整性判据仍然照跑。
        const bool timing_resolvable = late_sat_ns > alarm_threshold_ns;
        if (timing_resolvable) {
            CHECKF(late_sat_ns > late_base_ns, "饱和期平均迟到（%llu）应大于基线（%llu）",
                   U(late_sat_ns), U(late_base_ns));
            CHECKF(late_rec_ns <= late_sat_ns,
                   "饱和结束后平均迟到（%llu）应收敛到不高于饱和（%llu）", U(late_rec_ns),
                   U(late_sat_ns));
            // 降级必须是**注入之后**发生的：基线期就降级说明判据在空载下也不成立。
            CHECKF(degrade_ns != 0, "调度迟到应触发降级");
            CHECKF(degrade_ns >= saturated_at_ns, "降级发生在注入之前（degrade=%llu, sat=%llu）",
                   U(degrade_ns), U(saturated_at_ns));
            CHECK_EQ(actions.load(), 1);
            CHECK(supervisor.level() == Level::kNormal);
        } else {
            std::printf(
                "  [skip] 环境分辨不出饱和对调度迟到的影响：饱和期平均 %.3f ms ≤ "
                "门槛 %.3f ms（基线 %.3f ms 的 2×）；数据完整性判据照跑\n",
                static_cast<double>(late_sat_ns) / 1e6,
                static_cast<double>(alarm_threshold_ns) / 1e6,
                static_cast<double>(late_base_ns) / 1e6);
            supervisor.Clear("cpu.saturated");
            timing_skipped = true;
        }
        // "不许无声丢帧"：CPU 饱和可以迟到、可以 kFull（显式失败），但已发布的帧
        // 不许丢、不许错。
        CHECK_EQ(tally.gap, 0);
        CHECK_EQ(tally.lost, 0);
        CHECK_EQ(tally.bad_crc, 0);
        CHECK_EQ(tally.bad_id, 0);
        CHECK_EQ(bad_payload.load(), 0);
        CHECK_EQ(bad_verdict.load(), 0);
        CHECK_EQ(publisher->ring()->torn_count(), 0);
        CHECKF(consume_ok.load() > 50, "消费帧数 %llu 太少", U(consume_ok.load()));
        recovered = true;
    }

    CaseSummary summary{"F09",
                        "CPU 饱和",
                        MsBetween(saturated_at_ns, degrade_ns),
                        "Scheduler 阶段平均迟到 基线 -> 饱和上升（超过基线 2× 触发 Supervisor "
                        "降级 + throttle 动作）；overruns 计数器；发布失败=显式 kFull",
                        "无（已发布帧 0 丢失 0 错帧；但 overruns/late 与'告警'之间没有产品侧接线）",
                        recovered ? "饱和结束后迟到收敛、级别回 normal，帧流连续" : "FAILED",
                        timing_skipped};
    if (timing_skipped)
        summary.skip_reason = "环境分辨不出饱和对调度迟到的影响（饱和期平均迟到 ≤ 2× 空载基线）";
    ReportCase(summary);
}

// ------------------------------------------------------------------ F10 链路分区

void RunF10Partition(bool quick) {
    g_case = "F10";
    const int partition_ms = quick ? 1500 : 10000;
    std::printf(
        "\n[F10] 对端链路分区 %d ms（真实子进程被 SIGSTOP=链路黑洞）："
        "心跳超时 + 切备用\n",
        partition_ms);
    const std::string channel = ChanName("link");
    const std::string standby = ChanName("standby");
    const std::string ctl_name = CtlName("link");
    const std::string reg_name = RegName("link");
    ShmCleaner cleaner(
        {SegNameForChannel(channel), SegNameForChannel(standby), ctl_name, reg_name});
    const ChannelOptions options = MakeOptions(channel, kFrameBytes, 16, Delivery::kQueue);
    const ChannelOptions standby_options = MakeOptions(standby, kFrameBytes, 16, Delivery::kQueue);
    // 心跳静默阈值：200 ms 没心跳 = 对端离线（真实网关的 keepalive 同量级）。
    constexpr uint64_t kMaxSilenceNs = 200ull * 1000 * 1000;

    bool recovered = false;
    uint64_t partition_at_ns = 0;
    uint64_t offline_ns = 0;
    uint64_t standby_first_ns = 0;
    uint64_t online_ns = 0;
    uint64_t primary_back_ns = 0;
    uint64_t reaped = 0;
    uint64_t standby_frames = 0;
    uint64_t primary_before = 0;
    uint64_t primary_after = 0;
    uint64_t max_gap_ns = 0;
    uint64_t heartbeat_age_at_switch_ms = 0;
    uint64_t bad_frames = 0;
    std::atomic<uint64_t> actions{0};
    E2eTally primary_tally(kDataId);
    E2eTally standby_tally(kStandbyDataId);

    {
        // 注册表由父进程先建：子进程加入同一块段。
        auto registry = keel::disc::Registry::OpenOrCreate(reg_name, 16);
        CHECK(registry != nullptr);
        if (registry == nullptr) {
            ReportCase({"F10", "链路分区", -1.0, "无（注册表未建立）", "未知", "未验证"});
            return;
        }

        keel::pal::ShmSegment ctl_segment;
        ChildCtl* ctl = nullptr;
        CHECK(CreateCtl(ctl_name, &ctl_segment, &ctl));
        if (ctl == nullptr) {
            ReportCase({"F10", "链路分区", -1.0, "无（控制段未建立）", "未知", "未验证"});
            return;
        }

        ChildProcess child;
        CHECK(child.Spawn("link_pub", channel, ctl_name, reg_name));
        CHECK(WaitCtlReady(ctl, &child));

        auto subscriber = OpenSubscriberRetry(options, &child);
        CHECK(subscriber.has_value());
        if (!subscriber.has_value()) {
            ReportCase({"F10", "链路分区", -1.0, "无（订阅端未打开）", "未知", "未验证"});
            return;
        }
        auto standby_publisher = Publisher::Create(standby_options);
        auto standby_subscriber = Subscriber::Open(standby_options);
        CHECK(standby_publisher.has_value());
        CHECK(standby_subscriber.has_value());
        if (!standby_publisher.has_value() || !standby_subscriber.has_value()) {
            ReportCase({"F10", "链路分区", -1.0, "无（备用通道未建立）", "未知", "未验证"});
            return;
        }

        Watchdog watchdog({"link"}, 150ull * 1000 * 1000, 3);
        Supervisor supervisor(OneStepChain("link.lost", Level::kDegraded, 0, "switch_standby"),
                              FastSupervisorOptions());
        supervisor.OnAction("switch_standby", [&actions](Level) {
            actions.fetch_add(1, std::memory_order_relaxed);
            return true;
        });

        uint8_t read_buffer[kFrameBytes];
        uint64_t last_frame_ns = NowNs();
        uint32_t standby_seq = 0;
        bool link_down = false;
        bool standby_started = false;
        bool stopped_child = false;
        bool resumed_child = false;
        bool registry_present_at_recovery = false;

        // 主循环：200 Hz。每一步都读一次主链路，降级期间同时发布/读取备用源。
        const auto loop_start = std::chrono::steady_clock::now();
        const int phase_ms = 400 + partition_ms + 1500;
        while (std::chrono::steady_clock::now() - loop_start <
               std::chrono::milliseconds(phase_ms)) {
            const uint64_t now = NowNs();
            // 备用源只在 Supervisor 降级后才上线（"切备用"由动作驱动）。
            if (supervisor.level() >= Level::kDegraded) {
                if (!standby_started) {
                    standby_started = true;
                    standby_first_ns = now;
                }
                uint8_t frame[kFrameBytes];
                const size_t sealed =
                    SealFrame(frame, sizeof frame, standby_seq, kStandbyDataId, standby_seq);
                CHECK(standby_publisher->Publish(frame, sealed));
                ++standby_seq;
            }

            // 读主链路
            uint64_t ring_seq = 0;
            auto status = subscriber->Read(read_buffer, sizeof read_buffer, &ring_seq);
            if (status == keel::dp::ReadStatus::kOk) {
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict =
                    primary_tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                const uint32_t frame_seq = keel::e2e::detail::LoadLe32(read_buffer + 4);
                if (verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) {
                    if (!PayloadMatches(payload, payload_len, frame_seq)) {
                        ++bad_frames;
                    }
                } else {
                    ++bad_frames;
                }
                if (link_down && primary_back_ns == 0) {
                    primary_back_ns = now;
                }
                if (std::chrono::steady_clock::now() - loop_start <
                    std::chrono::milliseconds(400)) {
                    ++primary_before;
                } else {
                    ++primary_after;
                }
                last_frame_ns = now;
            }

            // 读备用
            uint64_t standby_ring_seq = 0;
            status = standby_subscriber->Read(read_buffer, sizeof read_buffer, &standby_ring_seq);
            if (status == keel::dp::ReadStatus::kOk) {
                const uint8_t* payload = nullptr;
                size_t payload_len = 0;
                const auto verdict =
                    standby_tally.Verify(read_buffer, kFrameBytes, &payload, &payload_len);
                const uint32_t frame_seq = keel::e2e::detail::LoadLe32(read_buffer + 4);
                if (verdict == keel::e2e::Verdict::kOk || verdict == keel::e2e::Verdict::kLost) {
                    if (!PayloadMatches(payload, payload_len, frame_seq)) {
                        ++bad_frames;
                    }
                } else {
                    ++bad_frames;
                }
                if (link_down) {
                    ++standby_frames;
                }
                last_frame_ns = now;
            }

            // 心跳 / 链路状态机。Find 在心跳占用槽位时会重试；仍 miss 时再查一次，
            // 避免把 reserved 窗口当成对端消失。
            auto info = registry->Find(channel);
            if (!info.has_value()) {
                info = registry->Find(channel);
            }
            uint64_t age = 0;
            bool present = false;
            if (info.has_value()) {
                age = keel::disc::NowNs() - info->heartbeat_ns;
                present = true;
            }
            if (!link_down && (!present || age > kMaxSilenceNs)) {
                link_down = true;
                if (offline_ns == 0) {
                    offline_ns = now;
                    heartbeat_age_at_switch_ms = age / 1000000;
                }
                if (supervisor.level() < Level::kDegraded) {
                    supervisor.Report("link.lost", false);
                }
            } else if (link_down && present && age <= kMaxSilenceNs && primary_back_ns != 0) {
                link_down = false;
                online_ns = now;
                supervisor.Clear("link.lost");
                // "恢复"的判据在这一刻取样：对端还活着，注册表里有它。
                registry_present_at_recovery = present;
            }
            if (standby_started) {
                reaped = registry->Reap(kMaxSilenceNs);
            }
            const uint64_t gap = now > last_frame_ns ? now - last_frame_ns : 0;
            if (link_down && gap > max_gap_ns) {
                max_gap_ns = gap;
            }
            watchdog.Check();
            supervisor.Tick();

            // 时间到：SIGSTOP 冻结对端（链路黑洞），之后 SIGCONT 恢复。
            const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::steady_clock::now() - loop_start)
                                     .count();
            if (!stopped_child && elapsed >= 400) {
                stopped_child = true;
                partition_at_ns = NowNs();
                ::kill(child.pid(), SIGSTOP);
            }
            if (!resumed_child && elapsed >= 400 + partition_ms) {
                resumed_child = true;
                ::kill(child.pid(), SIGCONT);
            }
            SleepMs(5);
        }

        // 收尾
        ctl->stop.store(1, std::memory_order_release);
        ::kill(child.pid(), SIGCONT);  // 万一还停着
        int exit_code = 0;
        CHECK(child.Wait(&exit_code, 5000));
        CHECK_EQ(exit_code, 0);

        std::printf("  注入: 子进程（对端网关）pid=%ld 在发布 %llu 帧后被 SIGSTOP %d ms\n",
                    static_cast<long>(child.pid()), U(primary_before), partition_ms);
        std::printf(
            "  发现: 心跳静默 > %llu ms -> 离线 %.3f ms（切换时心跳年龄 %llu ms）；"
            "Reap 回收 %llu 次\n",
            U(kMaxSilenceNs / 1000000), MsBetween(partition_at_ns, offline_ns),
            U(heartbeat_age_at_switch_ms), U(reaped));
        std::printf(
            "  切备用: 动作 %llu 次；降级 -> 首帧备用 %.3f ms；备用帧 %llu；"
            "分区期最大帧间隔 %.3f ms\n",
            U(actions.load()), MsBetween(offline_ns, standby_first_ns), U(standby_frames),
            static_cast<double>(max_gap_ns) / 1e6);
        std::printf("  恢复: SIGCONT -> 主链路首帧 %.3f ms（在线 %.3f ms）；重注册 %llu 次\n",
                    MsBetween(partition_at_ns + static_cast<uint64_t>(partition_ms) * 1000000ull,
                              primary_back_ns),
                    MsBetween(offline_ns, online_ns),
                    U(ctl->reregisters.load(std::memory_order_acquire)));
        std::printf(
            "  数据: 主链路 kOk=%llu kLost=%llu gap=%llu；备用 kOk=%llu kLost=%llu；"
            "坏帧=%llu\n",
            U(primary_tally.ok), U(primary_tally.lost), U(primary_tally.gap), U(standby_tally.ok),
            U(standby_tally.lost), U(bad_frames));

        CHECK(offline_ns != 0);
        CHECKF(MsBetween(partition_at_ns, offline_ns) < 1000.0, "离线检测 %.3f ms 应 < 1 s",
               MsBetween(partition_at_ns, offline_ns));
        CHECKF(offline_ns >= partition_at_ns, "离线时刻不应早于分区时刻");
        // "不许假死"：切换后备用源必须在 200 ms 内接上，整个分区期帧间隔保持有界。
        CHECK(standby_first_ns != 0);
        CHECKF(MsBetween(offline_ns, standby_first_ns) < 200.0, "切备用 %.3f ms 应 < 200 ms",
               MsBetween(offline_ns, standby_first_ns));
        CHECKF(standby_frames > 50, "分区期备用帧 %llu 太少（假死？）", U(standby_frames));
        CHECKF(max_gap_ns < 300ull * 1000 * 1000, "分区期最大帧间隔 %llu ns 应 < 300 ms",
               U(max_gap_ns));
        // 恢复：主链路重新有帧、注册表重新出现、级别回 normal。
        CHECK(primary_back_ns != 0);
        CHECK(supervisor.level() == Level::kNormal);
        CHECK_EQ(actions.load(), 1);
        CHECK_EQ(bad_frames, 0);
        CHECK_EQ(primary_tally.bad_crc, 0);
        CHECK_EQ(primary_tally.bad_id, 0);
        CHECK_EQ(standby_tally.bad_crc, 0);
        // 注册表的存在性只能在**恢复那一刻**判：收尾时子进程收到 stop 会主动
        // Unregister（这是对的），之后再看 Find() 必然为空。
        CHECKF(registry_present_at_recovery, "恢复时刻注册表里没有 %s", channel.c_str());
        CHECKF(primary_after > 0, "恢复后主链路帧数 %llu 应为正", U(primary_after));
        recovered = true;
    }

    ReportCase({"F10", "链路分区 10 s（SIGSTOP 对端）", MsBetween(partition_at_ns, offline_ns),
                "discovery 心跳静默 -> Reap 回收 + Supervisor degraded + switch_standby 动作；"
                "分区期改用备用源",
                "无（主链路只在恢复后继续供帧，序号连续；备用源独立计数，无坏帧）",
                recovered ? "SIGCONT 后对端重新注册、主链路首帧恢复、级别回 normal" : "FAILED"});
}

// ------------------------------------------------------------------ 子进程模式

/// 子进程侧：只靠段名重新打开通道/注册表，与 loan_xproc_test.cc 的模型一致。
///
///   sigkill_pub : 持续发布（E2E 序号取段头 latest_seq，崩溃重启后可续号），F06
///   loan_die    : 做一笔 LoanSlot 写半帧后自杀（SIGKILL），F06b
///   link_pub    : 发布 + 周期心跳注册表，F10
int RunChild(const char* mode, const std::string& channel_name, const std::string& ctl_name,
             const std::string& registry_name) {
    auto ctl_handle = AttachCtl(ctl_name);
    if (!ctl_handle.has_value()) {
        return 100;
    }
    ChildCtl* ctl = ctl_handle->ctl;
    const ChannelOptions options = MakeOptions(channel_name, kFrameBytes, 16, Delivery::kQueue);

    if (std::strcmp(mode, "loan_die") == 0) {
        auto publisher = Publisher::Create(options);
        if (!publisher.has_value()) {
            return 101;
        }
        ctl->pid.store(static_cast<uint64_t>(::getpid()), std::memory_order_release);
        ctl->reclaimed.store(publisher->reclaimed() ? 1u : 0u, std::memory_order_release);
        ctl->ready.store(1, std::memory_order_release);
        auto loan = publisher->LoanSlot(kFrameBytes);
        if (!loan.has_value()) {
            return 102;
        }
        // 半帧：只写前 100 字节，标记停在"写入中"（奇数）。
        std::memset(loan->data, 0xAA, 100);
        ctl->loan_marks.store(1, std::memory_order_release);
        ::raise(SIGKILL);  // 不 Commit、不析构：最真实的"死在写入中途"
        ::_exit(103);
    }

    if (std::strcmp(mode, "sigkill_pub") == 0) {
        auto publisher = Publisher::Create(options);
        if (!publisher.has_value()) {
            return 101;
        }
        ctl->pid.store(static_cast<uint64_t>(::getpid()), std::memory_order_release);
        ctl->reclaimed.store(publisher->reclaimed() ? 1u : 0u, std::memory_order_release);
        ctl->ready.store(1, std::memory_order_release);
        while (ctl->stop.load(std::memory_order_acquire) == 0) {
            const uint32_t seq = static_cast<uint32_t>(publisher->published());
            uint8_t frame[kFrameBytes];
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            if (!publisher->Publish(frame, sealed)) {
                ctl->error.fetch_add(1, std::memory_order_relaxed);
            } else {
                ctl->published.fetch_add(1, std::memory_order_relaxed);
            }
            SleepMs(1);
        }
        return 0;
    }

    if (std::strcmp(mode, "link_pub") == 0) {
        auto registry = keel::disc::Registry::OpenOrCreate(registry_name, 16);
        if (registry == nullptr) {
            return 104;
        }
        auto publisher = Publisher::Create(options);
        if (!publisher.has_value()) {
            return 101;
        }
        const keel::disc::ChannelInfo info =
            keel::disc::FromOptions(options, static_cast<uint64_t>(::getpid()));
        if (!registry->Register(info)) {
            return 105;
        }
        ctl->pid.store(static_cast<uint64_t>(::getpid()), std::memory_order_release);
        ctl->ready.store(1, std::memory_order_release);
        uint32_t seq = 0;
        while (ctl->stop.load(std::memory_order_acquire) == 0) {
            uint8_t frame[kFrameBytes];
            const size_t sealed = SealFrame(frame, sizeof frame, seq, kDataId, seq);
            if (!publisher->Publish(frame, sealed)) {
                ctl->error.fetch_add(1, std::memory_order_relaxed);
            } else {
                ++seq;
                ctl->published.fetch_add(1, std::memory_order_relaxed);
            }
            // 心跳超时被 Reap 之后必须重新登记，否则"恢复"永远看不到对端。
            if (!registry->Find(channel_name).has_value()) {
                registry->Register(info);
                ctl->reregisters.fetch_add(1, std::memory_order_relaxed);
            } else {
                registry->Heartbeat(channel_name);
            }
            SleepMs(2);
        }
        registry->Unregister(channel_name);
        return 0;
    }

    return 106;  // 未知模式
}

// ------------------------------------------------------------------ 汇总与 main

/// /dev/shm 残留扫描：只认本次 run id 的前缀。
///
/// 为什么不能全局 grep "keel"：共享测试机上并行跑的其他 agent 也以 keel 开头，
/// 它们不是本进程的残留。名字形如
///   fm.<pid>.<tag>            （控制段 / 注册表）
///   keel.ch.fm.<pid>.<tag>    （通道段）
int ScanResidualShm(std::vector<std::string>* leftovers) {
    const std::string run = "fm." + RunId() + ".";
    const std::string channel_prefix = "keel.ch." + run;
    DIR* dir = ::opendir("/dev/shm");
    if (dir == nullptr) {
        return 0;
    }
    int count = 0;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        const bool ours = name.compare(0, run.size(), run) == 0 ||
                          name.compare(0, channel_prefix.size(), channel_prefix) == 0;
        if (ours) {
            ++count;
            leftovers->push_back(name);
        }
    }
    ::closedir(dir);
    return count;
}

bool Want(const char* id) {
    if (g_only == nullptr) {
        return true;
    }
    if (std::strcmp(g_only, id) == 0) {
        return true;
    }
    return (std::strcmp(g_only, "F05") == 0 && std::strcmp(id, "F05b") == 0) ||
           (std::strcmp(g_only, "F06") == 0 && std::strcmp(id, "F06b") == 0);
}

void PrintSummary() {
    std::printf("\n==================== F01–F10 故障注入矩阵 ====================\n");
    std::printf("%-5s %-20s %10s  %-44s %-30s %s\n", "id", "fault", "detect(ms)", "observed",
                "silent-corruption", "recovery");
    for (const CaseSummary& item : g_summaries) {
        char detect[32];
        if (item.skipped) {
            std::snprintf(detect, sizeof detect, "SKIP");
        } else if (item.detect_ms < 0.0) {
            std::snprintf(detect, sizeof detect, "NEVER");
        } else {
            std::snprintf(detect, sizeof detect, "%.3f", item.detect_ms);
        }
        std::printf("%-5s %-20s %10s  %-44s %-30s %s\n", item.id.c_str(), item.fault.c_str(),
                    detect, item.signal.c_str(), item.silent.c_str(), item.recovery.c_str());
    }
    std::printf("\n%d checks, %d failures, %d cases without any observable signal, %d skipped\n",
                g_checks, g_failures, g_undetected, g_skips);
    if (g_skips != 0) {
        // 静默跳过是这次要消掉的缺陷：光在表格里打 SKIP 不够，必须单独列出
        // "哪几条判据本次没有被验证、为什么"，让日志里一眼能 grep 到。
        std::printf("\n[skip] %d 个用例因环境不满足而跳过——这些判据本次**没有被验证**：\n",
                    g_skips);
        for (const CaseSummary& item : g_summaries) {
            if (!item.skipped) {
                continue;
            }
            std::printf("  [skip] %s %s：%s\n", item.id.c_str(), item.fault.c_str(),
                        item.skip_reason.empty() ? "未记录原因" : item.skip_reason.c_str());
        }
        std::printf("         （跳过 ≠ 通过；要判这一条，请在闲置机器上重跑 --only <id>）\n");
    }
}

int RunAll(bool quick, const char* only) {
    g_only = only;
    if (Want("F01")) {
        RunF01Loss();
    }
    if (Want("F02")) {
        RunF02BitFlip();
    }
    if (Want("F03")) {
        RunF03Replay();
    }
    if (Want("F04")) {
        RunF04Spoof();
    }
    if (Want("F05")) {
        RunF05Hang(quick);
    }
    if (Want("F05b")) {
        RunF05GraphRunner(quick);
    }
    if (Want("F06")) {
        RunF06Sigkill();
    }
    if (Want("F06b")) {
        RunF06bLoanDeath();
    }
    if (Want("F07")) {
        RunF07PoolExhaustion();
    }
    if (Want("F08")) {
        RunF08ClockJump();
    }
    if (Want("F09")) {
        RunF09CpuSaturation();
    }
    if (Want("F10")) {
        RunF10Partition(quick);
    }

    PrintSummary();

    std::vector<std::string> leftovers;
    const int residual = ScanResidualShm(&leftovers);
    for (const std::string& name : leftovers) {
        std::printf("  RESIDUAL /dev/shm: %s\n", name.c_str());
    }
    if (residual != 0) {
        std::printf("\nFAIL: /dev/shm 残留 %d 个本次 run 的段\n", residual);
    }
    // 结论行必须把"跳过了几条"写进最终判决：以前 g_skips 只出现在上面那行计数里，
    // ctest 看到的是绿的、读日志的人看到的是"matrix 全过"，而 F09 可能一行都没验证。
    const int total = static_cast<int>(g_summaries.size());
    if (total == 0) {
        std::printf("\n[fail] 没有任何用例被执行（--only 没匹配到任何 Fxx？）-> exit 2\n");
        return 2;
    }
    if (g_failures != 0 || residual != 0) {
        std::printf("\n[fail] fault_matrix_test: %d checks, %d failures, %d skipped, residual=%d\n",
                    g_checks, g_failures, g_skips, residual);
        return 1;
    }
    if (g_skips == total) {
        std::printf(
            "\n[skip] 全部 %d 个 case 都因环境跳过：本次没有验证任何故障注入判据 -> exit 0\n",
            total);
        return 0;
    }
    std::printf("\n[pass] fault_matrix_test: %d 个 case 中 %d 个跑完（%d checks, 0 failures）",
                total, total - g_skips, g_checks);
    if (g_skips != 0) {
        std::printf("，%d skipped（判据本次未验证，见上面的 SKIP 明细）", g_skips);
    }
    std::printf("\n");
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    bool quick = false;
    const char* child_mode = nullptr;
    std::vector<std::string> child_args;
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        if (std::strcmp(arg, "--quick") == 0) {
            quick = true;
        } else if (std::strcmp(arg, "--only") == 0 && i + 1 < argc) {
            g_only = argv[++i];
        } else if (std::strcmp(arg, "--child") == 0) {
            if (i + 4 >= argc) {
                std::printf("--child needs <mode> <channel> <ctl> <registry>\n");
                return 2;
            }
            child_mode = argv[i + 1];
            for (int k = 2; k <= 4; ++k) {
                child_args.emplace_back(argv[i + k]);
            }
            break;
        } else if (std::strcmp(arg, "--help") == 0 || std::strcmp(arg, "-h") == 0) {
            std::printf("usage: fault_matrix_test [--quick] [--only F01..F10|F05b|F06b]\n");
            std::printf("       fault_matrix_test --child <mode> <channel> <ctl> <registry>\n");
            return 0;
        } else {
            std::printf("unknown argument: %s\n", arg);
            return 2;
        }
    }
    if (child_mode != nullptr) {
        return RunChild(child_mode, child_args[0], child_args[1], child_args[2]);
    }
    std::printf("keel 故障注入矩阵（F01–F10）%s\n", quick ? "[quick]" : "");
    return RunAll(quick, g_only);
}
