#!/usr/bin/env bash
# Keel Linux 构建与测试入口（Linux-first）。
#
# 本仓库只支持 Linux。要推到自建测试机上跑，用 scripts/test.sh（内部调
# scripts/remote.sh 做 tar/scp/ssh）；格式化检查用 scripts/check-style.sh。
#
# 用法:
#   bash scripts/build_linux.sh                  # configure + build + 全部 ctest
#   bash scripts/build_linux.sh --clean          # 先删构建目录再走全套
#   bash scripts/build_linux.sh --configure-only # 只 configure
#   bash scripts/build_linux.sh --build          # 只 configure(按需) + build
#   bash scripts/build_linux.sh --test           # 只 ctest（构建目录不存在会先 configure）
#   bash scripts/build_linux.sh --asan           # Debug + ASan/UBSan，独立目录 build/linux-asan
#   bash scripts/build_linux.sh --fast           # ctest 只跑 -L fast
#   bash scripts/build_linux.sh --list           # 列出所有 ctest 测试与标签
#   bash scripts/build_linux.sh --jobs 8         # 并行度
#   bash scripts/build_linux.sh --target keel_c  # 只构建某个目标（可重复）
#   bash scripts/build_linux.sh -- --fresh-arg   # `--` 之后的参数原样传给 cmake configure
#
# 退出码: 0 成功；1 构建/测试失败；2 用法错误。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

JOBS="$(nproc 2>/dev/null || echo 4)"
BUILD_TYPE="Release"
BUILD_DIR=""
ASAN=0
MODE="all"
CLEAN=0
FAST=0
PASSTHROUGH=()
TARGETS=()

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/build_linux.sh [选项] [-- cmake 额外参数...]

步骤:
  (默认)             configure + build + ctest（全量）
  --configure-only   只 configure
  --build            按需 configure + build，不跑测试
  --test             按需 configure + ctest，不重新 build
  --clean            先删除构建目录，再走所选步骤
  --list             列出已注册的测试、标签和 fast 子集（必要时先 configure）

构建:
  --asan             Debug + -fsanitize=address,undefined（默认目录 build/linux-asan）
  --debug            CMAKE_BUILD_TYPE=Debug（默认 Release）
  --release          CMAKE_BUILD_TYPE=Release（默认）
  --jobs N, -j N     并行度（默认 nproc）
  --target X         只构建目标 X；可重复，如 --target keel_pal --target keel_c
  --build-dir DIR    指定构建目录（默认 build/linux，--asan 时为 build/linux-asan）

测试:
  --fast             ctest 只跑 -L fast（跳过 soak/fuzz/stress/bench 等慢测试）

其它:
  -h, --help         显示本帮助

环境变量:
  KEEL_BUILD_DIR     等价于 --build-dir
  CXX                传给 CMake 的 C++ 编译器；未指定时由 CMake 选择

示例:
  bash scripts/build_linux.sh --clean --jobs 14
  bash scripts/build_linux.sh --asan --fast
  bash scripts/build_linux.sh --list
  bash scripts/build_linux.sh --build --target keel_c
USAGE_EOF
}

die() {
    printf '\n[FAIL] %s\n' "$*" >&2
    exit 1
}

info() {
    printf '==> %s\n' "$*"
}

oneline() {
    # 只取第一行，避免把 --version 的多行输出塞进横幅。
    "$@" 2>/dev/null | head -n 1
}

if [ -n "${KEEL_BUILD_DIR:-}" ] && [ -z "${BUILD_DIR}" ]; then
    BUILD_DIR="${KEEL_BUILD_DIR}"
fi

while [ "$#" -gt 0 ]; do
    case "$1" in
        --clean)          CLEAN=1 ;;
        --asan)           ASAN=1; BUILD_TYPE="Debug" ;;
        --debug)          BUILD_TYPE="Debug" ;;
        --release)        BUILD_TYPE="Release" ;;
        --configure-only) MODE="configure" ;;
        --configure)      MODE="configure" ;;
        --build)          MODE="build" ;;
        --test)           MODE="test" ;;
        --list)           MODE="list" ;;
        --fast)           FAST=1 ;;
        -j | --jobs)
            [ "$#" -ge 2 ] || die "$1 需要一个正整数参数"
            JOBS="$2"
            shift
            ;;
        -j*)
            JOBS="${1#-j}"
            ;;
        --jobs=*)
            JOBS="${1#*=}"
            ;;
        --target)
            [ "$#" -ge 2 ] || die "--target 需要一个目标名"
            TARGETS+=("$2")
            shift
            ;;
        --target=*)
            TARGETS+=("${1#*=}")
            ;;
        --build-dir)
            [ "$#" -ge 2 ] || die "--build-dir 需要一个目录"
            BUILD_DIR="$2"
            shift
            ;;
        --build-dir=*)
            BUILD_DIR="${1#*=}"
            ;;
        -h | --help)
            usage
            exit 0
            ;;
        --)
            shift
            while [ "$#" -gt 0 ]; do
                PASSTHROUGH+=("$1")
                shift
            done
            break
            ;;
        *)
            printf '未知参数: %s\n\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

case "${JOBS}" in
    '' | *[!0-9]*) die "--jobs 需要正整数（收到: ${JOBS}）" ;;
    0) die "--jobs 必须大于 0" ;;
esac

if [ -z "${BUILD_DIR}" ]; then
    if [ "${ASAN}" -eq 1 ]; then
        BUILD_DIR="${ROOT}/build/linux-asan"
    else
        BUILD_DIR="${ROOT}/build/linux"
    fi
fi

if [ "${ASAN}" -eq 1 ] && [ "${BUILD_TYPE}" != "Debug" ]; then
    die "--asan 需要 Debug 构建（不要同时传 --release）"
fi

# 指定 --target 时只构建该目标：跑全量 ctest 会因为其它二进制没构建而失败。
if [ "${#TARGETS[@]}" -gt 0 ] && [ "${MODE}" = "all" ]; then
    MODE="build"
fi

CTEST_FILTER=()
if [ "${FAST}" -eq 1 ]; then
    CTEST_FILTER=(-L fast)
fi

# ---------------------------------------------------------------- 横幅
info "keel Linux-first build"
printf '    root      : %s\n' "${ROOT}"
printf '    build dir : %s\n' "${BUILD_DIR}"
printf '    build type: %s%s\n' "${BUILD_TYPE}" "$([ "${ASAN}" -eq 1 ] && echo ' (+ASan/UBSan)' || true)"
printf '    jobs      : %s\n' "${JOBS}"
printf '    compiler  : %s\n' "$(oneline "${CXX:-c++}" --version || echo 'n/a')"
printf '    cmake     : %s\n' "$(oneline cmake --version || echo 'n/a')"
if [ "${#TARGETS[@]}" -gt 0 ]; then
    printf '    targets   : %s\n' "${TARGETS[*]}"
fi

cd "${ROOT}" || die "无法进入仓库根目录 ${ROOT}"

keel_configure() {
    local args=(-S "${ROOT}" -B "${BUILD_DIR}" "-DCMAKE_BUILD_TYPE=${BUILD_TYPE}")
    local log
    if [ "${ASAN}" -eq 1 ]; then
        args+=(-DKEEL_SANITIZERS=ON)
    fi
    if [ "${#PASSTHROUGH[@]}" -gt 0 ]; then
        args+=("${PASSTHROUGH[@]}")
    fi

    info "configure"
    printf '    cmake %s\n' "${args[*]}"
    if ! cmake "${args[@]}"; then
        printf '\n[FAIL] CMake configure 失败\n' >&2
        printf '  构建目录: %s\n' "${BUILD_DIR}" >&2
        printf '  复现命令: cmake %s\n' "${args[*]}" >&2
        for log in "${BUILD_DIR}/CMakeFiles/CMakeConfigureLog.yaml" \
                   "${BUILD_DIR}/CMakeFiles/CMakeError.log"; do
            if [ -f "${log}" ]; then
                printf '\n  ---- %s（最后 30 行）----\n' "${log}" >&2
                tail -n 30 "${log}" >&2
            fi
        done
        exit 1
    fi
}

keel_build() {
    local args=(--build "${BUILD_DIR}" -j "${JOBS}")
    local target
    for target in "${TARGETS[@]}"; do
        args+=(--target "${target}")
    done

    info "build (-j${JOBS})"
    if ! cmake "${args[@]}"; then
        printf '\n[FAIL] 编译失败\n' >&2
        printf '  构建目录: %s\n' "${BUILD_DIR}" >&2
        printf '  复现命令: cmake --build %s -j 1%s\n' \
            "${BUILD_DIR}" \
            "$([ "${#TARGETS[@]}" -gt 0 ] && printf ' --target %s' "${TARGETS[*]}")" >&2
        printf '  提示: 上面的错误会指出 <文件>:<行>:<列>；-j1 重跑可避免并行输出交错。\n' >&2
        exit 1
    fi
}

keel_test() {
    if [ ! -f "${BUILD_DIR}/CTestTestfile.cmake" ]; then
        printf '\n[FAIL] %s 里没有 CTestTestfile.cmake（还没 configure？）\n' \
            "${BUILD_DIR}" >&2
        printf '  先运行: bash scripts/build_linux.sh --clean\n' >&2
        exit 1
    fi

    local args=(--test-dir "${BUILD_DIR}" --output-on-failure --no-tests=error)
    if [ "${#CTEST_FILTER[@]}" -gt 0 ]; then
        args+=("${CTEST_FILTER[@]}")
    fi

    if [ "${FAST}" -eq 1 ]; then
        info "ctest -L fast"
    else
        info "ctest (full)"
    fi
    if ! ctest "${args[@]}"; then
        printf '\n[FAIL] 测试失败\n' >&2
        printf '  只重跑失败的测试: ctest --test-dir %s --rerun-failed --output-on-failure\n' \
            "${BUILD_DIR}" >&2
        printf '  完整日志: %s/Testing/Temporary/LastTest.log\n' "${BUILD_DIR}" >&2
        printf '  单独调试: ctest --test-dir %s -R <测试名> -V\n' "${BUILD_DIR}" >&2
        exit 1
    fi
}

keel_list() {
    if [ ! -f "${BUILD_DIR}/CTestTestfile.cmake" ]; then
        keel_configure
    fi

    info "已注册的 ctest 测试（${BUILD_DIR}）"
    # 未构建时 ctest -N 会为每个测试打印一大段 "Could not find executable"，
    # 这里只保留测试行与总数。
    ctest --test-dir "${BUILD_DIR}" -N 2>/dev/null |
        grep -E '^[[:space:]]*Test[[:space:]]+#[0-9]+:|^Total Tests:' || true

    printf '\n==> labels\n'
    ctest --test-dir "${BUILD_DIR}" --print-labels 2>/dev/null |
        grep -v '^Internal ctest changing into directory:' || true

    printf '\n==> fast 子集（ctest -L fast）\n'
    ctest --test-dir "${BUILD_DIR}" -N -L fast 2>/dev/null |
        grep -E '^[[:space:]]*Test[[:space:]]+#[0-9]+:|^Total Tests:' || true
}

if [ "${CLEAN}" -eq 1 ]; then
    case "${BUILD_DIR}" in
        "" | / | /tmp | /tmp/ | /home | /home/ | /usr | /usr/ | /var | /var/ | \
        "${ROOT}" | "${ROOT}/" | "${HOME:-/__none__}" | "${HOME:-/__none__}/")
            die "拒绝删除危险路径: '${BUILD_DIR}'（--build-dir 不能指向根目录、仓库根或 home）"
            ;;
    esac
    info "clean: 删除 ${BUILD_DIR}"
    rm -rf "${BUILD_DIR}"
fi

case "${MODE}" in
    configure)
        keel_configure
        ;;
    build)
        if [ ! -f "${BUILD_DIR}/CMakeCache.txt" ]; then
            keel_configure
        fi
        keel_build
        ;;
    test)
        if [ ! -f "${BUILD_DIR}/CMakeCache.txt" ]; then
            keel_configure
        fi
        keel_test
        ;;
    list)
        keel_list
        ;;
    all)
        keel_configure
        keel_build
        keel_test
        ;;
    *)
        die "内部错误：未知模式 ${MODE}"
        ;;
esac

info "done"
