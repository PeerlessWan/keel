#!/usr/bin/env bash
# Keel sanitizer 全量入口：ASan+UBSan / TSan。
#
# 用法:
#   bash scripts/sanitize.sh                 # 依次跑 ASan+UBSan（全量）与 TSan（并发子集）
#   bash scripts/sanitize.sh --asan          # 只跑 ASan+UBSan（地址 + 未定义行为）
#   bash scripts/sanitize.sh --tsan          # 只跑 TSan（线程竞争）
#   bash scripts/sanitize.sh --all           # 同默认
#   bash scripts/sanitize.sh --asan --tsan   # 同上（显式）
#
# 选项:
#   --jobs N             编译并行度（默认 nproc）
#   --build-dir DIR      构建根目录（默认 build/sanitize；ASan/TSan 各一个子目录）
#   --asan-filter REGEX  ASan 只跑匹配的 ctest 测试（默认全量 46 个）
#   --tsan-tests "LIST"  TSan 要跑的测试名（空格分隔；默认见下）
#   --tsan-all           TSan 跑**全部** 46 个测试（ctest -E soak_test + 缩短的 soak）
#   --soak-minutes N     TSan 下 soak_test 的时长（默认 0.5 分钟，避免长跑）
#   --no-build           复用已有构建，只重跑测试
#   --no-setarch         不自动用 setarch -R 关 ASLR（TSan 用）
#   -h, --help           显示帮助
#
# 退出码: 0 全部通过；1 有 sanitizer 报告 / 测试失败；2 用法错误。
#
# 说明（重要）:
#   * ASan 与 TSan 必须分开构建：两套 runtime 不能共存于同一个可执行文件。
#   * UBSan 用 -fno-sanitize-recover=all 编译（见 CMakeLists.txt），任何一条
#     runtime error 都会让进程直接失败，不会被"打印后继续"掩盖。
#   * TSan 在开启了高熵 ASLR 的新内核上需要 `setarch $(uname -m) -R` 关闭
#     地址随机化，否则 runtime 会在启动时 FATAL: unexpected memory mapping。
#     脚本默认检测并自动加这层包装（可用 --no-setarch 关掉）。
#   * 这里**没有**任何 suppression 文件：ASan/TSan 的每一条报告都要能归因到
#     真问题或已被论证的误报（见 docs/30-sanitizers.md）。
#   * TSan 构建曾经编译不过：GCC 的 TSan 仪器化不支持 std::atomic_thread_fence，
#     `-Werror` 下直接 -Werror=tsan。ring.h / discovery.h 的 seqlock 屏障因此改为
#     走 include/keel/detail/seqlock_barrier.h（TSan 下是等价的 acq_rel RMW），
#     载荷拷贝在 TSan 下走 relaxed 原子。理由与代价见该头文件与报告 §5。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="$(nproc 2>/dev/null || echo 4)"
BUILD_ROOT="${ROOT}/build/sanitize"
RUN_ASAN=0
RUN_TSAN=0
ASAN_FILTER=""
TSAN_TESTS="ring_test borrow_test param_test metrics_test scheduler_test let_test service_test discovery_test loan_test supervisor_test soak_test"
SOAK_MINUTES="0.5"
DO_BUILD=1
USE_SETARCH=1
TSAN_ALL=0

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/sanitize.sh [选项]

  (无参数)             跑 ASan+UBSan 全量，再跑 TSan 并发子集
  --asan               只跑 ASan+UBSan
  --tsan               只跑 TSan
  --all                两个都跑
  --jobs N             编译并行度
  --build-dir DIR      构建根目录（默认 build/sanitize）
  --asan-filter REGEX  ASan 只跑匹配的 ctest 测试
  --tsan-tests "LIST"  TSan 测试列表（空格分隔）
  --tsan-all           TSan 跑全部测试（soak 仍按 --soak-minutes 缩短）
  --soak-minutes N     TSan 下 soak_test 的时长（分钟，默认 0.5）
  --no-build           只重跑测试，不重新构建
  --no-setarch         TSan 不自动用 setarch -R 关 ASLR
  -h, --help           显示本帮助

产物:
  <build-dir>/asan/   ASan+UBSan 构建（Debug）
  <build-dir>/tsan/   TSan 构建（Debug）
  <build-dir>/*.log   完整构建/测试日志
USAGE_EOF
}

die() {
    printf '\n[FAIL] %s\n' "$*" >&2
    exit 2
}

info() {
    printf '==> %s\n' "$*"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --asan) RUN_ASAN=1 ;;
        --tsan) RUN_TSAN=1 ;;
        --all) RUN_ASAN=1; RUN_TSAN=1 ;;
        --jobs|-j)
            [ "$#" -ge 2 ] || die "$1 需要一个正整数参数"
            JOBS="$2"; shift
            ;;
        --jobs=*) JOBS="${1#*=}" ;;
        --build-dir)
            [ "$#" -ge 2 ] || die "--build-dir 需要一个目录"
            BUILD_ROOT="$2"; shift
            ;;
        --build-dir=*) BUILD_ROOT="${1#*=}" ;;
        --asan-filter)
            [ "$#" -ge 2 ] || die "--asan-filter 需要一个正则"
            ASAN_FILTER="$2"; shift
            ;;
        --asan-filter=*) ASAN_FILTER="${1#*=}" ;;
        --tsan-tests)
            [ "$#" -ge 2 ] || die "--tsan-tests 需要测试名列表"
            TSAN_TESTS="$2"; shift
            ;;
        --tsan-tests=*) TSAN_TESTS="${1#*=}" ;;
        --soak-minutes)
            [ "$#" -ge 2 ] || die "--soak-minutes 需要一个数字"
            SOAK_MINUTES="$2"; shift
            ;;
        --soak-minutes=*) SOAK_MINUTES="${1#*=}" ;;
        --tsan-all) TSAN_ALL=1 ;;
        --no-build) DO_BUILD=0 ;;
        --no-setarch) USE_SETARCH=0 ;;
        -h|--help) usage; exit 0 ;;
        *)
            printf '未知参数: %s\n\n' "$1" >&2
            usage >&2
            exit 2
            ;;
    esac
    shift
done

if [ "${RUN_ASAN}" -eq 0 ] && [ "${RUN_TSAN}" -eq 0 ]; then
    RUN_ASAN=1
    RUN_TSAN=1
fi

case "${JOBS}" in
    ''|*[!0-9]*) die "--jobs 需要正整数（收到: ${JOBS}）" ;;
    0) die "--jobs 必须大于 0" ;;
esac

if [ ! -f "${ROOT}/CMakeLists.txt" ]; then
    die "找不到仓库根目录（${ROOT}/CMakeLists.txt）"
fi
mkdir -p "${BUILD_ROOT}" || die "无法创建 ${BUILD_ROOT}"

# TSan 在 kernel 6.5+ 的高熵 ASLR 下需要关 ASLR；先探测再决定是否包一层。
SETARCH_CMD=()
if [ "${USE_SETARCH}" -eq 1 ] && command -v setarch >/dev/null 2>&1; then
    if setarch "$(uname -m)" -R true >/dev/null 2>&1; then
        SETARCH_CMD=(setarch "$(uname -m)" -R)
    else
        info "setarch -R 不可用（容器 seccomp？），TSan 若报 unexpected memory mapping 请手工处理"
    fi
fi

configure_and_build() {
    # $1 = 构建目录, $2 = sanitize 列表, $3 = 日志前缀
    local dir="$1"
    local sanitize="$2"
    local tag="$3"
    local log="${BUILD_ROOT}/${tag}-build.log"

    info "configure + build ${tag} (-fsanitize=${sanitize}) -> ${dir}"
    if ! cmake -S "${ROOT}" -B "${dir}" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DKEEL_SANITIZERS=ON \
        -DKEEL_SANITIZE="${sanitize}" \
        -DKEEL_WERROR=ON >"${log}" 2>&1; then
        printf '\n[FAIL] %s configure 失败；日志末尾：\n' "${tag}" >&2
        tail -40 "${log}" >&2
        return 1
    fi
    if ! cmake --build "${dir}" -j "${JOBS}" >>"${log}" 2>&1; then
        printf '\n[FAIL] %s 编译失败；日志末尾：\n' "${tag}" >&2
        tail -60 "${log}" >&2
        return 1
    fi
    return 0
}

run_ctest() {
    # $1 = 构建目录, $2 = 标签, $3 = 环境前缀, 其余 = 完整命令
    local dir="$1"
    local tag="$2"
    local envs="$3"
    shift 3
    local log="${BUILD_ROOT}/${tag}-test.log"

    info "ctest ${tag}"
    printf '    env: %s\n' "${envs}"
    printf '    ctest %s\n' "$*"
    # shellcheck disable=SC2086  # env 前缀需要分词
    if ! env ${envs} "$@" >"${log}" 2>&1; then
        printf '\n[FAIL] %s 测试失败；完整日志：%s\n' "${tag}" "${log}" >&2
        # printf 的第一个参数不能被当成选项：以 '-' 开头的格式串要写成 '%s' + 参数。
        printf '%s\n' '---- 末尾 120 行 ----' >&2
        tail -120 "${log}" >&2
        return 1
    fi
    tail -5 "${log}"
    return 0
}

ASAN_ENV="ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1"
TSAN_ENV="TSAN_OPTIONS=halt_on_error=1:history_size=7:second_deadlock_stack=1"

FAILED=0

if [ "${RUN_ASAN}" -eq 1 ]; then
    dir="${BUILD_ROOT}/asan"
    if [ "${DO_BUILD}" -eq 1 ]; then
        configure_and_build "${dir}" "address,undefined" "asan" || exit 1
    fi
    ctest_args=(ctest --test-dir "${dir}" --output-on-failure --no-tests=error -j1)
    if [ -n "${ASAN_FILTER}" ]; then
        ctest_args+=(-R "${ASAN_FILTER}")
    fi
    # 全量（46 个）；不并发，避免多个进程同时抢共享内存段名与 CPU。
    run_ctest "${dir}" "asan" "${ASAN_ENV}" "${ctest_args[@]}" || FAILED=1
fi

if [ "${RUN_TSAN}" -eq 1 ]; then
    dir="${BUILD_ROOT}/tsan"
    if [ "${DO_BUILD}" -eq 1 ]; then
        configure_and_build "${dir}" "thread" "tsan" || exit 1
    fi
    # --tsan-all：先让 ctest 跑掉除 soak 之外的所有测试（soak 要单独传时长）。
    # ctest 自己按注册顺序串行跑，每个测试的超时属性仍然生效。
    if [ "${TSAN_ALL}" -eq 1 ]; then
        ctest_args=(ctest --test-dir "${dir}" --output-on-failure --no-tests=error -j1
                    -E 'soak_test')
        # setarch 必须包住 **ctest 本身**：TSan 二进制在启动时就要看到
        # ADDR_NO_RANDOMIZE，而 personality 只影响被 exec 的那个进程及其子进程。
        # 只包单个测试是不够的（ctest 拉起的每个子进程都得继承这个 personality）。
        if [ "${#SETARCH_CMD[@]}" -gt 0 ]; then
            ctest_args=("${SETARCH_CMD[@]}" "${ctest_args[@]}")
        fi
        info "TSan 全量（soak_test 除外，见下）"
        run_ctest "${dir}" "tsan-all" "${TSAN_ENV}" "${ctest_args[@]}" || FAILED=1
        TSAN_TESTS="soak_test"
    fi
    # soak_test 默认 2 分钟；sanitizer 下用 --soak-minutes 缩短，其余照常。
    # 逐个跑（不用 ctest）以便给 soak_test 传参；每个测试单独一份日志。
    info "TSan 测试: ${TSAN_TESTS}"
    info "soak_test 时长: ${SOAK_MINUTES} 分钟"
    for t in ${TSAN_TESTS}; do
        log="${BUILD_ROOT}/tsan-${t}.log"
        if [ ! -x "${dir}/${t}" ]; then
            printf '\n[FAIL] %s：找不到可执行文件 %s（测试名写错或没编出来？）\n' \
                "${t}" "${dir}/${t}" >&2
            FAILED=1
            continue
        fi
        cmd=("${dir}/${t}")
        if [ "${t}" = "soak_test" ]; then
            cmd+=("--minutes" "${SOAK_MINUTES}")
        fi
        if [ "${#SETARCH_CMD[@]}" -gt 0 ]; then
            cmd=("${SETARCH_CMD[@]}" "${cmd[@]}")
        fi
        printf '\n--- %s ---\n' "${t}"
        # shellcheck disable=SC2086
        if env ${TSAN_ENV} "${cmd[@]}" >"${log}" 2>&1; then
            tail -3 "${log}"
        else
            printf '\n[FAIL] %s（日志：%s）\n' "${t}" "${log}" >&2
            tail -80 "${log}" >&2
            FAILED=1
        fi
    done
fi

if [ "${FAILED}" -ne 0 ]; then
    printf '\n[FAIL] sanitizer 运行有失败；日志目录：%s\n' "${BUILD_ROOT}" >&2
    exit 1
fi
info "sanitizer 全部通过"
