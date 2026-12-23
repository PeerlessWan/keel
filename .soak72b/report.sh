#!/usr/bin/env bash
# report.sh -- one-shot status / post-mortem report for the 72 h soak.
#
# usage: report.sh            full report (works while running and after death)
#        report.sh --now      live snapshot only: temps / freqs / rss / load right now
#        report.sh --csv      the raw csv summary table only
#
# Reads only files under /tmp/keel-s72b/soak72 (never touches the running process), so it is
# safe to run at any time, from any session, including after a reboot.
set -u

run=/tmp/keel-s72b/soak72
tag=soak72
pidfile=$run/$tag.pid
log=$run/$tag.log
csv=$run/$tag.csv
exitfile=$run/$tag.exit
startfile=$run/$tag.start
shmfile=$run/$tag.shm
events=$run/events.log
residency=$run/residency.log
watchlog=$run/watch.log
watchpid=$run/watch.pid

mode=full
case ${1:-} in
    --now) mode=now ;;
    --csv) mode=csvonly ;;
esac

field() { awk -v k="$2" '$1 == k {print $2; exit}' "$1" 2>/dev/null; }

zone_temp() {  # matches "soc" and the board's real "soc-thermal"
    local z t
    for z in /sys/class/thermal/thermal_zone*; do
        t=$(cat "$z/type" 2>/dev/null)
        case ${t:-} in
            "$1"|"$1"-*|"$1"_*) cat "$z/temp" 2>/dev/null; return 0 ;;
        esac
    done
    return 0
}

cool_state() {  # exact, or devfreq-<device>.<name> for "devfreq-gpu"
    local c t
    for c in /sys/class/thermal/cooling_device*; do
        t=$(cat "$c/type" 2>/dev/null)
        case ${t:-} in
            "$1"|devfreq-*."${1#devfreq-}") cat "$c/cur_state" 2>/dev/null; return 0 ;;
        esac
    done
    return 0
}

mw() { awk -v m="${1:-0}" 'BEGIN { printf "%.1f", m / 1000 }'; }

# ---------------------------------------------------------------- --now
print_now() {
    printf '== live snapshot %s ==\n' "$(date -Is)"
    printf 'load      : %s\n' "$(cat /proc/loadavg)"
    printf 'temps(C)  : soc=%s bigcore0=%s bigcore1=%s littlecore=%s center=%s gpu=%s npu=%s\n' \
        "$(mw "$(zone_temp soc)")" "$(mw "$(zone_temp bigcore0)")" "$(mw "$(zone_temp bigcore1)")" \
        "$(mw "$(zone_temp littlecore)")" "$(mw "$(zone_temp center)")" "$(mw "$(zone_temp gpu)")" \
        "$(mw "$(zone_temp npu)")"
    printf 'cooling   : cpu0=%s cpu4=%s cpu6=%s dmc=%s gpu=%s  (0 = no throttling)\n' \
        "$(cool_state cpufreq-cpu0)" "$(cool_state cpufreq-cpu4)" "$(cool_state cpufreq-cpu6)" \
        "$(cool_state devfreq-dmc)" "$(cool_state devfreq-gpu)"
    printf 'freqs(kHz): '
    local i
    for i in 0 1 2 3 4 5 6 7; do
        printf 'cpu%s=%s ' "$i" "$(cat "/sys/devices/system/cpu/cpu$i/cpufreq/scaling_cur_freq" 2>/dev/null || echo -)"
    done
    printf '\n'
    local pid
    pid=$(cat "$pidfile" 2>/dev/null || true)
    if [ -n "${pid:-}" ] && ps -p "$pid" >/dev/null 2>&1; then
        printf 'soak      : pid %s ALIVE etime=%s VmRSS=%s kB Threads=%s fds=%s\n' "$pid" \
            "$(ps -o etime= -p "$pid" | tr -d ' ')" \
            "$(field "/proc/$pid/status" VmRSS:)" "$(field "/proc/$pid/status" Threads:)" \
            "$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)"
    else
        printf 'soak      : pid %s NOT RUNNING\n' "${pid:-?}"
    fi
}

# ---------------------------------------------------------------- csv table
# first / last / min / max for a fixed set of columns (header-name based, so adding a
# column to watch.sh does not break this).
print_csv() {
    [ -s "$csv" ] || { echo "(no csv yet: $csv)"; return 0; }
    local cols='elapsed_s alive vmrss_kb threads fds shm_soak shm_mine load1 cpu_busy_pct t_soc t_bigcore0 t_bigcore1 t_littlecore t_center t_gpu t_npu cool_cpu4 freq_cpu4 freq_cpu6 soak_frames soak_rate soak_torn soak_violations log_age_s dmesg_new'
    printf '\n== csv: %s  (%s samples, 5 min grid) ==\n' "$csv" "$(( $(wc -l < "$csv") - 1 ))"
    printf '%-14s %12s %12s %12s %12s\n' column first last min max
    # One small awk per column (no dynamic field refs, no string-keyed arrays): works on
    # mawk, which is what the board ships, and is easy to read.
    local header hdr_line i c p
    local -a hdr
    local -A pos
    IFS= read -r header < "$csv"
    IFS=, read -ra hdr <<< "$header"
    for i in "${!hdr[@]}"; do pos["${hdr[$i]}"]=$((i + 1)); done
    for c in $cols; do
        p=${pos[$c]:-}
        [ -n "$p" ] || continue
        # -v name=... : a trailing "NAME=value" operand is a file-list assignment, not an
        # environment variable, so ENVIRON["..."] would print empty (that was a real bug).
        awk -F, -v c="$p" -v name="$c" '
            NR > 1 && $c != "" {
                if (!f) { first = $c; f = 1 }
                last = $c
                if ($c ~ /^-?[0-9]+(\.[0-9]+)?$/) {
                    v = $c + 0
                    if (!n) { mn = v; mx = v; n = 1 }
                    else { if (v < mn) mn = v; if (v > mx) mx = v }
                }
            }
            END {
                if (!f) { printf "%-16s %12s\n", name, "(all empty)"; exit }
                printf "%-16s %12s %12s %12s %12s\n", name, first, last,
                    n ? mn : "-", n ? mx : "-"
            }' "$csv" 2>/dev/null || printf '%-16s %12s\n' "$c" '(read error)'
    done
}

# ---------------------------------------------------------------- residency
# time_in_state is the only measurement that cannot miss a sub-sample throttling episode:
# it counts 10 ms ticks per OPP, so a 2 s excursion shows up as 200 ticks.
print_residency() {
    [ -s "$residency" ] || { printf '\n(residency log not started yet)\n'; return 0; }
    printf '\n== frequency residency (time_in_state, 10 ms ticks; first vs last sample) ==\n'
    awk '
        {
            pol = $2; key = $2 SUBSEP $3; c = $4 + 0
            if (!(key in seen)) { seen[key] = 1; first[key] = c }
            last[key] = c
            if (!(pol in ep_first)) ep_first[pol] = $1
            ep_last[pol] = $1
            pols[pol] = 1
        }
        END {
            for (key in seen) {
                split(key, kv, SUBSEP)
                d = last[key] - first[key]
                if (d < 0) d = 0
                delta[key] = d
                tot[kv[1]] += d
            }
            for (pol in pols) {
                n = 0
                for (key in delta) {
                    split(key, kv, SUBSEP)
                    if (kv[1] != pol) continue
                    n++
                    F[n] = kv[2] + 0
                    D[n] = delta[key]
                }
                for (i = 1; i <= n; i++)
                    for (j = i + 1; j <= n; j++)
                        if (D[j] > D[i]) { t = D[i]; D[i] = D[j]; D[j] = t; u = F[i]; F[i] = F[j]; F[j] = u }
                printf "%s: window %.0f s, counted %.0f s, top OPP %d kHz at %.1f%%\n", pol,
                    (ep_last[pol] - ep_first[pol]) / 1.0, tot[pol] / 100.0, F[1],
                    (tot[pol] > 0) ? 100.0 * D[1] / tot[pol] : 0
                for (i = 1; i <= n && i <= 3; i++)
                    if (D[i] > 0)
                        printf "    %7d kHz  %9.0f s  %5.1f%%\n", F[i], D[i] / 100.0,
                            (tot[pol] > 0) ? 100.0 * D[i] / tot[pol] : 0
            }
        }' "$residency" 2>/dev/null
}

# ---------------------------------------------------------------- log
print_log() {
    [ -s "$log" ] || { printf '\n(no soak log yet: %s)\n' "$log"; return 0; }
    printf '\n== soak_test log: %s (%s bytes, mtime age %ss) ==\n' "$log" "$(stat -c %s "$log")" \
        "$(( $(date +%s) - $(stat -c %Y "$log") ))"
    printf -- '-- header --\n'
    head -12 "$log"
    printf -- '-- last 3 progress lines (line-buffered with stdbuf: lag should be 0 s) --\n'
    grep -E '^\[t= *[0-9]+s\]|^\[baseline' "$log" | tail -3
    printf -- '-- violations --\n'
    if grep -q 'INVARIANT VIOLATED' "$log"; then
        grep -nE 'INVARIANT VIOLATED' "$log" | tail -10
        printf '   total: %s\n' "$(grep -c 'INVARIANT VIOLATED' "$log")"
    else
        printf '   none\n'
    fi
    if grep -q '^RESULT:' "$log"; then
        printf -- '-- summary --\n'
        sed -n '/^\[summary\]/,$p' "$log"
    fi
}

# ---------------------------------------------------------------- verdict / death
print_verdict() {
    printf '\n== verdict ==\n'
    local alive=0 pid
    pid=$(cat "$pidfile" 2>/dev/null || true)
    if [ -n "${pid:-}" ] && ps -p "$pid" >/dev/null 2>&1; then alive=1; fi
    printf 'segment   : %s\n' "$(cat "$shmfile" 2>/dev/null || echo '?')"
    if grep -q '^RESULT: PASS' "$log" 2>/dev/null; then
        printf 'soak_test : PASS (log has RESULT: PASS)\n'
    elif grep -q '^RESULT: FAIL' "$log" 2>/dev/null; then
        printf 'soak_test : FAIL (log has RESULT: FAIL)\n'
    elif [ "$alive" = 1 ]; then
        printf 'soak_test : RUNNING (pid %s, no RESULT line yet)\n' "$pid"
    elif [ -s "$run/death.txt" ]; then
        printf 'soak_test : DEAD WITHOUT RESULT (see %s/death.txt)\n' "$run"
    else
        printf 'soak_test : NOT RUNNING and no forensic dump (never started?)\n'
    fi
    local wpid
    wpid=$(cat "$watchpid" 2>/dev/null || true)
    if [ -n "${wpid:-}" ] && ps -p "$wpid" >/dev/null 2>&1; then
        printf 'watcher   : ALIVE (pid %s)\n' "$wpid"
    else
        printf 'watcher   : not running (%s)\n' "${wpid:-no pid}"
    fi
    if [ -s "$exitfile" ]; then printf 'exit file : %s\n' "$(cat "$exitfile")"; fi
    if [ -s "$events" ]; then
        printf 'alerts    : %s line(s) in %s; last 8:\n' "$(wc -l < "$events")" "$events"
        tail -8 "$events" | sed 's/^/    /'
    fi
}

# ---------------------------------------------------------------- main
case $mode in
    now) print_now; exit 0 ;;
    csvonly) print_csv; exit 0 ;;
esac

start_line=$(head -1 "$startfile" 2>/dev/null || true)
case ${start_line:-} in
    ''|*[!0-9]*) start_line=0 ;;
esac
pid=$(cat "$pidfile" 2>/dev/null || true)
now=$(date +%s)
printf '== soak72 report  %s ==\n' "$(date -Is)"
printf 'started   : %s (elapsed %ss = %s h)\n' \
    "$(awk 'NR == 2 { print $1 }' "$startfile" 2>/dev/null || echo '?')" \
    "$(( now - start_line ))" \
    "$(awk -v n="$now" -v s="$start_line" 'BEGIN { printf "%.2f", (n - s) / 3600 }')"
printf 'cmd       : %s\n' "$(cat "$run/$tag.cmdline" 2>/dev/null || echo '?')"
if [ -n "${pid:-}" ] && ps -p "$pid" >/dev/null 2>&1; then
    printf 'process   : pid %s ALIVE etime=%s\n' "$pid" "$(ps -o etime= -p "$pid" | tr -d ' ')"
    printf '            VmRSS=%s kB Threads=%s fds=%s vol_csw=%s nonvol_csw=%s\n' \
        "$(field "/proc/$pid/status" VmRSS:)" "$(field "/proc/$pid/status" Threads:)" \
        "$(ls "/proc/$pid/fd" 2>/dev/null | wc -l)" \
        "$(field "/proc/$pid/status" voluntary_ctxt_switches:)" \
        "$(field "/proc/$pid/status" nonvoluntary_ctxt_switches:)"
else
    printf 'process   : pid %s NOT RUNNING\n' "${pid:-?}"
fi
printf 'shm       : soak=%s mine=%s keel=%s total=%s (machine-wide)\n' \
    "$(ls /dev/shm 2>/dev/null | grep -c '^keel\.ch\.soak' || true)" \
    "$(ls /dev/shm 2>/dev/null | grep -Fxc -- "$(cat "$shmfile" 2>/dev/null || echo 'keel.ch.none')" || true)" \
    "$(ls /dev/shm 2>/dev/null | grep -c '^keel\.ch\.' || true)" \
    "$(ls /dev/shm 2>/dev/null | wc -l)"
print_csv
print_residency
print_log
print_verdict
printf '\n-- live --\n'
print_now
