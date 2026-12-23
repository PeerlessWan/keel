// Keel L0 PAL：进程身份与存活探测。
//
// 共享内存段的创建者（发布者）被 SIGKILL 时，析构不会执行，段名会留在
// /dev/shm 里。要安全地回收这种段，必须先回答一个问题：段头记录的写者
// 进程是不是真的死了？这里只做这一件事。

#pragma once

#include <cstdint>

namespace keel {
namespace pal {

/// 当前进程 id。写进段头作为写者身份（不跨 PID 命名空间使用）。
uint64_t CurrentProcessId();

/// `pid` 是否仍能执行代码。
///
/// 僵尸进程返回 false：它已经不可能再写共享内存，只是父进程还没 wait；
/// 此时 `kill(pid, 0)` 仍然成功，单靠它会把崩溃回收永久卡住。
///
/// 判定是保守的：PID 命名空间不同、/proc 不可读、或 kill 返回 EPERM 时，
/// 都当作"存活"——宁可拒绝接管，也不能把活写者的段抢走。
bool ProcessAlive(uint64_t pid);

}  // namespace pal
}  // namespace keel
