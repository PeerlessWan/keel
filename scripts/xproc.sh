#!/usr/bin/env bash
# =============================================================================
# scripts/xproc.sh —— 跨进程测试标准套件（一张"跨进程健康度"视图）
#
# 为什么需要这个脚本
# ------------------
# ctest 把跨进程用例和进程内用例混在一个列表里，看不到"跨进程"这一层的健康度。
# 更要紧的是：TSan 的影子内存是进程内的，对 /dev/shm 里**另一个进程**的写完全
# 看不见（见 docs/30-sanitizers.md、docs/54-xproc.md），而数据面整个是跨进程的
# ——所以跨进程 seqlock 的内存序正确性没有任何自动化验证。这个脚本是那层验证
# 的入口：
#
#   1. 一条命令跑全部 9 个跨进程用例，每个重复 N 次（默认 5），报告 flaky；
#   2. 每个用例**前后**都对 /dev/shm 拍快照。判定"泄漏"时不用全局 grep，而是
#      给每次运行一个唯一标签 KEEL_XPROC_TAG，嵌进用例创建的段名里（见
#      tests/xproc_tag.h）：只有名字里带本次标签、又没被清理的段才算泄漏。
#      共享测试机上别的 agent 的段（soak_test / robot 示例…）只作参考信息；
#   3. 在三种敌意环境下复跑：打满 CPU / taskset 限 2 核 / ulimit -v 低内存。
#      判据是 torn 必须仍为 0、用例仍必须 PASS、/dev/shm 仍必须干净；
#   4. 汇总成健康度表（PASS 率、torn 总数、耗时、泄漏），并按 (环境 × 用例)
#      给出敌意环境矩阵。
#
# 用法
# ----
#   bash scripts/xproc.sh                    # 正常环境，5 次/用例
#   bash scripts/xproc.sh --env all          # 正常 + 三种敌意环境
#   bash scripts/xproc.sh --env cpu --reps 10
#   bash scripts/xproc.sh --cases "shm_ring lvis_cross" --reps 5
#   bash scripts/xproc.sh --gate             # 门禁预设：2 次 + 正常/taskset
#   bash scripts/xproc.sh --list
#   bash scripts/xproc.sh --with-extra       # 额外跑 wakeup / coalesce（也 fork 子进程）
#
# 退出码：0 = 全部 PASS、无 flaky、无泄漏、torn 全 0；1 = 有不达标项；2 = 用法/环境错误。
#
# 用例退出码的消费方式：除 lvis_cross / pipeline_ipc 要额外看一行日志外，rc != 0 一律
# 判 FAIL。lvis_test --cross 以前**永远** exit 0（父进程发现子进程失败也返回 0），
# 只能靠日志猜；现在它按三态退出（0/1/2，见 tests/lvis_test.cc 文件头），分类器仍然
# 保留日志核对作为第二道防线。
#
# 与 ctest 的关系：正常环境的那一轮是 ctest 里跨进程用例的超集（ctest 只跑
# loan_xproc_test / discovery_test / service_test / borrow_shm_test / shm_ring_test
# / shm_rtt_test 各一次，且没有 lvis --cross、pipeline_ipc、没有重复与泄漏检查）。
# ctest 仍然保留：它是"每次提交都跑"的快门禁，本脚本是"要看跨进程这一层到底
# 稳不稳"时的标准入口。接进 gate.sh 的方式见 docs/54-xproc.md §5。
# =============================================================================

set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="${KEEL_BUILD_DIR:-${ROOT}/build/linux}"

REPS=5
ENVS=(normal)
TIMEOUT_S=180
LVIS_SECONDS="${KEEL_XPROC_LVIS_SECONDS:-5}"

# 敌意环境的单次运行上限：一张"敌意"测试不该把机器（和门禁）拖死。
# 超过这个时间的用例视为 TIMEOUT，而不是继续等下去。
HOSTILE_CAP_S="${KEEL_XPROC_HOSTILE_CAP:-30}"

# 敌意环境参数。都可以用环境变量或命令行覆盖，方便在更弱的机器上调小。
LOAD_PROCS="${KEEL_XPROC_LOAD_PROCS:-}"        # 空 = max(8, nproc)
TASKSET_CPUS="${KEEL_XPROC_TASKSET_CPUS:-0,1}"
LOWMEM_KB="${KEEL_XPROC_LOWMEM_KB:-262144}"    # ulimit -v（KB）→ 256 MB
LOAD_CAP_S=""                                  # 空 = max(60, hostile_cap*2)

LOG_DIR=""
RUN_ROOT=""
KEEP_RUN=0
WITH_EXTRA=0
CASES=()

DEFAULT_CASES=(shm_ring shm_rtt borrow_shm loan_xproc lvis_cross discovery service gateway pipeline_ipc)
EXTRA_CASES=(wakeup coalesce)

LOAD_PIDS=()

# ---------------------------------------------------------------- 输出
info() { printf '==> %s\n' "$*"; }
warn() { printf '[warn] %s\n' "$*" >&2; }
die() {
    printf 'xproc.sh: %s\n' "$*" >&2
    exit 2
}

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/xproc.sh [选项]

运行:
  --reps N            每个用例重复次数（默认 5；跨进程门禁要求 >= 5）
  --cases "a b c"     只跑指定用例（见 --list）
  --env LIST          逗号或空格分隔：normal|cpu|taskset|lowmem|all（默认 normal）
  --with-extra        额外跑 wakeup / coalesce（也 fork 子进程，但不在 9 个核心用例里）
  --gate              门禁预设：--reps 2 --env normal,taskset --lvis-seconds 2
                      （单独给出，后面再跟别的参数以"后者为准"的方式覆盖）
  --timeout SEC       正常环境单次运行的超时（默认 180s；lvis_cross 自动加长）
  --hostile-cap SEC   敌意环境单次运行的上限（默认 30s，别把机器拖死）
  --lvis-seconds N    lvis_test --cross 的时长（默认 5s → 5000 个样本）
  --list              列出用例与所需二进制
  --build-dir DIR     构建目录（默认 <root>/build/linux，可用 KEEL_BUILD_DIR）
  --log-dir DIR       日志目录（默认 <build-dir>/xproc/<时间戳>）
  --keep-run          保留每个用例的独立运行目录（默认跑完删除）
  -q, --quiet         不打印每个用例的逐次结果行（汇总/矩阵照旧）
  -h, --help          显示本帮助

敌意环境（仅 --env cpu|taskset|lowmem|all 时生效）:
  --load-procs N      打满 CPU 的负载进程数（默认 max(8, nproc)）
  --taskset-cpus LIST taskset 允许的核（默认 0,1）
  --lowmem-kb N       ulimit -v 的值，KB（默认 262144 = 256 MB）

环境变量: KEEL_XPROC_LOAD_PROCS / KEEL_XPROC_TASKSET_CPUS / KEEL_XPROC_LOWMEM_KB /
          KEEL_XPROC_HOSTILE_CAP / KEEL_XPROC_LOAD_CAP / KEEL_XPROC_LVIS_SECONDS

泄漏判定: 每个 (环境, 用例, 轮次) 都有唯一标签 KEEL_XPROC_TAG，用例把它嵌进
          自己创建的段名（tests/xproc_tag.h）。只有"带本次标签且运行后仍存在"
          的段才算泄漏；/dev/shm 里其它进程的段只作参考信息打印。
USAGE_EOF
}

# ---------------------------------------------------------------- 用例定义
# load_case <name> 之后可读：CASE_BIN / CASE_ARGS / CASE_TIMEOUT / CASE_TORN /
#                            CASE_VERDICT / CASE_DATA
#   CASE_TORN=report  用例自己打印 torn=N（或 "torn / evicted: N / M"）
#   CASE_TORN=report_loan  同上，但 loan_xproc 的 "lagging reader" 行除外（见 torn_of_loan）
#   CASE_TORN=proxy   用例没有 torn 计数；用 read_errors 当代理（tear 会计入其中）
#   CASE_TORN=none    用例结构上没有数据面读者，torn 不适用
#   CASE_VERDICT=exit      退出码即结论
#   CASE_VERDICT=lvis_cross  lvis_test --cross 按三态退出（见 tests/lvis_test.cc 文件头），
#                           rc 是权威判据；classify 再核对 child exit / samples 作为第二道
#   CASE_VERDICT=pipeline   还要看到 "RESULT: OK (lossless ...)"
#   CASE_DATA=yes     真的 fork/exec 了第二个进程（"跨进程"的字面含义）
#
# 注意：CASE_VERDICT 只是给读代码的人看的标签，真正的分派在 classify() 里按
# **用例名**做（下面的 load_case 里也照样把它设对，免得标签和实际行为对不上）。
load_case() {
    CASE_BIN=""
    CASE_ARGS=()
    CASE_TIMEOUT="${TIMEOUT_S}"
    CASE_TORN="report"
    CASE_VERDICT="exit"
    CASE_DATA="yes"
    case "$1" in
        shm_ring)
            CASE_BIN="${BUILD_DIR}/shm_ring_test"
            ;;
        shm_rtt)
            CASE_BIN="${BUILD_DIR}/shm_rtt_test"
            ;;
        borrow_shm)
            CASE_BIN="${BUILD_DIR}/borrow_shm_test"
            ;;
        loan_xproc)
            CASE_BIN="${BUILD_DIR}/loan_xproc_test"
            CASE_TIMEOUT=$((TIMEOUT_S > 240 ? TIMEOUT_S : 240))
            CASE_TORN="report_loan"
            ;;
        lvis_cross)
            CASE_BIN="${BUILD_DIR}/lvis_test"
            CASE_ARGS=(--cross "${LVIS_SECONDS}")
            CASE_TIMEOUT=$((LVIS_SECONDS + TIMEOUT_S))
            CASE_VERDICT="lvis_cross"
            ;;
        discovery)
            CASE_BIN="${BUILD_DIR}/discovery_test"
            CASE_TORN="none"
            ;;
        service)
            CASE_BIN="${BUILD_DIR}/service_test"
            CASE_TORN="none"
            ;;
        gateway)
            # 不发 fork，但 Publisher/Subscriber 仍然在 /dev/shm 里建通道段，
            # 收尾同样必须 unlink；tests/xproc_tag.h 的标签也覆盖它。
            CASE_BIN="${BUILD_DIR}/gateway_test"
            CASE_TORN="none"
            CASE_DATA="no"
            ;;
        pipeline_ipc)
            CASE_BIN="${BUILD_DIR}/pipeline_ipc"
            CASE_TORN="proxy"
            CASE_VERDICT="pipeline"
            ;;
        wakeup)
            CASE_BIN="${BUILD_DIR}/wakeup_test"
            CASE_TORN="none"
            ;;
        coalesce)
            CASE_BIN="${BUILD_DIR}/coalesce_test"
            CASE_TORN="none"
            ;;
        *)
            return 1
            ;;
    esac
    return 0
}

case_desc() {
    case "$1" in
        shm_ring) echo "环形缓冲跨进程：父写 2000 条 / 4 个读者进程" ;;
        shm_rtt) echo "跨进程往返延迟 20000 轮（req/ack 两个环）" ;;
        borrow_shm) echo "跨进程原地借用（1 MB 槽，借用期间不可覆盖）" ;;
        loan_xproc) echo "跨进程 Loan 五组：基本/半写/SIGKILL/正常退出/写者竞争" ;;
        lvis_cross) echo "M-LAT-02 跨进程单向延迟，${LVIS_SECONDS}s @ 1 kHz" ;;
        discovery) echo "跨进程注册表：父注册 / 子查询 / 子崩溃回收" ;;
        service) echo "跨进程服务请求/响应（含子进程被 SIGKILL）" ;;
        gateway) echo "网关通道（单进程，但通道段在 /dev/shm 里）" ;;
        pipeline_ipc) echo "双进程三级管线示例（examples/pipeline_ipc）" ;;
        wakeup) echo "跨进程唤醒延迟（额外）" ;;
        coalesce) echo "跨进程合并/丢弃（额外）" ;;
        *) echo "" ;;
    esac
}

# 标签里的短代号。段名有长度上限（discovery 的注册表项名只有 64 字节，
# 见 include/keel/discovery.h 的 kMaxNameBytes），所以标签必须短：
# 用例自己的名字往往已经用掉 35~40 字节。
case_code() {
    case "$1" in
        shm_ring) echo ring ;;
        shm_rtt) echo rtt ;;
        borrow_shm) echo brw ;;
        loan_xproc) echo loan ;;
        lvis_cross) echo lvis ;;
        discovery) echo disc ;;
        service) echo svc ;;
        gateway) echo gw ;;
        pipeline_ipc) echo pipe ;;
        wakeup) echo wkup ;;
        coalesce) echo coal ;;
        *) echo x ;;
    esac
}

env_code() {
    case "$1" in
        normal) echo n ;;
        cpu) echo c ;;
        taskset) echo t ;;
        lowmem) echo m ;;
        *) echo x ;;
    esac
}

# ---------------------------------------------------------------- /dev/shm 快照
SHM_OK=0
if [ -d /dev/shm ]; then
    SHM_OK=1
fi

# snapshot_to <file>：每行 "<名字>\t<字节数>"，按名字排序。
snapshot_to() {
    if [ "${SHM_OK}" -ne 1 ]; then
        : >"$1"
        return 0
    fi
    find /dev/shm -mindepth 1 -maxdepth 1 -printf '%f\t%s\n' 2>/dev/null | LC_ALL=C sort >"$1" ||
        : >"$1"
}

shm_names() { cut -f1 "$1" 2>/dev/null; }
count_entries() { wc -l <"$1" 2>/dev/null | tr -d ' '; }

# new_names <before> <after>：运行期间新出现的段名（只比名字）。
new_names() {
    comm -13 <(shm_names "$1") <(shm_names "$2") 2>/dev/null
}

# ---------------------------------------------------------------- 敌意环境
stop_load() {
    local pid
    for pid in ${LOAD_PIDS[@]+"${LOAD_PIDS[@]}"}; do
        kill -TERM "${pid}" 2>/dev/null || true
    done
    for pid in ${LOAD_PIDS[@]+"${LOAD_PIDS[@]}"}; do
        wait "${pid}" 2>/dev/null || true
    done
    LOAD_PIDS=()
}

start_load() {
    stop_load
    # 负载用 nice +10，且每个进程都套 timeout：即使本脚本被 SIGKILL，
    # 负载也会在 LOAD_CAP_S 后自己消失，不会把共享测试机一直拖死。
    if command -v stress-ng >/dev/null 2>&1; then
        nice -n 10 timeout "${LOAD_CAP_S}" stress-ng --cpu "${LOAD_PROCS}" --quiet \
            >/dev/null 2>&1 &
        LOAD_PIDS+=($!)
    else
        local i
        for ((i = 0; i < LOAD_PROCS; ++i)); do
            nice -n 10 timeout "${LOAD_CAP_S}" yes >/dev/null 2>&1 &
            LOAD_PIDS+=($!)
        done
    fi
    # 等负载真正跑起来，否则前几个用例可能落在空窗里。
    sleep 0.5
}

# run_case_body <env>：在已建立的 cwd 下按环境跑一次，返回用例退出码。
# 超时用 timeout 包住；lowmem 用子 shell 设 ulimit，设不上返回 99（环境失败）。
run_case_body() {
    local env="$1"
    local cap="${CASE_TIMEOUT}"
    if [ "${env}" != "normal" ] && [ "${HOSTILE_CAP_S}" -lt "${cap}" ]; then
        cap="${HOSTILE_CAP_S}"
    fi
    local -a timed=(timeout --kill-after=5 "${cap}" "${CASE_BIN}" ${CASE_ARGS[@]+"${CASE_ARGS[@]}"})
    case "${env}" in
        normal | cpu)
            "${timed[@]}"
            return $?
            ;;
        taskset)
            taskset -c "${TASKSET_CPUS}" "${timed[@]}"
            return $?
            ;;
        lowmem)
            (
                ulimit -v "${LOWMEM_KB}" 2>/dev/null || exit 99
                exec "${timed[@]}"
            )
            return $?
            ;;
        *)
            return 98
            ;;
    esac
}

# ---------------------------------------------------------------- 结果解析
# torn_of <log>：把用例打印的所有 torn 计数相加。
torn_of() {
    local log="$1"
    local a=0 b=0
    a=$(grep -oE 'torn[[:space:]]*=[[:space:]]*[0-9]+' "${log}" 2>/dev/null |
        grep -oE '[0-9]+$' | awk '{t += $1} END {print t + 0}')
    # shm_rtt_test / lvis_test 的格式："torn / evicted: 0 / 0"
    b=$(grep -oE 'torn[[:space:]]*/[[:space:]]*evicted:[[:space:]]*[0-9]+' "${log}" 2>/dev/null |
        grep -oE '[0-9]+$' | awk '{t += $1} END {print t + 0}')
    echo $((${a:-0} + ${b:-0}))
}

# read_errors_of <log>：pipeline_ipc 没有 torn 计数，用 read_errors 当代理。
read_errors_of() {
    local log="$1"
    grep -oE 'read_errors=[0-9]+' "${log}" 2>/dev/null |
        cut -d= -f2 | awk '{t += $1} END {print t + 0}'
}

# torn_of_loan <log>：loan_xproc 的 "torn=" 有两个含义，不能直接求和。
#   "reads=... torn=0 ..."         并发读者：必须为 0（用例内部断言）
#   "lagging reader: ... torn=N"   被写者甩下的读者：N > 0 是**预期**行为
#                                  （用例断言的是 bad=0：没有拼接过整帧）
# 只累加前者，否则套件会把自己设计好的场景判成 TORN。
torn_of_loan() {
    local log="$1"
    grep -vE 'lagging reader' "${log}" 2>/dev/null |
        grep -oE 'torn[[:space:]]*=[[:space:]]*[0-9]+' 2>/dev/null |
        grep -oE '[0-9]+$' | awk '{t += $1} END {print t + 0}'
}

# classify <case> <rc> <log>：输出 PASS / FAIL / SKIP / TIMEOUT / ENVFAIL
classify() {
    local case_name="$1" rc="$2" log="$3"
    if [ "${rc}" -eq 99 ]; then
        echo ENVFAIL
        return
    fi
    if [ "${rc}" -eq 124 ] || [ "${rc}" -eq 137 ]; then
        echo TIMEOUT
        return
    fi
    # 退出码是权威判据：**先**看 rc，**再**看 `[skip]` 标记。原来的顺序相反，
    # 于是"打了行首 [skip] 却以非 0 退出"的用例会被判成 SKIP（假绿）——那正是
    # 本套件与 docs/74-silent-pass.md 要消灭的"没跑却报通过"。合法的跳过一律
    # exit 0，所以这个顺序不会把真正的 skip 判红。
    if [ "${rc}" -ne 0 ]; then
        echo FAIL
        return
    fi
    if grep -qE '^\[skip\]' "${log}" 2>/dev/null; then
        echo SKIP
        return
    fi
    case "${case_name}" in
        lvis_cross)
            # lvis_test --cross 现在自己按三态退出（0=量到了，1=没跑起来/判据不成立，
            # 2=没有任何 case 被执行，单个 case 的 3 会被汇总成 0 或 1），所以上面的
            # `rc -ne 0 -> FAIL`（在 `[skip]` 之前）就是权威判据。这里保留
            # child exit / samples 的核对作为**第二道防线**：rc==0 但日志显示
            # 子进程异常或 0 个样本，仍然判 FAIL
            # （有人拿旧二进制来跑时，旧版本永远 exit 0，靠的就是这一道）。
            # 注意：p99 的判据在这类共享机上是抖动的（实测空闲时也有 380 us），
            # 所以这里只看"子进程是否正常退出 + 是否真的采到了样本"。
            local child samples
            child=$(sed -n 's/^child exit[[:space:]]*:[[:space:]]*\(-\{0,1\}[0-9]\+\).*/\1/p' "${log}" |
                tail -n 1)
            samples=$(sed -n 's/^samples[[:space:]]*:[[:space:]]*\([0-9]\+\).*/\1/p' "${log}" |
                awk '{ if ($1 + 0 > m) m = $1 + 0 } END { printf "%d", m + 0 }')
            if [ "${child:-1}" != "0" ] || [ "${samples:-0}" -eq 0 ]; then
                echo FAIL
            else
                echo PASS
            fi
            ;;
        pipeline_ipc)
            # 子进程也会打印 "RESULT: OK (child: ...)"，所以匹配父进程那一行。
            if grep -qE 'RESULT: OK \(lossless' "${log}" 2>/dev/null; then
                echo PASS
            else
                echo FAIL
            fi
            ;;
        *)
            echo PASS
            ;;
    esac
}

# ---------------------------------------------------------------- 主流程
ts_utc() { date -u +%Y%m%dT%H%M%SZ; }

# 轮询解析参数
PARSED_CASES=""
ENV_ARG=""
QUIET=0
GATE_MODE=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --reps)
            [ "$#" -ge 2 ] || die "--reps 需要一个正整数"
            REPS="$2"
            shift
            ;;
        --cases)
            [ "$#" -ge 2 ] || die "--cases 需要一个用例名列表"
            PARSED_CASES="$2"
            shift
            ;;
        --env)
            [ "$#" -ge 2 ] || die "--env 需要 normal|cpu|taskset|lowmem|all"
            ENV_ARG="$2"
            shift
            ;;
        --with-extra) WITH_EXTRA=1 ;;
        --gate)
            # 门禁用预设：够短、够有覆盖面。后面的参数可以覆盖这里的值。
            GATE_MODE=1
            REPS=2
            ENV_ARG="normal,taskset"
            LVIS_SECONDS=2
            ;;
        --quiet | -q) QUIET=1 ;;
        --timeout)
            [ "$#" -ge 2 ] || die "--timeout 需要秒数"
            TIMEOUT_S="$2"
            shift
            ;;
        --hostile-cap)
            [ "$#" -ge 2 ] || die "--hostile-cap 需要秒数"
            HOSTILE_CAP_S="$2"
            shift
            ;;
        --lvis-seconds)
            [ "$#" -ge 2 ] || die "--lvis-seconds 需要秒数"
            LVIS_SECONDS="$2"
            shift
            ;;
        --build-dir)
            [ "$#" -ge 2 ] || die "--build-dir 需要目录"
            BUILD_DIR="$2"
            shift
            ;;
        --log-dir)
            [ "$#" -ge 2 ] || die "--log-dir 需要目录"
            LOG_DIR="$2"
            shift
            ;;
        --keep-run) KEEP_RUN=1 ;;
        --load-procs)
            [ "$#" -ge 2 ] || die "--load-procs 需要个数"
            LOAD_PROCS="$2"
            shift
            ;;
        --taskset-cpus)
            [ "$#" -ge 2 ] || die "--taskset-cpus 需要 CPU 列表"
            TASKSET_CPUS="$2"
            shift
            ;;
        --lowmem-kb)
            [ "$#" -ge 2 ] || die "--lowmem-kb 需要 KB 数"
            LOWMEM_KB="$2"
            shift
            ;;
        --list)
            printf '核心用例（默认全部运行）:\n'
            for c in "${DEFAULT_CASES[@]}"; do
                load_case "${c}"
                printf '  %-12s %-52s %s\n' "${c}" "$(case_desc "${c}")" "${CASE_BIN}"
            done
            printf '\n额外用例（--with-extra）:\n'
            for c in "${EXTRA_CASES[@]}"; do
                load_case "${c}"
                printf '  %-12s %-52s %s\n' "${c}" "$(case_desc "${c}")" "${CASE_BIN}"
            done
            exit 0
            ;;
        -h | --help)
            usage
            exit 0
            ;;
        *)
            die "未知参数: $1（--help 看用法）"
            ;;
    esac
    shift
done

case "${REPS}" in
    '' | *[!0-9]*) die "--reps 需要正整数（收到: ${REPS}）" ;;
esac
for numeric in TIMEOUT_S HOSTILE_CAP_S LVIS_SECONDS LOWMEM_KB; do
    value="${!numeric}"
    case "${value}" in
        '' | *[!0-9]*) die "${numeric} 需要正整数（收到: ${value}）" ;;
    esac
done
[ "${REPS}" -ge 1 ] || die "--reps 必须大于 0"
[ "${HOSTILE_CAP_S}" -ge 1 ] || die "--hostile-cap 必须大于 0"

# 负载进程数与每个负载进程的寿命下限。
if [ -z "${LOAD_PROCS}" ]; then
    LOAD_PROCS="$(nproc 2>/dev/null || echo 8)"
    [ "${LOAD_PROCS}" -lt 8 ] && LOAD_PROCS=8
fi
if [ -z "${LOAD_CAP_S}" ]; then
    LOAD_CAP_S=$((HOSTILE_CAP_S * 2))
    [ "${LOAD_CAP_S}" -lt 60 ] && LOAD_CAP_S=60
fi

if [ "${REPS}" -lt 5 ] && [ "${GATE_MODE}" -eq 0 ]; then
    warn "每个用例只跑 ${REPS} 次：跨进程套件的门禁要求至少 5 次（flaky 需要样本量）"
fi

# 用例列表
if [ -n "${PARSED_CASES}" ]; then
    read -r -a CASES <<<"${PARSED_CASES}"
    for c in "${CASES[@]}"; do
        load_case "${c}" || die "未知用例: ${c}（--list 看可用列表）"
    done
else
    CASES=("${DEFAULT_CASES[@]}")
    if [ "${WITH_EXTRA}" -eq 1 ]; then
        CASES+=("${EXTRA_CASES[@]}")
    fi
fi

# 环境列表
if [ -z "${ENV_ARG}" ]; then
    ENVS=(normal)
else
    ENVS=()
    for e in ${ENV_ARG//,/ }; do
        case "${e}" in
            all) ENVS+=(normal cpu taskset lowmem) ;;
            normal | cpu | taskset | lowmem) ENVS+=("${e}") ;;
            *) die "未知环境: ${e}（normal|cpu|taskset|lowmem|all）" ;;
        esac
    done
fi
# 去重，保持顺序
declare -A seen_env=()
dedup=()
for e in "${ENVS[@]}"; do
    if [ -z "${seen_env[${e}]:-}" ]; then
        seen_env[${e}]=1
        dedup+=("${e}")
    fi
done
ENVS=("${dedup[@]}")

# 环境前提检查：宁可 2 退出，也不要跑出一堆"看起来 PASS 其实没生效"的结果。
for e in "${ENVS[@]}"; do
    case "${e}" in
        taskset)
            command -v taskset >/dev/null 2>&1 || die "taskset 不存在：无法做 --env taskset"
            nproc_here=$(nproc 2>/dev/null || echo 1)
            if [ "${nproc_here}" -lt 2 ]; then
                die "只有 ${nproc_here} 个核，不能做 --env taskset（需要至少 2 核）"
            fi
            taskset -c "${TASKSET_CPUS}" true 2>/dev/null ||
                die "taskset -c ${TASKSET_CPUS} 不可用（CPU 列表越界？）"
            ;;
        lowmem)
            ( ulimit -v "${LOWMEM_KB}" 2>/dev/null ) ||
                die "无法设置 ulimit -v ${LOWMEM_KB}（内核/容器限制？）"
            ;;
        cpu)
            command -v yes >/dev/null 2>&1 || die "yes 不存在（coreutils）"
            ;;
    esac
done

if [ -z "${LOG_DIR}" ]; then
    LOG_DIR="${BUILD_DIR}/xproc/$(ts_utc)"
fi
mkdir -p "${LOG_DIR}" || die "无法创建日志目录 ${LOG_DIR}"
RESULTS="${LOG_DIR}/results.tsv"
: >"${RESULTS}"

RUN_ROOT="$(mktemp -d /tmp/xproc-env.XXXXXX)" || die "无法创建 /tmp/xproc-env.*"
cleanup() {
    stop_load
    if [ "${KEEP_RUN}" -eq 0 ] && [ -n "${RUN_ROOT}" ] && [ -d "${RUN_ROOT}" ]; then
        rm -rf "${RUN_ROOT}"
    fi
}
trap cleanup EXIT INT TERM

# ---------------------------------------------------------------- 环境自检
printf 'xproc 跨进程套件\n'
printf '  root      : %s\n' "${ROOT}"
printf '  build dir : %s\n' "${BUILD_DIR}"
printf '  logs      : %s\n' "${LOG_DIR}"
printf '  run dirs  : %s%s\n' "${RUN_ROOT}" "$([ "${KEEP_RUN}" -eq 1 ] && echo '（保留）' || echo '（跑完删除）')"
printf '  reps      : %s x %s\n' "${REPS}" "$([ "${REPS}" -eq 1 ] && echo 'run' || echo 'runs')"
printf '  envs      : %s\n' "${ENVS[*]}"
if command -v stress-ng >/dev/null 2>&1; then
    printf '  cpu load  : stress-ng --cpu %s (nice 10, cap %ss)\n' "${LOAD_PROCS}" "${LOAD_CAP_S}"
else
    printf '  cpu load  : %s x (yes > /dev/null) (nice 10, cap %ss)\n' "${LOAD_PROCS}" "${LOAD_CAP_S}"
fi
printf '  taskset   : %s\n' "${TASKSET_CPUS}"
printf '  lowmem    : ulimit -v %s KB (%s MB)\n' "${LOWMEM_KB}" "$((LOWMEM_KB / 1024))"
printf '  hostile   : 单次运行上限 %ss\n' "${HOSTILE_CAP_S}"
printf '  host      : %s, %s cores, load %s\n' "$(uname -m 2>/dev/null || echo unknown)" \
    "$(nproc 2>/dev/null || echo '?')" "$(cut -d' ' -f1-3 /proc/loadavg 2>/dev/null || echo '?')"
if [ "${SHM_OK}" -eq 1 ]; then
    printf '  /dev/shm  : %s KB free of %s KB\n' "$(df -Pk /dev/shm 2>/dev/null | awk 'NR==2 {print $4}')" \
        "$(df -Pk /dev/shm 2>/dev/null | awk 'NR==2 {print $2}')"
else
    printf '  /dev/shm  : 不存在（用例会 skip 或失败）\n'
fi

# 检查二进制
missing=()
for c in "${CASES[@]}"; do
    load_case "${c}"
    if [ ! -x "${CASE_BIN}" ]; then
        missing+=("${c}:${CASE_BIN}")
    fi
done
if [ "${#missing[@]}" -gt 0 ]; then
    printf '\n以下用例的二进制不存在（先构建：bash scripts/build_linux.sh --build --jobs 4）:\n' >&2
    printf '  %s\n' "${missing[@]}" >&2
    exit 2
fi

# 基线快照：区分"本来就有的段"和"我们跑出来的段"。
BASE_SNAPSHOT="${LOG_DIR}/shm-baseline.tsv"
snapshot_to "${BASE_SNAPSHOT}"
BASE_COUNT=$(count_entries "${BASE_SNAPSHOT}")
printf '  /dev/shm  : %s entries before the run\n' "${BASE_COUNT:-0}"
if [ "${BASE_COUNT:-0}" -gt 0 ]; then
    printf '              （已存在，不算本套件的泄漏）: %s\n' \
        "$(shm_names "${BASE_SNAPSHOT}" | tr '\n' ' ')"
fi

# ---------------------------------------------------------------- 跑
total_runs=0
for env in "${ENVS[@]}"; do
    printf '\n================================================================================\n'
    printf ' 环境: %s\n' "${env}"
    case "${env}" in
        normal) printf '   基准环境（共享测试机上的真实负载照旧）\n' ;;
        cpu) printf '   %s 个 CPU 打满进程（nice 10，每个都有 timeout 上限 %ss）\n' "${LOAD_PROCS}" "${LOAD_CAP_S}" ;;
        taskset) printf '   taskset -c %s（只有 2 个核可用，父子进程争同一批核）\n' "${TASKSET_CPUS}" ;;
        lowmem) printf '   ulimit -v %s KB（%s MB 虚拟内存上限）\n' "${LOWMEM_KB}" "$((LOWMEM_KB / 1024))" ;;
    esac
    printf '================================================================================\n'

    for case_name in "${CASES[@]}"; do
        load_case "${case_name}"
        if [ ! -x "${CASE_BIN}" ]; then
            printf '  %-12s 缺少二进制 %s\n' "${case_name}" "${CASE_BIN}"
            continue
        fi

        for ((rep = 1; rep <= REPS; ++rep)); do
            total_runs=$((total_runs + 1))
            # 唯一标签：带上 pid，几个 agent 并发跑同一套件也不会撞名。
            # 短是硬约束（见 case_code 的注释），完整含义写在 tags.tsv 里。
            TAG="xproc-$(env_code "${env}")${rep}-$(case_code "${case_name}")-$(printf '%05x' $$)"
            printf '%s\t%s\t%s\t%s\n' "${TAG}" "${env}" "${case_name}" "${rep}" >>"${LOG_DIR}/tags.tsv"
            run_dir="${RUN_ROOT}/${case_name}-${env}-${rep}"
            mkdir -p "${run_dir}"
            log="${LOG_DIR}/${env}.${case_name}.r${rep}.log"
            before="${LOG_DIR}/${env}.${case_name}.r${rep}.shm-before"
            after="${LOG_DIR}/${env}.${case_name}.r${rep}.shm-after"

            # ---- 敌意环境准备
            if [ "${env}" = "cpu" ]; then
                start_load
            fi

            # ---- 命名隔离：用例把这些前缀/标签嵌进自己创建的每一个段名。
            export KEEL_XPROC_TAG="${TAG}"
            if [ "${case_name}" = "pipeline_ipc" ]; then
                # 示例的段名是固定的，只能靠完整前缀隔离（见 examples/pipeline_ipc.cc）。
                export KEEL_IPC_PREFIX="${TAG}."
            fi

            snapshot_to "${before}"
            before_count=$(count_entries "${before}")
            t0=$(date +%s%N)
            (
                cd "${run_dir}" || exit 97
                run_case_body "${env}"
            ) >"${log}" 2>&1
            rc=$?
            t1=$(date +%s%N)
            snapshot_to "${after}"
            after_count=$(count_entries "${after}")

            if [ "${env}" = "cpu" ]; then
                stop_load
            fi
            unset KEEL_XPROC_TAG
            unset KEEL_IPC_PREFIX

            dur_ms=$(((t1 - t0) / 1000000))
            verdict=$(classify "${case_name}" "${rc}" "${log}")

            # 泄漏 = 名字里带本次标签、运行结束后仍然存在的段。
            # 不带标签的新段是别人的（共享测试机上另一个 agent），单独计数。
            added=$(new_names "${before}" "${after}")
            leak=""
            others=0
            others_list=""
            while IFS= read -r name; do
                [ -n "${name}" ] || continue
                case "${name}" in
                    *"${TAG}"*) leak="${leak}${name}"$'\n' ;;
                    *)
                        others=$((others + 1))
                        others_list="${others_list}${name}"$'\n'
                        ;;
                esac
            done < <(printf '%s\n' "${added}")

            leak_count=0
            [ -n "${leak}" ] && leak_count=$(printf '%s' "${leak}" | grep -c .)
            leak_list="-"
            if [ "${leak_count}" -gt 0 ]; then
                leak_list=$(printf '%s' "${leak}" | tr '\n' ',')
                leak_list="${leak_list%,}"
            fi

            case "${CASE_TORN}" in
                none) torn=-1 ;;
                proxy) torn=$(read_errors_of "${log}") ;;
                report_loan) torn=$(torn_of_loan "${log}") ;;
                *) torn=$(torn_of "${log}") ;;
            esac
            readerr=$(read_errors_of "${log}")

            if [ "${QUIET}" -eq 0 ]; then
                printf '[%-7s] %-12s #%d %-7s %6sms torn=%-4s shm:%s->%s leak=%s\n' \
                    "${env}" "${case_name}" "${rep}" "${verdict}" "${dur_ms}" "${torn}" \
                    "${before_count}" "${after_count}" "${leak_count}"
            fi
            if [ "${leak_count}" -gt 0 ]; then
                printf '            泄漏: %s\n' "${leak_list}"
            fi
            if [ "${others}" -gt 0 ] && [ "${QUIET}" -eq 0 ]; then
                printf '            期间 /dev/shm 新增 %s 个不带本次标签的段（别的进程，不计入）: %s\n' \
                    "${others}" "$(printf '%s' "${others_list}" | tr '\n' ' ')"
            fi
            if [ "${others}" -gt 0 ]; then
                printf '%s\t%s\t%s\t%s\t%s\n' "${TAG}" "${case_name}" "${rep}" "${others}" \
                    "$(printf '%s' "${others_list}" | tr '\n' ',')" >>"${LOG_DIR}/others.tsv"
            fi

            printf '%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\t%s\n' \
                "${env}" "${case_name}" "${rep}" "${verdict}" "${rc}" "${dur_ms}" \
                "${torn}" "${readerr}" "${leak_count}" "${leak_list}" "${others}" \
                "${log}" >>"${RESULTS}"

            rm -rf "${run_dir}"
        done
    done
done

# ---------------------------------------------------------------- 汇总
printf '\n'
awk -F'\t' -v CASE_ORDER="${CASES[*]}" '
function pct(p, n) { return n == 0 ? "n/a" : sprintf("%d/%d", p, n) }
{
    env = $1; c = $2; v = $4; dur = $6 + 0; torn = $7 + 0; re = $8 + 0
    leak = $9 + 0
    seen_case[c] = 1
    key = env SUBSEP c
    runs[key]++
    if (v == "PASS") pass[key]++
    if (v == "FAIL" || v == "TIMEOUT" || v == "ENVFAIL") hard[key]++
    if (v == "SKIP") skip[key]++
    if (torn < 0) torncovered[key] = 1
    else torntotal[key] += torn
    retotal[key] += re
    dursum[key] += dur
    if (dur > durmax[key] || durmax[key] == 0) durmax[key] = dur
    if (leak > 0) { leakruns[key] += leak }
    if (runs[key] == 1) order[++n] = key
}
END {
    split("normal cpu taskset lowmem", envorder, " ")
    for (e = 1; e <= 4; e++) {
        env = envorder[e]
        found = 0
        for (i = 1; i <= n; i++) {
            split(order[i], parts, SUBSEP)
            if (parts[1] == env) { found = 1; break }
        }
        if (!found) continue
        printf "================================================================================\n"
        printf " 健康度: %s\n", env
        printf "================================================================================\n"
        printf "%-12s %-7s %-7s %-6s %-8s %-9s %-8s %s\n",
               "CASE", "PASS", "FLAKY", "TORN", "READERR", "MS_AVG", "SHM_LEAK", "RESULT"
        for (i = 1; i <= n; i++) {
            split(order[i], parts, SUBSEP)
            if (parts[1] != env) continue
            c = parts[2]
            key = order[i]
            flaky = (pass[key] > 0 && pass[key] < runs[key]) ? "YES" : "no"
            tornstr = (torncovered[key]) ? "-" : sprintf("%d", torntotal[key] + 0)
            res = "PASS"
            if (hard[key] > 0) res = "FAIL"
            else if (skip[key] == runs[key]) res = "SKIP"
            else if (pass[key] < runs[key]) res = "INCOMPLETE"
            if (torntotal[key] > 0) res = "TORN"
            if (leakruns[key] > 0) res = (res == "PASS") ? "LEAK" : res "+LEAK"
            printf "%-12s %-7s %-7s %-6s %-8d %-9d %-8d %s\n",
                   c, pct(pass[key], runs[key]), flaky, tornstr, retotal[key],
                   dursum[key] / runs[key], leakruns[key], res
        }
        printf "\n"
    }

    printf "================================================================================\n"
    printf " 敌意环境矩阵（PASS 率 / torn 总数 / 泄漏次数）\n"
    printf "================================================================================\n"
    printf "%-13s %-22s %-22s %-22s %s\n", "CASE", "cpu saturated", "taskset 2 cores", "lowmem ulimit -v", "normal"
    nc = split(CASE_ORDER, caselist, " ")
    for (ci = 1; ci <= nc; ci++) {
        c = caselist[ci]
        if (!seen_case[c]) continue
        printf "%-13s %-22s %-22s %-22s %s\n", c, cell(c, "cpu"), cell(c, "taskset"), cell(c, "lowmem"), cell(c, "normal")
    }
    printf "\n"
}

function cell(c, env) {
    key = env SUBSEP c
    if (runs[key] == 0) return "-"
    s = (pass[key] + 0) "/" runs[key]
    if (torncovered[key]) s = s " torn=-"
    else s = s " torn=" torntotal[key] + 0
    if (leakruns[key] > 0) s = s " leak=" leakruns[key]
    return s
}
' "${RESULTS}" | tee "${LOG_DIR}/summary.txt"

# ---------------------------------------------------------------- 判定
hard_fail=0
torn_fail=0
leak_fail=0
skip_runs=0
while IFS=$'\t' read -r env case_name rep verdict rc dur torn readerr leak_count leak_list others log; do
    case "${verdict}" in
        FAIL | TIMEOUT | ENVFAIL) hard_fail=$((hard_fail + 1)) ;;
        SKIP) skip_runs=$((skip_runs + 1)) ;;
    esac
    if [ "${torn}" -gt 0 ]; then
        torn_fail=$((torn_fail + 1))
    fi
    if [ "${leak_count}" -gt 0 ]; then
        leak_fail=$((leak_fail + 1))
    fi
done <"${RESULTS}"

# flaky：同一 (env, case) 既有 PASS 又有非 PASS 的样本。
flaky_fail=$(awk -F'\t' '
{
    key = $1 SUBSEP $2
    runs[key]++
    if ($4 == "PASS") pass[key]++
    else other[key]++
}
END {
    n = 0
    for (k in runs) if (pass[k] > 0 && other[k] > 0) n++
    print n
}' "${RESULTS}")

printf '================================================================================\n'
printf ' 结论\n'
printf '================================================================================\n'
printf '  运行次数      : %d（%d 用例 x %d 次 x %d 环境）\n' \
    "${total_runs}" "${#CASES[@]}" "${REPS}" "${#ENVS[@]}"
printf '  FAIL/TIMEOUT  : %d\n' "${hard_fail}"
printf '  SKIP          : %d\n' "${skip_runs}"
printf '  flaky 用例    : %d\n' "${flaky_fail}"
printf '  torn > 0 的跑 : %d\n' "${torn_fail}"
printf '  /dev/shm 泄漏 : %d 次\n' "${leak_fail}"
printf '  日志          : %s\n' "${LOG_DIR}"

# 机器可读的一行：门禁（scripts/gate.sh）与别的脚本只认这一行，不要去解析
# 上面那两张给人看的表——表的列宽和措辞会随需求变，这行的键名不变。
# skip>0 表示"这次没有证据"（/dev/shm 满时 shm_* 会打印 [skip] 并 exit 0）。
verdict_rc=0
if [ "${hard_fail}" -gt 0 ] || [ "${flaky_fail}" -gt 0 ] || [ "${torn_fail}" -gt 0 ] ||
    [ "${leak_fail}" -gt 0 ]; then
    verdict_rc=1
fi
printf 'XP_SUMMARY runs=%d fail=%d skip=%d flaky=%d torn=%d leak=%d rc=%d\n' \
    "${total_runs}" "${hard_fail}" "${skip_runs}" "${flaky_fail}" "${torn_fail}" \
    "${leak_fail}" "${verdict_rc}"

if [ "${verdict_rc}" -ne 0 ]; then
    printf '\n  结果: FAIL（详见上面的表与 %s）\n' "${RESULTS}"
    exit 1
fi
printf '\n  结果: PASS（全部用例稳定、torn 全 0、/dev/shm 无新增）\n'
exit 0
