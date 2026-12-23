# 59 · 部署层的执行器（绑核 / 调度策略 / 线程栈）

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证（x86 全量 ctest，见 §10）。
> 最后同步：2026-12-16。
> 入口：`include/keel/deployment.h`（`ExecutorSpec` / `ExecutorHost` / `ValidateExecutors` /
> `BuildExecutorPlan` / `ScheduleBinding`）、`include/keel/executor_plan.h`
> （`QueryExecutorHost` / `ToScheduleConfig` / `BuildSchedulePlan`）、
> `include/keel/yaml.h`（`executors:` / `component_executor:` / `components[].executor`）。
> 测试：`tests/deploy_cores_test.cc`（`ctest -R deploy_cores_test`，146 项断言）。
> 相关：[02 API](02-api.md)（"同一份图多种部署"的原始需求）、[60 profiles](60-profiles.md)
> （多套参数的选择层）、[56 服务声明](56-service-spec.md)（同一套分层方法的先例）、
> [01 架构 §5.3](01-architecture.md)（加载期校验项）、
> [40 YAML](40-yaml.md)（解析器本身）。

---

## 1. 为什么需要这一层

在本次改动之前，`GraphSpec` 里没有任何字段能描述"这个组件跑在哪颗核上、用什么调度
策略"。`config.h` 与 `yaml.h` 都明确拒绝 `cores` / `executors`（"设计稿字段，当前
GraphSpec 没有对应结构"），`docs/02-api.md` §"同一份图多种部署"因此**没有载体**：

| 后果 | 具体表现 |
|---|---|
| 绑核只能写死 | `ScheduleConfig::core` 只能在代码里逐条赋值；开发机（不绑核）、测试机（绑核）、产线（独占核 + SCHED_FIFO）必须改代码重新编译 |
| 加载期看不见部署意图 | `Validate` 只能校验"通道/组件/周期/池/环"；核号写错到运行期才发现（`sched_setaffinity` 失败降级成"没绑上"，静默） |
| 两个执行器抢同一颗核无人发现 | 隔离性（`isolated`）在运行期表现为"性能不如预期"，而不是一条加载期错误 |
| 栈/优先级/nice 没有出处 | 线程栈必须写在 `pthread_create` **之前**的 `pthread_attr_t` 里，部署图里没有字段就只能散落在代码里 |

结论：**执行器必须是部署层的一等公民**，与 `ChannelSpec` / `ComponentSpec` /
`ServiceSpec` 平级。字段照设计稿（`docs/01-architecture.md` §5.3）落地：

```cpp
struct ExecutorSpec {
    std::string name;
    std::string type = "thread";   // thread | isolated | pool
    std::vector<int> cores;        // 空 = 不绑核
    std::string policy = "other";  // other | fifo | rr
    int priority = 0;              // sched_priority，仅 fifo/rr 有意义
    size_t stack_kb = 0;           // 0 = 平台默认（核算时按 8192 KiB）
    int nice = 0;                  // -20..19；0 = 不改
};

struct GraphSpec {
    // ... 既有字段
    std::vector<ExecutorSpec> executors;                    // 执行器声明
    std::map<std::string, std::string> component_executor;  // 组件 → 执行器名
};
```

设计稿里的 `threads: 4` 被**刻意省掉**：`Scheduler` 是"每组件一条线程"，没有线程池，
一个 `threads` 字段在这里既无法执行也无法校验（见 §4.2）。多出来的核用 `pool` 表达。

### 1.1 为什么是"组件 → 执行器"而不是"执行器里列组件"

组件是图的骨架（`components` 已经在那里），执行器是附加属性。反过来写会让"组件属于
哪个执行器"散落在多份列表里，删一个组件要同时改两处；而 `std::map` 在结构上就保证了
**一个组件最多命中一个执行器**（重复声明表达不出来，YAML 的重复键另有报错）。

---

## 2. 校验分两层（本文最重要的约定）

```
        graph.executors + graph.component_executor
                        │
     ┌──────────────────┴───────────────────┐
     │                                      │
层 1  Validate / ValidateExecutors      层 2  BuildExecutorPlan(graph, host)
     纯静态、与宿主无关                    需要宿主事实（核数 / 有无 CAP_SYS_NICE）
     可离线跑：keel analyze / CI           只能在装配前跑
     │                                      │
     └──────────────┬───────────────────────┘
                    │
         ExecutorPlan{bindings, diagnostics}
                    │
        executor_plan.h: ToScheduleConfig / BuildSchedulePlan
                    │
            std::vector<keel::ScheduleConfig>  →  Scheduler
```

| 层 | 入口 | 知道什么 | 查什么 | 错误码 |
|---|---|---|---|---|
| **层 1** | `deploy::Validate(graph)`（内部调 `ValidateExecutors`） | 只有 GraphSpec | 名字非空/不重名、`type`、`policy`、`priority` 与 policy 的相容性、`nice` 区间、`stack_kb` 区间、核号静态上界、同一执行器内重复核、`isolated`/`thread` 的核数、**跨执行器核冲突**、`component_executor` 引用是否悬空 | `E_EXECUTOR_*`（除 `CORE_OUT_OF_RANGE`）、`W_EXECUTOR_UNUSED` |
| **层 2** | `deploy::BuildExecutorPlan(graph, host)` | GraphSpec + `ExecutorHost{core_count, privileged}` | 核号 **>= 宿主逻辑核数**、请求 `fifo`/`rr` 但无 `CAP_SYS_NICE` | `E_EXECUTOR_CORE_OUT_OF_RANGE`、`W_EXECUTOR_FIFO_UNPRIVILEGED` |
| **映射层** | `keel::BuildSchedulePlan(graph, host)` | 绑定 + `ScheduleConfig` 的形状 | **无**：`rr` / `nice` / `stack_kb` 全部有落点（docs/66） | ——（原先的 `W_EXECUTOR_UNSUPPORTED` 已无生产者） |

### 2.1 为什么核号越界**不能**在 `Validate` 里查

这是本设计里唯一"必须分层"的地方，值得单独说清：

1. **`Validate` 被要求可离线、可跨机**。CI 上用 2 核容器校验一张 8 核产线图是常规
   用法。若把"图里引用了 core 3"判成错误，这张图在任何小于 4 核的机器上永远校验不过。
2. **反过来更糟**：在 `Validate` 里"按本机核数放宽"，等于让校验结论取决于在哪台机器
   上跑——同一个提交在两台机器上一个绿一个红，是最难排查的一类 CI 失败。
3. **运行期本来就会兜底**：即使校验放过了越界核号，`sched_setaffinity` 会返回 `EINVAL`
   并降级成"没绑上"（`scheduler.h` 的既有语义，`core_actual = -1`）。所以层 2 漏报
   不会静默，只是晚一步。

因此 `ExecutorHost::core_count` 有**三态**语义：

| `core_count` | 含义 | 行为 |
|---|---|---|
| `> 0` | 已知宿主核数 | 核号 `>= core_count` → `E_EXECUTOR_CORE_OUT_OF_RANGE` |
| `0` | 探测不到（受限容器 / `hardware_concurrency()` 返回 0） | **跳过**上界校验，不因探测失败而拒绝整张图 |
| `privileged` | 能否设 `SCHED_FIFO`/`SCHED_RR` | `false` → 请求 `fifo`/`rr` 只发警告，不阻断 |

`tests/deploy_cores_test.cc` 的 `TestCoreOutOfRangeIsBuildOnly` 把这条分层直接钉住：
同一个 `GraphSpec`（`cores: [99]`），`Validate` 必须**零 error**，而
`BuildExecutorPlan(graph, {core_count=4})` 必须报 `E_EXECUTOR_CORE_OUT_OF_RANGE`。

### 2.2 为什么"非 root 请求 FIFO"是警告而不是错误

与 `include/keel/pal/rt.h` 文件头的"失败不致命"是同一约定：实时策略是**尽力而为**的
部署意图。非 root 的开发机上同一份图必须能跑起来，只是达不到实时性。把它变成启动
失败，等于要求开发者用 root 跑测试——那会让人关掉整条校验。

警告文案里带上了补救办法：`root` 或 `setcap cap_sys_nice+ep`。真机上这条警告是否出现
只取决于 `geteuid()`，两种结果都正确（测试按 `QueryExecutorHost().privileged` 断言）。

### 2.3 核冲突的判据

**一个核被 >= 2 个执行器绑定，且其中至少一个是 `isolated`** → `E_EXECUTOR_CORE_CONFLICT`。

- `isolated` vs `isolated`：显然冲突（两者都宣称独占）。
- `isolated` vs `thread`/`pool`：**也算冲突**。隔离的全部价值就是"这颗核只跑我"，
  与别的执行器重叠时隔离性不成立；只查 `isolated`-`isolated` 会放过最常见的那种写法
  （"我给它 isolated 了，但我忘了 pool 里还写着这个核号"）。
- `thread` vs `thread` 共用一颗核：**合法**，内核会分时。这是常见配置（两个低频组件
  共享一颗核），报错会让校验变成噪音。

同一个执行器的 `cores` 里重复列同一颗核是另一条错误（`E_EXECUTOR_CORE_DUPLICATE`）：
它会让 `pool` 的轮转命中顺序依赖列表长度（`[2,2,3]` 与 `[2,3]` 行为不同）。

---

## 3. `Validate` 里新增了什么（以及为什么不会误伤既有图）

`Validate` 的第 2.6 段调用 `ValidateExecutors(graph, graph.executors)`。由于每条检查都
从 `executors` / `component_executor` 出发，**两个字段都为空时它一条诊断都不产生**——
这就是既有 370 项 `config_test`、254 项 `yaml_test` 与全部 `deployment_test` 用例
完全不受影响的原因（`tests/deploy_cores_test.cc` 的 `TestNoExecutorNoDiagnostics`
把这条不变量单独钉了一次）。

`ValidateExecutors` 是公开函数，单独暴露的理由：`profiles` 那一层有**没被选中**的
执行器集合，也需要在解析期校验（写错的 profile 不该等到切过去才发现），传进来即可，
不必构造假的 `GraphSpec`。

---

## 4. `ExecutorSpec` → `ScheduleConfig` 的映射

映射函数在 `include/keel/executor_plan.h`：
`keel::ToScheduleConfig(const deploy::ScheduleBinding&)`，整张图的入口是
`keel::BuildSchedulePlan(graph, host)` → `SchedulePlan{configs, bindings, diagnostics}`。

### 4.1 字段对照

| `ExecutorSpec` / `ComponentSpec` | `ScheduleConfig` | 规则 |
|---|---|---|
| `component_executor` 的键（组件名） | `name` | 组件名即统计名 |
| `ComponentSpec::period_ms` | `rate_hz` | `1000 / period_ms`（组件周期就是线程节拍） |
| `cores` + `type` | `core` | 见 §4.2；`-1` = 不绑核 |
| `policy`（`other`/`fifo`/`rr`） | `policy` | 如实映射；`rr` 就是 `SCHED_RR`（见 docs/66 §3） |
| `policy == "fifo"/"rr"` + `priority` | `priority` | 如实映射（`1..99`） |
| `policy == "other"` | `priority = 0` | 不提升优先级 |
| `ComponentSpec::wcet_us` | `budget_ns` | `wcet_us × 1000`；`0` = 不限制 |
| `nice` | `nice` | 只有 `other` 有效；`fifo/rr` + 非零 nice 是错误（`E_EXECUTOR_NICE_CONFLICT`） |
| `stack_kb` | `stack_kb` | 走 `pthread_attr_setstacksize`，**创建期**生效 |
| `type`（`isolated`/`pool`） | —— | 只影响 §4.2 的选核，不进入 `ScheduleConfig` |

> `nice` / `stack_kb` 两行（以及 `policy=rr`）原来写的是 `W_EXECUTOR_UNSUPPORTED`
> （"必须在 `pthread_create` 之前设 attr"）。这三项已经在 docs/66 落地，映射层
> 不再有"表达不了"的字段。

`wcet_us → budget_ns` 的含义：`Scheduler` 的 `budget_ns` 是"单步超过它也算 overrun"。
用 wcet 当预算，意思是"这一步超出了它自己的最坏执行时间估计"——比只比周期严格得多，
也正是 `wcet_us` 这个字段存在的意义。`wcet_us` 为 0/NaN/inf 时预算取 0（不限制）：
没有估计就不假装有预算。

### 4.2 选核规则（含 `pool` 的轮转）

```
cores 为空                    → core = -1（不绑核）
type = isolated / thread      → core = cores.front()   （已被校验为最多 1 个核）
type = pool                   → core = cores[n % cores.size()]
                                 n = 该组件在这个执行器内的声明序号
```

`pool` 为什么是轮转而不是"全部不绑"或"全部绑第一颗"：

- `Scheduler` 是**每组件一条线程**，没有真正的线程池；`ScheduleConfig` 也只有一个
  `core` 字段（不是 cpuset）。"共享一组核"只能用"每线程绑一颗不同的核"来近似。
- 全部绑第一颗：把池退化成单核，比不绑核更糟（内核失去迁移自由）。
- 全部不绑：`cores` 声明变成装饰，写 `[4,5,6,7]` 和写 `[]` 行为一样。
- 轮转是唯一既尊重声明、又不假装有线程池的映射，而且**确定性**（同样的图 → 同样的
  核），便于复现与对账。

`schedule.h` 里 `Scheduler::PinCurrentThread` 用的是 `sched_setaffinity({core})`，
一次一颗核；要真正表达"这组核任选"，需要新的 `ScheduleConfig` 字段（`cpu_set_t`），
那会改动 `scheduler.h` 的公开结构——本次刻意不做（见 §9）。

### 4.3 `isolated` / `thread` / `pool` 的差别不是同义词

| type | 核数要求 | 含义 | 校验 |
|---|---|---|---|
| `thread`（默认） | 0 或 1 | 一组普通线程，绑一颗核或任意跑 | `cores.size() > 1` → `E_EXECUTOR_CORES` |
| `isolated` | **恰好 1** | 独占一颗核 | 核数 != 1 → `E_EXECUTOR_CORES`；该核被别人绑 → `E_EXECUTOR_CORE_CONFLICT` |
| `pool` | 任意（含 0） | 多条线程共享一组核，轮转绑核 | 无额外限制 |

`thread` 写多颗核会被指到 `pool`：这是"我以为是池"的常见写错方式，静默把它当
`cores.front()` 用会让人以为多核生效了。

### 4.4 执行器是"跨组件的线程参数组"，不是进程

同一个执行器上的组件可以分布在多个进程里——那意味着"这些线程用同一套调度参数"，
而不是"共享一条线程"。`Scheduler` 一侧永远是每个组件一条线程。

---

## 5. YAML 语法

### 5.1 支持的形式

```yaml
executors:                    # 列表；元素里只有 name 必填
  - name: rt
    type: isolated            # thread（默认）| isolated | pool
    cores: [3]                # 行内列表；也可以写块列表 / 留空
    policy: fifo              # other（默认）| fifo | rr
    priority: 80              # fifo/rr 要求 1..99；other 必须 0
    stack_kb: 256             # 0（默认）= 平台默认栈
    nice: -10                 # -20..19；0（默认）= 不改

component_executor:           # 映射：组件名 → 执行器名（与下面写法等价）
  detector: rt
```

三种写法指向同一份 `GraphSpec::component_executor`：

```yaml
# ① 写在组件里（就近，主推）
components:
  - name: detector
    executor: rt

# ② 顶层映射（组件多时更整齐）
component_executor:
  detector: rt

# ③ 两者混用同一个组件 → 报错（不猜哪一个说了算）
```

混用**不是**"后者覆盖"而是错误：两处相隔几十行，覆盖语义会让"我在组件里明明写了
`prod_exec`，为什么跑在 `dev_exec` 上"变成一个只能靠通读文件回答的问题。

### 5.2 完整示例（`Validate` 零诊断，已进测试）

```yaml
version: 1
channels:
  - name: points
    payload_bytes: 320
    delivery: latest
components:
  - name: detector
    process: perception
    period_ms: 20
    wcet_us: 400
    outputs: [points]
    executor: rt
  - name: tracker
    process: perception
    period_ms: 10
    wcet_us: 200
    inputs: [points]
    executor: io
executors:
  - name: rt
    type: isolated
    cores: [3]
    policy: fifo
    priority: 80
    stack_kb: 256
  - name: io
    type: thread
    cores: [0]
    policy: other
```

`ParseDeployment()` 之后：`graph.executors.size() == 2`、`component_executor` 有两条、
`deploy::Validate(graph)` **零诊断**。装配后得到：

```
detector: core=3  rate=50.0 Hz   priority=80  budget=400 µs
tracker : core=0  rate=100.0 Hz  priority=0   budget=200 µs
```

（`stack_kb` / `policy: rr` / `nice` 现在都进 `ScheduleConfig` 并真正生效，见 §4.1
与 docs/66；映射层不再有"字段不生效"的警告。）

### 5.3 YAML 层的错误定位

`type` / `policy` 的合法取值在**解析期**就查一次（`Validate` 里再查一次）：

```
第 3 行第 13 列: "executors[0]" 的字段 "policy" 只能是 "other" / "fifo" / "rr"，实际是 "SCHED_FIFO"
```

两层都查不是冗余：YAML 层有行列号，能指出是哪个词错了；`Validate` 只有 `GraphSpec`，
服务于程序化构造图的调用方（`keel analyze`、代码生成、手写 C++）。

`cores` 的静态范围在解析期与 `Validate` 里是同一个口径（`[0, 4096]`），不会出现
"解析器接受、校验拒绝"。

### 5.4 `processes.<p>.cores` 与 `executors` 的关系

`processes.<p>.cores` 是历史写法，仍然接受，仍然只进 `Deployment::process_cores`
旁路表（**不进** `GraphSpec`，**不被** `Validate` 校验）。需要受校验的绑核请用
`executors`：给进程里每个组件写 `executor` 即可。两者不合并、不互相推导，避免
"两个来源、各说一套"。

---

## 6. 预算决策：`stack_kb × 线程数` **不进**内存池预算

**决策：不进 `process_pool_bytes` / `E_POOL_TOO_SMALL`；单独核算。**

`deploy::ExecutorStackBytes(graph, default_stack_kb = 8192)` 给出总量（字节），
`ExecutorThreadCounts(graph)` 给出每个执行器的线程数（= 引用它的组件数，`pool` 也一样）。
`stack_kb == 0` 时按 8 MiB（glibc 默认）参与核算：「没声明」不等于「不占地址空间」。

理由：

1. **两者是不同资源。** `process_pool_bytes` 管的是 `/dev/shm` 段：跨进程、tmpfs、
   受 shm 配额与 `RLIMIT_MEMLOCK` 约束，`E_POOL_TOO_SMALL` 的语义是"这条通道的段
   装不进那个池"。线程栈是**进程私有地址空间**：虚拟保留、按需提交、受
   `RLIMIT_STACK`/`RLIMIT_AS` 约束。混在一起会让这条诊断指向错误的对象。
2. **混进来的后果是误导而不是安全。** 32 条线程 × 8 MiB = 256 MiB 虚拟地址，
   按段口径算会让一张其实能跑的图报 `E_POOL_TOO_SMALL`；而真正的解决办法（减小栈、
   减少线程数）和"加大共享内存池"完全不是一回事。
3. **栈是虚拟保留，不是常驻。** 段是按 `max_subscribers` 全额预留的（物理页可能尚未
   触到），栈是按需提交的；两者的"最坏情况"不是同一个量级概念。
4. **栈的静态风险另有拦截。** `E_EXECUTOR_STACK` 把 `stack_kb` 限制在
   `[16 KiB, 1 GiB]`（`PTHREAD_STACK_MIN` … 一个明显是笔误的上界），所以"把栈写成
   1 TiB"不会溜到运行期。

反向证明在 `TestStackBudgetDecision`：声明一个**刚好等于段字节数**的池，配一个
64 MiB 栈的执行器，`Validate` 必须**不**报 `E_POOL_TOO_SMALL`，而
`ExecutorStackBytes` 必须算出 64 MiB。这条断言把决策钉住——谁把栈算进池预算，
测试立刻红。

需要阈值时（CI 的"这张图会不会吃光地址空间"），用 `ExecutorStackBytes` 自己比，
不要塞进 `budget.h` 的段口径里。

---

## 7. 多套部署参数（`profiles`）：该不该做、由谁做

**结论：`GraphSpec` 只装一套执行器；多套的"选择"是独立的一层，不在 `deployment.h`。**

### 7.1 为什么 `GraphSpec` 不做多套

1. **每个下游都要处理"用哪套"。** `Validate`、`budget.h`、`Context::Build`、
   `Scheduler` 装配、`keel analyze`、CLI、代码生成——`GraphSpec` 是它们的共同输入。
   一旦 `GraphSpec` 里有 N 套，这七处都要长出"选择"逻辑，其中任何一处忘了处理，
   就是"校验的是 A 套、跑的是 B 套"这类最贵的 bug。
2. **"选中后的最终集合"是唯一不变量。** `graph.executors` 现在是
   "当前这套部署声明了哪些执行器"，是一个确定的集合。`profile` 的职责就是把选中的
   那套写进去——下游全部不需要知道 profile 存在。
3. **测试矩阵是乘法的。** 一套图 + N 套执行器，校验路径是加法；N 套语义进入
   `GraphSpec`，任何跨套的一致性检查（"两套的核集合是否重叠"）都会随 N² 增长。

### 7.2 但"选择层"确实该有——只是不该由 `deployment.h` 承担

本仓库的 `include/keel/profile.h`（[docs/60-profiles.md](60-profiles.md)）承担这件事：
`profiles.<name>.executor`（默认执行器）+ `profiles.<name>.overrides`
（`<组件名>.<字段>: 值` 的逐字段白名单覆盖 + 重新校验），最后**物化**进
`GraphSpec::executors` / `component_executor`。分工是：

```
YAML（语法/形状） → profile.h（选择/覆盖/重新校验） → GraphSpec（单套，最终态）
                                                        ↓
                                        Validate / budget / BuildSchedulePlan
```

优先级（由 `profile.h` 实现并记录进审计）：`component_executor[组件]`（显式）
> `profiles.<name>.executor`（默认） > 不绑核。

**为什么"整图覆盖"比"只覆盖执行器"贵一个数量级**（这也是我最初想只做
"每套 profile 一套 executors"的原因）：

| 只覆盖执行器 | 覆盖整图（通道/组件/周期/类型…） |
|---|---|
| 选择 = 换一个 `std::vector<ExecutorSpec>` | 需要逐字段白名单（哪些字段允许被覆盖？`payload_bytes` 改了段就变了，历史深度够不够？） |
| 合并语义 = 按名字整体替换 | 需要定义"没写" vs "显式写成默认值"的区别（逐字段合并里二者不可区分） |
| 校验 = 还是那一套 `ValidateExecutors` | 覆盖后必须**重新**跑整套 `Validate`，而错误位置要指回"哪个 profile 的哪一行覆盖导致" |
| 错误定位 = profile 块的行号 | 需要"原始值 → 覆盖值 → 最终值"的三元审计，否则"为什么 prod 上周期是 50"无从回答 |

所以 `deployment.h` 只提供载体（单套 + 强校验），覆盖与选择放在 `profile.h`；
两份文档各自写清边界，避免出现两个"profiles"。

---

## 8. 错误码

### 8.1 层 1（`Validate` / `ValidateExecutors`，纯静态）

| 错误码 | 触发 | 典型场景 |
|---|---|---|
| `E_EXECUTOR_NAME` | 执行器名为空 | `- type: thread` 忘了 `name`（YAML 层还有一条"缺少必填键"） |
| `E_EXECUTOR_DUPLICATE` | 同一名字声明两次 | 复制粘贴忘改名；`component_executor` 指向哪套取决于遍历顺序 |
| `E_EXECUTOR_TYPE` | `type` 不是 `thread`/`isolated`/`pool` | 抄设计稿写了 `dedicated` |
| `E_EXECUTOR_POLICY` | `policy` 不是 `other`/`fifo`/`rr` | 写了 `SCHED_FIFO`（这是内核常量名，不是部署词） |
| `E_EXECUTOR_PRIORITY` | `fifo`/`rr` 的 priority 不在 `1..99`；`other` 的 priority 不是 0 | `policy: other` + `priority: 50`（运行期 `pthread_setschedparam` 直接 `EINVAL`） |
| `E_EXECUTOR_NICE` | `nice` 不在 `-20..19` | `nice: 30` |
| `E_EXECUTOR_NICE_CONFLICT` | `policy` 是 `fifo`/`rr` 却给了非零 `nice` | `policy: fifo` + `nice: -5`（实时类根本不看 nice，见 docs/66 §4） |
| `E_EXECUTOR_STACK` | `stack_kb` 非零且不在 `[16, 1048576]` | 写成 `2097152`（2 GiB/线程）或 `4`（小于 `PTHREAD_STACK_MIN`） |
| `E_EXECUTOR_CORE_INVALID` | 核号 `< 0` 或 `>= 4096` | 写了 `-1` 想表达"不绑核"（正确写法是留空 `cores`） |
| `E_EXECUTOR_CORE_DUPLICATE` | 同一执行器内重复列同一颗核 | `cores: [2, 2, 3]` |
| `E_EXECUTOR_CORES` | `isolated` 核数 != 1；`thread` 核数 > 1 | `type: thread` + `cores: [1, 2]`（想表达池 → 用 `pool`） |
| `E_EXECUTOR_CORE_CONFLICT` | 一颗核被多个执行器绑定，且其中有 `isolated` | 两个 `isolated` 都写 `[3]`；或 `isolated [2]` + `thread [2]` |
| `E_EXECUTOR_UNKNOWN` | `component_executor` 指向不存在的执行器（或为空） | 拼错一个字母；声明了 `component_executor` 却没有 `executors` 块 |
| `E_EXECUTOR_UNKNOWN_COMPONENT` | `component_executor` 的键不是图里的组件 | 组件改名后映射没跟上 |
| `W_EXECUTOR_UNUSED`（警告） | 执行器没有任何组件引用 | 写了 `executors` 但忘了 `component_executor`/`executor`（参数不生效） |

### 8.2 层 2（`BuildExecutorPlan`，需要宿主）

| 错误码 | 触发 | 说明 |
|---|---|---|
| `E_EXECUTOR_CORE_OUT_OF_RANGE` | 核号 `>= ExecutorHost::core_count` | 消息里带宿主核数与合法区间；`core_count == 0`（未知）时跳过 |
| `W_EXECUTOR_FIFO_UNPRIVILEGED`（警告） | 请求 `fifo`/`rr` 但 `privileged == false` | 不是错误；消息里给出 root / `setcap` 两种补救 |

### 8.3 映射层（`BuildSchedulePlan`）

**已经没有任何映射期诊断。** 原先这里的三条 `W_EXECUTOR_UNSUPPORTED`
（`policy: rr` / `nice` / `stack_kb`）已随 docs/66 的落地全部退场：
策略如实映射成 `SCHED_RR`，栈走 `pthread_attr_setstacksize`（创建期），
nice 在线程入口 `setpriority`，`fifo/rr` + 非零 nice 在层 1 就报
`E_EXECUTOR_NICE_CONFLICT`。`W_EXECUTOR_UNSUPPORTED` 这个码目前没有生产者，
保留在错误码表里只为兼容旧日志。

---

## 9. 边界与刻意不做

| 项 | 状态 | 原因 |
|---|---|---|
| `pool` 的真线程池 | **不做**（轮转近似） | `Scheduler` 每组件一条线程；真线程池要改 `Scheduler` 的模型（一 config 一线程），超出部署层范围 |
| 每线程绑到核**集合**（cpuset） | **不做** | `ScheduleConfig::core` 是 `int`；要 `cpu_set_t` 就得改 `scheduler.h` 的公开结构 |
| `SCHED_RR` / `nice` / 线程栈的实际落地 | **已完成**（docs/66） | 栈与实时策略走 `pthread_attr_t`（创建期）；nice 走线程入口 `setpriority` |
| 设计稿的 `threads: N` | **字段省掉** | 无法执行也无法校验；`pool` + 组件数已经决定了线程数 |
| NUMA / IRQ affinity / C-state | **不做** | 内核启动参数或 BIOS 设置，只能检测不能设置（`pal/rt.h` 同一约定） |
| 核号与 cpuset 交集的精确判定 | **不做** | `ExecutorHost` 的语义是"核号上界"，用 `hardware_concurrency()`；绑到 cpuset 之外的核会降级成"没绑上"而不是被拒绝 |
| 执行器强制"同一进程" | **不做** | 执行器是线程参数组；跨进程共用同一套参数是合法的 |

**已实现并验证**：单套执行器的数据模型、两层校验、YAML 三种写法、到
`ScheduleConfig` 的映射（rr / nice / stack_kb 全部落地，见 docs/66）、`pool` 轮转
绑定、线程栈核算、真实绑核（`Scheduler` 路径）。

---

## 10. 验收

### 10.1 `tests/deploy_cores_test.cc`（152 项断言，0 失败）

| 用例 | 覆盖 |
|---|---|
| 端到端 | 2 个执行器的 YAML → `ParseDeployment` → `Validate` **零诊断** → `BuildSchedulePlan` → `Scheduler` 起来后 `stats().core_actual` **实测等于** plan 里的核（本例 15 与 0，16 核机器） |
| 执行器不存在 | `E_EXECUTOR_UNKNOWN` + `E_EXECUTOR_UNKNOWN_COMPONENT` + `W_EXECUTOR_UNUSED` |
| 核号越界 | **`Validate` 零 error** vs `BuildExecutorPlan(core_count=4)` 报 `E_EXECUTOR_CORE_OUT_OF_RANGE`（分层证明）；`core_count=0` 时跳过 |
| 核冲突 | `isolated`-`isolated`、`isolated`-`thread` 报错；`thread`-`thread` 共享核**不**报错 |
| 非法 policy | `Validate` 报 `E_EXECUTOR_POLICY`（且不连带报 priority）；YAML 层报带行号的"只能是 other/fifo/rr" |
| `stack_kb` 太大 | 2 GiB 与 4 KiB 两端都拒绝；`0` 合法 |
| fifo 非特权 | `BuildExecutorPlan` 一条 `W_EXECUTOR_FIFO_UNPRIVILEGED`、`HasError == false`；`privileged=true` 时没有这条；真机结果与 `geteuid()` 一致 |
| 映射细节 | `pool` 4 核 4 线程轮转 `0,1,2,3`；空 `cores` → `core = -1`；`rr` → `SchedPolicy::kRr` + priority 保留；`nice` → 如实映射；`fifo + nice` → `E_EXECUTOR_NICE_CONFLICT`；`wcet_us → budget_ns` |
| 预算决策 | 栈总量核算；「栈不进池预算」的反向证明（64 MiB 栈 + 刚好等于段字节数的池 → 不报 `E_POOL_TOO_SMALL`） |
| 无执行器 | 零诊断（既有图不受影响）；`component_executor` 悬空仍报错 |
| YAML 语法 | 三种写法等价、默认值、缺 `name`、未知键（列出支持的键）、`type: dedicated`、`cores: [5000]`、重复声明、`executors: 5` 形状错误 |
| 校验全表 | 重名 / 非法 type / `isolated` 多核 / `isolated` 零核 / `thread` 多核 / 负核号 / `nice` 越界 / `priority` 越界 / 空名字 |

`[skip]` 只出现在"能力不可用"的地方（非 root 时 `SCHED_FIFO` 必然 `EPERM`、
cpuset 不允许时绑核失败），与 `rt_test` / `jit_w5` 的约定一致：**实现坏了**是
`CHECK` 失败，**环境做不到**是 `[skip]`。

### 10.2 全量 ctest

整树 `--clean` 构建 + 全量 ctest：**62/62 通过**，0 失败（数字与命令见 §11）。

### 10.3 复现

```bash
# 本机
bash scripts/build_linux.sh --clean --jobs 8          # 全量（含 deploy_cores_test）
ctest --test-dir build/linux -R deploy_cores_test -V  # 单跑本文的测试

# 远端测试机（Windows 工作站）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-cores -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-cores -Command "builtin cd /tmp/keel-cores && bash scripts/build_linux.sh --clean --jobs 8"
```

---

## 11. 实测结论（x86-64，16 逻辑核，非 root）

- `tests/deploy_cores_test.cc`：**146 项断言通过，0 失败，1 处 `[skip]`**
  （docs/66 之后是 152 项；下面这些数字是本次改动当时的历史记录）
  （非 root：`SCHED_FIFO` 返回 `EPERM`，这是设计行为）。
- 端到端绑核：`detector` → `core_actual = 15`、`tracker` → `core_actual = 0`，
  `pinned 2/2`——`Scheduler` 真的把两条线程绑到了 plan 指定的两颗核上。
- 优先级：`priority_applied = 0`、`priority_error = 1 (EPERM)`——非 root 的预期结果，
  警告已由 `W_EXECUTOR_FIFO_UNPRIVILEGED` 在 Build 期给出。
- 全量 ctest（整树 `-Wall -Wextra -Werror`，构建日志 0 warning）**跑了两遍，都是
  `100% tests passed, 0 tests failed out of 62`**：
  1. `--clean` 全量构建 + ctest，总耗时 244.7 s；
  2. 换一棵新快照再 `--build` + `--test`，同样 62/62；这次机器 `load average` 从
     19.55 掉到 8.76（多 agent 同时在构建/跑测试），`jit_w5` 这类判绝对抖动的门禁
     仍然 **Passed 12.08 s**——说明这次不是"靠空载蒙过去的绿"。
  62 = 本次改动前的基线 56 + 6 个同期新增目标（含本条与 `profile_test`）。
  `soak_test` 120 s 占了近一半时间；本条 `deploy_cores_test` < 1 s。
- 既有套件无回归：`config_test` 370 项、`yaml_test` 258 项（本条改动前 254，
  另外 4 项属 profiles 的 YAML 形状用例）、`deployment_test` / `service_spec_test` /
  `budget_test` / `scheduler_test` 全部 PASS。
- 复跑判据：`ctest --test-dir build/linux -R deploy_cores_test -V` 必须打印
  `ALL PASS` 且 `检查 146 项，失败 0 项`；`-R yaml_test` / `-R config_test` 同样为 0 失败。
