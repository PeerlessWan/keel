// POSIX/Linux 实现：进程存活探测。
//
// Linux 的 /proc/<pid>/stat 第三个字段是进程状态。僵尸（Z）和即将消失（X）
// 必须算死：发布者被 SIGKILL 后如果父进程还没 wait，`kill(pid, 0)` 会一直
// 返回成功，只看它会以为写者还活着，段就永远回收不了。
//
// comm 字段可能包含空格和右括号（进程名可以是 "foo) bar"），所以状态字段
// 要从**最后一个** ')' 之后找，而不是按空格 split。

#include "keel/pal/process.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>

#include <fcntl.h>
#include <signal.h>
#include <sys/types.h>
#include <unistd.h>

namespace keel {
namespace pal {

uint64_t CurrentProcessId() {
    return static_cast<uint64_t>(::getpid());
}

bool ProcessAlive(uint64_t pid) {
    // pid 0 在 kill() 里表示"整个进程组"，不是某个进程；段头里 0 表示
    // "没有写者身份"，调用方应把它当作不可接管。
    if (pid == 0 || pid > static_cast<uint64_t>(std::numeric_limits<pid_t>::max()))
        return false;

    const pid_t target = static_cast<pid_t>(pid);
    if (::kill(target, 0) != 0) {
        // EPERM：进程存在，只是不属于当前用户（稳妥起见算活）。
        // ESRCH：不存在。其它 errno 无法判断，也按"活"处理。
        return errno == EPERM;
    }

    char path[64];
    std::snprintf(path, sizeof path, "/proc/%ld/stat", static_cast<long>(target));
    const int fd = ::open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return true;  // 读不到 /proc：不能证明死亡，保守算活

    char buf[512];
    const ssize_t n = ::read(fd, buf, sizeof buf - 1);
    ::close(fd);
    if (n <= 0)
        return true;
    buf[n] = '\0';

    const char* close_paren = std::strrchr(buf, ')');
    if (close_paren == nullptr)
        return true;
    const char* state = close_paren + 1;
    while (*state == ' ')
        ++state;
    return *state != 'Z' && *state != 'X' && *state != 'x';
}

}  // namespace pal
}  // namespace keel
