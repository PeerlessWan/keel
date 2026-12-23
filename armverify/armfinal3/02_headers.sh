#!/usr/bin/env bash
# scripts/check_headers.sh : every public header must compile standalone.
set -u
ROOT=/tmp/keel-af3
LOG=$ROOT/logs
mkdir -p "$LOG"
{
  echo "=== check_headers start $(date -Is)"
  bash "$ROOT/scripts/check_headers.sh" -v
  echo "HEADERS_EXIT=$?"
  echo "=== check_headers end $(date -Is)"
} > "$LOG/headers.log" 2>&1
grep -E '^  FAIL|^  ok|^OK:|^FAIL:|HEADERS_EXIT' "$LOG/headers.log" | tail -60
