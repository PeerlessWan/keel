# 长稳（浸泡）测试

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

`tests/soak_test.cc` 是 Keel 的长稳测试程序（不依赖测试框架），对应
[docs/10-verification.md §4](../docs/10-verification.md) 的长稳配置与通过判据，以及
[docs/19-test-matrix.md §4.2](../docs/19-test-matrix.md) 的 **T-S-01**（deadline miss
统计）与 **T-S-02**（全链路长稳：RSS 增长、fd/线程无增长、延迟不漂移）。

它只做一件事：**在持续的真实混合负载下，每 10 s 采一次样并断言一组不变量**。
任何一条被破坏就判 FAIL，并打印"哪个不变量、在哪一刻、当时的全部指标"。

## 1. 它回答什么问题

单元测试与短压测能证明"某个操作是对的"，但证明不了下面这些只有在几十分钟到几天尺度上
才显形的性质：

| 现象 | 短测的样子 | 长跑才暴露的部分 |
|---|---|---|
| 内存缓慢增长 | RSS 抖动 ±几百 KB，看不出来 | 每帧泄漏 8 B → 1 h 后 +288 MB |
| 句柄/资源泄漏 | 前 10 s 一切正常 | 每次失败路径漏一个句柄，几千次后耗尽 |
| 计数器回绕/被重置 | 计数都很小 | 10 kHz 跑 8 h = 2.88 亿帧 |
| 时间漂移 | `sleep(1ms)` 的误差被忽略 | 用 sleep 累加节拍 → 速率持续偏低 |
| 心跳误报/漏报 | 2 分钟只覆盖 1.2 万个监控窗口 | 8 h 是 288 万个窗口，一次超期就永久 FAIL |

判据的设计原则是**能让它失败**：每条不变量都有一个可解释的阈值和一个真实的反例
（见 §8），否则"每次都 PASS"没有信息量。

## 2. 构建与运行

它是**注册进 ctest 的测试**（`soak_test`，标签 `slow;soak`，超时 900 s）。CI 跑的是
`--minutes 2`（约 120 s）的短跑；长跑在本机或隔离测台上手工发起。

```bash
bash scripts/build_linux.sh --target soak_test      # 走 CMake：-Wall -Wextra -O2 -Werror
./build/linux/soak_test --minutes 2                 # 与 CI 同口径
./build/linux/soak_test --minutes 60                # 每日长跑
./build/linux/soak_test --minutes 4320 --leak       # 反例：72 h，验证判据能失败
```

```
soak_test [--minutes N] [--readers R] [--leak]

  --minutes N   时长（分钟），0.1..10080，默认 2     # CI 短跑；人跑 60 / 480
  --readers R   订阅者数，1..8，默认 4              # 上限 = ChannelOptions.max_subscribers
  --leak        **反例开关**：每个读者把读到的序号泄漏进一个永不清理的 vector
```

退出码：**5 条不变量全部成立 → 0**；任一被破坏 → 1；参数或初始化错误 → 2。

建议规模：PR 用 `--minutes 2` 冒烟（证明判据本身工作）；每日用 `--minutes 60`；T-S-02
的 72 h / 168 h 用 `--minutes 4320` / `--minutes 10080`，放在 [docs/19 §8](../docs/19-test-matrix.md)
的 E2 隔离测台上跑。

## 3. 负载模型

| 角色 | 实现 | 参数 |
|---|---|---|
| 通道 | `keel::Publisher` / `keel::Subscriber`（公开 API，共享内存段） | 64 B 载荷，`kQueue`，depth 1024，lease 1 s |
| 写者 | 1 个线程，按绝对 deadline 累加推进 | 10 kHz；环满**重试不丢弃**（1 µs→200 µs 指数退避） |
| 读者 | R 个线程，每个独占一个读者槽位 | 全速 `Read`（`kQueue` → `ReadNext`），校验载荷图案，空环自旋 `pause` |
| 组件 | 2 个 `keel::Scheduler` 组件（`scheduler.h`） | 100 Hz，每步 16 轮整数混合；绑核/优先级都交给调度器默认值 |
| 看门狗 | 1 个 `keel::Watchdog`，2 个槽位，组件每步 `Beat` | timeout 200 ms（= 20 个周期），`fatal_after = 3`；独立监控线程按 100 Hz `Check` |
| 指标 | `keel::Histogram` 记每帧发布耗时，`Counter` 记帧数 | 累计直方图 + 10 s 滑窗直方图（用于 p99 首尾对比）；`Counter` 另记环满重试与发布错误 |

三个要点：

1. **写者节拍不用 `sleep` 计时**（§5）。环满是"重试"而不是"丢弃"——`kQueue` 通道上
   丢一帧就等于读者看到序号跳变，那会把测试本身变成故障源。
2. **读者的心跳隐含在 `Read` 里**：`Subscriber::Read` 内部会 `Touch(reader)`。所以
   "读者没心跳"只可能是"读者线程真的停了"（被抢占、卡死），不会因为测试忘了 Beat
   而误驱逐。
3. **环深 1024 是量出来的，不是拍的**：先用 256 槽（25.6 ms 余量）跑，测台机器的调度
   抖动（本机观测到写者单帧被抢占 **12–17 ms**）会把环填满 → 写者被 `kFull` 挡住
   2581 次；再加上当时"落后一个周期就重排"的节拍策略，平均速率掉到 9489/s。改成
   1024 槽（102.4 ms 余量）+ 有界追帧（§5）后：`kFull=0`、`pace_miss=0`、稳态
   10000.0/s。

## 4. 不变量与判据

每个采样点（每 10 s，`kSamplePeriodNs`）都对下面 5 条全部重新判定一次。看门狗额外由
监控线程在 100 Hz 上持续判定（见 §4.5）。

| # | 不变量 | 判据 | 阈值来历 / 失败意味着什么 |
|---|---|---|---|
| 1 | **内存** | `ws - baseline_ws <= max(1 MB, 5 MB/h × (t - 5 s))`，且不出现"连续 8 个采样点只涨不跌且累计 ≥ 64 KB" | 1 MB 地板 = 12 min × 5 MB/h，避开分配器噪声；64 KB 地板避开 4 KB 页抖动。失败 = 堆/映射/页表泄漏 |
| 2 | **句柄** | `handles <= baseline_handles`（相等即通过） | 基线在预热后取；稳态不创建句柄。失败 = 句柄表泄漏（fd / 事件 / 线程） |
| 3 | **计数器** | 每个采样点 `published` 与写者自记 `frames` 都**严格**大于上一采样点；且 `0 <= published - frames <= 64` | 10 kHz 下每个窗口至少 +9.9 万帧，严格单调没有误判空间；差值上限是"一次在途发布"的余量 |
| 4 | **撕裂** | `ring.torn_count() == 0`，且 4 个读者累计 `torn / bad_payload / non_monotonic / unexpected` 全为 0，且 `ring.evicted_count() == 0` | `kQueue` + 不覆盖 → 撕裂在结构上不该出现；**驱逐是撕裂的前兆**（被驱逐的读者不再受水位保护），所以一起判 |
| 5 | **看门狗** | 全程 `all_ok()`，两个槽位 `missed_windows == 0` | 200 ms 无心跳 = 20 个周期没跑，已是"组件挂起"；`missed_windows` 只增不减，一次超期就永久 FAIL |

### 4.1 内存：为什么要有"噪声地板"和"单调上升"两个条件

- **只看速率**：跑 2 分钟时 5 MB/h 折算出来只有 167 KB 的预算，一次 4 KB 页的分配就能
  打穿——短跑会变成随机失败。所以判据是 `max(地板, 速率 × 时长)`：12 min 以内由 1 MB
  地板兜底，更长由速率项接管（8 h 时预算 40 MB）。
- **只看地板**：一个 1 MB/2 min 的缓慢泄漏在长跑里会一直贴着地板之下，看不出来。所以
  再补一条"形状"判据：**连续 8 个采样点（80 s）工作集只涨不跌、且累计 ≥ 64 KB**
  （≈2.9 MB/h 的分配阶梯）即判泄漏趋势。这个量级地板是必须的：8 小时有 2880 个采样点，
  纯 4 KB 页抖动撞出"8 连涨"的概率并不低，没有量级地板的判据会变成 flaky。
- 基线在**预热 5 s 之后**才取：线程栈、堆首次扩张、psapi/DLL 延迟加载都发生在
  `Setup()` 与预热窗口内，不能算泄漏。`Setup()` 里还会先摸一次 `ReadProcessMetrics()`
  把 psapi 的加载挡在基线之外。

### 4.2 句柄：严格不增长

`GetProcessHandleCount` 数的是进程句柄表。本程序在稳态不创建任何句柄（共享内存段、
所有线程、stdout 都在预热前就位），所以判据取严格相等。这也是最能抓"错误路径漏句柄"
的一条：它不需要泄漏量积累到能被 RSS 看见，1 个就够。

### 4.3 计数器：单调 + 与环自洽

`Publisher::published()` 返回 `ring.latest_seq()`（成功发布数），写者另外用 `Counter`
记自己的成功数。两者必须一致：`published` 落后说明环把写者认为成功的帧丢了，`published`
超前太多说明写者的计数路径漏计。差值只允许 `[0, 64]`——`Publish` 先推进 `latest_seq`
再记 `Counter`，所以存在一个"一次在途发布"的窗口。

回绕在 10 kHz 下需要 2^64 帧 ≈ 5.1×10¹¹ 小时（约 5800 万年）；判据仍然逐次检查严格
单调，因为**被重置**（比如误加 `Reset()`）比回绕现实得多。

### 4.4 撕裂：`kQueue` 下必须恒为 0

`Delivery::kQueue` 配合 `Overwrite::kForbid`：写者在环满时返回 `kFull`，绝不覆盖未消费
的槽位，所以读者不可能读到"标记属于旧序号"的槽。任何一次 `kTorn` 都说明水位/epoch
逻辑出了洞。读者侧还校验载荷图案（前 8 B 序号 + 由序号决定的 131 步进图案），这样即使
seqlock 标记骗过了撕裂检测，"读到了错误数据"也跑不掉（静默失效比崩溃严重）。

### 4.5 看门狗：必须独立线程 + 100 Hz

`Watchdog::Check()` 只能由一个线程调用，而且**调用周期就是监控窗口**。如果把 `Check()`
塞进 10 s 的采样循环，超期判定就只会在"恰好 10 s 那一刻没有心跳"时成立——而组件每
10 ms Beat 一次，10 s 的窗口永远看不到 200 ms 级别的停滞，判据会变成永真的空断言。
所以本程序专门起一个监控线程，按 10 ms 周期（deadline 累加）`Check()`，并在
`all_ok()` 变假时记录首次时刻与严重度（`any_fatal()`）。

## 5. 时间模型：绝对 deadline 累加，不用 sleep 计时

`sleep_for` 的实际粒度由内核 HZ 与调度器决定（不保证等于请求值，负载高时还会更长）。
所以本程序里**没有任何地方用 sleep 的时长当计时依据**：

```cpp
// WaitUntilNs(deadline, spin_window)：每轮都从 steady_clock 重算剩余
//   剩余 > spin_window → sleep 1 ms 让出 CPU（醒来重算，睡过头只影响这一轮）
//   剩余 <= spin_window → 自旋补齐（CpuRelax：x86 上 _mm_pause，aarch64 上 yield）
```

- 写者：周期 100 µs，自旋窗口 200 µs → 总是自旋；
- 监控线程：周期 10 ms，自旋窗口 2 ms → 短睡 + 自旋（本机 12000 次 / 120 s ≈ 10 ms）；
- 采样：周期 10 s，自旋窗口 2 ms → 基本在睡，最后 2 ms 自旋补齐。

节拍推进一律 `next_ns += period` 后按**绝对时刻**等待，因此一次迟醒不会把后续节拍整体
推后（没有累积漂移）。写者额外有一条"有界追帧"：落后 ≤ 20 ms 时立刻补发下一帧，把这段
时间表追回来（长跑的平均速率才真的是声明的 10 kHz）；落后 > 20 ms 才放弃时间表重新
对齐并计入 `pace_miss`——无界追帧会变成雪崩。

代价要说清楚：写者、读者、2 个 100 Hz 组件都在各自周期附近自旋，因此本程序约占
**(R + 3) 个逻辑核**（默认 7 个）。它是测台程序，不是 CI 单元测试；`--minutes 60` 的
8 核机器上 CPU 会被占满，这是"低延迟轮询"这个负载本身的性质，不是漏了优化。

## 6. 输出与失败定位

### 6.1 进度行（每 10 s）

```
[t=  60s] frames=599962 rate=10000.0/s p99=1.2us ws=4.5MB handles=68 evicted=0 torn=0
```

| 字段 | 含义 |
|---|---|
| `t=` | 相对启动的秒数（预热也算在内） |
| `frames=` | 写者自记的**累计**成功发布数 |
| `rate=` | **本窗口**速率 = 窗口帧数 / 窗口实际时长（对停滞敏感；累计速率在总结里） |
| `p99=` | 发布耗时的**累计** p99（直方图桶上界，最多高估 6.25%，不是插值） |
| `ws=` | 工作集（Linux：`/proc/self/status` 的 `VmRSS`） |
| `handles=` | 进程打开的文件描述符数（Linux：`/proc/self/fd` 的目录项数） |
| `evicted=` / `torn=` | `ring.evicted_count()` / `ring.torn_count()` |

另有一行 `[baseline t=   5s] ...` 标记内存/句柄基线的取点。

### 6.2 违规快照（第一次立即打印，之后指数退避）

```
!!! INVARIANT VIOLATED [memory] at t=10.0s (occurrence #1): working set grew 2203648 B since baseline, ...
    snapshot : t=10.0s frames=99989 published=99989 rate=10000.1/s retries=0 pace_miss=0 pace_late=74 ...
               latency p50=0.1us p90=0.1us p99=0.5us p999=1.7us max=26.6us window_p99=0.5us
               ws=8.4MB (+2203648 B vs baseline) handles=68 (+0) evicted=0 torn=0 rise_streak=1
               readers ok=399956 empty=439807452 torn=0 bad=0 nonmono=0 unexpected=0
               watchdog checks=999 missed=0 all_ok=yes
```

- **哪一条** → `[memory]`；**哪一刻** → `t=10.0s`；**第几次** → `occurrence #1`；
  **判据与实测** → `grew 2203648 B ... limit 1048576 B (= max(1 MB floor, 5 MB/h over 0.0014 h))`；
- 快照里同时给帧数、窗口速率、延迟四个分位、内存、句柄、读者计数、看门狗计数，
  一眼能判断"是这一条坏了，还是整台机器都在抖"。
- **指数退避**：第 1 次立即打；之后按 1、3、7、15… 打印，避免 8 小时的持续性泄漏把
  日志刷成 2880 条没人看。**只对打印退避，判定和采样从不退避**——长稳测试的价值
  恰恰在于看它怎么坏下去。

### 6.3 总结

`[summary]` 给出判定、时长、帧数与一致性（`skew`）、节拍统计（追帧/重对齐）、速率、
延迟分位与滑窗 p99 首尾漂移、内存（基线/终值/增长/峰值/预算/折合 MB/h/最长单调上升
串）、句柄、看门狗（Check 次数、missed、最大 Check 间隔、何时离开 kOk）、每个组件的
步数/overrun/均值/最大值、5 条不变量逐条 OK/FAIL、以及违规清单（首犯时刻 + 说明）。
最后一行是机器可读的 `Registry::ToJson()`，可直接进 [docs/19 §11.1](../docs/19-test-matrix.md)
的 `report/run-<timestamp>.json`。

## 7. 参考运行（`--minutes 2`，PASS）

> **口径**：下面是 **Windows 时期**的一次完整输出，用于说明字段与判定形态；`ws`/`handles`
> 那一列在 Linux 上取自 `/proc/self/status` 与 `/proc/self/fd`（数值会不同）。Linux 上的
> `--minutes 2` 短跑已随 ctest 通过，但输出未收录，因此不给出替代数字。

```
keel soak test (T-S-01 / T-S-02 short form)
  duration   : 2.00 min (120 s), warmup 5.0 s
  channel    : name=soak_4_523230936986900 payload=64B depth=1024 delivery=kQueue lease=1000 ms
  writer     : 10000 Hz, deadline-paced, retry on kFull (backoff 1000..200000 ns)
  components : 2 x 100 Hz (scheduler.h), watchdog timeout 200 ms, check 10.0 ms
  sampling   : every 10 s, memory/handle baseline after 5 s warmup
[baseline t=   5s] ws=4.5MB handles=68 frames=49900 published=49900 (warmup allocations excluded)
[t=  10s] frames=99980 rate=10000.1/s p99=0.6us ws=4.5MB handles=68 evicted=0 torn=0
[t=  20s] frames=199961 rate=10000.0/s p99=0.6us ws=4.5MB handles=68 evicted=0 torn=0
[t=  30s] frames=299949 rate=10000.0/s p99=0.9us ws=4.5MB handles=68 evicted=0 torn=0
[t=  40s] frames=399950 rate=10000.1/s p99=1.2us ws=4.5MB handles=68 evicted=0 torn=0
[t=  50s] frames=499962 rate=9999.9/s p99=1.2us ws=4.5MB handles=68 evicted=0 torn=0
[t=  60s] frames=599962 rate=10000.0/s p99=1.2us ws=4.5MB handles=68 evicted=0 torn=0
[t=  70s] frames=699974 rate=10000.0/s p99=1.0us ws=4.5MB handles=68 evicted=0 torn=0
[t=  80s] frames=799930 rate=10000.0/s p99=0.9us ws=4.5MB handles=68 evicted=0 torn=0
[t=  90s] frames=899975 rate=10000.0/s p99=0.8us ws=4.5MB handles=68 evicted=0 torn=0
[t= 100s] frames=999936 rate=10000.0/s p99=0.7us ws=4.5MB handles=68 evicted=0 torn=0
[t= 110s] frames=1099931 rate=10000.0/s p99=0.7us ws=4.5MB handles=68 evicted=0 torn=0
[t= 120s] frames=1199969 rate=10000.0/s p99=0.7us ws=4.5MB handles=68 evicted=0 torn=0

[summary]
  result     : PASS
  duration   : 120.01 s (requested 120.00 s), 12 samples every 10 s
  frames     : 1199969 published / 1199969 counted by writer (skew +0), 0 kFull retries, 0 publish errors
  pacing     : 2324 catch-up publishes, 0 schedule re-aligns (>20 ms late), 1199969 frames
  rate       : 9998.9/s over the whole run, 10000.0/s in the last window
  latency    : p50=0.10us p90=0.10us p99=0.70us p999=4.61us max=90.11us (cumulative)
               window p99: first 0.61us -> last 0.51us (-15.8%)
  readers    : 4 threads, total ok=4799876 empty=5382559219 torn=0 bad=0 nonmono=0 unexpected=0
  memory     : baseline 4.5 MB @ t=5.0s -> final 4.5 MB, growth -8192 B (peak +4096 B), allowed 1048576 B
               rate -0.24 MB/h (limit 5.00 MB/h), max monotone rise streak 1 of 8
  handles    : baseline 68 -> final 68 (+0)
  watchdog   : 12000 checks, 0 missed windows, all_ok=yes, max check gap 28.23 ms, left kOk at t=never
  component  : soak_a     steps=12003 overruns=0 mean=0.523us max=55.400us core=-1
  component  : soak_b     steps=12003 overruns=0 mean=0.462us max=24.000us core=-1
  invariants : memory=OK handles=OK counter=OK torn=OK watchdog=OK
  metrics    : {"counters":{"soak.frames":1199969,"soak.full_retries":0,"soak.publish_errors":0},"histograms":{"soak.publish_ns":{"count":1199969,"min":0,"max":90112,"sum":106945256,"mean":89.123,"p50":104,"p90":104,"p99":704,"p999":4608}}}
RESULT: PASS (all 5 invariants held)
```

退出码 0。

对这份输出的解读（也解释了判据为什么这么定）：

1. **速率 9999.9–10000.1/s**，12 个窗口全部到位；`skew +0` 说明环与写者计数逐帧一致；
   `kFull` 为 0，`pace_miss` 为 0，只有 2324 次（0.2%）"补发"——那是 OS 抢占几十微秒后
   追回时间表，正是 §5 那条有界追帧在起作用。没有它，同样的机器上速率会掉到 9489/s。
2. **工作集 4.5 MB 全程不动**（`-8192 B`，峰值 `+4096 B`，正好一页），最长单调上升串 1，
   离 8 连涨的门限很远——这是"无泄漏"在该窗口内的证据，也是判据不会误报的证据。
3. **句柄 68 → 68**，一个不长。
4. **`torn=0`、`bad=0`、`nonmono=0`、`evicted=0`**：4 个读者读了 480 万帧（每帧 4 个读者
   各读一次），没有一次撕裂、没有一次载荷不一致、没有一个读者被驱逐。
5. **看门狗 12000 次 Check、0 missed**，两个组件各 12003 步、0 overrun。
6. **本机同一天的三次 2 分钟运行里，`max` 分别是 12.06 ms / 90.11 µs / 475 µs**，组件
   单步最大到过 1.23 ms——都是 OS 抢占（单帧被停 12 ms），不是 keel 的延迟。所以本程序的
   **判据里没有延迟**，只把分位数和漂移打印出来：[docs/15 §1.4](../docs/15-datapath-spec.md)
   已经声明开发机上 p99/max 由调度主导。同理 `window p99 -15.8%` 只报告不判定——
   0.61→0.51 µs 在 512–1024 ns 段只有一个桶的差别（桶宽 32 ns），是噪声不是回归。
   真要判 p99 漂移，必须在 E2 隔离测台上跑。

## 8. 反例验证：`--leak` 必须被判 FAIL

`--leak` 让每个读者在每次成功读到一帧时 `push_back` 一个 8 B 元素到一个
`thread_local`、永不清理的 vector（封顶 2 MB/读者，防止反例本身把机器吃光）。
它只为证明"内存判据能失败"而存在，不是产品路径。

```
keel soak test (T-S-01 / T-S-02 short form)
  ...
  MODE       : --leak NEGATIVE CONTROL (readers leak 8 B per read)
[baseline t=   5s] ws=6.3MB handles=68 frames=49867 published=49867 (warmup allocations excluded)
[t=  10s] frames=99989 rate=10000.1/s p99=0.5us ws=8.4MB handles=68 evicted=0 torn=0

!!! INVARIANT VIOLATED [memory] at t=10.0s (occurrence #1): working set grew 2203648 B since baseline, limit 1048576 B (= max(1024 KB noise floor, 5 MB/h over 0.0014 h)); ws=8.4 MB baseline=6.3 MB
    snapshot : t=10.0s frames=99989 published=99989 rate=10000.1/s retries=0 pace_miss=0 pace_late=74 stall=0.0us
               latency p50=0.1us p90=0.1us p99=0.5us p999=1.7us max=26.6us window_p99=0.5us
               ws=8.4MB (+2203648 B vs baseline) handles=68 (+0) evicted=0 torn=0 rise_streak=1
               readers ok=399956 empty=439807452 torn=0 bad=0 nonmono=0 unexpected=0
               watchdog checks=999 missed=0 all_ok=yes
[t=  20s] frames=199891 rate=10000.0/s p99=0.5us ws=11.5MB handles=68 evicted=0 torn=0
[t=  30s] frames=299947 rate=10000.0/s p99=0.5us ws=13.3MB handles=68 evicted=0 torn=0

!!! INVARIANT VIOLATED [memory] at t=30.0s (occurrence #3): working set grew 7413760 B since baseline, limit 1048576 B (= max(1024 KB noise floor, 5 MB/h over 0.0069 h)); ws=13.3 MB baseline=6.3 MB
    snapshot : t=30.0s frames=299947 published=299947 rate=10000.0/s retries=0 pace_miss=0 pace_late=222 stall=0.0us
               ...
    (dumps exponentially backed off: next full snapshot at occurrence #7)
[t=  40s] frames=399973 rate=9999.9/s p99=0.5us ws=13.3MB handles=68 evicted=0 torn=0
[t=  50s] frames=499994 rate=10000.0/s p99=0.5us ws=13.3MB handles=68 evicted=0 torn=0
[t=  60s] frames=599931 rate=10000.0/s p99=0.5us ws=13.3MB handles=68 evicted=0 torn=0
[t=  70s] frames=699932 rate=10000.0/s p99=0.5us ws=13.3MB handles=68 evicted=0 torn=0

!!! INVARIANT VIOLATED [memory] at t=70.0s (occurrence #7): working set grew 7397376 B since baseline, limit 1048576 B (= max(1024 KB noise floor, 5 MB/h over 0.0181 h)); ws=13.3 MB baseline=6.3 MB
    ...
    (dumps exponentially backed off: next full snapshot at occurrence #15)
[t=  80s] frames=800008 rate=10000.0/s p99=0.5us ws=13.3MB handles=68 evicted=0 torn=0
[t=  90s] frames=899867 rate=10000.0/s p99=0.6us ws=13.3MB handles=68 evicted=0 torn=0
[t= 100s] frames=999966 rate=10000.0/s p99=0.6us ws=13.3MB handles=68 evicted=0 torn=0
[t= 110s] frames=1099867 rate=10000.0/s p99=0.6us ws=13.3MB handles=68 evicted=0 torn=0
[t= 120s] frames=1199887 rate=10000.0/s p99=0.6us ws=13.3MB handles=68 evicted=0 torn=0

[summary]
  result     : FAIL
  duration   : 120.00 s (requested 120.00 s), 12 samples every 10 s
  frames     : 1199887 published / 1199887 counted by writer (skew +0), 0 kFull retries, 0 publish errors
  pacing     : 1456 catch-up publishes, 0 schedule re-aligns (>20 ms late), 1199887 frames
  rate       : 9998.9/s over the whole run, 10000.0/s in the last window
  latency    : p50=0.10us p90=0.10us p99=0.61us p999=2.69us max=180.22us (cumulative)
               window p99: first 0.51us -> last 0.61us (+18.8%)
  readers    : 4 threads, total ok=4799548 empty=5283436600 torn=0 bad=0 nonmono=0 unexpected=0
  memory     : baseline 6.3 MB @ t=5.0s -> final 13.3 MB, growth +7397376 B (peak +7413760 B), allowed 1048576 B
               rate +220.84 MB/h (limit 5.00 MB/h), max monotone rise streak 3 of 8
  handles    : baseline 68 -> final 68 (+0)
  watchdog   : 11998 checks, 0 missed windows, all_ok=yes, max check gap 30.84 ms, left kOk at t=never
  component  : soak_a     steps=12002 overruns=0 mean=0.522us max=30.000us core=-1
  component  : soak_b     steps=12002 overruns=0 mean=0.475us max=23.600us core=-1
  invariants : memory=FAIL handles=OK counter=OK torn=OK watchdog=OK
  violations :
    - memory    12 occurrence(s), first at t=10.0s: working set grew 2203648 B since baseline, limit 1048576 B (= max(1024 KB noise floor, 5 MB/h over 0.0014 h)); ws=8.4 MB baseline=6.3 MB
  metrics    : {"counters":{"soak.frames":1199887,"soak.full_retries":0,"soak.publish_errors":0},"histograms":{"soak.publish_ns":{"count":1199887,"min":0,"max":180224,"sum":97361072,"mean":81.142,"p50":104,"p90":104,"p99":608,"p999":2688}}}
RESULT: FAIL (invariant violated)
```

退出码 1。三点值得注意：

1. **判据在 2 分钟内、第一次采样（t=10 s，即基线后 5 s）就抓到了**：`+2.20 MB` 远超
   1 MB 地板。假设每帧泄漏更小（比如 0.5 B/帧 ≈ 20 KB/s），则会先撞上 8 连涨 + 64 KB
   那条趋势判据，也不会漏。
2. **失败定位精确到不变量与时刻**：`[memory] at t=10.0s`，且 `handles=OK / counter=OK /
   torn=OK / watchdog=OK`——说明负载本身仍然健康（速率没掉、无撕裂、无超期），是**单纯
   的内存泄漏**，不是"整台机器抖了"。这就是"5 条分开判"的价值。
3. **指数退避生效**：12 个采样点全部判定失败（`12 occurrence(s)`），但完整快照只打了
   3 次（#1、#3、#7），下一档是 #15。8 小时的持续性泄漏也不会刷屏。

顺带一个反面观察：泄漏封顶后工作集停在 13.3 MB 不动，`max monotone rise streak` 只有 3
——如果只看"单调上升"这一条，封顶后的泄漏会被漏掉；是速率/地板那条判据抓住了它。两条
判据互补，不能只留一条。

## 9. 跑 8 小时，最可能先崩的是哪条判据

先把观察到的"机器抖动"摆出来（**Windows 时期**同一天三次 2 分钟跑的最坏值；Linux 上的对应量没有收录，趋势相同）：

| 观测量 | 实测 | 对应判据的阈值 | 余量 |
|---|---|---|---|
| 写者单帧发布耗时最大值 | **17.8 ms**（被 OS 抢占） | 无（不判延迟） | — |
| 监控线程 Check 最大间隔 | **48.6 ms**（周期 10 ms） | 组件 200 ms 无心跳 | **4.1×** |
| 组件单步最大值 | 1.23 ms | 同上 | — |
| 读者停顿 | 未观测到（`evicted=0`） | 1 s 租约 | **≥20×** |

**结论：8 小时里最可能第一个崩的是「看门狗」这条。**

理由不是 keel 会坏，而是这条判据对**机器**最敏感、而对**负载**最不敏感：

1. **余量最小且是闩锁的**。它要求 100 Hz 的组件线程连续 200 ms 没有被调度。本机 2 分钟
   内已经出现过 48.6 ms 的线程停顿（约 5 个周期），8 小时是它的 240 倍时长，只要来一次
   200 ms 级别的停顿（全盘病毒扫描、虚拟机热迁移、另一个 CI 作业抢满核、笔记本
   降频/休眠唤醒），`missed_windows` 就会 +1。而这个计数**只增不减**、`all_ok()` 一旦
   为假就再也不会自己变真——一次抖动 = 整轮 FAIL，没有恢复路径。
2. **它和「撕裂」是同一次事件的连锁**。若停顿超过 1 s（lease），读者会被租约驱逐；
   被驱逐的读者不再受水位保护，写者立刻可以覆盖它脚下的槽位 → `torn_count() > 0`，
   第二条判据同时崩。所以真正的排序是：先看门狗（200 ms），撕裂紧随其后（1 s）。
   `evicted_count()` 一起判，就是为了在撕裂**之前**把这次事件指出来。
3. 其余三条的余量大到几乎不可能先崩：
   - **内存**：负载稳态零分配，2 分钟实测 `-8 KB`（峰值 +1 页）。8 h 的预算是 40 MB，
     除非 keel 真有慢泄漏（那正是我们想抓的），否则它不会动。
   - **句柄**：稳态不创建句柄，实测 68→68；只有 keel 或错误路径漏句柄才会动。
   - **计数器**：8 h = 2.88 亿帧，距 2^64 有 10 个数量级的余量；判据仍然逐次检查严格
     单调，因为"被重置"比"回绕"现实得多。

**结论的用法**：如果 8 h 跑出 `watchdog=FAIL` 而其余四条 OK，第一反应应该是**查环境**
（那 200 ms 里这台机器在干什么），而不是查 keel——判据已经把"哪一刻、当时的帧数/延迟/
内存/句柄"都打出来了。反过来，如果 8 h 跑出 `memory=FAIL` 或 `handles=FAIL`，那是真
发现，值得按 [docs/10 §8.2](../docs/10-verification.md) 的泄漏检测流程查下去。

要降低这条判据的环境敏感度（同时不削弱 T-F-05 的检出承诺），正确做法不是放宽 200 ms，
而是：把 soak 放到 [docs/19 §8](../docs/19-test-matrix.md) 的 E2 隔离测台；或者给
100 Hz 组件设 `ScheduleConfig::priority > 0`（本程序刻意保留默认值，避免把"能不能拿到
实时优先级"混进稳定性结论里）。

## 10. 本程序不覆盖的东西（诚实声明）

1. **只有单进程**。读者是同进程线程，虽然走的是共享内存段与公开 API，但没有跨进程
   握手、没有进程崩溃后的租约回收（T-F-11/12/13）。那部分属于故障注入矩阵。
2. **只有工作集 + 句柄数**。堆外泄漏（SHM、GPU 显存）与 fd 计数不在判据里；
   [docs/10 §4.2](../docs/10-verification.md) 要求的"池记账 / `/proc/<pid>/fd`"需要池 API。
   本程序在 Linux 上用 `/proc/self/status`（`VmRSS`）与 `/proc/self/fd`（目录项数），
   因此 fd 计数**已经**在判据里；缺的是 SHM 段与 GPU 显存。
3. **不做故障注入**。T-S-04 的"每 6 h 注入一次随机故障"要接 `keelctl inject`
   （[docs/10 §3](../docs/10-verification.md)），本程序只提供稳定的基线负载。
4. **不判延迟**。共享测试机上 p99/max 由调度主导（见过 12–17.8 ms 的单帧），判它会变成
   随机失败；只打印累计分位、滑窗 p99 首尾漂移，供 E2 上人工判读。
5. **2 分钟只能证明判据工作，不能证明无泄漏**。内存判据的时间常数是"12 min 后由速率项
   接管"，所以 `--minutes 2` 是 PR 冒烟，`--minutes 60` 才有统计意义，T-S-02 要求 8 h 起。
6. **约占 (R+3) 个逻辑核**（§5）。在只有 4 个逻辑核的 CI 机器上，自旋的读者与组件会互相
   抢占，`rate` 会掉、看门狗可能误报——这不是被测对象的问题，是本程序的已知前提：
   测台至少要有 R+4 个核。
