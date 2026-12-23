#!/usr/bin/env bash
# 六模态横评（--plan final，1 kHz / 64 B / 不同核 / 各 2 万样本），
# fixed 与 nobar 各跑一遍，用于「修复前后」对照。
set -u
FIX=/tmp/keel-arv/build/lvis_sweep
NOB=/tmp/keel-arv-nobar/build/lvis_sweep
OUT=${1:-/tmp/keel-arv/logs}
mkdir -p "$OUT"
LOG=$OUT/sweep_final.txt
: > "$LOG"

for tag in fixed nobar; do
    if [ "$tag" = fixed ]; then BIN=$FIX; else BIN=$NOB; fi
    printf '### tag=%s start=%s load=%s shm=%s\n' "$tag" "$(date +%T)" \
        "$(cut -d' ' -f1-3 /proc/loadavg)" "$(ls /dev/shm | grep -c keel)" | tee -a "$LOG"
    "$BIN" --plan final 2>&1 | tee -a "$LOG"
    printf '### tag=%s end=%s load=%s\n' "$tag" "$(date +%T)" \
        "$(cut -d' ' -f1-3 /proc/loadavg)" | tee -a "$LOG"
done
