# 63 · 时钟健康度：给 ClockMonitor 找消费者

> 平台：Linux（x86-64）。aarch64 未跑。验证状态：**部分验证**（`clock_health_test`
> 已接入 ctest 并在 x86-64 通过；真实 NTP / PHC / VM 场景未跑，见 §10）。
> 最后同步：2026-12-16。
>
> 对应缺陷：**D-F08-1**（[52](52-fault-matrix.md) §3.1「时钟健康度没有消费者」）。

---

## 1. 问题：监控发现了，但没人听

[52](52-fault-matrix.md) 的 F08 注入一次墙钟前跳 250 ms（单调轴不受影响）。实测：

* `ClockMonitor` 正确报出 `jumped_forward`、`anomalies+1`、`max_seen_jump≈250 ms`；
* 融合层输出**停摆**（`merged=0`、`unpaired` 增长）——这是融合层**正确**的行为：
  两路时间戳相差 250 ms，超出 20 ms 对齐窗口，它拒绝拼一对坏样本；
* 但系统里**没有任何"时钟异常"信号**。操作者只能看到"融合没有输出"，无法区分
  "对端掉线了"与"时钟被拨了"。这一列被登记为**有静默损坏**。

根因不是 `ClockMonitor` 不会检测，而是它的 `Status` 是**单次采样的原始标志**：

* 只回答"这一拍有没有异常"，没有锁存，10 ms 后下一拍干净就消失了；
* 不区分"墙钟被拨"与"单调轴冻结"（见 §4）；
* 没有任何产品代码读它，也没有接到 `Supervisor` 的触发源。

`include/keel/clock_health.h` 就是补上的这一层：检测仍然由 `ClockMonitor` 做，
新层只负责**判型、锁存、分级、接线**。

## 2. 结论摘要

| 问题 | 结论 |
|---|---|
| 停摆和跳变怎么区分 | 只有 **Δmonotonic > 0** 时 `jumped_*` 才可信；Δmonotonic <= 0 时归入停摆，由 `ClockMonitor` 的 stall 累加器判 |
| 谁应该改变行为 | **两边都要，但职责不同**：Supervisor 做系统级降级，数据面组件本地查 `state()` 决定时间戳是否可用（§5） |
| 严重度 | `kStalled`（时基坏了）> `kUncertain`（监控失明）> `kJumped`（只有绝对时间消费者受影响） |
| 误报 | 1 ms 跳变阈值 = 500 ppm NTP slew 在 10 ms 采样下增量的 **200 倍**；比 NTP 步进（≥100 ms 量级）小两个数量级 |
| F08 现在能不能发现 | **能**：`kJumped` + Supervisor 降级 + 融合消费者自己的 clock 拒绝计数；证据见 §8。边界是"本进程的时钟"，不是对端时钟 |
| 全局还是每组件一份 | **每进程一份、全局共享、只读查询**；不要每个组件各建一个（§6） |

## 3. API 与状态机

### 3.1 用法

```cpp
#include "keel/clock_health.h"

keel::ClockHealth::Config cfg;   // 10 ms 采样 / 1 ms 跳变 / 50 ms 停摆（规格三字段）
keel::ClockHealth::Options opt;  // 锁存、触发源名、测试注入
opt.trigger = "clock";           // Supervisor 规则里的触发源名
opt.stall_trigger = "clock.monotonic";  // 可选：单调钟停摆单独走更严的规则
keel::ClockHealth clock_health = keel::ClockHealth::Create(cfg, opt);

// 监控线程：每拍调用；ReportTo 每拍都报（健康也报，恢复才看得见）
void MonitorStep(keel::Supervisor& supervisor) {
    const uint64_t now = keel::pal::MonotonicNs();
    clock_health.Tick(now);
    clock_health.ReportTo(supervisor);
    supervisor.Tick();
}

// 数据面：用绝对时间戳之前问一句
bool DropForClock(const keel::ClockHealth& clock_health, uint64_t& clock_rejected) {
    if (clock_health.state() == keel::ClockHealth::State::kOk) {
        return false;
    }
    ++clock_rejected;  // 显式计数，不要静默丢
    return true;
}
```

`Config` 刻意保持规格里的**三个字段**：C++17 的聚合初始化
`Config{period, jump, stall}` 一旦多一个字段，就会在 `-Wextra -Werror` 下触发
`-Wmissing-field-initializers`。锁存/触发源/注入这些"接线参数"因此放在 `Options`
里；单参 `Create(cfg)` 等价于 `Create(cfg, Options{})`。

### 3.2 状态

```text
                 Tick（采样正常）
  kUncertain ───────────────────────► kOk
      ▲                                │  │
      │ 超过 2 个采样周期没采样           │  │ 跳变 / 停摆
      └────────────────────────────────┘  ▼
                                      kJumped / kStalled
                                           │
                        hold_ns 内保持；重复异常续期
                                           │
                                      hold 到期且采样干净
                                           ▼
                                          kOk
```

| 状态 | 含义 | 何时进入 | 何时离开 |
|---|---|---|---|
| `kUncertain` | 没有证据：从未采样，或最近一次采样已超过 2 个周期 | 构造后 / `Tick` 饿死 | 下一次成功采样且未过 2 个周期 |
| `kOk` | 最近采样正常，且没有锁存中的异常 | 首次采样 / 锁存到期 | 异常采样 |
| `kJumped` | 墙钟相对单调轴发生步进 | Δmono > 0 且 \|Δwall−Δmono\| > `max_jump_ns` | `hold_ns` 到期 |
| `kStalled` | 单调轴停摆或倒退 | `ClockMonitor::stalled` | `hold_ns` 到期 |

`kStalled` 优先于 `kJumped`：同一拍两者都成立时只记停摆。锁存期内旧的更严重状态
不会被新的较轻状态覆盖（例：停摆恢复后、停摆锁存期未满时又发生一次墙钟跳变，
仍报 `kStalled`）。

另一个例外：**已确认的 `kStalled` 在锁存期内不会被 `kUncertain` 覆盖**。如果停摆
确认后采样线程又停了，`state()` 仍报 `kStalled`（更严重、且 Supervisor 的停摆
专用规则不能因此被解除）；锁存过期后才转为 `kUncertain`。`kJumped` 没有这个
待遇：失明比已知的墙钟跳变更严重。

### 3.3 采样节拍

`Tick(now_ns)` 每拍调用，但只有满足以下任一条件才真正读两个时钟：

1. 第一次 Tick；
2. `now - last_sample >= sample_period_ns`；
3. `now` 相对上一拍**没有前进**（`now <= last_tick`，含重复调用与单调轴冻结）；
4. `now < last_sample`（时间源与采样时刻不一致，重建基线）。

第 3 条是必要的：如果采样节拍也用"被监控的单调轴"来节流，单调轴一冻结，采样
也跟着停，停摆就永远发现不了。`now` 不前进时强制采样，让 `ClockMonitor` 能用
墙钟的正增量继续累计停滞时长。

### 3.4 锁存与计数

* `hold_ns` 默认 **1 s**。墙钟跳变通常只在一个采样点出现；不锁存的话，
  `Supervisor` 的确认窗口（本项目矩阵测试用 100 ms）还没到，触发源就恢复了。
  锁存期内每次新异常都会**续期**，不会提前结束。
* 锁存是**最小保持时间，不是"到期就宣布恢复"**：如果最近一次采样本身就是异常
  采样（还没有干净样本），即使 `hold_ns` 已过也保持原状态；等一个干净采样之后
  才可能回 `kOk`。
* `hold_ns == 0` 按一个 `sample_period_ns` 处理：异常至少能被下一拍看到。
* `anomaly_count()` 是**异常采样次数**，与 `ClockMonitor::anomalies` 同口径：
  持续停摆会按采样次数累加，不是一个 episode 只记一次。
* `jump_count()` / `stall_count()` 把异常按判型拆开，且
  `anomaly_count == jump_count + stall_count`。
* `last_anomaly_ns()` 是最近一次跳变/停摆的**单调轴时刻**；`kUncertain` 不更新
  它——那是"没采样"，不是"测到了时钟异常"。

### 3.5 Supervisor 接线

`ReportTo(sup)` 每次调用都上报：

| 触发源 | `kOk` | `kJumped` | `kStalled` | `kUncertain` |
|---|---|---|---|---|
| `Options::trigger`（默认 `"clock"`） | 健康 | **不健康** | **不健康** | **不健康** |
| `Options::stall_trigger`（可选） | 健康 | 健康 | **不健康** | 健康 |

应用必须在 `DegradationRule` 里声明用到的触发源名字；没声明时
`Supervisor::Report` 返回 false 并计入 `unknown_triggers`（[29](29-supervisor.md)
的"不静默成功"约定），不会崩溃。默认 `stall_trigger` 为空 = 只上报聚合触发源；
打开它才能让"时基坏了"和"墙钟被拨"走不同级别。

## 4. 停摆与跳变怎么区分（核心）

### 4.1 `ClockMonitor` 的跳变定义有一个派生假象

`clock.h` 的定义是：

```text
jump = Δrealtime - Δmonotonic
```

正常运行时 jump≈0。墙钟被拨 +250 ms 时 Δmono 正常、Δwall 多 250 ms，jump=250 ms
——这是真正的跳变。

但**单调轴冻结**时 Δmono = 0、墙钟正常前进：jump = Δwall > `max_jump_ns`，
`ClockMonitor` 会同时置 `jumped_forward`。它不是"墙钟被拨了"，而是"单调轴停了"
在差值里的投影。第一版如果直接把 `status().jumped_forward` 转发成 `kJumped`，
就会把**系统时基故障**误报成**墙钟调整**，修复方向完全相反。

### 4.2 做法：同源读数 + 只采信 Δmono > 0 的 jump

`ClockHealth` 自己读一次双轴读数，把同一份读数通过内部 `TimeSource` 喂给
`ClockMonitor`（两个轴只读一次，判定与读数同源），因此它同时知道 Δmono：

| 场景 | Δmono | Δwall | `ClockMonitor` | `ClockHealth` |
|---|---:|---:|---|---|
| 正常 | >0 | ≈Δmono | 无 | `kOk` |
| 墙钟前跳 250 ms | >0 | Δmono+250 ms | `jumped_forward` | `kJumped` |
| 墙钟倒退 | >0 | Δmono−5 ms | `jumped_backward` | `kJumped` |
| 单调轴刚冻结（<50 ms） | 0 | >0 | `jumped_forward`（假象） | `kOk`，等 stall 阈值 |
| 单调轴冻结超过阈值 | 0 | >0 | `jumped_forward` + `stalled` | `kStalled`（停摆优先） |
| 单调轴倒退 | <0 | 任意 | `stalled` | `kStalled` |
| 两轴同时冻结 | 0 | 0 | 无 | 无法发现（需要外部心跳） |

**判型规则**：

```text
stalled = ClockMonitor::status().stalled
jumped  = (jumped_backward || jumped_forward) && Δmonotonic > 0
if stalled      -> kStalled
else if jumped  -> kJumped
else            -> 本拍无异常
```

### 4.3 为什么不用 `stalled` 单独判停摆

冻结的头 50 ms 里 `ClockMonitor::stalled` 还是 false（它要求累计**超过**
`stall_threshold_ns`），只有那个假象 `jumped_forward`。如果直接转发 jumped，
会在这 50 ms 里报"墙钟被拨"；如果只信 `stalled`、把 jumped 全丢掉，又会在真正
的墙钟跳变时漏报。所以必须用 Δmono 把同一个 jump 标志拆成两种解释。

代价是：单调轴冻结后的**确认时延有上界 `stall_threshold_ns`（默认 50 ms）**。
这是 `ClockMonitor` 的抗误报窗口（单次采样分辨率/读数抖动不应该立刻判灾难），
本层不绕过它；要更快只能调小配置。

## 5. 谁应该因为 clock anomaly 改变行为

答案是**分层，而不是二选一**：

### 5.1 Supervisor：系统级降级（必须接）

`ReportTo(sup)` 把"clock"（以及可选的"clock.monotonic"）交给降级链。理由：

* 只有 `Supervisor` 拥有**跨组件的降级动作**、防抖、动作超时升级、逐级恢复；
* 时钟异常是**系统级条件**，不是某个组件的局部错误；让每个组件各写一套
  "要不要降级"的逻辑，等级和时序会不一致；
* 降级链的级别、动作、确认窗口是应用策略（[29](29-supervisor.md) 的定位），
  `ClockHealth` 不替应用决定"跳一下墙钟要不要靠边停车"。

### 5.2 数据面组件：本地查 `state()`（也必须接）

用绝对时间做**逐帧决策**的组件必须自己查：

* E2E/融合用时间戳做对齐：跨过跳变点的两个时间戳不能配对；
* 用墙钟做去重窗口、超时、日志对齐：跳变会让窗口瞬间放大/缩小；
* 单调轴停摆时：所有用 `MonotonicNs` 做超时/周期的逻辑同时失效，不能继续等。

为什么不能只靠 Supervisor：

1. **时延**：Supervisor 的确认窗口 + 动作线程是几十到几百毫秒；一个 250 ms 的
   坏时间戳窗口可以在降级动作落地前流过去；
2. **语义**：很多正确的局部动作不是"降级"——丢掉这一对、把时间戳重锚、把
   这一帧标记为 clock-suspect，都是组件自己的数据面决策；
3. **可观测性**：组件记一个 `clock_rejected` 计数，比全局级别更能定位问题。

`state()` 每次调用会读一次 `MonotonicNs`（vDSO，约几十纳秒）来算"多久没采样"；
在每帧一次的量级上可以忽略，但不要在紧循环里无条件轮询。

### 5.3 监控自身的存活

`state()` 用 `Options::now` 在**查询时**计算"最近一次采样距今多久"，所以：

* 采样线程还活着、只是某个组件被饿死：组件恢复后查询，`last_sample` 是新鲜的，
  得到 `kOk`——不会把自己的调度问题误判成时钟问题；
* 采样线程死了 / 被阻塞：`last_sample` 变旧，任何线程查询都得到 `kUncertain`。

这要求**观测者不是采样线程本身**：如果同一个线程既 `Tick` 又 `ReportTo`，它被
饿死时没人能替它说话。这正是 `Watchdog` 的定位（[03 §4.7](03-runtime.md)）。
本层不创建线程，也不假装能检测自己的调度饥饿。

### 5.4 一张表

| 消费者 | 输入 | 动作 | 不这样做的后果 |
|---|---|---|---|
| `Supervisor` | `ReportTo` 的触发源 | 按应用规则降级/恢复 | 时钟异常没有系统级响应，F08 的静默停摆 |
| 融合/E2E/时间戳组件 | `state()` | 拒绝配对、重锚、显式计数 | 坏时间戳被当正常数据用，或停摆无人解释 |
| 超时/周期逻辑 | `state()` | 停摆时进入安全状态/换时基 | 用坏时基继续算 deadline，可能永不触发 |
| 运维/日志 | `last_anomaly_ns` 与计数 | 取证、告警 | 只有"输出没了"，无法归因 |

## 6. 全局一份，还是每组件一份？

**每进程一份 `ClockHealth`，由监控线程持有；组件拿只读引用/查询入口，不自己
`Tick`。** 理由：

1. **时基是进程/系统级的**。`CLOCK_MONOTONIC`/`CLOCK_REALTIME` 全系统共享，
   多个采样器只会得到同一结论的多个副本，不会更准。
2. **归属正确**。组件被调度器饿死时，它自己的采样器当然会看到"很久没采样"；
   如果每组件一份，它会把自己的调度问题报成"时钟不确定"。全局采样器的
   `last_sample` 才能把"时钟坏了"与"这个组件没跑"分开。
3. **成本**。每次采样是两个 vDSO 调用；每组件一份会把系统调用量乘以组件数，
   而结论完全重复。
4. **一致性**。融合层和 E2E 层必须对"当前墙钟可不可信"有同一个答案，否则
   一个拒、一个收。

例外：**独立的时钟域**（对端传感器、PHC、另一台机器）需要各自的监控/质量跟踪，
不能复用本进程的 `ClockHealth`。本层只回答"本进程的两个系统时钟现在怎么样"。

## 7. 阈值与误报依据

### 7.1 默认值

| 参数 | 默认 | 依据 |
|---|---:|---|
| `sample_period_ns` | 10 ms | 两个 vDSO 读数约几十 ns；100 Hz 足够覆盖 50 ms 停摆阈值（5 个样本）；比 Supervisor 的典型 100 ms 确认窗口细一个量级 |
| `max_jump_ns` | 1 ms | 500 ppm NTP slew 在 10 ms 内只累积 5 µs，阈值是它的 200 倍；NTP 步进通常是 ≥100 ms 量级，阈值比它小两个数量级；远大于实测亚微秒级采样抖动 |
| `stall_threshold_ns` | 50 ms | 5 个采样点；100 ms 冻结一定能在其内确认；同时避免单次读数分辨率/VM 抖动误判 |
| `Options::hold_ns` | 1 s | 必须长于 Supervisor 的确认窗口；单次墙钟跳变只在一个采样点出现，不锁存就只剩 10 ms 可见 |
| `stale_after` | 2×period（20 ms） | 连续错过两个采样点才算"监控失明"；恰好 2 个周期不报（严格大于） |

### 7.2 NTP slew 为什么不会误报

* NTP 的 slew 是**频率调整**，规范量级 ≤ **500 ppm**（即 5×10⁻⁴）。
* 在 10 ms 采样周期下，每次采样墙钟只比单调轴多走：
  `10 ms × 5×10⁻⁴ = 5 µs`，远小于 1 ms。
* 即使采样被拖到 2 个周期（20 ms），也只有 10 µs。
* 关键性质：判据是**单次采样的增量差** `Δwall − Δmono`，不是累计偏移。恒定
  slew 每拍都只有 5 µs，20 s 后累计偏移 10 ms 也不会触发——除非某一次采样
  间隔长得足以让 500 ppm 累积超过 1 ms（约 2 s 不采样，那时早就该报
  `kUncertain` 了）。
* 与 NTP **步进**的距离：`ntpd` 的 step 阈值是 128 ms 量级，`chrony` 默认
  `makestep` 也是秒级；250 ms 的 F08 注入是 1 ms 阈值的 250 倍。1 ms 落在
  "正常 slew（µs/拍）"与"步进（≥100 ms）"之间，两边各有约 200 倍/100 倍余量。

### 7.3 采样线程被抢占

`clock.h` 已记录：两个读数不是原子取得的，线程在两次读之间被抢占的时长会表现为
一次向前跳变。实测采样抖动在亚微秒级，1 ms 阈值有约 1000 倍余量；但共享测试机
被压满时抢占可以超过 1 ms，会多报一次 `kJumped`。这是**已知误报源**，缓解手段是
提高监控线程优先级/绑核，而不是继续抬高阈值——阈值越高，250 ms 的 F08 仍能检出
（250 倍），但更小的真实步进会被放过。

### 7.4 退化输入

| 输入 | 语义 |
|---|---|
| `sample_period_ns == 0` | 按 1 ns 处理：每个 Tick 都采样（明确退化，不静默当成默认值） |
| `max_jump_ns == 0` | 任何非零 jump 都算异常（沿用 `ClockMonitor` 的严格大于） |
| `stall_threshold_ns == 0` | 第一个冻结采样点（墙钟有正增量）就报停摆 |
| `Options::hold_ns == 0` | 按一个采样周期锁存 |
| `trigger` 为空 | 按 `"clock"` 处理 |
| `Options::stall_trigger == Options::trigger` | 去重，只上报一次 |
| `Options::stall_trigger` 非空但规则未声明 | `Supervisor::Report` 返回 false，计入 `unknown_triggers`；这是配置错误，应用应看统计 |

## 8. F08 复现与证据

`tests/clock_health_test.cc` 的用例 7 用**确定性时间线**复现 F08 的因果链，不引入
shm：

* 传感器 A 用单调轴打时间戳，传感器 B 用**墙钟**打时间戳（F08b 的错位来源：
  一路用绝对时间、另一路不受墙钟跳变影响）；
* 融合窗口的逻辑与 `merger.h` 同构：`|t_A − t_B| > sync_window(20 ms)` 就不产出；
* 第一段对齐 50 轮 → 正常融合；
* 第二段墙钟前跳 250 ms → B 的时间戳整体偏移，A 不变 → 持续超出窗口；
* 第三段墙钟稳定后，B 重新锚定（组件把已知的 +250 ms 修正掉）→ 恢复融合。

实测输出（x86-64，Release，`-Wall -Wextra -Werror`）：

```text
[7] F08：墙钟跳变 -> 融合输出停摆不再静默
      merged: clean=50 skew=0 resumed=700; clock_rejections=45 unpaired=5
```

| 观测量 | 值 | 说明 |
|---|---:|---|
| 对齐阶段 `merged` | 50 | 正常产出 |
| 跳变阶段 `merged` | **0** | F08 的停摆仍在——融合层拒绝拼坏样本是正确的 |
| 跳变阶段 `clock_rejections` | **45** | 融合消费者看到 `state() != kOk`，把丢弃**显式归因**为时钟异常 |
| 跳变阶段 `unpaired` | 5 | 检测延迟（≤1 个采样周期）内的普通对齐失败；之后全部带 clock 信号 |
| 恢复阶段 `merged` | 700 | 时间戳重锚 + 锁存到期后恢复 |
| Supervisor | `degraded` 动作被调用，最终回 `normal` | 系统级降级链也动了 |

所以对 F08 的回答是：

* **能发现**：`kJumped`、`jump_count+1`、`ReportTo` 把 "clock" 置为不健康、
  Supervisor 执行降级动作；融合消费者还有一个专用的 `clock_rejected` 计数。
  停摆不再是"只有 unpaired 增长"的哑状态。
* **发现的是"本进程墙钟被拨"**，不是"对端时钟被拨"。F08b 用 B 路时间戳偏移来
  模拟"只有用绝对时间的组件受影响"；如果 B 在另一台机器上，本进程的
  `ClockMonitor` 看不到它的时钟，需要 B 自己的 `ClockHealth` 或 E2E 时间戳
  质量跟踪。这个边界必须写清楚，不能把本进程的结论外推到对端。
* **检测时延** ≤ `sample_period_ns`（默认 10 ms）；`clock_rejections=45/50`
  里差的 5 轮就是这半个采样周期 + 第一次 Tick 的相位。
* 现有 `tests/fault_matrix_test.cc` 的 F08 仍是测试夹具**手工**把 `clock.jump`
  接到 Supervisor（见该文件 `RunF08ClockJump`）；产品侧现在可以用
  `ClockHealth::Options::trigger = "clock.jump"` 替换这段手工接线，规则名不变。

## 9. 测试覆盖

`clock_health_test`（`ctest -R clock_health_test`）：

| # | 用例 | 关键断言 |
|---:|---|---|
| 1 | 正常时钟 | 首次 Tick 前 `kUncertain`；之后 500 ms 一直 `kOk`；三个计数为 0 |
| 2 | 墙钟前跳 250 ms / 倒退 | `kJumped`、`anomaly_count+1`、`jump_count+1`、`stall_count==0`；锁存边界闭区间；倒退同样报 jump；最新采样仍是异常时 hold 到期也不恢复 |
| 3 | 单调钟停摆 100 ms | `kStalled`；**`jump_count==0`**（不被 `ClockMonitor` 的假象带偏）；`anomaly_count==stall_count`；恢复后锁存到期回 `kOk` |
| 4 | 不调用 Tick 超过 2 个周期 | 恰好 2 个周期 `kOk`；+1 ns `kUncertain`；计数不增；补 Tick 恢复；已确认停摆在锁存期内不被 `kUncertain` 降级 |
| 5 | NTP slew | 500 ppm（5 µs/拍）2000 拍 + 0.5 µs/拍 1000 拍，均 0 异常 |
| 6 | `ReportTo` | "clock" 不健康 → `degraded` 动作；`clock.monotonic` 不健康 → 直接 `safe_stop`（取最严一级，不先跑 degraded）；恢复后触发源解除、级别回 normal |
| 7 | F08 复现 | 跳变阶段 `merged==0` 且 `clock_rejections>0`；Supervisor 降级；重锚后 `merged>50`、回 normal |

测试用注入式 `FakeTime`（双轴）与 `Supervisor::Options::now`，全部确定性，不依赖
`sleep`、真实 NTP 或共享内存；唯一的真实等待是 Supervisor 动作线程落地（毫秒级）。

## 10. 边界与未覆盖

* **只监控本进程的系统时钟**。对端传感器/跨机时钟需要独立的质量跟踪；本层不做
  时钟同步，也不解释 E2E 时间戳的语义。
* **两轴同时冻结**（VM 整体暂停且时基不前进）没有可观测增量，本层发现不了；
  需要外部心跳/看门狗，这与 `clock.h` 的边界一致。
* **单调轴冻结的确认时延**受 `stall_threshold_ns` 限制（默认 50 ms）。这 50 ms 内
  状态是 `kOk`，不是 `kStalled`；要更快只能调小阈值。
* **采样线程被抢占 >1 ms** 会多报一次 `kJumped`（`clock.h` 的两读非原子问题），
  本层不掩盖。
* **`Tick` 不是线程安全的**；只允许一个采样线程。`state()`/`ReportTo` 可并发读。
* **没有真实 NTP/PHC/VM 注入**；F08 的证据来自注入式时间源，不是真网卡/真 PHC。
  [52](52-fault-matrix.md) §4 的"外部故障手段"缺口仍在。
* **aarch64 未跑**。本模块不依赖架构，但只有 x86-64 的 ctest 证据。
* **没有持久化**：计数与状态进程重启即清零；需要长期趋势就接 metrics。

## 11. 结论

* D-F08-1 的修复不是"让 ClockMonitor 更强"，而是给它一个**有状态、能锁存、
  能分级、能接线**的消费者。`ClockMonitor` 继续只做检测。
* 停摆/跳变的分界用 **Δmonotonic**：只有单调轴确实前进时，墙钟的增量差才是
  "墙钟被拨"；单调轴不前进时它是停摆的投影。这条规则同时解决了 F08 的误判
  风险和停摆检测。
* **Supervisor 做系统级降级，数据面组件本地查 `state()` 做逐帧决策**；两者缺一
  不可。只接 Supervisor 会太慢，只让组件查会失去全局降级链。
* **一个进程一份、全局共享**：时钟是全局时基，组件被饿死不应该怪时钟。
* F08 现在有专用信号了；但"发现"的边界是本进程时钟，不是对端时钟。这个边界
  必须和 [52](52-fault-matrix.md) 的"静默损坏不是 0"结论一起读。
