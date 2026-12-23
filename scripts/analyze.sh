#!/usr/bin/env bash
# 静态分析（替代原先的 MSVC /analyze）。
#
# 引擎是 GCC 的 -fanalyzer（GCC >= 10 提供，本仓库用 GCC 13）。与 /analyze 的
# 差别要说清楚：/analyze 是微软的路径敏感引擎，-fanalyzer 是 GCC 的过程间
# 分析器，覆盖范围不同（-fanalyzer 更偏向内存/资源生命周期与空指针，对
# uninitialized-read 的判定也更保守）。想要第二条意见，可以另装 clang-tidy 后
# 用 `clang-tidy -p build/linux` 跑同一批文件，本脚本不绑定它。
#
# 每个翻译单元执行：
#   $CXX -std=c++17 -Wall -Wextra -fanalyzer -Iinclude -pthread -fsyntax-only <file>
#
# 诊断按文件与 warning 类别聚合，完整原始日志写到 build/analyze/analyze.log。
# 只有"零 warning、零 error、零编译失败"才返回 0，因此可以直接接进 CI。
#
# 用法:
#   bash scripts/analyze.sh                       # src/**/*.cc + 三个核心测试
#   bash scripts/analyze.sh --all-tests           # 再加上 tests/*.cc
#   bash scripts/analyze.sh --files src/capi.cc   # 只分析指定文件
#   bash scripts/analyze.sh --top 40              # 打印 40 条诊断
#   CXX=clang++ bash scripts/analyze.sh           # 换编译器（clang 没有 -fanalyzer）
#
# 退出码: 0 干净；1 有诊断或编译失败；2 用法错误 / 工具缺失。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX_BIN="${CXX:-g++}"
OUT_DIR="${ROOT}/build/analyze"
ALL_TESTS=0
TOP=20
FILES=()

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/analyze.sh [选项]

  --all-tests        除了 src 下的所有源文件，还分析全部 tests/*.cc
  --files F [F...]   只分析指定文件（相对仓库根或绝对路径），覆盖默认列表
  --top N            打印前 N 条诊断（默认 20）
  --out-dir DIR      日志与中间产物目录（默认 build/analyze）
  -h, --help         显示本帮助

环境变量:
  CXX                编译器（默认 g++；需要支持 -fanalyzer）
USAGE_EOF
}

die() {
    printf 'analyze.sh: %s\n\n' "$*" >&2
    usage >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --all-tests) ALL_TESTS=1 ;;
        --files)
            shift
            [ "$#" -ge 1 ] || die "--files 需要至少一个文件"
            while [ "$#" -gt 0 ] && [ "${1#-}" = "$1" ]; do
                FILES+=("$1")
                shift
            done
            continue
            ;;
        --top)
            [ "$#" -ge 2 ] || die "--top 需要一个数字"
            TOP="$2"
            shift
            ;;
        --out-dir)
            [ "$#" -ge 2 ] || die "--out-dir 需要一个目录"
            OUT_DIR="$2"
            shift
            ;;
        -h | --help)
            usage
            exit 0
            ;;
        *) die "未知参数: $1" ;;
    esac
    shift
done

case "${TOP}" in
    '' | *[!0-9]*) die "--top 需要正整数（收到: ${TOP}）" ;;
esac

if ! command -v "${CXX_BIN}" >/dev/null 2>&1; then
    printf 'analyze.sh: 找不到编译器 %s\n' "${CXX_BIN}" >&2
    exit 2
fi
if ! "${CXX_BIN}" -x c++ -std=c++17 -fanalyzer -fsyntax-only /dev/null >/dev/null 2>&1; then
    printf 'analyze.sh: %s 不支持 -fanalyzer（GCC >= 10 才有）\n' "${CXX_BIN}" >&2
    exit 2
fi

# 目标列表：--files 优先；否则 src 下全部 .cc，再加核心测试。
TARGETS=()
if [ "${#FILES[@]}" -gt 0 ]; then
    for file in "${FILES[@]}"; do
        case "${file}" in
            /*) resolved="${file}" ;;
            *) resolved="${ROOT}/${file}" ;;
        esac
        [ -f "${resolved}" ] || die "目标不存在: ${file}"
        TARGETS+=("${resolved}")
    done
else
    while IFS= read -r file; do
        TARGETS+=("${file}")
    done < <(find "${ROOT}/src" -type f -name '*.cc' | LC_ALL=C sort)

    CORE_TESTS=(ring_test.cc channel_test.cc e2e_test.cc)
    if [ "${ALL_TESTS}" -eq 1 ]; then
        while IFS= read -r file; do
            TARGETS+=("${file}")
        done < <(find "${ROOT}/tests" -maxdepth 1 -type f -name '*.cc' | LC_ALL=C sort)
    else
        for name in "${CORE_TESTS[@]}"; do
            [ -f "${ROOT}/tests/${name}" ] && TARGETS+=("${ROOT}/tests/${name}")
        done
    fi
fi

[ "${#TARGETS[@]}" -gt 0 ] || die "没有选中任何目标"

mkdir -p "${OUT_DIR}"
LOG="${OUT_DIR}/analyze.log"
: >"${LOG}"

FLAGS=(-std=c++17 -Wall -Wextra -fanalyzer -I"${ROOT}/include" -pthread)

printf 'keel 静态分析（%s -fanalyzer）\n' "${CXX_BIN}"
printf '  root    : %s\n' "${ROOT}"
printf '  flags   : %s -fsyntax-only <file>\n' "${FLAGS[*]}"
printf '  targets : %d 个翻译单元\n\n' "${#TARGETS[@]}"

TOTAL_WARN=0
TOTAL_ERROR=0
FAILED=()
declare -A PER_FILE_WARN=()
declare -A PER_FILE_ERR=()
declare -A CODE_COUNT=()
START_ALL=$(date +%s)
INDEX=0

for target in "${TARGETS[@]}"; do
    INDEX=$((INDEX + 1))
    relative="${target#"${ROOT}/"}"
    printf '[%d/%d] %s\n' "${INDEX}" "${#TARGETS[@]}" "${relative}"
    output="$("${CXX_BIN}" "${FLAGS[@]}" -fsyntax-only "${target}" 2>&1)"
    status=$?

    printf '===== %s (exit %d)\n%s\n' "${relative}" "${status}" "${output}" >>"${LOG}"

    warnings=0
    errors=0
    while IFS= read -r line; do
        [ -n "${line}" ] || continue
        case "${line}" in
            *': warning: '*)
                warnings=$((warnings + 1))
                code="$(printf '%s' "${line}" | sed -n 's/.*\[\(-W[a-zA-Z0-9=+-]*\)\]$/\1/p')"
                [ -n "${code}" ] || code="(no -W id)"
                CODE_COUNT["${code}"]=$(( ${CODE_COUNT["${code}"]:-0} + 1 ))
                ;;
            *': error: '* | *'fatal error: '*)
                errors=$((errors + 1))
                ;;
        esac
    done <<<"${output}"

    PER_FILE_WARN["${relative}"]=${warnings}
    PER_FILE_ERR["${relative}"]=${errors}
    TOTAL_WARN=$((TOTAL_WARN + warnings))
    TOTAL_ERROR=$((TOTAL_ERROR + errors))

    if [ "${status}" -ne 0 ] && [ "${warnings}" -eq 0 ] && [ "${errors}" -eq 0 ]; then
        FAILED+=("${relative}")
        printf '    [FAIL] 编译失败且无解析到的诊断（exit %d）\n' "${status}"
    elif [ "${warnings}" -eq 0 ] && [ "${errors}" -eq 0 ]; then
        printf '    clean\n'
    else
        printf '    %d warning(s), %d error(s)\n' "${warnings}" "${errors}"
    fi
done

END_ALL=$(date +%s)

printf '\n%s\n' '======================================================================'
printf '按文件汇总\n'
printf '  %-58s %7s %7s\n' file warning error
printed=0
for relative in "${!PER_FILE_WARN[@]}"; do
    w="${PER_FILE_WARN[${relative}]}"
    e="${PER_FILE_ERR[${relative}]}"
    if [ "${w}" -ne 0 ] || [ "${e}" -ne 0 ]; then
        name="${relative}"
        [ "${#name}" -le 58 ] || name="...${name: -55}"
        printf '  %-58s %7d %7d\n' "${name}" "${w}" "${e}"
        printed=$((printed + 1))
    fi
done
[ "${printed}" -ne 0 ] || printf '  (none)\n'

printf '\n按类别（前 %s 条）\n' "${TOP}"
if [ "${#CODE_COUNT[@]}" -eq 0 ]; then
    printf '  (none)\n'
else
    for code in $(for k in "${!CODE_COUNT[@]}"; do printf '%s %s\n' "${CODE_COUNT[${k}]}" "${k}"; done |
        sort -rn -k1 | head -n "${TOP}" | awk '{print $2}'); do
        printf '  %-40s %d\n' "${code}" "${CODE_COUNT[${code}]}"
    done
fi

printf '\nTOTAL: %d warning(s), %d error(s), %d TU(s) in %ds\n' \
    "${TOTAL_WARN}" "${TOTAL_ERROR}" "${#TARGETS[@]}" "$((END_ALL - START_ALL))"
printf 'log: %s\n' "${LOG}"

if [ "${#FAILED[@]}" -gt 0 ]; then
    printf 'FAILED targets: %s\n' "${FAILED[*]}" >&2
fi

if [ "${TOTAL_WARN}" -ne 0 ] || [ "${TOTAL_ERROR}" -ne 0 ] || [ "${#FAILED[@]}" -ne 0 ]; then
    printf 'STATIC ANALYSIS FAILED\n'
    exit 1
fi

printf 'STATIC ANALYSIS CLEAN\n'
exit 0
