#!/usr/bin/env bash
# Focus set for the 7 modules added this round: run each binary directly three
# times (exit code + full output kept per run).
set -u
ROOT=/tmp/keel-af3
BUILD=$ROOT/build-arm
LOG=$ROOT/logs
mkdir -p "$LOG"
TESTS="ring_integrity_test channel_auth_test e2e_auth_test clock_health_test graph_runner_health_test sched_attr_test service_type_test fault_matrix_test"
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

# keel_run: end-to-end acceptance is registered as ctest test "keel_run".
{
  echo "=== keel_run (ctest) start $(date -Is)"
  ctest --test-dir "$BUILD" -R '^keel_run$' --output-on-failure -V
  echo "KEEL_RUN_EXIT=$?"
  echo "=== keel_run (ctest) end $(date -Is)"
} > "$LOG/focus_keel_run.log" 2>&1
grep -E 'KEEL_RUN_EXIT|Passed|Failed' "$LOG/focus_keel_run.log" | tail -5 >> "$SUMMARY"

# keel-run CLI smoke against the shipped example config.
{
  echo "=== ./keel-run --version"
  ( builtin cd "$BUILD" && ./keel-run --version ); echo "EXIT=$?"
  echo "=== ./keel-run --help (head)"
  ( builtin cd "$BUILD" && ./keel-run --help 2>&1 | head -20 ); echo "EXIT=$?"
} > "$LOG/focus_keel_run_cli.log" 2>&1

cat "$SUMMARY"
