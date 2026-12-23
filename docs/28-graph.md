# 28 · 组件依赖图与相位调度

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。
> 说明：`graph_test` 随全量 ctest 在 x86-64 通过；用例数以 `bash scripts/build_linux.sh` 的 ctest 汇总行为准。

> 代码：[include/keel/graph.h](../include/keel/graph.h)（header-only）；
> 测试：[tests/graph_test.cc](../tests/graph_test.cc)；构建目标：`graph_test`。
> 设计稿没有这一层，它是实现新增（[02 §15 N-23](02-api.md) / [25 §4 N-23](25-api-drift.md)）。

---

## 1. 问题：两个执行器都不知道"谁先谁后"

| 执行器 | 顺序从哪来 | 缺什么 |
|---|---|---|
| `executor.h::Executor` | 组件注册（`Add`）顺序 | 注册顺序是人的写法，不是图的约束；写反了没有任何检查 |
| `scheduler.h::Scheduler` | 一个组件一条线程、各自固定节拍 | 线程之间没有"上游先完成"的保证；靠周期对齐与运气 |

`graph.h` 补的正是这一层：用 `NodeSpec.after` 声明依赖，`BuildSchedule` 在加载期算出**相位**
（同一相位可并行、跨相位必须串行），`GraphRunner` 在单线程里按相位顺序驱动组件。

它**不**替代 `Scheduler`：`Scheduler` 换并行度，`GraphRunner` 换顺序保证。两者驱动同一个
`Component::Step()` 接口，可以在不改组件代码的前提下切换，但语义不同（§6）。

---

## 2. API

### 2.1 声明

```cpp
enum class CrossProcessMode { kReject = 0, kChannelGate = 1 };

struct NodeSpec {
    const char* name = nullptr;       // 非空且在整张图内唯一
    uint64_t period_ns = 0;           // 必须 > 0
    std::vector<const char*> after;   // 必须在本次触发之前完成的节点名（边 after -> 本节点）
    std::vector<const char*> inputs;  // 只用于跨进程门控选通道，不产生排序边
    std::vector<const char*> outputs; // 同上
    std::vector<ServiceCallSpec> calls;  // 同步调用的服务（边 server -> 本节点，见 §3.4）
    const char* process = nullptr;    // nullptr/"" 表示跟随 GraphOptions::process
};

struct ServiceCallSpec {
    const char* service = nullptr;    // 服务名，仅诊断；空时用 server 名字代替
    const char* server = nullptr;     // 提供服务端的节点名（必须在本图里）
    uint64_t timeout_ns = 0;          // 调用方阻塞上限；0 = 未声明（不做静态检查）
};

struct ServiceRoute {                 // 部署层 ServiceSpec 的纯数据副本
    const char* service = nullptr;
    const char* server = nullptr;
    std::vector<const char*> clients;
    uint64_t timeout_ns = 0;
};

struct GraphOptions {
    const char* process = nullptr;    // nullptr = 不分进程（所有节点本地）
    CrossProcessMode cross_process = CrossProcessMode::kReject;
};

bool BindServiceCalls(std::vector<NodeSpec>& nodes,
                      const std::vector<ServiceRoute>& routes,
                      std::string* error = nullptr);   // "服务 -> clients" 展开成 calls
```

`inputs`/`outputs` **不建边**：两个节点共享通道但没写 `after` 是合法的（跨帧反馈就是这样
表达的），调度器不会替调用方猜一条边。

`calls` **建边且更强**：`ctx.Call()` 在调用方的 `Step` 里同步阻塞，所以
`client --service--> server` 是一条"服务端必须先完成本拍"的依赖（入图方向
`server -> client`）。规则见 §3.4。

### 2.2 构建结果

```cpp
struct Schedule {
    struct Phase { std::vector<size_t> nodes; };  // 节点下标，升序
    std::vector<Phase> phases;        // 相位之间的顺序是硬约束
    std::vector<size_t> depth;        // 节点下标 -> 相位号；跨进程节点 = kUnscheduledNode
    std::vector<uint64_t> period_ns;  // 按输入下标对齐
    std::vector<std::string> node_names;
    std::vector<size_t> order;        // 展平的拓扑序（phases 依次拼接）
    std::vector<Gate> gates;          // 只有 kChannelGate 模式才非空
    struct ServiceEdge { size_t client; size_t server; };
    std::vector<ServiceEdge> service_edges;  // 同步服务边（只含本地边）
    uint64_t base_period_ns = 0;      // 本地节点周期的 gcd（不是最小值）
    size_t local_count() const;       // order.size()
    size_t size() const;              // depth.size()（含跨进程节点）
    std::string Describe() const;     // 诊断文本；测试与 CLI 按它断言/打印
    bool Runnable(std::string* error = nullptr) const;  // 执行器硬约束（见 §3.2）
};

std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes,
                                     const GraphOptions& options,
                                     std::string* error = nullptr);
std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes,
                                     std::string* error = nullptr);  // 单进程快捷入口
```

`base_period_ns` 取**所有本地节点周期的最大公约数（gcd）**，不是最小周期：2 ms 与 3 ms
互不依赖时，最小周期 2 ms 不能整除 3 ms，执行器必然拒绝；gcd = 1 ms，两者都整除。gcd 是
能同时表达全部本地周期的最大拍长，`BuildSchedule` 成功因此蕴含"执行器能按基准拍推进"。
跨进程节点不消费基准拍（门控是事件驱动的），不参与 gcd。

`Schedule::Runnable()` 把执行器的硬约束收在一处：调度非空、`base_period_ns > 0`、
`period_ns` / `node_names` / `depth` 长度一致、`phases` 恰好是本地节点的一个划分且
`depth == 相位号`、`order == phases` 依次拼接、每个本地节点周期是 base 的整数倍、门控
`consumer` 是本地下标。失败时错误码与 `GraphRunner::Create` 相同（`E_GRAPH_EMPTY` /
`E_GRAPH_INVALID_PERIOD` / `E_GRAPH_RUNNER_PERIOD` / `E_GRAPH_SCHEDULE_INCONSISTENT`）。
`Create` 先调用它，再检查组件数、空指针与等待函数——同一约束不再有"两套判定"。

### 2.3 运行

```cpp
struct GraphNodeStats {
    std::string name;
    uint64_t steps, overruns;      // overruns: 单步耗时 > 该节点自己的 period_ns
    uint64_t gate_misses;          // 门控没等到新数据，本拍跳过
    uint64_t max_step_ns, total_step_ns;
};

// 整拍 + 每节点健康快照；外部监控线程用它在运行中检测挂起（docs/64）。
struct GraphRunnerStats {
    using PerNode = GraphNodeStats;
    uint64_t ticks, deadline_misses, stalled_ticks;
    uint64_t steps, overruns, max_step_ns, max_tick_ns;
    uint64_t last_tick_ns, last_progress_ns;   // 最后完成 / 最后心跳（steady_clock）
    uint64_t phase, node;                      // 心跳所在相位 / 节点下标
    GraphRunnerStage stage;                    // kIdle / kTick / kGate / kStep
    bool running;
    std::vector<PerNode> per_node;
    bool stalled(uint64_t now_ns, uint64_t period_ns) const;
};

using GateWaitFn = std::function<bool(const Gate& gate, uint64_t deadline_ns)>;

class GraphRunner {
public:
    static std::optional<GraphRunner> Create(const Schedule&, std::vector<Component*>,
                                             std::string* error = nullptr);
    static std::optional<GraphRunner> Create(const Schedule&, std::vector<Component*>,
                                             GateWaitFn, std::string* error = nullptr);
    bool Run(std::chrono::milliseconds duration);
    bool RunTicks(uint64_t ticks);   // 只跑逻辑拍，不做节拍等待
    uint64_t ticks() const;
    uint64_t deadline_misses() const;
    const std::vector<GraphNodeStats>& stats() const;
    GraphRunnerStats health() const;      // 运行中可从另一个线程调用
    void SetStatsEnabled(bool enabled);   // 默认 true；关掉只保留 stats()
    void PrintStats(std::FILE* out = stdout) const;
};
```

`Run()` 按**绝对**截止时刻推进基准拍：跑完一拍后睡到 `start + n * base_period_ns`；若落后
超过一拍，`next_ns` 直接重置到当前时刻（**不追帧**）；整拍耗时超过 `base_period_ns` 时
`deadline_misses` 加一。
任一组件 `Step()` 返回 `false`，`Run`/`RunTicks` 立刻返回 `false`。

`health()` 是给**外部监控线程**的接口：挂起期间 `last_tick_ns` / `last_progress_ns`
冻结，`now - last_progress_ns > 2 × base_period_ns` 且 `running` 即判定挂起；
`stage`/`phase`/`node` 指出卡在哪个组件的 `Step`（`kStep`）还是门控等待（`kGate`）。
返回后 `max_step_ns` / `max_tick_ns` 记下这次阻塞的时长，`overruns` / `stalled_ticks`
给出归因与严重度。判据、开销与 F05b 证据见 [64](64-runner-health.md)。

---

## 3. 三条规则

### 3.1 相位 = 最长路径深度

Kahn 分层得到的层号恰好是"1 + 前驱最大层号"，也就是关键路径下界：任何满足"每条边跨相位"
的划分都至少需要这么多层。因此相位数量已经最少，不可能再少。

- 同一相位内的节点互不依赖，**可以**并行（当前 `GraphRunner` 仍串行，§6）；
- 跨相位必须串行；
- 相位内节点按声明下标升序执行，保证同一张图每次算出的调度**逐字段相同**。

### 3.2 依赖要求周期成整数倍（harmonic）

100 Hz 依赖 50 Hz 允许：20 ms 是 10 ms 的整数倍，共享 epoch 下触发点重合，相位顺序能保证
"上游先完成"。100 Hz 依赖 30 Hz **拒绝**：33.333 ms 与 10 ms 不成整数倍，触发点相对漂移，
最坏情况下上游触发点和下游触发点任意接近，"上游先完成"退化成"没有保证"。

实现没有选择"自动对齐到最慢"——那会把用户声明的 100 Hz 静默改成 30 Hz，对控制环是功能性
变更而不是优化。

基准拍取**所有本地节点周期的 gcd**，不是"最快节点的周期"。反例：2 ms 与 3 ms 两个互不
依赖的节点。旧实现取最小值 2 ms，`BuildSchedule` 构建成功，但 `GraphRunner::Create` 按
`period % base` 检查时必然报 `E_GRAPH_RUNNER_PERIOD`——"能构建但不能执行"。gcd = 1 ms，
两个周期都整除基准拍，构建成功即可执行。这是构建期必须成立的不变式，不是运行期补救。

边级别的 harmonic 规则独立且更强：6 ms 依赖 10 ms 时 gcd = 2 ms，两个周期都能被基准拍
表达，但 10 ms 不是 6 ms 的整数倍，触发点仍会相对漂移，所以照样拒绝。也就是说：
"周期是 base 的整数倍"解决执行器能不能跑，"每条边两端成整数倍"解决相位顺序有没有保证。

### 3.3 跨进程依赖默认拒绝

本地拓扑序只包含本进程的节点，远端节点什么时候完成本地看不见，排出来的相位只是"本进程内
有效"的半张图。两种处置：

| 模式 | 行为 |
|---|---|
| `kReject`（默认） | 出现跨进程边就返回 `E_GRAPH_CROSS_PROCESS` |
| `kChannelGate` | 该边不参与本地相位排序，记进 `Schedule::gates`；运行期由 `GateWaitFn` 在 `Step` 前挡一下 |

跨进程 `after` 的名字**也校验存在**：远端节点的依赖不参与本地相位排序，但拼错一个名字等于
那条依赖静默消失，所以 `BuildSchedule` 对所有节点（含远端）都检查 `after` 是否指向同一张
节点表里的名字，拼错返回 `E_GRAPH_UNKNOWN_DEP`。每条边按 **consumer 所在进程**归属：本进程
只为自己的消费者建门控；远端消费者的跨进程边由远端进程自己处理，本进程只校验名字。
同一个跨进程 `after` 写多遍按 `(consumer, producer)` 去重，只生成一个门控——重复门控会让
等待函数被多调一次，第二帧"没等到"就白扣一次 `gate_misses`。

`GateWaitFn` 返回 `true` 表示可以跑（等到了新数据，或明确选择用上一帧），`false` 表示本拍
不跑并计入 `gate_misses`。等待函数本身不在 `graph.h` 里——它要用 `Subscriber`/`pal::Notifier`，
属于数据面；`graph.h` 只留钩子，这也是"机制不替应用做策略"的边界。

### 3.4 服务调用：同步依赖，规则比通道边更严

`ctx.Call()`（[27 §2.5](27-context.md#25-服务调用ctxcall2026-12-16)）在**调用方的 `Step` 里
阻塞**到服务端应答。因此 `client --service--> server` 是一条依赖边，入图方向是
**`server -> client`**（服务端必须先完成本拍的 `Step`）。把它挡在图外就等于：

> A 调 B 的服务、B 又通过通道依赖 A —— 真实存在同拍环，而 `E_CYCLE` 说"没问题"。

这条边带来的三条规则（`BuildSchedule` 全部静态判，违反即拒绝）：

| 规则 | 判据 | 错误码 | 为什么比 `after` 更严 |
|---|---|---|---|
| 相位 | `depth[server] < depth[client]` | `E_GRAPH_CYCLE`（同相位不满足跨相位假设，Kahn 分层天然不会给出同深度） | 同相位的先后只是"声明下标恰好在前"的巧合，重排一次就静默反转，而 `Call()` 会一直等到超时 |
| 节拍 | `client_period % server_period == 0`（服务端**不慢于**调用方） | `E_GRAPH_SERVICE_PERIOD` | 通道边允许上游更慢（下游读上一帧）；服务调用不允许——服务端没跑的那一拍，调用只能等它下一拍，阻塞时间变成整个服务端周期 |
| 阻塞上限 | `timeout_ns == 0 或 timeout_ns < client_period` | `E_GRAPH_SERVICE_TIMEOUT` | 一次超时就把整拍吃掉，后面所有相位顺延；"等更久"说明这次调用不该在这个拍里同步做 |

**相位顺序能给什么、不能给什么**（这一节最重要的边界）：

- 能给的：服务端**本拍的状态更新**发生在调用之前。`ctx.Call()` 的响应里带着服务端
  handler 算出来的东西，而 handler 读到的是服务端组件刚更新的状态——那正是相位顺序
  保证的。
- 不能给的：**"同一拍内拿到响应"**。单线程 `GraphRunner` 里调用方阻塞时服务端不可能被
  调度，响应只能来自 tick **之外**的线程：`service.h` 的 `Poll()` 由应用或
  `runtime.h` 的 poll 线程（每进程一条，100 µs 轮询间隔）驱动。也就是说，服务调用的
  延迟由**服务线程的轮询周期**决定，而不是由相位差决定——相位只决定"读到的状态是哪一拍的"。
- 由此推论：`GraphRunner`（单线程、没有 poll 线程）里做同进程同步服务调用**必然超时**。
  要么给它配一条服务线程，要么别在这个执行器里调服务。这也是"服务调用该不该进实时
  数据面"这个问题的答案的一半，见 §7 第 9 条。

**跨进程服务边一律拒绝**（两种 `CrossProcessMode` 都一样，`E_GRAPH_CROSS_PROCESS`）：
本地相位排不到远端节点，而门控（`kChannelGate`）等的是"某条通道有一帧新数据"，不是
"这次调用的答复"——放行等于宣称一条本进程根本保证不了的顺序。跨进程的请求/响应请写成
异步通道对（本拍发、下一拍读）。

**跨进程环：两层分工**（"跨进程环检不出"这句话只在单进程那一层成立）：

| 层 | 看得见什么 | 跨进程服务调用 | 跨进程环（`after` / 通道边） |
|---|---|---|---|
| `BuildSchedule`（单进程） | 本进程子图 | 直接拒绝（`E_GRAPH_CROSS_PROCESS`，两种模式都拒绝） | **看不见**（§7 第 2 条）；`kChannelGate` 只把本地这一端记成门控 |
| `deploy::Validate`（整图） | 所有进程的组件 | 照样入图，参与环检测 | 通道边与服务边放同一张图，环跨进程也报 `E_CYCLE` |

也就是说："A 在 process1 调 B@process2 的服务"在**单进程加载**时就被拒绝，不存在"先放行、
等环检测"；而"跨进程服务边构成的环"在 `deploy::Validate` 这一层**会**报——关键在夹具：
通道边必须真的与 `server -> client` 反向。`tests/service_graph_test.cc` 的
`TestValidateCrossProcessCycle` 初版把发布/订阅写反（A 订阅、B 发布），两条边同向，
图里根本没有环，才表现成"跨进程环检不出"。

**没有静默降级**：`calls` 里的 `server` 拼错是 `E_GRAPH_UNKNOWN_DEP`（和 `after` 同一张
名字表、同一个错误码）；两条服务指向同一个服务端只折成一条边和一条
`Schedule::service_edges` 记录；`Describe()` 会把服务边逐条打印出来。

---

## 4. 加载期错误（稳定错误码）

`BuildSchedule` 的 `error` 第一段是稳定错误码，测试与文档按它断言，不随文案变化。检查顺序：
字段 → 引用 → 环 → 周期；**返回第一个错误、不做聚合**（图错误经常互相掩盖：引用错了连边都
不存在，谈周期没有意义）。

| 错误码 | 触发条件 |
|---|---|
| `E_GRAPH_INVALID_NODE` | `name` 为空（`NodeSpec{}` 这类空结构） |
| `E_GRAPH_DUPLICATE_NODE` | 节点名重复 |
| `E_GRAPH_INVALID_PERIOD` | `period_ns == 0` |
| `E_GRAPH_UNKNOWN_DEP` | `after` 引用了不存在的节点（本地与跨进程节点都校验） |
| `E_GRAPH_CYCLE` | 有环（含自环）；错误串给出环路径与节点数 |
| `E_GRAPH_PERIOD_NOT_HARMONIC` | 依赖两端周期不是整数倍（边级别，比"是 base 整数倍"更强） |
| `E_GRAPH_CROSS_PROCESS` | `kReject` 模式下的跨进程 `after`；或任意模式下的跨进程服务调用（`Call()` 阻塞，本地相位排不到远端） |
| `E_GRAPH_CROSS_PROCESS_NO_CHANNEL` | `kChannelGate` 模式下找不到可用来门控的通道（`consumer.inputs ∩ producer.outputs`） |
| `E_GRAPH_NO_LOCAL_NODE` | 当前进程一个本地节点都没有 |
| `E_GRAPH_SERVICE_PERIOD` | 服务端比调用方慢（`client_period % server_period != 0`）：那一拍调用必然等下一拍 |
| `E_GRAPH_SERVICE_TIMEOUT` | 显式 `timeout_ns >= client_period`：一次超时吃掉整拍 |

`Schedule::Runnable()` 与 `GraphRunner::Create` 共用执行器约束的错误码（`Create` 先调用
`Runnable()`，再检查调用方参数）：

| 错误码 | 触发条件 |
|---|---|
| `E_GRAPH_EMPTY` | 调度没有可执行节点（空图可构建，但不可执行） |
| `E_GRAPH_INVALID_PERIOD` | `Schedule::base_period_ns == 0` |
| `E_GRAPH_RUNNER_PERIOD` | 本地节点周期不是 `base_period_ns` 的整数倍（`BuildSchedule` 取 gcd 后不会出现，只剩手搓/反序列化的 `Schedule`） |
| `E_GRAPH_SCHEDULE_INCONSISTENT` | 手搓 `Schedule` 的 `depth` / `phases` / `order` / 门控 `consumer` 不自洽 |
| （同上） | 手搓 `Schedule` 的 `service_edges` 指向非本地节点，或 `depth[server] >= depth[client]` |

`GraphRunner::Create` 另有运行期参数错误：

| 错误码 | 触发条件 |
|---|---|
| `E_GRAPH_COMPONENT_COUNT` | 组件数与 `local_count()` 不一致 |
| `E_GRAPH_NULL_COMPONENT` | 组件指针为空 |
| `E_GRAPH_GATE_NO_WAITER` | 有门控却没提供 `GateWaitFn`（拒绝静默降级） |

`BuildSchedule` 末尾也会调用 `Runnable()`：有本地节点却构造出自相矛盾的调度会直接返回
错误（正常输入不会触发，这是"构建成功 ⇒ 可执行"的兜底断言）。

---

## 5. 测试覆盖（`tests/graph_test.cc`）

22 组用例，全部走公开 API：

| 组 | 用例 | 钉住什么 |
|---|---|---|
| 拓扑 | 线性链 / 倒序声明 / 菱形 | 深度、`order`、相位内升序；声明顺序不改变深度 |
| 环 | 三节点环 / 带孤立节点 / 两节点环 / 自环 | `E_GRAPH_CYCLE` + 环路径与节点数 |
| 坏输入 | 空名 / 重名 / 周期 0 / 未知依赖 / 重复 `after` | 各错误码与"重复 after 是幂等的" |
| 周期 | 100 Hz 依赖 50 Hz / 100 Hz 依赖 30 Hz / 相同周期 / 更快依赖 / 2 ms + 3 ms 互不依赖 | harmonic 接受与拒绝；`base_period_ns` 取 gcd，构建成功且可执行 |
| 跨进程 | 默认拒绝 / gate 选通道 / 无通道 / 远端 `after` 拼错 / 重复跨进程 `after` / 只有远端节点 / 单进程等价 | `kReject`、`kChannelGate`、名字校验、门控去重、`E_GRAPH_*` 与 `depth = kUnscheduledNode` |
| 随机 | 100 节点随机 DAG × 20 种子 | 独立检查相位合法性；换声明顺序深度不变；重复构建逐字段相同 |
| 结构 | 独立节点 / 通道不建边 / 空图 / 单节点 / 确定性 / 200 节点深链 | 同相位、`inputs/outputs` 不建边、空图、迭代实现不爆栈 |
| Runner | 相位顺序 / 周期跳拍 / 门控 / 提前停止 / 参数校验 / 墙钟运行 | 跑的顺序、`ticks % every`、`gate_misses`、`Step=false` 停止、`Create` 拒绝、`Run` 的拍数与容差 |

> 随机 DAG 的独立检查器不复用实现的相位算法：它验证相位是本地节点的一个划分、每条依赖边
> 都跨相位且 `order` 里上游在前、`depth` 与相位号一致。这是"测试不是把实现抄一遍"的最低要求。

### 5.1 服务调用进依赖图（`tests/service_graph_test.cc`）

102 项断言，两部分：`graph.h` 的 `NodeSpec::calls` / `Schedule::ServiceEdge`，与
`deploy::Validate` 的整图环检测（作者原稿 94 项；其中"确定性"用例因为把边数写成 2，
整块 4 项边明细断言一直被跳过，修复时一并恢复）。三条容易读反、已经写进用例的约定：

1. **环路径按依赖边方向打印**，起点取环里下标最小的节点。`a 调 b` 的依赖边是
   `b -> a`，所以"a 调 b、b 调 c、c after a"输出 `a -> c -> b -> a`；写成
   `a -> b -> c -> a` 是同一批节点的反向遍历，其中 `a -> b` 这条边并不存在。
2. **两层环检测同一口径**：`deploy::Validate` 的路径方向、服务边标注与"N 个节点"
   与 `graph.h` 的 `E_GRAPH_CYCLE` 对齐，同一张图在两层的诊断可以对照读。
   服务边标注（`--service-->`）是"环里哪一步在同步阻塞"的唯一线索，不能丢。
3. **跨进程分两层**（§3.4）：单进程 `BuildSchedule` 拒绝跨进程服务调用；整图
   `deploy::Validate` 把跨进程服务边也算进环检测。

---

## 6. 与 `Scheduler` / `Context` 的关系

| 维度 | `Scheduler` | `GraphRunner` |
|---|---|---|
| 并行度 | 一个组件一条线程 | 单线程按相位顺序 |
| 顺序保证 | 无（靠周期对齐） | **有**：同一拍内上游相位先跑完 |
| 周期 | 每组件独立节拍 | 基准拍 = 本地周期 gcd；非整数倍由 `Runnable`/`Create` 拒绝 |
| 适合 | 吞吐、松耦合、组件间无硬顺序 | 控制环、逐比特可复现、需要"上游先完成" |
| 抖动来源 | 线程唤醒 + 调度 | 单线程串行（没有唤醒，但相位多则单拍更长） |

`GraphRunner` **不**做相位内并行：`Schedule` 把可并行的集合算出来了，但跨线程的顺序保证要
barriered 线程池，而屏障的唤醒延迟本身就是抖动源。确定性优先，这是刻意的取舍。

与 `Context` 的关系：目前**没有接**。`Context::Build` 只处理部署图的进程/通道绑定，不调用
`BuildSchedule`；`NodeSpec` 与 `GraphSpec` 的组件声明是两套模型。`graph.h` 也还没有接进
`keel-cli`（`keel-cli graph` 画的是部署配置，不是 `NodeSpec` 图）。这一步是下一步工作，不是
已完成的能力。

---

## 7. 已知限制（明确记录）

1. **相位内多线程并行未实现**：`Schedule` 只给出可并行集合，`GraphRunner` 单线程串行。
2. **跨进程环检测未实现（仅在 `graph.h` 这一层）**：只看得到本进程子图，
   `A(本地) → B(远端) → A(本地)` 在本地看不出来，必须由能同时看到两个进程的一方检查。
   远端节点的 `after` 只做名字存在性校验，不参与本地的相位/周期/环检查。
   `deploy::Validate` 就是这一方（它看整张图，跨进程服务边也入图，见 §3.4 的两层分工）；
   这是分层，不是缺口。
3. **门控等待函数本身未提供**：`graph.h` 只定义 `GateWaitFn` 与 `gate_misses` 计数，具体等待
   要用 `Subscriber`/`pal::Notifier` 实现。
4. **没有截止期惩罚/超期策略/运行期拓扑变更**：`overruns` / `deadline_misses` /
   `stalled_ticks` 只计数，不降级、不重启、不重排；挂起可见性（`health()` 心跳）与
   动作（`Watchdog`/`Supervisor`）的分界见 [64](64-runner-health.md)。
5. **与部署层/Context/CLI 未集成**：规则写在 C++ 里，不能随部署文件变化。
6. **`GraphRunner::Run` 不追帧**：落后超过一拍直接重置，避免"越追越晚"；代价是丢拍只体现在
   `ticks` 与 `deadline_misses`，不补跑。
7. **门控失败不向下游传播**：门控没等到新数据只跳过该 consumer 自己，后续相位里的下游节点
   仍会在本拍执行，可能读到上一帧的数据。`after` 保证的是"跑了就一定在前"，不是"这一拍
   一定跑了"；要不要跳下游由应用在 `GateWaitFn` 的返回值里决定。周期跳拍（上游 2 ms、
   下游 1 ms）同理：上游不跑的那一拍，下游照常跑。
8. **`Step() == false` 之后没有"半拍"语义**：`Tick` 立即返回，`ticks_` 不递增，但本拍已经
   跑过的节点不会回滚。调用方重试同一拍会重复执行那些节点；正确用法是把 `false` 当作终止
   信号，不再复用这个 runner。

---

## 8. 复核

```bash
bash scripts/build_linux.sh --target graph_test   # 只构建 graph_test
./build/linux/graph_test                          # 22 组；全部通过时打印 "全部 N 项检查通过"
bash scripts/build_linux.sh --target service_graph_test
./build/linux/service_graph_test                  # 94 项；服务边 / 环 / 跨进程 / 映射
bash scripts/build_linux.sh --target graph_runner_health_test
./build/linux/graph_runner_health_test            # 挂起检测 / 开销 / 阈值（docs/64）
ctest --test-dir build/linux -R '^graph_test$' --output-on-failure
```

完整回归：`bash scripts/build_linux.sh`（x86-64 / GCC 13.3；测试数量以本机 `ctest` 汇总行
为准——本文件只负责把服务调用这一项的判据钉住）。
