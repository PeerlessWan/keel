// Keel L0 PAL：跨进程唤醒原语。
//
// 只做一件事：让一个睡着的进程被另一个进程叫醒。这是数据面最贵的一步
// ——环形缓冲本身是纳秒级，唤醒是微秒级。
//
// 实现选择：POSIX 命名信号量（sem_open）。跨进程可靠，且开销正是我们要测的
// 东西（进入内核 + 调度器唤醒）。
//
// 注意：本原语**不含**"信号丢失"的防护。调用方必须先发布数据、
// 再 Signal；等待方应在 Signal 之前快照状态（见 tests/wakeup_test.cc 的用法）。

#pragma once

#include <cstdint>
#include <optional>
#include <string>

namespace keel {
namespace pal {

class Notifier {
public:
    Notifier() = default;
    ~Notifier();

    Notifier(Notifier&& other) noexcept;
    Notifier& operator=(Notifier&& other) noexcept;
    Notifier(const Notifier&) = delete;
    Notifier& operator=(const Notifier&) = delete;

    /// 创建（计数初值 0）。同名已存在时失败。
    static std::optional<Notifier> Create(const std::string& name);

    /// 打开已存在的命名信号量。
    static std::optional<Notifier> Open(const std::string& name);

    /// 唤醒一个等待者（计数 +1）。
    void Signal();

    /// 等待被唤醒。返回 true 表示被唤醒，false 表示超时。
    bool Wait(uint64_t timeout_ns);

    /// 丢弃已累积的信号（用于复用同一次等待）。
    void Drain();

    void Unlink();

private:
    void Close();

    std::string name_;
    bool owner_ = false;

    void* sem_ = nullptr;  // sem_t*
};

/// 段内 futex 唤醒。Linux 上对共享字做 FUTEX_WAIT / FUTEX_WAKE；其它平台返回 false。
bool FutexWait(uint32_t* word, uint32_t expected, uint64_t timeout_ns);
void FutexWake(uint32_t* word);

}  // namespace pal
}  // namespace keel
