#!/usr/bin/env bash
# =============================================================================
# 三机统一门禁：依次在 x86 / jetson / rk3588 上跑 scripts/gate.sh --fast，
# 最后汇总成一张表。
#
# 每台机器的结果互相独立：一台连不上或 FAIL，不影响后面两台继续跑。
# 每台机器外层还有 host 级超时兜底，避免 ssh 卡死把整个汇总拖住。
#
# 用法:
#   bash scripts/gate_all.sh
#   bash scripts/gate_all.sh --hosts x86,jetson      # 只跑其中几台
#   bash scripts/gate_all.sh --no-push               # 复用上次推上去的代码
#   bash scripts/gate_all.sh --dir /tmp/keel-gate    # 远端目录（默认就是这个）
#   bash scripts/gate_all.sh --out build/gate/all.txt
#   bash scripts/gate_all.sh --timeout 1800          # 单机外层超时（秒）
#
# 远端工具:
#   Linux / macOS     scripts/remote.sh
#   Windows 工作站    scripts/remote.ps1（从 Git Bash 调用时自动处理路径转换）
#
# 注意:
#   * 推送用 -Push，**不用 -Fresh**：/tmp/keel-gate 下保留增量构建，--fast 才快。
#   * 一台机器上不要并发跑两个 gate（pipeline_ipc 用固定共享内存段名）。
#   * 退出码: 0 = 三台都是 PASS（WARN 也算 PASS）；1 = 至少一台 FAIL/UNREACH。
# =============================================================================
set -uo pipefail

export LC_ALL=C

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HOSTS_DEFAULT="x86 jetson rk3588"
ALLOWED_HOSTS="x86 jetson rk3588"
HOSTS=()
DIR="/tmp/keel-gate"
OUT=""
NO_PUSH=0
HOST_TIMEOUT="${KEEL_GATE_ALL_TIMEOUT:-1200}"

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/gate_all.sh [选项]

依次在 x86 / jetson / rk3588 上跑 scripts/gate.sh --fast，并汇总一张表。

选项:
  --hosts LIST     要跑的机器，逗号或空格分隔（默认 "x86 jetson rk3588"）
  --dir DIR        远端仓库目录（默认 /tmp/keel-gate；不会 -Fresh）
  --no-push        不重新推送代码，复用远端已有目录
  --out FILE       汇总表额外写到 FILE
  --timeout N      单机外层超时秒数（默认 1200）
  -h, --help       显示本帮助

输出列:
  host / arch / build / ctest / asan / xproc / bench / verdict

退出码: 0 全部 PASS；1 有 FAIL / UNREACH / TIMEOUT；2 用法错误。
USAGE_EOF
}

die() {
    printf 'gate_all.sh: %s\n\n' "$*" >&2
    usage >&2
    exit 2
}

info() {
    printf '==> %s\n' "$*" >&2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --hosts)
            [ "$#" -ge 2 ] || die "--hosts 需要一个列表"
            HOSTS=( ${2//,/ } )
            shift
            ;;
        --dir)
            [ "$#" -ge 2 ] || die "--dir 需要一个目录"
            DIR="$2"
            shift
            ;;
        --no-push)
            NO_PUSH=1
            ;;
        --out)
            [ "$#" -ge 2 ] || die "--out 需要一个文件路径"
            OUT="$2"
            shift
            ;;
        --timeout)
            [ "$#" -ge 2 ] || die "--timeout 需要一个秒数"
            HOST_TIMEOUT="$2"
            shift
            ;;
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

if [ "${#HOSTS[@]}" -eq 0 ]; then
    HOSTS=( ${HOSTS_DEFAULT} )
fi

case "${HOST_TIMEOUT}" in
    '' | *[!0-9]*) die "--timeout 需要正整数（收到: ${HOST_TIMEOUT}）" ;;
    0) die "--timeout 必须大于 0" ;;
esac

for host in "${HOSTS[@]}"; do
    case " ${ALLOWED_HOSTS} " in
        *" ${host} "*) ;;
        *) die "不支持的主机: ${host}（可选: ${ALLOWED_HOSTS}）" ;;
    esac
done

[ -f "${ROOT}/scripts/gate.sh" ] || die "找不到 scripts/gate.sh"
[ -f "${ROOT}/scripts/remote.sh" ] || die "找不到 scripts/remote.sh"

# ---------------------------------------------------------------- 远端工具选择
REMOTE_MODE=""
PWSH=""
case "$(uname -s)" in
    Linux* | Darwin*)
        REMOTE_MODE="sh"
        ;;
    *)
        # Git Bash / MSYS / Cygwin：工作站在 Windows，必须走 remote.ps1。
        if [ -f "${ROOT}/scripts/remote.ps1" ]; then
            if command -v powershell >/dev/null 2>&1; then
                PWSH="powershell"
            elif command -v powershell.exe >/dev/null 2>&1; then
                PWSH="powershell.exe"
            fi
            [ -n "${PWSH}" ] && REMOTE_MODE="ps1"
        fi
        [ -n "${REMOTE_MODE}" ] || REMOTE_MODE="sh"
        ;;
esac

# Windows 的 timeout.exe 和 GNU timeout 参数不兼容；只认 GNU 版本。
TIMEOUT_BIN=""
if command -v timeout >/dev/null 2>&1 && timeout --version 2>/dev/null | grep -q 'GNU coreutils'; then
    TIMEOUT_BIN="$(command -v timeout)"
fi

# 构造远端命令数组。CMD 是全局数组，避免用字符串拼接引号。
CMD=()
REMOTE_CMD=()
remote_build_cmd() {
    # $1 = 主机, $2 = "push" 或 "run", $3 = 远端命令（run 时用）
    local host="$1"
    local action="$2"
    local command="$3"
    CMD=()
    if [ -n "${TIMEOUT_BIN}" ]; then
        CMD+=("${TIMEOUT_BIN}" --kill-after=10s "${HOST_TIMEOUT}")
    fi
    if [ "${REMOTE_MODE}" = "ps1" ]; then
        # Git Bash 会把 /tmp/keel-gate 当成 Windows 路径转换；显式关掉。
        CMD+=(env MSYS_NO_PATHCONV=1 MSYS2_ARG_CONV_EXCL='*'
              "${PWSH}" -NoProfile -ExecutionPolicy Bypass
              -File scripts/remote.ps1)
    else
        CMD+=(bash "${ROOT}/scripts/remote.sh")
    fi
    CMD+=(-Target "${host}" -Dir "${DIR}")
    if [ "${action}" = "push" ]; then
        CMD+=(-Push)
    else
        CMD+=(-InRepo -Command "${command}")
    fi
}

run_remote() {
    # 必须在仓库根目录执行：ps1 模式的 -File 用的是相对路径。
    ( cd "${ROOT}" && "${CMD[@]}" )
}

# ---------------------------------------------------------------- 汇总表
HOST_ROWS=()
ARCH_ROWS=()
BUILD_ROWS=()
CTEST_ROWS=()
ASAN_ROWS=()
XPROC_ROWS=()
BENCH_ROWS=()
VERDICT_ROWS=()
FAILED_HOSTS=0

field_line() {
    # $1 = 项目名；从当前 $TABLE 里取第一条形如 "[PASS] item ..." 的行
    printf '%s\n' "${TABLE}" |
        grep -E "^\[[A-Z]+\][[:space:]]+$1([[:space:]]|$)" 2>/dev/null | head -n 1
}

field_state() {
    local line
    line="$(field_line "$1")"
    if [ -z "${line}" ]; then
        printf '%s' "-"
        return
    fi
    printf '%s\n' "${line}" | sed -E 's/^\[([A-Z]+)\].*/\1/'
}

field_detail() {
    local item="$1"
    local line
    line="$(field_line "${item}")"
    if [ -z "${line}" ]; then
        return
    fi
    printf '%s\n' "${line}" | sed -E "s/^\[[A-Z]+\][[:space:]]+${item}([[:space:]]+)?//"
}

ratio_or_state() {
    # ctest / xproc 列优先显示 "48/48"，没有比值时退回 PASS/FAIL。
    local item="$1"
    local detail ratio state
    detail="$(field_detail "${item}")"
    ratio="$(printf '%s\n' "${detail}" | grep -oE '[0-9]+/[0-9]+' 2>/dev/null | head -n 1)"
    if [ -n "${ratio}" ]; then
        printf '%s' "${ratio}"
        return
    fi
    state="$(field_state "${item}")"
    printf '%s' "${state}"
}

printf 'keel gate_all\n' >&2
printf '    hosts : %s\n' "${HOSTS[*]}" >&2
printf '    dir   : %s\n' "${DIR}" >&2
printf '    remote: %s%s\n' "${REMOTE_MODE}" "$([ -n "${TIMEOUT_BIN}" ] && echo " (host timeout ${HOST_TIMEOUT}s)" || echo ' (no GNU timeout)')" >&2

for host in "${HOSTS[@]}"; do
    info "${host}: push"
    PUSH_FAILED=0
    if [ "${NO_PUSH}" -eq 0 ]; then
        remote_build_cmd "${host}" push ""
        if ! run_remote 1>&2; then
            PUSH_FAILED=1
        fi
    else
        printf '    push skipped (--no-push)\n' >&2
    fi

    if [ "${PUSH_FAILED}" -ne 0 ]; then
        info "${host}: push failed, marking UNREACH"
        HOST_ROWS+=("${host}")
        ARCH_ROWS+=("-")
        BUILD_ROWS+=("-")
        CTEST_ROWS+=("-")
        ASAN_ROWS+=("-")
        XPROC_ROWS+=("-")
        BENCH_ROWS+=("-")
        VERDICT_ROWS+=("UNREACH")
        FAILED_HOSTS=$((FAILED_HOSTS + 1))
        continue
    fi

    info "${host}: gate.sh --fast"
    # \$? 和 \$(uname -m) 必须留给远端展开；本地展开会变成 gate_all 自己的值。
    REMOTE_COMMAND="true; bash scripts/gate.sh --fast --out build/gate/summary.txt; echo GATE_EXIT:\$?; echo ARCH:\$(uname -m); cat build/gate/summary.txt"
    remote_build_cmd "${host}" run "${REMOTE_COMMAND}"
    OUTPUT="$(run_remote 2>&1)"
    RC=$?

    # gate.sh 的 stdout 已经是表格，远端命令最后的 cat 只是兜底；两边都会有，
    # 去重后再解析，避免同一行被打印两次。
    TABLE="$(printf '%s\n' "${OUTPUT}" |
        grep -E '^\[(PASS|FAIL|WARN|SKIP)\]|^VERDICT:' |
        awk '!seen[$0]++' || true)"
    ARCH="$(printf '%s\n' "${OUTPUT}" | sed -n 's/^ARCH://p' | tail -n 1)"
    GATE_EXIT="$(printf '%s\n' "${OUTPUT}" | sed -n 's/^GATE_EXIT://p' | tail -n 1)"
    [ -n "${ARCH}" ] || ARCH="-"

    if [ -z "${TABLE}" ]; then
        info "${host}: no gate table (rc=${RC})"
        printf '%s\n' "${OUTPUT}" | tail -n 6 >&2
        HOST_ROWS+=("${host}")
        ARCH_ROWS+=("${ARCH}")
        BUILD_ROWS+=("-")
        CTEST_ROWS+=("-")
        ASAN_ROWS+=("-")
        XPROC_ROWS+=("-")
        BENCH_ROWS+=("-")
        if [ "${RC}" -eq 124 ] || [ "${RC}" -eq 137 ]; then
            VERDICT_ROWS+=("TIMEOUT")
        else
            VERDICT_ROWS+=("UNREACH")
        fi
        FAILED_HOSTS=$((FAILED_HOSTS + 1))
        continue
    fi

    VERDICT_TEXT="$(printf '%s\n' "${TABLE}" | sed -n 's/^VERDICT:[[:space:]]*//p' | head -n 1)"
    case "${VERDICT_TEXT}" in
        FAIL*) VERDICT="FAIL" ;;
        PASS*) VERDICT="PASS" ;;
        *) VERDICT="ERR" ;;
    esac
    # 表格说 PASS 但进程退出码非 0：以进程退出码为准，不让脚本自身崩溃被当成绿。
    if [ "${VERDICT}" = "PASS" ] && [ -n "${GATE_EXIT}" ] && [ "${GATE_EXIT}" -ne 0 ]; then
        VERDICT="FAIL"
    fi
    if [ "${VERDICT}" != "PASS" ]; then
        FAILED_HOSTS=$((FAILED_HOSTS + 1))
    fi

    printf '%s\n' "${TABLE}" | sed 's/^/    /' >&2

    HOST_ROWS+=("${host}")
    ARCH_ROWS+=("${ARCH}")
    BUILD_ROWS+=("$(field_state build)")
    CTEST_ROWS+=("$(ratio_or_state ctest)")
    ASAN_ROWS+=("$(field_state asan)")
    XPROC_ROWS+=("$(ratio_or_state xproc)")
    BENCH_ROWS+=("$(field_state bench)")
    VERDICT_ROWS+=("${VERDICT}")
done

print_summary() {
    local i
    printf '%-9s %-9s %-6s %-7s %-6s %-6s %-7s %s\n' \
        host arch build ctest asan xproc bench verdict
    for i in "${!HOST_ROWS[@]}"; do
        printf '%-9s %-9s %-6s %-7s %-6s %-6s %-7s %s\n' \
            "${HOST_ROWS[$i]}" \
            "${ARCH_ROWS[$i]}" \
            "${BUILD_ROWS[$i]:--}" \
            "${CTEST_ROWS[$i]:--}" \
            "${ASAN_ROWS[$i]:--}" \
            "${XPROC_ROWS[$i]:--}" \
            "${BENCH_ROWS[$i]:--}" \
            "${VERDICT_ROWS[$i]:--}"
    done
}

SUMMARY_FILE="${ROOT}/build/gate/all-summary.txt"
mkdir -p "$(dirname "${SUMMARY_FILE}")" 2>/dev/null || true
print_summary | tee "${SUMMARY_FILE}"

if [ -n "${OUT}" ]; then
    mkdir -p "$(dirname "${OUT}")" 2>/dev/null || true
    if [ ! "${SUMMARY_FILE}" -ef "${OUT}" ]; then
        cp "${SUMMARY_FILE}" "${OUT}" || printf 'gate_all.sh: 无法写 --out %s\n' "${OUT}" >&2
    fi
fi

if [ "${FAILED_HOSTS}" -gt 0 ]; then
    printf '\n%d 台机器未通过/未连上\n' "${FAILED_HOSTS}" >&2
    exit 1
fi
exit 0
