#!/usr/bin/env bash
# Keel IDL 生成器（tools/gen_idl.cc）端到端验收 —— Linux / POSIX 版。
#
#   bash tests/gen_idl_test.sh            # 全流程；成功后清掉 build/genidl
#   bash tests/gen_idl_test.sh --keep     # 保留 build/genidl（生成的 .h 与 log_*.txt）
#   CXX=clang++ bash tests/gen_idl_test.sh
#
# 八步，全部通过才退出 0：
#   1  编译生成器（-Wall -Wextra -Werror，零警告）+ CLI 冒烟（--help / 无参数）
#   2  写 schema：3 个类型，覆盖标量 / 定长数组 / 嵌套；三个都带尾部填充
#   3  生成头文件
#   4  只 include 生成头文件编译一次：证明它自包含、可重复 include
#   5  编译并运行校验程序：Validate 全过，desc 与 sizeof / alignof / offsetof 一致
#   6  幂等：同 schema 生成两次，SHA256 相同；只允许 LF，结尾必须是换行
#   7  4 份坏 schema：非零退出 + 带行号的诊断 + 不留半成品头文件
#   8  打印 layout_hash：跨架构比对用（x86-64 与 aarch64 必须逐字节相同）
#
# 产物全部落在 <repo>/build/genidl（.gitignore 已忽略）。成功默认删除，
# 失败一定保留——log_*.txt 是排查的唯一线索。
set -euo pipefail
umask 022

ROOT="$(builtin cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-g++}"
WORK="${ROOT}/build/genidl"
GEN="${WORK}/gen"
FIX="${WORK}/fixtures"
KEEP=0

for arg in "$@"; do
    case "${arg}" in
        --keep) KEEP=1 ;;
        -h | --help)
            sed -n '3,12p' "${BASH_SOURCE[0]}"
            exit 0
            ;;
        *) printf 'gen_idl_test.sh: 未知参数 %s\n' "${arg}" >&2; exit 2 ;;
    esac
done

# ---------------------------------------------------------------- 输出helpers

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

# 断言编译日志里没有 warning：-Werror 已经把它变成错误，这里再兜一层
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
            "${ROOT}/build/genidl") rm -rf "${WORK}" ;;
            *) printf 'gen_idl_test.sh: 拒绝删除 %s\n' "${WORK}" >&2 ;;
        esac
    else
        printf '\n产物与日志保留在 %s\n' "${WORK#"${ROOT}/"}" >&2
    fi
    exit "${status}"
}
trap cleanup EXIT

# ---------------------------------------------------------- 0. 干净起点

[ -f "${ROOT}/include/keel/idl.h" ] ||
    fail "找不到 ${ROOT}/include/keel/idl.h（脚本必须放在 <repo>/tests/ 下）"
command -v "${CXX}" >/dev/null 2>&1 || fail "找不到编译器 ${CXX}（用 CXX=... 指定）"
command -v sha256sum >/dev/null 2>&1 || fail '找不到 sha256sum'

rm -rf "${WORK}"
mkdir -p "${GEN}" "${FIX}"

GEN_IDL="${WORK}/gen_idl"
SCHEMA="${FIX}/demo.schema"
HEADER="${GEN}/demo_gen.h"
CFLAGS=(-std=c++17 -O2 -Wall -Wextra -Werror -I"${ROOT}/include")

# ---------------------------------------------------------- 1. 编译生成器

step '[1/8] 编译生成器（-Wall -Wextra -Werror，零警告）'
BUILD_LOG="${WORK}/log_build_genidl.txt"
code=0
"${CXX}" "${CFLAGS[@]}" "${ROOT}/tools/gen_idl.cc" -o "${GEN_IDL}" >"${BUILD_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${BUILD_LOG}"
    fail "生成器编译失败（${CXX} 退出码 ${code}）"
fi
[ -x "${GEN_IDL}" ] || fail "${GEN_IDL} 没生成出来"
ok "gen_idl 编译通过"
assert_no_warning "${BUILD_LOG}" "-Wall -Wextra -Werror 下零警告"
note "gen_idl  $(stat -c '%s bytes' "${GEN_IDL}")"

code=0
"${GEN_IDL}" --help >"${WORK}/log_help.txt" 2>&1 || code=$?
[ "${code}" -eq 0 ] || fail "--help 退出码应为 0，实际 ${code}"
assert_log_contains "${WORK}/log_help.txt" -- '--schema' '--help 里写明了 --schema'

code=0
"${GEN_IDL}" >"${WORK}/log_noargs.txt" 2>&1 || code=$?
[ "${code}" -eq 2 ] || fail "无参数应走用法错误（退出码 2），实际 ${code}"
ok '无参数退出码 2（用法错误）'

# ---------------------------------------------------------- 2. 测试 schema

step '[2/8] 写测试 schema（3 个类型：标量 / 定长数组 / 嵌套）'
# 三个类型都有尾部填充（Pose 4、ImuSample 5、Scan 3 字节）：生成器必须把这段
# 填充显式变成字段，否则 keel::idl::Validate 会以"覆盖率不等于 sizeof"拒绝。
cat >"${SCHEMA}" <<'SCHEMA'
// Schema for the gen_idl end-to-end test: scalars, fixed-size arrays, nesting.
// All three types end with tail padding (Pose 4, ImuSample 5, Scan 3 bytes);
// the generator has to declare that padding as a field, otherwise
// keel::idl::Validate rejects the type for not covering [0, sizeof).

struct Pose {
  double x;
  double y;
  double theta;
  uint32 flags;
}

struct ImuSample {
  uint64 stamp_ns;
  float[3] accel;
  float[3] gyro;
  int16 temperature;
  uint8 valid;
}

struct Scan {
  uint64 stamp_ns;
  Pose origin;
  float[360] ranges;
  uint32 count;
  bool healthy;
}
SCHEMA
ok "已写入 build/genidl/fixtures/demo.schema"

# ---------------------------------------------------------- 3. 生成

step '[3/8] 生成头文件'
GEN_LOG="${WORK}/log_gen.txt"
code=0
"${GEN_IDL}" --schema "${SCHEMA}" --out "${HEADER}" --namespace demo >"${GEN_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${GEN_LOG}"
    fail "生成退出码 ${code}（应为 0）"
fi
[ -f "${HEADER}" ] || fail "没有生成 ${HEADER}"
header_size="$(stat -c '%s' "${HEADER}")"
[ "${header_size}" -gt 2000 ] || fail "生成的头文件只有 ${header_size} 字节，太小"
ok "已生成 build/genidl/gen/demo_gen.h（${header_size} 字节）"
# 生成器在 stdout 报"几个类型 + size 合计"；1560 = 32 + 40 + 1488。
assert_log_contains "${GEN_LOG}" '3 .*1560' '生成器报告 3 个类型、size 合计 1560 字节'
# bool 只警告、不改退出码，且警告必须带行号（第 26 行 Scan.healthy）。
assert_log_contains "${GEN_LOG}" ':[0-9]+: .*bool' 'bool 字段给出带行号的警告'

# ---------------------------------------------------------- 4. 只 include

step '[4/8] 只 include 生成头文件编译一次'
cat >"${WORK}/include_only.cc" <<'CPP'
// 只 include 生成的头文件：证明它自包含（自带 <cstdint> 与 keel/idl.h）、
// 可重复 include（pragma once + include guard），且不需要任何前置声明。
#include "demo_gen.h"
#include "demo_gen.h"

int gen_idl_include_only_probe = 0;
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
ok '生成头文件自包含、可重复 include'
assert_no_warning "${INCLUDE_LOG}" '生成头文件在 -Werror 下零警告'

# ---------------------------------------------------------- 5. 校验

step '[5/8] 编译并运行校验程序（Validate + sizeof + 字段表）'
cat >"${WORK}/verify.cc" <<'CPP'
// 生成代码的运行期验收：keel::idl::Validate 必须接受每一个 TypeDesc，
// 且 desc 的每个数字都要与类型本身（sizeof / alignof / offsetof）一致。
// 退出码 0 表示全过。
#include "demo_gen.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

void Check(bool ok, const char* what) {
    if (!ok) {
        std::printf("  FAIL %s\n", what);
        ++g_failures;
    }
}

// Validate、size、align、字段数（含尾部填充）、哈希自洽。
void CheckType(const keel::idl::TypeDesc& desc, std::uint32_t expected_size,
               std::size_t expected_fields) {
    std::string err = "stale";
    if (!keel::idl::Validate(desc, &err)) {
        std::printf("  FAIL Validate(%s): %s\n", desc.name, err.c_str());
        ++g_failures;
        return;
    }
    Check(err.empty(), "Validate must clear the error string on success");
    Check(desc.size == expected_size, "TypeDesc.size must match the schema");
    Check(desc.align == 8u, "TypeDesc.align must be 8");
    Check(desc.field_count == expected_fields, "field count (tail padding included)");
    Check(desc.layout_hash == keel::idl::HashLayout(desc.name, desc.fields, desc.field_count),
          "layout_hash must come from the field table");
    Check(keel::idl::SameLayout(desc, desc), "SameLayout must be reflexive");

    // 机器可读的一行，给跨架构比对用：布局相同 -> layout_hash 必须逐字节相同。
    std::printf("LAYOUT_HASH %s size=%u align=%u fields=%llu hash=0x%016llx\n", desc.name,
                static_cast<unsigned>(desc.size), static_cast<unsigned>(desc.align),
                static_cast<unsigned long long>(desc.field_count),
                static_cast<unsigned long long>(desc.layout_hash));
}

void CheckNames(const keel::idl::FieldDesc* fields, std::size_t count, const char* const* names) {
    for (std::size_t i = 0; i < count; ++i) {
        Check(std::strcmp(fields[i].name, names[i]) == 0, "field order must match the schema");
    }
}

int Run() {
    std::printf("-- Validate / layout --\n");
    // 32 = 4 个 schema 字段排到 28，再加 4 字节尾部填充；
    // 40 = 35 + 5；1488 = 1485 + 3。
    CheckType(demo::kPose_desc, 32u, 5u);
    CheckType(demo::kImuSample_desc, 40u, 6u);
    CheckType(demo::kScan_desc, 1488u, 6u);

    Check(demo::kPose_desc.size == sizeof(demo::Pose), "desc.size == sizeof(Pose)");
    Check(demo::kImuSample_desc.size == sizeof(demo::ImuSample),
          "desc.size == sizeof(ImuSample)");
    Check(demo::kScan_desc.size == sizeof(demo::Scan), "desc.size == sizeof(Scan)");
    Check(demo::kPose_desc.align == alignof(demo::Pose), "desc.align == alignof(Pose)");
    Check(demo::kScan_desc.align == alignof(demo::Scan), "desc.align == alignof(Scan)");

    const char* kPoseNames[] = {"x", "y", "theta", "flags", "tail_padding"};
    const char* kImuNames[] = {"stamp_ns", "accel", "gyro", "temperature", "valid",
                               "tail_padding"};
    const char* kScanNames[] = {"stamp_ns", "origin", "ranges", "count", "healthy",
                                "tail_padding"};
    CheckNames(demo::kPose_fields, 5u, kPoseNames);
    CheckNames(demo::kImuSample_fields, 6u, kImuNames);
    CheckNames(demo::kScan_fields, 6u, kScanNames);

    // offset 永远来自编译器（KEEL_FIELD），必须与 offsetof 一致。
    Check(demo::kPose_fields[3].offset == offsetof(demo::Pose, flags), "flags offset");
    Check(demo::kScan_fields[1].offset == offsetof(demo::Scan, origin), "origin offset");
    Check(demo::kScan_fields[2].offset == offsetof(demo::Scan, ranges), "ranges offset");

    // 类型名：数组报元素类型（长度在 size 里），嵌套结构体走 TypeName 特化报自己的名字。
    Check(std::strcmp(demo::kScan_fields[1].type_name, "Pose") == 0,
          "nested field type_name must be Pose, not pod");
    Check(std::strcmp(demo::kScan_fields[2].type_name, "float32") == 0,
          "array field type_name must be the element type float32");
    Check(demo::kScan_fields[2].size == 360u * 4u, "array field size must be 1440");
    Check(std::strcmp(demo::kScan_fields[4].type_name, "bool") == 0, "bool field type name");
    Check(std::strcmp(demo::kImuSample_fields[3].type_name, "int16") == 0, "int16 type name");
    Check(std::strcmp(demo::kImuSample_fields[4].type_name, "uint8") == 0, "uint8 type name");

    // 填充字段把字段表收到 sizeof 上——这是 Validate 的硬规矩。
    Check(demo::kScan_fields[5].offset + demo::kScan_fields[5].size == sizeof(demo::Scan),
          "the last field must close at sizeof(Scan)");

    Check(keel::idl::IsZeroCopySafe<demo::Pose>(), "Pose is zero-copy safe");
    Check(keel::idl::IsZeroCopySafe<demo::Scan>(), "Scan is zero-copy safe");

    std::printf("-- Describe --\n");
    std::printf("%s", keel::idl::Describe(demo::kPose_desc).c_str());
    std::printf("%s", keel::idl::Describe(demo::kImuSample_desc).c_str());
    std::printf("%s", keel::idl::Describe(demo::kScan_desc).c_str());

    if (g_failures == 0) {
        std::printf("PASS: generated header passes Validate / sizeof / field-table checks\n");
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
    fail "校验程序编译失败（退出码 ${code}）"
fi
assert_no_warning "${VERIFY_BUILD_LOG}" '校验程序在 -Werror 下零警告'

VERIFY_RUN_LOG="${WORK}/log_verify_run.txt"
code=0
"${WORK}/verify" >"${VERIFY_RUN_LOG}" 2>&1 || code=$?
show_log "${VERIFY_RUN_LOG}"
[ "${code}" -eq 0 ] || fail "校验程序退出码 ${code}（应为 0）：Validate 拒绝了生成代码"
ok '校验程序退出码 0'
assert_log_contains "${VERIFY_RUN_LOG}" '^PASS' '校验程序打印了 PASS'
assert_log_contains "${VERIFY_RUN_LOG}" 'name=origin' 'Describe 打出了嵌套字段'
assert_log_contains "${VERIFY_RUN_LOG}" 'type=Pose' '嵌套字段的 type_name 是 Pose'
assert_log_contains "${VERIFY_RUN_LOG}" 'size=1488' 'Scan 的 size 是 1488'

# ---------------------------------------------------------- 6. 幂等

step '[6/8] 幂等：生成两次比 SHA256'
first="$(sha256sum "${HEADER}" | cut -d' ' -f1)"
cp "${HEADER}" "${GEN}/demo_gen.first.h"
GEN2_LOG="${WORK}/log_gen2.txt"
code=0
"${GEN_IDL}" --schema "${SCHEMA}" --out "${HEADER}" --namespace demo >"${GEN2_LOG}" 2>&1 || code=$?
if [ "${code}" -ne 0 ]; then
    show_log "${GEN2_LOG}"
    fail "第二次生成退出码 ${code}（应为 0）"
fi
second="$(sha256sum "${HEADER}" | cut -d' ' -f1)"
[ "${first}" = "${second}" ] ||
    { diff -u "${GEN}/demo_gen.first.h" "${HEADER}" || true; fail "两次生成不是逐字节相同（${first} vs ${second}）"; }
ok "两次生成逐字节相同（SHA256 ${first:0:16}...）"

# LF only：出现 CR 说明写文件走了文本模式，生成物会随平台漂移。
if LC_ALL=C grep -q $'\r' "${HEADER}"; then
    fail '生成文件里出现了 CR（应为纯 LF）'
fi
ok '生成文件只用 LF'
last_byte="$(tail -c 1 "${HEADER}" | od -An -tx1 | tr -d ' \n')"
[ "${last_byte}" = '0a' ] || fail "文件结尾不是换行（最后一个字节 0x${last_byte}）"
ok '文件以换行结尾'

# ---------------------------------------------------------- 7. 坏 schema

step '[7/8] 坏 schema：非零退出 + 带行号的诊断 + 不留半成品'
# check_bad_schema <名字> <期望行号> <schema 正文，printf %b 解释 \n>
check_bad_schema() {
    local name="$1" want_line="$2" body="$3"
    local bad_schema="${FIX}/bad_${name}.schema"
    local bad_out="${GEN}/bad_${name}.h"
    local bad_log="${WORK}/log_bad_${name}.txt"

    printf '%b' "${body}" >"${bad_schema}"
    local code=0
    "${GEN_IDL}" --schema "${bad_schema}" --out "${bad_out}" --namespace demo \
        >"${bad_log}" 2>&1 || code=$?
    if [ "${code}" -eq 0 ]; then
        show_log "${bad_log}"
        fail "[${name}] 生成器退出码 0，但这份 schema 是坏的"
    fi
    ok "[${name}] 非零退出（${code}）"
    # 形状：gen_idl: <文件>:<行>: 错误: ...——文件、行号、消息三者缺一不可。
    assert_log_contains "${bad_log}" ":${want_line}:" "[${name}] 报出了第 ${want_line} 行"
    assert_log_contains "${bad_log}" '^gen_idl: .*:[0-9]+: ' \
        "[${name}] 诊断带 <文件>:<行>: 前缀"
    [ ! -e "${bad_out}" ] || fail "[${name}] 留下了半成品头文件 ${bad_out}"
    ok "[${name}] 没有留下半成品"
}

check_bad_schema unknown_type 3 'struct Bad {\n  uint32 a;\n  flot b;\n}\n'
check_bad_schema duplicate_field 3 'struct Bad {\n  uint32 a;\n  uint32 a;\n}\n'
check_bad_schema bad_array_len 2 'struct Bad {\n  float[0] ranges;\n}\n'
check_bad_schema missing_semicolon 3 'struct Bad {\n  uint32 a\n}\n'

# ---------------------------------------------------------- 8. layout_hash

step '[8/8] layout_hash（跨架构比对：x86-64 与 aarch64 必须一致）'
grep -E '^LAYOUT_HASH ' "${VERIFY_RUN_LOG}" | sed 's/^/     /'
hash_count="$(grep -cE '^LAYOUT_HASH ' "${VERIFY_RUN_LOG}")"
[ "${hash_count}" -eq 3 ] || fail "期望 3 条 LAYOUT_HASH，实际 ${hash_count}"
ok 'layout_hash 共 3 条'

printf '\nPASS: gen_idl 端到端验收全过（生成 -> 编译 -> Validate -> 幂等 -> 诊断 -> layout_hash）\n'
note '重新生成：gen_idl --schema <schema> --out <头文件> --namespace <ns>'
