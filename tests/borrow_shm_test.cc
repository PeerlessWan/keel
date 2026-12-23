// 跨进程原地借用测试。
//
// 这一步和进程内借用有本质区别：借到的指针必须指向**子进程自己地址空间里**
// 的映射，而不是父进程的虚拟地址。偏移量布局的意义就在这里。
//
// 协议：
//   父：建段 → 发布 4 条 → 启动子 → 等子进入借用 → 尝试发布（应 kFull）
//        → 等子归还 → 再发布（应成功）
//   子：打开段 → 挂读者 → 借第 0 条 → 置 holding → 校验内容 → 睡 200 ms
//        → 归还 → 继续借剩余 3 条 → 校验 → 退出
//
// 三态退出约定（见 docs/74-silent-pass.md，与 lat_1mb / jit_w5 的 0/非 0 对齐）
// ---------------------------------------------------------------------------
//   0   **跑了并通过**，或**环境确实不满足**：打印 `[skip] <原因>` 后 exit 0
//       （ctest 只认 0/非 0，这是 ctest 意义上的跳过）。只有预先声明的环境门限
//       （/dev/shm 空间不足）才能走这条。
//   1   **测试没跑起来**：建段失败、子进程没起、握手超时——空间够却建不出段就是
//       这一类（名字冲突 / 权限 / 非法名字 / 代码 bug）。
//   2   **跑起来了但判据不成立**：借用没挡住写者、内容被覆盖、torn。
//
// 关键区别：**"环境确实不支持" ≠ "我以为的代码路径没被执行"**。前者可以 skip，
// 后者必须报错。原来的代码在 /dev/shm 不足时直接 `return 0`，于是整个跨进程用例
// 一行没跑、ctest 却是绿的——那正是这次要消掉的缺陷。

#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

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

#include <spawn.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

extern char** environ;

namespace {

constexpr size_t kSlots = 4;
constexpr size_t kSlotSize = 1024 * 1024;  // 1 MB
constexpr size_t kReaders = 2;
constexpr uint64_t kCount = 4;

struct Control {
    std::atomic<uint32_t> attached;  // 子进程已挂上读者
    std::atomic<uint32_t> holding;   // 子进程正在持有借用
    std::atomic<uint32_t> verified;  // 子进程已校验的条数
    std::atomic<uint32_t> bad;       // 内容不符的次数
};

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
            "[skip] borrow_shm_test: /dev/shm 空间不足，建段失败（need=%zu free=%llu errno=%d "
            "%s）\n",
            bytes, static_cast<unsigned long long>(free_bytes), err, std::strerror(err));
        std::printf(
            "[skip] borrow_shm_test: 本次没有验证任何跨进程借用行为 -> exit 0（ctest 跳过）\n");
        return 0;
    }
    std::printf(
        "[fail] borrow_shm_test: 建段失败但空间充足（name=%s need=%zu free=%llu errno=%d %s）\n"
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

int RunChild(const std::string& base) {
    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);

    std::optional<keel::pal::ShmSegment> ring_seg, ctl_seg;
    for (int i = 0; i < 300; ++i) {
        ring_seg = keel::pal::ShmSegment::Open(base + ".ring", ring_bytes);
        ctl_seg = keel::pal::ShmSegment::Open(base + ".ctl", sizeof(Control));
        if (ring_seg && ctl_seg)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!ring_seg || !ctl_seg) {
        std::printf("[child] open failed\n");
        return 2;
    }

    keel::dp::Ring ring(ring_seg->data(), ring_seg->size(), kSlots, kSlotSize, kReaders, false);
    auto* ctl = static_cast<Control*>(ctl_seg->data());

    auto me = ring.AttachReader();
    if (!me.has_value())
        return 3;
    ring.Touch(*me);  // 借用期间不推进游标，但仍要维持租约心跳
    ctl->attached.store(1, std::memory_order_release);

    // 等父进程把 4 条发完（挂载时 latest 还是 0，所以游标从 0 开始）
    const auto wait_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (ring.latest_seq() < kCount) {
        if (std::chrono::steady_clock::now() > wait_deadline) {
            std::printf("[child] timeout waiting for samples\n");
            return 9;
        }
        std::this_thread::yield();
    }

    // 先借第 0 条并保持住，让父进程撞上水位。
    const void* p = nullptr;
    size_t len = 0;
    uint64_t seq = 0;
    if (ring.BorrowNext(*me, &p, &len, &seq) != keel::dp::ReadStatus::kOk) {
        std::printf("[child] borrow 0 failed\n");
        return 4;
    }
    if (len != kSlotSize) {
        std::printf("[child] unexpected slot size %zu\n", len);
        return 5;
    }
    uint64_t v = 0;
    std::memcpy(&v, p, sizeof(v));
    if (v != 0)
        ctl->bad.fetch_add(1);
    ctl->verified.fetch_add(1);
    ring.Touch(*me);
    ctl->holding.store(1, std::memory_order_release);

    // 持有 200 ms，父进程在这期间尝试发布
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    // 内容必须仍是 seq=0（没有被写者覆盖）
    std::memcpy(&v, p, sizeof(v));
    if (v != 0) {
        std::printf("[child] borrowed slot was overwritten (got %llu)\n",
                    static_cast<unsigned long long>(v));
        return 6;
    }

    ring.ReleaseBorrow(*me);
    ring.Touch(*me);
    ctl->holding.store(0, std::memory_order_release);

    // 剩下 3 条逐条借还
    for (uint64_t i = 1; i < kCount; ++i) {
        if (ring.BorrowNext(*me, &p, &len, &seq) != keel::dp::ReadStatus::kOk) {
            std::printf("[child] borrow %llu failed\n", static_cast<unsigned long long>(i));
            return 7;
        }
        std::memcpy(&v, p, sizeof(v));
        if (v != i) {
            std::printf("[child] payload mismatch at %llu: got %llu\n",
                        static_cast<unsigned long long>(i), static_cast<unsigned long long>(v));
            ctl->bad.fetch_add(1);
        }
        ctl->verified.fetch_add(1);
        ring.ReleaseBorrow(*me);
    }

    ring.DetachReader(*me);
    std::printf("[child] verified %u samples via in-place borrow, bad=%u\n", ctl->verified.load(),
                ctl->bad.load());
    return ctl->bad.load() == 0 ? 0 : 8;
}

struct Child {
    pid_t pid = -1;
    bool ok = false;
    bool Start(const char* exe, const std::string& base) {
        const char* self = SelfExePath();
        const char* path = self != nullptr ? self : exe;
        char* const argv[] = {const_cast<char*>(path), const_cast<char*>("child"),
                              const_cast<char*>(base.c_str()), nullptr};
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
        XprocNamed("keel_borrow_" + std::to_string(static_cast<long long>(ProcessId())) + "_" +
                   std::to_string(static_cast<long long>(
                       std::chrono::steady_clock::now().time_since_epoch().count())));

    const size_t ring_bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);
    const size_t need = ring_bytes + sizeof(Control);
    const uint64_t free_bytes = ShmFreeBytes();
    if (free_bytes != kShmFreeUnknown && free_bytes < need + kShmMargin) {
        std::printf(
            "[skip] borrow_shm_test: /dev/shm 空间不足（need=%zu free=%llu），跳过整个跨进程用例\n",
            need, static_cast<unsigned long long>(free_bytes));
        std::printf(
            "[skip] borrow_shm_test: 本次没有验证任何跨进程借用行为 -> exit 0（ctest 跳过）\n");
        return 0;
    }
    if (free_bytes == kShmFreeUnknown)
        std::printf("[warn] borrow_shm_test: statvfs(\"/dev/shm\") 失败，跳过空间预检\n");

    // errno 先清零：Create 可能因为名字非法在 shm_open 之前就返回 nullopt，
    // 这时 errno 是上一次调用的残值，拿它归类会把 setup 失败误判成 ENOSPC。
    errno = 0;
    auto ring_seg = keel::pal::ShmSegment::Create(base + ".ring", ring_bytes);
    const int ring_err = errno;
    errno = 0;
    auto ctl_seg = keel::pal::ShmSegment::Create(base + ".ctl", sizeof(Control));
    const int ctl_err = errno;
    if (!ring_seg || !ctl_seg) {
        if (!ring_seg)
            return ReportCreateFailure(base + ".ring", ring_bytes, ring_err);
        return ReportCreateFailure(base + ".ctl", sizeof(Control), ctl_err);
    }

    keel::dp::Ring ring(ring_seg->data(), ring_seg->size(), kSlots, kSlotSize, kReaders, true);
    // 子进程要持有借用 200 ms；默认 100 ms 租约会在它持有时把它驱逐，
    // 写者随后就会覆盖被借的槽。租约放大到 3 s，让"借用期间不可覆盖"
    // 这条语义在产品默认配置下也成立。
    ring.SetLeaseTimeout(3ull * 1000 * 1000 * 1000);
    auto* ctl = static_cast<Control*>(ctl_seg->data());
    ctl->holding.store(0);
    ctl->verified.store(0);
    ctl->bad.store(0);

    ctl->attached.store(0);

    Child child;
    if (!child.Start(exe, base)) {
        std::printf("[fail] borrow_shm_test: posix_spawn 失败（测试没跑起来）\n");
        return 1;
    }

    // 等子进程挂上读者再发布：否则它从 latest 开始，取不到已有数据。
    const auto attach_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (ctl->attached.load(std::memory_order_acquire) == 0) {
        if (std::chrono::steady_clock::now() > attach_deadline) {
            std::printf("[fail] borrow_shm_test: 子进程 10 s 内没挂上读者（测试没跑起来）\n");
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::vector<uint8_t> msg(kSlotSize);
    for (uint64_t seq = 0; seq < kCount; ++seq) {
        std::memset(msg.data(), 0, kSlotSize);
        std::memcpy(msg.data(), &seq, sizeof(seq));
        if (ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kForbid) !=
            keel::dp::PublishStatus::kOk) {
            std::printf("[fail] borrow_shm_test: 初始发布失败 at %llu\n",
                        static_cast<unsigned long long>(seq));
            return 2;
        }
    }

    // 等子进程进入借用
    const auto hs = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (ctl->holding.load(std::memory_order_acquire) == 0) {
        if (std::chrono::steady_clock::now() > hs) {
            std::printf("[fail] borrow_shm_test: 子进程 10 s 内没进入借用（测试没跑起来）\n");
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    // 此时第 5 条会覆盖被借的槽 0 —— 必须 kFull
    std::memset(msg.data(), 0xAB, kSlotSize);
    const auto st = ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kForbid);
    const bool blocked = (st == keel::dp::PublishStatus::kFull);
    std::printf("[parent] publish while borrowed -> %s\n",
                blocked ? "kFull (correct)" : "NOT BLOCKED (BUG)");

    const int code = child.Wait();

    // 子进程归还后应可写
    bool resumed = false;
    for (int i = 0; i < 200 && !resumed; ++i) {
        if (ring.Publish(msg.data(), msg.size(), keel::dp::Overwrite::kForbid) ==
            keel::dp::PublishStatus::kOk) {
            resumed = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::printf("[parent] after release -> %s, child exit=%d, torn=%llu\n",
                resumed ? "publish ok" : "STILL BLOCKED (BUG)", code,
                static_cast<unsigned long long>(ring.torn_count()));

    const bool ok = blocked && resumed && code == 0 && ring.torn_count() == 0;
    std::printf("result: %s\n", ok ? "PASS" : "FAIL");
    if (ok) {
        std::printf("[pass] borrow_shm_test: 借用期间写者被水位挡住、归还后恢复，torn=0\n");
        return 0;
    }
    // 子进程退出码 2/3 = 它没能打开段 / attach 失败 —— 跨进程验证在子进程里没跑
    // 起来（setup）；4+ = 真借到了但判据不成立。两者都非 0，分开打印便于归因。
    if (code > 0 && code < 4) {
        std::printf("[fail] borrow_shm_test: 子进程没跑起来（exit=%d，见上面的 [child] 行）\n",
                    code);
        return 1;
    }
    std::printf("[fail] borrow_shm_test: 判据不成立（blocked=%d resumed=%d child=%d torn=%llu）\n",
                blocked ? 1 : 0, resumed ? 1 : 0, code,
                static_cast<unsigned long long>(ring.torn_count()));
    return 2;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "child") == 0)
        return RunChild(argv[2]);
    return RunParent(argv[0]);
}
