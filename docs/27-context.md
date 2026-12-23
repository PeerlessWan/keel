# 27 · Context：从部署图到运行期通道

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-16。
> 说明：x86-64 实机，含 fork 双进程用例。

> 状态：已实现（2026-12-16）。代码：[include/keel/context.h](../include/keel/context.h)；
> 测试：[tests/context_test.cc](../tests/context_test.cc)（上下文能力）、
> [tests/context_call_test.cc](../tests/context_call_test.cc)（`ctx.Call`）；构建目标：
> `context_test` / `context_call_test`。
>
> 对应设计稿 [02 §14.1](02-api.md#141-已从本表移出2026-12-15-傍晚) 的 U-05。第一版只做了
> 「`Context` 类型 + 按名字取通道」（部署绑定器）；2026-12-15 晚把 U-05 剩下的六项补到
> 同一个窄接口上：`ctx.Loan`、`ctx.Get<T>`、`ctx.ReportHealth`、`ctx.Counter`、
> `ctx.Gauge`、`ctx.ShouldAbort`。2026-12-16 部署层的 `deploy::ServiceSpec` 落地后，
> `ctx.Call` 也接上了（§8）：Build 按图建 `ServiceClient` / `ServiceServer`，运行期
> 按服务名调用。**仍然没有** `Header`、`Config`、每组件独立 `ParamSet`。
> 这一层依旧是**部署绑定器 + 八项运行期能力**，不是设计稿里那个"上下文上帝对象"。

---

## 1. 问题：一张只有纸面约束的图

[25 §5.2](25-api-drift.md) 已经指出：设计稿有 28 处 `ctx.`/`cfg.` 调用点，实现里最接近
的是无参的 `Component::Step()`。造成的具体后果不是"示例编不过"，而是三条约束同时失效：

| 约束 | 实现现状（Context 之前） | 后果 |
|---|---|---|
| 通道参数唯一 | `Publisher::Create(ChannelOptions)` / `Subscriber::Open(ChannelOptions)` 由组件自己写 | 同一组参数在部署图与组件代码里各一份。`examples/robot_app.cc` 的 `ChannelDef` 与 `ChannelSpec` 是两套并行结构，注释承认"typo 不会被编译器发现" |
| 加载期校验 | `deploy::Validate` 只校验 `GraphSpec` 文本图 | 校验的是 `payload_bytes`/`history`，真正建出来的 `ChannelOptions` 可以是另一组数；校验通过、建段失败 |
| 类型兼容 | `GraphSpec` 只有 `payload_bytes` | 两个同为 24 B 的结构体（`ScanFrame` / `ObjectsFrame`）无法区分，"类型对不上"只能靠人工约定 |
| 失败时机 | 组件构造/第一次 `Publish` 才建段 | "上一轮进程没退干净""布局参数抄错"在运行期才爆，现场离原因很远 |

Context 层的核心只做一件事：**让 `GraphSpec` 成为通道参数的唯一来源，并在 Build 阶段
把所有能提前发现的错误全部拒绝掉**。2026-12-15 晚在此之上补了七项运行期能力
（`Loan`/`Get<T>`/`ReportHealth`/`Counter`/`Gauge`/`Histogram`/`ShouldAbort`，§2.1），
2026-12-16 又补了第八项 `Call`（§2.5）；每一件都只是把既有模块透出一层，不引入
第二套实现。

---

## 2. API

### 2.1 `ComponentContext`

```cpp
class ComponentContext {
public:
    virtual ~ComponentContext() = default;

    Publisher* Publish(const char* channel);
    Subscriber* Subscribe(const char* channel);
    std::optional<ChannelLoan> Loan(const char* channel);            // 2026-12-15 晚
    BorrowedFrame BorrowFrame(const char* channel, size_t bytes);    // Get<T> 的底层
    template <typename T> Frame<T> Get(const char* channel);         // 2026-12-15 晚
    bool ReportHealth();                                             // 2026-12-15 晚
    keel::Counter& Counter(const char* name);                        // 2026-12-15 晚
    keel::Gauge& Gauge(const char* name);                            // 2026-12-15 晚
    keel::Histogram& Histogram(const char* name);                     // 2026-12-15 晚
    bool ShouldAbort() const;                                        // 2026-12-15 晚
    ContextCallResult Call(const char* service, const void* request, size_t request_bytes,
                           void* response, size_t response_capacity,
                           uint64_t timeout_ns = 0);                  // 2026-12-16
    ParamSet& Params();
    uint64_t NowNs() const;
    const char* ComponentName() const;

    const std::string& LastError() const;   // 新增：最近一次访问失败的诊断
    uint64_t AccessErrors() const;          // 被拒绝的访问次数（流控失败不计）
};
```

- `Publish`/`Subscribe` 只接受该组件在 `GraphSpec` 里声明的 `outputs`/`inputs`。访问
  别的名字返回 `nullptr`，`LastError()` 写明原因并列出可用通道，`AccessErrors()`
  计数。**不会崩溃、不会静默返回错通道。**
- Build 成功时该进程要用的段已经全部建好/打开，`Publish`/`Subscribe` 只做名字查表；
  返回 `nullptr` 只可能是"访问了不该访问的名字"，不可能是"段没建出来"。
- 每条输入通道**每个组件一个** `Subscriber`：两个组件订阅同一条通道时各有独立的
  读者游标与读者槽位，不会互相偷帧（共享一个 `Subscriber` 会让先读的组件推进游标，
  另一个组件永远少帧）。
- `Params()` 返回本进程唯一的一份 `ParamSet`（所有组件共享）。Context 不包装它：
  `Get`/`Read`/`Begin`/`Commit`/`version` 的语义与直接持有 `ParamSet` 完全一致。
- `NowNs()` 就是 `pal::MonotonicNs()`（纳秒、`CLOCK_MONOTONIC`、跨进程可直接相减）。
- 生命周期：Build 成功后由 `Context` 持有，直到 `Context` 析构。组件只保存指针。

八项运行期能力的要点（`Call` 的详细语义见 §2.5；其余每一条都有对应的
`context_test` 用例）：

| API | 透出的是什么 | 失败语义 |
|---|---|---|
| `Loan(channel)` | `Publisher::LoanSlotEx`：返回 `ChannelLoan`，自带 `Commit()`/`Discard()`，组件不持有 `Publisher*` | 名字不属于本组件的输出 → `nullopt` + `LastError()` + `AccessErrors()++`；`kBusy`/`kFull`/`kPayloadTooLarge` → `nullopt`，**不计** `AccessErrors()`（流控，退避重试是正常用法） |
| `Get<T>(channel)` | `Subscriber::Borrow`：返回 `Frame<T>`（RAII，析构自动 `Release`），直接读段内载荷 | 通道不是 kQueue、没声明线格式、`sizeof(T)` 与声明尺寸不符、上一帧未归还 → 空 `Frame` + `LastError()`；`kEmpty`（没有新帧）不算错误 |
| `ReportHealth()` | `Watchdog::Beat(slot)`，槽位由 Context 按组件名分配 | 没有配置 `ContextOptions::health_timeout_ns` → 恒 `false`（装配问题，不是"心跳丢了"） |
| `Counter(name)` | `metrics::Registry::Counter("<组件名>." + name)` | 无失败路径；`name == nullptr` 按空名字处理 |
| `Gauge(name)` | `metrics::Registry::Gauge("<组件名>." + name)` | 同上；`Set(v)` / `Add(delta)` / `value()` |
| `Histogram(name)` | `metrics::Registry::Histogram("<组件名>." + name)` | 同上；`Record(ns)` |
| `ShouldAbort()` | `std::atomic<bool>`（`Context::BindStopFlag` 绑定）的 acquire 读 | 没有绑定标志 → 恒 `false` |
| `Call(service, ...)` | `ServiceClient::CallEx`；尺寸/超时/权限由部署图与 Build 约束（§2.5） | 见 §2.5 的状态表：`kNotBound`/`kNotClient`/`kTooSmall` 在发请求之前拒绝；`kTimeout`/`kQueueFull`/`kServerError` 来自 service.h |

几条实现上的约束（测试里逐条钉住）：

- **`Loan` 是一次性句柄**：`Commit()` 之后（无论成功失败）句柄失效，重复 `Commit()` 返回
  `false` 而不是崩溃。未提交就析构等价于 `Discard`，与 `channel.h` 的 `Publisher::Loan`
  完全一致。
- **`Frame<T>` 同时只能有一个未归还的实例**：`dp::Ring::BorrowNext` 把读者游标留在原处，
  两笔借用指向同一个槽位、两次 `Release` 会白跳一帧。Context 在输入端口上记录"借用中"，
  第二次 `Get` 直接拒绝并写 `LastError()`，不静默丢帧。
- **`Frame` 不能比 `Context` 活得久**：它持有 `Subscriber*` 与视图里的"借用中"标志，
  两者都归 `Context` 所有。组件的栈上用完就析构是唯一推荐用法（RAII）。
- **`Counter`/`Gauge` 的取用要缓存**：`Registry::Counter` 会往 `std::map` 插节点，
  只应在初始化阶段取一次引用；不要每帧调用（每帧一次 `std::map` 查找不致命，但没有理由）。
- **停止信号是"绑定"不是"拥有"**：`Context` 不创建线程、不轮询、不写这个标志；
  `executor.h` 的 `Executor` 也没有停止标志（见 §8），约定是应用自己把 `std::atomic<bool>`
  置 true，组件在 `Step()` 里 `if (ctx->ShouldAbort()) return false;`。

### 2.2 `Context`

```cpp
class Context {
public:
    static std::optional<Context> Build(const deploy::GraphSpec& spec,
                                        const char* process_name,
                                        std::string* error);

    // 严格模式：把代码侧的通道访问清单也交给 Build 校验。
    static std::optional<Context> Build(const deploy::GraphSpec& spec,
                                        const char* process_name,
                                        const std::vector<PortAccess>& accesses,
                                        std::string* error);

    // 带可选能力（2026-12-15 晚）：看门狗；两个重载与上面一一对应。
    static std::optional<Context> Build(const deploy::GraphSpec& spec,
                                        const char* process_name,
                                        const ContextOptions& options,
                                        std::string* error);
    static std::optional<Context> Build(const deploy::GraphSpec& spec,
                                        const char* process_name,
                                        const std::vector<PortAccess>& accesses,
                                        const ContextOptions& options,
                                        std::string* error);

    ComponentContext* For(const char* component_name);
    ServiceServer* service_server(const char* service);  // 本进程的服务端；不驱动 Poll
    ParamSet& Params();
    void BindStopFlag(std::atomic<bool>* flag);   // 执行器停止标志（不拥有）
    bool ShouldAbort() const;
    keel::Registry& metrics();                    // 本进程指标注册表
    Watchdog* watchdog();                         // 未配置时为 nullptr
    const std::string& process_name() const;
    const std::vector<deploy::Diagnostic>& diagnostics() const;
    bool valid() const;
};
```

`PortAccess`：

```cpp
enum class PortDirection { kInput, kOutput };

struct PortAccess {
    std::string component;
    std::string channel;
    PortDirection direction = PortDirection::kInput;
    const idl::TypeDesc* type = nullptr;   // 可选：代码侧声明的线格式（§4.4）
};
```

`ContextOptions`：

```cpp
struct ContextOptions {
    uint64_t health_timeout_ns = 0;   // 0 = 不建 Watchdog（ReportHealth() 恒 false）
    uint32_t health_fatal_after = 3;  // 连续多少个监控窗口超期升级 kFatal
};
```

默认构造的 `ContextOptions{}` 与补齐这些能力之前的 `Build` 行为逐位一致：不创建
`Watchdog`、不建监控线程、不额外分配任何对象。**`Context` 永远不建线程**，`Watchdog::Check()`
由调用方在监控线程里调——超期之后做什么（降级/停车/退出）是应用的安全策略，不是这一层的。

`Build` 只装配 `process_name` 名下的组件：它们的 `outputs` 在本进程
`Publisher::Create`，`inputs` 在本进程 `Subscriber::Open`。同一条通道的发布端可能属于
另一个进程，所以**发布者进程必须先 Build**；否则订阅端在这里拿到
`E_CONTEXT_SUBSCRIBER_OPEN`，而不是跑到一半才发现。

### 2.3 最小用法

```cpp
// 1. 图是唯一事实来源：类型、槽大小、深度、投递语义都只写在这里。
constexpr keel::idl::FieldDesc kFields[] = {
    KEEL_FIELD(PointCloud, stamp_ns),
    KEEL_FIELD(PointCloud, points),
};
constexpr keel::idl::TypeDesc kPointCloud =
    keel::idl::MakeTypeDesc<PointCloud>("PointCloud", kFields, 2);

keel::deploy::ChannelSpec scan;
scan.name = "scan";
keel::SetChannelType(scan, kPointCloud);   // 同时写 type 与 payload_bytes
scan.history = 8;
scan.subscribers = 2;
scan.delivery = keel::deploy::Delivery::kQueue;

keel::deploy::ComponentSpec detector;
detector.name = "detector";
detector.process = "perception";
detector.inputs = {"scan"};
detector.input_types["scan"] = keel::TypeIdFrom(kPointCloud);  // 代码按这个类型读

// 2. 严格模式：代码里会调用 Publish/Subscribe 的名字先登记。
std::vector<keel::PortAccess> ports = {
    {"detector", "scan", keel::PortDirection::kInput},
};

std::string error;
auto ctx = keel::Context::Build(graph, "perception", ports, &error);
if (!ctx) {
    std::fprintf(stderr, "%s", error.c_str());  // 含 E_* code 与可用名字
    return 4;                                   // 拒绝启动
}

// 3. 组件只拿视图，不再 new 通道。
keel::ComponentContext* view = ctx->For("detector");
keel::Subscriber* scan_in = view->Subscribe("scan");
```

### 2.4 运行期能力的最小用法

```cpp
keel::ContextOptions options;
options.health_timeout_ns = 500'000'000;   // 500 ms 没心跳算超期
options.health_fatal_after = 3;
std::atomic<bool> stop{false};             // 由信号处理器 / 监控线程置 true

std::string error;
auto ctx = keel::Context::Build(graph, "perception", ports, options, &error);
if (!ctx) {
    std::fprintf(stderr, "%s", error.c_str());
    return 4;
}
ctx->BindStopFlag(&stop);

keel::ComponentContext* view = ctx->For("detector");
keel::Counter& frames = view->Counter("frames");       // 注册名 "detector.frames"
keel::Gauge& depth = view->Gauge("queue_depth");       // 注册名 "detector.queue_depth"

// Detector::Step()：
view->ReportHealth();                                  // 一次原子写；不需要 Watchdog 指针
if (view->ShouldAbort()) {
    return false;                                      // 与 Executor 的停止约定
}
if (auto loan = view->Loan("objects")) {               // 写大帧：段内直写，无 memcpy
    std::memcpy(loan->data(), &objects, sizeof(objects));
    loan->Commit();
}
if (auto in = view->Get<ScanFrame>("scan")) {          // 读侧零拷贝；离开作用域自动归还
    Process(*in);
}
frames.Add();
depth.Set(static_cast<double>(pending_));
```

导出与监控都在主循环之外：

```cpp
const std::string json = ctx->metrics().ToJson();
// {"counters":{"detector.frames":42,...},"histograms":{...},"gauges":{"detector.queue_depth":7.000}}

ctx->watchdog()->Check();                              // 监控线程按自己的周期调
if (ctx->watchdog()->any_fatal()) {
    EnterSafeState();
}
```

### 2.5 服务调用：`ctx.Call`（2026-12-16）

部署图里一条服务写成 `deploy::ServiceSpec`（字段与 `ServiceOptions` 的对应见
[56 §2](56-service-spec.md#2-字段决策)）：

```cpp
keel::deploy::ServiceSpec pose;
pose.name = "pose";              // 派生 svc.pose.req.<i> / svc.pose.resp.<i>
pose.server = "tracker";         // 谁建服务端（必须是图里的组件）
pose.clients = {"planner"};      // 谁允许调用；不在列表里的组件拿到 kNotClient
pose.request_bytes = 64;         // 单次请求最大载荷（0 非法）
pose.response_bytes = 32;        // 单次响应最大载荷（0 非法）
pose.max_clients = 1;            // req/resp 槽位对数；每个客户端独占一个槽位
pose.timeout_ns = 200'000'000;   // 调用默认超时；0 = 每次 Call 都必须显式给
graph.services.push_back(pose);
```

`Build` 按图装配两端，运行期 `Call` 只查表；**不会在实时路径上建段/Open**：

```cpp
// 服务端进程（tracker）：
auto server_ctx = keel::Context::Build(graph, "tracker", &error);
keel::ServiceServer* server = server_ctx->service_server("pose");  // 本进程没建 → nullptr
server->SetHandler(HandlePose);       // 必须在第一次 Poll 之前
// 在组件 Step（或专用 IO 线程）里：
server->Poll();                       // 驱动权在应用，见下

// 客户端进程（planner）：
auto client_ctx = keel::Context::Build(graph, "planner", &error);
keel::ComponentContext* view = client_ctx->For("planner");
keel::ContextCallResult r = view->Call("pose", &req, sizeof req, &resp, sizeof resp);
```

`ServiceOptionsFrom(ServiceSpec)` 是**唯一**推导函数（`context.h`），字段来源与
`ChannelOptionsFrom` 同一套规则：

| `ServiceOptions` | 来源 | 说明 |
|---|---|---|
| `name` / `request_bytes` / `response_bytes` / `max_clients` | `ServiceSpec` 同名字段 | `deploy::Validate` 保证非零、在上限内、槽位够 |
| `depth` | `deploy::kServiceChannelDepth`（8） | 部署层刻意不暴露：服务通道的槽位数不是部署决策 |
| `client_idle_ns` | 不推导（默认 2 s） | 客户端异常退出后的回收策略，不影响预算与校验 |

**超时从哪来**（设计稿要求"必须显式给，无默认值"）：

1. `Call` 的 `timeout_ns != 0` → 用它（可以比 Spec 的默认值更长或更短）；
2. 否则用 `ServiceSpec::timeout_ns`；
3. 两者都是 0 → **立刻**返回 `kNotBound`，`LastError()` 写明"部署图与本次调用都没给
   超时"。这条路径**不会**落到 `service.h` 的 `Call()` 默认实参（100 ms），
   否则加载期的 `W_SERVICE_TIMEOUT_DEFAULT` 就只是噪音（[56 §2.4](56-service-spec.md#24-timeout_ns-没有合理默认值)）。

**谁可以调**：只有 `ServiceSpec::clients` 里列出的组件。服务端组件自己不在
`clients` 里时同样不能调（它不是特殊客户端）。不在列表 → `kNotClient`，`LastError()`
列出该服务的 clients，`AccessErrors()++`；服务名根本不在图里 → `kNotBound`，同样
计 `AccessErrors()`。超时缺失是配置错误，不计访问错误。

**尺寸契约**在发请求之前检查，失败返回 `kTooSmall`，请求不会到达服务端：

- `request_bytes <= ServiceSpec::request_bytes`；
- `response_capacity >= ServiceSpec::response_bytes`。后者是部署图的"最坏响应"承诺：
  接受更小的缓冲区就等于允许一次合法响应被静默截断；更大合法（多出来的字节不写）。

**类型契约**（2026-12-16 起，详见 [65](65-service-type.md)）：`ServiceSpec::request_type` /
`response_type` 由 `ServiceOptionsFrom` 原样带进 `ServiceOptions`。Build 期
`deploy::Validate` 已把组件侧期望（`ComponentSpec::service_request_types` /
`service_response_types`）与服务声明逐字段比对，不一致直接 Build 失败
（`E_SERVICE_TYPE_MISMATCH`）；运行期请求/响应头里的 `type_hash` 由两端在**收包时**
逐条校验。不符返回 `kTypeMismatch`，协议版本不同返回 `kVersionMismatch`——对端字节
不会被按本端布局解释。

**失败语义**（`keel::ContextCallResult::Status`）：

| status | 何时 | 请求发出？ | `response_bytes` |
|---|---|---|---|
| `kOk` | 收到本客户端 correlation id 的响应 | 是 | 实际响应长度 |
| `kTimeout` | 截止时间内没等到（服务端没启动/没 Poll/卡住） | 可能已发出 | 0 |
| `kQueueFull` | 请求环一直满到截止时间（服务端没取走） | **否**（没挤进环） | 0 |
| `kTooSmall` | 请求超 Spec / 响应缓冲区小于 Spec / 空指针参数 | **否** | 0（底层截断时是写入长度） |
| `kServerError` | 服务端无 handler、请求头/响应头非法、handler 返回超过 `response_bytes`（服务端已截断） | 是 | 0（handler 违约截断时是截断后的长度） |
| `kNotBound` | 服务不存在、服务名未知，或超时两个来源都是 0 | **否** | 0 |
| `kNotClient` | 本组件不在 `ServiceSpec::clients` 里 | **否** | 0 |
| `kTypeMismatch` | 请求/响应的线格式与部署图声明的 `TypeId` 不符（同尺寸换序只有这一层能发现） | 是（请求已被拒绝） | 0 |
| `kVersionMismatch` | 对端协议版本不同（旧版二进制混跑；`kVersion` 已从 1 升到 2） | 是 | 0 |

底层 `service.h` 的 `kInvalidArgument` / `kNotOpen` / `kPublishFailed` / `kNoServer`
在 Build 成功后理论不可达，分别归入 `kTooSmall` / `kNotBound`；`kTypeMismatch` /
`kVersionMismatch` 原样透出（不复用 `kServerError`：两者都有明确对象，归并会让
排错指向错误的方向）。`LastError()` 保留底层状态名，排错时不会被归并掉。

**服务端与 Poll 的驱动权**：`Context` **建** `ServiceServer`，但**不建线程、不替应用
调 `Poll()`**。理由与 `Watchdog::Check()` / executor.h 的既有约定一致：

- `service.h` 要求 `Poll()` 始终由同一个线程调用；Context 无法知道应用把服务端
  放在哪个线程/执行器里，藏一个内部线程会直接破坏这条约束；
- 轮询周期是调度决策（放进组件 `Step()` 意味着服务延迟受该组件周期约束，放进
  专用 IO 线程则相反），Context 不该替应用选；
- `SetHandler` 也必须在第一次 Poll 之前由应用完成——处理逻辑不是部署图能表达的。

`service_server(name)` 返回的指针在 Context 生命周期内稳定（对象由 Context 用
`unique_ptr` 持有），Context 被 move 也不失效；但应用必须**先停止 Poll 线程、再销毁
Context**（服务端对象归 Context 所有）。

**槽位与并发**：`Build` 为**每个属于本进程的客户端组件**打开一个 `ServiceClient`。
一个进程里两个组件调用同一服务 = 两个客户端 = 两个槽位，不是一个客户端被两个线程
共用（`ServiceClient` 非线程安全）。`max_clients` 是硬上限：`clients` 去重后超过它
在加载期报 `E_SERVICE_TOO_MANY_CLIENTS`；运行期 `Open` 失败（槽位被别的进程占满、
残留段）则 Build 直接失败，不会拖到第一次 `Call`。

**`ctx.Call` 相对裸 `ServiceClient` 多了什么**（如果只是转一层，这里应该承认）：

| 多出来的 | 具体是什么 |
|---|---|
| 参数来源 | `ServiceOptions` 由 `ServiceSpec` 推导；两端 Build 同一张图就必然一致，不会"服务端 64 B、客户端 32 B" |
| 超时策略 | Spec 默认 + "两个都 0 就拒绝"是部署层可读的约束，不是每个调用点各写一个魔数 |
| 权限 | `clients` 是部署图里的静态列表，运行期 `Call` 会拒绝未授权组件（裸 `ServiceClient` 谁拿到句柄都能调） |
| 尺寸契约 | 在发请求前拒绝超限请求/过小缓冲区，而不是让服务端截断或让调用方读半个响应 |
| 失败时机 | 客户端在 Build 期 `Open`：服务端没起、槽位满、布局不一致都在启动时失败，不在实时路径上 `shm_open` |
| 生命周期 | 句柄由 Context 集中持有；组件不保存 `ServiceClient`，析构顺序与通道段一起处理 |

它**没有**隐藏服务模块的语义：`kQueueFull` / `kServerError` 原样透出，超时后迟到
响应仍由 correlation id 丢弃，`Poll` 仍归应用。换句话说，它把"服务配置 + 权限 +
尺寸 + 启动顺序"四条部署约束变成了 Build/调用两处的代码路径，而不是重新实现 RPC。

---

## 3. 单一事实来源：推导规则

`ChannelOptionsFrom(const deploy::ChannelSpec&)` 是**唯一**的推导函数（`context.h`），
Build 的建段与订阅都只调它；测试 `TestDerivationRules` / `TestThreeComponentsTwoChannels`
直接断言每个字段。服务侧同理：`ServiceOptionsFrom(const deploy::ServiceSpec&)` 是
`ServiceOptions` 的唯一推导函数（字段来源见 §2.5），Build 建服务端/客户端都只调它。

| `ChannelOptions` | 来源 | 说明 |
|---|---|---|
| `name` | `ChannelSpec::name` | 段名就是通道名（`channel.h` 的 `SegmentName`） |
| `payload_bytes` | `ChannelSpec::payload_bytes` | 用 `SetChannelType` 时由 `type.size` 一次写入；`Validate` 保证二者相等 |
| `depth` | `RoundUpPow2(ChannelSpec::history)` | 数据面要求槽位数是 2 的幂；`history=3 → depth=4` |
| `max_subscribers` | `EffectiveReaders(ChannelSpec)` | `subscribers == 0` 视为 1（0 读者的段建不出来） |
| `delivery` | `deploy::Delivery` 同值映射 | `kLatest → kLatest`，`kQueue → kQueue` |
| `lease_timeout_ns` | `ChannelSpec::lease_timeout_ns` | 0 仍用默认 200 ms。非 0 原样传入。`ContextOptions::discovery` 非空时，订阅端在租约内等发布端。见 `tests/gap_a_test.cc` |

两个关键点：

1. **`depth` 与 `max_subscribers` 直接复用 `deployment.h` 的函数**，不是 Context 另写
   一份。`deploy::Validate` 的 `E_POOL_TOO_SMALL` 用的就是 `RoundUpPow2(history)` 与
   `EffectiveReaders`：同一份图算出来的预算，就是同一份图建出来的段。之前
   `budget.h` 里 `std::max(subscribers, 1)` 的写法也收进了 `EffectiveReaders`。
2. **`subscribers` 不再只是"给预算看的数字"**。Build 会数图上真正订阅该通道的组件
   数；超过 `EffectiveReaders` 就报 `E_CONTEXT_SUBSCRIBER_CAPACITY`。否则预算按 1 个
   读者算、运行期却有 2 个订阅者抢槽位，`AttachReader` 失败又要靠运行期发现。

`lease_timeout_ns` 来自 `ChannelSpec`，见上表。0 仍用默认 200 ms。非 0 由 `ChannelOptionsFrom` 原样传入。

---

## 4. 类型校验：布局哈希，不是 `sizeof`

### 4.1 扩展

`deployment.h` 新增（纯数据，不依赖 `idl.h`）：

```cpp
struct TypeId {
    uint64_t layout_hash = 0;
    uint32_t size = 0;
    std::string name;
    bool valid() const;
    bool empty() const;
};

struct ChannelSpec {
    // ...
    TypeId type;                       // 这条通道的线格式
};

struct ComponentSpec {
    // ...
    std::map<std::string, TypeId> input_types;   // 代码按什么类型读
    std::map<std::string, TypeId> output_types;  // 代码按什么类型写
};
```

`context.h` 提供两个转换：

```cpp
inline deploy::TypeId TypeIdFrom(const idl::TypeDesc& type);
inline void SetChannelType(deploy::ChannelSpec& channel, const idl::TypeDesc& type);
```

`SetChannelType` 同时写 `type` 与 `payload_bytes`，避免两处分头写导致
`E_TYPE_SIZE_MISMATCH`。`layout_hash` 来自 `idl::MakeTypeDesc<T>()` 的编译期 FNV-1a：
类型名 + 每个字段的 `(name, offset, size, type_name)` 一起进哈希，改名 / 换序 / 改
类型 / 增删字段都会变，且按 `idl.h` 的约定跨编译器与平台逐位一致。

### 4.2 加载期规则（`deploy::Validate`）

| 错误码 | 触发条件 |
|---|---|
| `E_TYPE_INVALID` | `TypeId` 只填了一部分（哈希/size/名字必须同时给） |
| `E_TYPE_SIZE_MISMATCH` | `ChannelSpec::type.size != payload_bytes` |
| `E_TYPE_UNDECLARED` | 组件声明了期望类型，但通道没有声明 `type`，无法比对 |
| `E_TYPE_UNKNOWN_PORT` | `input_types`/`output_types` 的键不在该组件的 `inputs`/`outputs` 里 |
| `E_TYPE_MISMATCH` | 组件期望类型与通道声明的类型（哈希或 size）不一致 |
| `W_TYPE_UNCHECKED` | 通道声明了类型、组件没声明期望类型（允许，但这一端没被校验） |

**为什么不能只比 `payload_bytes`**：`tests/context_test.cc` 定义了 `Sample` 与
`SampleSwapped`，同为 16 B、同叫 `"Sample"`，只有字段顺序不同。只比尺寸会放行；
布局哈希不同，`Validate` 在加载期就报 `E_TYPE_MISMATCH`。这正是 `robot_app.cc` 里
`ScanFrame` 与 `ObjectsFrame`（都是 24 B）会互相读垃圾的那类错误。

### 4.3 方案边界（诚实说明）

- `ComponentSpec::input_types/output_types` 是**声明**，C++17 没有反射，编译期无法
  从组件代码里自动提取"它实际 `reinterpret_cast` 成了什么"。声明写错，校验也会
  跟着错。降低风险的办法是让声明与类型描述来自同一个常量：
  `keel::TypeIdFrom(kPointCloud)`，而不是手抄哈希。
- 文本配置（`config.h`）目前没有类型语法：`Parse` 出来的 `GraphSpec` 不带 `type`。
  这样的图仍然能 Build（类型校验是可选的），但拿不到类型安全；C++ 侧建图才能声明。
- 通道 `type.size` 被要求**恰好等于** `payload_bytes`，即一个槽就是一条完整消息。
  如果应用想在载荷前放 E2E 头，应该把"头 + 载荷"定义成一个 wire 结构体再取
  `TypeDesc`，而不是让 `payload_bytes` 大于 `type.size`。
- 如果通道声明了类型、某个组件没声明期望类型，只给 `W_TYPE_UNCHECKED` 警告而不是
  错误：允许按原始字节访问是库的既有能力，不能因为引入类型就把它禁掉。

### 4.4 `ctx.Get<T>()`：没有反射能做到哪一步

设计稿写的是 `cfg.Input<PointCloud>("scan")`——一个**类型化端口变量**，编译期就知道
`PointCloud` 的布局。`context.h` 现在提供的是它的轻量替代：

```cpp
if (auto frame = ctx.Get<ScanFrame>("scan")) {   // Frame<ScanFrame>，析构自动归还
    Process(*frame);                             // 直接读段内载荷，无 memcpy
}
```

**C++17 没有反射**，所以 `Get<T>` 能看到的关于 `T` 的东西只有 `sizeof(T)`、`alignof(T)`、
`std::is_trivially_copyable` / `is_standard_layout`。它**无法**枚举 `T` 的字段、算不出
`layout_hash`，也就无法在运行期回答"这块 16 字节是不是真的是 `Sample`"。所以问题不是
"实现得好不好"，而是"类型信息从哪来"。三条路：

| 方案 | 校验强度 | 代价 |
|---|---|---|
| 只比 `sizeof(T)` | 挡得住 8 B vs 16 B，挡不住 `Sample` vs `SampleSwapped`（同尺寸换序） | 0；但正好漏掉本文 §4.2 里"为什么要 layout_hash"那一类错误 |
| **调用方给 `idl::TypeDesc`（本轮实现）** | `layout_hash` 在 **Build 阶段**与通道声明的线格式比对；运行期只比 `sizeof(T)` | 代码里多写一个 `PortAccess::type = &kScanType`；这个常量本来就有（建图用同一份） |
| 代码生成（`idlgen`） | 编译期全量类型化，等价于设计稿的 `Input<T>` | 需要生成器 + 构建步骤 + 与执行器 `Step()` 生命周期的整合 |

第三行不是这一层能解决的，第一行不够，所以本轮实现第二行：

```cpp
std::vector<keel::PortAccess> ports = {
    {"detector", "scan", keel::PortDirection::kInput, &kScanType},   // 代码侧声明线格式
};
auto ctx = keel::Context::Build(graph, "perception", ports, &error);
```

于是"类型"在三个地方各校验一次，谁都没有被绕过：

| 位置 | 比什么 | 失败码 |
|---|---|---|
| `idl::Validate(*type)` | TypeDesc 自身自洽（字段表 vs layout_hash、字段越界/重叠/重复） | `E_CONTEXT_TYPE_INVALID` |
| Build：`PortAccess::type` vs `ChannelSpec::type` | `layout_hash` + `size` —— **这是同尺寸不同布局唯一能被拦住的地方** | `E_CONTEXT_TYPE_MISMATCH` |
| 运行期 `Get<T>` | `sizeof(T)` vs 通道声明的 `size`（Build 已证明它等于代码侧 TypeDesc 的 size） | 空 `Frame` + `LastError()` |

**这个方案的边界，说清楚：**

1. `MakeTypeDesc<T>` 的字段表是手写的（`KEEL_FIELD`）。字段表写错，`layout_hash` 就是
   另一个值，Build 只保证"它与你部署图里声明的一致"——这和 §4.3 里
   `ComponentSpec::input_types` 的信任模型完全相同：**声明可以撒谎，机器只保证声明之间
   不矛盾**。
2. 宽松 Build（不传 `PortAccess`）时没有代码侧 TypeDesc，`Get<T>` 只比 `sizeof(T)`；
   同尺寸换序会静默读错。所以文档的建议是：**用 `Get<T>` 就一定要用严格清单**。
3. 编译期无法检查"`Get<Sample>("scan")` 的 `T` 与这个端口的声明是同一个类型"——端口
   声明是运行期 `std::vector<PortAccess>`。要在调用点做编译期检查，必须走设计稿的
   `Config` + `Input<T>` 路线（那是另一层设计，且要改执行器的 `Step()` 生命周期）。
4. `Get<T>` 只在 `kQueue` 通道上有定义：零拷贝借用期间读者拿着段内指针，`kLatest` 的
   写者可以合法覆盖槽位。`kLatest` 请用 `Subscribe()->Read()` 拷出。

**结论**：在没有反射的前提下，`ctx.Get<T>()` **可以做好"发现部署错误"这一半**
（尺寸不符、通道线格式与代码声明不符、描述自身过期，全部在 Build 或第一次借用时报错），
**做不到"编译期证明 `T` 就是线格式"这一半**。后者只能靠代码生成或类型化端口变量；把
它伪装成"已经有"比缺这个功能更危险，所以这里明确标成边界而不是卖点。

### 4.5 类型化端口（`ports.h`）：把"清单手抄"这件事消灭掉

§4.4 的结论是"`Get<T>` 做不到编译期类型化端口"。`include/keel/ports.h` 补的是它**能**
做到的那一半，而且不新增任何运行期能力——它没有自己的段、通道、注册表，只是把
`PortAccess` 从"调用方手抄的第二份事实"换成"端口声明本身"：

```cpp
struct PerceptionPorts final : keel::ports::ComponentPorts {
    keel::ports::InputPort<Pose> scan{*this, "scan", &kPoseType};
    keel::ports::OutputPort<Tracks> tracks{*this, "tracks", &kTracksType};
};

PerceptionPorts ports;
auto ctx = keel::Context::Build(graph, "perception", ports.Accesses(), &error);  // Build 期
if (!ctx) { log(error); return 4; }
if (!ports.BindAll(*ctx, &error)) { log(error); return 2; }                     // Bind 期
keel::Frame<Pose> frame;
while (ports.scan.Read(frame)) { Use(*frame); }   // 运行期：零拷贝借用，析构/复用自动归还
ports.tracks.Publish(tracks);                     // 拷贝进环
if (auto loan = ports.tracks.Loan()) { Fill(loan.get()); loan.Commit(); }  // 零拷贝写
```

三样东西在**声明处写一次**：通道名（`"scan"`）、方向（`InputPort`/`OutputPort`）、
线格式（`&kPoseType`）。`Accesses()` 由端口自己生成，所以"清单漏一条""方向写反"
"类型描述忘了带上"这三类错误在代码结构上就不存在了——不是校验得更努力，而是**没有
第二份可以写错的事实**。

**四层各查什么，一层也不能含糊**（C++17 没有反射，端口在 Bind 期也拿不到通道的线格式
与交付语义，所以 layout_hash 只在 Build 期有一处可比）：

| 层 | 查什么 | 查不了 | 失败表现 |
|---|---|---|---|
| 编译期 | ① `T` 可零拷贝直读（trivially copyable + standard layout + trivially destructible）；② `alignof(T) <= 64`（Ring 载荷区对齐上限）；③ `KEEL_WIRE_TYPE(T, desc)` 让 `desc.size == sizeof(T)` 也在编译期成立 | `T` 的字段布局（字段表是手写的）；`T` 与**这条通道**的线格式是否同一类型 | `static_assert`，信息里写明"这是**编译期拒绝**" |
| Build 期 | ④ 通道存在、方向对、属于这个组件、清单**不多不少**；⑤ `TypeDesc` 自身自洽（`idl::Validate`）；⑥ `layout_hash` + `size` 与 `ChannelSpec::type` 逐项相等 | 字段表是否如实描述了 `T`（声明仍可以撒谎） | `Context::Build` 返回 `nullopt`，`E_CONTEXT_TYPE_MISMATCH` 里带两边的 `layout_hash` 与 `size` |
| Bind 期 | ⑦ 名字/方向能在组件上解析（Build 已保证，兜底）；⑧ `payload_bytes == sizeof(T)`；⑨ `TypeDesc::size == sizeof(T)`（描述配错类型） | `layout_hash`（`ComponentContext` 不暴露图的线格式） | `Bind` 返回 `false`，`last_error()` 以 `[Bind 期]` 开头 |
| 运行期 | ⑩ `Borrow`/`Loan` 的尺寸、交付语义（`kQueue`）、未归还借用；⑪ `ChannelLoan<T>` 的 `capacity == sizeof(T)` | 任何与 `T` 布局有关的事 | `Read` 返回 `false` + `last_error()`（`[读]`/`[写]`/`[零拷贝]`） |

**编译期到底证明的是什么**：`InputPort<Pose>` 里的 `Pose` 是编译期已知的，但
`ChannelSpec::type` 是运行期数据（YAML 或代码建图）。所以编译期能证明的是
**"`Pose` 有资格上线"**，不是**"`Pose` 就是这条通道上的字节"**。后者由 Build 期的
`layout_hash` 比对给出。这条界线不因引入 `ports.h` 而移动一格。

**同尺寸不同字段顺序（`Pose` vs `PoseSwapped`）只有 Build 期能拦住**，错误信息形如
（`tests/ports_test.cc` 第 3 组用例逐字断言这两条哈希与 `size=32` 同时出现）：

```
E_CONTEXT_TYPE_MISMATCH 组件 "reader" 为通道 "…" 声明的类型 "Pose"（layout_hash=0x…，size=32）
与部署图声明的线格式 "Pose"（layout_hash=0x…，size=32）不一致；同尺寸不同布局（字段换序）也会在这里被拒绝
```

**编译期拒绝长什么样**（`g++ -DKEEL_PORTS_SHOW_COMPILE_ERROR -fsyntax-only tests/ports_test.cc`，
`tests/ports_test.cc` 第 4 组用例里有一行被宏关住的负例）：

```
ports.h: In instantiation of 'class keel::ports::InputPort<{anonymous}::NotPod>':
ports.h: error: static assertion failed: 类型化端口的 T 必须能零拷贝直读：
  trivially copyable + standard layout + trivially destructible（共享内存里直接
  reinterpret_cast，不做序列化）。这是**编译期拒绝**，不是 Build 期：改 T 的定义或改用原始字节访问
```

**零拷贝写在类型层面闭合**：`OutputPort<T>` 在 Bind 期要求 `payload_bytes == sizeof(T)`，
于是 `Loan()` 的槽位容量恰好是 `sizeof(T)`，`Commit()` 的字节数由 `T` 决定（没有"长度"
参数可以填错）。`ports::ChannelLoan<T>` 再把 `capacity == sizeof(T)` 复核一遍，不符就
丢弃并给出原因——宁可不发布，也不发布一个尺寸与 `T` 不配的帧。对齐也一并管：Ring 的
载荷区按 64 B 对齐、槽位偏移是 `sizeof(T)` 的整数倍，所以 `alignof(T) <= 64` 时
`reinterpret_cast<T*>` 一定自然对齐；超过 64 B 的类型在编译期被拒。

**`Frame<T>` 的归还**：`InputPort::Read(Frame<T>&)` 会先归还 `out` 里那一帧再借下一帧，
所以 `while (port.Read(frame))` 的复用写法既不会撞上"上一帧还没归还"，也不会漏还；
`Release()` 幂等、move 之后源对象为空。**借用期间不能销毁 `Subscriber`**（由 `Context`
拥有），因此 `Frame` 的生命周期必须完全落在 `Context` 之内——这条是 `Frame` 的既有约定，
`ports.h` 没有改变它（要改就得给每次借用加一份 `shared_ptr`，那是热路径上的原子操作）。

**没做的（明确记录）**：

- **不做代码生成**：字段表仍然手写。要"编译期证明 `T` 就是线格式"必须上 `idlgen`
  （生成器 + 构建步骤 + 与 `Step()` 生命周期的整合），那不是这一层。
- **不自动发现端口**：C++17 没有反射，`ComponentPorts` 只能看到构造时用 `*this` 注册
  进来的端口。忘了写 `*this` 的端口不在清单里，严格 Build 会报
  `E_CONTEXT_MISSING_ACCESS`（图里有、清单里没有）——**大声失败，不会静默放过**。
- **不能替代 `Context`**：`Read` 就是 `BorrowFrame`，`Publish` 就是 `PublishEx`，
  `Loan` 就是 `Context::Loan`；`ports.h` 只是给这三条路径加了类型和"一次声明、三处复用"。

**值不值得**：值得，但只在你用 `Accesses()` + 严格 Build 的时候。它换来的不是新能力，
而是"清单与端口声明不可能不一致"这条结构性保证；`ports_test.cc` 的 210 项断言里，
`E_CONTEXT_TYPE_MISMATCH`（同尺寸换序）与 `Frame` 不漏帧两组是这层存在的主要理由。
只建一个端口、且不打算声明线格式时，`ctx.Get<T>()` 更直接——那正是 §9.2 的场景。

---

## 5. `Validate` 与真实装配如何不分叉

**Build 自带校验，不存在"绕过 Validate 直接 Build"的公共路径**：`Context` 的构造
函数是私有的，四个 `Build` 重载都走 `BuildImpl`，而 `BuildImpl` 的第一步就是
`deploy::Validate(spec)`。调用方**不需要**先跑 `Validate`，也没有任何重载能跳过
它；`many=true`（哪怕只有 1 个发布者）在进入装配段之前就已经被 `E_MANY_UNSUPPORTED`
拒绝。

Build 的顺序是固定的，任何一步有 error 都返回 `nullopt`：

```
deploy::Validate(spec)                 // 图本身：通道/组件/周期/池/环/LET/类型
  ↓ error? -> 失败（Format + 可用名字）
装配能力检查                            // Validate 管不到、但 Context 必须拒绝的
  ↓ error? -> 失败                  //   进程不存在、多发布者、读者容量不足、访问清单、
                                    //   代码侧 TypeDesc（E_CONTEXT_TYPE_*）
建发布段（Publisher::Create）
  ↓ 失败? -> 失败（E_CONTEXT_PUBLISHER_CREATE，已建的段随局部对象析构回收）
打开订阅段（Subscriber::Open）
  ↓ 失败? -> 失败（E_CONTEXT_SUBSCRIBER_OPEN）
建 Watchdog（只有 health_timeout_ns > 0；纯内存，不会失败）
挂组件视图（只挂 GraphSpec 声明的端口）
  ↓
返回 Context（diagnostics 里只剩警告）
```

三条保证：

1. **不另写一套图校验**。Build 直接调用 `deploy::Validate`，与 `keel analyze`、CI、
   `config::Parse` 之后的手工校验用的是同一份函数。Context 只**追加**检查，不复制
   已有规则。
2. **追加的检查只针对"Validate 看不到的装配事实"**：进程名是否存在、数据面单写者
   能否支持多个发布者、`subscribers` 是否覆盖实际订阅组件、代码侧访问清单、段是否
   能建/能开。这些不是"图的语义合法性"，而是"这个进程此刻能不能装出来"。
   `many` 的装配段检查（`E_CONTEXT_MANY_UNSUPPORTED`）是唯一的**契约守卫**：它
   不重新判断规则，只断言 `Validate` 已经报过 `E_MANY_UNSUPPORTED`；正常路径不会
   产生第二条诊断，只有验证规则回归/被删掉时才可达。
3. **没有一条图 error 会被 Build 吞掉**。`tests/context_test.cc` 的
   `TestValidateAndBuildNeverDiverge` 对 8 类错误逐条断言：`Validate` 有 error 时
   `Build` 必须失败，且 `Build` 的 `error` 字符串包含 `Validate` 报出的**每个**
   error code；`TestManyRejectedWithoutPrevalidation` 专门钉住"调用方不先
   `Validate`、`many=true` + 1 发布者直接 `Build` 也必须失败"。

为了让"建段不会在 Validate 通过后失败"，本轮还把三条建段前置条件补进了
`deploy::Validate`（此前只有 `Publisher::Create` 会拒绝）：

| 新错误码 | 条件 |
|---|---|
| `E_INVALID_PAYLOAD` | `payload_bytes == 0` |
| `E_INVALID_HISTORY` | `history == 0`，或大到无法向上取整到 2 的幂 |

这两条不是 Context 私有规则：`keel analyze` 也会报，避免"工具说没问题、装配失败"。

**失败清理**：Build 中途失败时，已经创建的 `Publisher`/`Subscriber` 随局部
`unique_ptr` 析构。`pal::ShmSegment` 的创建者析构会 `shm_unlink`（订阅者只映射、
不拥有），所以不会留下"半成品段"让下一次启动撞名。`TestAssemblyFailuresAreStillBuildFailures`
先占用段名让 Build 失败，释放后立刻重试同一个图，验证清理是干净的。

---

## 6. 失败语义：四层，越早越好

| 层 | 何时 | 例子 | 表现 |
|---|---|---|---|
| 1. 图校验 | Build 一开始 | 未声明通道、无发布者、环、类型不匹配、payload=0、服务 server/clients/尺寸/超时非法 | `Build` 返回 `nullopt`，`error` 含 `E_*` 与可用名字（含 `E_SERVICE_*`，见 [56 §4](56-service-spec.md#4-校验项)） |
| 2. 代码侧清单 | Build 建段之前 | `Publish("scna")` 但清单写 `"scan"`、清单漏端口、方向写反 | `E_CONTEXT_UNKNOWN_CHANNEL`/`E_CONTEXT_MISSING_ACCESS`/`E_CONTEXT_PORT_DIRECTION`，**不建任何段** |
| 3. 装配 | Build 建段时 | 同名段已存在（上一轮未退出）、订阅端先于发布端启动、服务端没 Build、服务槽位满 | `E_CONTEXT_PUBLISHER_CREATE`/`E_CONTEXT_SUBSCRIBER_OPEN`/`E_CONTEXT_SERVICE_SERVER_CREATE`/`E_CONTEXT_SERVICE_CLIENT_OPEN`，已建部分回滚 |
| 4. 运行期访问 | Step 内 | 组件访问了不属于自己的通道；`Get<T>` 用了错的 `T`；`Call` 越权/尺寸不符/超时 | `Publish`/`Subscribe` 返回 `nullptr`，`Loan`/`Get<T>` 返回 `nullopt`/空 `Frame`，`Call` 返回 `ContextCallResult`；都带 `LastError()`（`Call` 的权限/名字错误另计 `AccessErrors()`）；不崩溃 |

第 2 层是"拼写错误在 Build 阶段失败"的关键。C++17 没有反射，`Build(spec, process, error)`
看不到组件代码里的字符串；所以严格模式要求应用把代码会用的名字登记成 `PortAccess`：

- 清单可以全进程共享，别的进程的条目会被忽略（由那个进程的 Build 校验）；
- 对本进程的每个组件，清单必须与 `ComponentSpec::inputs/outputs` **完全一致**：
  多一条、少一条、方向不对、通道不存在都失败；
- 错误信息列出可用通道/组件/进程，例如：

```
ERROR E_CONTEXT_UNKNOWN_CHANNEL: 组件 "filter" 的访问清单引用了未声明的通道 "objects_typo"；可用通道：scan、objects
ERROR E_CONTEXT_MISSING_ACCESS: 组件 "filter" 的输出通道 "objects" 没有出现在访问清单里；严格 Build 无法校验代码里未登记的名字
可用通道：scan、objects
可用组件：sensor、filter、sink
可用进程：p2
```

推荐把通道名收进一组 `constexpr const char*` 常量，图的 `name`、`PortAccess` 与组件
代码里的 `Publish(...)` 用同一个常量；这样连字符串 typo 都变成编译错误。清单是
最后一道机器校验，不是替代品。

**运行期不会"晚建段"**：Build 已经把所有段建好/打开。`Publish`/`Subscribe` 的
`nullptr` 只有一个含义——名字/方向不属于这个组件；这是兜底，不是推荐路径。

服务沿用同一条原则：`ServiceClient` 在 Build 期 `Open`，`Call` 只做名字查表 +
参数预检 + `CallEx`。因此"服务端没起、槽位满、布局不一致"会在 Build 失败
（`E_CONTEXT_SERVICE_CLIENT_OPEN`），不会等到第一次调用才在实时路径上 `shm_open`。

---

## 7. 测试覆盖

`tests/context_test.cc`（16 组、292 项断言，Linux Release 全绿）：

| 用例 | 证明什么 |
|---|---|
| `TestThreeComponentsTwoChannels` | 3 组件 2 通道 Build 成功；按名字拿到通道；数据穿过两跳；`ChannelOptionsFrom` 五个字段逐一正确；Build 后重复 `Create` 失败（段已存在）；访问别的组件通道返回 `nullptr` 且错误含可用通道 |
| `TestTypoFailsAtBuild` | 清单里 `objects` 写成 `objects_typo`：Build 失败于 `E_CONTEXT_UNKNOWN_CHANNEL` + `E_CONTEXT_MISSING_ACCESS`，错误含两个可用通道名；**失败在验证阶段、未建段**；图自身写错（`outputs` 引用未声明通道）也 Build 失败；清单组件名拼错含 `E_CONTEXT_UNKNOWN_COMPONENT` |
| `TestWarningsPreserved` | 发布但无人订阅 → 恰好一条 `W_CHANNEL_UNCONSUMED`；声明但无人使用 → 恰好一条 `W_CHANNEL_UNUSED`；两者都是 `kWarning`，不阻止 Build；未消费通道仍然建好（`subscribers()==0`） |
| `TestSharedInputHasIndependentReaders` | 同进程两个组件订阅同一条通道：拿到不同的 `Subscriber`，各自完整读到全部 3 帧；共享一个订阅者时后读者会少帧（本用例钉住这个错误） |
| `TestTypeMismatch` | 同尺寸不同布局（`Sample` vs `SampleSwapped`）→ `E_TYPE_MISMATCH`，`Validate` 与 `Build` 都拒绝；`type.size != payload_bytes` → `E_TYPE_SIZE_MISMATCH`；类型一致的图 Build 成功（正向对照） |
| `TestTwoProcesses` | `fork` 后两个进程各自 Build 同一份 `GraphSpec`；子进程 Build `rx`、父进程 Build `tx`；通过"已挂载"握手后发布 24 帧，子进程逐帧校验序号与时间戳；`For` 别的进程的组件返回 `nullptr` |
| `TestParamsThroughContext` | Context 的 `ParamSet` 与直接持有的 `ParamSet` 做同样的声明/提交/失败事务/重复提交序列，版本号与快照值逐项一致；从 `Context::Params()` 提交，组件视图立刻看到 |
| `TestValidateAndBuildNeverDiverge` | 8 类图错误（未知通道、无发布者、投递冲突、周期非法、payload=0、history=0、环、类型不匹配）：`Validate` 报 error 的图 `Build` 必须失败，且 `Build` 错误字符串包含每个 error code；只有 warning 的图必须 Build 成功 |
| `TestManyRejectedWithoutPrevalidation` | `many=true` + **1 个**发布者、调用方**不先跑** `Validate` 直接 `Build`：返回 `nullopt`，错误含 `E_MANY_UNSUPPORTED`、通道名、`1 个发布者` 与 `Merger`；不是 `E_CONTEXT_MULTI_WRITER`（1 个写者不是那个形状），也不叠加 `E_CONTEXT_MANY_UNSUPPORTED`；把 `many` 改成 false 后同一张图能 Build（拒绝来自声明本身） |
| `TestAssemblyFailuresAreStillBuildFailures` | 段名被占 → `E_CONTEXT_PUBLISHER_CREATE`；释放后同图可 Build（失败清理）；进程名拼错 → `E_CONTEXT_UNKNOWN_PROCESS`；只有订阅端的进程在发布者缺席时 → `E_CONTEXT_SUBSCRIBER_OPEN` |
| `TestDerivationRules` | `history=5 → depth=8`、`history=1 → depth=1`、`subscribers=0 → max_subscribers=1`、`subscribers=7 → 7`、delivery 映射；与 `RoundUpPow2`/`EffectiveReaders` 同值 |
| `TestLoanThroughContext` | 段内直写 + `Commit()` 后读者读到（无 memcpy）；`Discard()` 与"未提交即析构"都不产生帧且不推进 seq；`kBusy` 不计 `AccessErrors()`，方向错误与 `Loan(nullptr)` 计；容量等于 `payload_bytes` |
| `TestHealthThroughContext` | 不带 `ContextOptions` 时 `watchdog()==nullptr` 且 `ReportHealth()==false`；配置后每个组件一个槽（槽位名 == 组件名，与组件顺序一致）；`Beat` 计数、超期 → `kDegraded`、恢复 → `kOk`、连续 `fatal_after` 个窗口 → `kFatal` |
| `TestMetricsThroughContext` | 两个组件的同名 `Counter` 是**两个**对象；注册名是 `sensor.frames` / `filter.frames`，JSON 里没有裸 `frames`；`Gauge` 的 `Set`/`Add`（含负增量）导出为 `7.000`；`Histogram` 同样带前缀（`sensor.step_latency`，count=2）；进程级 `frames` 与组件级不冲突；`Counter(nullptr)` 不崩 |
| `TestShouldAbortStopsExecutor` | 未绑定标志时恒 `false`；绑定后另一线程置 true，`Executor::Run(200 Hz, 800 ms)` 在约 40 ms 就返回（真的停住）；`Context::ShouldAbort` 同值；解绑后恢复 `false` |
| `TestGetTypedFrame` | 严格清单 + `PortAccess::type` Build 成功；没有新帧 → 空 `Frame` 且 `LastError()` 为空；两帧逐帧借用（seq 0→1，证明 `Release` 推进了游标）；借用中再借被拒；8 B 类型被 `sizeof` 校验拒绝；`kLatest` 通道被拒；通道没声明线格式被拒 |
| `TestTypedPortChecksAtBuild` | 代码侧 TypeDesc 与通道声明同尺寸但换序 → `E_CONTEXT_TYPE_MISMATCH`；哈希过期的 TypeDesc → `E_CONTEXT_TYPE_INVALID`；通道没声明类型而清单声明了 → `E_CONTEXT_TYPE_UNDECLARED`；三者一致时 Build 成功（正向对照） |

两个进程的用例有一个容易踩的坑，值得单独记：`dp::Ring::AttachReader` 把新读者游标
设为**当前最新帧**（`ring_impl.h:300`）。如果父进程先发布、子进程后挂载，子进程按
`kQueue` 读不到挂载前的历史帧——这不是 Context 的 bug，而是数据面的既有语义。测试
因此加了"子进程挂载完成"握手，再让父进程发布。部署时的启动顺序同理：**先发布者、
后订阅者**。

`tests/context_call_test.cc`（10 组、132 项断言，Linux Release 全绿）覆盖 `ctx.Call`：

| 用例 | 证明什么 |
|---|---|
| `TestRoundTrip` | 一张服务图、两端 Build：服务端 `service_server()` + `SetHandler` + Poll 线程，客户端 `Call` 拿到正确的响应；客户端进程的 `service_server()` 为 `nullptr`；`AccessErrors()==0`、`LastError()` 清空 |
| `TestPermissionAndUnknownService` | 不在 `clients` 里的组件 → `kNotClient` + `AccessErrors()++` + 诊断含 clients；未知服务 → `kNotBound` + 诊断列出可用服务；`Call(nullptr)` → `kNotBound` |
| `TestTimeoutWithoutPoll` | 服务端不 Poll → `kTimeout`，真的等满 deadline（≥ 40 ms）；服务端开始 Poll 后同一客户端恢复 `kOk`（超时请求未发布，不留迟到响应） |
| `TestServerNotStarted` | 服务端未 Build 时客户端 Build 失败于 `E_CONTEXT_SERVICE_CLIENT_OPEN`，错误点名服务端进程与缺失的 resp 段；服务端启动后**重试同一个客户端 Build 成功**（失败的 Open 没留下残留 req 段） |
| `TestSizeContract` | 请求超 `request_bytes`、响应缓冲区小于 `response_bytes`、空指针参数 → `kTooSmall` 且服务端 `handled()==0`（请求没发出）；更短请求、更大缓冲区合法，且 Spec 之外的字节不被写 |
| `TestConcurrentClients` | 同进程两个客户端组件（`max_clients=2`）各占一个槽位；两线程各 100 次并发调用，响应逐字节匹配自己的 id/seq（不串包）；服务端 `handled()==200` |
| `TestTimeoutPolicy` | Spec 与调用都为 0 → 立刻 `kNotBound`（< 500 ms，证明没有偷偷用 100 ms 默认值）+ `LastError` 含 `timeout_ns` + 不计 `AccessErrors` + 服务端零请求；Spec 有值（50 ms）时调用传 0 → 按 50 ms 超时，Poll 后成功 |
| `TestServerError` | 服务端没有 `SetHandler` → `kServerError`（不是超时/假成功），`LastError` 指到 handler，`rejected()==0` |
| `TestOversizeResponse` | handler 违约返回 `response_capacity + 8`：服务端截断到 `response_bytes`，`ctx.Call` 返回 `kServerError` + `response_bytes=截断长度`（不把截断前缀冒充完整成功），前缀字节仍可读 |
| `TestSlotsFull` | `max_clients=2`：cli_a 占槽位 0、手工客户端占槽位 1 → cli_b 的 Build 失败于 `E_CONTEXT_SERVICE_CLIENT_OPEN`（诊断含 `max_clients`）；释放槽位后同一进程名重试 Build 成功并调通（失败不留残留段） |

类型化端口层另有 `tests/ports_test.cc`（6 组、210 项断言，Linux Release 全绿）：

| 用例 | 证明什么 |
|---|---|
| `TestEndToEndTypedPorts` | 端口声明 → `Accesses()` → Build → `BindAll` → `Publish` → `Read` 端到端；清单里的组件名/方向/`TypeDesc*` 与声明逐项一致；未 Bind 就 `Publish` 被拒；抽干后 `last_error()` 为空（"没有新帧"不是错误） |
| `TestTypedLoan` | `Loan()` 拿到 `Pose*` 直写、`capacity == sizeof(Pose)`、`Commit()` 不带长度；`Discard`/未提交即析构/重复 Commit 都不产生帧；第二笔并发 `Loan` 失败且 `kBusy` 原因跟着句柄返回；Discard 不推进序号（会留在槽位里的半截数据不冒充新帧） |
| `TestSameSizeDifferentLayoutFailsAtBuild` | 图里 `Pose`、端口声明 `PoseSwapped`（同 32 B、字段换序）→ **Build 期** `E_CONTEXT_TYPE_MISMATCH`，错误里同时出现两条 `layout_hash` 与 `size=32`（证明差的不是尺寸）；组件名留空 → `E_CONTEXT_UNKNOWN_COMPONENT`；正例能 Build |
| `TestCompileTimeRejectionIsStatic` | 编译期判据：`NotPod`（不可平凡复制）与 `OverAligned`（alignof 128 > 64）都不是合法载荷；`-DKEEL_PORTS_SHOW_COMPILE_ERROR` 复现 `static_assert` |
| `TestFrameLifetime` | 10 帧逐帧 `seq 0→9` 严格连续（多归还一次就会跳帧）；`Release` 三次幂等；move 后源对象为空；借用中析构 = 归还；同时两笔借用第二笔被拒且不偷帧 |
| `TestCoexistsWithRawContext` | 同一 `Context` 上端口与 `ctx.Get<T>` / `ctx.Publish` 混用；Bind 期五类失败（名字/方向/换名重绑/尺寸/描述配错类型）各自信息可定位；`kLatest` 通道上的类型化读被拒（裸 `Read` 拷出仍可用）；`BindAll` 聚合两条失败 |

---

## 8. 与设计稿的差距（明确未做）

| 设计稿接口 | 状态 | 说明 |
|---|---|---|
| `ctx.Loan()` | ✅ | `ctx.Loan(channel)` → `ChannelLoan{data/capacity/Commit/Discard}`，透出 `Publisher::LoanSlotEx`（[26](26-loan.md)）；未提交即析构 = Discard |
| `ctx.Get()` | ⚠ 部分 | `ctx.Get<T>()` 是类型化**零拷贝借用**（`Subscriber::Borrow` + `Frame<T>`）。类型校验的口径与边界见 §4.4：`layout_hash` 只能靠 `PortAccess::type` 在 **Build** 阶段比，运行期只比 `sizeof(T)`；没有反射/代码生成，做不到设计稿那种编译期类型化端口 |
| `ctx.ReportHealth()` | ✅ | `ContextOptions::health_timeout_ns > 0` 时 Context 为本进程每个组件建一个 Watchdog 槽，`ReportHealth()` = `Beat(slot)`。`Check()` 仍由调用方的监控线程推进（Context 不建线程） |
| `ctx.Counter()` / `Gauge()` / `Histogram()` | ✅ | 透到 `Context` 拥有的 `metrics::Registry`，注册名自动加 `"<组件名>."` 前缀（§2.1）。顺带给 `metrics.h` 补了 `Gauge`（`Set`/`Add`/`value`）——这是 [02 §14](02-api.md) 里 U-11 的那一条。导出多出的 `"gauges"` 键**只在注册过 Gauge 时出现**，没用 Gauge 的应用导出与旧版逐字节一致（`capi_runtime_test` 的既有空表 JSON 断言因此不动，C ABI 导出契约不变）；非有限值输出 `null` 而不是非法 JSON |
| 类型化端口 `Input<T>` / `Output<T>` | ✅ | `include/keel/ports.h`：`ports::InputPort<T>` / `ports::OutputPort<T>` / `ports::ComponentPorts`（`Accesses()` 生成严格清单、`BindAll()` 一次绑定）/ `ports::ChannelLoan<T>`。边界、失败分层与代价见 §4.5；测试是 `tests/ports_test.cc`（6 组 / 210 项断言） |
| `keel::Config`（参数 + 端口 + QoS 的声明式容器） | ❌ | 只补了端口这一半：`Param` 仍是"一个进程一份 ParamSet + 键名约定"，QoS/时钟也没进来。要做成设计稿里的 `Config`，还得先把"每组件参数"在部署层有声明（与 §8 末尾的理由同构） |
| `ctx.ShouldAbort()` | ⚠ 部分 | Context 一侧完整：`BindStopFlag(std::atomic<bool>*)` + `ShouldAbort()`（含 `TestShouldAbortStopsExecutor` 用真 `Executor::Run` 验证）。**但 `executor.h` 没有停止标志**，`Executor` 仍只能靠 `Step()` 返回 `false` 停；要让执行器自己提供，必须改 `Component`/`Executor` 接口（`Executor` 在 tests/examples/src 里有 8 个使用点，接口一改都要跟着动），本轮没改，代价见 §2.1 `BindStopFlag` 注释 |
| `ctx.Call()` | ✅ | 2026-12-16 接线：`deploy::ServiceSpec` 落地后（[56](56-service-spec.md)），`Build` 用 `ServiceOptionsFrom` 建 `ServiceClient`/`ServiceServer`，`Call` 只做「查绑定 → 解析超时 → 尺寸预检 → `CallEx`」。超时：显式 > Spec > **两边都 0 就拒绝**（`kNotBound`，无隐藏默认值）；权限：只有 `clients` 里的组件能调（`kNotClient`）；尺寸：请求 ≤ Spec、响应缓冲区 ≥ Spec（否则 `kTooSmall`，请求不发出）；服务端由 `Context` 建、由应用 `Poll`。**同机跨进程同步 Call 在 `deploy::Validate` 报 `E_GRAPH_CROSS_PROCESS`**，同进程仍可用。细节与状态表见 §2.5；测试 `context_call_test` |
| 每组件独立 `ParamSet` | ❌ | 一个进程一份；键名约定（`component.key`）仍靠应用 |
| 跨进程命名发现 | ⚠ 部分 | `ContextOptions.discovery` 非空时，发布端 `Register`，订阅端在租约内按名字等待。默认仍要求发布端的段先存在。发现表是 v3，见 [02 §11](02-api.md) |
| 多发布者 | ❌ | 数据面单写者，运行期没有多发布者实现。`many: true`（哪怕只有 1 个发布者）在 `deploy::Validate` 就报 `E_MANY_UNSUPPORTED`（≥ 2 个 output 且没声明 many 报 `E_MULTI_PUBLISHER`）。`Context::Build` 第一步无条件调用 `Validate`，**公共 API 没有"绕过 Validate 直接 Build"的入口**，所以 1 个发布者的 `many=true` 同样在装配前被拒；装配层另有 `E_CONTEXT_MULTI_WRITER`（> 1 个发布者）与 `E_CONTEXT_MANY_UNSUPPORTED`（many 契约守卫，正常不可达）兜底。多源请拆成多条通道 + `Merger`。YAML `merge_from` 由输出通道所属进程在 Build 期创建 Merger（[68](68-merger.md)） |
| 自定义租约 | ✅ | `ChannelSpec::lease_timeout_ns`；0 用默认 200 ms |
| `Header` / 时钟域 / 每消息时间戳 | ❌ | 载荷就是线格式本身（§4.3），没有消息头；时间戳靠载荷里的字段 |

类型化端口（§4.5）后来补上了，但它**不是**在部署图里加"类型化端口声明"：
`ChannelSpec::type` 早就是线格式的权威来源，`ports.h` 只是让代码侧不必再手抄一份
`PortAccess`。`ctx.Call` 也在 2026-12-16 补上了（`ServiceSpec` 落地后）。现在还需要
部署层先扩声明的只剩一件：

1. 每组件 `ParamSet`：部署层没有"哪个组件声明了哪些参数键"的声明，键名约定只能靠应用。

服务侧曾经的两条边界**都已关闭**：

- 请求/响应**有**加载期线格式校验：`ServiceSpec::request_type` / `response_type` 与组件侧的
  `service_request_types` / `service_response_types` 逐字段比对（`E_SERVICE_TYPE_*`），
  运行期再由 32 B 头里的 `type_hash` 兜一道，见 [65](65-service-type.md)；
- 服务调用**已进依赖图**：`clients` / `server` 经 `graph.h` 的 `NodeSpec::calls`
  （`BindServiceCalls`）展开成 `server -> client` 的同步边，`deploy::Validate` 对同步环报
  `E_CYCLE`、单进程 `BuildSchedule` 报 `E_GRAPH_CYCLE`。相位/周期/超时三条更严的规则，
  以及"相位顺序给不了同拍响应"这条边界，见
  [28 §3.4](28-graph.md#34-服务调用同步依赖规则比通道边更严)。

这一层现在的定位是：**部署绑定器 + 八项运行期能力**（外加 §4.5 的类型化端口作为
可选外壳），不是设计稿里那个把 QoS/健康/指标/服务/时钟全部包进来的"上下文上帝对象"。

---

## 9. 这个 Context 层值得存在吗

值得，但只在它**强制**了别处不会强制的东西时。逐条说实话：

### 9.1 它不只是把 struct 转一圈

如果 `Context` 只做 `ChannelOptionsFrom(spec)` 然后返回 `map<string, Publisher>`，
那它确实约等于一个转换函数，不值得 300 行。它真正提供的、应用自己写就必然重复或
遗漏的东西是：

1. **生命周期**：所有段的所有权集中在一个对象里，组件只拿裸指针；析构顺序、订阅
   者归还读槽、创建者 `unlink` 都不需要每个应用重写一遍。
2. **一次校验、处处一致**：`Build` 是唯一入口，图校验 + 装配能力 + 代码清单 +
   建段失败全在同一个返回值里；不会出现"某个组件自己 `Open` 时漏了 `Validate`"。
3. **按组件的访问边界**：`Publish` 只能拿 `outputs`、`Subscribe` 只能拿 `inputs`，
   跨组件/反向访问在运行期也拿不到指针。直接把 `map` 暴露出去就没有这层保护。
4. **组装顺序的单一实现**：先建全部发布段、再开订阅段；多进程启动顺序、读者槽位
   容量、单写者限制都在这一个地方处理。每个应用各写一遍，迟早各错一遍。
5. **八项能力只透一层，不重复实现**：`Loan` 就是 `Publisher::LoanSlotEx`，`Get<T>` 就是
   `Subscriber::Borrow`（加 RAII + sizeof 校验），`ReportHealth` 就是 `Watchdog::Beat`，
   `Counter`/`Gauge`/`Histogram` 就是 `Registry` 的三个 `try_emplace`，`ShouldAbort`
   就是一个原子读，`Call` 就是 `ServiceClient::CallEx`（加超时来源/权限/尺寸三条
   部署约束）。多出来的价值只有两条：**按组件划边界**（前缀、端口 ACL、服务 clients）
   和**一次装配、处处可用**（组件不用自己持有 Publisher/Watchdog/Registry/ServiceClient
   指针）。

换句话说，它的价值不在"封装"，在**把五条约束变成不可绕过的代码路径**。测试里
`TestValidateAndBuildNeverDiverge` 与 `TestTypoFailsAtBuild` 是这层存在的主要理由：
它们证明的是"错的东西装不起来"，而不是"对的东西能用"。

### 9.2 什么时候不值得

- 单进程、单通道、单组件：直接用 `Publisher::Create(ChannelOptionsFrom(spec))` 就够，
  Context 多一层 `For`/视图/清单，收益接近零。
- 只把 Context 当"通道工厂"、不声明类型、不用严格清单：这时它确实只是转一圈，
  而且运行期仍然可能拼错名字（返回 `nullptr`）。要么用严格清单，要么别声称
  "拼写错误在 Build 阶段失败"。
- 需要每组件 `ParamSet` / `Config`：仍然不提供，别指望它替代设计稿的整个应用面。
  类型化端口（`ports.h`，§4.5）是**可选外壳**：不用它，`Context` 的行为逐位不变；
  用它但不配 `Accesses()` + 严格 Build，就退化成"只多了一层类型糖"，别声称
  "类型错配在 Build 期失败"。
- 只有一条服务、单进程、服务端/客户端都在同一个源文件里：直接用 `ServiceServer` +
  `ServiceClient` 更直白，`ctx.Call` 在这一层的收益接近零。它的价值来自部署图的
  **多进程一致性**（两端从同一份 `ServiceSpec` 推导 `ServiceOptions`）和**启动时失败**
  （服务端没起/槽位满/尺寸不符在 Build 暴露，而不是第一次调用）。同进程小脚本不需要
  这两个保证，就不值得多一层。
- 想用 `Get<T>` 却不用严格清单：`Loan`/`ReportHealth`/指标照常工作，但 `Get<T>` 的
  类型校验会退化成"只比 `sizeof(T)`"（§4.4 边界 2），同尺寸换序会静默读错。要么给
  `PortAccess::type`，要么别用它。

### 9.3 更小的替代方案（为什么没选）

| 方案 | 优点 | 为什么不够 |
|---|---|---|
| 只提供 `ChannelOptionsFrom(ChannelSpec)` | 20 行，消除参数重复 | 不解决生命周期、进程过滤、访问边界、失败时机；每个应用仍要自己写 Build 流程 |
| 返回 `map<string, unique_ptr<Publisher>>` 的裸函数 | 简单、无虚函数 | 没有"组件视图"，无法按组件限制端口；`Params`/`ComponentName` 无处挂 |
| 给 `Component` 加 `Configure(Config&)`（设计稿路线） | 类型化端口、声明式 | 要改执行器接口与所有组件，且需要 `Config`/`Loan`/`Status` 一整层；本轮只补 U-05 的缺口，不重写应用面 |
| 用 `discovery.h` 注册表做运行时发现 | 订阅端不需要知道布局 | 解决的是"名字→布局"，不解决"图→装配"与加载期类型校验；两者应互补而不是替代 |

### 9.4 结论

**作为一个窄接口的部署绑定器 + 八项运行期能力，它值得存在。** 它把"同一份图 → 同一组段"
这件事从"每个应用自己保证"变成"库保证"，并用测试钉住了 `Validate` 与装配不分叉、拼写
错误在 Build 失败、同尺寸类型错配在 Build 失败、服务越权/尺寸不符在调用前拒绝这四条；
八项能力各自都只透出一层（`LoanSlotEx`/`Borrow`/`Beat`/`Registry`/`atomic<bool>`/
`CallEx`），没有一件是重新实现。
对 3 组件以上的图、跨进程部署、或任何需要"启动前拒绝坏图"的场景，这些保证的价值
远大于 900 行的维护成本。

**作为设计稿里那个 `Context`，它仍然不完整。** 2026-12-15 晚补齐了 `Loan`/
`ReportHealth`/`Counter`/`Gauge`/`Histogram`/`ShouldAbort`/`Get<T>`；之后补了类型化
端口（`ports.h`，§4.5），2026-12-16 又补了 `ctx.Call`（`ServiceSpec` 落地后）。它们都
没有改 `Component` 接口：端口是组件的普通成员，Bind 发生在执行器启动之前，所以不需要
动 `Step()` 的生命周期（这也是它没做成 `Configure(Config&)` 的原因，见 §9.3）。仍然
刻意不做的是每组件 `ParamSet`（§8），因为唯一事实来源还不存在。原列的四件事里，
①（`ServiceSpec` 的请求/响应类型声明，[65](65-service-type.md)）与 ②（服务调用进依赖图，
[28 §3.4](28-graph.md#34-服务调用同步依赖规则比通道边更严)）已在 2026-12-16/17 关闭；
剩下的顺序是：① 如果要把类型安全推到编译期，上 `idlgen` 代码生成（`ports.h` 已经把
"字段表手写"这个唯一漏洞圈在 `KEEL_WIRE_TYPE` 一行里，生成器接进来只需要替换那一行）；
② 再给 `executor.h` 加停止标志，让 `ShouldAbort` 从"约定"变成"接口"。这两件事都比
"按名字取通道"大得多，不应该塞进这个文件。

---

## 10. 复核

```bash
# 远端（Linux）构建与运行
cmake -S /tmp/keel-ctxr -B /tmp/keel-ctxr/build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/keel-ctxr/build --target context_test context_call_test ports_test metrics_test -j 4
/tmp/keel-ctxr/build/context_test
/tmp/keel-ctxr/build/context_call_test
/tmp/keel-ctxr/build/ports_test

# 全量 fast 测试（确认 metrics.h 的 Gauge 扩展没有回归）
cmake --build /tmp/keel-ctxr/build -j 4
ctest --test-dir /tmp/keel-ctxr/build -L fast --output-on-failure

# 类型化端口的编译期拒绝（预期编译失败，错误里是 KEEL_PORTS_ZERO_COPY_REASON）
g++ -std=c++17 -Iinclude -DKEEL_PORTS_SHOW_COMPILE_ERROR -fsyntax-only tests/ports_test.cc
```

测试只走公开 API（`Context`/`ComponentContext`/`ServiceServer`/`ServiceClient`/
`deploy::Validate`/`ChannelOptionsFrom`/`ServiceOptionsFrom`），不直接构造 `dp::Ring`；
`ports_test` 同样只走 `ports::*` 与 `Context`，因此它们验证的是用户实际会写的那套代码。

新增的稳定错误码（测试按 code 断言）：

| code | 层 |
|---|---|
| `E_CONTEXT_UNKNOWN_PROCESS` | Build：`process_name` 没有任何组件 |
| `E_CONTEXT_UNKNOWN_COMPONENT` | Build：访问清单里的组件名不存在 |
| `E_CONTEXT_UNKNOWN_CHANNEL` | Build：访问清单里的通道名不在 `channels` |
| `E_CONTEXT_PORT_DIRECTION` | Build：访问方向与图里的 `inputs`/`outputs` 不符 |
| `E_CONTEXT_DUPLICATE_ACCESS` | Build：同一组件/通道/方向重复登记 |
| `E_CONTEXT_MISSING_ACCESS` | Build：严格模式下清单漏了图里的端口 |
| `E_CONTEXT_MULTI_WRITER` | Build：一条通道有多个发布者（数据面单写者）。部署层已先用 `E_MULTI_PUBLISHER` / `E_MANY_UNSUPPORTED` 拦过；Build 又无条件调用 `Validate`，所以它**不会单独构成新的拒绝**，只作为装配层的最后一道防线保留（`many=true` + ≥ 2 个发布者时可能叠在 `E_MANY_UNSUPPORTED` 之后） |
| `E_CONTEXT_MANY_UNSUPPORTED` | Build：`channel.many == true` 的**契约守卫**。正常路径由 `deploy::Validate` 的 `E_MANY_UNSUPPORTED` 拒绝，不会出现这条；只有部署层的 many 规则回归/被删掉时才可达 |
| `E_CONTEXT_SUBSCRIBER_CAPACITY` | Build：实际订阅组件数 > `subscribers` |
| `E_CONTEXT_PUBLISHER_CREATE` | Build：建发布段失败（同名段已存在等） |
| `E_CONTEXT_SUBSCRIBER_OPEN` | Build：打开订阅段失败（段不存在/布局不符） |
| `E_CONTEXT_SERVICE_SERVER_CREATE` | Build：本进程的服务端创建失败（同名服务端已在跑 / resp 段或信号量创建失败） |
| `E_CONTEXT_SERVICE_CLIENT_OPEN` | Build：本进程的客户端 Open 失败（服务端进程还没 Build / 槽位满 / 残留段布局不符） |
| `E_CONTEXT_TYPE_INVALID` | Build：`PortAccess::type` 的 TypeDesc 自身不自洽（layout_hash 过期、字段越界/重叠/重复） |
| `E_CONTEXT_TYPE_UNDECLARED` | Build：清单声明了类型，但通道没有声明 `ChannelSpec::type`，没有可比对的对象 |
| `E_CONTEXT_TYPE_MISMATCH` | Build：清单声明的 layout_hash/size 与通道声明的线格式不一致（同尺寸、字段换序也会命中） |

图级错误码（`E_TYPE_*`/`E_INVALID_PAYLOAD`/`E_INVALID_HISTORY` 等）在
[deployment.h](../include/keel/deployment.h) 文件头统一维护，Context 不复制。
