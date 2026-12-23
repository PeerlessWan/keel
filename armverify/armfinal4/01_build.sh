#!/usr/bin/env bash
# Whole-tree Release build with -Werror; `make -k` keeps going so every failing
# translation unit is listed in one pass.
set -u
ROOT=/tmp/keel-af4
BUILD=$ROOT/build-arm
LOG=$ROOT/logs
mkdir -p "$LOG"
rm -rf "$BUILD"

{
  echo "=== configure start $(date -Is)"
  cmake -S "$ROOT" -B "$BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DKEEL_WERROR=ON \
    -DKEEL_SANITIZERS=OFF \
    -DKEEL_BUILD_TESTS=ON \
    -DKEEL_BUILD_BENCH=ON
  echo "CONFIGURE_EXIT=$?"
  echo "=== configure end $(date -Is)"
} > "$LOG/configure.log" 2>&1

{
  echo "=== build start $(date -Is)"
  cat /proc/loadavg
  cmake --build "$BUILD" -j6 -- -k
  echo "BUILD_EXIT=$?"
  echo "=== build end $(date -Is)"
  cat /proc/loadavg
} > "$LOG/build.log" 2>&1

grep -E 'CONFIGURE_EXIT|BUILD_EXIT' "$LOG/configure.log" "$LOG/build.log" | tee "$LOG/build_result.txt"
echo "ERROR_LINES=$(grep -c 'error:' "$LOG/build.log" || true)"
echo "WARNING_LINES=$(grep -c 'warning:' "$LOG/build.log" || true)"
echo "TARGETS_OK=$(grep -c 'Built target' "$LOG/build.log" || true)"
echo "TESTS_DISCOVERED=$(ctest --test-dir "$BUILD" -N 2>/dev/null | grep -c 'Test *#')"
