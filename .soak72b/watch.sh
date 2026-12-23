#!/usr/bin/env bash
# watch.sh -- external 5-minute sampler + crash recorder for the 72 h soak.
#
# usage: watch.sh [pid] [interval_s] [duration_s]
#   default: pid from /tmp/keel-s72b/soak72/soak72.pid, 300 s, 73 h
#
# It is deliberately independent of soak_test's own 10 s sampler: soak_test looks *inside*
# the process, this looks at the *machine* (thermal / cooling / cpufreq / load / dmesg) and
# at the process from the outside (/proc). Neither one can hide a failure of the other.
#
# Writes (all in /tmp/keel-s72b/soak72):
#   soak72.csv        one row per sample (56 fields, header on the first write)
#   events.log        timestamped alerts: dmesg matches, throttle, hot, load spike, death
#   dmesg.new.log     every new dmesg line (verbatim, with the sample timestamp)
#   residency.log     "epoch policy freq tick_count" -- frequency residency over 72 h
#   death-*.txt       forensics dump, written exactly once, when the pid disappears
#   death.txt         copy of the latest forensics dump
#
# No `set -e`: a missing /sys node or a transient read error must never stop the sampler.
set -u

run=/tmp/keel-s72b/soak72
tag=soak72
pid=${1:-}
interval=${2:-300}
duration=${3:-262800}

pidfile=$run/$tag.pid
log=$run/$tag.log
exitfile=$run/$tag.exit
startfile=$run/$tag.start
csv=$run/$tag.csv
events=$run/events.log
csvgz=
shmfile=$run/$tag.shm
dmesgprev=$run/dmesg.prev
dmesgcur=$run/.dmesg.cur
dmesgnew=$run/dmesg.new.log
residency=$run/residency.log

mkdir -p "$run" || exit 1
[ -n "$pid" ] || pid=$(cat "$pidfile" 2>/dev/null || true)
[ -n "${pid:-}" ] || { echo "watch.sh: no pid (and $pidfile is empty)" >&2; exit 2; }

# elapsed_s is relative to the soak start, so a watcher restart does not reset the clock
soak_start=$(head -1 "$startfile" 2>/dev/null || true)
case ${soak_start:-} in
    ''|*[!0-9]*) soak_start=$(date +%s) ;;
esac

# The exact segment this soak owns (written by start.sh from /proc/<pid>/maps), so a
# neighbour agent running its own soak_test cannot be counted as ours.
mine=
if [ -s "$shmfile" ]; then
    mine=$(head -1 "$shmfile" 2>/dev/null || true)
    mine=${mine##*/}
fi

printf '%s\n' "$$" > "$run/watch.pid"
say() { printf '%s %s\n' "$(date -Is)" "$*"; }

# ---------------------------------------------------------------- dmesg access
# dmesg_restrict can be on; journalctl -k is the fallback (same ring, different format).
dump_dmesg() {
    dmesg 2>/dev/null && return 0
    journalctl -k --no-pager -q 2>/dev/null && return 0
    return 1
}

# ---------------------------------------------------------------- small helpers
field() { awk -v k="$2" '$1 == k {print $2; exit}' "$1" 2>/dev/null; }

zone_temp() {  # zone_temp <type-prefix> -> milli-degrees C, empty when absent
    # RK3588 names the zones "<x>-thermal" (soc-thermal, bigcore0-thermal, ...), so match
    # both the bare name and the "-thermal" suffix; a board that names it "soc" also works.
    local z t
    for z in /sys/class/thermal/thermal_zone*; do
        t=$(cat "$z/type" 2>/dev/null)
        case ${t:-} in
            "$1"|"$1"-*|"$1"_*) cat "$z/temp" 2>/dev/null; return 0 ;;
        esac
    done
    return 0
}

cool_state() {  # cool_state <type> -> cur_state, empty when absent
    # cpufreq-*/devfreq-dmc match exactly; the GPU one is "devfreq-fb000000.gpu" (device
    # address in the middle), so "devfreq-gpu" also matches a "devfreq-*.<name>" pattern.
    local c t
    for c in /sys/class/thermal/cooling_device*; do
        t=$(cat "$c/type" 2>/dev/null)
        case ${t:-} in
            "$1"|devfreq-*."${1#devfreq-}") cat "$c/cur_state" 2>/dev/null; return 0 ;;
        esac
    done
    return 0
}

cpu_freq() { cat "/sys/devices/system/cpu/cpu$1/cpufreq/scaling_cur_freq" 2>/dev/null; }
policy_freq() { cat "/sys/devices/system/cpu/cpufreq/policy$1/scaling_cur_freq" 2>/dev/null; }

cpu_total() {  # "<busy> <total>" jiffies, idle = idle+iowait
    awk '/^cpu / {t = 0; for (i = 2; i <= NF; i++) t += $i; printf "%d %d\n", t - $5 - $6, t; exit}' \
        /proc/stat 2>/dev/null
}

# Last *complete* progress line of soak_test:
#   "[t= 600s] frames=... rate=... p99=...us ws=... handles=... evicted=... torn=..."
# Why "complete": the log is a redirected stdout, so it is block-buffered at 4 KB unless the
# process was started with stdbuf -oL (the /tmp/keel-s72 run was not). A 4 KB flush can end
# mid-line ("... ws=2.7MB ha"), and parsing that line yields "-" for torn/evicted on every
# sample whose last flushed line happened to be cut. Requiring the full suffix makes the
# fields either correct or absent, never silently wrong.
soak_progress() {
    local last t frames rate p99 torn ev
    last=$(grep -E '^\[t= *[0-9]+s\].*torn=[0-9]+ *$' "$log" 2>/dev/null | tail -1)
    if [ -z "$last" ]; then
        printf ' '
        return 0
    fi
    t=$(printf '%s\n' "$last" | sed -n 's/^\[t= *\([0-9]*\)s\].*/\1/p')
    frames=$(printf '%s\n' "$last" | sed -n 's/.*frames=\([0-9]*\).*/\1/p')
    rate=$(printf '%s\n' "$last" | sed -n 's/.*rate=\([0-9.]*\)\/s.*/\1/p')
    p99=$(printf '%s\n' "$last" | sed -n 's/.*p99=\([0-9.]*\)us.*/\1/p')
    ev=$(printf '%s\n' "$last" | sed -n 's/.*evicted=\([0-9]*\).*/\1/p')
    torn=$(printf '%s\n' "$last" | sed -n 's/.*torn=\([0-9]*\).*/\1/p')
    printf '%s %s %s %s %s %s' "${t:--}" "${frames:--}" "${rate:--}" "${p99:--}" \
        "${torn:--}" "${ev:--}"
}

violation_count() { grep -c 'INVARIANT VIOLATED' "$log" 2>/dev/null || true; }

# ---------------------------------------------------------------- alert plumbing
seen_hot=0
seen_cool=0
seen_load=0
seen_hung=0
fd_base=
rss_base=

alert() { printf '%s ALERT %s\n' "$(date -Is)" "$*" >> "$events"; }

check_alerts() {  # uses globals set by sample_once: maxtemp cool_any load1 rss vmrss fd logage
    if [ "${maxtemp:-0}" -ge 80000 ] 2>/dev/null; then
        [ "$seen_hot" = 0 ] && { alert "HOT max_zone_temp=${maxtemp}mC (trip point is 85000)"; seen_hot=1; }
    else
        seen_hot=0
    fi
    if [ "${cool_any:-0}" -ne 0 ] 2>/dev/null; then
        [ "$seen_cool" = 0 ] && { alert "COOLING active cur_state=[$(printf '%s' "$coolstr")] -- thermal throttling started"; seen_cool=1; }
    else
        seen_cool=0
    fi
    # Our own soak spins (readers + writer + 2 components + monitor) ~= 7 runnable threads, so
    # load1 has a permanent +7 offset from it; the 8-day-old qcar_* stack adds a few more.
    # The alert must only fire on top of that, otherwise it is on for the whole 72 h.
    if [ -n "${load1:-}" ] && awk -v l="$load1" 'BEGIN{exit !(l > 24)}' 2>/dev/null; then
        [ "$seen_load" = 0 ] && { alert "LOAD load1=$load1 (>24 on 8 cores; our soak is ~7 of it) -- heavy external competition"; seen_load=1; }
    else
        seen_load=0
    fi
    if [ -n "${logage:-}" ] && [ "$logage" -gt 900 ] 2>/dev/null; then
        [ "$seen_hung" = 0 ] && { alert "HUNG log untouched for ${logage}s (>15 samples at 10 s, expected lag is 0 s with stdbuf) -- process alive but not progressing?"; seen_hung=1; }
    else
        seen_hung=0
    fi
    if [ -z "${fd_base:-}" ] && [ -n "${fds:-}" ]; then fd_base=$fds; fi
    if [ -z "${rss_base:-}" ] && [ -n "${vmrss:-}" ]; then rss_base=$vmrss; fi
    if [ -n "${fd_base:-}" ] && [ -n "${fds:-}" ] && [ $((fds - fd_base)) -ge 8 ] 2>/dev/null; then
        alert "FD_GROWTH fds ${fd_base} -> ${fds}"
        fd_base=$fds
    fi
    if [ -n "${rss_base:-}" ] && [ -n "${vmrss:-}" ] && [ $((vmrss - rss_base)) -ge 32768 ] 2>/dev/null; then
        alert "RSS_GROWTH VmRSS ${rss_base}kB -> ${vmrss}kB"
        rss_base=$vmrss
    fi
}

# ---------------------------------------------------------------- one sample
sample_once() {  # sample_once <kind> <elapsed>
    local kind=$1 elapsed=$2 now iso row
    now=$(date +%s)
    iso=$(date -Is)

    # liveness: ps -p is the primary signal (as required), /proc is for the fields
    local alive=0 etime='' vmrss='' threads='' vol='' nonvol=''
    if ps -p "$pid" >/dev/null 2>&1; then
        alive=1
        etime=$(ps -o etime= -p "$pid" 2>/dev/null | tr -d ' ')
        if [ -r "/proc/$pid/status" ]; then
            vmrss=$(field "/proc/$pid/status" VmRSS:)
            threads=$(field "/proc/$pid/status" Threads:)
            vol=$(field "/proc/$pid/status" voluntary_ctxt_switches:)
            nonvol=$(field "/proc/$pid/status" nonvoluntary_ctxt_switches:)
        fi
    fi
    local fds
    fds=$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)
    [ "$alive" = 1 ] || fds=''

    local shm_soak shm_mine shm_keel shm_total
    shm_soak=$(ls /dev/shm 2>/dev/null | grep -c '^keel\.ch\.soak' || true)
    if [ -n "$mine" ]; then
        shm_mine=$(ls /dev/shm 2>/dev/null | grep -Fxc -- "$mine" || true)
    else
        shm_mine=''
    fi
    shm_keel=$(ls /dev/shm 2>/dev/null | grep -c '^keel\.ch\.' || true)
    shm_total=$(ls /dev/shm 2>/dev/null | wc -l)

    local l1 l5 l15
    l1=$(cat /proc/loadavg | awk '{print $1}')
    l5=$(cat /proc/loadavg | awk '{print $2}')
    l15=$(cat /proc/loadavg | awk '{print $3}')

    local busy tot cpu=''
    read -r busy tot <<< "$(cpu_total)"
    if [ -n "${prev_tot:-}" ] && [ "${prev_tot:-0}" -gt 0 ] && [ "$tot" -gt "$prev_tot" ]; then
        cpu=$(awk -v b0="$prev_busy" -v b1="$busy" -v t0="$prev_tot" -v t1="$tot" \
            'BEGIN { printf "%.1f", 100.0 * (b1 - b0) / (t1 - t0) }')
    fi
    prev_busy=$busy
    prev_tot=$tot

    # temperatures: the 5 zones the task asks for, plus gpu/npu (RK3588 exposes 7)
    local t_soc t_b0 t_b1 t_lt t_c tr t_gpu t_npu maxtemp=0 v
    t_soc=$(zone_temp soc);       t_b0=$(zone_temp bigcore0); t_b1=$(zone_temp bigcore1)
    t_lt=$(zone_temp littlecore); t_c=$(zone_temp center)
    t_gpu=$(zone_temp gpu);       t_npu=$(zone_temp npu)
    for v in "$t_soc" "$t_b0" "$t_b1" "$t_lt" "$t_c" "$t_gpu" "$t_npu"; do
        case ${v:-} in ''|*[!0-9]*) continue ;; esac
        [ "$v" -gt "$maxtemp" ] && maxtemp=$v
    done

    # cooling devices: cur_state > 0 means the kernel started to throttle
    local c0 c4 c6 cdmc cgpu coolstr cool_any=0
    c0=$(cool_state cpufreq-cpu0); c4=$(cool_state cpufreq-cpu4); c6=$(cool_state cpufreq-cpu6)
    cdmc=$(cool_state devfreq-dmc); cgpu=$(cool_state devfreq-gpu)
    coolstr="$c0;$c4;$c6;$cdmc;$cgpu"
    for v in "$c0" "$c4" "$c6" "$cdmc" "$cgpu"; do
        case ${v:-} in ''|*[!0-9]*) continue ;; esac
        [ "$v" -ne 0 ] && cool_any=1
    done

    # per-core frequencies (task requirement): 8 separate CSV fields, one per core, so the
    # header's freq_cpu0..freq_cpu7 line up with the row. (A single semicolon-joined field
    # made every row 50 wide against a 57-wide header and silently shifted the columns.)
    local fc='' i
    for i in 0 1 2 3 4 5 6 7; do
        fc="$fc$(cpu_freq "$i"),"
    done
    fc=${fc%,}
    local fp0 fp4 fp6
    fp0=$(policy_freq 0); fp4=$(policy_freq 4); fp6=$(policy_freq 6)

    # soak_test's own last flushed progress line (line-buffered, so lag should be 0 s)
    local st sf sr sp storn sev
    read -r st sf sr sp storn sev <<< "$(soak_progress)"
    local viol logage logbytes
    viol=$(violation_count)
    logbytes=$(stat -c %s "$log" 2>/dev/null || echo '')
    if [ -r "$log" ]; then
        logage=$((now - $(stat -c %Y "$log" 2>/dev/null || echo "$now")))
    else
        logage=''
    fi

    # new dmesg lines since the previous sample
    dump_dmesg > "$dmesgcur" 2>/dev/null || : > "$dmesgcur"
    local dtotal dnew dtherm
    dtotal=$(wc -l < "$dmesgcur")
    if [ -s "$dmesgprev" ]; then
        dnew=$(awk 'NR == FNR { seen[$0] = 1; next } !($0 in seen)' "$dmesgprev" "$dmesgcur" 2>/dev/null)
    else
        dnew=''
    fi
    local dn=0
    if [ -n "${dnew:-}" ]; then
        dn=$(printf '%s\n' "$dnew" | grep -c . || true)
        printf '%s ==== new dmesg ====\n%s\n' "$iso" "$dnew" >> "$dmesgnew"
        printf '%s\n' "$dnew" | grep -iE 'thermal|throttl|oom|out of memory|killed process|hung task|blocked for more|critical|undervolt|watchdog|BUG:|Call trace|RCU' \
            >> "$events" 2>/dev/null || true
    fi
    dtherm=$(printf '%s\n' "${dnew:-}" | grep -ciE 'thermal|throttl|oom|killed process|hung task|blocked for more|critical' || true)
    mv -f "$dmesgcur" "$dmesgprev" 2>/dev/null || true

    local memavail swapused
    memavail=$(awk '/^MemAvailable:/ {printf "%d", $2 / 1024; exit}' /proc/meminfo 2>/dev/null)
    swapused=$(awk '/^SwapTotal:/ {tot = $2} /^SwapFree:/ {free = $2} END {printf "%d", (tot - free) / 1024}' /proc/meminfo 2>/dev/null)

    local exitcode=''
    [ "$alive" = 0 ] && exitcode=$(sed -n 's/^exit=\([0-9]*\).*/\1/p' "$exitfile" 2>/dev/null | tail -1)

    row="$now,$iso,$kind,$elapsed,$alive,$etime,$vmrss,$threads,$fds,$vol,$nonvol,$shm_soak,$shm_mine,$shm_keel,$shm_total,$l1,$l5,$l15,$cpu"
    row="$row,$t_soc,$t_b0,$t_b1,$t_lt,$t_c,$t_gpu,$t_npu"
    row="$row,$c0,$c4,$c6,$cdmc,$cgpu"
    row="$row,$fc"
    row="$row,$fp0,$fp4,$fp6"
    row="$row,$st,$sf,$sr,$sp,$storn,$sev,$viol"
    row="$row,$logage,$logbytes,$dtotal,$dn,$dtherm,$memavail,$swapused,$exitcode"

    # Width guard: a row whose field count differs from the header silently shifts every
    # later column, and the shifted numbers still look plausible (that bug lived for 15 h
    # in /tmp/keel-s72 and made freq_*/soak_* columns meaningless). Never again.
    local row_nf
    row_nf=$(printf '%s' "$row" | awk -F, '{print NF}')
    if [ -n "${hdr_nf:-}" ] && [ "$row_nf" != "$hdr_nf" ]; then
        if [ "${bad_width:-0}" = 0 ]; then
            alert "CSV_WIDTH header=${hdr_nf} row=${row_nf} fields -- columns are shifted, do NOT analyse this file"
            bad_width=1
        fi
    fi
    printf '%s\n' "$row" >> "$csv"

    # frequency residency (10 ms ticks): survives the 5 min sampling grid, proves throttling
    local p freq cnt
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        [ -r "$p/stats/time_in_state" ] || continue
        while read -r freq cnt; do
            case ${freq:-} in ''|*[!0-9]*) continue ;; esac
            printf '%s %s %s %s\n' "$now" "$(basename "$p")" "$freq" "$cnt" >> "$residency"
        done < "$p/stats/time_in_state"
    done

    check_alerts
    say "sample kind=$kind elapsed=${elapsed}s alive=$alive vmrss=${vmrss:-?}kB threads=${threads:-?} fds=${fds:-?} tmax=${maxtemp}mC load1=$l1 frames=${sf:-?} rate=${sr:-?}/s shm_mine=${shm_mine:-?} viol=${viol}"
}

# ---------------------------------------------------------------- death forensics
on_death() {
    local stamp out
    stamp=$(date +%Y%m%d-%H%M%S)
    out=$run/death-$stamp.txt
    {
        printf '=== soak72 death report  %s ===\n' "$(date -Is)"
        printf 'pid=%s  soak_start=%s  uptime_at_death=%s\n' "$pid" "$soak_start" "$(cat /proc/uptime)"
        printf 'segment=%s\n' "${mine:-<unknown>}"
        printf '\n## command line we started\n'
        cat "$run/$tag.cmdline" 2>/dev/null
        printf '\n## exit status (wrapper-reaped)\n'
        cat "$exitfile" 2>/dev/null || echo '(no exit file: SIGKILL, OOM-kill, or the wrapper itself died)'
        printf '\n## ps (pid may already be gone)\n'
        ps -p "$pid" -o pid,ppid,stat,etime,pcpu,comm 2>&1
        printf '\n## last 3 csv rows\n'
        tail -3 "$csv" 2>/dev/null
        printf '\n## soak log: result / summary / violations\n'
        grep -nE 'INVARIANT VIOLATED|^RESULT:|^\[summary\]|^!!!' "$log" 2>/dev/null | tail -30
        printf '\n## soak log tail (60 lines)\n'
        tail -60 "$log" 2>/dev/null
        printf '\n## dmesg: oom / thermal / hung task / oops (last 80 matches)\n'
        dump_dmesg 2>/dev/null | grep -iE 'oom|out of memory|killed process|thermal|throttl|hung task|blocked for more|Call trace|BUG:|Oops|under-voltage|watchdog' | tail -80
        printf '\n## dmesg tail (40 lines)\n'
        dump_dmesg 2>/dev/null | tail -40
        printf '\n## memory at death\n'
        free -m
        awk '/^(MemAvailable|SwapFree|Committed_AS|Dirty)/ {print}' /proc/meminfo 2>/dev/null
        printf '\n## loadavg at death\n'
        cat /proc/loadavg
        printf '\n## thermal at death\n'
        for z in /sys/class/thermal/thermal_zone*; do
            printf '%s=%s ' "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
        done
        printf '\n## cooling at death\n'
        for c in /sys/class/thermal/cooling_device*; do
            printf '%s=%s ' "$(cat "$c/type" 2>/dev/null)" "$(cat "$c/cur_state" 2>/dev/null)"
        done
        printf '\n## frequencies at death\n'
        for p in /sys/devices/system/cpu/cpufreq/policy*; do
            printf '%s:%s ' "$(cat "$p/affected_cpus" 2>/dev/null)" "$(cat "$p/scaling_cur_freq" 2>/dev/null)"
        done
        printf '\n\n## /dev/shm (leftover ring segment = crash before teardown)\n'
        ls -la /dev/shm 2>/dev/null | grep -iE 'keel|soak' || echo '(none)'
        printf '\n## other processes still alive (do not kill qcar_*)\n'
        ps -eo pid,pcpu,etime,comm --sort=-pcpu 2>/dev/null | head -12
    } > "$out" 2>&1
    cp -f "$out" "$run/death.txt" 2>/dev/null
    alert "DEATH pid=$pid forensics=$out"
    say "DEATH recorded -> $out"
    grep -m1 '^exit=' "$exitfile" 2>/dev/null || true
}

# ---------------------------------------------------------------- header
hdr_nf=''
if [ ! -s "$csv" ]; then
    printf '%s\n' 'epoch,iso,kind,elapsed_s,alive,soak_etime,vmrss_kb,threads,fds,vol_csw,nonvol_csw,shm_soak,shm_mine,shm_keel,shm_total,load1,load5,load15,cpu_busy_pct,t_soc,t_bigcore0,t_bigcore1,t_littlecore,t_center,t_gpu,t_npu,cool_cpu0,cool_cpu4,cool_cpu6,cool_dmc,cool_gpu,freq_cpu0,freq_cpu1,freq_cpu2,freq_cpu3,freq_cpu4,freq_cpu5,freq_cpu6,freq_cpu7,freq_policy0,freq_policy4,freq_policy6,soak_t_s,soak_frames,soak_rate,soak_p99_us,soak_torn,soak_evicted,soak_violations,log_age_s,log_bytes,dmesg_total,dmesg_new,dmesg_therm,mem_avail_mb,swap_used_mb,exit_code' >> "$csv"
fi
hdr_nf=$(head -1 "$csv" 2>/dev/null | awk -F, '{print NF}')
bad_width=0
: >> "$events"
say "watch start pid=$pid interval=${interval}s duration=${duration}s csv=$csv segment=${mine:-?} header_fields=${hdr_nf:-?}"

# ---------------------------------------------------------------- main loop
prev_busy=0
prev_tot=0
k=0
while :; do
    now=$(date +%s)
    elapsed=$((now - soak_start))
    kind=periodic
    [ "$k" -eq 0 ] && kind=start
    k=$((k + 1))

    if [ ! -d "/proc/$pid" ] && ! ps -p "$pid" >/dev/null 2>&1; then
        sample_once final "$elapsed"
        on_death
        break
    fi

    sample_once "$kind" "$elapsed"

    if [ "$elapsed" -ge "$duration" ]; then
        alert "WATCHER done: duration ${duration}s reached, pid=$pid still alive (soak not finished)"
        say "watcher stopping at elapsed=${elapsed}s"
        break
    fi

    # absolute-deadline pacing: a slow sample never stretches the 5 min grid
    now=$(date +%s)
    elapsed=$((now - soak_start))
    sleep_for=$((interval - (elapsed % interval)))
    [ "$sleep_for" -le 0 ] && sleep_for=$interval
    sleep "$sleep_for"
done
say "watch stop"
