#!/usr/bin/env bash
# Post-run environment snapshot (same fields as 00_env.sh) for the before/after
# table: load, temperature, /dev/shm.
set -u
ROOT=/tmp/keel-af4
LOG=$ROOT/logs
mkdir -p "$LOG"
{
  date -Is
  echo "=== loadavg"
  cat /proc/loadavg
  echo "=== thermal"
  for z in /sys/class/thermal/thermal_zone*; do
    t=$(cat "$z/type" 2>/dev/null)
    v=$(cat "$z/temp" 2>/dev/null)
    printf '%s %s %s\n' "$z" "$t" "$v"
  done
  echo "=== cpufreq(cur kHz)"
  for c in /sys/devices/system/cpu/cpu*/cpufreq/scaling_cur_freq; do
    printf '%s ' "$(cat "$c" 2>/dev/null)"
  done
  echo
  echo "=== devshm"
  df -h /dev/shm
  ls -la /dev/shm | head -20
  echo "=== procs"
  ps -eo user,pid,pcpu,pmem,etime,comm --sort=-pcpu | head -10
} 2>&1 | tee "$LOG/env_after.txt"
