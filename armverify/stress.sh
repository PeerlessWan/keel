#!/usr/bin/env bash
# 读侧屏障压力探针：多读者 + 写者高速覆盖 + 帧内自洽校验，各跑 60 s。
set -u
R=/tmp/keel-arv
N=/tmp/keel-arv-nobar
OUT=$R/logs
mkdir -p "$OUT"
LOG=$OUT/stress.txt
: > "$LOG"
SECS=${1:-60}

g++ -std=c++17 -O2 -Wall -Wextra -I "$R/include" "$R/armverify/seqlock_stress.cc" \
    -o "$R/stress_fixed" -pthread || exit 1
g++ -std=c++17 -O2 -Wall -Wextra -I "$N/include" "$N/armverify/seqlock_stress.cc" \
    -o "$N/stress_nobar" -pthread || exit 1
echo "compiled ok" | tee -a "$LOG"
"$R/stress_fixed" --selftest | tee -a "$LOG"

for tag in fixed nobar; do
    if [ "$tag" = fixed ]; then BIN=$R/stress_fixed; else BIN=$N/stress_nobar; fi
    printf '\n### tag=%s start=%s load=%s\n' "$tag" "$(date +%T)" \
        "$(cut -d' ' -f1-3 /proc/loadavg)" | tee -a "$LOG"
    "$BIN" --seconds "$SECS" 2>&1 | tee -a "$LOG"
    printf '### tag=%s end=%s load=%s\n' "$tag" "$(date +%T)" \
        "$(cut -d' ' -f1-3 /proc/loadavg)" | tee -a "$LOG"
done
