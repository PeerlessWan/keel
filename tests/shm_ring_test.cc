// 跨进程环形缓冲测试：父进程写，子进程读，经共享内存段传递。
//
// 这是第一个真正的跨进程验证：水位、seqlock、原子操作在**两个地址空间**下是否成立。
// 单进程测试无法证明这一点——只要段里存了指针，换地址空间就会暴露。
//
// 协议：
//   父：建段 → 初始化 Ring → 异步启动子进程 → 等子进程挂上读者 → 发布 N 条 → 等子进程退出
//   子：打开段 → 挂读者 → 按序读 N 条 → 校验载荷与序号一致
//
// 三态退出约定（见 docs/74-silent-pass.md，与 lat_1mb / jit_w5 的 0/非 0 对齐）
// ---------------------------------------------------------------------------
//   0   **跑了并通过**，或**环境确实不满足**：打印 `[skip] <原因>` 后 exit 0
//       （ctest 只认 0/非 0，这是 ctest 意义上的跳过）。只有预先声明的环境门限
//       （/dev/shm 空间不足）才能走这条。
//   1   **测试没跑起来**：建段失败、子进程没起、握手超时——空间够却建不出段就是
//       这一类（名字冲突 / 权限 / 非法名字 / 代码 bug）。
//   2   **跑起来了但判据不成立**：载荷不一致、torn、evicted、发布失败。
//
// 关键区别：**"环境确实不支持" ≠ "我以为的代码路径没被执行"**。前者可以 skip，
// 后者必须报错。原来的代码在 /dev/shm 不足时直接 `return 0`，于是整个跨进程用例
// 一行没跑、ctest 却是绿的——那正是这次要消掉的缺陷。

#include "keel/dp/ring.h"
#include "keel/pal/shm.h"

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>

#include <spawn.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

extern char** environ;

namespace {

constexpr size_t kSlots = 16;
constexpr size_t kSlotSize = 256;
constexpr size_t kReaders = 4;
constexpr uint64_t kCount = 2000;

void Encode(uint64_t seq, void* buf) {
    std::memset(buf, 0, kSlotSize);
    std::memcpy(buf, &seq, sizeof(seq));
}

uint64_t Decode(const void* buf) {
    uint64_t v = 0;
    std::memcpy(&v, buf, sizeof(v));
    return v;
}

/// /dev/shm 是 tmpfs，容器里常被限制到 64 MB 甚至更小，共享测试机上别的 agent
/// 也会同时占用。创建段之前先量剩余空间：
///   - **确实不够** → `[skip]` + exit 0（合法的环境跳过，本次没有验证任何东西）；
///   - 空间够却建不出段 → 名字冲突 / 权限 / 非法名字 / 代码 bug → **exit 非 0**。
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
///
/// 先检查空间再建段有竞态：别的 agent 可能在这之间把 /dev/shm 填满，所以失败后
/// 再量一次，并把 ENOSPC 直接当环境。其余 errno（EEXIST / EACCES / 名字超长 /
/// 代码 bug）一律是 setup 失败——**空间充足时建不出段，绝不能悄悄当通过**。
int ReportCreateFailure(const std::string& name, size_t bytes, int err) {
    const uint64_t free_bytes = ShmFreeBytes();
    const bool no_room =
        err == ENOSPC || (free_bytes != kShmFreeUnknown && free_bytes < bytes + kShmMargin);
    if (no_room) {
        std::printf(
            "[skip] shm_ring_test: /dev/shm 空间不足，建段失败（need=%zu free=%llu errno=%d "
            "%s）\n",
            bytes, static_cast<unsigned long long>(free_bytes), err, std::strerror(err));
        std::printf("[skip] shm_ring_test: 本次没有验证任何跨进程行为 -> exit 0（ctest 跳过）\n");
        return 0;
    }
    std::printf(
        "[fail] shm_ring_test: 建段失败但空间充足（name=%s need=%zu free=%llu errno=%d %s）\n"
        "       这不是环境限制：名字冲突/权限/非法名字/代码 bug 都属于“测试没跑起来”\n"
        "       （errno=0 说明名字在 shm_open 之前就被判非法：空名 / 含 NUL / 超过 NAME_MAX）\n",
        name.c_str(), bytes, static_cast<unsigned long long>(free_bytes), err, std::strerror(err));
    return 1;
}

/// 子进程必须 exec 自己。argv[0] 可能是相对路径或 PATH 里的裸名字，
/// execl 不会搜索 PATH；/proc/self/exe 是 Linux 上唯一可靠的自身路径。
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

/// 异步启动子进程并取回退出码。
class ChildProcess {
public:
    bool Start(const char* exe, const std::string& shm_name);
    int Wait();  // 返回退出码；-1 表示等待失败
    ~ChildProcess();

private:
    pid_t pid_ = -1;
};

bool ChildProcess::Start(const char* exe, const std::string& shm_name) {
    // fork 会把父进程的段映射整份复制给子进程（Linux 上 COW），随后 exec
    // 又全部丢弃。posix_spawn 直接 spawn+exec，子进程按名字重新 Open 段，
    // 避免"继承的映射地址与子进程重新算出的布局混用"这类隐式假设。
    const char* self = SelfExePath();
    const char* path = self != nullptr ? self : exe;
    char* const argv[] = {const_cast<char*>(path), const_cast<char*>("child"),
                          const_cast<char*>(shm_name.c_str()), nullptr};
    if (::posix_spawn(&pid_, path, nullptr, nullptr, argv, environ) != 0) {
        pid_ = -1;
        return false;
    }
    return true;
}

int ChildProcess::Wait() {
    if (pid_ < 0)
        return -1;
    int status = 0;
    ::waitpid(pid_, &status, 0);
    pid_ = -1;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

ChildProcess::~ChildProcess() = default;

int RunChild(const std::string& name) {
    const size_t bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);

    std::optional<keel::pal::ShmSegment> seg;
    for (int i = 0; i < 300; ++i) {
        seg = keel::pal::ShmSegment::Open(name, bytes);
        if (seg.has_value())
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!seg.has_value()) {
        std::printf("[child] open failed\n");
        return 2;
    }

    keel::dp::Ring ring(seg->data(), seg->size(), kSlots, kSlotSize, kReaders, /*init=*/false);
    for (int i = 0; i < 300 && !ring.initialized(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!ring.initialized()) {
        std::printf("[child] ring not initialized\n");
        return 3;
    }

    auto me = ring.AttachReader();
    if (!me.has_value()) {
        std::printf("[child] attach failed\n");
        return 4;
    }

    uint8_t buf[kSlotSize] = {};
    uint64_t read = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

    while (read < kCount) {
        // 租约时间戳写在共享内存里，由**写者进程**读出来判活；不 Touch 的话
        // 默认 100 ms 租约一过就会被写者误判成死读者（2000 条以内还不至于
        // 触发 4096 次发布一次的扫描，但跨进程读循环必须遵守 Touch 契约）。
        ring.Touch(*me);
        uint64_t seq = 0;
        const auto st = ring.ReadNext(*me, buf, sizeof(buf), &seq);
        if (st == keel::dp::ReadStatus::kOk) {
            if (Decode(buf) != seq) {
                std::printf("[child] payload mismatch: got %llu expect %llu\n",
                            static_cast<unsigned long long>(Decode(buf)),
                            static_cast<unsigned long long>(seq));
                return 5;
            }
            ++read;
        } else if (st == keel::dp::ReadStatus::kEmpty) {
            if (std::chrono::steady_clock::now() > deadline) {
                std::printf("[child] timeout after %llu samples\n",
                            static_cast<unsigned long long>(read));
                return 6;
            }
            std::this_thread::yield();
        } else if (st == keel::dp::ReadStatus::kTorn) {
            std::printf("[child] torn after %llu samples (seq field unset on kTorn)\n",
                        static_cast<unsigned long long>(read));
            return 7;
        } else {
            std::printf("[child] read error %d\n", static_cast<int>(st));
            return 8;
        }
    }

    ring.DetachReader(*me);
    std::printf("[child] read %llu samples over shared memory, payload consistent\n",
                static_cast<unsigned long long>(read));
    return 0;
}

int RunParent(const char* exe) {
    const std::string name =
        XprocNamed("keel_shm_test_" + std::to_string(static_cast<long long>(ProcessId())) + "_" +
                   std::to_string(static_cast<long long>(
                       std::chrono::steady_clock::now().time_since_epoch().count())));

    const size_t bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);
    const uint64_t free_bytes = ShmFreeBytes();
    if (free_bytes != kShmFreeUnknown && free_bytes < bytes + kShmMargin) {
        std::printf(
            "[skip] shm_ring_test: /dev/shm 空间不足（need=%zu free=%llu），跳过整个跨进程用例\n",
            bytes, static_cast<unsigned long long>(free_bytes));
        std::printf("[skip] shm_ring_test: 本次没有验证任何跨进程行为 -> exit 0（ctest 跳过）\n");
        return 0;
    }
    if (free_bytes == kShmFreeUnknown)
        std::printf("[warn] shm_ring_test: statvfs(\"/dev/shm\") 失败，跳过空间预检\n");

    // errno 先清零：Create 可能因为**名字非法**在 shm_open 之前就返回 nullopt，
    // 这时 errno 是上一次调用的残值，拿它归类会把 setup 失败误判成 ENOSPC。
    errno = 0;
    auto seg = keel::pal::ShmSegment::Create(name, bytes);
    if (!seg.has_value()) {
        const int err = errno;
        return ReportCreateFailure(name, bytes, err);
    }

    keel::dp::Ring ring(seg->data(), seg->size(), kSlots, kSlotSize, kReaders, /*init=*/true);
    if (!ring.initialized()) {
        std::printf("[fail] shm_ring_test: 段建好了但 Ring::init 失败（测试没跑起来）\n");
        return 1;
    }

    ChildProcess child;
    if (!child.Start(exe, name)) {
        std::printf("[fail] shm_ring_test: posix_spawn 失败（测试没跑起来）\n");
        return 1;
    }

    // 等子进程挂上读者，保证它从序号 0 开始读。
    const auto handshake_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (ring.attached_readers() == 0) {
        if (std::chrono::steady_clock::now() > handshake_deadline) {
            std::printf("[fail] shm_ring_test: 子进程 10 s 内没挂上读者（测试没跑起来）\n");
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    uint8_t buf[kSlotSize] = {};
    for (uint64_t seq = 0; seq < kCount; ++seq) {
        Encode(seq, buf);
        while (true) {
            const auto st = ring.Publish(buf, kSlotSize, keel::dp::Overwrite::kForbid);
            if (st == keel::dp::PublishStatus::kOk)
                break;
            if (st == keel::dp::PublishStatus::kFull) {
                std::this_thread::yield();
                continue;
            }
            std::printf("[fail] shm_ring_test: Publish 失败: %d\n", static_cast<int>(st));
            return 2;
        }
    }

    const int code = child.Wait();
    std::printf("[parent] published %llu, child exit=%d, torn=%llu, evicted=%llu\n",
                static_cast<unsigned long long>(kCount), code,
                static_cast<unsigned long long>(ring.torn_count()),
                static_cast<unsigned long long>(ring.evicted_count()));

    // 子进程退出码：2/3/4 = 它没能打开段 / 环没初始化 / attach 失败 —— 跨进程验证
    // 在子进程里没跑起来（setup）；5+ = 真读到了但数据不对或超时（判据不成立）。
    // 两者都非 0，但看日志的人应该一眼能分清是哪一种。
    if (code != 0) {
        if (code >= 5 || code < 0) {
            std::printf("[fail] shm_ring_test: 子进程判据不成立（exit=%d，见上面的 [child] 行）\n",
                        code);
            return 2;
        }
        std::printf("[fail] shm_ring_test: 子进程没跑起来（exit=%d，见上面的 [child] 行）\n", code);
        return 1;
    }
    if (ring.torn_count() != 0) {
        std::printf("[fail] shm_ring_test: torn=%llu（跨地址空间 seqlock 撕了）\n",
                    static_cast<unsigned long long>(ring.torn_count()));
        return 2;
    }
    if (ring.evicted_count() != 0) {
        std::printf("[fail] shm_ring_test: evicted=%llu（读者被误判成死亡）\n",
                    static_cast<unsigned long long>(ring.evicted_count()));
        return 2;
    }
    std::printf("[pass] shm_ring_test: %llu 条样本经共享内存跨进程读回，torn=0 evicted=0\n",
                static_cast<unsigned long long>(kCount));
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 3 && std::strcmp(argv[1], "child") == 0) {
        return RunChild(argv[2]);
    }
    return RunParent(argv[0]);
}
