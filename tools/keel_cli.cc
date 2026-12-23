// keel-cli：Keel 的运维命令行工具。
//
// 解决的问题：在此之前，Keel 的**全部能力都得写 C++ 代码**才能用——想知道
// 这台机器能不能跑、想看一眼跨进程注册表里有哪些通道、想分析一份录制文件，
// 都得自己写一个 main。现场排障没有抓手，等于没有运维面。
//
// 本文件实现 docs/02-api.md §14 U-19 那批命令里最要紧的 6 条：
//
//   keel-cli doctor  [--config F] [--json]     机器能力体检 + 部署图校验 + 预算
//   keel-cli top     [--interval MS] [--json]  实时看注册表里的进程/通道与数据面计数
//                  [--history N] [--watch]     迟到分位（环形缓冲 + 精确排序分位）
//   keel-cli ls      [--json]                  列 /dev/shm 里的 keel 段与信号量，标出孤儿
//   keel-cli gc      --dry-run|--yes           回收真孤儿（唯一会删文件的命令）
//   keel-cli analyze --record F [--json]       分析录制文件：帧数/时长/间隔分布/E2E 缺失
//   keel-cli graph   --config F                导出部署图（DOT / mermaid）
//   keel-cli hz      --channel NAME            调试读者看发布频率
//   keel-cli echo    --channel NAME --once     调试读者打一帧
//
// 运维面上"看得懂"之后还有两件事，本文件也一并做了：
//   * doctor --fix  把体检发现的 ❌/⚠️ 变成**这一台机器上**可直接执行的命令清单
//                   （只给命令、不执行；每条都标"已验证/部分验证/未验证"）；
//   * top 的 --sort / --channel / --pid 让一屏 20 行不够用时还能定位。
//
// 三条贯穿全部命令的约定：
//
// 1. **除 gc 外只读**。doctor 会短暂探测（mlock 一页、SCHED_FIFO 试一次并立刻还原），
//    但绝不改任何系统设置；top / ls / analyze / graph 完全不写共享内存、
//    不 AttachReader、不 Reap、不创建段。理由：一个"看一眼"的工具如果会
//    挤掉读者槽位或回收别人的条目，它自己就是故障源。为此 Registry 只在
//    **已存在**时才打开（见 RegistrySegmentExists），`top` 不会顺手建出
//    keel.disc。`gc` 是唯一的例外，它必须显式给 --dry-run 或 --yes，
//    并且只有在"看到全部进程、注册表没有活条目"时才删（见 gc 小节）。
//
// 2. **不干扰被观测进程**。top 用 1 s 的默认周期读段头（一次 mmap + 几个
//    原子读），没有锁、没有写、没有信号。没有新数据时**不刷新**——管道里
//    不该出现每秒一屏的相同内容。
//
// 3. **退出码是契约**（详见 tools/keel_cli.md）：
//      0 成功（含 warning）        2 参数错误        4 数据损坏
//      1 策略性失败（--strict、gc 拒绝删除）
//      3 配置不合法                5 IO 错误
//    doctor 即使有 ⚠️/❌ 环境项也返回 0，只有"配置文件本身不合法/读不到"才返回
//    3/5——否则 CI 里一个非 root 跑 doctor 就会把整条流水线染红。
//
// 数据来源全部是已有能力，本文件不复制任何一套逻辑：
//   discovery.h  注册表（通道名 → 布局 + 发布者 + 心跳）
//   dp/ring.h    段头（layout / latest_seq / torn / evicted / 读者数）
//   metrics.h    间隔分位数的直方图（沿用库里的定点分桶，误差可证明）
//   recorder.h   录制文件读取（帧边界与 CRC 由 Player 负责）
//   e2e.h        E2E 头识别（length 自洽 + CRC32C 复核）
//   config.h / deployment.h / budget.h  解析、校验与预算
//   yaml.h       YAML 子集解析（`--config *.yaml` 走这条路；与 config.h 产出同一个
//                GraphSpec，两者按后缀自动选，见下面的"配置格式"小节）
//   tools/graph_render.h                 与 graph_export 逐字节相同的图
//
// 平台：只支持 Linux（/dev/shm、/proc、sched_*、clock_getres）。这与
// CMakeLists.txt 的 Linux-only 约定一致；不提供其它平台的降级分支，
// 因为"探测一个不存在的平台"没有意义。

#include "keel/budget.h"
#include "keel/capi.h"
#include "keel/channel.h"
#include "keel/config.h"
#include "keel/deployment.h"
#include "keel/executor_plan.h"
#include "keel/discovery.h"
#include "keel/e2e.h"
#include "keel/metrics.h"
#include "keel/pal/clock.h"
#include "keel/pal/shm.h"
#include "keel/recorder.h"
#include "keel/yaml.h"

#include "graph_render.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <pwd.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/utsname.h>
#include <sys/xattr.h>
#include <time.h>
#include <unistd.h>

namespace {

// ---------------------------------------------------------------- 基础常量

// 退出码是契约，CI 靠它分流（见 tools/keel_cli.md 的对照表）：
//   0 成功（含 warning）/ 1 策略性失败 / 2 用法错误
//   3 配置不合法 / 4 数据损坏 / 5 IO 错误
// 1 只用于"命令跑完了，但结果需要人介入，且不属于 2..5"：`ls --strict` 发现
// 孤儿、`gc` 因可见性不足拒绝删除。配置/数据/IO 三类错误一律不要落到 1，
// 否则 CI 又回到"1 表示一切"的粗粒度。
constexpr int kExitOk = 0;
constexpr int kExitPolicy = 1;
constexpr int kExitUsage = 2;
constexpr int kExitConfig = 3;
constexpr int kExitData = 4;
constexpr int kExitIo = 5;

// JSON 输出的 schema 版本。字段只增不改；不兼容的改动必须递增它。
constexpr int kJsonSchema = 1;

constexpr const char* kVersion = "keel-cli 0.1.0";
constexpr const char* kDefaultShmDir = "/dev/shm";
constexpr const char* kRegistryName = "keel.disc";

constexpr uint64_t kKiB = 1024ull;
constexpr uint64_t kMiB = 1024ull * 1024ull;
constexpr uint64_t kGiB = 1024ull * 1024ull * 1024ull;

// 注册表条目多久没心跳算"死"。与 discovery.h 的语义一致：Reap 的阈值由调用方
// 决定，这里只是观测侧的判定，不触发任何回收。
constexpr uint64_t kDefaultSilenceMs = 5000;

// ---------------------------------------------------------------- 输出工具

std::string Str(const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;

std::string Str(const char* format, ...) {
    char buffer[1024];
    va_list args;
    va_start(args, format);
    const int written = std::vsnprintf(buffer, sizeof buffer, format, args);
    va_end(args);
    if (written < 0) {
        return std::string();
    }
    if (static_cast<size_t>(written) < sizeof buffer) {
        return std::string(buffer, static_cast<size_t>(written));
    }
    std::vector<char> big(static_cast<size_t>(written) + 1);
    va_start(args, format);
    std::vsnprintf(big.data(), big.size(), format, args);
    va_end(args);
    return std::string(big.data(), static_cast<size_t>(written));
}

void WriteStdout(const std::string& text) {
    if (!text.empty()) {
        (void)std::fwrite(text.data(), 1, text.size(), stdout);
    }
}

void WriteStderr(const std::string& text) {
    if (!text.empty()) {
        (void)std::fwrite(text.data(), 1, text.size(), stderr);
    }
    (void)std::fflush(stderr);
}

bool StdoutIsTty() {
    return ::isatty(::fileno(stdout)) != 0;
}

/// 颜色只在真正是终端时开：写进管道/文件时带 ANSI 会污染 diff 与断言。
/// NO_COLOR / KEEL_CLI_NO_COLOR 任一存在即禁用（NO_COLOR 是通用约定）。
bool ColorEnabled() {
    static const bool enabled = [] {
        const char* no_color = std::getenv("NO_COLOR");
        if (no_color != nullptr && no_color[0] != '\0') {
            return false;
        }
        if (std::getenv("KEEL_CLI_NO_COLOR") != nullptr) {
            return false;
        }
        return StdoutIsTty();
    }();
    return enabled;
}

enum class Tone { kOk, kWarn, kBad, kAccent };

const char* ToneCode(Tone tone) {
    switch (tone) {
        case Tone::kOk:
            return "\x1b[32m";
        case Tone::kWarn:
            return "\x1b[33m";
        case Tone::kBad:
            return "\x1b[31m";
        case Tone::kAccent:
            return "\x1b[36m";
    }
    return "";
}

std::string Paint(Tone tone, const std::string& text) {
    if (!ColorEnabled()) {
        return text;
    }
    return std::string(ToneCode(tone)) + text + "\x1b[0m";
}

// ---- UTF-8 显示宽度：表格对齐用（CJK 占 2 格，ASCII 占 1 格）。

size_t CodePointWidth(uint32_t code) {
    if (code == 0) {
        return 0;
    }
    if (code == 0xFE0F || code == 0x200D || (code >= 0x0300 && code <= 0x036F)) {
        return 0;  // 变体选择符 / 零宽连接 / 组合附加符号
    }
    if (code < 0x1100) {
        return 1;
    }
    const bool wide = code <= 0x115F || (code >= 0x2E80 && code <= 0xA4CF) ||
                      (code >= 0xAC00 && code <= 0xD7A3) || (code >= 0xF900 && code <= 0xFAFF) ||
                      (code >= 0xFE30 && code <= 0xFE6F) || (code >= 0xFF00 && code <= 0xFF60) ||
                      (code >= 0xFFE0 && code <= 0xFFE6) || (code >= 0x1F300 && code <= 0x1FAFF) ||
                      (code >= 0x20000 && code <= 0x3FFFD);
    return wide ? 2 : 1;
}

size_t DisplayWidth(const std::string& text) {
    size_t width = 0;
    size_t index = 0;
    while (index < text.size()) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        uint32_t code = byte;
        size_t length = 1;
        if ((byte & 0xE0) == 0xC0) {
            code = byte & 0x1Fu;
            length = 2;
        } else if ((byte & 0xF0) == 0xE0) {
            code = byte & 0x0Fu;
            length = 3;
        } else if ((byte & 0xF8) == 0xF0) {
            code = byte & 0x07u;
            length = 4;
        }
        if (length > 1 && index + length > text.size()) {
            length = 1;  // 截断的序列：按字节算，不越界
            code = byte;
        }
        for (size_t i = 1; i < length; ++i) {
            code = (code << 6) | (static_cast<unsigned char>(text[index + i]) & 0x3Fu);
        }
        width += CodePointWidth(code);
        index += length;
    }
    return width;
}

std::string PadRight(const std::string& text, size_t width) {
    const size_t current = DisplayWidth(text);
    if (current >= width) {
        return text;
    }
    return text + std::string(width - current, ' ');
}

std::string PadLeft(const std::string& text, size_t width) {
    const size_t current = DisplayWidth(text);
    if (current >= width) {
        return text;
    }
    return std::string(width - current, ' ') + text;
}

// ---- 数值格式化

std::string FormatBytes(uint64_t bytes) {
    if (bytes >= kGiB) {
        return Str("%.2f GiB", static_cast<double>(bytes) / static_cast<double>(kGiB));
    }
    if (bytes >= kMiB) {
        return Str("%.1f MiB", static_cast<double>(bytes) / static_cast<double>(kMiB));
    }
    if (bytes >= kKiB) {
        return Str("%.1f KiB", static_cast<double>(bytes) / static_cast<double>(kKiB));
    }
    return Str("%llu B", static_cast<unsigned long long>(bytes));
}

/// 纳秒时长：自动选单位，保留三位有效数字。用于打印间隔与采样周期。
std::string FormatNs(uint64_t ns) {
    if (ns == 0) {
        return "0";
    }
    if (ns >= 1000000000ull) {
        return Str("%.3f s", static_cast<double>(ns) / 1e9);
    }
    if (ns >= 1000000ull) {
        return Str("%.3f ms", static_cast<double>(ns) / 1e6);
    }
    if (ns >= 1000ull) {
        return Str("%.3f us", static_cast<double>(ns) / 1e3);
    }
    return Str("%llu ns", static_cast<unsigned long long>(ns));
}

/// 心跳年龄：给人看的近似值。
std::string FormatAge(uint64_t ns) {
    if (ns >= 60000000000ull) {
        return Str("%.1fm", static_cast<double>(ns) / 6e10);
    }
    if (ns >= 1000000000ull) {
        return Str("%.1fs", static_cast<double>(ns) / 1e9);
    }
    if (ns >= 1000000ull) {
        return Str("%.0fms", static_cast<double>(ns) / 1e6);
    }
    return Str("%lluns", static_cast<unsigned long long>(ns));
}

std::string FormatPercent(double ratio) {
    if (!(ratio >= 0.0)) {
        return "0%";
    }
    const double percent = ratio * 100.0;
    if (percent < 10.0) {
        return Str("%.2f%%", percent);
    }
    return Str("%.1f%%", percent);
}

std::string FormatRatio(uint64_t part, uint64_t total) {
    if (total == 0) {
        return "0%";
    }
    return FormatPercent(static_cast<double>(part) / static_cast<double>(total));
}

std::string LocalStamp() {
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
    if (::localtime_r(&now, &parts) == nullptr) {
        return "unknown-time";
    }
    char buffer[40];
    if (std::strftime(buffer, sizeof buffer, "%Y-%m-%d %H:%M:%S", &parts) == 0) {
        return "unknown-time";
    }
    return std::string(buffer);
}

// ---- 文本读取（/proc、/sys）

bool ReadTextFile(const std::string& path, std::string* out) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    out->clear();
    char buffer[4096];
    for (;;) {
        const size_t got = std::fread(buffer, 1, sizeof buffer, file);
        if (got == 0) {
            break;
        }
        out->append(buffer, got);
    }
    const bool failed = std::ferror(file) != 0;
    (void)std::fclose(file);
    return !failed;
}

std::string ReadTextFileOr(const std::string& path, const std::string& fallback) {
    std::string text;
    if (!ReadTextFile(path, &text)) {
        return fallback;
    }
    return text;
}

std::string TrimAscii(const std::string& text) {
    size_t begin = 0;
    size_t end = text.size();
    while (begin < end && (text[begin] == ' ' || text[begin] == '\t' || text[begin] == '\n' ||
                           text[begin] == '\r')) {
        ++begin;
    }
    while (end > begin && (text[end - 1] == ' ' || text[end - 1] == '\t' || text[end - 1] == '\n' ||
                           text[end - 1] == '\r')) {
        --end;
    }
    return text.substr(begin, end - begin);
}

std::vector<std::string> SplitWhitespace(const std::string& text) {
    std::vector<std::string> parts;
    size_t index = 0;
    while (index < text.size()) {
        while (index < text.size() && (text[index] == ' ' || text[index] == '\t' ||
                                       text[index] == '\n' || text[index] == '\r')) {
            ++index;
        }
        const size_t begin = index;
        while (index < text.size() && text[index] != ' ' && text[index] != '\t' &&
               text[index] != '\n' && text[index] != '\r') {
            ++index;
        }
        if (index > begin) {
            parts.push_back(text.substr(begin, index - begin));
        }
    }
    return parts;
}

// ---- 整数解析（严格：必须整串都被吃掉）

bool ParseU64(const std::string& text, uint64_t* value) {
    if (text.empty()) {
        return false;
    }
    uint64_t result = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return false;
        }
        if (result > (UINT64_MAX - static_cast<uint64_t>(ch - '0')) / 10) {
            return false;  // 溢出
        }
        result = result * 10 + static_cast<uint64_t>(ch - '0');
    }
    *value = result;
    return true;
}

/// 毫秒 → 纳秒，溢出时饱和。--silence 接受任意 u64；直接乘会把大值回绕成
/// 一个很小的窗口，把"还在心跳"误判成"过期"（gc 会因此更激进）。
uint64_t MsToNsSaturated(uint64_t ms) {
    constexpr uint64_t kMaxMs = UINT64_MAX / 1000000ull;
    return ms > kMaxMs ? UINT64_MAX : ms * 1000000ull;
}

/// 文件能否读出内容（空文件算可读；目录、权限不足、不存在都算读不到）。
///
/// 为什么不用 stat：stat 成功不代表能读；目录也能 stat 成功，但 read 会 EISDIR。
/// 这里是"IO 错误(5)"与"内容不合法(3)"的分界线，必须真的读一次。
bool FileReadable(const std::string& path) {
    std::FILE* file = std::fopen(path.c_str(), "rb");
    if (file == nullptr) {
        return false;
    }
    const int first = std::fgetc(file);
    const bool ok = first != EOF || std::ferror(file) == 0;
    (void)std::fclose(file);
    return ok;
}

/// config.h 的 ParseFile 把"打不开/读失败"也塞进 errors（line 1, column 1），
/// 与语法错误混在一起。退出码要把这两类分开，只能按它固定的文案识别；
/// 这三条文案由 config.h 生成，改动会在 tests/cli_test.sh 的退出码断言里暴露。
bool ConfigParseFailedOnIo(const std::vector<keel::config::ParseError>& errors) {
    for (const keel::config::ParseError& error : errors) {
        if (error.message.rfind("无法打开配置文件", 0) == 0 ||
            error.message.rfind("无法读取配置文件", 0) == 0 ||
            error.message.rfind("读取配置文件", 0) == 0) {
            return true;
        }
    }
    return false;
}

// ---------------------------------------------------------------- 配置格式：行式 DSL 与 YAML
//
// 2026-12-16 之前，doctor / graph 只认**行式 DSL**（config.h），而 YAML 部署图走
// yaml.h 那套解析器。两者产出同一个 `deploy::GraphSpec`，但语法、错误位置、能表达
// 的字段都不同——于是"用 YAML 写的部署图完全没法用 CLI 校验"，而运维手上唯一的
// 图检查工具恰恰就是这两条命令（诊断只在 keel-run 装配时才出现的错误，是现场最贵
// 的错误）。现在按**后缀**选解析器。
//
// 为什么按后缀而不是嗅探内容：嗅探的失败模式是"猜错格式"，而猜错的后果不是报错，
// 是**用一个不认识这种语法的解析器去解释另一份配置**——行式解析器会把
// `version: 1` 报成"未知块类型 version"，看起来像配置写错了；反过来 YAML 解析器
// 会把行式配置报成缩进错误。后缀至少是用户显式声明过的意图，规则一行写得完，也能
// 在输出里复述（"按 YAML 解析"）。
//
// 代价：后缀与内容不一致时（把 YAML 存成 deploy.conf）会按 DSL 解析并失败。
// 这**不是静默错误**：错误里会写明按哪种格式解析的，改后缀即可。
enum class ConfigFormat { kDsl, kYaml };

/// 给人看的格式名（中文，进 detail / 错误信息）。
const char* ConfigFormatName(ConfigFormat format) {
    return format == ConfigFormat::kYaml ? "YAML" : "行式 DSL";
}

/// JSON 里的稳定键名（英文、无空格，脚本按它分支）。
const char* ConfigFormatKey(ConfigFormat format) {
    return format == ConfigFormat::kYaml ? "yaml" : "dsl";
}

ConfigFormat DetectConfigFormat(const std::string& path) {
    const size_t dot = path.find_last_of('.');
    const size_t slash = path.find_last_of("/\\");
    if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) {
        return ConfigFormat::kDsl;  // 没有后缀：沿用行式 DSL，保持既有行为
    }
    std::string suffix = path.substr(dot);
    for (char& ch : suffix) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (suffix == ".yaml" || suffix == ".yml") {
        return ConfigFormat::kYaml;
    }
    return ConfigFormat::kDsl;
}

/// 统一后的解析诊断：两种格式的 ParseError 是同构的（行/列/消息），只是类型不同。
struct ConfigDiagnostic {
    int line = 1;
    int column = 1;
    std::string message;
};

/// 一份部署配置的加载结果。两种格式在这里收敛成同一种东西，doctor / graph 之后
/// 不再关心它是怎么解析出来的——除了一句"按哪种格式解析"要如实告诉用户。
struct LoadedConfig {
    bool ok = false;
    bool io_error = false;  ///< 打不开/读不了 → 退出码 5（与"内容不合法"的 3 分开）
    ConfigFormat format = ConfigFormat::kDsl;
    keel::deploy::GraphSpec graph;
    std::vector<ConfigDiagnostic> errors;
    std::string io_message;
};

/// 读整份文本（yaml.h 只接受字符串，没有 ParseFile）。
/// 上限与错误文案照抄 config.h 的 ParseFile：两种格式的"打不开/太大/读失败"应当在
/// CLI 上表现一致，不该因为换了后缀就换一套错误语义。
bool ReadConfigText(const std::string& path, std::string* out, std::string* error) {
    std::ifstream file(path.c_str(), std::ios::binary);
    if (!file.is_open()) {
        *error = "无法打开配置文件 \"" + path + "\"";
        return false;
    }
    file.seekg(0, std::ios::end);
    const std::streamoff length = static_cast<std::streamoff>(file.tellg());
    if (length < 0) {
        *error = "无法读取配置文件 \"" + path + "\" 的长度";
        return false;
    }
    const size_t limit = keel::config::detail::kMaxFileBytes;
    if (length > static_cast<std::streamoff>(limit)) {
        *error = "配置文件 \"" + path + "\" 有 " + std::to_string(length) + " 字节，超过上限 " +
                 std::to_string(limit) + " 字节";
        return false;
    }
    file.seekg(0, std::ios::beg);
    out->assign(static_cast<size_t>(length), '\0');
    if (length > 0) {
        file.read(out->data(), static_cast<std::streamsize>(length));
        if (file.gcount() != static_cast<std::streamsize>(length)) {
            *error = "读取配置文件 \"" + path + "\" 失败";
            return false;
        }
    }
    return true;
}

LoadedConfig LoadDeploymentConfig(const std::string& path) {
    LoadedConfig loaded;
    loaded.format = DetectConfigFormat(path);
    // 先判可读：config.h 的 ParseFile 把"打不开"也塞进 errors，yaml 那条路径压根
    // 没有 ParseFile，所以两类问题只能在这里分成 IO(5) 与内容错(3)。
    if (!FileReadable(path)) {
        loaded.io_error = true;
        loaded.io_message = "无法读取配置文件 \"" + path + "\"";
        return loaded;
    }
    if (loaded.format == ConfigFormat::kDsl) {
        const keel::config::ParseResult parsed = keel::config::ParseFile(path);
        loaded.ok = parsed.ok;
        loaded.graph = parsed.graph;
        loaded.errors.reserve(parsed.errors.size());
        for (const keel::config::ParseError& error : parsed.errors) {
            loaded.errors.push_back(ConfigDiagnostic{error.line, error.column, error.message});
        }
        if (!loaded.ok && ConfigParseFailedOnIo(parsed.errors)) {
            loaded.io_error = true;
            for (const keel::config::ParseError& error : parsed.errors) {
                if (error.message.rfind("无法打开配置文件", 0) == 0 ||
                    error.message.rfind("无法读取配置文件", 0) == 0 ||
                    error.message.rfind("读取配置文件", 0) == 0) {
                    loaded.io_message = error.message;
                    break;
                }
            }
        }
        return loaded;
    }

    std::string text;
    std::string error;
    if (!ReadConfigText(path, &text, &error)) {
        loaded.io_error = true;
        loaded.io_message = error;
        return loaded;
    }
    // ParseDeployment 而不是 ParseDeploymentYaml：同一份结果里还带着 profiles 与
    // cores，doctor 以后要看"哪一套 profile 生效"时不用再改一遍加载路径。
    const keel::yaml::DeploymentResult parsed = keel::yaml::ParseDeployment(text);
    loaded.ok = parsed.ok;
    loaded.graph = parsed.deployment.graph;
    loaded.errors.reserve(parsed.errors.size());
    for (const keel::yaml::ParseError& error : parsed.errors) {
        loaded.errors.push_back(ConfigDiagnostic{error.line, error.column, error.message});
    }
    return loaded;
}

// ---------------------------------------------------------------- 通道安全开关
//
// `auth` / `integrity` 是**部署图能声明、但密钥不在图里**的一类字段：图只说明
// "这条通道要认证"，密钥由装配层（`ContextOptions::auth_keys`）注入。于是 CLI 能
// 报告的只有前半句——而前半句恰恰是运维最容易漏看的那半：一条声明了 `auth: mac64`
// 的通道，如果装配层没给密钥，`Context::Build` 会直接失败
// （`E_CONTEXT_AUTH_KEY_MISSING`），**不会**降级成 `none`（docs/72 §2）。

struct SecuritySummary {
    std::vector<const keel::deploy::ChannelSpec*> auth_channels;
    std::vector<const keel::deploy::ChannelSpec*> integrity_channels;

    bool any() const { return !auth_channels.empty() || !integrity_channels.empty(); }
};

SecuritySummary SummarizeSecurity(const keel::deploy::GraphSpec& graph) {
    SecuritySummary summary;
    for (const keel::deploy::ChannelSpec& channel : graph.channels) {
        if (channel.auth != keel::deploy::AuthMode::kNone) {
            summary.auth_channels.push_back(&channel);
        }
        if (channel.integrity != keel::deploy::Integrity::kOff) {
            summary.integrity_channels.push_back(&channel);
        }
    }
    return summary;
}

// ---------------------------------------------------------------- 参数解析
//
// 支持 `--flag value` 与 `--flag=value` 两种写法（与 tools/graph_export.cc 一致），
// `-h/--help` 在每条子命令里都必须可用。

bool ArgMatches(const std::string& arg, const char* name) {
    const std::string flag(name);
    return arg == flag || arg.compare(0, flag.size() + 1, flag + "=") == 0;
}

/// 取选项值。flag 已确认匹配，arg 可能是 `--x=v` 或裸 `--x`（值在下一个 token）。
bool TakeValue(const std::vector<std::string>& args, size_t* index, const std::string& arg,
               const char* name, std::string* value, std::string* error) {
    const std::string flag(name);
    if (arg.size() > flag.size() && arg.compare(0, flag.size() + 1, flag + "=") == 0) {
        *value = arg.substr(flag.size() + 1);
        if (value->empty()) {
            *error = "选项 " + flag + " 的参数不能为空";
            return false;
        }
        return true;
    }
    if (*index + 1 >= args.size()) {
        *error = "选项 " + flag + " 缺少参数";
        return false;
    }
    ++(*index);
    *value = args[*index];
    if (value->empty()) {
        *error = "选项 " + flag + " 的参数不能为空";
        return false;
    }
    return true;
}

/// 子命令参数错误的统一出口：打一条原因 + 该子命令的用法，返回 2。
int UsageError(const std::string& command, const std::string& message, void (*print_usage)()) {
    WriteStderr("keel-cli " + command + ": " + message + "\n\n");
    print_usage();
    return kExitUsage;
}

// ---------------------------------------------------------------- 共享内存视图
//
// 下面这些结构是**只读**观测：只 mmap + 读段头，不 AttachReader、不 Publish、
// 不 Touch，因此不会挤掉真实读者，也不会改变任何水位。

/// /dev/shm 的挂载信息。
struct ShmMountInfo {
    bool available = false;
    std::string error;
    std::string mount_point;
    std::string fs_type;
    std::string options;
    uint64_t total_bytes = 0;
    uint64_t free_bytes = 0;
    uint64_t avail_bytes = 0;
    bool writable = false;
};

/// 解析 /proc/mounts 找 shm 目录所在的挂载点（取最长前缀匹配，
/// 因为容器里可能是 /dev/shm 之外的挂载点）。
ShmMountInfo InspectShmMount(const std::string& dir) {
    ShmMountInfo info;
    info.mount_point = dir;

    const std::string mounts = ReadTextFileOr("/proc/mounts", std::string());
    size_t best = 0;
    bool found = false;
    size_t index = 0;
    while (index < mounts.size()) {
        size_t end = mounts.find('\n', index);
        if (end == std::string::npos) {
            end = mounts.size();
        }
        const std::vector<std::string> fields = SplitWhitespace(mounts.substr(index, end - index));
        index = end + 1;
        if (fields.size() < 4) {
            continue;
        }
        const std::string& point = fields[1];
        const bool matches =
            dir == point || (dir.size() > point.size() && point != "/" &&
                             dir.compare(0, point.size(), point) == 0 && dir[point.size()] == '/');
        if (!matches || point.size() < best) {
            continue;
        }
        best = point.size();
        found = true;
        info.mount_point = point;
        info.fs_type = fields[2];
        info.options = fields[3];
    }
    if (!found) {
        info.error = "在 /proc/mounts 里找不到 " + dir + " 的挂载记录";
        return info;
    }

    struct statvfs stats{};
    if (::statvfs(info.mount_point.c_str(), &stats) != 0) {
        info.error = "statvfs(" + info.mount_point + ") 失败: " + std::strerror(errno);
        return info;
    }
    info.total_bytes = static_cast<uint64_t>(stats.f_blocks) * stats.f_frsize;
    info.free_bytes = static_cast<uint64_t>(stats.f_bfree) * stats.f_frsize;
    info.avail_bytes = static_cast<uint64_t>(stats.f_bavail) * stats.f_frsize;
    info.writable = ::access(info.mount_point.c_str(), W_OK) == 0;
    info.available = true;
    return info;
}

/// 数据面段头的只读快照。
struct RingView {
    bool mapped = false;  ///< 段能打开并映射
    bool valid = false;   ///< 段头 magic/version 合法，是 keel 环
    uint64_t mapped_bytes = 0;
    size_t slot_count = 0;
    size_t slot_size = 0;
    size_t max_readers = 0;
    uint64_t latest_seq = 0;
    uint64_t torn = 0;
    uint64_t evicted = 0;
    uint64_t lease_ns = 0;
    size_t attached_readers = 0;
    bool attached_known = false;  ///< 只有映射够了整段才敢扫读者槽位
};

/// 读取一个通道段的段头。`bytes_hint` 是期望的段大小（注册表记录的或文件大小）；
/// 猜错时会退化成"只映射段头"，仍然能读出真实布局。
RingView InspectRing(const std::string& channel_name, uint64_t bytes_hint) {
    RingView view;
    const std::string segment_name = keel::detail::SegmentName(channel_name);

    const size_t hint =
        bytes_hint > 0 ? static_cast<size_t>(bytes_hint) : keel::dp::detail::kHeaderSize;
    auto segment = keel::pal::ShmSegment::Open(segment_name, hint);
    if (!segment.has_value() && hint != keel::dp::detail::kHeaderSize) {
        // 注册表记录的大小可能已过期（发布者换了布局重启）。段头永远在
        // 前 128 B 里，只映射它就够读出真实布局。
        segment = keel::pal::ShmSegment::Open(segment_name, keel::dp::detail::kHeaderSize);
    }
    if (!segment.has_value()) {
        return view;
    }
    view.mapped = true;
    view.mapped_bytes = static_cast<uint64_t>(segment->size());

    const keel::dp::Ring::SegmentInfo info =
        keel::dp::Ring::Inspect(segment->data(), segment->size());
    if (!info.valid) {
        return view;
    }
    view.valid = true;
    view.slot_count = info.slot_count;
    view.slot_size = info.slot_size;
    view.max_readers = info.max_readers;

    const auto* header = static_cast<const keel::dp::RingHeader*>(segment->data());
    view.latest_seq = header->latest_seq.load(std::memory_order_acquire);
    view.torn = header->torn.load(std::memory_order_acquire);
    view.evicted = header->evicted.load(std::memory_order_acquire);
    view.lease_ns = header->lease_timeout_ns.load(std::memory_order_acquire);

    // 段头的布局字段来自共享内存，是不可信输入：算 offset 之前先夹一下，
    // 否则一个坏掉的 slot_count 会让 ComputeLayout 溢出成一个"看起来够小"的值，
    // 然后我们按它去扫一段不属于自己的内存。
    constexpr size_t kMaxSlots = size_t{1} << 20;
    constexpr size_t kMaxSlotBytes = size_t{1} << 26;
    constexpr size_t kMaxReaders = size_t{1} << 16;
    if (info.slot_count > kMaxSlots || info.slot_size > kMaxSlotBytes ||
        info.max_readers > kMaxReaders) {
        return view;
    }
    const keel::dp::RingLayout layout =
        keel::dp::ComputeLayout(info.slot_count, info.slot_size, info.max_readers);
    if (view.mapped_bytes < layout.total_bytes) {
        return view;  // 只映射了段头：读者数未知，不猜
    }
    size_t attached = 0;
    const auto* base = static_cast<const std::byte*>(segment->data());
    for (size_t i = 0; i < info.max_readers; ++i) {
        const auto* slot = reinterpret_cast<const keel::dp::ReaderSlot*>(
            base + layout.off_readers + i * keel::dp::detail::kReaderStride);
        if (slot->state.load(std::memory_order_acquire) == keel::dp::detail::kStateAttached) {
            ++attached;
        }
    }
    view.attached_readers = attached;
    view.attached_known = true;
    return view;
}

/// 注册表段是否存在。用"先探测再打开"避免 OpenOrCreate 的副作用：
/// 一个只读工具不该因为没人跑 keel 就凭空造出一个 keel.disc。
/// 注意：OpenOrCreate 只在已确认存在后调用，因此它这里的"Create"分支不会触发。
bool RegistrySegmentExists() {
    auto probe = keel::pal::ShmSegment::Open(kRegistryName, keel::disc::detail::kHeaderBytes);
    return probe.has_value();
}

/// 注册表段头能否映射。注册表存在但 OpenOrCreate 失败时，用它区分两类原因：
/// 段头能读但 magic/版本/布局不对 = 数据损坏(4)；连段头都打不开 = IO(5)。
bool RegistryHeaderReadable() {
    auto probe = keel::pal::ShmSegment::Open(kRegistryName, keel::disc::detail::kHeaderBytes);
    return probe.has_value();
}

/// `--shm-dir` 指向非默认目录时，注册表是该目录里的普通文件，不能再走
/// POSIX `shm_open("keel.disc")`——那永远打开 `/dev/shm/keel.disc`。
struct RegistryFileProbe {
    bool readable = false;
    bool valid = false;
};

RegistryFileProbe ProbeRegistryFile(const std::string& path) {
    RegistryFileProbe probe;
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return probe;
    }
    struct stat stats {};
    if (::fstat(fd, &stats) != 0) {
        ::close(fd);
        return probe;
    }
    probe.readable = true;
    if (stats.st_size < static_cast<off_t>(keel::disc::detail::kHeaderBytes)) {
        ::close(fd);
        return probe;
    }
    void* mapped = ::mmap(nullptr, keel::disc::detail::kHeaderBytes, PROT_READ, MAP_SHARED, fd, 0);
    ::close(fd);
    if (mapped == MAP_FAILED) {
        probe.readable = false;
        return probe;
    }
    const auto* header = static_cast<const keel::disc::detail::Header*>(mapped);
    const uint64_t magic = header->magic.load(std::memory_order_acquire);
    const uint32_t version = header->version.load(std::memory_order_acquire);
    const uint32_t entries = header->max_entries.load(std::memory_order_acquire);
    const uint32_t slot_size = header->slot_size.load(std::memory_order_acquire);
    probe.valid = magic == keel::disc::detail::kRegistryMagic &&
                  version == keel::disc::detail::kRegistryVersion && entries > 0 &&
                  entries <= keel::disc::kMaxEntriesLimit &&
                  slot_size == sizeof(keel::disc::detail::Slot);
    ::munmap(mapped, keel::disc::detail::kHeaderBytes);
    return probe;
}

std::string ProcessName(long pid) {
    const std::string comm =
        TrimAscii(ReadTextFileOr("/proc/" + std::to_string(pid) + "/comm", ""));
    if (comm.empty()) {
        return "?";
    }
    return comm;
}

// ================================================================ doctor
//
// doctor 回答一个问题：这台机器能不能跑 keel。判定分三档（选项说明里也写着）：
//   ✅ 满足 keel 的推荐条件
//   ⚠️ 能跑，但实时性/容量受限（降级，不是错误）
//   ❌ 不满足：影响正确性，或根本跑不起来
//
// 退出码只看**配置文件**是否合法：环境项再红也返回 0，理由见文件头第 3 条。

enum class Grade { kOk, kWarn, kBad };

const char* GradeBadge(Grade grade) {
    switch (grade) {
        case Grade::kOk:
            return "✅";
        case Grade::kWarn:
            return "⚠️";
        case Grade::kBad:
            return "❌";
    }
    return "?";
}

Tone GradeTone(Grade grade) {
    switch (grade) {
        case Grade::kOk:
            return Tone::kOk;
        case Grade::kWarn:
            return Tone::kWarn;
        case Grade::kBad:
            return Tone::kBad;
    }
    return Tone::kOk;
}

struct CheckResult {
    Grade grade = Grade::kOk;
    std::string title;
    std::string detail;
    std::vector<std::string> notes;
};

void PrintCheck(const CheckResult& check) {
    const std::string badge = Paint(GradeTone(check.grade), GradeBadge(check.grade));
    WriteStdout(badge + " " + PadRight(check.title, 18) + " " + check.detail + "\n");
    for (const std::string& note : check.notes) {
        WriteStdout("     " + PadRight("", 18) + "  " + note + "\n");
    }
}

void PrintSection(const std::string& title) {
    WriteStdout("\n" + Paint(Tone::kAccent, "── " + title + " ") +
                std::string(std::max<int>(0, 58 - static_cast<int>(DisplayWidth(title))), '-') +
                "\n");
}

std::string FormatRlimit(uint64_t value) {
    if (value == static_cast<uint64_t>(RLIM_INFINITY)) {
        return "unlimited";
    }
    return FormatBytes(value);
}

/// 优先级类 rlimit（RLIMIT_RTPRIO）的单位是"优先级档数"，不是字节。
/// 套 FormatBytes 会打印成 "0 B" / "99 B"，在 doctor 里读起来像内存上限。
std::string FormatRlimitCount(uint64_t value) {
    if (value == static_cast<uint64_t>(RLIM_INFINITY)) {
        return "unlimited";
    }
    return Str("%llu", static_cast<unsigned long long>(value));
}

/// "0-1" / "0,2-3" → CPU 个数；"0-15" → 16。解析失败返回 0。
int CountCpuList(const std::string& text) {
    const std::string trimmed = TrimAscii(text);
    if (trimmed.empty()) {
        return 0;
    }
    int count = 0;
    size_t index = 0;
    while (index <= trimmed.size()) {
        size_t comma = trimmed.find(',', index);
        if (comma == std::string::npos) {
            comma = trimmed.size();
        }
        const std::string item = trimmed.substr(index, comma - index);
        const size_t dash = item.find('-');
        uint64_t first = 0;
        uint64_t last = 0;
        if (dash == std::string::npos) {
            if (!ParseU64(item, &first)) {
                return count > 0 ? count : 0;
            }
            last = first;
        } else if (!ParseU64(item.substr(0, dash), &first) ||
                   !ParseU64(item.substr(dash + 1), &last) || last < first) {
            return count > 0 ? count : 0;
        }
        count += static_cast<int>(last - first + 1);
        index = comma + 1;
    }
    return count;
}

/// 取 /proc/cmdline 里某个 `key=` 的值（没有返回空串）。
std::string KernelCmdlineValue(const std::string& cmdline, const std::string& key) {
    const std::string prefix = key + "=";
    for (const std::string& token : SplitWhitespace(cmdline)) {
        if (token.compare(0, prefix.size(), prefix) == 0) {
            return token.substr(prefix.size());
        }
    }
    return std::string();
}

// ---- 各项检查

CheckResult CheckClock() {
    CheckResult check;
    check.title = "时钟分辨率";

    struct timespec resolution{};
    const bool have_resolution = ::clock_getres(CLOCK_MONOTONIC, &resolution) == 0;
    const uint64_t resolution_ns = have_resolution
                                       ? static_cast<uint64_t>(resolution.tv_sec) * 1000000000ull +
                                             static_cast<uint64_t>(resolution.tv_nsec)
                                       : 0;

    // 分辨率只是"理论粒度"；真正决定能不能测微秒级抖动的是两次读数的实际最小
    // 增量（含时钟源与 vDSO 的开销）。这里实测一遍。
    uint64_t min_delta = UINT64_MAX;
    uint64_t backwards = 0;
    uint64_t previous = keel::pal::MonotonicNs();
    for (int i = 0; i < 4000; ++i) {
        const uint64_t now = keel::pal::MonotonicNs();
        if (now < previous) {
            ++backwards;
        } else if (now > previous && now - previous < min_delta) {
            min_delta = now - previous;
        }
        previous = now;
    }
    if (min_delta == UINT64_MAX) {
        min_delta = 0;
    }

    struct timespec wall_resolution{};
    const uint64_t wall_ns = ::clock_getres(CLOCK_REALTIME, &wall_resolution) == 0
                                 ? static_cast<uint64_t>(wall_resolution.tv_sec) * 1000000000ull +
                                       static_cast<uint64_t>(wall_resolution.tv_nsec)
                                 : 0;

    check.detail = Str("clock_getres=%s，实测最小增量 %s",
                       have_resolution ? FormatNs(resolution_ns).c_str() : "不可用",
                       FormatNs(min_delta).c_str());
    check.notes.push_back(Str("CLOCK_REALTIME 分辨率: %s（墙钟只用于绝对时间戳，不用于超时）",
                              wall_ns > 0 ? FormatNs(wall_ns).c_str() : "不可用"));
    if (backwards > 0) {
        check.notes.push_back(Str("⚠ 实测到 %llu 次时钟回退——时钟源不稳定，实时测量不可信",
                                  static_cast<unsigned long long>(backwards)));
    }

    if (!have_resolution) {
        check.grade = Grade::kBad;
        check.notes.push_back(
            "clock_getres(CLOCK_MONOTONIC) 失败：keel 的所有超时与周期都建立在这个时钟上");
    } else if (backwards > 0) {
        check.grade = Grade::kBad;
    } else if (min_delta <= 1000 && resolution_ns <= 1000) {
        check.grade = Grade::kOk;
    } else if (min_delta <= 100000) {
        check.grade = Grade::kWarn;
        check.notes.push_back("读数粒度 > 1 us：100 us 以下的抖动无法分辨（容器/虚拟化常见）");
    } else {
        check.grade = Grade::kBad;
        check.notes.push_back(
            "读数粒度 > 100 us：keel 的目标区间是 100 us ~ 10 ms，这个粒度下测不出任何东西");
    }
    return check;
}

CheckResult CheckShm(const ShmMountInfo& shm) {
    CheckResult check;
    check.title = "/dev/shm 空间";
    if (!shm.available) {
        check.grade = Grade::kBad;
        check.detail = "不可用";
        check.notes.push_back(shm.error.empty() ? std::string("statvfs 失败") : shm.error);
        check.notes.push_back("keel 的所有通道段都在 /dev/shm 里，没有它就无法跨进程");
        return check;
    }

    check.detail = Str("%s 可用 / %s 总量（已用 %s），挂载 %s，%s",
                       FormatBytes(shm.avail_bytes).c_str(), FormatBytes(shm.total_bytes).c_str(),
                       FormatRatio(shm.total_bytes - shm.free_bytes, shm.total_bytes).c_str(),
                       shm.mount_point.c_str(), shm.fs_type.c_str());
    check.notes.push_back("挂载参数: " + shm.options);
    if (shm.fs_type != "tmpfs") {
        check.notes.push_back("文件系统不是 tmpfs：共享内存可能落盘，延迟不可预测");
    }
    if (shm.options.find("noexec") != std::string::npos) {
        check.notes.push_back("带 noexec（keel 不需要执行权限，无影响）");
    }
    if (!shm.writable) {
        check.grade = Grade::kBad;
        check.notes.push_back("当前用户对挂载点没有写权限：建不了任何段");
    } else if (shm.avail_bytes < 64 * kMiB) {
        check.grade = Grade::kWarn;
        check.notes.push_back("可用空间 < 64 MiB：段是按 max_subscribers 上限预留的，容易建段失败");
    } else if (shm.fs_type != "tmpfs") {
        check.grade = Grade::kWarn;
    } else {
        check.grade = Grade::kOk;
    }
    return check;
}

CheckResult CheckMlock() {
    CheckResult check;
    check.title = "mlock 能力";

    struct rlimit limit{};
    uint64_t soft = 0;
    bool have_limit = ::getrlimit(RLIMIT_MEMLOCK, &limit) == 0;
    if (have_limit) {
        soft = static_cast<uint64_t>(limit.rlim_cur);
    }

    // 只锁一页再立刻解锁：这是"能不能锁"的最小探针，不会影响系统（本进程的事）。
    const long page = ::sysconf(_SC_PAGESIZE);
    const size_t bytes = page > 0 ? static_cast<size_t>(page) : 4096u;
    bool probe_ok = false;
    int probe_errno = 0;
    void* memory =
        ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory != MAP_FAILED) {
        if (::mlock(memory, bytes) == 0) {
            probe_ok = true;
            (void)::munlock(memory, bytes);
        } else {
            probe_errno = errno;
        }
        (void)::munmap(memory, bytes);
    } else {
        probe_errno = errno;
    }

    check.detail = Str("RLIMIT_MEMLOCK=%s，锁 1 页 %s", FormatRlimit(soft).c_str(),
                       probe_ok ? "成功" : "失败");
    if (!have_limit) {
        check.notes.push_back("getrlimit(RLIMIT_MEMLOCK) 失败");
    }
    if (!probe_ok) {
        check.notes.push_back(std::string("mlock 失败: ") + std::strerror(probe_errno));
        check.notes.push_back(
            "非 root 常见（RLIMIT_MEMLOCK 太小或容器没给 CAP_IPC_LOCK）；"
            "keel 能跑，但页面可能被换出，抖动不可控");
    } else if (soft != static_cast<uint64_t>(RLIM_INFINITY) && soft < 64 * kMiB) {
        check.notes.push_back(
            Str("上限只有 %s：mlockall(MCL_FUTURE) 之后新分配的内存很快会失败；"
                "建议写 /etc/security/limits.conf 的 memlock unlimited",
                FormatBytes(soft).c_str()));
    }
    if (probe_ok && (soft == static_cast<uint64_t>(RLIM_INFINITY) || soft >= 64 * kMiB)) {
        check.grade = Grade::kOk;
    } else {
        check.grade = Grade::kWarn;
    }
    return check;
}

CheckResult CheckRtSched() {
    CheckResult check;
    check.title = "SCHED_FIFO";

    struct rlimit limit{};
    uint64_t rtp_soft = 0;
    if (::getrlimit(RLIMIT_RTPRIO, &limit) == 0) {
        rtp_soft = static_cast<uint64_t>(limit.rlim_cur);
    }
    const std::string runtime_us =
        TrimAscii(ReadTextFileOr("/proc/sys/kernel/sched_rt_runtime_us", "?"));

    // 真实探测：把自己切到 SCHED_FIFO 优先级 1（最低的 RT 优先级），立刻还原。
    // 只用 API 返回值判断会漏掉 CAP_SYS_NICE 的情况；只读 /proc 又会误判。
    const pid_t pid = ::getpid();
    const int original_policy = ::sched_getscheduler(pid);
    struct sched_param original_param{};
    const bool have_original = ::sched_getparam(pid, &original_param) == 0;

    struct sched_param probe{};
    probe.sched_priority = 1;
    const int rc = ::sched_setscheduler(pid, SCHED_FIFO, &probe);
    const int probe_errno = rc == 0 ? 0 : errno;
    if (rc == 0) {
        if (have_original && original_policy >= 0) {
            (void)::sched_setscheduler(pid, original_policy, &original_param);
        } else {
            struct sched_param normal{};
            normal.sched_priority = 0;
            (void)::sched_setscheduler(pid, SCHED_OTHER, &normal);
        }
    }

    check.detail =
        Str("%s（sched_rt_runtime_us=%s，RLIMIT_RTPRIO=%s）", rc == 0 ? "可设置" : "被拒绝",
            runtime_us.c_str(), FormatRlimitCount(rtp_soft).c_str());
    if (rc != 0) {
        check.notes.push_back(Str("sched_setscheduler(SCHED_FIFO, 1) 失败: %s（errno=%d）",
                                  std::strerror(probe_errno), probe_errno));
        check.notes.push_back(
            "非 root 通常如此（缺 CAP_SYS_NICE）；keel 会降级为普通调度，"
            "优先级不再有保证");
        if (runtime_us != "?" && runtime_us != "-1") {
            check.notes.push_back(
                "注意 sched_rt_runtime_us 限制了 RT 线程每 1 s 的 CPU 时间配额；"
                "配额用完时 RT 线程会被限流 1 s");
        }
    }

    if (rc != 0) {
        check.grade = Grade::kWarn;
    } else {
        check.grade = Grade::kOk;
    }
    return check;
}

CheckResult CheckCpu() {
    CheckResult check;
    check.title = "CPU 与 NUMA";

    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    const long configured = ::sysconf(_SC_NPROCESSORS_CONF);
    const std::string nodes_text = TrimAscii(ReadTextFileOr("/sys/devices/system/node/online", ""));
    const int nodes = CountCpuList(nodes_text);

    std::string model = "unknown";
    const std::string cpuinfo = ReadTextFileOr("/proc/cpuinfo", "");
    size_t index = 0;
    while (index < cpuinfo.size()) {
        size_t end = cpuinfo.find('\n', index);
        if (end == std::string::npos) {
            end = cpuinfo.size();
        }
        const std::string line = cpuinfo.substr(index, end - index);
        index = end + 1;
        if (line.compare(0, 10, "model name") == 0) {
            const size_t colon = line.find(':');
            if (colon != std::string::npos) {
                model = TrimAscii(line.substr(colon + 1));
            }
            break;
        }
    }

    check.detail = Str("%ld 核在线（配置 %ld），%s", online, configured >= 0 ? configured : -1,
                       nodes > 0 ? Str("%d 个 NUMA 节点（%s）", nodes, nodes_text.c_str()).c_str()
                                 : "NUMA 信息不可读");
    check.notes.push_back("CPU: " + model);
    if (nodes > 0) {
        std::string per_node;
        for (int node = 0; node < nodes && node < 8; ++node) {
            const std::string list = TrimAscii(ReadTextFileOr(
                "/sys/devices/system/node/node" + std::to_string(node) + "/cpulist", ""));
            if (list.empty()) {
                continue;
            }
            if (!per_node.empty()) {
                per_node += "，";
            }
            per_node += "node" + std::to_string(node) + "=" + list;
        }
        if (!per_node.empty()) {
            check.notes.push_back("每节点 CPU: " + per_node);
        }
    }

    if (online >= 2 && nodes > 0) {
        check.grade = Grade::kOk;
    } else if (online >= 1) {
        check.grade = Grade::kWarn;
        if (online < 2) {
            check.notes.push_back(
                "只有 1 个逻辑核：没有可隔离的核给 RT 线程，控制周期会和"
                "中断/内核线程抢同一个核");
        }
    } else {
        check.grade = Grade::kBad;
        check.notes.push_back("sysconf(_SC_NPROCESSORS_ONLN) 返回非法值");
    }
    return check;
}

CheckResult CheckKernel() {
    CheckResult check;
    check.title = "内核实时抢占";

    struct utsname info{};
    if (::uname(&info) != 0) {
        check.grade = Grade::kBad;
        check.detail = "uname 失败";
        return check;
    }
    const std::string release = info.release;
    const std::string version =
        std::string(info.version) + " " + ReadTextFileOr("/proc/version", "");
    const bool realtime =
        ReadTextFileOr("/sys/kernel/realtime", "0").find('1') != std::string::npos;
    const bool has_rt = realtime || version.find("PREEMPT_RT") != std::string::npos ||
                        release.find("-rt") != std::string::npos;
    const bool preempt = version.find("PREEMPT") != std::string::npos;

    const std::string cmdline = ReadTextFileOr("/proc/cmdline", "");
    const std::string isolcpus = KernelCmdlineValue(cmdline, "isolcpus");
    const std::string nohz_full = KernelCmdlineValue(cmdline, "nohz_full");
    const std::string rcu_nocbs = KernelCmdlineValue(cmdline, "rcu_nocbs");

    check.detail = Str("%s %s（%s）", info.sysname, release.c_str(),
                       has_rt ? "PREEMPT_RT" : (preempt ? "抢占内核（非 RT）" : "非抢占内核"));
    check.notes.push_back(Str("isolcpus=%s nohz_full=%s rcu_nocbs=%s",
                              isolcpus.empty() ? "未设置" : isolcpus.c_str(),
                              nohz_full.empty() ? "未设置" : nohz_full.c_str(),
                              rcu_nocbs.empty() ? "未设置" : rcu_nocbs.c_str()));
    if (isolcpus.empty() && nohz_full.empty()) {
        check.notes.push_back(
            "未隔离 RT 核：调度器/中断/RCU 都会落在 keel 的核上，"
            "抖动从 us 级劣化到 ms 级");
    }

    if (has_rt) {
        check.grade = Grade::kOk;
    } else {
        check.grade = Grade::kWarn;
        check.notes.push_back(
            "无 PREEMPT_RT：能跑，但最坏抖动不可控（docs/03 §4.3：目标区间"
            " 100 us ~ 10 ms）");
    }
    return check;
}

CheckResult CheckGovernor() {
    CheckResult check;
    check.title = "CPU 调频";
    const std::string governor =
        TrimAscii(ReadTextFileOr("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", ""));
    if (governor.empty()) {
        check.grade = Grade::kWarn;
        check.detail = "无 cpufreq 接口";
        check.notes.push_back("虚拟机/容器里常见；无法确认降频行为，WCET 可能漂移");
        return check;
    }
    check.detail = governor;
    if (governor == "performance") {
        check.grade = Grade::kOk;
    } else {
        check.grade = Grade::kWarn;
        check.notes.push_back("非 performance：频率随负载变化，wcet_us 的测量基准会漂");
        check.notes.push_back(
            "修复: echo performance | sudo tee "
            "/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor");
    }
    return check;
}

CheckResult CheckTransparentHugePage() {
    CheckResult check;
    check.title = "透明大页";
    const std::string raw =
        TrimAscii(ReadTextFileOr("/sys/kernel/mm/transparent_hugepage/enabled", ""));
    if (raw.empty()) {
        check.grade = Grade::kWarn;
        check.detail = "不可读";
        check.notes.push_back("无法确认 THP 状态；khugepaged 回收可能引入毫秒级停顿");
        return check;
    }
    const size_t left = raw.find('[');
    const size_t right = raw.find(']');
    const std::string active =
        (left != std::string::npos && right != std::string::npos && right > left)
            ? raw.substr(left + 1, right - left - 1)
            : raw;
    check.detail = Str("%s（可选值: %s）", active.c_str(), raw.c_str());
    if (active == "never" || active == "madvise") {
        check.grade = Grade::kOk;
    } else {
        check.grade = Grade::kWarn;
        check.notes.push_back(
            "always：内存规整（compaction）会引入毫秒级停顿；"
            "建议改 madvise 或 never");
    }
    return check;
}

/// 配置文件检查的三种结局。IO 错误（打不开/读不了）与内容不合法必须分开：
/// CI 要能区分"路径写错了"和"配置写错了"，这正是退出码 3/5 的分界。
enum class ConfigStatus { kOk, kInvalid, kIo };

/// 通道安全开关的体检项（`auth` / `integrity`）。
///
/// 判 ⚠️ 而不是 ❌，而且**不影响退出码**：声明了认证不等于配置错了——正确的部署
/// 一定声明它，问题在于"密钥有没有接上"这件事在 CLI 这一侧**没有任何可读来源**
/// （部署图里永远没有密钥，见 docs/62 §4；keel-cli 也不读任何密钥文件，`--probe`
/// 之类的东西更不存在）。所以这一项只负责把两句话摆出来：
///   1. 这份图要求装配层做什么（哪些通道、哪种模式）；
///   2. 没接上会怎样（`Context::Build` 直接失败 `E_CONTEXT_AUTH_KEY_MISSING`，
///      **不会**降级成 `auth=none`）。
/// 把它判成错误会让 CI 里每一张"正确地声明了认证"的图都变红，那等于教人删掉认证。
CheckResult CheckChannelSecurity(const keel::deploy::GraphSpec& graph) {
    CheckResult check;
    check.title = "通道安全开关";
    const SecuritySummary summary = SummarizeSecurity(graph);
    if (graph.channels.empty()) {
        check.grade = Grade::kOk;
        check.detail = "配置里没有通道";
        return check;
    }
    if (!summary.any()) {
        check.grade = Grade::kOk;
        check.detail =
            Str("%zu 条通道全部 auth=none、integrity=off（默认值，段布局与"
                "未声明这两个键时逐字节一致）",
                graph.channels.size());
        return check;
    }

    std::map<std::string, size_t> modes;
    for (const keel::deploy::ChannelSpec* channel : summary.auth_channels) {
        ++modes[keel::deploy::AuthModeName(channel->auth)];
    }
    std::string breakdown;
    for (const auto& entry : modes) {
        if (!breakdown.empty()) {
            breakdown += "、";
        }
        breakdown += entry.first + " ×" + std::to_string(entry.second);
    }
    check.grade = Grade::kWarn;
    check.detail = Str("%zu 条通道声明 auth（%s），%zu 条开启 integrity", graph.channels.size(),
                       summary.auth_channels.empty() ? "无" : breakdown.c_str(),
                       summary.integrity_channels.size());
    for (const keel::deploy::ChannelSpec& channel : graph.channels) {
        if (channel.auth == keel::deploy::AuthMode::kNone &&
            channel.integrity == keel::deploy::Integrity::kOff) {
            continue;
        }
        std::string line = "\"" + channel.name +
                           "\": auth=" + keel::deploy::AuthModeName(channel.auth) +
                           " integrity=" + keel::deploy::IntegrityName(channel.integrity);
        check.notes.push_back(line);
    }
    if (!summary.auth_channels.empty()) {
        check.notes.push_back(
            "密钥不在部署图里：需要装配层注入（ContextOptions::auth_keys / AuthKeyring）。"
            "本命令没有任何密钥来源，无法验证密钥是否已注入——这不是错误，"
            "是「需要装配层注入」的提示");
        check.notes.push_back(
            "缺密钥时 Context::Build 直接失败（E_CONTEXT_AUTH_KEY_MISSING），"
            "不会降级成 auth=none（docs/72 §2）");
        check.notes.push_back(
            "keel-run（runtime.h）目前不注入 auth_keys：用它启动这张图会在 Build 期失败；"
            "自己调 Context::Build 时把密钥放进 ContextOptions::auth_keys");
    }
    if (!summary.integrity_channels.empty()) {
        check.notes.push_back(
            "integrity: on 参与段布局（段尾多 AlignUp(depth×4,64) B 的 CRC-32C 数组），"
            "内存预算已按同口径计入；两端必须一致，否则 Subscriber::Open 失败（docs/71 §3.7）");
    }
    return check;
}

/// 部署图相关的检查：解析 → 校验 → 预算。返回值是退出码的唯一来源。
///
/// 配置**已经加载好了**（RunDoctor 里只加载一次）：JSON 输出还要用到"按哪种格式
/// 解析"与安全开关的结构化字段，让它在这里再解析一遍既浪费、又给了两处结论不一致
/// 的机会。
ConfigStatus AppendConfigChecks(const LoadedConfig& loaded, const std::string& path,
                                const ShmMountInfo& shm, std::vector<CheckResult>* checks,
                                bool* config_failed) {
    const keel::deploy::GraphSpec& graph = loaded.graph;
    CheckResult parse_check;
    parse_check.title = "配置解析";
    if (!loaded.ok) {
        parse_check.grade = Grade::kBad;
        if (loaded.io_error) {
            // 打不开/读不了：与"内容不合法"分开，退出码是 5 而不是 3。
            parse_check.detail =
                Str("%s（%s）：读不到", path.c_str(), ConfigFormatName(loaded.format));
            parse_check.notes.push_back(loaded.io_message.empty()
                                            ? std::string("配置文件打不开或读不了")
                                            : loaded.io_message);
        } else {
            parse_check.detail = Str("%s（%s）：%zu 个解析错误", path.c_str(),
                                     ConfigFormatName(loaded.format), loaded.errors.size());
            size_t shown = 0;
            for (const ConfigDiagnostic& error : loaded.errors) {
                if (shown >= 8) {
                    parse_check.notes.push_back(
                        Str("… 还有 %zu 条错误未显示", loaded.errors.size() - shown));
                    break;
                }
                parse_check.notes.push_back(
                    Str("%d:%d %s", error.line, error.column, error.message.c_str()));
                ++shown;
            }
        }
        checks->push_back(parse_check);

        CheckResult skipped;
        skipped.grade = Grade::kWarn;
        skipped.title = "部署图校验";
        skipped.detail = "已跳过（配置没解析成功）";
        checks->push_back(skipped);
        *config_failed = true;
        return loaded.io_error ? ConfigStatus::kIo : ConfigStatus::kInvalid;
    }
    parse_check.grade = Grade::kOk;
    // "进程"数取组件声明的 process 名与 process{} 块声明的进程的并集。
    // 不能直接用 process_pool_bytes.size()：它只是 process{} 块的个数，而绝大多数
    // 部署配置只在 component 里写 process: 字段（没有 pool 块），于是这里会显示
    // "0 进程"——和同一屏下面「CPU 预算」里列出的进程自相矛盾。
    std::map<std::string, bool> process_names;
    for (const auto& pool : graph.process_pool_bytes) {
        process_names[pool.first] = true;
    }
    for (const keel::deploy::ComponentSpec& component : graph.components) {
        process_names[component.process] = true;
    }
    parse_check.detail = Str("%s（%s）：%zu 通道 / %zu 组件 / %zu 进程", path.c_str(),
                             ConfigFormatName(loaded.format), graph.channels.size(),
                             graph.components.size(), process_names.size());
    checks->push_back(parse_check);

    CheckResult validate_check;
    validate_check.title = "部署图校验";
    std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(graph);
    const keel::deploy::ExecutorPlan host_plan =
        keel::deploy::BuildExecutorPlan(graph, keel::QueryExecutorHost());
    diagnostics.insert(diagnostics.end(), host_plan.diagnostics.begin(),
                       host_plan.diagnostics.end());
    size_t errors = 0;
    size_t warnings = 0;
    for (const keel::deploy::Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.level == keel::deploy::Diagnostic::Level::kError) {
            ++errors;
        } else {
            ++warnings;
        }
    }
    if (errors > 0) {
        validate_check.grade = Grade::kBad;
        validate_check.detail = Str("%zu 个 error，%zu 个 warning", errors, warnings);
        size_t shown = 0;
        for (const keel::deploy::Diagnostic& diagnostic : diagnostics) {
            if (shown >= 10) {
                validate_check.notes.push_back(
                    Str("… 还有 %zu 条诊断未显示", diagnostics.size() - shown));
                break;
            }
            validate_check.notes.push_back(
                (diagnostic.level == keel::deploy::Diagnostic::Level::kError ? "ERROR "
                                                                             : "WARNING ") +
                diagnostic.code + ": " + diagnostic.message);
            ++shown;
        }
        *config_failed = true;
    } else if (warnings > 0) {
        validate_check.grade = Grade::kWarn;
        validate_check.detail = Str("0 个 error，%zu 个 warning", warnings);
        for (const keel::deploy::Diagnostic& diagnostic : diagnostics) {
            validate_check.notes.push_back("WARNING " + diagnostic.code + ": " +
                                           diagnostic.message);
        }
    } else {
        validate_check.grade = Grade::kOk;
        validate_check.detail = "全部通过";
    }
    checks->push_back(validate_check);

    // 安全开关：解析、校验都过了才看它（配置没读对时讨论"要注入什么密钥"没有意义）。
    checks->push_back(CheckChannelSecurity(graph));

    // ---- 预算：与建段同一个公式（dp::Ring::RequiredBytes），不是估算。
    const keel::ResourceBudget budget = keel::Compute(graph);

    CheckResult memory;
    memory.title = "内存预算";
    memory.detail = Str("通道段总计 %s（载荷 %s），/dev/shm 可用 %s",
                        FormatBytes(budget.total_segment_bytes).c_str(),
                        FormatBytes(budget.total_payload_bytes).c_str(),
                        shm.available ? FormatBytes(shm.avail_bytes).c_str() : "未知");
    size_t largest_shown = 0;
    for (const keel::ResourceBudget::ChannelCost& cost : budget.channels) {
        if (largest_shown >= 3) {
            break;
        }
        const double reader_share =
            cost.segment_bytes == 0
                ? 0.0
                : static_cast<double>(cost.reader_bytes) / static_cast<double>(cost.segment_bytes);
        memory.notes.push_back(
            Str("\"%s\" 段 %s（载荷 %s + 读者页 %s = %s）", cost.name.c_str(),
                FormatBytes(cost.segment_bytes).c_str(), FormatBytes(cost.payload_bytes).c_str(),
                FormatBytes(cost.reader_bytes).c_str(), FormatPercent(reader_share).c_str()));
        ++largest_shown;
    }
    if (shm.available && budget.total_segment_bytes > shm.avail_bytes) {
        memory.grade = Grade::kBad;
        memory.notes.push_back("装不下：段总计超过 /dev/shm 可用空间，启动时必然建段失败");
        *config_failed = true;
    } else if (shm.available && budget.total_segment_bytes * 2 > shm.avail_bytes) {
        memory.grade = Grade::kWarn;
        memory.notes.push_back("占用超过可用空间的一半：和同机其他 shm 用户共存时风险高");
    } else {
        memory.grade = Grade::kOk;
    }
    checks->push_back(memory);

    CheckResult cpu;
    cpu.title = "CPU 预算";
    double worst = 0.0;
    std::string worst_process;
    for (const keel::ResourceBudget::ProcessCost& cost : budget.processes) {
        if (cost.utilization > worst) {
            worst = cost.utilization;
            worst_process = cost.process;
        }
    }
    cpu.detail = budget.processes.empty()
                     ? std::string("没有组件")
                     : Str("最高单核利用率 %s（进程 \"%s\"，口径：同进程组件压一颗核）",
                           FormatPercent(worst).c_str(), worst_process.c_str());
    size_t process_shown = 0;
    for (const keel::ResourceBudget::ProcessCost& cost : budget.processes) {
        if (process_shown >= 6) {
            cpu.notes.push_back(
                Str("… 还有 %zu 个进程未显示", budget.processes.size() - process_shown));
            break;
        }
        cpu.notes.push_back(Str("\"%s\": %zu 个组件，利用率 %s", cost.process.c_str(),
                                cost.component_count, FormatPercent(cost.utilization).c_str()));
        ++process_shown;
    }
    if (worst > 1.0) {
        cpu.grade = Grade::kBad;
        cpu.notes.push_back("单核利用率 > 100%：E_CPU_OVERRUN 必然触发，调度上不可能实现");
        *config_failed = true;
    } else if (worst > keel::deploy::kDefaultCpuThreshold) {
        cpu.grade = Grade::kWarn;
    } else {
        cpu.grade = Grade::kOk;
    }
    checks->push_back(cpu);
    return *config_failed ? ConfigStatus::kInvalid : ConfigStatus::kOk;
}

// ================================================================ doctor --fix
//
// 报告"哪里不满足"只是体检的一半；--fix 要回答另一半：**在这一台机器上**，
// 把 ❌/⚠️ 的项修好到底要跑哪些命令。三条硬约束：
//
//   1. 每条命令都由本机实测状态算出来（核数与核号、当前 limits、当前内核命令
//      行、二进制真实路径、现有 limits.d 文件名、挂载点选项），不是通用模板；
//   2. 一条都不执行——doctor 仍然只读，--fix 只产出文本/JSON；
//   3. 每条建议都带验证等级，**不敢跑就写未验证**：
//        已验证   刚才在本进程里做了等价操作（提 rlimit 再重试调度/锁页并立刻
//                 还原），效果确定；
//        部分验证 诊断与前置条件（缺哪个 capability、挂载点是否 nosuid、二进制
//                 是否已有 capability、xattr 能否读）实测成立，但最后一步要
//                 root，没跑；
//        未验证   需要 root / 重启 / 换内核，本进程内无法确认。
//
// 为什么把"验证等级"写进输出：一份"建议 sudo ..."的清单如果不说清哪条真的
// 在本机验证过，读者只能全部当真或全部不信，两种用法都会出事。

/// 本机真实状态。--fix 的每条建议都从这里取数，取不到的项宁可写"未知"。
struct HostFacts {
    std::string user_name;  // 当前有效用户（limits.conf 的 domain 用它）
    uid_t uid = 0;
    bool is_root = false;
    long online_cores = 0;
    std::string online_list;  // /sys/devices/system/cpu/online 原文，如 "0-15"
    int numa_nodes = 0;
    uint64_t memlock_soft = 0;
    uint64_t memlock_hard = 0;
    uint64_t rtprio_soft = 0;
    uint64_t rtprio_hard = 0;
    uint64_t cap_eff = 0;  // /proc/self/status 的 CapEff
    std::string rt_runtime_us;
    std::string cmdline;
    std::string self_path;      // 正在运行的这个二进制的绝对路径
    std::string mount_point;    // 它所在的挂载点
    std::string mount_options;  // 该挂载点的选项（含 nosuid 时 capability 会被忽略）
    bool mount_nosuid = false;
    bool binary_has_capability = false;
    std::string limits_dir;
    std::string limits_file;      // 建议写的文件名（按现有前缀算，保证最后被读）
    std::string limits_existing;  // 现有 limits.d 文件列表（给人核对）
    std::string grub_default;     // /etc/default/grub 是否存在
    std::string grub_cmdline;     // GRUB_CMDLINE_LINUX_DEFAULT 的当前值
    bool has_setcap = false;
    bool has_update_grub = false;
    bool has_cpupower = false;
    std::string governor_path;   // 存在才非空
    std::string governor_value;  // 当前调频策略
    std::string thp_path;        // transparent_hugepage/enabled 的实际路径
    std::string thp_active;      // 方括号里的那个值
    std::string clocksource_current;
    std::string clocksource_available;
};

/// 文件名 → 能否执行。用来判断 setcap / update-grub / systemd-run 在不在，
/// 而不是无脑把它们写进建议：一条本机跑不通的命令比没有建议更糟。
bool ExecutableExists(const char* first, const char* second = nullptr,
                      const char* third = nullptr) {
    for (const char* path : {first, second, third}) {
        if (path != nullptr && ::access(path, X_OK) == 0) {
            return true;
        }
    }
    return false;
}

/// 当前有效用户的用户名（取不到返回空串，由调用方降级成 "$USER"）。
std::string CurrentUserName() {
    const struct passwd* entry = ::getpwuid(::geteuid());
    if (entry == nullptr || entry->pw_name == nullptr) {
        return std::string();
    }
    return std::string(entry->pw_name);
}

/// /proc/self/status 的 CapEff（十六进制位图）。没有这一行时返回 0。
uint64_t EffectiveCapabilities() {
    const std::string status = ReadTextFileOr("/proc/self/status", "");
    const size_t at = status.find("CapEff:");
    if (at == std::string::npos) {
        return 0;
    }
    size_t end = status.find('\n', at);
    if (end == std::string::npos) {
        end = status.size();
    }
    const std::string hex = TrimAscii(status.substr(at + 7, end - at - 7));
    uint64_t value = 0;
    for (char ch : hex) {
        int digit = -1;
        if (ch >= '0' && ch <= '9') {
            digit = ch - '0';
        } else if (ch >= 'a' && ch <= 'f') {
            digit = ch - 'a' + 10;
        } else if (ch >= 'A' && ch <= 'F') {
            digit = ch - 'A' + 10;
        } else {
            return 0;
        }
        if (value > (UINT64_MAX >> 4)) {
            return 0;
        }
        value = (value << 4) | static_cast<uint64_t>(digit);
    }
    return value;
}

/// CAP_SYS_NICE = 23，CAP_IPC_LOCK = 14（Linux 的 capability 编号是 ABI）。
bool HasCapability(uint64_t bitmap, int cap) {
    return cap >= 0 && cap < 64 && (bitmap & (1ull << static_cast<unsigned>(cap))) != 0;
}

/// 路径所在的挂载点与选项：取"是 path 前缀的最长挂载点"（/tmp 与 / 都匹配时
/// 要 /tmp）。文件 capability 在 nosuid 挂载点上会被内核忽略，这条必须查。
bool MountInfoForPath(const std::string& path, std::string* mount_point, std::string* options) {
    const std::string mounts = ReadTextFileOr("/proc/mounts", "");
    size_t best_length = 0;
    bool found = false;
    size_t index = 0;
    while (index < mounts.size()) {
        size_t end = mounts.find('\n', index);
        if (end == std::string::npos) {
            end = mounts.size();
        }
        const std::vector<std::string> fields = SplitWhitespace(mounts.substr(index, end - index));
        index = end + 1;
        if (fields.size() < 4) {
            continue;
        }
        const std::string& point = fields[1];
        if (point.empty() || path.compare(0, point.size(), point) != 0) {
            continue;
        }
        if (point.size() != 1 && point.size() < path.size() && path[point.size()] != '/') {
            continue;  // "/tmp" 不能冒充 "/tmpfoo" 的前缀
        }
        if (!found || point.size() >= best_length) {
            best_length = point.size();
            *mount_point = point;
            *options = fields[3];
            found = true;
        }
    }
    return found;
}

/// 二进制是否已经带 file capability（security.capability 扩展属性）。
/// 只读一次 xattr：既不改文件，也不需要 root（读得到才算有）。
bool FileHasCapability(const std::string& path) {
    if (path.empty()) {
        return false;
    }
    unsigned char buffer[64];
    const ssize_t got = ::getxattr(path.c_str(), "security.capability", buffer, sizeof buffer);
    return got > 0;
}

/// /proc/self/exe 指向的真实路径：建议里必须写用户真正在跑的那个文件，
/// 而不是 "keel-cli" 这种相对名字（setcap 只认路径）。
std::string SelfExecutablePath() {
    char buffer[4096];
    const ssize_t got = ::readlink("/proc/self/exe", buffer, sizeof buffer - 1);
    if (got <= 0) {
        return std::string();
    }
    return std::string(buffer, static_cast<size_t>(got));
}

/// /etc/default/grub 里某个 VAR="..." 的值。取不到返回空串。
std::string DefaultGrubValue(const std::string& path, const std::string& key) {
    const std::string text = ReadTextFileOr(path, "");
    const std::string prefix = key + "=";
    size_t index = 0;
    while (index < text.size()) {
        size_t end = text.find('\n', index);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string line = TrimAscii(text.substr(index, end - index));
        index = end + 1;
        if (line.compare(0, prefix.size(), prefix) != 0) {
            continue;
        }
        std::string value = TrimAscii(line.substr(prefix.size()));
        if (value.size() >= 2 && value[0] == '"' && value[value.size() - 1] == '"') {
            value = value.substr(1, value.size() - 2);
        }
        return value;
    }
    return std::string();
}

/// 建议写的 limits.d 文件名：取现有文件里最大的数字前缀 +10（至少比它们大），
/// 保证 limits.d 按字母序读下来时这一行最后生效。
std::string SuggestLimitsFileName(const std::string& dir, std::string* existing) {
    existing->clear();
    int best = 0;
    DIR* handle = ::opendir(dir.c_str());
    if (handle != nullptr) {
        while (const dirent* entry = ::readdir(handle)) {
            const std::string name = entry->d_name;
            if (name.size() < 4 || name[0] < '0' || name[0] > '9') {
                continue;
            }
            const size_t dash = name.find('-');
            uint64_t prefix = 0;
            if (dash == std::string::npos || !ParseU64(name.substr(0, dash), &prefix)) {
                continue;
            }
            if (!existing->empty()) {
                *existing += " ";
            }
            *existing += name;
            best = std::max(best, static_cast<int>(prefix));
        }
        ::closedir(handle);
    }
    int chosen = (best / 10 + 1) * 10;
    if (chosen <= best) {
        chosen = best + 10;
    }
    if (chosen > 99) {
        chosen = 99;
    }
    return Str("%02d-keel.conf", chosen);
}

/// "0-15" / "0,2-3" 展开成核号列表。解析失败返回空（调用方就不会给建议）。
std::vector<int> ParseCpuList(const std::string& text) {
    std::vector<int> cpus;
    const std::string trimmed = TrimAscii(text);
    size_t index = 0;
    while (index <= trimmed.size() && !trimmed.empty()) {
        size_t comma = trimmed.find(',', index);
        if (comma == std::string::npos) {
            comma = trimmed.size();
        }
        const std::string item = trimmed.substr(index, comma - index);
        const size_t dash = item.find('-');
        uint64_t first = 0;
        uint64_t last = 0;
        if (dash == std::string::npos) {
            if (!ParseU64(item, &first)) {
                return {};
            }
            last = first;
        } else if (!ParseU64(item.substr(0, dash), &first) ||
                   !ParseU64(item.substr(dash + 1), &last) || last < first) {
            return {};
        }
        for (uint64_t cpu = first; cpu <= last && cpus.size() < 4096; ++cpu) {
            cpus.push_back(static_cast<int>(cpu));
        }
        index = comma + 1;
    }
    return cpus;
}

/// 把核号列表压成 "12-15" / "0,2-3" 这样的紧凑写法。
std::string FormatCpuList(const std::vector<int>& cpus) {
    std::string out;
    size_t index = 0;
    while (index < cpus.size()) {
        size_t end = index;
        while (end + 1 < cpus.size() && cpus[end + 1] == cpus[end] + 1) {
            ++end;
        }
        if (!out.empty()) {
            out += ",";
        }
        out += std::to_string(cpus[index]);
        if (end > index) {
            out += "-" + std::to_string(cpus[end]);
        }
        index = end + 1;
    }
    return out;
}

/// 实测"只靠 rlimit 能不能拿到 RT"：把 RLIMIT_RTPRIO 提到硬上限、重试
/// SCHED_FIFO、立刻还原 rlimit 与调度策略。只动本进程，不改系统。
/// 返回 true 表示"提 rlimit 就够"——这条建议就能写成已验证。
bool ProbeRtprioRaise() {
    struct rlimit before{};
    if (::getrlimit(RLIMIT_RTPRIO, &before) != 0) {
        return false;
    }
    if (before.rlim_cur >= before.rlim_max) {
        return false;  // 已经顶在硬上限上，提不动
    }
    struct rlimit raised = before;
    raised.rlim_cur = before.rlim_max;
    if (::setrlimit(RLIMIT_RTPRIO, &raised) != 0) {
        return false;
    }
    const pid_t pid = ::getpid();
    const int policy = ::sched_getscheduler(pid);
    struct sched_param original{};
    const bool have_original = ::sched_getparam(pid, &original) == 0;
    struct sched_param probe{};
    probe.sched_priority = 1;
    const bool ok = ::sched_setscheduler(pid, SCHED_FIFO, &probe) == 0;
    if (ok) {
        if (have_original && policy >= 0) {
            (void)::sched_setscheduler(pid, policy, &original);
        } else {
            struct sched_param normal{};
            normal.sched_priority = 0;
            (void)::sched_setscheduler(pid, SCHED_OTHER, &normal);
        }
    }
    (void)::setrlimit(RLIMIT_RTPRIO, &before);
    return ok;
}

/// 锁一页以外的东西会不会失败：先按"把软上限提到硬上限"的前提试，再还原。
/// 返回 0 表示在这个上限下锁 bytes 成功，否则返回 errno。
int ProbeMlockUnderHardLimit(uint64_t bytes, uint64_t* effective_limit) {
    struct rlimit before{};
    if (::getrlimit(RLIMIT_MEMLOCK, &before) != 0) {
        return -1;
    }
    struct rlimit raised = before;
    if (before.rlim_max != RLIM_INFINITY) {
        raised.rlim_cur = before.rlim_max;
        (void)::setrlimit(RLIMIT_MEMLOCK, &raised);
    }
    *effective_limit =
        before.rlim_max == RLIM_INFINITY ? UINT64_MAX : static_cast<uint64_t>(before.rlim_max);

    const size_t size = static_cast<size_t>(bytes);
    void* memory =
        ::mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    int result = 0;
    if (memory == MAP_FAILED) {
        result = errno;
    } else {
        if (::mlock(memory, size) != 0) {
            result = errno;
        } else {
            (void)::munlock(memory, size);
        }
        (void)::munmap(memory, size);
    }
    (void)::setrlimit(RLIMIT_MEMLOCK, &before);
    return result;
}

HostFacts CollectHostFacts() {
    HostFacts host;
    host.uid = ::geteuid();
    host.is_root = host.uid == 0;
    host.user_name = CurrentUserName();

    host.online_cores = ::sysconf(_SC_NPROCESSORS_ONLN);
    host.online_list = TrimAscii(ReadTextFileOr("/sys/devices/system/cpu/online", ""));
    host.numa_nodes =
        CountCpuList(TrimAscii(ReadTextFileOr("/sys/devices/system/node/online", "")));

    struct rlimit limit{};
    if (::getrlimit(RLIMIT_MEMLOCK, &limit) == 0) {
        host.memlock_soft = static_cast<uint64_t>(limit.rlim_cur);
        host.memlock_hard = static_cast<uint64_t>(limit.rlim_max);
    }
    if (::getrlimit(RLIMIT_RTPRIO, &limit) == 0) {
        host.rtprio_soft = static_cast<uint64_t>(limit.rlim_cur);
        host.rtprio_hard = static_cast<uint64_t>(limit.rlim_max);
    }

    host.cap_eff = EffectiveCapabilities();
    host.rt_runtime_us = TrimAscii(ReadTextFileOr("/proc/sys/kernel/sched_rt_runtime_us", "?"));
    host.cmdline = TrimAscii(ReadTextFileOr("/proc/cmdline", ""));

    host.self_path = SelfExecutablePath();
    host.binary_has_capability = FileHasCapability(host.self_path);
    if (!host.self_path.empty()) {
        (void)MountInfoForPath(host.self_path, &host.mount_point, &host.mount_options);
        host.mount_nosuid = host.mount_options.find("nosuid") != std::string::npos;
    }

    host.limits_dir = "/etc/security/limits.d";
    if (::access(host.limits_dir.c_str(), F_OK) != 0) {
        // 没有 limits.d 目录的发行版（少见）：退回 limits.conf 本体。
        host.limits_dir = "/etc/security";
        host.limits_file = "limits.conf";
        host.limits_existing = "（无 limits.d 目录，使用 limits.conf）";
    } else {
        host.limits_file = SuggestLimitsFileName(host.limits_dir, &host.limits_existing);
    }
    if (::access("/etc/default/grub", R_OK) == 0) {
        host.grub_default = "/etc/default/grub";
        host.grub_cmdline = DefaultGrubValue("/etc/default/grub", "GRUB_CMDLINE_LINUX_DEFAULT");
    }

    host.has_setcap = ExecutableExists("/usr/sbin/setcap", "/sbin/setcap");
    host.has_update_grub = ExecutableExists("/usr/sbin/update-grub", "/sbin/update-grub");
    host.has_cpupower = ExecutableExists("/usr/bin/cpupower", "/usr/sbin/cpupower");

    for (int cpu = 0; cpu < 64; ++cpu) {
        const std::string path = Str("/sys/devices/system/cpu/cpu%d/cpufreq/scaling_governor", cpu);
        if (::access(path.c_str(), R_OK) == 0) {
            host.governor_path = path;
            host.governor_value = TrimAscii(ReadTextFileOr(path, ""));
            break;
        }
    }

    for (const char* path :
         {"/sys/kernel/mm/transparent_hugepage/enabled", "/sys/kernel/mm/thp/enabled"}) {
        if (::access(path, R_OK) == 0) {
            host.thp_path = path;
            const std::string raw = TrimAscii(ReadTextFileOr(path, ""));
            const size_t left = raw.find('[');
            const size_t right = raw.find(']');
            host.thp_active =
                (left != std::string::npos && right != std::string::npos && right > left)
                    ? raw.substr(left + 1, right - left - 1)
                    : raw;
            break;
        }
    }

    host.clocksource_current = TrimAscii(
        ReadTextFileOr("/sys/devices/system/clocksource/clocksource0/current_clocksource", ""));
    host.clocksource_available = TrimAscii(
        ReadTextFileOr("/sys/devices/system/clocksource/clocksource0/available_clocksource", ""));
    return host;
}

/// 一条建议的验证等级。
enum class FixLevel { kVerified, kPartial, kUnverified };

const char* FixLevelName(FixLevel level) {
    switch (level) {
        case FixLevel::kVerified:
            return "已验证";
        case FixLevel::kPartial:
            return "部分验证";
        case FixLevel::kUnverified:
            return "未验证";
    }
    return "未验证";
}

/// JSON 里的稳定键名（英文、无空格，脚本按它分支）。
const char* FixLevelKey(FixLevel level) {
    switch (level) {
        case FixLevel::kVerified:
            return "verified";
        case FixLevel::kPartial:
            return "partial";
        case FixLevel::kUnverified:
            return "unverified";
    }
    return "unverified";
}

struct FixCommand {
    std::string text;  // 可直接粘进 shell 的一行
    std::string note;  // 这行做什么/副作用
    bool alternative = false;
};

struct FixItem {
    std::string check;  // 对应哪一项检查
    Grade grade = Grade::kWarn;
    std::string problem;   // 一句话问题
    std::string evidence;  // 本机实测到的依据
    std::vector<FixCommand> commands;
    FixLevel level = FixLevel::kUnverified;
    std::string verification;  // 为什么是这个等级
};

void AddFix(std::vector<FixItem>* fixes, const std::string& check, Grade grade,
            const std::string& problem, const std::string& evidence,
            std::vector<FixCommand> commands, FixLevel level, const std::string& verification) {
    FixItem item;
    item.check = check;
    item.grade = grade;
    item.problem = problem;
    item.evidence = evidence;
    item.commands = std::move(commands);
    item.level = level;
    item.verification = verification;
    fixes->push_back(std::move(item));
}

/// 用户名在 shell 里出现时必须引号安全：限制字符集，异常时退回 $USER。
std::string ShellUser(const HostFacts& host) {
    if (host.user_name.empty()) {
        return "\"$USER\"";
    }
    for (char ch : host.user_name) {
        const bool safe = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                          (ch >= '0' && ch <= '9') || ch == '_' || ch == '-' || ch == '.';
        if (!safe) {
            return "\"$USER\"";
        }
    }
    return host.user_name;
}

void AddSchedFix(std::vector<FixItem>* fixes, const CheckResult& check, const HostFacts& host) {
    const std::string user = ShellUser(host);
    const bool can_raise = ProbeRtprioRaise();
    std::vector<FixCommand> commands;
    std::string verification;
    FixLevel level = FixLevel::kPartial;

    if (can_raise) {
        commands.push_back(FixCommand{
            Str("ulimit -r %llu   # 或: prlimit --rtprio=%llu -- <命令>",
                static_cast<unsigned long long>(
                    host.rtprio_hard == static_cast<uint64_t>(RLIM_INFINITY) ? 99
                                                                             : host.rtprio_hard),
                static_cast<unsigned long long>(
                    host.rtprio_hard == static_cast<uint64_t>(RLIM_INFINITY) ? 99
                                                                             : host.rtprio_hard)),
            "本机实测：把 RLIMIT_RTPRIO 的软上限提到硬上限后 SCHED_FIFO 就能设置成功", false});
        level = FixLevel::kVerified;
        verification =
            "刚才在本进程里把 RLIMIT_RTPRIO 提到硬上限并重试 SCHED_FIFO，成功；"
            "随后已恢复原 rlimit 与调度策略";
    } else {
        std::string why =
            Str("已实测 setrlimit(RLIMIT_RTPRIO, 硬上限=%s) 仍拿不到 RT"
                "（硬上限本身就已经是天花板）",
                FormatRlimitCount(host.rtprio_hard).c_str());
        verification = why + "；真正的修复要 root，本机未执行（无法验证最终生效）";
    }

    if (!host.self_path.empty() && host.has_setcap) {
        commands.push_back(FixCommand{
            Str("sudo setcap cap_sys_nice+ep %s", host.self_path.c_str()),
            Str("给这个二进制单独发 CAP_SYS_NICE（最小授权：只影响它自己）；"
                "当前挂载点 %s %s",
                host.mount_point.c_str(),
                host.mount_nosuid ? "带 nosuid（capability 会被内核忽略）" : "无 nosuid"),
            false});
    }
    commands.push_back(
        FixCommand{Str("sudo sh -c 'echo \"%s - rtprio 99\" >> %s/%s'", user.c_str(),
                       host.limits_dir.c_str(), host.limits_file.c_str()),
                   Str("或给用户 %s 放开 RT 优先级（写 %s/%s，现有文件：%s）；"
                       "写入后要重新登录才生效",
                       user.c_str(), host.limits_dir.c_str(), host.limits_file.c_str(),
                       host.limits_existing.empty() ? "无" : host.limits_existing.c_str()),
                   true});

    std::string evidence = Str(
        "CapEff=0x%llx（%s CAP_SYS_NICE）、RLIMIT_RTPRIO 软=%s 硬=%s、"
        "二进制 %s %s",
        static_cast<unsigned long long>(host.cap_eff),
        HasCapability(host.cap_eff, 23) ? "有" : "无", FormatRlimitCount(host.rtprio_soft).c_str(),
        FormatRlimitCount(host.rtprio_hard).c_str(),
        host.self_path.empty() ? "路径未知" : host.self_path.c_str(),
        host.binary_has_capability ? "已带 security.capability" : "无 security.capability");
    AddFix(fixes, check.title, check.grade, "SCHED_FIFO " + check.detail, evidence,
           std::move(commands), level, verification);
}

void AddMlockFix(std::vector<FixItem>* fixes, const CheckResult& check, const HostFacts& host) {
    const uint64_t target = 8 * kMiB;  // 8 MiB 足够暴露 2 MiB 级别的上限
    uint64_t effective = 0;
    const int probe = ProbeMlockUnderHardLimit(target, &effective);
    const std::string user = ShellUser(host);
    std::vector<FixCommand> commands;
    std::string verification;
    FixLevel level = FixLevel::kPartial;

    if (probe == 0) {
        commands.push_back(FixCommand{Str("ulimit -l %llu   # 或: prlimit --memlock=%llu -- <命令>",
                                          static_cast<unsigned long long>(effective / kKiB),
                                          static_cast<unsigned long long>(effective / kKiB)),
                                      "本机实测：把 RLIMIT_MEMLOCK 提到硬上限后 mlock 成功",
                                      false});
        level = FixLevel::kVerified;
        verification =
            Str("刚才在本进程里把 RLIMIT_MEMLOCK 提到硬上限（%s）并成功锁住 %s，"
                "随后已恢复原 rlimit",
                effective == UINT64_MAX ? "unlimited" : FormatBytes(effective).c_str(),
                FormatBytes(target).c_str());
    } else {
        verification =
            Str("已实测即使把软上限提到硬上限（%s），mlock(%s) 仍失败（%s）；"
                "硬上限只能由 limits.conf 抬高，需要 root + 重新登录，本机未执行",
                host.memlock_hard == static_cast<uint64_t>(RLIM_INFINITY)
                    ? "unlimited"
                    : FormatBytes(host.memlock_hard).c_str(),
                FormatBytes(target).c_str(), std::strerror(probe));
    }
    commands.push_back(
        FixCommand{Str("sudo sh -c 'echo \"%s - memlock unlimited\" >> %s/%s'", user.c_str(),
                       host.limits_dir.c_str(), host.limits_file.c_str()),
                   Str("给用户 %s 放开锁定内存（当前硬上限 %s，够不够看通道段总大小）；"
                       "写入后要重新登录才生效",
                       user.c_str(),
                       host.memlock_hard == static_cast<uint64_t>(RLIM_INFINITY)
                           ? "unlimited"
                           : FormatBytes(host.memlock_hard).c_str()),
                   true});

    AddFix(fixes, check.title, check.grade, "mlock 受限：" + check.detail,
           Str("RLIMIT_MEMLOCK 软=%s 硬=%s、CapEff %s CAP_IPC_LOCK",
               FormatRlimit(host.memlock_soft).c_str(), FormatRlimit(host.memlock_hard).c_str(),
               HasCapability(host.cap_eff, 14) ? "含" : "不含"),
           std::move(commands), level, verification);
}

/// RT 核隔离：这条建议必须用本机真实的核号。策略是"取编号最大的 k 个核"，
/// k = min(8, max(1, 核数/4))，把低编号留给内核线程/中断。
void AddIsolationFix(std::vector<FixItem>* fixes, const CheckResult& check, const HostFacts& host) {
    const std::string isolcpus = KernelCmdlineValue(host.cmdline, "isolcpus");
    const std::string nohz = KernelCmdlineValue(host.cmdline, "nohz_full");
    const std::string rcu = KernelCmdlineValue(host.cmdline, "rcu_nocbs");
    if (!isolcpus.empty() || !nohz.empty()) {
        return;  // 已经隔离过：不再给建议（避免"每条机器都推同样的话"）
    }

    const std::vector<int> cpus = ParseCpuList(host.online_list);
    if (cpus.empty()) {
        AddFix(fixes, check.title, Grade::kWarn, "无法隔离 RT 核：读不到在线 CPU 列表",
               Str("online=%s、cmdline 里没有 isolcpus/nohz_full",
                   host.online_list.empty() ? "（空）" : host.online_list.c_str()),
               {}, FixLevel::kUnverified,
               "无法安全地给出核号：/sys/devices/system/cpu/online 不可读，"
               "请人工确认核号后自己写 isolcpus=<核号>");
        return;
    }
    if (cpus.size() < 2) {
        AddFix(fixes, check.title, Grade::kWarn,
               Str("没有可隔离的 RT 核（本机只有 %zu 个在线核）", cpus.size()),
               Str("online=%s，numa=%d",
                   host.online_list.empty() ? "未知" : host.online_list.c_str(), host.numa_nodes),
               {}, FixLevel::kUnverified, "无法用命令修复：核数不够，需要给虚拟机/容器加核");
        return;
    }

    size_t reserve = static_cast<size_t>(host.online_cores > 0 ? host.online_cores : 0) / 4;
    reserve = std::min<size_t>(std::max<size_t>(reserve, 1), 8);
    reserve = std::min(reserve, cpus.size() - 1);  // 至少留 1 个核给内核
    std::vector<int> chosen(cpus.end() - static_cast<long>(reserve), cpus.end());
    const std::string cores = FormatCpuList(chosen);
    const std::string args =
        Str("isolcpus=%s nohz_full=%s rcu_nocbs=%s", cores.c_str(), cores.c_str(), cores.c_str());

    std::vector<FixCommand> commands;
    if (!host.grub_default.empty() && host.has_update_grub) {
        commands.push_back(FixCommand{
            Str("sudo sed -i 's/^GRUB_CMDLINE_LINUX_DEFAULT=\"\\(.*\\)\"/"
                "GRUB_CMDLINE_LINUX_DEFAULT=\"\\1 %s\"/' %s && sudo update-grub",
                args.c_str(), host.grub_default.c_str()),
            Str("把 %s 加进 GRUB_CMDLINE_LINUX_DEFAULT（当前值 \"%s\"），然后重启；"
                "不想重启的话可以先用 cgroup cpuset（systemd 的 AllowedCPUs=%s）把这几个核"
                "划给 keel 进程，效果相近但不是内核级隔离",
                args.c_str(), host.grub_cmdline.c_str(), cores.c_str()),
            false});
    } else {
        commands.push_back(FixCommand{
            Str("sudo grubby --update-kernel=ALL --args=\"%s\"", args.c_str()),
            "本机没有 /etc/default/grub（或没有 update-grub）：按发行版用 grubby 追加内核参数",
            false});
    }

    AddFix(fixes, check.title, Grade::kWarn,
           Str("未隔离 RT 核：内核命令行没有 isolcpus/nohz_full（本机 %ld 核，隔离 %s）",
               host.online_cores, cores.c_str()),
           Str("online=%s、当前 cmdline: %s、GRUB_CMDLINE_LINUX_DEFAULT=\"%s\"",
               host.online_list.empty() ? "未知" : host.online_list.c_str(),
               host.cmdline.empty() ? "不可读" : host.cmdline.c_str(), host.grub_cmdline.c_str()),
           std::move(commands), FixLevel::kUnverified,
           Str("改内核启动参数必须重启，本机未执行；已确认 %s 与 update-grub 存在、"
               "核号 %s 在本机在线",
               host.grub_default.empty() ? "grubby" : host.grub_default.c_str(), cores.c_str()));
}

void AddRealtimeKernelFix(std::vector<FixItem>* fixes, const CheckResult& check) {
    AddFix(fixes, check.title, check.grade, "内核不是 PREEMPT_RT：" + check.detail,
           Str("uname -r 见上面的 detail；/sys/kernel/realtime %s；本机 rt 内核包名未验证",
               ::access("/sys/kernel/realtime", R_OK) == 0 ? "存在" : "不存在"),
           {FixCommand{"apt-cache search --names-only '^linux-image.*-rt' | head",
                       "先查本机 apt 源里有没有 RT 内核包（不同发行版包名不同，不替你猜）", false}},
           FixLevel::kUnverified,
           "装 RT 内核 + 重启不在本工具的验证范围内；只确认了本机没有 "
           "/sys/kernel/realtime");
}

void AddGovernorFix(std::vector<FixItem>* fixes, const CheckResult& check, const HostFacts& host) {
    if (host.governor_path.empty()) {
        AddFix(
            fixes, check.title, check.grade, "调频策略不可控（没有 cpufreq 接口）",
            Str("cpu0..cpu63 都没有 scaling_governor（虚拟机/容器常见）；%ld 核、%d 个 NUMA 节点",
                host.online_cores, host.numa_nodes),
            {}, FixLevel::kUnverified,
            "无法用命令修复：虚拟机/容器里通常没有 cpufreq，需在宿主机或 BIOS 侧"
            "把性能模式定死");
        return;
    }
    std::vector<FixCommand> commands;
    if (host.has_cpupower) {
        commands.push_back(FixCommand{"sudo cpupower frequency-set -g performance",
                                      "一次设置所有核（cpupower 在本机存在）", false});
    }
    commands.push_back(FixCommand{
        Str("sudo sh -c 'for f in /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor; "
            "do echo performance > $f; done'"),
        Str("或不装 cpupower，直接写 sysfs（当前 %s=%s）", host.governor_path.c_str(),
            host.governor_value.empty() ? "?" : host.governor_value.c_str()),
        !host.has_cpupower});
    AddFix(fixes, check.title, check.grade,
           Str("CPU 调频不是 performance（当前 %s）", host.governor_value.c_str()),
           Str("%s = %s", host.governor_path.c_str(), host.governor_value.c_str()),
           std::move(commands), FixLevel::kUnverified,
           "写 sysfs 需要 root，本机未执行；重启后会被发行版默认策略覆盖，"
           "需要 rc.local/systemd 固化");
}

void AddThpFix(std::vector<FixItem>* fixes, const CheckResult& check, const HostFacts& host) {
    if (host.thp_path.empty()) {
        AddFix(fixes, check.title, check.grade, "透明大页状态不可读", "两个候选路径都打不开", {},
               FixLevel::kUnverified, "无法用命令修复：内核没有暴露 THP 开关");
        return;
    }
    std::vector<FixCommand> commands;
    commands.push_back(
        FixCommand{Str("sudo sh -c 'echo madvise > %s'", host.thp_path.c_str()),
                   Str("当前 %s = %s；改成 madvise（推荐）或 never", host.thp_path.c_str(),
                       host.thp_active.empty() ? "?" : host.thp_active.c_str()),
                   false});
    AddFix(fixes, check.title, check.grade, Str("透明大页处于 %s", host.thp_active.c_str()),
           Str("%s 的活动值是 [%s]", host.thp_path.c_str(), host.thp_active.c_str()),
           std::move(commands), FixLevel::kUnverified,
           "写 sysfs 需要 root，本机未执行；重启后失效，需要固化到 systemd unit");
}

void AddShmFix(std::vector<FixItem>* fixes, const CheckResult& check, const ShmMountInfo& shm) {
    if (!shm.available) {
        AddFix(fixes, check.title, check.grade, "/dev/shm 不可用",
               shm.error.empty() ? "statvfs 失败" : shm.error, {}, FixLevel::kUnverified,
               "无法用命令修复：/dev/shm 没挂载或没有权限，需要先修挂载");
        return;
    }
    std::vector<FixCommand> commands;
    std::string problem;
    std::string verification;
    auto append_problem = [&problem](const std::string& text) {
        if (!problem.empty()) {
            problem += "；";
        }
        problem += text;
    };
    if (shm.avail_bytes < 64 * kMiB) {
        append_problem(Str("/dev/shm 只剩 %s 可用（keel 的段按 max_subscribers 预留）",
                           FormatBytes(shm.avail_bytes).c_str()));
        commands.push_back(
            FixCommand{Str("sudo mount -o remount,size=1G %s", shm.mount_point.c_str()),
                       Str("当前挂载 %s 选项 %s；1 GiB 只是起步值，按部署配置的段总量定",
                           shm.mount_point.c_str(), shm.options.c_str()),
                       false});
        verification = "remount 需要 root，本机未执行";
    } else if (shm.fs_type != "tmpfs") {
        append_problem(Str("/dev/shm 不是 tmpfs（%s）", shm.fs_type.c_str()));
        commands.push_back(FixCommand{
            Str("sudo mount -t tmpfs -o size=1G,mode=1777 tmpfs %s", shm.mount_point.c_str()),
            "把 shm 挂成 tmpfs，避免共享内存落盘带来不可预测的延迟", false});
        verification = "mount 需要 root，本机未执行";
    }
    if (!shm.writable) {
        append_problem("/dev/shm 对当前用户不可写");
        commands.push_back(FixCommand{Str("sudo chmod 1777 %s", shm.mount_point.c_str()),
                                      "恢复 sticky 位与全局可写（POSIX shm 要求）", false});
        verification = "chmod 需要 root，本机未执行";
    }
    if (commands.empty()) {
        return;
    }
    AddFix(fixes, check.title, check.grade, problem,
           Str("挂载点 %s（%s），可用 %s / 总量 %s，选项 %s", shm.mount_point.c_str(),
               shm.fs_type.c_str(), FormatBytes(shm.avail_bytes).c_str(),
               FormatBytes(shm.total_bytes).c_str(), shm.options.c_str()),
           std::move(commands), FixLevel::kUnverified, verification);
}

void AddClockFix(std::vector<FixItem>* fixes, const CheckResult& check, const HostFacts& host) {
    std::vector<FixCommand> commands;
    if (!host.clocksource_available.empty() &&
        host.clocksource_available != host.clocksource_current) {
        commands.push_back(
            FixCommand{Str("sudo sh -c 'echo %s > /sys/devices/system/clocksource/clocksource0/"
                           "current_clocksource'",
                           host.clocksource_available.c_str()),
                       Str("当前 clocksource=%s，可用: %s（内核参数 clocksource= 也可以固化）",
                           host.clocksource_current.c_str(), host.clocksource_available.c_str()),
                       false});
    }
    AddFix(fixes, check.title, check.grade, "时钟粒度太粗：" + check.detail,
           Str("current_clocksource=%s available=%s",
               host.clocksource_current.empty() ? "未知" : host.clocksource_current.c_str(),
               host.clocksource_available.empty() ? "未知" : host.clocksource_available.c_str()),
           std::move(commands), FixLevel::kUnverified, "换时钟源需要 root（或重启），本机未执行");
}

std::vector<FixItem> BuildFixes(const std::vector<CheckResult>& checks, const HostFacts& host,
                                const ShmMountInfo& shm, const std::string& config_path,
                                ConfigStatus config_status) {
    std::vector<FixItem> fixes;
    for (const CheckResult& check : checks) {
        // "内核实时抢占"一项里装着两件事（isolcpus 与 PREEMPT_RT）：隔离与否和
        // grade 无关（有 RT 内核但没隔离时 grade 仍是 ok），所以单独处理。
        if (check.title == "内核实时抢占") {
            AddIsolationFix(&fixes, check, host);
            if (check.grade != Grade::kOk) {
                AddRealtimeKernelFix(&fixes, check);
            }
            continue;
        }
        if (check.grade == Grade::kOk) {
            continue;
        }
        if (check.title == "SCHED_FIFO") {
            AddSchedFix(&fixes, check, host);
        } else if (check.title == "mlock 能力") {
            AddMlockFix(&fixes, check, host);
        } else if (check.title == "CPU 调频") {
            AddGovernorFix(&fixes, check, host);
        } else if (check.title == "透明大页") {
            AddThpFix(&fixes, check, host);
        } else if (check.title == "/dev/shm 空间") {
            AddShmFix(&fixes, check, shm);
        } else if (check.title == "时钟分辨率") {
            AddClockFix(&fixes, check, host);
        } else if (check.title == "CPU 与 NUMA") {
            if (host.online_cores < 2) {
                AddFix(&fixes, check.title, check.grade, "核数不足：" + check.detail,
                       Str("online=%ld", host.online_cores), {}, FixLevel::kUnverified,
                       "无法用命令修复：需要给这台机器/虚拟机加核");
            }
        }
    }
    // 配置类问题不是命令能修的，但也要出现在清单里，并明确说"这里不修"。
    if (config_status != ConfigStatus::kOk && !config_path.empty()) {
        FixItem item;
        item.check = "部署配置";
        item.grade = Grade::kBad;
        item.problem = config_status == ConfigStatus::kIo ? "配置文件读不到"
                                                          : "配置文件不合法（解析/校验/预算）";
        item.evidence = "路径: " + config_path;
        item.level = FixLevel::kUnverified;
        item.verification =
            "配置内容只能人工改（doctor --fix 不写文件、不改配置），"
            "请按上面诊断里的 file:line 修改后重跑";
        fixes.push_back(std::move(item));
    }
    return fixes;
}

void RenderFixes(const std::vector<FixItem>& fixes) {
    if (fixes.empty()) {
        WriteStdout("  ✅ 没有需要修复的项：全部检查通过，不需要任何命令\n");
        return;
    }
    for (const FixItem& fix : fixes) {
        WriteStdout(Str("%s %s\n", GradeBadge(fix.grade), fix.problem.c_str()).c_str());
        if (!fix.evidence.empty()) {
            WriteStdout("   本机: " + fix.evidence + "\n");
        }
        for (size_t i = 0; i < fix.commands.size(); ++i) {
            const FixCommand& command = fix.commands[i];
            WriteStdout((i == 0 ? "   建议: " : "   或:   ") + command.text + "\n");
            if (!command.note.empty()) {
                WriteStdout("          " + command.note + "\n");
            }
        }
        if (fix.commands.empty()) {
            WriteStdout("   建议: （没有可自动执行的命令，见上面的验证说明）\n");
        }
        WriteStdout(
            Str("   验证: %s — %s\n", FixLevelName(fix.level), fix.verification.c_str()).c_str());
    }
    WriteStdout("\n  以上命令只列出、不执行（doctor 仍然只读）。执行前请核对路径与用户名。\n");
}

void DoctorUsage() {
    WriteStdout(
        "用法: keel-cli doctor [--config <file>] [--fix] [--json] [--no-color]\n"
        "\n"
        "机器能力体检：回答\"这台机器能不能跑 keel\"。\n"
        "\n"
        "  --config <file>   额外校验一份部署配置（解析 + 加载期校验 + 预算 + 通道安全开关）\n"
        "                    按后缀选解析器：.yaml / .yml 走 YAML，其余走行式 DSL\n"
        "  --fix             为每个 ❌/⚠️ 项给出**本机可直接执行**的修复命令清单\n"
        "  --json            以 JSON 输出（机器可读，便于接监控）\n"
        "  --no-color        禁用 ANSI 颜色（管道里默认就没有）\n"
        "  -h, --help        显示本帮助\n"
        "\n"
        "检查项：时钟分辨率、/dev/shm 空间与挂载参数、mlock、SCHED_FIFO、CPU/NUMA、\n"
        "内核抢占、调频策略、透明大页；带 --config 时再加解析/校验/通道安全开关/内存预算/\n"
        "CPU 预算。\n"
        "\n"
        "通道安全开关（auth / integrity）判 ⚠️ 而不是 ❌：部署图只声明模式，密钥由装配层\n"
        "注入，本命令没有任何密钥来源，能报告的是\"哪些通道要求认证、缺钥时 Build 会失败\n"
        "(E_CONTEXT_AUTH_KEY_MISSING)\"，不是\"密钥在不在\"。\n"
        "\n"
        "--fix 只给命令，一条都不执行（doctor 仍然只读）。每条建议都由本机实测状态\n"
        "算出（核数与核号、当前 limits、当前内核命令行、二进制真实路径），并标注\n"
        "验证等级：已验证（在本进程里做过等价操作）/ 部分验证（诊断与前置条件成立，\n"
        "最后一步要 root）/ 未验证（需要 root、重启或换内核）。\n"
        "\n"
        "判定：✅ 满足 / ⚠️ 能跑但降级 / ❌ 不满足（影响正确性或根本跑不起来）。\n"
        "退出码：0 = 体检完成（含 ⚠️/❌ 环境项）；3 = 配置文件不合法（解析/校验/预算）；\n"
        "        5 = 配置文件打不开或读不了；2 = 参数错误。\n"
        "不要把环境项的 ⚠️/❌ 当失败：它们在 JSON 的 checks[] 里，退出码只看配置。\n");
}

std::string JsonEscape(const std::string& text) {
    std::string out;
    for (char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (byte < 0x20) {
                    out += Str("\\u%04x", static_cast<unsigned>(byte));
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    return out;
}

/// 极简 JSON 写入器：只覆盖本文件要输出的对象/数组/标量，自动处理逗号。
///
/// 为什么手写而不引第三方库：keel-cli 不依赖任何外部库，而这里只需要 4 种
/// 固定形状的输出。手写字符串拼接最容易犯的错是漏/多逗号——一旦漏了，
/// `python3 -c json.load` 立刻报错，所以把逗号交给状态机而不是人眼。
class JsonWriter {
public:
    void BeginObject() {
        ValuePrefix();
        out_ += '{';
        stack_.push_back(State{});
    }
    void EndObject() {
        out_ += '}';
        stack_.pop_back();
    }
    void BeginArray() {
        ValuePrefix();
        out_ += '[';
        stack_.push_back(State{});
    }
    void EndArray() {
        out_ += ']';
        stack_.pop_back();
    }
    void Key(const char* key) {
        MemberPrefix();
        out_ += '"';
        out_ += key;  // 键名只允许 ASCII 字面量：机器可读字段名必须稳定
        out_ += "\":";
        key_pending_ = true;
    }
    void String(const std::string& value) {
        ValuePrefix();
        out_ += '"';
        out_ += JsonEscape(value);
        out_ += '"';
    }
    void U64(uint64_t value) {
        ValuePrefix();
        out_ += std::to_string(value);
    }
    void Double(double value) {
        ValuePrefix();
        out_ += Str("%.3f", value);
    }
    void Bool(bool value) {
        ValuePrefix();
        out_ += value ? "true" : "false";
    }
    void Null() {
        ValuePrefix();
        out_ += "null";
    }
    /// 可选整数：没有值时写 null（比 0 诚实，脚本能区分"没有"和"为零"）。
    void OptionalU64(bool has_value, uint64_t value) {
        if (has_value) {
            U64(value);
        } else {
            Null();
        }
    }
    const std::string& str() const { return out_; }

private:
    struct State {
        bool first = true;
    };
    /// 对象成员之间的逗号（数组元素也走同一套 first 标记）。
    void MemberPrefix() {
        if (stack_.empty()) {
            return;
        }
        State& state = stack_.back();
        if (!state.first) {
            out_ += ',';
        }
        state.first = false;
    }
    /// 值的位置：紧跟在 Key() 之后时不写逗号（Key 已经处理过）。
    void ValuePrefix() {
        if (key_pending_) {
            key_pending_ = false;
            return;
        }
        MemberPrefix();
    }

    std::string out_;
    std::vector<State> stack_;
    bool key_pending_ = false;
};

const char* GradeName(Grade grade) {
    switch (grade) {
        case Grade::kOk:
            return "ok";
        case Grade::kWarn:
            return "warn";
        case Grade::kBad:
            return "bad";
    }
    return "unknown";
}

int RunDoctor(const std::vector<std::string>& args) {
    std::string config_path;
    bool json = false;
    bool fix = false;
    bool help = false;
    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        std::string value;
        std::string error;
        if (arg == "-h" || arg == "--help") {
            help = true;
            continue;
        }
        if (arg == "--json") {
            json = true;
            continue;
        }
        if (arg == "--fix") {
            fix = true;
            continue;
        }
        if (arg == "--no-color") {
            (void)::setenv("KEEL_CLI_NO_COLOR", "1", 1);
            continue;
        }
        if (ArgMatches(arg, "--config")) {
            if (!TakeValue(args, &index, arg, "--config", &value, &error)) {
                return UsageError("doctor", error, DoctorUsage);
            }
            config_path = value;
            continue;
        }
        return UsageError("doctor", "未知参数 \"" + arg + "\"", DoctorUsage);
    }
    if (help) {
        DoctorUsage();
        return kExitOk;
    }

    const ShmMountInfo shm = InspectShmMount(kDefaultShmDir);

    std::vector<CheckResult> checks;
    checks.push_back(CheckClock());
    checks.push_back(CheckShm(shm));
    checks.push_back(CheckMlock());
    checks.push_back(CheckRtSched());
    checks.push_back(CheckCpu());
    checks.push_back(CheckKernel());
    checks.push_back(CheckGovernor());
    checks.push_back(CheckTransparentHugePage());

    bool config_failed = false;
    ConfigStatus config_status = ConfigStatus::kOk;
    const bool config_requested = !config_path.empty();
    LoadedConfig loaded;
    if (config_requested) {
        // 只加载一次：下面的 JSON 还要报"按哪种格式解析"与安全开关的结构化字段。
        loaded = LoadDeploymentConfig(config_path);
        config_status = AppendConfigChecks(loaded, config_path, shm, &checks, &config_failed);
        // 目录这类"fopen 成功但读不出内容"的路径可能被解析器报成语法错误；
        // 用 FileReadable 复核一次，确保这类路径稳定落到 IO(5) 而不是配置错(3)。
        if (!FileReadable(config_path)) {
            config_status = ConfigStatus::kIo;
        }
        config_failed = config_status != ConfigStatus::kOk;
    }
    const char* config_status_name = !config_requested                         ? "not-requested"
                                     : config_status == ConfigStatus::kIo      ? "io"
                                     : config_status == ConfigStatus::kInvalid ? "invalid"
                                                                               : "ok";

    // --fix 只在被要求时才算：它要读 limits.d、/etc/default/grub、xattr 等，
    // 普通体检没必要碰这些。
    std::vector<FixItem> fixes;
    if (fix) {
        const HostFacts host = CollectHostFacts();
        fixes = BuildFixes(checks, host, shm, config_path, config_status);
    }

    size_t ok_count = 0;
    size_t warn_count = 0;
    size_t bad_count = 0;
    for (const CheckResult& check : checks) {
        switch (check.grade) {
            case Grade::kOk:
                ++ok_count;
                break;
            case Grade::kWarn:
                ++warn_count;
                break;
            case Grade::kBad:
                ++bad_count;
                break;
        }
    }

    struct utsname info{};
    std::string host = "unknown";
    std::string release = "unknown";
    std::string machine = "unknown";
    if (::uname(&info) == 0) {
        host = info.nodename;
        release = info.release;
        machine = info.machine;
    }
    const long online = ::sysconf(_SC_NPROCESSORS_ONLN);
    const int numa_nodes =
        CountCpuList(TrimAscii(ReadTextFileOr("/sys/devices/system/node/online", "")));
    const uid_t uid = ::geteuid();

    if (json) {
        JsonWriter writer;
        writer.BeginObject();
        writer.Key("schema");
        writer.U64(kJsonSchema);
        writer.Key("version");
        writer.String(kVersion);
        writer.Key("command");
        writer.String("doctor");
        writer.Key("host");
        writer.String(host);
        writer.Key("kernel");
        writer.String(release);
        writer.Key("machine");
        writer.String(machine);
        writer.Key("config_path");
        if (config_requested) {
            writer.String(config_path);
        } else {
            writer.Null();
        }
        writer.Key("config_status");
        writer.String(config_status_name);
        writer.Key("config_failed");
        writer.Bool(config_failed);
        // 读的是哪一套格式：这条信息以前只能靠猜（doctor 只认行式 DSL），现在
        // 它直接进 JSON，脚本与人都能核对"我给的 .yaml 到底被谁解析了"。
        writer.Key("config_format");
        if (config_requested) {
            writer.String(ConfigFormatKey(loaded.format));
        } else {
            writer.Null();
        }
        // 通道安全开关。配置没解析成功时写 null（不是空对象）：空对象会被读成
        // "查过了，没有认证通道"，而真相是"根本没查到"。
        writer.Key("security");
        if (!config_requested || !loaded.ok) {
            writer.Null();
        } else {
            const SecuritySummary summary = SummarizeSecurity(loaded.graph);
            writer.BeginObject();
            writer.Key("auth_channels");
            writer.BeginArray();
            for (const keel::deploy::ChannelSpec* channel : summary.auth_channels) {
                writer.BeginObject();
                writer.Key("name");
                writer.String(channel->name);
                writer.Key("mode");
                writer.String(keel::deploy::AuthModeName(channel->auth));
                writer.EndObject();
            }
            writer.EndArray();
            writer.Key("integrity_channels");
            writer.BeginArray();
            for (const keel::deploy::ChannelSpec* channel : summary.integrity_channels) {
                writer.String(channel->name);
            }
            writer.EndArray();
            // 声明了认证 = 装配层必须注入密钥；这是"这份图对装配层的要求"。
            writer.Key("needs_assembly_keys");
            writer.Bool(!summary.auth_channels.empty());
            // 本工具没有任何密钥来源，所以它永远无法说"密钥在"——写死 "none"
            // 比写一个看起来像结论的 true/false 诚实。
            writer.Key("key_source");
            writer.String("none");
            writer.Key("note");
            writer.String(
                "密钥不在部署图里：声明了 auth 的通道需要装配层注入 "
                "ContextOptions::auth_keys；缺钥时 Context::Build 失败 "
                "E_CONTEXT_AUTH_KEY_MISSING，不会降级成 none");
            writer.EndObject();
        }
        writer.Key("checks");
        writer.BeginArray();
        for (const CheckResult& check : checks) {
            writer.BeginObject();
            writer.Key("title");
            writer.String(check.title);
            writer.Key("grade");
            writer.String(GradeName(check.grade));
            writer.Key("detail");
            writer.String(check.detail);
            writer.Key("notes");
            writer.BeginArray();
            for (const std::string& note : check.notes) {
                writer.String(note);
            }
            writer.EndArray();
            writer.EndObject();
        }
        writer.EndArray();
        writer.Key("summary");
        writer.BeginObject();
        writer.Key("ok");
        writer.U64(ok_count);
        writer.Key("warn");
        writer.U64(warn_count);
        writer.Key("bad");
        writer.U64(bad_count);
        writer.EndObject();

        // --fix 没要求时写 null 而不是空数组：空数组会被脚本读成"查过了，没意见"。
        writer.Key("fixes");
        if (!fix) {
            writer.Null();
        } else {
            writer.BeginArray();
            for (const FixItem& item : fixes) {
                writer.BeginObject();
                writer.Key("check");
                writer.String(item.check);
                writer.Key("grade");
                writer.String(GradeName(item.grade));
                writer.Key("problem");
                writer.String(item.problem);
                writer.Key("evidence");
                writer.String(item.evidence);
                writer.Key("level");
                writer.String(FixLevelKey(item.level));
                writer.Key("verification");
                writer.String(item.verification);
                writer.Key("commands");
                writer.BeginArray();
                for (const FixCommand& command : item.commands) {
                    writer.BeginObject();
                    writer.Key("text");
                    writer.String(command.text);
                    writer.Key("note");
                    writer.String(command.note);
                    writer.Key("alternative");
                    writer.Bool(command.alternative);
                    writer.EndObject();
                }
                writer.EndArray();
                writer.EndObject();
            }
            writer.EndArray();
        }
        writer.EndObject();
        WriteStdout(writer.str() + "\n");
        return config_status == ConfigStatus::kIo        ? kExitIo
               : config_status == ConfigStatus::kInvalid ? kExitConfig
                                                         : kExitOk;
    }

    WriteStdout(Paint(Tone::kAccent, kVersion) + " — 这台机器能不能跑 keel\n\n");
    WriteStdout(Str("主机: %s  Linux %s (%s), %ld 逻辑核, %s\n", host.c_str(), release.c_str(),
                    machine.c_str(), online,
                    numa_nodes > 0 ? Str("%d 个 NUMA 节点", numa_nodes).c_str() : "NUMA 未知")
                    .c_str());
    WriteStdout(
        Str("用户: uid=%u %s\n", static_cast<unsigned>(uid),
            uid == 0 ? "（root：mlock/SCHED_FIFO 通常可用）" : "（非 root：RT 能力可能受限）")
            .c_str());
    WriteStdout(Str("时间: %s\n", LocalStamp().c_str()).c_str());
    WriteStdout("判定: ✅ 满足推荐条件 / ⚠️ 能跑但降级 / ❌ 不满足（影响正确性或根本跑不起来）\n");

    size_t shown_checks = 0;
    for (const CheckResult& check : checks) {
        if (shown_checks == 8 && !config_path.empty()) {
            PrintSection("部署配置");
        }
        PrintCheck(check);
        ++shown_checks;
    }

    PrintSection("总结");
    WriteStdout(Str("  %s %zu 项通过    %s %zu 项降级    %s %zu 项不满足（共 %zu 项）\n",
                    GradeBadge(Grade::kOk), ok_count, GradeBadge(Grade::kWarn), warn_count,
                    GradeBadge(Grade::kBad), bad_count, checks.size())
                    .c_str());
    if (bad_count == 0 && warn_count == 0) {
        WriteStdout("  结论: 全部满足，这台机器可以跑 keel\n");
    } else if (bad_count == 0) {
        WriteStdout(
            Str("  结论: 可以跑 keel，但有 %zu 项降级（见 ⚠️，不影响功能，影响抖动与容量）\n",
                warn_count)
                .c_str());
    } else {
        WriteStdout(Str("  结论: 有 %zu 项不满足（见 ❌），先修这些再上线\n", bad_count).c_str());
    }
    WriteStdout("  提示: 本命令只读；探测项（mlock 一页、SCHED_FIFO 试一次）都已立即还原。\n");

    if (fix) {
        PrintSection("修复建议");
        RenderFixes(fixes);
    }
    return config_status == ConfigStatus::kIo        ? kExitIo
           : config_status == ConfigStatus::kInvalid ? kExitConfig
                                                     : kExitOk;
}

// ================================================================ top
//
// 只读地盯住跨进程注册表：每条通道的发布者、心跳、布局，以及数据面段头里的
// 序号/读者数/撕裂数/驱逐数。没有新数据就不刷新（管道里不该每秒吐一屏一样的内容）。
//
// 历史（--history）：每拍只记一个数——本拍的**迟到**，即"计划采样时刻 → 这一拍
// 数据读完"的耗时。它是 top 能在微秒尺度上直接观测的唯一量：注册表与段头里的
// 计数器本身不带时间戳，而"偶发 200 us 迟到"正是一次唤醒/扫描被拖后的结果。
// 留最近 N 个点，再用**精确排序分位**回答"过去 10 分钟的 p99 是多少"——一次
// 瞬时快照永远回答不了这个问题，这也是原来只能人工盯屏的根因。

volatile sig_atomic_t g_interrupted = 0;

void HandleInterrupt(int) {
    g_interrupted = 1;
}

void InstallInterruptHandlers() {
    struct sigaction action{};
    action.sa_handler = HandleInterrupt;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;  // 不设 SA_RESTART：让等待中的系统调用被打断
    (void)::sigaction(SIGINT, &action, nullptr);
    (void)::sigaction(SIGTERM, &action, nullptr);
}

// ---- 历史分位
//
// 算法：窗口内的点排一次序，取 nearest-rank（第 ceil(p*n) 个，1-based）。
// 不做线性插值——插值在"1..1000 各一次"这种已知分布上会给出 p50=500.5 这种
// 没有观测支撑的数，而运维要看的是"真实发生过的那一档"。
//
// 为什么不用 metrics.h 的 keel::Histogram：那是定点分桶（16 细分），Quantile()
// 返回命中桶的上界，相对误差 <= 6.25%（见 metrics.h 头部）。对速率/间隔统计
// 够用，但这里要回答的恰恰是"p99 是 42.3 us 还是 45.1 us"——6.25% 足以把一次
// 200 us 的偶发迟到算成别的量级。600 个 uint64 常驻 4.8 KiB，每拍排一次序远
// 低于一次采样本身的耗时，这个规模上没有理由用近似。
//
// 分位用整数千分位算（rank = ceil(permille*n/1000)），不碰浮点：0.99*1000 在
// double 里是 989.999...，ceil 之后能不能得到 990 全看舍入。

/// 默认历史窗口：600 点 = 10 分钟 @ 1 Hz。
constexpr size_t kDefaultHistoryPoints = 600;
/// --history / --window 的上限：24 小时 @ 1 Hz。再大就不是"最近一段时间"了，
/// 而且每拍排序的开销会开始影响采样本身——那正是本功能要量的东西。
constexpr size_t kMaxHistoryPoints = 86400;

/// 环形缓冲：只保留最近 capacity 个点，写满之后最老的被挤出去。
///
/// 为什么不是无限增长的 deque：1 Hz 跑一晚上就是 3 万个点，内存会一直涨，而
/// "10 分钟之前的 p99"对定位抖动已经没有意义。固定容量让内存是常数
/// （600 点 = 4.8 KiB），也保证每拍排序的对象大小有上界。
class SampleRing {
public:
    void SetCapacity(size_t capacity) {
        capacity_ = capacity;
        buffer_.assign(capacity, 0);
        head_ = 0;
        count_ = 0;
        seen_ = 0;
    }
    size_t capacity() const { return capacity_; }
    size_t size() const { return count_; }
    /// 累计观察数（含已经被挤出窗口的点）。
    uint64_t seen() const { return seen_; }
    /// 被环形缓冲挤掉的点数。> 0 说明窗口已经滚过去了。
    uint64_t dropped() const { return seen_ - static_cast<uint64_t>(count_); }

    void Add(uint64_t value) {
        ++seen_;
        if (capacity_ == 0) {
            return;  // --history 0：不保留历史
        }
        if (count_ < capacity_) {
            buffer_[(head_ + count_) % capacity_] = value;
            ++count_;
            return;
        }
        buffer_[head_] = value;  // 覆盖最老的点
        head_ = (head_ + 1) % capacity_;
    }

    /// 最近 window 个点（window = 0 表示全部），升序返回。
    std::vector<uint64_t> RecentSorted(size_t window) const {
        const size_t take = window == 0 || window > count_ ? count_ : window;
        std::vector<uint64_t> values(take);
        if (take == 0) {
            return values;
        }
        for (size_t i = 0; i < take; ++i) {
            // i = 0 是最新点；从后往前取
            values[i] = buffer_[(head_ + count_ - 1 - i) % capacity_];
        }
        std::sort(values.begin(), values.end());
        return values;
    }

private:
    std::vector<uint64_t> buffer_;
    size_t capacity_ = 0;
    size_t head_ = 0;  ///< 最老的点
    size_t count_ = 0;
    uint64_t seen_ = 0;
};

/// nearest-rank 分位：permille=500 → p50，990 → p99，999 → p999。
/// sorted 必须升序；空序列返回 0（调用方自己判断 samples == 0）。
uint64_t QuantilePermille(const std::vector<uint64_t>& sorted, uint32_t permille) {
    if (sorted.empty()) {
        return 0;
    }
    const uint64_t n = static_cast<uint64_t>(sorted.size());
    uint64_t rank = (n * permille + 999) / 1000;  // ceil(n*permille/1000)
    if (rank < 1) {
        rank = 1;
    }
    if (rank > n) {
        rank = n;
    }
    return sorted[static_cast<size_t>(rank - 1)];
}

/// 一份历史报告。JSON 与文本都从它渲染，避免"人看到的"与"脚本读到的"不一致。
struct HistoryReport {
    bool enabled = false;
    size_t capacity = 0;   ///< 环形缓冲容量（--history）
    size_t window = 0;     ///< 参与分位的最近点数上限（--window，默认 = capacity）
    size_t samples = 0;    ///< 实际参与统计的点数（<= window，早期还没填满）
    uint64_t seen = 0;     ///< 累计观察数
    uint64_t dropped = 0;  ///< 已挤出窗口的点数
    uint64_t min_ns = 0;
    uint64_t p50_ns = 0;
    uint64_t p90_ns = 0;
    uint64_t p99_ns = 0;
    uint64_t p999_ns = 0;
    uint64_t max_ns = 0;
    uint64_t mean_ns = 0;
    double window_s = 0.0;  ///< 窗口覆盖时长（按 --interval 估算，仅供参考）
};

HistoryReport Summarize(const SampleRing& ring, size_t window, uint64_t interval_ms) {
    HistoryReport report;
    report.enabled = ring.capacity() > 0;
    report.capacity = ring.capacity();
    report.window = window == 0 ? ring.capacity() : window;
    if (report.window > ring.capacity()) {
        report.window = ring.capacity();  // --window 比容量大：以容量为准
    }
    report.samples = ring.size() < report.window ? ring.size() : report.window;
    report.seen = ring.seen();
    report.dropped = ring.dropped();
    report.window_s =
        static_cast<double>(report.window) * static_cast<double>(interval_ms) / 1000.0;
    const std::vector<uint64_t> sorted = ring.RecentSorted(report.window);
    if (sorted.empty()) {
        return report;  // 空历史：分位字段全是 0，但 samples=0，渲染时写 null / n/a
    }
    report.min_ns = sorted.front();
    report.max_ns = sorted.back();
    report.p50_ns = QuantilePermille(sorted, 500);
    report.p90_ns = QuantilePermille(sorted, 900);
    report.p99_ns = QuantilePermille(sorted, 990);
    report.p999_ns = QuantilePermille(sorted, 999);
    // 均值只作参考（口径是分位）。用 double 累加：超大输入不会把 uint64 撑爆。
    double sum = 0.0;
    for (uint64_t value : sorted) {
        sum += static_cast<double>(value);
    }
    report.mean_ns = static_cast<uint64_t>(sum / static_cast<double>(sorted.size()));
    return report;
}

/// 这一拍的时间类观测。迟到与扫描耗时是瞬时值，history 是由历次迟到累出来的。
struct TickTiming {
    uint64_t latency_ns = 0;  ///< 计划时刻 → 本拍数据读完（唤醒迟到 + 扫描）
    uint64_t scan_ns = 0;     ///< 本拍真正读注册表/段头的耗时
    HistoryReport history;
};

/// 窗口覆盖时长的简写：600 点 @ 1 s → "10 min"（就是分位行括号里那个）。
std::string WindowSpanLabel(size_t window, uint64_t interval_ms) {
    const double seconds = static_cast<double>(window) * static_cast<double>(interval_ms) / 1000.0;
    if (seconds >= 90.0) {
        return Str("%.0f min", seconds / 60.0);
    }
    if (seconds >= 1.0) {
        return Str("%.1f s", seconds);
    }
    return Str("%.0f ms", seconds * 1000.0);
}

/// 文本模式的分位行。普通模式跟在表格后面，--watch 每拍打一行——两种模式共用
/// 这一行，所以格式（和脚本的 grep 口径）只有一个。
std::string PercentileLine(const HistoryReport& history, uint64_t interval_ms) {
    const std::string span = WindowSpanLabel(history.enabled ? history.window : 0, interval_ms);
    if (!history.enabled) {
        return Str("p99 (%s): n/a（--history 0，未保留历史）", span.c_str());
    }
    if (history.samples == 0) {
        return Str("p99 (%s): n/a（还没有采样点）", span.c_str());
    }
    return Str("p50 %s   p90 %s   p99 (%s): %s   p999 %s   max %s   n=%zu/%zu",
               FormatNs(history.p50_ns).c_str(), FormatNs(history.p90_ns).c_str(), span.c_str(),
               FormatNs(history.p99_ns).c_str(), FormatNs(history.p999_ns).c_str(),
               FormatNs(history.max_ns).c_str(), history.samples, history.window);
}

/// 表格后面的历史块（普通文本模式）。
void RenderHistory(std::string* out, const HistoryReport& history, uint64_t interval_ms) {
    if (!history.enabled) {
        return;
    }
    std::string dropped_text;
    if (history.dropped > 0) {
        dropped_text = Str("，已挤出 %llu 点", static_cast<unsigned long long>(history.dropped));
    }
    *out +=
        Str("\n  迟到分位（窗口 %s = 最近 %zu 点，容量 %zu，累计 %llu 点%s）：\n",
            WindowSpanLabel(history.window, interval_ms).c_str(), history.samples, history.capacity,
            static_cast<unsigned long long>(history.seen), dropped_text.c_str());
    *out += "    " + PercentileLine(history, interval_ms) + "\n";
    *out += "    口径: 每拍 = 计划时刻 → 本拍读完（唤醒迟到 + 扫描）；nearest-rank，不插值\n";
}

/// --watch：每拍一行（文本模式）。带时间戳，方便和别的日志对齐。
std::string WatchLine(const HistoryReport& history, uint64_t interval_ms) {
    return LocalStamp() + "  " + PercentileLine(history, interval_ms);
}

/// JSON 里的 history 对象。--history 0 时写 null：脚本要能区分"没有历史"和
/// "历史里是 0"，后者会伪装成"p99 = 0 ns"。
void WriteHistoryJson(JsonWriter* writer, const HistoryReport& history) {
    writer->Key("history");
    if (!history.enabled) {
        writer->Null();
        return;
    }
    const bool have = history.samples > 0;
    writer->BeginObject();
    writer->Key("unit");
    writer->String("ns");
    writer->Key("capacity");
    writer->U64(history.capacity);
    writer->Key("window");
    writer->U64(history.window);
    writer->Key("samples");
    writer->U64(history.samples);
    writer->Key("seen");
    writer->U64(history.seen);
    writer->Key("dropped");
    writer->U64(history.dropped);
    writer->Key("window_s");
    writer->Double(history.window_s);
    // 空历史写 null，不是 0：0 是一个合法观测值（0 ns 也可能发生），
    // 用 0 冒充"没有数据"会让脚本把"还没开始"读成"完美"。
    writer->Key("min");
    writer->OptionalU64(have, history.min_ns);
    writer->Key("p50");
    writer->OptionalU64(have, history.p50_ns);
    writer->Key("p90");
    writer->OptionalU64(have, history.p90_ns);
    writer->Key("p99");
    writer->OptionalU64(have, history.p99_ns);
    writer->Key("p999");
    writer->OptionalU64(have, history.p999_ns);
    writer->Key("max");
    writer->OptionalU64(have, history.max_ns);
    writer->Key("mean");
    writer->OptionalU64(have, history.mean_ns);
    writer->EndObject();
}

struct ChannelSample {
    keel::disc::ChannelInfo info;
    uint64_t heartbeat_age_ns = 0;
    bool alive = false;
    RingView ring;
    keel::disc::VerifyStatus verify = keel::disc::VerifyStatus::kNoSegment;
};

struct SampleData {
    bool registry_present = false;
    bool registry_valid = false;
    size_t capacity = 0;
    std::vector<ChannelSample> channels;
    // 过滤前的真值。--channel/--pid 只影响"显示哪些"，不影响"注册表里有多少"：
    // 监控脚本要能同时看到"这一屏给了几条"和"注册表一共几条"。
    size_t total = 0;
    size_t total_alive = 0;
    size_t hidden = 0;
};

SampleData TakeSample(uint64_t silence_ms) {
    SampleData sample;
    if (!RegistrySegmentExists()) {
        return sample;
    }
    sample.registry_present = true;
    std::unique_ptr<keel::disc::Registry> registry =
        keel::disc::Registry::OpenOrCreate(kRegistryName);
    if (!registry) {
        return sample;
    }
    sample.registry_valid = registry->valid();
    if (!sample.registry_valid) {
        return sample;
    }
    sample.capacity = registry->capacity();

    const uint64_t now = keel::disc::NowNs();
    const uint64_t silence_ns = MsToNsSaturated(silence_ms);
    for (const keel::disc::ChannelInfo& info : registry->List()) {
        ChannelSample entry;
        entry.heartbeat_age_ns =
            info.heartbeat_ns != 0 && now > info.heartbeat_ns ? now - info.heartbeat_ns : 0;
        entry.alive = info.heartbeat_ns != 0 && entry.heartbeat_age_ns <= silence_ns;
        entry.ring = InspectRing(info.name, info.segment_bytes);
        entry.verify = keel::disc::Verify(info).status;
        entry.info = info;
        sample.channels.push_back(std::move(entry));
    }
    std::sort(sample.channels.begin(), sample.channels.end(),
              [](const ChannelSample& a, const ChannelSample& b) {
                  if (a.info.publisher_pid != b.info.publisher_pid) {
                      return a.info.publisher_pid < b.info.publisher_pid;
                  }
                  return a.info.name < b.info.name;
              });
    sample.total = sample.channels.size();
    for (const ChannelSample& entry : sample.channels) {
        if (entry.alive) {
            ++sample.total_alive;
        }
    }
    return sample;
}

/// 采样内容的"指纹"：只包含会变的业务字段，**不含心跳年龄**（那是时间的函数，
/// 带上它就永远在变，等于每拍都刷屏）。
std::string SampleDigest(const SampleData& sample) {
    std::string digest;
    digest.reserve(sample.channels.size() * 96);
    digest += sample.registry_present ? "R" : "-";
    digest += Str("%zu|", sample.capacity);
    for (const ChannelSample& entry : sample.channels) {
        digest += Str("%s,%llu,%d,%llu,%llu,%llu,%zu,%d,%d,%llu;", entry.info.name.c_str(),
                      static_cast<unsigned long long>(entry.info.publisher_pid),
                      entry.alive ? 1 : 0, static_cast<unsigned long long>(entry.ring.latest_seq),
                      static_cast<unsigned long long>(entry.ring.torn),
                      static_cast<unsigned long long>(entry.ring.evicted),
                      entry.ring.attached_known ? entry.ring.attached_readers : size_t{0},
                      entry.ring.valid ? 1 : 0, static_cast<int>(entry.verify),
                      static_cast<unsigned long long>(entry.ring.slot_size));
    }
    return digest;
}

std::string LayoutText(const ChannelSample& entry) {
    if (!entry.ring.valid) {
        return entry.ring.mapped ? "段头无效" : "无段";
    }
    // FormatBytes 已经带单位（"320 B" / "2.0 KiB"），这里不能再补一个 "B"——
    // 否则槽位 320 B 会打印成 "320 BB×8/2r/latest"。
    return Str("%s×%zu/%zur/%s", FormatBytes(entry.ring.slot_size).c_str(), entry.ring.slot_count,
               entry.ring.max_readers, entry.info.delivery == 1 ? "queue" : "latest");
}

// ---- --channel 的 glob
//
// 只支持 * 与 ?（不引 fnmatch：它的 []/转义在不同 locale 下行为不一致，
// 而运维只需要"按前缀/后缀筛通道"这一件事）。

bool GlobMatch(const char* pattern, const char* text) {
    const char* star = nullptr;
    const char* resume = nullptr;
    while (*text != '\0') {
        if (*pattern == *text || *pattern == '?') {
            ++pattern;
            ++text;
        } else if (*pattern == '*') {
            star = pattern;
            ++pattern;
            resume = text;
        } else if (star != nullptr) {
            pattern = star + 1;
            text = ++resume;
        } else {
            return false;
        }
    }
    while (*pattern == '*') {
        ++pattern;
    }
    return *pattern == '\0';
}

bool GlobMatch(const std::string& pattern, const std::string& text) {
    return GlobMatch(pattern.c_str(), text.c_str());
}

/// --sort 的可选字段。改字段名要同步改 tools/keel_cli.md：这是脚本契约。
enum class TopSortKey { kPid, kName, kSeq, kHeartbeat, kTorn, kEvicted, kReaders, kSize };

const char* TopSortKeyName(TopSortKey key) {
    switch (key) {
        case TopSortKey::kPid:
            return "pid";
        case TopSortKey::kName:
            return "name";
        case TopSortKey::kSeq:
            return "seq";
        case TopSortKey::kHeartbeat:
            return "hb";
        case TopSortKey::kTorn:
            return "torn";
        case TopSortKey::kEvicted:
            return "evicted";
        case TopSortKey::kReaders:
            return "readers";
        case TopSortKey::kSize:
            return "size";
    }
    return "pid";
}

/// `--sort <field>`，字段前加 `-` 表示降序（`--sort -seq` = 序号从大到小）。
bool ParseTopSort(const std::string& text, TopSortKey* key, bool* descending) {
    std::string field = text;
    *descending = false;
    if (!field.empty() && field[0] == '-') {
        *descending = true;
        field = field.substr(1);
    }
    if (field == "pid") {
        *key = TopSortKey::kPid;
    } else if (field == "name") {
        *key = TopSortKey::kName;
    } else if (field == "seq") {
        *key = TopSortKey::kSeq;
    } else if (field == "hb" || field == "heartbeat") {
        *key = TopSortKey::kHeartbeat;
    } else if (field == "torn") {
        *key = TopSortKey::kTorn;
    } else if (field == "evicted") {
        *key = TopSortKey::kEvicted;
    } else if (field == "readers") {
        *key = TopSortKey::kReaders;
    } else if (field == "size") {
        *key = TopSortKey::kSize;
    } else {
        return false;
    }
    return true;
}

struct TopFilter {
    std::vector<std::string> channel_globs;
    bool have_pid = false;
    uint64_t pid = 0;
    bool explicit_sort = false;
    TopSortKey sort = TopSortKey::kPid;
    bool descending = false;

    bool active() const { return !channel_globs.empty() || have_pid || explicit_sort; }
};

uint64_t SortValue(const ChannelSample& entry, TopSortKey key) {
    switch (key) {
        case TopSortKey::kPid:
            return entry.info.publisher_pid;
        case TopSortKey::kSeq:
            return entry.ring.latest_seq;
        case TopSortKey::kHeartbeat:
            return entry.heartbeat_age_ns;  // 越小越新
        case TopSortKey::kTorn:
            return entry.ring.torn;
        case TopSortKey::kEvicted:
            return entry.ring.evicted;
        case TopSortKey::kReaders:
            // 不知道读者数时排在最后（而不是当成 0，那会伪装成"没人在读"）。
            return entry.ring.attached_known ? entry.ring.attached_readers : UINT64_MAX;
        case TopSortKey::kSize:
            return entry.info.segment_bytes;
        case TopSortKey::kName:
            return 0;
    }
    return 0;
}

/// 过滤 + 排序。total/total_alive 保持注册表真值，hidden 记录被筛掉多少条。
SampleData ApplyTopFilter(const SampleData& sample, const TopFilter& filter) {
    SampleData view = sample;
    view.channels.clear();
    view.channels.reserve(sample.channels.size());
    for (const ChannelSample& entry : sample.channels) {
        if (!filter.channel_globs.empty()) {
            bool matched = false;
            for (const std::string& glob : filter.channel_globs) {
                if (GlobMatch(glob, entry.info.name)) {
                    matched = true;
                    break;
                }
            }
            if (!matched) {
                continue;
            }
        }
        if (filter.have_pid && entry.info.publisher_pid != filter.pid) {
            continue;
        }
        view.channels.push_back(entry);
    }
    view.hidden = sample.total - view.channels.size();
    if (filter.explicit_sort) {
        const TopSortKey key = filter.sort;
        const bool descending = filter.descending;
        std::sort(view.channels.begin(), view.channels.end(),
                  [key, descending](const ChannelSample& a, const ChannelSample& b) {
                      if (key == TopSortKey::kName) {
                          if (a.info.name != b.info.name) {
                              return descending ? a.info.name > b.info.name
                                                : a.info.name < b.info.name;
                          }
                      } else {
                          const uint64_t left = SortValue(a, key);
                          const uint64_t right = SortValue(b, key);
                          if (left != right) {
                              return descending ? left > right : left < right;
                          }
                      }
                      // 同值时用名字+pid 定序：排序结果必须是确定的，
                      // 否则"同一屏两次采样顺序不同"会被监控当成抖动。
                      if (a.info.name != b.info.name) {
                          return a.info.name < b.info.name;
                      }
                      return a.info.publisher_pid < b.info.publisher_pid;
                  });
    }
    return view;
}

/// 文本模式的一行过滤说明。没有过滤/排序时返回空串。
std::string DescribeTopFilter(const TopFilter& filter, const SampleData& sample) {
    std::string text;
    if (!filter.channel_globs.empty()) {
        text += "--channel";
        for (const std::string& glob : filter.channel_globs) {
            text += " \"" + glob + "\"";
        }
        text += Str("（匹配 %zu/%zu 条）", sample.channels.size(), sample.total);
    }
    if (filter.have_pid) {
        if (!text.empty()) {
            text += "；";
        }
        text += Str("--pid %llu", static_cast<unsigned long long>(filter.pid));
    }
    if (filter.explicit_sort) {
        if (!text.empty()) {
            text += "；";
        }
        text += Str("排序 %s%s", TopSortKeyName(filter.sort),
                    filter.descending ? "（降序）" : "（升序）");
    }
    if (text.empty()) {
        return text;
    }
    return "过滤/排序: " + text;
}

/// 文本模式的一拍。写进 *out 而不是直接打 stdout：这一拍要跟着历史分位块一起
/// 输出，而分位块在**所有**分支上都得有（注册表不存在时迟到照样发生过）。
void RenderSample(std::string* out, const SampleData& sample, uint64_t sample_no,
                  uint64_t interval_ms, uint64_t unchanged, uint64_t silence_ms,
                  const TopFilter& filter, const TickTiming& timing) {
    *out +=
        Str("\n%s  采样 #%llu  间隔 %llums  沉默窗口 %llums  pid=%ld（只读）\n",
            Paint(Tone::kAccent, LocalStamp()).c_str(), static_cast<unsigned long long>(sample_no),
            static_cast<unsigned long long>(interval_ms),
            static_cast<unsigned long long>(silence_ms), static_cast<long>(::getpid()));
    if (unchanged > 0) {
        *out += Str("（上次刷新后 %llu 次采样没有变化，已跳过）\n",
                    static_cast<unsigned long long>(unchanged));
    }

    if (!sample.registry_present) {
        *out += "注册表 keel.disc 不存在：当前没有任何 keel 进程（等待中，Ctrl-C 退出）\n";
        RenderHistory(out, timing.history, interval_ms);
        return;
    }
    if (!sample.registry_valid) {
        *out += "注册表 keel.disc 存在但无法读取（打不开或段头无效）：无法列出通道\n";
        RenderHistory(out, timing.history, interval_ms);
        return;
    }

    *out += Str("注册表 keel.disc: 在用 %zu/%zu 槽，在线 %zu 条，心跳超时 %zu 条\n", sample.total,
                sample.capacity, sample.total_alive, sample.total - sample.total_alive);
    const std::string filter_text = DescribeTopFilter(filter, sample);
    if (!filter_text.empty()) {
        *out += filter_text + "\n";
    }

    if (sample.channels.empty()) {
        if (sample.total > 0) {
            *out += Str("  过滤后没有匹配的通道（注册表里共 %zu 条）\n", sample.total).c_str();
        } else {
            *out += "  注册表是空的：有进程打开了注册表，但还没有登记任何通道\n";
        }
        RenderHistory(out, timing.history, interval_ms);
        return;
    }

    // 列宽随内容伸缩（默认 19，上限 40）：写死 19 列时，长通道名会把后面每一列都
    // 推歪——表格错位等于表格失效。
    size_t name_width = 19;
    for (const ChannelSample& entry : sample.channels) {
        name_width = std::max(name_width, DisplayWidth(entry.info.name));
    }
    name_width = std::min<size_t>(name_width, 40);

    // 表头前面要留出"状态徽标 + 空格"那么宽的 gutter，否则表头与数据行错开两列。
    // 最后一列把"撕裂/驱逐"和"校验"拼成一个字符串：PadLeft 返回临时
    // std::string，它的 c_str() 不能参与指针加法（对临时取指针再加偏移是悬垂的），
    // 必须在同一个完整表达式里拼好再取 c_str()。
    const std::string header_tail = PadLeft("撕裂/驱逐", 10) + "  校验";
    *out +=
        Str("\n  %s %s %s %s %s %s %s %s %s\n", PadRight("通道", name_width).c_str(),
            PadLeft("pid", 7).c_str(), PadRight("进程", 12).c_str(), PadRight("心跳", 9).c_str(),
            PadRight("布局", 26).c_str(), PadRight("段", 10).c_str(), PadLeft("序号", 10).c_str(),
            PadLeft("读者", 5).c_str(), header_tail.c_str());
    for (const ChannelSample& entry : sample.channels) {
        const std::string state = entry.alive ? GradeBadge(Grade::kOk) : GradeBadge(Grade::kWarn);
        std::string verify_text = keel::disc::VerifyStatusName(entry.verify);
        if (entry.verify != keel::disc::VerifyStatus::kOk) {
            verify_text = Paint(GradeTone(Grade::kWarn), verify_text);
        }
        const std::string readers =
            entry.ring.attached_known ? Str("%zu", entry.ring.attached_readers) : std::string("?");
        // 与表头同样的列数：状态/通道/pid/进程/心跳/布局/段/序号/读者/撕裂·驱逐/校验。
        // 之前这里少了一个 %s，第 11 个参数（verify_text）会被 printf 忽略。
        *out +=
            Str("%s %s %s %s %s %s %s %s %s %s  %s\n", state.c_str(),
                PadRight(entry.info.name, name_width).c_str(),
                PadLeft(Str("%llu", static_cast<unsigned long long>(entry.info.publisher_pid)), 7)
                    .c_str(),
                PadRight(ProcessName(static_cast<long>(entry.info.publisher_pid)), 12).c_str(),
                PadRight(entry.alive ? "在线" : FormatAge(entry.heartbeat_age_ns), 9).c_str(),
                PadRight(LayoutText(entry), 26).c_str(),
                PadRight(FormatBytes(entry.info.segment_bytes), 10).c_str(),
                PadLeft(Str("%llu", static_cast<unsigned long long>(entry.ring.latest_seq)), 10)
                    .c_str(),
                PadLeft(readers, 5).c_str(),
                PadLeft(Str("%llu/%llu", static_cast<unsigned long long>(entry.ring.torn),
                            static_cast<unsigned long long>(entry.ring.evicted)),
                        10)
                    .c_str(),
                verify_text.c_str());
    }
    RenderHistory(out, timing.history, interval_ms);
}

/// --json 模式：每行一个完整 JSON 对象（NDJSON）。监控端可以逐行 json.loads，
/// 不需要等进程退出；`--count 1` 时整个输出就是一个合法 JSON 文档。
///
/// 与文本模式的差别：**不跳过"没有变化"的采样**。文本模式跳过是为了不刷屏，
/// 而监控要的是"每拍都有心跳"，跳过反而会让上游误判进程卡住。
void RenderSampleJson(const SampleData& sample, uint64_t sample_no, uint64_t interval_ms,
                      uint64_t silence_ms, const TopFilter& filter, const TickTiming& timing) {
    JsonWriter writer;
    writer.BeginObject();
    writer.Key("schema");
    writer.U64(kJsonSchema);
    writer.Key("version");
    writer.String(kVersion);
    writer.Key("command");
    writer.String("top");
    writer.Key("mode");
    writer.String("sample");
    writer.Key("sample");
    writer.U64(sample_no);
    writer.Key("interval_ms");
    writer.U64(interval_ms);
    writer.Key("silence_ms");
    writer.U64(silence_ms);
    // 本拍的迟到与扫描耗时：瞬时值，监控可以直接画点；history 是它们的分布。
    writer.Key("latency_ns");
    writer.U64(timing.latency_ns);
    writer.Key("scan_ns");
    writer.U64(timing.scan_ns);
    writer.Key("registry");
    writer.BeginObject();
    writer.Key("present");
    writer.Bool(sample.registry_present);
    writer.Key("valid");
    writer.Bool(sample.registry_valid);
    writer.Key("capacity");
    writer.U64(sample.capacity);
    writer.Key("used");
    writer.U64(sample.total);
    writer.Key("alive");
    writer.U64(sample.total_alive);
    writer.Key("stale");
    writer.U64(sample.total - sample.total_alive);
    writer.EndObject();
    writer.Key("filter");
    writer.BeginObject();
    writer.Key("channel");
    writer.BeginArray();
    for (const std::string& glob : filter.channel_globs) {
        writer.String(glob);
    }
    writer.EndArray();
    writer.Key("pid");
    writer.OptionalU64(filter.have_pid, filter.pid);
    writer.Key("matched");
    writer.U64(sample.channels.size());
    writer.Key("hidden");
    writer.U64(sample.hidden);
    writer.EndObject();
    writer.Key("sort");
    writer.BeginObject();
    writer.Key("field");
    writer.String(TopSortKeyName(filter.sort));
    writer.Key("descending");
    writer.Bool(filter.descending);
    writer.Key("explicit");
    writer.Bool(filter.explicit_sort);
    writer.EndObject();
    WriteHistoryJson(&writer, timing.history);
    writer.Key("channels");
    writer.BeginArray();
    for (const ChannelSample& entry : sample.channels) {
        writer.BeginObject();
        writer.Key("name");
        writer.String(entry.info.name);
        writer.Key("publisher_pid");
        writer.U64(entry.info.publisher_pid);
        writer.Key("process");
        writer.String(ProcessName(static_cast<long>(entry.info.publisher_pid)));
        writer.Key("alive");
        writer.Bool(entry.alive);
        writer.Key("heartbeat_age_ns");
        writer.U64(entry.heartbeat_age_ns);
        writer.Key("delivery");
        writer.String(entry.info.delivery == 1 ? "queue" : "latest");
        writer.Key("segment_bytes");
        writer.U64(entry.info.segment_bytes);
        writer.Key("verify");
        writer.String(keel::disc::VerifyStatusName(entry.verify));
        writer.Key("ring");
        writer.BeginObject();
        writer.Key("mapped");
        writer.Bool(entry.ring.mapped);
        writer.Key("valid");
        writer.Bool(entry.ring.valid);
        writer.Key("slot_count");
        writer.U64(entry.ring.slot_count);
        writer.Key("slot_size");
        writer.U64(entry.ring.slot_size);
        writer.Key("max_readers");
        writer.U64(entry.ring.max_readers);
        writer.Key("latest_seq");
        writer.U64(entry.ring.latest_seq);
        writer.Key("torn");
        writer.U64(entry.ring.torn);
        writer.Key("evicted");
        writer.U64(entry.ring.evicted);
        writer.Key("attached_readers");
        writer.OptionalU64(entry.ring.attached_known, entry.ring.attached_readers);
        writer.EndObject();
        writer.EndObject();
    }
    writer.EndArray();
    writer.EndObject();
    WriteStdout(writer.str() + "\n");
    (void)std::fflush(stdout);
}

void TopUsage() {
    WriteStdout(
        "用法: keel-cli top [--interval <ms>] [--count <n>] [--silence <ms>]\n"
        "                   [--history <n>] [--window <n>] [--watch]\n"
        "                   [--history-input <file>]\n"
        "                   [--sort <field>] [--channel <glob>] [--pid <n>]\n"
        "                   [--json] [--no-color]\n"
        "\n"
        "实时看跨进程注册表里的进程/通道与数据面指标（类似 top，Ctrl-C 退出）。\n"
        "\n"
        "  --interval <ms>   采样周期，默认 1000\n"
        "  --count <n>       采 n 次后退出；默认 0 = 一直跑（Ctrl-C 停）\n"
        "  --silence <ms>    多久没心跳算\"离线\"，默认 5000\n"
        "  --history <n>     保留最近 n 个采样点的迟到，默认 600（10 分钟 @1 Hz）；\n"
        "                    0 = 不保留历史。分位是精确排序分位（nearest-rank），\n"
        "                    不是平均值冒充\n"
        "  --window <n>      分位只统计最近 n 个点（滑动窗口），默认 = --history\n"
        "  --watch           每拍输出一行分位（文本模式，即使这一拍没有变化）；\n"
        "                    --json 时本来就是每拍一行\n"
        "  --history-input <file>\n"
        "                    离线校验：文件里每行一个纳秒值，灌进历史环后直接输出\n"
        "                    分位报告（不读注册表、不采样）。用来核对分位口径\n"
        "  --sort <field>    按字段排序：pid（默认）/ name / seq / hb / torn / evicted /\n"
        "                    readers / size；字段前加 - 表示降序（如 --sort -seq）\n"
        "  --channel <glob>  只显示通道名匹配 glob 的条目（* 与 ?，可重复给多个）\n"
        "  --pid <n>         只显示发布者 pid 为 n 的条目\n"
        "  --json            每行一个 JSON 对象（NDJSON）；每拍都输出，不跳过无变化\n"
        "  --no-color        禁用 ANSI 颜色\n"
        "  -h, --help        显示本帮助\n"
        "\n"
        "只读：只 mmap 段头并读几个原子量，不 AttachReader、不 Reap、不创建段，\n"
        "因此不会挤掉真实的订阅者，也不会干扰被观测进程。\n"
        "没有新数据（序号/读者数/通道集合都没变）时不刷新，避免刷屏；要每拍都有\n"
        "分位输出就用 --watch。\n"
        "过滤只影响\"显示哪些\"：registry.used/alive 仍是注册表真值，\n"
        "JSON 的 filter.matched/hidden 给出这一屏筛掉了多少条。\n"
        "\n"
        "每拍的\"迟到\" = 计划采样时刻 → 本拍数据读完（唤醒迟到 + 扫描耗时）。\n"
        "分位口径: nearest-rank（第 ceil(p*n) 个，1-based），不插值。\n");
}

/// 等到一个单调时钟时刻。分片睡眠：Ctrl-C 最多等 50 ms 就能退出。
void WaitUntil(uint64_t deadline_ns) {
    while (!g_interrupted) {
        const uint64_t now = keel::pal::MonotonicNs();
        if (now >= deadline_ns) {
            return;
        }
        const uint64_t remaining_ns = deadline_ns - now;
        const uint64_t slice_ns = std::min<uint64_t>(remaining_ns, 50ull * 1000000ull);
        struct timespec request{};
        request.tv_sec = static_cast<time_t>(slice_ns / 1000000000ull);
        request.tv_nsec = static_cast<long>(slice_ns % 1000000000ull);
        (void)::nanosleep(&request, nullptr);
    }
}

/// --history-input 的离线模式：把一份"空白分隔的纳秒值"文件灌进历史环，直接
/// 输出分位报告。
///
/// 为什么需要它：分位数对不对，只能用**已知分布**验证——1..1000 各一次时 p50
/// 必须是 500、p99 必须是 990；真实采样的迟到每次都不一样，测不出算法错。
/// 顺带它还让运维能把别处采到的延迟序列（另一台机器、一份录制、jq 出来的一列
/// 数）用同一套口径算分位。它不读注册表、不采样、不睡觉。
int RunHistoryReplay(const std::string& path, size_t capacity, size_t window, uint64_t interval_ms,
                     uint64_t silence_ms, bool json) {
    std::string text;
    if (!ReadTextFile(path, &text)) {
        WriteStderr("keel-cli top: --history-input 读不了 \"" + path +
                    "\"（不存在、权限不足或是目录）\n");
        return kExitIo;
    }

    SampleRing ring;
    ring.SetCapacity(capacity);
    size_t line = 1;
    size_t points = 0;
    size_t index = 0;
    while (index < text.size()) {
        const char ch = text[index];
        if (ch == '\n') {
            ++line;
            ++index;
            continue;
        }
        if (ch == ' ' || ch == '\t' || ch == '\r') {
            ++index;
            continue;
        }
        const size_t begin = index;
        while (index < text.size() && text[index] != ' ' && text[index] != '\t' &&
               text[index] != '\n' && text[index] != '\r') {
            ++index;
        }
        const std::string token = text.substr(begin, index - begin);
        uint64_t value = 0;
        if (!ParseU64(token, &value)) {
            // 输入不合法是数据问题(4)，不是用法问题(2)：参数本身是对的。
            WriteStderr(
                Str("keel-cli top: --history-input 第 %zu 行的 \"%s\" 不是非负整数（纳秒）\n", line,
                    token.c_str())
                    .c_str());
            return kExitData;
        }
        ring.Add(value);
        ++points;
    }

    const HistoryReport history = Summarize(ring, window, interval_ms);

    if (json) {
        JsonWriter writer;
        writer.BeginObject();
        writer.Key("schema");
        writer.U64(kJsonSchema);
        writer.Key("version");
        writer.String(kVersion);
        writer.Key("command");
        writer.String("top");
        writer.Key("mode");
        writer.String("replay");
        writer.Key("sample");
        writer.U64(0);
        writer.Key("interval_ms");
        writer.U64(interval_ms);
        writer.Key("silence_ms");
        writer.U64(silence_ms);
        writer.Key("input");
        writer.BeginObject();
        writer.Key("path");
        writer.String(path);
        writer.Key("points");
        writer.U64(points);
        writer.EndObject();
        WriteHistoryJson(&writer, history);
        writer.EndObject();
        WriteStdout(writer.str() + "\n");
        return kExitOk;
    }

    std::string out = Paint(Tone::kAccent, kVersion) + " — 历史分位（离线校验，不采样）\n\n";
    out += Str("输入: %s（%llu 个点，容量 %zu）\n", path.c_str(),
               static_cast<unsigned long long>(points), capacity);
    RenderHistory(&out, history, interval_ms);
    WriteStdout(out);
    return kExitOk;
}

int RunTop(const std::vector<std::string>& args) {
    uint64_t interval_ms = 1000;
    uint64_t count = 0;
    uint64_t silence_ms = kDefaultSilenceMs;
    size_t history_capacity = kDefaultHistoryPoints;
    size_t history_window = 0;  // 0 = 用 history_capacity
    std::string history_input;
    bool watch = false;
    TopFilter filter;
    bool json = false;
    bool help = false;

    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        std::string value;
        std::string error;
        if (arg == "-h" || arg == "--help") {
            help = true;
            continue;
        }
        if (arg == "--json") {
            json = true;
            continue;
        }
        if (arg == "--no-color") {
            (void)::setenv("KEEL_CLI_NO_COLOR", "1", 1);
            continue;
        }
        if (ArgMatches(arg, "--interval")) {
            if (!TakeValue(args, &index, arg, "--interval", &value, &error) ||
                !ParseU64(value, &interval_ms) || interval_ms < 10 || interval_ms > 3600000) {
                return UsageError("top", "--interval 需要 10..3600000 的整数（毫秒）", TopUsage);
            }
            continue;
        }
        if (ArgMatches(arg, "--count")) {
            if (!TakeValue(args, &index, arg, "--count", &value, &error) ||
                !ParseU64(value, &count)) {
                return UsageError("top", "--count 需要非负整数", TopUsage);
            }
            continue;
        }
        if (ArgMatches(arg, "--silence")) {
            if (!TakeValue(args, &index, arg, "--silence", &value, &error) ||
                !ParseU64(value, &silence_ms)) {
                return UsageError("top", "--silence 需要非负整数（毫秒）", TopUsage);
            }
            continue;
        }
        if (ArgMatches(arg, "--history")) {
            uint64_t points = 0;
            if (!TakeValue(args, &index, arg, "--history", &value, &error) ||
                !ParseU64(value, &points) || points > kMaxHistoryPoints) {
                return UsageError("top",
                                  "--history 需要 0..86400 的整数（保留的采样点数；0 = 不保留）",
                                  TopUsage);
            }
            history_capacity = static_cast<size_t>(points);
            continue;
        }
        if (ArgMatches(arg, "--window")) {
            uint64_t points = 0;
            if (!TakeValue(args, &index, arg, "--window", &value, &error) ||
                !ParseU64(value, &points) || points == 0 || points > kMaxHistoryPoints) {
                return UsageError("top", "--window 需要 1..86400 的整数（参与分位的点数）",
                                  TopUsage);
            }
            history_window = static_cast<size_t>(points);
            continue;
        }
        if (arg == "--watch") {
            watch = true;
            continue;
        }
        if (ArgMatches(arg, "--history-input")) {
            if (!TakeValue(args, &index, arg, "--history-input", &value, &error)) {
                return UsageError("top", error, TopUsage);
            }
            history_input = value;
            continue;
        }
        if (ArgMatches(arg, "--sort")) {
            if (!TakeValue(args, &index, arg, "--sort", &value, &error)) {
                return UsageError("top", error, TopUsage);
            }
            TopSortKey key = TopSortKey::kPid;
            bool descending = false;
            if (!ParseTopSort(value, &key, &descending)) {
                return UsageError("top",
                                  "--sort 只接受 pid/name/seq/hb/torn/evicted/readers/size"
                                  "（字段前加 - 表示降序），实际是 \"" +
                                      value + "\"",
                                  TopUsage);
            }
            filter.sort = key;
            filter.descending = descending;
            filter.explicit_sort = true;
            continue;
        }
        if (ArgMatches(arg, "--channel")) {
            if (!TakeValue(args, &index, arg, "--channel", &value, &error)) {
                return UsageError("top", error, TopUsage);
            }
            filter.channel_globs.push_back(value);
            continue;
        }
        if (ArgMatches(arg, "--pid")) {
            if (!TakeValue(args, &index, arg, "--pid", &value, &error) ||
                !ParseU64(value, &filter.pid)) {
                return UsageError("top", "--pid 需要非负整数", TopUsage);
            }
            filter.have_pid = true;
            continue;
        }
        return UsageError("top", "未知参数 \"" + arg + "\"", TopUsage);
    }
    if (help) {
        TopUsage();
        return kExitOk;
    }

    if (!history_input.empty()) {
        return RunHistoryReplay(history_input, history_capacity, history_window, interval_ms,
                                silence_ms, json);
    }

    InstallInterruptHandlers();

    uint64_t sample_no = 0;
    uint64_t unchanged = 0;
    std::string last_digest;
    bool first = true;

    SampleRing ring;
    ring.SetCapacity(history_capacity);
    const uint64_t interval_ns = MsToNsSaturated(interval_ms);
    // 首拍立刻采，之后都按"起始时刻 + k*interval"的计划时刻走：这样采样周期
    // 不会因为这一拍慢了而漂移，迟到才有可比性。
    uint64_t deadline_ns = keel::pal::MonotonicNs();

    while (!g_interrupted) {
        WaitUntil(deadline_ns);
        if (g_interrupted) {
            break;
        }
        const uint64_t scan_start_ns = keel::pal::MonotonicNs();
        ++sample_no;
        SampleData sample = TakeSample(silence_ms);
        if (filter.active()) {
            sample = ApplyTopFilter(sample, filter);
        }
        const uint64_t scan_end_ns = keel::pal::MonotonicNs();

        TickTiming timing;
        timing.scan_ns = scan_end_ns - scan_start_ns;
        timing.latency_ns = scan_end_ns > deadline_ns ? scan_end_ns - deadline_ns : 0;
        ring.Add(timing.latency_ns);
        timing.history = Summarize(ring, history_window, interval_ms);

        if (json) {
            // 监控要"每拍都有心跳"：JSON 模式不跳过无变化的采样。
            RenderSampleJson(sample, sample_no, interval_ms, silence_ms, filter, timing);
        } else if (watch) {
            // --watch：每拍一行，即使这一拍和上一拍完全一样。分位行本来就每拍都在
            // 变，所以这里不需要再判断"有没有变化"。
            WriteStdout(WatchLine(timing.history, interval_ms) + "\n");
            (void)std::fflush(stdout);
        } else {
            const std::string digest = SampleDigest(sample);
            if (first || digest != last_digest) {
                std::string out;
                RenderSample(&out, sample, sample_no, interval_ms, unchanged, silence_ms, filter,
                             timing);
                WriteStdout(out);
                (void)std::fflush(stdout);
                last_digest = digest;
                unchanged = 0;
                first = false;
            } else {
                ++unchanged;
                // 终端上给一点反馈（一个点），管道里保持安静——后者才是脚本关心的。
                if (StdoutIsTty()) {
                    WriteStdout(".");
                    (void)std::fflush(stdout);
                }
            }
        }
        if (count != 0 && sample_no >= count) {
            break;
        }
        // 下一拍的计划时刻。落后超过一个周期时**不补拍**：慢机器上补拍只会越积
        // 越多，输出反而失去意义——把计划时刻拉回"现在"。
        if (deadline_ns <= UINT64_MAX - interval_ns) {
            deadline_ns += interval_ns;
            const uint64_t now = keel::pal::MonotonicNs();
            if (deadline_ns < now) {
                deadline_ns = now;
            }
        }
    }

    // JSON 模式下 stdout 必须是纯 NDJSON：任何收尾文字都会让最后一行不合法。
    if (!json) {
        WriteStdout(Str("\n已退出（采样 %llu 次，最后变化后 %llu 次无变化）\n",
                        static_cast<unsigned long long>(sample_no),
                        static_cast<unsigned long long>(unchanged))
                        .c_str());
    }
    return kExitOk;
}

// ================================================================ ls / gc 共用
//
// 列 /dev/shm 里的 keel 对象（段 + 命名信号量），并标出孤儿：
// "存在、但没有任何进程映射、注册表里也没有活条目"的东西。
// 判定"有没有进程在用"靠 /proc/<pid>/maps——这是唯一能同时看到发布者和
// 订阅者的地方（注册表只登记发布者）。
//
// gc 复用同一套扫描与"孤儿"定义：两个命令对"什么算孤儿"必须永远一致，
// 否则会出现"ls 说能删、gc 不敢删"或者更糟的反向不一致。

enum class ShmKind { kRegistry, kChannel, kSemaphore, kOther };

const char* ShmKindName(ShmKind kind) {
    switch (kind) {
        case ShmKind::kRegistry:
            return "注册表";
        case ShmKind::kChannel:
            return "通道";
        case ShmKind::kSemaphore:
            return "信号量";
        case ShmKind::kOther:
            return "其它";
    }
    return "?";
}

/// JSON 里的类型名：英文、稳定、不含空格，脚本直接按它分支。
const char* ShmKindKey(ShmKind kind) {
    switch (kind) {
        case ShmKind::kRegistry:
            return "registry";
        case ShmKind::kChannel:
            return "channel";
        case ShmKind::kSemaphore:
            return "semaphore";
        case ShmKind::kOther:
            return "other";
    }
    return "unknown";
}

struct ShmObject {
    std::string name;  // /dev/shm 里的文件名
    ShmKind kind = ShmKind::kOther;
    uint64_t size = 0;
    std::vector<long> users;      // 排除自己的 pid
    bool in_registry = false;     // 注册表里有同名条目
    bool registry_alive = false;  // 且心跳还新鲜
    uint64_t heartbeat_age_ns = 0;
    int delivery = 0;          // 0 = latest, 1 = queue；只有 in_registry 时有效
    std::string channel_name;  // 注册表里的真实通道名（能对上时）
    RingView ring;
    bool orphan = false;
    bool suspect = false;       // 没进程映射但注册表认为在线
    bool unverifiable = false;  // 占用情况无法用 /proc/maps 判断（信号量）
};

/// /proc 扫描结果。不能只返回"谁映射了哪个文件"：读不到 maps 的进程同样是
/// 关键信息，它就是孤儿判定的盲区，调用方必须能看到。
struct ShmScanReport {
    bool proc_opened = false;
    std::map<std::string, std::vector<long>> users;
    std::vector<long> unreadable_pids;
};

/// 扫描 /proc/*/maps，找出谁映射了 shm_dir 下的文件。自己不算（本进程也会 mmap）。
ShmScanReport ScanShmUsers(const std::string& shm_dir) {
    ShmScanReport report;
    DIR* proc = ::opendir("/proc");
    if (proc == nullptr) {
        return report;  // 没有 /proc：调用方会把它当成"可见性不完整"
    }
    report.proc_opened = true;
    const long self = static_cast<long>(::getpid());
    const std::string prefix = shm_dir + "/";
    while (const dirent* entry = ::readdir(proc)) {
        if (entry->d_name[0] < '0' || entry->d_name[0] > '9') {
            continue;
        }
        const long pid = std::strtol(entry->d_name, nullptr, 10);
        if (pid <= 0 || pid == self) {
            continue;
        }
        std::string maps;
        if (!ReadTextFile("/proc/" + std::to_string(pid) + "/maps", &maps)) {
            // EACCES（别人的进程）或已退出。两者无法在这里区分，先都记下来，
            // 由 InspectProcVisibility 复核；宁可多报一句"可能误判"，也不要
            // 让用户照着 rm 命令删掉别人正在用的段。
            report.unreadable_pids.push_back(pid);
            continue;
        }
        size_t index = 0;
        while (index < maps.size()) {
            size_t end = maps.find('\n', index);
            if (end == std::string::npos) {
                end = maps.size();
            }
            const std::string line = maps.substr(index, end - index);
            index = end + 1;
            const size_t at = line.find(prefix);
            if (at == std::string::npos) {
                continue;
            }
            std::string path = line.substr(at);
            const std::string deleted = " (deleted)";
            if (path.size() > deleted.size() &&
                path.compare(path.size() - deleted.size(), deleted.size(), deleted) == 0) {
                path.erase(path.size() - deleted.size());
            }
            const std::string file = path.substr(prefix.size());
            if (file.empty()) {
                continue;
            }
            std::vector<long>& pids = report.users[file];
            if (std::find(pids.begin(), pids.end(), pid) == pids.end()) {
                pids.push_back(pid);
            }
        }
    }
    ::closedir(proc);
    return report;
}

/// /proc 的可见性。孤儿判定的前提是"能看到所有可能映射某个段的进程"；
/// 下面任何一条成立，这个前提就不成立：
///   - maps 读不到（别人的进程 / 权限不足）；
///   - /proc 以 hidepid 或 subset=pid 挂载（连进程目录项都可能看不到）；
///   - 自己处在嵌套 PID namespace 里（看不到宿主机或其它 namespace 的进程）。
/// 注意：这些检查只能识别"已知的"盲区。整个 /proc 被替换/伪造出来的环境
/// （某些沙箱）无法从内部识别——gc 的误删风险最终落在这里，见 keel_cli.md。
struct ProcVisibility {
    bool proc_accessible = true;
    size_t unreadable_maps = 0;
    std::vector<long> unreadable_pids;
    bool hidepid = false;
    bool subset_pid = false;
    bool nested_pid_namespace = false;

    bool complete() const {
        return proc_accessible && unreadable_maps == 0 && !hidepid && !subset_pid &&
               !nested_pid_namespace;
    }

    std::string Describe() const {
        std::vector<std::string> reasons;
        if (!proc_accessible) {
            reasons.push_back("/proc 不可访问");
        }
        if (unreadable_maps > 0) {
            reasons.push_back(Str("%zu 个进程的 /proc/<pid>/maps 读不到", unreadable_maps));
        }
        if (hidepid) {
            reasons.push_back("/proc 以 hidepid 挂载");
        }
        if (subset_pid) {
            reasons.push_back("/proc 以 subset=pid 挂载");
        }
        if (nested_pid_namespace) {
            reasons.push_back("本进程在嵌套 PID namespace 中（看不到其它 namespace 的进程）");
        }
        if (reasons.empty()) {
            return "完整";
        }
        std::string text = "不完整（";
        for (size_t i = 0; i < reasons.size(); ++i) {
            if (i != 0) {
                text += "；";
            }
            text += reasons[i];
        }
        text += "）";
        return text;
    }
};

/// /proc/mounts 里 /proc 的挂载参数是否让进程不可见。
/// hidepid=1 只隐藏目录项但 maps 仍会 EACCES；hidepid=2 连目录项都看不到，
/// 这时 unreadable 计数会是 0——必须单独识别，否则会误以为"看得全"。
void InspectProcMountFlags(bool* hidepid, bool* subset_pid) {
    *hidepid = false;
    *subset_pid = false;
    const std::string mounts = ReadTextFileOr("/proc/mounts", "");
    size_t index = 0;
    while (index < mounts.size()) {
        size_t end = mounts.find('\n', index);
        if (end == std::string::npos) {
            end = mounts.size();
        }
        const std::vector<std::string> fields = SplitWhitespace(mounts.substr(index, end - index));
        index = end + 1;
        if (fields.size() < 4 || fields[1] != "/proc") {
            continue;
        }
        const std::string& options = fields[3];
        const size_t at = options.find("hidepid=");
        if (at != std::string::npos && at + 8 < options.size() && options[at + 8] != '0') {
            *hidepid = true;
        }
        if (options.find("subset=") != std::string::npos) {
            *subset_pid = true;
        }
    }
}

/// NSpid 行按"从最外层到当前 namespace"列出 PID。两个以上说明在嵌套
/// PID namespace 里，/proc 只包含本 namespace 的进程。
bool InNestedPidNamespace() {
    const std::string status = ReadTextFileOr("/proc/self/status", "");
    const size_t at = status.find("NSpid:");
    if (at == std::string::npos) {
        return false;
    }
    size_t end = status.find('\n', at);
    if (end == std::string::npos) {
        end = status.size();
    }
    size_t count = 0;
    for (const std::string& token : SplitWhitespace(status.substr(at + 6, end - at - 6))) {
        uint64_t ignored = 0;
        if (ParseU64(token, &ignored)) {
            ++count;
        }
    }
    return count > 1;
}

ProcVisibility InspectProcVisibility(const ShmScanReport& report) {
    ProcVisibility visibility;
    visibility.proc_accessible = report.proc_opened;
    // 复核"读不到"的 pid：从 readdir 到 read maps 之间进程可能已经正常退出。
    // 不复核就会把一次退出误报成盲区，让 gc 在繁忙机器上无谓地拒绝删除。
    for (long pid : report.unreadable_pids) {
        if (::access(("/proc/" + std::to_string(pid)).c_str(), F_OK) != 0) {
            continue;  // 进程已经不在了：不是盲区
        }
        std::string maps;
        if (ReadTextFile("/proc/" + std::to_string(pid) + "/maps", &maps)) {
            continue;  // 复核时能读到了：不是盲区
        }
        visibility.unreadable_pids.push_back(pid);
    }
    visibility.unreadable_maps = visibility.unreadable_pids.size();
    InspectProcMountFlags(&visibility.hidepid, &visibility.subset_pid);
    visibility.nested_pid_namespace = InNestedPidNamespace();
    return visibility;
}

/// 一次 /dev/shm + /proc + 注册表的只读快照。ls 与 gc 都从这里取数。
struct ShmSnapshot {
    bool dir_ok = false;
    std::string dir_error;
    bool registry_present = false;
    bool registry_open = false;
    bool registry_valid = false;
    bool registry_header_readable = false;
    size_t registry_entries = 0;
    size_t registry_alive = 0;
    ShmScanReport scan;
    ProcVisibility visibility;
    std::vector<ShmObject> objects;
    std::vector<std::string> dangling;
    size_t in_use = 0;
    size_t orphans = 0;
    size_t suspects = 0;
    size_t unknown = 0;
};

/// 段文件名 → 真实通道名：'/' 在 POSIX 名字里被改成 '.'，只能反查注册表，
/// 不能靠截字符串还原。
std::string SegmentFileFor(const std::string& channel_name) {
    std::string file = keel::detail::SegmentName(channel_name);
    for (char& ch : file) {
        if (ch == '/') {
            ch = '.';
        }
    }
    return file;
}

ShmSnapshot TakeShmSnapshot(const std::string& shm_dir, uint64_t silence_ms, bool inspect_rings) {
    ShmSnapshot snapshot;
    DIR* dir = ::opendir(shm_dir.c_str());
    if (dir == nullptr) {
        snapshot.dir_error = std::strerror(errno);
        return snapshot;
    }
    snapshot.dir_ok = true;

    std::vector<std::string> names;
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        const bool keel_segment = name.compare(0, 5, "keel.") == 0;
        const bool keel_semaphore =
            name.compare(0, 4, "sem.") == 0 && name.size() > 9 && name.compare(4, 5, "keel.") == 0;
        if (keel_segment || keel_semaphore) {
            names.push_back(name);
        }
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());

    // ---- 注册表快照（只读；不存在就不建）
    // 默认目录走 POSIX 名；`--shm-dir` 只看该目录里的 keel.disc，避免
    // 空目录扫描被 /dev/shm 里一份旧版或损坏的注册表带成退出码 4。
    std::unique_ptr<keel::disc::Registry> registry;
    const bool scanned_registry =
        std::find(names.begin(), names.end(), kRegistryName) != names.end();
    if (shm_dir == kDefaultShmDir) {
        snapshot.registry_present = RegistrySegmentExists() || scanned_registry;
        if (snapshot.registry_present) {
            registry = keel::disc::Registry::OpenOrCreate(kRegistryName);
            snapshot.registry_open = registry != nullptr;
            snapshot.registry_valid = registry != nullptr && registry->valid();
            snapshot.registry_header_readable = RegistryHeaderReadable();
        }
    } else {
        snapshot.registry_present = scanned_registry;
        if (snapshot.registry_present) {
            const RegistryFileProbe probe = ProbeRegistryFile(shm_dir + "/" + kRegistryName);
            snapshot.registry_header_readable = probe.readable;
            snapshot.registry_valid = probe.valid;
            snapshot.registry_open = probe.valid;
        }
    }

    std::map<std::string, keel::disc::ChannelInfo> by_segment;
    const uint64_t now = keel::disc::NowNs();
    if (snapshot.registry_valid) {
        const std::vector<keel::disc::ChannelInfo> entries = registry->List();
        snapshot.registry_entries = entries.size();
        for (const keel::disc::ChannelInfo& info : entries) {
            const uint64_t age =
                info.heartbeat_ns != 0 && now > info.heartbeat_ns ? now - info.heartbeat_ns : 0;
            if (info.heartbeat_ns != 0 && age <= MsToNsSaturated(silence_ms)) {
                ++snapshot.registry_alive;
            }
            by_segment[SegmentFileFor(info.name)] = info;
        }
    }

    snapshot.scan = ScanShmUsers(shm_dir);
    snapshot.visibility = InspectProcVisibility(snapshot.scan);

    snapshot.objects.reserve(names.size());
    for (const std::string& name : names) {
        ShmObject object;
        object.name = name;
        if (name == kRegistryName) {
            object.kind = ShmKind::kRegistry;
        } else if (name.compare(0, 4, "sem.") == 0 && name.size() > 9 &&
                   name.compare(4, 5, "keel.") == 0) {
            object.kind = ShmKind::kSemaphore;
        } else if (name.compare(0, 8, "keel.ch.") == 0) {
            object.kind = ShmKind::kChannel;
            object.channel_name = name.substr(8);
        } else {
            object.kind = ShmKind::kOther;
        }

        struct stat stats{};
        const std::string path = shm_dir + "/" + name;
        if (::stat(path.c_str(), &stats) == 0) {
            object.size = static_cast<uint64_t>(stats.st_size);
        }

        const auto found = snapshot.scan.users.find(name);
        if (found != snapshot.scan.users.end()) {
            object.users = found->second;
        }

        const auto info = by_segment.find(name);
        if (info != by_segment.end()) {
            object.in_registry = true;
            object.channel_name = info->second.name;
            object.delivery = info->second.delivery;
            object.heartbeat_age_ns =
                info->second.heartbeat_ns != 0 && now > info->second.heartbeat_ns
                    ? now - info->second.heartbeat_ns
                    : 0;
            object.registry_alive = info->second.heartbeat_ns != 0 &&
                                    object.heartbeat_age_ns <= MsToNsSaturated(silence_ms);
        }

        if (object.kind == ShmKind::kChannel && inspect_rings) {
            // 段可能是"注册表里没登记的孤儿"，这正是最值得看布局的场景。
            const uint64_t hint =
                info != by_segment.end() ? info->second.segment_bytes : object.size;
            object.ring = InspectRing(object.channel_name, hint);
        }

        if (object.kind == ShmKind::kSemaphore) {
            // glibc 的 sem_open 创建者把**随机临时名**的文件 mmap 进来（maps 里
            // 显示 sem.XXXXXX (deleted)），最终名字只是它的一个硬链接。因此
            // "没有任何进程映射 sem.keel.*" 完全不能证明它没人用——把它标成
            // 孤儿会让用户（或 gc）删掉活服务正在用的信号量。这里一律判"未知"。
            object.unverifiable = object.users.empty();
            object.orphan = false;
        } else {
            object.orphan = object.users.empty();
        }
        object.suspect = object.orphan && object.registry_alive;
        snapshot.objects.push_back(std::move(object));
    }

    for (const ShmObject& object : snapshot.objects) {
        if (object.unverifiable) {
            ++snapshot.unknown;
        } else if (object.orphan) {
            ++snapshot.orphans;
            if (object.suspect) {
                ++snapshot.suspects;
            }
        } else {
            ++snapshot.in_use;
        }
    }

    if (snapshot.registry_valid) {
        for (const auto& entry : by_segment) {
            if (std::find(names.begin(), names.end(), entry.first) == names.end()) {
                snapshot.dangling.push_back(entry.second.name);
            }
        }
    }
    return snapshot;
}

const char* OrphanStateName(const ShmObject& object) {
    if (object.unverifiable) {
        return "unknown";
    }
    if (!object.orphan) {
        return "in-use";
    }
    return object.suspect ? "suspect" : "orphan";
}

void LsUsage() {
    WriteStdout(
        "用法: keel-cli ls [--shm-dir <dir>] [--silence <ms>] [--strict] [--json] [--no-color]\n"
        "\n"
        "列当前 /dev/shm 里的 keel 段与信号量，标出孤儿（存在但没人用）。\n"
        "\n"
        "  --shm-dir <dir>   shm 目录，默认 /dev/shm（容器里可能是别的挂载点）\n"
        "  --silence <ms>    注册表条目多久没心跳算过期，默认 5000\n"
        "  --strict          发现孤儿时返回 1（默认只报告，返回 0）\n"
        "  --json            以 JSON 输出（机器可读，便于接监控）\n"
        "  --no-color        禁用 ANSI 颜色\n"
        "  -h, --help        显示本帮助\n"
        "\n"
        "孤儿判定：没有任何进程映射该段，且注册表里没有活条目。\n"
        "信号量不参与孤儿判定：glibc 的 sem_open 用随机临时名 mmap，/proc/maps\n"
        "看不到最终名字，无法判断占用（输出里标为 unknown）。\n"
        "**本命令只列出、绝不删除**：孤儿会附上清理命令，删之前请自行确认；\n"
        "要真正回收请用 `keel-cli gc`。\n"
        "退出码：0 成功；1 = --strict 发现孤儿；4 = 注册表段损坏；5 = 打不开目录。\n");
}

void WriteRingJson(JsonWriter* json, const ShmObject& object) {
    if (object.kind != ShmKind::kChannel) {
        json->Null();
        return;
    }
    const RingView& ring = object.ring;
    json->BeginObject();
    json->Key("mapped");
    json->Bool(ring.mapped);
    json->Key("valid");
    json->Bool(ring.valid);
    json->Key("mapped_bytes");
    json->U64(ring.mapped_bytes);
    json->Key("slot_count");
    json->U64(ring.slot_count);
    json->Key("slot_size");
    json->U64(ring.slot_size);
    json->Key("max_readers");
    json->U64(ring.max_readers);
    json->Key("latest_seq");
    json->U64(ring.latest_seq);
    json->Key("torn");
    json->U64(ring.torn);
    json->Key("evicted");
    json->U64(ring.evicted);
    json->Key("attached_readers");
    json->OptionalU64(ring.attached_known, ring.attached_readers);
    json->EndObject();
}

std::string BuildLsJson(const ShmSnapshot& snapshot, const std::string& shm_dir,
                        uint64_t silence_ms) {
    JsonWriter json;
    json.BeginObject();
    json.Key("schema");
    json.U64(kJsonSchema);
    json.Key("version");
    json.String(kVersion);
    json.Key("command");
    json.String("ls");
    json.Key("shm_dir");
    json.String(shm_dir);
    json.Key("silence_ms");
    json.U64(silence_ms);

    json.Key("registry");
    json.BeginObject();
    json.Key("present");
    json.Bool(snapshot.registry_present);
    json.Key("valid");
    json.Bool(snapshot.registry_valid);
    json.Key("opened");
    json.Bool(snapshot.registry_open);
    json.Key("header_readable");
    json.Bool(snapshot.registry_header_readable);
    json.Key("entries");
    json.U64(snapshot.registry_entries);
    json.Key("alive");
    json.U64(snapshot.registry_alive);
    json.EndObject();

    json.Key("scan");
    json.BeginObject();
    json.Key("proc_accessible");
    json.Bool(snapshot.visibility.proc_accessible);
    json.Key("unreadable_maps");
    json.U64(snapshot.visibility.unreadable_maps);
    json.Key("hidepid");
    json.Bool(snapshot.visibility.hidepid);
    json.Key("subset_pid");
    json.Bool(snapshot.visibility.subset_pid);
    json.Key("nested_pid_namespace");
    json.Bool(snapshot.visibility.nested_pid_namespace);
    json.Key("complete");
    json.Bool(snapshot.visibility.complete());
    json.EndObject();

    json.Key("summary");
    json.BeginObject();
    json.Key("objects");
    json.U64(snapshot.objects.size());
    json.Key("in_use");
    json.U64(snapshot.in_use);
    json.Key("orphans");
    json.U64(snapshot.orphans);
    json.Key("suspects");
    json.U64(snapshot.suspects);
    json.Key("unknown");
    json.U64(snapshot.unknown);
    json.Key("dangling");
    json.U64(snapshot.dangling.size());
    json.EndObject();

    json.Key("objects");
    json.BeginArray();
    for (const ShmObject& object : snapshot.objects) {
        json.BeginObject();
        json.Key("name");
        json.String(object.name);
        json.Key("kind");
        json.String(ShmKindKey(object.kind));
        json.Key("size_bytes");
        json.U64(object.size);
        json.Key("orphan");
        json.Bool(object.orphan);
        json.Key("orphan_state");
        json.String(OrphanStateName(object));
        json.Key("suspect");
        json.Bool(object.suspect);
        json.Key("pids");
        json.BeginArray();
        for (long pid : object.users) {
            json.U64(static_cast<uint64_t>(pid));
        }
        json.EndArray();
        json.Key("channel_name");
        if (object.channel_name.empty()) {
            json.Null();
        } else {
            json.String(object.channel_name);
        }
        json.Key("registry");
        json.BeginObject();
        json.Key("present");
        json.Bool(object.in_registry);
        if (object.in_registry) {
            json.Key("alive");
            json.Bool(object.registry_alive);
            json.Key("heartbeat_age_ns");
            json.U64(object.heartbeat_age_ns);
            json.Key("delivery");
            if (object.delivery == 1) {
                json.String("queue");
            } else {
                json.String("latest");
            }
        }
        json.EndObject();
        json.Key("ring");
        WriteRingJson(&json, object);
        json.EndObject();
    }
    json.EndArray();

    json.Key("orphans");
    json.BeginArray();
    for (const ShmObject& object : snapshot.objects) {
        if (object.orphan) {
            json.String(object.name);
        }
    }
    json.EndArray();

    json.Key("dangling");
    json.BeginArray();
    for (const std::string& name : snapshot.dangling) {
        json.String(name);
    }
    json.EndArray();

    json.EndObject();
    return json.str() + "\n";
}

void RenderLsText(const ShmSnapshot& snapshot, const std::string& shm_dir) {
    if (snapshot.objects.empty()) {
        WriteStdout(
            Str("%s：无 keel 段（0 个 keel 对象；这是干净状态）\n", shm_dir.c_str()).c_str());
        return;
    }

    WriteStdout(Str("%s：%zu 个 keel 对象（%zu 在用，%zu 无进程映射，其中 %zu 个注册表仍认为在线",
                    shm_dir.c_str(), snapshot.objects.size(), snapshot.in_use, snapshot.orphans,
                    snapshot.suspects)
                    .c_str());
    if (snapshot.unknown > 0) {
        WriteStdout(Str("；%zu 个信号量占用未知，不计入孤儿", snapshot.unknown).c_str());
    }
    WriteStdout("）\n");
    if (snapshot.registry_present && !snapshot.registry_valid) {
        if (snapshot.registry_header_readable) {
            WriteStdout(
                "警告: keel.disc 段头无效（magic/版本/布局不符）——注册表条目不参与本次判定，"
                "退出码 4\n");
        } else {
            WriteStdout(
                "警告: keel.disc 存在但打不开（shm_open 失败）——注册表条目不参与本次判定，"
                "退出码 5\n");
        }
    }
    WriteStdout("\n");

    // 名称列随内容伸缩（默认 30，上限 44），否则长段名会把后面的列全推歪。
    size_t name_width = 30;
    for (const ShmObject& object : snapshot.objects) {
        name_width = std::max(name_width, DisplayWidth(object.name));
    }
    name_width = std::min<size_t>(name_width, 44);

    // 状态列宽 4 与表头"状态"同宽，否则表头与数据行错开。
    WriteStdout(Str("%s %s %s %s %s %s\n", PadRight("状态", 4).c_str(), PadRight("类型", 7).c_str(),
                    PadRight("名称", name_width).c_str(), PadLeft("大小", 10).c_str(),
                    PadRight("进程", 14).c_str(), "说明")
                    .c_str());

    for (const ShmObject& object : snapshot.objects) {
        Grade grade = Grade::kOk;
        std::string note;
        if (object.unverifiable) {
            grade = Grade::kWarn;
            note =
                "占用未知：glibc sem_open 用随机临时名 mmap，/proc/maps 看不到最终名字，"
                "不列为孤儿";
        } else if (object.orphan) {
            grade = object.suspect ? Grade::kWarn : Grade::kBad;
            note = object.suspect ? "无进程映射，但注册表认为在线（发布者可能刚崩）"
                                  : "孤儿：无进程映射，注册表无活条目";
            if (object.kind == ShmKind::kRegistry) {
                // 注册表自己不查"注册表条目"：说它"注册表无活条目"会让人以为
                // 注册表里是空的。它的孤儿语义只是"没有任何进程映射这个段"。
                note = object.suspect ? "注册表本体：没有进程映射，但条目仍在线"
                                      : "注册表本体：没有任何进程映射（可以删）";
            }
        } else {
            note = Str("%zu 个进程在用", object.users.size());
        }

        if (object.kind == ShmKind::kRegistry) {
            if (!object.orphan) {
                note += "；注册表本体";
            }
        } else if (object.in_registry) {
            note += Str("；注册表 %s ", object.channel_name.c_str());
            note += object.registry_alive
                        ? Str("在线（%s 前心跳）", FormatAge(object.heartbeat_age_ns).c_str())
                        : Str("过期（%s 前心跳）", FormatAge(object.heartbeat_age_ns).c_str());
        } else if (object.kind == ShmKind::kChannel) {
            note += "；注册表无条目";
        }
        if (object.kind == ShmKind::kChannel) {
            note += "；" +
                    LayoutText(ChannelSample{keel::disc::ChannelInfo{object.channel_name}, 0, false,
                                             object.ring, keel::disc::VerifyStatus::kNoSegment});
        }

        std::string pids;
        for (size_t i = 0; i < object.users.size() && i < 4; ++i) {
            if (!pids.empty()) {
                pids += ",";
            }
            pids += std::to_string(object.users[i]);
        }
        if (object.users.size() > 4) {
            pids += Str("+%zu", object.users.size() - 4);
        }
        if (pids.empty()) {
            pids = "—";
        }

        // 先按宽度补空格再上色：PadRight 按显示宽度算，把 ANSI 转义算进去会补错。
        const std::string badge = Paint(GradeTone(grade), PadRight(GradeBadge(grade), 4));
        WriteStdout(Str("%s %s %s %s %s %s\n", badge.c_str(),
                        PadRight(ShmKindName(object.kind), 7).c_str(),
                        PadRight(object.name, name_width).c_str(),
                        PadLeft(FormatBytes(object.size), 10).c_str(), PadRight(pids, 14).c_str(),
                        note.c_str())
                        .c_str());
    }

    if (snapshot.orphans > 0) {
        WriteStdout(Str("\n孤儿 %zu 个（存在但没有任何进程映射）：\n", snapshot.orphans).c_str());
        if (!snapshot.visibility.complete()) {
            // 只有真要按 rm 删东西的时候才值得打扰：读不到 maps 就看不见别人在用，
            // 孤儿可能是误判。
            WriteStdout(Str("  警告: /proc 可见性不完整（%s）。看不见的进程如果用着某个段，"
                            "孤儿判定会误报；用 `keel-cli gc --yes` 时这种机器会被拒绝删除。\n",
                            snapshot.visibility.Describe().c_str())
                            .c_str());
        }
        for (const ShmObject& object : snapshot.objects) {
            if (!object.orphan) {
                continue;
            }
            WriteStdout(Str("  %s\n    清理: rm -f %s/%s\n", object.name.c_str(), shm_dir.c_str(),
                            object.name.c_str())
                            .c_str());
            if (object.suspect) {
                WriteStdout(
                    "    注意: 注册表条目仍在线——先确认发布者是不是刚崩在注册之后，"
                    "否则删掉后它会在下一次 Register 时重新建段\n");
            }
        }
        WriteStdout("  本命令只列出、不删除。要按保守规则回收请用 `keel-cli gc --dry-run`。\n");
    }
    if (!snapshot.dangling.empty()) {
        WriteStdout(
            Str("\n注册表里 %zu 条通道找不到对应的段（注册表陈旧）：\n", snapshot.dangling.size())
                .c_str());
        for (const std::string& name : snapshot.dangling) {
            WriteStdout(
                Str("  %s\n    可等发布者重启后重新登记，或重启相关进程\n", name.c_str()).c_str());
        }
    }
}

int RunLs(const std::vector<std::string>& args) {
    std::string shm_dir = kDefaultShmDir;
    uint64_t silence_ms = kDefaultSilenceMs;
    bool strict = false;
    bool json = false;
    bool help = false;

    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        std::string value;
        std::string error;
        if (arg == "-h" || arg == "--help") {
            help = true;
            continue;
        }
        if (arg == "--strict") {
            strict = true;
            continue;
        }
        if (arg == "--json") {
            json = true;
            continue;
        }
        if (arg == "--no-color") {
            (void)::setenv("KEEL_CLI_NO_COLOR", "1", 1);
            continue;
        }
        if (ArgMatches(arg, "--shm-dir")) {
            if (!TakeValue(args, &index, arg, "--shm-dir", &value, &error)) {
                return UsageError("ls", error, LsUsage);
            }
            shm_dir = value;
            while (shm_dir.size() > 1 && shm_dir[shm_dir.size() - 1] == '/') {
                shm_dir.pop_back();
            }
            continue;
        }
        if (ArgMatches(arg, "--silence")) {
            if (!TakeValue(args, &index, arg, "--silence", &value, &error) ||
                !ParseU64(value, &silence_ms)) {
                return UsageError("ls", "--silence 需要非负整数（毫秒）", LsUsage);
            }
            continue;
        }
        return UsageError("ls", "未知参数 \"" + arg + "\"", LsUsage);
    }
    if (help) {
        LsUsage();
        return kExitOk;
    }

    const ShmSnapshot snapshot = TakeShmSnapshot(shm_dir, silence_ms, true);
    if (!snapshot.dir_ok) {
        WriteStderr(
            Str("keel-cli ls: 打不开 %s: %s\n", shm_dir.c_str(), snapshot.dir_error.c_str()));
        return kExitIo;
    }

    int status = kExitOk;
    if (snapshot.registry_present && !snapshot.registry_valid) {
        // 段头能读 → 数据损坏(4)；连段头都打不开 → IO(5)。
        status = snapshot.registry_header_readable ? kExitData : kExitIo;
    }

    if (json) {
        WriteStdout(BuildLsJson(snapshot, shm_dir, silence_ms));
    } else {
        RenderLsText(snapshot, shm_dir);
    }

    if (status == kExitOk && strict && snapshot.orphans > 0) {
        status = kExitPolicy;
    }
    return status;
}

// ================================================================ gc
//
// 唯一会改文件系统的命令。判据只有两条，且必须同时成立：
//
//   1. 没有任何进程映射它（/proc/<pid>/maps，排除自己）；
//   2. 注册表里没有活条目（心跳在 --silence 内）。
//
// 两条都依赖"能看见全部进程"与"能读懂注册表"。任何一条不成立时 gc 都
// **拒绝删除**（返回 1），而不是猜——--force 可以越过这两条前提，但仍然
// 不会删有映射的段和有活条目的通道。
//
// 信号量一律不删：glibc 的 sem_open 创建者 mmap 的是随机临时名，最终名字
// 只是硬链接，/proc/maps 里根本看不到最终名字。也就是说"没有进程映射
// sem.keel.*"证明不了任何事，删它可能拆掉一个存活服务的唤醒通道。
//
// 删除前会重新扫描一次 /proc 和注册表（缩小 TOCTOU 窗口），但 unlink 与
// 扫描之间仍然存在理论上的竞争——彻底消除它需要内核级"按 inode 删除"的
// 原子接口，用户态做不到。因此 --yes 只用于"已经确认这一批对象没人要"的
// 场景，见 tools/keel_cli.md 的风险一节。

void GcUsage() {
    WriteStdout(
        "用法: keel-cli gc (--dry-run | --yes) [--shm-dir <dir>] [--silence <ms>] [--force]\n"
        "                    [--json] [--no-color]\n"
        "\n"
        "回收 /dev/shm 里的真孤儿：无进程映射、且注册表无活条目。\n"
        "\n"
        "  --dry-run       只列出会删什么，不动文件（与 --yes 必须二选一）\n"
        "  --yes           真正删除（破坏性；每个删除一行，最后给汇总）\n"
        "  --shm-dir <dir> shm 目录，默认 /dev/shm（注册表仍固定看 /dev/shm/keel.disc）\n"
        "  --silence <ms>  注册表条目多久没心跳算过期，默认 5000\n"
        "  --force         可见性不足/注册表读不到时仍然删除（危险，见下）\n"
        "  --json          以 JSON 输出（stdout 只有 JSON；候选/已删/跳过/无法判定）\n"
        "  --no-color      禁用 ANSI 颜色\n"
        "  -h, --help      显示本帮助\n"
        "\n"
        "安全模型：\n"
        "  * 只删同时满足\"无进程映射\"+\"注册表无活条目\"的对象；\n"
        "  * 删之前检查 /proc 可见性（hidepid、嵌套 PID namespace、读不到别的进程\n"
        "    的 maps）；可见性不足时拒绝删除并返回 1，除非 --force；\n"
        "  * 信号量永远不删（glibc sem_open 的映射名是随机的，无法判断占用）；\n"
        "  * 注册表段损坏/打不开时无法确认\"无活条目\"，同样拒绝删除（除非 --force）。\n"
        "退出码：0 成功（含没东西可删）；1 拒绝删除；2 参数错误；5 IO 错误。\n");
}

enum class GcVerdict {
    kDelete,
    kKeepMapped,       // 有进程映射
    kKeepLive,         // 注册表认为在线
    kKeepSemaphore,    // 信号量：无法判定
    kKeepUnknownKind,  // 未知 keel 对象
    kKeepNoRegistry,   // 注册表不可读，无法确认无活条目
};

/// JSON 里的判定名：英文、稳定、可被脚本按值分支。
const char* GcVerdictKey(GcVerdict verdict) {
    switch (verdict) {
        case GcVerdict::kDelete:
            return "delete";
        case GcVerdict::kKeepMapped:
            return "keep-mapped";
        case GcVerdict::kKeepLive:
            return "keep-live";
        case GcVerdict::kKeepSemaphore:
            return "keep-semaphore";
        case GcVerdict::kKeepUnknownKind:
            return "keep-unknown-kind";
        case GcVerdict::kKeepNoRegistry:
            return "keep-no-registry";
    }
    return "keep-unknown-kind";
}

struct GcEntry {
    std::string name;
    ShmKind kind = ShmKind::kOther;
    uint64_t size = 0;
    GcVerdict verdict = GcVerdict::kDelete;
    std::string note;
};

std::vector<GcEntry> BuildGcPlan(const ShmSnapshot& snapshot, bool force) {
    std::vector<GcEntry> entries;
    entries.reserve(snapshot.objects.size());
    for (const ShmObject& object : snapshot.objects) {
        GcEntry entry;
        entry.name = object.name;
        entry.kind = object.kind;
        entry.size = object.size;
        if (!object.users.empty()) {
            entry.verdict = GcVerdict::kKeepMapped;
            entry.note = Str("%zu 个进程在用", object.users.size());
        } else if (object.kind == ShmKind::kSemaphore) {
            entry.verdict = GcVerdict::kKeepSemaphore;
            entry.note = "信号量占用无法用 /proc/maps 判定";
        } else if (object.kind == ShmKind::kOther) {
            entry.verdict = GcVerdict::kKeepUnknownKind;
            entry.note = "未知的 keel.* 对象，不猜";
        } else if (!force && snapshot.registry_present && !snapshot.registry_valid) {
            entry.verdict = GcVerdict::kKeepNoRegistry;
            entry.note = "注册表段不可读，无法确认没有活条目";
        } else if (object.kind == ShmKind::kRegistry && snapshot.registry_alive > 0) {
            // 注册表本体没有"自己的条目"，但它里面的活条目同样说明"还有发布者
            // 认为自己在运行"。没有进程映射时这些条目其实是陈旧的，但按
            // "注册表无活条目"的字面判据，等心跳超时后再回收更保守。
            entry.verdict = GcVerdict::kKeepLive;
            entry.note =
                Str("注册表内有 %zu 条活条目（等心跳超时后再回收）", snapshot.registry_alive);
        } else if (object.registry_alive) {
            entry.verdict = GcVerdict::kKeepLive;
            entry.note =
                Str("注册表条目仍在线（%s 前心跳）", FormatAge(object.heartbeat_age_ns).c_str());
        }
        entries.push_back(std::move(entry));
    }
    return entries;
}

/// 看一眼目录里最终要删的文件是否还是 lstat 意义上的普通文件。
/// shm 对象在 Linux 上就是普通文件；目录/符号链接/设备文件一律不碰——
/// unlink 一个符号链接本身无害，但"名字对得上却不是 shm 对象"说明环境
/// 跟预期不符，保守起见跳过。
bool GcDeletableFile(const std::string& path, std::string* reason) {
    struct stat stats{};
    if (::lstat(path.c_str(), &stats) != 0) {
        *reason = "lstat 失败: " + std::string(std::strerror(errno));
        return false;
    }
    if (!S_ISREG(stats.st_mode)) {
        *reason = "不是普通文件（可能被替换成目录/符号链接）";
        return false;
    }
    return true;
}

/// 一条"不删"的记录。stage 区分"计划阶段就判定不删"与"复核时才发现不能删"：
/// 后者说明对象在扫描与删除之间活过来了，是最值得关注的信号。
struct GcSkip {
    std::string name;
    ShmKind kind = ShmKind::kOther;
    uint64_t size = 0;
    std::string verdict;  // GcVerdictKey()；复核阶段的跳过用 recheck-* 前缀
    std::string stage;    // plan | recheck
    std::string reason;
};

/// --yes 里每个候选的最终结局，**按计划顺序**保存：文本模式必须按原顺序打印，
/// JSON 模式再按 outcome 拆成 deleted / skipped / failed 三个数组。
struct GcAction {
    std::string name;
    ShmKind kind = ShmKind::kOther;
    uint64_t size = 0;
    std::string outcome;  // deleted | skipped | failed
    std::string detail;   // 原因或错误文本
};

/// gc 的全部结论。文本与 JSON 都从这一份数据渲染：两条路径打印的必须是同一份
/// 事实，否则"人有人的说法、脚本有脚本的说法"只是迟早的事。
struct GcReport {
    std::string shm_dir;
    uint64_t silence_ms = 0;
    bool dry_run = true;
    bool force = false;

    bool registry_present = false;
    bool registry_valid = false;
    bool registry_open = false;
    bool registry_header_readable = false;
    size_t registry_entries = 0;
    size_t registry_alive = 0;
    size_t objects = 0;
    size_t in_use = 0;

    ProcVisibility visibility;

    std::vector<GcEntry> candidates;  // 计划阶段判定为"可删"
    std::vector<GcSkip> plan_skips;   // 计划阶段判定为"不删"（含在用/信号量/无法判定）
    std::vector<GcAction> actions;    // --yes 的执行结果（按计划顺序）
    size_t unverified = 0;            // 因注册表不可读而无法判定的个数
    size_t deleted = 0;
    size_t skipped = 0;
    size_t failed = 0;

    bool refused = false;
    std::vector<std::string> refusal_reasons;
    std::string result;  // dry-run | refused | nothing-to-do | recheck-refused | deleted
    int exit_code = kExitOk;
};

void RenderGcText(const GcReport& report) {
    WriteStdout(Str("keel-cli gc — %s 孤儿回收（%s）\n\n", report.shm_dir.c_str(),
                    report.dry_run ? "--dry-run" : "--yes")
                    .c_str());
    WriteStdout(Str("扫描: %zu 个 keel 对象（%zu 在用）；", report.objects, report.in_use).c_str());
    if (!report.registry_present) {
        WriteStdout("注册表 keel.disc 不存在（没有活条目）\n");
    } else if (!report.registry_valid) {
        WriteStdout("注册表 keel.disc 存在但不可读（无法确认活条目）\n");
    } else {
        WriteStdout(Str("注册表 keel.disc 有 %zu 条条目，%zu 条在线\n", report.registry_entries,
                        report.registry_alive)
                        .c_str());
    }
    WriteStdout(Str("可见性: %s\n", report.visibility.Describe().c_str()).c_str());
    if (report.force) {
        WriteStdout(
            "警告: --force 已启用——可见性/注册表不可读的检查会被跳过；看不见的进程"
            "正在使用的段也可能被删。\n");
    }

    // 明确不删的东西全部列出来：让人能核对"为什么没删它"。
    // "在用"的那批单独汇总成一行，否则一个繁忙的机器会刷出几十行。
    for (const GcSkip& skip : report.plan_skips) {
        if (skip.verdict == "keep-mapped") {
            continue;
        }
        WriteStdout(Str("  跳过 %s（%s）\n", skip.name.c_str(), skip.reason.c_str()).c_str());
    }
    if (report.in_use > 0) {
        WriteStdout(Str("  在用: %zu 个对象有进程映射（不删）\n", report.in_use).c_str());
    }

    const bool registry_unreadable = report.registry_present && !report.registry_valid;
    if (report.dry_run) {
        WriteStdout(Str("\n候选（无进程映射 + 注册表无活条目）: %zu 个\n", report.candidates.size())
                        .c_str());
        for (const GcEntry& entry : report.candidates) {
            WriteStdout(Str("  将删除 %s（%s，%s）\n", entry.name.c_str(),
                            FormatBytes(entry.size).c_str(), ShmKindName(entry.kind))
                            .c_str());
        }
        if (report.candidates.empty()) {
            WriteStdout("  没有可确认的孤儿。\n");
            if (report.unverified > 0) {
                WriteStdout(
                    Str("  另有 %zu 个无进程映射的对象因注册表不可读而无法判定（--yes 会拒绝）。\n",
                        report.unverified)
                        .c_str());
            }
        } else if (!report.visibility.complete() || registry_unreadable) {
            WriteStdout(
                "  注意: 可见性/注册表不完整，`--yes` 会拒绝删除；确认无风险后才可用 "
                "--force。\n");
        } else {
            WriteStdout("  提示: 确认无误后运行 `keel-cli gc --yes`。\n");
        }
        WriteStdout(Str("汇总: %zu 个候选，%zu 个无法判定，dry-run 未删除任何文件\n",
                        report.candidates.size(), report.unverified)
                        .c_str());
        return;
    }

    if (report.result == "refused") {
        WriteStdout("\n拒绝删除：判定前提不成立。\n");
        for (const std::string& reason : report.refusal_reasons) {
            WriteStdout("  " + reason + "\n");
        }
        WriteStdout(
            "  本次未删除任何文件。用 root 运行可消除权限盲区；"
            "确认风险后可用 --force（危险）。\n");
        WriteStdout(Str("汇总: 已删除 0 个，未删除 %zu 个（前提不成立），失败 0 个\n",
                        report.candidates.size() + report.unverified)
                        .c_str());
        return;
    }
    if (report.result == "recheck-refused") {
        WriteStdout(
            "拒绝删除：复核时判定前提变得不成立（可见性/"
            "注册表发生了变化），本次未删除任何文件。\n");
        WriteStdout(Str("汇总: 已删除 0 个，未删除 %zu 个（复核未通过），失败 0 个\n",
                        report.candidates.size())
                        .c_str());
        return;
    }
    if (report.result == "nothing-to-do") {
        WriteStdout("汇总: 已删除 0 个（没有候选），跳过 0 个，失败 0 个\n");
        return;
    }

    for (const GcAction& action : report.actions) {
        if (action.outcome == "deleted") {
            WriteStdout(Str("  已删除 %s（%s，%s）\n", action.name.c_str(),
                            FormatBytes(action.size).c_str(), ShmKindName(action.kind))
                            .c_str());
        } else if (action.outcome == "skipped") {
            WriteStdout(
                Str("  跳过 %s（%s）\n", action.name.c_str(), action.detail.c_str()).c_str());
        } else {
            WriteStdout(
                Str("  删除失败 %s（%s）\n", action.name.c_str(), action.detail.c_str()).c_str());
        }
    }
    WriteStdout(Str("\n汇总: 已删除 %zu 个，跳过 %zu 个，失败 %zu 个\n", report.deleted,
                    report.skipped, report.failed)
                    .c_str());
}

std::string BuildGcJson(const GcReport& report) {
    JsonWriter json;
    json.BeginObject();
    json.Key("schema");
    json.U64(kJsonSchema);
    json.Key("version");
    json.String(kVersion);
    json.Key("command");
    json.String("gc");
    json.Key("mode");
    json.String(report.dry_run ? "dry-run" : "yes");
    json.Key("shm_dir");
    json.String(report.shm_dir);
    json.Key("silence_ms");
    json.U64(report.silence_ms);
    json.Key("force");
    json.Bool(report.force);

    json.Key("registry");
    json.BeginObject();
    json.Key("present");
    json.Bool(report.registry_present);
    json.Key("valid");
    json.Bool(report.registry_valid);
    json.Key("opened");
    json.Bool(report.registry_open);
    json.Key("header_readable");
    json.Bool(report.registry_header_readable);
    json.Key("entries");
    json.U64(report.registry_entries);
    json.Key("alive");
    json.U64(report.registry_alive);
    json.EndObject();

    json.Key("scan");
    json.BeginObject();
    json.Key("proc_accessible");
    json.Bool(report.visibility.proc_accessible);
    json.Key("unreadable_maps");
    json.U64(report.visibility.unreadable_maps);
    json.Key("hidepid");
    json.Bool(report.visibility.hidepid);
    json.Key("subset_pid");
    json.Bool(report.visibility.subset_pid);
    json.Key("nested_pid_namespace");
    json.Bool(report.visibility.nested_pid_namespace);
    json.Key("complete");
    json.Bool(report.visibility.complete());
    json.EndObject();

    size_t unverifiable_count = 0;
    for (const GcSkip& skip : report.plan_skips) {
        if (skip.verdict == "keep-no-registry") {
            ++unverifiable_count;
        }
    }

    json.Key("summary");
    json.BeginObject();
    json.Key("objects");
    json.U64(report.objects);
    json.Key("in_use");
    json.U64(report.in_use);
    json.Key("candidates");
    json.U64(report.candidates.size());
    json.Key("deleted");
    json.U64(report.deleted);
    json.Key("skipped");
    json.U64(report.skipped);
    json.Key("failed");
    json.U64(report.failed);
    json.Key("unverifiable");
    json.U64(unverifiable_count);
    json.Key("refused");
    json.Bool(report.refused);
    json.EndObject();

    auto write_entry = [&json](const std::string& name, ShmKind kind, uint64_t size) {
        json.Key("name");
        json.String(name);
        json.Key("kind");
        json.String(ShmKindKey(kind));
        json.Key("size_bytes");
        json.U64(size);
    };

    json.Key("candidates");
    json.BeginArray();
    for (const GcEntry& entry : report.candidates) {
        json.BeginObject();
        write_entry(entry.name, entry.kind, entry.size);
        json.EndObject();
    }
    json.EndArray();

    json.Key("deleted");
    json.BeginArray();
    for (const GcAction& action : report.actions) {
        if (action.outcome != "deleted") {
            continue;
        }
        json.BeginObject();
        write_entry(action.name, action.kind, action.size);
        json.EndObject();
    }
    json.EndArray();

    json.Key("skipped");
    json.BeginArray();
    for (const GcSkip& skip : report.plan_skips) {
        json.BeginObject();
        write_entry(skip.name, skip.kind, skip.size);
        json.Key("verdict");
        json.String(skip.verdict);
        json.Key("stage");
        json.String(skip.stage);
        json.Key("reason");
        json.String(skip.reason);
        json.EndObject();
    }
    for (const GcAction& action : report.actions) {
        if (action.outcome != "skipped") {
            continue;
        }
        json.BeginObject();
        write_entry(action.name, action.kind, action.size);
        json.Key("verdict");
        json.String("recheck-skip");
        json.Key("stage");
        json.String("recheck");
        json.Key("reason");
        json.String(action.detail);
        json.EndObject();
    }
    json.EndArray();

    json.Key("unverifiable");
    json.BeginArray();
    for (const GcSkip& skip : report.plan_skips) {
        if (skip.verdict != "keep-no-registry") {
            continue;
        }
        json.BeginObject();
        write_entry(skip.name, skip.kind, skip.size);
        json.Key("verdict");
        json.String(skip.verdict);
        json.Key("reason");
        json.String(skip.reason);
        json.EndObject();
    }
    json.EndArray();

    json.Key("failed");
    json.BeginArray();
    for (const GcAction& action : report.actions) {
        if (action.outcome != "failed") {
            continue;
        }
        json.BeginObject();
        write_entry(action.name, action.kind, action.size);
        json.Key("error");
        json.String(action.detail);
        json.EndObject();
    }
    json.EndArray();

    json.Key("refusal");
    json.BeginObject();
    json.Key("refused");
    json.Bool(report.refused);
    json.Key("reasons");
    json.BeginArray();
    for (const std::string& reason : report.refusal_reasons) {
        json.String(reason);
    }
    json.EndArray();
    json.EndObject();

    json.Key("result");
    json.String(report.result);
    json.EndObject();
    return json.str() + "\n";
}

void EmitGcReport(const GcReport& report, bool json) {
    if (json) {
        WriteStdout(BuildGcJson(report));
    } else {
        RenderGcText(report);
    }
    (void)std::fflush(stdout);
}

int RunGc(const std::vector<std::string>& args) {
    std::string shm_dir = kDefaultShmDir;
    uint64_t silence_ms = kDefaultSilenceMs;
    bool dry_run = false;
    bool yes = false;
    bool force = false;
    bool json = false;
    bool help = false;

    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        std::string value;
        std::string error;
        if (arg == "-h" || arg == "--help") {
            help = true;
            continue;
        }
        if (arg == "--dry-run") {
            dry_run = true;
            continue;
        }
        if (arg == "--yes") {
            yes = true;
            continue;
        }
        if (arg == "--force") {
            force = true;
            continue;
        }
        if (arg == "--json") {
            json = true;
            continue;
        }
        if (arg == "--no-color") {
            (void)::setenv("KEEL_CLI_NO_COLOR", "1", 1);
            continue;
        }
        if (ArgMatches(arg, "--shm-dir")) {
            if (!TakeValue(args, &index, arg, "--shm-dir", &value, &error)) {
                return UsageError("gc", error, GcUsage);
            }
            shm_dir = value;
            while (shm_dir.size() > 1 && shm_dir[shm_dir.size() - 1] == '/') {
                shm_dir.pop_back();
            }
            continue;
        }
        if (ArgMatches(arg, "--silence")) {
            if (!TakeValue(args, &index, arg, "--silence", &value, &error) ||
                !ParseU64(value, &silence_ms)) {
                return UsageError("gc", "--silence 需要非负整数（毫秒）", GcUsage);
            }
            continue;
        }
        return UsageError("gc", "未知参数 \"" + arg + "\"", GcUsage);
    }
    if (help) {
        GcUsage();
        return kExitOk;
    }
    if (dry_run == yes) {
        return UsageError("gc", "必须且只能指定 --dry-run 或 --yes 之一", GcUsage);
    }

    const ShmSnapshot snapshot = TakeShmSnapshot(shm_dir, silence_ms, false);
    if (!snapshot.dir_ok) {
        WriteStderr(
            Str("keel-cli gc: 打不开 %s: %s\n", shm_dir.c_str(), snapshot.dir_error.c_str()));
        return kExitIo;
    }

    GcReport report;
    report.shm_dir = shm_dir;
    report.silence_ms = silence_ms;
    report.dry_run = dry_run;
    report.force = force;
    report.registry_present = snapshot.registry_present;
    report.registry_valid = snapshot.registry_valid;
    report.registry_open = snapshot.registry_open;
    report.registry_header_readable = snapshot.registry_header_readable;
    report.registry_entries = snapshot.registry_entries;
    report.registry_alive = snapshot.registry_alive;
    report.objects = snapshot.objects.size();
    report.in_use = snapshot.in_use;
    report.visibility = snapshot.visibility;

    for (const GcEntry& entry : BuildGcPlan(snapshot, force)) {
        if (entry.verdict == GcVerdict::kDelete) {
            report.candidates.push_back(entry);
            continue;
        }
        GcSkip skip;
        skip.name = entry.name;
        skip.kind = entry.kind;
        skip.size = entry.size;
        skip.verdict = GcVerdictKey(entry.verdict);
        skip.stage = "plan";
        skip.reason = entry.note;
        report.plan_skips.push_back(std::move(skip));
        if (entry.verdict == GcVerdict::kKeepNoRegistry) {
            ++report.unverified;
        }
    }

    const bool registry_unreadable = snapshot.registry_present && !snapshot.registry_valid;
    if (dry_run) {
        report.result = "dry-run";
        report.exit_code = kExitOk;
        EmitGcReport(report, json);
        return report.exit_code;
    }

    // ---- --yes：先过安全闸门
    if (!force && (report.unverified > 0 ||
                   (!report.candidates.empty() && !snapshot.visibility.complete()))) {
        report.result = "refused";
        report.refused = true;
        if (!snapshot.visibility.complete()) {
            report.refusal_reasons.push_back(
                Str("/proc 可见性不足：%s。看不见的进程可能正在使用这些段。",
                    snapshot.visibility.Describe().c_str()));
        }
        if (registry_unreadable) {
            report.refusal_reasons.push_back(Str(
                "注册表段不可读：%zu 个无进程映射的对象无法确认没有活条目。", report.unverified));
        }
        report.exit_code = kExitPolicy;
        EmitGcReport(report, json);
        return report.exit_code;
    }
    if (report.candidates.empty()) {
        report.result = "nothing-to-do";
        report.exit_code = kExitOk;
        EmitGcReport(report, json);
        return report.exit_code;
    }

    // ---- 删除前最后一次复核：计划生成后可能有新进程映射进来/新心跳。
    // 复核不通过（可见性变差、注册表突然读不到）时同样拒绝。
    const ShmSnapshot fresh = TakeShmSnapshot(shm_dir, silence_ms, false);
    if (!fresh.dir_ok) {
        WriteStderr(
            Str("keel-cli gc: 复核时打不开 %s: %s\n", shm_dir.c_str(), fresh.dir_error.c_str()));
        return kExitIo;
    }
    if (!force &&
        (!fresh.visibility.complete() || (fresh.registry_present && !fresh.registry_valid))) {
        report.result = "recheck-refused";
        report.refused = true;
        report.exit_code = kExitPolicy;
        EmitGcReport(report, json);
        return report.exit_code;
    }
    std::map<std::string, const ShmObject*> fresh_objects;
    for (const ShmObject& object : fresh.objects) {
        fresh_objects[object.name] = &object;
    }

    for (const GcEntry& entry : report.candidates) {
        const auto fresh_entry = fresh_objects.find(entry.name);
        GcAction action;
        action.name = entry.name;
        action.kind = entry.kind;
        action.size = entry.size;
        if (fresh_entry == fresh_objects.end()) {
            action.outcome = "skipped";
            action.detail = "复核时已不存在";
            ++report.skipped;
            report.actions.push_back(std::move(action));
            continue;
        }
        const ShmObject& object = *fresh_entry->second;
        if (!object.users.empty()) {
            action.outcome = "skipped";
            action.detail = Str("复核时发现 %zu 个进程映射", object.users.size());
            ++report.skipped;
            report.actions.push_back(std::move(action));
            continue;
        }
        if (object.registry_alive && fresh.registry_valid) {
            action.outcome = "skipped";
            action.detail = "复核时注册表条目仍在线";
            ++report.skipped;
            report.actions.push_back(std::move(action));
            continue;
        }
        if (fresh.registry_present && !fresh.registry_valid && !force) {
            action.outcome = "skipped";
            action.detail = "复核时注册表不可读";
            ++report.skipped;
            report.actions.push_back(std::move(action));
            continue;
        }
        const std::string path = shm_dir + "/" + entry.name;
        std::string reason;
        if (!GcDeletableFile(path, &reason)) {
            action.outcome = "skipped";
            action.detail = reason;
            ++report.skipped;
            report.actions.push_back(std::move(action));
            continue;
        }
        if (::unlink(path.c_str()) != 0) {
            action.outcome = "failed";
            action.detail = std::strerror(errno);
            ++report.failed;
            report.actions.push_back(std::move(action));
            continue;
        }
        action.outcome = "deleted";
        ++report.deleted;
        report.actions.push_back(std::move(action));
    }

    report.result = "deleted";
    report.exit_code = report.failed > 0 ? kExitIo : kExitOk;
    EmitGcReport(report, json);
    return report.exit_code;
}

// ================================================================ analyze
//
// 分析一份录制文件：帧数、时长、间隔分布、E2E 缺失。
// 帧边界与 CRC 由 recorder.h 的 Player 负责（它遇到损坏就停，不会把垃圾当数据），
// 间隔分位数复用 metrics.h 的直方图（定点分桶、误差 <= 6.25%）。

/// E2E 头识别结果。不依赖 data_id：只验"length 自洽 + CRC 相符"，
/// 因此不需要知道发布者用的是哪个 data_id 也能判断这帧带没带 E2E 保护。
enum class E2eState { kAbsent, kValid, kBadCrc };

E2eState ClassifyE2e(const std::vector<uint8_t>& payload) {
    if (payload.size() < keel::e2e::kHeaderSize) {
        return E2eState::kAbsent;
    }
    const uint16_t declared = keel::e2e::detail::LoadLe16(payload.data() + 10);
    if (static_cast<size_t>(declared) + keel::e2e::kHeaderSize != payload.size()) {
        return E2eState::kAbsent;  // 长度字段对不上：不是 E2E 帧
    }
    const uint32_t stored = keel::e2e::detail::LoadLe32(payload.data());
    const uint32_t actual = keel::e2e::Crc32c(payload.data() + 4, payload.size() - 4);
    return stored == actual ? E2eState::kValid : E2eState::kBadCrc;
}

struct ChannelStat {
    std::string name;
    uint64_t frames = 0;
    uint64_t bytes = 0;
    size_t min_payload = 0;
    size_t max_payload = 0;
    bool have_payload = false;
    uint64_t first_ts = 0;
    uint64_t last_ts = 0;
    uint64_t min_interval = 0;
    uint64_t max_interval = 0;
    bool have_interval = false;
    uint64_t seq_first = 0;
    uint64_t seq_last = 0;
    bool have_seq = false;
    uint64_t seq_gaps = 0;       // 序号跳跃（丢记录）
    uint64_t seq_backwards = 0;  // 序号倒退（乱序/复用文件）
    uint64_t e2e_valid = 0;
    uint64_t e2e_bad = 0;
    uint64_t e2e_absent = 0;
    keel::Histogram intervals;  // 拷贝/移动都被 delete：见下方按指针排序的说明
};

struct GapRecord {
    uint64_t gap_ns = 0;
    std::string channel;
    uint64_t ts_ns = 0;
};

/// 间隔分布的固定分档（人类可读的一屏）。上下界是排序用的，不是统计口径。
struct IntervalBand {
    const char* label;
    uint64_t low_ns;
    uint64_t high_ns;  // 不含；0 表示无上界
};

const IntervalBand kIntervalBands[] = {
    {"< 0.1 ms", 0, 100000ull},
    {"0.1–1 ms", 100000ull, 1000000ull},
    {"1–2 ms", 1000000ull, 2000000ull},
    {"2–5 ms", 2000000ull, 5000000ull},
    {"5–10 ms", 5000000ull, 10000000ull},
    {"10–20 ms", 10000000ull, 20000000ull},
    {"20–50 ms", 20000000ull, 50000000ull},
    {"50–100 ms", 50000000ull, 100000000ull},
    {"0.1–1 s", 100000000ull, 1000000000ull},
    {">= 1 s", 1000000000ull, 0},
};
constexpr size_t kIntervalBandCount = sizeof(kIntervalBands) / sizeof(kIntervalBands[0]);

size_t FindIntervalBand(uint64_t ns) {
    for (size_t i = 0; i < kIntervalBandCount; ++i) {
        if (kIntervalBands[i].high_ns == 0) {
            return i;
        }
        if (ns < kIntervalBands[i].high_ns && ns >= kIntervalBands[i].low_ns) {
            return i;
        }
    }
    return kIntervalBandCount - 1;
}

void AnalyzeUsage() {
    WriteStdout(
        "用法: keel-cli analyze --record <file> [--top <n>] [--json] [--no-color]\n"
        "\n"
        "分析一份录制文件（recorder.h 的 KEELREC v1 格式）：帧数、时长、\n"
        "间隔分布、序号连续性、载荷尺寸、E2E 缺失。\n"
        "\n"
        "  --record <file>   录制文件路径（必填）\n"
        "  --top <n>         列出最大的 n 个帧间隔，默认 5\n"
        "  --json            以 JSON 输出（机器可读，便于接监控）\n"
        "  --no-color        禁用 ANSI 颜色\n"
        "  -h, --help        显示本帮助\n"
        "\n"
        "E2E 判定的口径：载荷长度 >= 12、length 字段自洽、CRC32C 相符 → 带 E2E；\n"
        "不满足就是\"无 E2E 头\"（分不清是裸载荷还是头损坏，两者都有记录）。\n"
        "退出码：0 = 分析完成；4 = 录制损坏/读取中断（已读部分仍统计，JSON 里 complete=false）；\n"
        "        5 = 打不开/读不了文件；2 = 参数错误。\n");
}

int RunAnalyze(const std::vector<std::string>& args) {
    std::string record_path;
    uint64_t top_gaps = 5;
    bool json = false;
    bool help = false;

    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        std::string value;
        std::string error;
        if (arg == "-h" || arg == "--help") {
            help = true;
            continue;
        }
        if (arg == "--json") {
            json = true;
            continue;
        }
        if (arg == "--no-color") {
            (void)::setenv("KEEL_CLI_NO_COLOR", "1", 1);
            continue;
        }
        if (ArgMatches(arg, "--record")) {
            if (!TakeValue(args, &index, arg, "--record", &value, &error)) {
                return UsageError("analyze", error, AnalyzeUsage);
            }
            record_path = value;
            continue;
        }
        if (ArgMatches(arg, "--top")) {
            if (!TakeValue(args, &index, arg, "--top", &value, &error) ||
                !ParseU64(value, &top_gaps) || top_gaps > 100) {
                return UsageError("analyze", "--top 需要 0..100 的整数", AnalyzeUsage);
            }
            continue;
        }
        return UsageError("analyze", "未知参数 \"" + arg + "\"", AnalyzeUsage);
    }
    if (help) {
        AnalyzeUsage();
        return kExitOk;
    }
    if (record_path.empty()) {
        return UsageError("analyze", "缺少必填选项 --record", AnalyzeUsage);
    }

    struct stat file_stat{};
    const bool have_stat = ::stat(record_path.c_str(), &file_stat) == 0;
    const uint64_t file_bytes = have_stat ? static_cast<uint64_t>(file_stat.st_size) : 0;

    std::unique_ptr<keel::Player> player = keel::Player::Open(record_path);
    if (!player) {
        WriteStderr("keel-cli analyze: " + keel::Player::last_open_error() + "\n");
        // 文件本身读不到（不存在/权限/是目录）是 IO(5)；能读但魔数、版本、
        // 文件头不对说明数据损坏(4)。两者靠"现在还能不能读出字节"区分。
        return FileReadable(record_path) ? kExitData : kExitIo;
    }

    std::deque<ChannelStat> channels;
    const auto find_or_add = [&channels](const std::string& name) -> ChannelStat* {
        for (ChannelStat& stat : channels) {
            if (stat.name == name) {
                return &stat;
            }
        }
        channels.emplace_back();
        channels.back().name = name;
        return &channels.back();
    };

    uint64_t total_frames = 0;
    uint64_t total_payload = 0;
    uint64_t global_first = 0;
    uint64_t global_last = 0;
    bool have_global = false;
    uint64_t e2e_valid = 0;
    uint64_t e2e_bad = 0;
    uint64_t e2e_absent = 0;
    uint64_t band_counts[kIntervalBandCount] = {};
    std::vector<GapRecord> largest;

    keel::Record record;
    while (player->Next(&record)) {
        ++total_frames;
        total_payload += record.payload.size();
        if (!have_global) {
            global_first = record.ts_ns;
            have_global = true;
        }
        global_last = record.ts_ns;

        ChannelStat* stat = find_or_add(record.channel);
        ++stat->frames;
        stat->bytes += record.payload.size();
        if (!stat->have_payload) {
            stat->min_payload = record.payload.size();
            stat->max_payload = record.payload.size();
            stat->have_payload = true;
        } else {
            stat->min_payload = std::min(stat->min_payload, record.payload.size());
            stat->max_payload = std::max(stat->max_payload, record.payload.size());
        }
        if (stat->frames == 1) {
            stat->first_ts = record.ts_ns;
        } else {
            // 时间戳不要求单调（recorder.h 明确允许），所以间隔取相邻记录之差，
            // 倒退时记 0 而不是让减法回绕成一个天文数字。
            const uint64_t gap = record.ts_ns >= stat->last_ts ? record.ts_ns - stat->last_ts : 0;
            stat->intervals.Record(gap);
            ++band_counts[FindIntervalBand(gap)];
            if (!stat->have_interval) {
                stat->min_interval = gap;
                stat->max_interval = gap;
                stat->have_interval = true;
            } else {
                stat->min_interval = std::min(stat->min_interval, gap);
                stat->max_interval = std::max(stat->max_interval, gap);
            }
            if (top_gaps > 0) {
                largest.push_back(GapRecord{gap, record.channel, record.ts_ns});
                std::sort(
                    largest.begin(), largest.end(),
                    [](const GapRecord& a, const GapRecord& b) { return a.gap_ns > b.gap_ns; });
                if (largest.size() > static_cast<size_t>(top_gaps)) {
                    largest.resize(static_cast<size_t>(top_gaps));
                }
            }
        }
        stat->last_ts = record.ts_ns;

        if (stat->have_seq && stat->frames > 1) {
            if (record.seq == stat->seq_last) {
                // 同一序号重复：录制文件被追加/复用过，不算丢帧，但值得记
                ++stat->seq_backwards;
            } else if (record.seq > stat->seq_last + 1) {
                stat->seq_gaps += record.seq - stat->seq_last - 1;
            } else if (record.seq < stat->seq_last) {
                ++stat->seq_backwards;
            }
        }
        if (!stat->have_seq) {
            stat->seq_first = record.seq;
            stat->have_seq = true;
        }
        stat->seq_last = record.seq;

        switch (ClassifyE2e(record.payload)) {
            case E2eState::kValid:
                ++stat->e2e_valid;
                ++e2e_valid;
                break;
            case E2eState::kBadCrc:
                ++stat->e2e_bad;
                ++e2e_bad;
                break;
            case E2eState::kAbsent:
                ++stat->e2e_absent;
                ++e2e_absent;
                break;
        }
    }

    const std::string read_error = player->error();
    const bool read_failed = !read_error.empty();

    // ChannelStat 里嵌着 keel::Histogram，而 Histogram 的拷贝/移动构造与赋值都被
    // = delete 掉了。std::sort 需要 MoveAssignable + Swappable（它靠 std::swap
    // 搬元素），所以**不能**直接对元素排序——容器是 deque 也不解决问题（deque
    // 只给随机访问迭代器，不改变元素自身的可移动性）。这里排指针：顺序变了，
    // 元素一个都不搬，Histogram 保持原地。
    //
    // channels 用 deque 是必要的：push_back 不会让已有元素的指针/引用失效，
    // 上面 find_or_add 返回的 ChannelStat* 才一直有效。
    std::vector<const ChannelStat*> order;
    order.reserve(channels.size());
    for (const ChannelStat& stat : channels) {
        order.push_back(&stat);
    }
    std::sort(order.begin(), order.end(),
              [](const ChannelStat* a, const ChannelStat* b) { return a->frames > b->frames; });

    if (json) {
        uint64_t band_total = 0;
        for (size_t i = 0; i < kIntervalBandCount; ++i) {
            band_total += band_counts[i];
        }
        const uint64_t global_duration =
            have_global && global_last >= global_first ? global_last - global_first : 0;

        JsonWriter writer;
        writer.BeginObject();
        writer.Key("schema");
        writer.U64(kJsonSchema);
        writer.Key("version");
        writer.String(kVersion);
        writer.Key("command");
        writer.String("analyze");
        writer.Key("record");
        writer.BeginObject();
        writer.Key("path");
        writer.String(record_path);
        writer.Key("size_bytes");
        writer.U64(file_bytes);
        writer.Key("stat_ok");
        writer.Bool(have_stat);
        writer.Key("complete");
        writer.Bool(!read_failed);
        writer.Key("error");
        if (read_failed) {
            writer.String(read_error);
        } else {
            writer.Null();
        }
        writer.EndObject();

        writer.Key("totals");
        writer.BeginObject();
        writer.Key("frames");
        writer.U64(total_frames);
        writer.Key("channels");
        writer.U64(channels.size());
        writer.Key("payload_bytes");
        writer.U64(total_payload);
        writer.Key("avg_payload_bytes");
        writer.OptionalU64(total_frames > 0, total_frames > 0 ? total_payload / total_frames : 0);
        writer.Key("first_ts_ns");
        writer.OptionalU64(have_global, global_first);
        writer.Key("last_ts_ns");
        writer.OptionalU64(have_global, global_last);
        writer.Key("duration_ns");
        writer.U64(global_duration);
        writer.Key("frame_rate_hz");
        if (global_duration > 0) {
            writer.Double(static_cast<double>(total_frames) /
                          (static_cast<double>(global_duration) / 1e9));
        } else {
            writer.Null();
        }
        writer.EndObject();

        writer.Key("e2e");
        writer.BeginObject();
        writer.Key("valid");
        writer.U64(e2e_valid);
        writer.Key("bad_crc");
        writer.U64(e2e_bad);
        writer.Key("absent");
        writer.U64(e2e_absent);
        writer.EndObject();

        writer.Key("channels");
        writer.BeginArray();
        for (const ChannelStat* stat_entry : order) {
            const ChannelStat& stat = *stat_entry;
            const uint64_t duration =
                stat.last_ts >= stat.first_ts ? stat.last_ts - stat.first_ts : 0;
            writer.BeginObject();
            writer.Key("name");
            writer.String(stat.name);
            writer.Key("frames");
            writer.U64(stat.frames);
            writer.Key("payload_bytes");
            writer.U64(stat.bytes);
            writer.Key("first_ts_ns");
            writer.U64(stat.first_ts);
            writer.Key("last_ts_ns");
            writer.U64(stat.last_ts);
            writer.Key("duration_ns");
            writer.U64(duration);
            writer.Key("payload");
            writer.BeginObject();
            writer.Key("min_bytes");
            writer.OptionalU64(stat.have_payload, stat.min_payload);
            writer.Key("max_bytes");
            writer.OptionalU64(stat.have_payload, stat.max_payload);
            writer.Key("avg_bytes");
            writer.OptionalU64(stat.have_payload, stat.frames == 0 ? 0 : stat.bytes / stat.frames);
            writer.EndObject();
            writer.Key("interval_ns");
            if (stat.have_interval) {
                const keel::Histogram::Snapshot snapshot = stat.intervals.Take();
                writer.BeginObject();
                writer.Key("count");
                writer.U64(stat.frames > 0 ? stat.frames - 1 : 0);
                writer.Key("min");
                writer.U64(stat.min_interval);
                writer.Key("p50");
                writer.U64(snapshot.Quantile(0.50));
                writer.Key("p90");
                writer.U64(snapshot.Quantile(0.90));
                writer.Key("p99");
                writer.U64(snapshot.Quantile(0.99));
                writer.Key("max");
                writer.U64(stat.max_interval);
                writer.EndObject();
            } else {
                writer.Null();
            }
            writer.Key("seq");
            writer.BeginObject();
            writer.Key("first");
            writer.U64(stat.seq_first);
            writer.Key("last");
            writer.U64(stat.seq_last);
            writer.Key("gaps");
            writer.U64(stat.seq_gaps);
            writer.Key("backwards");
            writer.U64(stat.seq_backwards);
            writer.EndObject();
            writer.Key("e2e");
            writer.BeginObject();
            writer.Key("valid");
            writer.U64(stat.e2e_valid);
            writer.Key("bad_crc");
            writer.U64(stat.e2e_bad);
            writer.Key("absent");
            writer.U64(stat.e2e_absent);
            writer.EndObject();
            writer.EndObject();
        }
        writer.EndArray();

        writer.Key("interval_bands");
        writer.BeginArray();
        for (size_t i = 0; i < kIntervalBandCount; ++i) {
            writer.BeginObject();
            writer.Key("label");
            writer.String(kIntervalBands[i].label);
            writer.Key("count");
            writer.U64(band_counts[i]);
            writer.EndObject();
        }
        writer.EndArray();
        writer.Key("interval_count");
        writer.U64(band_total);

        writer.Key("largest_gaps");
        writer.BeginArray();
        for (const GapRecord& gap : largest) {
            writer.BeginObject();
            writer.Key("gap_ns");
            writer.U64(gap.gap_ns);
            writer.Key("channel");
            writer.String(gap.channel);
            writer.Key("ts_ns");
            writer.U64(gap.ts_ns);
            writer.EndObject();
        }
        writer.EndArray();
        writer.EndObject();
        WriteStdout(writer.str() + "\n");

        if (read_failed) {
            WriteStderr("\nkeel-cli analyze: 读取中断：" + read_error + "\n");
            WriteStderr(Str("已统计到 %llu 帧（损坏点之后的内容不可信，未继续读）\n",
                            static_cast<unsigned long long>(total_frames))
                            .c_str());
            return kExitData;
        }
        return kExitOk;
    }

    // ---- 输出
    WriteStdout(Paint(Tone::kAccent, "keel-cli analyze") + " — 录制文件分析\n\n");
    WriteStdout(Str("录制文件: %s\n", record_path.c_str()).c_str());
    WriteStdout(Str("文件大小: %s（%llu 字节）%s\n", FormatBytes(file_bytes).c_str(),
                    static_cast<unsigned long long>(file_bytes), have_stat ? "" : "（stat 失败）")
                    .c_str());
    WriteStdout(Str("帧数: %llu    通道: %zu    平均帧: %s\n",
                    static_cast<unsigned long long>(total_frames), channels.size(),
                    total_frames == 0 ? std::string("n/a").c_str()
                                      : FormatBytes(total_payload / total_frames).c_str())
                    .c_str());
    if (have_global && global_last >= global_first) {
        const uint64_t duration = global_last - global_first;
        WriteStdout(Str("时长: %s（首个 ts %llu ns → 末个 ts %llu ns）\n",
                        FormatNs(duration).c_str(), static_cast<unsigned long long>(global_first),
                        static_cast<unsigned long long>(global_last))
                        .c_str());
        if (duration > 0) {
            WriteStdout(
                Str("平均帧率: %.2f 帧/s（按首末时间戳）\n",
                    static_cast<double>(total_frames) / (static_cast<double>(duration) / 1e9))
                    .c_str());
        }
    } else {
        WriteStdout("时长: 0（没有帧，或时间戳全部相等）\n");
    }

    WriteStdout(Str("\nE2E: %llu 帧带有效 E2E 头（%s），%llu 帧 CRC 不符，%llu 帧无 E2E 头（%s）\n",
                    static_cast<unsigned long long>(e2e_valid),
                    FormatRatio(e2e_valid, total_frames).c_str(),
                    static_cast<unsigned long long>(e2e_bad),
                    static_cast<unsigned long long>(e2e_absent),
                    FormatRatio(e2e_absent, total_frames).c_str())
                    .c_str());
    if (e2e_absent > 0) {
        WriteStdout(
            "  说明: \"无 E2E 头\"表示这帧没有 e2e::Seal 保护（或头已损坏到长度字段都对不上）；\n"
            "        安全相关的通道应该全部带 E2E。\n");
    }

    if (!channels.empty()) {
        WriteStdout("\n每通道：\n");
        WriteStdout(Str("%s %s %s %s %s %s\n", PadRight("通道", 22).c_str(),
                        PadLeft("帧数", 8).c_str(), PadLeft("时长", 10).c_str(),
                        PadRight("间隔 min/p50/p90/p99/max", 40).c_str(),
                        PadRight("载荷 min/avg/max", 22).c_str(), "E2E 有效/不符/缺失")
                        .c_str());
        for (const ChannelStat* stat_entry : order) {
            const ChannelStat& stat = *stat_entry;
            const uint64_t duration =
                stat.last_ts >= stat.first_ts ? stat.last_ts - stat.first_ts : 0;
            std::string interval_text = "n/a";
            if (stat.have_interval) {
                const keel::Histogram::Snapshot snapshot = stat.intervals.Take();
                interval_text = Str("%s/%s/%s/%s/%s", FormatNs(stat.min_interval).c_str(),
                                    FormatNs(snapshot.Quantile(0.50)).c_str(),
                                    FormatNs(snapshot.Quantile(0.90)).c_str(),
                                    FormatNs(snapshot.Quantile(0.99)).c_str(),
                                    FormatNs(stat.max_interval).c_str());
            }
            const std::string payload_text =
                stat.have_payload
                    ? Str("%zu/%s/%zu B", stat.min_payload,
                          FormatBytes(stat.frames == 0 ? 0 : stat.bytes / stat.frames).c_str(),
                          stat.max_payload)
                    : std::string("n/a");
            WriteStdout(
                Str("%s %s %s %s %s %llu/%llu/%llu\n", PadRight(stat.name, 22).c_str(),
                    PadLeft(Str("%llu", static_cast<unsigned long long>(stat.frames)), 8).c_str(),
                    PadLeft(FormatNs(duration), 10).c_str(), PadRight(interval_text, 40).c_str(),
                    PadRight(payload_text, 22).c_str(),
                    static_cast<unsigned long long>(stat.e2e_valid),
                    static_cast<unsigned long long>(stat.e2e_bad),
                    static_cast<unsigned long long>(stat.e2e_absent))
                    .c_str());
            if (stat.seq_gaps > 0 || stat.seq_backwards > 0) {
                WriteStdout(Str("%s 序号: 首 %llu 末 %llu，跳跃 %llu 帧，倒退/重复 %llu 次\n",
                                PadRight("", 22).c_str(),
                                static_cast<unsigned long long>(stat.seq_first),
                                static_cast<unsigned long long>(stat.seq_last),
                                static_cast<unsigned long long>(stat.seq_gaps),
                                static_cast<unsigned long long>(stat.seq_backwards))
                                .c_str());
            }
        }
    }

    // ---- 间隔分布（条形图）
    uint64_t band_max = 0;
    uint64_t band_total = 0;
    for (size_t i = 0; i < kIntervalBandCount; ++i) {
        band_max = std::max(band_max, band_counts[i]);
        band_total += band_counts[i];
    }
    if (band_total > 0) {
        WriteStdout(Str("\n帧间隔分布（同通道相邻帧，共 %llu 个间隔）：\n",
                        static_cast<unsigned long long>(band_total))
                        .c_str());
        for (size_t i = 0; i < kIntervalBandCount; ++i) {
            if (band_counts[i] == 0) {
                continue;
            }
            const size_t length =
                static_cast<size_t>(48.0 * static_cast<double>(band_counts[i]) /
                                    static_cast<double>(band_max == 0 ? 1 : band_max));
            const std::string bar = std::string(std::max<size_t>(length, 1), '#');
            WriteStdout(Str("  %s %s %s\n", PadLeft(kIntervalBands[i].label, 11).c_str(),
                            PadLeft(Str("%llu", static_cast<unsigned long long>(band_counts[i])), 8)
                                .c_str(),
                            Paint(Tone::kAccent, bar).c_str())
                            .c_str());
        }
    }

    if (!largest.empty()) {
        WriteStdout(Str("\n最大的 %zu 个帧间隔：\n", largest.size()).c_str());
        for (const GapRecord& gap : largest) {
            WriteStdout(
                Str("  %s  %s  末尾 ts=%llu ns\n", PadLeft(FormatNs(gap.gap_ns), 10).c_str(),
                    PadRight(gap.channel, 20).c_str(), static_cast<unsigned long long>(gap.ts_ns))
                    .c_str());
        }
    }

    if (read_failed) {
        WriteStderr("\nkeel-cli analyze: 读取中断：" + read_error + "\n");
        WriteStderr(Str("已统计到 %llu 帧（损坏点之后的内容不可信，未继续读）\n",
                        static_cast<unsigned long long>(total_frames))
                        .c_str());
        return kExitData;
    }
    return kExitOk;
}

// ================================================================ graph

void GraphUsage() {
    WriteStdout(
        "用法: keel-cli graph --config <file> [--format dot|mermaid] [--out <file>] "
        "[--show-budget]\n"
        "\n"
        "把部署配置导出成图（DOT 或 mermaid），渲染逻辑与 tools/graph_export.cc 共用。\n"
        "\n"
        "  --config <file>      部署配置路径（必填；.yaml / .yml 走 YAML，其余走行式 DSL）\n"
        "  --format <fmt>       dot（默认）或 mermaid\n"
        "  --out <file>         输出到文件；缺省或 `-` 表示 stdout\n"
        "  --show-budget        组件标签加 util=，通道边加 KB=\n"
        "  -h, --help           显示本帮助\n"
        "\n"
        "声明了非默认安全开关的通道会在通道节点上标出 auth= / integrity=：这两个开关改的是\n"
        "线格式（槽位内的 e2e 头 + tag）与段布局（段尾 CRC 数组），看图的人必须看得见。\n"
        "默认值（auth=none、integrity=off）不标，输出与加这两个键之前逐字节相同。\n"
        "\n"
        "导出前先跑 deploy::Validate：存在 error 级诊断时不导出，返回 3。\n"
        "退出码：0 成功；3 配置不合法（解析/校验）；5 配置读不到或输出写不了；2 参数错误。\n");
}

bool WriteTextOutput(const std::string& text, const std::string& path, std::string* error) {
    if (path.empty() || path == "-") {
        WriteStdout(text);
        (void)std::fflush(stdout);
        return true;
    }
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        *error = "无法打开输出文件 \"" + path + "\"";
        return false;
    }
    const size_t written = std::fwrite(text.data(), 1, text.size(), file);
    const bool ok = written == text.size();
    if (std::fclose(file) != 0) {
        *error = "写入输出文件 \"" + path + "\" 失败";
        return false;
    }
    if (!ok) {
        *error = "写入输出文件 \"" + path + "\" 不完整";
        return false;
    }
    return true;
}

int RunGraph(const std::vector<std::string>& args) {
    std::string config_path;
    std::string format = "dot";
    std::string out_path;
    bool show_budget = false;
    bool help = false;

    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        std::string value;
        std::string error;
        if (arg == "-h" || arg == "--help") {
            help = true;
            continue;
        }
        if (arg == "--show-budget") {
            show_budget = true;
            continue;
        }
        if (ArgMatches(arg, "--config")) {
            if (!TakeValue(args, &index, arg, "--config", &value, &error)) {
                return UsageError("graph", error, GraphUsage);
            }
            config_path = value;
            continue;
        }
        if (ArgMatches(arg, "--format")) {
            if (!TakeValue(args, &index, arg, "--format", &value, &error)) {
                return UsageError("graph", error, GraphUsage);
            }
            format = value;
            continue;
        }
        if (ArgMatches(arg, "--out")) {
            if (!TakeValue(args, &index, arg, "--out", &value, &error)) {
                return UsageError("graph", error, GraphUsage);
            }
            out_path = value;
            continue;
        }
        return UsageError("graph", "未知参数 \"" + arg + "\"", GraphUsage);
    }
    if (help) {
        GraphUsage();
        return kExitOk;
    }
    if (config_path.empty()) {
        return UsageError("graph", "缺少必填选项 --config", GraphUsage);
    }
    for (char& ch : format) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (format != "dot" && format != "mermaid") {
        return UsageError("graph", "--format 只接受 dot 或 mermaid，实际是 \"" + format + "\"",
                          GraphUsage);
    }

    // 格式按后缀自动选（.yaml / .yml → YAML，其余 → 行式 DSL），见 DetectConfigFormat。
    // 读不到文件（IO 5）与内容不合法（3）的分界也收在加载器里，两条命令共用一套语义。
    const LoadedConfig loaded = LoadDeploymentConfig(config_path);
    if (!loaded.ok) {
        if (loaded.io_error) {
            WriteStderr("keel-cli graph: " + loaded.io_message + "\n");
            return kExitIo;
        }
        for (const ConfigDiagnostic& error : loaded.errors) {
            WriteStderr(Str("%s:%d:%d: error: %s\n", config_path.c_str(), error.line, error.column,
                            error.message.c_str()));
        }
        WriteStderr(Str("keel-cli graph: 配置解析失败（%zu 个错误，按%s解析），未导出\n",
                        loaded.errors.size(), ConfigFormatName(loaded.format)));
        return kExitConfig;
    }

    std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(loaded.graph);
    const keel::deploy::ExecutorPlan host_plan =
        keel::deploy::BuildExecutorPlan(loaded.graph, keel::QueryExecutorHost());
    for (const keel::deploy::Diagnostic& diagnostic : host_plan.diagnostics) {
        if (diagnostic.level == keel::deploy::Diagnostic::Level::kError) {
            diagnostics.push_back(diagnostic);
        }
    }
    if (!diagnostics.empty()) {
        WriteStderr(keel::deploy::Format(diagnostics));
    }
    if (keel::deploy::HasError(diagnostics)) {
        WriteStderr("keel-cli graph: 部署图校验失败，未导出\n");
        return kExitConfig;
    }

    const std::string text = format == "dot" ? keel::graph::BuildDot(loaded.graph, show_budget)
                                             : keel::graph::BuildMermaid(loaded.graph, show_budget);
    std::string write_error;
    if (!WriteTextOutput(text, out_path, &write_error)) {
        WriteStderr("keel-cli graph: " + write_error + "\n");
        return kExitIo;
    }
    return kExitOk;
}

// ================================================================ 入口

/// --version：除了 CLI 自己的版本，还必须报**链接进来的库 ABI**。
///
/// 为什么不能只报 CLI 版本：keel-cli 静态链接了 keel_c，运维手里那个二进制到底
/// 是按哪一版 C ABI 编出来的，决定它能不能跟现场已经装好的库/绑定层配套。
/// 头文件里的 KEEL_ABI_VERSION 是"编它时的期望"，keel_abi_version() 是"实际链接
/// 进来的实现"——两者不一致说明头文件与库对不上，这种二进制必须一眼能看出来，
/// 所以这里不只打印，还返回 1（策略性失败）让 CI 能拦。
int PrintVersion() {
    const unsigned linked = static_cast<unsigned>(keel_abi_version());
    const unsigned expected = static_cast<unsigned>(KEEL_ABI_VERSION);
    WriteStdout(std::string(kVersion) + "\n");
    WriteStdout(Str("  ABI: %u（capi.h KEEL_ABI_VERSION=%u，链接库 keel_abi_version()=%u）%s\n",
                    linked, expected, linked, linked == expected ? "一致" : "不一致")
                    .c_str());
    if (linked != expected) {
        WriteStderr(Str("keel-cli: 头文件与链接库的 C ABI 版本不一致（%u vs %u）："
                        "这个二进制可能是用另一版头文件编的，不要拿它判断现场行为\n",
                        expected, linked)
                        .c_str());
        return kExitPolicy;
    }
    return kExitOk;
}

void PrintUsage(std::FILE* out) {
    std::string text;
    text += Paint(Tone::kAccent, kVersion) + " — Keel 运维工具\n\n";
    text +=
        "用法: keel-cli <命令> [选项]\n"
        "\n"
        "命令:\n"
        "  doctor  [--config <file>] [--fix] [--json]\n"
        "                                       机器能力体检 + 部署配置校验 + 预算\n"
        "  top     [--interval <ms>] [--history <n>] [--watch] [--sort <f>]\n"
        "          [--channel <glob>] [--pid <n>] [--json]\n"
        "                                       实时看注册表里的进程/通道与指标，\n"
        "                                       并给最近 N 拍的迟到分位（Ctrl-C 退出）\n"
        "  ls      [--shm-dir <dir>] [--json]   列 /dev/shm 里的 keel 段与信号量，标出孤儿\n"
        "  gc      --dry-run | --yes [--json]   回收真孤儿（唯一会删文件的命令，默认不删）\n"
        "  analyze --record <file> [--json]     分析录制文件：帧数/时长/间隔分布/E2E 缺失\n"
        "  graph   --config <file>              导出部署图（DOT / mermaid）\n"
        "  hz      --channel <name> [--seconds <n>] [--payload <n>] [--depth <n>]\n"
        "                                       调试读者统计发布频率，不占应用读者槽\n"
        "  echo    --channel <name> --once [--payload <n>] [--depth <n>]\n"
        "                                       调试读者打一帧：有长度就打十六进制\n"
        "\n"
        "全局:\n"
        "  -h, --help                       显示本帮助\n"
        "  --version                        显示版本与链接库的 C ABI\n"
        "\n"
        "每条子命令都支持 --help；除 gc 外全部只读（doctor 的探测项会立刻还原）。\n"
        "退出码: 0 成功 / 1 策略性失败（ls --strict、gc 拒绝删除）/ 2 用法错误\n"
        "        3 配置不合法 / 4 数据损坏 / 5 IO 错误\n"
        "\n"
        "示例:\n"
        "  keel-cli doctor --config deploy.conf --fix\n"
        "  keel-cli doctor --config deploy.yaml         # YAML 部署图同样能校验（按后缀自动选）\n"
        "  keel-cli top --sort -seq --channel '*points*'\n"
        "  keel-cli top --interval 500\n"
        "  keel-cli top --history 600 --watch        # 每拍一行分位（p99 = 10 分钟）\n"
        "  keel-cli top --history-input lat.txt --json   # 已知序列离线核对分位口径\n"
        "  keel-cli ls --json --strict\n"
        "  keel-cli gc --dry-run --json --silence 0\n"
        "  keel-cli analyze --record /tmp/run.rec --json\n"
        "  keel-cli graph --config deploy.conf --format dot | dot -Tpng -o graph.png\n";
    WriteStdout(text);
    (void)out;
}

bool TakeNamed(const std::vector<std::string>& args, const char* key, std::string* out) {
    const std::string flag = key;
    const std::string prefix = flag + "=";
    for (size_t i = 0; i < args.size(); ++i) {
        if (args[i] == flag && i + 1 < args.size()) {
            *out = args[i + 1];
            return true;
        }
        if (args[i].compare(0, prefix.size(), prefix) == 0) {
            *out = args[i].substr(prefix.size());
            return true;
        }
    }
    return false;
}

bool HasFlag(const std::vector<std::string>& args, const char* key) {
    for (const std::string& arg : args) {
        if (arg == key) {
            return true;
        }
    }
    return false;
}

bool OpenDebugChannel(const std::string& name, size_t payload, size_t depth, size_t readers,
                      keel::Subscriber* out, std::string* error) {
    keel::ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload;
    opts.depth = depth;
    opts.max_subscribers = readers == 0 ? 1 : readers;
    auto first = keel::Subscriber::OpenDebug(opts, error);
    if (first.has_value()) {
        *out = std::move(*first);
        return true;
    }
    opts.header = true;
    auto second = keel::Subscriber::OpenDebug(opts, error);
    if (second.has_value()) {
        *out = std::move(*second);
        return true;
    }
    return false;
}

bool ResolveDebugLayout(const std::string& channel, const std::vector<std::string>& args,
                        size_t* payload, size_t* depth, size_t* readers, std::string* error) {
    std::string payload_text;
    std::string depth_text;
    const bool have_payload = TakeNamed(args, "--payload", &payload_text);
    const bool have_depth = TakeNamed(args, "--depth", &depth_text);
    if (have_payload) {
        *payload = static_cast<size_t>(std::strtoull(payload_text.c_str(), nullptr, 10));
    }
    if (have_depth) {
        *depth = static_cast<size_t>(std::strtoull(depth_text.c_str(), nullptr, 10));
    }
    if (RegistrySegmentExists()) {
        auto registry = keel::disc::Registry::OpenOrCreate(kRegistryName);
        if (registry != nullptr) {
            if (auto info = registry->Find(channel)) {
                if (!have_payload) {
                    *payload = info->payload_bytes;
                }
                if (!have_depth) {
                    *depth = info->depth;
                }
                *readers = info->max_subscribers;
            }
        }
    }
    if (*payload == 0 || *depth == 0) {
        *error = "打不开通道布局：发现注册表里没有 \"" + channel +
                 "\"，请同时给出 --payload 与 --depth";
        return false;
    }
    return true;
}

int RunHz(const std::vector<std::string>& args) {
    if (HasFlag(args, "-h") || HasFlag(args, "--help")) {
        WriteStdout("用法: keel-cli hz --channel <name> [--seconds <n>] [--payload <n>] [--depth <n>]\n");
        return kExitOk;
    }
    std::string channel;
    if (!TakeNamed(args, "--channel", &channel) || channel.empty()) {
        WriteStderr("keel-cli hz: 需要 --channel <name>\n");
        return kExitUsage;
    }
    std::string seconds_text = "1";
    (void)TakeNamed(args, "--seconds", &seconds_text);
    const double seconds = std::strtod(seconds_text.c_str(), nullptr);
    if (seconds <= 0) {
        WriteStderr("keel-cli hz: --seconds 需要正数\n");
        return kExitUsage;
    }
    size_t payload = 0;
    size_t depth = 0;
    size_t readers = 1;
    std::string error;
    if (!ResolveDebugLayout(channel, args, &payload, &depth, &readers, &error)) {
        WriteStderr("keel-cli hz: " + error + "\n");
        return kExitIo;
    }
    keel::Subscriber subscriber;
    if (!OpenDebugChannel(channel, payload, depth, readers, &subscriber, &error)) {
        WriteStderr("keel-cli hz: " + error + "\n");
        return kExitIo;
    }
    std::vector<uint8_t> buffer(payload);
    uint64_t frames = 0;
    uint64_t last_seq = 0;
    bool have_seq = false;
    const auto start = std::chrono::steady_clock::now();
    const auto deadline = start + std::chrono::duration_cast<std::chrono::steady_clock::duration>(
                                      std::chrono::duration<double>(seconds));
    while (std::chrono::steady_clock::now() < deadline) {
        uint64_t seq = 0;
        size_t n = 0;
        const keel::dp::ReadStatus status =
            subscriber.Read(buffer.data(), buffer.size(), &seq, &n);
        if (status == keel::dp::ReadStatus::kOk && (!have_seq || seq != last_seq)) {
            ++frames;
            last_seq = seq;
            have_seq = true;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    const double elapsed = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    const double hz = elapsed > 0 ? static_cast<double>(frames) / elapsed : 0;
    WriteStdout(Str("channel=%s frames=%llu hz=%.3f\n", channel.c_str(),
                    static_cast<unsigned long long>(frames), hz));
    return kExitOk;
}

int RunEcho(const std::vector<std::string>& args) {
    if (HasFlag(args, "-h") || HasFlag(args, "--help")) {
        WriteStdout("用法: keel-cli echo --channel <name> --once [--payload <n>] [--depth <n>]\n");
        return kExitOk;
    }
    if (!HasFlag(args, "--once")) {
        WriteStderr("keel-cli echo: 需要 --once\n");
        return kExitUsage;
    }
    std::string channel;
    if (!TakeNamed(args, "--channel", &channel) || channel.empty()) {
        WriteStderr("keel-cli echo: 需要 --channel <name>\n");
        return kExitUsage;
    }
    size_t payload = 0;
    size_t depth = 0;
    size_t readers = 1;
    std::string error;
    if (!ResolveDebugLayout(channel, args, &payload, &depth, &readers, &error)) {
        WriteStderr("keel-cli echo: " + error + "\n");
        return kExitIo;
    }
    keel::Subscriber subscriber;
    if (!OpenDebugChannel(channel, payload, depth, readers, &subscriber, &error)) {
        WriteStderr("keel-cli echo: " + error + "\n");
        return kExitIo;
    }
    std::vector<uint8_t> buffer(payload);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < deadline) {
        uint64_t seq = 0;
        size_t n = 0;
        const keel::dp::ReadStatus status =
            subscriber.Read(buffer.data(), buffer.size(), &seq, &n);
        if (status != keel::dp::ReadStatus::kOk) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            continue;
        }
        std::string line = Str("channel=%s seq=%llu bytes=%llu hex=", channel.c_str(),
                               static_cast<unsigned long long>(seq),
                               static_cast<unsigned long long>(n));
        for (size_t i = 0; i < n; ++i) {
            char hex[4];
            std::snprintf(hex, sizeof hex, "%02x", buffer[i]);
            line += hex;
        }
        line += "\n";
        WriteStdout(line);
        return kExitOk;
    }
    WriteStderr("keel-cli echo: 2 秒内没有读到帧\n");
    return kExitIo;
}

}  // namespace

int main(int argc, char** argv) {
    // 管道提前关闭时不要死在 SIGPIPE 上（`top | head` 这种用法是正常的）。
    (void)::signal(SIGPIPE, SIG_IGN);

    if (argc < 2) {
        PrintUsage(stderr);
        return kExitUsage;
    }

    const std::string command = argv[1];
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc > 2 ? argc - 2 : 0));
    for (int index = 2; index < argc; ++index) {
        args.emplace_back(argv[index]);
    }

    if (command == "-h" || command == "--help" || command == "help") {
        PrintUsage(stdout);
        return kExitOk;
    }
    if (command == "--version" || command == "version") {
        return PrintVersion();
    }
    if (command == "doctor") {
        return RunDoctor(args);
    }
    if (command == "top") {
        return RunTop(args);
    }
    if (command == "ls") {
        return RunLs(args);
    }
    if (command == "gc") {
        return RunGc(args);
    }
    if (command == "analyze") {
        return RunAnalyze(args);
    }
    if (command == "graph") {
        return RunGraph(args);
    }
    if (command == "hz") {
        return RunHz(args);
    }
    if (command == "echo") {
        return RunEcho(args);
    }

    WriteStderr("keel-cli: 未知子命令 \"" + command + "\"\n\n");
    PrintUsage(stderr);
    return kExitUsage;
}
