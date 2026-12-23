#!/usr/bin/env bash
# Start the 30-minute soak + the external 60 s sampler, detached from this ssh session.
# usage: run_soak.sh <minutes> <readers> <tag>
set -u
minutes=${1:-30}
readers=${2:-4}
tag=${3:-soak30}

run=/tmp/rks-soak
bin=/tmp/keel-rks/build/soak_test
mkdir -p "$run" || exit 1

# Refuse to stack runs: one soak at a time on this board.
if [ -f "$run/$tag.pid" ] && kill -0 "$(cat "$run/$tag.pid")" 2>/dev/null; then
  echo "already running: pid $(cat "$run/$tag.pid")" >&2
  exit 3
fi

# Pre-run machine snapshot: what else is on the box, and the thermal state.
{
  echo "tag=$tag minutes=$minutes readers=$readers start=$(date -Is) epoch=$(date +%s)"
  echo "-- loadavg --"; cat /proc/loadavg
  echo "-- top --"; ps -eo pid,pcpu,etime,comm --sort=-pcpu | head -8
  echo "-- thermal --"
  for z in /sys/class/thermal/thermal_zone*; do
    printf '%s=%s ' "$(cat "$z/type" 2>/dev/null)" "$(cat "$z/temp" 2>/dev/null)"
  done; echo
  echo "-- freqs --"
  for p in /sys/devices/system/cpu/cpufreq/policy*; do
    printf '%s:%s ' "$(cat "$p/affected_cpus")" "$(cat "$p/scaling_cur_freq")"
  done; echo
  echo "-- shm --"; ls /dev/shm 2>/dev/null | head
  echo "-- dmesg tail --"; dmesg 2>/dev/null | tail -3
} > "$run/$tag.pre.txt" 2>&1

# stdin from /dev/null + nohup: the ssh session must not be able to SIGHUP the run.
nohup "$bin" --minutes "$minutes" --readers "$readers" \
  </dev/null > "$run/$tag.log" 2>&1 &
pid=$!
echo "$pid" > "$run/$tag.pid"
echo "soak pid=$pid log=$run/$tag.log"

# Wait for the baseline line so the pid is certainly alive and the channel exists.
for _ in $(seq 1 100); do
  grep -q '^\[baseline' "$run/$tag.log" 2>/dev/null && break
  kill -0 "$pid" 2>/dev/null || { echo "soak died early:" >&2; cat "$run/$tag.log" >&2; exit 4; }
  sleep 0.2
done
head -14 "$run/$tag.log"

# External sampler: 60 s grid, runs until the soak pid disappears or 40 min elapse.
nohup bash /tmp/keel-rks/.rks/monitor.sh "$pid" "$run/$tag.csv" 2400 60 \
  </dev/null > "$run/$tag.monitor.log" 2>&1 &
echo "$!" > "$run/$tag.monitor.pid"
echo "monitor pid=$(cat "$run/$tag.monitor.pid") csv=$run/$tag.csv"
echo "started=$(date -Is)"
