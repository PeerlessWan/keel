# 62 · E2E 帧认证：给 CRC 补上"这帧是谁发的"

> 平台：Linux（x86-64，Xeon w7-2495X @2.5 GHz，16 核）；aarch64 未跑。
> 验证状态：**已接入 ctest 并通过**。最后同步：2026-12-16。
> 证据：`e2e_auth_test` 12/12（Release + ASan/UBSan 各一遍，含在整树 ctest 里）；
> `e2e_test` 24/24 未改一行；F04 的伪造帧从"被接受"变为"被拒绝"，对照实验见 §8.2。
> 边界：本文只补**认证**（完整性 + 来源）。机密性（加密）、密钥轮换、重启后的
> 重放窗口、产品数据面接线都**不在**这次交付里，逐条列在 §9。

## 1. 结论摘要

`include/keel/e2e_auth.h` 新增 `AuthMode::{kNone, kMac32, kMac64}` 与
`Authenticator`：在**原样的一帧 e2e 帧**之后追加 4/8 字节标签，标签是
**SipHash-2-4 作用在整帧上**的结果，密钥 16 字节、由装配层注入、不进帧。

```text
+----------------------------+----------------+----------------------------+
| e2e 帧（e2e.h，12+len 字节）| tag（4 或 8 B） |  tag = SipHash-2-4(k, 整帧) |
| crc|seq|data_id|len|payload |  小端           |  kMac32 取低 32 位          |
+----------------------------+----------------+----------------------------+
```

| 能力 | 状态 | 证据 |
|---|---|---|
| 正常往返（Seal → Verify） | 已实现 | `RoundTrip`：13 种载荷长度 × 2 模式 + 65535 上限 |
| 篡改任何一位（header/payload/tag） | 全检出 | `BitFlipSweep`：穷举 640/672 位 + 1 万次单比特 + 1 万次双比特，0 接受 |
| 改 seq 并重算 CRC（重放防护） | 拒绝 | `SeqTamperAndReplay`：旧防线 `kOk`、认证层拒绝 |
| 错误密钥 / 空密钥 / 短密钥 | 拒绝 | `WrongKey`（128 个单比特邻域密钥）、`CreateRejectsBadKeys` |
| **F04：知道 DataID + 重算 CRC 的伪造帧** | **拒绝** | `ForgedFrameWithValidCrc`：旧防线 `kOk`，认证层拒绝（§8.2） |
| 剪贴标签（一次已知明文的全部收益） | 拒绝 | 1000 次跨帧拼接，0 通过 |
| `kNone` 与 e2e.h 逐字节相同 | 是 | `NoneModeByteIdentical`：3 条黄金向量 + 8 种长度 + 尾部 16 B 未动 |
| 1 KB / 64 KB 吞吐 | 已测 | §6：2.1–2.8 GB/s（Seal 与 Verify 同价，随同机负载浮动） |
| 无第三方依赖 / 无分配 / 无查表 | 是 | 单头文件 ≈60 行 SipHash，纯 64 位算术 |
| 常数时间标签比较 | 是 | `ConstantTimeEqual`（volatile 累加，4 B 标签也不给逐字节预言机） |

三条最重要的决定：

1. **算法选 SipHash-2-4，不选任何"CRC + 密钥"的土办法。** CRC 对 GF(2) 是仿射
   的，一组已知明文就能把密钥从式子里消掉（§2.2 有可复现的数字）。线性函数 +
   固定秘密 ≠ MAC。
2. **标签覆盖整帧，包括 `seq` 和 `crc` 字段自身。** 于是攻击者不能把旧帧"翻新"
   成新序号；但认证**不提供新鲜性**——整帧重放仍由 `e2e::Checker` 的序号状态机
   负责（§5）。两条防线必须串联，顺序是"先认证、后 Checker"。
3. **密钥不进帧、不进日志、库不读文件/环境变量。** `Create` 只接受 16 字节；放哪
   是装配层的策略（§4 给了威胁模型与五种存法的取舍）。`kNone` + 传密钥 = 创建
   失败：静默丢掉密钥等于让调用方"以为在保护"，必须装配期就炸。

## 2. 问题：CRC 防不了"故意"

### 2.1 F04 的实测口径

[52-fault-matrix.md](52-fault-matrix.md) 的 F04 行写的是：

> 伪装源（改 DataID）… **部分**：知道 DataID 且重算 CRC 的伪造会被接受（E2E 无认证）

这不是实现 bug，是**CRC 的能力边界**：CRC 的输入不含秘密，任何人只要知道线格式
就能算出正确值。本文的 `ForgedFrameWithValidCrc` 把这句话变成了一条断言——先用
`e2e::Seal` 造一帧 DataID 正确、CRC 完全合法、seq 是"下一个"的帧，`Checker` 返回
`kOk` 并交出载荷（§8.2 的实际输出）。也就是说，**在只有 e2e.h 的世界里，攻击者
和合法发送方在接收端无法区分**。

### 2.2 为什么"再算一次 CRC + 密钥异或"必然失败

CRC 不是"随机函数"，它是 GF(2) 上的**仿射映射**。对固定长度 L，存在只依赖 L 的
常数 c，使

```text
crc(x ⊕ d) = crc(x) ⊕ crc(d) ⊕ c
```

实测（`crc(a⊕b) == crc(a)⊕crc(b)⊕crc(0)` 在 4 字节上逐位成立）：
`170BCF77 == 170BCF77`。于是任何"crc(x) ⊕ K"形式的"认证"只要观察到**一组**
合法 (x0, t0)：

```text
t0 = crc(x0) ⊕ K
t1 = t0 ⊕ crc(x0) ⊕ crc(x1) = crc(x1) ⊕ K      ← 对任何同长度 x1 都成立
```

`K` 在式子里被消掉了。真实数字（`build/e2e-auth-ref/keyed_crc_demo.py`，
K = 0xDEADBEEF，两个 16 字节帧体）：

```text
crc(body0)        = 42D85C55
published tag t0  = 9C75E2BA      ← 总线上抓到的一帧
crc(body1)        = 64032820
forged tag t1     = BAAE96CF
real keyed crc    = BAAE96CF      ← 相等：伪造成功，且不需要密钥
```

把密钥藏进 **CRC 初值**（`crc(x, init=I)`）同样不行——仿射性对初值也成立，
一组已知明文照样反解出 `I` 的等价掩码（同一脚本：`t0=13F6073E / forged=352D734B /
real=352D734B`）。同理，"把多项式换成秘密的"也只是给线性函数换了一组系数，
差分已知即可解出。

**结论**：要抗**蓄意**构造，必须用**伪随机函数**（PRF）——输出与输入之间没有
可分解的线性结构；密钥不是"异或上去的常数"，而是参与每一轮的状态。

### 2.3 那 CRC 还留着干什么

不是替代，是分层：

* MAC 管"蓄意"：没有密钥就造不出被接受的帧。
* CRC 管"随机 + 链路"：位翻转、总线噪声、截断/长度不自洽，仍然是 CRC 和
  `Checker` 最便宜的第一道信号（64 B 帧 7 ns vs 认证 39 ns，见 §6），而且
  `kBadCrc` / `kBadDataId` 这些**可诊断的判定**是现有产品行为与 DTC 联动的一部分。
* `kNone` 模式让不能加标签的链路（旧设备、极紧的带宽/时延预算）保持今天的语义，
  并且**逐字节兼容**（§7）。

## 3. 算法选择

### 3.1 候选对比

| 候选 | 密钥 | 是否需要 nonce / 一次性 | 软件成本（量级） | 代码量 | 结论 |
|---|---|---|---|---|---|
| **SipHash-2-4** | 128 bit | **不需要** | ~1 cycles/byte（实测 0.36 ns/B） | ≈60 行、无表 | **选它** |
| Poly1305 | 256 bit（r,s） | **必须每消息唯一**，复用即密钥恢复 | ~2 cycles/byte + 每帧密钥派生 | 130 位运算（5×26 位）+ ChaCha/AES | 不选 |
| BLAKE2s keyed | 256 bit | 不需要 | ~3–4 cycles/byte | ≈200 行 + 常量表 + 密钥调度 | 不选 |
| AES-CMAC | 128 bit | 不需要 | 无 AES-NI 时 15+ cycles/byte；查表版有 cache 侧信道 | 大（S-box / 密钥扩展） | 不选 |
| HMAC-SHA256 | 任意 | 不需要 | 短消息 10+ cycles/byte（两次 hash + padding） | 大 | 不选 |
| "keyed CRC" | 32 bit | 不需要 | ~0.04 cycles/byte | 10 行 | **不安全**（§2.2） |

### 3.2 为什么是 SipHash-2-4

1. **设计目标正好对上。** SipHash 是 Aumasson & Bernstein 为"短消息 + 攻击者可
   自选输入 + 静态密钥"设计的 PRF（原始动机是哈希表 DoS）。我们的场景是 12 B–64 KB
   的帧、每通道一个静态密钥、攻击者能选任意输入——完全重合。
2. **不需要 nonce，所以密钥可以常驻。** Poly1305 是**一次性** MAC：同一 (k, r)
   用两次就能恢复认证密钥；要在静态密钥下安全使用，就得每帧用 ChaCha20 派生一次
   一次性密钥，等于再引入一套流密码 + 计数器 + 密钥管理。对一个"只想要几十行
   密码学"的 E2E 层来说，这是不可接受的面。
3. **无查表。** 纯 64 位加/循环移位/异或，数据无关的控制流；没有 AES 查表版那种
   cache-timing 泄漏面（Osvik–Shamir–Tromer 那一类攻击）。
4. **代码小到可以逐行审计。** 一个自包含头文件，无第三方依赖、无分配、不依赖 PAL，
   连 `-msse4.2` 之类的编译选项都不需要。
5. **有对抗性分析历史与大规模部署。** 参考实现 `veorq/SipHash`；Linux 内核
   （`siphash.h`）、Redis、Rust std、Perl、Ruby 等都长期使用。已知的差分/线性
   攻击针对的是**缩减轮数**版本；2-4（每块 2 轮压缩 + 4 轮终结）仍是安全配置。
   我们刻意不用更快的 1-3：那档是为"抗 DoS、不需要 64 位安全"的场景准备的。
6. **性能是"能接受"而不是"免费"**：1 KB 帧 ≈380 ns，64 B 帧 ≈39 ns（§6）。对
   100 Hz–10 kHz 的控制环完全够用；64 KB 大帧走 ≈2.5 GB/s（2.1–2.8）的上限，
   是真实的预算项。

不选的理由再压缩一句：**Poly1305 要 nonce、BLAKE2s 太重、AES 没有硬件加速、
HMAC 对短消息太贵、keyed CRC 不成立。** SipHash-2-4 是唯一同时满足"短、快、
无 nonce、无表、可审计"的。

### 3.3 Mac32 只作为兼容档，不是默认

标签长度决定伪造概率：理想 PRF 下每次尝试 2^-t。

| 标签 | 每次伪造概率 | 1e3 帧/s 的期望时间 | 1e5 帧/s | 1e6 帧/s |
|---|---|---|---|---|
| Mac32 | 2^-32 ≈ 2.3e-10 | ≈ 49.7 天 | ≈ 11.9 小时 | ≈ 71.6 分钟 |
| Mac64 | 2^-64 ≈ 5.4e-20 | 天文数字 | 天文数字 | 天文数字 |

所以：**默认 Mac64**。Mac32 只在标签预算硬性只有 4 B（例如 CAN FD 的 64 B 帧里
不想再多 4 B）且帧率低的链路上用，并且部署期应当把它标记成"降级安全档"上报
（§9 第 5 条：目前还没有这个告警）。

## 4. 线格式与算法契约（跨实现）

跨实现互操作是硬要求（网关外网侧 / 多厂商 ECU），所以把契约写成可以照抄的形式：

```text
输入：
  key[16]       装配层注入的密钥
  frame[0..N)   e2e 帧，N = 12 + len，由 e2e.h 的 e2e::Seal 产生
  tag           4（kMac32）或 8（kMac64）字节

密钥加载（小端，与 SipHash 参考实现一致）：
  k0 = Le64(key[0..8))
  k1 = Le64(key[8..16))

标签：
  h = SipHash-2-4(k0, k1, frame, N)
  kMac64: tag = h                 （8 B 小端）
  kMac32: tag = h & 0xFFFFFFFF    （**低** 32 位，4 B 小端）

线上：frame || tag
```

几个刻意的选择：

* **覆盖整帧，包括 `crc` 字段自身。** 多覆盖 4 字节的成本可以忽略，换来的是
  "连 CRC 都不许动"——否则攻击者可以制造"CRC 合法但标签区域被改写"的组合，
  给下游留下解释空间。`seq`、`data_id`、`length` 自然也在内：改任何一个都会让
  标签失效，而 `length` 同时受 `frame_len` 自洽检查约束，不存在"改小长度把尾部
  藏起来"的旁路。
* **不加 domain 字节。** 模式是**通道级配置**，攻击者无法改；跨模式混淆也被
  长度框死（kMac64 的帧比 kMac32 多 4 字节，`Verify` 的 `frame_len` 对不上就直接
  拒绝）。少一个字节的约定，另一个语言的实现就少一处出错的地方。
* **`Seal` 没有容量参数。** 签名是任务书定的 `bool Seal(void*, size_t)`，
  所以**调用方必须保证** `frame` 之后还有 `TagSize()` 字节可写。这是本 API 唯一
  的"文档契约"，`e2e_auth_test` 在 ASan 下专门踩过这条（§8.3）。
* **失败一律 `false`，且不写半截。** `Seal` 的形状检查不过就一个字节都不写；
  `Verify` 不告诉你失败原因（CRC 错？标签错？长度错？），避免给攻击者一个
  预言机。

形状检查（两种模式相同，`kNone` 也做）：

```text
frame_len >= 12                      // 至少有头
Le16(frame + 10) == frame_len - 12   // length 字段与帧长严格自洽
```

`Verify` 的 `frame_len` 是**收到的总长**（含标签），因此 `body = frame_len - tag`
必须满足上面两条；多一个尾随字节会落到 `length` 不自洽而被拒绝。

`Authenticator` 在 `Create` 之后是**只读**的：`Seal`/`Verify` 都是 `const`，只写
调用方给的缓冲区，不碰内部状态，因此一个实例可以跨线程共享（每帧的 MAC 计算没有
共享状态）。密钥的**生命周期**仍归装配层：实例析构时尽力清零，拷贝会复制密钥
（不要把实例随手塞进日志/序列化路径）。

## 5. 重放：认证只保证"谁发的"，新鲜性仍归 Checker

标签覆盖 `seq`，所以：

* 攻击者改 `seq`（并把 CRC 重算成合法）→ **Verify 失败**（`SeqTamperAndReplay`
  实测：`Checker=kOk`，`Auth=拒绝`）；
* 但一个**完整且真实**的旧帧通过 `Verify` 是**正确行为**——它确实是持钥方发的。
  认证回答不了"这帧是不是新的"。

新鲜性仍然由 [e2e.h](../include/keel/e2e.h) 的 `Checker` 负责，两者的顺序不能反：

```cpp
// 生产接线的标准姿势（测试 AuthCheckerPipeline 覆盖 100 帧正常流 + 伪造 + 重放）
const size_t n = /* 收到的总长 = 12 + len + tag */;
if (!auth.Verify(wire, n)) {
    ++security_drops;          // 无密钥者的帧：连序号状态机都不许碰
    return;
}
const uint8_t* payload = nullptr;
size_t len = 0;
const Verdict v = checker.Verify(wire, n - auth.TagSize(), &payload, &len);
if (v != Verdict::kOk && v != Verdict::kLost) {
    /* kDuplicate / kReordered / kBadCrc / kBadDataId / kTruncated */
}
```

**为什么先认证**：`Checker` 的 `expected_seq` 只在接受新帧时推进；如果先跑
`Checker`，一个伪造帧就能把接收端拖到任意序号，后续真实帧全部变成 `kLost`。
`AuthCheckerPipeline` 断言了伪造帧之后 `expected_seq()` 纹丝不动。

**为什么整体重放仍然会被发现**：`Checker` 对"刚接受过的上一帧"报 `kDuplicate`，
对倒退超过一帧报 `kReordered`，两种情况都不交出载荷。所以重放完整旧帧的结果是
"被拒 + 可计数"，不是"被当成新数据"。

**残留缺口**：`Checker` 在进程重启后从 `initial_seq` 重新开始，攻击者录一段旧帧
在重启后重放，会被当成按序新帧；另外它只接受严格向前的序号，对"容忍乱序的传输"
没有滑动窗口。这两条都是 §9 的待办，**本层不解决**。

## 6. 性能（x86 实测）

`e2e_auth_test` 的 `AuthThroughput`（单核、纯内存、缓冲区热、每 64 次操作读一次
时钟；绝对值随频率/负载变化。测试机当时还跑着别的 agent 的构建与测试，同一份
二进制多次运行落在 **2.1–2.8 GB/s**，下表取其中一次完整运行）：

| 模式 | 帧 | Seal | Verify |
|---|---|---|---|
| mac32 | 64 B | 2308.66 MB/s（34.7 ns/帧） | 2078.72 MB/s（38.5 ns/帧） |
| mac32 | 1 KB | 2737.25 MB/s（379.9 ns/帧） | 2725.81 MB/s（381.5 ns/帧） |
| mac32 | 64 KB | 2823.30 MB/s（23217.9 ns/帧） | 2765.36 MB/s（23704.4 ns/帧） |
| mac64 | 64 B | 2170.59 MB/s（38.7 ns/帧） | 2075.42 MB/s（40.5 ns/帧） |
| mac64 | 1 KB | 2814.10 MB/s（371.0 ns/帧） | 2842.87 MB/s（367.2 ns/帧） |
| mac64 | 64 KB | 2779.88 MB/s（23582.0 ns/帧） | 2813.40 MB/s（23301.0 ns/帧） |
| **CRC-32C（对照）** | 64 B | 8.93 GB/s（7.2 ns） | — |
| **CRC-32C（对照）** | 1 KB | 10.47 GB/s（97.8 ns） | — |
| **CRC-32C（对照）** | 64 KB | 23.07 GB/s（2840.7 ns） | — |

读法：

* **每字节成本**：64 KB 档 0.355 ns/B，即 **≈0.9–1.4 cycles/byte**（按 2.5–3.5 GHz
  折算），落在此前预期的 1–3 cycles/byte 的**快端**。
* **相对 CRC-32C**：同机同 buffer，1 KB 慢 **3.9×**，64 KB 慢 **8.2×**，64 B 慢
  **4.8–5.3×**。[32-cdr.md](32-cdr.md) / [19-test-matrix.md](19-test-matrix.md) 里的
  27 GB/s 是另一台机/另一时刻的 CRC 峰值；这里只把它当**同机比例**的分母。
* **固定开销**：64 B 帧 39 ns 里，SipHash 的 6 轮初始化/终结占了大部分——小帧
  没有"摊薄"空间。100 Hz 控制环：39 ns × 100 = 3.9 µs/s（**0.0004%** 单核）；
  10 kHz：0.039%。可以接受。
* **大帧是预算项**：64 KB 帧 23.5 µs/次，一侧 Seal + 一侧 Verify ≈ 47 µs/帧。
  单通道上限 ≈2.5 GB/s（负载高时 2.1，空载 2.8）。1 MB 载荷 ≈0.4 ms，是 CRC 的
  ~8 倍——[19-test-matrix.md](19-test-matrix.md) §6.4 的"E2E 载荷层 ≈50 µs/MB"
  是 **CRC 的预算**，开启认证后应再加一行"认证层 ≈0.4 ms/MB"（我没有改那份
  文档，交给整合者）。
* Mac32 与 Mac64 **同价**（截断是免费的），所以"省 4 字节"换不到性能，只省带宽。

## 7. 与现有 E2E 的关系

### 7.1 `kNone` 逐字节兼容

`AuthMode::kNone` 下 `TagSize() == 0`，`Seal` 只做形状检查、**一个字节都不写**。
`NoneModeByteIdentical` 用三类证据钉死它：

1. `e2e_test` 的三条黄金向量（15/12/28 字节）原样 `Verify` 通过，且 `Seal` 不改
   动尾部 16 字节的哨兵（0x5A）；
2. 8 种载荷长度（0…65535）下，`e2e::Seal` 与"`e2e::Seal` + `kNone.Seal`"的输出
   逐字节相同；
3. `e2e_test` 本身**一行未改**，仍 24/24 通过（§8.3）。

因此本次交付没有触碰 `e2e.h` 的任何 API、线格式、CRC 语义或黄金向量。

### 7.2 单向开启会"全丢"，而不是静默降级

这一点刻意做成 fail-closed：

* **新发旧收**：旧收端拿到的 `frame_len` 比 `length` 声明的多 4/8 字节，
  `Checker` 判 `kTruncated` → 丢弃。不会"忽略尾部、照常交付"。
* **旧发新收**：认证端收到的长度不够 `12 + tag`，`Verify` 返回 false → 丢弃。

所以混布车队里**不能**用"自动探测"来灰度：必须在装配期按通道显式选模式，
两端同时切。这也意味着灰度窗口内该通道是全丢——部署流程要把这一点写清楚。

### 7.3 装配层要做的三件事

1. **每通道选模式并注入密钥**（`Create(mode, key, 16)`）。建议每设备唯一、每通道
   独立；`kNone` 只能在部署里被显式声明，不能作为默认。
2. **把"认证失败"当成安全事件**，而不是普通坏帧：它和 F04 的 `kBadDataId` 同级，
   应当进计数器、Supervisor 动作与 DTC（当前库只返回 `bool`，没有计数器，
   因为库不做诊断策略）。
3. **不要在同一路流量上先发 `kNone` 再"升级"**：那等于给了攻击者一个降级窗口；
   模式切换应该是配置变更 + 两端同刻生效。

## 8. 测试证据

### 8.1 用例表（`tests/e2e_auth_test.cc`，12 个）

| 用例 | 覆盖 | 关键断言 |
|---|---|---|
| `RoundTrip` | 正常往返、13 种长度 × 2 模式、0xFFFF 上限、重复 Seal 幂等、tag 前缀不变 | Verify 通过；`n + TagSize()`；载荷交给 Checker 仍 `kOk` |
| `BitFlipSweep` | 整帧逐位穷举（640/672 位）+ 1 万次单比特（payload 区间）+ 1 万次双比特 | 0 被接受；原帧仍通过 |
| `SeqTamperAndReplay` | 改 seq 并重算 CRC；整帧重放 | 篡改帧 `Checker=kOk` 但 `Auth=拒绝`；重放帧 `Auth` 通过而 `Checker` 报 `kDuplicate` / `kReordered` |
| `WrongKey` | 完全不同的密钥、128 个单比特邻域密钥、零密钥 | 全部拒绝；零密钥是"一把密钥"，不是"不认证" |
| `ForgedFrameWithValidCrc` | **F04**：DataID 正确 + CRC 合法 + seq 是下一个；补零标签、剪贴标签、伪造者自签、1000 次跨帧拼接 | 旧防线 `kOk`（被接受）→ 认证层全部拒绝 |
| `NoneModeByteIdentical` | `kNone` 与 e2e.h 逐字节一致 | 3 条黄金向量 + 8 种长度 + 尾部哨兵不动 |
| `TagShapeAndRejects` | 空帧、短帧、length 不自洽、标签缺字节、尾随垃圾、无效对象 | 全部 false；失败不写半截（哨兵 0x5A 检查） |
| `CreateRejectsBadKeys` | 空/短密钥（0/1/8/15）、nullptr、非法枚举、`kNone` 带密钥、32 字节截断 | 该失败的失败，该成功的成功；文档化的截断行为被钉死 |
| `SipHashPublishedVectors` | SipHash 参考实现的公开向量（长度 0–8、15、16、31、32、63）+ 零密钥锚点 | 14 条全部匹配（跨实现判据） |
| `FrameGoldenVectors` | 4 条手写帧 × 2 模式的标签黄金向量 + 手工拼线上帧 | 逐字节匹配；另一套实现签的帧收得下 |
| `AuthCheckerPipeline` | 认证 + 序号状态机串联 100 帧 | 伪造帧不推进 `expected_seq`；正常流全 `kOk` |
| `AuthThroughput` | 64 B / 1 KB / 64 KB 的 Seal 与 Verify + CRC 对照 | 只打印（§6 的数字来自这里） |

### 8.2 F04 场景的实际输出（这就是"能不能防住"的证据）

```text
$ /tmp/keel-iso/e2e_auth_test        （节选；省略了吞吐打印行）
ok    RoundTrip
    mac32 穷举 640 位翻转：0 被接受
    mac64 穷举 672 位翻转：0 被接受
ok    BitFlipSweep
    mac32 改 seq 并重算 CRC：Checker=kOk，Auth=拒绝
    mac64 改 seq 并重算 CRC：Checker=kOk，Auth=拒绝
ok    SeqTamperAndReplay
ok    WrongKey
    mac32 F04 伪造帧：旧防线 kOk（被接受），认证层 拒绝
    mac64 F04 伪造帧：旧防线 kOk（被接受），认证层 拒绝
ok    ForgedFrameWithValidCrc
ok    NoneModeByteIdentical
ok    TagShapeAndRejects
ok    CreateRejectsBadKeys
    SipHash-2-4 公开向量 14 条全部匹配
ok    SipHashPublishedVectors
ok    FrameGoldenVectors
ok    AuthCheckerPipeline
ok    AuthThroughput

12/12 passed, 0 failure(s)
```

`ForgedFrameWithValidCrc` 的构造与断言（节选）：

```cpp
// 攻击者：用现有 e2e::Seal 造 DataID 正确、CRC 完全合法、seq 是"下一个"的帧
uint8_t forged[...];
const size_t forged_n = keel::e2e::Seal(forged, sizeof(forged), evil_payload, kLen, kDataId, 8u);
// 旧防线接受它 —— 这就是 F04 的"静默损坏：E2E 无认证"
Checker naive(kDataId, 8u);
CHECK_VERDICT(naive.Verify(forged, forged_n, &got, &got_len), Verdict::kOk);
CHECK(std::memcmp(got, evil_payload, kLen) == 0);      // 恶意载荷被当成新数据
// 认证层拒绝；三种攻击姿势（无标签 / 补零 / 剪贴合法标签）全部拒绝
CHECK(!receiver.Verify(forged, forged_n));
std::memset(forged + forged_n, 0, tag);
CHECK(!receiver.Verify(forged, forged_n + tag));       // 补零当标签
std::memcpy(forged + forged_n, good + good_total - tag, tag);
CHECK(!receiver.Verify(forged, forged_n + tag));       // 剪贴 good 的标签
```

**结论：F04 那个"知道 DataID 且重算 CRC"的伪造帧，现在被挡住了。** 限制条件写在
§9：这条能力目前只在**库**里，还没有接到 `channel.h` / `ports.h` / `gateway.h`
的数据面上。

### 8.3 其他证据

* **ASan + UBSan**：项目自己的配置（`bash scripts/build_linux.sh --asan --build
  --target e2e_auth_test`，Debug + `-fsanitize=address,undefined`
  `-fno-sanitize-recover=all`）下 12/12 通过。ASan 在开发过程中真的抓到两处**测试
  自己**的越界（`FrameGoldenVectors` 的 80 字节缓冲区放不下 76+8 的黄金帧；
  `AuthCheckerPipeline` 对一个没有标签空间的 `vector` 声明了 `len + tag`），两处都
  已修——这也是为什么 `Seal` 的缓冲区契约被写进了 §4。头文件不依赖 PAL，所以也可以
  脱离整树用一条 `g++` 命令单独验证（§11）。
* **`e2e_test` 未改一行**：24/24，包含 5 条黄金向量与 100 万次三实现对拍。
* **整树可编译**：`bash scripts/build_linux.sh --build --jobs 16` 全目标通过
  （GCC 13.3，`-Wall -Wextra -Werror`，含 sanitizer 关闭的 Release 配置）。
* **整树 ctest**：本次交付把测试数从 62 增加到 63；整合期间别的 agent 又并行加了
  4 个（`sched_attr_test` / `graph_runner_health_test` / `replay_test` /
  `service_type_test`），当前树共 67 个。其中 **`e2e_test` 与 `e2e_auth_test`
  都通过**（`ctest -R '^(e2e_test|e2e_auth_test)$'`：2/2，1.25 s + 2.11 s），
  67 个里 65 个通过；失败的 2 个是 `sched_attr_test` 与 `service_type_test`
  （别的模块的在途改动，失败断言在它们自己的用例里，与本模块无关）。
  `e2e_auth_test` 单跑 ≈2.1 s，其中 11 个功能用例合计 < 50 ms，其余是吞吐用例。
* **零警告**：`-Wall -Wextra -Werror` 下 GCC 13.3 编译干净；`clang-format
  --dry-run --Werror --style=file` 对两个新文件 0 差异（clang-format 22.1.8）。

### 8.4 黄金向量怎么来的（不经过被测代码）

1. 一份独立的 Python SipHash-2-4（40 行，按规格实现）先对齐**公开测试向量**：
   key = `00 01 … 0f`、`in[i] = i`，长度 0…6、15 等 14 条与参考实现
   `veorq/SipHash` 的 `vectors[64][8]` 逐字节一致（附录 A 有完整输出）。
2. 再用它对手写的 e2e 帧字节求标签，得到 `FrameGoldenVectors` 里的常量。
3. 测试里同时断言"另一套实现签出的完整线上帧（帧体 + 黄金标签）能被 `Verify`
   接受"——这是多厂商互操作的最小证据。

## 9. 这个认证层还缺什么才算完整

按影响排序。前三条是"产品上还不能真正用"的原因：

1. **没有接线到产品数据面。** `include/keel/e2e_auth.h` 目前是一个**库 + 测试**：
   `channel.h`、`ports.h`、`gateway.h` 都不知道它存在。要真正覆盖 F04，需要
   部署配置里的 per-channel `auth: none|mac32|mac64` + 密钥引用，并在
   Publisher/Subscriber 的收发路径上强制执行（"声明为认证的通道收到无标签帧"
   必须丢弃并计安全事件，**绝不回退 `kNone`**）。
2. **没有 key id / 轮换机制。** 标签里没有版本号，换钥必须两端**同一刻**完成；
   现场换钥要么停线，要么靠带外协商。需要帧格式 v2（或独立的 key-id 协商通道）
   + 双钥验证窗口。
3. **重启后的重放窗口没关。** `Checker(data_id, 0)` 每次启动从 0 开始：攻击者录
   一段旧帧，在接收端重启后重放，会被当成按序新帧。需要持久化
   `expected_seq`（或把 boot epoch / 随机 nonce 纳入 MAC 覆盖范围），以及一个
   容忍乱序的滑动窗口（当前 `Checker` 只接受严格向前）。
4. **没有机密性。** 认证 ≠ 加密：载荷仍是明文，能被窃听/逆向。如果威胁模型包含
   窃听，需要 AEAD；在**没有 AES-NI / ARMv8 Crypto** 的前提下，现实选择只有
   ChaCha20-Poly1305（~1–2 cycles/byte），那是另一个量级的工程（每帧 nonce 管理、
   密码学库依赖或自实现），不能顺手塞进本层。
5. **Mac32 没有分级告警。** 部署里选了 32 位标签应当在装配期报"降级安全档"并进
   metrics/DTC；现在库只提供 `AuthModeName`，没有计数器。
6. **密钥供应/保管没有工具链。** 没有 `keel-cli` 子命令、没有每设备注入流程、
   没有 HSM/TPM 对接；`mlock` 也没做（密钥可能被换到 swap 或进 core dump）。
   本文的"尽力清零"只挡住"密钥在对象析构后还留在堆上"。
7. **侧信道只做到常数时间比较。** SipHash 无查表，cache 面小；但没有 dudect /
   ctgrind 一类的统计检验，也没有对 `ConstantTimeEqual` 生成代码的复核。
8. **只测了 x86。** SipHash 是指令集无关的 64 位整数运算，但仍应在 Jetson /
   RK3588 上跑一遍 `ctest -R e2e_auth_test`，并复核 `LoadLe64` 的端序分支
   （`__BYTE_ORDER__` 未定义时退化为逐字节，结果相同但更慢）。
9. **没有模糊测试。** 现有 `fuzz_e2e` 只 fuzz `e2e.h`；`Verify` 的
   `frame_len`/`length`/`tag` 边界值得进一个 `fuzz_e2e_auth`（本文的确定性用例
   覆盖了已知边界，但模糊测试能覆盖组合）。
10. **性能只在热缓存、单核、无并发下测过。** 冷数据、跨 NUMA、与 CRC 同时开启
    的端到端 p99，以及 64 KB 帧对 1 MB 链路预算的影响都没测；[19-test-matrix.md](19-test-matrix.md)
    §6.4 的预算表需要新增一行"认证层 ≈0.4 ms/MB"。

## 10. 附录 A：独立参考实现与黄金向量

```python
# 独立的 SipHash-2-4（按规格写，先对公开向量自校验，再生成帧标签）
MASK = (1 << 64) - 1

def rotl(x, b): return ((x << b) | (x >> (64 - b))) & MASK

def sipround(v):
    v0, v1, v2, v3 = v
    v0 = (v0 + v1) & MASK; v1 = rotl(v1, 13) ^ v0; v0 = rotl(v0, 32)
    v2 = (v2 + v3) & MASK; v3 = rotl(v3, 16) ^ v2
    v0 = (v0 + v3) & MASK; v3 = rotl(v3, 21) ^ v0
    v2 = (v2 + v1) & MASK; v1 = rotl(v1, 17) ^ v2; v2 = rotl(v2, 32)
    return [v0, v1, v2, v3]

def siphash24(key, data):
    k0 = int.from_bytes(key[0:8], "little"); k1 = int.from_bytes(key[8:16], "little")
    v = [k0 ^ 0x736F6D6570736575, k1 ^ 0x646F72616E646F6D,
         k0 ^ 0x6C7967656E657261, k1 ^ 0x7465646279746573]
    full = len(data) // 8 * 8
    for i in range(0, full, 8):
        m = int.from_bytes(data[i:i+8], "little")
        v[3] ^= m; v = sipround(sipround(v)); v[0] ^= m
    b = ((len(data) & 0xFF) << 56) | int.from_bytes(data[full:], "little")
    v[3] ^= b; v = sipround(sipround(v)); v[0] ^= b
    v[2] ^= 0xFF
    for _ in range(4): v = sipround(v)
    return v[0] ^ v[1] ^ v[2] ^ v[3]
```

公开向量自校验（key = `00 01 … 0f`，`in[i] = i`）：

```text
len= 0  raw_le=726fdb47dd0e0e31      len= 1  74f839c593dc67fd
len= 2  0d6c8009d9a94f5a             len= 3  85676696d7fb7e2d
len= 4  cf2794e0277187b7             len= 5  18765564cd99a68d
len= 6  cbc9466e58fee3ce             len=15  a129ca6149be45e5
（与 veorq/SipHash 的 vectors[64][8] 前 7 项及 15 项逐字节一致；
 零密钥 + 空消息 = 1e924b9d737700d7，与 CPython 的测试向量一致）
```

帧标签（key = `00 01 … 0f`）：

| 帧 | 长度 | tag32（4 B，小端） | tag64（8 B，小端） |
|---|---|---|---|
| A：e2e 黄金向量 1（seq 0xDEADBEEF，id 0x1234，载荷 `11 22 33`） | 15 | `97 3C A2 9E` | `97 3C A2 9E 18 17 AD CD` |
| B：e2e 黄金向量 2（空载荷，seq 0xFFFFFFFF） | 12 | `95 6E 8F 45` | `95 6E 8F 45 5A 14 3F 99` |
| C：e2e 黄金向量 3（16 B 载荷 0x40…） | 28 | `37 4D F3 DF` | `37 4D F3 DF F9 0D 71 0B` |
| D：seq 0x2A / id 0x4242 / 载荷 0x00…0x3F | 76 | `D1 D9 50 C1` | `D1 D9 50 C1 DE D6 E9 5B` |

脚本与完整输出：`build/e2e-auth-ref/siphash_ref.py`（构建目录，不进仓库）；
keyed-CRC 反例：`build/e2e-auth-ref/keyed_crc_demo.py`。

## 11. 附录 B：复现命令

```bash
# 全量（在测试机 /tmp/keel-ea）
bash scripts/build_linux.sh --build --jobs 16
bash scripts/build_linux.sh --test                 # 63/63

# 只跑本模块
cmake --build build/linux --target e2e_auth_test -j 16
./build/linux/e2e_auth_test                        # 12/12
ctest --test-dir build/linux -R e2e_auth_test --output-on-failure

# 这个头文件不依赖 PAL：可以脱离整树单独编（树被别的改动影响时用它验证自己）
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Iinclude tests/e2e_auth_test.cc -o /tmp/e2e_auth_test
g++ -std=c++17 -O1 -g -fsanitize=address,undefined -fno-sanitize-recover=all \
    -Wall -Wextra -Werror -Iinclude tests/e2e_auth_test.cc -o /tmp/e2e_auth_asan
```

## 12. 一句话总结

CRC 的边界是**随机错误**，不是**蓄意伪造**；补上 SipHash-2-4 的整帧标签之后，
"知道 DataID 且重算 CRC"不再够用——F04 的伪造帧从"被接受"变成"被拒绝"，代价是
每帧 ~40 ns（64 B）到 ~24 µs（64 KB）。但这条能力目前只存在于库里：要让它成为
产品能力，还差**数据面接线、key id/轮换、重启后的重放窗口**三件事（§9）。
