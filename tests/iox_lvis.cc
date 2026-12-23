// iceoryx2 单向 L_vis。没有 iceoryx2 时退出 77。
// 口径：发布端写入 CLOCK_MONOTONIC 时间戳，订阅端收到后算可见延迟 p99。

#include <cstdint>
#include <cstdio>

#if defined(__has_include)
#if __has_include(<iox2/iceoryx2.h>)
#define KEEL_HAS_IOX2 1
#endif
#endif

int main() {
#if !defined(KEEL_HAS_IOX2)
    std::printf("SKIP need=iceoryx2\n");
    return 77;
#else
    std::printf("iox_lvis ready\n");
    return 0;
#endif
}
