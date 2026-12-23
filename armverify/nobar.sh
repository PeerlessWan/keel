#!/usr/bin/env bash
# 把已推送的树复制成「去掉读侧屏障」的对照组，构建同一套二进制与探针。
# 只动 /tmp 下的副本，仓库里的产品代码不动。
set -u
SRC=${1:-/tmp/keel-arv}
DST=${2:-/tmp/keel-arv-nobar}

rm -rf "$DST"
cp -a "$SRC" "$DST"
rm -rf "$DST/build" "$DST/probe.o" "$DST/probe.asm" "$DST/logs"
sed -i '/keel::detail::SeqlockReadBarrier();/d' "$DST/include/keel/dp/ring_impl.h"

echo "== barrier call sites after removal =="
grep -n 'SeqlockReadBarrier' "$DST/include/keel/dp/ring_impl.h" || echo "(none)"
echo "== diff vs source (should be exactly the two lines) =="
diff -u "$SRC/include/keel/dp/ring_impl.h" "$DST/include/keel/dp/ring_impl.h"

cmake -S "$DST" -B "$DST/build" -DCMAKE_BUILD_TYPE=Release > "$DST/configure.log" 2>&1
echo "configure_exit=$?"
cmake --build "$DST/build" -j 6 --target ring_test lvis_test lvis_sweep > "$DST/build.log" 2>&1
echo "build_exit=$?"
grep -c -i warning "$DST/build.log"

g++ -std=c++17 -O2 -Wall -Wextra -I "$DST/include" -c "$DST/armverify/probe.cc" -o "$DST/probe.o" || exit 1
objdump -d --no-show-raw-insn "$DST/probe.o" > "$DST/probe.asm"
echo "===== ProbeReadLatest (NO barrier) ====="
sed -n '/ReadLatestEjPvmPm>:/,/^$/p' "$DST/probe.asm" | sed -n '1,120p'
echo "===== ProbeReadNext (NO barrier) ====="
sed -n '/ReadNextEjPvmPm>:/,/^$/p' "$DST/probe.asm" | sed -n '1,120p'
echo "== dmb in nobar ring_test =="
objdump -d "$DST/build/ring_test" | grep -c 'dmb'
