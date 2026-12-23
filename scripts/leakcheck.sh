#!/usr/bin/env bash
# Keel 泄漏检查入口（Linux/POSIX）。
#
# 为什么不再自建 CRT 调试堆：项目已放弃 Windows，`_CrtMemCheckpoint` 那套在
# Linux 上不存在。这里的策略是**两层**：
#
#   1. ASan/LSan 构建（权威口径）：`-fsanitize=address` 自带分配器与退出期泄漏
#      扫描，能定位到分配点（file:line），比任何自建差分都可靠。这是主判定。
#   2. Release 构建（常驻口径）：`leak_test` 用 mallinfo2 做堆差分 + /dev/shm 段
#      探测 + /proc/self/fd 计数。它能跑在普通构建里（CI 的 ctest 就是这一层），
#      抓的是"净增长 / 段没回收 / fd 没关"，不需要额外插桩。
#
# 两个构建各跑一次 `leak_test --leak-canary`（故意漏 64 KiB）。这一步不能省：
# 检测器要是根本没生效，正常的"0 泄漏"和"漏了但没报"在输出上完全一样。
#
# 用法:
#   bash scripts/leakcheck.sh                # ASan + Release 两套都跑
#   bash scripts/leakcheck.sh --asan         # 只跑 ASan
#   bash scripts/leakcheck.sh --release      # 只跑 Release（mallinfo2 差分）
#   bash scripts/leakcheck.sh --valgrind     # 额外用 valgrind memcheck 复核一遍
#   bash scripts/leakcheck.sh --build-dir DIR --jobs N
#   bash scripts/leakcheck.sh --clean        # 先删两个构建目录
#
# 退出码: 0 全部通过；1 有检查失败；2 用法错误；3 环境缺依赖（无 cmake/ninja 等）。
#
# 说明（与现代替代方案的关系）：
#   - valgrind --leak-check=full 仍然可用（--valgrind），但比 ASan 慢一个量级，
#     且对 mmap 的共享段只报 fd/mapping，不报堆泄漏；日常用 ASan 即可。
#   - 共享内存段是否回收，最直接的是看 /dev/shm 有没有残留：
#       ls /dev/shm | grep -c '^keel\.'     # 跑测试前后都应为 0
#     leak_test 内部已经用 shm_open 做了同样的探测，这里只是旁证。
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
JOBS="$(nproc 2>/dev/null || echo 4)"
MODE="both"
ASAN_DIR="${KEEL_ASAN_BUILD_DIR:-${ROOT}/build/linux-asan}"
RELEASE_DIR="${KEEL_BUILD_DIR:-${ROOT}/build/linux}"
CLEAN=0
USE_VALGRIND=0
FAILS=0

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/leakcheck.sh [选项]

模式:
  (默认)             ASan/LSan 构建 + Release(mallinfo2) 构建各跑一遍
  --asan             只跑 ASan/LSan
  --release          只跑 Release 的 mallinfo2 差分 + 段/fd 探测
  --valgrind         Release 那一轮额外用 valgrind memcheck 复核

构建:
  --build-dir DIR    Release 构建目录（默认 build/linux，或 $KEEL_BUILD_DIR）
  --asan-dir DIR     ASan 构建目录（默认 build/linux-asan，或 $KEEL_ASAN_BUILD_DIR）
  --jobs N, -j N     并行度（默认 nproc）
  --clean            先删除两个构建目录

其它:
  -h, --help         显示本帮助

判定标准:
  1. 干净构建跑 leak_test：退出码 0 且输出 "RESULT: PASS"，无 LSan 报告。
  2. canary（故意漏 64 KiB）：
       - ASan 构建：退出码 23 且 stderr 出现 "Direct leak of 65536 byte(s)"；
       - Release 构建：退出码 0 且差分报告的字节数 >= 65536。
  3. 收尾 /dev/shm 里没有 keel.* 残留。

示例:
  bash scripts/leakcheck.sh
  bash scripts/leakcheck.sh --asan -j 8
  bash scripts/leakcheck.sh --release --valgrind
USAGE_EOF
}

die() {
    printf '\n[FAIL] %s\n' "$*" >&2
    exit 2
}

info() { printf '==> %s\n' "$*"; }
ok() { printf '[ok]   %s\n' "$*"; }
bad() {
    printf '[FAIL] %s\n' "$*" >&2
    FAILS=$((FAILS + 1))
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --asan) MODE="asan" ;;
        --release) MODE="release" ;;
        --valgrind) USE_VALGRIND=1 ;;
        --clean) CLEAN=1 ;;
        -j|--jobs)
            [ "$#" -ge 2 ] || die "$1 需要一个正整数参数"
            JOBS="$2"
            shift
            ;;
        -j*) JOBS="${1#-j}" ;;
        --jobs=*) JOBS="${1#*=}" ;;
        --build-dir)
            [ "$#" -ge 2 ] || die "--build-dir 需要一个目录"
            RELEASE_DIR="$2"
            shift
            ;;
        --build-dir=*) RELEASE_DIR="${1#*=}" ;;
        --asan-dir)
            [ "$#" -ge 2 ] || die "--asan-dir 需要一个目录"
            ASAN_DIR="$2"
            shift
            ;;
        --asan-dir=*) ASAN_DIR="${1#*=}" ;;
        -h|--help)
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

case "${JOBS}" in
    ''|*[!0-9]*) die "--jobs 需要正整数（收到: ${JOBS}）" ;;
    0) die "--jobs 必须大于 0" ;;
esac

command -v cmake >/dev/null 2>&1 || {
    printf '[FAIL] 找不到 cmake\n' >&2
    exit 3
}

if [ "${CLEAN}" -eq 1 ]; then
    for dir in "${ASAN_DIR}" "${RELEASE_DIR}"; do
        case "${dir}" in
            ""|/|"${ROOT}"|"${ROOT}/"|"${HOME:-/__none__}"|"${HOME:-/__none__}/")
                die "拒绝删除危险路径: '${dir}'"
                ;;
        esac
        info "clean: 删除 ${dir}"
        rm -rf "${dir}"
    done
fi

# 一个构建目录只 configure 一次；leakcheck 只关心 leak_test 一个目标。
keel_configure() {
    local dir="$1"
    local build_type="$2"
    local sanitizers="$3"
    if [ -f "${dir}/CMakeCache.txt" ]; then
        return 0
    fi
    info "configure ${dir} (${build_type}${sanitizers:+, sanitizers=$sanitizers})"
    local args=(-S "${ROOT}" -B "${dir}" "-DCMAKE_BUILD_TYPE=${build_type}")
    if [ -n "${sanitizers}" ]; then
        args+=("-DKEEL_SANITIZERS=${sanitizers}")
    fi
    if ! cmake "${args[@]}"; then
        printf '\n[FAIL] CMake configure 失败（%s）\n' "${dir}" >&2
        printf '  复现: cmake %s\n' "${args[*]}" >&2
        exit 1
    fi
}

keel_build_leak_test() {
    local dir="$1"
    info "build leak_test in ${dir} (-j${JOBS})"
    if ! cmake --build "${dir}" --target leak_test -j "${JOBS}"; then
        printf '\n[FAIL] leak_test 编译失败（%s）\n' "${dir}" >&2
        exit 1
    fi
}

# 跑 leak_test。$1=可执行文件 $2=输出文件（stdout+stderr 合并） $3..=参数
# 把退出码写进全局 RUN_STATUS；stdout 同时打到终端，便于定位。
RUN_STATUS=0
run_leak_test() {
    local exe="$1"
    local log="$2"
    shift 2
    ( builtin cd "$(dirname "${exe}")" && ASAN_OPTIONS="${ASAN_OPTIONS:-detect_leaks=1}" \
        "./$(basename "${exe}")" "$@" ) 2>&1 | tee "${log}"
    RUN_STATUS="${PIPESTATUS[0]}"
}

shm_residue() {
    ls /dev/shm 2>/dev/null | grep -c '^keel\.' || true
}

check_shm_clean() {
    local residue
    residue="$(shm_residue)"
    if [ "${residue}" != "0" ]; then
        bad "/dev/shm 里还有 ${residue} 个 keel.* 残留：$(ls /dev/shm | grep '^keel\.' | head -5 | tr '\n' ' ')"
    else
        ok "/dev/shm 无 keel.* 残留"
    fi
}

# ------------------------------------------------------------------ ASan 轮
run_asan_round() {
    keel_configure "${ASAN_DIR}" Debug ON
    keel_build_leak_test "${ASAN_DIR}"
    local exe="${ASAN_DIR}/leak_test"
    [ -x "${exe}" ] || {
        bad "找不到 ${exe}"
        return
    }

    info "ASan: leak_test（干净场景）"
    local log="${ASAN_DIR}/leakcheck-asan-clean.log"
    ASAN_OPTIONS="detect_leaks=1" run_leak_test "${exe}" "${log}"
    if [ "${RUN_STATUS}" -eq 0 ] && grep -q 'RESULT: PASS' "${log}"; then
        ok "ASan 干净场景：无泄漏（exit 0）"
    else
        bad "ASan 干净场景失败（exit ${RUN_STATUS}），见 ${log}"
    fi

    info "ASan: leak_test --leak-canary（证明 LSan 真的会报）"
    local canary_log="${ASAN_DIR}/leakcheck-asan-canary.log"
    ASAN_OPTIONS="detect_leaks=1" run_leak_test "${exe}" "${canary_log}" --leak-canary
    if [ "${RUN_STATUS}" -eq 23 ] && grep -q 'Direct leak of 65536 byte(s)' "${canary_log}"; then
        ok "ASan canary：故意漏的 64 KiB 被 LSan 报出（exit 23）"
    else
        bad "ASan canary 没按预期报泄漏（exit ${RUN_STATUS}），见 ${canary_log}"
    fi
}

# --------------------------------------------------------------- Release 轮
run_release_round() {
    keel_configure "${RELEASE_DIR}" Release ""
    keel_build_leak_test "${RELEASE_DIR}"
    local exe="${RELEASE_DIR}/leak_test"
    [ -x "${exe}" ] || {
        bad "找不到 ${exe}"
        return
    }

    info "Release: leak_test（mallinfo2 差分 + /dev/shm 段 + fd）"
    local log="${RELEASE_DIR}/leakcheck-release-clean.log"
    run_leak_test "${exe}" "${log}"
    if [ "${RUN_STATUS}" -eq 0 ] && grep -q 'RESULT: PASS' "${log}"; then
        ok "Release 干净场景：净增长在常量范围内（exit 0）"
        grep -E 'instrument|baseline|RESULT' "${log}" | sed 's/^/       /'
    else
        bad "Release 干净场景失败（exit ${RUN_STATUS}），见 ${log}"
    fi

    info "Release: leak_test --leak-canary（证明 mallinfo2 差分真的会报）"
    local canary_log="${RELEASE_DIR}/leakcheck-release-canary.log"
    run_leak_test "${exe}" "${canary_log}" --leak-canary
    local reported
    reported="$(sed -n 's/.*instrument reports +\([0-9]\+\) B.*/\1/p' "${canary_log}" | head -1)"
    if [ "${RUN_STATUS}" -eq 0 ] && [ -n "${reported}" ] && [ "${reported}" -ge 65536 ]; then
        ok "Release canary：差分看到 ${reported} B（>= 65536 B）"
    else
        bad "Release canary 没看到故意漏的 64 KiB（exit ${RUN_STATUS}, reported='${reported}'），见 ${canary_log}"
    fi

    if [ "${USE_VALGRIND}" -eq 1 ]; then
        if command -v valgrind >/dev/null 2>&1; then
            info "valgrind memcheck: leak_test（复核，慢）"
            local vg_log="${RELEASE_DIR}/leakcheck-valgrind.log"
            ( builtin cd "${RELEASE_DIR}" && valgrind --error-exitcode=9 --leak-check=full \
                --track-fds=yes --show-leak-kinds=definite ./leak_test ) 2>&1 | tee "${vg_log}" \
                | tail -n 20
            RUN_STATUS="${PIPESTATUS[0]}"
            if [ "${RUN_STATUS}" -eq 0 ]; then
                ok "valgrind：无 definite 泄漏、无 fd 泄漏"
            else
                bad "valgrind 报告了问题（exit ${RUN_STATUS}），见 ${vg_log}"
            fi
        else
            printf '[skip] 未安装 valgrind（apt install valgrind 后可加 --valgrind）\n'
        fi
    fi
}

printf 'keel leakcheck\n'
printf '    root      : %s\n' "${ROOT}"
printf '    mode      : %s\n' "${MODE}"
printf '    asan dir  : %s\n' "${ASAN_DIR}"
printf '    rel dir   : %s\n' "${RELEASE_DIR}"
printf '    jobs      : %s\n' "${JOBS}"

before_residue="$(shm_residue)"

case "${MODE}" in
    asan) run_asan_round ;;
    release) run_release_round ;;
    both)
        run_asan_round
        run_release_round
        ;;
    *) die "内部错误：未知模式 ${MODE}" ;;
esac

check_shm_clean

if [ "${FAILS}" -ne 0 ]; then
    printf '\n[FAIL] %d 项检查失败\n' "${FAILS}"
    exit 1
fi
printf '\n[PASS] 泄漏检查通过（起始 /dev/shm keel.* 残留: %s）\n' "${before_residue}"
exit 0
