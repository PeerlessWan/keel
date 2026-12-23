#!/usr/bin/env bash
# Configure + build the soak target on RK3588 (scratch helper; -j4 per task rules).
set -u
src=/tmp/keel-rks
bld=$src/build
cmake -S "$src" -B "$bld" -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo 2>&1 | tail -8
echo '== build (ninja, -j4) =='
time cmake --build "$bld" --target soak_test -j4 2>&1 | tail -15
echo '== artifact =='
ls -la "$bld/soak_test"
file "$bld/soak_test"
