# 25 · API 漂移报告

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。
> 说明：与 2026-12-15 的 `include/keel/` 逐项核对。

> 对照对象：[02 核心 API（设计稿）](02-api.md) 与 `include/keel/`（快照：2026-12-15 15:50，21 个头文件；复核：2026-12-15 傍晚，33 个头文件）。
> 结论先行：设计稿列出的 **42 条可验收契约**中，**一致 8 条、有差异 16 条（含 2 条部分实现）、未实现 18 条**。另有实现新增（草案完全未提）23 项、设计文档内部自相矛盾 10 处。
> 本文只记录事实与处置，不做美化。02 已按本文结论改写，签名一律以 `include/keel/` 为准。
>
> **快照边界**：对齐期间（15:52–16:00）及其后新增了 `qos.h`/`service.h`/`capi_param.h`/`budget.h`/`fault.h`/`merger.h`/`pal/rt.h`/`test/leak.h`/`context.h`/`supervisor.h`/`supervisor_config.h`/`cdr.h`/`graph.h`。其中 7 个产品模块计入"实现新增"（N-16..N-22；`test/leak.h` 是测试基础设施，不计数），`graph.h` 计入 N-23；`context.h`/`supervisor.h` 是对 U-05/U-15 的部分兑现，**改判**归入"有差异"，不重复计为实现新增。`cdr.h` 兑现 U-13 的 CDR 部分；`.kidl` 解析与生成器后来以 `tools/keel_gen.cc` 落地，`keel-gen` 构建目标与 `kidl` 这个 ctest 用例在 2026-12-16 补齐（[55](55-kidl.md)），U-13 保留在"未实现"只对 `--check-compat` / `--reflect` / Rust 生成成立。逐项登记见 [02 §19](02-api.md)。

---

## 1. 统计与计数口径

| 类别 | 条数 | 含义 |
|---|---|---|
| 一致 | 8 | 设计稿承诺的契约在代码里有对应物，且签名/语义可对上（允许实现机制更具体） |
| 有差异 | 16 | 有对应能力，但签名、命名、类型或语义不同（含"同能力不同形态"与 2 条部分实现：U-05 `Context`、U-15 `Supervisor`） |
| 未实现 | 18 | 设计稿的**接口名**在 `include/keel/` 里不存在（U-03/U-17/U-13 的**能力**以另一形态出现：`qos.h`、`service.h`、`cdr.h`，见 §2.3 对应行与 [02 §19](02-api.md)） |
| 合计 | 42 | 设计稿中可独立验收的契约条目 |
| 实现新增 | 23 | 代码里有、设计稿完全没提的重要公开接口（含快照后新增的模块；`graph.h` 为 N-23） |
| 文档矛盾 | 10 | 设计稿自身前后说法冲突（见 §3） |

计数口径（避免"数字看起来很大/很小"）：

- 一条 = 一个可独立验收的契约（一个函数/一个类型/一组同名机制）。同一机制的整组命令算**一条**，组内条数写在备注里（例：CLI 的 14 条命令算 U-19 一条）。
- 设计稿的"设计取向"表按**取向**计条（不按其中的每一个 API 计），因为取向是可验收的（偏离要能指出具体位置）。
- 只有散文描述、没有接口承诺的段落不计条（例如 §12.2 的反模式检测手段）。
- **本轮（2026-12-15 晚）只改行内状态，不改 8/16/18**：U-11 的能力已完全兑现、U-13 的 `.kidl` 解析与生成器已可用、U-05 只剩 `Call`/`Config`、U-15 补上了配置层（`supervisor_config.h`）。这三条计数是"接口名对齐"的结果，把它们改判为"有差异/一致"属于分类决定，应与本轮文档同步分开做（见 [02 §14 复核注](02-api.md)）。

---

## 2. 逐条对照表

### 2.1 已实现且一致（8 条）

| 接口 | 设计（02 稿） | 实现（include/keel/） | 处置 |
|---|---|---|---|
| C-01 错误处理不抛异常 | §1「`Status`/`Result<T>` 返回值，默认不抛异常」 | 全部头文件以 `bool`/枚举/`std::optional`/`error()` 字符串返回；唯一的 `try/catch` 在 `scheduler.h` 里兜线程创建失败，不跨越 API 边界 | 保留；02 §13 改写为实际机制 |
| C-02 公开面 C++17、无第三方依赖 | §1「公开面全部 C++17」 | `CMakeLists.txt` 的 `keel` 是 INTERFACE 库，`target_include_directories(... include)`；头文件只含标准库 | 保留 |
| C-03 布局即线上格式、同机不序列化 | §3「`layout`（零拷贝）……否，直接按偏移访问」 | `idl.h` 的类型即字节布局；`channel.h` 按 `payload_bytes` 整槽搬运；`recorder.h` 落盘的是原始字节 | 保留；CDR 那一半另计 U-13 |
| C-04 数据访问零拷贝（指针） | §1「指针 / `span`，零拷贝」 | `Subscriber::Borrow(const void**, size_t*, uint64_t*)` + `dp::Ring::BorrowNext` + `Release()` | 02 §3.6；读者侧成立，发布侧另计 M-04 |
| C-05 「无新数据」不是错误 | §10「`Skip` 本轮无新数据，非错误」 | `dp::ReadStatus::kEmpty`；`Subscriber::Read` 在无新帧时返回它而不是失败 | 02 §13；注意 C ABI 用 `KEEL_ERROR_EMPTY`（负值）表达同一件事，见 M-13 |
| C-06 加载期校验、有错拒绝启动 | §2.3/§12.2「`keel validate` 加载期告警」 | `deploy::Validate` 返回 `Diagnostic` 向量，`HasError()` 为真时调用方拒绝启动；`config.h` 对未知键直接报错 | 02 §5；机器人示例 `robot_app.cc` 用返回码 4 落实"拒绝启动" |
| C-07 参数：整体校验后原子发布 | §6「先校验所有节点……再原子提交；任一节点拒绝则整体回滚」 | `ParamSet::Transaction::Commit`：先整批校验，任一非法则一个字段不改、版本号不变；再写非当前 slab 并原子切索引 | 02 §7；跨节点部分另计 U-09 |
| C-08 ABI 版本号与运行期校验 | §9「ABI 版本单调递增，`keel_abi_version()` 供绑定层运行期校验」 | `capi.h` 有 `#define KEEL_ABI_VERSION 1u` 与 `uint32_t keel_abi_version(void)` | 保留；版本号语义一致 |

### 2.2 已实现但签名或语义不同（16 条）

| 接口 | 设计（02 稿） | 实现（include/keel/） | 处置 |
|---|---|---|---|
| M-01 组件生命周期与触发 | `Configure(Config&) → Activate → Process(Context&) → Finalize`，`Process` 返回 `Status` | `executor.h`：`virtual bool Step() = 0`；没有 Configure/Activate/Finalize；返回 `false` 表示请求停止整个执行器 | 02 §4.1 按实现写；设计生命周期归入 U-07 |
| M-02 组件端口绑定 | `cfg.Input<PointCloud>(name).Qos(...).Required()`、`cfg.Output<T>(name)` | `Publisher::Create(ChannelOptions)` / `Subscriber::Open(ChannelOptions)`：名字、`payload_bytes`、`depth`、`delivery` 全由调用方手工给出，无类型绑定 | 02 §2/§3；类型化端口归入 U-07 |
| M-03 消息边界 | `const PointCloud*` 强转到消息首地址，带消息头与变长段 | 定长槽：读出永远是 `payload_bytes` 字节，不记录本条实际长度，无消息头（`e2e::Header` 是载荷的一部分，不是通道元数据） | 02 §3.5 明写"短消息尾部可能是上一帧残留" |
| M-04 发布侧零拷贝 | `ctx.Loan(out, cap)` 写时预留 chunk，写即发布，`Commit()` 后 loan 失效 | `channel.h`：`Publisher::LoanSlot/Commit/Discard`（+`LoanSlotEx`/`CommitEx`）已实现写时预留；但宿主是 `Publisher` 而不是 `ctx`，槽位定长 `payload_bytes`、无消息头、单写者、同时只允许一笔未完成 Loan | 02 §3.7；能力已兑现、形态不同，见 §5.1 |
| M-05 错误类型 | 统一 `Status`/`Result<T>`，`Ok()`/`Skip()`/`ResourceExhausted()`/`Aborted()` 等工厂 | 三套互不相干的枚举 + `bool` + `error()` 字符串：`dp::ReadStatus`、`dp::PublishStatus`、`deploy::Diagnostic::Level`；无公共 `Status` 类型 | 02 §13 给出映射表；统一状态类型归入 U-04 |
| M-06 参数 API | `cfg.Param("k", &var).Range(0.5,10.0).HotReload()`，模板类型（double/int/string） | `ParamSet::Declare(key, double)` + `Transaction{Set, Commit, error}` + `Snapshot{Get, version}`；值类型统一 `double` | 02 §7；Range/Enum/ReadOnly 归入 U-08 |
| M-07 健康 API | `ctx.ReportHealth(Health::Degraded("lidar dropout 120ms"))` + `cfg.SubscribeHealth(&C::OnHealth, this)` | `Watchdog(names, timeout_ns, fatal_after)` + `Beat()`/`Check()`/`SetCallback(Callback)`；状态是 `HealthState{kOk,kDegraded,kFatal}`，`HealthRecord` 是统计快照 | 02 §8.1；上报式 API 归入 U-10 |
| M-08 指标 API | `ctx.Counter(n).Inc()`、`ctx.Histogram(n).Observe(ms)`、`ctx.Gauge(n).Set(v)` | `Registry::Counter(n)` 返回 `Counter&`，方法是 `Add(n=1)`；`Registry::Histogram(n)` 返回 `Histogram&`，方法是 `Record(ns)`；**`Gauge` 已于 2026-12-15 晚补上**（`Set`/`Add`/`value`；`ComponentContext::Gauge` 带 `"<组件名>."` 前缀） | 02 §8.2；Gauge 见 §2.3 的 U-11（能力已兑现，宿主是 `ComponentContext`） |
| M-09 录制 API | `Recorder rec; rec.Open("run.mcap", {.channels, .compression=Zstd, .max_size_mb=4096, .rotate=true})` 值语义 | `Recorder::Create(const Options&)` 返回 `unique_ptr<Recorder>`，失败返回 `nullptr`；`Options{path, fsync_per_record, max_bytes}`；`Append(Record)`；自有格式无压缩、无轮转 | 02 §9；Zstd/mcap/rotate/channels 归入 U-12 |
| M-10 IDL 写法 | `.kidl` 语法（`using`、`[fixed, max=N]`、`[optional]`、`string<N>`）+ `keel-gen` 生成 | `idl.h`：手写 C++ `struct` + `KEEL_FIELD(Type, member)` 宏 + `MakeTypeDesc<T>()` + `Validate`/`SameLayout`；要求 trivially copyable、standard layout | 02 §6；生成器与 DSL 归入 U-13 |
| M-11 部署描述 | `.kgraph.yaml` / `.kdep.yaml`：`profiles`、`executors`、`cores`、`transport`、`memory.pool.chunk_sizes`、`watchdog` | 两条声明面共用 `deploy::GraphSpec`：`config.h` 的行式文本（`channel`/`component`/`deploy`/`degradation` 四种块，**不**支持 `cores`/`executors`）与 `yaml.h` 的 YAML 子集（[40](40-yaml.md)）；`executors`/`cores` 进 `GraphSpec`，静态层 `Validate`/`ValidateExecutors` + Build 期 `BuildExecutorPlan` 两层校验（[59](59-deploy-cores.md)）；`profiles` 由 `profile.h` 做选择与白名单覆盖（[60](60-profiles.md)）；`degradations` 进 `Deployment::degradations`（[40 §5.6](40-yaml.md)）；`transport` / `memory.pool.chunk_sizes` / `watchdog` 仍无字段 | 02 §5；仍是单文件（无 `.kgraph` + `.kdep` 拆分），剩余字段归入 U-14 |
| M-12 执行器形态 | YAML 声明 `type: dedicated` / `type: pool`，含 SCHED_FIFO、priority、stack_kb | `executor_plan.h` 的 `ExecutorSpec`（`type: thread\|isolated\|pool`、`cores`、`policy: other\|fifo\|rr\|deadline`、`priority`、`nice`、`stack_kb`、`deadline_*_ns`）+ `BuildExecutorPlan` → `ScheduleConfig`，由 `scheduler.h` 在创建期落地（栈写进 `pthread_attr_t`、nice 用 `setpriority`、fifo/rr/deadline 走 `sched_setattr`，映射与降级见 [59](59-deploy-cores.md) / [66](66-sched-attrs.md)）。形态差异是"每组件一个执行器"（`component_executor`）而不是设计稿的 `type: dedicated` 语义 | 02 §4.2/§4.3；能力已兑现、字段名不同 |
| M-13 C ABI 面 | `keel_ctx`/`keel_component`/`keel_loan`，`keel_ctx_get`/`keel_ctx_loan`/`keel_param_get_double`/`keel_now_ns`；"字符串一律 `const char* + len`" | `capi.h`：`keel_publisher`/`keel_subscriber`/`keel_stats`/`keel_channel_options`；`capi_runtime.h`：`keel_scheduler`/`keel_watchdog`/`keel_metrics`；`capi_param.h`（快照后）：`keel_paramset_*`/`keel_config_parse`。名字一律 NUL 结尾，扩展用 `_v2`/`_ex`/`borrow` 追加；错误码为 `KEEL_OK` + 12 个负值 | 02 §12（参数面见 §12.4）；C ABI 的 ctx/loan/now 面仍缺（C++ 的 `Loan` 已在 `channel.h`，见 §5.1） |
| M-14 回放语义 | `keel replay --clock sim --rate 1.0`：`SimClock` 驱动，所有组件时钟切换 | `Player::Open/Next/SeekTime/SetChannelFilter`；时间戳原样保存在 `Record::ts_ns`，没有任何时钟注入接口 | 02 §9.2；SimClock 归入 U-06 |
| U-05 运行期上下文（原列未实现，2026-12-15 傍晚改判） | `ctx.Get()` / `Loan()` / `ShouldAbort()` / `Call()` / `ReportHealth()` / `Counter()` / `Histogram()` / `Gauge()`，由 `Config` 装配 | `context.h`：`Context::Build/For/Params` + `ComponentContext{Publish,Subscribe,Loan,Get<T>,Call,ReportHealth,Counter,Gauge,Histogram,ShouldAbort,Params,NowNs,ComponentName,LastError,AccessErrors}`；**部署绑定器 + 八项运行期能力**，只剩 `keel::Config` 容器没有（`Call` 已于 2026-12-16 接线，类型化端口在 `ports.h`） | 02 §14.1、[27](27-context.md)；部分实现且只剩 `Config` 一处缺口，见 §5.2 |
| U-15 降级链（原列未实现，2026-12-15 傍晚改判） | §2.3 `degradations` YAML：`level` / `on` / `action: set_param \| switch_input \| activate` | `supervisor.h`：`Report`/`Tick`/`ConfirmRecovery`/`Retry`/`OnAction`/`SetLevelCallback` + 防抖/超时/逐级恢复；`supervisor_config.h`：把 `degradation <触发源> { from / to / confirm_ms / action }` 块校验并 `Build` 成 `Supervisor`（动作按 `ActionTable` 注册），由 `tests/supervisor_config_test.cc` 覆盖；YAML 的 `degradations:`（2026-12-17）与行式文本复用同一个 `config::DegradationSpec` 与同一个 `Validate` / `Build`。动作仍是调用方回调，内置 `set_param`/`switch_input`/`activate` 不存在 | 02 §14.1、[29 §8.8](29-supervisor.md)、[40 §5.6](40-yaml.md)；机制 + 配置层（行式文本与 YAML）都已实现 |

### 2.3 未实现（18 条）

| 接口 | 设计（02 稿） | 实现（include/keel/） | 处置 |
|---|---|---|---|
| U-01 `keel/keel.h` 总头文件 | §2「`#include <keel/keel.h>`」 | 无此文件；按模块 include（`keel/channel.h` 等） | 02 §14 |
| U-02 `KEEL_REGISTER_COMPONENT` | §2「`KEEL_REGISTER_COMPONENT(ObstacleFusion);`」 | 无任何注册宏；组件靠 `keel::Scheduler(std::vector<ScheduleConfig>, std::vector<std::unique_ptr<Component>>)` 手工装配 | 02 §14 |
| U-03 `Qos` 预设 | §2/§12「`Qos::Sensor()`、`Qos::Derived()`、`Qos::Control()`、`Qos::TransientLocal()`」 | 预设工厂不存在；快照后新增的 `qos.h` 给了 `Qos` 数据模型 + `CheckCompatibility` + `ToChannelParams`，但通道层仍只认 `ChannelOptions`，QoS 未接进通道 | 02 §14、§19 |
| U-04 `Status`/`Result<T>` 与工厂 | §10「`Status::Skip()`、`Status::ResourceExhausted("...")`、`Status::Aborted()`、`Status::NotFound("tile")`」 | 无 `Status`/`Result` 类型；返回 `bool`、`std::optional<T>`、枚举或 `error()` 字符串 | 02 §14 |
| U-06 `Header` / `Header::Inherit` / 时钟域 | §2「`loan->header = keel::Header::Inherit(*pc)`」，§2.2 注「`t_acquire` 透传」，§8「`Clock` 切换为 `SimClock`」 | 无消息头类型、无 `Inherit`、无 `Clock`/`SimClock`/`clock_id`；`pal::clock.h` 只有 `MonotonicNs`/`RealtimeNs`/`ClockMonitor` | 02 §14 |
| U-07 `Config` 句柄与声明式装配 | §2「`keel::Config& cfg` 上的 `Input<T>`/`Output<T>`/`Param`/`DeclareLatencyBudget`」 | 无 `keel::Config` 类型；`keel::config` 是**文本部署配置解析器**（`config::Parse`），语义完全不同 | 02 §14；同名不同物，见 §5.2 |
| U-08 参数声明式属性 | §6「`.Range(0.5,10.0)`、`.ReadOnly()`、`.Required()`、`.Describe()`、`.HotReload()`」 | `ParamSet` 只有 `Declare(key, double)`；无范围校验、无只读/热更新标记、无描述 | 02 §14 |
| U-09 跨节点参数两阶段提交 | §6「先校验所有节点可达并接受新值，再原子提交」 | 单进程 `ParamSet` 内成立（C-07）；跨进程/跨节点协议不存在 | 02 §14 |
| U-10 健康事件上报/订阅 | §7「`ctx.ReportHealth(...)`」「`cfg.SubscribeHealth(...)`」 | `Watchdog` 只做心跳超时检测；没有"组件主动报告一条健康事件并带文本原因"的接口 | 02 §14 |
| U-11 `Gauge` | §7「`ctx.Gauge("fusion.track_count").Set(n)`」 | **已实现**：`metrics.h::Gauge`（`Set`/`Add`/`value`）+ `Registry::Gauge` + `ComponentContext::Gauge`（自动加组件名前缀）；`ToJson()` 多出的 `"gauges"` 键**只在注册过 Gauge 时出现** | 02 §8.2、[27](27-context.md)；能力已兑现，`ctx->Gauge(name).Set(n)` 可用（`ctx` 是 `ComponentContext*`，比设计稿多一个解引用） |
| U-12 录制通道选择/压缩/轮转/mcap | §8「`.channels = {...}`、`.compression = Zstd`、`.max_size_mb = 4096`、`.rotate = true`」 | `Recorder::Append` 由调用方决定写哪条；无压缩、无轮转、非 MCAP（自有 `KEELREC` 格式） | 02 §14 |
| U-13 `.kidl` + `keel-gen` + CDR | §3「`keel-gen --idl idl/*.kidl --cpp --rust --reflect --out gen/`」「`keel-gen --check-compat`」「`cdr` 跨机编码」 | **CDR 已实现**（`cdr.h`：LE/BE、XCDR1/2、`Codec`）；**`.kidl` 也已解析**：`tools/keel_gen.cc` 生成类型头 + `channels_gen.h` + `graph_gen.h` + `manifest.json`，构建目标 `keel-gen` 已就位，`tests/kidl_test.sh` 端到端验收（幂等、`layout_hash` 与编译期哈希逐字节一致、错误带行号，已注册进 ctest）；`tools/gen_idl.cc` 是更早的极简 schema 生成器。仍缺 `--check-compat`、`--reflect` 与 Rust 生成 | 02 §19、[32](32-cdr.md)、[55](55-kidl.md)；能力基本兑现，U 只对接口名与兼容性检查成立 |
| U-14 YAML 图/部署 + profiles + executors + transport + memory + watchdog | §2.2/§2.3 的两份 YAML | 只有行式文本配置；`GraphSpec` 无 profiles/executors/cores/transport/pool 字段 | 02 §14 |
| U-16 延迟预算声明与全局校验 | §2「`cfg.DeclareLatencyBudget(keel::Millis(15))`」，§5「服务端最坏响应 < 调用方超时，加载期校验」 | 无预算声明 API；`ScheduleConfig::budget_ns` 只做单步 overrun 计数，不参与加载期可行性推导 | 02 §14 |
| U-17 `Service<Req,Rep>` 与 `ctx.Call` | §5「同步 RPC，显式超时」 | 设计接口名不存在；快照后新增的 `service.h` 已实现通道化同步 RPC（`ServiceServer`/`ServiceClient::Call`，`timeout_ns` 默认 100 ms），但没有模板/注册宏/上下文 | 02 §14、§19 |
| U-18 Rust 绑定 | §4「`use keel::{Component, ...}`」「`keel::register!`」 | 没有 Rust 绑定与注册宏；`proto/keel-dp/` 是独立的 Rust 数据面原型（10 个测试），不链接 C++ 库；C ABI 只到通道/调度/看门狗/指标/参数 | 02 §14 |
| U-19 `keel` CLI（14 条命令） | §11「`run`/`validate`/`graph`/`list`/`echo`/`hz`/`latency`/`param`/`health`/`rec`/`replay`/`bench`/`analyze`/`trace`」及 `--output json` | 无名为 `keel` 的可执行目标；已有 `keel-cli`（`doctor`/`top`/`ls`/`gc`/`analyze`/`graph` 6 条，其中 5 条对应设计稿能力），其余命令与全局 `--output json` 仍缺（`doctor`/`ls`/`top`/`analyze` 已支持 `--json`）；`tools/gen_idl.cc`、`tools/graph_export.cc` 仍无 CMake 目标 | 02 §14；**5/14 以不同名部分兑现** |
| U-20 `Millis` 时长辅助 | §2「`keel::Millis(15)`」「`keel::Millis(5)`」 | 无 `Millis` 类型/函数；代码里直接用 `std::chrono::milliseconds` 或裸 `uint64_t` 纳秒 | 02 §14 |

---

## 3. 设计文档内部自相矛盾（10 处）

这些不是"实现没跟上"，而是 02 稿自己前后说法冲突。改写 02 时已消解（以实现为准），此处留档。

| # | 位置 | 矛盾 | 影响与处理 |
|---|---|---|---|
| S-01 | §2.1 第 55 行 vs §4.1 第 319 行 | 同一字段两个名字：C++ 示例注「透传 `t_acquire`」，Rust 示例注「透传 `t_capture`」 | 实现里没有任何消息头，两者都不存在；02 §14 统一记为 `t_capture`/`t_acquire` 均未实现，并注明命名冲突未决 |
| S-02 | §2.1 第 63 行 vs §2.1 要点第 80 行 | 「`return loan.Commit(); // 发布`」与「`ctx.Loan()`……写入即发布」冲突：若写入即发布，`Commit()` 无意义 | 改写后的 02 不采用该表述（只描述实现里的 `Publish` 拷贝语义）；冲突本身在 02 §18 以 S-02 列名 |
| S-03 | §1「异步」行 vs §7 | §1 称「只有 `Loan` 是写时预留，其余同步 —— 回调/未来式会让确定性分析变复杂」，§7 却用 `cfg.SubscribeHealth(&SafetySupervisor::OnHealth, this)` 注册回调 | 实现同时存在两种世界观：`Watchdog::SetCallback`（回调）与 `Scheduler`（同步节拍）。02 §8.1 明确回调运行在 `Check` 所在线程、必须短小不阻塞——但这已经是回调，与 §1 的取向相反 |
| S-04 | §2.1 第 52 行 vs §3.2「定长数组」行 | `ctx.Loan(out_, pc->points.size())` 把元素个数当容量传，暗示容量运行期可变；§3.2 说 `[fixed, max=N]` 内联存储、"字段偏移固定" | 定长消息的 capacity 参数没有意义；实现选了定长槽（`payload_bytes`），02 §3.5 写明 |
| S-05 | §5 调用侧第 379 行 | `ctx.Call(map_srv_, query, &rep, keel::Millis(5))` 里的 `map_srv_` 没有任何获取途径：§2.1 的 `Config` 只有 `Input`/`Output`/`Param`/`DeclareLatencyBudget`，全文无服务客户端声明 API | 示例不可构造；`Service` 整体记为 U-17 |
| S-06 | §9 约定第 498 行 vs 第 491 行 | 「字符串一律 `const char* + len`，不用 NUL 结尾」，但同节的 `keel_param_get_double(keel_ctx*, const char* name, double*)` 没有 len 参数 | 设计自身不一致；实现反向选了 NUL 结尾（M-13），02 §12 按实现写并声明这条设计约定作废 |
| S-07 | §9 约定第 497 行 vs 第 489 行 | 「所有返回值用 `keel_status`」，但 `void keel_loan_abort(keel_loan* loan);` 返回 void | 实现里的 `destroy`/`release` 类函数同样返回 void（重复 destroy 是空操作），02 §12 明确"销毁类函数返回 void"是既定约定 |
| S-08 | §2.2 `edges` vs §2.1/§8 | 图里边写成 `fusion/lidar.front`（组件/端口路径），代码与录制列表用扁平通道名 `lidar.front` | 两套命名无法互相推导；实现只有扁平通道名，02 §3.1 写明"通道名即共享内存段名，无层级" |
| S-09 | §3.1 `PointCloud` vs §2.3 `memory.pool` vs §12.1 | `[fixed, max = 2_000_000] PointXYZI points`（16 B/点）= **32 MB**，但 §2.3 最大 chunk 只有 4 MB，§12.1 还写「大点云……+ 4 MB chunk」 | 设计给出的最大点云装不进它自己声明的池；量级差 8 倍，属于硬冲突。实现用 `payload_bytes` 定长槽，由调用方保证 `sizeof(T) <= payload_bytes` |
| S-10 | §12.1「需要并行」行 | 「拆成多个 `Processor` 挂到 `pool` executor」：全文没有定义 `Processor`（只有 `Component`），也没有"组件挂到某个 executor"的 API；§2.3 的 `type: pool` 同样没有绑定接口 | 术语悬空；实现用 `Scheduler` 一个 `ScheduleConfig` 对一条线程（M-12），02 §4.3 写明 |

---

## 4. 反向覆盖：实现有、草案完全没提（23 项）

| 接口 | 文件 | 作用 | 02 中的位置 |
|---|---|---|---|
| N-01 `Subscriber::Borrow` / `Release` | `include/keel/channel.h` | 零拷贝读：原地借用下一帧，`Release` 前槽位不被覆盖（仅 `kQueue` 安全） | §3.6 |
| N-02 `Publisher::PublishEx` | `include/keel/channel.h` | 返回 `dp::PublishStatus`，把"环满"和"载荷超限"分开——生产者处置完全不同 | §3.2 |
| N-03 通道自省 | `include/keel/channel.h` | `published()`/`subscribers()`/`payload_bytes()`/`delivery()`/`valid()`/`id()`：统计与排障入口 | §3.2/§3.3 |
| N-04 `dp::Ring` 数据面 | `include/keel/dp/ring.h` | SPMC 单写者环、偏移量布局、读者租约驱逐、`Inspect` 段头校验 | §3.4 |
| N-05 `Scheduler` | `include/keel/scheduler.h` | 每组件一条线程、固定节拍、尽力绑核、`budget_ns` 超期计数 | §4.3 |
| N-06 `LetExecutor` / `LetComponent` / `LetContext` | `include/keel/let.h` | LET 落地：读冻结、写延迟生效、逐比特确定；草案只在 §1 提到"LET 概念" | §4.5 |
| N-07 `ParamSet`（双缓冲 + pin） | `include/keel/param.h` | 无锁无撕裂的参数读；草案只给了 `cfg.Param` 声明式外观 | §7 |
| N-08 `Watchdog` | `include/keel/health.h` | 心跳/超期/降级/致命状态机 + `max_gap_ns` 取证 | §8.1 |
| N-09 `Counter`/`Histogram`/`Registry` | `include/keel/metrics.h` | 定点分桶直方图（误差 ≤ 6.25% 可证明）+ JSON 导出 | §8.2 |
| N-10 `e2e`（CRC-32C + 序号 + DataID） | `include/keel/e2e.h` | 应用层完整性/伪装/丢失/重复/乱序检测；草案完全没提 E2E API | §10 |
| N-11 `Player::SeekTime` / `SetChannelFilter` | `include/keel/recorder.h` | 按时间戳定位回放、按通道过滤 | §9.2 |
| N-12 `Gateway` / `IPeerTransport` | `include/keel/gateway.h` | 对端中间件边界（DDS/ROS 2 桥接接缝）+ 双向统计 | §11 |
| N-13 `disc::Registry` | `include/keel/discovery.h` | 跨进程通道注册表：订阅端只需通道名，不用人工传布局参数 | §11 |
| N-14 `config::Parse/ParseFile/Serialize` | `include/keel/config.h` | 行式部署配置解析 + 规范序列化（往返一致），加载期第一道门 | §5 |
| N-15 `pal::MonotonicNs` / `RealtimeNs` / `ClockMonitor` | `include/keel/pal/clock.h` | 两条时间轴分离（测量 vs 绝对时间戳）+ 墙钟跳变/单调时钟停滞监控 | §3.9 |
| N-16 `Qos` / `CheckCompatibility` / `ToChannelParams` | `include/keel/qos.h`（快照后） | 可靠性/持久性/历史的显式表达 + 两端 QoS 兼容性检查 | §19 |
| N-17 `ServiceServer` / `ServiceClient::Call` | `include/keel/service.h`（快照后） | 通道对 + 命名信号量的同步 RPC，超时与迟到响应丢弃 | §19 |
| N-18 `keel_paramset_*` / `keel_config_parse` | `include/keel/capi_param.h`（快照后） | 参数集与配置解析的 C ABI（事务语义与 C++ 侧一致） | §12.4、§19 |
| N-19 `ResourceBudget` / `Compute` / `Check` | `include/keel/budget.h`（快照后） | 从部署图算段内存/CPU 预算并在启动前校验 | §19 |
| N-20 `FaultKind` / `Injector` / `Preset` | `include/keel/fault.h`（快照后） | 丢帧/重复/乱序/翻位/发布失败/延迟的可复现注入 | §19 |
| N-21 `Merger` / `MergerOptions` | `include/keel/merger.h`（快照后） | 多路按时间戳配对合成一路（多传感器时间对齐） | §19 |
| N-22 `RtConfig` / `LockProcessMemory` / `SetCurrentThreadName` | `include/keel/pal/rt.h`（快照后） | 绑核/优先级/mlock/线程名/高分辨率定时器的复用封装 | §19 |
| N-23 `BuildSchedule` / `Schedule` / `GraphRunner` | `include/keel/graph.h` | 组件依赖图 → 相位调度；补 Executor/Scheduler 都缺的"谁必须在谁之前" | [28](28-graph.md) |

---

## 5. 最严重的 3 处漂移

> 2026-12-15 傍晚复核：这三处已有部分落点（Loan 已实现、Context 部分实现、CLI/生成器/Supervisor 有落点）。标题保留，因为"设计稿的应用面没有照原样兑现"这件事本身没有变；下面各节同时写清已补与仍缺。

### 5.1 发布侧零拷贝 `Loan` 已实现，但形态从 `ctx.Loan` 变成 `Publisher::LoanSlot`

设计稿把 `Loan` 当作核心机制（§1 明确"只有 `Loan` 是写时预留"、§2.1 的 `Process` 全靠它、§4.2 的 Rust 三条类型保证有两条围绕它）。当时的实现只有拷贝式 `Publish`；**2026-12-15 傍晚已补上写时预留**：

- `channel.h::Publisher::LoanSlot/Commit/Discard`（以及带原因的 `LoanSlotEx`/`CommitEx`）实现"先占槽、直接写共享内存、提交后可见"；
- 未提交的槽位读者看不到；`Loan` 析构自动 Discard；重复 Commit 返回 `kStale`；Publisher 先死时只计 `leaked`，不碰已释放的 Ring；
- 读侧零拷贝仍是 `Subscriber::Borrow` + `Release`，且 `channel.h` 注明"**仅 `kQueue` 通道安全**"。

与设计稿的差异（不是签名细节，是形态）：

- 宿主是 `Publisher`，不是 `ctx`；`auto loan = ctx.Loan(...)` 仍无法编译（U-05 未完整关闭）；
- 槽位定长 = `payload_bytes`，没有消息头、没有变长段，实际写入长度不记录；
- 单写者、同一发布者同时只允许一笔未完成 Loan（第二笔 `kBusy`）；
- 没有独立的跨进程用例；持有 Loan 时被 `SIGKILL` 的半状态没有超时回收（与 `Publish` 路径相同的缺口）。

性能上也不是"总是更快"：固定开销约 60 ns。1 MB 比 `Publish` 快 **738×**，1 KB 反而慢 **6×**，盈亏平衡点在 1–64 KB（[26](26-loan.md)）。所以这是一次**能力补齐**，不是"设计稿的 API 可以照抄了"。

### 5.2 `Context` 只兑现了"部署绑定器"，设计稿的"上下文上帝对象"仍不存在

设计稿里有 28 处 `ctx.`/`cfg.` 调用点（`ctx.` 14 处、`cfg.` 14 处，分布在 §2/§5/§6/§7），全部以这两个类型为宿主。当时的实现里两个类型都不存在。傍晚新增的 `context.h` 补了一半：

- **补上的**：`Context::Build` 从 `deploy::GraphSpec` 推导唯一一份 `ChannelOptions`（`ChannelOptionsFrom`），在 Build 期完成图校验、类型哈希比对、按组件 ACL 取通道、建段/开段；失败一律返回空 + 错误串，不把问题推迟到第一次 `Publish`；
- **没补的**（2026-12-15 晚复核后只剩这些）：`ctx.Call()`、`keel::Config`（类型化端口，含 `cfg.Input<T>`/`Output<T>`）、消息头/时钟域、每组件独立 `ParamSet`；`Get<T>`/`Loan`/`ShouldAbort`/`ReportHealth`/`Counter`/`Gauge`/`Histogram` 已补齐（[27 §9.5](27-context.md)）；
- `Context` 的定位是**部署绑定器**（管道参数唯一来源 + 早失败），不是把 QoS/健康/指标/服务/时钟全部包进来的"上帝对象"（[27 §8](27-context.md)）。

后果：使用 `Context` 的应用不再需要把通道参数写两遍；**不用 `Context` 的代码（例如 `examples/robot_app.cc`）仍然有 `ChannelDef`/`ChannelSpec` 两份参数**，`deploy::Validate` 也仍然只校验文本图。设计稿承诺的"加载期校验类型兼容、QoS 契约、延迟预算"只兑现了类型兼容这一半，QoS 与延迟预算仍只校验纸面。

### 5.3 部署与工具面：YAML/cores 仍缺，但 CLI、生成器与 Supervisor 已有落点

设计稿的"同一份图，多种部署"（§2.3）、"降级链由 Supervisor 执行"（§2.3）、"14 条 CLI 命令"（§11）、"IDL 生成器"（§3.3）当时一条都没有。傍晚之后：

- **仍缺**：`config.h` 仍明确写「GraphSpec 没有核绑定字段……本格式因此不支持 `cores`」；没有 `profiles`/`executors`/`transport`/`memory.pool`/`watchdog` 这些 YAML 字段。`degradations` 已落地但**不是 YAML**：`config.h` 解析行式的 `degradation <触发源> { from / to / confirm_ms / action }` 块，`supervisor_config.h` 再校验并 `Build` 成 `Supervisor`（配置层无测试/目标引用）。`deploy::Validate` 只能校验"通道/组件/周期/池/环"这一层，进程-执行器-核-传输矩阵仍在校验之外。
- **已有落点**：`Supervisor` 实现了降级链的**机制**，配置层在 `supervisor_config.h`；`tools/keel_cli.cc` 提供了 `doctor`/`top`/`ls`/`gc`/`analyze`/`graph` 6 条命令（构建目标 `keel-cli`；`gc` 是新增的回收命令，不在设计稿 14 条里），覆盖设计稿 14 条里的 5 条；`tools/keel_gen.cc`（构建目标 `keel-gen`，见 [55](55-kidl.md)）+ `tests/kidl_test.sh` 覆盖了 `.kidl` → 类型/通道/图/生成物这条链路，`tools/gen_idl.cc` + `tests/gen_idl_test.sh` 是更早的极简 schema 生成器；`graph.h` 补上了依赖图与相位调度（设计稿没有）。

后果没有变：`SCHED_FIFO`/优先级/绑核/栈这些"确定性"承诺的落地参数，只能写死在 C++ 里（`ScheduleConfig{core, priority}`），无法随部署文件变化；"仿真单进程 / 实车多进程"切换仍需要改代码重编，而不是换一份部署文件。变化的是**排障面**：命令行与图导出已经可用，部署声明面仍然缺失。

---

## 6. 为什么会漂移（流程问题）

### 6.1 五个可指认的机制

1. **单向文档流**：02 写于实现之前，且被后续头文件当作规格引用（`channel.h` 第 3 行原文「设计目标见 docs/02-api.md」）。实现者读了它，但**没有任何流程要求把实现的最终签名回写**。文档只被读、不被改，漂移是必然结果而非意外。
2. **自底向上的实现顺序 vs 自顶向下的 API 叙事**：代码按"可独立测量的模块"推进（ring → shm → channel → executor → scheduler → e2e → deployment → ...），每个模块都能单测、都能写数字。02 是自顶向下的应用面（Context/Config/Qos/Status）。两条线在"上下文层"断裂：模块全都实现了，却没有一个模块负责把它们缝成 `Context`。于是"5 个模块都在"和"02 完全失效"同时为真。**傍晚的 `context.h` 补上了部署绑定器，但补的是"装配"这一层，不是设计稿的 `ctx` 应用面**——所以这条机制仍然成立。
3. **没有把文档示例纳入编译**：`examples/` 是 CMake 测试目标，`docs/` 里的代码块不是。`check_docs.py` 只校验围栏配平、相对链接、表格竖线——它**按设计就不检查代码与头文件一致**。所以 8 条一致、16 条差异、18 条未实现在 CI 里全是静默的。
4. **工程约束反向改写命名与语义，但没有决策记录**：`const char* + len` 变成 NUL 结尾（C ABI 生态惯性）、统一 `Status` 被拆成三套枚举（每层只想要自己那几个状态）、`Observe()` 变成 `Record(ns)`（单位进签名更省事）。每次都是局部合理的决定，加起来就是全局不一致；没有 ADR 文件承接这些决定，02 也没有"已废弃约定"一节。
5. **文档负债的利息**：02 被 03/04/07/14/15 反复引用为前置（"见 02 §x"）。引用越多，改它的成本越高，于是越晚改越不敢改——最终只能靠一次专项对齐（就是本次）来偿还。傍晚之后又补了 4 个头文件（`context`/`supervisor`/`cdr`/`graph`），本文已按 33 个头文件复核，但**下一轮仍应把 §19 并入正文**，否则同样的问题会再长出来。

### 6.2 一个直接诱因（推断，需当事人确认）

实现里出现了 02 稿完全没有的模块（`let.h`/`discovery.h`/`gateway.h`/`config.h`，以及快照后的 `qos.h`/`service.h`/`budget.h`/`fault.h`/`merger.h`），说明中后期实现是"按缺口补模块"而不是"按 02 补接口"。每个新模块都有自己的头注释规格（而且写得比 02 细），事实上形成了**头文件即规格**的双轨制。双轨制下 02 不是被违反，而是被绕过了——这比违反更难发现。

### 6.3 六条防漂移措施（按性价比排序）

1. **文档示例进编译**：把 02 的示例抽到 `examples/doc_*.cc` 并加进 CMake。示例编译不过，文档就是错的——这是唯一能自动发现签名漂移的低成本手段。
2. **头文件是唯一签名来源**：02 里不再手抄签名，改为"接口清单 + 指向头文件行号"，或由头文件注释生成 API 附录。手抄必然二次漂移（本次逐字抄写已经能感到这个成本）。
3. **每个"未实现"条目有编号**：本文 U-01..U-20（U-05/U-15 已关闭；U-11/U-13 的能力已兑现、只剩接口名与目标，见 §1 注）应映射到 issue/backlog 编号，02 只引用编号。否则"未实现"会变成永久状态，没人负责。
4. **`check_docs.py` 增加机械规则**：代码块里出现的 `#include "keel/x.h"` 必须真实存在；表格里出现的 `include/keel/x.h` 路径必须存在；`§` 引用必须能解析到目标小节标题。这三条都能静态查，成本极低。
5. **改签名的 PR 必须同时改 02**：写进 review checklist（`docs/09-code-quality.md` 已有 API 规则章节，适合挂这里）。规则要具体到"动了 `include/keel/` 的公开声明就必须在同一个 PR 里更新 02/25"。
6. **每季度一次对齐**：本文就是第 0 次。对齐的产出不是"改文字"，而是"改分类"——一致/有差异/未实现三条计数应当随季度收敛，否则说明措施 1-5 没生效。

---

## 7. 复核方式

```bash
# 文档结构自检（围栏、相对链接、表格）
python tools/check_docs.py docs     # 本仓库当前在 docs/ 子树通过（0 issue）
python tools/check_docs.py .        # 全树运行会被第三方构建产物拖挂，见下

# 抽查：已兑现的应用面类型（2026-12-15 傍晚复核：前两条有命中）
grep -rn "class Context" include/keel/          # context.h
grep -rn "class Loan" include/keel/             # channel.h（Publisher 内嵌）
grep -rn "class Status\|struct Status\|class Config\|struct Header" include/keel/ || echo "no Status/Config/Header"

# 抽查：确认未实现的宏与注册点
grep -rn "KEEL_REGISTER_COMPONENT\|KEEL_REGISTER_SERVICE\|SimClock" include/ src/ || echo "none"

# 抽查：确认 CLI 目标
grep -n "add_executable" CMakeLists.txt        # keel-cli / keel-gen / keel_bench + 测试目标
```

抽查结论（2026-12-15 傍晚，33 个头文件）：`Context`（`context.h`）、`Loan`（`channel.h`）、`Supervisor`（`supervisor.h`）、CDR（`cdr.h`）、`graph`（`graph.h`）已有匹配。`Status`/`Config`（作为组件配置句柄）/`Header`/`SimClock` 仍无匹配——设计稿的**声明式应用面**仍未兑现。`Qos` 是数据模型而不是 `Qos::Sensor()` 预设工厂。`CMakeLists.txt` 的 `add_executable` 里有 `keel-cli`（6 条命令）与 `keel_bench`，**没有**名为 `keel` 的 CLI，也没有 `keel-gen` 目标（生成器本体在 `tools/keel_gen.cc`，`.kidl` 已被解析，见 §2.3 的 U-13）。

> **2026-12-16 补正**：上面这条"没有 `keel-gen` 目标"已经过期——`CMakeLists.txt` 现在有 `add_executable(keel-gen tools/keel_gen.cc)`，并把 `tests/kidl_test.sh` 注册成 ctest 用例 `kidl`。其余结论（没有名为 `keel` 的 CLI、`Status`/`Config`/`Header`/`SimClock` 仍缺）不变。生成器本身的边界见 [55](55-kidl.md)。

关于全树运行：`python tools/check_docs.py .` 在 2026-12-15 报 95 条 issue，**全部**位于 `build/gexp/vizpkg/node_modules/` 下的 npm 包 README/CHANGELOG（第三方文本，含大量失效相对链接与一个 5 条围栏的 README），`docs/` 子树 0 条。该目录是构建产物、不属于文档交付范围，本次未删除；若 CI 要用全树模式，应在 `check_docs.py` 里排除 `build/`（属工具改动，不在本次允许范围内）。
