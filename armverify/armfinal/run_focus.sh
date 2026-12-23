#!/usr/bin/env bash
# Focus set: concurrency / xproc / timing-sensitive tests, 2 clean passes each.
set -u
ROOT=/tmp/keel-af
BUILD=$ROOT/build-arm
LOGS=$ROOT/logs
mkdir -p "$LOGS"
cd "$BUILD" || exit 2
RE='^(ring_test|shm_ring_test|loan_xproc_test|param_test|discovery_test|fault_matrix_test|scheduler_test|graph_test)$'
{
  echo "=== load before $(date -Is)"; cat /proc/loadavg
  echo "=== focus start $(date -Is)"
  ctest -R "$RE" --repeat until-fail:2 --output-on-failure --timeout 1200
  echo "FOCUS_EXIT=$?"
  echo "=== focus end $(date -Is)"; cat /proc/loadavg
} > "$LOGS/focus.log" 2>&1
grep -E 'Test #|tests passed|tests failed|FOCUS_EXIT|Total Test time' "$LOGS/focus.log" | tail -40
