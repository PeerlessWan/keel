#!/usr/bin/env bash
# Full ctest, serial (-j1) to avoid cross-test interference on the shared Jetson.
set -u
ROOT=/tmp/keel-af
BUILD=$ROOT/build-arm
LOGS=$ROOT/logs
mkdir -p "$LOGS"
cd "$BUILD" || exit 2

echo "=== ctest -N ===" > "$LOGS/ctest_list.log"
ctest -N | tail -5 >> "$LOGS/ctest_list.log"

{
  echo "=== load before $(date -Is)"; cat /proc/loadavg
  echo "=== ctest start $(date -Is)"
  ctest --output-on-failure --timeout 1200
  echo "CTEST_EXIT=$?"
  echo "=== ctest end $(date -Is)"; cat /proc/loadavg
} > "$LOGS/ctest.log" 2>&1

grep -E 'tests passed|tests failed|Total Test time|CTEST_EXIT' "$LOGS/ctest.log" | tail -8
