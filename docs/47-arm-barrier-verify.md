# 47 · aarch64 读侧屏障（`dmb ishld`）重验

> 平台：Linux aarch64（Jetson AGX Thor，14 核）。验证状态：部分验证（**读路径已验证**，边界见 §8；单平台、单机，所以整篇不记「已验证」）。最后同步：2026-12-15 21:20。
>
> 对象：`include/keel/dp/ring_impl.h` 第 375 行（`ReadLatest`）与第 411 行（`ReadNext`）在
> `SeqlockCopy` 之后、第二次 `marks` 读之前补上的 `keel::detail::SeqlockReadBarrier()`。
>
> 版本锚点：2026-12-15 20:31 推送到 `/tmp/keel-arv` 的工作树。**[33 §4.4](33-arm-verification.md) 里的
> 反汇编是修复前的**，本篇给出修复后同一段函数的机器码，以及一个能**在 60 秒内自然复现漏检**的压力测试（无屏障副本：40 / 159 次；修复后：0 次）。

---

## 0. 结论

| 项 | 结果 | 证据强度 |
|---|---|---|
| `ReadLatest` / `ReadNext` 在 `memcpy` 之后、`ldar` 之前 | **有 `dmb ishld`** | 指令级（§2） |
| 去掉那两行后同一段代码 | 无 `dmb`，`bl memcpy` 后直接 `ldar` | 指令级对照（§2.3） |
| Release 全量 ctest | **空载 50/50 通过**；加载时 49/50（`phase_test` 因 load 10 失败，空载复跑通过，§3） | 机器实测 |
| TSan 全量 | 52 项 50 通过、**0 条 TSan 报告**；2 个失败都是并发新增测试自身的问题（Release 下同样失败，§4） | 机器实测 |
| `dmb ishld` 成本（lvis_test 进程内 1 KB） | p50 **92.0 ns → 83.4–83.8 ns**，即 **+8.4 ns / 次**（+10%）；两个会话 10/10 轮一致 | 交替 A/B（§5） |
| 六模态 `--plan final`（修复前 vs 后） | 无回归可分辨；跨进程 p99 由唤醒/调度支配（§6） | 同机交替 A/B |
| 能抓住该 bug 的压力测试 | **能**：去掉屏障 2×60 s 出现 40 / 159 次「复验通过但载荷撕裂」；修复后 3×60 s、5.1 亿帧为 0 | 反例级（§7） |

一句话：**修复在机器码上确实落地，并且是必要的**——不是"理论正确性补丁"。

---

## 1. 环境与负载

| 项 | 值 |
|---|---|
| 机器 | NVIDIA Jetson AGX Thor，aarch64，14 核（Linux 报 `CPU part 0xd83`，max 2.601 GHz，无 SMT） |
| 内核 | `6.8.12-tegra`（Ubuntu 24.04.4 LTS / L4T R38.2） |
| 编译器 | GCC 13.3.0；CMake 3.28.3 |
| 构建 | Release，`-O2 -Wall -Wextra -Werror`，sanitizer OFF，**0 warning** |
| 调频 | `schedutil`；`rtprio soft=0 hard=0`（无 SCHED_FIFO）；`timerslack=50000 ns`；`memlock` 15.4 GiB |
| 工作目录 | `/tmp/keel-arv`（本 agent 专用，未触碰 `/tmp/keel`、`/tmp/keel-armj`） |
| 隔离副本 | `/tmp/keel-arv-nobar`（只删掉两行 `SeqlockReadBarrier()`，其余逐字节相同） |

**负载（必须一起读）**：这台机器同时跑着别的 agent。本轮所有时间列都是"共享机
上的上界"，不是能力上界；通过/失败的功能结论不受影响。

| 时点 | load 1/5/15 | 说明 |
|---|---|---|
| 20:30 探查 | 0.81 / 0.76 / 1.17 | 空闲 |
| 20:32 构建完 | 5.01 / 1.98 / 1.54 | `runner`（别的 agent 的 benchmark）占 250% |
| 20:33:55 lvis 5+5 轮 | 6.63 → 7.06 | 见 §5 |
| 20:34–20:38 六模态 A/B | 7.27 → 4.29 | 见 §6 |
| 20:38–20:44 压力测试 5×60 s | 3.93 → 10.78 | 见 §7 |
| 20:44–20:47 Release 全量（加载） | 10.32 → 8.34 | 见 §3 |
| 20:55–20:58 空载复跑 | 0.63 → 4.63 | `phase_test` ×2 + Release 全量 50/50 |
| 20:58–21:02 六模态（空载组） | 3.92 → 4.24 | 见 §6 |
| 21:02–21:06 TSan 全量 | 4.06 → 6.27 | 见 §4 |

**`/dev/shm`**（62 GB tmpfs，起始 472 K 已用）：全程只有两个**本轮之前就存在**的
残留，不是本次产生：

```
keel.ch.soak_4_18341689772735   19:47   （docs/33 §6 记录的那个 ASan soak 残留）
keel.ch.soak_4_18376313880688   19:48
```

每个阶段开始/结束都跑了 `ls /dev/shm | grep keel`，计数始终是 **2**：本次的
`lvis_test` / `lvis_sweep` / 压力测试都不落 `/dev/shm`（进程内 arena 或匿名
`mmap`），没有新增残留。

---

## 2. 反汇编取证

### 2.1 方法

`ReadLatest` / `ReadNext` 是头文件里的 `inline`，直接 `objdump` 测试二进制很难
定位。这里用一个只做转发的探针（`armverify/probe.cc`，两个 `noinline` 包装），
让编译器把完整函数体单独 emit 出来：

```bash
g++ -std=c++17 -O2 -Wall -Wextra -I include -c armverify/probe.cc -o probe.o
objdump -d --no-show-raw-insn probe.o
```

### 2.2 修复后：`ReadLatest`（`/tmp/keel-arv/probe.o`）

```asm
 10c:  ldr   x5, [x19, #8]          ; layout_.slot_size
 110:  mov   x0, x2                 ; out
 114:  ldr   x6, [x19, #48]         ; off_payload
 118:  mov   x2, x5                 ; n = slot_size
 11c:  ldr   x1, [x19, #64]         ; base_
 120:  str   x4, [sp, #88]          ; 保存 out_seq
 124:  madd  x5, x5, x3, x6
 128:  add   x1, x1, x5             ; payload() + idx*slot_size
 12c:  bl    memcpy                 ; ← SeqlockCopy
 130:  dmb   ishld                  ; ← SeqlockReadBarrier()   【本次补的那行】
 134:  ldr   x0, [x19, #64]
 138:  ldr   x1, [x19, #40]
 13c:  add   x0, x0, x24
 140:  add   x0, x0, x1
 144:  ldar  x0, [x0]               ; ← after = marks()[idx].load(acquire)
 148:  ldr   x4, [sp, #88]
 14c:  cmp   x23, x0                ; after != before ?
 150:  b.ne  174                    ; → kTorn 分支
```

### 2.3 修复前（手工删掉两行的副本，`/tmp/keel-arv-nobar/probe.o`）

同一段函数体，**`bl memcpy` 之后直接就是标记读**：

```asm
 12c:  bl    memcpy                 ; ← SeqlockCopy
 130:  ldr   x0, [x19, #64]         ; （没有 dmb）
 134:  ldr   x1, [x19, #40]
 138:  add   x0, x0, x24
 13c:  add   x0, x0, x1
 140:  ldar  x0, [x0]               ; ← after
```

`ReadNext` 的机器码与 `ReadLatest` 逐指令同形（`12c: bl memcpy` → `130: dmb ishld`
→ `144: ldar`），只是返回状态/游标不同；两份完整清单在
`/tmp/keel-arv/probe.asm` 与 `/tmp/keel-arv-nobar/probe.asm`。

> 与 docs/33 §4.4 的"修复前"取证对上了：那篇记的是 `12c: bl memcpy` → `140: ldar`，
> 本轮删掉两行后重编出来的偏移**完全相同**（同一 GCC、同一 `-O2`）。所以这不是
> "换了编译器所以看不到 dmb"，而是同一条代码路径上少了那一条指令。

### 2.4 真实二进制里也有

不只看探针。`build/ring_test` 里两处 `bl memcpy@plt` 后面紧跟 `dmb ishld`，再往后
是 `ldar`：

```asm
    4fac:  bl   1260 <memcpy@plt>
    4fb0:  dmb  ishld
    4fb4:  ldr  x0, [x19, #64]
    ...
    4fc4:  ldar x0, [x0]
```

`dmb` 计数（`objdump -d | grep -c dmb`，括号内是 `ishld`）：
`ring_test` 6（2）、`lvis_test` 4（1）、`shm_ring_test` 2（1）、`ring_stress` 3（2）、
`lvis_sweep` 4（1）。修复前副本的 `ring_test` 是 **4**（少的就是那两条 `ishld`）。

> 注意方向：写侧 `Publish` 的 `dmb ish` 在 `memcpy` **之前**（§4.3 of docs/33），
> 所以"`memcpy` 之后出现 `dmb`"这条判据专门指向读侧，不会被写侧混淆。

---

## 3. Release 全量 ctest

命令与 docs/33 一致（串行，`-j1`）：

```bash
cmake -S /tmp/keel-arv -B /tmp/keel-arv/build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/keel-arv/build -j 6          # 0 warning
ctest --test-dir /tmp/keel-arv/build --output-on-failure
```

跑了**两遍**：一遍在 load 10.3 的加载窗口，一遍在别的 agent 收工后的空载窗口。

**空载（20:56–20:58，load 4.6）：50/50 全过。**

```
100% tests passed, 0 tests failed out of 50
Total Test time (real) = 172.89 sec

Label Time Summary:
bench     =  17.83 sec*proc (4 tests)
fast      =  26.00 sec*proc (41 tests)
fuzz      =   2.51 sec*proc (3 tests)
slow      = 146.85 sec*proc (9 tests)
soak      = 120.01 sec*proc (1 test)
stress    =   6.51 sec*proc (1 test)
```

**加载（20:44–20:47，load 10.3）：49/50，唯一失败 `phase_test`。**

```
98% tests passed, 1 tests failed out of 50
Total Test time (real) = 173.02 sec

The following tests FAILED:
         13 - phase_test (Failed)
```

`phase_test` 与读屏障无关，是负载导致的——证据有三条：

`tests/phase_test.cc` 不引用 `dp::Ring`（grep 零命中），测的是 `PhaseLock`
（`include/keel/phase.h`）的相位锁定/CPU 占用/自校准。失败点是这个断言：

```
[1] PhaseLock(auto)  n=1000  p50=0.161  p90=0.225  p99=1963.996  max=6608.579  cpu=12.3%
 FAIL /tmp/keel-arv/tests/phase_test.cc:386  auto_dist.p99 <= 500.0 (1963 vs 500)
```

1. 源码里这条上界本来就是"宽松兜底"（注释明说：宿主在自旋段把线程换下核，单次
   等待会晚几十微秒，相位锁定修不了）。
2. 同一轮里**纯 `clock_nanosleep` 的基线** `p50=67 µs / p99=124 µs / max=3122 µs`，
   说明当时的唤醒抖动本身就在毫秒级；`phase_test` 的其余 7 组（CPU 占用 10.9%、
   退化边界、自校准、timer_slack）全部通过。
3. 空载后 `phase_test` 单独连跑两次都是 **exit 0、无 FAIL**（`logs/phase_idle1.log`、
   `phase_idle2.log`），随后整套 ctest 50/50。

> 顺带：`coalesce_test`（docs/33 的唯一失败，已定案为**测试自身**的退出条件缺陷）
> 本轮在 load 10 下反而**通过**了——进一步印证它的偶发性与"读者是否被饿到撕裂"
> 相关，而不是产品问题。

---

## 4. TSan 全量

### 4.1 配置与运行

```bash
cmake -S /tmp/keel-arv -B /tmp/keel-arv/build-tsan \
      -DCMAKE_BUILD_TYPE=RelWithDebInfo -DKEEL_SANITIZERS=ON -DKEEL_SANITIZE=thread
cmake --build /tmp/keel-arv/build-tsan -j 6 -- -k     # 有一个新测试源文件编译不过，见 4.2
setarch aarch64 -R ctest --test-dir /tmp/keel-arv/build-tsan -E lat_1mb --output-on-failure
```

`setarch aarch64 -R` 关掉 ASLR 后包住整个 ctest（TSan 在 aarch64 上开 ASLR 会报
`unexpected memory mapping`；ctest 拉起的子进程继承同一个 personality）。

**结果：`grep -c ThreadSanitizer` = 0（整个 52 项跑批没有一条 TSan 报告）；
52 项 50 通过，2 项失败。`Total Test time (real) = 212.62 sec`。**

```
96% tests passed, 2 tests failed out of 52
Label Time Summary:
bench  = 27.46 sec*proc (5 tests)     fast = 48.61 sec*proc (41 tests)
fuzz   =  9.95 sec*proc (4 tests)     slow = 163.97 sec*proc (11 tests)
soak   = 120.03 sec*proc (1 test)     stress = 6.54 sec*proc (1 test)

The following tests FAILED:
         16 - jit_w5 (Failed)
         52 - fuzz_yaml (Failed)
```

### 4.2 为什么是 52 项而不是 50 项

20:38 的快照里，并发 agent 新增了 `lat_1mb` / `jit_w5` / `fuzz_yaml` 三个测试。
其中 `tests/lat_1mb.cc` **编译不过**（`-Werror` 下 2 个未使用参数/变量，并把
`channel.h` / `ring_impl.h` 的 `-Wmaybe-uninitialized` 带出来，共 9 个 error）——
与读屏障无关。用 `-- -k` 继续构建其余目标，再 `-E lat_1mb` 排除该项。

> **限定**：Release 那套 50 项是 20:31 快照；TSan 这套 52 项是 20:38 快照。读路径的
> 三个头文件（`dp/ring.h`、`dp/ring_impl.h`、`detail/seqlock_barrier.h`）mtime 都在
> 19:50 之前，两套编译的是**同一份读路径代码**；但 `include/keel/` 的
> `phase.h`/`budget.h`/`capi_runtime.h`/`deployment.h` 与 `src/capi_runtime.cc` 在
> 20:00 之后被别的 agent 改过。所以不要把"50"和"52"当成同一棵树的两次跑。

### 4.3 两个失败都不是数据竞争，也都不在 `dp::Ring` 上

1. **`jit_w5`**（M-JIT-02 的延迟门禁，新加）：TSan 下 jitter p99.9 = 2987 / 4938 µs。
   同一测试在 **Release 下也失败**（`--plan smoke`，`完成：8 个问题`：sensor p999
   1742 µs、control 549 µs、ctrl1k 2980 µs，当时 load 5.2）。它测的是 100 Hz / 1 kHz /
   10 kHz 控制环抖动的**绝对门限**，TSan 的 5–20× 插桩和共享机负载都会让它失败。
2. **`fuzz_yaml`**（新加）：`fuzzer 自检失败：种子 24 期望 ok=0，实际 ok=1`，0.02 s
   内确定性失败。**Release 下同样失败**（`build-cur/fuzz_yaml`，exit 2，同一条消息）。
   是 fuzz 自检用例与解析器的期望不一致，与 TSan、与读屏障都无关。

### 4.4 TSan 证明什么、不证明什么

TSan 构建里 `SeqlockReadBarrier()` 走 `seqlock_barrier.h:66-73` 的 TSan 分支：
thread_local 原子量上的 acq_rel RMW，**不是 `dmb ishld`**。所以 TSan 证明的是
"同步状态（marks / latest_seq / 游标 / 注册表 state）没有竞争"，**不能**证明屏障
指令本身；指令级证据只能来自 §2 的反汇编，行为证据只能来自 §7 的物理压力测试。

即便如此，"0 条 TSan 报告"仍有正面含义：读屏障的加入没有改变任何同步变量的访问
方式，而且 52 项里连一条可疑竞争都没有。

---

## 5. `dmb ishld` 的成本

### 5.1 `lvis_test` 进程内 1 KB（任务书口径）

`lvis_test` 的 M-LAT-01 是"Publish 返回到读者拿到 payload 首字节"，时间戳只包住
`ReadNext`，正好包含「1 KB `memcpy` + 标记复验」这一段。fixed / nobar **交替各 5
轮**（同一进程、同一线程，无跨核争用），跑了**两个独立会话**（加载窗口与空载窗口）：

| 会话（load） | fixed p50 ×5 | nobar p50 ×5 | Δ p50 | fixed p99 | nobar p99 | Δ p99 |
|---|---|---|---:|---|---|---:|
| 20:33（6.6） | 0.092 ×5 | 0.083 / 0.083 / 0.084 / 0.083 / 0.084 | **+8.6 ns** | 0.102–0.110 | 0.093–0.102 | +9 ns |
| 21:16（2.9） | 0.092 ×5 | 0.084 / 0.083 / 0.084 / 0.084 / 0.084 | **+8.2 ns** | 0.111 ×5 | 0.102 ×5 | +9 ns |

* 两个会话 10/10 轮全部 **fixed 0.092 µs、nobar 0.083–0.084 µs**，没有一轮反转。
* 空载会话的 p99 也整齐地差 9 ns（111 vs 102），说明这不是 p50 的偶然抖动。
* p90 两版都在 0.092–0.101 µs；p99.9 是 0.111–0.121 µs，差 9–10 ns。
* `max` 出现 8.3 µs–3.77 ms 的离群值（别的 agent 抢核），不能用。
* 20 轮全部 `torn=0`、`samples=1000000`，没有样本被丢弃。

**这条屏障在这台机器上的价格：8.2–8.6 ns/次读（均值 8.4 ns，+10%）**，约 20 个
周期 @2.2 GHz。它不是零成本，但也不是数量级代价：对 1 kHz 的 `M-LAT-02`（64 B）
是 0.1–0.2% 的 p50，对 p99 完全不可见。

### 5.2 裸指令交叉验证

把环的记账和 Publish 全部拿掉，只比"1 KB `memcpy`"与"1 KB `memcpy` + `dmb ishld`"
（`armverify/dmb_cost.cc`，每轮 500 万次 ×5 轮，源码与目标都在 L1）：

| 轮 | memcpy | memcpy + dmb ishld | 差 |
|---:|---:|---:|---:|
| 1 | 12.93 ns | 16.64 ns | +3.71 ns |
| 2 | 12.83 | 16.69 | +3.85 |
| 3 | 12.84 | 16.71 | +3.87 |
| 4 | 13.04 | 16.69 | +3.65 |
| 5 | 12.81 | 16.69 | +3.87 |
| 均值 | **12.89** | **16.68** | **+3.79 ns** |

裸指令约 **3.8 ns**（≈8 个周期），比真实读路径的 8.4 ns 便宜一半——差的那一半是
"等 1 KB 拷贝的 16 行 load 真正落地"的钱。两个数字方向一致：`dmb ishld` 不是免费
指令，但也不是数量级代价。

---

## 6. 六模态 `lvis_sweep --plan final`（修复前 vs 后）

同机交替跑 `fixed` 与 `nobar`，每模态 2 万样本、1 kHz、64 B、pub/read 绑不同核
（默认 `--cpu-pub 4 --cpu-read 5`）。跑了两组窗口：**空载组**（20:58–21:02，
load 3.9–4.2）与**加载组**（20:34–20:38，load 4.3–7.3）。

**空载组：**

| 模态 | 版本 | p50 µs | p99 µs | p99.9 µs | max µs | wake p99 | cpu% | ctxt |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| `spin` | fixed | 0.54 | **0.56** | 0.65 | 2.56 | 0.37 | 99.9 | 0.000 |
| `spin` | nobar | 0.51 | **0.60** | 1.66 | 18.28 | 0.41 | 99.8 | 0.000 |
| `sem` | fixed | 6.36 | 395.32 | 3691.28 | 6099.81 | 395.25 | 0.2 | 0.993 |
| `sem` | nobar | 6.46 | 199.72 | 3086.20 | 6085.99 | 199.57 | 0.2 | 0.996 |
| `hybrid b50` | fixed | 6.91 | 1479.99 | 4192.96 | 6188.21 | 1479.83 | 5.0 | 0.957 |
| `hybrid b50` | nobar | 6.66 | 264.05 | 3371.34 | 5943.34 | 263.91 | 5.3 | 0.996 |
| `phase b200` | fixed | 0.49 | 217.03 | 4373.67 | 6421.41 | 216.90 | 4.7 | 0.996 |
| `phase b200` | nobar | 0.49 | 1977.29 | 3816.24 | 7036.42 | 1977.12 | 4.6 | 0.977 |
| `phase b200 slack=1` | fixed | 0.52 | 1601.83 | 2704.54 | 5737.68 | 1601.63 | 9.1 | 0.971 |
| `phase b200 slack=1` | nobar | 0.51 | 2072.09 | 3172.91 | 6158.40 | 2071.92 | 8.3 | 0.914 |
| `phase b50 slack=1` | fixed | 0.51 | 1527.77 | 2534.14 | 6449.77 | 1527.61 | 2.0 | 0.956 |
| `phase b50 slack=1` | nobar | 0.55 | 1809.57 | 2913.57 | 8946.21 | 1809.40 | 2.0 | 0.954 |

**加载组：**

| 模态 | 版本 | p50 µs | p99 µs | p99.9 µs | max µs | wake p99 | cpu% | ctxt | torn |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|
| `spin` | fixed | 0.52 | **0.55** | 0.61 | 1.40 | 0.37 | 99.9 | 0.000 | 0 |
| `spin` | nobar | 0.51 | **0.60** | 1.12 | 1294.69 | 0.41 | 99.8 | 0.000 | 0 |
| `sem` | fixed | 6.54 | 17.50 | 3424.59 | 5444.49 | 17.39 | 0.3 | 0.996 | 0 |
| `sem` | nobar | 6.48 | 303.79 | 3841.69 | 5838.40 | 303.67 | 0.2 | 0.995 | 0 |
| `hybrid b50` | fixed | 6.52 | 157.54 | 2725.30 | 6519.46 | 157.20 | 5.3 | 0.997 | 0 |
| `hybrid b50` | nobar | 6.60 | 222.59 | 3961.16 | 5989.68 | 222.46 | 5.3 | 0.995 | 0 |
| `phase b200` | fixed | 0.49 | 139.47 | 2938.54 | 5855.07 | 139.35 | 4.7 | 0.997 | 0 |
| `phase b200` | nobar | 0.51 | 1459.55 | 4889.24 | 9033.23 | 1459.35 | 4.4 | 0.959 | 0 |
| `phase b200 slack=1` | fixed | 0.53 | 223.50 | 2543.22 | 5751.27 | 223.37 | 9.5 | 0.996 | 0 |
| `phase b200 slack=1` | nobar | 0.51 | 1322.84 | 4346.04 | 8345.06 | 1322.65 | 8.8 | 0.951 | 0 |
| `phase b50 slack=1` | fixed | 0.49 | 136.13 | 4005.62 | 6038.70 | 136.01 | 2.3 | 0.996 | 0 |
| `phase b50 slack=1` | nobar | 0.48 | 257.96 | 3946.39 | 6948.58 | 257.77 | 2.2 | 0.996 | 0 |

怎么读这张表：

1. **唯一稳定的行是 `spin`**（读者纯自旋、没有任何唤醒路径）：p99 0.56–0.60 µs，
   与 docs/39 记录的修复前 0.56–0.59 µs **一致**。fixed/nobar 的差在 10–40 ns，
   和 §5 的 8.6 ns 同量级，但被打印精度（10 ns）与机器噪声盖住——只能说"不矛盾"，
   不能说"从这张表里测出了屏障成本"。
2. **其余四行（`sem`/`hybrid`/`phase`）的 p99 由唤醒与调度决定**，同一配置两次
   运行能差 10–1000 倍：本轮 `sem` 199.7–395.3 µs、`hybrid` 264–1480 µs、
   `phase/b200` 217–1977 µs，两组窗口里 fixed/nobar 的**优劣方向还会翻转**。
   `docs/39-metrics-ledger.md:255` 记录过同一配置 5 轮 p99 = 1.62 / 8.66 / 38.38 / 79.14 / 1836.69 µs，
   本轮所有数都落在这个历史散布内。结论：**8 ns 的读侧差异在这台共享机上的跨进程
   唤醒路径里不可分辨，表里的差异全部是噪声。**
3. 与**历史修复前数字**（`docs/39-metrics-ledger.md:165`、`:188`：Jetson 六模态
   14 组，`spin` 0.56–0.59 µs；`phase` 5 轮 p99 中位 38.38 µs；`hybrid` 197.97）对比：`spin`
   对得上（0.55–0.56），`phase`/`hybrid` 的尾部更差——但历史那 5 轮本身就从
   1.62 µs 散到 1836.69 µs，不能当作回归。真正可比的只有本轮的 fixed/nobar 成对数据。
4. 24 个 case 全部 `torn=0`：六模态是"读者跟得上"的场景，本来就不该出现撕裂
   （只有 quiet/fixed/spin 出现 1 次 `ovr=1` 的覆盖计数，没有撕裂），读屏障在
   这一类场景里只付成本、不产生可见收益。

---

## 7. 能抓住这个 bug 的压力测试

### 7.1 设计

目标不是"测吞吐"，而是把**「读者拷贝期间写者覆盖同一槽位」**这个窗口开到最大，
再看复验会不会漏。判据只有一条：

> `ReadLatest` / `ReadNext` 返回 **`kOk`**，但拷贝出来的 1024 个字不全等于该帧
> 序号 → **漏检**（false negative）。

参数（`armverify/seqlock_stress.cc`）：

| 维度 | 取值 | 理由 |
|---|---|---|
| 读者 | 4 个线程，2 个 `ReadLatest` + 2 个 `ReadNext` | 两条读路径都覆盖；`ReadNext` 读者会落后几帧，正好在写者绕回同一槽位时开始拷贝 |
| 写者 | 1 个线程，`Overwrite::kAllow`，8 KB 帧，≈800 k 帧/s | 覆盖不查水位，槽位每 4 次发布就被重写一次 |
| 环 | 4 槽 × 8 KB，绑核（写者 cpu0，读者 cpu1–4） | K=4：一帧存活约 4×1.25 µs，比 8 KB 拷贝（约 0.6 µs）长，但同一槽位必然被重写 |
| 载荷 | 第 i 帧的 1024 个字全部 = i | 任何跨帧混合都会在某一个字上暴露；同时单独统计 `head != tail` |
| 时长 | 60 s | 约 1.7 亿次成功读，足够把 1e-7 量级的漏检率打出来 |
| 自检 | `--selftest`：手工构造一个混合帧，确认校验器会拒绝 | 证明"bad=0"不是因为校验器写错了 |

两个压力二进制本身也核对过（`objdump -d | grep -c ishld`）：`stress_fixed` 有
**2 条 `dmb ishld`**（`ReadLatest` + `ReadNext`）加 1 条 `Publish` 的 `dmb ish`；
`stress_nobar` 只有 1 条 `dmb ish`、**0 条 `ishld`**。两个 60 秒结果之间的唯一
差别就是这两条读屏障。

关键点是**读者必须用 `ReadNext` 且略微落后**：`ReadLatest` 读者总是读刚发布的新帧，
等写者绕回这个槽位（4 次发布，约 5 µs）时 8 KB 拷贝早就结束了；`ReadNext` 读者落后
几帧，开始拷贝的时刻恰好是写者要覆盖该槽位的时刻——本轮实测 `ReadNext` 读者
每秒命中约 12 万次"拷贝期间被覆盖"的窗口（60 s 内 680–760 万次 `kTorn`），
而 `ReadLatest` 读者只有 100–2000 次。

### 7.2 结果（每轮 60 s，同一二进制、同一机器）

| 版本 | 轮次 | 成功读（kOk） | 检测到的撕裂（kTorn） | **漏检（bad）** | `head != tail` |
|---|---:|---:|---:|---:|---:|
| fixed | 1 | 170,152,729 | 15,212,310 | **0** | 0 |
| fixed | 2 | 175,669,407 | 8,372,902 | **0** | 0 |
| fixed | 3 | 164,975,741 | 12,332,793 | **0** | 0 |
| **nobar** | 1 | 166,648,755 | 14,260,505 | **40** | 0 |
| **nobar** | 2 | 169,694,579 | 14,694,436 | **159** | 5 |

* 修复后：**5.11 亿次成功读、0 次漏检**（3 轮合计）。
* 去掉屏障：**3.36 亿次成功读、199 次漏检**（2 轮合计）；第 1 轮 40 次/60 s
  （约每 1.5 秒一次），第 2 轮 159 次/60 s（约每 0.4 秒一次）。
* 两版的 `kTorn` 量级相同（8–15M/60 s）：屏障**不阻止**撕裂，只保证复验能发现它。
  所以"nobar 的 bad 不是因为它更慢/被覆盖得更多"，而是同样的窗口下漏掉了。

漏检样本（nobar 第 1 轮，原文）：

```
[BAD] reader=3 seq=1125419 word[968]=1125423 head=1125419 tail=1125419
[BAD] reader=2 seq=1819279 word[952]=1819283 head=1819279 tail=1819279
[BAD] reader=2 seq=2822167 word[952]=2822171 head=2822167 tail=2822171
```

读法：读者拿到的是第 1125419 帧（`head` 与 `tail` 都是 1125419，序号复验也通过了），
但第 968 个字是 **1125423**——同一槽位在 4 次发布之后的新内容。第 2 轮的 5 次
`head != tail` 则是首尾就已经矛盾（更彻底的撕裂）。

### 7.3 为什么这只能是 LoadLoad 重排

1. 写侧是完整的：`marks = odd` → `dmb ish` → 写载荷 → `marks = even`（release）。
   所以"新载荷可见"必然蕴含"新标记已可见"。
2. 读者看到「旧标记 + 新载荷」，只能是**读者的标记复验 load 先于（部分）载荷 load
   完成**：标记行在读者 L1 里还是旧值（失效尚未到达），而末尾仍在飞行的载荷行
   已经拿到了新数据。
3. 这不是"读者太慢"：`head` 和 `tail` 都是旧值、只有中间一个字是新的——拷贝里
   出现了一个"洞"，只有**乱序完成**能解释。读者慢只会得到整段后缀新、整段前缀旧。
4. `dmb ishld` 正是把"之前的 load 全部完成"排在"之后的 load"之前；加上它以后
   同样的负载下 5.11 亿帧为 0。

> 这也解释了为什么 x86 上 50/50 通过：TSO 不允许 LoadLoad 重排，这个洞在 x86 上
> 不存在。它是**架构相关**的正确性缺口，不是通用逻辑 bug。

### 7.4 统计意义

nobar 的漏检率 ≈ 199 / 3.36e8 = **5.9e-7 / 帧**。修复后 0 / 5.11e8，按 rule of three
其 95% 上界 ≈ 3 / 5.11e8 = **5.9e-9 / 帧**，即至少降低 **100×**（点估计是从 199 到 0）。

---

## 8. 我对"aarch64 上 seqlock 是否正确"的信心

**高**，但把边界写清楚。

支持"高"的三层证据：

1. **指令级**：修复后的 `ReadLatest`/`ReadNext` 在 `memcpy` 与标记复验之间确实有
   `dmb ishld`；删掉两行后同一段代码里就没有了。不是"注释里说有"。
2. **反例级**：同一份压力测试在**去掉屏障**的二进制上 60 秒复现 40/159 次漏检，
   在修复后的二进制上 3×60 秒、5.11 亿帧为 0。这是自然的硬件行为，不是人工注入。
3. **机制自洽**：观测到的撕裂形态（帧中间一个"洞"、首尾仍是旧帧）只能由 load
   乱序完成解释；写侧的 `dmb ish` 保证了新载荷可见 ⇒ 新标记可见，排除了写侧。

仍然**不能**声称的：

* **只覆盖了这一种硬件/编译器组合**：这颗 14 核 ARMv8-A（`CPU part 0xd83`）+
  GCC 13.3 + 该内核。
  别的 ARM 核（尤其更弱序的服务器核）没有测；Clang 没有测。
* **`discovery.h` 的注册表 seqlock 没有被这样压过**：它用的是同一个
  `SeqlockReadBarrier()` 封装，但本轮没有为它构造多读者压力测试，"共享同一个
  正确实现"不等于"验证过"。
* **TSan 看不见载荷竞争**（`docs/30-sanitizers.md` §5 的设计）：本轮 TSan 52 项
  0 条报告，但它证明的是同步状态（marks/latest_seq/游标）没有竞争，而且 TSan
  构建里屏障被换成了 acq_rel RMW——它不能替代 §7 这种物理压力测试。
* **32 位 ARM / 大端没测**（项目本身只声明支持 Linux aarch64/x86-64）。
* **`dmb ishld` 的语义边界**：它只排序 load。当前读者在拷贝与复验之间不写共享
  内存，所以够用；如果将来有人在这中间加一次共享写（例如"顺手更新统计"），就
  需要重新论证（可能要 `dmb ish`）。
* **性能结论有条件**：8.4 ns/次是在 1 KB、L1 命中、单线程无争用下测的；跨核
  争用时的成本取决于负载，本轮没有测。

一句话给决策者：**这条屏障应当保留**；它在最坏情况下每次读多花 8–9 ns，换来的是
把一类"静默返回撕裂帧"的架构相关漏检压到 0（5 亿帧量级未再出现）。在
`M-LAT-01` 的 1.5 µs 判据下它占 0.6%；在 `M-LAT-02` 的 15 µs 判据下不可见。

---

## 9. 复现

```powershell
# 推送（隔离目录）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target jetson -Dir /tmp/keel-arv -Push -Fresh

# Release 构建 + 反汇编
powershell ... -Command "cmake -S /tmp/keel-arv -B /tmp/keel-arv/build -DCMAKE_BUILD_TYPE=Release && cmake --build /tmp/keel-arv/build -j 6"
powershell ... -Command "bash /tmp/keel-arv/armverify/asm.sh /tmp/keel-arv"

# 对照组（只删两行屏障）+ 反汇编
powershell ... -Command "bash /tmp/keel-arv/armverify/nobar.sh /tmp/keel-arv /tmp/keel-arv-nobar"

# 成本（5+5 轮交替）与六模态（各 2 分钟）
powershell ... -Command "bash /tmp/keel-arv/armverify/measure.sh /tmp/keel-arv/logs"
powershell ... -Command "bash /tmp/keel-arv/armverify/sweep.sh /tmp/keel-arv/logs"

# 压力测试（fixed 与 nobar 各 60 s）
powershell ... -Command "bash /tmp/keel-arv/armverify/stress.sh 60"

# 全量
powershell ... -Command "ctest --test-dir /tmp/keel-arv/build --output-on-failure"
powershell ... -Command "bash /tmp/keel-arv/armverify/tsan.sh"
```

文件（远程，均在 `/tmp/keel-arv/logs/`）：`lvis_rounds.txt`、`sweep_final.txt`、
`stress.txt`、`release.ctest.log`（加载）、`release.ctest.idle.log`（空载）、
`tsan.ctest2.log`、`phase_idle1.log`、`phase_idle2.log`、`jit_w5.release.smoke.log`、
`fuzz_yaml.release.log`。

> `armverify/` 只服务于本篇验证，不参与 CMake 构建；`probe.cc` 是纯转发包装，
> `seqlock_stress.cc` 是独立可执行文件。
