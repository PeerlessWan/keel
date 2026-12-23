#!/usr/bin/env bash
# Peek at a running soak: CSV tail + whatever the (block-buffered) log has flushed.
# usage: peek.sh [tag] [csv_lines]
tag=${1:-rks30}
n=${2:-4}
run=/tmp/rks-soak
echo "== now: $(date -Is) =="
echo "== csv last $n =="
head -1 "$run/$tag.csv" 2>/dev/null
tail -"$n" "$run/$tag.csv" 2>/dev/null
echo "== soak log size / tail =="
ls -la "$run/$tag.log" 2>/dev/null
tail -20 "$run/$tag.log" 2>/dev/null
echo "== pid =="
p=$(cat "$run/$tag.pid" 2>/dev/null)
if [ -n "$p" ] && kill -0 "$p" 2>/dev/null; then
  echo "pid=$p alive, elapsed=$(ps -o etime= -p "$p" | tr -d ' ')"
  grep -E 'VmRSS|Threads|voluntary_ctxt' "/proc/$p/status"
else
  echo "pid=$p not running"
fi
echo "== load / thermal =="
cat /proc/loadavg
for z in /sys/class/thermal/thermal_zone*; do
  printf '%s=%s ' "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
done; echo
for p in /sys/devices/system/cpu/cpufreq/policy*; do
  printf 'cpu%s:%s ' "$(cat "$p/affected_cpus")" "$(cat "$p/scaling_cur_freq")"
done; echo
