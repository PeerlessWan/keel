# 56 · 部署层的服务声明（ServiceSpec）

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-23。
> 入口：`include/keel/deployment.h`（`ServiceSpec` / `Validate` / `MatchServiceChannel`）、
> `include/keel/budget.h`（`Compute` / `Check` 的 `ServiceCost`）。
> 测试：`tests/service_spec_test.cc`（`ctest -R service_spec_test`；`--dump` 打印本文 §4.2
> 引用的诊断原文）。相关：[27 Context](27-context.md)（`ctx.Call()` 已接线，见该文 §2.5/§8）、
> [02 API](02-api.md)、[15 数据面规格](15-datapath-spec.md)（段的字节布局）、
> [23 API 参考](23-api-reference.md)（生成物，改签名要重跑生成器）。

---

## 1. 为什么需要这一层

`include/keel/service.h` 的服务模型是"**每个客户端槽位一对通道**"：

```
客户端 i  --Publish-->  svc.<name>.req.<i>   --Read-->  服务端
服务端    --Publish-->  svc.<name>.resp.<i>  --Read-->  客户端 i
唤醒     （内核命名信号量） svc.<name>.wake.<i>，每个槽位一个
```

这套布局由 `ServiceOptions` 的四个数决定：`name`（派生通道名）、`request_bytes` /
`response_bytes`（槽大小）、`max_clients`（槽位数 = 段条数）。也就是说，**这四个数
是部署参数，不是代码参数**——但它们是 `ServiceOptions` 的字段，只能由应用手写。

在把服务声明加进 `GraphSpec` 之前，手写 `ServiceOptions` 有三个具体后果：

| 后果 | 具体表现 |
|---|---|
| 加载期看不见服务 | `Validate` 不知道有服务，服务段不进内存池核算；`E_POOL_TOO_SMALL` 系统性低估，进程启动到一半 `Publisher::Create` 失败（`O_EXCL` 建段失败不会回滚已建的段） |
| 装配层没有来源 | `Context::Build` 推不出 `ServiceOptions`，`ctx.Call()` 做不出来（`context.h` 的"未实现"清单第一条） |
| 错误码够不着 | 服务通道不在 `channels` 里，`E_INVALID_PAYLOAD` / `E_INVALID_HISTORY` / `E_TYPE_*` / `E_MULTI_PUBLISHER` 这些**在服务段上同样成立**的检查全部不生效 |

结论：服务必须是部署层的一等公民，与 `ChannelSpec` / `ComponentSpec` 平级。

```cpp
struct ServiceSpec {
    std::string name;                  // 服务名
    std::string server;                // 提供者组件名；空 = 没声明（E_SERVICE_NO_SERVER）
    std::vector<std::string> clients;  // 消费者组件名（允许重复，按去重后的个数算槽位）
    size_t request_bytes = 0;          // 单次请求最大载荷
    size_t response_bytes = 0;         // 单次响应最大载荷
    size_t max_clients = 1;            // 同时可用的客户端数，即 req/resp 槽位对数
    uint64_t timeout_ns = 0;           // 0 = 必须由调用方显式给
    TypeId request_type;               // 请求线格式（可选，2026-12 补；见 docs/65）
    TypeId response_type;              // 响应线格式（可选）
};
```

> `request_type` / `response_type` 落地后，本文 §2.1 的字段表与 §6 的"还没做的"
> 有增量；线格式、校验时机与错误语义见 [65 服务载荷的类型标识](65-service-type.md)。

---

## 2. 字段决策

### 2.1 字段与 `ServiceOptions` 的对应

| `ServiceSpec` | `ServiceOptions` | 默认值 | 校验 | 理由 |
|---|---|---|---|---|
| `name` | `name` | 空 | 空 / 超 96 B → `E_SERVICE_OPTIONS_INVALID` | 服务模块 `ValidOptions` 直接拒绝这两种；名字要拼进 `svc.<name>.req.<i>` |
| `server` | —— | 空 | 空 / 组件不存在 → `E_SERVICE_NO_SERVER` | 部署层独有：谁建服务端 |
| `clients` | —— | 空 | 组件不存在 → `E_SERVICE_UNKNOWN_CLIENT`；去重后个数 > `max_clients` → `E_SERVICE_TOO_MANY_CLIENTS` | 部署层独有：谁调用 |
| `request_bytes` | `request_bytes` | **0** | 0 → `E_SERVICE_ZERO_SIZE`；> 1 MiB → `E_SERVICE_OPTIONS_INVALID` | 见 2.2 |
| `response_bytes` | `response_bytes` | **0** | 同上 | 同上 |
| `max_clients` | `max_clients` | **1** | `0` 或 `> 64` → `E_SERVICE_OPTIONS_INVALID` | 见 2.3 |
| `timeout_ns` | —— | **0** | 0 → `W_SERVICE_TIMEOUT_DEFAULT`（警告，不是错误） | 见 2.4 |
| `request_type` | `request_type` | 空（不校验） | 部分填写 → `E_SERVICE_TYPE_INVALID`；`size != request_bytes` → `E_SERVICE_TYPE_SIZE_MISMATCH` | 见 [65 §6](65-service-type.md) |
| `response_type` | `response_type` | 空（不校验） | 同上（响应方向） | 同上 |

### 2.2 为什么槽大小默认 0 而不是 64

`ServiceOptions` 的默认是 64 B。部署层刻意不继承：默认 64 会让"忘了填"变成
"悄悄用了 64 B、上线截断响应"——而 `CallStatus::kTooSmall` / `kTruncated` 是**运行期**
才看到的信号。默认 0 则必定在加载期报 `E_SERVICE_ZERO_SIZE`：

```
ERROR E_SERVICE_ZERO_SIZE: 服务 "pose" 的 request_bytes=0 非法：服务模块建不出零尺寸的请求槽位
```

零尺寸槽位建不出段（`service_detail::ValidOptions` 要求 `request_bytes > 0`），所以
这里报错不是保守，是**必然失败**的提前。

### 2.3 为什么 `max_clients` 默认 1（服务模块默认 4）

部署层不替应用猜并发：`max_clients` 直接决定段条数（2 × max_clients）与共享内存占用。
默认 1 的效果是"声明了几个客户端就必须写几个槽位"——多一个客户端立刻在加载期报错：

```
ERROR E_SERVICE_TOO_MANY_CLIENTS: 服务 "pose" 声明了 3 个客户端（planner、actuator、lidar），但 max_clients=2：每个客户端独占一对 req/resp 槽位，第 3 个客户端的 Open 必然失败（返回 nullopt）
```

反过来，`clients` 少于 `max_clients` 是**合法**的：多出来的槽位留给运行期才出现的
客户端（服务模块的槽位分配本来就是先到先得）。加载期不强制"声明满"。

`clients` 里的重复项按去重计：`{"planner", "planner"}` 只占一个槽位，不会误报
`E_SERVICE_TOO_MANY_CLIENTS`。

### 2.4 `timeout_ns` 没有"合理默认值"

设计稿要求调用方必须显式声明超时。0 表示**没声明**：

- 加载期给 `W_SERVICE_TIMEOUT_DEFAULT` 警告（不是错误——调用方仍可以显式传参）；
- 运行期 `ctx.Call()` 若也没收到显式超时，直接拒绝（`ContextCallResult::Status::kNotBound`
  + `LastError()` 诊断），而不是悄悄拿一个没人审过的数字当超时。`service.h` 的
  `Call()` 自身仍有 `= 100000000ull` 的默认实参（100 ms），但 `ctx.Call()` 走的是
  `CallEx()` 且**只在两个来源都非 0 时**才调用；部署层的 0 被显式转成拒绝，警告不是噪音。

### 2.5 为什么 `server` 是 `std::string` 而不是 `const char*`

`GraphSpec` 是会被复制、会被配置解析器逐项填写的值对象。裸指针在这里等于要求调用方
保证生命周期——`spec.server = name.c_str()` 悬垂之后 `Validate` 读到的是垃圾（甚至
崩溃），而这类 bug 只在某一版优化下出现。`std::optional<std::string>` 也能表达"未
声明"，但**空串与未设置在语义上本来就是同一件事**：都没指向任何组件，同一个错误码
（`E_SERVICE_NO_SERVER`），没必要为它多一个状态。

### 2.6 刻意不暴露的字段

| `ServiceOptions` 字段 | 为什么不进部署层 |
|---|---|
| `depth`（默认 8） | 服务通道的槽位数不是部署决策（部署层只关心"占多少段"）。用 `kServiceChannelDepth = 8` 与之对齐，`service_spec_test` 用 `static_assert` + 行为探针钉住 |
| `client_idle_ns`（默认 2 s） | 客户端异常退出后多久能重连是运行期策略，不影响预算与校验 |
| 租约（内部固定 5 s） | 同上 |

三个值的对齐不是"抄一份就算"：`deployment.h` 把服务模块的硬上限复制了一份（它不能
`#include service.h`——那会把 `channel.h` / PAL 拖进只想要段布局的离线环境），所以
`tests/service_spec_test.cc` 用 `static_assert` 钉 `kServiceHeaderBytes` /
`kMaxServiceClients` / `kMaxServicePayloadBytes`，用行为探针钉名字上限 96 B 与
`depth` 默认值。任何一边改了而另一边没跟上，**测试编译/断言就失败**，不会变成"悄悄
算错预算"。

---

## 3. 通道名、段名与撞名

### 3.1 派生名

| 对象 | 名字 | 建段方 |
|---|---|---|
| 请求通道 | `svc.<name>.req.<i>`，`i ∈ [0, max_clients)` | **客户端** `Publisher::Create`（抢占即槽位分配） |
| 响应通道 | `svc.<name>.resp.<i>` | **服务端** `Publisher::Create`（`ServiceServer::Create` 建满 `max_clients` 条） |
| 唤醒信号量 | `svc.<name>.wake.<i>` | 服务端 `pal::Notifier::Create`；`/dev/shm/sem.*` 命名空间 |

`deployment.h` 的 `ServiceChannelName(name, kind, slot)` 与 `service.h` 的
`ReqChannel` / `RespChannel` **逐字一致**（`service_spec_test` 直接比对
`service_detail::ReqChannel(...).name`）。

### 3.2 撞名为什么必须按"规范化后的名字"判

服务通道与普通通道共用同一个 `/dev/shm` 段命名空间。通道 `foo` 的段名是
`keel.ch.foo`（`channel.h` 的 `detail::SegmentName`），而 PAL 在 `shm_open` 之前会
做规范化（`src/pal/shm_posix.cc` 的 `Sanitize`）：

- 去掉前导 `/`：`"foo"`、`"/foo"`、`"//foo"` 落到同一段；
- 内部的 `/` 改写成 `'.'`：`"keel.ch.sensor/imu"` → `"keel.ch.sensor.imu"`。

于是 `svc/pose/req/0`、`svc.pose.req.0` 与 `keel.ch.svc.pose.req.0`（作为通道名时）
落到**同一个段** `/keel.ch.svc.pose.req.0`。两个 `Create` 里必有一个 `O_EXCL` 失败。

`MatchServiceChannel(channel_name, service)` 因此先规范化再比前缀 `svc.<name>.`，
然后只认 `req.<digits>` / `resp.<digits>`，且 `slot < max_clients`。

| 输入 | 判定 | 为什么 |
|---|---|---|
| `svc.pose.req.0` | 匹配（req/0） | 就是派生名 |
| `/svc/pose/req/1` | 匹配（req/1） | PAL 规范化后同名 |
| `svc.pose.req.4`（`max_clients=4`） | **不**匹配 | 槽位 4 不在 `[0, max_clients)`，服务不会建它 |
| `svc.pose.req.00` | **不**匹配 | 前导零不是派生名（`to_string` 不会产生 `00`），段名不同，误报会让能跑的图拒绝启动 |
| `svc.pose.wake.0` | **不**匹配 | 唤醒是命名信号量，不在段命名空间里 |
| `svc.poser.req.0` | **不**匹配 | 前缀是 `svc.pose.`，不是 `svc.poser`（点号在分隔符里） |
| `keel.ch.svc.pose.req.0` | **不**匹配 | 这是**段名**，不是通道名；通道名里再带 `keel.ch.` 前缀反而落到别的段 |

撞名的诊断会指名道姓给出段名与槽位号：

```
ERROR E_SERVICE_NAME_COLLIDES_CHANNEL: 通道 "svc.pose.req.1" 与服务 "pose" 的第 1 号请求通道 "svc.pose.req.1" 同名：两者是同一个共享内存段 "/keel.ch.svc.pose.req.1"（PAL 会把 '/' 改写成 '.'，所以写法不同也可能撞），两个 Create 里必然有一个失败（O_EXCL）。请给普通通道改名——svc.<服务名>.{req,resp}.<槽位> 是服务模块保留的名字
```

### 3.3 一条服务在 `/dev/shm` 里到底占什么

`max_clients = 2` 的一条服务：

| 段 / 对象 | 条数 | 建段方 | 预算里怎么算 |
|---|---|---|---|
| `svc.<name>.resp.<i>` | 2 | 服务端 | 计入服务端所在进程（`E_POOL_TOO_SMALL`）/ 全图（`budget.h`） |
| `svc.<name>.req.<i>` | 2 | 客户端（每个客户端组件 1 条） | 计入客户端所在进程 / 全图 |
| `svc.<name>.wake.<i>` | 2 | 服务端 | 内核对象，**不建模**（见 `budget.h` 文件头的"没有覆盖的开销"） |

服务端 / 客户端"反向打开"的那些段（服务端 `Subscriber::Open` 请求段、客户端
`Subscriber::Open` 响应段）只是映射已存在的段，**不新增分配**，不重复计费。

---

## 4. 校验项

### 4.1 错误码表

| 稳定码 | 级别 | 触发条件 |
|---|---|---|
| `E_SERVICE_NO_SERVER` | error | `server` 为空，或引用了不存在的组件 |
| `E_SERVICE_DUPLICATE` | error | 服务重名（按**规范化后**的名字判，`pose/imu` 与 `pose.imu` 也算重名） |
| `E_SERVICE_ZERO_SIZE` | error | `request_bytes == 0` 或 `response_bytes == 0` |
| `E_SERVICE_TOO_MANY_CLIENTS` | error | 去重后的 `clients.size() > max_clients` |
| `E_SERVICE_UNKNOWN_CLIENT` | error | `clients` 引用了不存在的组件（含空组件名） |
| `E_SERVICE_NAME_COLLIDES_CHANNEL` | error | 普通通道名与某条服务派生出的 req/resp 通道名指向同一个段 |
| `E_SERVICE_OPTIONS_INVALID` | error | 名字为空 / 超 96 B、`max_clients` 为 0 或 > 64、载荷 > 1 MiB |
| `W_SERVICE_TIMEOUT_DEFAULT` | warning | `timeout_ns == 0` |

全部沿用 `deploy::Diagnostic` 的形态（`level` + 稳定 `code` + 可读 `message`），
`HasError()` 为真即拒绝启动。诊断里一定带具体服务名；引用类错误还会带可用组件列表。

### 4.2 真实输出

以下由 `tests/service_spec_test.cc --dump` 生成（每张夹具图只比"合法图"改一处，
所以多出来的那条诊断一定是被改的那一处造成的）。每条服务错误都同时带一条
`W_SERVICE_TIMEOUT_DEFAULT` 是因为夹具里的 `status` 服务没声明超时。

**合法图（两条服务）**只有一条警告：

```
WARNING W_SERVICE_TIMEOUT_DEFAULT: 服务 "status" 的 timeout_ns=0：部署图没有给默认超时，每次 Call 都必须显式传 timeout_ns，否则调用会被拒绝（kCallBadArgument）
```

**`E_SERVICE_NO_SERVER`**（没声明 / 引用不存在）：

```
ERROR E_SERVICE_NO_SERVER: 服务 "pose" 没有声明 server（提供者组件名）：Context::Build 不知道谁该建服务端，客户端也永远等不到响应
ERROR E_SERVICE_NO_SERVER: 服务 "pose" 的 server 引用了不存在的组件 "trackr"；可用组件：lidar、tracker、planner、actuator
```

**`E_SERVICE_DUPLICATE`**（同名 / 规范化后同名）：

```
ERROR E_SERVICE_DUPLICATE: 服务 "pose" 与第 1 项 "pose" 重名；一个服务名只能声明一次，服务通道名在 /dev/shm 里是同一批段（svc.<name>.req.<i>）
ERROR E_SERVICE_DUPLICATE: 服务 "pose.imu" 与第 1 项 "pose/imu" 重名（PAL 把 '/' 改写成 '.'，两者规范化后都是 "pose.imu"，派生出的段名完全一样）；一个服务名只能声明一次，服务通道名在 /dev/shm 里是同一批段（svc.<name>.req.<i>）
```

**`E_SERVICE_ZERO_SIZE`**（请求 / 响应）：

```
ERROR E_SERVICE_ZERO_SIZE: 服务 "pose" 的 request_bytes=0 非法：服务模块建不出零尺寸的请求槽位
ERROR E_SERVICE_ZERO_SIZE: 服务 "pose" 的 response_bytes=0 非法：服务模块建不出零尺寸的响应槽位
```

**`E_SERVICE_TOO_MANY_CLIENTS`**：

```
ERROR E_SERVICE_TOO_MANY_CLIENTS: 服务 "pose" 声明了 3 个客户端（planner、actuator、lidar），但 max_clients=2：每个客户端独占一对 req/resp 槽位，第 3 个客户端的 Open 必然失败（返回 nullopt）
```

**`E_SERVICE_UNKNOWN_CLIENT`**：

```
ERROR E_SERVICE_UNKNOWN_CLIENT: 服务 "pose" 的客户端 "planer" 不在部署图的组件里；可用组件：lidar、tracker、planner、actuator
ERROR E_SERVICE_UNKNOWN_CLIENT: 服务 "pose" 的 clients 里有空组件名：空名字不指向任何组件
```

**`E_SERVICE_NAME_COLLIDES_CHANNEL`**：见 §3.2。

**服务段进内存池（`E_POOL_TOO_SMALL`）**：池子只差 1 B 就报，且能看出是哪一段：

```
ERROR E_POOL_TOO_SMALL: 进程 "p" 声明的内存池 35071 B 不足：需要 35072 B（服务 "cfg" 的 1 条响应段 × 17408 B = 17408 B、服务 "cfg" 的客户端 "cli" 建 1 条请求段 = 17664 B）
```

服务端与客户端分属两个进程时，段按"谁建算谁的"分摊：

```
ERROR E_POOL_TOO_SMALL: 进程 "p" 声明的内存池 17407 B 不足：需要 17408 B（服务 "cfg" 的 1 条响应段 × 17408 B = 17408 B）
ERROR E_POOL_TOO_SMALL: 进程 "q" 声明的内存池 17663 B 不足：需要 17664 B（服务 "cfg" 的客户端 "cli" 建 1 条请求段 = 17664 B）
```

---

### 4.3 服务调用进调度图：方向性约束（2026-12-16 补）

`server` / `clients` 不只是"谁建服务端"，它们**产生一条依赖边**：

```
通道边：publisher ──async──> consumer        （上游先跑；下游读上一帧也合法）
服务边：server    ──sync───> client          （Call() 阻塞，服务端必须先完成本拍）
```

方向容易写反，而写反的后果完全不同：服务边是 `server -> client`，与"谁调用谁"**相反**。
`deploy::Validate` 把两类边放进**同一张**图做环检测（`E_CYCLE`），所以
`A --service--> B` 加上 `B --channel--> A` 现在会被拒绝——在服务边接进图之前，这是
`E_CYCLE` 看不见的一类真实环。

#### 教材：这个仓库自己的示例图错过了什么

`examples/full_stack.yaml` 原先是这么写的：

```yaml
components:
  - {name: camera,   process: perception, period_ms: 40, outputs: [frames]}
  - {name: detector, process: perception, period_ms: 5,  inputs: [frames], outputs: [tracks]}
services:
  - {name: roi_hint, server: detector, clients: [camera]}
```

读起来很自然：camera 每拍（25 Hz）问 detector（200 Hz）要一个 ROI 提示。但把它翻译成
边就露馅了：

| 边 | 来自 | 要求 |
|---|---|---|
| `camera -> detector` | `frames` 通道 | camera 先跑，detector 才能读到本拍的帧 |
| `detector -> camera` | `roi_hint` 服务（server=detector，client=camera） | detector 必须先跑完，camera 的 `Call()` 才可能拿到响应 |

两条边方向相反 ⇒ 相位无解 ⇒ `E_CYCLE`。这**不是配置笔误**，是"上游同步调用下游"这个
模式在相位调度里的固有矛盾：

- `Call()` 阻塞要求**被调方本拍先跑完**；
- 数据流要求**上游本拍先跑完**；
- 上游想调下游，就同时要求"下游先于上游"和"上游先于下游"。

`Validate` 的诊断会把这一点写出来（含"三条出路"）：

```
ERROR E_CYCLE: 检测到同步调度环：camera -> detector -> camera；其中同步服务调用边：detector --service--> camera。注意方向：服务边是 server -> client（服务端必须先完成本拍），而通道边是 publisher -> consumer。所以"上游组件同步调用下游组件的服务"（想在同拍内问下游要一个结果）在相位调度里**不可能成立**……三条出路：① 反过来——由下游查询上游（服务端在上游）；② 改成异步请求/响应通道对（本拍发、下一拍读，控制环通常这样写）；③ 把这次调用移到实时环之外（配置/状态类服务由非实时线程调用）；同帧内互相依赖无解，必须打断其中一条边（服务调用是阻塞的：调用方会在自己的 Step 里一直等到超时）
```

三条出路各自的代价：

| 出路 | 例子 | 代价 |
|---|---|---|
| ① 下游查询上游 | `tracker` 每拍查 `detector` 的 `roi_hint` | 最省事，但语义被反转："谁需要信息"变成"谁持有信息"必须在上游；上游没有的信息就表达不了 |
| ② 异步请求/响应通道对 | camera 本拍发 `hint_req`，下一拍读 `hint_resp` | 延迟至少一拍，但**不阻塞**、不坏相位；控制环里的"问一句"通常就该这样写 |
| ③ 移出实时环 | 配置/状态类服务由非实时线程调 | 实时拍里没有阻塞点，代价是结果不能在本拍用 |

示例图因此改成 ①：`roi_hint` 的 `clients` 从 `[camera, tracker]` 改成 `[tracker]`
（下游查询上游）。`tests/service_spec_test.cc` 的基线夹具同理：`status` 的 `server`
从 `actuator` 改成 `tracker`——原先那条 `planner` 调 `actuator` 的服务与
`planner --cmd--> actuator` 正好反向，是一张**一直存在、但没人检查**的同拍环。
两处都是**修规格**，不是绕开检查：它们原先就是错的，只是没有一层去看它。

#### 相位顺序能给什么、不能给什么

这条边界比方向本身更容易被误解：

| 问题 | 答案 |
|---|---|
| 相位顺序能保证"服务端本拍的**状态更新**发生在调用之前"吗？ | **能**。`depth[server] < depth[client]` 就是这件事 |
| 能保证"响应在同一拍内返回"吗？ | **不能**。单线程执行器里调用方阻塞时服务端不可能被调度；响应只能来自 tick **之外**的线程（`service.h` 的 `Poll()` 由应用或 `runtime.h` 的 poll 线程驱动，后者每进程一条、100 µs 轮询） |
| 服务调用的延迟由什么决定？ | 由**服务线程的轮询周期**决定，不由相位差决定。相位只决定"读到的状态是哪一拍的" |

推论（这是这张图最容易被误用的地方）：**单线程 `GraphRunner` 里做同进程同步服务调用必然
超时**——没有第二条线程能应答。要么给它配一条服务线程，要么别在这个执行器里调服务。
`runtime.h`（`keel-run`）用的是"独立 poll 线程 + 每组件一条调度线程"，所以示例图能跑；
但"能跑"不等于"相位成立"，两者是两套保证。

#### 那服务调用该不该进实时数据面

**不该进"每个拍都要走的强实时路径"**，理由不是风格而是结构：

1. **它把线程调度引入拍内时间**。`Call()` 的返回时刻由另一条线程（poll 线程或对端进程）
   决定，不在这条拍的可控预算里；而整棵树的其余部分（相位、harmonic 周期、`gcd` 基准拍）
   都是为了把拍内时间变成静态可算的量。
2. **它的最坏情况没有上界**，只有 `timeout_ns`。一个 40 ms 控制环里放一次"最坏 2 ms"的
   调用，意味着最坏一拍里 5% 的时间不受自己控制；超时还会把整拍推过 deadline，下游读到
   旧帧——这正是 `E_GRAPH_SERVICE_TIMEOUT` 挡的那件事。
3. **方向约束会污染数据流方向**。本节的反例说明：只要一个实时组件想"问下游一句"，整张图
   的相位就无解。而上游问下游恰恰是"请求-响应"最常见的方向。

边界建议：

| 用途 | 该不该用 `ctx.Call()` |
|---|---|
| 控制环里每拍都要的输入（传感器数据、上游结果） | **不该**。走通道：异步、可预测、有 `history` 与 LET 语义 |
| 请求/响应式的"问一句"（ROI 提示、参数查询、状态上报） | **不该**在实时拍里同步做。用 req/resp 通道对分成两拍，或放到非实时线程 |
| 启动/配置/诊断（参数下发、能力查询、健康探活） | 该。它们不在拍内，`Call()` 的阻塞语义刚好合适 |

一句话：**`ctx.Call()` 是好用的"进程内 RPC"，但这个运行时的实时性质来自"异步环 + 静态
相位"，两者放在同一个 `Step()` 里只会互相拆台。** 服务调用应该待在实时环**之外**，或者
只出现在"下游查询上游"这种恰好与数据流同向的位置。

---

## 5. 预算怎么算

### 5.1 公式

一条服务占 `2 × max_clients` 条段（`budget.h` 的 `ResourceBudget::ServiceCost`）：

```
service.segment_bytes = max_clients × ReqSegment + max_clients × RespSegment
service.segments      = 2 × max_clients                     // 段条数（槽位全满）
```

单条段字节数**不自己乘**，直接走数据面的布局公式
（`deploy::ServiceChannelSegmentBytes` → `dp::Ring::RequiredBytes`），与服务模块
`Publisher::Create` 建段时是同一个函数：

```
段 = 头页(4096)                                  // RingHeader，kHeaderSize=128 预留一页
   + 读者页(3 × 4096)                            // 1 个应用读者 + kDebugReaderSlots(2)
   + 槽位标记(depth × 64)                        // 每个槽位一个 64 B mark
   + depth × (32 B 头 + 载荷)                    // ReqHeader / RespHeader 共 32 B
   然后整体按 64 B 对齐
```

`depth` 固定为 `kServiceChannelDepth = 8`（服务模块的默认值，必须是 2 的幂）；
读者页是 4 KB 一页，应用订阅者之外固定再留 2 页给监视器。小载荷的服务段里，
固定开销占了绝大多数——见 5.2。

### 5.2 手算示例（`service_spec_test` 断言的同一组数）

两条服务：`pose`（64/32 B，`max_clients=2`）、`status`（128/16 B，`max_clients=1`）。

`depth=8`，1 个应用读者 + 2 个调试读者：`4096 + 3×4096 = 16384`，`16384 + 8×64 = 16896` 是载荷起点。

| 段 | 槽大小 | 载荷区 | 段字节 |
|---|---|---|---|
| `pose` req | 32+64 = 96 | 8×96 = 768 | 16896+768 = **17664** |
| `pose` resp | 32+32 = 64 | 8×64 = 512 | 16896+512 = **17408** |
| `status` req | 32+128 = 160 | 8×160 = 1280 | 16896+1280 = **18176** |
| `status` resp | 32+16 = 48 | 8×48 = 384 | 16896+384 = **17280** |

| 服务 | 段条数 | 合计字节 |
|---|---|---|
| `pose` | 2 × 2 = 4 | 2×17664 + 2×17408 = **70144** |
| `status` | 2 × 1 = 2 | 18176 + 17280 = **35456** |

注意 `17408 - 512 = 16896`：一条 32 B 响应的段里**只有 512 B 是载荷**，其余
16896 B 是头页 + 三个读者页 + 槽位标记。这正是 `budget.h` 文件头那条"读者页可能远大于
载荷"的实测版：想省共享内存，先减 `max_clients`，再去调小 `response_bytes`。

`budget.h` 的 `payload_bytes` 只拆载荷那一层（`depth × (32+载荷)`），固定开销留在
`segment_bytes - payload_bytes` 里：`pose` 的载荷 2×8×96 + 2×8×64 = 2560 B，
而段合计 70144 B。同一张两服务图的通道段是 51584 B（scan 17664 + track 17152 + cmd 16768），
服务段 70144 + 35456，`total_segment_bytes = 157184`，`total_payload_bytes = 5888`。

### 5.3 与 `E_POOL_TOO_SMALL` 的口径差异（有意为之）

两处都算服务段，但**口径不同**，不是漏算：

| 场景 | `budget.h`（全图预算） | `E_POOL_TOO_SMALL`（每进程池） |
|---|---|---|
| 条数 | `2 × max_clients`（**槽位全满**的最坏情况） | 服务端进程 `max_clients` 条响应段；每个**在 `clients` 里声明**的客户端组件 1 条请求段 |
| 目的 | 容量规划：这张图最多要多少 | 校验：这个进程**真的会建**多少 |

`max_clients=4` 而只声明 1 个客户端时：预算按 8 条段收，池子校验只收 5 条
（4 响应 + 1 请求）。差额是"运行期才出现、不在部署图里的客户端"——它们各自在**自己
的进程**里建请求段，加载期无从得知，只能在那个进程的池子里留余量。部署图里声明满
客户端时两者相等（`clients.size() == max_clients`）。

重名服务在两边都只算一次（`E_SERVICE_DUPLICATE` 已拒绝；同一批段只有一份分配），
去重键都是**规范化后**的服务名。

---

## 6. 还没做的（以及刚补上的）

按"不假装有"的惯例，明确记下来：表里标 **已接线 / 已支持 / 已进依赖图** 的几行是
**已经补掉的**，留在表里是为了让"当初缺什么"与"现在有什么"对得上；其余行仍是缺口。

| 缺什么 | 现状 / 影响 |
|---|---|
| `Context::Build` 消费 `graph.services` | **已接线（2026-12-16）**：Build 用 `ServiceOptionsFrom` 建服务端（本进程是 `server` 时）与客户端（`clients` 中属于本进程的每个组件各一个槽位），`ctx.Call()` / `Context::service_server()` 使用它们。语义与状态表见 [27 §2.5](27-context.md#25-服务调用ctxcall2026-12-16) |
| 服务载荷的类型声明 | **已支持（2026-12-16）**：`ServiceSpec::request_type/response_type` + `ComponentSpec::service_request_types/service_response_types`，加载期 `E_SERVICE_TYPE_*`、运行期 `type_hash`。线格式因此从 v1 升到 v2（头仍是 32 B，`sent_ns` 让位给 `type_hash`），见 [65](65-service-type.md) |
| 唤醒信号量的资源核算 | 内核对象（`sem.*`），`budget.h` 文件头已声明不建模 |
| 服务调用对调度图的影响 | **已进依赖图（2026-12-16 补）**：`clients` / `server` 经 `graph.h` 的 `NodeSpec::calls`（`BindServiceCalls`）展开成 `server -> client` 同步边，与通道边放同一张图做环检测——`deploy::Validate` 报 `E_CYCLE`，单进程 `BuildSchedule` 报 `E_GRAPH_CYCLE`。周期整除（`E_GRAPH_SERVICE_PERIOD`）和超时上限（`E_GRAPH_SERVICE_TIMEOUT`）在 `Validate` 里也会报。相位「服务端严格更早」仍只在 `BuildSchedule`。边界见 [28 §3.4](28-graph.md#34-服务调用同步依赖规则比通道边更严) |
| 全局段数上限 | 每条服务各自 ≤ 64 个槽位，但图里能有任意多条服务；总段数没有上限校验（靠 `process_pool_bytes` 兜） |
| 同机跨进程同步 Call | **已拒绝（2026-12-23）**：`deploy::Validate` 扫描 client/server 进程，不同进程报 `E_GRAPH_CROSS_PROCESS`。同进程同步调用仍可用。跨进程请改异步请求/响应通道对 |

---

## 7. 验证

`tests/service_spec_test.cc`（159 项检查，`ctest -R service_spec_test`）：

| 用例 | 断言点 |
|---|---|
| 常量对齐 | 4 个 `static_assert` 钉住头字节 / 客户端上限 / 载荷上限；行为探针钉住名字上限 96 B、`depth`、`max_clients`；派生名与 `ReqChannel`/`RespChannel` 逐字相等；槽大小含 32 B 头 |
| 合法两服务图 | 零 error、恰好一条 `W_SERVICE_TIMEOUT_DEFAULT`；段字节与 §5.2 的手算逐项相等；`total_segment_bytes = 157184`、`total_payload_bytes = 5888`；`Check(budget, total)` 通过、`total-1` 报 `memory` 且点名服务占用 |
| 七个错误码 | 每个码各一张夹具图，断言"恰好出现一次 + 级别正确 + message 含具体名字/数字" |
| 撞名 | `svc.pose.req.1` 与 `svc/pose/resp/0` 都报错；`svc.pose.req.2`、`svc.pose.req.00`、`svc.pose.wake.0`、`svc.poser.req.0` 等六个近似名不误报 |
| 内存池 | 只差 1 B 就报；同步 RPC 必须同进程，拆到两个进程报 `E_GRAPH_CROSS_PROCESS`；`clients` 少于 `max_clients` 合法；重复客户端名去重 |
| 预算去重 | 同名与规范化后同名的服务各只算一次（`35072 B`，不是 `70144 B`） |
| `MatchServiceChannel` | 16 个边界输入（含前导零、溢出、`wake`、段名本身） |

实测（x86-64，Release，`-Wall -Wextra -Werror` 零警告）：

```
$ ctest --test-dir build -j 4
100% tests passed, 0 tests failed out of 52
```

`service_spec_test` 单独跑：`全部 159 项检查通过`。

> 上面这个 `out of 52` 是**当时的全树快照**（本篇写作时）。全树测试数随
> `keel_add_test` 增减（`bash scripts/build_linux.sh --list` 是唯一实时口径，见
> [57 §4](57-test-calibration.md) 的数量对账）；引用时不要把 52 当成"当前测试数"——
> 它只说明"那一刻全绿"。

---

## 8. 已知限制与陷阱

1. **服务必须先起**。`service.h` 的模型要求服务端先建好 `resp` 段与信号量，客户端
   `Open` 才能成功；部署层把"谁是服务端"变成静态可读的 `server` 字段，但不改变
   启动顺序——它仍然由部署脚本/进程启动顺序决定。
2. **`max_clients` 是硬上限，不是提示**。`ServiceClient::Open` 在第 `max_clients+1`
   个客户端上返回 `nullopt`，且**没有排队**。声明 2 就只支持 2 个并发客户端。
3. **`timeout_ns = 0` 不是"用默认 100 ms"**。加载期只警告；`ctx.Call()` 已按
   §2.4 接线：显式参数 > Spec，两个都 0 → `kNotBound`，不会落到 `service.h` 的默认实参。
4. **服务名不能用 `svc.` 开头再拼 `req`/`resp`**。例如服务名 `a.req` 派生出
   `svc.a.req.req.0`：虽然不与服务 `a` 的 `svc.a.req.0` 撞，但这类名字会让日志和
   排错非常容易看错——撞名检测只保证"段不撞"，不保证"人看得懂"。
5. **预算按槽位全满收**。实际共享内存用量取决于同时在线的客户端数；`budget.h` 的
   数字是上限，不是当前占用。
6. **`E_SERVICE_NAME_COLLIDES_CHANNEL` 只看 `channels`**。两条服务之间不会互相撞名
   （`svc.<name>.{req,resp}.<slot>` 的派生式对不同的 `name` 不可能相等——`slot` 是
   十进制无前导零，分隔符是 `'.'`），所以没有跨服务撞名检查。
