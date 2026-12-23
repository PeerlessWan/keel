# 79 · API 审计：`docs/02-api.md` 逐条对账

> 审计类型：**只读**对账（未改任何 `.h`/`.cc`/`.sh`/`.json`/其它 `.md`）。
> 快照：2026-12-17 16:37（本地工作区 `D:\workspace\keel`）+ 远端 x86 复核机（`/tmp/keel-audapi`，g++ 13.3.0 / cmake 3.28.3）。
> 对照物：`docs/02-api.md`（1980 行）、`docs/25-api-drift.md`（234 行）、`include/keel/` 全部 66 个 `.h`。
> 结论先行：**42 条契约里 33 条文档与代码相符、5 条表述不足、4 条已不成立/过期**；`docs/02` 的 U 类账本（§14）是目前最可信的一节，但文档的统计口径、§3–§5 的签名/结构体块、§12 的 C ABI 清单已过期，且文档内部有 7 处互相打架。**`docs/02` 不能再原样当"设计基线"**，只能当"契约台账 + 历史对照"用（详见 §8）。

---

## 0. 口径、快照与一处必须先说的基线异常

### 0.1 审计口径

- **42 条 = 8 C + 14 M + 20 U**：`C-01..C-08`（§1/§13 的取向与一致性）、`M-01..M-14`（§0.3 的"有差异"索引）、`U-01..U-20`（§14 的未实现清单）。任务口径里的"42 条 U-nn"实际是"42 条契约，其中 U 类只有 **20** 条"（`Select-String -Path docs/02-api.md -Pattern 'U-\d+'` 去重后为 U-01..U-20）。
- 判定词表（本报告统一使用）：
  - **一致**：文档陈述的接口名、签名、语义与代码逐项对得上。
  - **形态不同**：能力在，但名字/签名/宿主/类型不同（02 自己用 ⚠ 标）。
  - **未实现**：设计稿的接口名与能力都不存在。
  - **文档过期**：代码已经前进，文档文字不再成立（无论代码更好还是更差）。
- 若一条同时满足两个词，取对读者最有害的那个（例：U-10 既"未实现"又"文档说完全没有接口"→ 取"未实现"，在证据里点明表述不实）。

### 0.2 快照与规模

| 项 | 值 | 证据 |
|---|---|---|
| 公开头文件 | **63**（`include/keel` 下共 **66** 个 `.h`，去掉 `detail/`、`test/`、`*_impl.h`） | `bash scripts/check_headers.sh` → `OK: 63 个公开头文件全部自包含可编译（g++）` |
| 顶层 `.h` | **48**（文档说 47） | `(Get-ChildItem include/keel -Filter *.h).Count` |
| 02 从未提到的公开头 | **21** | `cli_ops.h, clock_health.h, dso.h, e2e_auth.h, executor_plan.h, gateway_cdr.h, graph_bin.h, log_ring.h, phase.h, pool.h, pal/process.h, net/*.h (9 个), rec_rotate.h` |
| ctest 已注册用例 | **92**（文档/任务口径说 80） | `ctest --test-dir build/linux -N` → `Total Tests: 92` |
| `keel_add_test` 调用 | **90** | `Select-String CMakeLists.txt -Pattern 'keel_add_test\('`；另有 2 条直接 `add_test` |
| 公开可执行目标 | `keel_front`（`tools/keel.cc`）、`keel-cli`、`keel-run`、`keel-rec`、`keel-gen`、`keel-monitor`、`keel-ros-bridge`、`keel-someip`、`pipeline_ipc`、`keel_bench` | `CMakeLists.txt:534,566,571,584,588,592,599,616,797,803` |

### 0.3 基线异常：当前树在 x86 复核机上**构建失败**（与"80/80 全绿"不符）

这是本次审计发现的第一件事，不属于文档漂移，但会污染所有"基线"结论，必须先列：

```
bash scripts/build_linux.sh
  [39%] Building CXX object CMakeFiles/gap_f_test.dir/tests/gap_f_test.cc.o
  tests/gap_f_test.cc:134:26: error: ignoring return value of 'ssize_t write(int, const void*, size_t)'
      declared with attribute 'warn_unused_result' [-Werror=unused-result]
    134 |   (void)::write(fds[1], response.data(), response.size());
  cc1plus: all warnings being treated as errors
  [FAIL] 编译失败
```

- 失败点：`tests/gap_f_test.cc:134`（mtime 2026-12-17 14:49；`CMakeLists.txt` 16:21 仍在被并行修改，见 §0.4 的并发提示）。
- 连带结果：`ctest` → `38% tests passed, 57 tests failed out of 92`（57 条里绝大多数是 "Not Run"，因为构建在 39% 中断，后半数目标没生成，而非 57 条真失败）。
- 复现命令（两条）：
  ```
  powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audapi -Push -Fresh
  powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audapi -InRepo -Command "bash scripts/build_linux.sh"
  ```
- 归因提示：错误是 `-Werror=unused-result` 对 `(void)::write(...)` 不生效（glibc 的 `warn_unused_result` 不接受 void 转换），与 g++ 版本相关（复核机 g++ 13.3.0）。**不能排除**是并行工作的另一个 agent 刚改过测试/构建选项；但以本快照的树 + 本机编译器，"80/80 全绿"**不可复现**。

### 0.4 并发提示（影响所有结论的时效）

工作区正在被并行修改：`CMakeLists.txt` 16:21、`channel.h` 16:20、`budget.h`/`deployment.h`/`discovery.h` 16:18、`yaml.h`/`runtime.h`/`context.h` 14:54。本报告的**行号以 16:37 的文件内容为准**；若后续改动落在同一区域，行号会漂移，但结论所依赖的"符号存在性"不受影响（每条都附了可复现的 grep/读取命令）。

---

## 1. 总表：`U-01..U-20` 逐条对账

> 判定列：一致 / 形态不同 / 未实现 / 文档过期。"文档准确度"写在"代码实际"列里。

| U-nn | 文档说（`02` §14 行号） | 代码实际 | 判定 | 证据 |
|---|---|---|---|---|
| U-01 | `#include <keel/keel.h>` 总头；`02:1821` 标 ❌ | 无总头；按模块 include | 未实现（文档正确） | `Test-Path include/keel/keel.h` → `False`；公开头 63 个 |
| U-02 | `KEEL_REGISTER_COMPONENT(ObstacleFusion)`；`02:1822` 标 ⚠「`config_api.h` 的宏包一层 `keel_runtime_register`，一个插件一个组件，gap_a 不覆盖宏本身」 | 宏存在，但是**两参** `(registered_name, factory)`，不是设计稿的一参 | 形态不同（描述准确） | `include/keel/config_api.h:34`；`include/keel/runtime.h:295,297`；`Select-String tests/*.cc -Pattern KEEL_REGISTER_COMPONENT` → 0 命中 |
| U-03 | `Qos::Sensor()/Derived()/Control()/TransientLocal()`；`02:1823` 标 ⚠「四个预设在 `qos.h`；`ChannelSpec::has_qos` 经 `ToChannelParams` 装配；reliable 得到 `kQueue`」 | 四个静态工厂都存在；`has_qos`/`qos` 字段存在；`Context` 装配时调用 `ToChannelParams` | 形态不同（描述准确） | `include/keel/qos.h:61,68,76,83`；`deployment.h:454-455`；`context.h:597-598` |
| U-04 | `Status`/`Result<T>`/`keel::Ok()`/`Status::Skip()`/`ResourceExhausted()`/`Aborted()`/`NotFound()`；`02:1824` 标 ⚠「新 API 用 `status.h` 的 `Status`/`Result<T>`」 | `status.h` 有 5 值枚举 `kOk/kInvalid/kTimeout/kTypeMismatch/kRejected` + `Result<T>{status,value,ok(),Ok(),Fail()}`；**没有**设计稿的 4 个工厂、没有自由函数 `Ok()`、没有错误文本/message | 形态不同（描述**不足**：读者会以为工厂被等价替换了） | `include/keel/status.h:13,16-23` |
| U-05 | `ctx.Get/Loan/ShouldAbort/Call/ReportHealth/Counter/Histogram/Gauge`；`02:1844` 标 ⚠「接口名已全部落地，只剩 `keel::Config` 容器」 | `ComponentContext` 全部具备（`Get<T>`=`BorrowFrame`、`Loan`=`ChannelLoan`、`Call`、`ReportHealth`、`Counter`、`Gauge`、`Histogram`、`ShouldAbort`、`Params`、`NowNs`、`ComponentName`、`LastError`、`AccessErrors`）；无 `class Config` | 形态不同（描述准确） | `context.h:873,884,890,924,934,937,940,944`；`Select-String include/keel/*.h -Pattern '^\s*(class|struct) Config\b'` → 只有 `let.h:167` 等模块内 `Config` |
| U-06 | `Header`/`Header::Inherit`/`t_acquire`/`Clock`/`SimClock`/`clock_id`/`Millis`；`02:1825` 标 ⚠「可选 24 B 消息头（默认关）、`SimClock`、`Millis`，没有 `Inherit`」 | 24 B `MessageHeader{t_capture_ns,clock_id,payload_len,seq}`（`static_assert` 钉死 24）；`ChannelOptions::header=false` 默认关；`SimClock` 在 `let.h`；`Millis` 在 `config_api.h`；无 `Inherit`；无 `t_acquire`（只有 `t_capture`） | 形态不同（基本准确；类型名是 `detail::MessageHeader`，不是 `keel::Header`） | `channel.h:182,184,190,141`；`let.h:66`；`config_api.h:15`；`Select-String include -Pattern Inherit` → 仅 `scheduler.h:397` 的无关词 |
| U-07 | `keel::Config&` 上的 `Input<T>()`/`Output<T>()`/`Param()`/`DeclareLatencyBudget()`；`02:1826` 标 ⚠「`config_api.h`：`Input<T>`/`Output<T>`/`Param`/`DeclareLatencyBudget`；文本解析器仍叫 `keel::config`」 | 全部是**自由别名/函数**：`Input<T>=ports::InputPort<T>`、`Output<T>=ports::OutputPort<T>`、`Param=ParamSet`、`DeclareLatencyBudget(ns)`；没有 `Config` 类 | 形态不同（描述准确） | `config_api.h:18,21,23,29` |
| U-08 | `.Range(0.5,10.0)`/`.ReadOnly()`/`.Required()`/`.Describe()`/`.HotReload()`；`02:1827` 标 ⚠「`ParamAttr` 有范围、只读、必填、描述，没有 `HotReload` 和枚举」 | `ParamAttr{min_value,max_value,read_only,required,description}` + 三参 `Declare` + `RequiredSatisfied()`；无 `HotReload`、无枚举类型 | 形态不同（描述准确） | `param.h:76-82,93,111`；`Select-String include -Pattern HotReload` → 0 |
| U-09 | 跨节点参数两阶段提交；`02:1828` 标 ⚠「同机 `CommitParams`（`param_2pc.h`）：校验不过或超时则都不提交，没有多机共识」 | `CommitParams(sets,key,value,deadline,now,clock)`；另有**文档未提**的 `CommitParamsRemote(clients,key,value,...)`（经 `ServiceClient::Call` 跨进程准备/提交/中止） | 形态不同（描述**不完整**：漏了跨进程变体） | `param_2pc.h:37,75-101,157-158` |
| U-10 | `ctx.ReportHealth(Health::Degraded("..."))`/`cfg.SubscribeHealth()`；`02:1829` 标 ❌「`Watchdog` 只按心跳超时推断状态」；`02:1813,1817,1847` 称"**完全没有接口**" | `ReportHealth()` **存在但无参**，实现就是 `Watchdog::Beat`；无 `Health::Degraded(...)`、无原因字符串、无 `SubscribeHealth`；`health.h` 仍只有心跳超时状态机 | 未实现（**文档表述不实**：名字存在，且与 §14.1 冲突） | `context.h:924,1631`；`context.h:54-55` 注释原文"`ctx.ReportHealth()` 就是 `Watchdog::Beat`"；`Select-String include -Pattern SubscribeHealth` → 0；`health.h:117` |
| U-11 | `Gauge`（`ctx.Gauge(name).Set(n)`）；`02:1830` 标 ⚠「能力已兑现，宿主是 `ComponentContext`」 | `metrics.h::Gauge{Set/Add/value}` + `Registry::Gauge` + `ComponentContext::Gauge`（自动加 `"<组件名>."` 前缀）；`ToJson()` 仅在有 Gauge 时输出 `"gauges"` | 形态不同（描述准确） | `metrics.h:427,468`；`context.h:937` |
| U-12 | 录制 `.channels`/`.compression=Zstd`/`.max_size_mb`/`.rotate`/`.mcap`；`02:1831` 标 ⚠「有 `max_bytes`（拒绝而非轮转），无通道选择、无压缩」 | `Recorder::Options{path,fsync_per_record,max_bytes}`；`Append` 由调用方选通道；无压缩、无 `.mcap`；核心 `Recorder` 不轮转（`RecRotate` 只给独立录制进程用） | 形态不同（描述准确） | `recorder.h:211-216,274`；`rec_rotate.h:8-18`（注释：核心 `Recorder` 不调用这里） |
| U-13 | `.kidl` 语法/`keel-gen`/`--check-compat`；`02:1832` 标 ⚠「`--check-compat` 只允许尾部追加，`--reflect` 写出字段偏移…没有 Rust 生成」 | 两个开关**都实现了**：`--check-compat <旧 manifest>`、`--reflect`；`layout_compat.h::AppendOnlyCompatible`；无 Rust 生成 | 形态不同（描述准确；但 `02:1072` 同文说"缺的是 `--check-compat`"，自相矛盾） | `tools/keel_gen.cc:2030-2031,2091,2093`；`layout_compat.h:29`；`bindings/rust/src/lib.rs` 无生成器 |
| U-14 | `.kgraph.yaml`/`.kdep.yaml`/`profiles`/`executors`/`cores`/`transport`/`memory.pool`/`watchdog`；`02:1833` 标 ⚠「`transport: shm\|udp` 与 `watchdog` 已进图；quic 未构建时报错；`memory.pool.chunk_sizes` 仍拒绝」 | `yaml.h` 解析 `executors`/`profiles`/`degradations`/`watchdog`/`transport{kind,bind,peer}`；`TransportKind{kShm,kUdp,kQuic,kRdma}`；`memory` 只接受 `memory_bytes`/`cores`，无 `chunk_sizes` | 形态不同（描述准确；但 `02:917` 同文说"仍然没有 transport/watchdog，字段不存在"，自相矛盾） | `yaml.h:1591,1597,1599,1601,1603,2315,2490-2512,2522-2533`；`deployment.h:789-801` |
| U-15 | `degradations` 降级链与 `set_param`/`switch_input`/`activate`；`02:1845` 标 ⚠「机制、YAML 与三条内置动作都在」 | `supervisor_actions.h` 注册三条内置动作（含 `name:` 变体）；`supervisor_config.h` 提供 `Validate`/`Build`；行式文本与 YAML 都落到 `config::DegradationSpec` | 形态不同（描述准确） | `supervisor_actions.h:33,57,66`；`config.h:137`（`DegradationSpec`）；`yaml.h:1599`（`degradations:`） |
| U-16 | `cfg.DeclareLatencyBudget()` 与全局预算可行性校验；`02:1834` 标 ⚠「`ScheduleConfig::budget_ns` 只做单步超期计数」 | `DeclareLatencyBudget(ns)` 存在，但返回的 `LatencyBudget` **全库无任何消费者**（grep 仅 `config_api.h` 两行）；`ScheduleConfig::budget_ns` 只计 overrun；无全局可行性推导 | 形态不同（描述**不足**：没说是空壳） | `config_api.h:25,29`；`Select-String include -Recurse -Pattern LatencyBudget` → 仅 2 处；`scheduler.h:211` |
| U-17 | `keel::Service<Req,Rep>`/`KEEL_REGISTER_SERVICE`/`ctx.Call(req,&rep,timeout)`；`02:1835` 标 ⚠ | `ctx.Call(service, request, request_bytes, response, response_capacity, timeout_ns)`；`service.h` 的 `ServiceClient::Call`/`CallEx`；无模板、无注册宏 | 形态不同（描述准确） | `context.h:873`；`service.h:404,790`；`Select-String include -Pattern 'class Service<\|KEEL_REGISTER_SERVICE'` → 0 |
| U-18 | Rust 绑定（`use keel::{...}`、`keel::register!`）；`02:1836` 标 ⚠「`bindings/rust` 只包 C ABI，不生成 IDL，也没有 `register!`」 | `bindings/rust` 是名为 `keel` 的 crate，`extern "C"` 手写 `keel_publisher_create/keel_publish/keel_subscriber_open/...`，无 `register!` | 形态不同（描述准确） | `bindings/rust/Cargo.toml`（`description = "C ABI bindings… No IDL generator."`）；`bindings/rust/src/lib.rs:7-32` |
| U-19 | `keel` CLI 14 条命令 + `--output json`；`02:1837` 标 ⚠「`tools/keel.cc` 提供 validate/list/echo/hz/latency/param/health/trace/rec（9 条）… run 仍是 keel-run，analyze 仍是 keel-cli」 | `tools/keel.cc` 现在有 **15 条**分发：list/run/graph/analyze/bench/gen/validate/echo/latency/hz/param/health/trace/replay/rec（设计稿 14 条齐全 + `gen`）；目标名是 `keel_front`；`--output/--json` 仍无 | 文档过期（代码已覆盖设计稿 14 条，文档只列 9 条） | `tools/keel.cc:55,59-63,64,78,87,95,115,119,135`；`CMakeLists.txt:592`（`add_executable(keel_front tools/keel.cc)`）；`Select-String tools/keel.cc -Pattern 'json\|--output'` → 0 |
| U-20 | `keel::Millis(15)`；`02:1838` 标 ⚠「`config_api.h` 的 `keel::Millis` 做纳秒换算」 | `constexpr uint64_t Millis(uint64_t ms)` 存在 | 形态不同（描述准确） | `config_api.h:15` |

**U 类小计**：形态不同 **17**、未实现 **2**（U-01、U-10）、文档过期 **1**（U-19）、一致 **0**。
其中"文档描述完全准确"15 条；"描述不足/不完整"4 条（U-04、U-09、U-16、U-19）；"表述不实"1 条（U-10）。

---

## 2. 契约漂移：C-01..C-08、M-01..M-14、U-05/U-15

> 这 22 条是 42 条账本的另一半。判定针对"文档对代码的陈述是否仍成立"。

| 编号 | 文档说（位置） | 代码实际 | 判定 | 证据 |
|---|---|---|---|---|
| C-01 不抛异常 | `02:94`「不抛异常做到了」；`25:40`「唯一 `try/catch` 在 `scheduler.h`，不跨越 API 边界」 | **公开头文件里有 throw**：`fault::Preset()` 对未知 preset **故意**抛 `std::invalid_argument`（头注释还解释了为什么抛），`detail::BadPreset/ParseNumber/ParseBit/PercentSpec` 全是抛点 | **文档过期（契约已破）** | `fault.h:207,212-255,305-306`；`Select-String include -Recurse -Pattern '\bthrow\b'` 命中数十处（仅 `fault.h`） |
| C-02 C++17 无第三方 | `02:99`；`25:41` | `add_library(keel INTERFACE)` + `target_compile_features(... cxx_std_17)`；头文件只含标准库 | 一致 | `CMakeLists.txt:117-120` |
| C-03 布局即线上格式 | `02:99`；`25:42` | `idl.h` 类型即字节布局；通道按 `payload_bytes` 整槽搬运；录制落原始字节 | 一致 | `idl.h:214-311`；`recorder.h:116` |
| C-04 读侧零拷贝 | `02:96,443-455`；`25:43` | `Subscriber::Borrow/Release` + `dp::Ring::BorrowNext/ReleaseBorrow` | 一致 | `channel.h:1256,1269`；`dp/ring.h:410,414` |
| C-05 无数据不是错误 | `02:104,1790`；`25:44` | `dp::ReadStatus::kEmpty`（C ABI 用 `KEEL_ERROR_EMPTY`） | 一致 | `dp/ring.h:46-57`；`capi.h:69` |
| C-06 加载期校验拒绝启动 | `02:250-255`；`25:45` | `deploy::Validate`→`Diagnostic`→`HasError`；`keel` CLI `validate` 同套 | 一致 | `deployment.h:838,1061`；`tools/keel.cc:64` |
| C-07 参数整体提交 | `02:1162`；`25:46` | `Transaction::Commit` 先整批校验再原子切 slab | 一致 | `param.h:139-198,382-432` |
| C-08 ABI 版本 | `02:1622`；`25:47` | `KEEL_ABI_VERSION 1u` + `keel_abi_version(void)` | 一致 | `capi.h:51,124` |
| M-01 生命周期 | `02:592`；`25:53` | 只有 `virtual bool Step()`；无 Configure/Activate/Finalize | 一致（文档所述属实） | `executor.h:120-133` |
| M-02 端口绑定 | `02:228`；`25:54` | `Publisher::Create(ChannelOptions)`/`Subscriber::Open(opts,error)`，手工给参数 | 一致 | `channel.h:549,1058` |
| M-03 消息边界 | `02:432-441`；`25:55` | 定长槽；`payload_bytes` 是唯一长度；短帧尾部残留 | 一致（新增：`header=true` 时 24 B 头带 `payload_len`，是可选缓解，不改变默认语义） | `channel.h:138-190` |
| M-04 发布侧零拷贝 | `02:457-480`；`25:56` | `LoanSlot/LoanSlotEx/Commit/CommitEx/Discard`；定长槽；单写者；一笔未完成 loan（第二笔 `kBusy`） | 一致 | `channel.h:743,760,808,810,858`；`dp/ring.h:71-84` |
| M-05 错误类型 | `02:1786-1801`；`25:57`「三套互不相干的枚举」 | 现在是**四套以上**：`dp::ReadStatus`/`dp::PublishStatus`/`deploy::Diagnostic::Level`/`ContextCallResult::Status`/`keel::Status` | 文档过期（数量口径已变，结论方向仍对） | `context.h:683`；`status.h:13` |
| M-06 参数 API | `02:1166`；`25:58` | `ParamSet` + `Transaction` + `Snapshot`，值类型只有 `double`（另加 `ParamAttr`） | 一致 | `param.h:61,76,139,199` |
| M-07 健康 API | `02:1242`；`25:59` | `Watchdog(names,timeout,fatal_after,now)` + `Beat/Check/SetCallback`；`HealthState{kOk,kDegraded,kFatal}` | 一致 | `health.h:67,83,117,129` |
| M-08 指标 API | `02:1302`；`25:60` | `Counter::Add`、`Histogram::Record(ns)`、`Registry::{Counter,Histogram,Gauge}` | 一致（Gauge 已补，见 U-11） | `metrics.h:427,468` |
| M-09 录制 API | `02:1346`；`25:61` | `Recorder::Create` 返回 `unique_ptr`，`Options{path,fsync_per_record,max_bytes}` | 一致 | `recorder.h:209-216` |
| M-10 IDL 写法 | `02:984-1044`；`25:62` | 手写 `struct` + `KEEL_FIELD` + `MakeTypeDesc/Validate/SameLayout` | 一致 | `idl.h:214-311,529` |
| M-11 部署描述 | `02:917`；`25:63`「`transport`/`memory.pool.chunk_sizes`/`watchdog` 仍无字段」 | `transport` 与 `watchdog` **已有字段并已解析**；只 `memory.pool.chunk_sizes` 仍无 | **文档过期（硬错误）** | `deployment.h:789-801`；`yaml.h:1601,1603,2490-2533` |
| M-12 执行器形态 | `02:917`；`25:64` | `ExecutorSpec{name,type,cores,policy,priority,stack_kb,nice,deadline_runtime_ns,deadline_period_ns}` + `ToScheduleConfig` | 一致 | `deployment.h:733-757`；`executor_plan.h:167,201` |
| M-13 C ABI 面 | `02:1780`；`25:65` 只列 publisher/subscriber/stats/channel_options + scheduler/watchdog/metrics + paramset | 另有 **loan**（`keel_loan`/`keel_publisher_loan`/`keel_loan_commit/discard/destroy`）、**CDR**（`keel_cdr_*`）、**supervisor**（`keel_supervisor_*`）、**gauge**（`keel_gauge_*`） | 文档过期（清单缺 4 组） | `capi.h:223,236,242,246,251,299-386`；`capi_runtime.h:229-358,378-405` |
| M-14 回放语义 | `02:1407`；`25:66` | `Player::{Open,Next,SeekTime,SetChannelFilter}`；有时间戳重基/倍速，无时钟注入 | 一致 | `recorder.h:438-762` |
| U-05 运行期上下文 | `02:1844`「接口名已全部落地，只剩 `keel::Config` 容器」 | `ComponentContext` 13 项能力俱全；`ports.h` 提供 `InputPort<T>`/`OutputPort<T>`；无 `Config` 类 | 一致（描述准确） | `context.h:873-963`；`ports.h:202-234`；§1 U-05 行 |
| U-15 降级链 | `02:1845`「机制、YAML 与三条内置动作都在」 | 机制 + 配置层 + 三条内置动作都在 | 一致（描述准确） | `supervisor_actions.h:33,57,66`；§1 U-15 行 |

**C/M 小计**：成立 **18**、部分/表述不足 **1**（M-05）、过期/不成立 **3**（C-01、M-11、M-13）。

---

## 3. 结构体字段漂移

### 3.1 总览

| 结构体 | 文档位置 | 文档字段数 | 代码字段数 | 结论 | 证据 |
|---|---|---|---|---|---|
| `deploy::ChannelSpec` | `02:859-870` | 9 | **14** | 已写的 9 个**名字/类型/顺序/默认值全对**；缺 5 个后加字段 | `deployment.h:382-456` |
| `deploy::ComponentSpec` | `02:872-888` | 13 | 13 | **逐字段一致**（含顺序与默认值 `10.0/1000.0/0.0`） | `deployment.h:459-496` |
| `deploy::GraphSpec` | `02:890-902` | 7 | **11** | 已写的 7 个一致；缺 `watchdog`/`transport`/`udp_bind`/`udp_peer` | `deployment.h:760-802` |
| `deploy::ServiceSpec` | `02:915` 只给去向 | — | 11 | 文档不给字段表（转 56/65），但 `method_id`/`event_id`（SOME-IP）在 02 全篇未提 | `deployment.h:550-567` |
| `deploy::ExecutorSpec` | `02:917` 散文列字段 | 9（散文） | 9 | **一致**（`name,type,cores,policy,priority,stack_kb,nice,deadline_*`） | `deployment.h:733-757` |
| `deploy::Diagnostic` | `02:904-910` | 3 | 3 | 一致 | `deployment.h:805-811` |
| `keel::ChannelOptions` | `02:286-293` | 6 | **19** | 已写的 6 个一致；缺 13 个认证/完整性/头/毒化字段 | `channel.h:96-168` |
| `keel::scheduler::ScheduleConfig` | `02:626-632` | 5 | **14** | 已写的 5 个中 `priority` 位置不同（代码里 `policy` 在它前面）；缺 9 个 | `scheduler.h:203-235` |
| `keel::Recorder::Options` | `02:1323-1327` | 3 | 3 | 一致 | `recorder.h:211-216` |
| `keel::Player::Config` | `02:1355-1359` | 3 | 3 | 一致 | `recorder.h:441-447` |
| `keel::ParamSet`（成员） | `02:1083-1117` | 8 | 8+ | 已写的全对；另有 `ParamAttr` 重载与 `RequiredSatisfied()` | `param.h:61-128` |
| `keel::discovery::ChannelInfo` | `02:1563-1572` | 8 | 8 | 一致（`int delivery` 仍是 `int`，注释 `0=latest,1=queue`） | `discovery.h:75-84` |
| `keel::e2e::Header` | `02:1456-1461` | 4 | 4 | 一致 | `e2e.h:72-79` |
| C ABI `keel_channel_options` | `02:1657-1665` | 7 | 7 | 一致 | `capi.h:97-106` |
| C ABI `keel_stats` | `02:1667-1671` | 3 | 3 | 一致 | `capi.h:113-117` |
| C ABI `keel_scheduler_stats` | `02:1711-1718` | 6 | 6 | 一致 | `capi_runtime.h:78-86` |

### 3.2 `ChannelSpec` 缺的 5 个字段（`deployment.h:444-455`）

| 字段 | 类型 | 默认值 | 语义（头注释） | 02 是否提 |
|---|---|---|---|---|
| `lease_timeout_ns` | `uint64_t` | `0`（= `ChannelOptions` 默认 200 ms） | 读者租约 | 否 |
| `poison_after` | `uint32_t` | `0`（不锁存） | 连续损坏 N 次后毒化 | 否 |
| `header` | `bool` | `false` | 24 B 槽内消息头 | 否（§3.1 只字未提部署层开关） |
| `has_qos` | `bool` | `false` | 按 `qos` 投影投递语义/深度 | 否（U-03 提了 `has_qos`，§5.3 结构体块没列） |
| `qos` | `Qos` | 默认构造 | QoS 契约 | 否 |

### 3.3 `GraphSpec` 缺的 4 个字段（`deployment.h:789-802`）

| 字段 | 类型 | 默认值 | 02 的说法 | 冲突点 |
|---|---|---|---|---|
| `watchdog` | 嵌套 `WatchdogSpec{enabled,timeout_ns,fatal_after}` | `{false,0,3}` | `02:917`「watchdog 仍然没有，字段不存在于结构体里」 | **直接矛盾** |
| `transport` | `enum class TransportKind{kShm,kUdp,kQuic,kRdma}` | `kShm` | 同上 | **直接矛盾** |
| `udp_bind` | `std::string` | `"127.0.0.1:0"` | 未提 | 遗漏 |
| `udp_peer` | `std::string` | 空 | 未提 | 遗漏 |

### 3.4 `ChannelOptions` 缺的 13 个字段（`channel.h:96-168`）

`auth`（`e2e::AuthMode`）、`auth_key`/`auth_key_size`、`auth_prev_key`/`auth_prev_key_size`、`auth_key_id`/`auth_key_id_value`、`auth_boot_epoch`、`poison_after`、`header`、`clock_id`、`now_ns`（采集时钟注入）、`integrity`（`keel::Integrity`）。
另有两个文档完全没提的相邻类型：`enum class RecoveryPolicy`（`channel.h:73`）与 `keel::Integrity`（`channel.h:91`）；`Publisher::Create` 第二参就是这个 `RecoveryPolicy`。

### 3.5 `ScheduleConfig` 缺的 9 个字段（`scheduler.h:203-235`）

`policy`（`SchedPolicy{kAuto,kOther,kFifo,kRr,kDeadline}`）、`nice`、`stack_kb`、`overrun_policy`（`{kCount,kReport,kAbort}`）、`abort_flag`、`on_overrun`、`overrun_user`、`deadline_runtime_ns`、`deadline_period_ns`。
**顺序漂移**：文档把 `priority` 紧跟在 `core` 后（`02:629-630`），代码在两者之间插了 `policy`（`scheduler.h:207`）。

---

## 4. 错误码漂移

### 4.1 `deployment.h`：文档 §5.4 的 27 行表 **零缺漏、零多余**

- 文档表 27 行（`02:946-974`）与代码里 `E_`/`W_` 的通道/图/线格式/认证类完全同集：
  `Select-String include/keel/deployment.h -Pattern '^[^/]*"(E_[A-Z0-9_]+|W_[A-Z0-9_]+)"'` → **62 个唯一码**，其中 27 个正是表里那 27 个。
- 服务类实际 **12 个 `E_SERVICE_*` + 2 个 `W_SERVICE_*` = 14**；执行器类实际 **18 个 `E_EXECUTOR_*` + 3 个 `W_EXECUTOR_*` = 21**。文档写"`E_SERVICE_*` 14 个 / `E_EXECUTOR_*` 21 个"（`02:942-943`）**前缀标签不准**，但总数 62 正确（27+14+21）。
- "其中 4 个是 Build 期才判的"正确：`E_EXECUTOR_CORE_OUT_OF_RANGE`、`E_EXECUTOR_DEADLINE_PERIOD_RANGE`、`W_EXECUTOR_FIFO_UNPRIVILEGED`、`W_EXECUTOR_DEADLINE_CORE_BW`（`deployment.h:136-143`）。

### 4.2 文档没覆盖的码（都在加载期/构建期）

| 来源 | 数量 | 例子 | 文档现状 |
|---|---|---|---|
| `context.h` 的 `E_CONTEXT_*`（`Context::Build` 期） | **17** | `E_CONTEXT_AUTH_KEY_MISSING`、`E_CONTEXT_MULTI_WRITER`、`E_CONTEXT_TYPE_MISMATCH`、`E_CONTEXT_UNKNOWN_CHANNEL`、`E_CONTEXT_SUBSCRIBER_OPEN`… | 02 §5.4 一个字都没提；而 §5.4 自称"加载期校验 ✅" |
| `service.h` 的调用状态 `CallStatus` | 7 值 | `kTimeout`/`kQueueFull`/`kTooSmall`/`kNotBound`/`kNotClient`/`kTypeMismatch`/`kVersionMismatch` | §13 只给了 `ctx.Call` 的 `kTimeout` 一例 |
| `capi.h` 的 `KEEL_ERROR_*` | **13 个负值** | 文档缺 `KEEL_ERROR_CORRUPT = -13`（`capi.h:83`） | §12.1 只列到 `-12` |

### 4.3 两处**语义**漂移

1. **`E_POOL_TOO_SMALL` 的公式是错的**（`02:959` 写"声明内存池 < `history × payload_bytes × subscribers`"）。实现按**真实段字节**核算：头页 + 每读者 **4 KiB 读者页**（`kReaderStride = kPageSize`）+ 槽位标记 + 载荷 + 认证开销 + 完整性 CRC 数组（`deployment.h:22-24,1135,1156,2772`；`dp/ring.h:140`）。按文档公式配池子会在启动时被拒——`history=1,payload=64,subscribers=4` 时文档公式算出 256 B，真实需求约 24 KiB（≈96 倍，主要来自 6 个读者页：4 应用 + 2 调试）。
2. **"15 个稳定 code" 出现两次**（`02:97`、`02:1801`），实际 62（不含 `E_CONTEXT_*` 的 17 个）。这是文档内部最容易被引用错的一个数。

---

## 5. 签名漂移

文档声称"签名**逐字**摘自头文件"（`02:9`），实际有 14 处对不上（均为 2026-12-15 之后的新增/改动）：

| 文档块 | 文档签名 | 代码签名 | 差异 | 证据 |
|---|---|---|---|---|
| §3.2 `Publisher::Create` | `Create(const ChannelOptions&)` | `Create(const ChannelOptions&, RecoveryPolicy = kReclaimDeadWriter, std::string* error = nullptr)` | 多 2 个默认参 | `channel.h:549-551` |
| §3.3 `Subscriber::Open` | `Open(const ChannelOptions&)` | `Open(opts, std::string* error = nullptr)`；另有 `OpenDebug(opts, error)`、`OpenSeat(opts, debug, error)` | 多默认参 + 2 个新工厂 | `channel.h:1058,1065,1078` |
| §3.3 `Read/ReadNext/ReadLatest` | `(void*, size_t, uint64_t* = nullptr)` | `(..., size_t* out_bytes = nullptr)` | 多第 4 参（返回实际长度，配合消息头） | `channel.h:1202,1222,1237` |
| §3.4 `PublishStatus` | 4 值 | **5 值**（+`kPoisoned`） | 枚举扩容 | `dp/ring.h:44` |
| §3.4 `ReadStatus` | 5 值 | **7 值**（+`kCorrupt`、`kPoisoned`） | 枚举扩容 | `dp/ring.h:46-68` |
| §3.4 `Ring` 构造 | `Ring(base,bytes,slot_count,slot_size,max_readers,bool init)` | 多 `bool integrity` 参（在 `init` 前） | 参数增加 | `dp/ring.h:285-288` |
| §3.4 `Ring::RequiredBytes` | 3 参 | 4 参（`integrity`） | 参数增加 | `dp/ring.h:292` |
| §3.4 `Ring` 方法集 | 15 个 | 另有 `corrupt_count/integrity/writer_pid/poisoned/MarkPoisoned/ClaimWriter/BeginLoan/CommitLoan/DiscardLoan/loan_open/AttachDebugReader`… | 只增未删 | `dp/ring.h:327-451` |
| §4.3 `ScheduleConfig` | 5 字段 | 14 字段 | 见 §3.5 | `scheduler.h:203-235` |
| §7.1 `ParamSet::Declare` | `Declare(key, value)` | 另有 `Declare(key, value, const ParamAttr&)` | 重载增加 | `param.h:89,93` |
| §3.9 `ClockMonitor` | `explicit ClockMonitor(Config cfg = {})` | `ClockMonitor()` + `explicit ClockMonitor(Config)` 两个重载 | 形态不同（等价可用） | `pal/clock.h:119-120` |
| §12.1 `keel_error` | 12 个负值 | **13**（+`KEEL_ERROR_CORRUPT`） | 枚举扩容（ABI 允许追加） | `capi.h:66-85` |
| §12.3 运行时面 | scheduler/watchdog/metrics 三组 | 另有 **supervisor**（10 函数）与 **gauge**（4 函数） | 整组缺失 | `capi_runtime.h:229-358,378-405` |
| §12.4 结论句 | 「`keel_loan`…❌」 | `keel_loan`/`keel_loan_commit`/`keel_publisher_loan` **已存在**；只有 `keel_ctx*`/`keel_loan_abort`/`keel_now_ns` 仍无 | 半句已过期 | `capi.h:223,236,242,251`；`Select-String include -Pattern keel_now_ns` → 0 |

> 未列出的块（§3.6 `Borrow/Release`、§6.1 `idl.h`、§8.1 `Watchdog`、§9.1/§9.2 `Recorder/Player`、§10.1 `e2e`、§11.1 `Gateway`、§11.2 `disc::Registry`、§12.2 数据面、§12.4 参数面）经**函数原型与结构体字段**逐行比对与头文件一致；§12.2 的语义条目（`keel_subscribe` 返回 `payload_bytes`、借用互斥等）本次只做注释核对，未逐条跑用例验证。

---

## 6. `docs/25-api-drift.md` 自洽性（它自己过期了吗）

**过期了，而且过期得比 02 更彻底**：它把自己定位为"2026-12-15 的逐项核对"（`25:3-4`），但正文的结论句仍以现在时陈述，且**没有标注哪些行已被后续工作推翻**。

| `25` 的断言 | 现在是否成立 | 证据 |
|---|---|---|
| 统计 8/16/18（`25:7,18-21`） | 与 02 §14 的"只剩 3 条完全没有接口"直接冲突；两篇文档给出两套口径 | `02:21` vs `02:1813,1817` |
| 快照"33 个头文件"（`25:6,230`） | 实际 63 个公开头 | `scripts/check_headers.sh` |
| U-02「无任何注册宏」（`25:75`） | 不成立：`KEEL_REGISTER_COMPONENT` 已存在 | `config_api.h:34` |
| U-03「预设工厂不存在」（`25:76`） | 不成立：四个预设都在 | `qos.h:61,68,76,83` |
| U-04「无 `Status`/`Result` 类型」（`25:77`） | 不成立：`status.h` 已有（形态不同） | `status.h:13,16` |
| U-06「无 `Clock`/`SimClock`/`clock_id`」（`25:78`） | 不成立：`SimClock`、`clock_id` 都有 | `let.h:66`；`channel.h:186` |
| U-08「`ParamSet` 只有 `Declare(key,double)`」（`25:80`） | 不成立：`ParamAttr` + 三参 `Declare` | `param.h:76,93` |
| U-13「仍缺 `--check-compat`、`--reflect`」（`25:85`） | 不成立：两个开关都实现了 | `tools/keel_gen.cc:2030-2031,2091,2093` |
| U-18「没有 Rust 绑定」（`25:89`） | 部分不成立：`bindings/rust` 是可构建 crate（仍无 `register!`） | `bindings/rust/Cargo.toml` |
| U-19「没有名为 `keel` 的 CLI…5/14 以不同名部分兑现」（`25:90`） | 半过期：`tools/keel.cc`（目标 `keel_front`）已有设计稿 14 条命令 + `gen`；但 `keel-cli` 自身仍是 6 条（doctor/top/ls/gc/analyze/graph） | `tools/keel.cc:55-135`；`CMakeLists.txt:592`；`tools/keel_cli.cc:6487-6502` |
| U-20「无 `Millis`」（`25:91`） | 不成立：`Millis` 在 `config_api.h` | `config_api.h:15` |
| C-01「唯一 `try/catch` 在 `scheduler.h`」（`25:40`） | 不成立：`fault.h` 公开 API 主动抛异常 | `fault.h:207,305` |
| M-11「`transport`/`watchdog` 仍无字段」（`25:63`） | 不成立：都进图了 | `deployment.h:789-801` |
| M-13 C ABI 清单（`25:65`） | 缺 loan/CDR/supervisor/gauge 四组 | `capi.h:223-386`；`capi_runtime.h:229-405` |
| §7「没有 `keel-gen` 目标」（`25:230`） | 已被 `25:232` 的 2026-12-16 补正，**这是全文唯一一处自纠** | `25:232`；`CMakeLists.txt:797` |
| §7「没有名为 `keel` 的 CLI」 | 仍成立（目标叫 `keel_front`） | `CMakeLists.txt:592` |

结论：`docs/25` **不能作为现状引用**。它的价值只剩两点：§3 的 10 处"设计稿内部矛盾"（S-01..S-10，这些是**历史文档**的矛盾，与今日代码无关），以及 §6 的 5 条流程原因分析（仍然有效）。其余逐条表格应标注"2026-12-15 历史快照"或直接归档。

---

## 7. 按严重性排序的缺口清单

> 性质标注：**【产品】** = 代码行为与承诺不符/不可用；**【文档】** = 只是文档过期或写错，代码本身没问题。

### P0（阻断基线，必须先处理）

1. **【产品/CI】当前树构建失败，92 条 ctest 只过 38%**。
   `tests/gap_f_test.cc:134` 的 `(void)::write(...)` 在 g++ 13.3.0 + `-Werror` 下报 `-Werror=unused-result`；构建在 39% 中断，`ctest` 报 `38% tests passed, 57 tests failed out of 92`。任何"80/80 全绿"的结论都不能再引用。
   复现：`scripts/remote.ps1 ... -Command "bash scripts/build_linux.sh"`。

2. **【文档】任务/仓库口径的两个数字都错了**：用例是 **92** 不是 80；公开头是 **63** 不是 44（`02:14` 的 47/44 同样过期）。

### P1（契约被破坏或文档自相矛盾，会误导架构决策）

3. **【产品】C-01「公开面不抛异常」已经被打破**，且是**有意**的：`fault::Preset()` 对未知 preset 名抛 `std::invalid_argument`（`fault.h:305`，头注释明说"不返回空表"）。这条要么在 02/25 里改成显式例外并写明"仅测试设施可抛"，要么让 `Preset` 返回 `Status`。目前 C-01 在 02 和 25 里都被标成"一致"。
4. **【文档】`docs/02` 内部有 7 处硬矛盾**，使"以 02 为准"无法执行：
   - `02:917`（"transport/watchdog 不存在"）vs `02:1833`（"已进图"）；
   - `02:670`（"没有 pool executor，SCHED_FIFO 不是配置项"）vs `02:917`（"executors/policy 已支持"）；
   - `02:1302`（`ctx.Gauge` ❌ U-11）vs `02:1830`（"能力已兑现"）；
   - `02:554`（"没有 SimClock"）vs `02:1825`（"有 SimClock"）；
   - `02:1072`（"缺 `--check-compat`"）vs `02:1832`（"已实现"）；
   - `02:21`（未实现 18）vs `02:1813/1817`（只剩 3 条无接口）。
5. **【文档】§5.4 的 `E_POOL_TOO_SMALL` 公式会让人配小池子**（见 §4.3），且 **17 个 `E_CONTEXT_*` 加载期码完全没登记**——而 §5.4 的标题恰恰是"加载期校验 ✅"。

### P2（产品可用性缺陷，但不阻断）

6. **【产品】`DeclareLatencyBudget()` 是空壳**：`config_api.h:29` 返回 `LatencyBudget{ns}`，全库零消费者。应用声明了预算却没有任何校验/装配效果，且没有任何诊断提示（U-16 文档只说"`budget_ns` 只做单步超期计数"，没说是空壳）。
7. **【产品】`E_CONTEXT_*` 的 17 个码没有文档入口**：排障时只能读 `context.h` 头注释。
8. **【文档】21 个公开头文件在 02 中从未出现**（含 `executor_plan.h`——M-12 的关键映射文件），`§0.1 文件索引` 只登记 24 项。

### P3（纯文档过期，修文档即可）

9. **【文档】§3/§4.3 的 4 个签名块落后头文件**：`ChannelOptions`（6→19 字段）、`ScheduleConfig`（5→14 字段）、`Publisher::Create`/`Subscriber::Open/Read`（参数增加）、`dp::Ring` 的枚举与构造（扩容）。
10. **【文档】§5.3 的 `ChannelSpec`/`GraphSpec` 块缺 9 个字段**；`ServiceSpec` 的 `method_id/event_id` 未在 02 出现。
11. **【文档】§12 C ABI 清单缺 4 组**（loan/CDR/supervisor/gauge），`keel_error` 少一个 `-13`，§12.4 结尾的"`keel_loan` ❌"已过期。
12. **【文档】§13 与 §1 的"15 个稳定 code"**（两处）应改为 62（或"62 + 17 个 `E_CONTEXT_*`"）。
13. **【文档】§19 只登记 12 个快照后模块**，实际 21 个公开头未进正文（`§0.1` 同样）。
14. **【文档】`docs/25` 全线过期**（见 §6）：建议在文首加"2026-12-15 历史快照，勿引用"横幅，并修正 12 条已不成立的断言。

---

## 8. 结论：`docs/02` 现在还能不能当"设计基线"

**不能原样用。** 理由按重要性排：

1. **它有 3 条硬错误**（C-01 例外、M-11 transport/watchdog、U-10"完全没有接口"）和 5 条表述不足，读者按字面执行会做错决定（配小内存池、以为有例外保证、以为 CLI 只有 9 条命令）。
2. **它自相矛盾 6 处**（§4.3 vs §5.3、§5.3 vs U-14、§8.2 vs U-11、§3.9 vs U-06、§6.3 vs U-13、§0 vs §14）。基线文档一旦自相矛盾，"以文档为准"就退化成"以引用者挑的那一段为准"，比没有基线更危险。
3. **签名块系统性落后**（14 处），而文档自己声明"签名逐字摘自头文件"——这个声明现在不成立，读者会误以为抄下来就能编译。
4. **统计口径全错**（42 条账本 8/16/18、15 个错误码、47/44 个头、33 个头、12 个新模块）。

**但它仍然是这个仓库里最有价值的一份文档**，因为：

- **U 类账本（§14）的 20 条判定有 17 条准确**，且每条都给了替代物与测试名。这是全仓唯一一份"设计稿接口名 × 现状"的对照表，`docs/25` 已不能替代它。
- §1/§13/§16.2 的"哪些设计取向守住了、哪些没守住"（不抛异常、零拷贝、加载期校验、反模式检测能力表）在方向上都仍然成立，只有 C-01 一条被 `fault.h` 打破。

**建议的用法（三步）**：

1. **降级为"契约台账"**：把 §14 抽成独立文档（或保留在 02 但置顶），每条挂 issue/backlog 编号，声明"本表只回答'接口名在不在'，签名一律以 `include/keel/` 为准"。
2. **删掉手抄签名**：§3–§12 的代码块改为"接口清单 + 头文件行号链接"，结构体字段表由 `tools/gen_api_docs.py` 生成（该工具已存在，产物未入库）。
3. **统计数字脚本化**：头文件数、ctest 数、错误码数由脚本写入，禁止手填；`§0` 的 8/16/18 直接删除，改为指向 §14 的"3 条无接口 / 17 条形态不同"。

在完成 1–3 之前，`docs/02` 的定位应当是：**"2026-12-17 的 API 现状说明 + 未实现清单"（可读、可用、需交叉验证），而不是"设计基线"（不可直接据此写代码或配池子）**。

---

## 附：本次审计的复核命令（全部只读）

```bash
# 规模
bash scripts/check_headers.sh                                  # OK: 63 个公开头
ctest --test-dir build/linux -N                                 # Total Tests: 92
grep -c 'keel_add_test(' CMakeLists.txt                          # 90

# 基线（会失败）
bash scripts/build_linux.sh                                     # tests/gap_f_test.cc:134

# 关键符号存在性
grep -rn "KEEL_REGISTER_COMPONENT" include/keel/                 # config_api.h:34
grep -rn "class SimClock" include/keel/                          # let.h:66
grep -rn "enum class Status" include/keel/status.h               # status.h:13
grep -rn "SubscribeHealth" include/keel/ || echo none            # none
grep -rn "keel_now_ns" include/keel/ || echo none                # none
grep -rn "KEEL_REGISTER_SERVICE\|class Service<" include/keel/ || echo none
grep -n "check-compat\|reflect" tools/keel_gen.cc | head         # 2030/2031/2091/2093

# 结构体/错误码
grep -n '^struct ChannelSpec\|^struct GraphSpec' include/keel/deployment.h   # 382 / 760
grep -n 'E_POOL_TOO_SMALL' include/keel/deployment.h             # 2772（实现），22（头注释）
grep -o 'E_[A-Z0-9_]*' include/keel/deployment.h | sort -u | wc -l   # 与 W_ 合计 62
grep -o 'E_CONTEXT_[A-Z0-9_]*' include/keel/context.h | sort -u  # 17
```
