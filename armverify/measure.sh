#!/usr/bin/env bash
# dmb ishld 的成本：lvis_test 进程内 1 KB（M-LAT-01 口径），
# fixed 与「手工去掉屏障」的 nobar 交替各 5 轮，减少机器漂移。
set -u
FIX=/tmp/keel-arv/build/lvis_test
NOB=/tmp/keel-arv-nobar/build/lvis_test
OUT=${1:-/tmp/keel-arv/logs}
mkdir -p "$OUT"
LOG=$OUT/lvis_rounds.txt
: > "$LOG"

{
    echo "host      : $(uname -m) $(nproc) cpus"
    echo "governor  : $(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
    echo "start     : $(date +%T) load=$(cut -d' ' -f1-3 /proc/loadavg)"
    echo "shm       : $(ls /dev/shm | grep keel | tr '\n' ' ')"
} | tee -a "$LOG"

for r in 1 2 3 4 5; do
    for tag in fixed nobar; do
        if [ "$tag" = fixed ]; then BIN=$FIX; else BIN=$NOB; fi
        printf '\n### round=%s tag=%s t=%s load=%s\n' "$r" "$tag" "$(date +%T)" \
            "$(cut -d' ' -f1-3 /proc/loadavg)" | tee -a "$LOG"
        "$BIN" 2>&1 | tee -a "$LOG" | grep -E 'samples|p50|p90|p99 |p99.9|max|torn'
    done
done

echo "end       : $(date +%T) load=$(cut -d' ' -f1-3 /proc/loadavg)" | tee -a "$LOG"
