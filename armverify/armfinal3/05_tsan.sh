#!/usr/bin/env bash
# TSan subset on aarch64. ASLR must be off for the TSan mapping on 39-bit VA
# kernels, hence `setarch aarch64 -R`.
set -u
ROOT=/tmp/keel-af3
BUILD=$ROOT/build-tsan
LOG=$ROOT/logs
mkdir -p "$LOG"
rm -rf "$BUILD"
TARGETS="ring_test param_test graph_runner_health_test channel_auth_test"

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
} > "$LOG/tsan_configure.log" 2>&1

{
  echo "=== tsan build $(date -Is)"
  cmake --build "$BUILD" -j6 --target $TARGETS -- -k
  echo "TSAN_BUILD_EXIT=$?"
} > "$LOG/tsan_build.log" 2>&1

export TSAN_OPTIONS="halt_on_error=0:second_deadlock_stack=1:history_size=7:print_suppressions=0"
SUMMARY="$LOG/tsan_summary.txt"
: > "$SUMMARY"
for t in $TARGETS; do
  f="$LOG/tsan_$t.log"
  {
    echo "=== $t start $(date -Is) load=$(cut -d' ' -f1-3 /proc/loadavg)"
    if [ -x "$BUILD/$t" ]; then
      if command -v setarch >/dev/null 2>&1; then
        ( builtin cd "$BUILD" && setarch aarch64 -R "./$t" )
        echo "TSAN_RUN_EXIT=$?"
      else
        ( builtin cd "$BUILD" && "./$t" )
        echo "TSAN_RUN_EXIT=$?"
      fi
    else
      echo "TSAN_RUN_EXIT=NA (binary missing)"
    fi
    echo "=== $t end $(date -Is)"
  } > "$f" 2>&1
  rc=$(grep -oE 'TSAN_RUN_EXIT=[^ ]*' "$f" | tail -1)
  warns=$(grep -c 'WARNING: ThreadSanitizer' "$f" || true)
  fatal=$(grep -c 'FATAL: ThreadSanitizer' "$f" || true)
  echo "$t ${rc:-NA} tsan_warnings=$warns tsan_fatal=$fatal" >> "$SUMMARY"
done
cat "$SUMMARY"
