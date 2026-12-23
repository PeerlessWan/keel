#!/usr/bin/env bash
# Post-run evidence snapshot: freq residency, thermal/dmesg, shm residue, who else is on the box.
tag=${1:-rks30}
run=/tmp/rks-soak
bash /tmp/keel-rks/.rks/freqstats.sh end > /dev/null 2>&1
echo '== freq end snapshot written =='
echo '== /dev/shm now =='
ls -la /dev/shm
echo '== residual soak segment? (expect none) =='
ls /dev/shm 2>/dev/null | grep -c 'keel.ch.soak' || echo 0
echo '== top (who else is on the box) =='
ps -eo pid,pcpu,etime,args --sort=-pcpu | head -6
echo '== loadavg / uptime =='
cat /proc/loadavg
uptime
echo '== dmesg since boot: thermal/throttle/critical lines of the whole log =='
dmesg 2>/dev/null | grep -i -E 'throttl|critical temperature|thermal_zone.*trip|power_allocator.*limit|cpu.*_set_limit|devfreq.*limit' | tail -20
echo '== dmesg: any line with a 63[0-9]{4} timestamp (the run window) =='
dmesg 2>/dev/null | awk '$1 ~ /^\[63[0-9]{4}\./' | grep -i -E 'thermal|throttl|cpu' | tail -10
echo '== cooling / thermal final =='
for c in /sys/class/thermal/cooling_device*; do
  printf '%s=%s/%s ' "$(cat "$c/type" 2>/dev/null)" "$(cat "$c/cur_state" 2>/dev/null)" "$(cat "$c/max_state" 2>/dev/null)"
done; echo
for z in /sys/class/thermal/thermal_zone*; do
  printf '%s=%s ' "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
done; echo
echo '== run dir =='
ls -la "$run"
