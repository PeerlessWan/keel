# 86 四层校验契约审计：同一张部署图在四层各被查什么

> 平台：Linux（x86-64 / 16 核 / GCC 13.3.0），远端快照 `/tmp/keel-audq`，
> 基线 `80/80` 未动。日期：2026-12-17。
> 验证状态：**纯审计，未改任何产品代码**；每一条结论都有远端实测输出（§8 可复现）。
> 本文是唯一被写的文件；`docs/00-index.md` 的索引行没有加（本轮只允许写这一篇），
> 见 §10 的待办。

审计对象：**同一份 `deploy::GraphSpec` 在四层里被检查了什么、漏了什么、两层之间判据是否一致**。

被审计的四个入口（按任务书的编号）：

| 层 | 入口 | 代码位置 |
|---|---|---|
| 1 静态 | `deploy::Validate(graph)` / `deploy::ValidateExecutors` | [deployment.h](../include/keel/deployment.h) `:1831` / `:1337` |
| 2 装配计划 | `deploy::BuildExecutorPlan(graph, host)` / `graph::BuildSchedule(nodes)` | [deployment.h](../include/keel/deployment.h) `:1633` / [graph.h](../include/keel/graph.h) `:488` |
| 3 装配 | `Context::Build(graph, process, accesses, options)` | [context.h](../include/keel/context.h) `:1844` |
| 4 运行期 | `PublishStatus` / `ReadStatus` / `ContextCallResult` / `LastError` | [channel.h](../include/keel/channel.h) `:707`、[context.h](../include/keel/context.h) `:1562` |

---

## 1. 结论

| 项 | 问题 | 结论 | 数字 |
|---|---|---|---|
| ① | 检查项总数 | 矩阵 70 行（合并同一根因的判据后） | **70** |
| ② | 四层声明的稳定码 | L1 58（51 E + 7 W）／L2a 4（2 E + 2 W）／L2b 17 E／L2r 3（2 E + 1 W）／L3 17，另有 1 条**无码**失败 | **99 + 1** |
| ③ | 层间空隙（真漏洞） | 2 处绝对真空（没有任何层检查）+ 1 处"有层拒绝但无稳定码"+ 1 处"检查存在但零出厂调用方" | **4 处 / 6 个判据** |
| ④ | 判据/码不一致 | 5 处会"一层放过、一层拒绝"；2 处同判据不同码（冗余）；1 处口径与严重度不同；1 处三层各查一段（互补但无单一权威） | **9 处** |
| ⑤ | 层间矛盾（error/warning/不管） | 多发布者、DL 带宽、跨进程服务、服务超时四条（与 ④ 交叉，不重复计数） | **4 处** |
| ⑥ | 四层分工对不对 | **方向对，但不完备**：L1 的"可离线可跨机"与 L3 无条件复用 L1 是这套设计最对的两条；"层 2"名不副实（一半没接线），且 5 个判据该在 L1/该在 L4 的落错了层 | 见 §7 |

一句话：**四层不是四道闸，是"1 道全图闸（L1）+ 1 道只查执行器的闸（L2a）+ 1 个没有入口的闸（L2b）+ 1 道重新跑 L1 再补装配事实的闸（L3）+ 运行期兜底（L4）"。**

---

## 2. 方法与可复现

**不靠文档，靠源码 + 实测。** 每条"某层查不查"都来自读源码；每条"某层报什么"都来自
远端跑一个只调用公开 API 的探针（`build/audit_probe.cc`，约 500 行，不链产品代码以外的
任何东西），把同一张坏图依次喂给四层，打印每层的错误码。

探针骨架（完整源码在远端快照的 `build/audit_probe.cc`，构建命令见 §8）：

```cpp
Layers Run(const GraphSpec& graph, const ExecutorHost& host, const std::string& process) {
    Layers out;
    out.l1   = Codes(deploy::Validate(graph));                             // 层 1
    out.l2   = Codes(deploy::BuildExecutorPlan(graph, host).diagnostics);  // 层 2a
    out.plan = Codes(keel::runtime::BuildLaunchPlan(graph, "", host).diagnostics);  // 出厂唯一入口
    std::string error;
    auto ctx = Context::Build(graph, process.c_str(), ContextOptions{}, &error);    // 层 3
    out.l3   = ctx ? "OK (built)" : CodesInText(error);
    return out;
}
```

`Codes()` 打印 `E:`/`W:` + 错误码；`CodesInText()` 从 `Context::Build` 那一大段文本里
抽 `ERROR <CODE>:` / `WARNING <CODE>:`。**层 2b 单独打印**，因为它的入口是
`std::vector<NodeSpec>` 而不是 `GraphSpec`——这本身就是 §6 的一条结论。

远端命令见 §8。

---

## 3. 四层能力表

| | L1 静态 | L2a 装配计划（执行器） | L2b 装配计划（相位） | L2r 启动计划 | L3 装配 | L4 运行期 |
|---|---|---|---|---|---|---|
| 入口 | `deploy::Validate` | `deploy::BuildExecutorPlan` | `graph::BuildSchedule` | `runtime::BuildLaunchPlan` | `Context::Build` | 各层 `Error()` / 状态码 |
| 输入 | `GraphSpec` | `GraphSpec` + `ExecutorHost` | `vector<NodeSpec>` + `GraphOptions` | `GraphSpec` + `ExecutorHost` | `GraphSpec` + 进程名 + 访问清单 + `ContextOptions` | 已建好的段/帧/服务 |
| 需要宿主事实 | **否**（可离线、可跨机） | 是（核数 / CAP_SYS_NICE / sysctl） | 否 | 是（转手给 L2a） | 是（段能否建、密钥、读者槽位） | 是 |
| 输出形态 | `vector<Diagnostic>`（可聚合多条） | `ExecutorPlan.diagnostics` | `nullopt` + **单条** error 字串 | `LaunchPlan.diagnostics` | `nullopt` + **一段**文本（含全部诊断） | 状态枚举 + `LastError()` 文本 |
| 能拒绝启动 | 能（error） | 能（error） | 能（返回 `nullopt`） | 能（`keel-run` 见 error 即 rc=3） | 能 | 单次操作失败 |
| 出厂调用方 | `keel-cli doctor`/`graph`、`keel-run`、`Context::Build` | 只有 `BuildSchedulePlan`（→ `BuildLaunchPlan` → `keel-run`）与直接 API 用户 | **没有**（只有 `tests/graph_test`、`tests/service_graph_test`、`tests/fault_matrix_test`、`tests/graph_runner_health_test` 与手写 `NodeSpec` 的应用） | `keel-run`（`--print-plan` 与真跑共用） | `keel-run`、所有 `Context::Build` 用户 | 所有人 |
| 码数量 | 58 | 4 | 17 | 3 | 17 + 1 无码 | 5 个 `PublishStatus` + 7 个 `ReadStatus` + 9 个 `ContextCallResult` |

三条从表里直接读出来、后面反复用到的事实：

1. **L3 ⊇ L1**：`BuildImpl` 的第一行就是 `deploy::Validate(spec)`（`context.h:1861`），
   之后才追加装配诊断。所以层 3 的报错里**永远**包含层 1 的全部 error/warning；
   矩阵里 L3 列只写"在 L1 之上追加了什么"。
2. **L2 有两半，只有一半上链路**：`BuildExecutorPlan` 被 `BuildSchedulePlan` 包一层、
   再由 `BuildLaunchPlan` 调（`executor_plan.h:249`、`runtime.h:1042`），只有 `keel-run`
   用；`graph::BuildSchedule` 在整棵树里**没有任何出厂调用方**
   （`grep BuildSchedule\(` 只命中 `tests/`）。
3. **`keel-cli doctor` 只到 L1**：`doctor` 调 `deploy::Validate`（`keel_cli.cc:1506`）+
   预算，全文没有 `BuildExecutorPlan` / `ExecutorHost` / `BuildLaunchPlan`。

---

## 4. 检查项矩阵（70 行）

读法：`E <CODE>` = error 级；`W <CODE>` = warning 级；`—` = 这一层不查。
**L3 列只写"在 L1 之上追加"**（L1 的每一条在 L3 里都会原样再报一次）。
**L4 列包含 Bind 期**（`ports.h` 的 `PortBase::BindTo`）——它既不是 Build 也不是
`Step()`，是装配完成后由组件的端口构造/`Bind()` 触发的第三段，出错文本带 `[Bind 期]` 前缀。

### 4.1 通道（8）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 1 | 通道名重名 | E E_DUPLICATE_CHANNEL | — | — | — | — |
| 2 | `payload_bytes` 非零 | E E_INVALID_PAYLOAD | — | — | — | — |
| 3 | `history` 非零且能向上取整到 2 的幂 | E E_INVALID_HISTORY | — | — | — | — |
| 4 | `auth` ∈ {none, mac32, mac64} | E E_AUTH_MODE_INVALID | — | — | — | — |
| 5 | `auth != none` 时载荷 ≤ 65535 | E E_AUTH_PAYLOAD_TOO_LARGE | — | — | — | — |
| 6 | `mac32` 是降级安全档 | W W_AUTH_MAC32_WEAK | — | — | — | — |
| 7 | `integrity` ∈ {off, on} | E E_INTEGRITY_MODE_INVALID | — | — | — | — |
| 8 | 通道 `type` 三项齐全且 `size == payload_bytes` | E E_TYPE_INVALID / E_TYPE_SIZE_MISMATCH | — | — | — | — |

### 4.2 通道 ↔ 组件（5）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 9 | 组件 `inputs`/`outputs` 引用的通道存在 | E E_UNKNOWN_CHANNEL | — | — | — | — |
| 10 | `input_delivery` 的键是已声明通道 | E E_UNKNOWN_CHANNEL | — | — | — | — |
| 11 | 类型声明只引用该方向的端口 | E E_TYPE_UNKNOWN_PORT | — | — | — | — |
| 12 | 组件期望类型 vs 通道声明类型（哈希+尺寸） | E E_TYPE_INVALID / E_TYPE_UNDECLARED / E_TYPE_MISMATCH | — | — | — | — |
| 13 | 通道有类型但组件未声明期望 | W W_TYPE_UNCHECKED | — | — | — | — |

### 4.3 服务（13）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 14 | 服务名非空/≤96 B、bytes ≤1 MiB、`max_clients` ∈ (0,64] | E E_SERVICE_OPTIONS_INVALID | — | — | — | — |
| 15 | 服务名规范化后不重名 | E E_SERVICE_DUPLICATE | — | — | — | — |
| 16 | `server` 非空且是图中组件 | E E_SERVICE_NO_SERVER | — | — | — | — |
| 17 | `clients` 非空且都在图中 | E E_SERVICE_UNKNOWN_CLIENT | — | — | — | — |
| 18 | 去重后 clients 数 ≤ `max_clients` | E E_SERVICE_TOO_MANY_CLIENTS | — | — | — | — |
| 19 | `request_bytes`/`response_bytes` 非零 | E E_SERVICE_ZERO_SIZE | — | — | — | — |
| 20 | 服务派生段名不与普通通道撞名 | E E_SERVICE_NAME_COLLIDES_CHANNEL | — | — | — | — |
| 21 | 服务自身 `request_type`/`response_type` 自洽 | E E_SERVICE_TYPE_INVALID / E_SERVICE_TYPE_SIZE_MISMATCH | — | — | — | — |
| 22 | 组件期望的服务类型 vs `ServiceSpec` | E E_SERVICE_TYPE_UNKNOWN / UNDECLARED / MISMATCH | — | — | — | — |
| 23 | 参与方未声明期望类型 | W W_SERVICE_TYPE_UNCHECKED | — | — | — | — |
| 24 | `timeout_ns == 0`（部署图没给默认超时） | W W_SERVICE_TIMEOUT_DEFAULT | — | — | — | `Call` 无显式超时 → `kNotBound` |
| 25 | `timeout_ns <` 调用方周期 | — | — | E E_GRAPH_SERVICE_TIMEOUT | — | — |
| 26 | 服务端周期整除调用方；服务端相位严格更早 | — | — | E E_GRAPH_SERVICE_PERIOD / 环/相位规则 | — | — |

> 第 26 行的"相位严格更早"没有独立错误码：它由 Kahn 分层天然满足，再由
> `Schedule::Runnable` 复核（`graph.h:459-481`，不满足报 `E_GRAPH_SCHEDULE_INCONSISTENT`）。

### 4.4 依赖图与全局（12）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 27 | 组件名不重名（跨进程/同进程） | E E_DUPLICATE_COMPONENT | — | — | — | — |
| 28 | `period_ms > 0` / `wcet_us ≥ 0` / `jitter ≥ 0` | E E_INVALID_TIMING | — | — | — | — |
| 29 | `many == true` | E E_MANY_UNSUPPORTED | — | — | E E_CONTEXT_MANY_UNSUPPORTED（**不可达**，见 §5.1） | — |
| 30 | `many == false` 且 ≥2 个发布者 | E E_MULTI_PUBLISHER | — | — | E E_CONTEXT_MULTI_WRITER（**无条件**，见 §5.1） | — |
| 31 | 组件的每条输入都有发布者 | E E_NO_PUBLISHER | — | — | — | — |
| 32 | 同一通道不被要求相反的投递语义 | E E_DELIVERY_MISMATCH | — | — | — | — |
| 33 | LET 输入不是 `kLatest` | E E_LET_DELIVERY_LATEST | — | — | — | — |
| 34 | LET 的 `history ≥ depth_min` | E E_LET_HISTORY_TOO_SHALLOW | — | — | — | — |
| 35 | 进程单核利用率 ≤ 阈值 | E E_CPU_OVERRUN | — | — | — | — |
| 36 | 声明的内存池 ≥ 需要量（含服务段/auth/integrity） | E E_POOL_TOO_SMALL | — | — | — | — |
| 37 | 通道无人订阅 / 无人使用 | W W_CHANNEL_UNCONSUMED / W_CHANNEL_UNUSED | — | — | — | — |
| 38 | 整图同步环（通道边 + 服务边） | E E_CYCLE | — | — | — | — |

### 4.5 相位模型：`NodeSpec`（5）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 39 | NodeSpec 的字段与引用：名非空/不重名、`period_ns > 0`、有本地节点、`after`/`calls` 引用存在 | — | — | E E_GRAPH_INVALID_NODE / DUPLICATE_NODE / INVALID_PERIOD / NO_LOCAL_NODE / UNKNOWN_DEP | — | — |
| 40 | 依赖环（`after` + `calls`） | — | — | E E_GRAPH_CYCLE | — | — |
| 41 | 周期谐振（每条边两端整数倍） | — | — | E E_GRAPH_PERIOD_NOT_HARMONIC | — | — |
| 42 | 跨进程依赖 / 跨进程同步调用 | —（明确放行） | — | E E_GRAPH_CROSS_PROCESS / E_GRAPH_CROSS_PROCESS_NO_CHANNEL | — | — |
| 43 | `Schedule` 自洽 | — | — | E E_GRAPH_EMPTY / E_GRAPH_INVALID_PERIOD / E_GRAPH_SCHEDULE_INCONSISTENT / E_GRAPH_RUNNER_PERIOD | — | `GraphRunner::Create`：E_GRAPH_COMPONENT_COUNT / E_GRAPH_NULL_COMPONENT / E_GRAPH_GATE_NO_WAITER |

### 4.6 执行器·静态（6）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 44 | name 非空/不重名；type；policy | E E_EXECUTOR_NAME / DUPLICATE / TYPE / POLICY | — | — | — | — |
| 45 | priority 与 policy 相容；nice 区间与冲突 | E E_EXECUTOR_PRIORITY / NICE / NICE_CONFLICT | — | — | — | — |
| 46 | `stack_kb` ∈ [16, 1048576] | E E_EXECUTOR_STACK | — | — | — | — |
| 47 | deadline 自洽（缺失/0/runtime>period/≥1024 ns） | E E_EXECUTOR_DEADLINE / DEADLINE_CONFLICT | — | — | — | — |
| 48 | 核号静态上界/重复；核数与 type；isolated 核冲突 | E E_EXECUTOR_CORE_INVALID / CORE_DUPLICATE / CORES / CORE_CONFLICT | — | — | — | — |
| 49 | `component_executor` 引用；执行器未被引用 | E E_EXECUTOR_UNKNOWN / UNKNOWN_COMPONENT；W W_EXECUTOR_UNUSED | — | — | — | — |

### 4.7 执行器·宿主（4）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 50 | 核号 < 宿主逻辑核数 | — | E E_EXECUTOR_CORE_OUT_OF_RANGE | — | — | `sched_setaffinity` 失败后降级 |
| 51 | 请求 fifo/rr/deadline 但无 CAP_SYS_NICE | — | W W_EXECUTOR_FIFO_UNPRIVILEGED | — | — | 静默跑 SCHED_OTHER |
| 52 | `deadline_period_ns` 在宿主 sysctl 区间 | — | E E_EXECUTOR_DEADLINE_PERIOD_RANGE | — | — | `sched_setattr` EINVAL |
| 53 | 同一核上 DL 带宽和 ≤ 100% | — | W W_EXECUTOR_DEADLINE_CORE_BW | — | — | 稳定丢周期 |

### 4.8 装配：`Context::Build`（7）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 54 | 进程名在图中 | — | — | — | E E_CONTEXT_UNKNOWN_PROCESS | — |
| 55 | 进程名非空 | — | — | — | **无码**：`Context::Build: process_name 不能为空` | — |
| 56 | `auth != none` 的通道有 16 B 密钥 | — | — | — | E E_CONTEXT_AUTH_KEY_MISSING | — |
| 57 | 订阅组件数 ≤ 有效读者槽位（`subscribers`） | — | — | — | E E_CONTEXT_SUBSCRIBER_CAPACITY | `Open` 失败 |
| 58 | 访问清单：组件/通道/方向/重复/完整 | — | — | — | E E_CONTEXT_UNKNOWN_COMPONENT / UNKNOWN_CHANNEL / PORT_DIRECTION / DUPLICATE_ACCESS / MISSING_ACCESS | — |
| 59 | 代码侧 `TypeDesc` vs 图类型 | — | — | — | E E_CONTEXT_TYPE_INVALID / TYPE_UNDECLARED / TYPE_MISMATCH | — |
| 60 | 段能否建/开 | — | — | — | E E_CONTEXT_PUBLISHER_CREATE / SERVICE_SERVER_CREATE / SUBSCRIBER_OPEN / SERVICE_CLIENT_OPEN | — |

### 4.9 运行期（8）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 61 | `Publish` 的 `len ≤ payload_bytes` | — | — | — | — | `kPayloadTooLarge` |
| 62 | `Publish` 的 `len == 槽位大小` | — | — | — | — | **不查**（§5.5） |
| 63 | 读侧长度自洽（header 通道） | — | — | — | — | `payload_len > payload_bytes` → `kCorrupt`（连坏可致 `kPoisoned`）；`out_len < payload_len` → `kTooSmall` |
| 64 | `Get<T>`：通道必须声明类型、`sizeof(T)==type.size`、`layout_hash` 一致 | — | — | — | — | `LastError()`（无码） |
| 65 | `ChannelLoan<T>` 的 `capacity == sizeof(T)` | — | — | — | — | `LastError()`（无码） |
| 66 | 端口 Bind：`payload_bytes == sizeof(T)` | — | — | — | — | `ports::PortBase::BindTo`（`[Bind 期]` 文本） |
| 67 | 服务 `Call` 的尺寸/`type_hash`/协议版本/权限 | — | — | — | — | `kTooSmall` / `kTypeMismatch` / `kVersionMismatch` / `kNotClient` |
| 68 | 段布局/auth/integrity 一致；撕裂与损坏 | — | — | — | — | `Subscriber::Open` 失败；`kTorn` / `kCorrupt` |

### 4.10 图里能表达、但四层都不看（2）

| # | 检查项 | L1 | L2a | L2b | L3 追加 | L4 |
|--:|---|---|---|---|---|---|
| 69 | 组件 `process` 非空 | — | — | — | 只有传空进程名时才炸，且**无码**（§6.1 V3） | — |
| 70 | `watchdog.timeout_ns` 非零且与周期相容 | — | — | — | — | 不查（§6.1 V2） |

**矩阵合计 70 行。** 其中 2 行（69、70）四层全空。

---

## 5. 五个已知嫌疑的实测结论

### 5.1 `many`：两层判据一致，但一个码是死码、另一个码会重复报

实测（S1、S2、S19）：

```
S1  many=true（1 个发布者）
    L1 Validate            : E:E_MANY_UNSUPPORTED
    L3 Context::Build      : E:E_MANY_UNSUPPORTED          ← 只有一条
S2  many=false，2 个发布者
    L1 Validate            : E:E_MULTI_PUBLISHER
    L3 Context::Build      : E:E_MULTI_PUBLISHER E:E_CONTEXT_MULTI_WRITER   ← 同一根因两个码
S19 many=true，2 个发布者
    L1 Validate            : E:E_MANY_UNSUPPORTED          ← L1 按"根因只报一次"去重
    L3 Context::Build      : E:E_MANY_UNSUPPORTED E:E_CONTEXT_MULTI_WRITER  ← L3 把第二条又加回来
```

结论：

- **判据一致**。`many == true` 时 L1 无条件报 `E_MANY_UNSUPPORTED`（`deployment.h:2515`），
  与这条通道有几个发布者无关；L3 的守卫也是同一个谓词（`channel.many`）。
- **L3 的 `E_CONTEXT_MANY_UNSUPPORTED` 是死码**：它的前置条件是
  `channel.many && !HasErrorCode(diagnostics, "E_MANY_UNSUPPORTED")`（`context.h:1921`），
  而 L3 第一步就跑了 L1，正常路径下永远进不来。这是**有意设计**（防 L1 规则被删的
  契约守卫），但它意味着"层 3 也有 many 检查"在运行期不可观测。
- **多发布者没有同款守卫**：`E_CONTEXT_MULTI_WRITER` 的分支（`context.h:1936`）
  只看"发布者 ≥2"，不看 L1 是否已经报过 `E_MULTI_PUBLISHER`。于是 S2/S19 里
  用户看到两个码说同一件事，而且其中一个（`E_CONTEXT_MULTI_WRITER`）的文案更短、
  没有"拆通道 + Merger"的处置建议。

> 判定：**重叠、判据一致、码冗余**。修法：给 `E_CONTEXT_MULTI_WRITER` 加
  `HasErrorCode(diagnostics, "E_MULTI_PUBLISHER")` 守卫（与 many 同款），或干脆删掉
  它在正常路径的输出，只保留 `LastError` 兜底。

### 5.2 服务边环：`E_CYCLE` 与 `E_GRAPH_CYCLE` 不是同一件事

实测（S3 通道环、S4 服务+通道环）：

```
S3  A 发 x 收 y，B 发 y 收 x（纯通道边、无 after）
    L1 Validate            : E:E_CYCLE
    L2b graph::BuildSchedule（同一张图，不写 after）: OK (schedule built)

S4  A 是服务端、B 是客户端；B 还发 y 给 A
    L1 Validate            : E:E_CYCLE
    L2b（BindServiceCalls，只有 calls）              : OK (schedule built)
    L2b（再补 after 镜像通道边）                     : E_GRAPH_CYCLE: … A -> B -> A …
```

结论：**同名概念，边集完全不同。**

| | L1 `E_CYCLE` | L2b `E_GRAPH_CYCLE` |
|---|---|---|
| 边来源 | 通道边（publisher → consumer）+ 服务边（server → client） | `NodeSpec::after` + `NodeSpec::calls`（server → 调用方） |
| 通道边 | 有 | **没有**（`inputs`/`outputs` 只用来挑门控通道，从不建边，`graph.h:281-294`） |
| 跨进程服务边 | 入图（明确写"宁可报出来让人判"） | 拒绝（但只拒"本地调用远端"，见下） |
| 输出 | 可多条、可聚合 | 第一条即返回 |

所以：**L1 报的环，L2b 可能完全看不见**（S3/S4 的第一行）；反过来 `after` 写出来的环
L1 也看不见（`GraphSpec` 里根本没有 `after`）。`docs/28-graph.md:342` 说
"两层环检测同一口径……同一张图在两层的诊断可以对照读"——**这句只对"服务边"成立，
对"通道边"不成立**，本次实测给出了反例。

顺带一个 L2b 自己的洞（S11/S16）：跨进程同步调用的检查只写在"**本地节点**的 calls 循环"里
（`graph.h:654`，外层 `if (local[i] == 0) continue;` 在 `:611`）。于是：

- 本地 caller → 远端 server：`E_GRAPH_CROSS_PROCESS`（S16，正确）；
- 远端 caller → 本地 server：**被静默跳过**，不建边也不报错（S11 = OK）。
  同一份 `BindServiceCalls`，换个进程视角结论就变了。

### 5.3 核号越界：L1 只到 4096，L2a 才问宿主，L3 完全不管——只跑 `Validate` 的 CI 确实漏

实测（S5）：

```
S5a core=4095，宿主 8 核（本机 16 核）
    L1 Validate            : (none)
    L2a BuildExecutorPlan  : E:E_EXECUTOR_CORE_OUT_OF_RANGE
    L3 Context::Build      : OK (built)                    ← 装得起来
S5b core=4095，host.core_count=0（未知）
    L1 / L2a / L3            : 全部 (none)                  ← 没人查
S5c core=5000
    L1                     : E:E_EXECUTOR_CORE_INVALID
    L2a                    : E:E_EXECUTOR_CORE_OUT_OF_RANGE
    L2r BuildLaunchPlan    : E:E_EXECUTOR_CORE_INVALID E:E_EXECUTOR_CORE_OUT_OF_RANGE
    L3                     : E:E_EXECUTOR_CORE_INVALID      （L3 只透传 L1）
```

工具级对照（真机 16 核，`build/core_out.yaml` 里 `cores: [4095]`）：

```
$ ./build/keel-cli doctor --config build/core_out.yaml
  ✅ 部署图校验         全部通过（15 个稳定错误码无一触发）
  ✅ 10 项通过 ⚠️ 3 项降级 ❌ 0 项不满足          退出码 0

$ ./build/keel-run --config build/core_out.yaml --print-plan
  keel-run: 启动计划有 error 级诊断，拒绝启动（build/core_out.yaml）
  ERROR E_EXECUTOR_CORE_OUT_OF_RANGE: 执行器 "e" 绑定的核 4095 不存在：
         宿主逻辑核数是 16，合法核号是 [0, 15] …
  退出码 3
```

结论：

- **"只跑 Validate 的 CI 漏了"是真的。** 而且比任务书说的更糟一层：`keel-cli doctor`
  不但漏了，还打印"✅ 部署图校验 全部通过"——它是运维/流水线唯一能对**用户自己的
  YAML** 跑部署检查的入口（`deployment.h` 文件头也把 `Validate` 明确推荐给 CI 共用）。
- 但要说清一件事，别把结论说过头：**仓里的 ctest 确实跑到过 L2a**。
  `tests/keel_run_test.sh` 用 `examples/full_stack.yaml` 跑 `keel-run --print-plan`，
  而 `BuildLaunchPlan` 里就调了 `BuildExecutorPlan`。所以准确的表述是：
  **L2a 只在"keel-run 拿着一张具体的图启动"这条路上被执行，没有任何"校验器"入口会执行它。**
  `doctor` / `graph` / 裸 `Validate` 三个离线入口都到不了。对 CI 的含义是：
  门禁若用 `doctor` 或 `Validate`（文档推荐的做法）→ 核号越界漏；门禁若用 `ctest`
  → 只覆盖 `full_stack.yaml` 这一张图，用户自己的图仍然没人查。
- 设计原则（"能离线判的进 Validate，要问宿主机的进 BuildExecutorPlan"）本身是对的，
  错的是**没有把 L2a 接到任何一个"离线检查"入口上**：它只挂在 `keel-run` 上，
  而 `keel-run` 是启动器，不是校验器。
- `host.core_count == 0`（探测失败/受限容器）时 L2a 直接跳过（S5b），这是源码里
  有意的选择（`ExecutorHost::core_count` 的注释：探测失败就拒绝一整张图更糟），
  但它意味着"核号越界"这道闸有三种状态：查、不查、没法查，而调用方拿不到区别。
- `core=5000` 会同时报两个码：L1 的静态上界（≥4096）与 L2a 的宿主上界（≥16）。
  宿主上界比静态上界宽，两者在 `[4096, ∞)` 上重叠，所以那段区间被两层各报一次。

### 5.4 密钥缺失：只有 L3 查；`doctor` 看不见（而且它对 `keel-run` 的描述是错的）

实测（S6 + 工具级）：

```
S6  auth=mac64，没有 AuthKeyring
    L1 / L2a / L2r          : (none)
    L3 Context::Build       : E:E_CONTEXT_AUTH_KEY_MISSING

$ ./build/keel-cli doctor --config build/auth.yaml
  ✅ 部署图校验         全部通过
  ⚠️ 通道安全开关       1 条通道声明 auth（mac64 ×1）… 密钥不在部署图里：
                        需要装配层注入 … 本命令没有任何密钥来源，无法验证密钥是否已注入
  退出码 0

$ ./build/keel-run --config build/auth.yaml --seconds 1
  ERROR E_CONTEXT_AUTH_KEY_MISSING: 通道 "scan" 声明了 auth=mac64，但装配层没有
        为它注入 16 B 密钥（没有提供 ContextOptions::auth_keys）…
  退出码 4

$ ./build/keel-run --config build/auth.yaml --seconds 1 --auth-key-file build/keys.txt
  source 发了 102 帧 / sink 收了 102 帧 → 相等 ✓
  退出码 0
```

结论：

- **`doctor` 看不到密钥是否缺失，这是结构性的**：密钥永远不在部署图里（docs/62 §4、
  docs/72 §2），而 `doctor` 按设计不读任何密钥来源。它能做的最多是"声明了 auth 的
  通道清单 + 一句警告"，而那句警告当前判 `⚠️` 且**不影响退出码**（`keel_cli.cc:1379-1439`）。
  这没错，但如果 CI 把 `doctor` 当唯一门禁，那么"声明了认证却没有接线"的图会一路绿到
  `Context::Build` 才红——而那已经是启动时刻。
- **`doctor` 的警告里有一条是假话**：它说
  "keel-run（runtime.h）目前不注入 auth_keys：用它启动这张图会在 Build 期失败"
  （`keel_cli.cc:1431`）。实测 `keel-run --auth-key-file` 注入成功并跑完 102 帧。
  这条文案比代码旧，属于"工具在替一个已经不存在的能力背书"的反向版本。
- 三层里唯一权威的是 L3，而 L3 的这条检查在**建段之前**（`context.h:1966` 在
  建段循环 `:2142` 之前），所以缺密钥不会留下任何 `/dev/shm` 残留——这点是对的。

### 5.5 通道 payload 与 `sizeof(T)`：四段接力，没有一段负责"相等"

这是五个嫌疑里唯一**没有单一答案**的。实测（S8、S14、S15、S17）：

```
S8a 图声明 Wire16（16 B），不传访问清单
    L1                     : W:W_TYPE_UNCHECKED ×2          ← 只警告"没校验"
    L3                     : OK (built)
S8b 严格 Build，代码侧声明 Wire8（8 B）
    L3                     : E:E_CONTEXT_TYPE_MISMATCH + 两条 W_TYPE_UNCHECKED

S14 16 B headerless 通道：publish(16) / publish(8) / publish(17)
    publish16=kOk(0) publish8=kOk(0) publish17=kPayloadTooLarge(1)
    borrow=kOk(0) len=16
S17 先发 16 B 0x11，再发 8 B 0x22，读回来：
    len=16 head=111111 tail=111111       ← 第二次短写根本没生效在 8..15
```

谁来保证"payload 与 `sizeof(T)`"？**每个环节各保证一件事，没有一环保证"这次写的就是
`sizeof(T)` 个字节"**：

| 环节 | 保证什么 | 在哪 |
|---|---|---|
| 建图 | `ChannelSpec::type.size == payload_bytes`（图自洽） | L1 `deployment.h:1911` |
| 编译期 | `T` 可零拷贝、`alignof(T) ≤ 64`、`KEEL_WIRE_TYPE(T, desc)` 让 `desc.size == sizeof(T)` | `ports.h:47` ①–③ |
| 严格 Build | `PortAccess::type`（哈希+尺寸）vs 图的 `ChannelSpec::type` | L3 `context.h:2050-2080` |
| Bind 期 | `payload_bytes == sizeof(T)`（容量相等） | `ports.h:426`、`:439` |
| 运行期 | `Borrow` 到的槽位字节数 `== sizeof(T)`；`Loan` 的 `capacity == sizeof(T)` | `context.h:1619`、`ports.h:640-650` |
| 运行期 | `len ≤ payload_bytes`（**只有上界**） | `channel.h:707-719`、`:966` |

缺的那一格是：**"每一帧实际写进槽位的字节数 == 槽位大小"**。

- 无 header 的通道（默认 `header: false`）**线上没有长度字段**：
  `Borrow` 对 `kNone` 通道"按既有语义填 `slot_bytes`"（`channel.h:1318`），
  读侧拿到的是整槽 16 B，而写侧只写了 8 B。实测 S17 里 8..15 就是上一帧的残字节。
- 带 `header: true` 时长度在帧头里，读侧按 `payload_len` 截断/校验（`channel.h:1356`），
  于是"短写"变成合法的变长消息——语义上没问题，但这时 `payload_bytes` 是上限而不是
  消息大小，"payload == sizeof(T)" 就不再是契约。
- 类型化端口（`ports::OutputPort<T>::Publish`）走 `PublishEx(&value, sizeof(T))`，
  天然满足"写满"；**裸 `Publisher::Publish(data, len)` 才有这个口子**。

> 判定：**层间空隙 V1**（§6.1）。修在 L4：`!header && auth==none` 时要求
> `len == payload_bytes`，否则返回新的 `kPayloadSizeMismatch`；或强制"要变长就开 header"。

---

## 6. 三类问题清单

### 6.1 层间空隙：4 处，覆盖 6 个判据

按"有没有任何一层会拒绝它"分三档。

#### V1（绝对真空）每帧实际长度 == 槽位大小

- **没有任何层检查**：L1 不知道每次写多少；L2 不管；L3 只管容量与声明类型；
  L4 只查上界。
- 证据：S14/S17（§5.5）。
- 影响：短写不报错，读侧把上一帧的尾部当成本帧数据（实测 `tail=0x11`）。
- 该补：**L4** `Publisher::PublishEx`。L1 补不了（它没有"每次写多少"的信息）。

#### V2（绝对真空）`watchdog.timeout_ns`

- 四层都不看。`GraphSpec::WatchdogSpec{enabled, timeout_ns, fatal_after}` 可以
  `enabled: true` + `timeout_ns: 0`，`runtime.h:2281-2283` 会把它原样传给
  `Watchdog(names, 0, fatal_after)`；而 `health.h:42` 的既有语义是
  **"timeout_ns == 0：每次 Check() 都算超期，哪怕刚刚 Beat 过"**。
- 影响：一个漏写 `timeout_ns` 的 `watchdog:` 块会让所有组件立刻"超期"，
  `fatal_after` 次后全 `kFatal`——健康系统变成误报机器，而加载期一句提示都没有。
- 该补：**L1**：`enabled` 时 `timeout_ns > 0`，且建议 `timeout_ns ≥ max(period_ms)`。

#### V3（有层拒绝，但无稳定码）组件 `process` 为空

- 实测 S12：`process: ""` 的图 L1 全绿；`Context::Build("p")` 报
  `E_CONTEXT_UNKNOWN_PROCESS`（因为 `""` 也在进程表里，`p` 反而找不到）；
  `Context::Build("")` 报 **`Context::Build: process_name 不能为空`——没有码**
  （`context.h:1854`）。
- 影响：全树唯一一处"错误诊断没有稳定码"（其余 99 条都有）。CI 想按码过滤会漏掉它。
- 该补：**L1** 新增 `E_COMPONENT_NO_PROCESS`；**L3** 给空进程名补
  `E_CONTEXT_EMPTY_PROCESS`。

#### V4（检查存在，但零出厂调用方）服务时序三条

`graph.h` 里有三条服务调用的时序判据，**全部只活在 `NodeSpec` 世界**，
而整棵树没有 `GraphSpec → NodeSpec` 的转换器（`BindServiceCalls` 只在
`tests/service_graph_test.cc` 里被调用）：

| 判据 | 码 | 生产路径上谁执行 |
|---|---|---|
| `timeout_ns <` 调用方周期 | `E_GRAPH_SERVICE_TIMEOUT` | **没人**（S9：L1/L2a/L3 全绿） |
| 服务端周期整除调用方 | `E_GRAPH_SERVICE_PERIOD` | **没人** |
| 服务端相位严格更早 | `E_GRAPH_SCHEDULE_INCONSISTENT`（`Runnable`） | **没人** |

- 其中"timeout < 调用方周期"在**生产路径上有真实后果**：`Scheduler` 是每组件一条线程，
  一次 `Call` 超时会把整拍吃掉（`context.h` 的 `Call` 文档与 `graph.h:38-49` 都这么说）。
  L1 明明有 `ServiceSpec::timeout_ns` 和 client 组件的 `period_ms`，却不判。
- 另两条（周期整除、相位更早）只对 `GraphRunner` 模型成立；生产用的 `Scheduler`
  没有相位概念，所以它们**不需要**补——但文档必须说清"这是 GraphRunner 专属规则"，
  否则读者会以为部署图被这三条保护着（[docs/27 §8](27-context.md) 与
  [docs/28 §5.1](28-graph.md) 现在就给人这种印象）。
- 该补：**L1** 判 `timeout_ns < 调用方周期`；另外两条在文档里标注为模型专属。

> 另外还有一个"图里能表达、但只影响运行期表现"的项：`GraphSpec::transport` 的
> udp 地址、`lease_timeout_ns`、`poison_after` 都没有任何校验。它们不是"契约"而是
> "调参"，本文不计入空隙。

### 6.2 重叠但判据/码不一致：9 处

按"不一致"的性质分五类：**判据真的不同**（D1/D2/D5）、**判据相反**（D8）、
**判据相同但码不同**（D3/D4）、**口径或严重度不同**（D6/D7）、**三层互补无权威**（D9）。
其中 D1/D2/D5/D8 会真的"一层放过、一层拒绝"。

#### D1 核号上界：L1 `[0,4096)` vs L2a `[0,core_count)`

- 会"一层放过一层拒绝"：`core=4095` 在 16 核机上 L1 放、L2a 拒（S5a）。
- `core=5000` 两层都拒，但报**两个不同的码**（S5c）。
- 判据本身都不是错的（离线 vs 宿主），错的是**两个判据没有在同一个入口里合起来用**。

#### D2 环：L1 的边集 ⊃ L2b 的边集

- 会"一层放过一层拒绝"：S3（纯通道环）L1 报 `E_CYCLE`，L2b 报 OK；
  S4（服务环）L1 报，L2b 只写 `calls` 时也报 OK。
- 详见 §5.2。这是**最容易被用户读成"同一个检查"的一对码**，因为两个码的名字都以
  CYCLE 结尾，文档还说它们"同一口径"。

#### D3 多发布者：同判据、两个码、L3 不抑制

- S2/S19：`E_MULTI_PUBLISHER` 与 `E_CONTEXT_MULTI_WRITER` 同时出现。
- 与 many 的处理**相反**（many 的 L3 码被守卫成死码）。同一份代码里两种约定。

#### D4 many：L3 的码是死码

- 判据一致（好事），但 `E_CONTEXT_MANY_UNSUPPORTED` 在正常路径上永远不输出。
- 影响：如果有人按"码清单"审计覆盖率，会把它算成"层 3 也查 many"，
  实际它只是防 L1 规则被删的守卫。**码存在 ≠ 检查存在**。

#### D5 CPU 利用率：L1 的"同进程压一核"口径 vs L2a 手里的绑核事实

- 实测 S18：8 个组件各 50%（5 ms / 10 ms），**每个绑一颗不同的核（0..7）**。
  L1 报 `E_CPU_OVERRUN`（400% > 90%），L2a 什么都不报。
- 后果：一张在 8 核上完全跑得开的图，会被 `doctor`/CI 判死；而 CI 没有别的办法
  知道它其实有绑核。这是**保守口径造成的误拒**（不是漏报），比漏报更容易被发现，
  但同样是"同一张图两层结论相反"。
- 修法二选一：L1 在"组件全部有执行器绑核"时按核聚合；或把 `E_CPU_OVERRUN` 在
  有执行器声明时降级为 warning 并让 L2a 复算。

#### D6 服务超时：L1 只警告 0，L2b 拒绝 ≥周期

- 同一字段 `ServiceSpec::timeout_ns`，一层是 warning（`W_SERVICE_TIMEOUT_DEFAULT`），
  另一层是 error（`E_GRAPH_SERVICE_TIMEOUT`），而 error 那层没接线（§6.1 V4）。
- 用户视角：`timeout_ns: 0` 只看到一条黄色警告，`timeout_ns: 20000000`（≥周期）
  在部署路径上**一条都没有**。

#### D7 DL 带宽：L1 按"单执行器"判 error，L2a 按"单核和"判 warning

- L1：`deadline_runtime_ns > deadline_period_ns` → `E_EXECUTOR_DEADLINE`
  （"内核一定拒"）。L2a：同一颗核上 `Σ runtime/period > 100%` →
  `W_EXECUTOR_DEADLINE_CORE_BW`（"runtime 是上界不是需求"）。
- 两个判据在物理上是同一件事（这颗核排不下），**粒径不同（一个执行器 vs 一颗核）
  且严重度不同（error vs warning）**。于是"两个 DL 执行器各 60%、绑同一颗核"这张图
  能过 L1、只拿到一条 L2a 警告、照常启动，然后稳定丢周期。
- 这不是算错，是**同一个词"带宽"在两层的判据不同**；`docs/66 §11.3` 有论证，
  但读者要同时读两份代码才能回答"这张图到底会不会被拒"。

#### D8 跨进程服务调用：L1 明确放行，L2b 一律拒绝

- L1：跨进程服务边**入环检测**，但本身不报错（`deployment.h` 文件头：本层仍然把
  跨进程服务边算进环检测——"本层看的是整张图……宁可报出来让人判"）。
- L2b：`E_GRAPH_CROSS_PROCESS`（"Call() 阻塞，本地相位排不到远端节点"），S16 实测。
- 同一张图：`Validate` 说 OK，`BuildSchedule` 说不行。两句话各自都对——
  一个对 `Scheduler` 模型（每组件独立线程，跨进程服务能跑），一个对 `GraphRunner`
  模型（单线程相位，跨进程没有相位可排）。**但没有一处文档告诉用户"你用的是哪个模型"**。
- 另外 L2b 自己的检查只做了一半：只拒"本地 caller → 远端 server"，
  "远端 caller → 本地 server"被 `graph.h:611` 的 `if (local[i] == 0) continue;`
  静默跳过（S11 = OK，S16 = error）。

#### D9 类型：三层各查一段（互补，但没有单一权威）


| 层 | 比什么 | 能挡住什么 |
|---|---|---|
| L1 | 图内 `type.size == payload_bytes` | 建图时两个数写岔 |
| L3 | 代码 `PortAccess::type` vs 图 `ChannelSpec::type`（哈希+尺寸） | 代码与图不是同一个类型（含同尺寸换序） |
| Bind | `payload_bytes == sizeof(T)` | 类型化端口与通道尺寸不符 |
| L4 | `sizeof(T) == type.size`、`layout_hash`、实际槽位字节数 | 从别处接管的裸句柄/段布局不符 |

这一组**不是错**，是"没有单一权威"：`layout_hash` 只在 L3 与 L4 的 `Get<T>` 路径上比，
裸 `Publish`/`Subscribe()->Read()` 路径上没有任何一层比 `layout_hash`。
`docs/27`/`docs/65` 把它写成"两层类型契约（Build 期 + 运行期）"，实际是四段。

### 6.3 层间矛盾：4 处（error / warning / 不管）

| # | 检查项 | L1 | L2a | L2b | L3 | L4 |
|--:|---|---|---|---|---|---|
| X1 | 多发布者 | **error** | 不管 | 不管 | **error ×2** | 不管 |
| X2 | DL 单核带宽 | **error**（单执行器 runtime>period） | **warning**（单核和 >100%） | 不管 | 不管 | 稳定丢周期 |
| X3 | 跨进程服务调用 | **不管**（明确放行） | 不管 | **error** | 不管（能装配） | 能跑 |
| X4 | 服务超时 ≥ 周期 | **不管**（只警告 0 值） | 不管 | **error**（未接线） | 不管（能装配） | 超时吃掉整拍 |

- **X1**（= D3）严格说不是"error vs warning"而是"error vs error×2"，但它是最容易让用户困惑的
  一条：同一根因两个码，且两个码的处置建议不同（一个说用 Merger，一个只说要拆通道）。
- **X2**（= D7）是真正的三态不一致：`runtime > period` 在 L1 是 error（"内核一定拒"），
  `Σ runtime/period > 100%` 在 L2a 只是 warning（"runtime 是上界不是需求"）。
  两个判断在物理上是同一件事（这颗核排不下），严重度却不同。设计者在
  `docs/66 §11.3` 做了论证，但**同一个词"带宽"在两层的判据不同**会让"为什么这张图
  能启动"变成一个需要读两份代码才能回答的问题。
- **X3**（= D8）是设计选择撞上模型边界：L1 的注释明确说"本层看的是整张图，环跨两个进程的
  线程，宁可报出来让人判"，而 L2b 的注释说"跨进程同步调用一律拒绝"。同一张图，
  两层给出相反的结论；在 `Scheduler` 模型里 L1 对、在 `GraphRunner` 模型里 L2b 对。
- **X4**（= D6）是"warning vs error，而 error 那层不可达"。

> 6.2 与 6.3 是同一批现象的两个切面：6.2 按"判据差在哪"分类，6.3 按"三态（error /
> warning / 不管）差在哪"分类。所以 X1–X4 都能在 6.2 里找到对应项，反过来不成立
> （D1/D2/D5/D9 不是 error/warning 的三态问题）。**两节不做加总。**

---

## 7. 四层的分工设计对不对

### 7.1 对的部分（不该改）

1. **L1 可离线、可跨机**是这套设计最重要的决定，也是它唯一不可替代的价值：
   CI 用 2 核容器校验 8 核产线图是常规用法，把"核号是否存在"塞进 L1 会让这张图
   永远过不了。[docs/59](59-deploy-cores.md) 的论证成立，实测 S5 也复现了这个分层。
2. **L3 无条件复用 L1**（`BuildImpl` 第一行）而不是重写一份规则，是整棵树里
   最正确的一条契约：不存在"两层判据漂移"的可能。实测每一行的 L3 输出都包含
   L1 的全部诊断。
3. **L3 的检查时机在建段之前**：密钥、读者容量、访问清单、类型都在
   `Publisher::Create` 之前判完，缺密钥/错类型不会留下 `/dev/shm` 残留（实测 §5.4）。
4. **L4 对零拷贝路径是 fail-closed 的**：`Get<T>` 在"通道没声明类型"时直接拒绝
   （S15 第 1 行），而不是拿 `sizeof(T)` 硬解释；`Loan` 容量不符就丢弃不发布。

### 7.2 不对的部分（三个结构缺陷）

**① "层 2"名不副实。** 任务书（和本文 §3）把层 2 写成
`BuildExecutorPlan` / `graph::BuildSchedule` 两个入口，但它们在树里的地位差一个量级：

- `BuildExecutorPlan` 被 `BuildSchedulePlan → BuildLaunchPlan → keel-run` 包了，
  有出厂调用方，**但它只查执行器**（4 个码，2 个是 warning）。
- `graph::BuildSchedule` **没有任何出厂调用方**。它需要 `vector<NodeSpec>`，而整棵树
  没有 `GraphSpec → NodeSpec` 的转换器；`BindServiceCalls` 这个"唯一映射"只在测试里用。

所以"四层"在真实链路上是：**L1（全图）→ L2a（只执行器）→ L3（=L1+装配）→ L4**，
L2b 是一套**平行模型**（`GraphRunner`）的校验器，不是部署图的第二道闸。
[docs/28 §6](28-graph.md) 已经诚实写了"与 `Context` 的关系：目前没有接"，
但错误码表与 [docs/27 §8](27-context.md) 又用"两层"的口吻描述环检测，读起来像已经接了。

**② L1 与 L3 之间没有"谁拥有判据"的约定。** 三条同族规则三种处理：

| 规则 | L1 | L3 | 关系 |
|---|---|---|---|
| `many` | error | error（守卫成死码） | 有约定：L3 只兜底 |
| 多发布者 | error | error（无守卫） | 没约定：重复报 |
| 读者容量 | 不查 | error | 没约定：明明能在 L1 判 |

判据该归谁其实有一条简单准则：**只依赖 `GraphSpec` 的归 L1，需要段/密钥/代码清单的
归 L3**。按这条准则，`subscribers ≥ 订阅组件数` 应该在 L1（它是纯图数据），
`many`/多发布者应该在 L1 唯一拥有、L3 只保留一个**永不与 L1 同时触发**的兜底。

**③ L1 里有两处"判据选错了口径"，一严一松。**

- 严错了：`E_CPU_OVERRUN` 假设"同进程所有组件压一颗核"，完全不看 `executors`
  的绑核声明（S18 实测误拒）。
- 松错了：`subscribers` 与实际订阅数、`process` 非空这两条纯静态判据不在 L1，
  要等到装配才知道（S7、S12）。

这说明 L1 的"纯静态"边界是**按实现方便**划的，不是按"信息是否可得"划的。

### 7.3 该补在哪层（按优先级）

| 优先 | 补什么 | 补在哪 | 为什么是这一层 | 代价 |
|---:|---|---|---|---|
| P0 | `subscribers ≥ 实际订阅组件数`（静态） | **L1** | 全部数据在 `GraphSpec` 里，没有任何宿主/段依赖；现在只有装配期才知道，CI 看不见 | 约 15 行 + 1 条用例 |
| P0 | `component.process` 非空 + 稳定码；L3 空进程名补码 | **L1**（新码）+ L3（补码） | 同上；现在全树唯一一处无码错误 | 约 10 行 |
| P0 | `Publish` 在 `!header && auth==none` 时要求 `len == payload_bytes` | **L4** | L1 没有"每次写多少"的信息，只能在写侧拒 | 约 10 行 + 新 `PublishStatus` |
| P1 | 把 `BuildExecutorPlan` 接进 `keel-cli doctor`（或让 doctor 明确报"未查宿主事实"） | **L2a → doctor** | doctor 是唯一能对用户自己的图做离线检查的入口；现在它对核号越界打印"全部通过" | 约 30 行（host 探测已有 `QueryExecutorHost`） |
| P1 | `ServiceSpec::timeout_ns <` 调用方周期 | **L1** | L1 同时有 `timeout_ns` 与 client 的 `period_ms` | 约 10 行 |
| P1 | `E_CONTEXT_MULTI_WRITER` 加 `HasErrorCode` 守卫（与 many 同款） | **L3** | 判据归 L1，L3 只兜底 | 3 行 |
| P2 | `watchdog.timeout_ns > 0` 且 ≥ `max(period_ms)` | **L1** | 纯图数据 | 约 10 行 |
| P2 | 跨进程同步调用的反向（远端 caller → 本地 server）也报 `E_GRAPH_CROSS_PROCESS` | **L2b** | `graph.h:611` 的 `if (local[i]==0) continue;` 把检查挡在门外 | 5 行 |
| P2 | 文档：`docs/28 §5.1` 的"两层环检测同一口径"改成"只对服务边同口径；通道边只有 L1 看得见" | 文档 | 现在这句话实测为假 | 1 段 |
| P3 | `E_CPU_OVERRUN` 在有执行器绑核时按核聚合 | **L1 或 L2a** | 需要一个"跨层口径"的决定，不是纯改代码 | 设计决策 |

**不建议补的**：`E_GRAPH_PERIOD_NOT_HARMONIC` 与"服务端相位严格更早"。
它们只对 `GraphRunner` 模型成立，生产用的 `Scheduler` 没有相位；补进部署路径
等于给一个不存在的执行模型加约束。**该做的是在文档里标注模型边界**，不是加检查。

### 7.4 一句话回答"分工设计对不对"

**方向对，完备性不够。**

- 对的地方：四档（离线 / 宿主 / 装配 / 运行期）的切分与"L3 复用 L1"是正确且少见的
  严谨设计；L1 的 58 条码覆盖了部署图里几乎所有**静态**矛盾。
- 不够的地方：**层 2 只接线了一半**（执行器），相位模型是平行世界；**5 个判据落错了层**
  （3 个该在 L1 的落到 L3/未接线层：`subscribers` 容量、`process` 非空、
  `timeout < 周期`；1 个该在 L4 的没人做：发布长度相等；1 个口径选错：CPU 利用率）；
  **同一根因在两层有两个码**（多发布者）。
- 如果只能改三处：把 `subscribers` 容量与 `process` 非空移进 L1（补住 CI 的洞）、
  把 `BuildExecutorPlan` 接进 doctor（补住宿主事实的洞）、给 `PublishEx` 加长度相等检查
  （补住唯一一处运行期真空）。这三处补完，四层才算"没有真空、没有反向结论"。

---

## 8. 复现

远端快照 `/tmp/keel-audq`（`scripts/remote.ps1 -Target x86 -Dir /tmp/keel-audq -Push -Fresh`）。
探针不在仓里（本轮只允许写 `docs/86-*`），它在快照的 `build/audit_probe.cc`；
重建方式：

```bash
# 1) 探针（只调公开 API；Run() 依次跑 L1 / L2a / L2r / L3）
g++ -std=c++17 -O1 -Wall -Wextra -Iinclude build/audit_probe.cc src/pal/*.cc \
    -lpthread -ldl -o build/audit_probe
./build/audit_probe            # 场景 S1..S19，每行一个层

# 2) 工具级对照（真机 16 核）
g++ -std=c++17 -O1 -Iinclude tools/keel_cli.cc src/pal/*.cc src/capi.cc src/capi_param.cc \
    -lpthread -ldl -o build/keel-cli
g++ -std=c++17 -O1 -Iinclude tools/keel_run.cc src/pal/*.cc src/net/udp_transport.cc \
    -lpthread -ldl -o build/keel-run

./build/keel-cli doctor --config build/core_out.yaml                 # 退出 0，"全部通过"
./build/keel-run --config build/core_out.yaml --print-plan          # 退出 3，E_EXECUTOR_CORE_OUT_OF_RANGE
./build/keel-cli doctor --config build/auth.yaml                    # 退出 0，⚠️ 通道安全开关
./build/keel-run --config build/auth.yaml --seconds 1               # 退出 4，E_CONTEXT_AUTH_KEY_MISSING
./build/keel-run --config build/auth.yaml --seconds 1 \
    --auth-key-file build/keys.txt                                 # 退出 0，102 帧
```

`build/core_out.yaml` 只有 1 个组件 + 1 个 `cores: [4095]` 的执行器；
`build/auth.yaml` 是 `source → scan(auth: mac64) → sink`。

场景与本文小节的对应：

| 场景 | 构造 | 用在哪 |
|---|---|---|
| S1 | `many=true`，1 发布者 | §5.1 |
| S2 | `many=false`，2 发布者 | §5.1、§6.3 X1 |
| S3 | 纯通道环 | §5.2、§6.2 D2 |
| S4 | 服务环（服务边 + 通道边） | §5.2 |
| S5a/b/c | `cores:[4095]` / host=0 / `cores:[5000]` | §5.3、§6.2 D1 |
| S6 | `auth: mac64` 无密钥环 | §5.4 |
| S7 | `subscribers: 1`，2 个订阅组件 | §6.1、§7.3 |
| S8 | 图声明 16 B 类型，代码侧声明 8 B | §5.5 |
| S9 | `timeout_ns=20 ms`，调用方 10 ms | §6.1 V4、§6.2 D6 |
| S10 | 生产 25 ms / 消费 10 ms | §6.1 V4 |
| S11 | 跨进程服务（caller 远端） | §5.2、§6.3 X3 |
| S12 | 组件 `process: ""` | §6.1 V3 |
| S13 | wcet 20 ms / period 10 ms | §4.4 第 35 行 |
| S14/S17 | 16 B headerless 通道短写 | §5.5、§6.1 V1 |
| S15 | `Get<Wire8>` / `Get<Wire16>` | §5.5、§7.1 |
| S16 | 跨进程服务（caller 本地） | §5.2 |
| S18 | 8×50%，各绑一核 | §6.2 D5 |
| S19 | `many=true` + 2 发布者 | §5.1、§6.2 D3 |

---

## 9. 顺带发现（不属于三类问题，但值得记）

1. **`runtime.h:1875` 的注释写错了码名**：`SinkComponent` 的注释说"上游调下游会和
   '上游先跑'的通道边成环，deploy::Validate 会报 `E_GRAPH_CYCLE`"。`deploy::Validate`
   只报 `E_CYCLE`；`E_GRAPH_CYCLE` 是 `graph.h` 的码。这正是 §5.2 那对码被混用的证据。
2. **`doctor` 的 auth 文案过期**（§5.4）：说 `keel-run` 不注入 `auth_keys`，
   实际 `--auth-key-file` 早就有了。
3. **`context.h:1854` 是全树唯一一处无稳定码的失败路径**（99 条码都有码）。
4. **`E_EXECUTOR_CORE_OUT_OF_RANGE` 在 `core_count == 0` 时静默跳过**，而调用方
   无法区分"查过没问题"与"没查"（S5b）。建议 `ExecutorPlan` 带一个
   `host_facts_known` 标志，或让 `keel-run --print-plan` 打印"核数未知，未核对绑核"。
5. **`keel-cli doctor` 打印的"15 个稳定错误码"**是 CLI 自己的计数，与
   `deployment.h` 实际 58 条不符（它只数了 doctor 会触发的子集）。数字写死在文案里，
   会随源码漂移。

---

## 10. 待办（给下一轮）

1. **本文没有进 `docs/00-index.md`**：本轮只允许写 `docs/86-audit-contracts.md`，
   索引行需要补一行（第 86 行，验证状态按"纯审计"记）。`python tools/check_docs.py .`
   不会因此报错（它只查断链/围栏/表格），但 §0 的人肉规则要求补齐。
2. §7.3 的 P0 三项是可以一个下午做完的；做完之后这张矩阵的"空隙"列应该只剩
   V2（watchdog）与 V4（服务时序）。
3. 本文的探针应当进 `tests/`（例如 `tests/deploy_layers_test.cc`），把 19 个场景
   钉成断言——**"某层报什么码"目前只有本文一次性验证，没有任何回归保护**。
