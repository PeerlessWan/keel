#!/usr/bin/env bash
# Snapshot per-policy frequency residency (time_in_state) so a later snapshot can be
# differenced: that is the only honest way to prove/disprove thermal throttling,
# a 60 s spot sample of scaling_cur_freq can miss it.
# usage: freqstats.sh <label>
label=${1:-snap}
out=/tmp/rks-soak/freq_$label.txt
{
  echo "label=$label at=$(date -Is) epoch=$(date +%s)"
  for p in /sys/devices/system/cpu/cpufreq/policy*; do
    echo "== $p cpus=$(cat "$p/affected_cpus") governor=$(cat "$p/scaling_governor") =="
    cat "$p/stats/time_in_state" 2>/dev/null || echo "(no time_in_state)"
  done
  echo '== thermal =='
  for z in /sys/class/thermal/thermal_zone*; do
    printf '%s=%s ' "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
  done; echo
  echo '== cooling cur_state =='
  for c in /sys/class/thermal/cooling_device*; do
    printf '%s=%s/%s ' "$(cat "$c/type" 2>/dev/null)" "$(cat "$c/cur_state" 2>/dev/null)" \
      "$(cat "$c/max_state" 2>/dev/null)"
  done; echo
} > "$out" 2>&1
echo "written $out"; cat "$out"
