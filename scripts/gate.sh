#!/usr/bin/env bash
# =============================================================================
# Keel 单机全量门禁：一条命令回答"这台机器上项目健康吗"。
#
# 九个项目各自独立判定，任何一项失败都不会让后面的项目被跳过——一次跑完
# 才能看到全貌。每个外部命令都有 timeout 兜底，日志按项目分开存放。
#
# 用法:
#   bash scripts/gate.sh                    # 全量门禁（构建 + 全部 ctest + ASan +
#                                           #   跨进程 + 基准 + /dev/shm 检查 +
#                                           #   产物/头文件/格式）
#   bash scripts/gate.sh --fast             # CI 快跑：ctest -L fast、ASan 冒烟子集、
#                                           #   基准 3 轮；x86 基线机目标 2.5 分钟内
#   bash scripts/gate.sh --skip-soak        # 全量 ctest 里排除 soak_test
#   bash scripts/gate.sh --skip-asan        # 跳过 sanitizer 项
#   bash scripts/gate.sh --skip-bench       # 跳过基准回归项（不推荐，见 docs/25-gate.md）
#   bash scripts/gate.sh --skip phase_test  # 排除某个测试（可重复）
#   bash scripts/gate.sh --retry 2          # ctest/ASan/bench 失败后重跑，最多 2 次
#   bash scripts/gate.sh --out FILE         # 表格额外写一份到 FILE
#   bash scripts/gate.sh --jobs 8           # 编译并行度（默认 nproc）
#
# 退出码: 0 = 没有 FAIL（WARN/SKIP 不算失败）；1 = 至少一项 FAIL；2 = 用法错误。
#
# 每行末尾的 [cause=...] 是给"红了该找谁"用的：
#   code     编译错误 / 测试断言失败 / sanitizer 报告，先怀疑代码或编译器差异
#   env      超时 / 宿主负载导致的抖动 / 共享机的 /dev/shm 残留
#   unknown  证据不足，需要人看日志
#   -        PASS / SKIP，无需归因
#
# 产物（全部在 build/gate/ 下，不碰 build/linux 等共享目录）:
#   build.log ctest.log asan.log xproc.log bench.log shm.log   每项一份完整日志
#   exe.log headers.log format.log                             新增三项的日志
#   exe-targets.txt exe-ctest.json                             exe 项的输入快照
#   xproc/                                                      xproc.sh 的 results.tsv /
#                                                               summary.txt / 各次运行日志
#   build/ asan/ bin/                                            构建与临时二进制
#   summary.txt                                                  最近一次表格
#   bench-current.json                                           runner 的当前结果
#
# 注意:
#   * 本脚本只支持 Linux（与项目一致）。
#   * 不要并发跑同一台机器上的两个 gate：ctest / asan 项里的用例仍会互相抢
#     /dev/shm 段名（xproc 项已经用运行前缀隔离，见 docs/31-xproc.md §5）。
#   * 默认不清理 build/gate/，增量构建才能让 --fast 保持在 2.5 分钟内；
#     需要干净构建时手工 `rm -rf build/gate`。
# =============================================================================
set -uo pipefail

# 输出解析依赖 C locale：ctest / grep / awk 的数字与百分号格式必须稳定。
export LC_ALL=C

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
GATE_DIR="${ROOT}/build/gate"
BUILD_DIR="${GATE_DIR}/build"
ASAN_DIR="${GATE_DIR}/asan"
BIN_DIR="${GATE_DIR}/bin"

FAST=0
SKIP_ASAN=0
SKIP_SOAK=0
SKIP_BENCH=0
SKIP_TESTS=()
RETRY=2
OUT=""
JOBS="$(nproc 2>/dev/null || echo 4)"

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/gate.sh [选项]

选项:
  --fast           CI 快跑模式：ctest 只跑 -L fast；ASan 只构建/运行关键子集；
                   基准每个负载 3 轮。x86 基线机目标 2.5 分钟内给出结论
                   （GitHub runner 没有匹配基线时 bench 直接 SKIP，反而更快）。
  --skip-soak      全量 ctest 时排除 soak_test（--fast 本来就排除）
  --skip-asan      跳过 ASan+UBSan 项（表中显示 SKIP）
  --skip-bench     跳过基准回归项（不推荐；只在基准机被别的负载占满时临时用）
  --skip NAME      从 ctest / ASan / xproc 中排除测试 NAME（可重复；--fast 默认排除
                   还在开发中的实验性测试，见 docs/25-gate.md）
  --retry N        ctest / ASan 失败后按测试名 -R 重跑失败项，最多 N 次；
                   bench 失败后重新测量，最多 N 次。重试后通过记为 WARN
                   （cause=env），仍失败才算 FAIL；bench 只有同一指标在
                   每次测量里都 FAIL 才判 FAIL。默认 2；0 = 不重试
  --out FILE       把最终表格额外写到 FILE（stdout 仍然打印）
  -j, --jobs N     编译并行度（默认 nproc）
  -h, --help       显示本帮助

检查项（每项独立判定，前面的失败不会跳过后面的）:
  build    configure + -Werror 构建
  exe      每个构建目标都真的产出了可执行文件；"只建不测"的目标记 WARN
  headers  scripts/check_headers.sh：公开头文件逐个 -fsyntax-only
  format   clang-format --dry-run --Werror 检查公开头文件（没装就 SKIP，不 FAIL）
  ctest    ctest 全量（--fast 时 -L fast）
  asan     Debug + ASan/UBSan 构建并跑测试
  xproc    scripts/xproc.sh：9 个跨进程用例 x 2 轮 x {normal,taskset}
           （全量模式 3 轮 x 4 环境）；判据是 torn=0、无 flaky、/dev/shm 无残留
  bench    bench/runner.cc 产 JSON，按 arch+CPU 指纹选 baseline 后用 bench_gate 比对
  shm      /dev/shm 里本次运行新增的 keel 残留（预存条目只告警）

日志: build/gate/<item>.log。每个外部命令都有超时，可用 KEEL_GATE_*_TIMEOUT
环境变量覆盖；KEEL_GATE_BENCH_ROUNDS 改基准轮数；KEEL_GATE_STRICT_SHM=1 把
本次运行期间新出现的 /dev/shm 段升级为 FAIL（见 docs/25-gate.md）。

退出码: 0 全部 PASS/WARN/SKIP；1 有 FAIL；2 用法错误。
USAGE_EOF
}

die() {
    printf 'gate.sh: %s\n\n' "$*" >&2
    usage >&2
    exit 2
}

info() {
    printf '==> %s\n' "$*" >&2
}

now() {
    date +%s
}

rel_path() {
    case "$1" in
        "${ROOT}"/*) printf '%s' "${1#"${ROOT}"/}" ;;
        *) printf '%s' "$1" ;;
    esac
}

# 每个项目一份日志：先写头，后面所有命令都 append 到同一个文件。
new_log() {
    local log="$1"
    : >"${log}"
    {
        printf '# gate.sh %s\n' "$(date -u '+%Y-%m-%dT%H:%M:%SZ')"
        printf '# host: %s (%s)\n' "$(hostname 2>/dev/null || echo unknown)" "$(uname -m 2>/dev/null || echo unknown)"
        printf '# root: %s\n' "${ROOT}"
    } >>"${log}"
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --fast)
            FAST=1
            ;;
        --skip-soak)
            SKIP_SOAK=1
            ;;
        --skip-asan)
            SKIP_ASAN=1
            ;;
        --skip-bench)
            SKIP_BENCH=1
            ;;
        --skip)
            [ "$#" -ge 2 ] || die "--skip 需要一个测试名"
            SKIP_TESTS+=("$2")
            shift
            ;;
        --skip=*)
            SKIP_TESTS+=("${1#*=}")
            ;;
        --retry)
            [ "$#" -ge 2 ] || die "--retry 需要一个非负整数"
            RETRY="$2"
            shift
            ;;
        --retry=*)
            RETRY="${1#*=}"
            ;;
        --out)
            [ "$#" -ge 2 ] || die "--out 需要一个文件路径"
            OUT="$2"
            shift
            ;;
        --out=*)
            OUT="${1#*=}"
            ;;
        -j | --jobs)
            [ "$#" -ge 2 ] || die "$1 需要一个正整数"
            JOBS="$2"
            shift
            ;;
        --jobs=*)
            JOBS="${1#*=}"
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

case "${JOBS}" in
    '' | *[!0-9]*) die "--jobs 需要正整数（收到: ${JOBS}）" ;;
    0) die "--jobs 必须大于 0" ;;
esac

case "${RETRY}" in
    '' | *[!0-9]*) die "--retry 需要非负整数（收到: ${RETRY}）" ;;
esac

# 还在开发中的测试：--fast 默认不跑，避免半成品把提交前门禁拖红。
# 无参数的完整门禁仍然会跑它们——"快跑"可以跳过实验品，"发版证据"不行。
EXPERIMENTAL_TESTS=(phase_test)
if [ "${FAST}" -eq 1 ]; then
    for experimental in "${EXPERIMENTAL_TESTS[@]}"; do
        SKIP_TESTS+=("${experimental}")
    done
fi

[ -f "${ROOT}/CMakeLists.txt" ] || die "找不到仓库根目录（${ROOT}/CMakeLists.txt）"
command -v cmake >/dev/null 2>&1 || die "找不到 cmake"
command -v ctest >/dev/null 2>&1 || die "找不到 ctest"
# 超时是这个脚本的硬要求；没有 GNU timeout 就不要假装门禁可用。
if ! command -v timeout >/dev/null 2>&1 || ! timeout --version 2>/dev/null | grep -q 'GNU coreutils'; then
    die "需要 GNU coreutils 的 timeout 命令"
fi

if [ "${FAST}" -eq 1 ]; then
    DEF_BUILD_TIMEOUT=300
    DEF_CTEST_TIMEOUT=300
    DEF_ASAN_TIMEOUT=600
    DEF_XPROC_TIMEOUT=300
    DEF_BENCH_TIMEOUT=300
    DEF_SHM_TIMEOUT=60
    DEF_EXE_TIMEOUT=60
    DEF_HEADERS_TIMEOUT=180
    DEF_FORMAT_TIMEOUT=60
    CTEST_TEST_TIMEOUT="${KEEL_GATE_CTEST_TEST_TIMEOUT:-120}"
    # 1 轮没有轮间极差，bench_gate 的"这次 FAIL 是不是噪声"无法工作；
    # 3 轮是 --fast 下既能给中位数、又能在 2.5 分钟内跑完的最小值。
    BENCH_ROUNDS="${KEEL_GATE_BENCH_ROUNDS:-3}"
else
    DEF_BUILD_TIMEOUT=1200
    DEF_CTEST_TIMEOUT=2400
    DEF_ASAN_TIMEOUT=3600
    DEF_XPROC_TIMEOUT=900
    DEF_BENCH_TIMEOUT=1200
    DEF_SHM_TIMEOUT=120
    DEF_EXE_TIMEOUT=120
    DEF_HEADERS_TIMEOUT=600
    DEF_FORMAT_TIMEOUT=120
    CTEST_TEST_TIMEOUT="${KEEL_GATE_CTEST_TEST_TIMEOUT:-300}"
    BENCH_ROUNDS="${KEEL_GATE_BENCH_ROUNDS:-5}"
fi

BUILD_TIMEOUT="${KEEL_GATE_BUILD_TIMEOUT:-${DEF_BUILD_TIMEOUT}}"
CTEST_TIMEOUT="${KEEL_GATE_CTEST_TIMEOUT:-${DEF_CTEST_TIMEOUT}}"
ASAN_TIMEOUT="${KEEL_GATE_ASAN_TIMEOUT:-${DEF_ASAN_TIMEOUT}}"
XPROC_TIMEOUT="${KEEL_GATE_XPROC_TIMEOUT:-${DEF_XPROC_TIMEOUT}}"
BENCH_TIMEOUT="${KEEL_GATE_BENCH_TIMEOUT:-${DEF_BENCH_TIMEOUT}}"
SHM_TIMEOUT="${KEEL_GATE_SHM_TIMEOUT:-${DEF_SHM_TIMEOUT}}"
XPROC_TEST_TIMEOUT="${KEEL_GATE_XPROC_TEST_TIMEOUT:-180}"
EXE_TIMEOUT="${KEEL_GATE_EXE_TIMEOUT:-${DEF_EXE_TIMEOUT}}"
HEADERS_TIMEOUT="${KEEL_GATE_HEADERS_TIMEOUT:-${DEF_HEADERS_TIMEOUT}}"
FORMAT_TIMEOUT="${KEEL_GATE_FORMAT_TIMEOUT:-${DEF_FORMAT_TIMEOUT}}"

case "${BENCH_ROUNDS}" in
    '' | *[!0-9]*) die "KEEL_GATE_BENCH_ROUNDS 需要整数（收到: ${BENCH_ROUNDS}）" ;;
    0) die "KEEL_GATE_BENCH_ROUNDS 必须大于 0" ;;
esac

mkdir -p "${GATE_DIR}" "${BIN_DIR}" || die "无法创建 ${GATE_DIR}"

# ------------------------------------------------------------------ 状态表
ITEM_NAME=()
ITEM_STATE=()
ITEM_DETAIL=()
ITEM_CAUSE=()
FAILURES=0
WARNINGS=0
# bench 无匹配基线 / 0 个指标被判时置 1：它不改变退出码（WARN/SKIP 不阻断），
# 但 VERDICT 行必须带上 "bench N/A"，避免把整张表读成性能通过。
BENCH_NA=0

record() {
    local item="$1"
    local state="$2"
    local detail="$3"
    local cause="${4:--}"
    ITEM_NAME+=("${item}")
    ITEM_STATE+=("${state}")
    ITEM_DETAIL+=("${detail}")
    ITEM_CAUSE+=("${cause}")
    case "${state}" in
        FAIL) FAILURES=$((FAILURES + 1)) ;;
        WARN) WARNINGS=$((WARNINGS + 1)) ;;
    esac
}

is_skipped() {
    # $1 = 测试名；命中 --skip / 实验性列表时返回 0。
    [ "${#SKIP_TESTS[@]}" -gt 0 ] || return 1
    local name
    for name in "${SKIP_TESTS[@]}"; do
        [ "${name}" = "$1" ] && return 0
    done
    return 1
}

alt_regex() {
    # 把参数列表拼成 ^(a|b|c)$，用于 ctest -E / -R。
    local regex=""
    local name
    for name in "$@"; do
        [ -n "${name}" ] || continue
        regex="${regex:+${regex}|}${name}"
    done
    [ -n "${regex}" ] || return 0
    printf '^(%s)$' "${regex}"
}

classify_tests() {
    # ctest 失败测试名 -> cause。相位/延迟阈值类测试对宿主负载敏感；
    # 其余测试的失败先按代码问题处理（编译器/行为差异也是 code）。
    local names="$1"
    local name
    [ -n "${names}" ] || { printf 'unknown'; return; }
    for name in ${names}; do
        case "${name}" in
            # 这几项的判据是墙钟/步数/延迟阈值，共享机上被别的进程挤一下就会
            # 少跑几拍；rk3588 上实测 scheduler_test / graph_test 的失败就是
            # 这种（overruns 上升、5 ms 只跑到 1 拍）。
            phase_test | lvis_inproc | lvis_sweep | soak_test | ring_stress | \
                scheduler_test | graph_test) ;;
            *) printf 'code'; return ;;
        esac
    done
    printf 'env'
}

log_fail_tail() {
    # 失败时把日志末尾打印到 stderr，终端里不用再翻文件就能看到原因。
    local log="$1"
    local lines="${2:-25}"
    if [ -f "${log}" ]; then
        printf '%s\n' "---- $(rel_path "${log}") (tail ${lines}) ----" >&2
        tail -n "${lines}" "${log}" >&2 || true
        printf '%s\n' '----' >&2
    fi
}

# ------------------------------------------------------------------ 1. build
item_build() {
    local log="${GATE_DIR}/build.log"
    local start elapsed rc rem targets errors warnings

    new_log "${log}"
    info "build: configure + compile (-Werror, -j${JOBS})"
    start="$(now)"

    timeout --kill-after=15s "${BUILD_TIMEOUT}" cmake -S "${ROOT}" -B "${BUILD_DIR}" \
        -DCMAKE_BUILD_TYPE=Release \
        -DKEEL_WERROR=ON \
        -DKEEL_BUILD_TESTS=ON \
        -DKEEL_BUILD_BENCH=ON >>"${log}" 2>&1
    rc=$?
    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        record build FAIL "configure timed out after ${BUILD_TIMEOUT}s (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 20
        return
    fi
    if [ "${rc}" -ne 0 ]; then
        record build FAIL "configure failed (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 30
        return
    fi

    rem=$((BUILD_TIMEOUT - ($(now) - start)))
    [ "${rem}" -lt 5 ] && rem=5
    timeout --kill-after=15s "${rem}" cmake --build "${BUILD_DIR}" -j "${JOBS}" >>"${log}" 2>&1
    rc=$?
    elapsed=$(($(now) - start))

    targets=$(grep -c 'Built target ' "${log}" 2>/dev/null || true)
    errors=$(grep -c -E 'error:' "${log}" 2>/dev/null || true)
    warnings=$(grep -c -E 'warning:' "${log}" 2>/dev/null || true)
    targets="${targets:-0}"
    errors="${errors:-0}"
    warnings="${warnings:-0}"

    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        record build FAIL "build timed out after ${BUILD_TIMEOUT}s (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 30
    elif [ "${rc}" -ne 0 ]; then
        record build FAIL "${errors} error(s), ${warnings} warning(s) (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 40
    elif [ "${errors}" -gt 0 ]; then
        record build FAIL "${errors} error(s) (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 40
    elif [ "${warnings}" -gt 0 ]; then
        record build WARN "${targets} targets, 0 error, ${warnings} warning (see $(rel_path "${log}"))" code
    else
        record build PASS "${targets} targets, 0 error, 0 warning"
    fi
}

# ------------------------------------------------------------------ 2. exe
# `add_executable` 写了、二进制却没产出：构建系统（或增量构建）坏了。`cmake --build`
# 不带 --target 时 builds `all`，所以一次成功的构建之后，每个**被编译的**目标都
# 应该能在构建目录里找到产物。目标清单取自 CMake 自己（`--target help`），不用正则
# 解析 CMakeLists：条件分支、别名、EXCLUDE_FROM_ALL 这些写法用正则必然数错。
EXE_META_TARGETS=(all clean depend edit_cache rebuild_cache test install package
    package_source list_install_components preinstall help)

# 已知"只建、不注册 ctest"的目标：运维工具 + xproc.sh 用的示例二进制。它们不进
# ctest 是有意为之（见 CMakeLists.txt 里 pipeline_ipc 的注释），列在这里只是让下面
# 的"孤儿目标"告警不把它们算成回归。
EXE_KNOWN_TOOLS=(keel-cli keel-run keel-gen keel_bench pipeline_ipc)

exe_in_list() {
    # $1 = 名字；$2.. = 列表。命中返回 0。
    local needle="$1"
    shift
    local item
    for item in "$@"; do
        [ "${item}" = "${needle}" ] && return 0
    done
    return 1
}

gate_join_names() {
    # 用空格拼接，最多 6 个，超出用 "..." 收尾（表格一行不能刷屏）。
    local out="" item i=0
    for item in "$@"; do
        i=$((i + 1))
        if [ "${i}" -gt 6 ]; then
            out="${out} ..."
            break
        fi
        out="${out:+${out} }${item}"
    done
    printf '%s' "${out}"
}

item_exe() {
    local log="${GATE_DIR}/exe.log"
    local targets_file="${GATE_DIR}/exe-targets.txt"
    local json="${GATE_DIR}/exe-ctest.json"
    local start elapsed rc line name
    local total=0 libs=0 present=0
    local executables=() missing=() nonexec=() orphans=()
    local detail=""
    local link_txt artifact artifact_path kind

    new_log "${log}"
    info "exe: 确认每个构建目标都产出了可执行文件"
    start="$(now)"

    printf 'cmd: cmake --build %s --target help\n\n' "$(rel_path "${BUILD_DIR}")" >>"${log}"
    timeout --kill-after=10s "${EXE_TIMEOUT}" \
        cmake --build "${BUILD_DIR}" --target help >"${targets_file}" 2>>"${log}"
    rc=$?
    if [ "${rc}" -ne 0 ] || [ ! -s "${targets_file}" ]; then
        # 构建目录没 configure 成功时（build 项已经红过）这里拿不到目标清单。
        # 不能记 PASS：没有清单就没有证据。
        record exe FAIL "cannot enumerate targets (cmake --target help exit ${rc}, see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 20
        return
    fi

    while IFS= read -r line; do
        # Makefiles 生成器："... name (the default if no target is provided)"
        # Ninja 生成器："        name"
        name="${line#... }"
        name="${name# }"
        name="${name%%[( ]*}"
        [ -n "${name}" ] || continue
        case "${name}" in
            */* | *:* | *.o) continue ;;
        esac
        exe_in_list "${name}" "${EXE_META_TARGETS[@]}" && continue
        # 只有真正被编译的目标才有 CMakeFiles/<name>.dir。INTERFACE 库、别名和
        # 伪目标都没有，跳过——对象文件级的 make 目标也顺带被这一条过滤掉。
        [ -d "${BUILD_DIR}/CMakeFiles/${name}.dir" ] || continue
        total=$((total + 1))

        # 产物名与"是不是可执行文件"都取自 CMake 自己生成的链接脚本（Makefiles
        # 生成器的 CMakeFiles/<name>.dir/link.txt）：`-o <artifact>` 是最终文件名，
        # `ar qc libX.a` 是静态库。不能靠"名字像不像库"猜——MODULE 库（dlopen 插件）
        # 可以用 PREFIX "" 产出一个既没有 lib 前缀也不是可执行文件的 .so，
        # 第一版把 keel_plugin_* 全误判成"缺二进制"，就是被这种目标打的。
        link_txt="${BUILD_DIR}/CMakeFiles/${name}.dir/link.txt"
        artifact=""
        artifact_path=""
        kind="exe"
        if [ -f "${link_txt}" ]; then
            artifact="$(awk '{ for (i = 1; i < NF; i++) if ($i == "-o") out = $(i + 1) } END { if (out != "") print out }' "${link_txt}")"
            if [ -z "${artifact}" ]; then
                artifact="$(awk '$1 ~ /(^|\/)ar$/ { print $3; exit }' "${link_txt}")"
                [ -n "${artifact}" ] && kind="lib"
            fi
            case "${artifact}" in
                *.a | *.so | *.so.* | *.dylib | *.dll) kind="lib" ;;
            esac
            case "${artifact}" in
                "") ;;
                /*) artifact_path="${artifact}" ;;
                *) artifact_path="${BUILD_DIR}/${artifact}" ;;
            esac
        fi
        if [ -z "${artifact_path}" ]; then
            # 没有 link.txt（非 Makefiles 生成器）：退回按 CMake 的命名约定判断。
            if [ -f "${BUILD_DIR}/lib${name}.a" ] ||
                compgen -G "${BUILD_DIR}/lib${name}.so*" >/dev/null; then
                kind="lib"
                artifact_path="${BUILD_DIR}/lib${name}.a"
                compgen -G "${BUILD_DIR}/lib${name}.so*" >/dev/null &&
                    artifact_path="$(compgen -G "${BUILD_DIR}/lib${name}.so*" | head -n 1)"
            else
                artifact_path="${BUILD_DIR}/${name}"
            fi
        fi

        if [ ! -e "${artifact_path}" ]; then
            missing+=("${name}")
            continue
        fi
        if [ "${kind}" = "lib" ]; then
            libs=$((libs + 1))
            continue
        fi
        if [ ! -x "${artifact_path}" ]; then
            nonexec+=("${name}")
            continue
        fi
        present=$((present + 1))
        executables+=("${name}")
    done <"${targets_file}"

    # "孤儿目标"：二进制产出了，但没有任何 ctest 用例执行它，也不在工具白名单里。
    # 这正是 jit_w5 / fuzz_yaml 在 docs/30 定案之前的形态：只建不测，代码从未被
    # 执行过，无论它对不对门禁都是绿的。只告警不 FAIL——工具类目标本来就可以没有
    # 测试；这一条给的是信号，不是判据。
    if ctest --test-dir "${BUILD_DIR}" --show-only=json-v1 >"${json}" 2>>"${log}"; then
        for name in "${executables[@]}"; do
            exe_in_list "${name}" "${EXE_KNOWN_TOOLS[@]}" && continue
            grep -q "/${name}\"" "${json}" || orphans+=("${name}")
        done
    else
        printf 'warning: ctest --show-only=json-v1 failed; orphan scan skipped\n' >>"${log}"
    fi

    elapsed=$(($(now) - start))

    # 表格只有一行，完整名单留在日志里（表里超过 6 个就用 "..." 截断了）。
    {
        printf 'targets=%d libraries=%d executables=%d\n' "${total}" "${libs}" "${present}"
        for name in ${missing[@]+"${missing[@]}"}; do printf 'MISSING        %s\n' "${name}"; done
        for name in ${nonexec[@]+"${nonexec[@]}"}; do printf 'NOT-EXECUTABLE %s\n' "${name}"; done
        for name in ${orphans[@]+"${orphans[@]}"}; do printf 'ORPHAN         %s\n' "${name}"; done
    } >>"${log}"

    if [ "${total}" -eq 0 ]; then
        record exe FAIL "no compiled target found under $(rel_path "${BUILD_DIR}") (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 20
        return
    fi

    if [ "${#missing[@]}" -gt 0 ] || [ "${#nonexec[@]}" -gt 0 ]; then
        detail=""
        if [ "${#missing[@]}" -gt 0 ]; then
            detail="no binary: $(gate_join_names "${missing[@]}")"
        fi
        if [ "${#nonexec[@]}" -gt 0 ]; then
            detail="${detail:+${detail}; }not executable: $(gate_join_names "${nonexec[@]}")"
        fi
        record exe FAIL "$((${#missing[@]} + ${#nonexec[@]}))/${total} target(s) broken (${detail}; see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 30
        return
    fi

    detail="${present} executables + ${libs} libraries, all present, ${elapsed}s"
    if [ "${#orphans[@]}" -gt 0 ]; then
        # 只建不测：不判 FAIL，但这行 WARN 必须能让人去补 add_test 或加进白名单。
        record exe WARN "${detail}; ${#orphans[@]} built but no ctest runs it: $(gate_join_names "${orphans[@]}")" code
        return
    fi
    record exe PASS "${detail}"
}

# ------------------------------------------------------------------ 3. headers
# 公开头文件是 header-only 的主体，但**不是每个都被某个 .cc include**，于是"头文件
# 自己编不过"可以长期存在：runtime.h 曾经 1960 行、83 KB、文档把它的 11 个类 28 个
# 方法列得整整齐齐，而它当时编译不过——全仓库没有一处 include 它。build/ctest/asan
# 三项都只编"被 include 到的东西"，这个洞只有逐个 -fsyntax-only 才堵得上。
item_headers() {
    local log="${GATE_DIR}/headers.log"
    local start elapsed rc total failed

    new_log "${log}"
    info "headers: 公开头文件逐个 -fsyntax-only（scripts/check_headers.sh）"
    printf 'cmd: bash scripts/check_headers.sh\n\n' >>"${log}"
    start="$(now)"
    timeout --kill-after=10s "${HEADERS_TIMEOUT}" \
        bash "${ROOT}/scripts/check_headers.sh" >>"${log}" 2>&1
    rc=$?
    elapsed=$(($(now) - start))

    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        record headers FAIL "timed out after ${HEADERS_TIMEOUT}s (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 20
        return
    fi

    # 汇总行："OK: 42 个公开头文件全部自包含可编译（g++）"
    total="$(sed -n 's/^OK: \([0-9][0-9]*\) 个.*/\1/p' "${log}" | tail -n 1)"
    if [ "${rc}" -eq 0 ] && [ -n "${total}" ]; then
        record headers PASS "${total} public headers self-contained, ${elapsed}s"
        return
    fi
    if [ "${rc}" -eq 2 ]; then
        # 缺编译器 / include/keel 不存在 / 参数错误：是环境，不是代码。
        record headers FAIL "check_headers.sh environment error, exit 2 (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 20
        return
    fi

    failed="$(sed -n 's/^FAIL: \([0-9][0-9]*\)\/\([0-9][0-9]*\) 个.*/\1 of \2/p' "${log}" | tail -n 1)"
    if [ -n "${failed}" ]; then
        record headers FAIL "${failed} public headers do not compile (see $(rel_path "${log}"))" code
    else
        # 脚本自己崩了（xargs 缺失、被信号打断……）：没有结论，不能当通过。
        record headers FAIL "no summary from check_headers.sh, exit ${rc} (see $(rel_path "${log}"))" unknown
    fi
    log_fail_tail "${log}" 40
}

# ------------------------------------------------------------------ 4. format
# 只查"公开头文件"这一层，且必须 `--dry-run --Werror`：不改工作区，也不接受
# "格式化后会变"的通过。范围用 `check_headers.sh --list` 取，和 headers 项是**同一批
# 文件**，否则两个数字会各自漂移。
#
# 没装 clang-format 记 SKIP，不 FAIL：三台测试机都没有它（已知情况），而 clang-format
# 各版本的输出有差异（scripts/check-style.sh 的注释、docs/25 §10.4）。装了就用，
# 让"这台机器上恰好装了什么版本"决定门禁红绿是不对的。
find_clang_format() {
    local candidate
    if [ -n "${CLANG_FORMAT:-}" ]; then
        printf '%s\n' "${CLANG_FORMAT}"
        return 0
    fi
    for candidate in clang-format clang-format-19 clang-format-18 clang-format-17 \
        clang-format-16 clang-format-15 clang-format-14; do
        if command -v "${candidate}" >/dev/null 2>&1; then
            command -v "${candidate}"
            return 0
        fi
    done
    return 1
}

item_format() {
    local log="${GATE_DIR}/format.log"
    local cf version start elapsed rc rel out
    local files=() bad=() failed=0

    new_log "${log}"
    if ! cf="$(find_clang_format)"; then
        record format SKIP "clang-format not installed (set CLANG_FORMAT=... to enable)"
        return
    fi
    if ! command -v "${cf}" >/dev/null 2>&1; then
        record format SKIP "CLANG_FORMAT=${cf} is not executable"
        return
    fi

    version="$("${cf}" --version 2>/dev/null | sed -n 's/.*version \([0-9][^ ]*\).*/\1/p' | head -n 1)"
    printf 'cmd: %s --version\n%s\n\n' "${cf}" "$("${cf}" --version 2>&1 | head -n 1)" >>"${log}"

    # 老版本没有 --dry-run/--Werror：不改文件就没法判定，明确跳过并给出替代方案。
    if ! "${cf}" --help 2>&1 | grep -q -- '--Werror'; then
        record format SKIP "clang-format ${version:-?} has no --dry-run/--Werror; 用 scripts/check-style.sh --force-compare"
        return
    fi
    if [ ! -f "${ROOT}/.clang-format" ]; then
        record format FAIL "missing .clang-format at repo root, refusing to guess style (see $(rel_path "${log}"))" code
        return
    fi

    info "format: clang-format ${version:-?} --dry-run --Werror（公开头文件）"
    start="$(now)"
    while IFS= read -r rel; do
        [ -n "${rel}" ] || continue
        files+=("${rel}")
        # 每个文件一个 timeout：格式化器挂住时不能把整条门禁拖死。
        out="$(timeout --kill-after=5s "${FORMAT_TIMEOUT}" \
            "${cf}" --dry-run --Werror --style=file -- "${ROOT}/include/${rel}" 2>&1)"
        rc=$?
        if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
            record format FAIL "clang-format timed out after ${FORMAT_TIMEOUT}s on ${rel} (see $(rel_path "${log}"))" env
            log_fail_tail "${log}" 20
            return
        fi
        if [ "${rc}" -eq 0 ]; then
            continue
        fi
        failed=$((failed + 1))
        bad+=("${rel}")
        printf '  UNFORMATTED  %s\n' "${rel}" >>"${log}"
        printf '%s\n' "${out}" | grep -E 'error:|warning:' | head -4 |
            sed 's/^/      /' >>"${log}" || true
    done < <(bash "${ROOT}/scripts/check_headers.sh" --list 2>>"${log}")
    elapsed=$(($(now) - start))

    if [ "${#files[@]}" -eq 0 ]; then
        record format FAIL "no header list from check_headers.sh --list (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 20
        return
    fi
    if [ "${failed}" -gt 0 ]; then
        record format FAIL "${failed}/${#files[@]} headers not formatted (clang-format ${version:-?}, e.g. $(gate_join_names "${bad[@]}"); see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 40
        return
    fi
    record format PASS "${#files[@]}/${#files[@]} headers formatted (clang-format ${version:-?}), ${elapsed}s"
}

# ------------------------------------------------------------------ 5. ctest
ctest_summary() {
    # 输出: "<passed> <failed> <total>"；解析不到时输出空。
    local log="$1"
    local line total failed passed
    line="$(grep -E '[0-9]+% tests passed, [0-9]+ tests failed out of [0-9]+' "${log}" 2>/dev/null | tail -n 1)"
    if [ -z "${line}" ]; then
        return
    fi
    total="$(printf '%s\n' "${line}" | sed -n 's/.*out of \([0-9][0-9]*\).*/\1/p')"
    failed="$(printf '%s\n' "${line}" | sed -n 's/.*, \([0-9][0-9]*\) tests failed.*/\1/p')"
    [ -n "${total}" ] || return
    [ -n "${failed}" ] || failed=0
    passed=$((total - failed))
    printf '%s %s %s\n' "${passed}" "${failed}" "${total}"
}

ctest_failed_names() {
    # ctest 失败块：制表符 + "13 - phase_test (Failed)"；取测试名。
    awk '
        /The following tests FAILED:/ { inblock = 1; next }
        inblock && /^[[:space:]]*[0-9]+ - / { print $3 }
    ' "$1" 2>/dev/null | sort -u
}

item_ctest() {
    local log="${GATE_DIR}/ctest.log"
    local start elapsed rc final_rc parsed passed failed total
    local args=() excludes=() retry_log remaining failed_names
    local recovered="" retries_used=0 cause=unknown attempt
    local skip_note=""

    new_log "${log}"
    rm -f "${GATE_DIR}"/ctest-retry*.log

    args=(--test-dir "${BUILD_DIR}" --output-on-failure --no-tests=error
          --timeout "${CTEST_TEST_TIMEOUT}")
    if [ "${FAST}" -eq 1 ]; then
        args+=(-L fast)
    fi

    # ctest -E 同时承担三件事：--skip-soak、用户 --skip、以及 --fast 默认
    # 排除的实验性测试（见脚本顶部 EXPERIMENTAL_TESTS）。
    [ "${SKIP_SOAK}" -eq 1 ] && excludes+=(soak_test)
    if [ "${#SKIP_TESTS[@]}" -gt 0 ]; then
        excludes+=("${SKIP_TESTS[@]}")
        skip_note=", excluded ${SKIP_TESTS[*]}"
    fi
    if [ "${#excludes[@]}" -gt 0 ]; then
        args+=(-E "$(alt_regex "${excludes[@]}")")
    fi

    info "ctest: ${args[*]}"
    printf 'cmd: ctest %s\n\n' "${args[*]}" >>"${log}"
    start="$(now)"
    timeout --kill-after=15s "${CTEST_TIMEOUT}" ctest "${args[@]}" >>"${log}" 2>&1
    rc=$?
    final_rc="${rc}"

    parsed="$(ctest_summary "${log}")"
    passed=""; failed=""; total=""
    if [ -n "${parsed}" ]; then
        passed="${parsed%% *}"
        parsed="${parsed#* }"
        failed="${parsed%% *}"
        total="${parsed##* }"
    fi

    # 超时 / 没有汇总行时不重试：先修超时或让测试真的跑起来。
    if [ "${rc}" -ne 124 ] && [ "${rc}" -ne 137 ] && [ -n "${total}" ] && \
        [ "${failed}" -gt 0 ] && [ "${RETRY}" -gt 0 ]; then
        failed_names="$(ctest_failed_names "${log}")"
        if [ -n "${failed_names}" ]; then
            remaining="${failed_names}"
            attempt=1
            while [ "${attempt}" -le "${RETRY}" ]; do
                retry_log="${GATE_DIR}/ctest-retry${attempt}.log"
                {
                    printf '\n===== retry %d/%d: ctest -R <failed names> =====\n' \
                        "${attempt}" "${RETRY}"
                    printf 'first failed: %s\n\n' "$(printf '%s' "${remaining}" | tr '\n' ' ')"
                } >>"${log}"
                # 不能用 --rerun-failed：首次运行带 -L/-E 时 ctest 的测试编号会被
                # 过滤改变，而不带过滤的 --rerun-failed 按编号重跑的是**别的**
                # 测试（实测 --fast 下 #19 从 context_call_test 变成 context_test，
                # #26 从 yaml_test 变成 config_test），真失败会被"重试通过"掩盖成
                # WARN。按名字 -R 重跑才能保证只重跑失败项。
                timeout --kill-after=15s "${CTEST_TIMEOUT}" ctest \
                    --test-dir "${BUILD_DIR}" -R "$(alt_regex ${remaining})" \
                    --output-on-failure \
                    --timeout "${CTEST_TEST_TIMEOUT}" >"${retry_log}" 2>&1
                local retry_rc=$?
                cat "${retry_log}" >>"${log}"
                local retry_failed
                retry_failed="$(ctest_failed_names "${retry_log}")"
                retries_used="${attempt}"
                if [ "${retry_rc}" -eq 0 ] && [ -z "${retry_failed}" ]; then
                    recovered="${remaining}"
                    remaining=""
                    failed=0
                    final_rc=0
                    break
                fi
                # 重跑命令本身异常且没有给出失败名单：保留上一次的名单，
                # 不能因为解析不到就当成通过。
                if [ -n "${retry_failed}" ]; then
                    remaining="${retry_failed}"
                fi
                final_rc="${retry_rc}"
                attempt=$((attempt + 1))
            done

            if [ "${failed}" -ne 0 ]; then
                failed=$(printf '%s\n' "${remaining}" | grep -c . 2>/dev/null || true)
                failed="${failed:-0}"
                passed=$((total - failed))
                cause="$(classify_tests "${remaining}")"
            else
                passed="${total}"
                cause=env
            fi
        fi
    fi

    elapsed=$(($(now) - start))

    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        record ctest FAIL "timed out after ${CTEST_TIMEOUT}s${skip_note} (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 30
    elif [ -z "${total}" ]; then
        record ctest FAIL "no test summary, exit ${rc}${skip_note} (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 30
    elif [ "${failed}" -gt 0 ] || [ "${final_rc}" -ne 0 ]; then
        local retry_note=""
        [ "${retries_used}" -gt 0 ] && retry_note=" after ${retries_used} retry"
        record ctest FAIL "${passed}/${total} (${failed} failed${retry_note}), ${elapsed}s${skip_note} (see $(rel_path "${log}"))" "${cause}"
        log_fail_tail "${log}" 40
    elif [ "${retries_used}" -gt 0 ]; then
        # 第一次红了、按名字重跑后全绿：不是干净的绿，是 flaky。
        record ctest WARN "${passed}/${total}, ${elapsed}s (${retries_used} retry, flaky: $(printf '%s' "${recovered}" | tr '\n' ' '))${skip_note}" env
    else
        record ctest PASS "${passed}/${total}, ${elapsed}s${skip_note}"
    fi
}

# ------------------------------------------------------------------ 6. asan
# --fast 只构建/运行数据面与跨进程的关键测试：全量 ASan 构建在 16 核机器上
# 也要 45 s 左右，会把 --fast 推过 2.5 分钟。全量模式不做任何裁剪。
ASAN_FAST_TARGETS=(
    ring_test
    shm_ring_test
    shm_rtt_test
    loan_test
    loan_xproc_test
    borrow_test
    discovery_test
    service_test
    param_test
    channel_test
    e2e_test
    scheduler_test
)

asan_fast_filter() {
    local regex="" target
    for target in "${ASAN_FAST_TARGETS[@]}"; do
        is_skipped "${target}" && continue
        regex="${regex:+${regex}|}${target}"
    done
    printf '^(%s)$' "${regex}"
}

count_sanitizer_reports() {
    local log="$1"
    grep -c -E 'ERROR: (AddressSanitizer|LeakSanitizer)|runtime error:' "${log}" 2>/dev/null || true
}

item_asan() {
    local log="${GATE_DIR}/asan.log"
    local start elapsed rc rem parsed passed failed total reports total_text
    local target_args=()
    local test_args=()
    local sanitize="address,undefined"

    if [ "${SKIP_ASAN}" -eq 1 ]; then
        record asan SKIP "skipped by --skip-asan"
        return
    fi

    new_log "${log}"
    info "asan: configure + build (Debug, -fsanitize=${sanitize})"
    start="$(now)"

    printf 'cmd: cmake -S %s -B %s -DCMAKE_BUILD_TYPE=Debug -DKEEL_SANITIZERS=ON -DKEEL_SANITIZE=%s -DKEEL_WERROR=ON\n\n' \
        "${ROOT}" "${ASAN_DIR}" "${sanitize}" >>"${log}"
    timeout --kill-after=15s "${ASAN_TIMEOUT}" cmake -S "${ROOT}" -B "${ASAN_DIR}" \
        -DCMAKE_BUILD_TYPE=Debug \
        -DKEEL_SANITIZERS=ON \
        -DKEEL_SANITIZE="${sanitize}" \
        -DKEEL_WERROR=ON >>"${log}" 2>&1
    rc=$?
    if [ "${rc}" -ne 0 ]; then
        if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
            record asan FAIL "configure timed out after ${ASAN_TIMEOUT}s (see $(rel_path "${log}"))" env
        else
            record asan FAIL "configure failed (see $(rel_path "${log}"))" code
        fi
        log_fail_tail "${log}" 30
        return
    fi

    if [ "${FAST}" -eq 1 ]; then
        local target
        for target in "${ASAN_FAST_TARGETS[@]}"; do
            is_skipped "${target}" && continue
            target_args+=(--target "${target}")
        done
    fi

    rem=$((ASAN_TIMEOUT - ($(now) - start)))
    [ "${rem}" -lt 10 ] && rem=10
    printf 'cmd: cmake --build %s -j %s %s\n\n' "${ASAN_DIR}" "${JOBS}" "${target_args[*]:-}" >>"${log}"
    timeout --kill-after=15s "${rem}" cmake --build "${ASAN_DIR}" -j "${JOBS}" \
        "${target_args[@]}" >>"${log}" 2>&1
    rc=$?
    if [ "${rc}" -ne 0 ]; then
        if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
            record asan FAIL "build timed out after ${ASAN_TIMEOUT}s (see $(rel_path "${log}"))" env
        else
            record asan FAIL "build failed (see $(rel_path "${log}"))" code
        fi
        log_fail_tail "${log}" 40
        return
    fi

    test_args=(--test-dir "${ASAN_DIR}" --output-on-failure --no-tests=error
               --timeout "${CTEST_TEST_TIMEOUT}")
    if [ "${FAST}" -eq 1 ]; then
        test_args+=(-R "$(asan_fast_filter)")
        total_text="fast subset"
    else
        local asan_excludes=()
        [ "${SKIP_SOAK}" -eq 1 ] && asan_excludes+=(soak_test)
        if [ "${#SKIP_TESTS[@]}" -gt 0 ]; then
            asan_excludes+=("${SKIP_TESTS[@]}")
        fi
        if [ "${#asan_excludes[@]}" -gt 0 ]; then
            test_args+=(-E "$(alt_regex "${asan_excludes[@]}")")
        fi
        total_text="full"
    fi
    local asan_skip_note="" asan_skipped=() skipped_target target_in_fast
    for skipped_target in "${SKIP_TESTS[@]:-}"; do
        [ -n "${skipped_target}" ] || continue
        if [ "${FAST}" -eq 1 ]; then
            target_in_fast=0
            for target in "${ASAN_FAST_TARGETS[@]}"; do
                [ "${target}" = "${skipped_target}" ] && target_in_fast=1 && break
            done
            [ "${target_in_fast}" -eq 1 ] && asan_skipped+=("${skipped_target}")
        else
            asan_skipped+=("${skipped_target}")
        fi
    done
    if [ "${#asan_skipped[@]}" -gt 0 ]; then
        asan_skip_note=", excluded ${asan_skipped[*]}"
    fi

    info "asan: ctest (${total_text})"
    printf 'cmd: ASAN_OPTIONS=... UBSAN_OPTIONS=... ctest %s\n\n' "${test_args[*]}" >>"${log}"
    rem=$((ASAN_TIMEOUT - ($(now) - start)))
    [ "${rem}" -lt 10 ] && rem=10
    ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
    UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
        timeout --kill-after=15s "${rem}" ctest "${test_args[@]}" >>"${log}" 2>&1
    rc=$?
    elapsed=$(($(now) - start))

    reports="$(count_sanitizer_reports "${log}")"
    reports="${reports:-0}"
    parsed="$(ctest_summary "${log}")"
    passed=""; failed=""; total=""
    if [ -n "${parsed}" ]; then
        passed="${parsed%% *}"
        parsed="${parsed#* }"
        failed="${parsed%% *}"
        total="${parsed##* }"
    fi

    # 与 ctest 项相同：只对"测试失败且没有 sanitizer 报告"的情况重试。
    # 有报告就是内存/UB 问题，重跑没有意义。
    local asan_failed_names="" asan_remaining="" asan_recovered=""
    local asan_retries=0 asan_final_rc="${rc}" asan_cause="unknown"
    if [ "${rc}" -ne 124 ] && [ "${rc}" -ne 137 ] && [ "${reports}" -eq 0 ] && \
        [ -n "${total}" ] && [ "${failed}" -gt 0 ] && [ "${RETRY}" -gt 0 ]; then
        asan_failed_names="$(ctest_failed_names "${log}")"
        if [ -n "${asan_failed_names}" ]; then
            asan_remaining="${asan_failed_names}"
            local asan_attempt=1
            while [ "${asan_attempt}" -le "${RETRY}" ]; do
                local asan_retry_log="${GATE_DIR}/asan-retry${asan_attempt}.log"
                {
                    printf '\n===== asan retry %d/%d: ctest -R <failed names> =====\n' \
                        "${asan_attempt}" "${RETRY}"
                    printf 'first failed: %s\n\n' "$(printf '%s' "${asan_remaining}" | tr '\n' ' ')"
                } >>"${log}"
                # 与 ctest 项同理：--rerun-failed 在带过滤的首次运行后会按编号
                # 重跑错的测试，这里也必须按名字 -R。
                ASAN_OPTIONS="detect_leaks=1:abort_on_error=1" \
                UBSAN_OPTIONS="print_stacktrace=1:halt_on_error=1" \
                    timeout --kill-after=15s "${CTEST_TIMEOUT}" ctest \
                    --test-dir "${ASAN_DIR}" -R "$(alt_regex ${asan_remaining})" \
                    --output-on-failure \
                    --timeout "${CTEST_TEST_TIMEOUT}" >"${asan_retry_log}" 2>&1
                local asan_retry_rc=$?
                cat "${asan_retry_log}" >>"${log}"
                local asan_retry_failed
                asan_retry_failed="$(ctest_failed_names "${asan_retry_log}")"
                asan_retries="${asan_attempt}"
                if [ "${asan_retry_rc}" -eq 0 ] && [ -z "${asan_retry_failed}" ]; then
                    asan_recovered="${asan_remaining}"
                    asan_remaining=""
                    failed=0
                    asan_final_rc=0
                    break
                fi
                [ -n "${asan_retry_failed}" ] && asan_remaining="${asan_retry_failed}"
                asan_final_rc="${asan_retry_rc}"
                asan_attempt=$((asan_attempt + 1))
            done
            if [ "${failed}" -ne 0 ]; then
                failed=$(printf '%s\n' "${asan_remaining}" | grep -c . 2>/dev/null || true)
                failed="${failed:-0}"
                passed=$((total - failed))
                asan_cause="$(classify_tests "${asan_remaining}")"
            else
                passed="${total}"
                asan_cause=env
            fi
        fi
    fi

    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        record asan FAIL "timed out after ${ASAN_TIMEOUT}s, ${reports} report(s)${asan_skip_note} (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 40
    elif [ "${reports}" -gt 0 ]; then
        record asan FAIL "${reports} report(s)${asan_skip_note} (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 60
    elif [ -z "${total}" ]; then
        record asan FAIL "no test summary, exit ${rc}${asan_skip_note} (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 40
    elif [ "${failed}" -gt 0 ] || [ "${asan_final_rc}" -ne 0 ]; then
        if [ -n "${asan_remaining}" ]; then
            asan_cause="$(classify_tests "${asan_remaining}")"
        elif [ "${failed}" -gt 0 ]; then
            asan_cause="$(classify_tests "$(ctest_failed_names "${log}")")"
        fi
        local asan_retry_note=""
        [ "${asan_retries}" -gt 0 ] && asan_retry_note=" after ${asan_retries} retry"
        record asan FAIL "${passed}/${total} (${failed} failed${asan_retry_note}), 0 report(s), ${elapsed}s${asan_skip_note} (see $(rel_path "${log}"))" "${asan_cause}"
        log_fail_tail "${log}" 40
    elif [ "${asan_retries}" -gt 0 ]; then
        local asan_subset_note=""
        [ "${FAST}" -eq 1 ] && asan_subset_note=" (fast subset)"
        record asan WARN "${passed}/${total} tests${asan_subset_note}, 0 reports, ${elapsed}s (${asan_retries} retry, flaky: $(printf '%s' "${asan_recovered}" | tr '\n' ' '))${asan_skip_note}" env
    else
        local subset_note=""
        [ "${FAST}" -eq 1 ] && subset_note=" (fast subset)"
        record asan PASS "${passed}/${total} tests${subset_note}, 0 reports, ${elapsed}s"
    fi
}

# ------------------------------------------------------------------ 7. xproc
# 跨进程套件只有一个入口：scripts/xproc.sh（文档 docs/31-xproc.md）。
# 这里只做四件事：按 --skip 收窄用例集、给一个硬超时、传对构建目录、把它的
# 机器可读汇总（XP_SUMMARY）翻译成 gate 的一行。torn / flaky / 泄漏的判定全部
# 留在 xproc.sh 里——在 gate 里重复实现一遍判据是上一版最糟的地方。
XP_CASES=(shm_ring shm_rtt borrow_shm loan_xproc lvis_cross discovery service gateway pipeline_ipc)
XP_CASE_BIN=(shm_ring_test shm_rtt_test borrow_shm_test loan_xproc_test lvis_test
    discovery_test service_test gateway_test pipeline_ipc)

# 被 --skip 排除后的用例列表（空格分隔）。gate 的 --skip 用 ctest 的二进制名，
# 这里做一次映射，免得两套命名（shm_ring / shm_ring_test）互相不认。
xproc_case_list() {
    local out="" i
    for i in "${!XP_CASES[@]}"; do
        is_skipped "${XP_CASE_BIN[$i]}" && continue
        out="${out:+${out} }${XP_CASES[$i]}"
    done
    printf '%s' "${out}"
}

# 从 xproc.sh 的 XP_SUMMARY 行取一个键；取不到输出空串（调用方按"证据不足"处理）。
xproc_summary() {
    local log="$1" key="$2"
    sed -n "s/^XP_SUMMARY .*${key}=\([0-9][0-9]*\).*/\1/p" "${log}" | tail -n 1
}

item_xproc() {
    local log="${GATE_DIR}/xproc.log"
    local start elapsed rc cases args=() envs reps detail n_cases
    local runs fail skip flaky torn leak skip_note="" skipped_cases=0

    new_log "${log}"

    cases="$(xproc_case_list)"
    if [ -z "${cases}" ]; then
        record xproc SKIP "all cross-process cases excluded by --skip"
        return
    fi
    n_cases=$(printf '%s' "${cases}" | wc -w | tr -d ' ')
    skipped_cases=$((${#XP_CASES[@]} - n_cases))

    # --build-dir 必须显式传：gate 的二进制在 build/gate/build，xproc.sh 的默认值
    # 是 build/linux；漏传就会拿上一次别的构建留下的旧二进制，跑出一份假证据
    # （这个仓库已经被"tar 保留 mtime 导致增量构建不重编"坑过一次）。
    # --log-dir 每次清空：tags.tsv / others.tsv 是追加写的，跨次累积会让人读错。
    rm -rf "${GATE_DIR}/xproc"
    args=(--gate --build-dir "${BUILD_DIR}" --log-dir "${GATE_DIR}/xproc"
          --timeout "${XPROC_TEST_TIMEOUT}" --cases "${cases}")
    if [ "${FAST}" -eq 1 ]; then
        envs="normal,taskset"
        reps=2
    else
        # 全量门禁要"发版证据"：四种环境 + 3 轮（x86 上约 100 s，相对 ctest/asan
        # 的预算可以忽略）。--fast 只跑 normal/taskset 两轮，实测 27 s / 36 次运行。
        args+=(--reps 3 --env all)
        envs="normal,cpu,taskset,lowmem"
        reps=3
    fi

    info "xproc: scripts/xproc.sh ${args[*]}"
    printf 'cmd: bash scripts/xproc.sh %s\n\n' "${args[*]}" >>"${log}"
    start="$(now)"
    timeout --kill-after=15s "${XPROC_TIMEOUT}" \
        bash "${ROOT}/scripts/xproc.sh" "${args[@]}" >>"${log}" 2>&1
    rc=$?
    elapsed=$(($(now) - start))

    runs="$(xproc_summary "${log}" runs)"
    fail="$(xproc_summary "${log}" fail)"
    skip="$(xproc_summary "${log}" skip)"
    flaky="$(xproc_summary "${log}" flaky)"
    torn="$(xproc_summary "${log}" torn)"
    leak="$(xproc_summary "${log}" leak)"

    # SKIP>0 不是失败，但必须**显式**呈现：/dev/shm 满时 shm_* 打印 [skip] 并
    # exit 0，只数退出码会把"没测"记成"通过"（docs/31-xproc.md §5④）。
    if [ -n "${skip}" ] && [ "${skip}" -gt 0 ]; then
        skip_note=" (${skip} skipped)"
    fi

    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        record xproc FAIL "timed out after ${XPROC_TIMEOUT}s (see $(rel_path "${log}"))" env
        log_fail_tail "${log}" 40
        return
    fi
    if [ "${rc}" -eq 2 ]; then
        record xproc FAIL "xproc.sh environment error, exit 2 (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 40
        return
    fi
    if [ -z "${runs}" ]; then
        record xproc FAIL "no XP_SUMMARY, exit ${rc} (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 40
        return
    fi

    detail="${n_cases} cases x ${reps} x {${envs}}: ${runs} runs, torn=${torn}, leak=${leak}"
    detail="${detail}, flaky=${flaky}, ${elapsed}s${skip_note}"
    [ "${skipped_cases}" -gt 0 ] && detail="${detail}, excluded ${skipped_cases} by --skip"

    if [ "${rc}" -ne 0 ]; then
        # 跨进程运行时失败在没看到 torn 之前既不能排除代码，也不能排除环境。
        record xproc FAIL "${n_cases} cases x ${reps} x {${envs}}: ${fail}/${runs} failed, flaky=${flaky}, torn=${torn}, leak=${leak}, ${elapsed}s${skip_note} (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 60
        return
    fi

    record xproc PASS "${detail}"
}

# ------------------------------------------------------------------ 8. bench
bench_worst_metric() {
    # 在所有被判的指标行里取涨幅最大的那个（p50 或 p99）。x86 基线只判
    # W1.p50/W3.p50，旧版只看 p99 会得到空，明细退化成 "no regression"。
    local log="$1"
    awk '
        ($1 == "PASS" || $1 == "IMPROVED" || $1 == "FAIL") && $2 ~ /^W[0-9]+\.(p50|p99)$/ {
            pct = ""
            for (i = 3; i <= NF; i++) {
                if ($i ~ /^\([+-][0-9.]+%\)$/) {
                    pct = $i
                    gsub(/[()%]/, "", pct)
                }
            }
            if (pct != "" && (worst == "" || pct + 0 > worst + 0)) {
                worst = pct
                name = $2
            }
        }
        END {
            if (name != "") printf "%s %+.1f%%", name, worst
        }
    ' "${log}" 2>/dev/null || true
}

bench_coverage() {
    # 从 bench_gate 输出取 "coverage: N of M gated metric(s)"，返回 "N M"。
    # 取不到输出空串（调用方按"没有 coverage 行"处理，不能当成 0）。
    sed -n 's/^INFO[[:space:]]\+gate[[:space:]]\+coverage: \([0-9]\+\) of \([0-9]\+\) gated.*/\1 \2/p' \
        "$1" 2>/dev/null | tail -n 1
}

bench_failed_metrics() {
    # 只取指标级 FAIL（W1.p50 之类）；缺指标 / torn / samples=0 这类 FAIL
    # 没有 "W<n>.<metric>" 第二列，不能拿去做"重试后是否复现"的算术。
    awk '$1 == "FAIL" && $2 ~ /^W[0-9]+\.(p50|p99)$/ { print $2 }' "$1" 2>/dev/null |
        sort -u
}

bench_fail_count() {
    grep -c -E '^FAIL[[:space:]]+W[0-9]+\.' "$1" 2>/dev/null || true
}

bench_noise_count() {
    grep -c 'the FAIL may be noise' "$1" 2>/dev/null || true
}

bench_intersect() {
    # 两个换行分隔的指标集合的交集（"每次尝试都失败"的指标）。
    printf '%s\n%s\n' "$1" "$2" | grep -v '^$' | sort | uniq -d
}

bench_union() {
    # 两个换行分隔的指标集合的并集（本次所有尝试里出现过的失败指标）。
    printf '%s\n%s\n' "$1" "$2" | grep -v '^$' | sort -u
}

item_bench() {
    local log="${GATE_DIR}/bench.log"
    local runner="${BIN_DIR}/bench_runner"
    local start elapsed reports detail noise_suspects non_w2p99
    local selected select_rc host_arch host_cpu baseline_arg coverage coverage_note
    local attempt attempts attempt_log current run_rc gate_rc first_failed
    local union_failed intersect_failed failed_list intersect_non_w2 coverage_text
    local first_text intersect_text

    if [ "${SKIP_BENCH}" -eq 1 ]; then
        record bench SKIP "skipped by --skip-bench"
        return
    fi

    new_log "${log}"

    if ! command -v python3 >/dev/null 2>&1; then
        record bench FAIL "python3 not found (needed by tools/bench_gate.py)" env
        return
    fi

    # 基线选择：uname -m 的 arch + CPU 指纹。挑不到就 SKIP，不要借别的机器
    # 的基线继续跑——那会得到 coverage: 0 of N 的"通过"（2026-12-16 rk3588
    # 拿 Jetson 基线，6 个指标全 not gated，bench 却记了 PASS）。
    selected="$(timeout --kill-after=5s 60 python3 \
        "${ROOT}/tools/bench_gate.py" --select-baseline 2>>"${log}")"
    select_rc=$?
    host_arch=""
    host_cpu=""
    baseline_arg=""
    if [ -n "${selected}" ]; then
        IFS=$'\t' read -r host_arch host_cpu baseline_arg <<<"${selected}" || true
    fi
    if [ "${select_rc}" -eq 124 ] || [ "${select_rc}" -eq 137 ]; then
        record bench FAIL "baseline selection timed out (see $(rel_path "${log}"))" env
        return
    fi
    if [ "${select_rc}" -eq 3 ]; then
        BENCH_NA=1
        record bench SKIP "N/A: no baseline calibrated for ${host_arch:-$(uname -m)}/${host_cpu:-unknown}; re-baseline on this host (see $(rel_path "${log}"))"
        return
    fi
    if [ "${select_rc}" -ne 0 ] || [ -z "${baseline_arg}" ] || [ ! -f "${baseline_arg}" ]; then
        record bench FAIL "baseline selection failed, exit ${select_rc} (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 20
        return
    fi
    printf '# baseline: %s\n# host: %s / %s\n\n' \
        "$(rel_path "${baseline_arg}")" "${host_arch}" "${host_cpu}" >>"${log}"

    info "bench: build runner + measure ${BENCH_ROUNDS} round(s) (baseline $(basename "${baseline_arg}"))"
    start="$(now)"

    printf 'cmd: g++ -O2 -std=c++17 -Wall -Wextra -Werror -Iinclude -pthread bench/runner.cc\n\n' >>"${log}"
    if ! timeout --kill-after=10s 180 g++ -O2 -std=c++17 -Wall -Wextra -Werror \
        -I"${ROOT}/include" -pthread "${ROOT}/bench/runner.cc" -o "${runner}" >>"${log}" 2>&1; then
        record bench FAIL "runner compile failed (see $(rel_path "${log}"))" code
        log_fail_tail "${log}" 30
        return
    fi

    # bench 也吃 --retry：一次 FAIL 可能只是共享 runner 的宿主抖动（Jetson
    # 同代码同二进制 W1.p99 四次跑出 -1.4% / +37% / +7.4% / +1.8%）。
    # 但重试只能把 FAIL 变成 WARN，不能变成 PASS；同一个指标每次尝试都 FAIL
    # 才判 FAIL——见下面收尾处的判定顺序。
    attempts=$((RETRY + 1))
    union_failed=""
    intersect_failed=""
    first_failed=""
    coverage=""
    for attempt in $(seq 1 "${attempts}"); do
        attempt_log="${GATE_DIR}/bench-attempt${attempt}.log"
        current="${GATE_DIR}/bench-current.json"
        if [ "${attempt}" -gt 1 ]; then
            current="${GATE_DIR}/bench-retry$((attempt - 1)).json"
        fi
        : >"${attempt_log}"
        printf '# bench attempt %d/%d -> %s\n' "${attempt}" "${attempts}" \
            "$(basename "${current}")" >>"${attempt_log}"
        printf 'cmd: %s --out %s --rounds %s\n\n' \
            "${runner}" "${current}" "${BENCH_ROUNDS}" >>"${attempt_log}"
        ( cd "${ROOT}" && timeout --kill-after=15s "${BENCH_TIMEOUT}" \
            "${runner}" --out "${current}" --rounds "${BENCH_ROUNDS}" ) >>"${attempt_log}" 2>&1
        run_rc=$?
        if [ "${run_rc}" -ne 0 ]; then
            cat "${attempt_log}" >>"${log}"
            if [ "${run_rc}" -eq 124 ] || [ "${run_rc}" -eq 137 ]; then
                record bench FAIL "runner timed out after ${BENCH_TIMEOUT}s on attempt ${attempt}/${attempts} (see $(rel_path "${log}"))" env
            else
                record bench FAIL "runner failed, exit ${run_rc}, on attempt ${attempt}/${attempts} (see $(rel_path "${log}"))" unknown
            fi
            log_fail_tail "${attempt_log}" 30
            return
        fi
        if [ ! -s "${current}" ]; then
            cat "${attempt_log}" >>"${log}"
            record bench FAIL "runner produced no JSON on attempt ${attempt}/${attempts} (see $(rel_path "${log}"))" code
            log_fail_tail "${attempt_log}" 30
            return
        fi

        printf '\n===== bench_gate (attempt %d/%d) =====\n' "${attempt}" "${attempts}" >>"${attempt_log}"
        timeout --kill-after=10s 180 python3 "${ROOT}/tools/bench_gate.py" \
            --baseline "${baseline_arg}" \
            --current "${current}" >>"${attempt_log}" 2>&1
        gate_rc=$?
        cat "${attempt_log}" >>"${log}"
        coverage="$(bench_coverage "${attempt_log}")"

        if [ "${gate_rc}" -eq 3 ]; then
            # 基线存在，但这台机器一个指标都判不了（CPU/编译器指纹不符，或基线
            # 把所有指标标成 not gated）。这是 N/A，不是性能通过；重试也改不了
            # 基线，直接收工。
            BENCH_NA=1
            coverage_text="$(printf '%s' "${coverage:-0 ?}" | tr ' ' '/')"
            record bench WARN "N/A (not comparable): coverage ${coverage_text} gated (baseline $(basename "${baseline_arg}"), see $(rel_path "${log}"))" env
            return
        fi
        if [ "${gate_rc}" -eq 124 ] || [ "${gate_rc}" -eq 137 ]; then
            record bench FAIL "bench_gate timed out on attempt ${attempt}/${attempts} (see $(rel_path "${log}"))" env
            log_fail_tail "${attempt_log}" 30
            return
        fi
        if [ "${gate_rc}" -eq 2 ] || [ "${gate_rc}" -gt 3 ]; then
            record bench FAIL "bench_gate input error/crash, exit ${gate_rc}, on attempt ${attempt}/${attempts} (see $(rel_path "${log}"))" code
            log_fail_tail "${attempt_log}" 30
            return
        fi
        if [ "${gate_rc}" -eq 0 ]; then
            elapsed=$(($(now) - start))
            coverage_note=""
            if [ -n "${coverage}" ]; then
                coverage_note=", coverage $(printf '%s' "${coverage}" | tr ' ' '/')"
            fi
            if [ "${attempt}" -eq 1 ]; then
                detail="$(bench_worst_metric "${attempt_log}")"
                if [ -n "${detail}" ]; then
                    record bench PASS "worst ${detail} vs baseline${coverage_note}, ${elapsed}s"
                else
                    record bench PASS "no regression${coverage_note}, ${elapsed}s"
                fi
            else
                first_text="$(printf '%s' "${first_failed}" | tr '\n' ' ')"
                record bench WARN "flaky: ${first_text:-FAIL} on attempt 1, PASS on attempt ${attempt}/${attempts}${coverage_note}, ${elapsed}s (see $(rel_path "${log}"))" env
            fi
            return
        fi

        # gate_rc == 1。没有指标级 FAIL 的 rc=1（缺指标、torn、samples=0）不是
        # 性能抖动，重跑不会让它消失；直接判 FAIL，不要用重试洗掉。
        failed_list="$(bench_failed_metrics "${attempt_log}")"
        if [ -z "${failed_list}" ]; then
            record bench FAIL "bench_gate FAIL without a metric-level regression, attempt ${attempt}/${attempts} (see $(rel_path "${log}"))" unknown
            log_fail_tail "${attempt_log}" 40
            return
        fi
        first_text="$(printf '%s' "${failed_list}" | tr '\n' ' ')"
        if [ "${attempt}" -eq 1 ]; then
            first_failed="${failed_list}"
            intersect_failed="${failed_list}"
        else
            intersect_failed="$(bench_intersect "${intersect_failed}" "${failed_list}")"
        fi
        union_failed="$(bench_union "${union_failed}" "${failed_list}")"
        if [ "${attempt}" -lt "${attempts}" ]; then
            printf '\n# attempt %d/%d FAIL (%s); re-measuring (--retry %s)\n' \
                "${attempt}" "${attempts}" "${first_text}" "${RETRY}" >>"${log}"
            info "bench: attempt ${attempt}/${attempts} FAIL (${first_text}), re-measuring"
        fi
    done

    elapsed=$(($(now) - start))
    coverage_note=""
    if [ -n "${coverage}" ]; then
        coverage_note=", coverage $(printf '%s' "${coverage}" | tr ' ' '/')"
    fi
    first_text="$(printf '%s' "${first_failed}" | tr '\n' ' ')"

    if [ "${attempts}" -eq 1 ]; then
        # 不重试（--retry 0）：保持旧的单次判定与降噪规则。--fast 默认会重试，
        # 因为共享 runner 上单次 p99 抖动本身就足以打红 required check。
        reports="$(bench_fail_count "${GATE_DIR}/bench-attempt1.log")"
        reports="${reports:-0}"
        noise_suspects="$(bench_noise_count "${GATE_DIR}/bench-attempt1.log")"
        noise_suspects="${noise_suspects:-0}"
        non_w2p99="$(printf '%s\n' "${union_failed}" |
            grep -v -E '^W2\.p99$' | grep -c . 2>/dev/null || true)"
        non_w2p99="${non_w2p99:-0}"
        if [ "${reports}" -gt 0 ] && [ "${noise_suspects}" -ge "${reports}" ]; then
            record bench WARN "${reports} regression(s) inside run noise (see $(rel_path "${log}"))" env
        elif [ "${reports}" -gt 0 ] && [ "${non_w2p99}" -eq 0 ]; then
            record bench WARN "W2.p99 tail is not gateable on a shared host (see $(rel_path "${log}"))" env
        else
            record bench FAIL "${reports} regression(s) (see $(rel_path "${log}"))" unknown
            log_fail_tail "${log}" 40
        fi
        return
    fi

    # 多次尝试收尾。判定顺序（只在全部尝试都 FAIL 时到达这里）：
    #   1) 每次尝试都失败的指标（交集）非空 -> 真回归，FAIL；重试次数再多也不
    #      能把它洗成 PASS。这里**不**套用单次的 may-be-noise 降级：同一指标在
    #      N 次独立测量里每次都超限，已经不是"一次坏运行"。
    #   2) 交集为空（不同指标各失败一次）-> WARN flaky，逐条记在日志里。
    #   3) 复现的只有 W2.p99 -> WARN：W2 每轮 50 个样本，p99 没有判决力，
    #      这是 docs/25-gate.md §8.10 的显式盲区，不是本次新增的放宽。
    intersect_text="$(printf '%s' "${intersect_failed}" | tr '\n' ' ')"
    intersect_non_w2="$(printf '%s\n' "${intersect_failed}" |
        grep -v -E '^W2\.p99$' | grep -c . 2>/dev/null || true)"
    intersect_non_w2="${intersect_non_w2:-0}"
    if [ -n "${intersect_failed}" ] && [ "${intersect_non_w2}" -eq 0 ]; then
        # 只有 W2.p99 复现：仍然是 §8.10 的显式盲区（每轮 50 样本，p99 等于第二次
        # 最坏的 max），记 WARN；其它指标真复现才 FAIL。
        record bench WARN "W2.p99 tail is not gateable; failed in all ${attempts} attempts${coverage_note} (see $(rel_path "${log}"))" env
    elif [ -n "${intersect_failed}" ]; then
        record bench FAIL "${intersect_text} regressed in all ${attempts} attempts${coverage_note} (see $(rel_path "${log}"))" unknown
        log_fail_tail "${log}" 40
    else
        record bench WARN "flaky: no metric failed in all ${attempts} attempts (attempt 1: ${first_text:-none})${coverage_note} (see $(rel_path "${log}"))" env
    fi
}

# ------------------------------------------------------------------ 9. shm
snapshot_shm() {
    if [ -d /dev/shm ]; then
        ls -1 /dev/shm 2>/dev/null | grep -E '^(sem\.)?keel' | sort || true
    fi
}

item_shm() {
    local log="${GATE_DIR}/shm.log"
    local before_file="${GATE_DIR}/shm-before.txt"
    local after_file="${GATE_DIR}/shm-after.txt"
    local before_count after_count new_count new_entries

    new_log "${log}"
    info "shm: check /dev/shm leftovers"

    if [ ! -d /dev/shm ]; then
        record shm WARN "no /dev/shm on this host" env
        return
    fi

    snapshot_shm >"${after_file}"
    before_count=$(grep -c . "${before_file}" 2>/dev/null || true)
    after_count=$(grep -c . "${after_file}" 2>/dev/null || true)
    before_count="${before_count:-0}"
    after_count="${after_count:-0}"
    new_entries=$(comm -13 "${before_file}" "${after_file}")
    new_count=$(printf '%s\n' "${new_entries}" | grep -c . 2>/dev/null || true)
    new_count="${new_count:-0}"

    {
        printf 'before (%s):\n' "${before_count}"
        cat "${before_file}"
        printf '\nafter (%s):\n' "${after_count}"
        cat "${after_file}"
        printf '\nnew during this run (%s):\n' "${new_count}"
        printf '%s\n' "${new_entries}"
    } >>"${log}"

    if [ "${new_count}" -gt 0 ]; then
        # 默认只告警：三台测试机是共享的，别的 agent/进程会在门禁运行期间建段，
        # 无法仅凭"前后差集"证明是我们留下的。独占的基准机上可以设
        # KEEL_GATE_STRICT_SHM=1 把它升级为 FAIL。
        if [ "${KEEL_GATE_STRICT_SHM:-0}" = "1" ]; then
            record shm FAIL "${new_count} keel segment(s) appeared during this run (see $(rel_path "${log}"))" unknown
        else
            record shm WARN "${new_count} keel segment(s) appeared during this run (shared host? see log)" env
        fi
        printf '%s\n' "${new_entries}" | sed 's/^/    /' >&2
    elif [ "${after_count}" -gt 0 ]; then
        # 跑之前就存在：共享测试机上可能是别的 agent 留下的孤儿段，只告警。
        record shm WARN "${after_count} pre-existing keel segment(s) in /dev/shm" env
    else
        record shm PASS "clean: no keel segments in /dev/shm"
    fi
}

# ------------------------------------------------------------------ 主流程
printf 'keel gate\n' >&2
printf '    host      : %s (%s)\n' "$(hostname 2>/dev/null || echo unknown)" "$(uname -m 2>/dev/null || echo unknown)" >&2
printf '    root      : %s\n' "${ROOT}" >&2
printf '    build dir : %s\n' "$(rel_path "${BUILD_DIR}")" >&2
printf '    mode      : %s\n' "$([ "${FAST}" -eq 1 ] && echo 'fast' || echo 'full')" >&2
printf '    logs      : %s\n' "$(rel_path "${GATE_DIR}")/" >&2
if [ -r /proc/loadavg ]; then
    # 时间/CPU 类测试失败时，先看这个数：共享机上的 FAIL 经常是宿主负载。
    printf '    load      : %s\n' "$(cut -d' ' -f1-3 /proc/loadavg)" >&2
fi

START_ALL="$(now)"

# 快照必须在任何测试之前：后面用 before/after 的差集区分"本次泄漏"和"历史遗留"。
snapshot_shm >"${GATE_DIR}/shm-before.txt"

item_build
item_exe
item_headers
item_format
item_ctest
item_asan
item_xproc
item_bench
item_shm

TABLE_FILE="${GATE_DIR}/summary.txt"
print_table() {
    local i singular suffix=""
    [ "${BENCH_NA}" -eq 1 ] && suffix=", bench N/A"
    for i in "${!ITEM_NAME[@]}"; do
        printf '[%-4s] %-14s %s  [cause=%s]\n' \
            "${ITEM_STATE[$i]}" "${ITEM_NAME[$i]}" "${ITEM_DETAIL[$i]}" "${ITEM_CAUSE[$i]}"
    done
    if [ "${FAILURES}" -gt 0 ]; then
        if [ "${FAILURES}" -eq 1 ]; then
            printf 'VERDICT: FAIL (1 failure%s)\n' "${suffix}"
        else
            printf 'VERDICT: FAIL (%d failures%s)\n' "${FAILURES}" "${suffix}"
        fi
    elif [ "${WARNINGS}" -gt 0 ]; then
        if [ "${WARNINGS}" -eq 1 ]; then
            printf 'VERDICT: PASS (1 warning%s)\n' "${suffix}"
        else
            printf 'VERDICT: PASS (%d warnings%s)\n' "${WARNINGS}" "${suffix}"
        fi
    elif [ -n "${suffix}" ]; then
        printf 'VERDICT: PASS (bench N/A)\n'
    else
        printf 'VERDICT: PASS\n'
    fi
}

print_table | tee "${TABLE_FILE}"

if [ -n "${OUT}" ]; then
    mkdir -p "$(dirname "${OUT}")" 2>/dev/null || true
    # 用 -ef 比较，而不是字符串：--out build/gate/summary.txt 和绝对路径是同一个文件。
    if [ ! "${TABLE_FILE}" -ef "${OUT}" ]; then
        cp "${TABLE_FILE}" "${OUT}" || printf 'gate.sh: 无法写 --out %s\n' "${OUT}" >&2
    fi
fi

printf '\n总耗时 %ss，日志目录 %s\n' "$(($(now) - START_ALL))" "$(rel_path "${GATE_DIR}")/" >&2

if [ "${FAILURES}" -gt 0 ]; then
    exit 1
fi
exit 0
