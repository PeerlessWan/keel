// keel-run：把一份部署图变成"真在跑的进程"。
//
// 链路上其它每一段都已经有了：yaml.h 解析、profile.h 选部署参数、deployment.h 校验、
// executor_plan.h 出 ScheduleConfig、context.h 建段/建服务端、scheduler.h 起线程，
// 而 runtime.h 把**装配顺序与停机顺序**这套契约写成了一份可复用的实现（Assemble /
// Start / Stop / 报告）。缺的只有一个命令行入口——就是本文件。
//
// 本文件只做四件只有 main 才能做的事，别的一律调用 runtime.h：
//
//   1. **命令行契约**：参数解析与退出码（0 正常 / 2 用法 / 3 配置不合法 /
//      4 装配失败 / 5 运行期错误）。
//   2. **信号**：SIGINT / SIGTERM -> 置标志 -> 优雅停机（停调度器 -> 等当前拍跑完
//      -> 析构 Context 把段 unlink 掉）。停机顺序是 runtime.h 的契约，这里只负责
//      "什么时候调 Stop"。
//   3. **计划与报告**：--print-plan 直接复用 FormatPlanText / FormatPlanJson（打印的
//      计划和真跑的计划是同一个 BuildLaunchPlan 的结果，**不可能**不一致）；跑完打印
//      每组件节拍、流计数、服务统计与端到端帧数。
//   4. **端到端判据**：source 发出的帧数 vs sink 收到的帧数。这是"部署图真的驱动了
//      数据"的唯一证据——"进程起来了、线程在跑"只能证明装配成功，证明不了图通了。
//
// ================================================================ 为什么退出码是契约
//
// 运维脚本按退出码分流，因此码值必须对应**下一步动作**：
//
//   0  跑完了（含被 Ctrl-C 优雅停掉）         -> 看报告即可
//   2  命令行写错了                            -> 看 --help
//   3  部署图/profile 不合法                   -> 改文件（错误信息带行列号与稳定错误码）
//   4  装不起来（缺实现/建段失败/线程起不来）  -> 查环境、查对端进程、查注册表
//   5  跑起来了但结果不对（--require-e2e 下帧数不等） -> 查图与损失来源
//
// 3 与 4 的界线是"改文件"和"改环境"：部署图语法/语义错误是前者，段建不出来是后者。
// runtime.h 的 ErrorKind 已经按这个口径分类，本文件只做映射，不重新判定。
//
// ================================================================ 端到端判据
//
// 判定用的是**单调计数器**（source 的 frames_out、sink 的 frames_in），读的是
// Stop 之后冻结的值：
//
//   source 发了 N 帧 == sink 收了 M 帧
//
// 停机瞬间还在环里的帧是"在飞帧"，它们会被 Stop 直接丢掉——所以停机前有一个
// **排空窗口**（--drain-ms，默认 500 ms）：先让消费者把在飞帧取走，再停。
// 这不是"等数据对齐"，是"给在飞帧一个落地机会"，与 Stop() 里"等当前拍跑完"
// 是同一条约定。窗口用完还不等，就如实报告差值，不猜原因。
//
// ================================================================ 与 runtime.h 的分工
//
//   runtime.h  装配顺序、停机顺序、组件名->实现解析、每进程 Context、服务 Poll 线程、
//              报告数据源（Stats/Flow/Latency/Services/MetricsJson）
//   本文件     参数、信号、等待、排空窗口、文本/JSON 报告、退出码
//
// 计划是**同一个函数**算出来的：RunDeployment 先为 --print-plan 跑一次
// BuildLaunchPlan，再把它交给 Runtime::Assemble（内部又跑一次同一个纯函数，
// 输入相同故结果逐字段相同）。所以"打印的计划"与"真跑的计划"没有第二份真相。

#include "keel/graph_bin.h"
#include "keel/net/uds_registry.h"
#include "keel/pool.h"
#include "keel/profile.h"
#include "keel/net/quic.h"
#include "keel/net/rdma.h"
#include "keel/net/byte_relay.h"
#include "keel/net/udp_relay.h"
#include "keel/net/rtps_session.h"
#include "keel/net/rtps_sec.h"
#include "keel/net/ros_bridge.h"
#include "keel/service.h"
#include "keel/runtime.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <dirent.h>
#include <signal.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

namespace kr = keel::runtime;
namespace deploy = keel::deploy;
// JSON 转义只有一份实现（runtime.h 的 JsonQuote）：--print-plan 的 JSON 与跑完的
// JSON 必须用同一套规则转义，否则同一个通道名在两种输出里可能长得不一样。
namespace krt = keel::runtime::runtime_detail;

namespace {

// ---------------------------------------------------------------- 退出码与常量

// 退出码是契约（见文件头）。0 成功 / 2 用法 / 3 配置 / 4 装配 / 5 运行期。
constexpr int kExitOk = 0;
constexpr int kExitUsage = 2;
constexpr int kExitConfig = 3;
constexpr int kExitAssembly = 4;
constexpr int kExitRuntime = 5;

constexpr const char* kVersion = "keel-run 0.1.0";

// JSON 输出的 schema 版本。字段只增不改；不兼容的改动必须递增它。
constexpr int kJsonSchema = 1;

// 部署图单文件上限，与 yaml.h 的 kMaxInputBytes 同值：超了那边也会拒绝，
// 在这里先拒可以省一次解析并给出更直接的信息。
constexpr size_t kMaxConfigBytes = 4u * 1024u * 1024u;

// 等 SIGINT / 到期的检查粒度。20 ms 意味着 Ctrl-C 的响应延迟上界是 20 ms，
// 而 2 秒的跑时误差也在同一量级——两者都是"人感觉不到"的量级。
constexpr int kWaitSliceMs = 20;

// 排空窗口的检查粒度：1 ms。要在一个发布周期的"空窗"里抓到相等的那一刻，
// 采样必须比空窗细得多（示例图空窗 30 ms 左右）。
constexpr int kDrainSliceMs = 1;

// /dev/shm 里 keel 的两类名字前缀：段（keel.ch.*）与命名信号量（sem.keel.*）。
// 前者由 channel.h 的 SegmentName 生成，后者是 pal/notify.h 的 "/keel.sem." 前缀
// 落到 /dev/shm 后的样子。
constexpr const char* kSegmentPrefix = "keel.ch.";
constexpr const char* kSemaphorePrefix = "sem.keel.";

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

/// 报错统一带 "keel-run: " 前缀：多进程部署时 stderr 常常混在一起，前缀是唯一能
/// 分清"哪条命令失败"的依据。
void Fail(const std::string& message) { WriteStderr("keel-run: " + message + "\n"); }

// ---------------------------------------------------------------- JSON 标量

// 自己拼 JSON 而不是引第三方，与 runtime.h / metrics.h 的做法一致。
// 注意 JSON 没有 nan/inf：非有限值一律输出 0，绝不输出 "nan"（那不是合法 JSON）。
std::string JsonU(uint64_t value) { return std::to_string(value); }
std::string JsonI(long long value) { return std::to_string(value); }
std::string JsonB(bool value) { return value ? "true" : "false"; }
std::string JsonS(const std::string& value) { return krt::JsonQuote(value); }

std::string JsonF(double value) {
    if (!std::isfinite(value)) {
        return "0";
    }
    char buffer[40];
    std::snprintf(buffer, sizeof buffer, "%.3f", value);
    return std::string(buffer);
}

// ---------------------------------------------------------------- 命令行

struct Options {
    std::string config;
    std::string profile;
    std::string process;
    long long seconds = 0;  // 0 = 一直跑到 SIGINT
    bool print_plan = false;
    bool json = false;
    bool help = false;
    bool version = false;
    bool list_components = false;
    bool require_e2e = false;
    int drain_ms = 500;
    int attempts = 1;
    int retry_ms = 20;
    std::string auth_key_file;
    bool discovery = false;
    bool reclaim_dead = true;
    bool supervise = false;
    bool lock_memory = false;
    std::string shm_prefix;

    std::map<std::string, std::string> bindings;  // 组件名 -> 注册名（--component）
    std::vector<std::string> plugins;             // --plugin（可重复）
};

void PrintUsage(std::FILE* out) {
    std::string text;
    text += std::string(kVersion) + " — 按部署图起一个真进程\n\n";
    text +=
        "用法: keel-run --config <yaml> [选项]\n"
        "\n"
        "把一份部署图变成真在跑的进程：\n"
        "  解析 YAML -> 选 profile -> Validate -> 启动计划 -> 装配（建段/建服务端）\n"
        "  -> 起调度线程 -> 跑 N 秒或等 Ctrl-C -> 停（等当前拍跑完）-> 报告\n"
        "\n"
        "必填:\n"
        "  --config <file>            部署图（YAML 子集，见 docs/23-yaml.md）\n"
        "\n"
        "选择:\n"
        "  --profile <name>           用 profiles 块里的那一套覆盖（默认为基础图）\n"
        "  --process <name>           只 Build 这一个部署进程（默认单机模式：全部）\n"
        "  --component <图名>=<实现名> 把图里的组件绑到另一个已注册实现（可重复）\n"
        "  --plugin <file.so>         加载组件插件（导出 keel_runtime_register，可重复）\n"
        "  --list-components          列出注册表里的实现（含 --plugin 加载的）后退出\n"
        "\n"
        "运行:\n"
        "  --seconds <n>              跑 n 秒后停；0 或省略 = 一直跑到 Ctrl-C\n"
        "  --drain-ms <n>             停机前排空窗口（默认 500；0 = 不排空）\n"
        "  --attempts <n>             装配轮数（分进程部署对端未起时会重试，默认 1）\n"
        "  --retry-ms <n>             装配重试的首次退避（默认 20，逐轮翻倍封顶 400+）\n"
        "  --require-e2e              source 帧数 != sink 帧数时返回 5（默认只报告）\n"
        "  --auth-key-file <file>     每行：通道名 32位hex [上一把hex]。密钥不进部署图\n"
        "  --discovery                把本进程的通道登记进发现注册表（keel-monitor 用它看列表）\n"
        "  --shm-prefix <name>        只改本地段名，UDP 帧里仍是逻辑通道名\n"
        "  --no-reclaim               启动时不回收属主已死的本图共享内存段\n"
        "  --lock-memory              启动时 mlockall（失败只警告，不拒绝启动）\n"
        "  --supervise                每个部署进程 fork 成独立进程，退出后按 supervise_restarts 重启\n"
        "\n"
        "输出:\n"
        "  --print-plan               只打印启动计划（线程/核绑定/周期/优先级），不建段\n"
        "  --json                     --print-plan 时打印计划 JSON；跑完打印运行 JSON\n"
        "  -h, --help                 显示本帮助\n"
        "  --version                  显示版本\n"
        "\n"
        "退出码: 0 正常 / 2 用法 / 3 配置不合法 / 4 装配失败 / 5 运行期错误\n"
        "\n"
        "示例:\n"
        "  keel-run --config examples/full_stack.yaml --print-plan\n"
        "  keel-run --config examples/full_stack.yaml --profile dev --print-plan --json\n"
        "  keel-run --config examples/full_stack.yaml --profile prod --seconds 2\n"
        "  keel-run --config examples/full_stack.yaml --process planning --print-plan\n"
        "  keel-run --config examples/full_stack.yaml --component camera=source --seconds 2\n"
        "  keel-run --config examples/full_stack.yaml --list-components\n";
    (void)std::fwrite(text.data(), 1, text.size(), out);
}

/// 解析一个非负整数，整串必须都是数字（"2x" 不是 2）。
bool ParseNumber(const std::string& text, long long min_value, long long max_value,
                 long long* out) {
    if (text.empty()) {
        return false;
    }
    errno = 0;
    char* end = nullptr;
    const long long value = std::strtoll(text.c_str(), &end, 10);
    if (errno != 0 || end == nullptr || *end != '\0') {
        return false;
    }
    if (value < min_value || value > max_value) {
        return false;
    }
    *out = value;
    return true;
}

/// `--flag value` 与 `--flag=value` 两种写法都接受（运维脚本两种都在用）。
bool TakeValue(const std::vector<std::string>& args, size_t* index, const std::string& flag,
               std::string* out, std::string* error) {
    const std::string& tail = args[*index];
    const std::string prefix = flag + "=";
    if (tail.size() >= prefix.size() && tail.compare(0, prefix.size(), prefix) == 0) {
        // `--flag=` 是"显式给了空值"，不是"没给值"：把空串交出去让调用方报错，
        // 而不是顺手吃掉下一个参数（那会把 `--config= --print-plan` 解析成
        // "--print-plan 是配置文件名"，错误信息会指向完全无关的地方）。
        *out = tail.substr(prefix.size());
        return true;
    }
    if (*index + 1 >= args.size()) {
        *error = flag + " 需要一个值";
        return false;
    }
    *index += 1;
    *out = args[*index];
    return true;
}

/// 解析 argv；返回 false 表示已经打印了用法/错误，`*exit_code` 是退出码。
bool ParseArgs(int argc, char** argv, Options* opts, int* exit_code) {
    std::vector<std::string> args;
    args.reserve(static_cast<size_t>(argc > 1 ? argc - 1 : 0));
    for (int index = 1; index < argc; ++index) {
        args.emplace_back(argv[index]);
    }

    std::string error;
    for (size_t index = 0; index < args.size(); ++index) {
        const std::string& arg = args[index];
        if (arg == "-h" || arg == "--help" || arg == "help") {
            opts->help = true;
            return true;
        }
        if (arg == "--version") {
            opts->version = true;
            return true;
        }
        if (arg == "--print-plan") {
            opts->print_plan = true;
            continue;
        }
        if (arg == "--json") {
            opts->json = true;
            continue;
        }
        if (arg == "--list-components") {
            opts->list_components = true;
            continue;
        }
        if (arg == "--require-e2e") {
            opts->require_e2e = true;
            continue;
        }
        if (arg == "--discovery") {
            opts->discovery = true;
            continue;
        }
        if (arg == "--no-reclaim") {
            opts->reclaim_dead = false;
            continue;
        }

        std::string value;
        if (arg == "--auth-key-file" || arg.compare(0, 16, "--auth-key-file=") == 0) {
            if (!TakeValue(args, &index, "--auth-key-file", &value, &error)) {
                break;
            }
            opts->auth_key_file = value;
            continue;
        }
        if (arg == "--shm-prefix" || arg.compare(0, 13, "--shm-prefix=") == 0) {
            if (!TakeValue(args, &index, "--shm-prefix", &value, &error)) {
                break;
            }
            opts->shm_prefix = value;
            continue;
        }
        if (arg == "--config" || arg.compare(0, 9, "--config=") == 0) {
            if (!TakeValue(args, &index, "--config", &value, &error)) {
                break;
            }
            opts->config = value;
            continue;
        }
        if (arg == "--profile" || arg.compare(0, 10, "--profile=") == 0) {
            if (!TakeValue(args, &index, "--profile", &value, &error)) {
                break;
            }
            opts->profile = value;
            continue;
        }
        if (arg == "--process" || arg.compare(0, 10, "--process=") == 0) {
            if (!TakeValue(args, &index, "--process", &value, &error)) {
                break;
            }
            opts->process = value;
            continue;
        }
        if (arg == "--plugin" || arg.compare(0, 9, "--plugin=") == 0) {
            if (!TakeValue(args, &index, "--plugin", &value, &error)) {
                break;
            }
            opts->plugins.push_back(value);
            continue;
        }
        if (arg == "--component" || arg.compare(0, 12, "--component=") == 0) {
            if (!TakeValue(args, &index, "--component", &value, &error)) {
                break;
            }
            const size_t equals = value.find('=');
            if (equals == std::string::npos || equals == 0 || equals + 1 >= value.size()) {
                error = "--component 期望 <图里的组件名>=<注册名>，实际是 \"" + value + "\"";
                break;
            }
            opts->bindings[value.substr(0, equals)] = value.substr(equals + 1);
            continue;
        }
        if (arg == "--supervise") {
            opts->supervise = true;
            continue;
        }
        if (arg == "--lock-memory") {
            opts->lock_memory = true;
            continue;
        }
        if (arg == "--seconds" || arg.compare(0, 10, "--seconds=") == 0) {
            if (!TakeValue(args, &index, "--seconds", &value, &error)) {
                break;
            }
            long long seconds = 0;
            if (!ParseNumber(value, 0, 7 * 24 * 3600, &seconds)) {
                error = "--seconds 需要非负整数（秒，0 = 等到 Ctrl-C），实际是 \"" + value + "\"";
                break;
            }
            opts->seconds = seconds;
            continue;
        }
        if (arg == "--drain-ms" || arg.compare(0, 11, "--drain-ms=") == 0) {
            if (!TakeValue(args, &index, "--drain-ms", &value, &error)) {
                break;
            }
            long long ms = 0;
            if (!ParseNumber(value, 0, 60000, &ms)) {
                error = "--drain-ms 需要 0..60000 的整数（毫秒），实际是 \"" + value + "\"";
                break;
            }
            opts->drain_ms = static_cast<int>(ms);
            continue;
        }
        if (arg == "--attempts" || arg.compare(0, 11, "--attempts=") == 0) {
            if (!TakeValue(args, &index, "--attempts", &value, &error)) {
                break;
            }
            long long attempts = 0;
            if (!ParseNumber(value, 1, 1000, &attempts)) {
                error = "--attempts 需要 1..1000 的整数，实际是 \"" + value + "\"";
                break;
            }
            opts->attempts = static_cast<int>(attempts);
            continue;
        }
        if (arg == "--retry-ms" || arg.compare(0, 11, "--retry-ms=") == 0) {
            if (!TakeValue(args, &index, "--retry-ms", &value, &error)) {
                break;
            }
            long long retry = 0;
            if (!ParseNumber(value, 1, 60000, &retry)) {
                error = "--retry-ms 需要 1..60000 的整数（毫秒），实际是 \"" + value + "\"";
                break;
            }
            opts->retry_ms = static_cast<int>(retry);
            continue;
        }

        error = "未知参数 \"" + arg + "\"";
        break;
    }

    if (!error.empty()) {
        Fail(error);
        PrintUsage(stderr);
        *exit_code = kExitUsage;
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- /dev/shm 快照
//
// 段与信号量的销毁是**创建者负责**（pal/shm.h、pal/notify.h 的契约），Runtime 析构
// 时 Context 把发布端与服务端一起销毁，unlink 才发生。因此"退出后没有残留"是停机
// 顺序的直接结果。这里不参与清理，只做**观察**。
//
// 归因靠**时间窗**而不是名字推导：装配前后各拍一张快照，装配期间新出现的那批
// 就是本进程建的（Context::Build 是唯一建段的时刻，而且它在装配线程里同步完成）。
// 为什么不按"通道名 -> keel.ch.<通道>"自己推名字：服务段是 `svc.<服务>.<req|resp>.<槽>`
// 派生出来的，槽位还会在运行期由客户端抢——推出来的名字迟早和实现漂移，而一个
// 越推越错的检查比没有检查更糟。名字只用于**报出**残留，不用于判定归属。
//
// 只数 keel 的两类前缀，不碰 /dev/shm 里别人的东西：一个"看一眼"的工具不该把
// 别人的对象算到自己头上（同机的其它 keel 测试正在建段是常态）。

std::vector<std::string> ListKeelShm() {
    std::vector<std::string> names;
    DIR* dir = ::opendir("/dev/shm");
    if (dir == nullptr) {
        return names;
    }
    while (const dirent* entry = ::readdir(dir)) {
        const std::string name = entry->d_name;
        if (name == "." || name == "..") {
            continue;
        }
        const bool segment = name.compare(0, std::strlen(kSegmentPrefix), kSegmentPrefix) == 0;
        const bool semaphore =
            name.compare(0, std::strlen(kSemaphorePrefix), kSemaphorePrefix) == 0;
        if (segment || semaphore) {
            names.push_back(name);
        }
    }
    ::closedir(dir);
    std::sort(names.begin(), names.end());
    return names;
}

bool ContainsName(const std::vector<std::string>& names, const std::string& wanted) {
    return std::find(names.begin(), names.end(), wanted) != names.end();
}

struct ShmDiff {
    size_t before = 0;          // 装配前 /dev/shm 里的 keel 对象条数
    size_t after_assemble = 0;  // 装配后（本进程的段都建好了）
    size_t after_cleanup = 0;   // Runtime 析构之后
    std::vector<std::string> created;  // 装配期间出现 = 本进程建的
    std::vector<std::string> leaked;   // created 里退出后仍然存在的
};

ShmDiff DiffShm(const std::vector<std::string>& before, const std::vector<std::string>& assembled,
                const std::vector<std::string>& after_cleanup) {
    ShmDiff diff;
    diff.before = before.size();
    diff.after_assemble = assembled.size();
    diff.after_cleanup = after_cleanup.size();
    for (const std::string& name : assembled) {
        if (!ContainsName(before, name)) {
            diff.created.push_back(name);
        }
    }
    for (const std::string& name : diff.created) {
        if (ContainsName(after_cleanup, name)) {
            diff.leaked.push_back(name);
        }
    }
    return diff;
}

// ---------------------------------------------------------------- 信号与等待
//
// 处理函数只做一件事：置标志。所有真正的动作（Stop、unlink、join）都在主线程上
// 按顺序发生——信号处理函数里做任何带锁/带内存分配的事都可能死锁。
//
// 为什么不用 `exit()`：那会跳过 Runtime 的析构，段与信号量就留在 /dev/shm 里了。
// "Ctrl-C 之后 /dev/shm 干净"这条要求就是这么来的。

volatile sig_atomic_t g_stop_signal = 0;
volatile sig_atomic_t g_stop_count = 0;

void HandleStopSignal(int signum) {
    g_stop_signal = signum;
    g_stop_count = g_stop_count + 1;
}

void InstallStopHandlers() {
    struct sigaction action {};
    action.sa_handler = HandleStopSignal;
    sigemptyset(&action.sa_mask);
    action.sa_flags = 0;  // 不设 SA_RESTART：让等待中的 nanosleep 被打断
    (void)::sigaction(SIGINT, &action, nullptr);
    (void)::sigaction(SIGTERM, &action, nullptr);
}

void SleepMs(int milliseconds) {
    struct timespec request {};
    request.tv_sec = milliseconds / 1000;
    request.tv_nsec = static_cast<long>(milliseconds % 1000) * 1000000L;
    // 被信号打断是正常路径（Ctrl-C 就发生在等待里），剩余时间直接放弃：
    // 上面的循环每 20 ms 就会重新看一次标志，续睡没有意义。
    (void)::nanosleep(&request, nullptr);
}

const char* SignalName(int signum) {
    switch (signum) {
        case SIGINT:
            return "SIGINT";
        case SIGTERM:
            return "SIGTERM";
        default:
            return "未知信号";
    }
}

/// 等到期或等到信号。返回 0 = 到期，>0 = 收到的信号编号。
int WaitForStop(long long seconds) {
    if (seconds <= 0) {
        while (g_stop_signal == 0) {
            SleepMs(kWaitSliceMs);
        }
        return static_cast<int>(g_stop_signal);
    }
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::seconds(static_cast<long long>(seconds));
    while (g_stop_signal == 0) {
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            return 0;
        }
        const auto remaining =
            std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
        const long long slice =
            std::min<long long>(kWaitSliceMs, std::max<long long>(1, remaining));
        SleepMs(static_cast<int>(slice));
    }
    return static_cast<int>(g_stop_signal);
}

// ---------------------------------------------------------------- 端到端判据

/// "source 发了多少 / sink 收了多少"。
///
/// 为什么用拓扑而不是组件名来判断谁是 source/sink：组件名是部署图的作者起的
/// （camera / tracker / 随便什么），而"没有输入只有输出"是**结构事实**。用结构判断，
/// 同一份工具对任何一张图都成立，也不需要用户为工具改名字。
struct E2E {
    bool applicable = false;
    std::vector<std::string> source_names;
    std::vector<std::string> sink_names;
    uint64_t published = 0;  // Σ source 的 frames_out
    uint64_t received = 0;   // Σ sink 的 frames_in
    uint64_t gaps = 0;       // Σ sink 的 gaps（序号间隔 = 丢了多少帧）
};

uint64_t CounterOf(const std::vector<std::pair<std::string, uint64_t>>& counters,
                   const char* name) {
    for (const auto& entry : counters) {
        if (entry.first == name) {
            return entry.second;
        }
    }
    return 0;
}

E2E ComputeE2E(const deploy::GraphSpec& graph, const kr::LaunchPlan& plan,
               const std::vector<std::vector<std::pair<std::string, uint64_t>>>& flow) {
    E2E e2e;
    for (size_t i = 0; i < plan.components.size() && i < flow.size(); ++i) {
        const deploy::ComponentSpec& component = graph.components[plan.components[i]];
        if (component.inputs.empty() && !component.outputs.empty()) {
            e2e.source_names.push_back(component.name);
            e2e.published += CounterOf(flow[i], "out");
        } else if (component.outputs.empty() && !component.inputs.empty()) {
            e2e.sink_names.push_back(component.name);
            e2e.received += CounterOf(flow[i], "in");
            e2e.gaps += CounterOf(flow[i], "gaps");
        }
    }
    e2e.applicable = !e2e.source_names.empty() && !e2e.sink_names.empty();
    return e2e;
}

// ---------------------------------------------------------------- 运行结果

struct RunReport {
    std::vector<std::string> built_processes;  // Runtime 真的 Build 了的部署进程（按启动顺序）
    std::vector<std::string> impls;            // 与 plan.components 同序
    std::vector<keel::Scheduler::Stats> stats;
    std::vector<std::vector<std::pair<std::string, uint64_t>>> flow;
    std::vector<keel::Histogram::Snapshot> latency;
    std::vector<kr::Runtime::ServiceReport> services;
    std::string metrics_json;
    /// profile 相对基础图改了哪些字段（审计用；没有 profile 时为空）。
    std::vector<keel::Profile::Override> overrides;
    uint64_t poll_rounds = 0;
    double elapsed_s = 0.0;
    /// 排空窗口等了多少毫秒，以及是否满足"相等 + 生产者已安静"。
    int drain_waited_ms = 0;
    bool drain_converged = false;
};

std::string OverrideText(const std::vector<keel::Profile::Override>& overrides) {
    std::string text;
    for (size_t i = 0; i < overrides.size(); ++i) {
        if (i != 0) {
            text += "、";
        }
        text += overrides[i].component + "." + overrides[i].field + " " + overrides[i].from +
                " -> " + overrides[i].to;
    }
    return text.empty() ? std::string("（无）") : text;
}

std::string FlowText(const std::vector<std::pair<std::string, uint64_t>>& counters) {
    if (counters.empty()) {
        return "（该组件没有实现 InstrumentedComponent：没有流计数）";
    }
    std::string text;
    for (const auto& entry : counters) {
        if (!text.empty()) {
            text += ' ';
        }
        text += entry.first + "=" + std::to_string(entry.second);
    }
    return text;
}

/// "生效"列：实时策略看 sched_priority 有没有真的设上；SCHED_OTHER 下看 nice
/// （实时类不看 nice，见 deployment.h 的 E_EXECUTOR_NICE_CONFLICT）。
std::string EffectText(const keel::Scheduler::Stats& stats,
                       const deploy::ScheduleBinding& binding) {
    if (binding.policy == deploy::SchedulePolicy::kOther) {
        if (binding.nice == 0) {
            return "—";
        }
        return stats.nice_applied ? "是" : Str("否(%d)", stats.nice_error);
    }
    return stats.priority_applied ? "是" : Str("否(%d)", stats.priority_error);
}

std::string CoreText(int core) {
    if (core < 0) {
        return "-";
    }
    return std::to_string(core);
}

/// 实测核：请求了但没绑上（cgroup cpuset 不允许 / 核号不存在）显示 x，
/// 而不是显示请求值——那会把"没绑上"伪装成"绑上了"。
std::string ActualCoreText(const keel::Scheduler::Stats& stats, int requested) {
    if (stats.core_actual >= 0) {
        return std::to_string(stats.core_actual);
    }
    return requested >= 0 ? "x" : "-";
}

// ---------------------------------------------------------------- 文本报告

// 中文表头是双宽字符：`%-11s` 按**字节**补空格，"组件"（6 字节 / 4 显示列）补出来的
// 前缀比 ASCII 列窄一大截，整张表看起来就是错行的。数据行是纯 ASCII（字节宽 = 显示
// 宽），所以只要表头按显示列数补齐，两者就对齐了。
// 只区分"双宽（3/4 字节序列）"与"单宽（1/2 字节）"：本文件的表头全是 CJK 与 ASCII，
// 不需要完整的 East Asian Width 表。
size_t DisplayWidth(const std::string& text) {
    size_t width = 0;
    for (size_t index = 0; index < text.size();) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        size_t length = 1;
        if ((byte & 0xF0) == 0xE0) {
            length = 3;
        } else if ((byte & 0xE0) == 0xC0) {
            length = 2;
        } else if ((byte & 0xF8) == 0xF0) {
            length = 4;
        }
        width += length >= 3 ? 2 : 1;
        index += length;
    }
    return width;
}

std::string PadRight(const std::string& text, size_t columns) {
    const size_t width = DisplayWidth(text);
    if (width >= columns) {
        return text;
    }
    return text + std::string(columns - width, ' ');
}

std::string SourceLabel(const Options& opts) {
    std::string label = opts.config;
    if (!opts.profile.empty()) {
        label += "（profile " + opts.profile + "）";
    }
    return label;
}

void AppendPlanDiagnostics(std::string* out, const std::vector<deploy::Diagnostic>& diagnostics) {
    if (diagnostics.empty()) {
        return;
    }
    size_t errors = 0;
    for (const deploy::Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.level == deploy::Diagnostic::Level::kError) {
            ++errors;
        }
    }
    *out += "  诊断      " + std::to_string(errors) + " error，" +
            std::to_string(diagnostics.size() - errors) + " warning\n";
    const std::string text = deploy::Format(diagnostics);
    size_t start = 0;
    while (start < text.size()) {
        const size_t end = text.find('\n', start);
        const std::string line =
            end == std::string::npos ? text.substr(start) : text.substr(start, end - start);
        if (!line.empty()) {
            *out += "            " + line + "\n";
        }
        if (end == std::string::npos) {
            break;
        }
        start = end + 1;
    }
}

void AppendE2E(std::string* out, const E2E& e2e) {
    if (!e2e.applicable) {
        *out += "  不适用    本进程没有完整的 source→sink 路径（--process 只选了一部分部署\n";
        *out += "            进程，或图里没有纯源/纯汇组件）：没有可比的两个计数\n";
        return;
    }
    *out += "  source（" + krt::Join(e2e.source_names) + "）发了 " + std::to_string(e2e.published) +
            " 帧 / sink（" + krt::Join(e2e.sink_names) + "）收了 " +
            std::to_string(e2e.received) + " 帧";
    if (e2e.published == e2e.received) {
        *out += " → 相等 ✓\n";
        *out += "  判据      每一帧都从 source 走到了 sink（无丢帧、无重复）；sink 侧序号间隔 "
                "gaps=" +
                std::to_string(e2e.gaps) + "\n";
        return;
    }
    const long long missing =
        static_cast<long long>(e2e.published) - static_cast<long long>(e2e.received);
    *out += " → 不相等 ✗（差 " + std::to_string(missing) + " 帧）\n";
    *out += "  判据      差值只有两种来源：① 停机瞬间还在环里的在飞帧（--drain-ms 让它们落地）；\n";
    *out += "            ② latest 通道按设计丢帧（示例图的通道都是 queue，出现 ② 说明图被"
            "改过）。\n";
    *out += "            加 --require-e2e 可让这种不一致变成退出码 5。\n";
}

std::string BuildRunText(const Options& opts, const deploy::GraphSpec& graph,
                         const kr::LaunchPlan& plan, const RunReport& report, const E2E& e2e,
                         int stop_signal, const ShmDiff& shm) {
    const kr::ThreadBudget threads = kr::PlanThreads(plan, graph);
    std::string out;

    out += std::string(kVersion) + " — 按部署图起一个真进程\n\n";

    // ---- 配置
    out += "== 配置 ==\n";
    out += "  文件      " + opts.config + "\n";
    if (opts.profile.empty()) {
        out += "  profile   基础图（没有选 profile）\n";
    } else {
        out += "  profile   " + opts.profile + "（覆盖 " +
               std::to_string(report.overrides.size()) + " 处：" +
               OverrideText(report.overrides) + "）\n";
    }
    out += "  图        组件 " + std::to_string(graph.components.size()) + " / 通道 " +
           std::to_string(graph.channels.size()) + " / 服务 " +
           std::to_string(graph.services.size()) + " / 执行器 " +
           std::to_string(graph.executors.size()) + "\n";
    out += "  模式      ";
    if (plan.process_filter.empty()) {
        out += "单机模式（本进程 Build 全部 " + std::to_string(plan.processes.size()) +
               " 个部署进程）\n";
    } else {
        out += "--process " + plan.process_filter + "（只 Build 这 " +
               std::to_string(plan.processes.size()) + " 个部署进程）\n";
    }
    AppendPlanDiagnostics(&out, plan.diagnostics);

    // ---- 装配
    out += "\n== 装配 ==\n";
    out += "  启动顺序  " + krt::Join(plan.processes);
    if (!plan.external_processes.empty()) {
        out += "（不启动：" + krt::Join(plan.external_processes) + "）";
    }
    out += "\n";
    out += "  线程      " + std::to_string(threads.total()) + " 条 = 主线程 " +
           std::to_string(threads.main) + " + 调度 " + std::to_string(threads.scheduler) +
           " + 服务 Poll " + std::to_string(threads.service_poll) + "\n";
    out += "  组件      ";
    for (size_t i = 0; i < plan.components.size(); ++i) {
        if (i != 0) {
            out += "、";
        }
        const size_t index = plan.components[i];
        out += graph.components[index].name + "（" + graph.components[index].process + "，实现 " +
               (i < report.impls.size() ? report.impls[i] : std::string("?")) + "）";
    }
    if (plan.components.empty()) {
        out += "（无）";
    }
    out += "\n";

    // ---- 运行
    out += "\n== 运行 ==\n";
    out += Str("  时长      %.2f s（--seconds %lld + 排空 %d ms）\n", report.elapsed_s,
               opts.seconds, report.drain_waited_ms);
    out += "  停机      ";
    out += stop_signal == 0 ? std::string("到期（正常退出）\n")
                            : std::string(SignalName(stop_signal)) + "（优雅停机）\n";
    out += "  排空      ";
    if (report.drain_converged) {
        out += "计数已收敛：停在了两次发布之间的空窗里（相等，且离下一次发布还有余量）\n";
    } else if (e2e.applicable && e2e.published == e2e.received) {
        out += "计数相等，但没等到安全空窗（窗口用完：最后几微秒仍可能多出一帧）\n";
    } else {
        out += "窗口用完仍未收敛（在飞帧算作差值）\n";
    }
    out += "  服务 Poll " + std::to_string(report.poll_rounds) + " 轮\n";

    // ---- 每组件统计
    out += "\n== 每组件统计（每组件一条调度线程）==\n";
    {
        out += "  " + PadRight("组件", 11) + " " + PadRight("进程", 11) + " " +
               PadRight("实现", 11) + " " + PadRight("周期ms", 7) + " " + PadRight("拍数", 7) +
               " " + PadRight("超期", 5) + " " + PadRight("均值us", 8) + " " +
               PadRight("p99us", 8) + " " + PadRight("最大us", 8) + " " + PadRight("核", 4) + " " +
               PadRight("实际", 4) + " " + PadRight("策略", 5) + " " + PadRight("优先", 4) + " " +
               "生效\n";
    }
    for (size_t i = 0; i < plan.components.size() && i < report.stats.size(); ++i) {
        const size_t index = plan.components[i];
        const deploy::ComponentSpec& component = graph.components[index];
        const deploy::ScheduleBinding& binding = plan.schedule.bindings[index];
        const keel::Scheduler::Stats& stats = report.stats[i];
        const double p99_us = i < report.latency.size() && report.latency[i].count != 0
                                  ? static_cast<double>(report.latency[i].Quantile(0.99)) / 1000.0
                                  : -1.0;
        const std::string core_requested = CoreText(binding.core);
        const std::string core_actual = ActualCoreText(stats, binding.core);
        const std::string effect = EffectText(stats, binding);
        std::vector<char> line(512);
        std::snprintf(line.data(), line.size(),
                      "  %-11s %-11s %-11s %7.2f %7llu %5llu %8.1f %8.1f %8.1f %4s %4s "
                      "%-5s %4d %s\n",
                      component.name.c_str(), component.process.c_str(),
                      i < report.impls.size() ? report.impls[i].c_str() : "?", component.period_ms,
                      static_cast<unsigned long long>(stats.steps),
                      static_cast<unsigned long long>(stats.overruns), stats.mean_us(), p99_us,
                      stats.max_us(), core_requested.c_str(), core_actual.c_str(),
                      deploy::PolicyName(binding.policy), binding.priority, effect.c_str());
        out += line.data();
    }
    if (plan.components.empty()) {
        out += "  （无）\n";
    }
    out += "  注：拍数/均值/最大来自调度器实测；p99 来自每拍耗时直方图（分桶上界，相对误差 "
           "<= 6.25%）；\n";
    out += "      「实际」列 x = sched_setaffinity 没成功（cgroup cpuset 不允许或核号不存在），"
           "线程照常跑；\n";
    out += "      「生效」列：实时策略看 sched_priority 是否真的设上（括号里是 errno），\n";
    out += "      SCHED_OTHER 下看 nice 是否设上。非特权进程请求 FIFO 只降级、不失败。\n";

    // ---- 数据流
    out += "\n== 数据流（组件自检接口的流计数）==\n";
    for (size_t i = 0; i < plan.components.size() && i < report.flow.size(); ++i) {
        const size_t index = plan.components[i];
        out += "  " + graph.components[index].name + "  " + FlowText(report.flow[i]) + "\n";
    }
    if (plan.components.empty()) {
        out += "  （无）\n";
    }

    // ---- 服务
    out += "\n== 服务（服务端在本进程）==\n";
    for (const kr::Runtime::ServiceReport& service : report.services) {
        out += "  " + service.name + "  " + service.process + "  handled=" +
               std::to_string(service.handled) + "  clients=" + std::to_string(service.clients) +
               "  rejected=" + std::to_string(service.rejected) + "\n";
    }
    if (report.services.empty()) {
        out += "  （本进程没有服务端：单进程模式下服务端在别的部署进程里，"
               "或用 --process 选的是客户端一侧）\n";
    }

    // ---- 端到端
    out += "\n== 端到端（部署图驱动）==\n";
    AppendE2E(&out, e2e);

    // ---- 清理
    out += "\n== 清理（段与信号量的销毁是创建者负责）==\n";
    out += "  /dev/shm  装配前 " + std::to_string(shm.before) + " 条 keel 对象 -> 装配后 " +
           std::to_string(shm.after_assemble) + " 条（本进程建了 " +
           std::to_string(shm.created.size()) + " 条）-> 析构后 " +
           std::to_string(shm.after_cleanup) + " 条";
    if (shm.leaked.empty()) {
        out += "：本进程没有留下任何段或信号量\n";
        out += "            本进程建的：" + krt::Join(shm.created) + "\n";
    } else {
        out += "：⚠ 残留 " + std::to_string(shm.leaked.size()) + " 条：" + krt::Join(shm.leaked) +
               "\n";
        out += "            残留说明停机顺序被打断（Context 没析构就退出，例如被 SIGKILL）\n";
    }
    return out;
}

// ---------------------------------------------------------------- JSON 报告

std::string BuildRunJson(const Options& opts, const deploy::GraphSpec& graph,
                         const kr::LaunchPlan& plan, const RunReport& report, const E2E& e2e,
                         int stop_signal, const ShmDiff& shm) {
    const kr::ThreadBudget threads = kr::PlanThreads(plan, graph);
    const std::string label = SourceLabel(opts);

    std::string out = "{";
    out += "\"tool\":\"keel-run\",\"schema\":" + std::to_string(kJsonSchema);
    out += ",\"version\":" + JsonS(kVersion) + ",\"source\":" + JsonS(label);
    out += ",\"config\":" + JsonS(opts.config) + ",\"profile\":" + JsonS(opts.profile);
    out += ",\"profile_overrides\":[";
    for (size_t i = 0; i < report.overrides.size(); ++i) {
        const keel::Profile::Override& entry = report.overrides[i];
        if (i != 0) {
            out += ',';
        }
        out += "{\"component\":" + JsonS(entry.component) + ",\"field\":" + JsonS(entry.field) +
               ",\"from\":" + JsonS(entry.from) + ",\"to\":" + JsonS(entry.to) + "}";
    }
    out += "]";
    out += ",\"process_filter\":" + JsonS(opts.process);
    out += ",\"single_process_mode\":" + JsonB(plan.process_filter.empty());

    // 计划：逐字节复用 FormatPlanJson —— 与 --print-plan --json 是同一个对象。
    out += ",\"plan\":" + kr::FormatPlanJson(plan, graph, label);

    out += ",\"run\":{";
    out += "\"seconds_requested\":" + JsonI(opts.seconds);
    out += ",\"elapsed_s\":" + JsonF(report.elapsed_s);
    out += ",\"drain_ms\":" + JsonI(report.drain_waited_ms);
    out += ",\"drain_converged\":" + JsonB(report.drain_converged);
    out += ",\"stop\":\"" + std::string(stop_signal == 0 ? "deadline" : "signal") + "\"";
    out += ",\"signal\":" + JsonI(stop_signal);
    out += ",\"signal_name\":";
    out += stop_signal == 0 ? JsonS(std::string()) : JsonS(std::string(SignalName(stop_signal)));
    out += ",\"processes\":[";
    for (size_t i = 0; i < report.built_processes.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += JsonS(report.built_processes[i]);
    }
    out += "],\"threads\":{\"main\":" + std::to_string(threads.main) +
           ",\"scheduler\":" + std::to_string(threads.scheduler) +
           ",\"service_poll\":" + std::to_string(threads.service_poll) +
           ",\"total\":" + std::to_string(threads.total()) + "}";
    out += ",\"poll_rounds\":" + JsonU(report.poll_rounds);

    out += ",\"components\":[";
    for (size_t i = 0; i < plan.components.size() && i < report.stats.size(); ++i) {
        const size_t index = plan.components[i];
        const deploy::ComponentSpec& component = graph.components[index];
        const deploy::ScheduleBinding& binding = plan.schedule.bindings[index];
        const keel::Scheduler::Stats& stats = report.stats[i];
        const double p99_us = i < report.latency.size() && report.latency[i].count != 0
                                  ? static_cast<double>(report.latency[i].Quantile(0.99)) / 1000.0
                                  : 0.0;
        if (i != 0) {
            out += ',';
        }
        out += "{\"name\":" + JsonS(component.name);
        out += ",\"process\":" + JsonS(component.process);
        out += ",\"impl\":" + JsonS(i < report.impls.size() ? report.impls[i] : std::string("?"));
        out += ",\"period_ms\":" + JsonF(component.period_ms);
        out += ",\"steps\":" + JsonU(stats.steps);
        out += ",\"overruns\":" + JsonU(stats.overruns);
        out += ",\"mean_us\":" + JsonF(stats.mean_us());
        out += ",\"p99_us\":" + JsonF(p99_us);
        out += ",\"max_us\":" + JsonF(stats.max_us());
        out += ",\"mean_late_us\":" + JsonF(stats.mean_late_us());
        out += ",\"max_late_us\":" + JsonF(stats.max_late_us());
        out += ",\"core_requested\":" + JsonI(binding.core);
        out += ",\"core_actual\":" + JsonI(stats.core_actual);
        out += ",\"policy\":\"" + std::string(deploy::PolicyName(binding.policy)) + "\"";
        out += ",\"priority\":" + JsonI(binding.priority);
        out += ",\"priority_applied\":" + JsonB(stats.priority_applied);
        out += ",\"priority_at_create\":" + JsonB(stats.priority_at_create);
        out += ",\"priority_error\":" + JsonI(stats.priority_error);
        out += ",\"nice\":" + JsonI(binding.nice);
        out += ",\"nice_applied\":" + JsonB(stats.nice_applied);
        out += ",\"nice_error\":" + JsonI(stats.nice_error);
        out += ",\"create_error\":" + JsonI(stats.create_error);
        out += ",\"flow\":{";
        if (i < report.flow.size()) {
            for (size_t k = 0; k < report.flow[i].size(); ++k) {
                if (k != 0) {
                    out += ',';
                }
                out += JsonS(report.flow[i][k].first) + ":" + JsonU(report.flow[i][k].second);
            }
        }
        out += "}}";
    }
    out += "]";

    out += ",\"services\":[";
    for (size_t i = 0; i < report.services.size(); ++i) {
        const kr::Runtime::ServiceReport& service = report.services[i];
        if (i != 0) {
            out += ',';
        }
        out += "{\"name\":" + JsonS(service.name) + ",\"process\":" + JsonS(service.process) +
               ",\"handled\":" + JsonU(service.handled) +
               ",\"clients\":" + JsonU(static_cast<uint64_t>(service.clients)) +
               ",\"rejected\":" + JsonU(service.rejected) + "}";
    }
    out += "]";

    out += ",\"e2e\":{\"applicable\":" + JsonB(e2e.applicable) + ",\"sources\":[";
    for (size_t i = 0; i < e2e.source_names.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += JsonS(e2e.source_names[i]);
    }
    out += "],\"sinks\":[";
    for (size_t i = 0; i < e2e.sink_names.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += JsonS(e2e.sink_names[i]);
    }
    out += "],\"published\":" + JsonU(e2e.published);
    out += ",\"received\":" + JsonU(e2e.received);
    out += ",\"gaps\":" + JsonU(e2e.gaps);
    out += ",\"equal\":" + JsonB(e2e.applicable && e2e.published == e2e.received) + "}";

    out += ",\"shm\":{\"before\":" + JsonU(static_cast<uint64_t>(shm.before)) +
           ",\"after_assemble\":" + JsonU(static_cast<uint64_t>(shm.after_assemble)) +
           ",\"after_cleanup\":" + JsonU(static_cast<uint64_t>(shm.after_cleanup)) +
           ",\"created\":[";
    for (size_t i = 0; i < shm.created.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += JsonS(shm.created[i]);
    }
    out += "],\"leaked\":[";
    for (size_t i = 0; i < shm.leaked.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += JsonS(shm.leaked[i]);
    }
    out += "]}";

    out += ",\"metrics\":" +
           (report.metrics_json.empty() ? std::string("{}") : report.metrics_json);
    out += "}}";
    return out;
}

// ---------------------------------------------------------------- 实现解析
//
// 与 Runtime::Assemble 里的解析规则一致（先查 --component 绑定，再按同名查），
// 但**只查注册表**、不建任何段：--print-plan 是"看一眼"的命令，它不能碰共享内存。
// 这样 --print-plan 也是一个真正的预检：缺实现时它先报出来，而不是等真跑才失败。

void ResolveImplementations(const kr::LaunchPlan& plan, const deploy::GraphSpec& graph,
                            const std::map<std::string, std::string>& bindings,
                            const kr::ComponentRegistry& registry,
                            std::vector<std::string>* impls, std::vector<std::string>* missing) {
    impls->clear();
    missing->clear();
    for (const size_t index : plan.components) {
        const deploy::ComponentSpec& component = graph.components[index];
        std::string impl = component.name;
        const auto bound = bindings.find(component.name);
        if (bound != bindings.end()) {
            impl = bound->second;
        }
        if (registry.Find(impl) == nullptr) {
            missing->push_back(component.name + "（进程 " + component.process + "）-> \"" + impl +
                               "\"");
        }
        impls->push_back(impl);
    }
}

std::string ImplementationNote(const std::vector<std::string>& impls,
                               const std::vector<std::string>& missing) {
    if (!missing.empty()) {
        return "\n  实现      ⚠ 缺实现：" + krt::Join(missing) + "\n";
    }
    std::string text;
    for (size_t i = 0; i < impls.size(); ++i) {
        if (i != 0) {
            text += "、";
        }
        text += impls[i];
    }
    return "\n  实现      " + (impls.empty() ? std::string("（无）") : text) +
           "（全部已注册，--print-plan 不建段、不起线程）\n";
}

int ExitCodeFor(kr::ErrorKind kind) {
    switch (kind) {
        case kr::ErrorKind::kNone:
            return kExitOk;
        case kr::ErrorKind::kConfig:
            return kExitConfig;
        case kr::ErrorKind::kAssembly:
            return kExitAssembly;
        case kr::ErrorKind::kRuntime:
            return kExitRuntime;
    }
    return kExitRuntime;  // 未知分类按运行期错误处理：绝不把不知道的失败报成成功
}

void PrintComponents(const kr::ComponentRegistry& registry) {
    WriteStdout(std::string(kVersion) + " — 已注册的组件实现\n\n");
    std::string text;
    for (const std::string& name : registry.Names()) {
        text += "  " + name + "\n";
    }
    text += "\n注：camera / detector / tracker 是示例图（examples/full_stack.yaml）用的别名，\n";
    text += "    实现与 source / filter / sink 完全相同；改名不必改图：\n";
    text += "      keel-run --config <yaml> --component camera=source\n";
    WriteStdout(text);
}

// ---------------------------------------------------------------- 主流程

/// 排空窗口的结果：最后一次观测 + 等了多少毫秒 + 是否停在了"发布后的空窗"里。
struct DrainResult {
    E2E e2e;
    int waited_ms = 0;
    bool quiet = false;
};

/// 源组件的节拍（毫秒）。排空窗口靠它算"离下一次发布还有多久"；多个源取最短周期
/// （最紧的那条约束）。返回 0 = 无法判定（没有源，或 rate_hz 非法）。
int SourcePeriodMs(const deploy::GraphSpec& graph, const kr::LaunchPlan& plan) {
    int period_ms = 0;
    for (size_t i = 0; i < plan.components.size(); ++i) {
        const deploy::ComponentSpec& component = graph.components[plan.components[i]];
        if (!component.inputs.empty() || component.outputs.empty()) {
            continue;  // 不是纯源
        }
        const deploy::ScheduleBinding& binding = plan.schedule.bindings[plan.components[i]];
        const double ms = binding.rate_hz > 0.0 ? 1000.0 / binding.rate_hz : component.period_ms;
        const int rounded = static_cast<int>(ms + 0.5);
        if (rounded > 0 && (period_ms == 0 || rounded < period_ms)) {
            period_ms = rounded;
        }
    }
    return period_ms;
}

/// 排空窗口：停之前先让消费者把在飞帧取走，并且**停在一次发布之后的空窗里**。
///
/// 为什么必须这么麻烦：Stop() 会立刻冻结全部线程，停机瞬间还在环里的帧一定丢——
/// 这是"正好在 N 秒整停"的必然后果。只等"计数相等"不够，因为相等之后、Stop() 置
/// abort 之前的几微秒里，如果源线程**已经进了 Step**（它读到的是 Stop 之前的
/// `ShouldAbort()`），它仍会再发一帧；那帧永远没人收。实测这在 2 秒的跑里几十次
/// 就能撞上一次（源每拍要做一次同步服务调用，进拍后一百多微秒才发布）。
///
/// 解法不是"猜一个容差"，而是把停手对准相位：**先等一次发布，再等消费者追上，
/// 然后立刻停**。看到发布的那一刻，源线程刚跑完 Step、正要去等下一个周期，所以
/// 离下一次发布时间 = 一个完整周期减去"追上消费者花掉的时间"。只要这段时间还有
/// 余量（margin_ms），Stop() 就落在空窗中间，那几微秒的竞争窗口不再有任何
/// 在飞帧可以产生。这也正是产线上"停一条流水线"的正确时机：不要停在生产者
/// 正在生产的瞬间。
///
/// 前提是消费者的周期明显短于生产者（示例图 5 ms vs 40 ms）——这正是"下游按自己
/// 的节奏跟得上上游"的部署意图，而不是为了测试刻意凑的。
DrainResult DrainWindow(kr::Runtime& runtime, const deploy::GraphSpec& graph,
                        const kr::LaunchPlan& plan, int drain_ms) {
    DrainResult result;
    result.e2e = ComputeE2E(graph, plan, runtime.Flow());
    if (drain_ms <= 0 || !result.e2e.applicable) {
        return result;
    }
    const int period_ms = SourcePeriodMs(graph, plan);
    // 停手时离下一次发布至少还要留这么多毫秒。窗口本身是微秒级，留 1/4 个周期
    // （最多 10 ms）已经是几千倍的余量；周期未知时按 5 ms 保守处理。
    const int margin_ms = period_ms > 0 ? std::max(1, std::min(10, period_ms / 4)) : 5;

    uint64_t last_published = result.e2e.published;
    bool saw_publish = false;
    int since_publish_ms = 0;
    for (int waited = 0;; waited += kDrainSliceMs) {
        result.e2e = ComputeE2E(graph, plan, runtime.Flow());
        if (result.e2e.published != last_published) {
            last_published = result.e2e.published;
            saw_publish = true;
            since_publish_ms = 0;
        } else if (saw_publish) {
            since_publish_ms += kDrainSliceMs;
        }
        const bool equal = result.e2e.published != 0 && result.e2e.published == result.e2e.received;
        const bool room = period_ms <= 0 || since_publish_ms + margin_ms <= period_ms;
        if (saw_publish && equal && room) {
            result.waited_ms = waited;
            result.quiet = true;
            return result;
        }
        if (waited >= drain_ms) {
            result.waited_ms = drain_ms;
            return result;
        }
        if (g_stop_count >= 2) {
            result.waited_ms = waited;  // 第二次 Ctrl-C：别等空窗了，立刻停
            return result;
        }
        SleepMs(std::min(kDrainSliceMs, drain_ms - waited));
    }
}

int RunDeployment(const Options& opts, const kr::ComponentRegistry& registry) {
    // ---- 1. 读配置 ---------------------------------------------------------
    std::string text;
    std::string error;
    {
        std::FILE* file = std::fopen(opts.config.c_str(), "rb");
        if (file == nullptr) {
            Fail("打不开部署图 \"" + opts.config + "\"：" + std::strerror(errno));
            return kExitConfig;
        }
        char buffer[16384];
        while (true) {
            const size_t read = std::fread(buffer, 1, sizeof buffer, file);
            if (read != 0) {
                text.append(buffer, read);
            }
            if (read < sizeof buffer) {
                break;
            }
            if (text.size() > kMaxConfigBytes) {
                std::fclose(file);
                Fail("部署图超过 " + std::to_string(kMaxConfigBytes) + " 字节上限：" + opts.config);
                return kExitConfig;
            }
        }
        const bool failed = std::ferror(file) != 0;
        std::fclose(file);
        if (failed) {
            Fail("读部署图 \"" + opts.config + "\" 时出错");
            return kExitConfig;
        }
    }

    // ---- 2. 选 profile + 校验 ---------------------------------------------
    // Profile::Create 内部就是 ParseDeployment -> 选 profile -> 打补丁 -> Validate
    // （打补丁之后还会再 Validate 一次，见 profile.h 的三段式）。失败时 error 每行
    // 都以稳定错误码开头并带行列号，原样透出即可——不在这里重新组织措辞。
    std::optional<keel::Profile> profile;
    deploy::GraphSpec graph;
    if (keel::LooksLikeGraphBin(text.data(), text.size())) {
        if (keel::IsGraphBinV1(text.data(), text.size())) {
            Fail("KEELBIN1 是瘦格式，会丢掉调度与 LET 语义；请用 keel-gen 重新导出 KEELBIN2");
            return kExitConfig;
        }
        if (!keel::LoadGraph(reinterpret_cast<const uint8_t*>(text.data()), text.size(), &graph)) {
            Fail("二进制配置读不出来（KEELBIN2）");
            return kExitConfig;
        }
        const std::vector<deploy::Diagnostic> diagnostics = deploy::Validate(graph);
        if (deploy::HasError(diagnostics)) {
            WriteStderr("keel-run: 二进制配置不合法\n" + deploy::Format(diagnostics) + "\n");
            return kExitConfig;
        }
    } else {
        profile = keel::Profile::Create(text.c_str(), opts.profile.c_str(), &error);
        if (!profile.has_value()) {
            WriteStderr("keel-run: 部署配置不合法（" + opts.config + "）\n" + error + "\n");
            return kExitConfig;
        }
        graph = profile->graph();
    }
    if (!opts.shm_prefix.empty()) {
        for (char ch : opts.shm_prefix) {
            const bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
                            (ch >= '0' && ch <= '9') || ch == '_' || ch == '-';
            if (!ok) {
                Fail("--shm-prefix 只能是字母、数字、下划线和减号");
                return kExitUsage;
            }
        }
        keel::detail::SetShmPrefix(opts.shm_prefix);
    }
    // ---- 3. --component 的图名必须是图里的组件 ------------------------------
    // 拼错的组件名如果被静默忽略，运维会以为"已经换实现了"而其实没换——这类
    // "指令无效果"比报错危险得多，所以在能判定的时候一定判定。
    for (const auto& entry : opts.bindings) {
        bool found = false;
        for (const deploy::ComponentSpec& component : graph.components) {
            if (component.name == entry.first) {
                found = true;
                break;
            }
        }
        if (!found) {
            std::vector<std::string> names;
            names.reserve(graph.components.size());
            for (const deploy::ComponentSpec& component : graph.components) {
                names.push_back(component.name);
            }
            Fail("--component 里的组件名 \"" + entry.first + "\" 不在部署图里；可用组件：" +
                 krt::Join(names));
            return kExitUsage;
        }
    }

    // ---- 4. 启动计划 -------------------------------------------------------
    // 宿主事实探测一次、用在同一份计划与装配上：核数变了计划就会变，
    // 打印的计划与真跑的计划必须基于同一次探测。
    const deploy::ExecutorHost host = keel::QueryExecutorHost();
    const kr::LaunchPlan plan = kr::BuildLaunchPlan(graph, opts.process, host);
    if (deploy::HasError(plan.diagnostics)) {
        WriteStderr("keel-run: 启动计划有 error 级诊断，拒绝启动（" + opts.config + "）\n" +
                    deploy::Format(plan.diagnostics) + "\n");
        return kExitConfig;
    }

    // ---- 5. 实现解析（只查注册表） -----------------------------------------
    std::vector<std::string> impls;
    std::vector<std::string> missing;
    ResolveImplementations(plan, graph, opts.bindings, registry, &impls, &missing);

    // ---- 6. --print-plan：只打印，不建段 -----------------------------------
    if (opts.print_plan) {
        const std::string label = SourceLabel(opts);
        if (opts.json) {
            WriteStdout(kr::FormatPlanJson(plan, graph, label) + "\n");
        } else {
            WriteStdout(kr::FormatPlanText(plan, graph, label));
            WriteStdout(ImplementationNote(impls, missing));
            WriteStdout("\n");
        }
        if (!missing.empty()) {
            // 计划本身没问题，但这份计划装配不起来：先让人看见计划，再用退出码
            // 说"别按这个跑"。--print-plan 因此是一次真正的预检。
            Fail("以下组件没有实现，真跑会以 4 退出：" + krt::Join(missing));
            return kExitAssembly;
        }
        return kExitOk;
    }
    if (!missing.empty()) {
        Fail("以下组件没有实现：" + krt::Join(missing) +
             "\n提示：--list-components 看注册表，--plugin <so> 加载插件，"
             "--component 图名=注册名 改名绑定");
        return kExitAssembly;
    }

    // ---- 7. 装配 -----------------------------------------------------------
    kr::RuntimeConfig config;
    config.graph = &graph;  // 必须比 Runtime 活得久（graph 在本函数栈上）
    config.registry = &registry;
    config.bindings = opts.bindings;
    config.process = opts.process;
    config.host = host;
    config.build_attempts = opts.attempts;
    config.reclaim_dead_segments = opts.reclaim_dead;
    config.lock_memory = opts.lock_memory;
    keel::AuthKeyring auth_keys;
    std::unique_ptr<keel::disc::Registry> discovery;
    if (!opts.auth_key_file.empty()) {
        std::ifstream in(opts.auth_key_file);
        if (!in) {
            Fail("打不开密钥文件 " + opts.auth_key_file);
            return kExitConfig;
        }
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') {
                continue;
            }
            std::istringstream row(line);
            std::string channel;
            std::string hex;
            std::string prev;
            row >> channel >> hex >> prev;
            if (channel == "epoch") {
                auth_keys.SetBootEpoch(std::strtoull(hex.c_str(), nullptr, 10));
                continue;
            }
            if (channel.empty() || !auth_keys.SetHex(channel, hex)) {
                Fail("密钥文件里有无法解析的行（需要：通道名 32位十六进制）");
                return kExitConfig;
            }
            if (!prev.empty()) {
                if (!auth_keys.SetPreviousHex(channel, prev)) {
                    Fail("密钥文件里上一把钥无法解析：" + channel);
                    return kExitConfig;
                }
                auth_keys.EnableKeyId(channel, 1);
            }
        }
        config.auth_keys = &auth_keys;
    }
    if (opts.discovery) {
        discovery = keel::disc::Registry::OpenOrCreate("keel.disc");
        if (discovery == nullptr) {
            Fail("发现注册表打不开");
            return kExitAssembly;
        }
        config.discovery = discovery.get();
    }
    config.retry_delay = std::chrono::milliseconds(opts.retry_ms);
    config.retry_max_delay = std::chrono::milliseconds(std::max(opts.retry_ms * 8, 400));

    const std::vector<std::string> shm_before = ListKeelShm();
    std::unique_ptr<kr::Runtime> runtime;
    kr::Problem problem = kr::Runtime::Assemble(config, &runtime);
    if (!problem.ok()) {
        Fail(problem.message);
        return ExitCodeFor(problem.kind);
    }
    // 装配后立刻拍一张：这一瞬间新出现的 keel 对象只可能是本进程建的
    // （Context::Build 在装配线程里同步完成，见上面的归因说明）。
    const std::vector<std::string> shm_assembled = ListKeelShm();
    std::unique_ptr<keel::net::UdpRelay> udp_relay;
    if (graph.transport == deploy::GraphSpec::TransportKind::kUdp) {
        udp_relay.reset(new keel::net::UdpRelay());
        std::string relay_error;
        if (graph.udp_peer.empty()) {
            Fail("transport: udp 需要 peer");
            runtime->Stop();
            runtime.reset();
            return kExitAssembly;
        }
        if (!udp_relay->Start(graph, *runtime, &relay_error)) {
            Fail(relay_error.empty() ? "UDP 转发起不来" : relay_error);
            runtime->Stop();
            runtime.reset();
            return kExitAssembly;
        }
    }
    std::unique_ptr<keel::net::QuicRelay> quic_relay;
    std::unique_ptr<keel::net::RdmaRelay> rdma_relay;
    if (graph.transport == deploy::GraphSpec::TransportKind::kQuic) {
        quic_relay.reset(new keel::net::QuicRelay());
        std::string quic_error;
        if (!quic_relay->Start(graph, *runtime, &quic_error)) {
            Fail(quic_error.empty() ? "QUIC 传输出错" : quic_error);
            runtime->Stop();
            runtime.reset();
            return kExitAssembly;
        }
    } else if (graph.transport == deploy::GraphSpec::TransportKind::kRdma) {
        rdma_relay.reset(new keel::net::RdmaRelay());
        std::string rdma_error;
        if (!rdma_relay->Start(graph, *runtime, &rdma_error)) {
            Fail(rdma_error.empty() ? "RDMA 传输出错" : rdma_error);
            runtime->Stop();
            runtime.reset();
            return kExitAssembly;
        }
    }

    std::atomic<bool> rtps_stop{false};
    std::thread rtps_thread;
    int rtps_fd = -1;
    const char* gw = std::getenv("KEEL_RTPS_GATEWAY");
    const bool rtps_on = graph.rtps_gateway || (gw != nullptr && gw[0] == '1');
    if (rtps_on) {
        rtps_fd = ::socket(AF_INET, SOCK_DGRAM, 0);
        int reuse = 1;
        if (rtps_fd >= 0) {
            ::setsockopt(rtps_fd, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof reuse);
        }
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_ANY);
        addr.sin_port = htons(7410);
        if (rtps_fd < 0 || ::bind(rtps_fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
            Fail("RTPS 网关绑端口失败");
            runtime->Stop();
            runtime.reset();
            return kExitAssembly;
        }
        ip_mreq membership{};
        membership.imr_multiaddr.s_addr = ::inet_addr("239.255.0.1");
        membership.imr_interface.s_addr = htonl(INADDR_ANY);
        ::setsockopt(rtps_fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof membership);
        rtps_thread = std::thread([&rtps_stop, rtps_fd, &graph, runtime_ptr = runtime.get()]() {
            std::array<uint8_t, 12> prefix{};
            prefix[0] = 0x01;
            prefix[1] = 0x0f;
            keel::net::RtpsSession session(prefix);
            keel::rtps::ParticipantProxyData self;
            self.guid_prefix = prefix;
            self.lease_duration.seconds = 10;
            sockaddr_in group{};
            group.sin_family = AF_INET;
            group.sin_addr.s_addr = ::inet_addr("239.255.0.1");
            group.sin_port = htons(7400);
            uint64_t sn = 1;
            int samples = 0;
            std::string last_topic;
            uint8_t sec_key[16]{};
            bool have_sec = false;
            if (const char* cert = std::getenv("KEEL_DDS_CERT"); cert != nullptr && cert[0] != '\0') {
                have_sec = keel::net::LoadCertKey(cert, sec_key, sizeof sec_key);
            }
            if (const char* psk = std::getenv("KEEL_RTPS_PSK"); psk != nullptr && std::strlen(psk) >= 16) {
                if (have_sec) {
                    uint8_t mixed[16];
                    if (keel::net::MixPskAndCert(reinterpret_cast<const uint8_t*>(psk), 16, sec_key,
                                                 mixed, sizeof mixed)) {
                        std::memcpy(sec_key, mixed, 16);
                    }
                } else {
                    std::memcpy(sec_key, psk, 16);
                    have_sec = true;
                }
            }
            auto last = std::chrono::steady_clock::now();
            auto strip_topic = [](std::string topic) {
                while (!topic.empty() && topic.front() == '/') {
                    topic.erase(topic.begin());
                }
                if (topic.rfind("rt/", 0) == 0) {
                    topic = topic.substr(3);
                }
                return topic;
            };
            auto publish_sample = [&](const std::vector<uint8_t>& sample) {
                if (runtime_ptr == nullptr || sample.empty()) {
                    return;
                }
                const std::string want = strip_topic(last_topic);
                for (const std::string& process : runtime_ptr->BuiltProcesses()) {
                    keel::Context* ctx = runtime_ptr->context_for(process);
                    if (ctx == nullptr) {
                        continue;
                    }
                    for (const deploy::ChannelSpec& channel : graph.channels) {
                        if (!want.empty() && strip_topic(channel.name) != want &&
                            channel.name != last_topic) {
                            continue;
                        }
                        keel::Publisher* publisher = ctx->publisher(channel.name.c_str());
                        if (publisher == nullptr) {
                            continue;
                        }
                        std::vector<uint8_t> frame(channel.payload_bytes, 0);
                        const size_t ncopy =
                            sample.size() < frame.size() ? sample.size() : frame.size();
                        if (ncopy != 0) {
                            std::memcpy(frame.data(), sample.data(), ncopy);
                        }
                        if (channel.header) {
                            publisher->Publish(sample.data(), sample.size());
                        } else {
                            publisher->Publish(frame.data(), frame.size());
                        }
                        return;
                    }
                }
                if (!keel::net::RosRequestTopic(last_topic)) {
                    return;
                }
                const std::string svc = keel::net::RosServiceName(last_topic);
                for (const deploy::ServiceSpec& service : graph.services) {
                    if (service.name != svc && svc.find(service.name) == std::string::npos) {
                        continue;
                    }
                    keel::ServiceOptions sopts;
                    sopts.name = service.name;
                    sopts.request_bytes = service.request_bytes;
                    sopts.response_bytes = service.response_bytes;
                    sopts.max_clients = service.max_clients == 0 ? 1 : service.max_clients;
                    auto client = keel::ServiceClient::Open(sopts);
                    if (!client.has_value()) {
                        return;
                    }
                    std::vector<uint8_t> req(sopts.request_bytes, 0);
                    const size_t ncopy = sample.size() < req.size() ? sample.size() : req.size();
                    if (ncopy != 0) {
                        std::memcpy(req.data(), sample.data(), ncopy);
                    }
                    std::vector<uint8_t> resp(sopts.response_bytes, 0);
                    (void)client->Call(req.data(), req.size(), resp.data(), resp.size(), 200000000ull);
                    return;
                }
            };
            while (!rtps_stop.load(std::memory_order_acquire)) {
                if (std::chrono::steady_clock::now() - last > std::chrono::milliseconds(200)) {
                    const auto spdp = session.Announce(self, sn++);
                    ::sendto(rtps_fd, spdp.data(), spdp.size(), 0,
                             reinterpret_cast<sockaddr*>(&group), sizeof group);
                    last = std::chrono::steady_clock::now();
                }
                pollfd pfd{};
                pfd.fd = rtps_fd;
                pfd.events = POLLIN;
                ::poll(&pfd, 1, 50);
                uint8_t buf[65535];
                const ssize_t n = ::recvfrom(rtps_fd, buf, sizeof buf, MSG_DONTWAIT, nullptr, nullptr);
                if (n > 0) {
                    const uint8_t* msg = buf;
                    size_t msg_n = static_cast<size_t>(n);
                    std::vector<uint8_t> plain;
                    if (have_sec && keel::net::UnwrapRtpsSecure(buf, msg_n, sec_key, 16, &plain)) {
                        msg = plain.data();
                        msg_n = plain.size();
                    }
                    session.NoteSpdp(msg, msg_n, 1);
                    keel::net::ParsedMessage parsed;
                    if (keel::net::ParseMessage(msg, msg_n, &parsed)) {
                        for (const auto& sm : parsed.submessages) {
                            if (sm.writer_id == keel::rtps::kEntityIdSedpPublicationsWriter) {
                                keel::net::EndpointDesc remote;
                                if (keel::net::RtpsSession::ParseSedpEndpoint(sm.payload, &remote) ||
                                    keel::net::RtpsSession::ParseSedpQos(sm.qos_bytes, &remote)) {
                                    last_topic = remote.topic;
                                    keel::net::EndpointDesc local = remote;
                                    local.writer = false;
                                    if (remote.has_reliability) {
                                        local.reliable = remote.reliable;
                                    }
                                    session.AddLocal(local);
                                    session.NoteRemote(remote);
                                }
                            }
                        }
                        std::vector<uint8_t> sample;
                        if (session.TakeSample(parsed, &sample) && !sample.empty()) {
                            ++samples;
                            publish_sample(sample);
                        }
                    }
                }
            }
            std::printf("rtps_gateway_samples=%d\n", samples);
        });
        std::printf("rtps_gateway=1\n");
    }

    // ---- 8. 起线程 ---------------------------------------------------------
    problem = runtime->Start();
    if (!problem.ok()) {
        Fail(problem.message);
        return ExitCodeFor(problem.kind);
    }

    // ---- 9. 跑到期或等到信号 -----------------------------------------------
    const auto started_at = std::chrono::steady_clock::now();
    const int stop_signal = WaitForStop(opts.seconds);

    // ---- 10. 排空窗口 + 停 -------------------------------------------------
    const DrainResult drained = DrainWindow(*runtime, graph, plan, opts.drain_ms);
    if (udp_relay != nullptr) {
        std::printf("udp_drops=%llu\n", static_cast<unsigned long long>(udp_relay->drops()));
        udp_relay->Stop();
    }
    if (quic_relay != nullptr) {
        quic_relay->Stop();
    }
    if (rdma_relay != nullptr) {
        rdma_relay->Stop();
    }
    rtps_stop.store(true, std::memory_order_release);
    if (rtps_thread.joinable()) {
        rtps_thread.join();
    }
    if (rtps_fd >= 0) {
        ::close(rtps_fd);
    }
    runtime->Stop();  // 置 abort -> join 每条调度线程（当前拍跑完）-> 停 Poll 线程
    const auto stopped_at = std::chrono::steady_clock::now();

    // ---- 11. 采集（必须在 runtime 析构之前：数字都在 Context/组件里）--------
    RunReport report;
    report.built_processes = runtime->BuiltProcesses();
    report.impls = runtime->impl_names();
    report.stats = runtime->Stats();
    report.flow = runtime->Flow();  // Stop 之后是冻结值：端到端判据用它
    report.latency = runtime->Latency();
    report.services = runtime->Services();
    report.metrics_json = runtime->MetricsJson();
    report.poll_rounds = runtime->PollRounds();
    if (profile.has_value()) {
        report.overrides = profile->overrides();
    }
    report.drain_converged = drained.quiet;
    report.drain_waited_ms = drained.waited_ms;
    report.elapsed_s =
        std::chrono::duration_cast<std::chrono::microseconds>(stopped_at - started_at).count() /
        1e6;
    const E2E e2e = ComputeE2E(graph, plan, report.flow);

    // ---- 12. 析构 = 清理段 ------------------------------------------------
    // 顺序不可交换（runtime.h 的契约）：Stop 之后才析构；析构里 Context 先于
    // 组件之后销毁，shm_unlink / sem_unlink 在这里发生。
    runtime.reset();
    const ShmDiff shm = DiffShm(shm_before, shm_assembled, ListKeelShm());

    // ---- 13. 报告 ---------------------------------------------------------
    if (opts.json) {
        WriteStdout(BuildRunJson(opts, graph, plan, report, e2e, stop_signal, shm) + "\n");
    } else {
        WriteStdout(BuildRunText(opts, graph, plan, report, e2e, stop_signal, shm));
    }

    // ---- 14. 退出码 -------------------------------------------------------
    // 端到端不一致默认只报告不判死：latest 通道按设计丢帧，"少了帧"不一定是故障。
    // --require-e2e 才把它升级成运行期错误（不适用时不算不一致）。
    if (opts.require_e2e && e2e.applicable && e2e.published != e2e.received) {
        return kExitRuntime;
    }
    return kExitOk;
}

bool LoadGraphForSupervise(const Options& opts, deploy::GraphSpec* graph, std::string* error) {
    std::FILE* file = std::fopen(opts.config.c_str(), "rb");
    if (file == nullptr) {
        *error = "打不开部署图 \"" + opts.config + "\"";
        return false;
    }
    std::string text;
    char buffer[16384];
    while (true) {
        const size_t read = std::fread(buffer, 1, sizeof buffer, file);
        if (read != 0) {
            text.append(buffer, read);
        }
        if (read < sizeof buffer) {
            break;
        }
    }
    std::fclose(file);
    if (keel::LooksLikeGraphBin(text.data(), text.size())) {
        if (keel::IsGraphBinV1(text.data(), text.size())) {
            *error = "KEELBIN1 是瘦格式，会丢掉调度与 LET 语义；请用 keel-gen 重新导出 KEELBIN2";
            return false;
        }
        if (!keel::LoadGraph(reinterpret_cast<const uint8_t*>(text.data()), text.size(), graph)) {
            *error = "二进制配置读不出来（KEELBIN2）";
            return false;
        }
        return true;
    }
    auto profile = keel::Profile::Create(text.c_str(), opts.profile.c_str(), error);
    if (!profile.has_value()) {
        return false;
    }
    *graph = profile->graph();
    return true;
}

int RunSupervise(int argc, char** argv, const Options& opts) {
    deploy::GraphSpec graph;
    std::string error;
    if (!LoadGraphForSupervise(opts, &graph, &error)) {
        Fail(error);
        return kExitConfig;
    }
    std::vector<std::string> processes;
    std::set<std::string> seen;
    for (const deploy::ComponentSpec& component : graph.components) {
        if (seen.insert(component.process).second) {
            processes.push_back(component.process);
        }
    }
    if (processes.empty()) {
        Fail("--supervise 的部署图里没有进程");
        return kExitConfig;
    }
    const int restart_limit = graph.supervise_restarts;
    struct Child {
        std::string process;
        pid_t pid = -1;
        int restarts = 0;
    };
    auto spawn = [&](const std::string& process) -> pid_t {
        const pid_t pid = ::fork();
        if (pid != 0) {
            return pid;
        }
        std::vector<std::string> args;
        args.emplace_back(argv[0]);
        bool saw_attempts = false;
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--supervise") {
                continue;
            }
            if (arg == "--process" && i + 1 < argc) {
                ++i;
                continue;
            }
            if (arg.compare(0, 10, "--process=") == 0) {
                continue;
            }
            if (arg == "--attempts" || arg.compare(0, 11, "--attempts=") == 0) {
                saw_attempts = true;
            }
            args.push_back(arg);
        }
        args.push_back("--process");
        args.push_back(process);
        // 两个子进程同时起，客户端可能比服务端先装配。默认 attempts=1 会立刻失败。
        if (!saw_attempts) {
            args.push_back("--attempts");
            args.push_back("40");
        }
        std::vector<char*> raw;
        raw.reserve(args.size() + 1);
        for (std::string& item : args) {
            raw.push_back(item.data());
        }
        raw.push_back(nullptr);
        ::execv("/proc/self/exe", raw.data());
        _exit(127);
    };
    std::vector<Child> children;
    for (const std::string& process : processes) {
        Child child;
        child.process = process;
        child.pid = spawn(process);
        if (child.pid < 0) {
            Fail("fork 失败");
            return kExitAssembly;
        }
        children.push_back(child);
    }
    int worst = kExitOk;
    size_t alive = children.size();
    while (alive > 0) {
        if (g_stop_signal != 0) {
            for (Child& child : children) {
                if (child.pid > 0) {
                    ::kill(child.pid, SIGTERM);
                }
            }
        }
        int status = 0;
        const pid_t pid = ::waitpid(-1, &status, 0);
        if (pid < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (Child& child : children) {
            if (child.pid != pid) {
                continue;
            }
            child.pid = -1;
            const int code = WIFEXITED(status) ? WEXITSTATUS(status) : kExitRuntime;
            if (code != 0 && code > worst) {
                worst = code;
            }
            if (g_stop_signal == 0 && code != 0 && child.restarts < restart_limit) {
                ++child.restarts;
                child.pid = spawn(child.process);
                if (child.pid > 0) {
                    break;
                }
            }
            --alive;
            break;
        }
    }
    return g_stop_signal != 0 ? kExitOk : worst;
}

int Run(const Options& opts) {
    // ---- 注册表：内置实现 + 插件 -------------------------------------------
    kr::ComponentRegistry registry = kr::BuiltInRegistry();
    for (const std::string& plugin : opts.plugins) {
        std::string error;
        if (!kr::LoadPlugin(plugin, &registry, &error)) {
            Fail(error);
            return kExitAssembly;
        }
    }
    if (opts.list_components) {
        PrintComponents(registry);
        return kExitOk;
    }
    if (opts.config.empty()) {
        Fail("缺少 --config <yaml>");
        PrintUsage(stderr);
        return kExitUsage;
    }
    return RunDeployment(opts, registry);
}

}  // namespace

int main(int argc, char** argv) {
    // 管道提前关闭（`keel-run ... | head`）不是错误，不要死在 SIGPIPE 上。
    (void)::signal(SIGPIPE, SIG_IGN);

    Options opts;
    int exit_code = kExitUsage;
    if (!ParseArgs(argc, argv, &opts, &exit_code)) {
        return exit_code;
    }
    if (opts.help) {
        PrintUsage(stdout);
        return kExitOk;
    }
    if (opts.version) {
        WriteStdout(std::string(kVersion) + "\n");
        return kExitOk;
    }

    // 信号处理要在装配之前装好：装配本身可能阻塞（重试等对端进程），
    // 那段时间里 Ctrl-C 同样必须能停下来。
    InstallStopHandlers();
    if (opts.supervise && opts.process.empty()) {
        return RunSupervise(argc, argv, opts);
    }
    return Run(opts);
}
