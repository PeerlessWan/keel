#!/usr/bin/env bash
# 反汇编取证：干净 noinline 探针 + 真实二进制里的指令窗口。
set -u
R=${1:-/tmp/keel-arv}
INC=$R/include

g++ -std=c++17 -O2 -Wall -Wextra -I "$INC" -c "$R/armverify/probe.cc" -o "$R/probe.o" || exit 1
objdump -d --no-show-raw-insn "$R/probe.o" > "$R/probe.asm"

echo "===== ProbeReadLatest (inline body) ====="
sed -n '/ReadLatestEjPvmPm>:/,/^$/p' "$R/probe.asm" | sed -n '1,120p'
echo "===== ProbeReadNext (inline body) ====="
sed -n '/ReadNextEjPvmPm>:/,/^$/p' "$R/probe.asm" | sed -n '1,120p'

echo "===== dmb counts in real binaries ====="
for b in ring_test lvis_test lvis_sweep shm_ring_test ring_stress; do
    if [ -x "$R/build/$b" ]; then
        printf '%-14s dmb_total=%-3s dmb_ishld=%s\n' "$b" \
            "$(objdump -d "$R/build/$b" | grep -c 'dmb')" \
            "$(objdump -d "$R/build/$b" | grep -c 'dmb.*ishld')"
    fi
done

echo "===== memcpy -> next instructions in ring_test (look for dmb + ldar) ====="
objdump -d --no-show-raw-insn "$R/build/ring_test" | awk '
    /bl.*memcpy/ { n = 7; print "----"; print; next }
    n > 0 { print; n-- }' | head -80
