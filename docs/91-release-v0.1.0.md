# 91 · Keel v0.1.0 发布说明

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-23。

本文是 **v0.1.0** 的对外发布说明。功能面以当前代码为准；指标判定以 `python tools/check_measured.py .` 与 `metrics/measured.json` 为准。环境不满足的测试退出 77，记 skip，不算通过。

工具链版本字符串已经是 `0.1.0`（`keel-run` / `keel-cli` / Python 包）。README 里曾经写过的 `v0.3` / `v0.4` 是文档漂移，不是另一次产品发布。

---

## 1. 版本范围

v0.1.0 是可运行的 Linux 中间件内核，不是认证产品，也不是性能达标声明。

| 项 | 口径 |
|---|---|
| 平台 | Linux x86-64（GCC 13.3）、Jetson aarch64、RK3588 aarch64（GCC 11.4） |
| 语言 | C++17 内核 + 稳定 C ABI；Python / Rust 只包 C ABI |
| 本轮验证 | 2026-12-23 功能冻结补齐后，x86 上回归用例通过，冒烟 `ctest -L fast` 通过。三机全量数字仍以 [90](90-p0p1-perf.md) 的 2026-12-23 记录为准 |
| 文档 | 现行说明与代码对齐；历史审计篇（12 / 22 / 81 等）保留当时原文 |

---

## 2. 功能（Feature）

### 2.1 数据面

- 共享内存 SPMC 环：定长槽、latest / queue / drop_oldest、跨进程订阅。
- 通道：`Publisher` / `Subscriber`，可选 `header`、`notify`、`hugepage`、`integrity`、`auth`、`encrypt`。
- 零拷贝：发布侧 `Loan`，读侧 `Borrow`。`encrypt` 与 Loan、帧认证互斥。
- 发现表 **v3**：`keel.disc` 登记布局、`notify`、`encrypt`。密钥不进表。旧版注册表打不开，升级后要先删残留段。
- 同步 RPC：每客户端一对请求/响应通道。`ctx.Call()` 的超时、权限、尺寸由部署图约束。
- 多源：`many: true` 加载期拒绝。多路对齐走 `Merger`。YAML `merge_from` 由输出通道所属进程在装配期创建 Merger，运行期循环 `Poll`。

### 2.2 部署与运行

- YAML 子集与行式 DSL 都进同一个 `GraphSpec`，再走 `deploy::Validate`。
- `keel-run`：`--print-plan`、`--profile`、`--process`、`--json`、插件、SIGINT 停机。
- Context 把部署图装成通道与服务。可选 `ContextOptions.discovery`：发布端登记，订阅端在租约内按名字等待。
- 相位调度、跨进程通道门控、LET、TT、`trigger: period|data`。
- Supervisor 降级链；时钟健康度接到 LET。

### 2.3 安全开关

- 槽位 CRC-32C（`integrity`），默认关。
- 帧认证 SipHash-2-4（`auth: mac32|mac64`），密钥由装配层注入，不进 YAML。
- 通道 `encrypt: aead` 与跨机 UDP 默认 AEAD：ChaCha20-Poly1305（RFC 8439）。核心不链接 OpenSSL。16 B 部署密钥经内部扩展成 32 B ChaCha 密钥。
- 缺 16 B 密钥 fail-closed。校验失败丢弃，不回退明文。

### 2.4 对外接口

- C ABI：`struct_size` 向后兼容。旧调用方尺寸不含追加字段时，行为与追加前一致。
- 追加字段：`header`、`notify`、`auth`、`integrity`、`encrypt`、`auth_key`、`encrypt_key`。
- `keel_subscriber_wait`：等待未读帧；`timeout_ns == 0` 只探测一次。
- Python / Rust 绑定只追加对应参数，不另做一套语言层语义。

### 2.5 加载期拒绝（保持）

- 多写者、`many: true`。
- 跨机同步 RPC（`E_RPC_CROSS_HOST`）。
- **同机跨进程同步 RPC**（`E_GRAPH_CROSS_PROCESS`）。同进程同步 `Call()` 仍可用。跨进程请改用异步请求/响应通道对。
- UDP `transient_local`、自研 gPTP：保持加载期拒绝或不做。

---

## 3. 本版修掉的缺陷（Defect）

这些是已经宣称、但实现或接线与宣称不符的项。

| ID | 宣称 | 修复前 | v0.1.0 |
|---|---|---|---|
| D-AEAD | `encrypt: aead` 是 AEAD | Channel 用 SipHash 密钥流 XOR + 8 B SipHash 标签；UDP 中继只追加 SipHash 标签，载荷仍是明文 | ChaCha20-Poly1305，密文 + 16 B tag。篡改、错钥丢弃。`gap_round2_test` 含 RFC 8439 向量 |
| D-MERGE | YAML `merge_from` 能汇聚 | Validate 接受，runtime / keel-run 不创建 Merger，下游等不到合成帧 | 输出通道所属进程创建 Merger，按 `merge_from` `AddInput`，运行期 `Poll`。汇聚输出不得再挂普通发布者 |
| D-MERGE-POLL | Merger 可先 Poll 再 AddInput | 空输入时首次 `Poll` 把 `started_` 钉死，之后 `AddInput` 永远失败 | 空输入不置 `started_` |
| D-DISC | 订阅端只凭名字 Open | 发现表无 `notify` / `encrypt`，notify 通道两端不一致则 Open 失败 | 注册表 v3 写入这两项 |
| D-CABI | C/Python/Rust 能打开已有通道开关 | `keel_channel_options` 只有到 `header`，也没有 wait | 向后追加开关与 `keel_subscriber_wait` |
| D-RPC | 同步 RPC 的进程边界在加载期说清 | 跨机已拒绝；同机跨进程只在客户端 `BuildSchedule` 失败，Validate 仍放行 | Validate 直接 `E_GRAPH_CROSS_PROCESS` |

---

## 4. 缺陷与问题（Bug）

### 4.1 本版已修

- AEAD 实现与 RFC 8439 向量不一致（Poly1305 初版未通过官方向量）——已换成 64 位实现，回归覆盖。
- C ABI 打开 `integrity` 通道后，`ReaderCursorAtOpen` 未带上 integrity/hugepage，构造 Ring 会 abort——已修。
- `keel_subscriber_wait(0)` 的探测语义与 `HasUnread()` 对齐。

### 4.2 已知未修（发布时仍在）

| ID | 问题 | 影响 | 现状 |
|---|---|---|---|
| K-GPU-FD | GPU fd 不能经 Channel 跨进程传递 | 跨进程 dma-buf / SCM_RIGHTS 无效 | `device_handle.h` 只保证同进程 mmap/fence。`gap_close_test` 仍把 `DeviceHandle` 当 POD 拷进环 |
| K-LOAN-KILL | Loan 持有中被 SIGKILL | 接管前半槽保持 writing | `loan_xproc_test` 覆盖接管后重写同一 seq；半槽窗口不单独立项 |
| K-DISC-V3 | 旧 `keel.disc` 与 v3 不兼容 | 升级后旧注册表打不开 | 刻意为之。先删 `/dev/shm/keel.disc` |
| K-RPC-XPROC | 同机跨进程同步 `Call()` 不再装配 | 旧示例若把服务端和客户端放在不同进程，Validate 失败 | 改到同一进程，或改异步通道对 |
| K-CLI-SHM | `/dev/shm/keel.disc` 是全局单例 | 同机并行两份 `cli_test` 会互相污染 | 测试约定串行使用该段 |

---

## 5. 性能（Performance）

本版**没有**把性能优化列为发布门槛。下列数字来自 2026-12-23 台账与 [90](90-p0p1-perf.md)，条件不满足 catalog 的只表示 as-measured。

| 项 | 结果 | 判定 |
|---|---|---|
| M-CMP-01 | x86 绑 cpu0/cpu1，600000 样本：Keel p99 30.321 µs，iceoryx2 p99 30.031 µs，比值 **1.0097** | 目标 0.85，**FAIL** |
| M-LAT-02 notify | 无 isolcpus 时跨进程 notify 尾延迟高于 15 µs 档 | **FAIL**（分档见 [31](31-latency-criteria.md)） |
| M-LAT-06 | `w4_e2e` 60 s，p99 2504 ns | as-measured，见台账 |
| M-JIT-02 | x86 30 s、4 忙等，p99.9 23.963 µs | as-measured PASS；非整档（无隔离核） |
| M-THR-01 / 02 | 15584619 msg/s；12.842 GB/s | 见台账 |
| M-LAT-05 | 同交换机 QUIC 1 KB p99 ≤ 250 µs | **UNMEASURED**。x86↔RK3588 UDP 往返 p50 约 90 ms，不是该口径 |
| M-ROB-04 | 72 h | **UNMEASURED**。2026-12-22 的 72 h 长跑在 1.69 h 停掉 |
| M-RES-04 | x86 `-Os`+strip 后 `libkeel_c.a` 0.448 MB | as-measured；aarch64 交叉 embedded 剖面未单独做 |

不主张：单跳延迟打赢 iceoryx2、未配隔离核时的 15 µs notify、跨机 250 µs QUIC、72 h 长稳通过。

---

## 6. 验证

以命令输出为准。

```bash
bash scripts/build_linux.sh --fast    # 冒烟：ctest -L fast
python tools/check_docs.py .
python tools/check_metrics.py .
python tools/check_measured.py .
```

2026-12-23 功能冻结补齐之后，x86 上：

- 本轮回归：AEAD、Merger、发现 / C ABI、跨进程同步 RPC 拒绝、Loan 跨进程，全部通过。
- 冒烟 `ctest -L fast`：通过。`gpu_dmabuf_test` / `quic_relay_test` / `rdma_relay_test` 因无 GPU 或无对端 skip。

三机全量 106/106 是 [90](90-p0p1-perf.md) 在冻结补齐**之前**的记录。本版发布说明不把那次全量重写成“冻结后已在三机复跑”。

---

## 7. 升级注意

1. 删掉旧 `/dev/shm/keel.disc`（发现表 v2 → v3）。
2. 打开 `encrypt` 或跨机 AEAD 时注入 16 B 密钥；缺钥拒绝创建，不降级明文。
3. 同步 RPC 的服务端与客户端必须在**同一进程**。`examples/full_stack.yaml` 里 `detector` 与 `tracker` 同属 `planning`。
4. C ABI 调用方若要使用新开关，把 `struct_size` 设为当前 `sizeof(keel_channel_options)`，并用 `keel_channel_options_init`。
5. `encrypt` 与 Loan、与 `auth` 不能同开。

---

## 8. 明确不做（本版）

- GPU fd 经 Channel 跨进程。
- 性能冲刺（notify 15 µs 档、M-CMP-01 0.85、跨机 90 ms、72 h）。
- 完整 rmw、DDS 厂商 PKI、SOME/IP ARXML、QNX 上机。
- `keel::Config`、每组件 ParamSet、完整 YAML 1.2。
- 多写者、跨机同步 RPC、自研 gPTP。
