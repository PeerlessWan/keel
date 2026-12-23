#!/usr/bin/env bash
# One head-to-head round: Keel cmp_sweep/lvis, iceoryx2 ping-pong, Cyclone ddsperf.
# iceoryx2 official bench reports ping-pong average, not one-way p99.
set +e
OUT=${1:-/tmp/keel-h2h}
mkdir -p "$OUT"
{
  date -Is
  uname -m
  nproc
  cat /proc/loadavg
} | tee "$OUT/start.txt"

PIN_PUB=${KEEL_PIN_PUB:-0}
PIN_SUB=${KEEL_PIN_SUB:-1}
export KEEL_PIN_PUB="$PIN_PUB"
export KEEL_PIN_SUB="$PIN_SUB"
PIN_PREFIX=""
if command -v taskset >/dev/null 2>&1; then
  PIN_PREFIX="taskset -c ${PIN_PUB},${PIN_SUB}"
fi
echo "PIN pub=${PIN_PUB} sub=${PIN_SUB} load=$(cut -d' ' -f1 /proc/loadavg)" | tee "$OUT/pin.txt"

KEEL=${KEEL_BUILD:-/tmp/keel-test/build/linux}
if [ ! -x "$KEEL/cmp_sweep" ]; then
  echo "missing $KEEL/cmp_sweep" | tee "$OUT/error.txt"
  exit 2
fi
cd "$KEEL" || exit 2

echo "=== CMP_SWEEP ==="
./cmp_sweep --full > "$OUT/cmp_sweep.txt" 2>&1
echo "CMP:$?" | tee "$OUT/cmp.status"

echo "=== LVIS ==="
./lvis_sweep --plan quick > "$OUT/lvis.txt" 2>&1
echo "LVIS:$?" | tee "$OUT/lvis.status"

echo "=== W4 E2E ==="
if [ -x ./w4_e2e ]; then
  timeout 90 ./w4_e2e 60 > "$OUT/w4_e2e.txt" 2>&1
  echo "W4:$?" | tee "$OUT/w4.status"
else
  echo "SKIP need=w4_e2e" | tee "$OUT/w4_e2e.txt"
fi

echo "=== LVIS CROSS CATALOG ==="
if [ -x ./lvis_test ]; then
  LVIS_CROSS_SECONDS="${LVIS_CROSS_SECONDS:-600}"
  timeout 900 ${PIN_PREFIX} ./lvis_test --cross "$LVIS_CROSS_SECONDS" > "$OUT/lvis_cross.txt" 2>&1
  echo "LVIS_CROSS:$?" | tee "$OUT/lvis_cross.status"
else
  echo "SKIP need=lvis_test" | tee "$OUT/lvis_cross.txt"
fi

IOX=""
if [ -x /tmp/bake-src/iceoryx2/target/release/benchmark-publish-subscribe ]; then
  IOX=/tmp/bake-src/iceoryx2/target/release/benchmark-publish-subscribe
elif [ -x /tmp/iox-bench ]; then
  IOX=/tmp/iox-bench
fi
echo "=== IOX LVIS ==="
IOX_LVIS_BIN=""
export PATH="${HOME}/.cargo/bin:${PATH}"
IOX_CRATE=""
if [ -f /tmp/bake-src/iceoryx2/iceoryx2/Cargo.toml ]; then
  IOX_CRATE=/tmp/bake-src/iceoryx2/iceoryx2
elif [ -f "${HOME}/iceoryx2/iceoryx2/Cargo.toml" ]; then
  IOX_CRATE="${HOME}/iceoryx2/iceoryx2"
fi
REPO_FOR_IOX="$(cd "$KEEL/../.." && pwd)"
IOX_CAN_CARGO=0
if command -v cargo >/dev/null 2>&1 && [ -n "$IOX_CRATE" ] && [ -f "$REPO_FOR_IOX/tools/iox_lvis/Cargo.toml" ]; then
  # x86 的 cargo 能编 iceoryx2。RK 上 rustup 会自动同步，禁止调用。
  # Jetson 的 cargo 1.75 解析不了 iceoryx2 的 edition2024。ARM 只接受预编译二进制。
  if [ "$(uname -m)" = x86_64 ]; then
    IOX_CAN_CARGO=1
  fi
fi
if [ "$IOX_CAN_CARGO" = 1 ]; then
  sed "s|path = \"/tmp/bake-src/iceoryx2/iceoryx2\"|path = \"${IOX_CRATE}\"|" \
    "$REPO_FOR_IOX/tools/iox_lvis/Cargo.toml" > "$REPO_FOR_IOX/tools/iox_lvis/Cargo.toml.h2h"
  mv "$REPO_FOR_IOX/tools/iox_lvis/Cargo.toml.h2h" "$REPO_FOR_IOX/tools/iox_lvis/Cargo.toml"
  (cd "$REPO_FOR_IOX/tools/iox_lvis" && cargo build --release) > "$OUT/iox_lvis_build.txt" 2>&1
  if [ -x "$REPO_FOR_IOX/tools/iox_lvis/target/release/iox_lvis" ]; then
    IOX_LVIS_BIN="$REPO_FOR_IOX/tools/iox_lvis/target/release/iox_lvis"
  fi
fi
if [ -z "$IOX_LVIS_BIN" ] && [ -x /tmp/iox_lvis_rs ]; then
  IOX_LVIS_BIN=/tmp/iox_lvis_rs
fi
if [ -z "$IOX_LVIS_BIN" ] && [ -x "${HOME}/iox_lvis_rs" ]; then
  IOX_LVIS_BIN="${HOME}/iox_lvis_rs"
fi
if [ -n "$IOX_LVIS_BIN" ]; then
  timeout 900 ${PIN_PREFIX} env IOX_LVIS_SAMPLES="${IOX_LVIS_SAMPLES:-600000}" KEEL_PIN_PUB="$PIN_PUB" KEEL_PIN_SUB="$PIN_SUB" "$IOX_LVIS_BIN" > "$OUT/iox_lvis.txt" 2>&1
  echo "IOX_LVIS:$?" | tee "$OUT/iox_lvis.status"
elif [ -x "$KEEL/iox_lvis" ]; then
  "$KEEL/iox_lvis" > "$OUT/iox_lvis.txt" 2>&1
  echo "IOX_LVIS:$?" | tee "$OUT/iox_lvis.status"
else
  echo "SKIP need=iox_lvis" | tee "$OUT/iox_lvis.txt"
fi

echo "=== IOX ${IOX:-none} ==="
if [ -n "$IOX" ]; then
  {
    echo "LOAD:$(cut -d' ' -f1 /proc/loadavg)"
    for sz in 64 1024 65536 1048576; do
      echo "===== ipc $sz ====="
      timeout 180 "$IOX" --bench-ipc --payload-size "$sz" --iterations 1000000
      echo "RUN:$?"
    done
    echo "LOAD_AFTER:$(cut -d' ' -f1 /proc/loadavg)"
  } > "$OUT/iox.txt" 2>&1
else
  echo "SKIP need=iceoryx2" | tee "$OUT/iox.txt"
fi

echo "=== DDS ==="
if [ -x /usr/bin/ddsperf ]; then
  ddsperf -D 12 ping 1kHz > "$OUT/dds_ping.txt" 2>&1 &
  pingpid=$!
  sleep 1
  ddsperf -D 12 pong > "$OUT/dds_pong.txt" 2>&1
  echo "PONG:$?" | tee "$OUT/dds.status"
  wait "$pingpid"
  echo "PING:$?" | tee -a "$OUT/dds.status"
  ddsperf -D 20 pub size 16 > "$OUT/dds_pub.txt" 2>&1 &
  pubpid=$!
  sleep 2
  ./gap_d_peer_test > "$OUT/peer.txt" 2>&1
  echo "PEER:$?" | tee "$OUT/peer.status"
  kill "$pubpid" 2>/dev/null
  wait "$pubpid" 2>/dev/null
else
  echo "SKIP need=ddsperf" | tee "$OUT/peer.txt"
  echo "PEER:77" | tee "$OUT/peer.status"
fi

REPO="$(cd "$KEEL/../.." && pwd)"
if [ -f /opt/ros/jazzy/setup.bash ] || [ -f /opt/ros/humble/setup.bash ]; then
  echo "ROS_PRESENT" | tee "$OUT/ros.txt"
  if [ -x "$KEEL/keel-ros-bridge" ] && [ -f "$REPO/scripts/ros_listen_once.sh" ]; then
    bash "$REPO/scripts/ros_listen_once.sh" "$KEEL/keel-ros-bridge" > "$OUT/ros_bridge.txt" 2>&1
    echo "ROS_BRIDGE:$?" | tee -a "$OUT/ros.txt"
  fi
else
  echo "SKIP need=ros2" | tee "$OUT/ros.txt"
fi

echo "LOAD_END:$(cut -d' ' -f1 /proc/loadavg)" | tee "$OUT/load_end.txt"
date -Is | tee "$OUT/end.txt"
echo DONE
