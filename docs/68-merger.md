# 68 · Merger：把 N 条单写者通道按时间戳拼成一路

> 平台：Linux（x86-64 Release / GCC 13.3，16 核测试机）。验证状态：**已验证**
> （`merger_test` 8/8、`merger_deep_test` 9/9，2026-12-16 15:47 快照，`ctest -R merger`
> 2/2；同一快照的整树全量 ctest 是 69/72，3 个失败都不属于 Merger，见 §9）。
> 范围：`include/keel/merger.h`（header-only 组件层）。本文回答四件事：窗口到底在等
> 什么、掉队写者会不会把 merge 卡住、它和 `deploy::ChannelSpec::many` 是什么关系、
> 下游拿到的是"一帧"还是"一路"。§11 正面回答"这个模块该不该存在"。

## 1. 结论摘要

| # | 问题 | 结论 |
|---:|---|---|
| 1 | 窗口语义：等所有写者到齐，还是等窗口关闭？ | **等所有写者到齐**（且时间差 ≤ 窗口）。窗口关闭不是触发器，只是"到齐"的**预算上限**：任何一路的待合并帧等超过 `sync_window_ns` 就被丢弃，本轮结束。 |
| 2 | 一个写者 100 ms 不发，merge 会阻塞吗？ | **不会**。`Poll()` 不睡眠、不等唤醒、不加锁、不重试；缺一路就是本轮返回 0。代价不是阻塞，而是**下游断流**（没有任何输出，也不会拿旧帧凑数）。 |
| 3 | `many=true` 与 Merger 是什么关系？ | **没有关系，也不是它的实现**。`many` 是部署层的一个声明位（`deploy::ChannelSpec::many`），而多发布者在数据面不存在：`deploy::Validate` 对 `many=true` 报 error 级 `E_MANY_UNSUPPORTED`（2026-12-16 之前它曾静默放行，见 §6）。Merger 的拓扑是"N 条通道、每条 1 个写者"，与 `many` 想要的"1 条通道、N 个写者"相反。 |
| 4 | 谁消费合并后的结果：一帧还是一个通道？ | **一个普通通道**。下游用普通 `Subscriber` 打开输出通道，**一次 `Read` 得到一帧完整的合并帧**（N 路全在帧体里）；不是每路一个输出通道。 |

一句话定位：**Merger 不是多写者环，而是一个把 N 条单写者流"串行化"回单写者流的汇聚点**。
它的价值不在于"支持多写者"，而在于**在不破坏数据面单写者不变量的前提下**，让多源数据
有一个可测、可计数、可预算的对齐点。

> **2026-12-23**：YAML `merge_from` 已接入运行期。输出通道所属进程在装配期创建 Merger，按输入 `AddInput`，由运行期循环 `Poll`。空输入时首次 `Poll` 不再把 Merger 钉死。汇聚输出不得再声明普通发布者（`E_MERGE_PUBLISHER`）。

> **本文还钉死了另一个更严重的问题**（与 Merger 无关，已于 2026-12-16 修复）：
> `many=true` 曾被 `deploy::Validate` 静默接受（0 条诊断）、运行期没有任何实现，而
> `tests/deployment_test.cc` 把这个行为写成了"规格允许"。修复前的实测证据、被误导的
> 工具链、以及落地后的两个错误码（`E_MANY_UNSUPPORTED` / `E_MULTI_PUBLISHER`）见 **§6**。

## 2. 问题：数据面只有单写者，多源怎么进来

数据面（`dp::Ring` + `channel.h`）的语义是"**每通道单写者、多读者（SPMC）**"。这不是
保守，而是性能与确定性的来源：写者一次 release 存储、热点路径上没有原子 RMW、读者集合
可枚举、到达顺序就是发布顺序（[14 §4.1](14-rebuild-from-scratch.md)、
[15](15-datapath-spec.md)）。一旦允许 N 个写者写同一个环，就要引入 CAS/ticket lock 之类的
RMW 来仲裁槽位与序号，"零 RMW"和"到达顺序确定"同时失效。

于是"lidar + camera + radar 合成一路"只有两条路：

1. 把环改成 MPSC/MPMC —— 推翻数据面的核心不变量，成本见 [14 §2](14-rebuild-from-scratch.md)；
2. 在**组件层**显式汇聚 —— 这就是 `Merger`：每条输入仍是单写者通道，由 Merger 这个
   **唯一读者**把 N 路读出来，再作为**唯一写者**写一条新通道（[14 §4.6](14-rebuild-from-scratch.md)）。

```
lidar  ─┐
camera ─┼─► Merger ──► 一条输出通道 ──► 下游（1..8 个订阅者）
radar  ─┘        （N 个读者槽位 + 1 个写者）
```

它不自己映射共享内存，只用 `channel.h` 的公开 API：`N × Subscriber::Open` + `1 × Publisher::Create`。
所以"合并策略"是**组件行为**，不是库内部隐式语义——这一点是它相对"环内多写者"最实在的
好处：窗口、丢弃、计数全在 `Stats` 里。

**它不是**：插值/重采样器、历史缓冲、时钟同步器、MPMC 通道、负载均衡器。见 §10。

## 3. 实际形态：N 个读者 + 1 个写者

### 3.1 生命周期与 API

```
Merger::Create(opts)                 // 只校验配置，不建共享内存
  -> AddInput(name, in_opts) × N     // 打开 N 个已存在的输入段（各占 1 个读者槽位）
  -> Poll()                          // 第一次 Poll = 隐式 Start：冻结输入集合、建输出段
  -> Poll() × ∞                      // 之后每次：读 N 路最新帧 + 最多发 1 帧
```

| 调用 | 失败条件（全部是装配期错误） |
|---|---|
| `Create` | `output_channel` 为空；`payload_bytes < 8`（装不下时间戳）；`payload_bytes > UINT32_MAX-16`；`depth` 不是 2 的幂 |
| `AddInput` | 已 Start；`output_channel` 为空；通道名为空 / 与 `in_opts.name` 不一致 / 与输出同名（自环）/ 与已加入的输入重名；`in_opts.payload_bytes != opts.payload_bytes`；路数 > 64；输出槽宽 > 32 位；`Subscriber::Open` 失败（段不存在或布局不匹配） |
| `Poll` | **没有失败返回值**。输出段建不出来时 `output_ready()` 恒为 false、`Poll()` 恒返回 0，且**没有原因字符串**（D-2）。 |

三条容易踩的时序约束：

- **输入通道必须先存在**（生产方先 `Publisher::Create`，再 `AddInput`）。
- **`AddInput` 只看得见"之后"的帧**：`Subscriber::Open` 把读者游标设到当前最新序号
  （`Ring::AttachReader`），所以 AddInput 之前发布的历史帧不会被补上。
- **输出段在第一次 `Poll()` 才存在**。跨进程下游必须在 Merger 跑过一轮之后才能
  `Subscriber::Open`；不能靠"下游先起来、等 Merger 上线"。

### 3.2 输出线格式（小端，定长）

| 偏移 | 字段 | 类型 | 含义 |
|---:|---|---|---|
| 0 | `merged_ts_ns` | u64 | 本帧各输入时间戳的**最大值**（这批样本里最晚的采样时刻，不是本机墙钟） |
| 8 | `stride_bytes` | u32 | 每路在帧体中的字节数（= `MergerOptions::payload_bytes`） |
| 12 | `input_count` | u32 | 参与合并的路数（= `AddInput` 的次数，Start 后不变） |
| 16 | `body[input_count × stride]` | bytes | 按 `AddInput` 顺序拼接的**完整输入帧**（含各路自己的前 8 B 时间戳） |

总长 = `16 + N × payload_bytes`，无变长字段：下游不必先解长度才能切片；每路时间戳仍在
自己的槽位里，所以"最旧 / 最新"能从输出本身还原。帧体只拼接，不解释、不转换、不重排。

输入约定：每帧前 8 B 是 `u64` 纳秒时间戳（小端），其余是各路自己的数据；每帧必须**写满**
`payload_bytes`（通道允许短写；短写的尾部现在是 0，不是上一帧。Merger 仍按整槽搬运、不猜长度，尾部零会进合并帧）。

### 3.3 并发模型

- **单线程组件**，与 `dp::Ring` 同一纪律：`AddInput` / `Poll` / 析构只能由同一个线程调用。
  典型用法是放进一个 executor 的 `Step()`。
- 对输入而言它是**读者**：每条输入占一个读者槽位，每次 `ReadLatest` 会 `Touch` 续租
  （见 D-8 的约束）。
- 对输出而言它是**唯一写者**：所以输出通道回到"单写者 SPMC"，下游不需要任何额外同步。
- 内部没有线程、没有锁、没有条件变量、没有定时器；`Poll()` 就是"读 N 次共享内存 + 至多
  写 1 次共享内存"。

它自己**不做**跨进程搬运：输入段可以由别的进程创建（`AddInput` 只按名字打开），输出段
归本进程的 Merger 所有。跨进程时它仍然是"一次调度唤醒"的跳数成本，[17 §8.4](17-selfbuild-analysis.md)
的"同进程 inline < 100 ns"只在驱动与 Merger 同进程、同 executor 时成立——那是个部署选择，
不是本组件的保证。

## 4. 窗口语义：等"到齐"，不等"窗口关闭"

### 4.1 `sync_window_ns` 同时是两件事

| 角色 | 判据 | 失败时 |
|---|---|---|
| **时间戳容差**（语义） | 所有待合并帧的 `max(t_i) - min(t_i) <= sync_window_ns`（**闭区间**） | 丢掉最旧的一帧，本轮不产出 |
| **墙钟等待预算**（工程） | 待合并帧在本进程 `steady_clock` 上等待 `> sync_window_ns` | 丢弃该帧，计 `unpaired` |

两者共用一个参数是**刻意的**：组件只有一个可调参数，汇聚引入的额外延迟可以直接写成
"≤ 一个窗口"来预算，不需要解释"容差"和"耐心"为什么不一样。代价见 D-3。

注意两个时间轴**不可比**：帧时间戳可能来自传感器自己的时钟域，等待预算用本进程的
`steady_clock`。代码里没有任何一处拿两者相减。

### 4.2 每轮 `Poll` 的六步

记第 i 路的待合并帧为 `p_i`、时间戳 `t_i`：

1. 每路 `ReadLatest` 一次（非阻塞），把最新一帧读进输出缓冲里该路的槽位；
2. **超期清理**：上一轮遗留、等待已超过窗口的 `p_i` 丢弃，计 `unpaired`（本轮刚读入的帧
   豁免——否则小窗口配置下帧会在同一轮里还没机会配对就被判超期）；
3. 不是**所有**路都有待合并帧 → 本轮不产出（缺路期间其它路的数据不会堆积：每路只留一帧，
   会被"新帧顶旧帧"不断清掉）；
4. 全部到齐且 `max-min <= window` → 拼帧发布（`merged_ts = max`），本轮结束；
5. 全部到齐但超窗 → 丢掉**最旧**那一帧（计 `unpaired`），其余帧留着等它补齐或自己超期；
6. 某一路读成 `kTorn` → 本轮该路没有可用新帧，且槽位可能已是新旧混合，连它的待合并帧
   一起丢掉（计 `skipped`）。**半帧绝不发布。**

每轮最多产出**一帧**（每路最多一帧可对齐）。要更高吞吐就多调 `Poll`；它不缓冲历史，
读侧跳过的中间帧计 `skipped` 后丢弃。

### 4.3 用测试里的真实数字看语义

3 路、周期 1 ms、窗口 10 ms、每轮 `Poll`（`merger_deep_test` 用例 1）：

| 场景 | 三路时间戳偏移 | 结果 |
|---|---|---|
| (a) | 0 / 0 / 0 | 合并，`merged_ts` = 三路共同值 |
| (b) | 0 / 1 ms / 1 ms | 合并，`merged_ts` = 最大值（A 最旧） |
| (c) | 0 / 5 ms / 10 ms | **合并**（`span == window`，闭区间） |
| (d) | 0 / 11 ms / 11 ms | **不合并**：丢最旧的 A（`unpaired=1`），B/C 留着等 |
| (d') | A 补一帧到 11 ms | 立刻合并：A 是**新帧**，不是被丢的旧帧 |
| (e) | 永久错位 11 ms × 3 轮 | `merged` 不变，`unpaired +3`，`skipped +4`，**一帧都不出** |

窗口边界（用例 2）：差恰好 `== window` 合并；`window + 1 ns` 不合并，丢最旧；判定与
"谁是新的一侧"无关（只看 `|差|`）；`merged_ts` 永远是最大值，与 `AddInput` 顺序无关。

`window == 0`（用例 3）：退化为"只合并同一次 `Poll` 里一起读到的帧"。跨 `Poll` 必超期，
即使两帧时间戳完全相同。

### 4.4 两种策略的代价对照

| 维度 | **等所有写者到齐（本实现）** | 等窗口关闭（未实现） |
|---|---|---|
| 正常路径延迟 | 最后一个写者到达 + ≤ 1 个 `Poll` 周期 | 恒 ≥ 一个窗口（即使三路 1 ns 内到齐也照样等满） |
| 缺一路时 | 本轮不产出，下游看到**空档** | 可按固定节拍继续产出 |
| 帧完整性 | 恒 N 路，下游永远拿到"齐"的一帧 | 要么缺槽（下游要自己判 `count`），要么重复旧样本 |
| 下游能否区分"旧样本" | 无需区分（不存在旧样本） | 需要每槽一个 stale 位/序号，现在的 16 B 头装不下 |
| 实现复杂度 | 6 步状态机，无定时器、无每帧 deadline | 需要 deadline 队列 + 超时路径 + 每槽 stale 标志 + 固定节拍 |
| 输出速率 | ≤ min(各路速率, 1/`Poll`) | 固定 1/窗口 |
| 输出抖动 | 由最慢写者决定（可能忽快忽慢） | 由窗口决定（更平滑） |
| 死一路的后果 | 永久 0 输出（诚实：没有数据） | 冻结值继续输出（对控制环可能更危险：看起来还在跑） |

**为什么选"到齐"**：这一层的下游是融合/控制组件，"某一槽里塞着上一轮的旧样本"比"这一轮
没有新帧"更难排查——后者是显式空档，前者是**静默的错误数据**。本实现宁可少出帧，也不出
半帧/旧帧。代价是**可用性等于最慢写者的可用性**：任何一路死掉，输出就停（§5）。

反过来说，如果需要"固定节拍 + 允许冻结值"，那是一个**不同的组件语义**（需要 stale 标志、
需要下游明确接受），不该靠改这个组件的一个参数来偷偷实现。

### 4.5 延迟预算怎么写

- `merged_ts` 永远是**各槽位里的最大值**；如果本轮每一路都有新帧，它就是本轮的采样时刻；
- 每个槽位相对 `merged_ts` 的老化 **≤ `sync_window_ns`**（这是准入条件本身）；
- 因此相对"上游最新已发布帧"的滞后上界 = **`sync_window_ns` + 1 个 `Poll` 周期**：最多
  一个窗口的等待（某一路没新帧时用上一轮的 pending），加一个轮询周期。

由此得到唯一的调参纪律：**`Poll` 周期必须明显小于（最好 ≤）`sync_window_ns`**。`Poll` 比
窗口还慢时，上一轮的帧在下一轮一进来就已经超期，本该配对的帧会被 `ExpireStale` 先丢掉，
即使时间戳完全相同也合不上。这不是 bug，是"窗口兼作等待预算"的直接推论（D-3）。

## 5. 掉队写者：不阻塞，但会断流

### 5.1 "阻塞"的三种含义，逐一回答

| 含义 | 答案 | 依据 |
|---|---|---|
| 调用 `Poll()` 的线程会不会卡住？ | **不会**。N 次非阻塞 `ReadLatest` + 至多 1 次 `PublishEx`，没有 sleep / futex / 自旋等待 / 重试 | 用例 4：50 轮 `Poll`（轮间 2 ms）总耗时实测约 100 ms，断言上界 1 s；"每轮等满 50 ms 窗口"的实现至少 2.5 s |
| 缺路时会不会等一个窗口再返回？ | **不会**。第 3 步直接 `return 0` | 同上：每轮立即返回 |
| 会不会拿上一轮的旧帧凑数？ | **不会**。`Emit` 只在 `AllPending` 且 `span <= window` 时发生；发布后 `ClearPending`，同一帧不会被用第二次 | 用例 4 与 8 |

### 5.2 窗口 50 ms、A 停发 100 ms 的完整时间线

| 阶段 | A 的状态 | B 的状态 | `Poll` 的结果 | 计数 |
|---|---|---|---|---|
| 停发前 | 有 pending | 每 2 ms 一帧 | 正常合并 | `merged` 增 |
| 停发 0..50 ms | 无 pending（上一次已合并清空） | 持续有新帧 | **每轮 0**；B 的帧被下一帧顶掉 | `skipped` 增 |
| 停发 50..100 ms | 同上 | 同上 | 同上 | 同上 |
| A 用"当前时间戳"恢复 | 新帧 | 最新帧 | 同一轮合并（差值 ≤ 窗口） | `merged +1` |
| A 用"掉队期间该发但没发"的旧时间戳恢复 | 落后 82 ms > 50 ms | 最新帧 | **不合并**，丢 A；B 不受影响 | `unpaired +1` |

两个不直观但正确的细节：

1. **停发前若 A 还有一帧 pending，它能被"用"一次**。A 停发时如果那一帧还没配成对（比如
   B 当时没数据），它会在窗口内继续等；B 后续帧只要与它的时间差 ≤ 窗口，仍然会合并。
   这是**定义使然**（"窗口内的样本算同一时刻"），不是拿旧帧凑数：差值真的在容差内。
   但因为发布后 `ClearPending`，这一帧绝不会被用第二次，所以不会出现"同一份旧数据被反复
   发布"。
2. **恢复要付一到两帧**。A 恢复后的第一帧如果比 B 留下的 pending 新出超过一个窗口，它是
   "最旧"的那一侧，会被 `DropOldest` 丢掉（`unpaired +1`）；第二帧才合上。用例 4 把这条
   路径和"追上来就合并"都断言了。

### 5.3 永久错位

如果某一路的相位差**恒定**大于窗口（例如窗口 3 ms、两路相位差 5 ms），结果是**永久 0 输出**：
每轮"全部到齐 → 超窗 → 丢最旧"，丢掉一路后其余路等它，下一轮它带着更新的帧回来，再超窗。
`merged` 永远不涨，`unpaired` 每轮 +1，其余路的帧全部计 `skipped`。

这不是"退化对齐"，是**配置错误**：窗口小于实际相位差。判读方法见 §8——`unpaired` 与
`skipped` 同时稳定增长、`regressed` 为 0、且每路都在发帧（看各自通道的 `latest_seq`），
就说明是相位/窗口问题，而不是传感器掉线。

## 6. 独立缺陷：`many=true` 曾被校验接受（2026-12-16 已修复）

> 这一节和 Merger 的取舍无关，但它比"Merger 该不该存在"严重：**部署图可以合法地声明一个
> 运行期不存在的能力**。修复前的状态是：`deploy::Validate` 对 `many=true` **静默放行**，
> 只有 `Context::Build` 拒绝，而 `many` 在数据面没有任何实现。
>
> **已修（2026-12-16）**：现在 `many == true` 在 `deploy::Validate` 就是 error 级
> `E_MANY_UNSUPPORTED`（无论这条通道有几个发布者），`many == false` 且 ≥ 2 个发布者仍是
> `E_MULTI_PUBLISHER`。部署层与装配层终于说同一句话，只跑 `Validate` 的工具链不再被放行。
> §6.1–§6.4 保留修复前的证据与推演（那是"为什么必须改"的依据），§6.5 是落地后的代码与
> 实测，§6.6 起是修复后的口径。

### 6.1 `many` 曾经只是一张"校验放行条"

`deploy::ChannelSpec::many`（[deployment.h](../include/keel/deployment.h)）是一个声明位，
修复前它在仓库里**只有一个消费者**：`deploy::Validate` 的第 5 步——一条通道有 ≥ 2 个发布
组件时，`many == false` 报 `E_MULTI_PUBLISHER`，`many == true` 直接 `continue`。

除此之外：

- `Context::Build` **不看 `many`**，只要 publisher 数 > 1 就报 `E_CONTEXT_MULTI_WRITER`
  （[context.h](../include/keel/context.h)、[27 §3](27-context.md)）；
- 数据面 `dp::Ring::Publish` 只能由一个线程调用，没有任何多写者仲裁
  （[15](15-datapath-spec.md)、[14 §4.1](14-rebuild-from-scratch.md)）；
- `budget.h` 按 `ChannelSpec` 算每个通道的段大小，**完全不看 `many`**。

所以修复前 `many=true` 的准确状态是：**校验层放行、装配层拒绝、运行期不存在**。它是
"图上允许"的声明，不是"运行期能建"的能力。

修复后这个字段的语义反过来了：**声明成 true 本身就是错误**。字段本身保留（YAML/ABI
兼容），但只接受 `false`；`Validate` 报 `E_MANY_UNSUPPORTED` 时会直接写出"请拆成多条
通道 + 显式汇聚组件（Merger）"，而不是让用户去猜"到底哪一层不支持"。

### 6.2 修复前实测：`deploy::Validate` 0 条诊断，`Context::Build` 才拒绝

用 20 行探针构造同一张图（通道 `many_out`、两个发布组件 `lidar`/`camera`、一个消费组件
`fusion`），只改 `many` 一位（2026-12-16，x86-64，`/tmp/keel-md` 快照）：

```text
[Validate many=true ] diagnostics=0 has_error=0
[Validate many=false] diagnostics=1 has_error=1
ERROR E_MULTI_PUBLISHER: 通道 "many_out" 有 2 个发布者（lidar、camera）；多发布者必须在通道上显式声明 many
[Context::Build many=true] ok=0 error=ERROR E_CONTEXT_MULTI_WRITER: 通道 "many_out" 有 2 个发布者（lidar、camera）；数据面是单写者环，Context 无法装配多发布者。请拆成多条通道
```

`many=true` 时 `diagnostics=0`、`HasError=false`——**不是"拒绝"，是"静默接受"**。
错误只在 `Context::Build` 的 `error` 字符串里，而且只有在真的建 Context 时才会出现。

### 6.2.1 修复后实测：同一张图，三种写法都在 `Validate` 报 error

同一个探针（只改 `many` 一位、以及把发布者减到 1 个），2026-12-16 在 x86-64 上重跑
（`/tmp/keel-mf`，`g++ -std=c++17 -Wall -Wextra -Werror`）：

```text
[Validate many=false pubs=2] diagnostics=1 has_error=1
ERROR E_MULTI_PUBLISHER: 通道 "many_out" 有 2 个发布者（lidar、camera）；多发布者未实现（数据面是单写者环）：请拆成多条通道 + 显式汇聚组件（merger.h 的 Merger），而不是声明 many
[Validate many=true  pubs=2] diagnostics=1 has_error=1
ERROR E_MANY_UNSUPPORTED: 通道 "many_out" 声明了 many=true，但多发布者未实现：数据面是单写者环（一个环只有一个写者，多写者既没有互斥、到达顺序也不确定），Context 无法装配。请拆成多条通道，再用显式汇聚组件（merger.h 的 Merger）合并；本图这条通道实际有 2 个发布者（lidar、camera）。many 字段只为兼容旧配置而保留，只能写 false
[Validate many=true  pubs=1] diagnostics=1 has_error=1
ERROR E_MANY_UNSUPPORTED: 通道 "many_out" 声明了 many=true，但多发布者未实现：数据面是单写者环（一个环只有一个写者，多写者既没有互斥、到达顺序也不确定），Context 无法装配。请拆成多条通道，再用显式汇聚组件（merger.h 的 Merger）合并；本图这条通道实际有 1 个发布者（lidar）。many 字段只为兼容旧配置而保留，只能写 false
```

三条都 `has_error=1`，而且**一条通道只报一条**：`many=true` 时不再叠一条
`E_MULTI_PUBLISHER`（根因是那个声明）。第三条是关键——只有 1 个发布者也照样拒绝，
因为 `many` 本身就是"我要多发布者"的声明，而那个能力不存在。

工具链上的实测（同一快照，`keel-cli`）：

```text
$ keel-cli doctor --config many.conf      # 2 个发布者 + many: true
❌ 部署图校验         1 个 error，1 个 warning
                       ERROR E_MANY_UNSUPPORTED: …
$ echo $?                                  # 3（配置不合法）
3
$ keel-cli graph --config many.conf --out many.dot
ERROR E_MANY_UNSUPPORTED: …
keel-cli graph: 部署图校验失败，未导出      # 退出码 3，且不创建 many.dot
```

### 6.3 谁曾被这条"放行"骗到，现在谁拦得住

| 入口 | 修复前 | 现在 |
|---|---|---|
| `keel-cli` 的部署检查（`tools/keel_cli.cc`） | **会被骗**：只把 `Diagnostic::Level::kError` 计入失败，0 诊断 → 该检查项判"好" | **拦住**：`E_MANY_UNSUPPORTED` 是 error，`doctor --config` 退出 3 并打印诊断 |
| `keel-cli` 的导出路径（导出前跑 `deploy::Validate`，有 error 才退出 3） | **会被骗**：`many=true` 的图照样导出 | **拦住**：退出 3，且不创建 `--out` 文件（校验在打开输出之前） |
| `deploy::Validate` 本身（CI 门禁、脚本） | **会被骗**：这就是它的输出 | **拦住**：error 级诊断，`HasError == true` |
| `budget::Compute` / `budget::Check` | **会被骗**：按 `ChannelSpec` 算段大小，`many` 不参与 | 数字口径不变（它本来就不校验合法性），但图要先进 `Validate`；`budget.h` 头注释已写明"只对能建出来的图算预算" |
| `Context::Build` | **不会**：`E_CONTEXT_MULTI_WRITER`（但错误只在 `error` 字符串里） | 仍然拒绝，降级为**兜底**：部署层已经拦过，这里防的是绕过 `Validate` 直接装配 |
| 直接用 `Publisher::Create` 的应用 | 不会被"骗"，但会以另一种方式失败：第二个 `Create` 拿到 `nullopt`，没有"这是多写者"的解释 | 不变（这条路径本来就不看部署图） |

修复前只有真正建 `Context` 的那条路径会拦住它，任何"先校验、再导出/预算/排期"的工具链
都会认为这张图合法。现在**部署层先拒绝**，工具链看到的是同一条 error。

### 6.4 测试曾把缺陷写成规格（已改）

`tests/deployment_test.cc` 的 `TestMultiPublisher()` 末尾修复前是：

```cpp
// 显式声明 many 后，多发布者是规格允许的（docs §5.3）。
GraphSpec many = graph;
many.channels[0].many = true;
ExpectNoError(keel::deploy::Validate(many), __LINE__);
```

这条断言测的不是"many 能用"，而是"**Validate 不报错**"。后果是：任何人搜"many 有没有
实现"，都会先看到一条绿色的 `ExpectNoError` 和一句"规格允许"。**这是把缺陷固化成了规格。**

它已经按"改规格"的方式改掉了，现在是三条断言：

```cpp
// many=true 以前是一条"校验放行条"……现在它是错误：多发布者没有实现，声明即拒绝。
GraphSpec many = graph;
many.channels[0].many = true;
ExpectCode(keel::deploy::Validate(many), "E_MANY_UNSUPPORTED", Diagnostic::Level::kError,
           __LINE__, {"out", "many", "未实现", "单写者", "拆成多条通道", "Merger", "lidar",
                      "camera"});

// many=true 但只有 1 个发布者也要报错：many 本身就是"我要多发布者"的声明。
// …ExpectCode(..., "E_MANY_UNSUPPORTED", ...);
```

- 断言的是 **code + level + 消息里给出出路**，不是"文案是什么"；
- 顺带钉住"many=false + 2 个发布者仍是 `E_MULTI_PUBLISHER`"这条既有行为，防止回退；
- 同时改口径的地方：[02 §5.3/§5.4](02-api.md)、[40](40-yaml.md) 的 YAML 键说明、
  [01 §5.3](01-architecture.md) 的校验项、[14 §4.6](14-rebuild-from-scratch.md)、
  [27 §8](27-context.md) 的差距表、[60 §3.3](60-profiles.md)、`include/keel/{deployment,
  budget,context,config,yaml}.h` 的注释，以及 `tools/graph_export.md`。

### 6.5 修法（已落地）：两个错误码让两层说同一句话

修复前 `deploy::Validate` 第 5 步是这样（[deployment.h](../include/keel/deployment.h)）：

```cpp
const auto pub = publishers.find(channel.name);
if (pub == publishers.end() || pub->second.size() < 2 || channel.many) {
    continue;  // 显式声明 many 时允许
}
```

现在它把"声明了 many"和"没声明但确实有多个发布者"分开报，**两者都是 error**，
而且都直说要拆通道 / 用 Merger：

```cpp
std::vector<std::string> names;
if (pub != publishers.end()) {
    names = detail::ComponentNames(graph, pub->second);
}
if (channel.many) {
    // E_MANY_UNSUPPORTED：many 本身就是"我要多发布者"的声明，而那个能力不存在。
    // 消息里带通道名、实际发布者列表、以及退路（拆通道 + Merger）。
    continue;
}
if (names.size() >= 2) {
    // E_MULTI_PUBLISHER：默认规则（单写者）被违反；消息不再提"显式声明 many"，
    // 因为那条出口已经堵上。
}
```

三条设计取舍：

1. **两个错误码，不是一个**。`E_MULTI_PUBLISHER`（"默认规则被违反"）与
   `E_MANY_UNSUPPORTED`（"声明了一个不存在的能力"）是两种不同的用户错误，
   修法也不同（前者删一个 output，后者删 `many: true` 或拆通道）。合成一条会让
   "我想开多写者"和"我不小心写了两个 output"得到同一句提示。
2. **一条通道只报一条**。`many=true` 是根因，此时不再叠一条 `E_MULTI_PUBLISHER`
   （与 `E_TYPE_*` 的"根因只报一次"同例），否则一个明显的问题会印两遍。
3. **`many` 字段保留但不删**（见 §6.5.1）。

#### 6.5.1 为什么保留 `ChannelSpec::many` 而不是删掉

1. **诊断质量**：删字段后旧 YAML/文本里的 `many:` 会变成"未知键"，用户看到
   "格式错误"，而不是"多发布者未实现，请拆通道 + 用 Merger"——后者才是他要的答案。
2. **兼容**：`ChannelSpec` 是公开结构体（`keel-cli`、`keel analyze`、CI、用户配置都在用），
   删字段是源码不兼容；保留一个"只接受 false"的字段是**行为**变更，不是接口变更。
3. **诚实**：字段存在 + 注释写明"只接受 false + 为什么"比"悄悄删掉、让旧配置报未知键"
   更能说明"这个能力没实现"。缺的能力应该在加载期被点名，而不是在解析期被当成拼写错误。

代价是结构体里留了一个"永远只能填 false"的字段。这是有意的：它是**墓碑**，
写着"这里曾经有一个承诺，我们没有兑现，于是改成明确拒绝"。

### 6.6 它不是 Merger 的实现，Merger 也不是它的替代

| | `many=true`（部署层） | `Merger`（组件层） |
|---|---|---|
| 拓扑 | **1 条通道 × N 个写者**（不存在的拓扑） | **N 条通道 × 每条 1 个写者 → 1 条通道** |
| 单写者不变量 | 破坏（声明阶段就拒绝） | 保护（合并后仍是单写者） |
| 谁写共享内存 | 多个进程/线程写同一段（没有互斥） | 只有 Merger 一个写者写输出段 |
| 时间对齐 | 没有这个概念 | 有（窗口 + 丢最旧） |
| 实现状态 | 字段保留、只接受 `false`；`true` → `E_MANY_UNSUPPORTED` | 已实现、已测（8 + 9 个用例） |
| 失败可见性 | 部署期：`E_MANY_UNSUPPORTED` / `E_MULTI_PUBLISHER`；装配期兜底：`E_CONTEXT_MULTI_WRITER` | `Stats` + `output_ready()`（运行期） |
| 延迟 | —（不存在） | + N 次读 + 1 次写 + 对齐等待 |

两者解决的是**不同的拓扑问题**。Merger 不能实现 `many`：它要求每条输入通道已经存在且
各自只有一个写者，也无法给"两个写者写同一个环"提供互斥。反过来，`many` 也替不掉
Merger：即使哪天真的实现了 MPSC 环，"同一时刻的几路样本怎么配对"仍然要有人做。
现在部署层把话说死了：`many: true` 直接是 error，所以"Merger 是多余的吗"这个问题
不会再有第二个答案。

### 6.7 对"merger 该不该存在"的影响

- "如果 `many` 已经能解决，Merger 就是多余的" —— **前提不成立**：`many` 没有解决任何
  运行期问题。修复前 `many=true` 的图在 `Context::Build` 处必然失败，而在只跑 `Validate`
  的工具链里又"看起来合法"；修复后它在 `Validate` 就失败。
- Merger 也**不是**"多写者支持"：它把多写者问题改写成"多通道 + 对齐"，拓扑变了。把它
  宣传成"多写者的答案"是叙事错误（D-6）。真正的多写者支持只有两条路：MPSC/MPMC 环
  （推翻零 RMW，见 [14 §2](14-rebuild-from-scratch.md)）或改拓扑用 Merger。
- **`many` 的窟窿已经补上，Merger 的接线还没做**：前者曾是"有声明、没实现、还被测试
  背书"的假账，现在改成加载期明确拒绝；后者是"有实现、没接线"的欠债，仍在 §11.3 里
  按选项 A/B/C 处理。

## 7. 谁消费合并后的结果

**一个通道，一帧。** 输出是一条普通 SPMC 通道：

| 项 | 值 | 说明 |
|---|---|---|
| 通道名 | `MergerOptions::output_channel` | Merger 是创建者（唯一写者） |
| 载荷 | `16 + N × payload_bytes` | 一帧 = 所有 N 路的样本 |
| `delivery` | `kLatest` | 慢读者按"最新"跳帧，汇聚组件不因下游慢而阻塞 |
| `depth` | `MergerOptions::depth` | 必须是 2 的幂；输出槽位会被整帧覆盖 |
| `max_subscribers` | 8 | `Merger::kOutputMaxSubscribers` |
| 建立时刻 | 第一次 `Poll()` | Start 之前 `Subscriber::Open` 必然失败 |

消费契约：

- 下游必须用 `merger.output_options()` 的布局去 `Open`（`payload_bytes` 依赖路数，不能猜）；
- 一次 `Read` 得到**一整帧**：`input_count` 路全在帧体里，按 `AddInput` 顺序；
- 切片：第 i 路 = `body + i * stride_bytes`，每片就是该路的**原始帧**（含它自己的时间戳）；
- 不需要（也无法）分别订阅"合并后的某一路"：想要单路就直连那条输入通道，不要经过 Merger；
- 合并帧本身是普通载荷，所以可以再接一个 `Merger`（级联）、可以进 `Recorder`、
  可以走 `e2e`/`cdr`/`gateway`——它没有任何"特殊帧"标记。

一个副作用值得记住：**输出段归 Merger 所有**。Merger 析构/进程退出后，输出段随之消失，
下游会看到段被 unlink（已映射的段仍可读，但不再有新帧）。也就是说，Merger 是它输出通道
的生命周期所有者，不能"先起下游、等 Merger 补上"。

## 8. 失败模式与计数判读

### 8.1 四个计数器

| 计数器 | 计的是 | 触发条件 |
|---|---|---|
| `merged` | 成功发布的合并帧数 | 每成功 `Emit` 一次 +1 |
| `unpaired` | 有数据但没能进入任何合并帧的**输入帧** | (a) 超窗被丢的最旧帧；(b) 等待超预算被丢的帧 |
| `skipped` | 被"更新"顶掉的**输入帧** | 同路缓存被新帧顶替；读侧按最新帧跳过的中间帧（序号差）；`kTorn` 作废的待合并帧 |
| `regressed` | 时间戳比上一帧小的**输入帧** | 只看该路自己，与其它三个计数器**正交** |

`merged` / `unpaired` / `skipped` 三者互斥（一帧最多记一次）；`regressed` 可与任一者同时
记（一帧可以既倒退又被合并/丢弃）。首次读取只建立序号与时间戳基线，不回溯统计 Merger
挂上之前的帧。输出发布失败时（`kLatest` 下不应发生）整批帧按 `unpaired += N` 计，不假装成功。

### 8.2 症状 → 判读

| 症状 | `merged` | `unpaired` | `skipped` | `regressed` | 判读 |
|---|---|---|---|---|---|
| 某一路彻底停发 | 停 | 只在"它死时还留着一帧 pending"时 +1（该帧超期） | 持续增（其余路新帧顶旧帧） | 0 | 输出断流；先查该路通道的 `latest_seq`。注意：其余路一直在发帧时，它们的待合并帧是被**顶掉**（`skipped`）而不是超期（`unpaired`） |
| 某一路相位差 > 窗口 | 停 | 每轮 +1 | 增 | 0 | 配置错误：窗口 < 实际相位差（§5.3） |
| 上游时钟回拨 | 继续（`merged_ts` 可能倒退） | 超窗时 +1 | — | 增 | 唯一信号就是 `regressed`；`unpaired` 分不清"掉线"和"拨表" |
| `Poll` 比窗口还慢 | 偶发/0 | 增 | — | 0 | 提高 `Poll` 频率或加大窗口（§4.5） |
| 输入 depth=1、写者高频 | 偶发少帧 | 0 | 增（含 `kTorn`） | 0 | 撕裂读被正确丢弃；加大输入 depth |
| 输出段建不出来 | 0 | 0 | 0 | 0 | `output_ready() == false`；**没有原因字符串**（D-2） |
| 输入开认证、验签失败 | 少帧/停 | 0 | 增 | 0 | 与 `kTorn` 混在 `skipped` 里（D-10） |
| 槽位完整性校验（`kCorrupt`） | 不变 | 0 | 0 | 0 | 坏帧被静默忽略（D-12）；channel 层目前还没暴露这个开关 |

监控建议的最小规则（因为 `Stats` 没有逐路维度，见 D-1）：

1. `merged` 在 1 s 内不涨 → 输出停了，先看是不是某一路死；
2. `merged` 不涨且 `unpaired`/`skipped` 都在涨 → 相位/窗口配置问题，不是掉线；
3. `regressed` 涨 → 上游时钟域问题，检查该路传感器的时间戳；
4. `unpaired + skipped + merged` 的增长速度 ≈ 各路发布速率之和 × `Poll` 间隔的量级，
   可以用来反推 `Poll` 有没有跑够。

## 9. 测试覆盖与真实结果

两个测试都在 `-Wall -Wextra -Werror` 下零警告编译，全部通过：

| 目标 | 用例数 | 结果（2026-12-16，x86-64 Release） |
|---|---:|---|
| `tests/merger_test.cc` | 8 | PASS（`PASS: all merger tests passed`） |
| `tests/merger_deep_test.cc` | 9 | PASS（`PASS: all merger deep tests passed`） |
| 整树全量 ctest | 72 | **69/72**（同一快照）。3 个失败都不是 Merger：`phase_test`（宿主 load≈30 的单次抖动，单独重跑 100% 通过）、`channel_auth_test`（`channel.h` 认证的在途改动，验签/单向开认证的断言失败）、`keel_run`（新 CLI 端到端目标，19 项失败）。后两者是在本快照前后十几分钟内才落地的 |

为什么判据是"两个 target"而不是"整树"：多 agent 同改一棵树时，"整树全绿"对单个
agent 不可判定——这一轮先后出现过 `src/capi.cc` 漏 `kCorrupt`、`tests/ring_integrity_test.cc`
未声明符号、`channel_auth_test` / `keel_run` 失败，没有一项属于 Merger。Merger 能负责的
是：**它自己的两个可执行目标在当前树上编译通过、运行通过、且在 `ctest` 里是绿的**
（`ctest -R merger` → 2/2）。这个快照里 `channel.h` 已经带 `auth`、`integrity`，
`dp::ReadStatus` 已经带 `kCorrupt`，所以这不是"对着旧树测的"。

> 结论口径：**本交付不声称"整树全绿"**；它声称的是 Merger 的两个目标绿、且当前树上
> 的失败项与 Merger 无交集。整树的红是并行开发的在途状态，不是本文件的判据。

### 9.1 `merger_test`：装配契约 + 基本语义（8 个用例）

| # | 覆盖 |
|---|---|
| 1 | 两路同一时间戳 → 一帧，头/长度/两路内容逐字节正确；不重复吐同一帧 |
| 2 | 差 < 窗口合并、差 > 窗口丢最旧、留下的帧后续仍能用、`== 窗口` 合并 |
| 3 | 只有一路有数据：不输出、不阻塞、新帧顶旧帧计 `skipped`、等待超窗口计 `unpaired` |
| 4 | 快路灌 200 帧 + 慢路静默：积压按 `skipped` 丢弃，输出不堆积（无隐藏缓冲） |
| 5 | 三路缺一路不输出；补齐后按 `AddInput` 顺序合并 |
| 6 | 输出是普通通道：多订阅者都读得到；布局错配被拒 |
| 7 | 装配期校验：`Create` 参数、重复/尺寸/自环、Start 后冻结 |
| 8 | `kQueue` 上游：只取最新帧并释放水位，不反压上游，跳过按 `skipped` 计 |

### 9.2 `merger_deep_test`：边界与失败模式（9 个用例）

| # | 覆盖 | 关键断言 |
|---|---|---|
| 1 | 3 路偏移 0/1/10/11 个周期 | 逐字节槽位内容、`unpaired`/`skipped` 精确值、永久错位的 3 轮账 |
| 2 | 窗口边界 | `== window` 合并、`window+1 ns` 不合并、方向无关 |
| 3 | 窗口 0 | 只认同轮读到的帧；跨轮必超期；差 1 ns 也不行 |
| 4 | 写者掉队 100 ms（窗口 50 ms） | 不产出、不阻塞（50 轮 < 1 s）、不拿旧帧凑数、恢复路径 |
| 5 | 时间戳倒退 | 照常合并（`merged_ts` 倒退）、超窗丢最旧、`regressed` 精确计数 |
| 6 | fork 双进程各一个写者 | 合并帧逐字节正确（父进程打开子进程建的段） |
| 7 | 3 线程并发写 | 300 ms 内 `published=4,048,535`、`merged=392,183`、输入 `torn=1/2/0`、**0 个半帧** |
| 8 | 输入 depth=1 必然撕裂 | `a_published=13,007`、`torn(a)=2,051`、`merged=2,000`、**`corrupt=0`** |
| 9 | 单路退化 | 等于"加 16 B 头的转发"；一轮前连发两帧只取最新，旧帧计 `skipped` |

两点读法：

- 用例 7 的 `published : merged ≈ 10 : 1` 不是"丢帧 bug"：3 个写线程全速灌、`Poll` 每轮
  只对齐一组，中间帧按设计计 `skipped`。这个用例要证明的是**每个槽位都是某一帧的完整拷贝**
  （帧内序号 + 填充图案自洽），不是吞吐。这些数字随宿主负载明显波动（同一用例在高负载
  机器上另一次是 `published=3,750,248` / `merged=117,429`），只有"0 个半帧"是硬判据。
- 用例 8 的 `torn(a)` 证明撕裂路径确实被走到，`corrupt=0` 证明半帧没有漏出去。撕裂次数
  随调度大幅波动（同一用例两次跑分别是 `2,051` 和 `9`），用例的判据只写了 `torn(a) > 0`，
  没有写死具体值——这是对的，别把它当稳定性指标。

### 9.3 没覆盖的

- **没有性能基准**：`published=4,048,535` / `merged=392,183`（300 ms，含 3 个写线程竞争）
  只能说明"单线程能跟上这个量级"，不是 p50/p99 延迟数据，没有绑核、没有隔离。
- 没有覆盖 `ChannelOptions::auth` 打开的输入的合并（见 D-10）。
- 没有覆盖"`Poll` 早于 `AddInput`"、"输出段建不出来"这两条**静默失败**路径（D-2）的
  可观测性——因为现在没有任何可观测的东西可断言。
- 没有故障注入（丢帧/乱序/延迟发布）下的对齐行为；`fault::Injector` 还没接到这里。
- 没有 64 路、大载荷（MB 级）的规模测试；内存放大只能是手算（§10）。

## 10. 边界、代价与已知缺陷

### 10.1 明确不做（不是缺陷，是范围）

- 不插值、不重采样、不取最近邻：只拼同一窗口里**已经存在**的帧；
- 不做历史缓冲（每路只留一帧）：`Poll` 太慢时中间样本不会补发；
- 不做多线程：与 `dp::Ring` 一样是单线程组件；
- 不做时钟同步/漂移补偿：时间戳的**含义**由上游负责；
- 不强制时间戳单调：只计 `regressed`，`merged_ts` 可以倒退，下游不得假设单调；
- 不支持混合尺寸：所有输入的 `payload_bytes` 必须相等（要混合尺寸由上游先补齐）。

### 10.2 缺陷（**未静默修复**，仅记录）

| # | 级别 | 问题 | 影响 / 建议 |
|---|---|---|---|
| D-1 | P2 | `Stats` 只有 4 个**聚合**计数，没有逐路维度（没有 per-input 的 `last_ts` / pending 年龄 / unpaired） | 掉队时无法定位是哪一路；只能外部直读各输入通道。建议加 `input_stats(i)` |
| D-2 | P2 | `Start` 失败没有原因；更糟的是**第一次 `Poll` 早于 `AddInput` 会把 Merger 永久钉死**（`started_=true`、`output_ready_=false`、`AddInput` 从此返回 false、`Poll` 永远 0） | 配置错和"还没装配完"表现相同。建议显式 `Start()` 返回状态码，或至少把失败原因记下来 |
| D-3 | P2 | 容差与等待预算是**同一个参数**：无法表达"时间戳容差 1 ms、但愿意等 50 ms"；且 `Poll` 周期必须 ≤ 窗口 | 高精度传感器 + 慢写者的组合只能二选一。建议拆成 `tolerance_ns` / `patience_ns`（默认相等，保持现语义） |
| D-4 | P2 | 没有内存/带宽预算：`kMaxInputs=64` × 任意 `payload_bytes`（≤ 4 GB-16）都接受，`out_frame_` 与输出段按此分配 | 64 × 4 MB 时 `out_frame_` 已是 256 MB，输出段还要再乘 `depth`（depth=16 即 4 GB，通常直接建不出来）；`budget.h` 的核算看不到它。建议 `Create` 接一个上限或走 `budget.h` |
| D-5 | P2 | 输入帧必须**写满** `payload_bytes`；短写的尾部是 0，Merger 按整槽搬运 | 尾部零会进合并帧，下游分不出「没写」和「写了零」。上游仍应写满定长帧 |
| D-6 | P3 | **命名与叙事**：叫"多写者汇聚"，机制却是"多通道对齐"；`docs/01`/`14`/`17` 把它当成多写者的答案 | 读者会以为 `many=true` 有实现。建议改名（如 `TimeAlignedJoin`）或在文档里统一口径。**`many=true` 本身不是 P3，见 §6** |
| D-7 | P3 | `kQueue` 输入被**静默按 latest 读**（`ReadLatest` 无视 `delivery`），上游"不丢帧"的承诺在汇聚点失效 | 已文档化（头注释），但 `AddInput` 不拒绝、不告警。若上游确实是队列语义，应在装配期显式说明 |
| D-8 | P3 | 输入读者槽位靠 `ReadLatest` 里的 `Touch` 续租；**`Poll` 间隔必须 < 输入通道 `lease_timeout_ns`（默认 200 ms）** | 超过后写者可驱逐该读者槽位并复用；Merger 不会重新 attach。约束没写进头文件 |
| D-9 | P3 | 每帧**两次全量拷贝**：读 N × payload + 发布 (16 + N × payload)；[17 §8.4](17-selfbuild-analysis.md) 承诺的"只做指针转交、零拷贝"没有实现 | 大载荷（MB 级）时放大 N 倍。头文件已如实写"读一次 + 发布一次"，是 docs/17 的承诺过期 |
| D-10 | P3 | **认证在汇聚点终止**：输入通道的 `auth` 会被 `AddInput` 透传并验签（失败返回 `kTorn`，混入 `skipped`），但 `MergerOptions` 没有 auth 字段 → 输出通道**永远不签名** | 刚落地 e2e 认证的部署会在这里出现一个"认证断点"；且验签失败与撕裂读在计数上不可分 |
| D-11 | P3 | 文档漂移：`docs/02-api.md` §19 把 `Stats` 写成三项（漏 `regressed`） | 以头文件为准；`docs/23` 是生成物，未手改 |
| D-12 | **P1** | `dp::ReadStatus::kCorrupt`（槽位 CRC-32C 不符，**数据坏了**）落进 `DrainOne` 的 `st != kOk` 兜底分支，与 `kEmpty`（**没有数据**，正常）得到同样的处置：**不计数、不清 pending**，于是"上一轮的旧帧 + 另一路的新帧"会继续合并，静默吞掉一次完整性故障 | 与 `kTorn` 的处置也不一致（`kTorn` 会丢 pending）。**今天就可触发**：`ChannelOptions::integrity = Integrity::kOn` 已经落地（2026-12-16 15:44），而 `AddInput` 会把 `in_opts` 原样传给 `Subscriber::Open`，所以任何开了完整性校验的输入通道都能走到这条分支。修法见 §10.3 A |

**没有发现正确性 bug**：没有内存越界、没有未初始化读、没有半帧发布路径、没有 `kTorn`
被当成 `kOk` 的情形。以上都是可观测性、可配置性或叙事问题，按任务规则**没有动 `merger.h`**。
D-12 是唯一的例外：它不是可观测性问题，而是**处置错误**——`kCorrupt` 被当成 `kEmpty`，
而且 `integrity` 开关已经落地，所以它不是"将来"，是现在。

### 10.3 如果要修（本文只记方案，不改代码）

#### A. `kCorrupt`：必须与 `kEmpty` 分开

现状（`Merger::DrainOne` 的兜底）：

```cpp
if (st != dp::ReadStatus::kOk) {
    return;  // kEmpty / kTooSmall / kNotInitialized / kCorrupt 全落这里
}
```

`kTorn` 在上面单独处理了，所以这条兜底实际覆盖的是"没有新帧"（`kEmpty`）、"布局不对"
（`kTooSmall`/`kNotInitialized`，装配期就该排除）以及"**数据坏了**"（`kCorrupt`）。三者
的处置完全不同：

| 状态 | 含义 | 该做什么 |
|---|---|---|
| `kEmpty` | 没有新帧，正常 | 保留 pending，等下一轮 |
| `kTorn` | 拷贝期间被覆盖，**可能半新半旧** | 丢 pending，计 `skipped`（现状，正确） |
| `kCorrupt` | 帧已写完、标记稳定，但 CRC-32C 不符：**内容坏了** | 丢 pending，计一个**独立**的 `corrupt` |

把它当 `kEmpty` 的后果不是"发布了坏数据"（坏槽位不会被读进输出缓冲——ring 在拷贝**之前**
校验，`kCorrupt` 时 `out` 一个字节都不写），而是**更隐蔽**的一种：

1. 坏帧被静默忽略，上一轮的 pending 留着，继续和别路的新帧配对、发布——下游看到的
   `merged_ts` 是旧的，却没有任何信号说明"这一轮最新样本坏了"；
2. 没有任何计数器（ring 的 `corrupt` 计数不在 Merger 的 `Stats` 里），监控无法报警；
3. 与 `kTorn` 的处置自相矛盾：两者都"拿不到可用新帧"，一个丢 pending 一个不丢。

建议改法（约 6 行，不改任何现有签名）：

```cpp
if (st == dp::ReadStatus::kCorrupt) {
    // 数据坏了：坏槽位不能当样本，也不能让上一轮的旧帧顶替它去配对。
    in.has_pending = false;
    ++stats_.corrupt;  // 新字段：与 skipped 分开，完整性故障必须能单独报警
    return;
}
if (st != dp::ReadStatus::kOk) {
    return;
}
```

配套三件事：

- `Stats` 加 `corrupt`（与现有 4 个计数正交，不改变它们的互斥关系）；
- 更新 [02 §19](02-api.md) 的 `Stats` 描述（它现在连 `regressed` 都漏了）；
- `merger_deep_test` 加一个用例：用 ring 的 `integrity` 开关构造一个坏槽位，断言
  `corrupt` 精确计数、且输出里没有该帧。前置条件已经满足：`ChannelOptions::integrity`
  （`Integrity::kOn`）在 2026-12-16 已落到 `channel.h`，通道层会透传并让
  `Subscriber::ReadLatest` 返回 `kCorrupt`；用例只需要构造一个写坏 CRC 的槽位（ring 层
  测试 `ring_integrity_test` 已有现成手法）。

如果坚持不加字段（例如为了保持 `Stats` 的内存布局），最低限度也要 `in.has_pending = false`
并计 `unpaired`——但"数据损坏"和"没配上对"混在一个计数里，等于放弃了报警能力，不推荐。

#### B. `many=true`：见 §6（已修）

它曾比 Merger 的任何缺陷都紧急，已单列成 §6（含修复前的实测证据、被误导的工具链、把缺陷
写成规格的那条测试断言、以及落地后的两个错误码）。现在已经落地：**`many` 被当成
"未实现"而不是"已允许"**——`Validate` 报 error 级 `E_MANY_UNSUPPORTED`。

## 11. 这个模块该不该存在

### 11.1 该存在，但不是"因为它替代了多写者"

三条理由，按分量排序：

1. **它保住了数据面的核心不变量。** 多源输入是真实需求；实现它的方式只有"改环"或"加
   汇聚点"。改环要付 RMW 与不确定到达顺序的代价，而那是整个数据面性能论证的地基。只要
   团队还认这条地基，就必须有一个这样的组件——哪怕它只是一个 580 行的 header。
2. **它把策略变成了可测、可计数的东西。** 窗口、丢最旧、超期、撕裂、时钟回拨，每一条都
   有明确计数和 17 个用例。环内多写者做不到这一点：竞争条件下的"谁先到"无法用 `Stats`
   解释。
3. **它是唯一实现的"多生产者"路径。** `many=true` 在运行期不存在，而且部署层现在会直接
   拒绝它（`E_MANY_UNSUPPORTED`）；所以"多路数据进一路"这件事，今天只有 Merger 能做。

### 11.2 但它现在的**状态**配不上它的叙事

- **零生产调用点**：`include/`、`src/`、`examples/`、`tools/` 里没有任何代码引用 `Merger`；
  它的消费者只有两个测试。`context.h` / `graph.h` / `deployment.h` 没有"汇聚节点"的概念，
  `budget.h` 不算它的内存，`metrics` 不采它的计数。
- **没有部署支持**：装配一个 Merger 要手写 `N × Publisher::Create` + `AddInput`，还要保证
  "先建输入、再 AddInput、先 Poll 一次、再开下游"这套时序。这不是"组件层已完成"，只是
  "类可用"。
- **`many=true` 与它的矛盾已经消除**（2026-12-16）：以前部署层放行"多写者"、运行层拒绝，
  而文档里又把 Merger 说成多写者的答案，三种说法不能同时成立；现在部署层也拒绝
  （`E_MANY_UNSUPPORTED`），只剩"Merger 是可选的汇聚点"这一种说法。

### 11.3 三个后续选项（按代价排序）

| 选项 | 做什么 | 判据 |
|---|---|---|
| A. 接线（推荐） | 部署层加"汇聚节点"（N 输入 1 输出 + 窗口），`Context::Build` 自动建 Merger，`budget.h` 计入输出段，`Stats` 进 metrics | 有一个 `examples/` 用 `Context` 跑通"3 路 → 1 路"；否则它永远只是库 |
| B. 降级为"模式库" | 明确写"这是可复制的模式，不是数据面特性"，从 `docs/01` 的组件清单里去掉 | 至少不再出现在"架构能力"列表里 |
| C. 删除 | 只在确定不做多源对齐时选 | 若两个迭代内没有任何调用点，删掉（连同 32 + 49 KB 的两个测试）比留着一个"看起来支持"的假象更诚实 |

**我的判断**：选 A，退一步选 B。**不要选 C**——多源对齐的需求是真的，而重写一遍只会
得到同样没有文档、没有测试的版本；这份实现和它的测试是资产，缺的只是接线与口径。

### 11.4 正面回答"如果 `many` 已经能解决，merger 就是多余的"

`many` 没有解决它：`many=true` 曾经只是一个让 `deploy::Validate` 闭嘴的布尔位，`Context::Build`
照样拒绝，数据面照样只有一个写者；现在连 `Validate` 都拒绝（`E_MANY_UNSUPPORTED`），
声明它只会得到一条 error。所以**"merger 多余"这个结论的前提不成立**。

但要说清楚另一半：**merger 也不是 `many` 的实现，不能拿来给 `many=true` 背书**。它做的
是另一件事——把"N 条单写者通道"对齐成一条。真正多余的不是这个模块，而是"我们已经支持
多写者"这句话。

## 12. 复现

```bash
# 本机（Linux）：
bash scripts/build_linux.sh --target merger_test --target merger_deep_test
ctest --test-dir build/linux -R merger -V
ctest --test-dir build/linux --output-on-failure     # 全量（项数随他人新增变化：15:33 快照 69 项，15:46 快照 72 项）
```

```powershell
# 从 Windows 工作站跑远端（本文数字都来自这台 x86 测试机）：
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-md -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-md -InRepo -Command "bash scripts/build_linux.sh --jobs 8"
```

## 13. 参考

- `include/keel/merger.h`——实现与逐条契约（头注释比本文更细的地方以头文件为准）
- `tests/merger_test.cc` / `tests/merger_deep_test.cc`——17 个用例
- [14 §4.1 语义收窄](14-rebuild-from-scratch.md)（单写者是不变量）、
  [14 §4.6 显式合并组件](14-rebuild-from-scratch.md)、
  [17 §8.4 多写者的"一跳"](17-selfbuild-analysis.md)、
  [12 D-05 Merger inline 只能解决同进程](12-audit.md)
- [27 Context](27-context.md)（`E_CONTEXT_MULTI_WRITER`、单写者环）、
  [02 §19 快照后新增模块](02-api.md)、[15 数据面规格](15-datapath-spec.md)
