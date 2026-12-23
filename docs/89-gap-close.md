# 89 · 缺口关闭记录

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-23。

本篇记录 2026-12-22 这一轮按评审缺口补齐的行为、产品接线和可验收子集。测不到的指标保持未测，不把跳过写成通过。

## 1. 正确性

| 项 | 落地 |
|---|---|
| 二进制图 | 当前写出魔数 `KEELBIN3`，带 `discipline` 与 `poll_mode`。`KEELBIN2` 仍可加载。`KEELBIN1` 拒绝当完整图启动。`scheme_test` 覆盖 YAML → bin → Load 后字段与 `Validate` 一致 |
| 发现表 | `kRegistryVersion = 2`。表内带 `slot_bytes`、`header`、`integrity`、`auth` 模式、`hugepage`、三值 delivery。密钥不进表。`discovery_test` 覆盖 header+auth+integrity 仅凭名字 Open。旧版 `keel.disc` 打不开。`keel-cli ls --shm-dir` 只读该目录里的注册表 |
| 链截止期 | `chain_deadline_ns` 超时计数并丢帧，`Read` 不得返回 `kOk`。见 `gap_fill_test` |
| Borrow | 钉槽契约：先钉槽再复核。latest 回绕碰到钉槽返回 `kFull`。`kDropOldest` 与钉槽后的 latest Borrow 允许共存 |

## 2. 产品路径

- 部署 `overrun_policy`：`count` / `report` / `abort`，映射进调度配置。`kAbort` 停机，`kReport` 进 Supervisor。
- Runtime 采样 `clock_health::ClockHealth`，映射到 LET 的 `LetClockState`。只有 `kUncertain` / `kStalled` 拒发。
- `keel-run --lock-memory` 与部署开关调用已有 `LockProcessMemory`。失败只警告。
- 跨进程边走 `CrossProcessMode::kChannelGate`。无 waiter 时加载失败。
- `type: pool` 构造 `WorkPool`。phase / LET 仍单线程。队列满拒绝并计数。`Stats()` 合并 pool 组件。
- 部署 `discipline: immediate|let|tt`。TT 走静态时隙。`let → tt` 未对齐则加载期拒绝。
- `dedicated` 执行器 `poll_mode: adaptive|block|spin`。`pool` 禁止忙等。
- 跨进程门控走通道 `WaitNotify`，不再固定 50 µs 轮询。
- `GraphRunner` 接上 `overrun_policy` 的 count/report/abort。
- 读者挂接先进入 `attaching`，写完 lease 再标 `attached`。`lease_ns==0` 不当成过期。

## 3. 能力子集

| 编号 | 本轮范围 |
|---|---|
| F10 | `TimeDomain` + `CLOCK_TAI`。不自研 gPTP。无 PHC 时回退 TAI |
| F01 | 跨进程 LET 仅在 `time_base: tai` 且 ClockMonitor 可用时放行。`TryTaiNs` 失败不回退 monotonic。共享 `keel.let.epoch`。谐波多周期落地。同拍组合环仍 `E_CYCLE`；跨帧 LET 反馈环警告 `W_LET_FEEDBACK_LOOP` 并写出 ΣL |
| F03 | UDP 中继事件驱动。跨机剖面默认 AEAD，缺 `KEEL_UDP_KEY` fail-closed。本机 SHM 默认不加密。QUIC 默认校验证书与 SNI。RDMA 缓冲 65536。`ITransport` 不进 `Channel` 热路径 |
| F04 | ROS 桥 `--listen` 订变长用户 DATA，SEDP QoS 不兼容拒绝匹配，服务 topic 映射到请求/响应通道。DDS Security：无证书保持 PSK，有证书走派生钥子集。真 DDS 对端缺席退出 77 |
| F07 | C ABI 补 `drop_oldest` / `header` 布局。`ReaderCursorAtOpen` 用 `SlotBytes` |
| F08 | `DeviceHandle` 传 fd 后可 `mmap`、校验世代、等 fence。无设备退出 77 |
| F11 | 跨机图上的同步 RPC 加载期拒绝 |
| F12 | 读路径按序号做新鲜性。`KEEL_SAFETY` 给目标加宏；`-fno-exceptions` 只加在 `keel_pal` 与 `keel_net`。`keel_c` 仍用异常做错误边界 |
| F06 | 保持单写者拒绝。多源走 Merger |
| F13 | `keel rec --mcap` 写最小 MCAP。KEELREC 保留。`keel-trace` 导出通道头时间戳 |
| F14 | `bindings/python` 用 ctypes 包 C ABI。Rust 绑定补 loan/borrow/scheduler/param。`keel-gen --aot` / `--rust`。QNX PAL 骨架在 `src/pal/qnx/`，无 SDP 未上机 |

x86 上 `gap_d_peer_test` 在 `/usr/bin/ddsperf` 在场时订到 `DDSPerfRDataKS` / `KeyedSeq` 的 16 字节样本。

## 4. 本轮测量

数字以 `metrics/measured.json` 为准。条件不满足 catalog 的，verdict 只表示 as-measured。

| 项 | 结果 |
|---|---|
| 基线 | 改代码前 x86 101 项里 12 失败；RK3588 101 项里 13 失败。Jetson 基线跑到 `soak_test` 时机器重启，`/tmp` 被清空，剩余项没有记完 |
| M-THR-03 | x86 16 核、RK3588 8 核都跑不到 16 读者（测试要求读者数+2 个核）。保持 UNMEASURED |
| M-ROB-05 | x86 `cmp_sweep --full` 60 s：头 p99 95.693 µs，尾 p99 69.693 µs，比值 0.728。双流水线隔离比值 0.504。as-measured PASS，非整档 |
| M-LAT-05 | 默认构建无 ngtcp2。x86↔RK3588 1 KB UDP 往返 p50 90.0 ms、p99 424.7 ms。保持 UNMEASURED |
| M-CMP-01 | x86 同口径 600000 样本：Keel p99 30.549 µs，iceoryx2 p99 30.479 µs，比值 1.0023。目标 0.85，as-measured FAIL。未绑同一对核，过程 load 未全程记录 |
| M-JIT-01 复测 | RK3588 五轮中位 p99.9 **0.544 µs**；x86 五轮中位 **2.480 µs**。旧 FAIL 记录仍在台账 |
| 1 MB 复测 | publish-copy L_vis p99 中位 79.84 µs；loan-spin L_vis 0.78 µs；publish L_full 152.09 µs 仍 FAIL；loan 拷出 L_full 74.60 µs |
| notify | `lvis_sweep --plan quick` 的 sem/diff/1ms p99 为 24.57 µs。单轮，不改台账结论 |
| 隔离核 | 三台机器 cmdline 都没有 isolcpus。不声称 15 µs notify 档已测 |
| 72 h | RK3588 于 2026-12-22 11:54:12 +08:00 启动，13:35:35 停掉，已跑 1.69 h。未满 72 h，M-ROB-04 保持 UNMEASURED |
| 本轮补测 | x86 `scripts/measure_round.sh` 跑了 `w4_e2e`、`aot_cmp`、`fill_metrics`、`jit_w5` 30 s、`fault_matrix_test`。新记录追加在台账，条件偏差标 blocking。M-LAT-05 仍无同构 x86 对端。M-RES-02 的 `perf stat` 本轮没有写出计数。M-RES-04 仍缺 embedded `-Os`+strip 剖面。M-ROB-01 要 8 h，本轮跳过。RK3588 `soak_test --minutes 30` PASS：1800 s、17999978 帧、torn=0。72 h 跳过，M-ROB-04 保持 UNMEASURED |

## 5. 同机对打

### 5.1 同口径 M-CMP-01（2026-12-22 16:25–16:48 +08）

口径：64 B、1 kHz、notify、单向 L_vis p99、各 600000 样本。数字进 `metrics/measured.json` 的 `M-CMP-01/x86-lvis-iox-600k-20261222`。

| 机器 | Keel `lvis_test --cross 600` p99 | iceoryx2 `iox_lvis` p99 | 比值 | 判定 |
|---|---|---|---|---|
| x86 | 30.549 µs（p50 21.118，p99.9 101.898，torn=0） | 30.479 µs | 1.0023 | 目标 0.85，as-measured FAIL |
| RK3588 | 134.748 µs（p50 7.000，torn=0） | skip：本轮不在 RK 上调用 cargo/rustc | — | 同口径对照缺席，记 skip |
| Jetson | 400.255 µs（起始 load 20.50，板上常驻负载，torn=0） | skip：重启后 iceoryx2 crate 不在，且 h2h 只在 x86_64 上 cargo | — | 同口径对照缺席，记 skip |

iceoryx2 官方 `benchmark-publish-subscribe` 仍报 ping-pong 平均：x86 64 B IPC 375 ns，RK3588 832 ns。该数字不是 M-CMP-01。

### 5.2 较早一轮 ping-pong 对照（2026-12-22 13:37）

口径按 [11 §5](11-metrics.md)：Keel 报单向 L_vis p99；iceoryx2 官方 bench 报 ping-pong 平均延迟；Cyclone `ddsperf ping/pong` 报往返，不除以 2。三套数字不能直接相除。`cmp_sweep` 因 16 读者需要 18 核而退出 77，其余行仍打印。

| 机器 | 条件 | Keel 64 B 跨进程自旋 p99 | iceoryx2 IPC 64 B 平均 | Cyclone 往返 12 s 末行 | 互通 |
|---|---|---|---|---|---|
| x86 | 16 核，起始 load 0.17 | `lvis` spin/diff/1ms **0.46 µs**；`cmp_sweep` 64 B xproc p99 7.293 µs | 370 ns | 50% 10.126 µs，99% 35.740 µs | `gap_d_peer_test` 订到 16 B，退出 0 |
| RK3588 | 8 核，起始 load 1.36 | spin/diff/1ms **0.29 µs** | 837 ns | 50% 109.811 µs，99% 288.455 µs，有 ping timeout | 订到 16 B，退出 0 |
| Jetson | 14 核，起始 load 17.52，板上有常驻 `mainboard` | spin/diff/1ms p99 0.69 µs，p99.9 5867 µs | 769 ns | 无 `ddsperf`，peer 退出 77 | 当时 ROS 2 Jazzy 在场，尚未订到用户样本 |

iceoryx2 在 1 MB 上仍报亚微秒平均，因为它走零拷贝 ping-pong，不是 Keel 的 L_full 拷贝路径。

### 5.3 ROS 2 真图

`scripts/ros_listen_once.sh`：先 `ros2 topic pub /chatter std_msgs/msg/String`，再 `keel-ros-bridge --listen`。成功要求 ROS 在场且 `samples>0`，否则 77。

| 机器 | 结果 |
|---|---|
| Jetson Jazzy | `keel-ros-bridge listen spdp=1 sedp=1 samples=1 ros=1 topic=rt/chatter type=std_msgs::msg::dds_::String_` |
| RK3588 Humble | 同上成功行 |
| x86 | 无 ROS 2，skip 77 |

本轮 RK / Jetson h2h 还跑了 `lvis_sweep --plan quick` 与 `w4_e2e` 60 s。RK `gap_d_peer_test` 订到 16 B。Jetson 无 `ddsperf`，peer 退出 77。

## 6. 全量回归

以 `bash scripts/build_linux.sh` 的 ctest 汇总为准。2026-12-23 的三机结果见 [90](90-p0p1-perf.md)。下面保留 2026-12-22：

| 机器 | 结果 |
|---|---|
| x86 | ROS/ACK 修复后 105/105，ctest 306.22 s。`scaling_test` / `cmp_sweep` / `udp_pair` / `iox_lvis` / `quic_relay_test` / `rdma_relay_test` 等环境项 skip。`xproc.sh --env all`：180/180，fail=0，torn=0，leak=0。Debug + ASan/UBSan 全量 105/105（2026-12-22 18:50–18:56 CST），`cli_test` 通过。`KEEL_SAFETY` 构建可编译，`fault_test` 通过。可选 RDMA 构建下 `rdma_relay_test` 打印 `rdma_relay=ok`。`perf stat` 因 `perf_event_paranoid=4` 且无免密 sudo，M-RES-02 保持 UNMEASURED |
| RK3588 | 当前树 105/105，ctest 384.69 s。skip 同上。`xproc.sh --env all`：180/180，fail=0，torn=0，leak=0。Debug + ASan/UBSan 全量 105/105（2026-12-22 20:47–21:18 CST，ctest 1818.94 s）。skip 仍为 `scaling_test` / `cmp_sweep` / `udp_pair` / `iox_lvis` / `quic_relay_test` / `rdma_relay_test`。`clock_test` 在 sanitizer 下跳过 50 ms teardown 窗口；`cli_test` 通过（671.18 s）；`phase_test` 通过（`next(+2ms) late=2`）。LastTest.log 里唯一的 AddressSanitizer SEGV 来自 `datapath_harden_test` 故意写只读页。同口径 iceoryx2 本轮 skip：禁止在 RK 上调用 cargo/rustc |
| Jetson | 105/105，ctest 310.61 s。另 skip `gap_d_peer_test`。工作目录 `/home/nvidia/keel-test`。`xproc.sh --env all`：180/180，fail=0，torn=0，leak=0。Debug + ASan/UBSan 全量 105/105（2026-12-22 19:31–19:43 CST）；`phase_test` / `cdr_test` / `gateway_cdr_test` 在 sanitizer 下跳过被插桩放大的墙钟与吞吐门槛。同口径 iceoryx2 本轮 skip：板上 cargo 1.75 解析不了 iceoryx2 的 edition2024 |

对端缺失退出 77 记 skip。

## 7. 仍然闭合不了的项

- RK3588 时钟步进约 291 ns 的量化。
- 1 MB 拷贝路径受内存带宽支配。Loan 仍是正路。
- 完整 DDS Security PKI、SOME/IP ARXML、真 QNX 上机。ROS 2 `--listen` 已在 Jetson Jazzy 与 RK3588 Humble 订到 `/chatter` 用户样本。QoS 映射、变长与服务子集见 [90](90-p0p1-perf.md)。
- 未配隔离核时的 15 µs notify 承诺。
- 72 h 未跑满前的 M-ROB-04；8 h 的 M-ROB-01 本轮跳过。
- M-CMP-01 同口径已测。2026-12-22 比值 1.0023；2026-12-23 绑核复测比值 1.0097，见 [90](90-p0p1-perf.md)。目标 0.85，仍 FAIL。RK / Jetson 同口径 iceoryx2 skip。
- ASIL 第三方认证不能宣称。
