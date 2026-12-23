#!/usr/bin/env bash
# 本轮 as-measured 采集。不对打。超过 30 min 的项不跑。
set -uo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${KEEL_BUILD_DIR:-$ROOT/build/linux}"
OUT="${1:-$ROOT/build/linux/measure-round}"
mkdir -p "$OUT"

run() {
    local name="$1"
    shift
    echo "==> $name"
    if "$@" >"$OUT/$name.txt" 2>&1; then
        echo "    ok"
    else
        echo "    exit=$?"
    fi
    tail -n 20 "$OUT/$name.txt" || true
}

run w4_e2e "$BUILD/w4_e2e" 60
run aot_cmp "$BUILD/aot_cmp" 200000
run fill_metrics "$BUILD/fill_metrics"
run jit_w5 "$BUILD/jit_w5" --plan 0/0/iso,4/0/iso --seconds 30 --rounds 1
run fault_matrix "$BUILD/fault_matrix_test"

if command -v perf >/dev/null 2>&1; then
    echo "==> perf_res"
    perf stat -e cycles,LLC-load-misses -o "$OUT/perf_res.txt" -- "$BUILD/fill_metrics" --quick \
        >/dev/null 2>&1 || true
    cat "$OUT/perf_res.txt" || true
else
    echo "==> perf_res skip: perf not installed"
fi

if [ -f "$BUILD/libkeel_c.a" ]; then
    ls -l "$BUILD/libkeel_c.a" | tee "$OUT/lib_size.txt"
elif [ -f "$BUILD/libkeel.a" ]; then
    ls -l "$BUILD/libkeel.a" | tee "$OUT/lib_size.txt"
fi

echo "==> done $OUT"
