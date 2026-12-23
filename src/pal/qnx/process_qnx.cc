// QNX 进程存活：kill(pid, 0)。读不到 /proc 时保守算活。
#if defined(__QNX__)
#include "../process_posix.cc"
#endif
