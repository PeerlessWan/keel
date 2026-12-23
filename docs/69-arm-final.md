# 69 — aarch64 终验：整棵树在 Jetson Orin 上的一次完整复验

本轮新增的 7 个模块（ring 完整性 / channel 认证 / graph 挂起统计 / 创建期线程属性 /
service type_hash / runtime 装配 / keel-run 相位停机）此前**全部只在 x86-64 上验过**，
其中 5 处是弱内存序敏感、1 处是架构专属指令路径（aarch64 CRC32）、1 处是线格式升级。
本文是它们在 aarch64 上的第一次整树复验。

**一句话结论：零失败。** 整树 Release `-Werror` 构建 77 个 target / 0 error / 0 warning；
42 个公开头全部自包含；全量 ctest **72/72 通过**（257.58 s）；重点 9 项各跑 3 遍全绿；
TSan 在 aarch64 上 4 个二进制 **0 报告**。没有发现 ARM 真问题，也没有把失败推给环境。

但"零失败"不等于"零风险"——§9 给出这一轮唯一值得继续盯的模块与可证伪的下一步实验。

---

## 0. 任务清单与结果

| # | 任务 | 结果 | 证据位置 |
|---|------|------|----------|
| 1 | 整树 Release 构建（`-Werror`），一次列出所有失败 | **77 target / 0 error / 0 warning**，`BUILD_EXIT=0` | §3 |
| 2 | `bash scripts/check_headers.sh` | **42/42 ok**，exit 0 | §4 |
| 3 | 全量 ctest，每个失败定案 | **72/72 通过，0 个失败**（无需定案；空绿反证见 §5.3） | §5 |
| 4 | 重点 9 项 | **8 个二进制 × 3 遍 = 24 次直接运行 + `keel_run` 2 次（全量 + 重点），全部 exit 0** | §6 |
| 5 | TSan 挑 3–4 个 | **4 个：ring / param / graph_runner_health / channel_auth，0 警告 0 fatal** | §7 |
| 6 | 记录 load / 温度 / `/dev/shm` | 见下表 | §2 |

环境前后对照（同一台机器，本轮跑前 / 跑后）：

| 指标 | 跑前 16:22 | 跑后 16:31 | 判读 |
|------|------------|------------|------|
| load1 / 5min / 15min | 0.06 / 0.13 / 0.26 | 1.78 / 2.64 / 1.73 | 跑前是空载；跑后残留是我自己的进程在收尾 |
| `cpu-thermal` | 47.34 °C | 46.75 °C | **没有升温**，不存在热降频 |
| `tj-thermal` | 47.34 °C | 47.28 °C | 同上 |
| `/dev/shm` 已用 | 472 KiB / 62 GiB | 472 KiB / 62 GiB | 一个字节都没多，测试没有泄漏段 |
| 其它用户进程 | 无 | 无 | 没有邻居负载抢核 |

---

## 1. 被测对象与源码指纹

因为本轮**不允许改代码**，所有结论都必须能钉死在一份确定的树上。

```
主机      soc-1011-sh200-224
内核      Linux 6.8.12-tegra #68 SMP PREEMPT (aarch64)
板卡      Jetson Orin，L4T R38.2.0（GCID 41844464）
CPU       14 逻辑核，单簇 14 核，max 2601 MHz，governor=schedutil
内存      125769 MiB（无 swap）
工具链    g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0 / cmake 3.28.3 / ctest 3.28.3
身份      euid=2002（非 root），ulimit -r 0 → **没有 CAP_SYS_NICE，没有 RT 优先级**
远端目录  /tmp/keel-af3（-Push -Fresh 全新解包，未复用任何旧构建产物）
```

源码指纹（任务指定的命令，原样执行）：

```
$ find include src tests tools -name '*.h' -o -name '*.cc' | sort | xargs md5sum | md5sum
24d36486e69a6553d4f6aac82825cfa5  -
```

同时用严格括号版本（把 `-o` 的空间范围钉在四个目录上）复核，结果一致——
因为树里这四个目录之外没有任何 `.h` / `.cc`：

```
$ find include src tests tools \( -name '*.h' -o -name '*.cc' \) | sort | xargs md5sum | md5sum
24d36486e69a6553d4f6aac82825cfa5  -
$ find include src tests tools \( -name '*.h' -o -name '*.cc' \) | wc -l
133
$ find include/keel -name '*.h' | wc -l      # 45 个，排除 detail/ test/ *_impl.h 后 = 42 个公开头
45
```

> **本文所有数字绑定指纹 `24d36486e69a6553d4f6aac82825cfa5`。**

---

## 2. 环境：为什么这些数字不是环境造出来的

这一轮最容易被误判的三类环境因素，逐条先排掉：

**负载。** 跑前 `0.06 0.13 0.26`，14 核基本空转，`ps` 里没有第二个吃 CPU 的用户进程。
全量 ctest **串行**（`-j1`，脚本里刻意不加并行）——共享机器上并行跑 ctest 会把
"测试自己超时"和"邻居抢核"混在一起，事后再也分不开。

**温度与频率。** 跑前 cpu-thermal 47.34 °C，跑后 46.75 °C；14 个核的 `scaling_cur_freq`
在跑前就分布在 972 MHz–2592 MHz（schedutil 的正常波动）。**全程没有任何降频迹象**。
这一点重要，因为 `phase_test` / `graph_runner_health_test` / `fault_matrix_test` 的
F09（CPU 饱和）都带时限判据——如果温度把频率压下去，它们会看起来像"ARM 上的时序问题"。

**`/dev/shm`。** 62 GiB tmpfs，已用 472 KiB。够 72 个测试随便开段。
跑完仍然是 472 KiB、`ls` 里没有新增 `keel.*` 段——说明 42 个用共享内存的测试
（`shm_ring` / `shm_rtt` / `borrow_shm` / `loan_xproc` / 跨进程 e2e …）都正常回收了。

**一个与本次无关的观察：** `/dev/shm` 里有两条 12 月 15 日的残留：

```
-rw------- 1 nvidia nvidia 167936 Dec 15 19:47 keel.ch.soak_4_18341689772735
-rw------- 1 nvidia nvidia 167936 Dec 15 19:48 keel.ch.soak_4_18376313880688
```

是上一轮 soak 被 SIGKILL / 掉电打断留下的（正常退出路径会 unlink）。**不是本轮产生的**
（本轮前后 `/dev/shm` 用量一个字节没变），也不影响本轮——本轮所有段名带 pid 与递增值。
但它说明 soak 的"异常退出清理"是缺的，值得单独开一项（本文不展开，见 §10）。

---

## 3. 整树 Release 构建：0 error / 0 warning

```
cmake -S /tmp/keel-af3 -B /tmp/keel-af3/build-arm \
  -DCMAKE_BUILD_TYPE=Release -DKEEL_WERROR=ON -DKEEL_SANITIZERS=OFF \
  -DKEEL_BUILD_TESTS=ON -DKEEL_BUILD_BENCH=ON
cmake --build /tmp/keel-af3/build-arm -j6 -- -k
```

`-- -k` 交给 make 的 keep-going：**一次列出所有失败**，而不是撞到第一个就停。
（`-j6` 是任务规定的上限；14 核上留了余量，避免构建自己被内存/IO 卡住。）

```
=== configure start 2026-12-16T16:22:12+08:00
=== configure end   2026-12-16T16:22:13+08:00
CONFIGURE_EXIT=0

=== build start 2026-12-16T16:22:13+08:00
...
[100%] Linking CXX executable keel-run
[100%] Built target keel-run
BUILD_EXIT=0
=== build end 2026-12-16T16:23:17+08:00
```

| 项 | 数字 |
|----|------|
| 构建用时 | **65 s**（configure 1 s + build 64 s，`-j6`） |
| `Built target` 计数 | **77** |
| `error:` 行 | **0** |
| `warning:` 行 | **0** |
| `BUILD_EXIT` | **0** |

**定案：失败 0 项，没有 ARM 编译错误需要处理。**

这里值得说明为什么这一项不是走过场：`-Werror` + GCC 13.3 在 aarch64 上有几个
x86 上不会触发的告警面（`-Wclass-memaccess`、`-Wmaybe-uninitialized` 在 aarch64
的寄存器分配下更容易出现、`char` 的符号性、以及 `-Warray-bounds` 在常量传播上的差异）。
docs/73 §2 记录过 x86 上 ASan 构建被 GCC 13 的 `-Warray-bounds` 误报挡死；
本轮 Release（`-O2`，无 sanitizer）在 aarch64 上**一次干净通过**，说明那条误报
与 `-fsanitize=address` 的插桩有关，不是代码本身的问题。

构建产物：`build-arm/` 下 75 个可执行文件，覆盖 72 个 ctest 测试 + `keel-cli` /
`keel-run` / `keel-gen` / `keel_bench` / 示例。

---

## 4. 42 个公开头文件的自包含检查

```
bash /tmp/keel-af3/scripts/check_headers.sh -v
```

```
  ok    keel/budget.h
  ok    keel/capi.h
  ...
  ok    keel/runtime.h
  ok    keel/scheduler.h
  ok    keel/service.h
  ...
  ok    keel/yaml.h
OK: 42 个公开头文件全部自包含可编译（g++）
HEADERS_EXIT=0
```

**42/42，exit 0。** `include/keel` 下共 45 个 `.h`，排除 3 个（`detail/seqlock_barrier.h`、
`dp/ring_impl.h`、`test/leak.h`）后正好 42 个公开头——与 `check_headers.sh` 报的 42 对得上。
本轮新增模块对应的头**全部在列表内**：`dp/ring.h`、`channel.h`、`graph.h`、`scheduler.h`、
`service.h`、`runtime.h`（另外 `e2e_auth.h`、`clock_health.h` 也在）。

这条检查之所以要单独跑，是因为"头文件自己编不过"可以长期存在而没人发现——
`runtime.h` 有 85 KB、被 `keel_run.cc` include 之前，全仓库没有一处 include 它。
本轮新增的头里，`runtime.h`（85 KB）和 `channel.h`（63 KB）都属于"文档读得通 ≠ 编得过"的类型。

---

## 5. 全量 ctest：72/72

```
ctest --test-dir /tmp/keel-af3/build-arm --output-on-failure --timeout 1200
```

```
=== load before 2026-12-16T16:23:24+08:00
2.79 1.10 0.60 3/536 438347
=== ctest start 2026-12-16T16:23:24+08:00
...
100% tests passed, 0 tests failed out of 72
Total Test time (real) = 257.58 sec
CTEST_EXIT=0
=== ctest end 2026-12-16T16:27:42+08:00
6.19 3.33 1.58 3/529 444243
```

| 项 | 数字 |
|----|------|
| 注册测试 | **72**（`ctest -N` → `Total Tests: 72`） |
| 通过 / 失败 | **72 / 0** |
| 跳过 | 0（ctest 层；测试内部的 `[skip]` 见 §5.3） |
| 用时 | **257.58 s** |
| 超时 | 0（`--timeout 1200`，最长单项 `soak_test` 120 s，离上限很远） |

### 5.1 失败定案表

**空。** 72 项里没有一项失败，也没有一项超时。因此不存在"ARM 真问题 / 环境 / 测试自身
时序假设"的三分类——三类各 0 项。

### 5.2 时长分布（最慢 12 项）

| 测试 | 秒 | 说明 |
|------|-----|------|
| soak_test | 120.01 | 该测试自身的 soak 时长；跑满并通过 |
| fault_matrix_test | 19.39 | 20450 项检查，含 F10 的真实链路分区（SIGSTOP 窗口 202 ms） |
| kidl | 15.69 | 生成器端到端（编译 + 生成 + 校验） |
| fuzz_yaml | 15.47 | 随机输入 |
| jit_w5 | 12.12 | 混合负载抖动门禁 |
| scaling_test | 10.25 | 扩展性 |
| phase_test | 9.89 | 相位锁定 |
| keel_run | 7.87 | **本轮重点**：端到端相位停机 |
| lat_1mb | 7.32 | 跨进程 1 MB 延迟 |
| lvis_sweep | 6.53 | 参数扫描 smoke |
| ring_stress | 6.51 | 2 s 压测 |
| robot_app | 3.01 | 示例应用 |

其余 60 项都在 3 s 以内。

### 5.3 为什么这不是"空绿"

72/72 全过最需要警惕的不是漏报失败，而是**测试自己提前退出了还返回 0**。
本轮抽查了最容易出现这种事的几类，证据如下：

1. **每个重点测试都打印了真实的检查项计数**（§6）：`fault_matrix_test` 20450 项、
   `graph_runner_health_test` 127 项、`service_type_test` 135 项、`sched_attr_test` 130 项、
   `ring_integrity_test` 13 个用例 / 3174 项检查、`e2e_auth_test` 12 项、`clock_health_test` 7 段。
   空跑的测试不会打印这些。

2. **三个"可能静默 N/A"的测量类测试，本轮都产出了真实测量值**（它们被设计成
   环境不满足时打 `[skip]` 并 exit 0，正是空绿的天然候选）：

   - `lat_1mb`（`--plan smoke`）：

     ```
     round 0   L_vis   n=30   p50=    0.33 p99=    0.55 p99.9=     0.55 max=      0.63
               L_full  n=30   p50=   48.88 p99=   60.56 p99.9=    60.56 max=     61.71
               prep p50=43.38 p99=58.46  missed=0  load1=1.91->2.32  gate=0.4s [valid]
     AGG  ok valid=1/1  L_total p99(med)=58.82  L_full p99(med)=60.56
     round 0   L_vis   n=30   p50=  177.18 p99=  190.28 p99.9=   190.28 max=    672.68
               L_e2e   n=30   p50=  321.45 p99=  333.24 p99.9=   333.24 max=    848.37
     AGG  ok valid=1/1  L_total p99(med)=332.54  L_e2e p99(med)=333.24
     ```

   - `jit_w5`（`--gate`）：输出了完整的 `ROUND {...}` JSON（`ctrl1k` p99=14.6 µs、
     `data10k` p99=40.5 µs、`reader_frames=18954`），并且是**加载后 p99 放大倍数**
     相对空载基线的判据，不是绝对阈值。

   - `soak_test`：120.01 s 跑满自身时长后通过（不是被 900 s 超时砍断），
     并且是**真的在压数据面**——120 s 内 1199988 帧、0 次发布失败：

     ```
     [summary]
       result     : PASS
       component  : soak_a     steps=12001 overruns=0 mean=0.239us max=42.293us core=-1
       component  : soak_b     steps=12001 overruns=0 mean=0.241us max=1.804us core=-1
       metrics    : {"counters":{"soak.frames":1199988,"soak.full_retries":0,"soak.publish_errors":0},
                     "histograms":{"soak.publish_ns":{"count":1199988,"min":112,"max":19456,
                      "mean":189.624,"p50":192,"p90":200,"p99":208,"p999":272}}}
     RESULT: PASS (all 5 invariants held)
     ```

     即 10 kHz 通道在 aarch64 上连续跑 2 分钟：publish p50=192 ns / p99=208 ns /
     max 19.5 µs，`full_retries=0`、`publish_errors=0`。

3. **测试内部的 `[skip]` 只有 3 条，全部是环境性的，且与 x86 基线逐条相同**：
   `sched_attr_test` 在非 root 下跳过"RT 优先级真的生效"的 3 个用例（§6.6）。

---

## 6. 重点 9 项：真实输出

跑法：**每个二进制直接用 3 遍**（不吃 ctest 的超时/环境差异），`keel_run` 走它自己的
ctest 入口（`tests/keel_run_test.sh`）。8 个二进制各 3 遍共 24 次，加上 `keel_run` 的 2 次
（全量 ctest 1 次 + 重点 1 次），**全部 exit 0**。

| 测试 | 单次耗时（ctest） | 3 遍结果 | 检查项 |
|------|------------------|----------|--------|
| ring_integrity_test | 0.44 s | 3/3 exit 0 | 13 个用例 / 3174 项检查 + 开销表 |
| channel_auth_test | 0.23 s | 3/3 exit 0 | 全部用例 |
| e2e_auth_test | 2.11 s | 3/3 exit 0 | 12/12 |
| clock_health_test | 0.01 s | 3/3 exit 0 | 7 段 |
| graph_runner_health_test | 0.36 s | 3/3 exit 0 | 127 项 |
| sched_attr_test | 0.13 s | 3/3 exit 0 | 130 项 / 3 skip |
| service_type_test | 0.01 s | 3/3 exit 0 | 135 项 |
| fault_matrix_test | 19.39 s | 3/3 exit 0 | 20450 项 |
| keel_run | 7.87 s | 2/2 exit 0（全量 ctest 1 次 + 重点 1 次）+ CLI 冒烟 | 60+ 条断言 |

### 6.1 ring_integrity_test —— 槽位 CRC（`kCorrupt` 读者路径）

```
ok    SwitchOnRoundTrip
ok    BitFlipEveryBitIsCaught
ok    BitFlipInCrcFieldIsCaught
ok    SwitchOffIsByteIdentical
ok    LegacySegmentVersionRejected
ok    LoanChecksumsAtCommit
ok    TornIsNotCorrupt
ok    BorrowVerifiesInPlace
ok    BudgetAccountsForCrcBytes
ok    ChannelRejectsMismatchedSwitch
ok    ChannelCorruptIsNotDelivered
ok    HeaderMismatchAborts
ok    Performance

13/13 cases passed, 3174 check(s), 0 failure(s)

  完整性开销（publish+read 一帧，多轮取最小；CRC 后端 = aarch64-crc32）
  模式    槽位   |  off ns |   on ns |   +ns | 相对关闭 | 1 kHz  | 10 kHz  | 单核 1% 上限
  ---------+---------+---------+-------+----------+--------+---------+----------------
  copy      64 B |     71.8 |     79.6 |     +7.8 |    10.9% |   0.001% |    0.008% |    1282177 Hz
  copy    1024 B |     90.7 |    178.3 |    +87.5 |    96.5% |   0.009% |    0.088% |      114250 Hz
  copy    4096 B |    163.9 |    570.0 |   +406.2 |   247.8% |   0.041% |    0.406% |       24621 Hz
  copy   16384 B |    463.9 |   2055.2 |  +1591.3 |   343.0% |   0.159% |    1.591% |        6284 Hz
  copy   65536 B |   1964.6 |  10007.7 |  +8043.1 |   409.4% |   0.804% |    8.043% |        1243 Hz
  borrow    64 B |     63.8 |     74.2 |    +10.4 |    16.4% |   0.001% |    0.010% |      958115 Hz
  borrow 65536 B |    862.9 |   9137.4 |  +8274.5 |   958.9% |   0.827% |    8.274% |        1209 Hz
```

**定案：通过。** 三个必须单独看的点：

- **后端真的是硬件路径**：`CRC 后端 = aarch64-crc32`。这不是"编译了但走了 C 回退"——
  它证明 `getauxval(AT_HWCAP) & HWCAP_CRC32` 在本机为真，且内联汇编的 `crc32cx`
  真的被执行了（§9 会讲这一条为什么是本轮唯一需要盯的地方）。
- **硬件路径不是自证的**：同一次 ctest 里，`e2e_test` 的 `Crc32cKernelEquivalence`
  用 100 万条随机输入（长度到 1 MB、起点含非对齐）把硬件实现与**逐字节 C 参考实现**
  逐条对拍，`Crc32cKernelGoldenVectors` 再用 7 组固定向量（三种内核各算一遍）。
  自洽测试抓不到"写读两端一致地算错"，这两条能。
- **逐 bit 翻转全部被抓到**（`BitFlipEveryBitIsCaught`），包括 CRC 字段自己被翻转。
- **`TornIsNotCorrupt`**：并发覆盖被正确判成 `kTorn` 而不是 `kCorrupt`。这是弱内存序
  下最容易错的一件事——CRC 失败后必须**再读一次 mark**才能区分"帧坏了"和"校验期间被覆盖"。
  aarch64 上这个窗口比 x86 宽得多（x86 有 TSO，读读之间有隐含顺序），这条用例是专治它的。

开销数字是**ARM 上的真实成本**，也是本轮第一次拿到 aarch64 的数：64 KB 槽位开启校验后
publish+read 从 1.96 µs 涨到 10.0 µs（+409%）；按同一张表的 off 值折算，
单核 1% 的预算对应的帧率上限从约 5090 Hz（10 ms / 1.965 µs）掉到 1243 Hz。
这不是 bug，是 CRC 覆盖**整个槽位**的必然代价（槽位越大，CRC 比 memcpy 越贵），
而它在 ARM 上的相对代价更高是有结构原因的：`e2e.h` 里 x86 走 4 路并行 + 移位矩阵合并，
aarch64 只有 `crc32cx` 单链（代码里两条路径的写法就不一样）。

### 6.2 channel_auth_test —— `VerifyFrame` 在 Read/Borrow 之前

```
Mac64RoundTrip
Mac32RoundTrip
ForgedFrameWithValidCrc
    forged_len=20 rejected=2 accepted=2
UntaggedFrameRejected
    auth=mac64 accepted=0 rejected=1（bad_tag=1 bad_length=0）：**全部帧验签失败**。段布局已经对上…
NoneIsByteIdentical
WrongKeyAllDropped
    auth=mac64 accepted=0 rejected=5（bad_tag=5 bad_length=0）：**全部帧验签失败**…
OneWayEnableDiagnosis
    (a) 通道 "keel_auth_oneway_a_…" 的段布局与部署图不符：本端 auth=mac64（槽位 276 B），
        段头记录：槽位 256 B（推断**对端 auth=none**）…
    (b) 通道 "keel_auth_oneway_b_…" 的段布局与部署图不符：本端 auth=none（槽位 256 B），
        段头记录：槽位 276 B（推断**对端 auth=mac64**）…
    (c) …
AuthConfigRejects
DeploymentValidation
    ERROR E_AUTH_MODE_INVALID: 通道 "bad_mode" 的 auth=9 不是 none/mac32/mac64 之一…
    ERROR E_AUTH_PAYLOAD_TOO_LARGE: … payload_bytes <= 65535 …
    WARNING W_AUTH_MAC32_WEAK: 通道 "big" 使用 auth: mac32（4 B 标签）…
```

**定案：通过。** aarch64 特别相关的一条是 `ForgedFrameWithValidCrc`：
DataID 正确、CRC 重算正确、但没有密钥的伪造帧在**产品路径上被拒**（`rejected=2`）。
这说明认证校验确实排在交付之前，而不是"读出来再检查一下、坏帧已经交给调用方"。

`UntaggedFrameRejected` 与 `WrongKeyAllDropped` 的 `accepted=0 / bad_tag=N` 是 fail-closed 的
直接证据：无法验签的帧**一帧都不交付**，只是计数并给出诊断文案。

### 6.3 e2e_auth_test —— SipHash-2-4 覆盖整帧

```
...
    (sink=5163302669，非 0 表示两个循环都真的执行了)
ok    AuthThroughput

12/12 passed, 0 failure(s)
```

**定案：通过。** 3 遍都是 `12/12 passed, 0 failure(s)`。
标签覆盖整帧（含 `seq`），补上了 docs/52 F04 里"知道 DataID 且重算 CRC 的伪造帧能被接住"
这一条。黄金向量由**独立的 Python SipHash-2-4 参考实现**算出，不是自洽比较——
这一点在 aarch64 上尤其重要：如果实现里有一处把字节序搞反（`LoadLe16` 之外的地方用裸
`uint64_t` 读），黄金向量会立刻对不上，而自洽测试永远不会。

### 6.4 clock_health_test —— 墙钟异常 / 采样饿死 / NTP slew

```
keel clock_health_test
[1] 正常时钟
[2] 墙钟前跳 / 倒退
[3] 单调钟停摆
[4] 采样饿死 -> kUncertain
[5] NTP slew 不误报
[6] ReportTo -> Supervisor 降级（分级）
[7] F08：墙钟跳变 -> 融合输出停摆不再静默
      merged: clean=50 skew=0 resumed=700; clock_rejections=45 unpaired=5

全部通过
```

**定案：通过。** 0.01 s 的耗时曾让我怀疑它空跑，实际是**注入时钟**的纯逻辑测试
（time source 被替换成可编程的假时钟，所以不需要真的等 250 ms）。
7 段全部执行，`merged: clean=50 skew=0 resumed=700` 是真实计数。

### 6.5 graph_runner_health_test —— 挂起统计（`relaxed` store）

```
== 正常 1000 拍：无超期、无停滞
  1000 拍: max_tick=0.64 us, max_step=0.15 us, steps=2000
== 组件挂起 300 ms：挂起期间外部检出并定位，返回后计数追认
  挂起 300.08 ms；外部在 20.21 ms 检出（阈值 2×period=20.00 ms），位置 stage=step phase=1 node=1
  返回后: overruns=1 max_step=300.08 ms max_tick=300.08 ms stalled_ticks=1 deadline_misses=1
== per_node：两个不同周期的组件各自统计
  slow: steps=2 max=200.6 us; fast: steps=6 max=40.4 us
== 开销：1 万拍，健康统计开 vs 关
  统计开: 336.4 ns/拍，统计关: 352.7 ns/拍，新增: -16.4 ns/拍（-4.64%）
== 门控等待：stage=gate，与组件挂起可区分
  等待中: stage=gate phase=0 node=1；整拍 15.07 ms，stalled_ticks=0
== 关闭健康统计：stats() 照旧，health() 停更
  关闭后: ticks()=100, stats().steps=100, health().ticks=0
全部 127 项检查通过
```

**定案：通过。** 关键一条：**300 ms 的卡死被外部在 20.21 ms 检出**，并且定位到
`stage=step phase=1 node=1`。挂起检测依赖"另一个线程周期性读 `health()` 并和
`last_progress_ns` 比较"——这正是弱内存序下最值得怀疑的路径，aarch64 上工作正常。

`-16.4 ns/拍` 的负数是**测量噪声**（开统计反而更快，物理上不可能），不是回归；
同一项在 TSan 构建里是 `+363.5 ns/拍（+65%）`，那是插桩成本。这个数字只能看量级，
不能当基准。

### 6.6 sched_attr_test —— 创建期线程属性

```
== Keel 创建期线程属性 / SCHED_RR / nice 测试 ==
   euid=2002  逻辑核=14  默认栈=8192 KiB
[1] 栈大小：stack_kb 在 pthread_create 之前生效（组件内 pthread_getattr_np 读回）
       thin_256k     请求 stack_kb=256   实测=256   KiB  steps=60
       fat_1m        请求 stack_kb=1024  实测=1024  KiB  steps=60
       default_stack 请求 stack_kb=0     实测=8192  KiB  steps=60
[2] 创建期属性：ConfigureThreadAttributes 之后 attr 里的内容（不需要特权）
[3] SCHED_FIFO/RR + 非特权：pthread_create EPERM 只降级，不失败
       fifo_40  steps=61    create_error=1  priority_at_create=0 priority_applied=0
                priority_error=1  第一拍=SCHED_OTHER/0 stack=256 KiB
       rr_40    steps=61    create_error=1  … 第一拍=SCHED_OTHER/0 stack=1024 KiB
       [skip] 非特权（uid=2002）：创建期实时属性被内核拒绝（EPERM），已按设计降级为 SCHED_OTHER…
[4] 第一拍 …  [skip] 非特权：无法端到端验证「第一拍已在 SCHED_RR 上」…
[5] nice …  nice=-10: nice_applied=0 nice_error=13(Permission denied)
       [skip] 非特权：把 nice 调小需要 CAP_SYS_NICE（EACCES），已按设计降级运行
[6] ScheduleConfigError：非法组合逐个拒绝（Start 也拒绝）
[7] 映射层：rr / nice / stack 全部落地
检查 130 项，失败 0 项，跳过 3 项
ALL PASS
```

**定案：通过（含 3 条环境性 skip）。**

- `130 项 / 0 失败 / 3 跳过` 与 x86 基线（docs/66 的表：130 项断言 / 0 失败 / 3 个环境 `[skip]`）
  **逐数字相同**——这是本轮最强的"两架构行为一致"证据之一。
- 3 个 skip 的原因是本机 `euid=2002` 且 `ulimit -r 0`：没有 `CAP_SYS_NICE`，
  带 `SCHED_FIFO` 的 `pthread_create` 直接返回 `EPERM`。**这不是 ARM 的问题**：
  x86 那台也是非 root，跳过的是同样 3 个用例。
- 降级路径在 ARM 上被**真实走到**：`create_error=1`（EPERM）、`priority_applied=0`、
  第一拍 `SCHED_OTHER/0`，而**栈属性没有被降级一起丢掉**（`stack=256 KiB` / `1024 KiB` 仍然生效）。
  这证明 `pthread_attr_t` 里的栈属性与调度属性是分开处理的，正是这个模块的设计要点。

### 6.7 service_type_test —— 线格式 v1→v2 的 `type_hash`

```
全部通过：135 项检查，0 项失败
```

**定案：通过。** 3 遍都是 135/135。
线格式的偏移由 `ReqHeader`/`RespHeader` 的 `static_assert` 钉死，`type_hash` 在
24..32 B（v1 那里是 `sent_ns`）。aarch64 与 x86-64 都是 LP64、同样的对齐规则、
字段全是显式 LE 读写，所以布局不可能分叉——`static_assert` 在两边都会挡住改动。

> 一个诚实的边界：本轮**没有**做"x86 写 v1 头 / aarch64 读 v2 头"的混跑实验。
> `kVersionMismatch` 的分支是被单元测试覆盖的（构造一个 version=1 的头），
> 不是被两个真实架构的进程覆盖的。见 §10。

### 6.8 fault_matrix_test —— 故障矩阵

```
F06b  写者死在 loan 中途（半帧）     21.165  latest_seq 不推进 -> kEmpty；奇数标记被同 seq 覆盖…
F07   槽位池耗尽（缩小池）      0.001  PublishEx=kFull（同步）/ evicted_count+1 / 第二个 Subscriber::Open=nullopt…
F08   时钟跳变 250 ms       0.000  ClockMonitor jumped_forward / anomalies+1 / max_seen_jump≈250 ms…
F09   CPU 饱和                9.426  Scheduler 阶段平均迟到 > 基线 2× → Supervisor 降级 + throttle…
F10   链路分区 10 s（SIGSTOP 对端）    202.477  discovery 心跳静默 -> Reap 回收 + Supervisor degraded…

20450 checks, 0 failures, 0 cases without any observable signal, 0 skipped
```

**定案：通过。** `20450 项 / 0 失败 / 0 跳过`。
注意 F09 的判据是"阶段迟到相对基线的放大倍数"，不是绝对阈值——这在共享的 ARM 机器上
是唯一站得住的做法。F10 用了 `SIGSTOP`/`SIGCONT` 制造真实链路分区（202 ms 的观测窗口）。

### 6.9 keel_run —— 端到端 + 相位对齐停机

```
== --print-plan（线程数 / 核绑定 / 周期） ==
  ok   --print-plan -> 0（退出码 0）
   启动顺序  perception、planning
  ok   启动顺序 perception 先于 planning
  ok   --print-plan 后 /dev/shm 无残留
== --print-plan --json ==
  ok   --print-plan --json -> 0（退出码 0）
   keel-run 0.1.0 — 按部署图起一个真进程
   停机      到期（正常退出）
  ok   停机原因：到期
  ok   缺实现（--print-plan 预检）-> 4（退出码 4）
== SIGINT 优雅停机 ==
  ok   SIGINT -> 0（优雅停机）（退出码 0）
PASS: keel-run 端到端测试
```

**定案：通过。** 这一项直接验的是"相位对齐停机"：`--seconds` 到期时所有组件在**同一拍**
退出，SIGINT 时也是优雅停机而不是直接 `_exit`。
aarch64 上 7.87 s 跑完，`/dev/shm` 无残留（`--print-plan` 不建段的分支也被单独断言了）。

---

## 7. TSan on aarch64

```
cmake -S /tmp/keel-af3 -B /tmp/keel-af3/build-tsan \
  -DCMAKE_BUILD_TYPE=Release -DKEEL_WERROR=ON \
  -DKEEL_SANITIZERS=ON -DKEEL_SANITIZE=thread -DKEEL_BUILD_TESTS=ON -DKEEL_BUILD_BENCH=OFF
cmake --build /tmp/keel-af3/build-tsan -j6 --target ring_test param_test \
  graph_runner_health_test channel_auth_test -- -k
# 运行：
TSAN_OPTIONS="halt_on_error=0:second_deadlock_stack=1:history_size=7:print_suppressions=0" \
  setarch aarch64 -R ./<test>
```

```
ring_test                 TSAN_RUN_EXIT=0 tsan_warnings=0 tsan_fatal=0
param_test                TSAN_RUN_EXIT=0 tsan_warnings=0 tsan_fatal=0
graph_runner_health_test  TSAN_RUN_EXIT=0 tsan_warnings=0 tsan_fatal=0
channel_auth_test         TSAN_RUN_EXIT=0 tsan_warnings=0 tsan_fatal=0
```

**配置/构建**：`TSAN_CONFIGURE_EXIT=0`、`TSAN_BUILD_EXIT=0`，
`-- keel: sanitizers ON (-fsanitize=thread -fno-sanitize-recover=all)`。

**这不是"没插桩的空跑"**——先自证再谈结论：

```
$ ldd build-tsan/ring_test | grep tsan
	libtsan.so.2 => /lib/aarch64-linux-gnu/libtsan.so.2 (0x0000ffffb2ab0000)
$ nm build-tsan/ring_test | grep -c '__tsan'
22
```

`libtsan.so.2`（aarch64 版本）被真实链接，二进制里有 22 个 `__tsan_*` 引用。
运行日志也是真实的：`ring_test` 打出 12 个用例名、`channel_auth_test` 打出
`channel_auth_test: all cases passed`、`graph_runner_health_test` 打出 127 项完整输出。

### 7.1 ASLR：`-R` 是必要手段吗？

任务要求"TSan 需 `setarch aarch64 -R` 或等价手段"。我做了对照实验：

```
$ setarch aarch64 -R cat /proc/self/personality
00040000                      # ADDR_NO_RANDOMIZE 已置位
$ ./ring_test                 # 不关 ASLR，直接跑
...
12/12 passed, 0 failure(s)    # 同样通过，0 warning 0 fatal
$ setarch aarch64 -R ./ring_test
...
12/12 passed, 0 failure(s)
```

**结论：本机（内核 6.8.12-tegra，Jetson Orin）上 TSan 不需要关 ASLR 也能正常映射**——
两个方向都跑通，都没有 `unexpected memory mapping` 之类的 fatal。
正式跑批仍然统一用 `setarch aarch64 -R`（与 x86 侧脚本保持一致，也避免 ASLR
在某些地址布局下偶发撞 TSan 的 shadow 区）。

### 7.2 TSan 报告为空，能推出什么、不能推出什么

**能推出**：`marks` / `latest_seq` / 读者游标 / `running` / 发布槽位里的原子量 /
认证计数器 / `pthread_attr_t` 相关状态——这些**同步状态**没有数据竞争。

**不能推出**：seqlock 的**载荷**没有竞争。这是设计上的盲区，写在
`include/keel/detail/seqlock_barrier.h` 的文件头里：TSan 构建下载荷拷贝被表达成
`relaxed` 原子（`__atomic_load_n`/`__atomic_store_n`，aarch64 上编译成普通 `ldr`/`str`），
于是 TSan 把它归类为原子访问，不再报"与原子访问竞争"。

这样做的理由是：seqlock 的载荷**就是**被并发读写的普通内存，按 C++ 抽象机是 data race，
只是算法保证读者要么看到完整帧、要么检测到撕裂。TSan 没有 seqlock 模型，报出来的是
"Publish 的 memcpy vs ReadLatest 的 memcpy"这唯一一条无法回避的报告，会卡住整个跑批。

**所以本轮的 0 报告 = "同步状态干净"，不等于"载荷区干净"。** 载荷区的正确性目前靠
`ring_stress` 的序号/载荷一致性检查 + `ring_integrity_test` 的 CRC 校验 +
`TornIsNotCorrupt` 守。这个边界必须和结论一起读，否则"TSan 全绿"会被误读成比它实际更强的保证。

---

## 8. 弱内存序专项：逐条 happens-before 审查

任务点名了 5 处弱内存序敏感的改动。这里逐条给出**代码里的同步边**与**在 ARM 上的实际含义**，
而不是只说"跑过了"。

### 8.1 `ring.h` 槽位 CRC（`kCorrupt` 新状态）

写侧（`Publish`）：

```cpp
marks()[idx].store((seq << 1) | 1, std::memory_order_relaxed);   // 标记：写入中（奇数）
SeqlockWriteBarrier();                                           // release fence
SeqlockCopy(payload() + idx * slot_size, data, len);             // 载荷
crc()[idx].store(Crc32c(payload() + idx * slot_size, slot_size),
                 std::memory_order_relaxed);                     // CRC
marks()[idx].store(seq << 1, std::memory_order_release);         // 标记：可读（偶数）
h->latest_seq.store(seq + 1, std::memory_order_release);
```

读侧（`ReadLatest` / `ReadNext` / `BorrowNext`）：

```cpp
const uint64_t before = marks()[idx].load(std::memory_order_acquire);
if ((before & 1u) != 0 || (before >> 1) != seq) → kTorn;
if (integrity && !ChecksumOk(idx)) {                     // CRC 覆盖整个槽位
    if (marks()[idx].load(std::memory_order_acquire) != before) → kTorn;   // 并发覆盖
    → kCorrupt;                                          // 帧真的坏了
}
SeqlockCopy(out, payload() + idx * slot_size, slot_size);
SeqlockReadBarrier();                                    // acquire fence
if (marks()[idx].load(std::memory_order_acquire) != before) → kTorn;
```

**为什么 `crc()` 的 relaxed 存取是安全的**：它被夹在写侧的 `release` 标记与
读侧的 `acquire` 标记之间。aarch64 上 `marks()[idx].store(release)` 编译成 `stlr`，
`load(acquire)` 编译成 `ldar`；`stlr` 保证它之前的所有存储（载荷 + CRC）先于它可见，
`ldar` 保证它之后的所有加载（CRC + 载荷）晚于它。`relaxed` 在这两侧之间不承担排序责任。

**为什么 CRC 失败后必须再读一次 mark**：如果校验期间写者刚好覆盖了这个槽位，
读者会拿到"旧载荷的 CRC 值"与"新载荷"→ 不匹配。此时 mark 已经变了，必须判 `kTorn`
（重试语义）而不是 `kCorrupt`（数据错误语义）。后者会把一次正常的覆盖竞争**误报成
数据损坏**，并且把 `corrupt` 计数器污染成"有人交付过坏帧"的证据。

**ARM 与 x86 的差别在这里最大**：x86 的 TSO 让读读之间天然有序，读者很难观察到
"CRC 已变、mark 未变"的中间态；aarch64 的弱序会让这个窗口真实出现。
`TornIsNotCorrupt` 就是专门压这个窗口的用例，本轮 3 遍通过。

### 8.2 `channel.h` 认证校验（`VerifyFrame` 在 `Read`/`Borrow` 之前）

```cpp
// ReadAuthenticated：整帧读进内部缓冲 → 验签 → 只把载荷交给调用方
ring_->ReadLatest(reader_, read_buffer_.data(), read_buffer_.size(), out_seq);
if (!VerifyFrame(read_buffer_.data(), read_buffer_.size(), &payload_len))
    return dp::ReadStatus::kTorn;          // 帧不可用（已计数），一个字节都没交给调用方

// BorrowAuthenticated：先原地验签，成功才交出载荷指针
const dp::ReadStatus st = ring_->BorrowNext(reader_, &raw, &raw_len, out_seq);
if (!ok) { ring_->ReleaseBorrow(reader_); return kTorn; }   // 失败也必须归还槽位
```

内存序上这里没有新边：认证是**纯函数**（对一段已经由 `Read` 按 acquire 语义拷出来的
字节算 SipHash），不共享状态。真正的风险是**顺序**（先验后交）与**失败路径**（必须还槽位，
否则伪造帧变成 DoS）。两者都被 `ForgedFrameWithValidCrc` / `UntaggedFrameRejected` 覆盖。

`accepted_` / `rejected_*` 是 `relaxed` 原子：允许监控线程读到滞后的计数，这是有意的
（快照语义），不影响数据面。

### 8.3 `graph.h` 挂起统计（`Publish` 的 relaxed store）

```cpp
slots.ticks.store(ticks_, std::memory_order_relaxed);
slots.stalled_ticks.store(stalled_ticks_, std::memory_order_relaxed);
slots.last_progress_ns.store(tick_end_ns, std::memory_order_relaxed);
...
health_slots_->running.store(true, std::memory_order_release);   // Start
out.running = slots.running.load(std::memory_order_acquire);     // health()
```

**设计上就允许读到不一致快照**：`health()` 逐字段 `relaxed` 读，头文件明确写了
"不同字段不保证同一瞬间"。唯一有 release/acquire 的是 `running`（生命周期标志）。

这是一个**刻意的取舍**：给每拍加一个 `seq_cst` 发布会让数据面多一次 `dmb ish`，
而 `health()` 的用途是"人看/降级判据"，不是"精确审计"。
aarch64 上这个取舍的代价比 x86 大：`ticks` 与 `last_progress_ns` 可以互相超越，
监控线程可能看到"拍数涨了但进度时间戳没涨"的瞬时组合。当前测试用 20 ms 阈值 +
真实 sleep，掩盖了这个窗口（不是掩盖 bug，是这个窗口对判据无影响）。

### 8.4 `scheduler.h` 创建期线程属性（`pthread_attr_t`）

```cpp
pthread_attr_t attr;
pthread_attr_init(&attr);
ConfigureThreadAttributes(config, &attr);        // 栈大小 / EXPLICIT_SCHED / 策略 / 优先级
rc = pthread_create(&handle, &attr, &ThreadBody, this);
// 非特权：attr 里的实时策略让 pthread_create 直接 EPERM → 保留栈属性重建
```

内存序无关（线程创建本身就是同步点：`pthread_create` 的返回对子线程可见所有先前写入）。
真正的坑是**语义**：非特权的 `EPERM` 发生在 `pthread_create`，不是 `pthread_setschedparam`。
本机 `euid=2002`、`ulimit -r 0`，这条路被真实走到，降级后栈属性仍然生效（§6.6）。

### 8.5 `service.h` 线格式 v1→v2（`type_hash`）

```cpp
constexpr uint16_t kVersion = 2;      // v1 的 24..32 B 是 sent_ns，v2 换成 type_hash
static_assert(offsetof(ReqHeader, client_id) == offsetof(ReqHeader, client_id));  // v1/v2 共享偏移
```

布局约束靠 `static_assert` 钉死；字段全部显式 LE 读写（`LoadLe16`/`StoreLe16`）。
aarch64 与 x86-64 同为 LP64、同样的对齐规则 → 布局不可能分叉。
`type_hash` 的比对发生在**收包时**（`ServeRequest` / `CallEx`），不在数据面热路径上。

### 8.6 `runtime.h` 装配（`*out = std::move` 的 nullptr bug）

```cpp
inline Problem Runtime::Assemble(const RuntimeConfig& config, std::unique_ptr<Runtime>* out) {
    if (out == nullptr) return Problem{ErrorKind::kConfig, "Runtime::Assemble: out 是空指针"};
    ...
    *out = std::move(runtime);       // ← 第 1859 行，bug 修复点
```

`nullptr` 前置检查（1660 行）与最后一行移交所有权都在。这条 bug 的症状是"返回 ok 但
调用方拿到空指针"，在 aarch64 上不会以别的形式出现，但 `keel_run` 的端到端（§6.9）
会直接踩到——它装配 3 个组件并让它们跑满。通过。

### 8.7 `keel_run` 相位对齐停机

`Stop()` 走同一个相位对齐路径：所有组件在同一拍退出，然后 drain、join、
最后 unlink 段。`--seconds` 到期与 SIGINT 两条路径都被 e2e 断言覆盖，
并且 `/dev/shm` 残留被单独检查（`ok --print-plan 后 /dev/shm 无残留`）。

---

## 9. 这 7 个模块里，aarch64 上最可能有问题的那个

**零失败，但仍然要排序。** 用两个不同的透镜，答案不一样——两个都写出来，因为它们各自
指向不同的下一步动作。

- 透镜 A（**结构暴露面**）：哪里在 aarch64 上执行了 x86 不会执行的东西？失败模式有多硬？
- 透镜 B（**证据强度**）：哪一处的现有测试最不可能抓到错？

### 透镜 A 的第 1 名：`ring.h` 的槽位 CRC

**它是全树唯一一处"运行期分派到手写架构指令"的地方。**
`e2e.h` 在 aarch64 上用内联汇编 `__asm__(".arch_extension crc\n\tcrc32cx %w0, %w0, %1")`
发一条编译器不会自己生成的指令，可用性靠 `getauxval(AT_HWCAP) & (1<<7)` 在运行期判一次。
这带来两种 x86 上不存在的失败模式：

- HWCAP 若被虚拟化层/内核谎报 → **SIGILL**（进程直接死），而不是"慢一点"；
- 汇编块的入参/出参/字节序若有一处错 → 结果错。

**但证据比"结构暴露"看起来的要强**，我必须把这一点写清楚，否则会误导下一步的优先级：

1. `e2e_test` 的黄金向量（`Crc32cKernelGoldenVectors`）覆盖 **7 组**输入：`"123456789"`
   （0xE3069283）、空串与 `nullptr`（0）、`"The quick brown fox…"`（0x22620404）、
   256 字节递增 ramp（0x9C44184B）、4 个零字节（0x48674BC7）、非零 seed 两组——
   并且**三种内核（纯 C / slice-by-8 / 硬件）逐个比对**。
2. `Crc32cKernelEquivalence`（T-U-E2E-021）用 **100 万条随机输入**、长度覆盖到 1 MB、
   起点含 1/3/7 的非对齐偏移，把硬件路径与逐字节参考实现**逐条对拍**。
   这一条直接排除了"汇编块字节序搞反但写读两端自洽"的盲区——对拍的另一端是纯 C。
3. 在它之上才是 `ring_integrity_test` 的 13 个用例 / 3174 项检查（逐 bit 翻转、CRC 字段
   被翻转、`TornIsNotCorrupt`、Borrow 原地校验……）。

以上三条在 aarch64 上**全部通过**，所以今天没有 bug。

**仍然排第一的原因是残余风险的性质**：如果哪天它坏了，坏法是 SIGILL 或"静默算错"，
而不是"测试变红"。剩下的两个真实缺口：

- **跨架构互操作没有验过**：没有"x86 写一个槽位 → aarch64 读并校验 CRC"的实验。
  上面的对拍都是**同一台机器内**硬件 vs 软件。
- **读者热路径的代价**：校验从"拷贝之后"移到"拷贝之前"、覆盖整个槽位。实测 64 KB
  槽位 +409%（1.96 µs → 10.0 µs），单核 1% 的帧率上限从约 5090 Hz 掉到 1243 Hz。
  `crc32cx` 单链（x86 侧是 4 路并行 + 移位矩阵合并），所以"x86 上还能接受"的配置
  在 ARM 上会先撞到这堵墙。

**可证伪的下一步实验**（成本 ≈ 半小时）：
在 x86 上用一个 64 KB 槽位写满 1000 帧（段文件保留），把段文件原样拷到 Jetson 上，
用 attach 路径逐帧 `ReadNext` 并校验 CRC。这能证明"x86 写的槽位 aarch64 读得对"。

### 透镜 B 的第 1 名：`graph.h` 的挂起统计

**它是唯一一个"设计上就允许读到不一致快照"的对外 API，也是现有测试最不可能抓到错的地方。**

- 全部字段 `relaxed`，只有 `running` 是 release/acquire；
- x86 的 TSO 让读者几乎总能看到"单调推进"的假象，aarch64 不会给这个假象；
- 当前测试用 20 ms 阈值 + 真实挂起，窗口被 sleep 掩盖；
- 一个 1 ms 轮询的监控在 aarch64 上可能看到 `ticks` 领先 `last_progress_ns` 的瞬时组合。
  头文件已声明"不保证同一瞬间"，所以这**不是 bug，是契约**——但它是 ARM 上第一次
  会被真实观测到的地方，也是最可能被现场误报成"卡死"的地方。

**可证伪的下一步实验**：1 ms 轮询 + 不变量断言（`ticks` 单调、`last_progress_ns <= last_tick_ns`、
`running=true 时 stalled_ticks <= ticks`），在 aarch64 上压 10 分钟。若出现违例，就是契约漏洞。

### 其余 5 个（低风险，按理由强弱）

| 模块 | 为什么低 | 已有防线 |
|------|----------|----------|
| `channel.h` 认证 | 纯函数 + 显式 LE 读写，无架构分支 | 独立 Python SipHash 黄金向量；伪造帧用例 |
| `service.h` type_hash | 布局靠 `static_assert` 钉死；LP64 两架构一致 | 135 项检查（含跨版本拒绝） |
| `scheduler.h` 创建期属性 | 与内存序无关；EPERM 路径在非 root 两架构上都真实走到 | 130 项 / 3 skip，与 x86 逐数字相同 |
| `runtime.h` 装配 | 纯控制流；nullptr 检查已加 | `keel_run` 端到端 |
| `keel_run` 相位停机 | 用户态编排，不碰内存序 | e2e 60+ 条断言 |

**一句话**：如果问"哪一处坏了后果最硬"，是 **ring 的硬件 CRC 路径**——它是唯一执行
x86 不会执行的指令、且失败方式是 SIGILL 或静默算错的地方；如果问"哪一处最可能被现场
误报成故障"，是 **graph 的 health 快照**——它是唯一一个"允许不一致"的对外契约，
而 aarch64 会第一次把这个不一致暴露给调用方。

---

## 10. 这一轮没覆盖的（诚实清单）

1. **RT 优先级端到端未验。** `euid=2002` + `ulimit -r 0` → `SCHED_FIFO` 的
   `pthread_create` 返回 `EPERM`，3 个用例 `[skip]`。要覆盖必须
   `root` 或 `setcap cap_sys_nice+ep`。x86 侧同样没覆盖，不算回归。
2. **TSan 只跑了 4 个二进制**（ring / param / graph_runner_health / channel_auth）。
   `fault_matrix_test`（20450 项、最重的并发测试）**没有**在 TSan 下跑——
   docs/73 记录过它在 x86 TSan 下会报跨线程普通变量，本轮没有在 ARM 上复核那条报告。
3. **TSan 看不见 seqlock 载荷**（§7.2），这是设计盲区，不是本轮遗漏。
4. **ASan/UBSan 本轮没跑**（不在任务范围）。x86 侧结果在 docs/73。
   `Publish(nullptr, 0)` 那条 UBSan 真报已在 x86 上确认并在 `SeqlockCopy` 里挡住（n==0 提前返回）。
5. **全量 ctest 只跑了 1 遍**（重点 9 项各 3 遍）。若要压 flaky，应
   `ctest --repeat until-fail:5`。
6. **没有跨架构共享内存互操作实验**（x86 写 → aarch64 读），§9 给出了设计方案。
7. **`/dev/shm` 里有 12 月 15 日的 soak 残留**（§2），说明异常退出的清理路径缺失。
   与本轮无关，但值得单开一项。

---

## 11. 复现

脚本在 `armverify/armfinal3/`（只读环境 + 只写 `/tmp/keel-af3/logs`，不改源码）：

```bash
# 0) 推送（Windows 侧）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target jetson -Dir /tmp/keel-af3 -Push -Fresh

# 1) 环境快照 + 指纹
bash /tmp/keel-af3/armverify/armfinal3/00_env.sh

# 2) 整树 Release -Werror（-- -k 一次列出所有失败）
bash /tmp/keel-af3/armverify/armfinal3/01_build.sh

# 3) 42 头自包含
bash /tmp/keel-af3/armverify/armfinal3/02_headers.sh

# 4) 全量 ctest（串行）
bash /tmp/keel-af3/armverify/armfinal3/03_ctest.sh

# 5) 重点 9 项 × 3 遍
bash /tmp/keel-af3/armverify/armfinal3/04_focus.sh

# 6) TSan 4 个二进制（setarch aarch64 -R）
bash /tmp/keel-af3/armverify/armfinal3/05_tsan.sh
```

日志（`/tmp/keel-af3/logs/`）：

| 文件 | 内容 |
|------|------|
| `env.txt` / `env_after.log` | 跑前 / 跑后环境快照 + 源码指纹 |
| `configure.log` / `build.log` | 构建 |
| `headers.log` | 42 头逐个结果 |
| `ctest_list.log` / `ctest.log` | 测试清单 / 全量结果 |
| `focus_<test>.log` | 每个重点测试 3 遍的完整输出 |
| `focus_keel_run.log` / `focus_keel_run_cli.log` | keel-run e2e / CLI |
| `tsan_configure.log` / `tsan_build.log` / `tsan_<test>.log` | TSan |
| `tsan_ring_plainaslr.log` | ASLR 对照实验 |
| `naskip_lat.log` / `naskip_jit.log` / `naskip_soak.log` | "空绿反证"抽查 |

---

## 12. 结论

- 整棵树在 **aarch64 / GCC 13.3.0 / CMake 3.28.3 / 内核 6.8.12-tegra** 上
  Release `-Werror` **一次干净通过**（77 target / 0 error / 0 warning / 65 s）。
- **42 个公开头**全部自包含可编译。
- **全量 ctest 72/72 通过**（257.58 s），零失败、零超时、零 ctest 级跳过；
  没有需要定案的失败项。空绿反证：重点测试打印了 20450 / 127 / 135 / 130 / 3174 / 12 / 7 段
  的真实检查数，三个测量类测试产出了真实数字（`soak_test` 120 s 内 1199988 帧、
  `lat_1mb` 的 L_e2e p99=333 µs、`jit_w5` 的完整 ROUND JSON）。
- **重点 9 项全绿**（8 个二进制各 3 遍 + `keel_run` 2 次），包括 300 ms 挂起被 20.21 ms 检出、
  130 项 sched 断言与 x86 逐数字相同。
- **TSan 在 aarch64 上 0 报告**（4 个二进制，`libtsan.so.2` 真实链接、22 个 `__tsan` 符号），
  并且本机不需要关 ASLR——`setarch -R` 与直接跑都通过。
- **没有发现 ARM 真问题。** 最值得继续盯的是 **ring 的硬件 CRC 路径**（唯一执行不同指令、
  且自洽测试抓不到错的地方），其次是 **graph 的 health 快照契约**（唯一允许不一致的对外 API）。

> 指纹 `24d36486e69a6553d4f6aac82825cfa5`。本文所有数字都来自这一次构建、这一台机器。
