# 50 · 服务声明（设计动机与缺口）

> 平台：Linux（x86-64 / aarch64）。验证状态：未验证。最后同步：2026-12-16。
>
> 边界：本篇只回答“为什么部署图里必须有服务声明、没有它的代价是什么”。
> 服务声明的实现与验收由并行任务推进；**本篇不记录接口细节，也没有任何实测**。
>
> **2026-12-16 复核：声明层已落地。** `deploy::ServiceSpec` / `Validate` /
> `MatchServiceChannel` 已在 `include/keel/deployment.h` 里，`service_spec_test`
> （159 项）为它提供验收证据——实现、字段决策、7 个错误码的真实输出与预算手算
> 全部记在 [56 部署层的服务声明](56-service-spec.md)。**本篇因此降级为“落地前的
> 缺口分析 + 测量计划”**：§1–§4 保留原文（含当时“未测”的记录，不删），§6 记录
> 复核后哪些缺口已关闭、哪些还开着。

---

## 1. 这项要回答什么

1. 部署图只有 `channels` + `components` 时，同步 RPC（服务）在声明层是隐形的。
   这会造成哪些**可观测**的后果：预算漏算、加载期校验够不着、Context 装配不出来、
   应用里出现第二份配置？
2. 一条服务声明至少要回答哪些问题：谁提供、谁可以调用、请求/响应上限、最大并发
   客户端数、默认超时、加载期如何校验、内存池如何计账？
3. 声明缺位时，哪些错误只能推迟到运行期或应用代码里？哪些可以在加载期变成诊断？
4. 声明落地后，用什么证据判定“接上了”，而不是“头文件里有个名字”？

---

## 2. 现在有什么真实数据

### 2.1 服务声明：未测（0 条）

* `svcspec` 两次被打死，代码没有落地；本轮由新的并行任务继续推进。
* 没有声明层的测试、日志、诊断样本或性能数字。
* 因此“服务声明”在本轮的状态是 **未测**，不是“部分可用”。

> 部署层的头文件在本轮写作期间仍在被并行修改；本篇刻意不引用任何未验收的
> 字段/函数，避免把“正在写的代码”写成“已完成的证据”。

> **上面这段是写作时的快照，已被复核推翻一半**：`svcspec` 的第三次推进
> （`svcspec2`）把代码落了地——`deployment.h` 的 `ServiceSpec` 有 7 个字段、
> `GraphSpec::services`、`ServiceChannelName` / `MatchServiceChannel`，并且有
> `tests/service_spec_test.cc` 注册进 ctest。所以“代码没有落地”这句**只对**
> 写作时刻成立；**“声明层没有任何实测数据”这句已经过期**，现行证据见
> [56 §7](56-service-spec.md)。原文保留，因为它准确记录了“一个被反复打断的任务
> 在文档里留下的是什么形态的空白”。

### 2.2 运行期 RPC 有数据，但不是声明层

`service.h` 的 `ServiceServer` / `ServiceClient::Call` 已经能跑（通道对 + 命名信号量，
显式超时、correlation id、迟到响应丢弃）：

| 证据 | 数字 | 来源 |
|---|---|---|
| `service_test` 往返 | p50 **1.02 µs** / p99 **5.7 µs** | [README §7.1](../README.md)（x86-64 空载） |
| `service_test` 跨进程 | fork 后父子各自 Create，ASan/TSan 下通过 | [30 §4.3](30-sanitizers.md) |
| 全量功能面 | `service_test` 在 x86 / Jetson / RK3588 均通过 | [33 §2](33-arm-verification.md)、[36 §4](36-rk3588-verification.md) |

这些数字证明的是**运行期 RPC 能工作**，不是“部署图能声明并校验一条服务”。两者之间
差的是加载期的契约，不是几微秒。

### 2.3 缺口是文档已记录的，不是猜的

* [27 §8](27-context.md) 明确写：`ctx.Call()` 做不出来，因为 `GraphSpec` 里没有服务声明
  （服务名、请求/响应槽大小、`max_clients`、超时都不在部署图里），`ServiceOptions`
  只能由应用手写；服务通道不在 `channels` 里，`deploy::Validate` 连 NAME 冲突都校验
  不到，预算也漏算这批派生段。
* [02 §14](02-api.md) 的 U-05 / U-17 把 `ctx.Call()` 与 `Service<Req,Rep>` 列为未兑现；
  `service.h` 是另一种形态的运行期实现，不是声明式接口。
* [25](25-api-drift.md) 的 U-17 / N-17 同样按“接口名未兑现、能力以另一形态存在”记账。

---

## 3. 缺什么、什么条件才能测

| 验收问题 | 需要的证据 | 现在 |
|---|---|---|
| 声明字段完整 | 合法 fixture 能加载；缺字段有具体诊断 | 未测 |
| 重名 / 缺 server / client 未声明 | `Validate` 返回具体错误码，且不产生半成品图 | 未测 |
| 超时契约 | `timeout=0` 有警告；运行期不给默认值而是拒绝 | 未测 |
| 预算与内存池 | 服务派生的 req/resp 段计入池账；池不够时 `E_POOL_TOO_SMALL` | 未测 |
| Context 装配 | 两个组件通过 Context 完成一次请求/响应，字节数与声明一致 | 未测 |
| 故障语义 | 无 server / 超时 / server 崩溃分别返回什么 `CallStatus` | 未测 |
| 成本 | 100 条服务的加载时间、段数、调用 p50/p99 | 未测 |

**测试条件**：声明契约先冻结；有独立的 fixture 与测试名；x86 空载 + 一台 ARM；
同一源码快照；跑的时候没有别的 agent 在改部署层。

> **2026-12-16 复核：上表 7 行里 4 行已关闭、1 行半关闭、2 行仍开着。**
>
> | 验收问题 | 复核后 |
> |---|---|
> | 声明字段完整 | **已关闭**：[56 §7](56-service-spec.md) 的“合法两服务图”断言零 error、恰好一条 `W_SERVICE_TIMEOUT_DEFAULT` |
> | 重名 / 缺 server / client 未声明 | **已关闭**：`E_SERVICE_DUPLICATE` / `E_SERVICE_NO_SERVER` / `E_SERVICE_UNKNOWN_CLIENT` 各有夹具图与真实诊断原文（[56 §4.2](56-service-spec.md)） |
> | 超时契约 | **半关闭**：加载期 `W_SERVICE_TIMEOUT_DEFAULT` 有真实输出；“运行期不给默认值而是拒绝”**未做**——`service.h` 的 `Call()` 仍有 100 ms 默认实参（[56 §2.4](56-service-spec.md)） |
> | 预算与内存池 | **已关闭**：`E_POOL_TOO_SMALL` 只差 1 B 就报，且点名是哪条服务的哪一段（[56 §4.2](56-service-spec.md)） |
> | Context 装配 | **仍开着**：`Context::Build` 不消费 `graph.services`，`ctx.Call()` 仍不存在（[56 §6](56-service-spec.md)） |
> | 故障语义 | **仍开着**：无 server / 超时 / server 崩溃分别返回什么 `CallStatus`，没有夹具 |
> | 成本（100 条服务） | **仍开着**：加载时间、段数、调用分位数一个都没测 |
>
> 上表是 **2026-12-16** 的复核原文。Context 装配、`ctx.Call` 超时拒绝与类型声明已在随后落地；2026-12-23 状态见 §6。

---

## 4. 测量计划（声明落地后照此跑）

```bash
# 0) 现有基线：只证明运行期 RPC，不证明声明
bash scripts/build_linux.sh --build --jobs 8
./build/linux/service_test
./build/linux/deployment_test
ctest --test-dir build/linux -R 'service|deployment' --output-on-failure

# 1) 声明用例注册后：先找测试名，再单独跑
ctest --test-dir build/linux -N | grep -i -E 'service|decl'
ctest --test-dir build/linux -R '<测试名>' --output-on-failure
```

**用例清单（黑盒）**：

1. 合法声明：加载成功，零诊断。
2. 服务名重复：具体错误码，图不落地。
3. 缺 `server`：加载期拒绝，不是运行期 `kCallNoServer`。
4. `client` 不在组件表里：加载期拒绝。
5. `timeout` 未声明：加载期警告；运行期无显式超时则拒绝。
6. 请求/响应大小为 0：加载期拒绝。
7. 池小于服务派生段：`E_POOL_TOO_SMALL`。
8. 装配后调用：请求/响应字节数正确；超时路径返回预期状态。

**通过判据**：每个非法 fixture 都有具体诊断且不产生半成品；合法 fixture 能完成一次
调用；预算把服务段算进去；100 条服务的加载时间与调用分位数有记录（x86 + 一台 ARM）。

---

## 5. 结论

* 服务声明本轮 **没有任何实测数据**；`service_test` 的数字不能拿来充当声明层的证据。
* 这个缺口是**加载期契约**缺口，不是性能缺口：补上它，预算、校验、Context 装配才会
  有同一个来源；补不上，应用就得继续手写第二份 `ServiceOptions`。
* 在该任务收尾前，不要把“服务声明”写进已完成能力清单。

---

## 6. 后续复核（2026-12-16）：哪些话还成立

**已成立的判断**：

* “缺口是加载期契约缺口，不是性能缺口”——落地后完全验证：`ServiceSpec` 带来的是
  `Validate` 的 7 个错误码和预算口径，`service_test` 的 µs 数字一个都没变。
* “补不上就得手写第二份 `ServiceOptions`”——落地后仍成立，但**换了个位置**：
  部署图现在有服务声明，可 `Context::Build` 还不会把它变成 `ServiceOptions`，
  所以应用**仍然**手写，只是现在有了“加载期可校验的那一份”作对照。
* “不要把 `service_test` 的数字当成声明层的证据”——仍然成立，[56](56-service-spec.md)
  §4.2 用的是 `service_spec_test --dump` 的诊断原文，不是 RPC 延迟。

**已被推翻**：

* §2.1 的“代码没有落地 / 声明层 0 条实测”——见 [56](56-service-spec.md)：代码落地，
  `service_spec_test` 159 项检查在 ctest 里常跑。
* §5 的“本轮没有任何实测数据”——对**本篇写作时刻**成立，对**现在**不成立。

**2026-12-23 复核**：第 1–3 条已关闭（`ctx.Call()` 已接线，0/0 超时拒绝，`request_type` / `response_type` 已落地，见 [56](56-service-spec.md)、[65](65-service-type.md)）。同机跨进程同步 RPC 现由 `E_GRAPH_CROSS_PROCESS` 在加载期拒绝。

**仍然开着的**（不要在别处写成已完成）：

1. 服务的故障语义矩阵（无 server / 超时 / server 崩溃）仍缺完整夹具。
2. 100 条服务的成本测量（加载时间、段数、调用分位数，x86 + 一台 ARM）。

> 编号说明：本篇是 `50`，实现篇是 [56](56-service-spec.md)。两篇**不是重复**：
> 50 记“为什么需要、当时缺什么”，56 记“现在有什么、怎么验的”。任务书里
> `50-service-spec.md` 这个文件名没有采用，因为 56 已经占用了“服务声明实现”这个
> 主题；**本篇文件名保持 `50-service-declaration.md`**，避免与 56 撞主题。
