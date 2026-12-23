#!/usr/bin/env bash
# 逐个编译每一个公开头文件。
#
# 为什么需要：这些头文件是 header-only 的主体，但**不是每个都被某个 .cc include**。
# 于是"头文件自己编不过"可以长期存在而没人发现——实测过一次：runtime.h 有 1960 行、
# 83 KB，文档生成器把它的 11 个类、28 个方法列得整整齐齐，而它当时根本编译不过，
# 因为全仓库没有一处 include 它。文档能读 ≠ 能编译，这个检查就是那道墙。
#
# 用法：
#   bash scripts/check_headers.sh              # 用 g++，并行度默认 nproc
#   CXX=clang++ bash scripts/check_headers.sh  # 换编译器
#   bash scripts/check_headers.sh -v           # 打印每个头的结果
#   bash scripts/check_headers.sh -j 4         # 并行度（默认 $(nproc)，1 = 串行）
#   bash scripts/check_headers.sh --list       # 只打印公开头文件清单（相对 include/）
#
# --list 是给 gate.sh 的 format 项用的：那边要用**同一套**排除规则去跑
# clang-format，否则"能编译的 42 个"和"检查格式的 N 个"会慢慢漂开。
#
# 退出码：0 全部通过；1 有头文件编不过；2 用法/环境错误。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CXX="${CXX:-g++}"
INCLUDE="${ROOT}/include"
VERBOSE=0
LIST=0
JOBS="$(nproc 2>/dev/null || echo 4)"

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/check_headers.sh [选项]

  -v, --verbose     打印每个头文件的结果（默认只打印失败项与汇总）
  -j, --jobs N      并行编译度（默认 nproc；1 = 串行，便于看完整报错）
  --list            只打印公开头文件清单（相对 include/），不编译
  -h, --help        显示本帮助

环境变量:
  CXX               编译器（默认 g++）
  KEEL_HEADERS_JOBS 同 -j，优先级低于命令行
USAGE_EOF
}

JOBS="${KEEL_HEADERS_JOBS:-${JOBS}}"

while [ "$#" -gt 0 ]; do
    case "$1" in
        -v | --verbose) VERBOSE=1 ;;
        --list) LIST=1 ;;
        -j | --jobs)
            [ "$#" -ge 2 ] || { printf 'check_headers: -j 需要一个正整数\n' >&2; exit 2; }
            JOBS="$2"
            shift
            ;;
        --jobs=*) JOBS="${1#*=}" ;;
        -h | --help)
            usage
            exit 0
            ;;
        *)
            printf 'check_headers: 未知参数 %s\n\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

case "${JOBS}" in
    '' | *[!0-9]*)
        printf 'check_headers: -j 需要正整数（收到: %s）\n' "${JOBS}" >&2
        exit 2
        ;;
    0)
        printf 'check_headers: -j 必须大于 0\n' >&2
        exit 2
        ;;
esac

if [[ ! -d "${INCLUDE}/keel" ]]; then
    echo "check_headers: ${INCLUDE}/keel 不存在" >&2
    exit 2
fi

# 排除项：
#   detail/  test/    内部实现细节，不保证自包含
#   *_impl.h          头文件的片段（如 dp/ring_impl.h 要被 ring.h 尾部包含），单独编必然失败
excluded() {
    local rel="$1"
    case "${rel}" in
        keel/detail/* | keel/test/*) return 0 ;;
        *_impl.h) return 0 ;;
    esac
    return 1
}

HEADERS=()
while IFS= read -r header; do
    rel="${header#"${INCLUDE}/"}"
    excluded "${rel}" && continue
    HEADERS+=("${rel}")
done < <(find "${INCLUDE}/keel" -name '*.h' | LC_ALL=C sort)

if [ "${#HEADERS[@]}" -eq 0 ]; then
    echo "check_headers: ${INCLUDE}/keel 下没找到公开头文件" >&2
    exit 2
fi

# 只列清单时不需要编译器：gate 的 format 项要在"没有 g++、只有 clang-format"
# 的场景下也能拿到同一份文件列表。
if [ "${LIST}" -eq 1 ]; then
    printf '%s\n' "${HEADERS[@]}"
    exit 0
fi

if ! command -v "${CXX}" >/dev/null 2>&1; then
    echo "check_headers: 找不到编译器 ${CXX}" >&2
    exit 2
fi

# 每个头一个作业，结果落盘后再按 HEADERS 的顺序汇总输出：并行不能打乱报错、
# 也不能让"哪一个头失败了"取决于调度。串行（-j 1）走的也是同一条路径。
WORK="$(mktemp -d)" || {
    echo "check_headers: mktemp -d 失败" >&2
    exit 2
}
trap 'rm -rf "${WORK}"' EXIT

err_file() {
    printf '%s' "${WORK}/$(printf '%s' "$1" | tr '/' '_')"
}

compile_one() {
    local rel="$1"
    local out
    if out=$("${CXX}" -std=c++17 -I"${INCLUDE}" -fsyntax-only -Wall -Wextra \
             -x c++ "${INCLUDE}/${rel}" 2>&1); then
        return 0
    fi
    printf '%s\n' "${out}" >"$(err_file "${rel}")"
    return 1
}
export -f compile_one
export -f err_file
export CXX INCLUDE WORK

# xargs 的退出码只说明"有作业失败"，真正的名单取自 ${WORK} 下的错误文件。
if [ "${JOBS}" -le 1 ]; then
    for rel in "${HEADERS[@]}"; do
        compile_one "${rel}"
    done
else
    # 没有 xargs 时整条管道会"什么都没做"，然后 failed=0 打出 OK——那是最坏的一种
    # 假绿（编译器一次都没跑）。宁可退 2 让它显式失败。
    if ! command -v xargs >/dev/null 2>&1; then
        echo "check_headers: 找不到 xargs（并行编译需要它；用 -j 1 可绕开）" >&2
        exit 2
    fi
    printf '%s\n' "${HEADERS[@]}" |
        xargs -d '\n' -P "${JOBS}" -I{} bash -c 'compile_one "$1"' _ {}
fi

total=${#HEADERS[@]}
failed=0
failed_list=()

for rel in "${HEADERS[@]}"; do
    err="$(err_file "${rel}")"
    if [ -f "${err}" ]; then
        failed=$((failed + 1))
        failed_list+=("${rel}")
        echo "  FAIL  ${rel}"
        # 只打前 8 行，避免一个头的模板错误刷屏
        if [ -s "${err}" ]; then
            head -8 "${err}" | sed 's/^/          /'
        else
            echo "          (编译器没有输出：可能是被信号打断)"
        fi
    elif [ "${VERBOSE}" -eq 1 ]; then
        echo "  ok    ${rel}"
    fi
done

echo
if [[ ${failed} -eq 0 ]]; then
    echo "OK: ${total} 个公开头文件全部自包含可编译（${CXX}）"
    exit 0
fi
echo "FAIL: ${failed}/${total} 个头文件编不过："
printf '  %s\n' "${failed_list[@]}"
exit 1
