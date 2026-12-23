// Keel 三个 fuzz 的"长时间跑"驱动（tests/fuzz_*.cc 共用）。
//
// 与 fuzz_common.h 的分工：
//   fuzz_common.h 负责**单迭代**的东西：确定性 RNG、变异算子、断言记录、信号兜底、
//   摘要。本文件负责**长时间跑**才需要的东西：
//     1. 扩展 CLI：--iters / --seed / --time / --corpus / --replay / --demo-crash；
//     2. 失败语料：断言失败或 C++ 异常时，把输入字节 + 复现信息写进
//        build/fuzz/corpus/<module>/<seed>.bin；
//     3. 崩溃报告：在 fuzz_common 的信号兜底**之外链式**补一份完整调用栈，并把
//        当前输入字节写进语料目录。它不替换 fuzz::CrashHandler：处理器里先调用
//        fuzz::CrashHandler（保留原样的 seed / iter / strategy 行），再追加栈。
//        因此 fuzz_common.h 的兜底逻辑一个字都没有改。
//     4. 时间上限、每 5 秒一行的进度、以及跑完统一打印的
//        "迭代数 / 耗时 / 迭代每秒钟 / 发现的问题数"。
//
// 确定性约定（与 fuzz_common.h 一致）：
//   第 N 个迭代的输入由 DeriveSeed(seed, N) 唯一决定。--time 只决定"跑到哪里停"，
//   不影响前缀；所以 --seed S --iters N 可以精确重放任意前缀，失败报告里的
//   seed + 迭代号足以复现。--replay FILE 则直接重放语料里的字节（不经过变异）。
//
// 崩溃报告的边界：
//   信号处理器里只能做 async-signal-safe 的事：write()、open()、close()、自写的
//   十进制转换。backtrace_symbols_fd() 严格来说不在 POSIX 的 async-signal-safe
//   名单里（glibc 实现通常可用），这是为了"崩溃时能看到完整栈"付出的代价；
//   即使它卡住，进程也已经不在正常路径上，外壳的 timeout 会兜住。

#pragma once

#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include <execinfo.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <filesystem>
#include <set>

#include "fuzz_common.h"

namespace fuzz {

// ---------------------------------------------------------------- 常量

/// 进度输出间隔：每 5 秒一行（写 stderr，不污染 stdout 的摘要）。
inline constexpr double kProgressIntervalMs = 5000.0;

/// 一次运行最多保存多少个失败输入，避免系统性 bug 把磁盘写满。
inline constexpr size_t kMaxSavedInputs = 256;

/// 崩溃时拼路径用的缓冲区大小。
inline constexpr size_t kCrashPathBytes = 640;

/// 崩溃处理器的备用栈大小（栈溢出型 SIGSEGV 必须靠它才能跑起来）。
inline constexpr size_t kAltStackBytes = 64u * 1024u;

/// 崩溃时打印的调用栈深度上限。
inline constexpr int kCrashFrames = 64;

// ---------------------------------------------------------------- 选项

struct LongOptions {
    uint64_t iters = 50000;
    uint64_t seed = 12345;
    uint64_t time_seconds = 0;  ///< 0 = 不限制；与 iters 先到为准
    bool help = false;
    bool valid = true;
    bool plain_crash = false;  ///< true = 只装 fuzz_common 的兜底（验证用）
    bool replay = false;
    std::string replay_path;
    std::string demo_crash;  ///< "segv" / "fpe" / "abort"；空 = 正常跑
    std::string corpus_root = "build/fuzz/corpus";
    std::string program = "fuzz";
    std::string error;
};

inline void PrintLongUsage(const char* program) {
    std::printf("用法：%s [选项]\n", program);
    std::printf("  --iters N       迭代次数上限（默认 50000）\n");
    std::printf("  --seed  S       随机种子（默认 12345）；同一 seed 的输入序列逐字节可复现\n");
    std::printf("  --time  S       时间上限（秒，0 = 不限，默认 0）；与 --iters 先到为准\n");
    std::printf("  --corpus DIR    失败语料根目录（默认 build/fuzz/corpus）；实际写入 DIR/<module>/\n");
    std::printf("  --replay FILE   只把 FILE 的字节喂给被测代码一次（复现语料，不进入迭代循环）\n");
    std::printf("  --demo-crash=M  自检崩溃兜底：M=segv|fpe|abort，主动崩溃一次后退出\n");
    std::printf("  --plain-crash   不装补充崩溃报告：只保留 fuzz_common 的 seed 打印\n");
    std::printf("  -h, --help      显示本帮助\n");
}

/// 解析扩展 CLI。未知参数 / 缺值 / 非法值都会把 valid 置 false，error 给出原因。
inline LongOptions ParseLongOptions(int argc, char** argv) {
    LongOptions options;
    if (argc > 0 && argv[0] != nullptr && argv[0][0] != '\0') {
        options.program = argv[0];
    }
    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "-h" || argument == "--help") {
            options.help = true;
            continue;
        }
        if (argument == "--plain-crash") {
            options.plain_crash = true;
            continue;
        }
        if (argument == "--corpus" || argument == "--replay" || argument == "--demo-crash") {
            if (index + 1 >= argc) {
                options.valid = false;
                options.error = argument + " 后面缺少数值";
                return options;
            }
            const std::string value = argv[++index];
            if (value.empty()) {
                options.valid = false;
                options.error = argument + " 的取值不能为空";
                return options;
            }
            if (argument == "--corpus") {
                options.corpus_root = value;
            } else if (argument == "--replay") {
                options.replay = true;
                options.replay_path = value;
            } else {
                options.demo_crash = value;
            }
            continue;
        }
        if (argument.rfind("--demo-crash=", 0) == 0) {
            options.demo_crash = argument.substr(std::strlen("--demo-crash="));
            if (options.demo_crash.empty()) {
                options.valid = false;
                options.error = "--demo-crash= 后面缺少模式（segv / fpe / abort）";
                return options;
            }
            continue;
        }
        if (argument == "--iters" || argument == "--seed" || argument == "--time") {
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
            } else if (argument == "--seed") {
                options.seed = value;
            } else {
                options.time_seconds = value;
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
        return options;
    }
    if (options.demo_crash != "segv" && options.demo_crash != "fpe" &&
        options.demo_crash != "abort") {
        if (!options.demo_crash.empty()) {
            options.valid = false;
            options.error = "--demo-crash 只接受 segv / fpe / abort，收到 \"" +
                            options.demo_crash + "\"";
            return options;
        }
    }
    if (options.replay && !options.demo_crash.empty()) {
        options.valid = false;
        options.error = "--replay 与 --demo-crash 不能同时使用";
    }
    return options;
}

// ---------------------------------------------------------------- 小工具

/// FNV-1a 64：语料去重与指纹（只用于同一进程内的相等判断，不做安全用途）。
inline uint64_t HashBytes(const std::vector<uint8_t>& bytes) {
    uint64_t hash = 1469598103934665603ull;
    for (const uint8_t byte : bytes) {
        hash ^= static_cast<uint64_t>(byte);
        hash *= 1099511628211ull;
    }
    return hash;
}

/// /proc/loadavg 的第一行；读不到时返回 "n/a"。记录负载是高负载下解释
/// "迭代/秒"下降的依据（正确性不受影响）。
inline std::string ReadLoadAverage() {
    std::FILE* file = std::fopen("/proc/loadavg", "rb");
    if (file == nullptr) {
        return "n/a";
    }
    char buffer[128] = {};
    const size_t got = std::fread(buffer, 1, sizeof buffer - 1, file);
    (void)std::fclose(file);
    std::string text(buffer, got);
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
        text.pop_back();
    }
    return text;
}

/// 读整个文件；失败时 error 给出原因。
inline bool ReadWholeFile(const std::string& path, std::vector<uint8_t>* bytes,
                          std::string* error) {
    bytes->clear();
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        *error = "无法打开 \"" + path + "\"：" + std::strerror(errno);
        return false;
    }
    uint8_t chunk[8192];
    for (;;) {
        const size_t got = std::fread(chunk, 1, sizeof chunk, file);
        if (got != 0) {
            bytes->insert(bytes->end(), chunk, chunk + got);
        }
        if (got < sizeof chunk) {
            break;
        }
    }
    const bool failed = std::ferror(file) != 0;
    (void)std::fclose(file);
    if (failed) {
        *error = "读取 \"" + path + "\" 失败";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 语料

/// 崩溃处理器的全局状态。只在 Corpus::Prepare 里写、在信号处理器里读，
/// 因此必须是静态存储期：信号处理器里不能分配、不能加锁。
namespace long_detail {

/// 语料目录前缀（以 '/' 结尾）与崩溃报告文件描述符；信号处理器只读它们。
inline char g_crash_dir_prefix[512] = {};
inline int g_crash_log_fd = -1;

/// 备用信号栈：栈溢出型 SIGSEGV 时普通栈已经不可用，必须切到这块内存。
alignas(16) inline char g_alt_stack[kAltStackBytes] = {};

/// 往 fd 写满一段字节（write 可能短写）。
inline void WriteAll(int fd, const void* data, size_t size) {
    const uint8_t* cursor = static_cast<const uint8_t*>(data);
    size_t left = size;
    while (left > 0 && fd >= 0) {
        const ssize_t wrote = ::write(fd, cursor, left);
        if (wrote <= 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        cursor += static_cast<size_t>(wrote);
        left -= static_cast<size_t>(wrote);
    }
}

inline char* AppendU64(char* out, char* end, uint64_t value) {
    return detail::AppendDecimal(out, end, static_cast<unsigned long long>(value));
}

/// 把当前输入写到 <dir>/<seed>.bin；已存在（同一 seed 之前失败过）时退化成
/// <dir>/<seed>-iter<N>-crash.bin。返回写成功的路径（失败时为空串）。
inline std::string SaveCrashInput() {
    std::string saved;
    if (g_crash_dir_prefix[0] == '\0') {
        return saved;
    }
    const uint8_t* input = g_context.input;
    const size_t input_size = g_context.input_size;

    char path[kCrashPathBytes];
    char* const end = path + sizeof(path) - 1;
    char* out = path;
    out = detail::AppendText(out, end, g_crash_dir_prefix);
    out = AppendU64(out, end, g_context.seed);
    out = detail::AppendText(out, end, ".bin");
    *out = '\0';

    int fd = ::open(path, O_WRONLY | O_CREAT | O_EXCL, 0644);
    if (fd < 0) {
        out = path;
        out = detail::AppendText(out, end, g_crash_dir_prefix);
        out = AppendU64(out, end, g_context.seed);
        out = detail::AppendText(out, end, "-iter");
        out = AppendU64(out, end, g_context.iteration);
        out = detail::AppendText(out, end, "-crash.bin");
        *out = '\0';
        fd = ::open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    }
    if (fd < 0) {
        return saved;
    }
    if (input != nullptr && input_size > 0) {
        WriteAll(fd, input, input_size);
    }
    (void)::close(fd);
    saved.assign(path, static_cast<size_t>(out - path));
    return saved;
}

/// 链式崩溃处理器：
///   1. 先调用 fuzz::CrashHandler 打印 seed / iter / strategy（保留 fuzz_common 行为）；
///   2. 把当前输入字节落到语料目录；
///   3. 把 signal / seed / iter / op / 输入路径 + 完整调用栈写到 stderr 与 crash-report.log；
///   4. 复位默认动作并重新 raise，保持"以信号退出 + 可产生核心转储"的语义。
inline void ChainCrashHandler(int signal_number) {
    static volatile sig_atomic_t entered = 0;
    if (entered != 0) {
        ::signal(signal_number, SIG_DFL);
        ::raise(signal_number);
        return;
    }
    entered = 1;

    fuzz::CrashHandler(signal_number);
    const std::string input_path = SaveCrashInput();

    char header[384];
    char* const end = header + sizeof(header);
    char* out = header;
    out = detail::AppendText(out, end, "\n[fuzz] 崩溃上下文：signal=");
    out = AppendU64(out, end, static_cast<uint64_t>(signal_number));
    out = detail::AppendText(out, end, " seed=");
    out = AppendU64(out, end, g_context.seed);
    out = detail::AppendText(out, end, " iter=");
    out = AppendU64(out, end, g_context.iteration);
    out = detail::AppendText(out, end, " strategy=");
    out = detail::AppendText(out, end, StrategyName(g_context.strategy));
    if (g_context.operation != nullptr && g_context.operation[0] != '\0') {
        out = detail::AppendText(out, end, " op=");
        out = detail::AppendText(out, end, g_context.operation);
    }
    out = detail::AppendText(out, end, " 输入字节=");
    out = AppendU64(out, end, static_cast<uint64_t>(g_context.input_size));
    if (!input_path.empty()) {
        out = detail::AppendText(out, end, " 已保存到=");
        out = detail::AppendText(out, end, input_path.c_str());
    } else {
        out = detail::AppendText(out, end, " （语料目录不可用，未保存）");
    }
    out = detail::AppendText(out, end, "\n[fuzz] 调用栈（地址偏移可用 addr2line 还原）：\n");

    WriteAll(STDERR_FILENO, header, static_cast<size_t>(out - header));
    WriteAll(g_crash_log_fd, header, static_cast<size_t>(out - header));

    void* frames[kCrashFrames] = {};
    const int count = ::backtrace(frames, kCrashFrames);
    if (count > 0) {
        ::backtrace_symbols_fd(frames, count, STDERR_FILENO);
        if (g_crash_log_fd >= 0) {
            ::backtrace_symbols_fd(frames, count, g_crash_log_fd);
        }
    }

    // SA_RESETHAND 已在进入处理器时把动作复位；这里再显式复位一次，然后重新
    // raise。信号在当前处理器返回后按默认动作投递，进程以该信号退出。
    ::signal(signal_number, SIG_DFL);
    ::raise(signal_number);
}

}  // namespace long_detail

/// 失败语料目录：<root>/<module>/{<seed>.bin, <seed>.failures.txt, crash-report.log}。
///
/// 命名约定（与任务要求一致）：每个 seed 的**第一个**失败输入存成 <seed>.bin；
/// 同一 seed 后续的、内容不同的失败输入存成 <seed>-iter<N>.bin（不覆盖第一个）。
/// 崩溃由信号处理器写 <seed>.bin（O_EXCL，已存在则退化成
/// <seed>-iter<N>-crash.bin），详细栈追加到 crash-report.log。
class Corpus {
public:
    Corpus(std::string module, const LongOptions& options)
        : root_(options.corpus_root), module_(std::move(module)), program_(options.program) {}

    Corpus(const Corpus&) = delete;
    Corpus& operator=(const Corpus&) = delete;

    /// 建目录 + 打开崩溃报告文件；失败时 error() 给出原因，调用方应退出 2。
    bool Prepare() {
        namespace fs = std::filesystem;
        dir_ = root_ + "/" + module_;
        std::error_code error;
        (void)fs::create_directories(dir_, error);
        if (error) {
            error_ = "无法创建语料目录 \"" + dir_ + "\"：" + error.message();
            return false;
        }
        if (dir_.size() + 2 > sizeof long_detail::g_crash_dir_prefix) {
            error_ = "语料目录路径过长（上限 " +
                     std::to_string(sizeof long_detail::g_crash_dir_prefix - 2) + " 字节）：\"" +
                     dir_ + "\"";
            return false;
        }
        std::memcpy(long_detail::g_crash_dir_prefix, dir_.c_str(), dir_.size());
        long_detail::g_crash_dir_prefix[dir_.size()] = '/';
        long_detail::g_crash_dir_prefix[dir_.size() + 1] = '\0';

        const std::string log_path = dir_ + "/crash-report.log";
        long_detail::g_crash_log_fd =
            ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
        if (long_detail::g_crash_log_fd < 0) {
            error_ = "无法打开崩溃报告 \"" + log_path + "\"：" + std::strerror(errno);
            return false;
        }
        return true;
    }

    /// 保存一次断言失败 / C++ 异常的输入。first_note 是本次执行前 g_notes 的大小，
    /// 用它取出本次新追加的失败记录（可能为空：kMaxNotes 已达上限）。
    bool SaveFailure(const Context& context, const std::vector<uint8_t>& input,
                     size_t first_note) {
        if (saved_ + skipped_ >= kMaxSavedInputs) {
            if (!limit_noted_) {
                limit_noted_ = true;
                std::fprintf(stderr, "[corpus] 已保存 %zu 个输入，达到上限 %zu；后续失败只记录在 stdout\n",
                             saved_, kMaxSavedInputs);
            }
            return false;
        }
        const uint64_t hash = HashBytes(input);
        if (!hashes_.insert(hash).second) {
            ++skipped_;
            return false;
        }

        std::string name = std::to_string(context.seed) + ".bin";
        std::string path = dir_ + "/" + name;
        if (::access(path.c_str(), F_OK) == 0 || seed_used_) {
            name = std::to_string(context.seed) + "-iter" + std::to_string(context.iteration) +
                   ".bin";
            path = dir_ + "/" + name;
        }
        std::FILE* file = std::fopen(path.c_str(), "wb");
        if (file == nullptr) {
            ++failed_;
            std::fprintf(stderr, "[corpus] 无法写入 \"%s\"：%s\n", path.c_str(),
                         std::strerror(errno));
            return false;
        }
        bool written = input.empty() || std::fwrite(input.data(), 1, input.size(), file) ==
                                           input.size();
        if (std::fclose(file) != 0) {
            written = false;
        }
        if (!written) {
            ++failed_;
            std::fprintf(stderr, "[corpus] 写入 \"%s\" 失败\n", path.c_str());
            return false;
        }
        if (!seed_used_) {
            seed_used_ = true;
        }

        char hash_text[24];
        std::snprintf(hash_text, sizeof hash_text, "%016llx",
                      static_cast<unsigned long long>(hash));
        std::string meta;
        meta += "---- seed=" + std::to_string(context.seed) +
                " iter=" + std::to_string(context.iteration) + " strategy=" +
                StrategyName(context.strategy);
        if (context.operation != nullptr && context.operation[0] != '\0') {
            meta += " op=";
            meta += context.operation;
        }
        meta += " ----\n";
        meta += "输入文件 : " + path + "\n";
        meta += "输入字节 : " + std::to_string(input.size()) + "  指纹=" + hash_text + "\n";
        meta += "复现命令 : " + program_ + " --replay \"" + path + "\"\n";
        meta += "等价命令 : " + program_ + " --seed " + std::to_string(context.seed) +
                " --iters " + std::to_string(context.iteration + 1) + "\n";
        meta += "失败记录：\n";
        bool any_note = false;
        for (size_t index = first_note; index < g_notes.size(); ++index) {
            meta += g_notes[index].text;
            any_note = true;
        }
        if (!any_note) {
            meta += "  （无：失败记录已达 kMaxNotes 上限，或失败发生在断言记录初始化之前）\n";
        }
        meta += "\n";

        const std::string meta_path =
            dir_ + "/" + std::to_string(context.seed) + ".failures.txt";
        std::FILE* meta_file = std::fopen(meta_path.c_str(), "ab");
        if (meta_file == nullptr) {
            ++failed_;
            std::fprintf(stderr, "[corpus] 无法写入 \"%s\"：%s\n", meta_path.c_str(),
                         std::strerror(errno));
        } else {
            (void)std::fwrite(meta.data(), 1, meta.size(), meta_file);
            (void)std::fclose(meta_file);
        }
        ++saved_;
        std::fprintf(stderr, "[corpus] 已保存失败输入 %s（seed=%llu iter=%llu，%zu 字节）\n",
                     path.c_str(), static_cast<unsigned long long>(context.seed),
                     static_cast<unsigned long long>(context.iteration), input.size());
        return true;
    }

    const std::string& dir() const { return dir_; }
    const std::string& error() const { return error_; }
    size_t saved() const { return saved_; }
    size_t failed() const { return failed_; }
    size_t skipped() const { return skipped_; }

private:
    std::string root_;
    std::string module_;
    std::string program_;
    std::string dir_;
    std::string error_;
    std::set<uint64_t> hashes_;
    bool seed_used_ = false;
    bool limit_noted_ = false;
    size_t saved_ = 0;
    size_t failed_ = 0;
    size_t skipped_ = 0;
};

// ---------------------------------------------------------------- 崩溃报告


/// 安装补充崩溃报告（必须在 fuzz::InstallCrashHandler() 之后调用）。
/// 注意：本函数覆盖的是 disposition 的**增强**版本，处理器内部仍会调用
/// fuzz::CrashHandler 打印原有信息。
inline void InstallCrashReporter() {
    stack_t alt_stack {};
    alt_stack.ss_sp = long_detail::g_alt_stack;
    alt_stack.ss_size = sizeof long_detail::g_alt_stack;
    alt_stack.ss_flags = 0;
    (void)::sigaltstack(&alt_stack, nullptr);

    const int signals[] = {SIGSEGV, SIGFPE, SIGBUS, SIGABRT};
    for (const int signal_number : signals) {
        struct sigaction action {};
        action.sa_handler = &long_detail::ChainCrashHandler;
        ::sigemptyset(&action.sa_mask);
        action.sa_flags = SA_RESETHAND | SA_ONSTACK;
        (void)::sigaction(signal_number, &action, nullptr);
    }
}

/// 自检：用当前迭代上下文触发一次真实崩溃，验证信号兜底、seed 打印、输入落盘
/// 与调用栈。函数不返回（进程以信号退出）。
[[noreturn]] inline void RunCrashDemo(const LongOptions& options,
                                      const Corpus& corpus) {
    const std::string demo_input =
        "KEEL-FUZZ-DEMO-CRASH[" + options.demo_crash + "]0123456789ABCDEF";
    fuzz::BeginIteration(options.seed, 0, fuzz::Strategy::kStructure);
    const std::string operation = "demo-crash:" + options.demo_crash;
    fuzz::g_context.operation = operation.c_str();
    fuzz::SetInput(reinterpret_cast<const uint8_t*>(demo_input.data()), demo_input.size());

    std::printf("\n==== 崩溃兜底自检（--demo-crash=%s）====\n", options.demo_crash.c_str());
    std::printf("语料目录：%s\n", corpus.dir().c_str());
    std::printf("即将主动触发崩溃；预期 stderr 出现 \"[fuzz] 未处理信号 N；seed=%llu iter=0\"\n",
                static_cast<unsigned long long>(options.seed));
    std::printf("输入字节（%zu）：%.*s\n", demo_input.size(),
                static_cast<int>(demo_input.size()), demo_input.c_str());
    std::fflush(stdout);

    if (options.demo_crash == "fpe") {
        // 整数除零必须真的发生在运行期：局部 volatile 的取值编译器仍然看得见
        // 0，-O2 的 GCC 13 会把 1/0 整段折掉，于是这个分支根本不会触发
        // SIGFPE，最后落到 abort()——实测 --demo-crash=fpe 曾经变成 SIGABRT。
        // 用一条空的内联汇编把除数标成"运行期未知值"，强制生成一条 idiv。
        volatile int zero = 0;
        int divisor = zero;
        __asm__ __volatile__("" : "+r"(divisor));
        volatile int quotient = 1 / divisor;
        // 只有编译器还是把除法折掉了才会走到这里：退化成软 raise，保证兜底
        // 收到的一定是 SIGFPE，而不是 SIGABRT（后者会掩盖自检结论）。
        std::printf("除零没有触发硬件信号（quotient=%d），改用 raise(SIGFPE)\n", quotient);
        std::fflush(stdout);
        ::raise(SIGFPE);
    }
    if (options.demo_crash == "abort") {
        std::abort();
    }

    // 用 volatile 挡住编译期常量折叠：保证真的执行一次地址 0 的写入。
    volatile int zero = 0;
    volatile uint8_t* target =
        reinterpret_cast<volatile uint8_t*>(static_cast<uintptr_t>(zero));
    *target = 0x5E;
    std::abort();  // 只有写入没有触发 SIGSEGV 才会到这里
}

// ---------------------------------------------------------------- 长跑主循环

struct RunOutcome {
    uint64_t iterations = 0;
    double elapsed_ms = 0.0;
    size_t problems = 0;  ///< 至少一条断言失败或 C++ 异常的迭代数
    bool stopped_by_time = false;
};

/// 与 fuzz::RunCases 相同的确定性迭代序列，外加时间上限、进度与失败落盘。
/// 对第 N 个迭代：strategy = N % 3，Rng = DeriveSeed(seed, N)，与 fuzz_common 完全一致。
inline RunOutcome RunLongCases(const LongOptions& options, const CaseHooks& hooks,
                               Corpus* corpus, const char* name) {
    RunOutcome outcome;
    std::vector<uint8_t> input;
    const double limit_ms = static_cast<double>(options.time_seconds) * 1000.0;
    Stopwatch stopwatch;
    double next_progress_ms = kProgressIntervalMs;

    for (uint64_t iteration = 0; iteration < options.iters; ++iteration) {
        if (limit_ms > 0.0 && (iteration & 63u) == 0 && stopwatch.Milliseconds() >= limit_ms) {
            outcome.stopped_by_time = true;
            break;
        }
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

        const size_t failures_before = g_totals.failures;
        const size_t exceptions_before = g_totals.exceptions;
        const size_t notes_before = g_notes.size();
        (void)RunGuardedCase(invocation);
        ++outcome.iterations;

        if (g_totals.failures != failures_before || g_totals.exceptions != exceptions_before) {
            ++outcome.problems;
            if (corpus != nullptr) {
                (void)corpus->SaveFailure(g_context, input, notes_before);
            }
        }

        if (stopwatch.Milliseconds() >= next_progress_ms) {
            const double elapsed_ms = stopwatch.Milliseconds();
            const double seconds = elapsed_ms / 1000.0;
            const double rate = seconds > 0.0 ? static_cast<double>(outcome.iterations) / seconds
                                              : 0.0;
            std::fprintf(stderr,
                         "[progress] %s  iter=%llu/%llu  %.1f s  %.0f 次/秒  问题=%zu\n", name,
                         static_cast<unsigned long long>(outcome.iterations),
                         static_cast<unsigned long long>(options.iters), seconds, rate,
                         outcome.problems);
            std::fflush(stderr);
            next_progress_ms += kProgressIntervalMs;
        }
    }
    outcome.elapsed_ms = stopwatch.Milliseconds();
    return outcome;
}

/// 打印长跑统计（任务要求：迭代数、耗时、迭代/秒、发现的问题数）。
inline void PrintRunOutcome(const char* name, const RunOutcome& outcome,
                            const LongOptions& options, const Corpus& corpus) {
    const double seconds = outcome.elapsed_ms / 1000.0;
    const double rate =
        seconds > 0.0 ? static_cast<double>(outcome.iterations) / seconds : 0.0;
    std::printf("\n---- %s 长跑统计 ----\n", name);
    std::printf("迭代数        : %llu%s\n",
                static_cast<unsigned long long>(outcome.iterations),
                outcome.stopped_by_time ? "（时间上限先到）" : "");
    std::printf("耗时          : %.3f s\n", seconds);
    std::printf("迭代/秒       : %.0f\n", rate);
    std::printf("发现的问题    : %zu 个迭代（断言 %zu 条 / C++ 异常 %zu 条 / 崩溃 0 次）\n",
                outcome.problems, g_totals.failures, g_totals.exceptions);
    std::printf("上限          : iters=%llu  time=%llu s\n",
                static_cast<unsigned long long>(options.iters),
                static_cast<unsigned long long>(options.time_seconds));
    std::printf("语料          : %s（新保存 %zu 个输入、去重跳过 %zu 个、写失败 %zu 个）\n",
                corpus.dir().c_str(), corpus.saved(), corpus.skipped(), corpus.failed());
    std::printf("系统负载      : %s\n", ReadLoadAverage().c_str());
}

/// --replay 模式：把语料里的字节原样喂给 execute 一次，打印判定与失败记录。
/// 返回 0 = 通过，1 = 有断言失败 / 异常，2 = 文件读不了。
inline int RunReplay(const LongOptions& options, const CaseHooks& hooks, const Corpus* corpus,
                     const char* name) {
    std::vector<uint8_t> bytes;
    std::string error;
    if (!ReadWholeFile(options.replay_path, &bytes, &error)) {
        std::fprintf(stderr, "复现失败：%s\n", error.c_str());
        return 2;
    }
    std::printf("\n==== %s 复现单个输入 ====\n", name);
    std::printf("文件   : %s\n", options.replay_path.c_str());
    std::printf("字节数 : %zu   seed=%llu\n", bytes.size(),
                static_cast<unsigned long long>(options.seed));

    Stopwatch stopwatch;
    BeginIteration(options.seed, 0, Strategy::kStructure);
    g_context.operation = "replay";
    ++g_totals.iterations;
    ++g_totals.per_strategy[0];
    SetInput(bytes.data(), bytes.size());

    Invocation invocation;
    invocation.execute = hooks.execute;
    invocation.state = hooks.state;
    invocation.input = bytes.data();
    invocation.size = bytes.size();
    const size_t failures_before = g_totals.failures;
    const size_t exceptions_before = g_totals.exceptions;
    (void)RunGuardedCase(invocation);
    const double elapsed_ms = stopwatch.Milliseconds();
    const size_t problems =
        (g_totals.failures - failures_before) + (g_totals.exceptions - exceptions_before);

    PrintNotes();
    std::printf("\n复现结论：%s（断言 %zu 条 / C++ 异常 %zu 条）\n",
                problems == 0 ? "未发现断言失败或异常" : "复现了问题", g_totals.failures,
                g_totals.exceptions);
    std::printf("耗时：%.3f ms  语料目录：%s\n", elapsed_ms, corpus->dir().c_str());
    return problems == 0 ? 0 : 1;
}

// ---------------------------------------------------------------- 运行头

/// 打印统一的运行头：seed / 上限 / 语料目录 / 系统负载。
inline void PrintRunHeader(const char* name, const LongOptions& options, const Corpus& corpus) {
    std::printf("---- %s 运行参数 ----\n", name);
    std::printf("seed=%llu  iters=%llu  time=%llu s%s\n",
                static_cast<unsigned long long>(options.seed),
                static_cast<unsigned long long>(options.iters),
                static_cast<unsigned long long>(options.time_seconds),
                options.time_seconds == 0 ? "（不限制）" : "（与 iters 先到为准）");
    std::printf("语料目录：%s  崩溃报告：%s\n", corpus.dir().c_str(),
                (corpus.dir() + "/crash-report.log").c_str());
    std::printf("系统负载：%s\n", ReadLoadAverage().c_str());
    std::printf("崩溃兜底：fuzz_common sigaction%s\n",
                options.plain_crash ? "（--plain-crash：只打印 seed）"
                                    : " + 链式栈报告（栈写 crash-report.log）");
}

}  // namespace fuzz
