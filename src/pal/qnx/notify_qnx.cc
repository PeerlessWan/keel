// QNX 通知：POSIX 命名信号量。无 sem_clockwait 时走 notify_posix 的兼容路径。
#if defined(__QNX__)
#ifndef KEEL_POSIX_NO_SEM_CLOCKWAIT
#define KEEL_POSIX_NO_SEM_CLOCKWAIT 1
#endif
#include "../notify_posix.cc"
#endif
