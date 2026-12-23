#!/usr/bin/env bash
# 检查 C++ 源码是否符合仓库的 .clang-format。
#
# 只扫源码目录（include/ src/ tests/ bench/ examples/ tools/）的 *.h / *.cc，
# 不碰 build/ 与生成产物，所以带旧构建残留的检出不会误报。
# CI 不调用本脚本：clang-format 各版本输出有差异，发补丁前手动跑。
#
# 判定方式：
#   首选 clang-format >= 10 的 `--dry-run --Werror`；
#   老版本或 --force-compare 时退回"复制到 build/ 下、clang-format -i、逐字节比较"。
#
# 用法:
#   bash scripts/check-style.sh
#   bash scripts/check-style.sh --force-compare
#   CLANG_FORMAT=/usr/bin/clang-format-18 bash scripts/check-style.sh
#
# 退出码: 0 全部已格式化；1 有文件需要格式化；2 环境错误（缺 clang-format /
# .clang-format / 工具执行失败）。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DIRS=(include src tests bench examples tools)
EXTENSIONS=(h cc)
FORCE_COMPARE=0

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/check-style.sh [--force-compare]

  --force-compare   不用 --dry-run，改用"格式化副本 + 逐字节比较"（老版本 clang-format）
  -h, --help        显示本帮助

环境变量:
  CLANG_FORMAT      指定 clang-format 可执行文件（默认在 PATH 里找 clang-format）
USAGE_EOF
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --force-compare) FORCE_COMPARE=1 ;;
        -h | --help)
            usage
            exit 0
            ;;
        *)
            printf '未知参数: %s\n\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

find_clang_format() {
    if [ -n "${CLANG_FORMAT:-}" ]; then
        printf '%s\n' "${CLANG_FORMAT}"
        return 0
    fi
    local candidate
    for candidate in clang-format clang-format-19 clang-format-18 clang-format-17 \
        clang-format-16 clang-format-15 clang-format-14; do
        if command -v "${candidate}" >/dev/null 2>&1; then
            command -v "${candidate}"
            return 0
        fi
    done
    return 1
}

CF="$(find_clang_format)"
if [ -z "${CF}" ]; then
    printf 'ERROR: 找不到 clang-format（用 CLANG_FORMAT=... 指定）\n' >&2
    exit 2
fi

CONFIG="${ROOT}/.clang-format"
if [ ! -f "${CONFIG}" ]; then
    printf 'ERROR: 缺少 %s，拒绝猜风格\n' "${CONFIG}" >&2
    exit 2
fi

HELP_TEXT="$("${CF}" --help 2>&1 || true)"
MODE="dry-run --Werror"
USE_DRY_RUN=0
case "${HELP_TEXT}" in
    *--dry-run*) case "${HELP_TEXT}" in *--Werror*) USE_DRY_RUN=1 ;; esac ;;
esac
if [ "${FORCE_COMPARE}" -eq 1 ]; then
    USE_DRY_RUN=0
    MODE="copy-compare (forced)"
elif [ "${USE_DRY_RUN}" -eq 0 ]; then
    MODE="copy-compare (fallback)"
fi

FILES=()
for dir_name in "${DIRS[@]}"; do
    dir="${ROOT}/${dir_name}"
    if [ ! -d "${dir}" ]; then
        printf '  skip missing directory: %s\n' "${dir_name}"
        continue
    fi
    while IFS= read -r file; do
        FILES+=("${file}")
    done < <(find "${dir}" -type f \( -name '*.h' -o -name '*.cc' \) | LC_ALL=C sort)
done

if [ "${#FILES[@]}" -eq 0 ]; then
    printf 'ERROR: %s 下没找到 .h/.cc 文件\n' "${DIRS[*]}" >&2
    exit 2
fi

printf 'clang-format: %s\n' "${CF}"
printf 'version:      %s\n' "$("${CF}" --version 2>/dev/null | head -n 1)"
printf 'mode:         %s\n' "${MODE}"
printf 'files:        %d under %s\n\n' "${#FILES[@]}" "${DIRS[*]}"

TEMP_ROOT="${ROOT}/build/.style-check-$$"
BAD=()
TOOL_ERRORS=0

for file in "${FILES[@]}"; do
    relative="${file#"${ROOT}/"}"
    if [ "${USE_DRY_RUN}" -eq 1 ]; then
        if ! output="$("${CF}" --dry-run --Werror --style=file -- "${file}" 2>&1)"; then
            BAD+=("${relative}")
            printf '  UNFORMATTED  %s\n' "${relative}" 
            printf '%s\n' "${output}" | grep -E 'error:|warning:' | sed 's/^/      /' || true
        fi
        continue
    fi

    target="${TEMP_ROOT}/${relative}"
    mkdir -p "$(dirname "${target}")"
    cp -f "${file}" "${target}"
    if ! "${CF}" -i --style=file -- "${target}" >/dev/null 2>&1; then
        TOOL_ERRORS=$((TOOL_ERRORS + 1))
        printf '  TOOL ERROR   %s\n' "${relative}"
        continue
    fi
    if ! cmp -s "${file}" "${target}"; then
        BAD+=("${relative}")
        printf '  UNFORMATTED  %s\n' "${relative}"
    fi
done

# 只删自己建的临时目录（必须确实在 build/ 下）。
case "${TEMP_ROOT}" in
    "${ROOT}/build/"*) rm -rf "${TEMP_ROOT}" ;;
esac

printf '\n'
if [ "${TOOL_ERRORS}" -gt 0 ]; then
    printf 'FAILED: clang-format 无法处理 %d 个文件\n' "${TOOL_ERRORS}" >&2
    exit 2
fi

if [ "${#BAD[@]}" -eq 0 ]; then
    printf 'OK: %d 个文件都符合 clang-format\n' "${#FILES[@]}"
    exit 0
fi

printf '%d / %d 个文件需要格式化:\n' "${#BAD[@]}" "${#FILES[@]}" >&2
printf '  %s\n' "${BAD[@]}" >&2
printf '\n修复: clang-format -i --style=file %s\n' "${BAD[*]}" >&2
exit 1
