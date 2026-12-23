// Keel 测试辅助：内存与资源泄漏检查（仅测试用，不进库的构建）。
//
// 平台：Linux（glibc）。本文件只依赖 glibc 与 /proc，不需要调试版 C 运行时、
// 不需要额外的分配器插桩，Release 构建也能用。
//
// 四个互补的观测口径（每个都只看自己那层，"没涨" 只对这一层成立）：
//
//   1. 堆字节：`mallinfo2().uordblks + hblkhd`。uordblks 是 arena 里"已分配"
//      的字节（含仍在 tcache 里没还给 arena 的空闲块），hblkhd 是走 mmap 的
//      大块。两次快照之差就是这段时间的**净分配**——循环里创建/销毁对象，
//      正常应回到 ~0；线性泄漏会随迭代数线性增长。glibc 没有暴露"存活块数"，
//      所以 `HeapDelta::blocks` 在 Linux 上恒为 0（见 HeapBlocksAvailable）。
//   2. 驻留集：`/proc/self/statm` 的第二列（resident pages）× 页大小。它把
//      mmap、线程栈、页缓存之外的匿名页都算进来，与 1 相互印证：只有 1 涨、
//      2 不涨，通常只是分配器水位；两者都涨才是真增长。
//   3. 共享内存段：POSIX 段不是匿名内存，1/2 都看不见。段名 =
//      channel.h 的 "keel.ch." + 通道名，经 pal/shm_posix.cc 的 Sanitize
//      （去前导 '/'、内部 '/' 换 '.'）后落在 /dev/shm/<name>。这里用
//      shm_open(O_RDONLY) 探测"这个名字现在还能不能打开"——直接问内核，
//      而不是靠自己记计数器。
//   4. 文件描述符：`/proc/self/fd` 的目录项数。段/事件 fd 漏关会体现在这里；
//      堆和驻留集都看不见 fd。
//
// 典型用法（ChannelOptions opts 已备好）：
//     const auto mark = keel::test::TakeHeapMark();
//     for (int i = 0; i < 1000; ++i) { auto pub = keel::Publisher::Create(opts); }
//     const auto d = keel::test::MeasureSince(mark);
//     if (d.bytes != 0) std::printf("net %lld bytes\n", d.bytes);
//
// 结论必须带着这几条局限读：
//   1. 只看得到 glibc 的堆。自建 arena（大页、自研池）、第三方分配器、
//      mmap 的共享段都在视野之外："mallinfo2 没涨" ≠ "没有泄漏"。共享内存
//      段与 fd 请配合 3/4 一起看。
//   2. `bytes` 是**净**分配（存活字节数之差），不是分配总量：所以它不会被
//      中转分配干扰，但也就看不到"分配了又释放"的那类错误（use-after-free
//      之类要靠 ASan）。
//   3. glibc 的 tcache 会把刚 free 的块留在原地，mallinfo2 仍把它算作已分配。
//      因此一轮"全建全毁"之后净差值不一定精确等于 0，而是一个**常量水位**。
//      判定要用"翻倍迭代后是否也翻倍"（见 tests/leak_test.cc 的 1.5 倍规则），
//      不要断言恰好 0。
//   4. 段名是拼出来的：前缀改了、Sanitize 规则改了，探测口径就失效。测试要用
//      "创建后必须探测到"做自校验，不能只断言"销毁后探测不到"。
//   5. 进程退出会强制回收所有命名段与 fd，所以这套检查对"退出时才泄漏"天然
//      免疫；那类问题由 ASan/LSan 在退出时兜底（见 SanitizerActive）。
//
// 与 ASan / TSan 的关系：两者都自带分配器（TSan 同样接管 malloc/free），glibc
// 堆基本是空的，mallinfo2 差分在这种构建下没有意义（HeapTrackingAvailable()
// 因此返回 false）。这类构建请依赖 LSan / TSan 自己的报告，见
// scripts/leakcheck.sh 与 docs/30-sanitizers.md。UBSan 不接管分配器，不在此列。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// 接管分配器的消毒器检测：ASan 与 TSan 都会接管 malloc，使 mallinfo2 失效。
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
#define KEEL_TEST_MALLOC_SANITIZER 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
#define KEEL_TEST_MALLOC_SANITIZER 1
#endif
#endif
#ifndef KEEL_TEST_MALLOC_SANITIZER
#define KEEL_TEST_MALLOC_SANITIZER 0
#endif

#if defined(__linux__)
#include <dirent.h>
#include <fcntl.h>
#include <malloc.h>  // mallinfo2 / mallinfo
#include <sys/stat.h>
#include <unistd.h>
// POSIX 共享内存段（shm_open 在 POSIX 头里，不依赖 <sys/mman.h>，但一并带上
// 以便未来加 mmap 检查）。
#include <sys/mman.h>
#endif

namespace keel {
namespace test {

/// 堆状态快照。POD，只装两个数：glibc 堆的已分配字节 + 进程驻留字节。
/// 拷贝/传参都只做逐字节复制，不做任何分配（否则测量会污染自己）。
struct HeapMark {
    unsigned long long heap_bytes = 0;      // uordblks + hblkhd
    unsigned long long resident_bytes = 0;  // /proc/self/statm 的 resident
};

/// 一次测量的结果。bytes 与 resident_bytes 一起看：只有 bytes 涨往往是分配器
/// 水位；两者都涨才说明真的多了数据。blocks 只在有块计数的平台上有意义。
struct HeapDelta {
    long long bytes = 0;           // 净分配的字节数（存活字节数之差）
    long long blocks = 0;          // 净分配的块数；Linux 上恒为 0（见下）
    long long resident_bytes = 0;  // 驻留集差分（辅助信号，页粒度，噪声较大）
};

/// 记录当前堆状态。
///
/// mallinfo2() 是"读一眼当前 arena 统计"，没有失败通道；探测是不是真在工作，
/// 只能靠"故意分配已知字节数，看差值对不对"来正向验证（见 VerifyHeapProbe）。
/// 不要因为函数没报错就相信这一轮的 0。
inline HeapMark TakeHeapMark();

/// 返回自 mark 以来的堆差异字节数；0 表示没有净分配。
inline long long HeapDeltaSince(const HeapMark& mark);

/// 同上，但一次快照同时给出字节、块数与驻留集差分。
inline HeapDelta MeasureSince(const HeapMark& mark);

/// 当前存活的可跟踪字节数（绝对值，只用于报告基线，不宜做断言）。
inline long long HeapLiveBytes();

/// 当前进程的驻留集字节数（/proc/self/statm）。
inline long long ResidentBytes();

/// 堆字节差分是否可用。Linux/glibc 上为 true；ASan 等接管分配器的构建下为
/// false（此时只能靠消毒器自己的报告，见 SanitizerActive）。调用方必须据此
/// 跳过断言，而不是把"没测到"当成"没泄漏"。
inline bool HeapTrackingAvailable();

/// 是否有"存活块数"口径（glibc 的 mallinfo2 不暴露，恒为不可用）。
inline bool HeapBlocksAvailable();

/// 是否链了 AddressSanitizer/LeakSanitizer。为 true 时真正的泄漏判定权在
/// 消毒器手里：instrument 的差分只能当参考。
inline bool SanitizerActive();

/// 正向自检：分配 `bytes` 字节，测到的净增长必须 >= bytes，然后释放。
/// 返回测到的字节数（小于 `bytes` 或为负说明快照链路失效）。
inline long long VerifyHeapProbe(size_t bytes = 1024);

/// 登记一个**通道名**（不是段名），之后 OpenSegmentCount() / SegmentAlive()
/// 会盯着它。名字过长或登记表满时返回 false。
///
/// 为什么要登记：keel::pal 不暴露已打开段的表，进程内没有可枚举的"我开了哪些
/// 段"，所以只能盯住测试自己关心的那几个名字。这不是计数器而是**内核事实**——
/// 探测反映"这个名字现在还能不能打开"，比自增自减的计数器可信。
inline bool WatchSegment(const std::string& channel_name);

/// 已登记且当前仍存活的段数量。没有登记任何名字时返回 0。
inline size_t OpenSegmentCount();

/// 单个通道的共享内存段是否还活着（/dev/shm 里还能不能按名字打开）。
///
/// 局限：
///   - 名字拼接依赖 channel.h 的段前缀与 pal/shm_posix.cc 的 Sanitize 规则，
///     改了这里就永远返回 false。测试要用"创建后必须探测到"做自校验。
///   - POSIX 段是"名字 + 引用计数"的对象：还能打开说明这个名字还没被
///     shm_unlink；它不告诉你是谁漏的。
///   - 进程退出会回收所有段，因此它无法发现"只在异常结束时泄漏"的情况。
inline bool SegmentAlive(const std::string& channel_name);

/// 本进程当前打开的文件描述符数（/proc/self/fd 的目录项数）。段/事件/文件
/// fd 漏关会体现在这个数字上——堆完全看不到 fd。
inline size_t ProcessFdCount();

namespace detail {

constexpr size_t kMaxWatchedSegments = 16;
constexpr size_t kMaxSegmentNameBytes = 96;

#if defined(__linux__)

/// glibc 2.33 起有 mallinfo2（字段是 size_t，不会像 mallinfo 那样在 64 位
/// 大堆上回绕）。更老的 glibc 退回 mallinfo，字段是 int，只在小堆上可信，
/// 所以这里显式截断并注明。
#if defined(__GLIBC__) && ((__GLIBC__ * 100) + __GLIBC_MINOR__) >= 233
#define KEEL_TEST_HAVE_MALLINFO2 1
#else
#define KEEL_TEST_HAVE_MALLINFO2 0
#endif

/// 当前 glibc 堆里"已分配"的字节。uordblks：arena 内的已用字节（含 tcache
/// 扣着没还的空闲块）；hblkhd：走 mmap 的大块。两者相加才是完整口径。
inline unsigned long long ReadHeapBytes() {
#if KEEL_TEST_HAVE_MALLINFO2
    const struct mallinfo2 info = ::mallinfo2();
    return static_cast<unsigned long long>(info.uordblks) +
           static_cast<unsigned long long>(info.hblkhd);
#else
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wdeprecated-declarations"
    const struct mallinfo info = ::mallinfo();
#pragma GCC diagnostic pop
    return static_cast<unsigned long long>(info.uordblks) +
           static_cast<unsigned long long>(info.hblkhd);
#endif
}

/// 驻留集字节数。statm 的字段：size resident shared text lib data dt
/// （单位都是页）。读失败返回 0，调用方按"测不到"处理。
inline unsigned long long ReadResidentBytes() {
    std::FILE* file = std::fopen("/proc/self/statm", "r");
    if (file == nullptr)
        return 0;
    unsigned long long total_pages = 0;
    unsigned long long resident_pages = 0;
    const int parsed = std::fscanf(file, "%llu %llu", &total_pages, &resident_pages);
    std::fclose(file);
    if (parsed != 2)
        return 0;
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (page_size <= 0)
        return 0;
    return resident_pages * static_cast<unsigned long long>(page_size);
}

inline HeapMark Snapshot() {
    HeapMark mark;
    mark.heap_bytes = ReadHeapBytes();
    mark.resident_bytes = ReadResidentBytes();
    return mark;
}

/// 段名拼装：channel.h 的 SegmentName() + pal/shm_posix.cc 的 Sanitize()。
/// 两步都在这里复刻，任何一侧改动都会让探测恒 false——所以测试必须先用
/// "创建后能探测到"验证这条链路，再用它断言"销毁后探测不到"。
inline bool ShmNameIsOpen(const std::string& channel_name) {
    std::string body = "keel.ch.";
    body += channel_name;
    for (char& ch : body) {
        if (ch == '/')
            ch = '.';  // Sanitize：POSIX 段名里不能再有 '/'
        if (ch == '\0')
            return false;
    }
    const std::string sys_name = "/" + body;
    // O_RDONLY 足够：只是想问内核"这个名字还在不在"。0600 的段，属主同进程
    // 一定有读权限，不会因为权限误判成"已回收"。
    const int fd = ::shm_open(sys_name.c_str(), O_RDONLY, 0);
    if (fd < 0)
        return false;
    ::close(fd);
    return true;
}

inline size_t ReadOpenFdCount() {
    DIR* dir = ::opendir("/proc/self/fd");
    if (dir == nullptr)
        return 0;
    size_t count = 0;
    while (const struct dirent* entry = ::readdir(dir)) {
        // "." 与 ".." 不是 fd；目录自己的 fd 会稳定地多算 1，比较前后差值时
        // 自然抵消。
        if (entry->d_name[0] == '.' &&
            (entry->d_name[1] == '\0' || (entry->d_name[1] == '.' && entry->d_name[2] == '\0')))
            continue;
        ++count;
    }
    ::closedir(dir);
    return count;
}

#else  // !__linux__

// 非 Linux（macOS 等）：既没有 mallinfo2 也没有 /proc。保留接口形状，让调用方
// 走"测不到"分支，而不是编译不过。
inline unsigned long long ReadHeapBytes() {
    return 0;
}
inline unsigned long long ReadResidentBytes() {
    return 0;
}
inline HeapMark Snapshot() {
    return HeapMark{};
}
inline bool ShmNameIsOpen(const std::string&) {
    return false;
}
inline size_t ReadOpenFdCount() {
    return 0;
}

#endif  // __linux__

/// 用 POD 静态数组而不是 std::vector<std::string>：退出期静态容器仍占着堆，
/// 会被记成"泄漏"，而且它的析构与转储的先后没有保证。
struct SegmentRegistry {
    size_t count = 0;
    char names[kMaxWatchedSegments][kMaxSegmentNameBytes] = {};
};

inline SegmentRegistry& Registry() {
    static SegmentRegistry registry{};  // POD：无堆分配、无析构、无退出期噪声
    return registry;
}

}  // namespace detail

inline bool SanitizerActive() {
    return KEEL_TEST_MALLOC_SANITIZER != 0;
}

inline bool HeapTrackingAvailable() {
#if defined(__linux__)
    return !SanitizerActive();  // ASan/TSan 接管分配器后 glibc 堆是空的，差分无意义
#else
    return false;
#endif
}

inline bool HeapBlocksAvailable() {
    // glibc 的 mallinfo2 只给字节与 chunk 统计，不给"存活块数"。
    return false;
}

inline HeapMark TakeHeapMark() {
    return detail::Snapshot();
}

inline HeapDelta MeasureSince(const HeapMark& mark) {
    const HeapMark now = detail::Snapshot();
    HeapDelta delta;
    delta.bytes = static_cast<long long>(now.heap_bytes) - static_cast<long long>(mark.heap_bytes);
    delta.resident_bytes =
        static_cast<long long>(now.resident_bytes) - static_cast<long long>(mark.resident_bytes);
    delta.blocks = 0;
    return delta;
}

inline long long HeapDeltaSince(const HeapMark& mark) {
    return MeasureSince(mark).bytes;
}

inline long long HeapLiveBytes() {
    return static_cast<long long>(detail::ReadHeapBytes());
}

inline long long ResidentBytes() {
    return static_cast<long long>(detail::ReadResidentBytes());
}

inline long long VerifyHeapProbe(size_t bytes) {
#if defined(__linux__)
    if (SanitizerActive())
        return -1;  // ASan/TSan 的堆不在 mallinfo2 里，这个探针必然测不到
    const HeapMark mark = TakeHeapMark();
    void* block = std::malloc(bytes);
    if (block == nullptr)
        return -1;
    std::memset(block, 0x5A, bytes);  // 真写一遍，避免被优化成未使用的分配
    const long long observed = HeapDeltaSince(mark);
    std::free(block);
    return observed;
#else
    (void)bytes;
    return -1;
#endif
}

inline bool WatchSegment(const std::string& channel_name) {
    if (channel_name.empty() || channel_name.size() >= detail::kMaxSegmentNameBytes)
        return false;
    detail::SegmentRegistry& registry = detail::Registry();
    for (size_t i = 0; i < registry.count; ++i) {
        if (std::strcmp(registry.names[i], channel_name.c_str()) == 0)
            return true;  // 已经盯上了
    }
    if (registry.count >= detail::kMaxWatchedSegments)
        return false;
    std::memcpy(registry.names[registry.count], channel_name.data(), channel_name.size());
    registry.names[registry.count][channel_name.size()] = '\0';
    ++registry.count;
    return true;
}

inline size_t OpenSegmentCount() {
    const detail::SegmentRegistry& registry = detail::Registry();
    size_t alive = 0;
    for (size_t i = 0; i < registry.count; ++i) {
        if (SegmentAlive(registry.names[i]))
            ++alive;
    }
    return alive;
}

inline bool SegmentAlive(const std::string& channel_name) {
#if defined(__linux__)
    if (channel_name.empty())
        return false;
    return detail::ShmNameIsOpen(channel_name);
#else
    (void)channel_name;
    return false;  // 非 Linux 未实现：调用方必须先看 HeapTrackingAvailable()
#endif
}

inline size_t ProcessFdCount() {
#if defined(__linux__)
    return detail::ReadOpenFdCount();
#else
    return 0;
#endif
}

}  // namespace test
}  // namespace keel
