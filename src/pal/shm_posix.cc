// POSIX 实现：shm_open / ftruncate / mmap。
// 创建者负责 shm_unlink（析构时若仍是创建者会自动 unlink，见 pal/shm.h）。
//
// 本文件的可移植性要点（逐条对应 docs/22-posix-portability.md）：
//   - shm_open 的名字必须是"单个前导 '/' + 不含其它 '/'"；这里统一规范化，
//     否则层级名（如 "keel.ch.sensor/imu"）在 Linux 上直接 EINVAL。
//   - mmap 失败返回 MAP_FAILED（(void*)-1），不能和 nullptr 比较。
//   - Create 的每条失败路径都必须 shm_unlink，否则 /dev/shm 里的残留对象会让
//     下一次 O_CREAT|O_EXCL 永久失败（POSIX 命名对象有内核持久性，只有显式
//     shm_unlink 或重启才会消失）。
//   - 老 glibc（< 2.34）的 shm_open 在 librt 里，CMake 显式链接 rt。
//   - 本文件不含字节序/对齐假设：段基址由 mmap 保证页对齐（≥ alignof(max_align_t)），
//     段内布局由 dp::Ring 决定，pal 层只做映射。
//
// 已在真机（Linux, NAME_MAX=255）实测：
//   - 名字边界：body 254 字节可创建（含前导 '/' 共 255 = NAME_MAX），255 字节被拒；
//   - 创建者析构确实 shm_unlink：反复 Create/Open/析构后在 /dev/shm 无残段，
//     Open 的一方析构不会删掉别人还在用的段。

#include "keel/pal/shm.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#ifndef NAME_MAX
#define NAME_MAX 255  // POSIX 下限只有 14，Linux/macOS 都是 255
#endif

namespace keel {
namespace pal {
namespace {

// shm_open 的名字上限：最多 NAME_MAX 个字符，前导 '/' 计入（man 3 shm_open）。
constexpr size_t kNameMax = static_cast<size_t>(NAME_MAX);

// 把上层名字变成合法的 shm_open 名字主体（不含前导 '/'）：
//   - 丢掉调用方可能带的前导 '/'，让 "foo"、"/foo"、"//foo" 落到同一个命名空间；
//   - 内部 '/' 换成 '.'：POSIX 规定名字里不能再有 '/'，否则 EINVAL。
//     这里选择"改写"而不是"拒绝"，是为了让 "keel.ch.sensor/imu" 这类层级名
//     继续可用（代价：只差 '/' 与 '.' 的两个名字会撞名，见审计报告）。
//   - 含 '\0' 或超长的名字直接判为非法，不把错误留给 errno。
// 规范化是幂等的：Unlink() 可以用同一个函数从 name_ 复原系统名。
std::string Sanitize(const std::string& name) {
    std::string body;
    body.reserve(name.size());

    size_t i = 0;
    while (i < name.size() && name[i] == '/')
        ++i;
    for (; i < name.size(); ++i) {
        const char c = name[i];
        if (c == '\0')
            return {};
        body.push_back(c == '/' ? '.' : c);
    }

    if (body.empty() || body.size() + 1 > kNameMax)  // +1 = 前面补的 '/'
        return {};
    return body;
}

// shm_open 只接受 C 字符串：名字里不能有内嵌 '\0'（Sanitize 已挡掉）。
std::string SysName(const std::string& body) {
    return "/" + body;
}

// off_t 可能是 32 位（32 位 Linux 未定义 _FILE_OFFSET_BITS=64）：先拒绝溢出，
// 否则 ftruncate 会把大小截断成一个"看起来成功"的小段。
bool FitsOffT(size_t bytes) {
    return static_cast<std::uintmax_t>(bytes) <=
           static_cast<std::uintmax_t>(std::numeric_limits<off_t>::max());
}

}  // namespace

ShmSegment::~ShmSegment() {
    Unlink();  // 与 pal/shm.h 的契约一致：创建者析构时自动销毁名字
}

ShmSegment::ShmSegment(ShmSegment&& other) noexcept {
    *this = std::move(other);
}

ShmSegment& ShmSegment::operator=(ShmSegment&& other) noexcept {
    if (this != &other) {
        Unlink();  // 覆盖前先销毁自己持有的名字，否则 POSIX 上会泄漏段名
        name_ = std::move(other.name_);
        data_ = other.data_;
        size_ = other.size_;
        owner_ = other.owner_;
        fd_ = other.fd_;
        other.data_ = nullptr;
        other.size_ = 0;
        other.owner_ = false;
        other.fd_ = -1;
    }
    return *this;
}

std::optional<ShmSegment> ShmSegment::Create(const std::string& name, size_t bytes, bool hugepage) {
    const std::string body = Sanitize(name);
    if (body.empty() || bytes == 0 || !FitsOffT(bytes))
        return std::nullopt;

    const std::string sys = SysName(body);
    const int fd = ::shm_open(sys.c_str(), O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
        return std::nullopt;

    if (::ftruncate(fd, static_cast<off_t>(bytes)) != 0) {
        const int saved = errno;
        ::close(fd);
        ::shm_unlink(sys.c_str());  // 失败路径必须回收名字，否则段残留
        errno = saved;
        return std::nullopt;
    }

    int flags = MAP_SHARED;
    if (hugepage) {
#ifdef MAP_HUGETLB
        flags |= MAP_HUGETLB;
#ifdef MAP_HUGE_2MB
        flags |= MAP_HUGE_2MB;
#endif
#else
        ::close(fd);
        ::shm_unlink(sys.c_str());
        return std::nullopt;
#endif
    }
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, flags, fd, 0);
    if (p == MAP_FAILED) {  // 不能和 nullptr 比：MAP_FAILED 是 (void*)-1
        const int saved = errno;
        ::close(fd);
        ::shm_unlink(sys.c_str());
        errno = saved;
        return std::nullopt;
    }
    // 新建的 POSIX 段本来就全零（man 3 shm_open）；显式清零不依赖这一实现细节，
    // 也方便将来改用 O_TRUNC 复用已有对象。
    std::memset(p, 0, bytes);
    if (hugepage) {
        for (size_t off = 0; off < bytes; off += 4096) {
            static_cast<volatile char*>(p)[off] = static_cast<volatile char*>(p)[off];
        }
    }

    ShmSegment seg;
    seg.name_ = body;
    seg.data_ = p;
    seg.size_ = bytes;
    seg.owner_ = true;
    seg.fd_ = fd;
    return seg;
}

std::optional<ShmSegment> ShmSegment::Open(const std::string& name, size_t bytes, bool hugepage) {
    const std::string body = Sanitize(name);
    if (body.empty() || bytes == 0 || !FitsOffT(bytes))
        return std::nullopt;

    const std::string sys = SysName(body);
    const int fd = ::shm_open(sys.c_str(), O_RDWR, 0600);
    if (fd < 0)
        return std::nullopt;

    // 对象可能比请求的短（创建者 ftruncate 的大小不同、或是上一次崩溃留下的
    // 半截段）。先核对再 mmap：否则 mmap 会成功，首次访问越界页时收 SIGBUS，
    // 进程直接被杀，且没有任何错误码可查。
    struct stat st{};
    if (::fstat(fd, &st) != 0 || st.st_size < 0 ||
        static_cast<std::uintmax_t>(st.st_size) < static_cast<std::uintmax_t>(bytes)) {
        ::close(fd);
        return std::nullopt;
    }

    int flags = MAP_SHARED;
    if (hugepage) {
#ifdef MAP_HUGETLB
        flags |= MAP_HUGETLB;
#ifdef MAP_HUGE_2MB
        flags |= MAP_HUGE_2MB;
#endif
#else
        ::close(fd);
        return std::nullopt;
#endif
    }
    void* p = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, flags, fd, 0);
    if (p == MAP_FAILED) {
        const int saved = errno;
        ::close(fd);
        errno = saved;
        return std::nullopt;
    }

    ShmSegment seg;
    seg.name_ = body;
    seg.data_ = p;
    seg.size_ = bytes;
    seg.owner_ = false;
    seg.fd_ = fd;
    return seg;
}

bool ShmSegment::Protect(size_t offset, size_t length, bool read_only) {
    if (data_ == nullptr || length == 0 || offset > size_ || length > size_ - offset) {
        return false;
    }
    const int prot = read_only ? PROT_READ : (PROT_READ | PROT_WRITE);
    return ::mprotect(static_cast<char*>(data_) + offset, length, prot) == 0;
}

void ShmSegment::Unlink() {
    if (owner_ && !name_.empty())
        ::shm_unlink(SysName(name_).c_str());
    Close();
}

void ShmSegment::Close() {
    if (data_ != nullptr) {
        ::munmap(data_, size_);
        data_ = nullptr;
    }
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
    size_ = 0;
    owner_ = false;
}

}  // namespace pal
}  // namespace keel
