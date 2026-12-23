#!/usr/bin/env bash
# Read-only environment snapshot. Writes only under /tmp/keel-af4/logs.
set -u
ROOT=/tmp/keel-af4
LOG=$ROOT/logs
mkdir -p "$LOG"
{
  echo "=== date"
  date -Is
  echo "=== uname"
  uname -a
  echo "=== loadavg"
  cat /proc/loadavg
  echo "=== cpu"
  nproc
  lscpu 2>/dev/null | grep -E 'Model name|Architecture|CPU\(s\)|Thread|Core|Socket|BogoMIPS|CPU max|CPU min|Vendor' | head -12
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
  echo "governor=$(cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_governor 2>/dev/null)"
  echo "=== devshm"
  df -h /dev/shm
  df -h /tmp
  ls -la /dev/shm | head -20
  echo "=== procs"
  ps -eo user,pid,pcpu,pmem,etime,comm --sort=-pcpu | head -10
  echo "=== who"
  who
  echo "=== limits"
  ulimit -a
  echo "=== tools"
  g++ --version | head -1
  cmake --version | head -1
  ctest --version | head -1
  command -v setarch perf python3 || true
  echo "=== fingerprint"
  builtin cd "$ROOT" && find include src tests tools -name '*.h' -o -name '*.cc' | sort | xargs md5sum | md5sum
  echo "=== fingerprint (strict)"
  builtin cd "$ROOT" && find include src tests tools \( -name '*.h' -o -name '*.cc' \) | sort | xargs md5sum | md5sum
  echo "=== fingerprint count"
  builtin cd "$ROOT" && find include src tests tools \( -name '*.h' -o -name '*.cc' \) | wc -l
  builtin cd "$ROOT" && find include/keel -name '*.h' | wc -l
  echo "=== public headers per check_headers rules"
  builtin cd "$ROOT" && bash scripts/check_headers.sh --list | wc -l
  echo "=== git"
  builtin cd "$ROOT" && git log --oneline -1 2>/dev/null
} 2>&1 | tee "$LOG/env.txt"
