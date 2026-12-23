#!/usr/bin/env bash
# scripts/check_headers.sh : every public header must compile standalone.
set -u
ROOT=/tmp/keel-af4
LOG=$ROOT/logs
mkdir -p "$LOG"
{
  echo "=== check_headers start $(date -Is)"
  bash "$ROOT/scripts/check_headers.sh" -v -j 6
  echo "HEADERS_EXIT=$?"
  echo "=== check_headers end $(date -Is)"
} > "$LOG/headers.log" 2>&1
grep -E '^  FAIL|HEADERS_EXIT|^OK:|^FAIL:' "$LOG/headers.log" | tail -60
echo "OK_COUNT=$(grep -c '^  ok' "$LOG/headers.log" || true)"
