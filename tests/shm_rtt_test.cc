// 跨进程往返延迟（RTT）实测。
//
// 为什么测往返而不是单向：两个进程的 steady_clock 起点不同，单向延迟需要时钟同步，
// 而同步误差本身就在微秒量级——会淹没要测的东西。往返用同一个进程的时钟，无需同步。
//
// 拓扑：
//   父 --(req 段)--> 子 --(ack 段)--> 父
// 父记录 t0，发布 seq；子读到后立刻把同一 seq 写回 ack；父收到后算 dt = now - t0。
//
// 这个数字包含：两次跨进程可见性 + 子进程的读循环开销 + 两次发布。
// 它不是"硬件极限"，而是**这套实现当前能做到的水平**——正是需要量出来的东西。
//
// 三态退出约定（见 docs/48-silent-pass.md，与 lat_1mb / jit_w5 的 0/非 0 对齐）
// ---------------------------------------------------------------------------
//   0   **跑了并通过**，或**环境确实不满足**：打印 `[skip] <原因>` 后 exit 0
//       （ctest 只认 0/非 0，这是 ctest 意义上的跳过）。只有预先声明的环境门限
//       （/dev/shm 空间不足）才能走这条。
//   1   **测试没跑起来**：建段失败、子进程没起、握手超时——空间够却建不出段就是
//       这一类（名字冲突 / 权限 / 非法名字 / 代码 bug）。
//   2   **跑起来了但判据不成立**：发布失败、一个样本都没收到、子进程报错。
//
// 关键区别：**"环境确实不支持" ≠ "我以为的代码路径没被执行"**。前者可以 skip，
// 后者必须报错。原来的代码在 /dev/shm 不足时直接 `return 0`，于是整个跨进程用例
// 一行没跑、ctest 却是绿的——那正是这次要消掉的缺陷。

#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <spawn.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

extern char** environ;

namespace {

constexpr size_t kSlots = 8;
constexpr size_t kSlotSize = 64;
constexpr size_t kReaders = 2;
constexpr uint64_t kRounds = 20000;

struct Message {
    uint64_t seq;
    uint64_t t0_ns;
};

void Encode(const Message& m, void* buf) {
    std::memset(buf, 0, kSlotSize);
    std::memcpy(buf, &m, sizeof(m));
}

Message Decode(const void* buf) {
    Message m{};
    std::memcpy(&m, buf, sizeof(m));
    return m;
}

constexpr uint64_t kShmFreeUnknown = ~0ull;
constexpr uint64_t kShmMargin = 1ull << 20;  // 给信号量/目录项留余量

uint64_t ShmFreeBytes() {
    struct statvfs st{};
    if (::statvfs("/dev/shm", &st) != 0)
        return kShmFreeUnknown;  // 查不到就不阻断，让真正的 Create 报错
    const uint64_t frsize = st.f_frsize != 0 ? st.f_frsize : st.f_bsize;
    return static_cast<uint64_t>(st.f_bavail) * frsize;
}

/// 建段失败的归类。返回退出码：0 = 空间确实不够（`[skip]`），1 = setup 失败（`[fail]`）。
/// 失败后再量一次空间（并把 ENOSPC 直接当环境），避免别的 agent 在这之间填满
/// /dev/shm 时把环境噪声判成我们的 bug；其余 errno 一律是 setup 失败。
int ReportCreateFailure(const std::string& name, size_t bytes, int err) {
    const uint64_t free_bytes = ShmFreeBytes();
    const bool no_room =
        err == ENOSPC || (free_bytes != kShmFreeUnknown && free_bytes < bytes + kShmMargin);
    if (no_room) {
        std::printf(
            "[skip] shm_rtt_test: /dev/shm 空间不足，建段失败（need=%zu free=%llu errno=%d %s）\n",
            bytes, static_cast<unsigned long long>(free_bytes), err, std::strerror(err));
        std::printf("[skip] shm_rtt_test: 本次没有量到任何 RTT -> exit 0（ctest 跳过）\n");
        return 0;
    }
    std::printf(
        "[fail] shm_rtt_test: 建段失败但空间充足（name=%s need=%zu free=%llu errno=%d %s）\n"
        "       这不是环境限制：名字冲突/权限/非法名字/代码 bug 都属于“测试没跑起来”\n"
        "       （errno=0 说明名字在 shm_open 之前就被判非法：空名 / 含 NUL / 超过 NAME_MAX）\n",
        name.c_str(), bytes, static_cast<unsigned long long>(free_bytes), err, std::strerror(err));
    return 1;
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

int RunChild(const std::string& req_name, const std::string& ack_name) {
    const size_t bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);

    std::optional<keel::pal::ShmSegment> req_seg, ack_seg;
    for (int i = 0; i < 300; ++i) {
        req_seg = keel::pal::ShmSegment::Open(req_name, bytes);
        ack_seg = keel::pal::ShmSegment::Open(ack_name, bytes);
        if (req_seg.has_value() && ack_seg.has_value())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!req_seg.has_value() || !ack_seg.has_value()) {
        std::printf("[child] open failed\n");
        return 2;
    }

    keel::dp::Ring req(req_seg->data(), req_seg->size(), kSlots, kSlotSize, kReaders,
                       /*init=*/false);
    keel::dp::Ring ack(ack_seg->data(), ack_seg->size(), kSlots, kSlotSize, kReaders,
                       /*init=*/false);
    if (!req.initialized() || !ack.initialized()) {
        std::printf("[child] ring not initialized\n");
        return 3;
    }

    auto me = req.AttachReader();
    if (!me.has_value()) {
        std::printf("[child] attach failed\n");
        return 4;
    }

    uint8_t in[kSlotSize] = {};
    uint64_t handled = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);

    while (handled < kRounds) {
        req.Touch(*me);  // 跨进程租约：读循环必须持续心跳
        uint64_t seq = 0;
        const auto st = req.ReadNext(*me, in, sizeof(in), &seq);
        if (st == keel::dp::ReadStatus::kOk) {
            while (true) {
                const auto ps = ack.Publish(in, kSlotSize, keel::dp::Overwrite::kForbid);
                if (ps == keel::dp::PublishStatus::kOk)
                    break;
                if (ps == keel::dp::PublishStatus::kFull) {
                    std::this_thread::yield();
                    continue;
                }
                std::printf("[child] ack publish failed\n");
                return 5;
            }
            ++handled;
        } else if (st == keel::dp::ReadStatus::kEmpty) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::printf("[child] timeout after %llu\n",
                            static_cast<unsigned long long>(handled));
                return 6;
            }
            std::this_thread::yield();
        } else {
            std::printf("[child] read error %d\n", static_cast<int>(st));
            return 7;
        }
    }
    req.DetachReader(*me);
    std::printf("[child] echoed %llu rounds\n", static_cast<unsigned long long>(handled));
    return 0;
}

struct Child {
    pid_t pid = -1;
    bool ok = false;
    bool Start(const char* exe, const std::string& req, const std::string& ack) {
        const char* self = SelfExePath();
        const char* path = self != nullptr ? self : exe;
        char* const argv[] = {const_cast<char*>(path), const_cast<char*>("child"),
                              const_cast<char*>(req.c_str()), const_cast<char*>(ack.c_str()),
                              nullptr};
        if (::posix_spawn(&pid, path, nullptr, nullptr, argv, environ) != 0) {
            pid = -1;
            return false;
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

int RunParent(const char* exe) {
    const std::string base =
        XprocNamed("keel_rtt_" + std::to_string(static_cast<long long>(ProcessId())) + "_" +
                   std::to_string(static_cast<long long>(
                       std::chrono::steady_clock::now().time_since_epoch().count())));
    const std::string req_name = base + "_req";
    const std::string ack_name = base + "_ack";

    const size_t bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);
    const size_t need = 2 * bytes;
    const uint64_t free_bytes = ShmFreeBytes();
    if (free_bytes != kShmFreeUnknown && free_bytes < need + kShmMargin) {
        std::printf(
            "[skip] shm_rtt_test: /dev/shm 空间不足（need=%zu free=%llu），跳过整个跨进程用例\n",
            need, static_cast<unsigned long long>(free_bytes));
        std::printf("[skip] shm_rtt_test: 本次没有量到任何 RTT -> exit 0（ctest 跳过）\n");
        return 0;
    }
    if (free_bytes == kShmFreeUnknown)
        std::printf("[warn] shm_rtt_test: statvfs(\"/dev/shm\") 失败，跳过空间预检\n");

    // errno 先清零：Create 可能因为名字非法在 shm_open 之前就返回 nullopt，
    // 这时 errno 是上一次调用的残值，拿它归类会把 setup 失败误判成 ENOSPC。
    errno = 0;
    auto req_seg = keel::pal::ShmSegment::Create(req_name, bytes);
    const int req_err = errno;
    errno = 0;
    auto ack_seg = keel::pal::ShmSegment::Create(ack_name, bytes);
    const int ack_err = errno;
    if (!req_seg.has_value() || !ack_seg.has_value()) {
        if (!req_seg.has_value())
            return ReportCreateFailure(req_name, bytes, req_err);
        return ReportCreateFailure(ack_name, bytes, ack_err);
    }

    keel::dp::Ring req(req_seg->data(), req_seg->size(), kSlots, kSlotSize, kReaders, true);
    keel::dp::Ring ack(ack_seg->data(), ack_seg->size(), kSlots, kSlotSize, kReaders, true);

    Child child;
    if (!child.Start(exe, req_name, ack_name)) {
        std::printf("[fail] shm_rtt_test: posix_spawn 失败（测试没跑起来）\n");
        return 1;
    }

    auto me = ack.AttachReader();
    if (!me.has_value()) {
        std::printf("[fail] shm_rtt_test: 父进程在 ack 环上 attach 失败（测试没跑起来）\n");
        return 1;
    }

    const auto hs_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (req.attached_readers() == 0) {
        if (std::chrono::steady_clock::now() > hs_deadline) {
            std::printf("[fail] shm_rtt_test: 子进程 10 s 内没挂上读者（测试没跑起来）\n");
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::vector<uint64_t> samples;
    samples.reserve(kRounds);

    uint8_t buf[kSlotSize] = {};
    uint8_t in[kSlotSize] = {};
    uint64_t acked = 0;

    auto t_start = std::chrono::steady_clock::now();

    for (uint64_t seq = 0; seq < kRounds; ++seq) {
        ack.Touch(*me);  // 父进程也是 ack 环的读者，必须持续心跳
        Message m{};
        m.seq = seq;
        m.t0_ns = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                            std::chrono::steady_clock::now().time_since_epoch())
                                            .count());
        Encode(m, buf);

        while (true) {
            const auto st = req.Publish(buf, kSlotSize, keel::dp::Overwrite::kForbid);
            if (st == keel::dp::PublishStatus::kOk)
                break;
            if (st == keel::dp::PublishStatus::kFull) {
                std::this_thread::yield();
                continue;
            }
            std::printf("[fail] shm_rtt_test: req.Publish 失败\n");
            return 2;
        }

        // 等对应的 ack
        while (true) {
            uint64_t aseq = 0;
            const auto st = ack.ReadNext(*me, in, sizeof(in), &aseq);
            if (st == keel::dp::ReadStatus::kOk) {
                const Message r = Decode(in);
                const uint64_t now =
                    static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                              std::chrono::steady_clock::now().time_since_epoch())
                                              .count());
                if (r.seq == seq && now > r.t0_ns)
                    samples.push_back(now - r.t0_ns);
                ++acked;
                break;
            }
            if (st == keel::dp::ReadStatus::kEmpty) {
                std::this_thread::yield();
                continue;
            }
            std::printf("[fail] shm_rtt_test: ack 读错误 %d\n", static_cast<int>(st));
            return 2;
        }
    }

    ack.DetachReader(*me);
    const auto elapsed = std::chrono::steady_clock::now() - t_start;
    const int code = child.Wait();

    if (samples.empty()) {
        std::printf("[fail] shm_rtt_test: 一个 RTT 样本都没有\n");
        return 2;
    }
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) { return samples[static_cast<size_t>(p * (samples.size() - 1))]; };

    const double total_ms =
        std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count() / 1000.0;
    std::printf("\n=== cross-process round-trip latency (shared memory) ===\n");
    std::printf("rounds        : %zu\n", samples.size());
    std::printf("total         : %.1f ms  (%.1f us/round)\n", total_ms,
                total_ms * 1000.0 / samples.size());
    std::printf("p50           : %.2f us\n", pct(0.50) / 1000.0);
    std::printf("p90           : %.2f us\n", pct(0.90) / 1000.0);
    std::printf("p99           : %.2f us\n", pct(0.99) / 1000.0);
    std::printf("max           : %.2f us\n", samples.back() / 1000.0);
    std::printf("torn / evicted: %llu / %llu\n",
                static_cast<unsigned long long>(req.torn_count() + ack.torn_count()),
                static_cast<unsigned long long>(req.evicted_count() + ack.evicted_count()));
    std::printf("conditions    : 2 processes, same machine, no affinity, Release build\n");
    std::printf("child exit    : %d\n", code);

    // 子进程退出码 2/3/4 = 打开段 / 环初始化 / attach 失败 —— 跨进程验证在子进程
    // 里没跑起来（setup）；5+ = 真跑到了但发布或读失败（判据不成立）。
    if (code != 0) {
        if (code > 0 && code < 5) {
            std::printf("[fail] shm_rtt_test: 子进程没跑起来（exit=%d，见上面的 [child] 行）\n",
                        code);
            return 1;
        }
        std::printf("[fail] shm_rtt_test: 子进程报错（exit=%d，见上面的 [child] 行）\n", code);
        return 2;
    }
    std::printf("[pass] shm_rtt_test: %zu 次跨进程往返都收到对应 ack\n", samples.size());
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "child") == 0) {
        return RunChild(argv[2], argv[3]);
    }
    return RunParent(argv[0]);
}
