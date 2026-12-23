#!/usr/bin/env bash
# start.sh -- launch the 72 h soak on RK3588 and fully detach it from the ssh session.
#
# usage: start.sh [minutes] [readers] [tag]
#        start.sh --watch-only          (re)start just the 5 min sampler for a live soak
#
#   default: 4320 min (72 h), 4 readers, tag soak72
#
# Layout (absolute paths only: the remote login shell hijacks `cd`):
#   /tmp/keel-s72b/build/soak_test   binary (built by the caller)
#   /tmp/keel-s72b/soak72/           this dir: scripts + logs + csv + pid files
#
# Detach chain:  ssh -> setsid(1) -> new session + nohup bash -> wrapper -> nohup soak_test
# The wrapper exists only to keep the exit status of soak_test after it dies (a plain
# backgrounded process is reparented to init and its status is lost). It waits, then
# appends "exit=<code>" to soak72.exit, which is what a post-mortem needs.
#
# soak_test uses printf to stdout, which is block-buffered (4 KB) when redirected to a
# file: without help the progress lines appear in ~6 min bursts and a crash loses the
# last chunk. stdbuf -oL forces line buffering, so every 10 s sample is on disk (this
# changes only libc buffering, never the measured code path).
set -u

watch_only=0
case ${1:-} in
    --watch-only) watch_only=1; shift ;;
esac

minutes=${1:-4320}
readers=${2:-4}
tag=${3:-soak72}

src=/tmp/keel-s72b
bin=$src/build/soak_test
run=$src/soak72

pidfile=$run/$tag.pid
log=$run/$tag.log
exitfile=$run/$tag.exit
pre=$run/$tag.pre.txt
startfile=$run/$tag.start
cmdlinefile=$run/$tag.cmdline
shmfile=$run/$tag.shm
watchlog=$run/watch.log
watchpid=$run/watch.pid
csv=$run/$tag.csv

say() { printf '%s\n' "$*"; }
die() { printf 'start.sh: %s\n' "$*" >&2; exit 1; }

# Launch (or relaunch) just the sampler, detached. Used by the normal path and by
# --watch-only; the sampler itself re-reads the start epoch from soak72.start, so a
# restart does not reset the elapsed clock and appends to the same csv.
start_watcher() {
    local wpid pid=$1
    : >> "$watchlog"
    setsid nohup bash "$run/watch.sh" "$pid" 300 262800 </dev/null >>"$watchlog" 2>&1 &
    wpid=$!
    disown 2>/dev/null || true
    printf '%s\n' "$wpid" > "$watchpid"
    say "watcher pid=$wpid -> $watchlog"
}

# ---------------------------------------------------------------- preconditions
mkdir -p "$run" || die "cannot create $run"

if [ "$watch_only" = 1 ]; then
    pid=$(cat "$pidfile" 2>/dev/null || true)
    [ -n "${pid:-}" ] || die "no pid in $pidfile -- the soak was never started here"
    [ -d "/proc/$pid" ] || die "soak pid $pid is not running; nothing to watch"
    if [ -f "$watchpid" ]; then
        oldw=$(cat "$watchpid" 2>/dev/null || true)
        if [ -n "${oldw:-}" ] && [ -d "/proc/$oldw" ] && grep -q 'watch\.sh' "/proc/$oldw/cmdline" 2>/dev/null; then
            kill "$oldw" 2>/dev/null && say "stopped previous watcher pid=$oldw"
            sleep 1
        fi
    fi
    start_watcher "$pid"
    sleep 2
    say '--- first watcher output ---'
    tail -3 "$watchlog" 2>/dev/null || true
    exit 0
fi

[ -x "$bin" ] || die "missing/not executable: $bin (build it first)"

if [ -f "$pidfile" ]; then
    old=$(cat "$pidfile" 2>/dev/null || true)
    if [ -n "${old:-}" ] && [ -d "/proc/$old" ]; then
        die "already running: pid $old -- stop it first (bash $run/report.sh)"
    fi
fi
if [ -f "$watchpid" ]; then
    oldw=$(cat "$watchpid" 2>/dev/null || true)
    if [ -n "${oldw:-}" ] && [ -d "/proc/$oldw" ]; then
        die "watcher already running: pid $oldw (kill it before restarting: kill $oldw)"
    fi
fi

# ---------------------------------------------------------------- baseline snapshot
# Everything a later "what changed?" question needs, taken *before* the first frame.
{
    printf '# soak72 baseline  %s (epoch %s)\n' "$(date -Is)" "$(date +%s)"
    printf '# tag=%s minutes=%s readers=%s\n' "$tag" "$minutes" "$readers"
    printf '# binary=%s\n' "$bin"
    ls -l --time-style=full-iso "$bin" 2>/dev/null
    printf '# binary sha256: '
    sha256sum "$bin" 2>/dev/null || echo 'n/a'

    printf '\n## identity\n'
    uname -a
    printf 'hostname=%s\n' "$(hostname)"
    printf 'bash=%s\n' "$(bash --version | head -1)"
    printf 'boot_id=%s\n' "$(cat /proc/sys/kernel/random/boot_id 2>/dev/null)"
    printf 'uptime: %s\n' "$(cat /proc/uptime)"
    printf 'dmesg_restrict=%s\n' "$(cat /proc/sys/kernel/dmesg_restrict 2>/dev/null)"

    printf '\n## load / mem\n'
    cat /proc/loadavg
    free -m
    printf '\n'

    printf '## cpufreq topology\n'
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        printf '%s cpus=%s gov=%s min=%s max=%s cur=%s\n' \
            "$p" "$(cat "$p/affected_cpus" 2>/dev/null)" \
            "$(cat "$p/scaling_governor" 2>/dev/null)" \
            "$(cat "$p/scaling_min_freq" 2>/dev/null)" \
            "$(cat "$p/scaling_max_freq" 2>/dev/null)" \
            "$(cat "$p/scaling_cur_freq" 2>/dev/null)"
    done

    printf '\n## frequency residency (count in 10 ms ticks) -- keep for the 72 h diff\n'
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        for f in "$p"/stats/time_in_state; do
            [ -r "$f" ] || continue
            printf -- '-- %s\n' "$f"
            cat "$f"
        done
    done

    printf '\n## thermal zones\n'
    for z in /sys/class/thermal/thermal_zone*; do
        printf '%s type=%s temp=%s\n' "$z" "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
        for t in "$z"/trip_point_*_temp; do
            [ -r "$t" ] || continue
            printf '    %s=%s\n' "$(basename "$t")" "$(cat "$t" 2>/dev/null)"
        done
    done

    printf '\n## cooling devices\n'
    for c in /sys/class/thermal/cooling_device*; do
        printf '%s type=%s max_state=%s cur_state=%s\n' "$c" \
            "$(cat "$c/type" 2>/dev/null)" "$(cat "$c/max_state" 2>/dev/null)" \
            "$(cat "$c/cur_state" 2>/dev/null)"
    done

    printf '\n## /dev/shm (machine-wide; other agents may have segments here)\n'
    ls -la /dev/shm 2>/dev/null

    printf '\n## processes: top 15 by %%cpu (qcar_* robot processes are NOT ours -- do not kill)\n'
    ps -eo pid,ppid,pcpu,pmem,etime,comm --sort=-pcpu 2>/dev/null | head -16

    printf '\n## threads / memory pressure\n'
    printf 'nr_threads=%s\n' "$(cat /proc/sys/kernel/threads-max 2>/dev/null)"
    grep -E '^(MemTotal|MemFree|MemAvailable|SwapTotal|SwapFree|Dirty|Committed_AS)' /proc/meminfo 2>/dev/null
    printf 'overcommit=%s panic_on_oom=%s\n' \
        "$(cat /proc/sys/vm/overcommit_memory 2>/dev/null)" \
        "$(cat /proc/sys/vm/panic_on_oom 2>/dev/null)"

    printf '\n## dmesg watermark\n'
    printf 'dmesg_lines=%s\n' "$(dmesg 2>/dev/null | wc -l)"
    printf '\n## dmesg tail\n'
    dmesg 2>/dev/null | tail -20
} > "$pre" 2>&1 || true
say "baseline -> $pre"

printf '%s\n' "$(date +%s)" > "$startfile"
printf '%s %s\n' "$(date -Is)" "$(date +%s)" >> "$startfile"

# ---------------------------------------------------------------- launch (detached)
# Wrapper body: nohup'd child, pid recorded, status captured. $0 is '_' for bash -c.
runner='
set -u
bin=$1; log=$2; pidfile=$3; exitfile=$4; use_stdbuf=$5
shift 5
if [ "$use_stdbuf" = 1 ]; then
    nohup stdbuf -oL "$bin" "$@" </dev/null >"$log" 2>&1 &
else
    nohup "$bin" "$@" </dev/null >"$log" 2>&1 &
fi
child=$!
printf "%s\n" "$child" > "$pidfile"
wait "$child"
status=$?
printf "exit=%d at %s soak_pid=%s\n" "$status" "$(date -Is)" "$child" >> "$exitfile"
'

use_stdbuf=0
if command -v stdbuf >/dev/null 2>&1; then use_stdbuf=1; fi

printf '%s --minutes %s --readers %s (stdbuf -oL=%s)\n' "$bin" "$minutes" "$readers" "$use_stdbuf" > "$cmdlinefile"
say "launch: setsid nohup: $(cat "$cmdlinefile")"
rm -f "$exitfile" "$shmfile"

setsid nohup bash -c "$runner" _ "$bin" "$log" "$pidfile" "$exitfile" "$use_stdbuf" \
    --minutes "$minutes" --readers "$readers" </dev/null >"$run/$tag.launch.log" 2>&1 &
wrapper=$!
disown 2>/dev/null || true
say "setsid wrapper pid=$wrapper (start.sh will exit; the wrapper is in its own session)"

# ---------------------------------------------------------------- readiness
i=0
while [ ! -s "$pidfile" ] && [ "$i" -lt 100 ]; do
    sleep 0.1
    i=$((i + 1))
done
pid=$(cat "$pidfile" 2>/dev/null || true)
[ -n "${pid:-}" ] || die "wrapper never wrote $pidfile (see $run/$tag.launch.log)"
say "soak_test pid=$pid"

# Prove liveness from /proc instead of the log: the channel segment shows up in the
# process maps as soon as Publisher::Create succeeded.
mapped=''
i=0
while [ "$i" -lt 200 ]; do
    if [ ! -d "/proc/$pid" ]; then
        say 'soak_test died during startup:'
        cat "$log" 2>/dev/null
        exit 4
    fi
    mapped=$(grep -o 'keel\.ch\.soak_[0-9]*_[0-9]*' "/proc/$pid/maps" 2>/dev/null | head -1)
    [ -n "$mapped" ] && break
    sleep 0.1
    i=$((i + 1))
done

threads=$(awk '/^Threads:/ {print $2; exit}' "/proc/$pid/status" 2>/dev/null || true)
rss=$(awk '/^VmRSS:/ {print $2; exit}' "/proc/$pid/status" 2>/dev/null || true)
say "channel mapped: ${mapped:-<not seen>}  threads=${threads:-?}  VmRSS=${rss:-?} kB"
[ -n "${mapped:-}" ] || die "channel never appeared in /proc/$pid/maps after 20 s"
printf '%s\n' "${mapped##*/}" > "$shmfile"

# Let the 5 s warmup pass and the readers attach before the sampler takes its t=0 row.
sleep 6

# ---------------------------------------------------------------- watcher (detached)
start_watcher "$pid"

sleep 2
say "--- first watcher output ---"
tail -5 "$watchlog" 2>/dev/null || true
say "---"
say "started=$(date -Is) pid=$pid csv=$csv log=$log"
say "next: bash $run/report.sh        (or: tail -5 $csv)"
