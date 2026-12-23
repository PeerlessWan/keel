# 57 · 两个被摘下 ctest 的测试：校准与定案

> 平台：Linux x86-64（16 核，GCC 13.3.0，Release `-O2 -Wall -Wextra -Werror`）。
> 验证状态：已验证。最后同步：2026-12-16。
> 范围：`tests/fuzz_yaml.cc`、`tests/jit_w5.cc`、`include/keel/yaml.h`（仅
> `ParseSequence` 的一处分支、两行调用）、`CMakeLists.txt`。**没有**改
> `scripts/remote.ps1` / `remote.sh`。

## 1. 结论摘要

| 测试 | 摘出 ctest 前的症状 | 定案 | 处理 |
|---|---|---|---|
| `fuzz_yaml` | `fuzzer 自检失败：种子 24 期望 ok=0，实际 ok=1` | **种子/测试装置错，不是解析器变宽松**：种子 24 的 7 字节被 `const char*` 在 NUL 处截成 5 字节的合法文档 | `Seed::text` 改为按字面量数组长度构造的 `std::string`；自检报错时打印字节数 |
| `fuzz_yaml`（修完自检后） | iter 185，65 530 字节输入，SIGSEGV | **真解析器漏洞**：行内 `- - - ...` 递归时 `ParseSequence` 原样传 `depth`，`kMaxDepth` 不生效，32 760 层递归栈溢出 | `ParseSequence` 里 `ParseBlock` / `ParseMapping` 改传 `depth - 1` |
| `jit_w5` | `--plan smoke` 退出 1，`完成：8 个问题` | **不是硬阈值问题**：8 个问题全是 `thin`（样本 < 10 000）；但绝对抖动在共享机上也没有可比性 | 新增 `--gate`：空载/加载**逐轮配对**判 p95 放大倍数，多数轮通过；p99 仍报告；前提不满足时 `[skip]` + exit 0 |

两个测试都恢复了 `keel_add_test`。全量 ctest 结果见 §4。

---

## 2. `fuzz_yaml`：种子 24 的定案与随后暴露的解析器漏洞

### 2.1 失败现象

```
$ ./build/linux/fuzz_yaml --iters 50000
fuzzer 自检失败：种子 24 期望 ok=0，实际 ok=1
错误：
```

种子 24 在 `kSeeds` 里写的是：

```cpp
{"a: 1\n\x00\n", false},  // 控制字节
```

### 2.2 种子 24 到底是几字节

字面量 `"a: 1\n\x00\n"` 的真实字节是 **7 个**：

```
61 3a 20 31 0a 00 0a
a  :  space 1 \n NUL \n
```

但旧实现把种子存成 `const char*`：

```cpp
struct Seed { const char* text; bool expect_ok; };
```

而 `Parse` 的签名是 `Parse(const std::string&)`。从 `const char*` 隐式构造
`std::string` 走的是 `strlen`，**第一个 NUL 就是结尾**，所以自检实际交给解析器的是
5 字节的 `"a: 1\n"`——一份完全合法的顶层映射。

独立验证程序（同一份 `yaml.h`）：

```
C-string : size=5 ok=1 errors=0
真字节串 : size=7 ok=0 errors=1 | 第 2 行第 1 列: 出现非法控制字符（字节 0x00）；配置只允许可见文本
```

`yaml.h` 的 `HandleLine` 对每个字节做 `byte < 0x20 || byte == 0x7F` 检查（`0x00`
命中，列号按字节计），所以解析器**没有**放行控制字节；是测试装置先把 NUL 丢了。

**定案：种子/传输错，不是解析器漏洞。** 但这不是"改个种子"就完事：只要 `Seed`
仍用 `const char*`，以后任何含 NUL 的种子都会静默截断。修法是让 `Seed` 的构造
函数拿到数组长度：

```cpp
template <size_t N>
Seed(const char (&literal)[N], bool ok) : text(literal, N - 1), expect_ok(ok) {}
```

`N - 1` 是字面量的真实字节数（去掉结尾的 `'\0'`），NUL 原样进入 `Parse()`。
自检失败信息也加上字节数（`种子 24（7 字节）`），避免下次再把"截断后的输入"当成
"解析器行为变化"。

没有把种子 24 换成 `\x01`：控制字节是一类契约（`kControlByte` 变异也会插入
NUL），换掉等于放弃覆盖这一类里的最关键字节。

### 2.3 自检修好后 fuzz 立刻抓到的真问题：`- - -` 栈溢出

修完种子后第一次跑 50 000 次，在 iter 185 崩溃：

```
[fuzz] 未处理信号 11；seed=12345 iter=185 strategy=structure
[fuzz] 崩溃上下文：signal=11 seed=12345 iter=185 strategy=structure op=join-lines
      输入字节=65530 已保存到=build/fuzz/corpus/yaml/12345-iter185-crash.bin
```

崩溃输入是一行 65 530 字节的 `- - - ... - x`（经 `join-lines` 从深层列表种子拼成）。
栈回溯在约两万帧里只重复两个地址，指向递归调用对。

源码位置：`include/keel/yaml.h` 的 `ParseSequence`，`- - item` 就地展开分支：

```cpp
line.content = rest;
line.indent = rest_column - 1;
if (StartsDash(rest)) {
    node.items.push_back(ParseBlock(line.indent, depth));   // ← 原样传 depth
} else {
    node.items.push_back(ParseMapping(line.indent, depth)); // ← 原样传 depth
}
```

`ParseBlock` → `ParseSequence` → `ParseBlock` 每层都拿到同一个 `depth`，`depth`
永远到不了 0，`kMaxDepth = 32` 对这条路径完全失效；每层 `- ` 只多 2 字节，64 KiB
的单行限制又刚好放得下 32 760 层，于是栈溢出。

用"把这两处改回 `depth`"的旧头文件 + ASan 做最小复现（32 760 层，65 522 字节）：

```
==ERROR: AddressSanitizer: stack-overflow
    #6  ... Parser::ParseSequence(int, int)  yaml.h:685
    #7  ... Parser::ParseBlock(int, int)     yaml.h:556
    #8  ... Parser::ParseSequence(int, int)  yaml.h:696
    #9  ... Parser::ParseBlock(int, int)     yaml.h:556
    ...（同样两帧重复数百次）
```

修成 `depth - 1` 后，同一个输入返回：

```
bytes=65522 ok=0 errors=1 first=第 1 行第 65 列: 嵌套深度超过上限 32 层
```

崩溃输入文件的 `--replay`：3.478 ms，0 条断言失败、0 异常。

自检种子表新增第 27 条（40 层 `- - ... x`，期望拒绝）作为确定性回归锚点：
不依赖随机算子在 5 万次里是否恰好生成 32 层以上的 `- -`，每次自检都会走这条
路径。

**为什么这是真问题而不是测试造出来的边界**：65 530 字节小于文档写的单行上限
65 536 字节，完全合法的"大小"；解析器在部署配置的加载路径上直接吃任意文件。
一个 64 KiB 的文本就能把进程打崩，是启动路径的 DoS，不是理论边界。

### 2.4 fuzzer 自身的三处校准

自检修好之后，fuzzer 的断言本身也有三处与解析器契约不一致，逐条定案：

**（a）空列表是合法的。** 种子 3 明确有 `c: [ ]`，解析器把它解析成
`kSequence` 且 `items` 为空。`CheckNode` 却断言 `!node.items.empty()`，于是
`deep-flow-nest` 造出的 `[]` 必然报错。列表的契约是"只有 items、没有映射字段"，
不是"必须非空"；删掉非空断言。

**（b）`kMaxDepth` 约束的是块（容器）层数，不是节点路径长度。** 32 层容器
（映射/列表）的最后一个键可以挂一个 `null`/标量叶子，路径上是 33 个节点。旧
`CheckNode` 对每个子节点都 `depth + 1`，把叶子也算一层，`deep-key-nest` 在
"32 层 + null"时误报 `depth <= kDepthLimit`。现在只有子节点本身是映射/列表时
才 +1，标量/空值继承父容器的层数；深度上限仍能抓住第 33 层容器。

**（c）`deep-key-nest` 的构造是 O(levels²)，会把 ctest 拖成小时级。**
每层 `k:` 前面补 `index * unit` 个空格，32 768 层、unit=2/4 要构造 1–2 GB 文本。
实测 2 000 次迭代 **163 s**（约 12 次/秒），50 000 次要一个多小时。深度上限只有
32 层，512 层对"验证 kMaxDepth"已经足够；4 MiB 整文件上限由 `kHugeInput` 覆盖，
64 KiB 单行上限由 `kDeepDashNest` / `kLongLine` 覆盖。cap 到 512 后 50 000 次
约 **15 s**（3 300 次/秒）。

### 2.5 fuzz 复核结果

```
--iters 50000  seed=12345  exit=0  wall=13.72 s  断言失败=0 异常=0
--iters 50000  seed=1      exit=0  wall=14.95 s  断言失败=0 异常=0
--iters 50000  seed=999    exit=0  wall=14.71 s  断言失败=0 异常=0

--replay 12345-iter185-crash.bin  exit=0  3.478 ms  0 断言
--replay 12345.bin                exit=0  0.070 ms  0 断言
--replay 12345-iter149.bin        exit=0  0.025 ms  0 断言
```

---

## 3. `jit_w5`：从"绝对抖动门禁"改成"自适应放大倍数门禁"

### 3.1 旧 smoke 为什么必然红

旧实现其实没有抖动阈值；`--plan smoke` 退出 1 的原因是 `PrintLevel` 把
`thin`（样本 < 10 000）计进了 `problems`：

```
[thin] ctrl1k 只有 2899 个样本，p99.9 统计意义不足
... 4 个组件 × 2 档
完成：8 个问题
```

即使把 `thin` 从退出码里拿掉，绝对抖动也不能当门禁。同一份代码、同一台机器
（16 核，load 15 / 整机 busy 99.6%）的实测：

| 档位 | ctrl1k p99（各轮/合并，µs） | 说明 |
|---|---|---|
| 空载 0/0/iso | 49.1 / 0.53（两轮） | 同样的空载，差 90 倍 |
| 加载 4/0/iso | 1.94 / 1.75 | 比空载还低 |
| 加载 4/0/own | 2 946 / 2 946 | 忙线程钉到控制核，CFS 直接饿死 1 kHz 环（1179 个丢周期） |

`own` 档的大数字是"没有 SCHED_FIFO / isolcpus 时的平台现实"，不是被测代码的
回归；拿它做门禁等于要求 CFS 提供实时保证。所以门禁用 `iso` 档，判"加了 4 个
背景忙线程后，控制环相对**同一进程刚测出的空载基线**放大了多少"。

### 3.2 判据

`--gate` 固定跑两档、交错 3 轮、每轮 2 s（ctest 约 13 s）：

* 空载 `0/0/iso`：只跑 5 个组件 + 10 kHz 数据面，没有压力线程；
* 加载 `4/0/iso`：4 个 CPU 忙线程钉到非保留核（核数 < 8 时不钉核，直接 skip）。

每轮取 ctrl1k 的 `jitter p95` 作判决，`p99` 继续打印/进 JSON 供人看尾部
（判决不用 p99 的理由见下）。判决**逐轮配对**：第 i 轮加载 p95 只跟第 i 轮
空载 p95 比（两轮在时间上相邻，整机突发对它们同向影响）：

```
每轮上限 limit_i = max(3.0 × max(idle_p95_i, 2.0 µs), idle_p95_i + 15.0 µs)
违规轮数 violations = count(loaded_p95_i > limit_i)
通过条件：violations <= (轮数 - 1) / 2        // 3 轮最多 1 轮违规
```

参数与依据：

| 参数 | 值 | 依据 |
|---|---:|---|
| 放大上限 | 3.0× | 安静机器上正确代码的加载/空载 p95 比实测 0.71–2.73（§3.4），留出余量 |
| 基线地板 | 2.0 µs | 防止空载 p95 只有 0.1 µs 时把 1 µs 噪声算成 10 倍 |
| 加性余量 | 15 µs | 安静机器上的噪声带；100 µs 注入仍远超上限 |
| 基线可用上限 | 25 µs | p95 > 2.5% 周期时，100 µs 回归淹没在噪声里，判不了 |
| 外部 busy 上限 | 60% | 整机 busy 扣掉本进程贡献；再高基线不可信 |
| load1 上限 | 1.0 × 核数 | 与上一行互为兜底 |
| 单步 p50 上限 | 20 µs | 实测 0.14–0.44 µs；超过说明抖动来自环自身算不完，不是调度 |
| 每轮样本下限 | 80% × 2 s × 1 kHz | 达不到说明调度器没按节拍跑 |
| 压力线程 CPU 增量 | ≥ 150% | 确认 4 个忙线程真的在跑（cgroup 限额时 skip） |

为什么判决用 p95、却仍报告 p99：一个 20 ms 的 CFS 时间片在 1 kHz × 2 s 窗口里
只影响约 1% 的间隔（20 个），却足以把 p99 从 5 µs 推到 1 ms——这是宿主抢占，
不是"负载把控制环放大"，拿它判红就是拿环境当回归。100 µs 阳性对照影响 6.25%
的间隔（每 32 拍注入一次、每次影响前后两个间隔），p95 稳稳落在 100 µs 上；
也就是说，p95 把"**5% 以上的拍变差**"当作回归，正好绕开 1% 级宿主抖动。
p99.9 的正式测量仍由 `--plan full --seconds 100 --rounds 3` 负责。

为什么还要"逐轮配对 + 多数"：p95 本身已经对 1% 级突发不敏感，但整机突发
可能连续命中两轮。实测用合并样本 p99/中位数时出现过假红（空载中位 9.1 µs、
加载某轮 124 µs，而另一轮空载 p99 也被推到 999 µs）；配对后那一轮的上限同步
抬高，只剩 1/3 轮违规 -> pass。中间版本（已用配对，但仍把空载 p99 > 150 µs
判红）在外部 busy 45% 时 8 次里 4 次 `baseline-broken` 假红：2 s 窗口内一个
20 ms 的 CFS 时间片就能让 1% 的拍晚 1 ms。现在基线 p95 > 25 µs 一律 skip，
不再把"环境测不准"判成"环坏了"。

### 3.3 前提与 `[skip]`

判决顺序：harness（轮次/样本/ctrl1k）→ 单步 p50 → 核数 → 外部负载/load1 →
空载基线 → 压力线程 CPU → 放大判据。其中 harness / 单步异常直接判红；
核数、外部负载、空载基线、压力线程 CPU 不满足时：

* `[skip]` 且 exit 0；
* 打一行 `GATE {"verdict":"skip","reason":"...",...}`，reason 明确是
  `env-ncpu` / `env-busy` / `baseline-noisy` / `stress-cpu` / `harness-*`；
* **不是"通过"**：日志里能看见测量前提不成立。

这比"放宽阈值"诚实：空载 p95 已经 30 µs 时，100 µs 回归根本不可判，给绿色是
自欺；给红色是把环境当回归。已知残余盲区：真实回归若只把空载 p95 从 1 µs 抬到
30–150 µs，会被 `baseline-noisy` 记成 skip 而不是 fail；绝对值回归由
`scheduler_test` / `--plan full` 的正式测量覆盖。

### 3.4 阳性对照：判据必须能失败

`--inject-delay-us 100`（只允许和 `--gate` 一起用）在**加载档**每 32 拍、在
`Probe` 记录"进入 Step 的时刻"之前忙等 100 µs：

* 只注入加载档：模拟"负载下才暴露的唤醒延迟回归"，空载基线保持干净；
* 每 32 拍注入一次而不是每拍：调度器按绝对周期点唤醒，**每拍固定加 100 µs
  只是恒定相位偏移，相邻间隔仍是 1 ms，jitter 为 0**；真实回归是偶发的唤醒
  晚到，所以注入也必须是偶发的（每 32 拍 -> 6.25% 的间隔被推 100 µs）。

干净窗口（load1 4.8，外部 busy 13%）的实测：

| 运行 | 空载 p95 各轮 | 加载 p95 各轮 | 上限 | 违规 | 判决 |
|---|---|---:|---:|---:|---|
| 正常 | 5.455 / 6.892 / 7.300 | 5.739 / 8.116 / 8.184 | 20.46 / 21.89 / 22.30 | 0/3 | **PASS**，放大 1.18× |
| 注入 100 µs | 6.127 / 8.125 / 8.144 | 98.407 / 98.681 / 99.267 | 21.13 / 24.38 / 24.43 | **3/3** | **FAIL**，放大 12.15×，exit 1 |

注入时 `step_p50 = 0.195 µs`（与正常无异）：延迟发生在记录进入时刻之前，不算
Step 工作量，所以只有相邻间隔判据能看见它——这正是门禁要验证的东西。

同一窗口连续 8 次正常 `--gate`：8/8 PASS（0 fail，0 skip）；连续 2 次注入：
2/2 FAIL（均为 3/3 违规）。另外在 6 个外部 CPU 忙核（外部 busy 37.6%、
load1 7.7）下再跑 8 次：8/8 PASS（例：空载 p95 2.6 µs / 加载 7.2 µs，
放大 2.73×），没有把外部负载判成回归。

### 3.5 ctest 参数

```cmake
keel_add_test(jit_w5 ARGS --gate TIMEOUT 300)
```

`--gate` 下不再打印 `thin` 警告、也不把它计入退出码；样本充足性由门禁自己的
`min_samples` 检查负责。运行时间约 13 s。

---

## 4. 整树门禁结果

构建：`bash scripts/build_linux.sh --build --jobs 12`，`-Werror` 下 **0 warning**。

```
100% tests passed, 0 tests failed out of 56
Total Test time (real) = 215.61 sec
```

两个恢复的测试：

| 测试 | ctest 用时 | 结果 |
|---|---:|---|
| `jit_w5`（`--gate`） | 12.08 s | Passed（当时的负载下判 pass 或明确 skip） |
| `fuzz_yaml`（`--iters 50000`） | 13.15 s | Passed（5 万次迭代，0 断言/0 崩溃） |

数量对账：校准开始时基线是 51 项；恢复 `jit_w5` / `fuzz_yaml` 两项 = 53；
校准期间其他 agent 又新增了 `kidl` / `ports_test` / `service_spec_test` 三项
（本任务没有改它们），所以当前是 **56 项全绿**。

---

## 5. 同类"环境依赖"风险清单

按风险从高到低。除 `jit_w5` / `fuzz_yaml` 外，本轮没有改这些测试；列出来是
给后续校准排优先级。

| 测试 | 环境依赖机制 | 证据 | 建议 |
|---|---|---|---|
| `coalesce_test` | 子进程 `Notifier::Wait` 硬超时 2 s，超时 exit 4；主进程把 `child_exit != 0` 判失败。4 轮 100 kHz 生产/消费，负载高时子进程可能等不到第 N 条 | `coalesce_test.cc:10-18, 86-91, 450`；文件头自己记录了 aarch64 上正是这条变红 | 超时按 load1 放大，或在 `progress == kSamples` 已闭合时把 exit 4 记为 skip 而不是 fail |
| `lat_1mb` | 有 `max_load=6` + 静核门限 + `INCONCLUSIVE` 回退，但最终 exit 仍看 `child_ok` / `publish_fail`；负载高时 fork/共享内存/写者可能失败 | `lat_1mb.cc:1283-1297, 2014-2022` | 无效轮次占比高时显式 skip；`publish_fail` 区分"背压"与"真失败" |
| `ring_stress` | `writer.max_stall_ns <= kLeaseNs * 8`（1.6 s）是绝对挂钟上限；写者线程被整机抢占超过 1.6 s 就红 | `ring_stress.cc:45, 455-456, 555-556` | 与 `jit_w5` 同思路：先测空载 stall 基线，判放大或 skip |
| `clock_test` | 跨进程启动差 `diff < 50 ms`；重载下 fork/exec + 动态链接可能超过 50 ms | `clock_test.cc:486-498` | 阈值放到 200 ms 或按启动阶段单独计时 |
| `wakeup_test` / `shm_rtt_test` | 握手/唤醒 `Wait` 2 s 超时；极端负载下可能超时 | `wakeup_test.cc:36, 89, 215`；`shm_rtt_test.cc:135` | 低风险；超时信息已打印，可加一次重试 |
| `shm_ring_test` / `borrow_shm_test` / `loan_xproc_test` | 共享资源依赖：`/dev/shm` 容量、段名冲突、fork 配额。并发 agent 同时跑会互相影响 | README 记录的早期 `loan_xproc_test` 偶发失败；`shm_rtt_test.cc:185` 有容量 skip | 段名带 pid（已有）；`/dev/shm` 不足时 skip 而不是 fail |
| `phase_test` | CPU 占用判据依赖宿主噪声；但已有自适应 skip（`wake_p99 > 150 µs` 或 head 顶到 spin 上界） | `phase_test.cc:421-433` | 保持；这是"同类问题已经处理对"的样板 |
| `lvis_test` / `lvis_sweep` | 会打印 PASS/FAIL 文本，但测量模式恒 exit 0 | `lvis_test.cc:313-324`；`lvis_sweep.cc:1632-1633` | 无需改；它们不是门禁 |
| `fuzz_e2e` / `fuzz_config` / `fuzz_recorder` | 纯 CPU，无时间断言；只受超时影响 | CMake `LABELS "slow;fuzz"` | 无需改 |

---

## 6. 复现命令

```bash
# 远端（标准配方；-Dir /tmp/keel-cal）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-cal -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-cal -InRepo \
  -Command "bash scripts/build_linux.sh --build --jobs 12"

# fuzz_yaml：自检 + 5 万次
./build/linux/fuzz_yaml --iters 50000
./build/linux/fuzz_yaml --replay build/fuzz/corpus/yaml/12345-iter185-crash.bin

# jit_w5：门禁 / 阳性对照
./build/linux/jit_w5 --gate
./build/linux/jit_w5 --gate --inject-delay-us 100

# 全量 ctest
ctest --test-dir build/linux --output-on-failure
```
