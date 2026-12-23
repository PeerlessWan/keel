// Keel 部署 profile：同一份图，多套部署参数（header-only）。
//
// 设计意图（docs/02-api.md §5.3）：**同一份组件图，多种部署**。开发机不绑核、
// SCHED_OTHER、低频跑；生产机隔离核、SCHED_FIFO、高优先级；仿真台又是另一套。
// 没有 profile 时这些差异只能写死在装配代码里，换个环境要改代码、重新编译——
// 而"改代码"是这三种环境里唯一不该做的事，因为图（组件、通道、拓扑）并没有变。
//
// 本文件只做三件事：**选 profile、打补丁、重新校验**。
//
//   1. 选：按名字在 `profiles:` 块里找到那一条。找不到就报错，并把**所有可用
//      名字连同行号**列出来——"换个 profile 跑"是部署时的常规动作，选错名字的
//      代价不该是翻文件。
//   2. 打补丁：把 `overrides` 的每一项写到 GraphSpec 的对应字段上，同时记下
//      "改了谁、从什么改到什么"（`Override`），供 `Audit()` 打印。
//   3. 重新校验：**覆盖之后必须重跑 deploy::Validate**。profile 能把一条本来
//      合法的图改成非法的：周期改小 -> E_CPU_OVERRUN；LET 的抖动改大 ->
//      E_LET_HISTORY_TOO_SHALLOW；周期改成 0 -> E_INVALID_TIMING。这正是
//      profile 最危险的失败模式——**图加载成功、行为已经不对**，所以校验失败
//      时必须拒绝，且错误信息里要指明是哪个 profile 的哪几处覆盖造成的。
//
// ---------------------------------------------------------------- 覆盖白名单
//
// 唯一原则：**能改的是"估算"和"节拍"，不能改的是"结构"和"契约"。**
//
//   字段             为什么可以覆盖
//   ---------------  ----------------------------------------------------------
//   period_ms        纯节拍。只影响 Validate 的利用率口径与装配时的 rate_hz
//                    （ScheduleConfig::rate_hz = 1000 / period_ms）；不改变任何
//                    共享内存段的布局，也不改变"一次发布，读者看到什么"。
//   wcet_us          纯估算。只进 E_CPU_OVERRUN 的分子，运行期不做抢占决策，
//                    也不写进任何段。开发机往往用乐观估计，生产机用实测值。
//   jitter_bound_ms  纯估算。只进 LET 深度推导 depth_min = ceil(jitter/source)+1，
//                    而 Validate 会按覆盖后的新值重新推导（见下）。
//
// 明确**拒绝**的字段（写进 overrides 直接报错，逐条论证见 docs/60-profiles.md §3）：
//
//   payload_bytes / history / delivery / subscribers / many / type
//      通道字段。改一条通道的载荷，等于要求**所有订阅者**的槽位大小、段字节数、
//      内存池预算、乃至 idl 的布局哈希一起变；订阅者是另一份编译产物，它不会
//      因为你换了 profile 而重新编译。这是 ABI 变更，不是部署变更。
//   name / process / inputs / outputs / let / input_delivery / input_types /
//   output_types
//      组件字段。改拓扑（process、inputs/outputs）或执行语义（let、投递语义
//      要求）改变的是"谁给谁供数"，那是**另一张图**，不是同一张图的另一种部署。
//
// 白名单是"字段级"而不是"组件级"的：键写成 `<组件名>.<字段>`，粒度到某个组件的
// 某一个时间参数，这样审计能精确说出"dev 把 detector 的周期从 20 ms 改成了
// 50 ms"，而不是"dev 覆盖了 detector"。
//
// ---------------------------------------------------------------- executor
//
// `profiles.<name>.executor` 引用 `executors:` 里声明的名字，语义是**默认执行器**
// 而不是强制覆盖：
//
//     component_executor[组件]（显式逐组件映射）  >  profile 的 executor  >  不绑核
//
// Create 会把它**物化**进图：给没有显式映射的组件填 `component_executor`，再把
// 装配器拿到的就是一张普通的、已经选好执行器的图——**它不需要知道 profile 存在**。
// `graph.executors` 为空（文档没写 executors 块）时只透传名字，不物化也不报错。
//
// 刻意**不裁剪** `graph.executors`：没被任何组件引用的执行器留着，由
// `deploy::Validate` 发一条 W_EXECUTOR_UNUSED。理由有两条——
//   1. 预算不会被它撑大：`ExecutorStackBytes` / `ExecutorThreadCounts` 按"引用
//      该执行器的组件数"算，count == 0 直接跳过（deployment.h）；
//   2. 裁剪会让"这套部署声明了但没用到"和"根本没声明"再也分不开，而前者正是
//      切 profile 时最该看见的信息。
//
// ---------------------------------------------------------------- 稳定错误码
//
// Create 失败时 `*error` 的每一行都以稳定错误码开头（测试与脚本按 code 断言，
// 不随文案变化）：
//
//   E_PROFILE_BAD_ARGUMENT        yaml_text 是空指针
//   E_PROFILE_YAML                部署配置本身没解析通过（行列号原样透出）
//   E_PROFILE_BASE_INVALID        基础图就过不了 Validate（与 profile 无关，先修图）
//   E_PROFILE_NO_PROFILES         文档里没有 profiles 块
//   E_PROFILE_UNKNOWN             profile 名不存在（列出可用名字与行号）
//   E_PROFILE_UNKNOWN_EXECUTOR    executor 引用了 executors 里没有的名字
//   E_PROFILE_BAD_KEY             override 键不是 <组件名>.<字段>
//   E_PROFILE_FIELD_NOT_ALLOWED   字段不在白名单里
//   E_PROFILE_UNKNOWN_COMPONENT   override 指向不存在的组件
//   E_PROFILE_BAD_VALUE           值不是数字
//   E_PROFILE_INVALID_GRAPH       覆盖后的图过不了 Validate（profile 把图改坏了）
//
// 与 yaml.h 的分工：yaml.h 负责"写成什么样、写在第几行"（语法与形状），本文件
// 负责"允许改什么、改成什么、改完还合法吗"（策略与语义）。两者都只依赖标准库
// 与 deployment.h，不依赖 PAL，因此 `keel analyze` 与 CI 可以在没有运行期的
// 环境里用同一套判定。

#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "keel/deployment.h"
#include "keel/yaml.h"

namespace keel {

/// 一份"打好补丁"的部署：GraphSpec + 这次覆盖的审计记录。
///
/// 构造只能走 `Create()`：一个 Profile 要么带着**已经通过 deploy::Validate**
/// 的图，要么不存在。没有"半成品 Profile"这种状态，调用方也就不需要记得
/// "用完还要再校验一次"。
class Profile {
public:
    /// 一条被真正应用上的覆盖（审计用）。
    ///
    /// `from` / `to` 是 `deploy::detail::Num` 的紧凑文本形式（20 -> "20"），
    /// 直接进日志与事故报告：部署事故的第一句话通常是"生产上跑的是哪套参数"，
    /// 第二句是"和开发机差在哪"。
    struct Override {
        std::string component;
        std::string field;
        std::string from;
        std::string to;
    };

    /// 从 YAML 文本 + profile 名，生成一份打了补丁的 GraphSpec。
    ///
    /// 成功返回 Profile（内含的图一定通过 deploy::Validate）；失败返回 nullopt，
    /// 并把原因写进 `*error`（可为 nullptr），每行以稳定错误码开头。
    ///
    /// `profile_name` 为空（或 nullptr）表示**不选 profile**：返回基础图本身，
    /// overrides 为空。这是"没有 profile 的旧调用方"的入口，行为与直接用
    /// `yaml::ParseDeploymentYaml` 完全一致（只有一点更严格：基础图必须通过
    /// deploy::Validate，否则一样返回 nullopt）。
    static std::optional<Profile> Create(const char* yaml_text, const char* profile_name,
                                         std::string* error);

    /// profile 名；空串表示"基础图"（Create 时传了空名字）。
    const std::string& name() const { return name_; }

    /// 引用的 executor 名（`ScheduleConfig` 的核绑定 / 策略 / 优先级落在哪一套上）。
    ///
    /// 语义是**默认执行器**，不是强制覆盖：
    ///
    ///     component_executor[组件]（显式逐组件映射）  >  profile 的 executor  >  不绑核
    ///
    /// Create 会把它物化进 `GraphSpec`（见 profile_detail::ApplyExecutor）：给没有
    /// 显式映射的组件写 `component_executor[c] = executor`。装配器**不需要知道
    /// profile 存在**——它读的就是一张普通的、已经选好执行器的图。`graph.executors`
    /// 为空（文档没写 executors 块）时本文件只透传名字，不物化、不报错。
    const std::string& executor() const { return executor_; }

    /// 覆盖后的图。调用方可以直接交给装配器/`Context::Build`。
    const deploy::GraphSpec& graph() const { return graph_; }

    /// 这层 profile 相对基础图改了哪些字段（按 overrides 的书写顺序）。
    /// `from == to` 表示显式写了一条实际上没变化的覆盖（审计里会标出来）。
    const std::vector<Override>& overrides() const { return overrides_; }

    /// 覆盖后的图在 deploy::Validate 下的**警告**（error 级已让 Create 失败）。
    /// 用于"换 profile 之后多出来的告警"这类排查。
    const std::vector<deploy::Diagnostic>& diagnostics() const { return diagnostics_; }

    /// 审计文本：这个 profile 相对基础图改了什么、覆盖后的图什么状态。
    ///
    /// 多行、稳定、可直接写日志。样例见 docs/60-profiles.md §5。
    std::string Audit() const;

    /// 文档里声明的所有 profile 名（按源顺序）。只做**语法**解析：即使图里有
    /// 字段错误也能列出名字——"文件加载失败但我想知道有哪些 profile"正是它的
    /// 用途之一。解析失败时返回空表并写 `*error`（可为 nullptr）。
    static std::vector<std::string> Names(const char* yaml_text, std::string* error);

private:
    Profile() = default;

    std::string name_;
    std::string executor_;
    int line_ = 0;  // profile 名在源文本里的行号（审计用；0 表示基础图）
    deploy::GraphSpec graph_;
    std::vector<Override> overrides_;
    std::vector<deploy::Diagnostic> diagnostics_;
};

namespace profile_detail {

// ---------------------------------------------------------------- 白名单
//
// 白名单本体。三项都是 ComponentSpec 里的 double 时间参数，因此一张
// "字段名 -> 成员指针" 的表就够；新增一项必须同时改文件头的论证与
// docs/60-profiles.md §3，否则测试（profile_test.cc 的 TestWhitelist）会红。

struct FieldBinding {
    const char* name;
    double deploy::ComponentSpec::*member;
};

inline constexpr FieldBinding kFields[] = {
    {"period_ms", &deploy::ComponentSpec::period_ms},
    {"wcet_us", &deploy::ComponentSpec::wcet_us},
    {"jitter_bound_ms", &deploy::ComponentSpec::jitter_bound_ms},
};

inline const FieldBinding* FindField(const std::string& name) {
    for (const FieldBinding& field : kFields) {
        if (name == field.name) {
            return &field;
        }
    }
    return nullptr;
}

inline std::vector<std::string> FieldNames() {
    std::vector<std::string> names;
    for (const FieldBinding& field : kFields) {
        names.emplace_back(field.name);
    }
    return names;
}

/// 白名单的文本形式，用于错误信息与文档对齐。
inline std::string FieldList() { return deploy::detail::Join(FieldNames(), "、"); }

// ---------------------------------------------------------------- 文本小工具

/// 追加一条带稳定错误码的错误；一次调用一行。
inline void AppendError(std::string* text, const std::string& code, const std::string& message) {
    *text += code;
    *text += ": ";
    *text += message;
    *text += '\n';
}

/// 给多行文本的每一行加前缀（把 deploy::Format 的诊断贴进错误信息时对齐）。
inline std::string Indent(const std::string& text, const std::string& prefix) {
    std::string out;
    size_t begin = 0;
    while (begin < text.size()) {
        size_t end = text.find('\n', begin);
        if (end == std::string::npos) {
            end = text.size();
        }
        if (end > begin) {
            out += prefix;
            out += text.substr(begin, end - begin);
            out += '\n';
        }
        begin = end + 1;
    }
    return out;
}

inline std::string Join(const std::vector<std::string>& items) {
    return deploy::detail::Join(items, "、");
}

inline std::string Where(int line, int column) {
    return "第 " + std::to_string(line) + " 行第 " + std::to_string(column) + " 列: ";
}

// ---------------------------------------------------------------- override 解析

/// `<组件名>.<字段>` 的拆分结果。
struct SplitKey {
    bool ok = false;
    std::string component;
    std::string field;
};

/// 按**最后一个** '.' 拆：字段名里没有 '.'，组件名里可以有。
///
/// 组件名允许含 '.' 不是为了好看——现成的图里就有 `perception.detector` 这种
/// 命名。按第一个点拆会把这类名字的 override 全部判错。
inline SplitKey SplitOverrideKey(const std::string& key) {
    SplitKey split;
    const size_t dot = key.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 >= key.size()) {
        return split;
    }
    split.component = key.substr(0, dot);
    split.field = key.substr(dot + 1);
    split.ok = true;
    return split;
}

/// 覆盖值必须是数字。YAML 层已经把容器挡在外面，这里只剩标量类型与 null。
inline bool ReadNumber(const yaml::ProfileOverrideSpec& raw, double* out) {
    if (raw.kind == yaml::NodeKind::kInt) {
        *out = static_cast<double>(raw.integer);
        return true;
    }
    if (raw.kind == yaml::NodeKind::kFloat) {
        *out = raw.number;
        return true;
    }
    return false;
}

inline deploy::ComponentSpec* FindComponent(deploy::GraphSpec* graph, const std::string& name) {
    for (deploy::ComponentSpec& component : graph->components) {
        if (component.name == name) {
            return &component;
        }
    }
    return nullptr;
}

inline std::vector<std::string> ComponentNames(const deploy::GraphSpec& graph) {
    std::vector<std::string> names;
    names.reserve(graph.components.size());
    for (const deploy::ComponentSpec& component : graph.components) {
        names.push_back(component.name);
    }
    return names;
}

/// profile 绑定的占位文本：`component_executor` 里没写 = 走默认调度（不绑核、
/// SCHED_OTHER）。审计里用它说清"改之前是什么"。
inline constexpr const char* kDefaultExecutorLabel = "（默认调度）";

/// 把 profile 的默认执行器物化进图。
///
/// 两步（任何一步失败都返回 false 并写 `*error`）：
///   1. 查名字：`graph.executors` 为空时**不查**——那是"这张图不描述绑核意图"，
///      名字只是一个待装配层解释的字符串，凭空报错会把"还没写 executors 块的图"
///      判死。非空时名字必须存在，否则拦住"把 prod-exec 写成 prodexec"——后果是
///      生产环境悄悄用默认策略跑，正是 profile 要消灭的那类事故。
///   2. 给**没有显式映射**的组件写 `component_executor[c] = executor`，并逐条
///      记进 `*overrides`（审计要能回答"这套 profile 把哪些组件挪到了哪个执行器"）。
///
/// **不裁剪 `graph.executors`**：没被引用的执行器留在图里，由 `deploy::Validate`
/// 发一条 W_EXECUTOR_UNUSED。裁剪不会省下任何预算（预算按引用计数算，count == 0
/// 直接跳过），却会把"声明了但这次没用到"和"根本没声明"这两件事抹平成一件。
///
/// `owner` 是错误信息的前缀（`第 N 行第 M 列: profile "dev" `），由调用方拼好，
/// 这样本函数不需要知道 YAML 层的行列号。
inline bool ApplyExecutor(deploy::GraphSpec* graph, const std::string& executor,
                          const std::string& owner, std::vector<Profile::Override>* overrides,
                          std::vector<deploy::Diagnostic>* warnings, std::string* error) {
    if (executor.empty() || graph->executors.empty()) {
        return true;  // 没写 executor，或这张图本来就不描述绑核意图
    }
    bool declared = false;
    for (const deploy::ExecutorSpec& spec : graph->executors) {
        if (spec.name == executor) {
            declared = true;
            break;
        }
    }
    if (!declared) {
        std::vector<std::string> names;
        names.reserve(graph->executors.size());
        for (const deploy::ExecutorSpec& spec : graph->executors) {
            names.push_back(spec.name.empty() ? std::string("（空名字）") : spec.name);
        }
        AppendError(error, "E_PROFILE_UNKNOWN_EXECUTOR",
                    owner + "的 executor \"" + executor + "\" 不在 executors 块里；可用的执行器：" +
                        Join(names));
        return false;
    }

    size_t bound = 0;
    for (const deploy::ComponentSpec& component : graph->components) {
        if (graph->component_executor.find(component.name) != graph->component_executor.end()) {
            continue;  // 显式逐组件映射优先，profile 只补默认值
        }
        graph->component_executor[component.name] = executor;
        overrides->push_back(Profile::Override{component.name, "executor", kDefaultExecutorLabel,
                                               executor});
        ++bound;
    }
    if (bound == 0 && !graph->components.empty()) {
        // 全都是显式映射：profile 的 executor 一个组件都没绑上。不阻断（图本身
        // 合法），但必须说出来——"我设了 executor 却什么都没变"是最难查的一类。
        warnings->push_back(deploy::Diagnostic{
            deploy::Diagnostic::Level::kWarning, "W_PROFILE_EXECUTOR_UNUSED",
            owner + "的 executor \"" + executor + "\" 没有生效：所有组件都已有显式 "
            "component_executor 映射（显式映射优先于 profile 的默认执行器）"});
    }
    return true;
}

/// "可用 profile: dev（第 12 行）、prod（第 20 行）"。带行号是为了让报错能直接
/// 跳到定义处——profile 名拼错的下一步永远是"回去看一眼到底有哪些"。
inline std::vector<std::string> ProfileLabels(const std::vector<yaml::ProfileSpec>& profiles) {
    std::vector<std::string> labels;
    labels.reserve(profiles.size());
    for (const yaml::ProfileSpec& profile : profiles) {
        std::string label = profile.name;
        if (profile.line > 0) {
            label += "（第 " + std::to_string(profile.line) + " 行）";
        }
        labels.push_back(std::move(label));
    }
    return labels;
}

}  // namespace profile_detail

inline std::optional<Profile> Profile::Create(const char* yaml_text, const char* profile_name,
                                              std::string* error) {
    std::string scratch;
    std::string* sink = error != nullptr ? error : &scratch;
    sink->clear();
    namespace detail = profile_detail;

    if (yaml_text == nullptr) {
        detail::AppendError(sink, "E_PROFILE_BAD_ARGUMENT", "yaml_text 是空指针");
        return std::nullopt;
    }
    const std::string text(yaml_text);
    const std::string wanted = profile_name != nullptr ? std::string(profile_name) : std::string();

    // ---- 1. 解析：profile 不是绕开解析错误的旁路 ------------------------------
    yaml::DeploymentResult parsed = yaml::ParseDeployment(text);
    if (!parsed.ok) {
        detail::AppendError(sink, "E_PROFILE_YAML",
                            "部署配置本身没有解析通过；profile 不会改变这一步的结果：");
        *sink += detail::Indent(yaml::Format(parsed.errors), "  ");
        return std::nullopt;
    }
    deploy::GraphSpec graph = std::move(parsed.deployment.graph);

    // ---- 2. 选 profile ------------------------------------------------------
    const yaml::ProfileSpec* spec = nullptr;
    for (const yaml::ProfileSpec& candidate : parsed.deployment.profiles) {
        if (candidate.name == wanted) {
            spec = &candidate;
            break;
        }
    }
    if (!wanted.empty() && spec == nullptr) {
        if (parsed.deployment.profiles.empty()) {
            detail::AppendError(sink, "E_PROFILE_NO_PROFILES",
                                "文档里没有 profiles 块，选不中 profile \"" + wanted +
                                    "\"；先加一个 profiles: 块（写法见 docs/60-profiles.md §2）");
        } else {
            detail::AppendError(sink, "E_PROFILE_UNKNOWN",
                                "profile \"" + wanted + "\" 不存在；可用的 profile：" +
                                    detail::Join(
                                        detail::ProfileLabels(parsed.deployment.profiles)) +
                                    "（名字大小写敏感）");
        }
        return std::nullopt;
    }

    // ---- 3. 基础图必须先合法：别把基础图的问题算到 profile 头上 --------------
    // 顺序很重要。先校验基础图，再应用覆盖，再校验覆盖后的图：三段式让每条
    // 诊断都能归因——"图本来就坏了"与"这层 profile 把它改坏了"是两种完全不同的
    // 处理方式（前者改图，后者改 profile 或改约束）。
    std::vector<deploy::Diagnostic> base = deploy::Validate(graph);
    if (deploy::HasError(base)) {
        detail::AppendError(sink, "E_PROFILE_BASE_INVALID",
                            "基础图没有通过 deploy::Validate（与 profile 无关，先修图）：");
        *sink += detail::Indent(deploy::Format(base), "  ");
        return std::nullopt;
    }
    if (spec == nullptr) {  // wanted 为空：不带 profile 加载，基础图原样返回
        Profile profile;
        profile.graph_ = std::move(graph);
        profile.diagnostics_ = std::move(base);
        return profile;
    }

    // ---- 4. 打补丁：逐条校验、逐条记录 --------------------------------------
    // 一次报全所有坏 override，而不是遇到第一条就返回：一份 profile 的错通常
    // 是同一个作者在同一次编辑里写下的，一次列全比"改一条、再跑一次"省得多。
    const std::string available_components =
        graph.components.empty() ? "（无）" : detail::Join(detail::ComponentNames(graph));
    std::string failures;
    std::vector<Override> applied;
    applied.reserve(spec->overrides.size());
    for (const yaml::ProfileOverrideSpec& raw : spec->overrides) {
        const detail::SplitKey key = detail::SplitOverrideKey(raw.key);
        if (!key.ok) {
            detail::AppendError(&failures, "E_PROFILE_BAD_KEY",
                                detail::Where(raw.key_line, raw.key_column) + "profile \"" +
                                    wanted + "\" 的 override 键 \"" + raw.key +
                                    "\" 不是 <组件名>.<字段> 的形式；可覆盖的字段：" +
                                    detail::FieldList());
            continue;
        }
        const detail::FieldBinding* field = detail::FindField(key.field);
        if (field == nullptr) {
            detail::AppendError(&failures, "E_PROFILE_FIELD_NOT_ALLOWED",
                                detail::Where(raw.key_line, raw.key_column) + "profile \"" +
                                    wanted + "\" 想覆盖 \"" + raw.key + "\" 的字段 \"" + key.field +
                                    "\"，它不在白名单里；profile 只能改 " + detail::FieldList() +
                                    "（结构与契约字段必须由基础图决定，论证见 "
                                    "docs/60-profiles.md §3）");
            continue;
        }
        deploy::ComponentSpec* component = detail::FindComponent(&graph, key.component);
        if (component == nullptr) {
            detail::AppendError(&failures, "E_PROFILE_UNKNOWN_COMPONENT",
                                detail::Where(raw.key_line, raw.key_column) + "profile \"" +
                                    wanted + "\" 的 override \"" + raw.key +
                                    "\" 指向不存在的组件 \"" + key.component + "\"；可用的组件：" +
                                    available_components);
            continue;
        }
        double value = 0.0;
        if (!detail::ReadNumber(raw, &value)) {
            detail::AppendError(&failures, "E_PROFILE_BAD_VALUE",
                                detail::Where(raw.value_line, raw.value_column) + "profile \"" +
                                    wanted + "\" 的 override \"" + raw.key +
                                    "\" 期望数字（整数或浮点），实际是" + raw.describe);
            continue;
        }
        const std::string from = deploy::detail::Num(component->*(field->member));
        component->*(field->member) = value;
        applied.push_back(Override{key.component, key.field, from, deploy::detail::Num(value)});
    }
    if (!failures.empty()) {
        *sink = failures;
        return std::nullopt;
    }

    // ---- 5. executor：把 profile 的默认执行器物化进图 ------------------------
    // 装配器读到的始终是一张普通的图（`component_executor` 已按"显式映射优先"
    // 填好），**它不需要知道 profile 存在**。
    std::vector<deploy::Diagnostic> profile_notes;
    const int owner_line = spec->executor_line > 0 ? spec->executor_line : spec->line;
    const std::string owner = "第 " + std::to_string(owner_line) + " 行: profile \"" + wanted +
                              "\" ";
    if (!detail::ApplyExecutor(&graph, spec->executor, owner, &applied, &profile_notes, sink)) {
        return std::nullopt;
    }

    // ---- 6. 重新校验：覆盖把图改坏了要在这里拦住 ----------------------------
    // 不重跑校验的后果是"加载成功、行为不对"：周期改小到 CPU 超载、LET 抖动
    // 改大到历史深度不足、周期改成 0——这些在运行期表现为超时和丢帧，而不是
    // 一条能定位的错误。
    std::vector<deploy::Diagnostic> diagnostics = deploy::Validate(graph);
    if (deploy::HasError(diagnostics)) {
        std::string detail_text;
        for (const Override& override_entry : applied) {
            detail_text += "  " + override_entry.component + "." + override_entry.field + ": " +
                           override_entry.from + " -> " + override_entry.to + "\n";
        }
        if (detail_text.empty()) {
            detail_text = "  （无）\n";
        }
        detail::AppendError(sink, "E_PROFILE_INVALID_GRAPH",
                            "profile \"" + wanted +
                                "\" 覆盖后的图没有通过 deploy::Validate；覆盖内容：");
        *sink += detail_text;
        *sink += detail::Indent(deploy::Format(diagnostics), "  ");
        return std::nullopt;
    }
    // profile 自己的说明性告警（例如 executor 没生效）排在图的诊断之后。
    diagnostics.insert(diagnostics.end(), profile_notes.begin(), profile_notes.end());

    Profile profile;
    profile.name_ = wanted;
    profile.executor_ = spec->executor;
    profile.line_ = spec->line;
    profile.graph_ = std::move(graph);
    profile.overrides_ = std::move(applied);
    profile.diagnostics_ = std::move(diagnostics);
    return profile;
}

inline std::string Profile::Audit() const {
    namespace detail = profile_detail;
    std::string text;
    if (name_.empty()) {
        text = "基础图（没有选 profile）\n";
    } else {
        text = "profile \"" + name_ + "\"";
        if (line_ > 0) {
            text += "（第 " + std::to_string(line_) + " 行声明";
            text += executor_.empty() ? "，没有 executor）" : "）";
        }
        text += '\n';
        if (!executor_.empty()) {
            text += "  executor: \"" + executor_ + "\"\n";
        }
        if (overrides_.empty()) {
            text += "  没有应用任何 override：图与基础图逐字段相同\n";
        } else {
            text += "  覆盖 " + std::to_string(overrides_.size()) + " 处（相对基础图）：\n";
            for (const Override& override_entry : overrides_) {
                text += "  " + override_entry.component + "." + override_entry.field + ": " +
                        override_entry.from + " -> " + override_entry.to;
                if (override_entry.from == override_entry.to) {
                    text += "（与基础图相同，无实际变化）";
                }
                text += '\n';
            }
        }
    }
    size_t errors = 0;
    size_t warnings = 0;
    for (const deploy::Diagnostic& diagnostic : diagnostics_) {
        if (diagnostic.level == deploy::Diagnostic::Level::kError) {
            ++errors;
        } else {
            ++warnings;
        }
    }
    text += name_.empty() ? "  deploy::Validate：" : "  覆盖后 deploy::Validate：";
    text += std::to_string(errors) + " error，" + std::to_string(warnings) + " warning\n";
    if (!diagnostics_.empty()) {
        text += detail::Indent(deploy::Format(diagnostics_), "  ");
    }
    return text;
}

inline std::vector<std::string> Profile::Names(const char* yaml_text, std::string* error) {
    std::vector<std::string> names;
    std::string scratch;
    std::string* sink = error != nullptr ? error : &scratch;
    sink->clear();
    if (yaml_text == nullptr) {
        profile_detail::AppendError(sink, "E_PROFILE_BAD_ARGUMENT", "yaml_text 是空指针");
        return names;
    }
    const yaml::ParseResult parsed = yaml::Parse(yaml_text);
    if (!parsed.ok) {
        profile_detail::AppendError(sink, "E_PROFILE_YAML",
                                    "语法解析没有通过，读不出 profile 名：");
        *sink += profile_detail::Indent(yaml::Format(parsed.errors), "  ");
        return names;
    }
    const yaml::Node* profiles = yaml::FindMember(parsed.document.root, "profiles");
    if (profiles == nullptr || profiles->kind != yaml::NodeKind::kMapping) {
        return names;
    }
    names = profiles->keys;
    return names;
}

}  // namespace keel
