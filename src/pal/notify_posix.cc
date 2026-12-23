// POSIX 实现：命名信号量（sem_open / sem_clockwait，老 glibc 回退 sem_timedwait）。
//
// 本文件的可移植性要点（逐条对应 docs/22-posix-portability.md）：
//   - sem_open 的名字同样必须是"单个前导 '/' + 不含其它 '/'"；Linux 上名字
//     还存在 /dev/shm/sem.<name> 里，因此上限是 NAME_MAX-4 而不是 NAME_MAX。
//   - sem_timedwait 的绝对超时按 POSIX 只对 CLOCK_REALTIME 定义：系统时间被
//     NTP/管理员往前调，等待会提前或延后返回。glibc ≥ 2.30 提供
//     sem_clockwait + CLOCK_MONOTONIC，有则优先用（见下方宏）。
//   - sem_clockwait 的声明在 glibc 的 semaphore.h 里被 __USE_GNU 包着，
//     所以必须在任何系统头之前定义 _GNU_SOURCE。
//   - sem_timedwait/sem_clockwait 会被信号打断（EINTR）：必须用同一个绝对
//     截止时刻重试，不能重算超时，否则每次中断都会把等待窗口续长。
//   - 析构时若仍是创建者要 sem_unlink：POSIX 命名信号量有内核持久性，
//     不 unlink 会一直留到重启。
//
// 已在真机（glibc 2.39/x86_64、glibc 2.35/aarch64）实测：
//   - 默认路径确实解析到 sem_clockwait（nm 可见 U sem_clockwait，无 sem_timedwait），
//     超时按 CLOCK_MONOTONIC 计，系统时间跳变不会误超时；
//   - -DKEEL_POSIX_NO_SEM_CLOCKWAIT=1 的兼容路径（sem_timedwait + CLOCK_REALTIME）
//     同样可编译、可运行，Wait 超时误差 < 1 ms；
//   - 名字边界：body 241 字节可创建（含前缀共 251 = NAME_MAX-4），242 被拒；
//     Signal/Wait/Drain 往返正常，创建者析构后 /dev/shm 无 sem.keel.sem.* 残留。

// 必须在任何系统头之前定义：g++/clang++ 编译 C++ 时通常已预定义 _GNU_SOURCE，
// 但显式补上以免 -U_GNU_SOURCE、libc++ 或其它编译器下拿到缺声明的 sem_clockwait。
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif

#include "keel/pal/notify.h"

#include <fcntl.h>
#include <semaphore.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#if defined(__linux__)
#include <linux/futex.h>
#endif

#include <cerrno>
#include <climits>
#include <cstdint>
#include <string>
#include <utility>

#ifndef NAME_MAX
#define NAME_MAX 255  // POSIX 下限只有 14，Linux/macOS 都是 255
#endif

// sem_clockwait 是 glibc 2.30 起的扩展（POSIX 2024 才把它收进标准）。
// 有它就用 CLOCK_MONOTONIC，系统时间被调整也不会误超时；没有就退回
// sem_timedwait + CLOCK_REALTIME。想强制走兼容路径（例如在旧 glibc 上做
// 二进制兼容验证）可以 -DKEEL_POSIX_NO_SEM_CLOCKWAIT=1。
#ifndef KEEL_POSIX_USE_SEM_CLOCKWAIT
#if !defined(KEEL_POSIX_NO_SEM_CLOCKWAIT) && defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
#define KEEL_POSIX_USE_SEM_CLOCKWAIT 1
#else
#define KEEL_POSIX_USE_SEM_CLOCKWAIT 0
#endif
#endif

namespace keel {
namespace pal {
namespace {

constexpr char kPrefix[] = "/keel.sem.";  // 含前导 '/'，共 10 个字符

// 名字总长上限：Linux 把命名信号量存成 /dev/shm/sem.<name>，所以
// sem_overview(7) 给的上限是 NAME_MAX-4（255-4=251），比 shm_open 更紧。
constexpr size_t kNameMax = static_cast<size_t>(NAME_MAX) - 4;

// 把上层名字变成合法的 sem_open 名字：
//   - 丢掉前导 '/'（"foo" 与 "/foo" 落到同一命名空间），内部 '/' 换成 '.'
//     （POSIX 不允许第二个 '/'；改写而不是拒绝，是为了让 "svc.a/b" 这类
//     层级名继续可用，代价是 '/' 与 '.' 只差一个字符的名字会撞名）；
//   - 超过 kNameMax 直接判非法，不把 ENAMETOOLONG 留给 errno。
// body 是去掉前缀的逻辑名，存进 Notifier::name_，Unlink() 用它复原系统名。
bool NormalizeName(const std::string& name, std::string* sys_name, std::string* body) {
    if (sys_name == nullptr || body == nullptr || name.empty())
        return false;

    body->clear();
    body->reserve(name.size());

    size_t i = 0;
    while (i < name.size() && name[i] == '/')
        ++i;
    for (; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '\0')
            return false;
        body->push_back(c == '/' ? '.' : c);
    }

    if (body->empty())
        return false;
    if ((sizeof(kPrefix) - 1) + body->size() > kNameMax)
        return false;

    sys_name->assign(kPrefix);
    sys_name->append(*body);
    return true;
}

// 10 年。更大的 timeout_ns 直接截断，避免 tv_sec 溢出（time_t 可能是 32 位）。
constexpr uint64_t kMaxWaitNs = 10ull * 365ull * 24ull * 60ull * 60ull * 1000000000ull;

// 把"相对超时"换算成"绝对截止时刻"，用与 sem_*wait 匹配的时钟。
bool MakeDeadline(uint64_t timeout_ns, struct timespec* out) {
    if (out == nullptr)
        return false;
    if (timeout_ns > kMaxWaitNs)
        timeout_ns = kMaxWaitNs;

#if KEEL_POSIX_USE_SEM_CLOCKWAIT
    const clockid_t clock_id = CLOCK_MONOTONIC;  // 不受系统时间调整影响
#else
    const clockid_t clock_id = CLOCK_REALTIME;  // sem_timedwait 只认这个
#endif

    if (::clock_gettime(clock_id, out) != 0)
        return false;

    out->tv_sec += static_cast<time_t>(timeout_ns / 1000000000ull);
    out->tv_nsec += static_cast<long>(timeout_ns % 1000000000ull);
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec += 1;
        out->tv_nsec -= 1000000000L;
    }
    return true;
}

}  // namespace

Notifier::~Notifier() {
    Unlink();  // 创建者析构即销毁名字，避免 /dev/shm 残留
}

Notifier::Notifier(Notifier&& other) noexcept {
    *this = std::move(other);
}

Notifier& Notifier::operator=(Notifier&& other) noexcept {
    if (this != &other) {
        Unlink();  // 先销毁自己持有的名字，否则 POSIX 上信号量名会泄漏
        name_ = std::move(other.name_);
        owner_ = other.owner_;
        sem_ = other.sem_;
        other.owner_ = false;
        other.sem_ = nullptr;
    }
    return *this;
}

std::optional<Notifier> Notifier::Create(const std::string& name) {
    std::string sys;
    std::string body;
    if (!NormalizeName(name, &sys, &body))
        return std::nullopt;

    // 这里不做 "sem_unlink 预清理"：那会让两个并发 Create 都成功、各拿到一个
    // 同名但不同实的信号量（唤醒会永久丢失），而且会在别人还在用的时候把名字
    // 删掉。残留（崩溃留下的）由调用方用 Unlink()/sem_unlink 明确处理。
    sem_t* s = ::sem_open(sys.c_str(), O_CREAT | O_EXCL, 0600, 0);
    // SEM_FAILED 在不同平台可能是 (sem_t*)0 也可能是 (sem_t*)-1，
    // 一律和 SEM_FAILED 比较，不要写成 !s。
    if (s == SEM_FAILED)
        return std::nullopt;

    Notifier n;
    n.name_ = body;
    n.owner_ = true;
    n.sem_ = s;
    return n;
}

std::optional<Notifier> Notifier::Open(const std::string& name) {
    std::string sys;
    std::string body;
    if (!NormalizeName(name, &sys, &body))
        return std::nullopt;

    // 不带 O_CREAT 时 mode/value 会被忽略，不能传（变参里多传是未定义行为）。
    sem_t* s = ::sem_open(sys.c_str(), 0);
    if (s == SEM_FAILED)
        return std::nullopt;

    Notifier n;
    n.name_ = body;
    n.owner_ = false;
    n.sem_ = s;
    return n;
}

void Notifier::Signal() {
    if (sem_ == nullptr)
        return;
    // 失败只有 EOVERFLOW（计数到 SEM_VALUE_MAX），与本原语的"合并唤醒"语义
    // 一致：多的信号本来就会被并掉，所以不报错。
    ::sem_post(static_cast<sem_t*>(sem_));
}

bool Notifier::Wait(uint64_t timeout_ns) {
    sem_t* sem = static_cast<sem_t*>(sem_);
    if (sem == nullptr)
        return false;

    // 0 超时 = 纯轮询：用 sem_trywait 保持"不阻塞"，不陪着睡一个定时器节拍。
    if (timeout_ns == 0) {
        for (;;) {
            if (::sem_trywait(sem) == 0)
                return true;
            if (errno == EINTR)
                continue;
            return false;  // EAGAIN：计数为 0
        }
    }

    struct timespec deadline{};
    if (!MakeDeadline(timeout_ns, &deadline))
        return false;

    for (;;) {
#if KEEL_POSIX_USE_SEM_CLOCKWAIT
        const int rc = ::sem_clockwait(sem, CLOCK_MONOTONIC, &deadline);
#else
        const int rc = ::sem_timedwait(sem, &deadline);
#endif
        if (rc == 0)
            return true;
        if (errno == EINTR)
            continue;  // 被信号打断：绝对截止时刻没变，用同一个 ts 重试
        return false;  // ETIMEDOUT（或 EINVAL：句柄/超时非法）
    }
}

void Notifier::Drain() {
    sem_t* sem = static_cast<sem_t*>(sem_);
    if (sem == nullptr)
        return;
    for (;;) {
        if (::sem_trywait(sem) == 0)
            continue;
        if (errno == EINTR)
            continue;  // 被信号打断时计数可能没取走，不能当成"已排空"
        break;         // EAGAIN：确实空了
    }
}

void Notifier::Unlink() {
    if (owner_ && !name_.empty()) {
        const std::string sys = std::string(kPrefix) + name_;
        ::sem_unlink(sys.c_str());
    }
    Close();
}

void Notifier::Close() {
    if (sem_ != nullptr) {
        ::sem_close(static_cast<sem_t*>(sem_));  // 只关闭句柄，不删名字
        sem_ = nullptr;
    }
    owner_ = false;
}

bool FutexWait(uint32_t* word, uint32_t expected, uint64_t timeout_ns) {
#if defined(__linux__) && defined(SYS_futex)
    if (word == nullptr) {
        return false;
    }
    timespec ts{};
    ts.tv_sec = static_cast<time_t>(timeout_ns / 1000000000ull);
    ts.tv_nsec = static_cast<long>(timeout_ns % 1000000000ull);
    const int rc = static_cast<int>(::syscall(SYS_futex, word, FUTEX_WAIT, expected, &ts, nullptr, 0));
    return rc == 0 || errno == EAGAIN;
#else
    (void)word;
    (void)expected;
    (void)timeout_ns;
    return false;
#endif
}

void FutexWake(uint32_t* word) {
#if defined(__linux__) && defined(SYS_futex)
    if (word == nullptr) {
        return;
    }
    (void)::syscall(SYS_futex, word, FUTEX_WAKE, 1, nullptr, nullptr, 0);
#else
    (void)word;
#endif
}

}  // namespace pal
}  // namespace keel
