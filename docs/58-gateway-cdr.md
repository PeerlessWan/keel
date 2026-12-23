# 58 · 网关 CDR 桥：Keel 通道 ↔ 裸 CDR 的最小闭环

> 平台：Linux（x86-64）。验证状态：已验证。最后同步：2026-12-16。
> 证据：`gateway_cdr_test` 的 12 组用例全绿；吞吐与全量 ctest 结果见 §8、§9。
> 本文只覆盖**定长、无指针、可零拷贝**的类型，和 [32-cdr.md](32-cdr.md) 的
> 边界完全一致。

## 1. 结论摘要

`include/keel/gateway_cdr.h` 新增 `keel::CdrBridge`：它持有**一个**类型的编译
后 CDR 布局，一侧是 Keel 通道（`Subscriber` / `Publisher`），另一侧是裸 CDR
字节缓冲。`gateway.h` 仍然只做路由与字节转发，不 include `cdr.h`；`cdr.h`
仍然只做编解码，不知道通道存在。桥是两者之间缺失的那层：

```text
Publisher ── slot: pod_bytes ──> CdrBridge::PumpOutbound ── CDR: wire_bytes ──> 对端
Subscriber <─ slot: pod_bytes ── CdrBridge::PumpInbound  <─ CDR: len ────────── 对端
```

| 能力 | 状态 | 证据 |
|---|---|---|
| 通道 → CDR → 通道双向闭环 | 已实现 | `TestEndToEnd`：24 字节 POD ↔ 21 字节 CDR，逐字节相等 |
| 三个尺寸分开记账 | 已实现 | `pod_bytes` / `wire_bytes` / `max_payload_bytes`，每次 Pump 检查 |
| LE / BE 双向 | 已实现 | `TestCrossEndian`：LE/BE 黄金字节、独立参考编码器、双向往返 |
| XCDR1 / XCDR2 对齐差异 | 已实现 | `TestXcdrVersionAlignment`：`{uint8,uint64}` 16 vs 12 字节 |
| bool 规范化 | 已实现 | `TestBoolCanonicalization`：POD `0x7F` → 线上 `0x01`；线上 `0x02/0xFF` → POD `0x01` |
| 嵌套结构体 / 结构体数组 | 已实现 | `TestNestedStruct`：`Pose[2]` 的 45 字节 CDR 往返 |
| 尺寸不匹配 / 截断 / 校验失败 / 环满 | 计数拒绝 | `size_mismatches` / `decode_errors` / `validate_errors` / `publish_drops` |
| 固定帧尾部补 0 | 接受 | `TestInboundSizePolicies`：`len=64 > wire=21` 解码成功 |
| 每帧分配 | 无 | `Create` 一次分配 `pod_buf_`；Pump 不再分配 |
| 1 KB / 64 KB 吞吐 | 已测 | §9：1 KB 出 5.7–6.5 GB/s；64 KB 出 7.5–8.2 GB/s |

最重要的三条决定：

1. **`wire_bytes` 与 `pod_bytes` 没有固定关系，不能假设相等。** 桥只检查四条
   不等式 / 等式（§3），从不假设 CDR 长度等于 `sizeof(T)`。
2. **通道宽度必须逐字节等于 `type->size`。** 宽了会丢掉未描述字节，窄了放不下
   一个 POD；两者都拒绝读取，不静默截断 / 补 0。
3. **`verify_after_decode` 默认开，但它是描述表校验，不是取值域校验。** 它在
   1 KB 入方向上约 6 倍慢于关闭时（§9），热路径应在部署稳定后关掉。

## 2. 为什么是桥，而不是 Gateway 里的一个分支

设计稿把 DDS 定位成**网关**而不是 transport（[01-architecture.md](01-architecture.md)
§12.2、[16-dependencies.md](16-dependencies.md) §8）。代码里原来的分工是：

* `gateway.h`：多路由、固定帧长、统计闭合；类型转换被推给 `IPeerTransport`
  的具体实现。
* `cdr.h`：POD ↔ CDR 的编解码；输入是裸指针，没有“从通道取一帧 / 发布回
  通道”的职责。
* 于是“DDS 是网关”没有一个可单测的落点：`Gateway` 不知道类型，
  `cdr::Codec` 不知道通道。

`CdrBridge` 补的就是这个落点。它可以被两种方式使用：

1. **直接桥**（本文的闭环）：一个网关进程为每个 `(channel, type, topic)`
   建一个桥，`PumpOutbound` 把通道帧编码成对端字节，`PumpInbound` 把对端字节
   解码后发布回通道。`Gateway` 不参与，适合“只有一条或少数几条固定类型链路”
   的桥接进程。
2. **Gateway + transport**：继续用 `Gateway` 做多 topic 路由，在
   `IPeerTransport::Send/Poll` 内部用 `cdr::Codec`（[32-cdr.md](32-cdr.md) §4.2）。
   桥的尺寸规则 / 失败语义 / 测试可以直接复用。

**为什么不把 CDR 直接塞进 `Gateway`：**

* `gateway.h` 会因此 include `cdr.h`，所有只做字节转发的网关用户都付序列化
  头文件的编译成本；
* `Gateway` 的公开签名会带上 `idl::TypeDesc`，类型从“transport 的实现细节”
  泄漏到路由层；
* 路由与序列化是两件正交的事，合在一起后无法只测其中一件。现在
  `gateway_test` 与 `gateway_cdr_test` 各自覆盖一侧，组合方式由部署层选择。

`gateway_cdr.h` 同时 include 了 `gateway.h` 与 `cdr.h`；`gateway.h` 只在文件头
注释里指向它，**不**反向 include。这个依赖方向是刻意的：核心头不需要知道
CDR 的存在。

## 3. 三个尺寸，必须分开记

```text
pod_bytes          = type->size                 C++ 的 sizeof(T)，通道槽宽
wire_bytes         = codec.encoded_size()       CDR 载荷长度，含对齐填充
max_payload_bytes  = Config 配置                对端允许的最大一帧（不含封装头）
```

实测对照（`gateway_cdr_test` 里断言的常量）：

| 类型 | `pod_bytes` | XCDR1 `wire_bytes` | XCDR2 `wire_bytes` | 差异原因 |
|---|---:|---:|---:|---|
| `Tick{uint64,double,uint32,uint8,uint8[3]}` | 24 | 21 | 21 | 尾部 3 字节 ABI 填充不编码 |
| `AlignProbe{uint8,uint64}` | 16 | **16** | **12** | XCDR1 对齐 8；XCDR2 封顶 4 |
| `NavState{uint64,Pose[2],uint32,uint8,uint8[3]}` | 48 | 45 | 45 | 尾部 3 字节不编码；嵌套不做整体对齐 |
| `Bench1K`（1 KB 性能样本） | 1024 | 1020 | 1020 | 尾部 4 字节不编码 |
| `Bench64K` | 65536 | 65536 | 65536 | 无尾部填充 |

关系与检查点：

| # | 关系 | 在哪里检查 | 不满足时 |
|---:|---|---|---|
| 1 | `pod_bytes == channel.payload_bytes` | 每次 `PumpOutbound` / `PumpInbound` | 出方向拒绝读取、计一次 `size_mismatches`；入方向拒绝发布、计 `size_mismatches` + `inbound_dropped` |
| 2 | `wire_bytes <= max_payload_bytes` | `Create` | 返回 `nullopt`，`error` 写明两个数字 |
| 3 | `wire_bytes <= cap` | `PumpOutbound` 入口 | 返回 0，计 `size_mismatches`，**不消费帧** |
| 4 | `wire_bytes <= len <= max_payload_bytes` | `PumpInbound` | `len < wire` → `decode_errors`（截断）；`len > max` → `size_mismatches` |
| 5 | `wire_bytes` 与 `pod_bytes` 无固定关系 | 全局不变量 | 代码里没有任何 `wire == pod` 的假设 |

第 5 条是本文最想钉住的一条。`{uint8,uint64}` 在 XCDR1 下 `wire == pod == 16`，
在 XCDR2 下 `wire == 12 < pod == 16`；而嵌套布局的 CDR 长度可以比 `sizeof`
小得多（`NavState` 45 < 48）。对上面这些常规 `MakeTypeDesc` 布局，CDR 通常
<= `sizeof`（尾部 ABI 填充不编码；嵌套不做整体对齐）；但 **`TypeDesc` 是通用
描述表，不保证方向**：手工描述 packed 布局时 CDR 可能比 `pod_bytes` 更大。
桥不假设任一方向；**任何“先算 `EncodedSize` 再按 `sizeof` 拼”的优化都必须
按流偏移重新算。**

### 3.1 通道宽了 / 窄了都拒绝

通道只记录槽宽，不记录每次写入的实际长度（`channel.h` 的固定帧长契约）。
因此：

* 槽宽 **大于** `type->size`：多出来的字节没有类型描述，编码时只能丢掉，属于
  静默截断；
* 槽宽 **小于** `type->size`：连一个完整 POD 都放不下，`ReadNext` 只会返回
  `kTooSmall`；
* 槽宽 **等于** `type->size`：唯一能保证“读到的每个字节都有归属”的配置。

出方向发现错配时**不读取、不丢帧**，只计一次 `size_mismatches` 并把
`healthy()` 置 false；换成宽度正确的 `Subscriber` 后自动恢复。这样不会把
一个部署期错误在轮询循环里刷成计数器噪声，也不会悄悄消费掉诊断现场。
测试 `TestOutboundLayoutMismatch` 在错配返回后仍能从原 `Subscriber` 读到
那一帧，证明“没消费”。

### 3.2 `len > wire_bytes` 为什么接受

`cdr::Decode` 明确允许 `len` 大于编码长度，多余尾部字节被忽略
（[32-cdr.md](32-cdr.md) §4）。网关的固定帧长会在尾部补 0；真实 DDS 的
封装头 / RTPS 头也可能让收到的缓冲比裸载荷长。桥因此接受
`wire <= len <= max`，并把 `len` 计入 `bytes_in`。

代价是：**没有自描述就无法识别“更长的另一种版本”**。例如把一段 16 字节的
XCDR1 `{uint8,uint64}` 喂给一个 XCDR2 桥（`wire=12`），它会解码前 12 字节并
忽略后 4 字节，值可能悄悄错掉。桥不做版本猜测；靠配置或外层的 4 字节
Encapsulation Header（`cdr::DecodeEncapsulated`）解决。这条限制写在 §10。

### 3.3 POD 的 C++ padding

`cdr::Decode` 只写描述表覆盖的字段，C++ padding 字节保持调用方原值。桥在
每次入方向解码前把整个 `pod_buf_` 清零，因此：

* 不会把上一帧的 padding 泄漏进共享内存；
* 同样的线格式输入产生逐字节相同的 POD（padding 全 0）；
* **逐字节等于原值**只在“原 POD 的 padding 也是 0，或类型本身没有 padding”
  时成立。测试里的 `Tick` / `NavState` 都先用 `memset` 清零；`AlignProbe` 的
  中间 padding 同样清零后再比较。

`gen_idl` 生成的 `tail_padding` / `tail_paddingN` 字段由 `cdr.h` 识别并跳过，
不属于线格式；桥不额外处理。

## 4. API

```cpp
namespace keel {

class CdrBridge {
public:
    struct Config {
        const idl::TypeDesc* type = nullptr;   // 必填；Create 复制结构体本身
        size_t max_payload_bytes = 0;          // 必填；>= wire_bytes
        cdr::Endianness endian = cdr::Endianness::kLittle;
        cdr::Version version = cdr::Version::kXcdr1;
        bool verify_after_decode = true;       // 每帧重新 idl::Validate 描述表
    };

    static std::optional<CdrBridge> Create(const Config&, std::string* error = nullptr);

    size_t PumpOutbound(Subscriber& src, std::byte* out, size_t cap);
    bool PumpInbound(Publisher& dst, const std::byte* in, size_t len);

    struct Stats {
        uint64_t outbound_frames, inbound_frames;
        uint64_t decode_errors, size_mismatches, validate_errors;
        uint64_t bytes_out, bytes_in;
        // 对账细分：
        uint64_t outbound_dropped, inbound_dropped;
        uint64_t torn_frames, encode_errors, publish_drops;
    };
    Stats stats() const;

    bool valid() const;
    bool healthy() const;
    size_t pod_bytes() const;
    size_t wire_bytes() const;
    size_t max_payload_bytes() const;
    cdr::Encoding encoding() const;
    const idl::TypeDesc& type() const;
    const std::string& error() const;
    void PrintStats(std::FILE* out = stdout) const;
};

}  // namespace keel
```

`Create` 的失败分支（每个都有可读 `error`）：

| 配置 | 拒绝原因 |
|---|---|
| `type == nullptr` | 类型为空 |
| `max_payload_bytes == 0` | 没配对端帧上限 |
| 非法 `endian` / `version` 枚举 | 不猜，直接拒绝 |
| `idl::Validate(*type)` 失败 | 字段越界 / 重叠 / 覆盖不全 / 哈希过期 |
| `Codec::Compile` 失败 | 嵌套类型未注册、嵌套环、操作数超限等 |
| `wire_bytes == 0` | 没有可编码字段（只有尾部填充） |
| `wire > max_payload_bytes` | 对端帧上限装不下整帧 CDR |

成功后 `error` 清空；`valid() == true`，`healthy() == true`（直到出方向看到
布局错配）。

`PumpOutbound` 的返回值恒为 `wire_bytes()` 或 0：

* 0 = 没有新帧，或本次没有写出（缓冲不足 / 通道错配 / 编码失败）；具体看
  `stats()`；
* 被 `kTorn` 跳过的帧会计数并继续尝试下一帧，单次调用最多跳过 4096 帧，
  防止写者持续超车时把一次调用拖成无限循环；
* 不分配内存、不阻塞。

`PumpInbound` 返回 true **仅表示已经发布**。它不返回“解码成功但发布失败”
这种半成功；所有失败都进 `inbound_dropped` 的细分计数器。

`PrintStats` 输出与 `Gateway::PrintStats` 同风格，便于同一套运维脚本采集：

```text
cdr_bridge Tick  pod_bytes=24 wire_bytes=21 max_payload_bytes=64 encoding=LE/XCDR1 state=healthy
  outbound_frames=1 inbound_frames=1 outbound_dropped=0 inbound_dropped=0
  decode_errors=0 size_mismatches=0 validate_errors=0 torn_frames=0 encode_errors=0 publish_drops=0
  bytes_out=21 bytes_in=21
```

### 4.1 线程模型与生命周期

* 与 `Gateway` 一样是**单线程对象**：`stats_`、`pod_buf_`、`source_layout_mismatch_`
  都不共享。`Codec` 本身只读、可并发，但本类没有为并发调用做同步。
* `Create` 复制 `TypeDesc` 结构体，但 `fields` 指针仍指向调用方的字段表；字段表
  必须比桥活得久（与 `cdr::RegisterType` 的约定相同）。
* `verify_after_decode` 打开时，字段表被改坏会在下一帧被 `idl::Validate` 抓到；
  关闭时只剩 Create 时的那次校验。

## 5. bool 的决策

C++ 的 `bool` 是 1 字节，CDR 的 `boolean` 也是 1 字节，但合法值只有 0/1。
桥在两端都做规范化：

| 方向 | 输入 | 输出 | 决策 |
|---|---|---|---|
| 出 | POD bool 字节 `0x00` | 线上 `0x00` | 规范化为 false |
| 出 | POD bool 字节 `0x7F` / `0x02` / 任何非 0 | 线上 `0x01` | **任何非 0 都规范化成 true**，绝不把非法位模式写到线上 |
| 入 | 线上 `0x00` | POD `0x00` | false |
| 入 | 线上 `0x02` / `0xFF` / 任何非 0 | POD `0x01` | 宽容解码为 true，再规范化 |

理由：

* CDR 只规定 0/1，没有规定必须保留非法位模式；
* 把对端的表示 bug 变成静默丢帧，比把它读成 true 更危险；桥选择“宽容解码 +
  本地规范化”；
* 出方向由 `cdr.h` 的 `kBool` 操作完成；入方向由 `cdr::Decode` 写回 POD 时
  只写 0/1。桥不额外扫描线格式里的 bool 位置。

`verify_after_decode` **不检查 bool 值**，它检查的是类型描述（见 §7）。如果
需要严格拒绝非 0/1 的线上 bool，需要给 `Codec` 增加“bool 位置计划”或引入
一个线格式扫描器——这不在 `TypeDesc` 能表达的范围内，属于 §10 的遗留项。

测试证据：`TestBoolCanonicalization` 发布原始字节 `armed=0x7F, ready=0x00`，
断言线上是 `0x01/0x00`；再把线上改成 `0x02/0xFF`，断言 POD 是 `0x01/0x01`，
且 `decode_errors == 0`、`validate_errors == 0`。

## 6. 端序的决策

Keel 的 POD 线上格式就是主机内存布局，`idl.h` 用 `static_assert` 钉死小端；
CDR 可以是 BE。桥的处理：

* `Config::endian = kLittle`：主机小端 POD → 小端 CDR；`memcpy` 级别的字段。
* `Config::endian = kBig`：主机小端 POD → 大端 CDR；每个 2/4/8 字节标量做
  字节序反转，`float` / `double` 按 IEEE-754 位模式整体反转（`cdr.h`）。
* 入方向做完全相反的转换，最终 POD 恒为主机小端。

**不做端序猜测。** 裸 CDR 载荷没有版本 / 端序标志；4 字节 Encapsulation Header
（`0x0000` CDR_BE / `0x0001` CDR_LE / `0x0010` CDR2_BE / `0x0011` CDR2_LE）在
本层之外。一个桥只对应一种端序；对端不同就用两个桥，或在外层解析封装头后
再选桥。

测试证据（`TestCrossEndian`）：

* 同一份 `Tick`（`seq = 0x0123456789ABCDEF`）分别用 LE / BE 编码；
* 两条线格式长度都是 21 字节，但与独立参考编码器 `cdr::Encode` 逐字节相等；
* LE 首字节 `EF`、第 8 字节 `01`；BE 首字节 `01`、第 8 字节 `EF`；
* 两条线格式字节不同；
* 入方向把**独立参考编码器**产生的字节喂给桥，解码回的 POD 逐字节等于原值；
* 反面控制：把 LE 字节按 BE 解码会得到不同的值，证明“配置必须与对端一致”，
  桥没有偷偷自动识别。

> 关于任务书的“LE 编 BE 解 / BE 编 LE 解”：Keel 只在小端主机上编译
> （`idl.h` 的 `static_assert`），本地不可能真的换一台大端机。本文的实现是
> “主机小端 POD → BE 线格式 → 对端按 BE 解”和反向；测试用 `cdr::Decode(..., kCdrBE)`
> 作为与主机端序无关的参考解码器，并用独立参考编码器产生输入，避免自证。

## 7. 失败语义：每个事件都有计数器

| 事件 | 计数器 | 行为 |
|---|---|---|
| 出：源通道 `payload_bytes != type->size` | `size_mismatches`（**只计一次**） | 不读取、不丢帧；`healthy()=false`；换正确源后恢复 |
| 出：`cap < wire_bytes` | `size_mismatches` | 不读取、不丢帧；换大缓冲后可重试 |
| 出：读到 `kTorn` | `outbound_dropped` + `torn_frames` | 跳过该帧，继续尝试下一帧；单次最多 4096 帧 |
| 出：`codec.Encode` 意外返回 0 | `outbound_dropped` + `encode_errors` | 不把半帧交给对端 |
| 入：`in == nullptr` 或 `len == 0` | `inbound_dropped` + `decode_errors` | 拒绝 |
| 入：`len < wire_bytes` | `inbound_dropped` + `decode_errors` | 截断，拒绝；不越界 |
| 入：`len > max_payload_bytes` | `inbound_dropped` + `size_mismatches` | 超对端帧上限，拒绝 |
| 入：目标通道 `payload_bytes != type->size` | `inbound_dropped` + `size_mismatches` | 拒绝发布 |
| 入：`codec.Decode` 返回 false | `inbound_dropped` + `decode_errors` | 拒绝，不发布半解码 POD |
| 入：`verify_after_decode` 且 `idl::Validate` 失败 | `inbound_dropped` + `validate_errors` | 描述表不可信，拒绝发布 |
| 入：目标环满 / Publisher 失效 | `inbound_dropped` + `publish_drops` | 拒绝；排空后可继续 |

对账不变量：

* 出方向：**被 `ReadNext` 消费掉的帧**要么进 `outbound_frames`，要么进
  `outbound_dropped`。布局 / 容量错误在读取前拒绝，不消费帧；
* 入方向：**每次带非空输入的 `PumpInbound`** 要么进 `inbound_frames`，要么进
  `inbound_dropped`；
* `size_mismatches` / `decode_errors` / `validate_errors` / `publish_drops`
  是 `dropped` 的原因细分，不是另一笔账；
* `bytes_out` 只计成功写出的 CDR 字节；`bytes_in` 只计成功接受帧的输入字节
  （含对端尾部填充）。

**为什么布局错配只计一次：** 部署期错误在轮询循环里每轮都会出现；每轮都计数
会让 `size_mismatches` 变成“循环次数”，掩盖真正的帧级失败。桥把它折成
`healthy()` 状态 + 一次计数，调用方应该重建桥，而不是继续轮询。容量不足则是
调用方每次调用的参数错误，按次计数；它同样不消费帧，不会造成数据丢失。

`verify_after_decode` 的具体含义：`idl::Validate(type_, ...)` 校验的是
`TypeDesc`（字段越界、重叠、覆盖、重名、`layout_hash`），**不是字段取值**。
Create 已经强制校验一次；打开开关后每帧再校验一次，用来抓“Create 之后字段表
被改坏 / 描述被复用成别的布局”这类生命周期错误。它不能替代取值域校验。

## 8. 测试

`tests/gateway_cdr_test.cc`，12 组用例，逐条对应任务书：

| 任务书要求 | 用例 | 关键断言 |
|---|---|---|
| 1. 端到端逐字节等于原值 | `TestEndToEnd` | `Tick`：24 B POD ↔ 21 B CDR；与独立 `cdr::Encode` 逐字节相等；回读 `memcmp == 0`；统计闭合 |
| 2. 跨端序 LE / BE | `TestCrossEndian` | 两条线格式与参考编码器逐字节相等；LE/BE 字节不同；独立参考字节入桥后 POD 相等；反例控制 |
| 3. XCDR1 vs XCDR2 | `TestXcdrVersionAlignment` | `AlignProbe` 16 vs 12 字节；黄金字节偏移 8 vs 4；各自往返 |
| 4. 尺寸不匹配 | `TestOutboundLayoutMismatch`、`TestInboundSizePolicies` | 通道过宽不消费帧；`cap=20 < wire=21` 不消费；目标通道过宽不发布；`len=65 > max=64` 拒绝；`len=64` 补 0 成功 |
| 5. 截断输入 | `TestTruncatedInbound` | `nullptr/0/1/20/19` 五次全部 `decode_errors`，目标通道零帧 |
| 6. 嵌套结构体往返 | `TestNestedStruct` | `NavState`（`Pose[2]`）48 B POD / 45 B CDR 往返 |
| 7. bool | `TestBoolCanonicalization` | 出 `0x7F → 0x01`；入 `0x02/0xFF → 0x01/0x01` |
| 额外：Create 校验 | `TestCreateErrors` | 空类型、max=0、max<wire、非法枚举、坏描述、嵌套未注册全部拒绝 |
| 额外：入方向环满 | `TestInboundRingFull` | depth=2 时第 3 帧 `publish_drops=1`，排空后恢复 |
| 额外：描述表被改坏 | `TestValidateAfterDecode` | `validate_errors=1`、不发布；`verify=false` 的桥仍发布 |
| 额外：吞吐 | `TestThroughput` | 1 KB / 64 KB 出 / 入 MB/s、帧/s、memcpy 基线 |

吞吐调用放在单独的翻译单元 `tests/gateway_cdr_bench_helper.cc`，避免
`-O2` 把 header-only 的 `Pump*` 调用提到基准循环外（与 `cdr_test` 的
`cdr_bench_helper.cc` 同一手法）。

### 8.1 单目标验证（本交付的验收口径）

`gateway_cdr_test` 自己构建、自己跑，从 `Create` 校验到 64 KB 吞吐共 12 组
用例全绿：

```text
$ cmake --build build/linux --target gateway_cdr_test -j 16
[100%] Built target gateway_cdr_test
$ ./build/linux/gateway_cdr_test
...
[case] 吞吐 1 KB / 64 KB
  1K   pod=1024 wire=1020  out   5809.7 MB/s ( 5673582 fps)  in   1359.0 MB/s ( 1327101 fps)  in(no-verify)   8916.6 MB/s  memcpy 124519.7 MB/s  ratio out=0.05x in=0.01x
  64K  pod=65536 wire=65536  out   7962.3 MB/s (  121495 fps)  in   7556.8 MB/s (  115308 fps)  in(no-verify)   8170.9 MB/s  memcpy  45367.9 MB/s  ratio out=0.18x in=0.17x
PASS: all gateway_cdr tests passed
```

同一用例在 Debug + ASan/UBSan（`build/linux-asan`）下也 PASS：截断输入的五次
`decode_errors` 用例没有触发越界 / 未定义行为报告，64 KB 样本也跑完了完整
的 2,000 次编码 / 解码。

### 8.2 整树验证：构建通过；全量 ctest 61/62，唯一失败是共享主机的 `phase_test`

最终一轮（2026-12-16 11:44，`/tmp/keel-gw`，Release，16 核）：

* 全量构建 `cmake --build build/linux -j 16` **成功**，最后一行
  `[100%] Built target keel-cli`；其中 `gateway_cdr_test` 为
  `Built target gateway_cdr_test`。
* 全量 ctest 注册 **62** 项，**61 passed / 1 failed**；唯一失败项是
  `phase_test`（`tests/phase_test.cc:492`，`p50 > baseline*0.5`），发生在
  共享测试机 load average **18.59**、同时有别的 agent 在跑全量 ctest 的窗口。
* 本用例在其中的记录：

```text
      Start 39: gateway_cdr_test
39/62 Test #39: gateway_cdr_test .................   Passed    0.07 sec
```

`phase_test` 是已知的时序敏感用例：共享机上已有“等 load < 4 再跑”的
重试脚本。它不是本交付的文件，也没有调用
`gateway_cdr.h`。**因此本交付的结论是：整树可编译；本用例在整树 ctest 中
通过；全量不是 62/62，唯一失败是并发负载下的 `phase_test`，非本交付。**
按 lead 的验收口径，整树门禁由 lead 统一复跑。

> 中途还有一次全量构建被 `tests/fault_matrix_test.cc:2574` 的
> `-Werror=unused-but-set-variable` 挡住；该错误由 owner 修复后，
> 最终构建已经通过。保留这条记录是为了说明“当时的红”不是本交付引入的。

## 9. 吞吐

### 9.1 方法

* Release `-O2`，x86-64（Ubuntu 24.04，GCC 13.3，16 核共享测试机）；
* 1 KB 样本 `Bench1K`：`sizeof=1024`，CDR=1020；64 KB 样本 `Bench64K`：
  `sizeof=65536`，CDR=65536；
* 1 KB 跑 20,000 次、64 KB 跑 2,000 次，预热 200 / 20 次；
* 出方向每次循环：`Publisher::Publish`（通道写）+ `PumpOutbound`（通道读 +
  CDR 编码）；入方向：`PumpInbound`（CDR 解码 + `Publisher::Publish` 到
  `kLatest` 目标）；
* memcpy 基线：同样循环次数，一次 `pod_bytes` 的 `memcpy`；
* MB/s = 字节数 / 秒 / 1e6（十进制，与 [32-cdr.md](32-cdr.md) §9 同口径）；
* 数值取 5 次运行的区间；共享测试机有邻居负载，区间比单次数更可信。

### 9.2 数字

| 负载 | 方向 | 配置 | 吞吐 | 帧/s |
|---|---|---|---:|---:|
| 1 KB | 出（通道 → CDR） | XCDR1 LE | **5.68–6.45 GB/s** | 5.55–6.30 M/s |
| 1 KB | 入（CDR → 通道） | `verify_after_decode=true` | **1.33–1.44 GB/s** | 1.30–1.40 M/s |
| 1 KB | 入（CDR → 通道） | `verify_after_decode=false` | **8.39–9.43 GB/s** | 8.2–9.2 M/s |
| 1 KB | memcpy 基线 | 一次 `memcpy` | 117.6–130.9 GB/s | 114.8–127.8 M/s |
| 64 KB | 出（通道 → CDR） | XCDR1 LE | **7.45–8.16 GB/s** | 113.6k–124.5k/s |
| 64 KB | 入（CDR → 通道） | `verify_after_decode=true` | **7.13–9.19 GB/s** | 108.7k–140.2k/s |
| 64 KB | 入（CDR → 通道） | `verify_after_decode=false` | **7.69–9.25 GB/s** | 117.3k–141.2k/s |
| 64 KB | memcpy 基线 | 一次 `memcpy` | 42.1–46.2 GB/s | 642k–705k/s |

相对 memcpy 的比值（不是端到端网关加速比）：

| 负载 | 出 / memcpy | 入 / memcpy | 默认 verify 相对关闭 |
|---|---:|---:|---:|
| 1 KB | 0.04–0.05× | 0.01× | **6.0–6.7× 慢** |
| 64 KB | 0.17–0.18× | 0.17–0.20× | 1.00–1.12× |

### 9.3 怎么读这些数字

* **1 KB 出方向 5.7–6.5 GB/s**，对比 `cdr_test` 的 `Codec` XCDR1 LE 编码
  7.3–7.9 GB/s：桥多了 `Publisher::Publish` + `Subscriber::ReadNext` 两次
  通道拷贝；按两端区间相除约 72–88%，中位约 80%。这符合“每帧一次通道拷贝 +
  一次编码”的预期。
* **1 KB 入方向关闭 verify 后 8.4–9.4 GB/s**，与 `cdr_test` 的 `Codec` 解码
  8.6–10.6 GB/s 同量级；入方向只有一次解码 + 一次发布，比出方向少一次通道
  读拷贝。
* **默认 `verify_after_decode=true` 在 1 KB 上慢 6 倍**。原因是 `idl::Validate`
  每帧都做 `std::string` 构造与 O(字段数²) 的字段比较，而 1 KB 解码本身只要
  约 100 ns。64 KB 时校验成本被 64 KB 的解码摊薄，基本持平。
  建议：**部署期 / CI 保持 true，生产热路径在布局稳定后设 false**。这正是
  配置项存在的理由；不要把它当成“免费的保险”。
* **memcpy 基线是 L1 内的一次拷贝**，没有通道、没有编码、没有对端；1 KB
  130 GB/s 是缓存带宽，不是网关端到端上限。0.04× / 0.18× 只说明“桥做了
  2–3 次拷贝 + 编码”，不能直接当作“比 memcpy 慢 25 倍”的性能结论。
* 真实 DDS 还要加封装头、RTPS 头、系统调用、网络 / 共享内存队列、发现与
  QoS；本节的数字是**边界转换本身**的成本，不含 transport。
* 5 次运行的波动主要来自共享测试机的邻居负载；同一台机器上出 / 入的方向
  排序稳定（64 KB 出 ≈ 入，1 KB 出 > 入 verify，入 verify 最慢）。

## 10. 距离“能接真 DDS”还差什么

下面按“会直接挡住互通”到“性能 / 运维完善”排序。这不是补几行就能解决的
清单；每一条都对应 `TypeDesc` 或 `IPeerTransport` 的模型缺口。

**协议与线格式（直接挡住互通）**

1. **Encapsulation Header 不在桥里。** 桥只收 / 发裸 CDR 载荷；没有 4 字节
   representation identifier + options。真实 DDS 的 `SerializedPayload` 以它
   开头，且端序 / 版本由它自描述。当前必须靠部署配置对齐，配错时较长的帧
   可能被静默误解。
2. **没有 RTPS 帧。** DATA / DATA_FRAG / HEARTBEAT / ACKNACK、序列号、writer
   / reader entity id、QoS 标志、分片与重组都不在范围内；桥只做序列化载荷。
3. **XCDR2 只覆盖 FINAL/PLAIN_CDR2。** DHEADER、EMHEADER、appendable /
   mutable、`PL_CDR_BE/LE`（0x0002/0x0003）都没有；`cdr::DecodeEncapsulated`
   也会明确拒绝未知 identifier。
4. **变长类型不可表达。** string、sequence、optional、union、enum、bitmask
   需要长度前缀、member header、discriminator 或 presence 字节；`TypeDesc`
   只有定长标量 / 定长数组 / 嵌套结构体。
5. **key-only 序列化与 key hash 没有。** DDS keyed topic 需要按 key 字段集合
   单独编码并计算 key hash；`TypeDesc` 没有 key 标记。
6. **TypeObject / TypeIdentifier 一致性校验没有。** `layout_hash` 只保证
   Keel 两端描述一致，不能和 DDS 的类型系统互认；接真 DDS 需要 type name +
   TypeObject（或厂商 type support）做发现期校验。
7. **没有发现与 QoS 映射。** SPDP/SEDP、topic/type 注册、reliability、
   durability、deadline、liveliness、partition、ownership、resource limits
   都不在桥里；这些是 `IPeerTransport` / 网关配置层的职责。

**数据面与性能**

8. **每帧仍有拷贝。** 出方向：通道读 + 编码写；入方向：解码写 + 发布拷贝。
   没有 DDS 的 zero-copy loan / shared-memory transport，也没有按路由复用的
   缓冲池；64 KB 的 7–9 GB/s 是拷贝 + 编解码的成本，不包括 DDS 写队列。
9. **单线程、best-effort。** 桥没有异步发送、线程池、背压或重试；目标环满
   只计 `publish_drops`。真实网关需要把 DDS 的阻塞 / 异步 API 与该计数闭合。
10. **没有多 topic 路由。** 一个 `CdrBridge` 只对应一个类型；多路由需要
    `topic -> CdrBridge` 表 + 每路由缓冲。桥本身不做 topic 名匹配。
11. **`verify_after_decode` 是描述表校验，不是取值校验。** 它不看 decoded
    POD 的字段值（`TypeDesc` 没有值域），也不严格检查线上 bool 的 0/1；
    1 KB 上默认开启约 6 倍慢。
12. **没有 SIMD / 手工向量化。** 当前依赖 `memcpy` 与逐值字节序翻转；1 KB
    的桥路径已经是 L1 速度，但真实网关还要考虑 NUMA、绑核、分配器。

**系统、安全与工程**

13. **没有 DDS Security。** 认证、加密、访问控制、密钥交换都不在 CDR 层；
    CDR 不是安全协议，桥也不做认证。
14. **没有与 `Gateway` 的直接适配器。** `gateway_cdr.h` 提供的是通道 ↔ 字节
    的桥；`Gateway` 的 `IPeerTransport` 仍需要另一个适配器（或按
    [32-cdr.md](32-cdr.md) §4.2 在 transport 内部用 `cdr::Codec`）。这是
    “两个组件都很好，但还没有一个 `CdrTransport` 把 `Gateway` 的固定帧
    直接接到 `CdrBridge`”的缺口。
15. **类型描述的生命周期是手工的。** `TypeDesc::fields` 必须比桥活得久，
    注册表是 header-only 的全局单例；没有动态 schema / 热更新 / 跨进程
    描述交换。
16. **只在小端主机上成立。** `idl.h` 的 `static_assert` 排除了大端主机；
    “大端对端”只能靠线格式端序配置，不是真的换主机跑过。
17. **本用例只在 x86-64 跑过。** 同一套代码预期在 aarch64 上工作，但
    `gateway_cdr_test` 的吞吐数字与 ctest 结果未在 ARM 上采集。
18. **没有 C ABI / metrics 接入。** `PrintStats` 只是文本；`GatewayStats`
    的 M-LAT-10 也没有把 CDR 转换耗时纳入预算。

## 11. 复现

远端（Linux 测试机，仓库根目录）：

```bash
# 第一次：整树同步到独立目录
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-gw -Push -Fresh

# 只编 / 跑本用例
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-gw -InRepo -Command \
  "cmake -S . -B build/linux -DCMAKE_BUILD_TYPE=Release &&
   cmake --build build/linux --target gateway_cdr_test -j 16 &&
   ./build/linux/gateway_cdr_test"

# ctest 单测
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-gw -InRepo -Command \
  "ctest --test-dir build/linux -R gateway_cdr --output-on-failure"
```

全量（构建 + 全部测试）：

```bash
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-gw -InRepo -Command \
  "bash scripts/build_linux.sh --clean --jobs 16"
```

本地（Linux）：

```bash
cmake -S . -B build/linux -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux --target gateway_cdr_test -j
ctest --test-dir build/linux -R gateway_cdr --output-on-failure
```

## 12. 交付物与参考

| 文件 | 说明 |
|---|---|
| [include/keel/gateway_cdr.h](../include/keel/gateway_cdr.h) | `CdrBridge`：通道 ↔ 裸 CDR 的双向桥（header-only） |
| [tests/gateway_cdr_test.cc](../tests/gateway_cdr_test.cc) | 12 组用例：往返 / 端序 / 版本 / bool / 嵌套 / 失败计数 / 吞吐 |
| [tests/gateway_cdr_bench_helper.cc](../tests/gateway_cdr_bench_helper.cc) | 吞吐测量的隔离翻译单元 |
| [include/keel/gateway.h](../include/keel/gateway.h) | 文件头增加指向 `gateway_cdr.h` 的说明；不反向 include |
| [CMakeLists.txt](../CMakeLists.txt) | 注册 `gateway_cdr_test`（含 helper 源文件） |
| [docs/00-index.md](00-index.md) | 文档索引新增本行 |
| [docs/32-cdr.md](32-cdr.md) | CDR 编解码的线格式 / 对齐 / 封装头 / 吞吐基线 |
| [docs/01-architecture.md](01-architecture.md) | 网关定位：DDS 在进程边界，不在控制环 |
| [docs/16-dependencies.md](16-dependencies.md) | 对端实现的依赖政策 |

参考：

* OMG CDR / GIOP：Common Data Representation。
* OMG DDS-XTypes 1.3 §7.4：XCDR1 `MAXALIGN=8`、XCDR2 `MAXALIGN=4`、
  DHEADER / EMHEADER。
* OMG DDSI-RTPS 2.5 §10：Encapsulation Header 与 `SerializedPayload`。
* [32-cdr.md](32-cdr.md)：本仓库 CDR 实现的逐字节黄金字节与吞吐基线。
* Fast DDS / Cyclone DDS 的生成代码：嵌套结构体不做整体对齐。
