#!/usr/bin/env bash
# TSan 全量：独立构建目录，setarch aarch64 -R 关 ASLR 后包住整个 ctest
# （TSan/aarch64 在开 ASLR 时会报 unexpected memory mapping）。
set -u
R=/tmp/keel-arv
OUT=$R/logs
mkdir -p "$OUT"

cmake -S "$R" -B "$R/build-tsan" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
    -DKEEL_SANITIZERS=ON -DKEEL_SANITIZE=thread > "$OUT/tsan.configure.log" 2>&1
echo "configure_exit=$?  $(date +%T)"
grep -E 'sanitizers|build type|已注册' "$OUT/tsan.configure.log"

# 这棵树里 tests/lat_1mb.cc 在 -Werror 下编译不过（并发 agent 的新测试，与读屏障
# 无关）；用 -- -k 继续构建其余目标，后面 ctest 排除它。
cmake --build "$R/build-tsan" -j 6 -- -k > "$OUT/tsan.build.log" 2>&1
echo "build_exit=$?  $(date +%T)"
echo "warnings=$(grep -c -i warning "$OUT/tsan.build.log")"

setarch aarch64 -R true || echo "setarch_failed"
echo "### ctest start=$(date +%T) load=$(cut -d' ' -f1-3 /proc/loadavg)"
setarch aarch64 -R ctest --test-dir "$R/build-tsan" -E lat_1mb --output-on-failure \
    > "$OUT/tsan.ctest.log" 2>&1
echo "ctest_exit=$?  $(date +%T)"
tail -25 "$OUT/tsan.ctest.log"
