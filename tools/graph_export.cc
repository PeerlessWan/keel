// 把 Keel 部署配置导出成 Graphviz DOT 或 Mermaid 流程图。
//
// 用法：
//     graph_export --config <deploy.conf> --format dot|mermaid
//                  [--out <file>] [--show-budget]
//
// 设计约定：
// 1. 先走 config::ParseFile，再走 deploy::Validate；只要存在 error 级诊断就
//    拒绝导出并返回非零 —— 导出一张与加载期结论不一致的图只会误导人。
// 2. 渲染逻辑（DOT / Mermaid 的每一个字节）在 `tools/graph_render.h`，与
//    `keel-cli graph` 共用同一份实现。本文件只负责参数解析、校验与输出，
//    刻意不含任何图生成代码：两条命令的输出必须逐字节相同。
// 3. 不依赖 budget.h 的模型；`--show-budget` 按 wcet_us / (period_ms × 1000)
//    现算组件利用率，通道载荷按字节数标注（与 graph_render.h 的约定一致）。
// 4. 输出统一用 LF：文件按 binary 打开，避免任何平台把 `\n` 改写成 `\r\n`，
//    这样管道与断言才好写。

#include "keel/config.h"
#include "keel/deployment.h"

#include <cstddef>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <string>
#include <utility>
#include <vector>

#include "graph_render.h"

namespace {

constexpr int kExitOk = 0;
constexpr int kExitFailure = 1;
constexpr int kExitUsage = 2;

// ---------------------------------------------------------------- 参数解析

struct Options {
    std::string config_path;
    std::string format;
    std::string out_path;
    bool show_budget = false;
    bool help = false;
};

void PrintUsage(std::ostream& out) {
    out << "用法: graph_export --config <file> --format dot|mermaid "
           "[--out <file>] [--show-budget]\n"
        << "\n"
        << "把 Keel 部署配置导出为 Graphviz DOT 或 Mermaid 流程图。\n"
        << "\n"
        << "  --config <file>    部署配置路径（config::ParseFile）\n"
        << "  --format <fmt>     dot 或 mermaid\n"
        << "  --out <file>       输出到文件；缺省或 `-` 表示 stdout\n"
        << "  --show-budget      组件标签加 util=<利用率>，通道边加 KB=<载荷>\n"
        << "  -h, --help         显示本帮助\n"
        << "\n"
        << "导出前会运行 deploy::Validate；存在 error 级诊断时打印诊断并返回 1。\n"
        << "渲染实现与 `keel-cli graph` 共用 tools/graph_render.h，输出逐字节相同。\n";
}

bool TakeValue(int argc, char** argv, int& index, const std::string& option, std::string& value,
               std::string& error) {
    if (index + 1 >= argc) {
        error = "选项 " + option + " 缺少参数";
        return false;
    }
    ++index;
    value = argv[index];
    if (value.empty()) {
        error = "选项 " + option + " 的参数不能为空";
        return false;
    }
    return true;
}

void SetValueFromOption(const std::string& arg, const std::string& prefix, bool& matched,
                        std::string& value, std::string& error) {
    if (arg.compare(0, prefix.size(), prefix) != 0) {
        return;
    }
    matched = true;
    value = arg.substr(prefix.size());
    if (value.empty()) {
        error = "选项 " + prefix.substr(0, prefix.size() - 1) + " 的参数不能为空";
    }
}

int ParseArgs(int argc, char** argv, Options& options) {
    for (int index = 1; index < argc; ++index) {
        const std::string arg = argv[index];
        if (arg == "-h" || arg == "--help") {
            options.help = true;
            continue;
        }
        if (arg == "--show-budget") {
            options.show_budget = true;
            continue;
        }

        std::string error;
        bool matched = false;
        SetValueFromOption(arg, "--config=", matched, options.config_path, error);
        if (matched) {
            if (!error.empty()) {
                std::cerr << "graph_export: " << error << "\n";
                PrintUsage(std::cerr);
                return kExitUsage;
            }
            continue;
        }
        SetValueFromOption(arg, "--format=", matched, options.format, error);
        if (matched) {
            if (!error.empty()) {
                std::cerr << "graph_export: " << error << "\n";
                PrintUsage(std::cerr);
                return kExitUsage;
            }
            continue;
        }
        SetValueFromOption(arg, "--out=", matched, options.out_path, error);
        if (matched) {
            if (!error.empty()) {
                std::cerr << "graph_export: " << error << "\n";
                PrintUsage(std::cerr);
                return kExitUsage;
            }
            continue;
        }

        if (arg == "--config") {
            if (!TakeValue(argc, argv, index, arg, options.config_path, error)) {
                std::cerr << "graph_export: " << error << "\n";
                PrintUsage(std::cerr);
                return kExitUsage;
            }
            continue;
        }
        if (arg == "--format") {
            if (!TakeValue(argc, argv, index, arg, options.format, error)) {
                std::cerr << "graph_export: " << error << "\n";
                PrintUsage(std::cerr);
                return kExitUsage;
            }
            continue;
        }
        if (arg == "--out") {
            if (!TakeValue(argc, argv, index, arg, options.out_path, error)) {
                std::cerr << "graph_export: " << error << "\n";
                PrintUsage(std::cerr);
                return kExitUsage;
            }
            continue;
        }

        std::cerr << "graph_export: 未知参数 \"" << arg << "\"\n";
        PrintUsage(std::cerr);
        return kExitUsage;
    }

    if (options.help) {
        return kExitOk;
    }
    if (options.config_path.empty()) {
        std::cerr << "graph_export: 缺少必填选项 --config\n";
        PrintUsage(std::cerr);
        return kExitUsage;
    }
    if (options.format.empty()) {
        std::cerr << "graph_export: 缺少必填选项 --format\n";
        PrintUsage(std::cerr);
        return kExitUsage;
    }

    std::string format = options.format;
    for (char& ch : format) {
        if (ch >= 'A' && ch <= 'Z') {
            ch = static_cast<char>(ch - 'A' + 'a');
        }
    }
    if (format != "dot" && format != "mermaid") {
        std::cerr << "graph_export: --format 只接受 dot 或 mermaid，实际是 \"" << options.format
                  << "\"\n";
        PrintUsage(std::cerr);
        return kExitUsage;
    }
    options.format = format;
    return kExitOk;
}

// ---------------------------------------------------------------- 输出

bool WriteOutput(const std::string& output, const std::string& path, std::string& error) {
    if (path.empty() || path == "-") {
        std::cout.write(output.data(), static_cast<std::streamsize>(output.size()));
        if (!std::cout) {
            error = "写入 stdout 失败";
            return false;
        }
        return true;
    }

    std::ofstream file(path.c_str(), std::ios::binary | std::ios::trunc);
    if (!file.is_open()) {
        error = "无法打开输出文件 \"" + path + "\"";
        return false;
    }
    file.write(output.data(), static_cast<std::streamsize>(output.size()));
    file.close();
    if (!file) {
        error = "写入输出文件 \"" + path + "\" 失败";
        return false;
    }
    return true;
}

// ---------------------------------------------------------------- 入口

int Run(int argc, char** argv) {
    Options options;
    const int parsed_args = ParseArgs(argc, argv, options);
    if (parsed_args != kExitOk) {
        return parsed_args;
    }
    if (options.help) {
        PrintUsage(std::cout);
        return kExitOk;
    }

    const keel::config::ParseResult parsed = keel::config::ParseFile(options.config_path);
    if (!parsed.ok) {
        for (const keel::config::ParseError& error : parsed.errors) {
            std::cerr << options.config_path << ":" << error.line << ":" << error.column
                      << ": error: " << error.message << "\n";
        }
        std::cerr << "graph_export: 配置解析失败（" << parsed.errors.size()
                  << " 个错误），未导出\n";
        return kExitFailure;
    }

    const std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(parsed.graph);
    if (!diagnostics.empty()) {
        std::cerr << keel::deploy::Format(diagnostics);
    }
    if (keel::deploy::HasError(diagnostics)) {
        std::cerr << "graph_export: 部署图校验失败，未导出\n";
        return kExitFailure;
    }

    const std::string output = options.format == "dot"
                                   ? keel::graph::BuildDot(parsed.graph, options.show_budget)
                                   : keel::graph::BuildMermaid(parsed.graph, options.show_budget);
    std::string write_error;
    if (!WriteOutput(output, options.out_path, write_error)) {
        std::cerr << "graph_export: " << write_error << "\n";
        return kExitFailure;
    }
    return kExitOk;
}

}  // namespace

int main(int argc, char** argv) {
    return Run(argc, argv);
}
