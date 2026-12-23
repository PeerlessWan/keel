# 61 keel-run：把部署图变成一个真在跑的进程

> 平台：Linux（x86-64）。验证状态：已验证。最后同步：2026-12-16。
> 说明：x86-64 真机（GCC 13.3，Release `-O2 -Wall -Wextra -Werror`，16 核），
> 证据见 §7（`--print-plan` 真实输出、端到端帧数、SIGINT 后的 `/dev/shm`）。

## 1. 结论摘要

`tools/keel_run.cc` 是链上**最后一个空位**：`yaml.h` 解析、`profile.h` 选参数、
`deployment.h` 校验、`executor_plan.h` 出调度配置、`context.h` 建段/建服务端、
`scheduler.h` 起线程、`runtime.h` 把装配与停机的**顺序契约**写成可复用实现——
但在此之前没有任何可执行程序把它们串起来，所以"部署图驱动一个真实进程"只是
一堆各自有测试的零件。

`keel-run` 只做四件只有 `main` 才能做的事，其余全部调用 `runtime.h`：

| 职责 | 落在哪 | 为什么不放进 runtime.h |
|---|---|---|
| 命令行与退出码 | `keel_run.cc` | 退出码是**这次运行**给脚本的答复，不是装配契约 |
| 信号（SIGINT/SIGTERM） | `keel_run.cc` | "什么时候停"是调用方的决定 |
| 排空窗口（停机时机） | `keel_run.cc` | 同上：停在哪一拍是策略，不是结构 |
| 报告（文本 / JSON） | `keel_run.cc` | 复用 `FormatPlanText/Json`、`Stats/Flow/Services`，只做渲染 |

一句话结论：**从今天起，"这份图会不会起来、起来之后长什么样、数据有没有真的
从源流到汇"三件事都能用一条命令回答，并且答案里的每个数字都有出处**。

## 2. 用法

```
keel-run --config <yaml> [--profile NAME] [--process NAME] [--seconds N]
         [--print-plan] [--json] [--help]
```

| 选项 | 作用 |
|---|---|
| `--config <file>` | 部署图（YAML 子集，见 [40-yaml.md](40-yaml.md)） |
| `--profile <name>` | 用 `profiles:` 块里的那一套覆盖（默认基础图） |
| `--process <name>` | 只 Build 这一个部署进程（默认单机模式：全部） |
| `--seconds <n>` | 跑 n 秒后停；0 或省略 = 一直跑到 Ctrl-C |
| `--drain-ms <n>` | 停机前排空窗口（默认 500；0 = 不排空），见 §5 |
| `--attempts <n>` / `--retry-ms <n>` | 分进程部署时对端未起的重试（默认 1 / 20 ms） |
| `--component <图名>=<实现名>` | 把图里的组件绑到另一个已注册实现（可重复） |
| `--plugin <file.so>` | 加载组件插件（要导出 `keel_runtime_plugin_abi` + `keel_runtime_register`，可重复），见 §12 |
| `--list-components` | 列出注册表里有哪些实现后退出 |
| `--require-e2e` | `source` 帧数 != `sink` 帧数时返回 5 |
| `--print-plan` | 只打印启动计划（线程/核绑定/周期/优先级），**不建段、不起线程** |
| `--json` | `--print-plan` 时打印计划 JSON；跑完打印运行 JSON |

退出码是契约（脚本按它分流）：

| 码 | 含义 | 下一步动作 | 典型触发 |
|---|---|---|---|
| 0 | 正常 | 看报告 | 到期、Ctrl-C 优雅停 |
| 2 | 用法错误 | 看 `--help` | 未知参数、缺 `--config`、`--component` 里的组件名不在图里 |
| 3 | 配置不合法 | 改文件 | YAML 语法、`deploy::Validate` 的 error、profile 不存在/把图改坏 |
| 4 | 装配失败 | 查环境 | 缺实现、插件加载失败、建段失败、`Scheduler::Start` 失败 |
| 5 | 运行期错误 | 查图与损失来源 | `--require-e2e` 下端到端计数不一致 |

3 与 4 的界线是"改文件"与"改环境"。`runtime.h` 的 `ErrorKind` 已经按这个口径
分类，`keel_run.cc` 只做映射（`ExitCodeFor`），不重新判定。

## 3. 流程

```
读文件 -> Profile::Create（ParseDeployment + 选 profile + 打补丁 + 两次 Validate）
       -> BuildLaunchPlan（进程过滤 + 启动顺序 + 执行器计划 + 诊断）
       -> 实现解析（只查注册表，不碰段）
       -> [--print-plan 到这里就结束]
       -> Runtime::Assemble（按拓扑序 Build 每个 Context：建段 / 建服务端 / 建客户端）
       -> Runtime::Start（先起服务 Poll 线程，再起调度线程）
       -> 跑到期或等到信号
       -> 排空窗口（见 §5）
       -> Runtime::Stop（置 abort -> join 每条调度线程 -> 停 Poll 线程）
       -> 采集 Stats / Flow / Latency / Services / Metrics
       -> Runtime 析构（Context 析构 -> shm_unlink / sem_unlink）
       -> 报告 + 退出码
```

两个刻意的顺序：

1. **实现解析在 `--print-plan` 阶段就做完**，但**不建任何段**。于是 `--print-plan`
   是一次真正的预检：缺实现时它照样把计划打全（人能看见线程/核/周期），然后以
   4 退出——"这份计划装配不起来"这个事实不该等到真跑才发现。这也是 `--print-plan`
   在 `--json` 下只输出 `FormatPlanJson` 一个对象的原因（stdout 保持纯 JSON）。
2. **打印的计划与真跑的计划是同一个函数、同一次宿主探测的结果**：`RunDeployment`
   先为 `--print-plan` 调一次 `BuildLaunchPlan(graph, filter, host)`，再把它交给
   `Runtime::Assemble`（内部又调一次同一个纯函数，输入相同故结果逐字段相同）。
   没有第二份真相。

## 4. `--print-plan`：运维真正要的那一屏

`FormatPlanText` / `FormatPlanJson` 直接复用（不自己拼），因此打印的计划与
`Runtime::Assemble` 用的是**同一个 `LaunchPlan` 对象类型**。文本版回答四个问题：

* 起几条线程：`线程 5 条 = 主线程 1 + 调度 3 + 服务 Poll 1`；
* 每组件绑哪颗核、什么策略/优先级、预算多少微秒；
* 每组件周期与频率（profile 一换就看得见）；
* 进程启动顺序（**服务端所在进程先 Build**：resp 段与唤醒信号量要先存在）。

真实输出（`examples/full_stack.yaml` 基础图；为篇幅节选了调度线程 / 服务 / 核绑定三段，
通道表与诊断段在原文里位于它们之间）：

```
启动计划（只打印，不建段、不起线程）
  配置      examples/full_stack.yaml
  进程过滤  单进程模式：本进程 Build 全部 2 个部署进程
  组件      3 个（本次跑 3 个），通道 2 条，服务 1 个
  线程      5 条 = 主线程 1 + 调度 3 + 服务 Poll 1
  启动顺序  perception、planning

== 调度线程（每组件一条）==
  组件         部署进程 周期ms 频率Hz 执行器       核 策略 优先  预算us
  camera         perception      40.00    25.00 io_exec           2 fifo     80      1500
  detector       perception       5.00   200.00 compute_exec      3 other     0       500
  tracker        planning         5.00   200.00 （默认）      - other     0       500

== 服务 ==
  服务         服务端      客户端        请求B 响应B  槽位   超时ns
  roi_hint       detector       camera、tracker      32      32       2    2000000

== 核绑定 ==
  core 2 <- camera
  core 3 <- detector
  不绑核 <- tracker
```

（`--print-plan` 之后还会追加一行**实现解析**：`camera、detector、tracker（全部已
注册，--print-plan 不建段、不起线程）`——这是"图里的名字真的能落到代码"的即时回答。）

`--print-plan --json` 是 `FormatPlanJson` 的逐字节输出：`threads` / `components`
（含 `core` / `policy` / `priority` / `nice` / `stack_kb`）/ `channels` / `services` /
`diagnostics`。⚠ 注意它**不带** `tool`/`schema` 字段：那是运行 JSON 的外层信封，
计划对象本身是稳定契约（`docs/23-api-reference.md` 里对它的描述照旧成立）。

## 5. 停机：为什么要一个"排空窗口"

`Runtime::Stop()` 的语义是"置 abort -> join 每条调度线程"，它**立刻**冻结所有线程。
于是"正好在 N 秒整停"必然可能丢掉在飞帧：源刚发布、中间级还没读走的那一帧，
停止后永远不会被消费。这不是 bug，是"立即停"的定义。

所以 `keel-run` 在 Stop 之前做一个**排空窗口**（默认 500 ms），并且不是简单地
"等计数相等"，而是**把停手对准发布相位**：

1. 先等一次发布（`published` 增加）；
2. 再等消费者追上（`received == published`）；
3. 确认此刻离下一次发布还有余量（≥ 1/4 个源周期，最多 10 ms），立刻停。

看到发布的那一刻，源线程刚跑完这一拍、正要去等下一个周期，所以停手落在**两次发布
之间的空窗中间**。第 3 步的余量是关键：只做前两步时，相等之后到 `abort` 之前那几
微秒里，源线程若已进入下一拍（它读到的是 Stop 之前的 `ShouldAbort()`），仍会再发
一帧——实测在 2 秒的跑里几十次就撞上一次（源每拍要做一次同步服务调用，进拍后要过
一百多微秒才发布）。加上相位对齐之后，同一组用例连跑 8 次全绿。

这也解释了示例图为什么让下游快 8 倍（40 ms vs 5 ms）：下游追一次发布只要 ≤10 ms，
而下一个周期还有 30 ms。**"消费者比生产者快"是部署意图，不是为了让测试好过**——
它同时是"环里不积压"和"能干净停手"的同一个条件。

`--drain-ms 0` 关闭窗口（报告里会如实说"窗口用完仍未收敛"）。第二次 Ctrl-C 会
跳过排空立即停。

## 6. 报告与 `--json`

跑完的文本报告分七段：配置（含 profile 覆盖明细与计划诊断）、装配（启动顺序 /
线程预算 / 组件->实现）、运行（时长 / 停机原因 / 排空结果 / 服务 Poll 轮数）、
每组件统计（拍数 / 超期 / 均值 / p99 / 最大 / 请求核 / 实测核 / 策略 / 优先 / 生效）、
数据流（组件自检接口的流计数）、服务（handled / clients / rejected）、端到端、清理。

`--json` 是**一个** JSON 对象，外层字段：

```
tool / schema / version / source / config / profile / profile_overrides /
process_filter / single_process_mode / plan（= FormatPlanJson 原样内嵌）/ run
```

`run` 里带：`seconds_requested` / `elapsed_s` / `drain_ms` / `drain_converged` /
`stop`（`deadline` 或 `signal`）/ `signal` / `signal_name` / `processes` /
`threads` / `poll_rounds` / `components[]`（含 `steps` / `overruns` / 遥测分位 /
`core_requested` / `core_actual` / `policy` / `priority` / `priority_applied` /
`priority_error` / `nice*` / `flow`）/ `services[]` / `e2e`（`published` /
`received` / `gaps` / `equal`）/ `shm`（`before` / `after_assemble` /
`after_cleanup` / `created` / `leaked`）/ `metrics`（`Runtime::MetricsJson()`，
按部署进程分组的计数器与直方图）。

字段只增不改；不兼容的改动必须递增 `schema`。

## 7. 端到端证据（实测）

命令：`keel-run --config examples/full_stack.yaml --profile prod --seconds 2`

```
== 运行 ==
  时长      2.05 s（--seconds 2 + 排空 42 ms）
  停机      到期（正常退出）
  排空      计数已收敛：停在了两次发布之间的空窗里（相等，且离下一次发布还有余量）
  服务 Poll 13404 轮

== 每组件统计（每组件一条调度线程）==
  组件        进程        实现        周期ms  拍数    超期  均值us   p99us    最大us   核   实际 策略  优先 生效
  camera      perception  camera        40.00      52     0    110.4    237.6    230.1    2    2 fifo    80 否(1)
  detector    perception  detector       5.00     410     0      0.9      2.3      3.8    3    3 other    0 否(13)
  tracker     planning    tracker        5.00     410     0      0.7      1.2      3.1    4    4 other    0 否(13)

== 数据流（组件自检接口的流计数）==
  camera  steps=52 out=52 last_seq=52 svc_calls=52 svc_ok=52 svc_err=0
  detector  steps=410 out=52 in=52 last_src_seq=52 last_hops=1
  tracker  steps=410 in=52 last_seq=52 last_value=2 last_hops=1 last_src_seq=52 gaps=0 svc_calls=0 svc_ok=0 svc_err=0

== 服务（服务端在本进程）==
  roi_hint  perception  handled=52  clients=2  rejected=0

== 端到端（部署图驱动）==
  source（camera）发了 52 帧 / sink（tracker）收了 52 帧 → 相等 ✓
  判据      每一帧都从 source 走到了 sink（无丢帧、无重复）；sink 侧序号间隔 gaps=0

== 清理（段与信号量的销毁是创建者负责）==
  /dev/shm  装配前 2 条 keel 对象 -> 装配后 10 条（本进程建了 8 条）-> 析构后 2 条：本进程没有留下任何段或信号量
            本进程建的：keel.ch.frames、keel.ch.svc.roi_hint.req.0、keel.ch.svc.roi_hint.req.1、keel.ch.svc.roi_hint.resp.0、keel.ch.svc.roi_hint.resp.1、keel.ch.tracks、sem.keel.sem.svc.roi_hint.wake.0、sem.keel.sem.svc.roi_hint.wake.1
```

这组数字每一列的出处：

| 数字 | 出处 | 它证明了什么 |
|---|---|---|
| `out=52` | `source` 的 `frames_out` 计数器 | 图里的源真的在按图上的周期发布 |
| `in=52` | `sink` 的 `frames_in` 计数器 | 每一帧都到达了汇（相等且 `gaps=0`：无丢帧、无重复、无跳号） |
| `last_hops=1` / `last_value=2` | 汇读到的最后一帧 | 数据经过**一个**中间级（源 hops=0/value=1，每跳 +1），不是"直连"或"本地造了一个数" |
| `handled=52` / `svc_ok=52` | 服务端计数 + 客户端回显校验 | 服务通道真的通了（请求被处理、响应被校验成原样回显） |
| `clients=2` | 服务端槽位 | 两个客户端（camera 同进程、tracker 跨进程）各占了一个 req/resp 槽位 |
| `core 2/3/4`、`实际 2/3/4` | `ScheduleStats::core_actual` | 执行器声明的绑核**真的**落到了线程上（不是"图里写了"） |
| `生效 否(1)` | `priority_applied` / `priority_error` | 非特权进程请求 `SCHED_FIFO` 被内核拒绝（EPERM=1），线程降级继续跑——如实报告，没有假装 |
| `8 条 -> 0 条残留` | 装配前后 `/dev/shm` 快照 | 停机顺序正确：Context 析构把段和信号量 unlink 了 |

SIGINT（`--seconds 30` 中途 `kill -INT`）得到同样的报告，只是停机原因变成
`SIGINT（优雅停机）`，退出码 0，`/dev/shm` 同样没有残留。

## 8. 测试

`tests/keel_run_test.sh`（注册成 ctest `keel_run`，标签 fast，140 项断言）覆盖：

1. `--help` / `--version` / 缺 `--config` / 未知参数 / `--seconds abc` 的退出码；
2. `--print-plan`：线程数、核绑定、周期、频率、执行器策略与优先级、预算、
   启动顺序、服务行、实现解析行；以及"打印计划不建段"（`/dev/shm` 无残留）；
3. `--print-plan --json`：结构与核号/周期/策略逐项断言，并与文本的线程数交叉核对；
4. **真跑 2 秒**：退出码 0、`source 帧数 == sink 帧数`、帧数量级、`hops/value`
   （两跳）、三条线程的拍数关系、`handled`/`svc_ok` 非零、无残留；
5. `--json` 运行输出：`e2e.equal`、组件指标、内嵌计划、服务统计、`shm.leaked`、
   profile 覆盖记录、停机原因；
6. `--profile dev|prod` 的计划差异（周期/频率/预算/绑核，逐字节 diff）；
7. `--process planning` 的单侧计划（线程数降到 2、跳过两个组件、不启动 perception）；
8. 退出码 3（`payload_bytes=0` / 读不到文件 / 不存在的 profile / 不存在的
   `--process`）、2（`--component` 的组件名不在图里）、4（缺实现，*包括
   `--print-plan` 预检*）、5（`latest` 通道 + 慢汇 + `--require-e2e`）；
9. SIGINT：退出码 0、报告完整、`/dev/shm` 无残留；
10. **组件插件**（§12）：`--list-components --plugin` 列出插件组件；真跑时
    `camera=plugin_source` / `detector=plugin_plus_one` 让数据**真的**流过插件代码
    （`1000 -> 1001`，这个数在内置实现里不可能出现）、内置 sink 收到插件写的字节、
    插件组件调服务成功；四种不合格的插件（不存在 / 没有入口符号 / 没有 ABI 符号 /
    ABI 版本不符）各自退出码 4 且**被拒绝的插件代码一次都没被执行**；工厂返回 null
    同样退出码 4，且错误信息带组件名、实现名与插件自己写的原因。

脚本用一把 `flock` 把整个用例串起来：示例图的通道名是固定的，同机同时跑两份
本脚本（ctest 的 `keel_run` 与手跑）会互相踩段，锁让它们排队而不是互相误判。

## 9. 与其它模块的关系

* **`runtime.h`**：装配/停机顺序、组件名->实现解析、每进程 Context、服务 Poll
  线程、报告数据源。`keel-run` 不复制任何一条。
* **`profile.h`**：`--profile` 直接调 `Profile::Create`（三段式校验），错误原样透出
  （带稳定错误码与行列号），报告里再列出这层 profile 改了哪几处。
* **`deployment.h` / `executor_plan.h`**：`BuildLaunchPlan` 内部就是它们，`--print-plan`
  的每一列都来自 `ScheduleBinding`。
* **`context.h` / `service.h`**：段与服务端的生命周期全在 `Runtime` 里；`keel-run` 只
  提供"什么时候 Stop"和"报告哪个段还在"。
* **`keel-cli`**（[keel_cli.md](../tools/keel_cli.md)）：那套是**只读运维面**
  （doctor / top / ls / analyze / graph），`keel-run` 是**唯一会真的起进程**的工具，
  两者共用退出码风格但码表不同（`keel-cli` 的 4 是数据损坏，`keel-run` 的 4 是装配失败）；
  脚本里不要混用同一套判断。

## 10. 已知边界

* **只支持 Linux**：`/dev/shm`、`sched_setaffinity`、`sem_open` 都是 Linux 语义；
  `CMakeLists.txt` 在 WIN32 上直接报错。
* **单进程模式下一份图全部 Build**：跨进程成环的图装不起来（`W_RUN_PROCESS_CYCLE`
  会警告），那时要 `--process` 分进程启动并让对端起在前面。
* **`--print-plan` 的 JSON 不带 `tool`/`schema`**：它是 `FormatPlanJson` 的原样输出
  （见 §4 的警告）。
* **`--require-e2e` 不是默认**：`latest` 通道按设计丢帧，"少了帧"不一定是故障，
  所以默认只报告、不判死。
* **`Runtime` 析构前的那一瞬间不设防**：`SIGKILL` 会跳过析构，段留在 `/dev/shm`
  （报告里的 `leaked` 非空就是这个信号）。正常的 `SIGINT`/`SIGTERM` 走优雅停机。
* **插件句柄永不 `dlclose`**：`.so` 的代码、注册表里的工厂、组件实例的虚表必须
  同时活着，正确的卸载点在 `Runtime` 看不见的地方（调用方持有 registry）。所以
  插件是**进程级**资源：换版本要么重启进程，要么 exec 一个新进程（§12.3）。
* **插件在进程内、无故障隔离**：`Step()` 里的一次段错误杀掉整个运行期，与内置
  组件同等待遇。插件不是一个安全边界——只装自己信任的 .so。
* **插件 ABI 版本是手工维护的常量**：`kPluginAbi` 改了接口就要递增，没有任何
  编译期机制强制这一条（§12.6）。跨版本混用会被**拒绝加载**，不会被"尽量兼容"。
* **插件要自己链接 `keel_pal`**（PIC）：`ComponentContext::NowNs()` 这类 inline
  薄封装内部调 PAL。数据面（`Publish`/`Read`/`Counter`/`Histogram`）是纯头文件。
  样例用 `-Wl,--no-undefined` 把"到底还缺哪个符号"钉在链接期（§12.2）。

## 11. 实现注记：`runtime.h` 的三处修正

`include/keel/runtime.h` 之前**没有任何翻译单元包含过**（本仓库里除了它自己的注释
提到 `tools/keel_run.cc`，没有任何 `#include "keel/runtime.h"`）。接到 `keel-run`
上之后暴露了三处问题，都是最小改动修的（改动都在 `runtime.h` 内，不动公开契约）：

| # | 症状 | 原因 | 修法 |
|---|---|---|---|
| 1 | **头文件编不过**：`cannot convert ContextCallResult::Status to CallStatus` | `DemoComponent::ProbeServices` 把上下文层的状态枚举传给了 `context_detail::ServiceStatusName(CallStatus)`——那是 `service.h` 的**另一套**状态集合 | 新增本层自己的 `runtime_detail::ContextStatusName(ContextCallResult::Status)`，逐项映射，不借道另一套 |
| 2 | **编译过了，一跑就崩**：`Runtime::Start()` 里空指针解引用 | `Assemble` 把构造好的 `unique_ptr<Runtime>` 放在局部变量里，成功路径**从来没有** `*out = std::move(runtime)`；调用方拿到 ok() 却是一个空指针，而那些段/服务端随局部变量一起析构了 | 成功返回前显式交出所有权（失败路径仍然保持 `*out` 为调用方的原值） |
| 3 | 报告里的数字说谎：`detector ... last_hops=0` 永远是 0 | `FilterComponent::Step` 更新了 `last_src_seq_` 却漏了 `last_hops_`，而 `AppendFlow` 会把它报出去 | 补一行赋值。一个会说谎的数字比没有这个数字更糟——排查会照着它找错方向 |

第 1 条说明的不是笔误，而是**"没人 include 的头文件等于没编译过"**：`runtime.h`
当时没有被任何 TU 拉进编译，所以 `-Wall -Wextra -Werror` 一次都没在它身上跑过。
第 2 条更隐蔽：它能编译、能链接，只有真跑才会炸，而真跑正是本文件之前缺的那一环。

## 12. 组件插件：`dlopen` 那条路真的跑过了

> 2026-12-16 增补。在此之前 `runtime.h` 的 `LoadPlugin` **没有任何调用点**：
> `--plugin` / `--component` 通路实现了、`--list-components` 可用，但没有一个真
> `.so` 跑过端到端（[73-sanitizers-round2.md](73-sanitizers-round2.md) §5.1 把它
> 列为"零覆盖"，§8.1 的第一名）。这一节记录补上之后它实际长什么样、以及
> "生产组件可插拔"这件事现在被证明到什么程度。

### 12.1 插件接口的实际形态

一个组件插件是一个 `.so`，必须导出三个 `extern "C"` 符号
（完整样例：[`tools/keel_run_plugin_demo.cc`](../tools/keel_run_plugin_demo.cc)）：

| 符号 | 签名 | 作用 |
|---|---|---|
| `keel_runtime_plugin_abi` | `uint64_t()` | 报出编译时看到的 `keel::runtime::kPluginAbi` |
| `keel_runtime_plugin_layout` | `uint64_t()` | 报出编译时算出的 `keel::runtime::kPluginLayoutFingerprint`（布局指纹，见 §12.8） |
| `keel_runtime_register` | `void(keel::runtime::ComponentRegistry&)` | 往注册表里注册组件（名字 → 工厂） |

`LoadPlugin` 的顺序是**契约**，不是实现细节：

```
dlopen(RTLD_NOW|RTLD_LOCAL)
  -> dlsym(keel_runtime_register)      // 不是 keel 插件，到此为止
  -> dlsym(keel_runtime_plugin_abi)    // 旧插件（ABI 约定之前）到此为止
  -> 比版本 (== kPluginAbi ?)           // 版本不符到此为止
  -> dlsym(keel_runtime_plugin_layout) // 有版本号但没有指纹（本轮之前的插件）到此为止
  -> 比布局指纹 (== kPluginLayoutFingerprint ?)  // 布局不符到此为止（§12.8）
  -> 宿主导出了进程级单例吗             // 没有 -rdynamic / ENABLE_EXPORTS 到此为止（§12.7）
  -> 这个 .so 已经加进这个注册表了吗     // 重复加载到此为止（§12.7）
  -> 才调用 keel_runtime_register      // 这一行之后插件代码才算被信任
  -> 注册表 size 没变？                 // "加载成功但一个组件都没注册" -> 失败（§12.7）
  -> 句柄进静态表，永不 dlclose
```

版本闸门必须在注册函数**之前**：`ComponentRegistry::Register` 是主程序里的
非虚成员，布局变了就是 UB；而 `keel_runtime_register` 一旦执行就在写那个对象。

插件里能用的东西全部来自公开头文件：`Component`（`Step()`）/ `ComponentContext`
（`Publish`/`Subscribe`/`Call`/`Counter`/`Histogram`/`NowNs`/`ShouldAbort`）/
`Publisher` / `Subscriber` / `keel::deploy::ComponentSpec`。样例注册两个组件：

| 注册名 | 形状 | 行为 |
|---|---|---|
| `plugin_source` | 0 入 / ≥1 出 | 每拍发一帧 `value = 1000`、`hops = 0` |
| `plugin_plus_one` | ≥1 入 / ≥1 出 | 排空输入取最后一帧，`value += 1`、`hops += 1`，重算 digest 后发 |

两个组件都实现可选的 `InstrumentedComponent`，所以报告的"数据流"一节会打印
它们**自己的**成员变量（`last_value_in` / `last_value_out`）——这正是"数据真的
流过插件代码"的可读证据，见 §12.4。

**为什么基数取 1000 而不是 1**：内置示例 source 发的是 `value = 1`。用 1000 之后，
报告里出现 `1001` 这件事在内置实现里**不可能**发生，断言就不是"计数器非 0"那种
弱判据了。

### 12.2 ABI：手工版本号 + 自动布局指纹

插件与主程序各自编译一次，共享的只有头文件。下面这些**全是 ABI**，不是靠
"C++17 源码兼容"就能糊过去的：

* `Component` / `ComponentContext` 的**虚表布局**（加一个虚函数就整体错位）；
* `ComponentBuildInput` / `deploy::ComponentSpec` 的字段偏移；
* `ComponentRegistry` 的布局（插件直接调用它的 `Register`）；
* 跨模块按值传递的结构体（`ContextCallResult`）——错位不会链接失败，只会读错字段。

但**只有手工版本号是不够的**：它要求"改布局的人记得递增数字"。漏掉那次之后，
旧插件会被放进来，然后按旧偏移读 `ComponentBuildInput` / `ComponentSpec`——静默
UB。所以从 2026-12-16 起多了一道**布局指纹**（`kPluginLayoutFingerprint`，
§12.8）：两边各自按自己编译时看到的头文件算一个 FNV-1a 值，`sizeof` / `alignof` /
`offsetof` 一变值就变，不依赖任何人记得改常量。三条规则变成：

1. **改变虚表布局、字段语义或"同尺寸换类型"**时递增 `kPluginAbi`（指纹覆盖不了
   这几类，§12.8 有明确的边界表）；
2. 没有导出 `keel_runtime_plugin_abi` 或 `keel_runtime_plugin_layout` 的 `.so`
   一律**拒绝**（"可能兼容"在这里等价于"可能 UB"）；
3. 版本或指纹不符时**不降级、不尝试**，直接退出码 4，并报出两个版本号 / 两个
   指纹（布局不符时附带本进程的 `sizeof(ComponentBuildInput)` 等摘要）。

顺带一条实测结论（§12.6 会再提）：插件**不是**纯头文件就够。样例第一次构建被
`-Wl,--no-undefined` 挡下来，唯一缺的符号是 `keel::pal::MonotonicNs()` ——
`ComponentContext::NowNs()` 是 inline 的，但它内部调 PAL。因此插件要
`target_link_libraries(my_plugin PRIVATE keel::pal)`，而 `keel_pal` 必须是 PIC
（静态库默认不是）。链进去的是插件**自己的**那份副本：宿主不需要
`-rdynamic`/`ENABLE_EXPORTS`，所以同一个 `.so` 能被任意一份 `keel-run` 加载。
CMake 里这三行就是全部：

```cmake
set_target_properties(keel_pal PROPERTIES POSITION_INDEPENDENT_CODE ON)      # 一次
add_library(my_plugin MODULE my_plugin.cc)
target_link_libraries(my_plugin PRIVATE keel::pal)
target_link_options(my_plugin PRIVATE -Wl,--no-undefined)                   # 建议
```

`-Wl,--no-undefined` 建议保留：它把"插件还缺哪个符号"从客户现场的
`dlopen(RTLD_NOW)` 失败提前到链接期，上面那条 PAL 结论就是它发现的。

### 12.3 `dlopen` / `dlclose` 的所有权方案

三样东西必须同时活着：

```
.so 的代码  ─┬─> ComponentRegistry 里的 std::function（工厂，代码指针在 .so 里）
             └─> 每个 Component 实例（虚表在 .so 里）+ 插件的静态数据
```

`keel-run` 的生命周期里，这三者都活到进程退出：

```
LoadPlugin()                       句柄登记（永不 close）
  -> Runtime::Assemble             工厂被调用，实例诞生
  -> Scheduler 持有组件            Step() 每拍跨模块虚调用
  -> Runtime::~Runtime             scheduler_.reset() -> 组件析构（.so 必须还在）
  -> KeelRun 退出                  进程回收映射
```

**方案：进程级所有权，永不 `dlclose`。** 一个正确的卸载点必须同时满足"注册表里
不再引用它"且"所有实例已析构"，而这两件事分别属于 `RuntimeConfig::registry`
（调用方持有）与 `Scheduler`（`Runtime` 内部）——`LoadPlugin` 看不见任何一边。
引用计数能解决，代价是把生命周期钩子塞进 `Find`、`std::function` 和每个实例：
为一个"进程运行中卸载插件"的用例改公开接口不合算。所以：

* `.so` 的映射在退出前一直在（虚拟内存，不是 RSS 大户）；
* **热更新换进程**（exec 新版本），不要在进程内换 `.so`；
* 插件的静态析构函数会跑在 `main` 返回之后、组件析构之后——插件里不要放依赖
  "进程已退出"的钩子。

`tests/keel_run_test.sh` 对这一条的验证方式是间接但充分的：**同一份插件被加载
两次跑两个用例**（`--list-components` 一次、真跑一次）、组件的构造/`Step()`/
析构全部发生在 `.so` 内部，全程没有崩溃，退出后 `/dev/shm` 干净。真正的
"提前 `dlclose` 会崩"没法做成断言（那是在断言 UB），所以它被写成设计约定 + 注释。

### 12.4 真插件跑通的证据

命令（`tests/keel_run_test.sh` 的"组件插件"一节就是这么跑的）：

```
keel-run --config examples/full_stack.yaml \
         --plugin build/linux/keel_plugin_demo.so \
         --component camera=plugin_source \
         --component detector=plugin_plus_one \
         --seconds 2
```

关键几行（实测，x86-64 / GCC 13.3 / Release）：

```
== 装配 ==
  组件      camera（perception，实现 plugin_source）、detector（perception，实现 plugin_plus_one）、tracker（planning，实现 tracker）

== 数据流（组件自检接口的流计数）==
  camera    steps=52 out=52 last_value_out=1000 svc_calls=52 svc_ok=52 svc_err=0
  detector  steps=411 in=52 out=52 last_value_in=1000 last_value_out=1001
  tracker   steps=411 in=52 last_seq=52 last_value=1001 last_hops=1 last_src_seq=52 gaps=0

== 服务（服务端在本进程）==
  roi_hint  perception  handled=52  clients=2  rejected=0

== 端到端（部署图驱动）==
  source（camera）发了 52 帧 / sink（tracker）收了 52 帧 → 相等 ✓
```

| 数字 | 出处 | 它证明了什么 |
|---|---|---|
| `last_value_out=1000` | 插件 source 的成员变量 | 插件代码在真的产出（不是内置 source 的 1） |
| `last_value_in=1000` / `last_value_out=1001` | 插件滤镜的成员变量 | **+1 发生在插件代码里**，且它读到的是插件 source 写的字节 |
| `tracker ... last_value=1001 last_hops=1` | **内置** sink 读到的帧 | 插件写出的字节真的进了共享内存通道，并被另一个组件按 40 B 线格式读走 |
| `out=52` / `in=52` / `gaps=0` / `→ 相等 ✓` | 内置 sink 计数 + e2e 判据 | 没有丢帧；插件组件与内置组件**同一套计数名**，所以同样参与端到端判定 |
| `svc_calls=52 svc_ok=52` / `handled=52` | 插件里的 `ctx.Call` + 服务端 | 服务调用也穿过了模块边界（`ContextCallResult` 按值跨模块返回） |
| `实现 plugin_source / plugin_plus_one` | 报告的实现列 | 跑的是插件，不是同名别名 |

### 12.5 失败形态与退出码

下面每条路径全部**退出码 4**（"装不起来 → 查环境"），没有一条会变成 UB 或崩溃：

| 触发 | 何时发现 | 诊断（stderr，`keel-run:` 前缀） |
|---|---|---|
| 插件文件不存在 / 不是 ELF | `dlopen` | `dlopen(<path>) 失败：<dlerror 原文>` |
| 没有 `keel_runtime_register` | `dlsym` | `没有导出 keel_runtime_register(...)；入口必须用 extern "C"` |
| 没有 `keel_runtime_plugin_abi` | ABI 闸门 | `没有导出 keel_runtime_plugin_abi()：…请用当前头文件重新编译插件` |
| ABI 版本不符 | ABI 闸门 | `ABI 版本是 999，本进程是 1：…拒绝加载` |
| 没有 `keel_runtime_plugin_layout` | 布局闸门 | `没有导出 keel_runtime_plugin_layout()：…用没有布局指纹的旧版头文件编的插件` |
| 布局指纹不符（版本号可能相同） | 布局闸门 | `布局指纹是 0x…，本进程是 0x…：**布局不符**…`（附 `sizeof(ComponentBuildInput)` 摘要） |
| 宿主没有导出进程级单例 | 单例闸门 | `本进程没有把 keel 的进程级单例导出到动态符号表（缺少 …）` |
| 同一个 `.so` 加载两次 | 重复加载闸门 | `已经加载过：…它上次注册的组件（plugin_source、plugin_plus_one）已经在表里` |
| 加载成功但一个组件都没注册 | size 判据 | `加载成功，但没有注册任何组件：…ComponentRegistry::Register 对同名注册返回 false` |
| 工厂返回 `nullptr` | `Runtime::Assemble` | `组件 "tracker" 的实现 "plugin_plus_one" 构建失败：<工厂写的原因>` |

为什么统一 4 而不是 2（用法）：`--plugin` 的路径是命令行给的（像用法错误），
但**失败发生在读配置之前、且原因是文件本身不合格**——与"缺实现""建段失败"
同一类，运维的下一步动作也相同（换一个 .so / 重编插件）。码表见 §2。

"工厂返回 null"那条值得单说：它是插件**唯一**能表达"这个组件形状我不接受"的
通道（`ComponentBuildInput::error`），错误信息里必须同时有图上的组件名、注册的
实现名和插件自己写的原因——只报"装配失败"等于让运维去猜。

### 12.6 "生产组件可插拔"被证明到什么程度

**已经证明**（有断言，不是"应该可以"）：

* `dlopen` + `dlsym` + 函数指针转换 + **跨模块虚调用**（构造、`Step()`、析构）
  这条完整路径真的执行过，数据真的流过插件代码（§12.4）；
* 插件的组件与内置组件在**同一个部署图**里混跑：通道（共享内存）、服务（同步
  调用）、`InstrumentedComponent` 动态转换、指标注册都正常；
* ABI 不匹配、入口符号缺失、文件不可加载、工厂拒绝——四种不合格插件各自
  明确失败，且**被拒绝的插件代码一次都没被执行**（测试里有绊线断言）；
* 插件对 **PAL** 不依赖宿主导出符号（`-Wl,--no-undefined`），所以"同一个 .so 给
  任意一份 keel-run 用"这件事成立；但**进程级单例**反过来要求宿主导出动态符号
  （`-rdynamic` / `ENABLE_EXPORTS`，见 §12.7）——这不是插件的要求，是"宿主与插件
  必须看到同一个 `Counters()` / `GetRegistry()`"的要求；
* 插件注册名是**运行时契约**：同名重复注册会被注册表拒绝（不是后写覆盖），
  于是"跑的是哪个实现"永远可复现。

**还没有证明 / 明确不做**：

* **虚表布局仍然靠人守**：数据布局（sizeof/alignof/字段偏移）现在由
  `kPluginLayoutFingerprint` 自动覆盖（§12.8）；但"加/删/换序一个虚函数"不改变
  `sizeof`，指纹看不见，仍然要求改虚表的人递增 `kPluginAbi`。同理，枚举值与字段
  语义的变化也必须靠版本号。**"忘了 bump 就静默 UB"的范围已经缩到虚表/语义，
  但还没有归零。**
* **没有故障隔离**：插件的 `Step()` 崩了就是整个进程崩，与内置组件同级。插件
  不是安全边界，只装自己信任的 .so。
* **没有热更新 / 没有卸载**（§12.3 的所有权选择）。
* **没有按组件的能力清单**：插件里的组件能访问哪些通道/服务由**图**决定
  （`PortAccess` 严格模式 + `ServiceSpec::clients`），运行期不额外认插件身份。
* **线格式靠图对齐**：样例复用 `demo::Frame`（40 B）所以能直接进
  `examples/full_stack.yaml`。真实组件用自己的线格式时，`payload_bytes` 必须对上；
  想在 Build 期就拦住"代码按 A 读、图按 B 建"，得在图里声明 `PortAccess::type`
  （见 [27-context.md](27-context.md) §4.4），本轮样例没有用。
* **跨平台**：只有 Linux（`dlopen`）；Windows 上 `LoadPlugin` 直接返回"不支持"。

### 12.7 装载期的两条静默失败（2026-12-16 修）

> 补的是 [73-sanitizers-round2.md](73-sanitizers-round2.md) §5.3 与 §6.6 记的两条。
> 它们都不是内存安全，sanitizer 抓不到，跑起来也**不会有任何报错**；表现分别是
> "加载成功但一个组件都没注册"和"统计少一半 / 注册的类型查不到"。

#### (1) `LoadPlugin` 返回值说谎

`keel_runtime_register` 的签名是 `void(ComponentRegistry&)`（已发布的 ABI，本轮
不改），`ComponentRegistry::Register` 的失败信息止步于插件内部。于是同一个 `.so`
加载两次时：第二次的同名注册全部被拒 → 一个组件没多 → `LoadPlugin` 返回 `true`、
`error` 为空。故障要到装配阶段才以"组件 X 没有实现"的形式出现，离病因隔了一整个
阶段。

现在的判据是**注册表 size 有没有变**（方案 A，不动 ABI）：

```
before = registry->size()
keel_runtime_register(registry)              // 已发布的入口，签名保持不变
if (registry->size() == before) -> false + "加载成功，但没有注册任何组件"
```

外加一条**重复加载**的快速拒绝：glibc 的 `dlopen` 对同一个文件（同一 inode，哪怕
`a/b.so` 与 `a/./b.so` 这种写法差异）返回同一个句柄，所以当"这个句柄 + 这个注册表
的地址 + 它上次注册的名字**都还在**"三条同时成立时，在**调用插件代码之前**就拒绝，
并点名它上次注册了哪些组件（`已经加载过：…（plugin_source、plugin_plus_one）已经
在表里`）。只比注册表地址不够：注册表可以建在栈上，销毁后新注册表会复用到同一个
地址（`tests/plugin_abi_test.cc` 里就踩到过），所以还要看名字还在不在。

同一个 `.so` 加载进**另一个**注册表仍然允许（每个注册表各自有一份名字空间）。

**判据的边界**：只看 size，所以"注册了一半"（一个名字撞名、另一个成功）仍算加载
成功。要拦住它必须知道插件**打算**注册哪些名字，那需要新的插件导出（会动 ABI），
本轮不做；插件把每个 `Register` 的失败原因打在自己的 stderr 上是唯一线索。
`LoadPlugin` 也**不是**线程安全的（维护"已加载插件"静态表），要在起线程之前调用。

#### (2) 跨 DSO 的单例分裂

`detail::Counters()`（loan 诊断计数）与 `cdr::detail::GetRegistry()`（CDR 类型表）
都是「inline 函数里的函数级 static」，每个 DSO 各编译一份。GCC 会把它们标成
`STB_GNU_UNIQUE`（`nm` 里是小写 `u`，`readelf` 里是 `bind=UNIQUE`），但
**UNIQUE 不等于跨 DSO 去重**：合并只发生在"两个模块都通过动态链接器解析同一个
符号"时，而主程序默认**不导出**动态符号——宿主那份在静态链接期就已经绑定成私有
副本，根本没进 `.dynsym`。实测（x86-64 / GCC 13.3 / glibc 2.39；
`tests/plugin_abi_test.cc` 与 `tests/plugin_dso_split_test.cc`）：

| 宿主的链接方式 | `Counters()` 地址 | 宿主 `store(0)` + 插件 `+1` 后宿主读到 | CDR：插件注册、宿主查 |
|---|---|---|---|
| 默认 | 两份不同 | **0**（插件自己那份变成 1） | 查不到 |
| `-rdynamic` / `ENABLE_EXPORTS` | 两份相同 | 1 | 查得到 |

所以修法是**宿主导出动态符号**，并把它做成加载期的硬闸门：

* `keel-run` 与 `tests/plugin_abi_test.cc` 设 `ENABLE_EXPORTS ON`（= `-rdynamic`）；
* `channel.h` / `cdr.h` 各提供一个 `extern "C" __attribute__((weak, used))` 的稳定
  名字锚点（`keel_process_loan_counters` / `keel_process_cdr_registry`）；
  `LoadPlugin` 在调用注册函数前用 `dlsym(RTLD_DEFAULT, …)` 检查它们是否在全局动态
  符号表里，缺一个就**拒绝加载**并直接给出修法（原理见 `include/keel/dso.h`）；
* `tests/plugin_probe.cc`（一个合规插件）从**插件侧**报出它看到的两个地址与语义：
  `tests/plugin_abi_test.cc` 断言"宿主与插件各取一次必须相等，且宿主置 0 + 插件 +1
  → 宿主读到 1、插件注册的 CDR 类型宿主查得到"；`tests/plugin_dso_split_test.cc`
  是**故意不导出**的宿主，断言 `LoadPlugin` 拒绝而不是静默分家。

两条插件侧前提（都被现有入口符号要求隐含）：插件不能用 `-fvisibility=hidden`
（否则它那份 static 会变成 `LOCAL`，而且连入口符号都不会导出、根本加载不了），
也不能加 `-Wl,-Bsymbolic`（会让插件优先绑定自己那份）。

**边界**：`-rdynamic` 是**宿主侧**的部署要求，插件替宿主做不到；不加载插件的目标
（`keel-cli`、各测试）不需要它。宿主忘了导出时不会得到"数字不对"，而是在 `--plugin`
那一步拿到退出码 4 和一条写明修法的错误——这正是这条闸门存在的意义。

### 12.8 布局指纹：让"加字段忘 bump"自动失效（2026-12-16 增补）

> 补的是 [73-sanitizers-round2.md](73-sanitizers-round2.md) 与插件相关审计里反复
> 提到的那条：`kPluginAbi` 是手工常量。给 `ComponentBuildInput` 加一个字段却没人
> 记得递增时，旧插件会被放进来，然后按旧偏移读 `spec` / `error`——静默 UB，不是
> "加载失败"。§12.2 的三条规则里，"数据布局"这一半现在不再靠人守。

#### (1) 它是什么、覆盖什么

`include/keel/runtime.h` 里的 `kPluginLayoutFingerprint` 是**编译期常量**，算法是
FNV-1a（offset basis `14695981039346656037`，prime `1099511628211`）。输入按固定
顺序混入：

| 输入 | 抓什么 |
|---|---|
| magic `"keel.runtime.plugin.layout"` + 算法版本（1） | 指纹算法本身的版本化 |
| `kPluginAbi` | 手工版本号也是输入之一（bump 会让所有旧插件一起失效） |
| 14 个跨 DSO 类型的 `sizeof` / `alignof` | `Component` / `ComponentContext` / `ComponentBuildInput` / `ComponentRegistry` / `ContextCallResult` / `deploy::ComponentSpec` / `deploy::ServiceSpec` / `deploy::TypeId` / `deploy::Delivery` / `dp::ReadStatus` / `Publisher` / `Subscriber` / `Counter` / `Histogram` |
| 32 个字段的 `offsetof` | `ComponentBuildInput` 5、`deploy::ComponentSpec` 13、`deploy::ServiceSpec` 9、`deploy::TypeId` 3、`ContextCallResult` 2 |

为什么必须有 `offsetof` 这一层：`sizeof` / `alignof` 只能抓住"尺寸变了"。
`int a; float b;` → `float b; int a;` 的 `sizeof` 和 `alignof` **完全相同**，只有
成员偏移变。每个字段的 offset 都直接来自 `offsetof`（不是手写数字），所以声明
顺序一换，指纹就换，**同样不需要人记得改常量**。

这些结构体含 `std::string` / `vector` / `map`，按 C++17 不是 standard-layout，
`offsetof` 属于"条件支持"；`runtime.h` 因此显式压制了 `-Winvalid-offsetof`
（只压这一条）。前提是 GCC/Clang 在非多态类型上给出真实偏移——这没有被当成
信仰：`tests/plugin_abi_test.cc` 的 [4] 拿**真实对象**的成员地址与每一条
`offsetof` 逐一比对（27 条 offsetof + 3 条 `ComponentBuildInput` 的健全性检查；
引用成员没法用地址差验证，只断言首成员偏移 0、第二个成员在 `sizeof(void*)`、
以及成员表长度）。前提塌了，测试先红。

#### (2) 边界：哪些变化它抓不住（诚实表）

| 变化 | 指纹能抓住吗 | 依据 |
|---|---|---|
| 加/删字段 | **能**（当前这两个结构体没有尾部 padding，任何新增都会改 `sizeof`） | `sizeof` + 成员表 |
| 字段换序（含同尺寸不同类型） | **能** | 每个字段的 `offsetof` |
| 字段类型改尺寸/对齐 | **能** | `sizeof` / `alignof` / 后续字段偏移 |
| 同尺寸同对齐换类型（`uint32_t` → `float`） | **不能** | 偏移、`sizeof`、`alignof` 全都不变 |
| 虚表布局（加/删/换序虚函数） | **不能** | 加虚函数不改变 `sizeof` |
| 枚举值、字段语义 | **不能** | 布局完全没变 |

最后三行就是 `kPluginAbi` **仍然保留**的理由：C++17 没有反射，虚表与语义无法
从一个编译期常量里推出来。规则收窄为"改虚表/语义/同尺寸换类型时递增
`kPluginAbi`"，而不是原来的"任何布局改动都要记得"。

一条更细的边界：如果某个结构体**有尾部 padding**，而新增字段恰好能完全塞进
padding、且成员表也没更新，`sizeof` 可能不变。当前 `ComponentBuildInput` 是
80 B（`alignof=8`，无尾部 padding），所以"加一个字段"必然改 `sizeof`；这条
保证不自动推广到未来所有结构体——成员表本身也是这段契约的一部分。

#### (3) 闸门顺序与诊断

```
dlopen
  -> dlsym(keel_runtime_register)
  -> dlsym(keel_runtime_plugin_abi) / 比版本
  -> dlsym(keel_runtime_plugin_layout) / 比指纹      // 旧插件没有这个符号 -> 拒绝
  -> 宿主单例锚点 / 重复加载 / 调注册函数 / size 判据
```

指纹闸门放在版本闸门**之后**：版本不符时那句诊断更根本，而旧插件可能连指纹
符号都没有——先报"没有布局指纹"会把真正的版本问题盖掉。布局不符的错误信息
会同时给出两个十六进制指纹、`kPluginAbi` 的值、以及本进程的
`sizeof(ComponentBuildInput)` / `sizeof(ComponentRegistry)` 摘要；**不会**只说
"ABI 不符"，因为那会让人误以为 bump 一下版本号就能修好一个"旧插件没重编"的
问题。

#### (4) "加字段自动失效"的测试是怎么做的（关键证据）

不是手改一个假常量，也不是靠人记得改 fixture：

1. CMake 在 **configure 期**把 `include/keel` 整棵树复制到
   `build/.../plugin_stale_layout_include/`；
2. 在这个**副本**的 `ComponentBuildInput` 末尾文本替换追加一个
   `uint64_t keel_stale_layout_probe`（`kPluginAbi` 一个字符都不动）；源树里的
   `include/` 不被修改；
3. 用同一个 `tools/keel_run_plugin_demo.cc` 对着副本编译出
   `keel_plugin_stale_layout.so`（`BEFORE` include 保证 `keel/...` 先命中副本）；
   它导出的 `keel_runtime_plugin_abi()` 仍是 1，`keel_runtime_plugin_layout()`
   是新布局算出的值；
4. `tests/plugin_abi_test.cc` [5] 先 `dlsym` 直接读插件里的两个值，断言
   `abi == kPluginAbi` **且** `layout != kPluginLayoutFingerprint`；再调
   `LoadPlugin`，断言拒绝信息含 `布局不符` / `ComponentBuildInput`、**不含**
   `ABI 版本是`（否则证明的是版本闸门，不是指纹），且注册函数里的绊线一次都
   没执行；
5. 另有两个 fixture 覆盖手工形态：`keel_plugin_badlayout`（版本对、指纹是
   编造的）与 `keel_plugin_nolayout`（有版本号、没有指纹符号）。

`runtime.h` 一改，`CMAKE_CONFIGURE_DEPENDS` 会让 cmake 重新配置、副本随之刷新；
如果注入锚点消失，configure 直接 `FATAL_ERROR`，不会静默跳过这条用例。

本轮实测（x86-64 / GCC 13.3.0 / Release，同一份头文件）：

```
正常插件       abi=1  layout=0x57cb2490c386f5f6
加字段的插件   abi=1  layout=0xce0123d71428acae
宿主           abi=1  layout=0x57cb2490c386f5f6  sizeof(CBI)=80
LoadPlugin(加字段的插件) = false
  ... 布局指纹是 0xce0123d71428acae，本进程是 0x57cb2490c386f5f6：**布局不符** ...
```

两个 `abi` 相等、`layout` 不等，这就是"版本号拦不住、指纹拦住了"的直接证据。

**字段换序的实测**（手工实验，不进 ctest；证明 `offsetof` 那一层不是装饰）：把
`deployment.h` 里 `deploy::ComponentSpec::name` 与 `::process` 两条声明对调
（两者同为 `std::string`，`sizeof` / `alignof` 完全不变），同一份 `runtime.h`
算出的指纹从 `0x57cb2490c386f5f6` 变成 `0x9f2d735af6563436`。如果指纹只混
`sizeof`/`alignof`，这次对调会被漏掉；实际不会。

本次交付快照（2026-12-16，x86-64 / GCC 13.3.0 / Release）：整树零警告编译通过，
全量 ctest **76/76**；`plugin_abi_test` **101 条断言、0 失败**（其中 48 条是本轮
之前就有的装载语义断言）。
