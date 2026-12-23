// 部署图的渲染实现：DOT 与 Mermaid。**唯一**一份，供两个命令行工具共用：
//
//   tools/graph_export.cc  —— 独立工具 `graph_export --config F --format dot`
//   tools/keel_cli.cc      —— 运维工具 `keel-cli graph --config F --format dot`
//
// 为什么抽成头文件而不是各写一份：这两条命令的输出必须**逐字节相同**，
// 否则同一份配置在 CI（graph_export）与现场（keel-cli）上会得出两张不同的图，
// 排障时没人知道该信哪张。抽出来之后，"复用逻辑"是编译期保证的，不是约定。
//
// 设计约定（与 tools/graph_export.md 一致，改动前先读那份文档）：
// 1. 组件是节点，按 process 分进 `subgraph cluster_<process>`；通道是
//    `shape=ellipse` 的节点，发布/订阅各一条边。这样一眼能看出谁写谁读，
//    而不是把通道直接画成组件之间的箭头（多发布者/多订阅者会糊成一团）。
// 2. 所有名字都放在双引号里并转义（DOT 的 `"`/`\`，Mermaid 的实体编码），
//    因为配置允许名字里带空格、引号、反斜杠甚至换行。标识符绝不裸写。
// 3. 渲染层不调用 deploy::Validate：调用方负责"校验不通过就不渲染"。
//    本文件只做纯文本生成，没有 IO、没有全局状态，可重入。
// 4. 输出的行尾一律 LF：调用方负责保证 stdout 是二进制模式（POSIX 本来就是）。
// 5. **非默认的安全开关必须画在通道节点上**（auth= / integrity=）。它们改的是线
//    格式（槽位内的 e2e 头 + tag）与段布局（段尾 CRC 数组），看图的人看不见就会把
//    这条通道当成普通通道。默认值（none / off）不标——"没声明"不该占一行，也让加
//    这两个键之前的所有图输出逐字节不变（tools/graph_export.md 的样例依赖这一点）。

#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "keel/deployment.h"

namespace keel {
namespace graph {

using keel::deploy::ChannelSpec;
using keel::deploy::ComponentSpec;
using keel::deploy::GraphSpec;

// ---------------------------------------------------------------- 文本工具

inline std::string ToLowerAscii(const std::string& text) {
    std::string lower = text;
    for (char& ch : lower) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    return lower;
}

inline std::string FormatDouble(double value) {
    char buffer[512];
    const int written = std::snprintf(buffer, sizeof(buffer), "%.2f", value);
    if (written < 0) {
        return "0.00";
    }
    if (static_cast<size_t>(written) >= sizeof(buffer)) {
        return std::to_string(value);  // 极端量级：交给标准库，不越界读
    }
    return std::string(buffer, static_cast<size_t>(written));
}

/// 周期标签：20.0 -> "20ms"，0.5 -> "0.5ms"。
inline std::string FormatPeriod(double period_ms) {
    return keel::deploy::detail::Num(period_ms) + "ms";
}

/// 组件的单核利用率：wcet_us / (period_ms × 1000)。period 非正时返回 0，
/// 正常情况下 E_INVALID_TIMING 已经先一步拒绝导出。
inline double ComponentUtilization(const ComponentSpec& component) {
    if (!(component.period_ms > 0.0)) {
        return 0.0;
    }
    const double wcet_us = component.wcet_us > 0.0 ? component.wcet_us : 0.0;
    const double utilization = wcet_us / (component.period_ms * 1000.0);
    return utilization >= 0.0 ? utilization : 0.0;
}

/// 人类可读的载荷：262144 -> "256KB"；64 -> "64B"；1536 -> "1536B"。
inline std::string FormatPayload(size_t bytes) {
    if (bytes != 0 && bytes % 1024 == 0) {
        return std::to_string(bytes / 1024) + "KB";
    }
    return std::to_string(bytes) + "B";
}

/// 预算模式下的载荷键值：向上取整到 KB，避免 64B 被显示成 KB=0。
inline std::string FormatPayloadKb(size_t bytes) {
    const size_t kb = bytes / 1024 + (bytes % 1024 == 0 ? 0 : 1);
    return "KB=" + std::to_string(kb);
}

/// 通道的安全开关标签（`auth=mac64 integrity=on`）。
///
/// 默认值（`auth=none` / `integrity=off`）返回空串：这两个开关**默认关闭**，把默认
/// 值也画出来会让每一张图都多两行噪声，而"没画"恰好等于"没开"——这正是它想表达的。
/// 只有非默认值才出现，所以老配置的图逐字节不变。
inline std::string ChannelSecurityLabel(const ChannelSpec& channel) {
    std::string label;
    if (channel.auth != keel::deploy::AuthMode::kNone) {
        label = std::string("auth=") + keel::deploy::AuthModeName(channel.auth);
    }
    if (channel.integrity != keel::deploy::Integrity::kOff) {
        if (!label.empty()) {
            label += ' ';
        }
        label += std::string("integrity=") + keel::deploy::IntegrityName(channel.integrity);
    }
    return label;
}

inline bool IsDotBareId(const std::string& id) {
    if (id.empty()) {
        return false;
    }
    const auto is_alpha = [](unsigned char byte) {
        return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || byte == '_';
    };
    if (!is_alpha(static_cast<unsigned char>(id[0]))) {
        return false;
    }
    for (char ch : id) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (!is_alpha(byte) && !(byte >= '0' && byte <= '9')) {
            return false;
        }
    }
    return true;
}

/// DOT 双引号标识符：转义反斜杠与引号；控制字符（含换行）换成 `_`，
/// 因为换行放不进一个 DOT ID，而 ID 只承担定位作用，显示交给 label。
inline std::string QuoteDotId(const std::string& id) {
    std::string quoted = "\"";
    for (char ch : id) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        switch (ch) {
            case '\\':
                quoted += "\\\\";
                break;
            case '"':
                quoted += "\\\"";
                break;
            default:
                if (byte < 0x20 || byte == 0x7F) {
                    quoted += '_';
                } else {
                    quoted += ch;
                }
                break;
        }
    }
    quoted += '"';
    return quoted;
}

/// DOT label 里的文本：`"`/`\` 转义，换行写成 Graphviz 的 `\n`，
/// 其余控制字符换成空格（Graphviz 没有通用的 \xNN 转义）。
inline std::string EscapeDotLabel(const std::string& text) {
    std::string escaped;
    for (char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        switch (ch) {
            case '\\':
                escaped += "\\\\";
                break;
            case '"':
                escaped += "\\\"";
                break;
            case '\n':
                escaped += "\\n";
                break;
            case '\r':
                escaped += "\\n";
                break;
            case '\t':
                escaped += ' ';
                break;
            default:
                if (byte < 0x20 || byte == 0x7F) {
                    escaped += ' ';
                } else {
                    escaped += ch;
                }
                break;
        }
    }
    return escaped;
}

inline bool IsMermaidReserved(const std::string& id) {
    static const std::set<std::string> kReserved = {
        "end",   "graph",     "flowchart", "subgraph", "direction", "click",   "style", "classdef",
        "class", "linkstyle", "default",   "acctitle", "accdescr",  "section", "title",
    };
    return kReserved.find(ToLowerAscii(id)) != kReserved.end();
}

/// Mermaid 节点/子图 ID：只放行 [A-Za-z_][A-Za-z0-9_]*，且避开关键字。
/// 不满足时调用方改用合成 ID，原始名字只出现在 label 里。
inline bool IsMermaidBareId(const std::string& id) {
    if (id.empty() || IsMermaidReserved(id)) {
        return false;
    }
    const auto is_alpha = [](unsigned char byte) {
        return (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || byte == '_';
    };
    if (!is_alpha(static_cast<unsigned char>(id[0]))) {
        return false;
    }
    for (char ch : id) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        if (!is_alpha(byte) && !(byte >= '0' && byte <= '9')) {
            return false;
        }
    }
    return true;
}

/// Mermaid 文本编码。`#...;` 是 Mermaid 自带的实体语法；数字写法避免
/// 名字里的 `&`/`#` 被当成 HTML 或实体前缀。allow_break 为 false 时把
/// 换行压成空格，供只能单行的边标签使用。
inline std::string EscapeMermaidText(const std::string& text, bool allow_break) {
    std::string escaped;
    for (char ch : text) {
        const unsigned char byte = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':
                escaped += "#quot;";
                break;
            case '#':
                escaped += "#35;";
                break;
            case '<':
                escaped += "#60;";
                break;
            case '>':
                escaped += "#62;";
                break;
            case '&':
                escaped += "#38;";
                break;
            case '|':
                escaped += "#124;";
                break;
            case '[':
                escaped += "#91;";
                break;
            case ']':
                escaped += "#93;";
                break;
            case '\\':
                escaped += "#92;";
                break;
            case '\n':
                escaped += allow_break ? "<br/>" : " ";
                break;
            case '\r':
                break;
            case '\t':
                escaped += ' ';
                break;
            default:
                if (byte < 0x20 || byte == 0x7F) {
                    escaped += ' ';
                } else {
                    escaped += ch;
                }
                break;
        }
    }
    return escaped;
}

// ---------------------------------------------------------------- 图结构辅助

inline std::vector<std::string> ProcessNames(const GraphSpec& graph) {
    std::vector<std::string> names;
    for (const ComponentSpec& component : graph.components) {
        if (std::find(names.begin(), names.end(), component.process) == names.end()) {
            names.push_back(component.process);
        }
    }
    return names;
}

inline bool HasOutput(const ComponentSpec& component, const std::string& channel) {
    return std::find(component.outputs.begin(), component.outputs.end(), channel) !=
           component.outputs.end();
}

inline bool HasInput(const ComponentSpec& component, const std::string& channel) {
    return std::find(component.inputs.begin(), component.inputs.end(), channel) !=
           component.inputs.end();
}

inline std::string MakeUniqueId(const std::string& base, std::set<std::string>& used) {
    const std::string fallback = base.empty() ? "node" : base;
    if (used.insert(fallback).second) {
        return fallback;
    }
    for (size_t suffix = 2;; ++suffix) {
        const std::string candidate = fallback + "_" + std::to_string(suffix);
        if (used.insert(candidate).second) {
            return candidate;
        }
    }
}

inline std::string MakeSyntheticId(const std::string& prefix, size_t& counter,
                                   std::set<std::string>& used) {
    for (;;) {
        const std::string candidate = prefix + std::to_string(counter);
        ++counter;
        if (used.insert(candidate).second) {
            return candidate;
        }
    }
}

// ---------------------------------------------------------------- DOT

struct DotIds {
    std::map<std::string, std::string> components;
    std::map<std::string, std::string> channels;
};

inline DotIds BuildDotIds(const GraphSpec& graph) {
    DotIds ids;
    std::set<std::string> used;
    for (const ComponentSpec& component : graph.components) {
        ids.components[component.name] = MakeUniqueId(component.name, used);
    }
    for (const ChannelSpec& channel : graph.channels) {
        ids.channels[channel.name] = MakeUniqueId(channel.name, used);
    }
    return ids;
}

inline std::string BuildDot(const GraphSpec& graph, bool show_budget) {
    const DotIds ids = BuildDotIds(graph);
    std::string out;
    out += "digraph keel {\n";
    out += "  rankdir=LR;\n";
    // 组件默认矩形；通道节点显式覆盖成 ellipse。默认 shape 不能交给 Graphviz，
    // 它默认是 ellipse，会把组件和通道画成同一种形状。
    out += "  node [shape=box];\n";

    for (const std::string& process : ProcessNames(graph)) {
        const std::string cluster_id = "cluster_" + process;
        if (IsDotBareId(cluster_id)) {
            out += "  subgraph " + cluster_id + " {\n";
        } else {
            out += "  subgraph " + QuoteDotId(cluster_id) + " {\n";
        }
        out += "    label=\"" + EscapeDotLabel(process) + "\";\n";

        for (const ComponentSpec& component : graph.components) {
            if (component.process != process) {
                continue;
            }
            std::string label = EscapeDotLabel(component.name) + "\\n" +
                                EscapeDotLabel(FormatPeriod(component.period_ms));
            if (show_budget) {
                label += "\\nutil=" + FormatDouble(ComponentUtilization(component));
            }
            out += "    " + QuoteDotId(ids.components.at(component.name)) + " [label=\"" + label +
                   "\"];\n";
        }
        out += "  }\n";
    }

    for (const ChannelSpec& channel : graph.channels) {
        const std::string& channel_id = ids.channels.at(channel.name);
        const std::string security = ChannelSecurityLabel(channel);
        if (channel_id == channel.name && security.empty()) {
            // 常见情况保持与约定样例完全一致：节点名就是通道名。
            out += "  " + QuoteDotId(channel_id) + " [shape=ellipse];\n";
        } else {
            // 组件与通道同名时通道 ID 会加后缀，label 仍显示原始通道名；
            // 声明了安全开关时第二行是 `auth=... integrity=...`。
            std::string label = EscapeDotLabel(channel.name);
            if (!security.empty()) {
                label += "\\n" + EscapeDotLabel(security);
            }
            out += "  " + QuoteDotId(channel_id) + " [label=\"" + label + "\", shape=ellipse];\n";
        }
    }

    for (const ChannelSpec& channel : graph.channels) {
        const std::string channel_id = ids.channels.at(channel.name);
        const std::string channel_label = EscapeDotLabel(channel.name);

        for (const ComponentSpec& component : graph.components) {
            if (!HasOutput(component, channel.name)) {
                continue;
            }
            std::string label = channel_label;
            if (show_budget) {
                label += "\\n" + FormatPayloadKb(channel.payload_bytes);
            }
            out += "  " + QuoteDotId(ids.components.at(component.name)) + " -> " +
                   QuoteDotId(channel_id) + " [label=\"" + label + "\"];\n";
        }

        for (const ComponentSpec& component : graph.components) {
            if (!HasInput(component, channel.name)) {
                continue;
            }
            std::string label = channel_label;
            if (show_budget) {
                label += "\\n" + FormatPayloadKb(channel.payload_bytes);
            } else {
                label += "\\n" + FormatPayload(channel.payload_bytes);
            }
            out += "  " + QuoteDotId(channel_id) + " -> " +
                   QuoteDotId(ids.components.at(component.name)) + " [label=\"" + label + "\"];\n";
        }
    }

    out += "}\n";
    return out;
}

// ---------------------------------------------------------------- Mermaid

struct MermaidIds {
    std::map<std::string, std::string> processes;
    std::map<std::string, std::string> components;
    std::map<std::string, std::string> channels;
};

inline MermaidIds BuildMermaidIds(const GraphSpec& graph) {
    MermaidIds ids;
    std::set<std::string> used;

    // 先占子图 ID，再占节点 ID：两者在 Mermaid 里共用一套标识符，重名会让
    // 组件节点被吞进子图定义。常见名字（perception、detector、points）保持原样。
    size_t process_counter = 0;
    for (const std::string& process : ProcessNames(graph)) {
        if (IsMermaidBareId(process) && used.insert(process).second) {
            ids.processes[process] = process;
        } else {
            ids.processes[process] = MakeSyntheticId("p", process_counter, used);
        }
    }

    size_t component_counter = 0;
    for (const ComponentSpec& component : graph.components) {
        if (IsMermaidBareId(component.name) && used.insert(component.name).second) {
            ids.components[component.name] = component.name;
        } else {
            ids.components[component.name] = MakeSyntheticId("n", component_counter, used);
        }
    }

    size_t channel_counter = 0;
    for (const ChannelSpec& channel : graph.channels) {
        if (IsMermaidBareId(channel.name) && used.insert(channel.name).second) {
            ids.channels[channel.name] = channel.name;
        } else {
            ids.channels[channel.name] = MakeSyntheticId("c", channel_counter, used);
        }
    }

    return ids;
}

inline std::string BuildMermaid(const GraphSpec& graph, bool show_budget) {
    const MermaidIds ids = BuildMermaidIds(graph);
    std::string out;
    out += "graph LR\n";

    for (const std::string& process : ProcessNames(graph)) {
        const std::string& process_id = ids.processes.at(process);
        if (process_id == process) {
            out += "  subgraph " + process_id + "\n";
        } else {
            // 子图标题是自由文本，空格可以保留；`[`/`]` 已在转义里处理。
            out += "  subgraph " + process_id + "[" + EscapeMermaidText(process, false) + "]\n";
        }

        for (const ComponentSpec& component : graph.components) {
            if (component.process != process) {
                continue;
            }
            std::string label = EscapeMermaidText(component.name, true) + "<br/>" +
                                EscapeMermaidText(FormatPeriod(component.period_ms), true);
            if (show_budget) {
                label += "<br/>util=" + FormatDouble(ComponentUtilization(component));
            }
            out += "    " + ids.components.at(component.name) + "[\"" + label + "\"]\n";
        }
        out += "  end\n";
    }

    // 通道画成圆形节点；Mermaid 没有 ellipse，`((...))` 是最接近的形状。
    for (const ChannelSpec& channel : graph.channels) {
        // 与 DOT 同一个约定：非默认安全开关才多一行，默认输出逐字节不变。
        std::string label = EscapeMermaidText(channel.name, true);
        const std::string security = ChannelSecurityLabel(channel);
        if (!security.empty()) {
            // `EscapeMermaidText` 会把 `<` 转义成 `#60;`，所以逐段转义、再拼 `<br/>`。
            label += "<br/>" + EscapeMermaidText(security, false);
        }
        out += "  " + ids.channels.at(channel.name) + "((\"" + label + "\"))\n";
    }

    for (const ChannelSpec& channel : graph.channels) {
        const std::string& channel_id = ids.channels.at(channel.name);
        std::string edge_label;
        if (show_budget) {
            edge_label = EscapeMermaidText(channel.name, false) + " " +
                         FormatPayloadKb(channel.payload_bytes);
        }

        for (const ComponentSpec& component : graph.components) {
            if (!HasOutput(component, channel.name)) {
                continue;
            }
            out += "  " + ids.components.at(component.name) + " -->";
            if (show_budget) {
                out += "|" + edge_label + "|";
            }
            out += " " + channel_id + "\n";
        }

        for (const ComponentSpec& component : graph.components) {
            if (!HasInput(component, channel.name)) {
                continue;
            }
            out += "  " + channel_id + " -->";
            if (show_budget) {
                out += "|" + edge_label + "|";
            }
            out += " " + ids.components.at(component.name) + "\n";
        }
    }

    return out;
}

}  // namespace graph
}  // namespace keel
