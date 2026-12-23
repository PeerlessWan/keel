# 49 · W5 混合负载抖动（M-JIT-02 / M-JIT-03）

> 平台：Linux（x86-64 / aarch64）。验证状态：未验证。最后同步：2026-12-16。
>
> 边界：**W5 本体一次都没跑。** 下面的数字全部是 M-JIT-01（4 KB @ 10 kHz）的旁证，
> 不能替代 W5；`jit_w5` 现有的输出是共享机上的失败/诊断，不是基线。
>
> **2026-12-16 复核（两条更正）**：
> 1. `jit_w5` **现在挂 ctest 了**，但挂的是 `--gate`（`keel_add_test(jit_w5 ARGS --gate
>    TIMEOUT 300)`）——它判的是“加载相对空载的 p95 放大倍数”，**不是** M-JIT-02 要的
>    p99.9 绝对值（[57 §3](57-test-calibration.md)）。
> 2. **W5 形状的负载已经跑过**（`--gate` 的加载档 = ctrl1k 1 kHz + 4 个背景忙线程），
>    实测空载 p95 5.455–8.144 µs / 加载 p95 5.739–8.184 µs，放大 **1.18×**
>    （[57 §3.4](57-test-calibration.md)）。所以“W5 一次都没跑”**不准确**；
>    准确的说法是“**p99.9 口径的 W5 从未正式测量**”——`--plan full --seconds 100
>    --rounds 3` 仍然没跑，`M-JIT-02` / `M-JIT-03` 因此仍是 UNMEASURED。
>
> 本篇状态因此保持**未验证**：它要回答的是正式口径，而 §2.3 的数字仍是旁证。

---

## 1. 这项要回答什么

1. 在 W5（1 kHz 控制环 + 4 个背景压力进程，64 B）下，控制环周期抖动的 **p99.9**
   是多少？目标 ≤ **100 µs**（`M-JIT-02`，阻断项）。
2. 满载相对空载的 p99.9 劣化比是多少？目标 ≤ **2**（`M-JIT-03`，阻断项）。
3. 劣化来自平台还是来自负载？x86 隔离核与 ARM SoC 的结论不能互相替代
   （[06 §2](06-roadmap.md)、[08 §4](08-performance.md) 都写的是“ARM 不承诺”）。
4. 抖动由哪一段支配：调度器回核、唤醒路径（自旋/通知/相位锁定）、还是环本身？

---

## 2. 现在有什么真实数据

### 2.1 W5 本体：未测

台账里 `M-JIT-02` 与 `M-JIT-03` 都是 **UNMEASURED**，只登记了目标条件：

| 条件 | 台账登记 |
|---|---|
| 架构 | x86_64（ARM SoC 不承诺） |
| 隔离 | `rt-isolated`：`isolcpus` + `nohz_full` + 独占核，IRQ 排除 |
| 优先级 | `SCHED_FIFO 80` |
| 负载 | 100% 背景负载，4 个 `stress-ng` 占非隔离核 |
| 样本 | ≥ 600,000（每档） |
| 测点 | 1 kHz 控制环（W5） |

来源：`metrics/measured.json`、[39 §5.2](39-metrics-ledger.md)、[19 §3.2](19-test-matrix.md)
（T-B-12 / T-B-13）。`jit02` agent 被打死，没有留下跑批日志。

### 2.2 有的只是 M-JIT-01 的四个点（不同负载，不能替代）

| 平台 | p99.9 | 样本 | 条件 | 判定 |
|---|---:|---:|---|---|
| x86-64 | **0.591 µs** | 999,975（5 轮中位） | load1 4.60–5.45；未隔离、`SCHED_OTHER` | PASS（目标 20 µs） |
| Jetson AGX Thor | **2.552 µs** | 999,965（5 轮中位） | load1 7.06→16.86；shared、`schedutil` | PASS |
| RK3588 | **35.624 µs** | 999,305（5 轮中位） | load 4.99→3.04；shared、`ondemand` | **FAIL** |
| Jetson AGX Thor | **60.8 µs** | 约 10^6，单次 | load1 ≈ 19；shared | **FAIL** |

来源：[39 §5.2](39-metrics-ledger.md)、[11 §4.1](11-metrics.md)、`metrics/measured.json`
（`M-JIT-01/x86-4kb-10khz`、`jetson-light-4kb-10khz`、`rk3588-4kb-10khz`、
`jetson-load19-4kb-10khz`）。

**为什么不能拿它当 W5**：M-JIT-01 测的是 4 KB @ 10 kHz 数据通道的相邻投递间隔；
W5 测的是 1 kHz 控制环在 4 个压力进程下的周期偏差。载荷、频率、拓扑、测点都不同。
同一台 Jetson 上“轻载 2.55 µs、load19 60.8 µs”已经说明**负载能把结论翻 24 倍**，
所以更不能把某一档直接外推到 W5。

### 2.3 `jit_w5` 工具已有，但只有失败/诊断输出

`tests/jit_w5.cc` 已实现 W5 拓扑（sensor 100 Hz → perception 50 Hz → control 100 Hz
→ ctrl1k 1 kHz，另加 10 kHz 数据通道 + N 个忙线程 + M 个内存延迟线程），构建目标是
`jit_w5`。

> **2026-12-16 复核：它已经挂上 ctest 了**，但只挂 `--gate` 这一种模式
> （`ARGS --gate TIMEOUT 300`，约 13 s）。`--plan full` 那种正式测量**仍然只手动跑**，
> 这也是 §2.1 的 p99.9 至今没有基线的原因。`--gate` 的判据、`[skip]` 语义与阳性对照
> 见 [57 §3](57-test-calibration.md)。

现有输出都不是基线：

| 运行 | 结果 | 来源 |
|---|---|---|
| TSan 全量（Jetson，共享机） | jitter p99.9 **2987 / 4938 µs** | [47 §4.3](47-arm-barrier-verify.md) |
| Release `--plan smoke`（load 5.2） | 8 个问题：sensor p999 **1742 µs**、control **549 µs**、ctrl1k **2980 µs** | [47 §4.3](47-arm-barrier-verify.md) |

两条都在共享机上，且第一条还带 TSan 的 5–20× 插桩；它们说明“工具能跑、会报问题”，
不说明 W5 的真实分位数。

---

## 3. 还缺什么

| 缺口 | 影响 | 需要什么条件 |
|---|---|---|
| W5 拓扑从未成跑 | M-JIT-02/03 没有分子 | 用 `jit_w5 --plan full` 或等价负载跑满 9 档 |
| 没有隔离测台 | 共享机上的 p99.9 不可复现 | `isolcpus` + `nohz_full` + 独占核 + `SCHED_FIFO 80` |
| 没有成对的空载/满载 | M-JIT-03 算不出来 | 同一二进制、同一机器，空载与满载各 5 轮 |
| 没有 ARM 的 W5 | 无法支撑“ARM 不承诺”这句话 | Jetson/RK3588 至少跑 `own` 档做参考，不进阻断门禁 |
| 工具阈值未校准 | 现在连 Release smoke 都会红 | 先决定“测量工具/门禁”的边界，再谈 FAIL |
| 没有分模态归因 | 不知道抖动来自调度还是唤醒路径 | 在 W5 下加 `spin` / `notify` / `phase` 对照 |

---

## 4. 怎么测（可执行）

```bash
# 0) 测台检查（x86；必须是隔离核，否则结果只能记 shared，不能当门禁）
cat /proc/cmdline        # 期望含 isolcpus=2-5 nohz_full=2-5 rcu_nocbs=2-5
lscpu | head -20
cat /sys/devices/system/cpu/cpu2/cpufreq/scaling_governor

# 1) 只构建测量工具
bash scripts/build_linux.sh --build --jobs 8 --target jit_w5

# 2) 全量 9 档：9 档 × 3 轮 × 100 s，约 45 min
./build/linux/jit_w5 --plan full --seconds 100 --rounds 3 > jit-w5-full.log 2>&1

# 3) 只跑最接近 catalog 的两档（控制环在隔离核，忙线程在非隔离核）
taskset -c 2-5 ./build/linux/jit_w5 --plan 0/0/iso,4/0/iso \
  --seconds 100 --rounds 3 > jit-w5-iso.log 2>&1

# 4) M-JIT-03：空载/满载成对，各 5 轮
./build/linux/jit_w5 --plan 0/0/iso --seconds 100 --rounds 5 > jit-w5-idle.log 2>&1
./build/linux/jit_w5 --plan 4/0/iso --seconds 100 --rounds 5 > jit-w5-loaded.log 2>&1

# 5) 抄机器可读行（不要手抄表格）
grep '^LEVEL ' jit-w5-full.log
```

**通过判据**：`M-JIT-02` p99.9 ≤ 100 µs；`M-JIT-03` 满载/空载 p99.9 比 ≤ 2；
每档样本 ≥ 600,000；报 3 轮中位数与最差一轮。**记录** `cat /proc/cmdline`、`load1`、
governor、`SCHED_FIFO` 实际值、是否有别的进程在跑。

**ARM 参考跑**：用 `--plan 4/0/own`（忙线程钉到保留核，模拟共享机）即可，只作为
“ARM 不承诺”的证据，不挂阻断门禁。

---

## 5. 结论

* W5 没测，`M-JIT-02` / `M-JIT-03` 仍是 **UNMEASURED**。
* 已知的四个数字是 M-JIT-01 的，**不得**写成“W5 抖动 0.59 µs”或“W5 抖动 2.55 µs”。
* 这是“混合关键性”主张最核心的一条证据缺口：没有它，只能主张“空载/轻载抖动”，
  不能主张“满载下仍有界”。
