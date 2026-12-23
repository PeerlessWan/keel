#!/usr/bin/env bash
# 本机 ROS 2 图对打：起一个 talker，再让 keel-ros-bridge --listen 订样本。
set -o pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BRIDGE="${1:-$ROOT/build/linux/keel-ros-bridge}"
if [ ! -x "$BRIDGE" ]; then
  echo "SKIP need=keel-ros-bridge"
  exit 77
fi
SETUP=""
if [ -f /opt/ros/jazzy/setup.bash ]; then
  SETUP=/opt/ros/jazzy/setup.bash
elif [ -f /opt/ros/humble/setup.bash ]; then
  SETUP=/opt/ros/humble/setup.bash
else
  echo "SKIP need=ros2"
  exit 77
fi
set +u
# shellcheck disable=SC1090
source "$SETUP"
set -u
timeout 30 ros2 topic pub /chatter std_msgs/msg/String "{data: hello-variable-length-sample}" --rate 10 >/tmp/keel-ros-pub.txt 2>&1 &
pubpid=$!
sleep 3
"$BRIDGE" --listen
rc=$?
kill "$pubpid" >/dev/null 2>&1 || true
wait "$pubpid" >/dev/null 2>&1 || true
exit "$rc"
