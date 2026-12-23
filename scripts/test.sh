#!/usr/bin/env bash
# 把工作区推到 Linux 测试机并在那里跑完整测试（scripts/remote.sh 的封装）。
#
# 三步：
#   1. tar + scp 工作区到 <远端目录>              （remote.sh -Push）
#   2. ssh 进去执行 bash scripts/build_linux.sh    （可带 --clean/--asan/--fast/--list）
#   3. 把远端退出码原样返回
#
# 测试机（脚本内 Targets 表，可用环境变量覆盖密码：
# KEEL_SSH_PASSWORD 或 KEEL_SSH_PASSWORD_<TARGET>）：
#   x86      x86_64, 16 核, g++13, cmake 3.28   /home/breton
#   jetson   aarch64, 14 核, g++13, cmake 3.28  /home/nvidia
#   rk3588   aarch64,  8 核, g++11, cmake 3.22  /home/orangepi
#   host171  物理机工作机，只做用户目录短测试
#
# 用法（仓库根目录）:
#   bash scripts/test.sh
#   bash scripts/test.sh -t rk3588
#   bash scripts/test.sh --clean -j 2
#   bash scripts/test.sh --asan --fast
#   bash scripts/test.sh --list
#   bash scripts/test.sh -d /tmp/keel-lin-build
#
# 退出码: 0 = 远端构建 + 全部测试通过；其它 = ssh/构建/测试的退出码。

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
REMOTE_SH="${ROOT}/scripts/remote.sh"

TARGET="x86"
DIR="/tmp/keel-test"
JOBS=2 # 测试机是共享的，别默认打满
ASAN=0
FAST=0
CLEAN=0
FRESH=0
LIST=0
DOCS=0
PUSH=1

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/test.sh [选项]

运行:
  -t, --target T   测试机：x86（默认）| jetson | rk3588 | host171
  -d, --dir DIR    远端目录（默认 /tmp/keel-test；/ 开头按绝对路径）
  -j, --jobs N     远端构建并行度（默认 2；0 = nproc）
  --asan           Debug + ASan/UBSan（build_linux.sh --asan）
  --fast           ctest 只跑 -L fast
  --clean          远端先删构建目录（build_linux.sh --clean）
  --fresh          Push 前先删远端仓库目录
  --list           只列出远端注册的 ctest 测试
  --with-docs      测试之后额外跑 tools/check_docs.py、check_metrics.py、check_measured.py
  --no-push        跳过 Push（复用上次推上去的代码）
  -h, --help       显示本帮助

环境变量:
  KEEL_SSH_PASSWORD / KEEL_SSH_PASSWORD_<TARGET>   见 scripts/remote.sh
USAGE_EOF
}

die() {
    printf 'test.sh: %s\n\n' "$*" >&2
    usage >&2
    exit 2
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        -t | --target)
            [ "$#" -ge 2 ] || die "$1 需要一个目标"
            TARGET="$2"
            shift
            ;;
        -d | --dir)
            [ "$#" -ge 2 ] || die "$1 需要一个目录"
            DIR="$2"
            shift
            ;;
        -j | --jobs)
            [ "$#" -ge 2 ] || die "$1 需要一个并行度"
            JOBS="$2"
            shift
            ;;
        --asan) ASAN=1 ;;
        --fast) FAST=1 ;;
        --clean) CLEAN=1 ;;
        --fresh) FRESH=1 ;;
        --list) LIST=1 ;;
        --with-docs) DOCS=1 ;;
        --no-push) PUSH=0 ;;
        -h | --help)
            usage
            exit 0
            ;;
        *) die "未知参数: $1" ;;
    esac
    shift
done

case "${TARGET}" in
    x86 | jetson | rk3588 | host171) ;;
    *) die "不支持的目标: ${TARGET}（x86 | jetson | rk3588 | host171）" ;;
esac

case "${JOBS}" in
    '' | *[!0-9]*) die "-j 需要非负整数（收到: ${JOBS}）" ;;
esac

# 远端仓库要拼成绝对路径：/ 开头直接用，否则相对远端 $HOME。
# 先问出远端 $HOME（也顺便验证了连通性与凭据）。
REMOTE_HOME="$(bash "${REMOTE_SH}" -Target "${TARGET}" -Command 'echo $HOME' 2>/dev/null |
    grep '^/' | head -n 1)"
[ -n "${REMOTE_HOME}" ] || {
    printf 'FAILED: 无法解析远端 $HOME（网络/凭据？）\n' >&2
    exit 1
}
case "${DIR}" in
    /*) REMOTE_REPO="${DIR}" ;;
    *) REMOTE_REPO="${REMOTE_HOME}/${DIR}" ;;
esac

info() { printf '==> %s\n' "$*"; }

printf 'keel remote test run\n'
printf '    target      : %s\n' "${TARGET}"
printf '    remote repo : %s\n' "${REMOTE_REPO}"
printf '    local repo  : %s\n' "${ROOT}"
MODE="release"
if [ "${LIST}" -eq 1 ]; then
    MODE="list tests"
elif [ "${ASAN}" -eq 1 ]; then
    MODE="debug + ASan/UBSan"
fi
if [ "${FAST}" -eq 1 ]; then MODE="${MODE}, fast subset"; else MODE="${MODE}, full suite"; fi
if [ "${CLEAN}" -eq 1 ]; then MODE="${MODE}, clean build"; fi
printf '    mode        : %s\n' "${MODE}"

if [ "${PUSH}" -eq 1 ]; then
    info "push workspace to ${TARGET}:${DIR}"
    PUSH_ARGS=(-Target "${TARGET}" -Dir "${DIR}" -Push)
    if [ "${FRESH}" -eq 1 ]; then
        PUSH_ARGS+=(-Fresh)
    fi
    if ! bash "${REMOTE_SH}" "${PUSH_ARGS[@]}"; then
        printf 'FAILED: push\n' >&2
        exit 1
    fi
else
    printf '    push skipped (--no-push)\n'
fi

BUILD_FLAGS=()
if [ "${CLEAN}" -eq 1 ]; then BUILD_FLAGS+=(--clean); fi
if [ "${ASAN}" -eq 1 ]; then BUILD_FLAGS+=(--asan); fi
if [ "${JOBS}" -gt 0 ]; then BUILD_FLAGS+=(--jobs "${JOBS}"); fi
if [ "${FAST}" -eq 1 ]; then BUILD_FLAGS+=(--fast); fi

BUILD_SCRIPT="${REMOTE_REPO}/scripts/build_linux.sh"
# 测试机的登录 profile 会吞掉第一条命令的参数；加个无害的 `true;` 让真正的
# 命令落到第二位。绝对路径是因为 profile 劫持了 cd，不能靠 -InRepo。
if [ "${LIST}" -eq 1 ]; then
    REMOTE_COMMAND="true; bash ${BUILD_SCRIPT} --list"
    STEP="list remote tests"
else
    REMOTE_COMMAND="true; bash ${BUILD_SCRIPT}"
    if [ "${#BUILD_FLAGS[@]}" -gt 0 ]; then
        REMOTE_COMMAND="${REMOTE_COMMAND} ${BUILD_FLAGS[*]}"
    fi
    STEP="remote build + ctest"
    if [ "${DOCS}" -eq 1 ]; then
        REMOTE_COMMAND="${REMOTE_COMMAND} && python3 ${REMOTE_REPO}/tools/check_docs.py ${REMOTE_REPO} && python3 ${REMOTE_REPO}/tools/check_metrics.py ${REMOTE_REPO} && python3 ${REMOTE_REPO}/tools/check_measured.py ${REMOTE_REPO}"
        STEP="remote build + ctest + docs/metrics"
    fi
fi

info "${STEP}"
printf '    %s\n' "${REMOTE_COMMAND}"

START=$(date +%s)
bash "${REMOTE_SH}" -Target "${TARGET}" -Dir "${DIR}" -Command "${REMOTE_COMMAND}"
CODE=$?
ELAPSED=$(($(date +%s) - START))

printf '%s\n' '--------------------------------------------------------------------'
if [ "${CODE}" -eq 0 ]; then
    printf 'PASS: %s OK in %ss\n' "${TARGET}" "${ELAPSED}"
    printf '  repo: %s\n' "${REMOTE_REPO}"
    exit 0
fi
printf 'FAIL: %s exited %s after %ss\n' "${TARGET}" "${CODE}" "${ELAPSED}" >&2
printf '  re-run: bash scripts/remote.sh -Target %s -Dir %s -Command "%s"\n' \
    "${TARGET}" "${DIR}" "${REMOTE_COMMAND}" >&2
exit "${CODE}"
