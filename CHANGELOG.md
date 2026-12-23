# Changelog

本文件记录对外发布。数字与判定以对应文档和校验命令为准，不把 skip 写成通过。

## [0.1.0] — 2026-12-23

首个对外版本。平台：Linux（x86-64 / aarch64）。完整说明见 [docs/54-release-v0.1.0.md](docs/54-release-v0.1.0.md)。

### 功能

- 自研共享内存数据面：SPMC 环、通道、Loan/Borrow、发现表、同步 RPC、Merger。
- 部署图、YAML 子集、`keel-run`、Context、相位调度、LET、Supervisor。
- 帧认证（SipHash-2-4）、槽位 CRC-32C、通道与跨机 ChaCha20-Poly1305 AEAD。
- C ABI 与 Python / Rust 绑定；C ABI 可打开 `notify` / `auth` / `integrity` / `encrypt`，并提供 `keel_subscriber_wait`。
- 发现表 v3：登记 `notify` 与 `encrypt`（密钥不进表）。订阅端可只凭名字 Open。
- `merge_from` 在运行期装配 Merger 并 Poll。
- 同机跨进程同步 RPC 在 `deploy::Validate` 加载期拒绝；异步请求/响应通道对保持可用。

### 缺陷修复

- 已宣称的 `encrypt: aead` 从 SipHash 密钥流 XOR + 8 B 标签改为真 AEAD（密文 + 16 B tag）。校验失败丢弃，缺钥 fail-closed。
- UDP 中继从“明文 + SipHash 标签”改为密文 + tag。
- Merger 空输入时首次 `Poll` 不再永久失效。
- 发现表与 C ABI 补上已落地的通道开关，避免订阅端只凭名字 Open 失败。

### 性能

- 本版不把性能优化当作发布门槛。台账数字见 [docs/53-p0p1-perf.md](docs/53-p0p1-perf.md) 与 `metrics/measured.json`。
- M-CMP-01 同口径比值 1.0097，目标 0.85，仍 FAIL。

### 已知缺口

- GPU fd 经 Channel 跨进程未做。
- 72 h 长稳未跑满；M-ROB-04 保持 UNMEASURED。
- 完整 rmw / DDS PKI / SOME/IP ARXML / QNX 上机未做。
