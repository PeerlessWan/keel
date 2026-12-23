// keel-bench runner：多轮测量 + 中位数聚合 + JSON 输出 + 与基线对比。
//
// 与 bench/bench_main.cc 的分工：
//   bench_main  单轮骨架，输出 report.json（含全部 run 明细），给人看。
//   runner      门禁用的统一入口：同一负载跑 --rounds 轮，每轮内部仍用最近秩
//               分位数，跨轮取**中位数**（不是平均值——p99/max 这类尾部指标
//               单轮就可能被一次调度打断拉高一个数量级，均值会被离群值带走），
//               输出 tools/bench_gate.py 能直接比较的 JSON。
//
// 测量口径与 bench/README.md 一致：单进程、1 写者、N 读者、环深 16、latest
// 语义。写者 Publish **之前**取 steady_clock::now() 写进载荷前 8 字节，读者
// ReadLatest 返回 kOk 后立刻取一次 now()，差值即单条 L_vis。
//
// 用法：
//   runner [--out PATH] [--rounds N] [--workloads W1,W3]
//              [--baseline PATH] [--build-label TEXT]
//              [--pin|--no-pin] [--priority none|high|critical]
//
//   --out          输出 JSON 路径，默认 build/bench/current.json
//   --rounds       每个负载的轮数，默认 5；范围 1..25
//   --workloads    逗号分隔的负载名，默认全部（W1,W3,W2）
//   --baseline     额外与该文件逐项对比并打印差异（只打印，不改变退出码；
//                  判定交给 tools/bench_gate.py）
//   --build-label  写进 platform.build 的声明值；默认 "Release -O2"，
//                  换构建参数时必须改写，否则基线数字不可比
//   --pin          写者/读者绑到不同核（默认关，见下方"绑核"一节的实测结论）
//   --priority     写者/读者的线程优先级，默认 high
//
// 退出码：0 正常；1 测量或写文件失败；2 命令行 / 基线文件解析错误。

#include "keel/dp/ring.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <pthread.h>
#include <sched.h>

#include "stats.h"

namespace {

using keel::bench::ComputeLatencyStats;
using keel::bench::LatencyStats;
using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;

constexpr size_t kRingDepth = 16;
constexpr size_t kTimestampBytes = sizeof(uint64_t);
constexpr uint64_t kNsPerSecond = 1000000000ull;
constexpr const char* kConditions = "single-process, in-process ring, latest semantics";
constexpr const char* kDefaultBuildLabel = "Release -O2";
constexpr int kDefaultRounds = 5;
constexpr int kMaxRounds = 25;

struct Workload {
    const char* name;
    size_t payload_bytes;
    uint32_t subscribers;
    uint64_t rate_hz;
    uint64_t duration_s;
};

// 与 bench_main.cc 的定义逐字段一致；顺序即 JSON 输出顺序。
const Workload kWorkloads[] = {
    {"W1", 64, 1, 1000, 10},
    {"W3", 4096, 4, 10000, 5},
    {"W2", 1048576, 1, 10, 5},
};

// ---------------------------------------------------------------- 平台信息

std::string TrimAscii(const std::string& text) {
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return std::string();
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

std::string ArchLabel() {
#if defined(__aarch64__)
    return std::string("aarch64");
#elif defined(__x86_64__) || defined(_M_X64)
    return std::string("x86_64");
#elif defined(__arm__)
    return std::string("arm");
#else
    return std::string("unknown-arch");
#endif
}

// CPU 品牌串。x86 走 CPUID 0x8000_0002..4；Linux/ARM 没有品牌字符串，内核把
// 板级型号放在 /proc/device-tree/model（NUL 结尾），x86 的 Linux 则在
// /proc/cpuinfo 的 "model name"。两条都试不到就回报架构名——宁可写 "unknown
// (aarch64)" 也不编造型号，因为基线里这一格是用来判断"换了机器"的。
//
// 注意：aarch64 上用户态看不到 MIDR_EL1，同一颗 SoC 的 A55 与 A76 集群在
// 这里显示为同一个型号串。基准结果里"大核还是小核"的差异只能在
// conditions/affinity 里说明，型号串本身分辨不出来。
std::string CpuBrand() {
#if defined(__linux__)
    {
        std::ifstream model("/proc/device-tree/model", std::ios::binary);
        if (model) {
            std::string text((std::istreambuf_iterator<char>(model)),
                             std::istreambuf_iterator<char>());
            const size_t nul = text.find('\0');
            if (nul != std::string::npos)
                text.resize(nul);
            text = TrimAscii(text);
            if (!text.empty())
                return text;
        }
    }
    {
        std::ifstream info("/proc/cpuinfo", std::ios::binary);
        std::string line;
        while (std::getline(info, line)) {
            const size_t colon = line.find(':');
            if (colon == std::string::npos)
                continue;
            const std::string key = TrimAscii(line.substr(0, colon));
            // 不用 "Model"：ARM 的 /proc/cpuinfo 里它是 "0"，会把型号串变成 "0"。
            if (key != "model name" && key != "Hardware")
                continue;
            const std::string value = TrimAscii(line.substr(colon + 1));
            if (!value.empty())
                return value;
        }
    }
    return "unknown (" + ArchLabel() + ")";
#else
    return std::string("unknown");
#endif
}

std::string OperatingSystem() {
#if defined(__linux__)
    return std::string("Linux");
#elif defined(__APPLE__)
    return std::string("macOS");
#else
    return std::string("unknown");
#endif
}

std::string CompilerLabel() {
#if defined(__clang__)
    return std::string("clang ") + __clang_version__ + " (" + ArchLabel() + ")";
#elif defined(__GNUC__)
    return "gcc " + std::to_string(__GNUC__) + "." + std::to_string(__GNUC_MINOR__) + " (" +
           ArchLabel() + ")";
#else
    return std::string("unknown");
#endif
}

// UTC ISO-8601。用可重入的 gmtime_r（裸 gmtime 返回共享静态缓冲，不线程安全）。
std::string UtcTimestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm parts{};
    if (gmtime_r(&now, &parts) == nullptr)
        return std::string("unknown");
    char buffer[32] = {};
    const size_t written = std::strftime(buffer, sizeof(buffer), "%Y-%m-%dT%H:%M:%SZ", &parts);
    return written == 0 ? std::string("unknown") : std::string(buffer);
}

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// 1 kHz / 10 kHz 的周期不能用 sleep 对齐（nanosleep 即使走 hrtimer 也要多一次
// 系统调用和一次唤醒，唤醒延迟由调度器与 C-state 决定）；这里用忙等
// 换取确定的发布时刻（与 bench_main.cc 同策略）。忙等会发生优先级反转式的
// 抢占：发布线程被换下核时，本帧延迟直接反映调度器的行为，而不是机制。
void BusyWaitUntil(std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
    }
}

void WriteTimestamp(std::vector<std::byte>& payload, uint64_t timestamp_ns) {
    std::memcpy(payload.data(), &timestamp_ns, kTimestampBytes);
}

uint64_t ReadTimestamp(const std::vector<std::byte>& payload) {
    uint64_t timestamp_ns = 0;
    std::memcpy(&timestamp_ns, payload.data(), kTimestampBytes);
    return timestamp_ns;
}

// ------------------------------------------------------- 线程优先级与绑核

// 调度优先级。写者和读者都是忙等线程，p99 尾部主要来自"读者被后台的普通优先级
// 线程挤下核"。
//
// **Linux 上这段是空操作**：把线程抬到 SCHED_FIFO 需要 CAP_SYS_NICE，而测试机
// 没有 sudo（本项目的测试机也不允许改调度策略）。--priority 仍然被接受、仍然
// 写进 JSON 的 platform.priority，但不会改变任何东西；看到 high/critical 时不要
// 以为线程真的被提权了。默认 none，与 bench_main.cc 的调度条件一致。
//
enum class Priority {
    kNone,
    kHigh,
    kCritical,
};

const char* PriorityName(Priority priority) {
    switch (priority) {
        case Priority::kHigh:
            return "high";
        case Priority::kCritical:
            return "critical";
        case Priority::kNone:
            break;
    }
    return "none";
}

void ApplyThreadPriority(Priority priority) {
    (void)priority;
}

// 绑核（默认关）。约定：写者 0 号核、读者 2..N+1 号核——跳过 1 号（0 号的
// SMT 兄弟），避免写者与读者共享物理核；核数不够就整体放弃，绝不把读者绑到
// 写者的核上。
//
// 为什么默认关（2026-12-15 在三台 Linux 真机上重测，数字见 bench/GATE.md §5.3）：
//   x86_64 16 vCPU   W1 p99 484 -> 561 ns，W2 p50 141.7 -> 151.2 µs；
//   RK3588 4×A55+4×A76  W2 p50 186 -> 399 µs —— cpu0 是小核，写者被绑到了小核；
//   Jetson 14 核（load 19）W3 p99 1.46 -> 12.4 µs —— 钉住的读者被别的进程挤住。
// 固定的核上照样有别人的负载，读者还失去了调度器的迁移能力。只有在独占核的
// CI runner 上它才有意义，所以做成显式开关。
constexpr unsigned kWriterCore = 0;
constexpr unsigned kFirstReaderCore = 2;

bool PinCurrentThread(unsigned core) {
    if (core >= 64)
        return false;
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(static_cast<int>(core), &set);
    return ::pthread_setaffinity_np(::pthread_self(), sizeof(set), &set) == 0;
}

bool AffinitySupported(const Workload& workload) {
    const unsigned cores = std::thread::hardware_concurrency();
    return cores >= workload.subscribers + kFirstReaderCore + 1;
}

std::string AffinityNote(bool requested, const Workload& workload) {
    if (!requested)
        return "none (scheduler may migrate writer/reader)";
    if (!AffinitySupported(workload))
        return "none (not enough cores to keep writer and readers apart)";
    if (workload.subscribers == 1)
        return "writer cpu0, reader cpu2";
    return "writer cpu0, readers cpu2..cpu" +
           std::to_string(kFirstReaderCore + workload.subscribers - 1);
}

// 一次测量的环境控制。绑核与提优先级都只影响"线程被谁挤走"，不改测量口径。
// 默认两者都关——Linux 真机实测（bench/GATE.md §5.3）绑核在三台机器上都是负
// 优化，而提优先级在 Linux 上根本没有实现；默认保持和 bench_main.cc 相同的
// 调度条件，噪声最小。
struct RunConfig {
    bool pin = false;
    Priority priority = Priority::kNone;
};

// ---------------------------------------------------------------- 极简 JSON

// 只为读回本 runner 写出的 baseline 服务，不是通用 JSON 库：支持对象 / 数组 /
// 字符串 / 数字 / true / false / null。数字按十进制手工累加——不调 strtod，
// 它对 locale 敏感，而这里用到的字段全是整数。
struct JsonValue {
    enum class Type { kNull, kBool, kNumber, kString, kArray, kObject };

    Type type = Type::kNull;
    bool boolean = false;
    double number = 0.0;
    std::string text;
    std::vector<JsonValue> items;
    std::vector<std::pair<std::string, JsonValue>> members;

    const JsonValue* Find(const std::string& key) const {
        if (type != Type::kObject)
            return nullptr;
        for (const std::pair<std::string, JsonValue>& member : members) {
            if (member.first == key)
                return &member.second;
        }
        return nullptr;
    }

    // 非负整数取值。拒绝小数、负数、NaN 和超出 uint64 的值，避免静默截断。
    bool AsU64(uint64_t* out) const {
        if (type != Type::kNumber || out == nullptr)
            return false;
        if (!(number >= 0.0) || !(number <= 1.0e19))
            return false;
        if (number != static_cast<double>(static_cast<uint64_t>(number)))
            return false;
        *out = static_cast<uint64_t>(number);
        return true;
    }
};

class JsonParser {
public:
    explicit JsonParser(const std::string& text) : text_(text) {}

    bool ParseDocument(JsonValue* out, std::string* error) {
        SkipSpace();
        if (!ParseValue(out, 0)) {
            *error = error_;
            return false;
        }
        SkipSpace();
        if (pos_ != text_.size()) {
            *error = "trailing characters at offset " + std::to_string(pos_);
            return false;
        }
        return true;
    }

private:
    static constexpr int kMaxDepth = 32;

    bool Fail(const std::string& message) {
        if (error_.empty())
            error_ = message + " at offset " + std::to_string(pos_);
        return false;
    }

    bool AtEnd() const { return pos_ >= text_.size(); }

    char Peek() const { return AtEnd() ? '\0' : text_[pos_]; }

    void SkipSpace() {
        while (!AtEnd()) {
            const char c = text_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r')
                break;
            ++pos_;
        }
    }

    bool Expect(char expected) {
        if (Peek() != expected)
            return Fail(std::string("expected '") + expected + "'");
        ++pos_;
        return true;
    }

    bool ParseValue(JsonValue* out, int depth) {
        if (depth > kMaxDepth)
            return Fail("nesting too deep");
        SkipSpace();
        const char c = Peek();
        if (c == '{')
            return ParseObject(out, depth);
        if (c == '[')
            return ParseArray(out, depth);
        if (c == '"') {
            out->type = JsonValue::Type::kString;
            return ParseString(&out->text);
        }
        if (c == 't' || c == 'f' || c == 'n')
            return ParseLiteral(out);
        return ParseNumber(out);
    }

    bool ParseObject(JsonValue* out, int depth) {
        out->type = JsonValue::Type::kObject;
        if (!Expect('{'))
            return false;
        SkipSpace();
        if (Peek() == '}') {
            ++pos_;
            return true;
        }
        while (true) {
            SkipSpace();
            std::string key;
            if (!ParseString(&key))
                return false;
            SkipSpace();
            if (!Expect(':'))
                return false;
            JsonValue value;
            if (!ParseValue(&value, depth + 1))
                return false;
            out->members.emplace_back(std::move(key), std::move(value));
            SkipSpace();
            if (Peek() == ',') {
                ++pos_;
                continue;
            }
            return Expect('}');
        }
    }

    bool ParseArray(JsonValue* out, int depth) {
        out->type = JsonValue::Type::kArray;
        if (!Expect('['))
            return false;
        SkipSpace();
        if (Peek() == ']') {
            ++pos_;
            return true;
        }
        while (true) {
            JsonValue value;
            if (!ParseValue(&value, depth + 1))
                return false;
            out->items.push_back(std::move(value));
            SkipSpace();
            if (Peek() == ',') {
                ++pos_;
                continue;
            }
            return Expect(']');
        }
    }

    static int HexDigit(char c) {
        if (c >= '0' && c <= '9')
            return c - '0';
        if (c >= 'a' && c <= 'f')
            return c - 'a' + 10;
        if (c >= 'A' && c <= 'F')
            return c - 'A' + 10;
        return -1;
    }

    static void AppendUtf8(uint32_t code_point, std::string* out) {
        if (code_point < 0x80) {
            out->push_back(static_cast<char>(code_point));
        } else if (code_point < 0x800) {
            out->push_back(static_cast<char>(0xC0u | (code_point >> 6)));
            out->push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
        } else if (code_point < 0x10000) {
            out->push_back(static_cast<char>(0xE0u | (code_point >> 12)));
            out->push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
            out->push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
        } else {
            out->push_back(static_cast<char>(0xF0u | (code_point >> 18)));
            out->push_back(static_cast<char>(0x80u | ((code_point >> 12) & 0x3Fu)));
            out->push_back(static_cast<char>(0x80u | ((code_point >> 6) & 0x3Fu)));
            out->push_back(static_cast<char>(0x80u | (code_point & 0x3Fu)));
        }
    }

    bool ParseHex4(uint32_t* out) {
        uint32_t value = 0;
        for (int i = 0; i < 4; ++i) {
            if (AtEnd())
                return Fail("truncated \\u escape");
            const int digit = HexDigit(text_[pos_]);
            if (digit < 0)
                return Fail("bad hex digit in \\u escape");
            value = value * 16u + static_cast<uint32_t>(digit);
            ++pos_;
        }
        *out = value;
        return true;
    }

    bool ParseString(std::string* out) {
        out->clear();
        if (!Expect('"'))
            return false;
        while (true) {
            if (AtEnd())
                return Fail("unterminated string");
            const char c = text_[pos_++];
            if (c == '"')
                return true;
            if (c != '\\') {
                out->push_back(c);
                continue;
            }
            if (AtEnd())
                return Fail("unterminated escape");
            const char escape = text_[pos_++];
            switch (escape) {
                case '"':
                    out->push_back('"');
                    break;
                case '\\':
                    out->push_back('\\');
                    break;
                case '/':
                    out->push_back('/');
                    break;
                case 'b':
                    out->push_back('\b');
                    break;
                case 'f':
                    out->push_back('\f');
                    break;
                case 'n':
                    out->push_back('\n');
                    break;
                case 'r':
                    out->push_back('\r');
                    break;
                case 't':
                    out->push_back('\t');
                    break;
                case 'u': {
                    uint32_t code_point = 0;
                    if (!ParseHex4(&code_point))
                        return false;
                    // 代理对：高代理后必须紧跟 \uDC00..\uDFFF，否则按 U+FFFD 处理。
                    if (code_point >= 0xD800u && code_point <= 0xDBFFu) {
                        uint32_t low = 0;
                        if (!AtEnd() && text_[pos_] == '\\' && pos_ + 1 < text_.size() &&
                            text_[pos_ + 1] == 'u') {
                            pos_ += 2;
                            if (!ParseHex4(&low))
                                return false;
                            if (low >= 0xDC00u && low <= 0xDFFFu) {
                                code_point =
                                    0x10000u + ((code_point - 0xD800u) << 10) + (low - 0xDC00u);
                            } else {
                                code_point = 0xFFFDu;
                            }
                        } else {
                            code_point = 0xFFFDu;
                        }
                    } else if (code_point >= 0xDC00u && code_point <= 0xDFFFu) {
                        code_point = 0xFFFDu;
                    }
                    AppendUtf8(code_point, out);
                    break;
                }
                default:
                    return Fail("unknown escape");
            }
        }
    }

    bool ParseLiteral(JsonValue* out) {
        if (text_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out->type = JsonValue::Type::kBool;
            out->boolean = true;
            return true;
        }
        if (text_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out->type = JsonValue::Type::kBool;
            out->boolean = false;
            return true;
        }
        if (text_.compare(pos_, 4, "null") == 0) {
            pos_ += 4;
            out->type = JsonValue::Type::kNull;
            return true;
        }
        return Fail("unexpected literal");
    }

    bool ParseNumber(JsonValue* out) {
        bool negative = false;
        if (Peek() == '-') {
            negative = true;
            ++pos_;
        }
        bool has_digits = false;
        double value = 0.0;
        while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
            value = value * 10.0 + static_cast<double>(text_[pos_] - '0');
            has_digits = true;
            ++pos_;
        }
        if (!has_digits)
            return Fail("expected a number");
        if (Peek() == '.') {
            ++pos_;
            double scale = 0.1;
            bool fraction_digits = false;
            while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                value += static_cast<double>(text_[pos_] - '0') * scale;
                scale *= 0.1;
                fraction_digits = true;
                ++pos_;
            }
            if (!fraction_digits)
                return Fail("expected digits after '.'");
        }
        if (Peek() == 'e' || Peek() == 'E') {
            ++pos_;
            bool exponent_negative = false;
            if (Peek() == '+' || Peek() == '-') {
                exponent_negative = Peek() == '-';
                ++pos_;
            }
            bool exponent_digits = false;
            int exponent = 0;
            while (!AtEnd() && text_[pos_] >= '0' && text_[pos_] <= '9') {
                if (exponent < 400)
                    exponent = exponent * 10 + (text_[pos_] - '0');
                exponent_digits = true;
                ++pos_;
            }
            if (!exponent_digits)
                return Fail("expected exponent digits");
            for (int i = 0; i < exponent && i < 400; ++i)
                value = exponent_negative ? value / 10.0 : value * 10.0;
        }
        out->type = JsonValue::Type::kNumber;
        out->number = negative ? -value : value;
        return true;
    }

    const std::string& text_;
    size_t pos_ = 0;
    std::string error_;
};

bool LoadJson(const std::filesystem::path& path, JsonValue* out, std::string* error) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        *error = "cannot open file";
        return false;
    }
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (!in.good() && !in.eof()) {
        *error = "read error";
        return false;
    }
    JsonParser parser(text);
    return parser.ParseDocument(out, error);
}

// ---------------------------------------------------------------- 单轮测量

struct ReaderResult {
    std::vector<uint64_t> samples;
    // 成功读取的时刻（与 samples 一一对应）。抖动只能在单个读者自己的时间轴
    // 上算相邻间隔，所以这里必须保留原始接收时刻，不能只留差值。
    std::vector<uint64_t> recv_ns;
    uint64_t empty = 0;
    uint64_t torn = 0;
    uint64_t too_small = 0;
    uint64_t clock_errors = 0;
};

struct RoundOutcome {
    LatencyStats latency;
    // 投递间隔抖动：|相邻两次投递间隔 - 标称周期|。catalog 的 M-JIT-01 用的是
    // p99.9，所以这里按同一口径计算并保留 p50/p99/p99.9/max 供判读。
    LatencyStats jitter;
    uint64_t samples = 0;
    uint64_t jitter_samples = 0;
    uint64_t published = 0;
    uint64_t dropped = 0;
    uint64_t empty = 0;
    uint64_t torn = 0;
    uint64_t too_small = 0;
    uint64_t clock_errors = 0;
    double elapsed_s = 0.0;
    double measured_rate_hz = 0.0;
};

bool RunRound(const Workload& workload, const RunConfig& config, RoundOutcome* out) {
    const uint64_t total_frames = workload.rate_hz * workload.duration_s;
    const uint64_t period_ns = kNsPerSecond / workload.rate_hz;

    const bool pinning = config.pin && AffinitySupported(workload);
    if (config.pin && !pinning) {
        std::fprintf(stderr, "[%s] affinity disabled: need at least %u logical cores, have %u\n",
                     workload.name, workload.subscribers + kFirstReaderCore + 1,
                     std::thread::hardware_concurrency());
    }

    Ring ring(kRingDepth, workload.payload_bytes, workload.subscribers);

    // 预热：填满所有槽并触碰全部载荷页，避免首次 1 MB memcpy 的缺页开销落进
    // 测量窗口。此阶段还没有读者，读取游标在 AttachReader 时对齐到最新序号。
    std::vector<std::byte> payload(workload.payload_bytes, std::byte{0x5a});
    for (size_t i = 0; i < kRingDepth; ++i) {
        WriteTimestamp(payload, NowNs());
        const PublishStatus status =
            ring.Publish(payload.data(), payload.size(), Overwrite::kAllow);
        if (status != PublishStatus::kOk) {
            std::fprintf(stderr, "[%s] warm-up publish failed (status=%d)\n", workload.name,
                         static_cast<int>(status));
            return false;
        }
    }

    std::vector<uint32_t> reader_ids;
    reader_ids.reserve(workload.subscribers);
    for (uint32_t i = 0; i < workload.subscribers; ++i) {
        const std::optional<uint32_t> id = ring.AttachReader();
        if (!id.has_value()) {
            std::fprintf(stderr, "[%s] AttachReader failed\n", workload.name);
            return false;
        }
        reader_ids.push_back(*id);
    }

    std::vector<ReaderResult> reader_results(workload.subscribers);
    std::atomic<uint32_t> ready{0};
    std::atomic<uint32_t> running{0};
    std::atomic<uint32_t> polling{0};
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};

    const auto reader_body = [&](uint32_t index) {
        ReaderResult& local = reader_results[index];
        local.samples.reserve(static_cast<size_t>(total_frames) + 16);
        local.recv_ns.reserve(static_cast<size_t>(total_frames) + 16);
        std::vector<std::byte> buffer(workload.payload_bytes, std::byte{0});

        ApplyThreadPriority(config.priority);
        if (pinning)
            PinCurrentThread(kFirstReaderCore + index);

        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        running.fetch_add(1, std::memory_order_release);

        // 先做一次空轮询，向主线程确认已进入读循环（此时写者尚未开始，读不到
        // 数据），避免测量窗口的第一帧落在读者启动的空档里。
        ring.ReadLatest(reader_ids[index], buffer.data(), buffer.size(), nullptr);
        ring.Touch(reader_ids[index]);
        polling.fetch_add(1, std::memory_order_release);

        while (!stop.load(std::memory_order_relaxed)) {
            const ReadStatus status =
                ring.ReadLatest(reader_ids[index], buffer.data(), buffer.size(), nullptr);
            if (status == ReadStatus::kOk) {
                const uint64_t read_ns = NowNs();
                const uint64_t publish_ns = ReadTimestamp(buffer);
                if (read_ns >= publish_ns) {
                    local.samples.push_back(read_ns - publish_ns);
                    local.recv_ns.push_back(read_ns);
                } else {
                    ++local.clock_errors;
                }
            } else if (status == ReadStatus::kEmpty) {
                ++local.empty;
            } else if (status == ReadStatus::kTorn) {
                ++local.torn;
            } else {
                ++local.too_small;
            }
            ring.Touch(reader_ids[index]);
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(workload.subscribers);
    for (uint32_t i = 0; i < workload.subscribers; ++i) {
        threads.emplace_back(reader_body, i);
    }

    while (ready.load(std::memory_order_acquire) < workload.subscribers) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    while (running.load(std::memory_order_acquire) < workload.subscribers) {
        std::this_thread::yield();
    }
    while (polling.load(std::memory_order_acquire) < workload.subscribers) {
        std::this_thread::yield();
    }

    ApplyThreadPriority(config.priority);
    if (pinning && !PinCurrentThread(kWriterCore))
        std::fprintf(stderr, "[%s] writer affinity failed, running unpinned\n", workload.name);

    const auto start = std::chrono::steady_clock::now();
    for (uint64_t frame = 0; frame < total_frames; ++frame) {
        const int64_t offset_ns = static_cast<int64_t>(frame * period_ns);
        BusyWaitUntil(start + std::chrono::nanoseconds(offset_ns));

        WriteTimestamp(payload, NowNs());
        const PublishStatus status =
            ring.Publish(payload.data(), payload.size(), Overwrite::kAllow);
        if (status == PublishStatus::kOk) {
            ++out->published;
        } else {
            ++out->dropped;
        }
    }

    BusyWaitUntil(start + std::chrono::seconds(static_cast<int64_t>(workload.duration_s)));
    const auto end = std::chrono::steady_clock::now();
    out->elapsed_s = std::chrono::duration<double>(end - start).count();

    // 留出排空时间，确保最后一帧也被读者取走；这段不计入 elapsed_s。
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }

    size_t total_samples = 0;
    for (const ReaderResult& local : reader_results) {
        total_samples += local.samples.size();
    }

    std::vector<uint64_t> all_samples;
    all_samples.reserve(total_samples);
    for (const ReaderResult& local : reader_results) {
        out->empty += local.empty;
        out->torn += local.torn;
        out->too_small += local.too_small;
        out->clock_errors += local.clock_errors;
        all_samples.insert(all_samples.end(), local.samples.begin(), local.samples.end());
    }
    out->samples = static_cast<uint64_t>(all_samples.size());
    out->latency = ComputeLatencyStats(&all_samples);

    // 抖动：每个读者各自算相邻两帧的接收间隔，与标称周期 1/rate 相减取绝对值。
    // 只保留成功读取的时刻（clock_errors 的帧不进 recv_ns），否则一条坏时间戳
    // 会同时污染两个相邻间隔。跨读者交错时间戳会造出根本不存在的"间隔"，
    // 所以这里按读者逐个算完再合并。
    std::vector<uint64_t> jitter_samples;
    for (const ReaderResult& local : reader_results) {
        if (local.recv_ns.size() < 2)
            continue;
        jitter_samples.reserve(jitter_samples.size() + local.recv_ns.size() - 1);
        for (size_t i = 1; i < local.recv_ns.size(); ++i) {
            const uint64_t gap = local.recv_ns[i] - local.recv_ns[i - 1];
            jitter_samples.push_back(gap > period_ns ? gap - period_ns : period_ns - gap);
        }
    }
    out->jitter = ComputeLatencyStats(&jitter_samples);
    out->jitter_samples = static_cast<uint64_t>(jitter_samples.size());

    if (out->elapsed_s > 0.0)
        out->measured_rate_hz = static_cast<double>(out->published) / out->elapsed_s;
    return true;
}

// ---------------------------------------------------------------- 跨轮聚合

// 中位数：奇数个取中间；偶数个取中间两个的平均（四舍五入到整数纳秒）。
// 不用平均值——尾部指标单轮离群（一次 OS 调度）会把均值整体带偏。
uint64_t Median(std::vector<uint64_t> values) {
    if (values.empty())
        return 0;
    std::sort(values.begin(), values.end());
    const size_t count = values.size();
    if (count % 2 == 1)
        return values[count / 2];
    const uint64_t low = values[count / 2 - 1];
    const uint64_t high = values[count / 2];
    return low + (high - low) / 2 + ((high - low) % 2);
}

struct WorkloadSummary {
    Workload workload;
    std::vector<RoundOutcome> rounds;
    uint64_t p50_ns = 0;
    uint64_t p90_ns = 0;
    uint64_t p99_ns = 0;
    uint64_t p999_ns = 0;
    uint64_t max_ns = 0;
    uint64_t jitter_p50_ns = 0;
    uint64_t jitter_p99_ns = 0;
    uint64_t jitter_p999_ns = 0;
    uint64_t jitter_max_ns = 0;
    uint64_t samples_per_round = 0;
    uint64_t jitter_samples_per_round = 0;
    uint64_t samples_total = 0;
    uint64_t torn = 0;
    uint64_t published_total = 0;
    uint64_t dropped_total = 0;
    bool pinned = false;
    std::string affinity;
    double elapsed_median_s = 0.0;
};

WorkloadSummary Summarize(const Workload& workload, const RunConfig& config,
                          const std::vector<RoundOutcome>& rounds) {
    WorkloadSummary summary;
    summary.workload = workload;
    summary.rounds = rounds;
    summary.pinned = config.pin && AffinitySupported(workload);
    summary.affinity = AffinityNote(config.pin, workload);

    std::vector<uint64_t> p50;
    std::vector<uint64_t> p90;
    std::vector<uint64_t> p99;
    std::vector<uint64_t> p999;
    std::vector<uint64_t> max;
    std::vector<uint64_t> jitter_p50;
    std::vector<uint64_t> jitter_p99;
    std::vector<uint64_t> jitter_p999;
    std::vector<uint64_t> jitter_max;
    std::vector<uint64_t> jitter_count;
    std::vector<uint64_t> samples;
    std::vector<uint64_t> elapsed_us;
    p50.reserve(rounds.size());
    p90.reserve(rounds.size());
    p99.reserve(rounds.size());
    p999.reserve(rounds.size());
    max.reserve(rounds.size());
    jitter_p50.reserve(rounds.size());
    jitter_p99.reserve(rounds.size());
    jitter_p999.reserve(rounds.size());
    jitter_max.reserve(rounds.size());
    jitter_count.reserve(rounds.size());
    samples.reserve(rounds.size());
    elapsed_us.reserve(rounds.size());

    for (const RoundOutcome& round : rounds) {
        p50.push_back(round.latency.p50);
        p90.push_back(round.latency.p90);
        p99.push_back(round.latency.p99);
        p999.push_back(round.latency.p999);
        max.push_back(round.latency.max);
        jitter_p50.push_back(round.jitter.p50);
        jitter_p99.push_back(round.jitter.p99);
        jitter_p999.push_back(round.jitter.p999);
        jitter_max.push_back(round.jitter.max);
        jitter_count.push_back(round.jitter_samples);
        samples.push_back(round.samples);
        elapsed_us.push_back(static_cast<uint64_t>(round.elapsed_s * 1.0e6 + 0.5));
        summary.samples_total += round.samples;
        summary.torn += round.torn;
        summary.published_total += round.published;
        summary.dropped_total += round.dropped;
    }

    summary.p50_ns = Median(p50);
    summary.p90_ns = Median(p90);
    summary.p99_ns = Median(p99);
    summary.p999_ns = Median(p999);
    summary.max_ns = Median(max);
    summary.jitter_p50_ns = Median(jitter_p50);
    summary.jitter_p99_ns = Median(jitter_p99);
    summary.jitter_p999_ns = Median(jitter_p999);
    summary.jitter_max_ns = Median(jitter_max);
    summary.samples_per_round = Median(samples);
    summary.jitter_samples_per_round = Median(jitter_count);
    summary.elapsed_median_s = static_cast<double>(Median(elapsed_us)) / 1.0e6;
    return summary;
}

// 跨轮极差：判断这次结果是不是噪声，比单个中位数更有说服力。
struct Spread {
    uint64_t p50_min = 0;
    uint64_t p50_max = 0;
    uint64_t p99_min = 0;
    uint64_t p99_max = 0;
    uint64_t max_min = 0;
    uint64_t max_max = 0;
    uint64_t jitter_p999_min = 0;
    uint64_t jitter_p999_max = 0;
};

Spread ComputeSpread(const std::vector<RoundOutcome>& rounds) {
    Spread spread;
    bool first = true;
    for (const RoundOutcome& round : rounds) {
        if (first) {
            spread.p50_min = round.latency.p50;
            spread.p50_max = round.latency.p50;
            spread.p99_min = round.latency.p99;
            spread.p99_max = round.latency.p99;
            spread.max_min = round.latency.max;
            spread.max_max = round.latency.max;
            spread.jitter_p999_min = round.jitter.p999;
            spread.jitter_p999_max = round.jitter.p999;
            first = false;
            continue;
        }
        spread.p50_min = std::min(spread.p50_min, round.latency.p50);
        spread.p50_max = std::max(spread.p50_max, round.latency.p50);
        spread.p99_min = std::min(spread.p99_min, round.latency.p99);
        spread.p99_max = std::max(spread.p99_max, round.latency.p99);
        spread.max_min = std::min(spread.max_min, round.latency.max);
        spread.max_max = std::max(spread.max_max, round.latency.max);
        spread.jitter_p999_min = std::min(spread.jitter_p999_min, round.jitter.p999);
        spread.jitter_p999_max = std::max(spread.jitter_p999_max, round.jitter.p999);
    }
    return spread;
}

// ---------------------------------------------------------------- 命令行

struct Options {
    std::string out_path = "build/bench/current.json";
    std::string baseline_path;
    std::string workload_names = "W1,W3,W2";
    std::string build_label = kDefaultBuildLabel;
    int rounds = kDefaultRounds;
    RunConfig config;
    bool help = false;
};

void PrintUsage(std::FILE* stream) {
    std::fprintf(stream,
                 "usage: runner [--out PATH] [--rounds N] [--workloads W1,W3]\n"
                 "              [--baseline PATH] [--build-label TEXT]\n"
                 "              [--pin|--no-pin] [--priority none|high|critical]\n"
                 "\n"
                 "  --out PATH         output JSON (default build/bench/current.json)\n"
                 "  --rounds N         rounds per workload (default 5, 1..%d)\n"
                 "  --workloads LIST   comma separated subset of W1,W3,W2\n"
                 "  --baseline PATH    also print a per-metric diff against PATH\n"
                 "  --build-label TEXT label written to platform.build (default \"%s\")\n"
                 "  --pin              pin writer to cpu0 and readers to cpu2..cpuN\n"
                 "  --priority LEVEL   thread priority: none|high|critical (default none)\n"
                 "\n"
                 "exit codes: 0 ok, 1 measurement/write failure, 2 usage or baseline error\n",
                 kMaxRounds, kDefaultBuildLabel);
}

bool ParseDecimal(const std::string& text, int* out) {
    if (text.empty())
        return false;
    long long value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9')
            return false;
        value = value * 10 + (c - '0');
        if (value > 1000000)
            return false;
    }
    *out = static_cast<int>(value);
    return true;
}

bool ParsePriority(const std::string& text, Priority* out) {
    if (text == "none") {
        *out = Priority::kNone;
        return true;
    }
    if (text == "high") {
        *out = Priority::kHigh;
        return true;
    }
    if (text == "critical") {
        *out = Priority::kCritical;
        return true;
    }
    return false;
}

bool ParseArgs(int argc, char** argv, Options* options, std::string* error) {
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        const auto take_value = [&](std::string* value) {
            if (i + 1 >= argc) {
                *error = "missing value for " + arg;
                return false;
            }
            *value = argv[++i];
            return true;
        };

        if (arg == "--out") {
            if (!take_value(&options->out_path))
                return false;
        } else if (arg == "--baseline") {
            if (!take_value(&options->baseline_path))
                return false;
        } else if (arg == "--workloads") {
            if (!take_value(&options->workload_names))
                return false;
        } else if (arg == "--build-label") {
            if (!take_value(&options->build_label))
                return false;
        } else if (arg == "--rounds") {
            std::string value;
            if (!take_value(&value))
                return false;
            if (!ParseDecimal(value, &options->rounds)) {
                *error = "bad --rounds '" + value + "'";
                return false;
            }
        } else if (arg == "--priority") {
            std::string value;
            if (!take_value(&value))
                return false;
            if (!ParsePriority(value, &options->config.priority)) {
                *error = "bad --priority '" + value + "' (none|high|critical)";
                return false;
            }
        } else if (arg == "--pin") {
            options->config.pin = true;
        } else if (arg == "--no-pin") {
            options->config.pin = false;
        } else if (arg == "--help" || arg == "-h") {
            options->help = true;
        } else {
            *error = "unknown argument '" + arg + "'";
            return false;
        }
    }

    if (options->help)
        return true;
    if (options->rounds < 1 || options->rounds > kMaxRounds) {
        *error = "--rounds must be in 1.." + std::to_string(kMaxRounds);
        return false;
    }
    if (options->workload_names.empty()) {
        *error = "--workloads is empty";
        return false;
    }
    return true;
}

std::vector<std::string> SplitComma(const std::string& text) {
    std::vector<std::string> parts;
    std::string current;
    for (const char c : text) {
        if (c == ',') {
            parts.push_back(TrimAscii(current));
            current.clear();
        } else {
            current.push_back(c);
        }
    }
    parts.push_back(TrimAscii(current));
    return parts;
}

bool SelectWorkloads(const std::string& names, std::vector<Workload>* selected,
                     std::string* error) {
    const std::vector<std::string> wanted = SplitComma(names);
    for (const std::string& name : wanted) {
        if (name.empty()) {
            *error = "--workloads contains an empty name";
            return false;
        }
        bool known = false;
        for (const Workload& workload : kWorkloads) {
            if (name == workload.name) {
                known = true;
                break;
            }
        }
        if (!known) {
            *error = "unknown workload '" + name + "' (known: W1, W3, W2)";
            return false;
        }
    }

    // 输出顺序始终按 kWorkloads 的固定顺序，避免 --workloads W3,W1 让 JSON 键
    // 顺序抖动，diff 时看起来像改了一堆东西。
    selected->clear();
    for (const Workload& workload : kWorkloads) {
        for (const std::string& name : wanted) {
            if (name == workload.name) {
                selected->push_back(workload);
                break;
            }
        }
    }
    if (selected->empty()) {
        *error = "no workload selected";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 输出

void PrintRoundLine(const Workload& workload, int round, int rounds, const RoundOutcome& outcome) {
    std::printf(
        "[%s] round %d/%d  p50=%-8llu p90=%-8llu p99=%-8llu p999=%-9llu max=%-9llu "
        "jit99.9=%-9llu samples=%-7llu elapsed=%.3fs\n",
        workload.name, round, rounds, static_cast<unsigned long long>(outcome.latency.p50),
        static_cast<unsigned long long>(outcome.latency.p90),
        static_cast<unsigned long long>(outcome.latency.p99),
        static_cast<unsigned long long>(outcome.latency.p999),
        static_cast<unsigned long long>(outcome.latency.max),
        static_cast<unsigned long long>(outcome.jitter.p999),
        static_cast<unsigned long long>(outcome.samples), outcome.elapsed_s);
    std::fflush(stdout);
}

void PrintSummary(const std::vector<WorkloadSummary>& summaries) {
    std::printf("\n%-6s %9s %5s %10s %8s %11s %10s %10s %10s %10s %10s %10s %10s %6s\n", "load",
                "payload", "subs", "rate_hz", "rounds", "samples/rd", "p50_ns", "p90_ns", "p99_ns",
                "p999_ns", "max_ns", "jit50_ns", "jit999_ns", "torn");
    for (const WorkloadSummary& summary : summaries) {
        std::printf(
            "%-6s %9llu %5u %10llu %8llu %11llu %10llu %10llu %10llu %10llu %10llu %10llu "
            "%10llu %6llu\n",
            summary.workload.name, static_cast<unsigned long long>(summary.workload.payload_bytes),
            static_cast<unsigned int>(summary.workload.subscribers),
            static_cast<unsigned long long>(summary.workload.rate_hz),
            static_cast<unsigned long long>(summary.rounds.size()),
            static_cast<unsigned long long>(summary.samples_per_round),
            static_cast<unsigned long long>(summary.p50_ns),
            static_cast<unsigned long long>(summary.p90_ns),
            static_cast<unsigned long long>(summary.p99_ns),
            static_cast<unsigned long long>(summary.p999_ns),
            static_cast<unsigned long long>(summary.max_ns),
            static_cast<unsigned long long>(summary.jitter_p50_ns),
            static_cast<unsigned long long>(summary.jitter_p999_ns),
            static_cast<unsigned long long>(summary.torn));
    }
    std::printf(
        "\nall latency values are the median over the rounds above; samples/rd is the median "
        "sample count per round.\n");
    std::printf(
        "jit50/jit999 = |delivery interval - nominal period| per reader, p50/p99.9 of the "
        "intervals, median over rounds.\n");
    std::printf("round-to-round spread (min..max), the input to judge whether a run is noise:\n");
    for (const WorkloadSummary& summary : summaries) {
        const Spread spread = ComputeSpread(summary.rounds);
        std::printf(
            "  %-4s p50 %llu..%llu  p99 %llu..%llu  max %llu..%llu  jit99.9 %llu..%llu\n",
            summary.workload.name, static_cast<unsigned long long>(spread.p50_min),
            static_cast<unsigned long long>(spread.p50_max),
            static_cast<unsigned long long>(spread.p99_min),
            static_cast<unsigned long long>(spread.p99_max),
            static_cast<unsigned long long>(spread.max_min),
            static_cast<unsigned long long>(spread.max_max),
            static_cast<unsigned long long>(spread.jitter_p999_min),
            static_cast<unsigned long long>(spread.jitter_p999_max));
    }
}

void WriteJsonString(std::ofstream& out, const std::string& value) {
    out << '"';
    for (const char c : value) {
        switch (c) {
            case '"':
                out << "\\\"";
                break;
            case '\\':
                out << "\\\\";
                break;
            case '\n':
                out << "\\n";
                break;
            case '\r':
                out << "\\r";
                break;
            case '\t':
                out << "\\t";
                break;
            default: {
                const unsigned char byte = static_cast<unsigned char>(c);
                if (byte < 0x20) {
                    out << "\\u" << std::hex << std::setw(4) << std::setfill('0')
                        << static_cast<unsigned int>(byte) << std::dec << std::setfill(' ');
                } else {
                    out << c;
                }
                break;
            }
        }
    }
    out << '"';
}

bool WriteJson(const std::filesystem::path& path, const Options& options,
               const std::vector<WorkloadSummary>& summaries, std::string* error) {
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code code;
        std::filesystem::create_directories(parent, code);
        if (code) {
            *error = "cannot create " + parent.string() + ": " + code.message();
            return false;
        }
    }

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        *error = "cannot open " + path.string() + " for writing";
        return false;
    }

    out << "{\n";
    out << "  \"schema\": 1,\n";
    out << "  \"generated_at\": ";
    WriteJsonString(out, UtcTimestamp());
    out << ",\n";
    out << "  \"tool\": \"keel-bench-runner\",\n";
    out << "  \"platform\": {\n";
    out << "    \"cpu\": ";
    WriteJsonString(out, CpuBrand());
    out << ",\n";
    out << "    \"os\": ";
    WriteJsonString(out, OperatingSystem());
    out << ",\n";
    out << "    \"compiler\": ";
    WriteJsonString(out, CompilerLabel());
    out << ",\n";
    out << "    \"arch\": ";
    WriteJsonString(out, ArchLabel());
    out << ",\n";
    out << "    \"build\": ";
    WriteJsonString(out, options.build_label);
    out << ",\n";
    out << "    \"rounds\": " << options.rounds << ",\n";
    out << "    \"logical_cores\": " << std::thread::hardware_concurrency() << ",\n";
    out << "    \"pinned\": " << (options.config.pin ? "true" : "false") << ",\n";
    out << "    \"priority\": ";
    WriteJsonString(out, PriorityName(options.config.priority));
    out << ",\n";
    out << "    \"conditions\": ";
    WriteJsonString(out, kConditions);
    out << ",\n";
    out << "    \"timer\": \"std::chrono::steady_clock\"\n";
    out << "  },\n";
    out << "  \"workloads\": {\n";

    for (size_t i = 0; i < summaries.size(); ++i) {
        const WorkloadSummary& summary = summaries[i];
        out << "    ";
        WriteJsonString(out, summary.workload.name);
        out << ": {\n";
        out << "      \"payload_bytes\": " << summary.workload.payload_bytes << ",\n";
        out << "      \"subscribers\": " << summary.workload.subscribers << ",\n";
        out << "      \"rate_hz\": " << summary.workload.rate_hz << ",\n";
        out << "      \"duration_s\": " << summary.workload.duration_s << ",\n";
        out << "      \"rounds\": " << summary.rounds.size() << ",\n";
        out << "      \"p50_ns\": " << summary.p50_ns << ",\n";
        out << "      \"p90_ns\": " << summary.p90_ns << ",\n";
        out << "      \"p99_ns\": " << summary.p99_ns << ",\n";
        out << "      \"p999_ns\": " << summary.p999_ns << ",\n";
        out << "      \"max_ns\": " << summary.max_ns << ",\n";
        out << "      \"jitter_p50_ns\": " << summary.jitter_p50_ns << ",\n";
        out << "      \"jitter_p99_ns\": " << summary.jitter_p99_ns << ",\n";
        out << "      \"jitter_p999_ns\": " << summary.jitter_p999_ns << ",\n";
        out << "      \"jitter_max_ns\": " << summary.jitter_max_ns << ",\n";
        out << "      \"samples_per_round\": " << summary.samples_per_round << ",\n";
        out << "      \"jitter_samples_per_round\": " << summary.jitter_samples_per_round << ",\n";
        out << "      \"samples_total\": " << summary.samples_total << ",\n";
        out << "      \"torn\": " << summary.torn << ",\n";
        out << "      \"published_total\": " << summary.published_total << ",\n";
        out << "      \"dropped_total\": " << summary.dropped_total << ",\n";
        out << "      \"elapsed_median_s\": " << std::fixed << std::setprecision(3)
            << summary.elapsed_median_s << std::defaultfloat << ",\n";
        out << "      \"conditions\": ";
        WriteJsonString(out, kConditions);
        out << ",\n";
        out << "      \"affinity\": ";
        WriteJsonString(out, summary.affinity);
        out << ",\n";
        out << "      \"per_round\": [\n";
        for (size_t r = 0; r < summary.rounds.size(); ++r) {
            const RoundOutcome& round = summary.rounds[r];
            out << "        {\"p50_ns\": " << round.latency.p50
                << ", \"p90_ns\": " << round.latency.p90 << ", \"p99_ns\": " << round.latency.p99
                << ", \"p999_ns\": " << round.latency.p999 << ", \"max_ns\": " << round.latency.max
                << ", \"jitter_p999_ns\": " << round.jitter.p999
                << ", \"samples\": " << round.samples << ", \"elapsed_s\": " << std::fixed
                << std::setprecision(3) << round.elapsed_s << std::defaultfloat << "}";
            out << (r + 1 < summary.rounds.size() ? ",\n" : "\n");
        }
        out << "      ]\n";
        out << "    }" << (i + 1 < summaries.size() ? "," : "") << "\n";
    }

    out << "  },\n";
    out << "  \"note\": \"单进程机制测量，非 IPC；每个负载的延迟为 N 轮中位数\"\n";
    out << "}\n";
    out.flush();
    if (!out.good()) {
        *error = "failed while writing " + path.string();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 基线对比

void PrintDelta(const char* label, uint64_t baseline, uint64_t current) {
    const long long delta = static_cast<long long>(current) - static_cast<long long>(baseline);
    if (baseline == 0) {
        std::printf("  %-5s base=%-10llu cur=%-10llu delta=%+lld ns (n/a)\n", label,
                    static_cast<unsigned long long>(baseline),
                    static_cast<unsigned long long>(current), delta);
        return;
    }
    const double percent = static_cast<double>(delta) * 100.0 / static_cast<double>(baseline);
    std::printf("  %-5s base=%-10llu cur=%-10llu delta=%+lld ns (%+.1f%%)\n", label,
                static_cast<unsigned long long>(baseline), static_cast<unsigned long long>(current),
                delta, percent);
}

bool ReadBaselineMetric(const JsonValue& workload, const char* key, uint64_t* out) {
    const JsonValue* value = workload.Find(key);
    if (value == nullptr)
        return false;
    return value->AsU64(out);
}

bool PrintBaselineDiff(const JsonValue& baseline, const std::vector<WorkloadSummary>& summaries,
                       std::string* error) {
    const JsonValue* workloads = baseline.Find("workloads");
    if (workloads == nullptr || workloads->type != JsonValue::Type::kObject) {
        *error = "baseline has no \"workloads\" object";
        return false;
    }

    uint64_t baseline_rounds = 0;
    const JsonValue* platform = baseline.Find("platform");
    if (platform != nullptr) {
        const JsonValue* rounds = platform->Find("rounds");
        if (rounds != nullptr)
            rounds->AsU64(&baseline_rounds);
    }

    std::printf("\ncompare against baseline (informational; the gate is tools/bench_gate.py)\n");
    if (baseline_rounds != 0) {
        std::printf("baseline rounds: %llu\n", static_cast<unsigned long long>(baseline_rounds));
    }

    for (const WorkloadSummary& summary : summaries) {
        const JsonValue* entry = workloads->Find(summary.workload.name);
        if (entry == nullptr || entry->type != JsonValue::Type::kObject) {
            std::printf("[%s] new workload, not in baseline\n", summary.workload.name);
            continue;
        }
        std::printf("[%s]\n", summary.workload.name);
        const struct {
            const char* key;
            const char* label;
            uint64_t current;
        } metrics[] = {
            {"p50_ns", "p50", summary.p50_ns},
            {"p99_ns", "p99", summary.p99_ns},
            {"p999_ns", "p99.9", summary.p999_ns},
            {"max_ns", "max", summary.max_ns},
        };
        for (const auto& metric : metrics) {
            uint64_t baseline_value = 0;
            if (!ReadBaselineMetric(*entry, metric.key, &baseline_value)) {
                std::printf("  %-5s baseline value missing, skipped\n", metric.label);
                continue;
            }
            PrintDelta(metric.label, baseline_value, metric.current);
        }
    }

    for (const std::pair<std::string, JsonValue>& member : workloads->members) {
        bool present = false;
        for (const WorkloadSummary& summary : summaries) {
            if (member.first == summary.workload.name) {
                present = true;
                break;
            }
        }
        if (!present)
            std::printf("[%s] in baseline but not measured this run\n", member.first.c_str());
    }
    return true;
}

}  // namespace

int main(int argc, char** argv) {
    Options options;
    std::string error;
    if (!ParseArgs(argc, argv, &options, &error)) {
        std::fprintf(stderr, "runner: %s\n", error.c_str());
        PrintUsage(stderr);
        return 2;
    }
    if (options.help) {
        PrintUsage(stdout);
        return 0;
    }

    std::vector<Workload> selected;
    if (!SelectWorkloads(options.workload_names, &selected, &error)) {
        std::fprintf(stderr, "runner: %s\n", error.c_str());
        return 2;
    }

    std::printf("keel-bench runner: in-process SPMC ring, depth=%llu, latest semantics\n",
                static_cast<unsigned long long>(kRingDepth));
    std::printf("cpu: %s | %s | %s | %d round(s)\n", CpuBrand().c_str(), OperatingSystem().c_str(),
                options.build_label.c_str(), options.rounds);
    std::printf(
        "timestamp before Publish; reader now() after kOk; per workload median over %d "
        "round(s)\n",
        options.rounds);
    std::printf("thread priority: %s | affinity: %s\n\n", PriorityName(options.config.priority),
                options.config.pin ? "writer cpu0, readers cpu2..cpuN" : "not pinned");
    if (options.config.priority != Priority::kNone) {
        // ApplyThreadPriority 在本平台上恒为空操作（见上面的注释）。不提示的话，
        // 看日志的人会以为这一轮真的提过优先级，从而把调度噪声当成机制差异。
        std::fprintf(stderr,
                     "[runner] thread priority is a no-op on this platform (%s requested)\n",
                     PriorityName(options.config.priority));
    }
    std::fflush(stdout);

    std::vector<WorkloadSummary> summaries;
    summaries.reserve(selected.size());
    for (const Workload& workload : selected) {
        std::printf("[%s] %llu B x %u reader(s), %llu Hz x %llu s ...\n", workload.name,
                    static_cast<unsigned long long>(workload.payload_bytes),
                    static_cast<unsigned int>(workload.subscribers),
                    static_cast<unsigned long long>(workload.rate_hz),
                    static_cast<unsigned long long>(workload.duration_s));
        std::fflush(stdout);

        std::vector<RoundOutcome> rounds;
        rounds.reserve(static_cast<size_t>(options.rounds));
        for (int round = 1; round <= options.rounds; ++round) {
            RoundOutcome outcome;
            if (!RunRound(workload, options.config, &outcome)) {
                std::fprintf(stderr, "runner: [%s] round %d failed\n", workload.name, round);
                return 1;
            }
            if (outcome.samples == 0) {
                std::fprintf(stderr, "runner: [%s] round %d collected no latency samples\n",
                             workload.name, round);
                return 1;
            }
            if (outcome.torn != 0 || outcome.clock_errors != 0 || outcome.too_small != 0) {
                std::fprintf(stderr,
                             "[%s] round %d diagnostics: torn=%llu clock_errors=%llu "
                             "too_small=%llu\n",
                             workload.name, round, static_cast<unsigned long long>(outcome.torn),
                             static_cast<unsigned long long>(outcome.clock_errors),
                             static_cast<unsigned long long>(outcome.too_small));
            }
            PrintRoundLine(workload, round, options.rounds, outcome);
            rounds.push_back(outcome);
        }
        summaries.push_back(Summarize(workload, options.config, rounds));
        std::printf("\n");
    }

    PrintSummary(summaries);

    if (!WriteJson(options.out_path, options, summaries, &error)) {
        std::fprintf(stderr, "runner: %s\n", error.c_str());
        return 1;
    }
    std::printf("\nreport: %s\n", options.out_path.c_str());

    if (!options.baseline_path.empty()) {
        JsonValue baseline;
        if (!LoadJson(options.baseline_path, &baseline, &error)) {
            std::fprintf(stderr, "runner: cannot read baseline %s: %s\n",
                         options.baseline_path.c_str(), error.c_str());
            return 2;
        }
        if (!PrintBaselineDiff(baseline, summaries, &error)) {
            std::fprintf(stderr, "runner: bad baseline %s: %s\n", options.baseline_path.c_str(),
                         error.c_str());
            return 2;
        }
    }
    return 0;
}
