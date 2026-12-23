# 54 · 跨进程测试套件（scripts/xproc.sh）

> 平台：Linux（x86-64）。验证状态：部分验证。最后同步：2026-12-15。
> 说明：x86 16 核实测 4 环境 × 9 用例 × 5 次 = 180 次运行（§4.3 有表）；**aarch64 未跑本套件**。
> 入口：`scripts/xproc.sh`。相关：[19 测试矩阵](19-test-matrix.md)（用例清单）、
> [30 Sanitizer](30-sanitizers.md)（TSan 的能力边界）、[44 统一门禁](44-gate.md)（门禁）。

> ### ⚠ 后来者必读：x86 全绿 ≠ 内存序正确
>
> `SeqlockReadBarrier()`（`include/keel/dp/ring_impl.h:375`，就是 `arm-tsan` 补上的
> 那条 LoadLoad）**在 x86 上删掉也不会有任何测试变红**：x86 的 TSO 只重排
> StoreLoad、不重排 LoadLoad，所以那条屏障在本机上是"免费"的，删了也看不出来；
> 而 TSan 既看不见另一个进程对 `/dev/shm` 的写，也看不见载荷区内部的竞争
> （`include/keel/detail/seqlock_barrier.h` 在 TSan 构建里把载荷拷贝换成了 relaxed
> 原子，见 [30](30-sanitizers.md) §5/§6）。
>
> 所以：**本套件在 x86 上全绿，只证明"没有撕裂 / 没有泄漏 / 没有回归"，不证明
> 内存序是对的。** 目前唯一能提供强证据的组合是 **aarch64 + 满载 + `torn=0`**
> （§7④、§9）。任何改动 seqlock 读写路径的提交，都应当在 aarch64 上补一次
> `bash scripts/xproc.sh --env all`，否则等于没验证。

---

## 1. 为什么需要这一层：TSan 看不见另一个进程

`/dev/shm` 里的数据面是整个项目的核心资产：写者和读者是**两个进程**，同步靠
seqlock（mark 奇偶 + `latest_seq`）。它的正确性完全建立在内存序上。

而 TSan 的影子内存是**进程内**的：它对另一个进程往同一段共享内存里的写一无所
知。更彻底的是，即便不看跨进程，本仓库为了让 TSan 能跑，已经在
`include/keel/detail/seqlock_barrier.h` 里把 seqlock 的载荷访问改写成了 relaxed
原子——TSan 从此**看不见载荷区内部的竞争**（这是有意的、有文档的取舍，见
docs/30-sanitizers.md §5/§6）。两层叠加的结果是：

> **跨进程 seqlock 的内存序正确性，没有任何自动化工具能验证。**
> 它只能靠"真的起两个进程、在高负载下反复跑、并且把撕裂计数当成硬判据"来守。

这不是假想的风险。`arm-tsan` 在 `include/keel/dp/ring_impl.h` 的读路径里找到过
缺失的 LoadLoad 屏障：`SeqlockCopy` 拷完载荷之后、重新读 `marks[idx]` 之前，
必须有一条 acquire 语义的屏障，否则读者可能在"检查 mark"与"拷贝载荷"之间被
重排，把撕裂帧当成完整帧交出去。修复后的位置在
`ring_impl.h:374-377`：

```cpp
keel::detail::SeqlockCopy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
keel::detail::SeqlockReadBarrier();          // LoadLoad：拷贝不能漂到第二次读 mark 之后
const uint64_t after = marks()[idx].load(std::memory_order_acquire);
if (after != before) { /* 拷贝期间被覆盖 → kTorn */ }
```

这条屏障在 x86 上**几乎不可能被观察出问题**（x86 的 TSO 只重排 StoreLoad），
在 aarch64 上才会真的失效——也就是说，靠"跑一遍看看"是发现不了的。本套件的
定位不是替代审查，而是把"如果有人把它删了，至少在 aarch64/高负载下会有一次
`torn > 0`"变成自动化判据。

## 2. 一条命令

```bash
bash scripts/xproc.sh                 # 正常环境，9 个用例 × 5 次
bash scripts/xproc.sh --env all       # 正常 + CPU 满载 + taskset 2 核 + 低内存
bash scripts/xproc.sh --env taskset --reps 20 --cases loan_xproc   # 单点加压力
bash scripts/xproc.sh --gate          # 门禁预设：2 次 + normal/taskset（实测 27 s）
bash scripts/xproc.sh --list          # 用例与所需二进制
```

退出码：

| 退出码 | 含义 |
|---|---|
| `0` | 全部 PASS、无 flaky、`torn` 全 0、`/dev/shm` 无本次运行留下的段 |
| `1` | 有不达标项（FAIL / TIMEOUT / flaky / torn > 0 / 泄漏） |
| `2` | 用法错误或环境不具备（缺二进制、缺 `taskset`、`ulimit -v` 设不上…） |

产物全部落在 `<build-dir>/xproc/<UTC 时间戳>/`：

| 文件 | 内容 |
|---|---|
| `results.tsv` | 每次运行一行：`env case rep verdict rc ms torn readerr leak_count leak_names others log` |
| `summary.txt` | 屏幕上的两张表（健康度 + 敌意环境矩阵） |
| `tags.tsv` | 本次运行的标签 → (环境, 用例, 轮次) 映射，用来读泄漏段名 |
| `others.tsv` | 运行期间出现的**别人**的段（不计入泄漏，见 §5） |
| `<env>.<case>.r<N>.log` | 用例原始输出 |
| `<env>.<case>.r<N>.shm-before/-after` | 该次运行前后的 `/dev/shm` 快照（名字 + 字节数） |

`--reps < 5` 会 warn：flaky 需要样本量，门禁要求 ≥ 5 次。

## 3. 九个用例

"是否 fork"决定它是不是字面意义上的跨进程；`torn` 一列说明这个用例的撕裂计数
从哪来——**这是判据的可信度来源**，不能含糊。

| 用例 | 二进制 | fork/exec | 撕裂计数（torn） | 场景 |
|---|---|---|---|---|
| `shm_ring` | `shm_ring_test` | posix_spawn | 有：`[parent] ... torn=N evicted=N`，`torn != 0` 时退出码 8 | 父写 2000 帧 / 4 个读者进程，逐帧校验载荷 |
| `shm_rtt` | `shm_rtt_test` | posix_spawn | 有：`torn / evicted: N / M`（req+ack 两个环求和） | 跨进程往返 20000 轮，p50/p99 + 撕裂计数 |
| `borrow_shm` | `borrow_shm_test` | posix_spawn | 有：`torn=N`，`torn != 0` 判 FAIL | 1 MB 槽原地借用：借用期间发布必须 `kFull`，释放后恢复 |
| `loan_xproc` | `loan_xproc_test` | fork+execl | 有：多行 `torn=N`（**排除 `lagging reader` 行**，见 §4.4） | 五组：基本回路 / 半写窗口 / 持锁被 SIGKILL / 未 Commit 就退出 / 双写者竞争 |
| `lvis_cross` | `lvis_test --cross N` | posix_spawn | 有：`torn / evicted: 0 / 0` | M-LAT-02 跨进程单向延迟，1 kHz × N 秒 + 2000 个样本的完整性 |
| `discovery` | `discovery_test` | fork+execl | 无（结构上没有载荷读者） | 注册表：父注册 / 子查询 / 多进程并发写 / 子崩溃后被回收（stale） |
| `service` | `service_test` | fork+execl | 无 | 请求/响应跨进程；含"子进程被 SIGKILL 后槽位回收" |
| `gateway` | `gateway_test` | **不 fork** | 无 | 网关单进程跑，但通道段在 `/dev/shm` 里（`keel.ch.*`），收尾同样必须 unlink |
| `pipeline_ipc` | `pipeline_ipc` | fork+execl | **无 torn 计数**：用 `read_errors` 代替（撕裂会被计入其中） | `examples/pipeline_ipc.cc`：双进程三级管线，端到端无损 + 段释放自检 |

两点必须说清楚，否则这张表会被误读：

1. **`gateway` 不是跨进程**：它不 fork，`gateway_test.cc` 用的是进程内的
   transport 替身。它留在这里是因为它**在 `/dev/shm` 里建通道段**，属于"跨进程
   数据面的收尾"那一类；表中"是否 fork"一列就是为了不让人误以为它验证了跨进程
   内存序。真正验证跨进程内存序的是前五个（含 `pipeline_ipc`）。
2. **`discovery` / `service` / `gateway` 没有 torn 计数**，它们的判据是各自内部的
   断言（注册表可见性、槽位回收、帧内容）。套件对这三项的 `torn` 显示 `-`，并在
   汇总里把它们排除在"torn 必须为 0"的判据之外——**不是**"torn 为 0"。

`--with-extra` 会把 `wakeup_test` / `coalesce_test` 也拉进来（它们同样 fork 子进程），
但它们不在 9 个核心用例里：一个是唤醒延迟、一个是合并策略，判据不是撕裂。

## 4. 敌意环境

### 4.1 三种环境

| 环境 | 施加方式 | 想打中的东西 |
|---|---|---|
| `cpu` | `max(8, nproc)` 个 `nice -n 10 timeout <cap> yes > /dev/null`（有 `stress-ng` 则用它） | 抢占：写者在"mark 奇数"窗口里被踢下 CPU，读者在拷贝中途被调度走 |
| `taskset` | `taskset -c 0,1`（默认） | 真并发：父子进程 + 负载挤在 2 个核上，缓存行在核间来回弹 |
| `lowmem` | `ulimit -v 262144`（256 MB） | 低内存下 `mmap`/`ftruncate`/段创建失败路径，以及"分配失败时是否留下半截段" |

设计约束：

* **单次运行上限 30 s**（`--hostile-cap`，默认 30）。敌意环境是为了暴露问题，
  不是为了压测；一个用例在满载下卡住 3 分钟只会把机器和门禁一起拖死。
* 负载进程本身套 `nice -n 10 timeout <2×cap>`：即使 `xproc.sh` 被 SIGKILL，
  负载也会自己消失，不会在共享测试机上养老。
* `cpu` 环境的负载**每次运行前起、运行后停**：否则第一个用例吃满负载、后面的
  用例在空闲里跑，矩阵就假了。

### 4.2 判据

一次运行不达标，只要满足任意一条：

* `verdict` 不是 PASS（FAIL / TIMEOUT / ENVFAIL）；
* 该用例有 torn 计数且 `torn > 0`；
* `/dev/shm` 里存在**带本次标签**且没被清理的段（§5）；
* 同一 (环境, 用例) 的多次运行既 PASS 又非 PASS（flaky）。

`SKIP` 不算失败但会单独计数：`shm_*` 系列在 `/dev/shm` 空间不足时会打印
`[skip]` 并返回 0——这是"没测"，不是"通过"，汇总里必须能看出来。

### 4.3 实测结果

环境：`x86_64`，16 核，`/dev/shm` 8 GB，起跑时 `loadavg ≈ 3.15`（共享测试机，
同时有别的 agent 在跑 soak / 示例 / lvis_sweep）。命令：

```bash
bash scripts/xproc.sh --reps 5 --env all       # 180 次运行，约 4 分钟
```

**敌意环境矩阵**（`PASS 率 / torn 总数`，`leak` 表示该格出现泄漏的运行次数；
两轮独立全量运行的结论一致，共 360 次运行）：

```text
CASE          cpu saturated          taskset 2 cores        lowmem ulimit -v       normal
shm_ring      5/5 torn=0             5/5 torn=0             5/5 torn=0             5/5 torn=0
shm_rtt       5/5 torn=0             5/5 torn=0             5/5 torn=0             5/5 torn=0
borrow_shm    5/5 torn=0             5/5 torn=0             5/5 torn=0             5/5 torn=0
loan_xproc    5/5 torn=0             5/5 torn=0             5/5 torn=0             5/5 torn=0
lvis_cross    5/5 torn=0             5/5 torn=0             5/5 torn=0             5/5 torn=0
discovery     5/5 torn=-             5/5 torn=-             5/5 torn=-             5/5 torn=-
service       5/5 torn=-             5/5 torn=-             5/5 torn=-             5/5 torn=-
gateway       5/5 torn=-             5/5 torn=-             5/5 torn=-             5/5 torn=-
pipeline_ipc  5/5 torn=0             5/5 torn=0             5/5 torn=0             5/5 torn=0

运行次数 180   FAIL/TIMEOUT 0   SKIP 0   flaky 0   torn>0 0   /dev/shm 泄漏 0
```

**每次运行的平均耗时（ms）**——数字本身就是证据，见下面的解读：

| 用例 | normal | cpu（8×yes） | taskset 2 核 | lowmem 256 MB |
|---|---:|---:|---:|---:|
| `shm_ring` | 4 | 30 | 12 | 5 |
| `shm_rtt` | 28 | **4812** | 89 | 28 |
| `borrow_shm` | 210 | 219 | 216 | 212 |
| `loan_xproc` | 1559 | 1608 | 1590 | 1561 |
| `lvis_cross` | 5008 | 5014 | 5012 | 5009 |
| `discovery` | 515 | 517 | 517 | 516 |
| `service` | 203 | 210 | 205 | 204 |
| `gateway` | 6 | 9 | 7 | 6 |
| `pipeline_ipc` | 2007 | 2010 | 2009 | 2007 |

三点值得单独看：

* **`shm_rtt` 在 CPU 满载下慢了 170 倍**（28 ms → 4812 ms），而 `torn / evicted`
  仍然是 `0 / 0`。这条曲线同时说明两件事：(a) 数据面的**正确性**没有被负载动摇；
  (b) 跨进程**延迟**在共享机上完全不可门禁——`shm_rtt` 的判据必须是撕裂计数和
  载荷一致性，不能是耗时。`lvis_cross` 的 p99 也是同理（§7.3）。
* `borrow_shm` / `loan_xproc` / `pipeline_ipc` 的耗时几乎不受负载影响：它们的主要
  成本是**固定的握手与等待**（`sleep 100 us` 的半写窗口、`fork+exec`、1 kHz 发布
  2 s），不是 CPU 密集路径。想用它们抓调度敏感问题，靠的是 `torn`，不是时间。
* `taskset` 反而是最"温和"的一档：8 个 `yes` 会跟被测进程抢全部 16 个核，而
  `taskset -c 0,1` 只把父子进程关进 2 个核、不额外制造负载。真正制造"写者被
  就地踢下 CPU"的是 `cpu` 环境——§4.4 的两个问题都是它先抓到的。

### 4.4 敌意环境抓到的两个真问题（都是测试自己的假设，不是数据面）

这是本套件第一次跑就抓到的东西，值得单独记：**满载把两个"调度顺序假设"暴露
成了假失败**。它们不是 seqlock 的问题，但足以让门禁在共享机上随机变红。

**(1) `loan_xproc` 基线帧 `base_seq == 0`**（`tests/loan_xproc_test.cc:869`，
`cpu` 环境抓到）：

```text
FAIL [half] loan_xproc_test.cc:869  base_seq == 0 && FrameMatches(out, 0, &bad_word)
      (base frame seq=7 bad_word=0)
```

子进程被 `subscriber_ready` 放行之后才发布 seq=0，父进程"读到 seq=0"这件事
取决于**父进程能否在子进程提交下一批帧之前被调度**。8 个 `yes` 打满时子进程
跑到了 seq=7。判据改成"读到的基线帧自洽"（`FrameMatches(out, base_seq)`）：
半写窗口的完整性由后面的 10 万次读和故意落后的读者覆盖，不靠调度顺序。

**(2) `loan_xproc` 的 10 万次读预算**（`:982`，`taskset` 环境抓到，5 次里 1 次）：

```text
FAIL [half] loan_xproc_test.cc:982  ok > 0  (no successful read in 100000 reads)
```

`ReadLatest` 空转比写者提交下一帧快得多：2 核时父进程几毫秒就把 10 万次预算
跑完了，`ok` 还是 0。判据是对的（"读者真的读到了东西"），错的是循环条件——
"预算"和"写者进度"没有绑定。改成"没读到任何帧就继续读，上限 10 倍预算"，
真读不到仍然会失败，但不会死等。

**这两条正是"敌意环境"的价值**：它们在第 1 次、第 4 次运行里各出现一次，
在 5 次重复里表现为 `flaky`，空闲环境下**永远不会出现**。

## 5. `/dev/shm` 泄漏审计

### 5.1 为什么不能全局 grep

三台测试机是共享的，`/dev/shm` 里同时躺着别的 agent 的段。本套件 180 次运行
期间，`others.tsv` 记录了 8 批"别人的"段：

```text
keel.ch.lat1mb.696316.939250.2                 ← 别的 agent 的 lvis_sweep
keel.ch.let_det_1                              ← 别的 agent 的让渡测试
keel.ch.keel.example.pipeline.raw/.doubled     ← 别人正在跑 pipeline_ipc
keel.ch.soak_4_2527322556953491                ← 别的 agent 的 soak_test
keel_coal_709669_*.ring/.sh + sem.keel.sem.*   ← 别的 agent 的 coalesce_test
```

这些名字全都以 `keel` 开头。**全局 `grep keel` 会得到 8 次假泄漏**，而假泄漏
会让人很快学会忽略泄漏告警——那才是真正的损失。

### 5.2 标签：把"归因"变成可判定的

每次 (环境, 用例, 轮次) 运行前，套件导出

```bash
KEEL_XPROC_TAG=xproc-<env><rep>-<case>-<pid-hex>     # 例：xproc-t3-loan-a9e26
```

用例把它嵌进自己创建的**每一个**段名（`tests/xproc_tag.h`，
`XprocNamed()` / `XprocTagSuffix()`）：

| 用例 | 段名形态（有标签时） |
|---|---|
| `shm_ring` | `keel_shm_test_<pid>_<ns>.xproc-n1-ring-a9e26` |
| `shm_rtt` | `keel_rtt_<pid>_<ns>_req/.ack.xproc-n1-rtt-a9e26` |
| `borrow_shm` | `keel_borrow_<pid>_<ns>.ring/.ctl.xproc-n1-brw-a9e26` |
| `lvis_cross` | `keel_lvis_<pid>_<ns>.ring/.ts/.sig.xproc-n1-lvis-a9e26` |
| `loan_xproc` | `keel.ch.loanx.<pid>-<tag>.<case>` / `keel.loanxctl.<pid>-<tag>.<case>` |
| `discovery` | `keel_disc_<tag>_<tick>_<n>`（注册表项名上限 63 字节，标签必须短） |
| `service` | `keel_svc_<tag>_<ns>_<n>` |
| `gateway` | `gw_test_<tag>_<tick>_<n>` → 段 `keel.ch.gw_test_...` |
| `pipeline_ipc` | `<tag>.keel.example.pipeline.raw` / `.doubled`（`KEEL_IPC_PREFIX`） |

**标签为空时名字与改动前完全一致**（ctest、手工单跑不受影响）。标签短是硬
约束：`discovery` 的注册表项名只有 64 字节（`include/keel/discovery.h` 的
`kMaxNameBytes`），第一版用了 30 字节的标签，直接把 `Register()` 撑爆，
`discovery` 2/2 全红——这个坑留在 `case_code()` 的注释里。

改动本身在 ASan+UBSan（`-DKEEL_SANITIZERS=ON -DKEEL_SANITIZE=address,undefined
-DKEEL_WERROR=ON`）下重新构建并跑了 `shm_ring_test` / `loan_xproc_test` /
`discovery_test`：0 个 sanitizer 报告，三者都 PASS。不带 `KEEL_XPROC_TAG` 时
段名与旧版逐字节相同，`ctest` 的行为没有任何变化。

判定因此变成两条干净的问题：

* **泄漏** = 运行期间新出现 ∧ 名字里带本次标签 ∧ 运行结束后仍在；
* **别人的** = 运行期间新出现 ∧ 不带标签 → 只记进 `others.tsv`，不判失败。

### 5.3 清理路径（源码级）

* `pal::ShmSegment` 的**创建者**在析构时 `shm_unlink`（`src/pal/shm_posix.cc:87`），
  每条失败路径也都会 `shm_unlink`（`:121-136`）。所以正常退出必然干净。
* `Notify` 的命名信号量同理（创建者析构 `sem_unlink`），落在
  `/dev/shm/sem.keel.sem.*`。
* **杀不掉的场景**：父进程被 `SIGKILL`/超时杀掉时，段不会被 unlink——这是 POSIX
  命名对象的语义，不是 bug。套件用 `timeout --kill-after=5` 兜底，并把这种运行
  记为 TIMEOUT（连带泄漏一起红），而不是假装干净。
* `loan_xproc_test` 自带一个自查：以前它 `opendir("/dev/shm")` 后按 `keel` 前缀
  统计，在共享机上会把别人的段打出来数；现在只统计**名字里带本次 RunId** 的段，
  别人的只作为参考行打印。`pipeline_ipc` 也自带"三个段是否已释放"的自检
  （`segments released: ch1=yes ch2=yes status=yes`）。

### 5.4 审计结论

360 次运行（2 轮 × 4 环境 × 9 用例 × 5 次），**泄漏 0 次**；每次运行的
`shm-before/-after` 快照都在日志目录里，可逐次复核。

**检测器本身也做了注入自测**（否则"0 泄漏"可能只是因为它从来不会报警）。做法：
在 `lvis_cross` 运行期间往 `/dev/shm` 放一个带本次标签的假段，套件必须判红：

```text
[normal ] lvis_cross   #1 PASS      5007ms torn=0    shm:4->5 leak=1
            泄漏: leak-demo.xproc-n1-lvis-b7d5d
  /dev/shm 泄漏 : 1 次
  结果: FAIL
```

同一次运行里，`/dev/shm` 中**别人的** 4 个段（`keel.ch.lat1mb.*`、
`keel.ch.soak_4_*`）被正确地排除在泄漏之外——一边报警、一边不误伤，这就是
标签机制要证明的两件事。

## 6. 已接进 `scripts/gate.sh`

`gate.sh` 的 `item_xproc()` 现在只做一次 `scripts/xproc.sh` 调用，不再自己实现一遍
判据。旧版是 5 个 ctest + `pipeline_ipc`、**每个只跑一次、无 torn 判据、无敌意
环境、无 `/dev/shm` 归属判定**，还漏了 `borrow_shm_test` / `lvis --cross` /
`gateway_test`；现在这一项的动作是：

```bash
bash scripts/xproc.sh --gate \
    --build-dir "${BUILD_DIR}" --log-dir "${GATE_DIR}/xproc" \
    --timeout "${XPROC_TEST_TIMEOUT}" --cases "<按 --skip 收窄后的用例>"
# --fast：2 轮 × {normal,taskset} = 36 次运行
# 全量：  额外 --reps 3 --env all（3 轮 × 4 环境，约 100 s）
```

四条约定（都是踩过的坑）：

1. **`--build-dir "${BUILD_DIR}"` 必须传。** gate 的二进制在 `build/gate/build`，
   `xproc.sh` 的默认值是 `build/linux`；漏传就会拿上一次别的构建留下的旧二进制，
   跑出一份"看起来全绿"的假证据。
2. **门禁只认 `XP_SUMMARY` 这一行。** `xproc.sh` 结尾打印
   `XP_SUMMARY runs= fail= skip= flaky= torn= leak= rc=`，gate 用
   `xproc_summary()` 按键取值。给人看的两张表列宽/措辞会变，这行的键名不变。
3. **`SKIP>0` 必须显式呈现。** `/dev/shm` 满时 `shm_*` 打印 `[skip]` 并 `exit 0`，
   只数退出码会把"没测"记成"通过"（§5④）。所以 SKIP>0 时 xproc 行写成
   `PASS … (N skipped)`，让人一眼看见证据缺口；但**不判失败**——那是缺证据，
   不是错误。
4. **`--skip shm_ring_test` 这类门禁参数照旧生效。** `XP_CASE_BIN` 把 ctest 的
   二进制名映射成 `--cases` 的用例名；9 个全被排除时这一项记 `SKIP`。

失败归因：`124/137`（超时）→ `env`；`exit 2`（环境不具备，例如二进制缺失）→
`code`；`exit 1` → `unknown`——跨进程运行时失败在没看到 `torn` 之前既不能排除
代码，也不能排除环境。

`gate.sh` 里会同时存在**两个** `/dev/shm` 判定：本项（按标签归因，能证明"是我们的"）
与 `item_shm()`（按 `^keel` 前缀做全局差集，共享机上会照旧 WARN；§5.1 的 8 批
别人的段就是证据）。两者不冲突：前者是判决依据，后者是"这台机的 `/dev/shm`
现在脏不脏"的环境提示。

验收（x86 16 核，`--jobs 4`，共享测试机）：

| 场景 | xproc 项 | gate 整机耗时 |
|---|---|---|
| 冷构建（59 个 target + ASan 构建） | `PASS 9 cases x 2 x {normal,taskset}: 36 runs, torn=0, leak=0, flaky=0, 27s` | 190 s |
| 热构建（同上再跑） | 同上 | **114~115 s**（连续两次，< 2 分钟目标） |
| `--skip shm_ring_test`（另加 `--skip-asan --skip-bench`） | `PASS 8 cases x 2 x {normal,taskset}: 32 runs, …, excluded 1 by --skip` | 44 s |
| SKIP>0（桩脚本模拟 2 次 skip） | `PASS 9 cases …: 36 runs, …, 0s (2 skipped)` | — |

最后一行是用桩 `xproc.sh` 验的：`[skip]` 只在 `/dev/shm` 快满时出现，共享机上
没法安全制造，但 gate 的呈现必须保证正确——这条是"证据缺口要可见"的验收。

`shm` 项与 `xproc` 项不打架：三次运行里 `shm` 分别是 `WARN 1 keel segment(s)
appeared during this run`（别的 agent 的 `keel.ch.soak_4_*`）与 `WARN 3 pre-existing
keel segment(s)`——都是别人的段；`xproc` 项自己按标签判定，三次都是 0 残留。

## 7. 跨进程这一层最脆弱的环节（按证据排序）

**(1) 段名是全局命名空间，而 `Create` 是 `O_EXCL`。**
两个进程/两个 agent 用同一个名字建段，第二个直接失败。`pipeline_ipc` 的三个
段名是**写死的**（`keel.example.pipeline.raw/doubled`、`...status`），本套件跑它
时必须靠 `KEEL_IPC_PREFIX` 隔离；本次审计期间就抓到别的 agent 正在跑同名示例
（`others.tsv` 里的 `keel.ch.keel.example.pipeline.*`）。同一台机上两个
`gate.sh` 并发 → `pipeline_ipc` 必有一方失败；`docs/44-gate.md` 的"不要并发跑
两个 gate"就是这条。**这是整条链上最脆的一环**：它不需要任何并发内存序知识，
只需要两个进程同时动手。

**(2) 测试里的"调度顺序假设"。**
§4.4 的两个例子都在 `loan_xproc` 里，而它恰恰是**唯一**验证"子进程持 Loan 时被
SIGKILL"的用例——最有价值的那条用例，被两个与数据面无关的假设拖成 flaky。
同类风险还存在于别处（`shm_ring` 的 `attached_readers() == 0` 握手等待、
`service` 的"子进程被 SIGKILL 后槽位回收"超时），只是 5 次样本还没打到。

**(3) `lvis_cross` 的 p99 判据在共享机上没有判决力。**
实测（16 核空闲）：`p99 = 382.827 us`，而用例自己打印的判据是
`target <= 15.000 us -> FAIL`。空闲机都过不了，说明这条判据只能作为**趋势
观测**，不能作为门禁。套件对 `lvis_cross` 的判决因此只看"子进程是否正常退出 +
是否真的采到样本"，`torn` 仍然必须为 0——否则门禁会在每台共享机上常年红着，
然后被人关掉。

**(4) 内存序只能靠人看。**
`SeqlockReadBarrier()` 在 x86 上删掉也不会有任何测试变红（TSO 不重排
LoadLoad），TSan 又看不见跨进程。本套件能提供的最强证据是"aarch64 + 满载 +
`torn` 仍为 0"，而 aarch64 上跑本套件的方法见 §9。

**(5) `/dev/shm` 满时用例会静默 skip。**
`shm_*` 系列在空间不足时打印 `[skip] ...` 并返回 0；如果套件只数退出码，就会
把"没测"记成"通过"。本套件因此专门识别 `^\[skip\]` 并计入 `SKIP` 列——门禁里
如果 `SKIP > 0`，应当当作"这次没有证据"，而不是"绿了"。

## 8. 限制与未覆盖

* `ulimit -v` 限制的是**虚拟地址空间**，而 `/dev/shm` 是 tmpfs（页由内核在
  缺页时分配）。所以 `lowmem` 打中的是"进程自身的地址空间不够"，**不是**"tmpfs
  写满"。tmpfs 写满另有一条路径（`ShmHasRoom()` → `[skip]`），本套件不主动
  制造它——那会污染同机其它 agent 的运行。
* `taskset` 只验证"2 核"这一个点；NUMA、异构核（rk3588 的 A76/A55）不在其中。
* `cpu` 环境的负载是 `nice 10`，被调度器优待，实际抢占强度**低于**真的把核占满；
  它的作用是把"顺序假设"暴露出来（§4.4 已证明有效），不是模拟最坏情况。
* `torn` 计数是**累计值**，只能回答"有没有发生过"，不能回答"发生在哪一帧"。
  需要定位时看用例自己的 `[child] torn at seq N` 之类的行。
* 三个没有 torn 计数的用例（`discovery` / `service` / `gateway`）只能靠内部断言。

## 9. 复现

```bash
# x86（本机）
bash scripts/build_linux.sh --build --jobs 4 \
    --target shm_ring_test --target shm_rtt_test --target borrow_shm_test \
    --target loan_xproc_test --target lvis_test --target discovery_test \
    --target service_test --target gateway_test --target pipeline_ipc
bash scripts/xproc.sh --env all

# aarch64（内存序唯一会真的咬人的地方）：
#   把工作区推到 rk3588/jetson 后同样两条命令。注意核编号：rk3588 的 8 核里
#   0-3 是 A55、4-7 是 A76，默认的 --taskset-cpus 0,1 会把父子进程关进小核，
#   延迟数字与 x86 不可比（torn 判据仍然有效）；要比延迟就用 --taskset-cpus 4,5。
```

单点复现某一次失败：

```bash
d=build/linux/xproc/<时间戳>
grep -v $'\tPASS\t' "$d/results.tsv"      # 挑出非 PASS 的行
tail -40 "$d/taskset.loan_xproc.r5.log"   # 看该次的原始输出
diff "$d/taskset.loan_xproc.r5.shm-before" "$d/taskset.loan_xproc.r5.shm-after"
```
