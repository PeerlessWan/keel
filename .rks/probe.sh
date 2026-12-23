#!/usr/bin/env bash
# RK3588 environment probe (scratch helper for docs/37-rk3588-soak.md, not a product file).
echo '== kernel =='
uname -a
echo '== cpuinfo (first block) =='
sed -n '1,12p' /proc/cpuinfo
echo '== nproc / mem =='
nproc
free -m
echo '== thermal zones =='
for z in /sys/class/thermal/thermal_zone*; do
  printf '%s type=%s temp=%s\n' "$z" "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
done
echo '== cooling devices =='
for c in /sys/class/thermal/cooling_device*; do
  printf '%s type=%s cur=%s max=%s\n' "$c" "$(cat "$c/type" 2>/dev/null)" \
    "$(cat "$c/cur_state" 2>/dev/null)" "$(cat "$c/max_state" 2>/dev/null)"
done
echo '== cpufreq policies =='
for p in /sys/devices/system/cpu/cpufreq/policy*; do
  printf '%s cpus=%s gov=%s cur=%s min=%s max=%s\n' "$p" "$(cat "$p/affected_cpus")" \
    "$(cat "$p/scaling_governor")" "$(cat "$p/scaling_cur_freq")" \
    "$(cat "$p/scaling_min_freq")" "$(cat "$p/scaling_max_freq")"
done
echo '== top cpu consumers =='
ps -eo pid,pcpu,pmem,etime,comm --sort=-pcpu | head -10
echo '== load =='
cat /proc/loadavg
uptime
echo '== /dev/shm =='
ls -la /dev/shm | head -20
echo '== dmesg thermal/throttle =='
dmesg 2>&1 | grep -i -E 'thermal|throttl|cpu.?freq|budget_cooling' | tail -20
echo '== dmesg readable? =='
dmesg 2>&1 | tail -1
echo '== toolchain =='
g++ --version | head -1
cmake --version | head -1
ninja --version
echo '== throttle counters (thermal pressure) =='
cat /sys/class/thermal/thermal_zone0/temp 2>/dev/null
