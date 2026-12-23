#!/usr/bin/env bash
# Focus set for this round's additions. Each binary run 3x directly; cli_test
# is a shell script so it runs through ctest (which passes the build dir).
set -u
ROOT=/tmp/keel-af4
BUILD=$ROOT/build-arm
LOG=$ROOT/logs
mkdir -p "$LOG"
TESTS="rtps_test sched_deadline_test service_graph_test yaml_degradation_test plugin_abi_test fault_matrix_test"
SUMMARY="$LOG/focus_summary.txt"
: > "$SUMMARY"

for t in $TESTS; do
  f="$LOG/focus_$t.log"
  : > "$f"
  for i in 1 2 3; do
    echo "=== $t pass $i start $(date -Is) load=$(cut -d' ' -f1-3 /proc/loadavg)" >> "$f"
    ( builtin cd "$BUILD" && "./$t" ) >> "$f" 2>&1
    rc=$?
    echo "=== $t pass $i exit=$rc" >> "$f"
    echo "$t pass$i exit=$rc" >> "$SUMMARY"
  done
done

# cli_test is a 1500-line shell script registered by ctest with the build dir
# as argv[1]. Run the ctest entry, then the same script directly 2 more times.
{
  echo "=== cli_test (ctest) start $(date -Is) load=$(cut -d' ' -f1-3 /proc/loadavg)"
  ctest --test-dir "$BUILD" -R '^cli_test$' --output-on-failure 2>&1 | tail -80
  echo "CLI_CTEST_EXIT=$?"
} > "$LOG/focus_cli_test.log" 2>&1
for i in 1 2; do
  echo "=== cli_test direct pass $i start $(date -Is)" >> "$LOG/focus_cli_test.log"
  ( builtin cd "$BUILD" && bash "$ROOT/tests/cli_test.sh" "$BUILD" ) >> "$LOG/focus_cli_test.log" 2>&1
  echo "=== cli_test direct pass $i exit=$?" >> "$LOG/focus_cli_test.log"
done

grep -E 'cli_test|CLI_CTEST_EXIT' "$LOG/focus_cli_test.log" | grep -E 'Passed|Failed|exit|EXIT' | tail -10 >> "$SUMMARY"

# Byte-order + syscall probes that the tests themselves do not print.
{
  echo "=== byte order"
  echo -n "lscpu-endian="; lscpu | grep -i 'byte order' || true
  python3 -c 'import sys;print("sys.byteorder="+sys.byteorder)'
  echo "=== SYS_sched_setattr numbers (asm-generic vs aarch64 headers)"
  printf '#include <sys/syscall.h>\n#ifdef SYS_sched_setattr\nSYS_sched_setattr=%d\n#endif\n' | gcc -E -P -x c - 2>/dev/null | grep -E 'SYS_sched_setattr' || true
  grep -rn 'sched_setattr' /usr/include/asm-generic/unistd.h | head -3 || true
  grep -rn '__NR_sched_setattr' /usr/include/asm-generic/unistd.h /usr/include/asm/unistd*.h 2>/dev/null | head -5 || true
} > "$LOG/focus_probe.log" 2>&1

cat "$SUMMARY"
