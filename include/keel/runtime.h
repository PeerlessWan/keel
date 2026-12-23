// Keel 运行期装配：从「部署图」到「真在跑的进程」（header-only）。
//
// 这个文件回答一个问题：一份部署图已经通过 `deploy::Validate`，接下来**谁**把它
// 变成线程、共享内存段与服务端？
//
// 在它之前，链上的每一段都在、都各自有测试，但没有任何一段代码把它们串起来：
//
//     yaml::ParseDeployment ─┐
//     Profile::Create       ─┼─> deploy::GraphSpec ──> deploy::Validate
//                           │                               │
//                           │                               v
//                           │            keel::BuildSchedulePlan（executor_plan.h）
//                           │                               │
//                           │                               v
//                           │                     vector<ScheduleConfig>
//                           v                               │
//                Context::Build（建段 / 建服务端）           v
//                           │                        Scheduler（每组件一条线程）
//                           └──────────────┬────────────────┘
//                                          v
//                                   本文件：组装 + 生命周期
//
// 为什么它必须在头文件里、而不是 keel-run 的 main：装配顺序与停机顺序是**契约**
// （服务端先建、发布端先建段、组件先于 Context 销毁），任何第三个程序（以后的服务
// 管理器、集成测试、keel-cli 的 dry-run）都会用到同一套顺序。把它写进 main 就等于
// 把契约锁进一个可执行文件里。
//
// ================================================================ 组件从哪来
//
// 部署图里只有组件名、周期、输入输出——**没有代码**。所以必须有一步"名字 → 实现"
// 的解析。本文件的答案是**注册表**（`ComponentRegistry`），三条来源合并使用：
//
//   1. `BuiltInRegistry()`：随库附带的最小示例实现。`source` / `filter` / `sink`
//      是角色名，示例图里的 `camera` / `detector` / `tracker` 是同一批实现注册的
//      别名。它们不是玩具：每个都真的解析端口、读帧、写帧、记分位，端到端测试就是
//      靠它们证明"数据真的从 source 流到了 sink"（三条通道的 hops/value 逐跳变化）。
//   2. `LoadPlugin(path)`：dlopen 一个 .so，先校验 ABI 版本与布局指纹
//      （`keel_runtime_plugin_abi` / `keel_runtime_plugin_layout`），再调它的
//      `keel_runtime_register(reg)`，由插件注册自己的组件。这是**生产组件的
//      正路**：组件代码在它自己的仓库里，部署图在运维手里，两者只共享"组件名"和
//      "插件 ABI 版本"这两个契约（`tools/keel_run_plugin_demo.cc` 是一个能真的
//      `--plugin` 进示例图的可编译样例；`tests/keel_run_test.sh` 用它把这条动态加载
//      路径连同四种失败形态一起跑一遍）。
//   3. `RuntimeConfig::bindings`（CLI 的 `--component 图名=实现名`）：把图里的名字
//      重定向到任意已注册实现。它让"图里叫 camera、实现叫 source"这种改名不必改图，
//      也让同一份图能用两种实现做 A/B（测试就是这么验证插件真的被加载了）。
//
// 解析**先于**任何建段动作：缺实现时进程一个段都不该碰——否则要么留下残留，要么
// 让下一次启动踩到"同名段已存在"，而这正是最难排查的一类启动失败。
//
// ================================================================ 进程过滤
//
// 部署图的 `process` 字段是**部署边界**。两种模式：
//
//   * `--process NAME`（单进程模式）：只 Build NAME 这一个部署进程，只起它的组件。
//     其余组件"属于别的进程"，本进程完全不碰——它们的段由那些进程自己建。这是
//     产线上"每个进程各自 exec 一次 keel-run"的形态。
//   * 不给 `--process`（单机模式）：本进程给**每个**部署进程各 Build 一个 `Context`
//     （一个 OS 进程里可以有多个 Context），全部组件由同一个 Scheduler 驱动。段与
//     服务的所有权仍然严格按图：一条通道的发布者只属于一个 Context，一个服务的
//     服务端也只属于一个 Context。这条路径是"一台机器上把整张图跑起来"的开发/联调
//     形态，也是"同一份图既能单机验证、又能分进程部署"的依据。
//
// ================================================================ 启动顺序
//
// 两个硬约束来自下面两层：
//   * `Subscriber::Open` 要求段已存在 → **发布者所在进程必须先 Build**；
//   * `ServiceClient::Open` 要求 resp 段与唤醒信号量已存在 → **服务端所在进程必须
//     先 Build**（service.h 的文件头写明了这个生命周期）。
//
// 于是 `BuildLaunchPlan` 把进程按这两类边做拓扑排序（Kahn，同层按声明顺序，结果
// 稳定可复现），装配按这个顺序逐个 Build。跨进程成环时拓扑排序给不出顺序：记一条
// `W_RUN_PROCESS_CYCLE`，按声明顺序试，并在 Build 失败时**重试整轮**
// （`RuntimeConfig::build_attempts`）。真实部署里对端进程可能正在启动，重试是唯一
// 正确的做法；同一个 launcher 里成环则重试会停在"这一轮没有任何进展"，那时报告
// 最后一次的真实 Build 诊断，不猜原因。
//
// ================================================================ 优雅停机
//
// 顺序是契约，反过来就会崩：
//
//     Stop():    置 abort 标志 → Scheduler::Stop()（join 每条线程，当前拍跑完为止）
//                → 停服务 Poll 线程
//     ~Runtime:  销毁 Scheduler（连带组件）→ 销毁 Context（连带 Publisher /
//                Subscriber / ServiceServer / ServiceClient）
//
// 段与信号量的销毁是**创建者负责**（pal/shm.h、pal/notify.h 的契约）：Context 析构
// 时发布端与创建者一侧的对象跟着析构 → `shm_unlink` / `sem_unlink`。因此"正常退出后
// /dev/shm 无残留"是这套顺序的直接结果，而不是额外清理出来的。反过来，先销毁
// Context 再停线程会让实时线程读到已经 munmap 的段。
//
// ================================================================ 用法
//
//     ComponentRegistry registry = BuiltInRegistry();
//     LoadPlugin(so_path, &registry, &error);          // 可选的插件
//
//     RuntimeConfig config;
//     config.graph = &graph;                           // 必须比 Runtime 活得久
//     config.registry = &registry;
//     config.process = "perception";                   // 空 = 单机模式
//     std::unique_ptr<Runtime> runtime;
//     if (!(problem = Runtime::Assemble(config, &runtime)).ok()) { ... 拒绝启动 ... }
//     runtime->Start();
//     ... 跑 N 秒 / 等 SIGINT ...
//     runtime->Stop();
//     for (const Scheduler::Stats& stats : runtime->Stats()) { ... }
//     runtime->MetricsJson();                          // 指标
//     // runtime 析构 = 段清干净

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#if defined(__linux__) || defined(__unix__)
#include <dlfcn.h>  // 组件插件：dlopen / dlsym（LoadPlugin）
#endif
#if defined(__linux__)
#include <sched.h>
#endif

// cdr.h 在这里被包含进来，是为了**在宿主可执行文件里生成那个跨 DSO 单例锚点**
// （`cdr::detail::GetRegistry()` 的 `extern "C"` 探针，见 keel/dso.h）：只有它真的
// 被编进宿主，`LoadPlugin` 才能用 `dlsym(RTLD_DEFAULT, ...)` 确认插件会绑定到同一
// 张 CDR 类型表。不含它等于"这个宿主永远拒绝加载插件"，那是更糟的失败方式。
#include "keel/cdr.h"
#include "keel/clock_health.h"
#include "keel/context.h"
#include "keel/deployment.h"
#include "keel/dso.h"
#include "keel/executor_plan.h"
#include "keel/metrics.h"
#include "keel/graph.h"
#include "keel/let.h"
#include "keel/let_epoch.h"
#include "keel/pal/clock.h"
#include "keel/pal/rt.h"
#include "keel/pool.h"
#include "keel/scheduler.h"
#include "keel/service.h"

namespace keel::runtime {

// ---------------------------------------------------------------- 错误分类

/// 装配/运行失败的**分类**，直接对应 CLI 退出码。
///
/// 为什么不是"返回 bool + 一个字符串"：调用方需要区分"配置写错了（改文件）"、
/// "装不起来（查环境/依赖）"、"跑起来之后出错（查运行日志）"——三者的下一步动作
/// 完全不同，让调用方去嗅探字符串是最容易写错的那种接口。
enum class ErrorKind {
    kNone,      // 没有错误
    kConfig,    // 部署图/参数不合法（对应退出码 3）
    kAssembly,  // 装配失败：缺实现、建段失败、调度器起不来（退出码 4）
    kRuntime,   // 已经跑起来之后的错误（退出码 5）
};

struct Problem {
    ErrorKind kind = ErrorKind::kNone;
    std::string message;

    bool ok() const { return kind == ErrorKind::kNone; }
};

namespace runtime_detail {

inline bool Fail(std::string* error, const std::string& message) {
    if (error != nullptr) {
        *error = message;
    }
    return false;
}

/// POSIX 单调时钟，与 Scheduler/Executor 同一条时间轴（steady_clock）。
inline uint64_t NowNs() {
    return ::keel::detail::SteadyNs();
}

/// JSON 字符串转义。只处理规范要求的那些字符：控制字符输出 \u00XX。
inline std::string JsonQuote(const std::string& text) {
    std::string out;
    out.reserve(text.size() + 2);
    out.push_back('"');
    for (const char ch : text) {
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
                    char escape[8];
                    std::snprintf(escape, sizeof(escape), "\\u%04x", static_cast<unsigned>(byte));
                    out += escape;
                } else {
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
    return out;
}

/// 逗号分隔的列表（空表输出"（无）"），与 context.h 的同一风格。
inline std::string Join(const std::vector<std::string>& items) {
    if (items.empty()) {
        return "（无）";
    }
    std::string text;
    for (size_t i = 0; i < items.size(); ++i) {
        if (i != 0) {
            text += "、";
        }
        text += items[i];
    }
    return text;
}

/// 64 位数值的定宽十六进制写法（布局指纹的诊断用；不用流，避免 <iomanip> 与格式漂移）。
inline std::string Hex64(uint64_t value) {
    char text[32];
    std::snprintf(text, sizeof(text), "0x%016llx", static_cast<unsigned long long>(value));
    return std::string(text);
}

/// 宿主是否把 keel 的**进程级单例**导出到了全局动态符号表（见 keel/dso.h）。
///
/// 返回缺失的锚点符号名（空表 = 都可见）。`dlsym(RTLD_DEFAULT, ...)` 查的是主程序
/// 及其依赖的 `.dynsym`：宿主用 `-rdynamic` / CMake `ENABLE_EXPORTS` 链接时，两个
/// `extern "C"` 锚点就在里面；否则不在——而插件的 inline 代码正是靠这张表找到宿主
/// 那一份单例的。缺了它，`detail::Counters()` / `cdr::detail::GetRegistry()` 在插件
/// 里各自变成私有副本，`LoadPlugin` 必须**拒绝**而不是让它静默分家。
inline std::vector<std::string> MissingSingletonAnchors() {
#if defined(__linux__) || defined(__unix__)
    std::vector<std::string> missing;
    for (const char* name : {keel::dso::kLoanCountersAnchor, keel::dso::kCdrRegistryAnchor}) {
        if (::dlsym(RTLD_DEFAULT, name) == nullptr) {
            missing.emplace_back(name);
        }
    }
    return missing;
#else
    return {};
#endif
}

}  // namespace runtime_detail

// ---------------------------------------------------------------- 组件注册表

/// 一个组件实例的构建输入。
///
/// 为什么把 `deploy::ComponentSpec` 交出去：图上这个组件的**通道名、周期、名字**
/// 是它唯一能知道的部署信息。把名字写死在实现里（`Publish("scan")`）在示例里好看，
/// 在真实部署里等于每换一个图就要改代码；而"按图上的名字访问"让同一个实现能出现在
/// 任意一张图里——严格 Build 的访问清单也正是从图上推出来的（见 `Runtime::Assemble`）。
///
/// `services` 是本组件在 `ServiceSpec::clients` 里出现的那些服务：它们才是这个组件
/// **有权限**调用的服务（Context 会对越权调用返回 kNotClient，但装配期就知道更好）。
struct ComponentBuildInput {
    const deploy::ComponentSpec& spec;
    ComponentContext& ctx;
    std::string process;
    std::vector<const deploy::ServiceSpec*> services;

    /// 工厂失败时的诊断出口（可为 nullptr）。返回 nullptr 之前写一句话，调用方会
    /// 把它连同组件名/实现名一起报出来。
    std::string* error = nullptr;
};

using ComponentFactory = std::function<std::unique_ptr<Component>(const ComponentBuildInput&)>;

/// 组件名 → 工厂。名字是**运行时契约**：部署图只写名字，代码注册名字。
///
/// 同名重复注册是错误（而不是"后者覆盖"）：两张图/两个插件各自注册 `camera` 时，
/// 覆盖会让"跑的是哪个 camera"取决于链接顺序，那是无法从日志复现的故障。
class ComponentRegistry {
public:
    bool Register(std::string name, ComponentFactory factory, std::string* error = nullptr) {
        if (name.empty()) {
            return runtime_detail::Fail(error, "组件名不能为空");
        }
        if (!factory) {
            return runtime_detail::Fail(error, "组件 \"" + name + "\" 的工厂是空的");
        }
        if (!factories_.emplace(name, std::move(factory)).second) {
            return runtime_detail::Fail(error,
                                        "组件 \"" + name +
                                            "\" 被注册了两次；同名组件必须只有一个实现"
                                            "（不同实现请用不同名字 + --component 绑定）");
        }
        return true;
    }

    /// 查找工厂；未注册返回 nullptr（调用方负责报"缺实现"并列出可用名字）。
    const ComponentFactory* Find(const std::string& name) const {
        const auto found = factories_.find(name);
        return found == factories_.end() ? nullptr : &found->second;
    }

    std::vector<std::string> Names() const {
        std::vector<std::string> names;
        names.reserve(factories_.size());
        for (const auto& entry : factories_) {
            names.push_back(entry.first);
        }
        return names;
    }

    size_t size() const { return factories_.size(); }

private:
    std::map<std::string, ComponentFactory> factories_;
};

namespace runtime_detail {

/// 本进程看到的几个关键尺寸。布局指纹不符时把它打出来，让运维/开发者一眼看到
/// "这两个结构体在本进程里是多大"，而不是只拿到两个无法解读的哈希。
inline std::string PluginLayoutSummary() {
    return "sizeof(ComponentBuildInput)=" + std::to_string(sizeof(ComponentBuildInput)) +
           " alignof=" + std::to_string(alignof(ComponentBuildInput)) +
           "，sizeof(ComponentRegistry)=" + std::to_string(sizeof(ComponentRegistry)) +
           " alignof=" + std::to_string(alignof(ComponentRegistry)) +
           "，sizeof(deploy::ComponentSpec)=" + std::to_string(sizeof(deploy::ComponentSpec));
}

}  // namespace runtime_detail

/// 随库附带的示例实现。注册名见下方实现处的说明。
ComponentRegistry BuiltInRegistry();

/// 插件 ABI 版本（**手工**递增的那一半）。插件用 `keel_runtime_plugin_abi()` 报出它
/// 编译时看到的这一个值，`LoadPlugin` 与自己的比，不相等就**拒绝加载**。
///
/// 为什么版本是必需的，而不是可选的自报家门：插件与主程序各自编译一次，共享的
/// 只有头文件。下面这些全是 ABI，不是"源码兼容"就能糊过去的：
///   * `Component` 的虚表布局（加一个虚函数就整体错位）；
///   * `ComponentContext` 的虚表布局（组件每拍都通过它访问数据面）；
///   * `ComponentBuildInput` / `deploy::ComponentSpec` 的字段偏移；
///   * `ComponentRegistry` 的布局（插件会直接调用它的 `Register`）。
/// 头文件改了一处而插件没重编，`Step()` 就跳到别的槽位上去了——那是 UB，不是
/// "加载失败"。所以版本检查必须发生在**调用插件代码之前**（注册函数一执行就在写
/// 注册表），而"没有导出 ABI 符号"的插件（本约定之前编译的）一律拒绝：
/// 在这里"可能兼容"等价于"可能 UB"。
///
/// 它现在与下面的 `kPluginLayoutFingerprint` **分工**：
///   * 数据布局（sizeof / alignof / 字段偏移）由指纹**自动**覆盖：加一个字段却
///     忘了递增这个数字，旧插件照样会被拒绝（见下一节的组成与边界）；
///   * 指纹覆盖不到的仍然靠它：**虚表布局**（加/删/换序虚函数不改变 sizeof）、
///     同尺寸字段换类型（`uint32_t` → `float`）、枚举值与字段语义的变化。
///
/// 升级规则（收窄之后）：**改变虚表布局或跨模块语义**时递增它。纯数据布局改动
/// 不必再靠人记得——但递增也不会错，指纹里也包含这个数字。
constexpr uint64_t kPluginAbi = 1;

// ---------------------------------------------------------------- 布局指纹
//
// 为什么要有指纹：`kPluginAbi` 是手写的。`ComponentBuildInput` 加一个字段却没人
// 记得 bump 时，旧插件会被放进来，然后按旧偏移读 `spec` / `error`——**静默 UB**。
// 版本号只能拦住"人记得改数字"的那一部分。
//
// 指纹是**编译期常量**：每个 DSO 用自己编译时看到的头文件算出同一个函数，值不同
// 就说明两边看到的布局不同。它不依赖运行期对象，也不需要插件额外报告什么——插件
// 导出的就是它编译时那个常量（`keel_runtime_plugin_layout()`）。
//
// 组成（全部进 FNV-1a）：
//   * magic 字符串 + 指纹算法版本（改算法本身的逃生口）；
//   * `kPluginAbi`（手工版本号也是输入之一）；
//   * 每个跨 DSO 类型的 sizeof / alignof；
//   * 每个字段的 **offsetof**（不是手写数字：字段换序后 offsetof 自动变）。
//
// 覆盖范围与边界（诚实版）：
//   * 加/删字段、改字段类型（尺寸/对齐随之变）、字段换序：只要 sizeof / alignof /
//     offsetof 有一个变了，指纹就变——**不需要**人记得 bump；
//   * 只改字段类型且 sizeof / alignof / 偏移都不变（`uint32_t` → `float`）：
//     **抓不住**，必须 bump `kPluginAbi`；
//   * 虚表布局（加一个虚函数不改变 sizeof）：**抓不住**，必须 bump `kPluginAbi`；
//   * 枚举值、字段含义等"布局没变但契约变了"：抓不住，必须 bump `kPluginAbi`。
//
// 为什么要压制 `-Winvalid-offsetof`：下面这些结构体含 std::string / vector / map，
// 按 C++17 [support.types.layout] 不是 standard-layout，offsetof 属于"条件支持"。
// GCC / Clang 对**非多态**类型都会给出真实偏移（本仓库只支持 Linux + GCC/Clang），
// 而"字段换序但 sizeof 不变"只有真实偏移抓得住；`tests/plugin_abi_test.cc` 会拿
// 真实对象的成员地址与每一条 offsetof 逐一比对，把这个前提钉死。没有这道检查，
// `int a; float b` -> `float b; int a` 这种改动就会被漏掉。
namespace runtime_detail {

constexpr uint64_t kLayoutFingerprintOffsetBasis = 14695981039346656037ull;
constexpr uint64_t kLayoutFingerprintPrime = 1099511628211ull;

constexpr uint64_t LayoutFingerprintMix(uint64_t hash, uint64_t value) {
    // 显式按小端逐字节混入：不同字节序的机器上同一个逻辑值得到同一个哈希，
    // 不会因为宿主/插件用了不同端序（虽然同一进程不可能）产生假差异。
    for (int byte = 0; byte < 8; ++byte) {
        hash ^= (value >> (byte * 8)) & 0xFFull;
        hash *= kLayoutFingerprintPrime;
    }
    return hash;
}

constexpr uint64_t LayoutFingerprintText(uint64_t hash, const char* text) {
    uint64_t length = 0;
    while (text[length] != '\0') {
        ++length;
    }
    // 长度参与哈希：否则 {"ab","c"} 与 {"a","bc"} 不可区分。
    hash = LayoutFingerprintMix(hash, length);
    for (uint64_t i = 0; i < length; ++i) {
        hash ^= static_cast<unsigned char>(text[i]);
        hash *= kLayoutFingerprintPrime;
    }
    return hash;
}

/// 一个跨 DSO 类型的形状。
struct PluginLayoutType {
    const char* name;
    uint64_t size;
    uint64_t align;
};

/// 一个字段在**真实结构体**里的偏移。必须来自 offsetof，不能手写数字。
struct PluginLayoutMember {
    const char* name;
    uint64_t offset;
};

/// 跨 DSO 的类型清单：插件会按值/按引用穿过这些类型，或者调用它们的 inline 方法。
///
/// 这张表只需要列类型名——sizeof/alignof 由编译器算，改布局自动反映；
/// 忘记往表里加**新类型**时不会报错，但新类型本来就不在旧插件的使用范围内。
inline constexpr PluginLayoutType kPluginLayoutTypes[] = {
    {"Component", sizeof(Component), alignof(Component)},
    {"ComponentContext", sizeof(ComponentContext), alignof(ComponentContext)},
    {"ComponentBuildInput", sizeof(ComponentBuildInput), alignof(ComponentBuildInput)},
    {"ComponentRegistry", sizeof(ComponentRegistry), alignof(ComponentRegistry)},
    {"ContextCallResult", sizeof(ContextCallResult), alignof(ContextCallResult)},
    {"deploy::ComponentSpec", sizeof(deploy::ComponentSpec), alignof(deploy::ComponentSpec)},
    {"deploy::ServiceSpec", sizeof(deploy::ServiceSpec), alignof(deploy::ServiceSpec)},
    {"deploy::TypeId", sizeof(deploy::TypeId), alignof(deploy::TypeId)},
    {"deploy::Delivery", sizeof(deploy::Delivery), alignof(deploy::Delivery)},
    {"dp::ReadStatus", sizeof(dp::ReadStatus), alignof(dp::ReadStatus)},
    {"Publisher", sizeof(Publisher), alignof(Publisher)},
    {"Subscriber", sizeof(Subscriber), alignof(Subscriber)},
    {"Counter", sizeof(Counter), alignof(Counter)},
    {"Histogram", sizeof(Histogram), alignof(Histogram)},
};

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Winvalid-offsetof"
#define KEEL_PLUGIN_LAYOUT_OFFSETOF(type, member) offsetof(type, member)
#else
// 取不到真实偏移的平台退回 0：指纹仍然覆盖 sizeof/alignof，但字段换序抓不住。
#define KEEL_PLUGIN_LAYOUT_OFFSETOF(type, member) 0
#endif

/// 插件工厂拿到的输入：字段换序会直接改变工厂里的读法。
inline constexpr PluginLayoutMember kComponentBuildInputMembers[] = {
    {"ComponentBuildInput::spec", KEEL_PLUGIN_LAYOUT_OFFSETOF(ComponentBuildInput, spec)},
    {"ComponentBuildInput::ctx", KEEL_PLUGIN_LAYOUT_OFFSETOF(ComponentBuildInput, ctx)},
    {"ComponentBuildInput::process", KEEL_PLUGIN_LAYOUT_OFFSETOF(ComponentBuildInput, process)},
    {"ComponentBuildInput::services", KEEL_PLUGIN_LAYOUT_OFFSETOF(ComponentBuildInput, services)},
    {"ComponentBuildInput::error", KEEL_PLUGIN_LAYOUT_OFFSETOF(ComponentBuildInput, error)},
};

/// 插件读得最多的部署结构：每个字段的偏移都是 ABI。
inline constexpr PluginLayoutMember kComponentSpecMembers[] = {
    {"deploy::ComponentSpec::name", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, name)},
    {"deploy::ComponentSpec::process", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, process)},
    {"deploy::ComponentSpec::inputs", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, inputs)},
    {"deploy::ComponentSpec::outputs", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, outputs)},
    {"deploy::ComponentSpec::let", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, let)},
    {"deploy::ComponentSpec::period_ms",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, period_ms)},
    {"deploy::ComponentSpec::wcet_us", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, wcet_us)},
    {"deploy::ComponentSpec::jitter_bound_ms",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, jitter_bound_ms)},
    {"deploy::ComponentSpec::input_delivery",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, input_delivery)},
    {"deploy::ComponentSpec::input_types",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, input_types)},
    {"deploy::ComponentSpec::output_types",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, output_types)},
    {"deploy::ComponentSpec::service_request_types",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, service_request_types)},
    {"deploy::ComponentSpec::service_response_types",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, service_response_types)},
    {"deploy::ComponentSpec::latency_ms",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ComponentSpec, latency_ms)},
};

inline constexpr PluginLayoutMember kServiceSpecMembers[] = {
    {"deploy::ServiceSpec::name", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, name)},
    {"deploy::ServiceSpec::server", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, server)},
    {"deploy::ServiceSpec::clients", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, clients)},
    {"deploy::ServiceSpec::request_bytes",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, request_bytes)},
    {"deploy::ServiceSpec::response_bytes",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, response_bytes)},
    {"deploy::ServiceSpec::max_clients",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, max_clients)},
    {"deploy::ServiceSpec::timeout_ns",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, timeout_ns)},
    {"deploy::ServiceSpec::request_type",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, request_type)},
    {"deploy::ServiceSpec::response_type",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, response_type)},
    {"deploy::ServiceSpec::method_id",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, method_id)},
    {"deploy::ServiceSpec::event_id", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::ServiceSpec, event_id)},
};

inline constexpr PluginLayoutMember kTypeIdMembers[] = {
    {"deploy::TypeId::layout_hash", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::TypeId, layout_hash)},
    {"deploy::TypeId::size", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::TypeId, size)},
    {"deploy::TypeId::name", KEEL_PLUGIN_LAYOUT_OFFSETOF(deploy::TypeId, name)},
};

/// `ctx.Call()` 按值跨模块返回的结构体：错位不会链接失败，只会读错状态。
inline constexpr PluginLayoutMember kContextCallResultMembers[] = {
    {"ContextCallResult::status", KEEL_PLUGIN_LAYOUT_OFFSETOF(ContextCallResult, status)},
    {"ContextCallResult::response_bytes",
     KEEL_PLUGIN_LAYOUT_OFFSETOF(ContextCallResult, response_bytes)},
};

#undef KEEL_PLUGIN_LAYOUT_OFFSETOF
#if defined(__GNUC__) || defined(__clang__)
#pragma GCC diagnostic pop
#endif

constexpr uint64_t LayoutFingerprintTypes(uint64_t hash, const PluginLayoutType* types,
                                          size_t count) {
    hash = LayoutFingerprintMix(hash, count);
    for (size_t i = 0; i < count; ++i) {
        hash = LayoutFingerprintText(hash, types[i].name);
        hash = LayoutFingerprintMix(hash, types[i].size);
        hash = LayoutFingerprintMix(hash, types[i].align);
    }
    return hash;
}

constexpr uint64_t LayoutFingerprintMembers(uint64_t hash, const PluginLayoutMember* members,
                                            size_t count) {
    hash = LayoutFingerprintMix(hash, count);
    for (size_t i = 0; i < count; ++i) {
        hash = LayoutFingerprintText(hash, members[i].name);
        hash = LayoutFingerprintMix(hash, members[i].offset);
    }
    return hash;
}

/// 布局指纹的算法本体。改算法时递增下面的算法版本号，让所有旧插件一起失效。
constexpr uint64_t PluginLayoutFingerprint() {
    uint64_t hash = kLayoutFingerprintOffsetBasis;
    hash = LayoutFingerprintText(hash, "keel.runtime.plugin.layout");
    hash = LayoutFingerprintMix(hash, 1);  // 指纹算法版本
    hash = LayoutFingerprintMix(hash, kPluginAbi);
    hash = LayoutFingerprintTypes(hash, kPluginLayoutTypes,
                                  sizeof(kPluginLayoutTypes) / sizeof(kPluginLayoutTypes[0]));
    hash = LayoutFingerprintMembers(
        hash, kComponentBuildInputMembers,
        sizeof(kComponentBuildInputMembers) / sizeof(kComponentBuildInputMembers[0]));
    hash =
        LayoutFingerprintMembers(hash, kComponentSpecMembers,
                                 sizeof(kComponentSpecMembers) / sizeof(kComponentSpecMembers[0]));
    hash = LayoutFingerprintMembers(hash, kServiceSpecMembers,
                                    sizeof(kServiceSpecMembers) / sizeof(kServiceSpecMembers[0]));
    hash = LayoutFingerprintMembers(hash, kTypeIdMembers,
                                    sizeof(kTypeIdMembers) / sizeof(kTypeIdMembers[0]));
    hash = LayoutFingerprintMembers(
        hash, kContextCallResultMembers,
        sizeof(kContextCallResultMembers) / sizeof(kContextCallResultMembers[0]));
    return hash;
}

}  // namespace runtime_detail

/// 本进程看到的布局指纹。插件导出的 `keel_runtime_plugin_layout()` 必须与它相等。
inline constexpr uint64_t kPluginLayoutFingerprint = runtime_detail::PluginLayoutFingerprint();

static_assert(kPluginLayoutFingerprint != 0, "布局指纹算法退化成了 0（FNV 初值/混入写错了）");

/// 插件入口符号（三个都必须导出，`extern "C"`，否则符号会被 C++ 名字修饰改掉）：
///   `extern "C" uint64_t keel_runtime_plugin_abi();`
///   `extern "C" uint64_t keel_runtime_plugin_layout();`
///   `extern "C" void keel_runtime_register(keel::runtime::ComponentRegistry&);`
using PluginAbiFn = uint64_t (*)();
using PluginLayoutFn = uint64_t (*)();
using PluginRegisterFn = void (*)(ComponentRegistry&);

/// dlopen 一个组件插件、校验 ABI、再让它注册组件。
///
/// 失败原因分八类，全部返回 false 且把完整诊断写进 `*error`（调用方按"装配失败"
/// 处理，即退出码 4）：
///
///   1. 插件不存在/不是可加载的 .so（dlopen 失败）；
///   2. 没有导出入口符号（不是 keel 插件）；
///   3. 没有导出 ABI 符号（ABI 约定之前的旧插件）；
///   4. ABI 版本不符（另一版头文件编的）；
///   5. 没有导出布局指纹符号（用本轮之前的头文件编的插件：有版本号但没有指纹）；
///   6. **布局指纹不符**：ABI 版本号可能相同，但 sizeof/alignof/字段偏移不同——
///      这正是"加了一个字段却忘了 bump kPluginAbi"的形态，也是本闸门存在的理由；
///   7. 宿主没有导出进程级单例（缺 `-rdynamic` / `ENABLE_EXPORTS`，见 keel/dso.h）：
///      放进来会得到"loan 计数各记一半、CDR 类型表各一份"的静默错误，所以拒绝；
///   8. **加载成功但一个组件都没注册**——`keel_runtime_register` 的签名是
///      `void(ComponentRegistry&)`（已发布的 ABI，不改），失败信息传不回来，所以
///      成败用"注册表 size 有没有变"判：没变就是失败。最常见的原因是同一个 .so 被
///      加载了两次（第二次的同名注册全部被拒），或者是插件要注册的组件名已经被
///      别的实现占用。**没有任何一种会退化成 UB**：1–7 全部发生在调用插件代码之前。
///
/// 一条**已知的判据边界**：判据只看 size，所以"注册了一半"（有的名字撞名被拒、
/// 有的成功）仍算加载成功——要拦住它必须知道插件**打算**注册哪些名字，那需要新的
/// 插件导出（会动 ABI），本轮不做。插件的 `Register` 失败原因应当打在它自己的
/// stderr 上（`tools/keel_run_plugin_demo.cc` 的 `RegisterOne` 就是这么做的）。
///
/// 线程安全：`LoadPlugin` 维护"已加载插件"的静态表，**不是**线程安全的；在起任何
/// 线程之前调用（keel-run 就是在读配置之前一次性加载完）。
///
/// 所有权：句柄归**进程**，永不 dlclose。理由是三样东西必须同时活着——
/// (1) `ComponentRegistry` 里的 `std::function` 持有插件的代码指针；
/// (2) 组件实例的虚表在插件里；
/// (3) 插件自己的静态数据（计数器、常量）在它被 dlclose 时就没了。
/// 一个正确的卸载点必须同时满足"注册表里不再引用它"且"所有实例已析构"，而在
/// `Runtime` 里这两个条件分别属于 `config.registry` 与 `scheduler_`——它们的生命
/// 周期由**调用方**决定，`LoadPlugin` 看不见。引用计数能解决，代价是把生命周期
/// 钩子塞进 `ComponentRegistry::Find`、工厂与每个实例：为了一个"进程运行中卸载
/// 插件"的用例去改公开接口不合算。所以这里选**进程级所有权**，代价是插件的 `.so`
/// 在退出前一直映射着（虚拟内存，不是 RSS 大户）。需要热更新的部署应该换进程
/// （exec 新版本），而不是在进程内换 .so。
///
/// 插件只需要 `include/keel/runtime.h`：它拿到的注册表对象由本进程创建，组件通过
/// `ComponentContext` 的虚函数访问数据面。数据面（`Publisher` / `Subscriber` /
/// `Counter` / `Histogram`）是纯头文件，但 `ComponentContext::NowNs()` 这类薄封装
/// 内部调 PAL（`pal::MonotonicNs()`），所以插件通常还要链接 `keel_pal`——链进去的
/// 是它自己那份副本，**PAL 不需要**宿主 `-rdynamic`。样例见
/// tools/keel_run_plugin_demo.cc：那份样例用 `-Wl,--no-undefined` 把"插件到底还
/// 缺哪个符号"变成链接期错误，而不是等到客户现场的 dlopen 才失败。
///
/// **但宿主仍然需要导出动态符号**：`detail::Counters()` / `cdr::detail::GetRegistry()`
/// 是 inline 函数里的 static，插件各编一份，靠 ELF 的 UNIQUE 符号只能在"宿主也导出
/// 了它"时合并。所以加载插件的宿主必须用 `-rdynamic`（CMake：
/// `set_target_properties(<host> PROPERTIES ENABLE_EXPORTS ON)`）。第 5 类失败就是
/// 为漏掉这一步准备的，实测与原理见 `include/keel/dso.h`。
bool LoadPlugin(const std::string& path, ComponentRegistry* registry, std::string* error);

// ---------------------------------------------------------------- 组件侧自检

/// 组件可选实现的自检接口：报告自己的数据流计数与每拍耗时分位。
///
/// 为什么不在 `keel::Component` 上加虚函数：那是公开接口，加一个纯虚函数会打断所有
/// 既有实现（examples/ 与 tests/ 里 8 个使用点）。运行期只在**报告**时需要这些
/// 数字，用可选接口（`dynamic_cast`）比改基类便宜得多。没实现的组件在报告里显示
/// "—"，不假装有数据。
class InstrumentedComponent {
public:
    virtual ~InstrumentedComponent() = default;

    /// 数据流计数，例如 {"out", 190}。名字不加组件前缀（报告表格里有组件列）。
    virtual std::vector<std::pair<std::string, uint64_t>> FlowCounters() const = 0;

    /// 每拍耗时直方图（纳秒）。导出侧用 `Take()` 取快照算分位。
    virtual const ::keel::Histogram& StepLatency() const = 0;

    /// 一行人类可读的流统计（"out=190 last_seq=190"）。
    std::string FlowSummary() const {
        std::string text;
        for (const auto& entry : FlowCounters()) {
            if (!text.empty()) {
                text += ' ';
            }
            text += entry.first;
            text += '=';
            text += std::to_string(entry.second);
        }
        return text;
    }
};

// ---------------------------------------------------------------- 启动计划

/// 一次启动要做什么：起哪些部署进程、按什么顺序、每个进程里哪些组件。
///
/// 它是 `--print-plan` 的唯一数据来源，也是 `Runtime::Assemble` 的唯一输入——
/// 打印的计划和真跑的计划**不可能不一致**，因为它们是同一份对象。
struct LaunchPlan {
    /// `--process` 的值；空 = 单机模式（本进程 Build 全部部署进程）。
    std::string process_filter;

    /// 本进程要 Build 的部署进程，**已按启动顺序排序**（拓扑序 + 声明顺序）。
    std::vector<std::string> processes;

    /// 不在本进程的部署进程（单进程模式下非空）。
    std::vector<std::string> external_processes;

    /// 本进程要跑的组件：`graph.components` 的下标，按图的声明顺序。
    std::vector<size_t> components;

    /// 属于别的进程、本次不启动的组件名（按图序）。
    std::vector<std::string> external_components;

    /// 组件名 → 实现名由 RuntimeConfig::bindings 决定，计划里只存组件名。

    /// executor_plan.h 的结果（configs / bindings 与 graph.components 一一对应）。
    SchedulePlan schedule;

    /// 计划期诊断：`deploy::Validate` + `BuildSchedulePlan` + 本文件的进程排序。
    std::vector<deploy::Diagnostic> diagnostics;
};

/// 展开一张图：进程过滤 + 启动顺序 + 执行器计划。
///
/// 前置条件：`deploy::Validate(graph)` 没有 error（调用方先校验，本函数会再跑一次
/// 并把结果并进 diagnostics——重复校验很便宜，而"计划里悄悄修正了一张非法图"是
/// 绝对不能有的行为）。
inline LaunchPlan BuildLaunchPlan(const deploy::GraphSpec& graph, const std::string& process_filter,
                                  const deploy::ExecutorHost& host);

/// 本进程要建的进程数 / 线程数（`--print-plan` 与报告共用）。
struct ThreadBudget {
    size_t scheduler = 0;    // 每组件一条
    size_t service_poll = 0; // 每个"在本进程里拥有服务端"的部署进程一条
    size_t main = 1;         // 节拍/信号
    size_t total() const { return scheduler + service_poll + main; }
};

ThreadBudget PlanThreads(const LaunchPlan& plan, const deploy::GraphSpec& graph);

/// `--print-plan` 的人类可读输出。`source_label` 形如
/// `examples/full_stack.yaml（profile prod）`，只用于抬头。
std::string FormatPlanText(const LaunchPlan& plan, const deploy::GraphSpec& graph,
                           const std::string& source_label);

/// `--print-plan --json` 的机器可读输出（单个 JSON 对象）。
std::string FormatPlanJson(const LaunchPlan& plan, const deploy::GraphSpec& graph,
                           const std::string& source_label);

// ---------------------------------------------------------------- 运行时

struct RuntimeConfig {
    /// 部署图。**必须比 Runtime 活得久**：Context 只保存指向它的指针（context.h 的
    /// 约定），复制一份图就多一个"两份图不一致"的可能。
    const deploy::GraphSpec* graph = nullptr;

    /// 组件实现注册表。同样必须比 Runtime 活得久。
    const ComponentRegistry* registry = nullptr;

    /// 组件名 → 注册名。没有条目时按同名匹配。
    std::map<std::string, std::string> bindings;

    /// 空 = 单机模式（每个部署进程各一个 Context）；否则只跑这个部署进程。
    std::string process;

    /// 宿主事实。默认值在构造时探测一次（`QueryExecutorHost`）。
    deploy::ExecutorHost host = QueryExecutorHost();

    /// 看门狗超时（ns）。0 = 不建 Watchdog，除非图里写了 `watchdog:`。
    uint64_t health_timeout_ns = 0;

    /// 认证密钥。不拥有，必须比 Runtime 活得久。空 = 图里不能声明 auth。
    const AuthKeyring* auth_keys = nullptr;

    /// 非空时发布端登记、订阅端在租约内等待。不拥有。
    disc::Registry* discovery = nullptr;

    /// 启动前回收「属主已死」且名字属于本图的通道段。活进程的段不动。
    bool reclaim_dead_segments = false;

    /// 装配轮数：>1 时失败会重试整轮（每个进程最多一次 Build/轮），用于"对端进程
    /// 比我晚起来"的分进程部署。单机模式没有对端，设 1。
    int build_attempts = 1;

    /// 重试退避：首轮延迟 retry_delay，之后翻倍，封顶 retry_max_delay。
    std::chrono::milliseconds retry_delay{20};
    std::chrono::milliseconds retry_max_delay{400};

    /// 为 true 时 Start 调用 LockProcessMemory（mlockall）。失败只记警告，不拒绝启动。
    bool lock_memory = false;
};

/// 一次装配好的运行期：持有 Context、组件、服务端与调度器。
///
/// 生命周期（**不可交换**）：
///     Assemble()  只建段/建服务端/建客户端，不起任何线程；
///     Start()     先起服务 Poll 线程，再起调度线程（顺序见文件头）；
///     Stop()      停调度器（等当前拍跑完）+ 停 Poll 线程；
///     ~Runtime()  销毁组件 + 销毁 Context（段在这里被 unlink）。
class Runtime {
public:
    /// 一个部署进程的装配结果。
    struct ProcessSlot {
        std::string name;
        std::unique_ptr<Context> context;

        /// 本进程建的服务端（`Context` 拥有对象，这里只借用指针）。
        std::vector<ServiceServer*> servers;

        std::thread poll_thread;
        uint64_t poll_rounds = 0;  // 只在 PollLoop 里写，Stop 之后读
    };

    /// 服务端的运行统计（报告用）。
    struct ServiceReport {
        std::string name;
        std::string process;
        uint64_t handled = 0;
        size_t clients = 0;
        uint64_t rejected = 0;
    };

    ~Runtime();

    Runtime(const Runtime&) = delete;
    Runtime& operator=(const Runtime&) = delete;

    /// 装配。失败时 `*out` 保持不变，`Problem::kind` 说明下一步该改什么。
    static Problem Assemble(const RuntimeConfig& config, std::unique_ptr<Runtime>* out);

    /// 起线程。失败时已经起的 Poll 线程会被收回。
    Problem Start();

    /// 停调度器与 Poll 线程（幂等）。可重复调用；没 Start 过也安全。
    void Stop();

    const LaunchPlan& plan() const { return plan_; }
    const std::vector<std::string>& impl_names() const { return impl_names_; }
    bool started() const { return started_; }

    /// 已经 Build 的部署进程名，按计划的启动顺序。
    std::vector<std::string> BuiltProcesses() const;

    /// 每个组件一条，顺序与 `plan().components` 一致。
    std::vector<Scheduler::Stats> Stats() const;

    /// 与 `Stats()` 同序：组件的流计数；没有实现 InstrumentedComponent 时为空表。
    std::vector<std::vector<std::pair<std::string, uint64_t>>> Flow() const;

    /// 与 `Stats()` 同序：每拍耗时快照（空图元件的 count == 0）。
    std::vector<Histogram::Snapshot> Latency() const;

    /// 与 LET 组件装配顺序相同。没有 LET 组件时为空。
    std::vector<LetExecutor::Stats> LetStats() const;

    std::vector<ServiceReport> Services() const;

    /// `{"<部署进程>": <metrics::Registry::ToJson()>, ...}`。
    std::string MetricsJson();

    /// 服务 Poll 循环的总轮数（诊断"Poll 线程是不是真的在跑"）。
    uint64_t PollRounds() const;

    /// 组装完之后、Start 之前的不变量（供测试断言）。
    size_t process_count() const { return processes_.size(); }

    /// 装配完成后按部署进程名取 Context。转发线程用它找发布端，不在 Step() 里调用。
    Context* context_for(const std::string& process) {
        ProcessSlot* slot = FindSlot(process);
        return slot != nullptr && slot->context != nullptr ? slot->context.get() : nullptr;
    }
    size_t component_count() const { return instrumented_.size(); }

private:
    Runtime() = default;

    static void PollLoop(Runtime* self, ProcessSlot* slot);
    void DriveLoop();
    ProcessSlot* FindSlot(const std::string& process);
    const ProcessSlot* FindSlot(const std::string& process) const;

    RuntimeConfig config_;
    LaunchPlan plan_;
    std::vector<std::string> impl_names_;
    std::vector<const ComponentFactory*> factories_;
    std::vector<std::unique_ptr<ProcessSlot>> processes_;
    std::unique_ptr<Scheduler> scheduler_;
    std::vector<std::unique_ptr<Component>> owned_;
    std::vector<std::unique_ptr<Component>> phase_owned_;
    std::vector<std::unique_ptr<Component>> pool_owned_;
    std::vector<Component*> live_;
    std::vector<ComponentContext*> views_;
    std::unique_ptr<GraphRunner> runner_;
    std::thread drive_thread_;
    std::vector<Scheduler::Stats> manual_stats_;
    bool phase_drive_ = false;
    bool let_drive_ = false;
    std::vector<std::string> node_names_;
    std::vector<std::string> node_processes_;
    std::vector<std::vector<std::string>> node_inputs_;
    std::vector<std::vector<std::string>> node_outputs_;
    std::vector<std::string> after_names_;
    std::vector<size_t> let_plan_index_;
    std::vector<uint32_t> consecutive_overruns_;
    std::vector<uint8_t> degraded_;
    std::vector<std::unique_ptr<LetExecutor>> let_executors_;
    LetEpoch let_epoch_;
    uint64_t let_loop_latency_ns_ = 0;
    uint64_t let_period_ns_ = 0;
    std::vector<uint32_t> let_ratio_;
    bool let_step_failed_ = false;

    /// 与 `plan_.components` 同序；未实现自检接口的组件是 nullptr。
    std::vector<InstrumentedComponent*> instrumented_;

    std::atomic<bool> abort_{false};
    std::atomic<bool> poll_stop_{false};
    bool started_ = false;
    bool stopped_ = false;
    uint64_t started_at_ns_ = 0;
    uint64_t stopped_at_ns_ = 0;

    std::optional<ClockHealth> clock_health_;
    ClockMonitor let_monitor_;
    SimClock sim_clock_;
    std::thread clock_thread_;
    std::atomic<bool> clock_stop_{false};

    std::unique_ptr<WorkPool> pool_;
    std::vector<Component*> pool_components_;
    std::vector<uint64_t> pool_period_ns_;
    std::vector<Scheduler::Stats> pool_stats_;
    std::thread pool_thread_;
    std::atomic<uint64_t> pool_steps_{0};
    uint64_t data_trigger_timeouts_ = 0;
};

inline LetClockState LetStateFromHealth(ClockHealth::State state) {
    if (state == ClockHealth::State::kUncertain || state == ClockHealth::State::kStalled) {
        return LetClockState::kUncertain;
    }
    return LetClockState::kSynced;
}

inline void RuntimeOverrunReport(const char* name, uint64_t step_ns, void*) {
    std::fprintf(stderr, "keel: overrun component=%s step_ns=%llu\n",
                 name != nullptr ? name : "?", static_cast<unsigned long long>(step_ns));
}

// =============================================================================
// 启动计划：实现
// =============================================================================

namespace runtime_detail {

/// 进程依赖边：`from` 必须先 Build，`to` 才能 Build。
///
/// 两类边：
///   * 通道：发布者所在进程 → 每个订阅者所在进程；
///   * 服务：服务端所在进程 → 每个客户端所在进程。
inline std::map<std::string, std::set<std::string>> ProcessDependencies(
    const deploy::GraphSpec& graph) {
    std::map<std::string, std::set<std::string>> edges;
    std::map<std::string, std::string> process_of;  // 组件名 → 进程
    for (const deploy::ComponentSpec& component : graph.components) {
        process_of.emplace(component.name, component.process);
        edges[component.process];  // 保证每个进程都在表里
    }
    // 通道：一条通道只有一个发布者（Validate 的 E_MULTI_PUBLISHER），但这里不假设，
    // 全部发布者都连边——多余的边只会让顺序更保守，不会错。
    for (const deploy::ChannelSpec& channel : graph.channels) {
        std::set<std::string> publishers;
        std::set<std::string> consumers;
        for (const deploy::ComponentSpec& component : graph.components) {
            for (const std::string& output : component.outputs) {
                if (output == channel.name) {
                    publishers.insert(component.process);
                }
            }
            for (const std::string& input : component.inputs) {
                if (input == channel.name) {
                    consumers.insert(component.process);
                }
            }
        }
        for (const std::string& from : publishers) {
            for (const std::string& to : consumers) {
                if (from != to) {
                    edges[from].insert(to);
                }
            }
        }
        if (!channel.merge_from.empty()) {
            const std::string owner = MergeOwnerProcess(graph, channel);
            if (!owner.empty()) {
                for (const std::string& source : channel.merge_from) {
                    for (const deploy::ComponentSpec& component : graph.components) {
                        for (const std::string& output : component.outputs) {
                            if (output == source && component.process != owner) {
                                edges[component.process].insert(owner);
                            }
                        }
                    }
                }
                for (const std::string& to : consumers) {
                    if (owner != to) {
                        edges[owner].insert(to);
                    }
                }
            }
        }
    }
    // 服务：服务端 → 客户端。
    for (const deploy::ServiceSpec& service : graph.services) {
        const auto server = process_of.find(service.server);
        if (server == process_of.end()) {
            continue;  // Validate 已报 E_SERVICE_NO_SERVER
        }
        for (const std::string& client : service.clients) {
            const auto consumer = process_of.find(client);
            if (consumer == process_of.end() || consumer->second == server->second) {
                continue;
            }
            edges[server->second].insert(consumer->second);
        }
    }
    return edges;
}

/// Kahn 拓扑排序，同层按 `order`（图的声明顺序）出队，结果确定。
/// 返回排好的序列；成环的进程放进 `*cycle`（按声明顺序）并不出现在返回值里。
inline std::vector<std::string> OrderProcesses(const deploy::GraphSpec& graph,
                                               const std::vector<std::string>& processes,
                                               std::vector<std::string>* cycle) {
    cycle->clear();
    if (processes.empty()) {
        return {};
    }
    const std::map<std::string, std::set<std::string>> edges = ProcessDependencies(graph);
    std::map<std::string, size_t> indegree;
    for (const std::string& process : processes) {
        indegree[process] = 0;
    }
    for (const std::string& process : processes) {
        const auto found = edges.find(process);
        if (found == edges.end()) {
            continue;
        }
        for (const std::string& to : found->second) {
            if (indegree.count(to) != 0) {
                indegree[to] += 1;
            }
        }
    }

    std::vector<std::string> ordered;
    std::set<std::string> emitted;
    for (;;) {
        // 每轮挑"入度为 0 且未被选中"的第一个（按声明顺序）——稳定且 O(n²)，
        // 进程数是几个到几十个，不值得上堆。
        const std::string* pick = nullptr;
        for (const std::string& process : processes) {
            if (emitted.count(process) != 0 || indegree[process] != 0) {
                continue;
            }
            pick = &process;
            break;
        }
        if (pick == nullptr) {
            break;
        }
        ordered.push_back(*pick);
        emitted.insert(*pick);
        const auto found = edges.find(*pick);
        if (found == edges.end()) {
            continue;
        }
        for (const std::string& to : found->second) {
            if (indegree.count(to) != 0) {
                indegree[to] -= 1;
            }
        }
    }
    for (const std::string& process : processes) {
        if (emitted.count(process) == 0) {
            cycle->push_back(process);
        }
    }
    return ordered;
}

/// 本进程要 Build 的部署进程集合（`--process` 空 = 全部）。
inline std::vector<std::string> SelectProcesses(const deploy::GraphSpec& graph,
                                                const std::string& filter) {
    const std::vector<std::string> all = deploy::detail::ProcessNames(graph);
    if (filter.empty()) {
        return all;
    }
    for (const std::string& name : all) {
        if (name == filter) {
            return {filter};
        }
    }
    return {};
}

}  // namespace runtime_detail

inline LaunchPlan BuildLaunchPlan(const deploy::GraphSpec& graph, const std::string& process_filter,
                                  const deploy::ExecutorHost& host) {
    LaunchPlan plan;
    plan.process_filter = process_filter;
    plan.schedule = BuildSchedulePlan(graph, host);
    plan.diagnostics = deploy::Validate(graph);
    plan.diagnostics.insert(plan.diagnostics.end(), plan.schedule.diagnostics.begin(),
                            plan.schedule.diagnostics.end());

    const std::vector<std::string> all = deploy::detail::ProcessNames(graph);
    const std::vector<std::string> selected = runtime_detail::SelectProcesses(graph, process_filter);
    if (selected.empty()) {
        const std::string message =
            process_filter.empty()
                ? std::string("部署图里没有任何组件声明进程；每个组件都必须写 process")
                : ("进程 \"" + process_filter + "\" 不在部署图里；可用进程：" +
                   runtime_detail::Join(all));
        plan.diagnostics.push_back(
            deploy::Diagnostic{deploy::Diagnostic::Level::kError, "E_RUN_UNKNOWN_PROCESS", message});
        return plan;
    }

    // 启动顺序：本进程要 Build 的那些进程之间的拓扑序。别的进程的边不参与排序，
    // 但它们仍然构成"先 Build 别的进程"的约束——单进程模式下 `--process X` 的
    // 订阅者会等对端进程，那是重试策略的事，不是排序能解决的。
    std::vector<std::string> cycle;
    plan.processes = runtime_detail::OrderProcesses(graph, selected, &cycle);
    if (!cycle.empty()) {
        plan.processes.insert(plan.processes.end(), cycle.begin(), cycle.end());
        plan.diagnostics.push_back(deploy::Diagnostic{
            deploy::Diagnostic::Level::kWarning, "W_RUN_PROCESS_CYCLE",
            "进程依赖成环，无法确定启动顺序（" + runtime_detail::Join(cycle) +
                " 互相等待对方的段）：按声明顺序尝试。同一进程内成环没问题"
                "（Context 在 Build 时先建本进程全部发布段、再开订阅）；跨进程成环"
                "只能靠对端进程并发启动 + 重试——单进程装配通常会停在"
                "\"每一轮都没有进展\"，那时用 --process 分进程启动"});
    }

    const std::set<std::string> owned(selected.begin(), selected.end());
    for (size_t index = 0; index < graph.components.size(); ++index) {
        const deploy::ComponentSpec& component = graph.components[index];
        if (owned.count(component.process) != 0) {
            plan.components.push_back(index);
        } else {
            plan.external_components.push_back(component.name);
        }
    }
    for (const std::string& process : all) {
        if (owned.count(process) == 0) {
            plan.external_processes.push_back(process);
        }
    }
    if (plan.components.empty()) {
        plan.diagnostics.push_back(deploy::Diagnostic{
            deploy::Diagnostic::Level::kError, "E_RUN_EMPTY_SELECTION",
            "进程 \"" + process_filter + "\" 名下没有任何组件：选中的进程列表非空但组件为空，"
            "部署图的 process 字段可能不一致"});
    }
    return plan;
}

inline ThreadBudget PlanThreads(const LaunchPlan& plan, const deploy::GraphSpec& graph) {
    ThreadBudget budget;
    budget.scheduler = plan.components.size();
    // 一个部署进程一条 Poll 线程：只有当它的某个组件是本进程建出来的服务端时才有。
    const std::set<std::string> owned(plan.processes.begin(), plan.processes.end());
    std::set<std::string> with_server;
    for (const deploy::ServiceSpec& service : graph.services) {
        for (const deploy::ComponentSpec& component : graph.components) {
            if (component.name == service.server && owned.count(component.process) != 0) {
                with_server.insert(component.process);
            }
        }
    }
    for (const deploy::ChannelSpec& channel : graph.channels) {
        if (channel.merge_from.empty()) {
            continue;
        }
        const std::string owner = MergeOwnerProcess(graph, channel);
        if (!owner.empty() && owned.count(owner) != 0) {
            with_server.insert(owner);
        }
    }
    budget.service_poll = with_server.size();
    return budget;
}

namespace runtime_detail {

/// 通道的发布者/订阅者（按组件名，保持图序）。
inline void ChannelPeers(const deploy::GraphSpec& graph, const std::string& channel,
                         std::vector<std::string>* publishers, std::vector<std::string>* consumers) {
    publishers->clear();
    consumers->clear();
    for (const deploy::ComponentSpec& component : graph.components) {
        for (const std::string& output : component.outputs) {
            if (output == channel) {
                publishers->push_back(component.name);
                break;
            }
        }
        for (const std::string& input : component.inputs) {
            if (input == channel) {
                consumers->push_back(component.name);
                break;
            }
        }
    }
}

inline const char* DeliveryText(deploy::Delivery delivery) {
    return delivery == deploy::Delivery::kQueue ? "queue" : "latest";
}

}  // namespace runtime_detail

inline std::string FormatPlanText(const LaunchPlan& plan, const deploy::GraphSpec& graph,
                                  const std::string& source_label) {
    const ThreadBudget threads = PlanThreads(plan, graph);
    std::string out;

    out += "启动计划（只打印，不建段、不起线程）\n";
    out += "  配置      " + source_label + "\n";
    if (plan.process_filter.empty()) {
        out += "  进程过滤  单进程模式：本进程 Build 全部 " + std::to_string(plan.processes.size()) +
               " 个部署进程\n";
    } else {
        out += "  进程过滤  --process " + plan.process_filter + "：只起该进程的 " +
               std::to_string(plan.components.size()) + " 个组件";
        if (!plan.external_components.empty()) {
            out += "，跳过 " + std::to_string(plan.external_components.size()) + " 个（别的进程）";
        }
        out += "\n";
    }
    out += "  组件      " + std::to_string(graph.components.size()) + " 个（本次跑 " +
           std::to_string(plan.components.size()) + " 个）";
    out += "，通道 " + std::to_string(graph.channels.size()) + " 条，服务 " +
           std::to_string(graph.services.size()) + " 个\n";
    out += "  线程      " + std::to_string(threads.total()) + " 条 = 主线程 1 + 调度 " +
           std::to_string(threads.scheduler) + " + 服务 Poll " +
           std::to_string(threads.service_poll) + "\n";
    out += "  启动顺序  " + runtime_detail::Join(plan.processes);
    if (!plan.external_processes.empty()) {
        out += "（不启动：" + runtime_detail::Join(plan.external_processes) + "）";
    }
    out += "\n";

    // ---- 组件 / 线程
    out += "\n== 调度线程（每组件一条）==\n";
    {
        char line[512];
        std::snprintf(line, sizeof(line), "  %-14s %-12s %8s %8s %-14s %4s %-6s %4s %9s\n",
                      "组件", "部署进程", "周期ms", "频率Hz", "执行器", "核", "策略", "优先", "预算us");
        out += line;
    }
    for (const size_t index : plan.components) {
        const deploy::ComponentSpec& component = graph.components[index];
        const deploy::ScheduleBinding& binding = plan.schedule.bindings[index];
        const std::string executor =
            binding.executor.empty() ? std::string("（默认）") : binding.executor;
        char core_text[16];
        if (binding.core < 0) {
            std::snprintf(core_text, sizeof(core_text), "%s", "-");
        } else {
            std::snprintf(core_text, sizeof(core_text), "%d", binding.core);
        }
        char line[512];
        std::snprintf(line, sizeof(line), "  %-14s %-12s %8.2f %8.2f %-14s %4s %-6s %4d %9.0f\n",
                      component.name.c_str(), component.process.c_str(), component.period_ms,
                      binding.rate_hz, executor.c_str(), core_text,
                      deploy::PolicyName(binding.policy), binding.priority, binding.wcet_us);
        out += line;
    }
    if (plan.components.empty()) {
        out += "  （无）\n";
    }
    if (!plan.external_components.empty()) {
        out += "  跳过（别的进程）：" + runtime_detail::Join(plan.external_components) + "\n";
    }

    // ---- 通道
    out += "\n== 通道 ==\n";
    {
        char line[512];
        std::snprintf(line, sizeof(line), "  %-14s %6s %5s %8s %6s %-14s %s\n", "通道", "载荷B",
                      "深度", "投递", "订阅槽", "发布者", "订阅者");
        out += line;
    }
    for (const deploy::ChannelSpec& channel : graph.channels) {
        std::vector<std::string> publishers;
        std::vector<std::string> consumers;
        runtime_detail::ChannelPeers(graph, channel.name, &publishers, &consumers);
        char line[512];
        std::snprintf(line, sizeof(line), "  %-14s %6zu %5zu %8s %6zu %-14s %s\n",
                      channel.name.c_str(), channel.payload_bytes, channel.history,
                      runtime_detail::DeliveryText(channel.delivery), channel.subscribers,
                      runtime_detail::Join(publishers).c_str(),
                      runtime_detail::Join(consumers).c_str());
        out += line;
    }
    if (graph.channels.empty()) {
        out += "  （无）\n";
    }

    // ---- 服务
    out += "\n== 服务 ==\n";
    if (graph.services.empty()) {
        out += "  （无）\n";
    } else {
        char line[512];
        std::snprintf(line, sizeof(line), "  %-14s %-14s %-16s %7s %7s %7s %10s\n", "服务",
                      "服务端", "客户端", "请求B", "响应B", "槽位", "超时ns");
        out += line;
        for (const deploy::ServiceSpec& service : graph.services) {
            char line2[512];
            std::snprintf(line2, sizeof(line2), "  %-14s %-14s %-16s %7zu %7zu %7zu %10llu\n",
                          service.name.c_str(), service.server.c_str(),
                          runtime_detail::Join(service.clients).c_str(), service.request_bytes,
                          service.response_bytes, service.max_clients,
                          static_cast<unsigned long long>(service.timeout_ns));
            out += line2;
        }
        out += "  服务端所在进程先 Build（resp 段与唤醒信号量要先存在），"
               "再由服务 Poll 线程驱动 ServiceServer::Poll。\n";
    }

    // ---- 核
    {
        std::map<int, std::vector<std::string>> by_core;
        for (const size_t index : plan.components) {
            const deploy::ScheduleBinding& binding = plan.schedule.bindings[index];
            by_core[binding.core].push_back(graph.components[index].name);
        }
        out += "\n== 核绑定 ==\n";
        bool any = false;
        for (const auto& entry : by_core) {
            if (entry.first < 0) {
                continue;
            }
            any = true;
            out += "  core " + std::to_string(entry.first) + " <- " +
                   runtime_detail::Join(entry.second) + "\n";
        }
        const auto unbound = by_core.find(-1);
        if (unbound != by_core.end()) {
            any = true;
            out += "  不绑核 <- " + runtime_detail::Join(unbound->second) + "\n";
        }
        if (!any) {
            out += "  （无组件）\n";
        }
    }

    // ---- 诊断
    if (!plan.diagnostics.empty()) {
        out += "\n== 诊断 ==\n";
        const std::string text = deploy::Format(plan.diagnostics);
        size_t start = 0;
        while (start < text.size()) {
            const size_t end = text.find('\n', start);
            if (end == std::string::npos) {
                out += "  " + text.substr(start) + "\n";
                break;
            }
            if (end > start) {
                out += "  " + text.substr(start, end - start) + "\n";
            }
            start = end + 1;
        }
    }
    return out;
}

inline std::string FormatPlanJson(const LaunchPlan& plan, const deploy::GraphSpec& graph,
                                  const std::string& source_label) {
    const ThreadBudget threads = PlanThreads(plan, graph);
    std::string out;
    out += "{\"source\":\"" + runtime_detail::JsonQuote(source_label) + "\"}";
    // 上面的第一段只是为了保持结构简单：直接重建完整对象。
    out = "{\"source\":" + runtime_detail::JsonQuote(source_label);
    out += ",\"process_filter\":" + runtime_detail::JsonQuote(plan.process_filter);
    out += ",\"single_process_mode\":";
    out += plan.process_filter.empty() ? "true" : "false";
    out += ",\"processes\":[";
    for (size_t i = 0; i < plan.processes.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += runtime_detail::JsonQuote(plan.processes[i]);
    }
    out += "],\"external_processes\":[";
    for (size_t i = 0; i < plan.external_processes.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += runtime_detail::JsonQuote(plan.external_processes[i]);
    }
    out += "],\"threads\":{\"main\":" + std::to_string(threads.main) +
           ",\"scheduler\":" + std::to_string(threads.scheduler) +
           ",\"service_poll\":" + std::to_string(threads.service_poll) +
           ",\"total\":" + std::to_string(threads.total()) + "}";

    out += ",\"components\":[";
    for (size_t i = 0; i < plan.components.size(); ++i) {
        const deploy::ComponentSpec& component = graph.components[plan.components[i]];
        const deploy::ScheduleBinding& binding = plan.schedule.bindings[plan.components[i]];
        if (i != 0) {
            out += ',';
        }
        out += "{\"name\":" + runtime_detail::JsonQuote(component.name);
        out += ",\"process\":" + runtime_detail::JsonQuote(component.process);
        out += ",\"period_ms\":" + std::to_string(component.period_ms);
        out += ",\"rate_hz\":" + std::to_string(binding.rate_hz);
        out += ",\"wcet_us\":" + std::to_string(binding.wcet_us);
        out += ",\"executor\":" + runtime_detail::JsonQuote(binding.executor);
        out += ",\"core\":" + std::to_string(binding.core);
        out += ",\"policy\":\"" + std::string(deploy::PolicyName(binding.policy)) + "\"";
        out += ",\"priority\":" + std::to_string(binding.priority);
        out += ",\"nice\":" + std::to_string(binding.nice);
        out += ",\"stack_kb\":" + std::to_string(binding.stack_kb);
        out += ",\"outputs\":[";
        for (size_t k = 0; k < component.outputs.size(); ++k) {
            if (k != 0) {
                out += ',';
            }
            out += runtime_detail::JsonQuote(component.outputs[k]);
        }
        out += "],\"inputs\":[";
        for (size_t k = 0; k < component.inputs.size(); ++k) {
            if (k != 0) {
                out += ',';
            }
            out += runtime_detail::JsonQuote(component.inputs[k]);
        }
        out += "]}";
    }
    out += "],\"skipped_components\":[";
    for (size_t i = 0; i < plan.external_components.size(); ++i) {
        if (i != 0) {
            out += ',';
        }
        out += runtime_detail::JsonQuote(plan.external_components[i]);
    }
    out += "]";

    out += ",\"channels\":[";
    for (size_t i = 0; i < graph.channels.size(); ++i) {
        const deploy::ChannelSpec& channel = graph.channels[i];
        std::vector<std::string> publishers;
        std::vector<std::string> consumers;
        runtime_detail::ChannelPeers(graph, channel.name, &publishers, &consumers);
        if (i != 0) {
            out += ',';
        }
        out += "{\"name\":" + runtime_detail::JsonQuote(channel.name);
        out += ",\"payload_bytes\":" + std::to_string(channel.payload_bytes);
        out += ",\"history\":" + std::to_string(channel.history);
        out += ",\"delivery\":\"" + std::string(runtime_detail::DeliveryText(channel.delivery)) +
               "\"";
        out += ",\"subscribers\":" + std::to_string(channel.subscribers);
        out += ",\"publishers\":[";
        for (size_t k = 0; k < publishers.size(); ++k) {
            if (k != 0) {
                out += ',';
            }
            out += runtime_detail::JsonQuote(publishers[k]);
        }
        out += "],\"consumers\":[";
        for (size_t k = 0; k < consumers.size(); ++k) {
            if (k != 0) {
                out += ',';
            }
            out += runtime_detail::JsonQuote(consumers[k]);
        }
        out += "]}";
    }
    out += "],\"services\":[";
    for (size_t i = 0; i < graph.services.size(); ++i) {
        const deploy::ServiceSpec& service = graph.services[i];
        if (i != 0) {
            out += ',';
        }
        out += "{\"name\":" + runtime_detail::JsonQuote(service.name);
        out += ",\"server\":" + runtime_detail::JsonQuote(service.server);
        out += ",\"clients\":[";
        for (size_t k = 0; k < service.clients.size(); ++k) {
            if (k != 0) {
                out += ',';
            }
            out += runtime_detail::JsonQuote(service.clients[k]);
        }
        out += "],\"request_bytes\":" + std::to_string(service.request_bytes);
        out += ",\"response_bytes\":" + std::to_string(service.response_bytes);
        out += ",\"max_clients\":" + std::to_string(service.max_clients);
        out += ",\"timeout_ns\":" + std::to_string(service.timeout_ns) + "}";
    }
    out += "],\"diagnostics\":[";
    for (size_t i = 0; i < plan.diagnostics.size(); ++i) {
        const deploy::Diagnostic& diagnostic = plan.diagnostics[i];
        if (i != 0) {
            out += ',';
        }
        out += "{\"level\":\"";
        out += diagnostic.level == deploy::Diagnostic::Level::kError ? "error" : "warning";
        out += "\",\"code\":" + runtime_detail::JsonQuote(diagnostic.code);
        out += ",\"message\":" + runtime_detail::JsonQuote(diagnostic.message) + "}";
    }
    out += "]}";
    return out;
}

// =============================================================================
// 内置示例组件：source / filter / sink
// =============================================================================
//
// 三个实现都**只按部署图上的名字**访问通道（`ComponentContext::Publish/Subscribe`），
// 因此同一份代码能出现在任意一张图里；它们之间没有任何直接调用，数据只经过共享
// 内存通道——这正是"图驱动"要证明的东西。
//
// 载荷是 `demo::Frame`（40 B）：每一跳把 hops+1、value+1，并由读侧校验 digest。
// 于是"数据真的流过了图"可以被断言成一件具体的事：sink 看到的 value == 源 + 跳数，
// 而不是"计数器不是 0"。

namespace demo {

/// 示例组件的线格式。40 B、可平凡复制、无指针——可以原样放进共享内存槽位。
///
/// `digest` 覆盖 seq/src_seq/ns/hops/value：读侧据此区分"拿到一整帧"与"拿到半帧/
/// 别人的字节"。这不是 E2E（e2e.h 有真正的 CRC-32C + 序号链），只是让示例的端到端
/// 断言能证明"内容完整"而不只是"长度对"。
struct Frame {
    uint64_t seq = 0;      // 本组件的发布序号（从 1 起）
    uint64_t src_seq = 0;  // 源组件的序号，滤镜原样透传
    uint64_t ns = 0;       // 发布时刻（steady_clock 纳秒）
    uint64_t digest = 0;   // 上面四个字段 + hops/value 的摘要
    uint32_t hops = 0;     // 经过几个组件（源 = 0）
    int32_t value = 0;     // 负载：源 = 1，每跳 +1
};

static_assert(sizeof(Frame) == 40, "Frame 是跨进程线格式：改布局必须同时改图里的 payload_bytes");
static_assert(std::is_trivially_copyable<Frame>::value, "Frame 必须可平凡复制");

inline uint64_t FrameDigest(const Frame& frame) {
    uint64_t hash = 1469598103934665603ull;  // FNV-1a offset basis
    const auto mix = [&hash](uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;  // FNV-1a prime
    };
    mix(frame.seq);
    mix(frame.src_seq);
    mix(frame.ns);
    mix(static_cast<uint64_t>(frame.hops));
    mix(static_cast<uint64_t>(static_cast<uint32_t>(frame.value)));
    return hash;
}

}  // namespace demo

namespace runtime_detail {

/// 每拍最多排空的帧数。防止"生产者远快于消费者"时这一拍永远不返回（那样超过周期
/// 会让 Scheduler 记超期，等于把流控问题伪装成实时性问题）。
constexpr size_t kMaxDrainPerStep = 64;

/// `ContextCallResult::Status` 的可读名字。
///
/// 为什么不直接复用 `context_detail::ServiceStatusName`：那个函数收的是
/// `keel::CallStatus`（service.h 的**底层**状态），而上下文层有一套**不同的**状态
/// 集合——两套枚举名字有重叠、取值与语义不同（context.h 的 `ContextCallResult`
/// 注释写明了为什么合并不了）。互相转换会得到"看着对、其实指错状态"的字符串，
/// 而这正是运行期排障最不能接受的一类错误信息，所以这里按本层枚举逐项映射。
inline const char* ContextStatusName(ContextCallResult::Status status) {
    switch (status) {
        case ContextCallResult::Status::kOk:
            return "kOk";
        case ContextCallResult::Status::kTimeout:
            return "kTimeout";
        case ContextCallResult::Status::kQueueFull:
            return "kQueueFull";
        case ContextCallResult::Status::kTooSmall:
            return "kTooSmall";
        case ContextCallResult::Status::kServerError:
            return "kServerError";
        case ContextCallResult::Status::kNotBound:
            return "kNotBound";
        case ContextCallResult::Status::kNotClient:
            return "kNotClient";
        case ContextCallResult::Status::kTypeMismatch:
            return "kTypeMismatch";
        case ContextCallResult::Status::kVersionMismatch:
            return "kVersionMismatch";
    }
    return "unknown";
}

/// 演示组件共用的骨架：端口解析、计数器、每拍计时、服务探针。
class DemoComponent : public Component, public InstrumentedComponent {
public:
    explicit DemoComponent(const ComponentBuildInput& input)
        : ctx_(input.ctx), spec_(input.spec), services_(input.services) {}

    /// 解析端口并注册指标。由工厂在构造之后立刻调用；失败返回 false 并写 `*error`。
    bool Resolve(std::string* error) {
        for (const std::string& name : spec_.outputs) {
            Publisher* publisher = ctx_.Publish(name.c_str());
            if (publisher == nullptr) {
                return Fail(error, "组件 \"" + spec_.name + "\" 的输出通道 \"" + name +
                                       "\" 拿不到发布端：" + ctx_.LastError());
            }
            OutputPort port;
            port.name = name;
            port.publisher = publisher;
            outputs_.push_back(std::move(port));
        }
        for (const std::string& name : spec_.inputs) {
            Subscriber* subscriber = ctx_.Subscribe(name.c_str());
            if (subscriber == nullptr) {
                return Fail(error, "组件 \"" + spec_.name + "\" 的输入通道 \"" + name +
                                       "\" 拿不到订阅端：" + ctx_.LastError());
            }
            InputPort port;
            port.name = name;
            port.subscriber = subscriber;
            // 缓冲区就是槽位大小：读永远不会 kTooSmall，也就不会出现"读了半帧"。
            port.buffer.resize(subscriber->payload_bytes());
            inputs_.push_back(std::move(port));
        }

        latency_ = &ctx_.Histogram("step_ns");
        steps_ = &ctx_.Counter("steps");
        frames_in_ = &ctx_.Counter("frames_in");
        frames_out_ = &ctx_.Counter("frames_out");
        publish_failures_ = &ctx_.Counter("publish_failures");
        short_frames_ = &ctx_.Counter("short_frames");
        digest_errors_ = &ctx_.Counter("digest_errors");
        read_errors_ = &ctx_.Counter("read_errors");
        svc_calls_ = &ctx_.Counter("svc_calls");
        svc_ok_ = &ctx_.Counter("svc_ok");
        svc_err_ = &ctx_.Counter("svc_err");

        for (const deploy::ServiceSpec* service : services_) {
            if (service == nullptr) {
                continue;
            }
            if (service->request_bytes == 0 || service->response_bytes == 0) {
                return Fail(error, "组件 \"" + spec_.name + "\" 的服务客户端 \"" + service->name +
                                       "\" 载荷为 0：request_bytes / response_bytes 必须是正数");
            }
            Probe probe;
            probe.spec = service;
            // 请求长度取 min(request, response)：回显要放得进响应槽位，否则我们自己
            // 制造一次合法截断，再把它算成错误。
            const size_t request_bytes = std::min(service->request_bytes, service->response_bytes);
            probe.request.assign(std::min<size_t>(request_bytes, 256), 0);
            probe.response.assign(service->response_bytes, 0);
            probes_.push_back(std::move(probe));
        }
        return true;
    }

    std::vector<std::pair<std::string, uint64_t>> FlowCounters() const override {
        std::vector<std::pair<std::string, uint64_t>> out;
        out.emplace_back("steps", steps_->value());
        if (!outputs_.empty()) {
            out.emplace_back("out", frames_out_->value());
        }
        if (!inputs_.empty()) {
            out.emplace_back("in", frames_in_->value());
        }
        if (short_frames_->value() != 0) {
            out.emplace_back("short", short_frames_->value());
        }
        if (digest_errors_->value() != 0) {
            out.emplace_back("digest_err", digest_errors_->value());
        }
        AppendFlow(&out);
        return out;
    }

    const Histogram& StepLatency() const override { return *latency_; }

protected:
    struct OutputPort {
        std::string name;
        Publisher* publisher = nullptr;
    };

    struct InputPort {
        std::string name;
        Subscriber* subscriber = nullptr;
        std::vector<std::byte> buffer;
        uint64_t last_seq = 0;
        bool have_seq = false;  // kLatest 通道上"同一帧会被反复读到"的去重依据
    };

    struct Probe {
        const deploy::ServiceSpec* spec = nullptr;
        std::vector<uint8_t> request;
        std::vector<uint8_t> response;
        uint64_t calls = 0;
        uint64_t ok = 0;
        uint64_t failed = 0;
    };

    /// 派生类补充自己的流计数（在 `steps/out/in` 之后）。
    virtual void AppendFlow(std::vector<std::pair<std::string, uint64_t>>* out) const = 0;

    /// 每拍收尾：记一次耗时、一步、一次心跳。
    void FinishStep(uint64_t start_ns) {
        latency_->Record(NowNs() - start_ns);
        steps_->Add(1);
        (void)ctx_.ReportHealth();
    }

    /// 往所有输出端口发同一帧。载荷装不下时**不发**并计数：发半帧只会让读侧把
    /// "图配置错了"误当成"帧损坏"。
    void PublishFrame(const demo::Frame& frame) {
        for (OutputPort& port : outputs_) {
            if (port.publisher->payload_bytes() < sizeof(demo::Frame)) {
                short_frames_->Add(1);
                continue;
            }
            if (!port.publisher->Publish(&frame, sizeof(demo::Frame))) {
                publish_failures_->Add(1);
                continue;
            }
            frames_out_->Add(1);
        }
    }

    /// 排空一个输入端口，只保留最后一帧。返回读到的帧数。
    ///
    /// kQueue 通道：把积压全部消费掉——消费者一节拍排空，等于"下游按自己的节奏跟，
    /// 上游不因为下游慢而丢帧"。kLatest 通道：同一个 seq 读第二次就停，否则这里会
    /// 空转（最新帧会一直被读到）。
    size_t DrainPort(InputPort& port, demo::Frame* last, bool* have_last) {
        size_t count = 0;
        for (size_t i = 0; i < kMaxDrainPerStep; ++i) {
            uint64_t seq = 0;
            const dp::ReadStatus status =
                port.subscriber->Read(port.buffer.data(), port.buffer.size(), &seq);
            if (status != dp::ReadStatus::kOk) {
                if (status != dp::ReadStatus::kEmpty) {
                    read_errors_->Add(1);
                }
                break;
            }
            if (port.have_seq && seq == port.last_seq) {
                break;  // kLatest：没有新帧
            }
            port.have_seq = true;
            port.last_seq = seq;
            ++count;
            frames_in_->Add(1);
            if (port.buffer.size() < sizeof(demo::Frame)) {
                short_frames_->Add(1);
                continue;
            }
            std::memcpy(last, port.buffer.data(), sizeof(demo::Frame));
            *have_last = true;
            if (demo::FrameDigest(*last) != last->digest) {
                digest_errors_->Add(1);
            }
        }
        return count;
    }

    /// 每拍对每个"本组件是客户端"的服务各调用一次，并校验响应是请求的原样回显。
    ///
    /// 为什么由组件自己调、而不是运行期代劳：`ctx.Call()` 的权限与尺寸契约是按
    /// **组件**判定的（clients 列表、request/response 上限），代劳会让"这个组件到底
    /// 有没有在调服务"从图上看不出来。运行期只负责把服务端 Poll 起来。
    void ProbeServices() {
        for (Probe& probe : probes_) {
            if (probe.spec == nullptr || probe.request.empty()) {
                continue;
            }
            std::fill(probe.request.begin(), probe.request.end(), static_cast<uint8_t>(0xA5));
            if (probe.request.size() >= sizeof(uint64_t)) {
                const uint64_t id = probe.calls + 1;
                std::memcpy(probe.request.data(), &id, sizeof(id));
            }
            if (probe.request.size() >= 2 * sizeof(uint64_t)) {
                const uint64_t now = NowNs();
                std::memcpy(probe.request.data() + sizeof(uint64_t), &now, sizeof(now));
            }
            const uint64_t timeout_ns =
                probe.spec->timeout_ns != 0 ? probe.spec->timeout_ns : 1000000ull;
            const ContextCallResult result =
                ctx_.Call(probe.spec->name.c_str(), probe.request.data(), probe.request.size(),
                          probe.response.data(), probe.response.size(), timeout_ns);
            svc_calls_->Add(1);
            ++probe.calls;
            const bool echoed = result.ok() && result.response_bytes == probe.request.size() &&
                                std::memcmp(probe.response.data(), probe.request.data(),
                                            probe.request.size()) == 0;
            if (echoed) {
                svc_ok_->Add(1);
                ++probe.ok;
            } else {
                svc_err_->Add(1);
                ++probe.failed;
                last_service_status_ = ContextStatusName(result.status);
            }
        }
    }

    void AppendProbeFlow(std::vector<std::pair<std::string, uint64_t>>* out) const {
        if (probes_.empty()) {
            return;
        }
        out->emplace_back("svc_calls", svc_calls_->value());
        out->emplace_back("svc_ok", svc_ok_->value());
        out->emplace_back("svc_err", svc_err_->value());
    }

    ComponentContext& ctx_;
    const deploy::ComponentSpec& spec_;
    std::vector<const deploy::ServiceSpec*> services_;
    std::vector<InputPort> inputs_;
    std::vector<OutputPort> outputs_;
    std::vector<Probe> probes_;

    Histogram* latency_ = nullptr;
    Counter* steps_ = nullptr;
    Counter* frames_in_ = nullptr;
    Counter* frames_out_ = nullptr;
    Counter* publish_failures_ = nullptr;
    Counter* short_frames_ = nullptr;
    Counter* digest_errors_ = nullptr;
    Counter* read_errors_ = nullptr;
    Counter* svc_calls_ = nullptr;
    Counter* svc_ok_ = nullptr;
    Counter* svc_err_ = nullptr;
    const char* last_service_status_ = "kOk";
};

/// 源：没有输入，每拍往所有输出发一帧（hops=0, value=1），并调用它是客户端的服务。
class SourceComponent final : public DemoComponent {
public:
    using DemoComponent::DemoComponent;

    bool Step() override {
        const uint64_t start_ns = NowNs();
        if (ctx_.ShouldAbort()) {
            return false;  // 主线程请求停机：不再产出，Scheduler 会 join 掉本线程
        }
        ProbeServices();
        demo::Frame frame;
        frame.seq = ++seq_;
        frame.src_seq = frame.seq;
        frame.ns = NowNs();
        frame.hops = 0;
        frame.value = 1;
        frame.digest = demo::FrameDigest(frame);
        PublishFrame(frame);
        FinishStep(start_ns);
        return true;
    }

protected:
    void AppendFlow(std::vector<std::pair<std::string, uint64_t>>* out) const override {
        out->emplace_back("last_seq", seq_);
        if (!probes_.empty()) {
            out->emplace_back("svc_calls", svc_calls_->value());
            out->emplace_back("svc_ok", svc_ok_->value());
            out->emplace_back("svc_err", svc_err_->value());
        }
    }

private:
    uint64_t seq_ = 0;
};

/// 滤镜：排空所有输入，取最后一帧，hops+1 / value+1 后往所有输出发一帧。
class FilterComponent final : public DemoComponent {
public:
    using DemoComponent::DemoComponent;

    bool Step() override {
        const uint64_t start_ns = NowNs();
        if (ctx_.ShouldAbort()) {
            return false;
        }
        bool have = false;
        demo::Frame latest{};
        for (InputPort& port : inputs_) {
            DrainPort(port, &latest, &have);
        }
        if (have) {
            latest.hops += 1;
            latest.value += 1;
            latest.seq = ++seq_;
            latest.ns = NowNs();
            latest.digest = demo::FrameDigest(latest);
            PublishFrame(latest);
            last_src_seq_ = latest.src_seq;
            // last_hops_ 是 AppendFlow 报出去的字段；漏掉这一行的后果不是崩溃，而是
            // 报告里永远显示 hops=0（"这帧从没经过任何人"）——一个会说谎的数字比没有
            // 这个数字更糟，运行期排查会照着它找错方向。
            last_hops_ = latest.hops;
        }
        FinishStep(start_ns);
        return true;
    }

protected:
    void AppendFlow(std::vector<std::pair<std::string, uint64_t>>* out) const override {
        out->emplace_back("last_src_seq", last_src_seq_);
        out->emplace_back("last_hops", last_hops_);
        AppendProbeFlow(out);
    }

private:
    uint64_t seq_ = 0;
    uint64_t last_src_seq_ = 0;
    uint64_t last_hops_ = 0;
};

/// 汇：排空所有输入并统计（含序号间隔 = 丢帧数）。它是端到端断言的落点。
class SinkComponent final : public DemoComponent {
public:
    using DemoComponent::DemoComponent;

    bool Step() override {
        const uint64_t start_ns = NowNs();
        if (ctx_.ShouldAbort()) {
            return false;
        }
        bool have = false;
        demo::Frame latest{};
        for (InputPort& port : inputs_) {
            DrainPort(port, &latest, &have);
        }
        if (have) {
            if (have_last_ && latest.seq > last_seq_ + 1) {
                gaps_ += latest.seq - last_seq_ - 1;
            }
            last_seq_ = latest.seq;
            last_value_ = latest.value;
            last_hops_ = latest.hops;
            last_src_seq_ = latest.src_seq;
            have_last_ = true;
            // 消费侧也可以声明成某个服务的客户端。服务边的方向是 server -> client
            // （服务端必须先完成本拍），所以只有**下游**组件能安全地同步调上游：
            // 上游调下游会和"上游先跑"的通道边成环，deploy::Validate 会报
            // E_GRAPH_CYCLE。examples/full_stack.yaml 的 roi_hint 就是这样用的。
            ProbeServices();
        }
        FinishStep(start_ns);
        return true;
    }

protected:
    void AppendFlow(std::vector<std::pair<std::string, uint64_t>>* out) const override {
        out->emplace_back("last_seq", last_seq_);
        out->emplace_back("last_value", last_value_);
        out->emplace_back("last_hops", last_hops_);
        out->emplace_back("last_src_seq", last_src_seq_);
        out->emplace_back("gaps", gaps_);
        AppendProbeFlow(out);
    }

private:
    uint64_t last_seq_ = 0;
    uint64_t last_value_ = 0;
    uint64_t last_hops_ = 0;
    uint64_t last_src_seq_ = 0;
    uint64_t gaps_ = 0;
    bool have_last_ = false;
};

inline std::unique_ptr<Component> MakeSource(const ComponentBuildInput& input) {
    auto component = std::make_unique<SourceComponent>(input);
    if (!component->Resolve(input.error)) {
        return nullptr;
    }
    return component;
}

inline std::unique_ptr<Component> MakeFilter(const ComponentBuildInput& input) {
    auto component = std::make_unique<FilterComponent>(input);
    if (!component->Resolve(input.error)) {
        return nullptr;
    }
    return component;
}

inline std::unique_ptr<Component> MakeSink(const ComponentBuildInput& input) {
    auto component = std::make_unique<SinkComponent>(input);
    if (!component->Resolve(input.error)) {
        return nullptr;
    }
    return component;
}

}  // namespace runtime_detail

inline ComponentRegistry BuiltInRegistry() {
    ComponentRegistry registry;
    // 角色名：建议生产图直接用这三个名字，或者用 --component 把图里的名字绑过来。
    (void)registry.Register("source", runtime_detail::MakeSource);
    (void)registry.Register("filter", runtime_detail::MakeFilter);
    (void)registry.Register("sink", runtime_detail::MakeSink);
    // 示例图的别名：examples/full_stack.yaml 里的 camera/detector/tracker 开箱即跑，
    // 不必给每次启动都加三个 --component。别名的实现与角色名完全相同。
    (void)registry.Register("camera", runtime_detail::MakeSource);
    (void)registry.Register("detector", runtime_detail::MakeFilter);
    (void)registry.Register("tracker", runtime_detail::MakeSink);
    return registry;
}

inline bool LoadPlugin(const std::string& path, ComponentRegistry* registry, std::string* error) {
    if (registry == nullptr) {
        return runtime_detail::Fail(error, "LoadPlugin: registry 是空指针");
    }
    if (path.empty()) {
        return runtime_detail::Fail(error, "LoadPlugin: 插件路径为空");
    }
#if defined(__linux__) || defined(__unix__)
    void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        const char* reason = ::dlerror();
        return runtime_detail::Fail(error, "dlopen(" + path + ") 失败：" +
                                                (reason != nullptr ? reason : "未知原因"));
    }
    ::dlerror();  // 清掉可能的历史错误
    void* symbol = ::dlsym(handle, "keel_runtime_register");
    if (symbol == nullptr) {
        ::dlclose(handle);
        return runtime_detail::Fail(
            error, "插件 " + path +
                       " 没有导出 keel_runtime_register(keel::runtime::ComponentRegistry&)；"
                       "入口必须用 extern \"C\" 定义，否则符号会被 C++ 名字修饰改掉");
    }

    // ---- ABI / 布局闸门：必须在调用 register_fn **之前** -------------------
    // 注册函数一执行就在写本进程的注册表：版本不对时那次调用本身已经不保证安全
    // （它调用的 Register 可能是另一个布局的对象）。所以先查版本与布局，再谈注册。
    void* abi_symbol = ::dlsym(handle, "keel_runtime_plugin_abi");
    if (abi_symbol == nullptr) {
        ::dlclose(handle);
        return runtime_detail::Fail(
            error, "插件 " + path +
                       " 没有导出 keel_runtime_plugin_abi()：它要么是用旧版头文件编的插件"
                       "（ABI 版本约定之前），要么根本不是 keel 组件插件。版本对不上的插件"
                       "不能加载——Component / ComponentContext 的虚表布局可能已经变了，"
                       "第一次 Step() 就会跳到错误的槽位（UB）而不是报错。请用当前的 "
                       "include/keel/runtime.h 重新编译插件（样例见 "
                       "tools/keel_run_plugin_demo.cc）");
    }
    PluginAbiFn abi_fn = nullptr;
    static_assert(sizeof(abi_fn) == sizeof(abi_symbol), "函数指针与 void* 尺寸不同");
    std::memcpy(&abi_fn, &abi_symbol, sizeof(abi_fn));
    const uint64_t plugin_abi = abi_fn();
    if (plugin_abi != kPluginAbi) {
        ::dlclose(handle);
        return runtime_detail::Fail(
            error, "插件 " + path + " 的 ABI 版本是 " + std::to_string(plugin_abi) + "，本进程是 " +
                       std::to_string(kPluginAbi) +
                       "：插件与主程序必须用同一份 include/keel/runtime.h 编译。拒绝加载"
                       "（版本不同意味着虚表布局或结构体偏移可能已经变了，调用下去是 UB，"
                       "不是可以忽略的警告）");
    }

    // ---- 布局指纹闸门：版本号相同，布局也可能不同 --------------------------
    // 为什么版本之后还要这一道：`kPluginAbi` 是手写的。给 ComponentBuildInput 加一个
    // 字段却忘了 bump 时，上面的版本比较会**放行**，而这个插件里的工厂会按旧偏移读
    // 新结构体——静默 UB。指纹由两边各自按自己编译时看到的头文件算出，不依赖任何
    // 人记得改数字。放在版本检查之后：版本不符时那句诊断更根本（而且旧插件可能连
    // 指纹符号都没有，那样"没有导出布局指纹"会掩盖真正的版本问题）。
    void* layout_symbol = ::dlsym(handle, "keel_runtime_plugin_layout");
    if (layout_symbol == nullptr) {
        ::dlclose(handle);
        return runtime_detail::Fail(
            error, "插件 " + path +
                       " 没有导出 keel_runtime_plugin_layout()：它是用没有布局指纹的旧版"
                       "头文件编的插件（只有 keel_runtime_plugin_abi），本进程无法确认它"
                       "看到的结构体布局。拒绝加载——" +
                       runtime_detail::PluginLayoutSummary() +
                       "；请用当前的 include/keel/runtime.h 重新编译插件（样例见 "
                       "tools/keel_run_plugin_demo.cc）");
    }
    PluginLayoutFn layout_fn = nullptr;
    static_assert(sizeof(layout_fn) == sizeof(layout_symbol), "函数指针与 void* 尺寸不同");
    std::memcpy(&layout_fn, &layout_symbol, sizeof(layout_fn));
    const uint64_t plugin_layout = layout_fn();
    if (plugin_layout != kPluginLayoutFingerprint) {
        ::dlclose(handle);
        return runtime_detail::Fail(
            error, "插件 " + path + " 的布局指纹是 " + runtime_detail::Hex64(plugin_layout) +
                       "，本进程是 " + runtime_detail::Hex64(kPluginLayoutFingerprint) +
                       "：**布局不符**。ABI 版本号（" + std::to_string(kPluginAbi) +
                       "）相同也不能放行——它说明插件与主程序看到的头文件布局不同，最常见"
                       "的是给 ComponentBuildInput / deploy::ComponentSpec / "
                       "ComponentRegistry 加了字段或换了字段顺序，却没有用当前的 "
                       "include/keel/runtime.h 重编插件。手工版本号忘不忘 bump 都一样："
                       "指纹随 sizeof/alignof/offsetof 自动变。拒绝加载——布局不同时工厂"
                       "拿到的 ComponentBuildInput 字段偏移是错的，第一次读 spec/error "
                       "就是 UB。本进程看到的布局：" +
                       runtime_detail::PluginLayoutSummary());
    }

    // ---- 跨 DSO 单例闸门：宿主必须把进程级单例导出到动态符号表 ------------
    // 放在注册函数之前：插件里第一个组件实例一构造、第一帧一提交就会写这些单例，
    // 而 ELF 的符号绑定在 dlopen 那一刻就已经定死，加载后再补 -rdynamic 没有意义。
    // 不导出的后果不是崩溃而是"数字对不上"：loan 计数各记一半、CDR 类型表各一份，
    // 两条都**不会**留下任何报错，正是最该在装载期拦下来的那类故障。
    const std::vector<std::string> missing_anchors = runtime_detail::MissingSingletonAnchors();
    if (!missing_anchors.empty()) {
        ::dlclose(handle);
        const std::string message =
            "插件 " + path + " 拒绝加载：本进程没有把 keel 的进程级单例导出到动态符号表（缺少 " +
            runtime_detail::Join(missing_anchors) +
            "）。不导出时，插件里的 inline 代码会持有**自己那份** static：loan 计数在宿主"
            "与插件各记一半、cdr::RegisterType 注册的嵌套类型宿主永远查不到，而且不会有"
            "任何报错。修法：加载插件的宿主链接时导出动态符号——CMake 用 "
            "set_target_properties(<宿主目标> PROPERTIES ENABLE_EXPORTS ON)，或编译器的 "
            "-rdynamic。原理与实测见 include/keel/dso.h";
        return runtime_detail::Fail(error, message);
    }

    // ---- 重复加载：同一个 .so 加进同一个注册表 ------------------------------
    // glibc 的 dlopen 对同一个文件（同一 inode，哪怕路径写法不同）返回同一个句柄，
    // 所以"第二次加载"能在这里认出来，并在**调用插件代码之前**拒绝。认不出来的话，
    // 第二次 keel_runtime_register 会逐个别名撞上同名检查：一个组件都没加，返回
    // 值和 error 却说成功——那正是 docs/73 §5.3 记录的那条静默失败。
    //
    // 判据是"句柄 + 注册表地址 + 它上次注册的名字**都还在**"这三条同时成立。
    // 只看地址不够：注册表可以建在栈上，销毁后新注册表会复用到同一个地址（测试里
    // 就踩到过）。名字还在才说明"这就是上次那个注册表、那些组件也确实是这个插件
    // 注册的"，否则宁可放行——放行只是多调一次注册函数，误拒会让合法的加载失败。
    struct LoadedPlugin {
        void* handle = nullptr;
        const ComponentRegistry* registry = nullptr;  // 注册进了哪个注册表
        std::vector<std::string> names;               // 它注册了哪些名字（报错要点名）
    };
    static std::vector<LoadedPlugin> loaded;
    for (const LoadedPlugin& entry : loaded) {
        if (entry.handle != handle || entry.registry != registry) {
            continue;
        }
        bool names_still_there = !entry.names.empty();
        for (const std::string& name : entry.names) {
            if (registry->Find(name) == nullptr) {
                names_still_there = false;
                break;
            }
        }
        if (!names_still_there) {
            continue;
        }
        ::dlclose(handle);  // 只减引用计数：第一次那份映射不动，插件代码一行都不执行
        const std::string message =
            "插件 " + path +
            " 已经加载过：同一个 .so 加载到同一个注册表两次时，dlopen 返回的是同一个句柄，"
            "而它上次注册的组件（" +
            runtime_detail::Join(entry.names) +
            "）已经在表里，第二次 keel_runtime_register 会被同名检查全部拒绝——结果是"
            "\"加载成功\"但一个组件都没多。同一个插件在一个注册表里只能加载一次";
        return runtime_detail::Fail(error, message);
    }

    PluginRegisterFn register_fn = nullptr;
    static_assert(sizeof(register_fn) == sizeof(symbol), "函数指针与 void* 尺寸不同");
    std::memcpy(&register_fn, &symbol, sizeof(register_fn));
    std::set<std::string> before;
    for (const std::string& name : registry->Names()) {
        before.insert(name);
    }
    const size_t before_size = registry->size();
    register_fn(*registry);
    const size_t after_size = registry->size();
    if (after_size == before_size) {
        // 插件代码已经跑过了：这里**不** dlclose（插件的静态构造/析构、它注册到别处
        // 的东西都还挂在它自己的映射上），句柄和成功路径一样归进程。
        const std::string message =
            "插件 " + path +
            " 加载成功，但没有注册任何组件：keel_runtime_register 返回 void，失败信息传不"
            "回来，所以本进程用\"注册表 size 有没有变\"判成败。最常见的原因是同名组件已经"
            "被注册（同一个插件被加载两次，或组件名被内置实现/另一个插件占用——"
            "ComponentRegistry::Register 对同名注册返回 false 而不是覆盖），也可能是插件"
            "故意什么都不注册。插件自己收到的 Register 错误通常打在它的 stderr 上";
        return runtime_detail::Fail(error, message);
    }
    std::vector<std::string> added;
    for (const std::string& name : registry->Names()) {
        if (before.count(name) == 0) {
            added.push_back(name);
        }
    }
    // 故意不 dlclose：注册表里的工厂、已构造组件的虚表、插件自己的静态数据都指
    // 向这个 .so。正确的卸载点要同时满足"注册表不再引用它"和"实例全部析构"，而
    // 这两件事的生命周期都在调用方手里（见函数声明的"所有权"一段）。所以句柄归
    // 进程：操作系统在进程退出时回收映射，比在这里猜一个卸载时机安全得多。
    LoadedPlugin entry;
    entry.handle = handle;
    entry.registry = registry;
    entry.names = std::move(added);
    loaded.push_back(std::move(entry));
    return true;
#else
    (void)path;
    return runtime_detail::Fail(error, "当前平台不支持动态库插件（需要 dlopen）");
#endif
}

// =============================================================================
// Runtime：实现
// =============================================================================

namespace runtime_detail {

/// 服务端默认处理器：把请求原样回显（截断到响应容量）。
///
/// 为什么运行期要装一个默认处理器：`ServiceServer::Poll()` 在没装 handler 时会把
/// 请求判成"服务端错误"（RespStatus::kNoHandler）。一个刚由部署图装配出来的服务端
/// 如果没人装 handler，客户端每一拍都拿到 kServerError——那不叫"服务没配好"，叫
/// "运行期少了一步"。默认回显让"服务通道是通的"这件事在装配完成时就成立；真正的
/// 业务语义由组件自己（或以后的 handler 注册表）替换。
inline size_t EchoHandler(const void* request, size_t request_bytes, void* out,
                          size_t out_capacity) {
    const size_t bytes = std::min(request_bytes, out_capacity);
    if (bytes != 0 && out != nullptr && request != nullptr) {
        std::memcpy(out, request, bytes);
    }
    return bytes;
}

}  // namespace runtime_detail

inline Runtime::~Runtime() {
    Stop();
    // 顺序不可交换：组件持有 ComponentContext*（指向 Context 内部的视图），
    // Context 必须先活到组件全部销毁之后。
    for (Component* component : live_) {
        if (component != nullptr) {
            component->Finalize();
        }
    }
    scheduler_.reset();
    let_executors_.clear();
    owned_.clear();
    phase_owned_.clear();
    live_.clear();
    instrumented_.clear();
    processes_.clear();
}

inline Runtime::ProcessSlot* Runtime::FindSlot(const std::string& process) {
    for (auto& slot : processes_) {
        if (slot->name == process) {
            return slot.get();
        }
    }
    return nullptr;
}

inline const Runtime::ProcessSlot* Runtime::FindSlot(const std::string& process) const {
    for (const auto& slot : processes_) {
        if (slot->name == process) {
            return slot.get();
        }
    }
    return nullptr;
}

inline void ReclaimDeadChannelSegments(const deploy::GraphSpec& graph) {
    for (const deploy::ChannelSpec& channel : graph.channels) {
        const std::string name = detail::SegmentName(channel.name);
        auto seg = pal::ShmSegment::Open(name, sizeof(dp::RingHeader));
        if (!seg.has_value() || seg->data() == nullptr) {
            continue;
        }
        auto* header = static_cast<dp::RingHeader*>(seg->data());
        if (header->magic.load(std::memory_order_acquire) != dp::detail::kMagic) {
            continue;
        }
        const uint64_t pid = header->writer_pid.load(std::memory_order_acquire);
        if (pid == 0 || pal::ProcessAlive(pid)) {
            continue;
        }
        seg->Adopt();
        seg->Unlink();
    }
}

inline Problem Runtime::Assemble(const RuntimeConfig& config, std::unique_ptr<Runtime>* out) {
    if (out == nullptr) {
        return Problem{ErrorKind::kConfig, "Runtime::Assemble: out 是空指针"};
    }
    out->reset();
    if (config.graph == nullptr) {
        return Problem{ErrorKind::kConfig, "Runtime::Assemble: graph 是空指针"};
    }
    if (config.registry == nullptr) {
        return Problem{ErrorKind::kConfig, "Runtime::Assemble: registry 是空指针"};
    }
    const deploy::GraphSpec& graph = *config.graph;

    std::unique_ptr<Runtime> runtime(new Runtime());
    runtime->config_ = config;
    runtime->plan_ = BuildLaunchPlan(graph, config.process, config.host);
    for (ScheduleConfig& cfg : runtime->plan_.schedule.configs) {
        cfg.abort_flag = &runtime->abort_;
        if (cfg.overrun_policy == ScheduleConfig::OverrunPolicy::kReport) {
            cfg.on_overrun = &RuntimeOverrunReport;
        }
    }
    if (deploy::HasError(runtime->plan_.diagnostics)) {
        return Problem{ErrorKind::kConfig,
                       "启动计划有 error 级诊断，拒绝装配：\n" +
                           deploy::Format(runtime->plan_.diagnostics)};
    }

    // ---- 1. 解析实现：先于任何建段动作 --------------------------------------
    for (const size_t index : runtime->plan_.components) {
        const deploy::ComponentSpec& component = graph.components[index];
        std::string impl = component.name;
        const auto bound = config.bindings.find(component.name);
        if (bound != config.bindings.end()) {
            impl = bound->second;
        }
        const ComponentFactory* factory = config.registry->Find(impl);
        if (factory == nullptr) {
            return Problem{
                ErrorKind::kAssembly,
                "组件 \"" + component.name + "\"（进程 \"" + component.process + "\"）没有实现："
                "注册表里没有 \"" + impl + "\"。已注册：" +
                    runtime_detail::Join(config.registry->Names()) +
                    "\n提示：用 --component " + component.name + "=<注册名> 绑定，或用 "
                    "--plugin <文件.so> 加载注册该组件的插件；--list-components 可查看注册表"};
        }
        runtime->impl_names_.push_back(impl);
        runtime->factories_.push_back(factory);
    }

    // ---- 2. Build Context（按启动顺序，带重试） ------------------------------
    // 严格模式：访问清单 = 本进程组件在图上声明的输入/输出（通用组件按图上的名字
    // 访问，所以图就是清单）。它能发现"同一组件把一条通道既声明成输入又声明成输出"
    // 这类图自相矛盾；把通道名写死在代码里的生产组件应自己提供清单（见 docs/61 §4）。
    std::vector<PortAccess> accesses;
    {
        std::set<std::string> seen;
        for (const size_t index : runtime->plan_.components) {
            const deploy::ComponentSpec& component = graph.components[index];
            for (const std::string& name : component.outputs) {
                if (seen.insert(component.name + "\x1f" + name + "\x1f" "o").second) {
                    accesses.push_back(PortAccess{component.name, name, PortDirection::kOutput,
                                                  nullptr});
                }
            }
            for (const std::string& name : component.inputs) {
                if (seen.insert(component.name + "\x1f" + name + "\x1f" "i").second) {
                    accesses.push_back(PortAccess{component.name, name, PortDirection::kInput,
                                                  nullptr});
                }
            }
        }
    }

    if (config.reclaim_dead_segments) {
        ReclaimDeadChannelSegments(graph);
    }

    ContextOptions context_options;
    context_options.health_timeout_ns = config.health_timeout_ns;
    if (context_options.health_timeout_ns == 0 && graph.watchdog.enabled) {
        context_options.health_timeout_ns = graph.watchdog.timeout_ns;
        context_options.health_fatal_after = graph.watchdog.fatal_after;
    }
    context_options.auth_keys = config.auth_keys;
    context_options.discovery = config.discovery;
    context_options.udp_ingress = graph.transport == deploy::GraphSpec::TransportKind::kUdp ||
                                  graph.transport == deploy::GraphSpec::TransportKind::kQuic ||
                                  graph.transport == deploy::GraphSpec::TransportKind::kRdma;

    std::set<std::string> pending(runtime->plan_.processes.begin(), runtime->plan_.processes.end());
    std::map<std::string, std::string> last_errors;
    const int attempts = std::max(1, config.build_attempts);
    std::chrono::milliseconds delay = config.retry_delay;
    for (int attempt = 0; attempt < attempts && !pending.empty(); ++attempt) {
        bool progress = false;
        for (const std::string& process : runtime->plan_.processes) {
            if (pending.count(process) == 0) {
                continue;
            }
            std::string error;
            std::optional<Context> built =
                Context::Build(graph, process.c_str(), accesses, context_options, &error);
            if (!built.has_value()) {
                last_errors[process] = error;
                continue;
            }
            progress = true;
            pending.erase(process);

            std::unique_ptr<ProcessSlot> slot(new ProcessSlot());
            slot->name = process;
            slot->context.reset(new Context(std::move(*built)));
            slot->context->BindStopFlag(&runtime->abort_);
            // 服务端 handler 必须在第一次 Poll 之前装好（service.h 的约束）。
            for (const deploy::ServiceSpec& service : graph.services) {
                ServiceServer* server = slot->context->service_server(service.name.c_str());
                if (server == nullptr) {
                    continue;  // 这个服务端不在本进程
                }
                server->SetHandler(runtime_detail::EchoHandler);
                slot->servers.push_back(server);
            }
            runtime->processes_.push_back(std::move(slot));
        }
        if (pending.empty()) {
            break;
        }
        // 单进程 --process 模式里，对端在另一个 OS 进程：本轮没有任何进展也要继续重试。
        // 同一 launcher 里成环时默认 attempts=1，仍然只试一轮就失败。
        if (!progress && attempt + 1 >= attempts) {
            break;
        }
        std::this_thread::sleep_for(delay);
        delay = std::min(delay * 2, config.retry_max_delay);
    }
    if (!pending.empty()) {
        std::string detail;
        for (const std::string& process : runtime->plan_.processes) {
            if (pending.count(process) == 0) {
                continue;
            }
            const auto found = last_errors.find(process);
            detail += "  [" + process + "]\n";
            detail += found == last_errors.end() ? std::string("    （没有诊断）\n")
                                                 : ("    " + found->second + "\n");
        }
        return Problem{ErrorKind::kAssembly,
                       "装配失败：以下部署进程的 Context 建不起来（尝试 " +
                           std::to_string(attempts) + " 轮）\n" + detail +
                           "  注：发布段/服务端必须先于订阅者/客户端存在。分进程部署时先起"
                           "对端进程（或加大 --retry-ms）；单机模式下跨进程通道成环无法装配"};
    }
    // 保持与 plan.processes 一致的顺序，后面报告的表格才是确定的。
    {
        std::vector<std::unique_ptr<ProcessSlot>> ordered;
        std::vector<bool> taken(runtime->processes_.size(), false);
        for (const std::string& process : runtime->plan_.processes) {
            for (size_t i = 0; i < runtime->processes_.size(); ++i) {
                if (!taken[i] && runtime->processes_[i]->name == process) {
                    taken[i] = true;
                    ordered.push_back(std::move(runtime->processes_[i]));
                    break;
                }
            }
        }
        runtime->processes_ = std::move(ordered);
    }

    // ---- 3. 构造组件 --------------------------------------------------------
    std::vector<std::unique_ptr<Component>> components;
    components.reserve(runtime->plan_.components.size());
    runtime->instrumented_.reserve(runtime->plan_.components.size());
    for (size_t i = 0; i < runtime->plan_.components.size(); ++i) {
        const size_t index = runtime->plan_.components[i];
        const deploy::ComponentSpec& component = graph.components[index];
        ProcessSlot* slot = runtime->FindSlot(component.process);
        if (slot == nullptr) {
            return Problem{ErrorKind::kAssembly,
                           "组件 \"" + component.name + "\" 的进程 \"" + component.process +
                               "\" 没有装配结果（内部不一致）"};
        }
        ComponentContext* view = slot->context->For(component.name.c_str());
        if (view == nullptr) {
            return Problem{ErrorKind::kAssembly, "Context 里没有组件 \"" + component.name +
                                                     "\" 的视图（内部不一致）"};
        }
        std::vector<const deploy::ServiceSpec*> services;
        for (const deploy::ServiceSpec& service : graph.services) {
            if (std::find(service.clients.begin(), service.clients.end(), component.name) !=
                service.clients.end()) {
                services.push_back(&service);
            }
        }
        std::string error;
        ComponentBuildInput input{component, *view, component.process, services, &error};
        std::unique_ptr<Component> instance = (*runtime->factories_[i])(input);
        if (!instance) {
            return Problem{ErrorKind::kAssembly,
                           "组件 \"" + component.name + "\" 的实现 \"" + runtime->impl_names_[i] +
                               "\" 构建失败：" + error};
        }
        InstrumentedComponent* instrumented = dynamic_cast<InstrumentedComponent*>(instance.get());
        runtime->instrumented_.push_back(instrumented);
        components.push_back(std::move(instance));
    }

    // ---- 4. Configure，再按图选择执行器 ------------------------------------
    runtime->views_.assign(components.size(), nullptr);
    for (size_t i = 0; i < components.size(); ++i) {
        const size_t index = runtime->plan_.components[i];
        ProcessSlot* slot = runtime->FindSlot(graph.components[index].process);
        ComponentContext* view =
            slot != nullptr && slot->context != nullptr
                ? slot->context->For(graph.components[index].name.c_str())
                : nullptr;
        runtime->views_[i] = view;
        if (view == nullptr || !components[i]->Configure(*view)) {
            return Problem{ErrorKind::kAssembly,
                           "组件 \"" + graph.components[index].name + "\" 的 Configure 失败"};
        }
        runtime->live_.push_back(components[i].get());
    }

    bool any_let = false;
    bool phase = false;
    for (const size_t index : runtime->plan_.components) {
        const deploy::ComponentSpec& component = graph.components[index];
        if (deploy::ComponentIsLet(component)) {
            any_let = true;
        }
        const auto bound = graph.component_executor.find(component.name);
        if (bound != graph.component_executor.end()) {
            for (const deploy::ExecutorSpec& executor : graph.executors) {
                if (executor.name == bound->second && executor.type == "phase") {
                    phase = true;
                }
            }
        }
    }
    runtime->let_drive_ = any_let;
    runtime->phase_drive_ = phase;

    auto build_phase = [&](std::vector<std::unique_ptr<Component>>& bag,
                           const std::vector<size_t>& plan_index) -> Problem {
        runtime->node_names_.clear();
        runtime->node_processes_.clear();
        runtime->node_inputs_.clear();
        runtime->node_outputs_.clear();
        const bool gated = !runtime->config_.process.empty();
        std::vector<NodeSpec> nodes;
        std::vector<Component*> order;
        if (gated) {
            for (const deploy::ComponentSpec& component : graph.components) {
                runtime->node_names_.push_back(component.name);
                runtime->node_processes_.push_back(component.process);
                runtime->node_inputs_.push_back(component.inputs);
                runtime->node_outputs_.push_back(component.outputs);
            }
            for (size_t i = 0; i < graph.components.size(); ++i) {
                NodeSpec node;
                node.name = runtime->node_names_[i].c_str();
                const double period_ms =
                    graph.components[i].period_ms > 0 ? graph.components[i].period_ms : 10.0;
                node.period_ns = static_cast<uint64_t>(period_ms * 1000000.0);
                node.process = runtime->node_processes_[i].c_str();
                for (const std::string& input : runtime->node_inputs_[i]) {
                    node.inputs.push_back(input.c_str());
                }
                for (const std::string& output : runtime->node_outputs_[i]) {
                    node.outputs.push_back(output.c_str());
                }
                nodes.push_back(node);
            }
            for (size_t i = 0; i < nodes.size(); ++i) {
                for (const std::string& input : runtime->node_inputs_[i]) {
                    for (size_t j = 0; j < graph.components.size(); ++j) {
                        if (std::find(runtime->node_outputs_[j].begin(),
                                      runtime->node_outputs_[j].end(),
                                      input) != runtime->node_outputs_[j].end()) {
                            nodes[i].after.push_back(runtime->node_names_[j].c_str());
                        }
                    }
                }
            }
            for (size_t i = 0; i < graph.components.size(); ++i) {
                if (graph.components[i].process != runtime->config_.process) {
                    continue;
                }
                Component* found = nullptr;
                for (size_t b = 0; b < bag.size(); ++b) {
                    const deploy::ComponentSpec& local =
                        graph.components[runtime->plan_.components[plan_index[b]]];
                    if (local.name == graph.components[i].name) {
                        found = bag[b].get();
                        break;
                    }
                }
                if (found == nullptr) {
                    return Problem{ErrorKind::kAssembly,
                                   "相位装配找不到本地组件 \"" + graph.components[i].name + "\""};
                }
                order.push_back(found);
            }
        } else {
            for (size_t i = 0; i < bag.size(); ++i) {
                runtime->node_names_.push_back(
                    graph.components[runtime->plan_.components[plan_index[i]]].name);
            }
            for (size_t i = 0; i < bag.size(); ++i) {
                const deploy::ComponentSpec& component =
                    graph.components[runtime->plan_.components[plan_index[i]]];
                NodeSpec node;
                node.name = runtime->node_names_[i].c_str();
                const double period_ms = component.period_ms > 0 ? component.period_ms : 10.0;
                node.period_ns = static_cast<uint64_t>(period_ms * 1000000.0);
                nodes.push_back(node);
                order.push_back(bag[i].get());
            }
            for (size_t i = 0; i < nodes.size(); ++i) {
                const deploy::ComponentSpec& component =
                    graph.components[runtime->plan_.components[plan_index[i]]];
                for (const std::string& input : component.inputs) {
                    for (size_t j = 0; j < bag.size(); ++j) {
                        const deploy::ComponentSpec& producer =
                            graph.components[runtime->plan_.components[plan_index[j]]];
                        if (std::find(producer.outputs.begin(), producer.outputs.end(), input) !=
                            producer.outputs.end()) {
                            nodes[i].after.push_back(runtime->node_names_[j].c_str());
                        }
                    }
                }
            }
        }
        std::string error;
        std::optional<Schedule> schedule;
        if (gated) {
            GraphOptions options;
            options.process = runtime->config_.process.c_str();
            options.cross_process = CrossProcessMode::kChannelGate;
            schedule = BuildSchedule(nodes, options, &error);
        } else {
            schedule = BuildSchedule(nodes, &error);
        }
        if (!schedule.has_value()) {
            return Problem{ErrorKind::kAssembly, "相位调度建不起来：" + error};
        }
        GateWaitFn waiter;
        if (gated) {
            Runtime* self = runtime.get();
            waiter = [self](const Gate& gate, uint64_t deadline_ns) {
                const uint64_t start = pal::MonotonicNs();
                while (pal::MonotonicNs() - start < deadline_ns) {
                    for (ComponentContext* view : self->views_) {
                        if (view == nullptr) {
                            continue;
                        }
                        Subscriber* subscriber = view->Subscribe(gate.channel.c_str());
                        if (subscriber != nullptr && subscriber->HasUnread()) {
                            return true;
                        }
                    }
                    const uint64_t remain = deadline_ns > (pal::MonotonicNs() - start)
                                                ? deadline_ns - (pal::MonotonicNs() - start)
                                                : 0;
                    bool waited = false;
                    for (ComponentContext* view : self->views_) {
                        if (view == nullptr) {
                            continue;
                        }
                        Subscriber* subscriber = view->Subscribe(gate.channel.c_str());
                        if (subscriber != nullptr) {
                            waited = true;
                            if (subscriber->WaitNotify(remain == 0 ? 50000ull : remain)) {
                                return true;
                            }
                            break;
                        }
                    }
                    if (!waited) {
                        return false;
                    }
                }
                return false;
            };
        }
        std::optional<GraphRunner> runner =
            gated ? GraphRunner::Create(*schedule, order, waiter, &error)
                  : GraphRunner::Create(*schedule, order, &error);
        if (!runner.has_value()) {
            return Problem{ErrorKind::kAssembly, "GraphRunner 创建失败：" + error};
        }
        runtime->runner_ = std::make_unique<GraphRunner>(std::move(*runner));
        std::string runner_overrun = "count";
        for (const deploy::ExecutorSpec& executor : graph.executors) {
            if (executor.type == "phase") {
                runner_overrun = executor.overrun_policy;
                break;
            }
        }
        runtime->runner_->SetOverrunPolicy(runner_overrun);
        return Problem{};
    };

    if (any_let) {
        std::vector<std::unique_ptr<Component>> rest;
        std::vector<size_t> rest_index;
        for (size_t i = 0; i < components.size(); ++i) {
            const deploy::ComponentSpec& component = graph.components[runtime->plan_.components[i]];
            if (deploy::ComponentIsLet(component)) {
                runtime->let_plan_index_.push_back(i);
                runtime->owned_.push_back(std::move(components[i]));
            } else {
                rest_index.push_back(i);
                rest.push_back(std::move(components[i]));
            }
        }
        runtime->manual_stats_.resize(runtime->owned_.size());
        runtime->consecutive_overruns_.assign(runtime->owned_.size(), 0);
        runtime->degraded_.assign(runtime->owned_.size(), 0);
        {
            std::vector<size_t> order;
            std::vector<char> placed(runtime->owned_.size(), 0);
            while (order.size() < runtime->owned_.size()) {
                bool progress = false;
                for (size_t i = 0; i < runtime->owned_.size(); ++i) {
                    if (placed[i] != 0) {
                        continue;
                    }
                    const deploy::ComponentSpec& component =
                        graph.components[runtime->plan_.components[runtime->let_plan_index_[i]]];
                    bool ready = true;
                    for (const std::string& input : component.inputs) {
                        for (size_t j = 0; j < runtime->owned_.size(); ++j) {
                            if (placed[j] != 0) {
                                continue;
                            }
                            const deploy::ComponentSpec& producer =
                                graph.components[runtime->plan_.components[runtime->let_plan_index_[j]]];
                            if (std::find(producer.outputs.begin(), producer.outputs.end(), input) !=
                                producer.outputs.end()) {
                                ready = false;
                            }
                        }
                    }
                    if (!ready) {
                        continue;
                    }
                    order.push_back(i);
                    placed[i] = 1;
                    progress = true;
                }
                if (!progress) {
                    uint64_t loop_ns = 0;
                    for (size_t i = 0; i < runtime->owned_.size(); ++i) {
                        if (placed[i] != 0) {
                            continue;
                        }
                        const deploy::ComponentSpec& component =
                            graph.components[runtime->plan_.components[runtime->let_plan_index_[i]]];
                        const double own_ms = component.period_ms > 0 ? component.period_ms : 10.0;
                        const double latency_ms =
                            component.latency_ms > 0.0 ? component.latency_ms : own_ms;
                        if (!deploy::ComponentIsLet(component) || latency_ms <= 0.0) {
                            return Problem{ErrorKind::kAssembly,
                                           "LET 组件构成同拍组合环，装配失败"};
                        }
                        loop_ns += static_cast<uint64_t>(latency_ms * 1000000.0);
                        order.push_back(i);
                        placed[i] = 1;
                    }
                    runtime->let_loop_latency_ns_ = loop_ns;
                    std::fprintf(stderr, "keel: LET feedback loop latency_ns=%llu\n",
                                 static_cast<unsigned long long>(loop_ns));
                    break;
                }
            }
            std::vector<std::unique_ptr<Component>> ordered;
            std::vector<size_t> ordered_index;
            ordered.reserve(order.size());
            ordered_index.reserve(order.size());
            for (const size_t slot : order) {
                ordered.push_back(std::move(runtime->owned_[slot]));
                ordered_index.push_back(runtime->let_plan_index_[slot]);
            }
            runtime->owned_ = std::move(ordered);
            runtime->let_plan_index_ = std::move(ordered_index);
        }
        for (size_t i = 0; i < runtime->owned_.size(); ++i) {
            runtime->manual_stats_[i].name =
                graph.components[runtime->plan_.components[runtime->let_plan_index_[i]]].name;
        }
        {
            double period_ms = 0.0;
            for (size_t i = 0; i < runtime->owned_.size(); ++i) {
                const deploy::ComponentSpec& component =
                    graph.components[runtime->plan_.components[runtime->let_plan_index_[i]]];
                const double other = component.period_ms > 0 ? component.period_ms : 10.0;
                if (i == 0 || other < period_ms) {
                    period_ms = other;
                }
            }
            runtime->let_ratio_.assign(runtime->owned_.size(), 1);
            for (size_t i = 0; i < runtime->owned_.size(); ++i) {
                const deploy::ComponentSpec& component =
                    graph.components[runtime->plan_.components[runtime->let_plan_index_[i]]];
                const double other = component.period_ms > 0 ? component.period_ms : 10.0;
                const double ratio = period_ms > 0.0 ? other / period_ms : 0.0;
                const double nearest = static_cast<double>(static_cast<int>(ratio + 0.5));
                if (period_ms <= 0.0 || nearest < 1.0 || ratio - nearest > 1e-6 ||
                    nearest - ratio > 1e-6) {
                    return Problem{ErrorKind::kAssembly,
                                   "同一 Runtime 内的 LET 组件 period_ms 必须是谐波整数倍"};
                }
                runtime->let_ratio_[i] = static_cast<uint32_t>(nearest);
            }
            runtime->let_period_ns_ = static_cast<uint64_t>(period_ms * 1000000.0);
            const bool tai = graph.time_base == "tai";
            const bool sim = graph.time_base == "sim";
            for (size_t i = 0; i < runtime->owned_.size(); ++i) {
                const size_t plan_i = runtime->let_plan_index_[i];
                const deploy::ComponentSpec& component =
                    graph.components[runtime->plan_.components[plan_i]];
                ComponentContext* view = plan_i < runtime->views_.size() ? runtime->views_[plan_i]
                                                                        : nullptr;
                if (view == nullptr) {
                    return Problem{ErrorKind::kAssembly,
                                   "LET 组件 \"" + component.name + "\" 没有端口视图"};
                }
                LetExecutor::Config cfg;
                cfg.name = component.name;
                const double own_ms = component.period_ms > 0 ? component.period_ms : period_ms;
                cfg.rate_hz = 1000.0 / own_ms;
                const double latency_ms =
                    component.latency_ms > 0.0 ? component.latency_ms : own_ms;
                cfg.latency_ns = static_cast<uint64_t>(latency_ms * 1000000.0);
                auto executor = std::make_unique<LetExecutor>(cfg);
                if (!executor->valid()) {
                    return Problem{ErrorKind::kAssembly,
                                   "LET 组件 \"" + component.name + "\" 的周期非法"};
                }
                if (tai) {
                    executor->SetTimeBase(TimeBase::kTai);
                }
                if (sim) {
                    executor->SetTimeBase(TimeBase::kSim);
                    executor->SetSimClock(&runtime->sim_clock_);
                }
                const uint64_t jitter_ns =
                    static_cast<uint64_t>(component.jitter_bound_ms * 1000000.0);
                for (const std::string& input : component.inputs) {
                    Subscriber* subscriber = view->Subscribe(input.c_str());
                    uint64_t source_period_ns = runtime->let_period_ns_;
                    for (const deploy::ComponentSpec& producer : graph.components) {
                        if (std::find(producer.outputs.begin(), producer.outputs.end(), input) !=
                            producer.outputs.end()) {
                            source_period_ns = static_cast<uint64_t>(
                                (producer.period_ms > 0 ? producer.period_ms : period_ms) *
                                1000000.0);
                            break;
                        }
                    }
                    std::string error;
                    if (!executor->BindInput(subscriber, source_period_ns, jitter_ns, &error)) {
                        return Problem{ErrorKind::kAssembly,
                                       "LET 组件 \"" + component.name + "\" 绑定输入失败：" +
                                           error};
                    }
                }
                for (const std::string& output : component.outputs) {
                    Publisher* publisher = view->Publish(output.c_str());
                    std::string error;
                    if (!executor->BindOutput(publisher, &error)) {
                        return Problem{ErrorKind::kAssembly,
                                       "LET 组件 \"" + component.name + "\" 绑定输出失败：" +
                                           error};
                    }
                }
                class StepAdapter final : public LetComponent {
                public:
                    StepAdapter(Component* component, bool* failed)
                        : component_(component), failed_(failed) {}
                    void Compute(uint64_t) override {
                        if (component_ != nullptr && !component_->Step() && failed_ != nullptr) {
                            *failed_ = true;
                        }
                    }

                private:
                    Component* component_ = nullptr;
                    bool* failed_ = nullptr;
                };
                auto adapter =
                    std::make_unique<StepAdapter>(runtime->owned_[i].get(), &runtime->let_step_failed_);
                executor->SetComponent(std::move(adapter));
                executor->EnableComponentPorts(true);
                executor->SetClockMonitor(&runtime->let_monitor_);
                runtime->let_executors_.push_back(std::move(executor));
            }
        }
        if (!rest.empty()) {
            if (phase) {
                runtime->phase_owned_ = std::move(rest);
                const Problem phase_problem = build_phase(runtime->phase_owned_, rest_index);
                if (!phase_problem.ok()) {
                    return phase_problem;
                }
            } else {
                std::vector<ScheduleConfig> configs;
                configs.reserve(rest.size());
                for (const size_t index : rest_index) {
                    configs.push_back(
                        runtime->plan_.schedule.configs[runtime->plan_.components[index]]);
                }
                runtime->scheduler_ = std::make_unique<Scheduler>(std::move(configs));
                for (size_t i = 0; i < rest.size(); ++i) {
                    if (!runtime->scheduler_->SetComponent(i, std::move(rest[i]))) {
                        return Problem{ErrorKind::kAssembly,
                                       "Scheduler::SetComponent(" + std::to_string(i) + ") 失败"};
                    }
                }
            }
        } else {
            runtime->phase_drive_ = false;
        }
    } else if (phase) {
        runtime->owned_ = std::move(components);
        runtime->manual_stats_.resize(runtime->owned_.size());
        std::vector<size_t> all_index(runtime->owned_.size());
        for (size_t i = 0; i < runtime->owned_.size(); ++i) {
            all_index[i] = i;
            runtime->manual_stats_[i].name = graph.components[runtime->plan_.components[i]].name;
        }
        const Problem phase_problem = build_phase(runtime->owned_, all_index);
        if (!phase_problem.ok()) {
            return phase_problem;
        }
    } else {
        auto bound_to_pool = [&](size_t plan_i) {
            const std::string& name = graph.components[runtime->plan_.components[plan_i]].name;
            const auto bound = graph.component_executor.find(name);
            if (bound == graph.component_executor.end()) {
                return false;
            }
            for (const deploy::ExecutorSpec& executor : graph.executors) {
                if (executor.name == bound->second && executor.type == "pool") {
                    return true;
                }
            }
            return false;
        };
        std::vector<ScheduleConfig> configs;
        std::vector<std::unique_ptr<Component>> scheduled;
        for (size_t i = 0; i < components.size(); ++i) {
            if (bound_to_pool(i)) {
                const deploy::ComponentSpec& component =
                    graph.components[runtime->plan_.components[i]];
                const double period_ms = component.period_ms > 0 ? component.period_ms : 10.0;
                runtime->pool_period_ns_.push_back(static_cast<uint64_t>(period_ms * 1000000.0));
                runtime->pool_owned_.push_back(std::move(components[i]));
                runtime->pool_components_.push_back(runtime->pool_owned_.back().get());
                Scheduler::Stats stats;
                stats.name = component.name;
                runtime->pool_stats_.push_back(std::move(stats));
            } else {
                configs.push_back(runtime->plan_.schedule.configs[runtime->plan_.components[i]]);
                scheduled.push_back(std::move(components[i]));
            }
        }
        if (!scheduled.empty()) {
            runtime->scheduler_ = std::make_unique<Scheduler>(std::move(configs));
            for (size_t i = 0; i < scheduled.size(); ++i) {
                if (!runtime->scheduler_->SetComponent(i, std::move(scheduled[i]))) {
                    return Problem{ErrorKind::kAssembly,
                                   "Scheduler::SetComponent(" + std::to_string(i) + ") 失败"};
                }
            }
        }
    }
    // 交出所有权。**这一行漏掉的后果是静默的**：Assemble 返回 ok()，但调用方拿到
    // 的是空指针；上面刚建好的段/服务端/调度器随本函数的局部 unique_ptr 一起析构，
    // 于是"装配成功"变成"什么都没了、紧接着空指针解引用"。所有失败路径都在
    // `*out` 保持调用方原值（上面 `out->reset()`）的前提下返回，成功路径必须显式赋值。
    *out = std::move(runtime);
    return Problem{};
}

inline Problem Runtime::Start() {
    if (started_) {
        return Problem{};
    }
    if (scheduler_ == nullptr && owned_.empty() && phase_owned_.empty() && pool_owned_.empty()) {
        return Problem{ErrorKind::kAssembly, "Runtime::Start: 还没有 Assemble"};
    }
    for (Component* component : live_) {
        if (component != nullptr && !component->Activate()) {
            return Problem{ErrorKind::kAssembly, "组件 Activate 失败"};
        }
    }
    // 服务 Poll 线程先起：第一拍就可能有人调服务，服务端必须先被驱动。
    // 相位模式也走这条线程，不把 Poll 放进 GraphRunner::Step。
    for (auto& slot : processes_) {
        if (slot->servers.empty() &&
            (slot->context == nullptr || !slot->context->has_mergers())) {
            continue;
        }
        slot->poll_thread = std::thread(&Runtime::PollLoop, this, slot.get());
    }
    if (config_.lock_memory) {
        std::string lock_error;
        if (!pal::LockProcessMemory(&lock_error)) {
            std::fprintf(stderr, "keel: mlockall 失败：%s\n", lock_error.c_str());
        }
    }
#if defined(__linux__)
    if (const char* numa = std::getenv("KEEL_NUMA_NODE"); numa != nullptr && numa[0] != '\0') {
        const int node = std::atoi(numa);
        cpu_set_t set;
        CPU_ZERO(&set);
        char path[128];
        std::snprintf(path, sizeof path, "/sys/devices/system/node/node%d/cpulist", node);
        FILE* fp = std::fopen(path, "r");
        bool bound = false;
        if (fp != nullptr) {
            char list[256] = {};
            if (std::fgets(list, sizeof list, fp) != nullptr) {
                int a = 0;
                int b = 0;
                if (std::sscanf(list, "%d-%d", &a, &b) == 2) {
                    for (int cpu = a; cpu <= b; ++cpu) {
                        CPU_SET(cpu, &set);
                    }
                    bound = ::sched_setaffinity(0, sizeof set, &set) == 0;
                } else if (std::sscanf(list, "%d", &a) == 1) {
                    CPU_SET(a, &set);
                    bound = ::sched_setaffinity(0, sizeof set, &set) == 0;
                }
            }
            std::fclose(fp);
        }
        std::fprintf(stderr, "keel: NUMA node=%s bind=%s\n", numa, bound ? "ok" : "skip");
    }
#endif
    if (config_.graph != nullptr && config_.graph->time_base == "tai") {
        uint64_t tai_ns = 0;
        if (!pal::TryTaiNs(&tai_ns) || tai_ns == 0) {
            return Problem{ErrorKind::kAssembly, "time_base: tai 但 CLOCK_TAI 不可用"};
        }
    }
    if (config_.graph != nullptr && config_.graph->time_base == "sim") {
        sim_clock_.Set(pal::MonotonicNs());
    }
    clock_health_.emplace(ClockHealth::Create(ClockHealth::Config{}));
    clock_health_->Tick(pal::MonotonicNs());
    let_monitor_.state = LetStateFromHealth(clock_health_->state());
    if (config_.graph != nullptr && config_.graph->time_base == "tai" && !clock_health_.has_value()) {
        return Problem{ErrorKind::kAssembly, "time_base: tai 但 ClockMonitor 不可用"};
    }
    clock_stop_.store(false, std::memory_order_release);
    clock_thread_ = std::thread([this] {
        while (!clock_stop_.load(std::memory_order_acquire)) {
            clock_health_->Tick(pal::MonotonicNs());
            if (pal::PhcAvailable()) {
                uint64_t phc_ns = 0;
                uint64_t tai_ns = 0;
                if (!pal::TryPhcNs(&phc_ns)) {
                    let_monitor_.state = LetClockState::kUncertain;
                } else if (pal::TryTaiNs(&tai_ns) && tai_ns != 0) {
                    const uint64_t delta = phc_ns > tai_ns ? phc_ns - tai_ns : tai_ns - phc_ns;
                    if (delta > 1000000ull) {
                        let_monitor_.state = LetClockState::kUncertain;
                    }
                }
            }
            let_monitor_.state = LetStateFromHealth(clock_health_->state());
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    });
    if (GraphUsesPool(*config_.graph) && pool_ == nullptr) {
        size_t workers = 1;
        for (const deploy::ExecutorSpec& executor : config_.graph->executors) {
            if (executor.type == "pool" && executor.cores.size() > workers) {
                workers = executor.cores.size();
            }
        }
        pool_ = std::make_unique<WorkPool>(workers, 64);
        pool_thread_ = std::thread([this] {
            std::vector<uint64_t> next(pool_components_.size(), pal::MonotonicNs());
            while (!abort_.load(std::memory_order_acquire) &&
                   !clock_stop_.load(std::memory_order_acquire)) {
                const uint64_t now = pal::MonotonicNs();
                for (size_t i = 0; i < pool_components_.size(); ++i) {
                    if (pool_components_[i] == nullptr || now < next[i]) {
                        continue;
                    }
                    Component* component = pool_components_[i];
                    if (pool_ == nullptr ||
                        !pool_->Submit([this, component, i] {
                            const uint64_t t0 = pal::MonotonicNs();
                            if (component != nullptr) {
                                (void)component->Step();
                            }
                            const uint64_t dt = pal::MonotonicNs() - t0;
                            pool_steps_.fetch_add(1, std::memory_order_relaxed);
                            if (i < pool_stats_.size()) {
                                pool_stats_[i].steps += 1;
                                pool_stats_[i].total_step_ns += dt;
                                if (dt > pool_stats_[i].max_step_ns) {
                                    pool_stats_[i].max_step_ns = dt;
                                }
                            }
                        })) {
                        continue;
                    }
                    const uint64_t period =
                        i < pool_period_ns_.size() && pool_period_ns_[i] != 0 ? pool_period_ns_[i]
                                                                             : 10000000ull;
                    next[i] += period;
                    if (next[i] < now) {
                        next[i] = now + period;
                    }
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        });
    }
    if (phase_drive_ || let_drive_) {
        abort_.store(false, std::memory_order_release);
        drive_thread_ = std::thread([this] { DriveLoop(); });
        if (scheduler_ != nullptr && !scheduler_->Start()) {
            Stop();
            return Problem{ErrorKind::kAssembly, "Scheduler::Start() 失败"};
        }
        started_ = true;
        started_at_ns_ = runtime_detail::NowNs();
        return Problem{};
    }
    if (scheduler_ != nullptr && !scheduler_->Start()) {
        Stop();
        return Problem{ErrorKind::kAssembly,
                       "Scheduler::Start() 失败：组件没绑全或某条 ScheduleConfig 非法"
                       "（rate_hz 必须 > 0 且有限，core >= -1，priority >= 0）"};
    }
    started_ = true;
    started_at_ns_ = runtime_detail::NowNs();
    return Problem{};
}

inline void Runtime::Stop() {
    abort_.store(true, std::memory_order_release);
    clock_stop_.store(true, std::memory_order_release);
    if (clock_thread_.joinable()) {
        clock_thread_.join();
    }
    if (pool_thread_.joinable()) {
        pool_thread_.join();
    }
    if (pool_ != nullptr) {
        pool_->Stop();
    }
    if (drive_thread_.joinable()) {
        drive_thread_.join();
    }
    if (scheduler_ != nullptr) {
        // Stop 会 join 每条调度线程：已经在跑的 Step 会跑完，不会在拍中间被砍掉。
        scheduler_->Stop();
    }
    poll_stop_.store(true, std::memory_order_release);
    for (auto& slot : processes_) {
        if (slot->poll_thread.joinable()) {
            slot->poll_thread.join();
        }
    }
    if (!stopped_) {
        stopped_ = true;
        stopped_at_ns_ = runtime_detail::NowNs();
    }
}

inline void Runtime::PollLoop(Runtime* self, ProcessSlot* slot) {
    while (!self->poll_stop_.load(std::memory_order_acquire)) {
        size_t handled = 0;
        for (ServiceServer* server : slot->servers) {
            handled += server->Poll();
        }
        if (slot->context != nullptr) {
            handled += slot->context->PollMergers();
        }
        ++slot->poll_rounds;
        if (handled == 0) {
            // 100 µs 的轮询间隔：一端 1 ms 超时的调用最坏多等 100 µs；空闲时这点
            // 唤醒对 CPU 的影响远小于"把一个核交给自旋"。
            std::this_thread::sleep_for(std::chrono::microseconds(100));
        }
    }
}

inline std::vector<std::string> Runtime::BuiltProcesses() const {
    std::vector<std::string> names;
    names.reserve(processes_.size());
    for (const auto& slot : processes_) {
        names.push_back(slot->name);
    }
    return names;
}

inline void Runtime::DriveLoop() {
    const deploy::GraphSpec& graph = *config_.graph;
    uint64_t base_ns = let_period_ns_ != 0 ? let_period_ns_ : 10000000;
    if (let_period_ns_ == 0) {
        for (const size_t index : plan_.components) {
            const double period_ms = graph.components[index].period_ms;
            if (period_ms > 0) {
                const uint64_t ns = static_cast<uint64_t>(period_ms * 1000000.0);
                if (ns < base_ns) {
                    base_ns = ns;
                }
            }
        }
    }
    const uint32_t degrade_after =
        graph.watchdog.fatal_after == 0 ? 3u : graph.watchdog.fatal_after;
    const bool tai = graph.time_base == "tai";
    auto now_ns = [tai]() -> uint64_t {
        if (tai) {
            uint64_t ns = 0;
            return pal::TryTaiNs(&ns) ? ns : 0;
        }
        return runtime_detail::NowNs();
    };
    uint64_t start_ns = now_ns();
    if (tai && let_drive_) {
        std::string epoch_error;
        if (!let_epoch_.OpenOrCreate(&epoch_error)) {
            abort_.store(true, std::memory_order_release);
            return;
        }
        start_ns = let_epoch_.PublishOrWait(start_ns, 2000000000ull, &epoch_error);
        if (start_ns == 0) {
            abort_.store(true, std::memory_order_release);
            return;
        }
    }
    for (auto& executor : let_executors_) {
        executor->SetRunStart(start_ns);
    }
    uint64_t tick = 0;
    while (!abort_.load(std::memory_order_acquire)) {
        if (graph.time_base == "sim") {
            sim_clock_.Advance(base_ns);
        }
        for (size_t i = 0; i < graph.components.size(); ++i) {
            const deploy::ComponentSpec& component = graph.components[i];
            if (component.trigger != "data" || component.inputs.empty()) {
                continue;
            }
            ComponentContext* view = i < views_.size() ? views_[i] : nullptr;
            if (view == nullptr) {
                continue;
            }
            Subscriber* subscriber = view->Subscribe(component.inputs.front().c_str());
            if (subscriber == nullptr) {
                continue;
            }
            const uint64_t timeout =
                component.period_ms > 0 ? static_cast<uint64_t>(component.period_ms * 1000000.0)
                                        : base_ns;
            if (!subscriber->WaitNotify(timeout)) {
                ++data_trigger_timeouts_;
            }
        }
        if (let_drive_) {
            const uint64_t tick_wall = start_ns + tick * base_ns;
            while (!abort_.load(std::memory_order_acquire) && now_ns() < tick_wall) {
                if (tai && now_ns() == 0) {
                    abort_.store(true, std::memory_order_release);
                    break;
                }
                detail::SleepUntil(tick_wall);
            }
            const uint64_t logical = tick * base_ns;
            let_step_failed_ = false;
            for (size_t i = 0; i < let_executors_.size(); ++i) {
                if (degraded_[i] != 0) {
                    continue;
                }
                const uint32_t ratio = i < let_ratio_.size() ? let_ratio_[i] : 1u;
                if (ratio > 1 && (tick % ratio) != 0) {
                    continue;
                }
                const uint64_t t0 = now_ns();
                (void)let_executors_[i]->FreezeAndCompute(logical);
                const uint64_t dt = now_ns() - t0;
                manual_stats_[i].steps += 1;
                manual_stats_[i].total_step_ns += dt;
                if (dt > manual_stats_[i].max_step_ns) {
                    manual_stats_[i].max_step_ns = dt;
                }
                manual_stats_[i].overruns = let_executors_[i]->stats().overruns;
                const deploy::ComponentSpec& component =
                    graph.components[plan_.components[let_plan_index_[i]]];
                const size_t plan_i = let_plan_index_[i];
                ComponentContext* view = plan_i < views_.size() ? views_[plan_i] : nullptr;
                const uint64_t budget = component.wcet_us > 0
                                            ? static_cast<uint64_t>(component.wcet_us) * 1000ull
                                            : 0;
                if (budget != 0 && dt > budget) {
                    consecutive_overruns_[i] += 1;
                    if (view != nullptr) {
                        (void)view->ReportHealth();
                    }
                    std::string overrun = "count";
                    const auto bound = graph.component_executor.find(component.name);
                    if (bound != graph.component_executor.end()) {
                        for (const deploy::ExecutorSpec& executor : graph.executors) {
                            if (executor.name == bound->second) {
                                overrun = executor.overrun_policy;
                                break;
                            }
                        }
                    }
                    if (overrun == "report") {
                        RuntimeOverrunReport(component.name.c_str(), dt, nullptr);
                    } else if (overrun == "abort") {
                        abort_.store(true, std::memory_order_release);
                    }
                    if (consecutive_overruns_[i] >= degrade_after) {
                        degraded_[i] = 1;
                    }
                } else {
                    consecutive_overruns_[i] = 0;
                }
            }
            if (let_step_failed_) {
                abort_.store(true, std::memory_order_release);
                break;
            }
            for (size_t i = 0; i < let_executors_.size(); ++i) {
                const uint32_t ratio = i < let_ratio_.size() ? let_ratio_[i] : 1u;
                if (ratio > 1 && (tick % ratio) != 0) {
                    continue;
                }
                const uint64_t due = start_ns + logical + let_executors_[i]->config().latency_ns;
                while (!abort_.load(std::memory_order_acquire) && now_ns() < due) {
                    detail::SleepUntil(due);
                }
                let_executors_[i]->PublishReady(now_ns());
            }
        }
        if (phase_drive_ && runner_ != nullptr) {
            runner_->RunTicks(1);
        }
        ++tick;
        const uint64_t next = start_ns + tick * base_ns;
        while (!abort_.load(std::memory_order_acquire) && now_ns() < next) {
            detail::SleepUntil(next);
        }
    }
    for (auto& executor : let_executors_) {
        executor->FlushReady();
    }
}

inline std::vector<Scheduler::Stats> Runtime::Stats() const {
    std::map<std::string, Scheduler::Stats> by_name;
    if (scheduler_ != nullptr) {
        for (const Scheduler::Stats& stats : scheduler_->stats()) {
            by_name[stats.name] = stats;
        }
    }
    for (const Scheduler::Stats& stats : pool_stats_) {
        by_name[stats.name] = stats;
    }
    for (const Scheduler::Stats& stats : manual_stats_) {
        by_name[stats.name] = stats;
    }
    std::vector<Scheduler::Stats> out;
    if (config_.graph != nullptr) {
        out.reserve(plan_.components.size());
        for (const size_t index : plan_.components) {
            if (index >= config_.graph->components.size()) {
                continue;
            }
            const std::string& name = config_.graph->components[index].name;
            const auto found = by_name.find(name);
            if (found != by_name.end()) {
                out.push_back(found->second);
            }
        }
    }
    if (!out.empty()) {
        return out;
    }
    if (scheduler_ != nullptr && owned_.empty() && pool_stats_.empty()) {
        return scheduler_->stats();
    }
    if (scheduler_ == nullptr) {
        out = manual_stats_;
        out.insert(out.end(), pool_stats_.begin(), pool_stats_.end());
        return out;
    }
    out = scheduler_->stats();
    out.insert(out.end(), pool_stats_.begin(), pool_stats_.end());
    out.insert(out.end(), manual_stats_.begin(), manual_stats_.end());
    return out;
}

inline std::vector<std::vector<std::pair<std::string, uint64_t>>> Runtime::Flow() const {
    std::vector<std::vector<std::pair<std::string, uint64_t>>> out;
    out.reserve(instrumented_.size());
    for (const InstrumentedComponent* component : instrumented_) {
        out.push_back(component != nullptr ? component->FlowCounters()
                                           : std::vector<std::pair<std::string, uint64_t>>{});
    }
    return out;
}

inline std::vector<LetExecutor::Stats> Runtime::LetStats() const {
    std::vector<LetExecutor::Stats> out;
    out.reserve(let_executors_.size());
    for (const auto& executor : let_executors_) {
        out.push_back(executor->stats());
    }
    return out;
}

inline std::vector<Histogram::Snapshot> Runtime::Latency() const {
    std::vector<Histogram::Snapshot> out;
    out.reserve(instrumented_.size());
    for (const InstrumentedComponent* component : instrumented_) {
        out.push_back(component != nullptr ? component->StepLatency().Take()
                                           : Histogram::Snapshot{});
    }
    return out;
}

inline std::vector<Runtime::ServiceReport> Runtime::Services() const {
    std::vector<ServiceReport> out;
    for (const auto& slot : processes_) {
        for (const ServiceServer* server : slot->servers) {
            ServiceReport report;
            report.name = server->name();
            report.process = slot->name;
            report.handled = server->handled();
            report.clients = server->clients();
            report.rejected = server->rejected();
            out.push_back(std::move(report));
        }
    }
    return out;
}

inline std::string Runtime::MetricsJson() {
    std::string out = "{";
    bool first = true;
    for (auto& slot : processes_) {
        if (!first) {
            out += ',';
        }
        first = false;
        out += runtime_detail::JsonQuote(slot->name) + ":" + slot->context->metrics().ToJson();
    }
    out += "}";
    return out;
}

inline uint64_t Runtime::PollRounds() const {
    uint64_t rounds = 0;
    for (const auto& slot : processes_) {
        rounds += slot->poll_rounds;
    }
    return rounds;
}

}  // namespace keel::runtime
