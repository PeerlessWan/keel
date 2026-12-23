#!/usr/bin/env bash
# Machine + run status (scratch helper). No args.
run=/tmp/rks-soak
echo "== now =="
date -Is
echo "== loadavg =="
cat /proc/loadavg
echo "== cpu busy (1 s sample) =="
read -r b0 t0 < <(awk '/^cpu /{tot=0; for(i=2;i<=NF;i++) tot+=$i; printf "%d %d\n", tot-$5, tot; exit}' /proc/stat)
sleep 1
read -r b1 t1 < <(awk '/^cpu /{tot=0; for(i=2;i<=NF;i++) tot+=$i; printf "%d %d\n", tot-$5, tot; exit}' /proc/stat)
awk -v a="$b0" -v b="$b1" -v c="$t0" -v d="$t1" 'BEGIN{printf "busy=%.1f%%\n", 100.0*(b-a)/(d-c)}'
echo "== top =="
ps -eo pid,pcpu,etime,comm --sort=-pcpu | head -6
echo "== compilers running =="
printf 'cc1plus=%s ld=%s ninja=%s cmake=%s\n' "$(pgrep -c cc1plus || echo 0)" \
  "$(pgrep -c ld || echo 0)" "$(pgrep -c ninja || echo 0)" "$(pgrep -c cmake || echo 0)"
echo "== thermal =="
for z in /sys/class/thermal/thermal_zone*; do
  printf '%s=%s(%s) ' "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)" "$(basename "$z")"
done; echo
echo "== cooling =="
for c in /sys/class/thermal/cooling_device*; do
  printf '%s=%s/%s ' "$(cat "$c/type" 2>/dev/null)" "$(cat "$c/cur_state" 2>/dev/null)" "$(cat "$c/max_state" 2>/dev/null)"
done; echo
echo "== freqs =="
for p in /sys/devices/system/cpu/cpufreq/policy*; do
  printf 'cpu%s:%s ' "$(cat "$p/affected_cpus")" "$(cat "$p/scaling_cur_freq")"
done; echo
echo "== soak runs =="
ls -la "$run" 2>/dev/null
for f in "$run"/*.pid; do
  [ -e "$f" ] || continue
  p=$(cat "$f")
  if kill -0 "$p" 2>/dev/null; then echo "$f pid=$p ALIVE"; else echo "$f pid=$p dead"; fi
done
echo "== shm =="
ls /dev/shm 2>/dev/null
echo "== dmesg thermal/throttle =="
dmesg 2>/dev/null | grep -i -E 'throttl|thermal.*(trip|crit)|cpu.*(limit|budget)' | tail -8
