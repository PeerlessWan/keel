# 45 · 环层槽位完整性校验（可选 CRC-32C）

> 平台：Linux（x86-64，Intel Xeon w7-2495X @2.5 GHz，16 核，GCC 13.3.0，
> Release `-O2 -Wall -Wextra -Werror`）。验证状态：**已实现并实测**
> （`tests/ring_integrity_test.cc`，已注册进 ctest；§5 是它的输出）。
> 最后同步：2026-12-16。
>
> 对应故障矩阵 [F02 位翻转](29-fault-matrix.md)。这篇回答六个问题：
> **默认开还是关、布局怎么变、Loan 怎么算、失败语义是什么、Borrow 要不要验、
> 代价多少**；最后正面回答"这难道不该在 E2E 层做吗"。

---

## 1. 结论

| 问题 | 结论 |
|---|---|
| 默认开还是关 | **默认关**（`ChannelOptions::integrity = Integrity::kOff`）。开关打开时才付钱；关闭时布局、热路径、`RequiredBytes` 与旧实现**逐字节一致**。理由见 §4.3 与 §6 |
| 布局怎么变 | **不塞进槽位**。开关打开时在载荷**之后**加一块 `slot_count × 4 B` 的 CRC-32C 数组；`slot_size` 语义不变、载荷偏移不变。关闭时 `off_crc = 0`、段长不变（§3.1） |
| `RequiredBytes` | 多一个**带默认值**的 `bool integrity = false` 尾参：三参数调用（budget.h、deployment.h、既有测试的硬编码数字）全部保持原值。打开后每段多 `AlignUp(depth × 4, 64)` 字节（depth=8 → +64 B；对小段是 +0.7%，对 70 KB 的段是 +0.09%） |
| Loan 路径 | CRC 在 **`CommitLoan` 时**算，不在 `BeginLoan`（那时载荷还没写）。`DiscardLoan` 不写 CRC——它本来就不会被发布（§3.3） |
| 失败语义 | **新增 `ReadStatus::kCorrupt`**，不复用 `kTorn`。撕裂是竞争（重试），损坏是数据错误（报警）；两者分开计数（`torn_count()` / `corrupt_count()`）（§3.5） |
| Borrow（零拷贝） | **校验**，原地读一遍、不拷贝。`kForbid` 下水位把槽位钉住，所以这次校验对整段借用期有效（§3.6） |
| F02 能不能挡住 | **能**，开关打开时：翻任意一个 bit → 读者拿到 `kCorrupt`、调用方缓冲区一个字节都不被写、`corrupt_count + 1`。512/512 个 bit 位置全部检出（§5）。关闭时行为与 F02 记录完全一致（静默交付），本特性不改变这个基线 |
| 该不该在环层做 | **该做，但默认关**。§6 是完整的正面回应：环层与 E2E 是**两层不同的完整性**，不是二选一；错的是"默认替所有人付这笔 CPU 钱"，不是"环层不该有这个能力" |

**代价速览**（同一台机、同一份二进制的 `publish + read` 实测，见 §4.1）：

| 帧大小 | 每帧增量 | 相对关闭时的拷贝路径 | 关闭 / 打开 |
|---|---|---|---|
| 64 B | **+11 ns** | +39% | 28.6 → 39.7 ns |
| 1 KB | **+214 ns** | **+532%** | 40.2 → 254.4 ns |
| 64 KB | **+4.6 µs** | +158% | 2916 → 7512 ns |

`+532%` 看着吓人，但绝对值只有 214 ns：1 kHz 下是 0.021% 的单核、10 kHz 下是
0.21%。**相对值大、绝对值小，正是"默认关 + 该开的时候开"的理由**——它不是
"永远不值得"，也不是"所有人默认付"。

---

## 2. F02 到底缺了什么

[29 §3](29-fault-matrix.md) 的 F02 记录：

```text
环层原样交付坏帧 200 次；E2E kBadCrc=200/200；接受 0 次
静默损坏：有（若消费者不接 E2E，坏载荷会被环静默交付；环层无 CRC）
```

这条记录的问题不在"E2E 没检出"——E2E 每次都检出了。问题是：

1. **E2E 是可选的应用层调用**。`seal`/`verify` 写在用户代码里，忘一次就没有任何保护，
   而 keel 的营销单位是"用了 keel 就安全"。安全边界不该由"用户是否记得调一个函数"决定。
2. **零拷贝路径没有 E2E 的落脚点**。`Borrow` 借出的是段内指针，应用拿到的是**已经
   发布**的字节；E2E 帧头在槽位里，但"这一帧在发布之后有没有被改坏"是**环的**问题，
   不是解码器的问题。应用层只能在拷贝之后校验——而 Borrow 根本不拷贝。
3. **传输层的完整性属于传输层**。以太网有 FCS、TCP 有校验和，它们都不因为"应用层
   有 E2E"而关掉。[04 §2.4](04-safety.md) 已经论证过：端到端校验和链路校验覆盖的
   故障集合不同，前者不能替代后者，反之亦然。共享内存不是"绝对可靠"的介质：
   写者越界、DMA、硬件位翻转、驱动 bug 都能改坏一个已发布的槽位。

所以缺的不是"再来一次 E2E"，而是**环自己知道"我交付的这帧是不是我发布的那帧"**。

---

## 3. 设计

### 3.1 布局：CRC 数组放在载荷之后，且只在开关打开时存在

```text
off_header   = 0
off_readers  = 4096
off_marks    = off_readers + max_readers × 4096
off_payload  = off_marks   + slot_count   × 64
off_crc      = integrity ? AlignUp(off_payload + slot_count × slot_size, 64) : 0
total_bytes  = AlignUp(integrity ? off_crc + slot_count × 4 : off_payload + slot_count × slot_size, 64)
```

| 配置 | 关闭 | 打开 | 增量 |
|---|---|---|---|
| depth=8, slot=64, readers=1 | 9216 B | 9280 B | +64 B（8×4=32，按 64 对齐） |
| depth=4, slot=256, readers=2 | 13568 B | 13632 B | +64 B |
| depth=8, slot=64, readers=16 | 70656 B | 70720 B | +64 B（+0.09%） |

这三行是裸 `Ring::RequiredBytes(depth, slot, readers)`，`readers` 就是表里的数，不含调试读者。通道段和内存池用 `WithDebugReaders`，同一组应用订阅者再加 2 页：`(8,64,1) 17408→17472`、`(4,256,2) 21760→21824`、`(8,64,16) 78848→78912`。打开完整性仍只多 64 B。

三个被否掉的方案，以及为什么：

| 方案 | 否决理由 |
|---|---|
| 把 4 B 塞进槽位（`stride = slot_size + 4`） | `slot_size` 是**读者可见的载荷长度**（`Read` 的 `out_len` 下限、`Borrow` 的 `len`、ChannelOptions::payload_bytes）。要么改语义（破坏所有调用方），要么让载荷起点按 4 B 错位——而槽位要求 64 B 对齐（缓存行、将来 mprotect 隔离） |
| 永远预留 CRC 数组（不管开不开） | `RequiredBytes` 对所有人生变，`budget_test` / `deployment_test` / `service_spec_test` 里所有硬编码数字（13568、70656…）与实际分配一起漂移。为了一个多数部署不开的特性，让全部预算数字动一次，是纯亏损 |
| 单独一条"校验通道" | 校验必须与数据同槽同序号，分开发布就会出现"数据到了校验没到"的窗口，反而制造新的撕裂语义 |

关闭时 `off_crc = 0`，裸环的 `total_bytes` 与加 integrity 之前的公式一样（`tests/ring_integrity_test.cc`
的 `SwitchOffIsByteIdentical` 用 9216 / 13568 / 70656 钉住**不含调试读者**的裸环）。通道段预算已经另加了 2 个调试读者页，那次变化与完整性开关无关。

- 打开完整性是**纯增量**：段尾多 CRC 数组，别的偏移不动；
- 不要把上表的 9216 / 13568 / 70656 当成 `E_POOL_TOO_SMALL` 的数字。

### 3.2 校验范围：整个槽位，不是 `len`

CRC 覆盖 `[off_payload + idx×slot_size, +slot_size)`，即**读者会拿到的全部字节**。

为什么不只覆盖 `len`：

- 环**不记录** `len`（`Publish` 的 `len` 只是这次拷贝多少，槽位里没有长度字段）。
  要按 `len` 校验就得再加一个 4 B 长度字段、并让读者按 `len` 截断——那会改
  `Read` 的既有契约（今天读者拿到的永远是 `slot_size` 字节的定义域）。
- `Publish` 在拷贝之后把 `len` 之后的字节清成 0，`BeginLoan` 在交出指针之前把整槽清成 0。
  CRC 覆盖的是这次写入加上尾部零，不是上一帧的残字节。尾部零仍会被读者读到。

代价：CRC 成本跟 `slot_size` 走，不跟实际帧长走。所以 `payload_bytes` 必须按真实
最大帧配置（这本来就是既有要求：读者按 `slot_size` 收帧）。§4 的所有数字都是
"每帧 `slot_size` 字节"的成本。

### 3.3 写侧：`Publish` 与 `CommitLoan`

```text
Publish:      mark = (seq<<1)|1  →  写屏障  →  memcpy 载荷  →  尾部清零  →  写 crc[idx]  →  mark = seq<<1 (release)  →  latest_seq = seq+1
CommitLoan:   （调用方已经写完载荷）        →  写 crc[idx]  →  mark = seq<<1 (release)  →  latest_seq = seq+1
BeginLoan:    mark = (seq<<1)|1  →  写屏障  →  整槽清零  →  交出指针（**不**算 CRC：此时载荷还不存在）
DiscardLoan:  什么都不发（mark 停在"写入中"，读者看到 kTorn；从未发布过，也就没有 CRC 可言）
```

顺序为什么成立：`crc[idx]` 是 relaxed 存储，但它在 `mark` 的 **release** 存储之前；
读者用 **acquire** 读到稳定的 mark 之后，一定也能看到那一次 CRC 存储（release 序列）。
不需要额外屏障。

Loan 路径的关键点：**CRC 只能在 `CommitLoan` 算**。`BeginLoan` 返回的是裸指针，
数据是调用方在函数返回之后写的；提前算等于算半截。这与 `Publish` 的差别只是
"拷贝发生在环内还是环外"，提交点的收尾序列两者完全一致。

一个容易误读的语义：**`CommitLoan` 之前**调用方改了字节，CRC 会覆盖**改后**的内容，
读者拿到 `kOk`。这是对的——CRC 保护的是"发布之后的帧"，不是写入方的输入。
`tests/ring_integrity_test.cc` 的 `LoanChecksumsAtCommit` 把这一条也钉住了。

### 3.4 读侧：先校验、后拷贝

```text
before = mark.acquire                       // 必须等于 (seq<<1)
stored = crc[idx].relaxed                   // 与 before 同一帧
computed = Crc32c(payload[idx], slot_size)  // 只读段内，不碰 out
if (computed != stored) {
    if (mark.acquire != before) → kTorn     // 校验期间被覆盖：竞争，不是损坏
    else                        → kCorrupt  // 帧确实是坏的；**out 一个字节都没写**
}
memcpy(out, payload[idx], slot_size)
read_barrier
if (mark.acquire != before) → kTorn         // 拷贝期间被覆盖（沿既有逻辑）
else                        → kOk
```

为什么坚持"先校验后拷贝"：

- 先拷贝再校验的话，`kCorrupt` 时**坏数据已经躺在调用方的缓冲区里**了。返回值是
  对的，但"返回 kCorrupt 但 out 里有坏字节"仍然是一条静默通道：任何忽略返回值、
  或者把 out 交给下游的代码，都会把坏数据传出去。测试用 `0xA5` 铺满 out 来证明
  `kCorrupt` 时它一个字节都没被改。
- 代价几乎为零：CRC 读过的缓存行紧接着被 memcpy 再读一次，第二次命中 L1/L2。

两次 mark 比较的分工：**第一次比较之后、第二次之前**如果 mark 变了，说明是写者
覆盖（`kAllow` 才有），必须报 `kTorn`；只有 mark 自始至终没变，CRC 不符才归为
`kCorrupt`。少了这一步，`kAllow` 通道上的正常覆盖会被误报成数据损坏。

### 3.5 失败语义：`kCorrupt` ≠ `kTorn`

| | `kTorn` | `kCorrupt` |
|---|---|---|
| 含义 | 帧**还没写完**，或读的过程中被写者覆盖 | 帧**已经写完**、标记稳定，但内容与发布时记下的 CRC 不符 |
| 性质 | 暂时性竞争 | 数据错误 |
| 调用方该做 | 重试/跳过（`kQueue` 下写者太快） | **报警**：DTC、降级、丢弃该帧并记录 |
| 环内计数 | `torn_count()` | `corrupt_count()` |
| 游标 | 前进一条（否则永远卡住） | 前进一条（同左） |
| 何时出现 | 任何通道 | 仅开关打开时 |

**不能复用 `kTorn`**：把"数据坏了"混进 `torn`，告警路径就会把"写者太快"和
"内存/硬件出了问题"当成同一件事——前者是设计内的（`kLatest` 本来就允许覆盖），
后者是必须上报的故障。两个计数器分开，`corrupt_count() > 0` 就是"有人交付过坏帧"
的直接证据。

游标推进是与 `kTorn` 一致的选择：不推进的话读者会永远卡在同一个坏帧上，
`kQueue` 通道会因此死锁（写者等水位、读者等数据）。坏帧被丢弃、序号跳过，
`e2e::Checker` 会把它记成 `kLost`——这正是我们想要的"上层能看到丢了"。

### 3.6 Borrow：原地校验

**决策：校验。** 理由：

1. 不校验的话，零拷贝路径（高帧率数据最爱用的路径）会成为唯一的洞——正好与
   "保护那些不接 E2E 的消费者"的目标相反。
2. `kForbid` 下借用期间游标不前进、水位挡住写者，槽位不可能被覆盖，所以
   **借用时刻的校验对整个借用期都有效**。这不是"抽查"，是真正的保证。
3. 代价比拷贝路径低：只读一遍（不拷贝）。实测 64 KB：`publish+borrow` 关 1413 ns、
   开 6130 ns（+4717 ns），仍比 `publish+read` 开启校验的 7512 ns 便宜约 18%。

`kAllow` 下的 Borrow 本来就不安全（[borrow_test](../tests/borrow_test.cc) 的
`BorrowUnderAllowIsUnsafeButDetectable` 记录了这一点）：内容随时可能被覆盖，
此时的校验只是**借用时刻的快照**，不构成保证。文档和 API 注释都写清楚了。

### 3.7 跨进程一致性：段头记录开关，版本拒绝混跑

- `RingHeader` 新增 `integrity`（0/1）与 `corrupt`（累计计数）。两者都在 128 B 头部
  预留区内，且都在 `magic` 的 release 存储之前写入——看到有效 magic 就一定能看到它们。
- `Ring::SegmentInfo` 带 `integrity`，`Publisher::Create` / `Subscriber::Open` 在段头
  校验里比较它：不一致直接失败（`nullopt` + 诊断），**绝不"降级成不校验"**。
  诊断会明确写出两端的开关（"段头 integrity=on，本端 integrity=off"）——因为
  "槽位/depth/readers 全对、只有开关不同"是一种独立的错配，不能让用户照着 auth
  的提示去查一个不存在的差异（`ChannelRejectsMismatchedSwitch` 断言了这句文案）。
- 外部内存构造（`Ring(base, ..., init=false, ..., integrity)`）若与段头不符直接
  `abort()`：布局由开关决定，按错误的理解继续跑就会按错误偏移读写。与既有的
  "`bytes` 不足就 abort"同一口径（`HeaderMismatchAborts` 用 fork 观察子进程的
  `SIGABRT` 来钉住这一条）。
- 段头版本 **1 → 2** 是 integrity 这一轮：旧二进制不认识 `integrity` 字段；不升版本的话，旧读者会
  打开新段、**静默地**读到正确数据但不校验——这正是本特性要消灭的降级。
  升版本让新旧混跑在 Open 阶段就大声失败（代价：跨版本接管死写者的段需要先删段，
  见 §7）。当前段头是 **v3**：同一块预留区里增加了 `app_readers`，通道段的读者槽比应用订阅者多 2 个调试名额。v2 段同样会被拒绝挂载。

> `auth`（docs/46）与 `integrity` **理论上正交**：认证帧在槽位**内**（`slot_bytes =
> payload_bytes + 12 + tag`），CRC 数组在载荷**之后**（段尾），两者互不改写对方的
> 字节；`ChannelOptions` 也允许同时打开。但**这个组合没有用例**——`channel_auth_test`
> 全部跑在 `integrity=kOff` 上，`ring_integrity_test` 全部跑在 `auth=kNone` 上。
> 按实测口径，它今天只能算"设计上正交、未实测"（docs/46 §9 同样记为未测）。

### 3.8 预算一致性

- `budget.h` 的 `Compute(graph, bool channel_integrity = false)` 直接调
  `Ring::RequiredBytes(depth, payload, readers, integrity)`——与建段同一个函数，
  不另写公式。默认 `false` 时所有既有数字不变。
- `deployment.h` 的 `PoolSegmentBytes` / `E_POOL_TOO_SMALL` **按开关计费**
  （2026-12-16 更新，此前是 `integrity=off` 的单一口径）：`ChannelSpec::integrity`
  已存在，`PoolSegmentBytes(history, payload, subscribers, integrity)` 把第四个参数
  **透传**给 `dp::Ring::RequiredBytes`——预算与建段用同一个函数，所以"校验通过、
  建段失败"在结构上不会发生。
- `integrity: off`（默认）时每个既有预算数字逐字节不变；`on` 时每段多
  `AlignUp(depth × 4, 64)` 字节（depth=8 → 64 B；64 个槽位也只有 256 B），
  由预算**自动**加进去，**不再需要手工补账**。三组真实对账（`yaml_test`）：
  `(8,64,1) 17408 → 17472`、`(4,256,2) 21760 → 21824`、`(8,64,16) 78848 → 78912`
  （应用订阅者 + 2 个调试读者页；打开完整性再 +64 B），见 [23 §5.2.1](23-yaml.md)。

---

## 4. 代价：实测与"什么时候该开"

### 4.1 每帧成本（x86-64，Xeon w7-2495X @2.5 GHz，共享机 load≈20）

`publish + read` 一帧的墙钟时间（3 轮取最小），CRC 后端 `x86-sse4.2`：

| 槽位 | 关闭 | 打开 | 增量 | 相对拷贝路径 |
|---|---|---|---|---|
| 64 B | 28.6 ns | 39.7 ns | **+11.1 ns** | +39% |
| 1 KB | 40.2 ns | 254.4 ns | **+214.2 ns** | +532% |
| 4 KB | 91.0 ns | 520.7 ns | **+429.7 ns** | +472% |
| 16 KB | 459.6 ns | 1816.5 ns | **+1356.9 ns** | +295% |
| 64 KB | 2916.2 ns | 7512.3 ns | **+4596.1 ns** | +158% |

零拷贝（`publish + borrow`）：

| 槽位 | 关闭 | 打开 | 增量 |
|---|---|---|---|
| 64 B | 25.3 ns | 38.8 ns | +13.4 ns |
| 64 KB | 1413.4 ns | 6130.3 ns | +4716.8 ns |

纯 CRC 成本（`e2e::Crc32cThroughput`，同一台机）：

| 尺寸 | ns/次 | 吞吐 |
|---|---|---|
| 64 B | 8.2 ns | 7.8 GB/s |
| 1 KB | 120.0 ns | 8.5 GB/s |
| 64 KB | 2729.8 ns | 24.0 GB/s |

两个必须说明的数字：

- **64 KB 的 24 GB/s 才是硬件路径的真实吞吐**。1 KB 只有 8.5 GB/s，是因为
  `e2e.h` 的 4 路并行在 1 KB 上要付 3 次移位矩阵合并（~90 cycles）——固定开销
  占了 40%。这不改变结论（本特性复用 E2E 那份实现，不重写）。
- 每帧有**两次** CRC：写者发布时一次、读者校验时一次。所以 1 KB 的
  `+214.2 ns ≈ 2 × 107 ns`，与上表的 120 ns/次（含调用开销）对得上。
- 共享测试机（load average ≈ 20）上的绝对值偏差约 ±20%；开/关是同一进程内的相邻
  测量，**相对比例**比绝对值可信。

### 4.2 换算：这些纳秒在你的帧率下是多少

每帧增量 × 帧率 = 单核占用。下表是"每帧净成本"折算的单核百分比：

| 槽位 | +ns/帧 | 1 kHz | 10 kHz | 单核 1% 上限 | 单核 0.1% 上限 |
|---|---|---|---|---|---|
| 64 B | +11.1 ns | 0.0011% | 0.011% | 901 kHz | 90 kHz |
| 1 KB | +214.2 ns | 0.021% | 0.214% | 46.7 kHz | 4.7 kHz |
| 4 KB | +429.7 ns | 0.043% | 0.430% | 23.3 kHz | 2.3 kHz |
| 16 KB | +1356.9 ns | 0.136% | 1.36% | 7.4 kHz | 737 Hz |
| 64 KB | +4596.1 ns | 0.460% | **4.2~4.6%** | 2.18 kHz | 218 Hz |

（全部是 `ring_integrity_test` 的实测输出。上限 = `1e7 / delta_ns` 与 `1e6 / delta_ns`。）
同一个二进制在同一台共享机上两次运行的绝对值有 ±10% 抖动（64 KB@10 kHz 量到过
4.25% 和 4.60%），所以判据用数量级（≤1% / ≤5%），不要用小数点后两位。

### 4.3 决策：默认关，以及"什么时候该开"的具体判据

**默认关**。理由按重要性排序：

1. **默认值必须对既有部署零代价**。keel 现在的默认路径是"发布/读取各一次 memcpy"，
   64 KB 上 CRC 会让这条路径变慢 2.6 倍。给所有用户默认加这道税，是在用一个
   他们没要求的特性换他们的 CPU 预算。
2. **重复校验是纯浪费**。接了 `e2e::Checker` 的应用已经在校验（而且它还能查
   丢失/重复/乱序，环层 CRC 查不了这些）。两层都开等于同一段字节算两遍。
3. **默认开会让"代价"变成隐形的**。默认关 + 显式开关，代价写在部署配置里、
   写在 `ChannelOptions` 里，评审时看得见。

**什么时候该开**（判据，不是口号）：

> 该通道的消费者**不接 E2E**（或该通道是零拷贝 `Borrow` 路径、E2E 没有落脚点），
> 且 `帧率 × 每帧增量 ≤ 单核 1%`。

用 §4.2 的表换算成一句可执行的话：

| 场景 | 结论 |
|---|---|
| **payload ≤ 4 KB，帧率 ≤ 10 kHz** | **开**。最坏 0.43% 单核（4 KB@10 kHz），常见控制帧（64 B~1 KB）只有 0.01~0.2%——完全可忽略 |
| payload ≤ 4 KB，帧率 10 kHz ~ 20 kHz | 开，代价 0.4%~0.9% 单核，仍然划算 |
| payload 16 KB 左右，帧率 ≤ 5 kHz | 开（≈0.7% 单核）；≥ 10 kHz 时要先看预算（1.36%） |
| **payload ≥ 64 KB 且帧率 ≥ 10 kHz** | **别默认开**（4.2~4.6% 单核，且这类大帧通常已有应用层帧格式/校验）。要么接 E2E，要么只给安全相关的那几条通道开 |
| 任意尺寸，但消费者已经接了 `e2e::Checker` | 不开（重复校验没有收益） |

反过来，"N 字节 / M Hz"的一句话版本：**N = 4 KB、M = 10 kHz 以内该开；超过
16 KB 且高于 5 kHz 不该默认开**。这两条线都来自 §4.1 的实测，不是拍的。

**哪些是实测、哪些是换算**（免得把换算公式当成第二份实测）：

- §4.1 / §4.2 的**每帧增量**（64 B +11.1 ns、1 KB +214.2 ns、4 KB +429.7 ns、
  16 KB +1356.9 ns、64 KB +4596.1 ns）全部来自**同一次运行**的
  `ring_integrity_test`（同一台机、同一份二进制、x86-sse4.2 后端），是实测值。
- §4.2 的**百分比**与**帧率上限**是由实测值**换算**的：`percentage = delta_ns × f / 1e9`，
  `上限 = 1e7 / delta_ns`（1% 单核）。没有第二套实测，公式在上面，换机器可以自己重算。
- §4.3 的两条线（N=4 KB / M=10 kHz、16 KB / 5 kHz）是**从实测值推出来的判据**，
  不是另外测出来的业务结论。它们的依据就是那 5 行实测增量 + 1% 单核的预算假设。

### 4.4 为什么不做"按 payload 自动开"

考虑过，否掉了：

- 自动策略会在 `payload_bytes` 跨过阈值时**静默改变安全语义**（今天校验、明天不校验），
  而 `payload_bytes` 是随帧格式演进而变的。安全属性不能是"载荷大小的函数"。
- 两端必须一致。自动策略把"是否一致"变成了"两端是否恰好算出了同一个阈值"，
  比显式配置更难排查。
- 显式开关 + 段头记录 + Open 阶段拒绝不一致，才是可审计的：`keel top`/段头里
  一眼能看到这条通道到底有没有校验。

---

## 5. F02 现在能不能挡住（证据）

`tests/ring_integrity_test.cc`（已注册进 ctest）。用例与断言摘录：

```text
[x86-64, 2026-12-16]
ok    SwitchOnRoundTrip            # 200 帧正常收发，corrupt=0
ok    BitFlipEveryBitIsCaught      # 64 B 槽位 512 个 bit 位置逐个翻转 → 512/512 kCorrupt
ok    BitFlipInCrcFieldIsCaught    # CRC 字段自己被改也检出
ok    SwitchOffIsByteIdentical     # 关闭：段长 9216/13568/70656 不变、坏帧照旧交付（F02 基线）
ok    LegacySegmentVersionRejected # v1 段被拒绝，不静默降级
ok    LoanChecksumsAtCommit        # Commit 前改：kOk（CRC 覆盖改后内容）；Commit 后改：kCorrupt
ok    TornIsNotCorrupt             # 被覆盖的槽位是 kTorn，corrupt 计数不涨
ok    BorrowVerifiesInPlace        # 借用原地校验，坏帧不返回指针、游标前进
ok    BudgetAccountsForCrcBytes    # Compute(graph) / Compute(graph, true) 与 RequiredBytes 一致
ok    ChannelRejectsMismatchedSwitch   # 两端开关不一致 → Open=nullopt + 诊断点名 integrity
ok    ChannelCorruptIsNotDelivered     # 公共 API：不接 E2E 的消费者，开=不交付、关=照收
ok    HeaderMismatchAborts             # 外部内存构造开关不符 → 子进程 SIGABRT
ok    Performance                      # 开/关纳秒表（全文件 3174 checks，0 failures）
```

`BitFlipEveryBitIsCaught` 的注入点是"**发布完成（标记稳定）之后、读者读取之前**"，
正是 F02 的位翻转场景；断言三件事：

1. `ReadNext` 返回 `kCorrupt`（而不是 `kOk`）；
2. 调用方缓冲区仍是预填的 `0xA5`（坏字节一个都没落地）；
3. `corrupt_count()` 精确等于注入次数，且 `torn_count() == 0`（没混进撕裂计数）。

`ChannelCorruptIsNotDelivered` 是 F02 的端到端复现（消费者**完全不接 E2E**）：
关闭时 `Read` 返回 `kOk` 且交付被改坏的字节（与 [29 §3](29-fault-matrix.md) 记录的
"环层原样交付坏帧"是同一个现象）；打开时返回 `kCorrupt`、缓冲区不变、
`corrupt_count()==1`。

**边界（必须一起说）**：

- CRC 只防**偶然**错误，不防蓄意伪造——知道 `data_id` 且重算 CRC 的伪造会被接受。
  那是 [38 E2E 认证](38-e2e-auth.md) 的职责。
- 环层 CRC 不查丢失/重复/乱序（序号状态机在 `e2e::Checker`），也不做新鲜性。
- `Borrow` 的校验是**借用时刻**的快照：`kForbid` 下有效（水位钉住槽位），
  `kAllow` 下借用本来就不安全。
- 默认关。**"用了 keel 就安全"这句话，只有在该通道显式 `integrity = kOn` 或
  应用接了 `e2e::Checker` 时才成立**——这正是 §6 的结论。

---

## 6. 正面回应："这应该在 E2E 层做"

这个反对意见很硬，值得逐条回答。

### 6.1 两层做的是不同的事

| | E2E（`e2e::Checker`） | 环层 CRC |
|---|---|---|
| 覆盖的故障 | 端到端：源端到目的端之间任何位置（含网络、队列、应用） | 段内：帧发布之后到读者读取之前，**共享内存**被动过 |
| 能查什么 | CRC + 序号（丢失/重复/乱序）+ `data_id`（接错源） | 只有"内容变了没有" |
| 谁保证执行 | 应用必须记得调 `Seal`/`Verify` | 环自己，读者无从绕过 |
| 零拷贝路径 | 没有落脚点（`Borrow` 不拷贝，应用只能在别处校验） | `BorrowNext` 里顺手验掉 |
| 代价 | 一次 CRC + 状态机 | 一次 CRC（发布侧）+ 一次（读取侧） |

关键点：**E2E 的"端到端"恰恰意味着它管不到"中间某一跳"的完整性**。共享内存这一跳
的完整性，和以太网 FCS 管链路、TCP 校验和管传输是同一个层次的划分。取消环层 CRC
的理由如果是"上面有 E2E"，那同样可以取消以太网 FCS——这个推理不成立。

### 6.2 反对意见里正确的部分

有一半是对的，而且**默认关就是对它的承认**：

- 如果消费者已经接了 E2E，环层再算一遍 CRC 是重复劳动（同一段字节两次 CRC +
  两次内存读），在 64 KB / 10 kHz 上就是 4.6% 单核的纯浪费。
- 所以正确做法不是"默认开"，也不是"不做"，而是：**把它做成一个部署期可见、
  由应用选择付不付的选择**，并且在两边都开时明确知道自己在重复付钱。

### 6.3 为什么不能只靠"应用记得"

"应用层做校验"在工程上等价于"每一个消费者都要记得做校验"——这恰恰是 F02 暴露的
问题：keel 自己的示例、测试、内部消费者里，只要有一处没接 E2E，这一路就是静默的。
安全机制不能依赖"所有人都记得"。

### 6.4 结论

- **能力应该存在**：环层是唯一能覆盖"段内被动过"和"零拷贝 Borrow"这两块的地方。
- **默认应该关**：因为它的代价对已经接了 E2E 的部署是纯浪费，而默认值要为多数
  用户的最优解服务。
- **文档/API 必须把边界说清楚**：不接 E2E 的消费者，要么打开它，要么承认这一路
  没有完整性保护。

---

## 7. 还缺什么

| 缺口 | 影响 | 需要什么 |
|---|---|---|
| ~~部署图没有逐通道开关~~ **已闭环（2026-12-16）** | 当时的情形：`E_POOL_TOO_SMALL` 按 off 口径算，开了完整性要手工加 `AlignUp(depth×4,64)` B/段 | 已做：`deploy::ChannelSpec::integrity`（`Integrity::kOff/kOn`）+ `yaml.h` 的 `integrity:` 键 + 预算/装配联动（`PoolSegmentBytes` 透传 `RequiredBytes`，§3.8）。**行式 DSL 的 `integrity:` 键也在 2026-12-16 补齐**（`include/keel/config.h`，与 YAML 逐字同义、写错报错不降级），且 `keel-cli doctor` / `graph` 现在按后缀选解析器，两套格式的图都能看见这个开关（见 [46 §9](46-channel-auth.md) 第 3 条） |
| 只有 CRC-32C，没有长度字段 | CRC 覆盖整槽（`slot_size`），不跟实际 `len` 走 | 需要按实际帧长校验时，得先在槽位里加 4 B 长度（会改 `Read` 契约，单独立项） |
| ARM 未实测 | 只有 x86 数字 | `ctest -R ring_integrity_test` 在 Jetson / RK3588 各跑一遍（CRC 走到 `aarch64-crc32`） |
| 跨版本接管 | v1 / v2 段被 v3 拒绝，需要先删段 | 有持久化需求时再谈迁移；今天的段都是运行期创建的 |
| 损坏后的动作 | 环只报 `kCorrupt` + 计数，不自动降级 | 由 Supervisor/`corrupt_count()` 的消费者接线（与 F02 的"报警"层同一件事） |
| ~~C ABI 没有开关~~ **已闭环（2026-12-23）** | `keel_channel_options` 按 `struct_size` 向后追加 `integrity`；旧尺寸行为不变。`kCorrupt` 仍映射 `KEEL_ERROR_CORRUPT = -13` | 见 [54](54-release-v0.1.0.md) |
| `auth` × `integrity` 同开未实测 | 两者设计上正交（认证帧在槽位内、CRC 数组在段尾），`ChannelOptions` 允许同开，但没有组合用例——`channel_auth_test` 只跑 `integrity=kOff`，本测试只跑 `auth=kNone` | 加一个 `auth=mac64 + integrity=kOn` 的端到端用例（正常帧 + 位翻转 + 篡改 tag 三种），放进 `channel_auth_test` 或本测试 |

---

## 8. 怎么跑

```bash
bash scripts/build_linux.sh --build --jobs 16 --target ring_integrity_test
./build/linux/ring_integrity_test

# ctest（已注册，fast 标签；性能段约 0.3 s）
ctest --test-dir build/linux -R ring_integrity_test --output-on-failure

# 只关心 F02 证据
./build/linux/ring_integrity_test | sed -n '/BitFlipEveryBitIsCaught/,$p'
```

性能数字受机器负载影响：判据是"开/关相对比例"和 `corrupt_count()` 的精确值，
不是绝对纳秒。换机器时重跑一遍，按 §4.2 的公式重算自己的阈值。
