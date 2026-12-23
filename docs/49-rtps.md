# 49 · RTPS 最小子集：Header + DATA + SPDP

状态：**已完成（最小子集 + SPDP）**。实现 `include/keel/rtps.h`，测试
`tests/rtps_test.cc`（23 组，其中 10 组是 SPDP）。x86-64 / GCC 13.3 /
Release 下全量 `ctest` **80/80 通过**；同一份测试在 Debug + ASan + UBSan
构建下也通过（无越界 / 泄漏报告）；44 个公开头文件全部自包含可编译。

本文回答四个问题：写了哪几个子消息与哪些发现参数；哪些字段逐条对照了规范、
哪些只有实现交叉验证、哪些不确定；round-trip / 黄金字节的证据在哪；以及
会话在 `include/keel/net/rtps_session.h`（不进 `rtps.h`，因此不把套接字状态机编进每个线格式测试）。`tests/gap_d_test.cc` 覆盖多子消息、SPDP 租约、SEDP 按 topic+类型匹配、有界重传和分片。没有 Cyclone/Fast DDS 时 `gap_d_peer_test` 打印 `SKIP need=cyclonedds|fastdds` 并返回 77，不算通过。对打命令见 [51](51-interop.md)。

---

## 1. 结论摘要

* **实现了什么**：RTPS 2.3 的 20 字节 Header、一个 DATA 子消息（`0x15`）的
  固定字段 + `serializedPayload`、SerializedPayload 开头的 4 字节
  Encapsulation Header，以及 **SPDP participant 发现**（内置端点 / 端口常量、
  ParticipantProxy 的 ParameterList 编解码、`SerializeSpdp` / `ParseSpdp`）。
* **能做什么**：把 `CdrBridge` 产出的裸 CDR 字节补成一条**结构完整、字段
  自洽**的 RTPS Message，并能把这样一条 Message 拆回 CDR；LE / BE 两套
  端序都支持，round-trip 逐字节可逆。SPDP 方向能写出对端可解析的
  participant 公告（含 locator / lease / builtin endpoint 位图），也能把对端
  的公告解析成 `ParticipantProxyData`。
* **会话层已经补上的**：多子消息、SPDP 租约、SEDP 按 topic+类型匹配、
  HEARTBEAT/ACKNACK、DATA_FRAG、inline QoS。实现见 `include/keel/net/rtps_session.h`。
  DATA 子消息在有载荷时必须置 D 位，否则对端按无载荷样本处理。
* **仍不能做的**：DDS-Security、完整 XTypes / TypeLookup、真 ROS 2 图订阅。
  对端缺席时 `gap_d_peer_test` 退出 77。
* **与任务书草稿的三处修正**（全部按规范，证据见 §5）：
  1. 子消息头的 `octetsToNextHeader` **跟随 E 位**，不是「永远小端」；
  2. `octetsToInlineQos` 在没有 inline QoS 时是 **16**，不是 0（0 才是错的）；
  3. Header 是 **4 + 2 + 2 + 12 = 20 字节**（version 是两个 octet、vendorId
     2 字节、guidPrefix 12 字节），草稿里的 `uint16_t` version + 12 字节
     vendorId + 16 字节 guidPrefix 会变成 36 字节。
  4. SPDP 的 PID / length **跟随封装头声明的 CDR 端序**，不是「永远小端」；
     「小端」只在 PL_CDR_LE 下成立（§5.4）。
* **测试**：`rtps_test` 23 组用例全过（x86-64 / GCC 13.3 / Release），
  全量 `ctest` 80/80；ASan + UBSan 构建下同样全过。逐字节黄金帧覆盖 LE 与
  BE；SPDP 的最小集 / 带 locator 集都有黄金字节；截断从 0 到 N-1 每个长度都
  拒绝且不写输出；缓冲不足时一个字节都不写；与 `CdrBridge` 的串联在 LE/BE
  下都走通。
* **成本**：1 KB 载荷的封装 + 解封（Serialize + Parse 一整帧 1064 B）
  约 **16–22 ns/帧**（45–61 Mframe/s；纯边界转换，含 memcpy，L1 常驻）。

---

## 2. 范围

| 做了 | 没做 |
|---|---|
| RTPS Header（magic / version / vendorId / guidPrefix） | **SEDP 端点发现**（publications / subscriptions） |
| DATA 子消息（`0x15`）的固定字段 | DATA_FRAG / NACK_FRAG / HEARTBEAT_FRAG |
| `serializedPayload` + 4 字节封装头 | inline QoS 参数列表（Q=1） |
| LE / BE 两种 E 位 | key-only（K=1）、dispose / unregister 语义 |
| 单 DATA、整帧长度严格自洽 | 一帧多个子消息（INFO_TS / INFO_DST / PAD） |
| 4 字节对齐补齐 | HEARTBEAT / ACKNACK / GAP、重传与可靠性 |
| `octetsToNextHeader = 0`（> 64 KB 单子消息） | 安全子消息、TypeObject |
| **SPDP 公告**（`SerializeSpdp` / `ParseSpdp`） | 发现数据的 dispose / unregister（key-only） |
| **ParameterList**（PID/length/sentinel/对齐/must-understand） | 多播 locator 列表、userData / propertyList / entityName |
| **ParticipantProxy**：guidPrefix / domainId / leaseDuration / builtinEndpointSet / protocolVersion / vendorId / expectsInlineQos / 两个单播 locator | participant 租约超时回收（状态机） |
| 内置端点常量：SPDP/SEDP/WLP 的 entityId、BuiltinEndpointSet 位、§9.6.1.3 端口 | 端口绑定 / 多播加入（本层只给常量，不碰 socket） |

边界的理由：这些特性每一个都会改变**状态机**（发现、匹配、重传、重组），
而不是在 DATA 后面多加几个字节。把它们塞进一个「序列化函数」里只会得到一个
谁都不像的半成品；正确的接法是让 `rtps.h` 只做**帧格式**，发现 / 可靠性交给
真正的 DDS 栈或下一层的 session 管理。

SPDP 是这条边界上的一个例外，因为它的**线格式**可以独立成层：一条公告就是
「Header + DATA + 一个 ParameterList」，没有跨报文状态。所以本文件把它做成
纯编解码（`SerializeSpdp` / `ParseSpdp`），**不**做发送定时器、lease 超时
回收、guidPrefix 分配——那些属于 session 层。SEDP 同样可以照这个层次加，但
它要跟 endpoint 匹配 / QoS 一致性绑定，本文件暂不碰。

---

## 3. 线格式

### 3.1 整帧

```
偏移  长度  字段
0     4     'R' 'T' 'P' 'S'                      magic（§9.4.4）
4     1     protocolVersion.major（默认 2）
5     1     protocolVersion.minor（默认 3）
6     2     vendorId（Keel 占位 0x01,0xF0）
8     12    guidPrefix
------------------------------------------------------------------
20    1     submessageId = 0x15 (DATA)           SubmessageHeader（§9.4.5.1）
21    1     flags = E | Q | D | K
22    2     octetsToNextHeader（跟随 E；0 = 最后一条）
------------------------------------------------------------------
24    2     extraFlags = 0                       DATA 内容（§9.4.5.3）
26    2     octetsToInlineQos = 16
28    4     readerId
32    4     writerId
36    8     writerSN（跟随 E）
44    n     serializedPayload = 封装头(4) + CDR 载荷 + 0 补齐到 4 的倍数
```

* 子消息内容长度 = `20 + n`；整帧 = `24 + 内容长度`。
* flags：`E=0x01`（1=小端）、`Q=0x02`（inline QoS）、`D=0x04`（数据）、
  `K=0x08`（key）。本实现只写 `E | D`（有载荷时 `0x05`，无载荷时 `0x01`）。
* §9.4.1 要求每条子消息相对 Message 起点 4 字节对齐；20 B 头 + 4 B 子消息头
  之后载荷补齐到 4 的倍数。**补的 0 属于 `serializedPayload`**（RTPS 没有
  单独的载荷长度字段，接收方用 `octetsToNextHeader` 减固定字段得到长度）。
* 单条子消息内容超过 65535 B 时 `octetsToNextHeader` 写 0（§9.4.5.1.3：
  「最后一条子消息，延伸到 Message 末尾」），由整帧长度定界。

### 3.2 一条真实的 48 字节帧（测试里的黄金字节）

```
52 54 50 53 02 03 01 F0 00 00 00 00 00 00 00 00 00 00 00 00
15 05 18 00
00 00 10 00
00 00 00 00
00 00 01 02
08 07 06 05 04 03 02 01
00 01 00 00
```

解释：Header（20 B，guidPrefix 全 0）；`0x15` = DATA；`0x05` = E|D；
`0x0018` = 24 = 20 固定 + 4 载荷（小端 `18 00`）；`extraFlags=0`；
`octetsToInlineQos=16`（`10 00`）；readerId = ENTITYID_UNKNOWN；
writerId = `00 00 01 02`（key 0x000001 + kind 0x02）；writerSN =
0x0102030405060708（小端）；payload = `00 01 00 00`（CDR_LE 封装头，空载荷）。

BE 版本只改三处：`flags=0x04`（E=0）、`octetsToNextHeader=00 18`、
`octetsToInlineQos=00 10`、writerSN `01 02 … 08`；**EntityId 不变**。

### 3.3 SPDP：一条公告的线格式

SPDP 没有专用子消息。一条 participant 公告就是：

```
Header(20) | DATA(0x15) | serializedPayload
                          = 封装头(4, PL_CDR_LE) + ParameterList
```

* **DATA 子消息**：`writerId = ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER`
  （线上 `00 01 00 C2`），`readerId = ENTITYID_UNKNOWN`（全 0），`D=1`、
  `Q=0`、`K=0`；`E=1`（小端），`octetsToInlineQos = 16`。
* **封装头**：`scheme = PL_CDR_LE {0x00,0x03}`，`options = 0`。§10.3 表 10.1
  规定发现内置端点的 `serializedPayload` 只能用 `PL_CDR_BE` / `PL_CDR_LE`
  （ParameterList 表示），不能用裸 `CDR_LE`——这条约束是「为什么载荷里又是
  一对 PID/length」的来源。
* **ParameterList**（§9.4.2.11）：

```
  偏移（相对列表起点，恒 4 字节对齐）
  +0  2  PID（ushort，端序 = 封装头的 CDR 端序）
  +2  2  length（ushort，**含 CDR 填充**，恒为 4 的倍数）
  +4  n  value（n = length）
  ...     下一个参数 or PID_SENTINEL
  +0  2  PID_SENTINEL = 0x0001
  +2  2  length（忽略；本实现写 0）
```

* 每个参数的 value 从 4 字节边界开始；§9.4.2.11 明确「CDR 流为每个参数
  逻辑重置」（没有前导填充），所以 value 直接落在 length 之后。
* 同一个 PID 可以重复出现，表示「同一字段的多个值」——locator 列表就是这么
  编的（每个 locator 一个参数）。本子集只保留最后一个。
* 未知 PID：bit `0x4000`（must-understand）置位则整条消息作废；不置位则跳过
  （§9.4.2.11 表 9.6）。bit `0x8000` 是厂商私有区间。

本子集写出的参数（顺序固定，方便黄金字节对照）：

| 顺序 | PID | 值 | 字节数 | 出现条件 |
|---|---|---|---|---|
| 1 | `PID_PROTOCOL_VERSION` 0x0015 | `{major, minor}` | 8 | 总是 |
| 2 | `PID_VENDORID` 0x0016 | 2 octet | 8 | 总是 |
| 3 | `PID_PARTICIPANT_GUID` 0x0050 | 12 B prefix + `00 00 01 C1` | 20 | 总是（必需） |
| 4 | `PID_METATRAFFIC_UNICAST_LOCATOR` 0x0032 | `Locator_t` | 28 | locator 非空 |
| 5 | `PID_DEFAULT_UNICAST_LOCATOR` 0x0031 | `Locator_t` | 28 | locator 非空 |
| 6 | `PID_PARTICIPANT_LEASE_DURATION` 0x0002 | `Duration_t` | 12 | 总是 |
| 7 | `PID_BUILTIN_ENDPOINT_SET` 0x0058 | `BuiltinEndpointSet_t` | 8 | 总是 |
| 8 | `PID_DOMAIN_ID` 0x000f | `DomainId_t` | 8 | 总是 |
| 9 | `PID_EXPECTS_INLINE_QOS` 0x0043 | boolean | 8 | `true` 时 |
| 10 | `PID_SENTINEL` 0x0001 | — | 4 | 总是 |

尺寸：最小集（无 locator、`expectsInlineQos=false`）= 列表 68 B → payload
72 B → 整帧 **116 B**；带两个单播 locator = 列表 124 B → payload 128 B →
整帧 **172 B**。

---

## 4. 逐字段规范对照

「核对方式」一列区分三种强度：

* **逐字引用**：从 RTPS 2.3 规范正文（`formal/19-04-03`）的对应小节摘到了
  原文，按原文实现；
* **实现交叉**：规范正文措辞不够具体（或该小节没拿到全文），用 Cyclone DDS /
  Fast DDS / Wireshark / RTI 2.1 的行为交叉确认；
* **推断**：只能从相邻条款或生态惯例推出来，已在下文标注。

| 字段 | 规范位置 | 本实现 | 核对方式 |
|---|---|---|---|
| magic `RTPS`、20 B 头、字段顺序 | §9.4.4（Header） | `Header`：version 2×octet、vendorId 2×octet、guidPrefix 12×octet | 实现交叉：Fast DDS `Header_t{version,vendorId,guidPrefix}`、rust `hdds` 头解析均为 4+2+2+12。**§9.4.4 的子节号没逐字核到，标为推断。** |
| version 是 `{major, minor}` 两个 octet | §9.4.4 | `uint8_t` ×2，字节 `02 03` | 实现交叉（同上）。不是 `uint16_t`。 |
| submessageId：DATA = `0x15` | §9.4.5.3 | `kSubmessageIdData = 0x15` | 实现交叉：RTPS 子消息 ID 表与生态一致。表号未逐字核。 |
| E 位：`E = flags & 0x01`，0=BE，1=LE | §9.4.5.1.2 | `Endianness` 枚举值 = 位值 | **逐字引用**。 |
| Q / D / K：`0x02 / 0x04 / 0x08` | §9.4.5.3.1 | 写 `E|D`；读时 Q/K 明确拒绝 | **逐字引用**（`Q = flags & 0x02` 等表达式出现在 2.2/2.3/2.5 正文）。 |
| `octetsToNextHeader`：内容长度；0 = 最后一条 | §9.4.5.1.3 | `content = 20 + padded payload`；> 0xFFFF 写 0 | **逐字引用**（「number of octets from the first octet of the contents … until the first octet of the header of the next Submessage」）。 |
| `octetsToNextHeader` 的端序 | §9.4.5.1.2 + §9.4.5.1.3 | **跟随 E** | 实现交叉（关键分歧，见 §5.1）：Cyclone 接收路径按 E 做 `bswap2`；Wireshark 按 `flags & 1` 选 `ENC_LITTLE_ENDIAN/ENC_BIG_ENDIAN`；hdds-micro 有专门的 BE 回归测试（`[0x00,0x14]`）。2.3 正文只说它是「CDR ushort」，没有单独一句「跟随 E」——**推断 + 实现交叉**。 |
| `extraFlags` 必须为 0 | §9.4.5.3.2 | 写 0；读到非 0 明确拒绝 | **逐字引用**（2.1/2.3：「This version of the protocol should set all the bits in the extraFlags to zero」）。 |
| `octetsToInlineQos`：从该字段之后到 inlineQos 的偏移；无 inline QoS 时指向下一字段 | §9.4.5.3.3 | 写 16；读时 `>=16` 且 `%4==0`，并按对端值跳过 | **逐字引用**（2.2/2.3/2.5 同文）。 |
| readerId / writerId：4 字节 EntityId_t | §9.3.1 | 4 个不透明字节；`uint32_t` 按大端打包承载 | **实现交叉**：`GUID_t = guidPrefix(12) + entityId(4)`；3 字节 key + 1 字节 kind。 |
| writerSN：8 字节 SequenceNumber_t | §9.3.1 | `uint64_t`，按 E 编码 | **逐字引用**（字段宽度 8）+ 实现交叉（BE 时 high32/low32 各自大端）。 |
| `serializedPayload` 以 4 B 封装头开始 | §10.2、§10.5 | `Encapsulation`：scheme/options 大端 | **逐字引用**（RepresentationIdentifier 表：CDR_BE `{0x00,0x00}`、CDR_LE `{0x00,0x01}`、PL_CDR_BE `{0x00,0x02}`；`CDR2_LE {0x00,0x11}`）。 |
| identifier 永远是**大端** | §10.2 / DDS-XTypes 1.3 §7.6.3.1.2 | `out[0]=scheme>>8, out[1]=scheme` | **逐字引用 + 交叉**：`cdr.h` 的 `EncodeEncapsulated` 已经这么写，测试逐字节比对两者。 |
| options 的语义 | DDS-XTypes 1.3 §7.6.3.1.2 | 只写 0、读取原样回填 | **推断**：XCDR2 低 2 位是尾部 padding 数；XCDR1 发送方写 0。非 0 的情况没有真实样本。 |
| 每条子消息 4 字节对齐 | §9.4.1 | 载荷补齐，整帧长度 4 的倍数 | **逐字引用**（「The PSM aligns each Submessage on a 32-bit boundary with respect to the start of the Message」）。 |
| D=1 且 K=1 非法 | §9.4.5.3.1（2.1 正文明确） | 明确拒绝 | **逐字引用**（2.1：「D=1 and K=1 is an invalid combination in this version」）。 |

### 4.1 SPDP / ParameterList 部分

| 字段 | 规范位置 | 本实现 | 核对方式 |
|---|---|---|---|
| 公告 = `Header + DATA`，无专用子消息 | §9.6.1（SPDP）、§9.6.2.2 | `SerializeSpdp` 直接复用一个 DATA 子消息 | **实现交叉**：Cyclone / Fast DDS 的 SPDP 都是普通 DATA（`DATA` id 0x15）。§9.6.1 的一级小节文字核到，具体子节号未逐字核，标为推断。 |
| `writerId = ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER`（00 01 00 C2） | §8.5.3.3（2.5）「The Protocol reserves the following values of the EntityId_t for the SPDP built-in Endpoints」 | `kEntityIdSpdpWriter` | **逐字引用**（2.5 §8.5.3.3 原文）+ 实现交叉（OpenDDS `GuidUtils.h`、Wireshark）。 |
| `readerId = ENTITYID_UNKNOWN`、`Q=0` | §9.6.1（公告是广播的 best-effort DATA） | 写 0 / 不写 inline QoS | **实现交叉**。规范没有一句「readerId 必须是 UNKNOWN」，只是所有实现都这么发；解析时**不**校验 readerId。 |
| 封装头 `scheme = PL_CDR_LE {0x00,0x03}` | §10.3 表 10.1（发现内置端点的 `SerializedPayload`） | `Encapsulation::kPlCdrLe` | **逐字引用**（表 10.1：`PL_CDR_BE {0x00,0x02}` / `PL_CDR_LE {0x00,0x03}`，格式是 ParameterList）。 |
| **PID / length 的端序 = 封装头声明的 CDR 端序** | §10.3 表 10.1 | 写 LE；读时按 scheme 选 LE/BE | **逐字引用**（表 10.1：PL_CDR_BE 行「Both the parameter list and its parameters are encapsulated using OMG CDR Big Endian」，PL_CDR_LE 行「…with Little Endian encoding」）。这条纠正了「PID/length 永远是 LE」的直觉，见 §5.4。 |
| 参数 = `PID(2) + length(2) + value(length)` | §9.4.2.11 | `ParameterView` / `SerializeParameter` | **逐字引用**（「The IDL representation for each Parameter is: … ParameterId_t parameterId; short length; octet value[length]」）。 |
| `length` 含 CDR 填充、恒为 4 的倍数 | §9.4.2.11 | 写 `AlignUp4(value_len)`；读时按 `AlignUp4(length)` 前进 | **逐字引用**（「Because every parameterId starts on a 4-byte boundary, the length is always a multiple of four」）。 |
| 每个参数 value 的 CDR 流重置 | §9.4.2.11 | value 直接落在 length 之后，没有前导填充 | **逐字引用**（「the CDR stream is logically reset for each parameter value (i.e., no initial padding is required) after the parameterId and length are serialized」）。 |
| 重复 PID = 同一字段的多个值 | §9.4.2.11 | locator 按重复参数解析；本子集留最后一个 | **逐字引用**（「The ParameterList may contain multiple Parameters with the same value for the parameterId. This is used to provide a collection of values」）。 |
| `PID_SENTINEL = 0x0001`，length 忽略 | §9.6.2.2 表 9.19、§9.4.2.11 | 必需；缺失即拒绝；length 写 0、读时忽略 | **逐字引用**（表 9.19 `PID_SENTINEL 0x0001`）+ 实现交叉（Wireshark：「PID_SENTINEL should ignore any value of parameter length」）。 |
| 未知 PID：bit 0x4000 = 必须理解，否则跳过 | §9.4.2.11 表 9.6 | `kPidMustUnderstandFlag` 检查 | **逐字引用**（表 9.6：「0 — If the ParameterId is not recognized, skip and ignore the parameter」「1 — …treat it as an error」）。 |
| `PID_PARTICIPANT_GUID 0x0050`（GUID_t = prefix 12 + entityId 4） | §9.6.2.2 表 9.19、§9.3.1 | `guid_prefix`；写 `00 00 01 C1` = ENTITYID_PARTICIPANT | **逐字引用**（表 9.19 的类型是 GUID_t）+ 实现交叉（Wireshark/OpenDDS 的 `ENTITYID_PARTICIPANT = 00 00 01 C1`）。 |
| `PID_DOMAIN_ID 0x000f`（DomainId_t = uint32） | §9.6.2.2 表 9.19 | `domain_id` | **逐字引用**（「PID_DOMAIN_ID | 0x000f | DomainId_t」）。 |
| `PID_PARTICIPANT_LEASE_DURATION 0x0002`（Duration_t），默认 `{100, 0}` | §9.6.2.2 表 9.19 | `lease_duration`，默认 `kDefaultLeaseDuration{100,0}` | **逐字引用**（表 9.19：「PID_PARTICIPANT_LEASE_DURATION | 0x0002 | Duration_t」、默认 `{100, 0}`）。 |
| `Duration_t = {int32 seconds, uint32 fraction}`，fraction 单位 2^-32 s | §9.3.2 | `Duration` + `DurationToNanoseconds` / `DurationFromNanoseconds` | **实现交叉**：2.3 §9.3.2 的 IDL 片段里逐字核到的是 `Time_t`（`fraction; // time in sec/2^32`）与 §9.3.2.1 的 `Time_t` 结构；`Duration_t` 同表同形（rustdds 注明「Specified (as Duration_t) in RTPS spec Section 9.3.2」，单位 2^-32 s）。**Duration_t 那一行本身没逐字核到**。 |
| `PID_BUILTIN_ENDPOINT_SET 0x0058` + 位定义 | §9.3.2 表 9.4（2.3 里表号写成 9.12） | `kBuiltinEndpointSet*` | **逐字引用**（位 0..5 的 `DISC_BUILTIN_ENDPOINT_*` 宏值）+ 实现交叉（位 10/11 = `0x400/0x800` 的 ParticipantMessage writer/reader，见 Fast DDS `BuiltinEndpoints.hpp` / rustdds）。 |
| `PID_PROTOCOL_VERSION 0x0015` / `PID_VENDORID 0x0016` | §9.6.2.2 表 9.19 | `protocol_version_*` / `vendor_id` | **逐字引用**。 |
| `PID_EXPECTS_INLINE_QOS 0x0043`（boolean） | §9.6.2.2 表 9.19 | 默认 false、不写；true 时写 4 字节 | **逐字引用**（表 9.19 类型是 boolean）+ 实现交叉（CDR 里 bool 补到 4 字节，length 写 4）。解析只要求 length >= 1。 |
| `PID_METATRAFFIC_UNICAST_LOCATOR 0x0032` / `PID_DEFAULT_UNICAST_LOCATOR 0x0031`（Locator_t） | §9.6.2.2 表 9.19 | 可选的 `metatraffic_unicast_locator` / `default_unicast_locator` | **逐字引用**（表 9.19 类型 Locator_t）。 |
| `Locator_t = {int32 kind, uint32 port, octet address[16]}`，UDPv4 kind = 1 | §9.3.2（Locator_t 的 IDL） | `Locator`；IPv4 放在 address 后 4 字节 | **实现交叉**：规范只说 address 是 16 个 octet；「IPv4 放后 4 字节、前 12 字节为 0」是 Fast DDS / Cyclone 的共同做法，**规范正文没逐字核到**（标为推断）。 |
| 端口 = PB + DG·domainId + d，PB=7400 / DG=250 / PG=2 / d0..d3 = 0,10,1,11 | §9.6.1.3 | `SpdpMulticastPort` 等 4 个 constexpr | **逐字引用**（2.0/2.2/2.3 同文：「PB = 7400 DG = 250 PG = 2 d0 = 0 d1 = 10 d2 = 1 d3 = 11」）。 |
| 默认多播地址 239.255.0.1 | §9.6.1.4.1 | 只在文档里给出，代码不建 socket | **实现交叉**（hdds 注释引用 §9.6.1.4.1）。本层不碰传输。 |
| 缺失的 PID 用默认值 | §9.6.2.2.1 | 解析时保留 `ParticipantProxyData` 的默认值；GUID 例外（必需） | **逐字引用**（「if a ParameterId is expected, but not present, the protocol will assume the default value」）。 |

---

## 5. 三处与任务书草稿不同、按规范纠正的地方

### 5.1 `octetsToNextHeader` 跟随 E，不是「子消息头永远小端」

任务书说「RTPS 的头和子消息头永远是 LE，不管载荷端序」。**这只对 `id` 和
`flags` 两个单字节字段成立**。

规范依据：

* §9.4.5.1.2：E 位「represents the endianness used to encode the information
  in the Submessage」；
* §9.4.5.1.3：`octetsToNextHeader` 是「a CDR unsigned short (ushort)」——
  CDR ushort 的字节序由所在 CDR 流决定，而这条流的端序就是 E。

实现证据（这是为什么不能照抄任务书）：

* Cyclone DDS `handle_submsg_sequence()`：
  `if (sm->smhdr.flags & SMFLAG_ENDIANNESS) byteswap = !(host is LE); else
  byteswap = (host is LE); if (byteswap) sm->smhdr.octetsToNextHeader =
  ddsrt_bswap2u(...)`。
* Wireshark `packet-rtps.c`：`octects_to_next_header` 用
  `little_endian ? ENC_LITTLE_ENDIAN : ENC_BIG_ENDIAN` 解析。
* `hdds-micro` 的 `SubmessageHeader::framing` 文档与回归测试：
  「a conforming big-endian peer's 20-octet body carries `0x0014`」，测试断言
  BE 子消息的长度字节是 `[0x00,0x14]`。

所以本实现的规则是：**先读 `flags`（单字节），用 E 决定后面所有多字节字段的
端序，包括 `octetsToNextHeader` 自己**。测试 `TestGoldenFrameLe` 的 BE 黄金
帧把这一点钉死；LE 帧（生态里绝大多数）字节与任务书预期完全一致。

> 备注：2.3 的正文没有一句话直接写「octetsToNextHeader 跟随 E」，这是规范
> 措辞与实现惯例之间的空隙。本实现选择与 Cyclone / Wireshark / hdds-micro
> 一致，并在测试里同时覆盖 LE 与 BE。

### 5.2 没有 inline QoS 时 `octetsToInlineQos` = 16，不是 0

§9.4.5.3.3 原文（2.3，与 2.2/2.5 同）：

> The octetsToInlineQos field contains the number of octets starting from the
> first octet immediately following this field until the first octet of the
> inlineQos SubmessageElement. If the inlineQos SubmessageElement is not
> present (i.e., the InlineQosFlag is not set), then octetsToInlineQos
> contains the offset to the next field after the inlineQos.

没有 inline QoS 时，「inlineQos 之后的下一个字段」就是 `serializedPayload`；
从 `octetsToInlineQos` 字段之后数过去是 readerId(4) + writerId(4) +
writerSN(8) = **16**。写 0 会让 payload 落在 readerId 上，任何按规范实现的
接收方都会判 malformed（Cyclone 还会额外拒绝 `%4 != 0`）。

「有没有」由 **Q 位**表达，不由这个字段表达。本实现：

* 写：恒为 16；
* 读：`>= 16` 且 `%4 == 0`，再按对端给的值计算 payload 起点
  （`内容起点 + 4 + octetsToInlineQos`）——这样对端将来追加固定字段时，
  payload 仍然能被正确跳过，而不是死认 16。测试 `TestMalformedFrames` 里有
  `octetsToInlineQos = 20` + 4 字节未知扩展的前向兼容用例。

### 5.3 Header 的字段宽度：20 = 4 + 2 + 2 + 12

任务书草稿：

```cpp
uint16_t protocol_version_major; uint16_t protocol_version_minor;  // 各 2 B
std::array<uint8_t, 12> vendor_id;                                // 12 B
std::array<uint8_t, 16> guid_prefix;                              // 16 B
```

加起来 4 + 2 + 2 + 12 + 16 = 36 B，与同一段注释里的「20 字节」矛盾。
按规范：

* `ProtocolVersion_t` = `{octet major, octet minor}`（2 B）；
* `VendorId_t` = 2 octet；
* `GuidPrefix_t` = 12 octet（GUID = 12 + 4 字节 EntityId）。

本实现的 `Header` 结构体只装 magic 之后的 16 B（magic 是
`static constexpr char[4]`，不占存储），**线上整段头 20 B**；
`static_assert(sizeof(Header) == 20 - 4)` 兜底。测试逐字节核对
`02 03`（不是 `00 02 00 03`）、`01 F0`、12 字节前缀。

同样地，`Encapsulation::kCdrLe = 0x0001` 的注释在任务书里写成
`// PL_CDR_LE`——0x0001 实际是 **CDR_LE**，PL_CDR_LE 是 0x0003（见 §4 表）。
值本身是对的（CdrBridge 产出的就是经典 CDR），只是名字写错了；本实现把六个
常量都列出来，并在文档里注明。

### 5.4 SPDP 的 PID / length 不是「永远小端」，而是跟随封装头

任务书说「RTPS 规范里 ParameterList 的 PID/length 是**小端**（而 encapsulation
header 的 scheme 是大端）——确认这一点」。

**结论：前半句只在 PL_CDR_LE 下成立，不是 PID 自己的规定。**

* §9.4.2.11 把 `Parameter` 定义成 `{ParameterId_t parameterId; short length;
  octet value[length]}`，两者都是 **CDR `short`**：它们的字节序由所在 CDR 流
  决定，而这条流的端序由 serializedPayload 的封装头声明。
* §10.3 表 10.1 把话说死了：`PL_CDR_BE {0x00,0x02}` 是「ParameterList
  (9.4.2.11). **Both the parameter list and its parameters are encapsulated
  using OMG CDR Big Endian**」，`PL_CDR_LE {0x00,0x03}` 是
  「…with Little Endian encoding」。
* 所以「PID/length 是小端」的**真实原因**是：SPDP/SEDP 的载荷按惯例选
  `PL_CDR_LE`，因此列表里的所有多字节字段（PID、length、domainId、
  leaseDuration、locator 的 kind/port）都是小端。反过来说，一个写
  `PL_CDR_BE` 的对端，PID/length 就是大端。
* 封装头自己的 identifier **永远是**大端（§10.2 / DDS-XTypes 1.3
  §7.6.3.1.2）：它必须能在不知道端序的情况下被解释，否则载荷无法自描述。
  「PID 小端、scheme 大端」看起来矛盾，其实是两个不同层次的规则。

本实现因此：

* 写入端固定 `PL_CDR_LE`（生态默认），PID/length 因此是小端；
* 读取端**从 scheme 推端序**，`PL_CDR_BE` 也能解析（测试逐字节覆盖了 BE
  载荷：`00 15 00 04 02 03 00 00`）；
* 不接受 `CDR_LE/CDR_BE`（0x0001/0x0000）：发现数据的表示必须是 PL_CDR
  （§10.3 表 10.1），测试里有一条专门喂 `CDR_LE` 的拒绝用例。

---

## 6. 设计决策

### 6.1 EntityId 不是主机整数

`reader_id` / `writer_id` 用 `uint32_t` 承载，但语义是「4 个线序字节按大端
打包」：

```
MakeEntityId(0x00, 0x00, 0x01, 0x02) == 0x00000102
线上字节：00 00 01 02        （不是 02 01 00 00）
```

理由：EntityId_t 是 3 字节 key + 1 字节 kind 的**不透明数组**，不是整数；
按大端打包后，`0` 天然等于 `ENTITYID_UNKNOWN`，十六进制字面量看起来也正好是
线上字节。`MakeEntityId` / `EntityIdBytes` 是唯一入口，测试覆盖两种 E 位下
字节不变。

### 6.2 `payload` 是完整的 `serializedPayload`

`DataSubmessage::payload` 指向 **包含 4 字节封装头**的字节串，`payload_len`
也包含它。理由：RTPS 的 DATA 子消息承载的就是 `SerializedPayload`，封装头是
它的一部分（§10.2），不是 RTPS 框架自己加的字段。

配套的便捷函数：

* `SerializeEncapsulatedPayload(out, cap, enc, cdr, cdr_len)`：
  `CdrBridge` 的裸 CDR → `serializedPayload`（4 + cdr_len）；
* `ParseEncapsulatedPayload(payload, len, &enc, &cdr, &cdr_len)`：反向拆开，
  `cdr` 指向输入内部，可能包含对端补的 0（CDR 解码允许尾部多余字节）。

封装头的部分**不替调用方猜**：`scheme` 原样写、原样读；未知表示由上层决定
是否接受。

### 6.3 补齐与 `payload_len` 的语义

`SerializeData` 把 `payload_len` 补齐到 4 的倍数（补 0），补齐字节算进
`octetsToNextHeader` 和 `serializedPayload`。因此：

* 输入 `payload_len` 是 4 的倍数：`Serialize → Parse → Serialize` 逐字节相同；
* 不是 4 的倍数：`Parse` 报告的 `payload_len` 是**补齐后**的长度（RTPS 没有
  独立的载荷长度字段，只能这样），再写一遍与原帧逐字节相同。测试
  `TestPadding` 把 7 B / 5 B 两种补齐都钉死；
* `CdrBridge::PumpInbound` 接受 `len >= wire_bytes`，所以多出来的 1–3 个 0
  会被 CDR 解码忽略（`cdr::Decode` 明确允许尾部多余字节）。

### 6.4 `octetsToNextHeader = 0` 的大载荷

单条子消息内容 > 65535 B 时字段写 0（最后一条，延伸到 Message 末尾），整帧
长度由调用方的 `cap`/`len` 定界。测试覆盖 65512（写真实值 65532）与 65516
（写 0）两侧的边界，以及 `len < 44` 时不能把 0 当成合法空 DATA。

### 6.5 解析的严格性

只接受「Header + 恰好一个 DATA」：声明的长度必须刚好覆盖剩余字节；多子消息
（INFO_TS / INFO_DST / PAD）与尾部垃圾都明确拒绝。这样做有两个好处：

1. 截断测试可以覆盖 0..N-1 的每个长度，语义清晰；
2. 不会把「后面还有一条子消息」误当成载荷的一部分。

代价是**真实 DDS 的报文几乎都会先带 INFO_TS**（见 §9.2）。这是刻意的边界，
不是疏忽；下一层要支持多子消息时，应把「遍历子消息」独立出来，而不是放宽
`ParseData` 的严格性。

### 6.6 失败语义

* `Serialize*`：任何失败返回 0，且**一个字节都不写**（先算尺寸 / 校验容量，
  再落笔）；测试用 canary 逐字节验证。
* `Parse*`：失败返回 false，**不修改输出**（先解析到局部变量，最后一次性
  赋值）；测试在每个拒绝分支上检查哨兵值不变。
* 可选 `const char** error` 出参给出静态字符串原因（不分配内存）；成功时置
  `nullptr`。

### 6.7 SPDP 的四层 API

ParameterList 是「参数 → 列表 → payload → 帧」四层结构，本实现按同一层次
暴露函数，每一层都能单独测：

| 层 | 写 | 读 |
|---|---|---|
| 单个参数 | `SerializeParameter(out, cap, pid, value, len, endian)` | `ParseParameter(list, len, offset, endian, &view)` |
| ParameterList | `SerializeSpdpParameterList` / `SpdpParameterListSize` | `ParseSpdpParameterList` |
| serializedPayload（+封装头） | `SerializeSpdpPayload` / `SpdpPayloadSize` | `ParseSpdpPayload` |
| 整帧（Header + DATA） | `SerializeSpdp` / `SpdpFrameSize` | `ParseSpdp` |

**尺寸与字节不会走偏**：写侧的两份实现（`CountingSink` / `ByteSink`）共用
同一个 `WriteSpdpParameters` 模板，`SerializeSpdpParameterList` 还会断言
落笔字节数等于预算值（`sink.pos != total` 即失败）。这样「先算大小、再写」
的两步不会因为漏掉一个参数而错位。

**失败语义与其余 API 一致**：写失败返回 0 且一个字节都不写（先检查 cap 再
落笔）；解析失败返回 false 且不写输出（先解析到局部 `ParticipantProxyData`，
最后一次性赋值）。`ParseSpdp` 里 `header` / `proxy` / `sequence_number` 三个
输出也只有在全部成功之后才写。

**严格性上的三个选择**：

1. **sentinel 必需**。没有它就无法区分「列表结束」和「被截断」；真实实现
   全都带，所以拒绝不会影响互通，却能挡住截断攻击。
2. **GUID 必需**。participant 的身份是 `PID_PARTICIPANT_GUID`（它同时是
   SPDP DATA 的 key）；没有它无法建 participant。其余字段缺失都用默认值。
3. **未知 PID 分两种**。`0x4000` 置位的必须报错（规范要求），其余跳过——
   这样对端加新参数（例如 `PID_ENTITY_NAME`、`PID_PROPERTY_LIST`）不会让
   整条公告作废。

### 6.8 为什么只做两个单播 locator

`ParticipantProxy` 的 locator 有四个 PID（metatraffic/default × unicast/
multicast）。本子集只做两个**单播**：

* 单播 metatraffic locator 是对端回 SEDP 的目的地，没有它，发现只能停在
  「看见 participant」；
* 单播 default locator 是对端发用户数据的目的地；
* 多播 locator 表达的是「我在这几个组播地址上收」，缺了不会让对端把我们
  判成非法（对端有单播就够用），但**会**让「只肯用多播发 SEDP」的实现
  找不到我们——这是已知缺口，见 §10。

解析时这两个 PID 是重复参数（列表语义），本实现只保留最后一个；写出时
各写一个。

---

## 7. 测试与证据

`tests/rtps_test.cc`，23 组：

| # | 用例 | 钉住什么 |
|---|---|---|
| 1 | `TestSizes` | 结构体 / 常量尺寸；`sizeof(Header)==16` 且线上头 20 B |
| 2 | `TestHeaderBytes` | magic、`02 03`、vendorId、guidPrefix 逐字节 |
| 3 | `TestGoldenFrameLe` | 48 B 整帧黄金字节（LE + BE 两套） |
| 4 | `TestRoundTrip` | LE/BE 下 Serialize→Parse→字段相等→再 Serialize 逐字节相同 |
| 5 | `TestEncapsulation` | 6 个 scheme 的字节；截断；与 `cdr::EncodeEncapsulated` 交叉比对 |
| 6 | `TestPadding` | 7 B / 5 B 载荷补齐、Parse 报告补齐后长度、再写回原样 |
| 7 | `TestTruncation` | 0..N-1 每个长度都 false，且不写输出 |
| 8 | `TestBufferTooSmall` | cap 0..N-1 都返回 0 且不写；canary 不被踩 |
| 9 | `TestMalformedFrames` | Q=1 / D=1&K=1 / K=1 / extraFlags≠0 / octetsToInlineQos 非法 / D=0 带载荷 / 短载荷 / magic / version / 非 DATA；`octetsToInlineQos=20` 前向兼容 |
| 10 | `TestLargePayload` | 65512（真实长度）与 65516（写 0）两侧；`len=40` 的空内容拒绝 |
| 11 | `TestEntityId` | 大端打包、ENTITYID_UNKNOWN、E 位不影响 EntityId |
| 12 | `TestCdrBridgeChain` | 通道→CDR→封装→RTPS→解析→CDR→通道，LE 与 BE 各一遍；与 `cdr::EncodeEncapsulated` 逐字节比对 |
| 13 | `TestOverhead` | 1 KB 载荷 Serialize+Parse 的 ns/帧（只打印，门槛 50 MB/s） |
| 14 | `TestSpdpConstants` | 端口公式（domain 0/1/42）、entityId 的 4 个线序字节、BuiltinEndpointSet 位、PID 值、Duration 换算、Locator 布局 |
| 15 | `TestSpdpParameterBytes` | 单参数黄金字节：LE `15 00 04 00 …` / BE `00 15 00 04 …`、length 含填充、4 字节 value 不加填充、空 value、`ParameterSize` 边界、cap 不足不写、`ParseParameter` 截断与越界 |
| 16 | `TestSpdpParameterListGolden` | 最小 ParticipantProxy 的 payload 黄金字节（LE 72 B + BE 72 B），两种端序都解析回同一组字段 |
| 17 | `TestSpdpFrameGolden` | 172 B 整帧：Header + DATA（writerId/SN）+ 128 B 载荷逐字节；再用 `ParseData` / `ParseSpdp` 双向核对 |
| 18 | `TestSpdpRoundTrip` | 最小集 / 带 locator 集 × LE/BE payload、整帧、`Serialize→Parse→Serialize` 逐字节相同、`expectsInlineQos=true` |
| 19 | `TestSpdpSentinelRequired` | 只有封装头、参数完整但缺 sentinel、sentinel 被参数截断 → 全拒绝；补上 sentinel 就能解析（反向证据） |
| 20 | `TestSpdpTruncation` | payload 0..N-1 与整帧 0..N-1 每个长度都 false，且 header / proxy / sequence_number 不被写 |
| 21 | `TestSpdpMalformed` | 未知厂商 PID 跳过、must-understand PID 拒绝、`PID_PAD` 跳过、length 超剩余字节、缺 GUID、sentinel length 非 0、sentinel 后非 0、重复 PID 后者胜、重复 locator、非 PL_CDR 封装、错 writerId、D=0 空公告 |
| 22 | `TestSpdpLeaseDuration` | lease 参数在固定偏移 40..51 的黄金字节；fraction = 0 / 0x80000000 / 0xFFFFFFFF / INFINITE；`DurationToNanoseconds` 边界 |
| 23 | `TestSpdpBufferTooSmall` | 帧 0..171、payload 0..127、列表 0..123 每个 cap 都返回 0 且 canary 不被踩 |

### 7.1 黄金帧（测试输出）

```
frame     (48): 52 54 50 53 02 03 01 F0 00 00 00 00 00 00 00 00 00 00 00 00
                15 05 18 00 00 00 10 00 00 00 00 00 00 00 01 02
                08 07 06 05 04 03 02 01 00 01 00 00
frame(BE) (48): 52 54 50 53 02 03 01 F0 00 00 00 00 00 00 00 00 00 00 00 00
                15 04 00 18 00 00 00 10 00 00 00 00 00 00 01 02
                01 02 03 04 05 06 07 08 00 01 00 00
```

（为了可读性按字段换行；测试里是连续的 48 字节数组，逐字节比较。）

### 7.2 与 CdrBridge 串联（`TestCdrBridgeChain`）

```
Publisher(Pose 类型) → 通道 → CdrBridge::PumpOutbound
  → CDR 9 B（{uint32,float,uint8}，尾部 ABI 填充不编码）
  → rtps::SerializeEncapsulatedPayload(CDR_LE)  → 13 B
  → rtps::SerializeData                          → 60 B（13 补到 16）
  → rtps::ParseData                              → payload_len 16
  → rtps::ParseEncapsulatedPayload               → CDR 12 B（9 + 3 个 0）
  → CdrBridge::PumpInbound（len >= wire_bytes，尾部 0 被忽略）
  → 通道 → Subscriber → 与原 POD memcmp 相等
```

同一用例换 `kCdrBE` + `Endianness::kBig` 再走一遍。封装头与
`cdr::EncodeEncapsulated`（仓库已有的参考实现）逐字节相同——这是两个独立
实现之间的一致性证据，不是自证。

### 7.3 实测输出

```
PASS: all rtps tests passed
  payload=1020 frame=1064  16.4 ns/frame  60.8 Mframe/s  64692.7 MB/s (serialize+parse)
```

（1 KB 载荷、Serialize + Parse 一整帧；这是**边界转换**的成本，不含 UDP、
发现、拷贝队列。多次运行在 16–22 ns/帧之间波动，门槛只用来抓病态回归。）

验证矩阵：

| 构建 | 结果 |
|---|---|
| Release（`build/linux`，全树） | `ctest` 80/80，`rtps_test` PASS |
| Debug + `-fsanitize=address,undefined` | `rtps_test` PASS，0 条 ASan / UBSan 报告 |
| `scripts/check_headers.sh` | 44 个公开头全部自包含可编译 |
| `clang-format --dry-run --Werror` | `rtps.h` / `rtps_test.cc` 无差异 |

### 7.4 SPDP 的十六进制证据（逐字节对应规范）

下面是 `TestSpdpParameterListGolden` / `TestSpdpFrameGolden` 里被逐字节比较的
字节（测试失败时会打印 actual / expected 两份 hex）。

**最小集 payload（72 B，PL_CDR_LE）：**

```
00 03 00 00                            封装头：PL_CDR_LE，options 0（§10.3 表 10.1）
15 00 04 00 02 03 00 00                PID_PROTOCOL_VERSION(0x0015), len 4, {2,3}
16 00 04 00 01 F0 00 00                PID_VENDORID(0x0016), len 4, {0x01,0xF0}
50 00 10 00 01 02 03 04 05 06 07 08    PID_PARTICIPANT_GUID(0x0050), len 16
            09 0A 0B 0C 00 00 01 C1    prefix 12 B + ENTITYID_PARTICIPANT
02 00 08 00 64 00 00 00 00 00 00 00    PID_PARTICIPANT_LEASE_DURATION(0x0002)={100,0}
58 00 04 00 03 00 00 00                PID_BUILTIN_ENDPOINT_SET(0x0058)=0x03（只有 SPDP）
0F 00 04 00 00 00 00 00                PID_DOMAIN_ID(0x000f)=0
01 00 00 00                            PID_SENTINEL（length 忽略，写 0）
```

同一份数据的 BE 版本（`kSpdpMinimalPayloadBe`）只有封装头和字节序变了：

```
00 02 00 00                            PL_CDR_BE
00 15 00 04 02 03 00 00                PID 与 length 也变成大端
00 16 00 04 01 F0 00 00
00 50 00 10 01 02 … 00 00 01 C1        GUID 的 16 个字节是 raw，**不变**
00 02 00 08 00 00 00 64 00 00 00 00
00 58 00 04 00 00 00 03
00 0F 00 04 00 00 00 00
00 01 00 00
```

**172 B 整帧（带两个单播 locator，`TestSpdpFrameGolden`）：**

```
offset 字节
0      52 54 50 53 02 03 01 F0          magic / 2.3 / vendorId（§9.4.4）
8      A0 A1 A2 A3 A4 A5 A6 A7          guidPrefix（测试用 0xA0..0xAB）
       A8 A9 AA AB
20     15 05 94 00                      submessageId=DATA, flags=E|D, octets=148
24     00 00                            extraFlags = 0（§9.4.5.3.2）
26     10 00                            octetsToInlineQos = 16（§9.4.5.3.3）
28     00 00 00 00                      readerId = ENTITYID_UNKNOWN
32     00 01 00 C2                      writerId = SPDP writer（§8.5.3.3）
36     07 00 00 00 00 00 00 00          writerSN = 7
44     00 03 00 00                      PL_CDR_LE（§10.3 表 10.1）
48     15 00 04 00 02 03 00 00          PID_PROTOCOL_VERSION
56     16 00 04 00 01 F0 00 00          PID_VENDORID
64     50 00 10 00 01 02 … 0B 0C        PID_PARTICIPANT_GUID（16 B value）
       00 00 01 C1
84     32 00 18 00                      PID_METATRAFFIC_UNICAST_LOCATOR, len 24
88     01 00 00 00                      Locator.kind = 1（UDPv4）
92     FC 45 00 00                      Locator.port = 0x45FC = 17916
96     00×12 C0 A8 01 0A               Locator.address = 192.168.1.10
112    31 00 18 00                      PID_DEFAULT_UNICAST_LOCATOR, len 24
116    01 00 00 00 / FD 45 00 00         kind=1, port=0x45FD=17917
124    00×12 C0 A8 01 0A
140    02 00 08 00 2C 01 00 00          PID_PARTICIPANT_LEASE_DURATION：300 s
       9A 99 99 19                       fraction = 0x1999999A = 0.1 s
152    58 00 04 00 3F 00 00 00          PID_BUILTIN_ENDPOINT_SET = 0x3F
160    0F 00 04 00 2A 00 00 00          PID_DOMAIN_ID = 42
168    01 00 00 00                      PID_SENTINEL
```

几个最容易写错的字节，单独解释：

| 字节 | 含义 | 依据 |
|---|---|---|
| `15 00`（不是 `00 15`） | PID 0x0015 的小端写法 | §10.3 表 10.1（PL_CDR_LE ⇒ CDR LE）；§5.4 |
| `04 00` | length = 4 = 2 字节 value + 2 字节 CDR 填充 | §9.4.2.11「length 恒为 4 的倍数」 |
| `10 00`（帧偏移 26） | `octetsToInlineQos` = 16，不是 0 | §9.4.5.3.3 |
| `94 00` | 内容长度 148 = 20 固定字段 + 128 载荷 | §9.4.5.1.3 |
| `00 01 00 C2` | SPDP writer 的 EntityId（4 个不透明字节，不随端序变） | §8.5.3.3 |
| `50 00 10 00` | PID_PARTICIPANT_GUID + length 16 | §9.6.2.2 表 9.19 |
| `00 00 01 C1` | ENTITYID_PARTICIPANT（GUID 的后 4 字节） | §9.3.2 表 9.4 |
| `32 00 18 00` | metatraffic 单播 locator + length 24 | §9.6.2.2 表 9.19 |
| `FC 45 00 00` | 端口 17916 = 7400 + 250×42 + 10 + 2×3（小端） | §9.6.1.3 |
| `2C 01 00 00` | lease 300 秒（小端） | §9.6.2.2 表 9.19（Duration_t） |
| `9A 99 99 19` | fraction 0x1999999A = 0.1 s（2^-32 秒单位） | §9.3.2 |
| `01 00 00 00` | PID_SENTINEL，length 忽略 | §9.4.2.11 |

**反向验证**：`TestSpdpSentinelRequired` 把最后 4 字节删掉后，`ParseSpdpPayload`
返回 false 且 error 含 `PID_SENTINEL`；`TestSpdpTruncation` 对 0..N-1 每个长度
都要求 false 且输出不被改写。`TestSpdpMalformed` 里的 `50 00 FF 00`（length
0xFFFC 但只剩 20 字节）用来钉住「不越界读」。

---

## 8. 复现

```bash
# 整树同步（独立目录，避免碰别人的 checkout）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-rd -Push -Fresh

# 只编 / 跑本用例
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-rd -Command \
  "cmake -S /tmp/keel-rd -B /tmp/keel-rd/build/linux -DCMAKE_BUILD_TYPE=Release &&
   cmake --build /tmp/keel-rd/build/linux --target rtps_test -j 16 &&
   /tmp/keel-rd/build/linux/rtps_test"

# ctest 单测
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-rd -Command \
  "ctest --test-dir /tmp/keel-rd/build/linux -R rtps --output-on-failure"

# 全量
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/remote.ps1 \
  -Target x86 -Dir /tmp/keel-rd -Command \
  "bash /tmp/keel-rd/scripts/build_linux.sh --jobs 16"
```

---

## 9. 距离「被一个真 DDS 实现接受」还差什么

按「会不会立刻挡住互通」排序。前三条是**硬门槛**：只补 `rtps.h` 不可能跨过
其中任何一条。SPDP 做完之后，原来第 1 条里「participant 公告」这一半已经
落地，剩下的一半（SEDP）现在是第一位。

1. **SEDP（endpoint 发现）。** 对端现在能看见这个 participant，但看不见它
   上面的 reader / writer：没有 `SEDPbuiltinPublicationsWriter`
   （`00 00 03 C2`）/ `SEDPbuiltinSubscriptionsWriter`（`00 00 04 C2`）的
   公告，没有 topic name / type name / TypeObject / QoS，对端不会把任何本地
   reader 与我们的 writer 匹配；我们发出的 DATA 会被当成「未知 writer」丢掉。
   这一条包含：
   * 一套**新的 PID**（`PID_ENDPOINT_GUID`、`PID_TOPIC_NAME`、`PID_TYPE_NAME`、
     `PID_RELIABILITY`、`PID_DURABILITY`、`PID_LOCATOR`…），封装与 sentinel
     规则跟 SPDP 完全一样（PL_CDR_LE），本文件的 `SerializeParameter` /
     `ParameterView` / 分帧代码可以直接复用；
   * **reader 侧**：收对端的 SEDP 公告，按 GUID 建 endpoint 表并和本地
     endpoint 做 QoS 匹配——这部分是状态机，不是编解码。
   **没有它，把 DATA 帧写得再对也没人收。**
2. **SPDP 自己的剩菜（本文件只做编解码，下面这些都没做）：**
   * **多播 locator**：只写了 `PID_METATRAFFIC_UNICAST_LOCATOR` /
     `PID_DEFAULT_UNICAST_LOCATOR`。对端拿到单播地址就能回 SEDP，但如果某个
     实现坚持只往组播发 SEDP，就找不到我们（见 §10）。
   * **发送侧**：没有 socket，也就没有「每 30 秒往
     `239.255.0.1:7400+250×domain` 重发一次公告」的定时器；`lease_duration`
     写了但对端会因为收不到后续公告而在超时后删掉我们。
   * **guidPrefix 分配与唯一性**：§9.3.1.5 要求前 2 字节等于 vendorId、同域内
     唯一。本文件只按调用方给的值编码，不做分配 / 冲突检测。
   * **lease 超时回收**：`ParseSpdp` 只解析；「多久没收到就判死」的状态机在
     session 层。
3. **一帧多个子消息 + INFO_TS / INFO_DST / PAD。** 真实报文几乎总是
   `INFO_TS | DATA`，RTPS 的时间戳、源 / 目的 GUID 过滤都在这些子消息里；
   本实现只吃「Header + 恰好一个 DATA」。这条现在同时影响两个方向：
   * 对端发来的 SPDP 如果先带 INFO_TS，`ParseSpdp` 会因
     「第一个子消息不是 DATA」被拒（多数实现的 SPDP 不带 INFO_TS，但这不是
     规范保证）；
   * 我们的 DATA 也不带 INFO_TS，reliable reader 的时间戳语义会缺失。
4. **可靠性状态机（HEARTBEAT / ACKNACK / GAP + 重传 / history）。** 即使
   用 best-effort，也要能回应 HEARTBEAT、处理 GAP、按 reader 的 ACKNACK
   重传；否则 reliable reader 会一直等不到数据，或者 writer 的历史缓存无从
   管理。这一块需要 per-writer/per-reader 状态，已经超出「帧格式」。
5. **QoS 与 inline QoS 参数列表（Q=1）。** RELIABILITY / DURABILITY /
   DEADLINE / LIVELINESS / PARTITION / OWNERSHIP 的匹配；DATA 里的
   inlineQoS 是 PID 参数列表（sentinel 结尾、4 字节对齐），本实现直接拒绝
   Q=1——但**参数列表本身的编解码现在有了**（`SerializeParameter` 与
   `ParseParameter`），补 Q=1 时不用再从零写。
6. **分片（DATA_FRAG / NACK_FRAG / HEARTBEAT_FRAG）。** UDP 上大于 MTU 的
   样本必须分片；很多部署把 RTPS 报文限制在 1400 B 左右而不是 64 KB。
   本实现只有在「整条消息不超传输上限」时可用。
7. **类型系统与 key。** TypeObject / TypeIdentifier 的一致性校验、keyed topic
   的 key-only 序列化与 key hash；`cdr.h` 目前只支持定长标量 / 数组 / 嵌套
   结构体，string / sequence / optional / union 都表达不了（见 docs/34 §10）。
8. **厂商与参与者身份。** 正式的 OMG VendorId（当前 0x01F0 是占位；SPDP 会
   把它原样发给对端）、participant id、locators（IPv6 / SHM）。这些不改变帧
   格式，但决定对端是否愿意与你同域。
9. **传输层。** 端口计算本文件已经给出常量（§9.6.1.3），但没有 socket、
   multicast join、SHM、消息大小协商、拥塞与限流。
10. **安全。** DDS-Security 的 SEC_PREFIX / SEC_POSTFIX / SEC_BODY 子消息、
    认证与密钥交换；不少生产部署默认要求。
11. **可运维性。** 统计（发送/接收/拒绝/重传）、错误分类、metrics 接入；
    本层只有 `const char** error` 字符串。

**SPDP 这一版能不能被接受？** 线格式层面：能。一条 172 B 的公告按规范逐字节
可核（§7.4），参数列表的 sentinel / 对齐 / 长度语义与 §9.4.2.11 一致。剩下
的障碍**不在字节里**：会话层的 SEDP 与 UDP 在 `keel_net`，不在这份线格式头里。
VendorId 仍是未注册的 `01 F0`。对端缺席时 `gap_d_peer_test` 退出 77。
二进制在场但一次定长 topic 没收成，测试失败，见 [51](51-interop.md)。

---

## 10. 不确定 / 未验证（诚实清单）

1. **没有和任何真实 DDS 实现跑过互通。** 测试机没有 Fast DDS / Cyclone /
   RTI，也没有 tshark，无法把帧喂给第三方解析器。证据是：规范原文引用 +
   Cyclone / Wireshark / hdds-micro 的实现行为 + 黄金字节 + 与 `cdr.h` 的
   独立交叉核对。**「能被真 DDS 接受」尚未被证明**，只是「结构上符合规范」。
2. **`octetsToNextHeader` 跟随 E**：2.3 正文没有直接写「跟随 E」，是从
   §9.4.5.1.2 + §9.4.5.1.3 推出来的，并用 Cyclone / Wireshark / hdds-micro
   的实现交叉确认。如果对端是罕见的「固定小端 framing」实现，BE 帧会不兼容；
   LE 帧不受影响。
3. **规范子节号**：§9.4.5.1.2 / §9.4.5.1.3 / §9.4.5.3.1–3.3 / §9.4.1 /
   §10.2 / §10.5 的正文是从 `formal/19-04-03`（RTPS 2.3）的片段核对的；
   §9.4.4（Header）与 §9.3.1（EntityId_t / SequenceNumber_t）只核到一级
   小节，**子节号未逐字确认**。
4. **VendorId 0x01F0 未注册**，只是占位；接真 DDS 前必须换成 OMG 分配值。
5. **options 字段的非 0 语义**（XCDR2 的 padding 计数）只按 XTypes 文字和
   `cdr.h` 的注释实现，没有真实样本验证。
6. **CDR2 scheme（0x0010/0x0011）**只作为常量识别，不参与编解码；
   `CdrBridge` 目前只产出 XCDR1。
7. **`octetsToInlineQos % 4 == 0`** 是比规范正文更严的检查（Cyclone 也这么
   做）；如果某个对端合法地发了非 4 倍数，会被本实现拒绝——按 §9.4.1 的
   对齐规则，这种报文本身就不该出现。
8. **本用例只在 x86-64 / GCC 13.3 上跑过**；没有在 ARM 或 Clang 上采集结果。
   代码本身只用整数与 `memcpy`，预期可移植。
9. **`Duration_t` 的规范原文没逐字核到。** 2.3 §9.3.2 / §9.3.2.1 逐字核到的是
   `Time_t`（`unsigned long seconds; unsigned long fraction; // time in sec/2^32`），
   `Duration_t` 在同一张表里、形状相同，但那一行本身没有拿到原文。证据是
   §9.6.2.2 表 9.19 的类型名 `Duration_t` + 默认值 `{100, 0}` + rustdds 的
   「Specified (as Duration_t) in RTPS spec Section 9.3.2, resolution 2^32
   ticks per second」。如果某个实现对 2.3 的 `Duration_t` 用「秒 + 纳秒」
   （OpenDDS 文档提到 2.4 之前有这样的写法），fraction 会被解释错。
10. **BuiltinEndpointSet 的表号与命名在不同版本间变过。** 2.2 的表号是 9.4，
   2.3 里被引用为 9.12；位 2/3 的名字在 2.2 PDF 里是
   `DISC_BUILTIN_ENDPOINT_PUBLICATION_*`（单数），2.5 与 Fast DDS 是
   `..._PUBLICATIONS_*`（复数）。**位值相同**，本实现按更常见的复数写法命名。
   位 10/11（`0x400/0x800`，ParticipantMessage writer/reader）是从 Fast DDS /
   rustdds / hdds 交叉确认的，没有在 2.3 正文里逐字找到。
11. **`Locator_t` 的 IPv4 布局是推断。** §9.3.2 只说 `address` 是 16 个 octet。
   「IPv4 放在后 4 字节、前 12 字节为 0」是 Fast DDS / Cyclone 的共同做法，
   正文没有逐字说。若对端期待「前 4 字节」，locator 会被解释成 0.0.0.0 之类。
12. **SPDP 解析是「宽松」的两处**：`readerId` 不校验（规范没要求），
   `PID_PARTICIPANT_GUID` 后 4 字节的 EntityId 也不校验（规范要求是
   ENTITYID_PARTICIPANT）。这样做是为了不被罕见但对端无害的写法挡住；
   代价是身份校验少了一层。
13. **must-understand 的作用范围。** §9.4.2.11 表 9.6 的原文区分
   「在 HeaderExtension 里 → 整条消息作废」「在 Submessage 里 → 只忽略该
   子消息」。SPDP 的样本就是一个 DATA 子消息，所以本实现直接判整条样本失败，
   语义等价；但如果将来把参数列表用到多子消息的 inline QoS 里，需要按
   「只丢这个子消息」处理。
14. **`PID_SENTINEL` 的「必须有」是比规范更严的检查。** §9.4.2.11 的原文是
   「optionally terminated with a sentinel」；理论上一个长度已知的列表可以
   不带 sentinel。本实现要求必须有，因为 SPDP 的 DATA 没有独立长度字段、
   缺 sentinel 时无法区分「结束」与「截断」。所有主流实现的 SPDP/SEDP 都带。
15. **整套 SPDP 没有和真实 DDS 实现跑过互通。** 和 §10.1 一样：规范原文 +
   实现交叉 + 黄金字节，没有第三个解析器参与。`rtps_test` 的 ASan/UBSan
   构建只覆盖到用例本身，不代表与 Fast DDS / Cyclone 的线上兼容。

---

## 11. 交付物

| 文件 | 说明 |
|---|---|
| [include/keel/rtps.h](../include/keel/rtps.h) | Header / Encapsulation / DataSubmessage + Serialize/Parse；SPDP 常量、Duration / Locator / ParticipantProxyData、ParameterList 编解码、`SerializeSpdp` / `ParseSpdp`（header-only） |
| [tests/rtps_test.cc](../tests/rtps_test.cc) | 23 组用例：尺寸、黄金字节、round-trip、封装、补齐、截断、缓冲、畸形帧、大载荷、EntityId、CdrBridge 串联、成本；SPDP 常量 / 单参数 / payload 与整帧黄金字节 / round-trip / sentinel / 截断 / 畸形 / lease 边界 / 缓冲 |
| [CMakeLists.txt](../CMakeLists.txt) | 注册 `rtps_test` |
| [docs/00-index.md](00-index.md) | 文档索引新增本行 |
| [docs/49-rtps.md](49-rtps.md) | 本文 |

## 12. 参考

* OMG DDSI-RTPS 2.3（formal/19-04-03）：§9.4.1 对齐、§9.4.4 Header、
  §9.4.5.1 子消息头、§9.4.5.3 DATA、§10.2 / §10.5 SerializedPayload 与
  RepresentationIdentifier。
  <https://www.omg.org/cgi-bin/doc?formal/19-04-03.pdf>
* OMG DDSI-RTPS 2.2 / 2.5（同节文字对照）：
  <https://www.omg.org/spec/DDSI-RTPS/2.2/PDF>、
  <https://www.omg.org/spec/DDSI-RTPS/2.5/PDF>
* OMG DDS-XTypes 1.3 §7.6.3.1.2：Encapsulation Header 的
  representation identifier / options。
* Cyclone DDS 接收路径（`octetsToNextHeader` 按 E 做 byteswap）：
  <https://github.com/eclipse-cyclonedds/cyclonedds/blob/0671392d/src/core/ddsi/src/ddsi_receive.c>
* Wireshark RTPS dissector（`little_endian ? ENC_LITTLE_ENDIAN : ENC_BIG_ENDIAN`）：
  <https://sources.debian.org/src/wireshark/1.8.2-5wheezy16~deb6u1/epan/dissectors/packet-rtps.c>
* `hdds-micro` 的 `SubmessageHeader` 文档与 BE 回归测试：
  <https://docs.rs/hdds-micro/latest/hdds_micro/rtps/submessages/struct.SubmessageHeader.html>
* RTI 的 RTPS 2.1 规范（`extraFlags` 置零、D=1&K=1 非法）：
  <https://community.rti.com/system/files/filedepot/13/dds_rtps_interoperability_wire_protocol_2.1_formal_2010-11-01.pdf>
* Fast DDS `Header_t` 字段顺序：
  <https://docs.ros.org/en/ros2_packages/kilted/api/fastdds/generated/program_listing_file_include_fastdds_rtps_messages_RTPS_messages.hpp.html>
* OMG DDSI-RTPS 2.3 §9.4.2.11 ParameterList（PID / length / 对齐 / sentinel /
  must-understand 表 9.6）、§9.6.2.2 表 9.19 ParameterId、§10.3 表 10.1
  （发现载荷的 PL_CDR_BE / PL_CDR_LE）、§9.6.1.3 端口映射、§9.6.1.4.1
  默认多播地址：同上 `formal/19-04-03.pdf`。
* OMG DDSI-RTPS 2.5（同节文字更清楚，用于逐字引用
  「PL_CDR_BE … Both the parameter list and its parameters are encapsulated
  using OMG CDR Big Endian」与 `PID_SENTINEL 0x0001`）：
  <https://www.omg.org/spec/DDSI-RTPS/2.5/PDF>
* Fast DDS `BuiltinEndpoints.hpp`（BuiltinEndpointSet 的位值，含位 10/11）：
  <https://docs.ros.org/en/ros2_packages/kilted/api/fastdds/generated/program_listing_file_include_fastdds_rtps_builtin_data_BuiltinEndpoints.hpp.html>
* Wireshark RTPS 解析器的参数序列（`PID_SENTINEL` 的 length 被忽略、参数按
  4 字节对齐循环读取）：
  <https://sources.debian.org/src/wireshark/1.8.2-5wheezy16~deb6u1/epan/dissectors/packet-rtps.c>
* OpenDDS `GuidUtils.h`（`ENTITYID_PARTICIPANT = {00,00,01},0xC1`、
  `ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER = {00,01,00},0xC2`）：
  <http://scoreboard.ociweb.com/dds_doc_ace6tao2_mosquito_linux_doxygen_u1/Doxygen/html/dds/a01092.html>
* rustdds `Duration`（`Duration_t` 的 2^-32 秒分辨率与 `INFINITE` 值）：
  <https://docs.rs/rustdds/0.10.2/i686-unknown-linux-gnu/src/rustdds/structure/duration.rs.html>
* [docs/34-gateway-cdr.md](34-gateway-cdr.md)：CdrBridge 的三尺寸关系与
  「距离接真 DDS 还差什么」的原始清单。
* [docs/21-cdr.md](21-cdr.md)：CDR 线格式、封装头与吞吐基线。
