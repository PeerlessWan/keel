// Keel 三个外部输入入口（e2e / config / recorder）模糊测试的共享工具。
//
// 本文件只被 tests/fuzz_*.cc 使用，header-only，不依赖第三方库。
//
// 提供的工具：
//   1. 确定性伪随机数 Rng（xorshift64*，不用 rand()）；
//   2. 三类变异算子：完全随机字节、位翻转、结构破坏；
//   3. FUZZ_CHECK 断言 + 失败记录（seed / 迭代号 / 策略 / 输入 hexdump）；
//   4. C++ 异常兜底 + 未处理信号的上下文打印；
//   5. 统一的迭代循环、统计与摘要输出。
//
// 确定性的定义（重要）：
//   第 N 个迭代用的随机源是 Rng(DeriveSeed(seed, N))，即"输入序列"是
//   (seed, N) 的纯函数，与执行顺序、并发度、机器状态都无关。只要 seed 相同，
//   同一个 N 必然产生同样的输入字节；因此失败报告里的 seed + 迭代号足以复现。
//
// 崩溃兜底的边界：
//   C++ 异常可以捕住后接着跑，并在失败记录里带上完整复现信息（含输入字节）。
//   硬件异常（SIGSEGV / SIGFPE / SIGBUS / SIGABRT）在 Linux 上没有可恢复的
//   等价物：处理器只负责把当前迭代的 seed / 迭代号 / 策略写到 stderr，然后
//   复位为默认动作并重新 raise，进程照常以信号退出（ctest 记为崩溃，核心转储
//   仍然有效）。因此这类问题不会进入 kMaxNotes 列表。

#pragma once

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <string>
#include <unistd.h>
#include <vector>

namespace fuzz {

// ---------------------------------------------------------------- 常量

/// 失败/崩溃记录最多保留多少条（避免一个系统性 bug 刷屏）。
inline constexpr size_t kMaxNotes = 200;

/// 失败输出里展示的输入字节数上限。
inline constexpr size_t kHexLimit = 64;

/// 三类变异策略的数量。
inline constexpr size_t kStrategyCount = 3;

// ---------------------------------------------------------------- 确定性 PRNG

/// splitmix64：把任意 seed 打散成互不相关的 64 位值。
inline uint64_t SplitMix64(uint64_t value) {
    uint64_t mixed = value + 0x9E3779B97F4A7C15ull;
    mixed = (mixed ^ (mixed >> 30)) * 0xBF58476D1CE4E5B9ull;
    mixed = (mixed ^ (mixed >> 27)) * 0x94D049BB133111EBull;
    return mixed ^ (mixed >> 31);
}

/// 第 iteration 个迭代的随机种子：与执行顺序、并发度无关的纯函数。
inline uint64_t DeriveSeed(uint64_t seed, uint64_t iteration) {
    return SplitMix64(seed ^ SplitMix64(iteration * 0x9E3779B97F4A7C15ull + 0xD1B54A32D192ED03ull));
}

/// xorshift64* 伪随机数发生器。
///
/// 为什么不用 rand()：std::rand 的实现随 CRT 版本/平台变化，同一个 seed 在不同
/// 机器上产生的序列不一样，与"同 seed 复现"的要求冲突。xorshift64* 只有一行
/// 移位/异或/乘法，跨平台逐位一致。
class Rng {
public:
    explicit Rng(uint64_t seed) : state_(SplitMix64(seed)) {
        if (state_ == 0) {
            state_ = 0x9E3779B97F4A7C15ull;  // xorshift 的状态不能为 0
        }
    }

    uint64_t Next64() {
        uint64_t value = state_;
        value ^= value >> 12;
        value ^= value << 25;
        value ^= value >> 27;
        state_ = value;
        return value * 0x2545F4914F6CDD1Dull;
    }

    uint32_t Next32() { return static_cast<uint32_t>(Next64() >> 32); }

    /// [0, bound) 上的均匀取值；bound == 0 时返回 0。
    size_t Below(size_t bound) {
        if (bound <= 1) {
            return 0;
        }
        return static_cast<size_t>(Next64() % static_cast<uint64_t>(bound));
    }

    /// [low, high] 闭区间上的均匀取值。
    size_t InRange(size_t low, size_t high) {
        if (high <= low) {
            return low;
        }
        return low + Below(high - low + 1);
    }

    /// 以 percent% 的概率返回 true。
    bool Percent(size_t percent) { return Below(100) < percent; }

private:
    uint64_t state_;
};

// ---------------------------------------------------------------- 变异策略

enum class Strategy {
    kRandomBytes = 0,  // 完全随机输入
    kBitFlip = 1,      // 从合法样本出发翻 1..4 个 bit
    kStructure = 2,    // 截断 / 插入 / 删除 / 长度字段改大改小
};

inline const char* StrategyName(Strategy strategy) {
    switch (strategy) {
        case Strategy::kRandomBytes:
            return "random-bytes";
        case Strategy::kBitFlip:
            return "bit-flip";
        case Strategy::kStructure:
            return "structure";
    }
    return "unknown";
}

/// 长度字段的位置描述，供结构破坏算子改大/改小用。
///
///   e2e 帧：length 在偏移 10（2 字节），总长 = body_offset(12) + length
///   recorder 记录：frame_size 在文件内偏移 12（4 字节），总长 = 16 + frame_size
struct InputLayout {
    size_t length_offset = 0;
    size_t length_width = 0;
    size_t body_offset = 0;
};

inline uint64_t LoadLe(const uint8_t* data, size_t width) {
    uint64_t value = 0;
    for (size_t index = 0; index < width && index < 8; ++index) {
        value |= static_cast<uint64_t>(data[index]) << (8 * index);
    }
    return value;
}

inline void StoreLe(uint8_t* data, size_t width, uint64_t value) {
    for (size_t index = 0; index < width && index < 8; ++index) {
        data[index] = static_cast<uint8_t>((value >> (8 * index)) & 0xFFull);
    }
}

/// 完全随机字节；长度分布偏向短输入（短输入最容易踩到边界判断）。
inline std::vector<uint8_t> RandomBytes(Rng& rng, size_t max_len) {
    size_t length = 0;
    const size_t bucket = rng.Below(10);
    if (bucket < 6) {
        length = rng.Below(max_len / 4 + 2);  // 大部分很短
    } else if (bucket < 9) {
        length = rng.InRange(0, max_len);
    } else {
        length = rng.InRange(max_len, max_len * 2 + 1);  // 偶尔超长
    }
    std::vector<uint8_t> bytes(length, 0);
    for (size_t index = 0; index < length; ++index) {
        bytes[index] = static_cast<uint8_t>(rng.Next32() & 0xFFu);
    }
    return bytes;
}

/// 完全随机字节，但字符从给定字母表里取（用于文本格式的模糊测试）。
inline std::vector<uint8_t> RandomText(Rng& rng, size_t max_len, const char* alphabet) {
    const size_t alphabet_size = (alphabet == nullptr) ? 0 : std::strlen(alphabet);
    if (alphabet_size == 0) {
        return RandomBytes(rng, max_len);
    }
    const size_t length = rng.Below(max_len + 1);
    std::vector<uint8_t> bytes(length, 0);
    for (size_t index = 0; index < length; ++index) {
        if (rng.Percent(6)) {
            // 少量真正的随机字节：非法 UTF-8 / 控制字符也要覆盖到
            bytes[index] = static_cast<uint8_t>(rng.Next32() & 0xFFu);
        } else {
            bytes[index] = static_cast<uint8_t>(alphabet[rng.Below(alphabet_size)]);
        }
    }
    return bytes;
}

/// 翻转 1..max_bits 个**互不相同**的 bit，返回实际翻转数。
///
/// flipped_bit（可选）按 (字节偏移 << 3 | 位序号) 记录被翻转的位置，调用方可用它
/// 判断"哪一条记录被改坏了"。
inline size_t FlipBits(Rng& rng, std::vector<uint8_t>* bytes, size_t max_bits,
                       std::vector<size_t>* flipped_bits = nullptr) {
    if (bytes == nullptr || bytes->empty() || max_bits == 0) {
        return 0;
    }
    const size_t total_bits = bytes->size() * 8;
    const size_t wanted = std::min(rng.InRange(1, max_bits), total_bits);
    std::vector<size_t> chosen;
    chosen.reserve(wanted);
    for (size_t attempt = 0; attempt < wanted * 8 && chosen.size() < wanted; ++attempt) {
        const size_t bit = rng.Below(total_bits);
        if (std::find(chosen.begin(), chosen.end(), bit) == chosen.end()) {
            chosen.push_back(bit);
        }
    }
    for (size_t bit : chosen) {
        (*bytes)[bit / 8] ^= static_cast<uint8_t>(1u << (bit % 8));
        if (flipped_bits != nullptr) {
            flipped_bits->push_back(bit);
        }
    }
    return chosen.size();
}

enum class StructureOp {
    kTruncate = 0,
    kInsert = 1,
    kDelete = 2,
    kGrowLength = 3,
    kShrinkLength = 4,
};

inline const char* StructureOpName(StructureOp op) {
    switch (op) {
        case StructureOp::kTruncate:
            return "truncate";
        case StructureOp::kInsert:
            return "insert";
        case StructureOp::kDelete:
            return "delete";
        case StructureOp::kGrowLength:
            return "grow-length";
        case StructureOp::kShrinkLength:
            return "shrink-length";
    }
    return "unknown";
}

inline size_t MaxValueOfWidth(size_t width) {
    if (width == 0) {
        return 0;
    }
    if (width >= 8) {
        return static_cast<size_t>(~0ull);
    }
    return static_cast<size_t>((1ull << (8 * width)) - 1ull);
}

/// 结构破坏：截断 / 插入 / 删除 / 长度字段改大改小。
///
/// 长度字段"改大"时，一半概率同时把缓冲区扩到与新长度自洽（这样长度自洽检查
/// 会放行，必须靠 CRC/内容检查兜住），一半概率只改字段（长度自洽检查就应该拦住）。
inline StructureOp MutateStructure(Rng& rng, std::vector<uint8_t>* bytes, const InputLayout& layout,
                                   size_t max_extra_bytes = 4096) {
    if (bytes == nullptr) {
        return StructureOp::kTruncate;
    }
    const bool has_length_field =
        layout.length_width != 0 && bytes->size() >= layout.length_offset + layout.length_width;
    size_t roll = rng.Below(has_length_field ? 6 : 4);
    if (!has_length_field && roll >= 2) {
        roll += 2;  // 没有长度字段时跳过 grow/shrink
    }
    switch (roll) {
        case 0: {  // 截断（含截到 0；保证真的变短，不退化成 no-op）
            const size_t keep = bytes->empty() ? 0 : rng.Below(bytes->size());
            bytes->resize(keep);
            return StructureOp::kTruncate;
        }
        case 1: {  // 插入
            const size_t count = rng.InRange(1, 8);
            const size_t at = rng.Below(bytes->size() + 1);
            std::vector<uint8_t> inserted(count, 0);
            for (size_t index = 0; index < count; ++index) {
                inserted[index] = static_cast<uint8_t>(rng.Next32() & 0xFFu);
            }
            bytes->insert(bytes->begin() + static_cast<std::ptrdiff_t>(at), inserted.begin(),
                          inserted.end());
            return StructureOp::kInsert;
        }
        case 2: {  // 删除
            if (bytes->empty()) {
                return StructureOp::kDelete;
            }
            const size_t at = rng.Below(bytes->size());
            const size_t count = rng.InRange(1, std::min<size_t>(8, bytes->size() - at));
            bytes->erase(bytes->begin() + static_cast<std::ptrdiff_t>(at),
                         bytes->begin() + static_cast<std::ptrdiff_t>(at + count));
            return StructureOp::kDelete;
        }
        case 3: {  // 删除一段较大的区间（模拟整条记录丢失）
            if (bytes->size() < 4) {
                return StructureOp::kDelete;
            }
            const size_t at = rng.Below(bytes->size() / 2);
            const size_t count = rng.InRange(1, bytes->size() / 2);
            const size_t end = std::min(bytes->size(), at + count);
            bytes->erase(bytes->begin() + static_cast<std::ptrdiff_t>(at),
                         bytes->begin() + static_cast<std::ptrdiff_t>(end));
            return StructureOp::kDelete;
        }
        case 4: {  // 长度字段改大
            const size_t old_value = static_cast<size_t>(
                LoadLe(bytes->data() + layout.length_offset, layout.length_width));
            size_t new_value = old_value + rng.InRange(1, 512);
            if (rng.Percent(20)) {
                new_value = MaxValueOfWidth(layout.length_width);  // 极值：0xFFFF / 0xFFFFFFFF
            }
            const size_t cap = MaxValueOfWidth(layout.length_width);
            if (new_value > cap) {
                new_value = cap;
            }
            StoreLe(bytes->data() + layout.length_offset, layout.length_width, new_value);
            // 一半概率把缓冲区也扩到自洽长度，逼 CRC/内容检查出面拦截
            const size_t consistent_total = layout.body_offset + new_value;
            if (consistent_total > bytes->size() && rng.Percent(50) &&
                consistent_total <= bytes->size() + max_extra_bytes) {
                bytes->resize(consistent_total, 0);
            }
            return StructureOp::kGrowLength;
        }
        default: {  // 长度字段改小
            const size_t old_value = static_cast<size_t>(
                LoadLe(bytes->data() + layout.length_offset, layout.length_width));
            if (old_value == 0) {
                // 长度已经是 0，改小没有可改的余地；退化成截断，保证输入真的变了
                // （否则这个分支会静默变成 no-op，让"变异后仍被接受"的检查失去意义）。
                const size_t keep = bytes->empty() ? 0 : rng.Below(bytes->size());
                bytes->resize(keep);
                return StructureOp::kTruncate;
            }
            const size_t new_value = rng.Below(old_value);
            StoreLe(bytes->data() + layout.length_offset, layout.length_width, new_value);
            const size_t consistent_total = layout.body_offset + new_value;
            if (consistent_total < bytes->size() && rng.Percent(50)) {
                bytes->resize(consistent_total, 0);
            }
            return StructureOp::kShrinkLength;
        }
    }
}

// ---------------------------------------------------------------- hexdump

inline std::string HexDump(const uint8_t* data, size_t size, size_t limit = kHexLimit,
                           const char* indent = "       ") {
    std::string text;
    if (size == 0) {
        text += std::string(indent) + "(空输入)\n";
        return text;
    }
    const size_t shown = std::min(size, limit);
    char line[128];
    for (size_t offset = 0; offset < shown; offset += 16) {
        const size_t count = std::min<size_t>(16, shown - offset);
        std::string bytes;
        std::string ascii;
        for (size_t index = 0; index < count; ++index) {
            const uint8_t byte = data[offset + index];
            std::snprintf(line, sizeof line, "%02X ", static_cast<unsigned int>(byte));
            bytes += line;
            ascii.push_back((byte >= 0x20 && byte < 0x7F) ? static_cast<char>(byte) : '.');
        }
        bytes.resize(16 * 3 - 1, ' ');
        std::snprintf(line, sizeof line, "%s%04X  %s |%s|", indent,
                      static_cast<unsigned int>(offset & 0xFFFFu), bytes.c_str(), ascii.c_str());
        text += line;
        text += '\n';
    }
    if (shown < size) {
        std::snprintf(line, sizeof line, "%s... 共 %zu 字节，仅显示前 %zu 字节\n", indent, size,
                      shown);
        text += line;
    }
    return text;
}

// ---------------------------------------------------------------- 失败记录与上下文

struct Note {
    uint64_t iteration = 0;
    uint64_t sequence = 0;
    std::string text;
};

struct Context {
    uint64_t seed = 0;
    uint64_t iteration = 0;
    Strategy strategy = Strategy::kRandomBytes;
    const char* operation = "";
    const uint8_t* input = nullptr;
    size_t input_size = 0;
};

struct Totals {
    uint64_t iterations = 0;
    size_t per_strategy[kStrategyCount] = {0, 0, 0};
    size_t failures = 0;    // 断言失败条数
    size_t exceptions = 0;  // C++ 异常
};

inline Context g_context;
inline Totals g_totals;
inline std::vector<Note> g_notes;
inline uint64_t g_note_sequence = 0;

/// 开始一个新迭代：设定上下文（seed / 迭代号 / 策略）。
inline void BeginIteration(uint64_t seed, uint64_t iteration, Strategy strategy) {
    g_context.seed = seed;
    g_context.iteration = iteration;
    g_context.strategy = strategy;
    g_context.operation = "";
    g_context.input = nullptr;
    g_context.input_size = 0;
}

/// 设定本迭代的输入字节（失败报告里会打印它）。
inline void SetInput(const uint8_t* data, size_t size) {
    g_context.input = data;
    g_context.input_size = size;
}

/// 追加一条记录（内部使用）。
inline void AddNote(std::string text) {
    if (g_notes.size() >= kMaxNotes) {
        return;
    }
    Note note;
    note.iteration = g_context.iteration;
    note.sequence = g_note_sequence++;
    note.text = std::move(text);
    g_notes.push_back(std::move(note));
}

/// 失败信息的公共前缀：seed / 迭代号 / 策略 / 具体算子。
inline std::string NoteHeader() {
    std::string header;
    header += "seed=" + std::to_string(g_context.seed);
    header += " iter=" + std::to_string(g_context.iteration);
    header += " strategy=";
    header += StrategyName(g_context.strategy);
    if (g_context.operation != nullptr && g_context.operation[0] != '\0') {
        header += " op=";
        header += g_context.operation;
    }
    return header;
}

/// 记录一条断言失败。宏 FUZZ_CHECK / FUZZ_CHECK_MSG 会调用它。
inline void Fail(const char* file, int line, const std::string& expression,
                 const std::string& detail = std::string()) {
    ++g_totals.failures;
    std::string text = "[FAIL] " + NoteHeader() + "\n";
    text += "       断言: " + expression + "\n";
    text += "       位置: " + std::string(file) + ":" + std::to_string(line) + "\n";
    if (!detail.empty()) {
        text += "       详情: " + detail + "\n";
    }
    text += "       输入: " + std::to_string(g_context.input_size) + " 字节\n";
    text += HexDump(g_context.input, g_context.input_size);
    AddNote(std::move(text));
}

// ---------------------------------------------------------------- 崩溃兜底

enum class GuardResult {
    kOk = 0,
    kCppException = 2,  // 被测代码抛出的 C++ 异常
};

/// 一次目标调用的参数：各 fuzzer 提供 execute，共享工具负责兜底。
struct Invocation {
    void (*execute)(void* state, const uint8_t* input, size_t size) = nullptr;
    void* state = nullptr;
    const uint8_t* input = nullptr;
    size_t size = 0;
};

inline Invocation g_invocation;
inline bool g_cpp_exception = false;
inline std::string g_exception_text;

/// 真正调用被测代码的最内层函数：C++ 异常在这里就地捕获，不外泄。
inline void InvokeTarget(void*) {
    try {
        g_invocation.execute(g_invocation.state, g_invocation.input, g_invocation.size);
    } catch (const std::exception& error) {
        g_cpp_exception = true;
        g_exception_text = error.what();
    } catch (...) {
        g_cpp_exception = true;
        g_exception_text = "未知的 C++ 异常";
    }
}

/// 在兜底保护下执行一次目标调用。
inline GuardResult RunGuarded(const Invocation& invocation) {
    g_invocation = invocation;
    g_cpp_exception = false;
    g_exception_text.clear();
    InvokeTarget(nullptr);
    if (g_cpp_exception) {
        return GuardResult::kCppException;
    }
    return GuardResult::kOk;
}

/// 跑一次受保护的调用：崩溃 / C++ 异常都记成一条带复现信息的记录。
/// 返回 true 表示被测代码正常返回（不代表断言都通过）。
inline bool RunGuardedCase(const Invocation& invocation) {
    const GuardResult result = RunGuarded(invocation);
    const uint8_t* input = invocation.input;
    const size_t size = invocation.size;
    if (result == GuardResult::kCppException) {
        ++g_totals.exceptions;
        std::string text = "[EXCEPTION] " + NoteHeader() + "\n       原因: C++ 异常 \"" +
                           g_exception_text + "\"\n";
        text += "       输入: " + std::to_string(size) + " 字节\n";
        text += HexDump(input, size);
        AddNote(std::move(text));
        return false;
    }
    return true;
}

namespace detail {

/// 十进制写入（只用于信号处理器：不分配、不调用 libc 的格式化函数）。
inline char* AppendDecimal(char* out, char* end, unsigned long long value) {
    char digits[20];
    int count = 0;
    do {
        digits[count++] = static_cast<char>('0' + static_cast<int>(value % 10));
        value /= 10;
    } while (value != 0 && count < 20);
    while (count > 0 && out < end) {
        *out++ = digits[--count];
    }
    return out;
}

/// 原样写入一段文本，越界即停。
inline char* AppendText(char* out, char* end, const char* text) {
    while (*text != '\0' && out < end) {
        *out++ = *text++;
    }
    return out;
}

}  // namespace detail

/// 未处理信号的处理器：把当前迭代的上下文写一行到 stderr，然后让默认动作生效
/// （SA_RESETHAND 已把处理器复位，重新 raise 后进程以该信号退出）。
/// 处理器内只做 async-signal-safe 的事：write() + 自写的十进制转换。
inline void CrashHandler(int signal_number) {
    char buffer[192];
    char* const end = buffer + sizeof(buffer);
    char* out = buffer;
    out = detail::AppendText(out, end, "\n[fuzz] 未处理信号 ");
    out = detail::AppendDecimal(out, end, static_cast<unsigned long long>(signal_number));
    out = detail::AppendText(out, end, "；seed=");
    out = detail::AppendDecimal(out, end, g_context.seed);
    out = detail::AppendText(out, end, " iter=");
    out = detail::AppendDecimal(out, end, g_context.iteration);
    out = detail::AppendText(out, end, " strategy=");
    out = detail::AppendText(out, end, StrategyName(g_context.strategy));
    out = detail::AppendText(out, end, "\n");
    const ssize_t ignored = ::write(STDERR_FILENO, buffer, static_cast<size_t>(out - buffer));
    (void)ignored;
}

/// 安装未处理信号处理器（每个 fuzzer 的 main 开头调用一次）。
/// SA_RESETHAND：处理一次后自动复位为默认动作，不需要在处理器里再改 disposition。
inline void InstallCrashHandler() {
    const int signals[] = {SIGSEGV, SIGFPE, SIGBUS, SIGABRT};
    for (const int signal_number : signals) {
        struct sigaction action {};
        action.sa_handler = &CrashHandler;
        ::sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESETHAND;
        (void)::sigaction(signal_number, &action, nullptr);
    }
}

// ---------------------------------------------------------------- 迭代主循环

/// 一个迭代的两个钩子。
struct CaseHooks {
    /// 生成第 iteration 个输入；可以设置 g_context.operation 描述具体算子。
    void (*prepare)(Rng& rng, Strategy strategy, std::vector<uint8_t>* input,
                    void* state) = nullptr;
    /// 调用被测接口并断言。在 C++ 异常兜底内执行。
    void (*execute)(void* state, const uint8_t* input, size_t size) = nullptr;
    void* state = nullptr;
};

// ---------------------------------------------------------------- 统计与输出

class Stopwatch {
public:
    Stopwatch() : start_(Clock::now()) {}
    double Milliseconds() const {
        return static_cast<double>(
                   std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start_)
                       .count()) /
               1000.0;
    }

private:
    using Clock = std::chrono::steady_clock;
    Clock::time_point start_;
};

/// 打印失败/崩溃记录（按迭代号顺序）。
inline void PrintNotes() {
    std::stable_sort(g_notes.begin(), g_notes.end(), [](const Note& left, const Note& right) {
        if (left.iteration != right.iteration) {
            return left.iteration < right.iteration;
        }
        return left.sequence < right.sequence;
    });
    for (const Note& note : g_notes) {
        std::fputs(note.text.c_str(), stdout);
    }
    std::fflush(stdout);
}

/// 打印统一的摘要。返回退出码：有失败/崩溃/异常则 1，否则 0。
inline int PrintSummary(const char* name, uint64_t seed, uint64_t iters, double elapsed_ms) {
    std::printf("\n---- %s 摘要 ----\n", name);
    std::printf("seed=%llu  iters=%llu  耗时=%.1f ms", static_cast<unsigned long long>(seed),
                static_cast<unsigned long long>(iters), elapsed_ms);
    if (g_totals.iterations != 0) {
        std::printf("（每迭代 %.2f us）",
                    elapsed_ms * 1000.0 / static_cast<double>(g_totals.iterations));
    }
    std::printf("\n");
    std::printf("变异命中：");
    for (size_t index = 0; index < kStrategyCount; ++index) {
        std::printf("%s%s=%zu", index == 0 ? "" : "  ", StrategyName(static_cast<Strategy>(index)),
                    g_totals.per_strategy[index]);
    }
    std::printf("\n");
    std::printf("断言失败=%zu  C++ 异常=%zu\n", g_totals.failures, g_totals.exceptions);
    const size_t bad = g_totals.failures + g_totals.exceptions;
    if (bad == 0) {
        std::printf("结果：PASS（未发现崩溃或断言失败）\n");
        return 0;
    }
    std::printf("结果：FAIL（%zu 处问题，复现信息见上面的 [FAIL]/[CRASH] 记录）\n", bad);
    return 1;
}

// ---------------------------------------------------------------- 命令行

struct Options {
    uint64_t iters = 50000;
    uint64_t seed = 12345;
    bool help = false;
    bool valid = true;
    std::string error;
};

inline bool ParseDecimal(const char* text, uint64_t* value) {
    if (text == nullptr || *text == '\0') {
        return false;
    }
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0') {
        return false;
    }
    *value = static_cast<uint64_t>(parsed);
    return true;
}

/// 解析 `--iters N --seed S`（两个都可省略，默认 50000 / 12345）。
inline Options ParseOptions(int argc, char** argv) {
    Options options;
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "-h" || argument == "--help") {
            options.help = true;
            continue;
        }
        if (argument == "--iters" || argument == "--seed") {
            if (index + 1 >= argc) {
                options.valid = false;
                options.error = argument + " 后面缺少数值";
                return options;
            }
            uint64_t value = 0;
            if (!ParseDecimal(argv[index + 1], &value)) {
                options.valid = false;
                options.error = argument + " 的取值 \"" + argv[index + 1] + "\" 不是十进制整数";
                return options;
            }
            ++index;
            if (argument == "--iters") {
                options.iters = value;
            } else {
                options.seed = value;
            }
            continue;
        }
        options.valid = false;
        options.error = "未知参数 \"" + argument + "\"";
        return options;
    }
    if (options.iters == 0) {
        options.valid = false;
        options.error = "--iters 必须大于 0";
    }
    return options;
}

// ---------------------------------------------------------------- 主循环实现

inline Totals RunCases(const Options& options, const CaseHooks& hooks) {
    std::vector<uint8_t> input;
    for (uint64_t iteration = 0; iteration < options.iters; ++iteration) {
        const Strategy strategy = static_cast<Strategy>(iteration % kStrategyCount);
        Rng rng(DeriveSeed(options.seed, iteration));
        BeginIteration(options.seed, iteration, strategy);
        ++g_totals.iterations;
        ++g_totals.per_strategy[static_cast<size_t>(strategy)];

        input.clear();
        if (hooks.prepare != nullptr) {
            hooks.prepare(rng, strategy, &input, hooks.state);
        }
        SetInput(input.data(), input.size());

        Invocation invocation;
        invocation.execute = hooks.execute;
        invocation.state = hooks.state;
        invocation.input = input.data();
        invocation.size = input.size();
        (void)RunGuardedCase(invocation);
    }
    return g_totals;
}

}  // namespace fuzz

// ---------------------------------------------------------------- 断言宏

/// 断言；失败时记录 seed / 迭代号 / 策略 / 输入 hexdump，但**不中断**本迭代。
/// 会在失败后继续访问出参的地方，请改用显式 if 提前 return。
#define FUZZ_CHECK(cond)                             \
    do {                                             \
        if (!(cond)) {                               \
            ::fuzz::Fail(__FILE__, __LINE__, #cond); \
        }                                            \
    } while (0)

/// 带补充信息的断言；detail 是 std::string 表达式。
#define FUZZ_CHECK_MSG(cond, detail)                           \
    do {                                                       \
        if (!(cond)) {                                         \
            ::fuzz::Fail(__FILE__, __LINE__, #cond, (detail)); \
        }                                                      \
    } while (0)

/// 无条件记一条失败（用于"走到这里就是错"的分支）。
#define FUZZ_FAIL(detail) ::fuzz::Fail(__FILE__, __LINE__, "走到这里就是错", (detail))
