// QNX 共享内存：POSIX shm_open / mmap。无 SDP 时本文件不进 Linux 构建。
#if defined(__QNX__)
#include "../shm_posix.cc"
#endif
