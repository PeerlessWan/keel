#!/usr/bin/env bash
# Environment snapshot before/after an ARM verification run. Read-only.
set -u
echo "=== date"
date -Is
echo "=== uname"
uname -a
echo "=== loadavg"
cat /proc/loadavg
echo "=== cpu"
nproc
lscpu 2>/dev/null | grep -E 'Model name|Architecture|CPU\(s\)|Thread|Core|Socket|MHz' | head -12
echo "=== mem"
free -m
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
ls -la /dev/shm | head -15
echo "=== users/procs"
who 2>/dev/null
ps -eo user,pid,pcpu,pmem,etime,comm --sort=-pcpu | head -12
echo "=== limits"
ulimit -a
echo "=== tools"
g++ --version | head -1
cmake --version | head -1
ctest --version | head -1
echo "=== modules"
lsmod 2>/dev/null | head -3
echo "=== governor"
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null
