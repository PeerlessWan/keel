#!/usr/bin/env bash
# External watchdog for the RK3588 soak run: the soak binary only watches itself,
# this watches the *machine* (RSS/threads/ctx-switches/fds/shm/load/temp/freq).
#
# usage: monitor.sh <pid> <out.csv> <duration_s> [interval_s]
# Notes: absolute paths only (the remote login shell hijacks `cd`); no `set -e`
# so one missing /sys node never kills the sampler.

pid=${1:?pid}
out=${2:?out.csv}
duration=${3:-2000}
interval=${4:-60}

pidfd=/proc/$pid/fd
status=/proc/$pid/status

field() {  # field <file> <key> -> value (empty if missing)
  awk -v k="$2" '$1==k {print $2; exit}' "$1" 2>/dev/null
}

cpu_total() {  # sum of idle-less jiffies and total jiffies from /proc/stat
  awk '/^cpu / {tot=0; for(i=2;i<=NF;i++) tot+=$i; idle=$5; printf "%d %d\n", tot-idle, tot; exit}' /proc/stat
}

temp_all() {
  local z t out=''
  for z in /sys/class/thermal/thermal_zone*; do
    t=$(cat "$z/temp" 2>/dev/null) || continue
    out="${out}${t};"
  done
  printf '%s' "${out%;}"
}

freq_all() {
  local p f out=''
  for p in /sys/devices/system/cpu/cpufreq/policy*; do
    f=$(cat "$p/scaling_cur_freq" 2>/dev/null) || continue
    out="${out}${f};"
  done
  printf '%s' "${out%;}"
}

cool_all() {
  local c s out=''
  for c in /sys/class/thermal/cooling_device*; do
    s=$(cat "$c/cur_state" 2>/dev/null) || continue
    out="${out}${s};"
  done
  printf '%s' "${out%;}"
}

# shm 列：通道段名由 channel 名派生（soak_test 用 "soak_<readers>_<tick>"），所以既记
# "keel" 前缀（任务书要求的 grep keel）也记 soak 前缀与总条目数，避免列恒 0 被误读成"无残留"。
echo "epoch,elapsed_s,vmrss_kb,threads,vol_csw,nonvol_csw,fd_count,shm_entries,shm_soak,shm_keel,load1,load5,load15,cpu_busy_pct,temps_mC,freqs_kHz,cooling_state,pid_alive" > "$out"

start=$(date +%s)
prev_busy=-1
prev_tot=0
while :; do
  now=$(date +%s)
  elapsed=$((now - start))
  [ "$elapsed" -gt "$duration" ] && break

  if [ -r "$status" ]; then
    vmrss=$(field "$status" VmRSS:)
    threads=$(field "$status" Threads:)
    vol=$(field "$status" voluntary_ctxt_switches:)
    nonvol=$(field "$status" nonvoluntary_ctxt_switches:)
    alive=1
  else
    vmrss=''; threads=''; vol=''; nonvol=''; alive=0
  fi

  fds=$(ls "$pidfd" 2>/dev/null | wc -l)
  shm_entries=$(ls /dev/shm 2>/dev/null | wc -l)
  shm_soak=$(ls /dev/shm 2>/dev/null | grep -c soak)
  shm_keel=$(ls /dev/shm 2>/dev/null | grep -c keel)

  read -r load1 load5 load15 _ < /proc/loadavg
  read -r busy tot < <(cpu_total)
  if [ "$prev_tot" -gt 0 ] && [ "$tot" -gt "$prev_tot" ]; then
    cpu=$(awk -v b0="$prev_busy" -v b1="$busy" -v t0="$prev_tot" -v t1="$tot" \
      'BEGIN { printf "%.1f", 100.0*(b1-b0)/(t1-t0) }')
  else
    cpu=''
  fi
  prev_busy=$busy
  prev_tot=$tot

  echo "$now,$elapsed,$vmrss,$threads,$vol,$nonvol,$fds,$shm_entries,$shm_soak,$shm_keel,$load1,$load5,$load15,$cpu,$(temp_all),$(freq_all),$(cool_all),$alive" >> "$out"

  [ "$alive" = 0 ] && break
  # absolute-deadline pacing so a slow sample never stretches the interval
  elapsed=$(( $(date +%s) - start ))
  sleep_for=$(( interval - (elapsed % interval) ))
  [ "$sleep_for" -le 0 ] && sleep_for=$interval
  sleep "$sleep_for"
done
echo "monitor done: $(wc -l < "$out") lines -> $out"
