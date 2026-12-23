# 40 · GraphRunner 挂起检测与健康统计

> 平台：Linux（x86-64，16 核，GCC 13.3.0，Release `-O2 -Wall -Wextra -Werror`）。
> 验证状态：**已验证**（`graph_runner_health_test` + `graph_test` + `fault_matrix_test --only F05b`）。
> 最后同步：2026-12-16。

对应故障矩阵 [F05b](29-fault-matrix.md)：同一段 300–500 ms 的组件挂起放进单线程
`GraphRunner`，挂起期间没有任何计数变化，事后也只有 `deadline_misses + 1`。
本文回答三个问题：**外部怎么在挂起期间看见它、超期/停滞怎么判、接入的代价是多少**。

---

## 1. 结论

| 问题 | 结论 |
|---|---|
| 挂起期间靠什么可见 | **时间戳的年龄**，不是计数器的变化。`GraphRunner::health()` 暴露 `last_tick_ns` / `last_progress_ns` / `stage` / `phase` / `node`；外部线程按 `now - last_progress_ns > 2 × base_period_ns` 判定 |
| 为什么计数不动 | 单线程执行器卡在 `Step()` 里时，没有任何线程能继续写计数。"挂起期间计数增长"本身就是个伪命题——**心跳是在挂起前写好的，不是挂起期间写的** |
| 单步超期判据 | `step_ns > period_ns`（`Schedule` 里没有每节点预算，`period` 是唯一的隐式 deadline；与 `Scheduler` 的默认判据一致） |
| 整拍停滞判据 | `tick_ns > 2 × base_period_ns`；1× 是正常抖动和 `Run()` 允许的一拍落后，2× 才意味着丢掉整整一拍 |
| 新增开销 | **零新增 `clock_gettime`**：复用 `Tick` 已有的 tick 起点 / 每步起点 / 结束时间戳。1 节点图 1 万拍实测中位 **≈ +3 ns/拍**（多次取样 −2.2 ~ +4.7 ns/拍，已落在时钟调用噪声内） |
| F05b 能否定位 | **能**。10 ms 周期上挂起 500 ms，外部 **≈20.3 ms**（多次取样 20.1–21.0 ms）检出并定位到 `stage=step phase=1 node=1`（planner）；返回后 `max_step_ns=500.19 ms`、`overruns+1`、`stalled_ticks+1` |
| 该不该接 `Watchdog` | **不把 `Watchdog` 塞进 `GraphRunner`**（同一线程无法自检）。`GraphRunner` 只做**心跳源**，由独立监控线程采样 `health()` 后喂 `Watchdog`/`Supervisor`；配方见 §8 |

---

## 2. 问题：为什么"挂起期间要有计数变化"是错的观测模型

`GraphRunner` 是一个线程按相位顺序跑组件。planner 在 `Step()` 里 `sleep(500 ms)` 时：

- 这个线程在 `component->Step()` 里面，`Tick()` 的第二行都执行不到；
- `ticks_`、`deadline_misses_`、`stats_[i].steps` 全都在 `Step()` 返回之后才更新；
- 所以挂起期间**不可能**有计数器增长。F05b 观察到的"无任何计数变化"不是实现缺陷，
  而是"计数器由被卡住的线程写"这一事实的必然结果。

要发现挂起，必须有一个**在挂起前就写好、挂起期间不被覆盖**的信号：时间戳。
外部线程拿 `now - 时间戳` 就能知道"多久没有进展"，这个差值在挂起期间自然会增长。
这是所有看门狗的共同结构（[health.h](../include/keel/health.h) 的 `Watchdog` 也是
`Beat()` 记时间戳、`Check()` 算 `elapsed`）。

因此本实现把 `GraphRunnerStats` 分成两类字段：

| 类别 | 字段 | 写入时机 | 挂起期间 |
|---|---|---|---|
| **心跳**（可见性） | `last_progress_ns`、`stage`、`phase`、`node`、`last_tick_ns`、`running` | 进入拍 / 相位 / 门控等待 / `Step` 之前 | 冻结；`now - last_progress_ns` 增长 |
| **计数**（归因/取证） | `ticks`、`steps`、`overruns`、`max_step_ns`、`max_tick_ns`、`stalled_ticks`、`deadline_misses`、`per_node` | 每拍**完成**时发布 | 不动；返回后追认这次阻塞 |

`health()` 的注释和 [graph.h](../include/keel/graph.h) 的字段注释都按这个分界写。

---

## 3. 设计：心跳写在哪、为什么

### 3.1 四个心跳点

| 时机 | `stage` | 写入的时间戳 | 是否新增 `clock_gettime` |
|---|---|---|---|
| `Run` / `RunTicks` 进入 | `kTick` | 新取一次（每次**调用**一次，不是每拍） | +1 次/调用 |
| 每拍开始 | `kTick` | `tick_start`（`Tick` 本来就要取） | 否 |
| 每个相位入口 | `kTick` | 上一步结束时刻（`started + step_ns`） | 否 |
| 门控等待之前 | `kGate` | 同上 | 否 |
| 每个 `Step` 之前 | `kStep` | `started`（每步本来就要取） | 否 |
| 每拍完成（`Publish`） | `kTick` | `tick_start + tick_ns`（本来就要取结束时间） | 否 |

关键点：**时间戳全部复用 `Tick` 已有的读数**。接入前 `Tick` 每拍已经有
`tick_start`、每步 `started`、结束 `SteadyNs()` 三次调用；接入后只是把这些值多存
到几个 `std::atomic<uint64_t>` 里。没有为了统计多打一次时钟。

### 3.2 为什么相位入口也要更新

只在拍完成时更新 `last_tick_ns` 只能回答"这一拍还没完"，回答不了"卡在哪"。
相位入口 + `Step` 前的 `Heartbeat(stage, phase, node, ...)` 让外部能定位到：

- `stage=kStep, phase=1, node=1`：planner 的 `Step()` 里；
- `stage=kGate, phase=0, node=1`：在等跨进程门控，**不是**组件挂了；
- `stage=kTick, phase=3`：相位 3 的调度/跳拍逻辑里（通常很快）。

`node` 是 `Schedule` 的节点下标（不是 `components` 下标，也不是名字），
和 `Schedule::node_names` 对齐；跨进程节点不在本地调度里，不会出现在 heartbeat 中。

### 3.3 `last_tick_ns` 与 `last_progress_ns` 的分工

- `last_tick_ns`：**最后一拍完成**的时刻。挂起期间冻结，是"这个执行器上次交出一整拍"
  的权威记录。0 表示还没完整跑过一拍。
- `last_progress_ns`：最后一次"进入拍/相位/门控/Step"的时刻。拍内卡住时它比
  `last_tick_ns` 新，所以 `GraphRunnerStats::stalled()` 取两者的较大者：

```cpp
const uint64_t mark = std::max(last_tick_ns, last_progress_ns);
age = now - mark;                    // age > 2×period 且 running -> 挂起
```

- `running` 区分"空闲"和"挂起"：跑完/没开始时 `last_tick_ns` 也会冻结，只看年龄会
  把空闲误判成挂起。`stalled()` 在 `running == false` 时恒为 false。

### 3.4 线程模型

`GraphRunner` 仍是单线程执行器；新增的只是一个**原子发布面**：

- 热路径（`Tick`）只写 plain 的 `stats_`/`ticks_`/`deadline_misses_` 等，和接入前一样；
- 每拍完成时 `Publish()` 把本拍结束的 plain 值拷进 `std::atomic` 槽（每节点 5 个字段）；
- 心跳点直接写 4 个 `std::atomic`（`stage/phase/node/last_progress_ns`），全部 `relaxed`。

`health()` 逐字段原子读，因此运行中可从另一个线程调用；不同字段之间不保证是同一
瞬间的值（与 `Scheduler::stats()` 的约定一致，监控/日志用途足够）。**`stats()` 仍是
"跑完后取"的接口**，不承诺并发安全——这是接入前就有的语义，没有改动。

---

## 4. 超期/停滞判据：为什么是 period，为什么 2×

### 4.1 `Schedule` 里没有每节点预算

`NodeSpec` 只有 `period_ns`，没有 `wcet`/`budget`；`Schedule` 也只保存 `period_ns`。
部署层的 `wcet_us` 在 [executor_plan.h](../include/keel/executor_plan.h) 里映射成
`ScheduleConfig::budget_ns`，那条路只接到多线程 `Scheduler`，**没有**接到
`GraphRunner`（`graph.h` 也还没有接 `Context`/部署层，见 [18 §6](18-graph.md)）。

在这个前提下，`period_ns` 就是唯一诚实的时间约束：它是一个**隐式 deadline**
（implicit deadline）。所以本实现的判据是：

| 事件 | 判据 | 字段 | 与 `Scheduler::Stats` 的关系 |
|---|---|---|---|
| 单步超期 | `step_ns > period_ns`（严格大于） | `per_node.overruns` / 汇总 `overruns` | `Scheduler` 是 `step_ns > period_ns \|\| (budget_ns>0 && step_ns>budget_ns)`；`budget_ns=0` 时两者完全相同 |
| 整拍超期 | `tick_ns > base_period_ns` | `deadline_misses` | `Scheduler` 没有"整拍"概念（每组件独立线程） |
| 整拍停滞 | `tick_ns > 2 × base_period_ns` | `stalled_ticks` | 同上，单线程执行器特有 |
| 门控未就绪 | `GateWaitFn` 返回 false | `gate_misses` | 无 |

**为什么没有用 budget**：如果给 `GraphRunner` 单独加一个 `SetBudget(name, ns)`，
就会出现两个预算来源（部署层声明 vs 运行期设置），而 `Schedule` 仍然不知道自己
有没有预算，`Describe()`、部署校验、`keel-cli` 也看不到它。正确做法是等
`NodeSpec`/`Schedule` 正式加 `budget_ns` 并从部署层映射下来；在那之前把
`period` 当 deadline，至少不会假装有一个不存在的 WCET。`period` 判据也有物理意义：
单步超过自己的周期，下一次触发必然已经被推后，这已经是"超期"。

### 4.2 为什么 `stalled_ticks` 用 2× 而不是 1×

1. **`Run()` 本身就允许落后一拍**：`Run` 的追帧策略是"落后超过一拍才重置
   `next_ns`"（[18 §2.3](18-graph.md)）。也就是说设计上承认 `now - next_ns` 可以
   落在 `(0, period]` 之间，1× 阈值会把这段正常区间算成异常。
2. **正常抖动会让单拍略超 period**：一次调度延迟、页错误、CPU 频率切换都可能让
   1 ms 的拍跑成 1.2 ms。1× 阈值下每个偶发抖动都变成"停滞"，`stalled_ticks` 会退化
   成 `deadline_misses` 的复制品，失去严重度分级的意义。
3. **2× 意味着丢掉整整一拍**：`tick_ns > 2 × period` 时，本拍的截止时刻早过了一整个
   周期，下一次触发不可能按原节拍发生——这才是"停滞"。
4. **两个阈值各自有用途**：`deadline_misses`（1×）回答"有多少拍没赶上"，
   `stalled_ticks`（2×）回答"有多少拍彻底失去了节拍"。前者是压力指标，后者是故障指标。

实现上阈值判断写成减法，避免 `2 × period` 溢出：

```cpp
if (tick_ns > period && tick_ns - period > period) ++stalled_ticks_;
```

`GraphRunnerStats::stalled(now, period)` 同理：`age > period && age - period > period`，
严格大于 2×（恰好 2× 不算，给边界留一个明确的定义）。

### 4.3 挂起与门控等待要分开

门控等待（跨进程 `after` 降级成 `kChannelGate`）可以合法地阻塞很久——对端就是没出
数据。它和组件挂起在"心跳不推进"上完全一样，但处置不同。因此 `stage=kGate` 是
独立的：外部看到 `age > 2×period` 时先看 `stage`，`kStep` 才归因到组件，`kGate`
归因到链路。测试 `TestGateStageVisible` 固定了这一点（15 ms 等待：等待中 `stage=gate`、
`deadline_misses=1`；本次运行 `stalled_ticks=0`——是否跨过 2×period 取决于机器抖动，
所以测试只断言 `stage` 与整拍 >14 ms，不把 `stalled_ticks` 钉死）。

---

## 5. API 与 `Scheduler::Stats` 对齐

```cpp
struct GraphRunnerStats {
    using PerNode = GraphNodeStats;  // 与 stats() 同一类型

    // 与 Scheduler::Stats 同名同义
    uint64_t steps, overruns, max_step_ns, total_step_ns;
    double mean_us() const;  double max_us() const;

    // 单线程执行器特有：整拍视角
    uint64_t ticks, deadline_misses, stalled_ticks;
    uint64_t max_tick_ns;
    uint64_t last_tick_ns, last_progress_ns;
    uint64_t phase, node;
    GraphRunnerStage stage;      // kIdle / kTick / kGate / kStep
    bool running;
    std::vector<PerNode> per_node;

    uint64_t tick_age_ns(uint64_t now_ns) const;
    uint64_t progress_age_ns(uint64_t now_ns) const;
    bool stalled(uint64_t now_ns, uint64_t period_ns) const;
};

class GraphRunner {
public:
    GraphRunnerStats health() const;          // 运行中可调（逐字段原子读）
    void SetStatsEnabled(bool enabled);       // 默认 true；关掉只保留 stats()
    bool stats_enabled() const;
};
```

- `steps` / `overruns` / `max_step_ns` / `total_step_ns` / `mean_us()` / `max_us()` 与
  `Scheduler::Stats` **完全同名同义**，上层工具可以写一个模板同时处理两者。
  `max_late_ns` / `core_actual` / `priority_applied` 是线程调度概念，`GraphRunner`
  没有（它没有独立线程），不伪造。
- `per_node` 的顺序与 `components` 一致（本地节点下标升序），每项的 `name` 来自
  `Schedule::node_names`。
- `SetStatsEnabled(false)` 是热路径的明确取舍：每节点统计（`stats()`）照旧，但
  tick 级字段不再发布，外部也就看不到挂起。**只能在 `Run` 之前设置**。

---

## 6. 开销实测

### 6.1 方法

`graph_runner_health_test` 的 `TestOverhead`：同一个 1 节点、10 ms 周期的无操作图，
两个 `GraphRunner` 分别开/关健康统计，各跑 5 轮 × 1 万拍，取每轮最小值再折算成
ns/拍。交替顺序（偶数轮先开、奇数轮先关）抵消机器漂移。

### 6.2 数字（x86-64，16 核，GCC 13.3，Release）

```text
统计开: 113.1 ns/拍，统计关: 110.0 ns/拍，新增: +3.1 ns/拍（+2.79%）
统计开: 114.2 ns/拍，统计关: 110.5 ns/拍，新增: +3.6 ns/拍（+3.29%）
统计开: 129.3 ns/拍，统计关: 133.2 ns/拍，新增: -2.2 ns/拍（-1.68%）
统计开: 129.3 ns/拍，统计关: 124.6 ns/拍，新增: +4.7 ns/拍（+3.78%）
```

- 中位 **≈ +3 ns/拍**，取样区间 −2.2 ~ +4.7 ns/拍；负值说明差值已经低于噪声。
- 底噪来自接入前就存在的每步 4 次 `clock_gettime`（约 110 ns/拍）。本功能
  **没有增加任何一次时钟调用**，新增的只有：
  - 每拍 1 次 `Publish()`：每节点 5 个 relaxed store + 约 14 个整拍字段；
  - 每个相位/每个 `Step` 边界 4 个 relaxed store。
- 因此开销随节点数线性（每节点 5 个 store），与拍数线性；1 节点图是下限。
  对 1 kHz、10 个节点的图，量级是每拍几十 ns、CPU 占比 < 0.01%。

### 6.3 为什么不用 `clock_gettime(CLOCK_MONOTONIC_RAW)` 之类

`Tick` 已经为了避免漂移取了起点/终点；再为心跳多取一次只会把"统计成本"变成
"每次进相位一次系统调用"。本设计的原则是：**统计只能消费已有读数，不能改变
被观测路径的时间结构**。

---

## 7. F05b：现在能定位到什么程度

### 7.1 实测输出

`fault_matrix_test --only F05b`（10 ms 周期，planner 在 `Step()` 里 sleep 500 ms）：

```text
[F05b] 同一挂起放进单线程 GraphRunner：全链停摆、外部心跳检出与返回后追认
  单拍阻塞: 500.190 ms；外部在 20.337 ms 检出（阈值 2×period=20 ms），
  位置 stage=step phase=1 node=1
  返回后追认: overruns+1 max_step=500.188 ms max_tick=500.189 ms
  stalled_ticks+1 deadline_misses+1
  相位推进: sensor +1, planner +1（整条链被这一个组件卡住）

F05b  GraphRunner 单线程挂起  20.337  health() 心跳冻结 >2×period；外部定位
       stage=step phase=1 node=1（planner）；返回后 max_step_ns/max_tick_ns 记下阻塞，
       overruns/stalled_ticks 追认
```

检测延迟 = 20 ms（2×period）+ 1 ms 轮询粒度，逐次取样在 20.1–21.0 ms 之间。

`graph_runner_health_test` 的 `TestHangDetection`（300 ms 挂起）给出同一结论：
外部 **≈20.3 ms** 检出，`max_step_ns=300.1 ms`、`max_tick_ns=300.1 ms`、
`overruns=1`、`stalled_ticks=1`、`per_node[planner].overruns=1`、
`per_node[sensor].overruns=0`。

### 7.2 能回答 / 不能回答

| 问题 | 依据 | 精度 |
|---|---|---|
| 现在还在停吗 | `running && stalled(now, period)` | 2×period + 读快照的间隔 |
| 停了多久 | 挂起中：`now - last_progress_ns`；返回后：`max_step_ns` / `max_tick_ns` | 纳秒 |
| 停在哪 | `stage` + `phase` + `node`（`kStep`=组件，`kGate`=门控） | 单个组件 |
| 哪个组件 | `per_node[i].overruns` / `max_step_ns`（返回后可归因） | 单节点 |
| 挂起前跑了多少 | `ticks` / `steps` / `per_node` | 拍/步 |
| **不能**：打断挂起、跳过组件、重启进程、降级 | 本文件只观测；动作属于 `Watchdog` → `Supervisor` → launch | — |

注意"detect ≈20.3 ms"是**外部监控线程**的检测延迟，不是 `GraphRunner` 自己报警的
延迟：单线程执行器在挂起时无法执行任何代码，这一点没有改变，也不应该假装改变。

---

## 8. `GraphRunner` 该不该接 `Watchdog`？

**结论：不接进 `GraphRunner` 内部，但应作为 `Watchdog` 的心跳源。**

理由：

1. `Watchdog` 的 `Beat()` 必须由被监控线程调用，`Check()` 必须由**另一个**线程调用
   （[health.h](../include/keel/health.h) 的线程模型明确写了 `Check()` 不支持并发）。
   `GraphRunner` 只有一条线程：在 `Tick()` 里 `Beat()`、也在 `Tick()` 里 `Check()`，
   挂起时两者都执行不到，等于没有看门狗。
2. 超时策略（1× 还是 2×、连续几次升 `kFatal`、升到 `kFatal` 后做什么）是**应用**
   的决策，不是执行器的。`GraphRunner` 不该替应用选择 `fatal_after=3` 还是 `safe_stop`。
3. `Watchdog` 的 `timeout_ns` 是构造参数，而 `GraphRunner` 的 `period` 是图属性；
   把两者绑死会让同一份图在不同部署 profile 下无法调整监控窗口。

推荐接线（独立监控线程，约 15 行）：

```cpp
// 监控线程：独立于 GraphRunner 的线程。
keel::Watchdog dog({"graph"}, /*timeout_ns=*/2 * runner.base_period_ns(),
                   /*fatal_after=*/3);
uint64_t seen_ticks = 0;
for (;;) {
    const keel::GraphRunnerStats h = runner.health();
    if (h.ticks != seen_ticks) {          // 有新进展 -> 喂心跳
        seen_ticks = h.ticks;
        dog.Beat(0);
    }
    dog.Check();                          // 没进展就累计 missed_windows
    if (dog.state(0) == keel::HealthState::kFatal) {
        // 交给 Supervisor：safe_stop / 切换备用源 / 上报事件
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
}
```

如果只需要"是否挂起"而不需要降级链，直接用
`runner.health().stalled(NowNs(), runner.base_period_ns())` 即可；`Watchdog` 是在它
之上加"连续窗口/状态机/回调"的那一层。两者判据都是 2×period，不会出现两套阈值。

---

## 9. 限制（明确记录）

1. **挂起不可自愈**：`GraphRunner` 仍然无法打断 `Step()`。检测到之后能做什么
   （杀线程、切备用、进程重启）不在本文件；Linux 上杀线程本身也不安全，通常只能
   由 launch 层重启进程。
2. **`health()` 的每节点字段在拍完成时发布**：挂起中的那一拍，`per_node` 还停留在
   上一拍；挂起时长看 `last_progress_ns`/`max_step_ns`，不要看 `per_node.steps`。
3. **`Step()` 返回 false 的"半拍"不发布**：`ticks_` 不递增，`health()` 的最后一次
   发布停在上一整拍。此时以同线程的 `stats()` 为准（这是既有语义，见 [18 §7](18-graph.md)）。
4. **门控长等待也会让年龄超阈值**：`stage=kGate` 用于区分；要不要把"等对端"算作
   故障由应用决定。
5. **`SetStatsEnabled(false)` 之后没有外部可见性**：这是给热路径的逃生门，不是默认。
6. **`keel-cli top` 的接线仍未做**：字段已经和 `Scheduler::Stats` 对齐，但
   `graph.h` 还没有被 CLI/`Context` 消费（[18 §6](18-graph.md) 的既有缺口）。
7. **`deadline_misses` 的语义没有改**：仍是"整拍 > 1×period"，F05b 原有断言不受
   影响；`stalled_ticks` 是新增的严重度分级，不是替代。

---

## 10. 怎么复跑

```bash
# 只构建并跑本功能的测试（127 项检查，约 0.35 s）
bash scripts/build_linux.sh --build --target graph_runner_health_test
./build/linux/graph_runner_health_test

# 既有 graph_test 的 352 项不受影响
./build/linux/graph_test

# F05b 单条（约 0.5 s；--quick 把挂起缩到 400 ms）
./build/linux/fault_matrix_test --only F05b
```

同一份测试在 ASan+UBSan（`-fno-sanitize-recover=all`）与 TSan 下都是 127 项全过；
本机 TSan 需要 `setarch x86_64 -R` 关闭 ASLR（内核 `mmap_rnd_bits` 与 TSan 的已知冲突），
F05b 在 TSan 下 25 项全过。全量故障矩阵为 `20431 checks / 0 failures`。

测试用例与判据的对应关系：

| 用例 | 覆盖 |
|---|---|
| `TestSteadyState` | 1 s 周期 1000 拍：`ticks=1000`、`overruns=0`、`stalled_ticks=0`、`deadline_misses=0` |
| `TestHangDetection` | 300 ms 挂起：外部线程按 2×period 检出、定位 `stage/phase/node`、返回后计数追认 |
| `TestPerNodeStats` | 1 ms / 3 ms 两个节点：步数、`max_step_ns`、`total_step_ns`、汇总一致性 |
| `TestOverhead` | 1 万拍开/关统计的 ns/拍 |
| `TestGateStageVisible` | 门控等待中 `stage=gate`；15 ms 等待下 `deadline_misses=1`（`stalled_ticks` 不作为硬判据） |
| `TestStatsDisabled` | 关闭后 `stats()` 照旧、`health()` 停更 |
| `TestEarlyStopHealth` | `Step()` 返回 false：`running` 收尾、半拍不发布 |
| `TestStalledThreshold` | 2× 边界（恰好 2× 不算）、`running=false` 不算、0 时间戳不算 |
