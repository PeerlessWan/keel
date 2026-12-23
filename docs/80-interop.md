# 80 · 互通对打

状态：本机回环已测。与 Cyclone DDS / Fast DDS / 真 ROS 2 图的对打在没有对端时必须跳过，不能记成通过。最后同步：2026-12-23。

vendorId 仍是占位 `01 F0`。对端日志里会看到它。这不是注册过的厂商号。

## 本机

```bash
# UDP：64 B 与 4 KB，丢包计数可见
./build/linux/gap_c_test

# 两个进程经回环转发，逻辑通道名相同、共享内存段名不同
./build/linux/gap_c_relay_test

# RTPS 会话对会话：尽力、可靠、大于 MTU、inline QoS
./build/linux/gap_d_test

# 没有 cyclonedds / fastdds 时打印 SKIP need=cyclonedds|fastdds，退出 77
# 二进制在场时会尝试收一个定长 topic；收不到则失败，不再跳过
./build/linux/gap_d_peer_test

# QUIC：可选构建。握手完成后 DATAGRAM 与一条双向流各 64 字节
cmake -S . -B build/quic -DKEEL_WITH_NGTCP2=ON
cmake --build build/quic --target quic_loop_test
./build/quic/quic_loop_test

# RDMA：有活动端口则读回 64 字节。没有设备、也没有 rdma_rxe 时退出 77
cmake -S . -B build/rdma -DKEEL_WITH_RDMA=ON
cmake --build build/rdma --target rdma_loop_test
./build/rdma/rdma_loop_test

# ROS 2 桥不链接 rclcpp。本机会话往返：
./build/linux/keel-ros-bridge --self-test
# 路由文件的类型名必须出现在 keel-gen --reflect 的 manifest 里
./build/linux/keel-ros-bridge --routes routes.txt --reflect reflect.json
# 绑定 UDP 7400 并发 SPDP。没有 ROS 2 对端时退出 77。对端在场时必须订到变长样本
./build/linux/keel-ros-bridge --listen

# SOME/IP。SD 端口常量 30490。测试用可配置的本机端口，避免占用假失败。
./build/linux/gap_f_test
./build/linux/keel-someip --self-test
```

## 对端

下面两条只在机器上已经装了对应示例时才跑。没装就保持退出码 77。装了但没有按 SEDP 读到的 topic/type 订到对端 16 字节定长样本，退出码是失败。只解析到任意 RTPS 包不算通过。

Cyclone DDS（本仓库验证时没有固定版本；用发行版的 `ddsperf`）：

```bash
ddsperf -D2 pub size 16
./build/linux/gap_d_peer_test
```

x86 上 `/usr/bin/ddsperf` 在场时，这条测试订到 `DDSPerfRDataKS` 的 16 字节样本并退出 0。

Fast DDS 同理，找 `fastdds` 示例里的定长 topic。类型必须是定长 POD。类型名从 `keel-gen --reflect` 的 `reflect.json` 来，不要手抄哈希。

ROS 2 图与上面的 RTPS 对打是同一条可选测试。没装 ROS 不算成功。`--listen` 在对端在场时必须订到变长样本；没订到样本不能记通过。2026-12-23：Jetson Jazzy 与 RK3588 Humble 都打出 `samples=1 ros=1 topic=rt/chatter type=std_msgs::msg::dds_::String_`。x86 无 ROS 2，退出 77。

## 测试机（aarch64）

2026-12-17 在 aarch64 测试机上跑过，不把 WSL 的结果算进这一遍：

- `quic_loop_test` 打印 `quic_dgram=64 quic_stream=64`，退出 0。默认构建的 `keel-run` 不链接 ngtcp2、wolfSSL、libmcap、libibverbs。
- `rdma_loop_test` 打印 `SKIP need=rdma`，退出 77。这台机器没有 RNIC，也加载不了 `rdma_rxe`。
- `keel-rec` 从 KEELREC 和一条已有通道段各写出两个分片。`keel rec --mcap` 写最小 MCAP（通道、原始字节、时间戳）。
- `type: pool` 的 `keel-run` 打出 `pool_rejected` 大于 0。后启动的 `--discovery` 进程打出 `uds_found=frames`。
- 两个 `keel-someip` 打出 `bad=1 unknown=1`。`examples/cabi_frame.py` 读回 64 字节。`bindings/rust` 的 `cargo build --offline` 通过。
- `gap_d_peer_test` 在当时没有 `ddsperf` 的那台 aarch64 机器上打印 `SKIP need=cyclonedds|fastdds`，退出 77。vendorId 仍是 `01 F0`。
- `172.30.2.34` 用 `rdma_rxe` 回环设备跑通 `rdma_bytes=64`。`172.30.3.55` 内核没有该模块，RDMA 仍是 `SKIP need=rdma`。这两台装上 `/usr/bin/ddsperf` 后，`gap_d_peer_test` 必须订到对端 16 字节样本才退出 0。

## 不要做的事

- 不要把 `rclcpp`、ngtcp2、wolfSSL、libmcap 或 rdma-core 链进 `keel` INTERFACE。
- 不要在 `channel.h` / `scheduler.h` / `let.h` 里包含套接字。
- `KEEL_WITH_NGTCP2` 与 `KEEL_WITH_RDMA` 默认 OFF。打开但找不到库时，CMake 失败。
