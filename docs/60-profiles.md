# 60 · 部署 profile（同一份图，多套部署）

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证（x86 全量 ctest，见 §9）。
> 最后同步：2026-12-16。
> 入口：`include/keel/profile.h`（`Profile` / `Profile::Create` / `Audit` / `Names`）、
> `include/keel/yaml.h`（`profiles:` 块 → `Deployment::profiles`）。
> 测试：`tests/profile_test.cc`（281 项断言；`./profile_test --dump` 打印本文 §5、§6
> 引用的**诊断原文**，改文案后必须重跑核对）。
> 相关：[59 执行器与核绑定](59-deploy-cores.md)（`ExecutorSpec` 与被 profile 选择的
> 那一层）、[02 API](02-api.md) §5.3（"同一份图，多种部署"的原始需求）、
> [40 YAML 子集](40-yaml.md)（`profiles:` 的语法位置）、
> [23 API 参考](23-api-reference.md)（生成物，改签名要重跑生成器）。

---

## 1. 为什么需要这一层

设计稿里写着"同一份图，多种部署"：开发机不绑核、`SCHED_OTHER`、低频跑；生产机隔离
核、`SCHED_FIFO`、高优先级；仿真台又是第三套。这些差异**不是图的差异**——组件、通道、
拓扑一模一样——但在此之前它们没有载体：`ScheduleConfig` 的 `core` / `priority`
只能写死在装配代码里。于是"换环境"等于"改代码、重新编译、重新过 CI"，而这恰恰是
三种环境里唯一不该变的动作。

`deploy::ExecutorSpec`（[59](59-deploy-cores.md)）解决了"一套执行器怎么描述"。本文件
解决的是**选哪一套**：

```
                       ┌── profiles.dev  ──> executor: dev_exec  + overrides{period_ms: 50}
graph.yaml（一份图） ──┤
                       └── profiles.prod ──> executor: prod_exec + overrides{}
```

`Profile::Create(text, "dev", &err)` 返回的是一份**已经打好补丁、并且重新通过
`deploy::Validate`** 的 `deploy::GraphSpec`。装配器读到的始终是一张普通的图——它不需要
知道 profile 存在（见 §4 与 §6 的"物化"）。

支撑这条链路的是三个判断：

| 判断 | 理由 |
|---|---|
| profile **只能**改时间参数与执行器 | 其余字段一动就是"另一张图"或"另一个 ABI"，不是同一张图的另一种部署（§3 逐字段论证） |
| 改完**必须重新 `Validate`** | profile 能把一条合法图改成非法图（周期改小 → CPU 超载；LET 抖动改大 → 历史深度不足）。不重校验的结局是"加载成功、行为不对"（§6） |
| 每次覆盖都要**留审计** | 部署事故的第一句话是"生产上跑的是哪套参数"，第二句是"和开发机差在哪"。`Audit()` 直接回答这两句（§5） |

---

## 2. YAML 语法

`profiles:` 是顶层键（与 `channels` / `components` / `executors` 平级）：

```yaml
version: 1

channels:
  - name: points
    payload_bytes: 64
    delivery: queue
    history: 2
  - name: objects
    payload_bytes: 64
    delivery: latest

components:
  - name: lidar
    process: perception
    period_ms: 20
    wcet_us: 2000
    outputs: [points]
  - name: detector
    process: perception
    period_ms: 20
    wcet_us: 4000
    inputs: [points]
    outputs: [objects]

executors:                    # 见 docs/59-deploy-cores.md
  - name: dev_exec
    type: thread
    policy: other
  - name: prod_exec
    type: isolated
    cores: [3]
    policy: fifo
    priority: 80

profiles:
  dev:
    executor: dev_exec        # 引用 executors 里的名字（默认执行器，见 §4）
    overrides:
      detector.period_ms: 50  # 开发时降频
  prod:
    executor: prod_exec
    overrides: {}             # 这一层不改字段
```

一个 profile 只有两个键：

| 键 | 必填 | 含义 |
|---|---|---|
| `executor` | 否 | 引用 `executors:` 里的名字，作为**默认执行器**（§4）。不写 = 不绑核 |
| `overrides` | 否 | `组件名.字段: 数字` 的映射。只允许 §3 白名单里的三个字段 |

`overrides` 的三种"这一层不改任何东西"写法**等价**，都为 `overrides_` 空表：
省略整个键、写成空值（`overrides:` 后面什么都不写）、写成空映射/空列表（`{}` / `[]`）。
为写法差异报错只会让用户猜解析器的口味。

关于 `{}`：本项目的 YAML 子集**只**放行空映射 `{}`（`{}` 是"这层没有内容"最自然的写法），
`{a: b}` 这类非空 flow mapping 仍然报错（见 [40-yaml](40-yaml.md)）。

字段级语义只有一句话：**`<组件名>.<字段>` 按最后一个 `.` 拆分**，所以组件名里允许有
`.`（`perception.detector.period_ms` 是对的——字段名里没有点，不会歧义）。写成 `detector`
（没有点）、`.period_ms`、`detector.` 都会被 `E_PROFILE_BAD_KEY` 拒绝。

---

## 3. 覆盖白名单

### 3.1 唯一原则

> **能改的是"估算"和"节拍"；不能改的是"结构"和"契约"。**

`ComponentSpec` / `ChannelSpec` 的字段只有两类，这条线一刀切开：

| 类别 | 例子 | 能不能被 profile 改 | 为什么 |
|---|---|---|---|
| 估算 / 节拍（只进校验与装配参数） | `period_ms`、`wcet_us`、`jitter_bound_ms` | **能** | 不改变任何共享内存段的布局，也不改变"一次发布，读者看到什么" |
| 结构 / 契约（决定段布局、拓扑、执行语义、类型） | 其余全部 | **不能** | 改了就是另一张图 / 另一个 ABI，换个 profile 解决不了问题 |

### 3.2 允许的三项

| 字段 | 只影响什么 | 为什么安全 |
|---|---|---|
| `period_ms` | `Validate` 的利用率口径（`Σ wcet/period`）、装配时的 `rate_hz = 1000 / period_ms`（`executor_plan.h`）、LET 的 `source_period` | 纯节拍。段布局、载荷、投递语义一个都不动 |
| `wcet_us` | 只进 `E_CPU_OVERRUN` 的分子 | 纯估算。运行期不做抢占决策，也不写进任何段。开发机用乐观估计、生产机用实测值，正是它的用途 |
| `jitter_bound_ms` | 只进 LET 深度推导 `depth_min = ceil(jitter / source_period) + 1` | 纯估算。而且 `Validate` 会按**覆盖后的新值**重新推导，写大了会被 `E_LET_HISTORY_TOO_SHALLOW` 拦住 |

### 3.3 拒绝的字段与理由

| 字段 | 拒绝理由 |
|---|---|
| `payload_bytes` | **最危险的一项**。改一条通道的载荷，等于要求所有订阅者的槽位大小、段字节数（`dp::Ring::RequiredBytes` 的入参）、内存池预算、甚至 `idl` 布局哈希一起变。订阅者是**另一份编译产物**，它不会因为你换了 profile 而重新编译——`payload_bytes: 64 -> 65` 之后，读者按 64 B 结构体读 65 B 槽位，读到的是错位数据，而 `Validate` 在通道未声明 `type` 时**发现不了**。这是 ABI 变更，不是部署变更 |
| `history` | 槽位数变了，已建好段的进程（运行期换 profile 的场景）读到的是旧布局；同时它也是 LET 深度不变量的一半，允许改会让"历史深度不足"变成配置问题而不是设计问题 |
| `delivery` | 它是**写者与所有读者之间的契约**：`kLatest` 让慢读者跳帧，`kQueue` 保证不丢。组件还可以用 `input_delivery` 声明自己的要求，profile 单方面改通道语义会直接撞成 `E_DELIVERY_MISMATCH`；更糟的是"没撞"的情况——语义悄悄变了，代码假设没变 |
| `subscribers` | 只进预算；改它等于对同一批段给出两个不同的预算口径 |
| `many` | 允许/禁止多发布者是图的结构约束，与部署环境无关（而且它现在只接受 `false`：`many: true` 在 `deploy::Validate` 就报 `E_MANY_UNSUPPORTED`，改成 `true` 只会让图变成非法） |
| `type` | 线格式标识；它必须与 `payload_bytes` 一致，跟着载荷一起被拒 |
| `name` | 它是 override 键的左半边，改它没有意义（要改就改键） |
| `process` | 进程划分是**拓扑**：改了之后内存池归属、`E_CPU_OVERRUN` 的"每核"口径、跨进程边界全变。真要换进程划分，那是第二张图 |
| `inputs` / `outputs` | 同上：谁给谁供数变了就是另一张图 |
| `let` | 执行语义（逻辑执行时间）不是部署参数；开/关 LET 会连带要求输入通道是 `kQueue`，这是设计决策 |
| `input_delivery` / `input_types` / `output_types` | 组件代码的**期望**，属于编译进二进制的那一半契约 |

### 3.4 为什么粒度是"字段"而不是"组件"

override 键精确到某个组件的一个字段，因此审计能说"dev 把 detector 的周期从 20 改成了
50"，而不是"dev 覆盖了 detector"。后者在事故排查里等于没说——`detector` 有 8 个字段。

白名单写在 `profile_detail::kFields`（一张"字段名 → `ComponentSpec` 成员指针"的表）。
新增一项必须同时改本节、`profile.h` 文件头的论证与 `profile_test.cc` 的
`TestWhitelist`——三处都在同一个 commit 里才不会被漏掉。

---

## 4. 执行器：profile 的 `executor` 是"默认值"

`profiles.<name>.executor` 的语义是**默认执行器**，优先级如下：

```
component_executor[组件]（显式逐组件映射）  >  profile 的 executor（默认）  >  不绑核
```

`Profile::Create` 会把它**物化**进图，共两步：

1. **查名字**。`graph.executors` 非空时，名字必须存在，否则 `E_PROFILE_UNKNOWN_EXECUTOR`
   （拦住把 `prod-exec` 写成 `prodexec`——后果是生产环境悄悄用默认策略跑，正是 profile
   要消灭的那类事故）。`graph.executors` 为空（文档没写 `executors:` 块）时**不查也不
   物化**：那表示"这张图不描述绑核意图"，凭空报错会把只写了 `executor:` 的旧文件判死。
2. **补默认值**。给没有显式 `component_executor` 条目的组件写
   `component_executor[组件] = executor`，并逐条记进 `overrides()`
   （`field = "executor"`, `from = "（默认调度）"`, `to = "dev_exec"`），审计因此能回答
   "这套 profile 把哪些组件挪到了哪个执行器"。

**刻意不裁剪 `graph.executors`。** 没被任何组件引用的执行器留在图里，由
`deploy::Validate` 发一条 `W_EXECUTOR_UNUSED`。两条理由：

- 裁剪省不下任何预算：`ExecutorStackBytes` / `ExecutorThreadCounts` 按"引用该执行器的
  组件数"算，`count == 0` 直接跳过（`deployment.h`）；
- 裁剪会把"这套部署声明了但没用到"和"根本没声明"抹成同一件事，而前者正是切 profile 时
  最该看见的信息。

若所有组件都已显式映射，profile 的 executor 一个都没绑上：不阻断（图本身合法），但会加
一条 `W_PROFILE_EXECUTOR_UNUSED`——"我设了 executor 却什么都没变"是最难查的一类。

---

## 5. 审计输出

`Profile::Audit()` 是给人看的、稳定的多行文本。以下是一次真实输出（`./profile_test
--dump`，图见 §2）：

```text
profile "dev"（第 23 行声明）
  executor: "dev_exec"
  覆盖 1 处（相对基础图）：
  detector.period_ms: 20 -> 50
  覆盖后 deploy::Validate：0 error，1 warning
  WARNING W_CHANNEL_UNCONSUMED: 通道 "objects" 由组件 detector 发布，但没有任何组件订阅
```

四个要点：

- **第 23 行**：出错/审计都能跳回源文件，不用全文搜索 profile 名；
- **`20 -> 50`**：`from` / `to` 用 `deploy::detail::Num` 的紧凑形式（`20.0` 打成 `20`），
  这是能贴进事故报告的最小信息；
- **覆盖后的诊断**：warning 级原样带出。切 profile 之后"多出来的告警"往往就是根因
  （例如某个通道在这个环境里没人订阅）；
- **`from == to`** 的条目会标 `（与基础图相同，无实际变化）`——显式写了但没改，审计不
  假装改过。

没有 profile（空名字）时首行是 `基础图（没有选 profile）`，不冒充任何 profile。

---

## 6. 加载流程与错误码

```
Create(text, name)
  ┌─ 1. yaml::ParseDeployment ─── 失败 → E_PROFILE_YAML（行列号原样透出）
  ├─ 2. 选 profile ────────────── 失败 → E_PROFILE_UNKNOWN / E_PROFILE_NO_PROFILES
  ├─ 3. Validate(基础图) ──────── 有 error → E_PROFILE_BASE_INVALID
  ├─ 4. 应用 overrides ────────── 失败 → E_PROFILE_BAD_KEY / FIELD_NOT_ALLOWED /
  │                                        UNKNOWN_COMPONENT / BAD_VALUE
  ├─ 5. 物化 executor ─────────── 失败 → E_PROFILE_UNKNOWN_EXECUTOR
  └─ 6. Validate(覆盖后的图) ──── 有 error → E_PROFILE_INVALID_GRAPH
```

### 6.1 为什么第 3 步和第 6 步都要跑

同一个 `deploy::Validate`，跑两次是**为了归因**：

- **第 3 步**回答"图本来就不合法吗"。这种错误与 profile 无关，再换十个 profile 也修不好；
  归到 profile 头上会把人引到错方向。
- **第 6 步**回答"这层 profile 把图改坏了吗"。这是 profile 特有的失败模式，也是
  `Validate` 必须重跑的全部理由。

基层不变量清单（每条都对应一个稳定错误码，详见 [02 API](02-api.md) §5.4）：

| 覆盖动作 | 可能撞上的不变量 | 错误码 |
|---|---|---|
| `period_ms` 改小 | 单核利用率 > 阈值（默认 90%） | `E_CPU_OVERRUN` |
| `period_ms` 改成 0 / 负数 | 时间参数非法 | `E_INVALID_TIMING` |
| `period_ms` 改大（LET 上游） | `depth_min` 变小，一般不会破 | —— |
| `jitter_bound_ms` 改大 | LET 历史深度不足 | `E_LET_HISTORY_TOO_SHALLOW` |
| `wcet_us` 改大 | 同上第一条 | `E_CPU_OVERRUN` |
| `executor` 指向不存在的名字 | 引用悬空 | `E_PROFILE_UNKNOWN_EXECUTOR` |

> **`Validate` 没有"谐波周期"检查**：Keel 不断言"快周期整除慢周期"，所以把
> `period_ms: 20 -> 15` 不会因为"不整除"被拒（这条不变量根本不存在）。能被覆盖破坏的
> 是上表这几条真实存在的不变量。写测试时不要把"不整除"当成判据。

### 6.2 错误码与真实输出

每一行都以稳定错误码开头（测试与脚本按 code 断言，不随文案变化）。以下全部是
`./profile_test --dump` 的原样输出：

```text
---- E_PROFILE_UNKNOWN ----
E_PROFILE_UNKNOWN: profile "staging" 不存在；可用的 profile：dev（第 23 行）、prod（第 27 行）（名字大小写敏感）

---- E_PROFILE_NO_PROFILES ----
E_PROFILE_NO_PROFILES: 文档里没有 profiles 块，选不中 profile "dev"；先加一个 profiles: 块（写法见 docs/60-profiles.md §2）

---- E_PROFILE_FIELD_NOT_ALLOWED ----
E_PROFILE_FIELD_NOT_ALLOWED: 第 15 行第 7 列: profile "dev" 想覆盖 "c.delivery" 的字段 "delivery"，它不在白名单里；profile 只能改 period_ms、wcet_us、jitter_bound_ms（结构与契约字段必须由基础图决定，论证见 docs/60-profiles.md §3）

---- E_PROFILE_INVALID_GRAPH（周期改小 -> E_CPU_OVERRUN） ----
E_PROFILE_INVALID_GRAPH: profile "fast" 覆盖后的图没有通过 deploy::Validate；覆盖内容：
  c.period_ms: 20 -> 4
  ERROR E_CPU_OVERRUN: 进程 "p" 单核利用率 100% 超过阈值 90%
  WARNING W_CHANNEL_UNCONSUMED: 通道 "a" 由组件 c 发布，但没有任何组件订阅

---- E_PROFILE_INVALID_GRAPH（LET 抖动改大 -> E_LET_HISTORY_TOO_SHALLOW） ----
E_PROFILE_INVALID_GRAPH: profile "jittery" 覆盖后的图没有通过 deploy::Validate；覆盖内容：
  tracker.jitter_bound_ms: 2 -> 30
  ERROR E_LET_HISTORY_TOO_SHALLOW: LET 组件 "tracker" 的输入通道 "points" 历史深度不足：history=2 < depth_min=4（ceil(jitter_bound=30ms / source_period=10ms) + 1）；装配时环深度需向上取整到 4（2 的幂，避免运行期建环失败）

---- E_PROFILE_UNKNOWN_EXECUTOR ----
E_PROFILE_UNKNOWN_EXECUTOR: 第 19 行: profile "dev" 的 executor "dev-exec" 不在 executors 块里；可用的执行器：dev_exec、prod_exec
```

`E_PROFILE_INVALID_GRAPH` 的消息结构是刻意的：**先列这次覆盖了什么，再贴底层诊断**。
事故排查时"改了 `c.period_ms: 20 -> 4`"和"利用率 100%"必须出现在同一屏里，否则还要回去
翻 profile 定义才能把两句话连起来。

完整错误码表：

| 错误码 | 触发条件 | 归属 |
|---|---|---|
| `E_PROFILE_BAD_ARGUMENT` | `yaml_text` 是空指针 | 调用方 |
| `E_PROFILE_YAML` | 部署配置本身没解析通过（行列号原样透出） | 基础配置 |
| `E_PROFILE_BASE_INVALID` | 基础图过不了 `Validate` | 基础图（与 profile 无关） |
| `E_PROFILE_NO_PROFILES` | 文档里没有 `profiles:` 块 | 基础配置 |
| `E_PROFILE_UNKNOWN` | profile 名不存在（列出可用名字与行号） | 调用方 |
| `E_PROFILE_UNKNOWN_EXECUTOR` | `executor` 引用了 `executors:` 里没有的名字 | 这一层 profile |
| `E_PROFILE_BAD_KEY` | override 键不是 `<组件名>.<字段>` | 这一层 profile |
| `E_PROFILE_FIELD_NOT_ALLOWED` | 字段不在白名单（§3） | 这一层 profile |
| `E_PROFILE_UNKNOWN_COMPONENT` | override 指向不存在的组件（列出可用组件） | 这一层 profile |
| `E_PROFILE_BAD_VALUE` | 值不是数字（字符串 `"5"`、布尔、空值） | 这一层 profile |
| `E_PROFILE_INVALID_GRAPH` | 覆盖后的图过不了 `Validate` | 这一层 profile |

`Create` 一次报全**所有**坏 override（不是遇到第一条就返回）：一份 profile 的错通常是
同一个人在同一次编辑里写下的，一次列全比"改一条、再跑一次"省事。

---

## 7. 向后兼容与边界

### 7.1 没有 `profiles:` 块时行为不变

- `yaml::ParseDeploymentYaml()` / `Deployment::graph` 的语义与加 `profiles` 之前**逐字段
  相同**：`profiles:` 只是一个新的顶层键，不进 `GraphSpec`。
- `Profile::Create(text, "", &err)`（或 `nullptr`）= **不带 profile 加载**：返回基础图本身，
  `overrides()` 为空，`Audit()` 首行是"基础图（没有选 profile）"。旧调用方可以无条件换成
  这个入口，唯一新增的约束是"基础图必须通过 `Validate`"——这本来就是设计稿的要求。
- `Profile::Names()` 只做**语法**解析：图里有字段错误也能列出 profile 名，专门用于
  "文件加载失败但我想知道有哪些 profile"。

### 7.2 已知边界（明确不做）

| 边界 | 为什么 |
|---|---|
| 不能改通道字段（§3.3） | 那是 ABI 变更，不是部署变更 |
| 不能改图拓扑（进程、输入输出） | 那是另一张图。一张图两个 profile 的前提是"图与环境无关" |
| 没有 profile **继承 / 引用**（`dev: {extends: base}`） | 继承语义（覆盖顺序、多重继承的菱形、删除字段）的成本远高于收益：部署文件是手写的，几十行重复比一条隐式继承链好读得多 |
| 没有"从环境变量/命令行选 profile"的入口 | 那是 CLI（`keel run --profile dev`）的活；本层只提供 `Create(text, name)` |
| `config.h` 的行式 DSL 不支持 profile | 两套格式并存，`config.h` 已有 370 项断言覆盖，动它风险不对等。profile 只在 YAML 一侧 |
| `overrides` 不能改 `process_pool_bytes` / `cpu_threshold` | 两者都是"这张图在某个环境里的预算"，与时间参数不同：改预算应该是环境自己算出来的（`budget.h`），不是手写进 profile 再靠校验兜底 |

### 7.3 与相邻模块的分工

| 模块 | 归它管 | 交界处 |
|---|---|---|
| `yaml.h` | `profiles:` 块的**语法与形状**（谁在第几行写了什么） | 把 `ProfileSpec` 交给 `profile.h`，自己不解释字段含义 |
| `deployment.h` | `GraphSpec` / `ExecutorSpec` / `Validate` | 被 profile **只读**（`executor.name`）与**写入**（`component_executor`）；`profile.h` 不碰 `deployment.h` 的任何一行 |
| `executor_plan.h` | `GraphSpec → ScheduleConfig` | 读到的 `component_executor` 已被 profile 物化好，装配器不需要知道 profile 存在 |
| `profile.h`（本层） | 选、打补丁、重新校验、审计 | — |

---

## 8. 值不值得做：诚实评估

**结论：值得做，但它的价值集中在"部署事故排查"，不在"少写代码"，而且它现在只兑现了
一半。**

### 成立的部分

1. **它填的是一个真实缺口**，不是设想出来的：`ScheduleConfig` 的 `core` / `priority`
   在此之前只能写死，而设计稿明确要求"同一份图多种部署"。这不是重叠功能。
2. **审计是它最被低估的部分**。"生产上跑的是哪套参数、和开发机差在哪"这个问题，
   在出事的时候必须 5 秒内答出来。`Audit()` 的输出是可 grep 的、带行号的、带 from→to 的。
3. **成本确实低**：一个 header（~600 行含注释）、一张白名单表、一次重复校验。没有新
   依赖、没有运行期开销（只在加载期跑一次）。
4. **重校验这条纪律本身就是收益**：即使 profile 只有三项白名单，它也已经把"改配置能
   把图改坏"这件事变成了一条编译期之外的、有错误码的检查。

### 打折扣的部分

1. **没有装配器消费它**。"选 profile → 起进程"这条端到端路径还不存在：`executor_plan.h`
   能把图映射成 `ScheduleConfig`，但"从 `GraphSpec` 直接拉起一组线程/进程"的入口
   （`keel run`）仍是缺口（U-19）。所以当前 profile 的收益是"配置层正确 + 可审计"，
   **打补丁的图还没有人真的拿去跑**。这是"纸面价值 vs 实际价值"差距最大的地方。
2. **白名单只覆盖了环境差异的一小部分**。"同一份图多种部署"真正的差异往往还包括内存池
   大小、CPU 数、是否跨进程——这些都不在 profile 里（也不该由手写覆盖）。profile 解决的是
   "时间参数 + 执行器"，不是"多环境万能开关"。**它必要但不充分。**
3. **它对单人单环境项目是纯负担**：多一层间接、多一次校验、多一份文档、多一个可能
   出错的环节。如果只有一台机器一套参数，直接把值写在 YAML 里就是最优解。
4. **白名单会挡人**。第一个想"dev 用小一点的载荷省内存"的人一定会撞墙，然后来问"为什么
   不能"。这是设计意图（§3.3），但必须承认它增加了摩擦——所以文档要把"为什么不行"
   写清楚，而不是只给一个错误码。

### 什么情况下它是错的选择

- 差异在**通道布局/拓扑**（dev 用更小的载荷、prod 多一个进程）：那需要两张图，硬塞进
  profile 会一路撞白名单，最后必然要放宽白名单——而那一放宽就是把 ABI 变更合法化了。
- 需要**运行期热切换** profile：本层是加载期一次性选择，没有热切换语义（也没有热切换
  的段迁移能力）。运行期降级是 `supervisor.h` 的职责，别混在一起。

---

## 9. 测试覆盖（`tests/profile_test.cc`，281 项断言）

| 组 | 覆盖内容 |
|---|---|
| 两套部署 | 一份图 + 2 个 profile → 各自 `Validate` 通过 → 周期（20 / 50）与 executor 确实不同；基础图不被修改（每次 `Create` 是独立副本） |
| 选不中 | `E_PROFILE_UNKNOWN` 列出可用名字 + **行号**；大小写敏感；无 `profiles:` 块 → `E_PROFILE_NO_PROFILES`；`Names()` 只做语法解析；坏 YAML → `E_PROFILE_YAML` + 行号；空指针参数 |
| 白名单 | 三项字段都能改；7 个白名单外的键（`delivery` / `payload_bytes` / `process` / `inputs` / `name` / `let` / 通道键）全部拒绝且带行号；键格式（无点、点开头、点结尾）；组件不存在；含 `.` 的组件名；字符串/布尔/空值作为值；一次报全两条错 |
| 破坏不变量 | 周期改小 → `E_CPU_OVERRUN`（含"覆盖内容"与 profile 名）；周期 0 → `E_INVALID_TIMING`；LET 抖动改大 → `E_LET_HISTORY_TOO_SHALLOW`（先用 `history=2` 恰好满足 `depth_min=2` 证明基础图合法）；基础图不合法 → `E_PROFILE_BASE_INVALID` 且**不**报 `INVALID_GRAPH` |
| 审计 | 逐字段核对 `overrides()`（component / field / from / to）；`Audit()` 含 profile 名、行号、executor、`20 -> 50`、warning 计数与原文；`from == to` 标注；空 overrides 文案；基础图文案；审计里不出现没改过的组件 |
| 向后兼容 | 没有 `profiles:` 块时 `ParseDeploymentYaml` 行为不变；空名字 `Create` 的图与 `Validate` 文本与直接解析**逐字相同**；`nullptr` 与 `""` 同义 |
| YAML 形状 | `overrides` 的 `{}` / `[]` / 空值 / 省略四种写法等价；`profiles:` 非映射、profile 非映射、`overrides: [1]` 非映射都报错；未知 profile 键；标量位置写容器 |
| 执行器物化 | 默认执行器绑定全部未映射组件；显式 `component_executor` 优先；名字拼错 → `E_PROFILE_UNKNOWN_EXECUTOR` 且不留半成品；全显式映射 → `W_PROFILE_EXECUTOR_UNUSED`（不阻断）；无 `executors:` 块 → 只透传名字 |
| 执行器端到端 | 带 `executors:` 块的 YAML 跑通 `Create`：`component_executor` 被填好、`executors` **不裁剪**、审计含 `c.executor:`；拼错名字端到端报错；显式映射优先并带 `W_PROFILE_EXECUTOR_UNUSED` |

除"执行器物化"那一行外，所有用例的输入都是**真实 YAML 文本**（走完整的
`yaml::ParseDeployment`）。只有 `ApplyExecutor` 的单测用手工构造的 `GraphSpec`——它测的是
"物化规则"本身，与 YAML 无关，所以不该被 YAML 层的分支落地挡住。
