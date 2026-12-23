// Keel 端到端（E2E）校验：CRC-32C + 单调序号 + DataID。
//
// 规格见 docs/04-safety.md §2.4（AUTOSAR E2E Profile 1/11 的简化版）。
// 职责：在**应用层**检出消息的篡改、伪装源、丢失、重复、乱序——这些是链路层
// CRC（以太网 FCS、TCP 校验和）看不到的（docs/04-safety.md §2.4.1）。
// 不负责超时/死线监控：那不属于 E2E 库的职责，由上层 deadline 监控补齐
// （docs/04-safety.md §2.4.3）。
//
// 线上布局（固定 12 字节头 + 载荷，多字节字段一律**小端**）：
//
//   偏移  0 ..  3   crc       CRC-32C，覆盖 [seq, payload]，即偏移 [4, 12+len)
//                             （crc 字段自身不在输入里，其值不影响重算结果）
//   偏移  4 ..  7   seq       发送侧单调递增的 32 位序号（回绕）
//   偏移  8 ..  9   data_id   通道标识，用于检出"伪装"（来自错误源）
//   偏移 10 .. 11   length    载荷长度 0..65535
//   偏移 12 ..      payload
//
// 三条不变量（改动前必须先读）：
//   1. Header 只是**内存表示**；线上字节由 StoreLe*/LoadLe* 显式写出读入，
//      不做 memcpy 式的结构体重解释，避免端序、对齐与严格别名问题。
//   2. crc 字段自身不在 CRC 输入里：输入就是 [seq, payload]，即偏移 [4, 12+len)。
//      注意"跳过"与"喂 4 个零字节"对反射 CRC 不是同一件事，二者的结果不同；
//      本格式取前者（与规格写的覆盖区间一致，tests 的黄金向量把它钉死）。
//      收侧因此一遍扫过该区间即可，无需清零头部或复制整帧；对 crc 字段本身的
//      单比特翻转仍会被"存储值 != 重算值"检出，检出能力无损。
//   3. 序号比较全部用模 2^32 差值（seq - expected_），回绕天然正确，
//      不存在任何 `seq < expected_` 式的端序判断。
//
// CRC-32C 的三种实现（结果逐字节相同，tests 用 100 万条随机输入对拍）：
//   - byte-table：逐字节查表，可移植参考实现（理论 ~4–5 cycles/byte）；
//   - slice-by-8：8 张表、每轮 8 字节，纯 C 回退路径（~2 GB/s 量级）；
//   - hardware：x86 SSE4.2 crc32q（4 路并行 + GF(2) 移位矩阵合并）/
//     aarch64 CRC32X。运行期由 CPUID/HWCAP 选一次，之后只走函数指针；
//     没有硬件指令时自动退到 slice-by-8（不改变对外语义）。
//
// 本模块不依赖 PAL，不需要链接任何源文件。

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>

#if defined(__x86_64__)
#include <nmmintrin.h>
#elif defined(__aarch64__) && defined(__linux__)
#include <sys/auxv.h>
#endif

namespace keel {
namespace e2e {

/// CRC-32C 实现选择：只影响"用哪条路径算"，不影响结果。
enum class Crc32cKernel {
    kAuto,       ///< 硬件指令可用时走硬件，否则 slice-by-8（默认）
    kByteTable,  ///< 逐字节查表：可移植参考实现
    kSliceBy8,   ///< 软件切片：8 张表、每轮 8 字节
    kHardware,   ///< x86 SSE4.2 / aarch64 CRC 扩展；不可用时退化为 slice-by-8
};

/// 头部固定字节数。
constexpr size_t kHeaderSize = 12;

/// crc 字段的字节数：CRC 的有效输入从偏移 4 起，故收侧扫描起点 = 此值。
constexpr size_t kCrcFieldSize = 4;

/// 单帧载荷上限：length 字段只有 16 bit。
constexpr size_t kMaxPayloadSize = 0xFFFF;

/// 头部的内存表示（不是线上表示，见文件头注释）。
struct Header {
    uint32_t crc;      // 覆盖 [seq, payload]；本字段自身不参与计算
    uint32_t seq;      // 单调递增，用于检出丢失/重复/乱序
    uint16_t data_id;  // 通道标识，用于检出"伪装"
    uint16_t length;   // 载荷长度
};

static_assert(sizeof(Header) == kHeaderSize, "Header 必须恰好 12 字节，不允许填充");
static_assert(offsetof(Header, crc) == 0, "crc 必须位于偏移 0");
static_assert(offsetof(Header, seq) == 4, "seq 必须位于偏移 4");
static_assert(offsetof(Header, data_id) == 8, "data_id 必须位于偏移 8");
static_assert(offsetof(Header, length) == 10, "length 必须位于偏移 10");

namespace detail {

// 0x1EDC6F41（Castagnoli，正常形式）的反射形式。
constexpr uint32_t kCrc32cPolyReflected = 0x82F63B78u;

// CRC-32C 查表：256 × 4 B，由 constexpr 构造函数在**编译期**生成。
// 没有堆分配，没有运行期初始化顺序问题，也没有静态初始化竞态（1 KB 落在 .rdata）。
struct Crc32cTable {
    uint32_t entry[256];

    constexpr Crc32cTable() : entry() {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) {
                c = ((c & 1u) != 0u) ? ((c >> 1) ^ kCrc32cPolyReflected) : (c >> 1);
            }
            entry[i] = c;
        }
    }
};

inline constexpr Crc32cTable kCrc32cTable{};

// 编译期证据：若查表退化成运行期生成，这两条 static_assert 会直接编译失败。
// 首项是经典的 CRC-32C 表值，用它把"多项式/反射/位序"三者一起钉死。
static_assert(kCrc32cTable.entry[0] == 0x00000000u, "CRC-32C 查表必须在编译期生成");
static_assert(kCrc32cTable.entry[1] == 0xF26B8303u, "CRC-32C 查表多项式/反射形式错误");

// slicing-by-8 的 8 张表：entry[k][i] = 字节 i 之后接 k 个零字节的寄存器值。
// 8 × 256 × 4 B = 8 KB，编译期生成；entry[0] 就是上面的逐字节表。
struct Crc32cSliceTable {
    uint32_t entry[8][256];

    constexpr Crc32cSliceTable() : entry() {
        for (uint32_t i = 0; i < 256; ++i) {
            entry[0][i] = kCrc32cTable.entry[i];
        }
        for (int k = 1; k < 8; ++k) {
            for (uint32_t i = 0; i < 256; ++i) {
                entry[k][i] = (entry[k - 1][i] >> 8) ^ kCrc32cTable.entry[entry[k - 1][i] & 0xFFu];
            }
        }
    }
};

inline constexpr Crc32cSliceTable kCrc32cSliceTable{};

// 期望值由独立的 Python 参考实现算出（不是本文件生成器的自证）。
static_assert(kCrc32cSliceTable.entry[1][1] == 0x13A29877u, "slice-by-8 第 1 张表错误");
static_assert(kCrc32cSliceTable.entry[7][1] == 0x493C7D27u, "slice-by-8 第 7 张表错误");

// ---------------------------------------------------------------- 寄存器移位矩阵
//
// 多路并行 CRC 的合并要用到"把寄存器再喂 k 个零字节"这个线性变换（GF(2) 上的
// 32×32 矩阵）。level[k] 就是 k = 2^k 字节的变换，全部在编译期算好；单块的
// 合并只需 3 次矩阵-向量乘（~30 cycles），相对几十 KB 的 CRC 计算可忽略。
struct Crc32cShiftMatrix {
    uint32_t column[32];  // column[i] = 基向量 e_i 的像
};

constexpr uint32_t Crc32cShiftApply(const Crc32cShiftMatrix& m, uint32_t crc) {
    uint32_t out = 0;
    for (int i = 0; i < 32; ++i) {
        out ^= m.column[i] & (0u - ((crc >> i) & 1u));
    }
    return out;
}

struct Crc32cShiftTable {
    Crc32cShiftMatrix level[32];  // level[k]：移位 2^k 字节
};

constexpr Crc32cShiftTable Crc32cMakeShiftTable() {
    Crc32cShiftTable table{};
    // level[0]：逐字节算法喂一个零字节 = (crc >> 8) ^ table[crc & 0xFF]。
    for (int i = 0; i < 32; ++i) {
        const uint32_t high = (i < 8) ? 0u : (1u << (i - 8));
        const uint32_t low = (i < 8) ? (1u << i) : 0u;
        table.level[0].column[i] = high ^ kCrc32cTable.entry[low];
    }
    for (int k = 1; k < 32; ++k) {
        for (int i = 0; i < 32; ++i) {
            table.level[k].column[i] =
                Crc32cShiftApply(table.level[k - 1], table.level[k - 1].column[i]);
        }
    }
    return table;
}

inline constexpr Crc32cShiftTable kCrc32cShiftTable = Crc32cMakeShiftTable();

// 移位 1/2/4 字节时 e_0 的像（独立参考值：0x01 后依次再喂 0/1/3 个零字节）。
static_assert(kCrc32cShiftTable.level[0].column[0] == 0xF26B8303u, "移位矩阵 level[0] 错误");
static_assert(kCrc32cShiftTable.level[1].column[0] == 0x13A29877u, "移位矩阵 level[1] 错误");
static_assert(kCrc32cShiftTable.level[2].column[0] == 0xDD45AAB8u, "移位矩阵 level[2] 错误");
static_assert(kCrc32cShiftTable.level[3].column[0] == 0x493C7D27u, "移位矩阵 level[3] 错误");

// ---------------------------------------------------------------- 软件实现

/// 逐字节查表：可移植参考实现，也是所有硬件路径的判据。
inline uint32_t Crc32cByteTableRaw(uint32_t state, const uint8_t* p, size_t n) {
    uint32_t c = state;
    for (size_t i = 0; i < n; ++i) {
        c = (c >> 8) ^ kCrc32cTable.entry[(c ^ p[i]) & 0xFFu];
    }
    return c;
}

/// slicing-by-8：每轮吸收 8 字节；尾部不足 8 字节退回逐字节。
inline uint32_t Crc32cSliceBy8Raw(uint32_t state, const uint8_t* p, size_t n) {
    uint32_t c = state;
    while (n >= 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);  // 非对齐安全的 8 字节读
        const uint32_t lo = static_cast<uint32_t>(word) ^ c;
        const uint32_t hi = static_cast<uint32_t>(word >> 32);
        c = kCrc32cSliceTable.entry[7][lo & 0xFFu] ^ kCrc32cSliceTable.entry[6][(lo >> 8) & 0xFFu] ^
            kCrc32cSliceTable.entry[5][(lo >> 16) & 0xFFu] ^
            kCrc32cSliceTable.entry[4][(lo >> 24) & 0xFFu] ^
            kCrc32cSliceTable.entry[3][hi & 0xFFu] ^ kCrc32cSliceTable.entry[2][(hi >> 8) & 0xFFu] ^
            kCrc32cSliceTable.entry[1][(hi >> 16) & 0xFFu] ^
            kCrc32cSliceTable.entry[0][(hi >> 24) & 0xFFu];
        p += 8;
        n -= 8;
    }
    return Crc32cByteTableRaw(c, p, n);
}

// ---------------------------------------------------------------- 硬件实现
//
// 用函数级 target 属性（x86）或内联汇编（aarch64）把"一条硬件 CRC 指令"隔离在
// 单独的函数里：库的默认编译选项不必带 -msse4.2 / -march=...+crc，而慢路径
// 的代码也不会被编进硬件指令。运行期先探测再调用（见 Crc32cHardwareSupported）。

#if defined(__x86_64__)
// SSE4.2 crc32q：8 字节/次，但单链受 3 周期延迟限制（约 2.7 B/cycle），
// 所以大块走下面的 4 路并行。
__attribute__((target("sse4.2"))) inline uint32_t Crc32cSse42Raw(uint32_t state, const uint8_t* p,
                                                                 size_t n) {
    uint64_t crc = state;
    while (n >= 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);
        crc = _mm_crc32_u64(crc, word);
        p += 8;
        n -= 8;
    }
    uint32_t c = static_cast<uint32_t>(crc);
    while (n != 0) {
        c = _mm_crc32_u8(c, *p);
        ++p;
        --n;
    }
    return c;
}

/// 4 路并行：四条互不依赖的 CRC 链，把 crc32q 的延迟摊开。每路吸收 chunk 字节
/// （chunk 必须是 8 的倍数）；合并由调用方用移位矩阵完成。
__attribute__((target("sse4.2"))) inline void Crc32cSse42FourWayRaw(uint32_t state[4],
                                                                    const uint8_t* p,
                                                                    size_t chunk) {
    uint64_t a = state[0];
    uint64_t b = 0;
    uint64_t c = 0;
    uint64_t d = 0;
    const uint8_t* p1 = p + chunk;
    const uint8_t* p2 = p1 + chunk;
    const uint8_t* p3 = p2 + chunk;
    for (size_t i = 0; i < chunk; i += 8) {
        uint64_t w0;
        uint64_t w1;
        uint64_t w2;
        uint64_t w3;
        std::memcpy(&w0, p + i, 8);
        std::memcpy(&w1, p1 + i, 8);
        std::memcpy(&w2, p2 + i, 8);
        std::memcpy(&w3, p3 + i, 8);
        a = _mm_crc32_u64(a, w0);
        b = _mm_crc32_u64(b, w1);
        c = _mm_crc32_u64(c, w2);
        d = _mm_crc32_u64(d, w3);
    }
    state[0] = static_cast<uint32_t>(a);
    state[1] = static_cast<uint32_t>(b);
    state[2] = static_cast<uint32_t>(c);
    state[3] = static_cast<uint32_t>(d);
}
#elif defined(__aarch64__)
// ARMv8 CRC 扩展的 CRC32X（8 字节/次）。内联汇编而不是 __crc32cd 内建：后者
// 在 arm_acle.h 里是否声明取决于 __ARM_FEATURE_CRC32，而本文件不要求全局开
// -march=...+crc。.arch_extension 只影响汇编器；是否执行由 HWCAP 决定。
inline uint32_t Crc32cArmCrcRaw(uint32_t state, const uint8_t* p, size_t n) {
    uint32_t c = state;
    while (n >= 8) {
        uint64_t word;
        std::memcpy(&word, p, 8);
        __asm__(".arch_extension crc\n\tcrc32cx %w0, %w0, %1" : "+r"(c) : "r"(word));
        p += 8;
        n -= 8;
    }
    return Crc32cByteTableRaw(c, p, n);
}
#endif

/// 探测本 CPU 是否支持上面那条硬件 CRC 指令（只做一次实际探测）。
inline bool Crc32cDetectHardware() {
#if defined(__x86_64__)
    return __builtin_cpu_supports("sse4.2") != 0;
#elif defined(__aarch64__)
#if defined(__ARM_FEATURE_CRC32)
    return true;  // 编译期已要求 CRC 扩展：二进制只会在支持的 CPU 上运行
#elif defined(__linux__)
    // aarch64 的 HWCAP_CRC32 = bit 7；部分 libc 的 <sys/auxv.h> 不导出该宏。
    return (getauxval(AT_HWCAP) & (1ul << 7)) != 0;
#else
    return false;
#endif
#else
    return false;
#endif
}

/// 探测结果缓存：aarch64 上 getauxval 要几纳秒，没必要让每次强制 kHardware 都付。
inline bool Crc32cHardwareSupported() {
    static const bool supported = Crc32cDetectHardware();
    return supported;
}

/// 硬件加速路径：x86 用 4 路并行 + 移位矩阵合并；aarch64 的 CRC32X 单链已经
/// 打满 1 指令/cycle 的吞吐（Jetson 实测 ~19–20 GB/s），再加并行只会多付合并开销。
inline uint32_t Crc32cHardwareRaw(uint32_t state, const uint8_t* p, size_t n) {
#if defined(__x86_64__)
    if (n >= 1024) {
        while (true) {
            const size_t quarter = n / 4;
            if (quarter < 64) {
                break;  // 剩余不足 256 B，单链收尾
            }
            size_t chunk = 1;
            while (chunk < (static_cast<size_t>(1) << 30) && (chunk << 1) <= quarter) {
                chunk <<= 1;  // 取 2 的幂：移位矩阵只有 level[k]
            }
            int level = 0;
            for (size_t t = chunk; (t & 1u) == 0u; t >>= 1) {
                ++level;
            }
            while (n >= 4 * chunk) {
                uint32_t s[4] = {state, 0, 0, 0};
                Crc32cSse42FourWayRaw(s, p, chunk);
                // CRC 对寄存器是线性的：raw(c, A||B) = shift(raw(c, A), |B|) ^ raw(0, B)。
                // 逐段合并即得整块的寄存器值。
                const Crc32cShiftMatrix& m = kCrc32cShiftTable.level[level];
                uint32_t merged = s[0];
                for (int j = 1; j < 4; ++j) {
                    merged = Crc32cShiftApply(m, merged) ^ s[j];
                }
                state = merged;
                p += 4 * chunk;
                n -= 4 * chunk;
            }
        }
    }
    return Crc32cSse42Raw(state, p, n);
#elif defined(__aarch64__)
    return Crc32cArmCrcRaw(state, p, n);
#else
    return Crc32cSliceBy8Raw(state, p, n);
#endif
}

/// 选中的内核。函数内 static 的初始化线程安全，且只在首次调用时探测一次；
/// 之后每次调用只剩一次可预测的守卫检查 + 一次间接调用，热循环里没有分支。
using Crc32cKernelFn = uint32_t (*)(uint32_t state, const uint8_t* p, size_t n);

inline Crc32cKernelFn Crc32cSelectedKernel() {
    static const Crc32cKernelFn selected =
        Crc32cHardwareSupported() ? &Crc32cHardwareRaw : &Crc32cSliceBy8Raw;
    return selected;
}

// 以下四个函数是唯一允许接触线上字节的地方：显式小端，逐字节，无对齐假设。
inline uint32_t LoadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint16_t LoadLe16(const uint8_t* p) {
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0]) |
                                 static_cast<uint16_t>(static_cast<uint16_t>(p[1]) << 8));
}

inline void StoreLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void StoreLe16(uint8_t* p, uint16_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

/// CRC-32C 核心：state 是最终异或**之前**的寄存器值。
inline uint32_t Crc32cRaw(uint32_t state, const uint8_t* p, size_t n) {
    return Crc32cSelectedKernel()(state, p, n);
}

}  // namespace detail

/// CRC-32C（Castagnoli 多项式 0x1EDC6F41，反射形式 0x82F63B78）。
///
/// seed 的约定：返回值为"上一次调用的结果"，因此可以无缝拼接
///   Crc32c(a||b) == Crc32c(b, len_b, Crc32c(a, len_a))
/// seed = 0 时就是标准 CRC-32C（寄存器初值 0xFFFFFFFF，结果再异或 0xFFFFFFFF），
/// 故 Crc32c("123456789", 9) == 0xE3069283。
/// data 为 nullptr 或 len == 0 时不消耗任何字节，原样返回 seed。
inline uint32_t Crc32c(const void* data, size_t len, uint32_t seed = 0) {
    if (data == nullptr || len == 0) {
        return seed;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    return detail::Crc32cRaw(seed ^ 0xFFFFFFFFu, p, len) ^ 0xFFFFFFFFu;
}

/// 用指定实现计算 CRC-32C：语义与 Crc32c 完全一致（同一个 seed 约定）。
///
/// 存在的目的是"跨实现/跨架构对拍"与基准：kHardware 在没有硬件指令的机器上
/// 自动退化为 slice-by-8，因此任何平台上都可以调用。
inline uint32_t Crc32cWithKernel(Crc32cKernel kernel, const void* data, size_t len,
                                 uint32_t seed = 0) {
    if (data == nullptr || len == 0) {
        return seed;
    }
    const uint8_t* p = static_cast<const uint8_t*>(data);
    const uint32_t state = seed ^ 0xFFFFFFFFu;
    uint32_t raw;
    switch (kernel) {
        case Crc32cKernel::kByteTable:
            raw = detail::Crc32cByteTableRaw(state, p, len);
            break;
        case Crc32cKernel::kSliceBy8:
            raw = detail::Crc32cSliceBy8Raw(state, p, len);
            break;
        case Crc32cKernel::kHardware:
            raw = detail::Crc32cHardwareSupported() ? detail::Crc32cHardwareRaw(state, p, len)
                                                    : detail::Crc32cSliceBy8Raw(state, p, len);
            break;
        case Crc32cKernel::kAuto:
        default:
            raw = detail::Crc32cRaw(state, p, len);
            break;
    }
    return raw ^ 0xFFFFFFFFu;
}

/// 实现名（日志/报告用）。
inline const char* Crc32cKernelName(Crc32cKernel kernel) {
    switch (kernel) {
        case Crc32cKernel::kAuto:
            return "auto";
        case Crc32cKernel::kByteTable:
            return "byte-table";
        case Crc32cKernel::kSliceBy8:
            return "slice-by-8";
        case Crc32cKernel::kHardware:
            return "hardware";
    }
    return "unknown";
}

/// kAuto 实际选中的后端："x86-sse4.2" / "aarch64-crc32" / "slice-by-8"。
/// 跨架构对拍时把它一并打印，用来证明数据到底走了哪条路径。
inline const char* Crc32cBackendName() {
#if defined(__x86_64__)
    return detail::Crc32cHardwareSupported() ? "x86-sse4.2" : "slice-by-8";
#elif defined(__aarch64__)
    return detail::Crc32cHardwareSupported() ? "aarch64-crc32" : "slice-by-8";
#else
    return "slice-by-8";
#endif
}

/// kAuto 实际选中的内核（kHardware 或 kSliceBy8）。
inline Crc32cKernel Crc32cActiveKernel() {
    return detail::Crc32cHardwareSupported() ? Crc32cKernel::kHardware : Crc32cKernel::kSliceBy8;
}

/// Crc32cThroughput() 的返回值：吞吐、单次耗时与自校验值。
struct Crc32cThroughputResult {
    double gb_per_second = 0.0;  ///< 10^9 字节/秒
    double ns_per_call = 0.0;    ///< 单次 Crc32c 调用（len 字节）的平均墙钟时间
    size_t reps = 0;             ///< 实际调用次数
    uint32_t checksum = 0;       ///< 链式调用最后的 CRC（防止编译器把循环优化掉）
};

/// 基准入口：对 data[0..len) 连续做 min_seconds 秒的 CRC，返回吞吐。
///
/// 调用方自备缓冲区（本函数不分配内存）。种子链式传递，所以每次调用都在算一个
/// 不同的 CRC；checksum 可用于确认循环真的执行过。每批至少 1 MB 再读一次时钟，
/// 避免 steady_clock 的 ~20 ns 开销摊进 1 KB 档。
inline Crc32cThroughputResult Crc32cThroughput(Crc32cKernel kernel, const void* data, size_t len,
                                               double min_seconds = 0.05) {
    Crc32cThroughputResult result;
    if (data == nullptr || len == 0 || min_seconds <= 0.0) {
        return result;
    }
    size_t batch = (1024u * 1024u) / len;
    if (batch == 0) {
        batch = 1;
    }
    uint32_t crc = 0;
    size_t reps = 0;
    double elapsed = 0.0;
    const auto start = std::chrono::steady_clock::now();
    while (elapsed < min_seconds) {
        for (size_t i = 0; i < batch; ++i) {
            crc = Crc32cWithKernel(kernel, data, len, crc);
        }
        reps += batch;
        elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    }
    result.gb_per_second = static_cast<double>(reps) * static_cast<double>(len) / elapsed / 1e9;
    result.ns_per_call = elapsed * 1e9 / static_cast<double>(reps);
    result.reps = reps;
    result.checksum = crc;
    return result;
}

/// 发送侧：把 Header + payload 写进 out，返回写入的总字节数（12 + len）。
///
/// 失败返回 0，不写任何字节。失败条件：
///   - out 为空
///   - len > 0xFFFF（length 字段放不下，必须由上层分片）
///   - len > 0 但 payload 为空
///   - out_cap < 12 + len
inline size_t Seal(uint8_t* out, size_t out_cap, const void* payload, size_t len, uint16_t data_id,
                   uint32_t seq) {
    if (out == nullptr) {
        return 0;
    }
    if (len > kMaxPayloadSize) {
        return 0;
    }
    if (len != 0 && payload == nullptr) {
        return 0;
    }
    const size_t total = kHeaderSize + len;
    if (out_cap < total) {
        return 0;
    }

    detail::StoreLe32(out + 0, 0);  // crc 占位：它本身不参与计算，收侧亦然
    detail::StoreLe32(out + 4, seq);
    detail::StoreLe16(out + 8, data_id);
    detail::StoreLe16(out + 10, static_cast<uint16_t>(len));
    if (len != 0) {
        std::memcpy(out + kHeaderSize, payload, len);
    }

    // 覆盖 [4, 12+len)：seq + data_id + length + payload。length 也在覆盖范围内，
    // 因此"改小 length 把尾部藏起来"同样会破坏 CRC。
    const uint32_t crc = Crc32c(out + 4, total - 4);
    detail::StoreLe32(out, crc);
    return total;
}

/// 载荷已经位于 `frame + 12`。只填写 12 字节头并就地计算 CRC，不再拷贝载荷。
///
/// 覆盖范围与 `Seal` 相同：`[4, 12+len)`。成功时二者逐字节相同。
/// 失败返回 0，并且不改动 `frame`（校验失败发生在写头之前）。
/// 失败条件：
///   - frame 为空
///   - len > 0xFFFF
///   - frame_cap < 12 + len
inline size_t SealInPlace(uint8_t* frame, size_t frame_cap, size_t len, uint16_t data_id,
                          uint32_t seq) {
    if (frame == nullptr) {
        return 0;
    }
    if (len > kMaxPayloadSize) {
        return 0;
    }
    const size_t total = kHeaderSize + len;
    if (frame_cap < total) {
        return 0;
    }

    detail::StoreLe32(frame + 0, 0);
    detail::StoreLe32(frame + 4, seq);
    detail::StoreLe16(frame + 8, data_id);
    detail::StoreLe16(frame + 10, static_cast<uint16_t>(len));
    const uint32_t crc = Crc32c(frame + 4, total - 4);
    detail::StoreLe32(frame, crc);
    return total;
}

enum class Verdict {
    kOk,         // 校验通过、序号连续
    kBadCrc,     // CRC 不符
    kBadDataId,  // data_id 不符（伪装）
    kLost,       // 序号跳跃（丢失）
    kDuplicate,  // 序号重复
    kReordered,  // 序号倒退
    kTruncated,  // 长度不足
};

/// 判定名，用于日志与 DTC 上报（docs/04-safety.md §2.4.3 第 4 条的联动）。
inline const char* VerdictName(Verdict v) {
    switch (v) {
        case Verdict::kOk:
            return "kOk";
        case Verdict::kBadCrc:
            return "kBadCrc";
        case Verdict::kBadDataId:
            return "kBadDataId";
        case Verdict::kLost:
            return "kLost";
        case Verdict::kDuplicate:
            return "kDuplicate";
        case Verdict::kReordered:
            return "kReordered";
        case Verdict::kTruncated:
            return "kTruncated";
    }
    return "unknown";
}

/// 接收侧：维护 expected_seq（下一帧应有的序号），对每一帧给出判定。
///
/// 判定优先级与理由：
///   1. 长度自洽（frame_len == 12 + length）—— 连帧边界都不可信，谈不上别的
///   2. data_id 身份 —— **先于** CRC：伪装源要检出的是"这帧不属于本通道"，
///      而改坏的 data_id 无论 CRC 成立与否都该报 kBadDataId；反过来若先验 CRC，
///      任何 data_id 字段的位翻转都会退化成 kBadCrc，伪装就失去独立信号
///   3. CRC 完整性 —— 先于序号：CRC 不过的帧其 seq 字段同样不可信，
///      不能拿它去推进状态机（否则一次位翻转就能把接收端拖到任意序号）
///   4. 序号状态机 —— 模 2^32 差值判连续/丢失/重复/倒退
///
/// 状态机语义（只有被接受的新帧才推进 expected_）：
///   seq == expected_              → kOk，expected_ = seq + 1
///   seq - expected_ ∈ [1, 2^31)   → kLost，expected_ = seq + 1（本帧数据可用）
///   seq - expected_ == 0xFFFFFFFF → kDuplicate，不推进
///   其余（倒退 > 1 帧）           → kReordered，不推进
///
/// kLost 也重新锚定（resync）：一次丢帧若不让 expected_ 前进，之后的每一帧都会
/// 永远报 kLost，状态机就失去分辨力。丢帧的深度由上层计数器/日志统计，
/// 而"是否采纳 kLost 这一帧"由调用方决定。
///
/// payload / payload_len 仅在 kOk 与 kLost（帧完整且是新帧）时写出，
/// 其余判定一律置 nullptr / 0，避免重放或损坏的数据被当成新样本消费。
class Checker {
public:
    explicit Checker(uint16_t data_id, uint32_t initial_seq = 0)
        : data_id_(data_id), expected_(initial_seq) {}

    Verdict Verify(const void* frame, size_t frame_len, const uint8_t** payload,
                   size_t* payload_len) {
        if (payload != nullptr) {
            *payload = nullptr;
        }
        if (payload_len != nullptr) {
            *payload_len = 0;
        }

        if (frame == nullptr || frame_len < kHeaderSize) {
            return Verdict::kTruncated;
        }
        const uint8_t* p = static_cast<const uint8_t*>(frame);

        // 长度必须严格自洽。多出来的尾部字节不在 CRC 覆盖范围内，若放行就等于
        // 留了一条不受保护的旁路；少字节则连 length 声明的载荷都读不到。
        const uint16_t length = detail::LoadLe16(p + 10);
        if (frame_len != kHeaderSize + static_cast<size_t>(length)) {
            return Verdict::kTruncated;
        }

        if (detail::LoadLe16(p + 8) != data_id_) {
            return Verdict::kBadDataId;
        }

        if (detail::LoadLe32(p) != Crc32c(p + 4, frame_len - 4)) {
            return Verdict::kBadCrc;
        }

        const uint32_t seq = detail::LoadLe32(p + 4);
        const uint32_t delta = seq - expected_;  // 模 2^32，回绕天然正确

        if (delta == 0xFFFFFFFFu) {
            return Verdict::kDuplicate;  // 正是上一条被接受的帧
        }
        if (delta >= 0x80000000u) {
            return Verdict::kReordered;  // 倒退超过 1 帧
        }

        // delta == 0 为按序到达；delta ∈ [1, 2^31) 为前向跳跃（丢帧）。
        // 两者都是可用的新帧，故都交出载荷并推进 expected_。
        expected_ = seq + 1;  // seq == 0xFFFFFFFF 时回绕为 0
        if (payload != nullptr) {
            *payload = p + kHeaderSize;
        }
        if (payload_len != nullptr) {
            *payload_len = static_cast<size_t>(length);
        }
        return (delta == 0) ? Verdict::kOk : Verdict::kLost;
    }

    /// 下一帧应有的序号（诊断/日志用）。
    uint32_t expected_seq() const { return expected_; }

private:
    uint16_t data_id_;
    uint32_t expected_;
};

}  // namespace e2e
}  // namespace keel
