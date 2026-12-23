// 字节通道逃生舱，不是产品路径。产品路径是部署图加 Runtime::Assemble。
//
// Keel 跨进程三级管线示例：父进程与子进程通过共享内存通道串成一条管线。
//
//   父进程                                        子进程（同一个 exe + --child）
//   ┌───────────────────────────────┐            ┌───────────────────────────────┐
//   │ L1.producer                   │            │                               │
//   │   │ Publish               ch1 │            │                               │
//   │   └────────── kQueue ─────────┼───────────▶│ L2.relay                      │
//   │                               │            │   Read(ch1) → value * 2       │
//   │                               │            │   Publish(ch2)                │
//   │   ┌────────── kQueue ─────────│◀───────────┼───┘                           │
//   │   │ Read                  ch2 │            │                               │
//   │ L3.consumer                   │            │                               │
//   └───────────────────────────────┘            └───────────────────────────────┘
//
// 两个进程之间**只共享名字和布局参数**：没有 RPC、没有 socket、没有序列化，
// 数据面就是往 mmap 出来的槽位里 memcpy。跨进程协调只有三件事：
//   ① 握手：父进程先建 ch1 和状态控制块，再拉起子进程；子进程重试 Open，
//      并把"挂好了"写进控制块；父进程等到 `subscribers() >= 1` 才开始发布，
//      否则子进程会从 latest 开始读、丢掉开头若干帧。
//   ② 背压：两条通道都是 kQueue（不覆盖未消费的槽），生产者环满时重试而不丢帧。
//   ③ 收尾：父进程在 ch1 上发一个停止帧，子进程读到就退出；父进程 wait 子进程
//      拿到退出码，然后析构掉所有 Publisher/Subscriber，共享内存段随之回收。
//
// 通道的创建者 = 发布者（Create 的一方负责销毁，见 pal/shm.h）：所以 ch1 由父进程
// 创建、ch2 由子进程创建。父进程的 L3 用重试 Open 等子进程把 ch2 建出来。
//
// 构建（仓库根目录；CMake 不包含本示例，需要单独编译 POSIX 平台层）：
//   mkdir -p build/ipc && g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude examples/pipeline_ipc.cc src/pal/shm_posix.cc src/pal/notify_posix.cc src/pal/clock_posix.cc src/pal/rt_posix.cc -pthread -o build/ipc/pipeline_ipc
// 运行：
//   ./build/ipc/pipeline_ipc          # 父进程（fork + exec 拉起子进程）
//   ./build/ipc/pipeline_ipc --child  # 子进程（一般由父进程启动）
//
// 退出码 0：三级全部自检通过（端到端零丢失、序号连续、载荷逐字节一致、子进程退出码 0）。
//
// 自检钩子（默认关闭，只用来证明本示例不是"永远打印 OK"的空壳）：
//   在上面那条命令里加 -DKEEL_IPC_SELFTEST_DROP=97 → L2 每 97 帧丢 1 帧，两级都报 FAILED

#include "keel/channel.h"
#include "keel/executor.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <thread>
#include <utility>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>

#ifndef KEEL_IPC_SELFTEST_DROP
#define KEEL_IPC_SELFTEST_DROP 0
#endif

namespace {

// ------------------------------------------------------------------ 规格

constexpr size_t kFrameBytes = 64;
// 跨进程的调度抖动比进程内大一个量级：深度 64 ≈ 64 ms 的缓冲。
// 真追不上时 kQueue 只会让写者重试（背压），不会丢帧。
constexpr size_t kDepth = 64;
constexpr size_t kMaxSubscribers = 4;
constexpr double kRateHz = 1000.0;
constexpr int kSeconds = 2;
// 名义上跑满 2000 拍；低于一半就认为执行器/调度出了问题。
constexpr uint64_t kMinFrames = 1000;
// 跨进程的读者可能被抢走 CPU 上百毫秒，租约放宽到 1 s，避免慢一拍就被判死。
constexpr uint64_t kLeaseTimeoutNs = 1000ull * 1000 * 1000;

constexpr auto kHandshakeTimeout = std::chrono::milliseconds(5000);
constexpr auto kBackpressureTimeout = std::chrono::milliseconds(2000);
constexpr auto kStopWaitTimeout = std::chrono::milliseconds(5000);
constexpr auto kChildRunLimit = std::chrono::milliseconds(30000);
// 子进程连续这么多拍没看到父进程推进，就认为父进程没了（1000 Hz ≈ 2 s）。
constexpr uint64_t kParentStallSteps = 2000;

constexpr char kStatusBase[] = "keel.example.pipeline_ipc.status";
constexpr uint64_t kStopSeq = ~0ull;
constexpr uint64_t kStopValue = 0x5EED5EED5EED5EEDull;

/// 段名/通道名前缀（默认空 = 名字与文档完全一致）。
///
/// 跨进程套件 scripts/xproc.sh 每次运行都会设置 KEEL_IPC_PREFIX，把这次运行放进
/// 独立的命名空间：本示例的三个段名是**固定**的，正常/敌意环境复跑或与别人并发
/// 运行时会互相抢名字（Create 是 O_EXCL，抢不到直接失败）。前缀让这件事消失，
/// 也让"某次运行残留的段"更容易归因。子进程继承环境变量，父子算出的名字一致。
std::string NamePrefix() {
    const char* prefix = std::getenv("KEEL_IPC_PREFIX");
    return prefix != nullptr ? std::string(prefix) : std::string();
}

const std::string& StatusName() {
    static const std::string name = NamePrefix() + kStatusBase;
    return name;
}

/// 自检钩子（0 = 关闭）。落到 Relay 的普通成员上，而不是直接写在 if 里：
/// 常量条件在 -Wall -Wextra -Werror 下容易被当成恒真的死代码。
const uint64_t kSelftestDropEvery = KEEL_IPC_SELFTEST_DROP;

// ------------------------------------------------------------------ 帧

/// 64 B 消息：序号 + 数值 + 校验和 + 填充（填充也用来验证整帧都被拷过）。
struct Frame {
    uint64_t seq = 0;
    uint64_t value = 0;
    uint64_t check = 0;
    uint8_t pad[40] = {};
};
static_assert(sizeof(Frame) == kFrameBytes, "frame must be exactly 64 bytes");

uint64_t Checksum(uint64_t seq, uint64_t value) {
    return (seq * 0x9E3779B97F4A7C15ull) ^ (value + 0x2545F4914F6CDD1Dull);
}

void FillFrame(Frame* f, uint64_t seq, uint64_t value) {
    f->seq = seq;
    f->value = value;
    f->check = Checksum(seq, value);
    std::memset(f->pad, static_cast<int>(seq & 0xFFu), sizeof(f->pad));
}

bool PadMatches(const Frame& f) {
    const uint8_t expect = static_cast<uint8_t>(f.seq & 0xFFu);
    for (size_t i = 0; i < sizeof(f.pad); ++i) {
        if (f.pad[i] != expect)
            return false;
    }
    return true;
}

unsigned long long U(uint64_t v) {
    return static_cast<unsigned long long>(v);
}

// ------------------------------------------------------------------ 控制块

/// 这段共享内存不是数据面，而是两个进程的"仪表盘"：
///   - 子进程报告 L2 的步数/计数/自检结果，父进程据此汇总（否则父进程看不到 L2 的数）；
///   - 双方各自写自己的推进计数，对方据此判断"对端还活着吗"。
/// 所有字段都是无锁原子量，布局固定、无指针，两个进程看到的是同一份。
struct alignas(64) ControlBlock {
    std::atomic<uint64_t> magic;  // 最后写：表示控制块已初始化
    std::atomic<uint64_t> ready;  // 子进程：两个通道都挂好了
    std::atomic<uint64_t> child_pid;
    std::atomic<uint64_t> parent_steps;  // 父进程 L1 的推进（给子进程判活）
    std::atomic<uint64_t> steps;         // 子进程 L2 的执行器步数
    std::atomic<uint64_t> received;      // L2 从 ch1 读到的帧数
    std::atomic<uint64_t> forwarded;     // L2 转发到 ch2 的帧数
    std::atomic<uint64_t> dropped;       // 自检钩子故意丢掉的帧数（正常 0）
    std::atomic<uint64_t> retries;       // 环满重试次数（正常 0）
    std::atomic<uint64_t> gaps;          // 输入序号不连续
    std::atomic<uint64_t> errors;        // 读错误 / 载荷校验失败
    std::atomic<uint64_t> stop_seen;     // 收到停止帧
    std::atomic<uint64_t> exit_code;     // 子进程自检结果（0 = OK）
};

constexpr size_t kControlBytes = 256;
constexpr uint64_t kCtlMagic = 0x4B45454C49504300ull;  // "KEELIPC\0"
static_assert(sizeof(ControlBlock) <= kControlBytes, "control block must fit in one segment");

// ------------------------------------------------------------------ 子进程

/// 同一个 exe 用 --child 把自己变成子进程：共享内存段只靠名字对接，
/// 所以子进程不需要从父进程继承任何句柄或状态。
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess() {
        if (!exited_)
            Kill();
    }

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool Start() {
        const char* exe = SelfPath();
        if (exe == nullptr)
            return false;
        // fork + exec：子进程只继承 stdout/stderr 与已映射的段，随后 exec 又把映射
        // 全部丢弃，按名字重新 Open——跨进程只依赖名字与布局参数，不依赖继承状态。
        pid_ = ::fork();
        if (pid_ < 0)
            return false;
        if (pid_ == 0) {
            ::execl(exe, exe, "--child", static_cast<char*>(nullptr));
            ::_exit(127);  // exec 失败：用 127 区别于正常退出码
        }
        return true;
    }

    /// 非阻塞轮询；已退出则返回 true 并记下退出码。
    bool Poll() {
        if (exited_)
            return true;
        if (pid_ < 0)
            return false;
        int status = 0;
        const pid_t reaped = ::waitpid(pid_, &status, WNOHANG);
        if (reaped == 0)
            return false;  // 还活着
        if (reaped < 0)
            return false;
        exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        exited_ = true;
        return true;
    }

    /// 强制结束（只在父进程放弃等待时用），退出码照样能取到。
    void Kill() {
        if (exited_ || pid_ < 0)
            return;
        ::kill(pid_, SIGKILL);
        int status = 0;
        ::waitpid(pid_, &status, 0);
        exit_code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        exited_ = true;
    }

    bool exited() const { return exited_; }
    int exit_code() const { return exit_code_; }
    uint32_t pid() const { return static_cast<uint32_t>(pid_); }

private:
    /// 自身可执行文件路径。argv[0] 可能是相对路径或 PATH 里的裸名字，
    /// /proc/self/exe 是 Linux 上唯一可靠的自身路径。
    static const char* SelfPath() {
        static char path[4096];
        const ssize_t n = ::readlink("/proc/self/exe", path, sizeof(path) - 1);
        if (n <= 0)
            return nullptr;
        path[n] = '\0';
        return path;
    }

    pid_t pid_ = -1;
    int exit_code_ = 0;
    bool exited_ = false;
};

// ------------------------------------------------------------------ 通道参数

keel::ChannelOptions RawOptions() {
    keel::ChannelOptions o;
    o.name = NamePrefix() + "keel.example.pipeline_ipc.raw";
    o.payload_bytes = sizeof(Frame);
    o.depth = kDepth;
    o.max_subscribers = kMaxSubscribers;
    o.delivery = keel::Delivery::kQueue;  // 不覆盖未消费的槽：一帧不丢
    o.lease_timeout_ns = kLeaseTimeoutNs;
    return o;
}

keel::ChannelOptions DoubledOptions() {
    keel::ChannelOptions o = RawOptions();
    o.name = NamePrefix() + "keel.example.pipeline_ipc.doubled";
    return o;
}

// ------------------------------------------------------------------ ① 生产

class Producer final : public keel::Component {
public:
    bool Open(const keel::ChannelOptions& opts) {
        auto pub = keel::Publisher::Create(opts);
        if (!pub.has_value())
            return false;
        pub_ = std::move(*pub);
        return true;
    }

    /// 环满时用来排空下游（L3）的钩子。两条队列互相等对方腾位置时，
    /// 生产侧顺手把下游抽干就能解开互锁。
    void SetDrainHook(std::function<void()> hook) { drain_ = std::move(hook); }

    /// 把推进写进控制块，让子进程能判断父进程还活着（对端存活性要靠双方各自汇报）。
    void SetControlBlock(ControlBlock* ctl) { ctl_ = ctl; }

    bool Step() override {
        ++parent_steps_;
        if (ctl_ != nullptr)
            ctl_->parent_steps.store(parent_steps_, std::memory_order_relaxed);
        // 唯一的读者没了（子进程崩溃/退出）：继续跑只是往没人读的环里写。
        if (pub_.subscribers() == 0) {
            ++lost_peer_;
            return false;
        }
        Frame f;
        FillFrame(&f, next_seq_, next_seq_);  // L1 语义：value == seq
        if (!Publish(&f))
            return false;
        ++next_seq_;
        return true;
    }

    /// 停止帧：执行器停下后由父进程自己发，子进程读到就退出。
    bool PublishStop() {
        Frame f;
        FillFrame(&f, kStopSeq, kStopValue);
        return Publish(&f);
    }

    uint64_t produced() const { return next_seq_; }
    uint64_t retries() const { return retries_; }
    uint64_t stalled() const { return stalled_; }
    uint64_t lost_peer() const { return lost_peer_; }
    size_t subscribers() const { return pub_.subscribers(); }
    uint64_t parent_steps() const { return parent_steps_; }

private:
    /// kQueue 环满 = 下游还没消费。**绝不丢帧**：先排空下游再重试。
    /// 超过 kBackpressureTimeout 认为对端出了问题，报失败而不是挂死在这里。
    bool Publish(const Frame* f) {
        const auto deadline = keel::Clock::now() + kBackpressureTimeout;
        for (uint64_t spin = 0;; ++spin) {
            const keel::dp::PublishStatus st = pub_.PublishEx(f, sizeof(*f));
            if (st == keel::dp::PublishStatus::kOk)
                return true;
            if (st == keel::dp::PublishStatus::kPayloadTooLarge ||
                st == keel::dp::PublishStatus::kNotInitialized) {
                ++fatal_;
                return false;
            }
            ++retries_;
            if (drain_ != nullptr)
                drain_();
            if ((spin & 0xFFull) == 0xFFull) {
                if (keel::Clock::now() >= deadline) {
                    ++stalled_;
                    return false;
                }
                std::this_thread::yield();
            }
        }
    }

    keel::Publisher pub_;
    std::function<void()> drain_;
    ControlBlock* ctl_ = nullptr;
    uint64_t next_seq_ = 0;
    uint64_t retries_ = 0;
    uint64_t stalled_ = 0;
    uint64_t fatal_ = 0;
    uint64_t lost_peer_ = 0;
    uint64_t parent_steps_ = 0;
};

// ------------------------------------------------------------------ ③ 统计

class Consumer final : public keel::Component {
public:
    bool Attach(keel::Subscriber sub) {
        in_ = std::move(sub);
        return in_.valid();
    }

    bool Step() override {
        ++steps_;
        return Pump();
    }

    /// 供 L1 在背压时调用：只管把 ch2 抽干，返回失败与否这里不看。
    void Drain() { Pump(); }

    uint64_t received() const { return received_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t seq_mismatch() const { return seq_mismatch_; }
    uint64_t payload_mismatch() const { return payload_mismatch_; }
    uint64_t value_mismatch() const { return value_mismatch_; }
    uint64_t read_errors() const { return read_errors_; }
    uint64_t last_seq() const { return last_seq_; }
    uint64_t steps() const { return steps_; }

private:
    bool Pump() {
        for (;;) {
            Frame f;
            uint64_t seq = 0;
            const keel::dp::ReadStatus st = in_.Read(&f, sizeof(f), &seq);
            if (st == keel::dp::ReadStatus::kEmpty)
                break;
            if (st != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                // kTorn 会自己推进游标（kQueue 下不该出现）；其它状态重试无意义。
                if (st != keel::dp::ReadStatus::kTorn) {
                    failed_ = true;
                    break;
                }
                continue;
            }

            ++received_;
            if (seq != f.seq)
                ++seq_mismatch_;  // 环的序号必须等于载荷里的序号
            if (f.check != Checksum(f.seq, f.value))
                ++payload_mismatch_;
            if (!PadMatches(f))
                ++payload_mismatch_;
            if (f.value != f.seq * 2)
                ++value_mismatch_;  // 端到端语义：值必须是序号的两倍
            if (f.seq != expected_)
                ++gaps_;
            expected_ = f.seq + 1;
            last_seq_ = f.seq;
        }
        return !failed_;
    }

    keel::Subscriber in_;
    uint64_t steps_ = 0;
    uint64_t received_ = 0;
    uint64_t gaps_ = 0;
    uint64_t seq_mismatch_ = 0;
    uint64_t payload_mismatch_ = 0;
    uint64_t value_mismatch_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t last_seq_ = 0;
    uint64_t expected_ = 0;
    bool failed_ = false;
};

// ------------------------------------------------------------------ ② 转换（子进程）

class Relay final : public keel::Component {
public:
    bool Open(keel::Subscriber in, keel::Publisher out, ControlBlock* ctl) {
        in_ = std::move(in);
        out_ = std::move(out);
        ctl_ = ctl;
        return in_.valid() && out_.valid() && ctl_ != nullptr;
    }

    /// 把计数器写回共享控制块：父进程在子进程退出后读它来汇总 L2。
    void PublishCounters() {
        if (ctl_ == nullptr)
            return;
        ctl_->steps.store(steps_, std::memory_order_relaxed);
        ctl_->received.store(received_, std::memory_order_relaxed);
        ctl_->forwarded.store(forwarded_, std::memory_order_relaxed);
        ctl_->dropped.store(dropped_, std::memory_order_relaxed);
        ctl_->retries.store(retries_, std::memory_order_relaxed);
        ctl_->gaps.store(gaps_, std::memory_order_relaxed);
        ctl_->errors.store(errors(), std::memory_order_relaxed);
        ctl_->stop_seen.store(stop_seen_ ? 1u : 0u, std::memory_order_relaxed);
    }

    bool Step() override {
        ++steps_;
        CheckParentAlive();
        Pump();
        PublishCounters();
        // 收到停止帧是正常收工，不是失败；返回 false 只是让执行器停下。
        return !failed_ && !stop_seen_;
    }

    uint64_t steps() const { return steps_; }
    uint64_t received() const { return received_; }
    uint64_t forwarded() const { return forwarded_; }
    uint64_t dropped() const { return dropped_; }
    uint64_t retries() const { return retries_; }
    uint64_t gaps() const { return gaps_; }
    uint64_t read_errors() const { return read_errors_; }
    uint64_t seq_mismatch() const { return seq_mismatch_; }
    uint64_t payload_mismatch() const { return payload_mismatch_; }
    uint64_t value_mismatch() const { return value_mismatch_; }
    uint64_t last_in_seq() const { return last_in_seq_; }
    uint64_t errors() const {
        return read_errors_ + seq_mismatch_ + payload_mismatch_ + value_mismatch_ + fatal_;
    }
    bool stop_seen() const { return stop_seen_; }
    bool failed() const { return failed_; }

private:
    /// 父进程没了就别傻等到 30 s 上限：控制块里的 parent_steps 连续 2 s 不推进即判死。
    /// 这里不比较时钟——跨进程的两个 steady_clock 基准不同，计数器比时间戳可靠。
    void CheckParentAlive() {
        const uint64_t p = ctl_->parent_steps.load(std::memory_order_relaxed);
        if (p != last_parent_steps_) {
            last_parent_steps_ = p;
            idle_steps_ = 0;
            return;
        }
        if (++idle_steps_ > kParentStallSteps) {
            ++fatal_;
            failed_ = true;
        }
    }

    void Pump() {
        for (;;) {
            Frame f;
            uint64_t seq = 0;
            const keel::dp::ReadStatus st = in_.Read(&f, sizeof(f), &seq);
            if (st == keel::dp::ReadStatus::kEmpty)
                break;
            if (st != keel::dp::ReadStatus::kOk) {
                ++read_errors_;
                if (st != keel::dp::ReadStatus::kTorn) {
                    failed_ = true;
                    break;
                }
                continue;
            }

            // 停止帧不转发：L3 永远不会看到它，端到端计数也不必扣掉。
            if (f.seq == kStopSeq) {
                stop_seen_ = true;
                return;
            }

            ++received_;
            if (seq != f.seq)
                ++seq_mismatch_;
            if (f.check != Checksum(f.seq, f.value))
                ++payload_mismatch_;
            if (!PadMatches(f))
                ++payload_mismatch_;
            if (f.value != f.seq)
                ++value_mismatch_;  // L1 的语义：value == seq
            if (f.seq != expected_in_)
                ++gaps_;  // kQueue 语义：序号必须连续
            expected_in_ = f.seq + 1;
            last_in_seq_ = f.seq;

            // 自检钩子（默认关闭）：故意丢一帧，用来验证下游真的会报 FAIL。
            // 除数用 `| 1` 保证非零，正常构建里整段都是死代码。
            if (drop_every_ != 0 && (f.seq % (drop_every_ | 1)) == 0) {
                ++dropped_;
                continue;
            }

            Frame out;
            FillFrame(&out, f.seq, f.value * 2);  // L2 的转换：数值翻倍
            if (!Publish(&out)) {
                failed_ = true;
                break;
            }
            ++forwarded_;
        }
    }

    /// 环满时重试而不是丢弃；超过时限就报失败（对端可能死了）。
    bool Publish(const Frame* f) {
        const auto deadline = keel::Clock::now() + kBackpressureTimeout;
        for (uint64_t spin = 0;; ++spin) {
            const keel::dp::PublishStatus st = out_.PublishEx(f, sizeof(*f));
            if (st == keel::dp::PublishStatus::kOk)
                return true;
            if (st == keel::dp::PublishStatus::kPayloadTooLarge ||
                st == keel::dp::PublishStatus::kNotInitialized) {
                ++fatal_;
                return false;
            }
            ++retries_;
            if ((spin & 0xFFull) == 0xFFull) {
                if (keel::Clock::now() >= deadline)
                    return false;
                std::this_thread::yield();
            }
        }
    }

    keel::Subscriber in_;
    keel::Publisher out_;
    ControlBlock* ctl_ = nullptr;
    uint64_t steps_ = 0;
    uint64_t received_ = 0;
    uint64_t forwarded_ = 0;
    uint64_t dropped_ = 0;
    uint64_t retries_ = 0;
    uint64_t gaps_ = 0;
    uint64_t read_errors_ = 0;
    uint64_t seq_mismatch_ = 0;
    uint64_t payload_mismatch_ = 0;
    uint64_t value_mismatch_ = 0;
    uint64_t fatal_ = 0;
    uint64_t expected_in_ = 0;
    uint64_t last_in_seq_ = 0;
    uint64_t last_parent_steps_ = 0;
    uint64_t idle_steps_ = 0;
    uint64_t drop_every_ = kSelftestDropEvery;
    bool stop_seen_ = false;
    bool failed_ = false;
};

// ------------------------------------------------------------------ 重试打开

/// 跨进程打开必须重试：对端可能还没把段建出来（见 channel.h 的段名校验）。
template <typename Fn>
auto OpenWithRetry(Fn fn, std::chrono::milliseconds timeout) -> decltype(fn()) {
    const auto deadline = keel::Clock::now() + timeout;
    for (;;) {
        auto v = fn();
        if (v.has_value() || keel::Clock::now() >= deadline)
            return v;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

/// 探针：段还在不在。所有 Publisher/Subscriber 析构之后调用，用来验证没有残留。
bool SegmentReleased(const std::string& segment_name, size_t bytes) {
    auto seg = keel::pal::ShmSegment::Open(segment_name, bytes);
    return !seg.has_value();
}

// ------------------------------------------------------------------ 子进程主流程

int RunChild() {
    const uint64_t pid = static_cast<uint64_t>(::getpid());
    const keel::ChannelOptions raw = RawOptions();
    const keel::ChannelOptions doubled = DoubledOptions();

    std::printf("[child %llu] L2.relay: 64 B frames, %g Hz, waits for the parent's stop frame\n",
                U(pid), kRateHz);
    std::fflush(stdout);  // 重定向到文件时 stdio 是全缓冲，不刷就看不到子进程的启动行

    // 父进程可能还没建好（正常情况下已经建好了）；重试而不是直接失败。
    auto in = OpenWithRetry([&raw] { return keel::Subscriber::Open(raw); }, kHandshakeTimeout);
    if (!in.has_value()) {
        std::printf("[child %llu] FAILED: cannot open channel '%s' after %llu ms\n", U(pid),
                    raw.name.c_str(), U(static_cast<uint64_t>(kHandshakeTimeout.count())));
        return 2;
    }

    auto ctl_seg = OpenWithRetry(
        [] { return keel::pal::ShmSegment::Open(StatusName(), kControlBytes); },
        kHandshakeTimeout);
    if (!ctl_seg.has_value()) {
        std::printf("[child %llu] FAILED: cannot open control segment '%s'\n", U(pid),
                    StatusName().c_str());
        return 4;
    }
    auto* ctl = static_cast<ControlBlock*>(ctl_seg->data());
    if (ctl->magic.load(std::memory_order_acquire) != kCtlMagic) {
        std::printf("[child %llu] FAILED: control segment is not initialized\n", U(pid));
        return 4;
    }
    ctl->child_pid.store(pid, std::memory_order_relaxed);

    // ch2 的创建者是发布者（本进程）：Create 的一方负责销毁，这是 pal 的约定。
    auto out = keel::Publisher::Create(doubled);
    if (!out.has_value()) {
        std::printf("[child %llu] FAILED: cannot create channel '%s' (stale segment?)\n", U(pid),
                    doubled.name.c_str());
        return 3;
    }

    auto relay = std::make_unique<Relay>();
    if (!relay->Open(std::move(*in), std::move(*out), ctl)) {
        std::printf("[child %llu] FAILED: relay could not attach\n", U(pid));
        return 3;
    }
    Relay* relay_ptr = relay.get();

    keel::Executor executor;
    executor.Add(std::move(relay), "L2.relay");

    // 两个通道都挂好了，可以放行父进程了。这一步早于父进程的第一帧。
    ctl->ready.store(1, std::memory_order_release);
    std::printf("[child %llu] attached: ch1 subscribed, ch2 created, ready\n", U(pid));
    std::fflush(stdout);

    const auto started = keel::Clock::now();
    const bool ran = executor.Run(kRateHz, kChildRunLimit);
    const double elapsed_s = std::chrono::duration<double>(keel::Clock::now() - started).count();
    relay_ptr->PublishCounters();

    std::printf("\n--- executor stats (child %llu, %.1f ms wall clock) ---\n", U(pid),
                elapsed_s * 1000.0);
    executor.PrintStats();

    std::printf("\n--- per stage (child) ---\n");
    std::printf(
        "L2 relay    : received=%llu forwarded=%llu steps=%llu retries=%llu last_in_seq=%llu\n",
        U(relay_ptr->received()), U(relay_ptr->forwarded()), U(relay_ptr->steps()),
        U(relay_ptr->retries()), U(relay_ptr->last_in_seq()));
    std::printf(
        "              gaps=%llu seq_mismatch=%llu payload_mismatch=%llu "
        "value_mismatch=%llu read_errors=%llu dropped=%llu stop_seen=%llu\n",
        U(relay_ptr->gaps()), U(relay_ptr->seq_mismatch()), U(relay_ptr->payload_mismatch()),
        U(relay_ptr->value_mismatch()), U(relay_ptr->read_errors()), U(relay_ptr->dropped()),
        U(relay_ptr->stop_seen() ? 1u : 0u));

    bool ok = true;
    ok = ok && !ran;  // 收到停止帧才会让 Run 提前结束；跑满 30 s 说明父进程没发停止帧
    ok = ok && relay_ptr->stop_seen();
    ok = ok && !relay_ptr->failed();
    ok = ok && relay_ptr->received() >= kMinFrames;
    ok = ok && relay_ptr->forwarded() == relay_ptr->received();  // 一帧不丢
    ok = ok && relay_ptr->dropped() == 0;
    ok = ok && relay_ptr->gaps() == 0;
    ok = ok && relay_ptr->errors() == 0;

    ctl->exit_code.store(ok ? 0 : 1, std::memory_order_release);
    relay_ptr->PublishCounters();

    std::printf("\nRESULT: %s\n", ok ? "OK (child: every frame read was forwarded, no gap)"
                                     : "FAILED (see counters above)");
    std::fflush(stdout);
    return ok ? 0 : 1;
}

// ------------------------------------------------------------------ 父进程主流程

/// 父进程主流程的结果。
struct ParentReport {
    bool owned = false;  // 本次运行自己建了段：清理验证才有意义
    bool ok = false;     // 自检是否通过
};

/// 返回前所有 Publisher/Subscriber 都已析构，main 里再验证共享内存段确实被回收。
ParentReport RunParent() {
    const keel::ChannelOptions raw = RawOptions();
    const keel::ChannelOptions doubled = DoubledOptions();

    std::printf("keel 3-stage pipeline across two processes: %llu B frames, %g Hz, %d s\n",
                U(sizeof(Frame)), kRateHz, kSeconds);
    std::printf("  [parent] L1.producer + L3.consumer\n");
    std::printf("  [child ] L2.relay (same exe, spawned with --child)\n");
    std::printf("  channel 1: %s (queue, depth %llu)  created by parent\n", raw.name.c_str(),
                U(kDepth));
    std::printf("  channel 2: %s (queue, depth %llu)  created by child\n", doubled.name.c_str(),
                U(kDepth));
    std::printf("  status   : %s (%llu B control block, created by parent)\n",
                StatusName().c_str(), U(kControlBytes));

    auto producer = std::make_unique<Producer>();
    if (!producer->Open(raw)) {
        std::printf("\nFAILED: cannot create channel '%s' (a previous run still alive?)\n",
                    raw.name.c_str());
        return ParentReport{};
    }
    Producer* producer_ptr = producer.get();

    // 控制块必须在拉起子进程之前就存在（子进程只认名字）。
    auto ctl_seg = keel::pal::ShmSegment::Create(StatusName(), kControlBytes);
    if (!ctl_seg.has_value()) {
        std::printf("\nFAILED: cannot create control segment '%s'\n", StatusName().c_str());
        return ParentReport{};
    }
    auto* ctl = new (ctl_seg->data()) ControlBlock();
    ctl->magic.store(kCtlMagic, std::memory_order_release);
    const bool owned = true;  // 段是本次运行建的，退出时必须由本次运行回收

    ChildProcess child;
    if (!child.Start()) {
        std::printf("\nFAILED: cannot spawn the child process (errno=%d)\n", errno);
        return ParentReport{owned, false};
    }
    ctl->child_pid.store(static_cast<uint64_t>(child.pid()), std::memory_order_relaxed);
    std::printf("  child    : pid=%llu\n", U(static_cast<uint64_t>(child.pid())));
    std::fflush(stdout);

    const auto hs_start = keel::Clock::now();
    const auto hs_deadline = hs_start + kHandshakeTimeout;

    // ch2 由子进程创建：L3 在这里重试 Open，直到子进程把段建出来。
    auto consumer = std::make_unique<Consumer>();
    for (;;) {
        auto sub = keel::Subscriber::Open(doubled);
        if (sub.has_value()) {
            if (!consumer->Attach(std::move(*sub))) {
                std::printf("\nFAILED: cannot attach L3 to '%s'\n", doubled.name.c_str());
                return ParentReport{owned, false};
            }
            break;
        }
        if (child.Poll()) {
            std::printf("\nFAILED: child exited (%llu) before creating channel '%s'\n",
                        U(static_cast<uint64_t>(child.exit_code())), doubled.name.c_str());
            return ParentReport{owned, false};
        }
        if (keel::Clock::now() >= hs_deadline) {
            std::printf("\nFAILED: timed out waiting for the child to create channel '%s'\n",
                        doubled.name.c_str());
            return ParentReport{owned, false};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    Consumer* consumer_ptr = consumer.get();

    // 挂载握手：子进程必须在第一帧发布**之前**订阅 ch1，否则它会从 latest 起读，
    // 开头那段就永久丢了（kQueue 也救不了：attach 时游标直接对齐到 latest）。
    while (producer_ptr->subscribers() == 0 || ctl->ready.load(std::memory_order_acquire) == 0) {
        if (child.Poll()) {
            std::printf("\nFAILED: child exited (%llu) during handshake\n",
                        U(static_cast<uint64_t>(child.exit_code())));
            return ParentReport{owned, false};
        }
        if (keel::Clock::now() >= hs_deadline) {
            std::printf("\nFAILED: timed out waiting for the child to attach to '%s'\n",
                        raw.name.c_str());
            return ParentReport{owned, false};
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const double hs_ms =
        std::chrono::duration<double, std::milli>(keel::Clock::now() - hs_start).count();
    std::printf("  handshake: child attached to ch1 and ready in %.2f ms\n", hs_ms);
    std::fflush(stdout);

    // 背压时 L1 顺手排空 L3：否则"ch1 满等 L2、ch2 满等 L3、L3 等 L1 这一拍"会互锁。
    producer->SetDrainHook([consumer_ptr]() { consumer_ptr->Drain(); });
    producer->SetControlBlock(ctl);

    keel::Executor executor;
    executor.Add(std::move(producer), "L1.producer");
    executor.Add(std::move(consumer), "L3.consumer");

    const auto started = keel::Clock::now();
    const bool ran = executor.Run(kRateHz, std::chrono::milliseconds(kSeconds * 1000));
    const double elapsed_s = std::chrono::duration<double>(keel::Clock::now() - started).count();

    // 收尾①：发停止帧。执行器已经停了，背压只能靠 drain hook 自己解开。
    const bool stop_sent = producer_ptr->PublishStop();

    // 收尾②：等子进程退出，期间必须继续排空 ch2，否则子进程可能卡在满环里出不来。
    int child_code = 0;
    const auto stop_deadline = keel::Clock::now() + kStopWaitTimeout;
    while (keel::Clock::now() < stop_deadline) {
        consumer_ptr->Drain();
        if (child.Poll())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (!child.exited()) {
        child.Kill();  // 子进程没响应停止帧：强制收尸，别留孤儿
    }
    child_code = child.exit_code();
    consumer_ptr->Drain();  // 子进程退出后再抽干一次，端到端计数才完整

    // 子进程退出后再读控制块：exit_code 是 release 写、这里 acquire 读，
    // 之后看到的其它字段一定也是子进程最终的值。
    const uint64_t l2_exit = ctl->exit_code.load(std::memory_order_acquire);
    const uint64_t l2_steps = ctl->steps.load(std::memory_order_relaxed);
    const uint64_t l2_received = ctl->received.load(std::memory_order_relaxed);
    const uint64_t l2_forwarded = ctl->forwarded.load(std::memory_order_relaxed);
    const uint64_t l2_dropped = ctl->dropped.load(std::memory_order_relaxed);
    const uint64_t l2_retries = ctl->retries.load(std::memory_order_relaxed);
    const uint64_t l2_gaps = ctl->gaps.load(std::memory_order_relaxed);
    const uint64_t l2_errors = ctl->errors.load(std::memory_order_relaxed);
    const uint64_t l2_stop_seen = ctl->stop_seen.load(std::memory_order_relaxed);

    std::printf("\n--- executor stats (parent, %.1f ms wall clock) ---\n", elapsed_s * 1000.0);
    executor.PrintStats();

    std::printf("\n--- per stage ---\n");
    std::printf(
        "L1 producer : produced=%llu published_steps=%llu retries=%llu stalled=%llu "
        "lost_peer=%llu subscribers=%llu (0 = child already gone)\n",
        U(producer_ptr->produced()), U(producer_ptr->parent_steps()), U(producer_ptr->retries()),
        U(producer_ptr->stalled()), U(producer_ptr->lost_peer()), U(producer_ptr->subscribers()));
    std::printf(
        "L2 relay    : (child pid %llu, exit %llu) steps=%llu received=%llu forwarded=%llu "
        "retries=%llu\n",
        U(static_cast<uint64_t>(child.pid())), U(static_cast<uint64_t>(child_code)), U(l2_steps),
        U(l2_received), U(l2_forwarded), U(l2_retries));
    std::printf("              gaps=%llu errors=%llu dropped=%llu stop_seen=%llu\n", U(l2_gaps),
                U(l2_errors), U(l2_dropped), U(l2_stop_seen));
    std::printf("L3 consumer : received=%llu steps=%llu last_seq=%llu\n",
                U(consumer_ptr->received()), U(consumer_ptr->steps()), U(consumer_ptr->last_seq()));
    std::printf(
        "              gaps=%llu seq_mismatch=%llu payload_mismatch=%llu "
        "value_mismatch=%llu read_errors=%llu\n",
        U(consumer_ptr->gaps()), U(consumer_ptr->seq_mismatch()),
        U(consumer_ptr->payload_mismatch()), U(consumer_ptr->value_mismatch()),
        U(consumer_ptr->read_errors()));

    const uint64_t produced = producer_ptr->produced();
    const uint64_t consumed = consumer_ptr->received();
    const uint64_t lost = produced >= consumed ? produced - consumed : 0;
    std::printf("\n--- end to end ---\n");
    std::printf("produced=%llu consumed=%llu lost=%llu last_seq=%llu\n", U(produced), U(consumed),
                U(lost), U(consumer_ptr->last_seq()));
    std::printf("child exit code: %llu  stop frame sent: %s\n",
                U(static_cast<uint64_t>(child_code)), stop_sent ? "yes" : "no");
    if (elapsed_s > 0.0) {
        std::printf("effective rate: %.1f frames/s over %.3f s\n",
                    static_cast<double>(produced) / elapsed_s, elapsed_s);
    }

    const std::vector<keel::ComponentStats>& stats = executor.stats();
    bool ok = true;
    ok = ok && ran;
    ok = ok && stop_sent;
    ok = ok && stats.size() == 2;
    ok = ok && produced >= kMinFrames;
    ok = ok && stats[0].steps == produced;  // L1 每拍恰发一帧（环满只重试，不跳过）
    ok = ok && producer_ptr->retries() == 0;
    ok = ok && producer_ptr->stalled() == 0;
    ok = ok && producer_ptr->lost_peer() == 0;
    // 子进程侧：读到多少就转发多少，子进程自己也认为 OK。
    ok = ok && child_code == 0;
    ok = ok && l2_exit == 0;
    ok = ok && l2_stop_seen == 1;
    ok = ok && l2_received == produced;
    ok = ok && l2_forwarded == consumed;
    ok = ok && l2_dropped == 0 && l2_gaps == 0 && l2_errors == 0 && l2_retries == 0;
    // 端到端：一帧不丢、序号连续、载荷逐字节一致。
    ok = ok && consumed == produced && lost == 0;
    ok = ok && consumer_ptr->last_seq() + 1 == produced;
    ok = ok && consumer_ptr->gaps() == 0 && consumer_ptr->seq_mismatch() == 0;
    ok = ok && consumer_ptr->payload_mismatch() == 0 && consumer_ptr->value_mismatch() == 0;
    ok = ok && consumer_ptr->read_errors() == 0;
    return ParentReport{owned, ok};
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1) {
        if (std::strcmp(argv[1], "--child") == 0)
            return RunChild();
        std::printf("usage: %s [--child]\n", argv[0]);
        return 2;
    }

    const ParentReport report = RunParent();

    // 走到这里所有 Publisher/Subscriber 都已析构：段应该已经被回收。
    // 这是"不残留"的实证——探针还能 Open 到，就说明有对象没释放。
    // 只有本次运行真的建过段才验证：否则那些段是别的进程的，不该算在本进程头上。
    std::printf("\n--- cleanup ---\n");
    bool released = true;
    if (report.owned) {
        const keel::ChannelOptions raw = RawOptions();
        const keel::ChannelOptions doubled = DoubledOptions();
        const size_t bytes = keel::dp::Ring::RequiredBytes(kDepth, sizeof(Frame), kMaxSubscribers);
        const bool raw_released = SegmentReleased(keel::detail::SegmentName(raw.name), bytes);
        const bool doubled_released =
            SegmentReleased(keel::detail::SegmentName(doubled.name), bytes);
        const bool status_released = SegmentReleased(StatusName(), kControlBytes);
        std::printf("segments released: ch1=%s ch2=%s status=%s\n", raw_released ? "yes" : "NO",
                    doubled_released ? "yes" : "NO", status_released ? "yes" : "NO");
        released = raw_released && doubled_released && status_released;
    } else {
        std::printf("segments released: n/a (this run never created any)\n");
    }

    const bool ok = report.ok && released;
    std::printf("\nRESULT: %s\n",
                ok ? "OK (lossless across two processes, contiguous, payload verified)"
                   : "FAILED (see counters above)");
    return ok ? 0 : 1;
}
