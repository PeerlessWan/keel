# 41 · 服务载荷的类型标识（ServiceSpec::request_type / response_type）

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-16。
> 入口：`include/keel/deployment.h`（`ServiceSpec::request_type/response_type`、
> `ComponentSpec::service_request_types/service_response_types`、`Validate`）、
> `include/keel/context.h`（`SetServiceRequestType/SetServiceResponseType/SetServiceTypes`、
> `ServiceOptionsFrom`、`ctx.Call` 的状态映射）、
> `include/keel/service.h`（`ServiceOptions` 的两个 TypeId、请求/响应头的 `type_hash`、
> `kVersion = 2`）。
> 测试：`tests/service_type_test.cc`（`ctest -R service_type_test`；`--dump` 打印本文
> §8 引用的诊断原文）。相关：[33 服务的部署声明](33-service-spec.md)、
> [17 Context](17-context.md)、[02 API](02-api.md)、
> [12 数据面规格](12-datapath-spec.md)、[23 YAML](23-yaml.md)。

---

## 1. 问题：服务只校验字节数

加这一层之前，`ServiceSpec` 只有 `request_bytes` / `response_bytes`：

```cpp
struct ServiceSpec {
    std::string name;
    std::string server;
    std::vector<std::string> clients;
    size_t request_bytes = 0;   // 只有大小
    size_t response_bytes = 0;  // 只有大小
    size_t max_clients = 1;
    uint64_t timeout_ns = 0;
};
```

两个服务都声明 `request_bytes: 32` 时，一个发 `Pose`、一个发 `Twist`，
`deploy::Validate` **完全看不出来**——它们甚至可能是同一条服务的两端：

```
客户端 A  --写 32 B-->  svc.pose.req.0  --读 32 B-->  服务端（按 Pose 解释）
```

字节数一样、布局不同（字段换序）时，两端都能通过加载期校验，`ServiceClient::Open`
也能成功（通道段参数只看 `payload_bytes`），于是 handler 把一个 `PoseSwapped` 的
`w` 当成 `x` 读出来——**不崩溃、不超时、没有错误码**，只有一个悄悄错掉的数值。
这是最难排查的一类缺陷。

通道层早就解决了同一问题：`ChannelSpec::type`（`deploy::TypeId`）+ 组件的
`input_types/output_types`，加载期逐字段比对（`E_TYPE_*` 五个码）。服务层的缺口不是
"设计上不需要"，而是"部署层的服务声明比通道晚一轮落地"（见 docs/33 §6）。
本文记录补齐它的决策与实现。

---

## 2. 结构：复用 `TypeId`，不另造一套

```cpp
struct ServiceSpec {
    // ... 原有字段 ...
    TypeId request_type;   // 请求线格式（可选）
    TypeId response_type;  // 响应线格式（可选）
};

struct ComponentSpec {
    // ... 原有字段 ...
    std::map<std::string, TypeId> service_request_types;   // 服务名 → 期望的请求类型
    std::map<std::string, TypeId> service_response_types;  // 服务名 → 期望的响应类型
};
```

`deploy::TypeId` 就是通道层同一个结构：

```cpp
struct TypeId {
    uint64_t layout_hash = 0;  // idl::HashLayout（类型名 + 每字段 name/offset/size/type）
    uint32_t size = 0;         // sizeof(T)
    std::string name;          // 诊断用
    bool valid() const;        // 三项齐全
    bool empty() const;        // 三项全空 = 不校验
};
```

### 2.1 为什么不是 `uint64_t request_type_hash`

- **一致性 > 省几个字节**：通道用 `{layout_hash, size, name}`，服务用裸哈希会让
  "同一个概念两种类型"，将来加第三个维度（例如 endianness / schema 版本）时必然
  只改一边。部署图只在启动前活几毫秒，这 16 B 没有任何成本。
- **诊断要能打出类型名**：`E_SERVICE_TYPE_MISMATCH` 的原文是
  `服务声明 "Pose"（size=32 layout_hash=0x…），组件期望 "PoseSwapped"（size=32 …）`——
  只有哈希时，用户看到两个十六进制串还得自己去翻生成物。
- **size 是独立的校验维度**：哈希相同而 size 不同在数学上可能（哈希是 64 位、
  尺寸是另一个字段），逐项比对比"只比哈希"更难被碰撞绕过。
- **部署层不依赖 idl.h**：`TypeId` 只是 `idl::TypeDesc` 的纯数据快照，由
  `context.h` 的 `TypeIdFrom` 生成（与 `SetChannelType` 同一套）。`deployment.h`
  仍可被 `keel analyze` / CI 在只有 `dp::Ring` 布局函数的环境里使用。

### 2.2 为什么组件侧还要一份期望（`service_*_types`）

只有 `ServiceSpec` 一份声明时，两端**从构造上就不可能不一致**：`ServiceOptionsFrom`
从同一份 spec 推导，服务端与客户端拿到同一个哈希。所以"服务声明 32 B 的 Pose、
客户端却按 PoseSwapped 读"这件事，唯一的信息来源是**组件代码**（或另一端用的另一
份图）。这与通道层的分工完全一样：

| 角色 | 通道 | 服务 |
|---|---|---|
| 契约（部署图说这条线是什么） | `ChannelSpec::type` | `ServiceSpec::request_type/response_type` |
| 代码侧期望（我按什么读/写） | `ComponentSpec::input_types/output_types` | `ComponentSpec::service_request_types/service_response_types` |
| 两者比对 | `E_TYPE_MISMATCH` | `E_SERVICE_TYPE_MISMATCH` |

语义按参与方解释：

| 组件角色 | `service_request_types[name]` | `service_response_types[name]` |
|---|---|---|
| `ServiceSpec::server`（服务端） | handler 的**入参**类型 | handler 的**出参**类型 |
| `ServiceSpec::clients` 里的组件（客户端） | 它会**发送**的载荷类型 | 它会**接收**的载荷类型 |

服务端的期望和客户端的期望都与**同一个** `ServiceSpec` 声明比对，因此一条服务只有
一个契约，两端都不得偏离。只声明一个方向是合法的（另一个方向不校验，
`W_SERVICE_TYPE_UNCHECKED` 会点名是哪个方向）。

### 2.3 一次性写入

与 `SetChannelType` 同一约定：`type` 与字节数必须同时写，分开写迟早不一致。
`context.h` 提供三个函数：

```cpp
keel::SetServiceRequestType(service, kPose);    // request_type + request_bytes 一起写
keel::SetServiceResponseType(service, kAck);    // response_type + response_bytes
keel::SetServiceTypes(service, kPose, kAck);    // 两个方向一次写全
```

**YAML 层刻意不支持这两个字段**（`include/keel/yaml.h` 的 `MapServices` 注释）：
手抄 `layout_hash` 的后果恰好是"加载期校验通过、运行期 type_hash 对不上"。声明服务
线格式请用生成物（`<Type>_gen.h`）或 C++ 直接构造 `GraphSpec`。

---

## 3. 线格式：v1 → v2

### 3.1 头部布局

请求头与响应头都是 **32 B**，直接压在通道槽位开头，载荷紧随其后。v2 把最后 8 字节
从 `sent_ns` 换成 `type_hash`：

| 偏移 | 字段 | v1 | v2 |
|---|---|---|---|
| 0..4 | `magic` | `"KSVQ"` / `"KSVR"` | 不变 |
| 4..6 | `version` | **1** | **2** |
| 6..8 | `reserved` / `status` | `reserved` / `RespStatus` | 不变 |
| 8..12 | `client_id` | 槽位号 | 不变（偏移是跨版本约定） |
| 12..16 | `payload_len` | 载荷字节数 | 不变 |
| 16..24 | `correlation_id` | 客户端单调 ID | 不变（偏移是跨版本约定） |
| 24..32 | 最后 8 B | `sent_ns`（发送时刻，服务端回显） | `type_hash`（线格式 layout_hash，0 = 未声明） |

`type_hash` 的取值就是 `deploy::TypeId::layout_hash`；`0` 表示**发送端没有声明类型**。
接收端只在**自己声明了类型**时比对，且发送端为 `0` 也拒绝（fail closed，见 §5.3）。

### 3.2 为什么是"换字段"而不是把头加长到 40 B

1. **换字段没有加长头**：`deploy::kServiceHeaderBytes` 仍是 32，
   `ServiceChannelSegmentBytes` 的公式（头页 + 读者页 + 槽位标记 + `depth × (32 + 载荷)`）
   不因类型字段改变。带类型与不带类型的同尺寸服务段字节数仍然相等。
   段的绝对值后来变了，是因为每段多了 2 个调试读者页（+8192 B），不是因为这个头。
   当前手算表在 [33 §5.2](33-service-spec.md)：pose 请求/响应 17664 / 17408。
   加长 8 B 会让每条服务段多 64 B，`E_POOL_TOO_SMALL` 的数字跟着漂移，而换来的信息是零。
2. **跨版本还能读出对方的 `client_id` / `correlation_id`**：这两个字段的偏移在
   v1/v2 一致（`service.h` 里用 `static_assert(offsetof(...) == 8/16)` 钉住），所以
   新版服务端收到 v1 请求时**能安全地**回一个 `kVersionMismatch` 响应，而不是丢弃后
   让调用方等到超时。头一加长，旧客户端建的 req 段布局（`payload_bytes`）就与新版
   服务端不一致，`Subscriber::Open` 直接失败——版本错误退化成"连段都打不开"。
3. **`sent_ns` 从来没有读取方**：客户端只写它、服务端只回显它，没有任何代码读它。
   "服务时长"客户端自己打点即可（`Call` 前后各一次单调时钟），比在线上回显一个
   时间戳更准（不受对端时钟/调度影响）。如果将来确实需要服务端侧时长，再加字段时
   顺便升 v3——不要为了一个没人读的字段牺牲上面两条。

### 3.3 版本号为什么必须显式升

不升版本、只加 `type_hash` 的话，旧二进制会把 `type_hash` 当成 `sent_ns` 回显、
新二进制会把旧的 `sent_ns` 当成类型哈希：

- 一个随机时间戳**几乎不可能**等于 `layout_hash`，两端都会"看起来能跑"（字段都能
  解释），但类型校验被一个时间戳静默绕过；
- 更糟的是，旧服务端回显的时间戳会让新版客户端把它当作响应类型哈希——**拒绝一个
  完全合法的响应**，或者反过来（取决于哪一端有类型声明）。

因此 `kVersion` 从 **1 升到 2**（`service_detail::kVersion`），并规定：

| 场景 | 行为 |
|---|---|
| 新版本客户端 + 新版本服务端 | 正常；`type_hash` 按 §5 校验 |
| **旧版本客户端（v1）+ 新版本服务端** | 服务端识别 `version != 2`，回 `RespStatus::kVersionMismatch`，`version_mismatches()` 计数 +1；v1 客户端读不懂 v2 响应头，至少不会把它当成功 |
| **新版本客户端 + 旧版本服务端（v1）** | 旧服务端回 v1 响应头；新客户端 `resp_hdr.version != 2` → `CallStatus::kVersionMismatch`（`kCallVersionMismatch`），`protocol_errors()` 计数 +1 |
| 新旧混跑且旧端是 v1 之前的（更老的）版本 | 同上：magic/version 检查先于一切字段使用，不会被当作 v2 |

两端都**不会**把另一个版本的字节按自己的布局解释后当成成功。这正是"明确的错误，
而不是静默错配"的含义。

> 注意：旧版本客户端发起请求时，新服务端回的错误它未必看得懂（v1 客户端会因
> `version` 不符而丢弃响应，最终表现为超时 + `protocol_errors`）。这是单向兼容的
> 必然结果——能保证的是**新版本这一侧**给出明确状态并记账，而不是两版都装作成功。

---

## 4. 校验时机：两端都在"收包时"校验

被问到的问题：客户端 `Call` 时校验一次？服务端接受请求时？还是两端都校验？

**决策：两端都校验，且在"收到消息时"逐包校验，不是每次 Call 入口校验一次。**

| 层 | 做什么 | 失败结果 | 为什么在这一层 |
|---|---|---|---|
| 加载期 `deploy::Validate`（离线，`keel analyze` / CI 可跑） | ① `request_type` 自身自洽（三项齐全、`size == request_bytes`）；② 每个参与方的期望与服务声明逐字段比对（hash + size） | `E_SERVICE_TYPE_*`（error）/ `W_SERVICE_TYPE_UNCHECKED`（warning） | 能离线判的必须离线判：同尺寸换序在这里就能拒绝，一次调用都不花；`Context::Build` 第一步就跑 `Validate`，所以"Build 期失败"= 加载期失败 |
| Build 期 `ServiceOptionsFrom` + `Create/Open` | 把类型原样带进 `ServiceOptions`；`ValidOptions` 再查一次"类型与字节数一致" | `Create`/`Open` 返回 `nullopt`（`E_CONTEXT_SERVICE_*_CREATE`/`_OPEN` 诊断） | 防御纵深：绕过 `Validate` 直接构造 `ServiceOptions` 时，也不会带着自相矛盾的参数建段 |
| 运行期**服务端收请求** | 每条请求比 `req_hdr.type_hash` 与本端 `request_type.layout_hash`（本端声明了才比） | `RespStatus::kTypeMismatch` → 客户端 `kCallTypeMismatch`；`rejected()` / `type_mismatches()` 计数 | 服务端是**按声明布局解释载荷**的那一端，它必须自己拒绝，不能指望客户端自觉 |
| 运行期**客户端收响应** | 每条响应比 `resp_hdr.type_hash` 与本端 `response_type.layout_hash` | `CallStatus::kTypeMismatch`（`kCallTypeMismatch`）；`type_mismatches()` 计数 | 反向同理：客户端也按声明布局解释响应 |

为什么不是"`Call` 入口校验一次"：

1. `Call` 入口只有**本端**的信息（`ServiceOptions`），没有对端类型。入口能做的只有
   "我自己的类型与字节数自洽"，那已经在 `Open`/`ValidOptions` 做过了。
2. 一次 `Call` 可能经历重试、迟到响应、跨进程重启；**每一条被接受的请求/响应**都
   必须单独判定——按"每次 Call 一次"记账的话，一个被丢弃的错类型请求会污染整次调用
   的结论。
3. 一次 64 位比较的成本可以忽略（相比 shm 读写与唤醒），没有"为了性能少查一次"的
   理由。

---

## 5. 错误语义

### 5.1 加载期错误码（6 个新码，与通道层一一对应）

| 稳定码 | 级别 | 触发条件 |
|---|---|---|
| `E_SERVICE_TYPE_INVALID` | error | `request_type`/`response_type` 只填了一部分（哈希/size/名字必须同时给）；组件期望同样适用 |
| `E_SERVICE_TYPE_SIZE_MISMATCH` | error | `request_type.size != request_bytes`（或响应方向）：槽位大小就是消息大小 |
| `E_SERVICE_TYPE_MISMATCH` | error | 组件声明的期望类型与服务声明的类型不一致（hash 或 size 不同；**同尺寸换序也在这里拒绝**） |
| `E_SERVICE_TYPE_UNDECLARED` | error | 组件声明了期望类型，但服务没有声明该方向的类型（没有可比对的对象） |
| `E_SERVICE_TYPE_UNKNOWN` | error | 期望表引用了未声明的服务；或组件既不是该服务的 `server` 也不在 `clients` 里（声明永远不会生效） |
| `W_SERVICE_TYPE_UNCHECKED` | warning | 服务声明了类型，但某个参与方没有声明期望：这一端的类型兼容性未被校验 |

`E_SERVICE_ZERO_SIZE` 仍然优先：`request_bytes == 0` 时只报零尺寸，不再叠加
`E_SERVICE_TYPE_SIZE_MISMATCH`（同一个根因不报两次）。

### 5.2 运行期状态

| 层 | 值 | 含义 |
|---|---|---|
| 线上（`RespHeader::status`） | `RespStatus::kTypeMismatch = 5` | 服务端拒绝了类型不符的请求 |
| | `RespStatus::kVersionMismatch = 4` | 服务端拒绝了版本不符的请求 |
| `service.h` | `CallStatus::kTypeMismatch` / `kCallTypeMismatch = -8` | 请求或响应的线格式与对端声明的 TypeId 不符 |
| | `CallStatus::kVersionMismatch` / `kCallVersionMismatch = -9` | 对端协议版本不同 |
| `context.h` | `ContextCallResult::Status::kTypeMismatch` | 同上（`ctx.Call` 的返回值） |
| | `ContextCallResult::Status::kVersionMismatch` | 同上 |

**为什么不复用 `kNotBound`**：`kNotBound` 的语义是"没有可用的绑定"——服务不在图里、
组件不在 `clients` 里、超时两个来源都是 0。那是**部署图缺失**，处置是改图；类型不符
是**绑定存在但两端线格式对不上**，处置是改代码/重新部署两端。合并会让排错指向错误的
对象（去翻 `clients` 列表，而问题在结构体字段顺序）。

**为什么不复用 `kServerError`**：`kServerError` 已经是"没有 handler / 请求头非法 /
响应头非法 / handler 违约"的兜底。类型不符有明确的对象（哪个类型 vs 哪个类型），
值得单独状态；否则调用方只能看到一个"服务端报错"，无法区分"忘了 SetHandler"和
"两端类型不一致"。

`ctx.Call` 的 `LastError()` 会带上部署图里声明的两个类型名、size，以及"同尺寸不同
布局只有这条路径能发现"的提示（§8 有原文）。

### 5.3 `type_hash = 0` 的完整语义（向后兼容的关键）

`0` 表示"**这一端**没有声明类型"，它只影响**声明方自己**是否参与校验：

| 发送端 `type_hash` | 接收端是否声明类型 | 结果 |
|---|---|---|
| `0` | 否（`TypeId` 为空） | **通过**（旧图，行为与升版本前逐位一致） |
| `h` | 否 | 通过（接收端不校验，允许按原始字节收发） |
| `0` | 是 | **拒绝**（`kTypeMismatch`，fail closed） |
| `h1` | 是（期望 `h2`） | 当且仅当 `h1 == h2` 通过 |
| `h` | 是（期望 `h`） | 通过 |

第三条是刻意选的**fail closed**：接收端声明了类型，就会按该布局解释载荷。把
"发送端没声明"当成"匹配"，等于允许一个未校验的写者（旧代码、手写 `ServiceOptions`、
另一份图的客户端）往结构化载荷里写任意字节——这比"拒绝"危险得多。所以：

- **旧图**（两端都没有类型）完全不受影响；
- **混跑**（一端有类型、一端没有）会被明确拒绝，并在诊断里告诉用户"对端没声明类型"。

`ServiceOptions` 里类型为空（`TypeId{}`）是合法默认值；`ServiceServer::Create` /
`ServiceClient::Open` 只有在类型**非空**时才检查 `size == request_bytes/response_bytes`。

---

## 6. 尺寸与布局的关系：`request_bytes` 必须等于 `request_type.size`

**决策：是。** `Validate` 报 `E_SERVICE_TYPE_SIZE_MISMATCH`，`ValidOptions` 拒绝建段。

理由：

1. **槽位大小就是消息大小**。服务通道的 `payload_bytes = 32 + request_bytes`，
   客户端发 `req_len` 字节、服务端按 `payload_len` 读；类型声明的 `size` 是
   `sizeof(T)`。两者不相等只有两种解释：要么 `request_bytes` 写错（消息装不下
   或槽位浪费），要么类型写错。无论哪种，加载期就该拒绝，而不是等到运行期
   `kTooSmall` / 读到半截载荷。
2. **两个数字分开写必然漂移**。所以提供 `SetServiceRequestType` 一次写入两者；
   `Validate` 的检查是给"手写字段"的调用方的兜底，不是鼓励分开写。
3. **不做"取 max"**：`max(bytes, size)` 会让槽位大于类型，服务端 handler 收到
   超出类型大小的载荷；也不做"自动推导"：`Validate` 是纯函数、不修改输入，
   自动填会把"忘了写"变成静默行为——这与 `request_bytes` 默认 0（而不是 64）
   是同一条理由（docs/33 §2.2）。
4. **`request_type.size` 与 `request_bytes` 都是 `uint32_t` 量级**：服务模块的载荷
   上限是 1 MiB（`kMaxPayloadBytes`），类型尺寸不可能超过它，不存在"类型比槽位大
   但截断后能用"的合法场景。

**运行期不强制 `payload_len == type.size`**（有意为之）：`ServiceClient::Call` 的既有
语义允许发送比 `request_bytes` 短的请求（`ctx.Call` 也显式允许
`request_bytes <= ServiceSpec::request_bytes`，见 docs/17 §2.5）。`type_hash` 只标识
"这段字节按哪个布局解释"，不承诺长度；声明了类型的服务，handler 仍应检查
`payload_len`（与未声明类型时一样）。把等长变成硬约束会改变既有 API 语义（`keel run`
的服务探针就按 `min(request_bytes, response_bytes)` 发请求），因此当前不做。

---

## 7. 与通道层的一致性对照

| 概念 | 通道（`channels`） | 服务（`services`） |
|---|---|---|
| 线格式契约 | `ChannelSpec::type` | `ServiceSpec::request_type` / `response_type` |
| 代码侧期望 | `ComponentSpec::input_types` / `output_types` | `ComponentSpec::service_request_types` / `service_response_types` |
| 一次写入 | `SetChannelType` | `SetServiceRequestType` / `SetServiceResponseType` / `SetServiceTypes` |
| 部分填写 | `E_TYPE_INVALID` | `E_SERVICE_TYPE_INVALID` |
| 尺寸与字节数不符 | `E_TYPE_SIZE_MISMATCH` | `E_SERVICE_TYPE_SIZE_MISMATCH` |
| 期望 ≠ 契约 | `E_TYPE_MISMATCH` | `E_SERVICE_TYPE_MISMATCH` |
| 期望了但契约没声明 | `E_TYPE_UNDECLARED` | `E_SERVICE_TYPE_UNDECLARED` |
| 契约有、期望没有 | `W_TYPE_UNCHECKED`（warning） | `W_SERVICE_TYPE_UNCHECKED`（warning） |
| 运行期 | 通道层没有逐帧类型字段（`Get<T>` 只比 `sizeof`） | 请求/响应头带 `type_hash`，**逐条消息**比对 |

最后一行是服务比通道**多**的一层：通道的载荷不带类型字段（数据面为了零拷贝与延迟
没有加），服务头的 8 B 是本来就有的（`sent_ns` 让位），所以能顺带做逐消息校验。

---

## 8. 测试与证据

`tests/service_type_test.cc`：**135 项检查，0 项失败**（x86-64，Release，
`-Wall -Wextra -Werror` 零警告）。

```
$ ./build/linux/service_type_test
全部通过：135 项检查，0 项失败
```

| 用例 | 断言点 |
|---|---|
| 常量 / 线格式 | `static_assert` 钉住两个头 32 B、`kVersion == 2`、`client_id`/`correlation_id`/`type_hash` 偏移（8/16/24）；`Pose` 与 `PoseSwapped` 同为 32 B 但哈希不同 |
| 槽位布局不变 | `ReqSlotBytes == 64`；请求段 `17664`、响应段 `17408`（`depth=8`、1 个应用读者 + 2 个调试读者、32 B 头 + 64/32 B 载荷）。32/16 B 那一组是 17408 / 17280。带类型与不带类型的同尺寸服务段字节数**相等** |
| 合法带类型图 | 零 error、零 `W_SERVICE_TYPE_UNCHECKED`；`ServiceOptionsFrom` 带上两个 `TypeId`（hash/size/name 逐项相等） |
| **同尺寸换序 → 加载期** | `E_SERVICE_TYPE_MISMATCH` 恰好一条，message 含 `Pose`/`PoseSwapped`/`32`/"尺寸相同但布局不同"；响应方向（`Ack` vs `AckSwapped`，16 B）同样 |
| **同尺寸换序 → Build 期** | 同一张图 `Context::Build(...)` 返回 `nullopt`，error 含 `E_SERVICE_TYPE_MISMATCH`（在创建任何段之前返回） |
| 尺寸不符 | `request_bytes=33` vs `Pose.size=32` → `E_SERVICE_TYPE_SIZE_MISMATCH`（响应方向 15 vs 16 同样）；同一组参数喂 `ServiceServer::Create`/`ServiceClient::Open` 返回 `nullopt` |
| TypeId 只填一半 | 服务侧 / 组件侧 / `ServiceOptions` 侧各一条 `E_SERVICE_TYPE_INVALID`（或 `Create` 返回 `nullopt`） |
| 未声明 / 未知引用 | 服务没声明类型但组件声明 → 4 条 `E_SERVICE_TYPE_UNDECLARED`；引用不存在的服务、非参与方声明 → `E_SERVICE_TYPE_UNKNOWN` |
| 未校验警告 | 服务有类型、两端都不声明 → 2 条 `W_SERVICE_TYPE_UNCHECKED`；只缺响应方向 → 1 条且点名"响应类型" |
| 旧图 | 无类型的服务零 error、零类型警告；`ServiceOptionsFrom` 的两个 TypeId 均为空 |
| **Context 端到端（部署层）** | `TypedGraph` → `Context::Build` → `service_server()` 设 handler → `For("cli")->Call()` 返回 `kOk`、16 B、`x=4.0`；证明类型经 `ServiceOptionsFrom` 进了两端的 `ServiceOptions` |
| 运行期往返 | 两端同为 `Pose`/`Ack` → `Call` 返回 16，handler 按 Pose 读到 `x=2.0`，`type_mismatches == 0` |
| **运行期同尺寸换序**（绕过 Build） | 服务端 `Pose`、客户端 `PoseSwapped` → `kCallTypeMismatch(-8)`，服务端 `type_mismatches()==1`、`rejected()==1`、`handled()==0`；响应方向（`Ack` vs `AckSwapped`）由客户端拒绝，`client.type_mismatches()==1` |
| 向后兼容 | 两端都不带类型 → `Call` 正常；服务端有类型、客户端没有 → **拒绝**（fail closed） |
| **v1 客户端 + v2 服务端** | 手工构造 v1 请求头 → 服务端回 `version=2 && status=kVersionMismatch`、回显 `correlation_id`，`version_mismatches()==1` |
| **v1 服务端 + v2 客户端** | 假 v1 服务端回 v1 响应头 → `Call` 返回 `kCallVersionMismatch(-9)`，`protocol_errors() >= 1` |

### 8.1 同尺寸换序的原文证据（`--dump`）

```
== E_SERVICE_TYPE_MISMATCH（同尺寸换序） ==
ERROR E_SERVICE_TYPE_MISMATCH: 服务 "pose" 的请求类型与组件 "cli" 的期望不一致：服务声明 "Pose"（size=32 layout_hash=0xd7ffb1ee9863de61），组件期望 "PoseSwapped"（size=32 layout_hash=0xea34e8570312512f）；两者尺寸相同（32 B）但布局不同——按字节数永远看不出这种错
```

同一张图的 `Context::Build`：

```
E_SERVICE_TYPE_MISMATCH: 服务 "pose" 的请求类型与组件 "cli" 的期望不一致：...
```

`Context::Build` 在 `deploy::HasError(diagnostics)` 处直接返回 `nullopt`，**不会**
执行后面的建段步骤（`tests/service_type_test.cc` 断言了 `Build` 失败且没有残留段）。

### 8.2 其余码的原文

```
ERROR E_SERVICE_TYPE_SIZE_MISMATCH: 服务 "pose" 的 request_bytes=33 与 request_type "Pose" 的 size=32 不一致：槽位大小就是消息大小，二者必须是同一个数（用 context.h 的 SetServiceRequestType / SetServiceResponseType 一次写入两者）
ERROR E_SERVICE_TYPE_INVALID: 服务 "pose" 的 request_type 只填了一部分：layout_hash=0x0000000000000000 size=32 name="Pose"；三项必须同时给出
ERROR E_SERVICE_TYPE_UNDECLARED: 组件 "srv" 为服务 "pose" 声明了请求类型 "Pose"，但服务本身没有声明 request_type：加载期无法校验这一端（要么在 ServiceSpec 里补上类型，要么删掉组件的期望）
ERROR E_SERVICE_TYPE_UNKNOWN: 组件 "cli" 的 service_request_types 声明了未声明的服务 "nope"；可用服务：pose
WARNING W_SERVICE_TYPE_UNCHECKED: 服务 "pose" 声明了请求与响应类型，但组件 "srv" 没有在 service_request_types / service_response_types 里声明期望类型：这一端的类型兼容性未被校验
```

### 8.3 回归

改动触及 `deployment.h` / `context.h` / `service.h`（全树都 include），因此整树重编
并跑全量 ctest（x86-64，Release，`-Wall -Wextra -Werror` 零警告）：

```
$ bash scripts/build_linux.sh --build --test
100% tests passed, 0 tests failed out of 69
```

> `out of 69` 是本文写作时的**全树快照**（共享工作区里其他改动也在加测试）；实时口径
> 用 `bash scripts/build_linux.sh --list`，不要把 69 当成"当前测试数"。

与本改动最相关的既有套件：

| 套件 | 为什么相关 | 结果 |
|---|---|---|
| `service_spec_test` | 段字节数与预算手算（32 B 头、17664/17408/35072、`total_segment_bytes = 157184`） | 全绿（头部尺寸没变；绝对值含 2 个调试读者页） |
| `service_test` | 服务模块端到端（超时、环满、槽位回收、迟到响应） | 全绿 |
| `context_call_test` | `ctx.Call` 的超时/权限/尺寸三条契约 | 全绿（状态集合只增不改） |
| `context_test` / `deployment_test` | `Validate` 全量码表、Build 装配 | 全绿 |
| `budget_test` | 服务段进内存池预算 | 全绿 |

---

## 9. 已知限制与陷阱

1. **不声明 = 不校验**。类型是可选的（与 `ChannelSpec::type` 一致）：只要服务与组件
   都不声明，服务层不会凭空知道载荷是什么。想获得保护，就在 `ServiceSpec` 和参与方
   的 `service_*_types` 里都写上——只写一边会得到 `E_SERVICE_TYPE_UNDECLARED` 或
   `W_SERVICE_TYPE_UNCHECKED`，不会静默通过。
2. **`type_hash` 只比 `layout_hash`**。`size` 由槽位布局（`payload_bytes`）与加载期
   的 `E_SERVICE_TYPE_SIZE_MISMATCH` 保证，`name` 只用于诊断；线上不传 size/name
   是为了保持 32 B 头（见 §3.2）。哈希跨编译器/跨平台逐位一致的前提是
   `idl::HashLayout` 的字段表由生成器产出，而不是手写。
3. **服务端侧时长诊断被移除**（`sent_ns` 让位）。需要服务端处理时长时，客户端在
   `Call` 前后自己打点（includes 的耗时都能测到）；要区分"服务端排队"与"服务端执行"，
   需要另加一个字段并升 v3。
4. **旧版本二进制只能单向兼容**：新版这一侧给出明确状态（`kVersionMismatch`）并记账，
   旧版客户端可能表现为超时。升级时必须**同时**替换两端，或先停掉旧服务端。
5. **YAML 不解析类型**。`.yaml` 部署图里写 `request_type` 会被
   `CheckKeys` 当成未知键报错（这是刻意的：手抄 layout_hash 必然出错）。用生成物
   （`<Type>_gen.h`）或 C++ 直接构造 `GraphSpec`。
6. **`E_SERVICE_TYPE_UNKNOWN` 的"非参与方"分支**：组件在 `service_*_types` 里声明了
   某条服务，但既不是 `server` 也不在 `clients` 里——这不会生效，所以按错误处理
   （拼错服务名/组件名不会被静默忽略）。如果将来允许"动态调用未在 `clients` 里声明
   的服务"，这条规则要跟着改。
7. **短载荷不算类型错**：`type_hash` 对得上但 `payload_len < type.size` 时不会报
   `kTypeMismatch`（见 §6 末段）。handler 必须自己检查长度；这是既有 API 语义，
   不是遗漏。
8. **服务调用已进依赖环**（`NodeSpec::calls`，方向 `server -> client`；`deploy::Validate`
   报 `E_CYCLE`、单进程 `BuildSchedule` 报 `E_GRAPH_CYCLE`，见
   [18 §3.4](18-graph.md#34-服务调用同步依赖规则比通道边更严)）——这是 docs/33 §6 记过的
   旧缺口，2026-12-16 已关闭；它与类型无关，类型写全也不改变这条边。
