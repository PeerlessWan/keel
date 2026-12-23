# 21 · CDR 编解码：从零拷贝 POD 到 DDS 线格式

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。
> 说明：x86-64 真机（GCC 13.3 Release，另跑 Debug + ASan/UBSan）；**aarch64 未实机验证**。

## 1. 结论摘要

`include/keel/cdr.h` 实现了 keel 零拷贝 POD 与 DDS CDR 之间的双向编解码：

| 能力 | 状态 | 证据 |
|---|---|---|
| 小端 / 大端 CDR（CDR_LE / CDR_BE） | 已实现 | `{Scalars,uint8..double,bool}` 四组黄金字节逐字节比对 |
| XCDR1（MAXALIGN=8）与 XCDR2（MAXALIGN=4） | 已实现 | `{uint8,uint64}`：XCDR1 16 字节 / XCDR2 12 字节 |
| 定长数组、嵌套结构体、结构体数组 | 已实现 | `float[8]`、`Pose`/`NavState`、`LongTailPair`、`WeirdPair` 往返 |
| `bool` 规范化为 1 字节 0/1 | 已实现 | 黄金字节末字节 `01` |
| IEEE-754 位模式整体字节序反转 | 已实现 | `1.5f` BE `3F C0 00 00` / LE `00 00 C0 3F`；`-2.0` 同理 |
| 容量不足 / 截断输入 / 非法描述 | 拒绝且不写内存 | `cdr_test` 边界用例 + ASan/UBSan |
| 与 `idl::Validate` 一致 | 先 Validate 再展开 | 非法描述全部被拒，不崩溃 |
| 1 KB 结构体吞吐 | 见 §9 | Codec 7.3–12.8 GB/s；自由函数约 1 GB/s |

**最重要的一条结论（与任务书的字面期望不同）**：任务书同时要求
“`uint64` 在偏移 4 时跳到 8”和“`{uint8 a; uint64 b;}` 编码为 `1+3+8=12`”。
这两条**不可能同时成立**：

| 版本 | 8 字节类型的对齐 | `{uint8,uint64}` | `{uint32,uint64}` 里 `uint64` 的位置 |
|---|---|---|---|
| XCDR1（classic CDR，ROS 2 默认） | 8 | 1 + 7 pad + 8 = **16** | 偏移 4 → **8** |
| XCDR2（PLAIN_CDR2，DDS-XTypes 1.3） | 4（封顶） | 1 + 3 pad + 8 = **12** | 偏移 4 → **4** |

实现同时支持两种模式，默认 `kCdrLE`（XCDR1 + 小端），与 ROS 2 / Fast DDS 的
默认 `CDR_LE` 对齐。任务书写下的 12 是 XCDR2 口径；见 §5 的逐字节证据。

## 2. 为什么需要这一层

`idl.h` 的线上格式就是结构体内存布局：发布者把 POD 原样写进共享内存槽位，订阅者
`reinterpret_cast`。这个格式只对同端序、同 ABI、同 `layout_hash` 的两端成立，而
DDS 的 CDR 至少有三处不兼容：

1. **端序**：keel 是本机小端；DDS 可以是大端，也可以是带标志的小端。
2. **对齐与填充**：CDR 在字段之间插入对齐 padding，编码长度通常不等于 `sizeof(T)`。
3. **语义**：`bool` 必须是 1 字节 0/1；定长数组不写长度前缀；嵌套结构体按字段逐个
   重排，不能整块 `memcpy`。

`gateway.h` 已经规定“类型转换与 QoS 映射由 `IPeerTransport` 的具体实现负责”。
所以本层不进入控制环，而是放在 DDS/ROS 2 transport 内部：出方向把 Keel 槽位里的
POD 编码成 CDR 再交给 DDS；入方向把 DDS 载荷解码成 POD，再按 `payload_bytes`
交给 `Gateway`。这样 `Gateway` 的固定帧长契约仍然成立，CDR 的变长特性只在
transport 内部消化。

## 3. 线格式规则

### 3.1 端序

| `Encoding::endianness` | 封装头 identifier | 8 字节值在流里的字节 |
|---|---|---|
| `kLittle` | `0x0001`（CDR_LE） | 低字节先写 |
| `kBig` | `0x0000`（CDR_BE） | 高字节先写 |
| `kCdr2LE` | `0x0011`（CDR2_LE） | 低字节先写，对齐封顶 4 |
| `kCdr2BE` | `0x0010`（CDR2_BE） | 高字节先写，对齐封顶 4 |

浮点不做“逐字段处理”：`float` 的 4 字节位模式和 `double` 的 8 字节位模式各自
整体反转。测试用 `1.5f = 0x3FC00000` 和 `-2.0 = 0xC000000000000000` 钉住了这一点。

### 3.2 对齐原点

CDR 对齐是相对**流起点**的偏移，不是相对 POD 地址，也不是相对缓冲区在内存里的
绝对地址：

* `Encode(desc, pod, buf, cap)` 把 `buf[0]` 当作原点；
* `EncodeEncapsulated` 把 4 字节封装头写到 `buf[0..4)`，载荷从 `buf+4` 开始，
  原点也在 `buf+4`。这正是 DDS 的规则：alignment origin is the first octet after
  the encapsulation header。

测试里用 `AlignProbe{uint8 a; uint64 b;}` 验证：XCDR1 载荷 16 字节，封装后总长
20 字节，`b` 在载荷偏移 8（整缓冲区偏移 12）。如果错误地从 `buf` 起算，`b` 会
落在整缓冲区偏移 8，总长只有 16——测试会直接失败。

### 3.3 原语、结构体、数组

| 类型 | 线格式宽度 | XCDR1 对齐 | XCDR2 对齐 |
|---|---|---|---|
| `bool` / `char` / `byte` / `octet` / `int8` / `uint8` | 1 | 1 | 1 |
| `int16` / `uint16` | 2 | 2 | 2 |
| `int32` / `uint32` / `float32` | 4 | 4 | 4 |
| `int64` / `uint64` / `float64` | 8 | 8 | 4 |

规则：

* **结构体**是成员的拼接，**不做结构体整体对齐**。每个成员按自己的线格式对齐写
  到当前流偏移；不存在“先把流对齐到 `alignof(T)` 再写成员”的步骤。嵌套结构体
  和结构体数组都一样。因此同一个结构体在不同起始偏移下的编码长度可能不同。
* **定长数组**不写长度前缀；元素个数 = `FieldDesc::size / 元素宽度`。数组前只
  对第一个元素做元素对齐（元素宽度是对齐的整数倍，后续元素自然满足）；结构体
  数组则每个元素直接接着写，元素内部成员各自对齐。
* **尾部 ABI 填充不编码**。`gen_idl` 生成的 `tail_padding` / `tail_paddingN`
  字段是 `idl::Validate` 要求的“显式覆盖”，不是 CDR 数据。本实现只跳过满足
  “字段表最后一个字段 + `offset + size == desc.size` + `uint8` + 名字前缀”的字段；
  同名的真实数据字段只要不在末尾/不覆盖到类型尾部，就按普通数据编码。

关于“结构体不做整体对齐”，这里给出来源，因为它是本实现里最容易写错的一条：

* Cyclone DDS 的 `dds_stream_write_arrBO` 对结构体数组逐元素调用
  `dds_stream_write_implBO`，中间没有 `align(struct)`；每个成员自己的
  `dds_os_putN` 负责对齐。
* Fast DDS 的生成代码里，嵌套结构体成员直接 `scdr << m_nested;`，进入
  `Nested::serialize` 后从第一个成员开始，也没有结构体级 `align`。
* DDS-XTypes 的 `XCDR << {O : MSTRUCT_TYPE}` 展开式本身就是
  `{O.member[i]}*`，没有 `ALIGN(O)`。

所以 `Outer{uint32 tag; Inner inner;}`（`Inner{uint8 a; uint16 b; uint64 c;}`）
的 CDR 长度是 16，不是 `sizeof(Outer)==24`：

```text
offset: 0        4   5   6      8                 16
        tag(4)   a   pad b(2)   c(8)              end
```

`Inner` 在 C++ 里被放在 `Outer` 偏移 8（`alignof(Inner)==8`），但在 CDR 里它的
`a` 直接写在 `tag` 后面。这是线格式与内存布局不同的最直观例子。

### 3.4 封装头

`EncodeEncapsulated` / `DecodeEncapsulated` 处理 4 字节 Encapsulation Header：

```text
[0..1] representation identifier（永远大端）
[2..3] options（大端；本实现写 0）
[4..]  CDR 载荷（对齐原点）
```

支持 `CDR_BE=0x0000`、`CDR_LE=0x0001`、`CDR2_BE=0x0010`、`CDR2_LE=0x0011`。
未知 identifier（例如 mutable 的 `PL_CDR_*`）明确返回 false，不猜。

### 3.5 填充字节

CDR 规范只要求对齐，padding 的取值“未指定”。本实现统一写 0，保证相同输入产生
逐字节相同的输出，也避免把栈上的旧字节漏到网线上。`Decode` 不校验 padding 的
值，只按对齐规则跳过。

## 4. API

任务书要求的三个函数签名原样保留；需要显式选编码时用多一个 `Encoding` 的重载：

```cpp
namespace keel { namespace cdr {

size_t EncodedSize(const idl::TypeDesc& desc);
size_t Encode(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap);
bool Decode(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod);

// 重载：显式指定端序 / 版本
size_t EncodedSize(const idl::TypeDesc& desc, Encoding enc);
size_t Encode(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap,
              Encoding enc);
bool Decode(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod,
            Encoding enc);

}}
```

失败语义：

* `Encode` 返回 0，且**一个字节都不写**（容量在入口检查；非法描述在编译阶段拒绝）。
* `Decode` 返回 false，且**一个字节都不写**（`len` 在入口检查；之后没有失败分支）。
* `Decode` 接受 `len > 编码长度`，多余尾部字节被忽略——网关固定帧长的补 0 正好适用。
* `EncodedSize` 在描述非法、嵌套类型未注册或参数非法时返回 0。

热路径应预编译 `Codec`：

```cpp
std::string error;
const auto codec = keel::cdr::Codec::Compile(kNavDesc, keel::cdr::kCdrLE, &error);
if (!codec.valid()) { /* error 里有具体原因 */ }

std::byte frame[256];
const size_t n = codec.Encode(&nav, frame, sizeof(frame));
NavState out;
if (!codec.Decode(frame, n, &out)) { /* 截断 */ }
```

`Codec` 编译后只读，可多线程并发调用。`Codec::Compile` 会调用 `idl::Validate`
并递归展开嵌套类型，所以它适合在部署/启动阶段做一次；三个自由函数每次调用都
重新编译一遍，适合低频路径，实测约 1 GB/s（见 §9）。

### 4.1 嵌套类型注册

`TypeDesc` 是扁平描述：`FieldDesc` 只有 `type_name` 字符串，没有指向嵌套
`TypeDesc` 的指针。因此嵌套结构体必须先注册：

```cpp
keel::cdr::RegisterType(kPoseDesc);
keel::cdr::RegisterType(kNavDesc);
```

注册表按 `type_name` 索引，保存 `TypeDesc` 的副本；`fields` 指向的字段表必须比
所有 `Codec` 活得久。同名同布局重复注册幂等；同名不同布局返回 false，不覆盖。
内建类型名（`uint64`、`float32` 等）不需要注册。

### 4.2 放进 `IPeerTransport`

`Gateway` 本身不调用 CDR；它按 `payload_bytes` 转发字节。推荐在 DDS transport
实现里这样做：

```cpp
struct Route {
    keel::cdr::Codec codec;     // Compile(desc, kCdrLE) at Start()
    const idl::TypeDesc* desc;  // desc->size == Keel payload_bytes
    DdsWriter writer;
    std::vector<std::byte> cdr_buf;  // >= EncapsulatedSize(desc)
};

// outbound: Keel POD -> CDR
bool Send(const std::string& topic, const void* data, size_t len) {
    Route& r = routes_.at(topic);
    if (len != r.desc->size) return false;
    const size_t n = keel::cdr::EncodeEncapsulated(*r.desc, data, r.cdr_buf.data(),
                                                  r.cdr_buf.size(), keel::cdr::kCdrLE);
    return n != 0 && r.writer.Write(r.cdr_buf.data(), n);
}

// inbound: CDR -> Keel POD（Gateway 的 payload_bytes 固定为 desc->size）
bool Poll(std::string* topic, std::vector<uint8_t>* payload) {
    // ... DDS take ...
    Route& r = routes_.at(*topic);
    payload->resize(r.desc->size);
    return keel::cdr::DecodeEncapsulated(*r.desc, cdr_data, cdr_len, payload->data());
}
```

注意入方向必须返回 `desc->size` 字节的 POD，而不是 CDR 长度；否则
`Gateway::PollInbound` 会按 `payload_bytes` 补 0，把 CDR 的语义弄坏。

> 现成的、可单测的封装见 [34-gateway-cdr.md](34-gateway-cdr.md) 的
> `keel::CdrBridge`（`include/keel/gateway_cdr.h`）：它把同一套尺寸规则与
> 失败计数固化成“通道 ↔ 裸 CDR 载荷”的双向桥，并给出 1 KB / 64 KB 的实测
> 吞吐与 `verify_after_decode` 的代价。本节的 transport 内嵌方案仍然适用于
> 多 topic 的 `Gateway` 路由。

## 5. 12 与 16：任务书的两个数字属于两个版本

任务书 §“必须做对的细节 2”写“`uint64` 在偏移 4 时要跳到 8”，而测试第 3 条写
`{uint8 a; uint64 b;}` 的编码长度是 12。用 Python 的 `struct` 手工构造，可以得到
两段都正确的字节，但它们对应不同版本：

```python
import struct
# XCDR1: uint64 对齐 8 -> 1 + 7 pad + 8 = 16
struct.pack(">B", 0x12) + b"\x00"*7 + struct.pack(">Q", 0x0102030405060708)
# XCDR2: uint64 对齐 4 -> 1 + 3 pad + 8 = 12
struct.pack(">B", 0x12) + b"\x00"*3 + struct.pack(">Q", 0x0102030405060708)
```

| 用例 | XCDR1（默认） | XCDR2 | `sizeof` |
|---|---|---|---|
| `{uint8 a; uint8 b; uint64 c;}` | 1 + 1 + 6 + 8 = 16 | 1 + 1 + 2 + 8 = 12 | 16 |
| `{uint8 a; uint64 b;}` | 1 + 7 + 8 = 16 | 1 + 3 + 8 = 12 | 16 |
| `{uint32 a; uint64 b;}` | 4 + 4 + 8 = 16（b 在 8） | 4 + 0 + 8 = 12（b 在 4） | 16 |

测试同时断言了这两组值（`TestAlignment`），并把默认值定成 `kCdrLE`（XCDR1）。
如果部署端明确协商到 XCDR2，把 `Encoding` 换成 `kCdr2LE` 即可；两者共用同一套
字节序、边界和嵌套逻辑，只有对齐上限不同。

## 6. 实现方式

### 6.1 先编译成操作序列

`Codec::Compile` 做四件事：

1. 对每个用到的 `TypeDesc` 调用 `idl::Validate`（抓越界、重叠、覆盖不全、
   哈希过期等）。这一步保证“非法描述被拒绝而不是崩溃”。
2. 按字段表顺序递归展开嵌套类型（用注册表解析 `type_name`），记录嵌套环和
   最大深度 64。
3. 把每个字段变成两种操作：`Align(n)` 或 `Scalar(kind, pod_offset, count)`。
   `kind` 只按**线格式宽度**分类：1/2/4/8 字节和 bool。有符号/无符号/浮点
   在字节序转换上是同一件事（都是位模式反转），所以不需要区分。
4. `Finalize` 顺序扫一遍，把所有 `stream_offset` 和 `encoded_size_` 一次算好。
   编码/解码热路径因此不再做取模，`Decode` 的 `len` 检查是唯一可能失败的关卡。

### 6.2 Encode

* 入口检查 `valid_`、空指针、`cap < encoded_size_`；不满足直接返回 0，不写任何字节。
* 按 `stream_offset` 写每个标量。小端主机写小端就是 `memcpy`；大端或反方向时
  逐值 `bswap`。浮点走 4/8 字节无符号位模式，和整数共用同一套转换。
* 对齐空洞统一填 0（见 §3.5）。
* `bool`：读 POD 的 1 字节，写 `0/1`；`kBytes1` 数组直接整块 `memcpy`。

### 6.3 Decode

* 入口检查 `len >= encoded_size_`；不满足返回 false，POD 一个字节不改。
* 之后按操作序列写 POD，不再有失败分支。因此解码是“要么全写，要么全不写”，
  不会留下半解码的 POD。
* 尾部多余字节忽略；不校验 padding 值。
* 只写描述表覆盖的字段；POD 的 C++ padding 字节保持调用方原值，所以不要用
  `memcmp` 比较整个结构体。
* `bool`：任何非 0 字节都解成 true（比只接受 0/1 宽松；DDS 写入端应写 0/1）。

### 6.4 边界与 DoS

* `field.size % wire_size != 0`、嵌套类型未注册、嵌套环、深度 > 64、
  展开后的操作数 > 1M：全部在 `Compile` 阶段拒绝。
* 所有 POD 偏移用 64 位累加后检查 `<= UINT32_MAX`，不会因嵌套层数多而绕回。
* 编码长度用 64 位累加并检查 `size_t` 溢出。
* 读 POD 一律用 `memcpy`，不对字段地址做对齐假设；手动描述表里的非对齐字段也
  不会触发 UB。

### 6.5 线程模型

* `Codec` 编译后只读，可多线程并发 `Encode` / `Decode`；不要并发调用
  `Codec::Build`（它是 `Compile` 的私有阶段）。
* 注册表用 `std::mutex` 保护；建议启动阶段注册完，之后只读。
* 自由函数每次调用都会 `Compile`，不要在数据面循环里用。

## 7. 跨字节序验证

### 7.1 黄金字节

`Scalars` 的 11 个标量取值：

```text
u8=0xAB, u16=0x1234, u32=0x89ABCDEF, u64=0x0123456789ABCDEF,
i8=-128, i16=-32768, i32=-2147483647, i64=-0x0123456789ABCDEF,
f32=1.5f, f64=-2.0, flag=true
```

Python `struct` 生成的 XCDR1 大端 49 字节（测试里的 `kScalarsCdrBe`）：

```text
AB 00 12 34 89 AB CD EF 01 23 45 67 89 AB CD EF
80 00 80 00 80 00 00 01 FE DC BA 98 76 54 32 11
3F C0 00 00 00 00 00 00 C0 00 00 00 00 00 00 00
01
```

小端 49 字节（`kScalarsCdrLe`）：

```text
AB 00 34 12 EF CD AB 89 EF CD AB 89 67 45 23 01
80 00 00 80 01 00 00 80 11 32 54 76 98 BA DC FE
00 00 C0 3F 00 00 00 00 00 00 00 00 00 00 00 C0
01
```

测试做两件事：

1. `Decode` 这段已知字节，逐字段等于原值；
2. `Encode` 同样输入，输出与黄金字节 `memcmp == 0`。

所以“能解码”不是自证：编码结果也被同一段外部生成的字节钉住了。

### 7.2 浮点位模式

上表中 `f32=1.5f`：

| 端序 | 偏移 32..35 |
|---|---|
| BE | `3F C0 00 00` |
| LE | `00 00 C0 3F` |

`f64=-2.0`：

| 端序 | 偏移 40..47 |
|---|---|
| BE | `C0 00 00 00 00 00 00 00` |
| LE | `00 00 00 00 00 00 00 C0` |

如果按“字段”而不是按 8 字节位模式反转，会得到错误的组合；测试用整段 8 字节比对，
能直接抓到。

### 7.3 XCDR2 的黄金字节

同一组值在 XCDR2 下是 45 字节：`f64` 的对齐从 8 降到 4，`f32` 之后不再有 4 字节
空洞。测试里对应 `kScalarsCdr2Be` / `kScalarsCdr2Le`，长度和逐字节内容都做了
`static_assert` / `CheckBytes`。

## 8. 编码长度与 `sizeof` 的实测差异

`cdr_test` 启动时打印的对照（也是测试断言的值）：

| 类型 | `sizeof` | XCDR1 | XCDR2 | 差异原因 |
|---|---:|---:|---:|---|
| `Scalars`（11 个标量 + 7 尾部填充） | 56 | 49 | 45 | 尾部填充不编码；XCDR2 的 `f64` 少 4 字节 pad |
| `AlignProbe{uint8,uint64}` | 16 | 16 | 12 | XCDR1 的填充与 C++ 成员间填充相同；XCDR2 只 pad 3 |
| `OffsetProbe{uint32,uint64}` | 16 | 16 | 12 | 同上；XCDR2 的 `b` 落在偏移 4 |
| `TailProbe{uint32,uint8,tail_padding[3]}` | 8 | 5 | 5 | 尾部 3 字节 ABI 填充不编码 |
| `NavState`（嵌套 `Pose` + 尾部填充） | 32 | 29 | 29 | 尾部 3 字节不编码 |
| `Outer{uint32,Inner}` | 24 | 16 | 16 | 结构体不做整体对齐；`Inner.a` 紧接 `tag` |
| `LongTailPair`（`{uint64,uint8}` 数组） | 32 | 25 | 21 | 第二个元素从 9 开始，`uint64` 再自己对齐 |
| `WeirdPair`（`{uint8,uint64,uint8}` 数组） | 48 | 33 | 25 | 第二个元素的 `a` 在 17，`b` 才对到 24 |
| `SensorFrame`（`float[8]`） | 48 | 48 | 48 | 布局恰好无空洞，数组无长度前缀 |
| `BigFrame`（1 KB 性能样本） | 1024 | 1020 | 1020 | 尾部 4 字节不编码 |

**结论：CDR 长度通常不等于 `sizeof(T)`，而且嵌套结构体的线格式长度还取决于它在
流里的起始偏移。** 任何“先算 `nested.EncodedSize()` 再拼接”的优化都必须按流
偏移重新算，不能简单累加。

## 9. 性能

测试方法（`tests/cdr_test.cc` + `tests/cdr_bench_helper.cc`）：

* 1 KB 结构体 `BigFrame`：`uint64 + double[64] + uint32[64] + uint8[240] + uint32 + 4`，
  `sizeof=1024`，CDR=1020；
* 每轮 50,000 次（自由函数 10,000 次），取 `steady_clock` 墙钟；
* 编解码调用放在**单独翻译单元**，避免编译器把相同输入的循环提到循环外；
* Release `-O2`，x86-64（Ubuntu 24.04，GCC 13.3）。

| 路径 | 编码 | 解码 |
|---|---:|---:|
| `Codec` XCDR1 LE | 7,562 MB/s | 8,999 MB/s |
| `Codec` XCDR1 BE | 10,845 MB/s | 12,130 MB/s |
| 自由函数 XCDR1 LE | 1,001 MB/s | 1,022 MB/s |

三次运行的波动范围：

| 路径 | 编码范围 | 解码范围 |
|---|---|---:|
| `Codec` XCDR1 LE | 7.3–7.9 GB/s | 8.6–10.6 GB/s |
| `Codec` XCDR1 BE | 10.5–11.2 GB/s | 11.4–12.8 GB/s |
| 自由函数 XCDR1 LE | 0.92–1.02 GB/s | 0.94–1.03 GB/s |

Debug + ASan/UBSan 下同一测试 `Codec` 约 1.8–2.1 GB/s、自由函数约 125–133 MB/s，
全部通过。数字偏乐观的原因：1020 字节完全在 L1，且没有 DDS 写队列、系统调用和
序列化后的拷贝。真实网关的单帧预算应把 CDR 之外的 transport 开销一起算进去。
BE 在这台机器上反而比 LE 快，主要是 GCC 对两种循环的向量化差异；两者同一量级，
不构成选型依据。

## 10. 测试矩阵

| 任务书要求 | 测试函数 | 关键断言 |
|---|---|---|
| 1. 标量往返 | `TestScalarRoundTrip` | 11 个标量 × 4 种编码，字段逐个相等 |
| 2. 跨字节序黄金字节 | `TestKnownBytes` | 49 字节 BE/LE 与 Python 输出 `memcmp`；Decode 同段字节 |
| 3. 对齐 12 / 16 | `TestAlignment` | XCDR1=16、XCDR2=12；`uint64` 在偏移 4 时 XCDR1 跳到 8 |
| 4. 嵌套结构体 | `TestNested` | `NavState` 往返；`Outer` 不做结构体整体对齐 |
| 5. 定长数组 | `TestArrays` | `float[8]`、`uint8[7]`、`LongTailPair`、`WeirdPair` |
| 6. 容量不足 | `TestBounds` | `Encode` 返回 0 且缓冲区哨兵不变 |
| 7. 截断输入 | `TestBounds` | `Decode` 返回 false 且 POD 哨兵不变；尾部多余字节被忽略 |
| 8. 与 `Validate` 一致 | `TestInvalidDescriptions` | 越界/重叠/覆盖/重名/坏哈希/未知类型/未注册/环全部拒绝 |
| 9. 1 KB 吞吐 | `TestPerformance` | Codec LE/BE 编解码 + 自由函数路径 |

额外覆盖：`TestRegistry`（幂等注册、同名不同布局拒绝、注销后重新注册）、
`TestEncapsulation`（4 字节大端头、`buf+4` 对齐原点、未知 identifier、截断）、
`TestApiSignatures`（任务书三个自由函数的精确四参数签名）、ASan/UBSan
（Debug 构建，无越界/泄漏报告）。

## 11. 接真 DDS 还差什么

当前实现覆盖“定长、无指针、可零拷贝”的类型；下面这些不是补几行就能解决的，
它们会改变类型模型或长度计算：

1. **字符串**：CDR 是 4 字节长度 + 内容（XCDR1 含结尾 `\0`；XCDR2 的规则和
   对齐不同）。`TypeDesc` 没有“这是字符串”的字段类型，也没有长度上限。
2. **可变长 sequence**：4 字节元素个数 + 元素；XCDR2 对非 primitive 还要
   DHEADER。当前只有定长数组。
3. **optional**：XCDR1 用参数列表/成员头，XCDR2 用 1 字节 presence。长度和
   对齐都取决于“是否出现”。
4. **union / enum / bitmask**：union 需要 discriminator + 分支；enum 在不同
   CDR 版本里的宽度不同。`TypeDesc` 都无法表达。
5. **XCDR2 的 DHEADER / EMHEADER / PL_CDR**：本实现的 XCDR2 只覆盖 FINAL 类型
   的 PLAIN_CDR2；appendable / mutable、`PL_CDR_BE/LE`（0x0002/0x0003）和
   member header 都没有实现。封装头解析也会明确拒绝未知 identifier。
6. **key-only 序列化**：DDS keyed topic 需要按 key 字段集合单独编码，
   并计算 key hash。`TypeDesc` 没有 key 标记。
7. **TypeObject / TypeIdentifier / 类型一致性**：`layout_hash` 只能保证 keel
   两端布局一致，不能和 DDS 的类型系统互认。接真 DDS 需要 type name +
   TypeObject（或厂商的 type support）做发现期一致性校验。
8. **DDS 发现与 QoS**：topic 类型名、reliability、durability、deadline、
   liveliness、partition 等映射不在 CDR 层，但网关必须实现，否则连不上。
9. **固定帧长 vs 变长负载**：`GatewayConfig::payload_bytes` 是固定值。本层
   能保证定长类型的 CDR 长度固定；一旦引入 string/sequence，就必须改成
   “最大帧长 + 实际长度”或把长度编码在载荷内，不能继续让网关按固定长度截断。
10. **性能与内存**：每帧一次 encode/decode 拷贝；没有零拷贝 DDS 写入、
    没有 SIMD 显式优化、没有 per-route 缓冲池。真实网关还要处理 DDS 的
    分配器、线程池和背压。
11. **安全**：CDR 不是安全协议。序列化层需要长度上限、递归上限（已有 64/
    1M 的粗粒度限制）、以及针对 sequence/string 的严格分配上限；否则恶意
    载荷可以造成内存放大。认证/加密要由 DDS Security 或传输层负责。
12. **类型描述的生命周期**：注册表保存 `TypeDesc` 副本和字段表指针；字段表
    必须与进程同寿。没有动态 schema/热更新，也没有跨进程序列化描述。
13. **其他原语**：`long double`、128 位整数、`wchar`/`wstring`、定点数没有
    支持；`bool` 解码接受任意非 0 值（宽松），没有做严格 0/1 校验。
14. **XCDR2 options**：封装头 options 的低 2 位是尾部 padding 数，当前忽略；
    解码允许尾部多余字节，所以不影响本实现的定长类型，但做严格长度校验时要补。
15. **header-only 注册表的 DSO 边界**：`GetRegistry()` 是 header 里的 inline
    函数局部静态。默认符号可见性下全程序一份；如果 CDR 代码被编进多个
    `-fvisibility=hidden` 的插件，每个 DSO 可能各有一份注册表。多 DSO 网关应把
    `Compile` 和注册放在同一个模块，或改成显式传入嵌套描述。

## 12. 复现

远端（Linux 测试机，在仓库根目录）：

```bash
bash scripts/remote.sh -Target x86 -Dir /tmp/keel-cdr -Push
bash scripts/remote.sh -Target x86 -Dir /tmp/keel-cdr -InRepo -Command \
  "cmake -S . -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build --target cdr_test -j 4 && ./build/cdr_test"
```

本地（Linux）：

```bash
cmake -S . -B build/linux -DCMAKE_BUILD_TYPE=Release
cmake --build build/linux --target cdr_test -j
ctest --test-dir build/linux -R cdr --output-on-failure
```

ASan/UBSan：

```bash
cmake -S . -B build/asan -DCMAKE_BUILD_TYPE=Debug
cmake --build build/asan --target cdr_test -j
build/asan/cdr_test
```

## 13. 交付物与参考

新增 / 修改：

| 文件 | 说明 |
|---|---|
| [include/keel/cdr.h](../include/keel/cdr.h) | CDR 编解码实现（header-only） |
| [tests/cdr_test.cc](../tests/cdr_test.cc) | 九类测试 + 对齐/嵌套/数组/封装/非法描述 |
| [tests/cdr_bench_helper.cc](../tests/cdr_bench_helper.cc) | 吞吐测量的隔离翻译单元 |
| [CMakeLists.txt](../CMakeLists.txt) | 注册 `cdr_test`（含 helper 源文件） |
| [docs/21-cdr.md](21-cdr.md) | 本文 |

参考：

* OMG CDR / GIOP：Common Data Representation。
* OMG DDS-XTypes 1.3 §7.4：XCDR1 `MAXALIGN=8`，XCDR2 `MAXALIGN=4`，
  DHEADER/EMHEADER 规则。
* OMG DDSI-RTPS 2.5 §10：Encapsulation Header 与 SerializedPayload。
* Cyclone DDS `dds_cdrstream_write.part.h`：结构体数组逐元素调用，
  成员各自对齐，没有结构体级 align。
* Fast DDS 生成代码：嵌套结构体成员直接调用 `serialize`，没有结构体级 align。
* [Python struct](https://docs.python.org/3/library/struct.html)：本文黄金字节的生成工具。
