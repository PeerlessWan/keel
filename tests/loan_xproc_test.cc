// 跨进程 Loan（发布侧零拷贝）测试。
//
// 这是 docs/26-loan.md 里"跨进程未测"缺口的补测。五个用例：
//   [1] 基本回路：子进程 LoanSlot -> 写 -> Commit，父进程 Borrow 读 1000 帧
//   [2] 半写窗口：子进程先写前半、sleep 100 µs、再写后半；父进程并发读 10 万次
//   [3] SIGKILL：子进程持 Loan 时被杀，父进程观察槽位/序号并接管
//   [4] 正常退出未 Commit：Loan 析构 Discard，父进程继续用同一个环
//   [5] 两个写进程抢同一个环：只有一个 Publisher::Create 成功
//
// 进程模型（每个用例都一样）：
//   父进程：建控制段（普通 /dev/shm 段，存握手与诊断计数）-> fork
//   子进程：execl("/proc/self/exe", ...)；控制段、通道段都只靠**名字**重新 Open。
// 父子进程不共享任何映射：execl 丢掉 fork 继承的地址空间，这正是要验证的
// "跨进程只依赖段名与布局参数"。
//
// 失败定位：CHECK 打印用例名 + 文件行 + 条件；帧级失败额外带 seq / 状态。

#include "keel/channel.h"
#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

namespace {

using keel::ChannelOptions;
using keel::Delivery;
using keel::Publisher;
using keel::RecoveryPolicy;
using keel::Subscriber;
using keel::dp::LoanStatus;
using keel::dp::ReadStatus;

// ------------------------------------------------------------------ 规格

constexpr size_t kPayloadBytes = 4096;  // 4 KB：拷贝窗口够长，能撞上覆盖
constexpr size_t kWords = kPayloadBytes / sizeof(uint64_t);
constexpr size_t kHalfWords = kWords / 2;
constexpr size_t kHalfBytes = kPayloadBytes / 2;

constexpr uint64_t kBasicFrames = 1000;
constexpr uint64_t kHalfReads = 100000;

constexpr size_t kBasicDepth = 64;
constexpr size_t kHalfDepth = 8;
constexpr size_t kChaseDepth = 8;  // kill / discard / race 共用
constexpr size_t kMaxSubscribers = 4;
constexpr uint64_t kLeaseTimeoutNs = 5ull * 1000 * 1000 * 1000;

constexpr uint64_t kCtlMagic = 0x4B45454C58505243ull;  // "KEELXPRC"
constexpr int kHandshakeTimeoutMs = 15000;
constexpr int kChildTimeoutMs = 60000;

// ------------------------------------------------------------------ 断言

int g_checks = 0;
int g_failures = 0;
const char* g_case = "init";

void CheckImpl(bool ok, const char* file, int line, const char* expr, const char* fmt, ...)
    __attribute__((format(printf, 5, 6)));

void CheckImpl(bool ok, const char* file, int line, const char* expr, const char* fmt, ...) {
    ++g_checks;
    if (ok)
        return;
    ++g_failures;
    char detail[512];
    detail[0] = '\0';
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(detail, sizeof detail, fmt, ap);
    va_end(ap);
    if (detail[0] != '\0')
        std::printf("  FAIL [%s] %s:%d  %s  (%s)\n", g_case, file, line, expr, detail);
    else
        std::printf("  FAIL [%s] %s:%d  %s\n", g_case, file, line, expr);
}

#define CHECK(cond) CheckImpl((cond), __FILE__, __LINE__, #cond, "%s", "")
#define CHECKF(cond, ...) CheckImpl((cond), __FILE__, __LINE__, #cond, __VA_ARGS__)

unsigned long long U(uint64_t v) {
    return static_cast<unsigned long long>(v);
}

const char* StatusName(ReadStatus st) {
    switch (st) {
        case ReadStatus::kOk:
            return "kOk";
        case ReadStatus::kEmpty:
            return "kEmpty";
        case ReadStatus::kTooSmall:
            return "kTooSmall";
        case ReadStatus::kTorn:
            return "kTorn";
        case ReadStatus::kCorrupt:
            return "kCorrupt";
        case ReadStatus::kNotInitialized:
            return "kNotInitialized";
        case ReadStatus::kPoisoned:
            return "kPoisoned";
    }
    return "?";
}

const char* LoanName(LoanStatus st) {
    switch (st) {
        case LoanStatus::kOk:
            return "kOk";
        case LoanStatus::kBusy:
            return "kBusy";
        case LoanStatus::kPayloadTooLarge:
            return "kPayloadTooLarge";
        case LoanStatus::kFull:
            return "kFull";
        case LoanStatus::kNotInitialized:
            return "kNotInitialized";
        case LoanStatus::kStale:
            return "kStale";
        case LoanStatus::kOwnerGone:
            return "kOwnerGone";
        case LoanStatus::kInvalidArgument:
            return "kInvalidArgument";
    }
    return "?";
}

// ------------------------------------------------------------------ 帧

/// 一帧的全部 64 位字都等于同一个值。半写测试里先写前半、再写后半：
/// 只要读者成功返回，所有字就必须相等——第一半新值 + 第二半旧值会立刻露馅。
struct Frame {
    uint64_t words[kWords];
};
static_assert(sizeof(Frame) == kPayloadBytes, "frame must fill the slot exactly");

void FillFrame(Frame* f, uint64_t value) {
    for (size_t i = 0; i < kWords; ++i)
        f->words[i] = value;
}

void FillFrameRange(Frame* f, size_t begin, size_t count, uint64_t value) {
    for (size_t i = begin; i < begin + count; ++i)
        f->words[i] = value;
}

bool FrameMatches(const Frame& f, uint64_t value, size_t* bad_word) {
    for (size_t i = 0; i < kWords; ++i) {
        if (f.words[i] != value) {
            if (bad_word != nullptr)
                *bad_word = i;
            return false;
        }
    }
    return true;
}

// ------------------------------------------------------------------ 控制段

struct alignas(64) Control {
    std::atomic<uint64_t> magic;             // 最后写，表示控制段已初始化
    std::atomic<uint64_t> publisher_ready;   // 子进程已建好 Publisher
    std::atomic<uint64_t> subscriber_ready;  // 父进程已挂好 Subscriber
    std::atomic<uint64_t> half_written;      // 子进程正在半写窗口里的帧值（0=无）
    std::atomic<uint64_t> published;         // 子进程已 Commit 的帧数
    std::atomic<uint64_t> discarded;         // 子进程已 Discard 的 loan 笔数
    std::atomic<uint64_t> stop;              // 父进程让子进程收工
    std::atomic<uint64_t> child_ready;       // race 用例：子进程到达起跑线
    std::atomic<uint64_t> go;                // race 用例：同时起跑
    std::atomic<uint64_t> role_done;         // race 用例：两方都已尝试过 Create
    std::atomic<uint64_t> created[2];        // race 用例：[0]=父 [1]=子 的 Create 结果
    std::atomic<uint64_t> child_error;       // 子进程自检失败码
    std::atomic<uint64_t> child_pid;
};
static_assert(std::atomic<uint64_t>::is_always_lock_free,
              "control block crosses process boundary; atomics must be lock-free");

void ResetControl(Control* c) {
    c->magic.store(0, std::memory_order_relaxed);
    c->publisher_ready.store(0, std::memory_order_relaxed);
    c->subscriber_ready.store(0, std::memory_order_relaxed);
    c->half_written.store(0, std::memory_order_relaxed);
    c->published.store(0, std::memory_order_relaxed);
    c->discarded.store(0, std::memory_order_relaxed);
    c->stop.store(0, std::memory_order_relaxed);
    c->child_ready.store(0, std::memory_order_relaxed);
    c->go.store(0, std::memory_order_relaxed);
    c->role_done.store(0, std::memory_order_relaxed);
    c->created[0].store(0, std::memory_order_relaxed);
    c->created[1].store(0, std::memory_order_relaxed);
    c->child_error.store(0, std::memory_order_relaxed);
    c->child_pid.store(0, std::memory_order_relaxed);
    c->magic.store(kCtlMagic, std::memory_order_release);
}

// ------------------------------------------------------------------ 命名

std::string RunId() {
    // 带上 xproc 套件的运行标签：本测试的所有段名都由 RunId() 派生，
    // 标签进 RunId 就等于进了全部名字（也让下面的残留自查只认自己）。
    return std::to_string(static_cast<long long>(::getpid())) + XprocTagSuffix();
}

std::string ChannelFor(const char* tag) {
    return "loanx." + RunId() + "." + tag;
}

std::string ControlFor(const char* tag) {
    return "keel.loanxctl." + RunId() + "." + tag;
}

std::string SegmentFor(const std::string& channel) {
    return keel::detail::SegmentName(channel);
}

size_t RingBytes(size_t depth) {
    // channel 层建段时会把 `max_subscribers` 再加两个调试读者名额
    // （`dp::WithDebugReaders`）。这里量段长、算 layout 都必须走同一个
    // 换算，否则 off_marks 会偏移两个 reader stride（8 KB），读到的
    // 不是 marks 而是 payload 区——表现出来就是"每次读 mark 都是 0x0"。
    return keel::dp::Ring::RequiredBytes(depth, kPayloadBytes,
                                         keel::dp::WithDebugReaders(kMaxSubscribers));
}

ChannelOptions MakeOptions(const std::string& name, size_t depth, Delivery delivery) {
    ChannelOptions o;
    o.name = name;
    o.payload_bytes = kPayloadBytes;
    o.depth = depth;
    o.max_subscribers = kMaxSubscribers;
    o.delivery = delivery;
    o.lease_timeout_ns = kLeaseTimeoutNs;
    return o;
}

// ------------------------------------------------------------------ 等待 / 打开

bool WaitFlag(const std::atomic<uint64_t>& flag, uint64_t want, class Child* child,
              const char* what, int timeout_ms = kHandshakeTimeoutMs);

bool WaitChildFlag(const std::atomic<uint64_t>& flag, uint64_t want, const char* what,
                   int timeout_ms = kHandshakeTimeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (flag.load(std::memory_order_acquire) < want) {
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("  [%s] child timeout waiting for %s\n", g_case, what);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    return true;
}

std::optional<keel::pal::ShmSegment> OpenControl(const std::string& name) {
    for (int i = 0; i < kHandshakeTimeoutMs; ++i) {
        auto seg = keel::pal::ShmSegment::Open(name, sizeof(Control));
        if (seg.has_value())
            return seg;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return std::nullopt;
}

// ------------------------------------------------------------------ 子进程

class Child {
public:
    Child() = default;
    ~Child() {
        if (!exited_ && pid_ > 0)
            KillAndReap(nullptr);
    }
    Child(const Child&) = delete;
    Child& operator=(const Child&) = delete;

    bool Start(const char* mode, const std::string& channel, const std::string& ctl_name) {
        pid_ = ::fork();
        if (pid_ < 0)
            return false;
        if (pid_ == 0) {
            // /proc/self/exe 是 Linux 上唯一可靠的自身路径；execl 不搜索 PATH。
            ::execl("/proc/self/exe", "/proc/self/exe", "--child", mode, channel.c_str(),
                    ctl_name.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);  // exec 失败：127 与正常退出/信号区分
        }
        return true;
    }

    /// 非阻塞轮询。已退出返回 true 并写 code。
    bool Poll(int* code) {
        if (exited_) {
            if (code != nullptr)
                *code = code_;
            return true;
        }
        if (pid_ <= 0)
            return false;
        int status = 0;
        const pid_t r = ::waitpid(pid_, &status, WNOHANG);
        if (r == 0)
            return false;
        if (r < 0)
            return false;
        code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        exited_ = true;
        if (code != nullptr)
            *code = code_;
        return true;
    }

    bool Wait(int* code, int timeout_ms = kChildTimeoutMs) {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        for (;;) {
            if (Poll(code))
                return true;
            if (std::chrono::steady_clock::now() >= deadline) {
                std::printf("  [%s] child pid=%ld did not exit in %d ms; killing\n", g_case,
                            static_cast<long>(pid_), timeout_ms);
                KillAndReap(code);
                return false;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    bool KillAndReap(int* code) {
        if (exited_) {
            if (code != nullptr)
                *code = code_;
            return true;
        }
        if (pid_ > 0)
            ::kill(pid_, SIGKILL);
        int status = 0;
        const pid_t r = ::waitpid(pid_, &status, 0);
        if (r < 0)
            return false;
        code_ = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
        exited_ = true;
        if (code != nullptr)
            *code = code_;
        return true;
    }

    pid_t pid() const { return pid_; }
    bool exited() const { return exited_; }

private:
    pid_t pid_ = -1;
    bool exited_ = false;
    int code_ = -1;
};

bool WaitFlag(const std::atomic<uint64_t>& flag, uint64_t want, Child* child, const char* what,
              int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (flag.load(std::memory_order_acquire) >= want)
            return true;
        if (child != nullptr) {
            int code = 0;
            if (child->Poll(&code)) {
                std::printf("  [%s] child exited (%d) while waiting for %s\n", g_case, code, what);
                return false;
            }
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("  [%s] timeout waiting for %s\n", g_case, what);
            return false;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
}

std::optional<Subscriber> OpenSubscriberRetry(const ChannelOptions& opts, Child& child) {
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(kHandshakeTimeoutMs);
    for (;;) {
        auto sub = Subscriber::Open(opts);
        if (sub.has_value())
            return sub;
        int code = 0;
        if (child.Poll(&code)) {
            std::printf("  [%s] child exited (%d) before channel '%s' appeared\n", g_case, code,
                        opts.name.c_str());
            return std::nullopt;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("  [%s] timeout opening channel '%s'\n", g_case, opts.name.c_str());
            return std::nullopt;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

std::optional<keel::pal::ShmSegment> CreateControl(const std::string& name, Control** out) {
    auto seg = keel::pal::ShmSegment::Create(name, sizeof(Control));
    if (!seg.has_value())
        return std::nullopt;
    auto* ctl = new (seg->data()) Control;
    ResetControl(ctl);
    *out = ctl;
    return seg;
}

void CheckSegmentGone(const std::string& segment_name, size_t bytes) {
    auto seg = keel::pal::ShmSegment::Open(segment_name, bytes);
    CHECKF(!seg.has_value(), "segment '%s' still exists", segment_name.c_str());
}

/// /proc/<pid>/stat 的进程状态（'R'/'S'/'Z'...）；读不到返回 '\0'。
char ProcState(pid_t pid) {
    char path[64];
    std::snprintf(path, sizeof path, "/proc/%ld/stat", static_cast<long>(pid));
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return '\0';
    char buf[512];
    const ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    if (n <= 0)
        return '\0';
    buf[n] = '\0';
    const char* close_paren = std::strrchr(buf, ')');
    if (close_paren == nullptr)
        return '\0';
    const char* state = close_paren + 1;
    while (*state == ' ')
        ++state;
    return *state;
}

bool WaitZombie(pid_t pid, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        const char state = ProcState(pid);
        if (state == 'Z' || state == '\0')
            return true;  // '\0'：/proc 条目已经不在，同样不可能再写段
        if (std::chrono::steady_clock::now() >= deadline)
            return false;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

// ------------------------------------------------------------------ 子进程用例

/// 等一个 loan 槽位。kFull 是 kQueue 的正常背压，重试；其余状态直接返回。
LoanStatus WaitLoan(Publisher* pub, Publisher::Loan* loan, uint64_t frame) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        const LoanStatus st = pub->LoanSlotEx(kPayloadBytes, loan);
        if (st == LoanStatus::kOk)
            return st;
        if (st != LoanStatus::kFull)
            return st;
        if (std::chrono::steady_clock::now() >= deadline) {
            std::printf("[child] frame %llu: still kFull after 30 s\n", U(frame));
            return st;
        }
        std::this_thread::yield();
    }
}

int ChildBasic(const std::string& channel, Control* ctl) {
    const ChannelOptions opts = MakeOptions(channel, kBasicDepth, Delivery::kQueue);
    auto pub = Publisher::Create(opts);
    if (!pub.has_value())
        return 10;
    ctl->publisher_ready.store(1, std::memory_order_release);
    if (!WaitChildFlag(ctl->subscriber_ready, 1, "subscriber_ready"))
        return 11;

    Frame frame;
    for (uint64_t i = 0; i < kBasicFrames; ++i) {
        Publisher::Loan loan;
        const LoanStatus st = WaitLoan(&*pub, &loan, i);
        if (st != LoanStatus::kOk) {
            std::printf("[child] frame %llu: LoanSlotEx -> %s\n", U(i), LoanName(st));
            return 12;
        }
        FillFrame(&frame, i);
        std::memcpy(loan.data, &frame, sizeof frame);
        if (pub->CommitEx(loan) != LoanStatus::kOk)
            return 13;
        ctl->published.store(i + 1, std::memory_order_release);
    }
    return 0;
}

int ChildHalfWrite(const std::string& channel, Control* ctl) {
    const ChannelOptions opts = MakeOptions(channel, kHalfDepth, Delivery::kLatest);
    auto pub = Publisher::Create(opts);
    if (!pub.has_value())
        return 20;
    ctl->publisher_ready.store(1, std::memory_order_release);
    if (!WaitChildFlag(ctl->subscriber_ready, 1, "subscriber_ready"))
        return 21;

    Frame frame;
    {
        Publisher::Loan base;
        if (pub->LoanSlotEx(kPayloadBytes, &base) != LoanStatus::kOk)
            return 22;
        FillFrame(&frame, 0);
        std::memcpy(base.data, &frame, sizeof frame);
        if (!pub->Commit(base))
            return 22;
        ctl->published.store(1, std::memory_order_release);
    }

    for (uint64_t value = 1; ctl->stop.load(std::memory_order_acquire) == 0; ++value) {
        Publisher::Loan loan;
        const LoanStatus st = pub->LoanSlotEx(kPayloadBytes, &loan);
        if (st != LoanStatus::kOk) {
            std::printf("[child] half-write frame %llu: LoanSlotEx -> %s\n", U(value),
                        LoanName(st));
            return 23;
        }
        // 前半：新值；后半仍是上一帧的旧值。中间停 100 µs。
        FillFrameRange(&frame, 0, kHalfWords, value);
        std::memcpy(loan.data, &frame.words[0], kHalfBytes);
        ctl->half_written.store(value, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        FillFrameRange(&frame, kHalfWords, kHalfWords, value);
        std::memcpy(loan.data + kHalfBytes, &frame.words[kHalfWords], kHalfBytes);
        if (!pub->Commit(loan))
            return 24;
        ctl->published.store(value + 1, std::memory_order_release);
    }
    return 0;
}

int ChildKill(const std::string& channel, Control* ctl) {
    const ChannelOptions opts = MakeOptions(channel, kChaseDepth, Delivery::kQueue);
    auto pub = Publisher::Create(opts);
    if (!pub.has_value())
        return 30;
    ctl->publisher_ready.store(1, std::memory_order_release);
    if (!WaitChildFlag(ctl->subscriber_ready, 1, "subscriber_ready"))
        return 31;

    Frame frame;
    {
        Publisher::Loan base;
        if (pub->LoanSlotEx(kPayloadBytes, &base) != LoanStatus::kOk)
            return 32;
        FillFrame(&frame, 0);
        std::memcpy(base.data, &frame, sizeof frame);
        if (!pub->Commit(base))
            return 32;
        ctl->published.store(1, std::memory_order_release);
    }

    // 第二帧：拿到 loan 后只写前半，然后等 SIGKILL——不 Commit，也不析构。
    Publisher::Loan held;
    if (pub->LoanSlotEx(kPayloadBytes, &held) != LoanStatus::kOk)
        return 33;
    FillFrameRange(&frame, 0, kHalfWords, 0xDEADBEEFCAFEBABEull);
    std::memcpy(held.data, &frame.words[0], kHalfBytes);
    ctl->half_written.store(1, std::memory_order_release);
    std::printf("[child] pid=%ld holds loan seq=%llu (half written), waiting for SIGKILL\n",
                static_cast<long>(::getpid()), U(held.seq()));
    std::fflush(stdout);

    for (int i = 0; i < 30000; ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return 99;  // 父进程没来杀我
}

int ChildDiscard(const std::string& channel, Control* ctl) {
    const ChannelOptions opts = MakeOptions(channel, kChaseDepth, Delivery::kQueue);
    auto pub = Publisher::Create(opts);
    if (!pub.has_value())
        return 40;
    ctl->publisher_ready.store(1, std::memory_order_release);
    if (!WaitChildFlag(ctl->subscriber_ready, 1, "subscriber_ready"))
        return 41;

    Frame frame;
    {
        Publisher::Loan base;
        if (pub->LoanSlotEx(kPayloadBytes, &base) != LoanStatus::kOk)
            return 42;
        FillFrame(&frame, 0);
        std::memcpy(base.data, &frame, sizeof frame);
        if (!pub->Commit(base))
            return 42;
        ctl->published.store(1, std::memory_order_release);
    }

    {
        Publisher::Loan loan;
        if (pub->LoanSlotEx(kPayloadBytes, &loan) != LoanStatus::kOk)
            return 43;
        FillFrameRange(&frame, 0, kHalfWords, 0xDEADBEEFCAFEBABEull);
        std::memcpy(loan.data, &frame.words[0], kHalfBytes);
        ctl->half_written.store(1, std::memory_order_release);
        std::this_thread::sleep_for(std::chrono::microseconds(100));
        // 离开作用域：Loan 析构 -> Abandon -> DiscardLoan。不 Commit。
    }
    ctl->discarded.store(1, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));  // 父进程观察"不可见"

    // Discard 之后槽位必须能复用：再借同一个 seq（1），写完整帧并提交。
    Publisher::Loan second;
    const LoanStatus st = pub->LoanSlotEx(kPayloadBytes, &second);
    if (st != LoanStatus::kOk) {
        std::printf("[child] after Discard: LoanSlotEx -> %s (slot not reclaimed)\n", LoanName(st));
        return 44;
    }
    FillFrame(&frame, 1);
    std::memcpy(second.data, &frame, sizeof frame);
    if (!pub->Commit(second))
        return 45;
    ctl->published.store(2, std::memory_order_release);
    return 0;
}

int ChildRace(const std::string& channel, Control* ctl) {
    const ChannelOptions opts = MakeOptions(channel, kChaseDepth, Delivery::kQueue);
    ctl->child_ready.store(1, std::memory_order_release);
    if (!WaitChildFlag(ctl->go, 1, "race go"))
        return 50;

    auto pub = Publisher::Create(opts);
    ctl->created[1].store(pub.has_value() ? 1 : 0, std::memory_order_release);
    ctl->role_done.fetch_add(1, std::memory_order_release);

    // 赢的一方要一直持有 Publisher 到对方也尝试过 Create，否则段名先被
    // unlink，输的一方会误以为可以新建一个（测试就失去意义了）。
    if (!WaitChildFlag(ctl->role_done, 2, "both writers done"))
        return 51;
    return 0;
}

int RunChild(const std::string& mode, const std::string& channel, const std::string& ctl_name) {
    g_case = mode.c_str();  // 子进程的失败信息也带用例名
    auto ctl_seg = OpenControl(ctl_name);
    if (!ctl_seg.has_value()) {
        std::printf("[child] cannot open control segment '%s'\n", ctl_name.c_str());
        return 2;
    }
    auto* ctl = static_cast<Control*>(ctl_seg->data());
    if (ctl->magic.load(std::memory_order_acquire) != kCtlMagic) {
        std::printf("[child] control segment '%s' is not initialized\n", ctl_name.c_str());
        return 2;
    }
    ctl->child_pid.store(keel::pal::CurrentProcessId(), std::memory_order_release);

    int rc = 1;
    if (mode == "basic")
        rc = ChildBasic(channel, ctl);
    else if (mode == "half")
        rc = ChildHalfWrite(channel, ctl);
    else if (mode == "kill")
        rc = ChildKill(channel, ctl);
    else if (mode == "discard")
        rc = ChildDiscard(channel, ctl);
    else if (mode == "race")
        rc = ChildRace(channel, ctl);
    else
        std::printf("[child] unknown mode '%s'\n", mode.c_str());

    if (rc != 0)
        ctl->child_error.store(static_cast<uint64_t>(rc), std::memory_order_release);
    return rc;
}

// ------------------------------------------------------------------ 父进程用例

/// 等父进程的 Subscriber 能读到下一帧（Borrow 版）。
bool BorrowWait(Subscriber* sub, Frame* out, uint64_t* seq, const char* what) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    for (;;) {
        const void* p = nullptr;
        size_t len = 0;
        const ReadStatus st = sub->Borrow(&p, &len, seq);
        if (st == ReadStatus::kOk) {
            if (len != kPayloadBytes) {
                CHECKF(false, "%s: Borrow len=%zu", what, len);
                return false;
            }
            std::memcpy(out, p, kPayloadBytes);
            sub->Release();
            return true;
        }
        if (st != ReadStatus::kEmpty) {
            CHECKF(false, "%s: Borrow -> %s", what, StatusName(st));
            return false;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            CHECKF(false, "%s: timeout waiting for a frame", what);
            return false;
        }
        std::this_thread::yield();
    }
}

/// [1] 基本跨进程回路：1000 帧零丢失、零撕裂。
void TestBasic() {
    g_case = "basic";
    std::printf("[1] 跨进程基本回路：子进程 LoanSlot -> 写 -> Commit，父进程 Borrow 1000 帧\n");
    const std::string channel = ChannelFor("basic");
    const std::string ctl_name = ControlFor("basic");
    const ChannelOptions opts = MakeOptions(channel, kBasicDepth, Delivery::kQueue);
    const size_t bytes = RingBytes(kBasicDepth);

    Control* ctl = nullptr;
    auto ctl_seg = CreateControl(ctl_name, &ctl);
    if (!ctl_seg.has_value()) {
        CHECKF(false, "cannot create control segment '%s'", ctl_name.c_str());
        return;
    }

    Child child;
    if (!child.Start("basic", channel, ctl_name)) {
        CHECK(false);
        return;
    }
    if (!WaitFlag(ctl->publisher_ready, 1, &child, "publisher_ready")) {
        child.KillAndReap(nullptr);
        return;
    }
    auto sub = OpenSubscriberRetry(opts, child);
    if (!sub.has_value()) {
        CHECK(false);
        child.KillAndReap(nullptr);
        return;
    }
    ctl->subscriber_ready.store(1, std::memory_order_release);

    uint64_t expected = 0;
    uint64_t empty = 0;
    uint64_t torn = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
    while (expected < kBasicFrames) {
        const void* p = nullptr;
        size_t len = 0;
        uint64_t seq = 0;
        const ReadStatus st = sub->Borrow(&p, &len, &seq);
        if (st == ReadStatus::kOk) {
            Frame frame;
            if (len != kPayloadBytes) {
                CHECKF(false, "frame %llu: Borrow len=%zu", U(expected), len);
                break;
            }
            std::memcpy(&frame, p, kPayloadBytes);
            sub->Release();
            if (seq != expected) {
                CHECKF(false, "frame %llu: seq=%llu (out of order)", U(expected), U(seq));
                break;
            }
            size_t bad_word = 0;
            if (!FrameMatches(frame, seq, &bad_word)) {
                CHECKF(false, "frame %llu: payload torn at word %zu (got 0x%llx)", U(expected),
                       bad_word, U(frame.words[bad_word]));
                break;
            }
            ++expected;
        } else if (st == ReadStatus::kEmpty) {
            ++empty;
            std::this_thread::yield();
        } else if (st == ReadStatus::kTorn) {
            ++torn;
            CHECKF(false, "frame %llu: kQueue channel returned kTorn", U(expected));
            break;
        } else {
            CHECKF(false, "frame %llu: Borrow -> %s", U(expected), StatusName(st));
            break;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            CHECKF(false, "timeout at frame %llu", U(expected));
            break;
        }
    }
    CHECKF(expected == kBasicFrames, "read=%llu/%llu", U(expected), U(kBasicFrames));
    CHECKF(torn == 0, "torn=%llu", U(torn));

    int code = -1;
    CHECKF(child.Wait(&code), "child did not exit");
    CHECKF(code == 0, "child exit=%d", code);
    CHECKF(ctl->published.load(std::memory_order_acquire) == kBasicFrames, "child published=%llu",
           U(ctl->published.load(std::memory_order_acquire)));
    CHECKF(ctl->child_error.load(std::memory_order_acquire) == 0, "child_error=%llu",
           U(ctl->child_error.load(std::memory_order_acquire)));

    // 子进程正常退出时 Publisher 析构已经 unlink 段名；父进程的映射仍然有效。
    CheckSegmentGone(SegmentFor(channel), bytes);
    sub.reset();
    ctl_seg.reset();
    CheckSegmentGone(ctl_name, sizeof(Control));
    std::printf("      frames=%llu empty_polls=%llu torn=%llu child_exit=%d\n", U(expected),
                U(empty), U(torn), code);
}

/// [2] 半写窗口：子进程分两次写，中间停 100 µs；父进程并发读 10 万次。
void TestHalfWrite() {
    g_case = "half";
    std::printf("[2] 半写窗口：先写前半 -> sleep 100 us -> 写后半；父进程并发读 10 万次\n");
    const std::string channel = ChannelFor("half");
    const std::string ctl_name = ControlFor("half");
    const ChannelOptions opts = MakeOptions(channel, kHalfDepth, Delivery::kLatest);
    const size_t bytes = RingBytes(kHalfDepth);

    Control* ctl = nullptr;
    auto ctl_seg = CreateControl(ctl_name, &ctl);
    if (!ctl_seg.has_value()) {
        CHECKF(false, "cannot create control segment '%s'", ctl_name.c_str());
        return;
    }

    Child child;
    if (!child.Start("half", channel, ctl_name)) {
        CHECK(false);
        return;
    }
    if (!WaitFlag(ctl->publisher_ready, 1, &child, "publisher_ready")) {
        child.KillAndReap(nullptr);
        return;
    }
    auto sub = OpenSubscriberRetry(opts, child);
    if (!sub.has_value()) {
        CHECK(false);
        child.KillAndReap(nullptr);
        return;
    }
    ctl->subscriber_ready.store(1, std::memory_order_release);

    // 先读基线帧 seq=0。
    Frame out;
    uint64_t base_seq = 0;
    bool got_base = false;
    {
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(kHandshakeTimeoutMs);
        for (;;) {
            const ReadStatus st = sub->ReadLatest(&out, sizeof out, &base_seq);
            if (st == ReadStatus::kOk) {
                got_base = true;
                break;
            }
            if (st != ReadStatus::kEmpty) {
                CHECKF(false, "base frame: ReadLatest -> %s", StatusName(st));
                break;
            }
            if (std::chrono::steady_clock::now() >= deadline) {
                CHECKF(false, "timeout waiting for base frame");
                break;
            }
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
    CHECK(got_base);
    if (got_base) {
        size_t bad_word = 0;
        // 基线帧不一定是 seq=0：子进程被 subscriber_ready 放行后，可能在本进程
        // 拿到 CPU 之前就已经提交了若干帧。满载（8 个 yes）下实测读到 seq=7——
        // "父进程一定跑在子进程前面"取决于调度，不是数据面的性质，断言它只会
        // 让用例在高负载下假失败（scripts/xproc.sh 的 cpu/taskset 环境就是干
        // 这个的）。这里要验证的是"读到的基线帧完整且自洽"；半写窗口的完整性
        // 由下面的 10 万次读 + 故意落后的读者覆盖。
        CHECKF(FrameMatches(out, base_seq, &bad_word), "base frame seq=%llu bad_word=%zu",
               U(base_seq), bad_word);
    }

    if (!WaitFlag(ctl->half_written, 1, &child, "first half-write")) {
        child.KillAndReap(nullptr);
        return;
    }
    // 直接看一眼段里的写标记：证明这个窗口真的存在（不断言，只记录）。
    const uint64_t first_window = ctl->half_written.load(std::memory_order_acquire);
    {
        auto raw = keel::pal::ShmSegment::Open(SegmentFor(channel), bytes);
        if (raw.has_value()) {
            keel::dp::Ring ring(raw->data(), raw->size(), kHalfDepth, kPayloadBytes,
                                kMaxSubscribers, false);
            const auto layout = keel::dp::ComputeLayout(kHalfDepth, kPayloadBytes, keel::dp::WithDebugReaders(kMaxSubscribers));
            // 每槽的写标记占 kMarkStride (=64) 字节，不是 sizeof(atomic<uint64_t>)。
            // 直接 marks[idx] 会按 8 字节步进，读到的是别的槽的填充区。
            const auto* marks = reinterpret_cast<const std::atomic<uint64_t>*>(
                static_cast<const std::byte*>(raw->data()) + layout.off_marks);
            const uint64_t idx = first_window & (kHalfDepth - 1);
            const uint64_t mark =
                marks[idx * (keel::dp::detail::kMarkStride / sizeof(std::atomic<uint64_t>))]
                    .load(std::memory_order_acquire);
            std::printf("      first half-write window: seq=%llu latest=%llu mark=0x%llx (%s)\n",
                        U(first_window), U(ring.latest_seq()), U(mark),
                        (mark & 1u) ? "WRITING" : "settled");
        }
    }

    uint64_t reads = 0;
    uint64_t ok = 0;
    uint64_t torn = 0;
    uint64_t empty = 0;
    uint64_t bad = 0;
    // 10 万次读的前提是"至少成功读到一帧"：它证明读者真的在读，而不是在
    // 写者还没提交下一帧时就把预算空转完了。taskset 限 2 核时实测出现过
    // ok=0（父进程几毫秒就跑完 10 万次 ReadLatest，子进程还没提交下一帧），
    // 那不是数据面的问题，是循环预算跑在写者前面。所以在没读到帧时继续读，
    // 上限 10 倍预算——真读不到（数据面坏了）仍然会失败，不会死等。
    const uint64_t kHalfReadLimit = kHalfReads * 10;
    for (; reads < kHalfReads || (ok == 0 && reads < kHalfReadLimit); ++reads) {
        uint64_t seq = 0;
        const ReadStatus st = sub->ReadLatest(&out, sizeof out, &seq);
        if (st == ReadStatus::kOk) {
            ++ok;
            size_t bad_word = 0;
            if (!FrameMatches(out, seq, &bad_word)) {
                ++bad;
                if (bad == 1) {
                    CHECKF(false,
                           "spliced frame at read=%llu seq=%llu word=%zu got=0x%llx (halves "
                           "from different generations)",
                           U(reads), U(seq), bad_word, U(out.words[bad_word]));
                }
            }
        } else if (st == ReadStatus::kTorn) {
            ++torn;
        } else if (st == ReadStatus::kEmpty) {
            ++empty;
        } else {
            CHECKF(false, "read %llu: ReadLatest -> %s", U(reads), StatusName(st));
            break;
        }
    }

    // 第二段：一个**故意落后 K 帧**的读者。它按序读的正是写者当前正在覆盖
    // 的那个槽位（cursor == latest - depth），所以每次读都可能撞上"写入中"。
    // ReadNext 会跳过 torn 帧，不会把半截数据当成有效帧返回。
    uint64_t lag_reads = 0;
    uint64_t lag_ok = 0;
    uint64_t lag_torn = 0;
    uint64_t lag_empty = 0;
    uint64_t lag_bad = 0;
    {
        const uint64_t before = ctl->published.load(std::memory_order_acquire);
        auto lag_sub = Subscriber::Open(opts);
        CHECKF(lag_sub.has_value(), "cannot open the lagging subscriber");
        if (lag_sub.has_value()) {
            if (WaitFlag(ctl->published, before + 1 + kHalfDepth, &child,
                         "writer overtakes lagging reader")) {
                for (; lag_reads < 10000; ++lag_reads) {
                    uint64_t seq = 0;
                    const ReadStatus st = lag_sub->ReadNext(&out, sizeof out, &seq);
                    if (st == ReadStatus::kOk) {
                        ++lag_ok;
                        size_t bad_word = 0;
                        if (!FrameMatches(out, seq, &bad_word)) {
                            ++lag_bad;
                            if (lag_bad == 1) {
                                CHECKF(false,
                                       "lagging reader got spliced frame seq=%llu word=%zu "
                                       "got=0x%llx",
                                       U(seq), bad_word, U(out.words[bad_word]));
                            }
                        }
                    } else if (st == ReadStatus::kTorn) {
                        ++lag_torn;
                    } else if (st == ReadStatus::kEmpty) {
                        ++lag_empty;
                    } else {
                        CHECKF(false, "lagging read %llu: ReadNext -> %s", U(lag_reads),
                               StatusName(st));
                        break;
                    }
                    std::this_thread::sleep_for(std::chrono::microseconds(100));
                }
            }
        }
    }
    CHECKF(lag_bad == 0, "lagging reader spliced/bad reads=%llu", U(lag_bad));

    ctl->stop.store(1, std::memory_order_release);
    int code = -1;
    CHECKF(child.Wait(&code), "child did not exit");
    CHECKF(code == 0, "child exit=%d", code);
    CHECKF(bad == 0, "spliced/bad reads=%llu", U(bad));
    CHECKF(ok > 0, "no successful read in %llu reads", U(reads));
    CHECKF(ctl->child_error.load(std::memory_order_acquire) == 0, "child_error=%llu",
           U(ctl->child_error.load(std::memory_order_acquire)));

    sub.reset();
    ctl_seg.reset();
    CheckSegmentGone(SegmentFor(channel), bytes);
    CheckSegmentGone(ctl_name, sizeof(Control));
    std::printf("      reads=%llu ok=%llu torn=%llu empty=%llu bad=%llu child_exit=%d\n", U(reads),
                U(ok), U(torn), U(empty), U(bad), code);
    std::printf("      lagging reader: reads=%llu ok=%llu torn=%llu empty=%llu bad=%llu\n",
                U(lag_reads), U(lag_ok), U(lag_torn), U(lag_empty), U(lag_bad));
}

/// [3] 子进程持 Loan 时被 SIGKILL：观察 + 接管。
void TestSigkill() {
    g_case = "sigkill";
    std::printf("[3] 子进程持 Loan 时被 SIGKILL：槽位状态、读者行为、发布端能否恢复\n");
    const std::string channel = ChannelFor("kill");
    const std::string ctl_name = ControlFor("kill");
    const ChannelOptions opts = MakeOptions(channel, kChaseDepth, Delivery::kQueue);
    const size_t bytes = RingBytes(kChaseDepth);

    Control* ctl = nullptr;
    auto ctl_seg = CreateControl(ctl_name, &ctl);
    if (!ctl_seg.has_value()) {
        CHECKF(false, "cannot create control segment '%s'", ctl_name.c_str());
        return;
    }

    Child child;
    if (!child.Start("kill", channel, ctl_name)) {
        CHECK(false);
        return;
    }
    if (!WaitFlag(ctl->publisher_ready, 1, &child, "publisher_ready")) {
        child.KillAndReap(nullptr);
        return;
    }
    auto sub = OpenSubscriberRetry(opts, child);
    if (!sub.has_value()) {
        CHECK(false);
        child.KillAndReap(nullptr);
        return;
    }
    ctl->subscriber_ready.store(1, std::memory_order_release);

    // 读掉基线帧 seq=0，把读者游标推到 1。
    Frame frame;
    uint64_t base_seq = 0;
    CHECKF(BorrowWait(&*sub, &frame, &base_seq, "base frame"), "no base frame");
    CHECKF(base_seq == 0, "base seq=%llu", U(base_seq));

    if (!WaitFlag(ctl->half_written, 1, &child, "child half-write")) {
        child.KillAndReap(nullptr);
        return;
    }
    const pid_t child_pid = child.pid();
    // 关键：先 kill、**不 waitpid**。监管者通常"发现写者死了 -> 立刻拉起新的
    // 发布者 -> 再收尸"，所以接管时旧写者往往还是僵尸。僵尸必须算死，否则
    // 恢复会永远失败（tests 里专门覆盖这个顺序）。
    CHECKF(::kill(child_pid, SIGKILL) == 0, "kill(%ld) failed", static_cast<long>(child_pid));
    CHECKF(WaitZombie(child_pid, 5000), "child pid=%ld never reached zombie state",
           static_cast<long>(child_pid));
    std::printf("      child pid=%ld killed while holding loan seq=1; now a zombie (not reaped)\n",
                static_cast<long>(child_pid));

    // 用父进程自己的映射检查段里留下了什么。
    auto raw = keel::pal::ShmSegment::Open(SegmentFor(channel), bytes);
    CHECKF(raw.has_value(), "stale segment should survive SIGKILL (no destructor ran)");
    if (!raw.has_value()) {
        sub.reset();
        ctl_seg.reset();
        return;
    }
    keel::dp::Ring ring(raw->data(), raw->size(), kChaseDepth, kPayloadBytes, kMaxSubscribers,
                        false);
    CHECK(ring.initialized());
    const uint64_t latest = ring.latest_seq();
    const uint64_t writer_pid = ring.writer_pid();
    const auto layout = keel::dp::ComputeLayout(kChaseDepth, kPayloadBytes, keel::dp::WithDebugReaders(kMaxSubscribers));
    // 每槽的写标记占 kMarkStride (=64) 字节，不是 sizeof(atomic<uint64_t>)。
    const auto* marks = reinterpret_cast<const std::atomic<uint64_t>*>(
        static_cast<const std::byte*>(raw->data()) + layout.off_marks);
    const size_t idx = static_cast<size_t>(latest & (kChaseDepth - 1));
    const uint64_t mark =
        marks[idx * (keel::dp::detail::kMarkStride / sizeof(std::atomic<uint64_t>))]
            .load(std::memory_order_acquire);
    std::printf(
        "      after SIGKILL: latest_seq=%llu writer_pid=%llu slot=%zu mark=0x%llx "
        "(%s, expected commit 0x%llx)\n",
        U(latest), U(writer_pid), idx, U(mark), (mark & 1u) ? "WRITING(odd)" : "stable(even)",
        U(latest << 1));
    CHECKF(latest == 1, "latest_seq=%llu (expected 1)", U(latest));
    CHECKF(writer_pid == static_cast<uint64_t>(child_pid), "writer_pid=%llu (child=%ld)",
           U(writer_pid), static_cast<long>(child_pid));
    CHECKF(mark == ((latest << 1) | 1), "slot mark=0x%llx (expected 0x%llx)", U(mark),
           U((latest << 1) | 1));

    // 幸存读者：没有新帧可读，但读者本身没坏。
    {
        const void* p = nullptr;
        size_t len = 0;
        uint64_t seq = 0;
        const ReadStatus st = sub->Borrow(&p, &len, &seq);
        CHECKF(st == ReadStatus::kEmpty, "surviving subscriber Borrow -> %s", StatusName(st));
    }

    // 严格 O_EXCL 语义必须还在。
    auto strict = Publisher::Create(opts, RecoveryPolicy::kFailIfExists);
    CHECKF(!strict.has_value(), "kFailIfExists unexpectedly succeeded on an existing segment");

    // 默认策略：写者已死（还是僵尸），接管同一个段（不重置 latest_seq / 读者槽位）。
    auto pub = Publisher::Create(opts);
    CHECKF(pub.has_value(), "Publisher::Create could not reclaim the dead writer's segment");
    if (!pub.has_value()) {
        raw.reset();
        sub.reset();
        ctl_seg.reset();
        return;
    }
    CHECK(pub->reclaimed());
    CHECKF(pub->published() == latest, "reclaimed publisher published=%llu (expected %llu)",
           U(pub->published()), U(latest));
    CHECKF(pub->subscribers() == 1, "reclaimed publisher subscribers=%zu (expected 1)",
           pub->subscribers());
    CHECKF(pub->ring() != nullptr && pub->ring()->writer_pid() == keel::pal::CurrentProcessId(),
           "writer_pid was not claimed by the recovering process");
    std::printf(
        "      strict Create -> nullopt; default Create -> SUCCESS reclaimed=yes "
        "latest=%llu subscribers=%zu writer_pid=%llu\n",
        U(pub->published()), pub->subscribers(), U(pub->ring()->writer_pid()));

    // 同一个 seq（1）通过 Loan 重新写整帧：死写者留下的"写入中"标记被原地回收。
    Publisher::Loan loan;
    const LoanStatus loan_st = pub->LoanSlotEx(kPayloadBytes, &loan);
    CHECKF(loan_st == LoanStatus::kOk, "LoanSlotEx after reclaim -> %s", LoanName(loan_st));
    if (loan_st == LoanStatus::kOk) {
        FillFrame(&frame, latest);
        std::memcpy(loan.data, &frame, sizeof frame);
        CHECKF(pub->Commit(loan), "Commit after reclaim failed");
        uint64_t got_seq = 0;
        CHECKF(BorrowWait(&*sub, &frame, &got_seq, "recovered frame"), "no recovered frame");
        CHECKF(got_seq == latest, "recovered seq=%llu (expected %llu)", U(got_seq), U(latest));
        size_t bad_word = 0;
        CHECKF(FrameMatches(frame, latest, &bad_word), "recovered payload bad at word %zu",
               bad_word);
        std::printf("      recovered writer committed seq=%llu through Loan; subscriber read it\n",
                    U(latest));
    }

    int code = -1;
    CHECKF(child.Wait(&code), "waitpid after recovery failed");
    CHECKF(code == 128 + SIGKILL, "child exit=%d (expected %d)", code, 128 + SIGKILL);

    pub.reset();  // 接管者析构：unlink 段名
    raw.reset();
    sub.reset();
    ctl_seg.reset();
    CheckSegmentGone(SegmentFor(channel), bytes);
    CheckSegmentGone(ctl_name, sizeof(Control));
}

/// [4] 子进程正常退出但没 Commit：Loan 析构 Discard，父进程继续用环。
void TestDiscard() {
    g_case = "discard";
    std::printf("[4] 子进程正常退出但没 Commit：Loan 析构 Discard，父进程继续读同一个环\n");
    const std::string channel = ChannelFor("discard");
    const std::string ctl_name = ControlFor("discard");
    const ChannelOptions opts = MakeOptions(channel, kChaseDepth, Delivery::kQueue);
    const size_t bytes = RingBytes(kChaseDepth);

    Control* ctl = nullptr;
    auto ctl_seg = CreateControl(ctl_name, &ctl);
    if (!ctl_seg.has_value()) {
        CHECKF(false, "cannot create control segment '%s'", ctl_name.c_str());
        return;
    }

    Child child;
    if (!child.Start("discard", channel, ctl_name)) {
        CHECK(false);
        return;
    }
    if (!WaitFlag(ctl->publisher_ready, 1, &child, "publisher_ready")) {
        child.KillAndReap(nullptr);
        return;
    }
    auto sub = OpenSubscriberRetry(opts, child);
    if (!sub.has_value()) {
        CHECK(false);
        child.KillAndReap(nullptr);
        return;
    }
    ctl->subscriber_ready.store(1, std::memory_order_release);

    Frame frame;
    uint64_t base_seq = 0;
    CHECKF(BorrowWait(&*sub, &frame, &base_seq, "base frame"), "no base frame");
    CHECKF(base_seq == 0, "base seq=%llu", U(base_seq));

    if (!WaitFlag(ctl->discarded, 1, &child, "child Discard")) {
        child.KillAndReap(nullptr);
        return;
    }

    // Discard 之后、第二次 Commit 之前：latest_seq 仍是 1，父进程不应看到任何
    // 半写帧（要么 kEmpty，要么是完整的旧帧 / 完整的新帧）。
    uint64_t empty = 0;
    uint64_t seen = 0;
    bool saw_seq1 = false;
    for (int i = 0; i < 100; ++i) {
        if (ctl->published.load(std::memory_order_acquire) >= 2)
            break;
        Frame probe;
        const void* p = nullptr;
        size_t len = 0;
        uint64_t seq = 0;
        const ReadStatus st = sub->Borrow(&p, &len, &seq);
        if (st == ReadStatus::kEmpty) {
            ++empty;
        } else if (st == ReadStatus::kOk) {
            // 正常情况下这个窗口里 cursor==latest==1，只会 kEmpty。真读到帧
            // （子进程刚好完成第二次 Commit）就必须是完整帧。
            if (len != kPayloadBytes) {
                CHECKF(false, "discard window: Borrow len=%zu", len);
                break;
            }
            std::memcpy(&probe, p, kPayloadBytes);
            sub->Release();
            ++seen;
            size_t bad_word = 0;
            CHECKF(FrameMatches(probe, seq, &bad_word),
                   "discarded window returned inconsistent frame seq=%llu word=%zu", U(seq),
                   bad_word);
            if (seq == 1)
                saw_seq1 = true;
        } else {
            CHECKF(false, "discard window: Borrow -> %s", StatusName(st));
            break;
        }
        std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    CHECKF(empty > 0, "never observed kEmpty in the discarded window (empty=%llu seen=%llu)",
           U(empty), U(seen));

    if (!WaitFlag(ctl->published, 2, &child, "second commit")) {
        child.KillAndReap(nullptr);
        return;
    }
    uint64_t seq = 0;
    if (!saw_seq1) {
        CHECKF(BorrowWait(&*sub, &frame, &seq, "post-discard frame"), "no post-discard frame");
        CHECKF(seq == 1, "post-discard seq=%llu (expected 1)", U(seq));
        size_t bad_word = 0;
        CHECKF(FrameMatches(frame, 1, &bad_word), "post-discard payload bad at word %zu", bad_word);
    }

    int code = -1;
    CHECKF(child.Wait(&code), "child did not exit");
    CHECKF(code == 0, "child exit=%d", code);
    CHECKF(ctl->child_error.load(std::memory_order_acquire) == 0, "child_error=%llu",
           U(ctl->child_error.load(std::memory_order_acquire)));

    // 子进程正常退出：Publisher 析构 unlink 了段名；父进程的旧映射还能读到 kEmpty。
    CheckSegmentGone(SegmentFor(channel), bytes);
    {
        const void* p = nullptr;
        size_t len = 0;
        uint64_t empty_seq = 0;
        CHECKF(sub->Borrow(&p, &len, &empty_seq) == ReadStatus::kEmpty,
               "Borrow after child exit should be kEmpty");
    }
    sub.reset();
    ctl_seg.reset();
    CheckSegmentGone(ctl_name, sizeof(Control));
    std::printf("      discarded_window_empty_polls=%llu post_discard_seq=%llu child_exit=%d\n",
                U(empty), U(seq), code);
}

/// [5] 两个写进程抢同一个环：只有一个 Create 成功。
void TestWriterRace() {
    g_case = "race";
    std::printf("[5] 两个写进程抢同一个环：Publisher::Create 的 O_EXCL 语义\n");
    const std::string channel = ChannelFor("race");
    const std::string ctl_name = ControlFor("race");
    const ChannelOptions opts = MakeOptions(channel, kChaseDepth, Delivery::kQueue);
    const size_t bytes = RingBytes(kChaseDepth);

    Control* ctl = nullptr;
    auto ctl_seg = CreateControl(ctl_name, &ctl);
    if (!ctl_seg.has_value()) {
        CHECKF(false, "cannot create control segment '%s'", ctl_name.c_str());
        return;
    }

    Child child;
    if (!child.Start("race", channel, ctl_name)) {
        CHECK(false);
        return;
    }
    if (!WaitFlag(ctl->child_ready, 1, &child, "child_ready")) {
        child.KillAndReap(nullptr);
        return;
    }

    ctl->go.store(1, std::memory_order_release);
    auto pub = Publisher::Create(opts);
    ctl->created[0].store(pub.has_value() ? 1 : 0, std::memory_order_release);
    ctl->role_done.fetch_add(1, std::memory_order_release);

    CHECKF(WaitFlag(ctl->role_done, 2, &child, "both writers attempted"), "race did not finish");
    int code = -1;
    CHECKF(child.Wait(&code), "child did not exit");
    CHECKF(code == 0, "child exit=%d", code);

    const uint64_t parent_created = ctl->created[0].load(std::memory_order_acquire);
    const uint64_t child_created = ctl->created[1].load(std::memory_order_acquire);
    CHECKF(parent_created + child_created == 1,
           "exactly one writer must win: parent=%llu child=%llu", U(parent_created),
           U(child_created));
    std::printf("      winner=%s (parent=%llu child=%llu)\n",
                parent_created != 0 ? "parent" : "child", U(parent_created), U(child_created));

    pub.reset();  // 父进程赢的话由这里 unlink
    ctl_seg.reset();
    CheckSegmentGone(SegmentFor(channel), bytes);
    CheckSegmentGone(ctl_name, sizeof(Control));
}

// ------------------------------------------------------------------ 收尾

void ReportShmLeftovers() {
    DIR* dir = ::opendir("/dev/shm");
    if (dir == nullptr) {
        std::printf("[shm] cannot open /dev/shm\n");
        return;
    }
    std::vector<std::string> leftovers;
    std::vector<std::string> others;
    while (dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        // 只把"名字里带本次 RunId"的段算作自己的残留：共享测试机上还有别的
        // agent 在跑 soak / 示例，它们的段也以 keel 开头（实测见过
        // keel.ch.soak_4_*），全局 grep 'keel' 会把自己的清白判成脏。
        if (name.find(RunId()) != std::string::npos)
            leftovers.push_back(name);
        else if (name.rfind("keel", 0) == 0)
            others.push_back(name);
    }
    ::closedir(dir);

    std::printf("[shm] leftovers from this run: %zu\n", leftovers.size());
    for (const std::string& name : leftovers)
        std::printf("      %s\n", name.c_str());
    if (!others.empty())
        std::printf("[shm] other keel segments (other processes, ignored): %zu\n",
                    others.size());

    for (const std::string& name : leftovers) {
        CHECKF(false, "this run left a segment behind: %s", name.c_str());
    }
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);  // 子进程输出可能被重定向，不能全缓冲
    if (argc >= 2 && std::strcmp(argv[1], "--child") == 0) {
        if (argc != 5) {
            std::printf("[child] usage: %s --child <mode> <channel> <ctl>\n", argv[0]);
            return 2;
        }
        return RunChild(argv[2], argv[3], argv[4]);
    }

    std::printf("keel Loan 跨进程测试（fork + execl(/proc/self/exe)，父子各自 Open 段）\n\n");
    TestBasic();
    TestHalfWrite();
    TestSigkill();
    TestDiscard();
    TestWriterRace();

    std::printf("\n");
    ReportShmLeftovers();
    std::printf("\n%d/%d checks passed, %d failure(s)\n", g_checks - g_failures, g_checks,
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
