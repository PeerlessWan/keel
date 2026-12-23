// CPU 侧设备句柄。作为普通通道载荷传递。
// 有 dma-buf 时用 SCM_RIGHTS 传 fd，并带世代与归还计数；没有 dma-buf 的机器
// 走句柄往返，测试退出 77。

#pragma once

#include <cstdint>
#include <type_traits>

#if defined(__linux__)
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>
#if defined(__has_include)
#if __has_include(<drm/drm.h>)
#include <drm/drm.h>
#endif
#if __has_include(<drm/drm_mode.h>)
#include <drm/drm_mode.h>
#endif
#if __has_include(<linux/dma-heap.h>)
#include <linux/dma-heap.h>
#endif
#endif
#endif

namespace keel {

struct DeviceHandle {
    int32_t fd = -1;
    uint32_t size = 0;
    uint32_t device_id = 0;
    uint32_t fence = 0;
    uint32_t generation = 0;
    uint32_t returns = 0;
};

static_assert(std::is_trivially_copyable<DeviceHandle>::value, "DeviceHandle 必须是 POD");

inline bool DmaBufAvailable() {
#if defined(__linux__) && defined(__NR_memfd_create)
    const int fd = static_cast<int>(::syscall(__NR_memfd_create, "keel-dmabuf", 0));
    if (fd < 0) {
        return false;
    }
    ::close(fd);
    return true;
#else
    return false;
#endif
}

inline bool SendDeviceHandle(int sock, const DeviceHandle& handle) {
#if defined(__linux__)
    if (sock < 0 || handle.fd < 0) {
        return false;
    }
    DeviceHandle meta = handle;
    iovec iov{};
    iov.iov_base = &meta;
    iov.iov_len = sizeof meta;
    char control[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    cmsg->cmsg_level = SOL_SOCKET;
    cmsg->cmsg_type = SCM_RIGHTS;
    cmsg->cmsg_len = CMSG_LEN(sizeof(int));
    *reinterpret_cast<int*>(CMSG_DATA(cmsg)) = handle.fd;
    return ::sendmsg(sock, &msg, 0) == static_cast<ssize_t>(sizeof meta);
#else
    (void)sock;
    (void)handle;
    return false;
#endif
}

inline bool RecvDeviceHandle(int sock, DeviceHandle* handle) {
#if defined(__linux__)
    if (sock < 0 || handle == nullptr) {
        return false;
    }
    DeviceHandle meta{};
    iovec iov{};
    iov.iov_base = &meta;
    iov.iov_len = sizeof meta;
    char control[CMSG_SPACE(sizeof(int))]{};
    msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control;
    msg.msg_controllen = sizeof control;
    if (::recvmsg(sock, &msg, 0) != static_cast<ssize_t>(sizeof meta)) {
        return false;
    }
    cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
    if (cmsg == nullptr || cmsg->cmsg_type != SCM_RIGHTS) {
        return false;
    }
    meta.fd = *reinterpret_cast<int*>(CMSG_DATA(cmsg));
    meta.returns += 1;
    *handle = meta;
    return true;
#else
    (void)sock;
    (void)handle;
    return false;
#endif
}

inline void* MapDmaBuf(const DeviceHandle& handle) {
#if defined(__linux__)
    if (handle.fd < 0 || handle.size == 0) {
        return nullptr;
    }
    void* mapped = ::mmap(nullptr, handle.size, PROT_READ | PROT_WRITE, MAP_SHARED, handle.fd, 0);
    if (mapped == MAP_FAILED) {
        mapped = ::mmap(nullptr, handle.size, PROT_READ, MAP_SHARED, handle.fd, 0);
    }
    return mapped == MAP_FAILED ? nullptr : mapped;
#else
    (void)handle;
    return nullptr;
#endif
}

inline void UnmapDmaBuf(void* mapped, uint32_t size) {
#if defined(__linux__)
    if (mapped != nullptr && size != 0) {
        ::munmap(mapped, size);
    }
#else
    (void)mapped;
    (void)size;
#endif
}

inline bool CheckGeneration(const DeviceHandle& handle, uint32_t expected) {
    return handle.generation == expected;
}

inline bool WaitFence(int fence_fd, int timeout_ms) {
#if defined(__linux__)
    if (fence_fd < 0) {
        return false;
    }
    pollfd pfd{};
    pfd.fd = fence_fd;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, timeout_ms);
    return rc > 0 && (pfd.revents & (POLLIN | POLLERR | POLLHUP)) != 0;
#else
    (void)fence_fd;
    (void)timeout_ms;
    return false;
#endif
}

inline bool GpuDeviceAvailable() {
#if defined(__linux__)
    const char* nodes[] = {"/dev/dri/renderD128", "/dev/dri/card0", "/dev/nvhost-gpu",
                           "/dev/nvidia0",        "/dev/mali0",     "/dev/nvmap"};
    for (const char* node : nodes) {
        const int fd = ::open(node, O_RDWR | O_CLOEXEC);
        if (fd >= 0) {
            ::close(fd);
            return true;
        }
    }
    return false;
#else
    return false;
#endif
}

#if defined(__linux__) && !defined(DMA_HEAP_IOCTL_ALLOC)
struct keel_dma_heap_allocation_data {
    uint64_t len;
    uint32_t fd;
    uint32_t fd_flags;
    uint64_t heap_flags;
};
#define KEEL_DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct keel_dma_heap_allocation_data)
#endif

#if defined(__linux__) && !defined(DRM_IOCTL_MODE_CREATE_DUMB)
struct keel_drm_mode_create_dumb {
    uint32_t height;
    uint32_t width;
    uint32_t bpp;
    uint32_t flags;
    uint32_t handle;
    uint32_t pitch;
    uint64_t size;
};
struct keel_drm_mode_destroy_dumb {
    uint32_t handle;
};
struct keel_drm_prime_handle {
    uint32_t handle;
    uint32_t flags;
    int32_t fd;
};
#define KEEL_DRM_IOCTL_MODE_CREATE_DUMB _IOWR('d', 0xB2, struct keel_drm_mode_create_dumb)
#define KEEL_DRM_IOCTL_MODE_DESTROY_DUMB _IOWR('d', 0xB4, struct keel_drm_mode_destroy_dumb)
#define KEEL_DRM_IOCTL_PRIME_HANDLE_TO_FD _IOWR('d', 0x2d, struct keel_drm_prime_handle)
#endif

inline int AllocDmaHeapBuf(uint32_t bytes) {
#if defined(__linux__)
    const char* heaps[] = {"/dev/dma_heap/system", "/dev/dma_heap/linux,cma",
                           "/dev/dma_heap/reserved", "/dev/dma_heap/default_cma_region"};
    for (const char* heap : heaps) {
        const int heap_fd = ::open(heap, O_RDWR | O_CLOEXEC);
        if (heap_fd < 0) {
            continue;
        }
#if defined(DMA_HEAP_IOCTL_ALLOC)
        dma_heap_allocation_data alloc{};
        alloc.len = bytes;
        alloc.fd_flags = O_RDWR | O_CLOEXEC;
        const int rc = ::ioctl(heap_fd, DMA_HEAP_IOCTL_ALLOC, &alloc);
        ::close(heap_fd);
        if (rc == 0) {
            return static_cast<int>(alloc.fd);
        }
#else
        keel_dma_heap_allocation_data alloc{};
        alloc.len = bytes;
        alloc.fd_flags = O_RDWR | O_CLOEXEC;
        const int rc = ::ioctl(heap_fd, KEEL_DMA_HEAP_IOCTL_ALLOC, &alloc);
        ::close(heap_fd);
        if (rc == 0) {
            return static_cast<int>(alloc.fd);
        }
#endif
    }
    return -1;
#else
    (void)bytes;
    return -1;
#endif
}

inline int ExportGpuDmaBuf(uint32_t* size_out) {
#if defined(__linux__)
    const char* nodes[] = {"/dev/dri/card0",      "/dev/dri/card1",      "/dev/dri/card2",
                           "/dev/dri/card3",      "/dev/dri/renderD128", "/dev/dri/renderD129",
                           "/dev/dri/renderD130"};
    for (const char* node : nodes) {
        const int drm = ::open(node, O_RDWR | O_CLOEXEC);
        if (drm < 0) {
            continue;
        }
#if defined(DRM_IOCTL_MODE_CREATE_DUMB)
        drm_mode_create_dumb create{};
        create.width = 64;
        create.height = 64;
        create.bpp = 32;
        if (::ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
            ::close(drm);
            continue;
        }
        drm_prime_handle prime{};
        prime.handle = create.handle;
        prime.flags = 0;
        const int prime_rc = ::ioctl(drm, DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
        drm_mode_destroy_dumb destroy{};
        destroy.handle = create.handle;
        (void)::ioctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        ::close(drm);
        if (prime_rc == 0 && prime.fd >= 0) {
            if (size_out != nullptr) {
                *size_out = static_cast<uint32_t>(create.size);
            }
            return prime.fd;
        }
#else
        keel_drm_mode_create_dumb create{};
        create.width = 64;
        create.height = 64;
        create.bpp = 32;
        if (::ioctl(drm, KEEL_DRM_IOCTL_MODE_CREATE_DUMB, &create) != 0) {
            ::close(drm);
            continue;
        }
        keel_drm_prime_handle prime{};
        prime.handle = create.handle;
        prime.flags = 0;
        const int prime_rc = ::ioctl(drm, KEEL_DRM_IOCTL_PRIME_HANDLE_TO_FD, &prime);
        keel_drm_mode_destroy_dumb destroy{};
        destroy.handle = create.handle;
        (void)::ioctl(drm, KEEL_DRM_IOCTL_MODE_DESTROY_DUMB, &destroy);
        ::close(drm);
        if (prime_rc == 0 && prime.fd >= 0) {
            if (size_out != nullptr) {
                *size_out = static_cast<uint32_t>(create.size);
            }
            return prime.fd;
        }
#endif
    }
    const int heap_fd = AllocDmaHeapBuf(4096);
    if (heap_fd >= 0 && size_out != nullptr) {
        *size_out = 4096;
    }
    return heap_fd;
#else
    (void)size_out;
    return -1;
#endif
}

}  // namespace keel
