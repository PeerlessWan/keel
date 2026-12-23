#!/usr/bin/env bash
# Keel .kidl 生成器（tools/keel_gen.cc，命令名 keel-gen）端到端验收 —— Linux / POSIX 版。
#
#   bash tests/kidl_test.sh            # 全流程；成功后清掉 build/kidl
#   bash tests/kidl_test.sh --keep     # 保留 build/kidl（生成物与 log_*.txt）
#   CXX=clang++ bash tests/kidl_test.sh
#
# 十步，全部通过才退出 0：
#   1  编译生成器（-Wall -Wextra -Werror，零警告）+ CLI 冒烟（--help / 无参数）
#   2  写 .kidl：package + 2 个 struct + 3 个 component + 1 条 channel；生成
#   3  检查 5 个输出文件（2 个类型头 + channels_gen.h + graph_gen.h + manifest.json）
#   4  只 include 生成头文件编译一次（含重复 include）：自包含、零警告
#   5  编译并运行验收程序：idl::Validate / deploy::Validate / 通道声明 / 图结构
#   6  manifest.json 里的 layout_hash 与 C++ 编译期算出的哈希逐字节相同
#   7  幂等：同一份 .kidl 生成到两个目录，5 个文件 SHA256 全同；只允许 LF
#   8  错误输入：payload 不符（编译期失败）+ 5 种生成期错误（非零退出 + 行号）
#   9  变体 .kidl：隐式 payload / 空 subscribers / queue / 同类型双通道 / 无 --namespace
#  10  打印 layout_hash（跨架构比对：x86-64 与 aarch64 必须一致）
#
# 产物全部落在 <repo>/build/kidl（.gitignore 已忽略）。成功默认删除，失败一定保留——
# log_*.txt 是排查的唯一线索。
set -euo pipefail
umask 022

ROOT="$(builtin cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-g++}"
WORK="${ROOT}/build/kidl"
GEN="${WORK}/gen"
GEN2="${WORK}/gen_repeat"
BAD="${WORK}/bad"
FIX="${WORK}/fixtures"
KEEP=0

for arg in "$@"; do
    case "${arg}" in
        --keep) KEEP=1 ;;
        -h | --help)
            sed -n '3,12p' "${BASH_SOURCE[0]}"
            exit 0
            ;;
        *) printf 'kidl_test.sh: 未知参数 %s\n' "${arg}" >&2; exit 2 ;;
    esac
done

# ---------------------------------------------------------------- 输出 helpers

step() { printf '\n== %s\n' "$*"; }
note() { printf '     %s\n' "$*"; }
ok() { printf '   OK  %s\n' "$*"; }
fail() {
    printf '\nFAIL: %s\n' "$*" >&2
    exit 1
}

show_log() {
    [ -f "$1" ] || return 0
    sed 's/^/     /' "$1"
}

# 断言日志里能匹配到 ERE：assert_log_contains <日志> <正则> <说明>
assert_log_contains() {
    local log="$1" pattern="$2" msg="$3"
    if [ ! -f "${log}" ] || ! grep -Eq -- "${pattern}" "${log}"; then
        show_log "${log}"
        fail "${msg}（正则 /${pattern}/ 在 ${log} 里没匹配到）"
    fi
    ok "${msg}"
}

# 断言日志里没有 warning：-Werror 已经把它变成错误，这里再兜一层
assert_no_warning() {
    local log="$1" msg="$2"
    if [ -f "${log}" ] && grep -qi 'warning:' "${log}"; then
        show_log "${log}"
        fail "${msg}"
    fi
    ok "${msg}"
}

cleanup() {
    local status=$?
    set +e
    if [ "${status}" -eq 0 ] && [ "${KEEP}" -eq 0 ]; then
        # 只删自己算出来的那一层目录，绝不 rm -rf 一个来路不明的路径
        case "${WORK}" in
            "${ROOT}/build/kidl") rm -rf "${WORK}" ;;
            *) printf 'kidl_test.sh: 拒绝删除 %s\n' "${WORK}" >&2 ;;
        esac
    else
        printf '\n产物与日志保留在 %s\n' "${WORK#"${ROOT}/"}" >&2
    fi
    exit "${status}"
}
trap cleanup EXIT

# ---------------------------------------------------------- 0. 干净起点

[ -f "${ROOT}/include/keel/deployment.h" ] ||
    fail "找不到 ${ROOT}/include/keel/deployment.h（脚本必须放在 <repo>/tests/ 下）"
command -v "${CXX}" >/dev/null 2>&1 || fail "找不到编译器 ${CXX}（用 CXX=... 指定）"
command -v sha256sum >/dev/null 2>&1 || fail '找不到 sha256sum'

rm -rf "${WORK}"
mkdir -p "${GEN}" "${FIX}" "${BAD}"

KEEL_GEN="${WORK}/keel-gen"
KIDL="${FIX}/robot.kidl"
MANIFEST="${GEN}/manifest.json"
CFLAGS=(-std=c++17 -O2 -Wall -Wextra -Werror -I"${ROOT}/include")
OUTPUTS=(Pose_gen.h Scan_gen.h channels_gen.h graph_gen.h manifest.json)

# ---------------------------------------------------------- 1. 编译生成器

step '[1/10] 编译生成器（-Wall -Wextra -Werror，零警告）'
BUILD_LOG="${WORK}/log_build_keel_gen.txt"
code=0
"${CXX}" "${CFLAGS[@]}" "${ROOT}/tools/keel_gen.cc" -o "${KEEL_GEN}" >"${BUILD_LOG}" 2>&1 ||
    code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${BUILD_LOG}"
    fail "生成器编译失败（${CXX} 退出码 ${code}）"
fi
[ -x "${KEEL_GEN}" ] || fail "${KEEL_GEN} 没生成出来"
ok 'keel-gen 编译通过'
assert_no_warning "${BUILD_LOG}" '-Wall -Wextra -Werror 下零警告'
note "keel-gen  $(stat -c '%s bytes' "${KEEL_GEN}")"

code=0
"${KEEL_GEN}" --help >"${WORK}/log_help.txt" 2>&1 || code=$?
[ "${code}" -eq 0 ] || fail "--help 退出码应为 0，实际 ${code}"
assert_log_contains "${WORK}/log_help.txt" -- '--input' '--help 里写明了 --input'
assert_log_contains "${WORK}/log_help.txt" -- '--out-dir' '--help 里写明了 --out-dir'

code=0
"${KEEL_GEN}" >"${WORK}/log_noargs.txt" 2>&1 || code=$?
[ "${code}" -eq 2 ] || fail "无参数应走用法错误（退出码 2），实际 ${code}"
ok '无参数退出码 2（用法错误）'

# ---------------------------------------------------------- 2. 测试 .kidl

step '[2/10] 写测试 .kidl（package + 2 struct + 3 component + 1 channel）并生成'
# Pose：24 + 4 = 28，按 8 对齐 -> 32（尾部填充 4）。
# Scan：8 + 32 + 1440 + 4 = 1484，按 8 对齐 -> 1488（尾部填充 4），
# 正好等于 channel points 声明的 payload。三个组件的利用率合计 3.7%，远低于 90%。
cat >"${KIDL}" <<'KIDL'
// .kidl fixture for tests/kidl_test.sh:
//   Pose / Scan are wire-format types (both have 4 bytes of tail padding);
//   detector publishes `points` (Scan), planner/recorder consume it.
package robot.perception;

struct Pose {
    double x;
    double y;
    double theta;
    uint32 flags;
};

struct Scan {
    uint64 stamp_ns;
    Pose origin;
    float[360] ranges;
    uint32 count;
};

component detector {
    period_ms: 10;
    wcet_us: 200;
    process: perception;
};

component planner {
    period_ms: 20;
    wcet_us: 300;
    process: perception;
};

component recorder {
    period_ms: 50;
    wcet_us: 100;
    process: perception;
};

channel points : Scan {
    payload: 1488;
    history: 8;
    delivery: latest;
    publisher: detector;
    subscribers: [planner, recorder];
};
KIDL
ok "已写入 build/kidl/fixtures/robot.kidl"

# 错误用例要断言的行号直接从 fixture 里取，避免 fixture 一改测试就假失败。
PAYLOAD_LINE="$(grep -n 'payload: 1488;' "${KIDL}" | cut -d: -f1)"
SUBSCRIBERS_LINE="$(grep -n 'subscribers: \[planner, recorder\];' "${KIDL}" | cut -d: -f1)"
[ -n "${PAYLOAD_LINE}" ] || fail 'fixture 里找不到 payload 行'
[ -n "${SUBSCRIBERS_LINE}" ] || fail 'fixture 里找不到 subscribers 行'

GEN_LOG="${WORK}/log_gen.txt"
code=0
"${KEEL_GEN}" --input "${KIDL}" --out-dir "${GEN}" --namespace robot::perception \
    >"${GEN_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${GEN_LOG}"
    fail "生成退出码 ${code}（应为 0）"
fi
assert_log_contains "${GEN_LOG}" '2 个类型' '生成器报告 2 个类型'
assert_log_contains "${GEN_LOG}" '3 个组件' '生成器报告 3 个组件'
assert_log_contains "${GEN_LOG}" '1 条通道' '生成器报告 1 条通道'
assert_log_contains "${GEN_LOG}" 'namespace robot::perception' '生成器报告命名空间'

# ---------------------------------------------------------- 3. 输出文件

step '[3/10] 检查 4 类输出文件'
for file in "${OUTPUTS[@]}"; do
    [ -s "${GEN}/${file}" ] || fail "没有生成 ${GEN}/${file}（或为空）"
done
ok "5 个文件都在：${OUTPUTS[*]}"
for file in Pose_gen.h Scan_gen.h channels_gen.h graph_gen.h; do
    assert_log_contains "${GEN}/${file}" '由 tools/keel_gen.cc 从 robot.kidl 生成' \
        "${file} 带生成器来源标注"
done
assert_log_contains "${MANIFEST}" '"layout_hash"' 'manifest.json 里有 layout_hash'
assert_log_contains "${MANIFEST}" '"payload": 1488' 'manifest.json 记录了 channel payload'
if command -v python3 >/dev/null 2>&1; then
    if ! python3 -c 'import json,sys; json.load(open(sys.argv[1], encoding="utf-8"))' \
        "${MANIFEST}" >"${WORK}/log_manifest_json.txt" 2>&1; then
        show_log "${WORK}/log_manifest_json.txt"
        fail 'manifest.json 不是合法 JSON'
    fi
    ok 'manifest.json 是合法 JSON（python3 json.load）'
else
    note '没有 python3，跳过 JSON 语法校验'
fi

# ---------------------------------------------------------- 4. 只 include

step '[4/10] 只 include 生成头文件编译一次（含重复 include）'
cat >"${WORK}/include_only.cc" <<'CPP'
// 只 include 生成的头文件：证明它们自包含（带 <cstddef> 与 keel 头文件）、可重复
// include（pragma once + guard），并且 include 顺序无关（graph 会带出 channels 与类型头）。
#include "graph_gen.h"
#include "graph_gen.h"
#include "channels_gen.h"
#include "Scan_gen.h"
#include "Pose_gen.h"

int kidl_include_only_probe = 0;
CPP
INCLUDE_LOG="${WORK}/log_include_only.txt"
code=0
"${CXX}" "${CFLAGS[@]}" -I"${GEN}" -c "${WORK}/include_only.cc" \
    -o "${WORK}/include_only.o" >"${INCLUDE_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${INCLUDE_LOG}"
    fail "只 include 生成头文件就编不过（退出码 ${code}）"
fi
[ -f "${WORK}/include_only.o" ] || fail 'include_only.o 没生成出来'
ok '生成头文件自包含、可重复 include、顺序无关'
assert_no_warning "${INCLUDE_LOG}" '生成头文件在 -Werror 下零警告'

# ---------------------------------------------------------- 5. 验收程序

step '[5/10] 编译并运行验收程序（idl::Validate + deploy::Validate + 图结构）'
cat >"${WORK}/verify.cc" <<'CPP'
// 生成代码的运行期验收：每个 TypeDesc 过 keel::idl::Validate，整张图过
// keel::deploy::Validate；每个数字都与类型本身（sizeof / alignof）对照。
// 退出码 0 表示全过；最后打印 LAYOUT_HASH 行给跨架构比对。
#include "graph_gen.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("  FAIL %s\n", what);
        ++g_failures;
    }
}

void CheckType(const keel::idl::TypeDesc& desc, std::uint32_t expected_size,
               std::size_t expected_fields) {
    std::string error = "stale";
    if (!keel::idl::Validate(desc, &error)) {
        std::printf("  FAIL Validate(%s): %s\n", desc.name, error.c_str());
        ++g_failures;
        return;
    }
    Check(error.empty(), "Validate must clear the error string on success");
    Check(desc.size == expected_size, "TypeDesc.size must match the .kidl");
    Check(desc.align == 8u, "TypeDesc.align must be 8");
    Check(desc.field_count == expected_fields, "field count (tail padding included)");
    Check(desc.layout_hash == keel::idl::HashLayout(desc.name, desc.fields, desc.field_count),
          "layout_hash must come from the field table");
    Check(keel::idl::SameLayout(desc, desc), "SameLayout must be reflexive");
    std::printf("LAYOUT_HASH %s size=%u align=%u fields=%llu hash=0x%016llx\n", desc.name,
                static_cast<unsigned>(desc.size), static_cast<unsigned>(desc.align),
                static_cast<unsigned long long>(desc.field_count),
                static_cast<unsigned long long>(desc.layout_hash));
}

const keel::deploy::ComponentSpec* FindComponent(const keel::deploy::GraphSpec& graph,
                                                 const char* name) {
    for (const keel::deploy::ComponentSpec& component : graph.components) {
        if (component.name == name) {
            return &component;
        }
    }
    return nullptr;
}

bool HasString(const std::vector<std::string>& items, const char* value) {
    for (const std::string& item : items) {
        if (item == value) {
            return true;
        }
    }
    return false;
}

int Run() {
    // 编译期证明：ChannelDecl 是 constexpr，payload / history / 订阅者数都是字面量。
    static_assert(robot::perception::gen::kPoints_decl.history == 8u,
                  "ChannelDecl.history 必须是编译期常量");
    static_assert(robot::perception::gen::kPoints_decl.payload_bytes ==
                      sizeof(robot::perception::Scan),
                  "ChannelDecl.payload_bytes 必须等于 sizeof(Scan)");
    static_assert(robot::perception::gen::kPoints_decl.subscriber_count == 2u,
                  "ChannelDecl.subscriber_count 必须是编译期常量");
    static_assert(robot::perception::gen::kPoints_decl.delivery ==
                      keel::deploy::Delivery::kLatest,
                  "ChannelDecl.delivery 必须是编译期常量");

    std::printf("-- types --\n");
    CheckType(robot::perception::kPose_desc, 32u, 5u);
    CheckType(robot::perception::kScan_desc, 1488u, 5u);
    Check(robot::perception::kPose_desc.size == sizeof(robot::perception::Pose),
          "desc.size == sizeof(Pose)");
    Check(robot::perception::kScan_desc.size == sizeof(robot::perception::Scan),
          "desc.size == sizeof(Scan)");
    Check(robot::perception::kScan_desc.align == alignof(robot::perception::Scan),
          "desc.align == alignof(Scan)");
    Check(std::strcmp(robot::perception::kScan_fields[1].type_name, "Pose") == 0,
          "nested field type_name must be Pose");
    Check(robot::perception::kScan_fields[2].size == 360u * 4u, "ranges size must be 1440");
    Check(robot::perception::kScan_fields[4].offset + robot::perception::kScan_fields[4].size ==
              sizeof(robot::perception::Scan),
          "last field must close at sizeof(Scan)");

    // Describe 的输出是部署期排障的入口：嵌套字段必须报 Pose（而不是默认的 "pod"），
    // 数组字段报元素类型、长度看 size。
    std::printf("-- describe --\n");
    std::printf("%s", keel::idl::Describe(robot::perception::kPose_desc).c_str());
    std::printf("%s", keel::idl::Describe(robot::perception::kScan_desc).c_str());

    std::printf("-- channel --\n");
    using robot::perception::gen::kPoints_decl;
    Check(std::strcmp(kPoints_decl.name, "points") == 0, "channel name");
    Check(kPoints_decl.payload_bytes == 1488u, "channel payload");
    Check(kPoints_decl.history == 8u, "channel history");
    Check(kPoints_decl.delivery == keel::deploy::Delivery::kLatest, "channel delivery");
    Check(std::strcmp(kPoints_decl.publisher, "detector") == 0, "channel publisher");
    Check(kPoints_decl.subscriber_count == 2u, "channel subscriber count");
    Check(std::strcmp(kPoints_decl.subscribers[0], "planner") == 0, "first subscriber");
    Check(std::strcmp(kPoints_decl.subscribers[1], "recorder") == 0, "second subscriber");
    Check(kPoints_decl.type == &robot::perception::kScan_desc, "channel type must be Scan");

    const keel::deploy::ChannelSpec spec = robot::perception::gen::MakePointsChannelSpec();
    Check(spec.name == "points", "ChannelSpec.name");
    Check(spec.payload_bytes == 1488u, "ChannelSpec.payload_bytes");
    Check(spec.history == 8u, "ChannelSpec.history");
    Check(spec.delivery == keel::deploy::Delivery::kLatest, "ChannelSpec.delivery");
    Check(spec.subscribers == 2u, "ChannelSpec.subscribers");
    Check(!spec.many, "ChannelSpec.many must stay false");
    Check(spec.type.valid(), "ChannelSpec.type must be fully filled");
    Check(spec.type.name == "Scan", "ChannelSpec.type.name");
    Check(spec.type.size == sizeof(robot::perception::Scan), "ChannelSpec.type.size");
    Check(spec.type.layout_hash == robot::perception::kScan_desc.layout_hash,
          "ChannelSpec.type.layout_hash must come from kScan_desc");

    // 每条通道除工厂函数外还有一个 inline const ChannelSpec 命名常量（C++17 里
    // ChannelSpec 不是字面类型，写不出 constexpr）。两者必须逐字段一致，否则
    // "两条路拿到的规格"会在部署期悄悄分叉。
    const keel::deploy::ChannelSpec& named = robot::perception::gen::kPoints_spec;
    Check(named.name == spec.name, "kPoints_spec.name must match the factory");
    Check(named.payload_bytes == spec.payload_bytes, "kPoints_spec.payload_bytes");
    Check(named.history == spec.history, "kPoints_spec.history");
    Check(named.delivery == spec.delivery, "kPoints_spec.delivery");
    Check(named.subscribers == spec.subscribers, "kPoints_spec.subscribers");
    Check(named.type.layout_hash == spec.type.layout_hash, "kPoints_spec.type.layout_hash");

    std::printf("CHANNEL %s payload=%zu history=%zu delivery=%s publisher=%s subscribers=%zu "
                "type=%s\n",
                spec.name.c_str(), spec.payload_bytes, spec.history,
                spec.delivery == keel::deploy::Delivery::kLatest ? "latest" : "queue",
                kPoints_decl.publisher, spec.subscribers, spec.type.name.c_str());

    std::printf("-- graph --\n");
    const keel::deploy::GraphSpec& graph = robot::perception::gen::kGraphSpec;
    Check(robot::perception::gen::kPackageName == std::string("robot.perception"),
          "kPackageName");
    Check(graph.channels.size() == 1u, "graph must have exactly one channel");
    Check(graph.components.size() == 3u, "graph must have exactly three components");

    const std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(graph);
    if (!diagnostics.empty()) {
        std::printf("%s", keel::deploy::Format(diagnostics).c_str());
    }
    Check(diagnostics.empty(),
          "deploy::Validate must accept the generated GraphSpec with no diagnostics at all");
    Check(!keel::deploy::HasError(diagnostics), "deploy::Validate must report no error");

    const keel::deploy::ComponentSpec* detector = FindComponent(graph, "detector");
    const keel::deploy::ComponentSpec* planner = FindComponent(graph, "planner");
    const keel::deploy::ComponentSpec* recorder = FindComponent(graph, "recorder");
    Check(detector != nullptr, "detector must exist");
    Check(planner != nullptr, "planner must exist");
    Check(recorder != nullptr, "recorder must exist");
    if (detector != nullptr) {
        Check(detector->outputs.size() == 1u && detector->outputs[0] == "points",
              "detector must publish points");
        Check(detector->inputs.empty(), "detector must not consume anything");
        Check(detector->output_types.size() == 1u, "detector must declare the output type");
        Check(detector->process == "perception", "detector process");
        Check(detector->period_ms == 10.0, "detector period");
        Check(detector->wcet_us == 200.0, "detector wcet");
    }
    if (planner != nullptr) {
        Check(planner->inputs.size() == 1u && planner->inputs[0] == "points",
              "planner must consume points");
        Check(planner->outputs.empty(), "planner must not publish anything");
        Check(planner->input_types.size() == 1u, "planner must declare the input type");
    }
    if (recorder != nullptr) {
        Check(HasString(recorder->inputs, "points"), "recorder must consume points");
    }
    Check(keel::deploy::CoreUtilization(graph, "perception") < keel::deploy::kDefaultCpuThreshold,
          "core utilization must stay under the default threshold");
    Check(graph.process_pool_bytes.empty(), "no memory pool is declared");

    // Validate 不是空转：把 payload 改坏，必须被 E_TYPE_SIZE_MISMATCH 拒绝。
    keel::deploy::GraphSpec broken = graph;
    broken.channels[0].payload_bytes += 1;
    const std::vector<keel::deploy::Diagnostic> broken_diagnostics =
        keel::deploy::Validate(broken);
    Check(keel::deploy::HasError(broken_diagnostics),
          "Validate must reject a payload / type.size mismatch");
    bool saw_type_size_mismatch = false;
    for (const keel::deploy::Diagnostic& diagnostic : broken_diagnostics) {
        if (diagnostic.code == "E_TYPE_SIZE_MISMATCH") {
            saw_type_size_mismatch = true;
        }
    }
    Check(saw_type_size_mismatch, "expected E_TYPE_SIZE_MISMATCH for the broken copy");

    if (g_failures == 0) {
        std::printf("PASS: .kidl 生成物通过类型 / 通道 / 部署图全部检查\n");
        return 0;
    }
    std::printf("FAIL: %d check(s) failed\n", g_failures);
    return 1;
}

}  // namespace

int main() { return Run(); }
CPP

VERIFY_BUILD_LOG="${WORK}/log_verify_build.txt"
code=0
"${CXX}" "${CFLAGS[@]}" -I"${GEN}" "${WORK}/verify.cc" \
    -o "${WORK}/verify" >"${VERIFY_BUILD_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${VERIFY_BUILD_LOG}"
    fail "验收程序编译失败（退出码 ${code}）"
fi
assert_no_warning "${VERIFY_BUILD_LOG}" '验收程序在 -Werror 下零警告'

VERIFY_RUN_LOG="${WORK}/log_verify_run.txt"
code=0
"${WORK}/verify" >"${VERIFY_RUN_LOG}" 2>&1 || code=$?
show_log "${VERIFY_RUN_LOG}"
[ "${code}" -eq 0 ] || fail "验收程序退出码 ${code}（应为 0）：生成物没通过检查"
ok '验收程序退出码 0'
assert_log_contains "${VERIFY_RUN_LOG}" '^PASS' '验收程序打印了 PASS'
assert_log_contains "${VERIFY_RUN_LOG}" '^CHANNEL points payload=1488 history=8 delivery=latest publisher=detector subscribers=2 type=Scan' \
    '通道声明的 6 个字段全部正确'
assert_log_contains "${VERIFY_RUN_LOG}" 'name=origin' 'Describe 打出了嵌套字段'
assert_log_contains "${VERIFY_RUN_LOG}" 'type=Pose' '嵌套字段的 type_name 是 Pose'
assert_log_contains "${VERIFY_RUN_LOG}" 'size=1488' 'Scan 的 size 是 1488'

# ---------------------------------------------------------- 6. manifest

step '[6/10] manifest.json 的 layout_hash 与编译期哈希一致'
manifest_hash() { # <类型名>：从 manifest.json 的 "types" 段里取 layout_hash
    local name="$1"
    sed -n "/\"${name}\": {/,/}/p" "${MANIFEST}" |
        sed -n 's/.*"layout_hash": "\(0x[0-9a-f]\{16\}\)".*/\1/p'
}
compiled_hash() { # <类型名>：从验收程序的 LAYOUT_HASH 行里取 hash
    local name="$1"
    grep "^LAYOUT_HASH ${name} " "${VERIFY_RUN_LOG}" | sed 's/.*hash=//'
}
manifest_count=0
for type in Pose Scan; do
    want="$(manifest_hash "${type}")"
    got="$(compiled_hash "${type}")"
    [ -n "${want}" ] || fail "manifest.json 里没有 ${type} 的 layout_hash"
    [ -n "${got}" ] || fail "LAYOUT_HASH 里没有 ${type}"
    [ "${want}" = "${got}" ] ||
        fail "${type} 的 layout_hash 不一致：manifest=${want} 编译期=${got}"
    note "${type}  ${want}"
    manifest_count=$((manifest_count + 1))
done
[ "${manifest_count}" -eq 2 ] || fail "manifest 哈希比对只做了 ${manifest_count} 个类型"
ok 'manifest.json 的哈希 = idl.h 编译期算出的哈希（2 个类型）'

# ---------------------------------------------------------- 7. 幂等

step '[7/10] 幂等：生成到两个目录，5 个文件 SHA256 全同'
GEN2_LOG="${WORK}/log_gen2.txt"
code=0
"${KEEL_GEN}" --input "${KIDL}" --out-dir "${GEN2}" --namespace robot::perception \
    >"${GEN2_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${GEN2_LOG}"
    fail "第二次生成退出码 ${code}（应为 0）"
fi
for file in "${OUTPUTS[@]}"; do
    first="$(sha256sum "${GEN}/${file}" | cut -d' ' -f1)"
    second="$(sha256sum "${GEN2}/${file}" | cut -d' ' -f1)"
    if [ "${first}" != "${second}" ]; then
        diff -u "${GEN}/${file}" "${GEN2}/${file}" || true
        fail "${file} 两次生成不是逐字节相同（${first} vs ${second}）"
    fi
done
ok "5 个文件逐字节相同（含 manifest.json）"
note "manifest.json SHA256 $(sha256sum "${MANIFEST}" | cut -c1-16)..."

# LF only：出现 CR 说明写文件走了文本模式，生成物会随平台漂移。
for file in "${OUTPUTS[@]}"; do
    if LC_ALL=C grep -q $'\r' "${GEN}/${file}"; then
        fail "${file} 里出现了 CR（应为纯 LF）"
    fi
    last_byte="$(tail -c 1 "${GEN}/${file}" | od -An -tx1 | tr -d ' \n')"
    [ "${last_byte}" = '0a' ] || fail "${file} 结尾不是换行（最后一个字节 0x${last_byte}）"
done
ok '5 个文件只用 LF，且都以换行结尾'

# ---------------------------------------------------------- 8. 错误输入

step '[8/10] 错误输入：payload 必须编译期失败；其余生成期报错 + 行号'

# 8a. payload 与 sizeof 不符：生成器**不能**报错（这是编译器的活），
#     但生成出来的 channels_gen.h 必须编不过，且错误信息里带 .kidl 行号。
sed 's/payload: 1488;/payload: 1490;/' "${KIDL}" >"${FIX}/bad_payload.kidl"
BAD_PAYLOAD_OUT="${BAD}/payload"
PAYLOAD_GEN_LOG="${WORK}/log_bad_payload_gen.txt"
code=0
"${KEEL_GEN}" --input "${FIX}/bad_payload.kidl" --out-dir "${BAD_PAYLOAD_OUT}" \
    --namespace robot::perception >"${PAYLOAD_GEN_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${PAYLOAD_GEN_LOG}"
    fail "payload 不符时生成器自己报错了（应为 0，交给编译期 static_assert）"
fi
ok "[payload] 生成器退出码 0（不做生成期检查，符合设计）"
if grep -q '错误' "${PAYLOAD_GEN_LOG}"; then
    show_log "${PAYLOAD_GEN_LOG}"
    fail '[payload] 生成器 stderr 里出现了错误：说明它在生成期检查了 payload'
fi
ok '[payload] 生成器没有在生成期检查 payload'
[ -s "${BAD_PAYLOAD_OUT}/channels_gen.h" ] || fail '[payload] 没有生成 channels_gen.h'

PAYLOAD_COMPILE_LOG="${WORK}/log_bad_payload_compile.txt"
code=0
"${CXX}" "${CFLAGS[@]}" -I"${BAD_PAYLOAD_OUT}" -c "${WORK}/include_only.cc" \
    -o "${WORK}/bad_payload.o" >"${PAYLOAD_COMPILE_LOG}" 2>&1 || code=$?
if [ "${code}" -eq 0 ]; then
    show_log "${PAYLOAD_COMPILE_LOG}"
    fail '[payload] payload 与 sizeof 不符，生成物却编译通过了（必须编译失败）'
fi
ok "[payload] 生成物编译失败（${CXX} 退出码 ${code}）"
assert_log_contains "${PAYLOAD_COMPILE_LOG}" "bad_payload.kidl:${PAYLOAD_LINE}:" \
    "[payload] 编译错误带 .kidl 第 ${PAYLOAD_LINE} 行"
assert_log_contains "${PAYLOAD_COMPILE_LOG}" 'static assertion failed' \
    '[payload] 是 static_assert 触发的（不是生成器报错）'

# 8b. 生成期错误：非零退出 + <文件>:<行>: 错误 + 不留输出目录。
# check_bad_kidl <名字> <期望行号> <坏 .kidl 路径>
check_bad_kidl() {
    local name="$1" want_line="$2" file="$3"
    local out_dir="${BAD}/${name}"
    local log="${WORK}/log_bad_${name}.txt"

    local code=0
    "${KEEL_GEN}" --input "${file}" --out-dir "${out_dir}" --namespace robot::perception \
        >"${log}" 2>&1 || code=$?
    if [ "${code}" -eq 0 ]; then
        show_log "${log}"
        fail "[${name}] 生成器退出码 0，但这份 .kidl 是坏的"
    fi
    ok "[${name}] 非零退出（${code}）"
    # 形状：keel-gen: <文件>:<行>: 错误: ...
    assert_log_contains "${log}" ":${want_line}:" "[${name}] 报出了第 ${want_line} 行"
    assert_log_contains "${log}" '^keel-gen: .*:[0-9]+: 错误: ' \
        "[${name}] 诊断带 <文件>:<行>: 错误: 前缀"
    [ ! -e "${out_dir}" ] || fail "[${name}] 留下了半成品输出目录 ${out_dir}"
    ok "[${name}] 没有留下半成品"
}

# subscribers 引用不存在的组件：行号 = subscribers 那一行。
sed 's/\[planner, recorder\]/[planner, ghost]/' "${KIDL}" >"${FIX}/bad_subscriber.kidl"
check_bad_kidl unknown_subscriber "${SUBSCRIBERS_LINE}" "${FIX}/bad_subscriber.kidl"

# 重复 struct：第二次定义的那一行。
cat >"${FIX}/bad_duplicate_struct.kidl" <<'KIDL'
package robot.perception;

struct Pose {
    double x;
};

struct Pose {
    double y;
};
KIDL
DUP_LINE="$(grep -n 'struct Pose' "${FIX}/bad_duplicate_struct.kidl" | tail -1 | cut -d: -f1)"
check_bad_kidl duplicate_struct "${DUP_LINE}" "${FIX}/bad_duplicate_struct.kidl"

# 缺分号：报在字段那一行（消息里会指出下一个记号在第几行）。
cat >"${FIX}/bad_missing_semicolon.kidl" <<'KIDL'
package robot.perception;

struct Bad {
    uint32 count
};
KIDL
SEMI_LINE="$(grep -n 'uint32 count' "${FIX}/bad_missing_semicolon.kidl" | cut -d: -f1)"
check_bad_kidl missing_semicolon "${SEMI_LINE}" "${FIX}/bad_missing_semicolon.kidl"

# 未知类型（额外覆盖 gen_idl 的经典错误）。
cat >"${FIX}/bad_unknown_type.kidl" <<'KIDL'
package robot.perception;

struct Bad {
    flot value;
};
KIDL
TYPE_LINE="$(grep -n 'flot value;' "${FIX}/bad_unknown_type.kidl" | cut -d: -f1)"
check_bad_kidl unknown_type "${TYPE_LINE}" "${FIX}/bad_unknown_type.kidl"

# history: 0：数据面建不出零深度环。
cat >"${FIX}/bad_history.kidl" <<'KIDL'
package robot.perception;

struct Frame {
    uint32 id;
};

component source {
    period_ms: 10;
};

channel frame : Frame {
    history: 0;
    publisher: source;
};
KIDL
HISTORY_LINE="$(grep -n 'history: 0;' "${FIX}/bad_history.kidl" | cut -d: -f1)"
check_bad_kidl history_zero "${HISTORY_LINE}" "${FIX}/bad_history.kidl"

# ---------------------------------------------------------- 9. 变体 .kidl

step '[9/10] 变体 .kidl：隐式 payload / 空 subscribers / queue / 同类型双通道'
# 主 fixture 只覆盖"显式 payload + 两个订阅者 + latest"。这里补上生成器的另外几条
# 分支，避免它们长期没有端到端覆盖：
#   * payload 省略    -> 生成器按 sizeof(Frame) 填（8 字节，不是 0，也不是猜的）；
#   * subscribers: [] -> nullptr + 0（不是悬垂数组）；
#   * delivery: queue -> Delivery::kQueue；
#   * 同一线格式挂两条通道；不给 --namespace，命名空间由 package 推导。
cat >"${FIX}/variants.kidl" <<'KIDL'
package demo.variants;

struct Frame {
    uint32 id;
    uint8 flag;
};

component sink {
    period_ms: 5;
};

component source {
    period_ms: 10;
    wcet_us: 50;
    process: demo;
};

channel raw : Frame {
    publisher: source;
};

channel typed : Frame {
    payload: 8;
    history: 3;
    delivery: queue;
    publisher: source;
    subscribers: [sink];
};
KIDL
ok '已写入 build/kidl/fixtures/variants.kidl（Frame = 5 字节 + 3 字节尾部填充 = 8）'

VARIANT_OUT="${WORK}/gen_variants"
VARIANT_LOG="${WORK}/log_variants_gen.txt"
code=0
"${KEEL_GEN}" --input "${FIX}/variants.kidl" --out-dir "${VARIANT_OUT}" \
    >"${VARIANT_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${VARIANT_LOG}"
    fail "变体 .kidl 生成退出码 ${code}（应为 0）"
fi
ok '变体 .kidl 生成成功'
assert_log_contains "${VARIANT_LOG}" 'namespace demo::variants' \
    '省略 --namespace 时由 package 推导命名空间'
for file in Frame_gen.h channels_gen.h graph_gen.h manifest.json; do
    [ -s "${VARIANT_OUT}/${file}" ] || fail "变体 .kidl 没有生成 ${file}"
done
ok '4 个文件都在（只生成被用到的类型头）'

cat >"${WORK}/variants.cc" <<'CPP'
// 变体 .kidl 的编译期 + 运行期验收。static_assert 钉住的每一条都是主 fixture
// 覆盖不到的分支：
//   * payload 省略时 payload_bytes 必须等于 sizeof(Frame)；
//   * 没有订阅者时 subscribers 必须是 nullptr、subscriber_count 必须是 0；
//   * delivery: queue 必须映射成 kQueue；
//   * history 是编译期常量。
// 运行期只查一件事：deploy::Validate 不报 error（raw 通道没人订阅只是警告）。
#include "graph_gen.h"

#include <cstdio>
#include <vector>

static_assert(demo::variants::gen::kRaw_decl.payload_bytes == sizeof(demo::variants::Frame),
              "省略 payload 时必须取 sizeof(Frame)");
static_assert(demo::variants::gen::kRaw_decl.subscribers == nullptr,
              "没有订阅者时 subscribers 必须是 nullptr");
static_assert(demo::variants::gen::kRaw_decl.subscriber_count == 0u,
              "没有订阅者时 subscriber_count 必须是 0");
static_assert(demo::variants::gen::kTyped_decl.delivery == keel::deploy::Delivery::kQueue,
              "delivery: queue 必须映射成 kQueue");
static_assert(demo::variants::gen::kTyped_decl.history == 3u,
              "history 必须是编译期常量 3");

int main() {
    const keel::deploy::GraphSpec& graph = demo::variants::gen::kGraphSpec;
    // 命名常量（inline const）与编译期声明必须是同一份数据：省略 payload 时两者
    // 都得落在 sizeof(Frame) 上，否则"用 decl"与"用 spec"会拿到不同的槽位大小。
    if (demo::variants::gen::kRaw_spec.payload_bytes != sizeof(demo::variants::Frame) ||
        demo::variants::gen::kTyped_spec.history != 3u) {
        std::printf("FAIL: kRaw_spec.payload_bytes=%zu kTyped_spec.history=%zu\n",
                    demo::variants::gen::kRaw_spec.payload_bytes,
                    demo::variants::gen::kTyped_spec.history);
        return 1;
    }
    if (graph.channels.size() != 2u || graph.components.size() != 2u) {
        std::printf("FAIL: 期望 2 条通道 + 2 个组件，实际 %zu + %zu\n", graph.channels.size(),
                    graph.components.size());
        return 1;
    }
    const std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(graph);
    if (keel::deploy::HasError(diagnostics)) {
        std::printf("FAIL: deploy::Validate 拒绝了变体图：\n%s",
                    keel::deploy::Format(diagnostics).c_str());
        return 1;
    }
    std::printf("%s", keel::deploy::Format(diagnostics).c_str());
    std::printf("VARIANT raw_payload=%zu typed_history=%zu\n",
                demo::variants::gen::kRaw_decl.payload_bytes,
                demo::variants::gen::kTyped_decl.history);
    std::printf("PASS: 隐式 payload / 空订阅者 / queue 都生成正确\n");
    return 0;
}
CPP

VARIANT_BUILD_LOG="${WORK}/log_variants_build.txt"
code=0
"${CXX}" "${CFLAGS[@]}" -I"${VARIANT_OUT}" "${WORK}/variants.cc" \
    -o "${WORK}/variants" >"${VARIANT_BUILD_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${VARIANT_BUILD_LOG}"
    fail "变体 .kidl 的生成物编译失败（退出码 ${code}）"
fi
assert_no_warning "${VARIANT_BUILD_LOG}" '变体生成物在 -Werror 下零警告'

VARIANT_RUN_LOG="${WORK}/log_variants_run.txt"
code=0
"${WORK}/variants" >"${VARIANT_RUN_LOG}" 2>&1 || code=$?
show_log "${VARIANT_RUN_LOG}"
[ "${code}" -eq 0 ] || fail "变体验收程序退出码 ${code}（应为 0）"
ok '变体生成物退出码 0（deploy::Validate 没有 error）'
assert_log_contains "${VARIANT_RUN_LOG}" '^PASS' '变体验收程序打印了 PASS'
assert_log_contains "${VARIANT_RUN_LOG}" '^VARIANT raw_payload=8 typed_history=3$' \
    '隐式 payload = 8、history = 3'
assert_log_contains "${VARIANT_RUN_LOG}" 'W_CHANNEL_UNCONSUMED' 'raw 通道无人订阅只报警告'

# ---------------------------------------------------------- 9b. 有上限变长

step '[9b] 有上限变长字段生成 count + 内嵌数组，通道强制 header'
cat >"${FIX}/bounded.kidl" <<'KIDL'
package demo.bounded;

struct Blob {
    uint32 id;
    uint8 data[<=8];
};

component source {
    period_ms: 10;
    wcet_us: 50;
    process: demo;
};

component sink {
    period_ms: 10;
    wcet_us: 50;
    process: demo;
};

channel blob : Blob {
    publisher: source;
    subscribers: [sink];
};
KIDL
BOUND_OUT="${WORK}/gen_bounded"
BOUND_LOG="${WORK}/log_bounded_gen.txt"
code=0
"${KEEL_GEN}" --input "${FIX}/bounded.kidl" --out-dir "${BOUND_OUT}" \
    >"${BOUND_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${BOUND_LOG}"
    fail "变长 .kidl 生成退出码 ${code}（应为 0）"
fi
ok '变长 .kidl 生成成功'
assert_log_contains "${BOUND_OUT}/Blob_gen.h" 'data_count' '变长字段生成 count'
assert_log_contains "${BOUND_OUT}/Blob_gen.h" 'data\[8\]' '变长字段按上限生成内嵌数组'
assert_log_contains "${BOUND_OUT}/channels_gen.h" 'spec.header = true' '含变长字段的通道打开 header'
assert_log_contains "${BOUND_OUT}/channels_gen.h" 'spec.variable = true' '含变长字段的通道标记 variable'

cat >"${WORK}/bounded.cc" <<'CPP'
#include "Blob_gen.h"
#include "channels_gen.h"
#include <cstdio>
static_assert(sizeof(demo::bounded::Blob) >= 4u + 4u + 8u, "sizeof 仍是上限");
int main() {
    if (!demo::bounded::gen::MakeBlobChannelSpec().header ||
        !demo::bounded::gen::MakeBlobChannelSpec().variable) {
        std::printf("FAIL bounded channel spec\n");
        return 1;
    }
    std::printf("PASS bounded\n");
    return 0;
}
CPP
BOUND_BUILD_LOG="${WORK}/log_bounded_build.txt"
code=0
"${CXX}" "${CFLAGS[@]}" -I"${BOUND_OUT}" "${WORK}/bounded.cc" \
    -o "${WORK}/bounded" >"${BOUND_BUILD_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${BOUND_BUILD_LOG}"
    fail "变长生成物编译失败（退出码 ${code}）"
fi
assert_no_warning "${BOUND_BUILD_LOG}" '变长生成物在 -Werror 下零警告'
BOUND_RUN_LOG="${WORK}/log_bounded_run.txt"
code=0
"${WORK}/bounded" >"${BOUND_RUN_LOG}" 2>&1 || code=$?
[ "${code}" -eq 0 ] || fail "变长验收程序退出码 ${code}"
assert_log_contains "${BOUND_RUN_LOG}" '^PASS' '变长验收程序打印了 PASS'

# ---------------------------------------------------------- 10. layout_hash

step '[10/10] layout_hash（跨架构比对：x86-64 与 aarch64 必须一致）'
grep -E '^LAYOUT_HASH ' "${VERIFY_RUN_LOG}" | sed 's/^/     /'
hash_count="$(grep -cE '^LAYOUT_HASH ' "${VERIFY_RUN_LOG}")"
[ "${hash_count}" -eq 2 ] || fail "期望 2 条 LAYOUT_HASH，实际 ${hash_count}"
ok 'layout_hash 共 2 条'

printf '\nPASS: keel-gen 端到端验收全过（生成 -> 编译 -> idl::Validate -> deploy::Validate -> manifest -> 幂等 -> 诊断 -> layout_hash）\n'
note '重新生成：keel-gen --input <文件.kidl> --out-dir <目录> --namespace <命名空间>'
