// GPU dma-buf 导入：有 GPU 设备才实测 mmap / 世代 / fence。
// 无设备或导不出 dma-buf 时退出 77，不记通过。

#include "keel/device_handle.h"

#include <cstdio>
#include <unistd.h>

int main() {
    if (!keel::GpuDeviceAvailable()) {
        std::printf("SKIP need=gpu\n");
        return 77;
    }
    uint32_t size = 0;
    const int fd = keel::ExportGpuDmaBuf(&size);
    if (fd < 0 || size == 0) {
        std::printf("SKIP need=gpu-dmabuf\n");
        return 77;
    }
    keel::DeviceHandle handle;
    handle.fd = fd;
    handle.size = size;
    handle.generation = 7;
    if (!keel::CheckGeneration(handle, 7)) {
        std::printf("generation mismatch\n");
        ::close(fd);
        return 1;
    }
    void* mapped = keel::MapDmaBuf(handle);
    if (mapped == nullptr) {
        std::printf("mmap failed\n");
        ::close(fd);
        return 1;
    }
    volatile char observed = static_cast<char*>(mapped)[0];
    (void)observed;
    keel::UnmapDmaBuf(mapped, handle.size);

    int pipefd[2] = {-1, -1};
    if (::pipe(pipefd) != 0) {
        std::printf("pipe failed\n");
        ::close(fd);
        return 1;
    }
    if (::write(pipefd[1], "x", 1) != 1 || !keel::WaitFence(pipefd[0], 50)) {
        std::printf("fence wait failed\n");
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        ::close(fd);
        return 1;
    }
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    ::close(fd);
    std::printf("gpu dma-buf mmap ok size=%u\n", size);
    return 0;
}
