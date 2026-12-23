# 19 · Supervisor：降级链执行器

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-16。
> 说明：x86-64 实机；`supervisor_test` 15 个用例 ALL PASS（含新增的动作收尾与析构两态，
> 见 §7 / §9）；ASan / TSan 见 §9。

> 结论先行：`include/keel/supervisor.h`（header-only）补上了 [01 §11.2](01-architecture.md) 里
> "降级链由 Supervisor 执行"的那一环，也就是 [02 §14.1 U-15](02-api.md) 登记的部分兑现。
> 它把**触发源 → 防抖确认 → 级别迁移 → 动作执行 → 保守恢复**做成一条可测的状态机，
> 业务决策（几级、什么条件、每级做什么）全部由调用方声明。
>
> 三条最容易被质疑的决策，先给结论：
>
> | 问题 | 结论 | 一句话理由 |
> |---|---|---|
> | 动作失败怎么办 | **不重试，升级到下一级**；每一级在一次降级事件里只试一次 | 失败说明系统比预期更坏，把剩余时间预算花在同一条已失败的通路上是拿风险换重试；升级是朝更安全方向的单调搜索 |
> | 怎么恢复 | **逐级 + 静默期 + 从 kSafeStop 起必须显式确认** | "刚停下就自动恢复"是真实系统里最危险的抖动 |
> | 多触发源同时故障 | **取最严一级**（Level 序号最大者），只执行该级动作 | 与上报顺序、Tick 对齐无关；较轻的级别在更严的级别下没有意义 |

---

## 1. 问题：现在只有"报警"，没有"之后怎么办"

`health.h` 的看门狗把状态从 `kOk` 推到 `kDegraded`、`kFatal` 就结束了。
`examples/robot_app.cc` 里感知卡死 300 ms，能做的只是把状态变化打进日志——
`kFatal` 之后没有任何动作被触发。这在演示里够用，在车上不够用：

- 失效处理不是"报警然后停"，而是**有等级的降级**：降感知频率 → 限速 → 靠边停车；
- 降级必须**可恢复**，否则一次误报就让车停在路上；
- 降级动作本身也会失败（刹车指令发不出去），这时需要有下一步。

[01 §11.2](01-architecture.md) 已经规定"降级链在 deployment 中声明，由 Supervisor 执行，
中间件只提供机制"。本模块就是那个执行者；它**不**内置任何业务判断。

### 1.1 它做与不做的事

| 做 | 不做 |
|---|---|
| 收集触发源、防抖确认、按规则迁移级别 | 决定"感知丢了还能不能开"（那是 ODD / MRM 的职责，[04](04-safety.md)） |
| 把动作派发到独立线程、判超时、失败升级 | 重启进程（进程生命周期归 launch 层，[03 §4.7](03-runtime.md)） |
| 恢复的准入（静默期 + 确认）与逐级下降 | 校验"动作是不是真的生效了"（需要执行器反馈，见 §8.1） |
| 计数与取证用的 `Stats` | 持久化/录制（归 `recorder.h`） |

### 1.2 与 `health.h` 的分工

```text
Watchdog::Check()  ──状态变化回调──►  Supervisor::Report("perception.fatal", healthy=false)
   （是不是卡住了）                        （卡住了要降几级、做什么）
```

看门狗回答"某个组件是不是卡住了"，Supervisor 回答"卡住了要降到哪一级、做什么"。
两者都不重启进程，也都不认识"限速"是什么意思。

---

## 2. 接口

### 2.1 基本类型

```cpp
enum class Level : uint8_t {
    kNormal = 0,     // 正常
    kDegraded = 1,   // 降级：限速 / 降频 / 切备用输入
    kSafeStop = 2,   // 最小风险策略：减速靠边停车
    kEmergency = 3,  // 紧急：立即停车 / 断电 / 交给人或硬件
};

struct DegradationRule {
    const char* trigger;   // 触发条件名，如 "perception.fatal"
    Level from;            // 从哪一级开始适用（current >= from）
    Level to;              // 迁到哪一级（必须比 from 严重，否则规则非法）
    uint64_t confirm_ns;   // 持续多久才确认（防抖）；0 = 下一拍就确认
    const char* action;    // 动作名，由应用用 OnAction() 注册
};
```

只有 4 级是刻意的：级别越多，"当前在哪一级"越难在几十毫秒内达成一致，而且每一级
都必须有真实可执行的动作——没有动作的级别只是把风险藏起来（见 §8.3）。

`from` 的语义是**"最早从哪一级开始生效"**，即 `current >= from && current < to`，
不是"必须正好在这一级"：

- 已在 `kDegraded` 时，一条 `from = kNormal` 的规则仍然有效。否则三条规则并发确认时，
  结果取决于谁先到点、Tick 怎么对齐——那是不可接受的非确定性。
- 已在 `kSafeStop` 时，一条 `from = kNormal, to = kDegraded` 的规则失效（`to` 不比当前更严），
  所以较轻的规则永远不会把级别拉回去。

### 2.2 `Supervisor`

| 方法 | 谁调用 | 说明 |
|---|---|---|
| `Supervisor(rules, options)` | 启动 | 规则在构造时复制；非法规则丢弃并计入 `invalid_rules` |
| `OnAction(name, fn)` | 启动 | 动作注册；同名以最后一次为准；**必须早于第一次 Tick** |
| `Report(trigger, healthy)` | 任意线程 | 唯一的事件入口；只有两次原子操作，不读时钟、不分配 |
| `Clear(trigger)` | 任意线程 | `Report(trigger, true)`；只解除触发源，**不改变级别** |
| `Tick()` | 唯一监控线程 | 推进状态机；每次最多迁移一级；从不等待动作 |
| `level()` | 任意线程 | 原子读 |
| `ConfirmRecovery()` | 控制面 | 登记"允许离开 kSafeStop/kEmergency"，一次授权只管一级 |
| `Retry()` | 控制面 | 到顶后动作失败的显式重试；除它之外不会自动重试 |
| `SetLevelCallback(cb)` | 控制面 | 级别迁移通知；运行在 Tick 线程，必须短小 |
| `stats()` | 任意线程 | 计数快照（见 §2.4） |
| `ActionCount()` / `CompletedActionCount()` | 任意线程 | 已派发 / 已收尾的动作累计数（单调；只数**真的起了线程**的动作） |
| `PendingActions()` | 任意线程 | 已派发但还没返回的动作数；只读两个原子量，不碰锁、不分配 |
| `WaitForActions(t)` | 收尾 | 等**调用时刻已派发**的动作全部返回；返回是否在预算内等到 |
| `WaitForCompletedActions(n, t)` | 收尾 | 等到累计收尾数 ≥ n；用于"一个动作故意卡着、另一个必须完成" |
| `rule_count()` / `trigger_count()` | 任意线程 | 配置自检 |
| `trigger_unhealthy(t)` | 任意线程 | 诊断用 |
| `action_in_flight()` / `recovery_ready()` / `awaiting_confirmation()` | 任意线程 | 状态观察（Tick 末发布） |

上表最后四行（合计五个 API）是**动作收尾**的唯一公开入口：以前"动作写完了没有"
要靠调用方自己发明 sleep / 轮询 `stats()`，三份测试各发明了一次、其中两份发明错了
（TSan 实报数据竞争）。两个 `Wait` 只建立 happens-before，**不**替你 `Tick`；
`t == 0` 表示不设上限（与 `action_timeout_ns` 的 0 同一约定）。析构用的就是
`WaitForActions`，见 §5。

### 2.3 `Options`

| 字段 | 默认 | 语义 |
|---|---|---|
| `action_timeout_ns` | 100 ms | 动作超时；**0 = 不设超时**（与 `health.h` 的 0 语义相反：动作 0 预算没有意义，"不设上限"是明确的选择） |
| `destruct_wait_ns` | 100 ms | 析构时等动作收尾的预算；**0 = 不设上限**（析构可能永久阻塞）。超预算的动作被放弃，它仍受"捕获对象必须活得比动作久"的约束（见 §5 与头文件） |
| `recovery_hold_ns` | 1 s | 恢复前的静默期：所有触发源健康且无动作在飞，连续安静这么久才降一级 |
| `confirmation_from` | `kSafeStop` | 从这一级起恢复需要 `ConfirmRecovery()` |
| `max_inflight_actions` | 4 | 同时允许在飞的动作数（含卡死的），上限 8；耗尽时不再派发 |
| `now` | `nullptr` | 单调时间源；为空用 `steady_clock`，注入只用于确定性测试 |

### 2.4 `Stats`

`reports`、`unknown_triggers`、`transitions`、`recoveries`、`escalations`、`retries`、
`action_ok`、`action_failed`、`action_timed_out`、`action_missing`、`action_dropped`、
`discarded_results`、`confirm_windows`、`clock_regressions`、`invalid_rules`。

三个值得单独解释的计数：

- `confirm_windows`：进入确认窗口的次数。抖动越频繁它越大——**调 `confirm_ns` 时看这个数**，
  而不是等他真降级了才发现阈值太松。
- `action_missing`：规则写了动作名但没注册（或名字为空）。级别照常迁移（见 §4.2 的取舍），
  这个数大于 0 就是配置 bug。
- `discarded_results`：动作在超时/被更严重降级接管之后才返回的结果。它们计入
  `action_ok`/`action_failed`（"执行成功"与"结果被采用"是两件事），但不参与状态迁移。

### 2.5 与任务草图的差异（都是源码兼容的扩展）

| 草图 | 实现 | 原因 |
|---|---|---|
| `void Report(...)` | `bool Report(...)` | 未知触发源必须能报错。`sup.Report("x", false);` 作为语句照样编译，只是多了返回值（与 `Watchdog::Beat` 的"不静默成功"约定一致） |
| `void Clear(const char*)` | `bool Clear(const char*)` | 同上 |
| — | `ConfirmRecovery()` / `Retry()` | 恢复与失败重试必须是**显式**控制面动作，不能靠时序 |
| — | `Options` / `Stats` / `SetLevelCallback` | 超时、静默期、确认门必须可配；取证与台架调参需要计数和事件 |
| `from, to` | `from <= current < to` | 见 §2.1 |

---

## 3. 状态机

```mermaid
stateDiagram-v2
    [*] --> kNormal
    kNormal --> kDegraded: 规则确认(to=kDegraded)
    kDegraded --> kSafeStop: 规则确认 / 动作失败升级
    kSafeStop --> kEmergency: 规则确认 / 动作失败升级
    kDegraded --> kNormal: 静默期(自动)
    kSafeStop --> kDegraded: 静默期 + ConfirmRecovery()
    kEmergency --> kSafeStop: 静默期 + ConfirmRecovery()
    note right of kEmergency
      到顶：动作再失败也不升级，
      只登记 Retry() 待重试
    end note
```

一次 `Tick()` 的顺序固定：

1. **时钟回退检查**（回退则整拍跳过，只计数）；
2. **回收动作结果**：成功→记账；失败/超时→升级（`kEmergency` 时登记 `retry_pending_`）；
3. **前向规则**：只在这个 Tick 还没决定升级时看，取所有"已确认"规则里 `to` 最大者；
4. **恢复**：只有前两步都安静时才考虑（逐级、静默期、确认门）；
5. 发布状态标志，最后回调。

**每次 Tick 最多迁移一级**。这让 Tick 的工作量有上界、让回调天然"每条消息一次"，
也让每一级都真的驻留过——代价是降级的最快反应粒度就是一个 Tick（10~100 ms）。

每一级都有自己的确认窗口：规则只有在"本来就会生效"的期间才累计窗口。所以
`kNormal→kDegraded` 用 100 ms、`kDegraded→kSafeStop` 用 300 ms 时，从第一次故障到
靠边停车至少是 400 ms，而不是"一个已经攒了 5 秒的窗口立刻连跳两级"。

---

## 4. 五个核心决策

### 4.1 防抖：窗口只在该规则"本来就会生效"时累计

**实现**（`EvaluateRules`）：

```cpp
// 适用条件：触发源不健康、当前级别已经到达 from、还没到 to。
if (!unhealthy || current < rule.from || current >= rule.to) { rule.armed = false; continue; }
if (!rule.armed || rule.armed_epoch != epoch) {   // 新窗口
    rule.armed = true; rule.armed_ns = now; rule.armed_epoch = epoch; ++confirm_windows;
}
if (now - rule.armed_ns >= rule.confirm_ns) { /* 确认 */ }
```

三处细节都是"被测试钉住"的：

1. **窗口起点是 Tick 时刻，不是上报时刻**。这样每一级都有自己的驻留时间（§3 的例子）；
   代价是确认精度等于一个 Tick，这对降级判断完全够用。
2. **触发源一恢复，窗口立即作废**。`Report(trigger, true)` 把 `unhealthy` 置 false，
   下一次 Tick 看到"不适用"就 `armed = false`。
3. **两次 Tick 之间的短暂恢复也必须作废窗口**。这是最容易漏的一条：如果 Tick 是 10 ms
   而传感器只丢了一帧（1 ms），一次 `Report(false) / Report(true) / Report(false)`
   全落在两次 Tick 之间，Tick 只看得到"不健康"，窗口会继续累计——防抖就名存实亡。
   所以 `Report` 在**健康状态真正翻转**时把 `epochs` 加一，规则把窗口绑定在 epoch 上：
   epoch 变了就重开窗口。测试 [2b] 专门钉这条。

**被否决的方案**：用"连续 N 次 Report(false) 才确认"（计数防抖）。它把防抖绑在
上报频率上——传感器 100 Hz 和 10 Hz 的"3 次"是完全不同的时间尺度，而真正要表达的
语义是"持续了多久"。而且丢帧往往以"突发"出现，计数防抖会把一次 50 ms 的突发吃掉。
时间窗口 + epoch 是更直接、更好调（`confirm_ns` 有物理含义）的表达。

**测试**：`[2]` 5 次抖动全不降级；`[2b]` Tick 之间的恢复让窗口重来（对照 `[2c]`：同样的
输入在 `confirm_ns = 0` 时立刻降级，证明测试不是"根本没生效"）。

### 4.2 动作失败：不重试，升级；每一级只试一次

**决策**：

- 动作返回 `false`、抛异常、超时、线程创建失败——**一律按失败处理**；
- 失败后**升级到下一级**（`Level` 序号 + 1），执行该级的动作；
- 一次降级事件里每一级只尝试一次，**不会自动重试**；
- 已经到 `kEmergency`（到顶）时不再升级，只把 `retry_pending_` 置位——想再试必须
  `Retry()` 显式调用，而且是一次性的。

**理由**：

1. **降级动作失败是"系统比预期更坏"的证据**。`limit_speed` 没生效，说明"限速"
   这一级实际上并不存在；此时系统真实的风险等同于下一级。继续降级是对的。
2. **重试是在烧剩下的时间预算**。真实故障里留给"进入安全状态"的时间是有限的
   （通常是几百毫秒），同一条已经失败的通路（同一个执行器、同一条总线、同一个
   被占满的队列）在 10 ms 后重试，成功率远低于换一条更强的通路。
3. **升级是单调的、有界的**：最多 3 次升级就到达 `kEmergency`，天然不会形成重试风暴；
   而"重试 + 指数退避"在安全路径上意味着"系统在明知失败的情况下继续按原样运行"。
4. **到顶之后必须停手**：软件降级链的尽头是硬件或人。再自动重试只会掩盖"这一级
   也没成功"的事实。

**为什么是"下一级"而不是直接 `kEmergency`**：升级的目的是**找一个还能用的机制**，
按严重度排序逐个尝试。跳过 `kSafeStop` 直接到 `kEmergency` 会放弃一个可能有效的
靠边停车动作；这不是"更安全"，只是"更快地放弃"。

**取舍**：`action_missing`（规则写了动作名但没注册）**不**触发升级。级别照常迁移，
只计数。因为"应用的注册表漏了一条"和"执行器拒绝了指令"是两种不同的事实：
前者是配置错误，让它把系统顶到 `kEmergency` 会让一个 typo 变成一次紧急停车；
但级别也不能不迁——安全状态是决策，不是动作的副产品。这类配置错误靠
`stats().action_missing`（台架/CI 断言必须为 0）+ `SetLevelCallback` 的日志暴露。

**测试**：`[3]` 三级全失败 → 恰好 3 次尝试、2 次升级、到顶后 100 拍不再重试、
`Retry()` 才产生第 4 次；`[6]` 超时按失败处理并继续升级。

### 4.3 恢复：逐级 + 静默期 + 确认门

**决策**（`TryRecover`）：

1. 只有**所有触发源都健康**、且**没有动作在飞**时才开始计静默期；
2. 连续安静 `recovery_hold_ns`（默认 1 s）才允许降**一级**；每降一级重新计时；
3. 级别 `>= confirmation_from`（默认 `kSafeStop`）时，还必须有一次
   `ConfirmRecovery()`；一次授权只降一级，**任何新故障都会作废它**
   （默认配置下这一次授权就够走到 `kDegraded`，再往下的 `kDegraded -> kNormal`
   本来就自动）；
4. 恢复**不派发动作**——它是控制面的决定，语义与"进入更安全的一级"不同（见下）。

**理由**：

- **kSafeStop → kNormal 是有风险的**。刚停下车，传感器可能只是"看起来"恢复了
  （比如感知重新开始心跳，但输出还是错的）；自动恢复等于让车在司机没反应过来的
  时候重新加速。所以默认从这里起必须有人（或更高层的自动驾驶决策）明确说"可以走"。
- **逐级而不是跳回**：每一级对应不同的物理状态（限速中 / 已停车），中间级是重新
  验证"系统真的恢复了"的机会。而且逐级让"恢复过程本身"可观测（每次迁移都有回调）。
- **静默期而不是"立即恢复"**：传感器抖动、总线重连、执行器复位都需要时间稳定；
  1 s 的静默期把"刚好没坏的这一拍"排除掉。
- **故障作废授权**：授权表达的是"我认为现在可以恢复"，一旦又出现故障，那个判断的
  前提就不成立了，必须重新确认。

**恢复为什么不执行动作**：`DegradationRule::action` 的名字表达的是"进入更安全的一级"
（`limit_speed`、`pull_over`、`cut_power`）。恢复要做的事通常是**撤销**这些措施
（恢复限速、重新使能感知），它需要的信息（限速恢复到多少、要不要重新标定）不在
Supervisor 手里。把两者塞进同一个名字会让 ACL 与责任边界都变模糊。应用通过
`SetLevelCallback` 自己恢复；如果它的恢复失败，重新 `Report` 一次故障即可，
降级链会自然接手——这也让"恢复失败"复用了同一条已经被测试覆盖的路径。

**被否决的方案**：

- *恢复到 kNormal 需要人工确认*：`kDegraded`（限速）通常可以自动退出——它本来就是
  为"短暂失效"设计的，强制人工会让系统不可用。默认门设在 `kSafeStop`，
  想要更保守就设 `confirmation_from = kNormal`。
- *确认带过期时间*：实现上更"安全"，但会让"确认了却没恢复"变成一个新的困惑来源
  （操作员以为授权了）。这里选择"授权一直有效，直到被故障作废或被用掉"，
  配合 `awaiting_confirmation()` 让操作员看得到"现在只差一次确认"。

**测试**：`[5]` 逐级 + 静默期 + 确认门 + 故障打断；`[5b]` 授权不提前恢复、故障作废授权。

### 4.4 多触发源：取最严一级，只执行该级动作

**决策**：同一拍里有 N 条规则被确认时，迁移到 `to` 最大（最严）的那一级，只执行
该级别的动作；较轻级别的动作**不执行**。与上报顺序无关。

**理由**：

- **级别是全局状态，不是每个触发源各有一份**。"感知降级" + "制动故障"同时发生时，
  正确的状态是制动故障对应的那一级；先执行限速再执行紧急停车，等于在已知更严重
  事实的情况下还去做一个更弱、更慢的动作。
- **顺序无关是可测性要求**。如果结果取决于上报顺序，那么测试只能证明"某一种顺序下
  正确"，而真实系统的顺序由调度决定。
- **`from <= current` 的语义保证"严"是单调的**（§2.1），较轻的规则不会因为晚到
  而把级别拉回去。

**代价**：较轻级别的动作真的不会被执行。如果应用需要"逐级都做一遍"（比如先限速
再靠边），应该把它们写成**同一级里的多个动作**（一个动作函数里按顺序做），或者
声明成两级并用更长的 `confirm_ns` 让它逐级发生——不要指望 Supervisor 在一拍里
把所有中间级别的动作都跑一遍。

**测试**：`[4]` 三条规则同拍确认 → `kEmergency`，只调用 `cut_power`；两种上报顺序结果相同。

### 4.5 Tick 实时性：动作在独立线程，超时即失败

**实现**：

- `Tick()` 里**没有任何可能无限等待的操作**：不 join、不 wait、不 sleep；
- 动作在 `std::thread` 里跑（detach），结果写回一个 `shared_ptr<Job>` 槽位；
- `Tick()` 只轮询槽位的原子状态；超过 `action_timeout_ns` 就 CAS 成"超时"并按失败处理；
- 卡住的动作线程**被放弃**：它继续跑，返回后结果记入 `discarded_results`，不影响状态机；
- 并发动作数由 `max_inflight_actions`（默认 4，上限 8）硬限：槽位耗尽时级别照常迁移，
  但不再开线程（`action_dropped`），所以不会出现"每个 Tick 开一个线程"的泄漏。

**测得的成本**（x86，Release）：动作卡在阻塞循环里时，连续 200 次 `Tick()` 共 **≈6 µs**
（多次运行 4–7 µs，约 20–30 ns/次；2026-12-16 复跑一次测得 4 µs）——它只做原子读和一次槽位扫描。唯一的例外是**发生迁移的那一拍**：
创建动作线程约几十微秒。这个成本只出现在降级/恢复的瞬间，而且远小于任何一级动作
本身的耗时。

**为什么不在 Tick 里同步调用动作**：刹车指令、CAN 写、执行器使能都可能阻塞在驱动或
总线上。同步调用会让"监控线程"被一个坏掉的动作拖死——那正好是降级链最需要工作的时刻。

**为什么"超时即失败"而不是"等它回来"**：等下去等于让一个卡死的动作决定系统的命运。
超时后升级并继续，至少能让更严重（通常也更简单、更底层）的机制拿到执行机会。
"卡住的动作还在跑"这件事本身无法在进程内解决（C++ 不能取消线程），所以它是
**文档化的契约**，不是悄悄忽略：见 §8.2 对幂等性的要求。

**测试**：`[6]` 阻塞动作下 200 次 Tick < 100 ms（实测 6 µs）、超时升级、迟到的结果被丢弃；
`[9]` 槽位耗尽时级别照常迁移。

---

## 5. 线程模型与内存

| 操作 | 线程约束 |
|---|---|
| `Report` / `Clear` / `level` / `stats` / 各观察函数 | 任意线程，无锁、无分配 |
| `Tick` | **唯一**监控线程；不支持并发/可重入（同 `Watchdog::Check`） |
| `OnAction` | 启动阶段；不得与 `Tick` 并发（注册表无锁） |
| `ConfirmRecovery` / `Retry` | 控制面；与 `Tick` 并发安全（只写原子标志，状态迁移只在 Tick 里发生） |
| `ActionCount` / `CompletedActionCount` / `PendingActions` | 任意线程；只读原子量，可在热路径上轮询 |
| `WaitForActions` / `WaitForCompletedActions` / 析构 | 收尾阶段；**不得**在动作内部调用（会等到自己），与析构并发调用属于调用方违约（同 `Tick`）；`Wait` 不要求独占 `Tick`，但它不回收结果 |
| 级别回调 | `Tick` 线程；短小；**不得调用 `Tick`**；可以调 `Report` |
| 动作 | 独立线程；可以阻塞；**不得捕获 Supervisor 或比它短命的对象** |

内存：所有容器在构造期按"规则数 × 触发源数"一次性建好；`Tick` 不分配。
`PostAction` 只拷贝 `shared_ptr`（引用计数），不触碰堆分配器——除了 `std::thread`
自身的创建。收尾计数器是两个原子量，`PendingActions()` 轮询时不碰锁；
`mutex + condition_variable` **只**用于 `Wait*` 的"睡-醒"握手。

**析构有界等待 `destruct_wait_ns`（默认 100 ms），超预算放弃**：析构先
`WaitForActions(destruct_wait_ns)`，再销毁。动作在这条预算内返回时，**析构返回本身
就是那条 happens-before 边**——调用方可以放心销毁动作捕获的对象。

- 为什么析构要等：不等的时候，"捕获对象必须活得比动作久"这条契约每次被忘记就是一次
  UAF。它已经在三份测试里各被违反过一次（`supervisor_test.cc`、`fault_matrix_test.cc`
  的 F05/F06、`supervisor_config_test.cc`），说明"靠文档"不成立。默认安全 > 默认快。
- 为什么是**有界**：卡死的动作是本类明确允许的（超时即按失败升级、线程被放弃）。
  无限等待会把"一个动作卡死"升级成"进程无法退出"，在安全路径上后者更糟。
- 代价与残留：析构最坏多花 `destruct_wait_ns`（正常动作远快于此，等于不花）；
  超预算的动作被放弃后**仍可能访问它捕获的调用方对象**，这条残留无法用任何 API 消除
  （C++ 不能取消线程），只能由调用方 `WaitForActions(0)` 把它变成硬保证。
  完整论证见 `include/keel/supervisor.h` 的"动作收尾与析构语义"。

测试 `[10]` 钉住"等到了"（动作真 sleep 80 ms，实测析构返回时已写完），`[10b]` 钉住
"超预算就放弃而不是挂住"。`[12]` 单独钉 API 本身（计数、预算、只等到前 n 个）。

**C ABI 也暴露这条预算**（`keel_supervisor_options::destruct_wait_ns`）。它是**追加
字段**，靠 `struct_size` 平滑扩展：老调用方（`struct_size` 只到 v1 尺寸
`offsetof(destruct_wait_ns)`，x86-64 上是 40）一个字节都不读，按默认 100 ms 处理；
新调用方（`struct_size >= 偏移 + 8`，即 48）才用传入值。所以"动作很快"的 C 调用方
可以把退出延迟压到微秒级，"有合法长动作"的 C 调用方可以把它调大——这两件事以前在
C 侧都做不到。`KEEL_ABI_VERSION` 不升：追加字段 + `struct_size` 门控对两个方向都兼容，
且老调用方观察到的行为逐字节不变（它们本来就拿默认值）。测试见
`tests/capi_runtime_test.cc` 的 `[19]`–`[23]`，其中"老尺寸不越界"用页保护取证——
把 v1 结构体放在紧贴 `PROT_NONE` 页的位置，实现多读 1 个字节就 SIGSEGV。

---

## 6. 怎么接

### 6.1 看门狗胶水（10 行）

```cpp
keel::Watchdog watchdog({"perception"}, 80ull * 1000 * 1000, 3);
keel::Supervisor supervisor({
    {"perception.degraded", Level::kNormal,   Level::kDegraded, 100ull * 1000 * 1000, "limit_speed"},
    {"perception.fatal",    Level::kNormal,   Level::kSafeStop, 300ull * 1000 * 1000, "pull_over"},
    {"brake.failed",        Level::kNormal,   Level::kEmergency,        0,            "cut_power"},
});

// 注意第二个参数是 healthy，不是 unhealthy。
watchdog.SetCallback([&supervisor] (const keel::HealthRecord& r) {
    supervisor.Report("perception.degraded", r.state == keel::HealthState::kOk);
    supervisor.Report("perception.fatal",    r.state != keel::HealthState::kFatal);
});

supervisor.OnAction("limit_speed", [&params] (Level) {
    auto tx = params.Begin();
    tx.Set("control.speed_limit", 1.5);      // 动作内部参数走参数集
    return tx.Commit();                       // 提交失败 = 动作失败
});
```

`Report` 的入参是 **healthy**：`true` 表示"这条触发源现在没问题"。写成
`Report(name, record.state != kOk)` 会让逻辑完全反掉（测试 `[7]` 的第一版就栽在这上面，
表现是"kFatal 时反而把触发源标成健康"）。

### 6.2 在调度器里跑

```cpp
// 控制线程每拍：先推进看门狗，再推进 Supervisor。
// 两者都是"只由监控线程调用"，且都不等待用户代码。
void Control::Step() {
    watchdog_.Check();
    supervisor_.Tick();
    // ... 正常控制律
}
```

`Tick` 的周期就是降级反应粒度（同时也是动作超时的检测粒度）。10~100 Hz 都合理；
越短反应越快，但确认窗口与静默期的精度也越受它限制。

### 6.3 为什么规则本身不做成热更新

`confirm_ns` / `recovery_hold_ns` 在构造期固定，规则表不可变。把确认窗口做成运行期
可调听起来很吸引人（"现场调阈值"），但语义会立刻变得含糊：一个已经累计了 800 ms
的窗口，把 `confirm_ns` 从 1 s 改成 500 ms，应该**立刻降级**还是**从下一拍重新计时**？
两种都说得通，但都不可测。所以这里的选择是：

- **规则 = 启动期配置**（和 deployment 里的声明一致，改动需要重启或走专门的重新配置流程）；
- **动作内部参数 = 运行期可调**（限速值、减速度、降频后的频率），它们本来就走 `ParamSet`，
  且失败会自然变成"动作失败"（`Commit()` 返回 false）——正好接上 §4.2 的升级路径。

---

## 7. 测试覆盖（`tests/supervisor_test.cc`）

| # | 用例 | 钉住的语义 |
|---|---|---|
| 1 | 单触发 | 确认期前不降级、期满降一级、动作恰好一次、继续 Tick 不重复派发 |
| 2 | 抖动 | 确认期内恢复不降级；**两次 Tick 之间的恢复**让窗口重来；`confirm_ns=0` 对照组证明测试非空 |
| 3 | 动作失败 | 逐级升级、每级只试一次、到顶后不自动重试、`Retry()` 才重试 |
| 4 | 多触发源 | 同拍确认取最严一级、只执行该级动作、与上报顺序无关、轻规则不能拉回级别 |
| 5 | 恢复路径 | 逐级、静默期、kSafeStop 需确认、`Clear` 不立即降级、故障打断恢复 |
| 5b | 确认边界 | 授权不提前恢复、静默期未满不恢复、故障作废授权 |
| 6 | 动作超时 | 阻塞动作下 Tick 不被阻塞（实测 200 拍 ≈6 µs）、超时升级、迟到结果丢弃、降级链不被堵死 |
| 7 | Watchdog 集成 | 真实 `Watchdog`（注入时钟）：kDegraded→限速、kFatal→靠边停车、恢复要确认 |
| 7b | 真实时钟 | 真实线程 + 真实 `steady_clock` 的 kFatal→kSafeStop 冒烟 |
| 8 | 每级驻留 | 从 kNormal 声明的规则不会带着旧窗口连跳两级 |
| 9 | 退化输入 | 空规则、非法规则、缺失/未注册动作、时钟回退、槽位耗尽 |
| 10 | 析构等待 | 动作真 sleep 80 ms 时析构返回，**返回时动作已写完**（实测等待 79 ms）——"动作写完了"不再靠测试自己 sleep 抢时间 |
| 10b | 析构超预算 | `destruct_wait_ns = 30 ms` 时析构等满预算后**放弃**（实测 30 ms、没有无限等），动作仍卡着 → 说明结束析构的是预算而不是"等到了" |
| 11 | 多线程上报 | 4 线程并发 `Report` + 单线程 `Tick` |
| 12 | 收尾 API | 无动作时计数全 0、两个 `Wait` 立刻返回 true；派发阻塞动作后 `ActionCount=1` / `CompletedActionCount=0` / `PendingActions=1`；5 ms 预算的 `Wait` 返回 false 且**不改变事实**；`Wait` 不回收结果（`action_ok` 要等下一拍 `Tick`）；缺失动作（没起线程）不计入计数 |

状态机用例（`[1]`–`[9]`）都用可手工推进的 `FakeClock`，不依赖 sleep 抢时间；
**收尾与集成用例必然要真实时间**：`[7b]`（真实时钟冒烟，仍有 2 s 上界）、
`[10]`（动作真 sleep 80 ms）、`[10b]`（真等满 30 ms 预算）、`[11]`（4 线程 + 500 拍、
每拍 100 µs）、`[12]`（5 ms 的 `Wait` 预算）。这些用例的断言只有"至少等到了"和
"没超过上界"两种形态，**不比对精确时长**——所以它们不会在慢机器（TSan / 共享机）上
变成 flaky。`tests/supervisor_test.cc` 自身也验证了防抖的**统计**（`confirm_windows`）：
5 次抖动 = 5 次开窗，一次都没走完。

---

## 8. 已知不足，以及"降级链"在真实系统里最容易出的问题

### 8.1 `level()` 是意图，不是事实（最容易出事的一条）

`level()` 表示"Supervisor 决定进入这一级"，**不表示**"系统真的处于这一级"。
开环执行在路上会以三种方式骗人：

1. 动作返回 `true` 但物理上没生效（CAN 帧发出去了，执行器没执行）；
2. 动作在超时之后才生效（我们已经在 `kEmergency`，`pull_over` 才开始减速）；
3. 动作部分生效（限速生效了，但转向没有）。

**缓解**：`Stats` 区分 `action_ok` / `action_timed_out` / `discarded_results`，级别迁移有
回调可以打日志；但真正的闭环需要**执行器反馈**（"当前实际限速"），这不在中间件范围
内。如果只能记住一句话：**不要把 `level()` 当成"车已经在安全状态"的证据**。

### 8.2 动作必须对安全单调（否则迟到的动作会撤销更强的动作）

`action_timeout` 之后我们放弃卡住的动作，但它可能在你已经进入 `kEmergency` 之后返回
并**继续执行自己的效果**。`limit_speed` 的线程晚到 200 ms，可能会把已经开始的
`cut_power` 之前的状态又改回去。所以动作必须满足：

- **幂等**：重复执行没有额外副作用；
- **对安全单调**：迟到的、更温和的动作不得撤销更严厉的动作（用"只允许收紧"的原子
  变量/参数，而不是"设置成某个绝对值"）；
- **可放弃**：不做不可逆的、之后无法纠正的事（除非那一级就是不可逆的）。

这条约束没有类型系统能强制，只能写在文档里 + 台架用故障注入验证（`fault.h`）。

### 8.3 降级链的"完整性"没有加载期校验

`deploy::Validate` 校验通道/组件，但不校验"每一级都有动作、每个触发源都有规则"。
现实里最常见的上线事故是**某一级是空的**：规则写好了，`OnAction` 忘了注册，于是
`kSafeStop` 只是个数字。

**缓解**：`stats().action_missing` 必须为 0（CI/台架断言）；`rule_count()` /
`trigger_count()` 让启动日志能打印"声明了几条规则"；`[9]` 用测试固定"缺动作时级别
仍然迁移、计数必须增加"的行为。**建议**：把"每个 `Level` 至少有一条规则指向它、
且动作名已注册"做成启动自检（本模块提供了计数，自检逻辑属于应用/部署层）。

> **2026-12-16 更新**：配置层已经补上了这条自检的一半——`supervisor_config.h`
> （`keel::supcfg`）在 Build 期就把"配置里引用了没注册的动作"变成带行号的启动期错误，
> 校验与注册用的是同一张 `ActionTable`，所以它不可能在 Build 之后才暴露。
> **仍然没有**的是"每个 `Level` 都至少有一条规则指向它"这条覆盖性检查（级别是全局的，
> 不能只看单个触发源），它仍属于应用/部署层。

### 8.4 "最严"可能选到一个已经过期的触发源

多触发源取最严，前提是"每条触发源的状态都是当前的"。如果某条触发源的上报线程
自己挂了（比如自检线程死了），它的状态会**冻结在最后一次上报**上——可能永远
停在"不健康"，把系统永久钉在 `kEmergency`；也可能永远停在"健康"，让最严的规则
永不触发。

**缓解**：触发源本身要有超时（用 `Watchdog` 监控上报者，或用周期性 `Report(true)`
作为"我还在"的心跳）。Supervisor 不做这件事，因为它不知道每条触发源的期望上报频率。
**这是"多触发源"规则真正的软肋**：不是选最严的算法，而是"状态是否新鲜"。

### 8.5 `std::thread` 创建发生在 Tick 里

迁移的那一拍要创建线程（~几十 µs）。对 100 Hz 的监控线程可以接受，但在硬实时
部署里这仍然是 Tick 的 WCET 尖峰。更彻底的做法是预建一个动作线程池（或者由应用
提供 executor），代价是多一条常驻线程与一套关停逻辑。当前实现选择了简单 + 可测：
线程只在降级/恢复/重试的瞬间创建，且总数被 `max_inflight_actions` 限死。

### 8.6 恢复的授权没有过期时间

`ConfirmRecovery()` 的授权一直有效，直到被用掉或被故障作废（§4.3）。如果操作员在
系统还很"脏"的时候确认，而静默期又很长，授权的语义会漂移。测试固定了"故障作废授权"，
但没有"授权 T 秒后失效"。真实系统里建议把确认做成带上下文的一次性操作
（"确认当前故障码、确认现场安全"），而不是一个布尔。

### 8.7 没有取证

`Stats` 只有计数，没有"谁在什么时候把级别推到哪一级、当时哪些触发源不健康"。
真实事故分析需要事件流（时间戳 + 触发源快照 + 动作结果），这应该写进 `recorder.h`
的通道，由 `SetLevelCallback` 驱动。本模块只保证回调在状态发布之后触发、且每个迁移
恰好一次。

### 8.8 与部署/配置层的接线（三条路都通了）

> **2026-12-16 更新（两轮）**：第一轮作废了"`config.h` 没有 `degradation` 块"、"C ABI 没有
> 暴露 Supervisor"、"只能在 C++ 里声明"三条判断；第二轮（本次）把 **YAML** 那一条也接上了。

| 声明方式 | 状态 | 在哪 |
|---|---|---|
| C++ 构造参数 | 已实现 | `Supervisor::Supervisor(rules, options)` |
| 行式配置 DSL | **已实现** | `config.h` 的 `degradation <触发源名> { ... }` → `ParseResult::degradations`；`supervisor_config.h` 的 `supcfg::Build` 在 Build 期校验（非法级别名、未注册动作、重复 `(from,to)`、`confirm_ms == 0`、`from == to`、恢复规则与 `recovery_hold_ns` 矛盾）并构造 `Supervisor` |
| C ABI | **已实现** | `capi_runtime.h` 的 `keel_supervisor_*`（`keel_supervisor_options` 暴露 `action_timeout_ns` / `recovery_hold_ns` / `confirmation_from` / `max_inflight_actions` / `destruct_wait_ns`；最后一个是追加字段，靠 `struct_size` 兼容老调用方，见 §5） |
| YAML 部署图 | **已实现** | `yaml.h` 的 `degradations:` → `yaml::Deployment::degradations`（**直接复用** `config::DegradationSpec`，每个键带 YAML 行号）→ 同一个 `supcfg::Validate` / `Build`。语法与映射见 [23 §5.6](23-yaml.md) |

三条路的校验只有**一份**：`supcfg::Validate` / `Build` 只认
`std::vector<config::DegradationSpec>`，它不知道声明来自行式文本、YAML 还是 C++ 手工构造。
所以"YAML 的规则能不能跑"与"行式 DSL 的规则能不能跑"是同一个判定，不存在两套语义漂移的
可能。依赖方向也是定死的：`yaml.h` **只**为这个 POD `#include "keel/config.h"`，
**不** include `supervisor_config.h` / `supervisor.h`——语法层不依赖执行层。

YAML 那一半的接线只有三步（`tests/yaml_degradation_test.cc` 的 `TestChainToSupervisor` 就是
这条链的机器证据：`Validate` 出 2 条降级 + 1 条恢复规则、`Build` 后 `rule_count()==2` /
`trigger_count()==1`、假时钟驱动 `normal → degraded → safe_stop → degraded` 且动作各执行一次）：

```cpp
auto parsed = keel::yaml::ParseDeployment(text);   // 1. 声明（失败时错误带行列号）
keel::supcfg::ActionTable actions;                 // 2. 动作表：名字 -> 实现，唯一来源
actions.Add("reduce_rate", ...);
auto built = keel::supcfg::Build(parsed.deployment.degradations, actions, {}, options);
// 3. built.supervisor->Tick()；built.rules 供 FindRecoveryRule 取恢复动作
```

`recovery_hold_ns` 的优先级（YAML 也适用）：**运行期 `Options::recovery_hold_ns` 是唯一执行
真值**（`TryRecover` 只读它），YAML 的 `hold_ms` 只是恢复规则的**申报确认窗**，
`supcfg::Validate` 要求 `hold_ms <= recovery_hold_ns`（超了就是自相矛盾，Build 期带行号
报错）。YAML 层**不会**把 `hold_ms` 写回 `Options`：一条规则改全局静默期会让别的规则跟着变。

### 8.9 一次迁移只有一个动作（`actions: [a, b]` 为什么是配置错误）

这条限制最容易被误当成 bug：YAML 里写 `actions: [reduce_rate, notify_operator]`，用户预期
"进入 degraded 时先限速、再通知运维"，但引擎只会执行**一个**动作。原因是模型，不是漏做：

1. `Tick()` 的 `TryDegrade` 用 `rule.to > best` 挑最严的一条规则——同一 `to` 的第二条规则
   永远选不上；
2. `ActionForLevel(level)` 返回**第一条** `to == level` 的规则的动作名；
3. `supcfg::Validate` 把重复的 `(from, to)` 判成配置错误（"同一条 from -> to 只能有一条
   规则"），所以"把两个动作展开成两条同样 `(from, to)` 的规则"这条路也走不通。

结论：**动作的执行者是一个 `std::function<bool(Level)>`，不是一串动作。** 要同时做两件事，
就注册一个组合动作，配置里引用它：

```cpp
keel::supcfg::ActionTable actions;
actions.Add("safe_stop_and_notify", [&] (keel::Level level) {
    const bool stopped = brake_to_stop(level);   // 先做安全动作
    notify_operator("safe_stop", stopped);       // 再做非安全动作
    return stopped;                               // 只有安全动作决定成功与否
});
```

三个必须一起说的细节：

* **顺序与失败语义由应用定**。`Supervisor` 只看返回值：返回 false 会按"动作失败"升级
  （§4.2），所以组合动作的返回值应当是**安全动作**的结果——通知失败不该让链条升级。
  `Supervisor` 也不会重跑组合动作，失败就是升级（§4.2 的"每一级只试一次"）。
* **恢复同样只有一个动作名**（`FindRecoveryRule` 返回一条 `Rule`）。恢复时要按顺序做几件事，
  同样写一个组合动作。
* **行式 DSL 没有这个"意外"**：它的 `action` 天生是单值
  （`degradation ... { action: safe_stop_and_notify }`），所以两套格式在这一点上同构。
  YAML 的 `actions` 是列表，只是为了将来引擎支持动作序列时语法不用改。

今天是**加载期硬错误**，带行号列号并给出上面这个做法（`yaml.h` 的 `ReadSingleAction`，
断言在 `tests/yaml_degradation_test.cc` 的 `TestShapeErrors`）：

```text
第 8 行第 32 列: "degradations[0].levels[0]" 的 "actions" 有 2 个动作名，但 Supervisor 一次级别迁移只派发 1 个动作（TryDegrade 取第一条 to 最大的规则，ActionForLevel 取第一条 to 匹配的规则），而且 supcfg::Validate 拒绝同一条 (from, to) 的第二条规则；要同时做两件事，请在代码里注册一个组合动作（例如 safe_stop_and_notify 内部先停车再通知），这里引用它。见 docs/19-supervisor.md §8.9
```

---

## 9. 验证

远端（x86，GCC 13.3，CMake 3.28）：

```bash
cmake -S /tmp/keel-sup -B /tmp/keel-sup/build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/keel-sup/build --target supervisor_test -j 4
/tmp/keel-sup/build/supervisor_test          # ALL PASS
```

2026-12-16 加入 `[10]` / `[10b]` / `[12]` 之后的复跑（x86-64，GCC 13.3，Release，
`/tmp/keel-ds5` 上的同一棵树）：

```bash
bash scripts/build_linux.sh --build --target supervisor_test
./build/linux/supervisor_test                # 15 个用例 ALL PASS
```

```text
[6]  200 次 Tick 耗时 4 us（动作仍在阻塞中）
[10] 析构等待 79 ms（动作 sleep 80 ms）
[10b] 析构等待 30 ms 后放弃（预算 30 ms）
```

后两行就是 §5 那条析构语义的机器证据：**等到了**（79 ms ≈ 动作的 80 ms）与
**超预算放弃**（30 ms 就是预算）是两件被分别钉住的事；第一行是 §4.5 的 Tick 成本复测。

> **未测**：`[10]` / `[10b]` / `[12]` 只做过 Release 复跑。有界等待这条路
> （`WaitForActions` 的 cv 握手、析构与动作线程的 happens-before）的 **ASan/TSan
> 复跑未测**——下面表格里 ASan/TSan 两行对应的是**析构不等待**的旧实现，
> 不能直接当成新路径的证据。

额外的三组验证（不是 ctest 的一部分，但都跑过）：

| 构建 | 结果 |
|---|---|
| Release（`-O2 -Wall -Wextra -Werror`） | ALL PASS，连跑 20 次无抖动 |
| Debug + ASan/UBSan | ALL PASS（**旧实现**：析构不等待，`[10]` 只验证"不 join 也不 UAF"；有界析构这条新路径的复跑见上方"未测"） |
| TSan（`-fsanitize=thread -O1`，`setarch -R` 关 ASLR） | ALL PASS，无 data race 报告，连跑 3 次 |

> 环境注记：这台机器的内核（7.0）默认 `mmap_rnd_bits` 会让 TSan 启动即报
> `unexpected memory mapping`，必须用 `setarch x86_64 -R` 关闭 ASLR 才能跑。
> 注记：`scripts/remote.ps1` 是 Windows 工作站侧的运维脚本，与 `scripts/remote.sh`
> 参数一致；在 Linux 上跑上面的命令请直接用 `remote.sh`（或内联 ssh/scp）。
