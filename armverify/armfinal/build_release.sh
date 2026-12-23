#!/usr/bin/env bash
# Whole-tree Release build with -Werror on aarch64.
# Never modifies the source tree; only writes under /tmp/keel-af/logs.
set -u
ROOT=/tmp/keel-af
BUILD=$ROOT/build-arm
LOGS=$ROOT/logs
mkdir -p "$LOGS"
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
} > "$LOGS/configure.log" 2>&1

{
  echo "=== build start $(date -Is)"
  cmake --build "$BUILD" -j6 -- -k
  echo "BUILD_EXIT=$?"
  echo "=== build end $(date -Is)"
} > "$LOGS/build.log" 2>&1

echo "CONFIGURE_EXIT=$(grep -o 'CONFIGURE_EXIT=[0-9]*' "$LOGS/configure.log")" | tee "$LOGS/result.txt"
echo "BUILD_EXIT=$(grep -o 'BUILD_EXIT=[0-9]*' "$LOGS/build.log")" | tee -a "$LOGS/result.txt"
echo "TESTS_REGISTERED=$(grep -oE '已注册 [0-9]+ 个 ctest 测试|registered [0-9]+ tests' "$LOGS/configure.log" | head -1)" | tee -a "$LOGS/result.txt"
