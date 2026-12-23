# 33 · aarch64 全量验证（Jetson AGX Thor）

> 平台：Linux（aarch64，Jetson AGX Thor）。验证状态：部分验证。最后同步：2026-12-15。
> 说明：功能面 47/48；唯一失败已定案为测试自身缺陷，非产品问题。

> **版本锚点**：本轮结果对应 2026-12-15 **19:43** 推送到 `/tmp/keel-armj` 的那一版源码。此后 `include/keel/dp/ring_impl.h` 于 **19:50** 加入了读侧屏障（见 §4.4），所以 §4.4 记录的是**修复前**的机器码状态。功能面结论（§2、§5）不受影响；涉及 `torn` 计数与读侧屏障的断言需要在新版本上重跑对照。**修复后的重验见 [47 读侧屏障重验](47-arm-barrier-verify.md)**（机器码有 `dmb ishld`、无屏障副本可自然复现撕裂）。

> 为什么单开一篇：仓库里所有性能数字都来自 x86-64，而 **x86 的 TSO 内存模型会掩盖 ARM 上的 StoreStore / LoadLoad 重排**。`dp::Ring` 的 seqlock、`discovery` 的注册表槽位版本、`param` 的 slab 钉住，这三处的正确性论证在 x86 上都是"测不出来"的——只能在 aarch64 真机上验。本篇记录 2026-12-15 在 Jetson AGX Thor 上的一次 **Release 全量**跑批，以及围绕 ARM 的三条编译期前提的取证。

---

## 1. 环境与复现

| 项 | 值 |
|---|---|
| 机器 | `NVIDIA Jetson AGX Thor`（`nvpmodel` = **MAXN**；本轮**未绑核、未设 SCHED_FIFO**，见 §7） |
| 架构 / 内核 | aarch64 / `6.8.12-tegra`，Ubuntu 24.04.4 LTS，L4T R38.2 |
| CPU | 14 核（单 cluster），无 SMT |
| 内存 | 125 GB，swap 0 |
| `/dev/shm` | tmpfs 62 GB（远大于测试所需，**不是**限制因素） |
| 编译器 | **GCC 13.3.0**（与 x86 基线同版本，数字可比） |
| CMake | 3.28.3 |
| 构建类型 | `Release`，`-O2 -Wall -Wextra -Werror`，sanitizer **OFF** |
| 工作目录 | `/tmp/keel-armj`（隔离目录，未触碰 `/tmp/keel`） |

```bash
cmake -S /tmp/keel-armj -B /tmp/keel-armj/build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/keel-armj/build -j 6
ctest --test-dir /tmp/keel-armj/build --output-on-failure      # 串行 -j1
```

* configure：`keel: 已注册 48 个 ctest 测试`，`warnings-as-err = ON`，`sanitizers = OFF`。
* 编译：**0 warning / 0 error**（`grep -c -i warning` 构建日志 = 0），即 `-Werror` 在 aarch64 上同样干净。
* 全套：`Total Test time (real) = 164.96 sec`。

> **重要限定**：下面所有**时间**数字都是**高负载下**测得的，不能当性能基线（§6）。通过/失败**结果**与负载基本无关，可以当结论。

---

## 2. 全量结果：48 项，47 通过，1 失败

```
98% tests passed, 1 tests failed out of 48
Total Test time (real) = 164.96 sec
```

| # | 测试 | 秒 | 结果 | # | 测试 | 秒 | 结果 |
|---:|---|---:|---|---:|---|---:|---|
| 1 | ring_test | 0.11 | ✅ | 25 | cdr_test | 0.05 | ✅ |
| 2 | shm_ring_test | 0.01 | ✅ | 26 | health_test | 0.10 | ✅ |
| 3 | shm_rtt_test | 0.04 | ✅ | 27 | supervisor_test | 0.14 | ✅ |
| 4 | wakeup_test | 0.07 | ✅ | 28 | recorder_test | 0.21 | ✅ |
| 5 | borrow_test | 0.00 | ✅ | 29 | gateway_test | 0.01 | ✅ |
| 6 | borrow_shm_test | 0.21 | ✅ | 30 | clock_test | 0.13 | ✅ |
| 7 | loan_test | 0.20 | ✅ | 31 | let_test | 2.86 | ✅ |
| 8 | loan_xproc_test | 1.65 | ✅ | 32 | discovery_test | 0.52 | ✅ |
| 9 | **coalesce_test** | 3.02 | ❌ | 33 | qos_test | 0.00 | ✅ |
| 10 | borrow_bench | 0.03 | ✅ | 34 | budget_test | 0.00 | ✅ |
| 11 | scaling_test | 10.32 | ✅ | 35 | service_test | 0.21 | ✅ |
| 12 | lvis_inproc | 0.20 | ✅ | 36 | merger_test | 0.13 | ✅ |
| 13 | lvis_sweep | 6.53 | ✅ | 37 | fault_test | 0.03 | ✅ |
| 14 | ring_stress | 6.51 | ✅ | 38 | rt_test | 0.13 | ✅ |
| 15 | deployment_test | 0.01 | ✅ | 39 | capi_test | 0.01 | ✅ |
| 16 | context_test | 0.01 | ✅ | 40 | capi_runtime_test | 0.62 | ✅ |
| 17 | channel_test | 0.21 | ✅ | 41 | capi_param_abi_test | 0.06 | ✅ |
| 18 | e2e_test | 0.50 | ✅ | 42 | pipeline | 2.00 | ✅ |
| 19 | scheduler_test | 1.46 | ✅ | 43 | robot_app | 3.01 | ✅ |
| 20 | graph_test | 0.02 | ✅ | 44 | soak_test | 120.01 | ✅ |
| 21 | config_test | 0.01 | ✅ | 45 | leak_test | 0.30 | ✅ |
| 22 | metrics_test | 0.36 | ✅ | 46 | fuzz_e2e | 0.05 | ✅ |
| 23 | param_test | 0.30 | ✅ | 47 | fuzz_config | 0.38 | ✅ |
| 24 | idl_test | 0.00 | ✅ | 48 | fuzz_recorder | 2.20 | ✅ |

分标签耗时：`bench = 19.89 s`（4 个）、`fast = 15.88 s`（39 个）、`slow = 149.05 s`（9 个）、`soak = 120.01 s`（1 个）、`stress = 6.51 s`（1 个）、`fuzz = 2.64 s`（3 个）。

---

## 3. 唯一失败：`coalesce_test` —— 定案为**测试缺陷**，与 ARM 无关

### 3.1 实际输出（完整）

```
[child] mode=naive    handled=50000 wakeups=50000
[child] timeout: handled=34304
keel notify coalescing test: 100 kHz publish, 64 B, depth 256

mode       observed  signals   p50_us    p90_us    p99_us    max_us
naive      50000     50000     7.55      9.39      42.84     184.50
coalesce   34304     48527     7.06      9.05      136.74    1395.22

conditions: 2 processes, named semaphore, no affinity, Release
child exits: naive=0 coalesce=4
```

`main()` 仅在 `naive.child_exit == 0 && coal.child_exit == 0` 时返回 0（`tests/coalesce_test.cc:250`），子进程 `return 4`（唤醒超时）即判失败。

### 3.2 根因：退出条件只数 `kOk`，而 `kTorn` 也消耗一个序号

子进程（`tests/coalesce_test.cc:86-109`）：

```cpp
while (handled < kSamples) {                     // kSamples = 50000
    if (!sig->Wait(kTimeoutNs)) { ...; return 4; }
    sh->pending.store(0, std::memory_order_release);
    while (true) {
        if (ring.ReadNext(*me, ...) != ReadStatus::kOk) break;  // kTorn 也从这里 break
        ...; ++handled;
    }
}
```

而 `Ring::ReadNext` 在 kTorn 路径上**照常把 cursor 推进 1**（`include/keel/dp/ring_impl.h:405` 与 `:414`，均为**本轮锚定版本**的行号），`handled` 却不 +1。于是：

1. 读者每遇到一次撕裂就消耗一个 seq、少记一条成功；
2. 环被读空（`cursor == latest_seq == 50000`）后 `handled` 只到 `50000 − tears`；
3. `handled < 50000` 恒真 → 子进程阻塞在 `sem_wait`，等一个**写者永远不会再发布的**"第 N 条成功帧"；
4. 2 s 超时 → `return 4` → 判失败。

即 **`handled + torn == 50000`**。Jetson 上 `50000 − 34304 = 15696`，与该等式一致。**诚实标注**：Jetson 这轮的 `torn` 计数没有直接测（`coalesce_test` 不打印它），等式是在 **x86 插桩复现**里直接读出来的；Jetson 侧是按同一机制的算术推断，待 §3.3 的 `taskset` 插桩复跑确认。

**这不是丢唤醒，也不是丢数据**：
* `pal::Notifier` 是**计数**信号量（`sem_post` 累加，`notify_posix.cc:199`），`Wait` 对 `EINTR` 用同一绝对截止时刻重试（`:222-233`）——信号不会丢。
* `Ring::ReadNext` 遇到撕裂**推进 cursor**，读者不会卡在环里。
* 卡住的是**测试的退出判据**，不是数据通路。

### 3.3 决定性证据：x86（TSO）上 1 核 pinning 100% 复现

给测试副本加一行诊断（只打印 `ring.torn_count()`/`latest_seq()`，不改被测代码），在 16 核 x86-64 上跑：

| 场景 | naive | coalesce |
|---|---|---|
| 不 pin | `handled=50000` `torn=0` exit **0** | `handled=50000` `torn=0` exit **0** |
| `taskset -c 3` | `handled=49958` `torn=42` exit **4** | `handled=0` `torn=48112` exit **4** |

pin 到 1 核后**必定复现**，且失败尾部与 Jetson 完全同形（`[child] timeout` → `child exits: ...=4`）；`49958 + 42 = 50000` 精确闭合。

**x86 是 TSO，能在 x86 上复现就证明与内存序无关。** 触发条件只是"读者被饿到撕裂"（backlog ≥ 环深 256 → 槽位被覆盖 → `kTorn`），任何能让读者掉队的因素都会触发：CPU 争用、绑核、慢核。附带结论：`coalesce_test` **不能绑核跑**，naive 模式下 42 次撕裂就足以让它失败。

### 3.4 为什么产品侧是对的（对"丢唤醒"交错的反驳）

一种直觉的交错是"父 `fetch_add` 看到非 0 → 跳过 signal；子随后 `store(0)` → 那条消息永远不唤醒"。逐条反驳：

1. `pending > 0` 只可能来自某次 publish 的 0→1 跃变，而该跃变**一定**已经 post 过一个信号（`coalesce_test.cc:196`）。
2. 子进程的 `store(0)` **在 drain 之前**。若父在子的 `store(0)` 之前读到 1，则子的 drain 必然发生在 `store(0)` 之后、且在父的 publish 之后 → 那条消息会被 drain 看到；若父读到 0，则会 post。两条分支都不丢。
3. 唯一能让"父读到陈旧的 1"的情形是 `store(0)` 还压在 store buffer 里未传播——该窗口是纳秒级，**不可能**解释 2 s 的阻塞；实测阻塞原因已由 §3.2 的计数闭合给出。

另外：**产品里没有 coalescing 实现**——`include/` 与 `src/` 中 `coalesc` 零命中，只有计数信号量 + 环。该 `pending` 协议**仅存在于测试**。`notify.h:9-10` 也明确写了"本原语不含信号丢失防护，调用方必须先发布数据、再 Signal"。

产品里唯一的"合并唤醒"用法是 `Service::Call` 的 `wake_.Drain()`（`service.h:573`），顺序是 **先 `Drain()` 丢弃上一次已超时调用的残留计数，再 `PublishEx()` 发请求，最后才等响应**（`:573` → `:576` → `:590`）。这个顺序是对的：本次调用的响应信号只可能在 `Publish` 之后产生，因此不可能被这次 `Drain` 吃掉；上一笔的迟到响应即使误唤醒，也会被 `correlation_id` 过滤后 `continue`（`:602-605`），只是多醒一次。**所以产品的合并点没有丢唤醒风险**，与测试里那个 `pending` 协议不是一回事。

> 真正值得记进设计的教训：**不能只用一个 pending 标志做合并唤醒**。若"每次唤醒对应的读者进度"可能小于"写者在该唤醒周期内的生产量"（撕裂跳过就是这种情况），读者会永久掉队，且写者一停就再也没有唤醒。

### 3.5 建议修复

把撕裂也算作进度（最小改动，改测试不改产品）：

```cpp
for (;;) {
    const auto st = ring.ReadNext(*me, buf.data(), buf.size(), &seq);
    if (st == keel::dp::ReadStatus::kEmpty) break;
    if (st != keel::dp::ReadStatus::kOk) continue;   // kTorn：cursor 已推进，继续 drain
    ...
    ++handled;
}
```

或把循环条件改成 `observed + torn < kSamples`。**回归测试**：`taskset -c 3 ./coalesce_test`——现状 100% 失败，修好后应 100% 通过；不依赖负载，是免费的确定性回归。

### 3.6 修复已落地（2026-12-16，x86 复跑）

`tests/coalesce_test.cc` 的退出判据已按 §3.5 改为**进度**：

* 循环条件 `handled + torn < kSamples`；drain 循环遇 `kTorn` 不再当作结束
  （`ReadNext` 在 kTorn 路径已推进 cursor，`ring_impl.h:406/416`）。
* `naive` 模式同步修复：它原先也只数成功帧，单核下同样 100% 超时。
* 超时路径打印 `handled / torn / cursor / latest_seq / wakeups / pending`，并给出判定：
  `cursor < latest_seq` = 读者掉队（环里还有没读的帧）；`cursor == latest_seq` =
  旧判据在等一条不会发布的成功帧，不是丢唤醒。
* 主流程新增 `naive-1c` / `coalesce-1c` 两组"父子进程绑同一个核"的场景，把撕裂
  变成常态，作为不依赖外部负载的确定性回归。

x86（16 核）验证结果：

| 项 | 结果 |
| --- | --- |
| 不 pin，10 次 | 10/10 通过 |
| `taskset -c 3`，10 次 | 10/10 通过（修复前 4/4 场景全超时） |
| 全量 ctest | 52/52 通过（10:14，改动落地那一刻；此后共享树被其它 agent 并发改动，整树数字不再可判定） |

`taskset -c 3` 单次样本（`observed + torn` 精确闭合到 50000）：

```
naive        49861     139     50000     1.48      1.68      1789.99   2564.04
coalesce     49723     277     47460     1.48      1.62      1769.48   2563.73
naive-1c     49850     150     50000     1.47      1.58      1711.77   2569.40
coalesce-1c  49777     223     48114     1.48      1.59      1494.59   2563.39
[check] coalesce-1c  progress=50000   cursor=50000   latest_seq=50000   exit=0 closed
```

反例（只把循环条件回退成 `handled < kSamples`，其余不动）：`taskset -c 3` 下 4/4
场景立刻回到 `return 4`，且诊断证明是计数缺陷、不是丢唤醒：

```
[child] timeout: mode=naive handled=49861 torn=139 progress=50000 cursor=50000 latest_seq=50000 wakeups=50000 pending=0 affinity_cpus=1
[child] verdict: cursor == latest_seq == 50000, all published frames were consumed; waiting for a success frame that will never be published
child exits: naive=4 coalesce=4 naive-1c=4 coalesce-1c=4
```

注意：修复后"能跑满 50000"靠的是**进度闭合**，阴影帧（`torn`）仍然不进 `lat[]`，
所以延迟样本数（`observed`）在 `taskset` 下会略少于 50000，这是预期，不是丢数。

---

## 4. ARM 专项取证（任务书点名的三条 + 一条意外发现）

以下证据来自一个**只编译、不运行**的探针（`build/arm-probe/probe_static.cc`），`g++ -c -O2 -std=c++17 -Wall -Wextra` 零警告。探针中的 `static_assert` **与仓库内断言重复**，编过即为证明。

### 4.1 `std::atomic<uint64_t>` 在 aarch64 上 lock-free —— ✅ 成立

```cpp
static_assert(std::atomic<uint64_t>::is_always_lock_free);   // 编译通过
static_assert(std::atomic<uint32_t>::is_always_lock_free);
static_assert(sizeof(std::atomic<uint64_t>) == 8);
static_assert(alignof(std::atomic<uint64_t>) == 8);
```

为什么这条最要紧：若 64 位原子在 ARM 上退化成 `libatomic` 的**进程内**锁，跨进程共享的 `latest_seq` / `marks` 就**完全没有互斥**（两个进程各有一把锁），seqlock 直接失去意义。`dp/ring.h:99` 与 `metrics.h:399` 的断言正是为此存在。

### 4.2 `alignas(64)` 的 `ReaderSlot` —— ✅ 成立

```cpp
static_assert(alignof(dp::ReaderSlot) == 64);
static_assert(sizeof(dp::ReaderSlot) == 64);          // 恰好独占一条缓存行
static_assert(offsetof(dp::ReaderSlot, cursor)   == 0);
static_assert(offsetof(dp::ReaderSlot, lease_ns) == 8);
static_assert(offsetof(dp::ReaderSlot, state)    == 16);
static_assert(alignof(dp::RingHeader) == 64);
static_assert(offsetof(dp::RingHeader, latest_seq) == 24);
static_assert(offsetof(dp::RingHeader, writer_pid) == 64);
static_assert(sizeof(dp::RingHeader) <= 128);          // kHeaderSize
```

配合 `ComputeLayout` 的 4096 / 64 步进（`kReaderStride` / `kMarkStride` 均为 64 的整数倍），任何页大小的 aarch64 上每个读者槽位都独占缓存行，无假共享。段基址由 `mmap` 保证页对齐（`PageAlignedDeleter` 同样按 `kPageSize` 释放）。

### 4.3 seqlock 写侧屏障在 aarch64 上确实是 `dmb ish` —— ✅ 成立

写路径的反汇编（`ProbePublish`，`Publish` 被内联进来）：

```asm
b0:  orr  x0, x20, #0x1        ; (seq<<1)|1
b4:  str  x0, [x2]             ; marks()[idx] = 写入中      ← 普通 store（relaxed）
b8:  dmb  ish                  ; SeqlockWriteBarrier()      ← 关键：写屏障
...
d8:  bl   memcpy               ; 载荷
```

即"先把标记置为奇数 → `dmb ish` → 再拷载荷"在真机代码里是**逐条落实**的，不是只写在注释里。`BeginLoan` / `CommitLoan` 同样带 `dmb ish`（探针里各 3~5 条 barrier 指令）。

> 这条也顺带纠正一个容易搞错的预期：64 位原子量的 acquire/release 在 aarch64 上主要靠 `ldar` / `stlr`，**`dmb ish` 只出现在需要额外全屏障的地方**（seqlock 的奇偶标记两侧）。数 `dmb` 的个数不是判断屏障是否正确的有效方法。

### 4.4 arm-tsan 报告的读侧 LoadLoad 屏障缺口（本轮反汇编独立证实）

`Ring::ReadNext` 的尾段：

```asm
120: str  x4, [sp, #88]        ; 保存 before
12c: bl   memcpy               ; 载荷拷贝
140: ldar x0, [x0]             ; after = marks()[idx].load(acquire)
```

**两者之间没有任何 `dmb`**。`ldar` 的 acquire 语义只把**之后**的访问钉在后面，管不到**之前**的 `memcpy` 读——于是 `memcpy` 的读可以被重排到第二次标记读之后，尾部复验就会**漏检**撕裂（`after != before` 不成立，但载荷其实是半新半旧）。修法就是补 `keel::detail::SeqlockReadBarrier()`（`dmb ishld`），仓库里已经有这个封装。

注意方向：这是**漏检**（false negative），不是误报。它**不是**本次 `coalesce_test` 失败的原因（那个是 §3 的计数缺陷）；它是一条独立的、真机可证的 ARM 正确性缺口。

**当前状态（2026-12-15 19:50 之后）**：修复已落地，`ring_impl.h:375`（`ReadLatest`）与 `:411`（`ReadNext`）在 `SeqlockCopy` 之后、第二次 `marks` 读之前各插了一行 `keel::detail::SeqlockReadBarrier()`。上面这段反汇编是**修复前**的版本，保留它是为了留下"该缺口在真机机器码上确实存在"的证据；修好后的行为需要重跑确认（预期：`ring_test`/`shm_ring_test` 的 `torn` 计数不再可能漏检，撕裂计数在压力场景下可能上升）。

---

## 5. 任务书点名的 8 个测试：逐个结论

| 测试 | 结论 | 它在 ARM 上真正验证了什么 | 残余风险 |
|---|---|---|---|
| `ring_test` | ✅ 0.11 s | 单进程 seqlock：发布/读取游标、覆盖策略、loan 生命周期、撕裂检测 | 读侧缺 LoadLoad 屏障（§4.4）；撕裂检测对时序不敏感，**测不出**漏检 |
| `shm_ring_test` | ✅ 0.01 s | `shm_open` + `mmap` 段的布局校验、跨进程 attach、`magic` 可见性 | 极短（0.01 s），交叉进程窗口小 |
| `shm_rtt_test` | ✅ 0.04 s | 跨进程往返 + 唤醒路径在 aarch64 上可用 | **高负载下测的**，延迟数字不可用 |
| `loan_test` | ✅ 0.20 s | 两阶段写、Discard/Commit、与 Publish 交错的失效语义 | 无 |
| `loan_xproc_test` | ✅ 1.65 s | fork+execl 真两进程、半写、SIGKILL 后 `writer_pid`/`ClaimWriter` 接管 | 验证的是"能接管"，不是"长期不损坏" |
| `param_test` | ✅ 0.30 s | slab 双缓冲 + `readers` acq_rel 计数（`param.h:236-248` 论证的那套）；200 万次快照读 | 通过不能证明 ARM 上无窗；那套顺序的正确性靠 acq_rel 语义，x86 上测不出来 |
| `discovery_test` | ✅ 0.52 s | 注册表槽位 version 奇偶 + state CAS 的跨进程认领/回收 | 同上 |
| `soak_test` | ✅ 120.01 s | 2 分钟浸泡：存活、无泄漏、计数守恒 | 时长偏短；高负载下跑，尾部延迟不可用 |

**8/8 通过**。这是本次最重要的结果：**没有任何一个 ARM 专项测试失败**。

---

## 6. 负载与 `/dev/shm` 卫生（必须记录）

| 时点 | load1 | 说明 |
|---|---|---|
| 跑批前（19:43:58） | 0.51 | 机器空闲，`/dev/shm` 无 keel 残留 |
| ctest 开始（19:44:45） | **4.23** | 并行 agent 的 ASan/TSan/bench 已启动 |
| ctest 结束（19:47:30） | **12.67** | 14 核机器上同时有 ASan `soak_test`（514%）、`bench/runner`（248%）、TSan `loan_test` |

同期进程（`ps` 取证）：

```
1762451 514% /tmp/keel-armas/build/sanitize/asan/soak_test
1765406 248% /tmp/keel-bb/build/bench/runner --out .../calib-aarch64/run01.json --rounds 5
```

`/dev/shm` 残留：

* **本轮零残留**：`ls /dev/shm | grep -c keel_coal` = 0，失败路径也把段 clean 掉了（`coalesce_test` 的 `ShmSegment`/`Notifier` 析构正常）。
* 跑完后看到两个 `keel.ch.soak_4_*`，`fuser -v` 显示由**仍在运行的** ASan `soak_test`（PID 1762451）持有——**不是**本轮残留，勿误判为泄漏。

> 教训：在共享测试机上跑延迟类测试，**必须同时记录 load 与并发进程**，否则分位数无意义。本轮所有时间列都应读作"高负载下的上界"，不是能力上界。

---

## 7. 本轮没有覆盖的事（不要过度声明）

1. **没有跑 ASan/TSan**（另有专门 agent；`docs/30-sanitizers.md` 覆盖）。本轮的"通过"不含内存安全结论。
2. **性能基线没有建立**：本轮负载过高，`shm_rtt` / `lvis` / `scaling` / `soak` 的时间与分位数全部不可用，需空载重测。
3. **`coalesce_test` 的修复尚未落地**（只诊断，未改代码）。〔2026-12-16 更新：已按 §3.5 落地并在 x86 上验证，见 §3.6；aarch64 尚未复跑。〕
4. **§4.4 的读侧屏障缺口已在本轮跑完之后修复**（`ring_impl.h:375` / `:411`，19:50）。本轮 47/48 的功能结论仍成立，但任何涉及 `torn` 计数、读侧屏障的断言都需要在**新版本**上重跑对照；本轮的 `/tmp/keel-armj` 构建已经是过期二进制。
5. **RK3588（gcc 11.4）未在本轮覆盖**，`docs/22-posix-portability.md` 里的 41/41 是历史记录。
6. 32 位 ARM 与大端（s390x/ppc64 BE）仍未验证。
7. 本轮**未锁核、未设置 SCHED_FIFO、未关闭 schedutil**，因此不含任何实时性结论。

---

## 8. 复现命令

```bash
# 推代码到隔离目录（不要用 /tmp/keel，避免和其它 agent 抢）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target jetson -Dir /tmp/keel-armj -Push

# 配置 + 构建（-j 不超过 6）
powershell ... -Command "cmake -S /tmp/keel-armj -B /tmp/keel-armj/build -DCMAKE_BUILD_TYPE=Release && cmake --build /tmp/keel-armj/build -j 6"

# 全量（串行；先记 load）
powershell ... -Command "uptime; ctest --test-dir /tmp/keel-armj/build --output-on-failure"

# 单跑唯一失败项 + 确定性复现
powershell ... -Command "cd /tmp && /tmp/keel-armj/build/coalesce_test; echo exit=\$?"
powershell ... -Command "taskset -c 3 /tmp/keel-armj/build/coalesce_test; echo exit=\$?"
```

---

## 9. 结论

* aarch64 上 **48 项功能测试 47 通过**，唯一失败 `coalesce_test` 已由 x86 单核复现 + 计数闭合**定案为测试自身缺陷**（撕裂不计入退出条件），**不是** ARM 内存序问题，也**不是**产品缺陷。
* `coalesce_test` 的退出判据已修复（撕裂计入进度）并在 x86 上通过确定性回归；改动落地那一刻的全量 ctest 是 52/52（§3.6），此后共享树被并发改动，整树数字不再可判定。"与 ARM 内存序无关"的定案不变，aarch64 复跑留待下一轮。
* ARM 最危险的三条编译期前提（64 位原子无锁、`alignas(64)`、seqlock 写侧 `dmb ish`）**全部成立**，且已用编译器产出取证，而非仅靠注释。
* 真正需要修的 ARM 正确性缺口只有一条：`Ring::ReadNext` / `ReadLatest` 读侧缺 LoadLoad 屏障（§4.4），方向是**漏检撕裂**，与本次失败无关；该缺口已由 arm-tsan 在本轮之后修复（`ring_impl.h:375` / `:411`），待重跑确认。
* 性能类数字本轮**作废**，等空载重测。
