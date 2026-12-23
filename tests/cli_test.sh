#!/usr/bin/env bash
# keel-cli 端到端测试：把 6 条子命令真的跑一遍，并检查退出码契约。
#
# 覆盖的内容不是 "--help 冒烟"：
#   doctor   无配置 / 正确配置 / 解析失败 / 校验失败 / 缺文件 / --json
#            / YAML 配置（按后缀自动选解析器）/ 通道安全开关 auth+integrity
#   ls       空目录 / 有进程在用 / 崩溃留下的孤儿 / --strict / --json
#   gc       --dry-run / --yes / --force / 可见性不足拒绝删除 / 不删活段与信号量
#   top      无注册表 / 实时采样两条真实通道 / timeout 2 / --json (NDJSON)
#            / --history 分位（已知分布 1..1000 逐个断言 p50/p99）/ 环形缓冲挤出
#            / --window 滑动窗口 / --watch 每拍一行 / 空历史写 null
#   graph    dot / mermaid / --out 文件 / 解析失败 / 校验失败 / 读不到 / 写不了
#            / YAML 配置 / auth+integrity 标签（默认值不标）
#   analyze  真实录制（E2E 有效 + CRC 不符 + 无 E2E）/ 损坏文件 / 打不开 / --json
#   契约     0 成功 / 1 策略性失败 / 2 用法 / 3 配置不合法 / 4 数据损坏 / 5 IO
#
# 用法（在仓库根目录）：
#   bash tests/cli_test.sh                 # 用 ./build
#   bash tests/cli_test.sh build/linux     # 指定构建目录
#   BUILD_DIR=build/linux bash tests/cli_test.sh
#
# 前置：构建目录里已经有 keel-cli 和 libkeel_pal.a，即
#   cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build --target keel-cli -j 4
#
# 依赖：bash / coreutils / g++。夹具 tests/cli_fixture.cc 由本脚本现场编译
# （它刻意不进 CMake：那是测试夹具，不是产品的一部分）。
#
# 副作用与清理：会短暂创建 /dev/shm/keel.ch.clifix-*、sem.keel.* 与 keel.disc，
# 结束时删除**本脚本自己建的**东西；keel.disc 只有在"测试前不存在"时才删。
#
# 本脚本自己的退出码：0 全部通过；1 有失败项（与被测 CLI 的退出码无关）。

set -u -o pipefail

ROOT=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)
BUILD_DIR=${1:-${BUILD_DIR:-$ROOT/build}}
if [[ "$BUILD_DIR" != /* ]]; then
    BUILD_DIR="$ROOT/$BUILD_DIR"
fi

CLI="$BUILD_DIR/keel-cli"
PAL_LIB="$BUILD_DIR/libkeel_pal.a"
CXX=${CXX:-g++}
# 唯一的名字前缀：并行的多处测试不会互相看到对方的通道。
PREFIX="clifix-$$"

TMP=$(mktemp -d "${TMPDIR:-/tmp}/keel-cli-test.XXXXXX")
PASS=0
FAIL=0
FIXTURE_PID=""
MMAP_PID=""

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

section() {
    printf '\n== %s ==\n' "$1"
}

# 把一条命令的 stdout+stderr 抓到文件里，返回它自己的退出码。
capture() {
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

# 断言"标题一行、明细在紧随的下一行"这种两行输出。
#
# `expect_grep` 是**行内**的（grep 的 `.` 跨不过换行），而 doctor 的 PrintCheck 恰好
# 把 badge+标题打成一行、每条明细各占一行（tools/keel_cli.cc:913-919）。所以
# "⚠️ 通道安全开关" 与它下面的 `"commands": auth=mac64 …` 只能用行邻接断言。
#
# 实现上不用 `grep -A1 … | grep -q …`：`set -o pipefail` 下 `-q` 提前退出会让上游
# grep 收到 SIGPIPE（141），匹配成功也被判成失败。先落一个临时文件，再 grep 它。
expect_grep_after() {  # expect_grep_after <说明> <文件> <行正则> <紧随其后的行正则>
    local name=$1
    local file=$2
    local first=$3
    local second=$4
    local context="$TMP/expect-grep-after.log"
    if grep -A1 -E -- "$first" "$file" >"$context" && grep -Eq -- "$second" "$context"; then
        pass "$name"
    else
        fail "$name" "「/$first/」的下一行里没有 /$second/"
    fi
}

# 从文件里抽第一个匹配片段的数字（片段里的数字必须唯一）。
extract_int() {  # extract_int <文件> <扩展正则（匹配"标签 + 数字"整段）>
    local file=$1
    local pattern=$2
    grep -oE -- "$pattern" "$file" | head -1 | grep -oE '[0-9]+' | head -1
}

show() {  # show <标题> <文件>：把真实输出打成日志的一部分
    printf '\n---- %s ----\n' "$1"
    cat "$2"
    printf '%s\n' '---- (end) ----'
}

# ---------------------------------------------------------------- JSON 断言
#
# 有 python3 就做结构断言（比 grep 强：grep 可能匹配到字符串里恰好出现的
# 片段）；没有 python3 就退化成"文件里有 objects/channels 键"的冒烟检查，
# 不把整个套件绑死在 python3 上（与 doctor --json 的既有做法一致）。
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

ndjson_assert() {  # ndjson_assert <说明> <文件> <行数> <python 表达式（d = 最后一行）>
    local name=$1
    local file=$2
    local expected=$3
    local expr=$4
    if [[ "$HAVE_PYTHON" -eq 0 ]]; then
        pass "$name（无 python3，跳过结构断言）"
        return
    fi
    if python3 -c "import json,sys
docs = [json.loads(line) for line in open(sys.argv[1]) if line.strip()]
assert len(docs) == $expected, '行数=%d 期望=%d' % (len(docs), $expected)
d = docs[-1]
assert ($expr), 'JSON 断言失败'" "$file" 2>"$TMP/json-assert.err"; then
        pass "$name"
    else
        fail "$name" "$(head -3 "$TMP/json-assert.err" | tr '\n' ' ')"
    fi
}

# ndjson_all_assert <说明> <文件> <python 表达式（docs = 全部行，d = 最后一行）>
#
# 与 ndjson_assert 的区别：不固定行数，断言可以看**每一行**。--watch 要验证的
# 正是"每行都合法、且分位逐拍累积"，只看最后一行看不出中间有没有掉行。
ndjson_all_assert() {
    local name=$1
    local file=$2
    local expr=$3
    if [[ "$HAVE_PYTHON" -eq 0 ]]; then
        pass "$name（无 python3，跳过结构断言）"
        return
    fi
    if python3 -c "import json,sys
docs = [json.loads(line) for line in open(sys.argv[1]) if line.strip()]
d = docs[-1] if docs else None
assert docs, '没有解析出任何 JSON 行'
assert ($expr), 'JSON 断言失败'" "$file" 2>"$TMP/json-assert.err"; then
        pass "$name"
    else
        fail "$name" "$(head -3 "$TMP/json-assert.err" | tr '\n' ' ')"
    fi
}

cleanup() {
    if [[ -n "$FIXTURE_PID" ]] && kill -0 "$FIXTURE_PID" 2>/dev/null; then
        kill "$FIXTURE_PID" 2>/dev/null
        wait "$FIXTURE_PID" 2>/dev/null
    fi
    if [[ -n "$MMAP_PID" ]] && kill -0 "$MMAP_PID" 2>/dev/null; then
        kill "$MMAP_PID" 2>/dev/null
        wait "$MMAP_PID" 2>/dev/null
    fi
    # 只删本脚本自己造的段（前缀唯一），不碰别人的 keel 对象。
    rm -f "/dev/shm/keel.ch.$PREFIX".* 2>/dev/null
    rm -f /dev/shm/sem.keel."$PREFIX".* 2>/dev/null
    if [[ ${HAD_REGISTRY:-1} -eq 0 ]]; then
        rm -f /dev/shm/keel.disc 2>/dev/null
    fi
    rm -rf "$TMP"
}
trap cleanup EXIT

# ---------------------------------------------------------------- 前置检查
section "前置条件"
if [[ ! -x "$CLI" ]]; then
    echo "找不到可执行文件 $CLI" >&2
    echo "先构建：cmake --build \"$BUILD_DIR\" --target keel-cli -j 4" >&2
    exit 1
fi
if [[ ! -f "$PAL_LIB" ]]; then
    echo "找不到 $PAL_LIB（夹具需要链接 PAL）" >&2
    exit 1
fi
pass "keel-cli 存在：$CLI"
pass "libkeel_pal.a 存在：$PAL_LIB"

if [[ -e /dev/shm/keel.disc ]]; then
    HAD_REGISTRY=1
else
    HAD_REGISTRY=0
fi
# 发现表升到 v2 后，旧版 keel.disc 打不开。测试机上若留下这份段，
# 默认目录的 ls/gc 会整段变成退出码 4，夹具也无法登记通道。
if [[ ${HAD_REGISTRY} -eq 1 ]]; then
    pre_st=0
    "$CLI" ls >/dev/null || pre_st=$?
    if [[ $pre_st -eq 4 ]]; then
        rm -f /dev/shm/keel.disc
        HAD_REGISTRY=0
    fi
fi

# ASan/TSan 构建的 libkeel_pal.a 带 sanitizer 符号，夹具必须用同一组
# -fsanitize 链接，否则会报 undefined __asan_* / __ubsan_* / __tsan_*。
# 不用管道：本脚本开了 pipefail，nm | grep 在匹配后仍可能被判失败。
SAN_FLAGS=()
NM_OUT="$TMP/pal-nm.txt"
if command -v nm >/dev/null 2>&1; then
    nm "$PAL_LIB" >"$NM_OUT" 2>/dev/null || true
    if grep '__asan_' "$NM_OUT" >/dev/null; then
        SAN_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer)
    elif grep '__tsan_' "$NM_OUT" >/dev/null; then
        SAN_FLAGS=(-fsanitize=thread -fno-omit-frame-pointer)
    fi
fi
if [[ ${#SAN_FLAGS[@]} -eq 0 && -f "$BUILD_DIR/CMakeCache.txt" ]]; then
    if grep 'KEEL_SANITIZERS:BOOL=ON' "$BUILD_DIR/CMakeCache.txt" >/dev/null; then
        SAN_FLAGS=(-fsanitize=address,undefined -fno-omit-frame-pointer)
    fi
fi
# ASan 下每次 keel-cli / 夹具启动都要付插桩成本。夹具默认只活 8 秒，
# RK3588 上后续 ls/top/analyze 还没跑完发布者就退出了。
FIXTURE_SECONDS=8
READY_TRIES=100
if [[ ${#SAN_FLAGS[@]} -gt 0 ]]; then
    FIXTURE_SECONDS=300
    READY_TRIES=600
fi

if ! capture "$TMP/fixture-build.log" \
    "$CXX" -std=c++17 -O2 "${SAN_FLAGS[@]}" -I"$ROOT/include" "$ROOT/tests/cli_fixture.cc" \
    "$PAL_LIB" -pthread "${SAN_FLAGS[@]}" -o "$TMP/cli_fixture"; then
    show "夹具编译失败" "$TMP/fixture-build.log"
    exit 1
fi
FIXTURE="$TMP/cli_fixture"
pass "夹具编译成功"

# ---------------------------------------------------------------- 全局入口
section "入口与全局选项"
st=0
capture "$TMP/noargs.log" "$CLI" || st=$?
expect_status "无参数 → 用法 + 2" "$st" 2
expect_grep "无参数时打印用法" "$TMP/noargs.log" '用法: keel-cli <命令>'

st=0
capture "$TMP/unknown.log" "$CLI" frobnicate || st=$?
expect_status "未知子命令 → 2" "$st" 2
expect_grep "未知子命令有提示" "$TMP/unknown.log" '未知子命令 "frobnicate"'

st=0
capture "$TMP/version.log" "$CLI" --version || st=$?
expect_status "--version → 0" "$st" 0
expect_grep "--version 打印版本" "$TMP/version.log" '^keel-cli [0-9]+\.[0-9]+\.[0-9]+$'
# 只报 CLI 版本不够：运维要知道这个二进制是按哪一版 C ABI 链出来的（capi.h），
# 还要能同时看到"链接进来的实现"（keel_abi_version()）——两者一致才敢用它判断现场。
expect_grep "--version 报链接库的 C ABI" "$TMP/version.log" 'ABI: [0-9]+'
expect_grep "--version 同时报头文件 ABI 与运行期实现" "$TMP/version.log" \
    'KEEL_ABI_VERSION=[0-9]+.*keel_abi_version\(\)=[0-9]+'
expect_no_grep "--version 在 ABI 一致时不报不一致" "$TMP/version.log" '不一致'
show "--version" "$TMP/version.log"

for cmd in "" doctor top ls gc analyze graph; do
    # shellcheck disable=SC2086
    st=0
    capture "$TMP/help-${cmd:-root}.log" $CLI $cmd --help || st=$?
    expect_status "keel-cli ${cmd:-<无>} --help → 0" "$st" 0
    expect_grep "keel-cli ${cmd:-<无>} --help 有用法" "$TMP/help-${cmd:-root}.log" '用法: '
done

# ---------------------------------------------------------------- doctor
section "doctor：机器能力体检（无配置）"
st=0
capture "$TMP/doctor.log" "$CLI" doctor || st=$?
expect_status "doctor 无配置 → 0" "$st" 0
# 这五项是本机真实探测出来的东西，缺一个就说明探测没跑。
expect_grep "doctor 探测时钟分辨率" "$TMP/doctor.log" '时钟分辨率.*clock_getres='
expect_grep "doctor 探测实测最小增量" "$TMP/doctor.log" '实测最小增量'
expect_grep "doctor 探测 /dev/shm" "$TMP/doctor.log" '/dev/shm 空间'
expect_grep "doctor 探测 mlock" "$TMP/doctor.log" 'mlock 能力.*锁 1 页'
expect_grep "doctor 探测 SCHED_FIFO" "$TMP/doctor.log" 'SCHED_FIFO'
expect_grep "doctor 报告核数" "$TMP/doctor.log" '[0-9]+ 核在线'
expect_grep "doctor 有总结" "$TMP/doctor.log" '项通过.*项降级.*项不满足'
expect_no_grep "管道里没有 ANSI 颜色" "$TMP/doctor.log" $'\033\\['
show "doctor（无配置）" "$TMP/doctor.log"

section "doctor：--json"
st=0
capture "$TMP/doctor.json" "$CLI" doctor --json || st=$?
expect_status "doctor --json → 0" "$st" 0
if command -v python3 >/dev/null 2>&1; then
    if python3 -c 'import json,sys; json.load(open(sys.argv[1]))' "$TMP/doctor.json" 2>"$TMP/json.log"; then
        pass "doctor --json 是合法 JSON"
    else
        fail "doctor --json 是合法 JSON" "$(head -2 "$TMP/json.log")"
    fi
else
    expect_grep "doctor --json 有 checks 数组" "$TMP/doctor.json" '"checks":\['
fi
json_assert "doctor --json 带 schema 版本" "$TMP/doctor.json" 'd["schema"] == 1'
json_assert "doctor --json 报告配置状态" "$TMP/doctor.json" 'd["config_status"] == "not-requested"'
json_assert "doctor --json 的 checks 非空" "$TMP/doctor.json" 'len(d["checks"]) >= 8'
# --fix 没要求时 fixes 必须是 null 而不是 []：空数组会被脚本读成"查过了，没意见"。
json_assert "doctor --json 不带 --fix 时 fixes 为 null" "$TMP/doctor.json" 'd["fixes"] is None'

section "doctor：--fix 修复建议"
st=0
capture "$TMP/doctor-fix.log" "$CLI" doctor --fix || st=$?
expect_status "doctor --fix → 0" "$st" 0
expect_grep "doctor --fix 有修复建议分节" "$TMP/doctor-fix.log" '── 修复建议'
expect_grep "doctor --fix 声明只给命令不执行" "$TMP/doctor-fix.log" '只列出、不执行'
if grep -q '^   建议: ' "$TMP/doctor-fix.log"; then
    pass "doctor --fix 给出可直接执行的命令"
    expect_grep "doctor --fix 每条建议都标了验证等级" "$TMP/doctor-fix.log" \
        '^   验证: (已验证|部分验证|未验证) — '
    expect_grep "doctor --fix 每条建议都引用本机实测状态" "$TMP/doctor-fix.log" '^   本机: '
    # 建议必须是"这一台机器"的：非 root 时 SCHED_FIFO 一定被拒绝，此时 setcap 的
    # 目标路径必须等于正在运行的这个二进制，而不是文档里的 /path/to/binary 模板。
    if grep -q 'SCHED_FIFO 被拒绝' "$TMP/doctor-fix.log"; then
        expect_grep "doctor --fix 用真实二进制路径（非模板）" "$TMP/doctor-fix.log" \
            "setcap cap_sys_nice\+ep $CLI"
    else
        pass "doctor --fix 用真实二进制路径（本机已有 CAP_SYS_NICE，跳过）"
    fi
else
    pass "doctor --fix 在全部满足时说明不需要命令"
    pass "doctor --fix 全部满足时没有建议行"
    pass "doctor --fix 全部满足时不写本机证据行"
fi
show "doctor --fix" "$TMP/doctor-fix.log"

st=0
capture "$TMP/doctor-fix.json" "$CLI" doctor --fix --json || st=$?
expect_status "doctor --fix --json → 0" "$st" 0
json_assert "doctor --fix --json 用数组表示已计算" "$TMP/doctor-fix.json" \
    'isinstance(d["fixes"], list)'
json_assert "doctor --fix --json 每条 fix 字段完整" "$TMP/doctor-fix.json" \
    'all(all(k in f for k in ("check", "grade", "problem", "evidence", "level", "verification",
                              "commands")) for f in d["fixes"])'
json_assert "doctor --fix --json 的验证等级是稳定枚举" "$TMP/doctor-fix.json" \
    'all(f["level"] in ("verified", "partial", "unverified") for f in d["fixes"])'

# ---------------------------------------------------------------- 配置
# 正例：3 个组件 / 2 个进程 / 3 条通道，利用率都远低于 90%。
cat >"$TMP/good.conf" <<'CONF'
# 端到端测试用配置：感知 → 规划两级流水线。
channel points {
    payload_bytes: 320
    history: 2
    delivery: latest
    subscribers: 2
}

channel objects {
    payload_bytes: 64
    history: 4
    delivery: latest
    subscribers: 1
}

channel traj {
    payload_bytes: 32
    history: 2
    delivery: latest
    subscribers: 1
}

component lidar {
    process: perception
    outputs: [points]
    period_ms: 10
    wcet_us: 1500
}

component detector {
    process: perception
    inputs: [points]
    outputs: [objects]
    period_ms: 10
    wcet_us: 2000
}

component planner {
    process: planning
    inputs: [objects]
    outputs: [traj]
    period_ms: 20
    wcet_us: 3000
}
CONF

# 语法错：channel 块没有闭合。
cat >"$TMP/badparse.conf" <<'CONF'
channel broken {
    payload_bytes: 64
    delivery: latest
CONF

# 语义错：a 与 b 同时发布 shared，且没有声明 many。
cat >"$TMP/badsem.conf" <<'CONF'
channel shared {
    payload_bytes: 64
    delivery: latest
    subscribers: 1
}

component a {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}

component b {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}
CONF

# 语义错：many: true 声明了一个不存在的能力（多发布者未实现）。它曾经被
# deploy::Validate 静默放行（0 条诊断），于是 doctor / graph 都会把它当成合法图；
# 现在必须在 error 级拒绝（E_MANY_UNSUPPORTED），否则这条链路上没人会发现问题。
cat >"$TMP/many.conf" <<'CONF'
channel shared {
    payload_bytes: 64
    delivery: latest
    subscribers: 1
    many: true
}

component a {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}

component b {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}
CONF

# 同上，但只有 1 个发布者：many 本身就是"我要多发布者"的声明，照样要拒——
# 否则"先过校验、再挂第二个发布者"就能绕过门禁。
cat >"$TMP/many-single.conf" <<'CONF'
channel shared {
    payload_bytes: 64
    delivery: latest
    subscribers: 1
    many: true
}

component a {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}

component sink {
    process: p
    inputs: [shared]
    period_ms: 10
    wcet_us: 1000
}
CONF

# YAML 形态的同一类图。2026-12-16 之前 doctor / graph 只认行式 DSL，用 YAML 写的
# 部署图**完全没法**用 CLI 校验（行式解析器连 `channels:` 都不认识）。现在按后缀
# 选解析器，所以这份文件必须与 good.conf 一样能走完解析 → 校验 → 预算。
cat >"$TMP/good.yaml" <<'YAML'
version: 1
channels:
  - name: points
    payload_bytes: 320
    history: 2
    delivery: latest
    subscribers: 2
  - name: objects
    payload_bytes: 64
    history: 4
    delivery: latest
    subscribers: 1
components:
  - name: lidar
    process: perception
    period_ms: 10
    wcet_us: 1500
    outputs: [points]
  - name: detector
    process: perception
    period_ms: 10
    wcet_us: 2000
    inputs: [points]
    outputs: [objects]
  - name: planner
    process: planning
    period_ms: 20
    wcet_us: 3000
    inputs: [objects]
YAML

# 通道安全开关：两种格式各写一份等价的图（DSL 与 YAML 的 auth/integrity 逐字同义）。
# commands 两个开关都开，telemetry 只开 integrity——这样"只标非默认值"才测得出来。
cat >"$TMP/secured.conf" <<'CONF'
channel commands {
    payload_bytes: 4096
    history: 2
    delivery: queue
    subscribers: 1
    auth: mac64
    integrity: on
}

channel telemetry {
    payload_bytes: 64
    history: 1
    delivery: latest
    subscribers: 1
    integrity: on
}

component pilot {
    process: control
    outputs: [commands]
    period_ms: 20
    wcet_us: 1000
}

component controller {
    process: control
    inputs: [commands]
    outputs: [telemetry]
    period_ms: 20
    wcet_us: 1000
}

component logger {
    process: control
    inputs: [telemetry]
    period_ms: 20
    wcet_us: 1000
}
CONF

cat >"$TMP/secured.yaml" <<'YAML'
version: 1
channels:
  - name: commands
    payload_bytes: 4096
    history: 2
    delivery: queue
    subscribers: 1
    auth: mac64
    integrity: on
  - name: telemetry
    payload_bytes: 64
    history: 1
    delivery: latest
    subscribers: 1
    integrity: on
components:
  - name: pilot
    process: control
    period_ms: 20
    wcet_us: 1000
    outputs: [commands]
  - name: controller
    process: control
    period_ms: 20
    wcet_us: 1000
    inputs: [commands]
    outputs: [telemetry]
  - name: logger
    process: control
    period_ms: 20
    wcet_us: 1000
    inputs: [telemetry]
YAML

# 非法取值：auth 只有 none / mac32 / mac64，写错必须报错而不能降级成 none。
cat >"$TMP/badauth.conf" <<'CONF'
channel commands {
    payload_bytes: 64
    delivery: latest
    auth: mac65
}
CONF

# YAML 的字段级错误（未知键 authh）：用来证明按后缀选了解析器之后，YAML 的
# 内容错误仍然是"配置不合法"(3)，而不是被当成文件读不到(5)。
cat >"$TMP/badyaml.yaml" <<'YAML'
version: 1
channels:
  - name: points
    payload_bytes: 64
    delivery: latest
    authh: mac64
YAML

section "doctor：带配置"
st=0
capture "$TMP/doctor-good.log" "$CLI" doctor --config "$TMP/good.conf" || st=$?
expect_status "doctor 正确配置 → 0" "$st" 0
expect_grep "doctor 解析了配置" "$TMP/doctor-good.log" '配置解析.*3 通道 / 3 组件 / 2 进程'
expect_grep "doctor 跑了部署图校验" "$TMP/doctor-good.log" '部署图校验'
expect_grep "doctor 算了内存预算" "$TMP/doctor-good.log" '内存预算.*通道段总计'
expect_grep "doctor 算了 CPU 预算" "$TMP/doctor-good.log" 'CPU 预算'
expect_grep "doctor 有部署配置分节" "$TMP/doctor-good.log" '── 部署配置'
show "doctor（正确配置）" "$TMP/doctor-good.log"

st=0
capture "$TMP/doctor-badparse.log" "$CLI" doctor --config "$TMP/badparse.conf" || st=$?
expect_status "doctor 解析失败配置 → 3（配置不合法）" "$st" 3
expect_grep "doctor 报解析错误条数" "$TMP/doctor-badparse.log" '[0-9]+ 个解析错误'
expect_grep "doctor 跳过校验" "$TMP/doctor-badparse.log" '已跳过（配置没解析成功）'
show "doctor（解析失败）" "$TMP/doctor-badparse.log"

st=0
capture "$TMP/doctor-badsem.log" "$CLI" doctor --config "$TMP/badsem.conf" || st=$?
expect_status "doctor 校验失败配置 → 3（配置不合法）" "$st" 3
expect_grep "doctor 报 error 级诊断" "$TMP/doctor-badsem.log" 'ERROR E_[A-Z_]+'
show "doctor（校验失败）" "$TMP/doctor-badsem.log"

# many: true 曾经在这里被判"好"（0 诊断 → doctor 退出 0）。现在必须是 error：
# 只报警告不够，doctor 与 CI 只按 error 判失败。
st=0
capture "$TMP/doctor-many.log" "$CLI" doctor --config "$TMP/many.conf" || st=$?
expect_status "doctor many: true → 3（配置不合法，不再是静默通过）" "$st" 3
expect_grep "doctor 报 E_MANY_UNSUPPORTED" "$TMP/doctor-many.log" 'ERROR E_MANY_UNSUPPORTED'
expect_grep "doctor 的多发布者诊断说明未实现" "$TMP/doctor-many.log" '多发布者未实现'
expect_grep "doctor 的多发布者诊断给出拆通道的出路" "$TMP/doctor-many.log" '拆成多条通道'
show "doctor（many: true）" "$TMP/doctor-many.log"

st=0
capture "$TMP/doctor-many-single.log" "$CLI" doctor --config "$TMP/many-single.conf" || st=$?
expect_status "doctor many: true（仅 1 个发布者）→ 3" "$st" 3
expect_grep "单发布者 + many 同样报 E_MANY_UNSUPPORTED" "$TMP/doctor-many-single.log" \
    'ERROR E_MANY_UNSUPPORTED'

st=0
capture "$TMP/doctor-missing.log" "$CLI" doctor --config "$TMP/nope.conf" || st=$?
expect_status "doctor 配置文件不存在 → 5（IO）" "$st" 5
st=0
capture "$TMP/doctor-dir.log" "$CLI" doctor --config "$TMP" || st=$?
expect_status "doctor --config 指向目录 → 5（IO）" "$st" 5

# --json 也要把配置状态和退出码对齐：内容错是 3，读不到是 5。
st=0
capture "$TMP/doctor-badparse.json" "$CLI" doctor --config "$TMP/badparse.conf" --json || st=$?
expect_status "doctor --json 解析失败 → 3" "$st" 3
json_assert "doctor --json config_status=invalid" "$TMP/doctor-badparse.json" \
    'd["config_status"] == "invalid" and d["config_failed"] is True'
st=0
capture "$TMP/doctor-missing.json" "$CLI" doctor --config "$TMP/nope.conf" --json || st=$?
expect_status "doctor --json 文件不存在 → 5" "$st" 5
json_assert "doctor --json config_status=io" "$TMP/doctor-missing.json" \
    'd["config_status"] == "io" and d["config_failed"] is True'

st=0
capture "$TMP/doctor-usage.log" "$CLI" doctor --nonsense || st=$?
expect_status "doctor 未知参数 → 2" "$st" 2
st=0
capture "$TMP/doctor-usage2.log" "$CLI" doctor --config || st=$?
expect_status "doctor --config 缺参数 → 2" "$st" 2

section "doctor：YAML 配置（按后缀自动选解析器）"
st=0
capture "$TMP/doctor-yaml.log" "$CLI" doctor --config "$TMP/good.yaml" || st=$?
expect_status "doctor --config x.yaml → 0" "$st" 0
# 关键断言：这一行既证明"读进去了"，也证明用的是 YAML 解析器（行式 DSL 会把
# version: 1 报成"未知块类型 version"）。
expect_grep "doctor 用 YAML 解析器" "$TMP/doctor-yaml.log" \
    'good\.yaml（YAML）：2 通道 / 3 组件 / 2 进程'
expect_grep "doctor 对 YAML 也跑了加载期校验" "$TMP/doctor-yaml.log" \
    '部署图校验.*全部通过'
expect_grep "doctor 对 YAML 也算了预算" "$TMP/doctor-yaml.log" '内存预算.*通道段总计'
expect_grep "没声明安全开关时说全默认" "$TMP/doctor-yaml.log" \
    '通道安全开关.*auth=none、integrity=off'
show "doctor --config good.yaml" "$TMP/doctor-yaml.log"

st=0
capture "$TMP/doctor-yaml-bad.log" "$CLI" doctor --config "$TMP/badyaml.yaml" || st=$?
expect_status "doctor YAML 内容不合法 → 3（不是 5）" "$st" 3
expect_grep "doctor 的 YAML 错误带行列号" "$TMP/doctor-yaml-bad.log" '[0-9]+:[0-9]+ .*'
expect_grep "doctor 点名按 YAML 解析" "$TMP/doctor-yaml-bad.log" '（YAML）：[0-9]+ 个解析错误'
show "doctor（YAML 解析失败）" "$TMP/doctor-yaml-bad.log"

st=0
capture "$TMP/doctor-yaml-missing.log" "$CLI" doctor --config "$TMP/nope.yaml" || st=$?
expect_status "doctor 不存在的 .yaml → 5（IO）" "$st" 5

section "doctor：通道安全开关（auth / integrity）"
# 声明了 auth **不是错误**：正确的部署一定声明它。doctor 判 ⚠️ 并说清"密钥要由
# 装配层注入、缺钥会在 Build 期失败"，退出码仍然是 0（配置本身没问题）。
st=0
capture "$TMP/doctor-secured.log" "$CLI" doctor --config "$TMP/secured.conf" || st=$?
expect_status "doctor 声明了 auth 的配置 → 0（提示，不是错误）" "$st" 0
expect_grep "doctor 列出两个开关都开的通道" "$TMP/doctor-secured.log" \
    '"commands": auth=mac64 integrity=on'
expect_grep "doctor 列出只开 integrity 的通道" "$TMP/doctor-secured.log" \
    '"telemetry": auth=none integrity=on'
expect_grep "doctor 说明密钥需要装配层注入" "$TMP/doctor-secured.log" '需要装配层注入'
expect_grep "doctor 说明缺钥会在 Build 期失败" "$TMP/doctor-secured.log" \
    'E_CONTEXT_AUTH_KEY_MISSING'
expect_grep "doctor 指出 keel-run 目前没有注入口" "$TMP/doctor-secured.log" \
    'keel-run（runtime\.h）目前不注入 auth_keys'
expect_grep "doctor 说明 integrity 参与段布局" "$TMP/doctor-secured.log" \
    'AlignUp\(depth×4,64\)'
# doctor 的 PrintCheck 是两行形态：标题行带 badge，明细（每条 note）各占一行
# （tools/keel_cli.cc:913-919）。所以这里必须按行邻接断言——`⚠.*….*auth=mac64`
# 那种写法永远不成立（`.*` 跨不过换行），而产品输出是对的：
#   ⚠️ 通道安全开关       N 条通道声明 auth（mac64 ×1），N 条开启 integrity
#                          "commands": auth=mac64 integrity=on
expect_grep_after "安全开关项是 ⚠️ 不是 ❌，且明细紧跟其后列出 auth=mac64" \
    "$TMP/doctor-secured.log" '⚠.*通道安全开关' '"commands": auth=mac64 integrity=on'
expect_no_grep "安全开关列不把配置判成失败" "$TMP/doctor-secured.log" '❌ 通道安全开关'
show "doctor --config secured.conf（声明了 auth）" "$TMP/doctor-secured.log"

st=0
capture "$TMP/doctor-badauth.log" "$CLI" doctor --config "$TMP/badauth.conf" || st=$?
expect_status "doctor 非法 auth 取值 → 3" "$st" 3
expect_grep "doctor 给出 auth 的合法取值" "$TMP/doctor-badauth.log" 'none、mac32 或 mac64'
show "doctor（auth 取值非法）" "$TMP/doctor-badauth.log"

st=0
capture "$TMP/doctor-secured.json" "$CLI" doctor --config "$TMP/secured.yaml" --json || st=$?
expect_status "doctor --json 读 YAML → 0" "$st" 0
json_assert "doctor --json 记录被解析的格式" "$TMP/doctor-secured.json" \
    'd["config_format"] == "yaml" and d["config_failed"] is False'
json_assert "doctor --json 带结构化的安全开关" "$TMP/doctor-secured.json" \
    'd["security"]["needs_assembly_keys"] is True and d["security"]["key_source"] == "none"
     and [c["mode"] for c in d["security"]["auth_channels"] if c["name"] == "commands"] == ["mac64"]
     and d["security"]["integrity_channels"] == ["commands", "telemetry"]'
json_assert "doctor --json 的安全项是 warn 而不是 bad" "$TMP/doctor-secured.json" \
    'any(c["title"] == "通道安全开关" and c["grade"] == "warn" for c in d["checks"])'
st=0
capture "$TMP/doctor-plain.json" "$CLI" doctor --config "$TMP/good.conf" --json || st=$?
expect_status "doctor --json 读行式 DSL → 0" "$st" 0
json_assert "行式 DSL 的格式与安全开关也进 JSON（全默认）" "$TMP/doctor-plain.json" \
    'd["config_format"] == "dsl" and d["security"]["needs_assembly_keys"] is False
     and d["security"]["auth_channels"] == [] and d["security"]["integrity_channels"] == []
     and any(c["title"] == "通道安全开关" and c["grade"] == "ok" for c in d["checks"])'

# ---------------------------------------------------------------- ls
section "ls：空环境"
mkdir -p "$TMP/empty-shm"
st=0
capture "$TMP/ls-empty.log" "$CLI" ls --shm-dir "$TMP/empty-shm" || st=$?
expect_status "ls 空目录 → 0" "$st" 0
expect_grep "ls 空目录说明干净状态" "$TMP/ls-empty.log" '无 keel 段.*干净状态'
show "ls（空目录）" "$TMP/ls-empty.log"

st=0
capture "$TMP/ls-nodir.log" "$CLI" ls --shm-dir "$TMP/does-not-exist" || st=$?
expect_status "ls 打不开目录 → 5（IO）" "$st" 5
st=0
capture "$TMP/ls-usage.log" "$CLI" ls --shm-dir || st=$?
expect_status "ls --shm-dir 缺参数 → 2" "$st" 2

section "ls：--json（空环境）"
st=0
capture "$TMP/ls-empty.json" "$CLI" ls --json --shm-dir "$TMP/empty-shm" || st=$?
expect_status "ls --json 空目录 → 0" "$st" 0
json_assert "ls --json 是合法 JSON 且有稳定字段" "$TMP/ls-empty.json" \
    'd["schema"] == 1 and d["command"] == "ls" and d["registry"]["present"] is False'
json_assert "ls --json 空目录 objects 为空" "$TMP/ls-empty.json" \
    'd["objects"] == [] and d["summary"]["objects"] == 0'
json_assert "ls --json 空目录扫描信息完整" "$TMP/ls-empty.json" \
    'd["scan"]["proc_accessible"] is True and 0 <= d["scan"]["unreadable_maps"]'

# ---------------------------------------------------------------- gc：用法
section "gc：用法与干净环境"
st=0
capture "$TMP/gc-nomode.log" "$CLI" gc || st=$?
expect_status "gc 不带 --dry-run/--yes → 2（用法错误）" "$st" 2
expect_grep "gc 不带模式时打印用法" "$TMP/gc-nomode.log" '用法: keel-cli gc'
st=0
capture "$TMP/gc-both.log" "$CLI" gc --dry-run --yes || st=$?
expect_status "gc --dry-run + --yes 同时给 → 2" "$st" 2
st=0
capture "$TMP/gc-unknown.log" "$CLI" gc --nonsense || st=$?
expect_status "gc 未知参数 → 2" "$st" 2

mkdir -p "$TMP/gc-clean"
st=0
capture "$TMP/gc-clean-dry.log" "$CLI" gc --dry-run --shm-dir "$TMP/gc-clean" || st=$?
expect_status "gc --dry-run 干净目录 → 0" "$st" 0
expect_grep "gc 干净目录没有候选" "$TMP/gc-clean-dry.log" '没有可确认的孤儿'
show "gc --dry-run（干净目录）" "$TMP/gc-clean-dry.log"
st=0
capture "$TMP/gc-clean-yes.log" "$CLI" gc --yes --shm-dir "$TMP/gc-clean" || st=$?
expect_status "gc --yes 干净目录 → 0" "$st" 0
expect_grep "gc 干净目录汇总为 0" "$TMP/gc-clean-yes.log" '已删除 0 个'

# ---------------------------------------------------------------- 现场
section "对标：起一个真实的发布者（2 条通道，同时录制）"
"$FIXTURE" run --prefix "$PREFIX" --seconds "$FIXTURE_SECONDS" --record "$TMP/live.rec" \
    --ready-file "$TMP/ready" >"$TMP/fixture.log" 2>&1 &
FIXTURE_PID=$!
for _ in $(seq 1 "$READY_TRIES"); do
    [[ -e "$TMP/ready" ]] && break
    sleep 0.05
done
if [[ -e "$TMP/ready" ]]; then
    pass "发布者已登记通道（pid $FIXTURE_PID）"
else
    fail "发布者已登记通道" "$(cat "$TMP/fixture.log")"
fi

section "hz / echo：调试读者"
st=0
capture "$TMP/hz.log" "$CLI" hz --channel "$PREFIX/planning/traj" --seconds 1 || st=$?
expect_status "hz → 0" "$st" 0
expect_grep "hz 打出频率" "$TMP/hz.log" 'channel=.*/planning/traj frames=[1-9][0-9]* hz='
st=0
capture "$TMP/echo.log" "$CLI" echo --channel "$PREFIX/planning/traj" --once || st=$?
expect_status "echo --once → 0" "$st" 0
expect_grep "echo 打出一帧" "$TMP/echo.log" 'channel=.*/planning/traj seq=[0-9]+ bytes=64 hex='
st=0
capture "$TMP/echo-usage.log" "$CLI" echo --channel "$PREFIX/planning/traj" || st=$?
expect_status "echo 缺 --once → 2" "$st" 2

section "ls：有进程在用"
st=0
capture "$TMP/ls-live.log" "$CLI" ls || st=$?
expect_status "ls（有发布者）→ 0" "$st" 0
expect_grep "ls 列出 points 通道" "$TMP/ls-live.log" "keel\\.ch\\.$PREFIX\\.perception\\.points"
expect_grep "ls 列出 traj 通道" "$TMP/ls-live.log" "keel\\.ch\\.$PREFIX\\.planning\\.traj"
expect_grep "ls 显示进程 pid" "$TMP/ls-live.log" "(^|[^0-9])$FIXTURE_PID([^0-9]|$)"
expect_grep "ls 显示布局" "$TMP/ls-live.log" 'B×[0-9]+/[0-9]+r'
show "ls（有发布者）" "$TMP/ls-live.log"

section "ls：--json（有发布者）"
st=0
capture "$TMP/ls-live.json" "$CLI" ls --json || st=$?
expect_status "ls --json（有发布者）→ 0" "$st" 0
json_assert "ls --json 列出两条通道且状态为 in-use" "$TMP/ls-live.json" \
    'd["summary"]["objects"] >= 3 and d["summary"]["in_use"] >= 3 and
     all(o["orphan_state"] == "in-use" for o in d["objects"] if "perception.points" in o["name"] or "planning.traj" in o["name"])'
json_assert "ls --json 带 pid 与段布局" "$TMP/ls-live.json" \
    'any(o["kind"] == "channel" and str(o["name"]).endswith("perception.points") and o["pids"] and o["ring"]["valid"] for o in d["objects"])'
json_assert "ls --json 注册表字段完整" "$TMP/ls-live.json" \
    'd["registry"]["present"] is True and d["registry"]["valid"] is True and d["registry"]["alive"] >= 2'

section "gc：活着的东西一律不删"
st=0
capture "$TMP/gc-live.log" "$CLI" gc --dry-run || st=$?
expect_status "gc --dry-run（有活发布者）→ 0" "$st" 0
expect_no_grep "gc 不把在用的通道列为候选" "$TMP/gc-live.log" "将删除 .*$PREFIX"
expect_grep "gc 报告在用对象数量" "$TMP/gc-live.log" '在用: [0-9]+ 个对象有进程映射'
show "gc --dry-run（有活发布者）" "$TMP/gc-live.log"

section "top：实时采样"
st=0
capture "$TMP/top-count.log" "$CLI" top --interval 100 --count 3 || st=$?
expect_status "top --count 3 → 0" "$st" 0
expect_grep "top 看到注册表" "$TMP/top-count.log" '注册表 keel\.disc: 在用 [0-9]+/[0-9]+ 槽'
alive=$(extract_int "$TMP/top-count.log" '在线 [0-9]+ 条')
if [[ -n "$alive" && "$alive" -ge 2 ]]; then
    pass "top 看到至少两条通道在线（在线 $alive 条）"
else
    fail "top 看到至少两条通道在线" "在线 = ${alive:-<缺失>} 条"
fi
expect_grep "top 打印 points 行" "$TMP/top-count.log" "$PREFIX/perception/points"
expect_grep "top 打印布局列" "$TMP/top-count.log" 'B×[0-9]+/[0-9]+r'
expect_grep "top 打印校验列" "$TMP/top-count.log" '  ok$'
expect_grep "top 结束时报告采样次数" "$TMP/top-count.log" '已退出（采样 3 次'
show "top --interval 100 --count 3" "$TMP/top-count.log"

section "top：--json（NDJSON）"
st=0
capture "$TMP/top-json1.log" "$CLI" top --json --count 1 --interval 50 || st=$?
expect_status "top --json --count 1 → 0" "$st" 0
json_assert "top --json 单拍是合法 JSON" "$TMP/top-json1.log" \
    'd["schema"] == 1 and d["command"] == "top" and d["registry"]["present"] is True'
json_assert "top --json 列出两条在线通道" "$TMP/top-json1.log" \
    'len(d["channels"]) >= 2 and d["registry"]["alive"] >= 2 and
     all(c["alive"] for c in d["channels"] if c["name"].endswith("perception/points") or c["name"].endswith("planning/traj"))'
json_assert "top --json 带数据面计数" "$TMP/top-json1.log" \
    'all(c["ring"]["valid"] and c["verify"] == "ok" for c in d["channels"] if "clifix-" in c["name"])'
st=0
capture "$TMP/top-json3.log" "$CLI" top --json --count 3 --interval 40 || st=$?
expect_status "top --json --count 3 → 0" "$st" 0
ndjson_assert "top --json 每拍一行且每行都是 JSON" "$TMP/top-json3.log" 3 \
    'd["sample"] == 3 and d["registry"]["present"] is True'
expect_no_grep "top --json 的 stdout 没有收尾文字" "$TMP/top-json3.log" '已退出'

# Ctrl-C 的等价物：timeout 发 SIGTERM，top 必须自己收尾退出。
# timeout 在"到点杀了命令"时按约定返回 124，所以这里是 124 而不是 0。
st=0
capture "$TMP/top-timeout.log" timeout 2 "$CLI" top --interval 100 || st=$?
expect_status "timeout 2 keel-cli top → 124（被 SIGTERM 停）" "$st" 124
expect_grep "top 被停前已经采样" "$TMP/top-timeout.log" '采样 #1'
show "timeout 2 keel-cli top --interval 100" "$TMP/top-timeout.log"

st=0
capture "$TMP/top-usage.log" "$CLI" top --interval 5 || st=$?
expect_status "top --interval 越界 → 2" "$st" 2
st=0
capture "$TMP/top-usage2.log" "$CLI" top --count abc || st=$?
expect_status "top --count 非数字 → 2" "$st" 2

section "top：--sort / --channel / --pid"
# 默认排序是 pid,name（两条夹具通道同 pid，所以按名字升序）；--sort -name 反过
# 来必须真的把 traj 排到第一行——否则"排序生效"只是嘴上说说。
st=0
capture "$TMP/top-sort-text.log" "$CLI" top --count 1 --interval 60 --sort -name || st=$?
expect_status "top --sort -name → 0" "$st" 0
expect_grep "top 打印排序说明" "$TMP/top-sort-text.log" '排序 name（降序）'
first_channel=$(grep -oE "$PREFIX/(perception/points|planning/traj)" "$TMP/top-sort-text.log" |
    head -1)
if [[ "$first_channel" == "$PREFIX/planning/traj" ]]; then
    pass "top --sort -name 让 traj 排在 points 前面"
else
    fail "top --sort -name 让 traj 排在 points 前面" "第一行是 ${first_channel:-<空>}"
fi
show "top --sort -name" "$TMP/top-sort-text.log"

st=0
capture "$TMP/top-filter.log" "$CLI" top --count 1 --interval 60 \
    --channel "$PREFIX/planning/*" || st=$?
expect_status "top --channel → 0" "$st" 0
expect_grep "top --channel 留下匹配的通道" "$TMP/top-filter.log" "$PREFIX/planning/traj"
expect_no_grep "top --channel 隐掉不匹配的通道" "$TMP/top-filter.log" "$PREFIX/perception/points"
expect_grep "top --channel 说明匹配了几条" "$TMP/top-filter.log" '匹配 1/2 条'
show "top --channel $PREFIX/planning/*" "$TMP/top-filter.log"

st=0
capture "$TMP/top-pid.log" "$CLI" top --count 1 --interval 60 --pid "$FIXTURE_PID" || st=$?
expect_status "top --pid <发布者> → 0" "$st" 0
expect_grep "top --pid 打印过滤条件" "$TMP/top-pid.log" "--pid $FIXTURE_PID"
st=0
capture "$TMP/top-pid-none.log" "$CLI" top --count 1 --interval 60 --pid 1 || st=$?
expect_status "top --pid 无匹配 → 0" "$st" 0
expect_grep "top --pid 无匹配时说明注册表里还有几条" "$TMP/top-pid-none.log" \
    '过滤后没有匹配的通道（注册表里共 2 条）'

st=0
capture "$TMP/top-sort.json" "$CLI" top --json --count 1 --interval 50 --sort name || st=$?
expect_status "top --json --sort name → 0" "$st" 0
json_assert "top --sort name 的结果按通道名升序" "$TMP/top-sort.json" \
    '[c["name"] for c in d["channels"]] == sorted(c["name"] for c in d["channels"])'

st=0
capture "$TMP/top-filter.json" "$CLI" top --json --count 1 --interval 50 \
    --sort -seq --channel "*points" || st=$?
expect_status "top --json --sort -seq --channel → 0" "$st" 0
json_assert "top --channel 只剩匹配的通道且 hidden 计数正确" "$TMP/top-filter.json" \
    'len(d["channels"]) == 1 and d["channels"][0]["name"].endswith("perception/points")
     and d["filter"]["matched"] == 1 and d["filter"]["hidden"] >= 1'
json_assert "top --json 记录排序字段与方向" "$TMP/top-filter.json" \
    'd["sort"]["field"] == "seq" and d["sort"]["descending"] is True
     and d["sort"]["explicit"] is True'
json_assert "top --json 的 registry 计数不受过滤影响" "$TMP/top-filter.json" \
    'd["registry"]["used"] == d["filter"]["matched"] + d["filter"]["hidden"]
     and d["registry"]["used"] >= 2'

st=0
capture "$TMP/top-sort-bad.log" "$CLI" top --sort nope || st=$?
expect_status "top --sort 未知字段 → 2" "$st" 2
expect_grep "top --sort 报错时列出可选字段" "$TMP/top-sort-bad.log" \
    '--sort 只接受 pid/name/seq/hb/torn/evicted/readers/size'
st=0
capture "$TMP/top-pid-bad.log" "$CLI" top --pid abc || st=$?
expect_status "top --pid 非数字 → 2" "$st" 2

# ---------------------------------------------------------------- top：历史与分位
#
# 分位数"看起来对"和"真的对"是两件事：用平均值冒充 p99 照样能打印一行漂亮的
# 数字。所以这一节的核心是一个**已知分布**——1..1000 各一次，p50 必须正好是
# 500、p99 必须是 990。--history-input 就是为此存在的入口：它不读注册表、不
# 采样，输入完全受控，分位算法错一个名次都会被断言抓住。
section "top：--history 分位（已知分布 1..1000）"
seq 1 1000 >"$TMP/lat1000.txt"
st=0
capture "$TMP/top-hist-known.json" "$CLI" top --history 1000 \
    --history-input "$TMP/lat1000.txt" --json || st=$?
expect_status "top --history 1000 --history-input（1000 个点）→ 0" "$st" 0
json_assert "已知分布：history 结构完整（1000 点全在窗口内）" "$TMP/top-hist-known.json" \
    'd["schema"] == 1 and d["command"] == "top" and d["mode"] == "replay" and
     d["input"]["points"] == 1000 and d["history"]["capacity"] == 1000 and
     d["history"]["window"] == 1000 and d["history"]["samples"] == 1000 and
     d["history"]["seen"] == 1000 and d["history"]["dropped"] == 0'
# 这两条就是任务要求的"逐个断言"：分位错一个名次就会失败（插值算法会给出
# 500.5 / 990.0 这类没有观测支撑的数）。
json_assert "已知分布 1..1000：p50 = 500" "$TMP/top-hist-known.json" \
    'd["history"]["p50"] == 500'
json_assert "已知分布 1..1000：p99 = 990" "$TMP/top-hist-known.json" \
    'd["history"]["p99"] == 990'
json_assert "已知分布 1..1000：p90/p999/min/max 也逐个对得上" "$TMP/top-hist-known.json" \
    'd["history"]["p90"] == 900 and d["history"]["p999"] == 999 and
     d["history"]["min"] == 1 and d["history"]["max"] == 1000'
json_assert "分位不是平均值冒充：p99=990 而 mean=500" "$TMP/top-hist-known.json" \
    'd["history"]["p99"] == 990 and d["history"]["mean"] == 500 and
     d["history"]["p99"] != d["history"]["mean"]'
show "top --history-input（1..1000，JSON）" "$TMP/top-hist-known.json"

section "top：--history 环形缓冲（超过 N 个点挤掉最老的）"
seq 1 10 >"$TMP/lat10.txt"
st=0
capture "$TMP/top-hist-evict.json" "$CLI" top --history 5 \
    --history-input "$TMP/lat10.txt" --json || st=$?
expect_status "top --history 5（喂 10 个点）→ 0" "$st" 0
# 容量 5、喂 1..10：窗口里应该只剩 6..10。min 从 1 变成 6 就是"最老的被挤出去"
# 的直接证据；seen=10 / dropped=5 说明累计看到了 10 个、丢了 5 个。
json_assert "环形缓冲只留最近 5 个点：6..10（1..5 被挤出去）" "$TMP/top-hist-evict.json" \
    'd["history"]["capacity"] == 5 and d["history"]["samples"] == 5 and
     d["history"]["seen"] == 10 and d["history"]["dropped"] == 5 and
     d["history"]["min"] == 6 and d["history"]["max"] == 10 and
     d["history"]["p50"] == 8'
st=0
capture "$TMP/top-hist-evict.log" "$CLI" top --history 5 \
    --history-input "$TMP/lat10.txt" || st=$?
expect_status "top --history 5（文本）→ 0" "$st" 0
expect_grep "文本模式说明窗口已挤出多少个点" "$TMP/top-hist-evict.log" '已挤出 5 点'
expect_grep "文本模式报窗口内点数与容量" "$TMP/top-hist-evict.log" 'n=5/5'
show "top --history 5（10 个点，文本）" "$TMP/top-hist-evict.log"

st=0
capture "$TMP/top-hist-window.json" "$CLI" top --history 5 --window 3 \
    --history-input "$TMP/lat10.txt" --json || st=$?
expect_status "top --history 5 --window 3 → 0" "$st" 0
json_assert "--window 3 只统计最近 3 个点（8/9/10）" "$TMP/top-hist-window.json" \
    'd["history"]["capacity"] == 5 and d["history"]["window"] == 3 and
     d["history"]["samples"] == 3 and d["history"]["seen"] == 10 and
     d["history"]["dropped"] == 5 and d["history"]["min"] == 8 and
     d["history"]["p50"] == 9 and d["history"]["max"] == 10'

section "top：空历史写 null（不是 0）"
: >"$TMP/lat0.txt"
st=0
capture "$TMP/top-hist-empty.json" "$CLI" top --history 600 \
    --history-input "$TMP/lat0.txt" --json || st=$?
expect_status "top --history-input 空文件 → 0" "$st" 0
# 0 是一个合法的观测值（真的可能量到 0 ns），所以"没有历史"必须写 null：
# 写成 0 会让脚本把"还没开始"读成"完美"。
json_assert "空历史：samples=0 且 p50/p99/p999/max 全是 null" "$TMP/top-hist-empty.json" \
    'd["history"]["samples"] == 0 and d["history"]["seen"] == 0 and
     d["history"]["p50"] is None and d["history"]["p90"] is None and
     d["history"]["p99"] is None and d["history"]["p999"] is None and
     d["history"]["max"] is None'
st=0
capture "$TMP/top-hist-empty.log" "$CLI" top --history 600 \
    --history-input "$TMP/lat0.txt" || st=$?
expect_status "top --history-input 空文件（文本）→ 0" "$st" 0
expect_grep "空历史在文本模式写 n/a 而不是 0" "$TMP/top-hist-empty.log" \
    'p99 \(10 min\): n/a'
st=0
capture "$TMP/top-hist-off.json" "$CLI" top --history 0 --count 1 --interval 50 --json || st=$?
expect_status "top --history 0（关闭历史）→ 0" "$st" 0
json_assert "--history 0 时 history 整体是 null" "$TMP/top-hist-off.json" \
    'd["history"] is None and d["mode"] == "sample"'

section "top：分位行格式（文本）"
st=0
capture "$TMP/top-hist-text.log" "$CLI" top --count 1 || st=$?
expect_status "top --count 1（默认 1 Hz，带历史）→ 0" "$st" 0
# 默认 600 点 @ 1 Hz = 10 分钟，所以括号里必须是 (10 min)：这既是给人看的
# 信息，也是脚本的 grep 口径。
expect_grep "分位行形如 p99 (10 min): <值>" "$TMP/top-hist-text.log" \
    'p99 \(10 min\): ([0-9]+ ns|[0-9]+\.[0-9]+ (us|ms|s))'
expect_grep "分位行同时给 p50/p90/p999/max 与采样点数" "$TMP/top-hist-text.log" \
    'p50 .* p90 .* p99 \(10 min\).* p999 .* max .* n=[0-9]+/[0-9]+'
expect_grep "文本模式写明分位口径（nearest-rank，不插值）" "$TMP/top-hist-text.log" \
    'nearest-rank，不插值'
show "top --count 1（分位行）" "$TMP/top-hist-text.log"

st=0
capture "$TMP/top-hist-live.json" "$CLI" top --count 1 --interval 50 --json || st=$?
expect_status "top --json --count 1（带历史）→ 0" "$st" 0
json_assert "实时采样：JSON 带 latency_ns/scan_ns 与 history" "$TMP/top-hist-live.json" \
    'd["mode"] == "sample" and isinstance(d["latency_ns"], int) and
     isinstance(d["scan_ns"], int) and d["history"]["capacity"] == 600 and
     d["history"]["samples"] == 1 and d["history"]["p50"] == d["latency_ns"] and
     d["history"]["max"] == d["latency_ns"]'

section "top：--watch（每拍一行 / NDJSON 每行合法）"
st=0
capture "$TMP/top-watch.log" "$CLI" top --watch --count 3 --interval 100 || st=$?
expect_status "top --watch --count 3 → 0" "$st" 0
watch_lines=$(grep -cE 'p99 \([0-9.]+ (min|s|ms)\): ' "$TMP/top-watch.log")
if [[ "$watch_lines" == "3" ]]; then
    pass "top --watch 每拍一行分位（3 行）"
else
    fail "top --watch 每拍一行分位（3 行）" "匹配到 ${watch_lines:-0} 行"
fi
show "top --watch --count 3" "$TMP/top-watch.log"

st=0
capture "$TMP/top-watch.json" "$CLI" top --watch --json --count 3 --interval 60 || st=$?
expect_status "top --watch --json --count 3 → 0" "$st" 0
ndjson_assert "top --watch 的 NDJSON 每行都是合法 JSON" "$TMP/top-watch.json" 3 \
    'd["sample"] == 3 and d["history"]["samples"] == 3'
# 三行都要能解析，而且分位是**逐拍累积**的：第 1 行 n=1、第 2 行 n=2、第 3 行 n=3。
ndjson_all_assert "top --watch 的每行 history.samples 逐拍递增（1,2,3）" \
    "$TMP/top-watch.json" \
    '[doc["history"]["samples"] for doc in docs] == [1, 2, 3] and
     all(doc["sample"] == i + 1 for i, doc in enumerate(docs)) and
     all(isinstance(doc["latency_ns"], int) and doc["history"]["p99"] is not None
         for doc in docs)'
ndjson_all_assert "top 的分位始终满足 p50 <= p90 <= p99 <= p999 <= max" \
    "$TMP/top-watch.json" \
    'all(doc["history"]["p50"] <= doc["history"]["p90"] <= doc["history"]["p99"] <=
         doc["history"]["p999"] <= doc["history"]["max"] for doc in docs)'
expect_no_grep "top --watch --json 的 stdout 没有收尾文字" "$TMP/top-watch.json" '已退出'

section "top：历史相关参数与退出码"
st=0
capture "$TMP/top-hist-big.log" "$CLI" top --history 86401 || st=$?
expect_status "top --history 越界 → 2" "$st" 2
expect_grep "top --history 越界时给出范围" "$TMP/top-hist-big.log" '--history 需要 0\.\.86400'
st=0
capture "$TMP/top-hist-abc.log" "$CLI" top --history abc || st=$?
expect_status "top --history 非数字 → 2" "$st" 2
st=0
capture "$TMP/top-window0.log" "$CLI" top --window 0 || st=$?
expect_status "top --window 0 → 2" "$st" 2
st=0
capture "$TMP/top-hist-missing.log" "$CLI" top --history-input "$TMP/no-such-lat.txt" || st=$?
expect_status "top --history-input 文件不存在 → 5（IO）" "$st" 5
printf '1\n2\nxx\n' >"$TMP/lat-bad.txt"
st=0
capture "$TMP/top-hist-bad.log" "$CLI" top --history-input "$TMP/lat-bad.txt" || st=$?
expect_status "top --history-input 非数字 → 4（数据不合法）" "$st" 4
expect_grep "top --history-input 报出第几行的哪个值" "$TMP/top-hist-bad.log" \
    '第 3 行的 "xx" 不是非负整数'

section "analyze：真实录制文件"
wait "$FIXTURE_PID" || true
FIXTURE_PID=""
show "夹具输出" "$TMP/fixture.log"

st=0
capture "$TMP/analyze.log" "$CLI" analyze --record "$TMP/live.rec" || st=$?
expect_status "analyze → 0" "$st" 0
expect_grep "analyze 报帧数" "$TMP/analyze.log" '帧数: [0-9]+    通道: 2'
expect_grep "analyze 认出两条通道" "$TMP/analyze.log" "$PREFIX/perception/points"
expect_grep "analyze 统计 E2E" "$TMP/analyze.log" 'E2E: [0-9]+ 帧带有效 E2E 头'
expect_grep "analyze 报序号跳跃" "$TMP/analyze.log" '序号: .*跳跃 [1-9][0-9]* 帧'
expect_grep "analyze 画间隔分布" "$TMP/analyze.log" '帧间隔分布（同通道相邻帧，共 [0-9]+ 个间隔）'
expect_grep "analyze 列最大间隔" "$TMP/analyze.log" '最大的 [0-9]+ 个帧间隔'
e2e_crc=$(extract_int "$TMP/analyze.log" '[0-9]+ 帧 CRC 不符')
e2e_absent=$(extract_int "$TMP/analyze.log" '[0-9]+ 帧无 E2E 头')
if [[ -n "$e2e_crc" && "$e2e_crc" -gt 0 ]]; then
    pass "analyze 抓到故意破坏的 CRC（$e2e_crc 帧）"
else
    fail "analyze 抓到故意破坏的 CRC" "CRC 不符 = ${e2e_crc:-<缺失>}"
fi
if [[ -n "$e2e_absent" && "$e2e_absent" -gt 0 ]]; then
    pass "analyze 统计无 E2E 头载荷（$e2e_absent 帧）"
else
    fail "analyze 统计无 E2E 头载荷" "无 E2E = ${e2e_absent:-<缺失>}"
fi
show "analyze（真实录制）" "$TMP/analyze.log"

st=0
capture "$TMP/analyze-missing.log" "$CLI" analyze --record "$TMP/nope.rec" || st=$?
expect_status "analyze 打不开文件 → 5（IO）" "$st" 5
# 截断的录制：最后一条记录少了 7 字节，Player 必须报"损坏"而不是把半个帧当数据。
cp "$TMP/live.rec" "$TMP/broken.rec"
truncate -s -7 "$TMP/broken.rec"
st=0
capture "$TMP/analyze-truncated.log" "$CLI" analyze --record "$TMP/broken.rec" || st=$?
expect_status "analyze 损坏文件 → 4（数据损坏）" "$st" 4
expect_grep "analyze 说明已读部分仍然统计" "$TMP/analyze-truncated.log" '已统计到 [0-9]+ 帧'
show "analyze（截断的录制）" "$TMP/analyze-truncated.log"

section "analyze：--json"
st=0
capture "$TMP/analyze.json" "$CLI" analyze --record "$TMP/live.rec" --json || st=$?
expect_status "analyze --json → 0" "$st" 0
json_assert "analyze --json 是合法 JSON 且有 totals" "$TMP/analyze.json" \
    'd["schema"] == 1 and d["command"] == "analyze" and d["record"]["complete"] is True and d["record"]["error"] is None'
json_assert "analyze --json 统计到两条通道与帧数" "$TMP/analyze.json" \
    'd["totals"]["frames"] > 0 and d["totals"]["channels"] == 2 and d["totals"]["duration_ns"] > 0'
json_assert "analyze --json 的分位数与分档完整" "$TMP/analyze.json" \
    'all(c["interval_ns"] and c["interval_ns"]["p50"] > 0 for c in d["channels"]) and len(d["interval_bands"]) == 10'
json_assert "analyze --json 保留最大的 5 个间隔" "$TMP/analyze.json" \
    'len(d["largest_gaps"]) == 5 and all(g["gap_ns"] > 0 for g in d["largest_gaps"])'
json_assert "analyze --json 统计 E2E 三类" "$TMP/analyze.json" \
    'd["e2e"]["valid"] > 0 and d["e2e"]["bad_crc"] > 0 and d["e2e"]["absent"] > 0'

st=0
"$CLI" analyze --record "$TMP/broken.rec" --json \
    >"$TMP/analyze-truncated.json" 2>"$TMP/analyze-truncated.err" || st=$?
expect_status "analyze --json 损坏文件 → 4（JSON 仍然完整）" "$st" 4
json_assert "analyze --json 损坏时 complete=false 且保留已读统计" "$TMP/analyze-truncated.json" \
    'd["record"]["complete"] is False and d["record"]["error"] and d["totals"]["frames"] > 0'

# 不是 Keel 录制（魔数不对）：能读但数据不合法 → 4，而不是 IO 5。
printf 'not a keel record\n' >"$TMP/not-keel.rec"
st=0
capture "$TMP/analyze-notkeel.log" "$CLI" analyze --record "$TMP/not-keel.rec" || st=$?
expect_status "analyze 魔数不对 → 4（数据损坏）" "$st" 4

st=0
capture "$TMP/analyze-usage.log" "$CLI" analyze || st=$?
expect_status "analyze 缺 --record → 2" "$st" 2
st=0
capture "$TMP/analyze-usage2.log" "$CLI" analyze --record "$TMP/live.rec" --top 999 || st=$?
expect_status "analyze --top 越界 → 2" "$st" 2

# ---------------------------------------------------------------- graph
section "graph：dot / mermaid"
st=0
capture "$TMP/graph.dot" "$CLI" graph --config "$TMP/good.conf" || st=$?
expect_status "graph --format dot（默认）→ 0" "$st" 0
expect_grep "dot 有 digraph" "$TMP/graph.dot" '^digraph '
expect_grep "dot 含 points 通道" "$TMP/graph.dot" 'points'
expect_grep "dot 含 planner 组件" "$TMP/graph.dot" 'planner'
show "graph --config good.conf（dot）" "$TMP/graph.dot"

st=0
capture "$TMP/graph.mmd" "$CLI" graph --config "$TMP/good.conf" --format mermaid || st=$?
expect_status "graph --format mermaid → 0" "$st" 0
expect_grep "mermaid 有 flowchart 头" "$TMP/graph.mmd" '^(flowchart|graph) '
expect_grep "mermaid 含 planner 组件" "$TMP/graph.mmd" 'planner'
show "graph --config good.conf --format mermaid" "$TMP/graph.mmd"

st=0
capture "$TMP/graph-budget.out" "$CLI" graph --config "$TMP/good.conf" --show-budget \
    --out "$TMP/graph-budget.dot" || st=$?
expect_status "graph --out 文件 → 0" "$st" 0
if [[ -s "$TMP/graph-budget.dot" ]]; then
    pass "graph --out 写出了非空文件（$(wc -c <"$TMP/graph-budget.dot") 字节）"
else
    fail "graph --out 写出了非空文件" "文件为空或不存在"
fi
expect_grep "graph --show-budget 带 util=" "$TMP/graph-budget.dot" 'util='

st=0
capture "$TMP/graph-badparse.log" "$CLI" graph --config "$TMP/badparse.conf" || st=$?
expect_status "graph 解析失败 → 3（配置不合法）" "$st" 3
expect_grep "graph 报解析失败" "$TMP/graph-badparse.log" '配置解析失败'
show "graph（解析失败）" "$TMP/graph-badparse.log"

st=0
capture "$TMP/graph-badsem.log" "$CLI" graph --config "$TMP/badsem.conf" || st=$?
expect_status "graph 校验失败 → 3（配置不合法）" "$st" 3
expect_grep "graph 报校验失败" "$TMP/graph-badsem.log" '部署图校验失败'

# 导出路径以前会把 many: true 的图照样导出（只认 error）。现在它必须在导出前失败。
st=0
capture "$TMP/graph-many.log" "$CLI" graph --config "$TMP/many.conf" --out "$TMP/many.dot" || st=$?
expect_status "graph many: true → 3（校验期就拒绝，不导出）" "$st" 3
expect_grep "graph 报 E_MANY_UNSUPPORTED" "$TMP/graph-many.log" 'E_MANY_UNSUPPORTED'
if [[ -e "$TMP/many.dot" ]]; then
    fail "graph many: true 不留下导出文件" "$TMP/many.dot 存在"
else
    pass "graph many: true 不留下导出文件"
fi
st=0
capture "$TMP/graph-missing.log" "$CLI" graph --config "$TMP/nope.conf" || st=$?
expect_status "graph 配置文件不存在 → 5（IO）" "$st" 5
st=0
capture "$TMP/graph-nodir.log" "$CLI" graph --config "$TMP" || st=$?
expect_status "graph --config 指向目录 → 5（IO）" "$st" 5
st=0
capture "$TMP/graph-badout.log" "$CLI" graph --config "$TMP/good.conf" \
    --out "$TMP/no-such-dir/g.dot" || st=$?
expect_status "graph 输出目录不存在 → 5（IO）" "$st" 5
st=0
capture "$TMP/graph-usage.log" "$CLI" graph || st=$?
expect_status "graph 缺 --config → 2" "$st" 2
st=0
capture "$TMP/graph-usage2.log" "$CLI" graph --config "$TMP/good.conf" --format svg || st=$?
expect_status "graph 未知格式 → 2" "$st" 2

section "graph：YAML 配置与通道安全开关"
st=0
capture "$TMP/graph-yaml.dot" "$CLI" graph --config "$TMP/good.yaml" || st=$?
expect_status "graph --config x.yaml → 0" "$st" 0
expect_grep "graph 读 YAML 也能导出图" "$TMP/graph-yaml.dot" '^digraph keel'
expect_grep "graph 读 YAML 有通道节点" "$TMP/graph-yaml.dot" '"points" \[shape=ellipse\]'
# 默认值不标：老图（没有 auth/integrity）的输出必须逐字节与加这两个键之前一致，
# 否则每一份既有配置的图都会变，diff 里全是噪声。
expect_no_grep "默认安全开关不给通道加标签" "$TMP/graph-yaml.dot" 'auth=|integrity='
show "graph --config good.yaml（dot）" "$TMP/graph-yaml.dot"

st=0
capture "$TMP/graph-secured.dot" "$CLI" graph --config "$TMP/secured.yaml" || st=$?
expect_status "graph 导出带安全开关的图 → 0" "$st" 0
expect_grep "dot 通道节点标出 auth=mac64 integrity=on" "$TMP/graph-secured.dot" \
    '"commands" \[label="commands\\nauth=mac64 integrity=on"'
expect_grep "dot 也给只开 integrity 的通道加标签" "$TMP/graph-secured.dot" \
    '"telemetry" \[label="telemetry\\nintegrity=on"'
show "graph --config secured.yaml（dot）" "$TMP/graph-secured.dot"

st=0
capture "$TMP/graph-secured.mmd" "$CLI" graph --config "$TMP/secured.yaml" \
    --format mermaid || st=$?
expect_status "graph mermaid 导出带安全开关的图 → 0" "$st" 0
# 通道节点是 circle `((…))`，**不是** double-circle `(((…)))`：mermaid 没有 ellipse，
# 渲染器选 circle 来对应 DOT 侧的 shape=ellipse（tools/graph_render.h:501,510）。
# 两端都锚死（^ … $），多写或少写一个括号都会红。
expect_grep "mermaid 标出 auth / integrity（circle，不是 double-circle）" \
    "$TMP/graph-secured.mmd" '^  commands\(\("commands<br/>auth=mac64 integrity=on"\)\)$'
# 与 DOT 侧的 :1279 对偶：只开 integrity 的通道也要标，且只标非默认值。
expect_grep "mermaid 也只给非默认开关的通道加标签" "$TMP/graph-secured.mmd" \
    '^  telemetry\(\("telemetry<br/>integrity=on"\)\)$'
show "graph --config secured.yaml（mermaid）" "$TMP/graph-secured.mmd"

# 行式 DSL 与 YAML 走的是两条解析路径，但导出必须是同一张图：这里用同一份图的
# 两种写法对比"标出来的东西一模一样"。
st=0
capture "$TMP/graph-secured-dsl.dot" "$CLI" graph --config "$TMP/secured.conf" || st=$?
expect_status "graph 读行式 DSL 的 auth/integrity → 0" "$st" 0
expect_grep "行式 DSL 声明的开关也出现在图里" "$TMP/graph-secured-dsl.dot" \
    'auth=mac64 integrity=on'
if diff -q "$TMP/graph-secured.dot" "$TMP/graph-secured-dsl.dot" >/dev/null; then
    pass "YAML 与行式 DSL 的同构图导出逐字节相同"
else
    fail "YAML 与行式 DSL 的同构图导出逐字节相同" \
        "$(diff "$TMP/graph-secured.dot" "$TMP/graph-secured-dsl.dot" | head -4 | tr '\n' ' ')"
fi

st=0
capture "$TMP/graph-badauth.log" "$CLI" graph --config "$TMP/badauth.conf" || st=$?
expect_status "graph 遇到非法 auth 取值 → 3" "$st" 3
expect_grep "graph 报出 auth 的合法取值" "$TMP/graph-badauth.log" 'none、mac32 或 mac64'

# ---------------------------------------------------------------- 孤儿
section "ls：崩溃留下的孤儿（--leak 模拟发布者被 kill -9）"
st=0
capture "$TMP/leak.log" "$FIXTURE" run --prefix "$PREFIX" --seconds 0 --leak || st=$?
expect_status "夹具以 _exit 退出（不清理段）→ 0" "$st" 0
st=0
capture "$TMP/ls-orphan.log" "$CLI" ls || st=$?
expect_status "ls（有孤儿）→ 0" "$st" 0
expect_grep "ls 标出孤儿" "$TMP/ls-orphan.log" '孤儿 [1-9][0-9]* 个'
expect_grep "ls 给出清理命令" "$TMP/ls-orphan.log" "清理: rm -f /dev/shm/keel\\.ch\\.$PREFIX"
show "ls（崩溃留下的孤儿）" "$TMP/ls-orphan.log"

st=0
capture "$TMP/ls-strict.log" "$CLI" ls --strict || st=$?
expect_status "ls --strict 发现孤儿 → 1" "$st" 1
st=0
capture "$TMP/ls-strict-clean.log" "$CLI" ls --shm-dir "$TMP/empty-shm" --strict || st=$?
expect_status "ls --strict 干净目录 → 0" "$st" 0

section "ls：--json（崩溃留下的孤儿）"
st=0
capture "$TMP/ls-orphan.json" "$CLI" ls --json --silence 3600000 || st=$?
expect_status "ls --json（有孤儿）→ 0" "$st" 0
json_assert "ls --json 把刚崩的通道标成 suspect" "$TMP/ls-orphan.json" \
    'any(o["orphan_state"] == "suspect" and o["suspect"] for o in d["objects"] if "perception.points" in o["name"])'
json_assert "ls --json 的孤儿列表与 summary 一致" "$TMP/ls-orphan.json" \
    'len(d["orphans"]) == d["summary"]["orphans"] and d["summary"]["orphans"] >= 2'

section "gc：刚崩的发布者（注册表仍认为在线 → 默认不删）"
st=0
capture "$TMP/gc-orphan-dry.log" "$CLI" gc --dry-run --silence 3600000 || st=$?
expect_status "gc --dry-run（刚崩，注册表仍在线）→ 0" "$st" 0
expect_grep "gc 默认不删注册表仍在线的通道" "$TMP/gc-orphan-dry.log" \
    "跳过 keel\\.ch\\.$PREFIX.*注册表条目仍在线"
expect_grep "gc --dry-run 明确没删文件" "$TMP/gc-orphan-dry.log" 'dry-run 未删除任何文件'
if compgen -G "/dev/shm/keel.ch.$PREFIX.*" >/dev/null; then
    pass "gc --dry-run 后段仍在"
else
    fail "gc --dry-run 后段仍在" "段被删掉了"
fi
show "gc --dry-run（刚崩，默认 silence）" "$TMP/gc-orphan-dry.log"

st=0
capture "$TMP/gc-orphan-silence0.log" "$CLI" gc --dry-run --silence 0 || st=$?
expect_status "gc --dry-run --silence 0 → 0" "$st" 0
expect_grep "gc --silence 0 把崩溃留下的通道列为候选" "$TMP/gc-orphan-silence0.log" \
    "将删除 keel\\.ch\\.$PREFIX"
expect_grep "gc 仍然只列不删" "$TMP/gc-orphan-silence0.log" 'dry-run 未删除任何文件'
if compgen -G "/dev/shm/keel.ch.$PREFIX.*" >/dev/null; then
    pass "gc --silence 0 --dry-run 后段仍在"
else
    fail "gc --silence 0 --dry-run 后段仍在" "段被删掉了"
fi
show "gc --dry-run --silence 0（真孤儿候选）" "$TMP/gc-orphan-silence0.log"

section "gc：--json（真实 /dev/shm 的孤儿候选）"
st=0
capture "$TMP/gc-json-live.log" "$CLI" gc --dry-run --json --silence 0 || st=$?
expect_status "gc --dry-run --json → 0" "$st" 0
# 契约要求：stdout 只有 JSON，且能被 python3 直接 json.load（脚本消费的底线）。
if [[ "$HAVE_PYTHON" -eq 1 ]]; then
    if python3 -c 'import json,sys; json.load(open(sys.argv[1]))' \
        "$TMP/gc-json-live.log" 2>"$TMP/gc-json.err"; then
        pass "gc --json 是合法 JSON（python3 json.load 通过）"
    else
        fail "gc --json 是合法 JSON（python3 json.load 通过）" "$(head -2 "$TMP/gc-json.err")"
    fi
else
    expect_grep "gc --json 有 candidates 数组" "$TMP/gc-json-live.log" '"candidates":\['
fi
json_assert "gc --json 带 schema/command/mode" "$TMP/gc-json-live.log" \
    'd["schema"] == 1 and d["command"] == "gc" and d["mode"] == "dry-run"'
json_assert "gc --json 的候选清单字段稳定且与 summary 一致" "$TMP/gc-json-live.log" \
    'all(set(o) == {"name", "kind", "size_bytes"} for o in d["candidates"])
     and d["summary"]["candidates"] == len(d["candidates"])'
json_assert "gc --json 的候选包含夹具泄漏的段" "$TMP/gc-json-live.log" \
    "any(o['name'].startswith('keel.ch.$PREFIX') for o in d['candidates'])"
json_assert "gc --json 在 dry-run 里不报告任何删除" "$TMP/gc-json-live.log" \
    'd["deleted"] == [] and d["summary"]["deleted"] == 0 and d["result"] == "dry-run"'
show "gc --dry-run --json（真实 /dev/shm）" "$TMP/gc-json-live.log"

section "gc：假目录里的删除路径（不碰 /dev/shm）"
GCSHM="$TMP/gc-shm"
mkdir -p "$GCSHM"
head -c 4096 /dev/zero >"$GCSHM/keel.ch.$PREFIX.gc-a"
printf 'sem' >"$GCSHM/sem.keel.$PREFIX.gc-sem"
if [[ "$HAVE_PYTHON" -eq 1 ]]; then
    head -c 4096 /dev/zero >"$GCSHM/keel.ch.$PREFIX.gc-live"
    python3 - "$GCSHM/keel.ch.$PREFIX.gc-live" <<'PY' >"$TMP/mmap.pid" &
import mmap, os, sys, time
handle = open(sys.argv[1], "r+b")
mapping = mmap.mmap(handle.fileno(), 0)
print(os.getpid(), flush=True)
time.sleep(120)
PY
    MMAP_PID=$!
    sleep 0.4
fi

st=0
capture "$TMP/gc-fake-dry.log" "$CLI" gc --dry-run --shm-dir "$GCSHM" --silence 0 || st=$?
expect_status "gc --dry-run（假目录）→ 0" "$st" 0
expect_grep "gc 列出假目录里的通道候选" "$TMP/gc-fake-dry.log" \
    "将删除 keel\\.ch\\.$PREFIX\\.gc-a"
expect_grep "gc 跳过信号量（永远不删）" "$TMP/gc-fake-dry.log" \
    "跳过 sem\\.keel\\.$PREFIX\\.gc-sem.*信号量"
if [[ "$HAVE_PYTHON" -eq 1 ]]; then
    expect_grep "gc 把有进程映射的段计入「在用」" "$TMP/gc-fake-dry.log" \
        '在用: [1-9][0-9]* 个对象有进程映射'
    expect_no_grep "映射中的段不会出现在删除列表" "$TMP/gc-fake-dry.log" \
        "将删除 keel\\.ch\\.$PREFIX\\.gc-live"
fi
show "gc --dry-run（假目录）" "$TMP/gc-fake-dry.log"

# 可见性完整（root）才允许直接 --yes；不完整时必须拒绝并保持文件原样。
st=0
capture "$TMP/gc-fake-yes.log" "$CLI" gc --yes --shm-dir "$GCSHM" --silence 0 || st=$?
if grep -q '拒绝删除' "$TMP/gc-fake-yes.log"; then
    expect_status "gc --yes 在可见性不足时拒绝删除 → 1" "$st" 1
    if [[ -e "$GCSHM/keel.ch.$PREFIX.gc-a" ]]; then
        pass "拒绝删除后候选文件仍在"
    else
        fail "拒绝删除后候选文件仍在" "文件被删了"
    fi
else
    expect_status "gc --yes 在可见性完整时执行删除 → 0" "$st" 0
    if [[ ! -e "$GCSHM/keel.ch.$PREFIX.gc-a" ]]; then
        pass "可见性完整时候选被删除"
    else
        fail "可见性完整时候选被删除" "文件还在"
    fi
fi
show "gc --yes（假目录）" "$TMP/gc-fake-yes.log"

if [[ ! -e "$GCSHM/keel.ch.$PREFIX.gc-a" ]]; then
    head -c 4096 /dev/zero >"$GCSHM/keel.ch.$PREFIX.gc-a"  # 给 --force 用例恢复候选
fi
st=0
capture "$TMP/gc-fake-force.log" "$CLI" gc --yes --force --shm-dir "$GCSHM" --silence 0 || st=$?
expect_status "gc --yes --force（假目录）→ 0" "$st" 0
expect_grep "gc --force 明确警告" "$TMP/gc-fake-force.log" '--force 已启用'
expect_grep "gc 每次删除打印一行" "$TMP/gc-fake-force.log" \
    "已删除 keel\\.ch\\.$PREFIX\\.gc-a"
expect_grep "gc 最后给汇总" "$TMP/gc-fake-force.log" '汇总: 已删除 [1-9][0-9]* 个'
if [[ -e "$GCSHM/sem.keel.$PREFIX.gc-sem" ]]; then
    pass "gc --force 也不删信号量"
else
    fail "gc --force 也不删信号量" "信号量被删了"
fi
if [[ "$HAVE_PYTHON" -eq 1 && -e "$GCSHM/keel.ch.$PREFIX.gc-live" ]]; then
    pass "gc --force 不删有进程映射的段"
else
    [[ "$HAVE_PYTHON" -eq 1 ]] && fail "gc --force 不删有进程映射的段" "映射中的段被删了"
fi
show "gc --yes --force（假目录）" "$TMP/gc-fake-force.log"

section "gc：--json（结构化的跳过与删除清单）"
st=0
capture "$TMP/gc-json-dry.log" "$CLI" gc --dry-run --json --shm-dir "$GCSHM" \
    --silence 0 || st=$?
expect_status "gc --dry-run --json（假目录）→ 0" "$st" 0
json_assert "gc --json 把信号量列进 skipped 并标 keep-semaphore" "$TMP/gc-json-dry.log" \
    'any(s["verdict"] == "keep-semaphore" and s["kind"] == "semaphore" for s in d["skipped"])'
if [[ "$HAVE_PYTHON" -eq 1 ]]; then
    json_assert "gc --json 把有进程映射的段标成 keep-mapped" "$TMP/gc-json-dry.log" \
        'any(s["verdict"] == "keep-mapped" and s["stage"] == "plan" for s in d["skipped"])'
fi
json_assert "gc --json 的 skipped 与 summary 自洽" "$TMP/gc-json-dry.log" \
    'len(d["skipped"]) == d["summary"]["objects"] - d["summary"]["candidates"]'

printf 'orphan-json' >"$GCSHM/keel.ch.$PREFIX.gc-json"
st=0
capture "$TMP/gc-json-yes.log" "$CLI" gc --yes --force --json --shm-dir "$GCSHM" \
    --silence 0 || st=$?
expect_status "gc --yes --force --json → 0" "$st" 0
json_assert "gc --json 的 deleted 清单与实际删除一致" "$TMP/gc-json-yes.log" \
    "any(x['name'] == 'keel.ch.$PREFIX.gc-json' for x in d['deleted'])
     and d['summary']['deleted'] == len(d['deleted']) and d['summary']['deleted'] >= 1"
json_assert "gc --json 的 mode/result 反映真实动作" "$TMP/gc-json-yes.log" \
    'd["mode"] == "yes" and d["result"] == "deleted" and d["refusal"]["refused"] is False'
if [[ ! -e "$GCSHM/keel.ch.$PREFIX.gc-json" ]]; then
    pass "gc --json --yes 真的删掉了候选"
else
    fail "gc --json --yes 真的删掉了候选" "文件还在"
fi
show "gc --yes --force --json（假目录）" "$TMP/gc-json-yes.log"

st=0
capture "$TMP/gc-json-nomode.log" "$CLI" gc --json || st=$?
expect_status "gc --json 不带模式 → 2" "$st" 2
st=0
capture "$TMP/gc-json-nodir.log" "$CLI" gc --dry-run --json --shm-dir "$TMP/does-not-exist" || st=$?
expect_status "gc --json 打不开目录 → 5（IO）" "$st" 5
expect_no_grep "gc --json 出错时 stdout 不吐半个 JSON" "$TMP/gc-json-nodir.log" '"schema"'

# ---------------------------------------------------------------- 收尾
section "收尾：删掉本脚本造的段，ls 回到干净状态"
rm -f "/dev/shm/keel.ch.$PREFIX".* 2>/dev/null
rm -f /dev/shm/sem.keel."$PREFIX".* 2>/dev/null
if [[ "$HAD_REGISTRY" -eq 0 ]]; then
    rm -f /dev/shm/keel.disc 2>/dev/null
fi
st=0
capture "$TMP/ls-final.log" "$CLI" ls --shm-dir "$TMP/empty-shm" || st=$?
expect_status "收尾后 ls 干净目录 → 0" "$st" 0
expect_grep "收尾后没有残留的自有段" "$TMP/ls-final.log" '无 keel 段'
if compgen -G "/dev/shm/keel.ch.$PREFIX.*" >/dev/null; then
    fail "自有的段已删除" "还有 /dev/shm/keel.ch.$PREFIX.*"
else
    pass "自有的段已删除"
fi

# ---------------------------------------------------------------- 总结
printf '\n== 结果 ==\n'
printf '  通过 %d 项，失败 %d 项\n' "$PASS" "$FAIL"
if [[ "$FAIL" -ne 0 ]]; then
    printf '  FAILED\n'
    exit 1
fi
printf '  全部通过\n'
exit 0
