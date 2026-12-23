# 01 · 总体架构

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

> 本篇回答「Keel 由哪些部分组成、边界在哪里、为什么这样切」。机制细节见 [03 运行时内核](03-runtime.md)。

---

## 1. 设计约束与前提假设

架构不是凭空设计的，先锁定约束。以下假设**需要评审确认**（若任一不成立，部分决策要改）：

| # | 假设 | 若不成立的影响 |
|---|---|---|
| A1 | 主平台为 Linux + PREEMPT_RT，x86_64 与 aarch64（Orin 级域控） | 若以 QNX 为主，PAL 与内存策略需前置到 M0 |
| A2 | 以**单机多进程**为主，跨机为辅 | 若以多机协作为主，发现与传输权重需反转，Zenoh 式路由应进内核 |
| A3 | 应用以 **C++17** 为主；Rust 用于工具链与 QM 组件；**不提供 Python 运行时** | 若数据侧强依赖 Python，需外部经 MCAP 消费，不能直接订阅 |
| A4 | 传感器聚合带宽 2–5 GB/s（8×GMSL 相机 + 1–2 激光雷达） | 若带宽 < 500 MB/s，可省掉跨进程零拷贝的复杂度 |
| A5 | 控制环 100 Hz – 1 kHz，端到端预算 5–20 ms | 若要求 > 10 kHz，需重新评估用户态可行性（考虑内核旁路） |
| A6 | 认证目标：v1 为 QM + 预留安全机制，M3 起支持 ASIL-B 项目 | 若 M0 就要 ASIL-D 产品认证，整个架构需按认证流程倒推（周期 ×2） |
| A7 | 团队 5–10 人，可用 12 个月做到生产可用 | 若 2–3 人，建议先做「传输 + 组件模型」，砍掉调度器与工具链 |

---

## 2. 分层架构

### 2.1 层次与职责

| 层 | 名称 | 组成 |
|---|---|---|
| **L6** | 工具链 | keelctl · keel-gen · keel-rec / replay · keel-studio · keel-bench · keel-analyze |
| **L5** | 语言绑定 | C++17 原生 API · **C ABI（唯一边界）** · Rust |
| **L4** | 框架服务 | Graph / Deployment · Lifecycle · Param · Health / Supervisor · Recorder · Clock |
| **L3** | 执行 | Executor · Scheduler · WorkQueue · Affinity |
| **L2** | 通信语义 | Channel / QoS · Service · TypeRegistry · Discovery |
| **L1** | 传输 | **核心内**：IntraProc · 自研 SHM · **QUIC** · RDMA（按需）<br>**进程外**：DDS / Zenoh 对端网关（**不是传输**，见 [§12](#12-扩展点)） |
| **L0** | OS 抽象 | 线程·亲和·优先级 · 内存·锁页 · 时钟 · SHM · 通知·信号 |

> 横切：Security（ACL / 加密）· Observability（trace / metric）· Config

### 2.2 每层的「必须」与「禁止」

分层只有在**禁止跨层**时才有意义。逐层明确边界：

| 层 | 必须做 | **禁止做** |
|---|---|---|
| L0 PAL | 封装所有平台差异；提供确定性原语（`NowMonotonic()`、`MlockAll()`、`PinThread()`） | 禁止出现业务概念（"传感器""障碍物"）；禁止依赖 L1 以上任何类型 |
| L1 传输 | 只搬运**字节或类型擦除句柄**；不解释消息语义 | 禁止做 QoS 决策；禁止做类型检查；禁止知道组件是谁 |
| L2 通信语义 | 类型化通道、QoS 契约、类型注册、发现 | 禁止决定"何时调用应用代码"；禁止持有线程 |
| L3 执行 | 线程、调度、亲和、工作队列 | 禁止知道具体组件类型；禁止做序列化 |
| L4 框架服务 | 组件生命周期、图装配、参数、健康、录制 | 禁止绕过 L2 直调传输；禁止内联业务逻辑 |
| L5 绑定 | 语言适配、ABI 稳定、错误码映射 | 禁止复制核心逻辑（必须是薄封装） |
| L6 工具链 | 离线分析、在线调试、可视化 | 禁止成为运行时的**依赖**（运行时不得链接工具链） |

> 最后一条常被违反：很多框架把"可视化"编进了运行时，导致嵌入式镜像膨胀。Keel 的运行时库不得链接任何工具链组件。

### 2.3 依赖方向

- 上层 → 下层：允许（编译期依赖）
- 下层 → 上层：**只能通过注册的接口回调**（运行期依赖注入）
- 例：`L1` 需要通知 `L2`「有新数据」时，调用 `L2` 在初始化时注册的 `DataReadyCallback`，而不是 `#include` L2 的头文件

这是 FFI（免于干扰）论证的基础：**低 ASIL 等级的代码（传输、工具）不得直接读写高 ASIL 等级代码（安全逻辑）的内存**，二者只能通过显式接口交互。

---

### 2.4 语言边界

**为什么是 C++17 而不是 C++20**：

- **车规工具链滞后**：主流车规编译器（Tasking、Green Hills、HighTec 等）对 C++20 的支持普遍不完整，很多只到 C++17 或部分特性。内核必须能在一级工具链上构建
- **ABI 稳定优先**：模块、coroutine 与 ABI 交互在嵌入式工具链上尚不成熟
- **C++17 已足够**：`if constexpr`、`optional`、`string_view`、`pmr`、结构化绑定、`[[nodiscard]]` 均已可用；真正缺的只有 concepts 与 `std::span`，两者都有低成本替代（`static_assert` + 自研 `Span<T>`）

| 层 | 语言 | 理由 |
|---|---|---|
| L0–L4（内核） | **C++17** | 必须能在车规编译器上构建；WCET 可分析 |
| L5 绑定 | C++17 原生 + **C ABI** | C ABI 是唯一跨语言边界，不随编译器 ABI 变化 |
| 组件（QM 域） | C++17 或 **Rust** | Rust 可选，经 C ABI 接入；内存安全降低 FFI 论证负担 |
| 组件（ASIL 路径） | **C++17**（默认） | Rust 可评估（Ferrocene 已过 ISO 26262 ASIL D **工具资格**），但认证 core 子集仅到 ASIL B，见 [04 §2.6](04-safety.md) |
| L6 工具链 | **Rust** | CLI / 解析 / 分析类工具，内存安全、无 GC；且**不链接运行时**，语言可自由选择 |

**Rust 的定位**：不是"替代 C++"，而是**在不需要 WCET 证明的地方获得内存安全**。工具链天然适合；组件层作为可选路径。

**Python 的移除**：C ABI 保留意味着任何语言都可绑定，Python 只是不在官方支持范围内。代价与缓解见 [06 §3](06-roadmap.md) 的 R9。

---

## 3. 组件模型

### 3.1 为什么以「组件」而非「裸 pub/sub」为一等公民

裸 pub/sub 的问题是**中间件看不到全局**：它不知道 A 的输出喂给 B，也不知道整条链路有 5 ms 预算。于是无法做静态资源分配、无法做延迟预算校验、无法做端到端归因。

以组件为一等公民，中间件在**加载期**就拥有一张完整的、带类型的有向图，才有可能实现 P1（Graph-first）。

**代价**：灵活性下降。因此裸 pub/sub 保留为逃生舱口（`keel::Channel<T>` 可直接用），但不受静态校验与延迟预算保障，会在启动时打印一条显式告警。

### 3.2 组件分类

| 类型 | 输入 | 输出 | 典型例子 | 特殊约束 |
|---|---|---|---|---|
| `Source` | 0 | 1..N | 相机驱动、CAN 接收、仿真桥 | 必须在 `Activate` 后自行产生数据；需声明产出频率 |
| `Processor` | 1..N | 1..M | 检测、融合、规划 | 默认**非重入**：同一实例不会被并发调用 |
| `Sink` | 1..N | 0 | 底盘执行、录制、可视化 | 不得阻塞超过其 deadline |
| `Service` | 请求/响应 | — | 地图查询、标定查询、参数服务 | 必须声明最坏响应时间 |
| `Supervisor` | 健康事件 | 控制指令 | 健康管理、降级决策 | 享有最高调度优先级 |

### 3.3 生命周期状态机

```mermaid
stateDiagram-v2
    [*] --> Created
    Created --> Configured: Configure(ctx)
    Configured --> Active: Activate()
    Active --> Inactive: Deactivate()
    Inactive --> Active: Activate()
    Active --> Configured: Deactivate + reconfigure
    Configured --> Finalized: Finalize()
    Inactive --> Finalized: Finalize()
    Finalized --> [*]
    Active --> Error: 未捕获异常 / 资源耗尽
    Error --> Finalized: Finalize()
```

关键约束：

1. **`Configure` 是唯一允许分配资源的阶段**（safety profile 下连 `Configure` 也只允许从预分配 arena 取内存）。
2. `Activate` 之后**不得**再分配内存、不得创建线程、不得加载动态库。
3. `Process` 必须可被 `Supervisor` 在 deadline miss 后**协作式中断**（通过 `ctx.ShouldAbort()` 轮询点）。
4. 状态迁移必须**幂等**且**可重放**（用于确定性回放）。

### 3.4 并发契约

- 默认：一个组件实例**同一时刻只有一个线程执行 `Process`**（业务代码无需加锁）。
- 声明 `reentrant = true` 时允许并发，此时应用自行保证线程安全，中间件在 `Process` 期间禁用该组件的参数热更新。
- **禁止**在 `Process` 中阻塞等待另一组件的输出（会造成调度环死锁）。需要同步语义时用 `Service` 或显式 `SyncPoint`，后者在加载期做环检测。

---

## 4. 数据流模型

### 4.1 三种边

| 边类型 | 语义 | 传输保证 | 典型用途 |
|---|---|---|---|
| **Data edge** | 类型化数据流，单向 | QoS 契约 | 传感器 → 感知 → 规划 → 控制 |
| **Service edge** | 请求 / 响应 | 有界响应时间 + 超时 | 地图瓦片查询、标定参数 |
| **Event edge** | 无载荷或轻载荷信号 | 至少一次（可配） | 状态变更、触发、心跳 |

### 4.2 数据边的默认语义：latest-value（覆盖）

这是 Keel 与 ROS 2 最显著的默认行为差异，值得展开论证。

**ROS 2 默认**：`queue_size = 10`、`reliable`。若订阅者变慢，队列积压，延迟单调增长 —— 表现是「系统还能跑，但越来越迟钝」，且这种劣化**不会报错**。

**Keel 默认**：`history = latest(1)`、`drop_oldest`。新样本直接覆盖未消费的旧样本，并累加 `dropped_count` 指标。

理由：机器人/自驾的数据流中，**绝大多数感知数据的价值随时间指数衰减**。5 ms 前的障碍物位置远比 50 ms 前的有用。积压旧帧不是"可靠"，而是把延迟换成了虚假的完整性。

**默认组合**：

| 载荷 | history | 背压策略 | 理由 |
|---|---|---|---|
| 传感器原始数据（图像/点云） | `latest(1)` | `drop_oldest` | 过期即无用 |
| 感知结果（障碍物/车道线） | `latest(1)` | `drop_oldest` | 下游总是要最新 |
| 规划轨迹 | `latest(1)` | `drop_oldest` | 同上 |
| 控制指令 | `queue(2)` | `block(bounded)` | **不可丢**，允许 1 帧缓冲 |
| 状态 / 事件 | `queue(N)` | `block` | 语义上是离散事件，不能丢 |
| 录制数据 | `queue(64)` | `drop_newest + 告警` | 宁可丢帧也不阻塞主链路 |

> `block` 永远带**有界超时**，超时即升级为 deadline miss 事件并通知 Supervisor。无界阻塞在这个架构里不存在。

### 4.3 QoS 契约（6 个维度，不是 20 个）

DDS 的 QoS 有 22 个策略，绝大多数项目只用其中 4–5 个，却要为其组合语义付出巨大的认知与实现成本。Keel 收敛为 6 个正交维度：

| 维度 | 取值 | 说明 |
|---|---|---|
| `reliability` | `best_effort` / `reliable` | 是否重传（跨机才有效；进程内恒为可靠） |
| `history` | `latest(k)` / `queue(k)` | 保留多少样本 |
| `deadline` | 时长 | 期望的最大发布间隔；超期触发事件 |
| `lifespan` | 时长 | 样本最大有效期；超期样本在投递前丢弃 |
| `liveliness` | `automatic` / `manual` + 租期 | 发布者存活检测 |
| `durability` | `volatile` / `transient_local` | 晚加入者是否收到历史（地图、标定） |

**加载期强校验**：`best_effort` 发布者连到 `reliable` 订阅者 → **拒绝启动**并给出精确诊断，而不是运行期静默降级。

---

## 5. 部署模型：Graph 与 Deployment 解耦

这是 Keel 工程价值最高的设计之一。

### 5.1 两个描述文件

| 文件 | 描述 | 与平台的关系 |
|---|---|---|
| **Graph**（`.kgraph.yaml`） | 组件、连接、类型、QoS —— **逻辑** | 平台无关 |
| **Deployment**（`.kdep.yaml`） | 进程划分、executor、CPU 亲和、优先级、内存池、传输选择 —— **物理** | 平台相关 |

```mermaid
flowchart LR
    G["Graph<br/>（逻辑：谁连谁）"] --> A["装配器<br/>Assembler"]
    D["Deployment<br/>（物理：跑在哪）"] --> A
    A --> P1["profile: sim-single-proc"]
    A --> P2["profile: vehicle-multi-proc"]
    A --> P3["profile: hil-distributed"]
```

### 5.2 为什么这样切

同一张逻辑图，可以有一份 deployment 跑在单进程（笔记本调试、CI 回归），一份跑在多进程（实车），一份跨机（HIL / 车队）。三个直接收益：

1. **Sim-to-Real 同构**：仿真与实车只换 deployment，不换代码、不换图。
2. **CI 可回归**：单进程 + 确定性回放，可在无硬件环境跑全链路回归。
3. **性能调优不改逻辑**：调整进程划分、核绑定、传输方式，不触碰业务代码。

### 5.3 部署文件片段

```yaml
# 完整语法见 02-api.md
deployment:
  profiles:
    vehicle:
      processes:
        - name: perception
          components: [lidar_driver, camera_driver, detector, tracker, fusion]
          executors:
            - {name: io,   type: dedicated, cores: [2],   policy: SCHED_FIFO, priority: 80}
            - {name: pool, type: pool,      cores: [4,5,6,7], threads: 4, policy: SCHED_OTHER, nice: -10}
          transport: {intra: direct, inter: shm}
        - name: control
          components: [planner, controller, can_tx]
          executors:
            - {name: rt, type: dedicated, cores: [3], policy: SCHED_FIFO, priority: 95}
          transport: {intra: direct, inter: shm}
```

加载期校验项（不满足则**拒绝启动**，打印可定位诊断）：

- 每个组件的输入都有且只有一个发布者（**多发布者未实现**：`many: true` 与"一条通道两个
  output"都在加载期拒绝，`E_MANY_UNSUPPORTED` / `E_MULTI_PUBLISHER`；多源请拆成多条通道
  + 显式汇聚组件，见 [14 §4.6](14-rebuild-from-scratch.md)、[68 §6](68-merger.md)）
- QoS 契约两端兼容
- 每核上 SCHED_FIFO 线程的**总利用率**不超过阈值（默认 90%）
- 声明的内存池足以覆盖该进程要建的段（`PoolSegmentBytes`：头页、读者页、槽位标记和载荷；通道段的读者数是应用订阅者再加 2 个调试读者）
- **LET 输入的通道历史深度足以覆盖其逻辑时间回溯**（见下方，默认 `latest(1)` 不满足 LET）
- 无调度环（同步依赖构成的环）
- 同一组件未被重复实例化到两个进程

> **LET 的历史深度必须显式声明。** LET 组件在逻辑时刻 `t` 读的是"`t` 或之前最近的一帧"，当上游发布比 `t` 更快时，那一帧**不是最新帧**。默认 `history = latest(1)` 会在写入时就把它覆盖掉，导致 LET 读不到应有样本、却又不报错——这是"确定性悄悄失效"的最隐蔽路径。
>
> 校验规则（加载期强制）：
>
> ```
> depth_min = ceil(jitter_bound / source_period) + 1
> ```
>
> 部署文件必须为每条进入 LET 组件的边声明 `jitter_bound` 与 `history`；`history < depth_min` 直接**拒绝启动**。

---

## 6. 执行模型（概览）

详细机制见 [03 运行时内核](03-runtime.md)，这里只定边界。

**核心反对**：「一个组件一个线程」。100 个组件 = 100 个线程，调度开销、栈内存（默认 8 MB × 100 = 800 MB 虚拟地址）、优先级反转风险全部失控。

**Keel 的做法**：`Executor` 是线程的**唯一拥有者**；组件**挂载**到 executor 上；executor 决定何时调用哪个组件的 `Process`。

| Executor 类型 | 线程 | 适用 | 确定性 |
|---|---|---|---|
| `dedicated` | 1 个独占线程 | 控制环、安全监控、CAN 收发 | 最高 |
| `pool` | N 个共享线程 | 感知、点云处理（吞吐优先） | 中（work-stealing 非确定） |
| `timer` | 1 个线程 + 定时器 | 周期性任务（状态上报、心跳） | 高（依赖定时器精度） |
| `inline` | 0（调用者线程内联） | 同进程极短链路，省一次上下文切换 | 最高（但会拉长调用者延迟） |

调度策略：

- `Immediate`：算完即发布（类 ROS 2）。延迟最低，**不确定**
- `LET`：逻辑执行时间 —— 输出在逻辑时刻生效，与物理完成时刻无关。**确定性最强**，代价是 +L 延迟（[07 §2](07-leading-edge.md)）
- `TimeTriggered`：静态调度表（离线生成），适合 TT 以太网与锁步仿真
- `PriorityDriven`：速率单调（RMA），带离线可调度性分析

纪律是**组件属性**而非系统属性，同一张图可混合使用；跨纪律的边在加载期做边界校验（规则见 [07 §2.5](07-leading-edge.md)）。

---

## 7. 内存模型（概览）

三级内存域，随部署自动选择，应用代码无需感知：

| 域 | 分配器 | 生命周期 | 序列化 | v1 实现 |
|---|---|---|---|---|
| 进程内 | `std::pmr` arena（单调 / 池） | `shared_ptr` 引用计数 | 无 | 自研 |
| 进程间 | 固定槽位环 | 读者游标 + 水位回收（**无引用计数**） | 无（布局直读） | **自研**（[15](15-datapath-spec.md)） |
| 跨机 | 每线程发送缓冲池 | 发送完成即回收 | 有（CDR） | **QUIC**（ngtcp2）/ DDS 网关 |

> **决策已修订（2026-12）**：原计划"进程间零拷贝全部复用 iceoryx2"。但复用一个基于共享引用计数的实现，**在"多订阅者扩展"这条轴上永远无法超过它**（见 [13 §1、§2](13-crush-plan.md)）。
>
> **再次修订**：经成本核算（[14](14-rebuild-from-scratch.md)），决定**数据面 100% 自研、iceoryx2 完全移除**，不做双后端——两套生命周期模型的维护成本高于其收益。
>
> 现行边界：**数据面自研**——单写广播环 + 读者游标 + 水位回收 + 零 RMW；语义收窄为 SPMC / 有界载荷 / 单机 / 两级历史。**类型系统、IDL、序列化仍复用**（CDR / rosidl），不在自研范围。`ITransport` 依然是硬边界。

**safety profile 下的额外约束**：

- 所有内存来自启动期创建的 arena，运行期**零 `malloc`**
- 槽位池大小在 `Configure` 期固定，不足时 `Loan` 返回 `nullptr` 而非抛异常
- 栈大小显式声明（默认 64 KB，而非 8 MB），加载期校验可容纳声明的最大递归深度

---

## 8. 时间模型

### 8.1 四种时钟

| 时钟 | 用途 | 单调性 | 跨机可比 |
|---|---|---|---|
| `SystemClock` | 日志、录制文件时间戳 | 否（NTP 可跳变） | 是（粗） |
| `SteadyClock` | 超时、度量 | 是 | 否 |
| `PtpClock` | 跨机传感器融合 | 是 | **是（μs 级）** |
| `SimClock` | 仿真、确定性回放 | 是（虚拟） | 是（同一虚拟域） |

### 8.2 消息头语义

```cpp
struct Header {
  uint64_t seq;         // 每通道单调递增，用于丢帧检测
  int64_t  t_acquire;   // 采集时刻：曝光 / DMA 完成 / CAN 帧到达
  int64_t  t_publish;   // 发布时刻
  uint32_t clock_id;    // 时间域标识
  uint32_t source_id;   // 源标识
};
```

**铁律**：`t_acquire` 由最靠近硬件的驱动层打入，**中间件在任何情况下不得重写**。这是多传感器时间对齐的前提。

常见反模式：驱动层用 `now()` 打时间戳，经过 3 层软件栈后到达融合节点，误差 10–30 ms —— 这个误差会直接变成高速场景下的距离误差（120 km/h 下 30 ms = 1 m）。

### 8.3 时间域

`TimeDomain` 抽象允许同一进程内存在多个时间基准：

- 传感器域：gPTP 硬件时钟
- 计算域：CLOCK_MONOTONIC
- 仿真域：虚拟时钟，可暂停、可加速、可单步

跨域转换必须**显式**调用 `Convert(src, dst, t)`，禁止隐式混用。

---

## 9. 类型系统与 IDL

### 9.1 关键约束：不能脱离 CDR 生态

调研后的结论与初稿不同：**自创一套类型系统等于自绝于 ROS 2 生态**。因此 `.kidl` 不是新类型系统，而是**建立在 CDR 可映射子集之上的 schema 层**。

| 需求 | 做法 |
|---|---|
| 与 ROS 2 / DDS 互操作 | 类型定义**限制为 CDR 可映射子集**（基础类型、定长/变长数组、嵌套、枚举、union） |
| 本地零拷贝 | 同一 schema 额外生成**零拷贝布局**（offset 寻址、可 mmap 直读） |
| 生态兼容 | 生成 rosidl 兼容的类型定义与转换函数；`keel-gen` 可读 `.msg` |

**双编码，边界显式转换**：

```
本地高频链路：zero-copy layout ──────────────────► 零序列化
跨机 / 落盘 / 跨栈：  zero-copy layout → CDR ────► 序列化（仅此一处）
```

这条约束的代价是：`.kidl` 的表达力不如完全自由的 DSL。这是**故意**的取舍 —— 表达力换生态。

### 9.2 语法示例

```idl
// 示例：点云
struct PointXYZI {
  float x; float y; float z; float intensity;
}

struct PointCloud {
  Header header;
  FrameId frame_id;              // 坐标系，类型安全
  uint32 point_count;
  [fixed, max=2000000] PointXYZI points;
  [optional] float[16] covariance;   // 版本演进：可选字段
}
```

### 9.3 生成物

一次 `.kidl` 编译生成：

1. C++ 类型 + 零拷贝访问器（`points()` 返回 span，无拷贝）
2. Rust 类型（`#[repr(C)]` 布局，零拷贝；`no_std` 兼容）
3. 反射元数据（用于动态订阅、录制、可视化，无需重新编译）
4. 校验器（字段边界、数组长度、枚举合法性）
5. 序列化器：零拷贝布局直读 + CDR 编码（跨机 / 落盘时才用）
6. rosidl 兼容类型与双向转换函数（互操作用）

### 9.4 版本演进规则（强制）

- 只允许**追加**字段（追加到尾部，offset 表增长）
- 禁止：删除字段、修改类型、重排字段、修改语义
- 字段可标记 `[deprecated]`，保留占位
- CI 中做 **schema 兼容性检查**：新 schema 必须能读取旧数据，旧代码必须能忽略新字段

---

## 10. 发现与配置

### 10.1 静态发现（默认）

从 deployment 文件在**加载期**生成共享注册表，写入一块只读 SHM 段。所有进程启动时 `mmap` 读取，O(1) 查表，**零网络流量**。

这直接消灭了 DDS 的经典问题：启动时多播发现风暴、节点数增长后的发现延迟、跨网段的发现失败。

### 10.2 动态发现（可选）

用于调试、动态加载、异构集成：

- 本机：Unix domain socket 上的中心 registry（单进程，非多播）
- 跨机：可选 mDNS 或显式配置的对端列表
- 动态加入的节点**不受静态校验保护**，`keelctl` 会标记其为 `unverified`

### 10.3 配置分层

```
内置默认 → 组件默认 → profile → deployment → 环境变量 → 命令行 → 运行期热更新
```

后层覆盖前层。参数热更新需在组件中显式声明 `hot_reload = true`，否则拒绝。

---

## 11. 故障模型与降级

### 11.1 故障分类

| 类别 | 检测方式 | 默认响应 |
|---|---|---|
| 进程崩溃 | 父进程 waitpid / 心跳丢失 | 重启（有次数上限）→ 升级降级 |
| 消息超时 | `deadline` 契约 | 事件 + 指标；连续 N 次 → 降级 |
| deadline miss | 执行时长 > 预算 | 记录超时归因；连续 N 次 → 降级 |
| 数据校验失败 | CRC / 边界校验 | 丢弃 + 计数；比例超阈值 → 降级 |
| 资源耗尽 | 槽位池耗尽 / 队列满 | 按背压策略；持续 → 告警 |
| 优先级反转 | 运行期检测（可选） | 记录 + 告警（不自动处理） |

### 11.2 降级链

降级不是"出错了就停"，而是**预定义的多级降级链**：

```mermaid
flowchart LR
    N["正常<br/>L0"] --> D1["降级1：感知降频<br/>L1"]
    D1 --> D2["降级2：切换短时预测<br/>L2"]
    D2 --> D3["降级3：最小风险策略 MRM<br/>减速靠边"]
    D3 --> D4["降级4：安全停车"]
```

降级链在 **deployment 文件中声明**，由 `Supervisor` 组件执行，中间件只提供机制（健康事件、组件启停、参数切换），不内置业务决策。

> 2026-12-17：`degradations` 已能从部署文件解析并交给 `supcfg::Validate` / `Build`。进程是否在 `Tick` 里真正停下来，以 `Context::ShouldAbort` 与执行器的 `Step()` 返回值为准。

> **后续复核（2026-12-17）**：`degradations` 那一半**已接**——行式文本（12-16）与 YAML 的
> `degradations:`（12-17）都落到 `config::DegradationSpec`，复用同一个 `supcfg::Validate` /
> `Build`，见 [29 §8.8](29-supervisor.md) 与 [40 §5.6](40-yaml.md)。`ctx.ShouldAbort()` 仍只
> **部分**接上：`Context` 侧有 `BindStopFlag` / `ShouldAbort`，但 `executor.h` 没有停止标志，
> `Executor` 仍只能靠 `Step()` 返回 `false` 停（[27 §8](27-context.md)）。

### 11.3 故障注入

内建 fault injection 钩子（编译期开关，生产构建中移除）：

- 消息丢弃 / 延迟 / 重复 / 乱序 / 位翻转
- 组件阻塞 / 崩溃 / 返回错误
- 内存耗尽 / 队列满
- 时钟跳变

这是 SOTIF 验证与 ASIL 测试的必需品，不是可选项。

---

## 12. 扩展点

扩展点分**两类，边界完全不同**——把它们混为一谈是早期架构图的一个真实错误。

### 12.1 核心内扩展点（链接进运行库，数据路径上）

| 扩展点 | 接口 | 典型用途 | 约束 |
|---|---|---|---|
| Transport | `ITransport` | 自研 SHM、**QUIC**、RDMA（按需） | **只搬字节，无类型、无 QoS、无发现**；零分配、RT 安全 |
| Serializer | `ISerializer` | 兼容外部编码（CDR、protobuf） | 只在边界调用，不进热路径 |
| Scheduler | `IScheduler` | 自定义调度（如 GPU 流同步） | 不得引入阻塞 |
| Discovery | `IDiscovery` | 静态图为主，动态为可选 | 默认实现是"无发现"（静态表） |
| Clock source | `IClockSource` | gPTP、仿真时间 | 不得跳变 |

所有核心内扩展点通过**编译期注册表 + 字符串键**解析，运行期无动态查找开销。

### 12.2 进程外扩展点（独立进程，不在数据路径上）

| 扩展点 | 接口 | 典型用途 | 为什么必须进程外 |
|---|---|---|---|
| **对端网关** | `IPeerGateway` | **DDS / Zenoh / ROS 2** | 对方中间件自带发现、线程池、分配器、CVE 面——**这些正是我们从核心中移除的东西** |
| Recorder backend | `IRecorderSink` | MCAP / 私有格式 / 流式上云 | 写盘会阻塞，崩溃不应影响主链路 |
| 可视化 | — | Foxglove / Lichtblick | 同上 |

### 12.3 为什么 DDS 不是"传输"

`ITransport` 的契约是"把一段字节送到对端"，它**不解释这些字节**。而 DDS 自带发现（SPDP/SEDP）、22 个 QoS 策略、类型系统、安全插件——把它塞进 `ITransport` 会造成三个后果：

1. **语义冲突**：我们的 QoS 契约与 DDS QoS 不是一一映射，跨网关必然有损，但接口签名装不下这个"损失"
2. **资源污染**：DDS 会起自己的线程、分配自己的缓冲、做自己的发现——直接破坏核心的确定性
3. **供应链污染**：DDS 实现的 CVE 面直接进入核心进程

所以 DDS / Zenoh 的角色是**网关**：独立的进程，一边接 Keel 通道，一边说对端协议，中间做显式的类型与 QoS 转换，并把**损失记录下来**。

---

## 13. 与外部系统的边界

| 外部系统 | 关系 | 方式 | 阶段 |
|---|---|---|---|
| ROS 2 | **生态入口，最高优先级** | 先做双向 bridge（topic/类型映射）；**rmw 实现晚于 bridge**，且视生态反馈再定 | M2 |
| DDS 网络 | 兼容 | **进程外网关**（Fast DDS，Apache-2.0），通过 RTPS 线协议与现有 DDS 域互通 | M2 |
| Agnocast | 不跟进 | 已由自研环形替代，不再作为后端 | — |
| Zenoh | 跨域/云边 | 进程外网关，不做默认路径 | M4 |
| Apollo CyberRT | 仅数据迁移 | **不做实时桥接**（无公开线协议，反向工程不可维护）；只支持 `.record` 离线读取 + `.proto` 格式转换 | M4 |
| AUTOSAR AP | 车规互操作 | **只做 SOME/IP，不做 `ara::com`**。SOME/IP 有公开线协议，自研后可作为 `ITransport` 进核心；`ara::com` 是 API 且 CAPI 1.0 已开源，无自研价值。判定依据见 [16 §8](16-dependencies.md) | M4 |
| 仿真器 | Sim-to-Real | `SimClock` + 传感器注入 + 执行器回灌 | M2 |
| MCAP / Foxglove | 数据与可视化 | 直接作为录制格式与可视化协议（MCAP 已是 rosbag2 默认） | M1 |
| 云 | 车队数据 | Zenoh 插件 / MQTT 网关 | M4 |

> **优先级判断**：ROS 2 bridge 优先于自研 rmw。理由见 [05 §8.3](05-prior-art.md) —— 生态锁定极强，替代路线没有胜算，寄生路线才有。

---

## 14. 仓库结构（与代码一致，2026-12-15）

```
keel/
├── include/keel/            # 公开头文件（稳定 ABI 面）
│   ├── dp/                  # ring.h / ring_impl.h（L1 数据面）
│   ├── pal/                 # shm.h / notify.h / clock.h / rt.h（L0）
│   ├── test/                # leak.h（测试辅助，不进运行时）
│   └── *.h                  # channel（含 Loan）/ executor / graph / scheduler /
│                            # let / context / supervisor / e2e / cdr /
│                            # deployment / qos / budget / health / fault /
│                            # metrics / recorder / param / config / idl /
│                            # gateway / merger / discovery / service / capi*
├── src/
│   ├── pal/                 # L0 仅 POSIX：shm_ / notify_ / clock_ / rt_ _posix.cc
│   └── capi*.cc             # L5 稳定 C ABI（capi / capi_runtime / capi_param）
├── tests/                   # 每个 *.cc 一个可执行文件，50 个 ctest
├── bench/                   # runner.cc（基准）、baseline.json、GATE.md
├── examples/                # pipeline.cc / robot_app.cc（进 ctest）；
│                            # pipeline_ipc.cc 跨进程示例，单独编译，不参与 ctest
├── tools/                   # keel_cli.cc（keel-cli：doctor/top/ls/gc/analyze/graph）/
│                            # gen_idl.cc / graph_export.cc + Python 检查器
├── scripts/                 # build_linux.sh（唯一构建入口）/ check_posix.sh /
│                            # leakcheck.sh / sanitize.sh / analyze.sh /
│                            # check-style.sh / remote.sh（推送）/ test.sh
├── proto/keel-dp/           # Rust 原型（数据面算法验证，不参与 C++ 构建）
├── metrics/                 # catalog.json（目标值）+ measured.json（实测台账）
└── docs/
```

构建系统：**只用 CMake，无 presets**。目标只有 6 类：`keel`(INTERFACE) / `keel_pal`(STATIC) / `keel_c`(STATIC) / `keel_bench` / `keel-cli`(运维命令行) + 50 个测试可执行文件（数量以 `scripts/build_linux.sh` 的 `已注册 N 个 ctest 测试` 与 ctest 汇总行为准）；入口 `bash scripts/build_linux.sh`（`--clean --fast --asan --jobs --target --list`）。`CMakeLists.txt` 在 `project()` **之前**对 `WIN32` 直接 `FATAL_ERROR`，不保留 Windows 分支。
