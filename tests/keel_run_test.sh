#!/usr/bin/env bash
# keel-run 端到端测试：把"部署图 -> 真在跑的进程"这条链真的跑一遍。
#
# 覆盖的不是"跑一下没崩"，而是每一条对外承诺：
#   1. --help / --version / 缺 --config / 未知参数       -> 退出码 0 / 0 / 2 / 2
#   2. --print-plan  线程数、核绑定、周期、服务、实现解析 -> 退出码 0，且不建段
#   3. --print-plan --json                               -> 合法 JSON 且与文本同源
#   4. 真跑 2 秒：source 发出的帧数 == sink 收到的帧数    -> 退出码 0（唯一硬证据）
#      并断言服务真的被调用过（handled > 0、tracker 的 svc_ok > 0）
#   5. --profile 切换                                     -> 计划不同（周期/绑核/预算）
#   6. --process 过滤                                     -> 计划只含该进程的组件
#   7. 配置不合法 -> 3；缺实现 -> 4；--require-e2e 不一致 -> 5
#   8. SIGINT 优雅停机                                    -> 退出码 0 + 报告完整 + 无残留
#   9. /dev/shm 残留：只检查本脚本会造出来的段名（并行跑别的 keel 测试时不会误报）
#  10. 组件插件（--plugin）：--list-components 列出插件组件；真跑时数据**真的流过了
#      插件代码**（1000 -> 1001，这个数在内置实现里不可能出现）；四种不合格的插件
#      （不存在 / 没有入口符号 / 没有 ABI 符号 / ABI 版本不符 / 工厂返回 null）
#      各自给出退出码 4，且被拒绝的插件代码一次都没被执行
#
# 用法（仓库根目录）：
#   bash tests/keel_run_test.sh                 # 用 build/linux
#   bash tests/keel_run_test.sh build/linux     # 指定构建目录
#   BUILD_DIR=build/linux bash tests/keel_run_test.sh
#
# 前置：构建目录里已经有 keel-run，即
#   cmake -S . -B build/linux -DCMAKE_BUILD_TYPE=Release
#   cmake --build build/linux --target keel-run -j 8
#
# 本脚本自己的退出码：0 全部通过；1 有失败项（与被测程序的退出码无关）。

set -u -o pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD_DIR=${1:-${BUILD_DIR:-$ROOT/build/linux}}
if [[ "$BUILD_DIR" != /* ]]; then
    BUILD_DIR="$ROOT/$BUILD_DIR"
fi

RUN="$BUILD_DIR/keel-run"
CONFIG="$ROOT/examples/full_stack.yaml"
TMP=$(mktemp -d "${TMPDIR:-/tmp}/keel-run-test.XXXXXX")
PASS=0
FAIL=0
BG_PID=""

# ---------------------------------------------------------------- 互斥
#
# 示例图的通道名是固定的（keel.ch.frames / keel.ch.tracks / svc.roi_hint.*），
# 所以**同一台机器上同时跑两份本脚本**（例如 ctest 跑 keel_run，同时又手跑一遍）
# 会互相踩段：一方的进程还在跑，另一方就把它的段判成"残留"，或者启动时撞上
# "同名段已存在"。测试机是共享的，这不是假设——所以用一把锁把整个脚本串起来。
# -w 给个上限：卡住的实例不该把后面所有实例一起拖死。
LOCK_FILE="${TMPDIR:-/tmp}/keel-run-test.lock"
if command -v flock >/dev/null 2>&1; then
    exec 9>"$LOCK_FILE" || {
        echo "无法创建锁文件 $LOCK_FILE" >&2
        exit 1
    }
    if ! flock -w 600 9; then
        echo "等待锁 $LOCK_FILE 超时（另一个 keel-run 测试还在跑？）" >&2
        exit 1
    fi
fi

# ---------------------------------------------------------------- 输出

pass() {
    PASS=$((PASS + 1))
    printf '  ok   %s\n' "$1"
}

fail() {
    FAIL=$((FAIL + 1))
    printf '  FAIL %s\n' "$1"
    if [[ -n ${2:-} ]]; then
        printf '       %s\n' "$2"
    fi
}

section() { printf '\n== %s ==\n' "$1"; }

show() {  # show <标题> <文件>：把真实输出打进日志
    printf '\n---- %s ----\n' "$1"
    cat "$2"
    printf '%s\n' '---- (end) ----'
}

capture() {  # capture <输出文件> <命令...>：stdout+stderr 合并
    local out=$1
    shift
    "$@" >"$out" 2>&1
}

expect_status() {  # expect_status <说明> <实际> <允许值...>
    local name=$1
    local actual=$2
    shift 2
    local allowed
    for allowed in "$@"; do
        if [[ "$actual" == "$allowed" ]]; then
            pass "$name（退出码 $actual）"
            return
        fi
    done
    fail "$name" "退出码 $actual，期望 $*"
}

expect_grep() {  # expect_grep <说明> <文件> <扩展正则>
    local name=$1
    local file=$2
    local pattern=$3
    if grep -Eq -- "$pattern" "$file"; then
        pass "$name"
    else
        fail "$name" "输出里没有匹配 /$pattern/"
    fi
}

expect_no_grep() {  # expect_no_grep <说明> <文件> <扩展正则>
    local name=$1
    local file=$2
    local pattern=$3
    if grep -Eq -- "$pattern" "$file"; then
        fail "$name" "输出里不该出现 /$pattern/"
    else
        pass "$name"
    fi
}

# 从文件里抽第一个匹配片段的数字（片段里的数字必须唯一）。
extract_int() {  # extract_int <文件> <扩展正则（匹配"标签 + 数字"整段）>
    local file=$1
    local pattern=$2
    grep -oE -- "$pattern" "$file" | head -1 | grep -oE '[0-9]+' | head -1
}

# 取匹配行的第 N 个字段（空白分隔）。
#
# 为什么不用 extract_int 抓表格：一行里有周期（20.00）、拍数（101）、均值（58.1）……
# "第一个数字"永远是周期，断言就会变成同义反复。按字段取才是真的在读那一列。
field_of_line() {  # field_of_line <文件> <匹配行的正则> <字段号>
    awk -v pat="$2" -v col="$3" '$0 ~ pat { print $col; exit }' "$1"
}

# 同上，但把 "key=value" 形式的字段只留 value（流计数是 key=value 排成一行）。
field_value() {  # field_value <文件> <匹配行的正则> <字段号>
    field_of_line "$1" "$2" "$3" | sed 's/.*=//'
}

# ---------------------------------------------------------------- JSON 断言
#
# 有 python3 就做结构断言（比 grep 强：grep 可能匹配到字符串里恰好出现的片段）；
# 没有就退化成冒烟检查，不把整条套件绑死在 python3 上（与 tests/cli_test.sh 一致）。
HAVE_PYTHON=0
if command -v python3 >/dev/null 2>&1; then
    HAVE_PYTHON=1
fi

json_assert() {  # json_assert <说明> <文件> <python 表达式（d = 解析结果）>
    local name=$1
    local file=$2
    local expr=$3
    if [[ "$HAVE_PYTHON" -eq 0 ]]; then
        pass "$name（无 python3，跳过结构断言）"
        return
    fi
    if python3 -c "import json,sys
d = json.load(open(sys.argv[1]))
assert ($expr), 'JSON 断言失败'" "$file" 2>"$TMP/json-assert.err"; then
        pass "$name"
    else
        fail "$name" "$(head -3 "$TMP/json-assert.err" | tr '\n' ' ')"
    fi
}

# ---------------------------------------------------------------- /dev/shm
#
# 只检查**本脚本会造出来的那几个名字**（示例图的通道 + 服务派生名），不数
# /dev/shm 里别人的东西：并行跑别的 keel 测试时，全局计数会误报（tools/keel_run.cc
# 里做归因用的是"装配前后快照 + 时间窗"，脚本这层只认自己的名字）。
KEEL_SHM_PATTERN='^(keel\.ch\.(frames|tracks|slow_in)|keel\.ch\.svc\.roi_hint\.|keel\.ch\.svc\.slow\.|sem\.keel\.sem\.svc\.(roi_hint|slow)\.)'

list_own_shm() {
    ls -A /dev/shm 2>/dev/null | grep -E -- "$KEEL_SHM_PATTERN" || true
}

clean_own_shm() {
    rm -f /dev/shm/keel.ch.frames /dev/shm/keel.ch.tracks /dev/shm/keel.ch.slow_in 2>/dev/null
    rm -f /dev/shm/keel.ch.svc.roi_hint.* /dev/shm/keel.ch.svc.slow.* 2>/dev/null
    rm -f /dev/shm/sem.keel.sem.svc.roi_hint.* /dev/shm/sem.keel.sem.svc.slow.* 2>/dev/null
}

expect_no_shm_residue() {  # expect_no_shm_residue <说明>
    local name=$1
    local leftovers
    leftovers=$(list_own_shm)
    if [[ -z "$leftovers" ]]; then
        pass "$name"
    else
        fail "$name" "残留：$(printf '%s' "$leftovers" | tr '\n' ' ')"
    fi
}

cleanup() {
    if [[ -n "$BG_PID" ]] && kill -0 "$BG_PID" 2>/dev/null; then
        kill -TERM "$BG_PID" 2>/dev/null
        wait "$BG_PID" 2>/dev/null
    fi
    rm -rf "$TMP"
    # 只在被测程序自己没清干净时兜底，避免污染下一次运行。
    clean_own_shm
}
trap cleanup EXIT

# ---------------------------------------------------------------- 前置
section "前置条件"
if [[ ! -x "$RUN" ]]; then
    echo "找不到可执行文件 $RUN" >&2
    echo "先构建：cmake --build \"$BUILD_DIR\" --target keel-run -j 8" >&2
    exit 1
fi
pass "keel-run 存在：$RUN"
if [[ ! -f "$CONFIG" ]]; then
    echo "找不到示例部署图 $CONFIG" >&2
    exit 1
fi
pass "示例部署图存在：$CONFIG"

# 起跑前必须是干净的：否则"退出后没有残留"证明不了任何事。
if [[ -n "$(list_own_shm)" ]]; then
    printf 'warning: /dev/shm 里已有本脚本会用的名字，先清掉：%s\n' "$(list_own_shm | tr '\n' ' ')"
    clean_own_shm
fi

# ---------------------------------------------------------------- 1. 入口与用法
section "入口与用法"
st=0
capture "$TMP/help.log" "$RUN" --help || st=$?
expect_status "--help -> 0" "$st" 0
expect_grep "--help 有用法" "$TMP/help.log" '用法: keel-run --config'
expect_grep "--help 有退出码契约" "$TMP/help.log" \
    '退出码: 0 正常 / 2 用法 / 3 配置不合法 / 4 装配失败 / 5 运行期错误'
expect_grep "--help 列出 --print-plan" "$TMP/help.log" -- '--print-plan'
expect_grep "--help 列出 --profile" "$TMP/help.log" -- '--profile'
expect_grep "--help 列出 --require-e2e" "$TMP/help.log" -- '--require-e2e'

st=0
capture "$TMP/version.log" "$RUN" --version || st=$?
expect_status "--version -> 0" "$st" 0
expect_grep "--version 打印版本" "$TMP/version.log" '^keel-run [0-9]+\.[0-9]+\.[0-9]+$'

st=0
capture "$TMP/noargs.log" "$RUN" || st=$?
expect_status "无参数 -> 2" "$st" 2
expect_grep "无参数说清缺什么" "$TMP/noargs.log" '缺少 --config'

st=0
capture "$TMP/unknown.log" "$RUN" --config "$CONFIG" --frobnicate || st=$?
expect_status "未知参数 -> 2" "$st" 2
expect_grep "未知参数有回显" "$TMP/unknown.log" '未知参数 "--frobnicate"'

st=0
capture "$TMP/badnumber.log" "$RUN" --config "$CONFIG" --seconds abc || st=$?
expect_status "--seconds 非数字 -> 2" "$st" 2

st=0
capture "$TMP/components.log" "$RUN" --list-components || st=$?
expect_status "--list-components -> 0" "$st" 0
for impl in source filter sink camera detector tracker; do
    expect_grep "--list-components 含 $impl" "$TMP/components.log" "^  ${impl}$"
done

# ---------------------------------------------------------------- 2. --print-plan
section "--print-plan（线程数 / 核绑定 / 周期）"
st=0
capture "$TMP/plan-base.log" "$RUN" --config "$CONFIG" --print-plan || st=$?
expect_status "--print-plan -> 0" "$st" 0
show "--print-plan（基础图）" "$TMP/plan-base.log"

# 线程预算：3 个组件各一条调度线程 + 1 条服务 Poll 线程 + 主线程。
expect_grep "计划报线程总数 = 5" "$TMP/plan-base.log" \
    '线程 +5 条 = 主线程 1 \+ 调度 3 \+ 服务 Poll 1'
# 核绑定：camera 独占 core 2（isolated），detector 在 pool 里拿 core 3，
# tracker 在基础图里没有 executor，因此是不绑核。
expect_grep "camera 绑 core 2" "$TMP/plan-base.log" 'core 2 <- camera'
expect_grep "detector 绑 core 3" "$TMP/plan-base.log" 'core 3 <- detector'
expect_grep "基础图里 tracker 不绑核" "$TMP/plan-base.log" '不绑核 <- tracker'
# 周期与频率：40 ms = 25 Hz（camera），5 ms = 200 Hz（detector / tracker）。
expect_grep "camera 周期 40 ms / 25 Hz" "$TMP/plan-base.log" 'camera +perception +40\.00 +25\.00'
expect_grep "detector 周期 5 ms / 200 Hz" "$TMP/plan-base.log" 'detector +planning +5\.00 +200\.00'
# 执行器字段：fifo / 优先级 80 / 预算（wcet_us 1500 -> 1500 us）。
expect_grep "camera 走 io_exec + fifo + 优先级 80" "$TMP/plan-base.log" 'io_exec +2 +fifo +80'
expect_grep "camera 预算 1500 us" "$TMP/plan-base.log" 'camera .* fifo +80 +1500$'
# 进程启动顺序（服务端所在进程先 Build）与服务、通道。
expect_grep "启动顺序 perception 先于 planning" "$TMP/plan-base.log" '启动顺序 +perception、planning'
expect_grep "服务 roi_hint 出现" "$TMP/plan-base.log" 'roi_hint +detector'
expect_grep "通道 tracks 出现" "$TMP/plan-base.log" 'tracks +40'
# 实现解析（图名 -> 注册名）在打印计划时就做完，且不建段。
expect_grep "计划里带实现解析" "$TMP/plan-base.log" '实现      camera、detector、tracker'
expect_no_shm_residue "--print-plan 后 /dev/shm 无残留"

# ---------------------------------------------------------------- 3. 计划 JSON
section "--print-plan --json"
st=0
capture "$TMP/plan.json" "$RUN" --config "$CONFIG" --print-plan --json || st=$?
expect_status "--print-plan --json -> 0" "$st" 0
json_assert "JSON 线程预算" "$TMP/plan.json" \
    "d['threads']['total'] == 5 and d['threads']['scheduler'] == 3 and d['threads']['service_poll'] == 1"
json_assert "JSON 组件与核绑定" "$TMP/plan.json" \
    "{c['name']: c['core'] for c in d['components']} == {'camera': 2, 'detector': 3, 'tracker': -1}"
json_assert "JSON 周期与策略" "$TMP/plan.json" \
    "[(c['period_ms'], c['policy'], c['priority']) for c in d['components']] == [(40, 'fifo', 80), (5, 'other', 0), (5, 'other', 0)]"
json_assert "JSON 进程与单机模式" "$TMP/plan.json" \
    "d['processes'] == ['perception', 'planning'] and d['single_process_mode'] is True"
json_assert "JSON 通道与服务" "$TMP/plan.json" \
    "len(d['channels']) == 2 and [c['name'] for c in d['channels']] == ['frames', 'tracks'] and len(d['services']) == 1"
json_assert "JSON 服务声明" "$TMP/plan.json" \
    "d['services'][0]['name'] == 'roi_hint' and d['services'][0]['server'] == 'detector' and d['services'][0]['clients'] == ['tracker']"

# 同一份图、同一个 --print-plan：文本与 JSON 必须来自同一份计划对象。
plan_threads=$(field_of_line "$TMP/plan-base.log" '^  线程' 2)
json_threads=$(extract_int "$TMP/plan.json" '"total":[0-9]+')
if [[ -n "$plan_threads" && "$plan_threads" == "$json_threads" ]]; then
    pass "文本与 JSON 的线程数一致（$plan_threads）"
else
    fail "文本与 JSON 的线程数一致" "文本=$plan_threads JSON=$json_threads"
fi

# ---------------------------------------------------------------- 4. 真跑 2 秒
section "真跑 2 秒（端到端帧数证据）"
st=0
capture "$TMP/run2s.log" "$RUN" --config "$CONFIG" --profile prod --seconds 2 || st=$?
expect_status "真跑 2 秒 -> 0" "$st" 0
show "真跑 2 秒（完整报告）" "$TMP/run2s.log"

expect_grep "跑完打印端到端小节" "$TMP/run2s.log" '== 端到端（部署图驱动）=='
expect_grep "source/sink 帧数行存在" "$TMP/run2s.log" \
    'source（camera）发了 [0-9]+ 帧 / sink（tracker）收了 [0-9]+ 帧'
expect_grep "两数相等" "$TMP/run2s.log" '→ 相等 ✓'
expect_grep "sink 侧没有跳号" "$TMP/run2s.log" 'gaps=0'

published=$(extract_int "$TMP/run2s.log" 'source（camera）发了 [0-9]+ 帧')
received=$(extract_int "$TMP/run2s.log" 'sink（tracker）收了 [0-9]+ 帧')
printf '       source 发了 %s 帧 / sink 收了 %s 帧\n' "${published:-?}" "${received:-?}"
if [[ -n "$published" && -n "$received" && "$published" == "$received" ]]; then
    pass "source 帧数 == sink 帧数（$published）"
else
    fail "source 帧数 == sink 帧数" "source=$published sink=$received"
fi
# 2 秒 @ 25 Hz 至少该有几十帧：0 帧也算"相等"，但那证明不了通路。
if [[ -n "$published" && "$published" -ge 20 ]]; then
    pass "帧数符合预期量级（>= 20 帧 / 2 秒 @ 25 Hz）"
else
    fail "帧数符合预期量级" "只有 $published 帧"
fi
# 两跳：detector 转发后 hops=1，tracker 收到的就是 hops=1 / value=2（源是 hops=0 / value=1）。
expect_grep "detector 转发后 hops=1" "$TMP/run2s.log" 'detector .*last_hops=1'
expect_grep "tracker 收到两跳后的帧（hops=1 / value=2）" "$TMP/run2s.log" \
    'tracker .*last_value=2 last_hops=1'
# 3 条调度线程真的都跑了（拍数 > 0，且 detector 明显快于 camera）。
steps_camera=$(field_of_line "$TMP/run2s.log" '^  camera ' 5)
steps_detector=$(field_of_line "$TMP/run2s.log" '^  detector ' 5)
if [[ -n "$steps_camera" && -n "$steps_detector" && "$steps_camera" -gt 0 && "$steps_detector" -gt "$steps_camera" ]]; then
    pass "调度线程都在跑（camera $steps_camera 拍 < detector $steps_detector 拍）"
else
    fail "调度线程都在跑" "camera=$steps_camera detector=$steps_detector"
fi
# 服务通路：tracker 每拍调一次 roi_hint（服务端在 detector 的 Context 里）。
# 调用方必须是**下游**（tracker 消费 detector 的 tracks）：`ctx.Call()` 同步阻塞，
# 服务端要先跑完本拍，所以上游调下游会与通道边构成同拍环（deploy::Validate 的
# E_CYCLE 会拒绝，见 docs/56-service-spec.md §4）。
# handled 与 svc_ok 都必须非 0——否则"1 个服务"只是声明，没有真的通。
handled=$(extract_int "$TMP/run2s.log" 'handled=[0-9]+')
svc_ok=$(field_value "$TMP/run2s.log" '^  tracker +steps=' 6)
if [[ -n "$handled" && "$handled" -gt 0 ]]; then
    pass "服务真的被调用（handled=$handled）"
else
    fail "服务真的被调用" "handled=$handled"
fi
if [[ -n "$svc_ok" && "$svc_ok" -gt 0 ]]; then
    pass "服务回显校验通过（svc_ok=$svc_ok）"
else
    fail "服务回显校验通过" "svc_ok=$svc_ok"
fi
# 段清理是停机顺序的直接结果，工具自己会报出来。
expect_grep "工具报告没有留下段/信号量" "$TMP/run2s.log" '本进程没有留下任何段或信号量'
expect_grep "停机原因：到期" "$TMP/run2s.log" '到期（正常退出）'
expect_no_shm_residue "2 秒跑完后 /dev/shm 无残留"

# ---------------------------------------------------------------- 5. 运行 JSON
section "运行 --json"
st=0
capture "$TMP/run.json" "$RUN" --config "$CONFIG" --profile prod --seconds 1 --json || st=$?
expect_status "真跑 --json -> 0" "$st" 0
json_assert "JSON 端到端计数相等" "$TMP/run.json" \
    "d['run']['e2e']['equal'] is True and d['run']['e2e']['published'] == d['run']['e2e']['received'] and d['run']['e2e']['published'] > 0"
json_assert "JSON 组件指标齐全" "$TMP/run.json" \
    "len(d['run']['components']) == 3 and all(c['steps'] > 0 for c in d['run']['components'])"
json_assert "JSON 计划内嵌（与 --print-plan 同源）" "$TMP/run.json" \
    "d['plan']['threads']['total'] == 5 and [c['core'] for c in d['plan']['components']] == [2, 3, 4]"
json_assert "JSON 服务统计" "$TMP/run.json" \
    "len(d['run']['services']) == 1 and d['run']['services'][0]['name'] == 'roi_hint' and d['run']['services'][0]['handled'] > 0"
json_assert "JSON 指标（metrics）按进程分组" "$TMP/run.json" \
    "sorted(d['run']['metrics'].keys()) == ['perception', 'planning']"
# 断言的是"本进程建的段一条都没剩下"（工具按装配前后快照归因）。不比较
# before/after 的绝对条数：同机别的 keel 进程随时建/删段，那个数字不属于本进程。
json_assert "JSON 段清理无残留" "$TMP/run.json" \
    "d['run']['shm']['leaked'] == [] and len(d['run']['shm']['created']) == 7"
json_assert "JSON profile 覆盖记录" "$TMP/run.json" \
    "len(d['profile_overrides']) == 4 and d['profile_overrides'][0]['component'] == 'camera' and d['profile_overrides'][0]['field'] == 'wcet_us'"
json_assert "JSON 停机原因" "$TMP/run.json" "d['run']['stop'] == 'deadline' and d['run']['signal'] == 0"
expect_no_shm_residue "--json 跑完后 /dev/shm 无残留"

# ---------------------------------------------------------------- 6. profile 切换
section "--profile 切换（同一份图，不同部署）"
st=0
capture "$TMP/plan-dev.log" "$RUN" --config "$CONFIG" --profile dev --print-plan || st=$?
expect_status "--profile dev --print-plan -> 0" "$st" 0
st=0
capture "$TMP/plan-prod.log" "$RUN" --config "$CONFIG" --profile prod --print-plan || st=$?
expect_status "--profile prod --print-plan -> 0" "$st" 0

# dev 把三个周期放慢到 100 / 10 / 10 ms，prod 保持 40 / 5 / 5 ms。
expect_grep "dev 计划里 camera 是 100 ms / 10 Hz" "$TMP/plan-dev.log" 'camera +perception +100\.00 +10\.00'
expect_grep "dev 计划里 detector 是 10 ms / 100 Hz" "$TMP/plan-dev.log" 'detector +planning +10\.00 +100\.00'
expect_grep "prod 计划里 camera 仍是 40 ms / 25 Hz" "$TMP/plan-prod.log" 'camera +perception +40\.00 +25\.00'
# 两个 profile 都把 tracker 物化到 compute_exec（pool 的第二颗核 core 4）——
# 基础图里 tracker 是不绑核的，这一条是"profile 能改部署"的直接证据。
expect_grep "profile 把 tracker 绑到 core 4" "$TMP/plan-prod.log" 'core 4 <- tracker'
# prod 用实测 wcet：1200 / 300 / 300 us。
expect_grep "prod 计划里 camera 预算 1200 us" "$TMP/plan-prod.log" 'camera .* fifo +80 +1200$'
expect_grep "dev 保留基础图的 wcet 预算 1500 us" "$TMP/plan-dev.log" 'camera .* fifo +80 +1500$'
if diff -q "$TMP/plan-dev.log" "$TMP/plan-prod.log" >/dev/null 2>&1; then
    fail "dev 与 prod 的计划不同" "两份 --print-plan 输出逐字节相同"
else
    pass "dev 与 prod 的计划不同"
fi
if diff -q "$TMP/plan-base.log" "$TMP/plan-prod.log" >/dev/null 2>&1; then
    fail "基础图与 prod 的计划不同" "两份 --print-plan 输出逐字节相同"
else
    pass "基础图与 prod 的计划不同（profile 的 executor 物化了 tracker）"
fi

# ---------------------------------------------------------------- 6b. --supervise
section "--supervise 把部署进程 fork 出去"
st=0
capture "$TMP/supervise.log" "$RUN" --supervise --config "$CONFIG" --profile prod --seconds 1 || st=$?
expect_status "--supervise 跑 1 秒 -> 0" "$st" 0
expect_no_shm_residue "--supervise 退出后没有残留段"

# ---------------------------------------------------------------- 7. --process 过滤
section "--process 过滤（分进程部署的单侧计划）"
st=0
capture "$TMP/plan-planning.log" "$RUN" --config "$CONFIG" --process planning --print-plan || st=$?
expect_status "--process planning --print-plan -> 0" "$st" 0
expect_grep "只起该进程的组件" "$TMP/plan-planning.log" '只起该进程的 2 个组件'
expect_grep "别的进程的组件被跳过" "$TMP/plan-planning.log" '跳过（别的进程）：camera'
expect_grep "planning 含 detector/tracker 与同进程服务 Poll" "$TMP/plan-planning.log" \
    '线程 +4 条 = 主线程 1 \+ 调度 2 \+ 服务 Poll 1'
expect_grep "不启动别的部署进程" "$TMP/plan-planning.log" '不启动：perception'

# ---------------------------------------------------------------- 8. 退出码 3 / 4 / 5
section "配置不合法 -> 3"
cat >"$TMP/broken.yaml" <<'YAML_EOF'
version: 1
channels:
  - name: broken
    payload_bytes: 0
    delivery: latest
components:
  - name: camera
    process: perception
    period_ms: 20
    outputs: [broken]
YAML_EOF
st=0
capture "$TMP/broken.log" "$RUN" --config "$TMP/broken.yaml" --print-plan || st=$?
expect_status "payload_bytes=0 -> 3" "$st" 3
expect_grep "报 E_INVALID_PAYLOAD" "$TMP/broken.log" 'E_INVALID_PAYLOAD'
expect_no_shm_residue "配置不合法时一个段都不碰"

st=0
capture "$TMP/nofile.log" "$RUN" --config "$TMP/does-not-exist.yaml" --print-plan || st=$?
expect_status "读不到的配置文件 -> 3" "$st" 3
expect_grep "说清打不开哪个文件" "$TMP/nofile.log" '打不开部署图'

st=0
capture "$TMP/badprofile.log" "$RUN" --config "$CONFIG" --profile nope --print-plan || st=$?
expect_status "不存在的 profile -> 3" "$st" 3
expect_grep "列出可用的 profile" "$TMP/badprofile.log" 'E_PROFILE_UNKNOWN'

st=0
capture "$TMP/badprocess.log" "$RUN" --config "$CONFIG" --process nope --print-plan || st=$?
expect_status "不存在的 --process -> 3" "$st" 3
expect_grep "列出可用进程" "$TMP/badprocess.log" 'E_RUN_UNKNOWN_PROCESS'

st=0
capture "$TMP/badbind.log" "$RUN" --config "$CONFIG" --component nosuch=nope --print-plan || st=$?
expect_status "--component 里的组件名不存在 -> 2" "$st" 2
expect_grep "说清哪些组件可用" "$TMP/badbind.log" '可用组件：camera、detector、tracker'

section "装配失败 -> 4"
st=0
capture "$TMP/noimpl.log" "$RUN" --config "$CONFIG" --component tracker=no_such_impl --print-plan || st=$?
expect_status "缺实现（--print-plan 预检）-> 4" "$st" 4
expect_grep "说清哪个组件缺实现" "$TMP/noimpl.log" 'tracker.*no_such_impl'
st=0
capture "$TMP/noimpl-run.log" "$RUN" --config "$CONFIG" --component tracker=no_such_impl --seconds 1 || st=$?
expect_status "缺实现（真跑）-> 4" "$st" 4
expect_grep "真跑也报缺实现" "$TMP/noimpl-run.log" '没有实现'
expect_no_shm_residue "缺实现时不建任何段"

section "运行期错误 -> 5（--require-e2e）"
# latest 通道 + 慢汇：源 10 ms、汇 200 ms，latest 按设计丢帧 -> 计数必然不等。
cat >"$TMP/latest.yaml" <<'YAML_EOF'
version: 1
channels:
  - name: slow_in
    payload_bytes: 40
    delivery: latest
    history: 2
    subscribers: 1
components:
  - name: camera
    process: p
    period_ms: 10
    wcet_us: 500
    outputs: [slow_in]
  - name: tracker
    process: p
    period_ms: 200
    wcet_us: 500
    inputs: [slow_in]
YAML_EOF
st=0
capture "$TMP/e2e-default.log" "$RUN" --config "$TMP/latest.yaml" --seconds 1 || st=$?
expect_status "不一致但没 --require-e2e -> 0（只报告）" "$st" 0
expect_grep "报告里如实说不相等" "$TMP/e2e-default.log" '→ 不相等 ✗'
st=0
capture "$TMP/e2e-require.log" "$RUN" --config "$TMP/latest.yaml" --seconds 1 --require-e2e || st=$?
expect_status "不一致 + --require-e2e -> 5" "$st" 5
expect_no_shm_residue "运行期错误退出后 /dev/shm 无残留"

# ---------------------------------------------------------------- 9. SIGINT
section "SIGINT 优雅停机"
st=0
"$RUN" --config "$CONFIG" --profile prod --seconds 30 >"$TMP/sigint.log" 2>&1 &
BG_PID=$!
# 等它真的跑起来：报告只有在停机之后才出现，所以这里看的是段有没有建出来。
for _ in $(seq 1 100); do
    if ls /dev/shm/keel.ch.frames >/dev/null 2>&1; then
        break
    fi
    sleep 0.05
done
sleep 1
if kill -0 "$BG_PID" 2>/dev/null; then
    kill -INT "$BG_PID"
    wait "$BG_PID" || st=$?
else
    wait "$BG_PID" || st=$?
    fail "SIGINT 之前进程还活着" "进程已经退出（退出码 $st）"
fi
BG_PID=""
expect_status "SIGINT -> 0（优雅停机）" "$st" 0
expect_grep "报告里标明是 SIGINT 停的" "$TMP/sigint.log" 'SIGINT（优雅停机）'
expect_grep "SIGINT 后同样给端到端证据" "$TMP/sigint.log" '→ 相等 ✓'
expect_grep "SIGINT 后仍完成清理" "$TMP/sigint.log" '本进程没有留下任何段或信号量'
expect_no_shm_residue "SIGINT 之后 /dev/shm 无残留"

# ---------------------------------------------------------------- 10. 组件插件
#
# `--plugin` 是**唯一**把仓库外的代码装进运行期的路径，而在这套用例之前它一次都
# 没有被真的执行过（`runtime.h` 的 `LoadPlugin` 只有"能编过"）。这一节用仓库里
# 那个真 .so（tools/keel_run_plugin_demo.cc）把整条路走一遍，并把每一种失败形态
# 固定下来——dlopen / dlsym / ABI 闸门 / 工厂 / 跨模块虚调用，每一步都有对应用例。
#
# 判据不是"没崩"，而是"数据真的流过了插件代码"：
#   插件 source 发 value=1000 -> 插件滤镜 +1 后发 1001 -> 内置 sink 收到 1001。
# 1001 这个数在内置实现里**不可能**出现（内置 source 的基数是 1），所以它不是
# "计数器不是 0"那种弱断言。
section "组件插件（--plugin：列出 / 真跑 / 拒绝）"

PLUGIN_SO="$BUILD_DIR/keel_plugin_demo.so"
NOSYM_SO="$BUILD_DIR/keel_plugin_nosym.so"
NOABI_SO="$BUILD_DIR/keel_plugin_noabi.so"
BADABI_SO="$BUILD_DIR/keel_plugin_badabi.so"
EMPTY_SO="$BUILD_DIR/keel_plugin_empty.so"
for so in "$PLUGIN_SO" "$NOSYM_SO" "$NOABI_SO" "$BADABI_SO" "$EMPTY_SO"; do
    if [[ ! -f "$so" ]]; then
        echo "找不到插件 $so" >&2
        echo "先构建：cmake --build \"$BUILD_DIR\" -j 8" >&2
        exit 1
    fi
done
pass "五个插件 .so 都在（demo / 无入口符号 / 无 ABI 符号 / ABI 不符 / 什么都不注册）"

# ---- 1. --list-components 把插件注册的实现也列出来（与内置的在同一个注册表里）。
st=0
capture "$TMP/plugin-list.log" "$RUN" --list-components --plugin "$PLUGIN_SO" || st=$?
expect_status "--list-components --plugin -> 0" "$st" 0
expect_grep "列出的组件里有 plugin_source" "$TMP/plugin-list.log" '^  plugin_source$'
expect_grep "列出的组件里有 plugin_plus_one" "$TMP/plugin-list.log" '^  plugin_plus_one$'
expect_grep "内置组件仍在同一个注册表里" "$TMP/plugin-list.log" '^  filter$'

# ---- 2. 真跑：camera / detector 换成插件实现，tracker 仍是内置 sink。
# 这是"插件真的参与部署图"的完整证据链：注册表 -> 工厂 -> 组件 -> 通道 -> 内置 sink。
st=0
capture "$TMP/plugin-run.log" "$RUN" --config "$CONFIG" \
    --plugin "$PLUGIN_SO" \
    --component camera=plugin_source \
    --component detector=plugin_plus_one \
    --seconds 2 || st=$?
expect_status "插件组件真跑 2 秒 -> 0" "$st" 0
show "插件端到端（camera=plugin_source / detector=plugin_plus_one）" "$TMP/plugin-run.log"

expect_grep "报告里 camera 的实现是插件" "$TMP/plugin-run.log" \
    'camera（perception，实现 plugin_source）'
expect_grep "报告里 detector 的实现是插件" "$TMP/plugin-run.log" \
    'detector（planning，实现 plugin_plus_one）'
# 插件自己的流计数：源发 1000，滤镜读 1000 发 1001。这两个数都是插件里的成员
# 变量（不是运行期替它算的），所以这一行就是"+1 发生在插件代码里"的直接证据。
expect_grep "插件源发出的值 = 1000" "$TMP/plugin-run.log" \
    'camera .* out=[0-9]+ last_value_out=1000'
expect_grep "插件滤镜读到 1000 并发出 1001" "$TMP/plugin-run.log" \
    'detector .* in=[0-9]+ out=[0-9]+ last_value_in=1000 last_value_out=1001'
# 内置 sink 收到的正是插件写出来的字节（它的 last_value / last_hops 是它自己读到的）。
expect_grep "内置 sink 收到插件写的 1001 / hops=1" "$TMP/plugin-run.log" \
    'tracker .* last_value=1001 last_hops=1'
expect_grep "插件链路上没有丢帧" "$TMP/plugin-run.log" 'gaps=0'
# 端到端判据按 in/out 两个计数名取数：插件组件报的是同一套名字，所以它和内置
# 组件一样参与"发了多少 / 收了多少"的判定。
expect_grep "插件组件参与端到端判据且相等" "$TMP/plugin-run.log" '→ 相等 ✓'
plugin_published=$(extract_int "$TMP/plugin-run.log" \
    'source（camera）发了 [0-9]+ 帧 / sink（tracker）收了 [0-9]+ 帧')
if [[ -n "$plugin_published" && "$plugin_published" -ge 20 ]]; then
    pass "插件链路的帧数量级正常（$plugin_published 帧 / 2 秒 @ 25 Hz）"
else
    fail "插件链路的帧数量级正常" "只有 ${plugin_published:-?} 帧"
fi
# 服务调用也穿过了模块边界：tracker（内置 sink）是 roi_hint 的客户端，它每拍在
# 自己的 Step 里调 ctx.Call；服务端是运行期按图建的那一个（handler 仍是 runtime.h
# 的默认回显，这次跑在 planning 进程的 poll 线程上）。
plugin_svc_ok=$(field_value "$TMP/plugin-run.log" '^  tracker +steps=' 6)
plugin_handled=$(extract_int "$TMP/plugin-run.log" 'handled=[0-9]+')
if [[ -n "$plugin_svc_ok" && "$plugin_svc_ok" -gt 0 && -n "$plugin_handled" && "$plugin_handled" -gt 0 ]]; then
    pass "插件组件调服务成功（svc_ok=$plugin_svc_ok，服务端 handled=$plugin_handled）"
else
    fail "插件组件调服务成功" "svc_ok=${plugin_svc_ok:-?} handled=${plugin_handled:-?}"
fi
expect_no_shm_residue "插件跑完后 /dev/shm 无残留"

# ---- 3. 四种"不合格的插件"：全部 4（装配失败），不崩、不 UB。
# 插件加载发生在读配置之前，所以这里连 --config 都不给：--list-components 就会
# 先触发加载，失败于是直接退出——错误路径的用例不该被无关的参数干扰。
st=0
capture "$TMP/plugin-missing.log" "$RUN" --list-components \
    --plugin "$TMP/definitely-not-here.so" || st=$?
expect_status "插件文件不存在 -> 4" "$st" 4
expect_grep "说清 dlopen 失败的是哪个路径" "$TMP/plugin-missing.log" \
    'dlopen\(.*definitely-not-here\.so\) 失败'

st=0
capture "$TMP/plugin-nosym.log" "$RUN" --list-components --plugin "$NOSYM_SO" || st=$?
expect_status "没有 keel 入口符号的 .so -> 4" "$st" 4
expect_grep "说清缺的是哪个入口符号" "$TMP/plugin-nosym.log" '没有导出 keel_runtime_register'

st=0
capture "$TMP/plugin-noabi.log" "$RUN" --list-components --plugin "$NOABI_SO" || st=$?
expect_status "没有 ABI 符号的旧插件 -> 4" "$st" 4
expect_grep "说清缺 ABI 符号（并指向重编）" "$TMP/plugin-noabi.log" \
    '没有导出 keel_runtime_plugin_abi'

st=0
capture "$TMP/plugin-badabi.log" "$RUN" --list-components --plugin "$BADABI_SO" || st=$?
expect_status "ABI 版本不符 -> 4" "$st" 4
expect_grep "错误信息带两个版本号" "$TMP/plugin-badabi.log" 'ABI 版本是 999，本进程是 1'
# 闸门在注册之前：被拒绝的插件里的绊线一次都不该被触发。
expect_no_grep "被拒绝的 ABI 不符插件：注册函数一次都没执行" "$TMP/plugin-badabi.log" \
    '没有先做 ABI 检查'
expect_no_grep "被拒绝的旧插件：注册函数一次都没执行" "$TMP/plugin-noabi.log" \
    '没有先做 ABI 检查'
expect_no_shm_residue "插件被拒绝时一个段都不碰"

# ---- 3b. 同一个插件加载两次：必须 4 + 点名，而不是"成功但什么都没发生"。
# 这是 docs/73 §5.3 那条静默失败的 CLI 形态：`--plugin x --plugin x` 在旧实现里
# 返回 0，而注册表一个插件组件都没多（同名注册全部被拒，`keel_runtime_register`
# 的 void 返回值把这个信息吃掉了）。现在的判据是注册表 size 有没有变。
st=0
capture "$TMP/plugin-dup.log" "$RUN" --list-components \
    --plugin "$PLUGIN_SO" --plugin "$PLUGIN_SO" || st=$?
expect_status "同一个插件加载两次 -> 4" "$st" 4
expect_grep "说清是重复加载" "$TMP/plugin-dup.log" '已经加载过'
expect_grep "点名它上次注册的组件" "$TMP/plugin-dup.log" 'plugin_source'
expect_no_shm_residue "重复加载被拒时一个段都不碰"

# ---- 3c. 入口符号齐全、ABI 也对，但一个组件都不注册：size 判据必须拦住。
# 这是"静默失败"的最小形态（旧实现返回 0，--list-components 里什么都没有）。
st=0
capture "$TMP/plugin-empty.log" "$RUN" --list-components --plugin "$EMPTY_SO" || st=$?
expect_status "什么都不注册的插件 -> 4" "$st" 4
expect_grep "明确说没有注册任何组件" "$TMP/plugin-empty.log" '没有注册任何组件'

# ---- 4. 工厂返回 null（ABI 通过、注册成功，但插件拒绝为这个组件形状构建实例）。
# 错误信息里必须同时有图上的组件名、注册的实现名，以及插件自己写的原因——
# 只报"装配失败"等于让运维去猜。
st=0
capture "$TMP/plugin-factory.log" "$RUN" --config "$CONFIG" --plugin "$PLUGIN_SO" \
    --component tracker=plugin_plus_one --seconds 1 || st=$?
expect_status "工厂返回 null -> 4" "$st" 4
expect_grep "错误信息带组件名与实现名" "$TMP/plugin-factory.log" \
    '组件 "tracker" 的实现 "plugin_plus_one" 构建失败'
expect_grep "错误信息带工厂自己写的原因" "$TMP/plugin-factory.log" '需要至少 1 个输出'
expect_no_shm_residue "组件构建失败时已经把段清干净（Context 析构）"

# ---------------------------------------------------------------- 汇总
printf '\n== 汇总 ==\n'
printf '  通过 %d 项，失败 %d 项\n' "$PASS" "$FAIL"
if [[ "$FAIL" -ne 0 ]]; then
    printf 'FAIL: keel-run 端到端测试\n'
    exit 1
fi
printf 'PASS: keel-run 端到端测试\n'
exit 0
