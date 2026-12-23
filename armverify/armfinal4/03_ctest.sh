#!/usr/bin/env bash
# Full ctest, serial (-j1) so an unrelated neighbour cannot be blamed for a
# timing failure on the shared Jetson.
set -u
ROOT=/tmp/keel-af4
BUILD=$ROOT/build-arm
LOG=$ROOT/logs
mkdir -p "$LOG"
{
  ctest --test-dir "$BUILD" -N
} > "$LOG/ctest_list.log" 2>&1

{
  echo "=== load before $(date -Is)"
  cat /proc/loadavg
  echo "=== ctest start $(date -Is)"
  ctest --test-dir "$BUILD" --output-on-failure --timeout 1200
  echo "CTEST_EXIT=$?"
  echo "=== ctest end $(date -Is)"
  cat /proc/loadavg
} > "$LOG/ctest.log" 2>&1

grep -E 'tests passed|tests failed|Total Test time|CTEST_EXIT|\*\*\*Failed|\*\*\*Timeout|Not Run' "$LOG/ctest.log" | tail -40
