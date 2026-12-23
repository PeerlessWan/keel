#!/usr/bin/env bash
# 本轮可跑的 as-measured 采集。超过 30 min 的项不跑。
set +e
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${KEEL_BUILD_DIR:-$ROOT/build/linux}"
OUT="${1:-/tmp/keel-measure-p0p1}"
mkdir -p "$OUT"
{
  date -Is
  uname -a
  nproc
  cat /proc/loadavg
  cat /proc/cmdline
} | tee "$OUT/start.txt"

bash "$ROOT/scripts/measure_round.sh" "$OUT/measure"
echo "MEASURE:$?" | tee "$OUT/measure.status"

if [ -x "$BUILD/gpu_dmabuf_test" ]; then
  "$BUILD/gpu_dmabuf_test" >"$OUT/gpu.txt" 2>&1
  echo "GPU:$?" | tee -a "$OUT/gpu.txt"
fi

if [ -x "$BUILD/lvis_sweep" ]; then
  if command -v taskset >/dev/null 2>&1; then
    taskset -c 0,1 "$BUILD/lvis_sweep" --plan quick >"$OUT/lvis_pin.txt" 2>&1
  else
    "$BUILD/lvis_sweep" --plan quick >"$OUT/lvis_pin.txt" 2>&1
  fi
  echo "LVIS_PIN:$?" | tee "$OUT/lvis_pin.status"
fi

if [ -x "$BUILD/lat_1mb" ]; then
  "$BUILD/lat_1mb" --plan smoke >"$OUT/lat_1mb_smoke.txt" 2>&1
  echo "LAT1MB:$?" | tee "$OUT/lat_1mb.status"
fi

if [ -x "$BUILD/keel_bench" ]; then
  : >"$OUT/jit_w3.txt"
  i=1
  while [ "$i" -le 5 ]; do
    echo "=== bench round $i ===" >>"$OUT/jit_w3.txt"
    "$BUILD/keel_bench" >>"$OUT/jit_w3.txt" 2>&1
    echo "BENCH_ROUND_${i}:$?" >>"$OUT/jit_w3.txt"
    i=$((i + 1))
  done
fi

ls -l "$BUILD"/libkeel.a "$BUILD"/libkeel_c.a "$BUILD"/libkeel_pal.a 2>/dev/null | tee "$OUT/lib_release.txt"

OSDIR="${TMPDIR:-/tmp}/keel-os-strip"
rm -rf "$OSDIR"
cmake -S "$ROOT" -B "$OSDIR" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_CXX_FLAGS_RELEASE="-Os -DNDEBUG" -DCMAKE_C_FLAGS_RELEASE="-Os -DNDEBUG" \
  -DKEEL_BUILD_TESTS=OFF >"$OUT/os_cfg.txt" 2>&1
echo "OS_CFG:$?" | tee "$OUT/os_cfg.status"
cmake --build "$OSDIR" --target keel_c --target keel_pal -j2 >"$OUT/os_build.txt" 2>&1
echo "OS_BUILD:$?" | tee "$OUT/os_build.status"
strip "$OSDIR"/libkeel_c.a "$OSDIR"/libkeel_pal.a 2>/dev/null
ls -l "$OSDIR"/libkeel.a "$OSDIR"/libkeel_c.a "$OSDIR"/libkeel_pal.a 2>/dev/null | tee "$OUT/lib_os_strip.txt"

{
  date -Is
  cat /proc/loadavg
} | tee "$OUT/end.txt"
echo DONE
