#!/usr/bin/env bash
# TSan build of three representative tests, run with ASLR disabled.
set -u
ROOT=/tmp/keel-af
BUILD=$ROOT/build-tsan
LOGS=$ROOT/logs
mkdir -p "$LOGS"
rm -rf "$BUILD"

{
  echo "=== tsan configure $(date -Is)"
  cmake -S "$ROOT" -B "$BUILD" \
    -DCMAKE_BUILD_TYPE=Release \
    -DKEEL_WERROR=ON \
    -DKEEL_SANITIZERS=ON \
    -DKEEL_SANITIZE=thread \
    -DKEEL_BUILD_TESTS=ON \
    -DKEEL_BUILD_BENCH=OFF
  echo "TSAN_CONFIGURE_EXIT=$?"
} > "$LOGS/tsan_configure.log" 2>&1

{
  echo "=== tsan build $(date -Is)"
  cmake --build "$BUILD" -j6 --target ring_test loan_xproc_test param_test -- -k
  echo "TSAN_BUILD_EXIT=$?"
} > "$LOGS/tsan_build.log" 2>&1

export TSAN_OPTIONS="halt_on_error=0:second_deadlock_stack=1:history_size=7:print_suppressions=0"
export ASAN_OPTIONS=""
for t in ring_test loan_xproc_test param_test; do
  {
    echo "=== $t start $(date -Is)"; cat /proc/loadavg
    setarch aarch64 -R "./$t"
    echo "TSAN_RUN_${t}_EXIT=$?"
    echo "=== $t end $(date -Is)"
  } > "$LOGS/tsan_$t.log" 2>&1
done

for t in ring_test loan_xproc_test param_test; do
  echo "$t: exit=$(grep -oE "TSAN_RUN_${t}_EXIT=[0-9]+" "$LOGS/tsan_$t.log" | tail -1) warn=$(grep -c 'WARNING: ThreadSanitizer' "$LOGS/tsan_$t.log")"
done | tee "$LOGS/tsan_summary.txt"
