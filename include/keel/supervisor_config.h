// Keel 降级链的配置层：把 `degradation` 块的声明接进 Supervisor（header-only）。
//
// 规格见 docs/19-supervisor.md（§2.3 降级配置、§7 测试表）；
// 文本语法的解析在 config.h（`degradation <触发源名> { ... }`，解析期只保证语法与
// “键齐备、值的形式对”）。
//
// 这一层做四件事：
//   ① 把 config::DegradationSpec 的文本值翻成 Level / 纳秒（confirm_ms -> confirm_ns）；
//   ② 在 **Build 期**拒绝坏配置：非法级别名、未注册的动作、重复的 (from, to)、
//      confirm_ms == 0、from == to、恢复期与 recovery_hold_ns 自相矛盾；
//   ③ 把动作表注册到 Supervisor 上并构造它（配置规则在前、手工规则在后）；
//   ④ 把 from > to 的“恢复规则”交回应用：Supervisor 的恢复由静默期 + 确认门驱动，
//      不派发动作，所以恢复动作必须由应用在级别回调里执行（见 FindRecoveryRule）。
//
// 为什么“动作是否注册”必须在 Build 期查：Supervisor 在运行期发现动作缺失时只把
// stats().action_missing 加一，然后**照常迁移级别**——安全状态不能等动作（docs/19
// §8.3）。也就是说“kSafeStop 只是个数字”这种事在运行期只能被计数，拦不住。配置层
// 把动作表当成 Build 的必填输入，于是“配置写了动作但忘了注册”变成一条带行号的
// 启动期错误，而不是上线之后才被发现的一条统计。
//
// 与 deploy::Validate 的分工见 docs/42 §5：图归 Validate，策略归这里。两者的共同
// 约定是“加载期发现问题就拒绝启动”，而不是“运行期静默降级”。

#pragma once

#include "keel/config.h"
#include "keel/supervisor.h"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace keel::supcfg {

/// 一条通过校验的降级规则。
///
/// 与 `DegradationRule` 的区别：字符串自带存储（不依赖调用方的 const char* 寿命），
/// from / to 已解析成 Level，confirm_ns 已换算成纳秒。Build 内部用它构造 Supervisor，
/// 应用也可以用它做启动日志与自检（“声明了几条规则、每条是什么”）。
struct Rule {
    std::string trigger;         // 触发源名（= degradation 块名）
    Level from = Level::kNormal;
    Level to = Level::kNormal;
    uint64_t confirm_ns = 0;     // 由 confirm_ms 换算而来
    std::string action;

    /// 恢复规则：from 比 to 严重。
    ///
    /// Supervisor 只执行 from < to 的规则（构造期会丢弃 from >= to 并计入
    /// stats().invalid_rules），所以恢复规则**不会**交给 Supervisor，而是由应用在
    /// 级别回调里执行动作，见 FindRecoveryRule。
    bool is_recovery() const { return from > to; }
};

/// Build 期唯一的“已注册动作”来源。
///
/// 它同时承担两件事：① 校验配置里出现的动作名；② 给构造出来的 Supervisor 注册动作。
/// 校验与注册用的是同一张表，所以“配置里写了、代码里忘了注册”不可能在 Build 之后
/// 才暴露——这正是 docs/19 §8.3 说的那个最常见的上线事故。
///
/// 空名字被忽略（配置里也不可能引用空动作名：解析期就拒绝空值）。同名重复登记以
/// 最后一次为准（与 Supervisor::OnAction 一致）。
class ActionTable {
public:
    /// 登记“名字 + 实现”。
    ActionTable& Add(std::string name, Supervisor::Action fn);

    /// 只登记名字、不给实现：静态分析工具（没有动作函数可执行）用它校验配置。
    /// Build 遇到配置引用了这种“只有名字”的动作会直接报错，不会让它变成运行期的
    /// action_missing。
    ActionTable& AddName(std::string name);

    /// 这个名字是否登记过。
    bool Has(const std::string& name) const;

    /// 这个名字是否有实现（只登记名字的返回 false）。
    bool Implemented(const std::string& name) const;

    size_t size() const { return entries_.size(); }

    /// 登记顺序的只读视图（Build 按这个顺序注册动作）。
    const std::vector<std::pair<std::string, Supervisor::Action>>& entries() const {
        return entries_;
    }

private:
    std::vector<std::pair<std::string, Supervisor::Action>> entries_;
};

/// Validate / Build 的结果。
///
/// errors 与 config::ParseError 同构（带行号列号），因此“解析期错误”和“Build 期
/// 错误”可以用同一套代码打印、同一套测试断言行号。
struct Result {
    bool ok = false;
    std::vector<config::ParseError> errors;

    /// 通过校验的**配置**规则（降级 + 恢复），按声明顺序。手工规则不在里面。
    std::vector<Rule> rules;
    size_t degradation_rules = 0;  // rules 里 from < to 的条数（Supervisor 会执行）
    size_t recovery_rules = 0;     // rules 里 from > to 的条数（应用在回调里执行）

    /// 仅 Build 且 ok 时非空；动作已按 ActionTable 注册完毕。
    std::unique_ptr<Supervisor> supervisor;
};

namespace detail {

/// 语义错误的构造：行/列都保证 >= 1（与 config.h 的解析错误同一约定）。
inline config::ParseError MakeError(int line, int column, std::string message) {
    config::ParseError error;
    error.line = line < 1 ? 1 : line;
    error.column = column < 1 ? 1 : column;
    error.message = std::move(message);
    return error;
}

/// 所有合法级别名，用 LevelName() 拼出来：不手写第二份，加级别时不会漂移。
inline std::string LevelChoices() {
    std::string text;
    for (uint8_t index = 0; index <= static_cast<uint8_t>(Level::kEmergency); ++index) {
        if (index != 0) {
            text += "、";
        }
        text += LevelName(static_cast<Level>(index));
    }
    return text;
}

/// confirm_ms 的上界：换算成纳秒不能溢出 uint64（约 584 万年，够用）。
inline constexpr uint64_t kMaxConfirmMs = std::numeric_limits<uint64_t>::max() / 1000000ull;

}  // namespace detail

/// 级别名 -> Level。
///
/// 只接受 LevelName() 的输出（normal / degraded / safe_stop / emergency），大小写
/// 敏感：配置是给人读的，模糊匹配只会让 `safeStop`、`Safe_Stop` 这类拼写悄悄变成
/// 合法输入。返回 false 表示不是合法级别名（level 不被修改）。
inline bool ParseLevelName(const std::string& text, Level& level) {
    for (uint8_t index = 0; index <= static_cast<uint8_t>(Level::kEmergency); ++index) {
        const Level candidate = static_cast<Level>(index);
        if (text == LevelName(candidate)) {
            level = candidate;
            return true;
        }
    }
    return false;
}

inline ActionTable& ActionTable::Add(std::string name, Supervisor::Action fn) {
    if (name.empty()) {
        return *this;
    }
    for (auto& entry : entries_) {
        if (entry.first == name) {
            entry.second = std::move(fn);
            return *this;
        }
    }
    entries_.emplace_back(std::move(name), std::move(fn));
    return *this;
}

inline ActionTable& ActionTable::AddName(std::string name) {
    return Add(std::move(name), nullptr);
}

inline bool ActionTable::Has(const std::string& name) const {
    for (const auto& entry : entries_) {
        if (entry.first == name) {
            return true;
        }
    }
    return false;
}

inline bool ActionTable::Implemented(const std::string& name) const {
    for (const auto& entry : entries_) {
        if (entry.first == name) {
            return static_cast<bool>(entry.second);
        }
    }
    return false;
}

/// 校验配置里的降级声明，**不**构造 Supervisor、不执行任何动作（CI / `keel analyze`
/// 一类的静态检查可以直接用）。
///
/// 一次尽量报全：同一条规则可以同时报“级别名非法”和“confirm_ms=0”，但**不会**在
/// 一条已经有错的规则上再报重复——有错的规则不进规则表，也就不占用 (from, to) 的
/// 位置，否则第二条会被一条根本不会生效的规则挡住，错误信息反而更难看懂。
inline Result Validate(const std::vector<config::DegradationSpec>& specs,
                       const ActionTable& actions, const Supervisor::Options& options) {
    Result result;

    /// 已经通过校验的 (from, to)，用于重复判定。
    struct Seen {
        Level from;
        Level to;
        const config::DegradationSpec* spec;
    };
    std::vector<Seen> seen;

    for (const config::DegradationSpec& spec : specs) {
        const size_t errors_before = result.errors.size();
        const std::string label = spec.name.empty() ? std::string("<未命名>") : spec.name;

        if (spec.name.empty()) {
            result.errors.push_back(
                detail::MakeError(spec.line, 1, "degradation 块缺少触发源名"));
        }

        Level from = Level::kNormal;
        const bool from_ok = ParseLevelName(spec.from, from);
        if (!from_ok) {
            result.errors.push_back(detail::MakeError(
                spec.from_line, 1, "degradation \"" + label + "\" 的 from 值 \"" + spec.from +
                                       "\" 不是合法级别；只允许 " + detail::LevelChoices()));
        }
        Level to = Level::kNormal;
        const bool to_ok = ParseLevelName(spec.to, to);
        if (!to_ok) {
            result.errors.push_back(detail::MakeError(
                spec.to_line, 1, "degradation \"" + label + "\" 的 to 值 \"" + spec.to +
                                     "\" 不是合法级别；只允许 " + detail::LevelChoices()));
        }

        uint64_t confirm_ns = 0;
        if (spec.confirm_ms == 0) {
            result.errors.push_back(detail::MakeError(
                spec.confirm_ms_line, 1,
                "degradation \"" + label +
                    "\" 的 confirm_ms=0 非法：确认窗口必须大于 0 毫秒（0 表示下一拍立刻"
                    "降级，等于绕过防抖）"));
        } else if (spec.confirm_ms > detail::kMaxConfirmMs) {
            result.errors.push_back(detail::MakeError(
                spec.confirm_ms_line, 1,
                "degradation \"" + label + "\" 的 confirm_ms=" + std::to_string(spec.confirm_ms) +
                    " 太大：换算成纳秒会溢出 uint64（最大 " +
                    std::to_string(detail::kMaxConfirmMs) + " ms）"));
        } else {
            confirm_ns = spec.confirm_ms * 1000000ull;
        }

        if (!actions.Has(spec.action)) {
            result.errors.push_back(detail::MakeError(
                spec.action_line, 1,
                "degradation \"" + label + "\" 的 action \"" + spec.action +
                    "\" 没有在动作表里注册：Build 期拒绝（运行期只会把 "
                    "stats().action_missing 加一，级别照常迁移）"));
        } else if (!actions.Implemented(spec.action)) {
            result.errors.push_back(detail::MakeError(
                spec.action_line, 1,
                "degradation \"" + label + "\" 的 action \"" + spec.action +
                    "\" 只登记了名字、没有实现（ActionTable::AddName 只能用于静态校验）"));
        }

        if (from_ok && to_ok) {
            if (from == to) {
                result.errors.push_back(detail::MakeError(
                    spec.to_line, 1, "degradation \"" + label + "\" 的 from 和 to 都是 " +
                                         LevelName(from) +
                                         "：级间迁移必须有方向（from < to 是降级，"
                                         "from > to 是恢复）"));
            } else if (from > to && confirm_ns != 0 &&
                       confirm_ns > options.recovery_hold_ns) {
                // 恢复规则声明“安静这么久才恢复”，但 Supervisor 的静默期比它短：
                // 配置会被更早地满足，恢复动作提前执行——这是自相矛盾，不是宽松。
                result.errors.push_back(detail::MakeError(
                    spec.confirm_ms_line, 1,
                    "degradation \"" + label + "\" 的 confirm_ms=" +
                        std::to_string(spec.confirm_ms) +
                        " 比 Supervisor 的 recovery_hold_ns=" +
                        std::to_string(options.recovery_hold_ns) +
                        " ns 长：静默期一到就会恢复，与配置声明的确认窗口矛盾（调大 "
                        "recovery_hold_ns，或把 confirm_ms 改到不超过它）"));
            } else {
                const Seen* first = nullptr;
                for (const Seen& item : seen) {
                    if (item.from == from && item.to == to) {
                        first = &item;
                        break;
                    }
                }
                if (first != nullptr) {
                    result.errors.push_back(detail::MakeError(
                        spec.line, 1,
                        "degradation \"" + label + "\" 与第 " +
                            std::to_string(first->spec->line) + " 行的 \"" +
                            first->spec->name + "\" 重复：同一条 from -> to（" + LevelName(from) +
                            " -> " + LevelName(to) + "）只能有一条规则"));
                }
            }
        }

        if (result.errors.size() != errors_before) {
            continue;  // 这一条有错：不进规则表
        }
        seen.push_back(Seen{from, to, &spec});
        Rule rule;
        rule.trigger = spec.name;
        rule.from = from;
        rule.to = to;
        rule.confirm_ns = confirm_ns;
        rule.action = spec.action;
        result.rules.push_back(std::move(rule));
        if (from < to) {
            ++result.degradation_rules;
        } else {
            ++result.recovery_rules;
        }
    }

    if (options.require_level_coverage) {
        int max_entered = -1;
        bool covered[4] = {};
        for (const Rule& rule : result.rules) {
            if (!(rule.from < rule.to)) {
                continue;
            }
            const int to = static_cast<int>(rule.to);
            if (to >= 0 && to < 4) {
                covered[to] = true;
            }
            if (to > max_entered) {
                max_entered = to;
            }
        }
        for (int level = static_cast<int>(Level::kDegraded); level <= max_entered; ++level) {
            if (!covered[level]) {
                result.errors.push_back(detail::MakeError(
                    1, 1,
                    std::string("级别 ") + LevelName(static_cast<Level>(level)) +
                        " 处于会进入的降级链上，但没有任何规则以它为 to"));
            }
        }
    }

    result.ok = result.errors.empty();
    return result;
}

/// 校验并构造 Supervisor。
///
/// 规则顺序：**配置规则在前（声明顺序）、手工规则在后**。手工规则不做语义校验——
/// 它们是编译期常量，代码就是唯一真相；Supervisor 构造期会把非法手工规则计入
/// stats().invalid_rules、把未注册动作计入 action_missing（docs/19 §9），与引入
/// 配置层之前完全一致。也就是说编程接口没有被配置挤掉，只是多了一条来源。
inline Result Build(const std::vector<config::DegradationSpec>& specs, const ActionTable& actions,
                    const std::vector<DegradationRule>& manual_rules = {},
                    const Supervisor::Options& options = Supervisor::Options{}) {
    Result result = Validate(specs, actions, options);
    if (!result.ok) {
        return result;
    }
    std::vector<DegradationRule> rules;
    rules.reserve(result.degradation_rules + manual_rules.size());
    for (const Rule& rule : result.rules) {
        if (rule.is_recovery()) {
            continue;  // 恢复规则交给应用在级别回调里执行，见 FindRecoveryRule
        }
        // result.rules 在整个函数（含 Supervisor 构造）期间都有效，而 Supervisor
        // 构造时会复制这些字符串，所以 c_str() 不会悬垂。
        rules.push_back(DegradationRule{rule.trigger.c_str(), rule.from, rule.to, rule.confirm_ns,
                                        rule.action.c_str()});
    }
    rules.insert(rules.end(), manual_rules.begin(), manual_rules.end());
    result.supervisor = std::make_unique<Supervisor>(std::move(rules), options);
    for (const auto& entry : actions.entries()) {
        result.supervisor->OnAction(entry.first.c_str(), entry.second);
    }
    return result;
}

/// 直接吃 config::Parse 的结果：解析有错就原样返回那些错误（带行号），不构造任何
/// 东西——半成品配置不许变成一条降级链。
inline Result Build(const config::ParseResult& parsed, const ActionTable& actions,
                    const std::vector<DegradationRule>& manual_rules = {},
                    const Supervisor::Options& options = Supervisor::Options{}) {
    if (!parsed.ok) {
        Result rejected;
        rejected.errors = parsed.errors;
        if (rejected.errors.empty()) {
            // 违反“ok == false 至少一条错误”的内部约定时才可能走到这里；宁可给一条
            // 说不清位置的错误，也不要返回一个“失败了但没有原因”的结果。
            rejected.errors.push_back(
                detail::MakeError(1, 1, "配置解析失败，但没有给出任何错误信息"));
        }
        return rejected;
    }
    return Build(parsed.degradations, actions, manual_rules, options);
}

/// 查“离开 from 这一级（向更轻的方向）时该执行哪个恢复动作”。没有匹配返回 nullptr。
///
/// 恢复动作的执行者是**应用**：Supervisor 的恢复路径只做级别迁移，不派发动作
/// （docs/19 §4.3：降级动作名表达“进入更安全的一级”，恢复的语义不同）。典型接法：
///
///     supervisor.SetLevelCallback([&](Level from, Level to) {
///         if (const supcfg::Rule* rule = supcfg::FindRecoveryRule(built.rules, from)) {
///             // 自己起线程 / 投递到执行器，不要在 Tick 线程里阻塞
///             resume_async(rule->action);
///         }
///     });
///
/// 关于 `to`：Supervisor 逐级恢复（一次一级），所以动作在“离开 from”的那一步执行，
/// 可能还没到规则声明的 `to`；`to` 记录的是这次恢复的目标级别，用于重复检查与日志。
inline const Rule* FindRecoveryRule(const std::vector<Rule>& rules, Level from) {
    for (const Rule& rule : rules) {
        if (rule.is_recovery() && rule.from == from) {
            return &rule;
        }
    }
    return nullptr;
}

}  // namespace keel::supcfg
