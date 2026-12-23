// seqlock 的屏障与载荷访问：生产构建零额外开销，TSan 构建里换成 TSan 能建模的写法。
//
// 为什么需要这一层
// ----------------
// 本仓库有两处 seqlock：`dp/ring.h`（槽位载荷 + marks 标记）与 `discovery.h`
// （注册表槽位内容 + version）。两者的写侧都是
//
//     version/mark = 奇数（写入中） → 写屏障 → 写载荷 → version/mark = 偶数（release）
//
// 这两点都与 TSan 冲突：
//
// 1) 写屏障。GCC 的 TSan 仪器化不支持 std::atomic_thread_fence，一旦
//    -fsanitize=thread，每个 fence 都变成编译期硬错误：
//        error: ‘atomic_thread_fence’ is not supported with ‘-fsanitize=thread’
//    （-Werror 下直接 -Werror=tsan）。也就是说 TSan 构建根本编译不过。
//    TSan 构建里改用"对线程私有原子量做一次 acq_rel RMW"表达同一个全屏障：
//    release 一侧把 RMW 之前的访问钉在它前面，acquire 一侧把之后的访问钉在它
//    后面，硬件上是 lock xadd（x86）/ ldar+stlr 循环（aarch64），与
//    atomic_thread_fence(seq_cst) 的实际效果一致。线程私有是为了不给数据面
//    再加一条跨核争用的缓存行。
//
// 2) 载荷访问。seqlock 的载荷**就是**被并发读写的普通内存，按 C++ 抽象机的
//    定义这是一处 data race——只是算法保证读者要么看到完整帧、要么检测到撕裂
//    （见 docs/30-sanitizers.md §5 的论证）。TSan 没有 seqlock 模型，看到的就是
//    "Publish 的 memcpy vs ReadLatest 的 memcpy" 这唯一一条报告；它不会、也不
//    可能自己推出"这两次访问被 marks 的奇偶校验保护"。结果是一条无法回避的
//    报告把整个 TSan 跑批卡在第一个测试上，掩盖掉真正要找的竞争。
//
//    处理方式：TSan 构建里把载荷拷贝表达成 **relaxed 原子** 的逐字拷贝。
//    relaxed 原子没有额外的排序语义，x86 / aarch64 上都编译成普通 mov/ldr，
//    因此拷贝语义与 memcpy 完全相同；区别只在于 TSan 会把它们归类为原子访问，
//    从而不再报"与原子访问竞争"。这不是把 Bug 藏起来：被排除的正好是 seqlock
//    的设计对象，而 marks / latest_seq / 游标 / 注册表 state 等所有**同步**
//    状态仍然是被完整插桩的。
//
// 代价与边界（写进 docs/30-sanitizers.md §6）：
//   * 字节/字级循环比 memcpy 慢，但只在 TSan 构建启用；
//   * TSan 从此看不见载荷区内部的竞争。若有人违反"单写者"不变量（两个线程同时
//     写同一个槽位），TSan 不会报——那条不变量只能靠类型、断言与
//     tests/ring_stress 的序号/载荷一致性检查来守。
//
// 非 TSan 构建（Release / Debug / ASan+UBSan）里本文件的每个函数都与改动前
// 逐字节等价：memcpy 仍然是 memcpy，fence 仍然是 atomic_thread_fence。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace keel {
namespace detail {

/// 写侧屏障：挡住"标记之后的载荷写被提前到标记之前"（StoreStore）。
inline void SeqlockWriteBarrier() noexcept {
#if defined(__SANITIZE_THREAD__)
    static thread_local std::atomic<uint32_t> cell{0};
    cell.fetch_add(1, std::memory_order_acq_rel);
#else
    std::atomic_thread_fence(std::memory_order_release);
#endif
}

/// 读侧屏障：挡住"标记之前的载荷读被推迟到标记之后"（LoadLoad）。
inline void SeqlockReadBarrier() noexcept {
#if defined(__SANITIZE_THREAD__)
    static thread_local std::atomic<uint32_t> cell{0};
    cell.fetch_add(1, std::memory_order_acq_rel);
#else
    std::atomic_thread_fence(std::memory_order_acquire);
#endif
}

/// 段内载荷拷贝。非 TSan 构建 == std::memcpy。
///
/// `n == 0` 必须提前返回：`memcpy` 的两个指针参数在 glibc 里声明为 `nonnull`，
/// 传 `nullptr` 即使 `n == 0` 也是 UB（C++ [cstring.syn] 的契约 + `nonnull` 属性），
/// 而 GCC 有权据此**假定**指针非空并把该假定传播给调用方。`Publisher::Publish(nullptr, 0)`
/// 是**合法用法**（channel_auth_test 的 `NoneIsByteIdentical` 就是这么用的：none 通道
/// 没有长度概念，交付的永远是整个槽位），所以这条 UB 必须在这一层挡住，而不是要求
/// 调用方永远别传空载荷。UBSan 的 `-fsanitize=nonnull-attribute` 会在这里直接 abort
/// （见 docs/73-sanitizers-round2.md §6.1）。
inline void SeqlockCopy(void* dst, const void* src, size_t n) noexcept {
    if (n == 0) {
        return;
    }
#if defined(__SANITIZE_THREAD__)
    auto* d = static_cast<unsigned char*>(dst);
    const auto* s = static_cast<const unsigned char*>(src);
    size_t i = 0;
    if (n >= 8 && (reinterpret_cast<uintptr_t>(d) & 7u) == 0 &&
        (reinterpret_cast<uintptr_t>(s) & 7u) == 0) {
        for (; i + 8 <= n; i += 8) {
            const uint64_t word =
                __atomic_load_n(reinterpret_cast<const uint64_t*>(s + i), __ATOMIC_RELAXED);
            __atomic_store_n(reinterpret_cast<uint64_t*>(d + i), word, __ATOMIC_RELAXED);
        }
    }
    for (; i < n; ++i) {
        const unsigned char byte = __atomic_load_n(s + i, __ATOMIC_RELAXED);
        __atomic_store_n(d + i, byte, __ATOMIC_RELAXED);
    }
#else
    std::memcpy(dst, src, n);
#endif
}

}  // namespace detail
}  // namespace keel
