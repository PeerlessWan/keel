# 数据面帧认证：把 `e2e_auth.h` 接进通道（`ChannelOptions::auth`）

> 2026-12-16 交付。上一轮（[38-e2e-auth.md](38-e2e-auth.md)）做完了认证**库**：
> SipHash-2-4 整帧标签、12/12 用例、`ForgedFrameWithValidCrc` 证明 F04 的伪造帧
> 在库里被拒。但 `channel.h` / `ports.h` / `gateway.h` 都不知道它存在——
> **产品上 F04 仍然开着**。本文记录把这条能力接到数据面之后的决策、语义、
> 判据与实测，以及"还差什么"。
>
> 阅读顺序建议：§1（一页结论）→ §2（密钥与威胁模型）→ §3（fail-closed）→
> §4（单向开启）→ §5（与 E2E CRC 的关系）→ §6（性能判据）→ §8（测试证据）。

## 1. 一页结论

| 问题 | 结论 |
|---|---|
| 帧长什么样 | `auth: none` → 裸载荷（与加认证之前**逐字节一致**）；`mac32/mac64` → `[12 B e2e 头][载荷][tag]`，整个帧装在环槽位里 |
| 谁签名 / 谁验签 | `Publisher::Publish` 调 `e2e::Seal` + `Authenticator::Seal`；`Subscriber::Read/Borrow` 调 `Authenticator::Verify`，**通过才交付载荷** |
| 密钥从哪来 | **部署图只写模式**。`keel-run --auth-key-file` 把「通道名 + 32 位十六进制」读进 `AuthKeyring`（可带上一把钥和 `epoch` 行）。库本身仍不读环境变量。双钥、key id、boot epoch 与毒化锁存见 `tests/gap_a_test.cc` |
| 失败怎么办 | **fail-closed**：丢弃 + `auth_rejections()` 计数，绝不回退 `kNone`（§3） |
| 一端开一端没开 | 认证模式**参与段布局**，所以 Open/Create 阶段就失败，并从段头反推对端模式给出诊断（§4） |
| 和 E2E CRC 的关系 | MAC 覆盖整帧（含 CRC 字段）⇒ **接收路径不再跑 `e2e::Checker`/CRC**；发送侧仍写 CRC（帧保持是合法 e2e 帧）（§5） |
| 什么帧大小以下可以开 | 实测 `≈ 90 ns + 0.75 ns/B`（每帧端到端认证开销；共享测试机上多次运行落在 0.75–0.85 ns/B）。1% 单核预算下：10 kHz → ≤ 1.2 KB，1 kHz → ≤ 13 KB，100 Hz → ≤ 64 KB（封顶）（§6） |
| 默认开还是关 | **默认关**（`auth = kNone`）。理由：不改既有基线、灰度和诊断成本、以及"没配密钥就等于没保护"的装配风险。**建议按通道显式开启，新部署默认 `mac64`**（§7） |
| F04 封住了吗 | **产品路径上封住了**：`channel_auth_test` 的 `ForgedFrameWithValidCrc` 用真实 `Publisher`/`Subscriber` 证明"DataID 正确 + CRC 合法 + 无密钥"的帧被丢弃、计数、且一个字节都不交付（§8） |

## 2. 密钥从哪来：决策与威胁模型

### 2.1 决策

**部署图只声明模式，密钥永不进部署图；密钥由装配层在 Build 期注入。**

```cpp
// 部署图（GraphSpec）：只有"要认证"，没有密钥
deploy::ChannelSpec scan;
scan.name = "scan";
scan.auth = deploy::AuthMode::kMac64;   // none | mac32 | mac64

// 进程启动时：供应流程读密钥 → AuthKeyring → ContextOptions
keel::AuthKeyring keys;
keys.SetHex("scan", key_hex_from_somewhere);   // 32 个 hex 字符 = 16 B

keel::ContextOptions options;
options.auth_keys = &keys;                     // 必须比 Context 活得久
auto ctx = keel::Context::Build(graph, "ecu", options, &error);
```

三条被明确拒绝的做法：

1. **不把密钥写进部署图**。部署图会被复制、打印进诊断、进日志、进版本库、进 CI
   缓存——密钥一旦在那里，SipHash 的 128 位密钥就等于公开（[38](38-e2e-auth.md) §4）。
   `deploy::ChannelSpec` 里**没有**密钥字段，这是结构性的，不是约定。
2. **不让库去读环境变量/文件**。`e2e_auth.h` 的约定是"密钥从哪来是上层策略"，
   本层延续：库只提供 `ParseAuthKeyHex`（纯解析）与 `AuthKeyring`（纯存储）。
   读 0600 文件、`getenv`、KMS 调用都在应用侧（示例见 §2.4）。
3. **缺钥不降级**。图里 `auth: mac64` 但 `AuthKeyring` 里没有这条通道 →
   `Context::Build` 返回 `E_CONTEXT_AUTH_KEY_MISSING` 并拒绝启动。**不会**悄悄
   按 `none` 跑——那会让一张"以为开了认证"的图继续暴露在 F04 上。

直接使用 `Publisher`/`Subscriber`（不经 `Context`）时，密钥通过
`ChannelOptions::auth_key` / `auth_key_size` 传入：**不拥有**，调用方保证这 16 字节
在通道存活期间有效（`Authenticator::Create` 只把它读成 k0/k1，之后不再引用指针）。

### 2.2 三种来源的取舍

| 来源 | 挡住什么 | 向谁暴露 | 适用 |
|---|---|---|---|
| 环境变量（`KEEL_AUTH_KEY_<CH>`） | 版本库泄漏、镜像分层泄漏 | **同 uid 的任何进程**可读 `/proc/<pid>/environ`；`docker inspect`、崩溃报告、`ps e` 也会带出来 | 仅开发机 / CI。**不要**用于产线 |
| 0600 密钥文件（root 拥有，tmpfs） | 普通用户、同 uid 的其它进程（权限位挡住）；掉电不落盘（tmpfs） | root、能读该文件的进程；若读进普通内存则可能进 core dump / swap | **产线默认**。启动时读入 → 降权 → 建通道 |
| KMS / HSM / TPM 下发 | 上面全部 + 主机文件系统泄漏；支持轮换与审计 | 只有持有设备身份的进程；仍不防本机 root（可 ptrace） | 强模型（车端网关、跨域控制器） |

### 2.3 威胁模型（明确写出不防什么）

**防**：能读总线/共享内存、能构造并注入任意帧与任意 DataID、知道本实现全部细节
（Kerckhoffs）的**外部**攻击者——F04 里的"多厂商 ECU / 网关外网侧"。开了
`mac64` 之后，伪造一帧的成功率是 2^-64（`mac32` 是 2^-32，见 §7）。

**不防**（与 [38](38-e2e-auth.md) §4 同一张清单，这里只是接线后的补充）：

- 本机 **root**：可 ptrace、读 `/proc/<pid>/mem`、读密钥文件、改 `AuthKeyring`；
- **供应流程被污染**：给错钥、把 A 设备的钥发给 B 设备（后果见 §4 的"密钥不一致"）；
- **编译产物被替换**、动态库注入；
- **功耗/电磁/时序侧信道**：SipHash 无查表、标签比较是常数时间，但没有做
  dudect/ctgrind 级别的统计验证；
- **整帧重放**：认证只回答"这帧是不是持钥方发的"，不回答"是不是新的"。通道层
  **没有** `e2e::Checker`（§5 的决策），所以重放窗口与 key id/轮换仍是
  [38](38-e2e-auth.md) §9 的待办；
- **机密性**：认证 ≠ 加密，载荷仍是明文。

### 2.4 应用侧参考写法（不属于库）

```cpp
// 产线：0600 文件 → 读到临时缓冲 → 立刻放 AuthKeyring（后者析构时清零）
std::string hex = ReadFileToString("/etc/keel/keys/scan.hex");   // 应用自己的函数
keel::AuthKeyring keys;
if (!keys.SetHex("scan", hex)) { LogFatal("bad key material"); }
// hex 用完即弃：std::fill(hex.begin(), hex.end(), '0');  （尽力而为）

// 开发机：环境变量（仅在开发配置里启用）
if (const char* env = std::getenv("KEEL_AUTH_KEY_SCAN")) {
    keys.SetHex("scan", env);
}
```

`AuthKeyring` 析构/`Clear()` 会把 16 字节密钥用 volatile 写清零。这挡不住
core dump / swap / 虚拟机快照——真正的缓解是 `mlock` 与 KMS。`mlock` 的**原语**
其实已经有了（`pal/rt.h` 的 `LockMemory` / `LockMemoryRange`），缺的是
`AuthKeyring` 不去调用它（§9 第 5 条）。

## 3. fail-closed：声明了认证就不许降级

### 3.1 语义

`ChannelOptions::auth != kNone` 时，读路径的**唯一**验收函数是
`Subscriber::VerifyFrame`（`Read` 与 `Borrow` 共用），它拒绝三类帧：

| 情况 | 计数 | 说明 |
|---|---|---|
| e2e 头声明的载荷 > `payload_bytes`，或"帧 + tag"放不进槽位 | `rejected_bad_length` | 对端按另一套布局在写，或长度字段被改过 |
| `Authenticator::Verify` 失败 | `rejected_bad_tag` | 伪造 / 篡改 / **密钥不一致** / **无标签帧** |

拒绝之后：

- `Read` 返回 `dp::ReadStatus::kTorn`（"这一帧不可用"，**不是** `kEmpty`——
  重试同一个 `kEmpty` 是正常语义，而认证失败重试没有意义）；
- `auth_rejections()` 加一，`auth_stats().accepted` 不变；
- **载荷一个字节都不会写进调用方的 `out`**（测试用 0xAA 哨兵逐字节钉住）。

### 3.2 为什么"无标签帧"和"伪造帧"共用一个计数

认证帧的长度由 e2e 头的 `length` 字段给出，tag 紧跟在 `12 + length` 之后。
一帧"没有标签"和一帧"标签字段是垃圾"在**长度上完全不可区分**——槽位里那 4/8 个
字节本来就存在，只是内容不是合法标签。区分它们需要额外的元数据（版本号、tag
存在位……），而**每一种可被伪造的元数据都是新的攻击面**：攻击者只要把"无标签"
标记改成"有标签"，多出来的判据就失效了。

所以本层只保留两个计数维度（长度 / 标签），语义上它们都等于"这帧不能交付"。
`AuthDiagnosis()` 会按计数形态给出最可能的解释（§3.3），而不是假装能精确分类。

### 3.3 诊断文案（`keel::AuthDiagnosis`）

```
auth=mac64 accepted=0 rejected=5（bad_tag=5 bad_length=0）：**全部帧验签失败**。
段布局已经对上（否则 Open 阶段就会失败），所以最可能是两端密钥不一致（换钥没
同刻完成 / 供应流程给错钥），其次是有人在同一段里注入伪造帧或发的是无标签帧。
先核对 AuthKeyring 的注入来源（docs/46 §2），再查这条通道的写入者
```

三条判据：`accepted==0 && bad_tag>0` → 密钥/伪造；`accepted==0 && bad_length>0`
→ 对端布局不同；`accepted>0 && rejected()>0` → 正常帧与坏帧并存，按安全事件处理
（计数 + DTC + Supervisor，[38](38-e2e-auth.md) §7.3 第 2 条）。

### 3.4 写端也不会"发半截帧"

`Publisher::Publish` 在认证通道上先 `e2e::Seal` 再 `Authenticator::Seal`，两者
任一失败就**不发布**（`auth_seal_failures()` 计数）。`Seal` 只会在形状不自洽或
对象无效时失败——装配期就该是 0；非 0 说明有人在数据通路上改坏了帧头。

### 3.5 零拷贝写（`LoanSlot`）在认证通道上被拒绝

标签必须覆盖**最终字节**，而 `Publisher::Loan` 在 `Commit` 时没有"写了多少载荷"
的信息（它发布整个槽位）。`LoanSlotEx` 因此返回
`dp::LoanStatus::kInvalidArgument`，而不是签一个覆盖末尾垃圾的标签。读侧
`Borrow` 仍可零拷贝（原地验签后交出载荷指针）。

## 4. 单向开启 = 全丢，但会在第一帧之前被点名

### 4.1 检测手段：认证模式参与段布局

环槽位大小 = `payload_bytes + AuthFrameOverhead(auth)`：

| auth | 槽位 | 段字节数（相对 none） |
|---|---|---|
| none | `payload_bytes` | 不变 |
| mac32 | `payload_bytes + 16` | 每槽 +16 B |
| mac64 | `payload_bytes + 20` | 每槽 +20 B |

于是两端模式不同 ⇒ 算出的段字节数/`slot_size` 不同 ⇒
`Subscriber::Open` / `Publisher::Create` 在**段头校验**处失败。失败时不是只报
"布局不符"，而是从段头的 `slot_size` **反推对端模式**（`detail::InferPeerAuth`：
差值只能是 0/16/20）并写进诊断：

```
通道 "scan" 的段布局与部署图不符：本端 auth=mac64（payload_bytes=256 + 认证开销
20 = 槽位 276 B、depth=8、max_subscribers=2），段头记录：槽位 256 B、槽位数 8、
读者上限 2（推断**对端 auth=none**）。认证模式参与段布局，两端必须同刻切到同一
模式：单向开启时本端在 Open/Create 阶段就失败，而不是让每一帧在 Verify 处静默
丢弃（docs/46 §4）
```

三个方向都覆盖（`OneWayEnableDiagnosis`）：

1. 写端 `none`、读端 `mac64`：段比本端期望的**小** → `ShmSegment::Open(bytes)`
   失败 → 用最小可映射尺寸**探测**真实布局（只在失败路径上跑一次）→ 报
   "对端 auth=none"；
2. 写端 `mac64`、读端 `none`：段比本端期望的**大** → Open 成功但段头
   `slot_size` 不符 → 报"对端 auth=mac64"；
3. 同名段已存在时用另一种模式 `Create`（崩溃接管路径）→ 同一句话。

### 4.2 为什么不做"自动协商/自动探测"

自动探测意味着**允许降级**：攻击者只要让 Hello 看起来像旧版本，就能把一条
`mac64` 通道谈成 `none`。这与 §3 的 fail-closed 直接冲突。因此模式是**部署期
决策**，两端同刻切换。灰度窗口内该通道全丢，这是刻意选择——比"悄悄不认证"好。

### 4.3 密钥不一致：布局对得上，只能靠计数发现

两端同模式、不同密钥时，段布局完全一致，Open **成功**。这类故障只能靠运行期
计数发现：`accepted=0` 且 `rejected_bad_tag` 持续增长 → `AuthDiagnosis` 直接
指向"密钥不一致"。这不是"静默超时"：`Read` 返回 `kTorn` 而不是 `kEmpty`，且
计数可见（`auth_stats()` 是原子快照，监控线程可读）。

## 5. 与 E2E CRC 的关系：开了认证就不再算 CRC（决策）

**决策：认证通道的接收路径不跑 `e2e::Checker`，也不重算 CRC-32C。发送路径仍然写
CRC。**

理由：

1. **没有检出收益**。tag 覆盖整帧——`crc` 字段本身、`seq`、`data_id`、`length`、
   载荷。对"没有密钥的攻击者"，MAC 已经覆盖了 CRC 能覆盖的每一个字节，并且
   额外覆盖了 CRC **不能**覆盖的"蓄意构造"；对"随机位翻转"，MAC 一样会失败。
   CRC 能检出而 MAC 检不出的情况不存在（CRC 的漏检率 2^-32 远差于 MAC 的
   2^-64/2^-32，且 MAC 失败即丢弃）。
2. **省一次全帧扫描**。1 KB 帧的 CRC 约 98 ns，是 SipHash（约 371 ns）的 1/4；
   64 KB 时约 2.8 µs vs 23.5 µs。接收侧不做，等于每帧省下 1/4 的哈希开销。
   发送侧保留 CRC：帧因此**仍然是一帧合法的 e2e 帧**，抓包/录制/离线工具
   （以及未来"先 CRC 预筛再 MAC"）都能用；这笔开销是 1/4，不是 2×。
3. **分层清晰**。CRC 层（`e2e.h`）与 MAC 层（`e2e_auth.h`）是**串联**关系而不是
   冗余关系：`kNone` 通道只有 CRC（现状不变，`fault_matrix` 的既有基线不动）；
   认证通道只有 MAC；**没有任何通道同时跑两套**。

证据（`CrcNotRecheckedWhenMacCoversIt`）：构造一帧"载荷被改 1 位、CRC 已失效、
但用真钥重算了 MAC"的帧：

- 旧防线 `e2e::Checker` 报 `kBadCrc`（拒绝）；
- 认证通道接受并交付（`kTorn` 为 0 次拒绝）。

这条用例刻意让"CRC 坏了但 MAC 合法"的帧被接受——因为 MAC 合法就意味着**持钥方
原样发出了这些字节**，CRC 值只是它携带的一个字段。若要同时校验 CRC，等价于
要求"持钥方自己算错 CRC"也必须被拒——那不是安全属性，是自检属性。

> 代价与边界：如果将来需要"给不带密钥的旁路观察者（录包工具）保留纯 e2e 校验"，
> 它需要自己剥掉 tag（`frame_len - TagSize`）并跳过 `length` 自洽检查里的
> "多余尾部"。当前**不提供**这种降级视图（会重新打开 F04 的旁路）。

## 6. 性能：开/关实测与"什么帧大小以下可以开"

### 6.1 实测（x86-64，单核、热缓存、同进程 Publish+Read 往返）

`channel_auth_test` 的 `PerformanceOverhead`（每档 3 次试验取最小；**共享**测试机，
同一二进制两次运行分别落在 loadavg ≈ 10 / ≈ 4 时，所以同时给出两次的数字——
每字节成本 0.75–0.85 ns/B 是稳定量，绝对固定开销随负载浮动）：

| 载荷 | `auth: none` | `auth: mac64` | 差值 | 倍数 |
|---|---|---|---|---|
| 1 KB | 65.9 ns/帧 | 922.0 ns/帧 | **+856.1 ns** | 14.0× |
| 64 KB（65535 B） | 2523.3 ns/帧 | 51650.3 ns/帧 | **+49.1 µs** | 20.5× |

（负载更高的一次：1 KB `+998.5 ns`、64 KB `+55.9 µs`，即 0.85 ns/B。）

差值的构成（1 KB）：Seal ≈ 371 ns + Verify ≈ 371 ns（[38](38-e2e-auth.md) §6），
加上发送侧 CRC ≈ 98 ns 与读侧多一次 `slot_bytes` memcpy ≈ 150 ns。

拟合：**认证开销 ≈ 90 ns/帧 + 0.748 ns/B**（≈1.34 GB/s 的端到端每字节成本；
SipHash 本体约 2.8 GB/s，差值来自两次哈希 + 两次额外拷贝 + CRC）。

### 6.2 判据

单核占用 = `delta(L) × R`（R = 帧率）。给定"允许 1% 单核"的预算：

```
delta(L) = a + b·L <= 0.01 s / R      ⇒      L <= (0.01e9/R - a) / b
```

代入实测 `a=90 ns, b=0.748 ns/B`：

| 帧率 | 1% 单核预算 | 可开认证的最大载荷 |
|---|---|---|
| 100 Hz | 100 µs/帧 | ≤ 64 KB（受 16 位长度封顶） |
| 1 kHz | 10 µs/帧 | ≤ 13.2 KB |
| 10 kHz | 1 µs/帧 | **≤ 1216 B** |

**结论（工程判据）**：

- **≤ 1.2 KB、≤ 10 kHz**：可以开（≈1% 单核）；
- **≤ 13 KB、≤ 1 kHz**：可以开；
- **≥ 64 KB**：只在 ≤100 Hz 或"这条通道的完整性比 CPU 重要"时可以开——单帧
  49–56 µs 对 1 kHz（1 ms 周期）就是 5–6% 单核；
- **超过 64 KB**：认证帧的 `length` 只有 16 位，**建不出来**
  （`E_AUTH_PAYLOAD_TOO_LARGE`）。这不是性能问题，是格式约束；
- `mac32` 与 `mac64` **同价**（截断是免费的），"省 4 B"只省带宽，不省 CPU。

> 判据的前提：热缓存、单核、无并发、每帧都 Seal+Verify。冷数据、跨 NUMA、
> 与 ring 的 slot CRC 同时开启（[45-ring-integrity.md](45-ring-integrity.md)）时
> 要另测；本表是**下界**量级的参考，不是 SLA。

## 7. 默认开还是关：默认关，按通道显式开

**默认 `auth = kNone`**（`ChannelSpec::auth` 与 `ChannelOptions::auth` 的默认值都是
`none`）。理由：

1. **不改既有基线**。`fault_matrix` 的 F02/F04 断言依赖"未认证时静默接受"的现状；
   认证一旦默认开启，既有部署图会在一夜之间全丢（§4），而它们并没有密钥。
   显式开启才能让"开了认证"这件事在代码/图里可审计。
2. **没有密钥就等于没有保护**。默认开启会把"没配密钥"变成启动失败——对既有
   部署是重大破坏性变更；对安全姿态也没有收益（缺钥时只能拒绝启动，不能降级）。
3. **成本要按通道算**。§6 的判据说明大帧/高帧率通道开认证是真实的 CPU 预算项，
   不该由库替部署方决定。
4. **降级风险**。默认开启 + 灰度回退 = 攻击者获得了"让运维关掉认证"的社会工程
   杠杆；显式开启 + 两端同刻切换（§4.2）更可控。

**但**：一旦某条通道跨出"单机调试"边界（跨进程的 ECU 边界、网关外网侧），
**应当显式开 `mac64`**。建议的落地节奏：

1. 新图：所有跨进程/跨设备通道 `auth: mac64`，密钥走 0600 文件或 KMS；
2. 既有图：排期按通道开启，先小载荷（≤1 KB）高价值通道（控制指令、状态），
   后大载荷（点云/图像）；
3. `mac32` 只在链路线宽硬受限时用，并且接受 `W_AUTH_MAC32_WEAK` 与无 key id 的
   运维代价；
4. 灰度窗口 = 两端同刻切换，**不要**留"先发 none 再升级"的窗口（[38](38-e2e-auth.md) §7.3）。

## 8. 测试证据

### 8.1 `tests/channel_auth_test.cc`（12 个用例）

| 用例 | 覆盖 | 关键断言 |
|---|---|---|
| `Mac64RoundTrip` | 正常往返：Seal/Verify、9 种载荷长度、`Borrow` 原地验签 | 载荷逐字节一致、`out_bytes == len`、多余字节不被写、`accepted` 精确计数；认证通道 `LoanSlot` = `kInvalidArgument` |
| `Mac32RoundTrip` | 同一路径、4 B 标签 | 槽位比 mac64 少 4 B；同图换模式 → Open 失败并点出 `mac32` |
| `ForgedFrameWithValidCrc` | **F04**：DataID 正确 + CRC 合法 + 无密钥 | 旧防线 `Checker=kOk`（被接受）→ 认证通道 `kTorn` + `bad_tag+1` + 载荷一个字节都没交付；剪贴真钥标签同样被拒；随后真实帧照常交付 |
| `UntaggedFrameRejected` | 无标签的合法 e2e 帧进认证通道 | `kTorn` + `bad_tag+1` + 全 0xAA 哨兵未变（fail-closed，不回退 `kNone`）；同通道真实帧仍通过 |
| `NoneIsByteIdentical` | `auth: none` 逐字节一致 | 两层开销都是 0；段 `slot_size == payload_bytes`；`out_bytes == payload_bytes`（整槽语义）；零拷贝 Loan 仍可用；`kNone` + 密钥 → 拒绝建 |
| `WrongKeyAllDropped` | 两端密钥不同 | 5 帧全 `kTorn`、`accepted==0`、`bad_tag==5`、诊断含"密钥不一致"；换回写端钥后立刻恢复 |
| `OneWayEnableDiagnosis` | 单向开启（三个方向）+ 密钥不同不是布局问题 | 写端 none/读端 mac64 → Open 失败且"推断对端 auth=none"；反向 → "推断对端 auth=mac64"；接管路径同样；密钥不同时 Open 成功（边界写清） |
| `AuthConfigRejects` | 装配期 fail-closed | 密钥 0/1/15 B、nullptr、>65535 载荷、`kNone`+密钥 全部拒绝；17 B 截断接受；`ParseAuthKeyHex` 边界；`AuthKeyring` 的 Set/Find/Describe/Clear 且诊断不含密钥本体 |
| `DeploymentValidation` | 部署层校验 + 预算 | `E_AUTH_MODE_INVALID`、`E_AUTH_PAYLOAD_TOO_LARGE`（70000 B）、`W_AUTH_MAC32_WEAK`；同样 70000 B 的 `none` 通道不报错；内存池按 `payload+20` 核算（少 1 B 就 `E_POOL_TOO_SMALL`，按旧口径给预算也不够） |
| `ContextInjection` | `AuthKeyring` → `Context::Build` | 无密钥 → `E_CONTEXT_AUTH_KEY_MISSING`（含通道名）；有密钥 → 组件视图 Publish/Read 走认证路径；`ChannelOptionsFrom` 带下 auth 与密钥 |
| `CrcNotRecheckedWhenMacCoversIt` | 与 E2E CRC 的关系（§5 的决策） | "CRC 坏 + MAC 合法"的帧：旧 `Checker=kBadCrc`，认证通道接受且 0 拒绝 |
| `PerformanceOverhead` | 1 KB / 64 KB 开/关对比 + 判据 | 打印实测与拟合（§6）；只做灾难性回归守卫（64 KB 必然比 1 KB 贵、1 KB < 100 µs、64 KB < 5 ms） |

### 8.2 实际输出（节选）

```text
keel channel_auth_test
Mac64RoundTrip
Mac32RoundTrip
ForgedFrameWithValidCrc
    forged_len=20 rejected=2 accepted=2
UntaggedFrameRejected
    auth=mac64 accepted=0 rejected=1（bad_tag=1 bad_length=0）：**全部帧验签失败**。段布局
    已经对上（否则 Open 阶段就会失败），所以最可能是两端密钥不一致……
NoneIsByteIdentical
WrongKeyAllDropped
    auth=mac64 accepted=0 rejected=5（bad_tag=5 bad_length=0）：**全部帧验签失败**……
OneWayEnableDiagnosis
    (a) ……（推断**对端 auth=none**）……
    (b) ……（推断**对端 auth=mac64**）……
    (c) ……（推断**对端 auth=none**）……
AuthConfigRejects
DeploymentValidation
    ERROR E_AUTH_MODE_INVALID: 通道 "bad_mode" 的 auth=9 ……
    ERROR E_AUTH_PAYLOAD_TOO_LARGE: 通道 "big" …… 实际 70000 ……
    WARNING W_AUTH_MAC32_WEAK: 通道 "big" ……
ContextInjection
CrcNotRecheckedWhenMacCoversIt
PerformanceOverhead
      1024 B: none      65.9 ns/frame   mac64     922.0 ns/frame   (+856.1 ns, 14.0x)
     65535 B: none    2523.3 ns/frame   mac64   51650.3 ns/frame   (+49127.0 ns, 20.5x)
    模型：auth 每帧 ≈ 90 ns + 0.748 ns/B（1.34 GB/s 的每字节成本）
    判据：R=   100 Hz、预算 1% 单核（100000 ns/帧）→ 载荷 <= 65535 B
    判据：R=  1000 Hz、预算 1% 单核（10000 ns/帧）→ 载荷 <= 13244 B
    判据：R= 10000 Hz、预算 1% 单核（1000 ns/帧）→ 载荷 <= 1216 B
channel_auth_test: all cases passed
```

### 8.3 其他证据

- **整树 `-Wall -Wextra -Werror` 零警告**；`clang-format --dry-run --Werror
  --style=file` 对改动文件 0 差异。
- **`e2e_test` / `e2e_auth_test` 一行未改**：认证接线没有触碰 `e2e.h` /
  `e2e_auth.h` 的 API、线格式、黄金向量。
- **既有基线未动**：`auth` 默认 `none`，`channel_test` / `fault_matrix` 的
  F02/F04 断言不受影响（`NoneIsByteIdentical` 把"逐字节一致"钉住）。

## 9. 还缺什么（按影响排序）

1. **key id 与轮换**。`AuthKeyring::Set` / `SetPrevious` 各自 `mlock`，失败则注钥失败并清零。
   双钥窗口、可选 key id 与 boot epoch 已在通道层。默认 `auth: none` 的线格式不变。
2. **重启后的重放窗口**（[38](38-e2e-auth.md) §9 第 3 条）。通道层没有 `Checker`，
   认证不提供新鲜性；重放一帧真实的旧帧仍会被接受。需要持久化序号或把 boot
   epoch 纳入 MAC。
3. **配置面已闭环（2026-12-16 晚更新）**：**YAML 与行式 DSL 现在都支持** `auth`
   （以及 `integrity`）——YAML 的键白名单里一直有它们，`include/keel/config.h` 的
   行式 DSL 也在 2026-12-16 补上了同名键（取值映射都走 `deploy::ParseAuthMode` /
   `ParseIntegrity`，写错带行号报错、不降级）。`keel-cli doctor` / `graph` 按**后缀**
   选解析器（`.yaml`/`.yml` → `yaml.h`，其余 → `config.h`），于是它们终于看得见这
   两个开关：`doctor` 把"声明了 auth"列成 ⚠️（提示"密钥需要装配层注入"，**不是**
   错误，退出码仍由配置合法性决定），`graph` 把 `auth=` / `integrity=` 画在通道
   节点上。见 [23 §5.2.1](23-yaml.md)、[23 §9.1](23-yaml.md) 与
   [`tools/keel_cli.md`](../tools/keel_cli.md) §4.1。
   另一条边界照旧：**两套格式都只声明模式，密钥永远不进部署图**——`auth: mac64` 的
   图在没有注入密钥时会在 `Context::Build` 直接失败（`E_CONTEXT_AUTH_KEY_MISSING`），
   不会降级成 `auth=none`。**而且 `keel-run`（`include/keel/runtime.h`）至今没有注入
   `auth_keys` 的入口**，所以声明了 auth 的图用 keel-run 一律起不来——这是装配侧的
   缺口，CLI 只能如实把这半句话说出来。
4. **`ports.h` / `gateway.h` 未接**：`ports.h` 建在 `channel.h` 之上，因此
   `ChannelOptions::auth` 已经能用（`Context` 装配时带下去）；`gateway.h` 的通道
   由应用自己建 `ChannelOptions`，同样已经能用，但没有专门的 CDR + 认证组合用例。
5. **密钥保管工具链**（[38](38-e2e-auth.md) §9 第 6 条）：没有 `keel-cli` 子命令、
   没有 provisioning 流程。`keel-run --auth-key-file` 把钥注入 `AuthKeyring`。
   当前钥和上一把钥各自锁页；`mlock` 失败则注钥失败。`Clear()` 对两把钥做 volatile 清零。
6. **`AuthKeyring` 的存放位置**：16 字节在 `std::map` 里，析构时 volatile 清零；
   但复制 `AuthKeyring` 会产生第二份副本（拷贝构造是 default）。产线应只保留一份
   （放在进程级单例/依赖注入容器里）。
7. **侧信道与跨架构**：标签比较是常数时间、SipHash 无查表，但没有 dudect；
   只在 x86 上测过（SipHash 与端序无关，仍需在 Jetson/RK3588 上跑一遍
   `channel_auth_test`）。
8. **性能只测了热缓存/单核**：冷数据、跨 NUMA、与 ring 的 slot CRC 同时开启
   （[45](45-ring-integrity.md)）的 p99 没有测。

## 10. 一句话总结

`e2e_auth.h` 现在真的在数据通路上：写端签名、读端验签、无标签/伪造/密钥错误一律
丢弃并计数，单向开启在 Open 阶段就被点名，密钥不进部署图、缺钥拒绝启动。
代价是每帧 ≈90 ns + 0.75 ns/B（10 kHz 下 1 KB 约 1% 单核），所以**默认关、
按通道显式开 mac64**。F04 在产品路径上封住了（`ForgedFrameWithValidCrc`），
但 key id/轮换与重启后的重放窗口仍是待办。
