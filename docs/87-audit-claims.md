# 87 · 声明审计：每一句「已验证 / 已实现 / 已通过」的证据在哪

> 平台：Linux（x86-64，`172.30.2.34`，GCC 13.3.0，16 核，内核 7.0.0-42-generic）。
> 审计对象：`docs/*.md` 与 `README.md` 里带**强断言**的句子（`已验证|已实现|已通过|证明|保证|不可能|零.*|没有.*静默|完全`）。
> 验证状态：**审计记录，不是产品结论**。最后同步：2026-12-17 16:45（+08:00）。
> 唯一写入：本文件。**没有改任何源码、测试、脚本或其它文档。**

被审树快照（远端 `/tmp/keel-audv`）：除 `build/` 外全部文件的 md5 归并值
`14dadfe44c262c6c9665fdf9f32b2481`，采样时间 `2026-12-17T16:45:15+08:00`。
**注意：仓库没有 git**（[bench/GATE.md](../bench/GATE.md#L551) 自己写了这件事），
所以下面每一条声明都只能绑定到"某次推送的快照"，不能绑定到 revision——这是本次
审计反复撞到的根因，见 §9。

---

## 0. 结论（先看这里）

| 类 | 含义 | 条数 |
|---|---|---:|
| **A** | 有直接测试：能指出用例名 + 断言 | **22**（其中 **2 条今天复跑是红的**） |
| **B** | 有测试，但只间接覆盖这条声明 | **4** |
| **C** | 只有某次实测数字，没有回归测试守着（**会腐烂**） | **21** |
| **D** | 没有支撑，或**被仓库自己的复现命令反证** | **8** |
| | 合计 | **55** |

三个必须先看的结论：

1. **头条声明今天不可复现。** `README.md` / `docs/00-index.md` 说"80 个 CTest、80/80
   通过、268 s、`-Werror` 零 warning"。今天的树：
   - `ctest -N` = **92 个**注册用例，不是 80；
   - Release `-Werror` 构建**失败**：`tests/gap_f_test.cc:134` 触发
     `-Werror=unused-result`（GCC 13.3.0）；
   - 把这一条 warning 降级后重编，**92 个里 4 个红**（`loan_test` / `loan_xproc_test` /
     `lat_1mb` / `yaml_test`），其中 `loan_xproc_test` 与 `yaml_test` 是**确定性红**
     （各跑两遍/直接跑二进制都红）。
2. **两条产品主张里有一条完全没有测试。** "逐比特确定性（LET）"有直接断言（A）；
   **"过载时的预算隔离"没有任何测试**（D），仓库自己在
   [12 §12.6](12-audit.md) 写"未实测"、[18 G9](18-open-problems.md) 写"运行期强制未验证"。
   另一个产品级承诺 **"静默失效率 0"** 同样没有测量，且 [52](52-fault-matrix.md)
   用 F02/F04/F08 三条**明确列出了它不是 0**（D）。
3. **C 类占全部声明的 38%。** 所有"跨架构一致"的数字（LET 指纹、调度频率、metrics、
   CDR、E2E 吞吐、Loan 比值、liveness p99）都是**某天跑出来的一个数**：
   单架构的 ctest 里没有任何断言钉住它，跨架构更没有任何自动比对。
   今天 `loan_test` 打出的 1 MB 比值是 **772.88×**，文档写的是 **738×**——这就是
   C 类"会腐烂"的现场样本（数变了，没有任何东西会红）。

---

## 1. 口径

### 1.0 语料怎么选的（先说清楚这不是"关键字全量"）

本文的 55 条是**抽样**，不是关键字命中的全集。选法是：

- `README.md` 的全部强断言（模块表、§7 数字表、§3 两条主张）；
- 产品/平台结论所在的 11 篇：`10` / `12` / `15` / `18` / `26` / `31` / `43` / `48` /
  `52` / `69` / `70` / `77`（另加 `bench/GATE.md` 与 `00-index`）；
- 每个模块至少一条"已实现 / 已验证"，优先选带数字的；
- 关键字扫描（`已实现|已通过` 命中 72 处；`不可能|绝不|永远不会|零缺陷|完全一致`
  命中 161 处）里落在上述文档内的句子。

**没有逐条展开的**：重复表述（同一断言在 3–5 篇里出现）、纯设计论证（没有实现物）、
以及 [12](12-audit.md) 这种"保留原文、不改判"的历史记录。边界见 §12。

### 1.1 四类怎么判

| 类 | 判据 | 反面例子 |
|---|---|---|
| **A** | 能在 `tests/` 里指出**具体用例 + 具体断言**，且该断言在 ctest 里会被执行 | `static_assert(kTickDesc.layout_hash == 0x1720…)` |
| **B** | 测试存在，但断言的是周边行为；这条声明本身没有断言 | `let_test` 证明"同机两次逐字节相同"，但没有断言"与 CPU 负载无关" |
| **C** | 数字来自一次运行（`printf` 或人工抄进 md / `measured.json`），没有回归断言 | `738×`、`999.96 Hz`、`0x9ba5f7c9…` |
| **D** | 没有测试、没有测量，或者**被仓库自己的命令反证** | `80/80`、`过载预算隔离`、`静默失效率 0` |

### 1.2 两个容易混淆的边界

- **"有测试文件"≠ A。** 例如 `let_test` 里有 100+ 个 `CHECK`，但没有一个检查
  "跨架构指纹相同"——那是两个人工跑出来的数。
- **"有文档说已验证"≠ 证据。** 文档之间互相引用（README → docs/26 → measured.json →
  README）会形成闭环，闭环里没有任何一环是"今天重跑一遍"。

### 1.3 "今天复跑"列

`通过` / `失败` / `未跑` 只表示**本次审计在这台机器上重跑的结果**，不代表历史真假。
命令与输出见 §10。

---

## 2. 头条与门禁：最先要修的是这一段

| ID | 声明（出处） | 支撑它的测试/命令 | 类 | 今日复跑 |
|---|---|---|---|---|
| H1 | "80 个 CTest……全量 **268 s**""**80/80 通过**"（[README](../README.md#L13)、[00-index §4](00-index.md)） | `ctest --test-dir build/linux -N` → **92**；`bash scripts/build_linux.sh` → 编译失败；降级后 `ctest` → **4 红** | **D** | 失败 |
| H2 | "`-Wall -Wextra -Werror` **零 warning**"（[README](../README.md#L13)） | 同上构建：`gap_f_test.cc:134` 把 warning 变成 error，`gmake` 退出 2 | **D** | 失败 |
| H3 | "过 **44 个公开头**……2026-12-17 复测 `OK: 44 个…`"（[README](../README.md#L68)） | `bash scripts/check_headers.sh` → `OK: **63 个**公开头文件全部自包含可编译` | **C** | 通过（数腐了） |
| H4 | "**九项**检查（build/exe/headers/format/ctest/asan/xproc/bench/shm）"（[README](../README.md#L101)） | `scripts/gate.sh` 有 9 个 `item_*`：`item_build`…`item_shm` | **A** | 未跑 |
| H5 | "`python tools/check_docs.py .` → 0 issue"（[00-index §4](00-index.md)） | 实跑输出 `OK` | **A** | 通过 |
| H6 | "`check_metrics.py`：31 项、目标值与 catalog 一致"（[00-index §4](00-index.md)） | 实跑 `OK 31 metrics, 23 head-to-head, 31 referenced in docs` | **A** | 通过 |
| H7 | "`check_measured.py`：schema 2 与 catalog 一致"（[00-index §4](00-index.md)） | 实跑 `OK measured.json satisfies schema 2…`；计数 `61 + 20` 与文档一致 | **A** | 通过 |
| H8 | 隐含口径："**台账 verdict=PASS ⇒ 这条指标已验证**"（[README](../README.md#L294) "实测值与判定以 measured.json 为准" + [39](39-metrics-ledger.md)） | `check_measured.py` 会打出 **28 条** `PASS as-measured, but profile NOT met (blocking condition deltas)`——**47 条 PASS 里有 28 条**只在"条件与 profile 不符"的一次测量里成立 | **D** | 失败 |
| H9 | "基准回归门禁能抓退化"（[bench/GATE.md](../bench/GATE.md)、[README](../README.md#L100)） | 门禁真实存在，但 x86 上只有 **2 个 p50** 指标挂了门禁；p99/p99.9/抖动**明确不门禁**（GATE.md §0.2、§3.4）。"能抓退化"只对 p50 成立 | **B** | 未跑 |

> **H8 不是某一句原文**，而是 README §2 口径 + `measured.json` 判定的合取。把它单列，
> 是因为它决定了其余 47 条 PASS 的含义：**PASS 是"这一次量到了"，不是"这条主张在
> 声明条件下成立"**。

---

## 3. 两条产品主张（README §3 说"只主张两件事"）

### 3.1 逐比特确定性（LET）

| ID | 声明 | 支撑 | 类 | 复跑 |
|---|---|---|---|---|
| P1 | "注入 0~3L 随机延迟后输出**逐字节相同**"（[README](../README.md#L69)、[18 G8](18-open-problems.md)） | `tests/let_test.cc` `TestImmediateVsLet`：`CHECK(SameOutputs(let_a.outputs, let_b.outputs))`、`CHECK(let_b.stats.overruns > 0)`、反例 `CHECK(!immediate_same)` | **A** | 通过 |
| P2 | "相同输入 → 相同输出，**与 CPU 负载无关**"（[README](../README.md#L25)） | 测试只注入了**线程延迟**（0~3L），没有制造 CPU 抢占/超订阅/邻居负载；"与负载无关"是推论，不是断言 | **B** | — |
| P3 | "x86 与 aarch64 指纹相同（`0x9ba5f7c9073750b9`）"（[README](../README.md#L69)、[00-index §3](00-index.md#L140)） | `let_test` 只 `printf` hash，**没有 `CHECK` 这个常量**；`0x9ba5…` 只出现在 `metrics/measured.json` 与文档里。跨架构是两次人工跑，没有自动比对 | **C** | — |

**为什么 P3 是 C 而不是 A**：`tests/let_test.cc` 里 `OutputHash()` 的结果只用于
打印（`std::printf(" … hash=%016llx")`），没有任何黄金值断言。改一次输出布局，
测试照样全绿，指纹会变，而 `measured.json` 与 6 篇文档里的 `0x9ba5…` 不会变。

### 3.2 过载时的预算隔离

| ID | 声明 | 支撑 | 类 | 复跑 |
|---|---|---|---|---|
| P4 | "**预算隔离** + 拒绝优于降级，延迟收敛而非无界增长"（[README](../README.md#L26)） | 无。`budget_test` 只做**静态预算算术**（段字节求和、CPU 利用率求和、`Check()` 返回违规），不做运行期隔离；`sched_deadline_test` 只测线程属性 API。仓库自己写"未实测"（[12 §12.6](12-audit.md#L434)、[18 G9](18-open-problems.md#L83)） | **D** | 未跑 |
| P5 | `M-ROB-05` "过载延迟有界性 ≤ 2.0"（[catalog](../metrics/catalog.json)、[10 §3.1](10-verification.md)） | 台账里 `M-ROB-05` 无记录；唯一相关的 F09 是"CPU 饱和 → 调度迟到上升 → 降级"，**没有测"一条 pipeline 超预算时另一条是否被隔离"** | **D** | — |

P4/P5 是本次审计里**最该立刻处理**的一组：它是 README 明写的两条产品主张之一，
而它的证据链在文档内部就是断的。README 说"不依赖任何未验证假设"——这句话本身
没有测试支撑，且与 [12](12-audit.md)/[18](18-open-problems.md) 的"未实测"直接冲突。

### 3.3 其余产品级承诺

| ID | 声明 | 支撑 | 类 | 复跑 |
|---|---|---|---|---|
| P6 | "**静默失效率 0**"（[10 §12](10-verification.md#L268) 列为"对外承诺"、catalog `M-ROB-03` target 0 gate=blocking） | 没有测量记录（`M-ROB-03` UNMEASURED）；[52 §3.1/§6](52-fault-matrix.md#L105) 明确写 F02（环层无 CRC）、F04（E2E 无认证）、F08（时钟异常无告警）**三条有静默损坏**，并写"不能说矩阵全绿 = 静默失效率 0" | **D** | — |
| P7 | "**零泄漏**"（[54](54-xproc.md)、[70 §6.8](70-rk3588-final.md)）、"无内存泄漏"（[leak_test](../tests/leak_test.cc) 的设计目标） | `tests/leak_test.cc`（1000/2000 次生命周期差分 + `--leak-canary` 验证检测器真的会报）+ `scripts/xproc.sh` 的 `/dev/shm` 名字计数（`leak=`）+ `scripts/leakcheck.sh`（ASan/LSan） | **A** | 通过（`leak_test` 0.21 s） |
| P8 | 同一句"无内存泄漏"用于**长稳**语境（[51](51-soak-72h.md)） | 30 min soak 有 RSS 5 min 采样断言；72 h 自 12-15 20:34 起在跑，文档记录 15 h 全绿；**没有 ctest/门禁守着 72 h 的 RSS 斜率** | **C** | — |
| P9 | "1 MB 省一次拷贝，**快 738×**"（[README](../README.md#L34)、[26](26-loan.md#L62)） | `loan_test` [8] 只 `printf` 比值，**没有断言**；今天同一二进制打出 **772.88×**（64 B/1 KB/64 KB 也全变了）。且 [26 §64](26-loan.md#L66) 自己说这是"上限，不是端到端加速比" | **C** | 失败（数已漂） |
| P10 | "真零拷贝读取（**仅 `queue` + `kForbid`**）"（[15 §6](15-datapath-spec.md#L268)） | `borrow_test` + `ring_integrity_test` 的 `BorrowNext` 断言（指针在段内：`CHECK(borrowed == SlotAt(...))`）；`kAllow` 下的不安全有专门反例 `BorrowUnderAllowIsUnsafeButDetectable` | **A** | 通过 |
| P11 | "**跨架构一致**"（README 多处；IDL/LET/scheduler/metrics/CDR/E2E/Loan/lvis 七组数字） | 只有 IDL 布局哈希是**编译期硬保证**（见 M22）；其余六组是两次人工跑的数，没有比对工具、没有 CI 双架构 job、没有 golden 文件 | **C** | — |
| P12 | "15 µs 对 1 MB 的 `L_full` / `Publish` 路径**物理不可能**"（[48 §2](48-lat-1mb.md#L17)） | **算术 + 实测的推论**，不是测试：1 MiB / 15 µs = 69.9 GB/s（读+写 139.8 GB/s），而实测 memcpy 21.6–25.9 GB/s（40.4–48.5 µs）。这是"不可能"里少见的**有支撑**的写法：假设（单次拷贝）和算术都写出来了 | **B** | — |

---

## 4. 模块级声明

| ID | 声明 | 支撑它的测试/断言 | 类 | 复跑 |
|---|---|---|---|---|
| M1 | 环"跨进程 **2000 条**无损，`torn=0`"（[README](../README.md#L50)） | `tests/shm_ring_test.cc`：`kCount = 2000`，父进程发布、子进程跨地址空间读回，末尾 `if (ring.torn_count() != 0) → fail` | **A** | 通过 |
| M2 | "**亿次级**读取零违例"（[README](../README.md#L50)） | `ring_stress` 在 ctest 里只跑 `--seconds 2`；"1.16 亿次"是某次 10 s 手工跑的数，测试不打印"至少 N 次"，也没有最小次数判据 | **C** | 通过（2 s 档） |
| M3 | 槽位 CRC"**512/512** 个 bit 位置全部检出"（[71](71-ring-integrity.md#L24)） | `ring_integrity_test`：`for bit in [0,kBits)` 逐位翻转，`CHECK(status == kCorrupt)`、`CHECK_EQ(corrupt_count, kBits)`、`CHECK(AllBytesAre(out, kPoison))` | **A** | 通过 |
| M4 | "关掉校验时热路径与实测字节完全一致 / 只多 64 B 预算"（[71](71-ring-integrity.md)） | 同一测试：`off.off_payload == on.off_payload`、`CHECK(out == msg)` 且 `corrupt_count==0`、`on.segment_bytes - off.segment_bytes == 64` | **A** | 通过 |
| M5 | "持有者被 SIGKILL 后的**回收与恢复**（`reclaimed=1`）"（[README](../README.md#L54)、[26](26-loan.md#L150)） | `loan_xproc_test` [3] 有直接断言；**但今天确定性红**：`mark == ((latest<<1)|1)` 实际 `mark=0x0`，`61/62`，连跑两遍一致 | **A（红）** | 失败 |
| M6 | "半写窗口里读者绝不会读到拼起来的数据"（[26](26-loan.md#L78)） | `loan_xproc_test` [2]：10 万次 `ReadLatest` + 落后 `depth` 的 `ReadNext`，`bad=0` | **A** | 通过（62 项里只 [3] 红） |
| M7 | E2E"位翻转全扫"（[README](../README.md#L76)） | `e2e_test` 的封/验与逐位翻转用例 | **A** | 通过 |
| M8 | E2E 载荷吞吐 x86 **396–424 MB/s** / Jetson 214 MB/s（[README](../README.md#L76)） | `e2e_test` 只打印吞吐，无下界断言；台账里的 FAIL 是 0.187 GB/s（ARM 通用 CRC 路径） | **C** | 未跑 |
| M9 | 认证"无标签/伪造帧**丢弃并计数**，绝不回退 `kNone`"（[72](72-channel-auth.md)、[62](62-e2e-auth.md)） | `e2e_auth_test` + `channel_auth_test`：伪造帧、错密钥、缺标签都断言被拒并 +1 | **A** | 通过 |
| M10 | 认证"实测 **128 ns + 0.851 ns/B**"（[72](72-channel-auth.md)） | 只有 `printf`；无"每字节 ≤ X ns"断言 | **C** | — |
| M11 | Service 往返 p50 **1.02 µs** / p99 **5.7 µs**（[README](../README.md#L290)） | `service_test` 打印统计，无阈值断言 | **C** | 未跑 |
| M12 | metrics"误差上界**可证明 6.25%**"（[README](../README.md#L90)） | `metrics_test`：`static_assert(kNumBuckets == 433, "桶数变了就要重算误差上界")` + 逐分位数与真实最近秩比较 | **A** | 通过 |
| M13 | metrics"`Record` 约 **6 ns/op**"（[README](../README.md#L90)） | 同文件 `RecordCostReport()` 明确注释"只打印……**不做性能断言**" | **C** | — |
| M14 | 参数"**200 万次**快照读零撕裂"（[README](../README.md#L92)） | ctest 注册的是 `keel_add_test(param_test)`（无参数，默认 200 ms）；200 万次来自手工 `--min-reads 2000000`。测试有"别拿几万次当 200 万"的自检，但默认档不跑 | **C** | 通过（200 ms 档） |
| M15 | 调度器"**999.96 Hz**"（[README](../README.md#L284)） | `scheduler_test` 打印实测频率；无"偏差 < X Hz"断言 | **C** | 通过 |
| M16 | PhaseLock"1 kHz 实测 p99 **0.07–0.17 µs**、读者 CPU **7.5%**"（[README](../README.md#L70)、[43 §1](43-phase-lock.md#L27)） | `phase_test` **有粗粒度护栏**：`CHECK_LE(auto_dist.p50, 5.0)`、`CHECK_LE(auto_dist.p99, 500.0)`、`CHECK(spin_pct < 15.0)`；但 0.07–0.17 与 7.5% 这两个数本身没有断言 | **C** | 通过 |
| M17 | 部署校验"**10 个错误码**，加载期拒绝"（[README](../README.md#L78)） | `deployment_test` 逐码断言（`E_MULTI_PUBLISHER`/`E_MANY_UNSUPPORTED`/`E_NO_PUBLISHER`/`E_UNKNOWN_CHANNEL`/`E_DUPLICATE_*`/`E_DELIVERY_MISMATCH`/`E_INVALID_TIMING`/`E_LET_*`/`E_CYCLE`/`E_CPU_OVERRUN`/`E_POOL_TOO_SMALL`）。性质是 A，**"10"这个数已过时（≥13）** | **A** | 通过 |
| M18 | "`yaml_test`……往返一致；386 项检查全过"（[README](../README.md#L94)、[40](40-yaml.md)） | `yaml_test` 存在且断言很细，**但今天红**：`tests/yaml_test.cc:1000` 期望错误含"设计稿"、列 1；实现已把 `transport` 当真键，实际报"第 2 行第 12 列：期望 shm\|udp 或映射"。**测试比实现旧** | **A（红）** | 失败 |
| M19 | keel-run"退出码 0/2/3/4/5、SIGINT 优雅停机、`/dev/shm` 无残留"（[README](../README.md#L68)、[61](61-keel-run.md)） | `tests/keel_run_test.sh`：`expect_status` 覆盖 0/2/3/4/5，SIGINT 段 + `expect_no_shm_residue` | **A** | 通过（11.65 s） |
| M20 | 故障矩阵"**0 failures / 0 cases without any observable signal**"（[52 §2.1](52-fault-matrix.md#L40)） | `fault_matrix_test` 的通过判据就是这两项；今天 ctest 里 19.39 s 通过 | **A** | 通过 |
| M21 | 同句里的"**20431 checks**" | 计数随用例改动而变；测试不打印"至少 N 项"；文档 69 记 20412、70 记 20316，差异未对拍（[70 §…](70-rk3588-final.md#L323) 自己承认） | **C** | 通过（数变了） |
| M22 | IDL 布局哈希 `Tick = 0x17207bc96067a6ea`，**跨架构一致**（[README](../README.md#L96)） | `idl_test.cc`：`static_assert(kTickDesc.layout_hash == 0x1720…ull, "黄金值变了：算法或 Tick 字段表被改过")`——**这是唯一一条真正的跨架构硬保证**：算法只做整数移位/异或，且每个架构上编译都会执行这个 `static_assert` | **A** | 通过 |
| M23 | CDR 1 KB 编码 **7.56 GB/s** / 解码 **9.0 GB/s**（[README](../README.md#L97)） | `cdr_test` 打印吞吐，无下界断言 | **C** | 未跑 |
| M24 | 故障注入"**6 类**故障，确定性可复现"（[README](../README.md#L84)） | `fault_test` 固定 seed 覆盖 drop/duplicate/corrupt/reorder/publish-fail/delay | **A** | 通过 |
| M25 | 跨进程套件"**9 个用例**，`leak=0`"（[54](54-xproc.md)） | `scripts/xproc.sh`：`DEFAULT_CASES` 9 个；`leak_count>0` 会改判 `LEAK` 并进 `XP_SUMMARY`。**不在 ctest**，只在 `gate.sh` 的 `item_xproc` 里 | **A** | 未跑 |
| M26 | "固定大小 chunk 池 + 无动态分配 = **结构上不存在碎片**……**不可能产生碎片**"（[10 §8.1](10-verification.md#L190)） | 无。`include/keel/` 没有 chunk 池，代码块里的 `pool.free_count()` / `pool.capacity()` 没有对应实现；[12 §10.3](12-audit.md#L304) 已把"引用计数池"整节判为废弃。结论（ring 定长槽不产生碎片）也许仍成立，但这句话写的是另一个机制 | **D** | — |

---

## 5. "跨架构一致"到底对了哪些数

| 数字 | 出处 | 对过什么 | 类 |
|---|---|---|---|
| IDL `layout_hash` | [README](../README.md#L96) | 编译期 `static_assert`，两个架构各自构建时都验 | **A** |
| LET 指纹 `0x9ba5f7c9…` | [README](../README.md#L285) | 两次人工跑，各打印一次，人眼比对 | **C** |
| 调度 999.96 / 999.971 Hz | 台账 `S-SCHED-TICK-ARM` | 两次人工跑，各 5 轮 | **C** |
| metrics 6.08 / 6.18 ns | 台账 `S-METRICS-REC-ARM` | 两次人工跑 | **C** |
| CDR 7.56 / 8.58 GB/s | 台账 `S-CDR-ARM` | 两次人工跑 | **C** |
| E2E 396–424 / 214 MB/s | 台账 `S-E2E-THR-ARM` | 两次人工跑（ARM 是 0.44×） | **C** |
| Loan 738× / 402× | 台账 `S-LOAN-ARM` | 两次人工跑 | **C** |
| lvis spin p99 0.52 / 0.59 µs | 台账 `S-LVIS-SWEEP-ARM` | 两次人工跑 | **C** |

> **一句话**：八组"跨架构"里，一组是编译期硬保证，七组是**两个数并排写进文档**。
> 没有 `tools/compare_arch.py`，没有双架构 CI，也没有"两个架构必须相同"的断言——
> 因为单个 ctest 进程根本看不到另一个架构。

---

## 6. 平台与长稳

| ID | 声明 | 支撑 | 类 | 复跑 |
|---|---|---|---|---|
| S1 | Jetson "全量 ctest **72/72** 通过（257.58 s）"（[69](69-arm-final.md#L9)） | 文档自己写"本文所有数字都来自这一次构建、这一台机器"；没有可重放的产物 | **C** | — |
| S2 | Jetson "**80/80**（276.48 s）"（[77](77-arm-verify.md)） | 同上；且与 S1 的 72/72 是两个快照 | **C** | — |
| S3 | RK3588 "**62 项 61 过 1 红**"（[70](70-rk3588-final.md)） | 同上；红的是 `phase_test` 时序判据 | **C** | — |
| S4 | RK3588 "30 min soak PASS"（[37](37-rk3588-soak.md)） | soak 脚本有 RSS/fd/延迟判据，但结果是一次跑批 | **C** | — |
| S5 | "72 h 自 12-15 20:34 起在跑，**15 h 全绿**"（[51](51-soak-72h.md#L149)） | 进行中；文档同页记录过 CSV 列错位事故，第 32 列起数据"一律不能用" | **C** | — |
| S6 | MTBF **≥ 2000 h**（[10 §12](10-verification.md#L265) 列为"对外承诺"） | 从未测过；没有 MTBF 测量点、没有台账记录 | **D** | — |
| S7 | 恢复时间 **≤ 500 ms**（[10 §12](10-verification.md#L267)） | F05/F06/F10 各有一条实测恢复时间，但没有 p99 分布（[52 §4](52-fault-matrix.md#L136) 自己列为缺口） | **B** | — |
| S8 | "aarch64 TSan 4 个二进制 **0 报告**"（[69](69-arm-final.md)） | 一次跑批；同一篇里也写了 ASan/UBSan 在 ARM 仍缺（[34](34-arm-sanitizers.md)） | **C** | — |

> S6 和 P6 是同一类问题：**"对外承诺"表里的数字没有一个是测出来的**。
> 表格标题写"对外承诺"，读者会当成"已承诺且已验证"；实际是目标值。

---

## 7. C 类清单：21 条只靠某次实测的声明，以及该补什么

| # | 声明 | 为什么会腐烂 | 该补什么测试（最小可落地） |
|---:|---|---|---|
| C1 | LET 跨架构指纹 `0x9ba5…`（P3） | 测试只打印，不钉值；改布局后指纹变，文档不变 | `tests/let_test.cc` 加 `CHECK(OutputHash(outputs) == 0x9ba5…ull)`；再在 `metrics/measured.json` 存两架构的指纹并由 `check_measured` 比对 |
| C2 | 无泄漏（长稳级，P8） | 72 h 没有门禁；RSS 斜率靠人看 | `tools/check_soak.py`：读 soak CSV，断言 RSS 后 24 h/前 24 h < 1%、fd 不增、p99 漂移 < 5%；72 h 跑完把 CSV 入库 |
| C3 | Loan 738×（P9） | 今天已变成 772.88×，无人发现 | `loan_test` [8] 断言：1 MB `loan_ns < 200`、`ratio > 100`；把比值写进 `measured.json` 并让门禁看 |
| C4 | "跨架构一致"总称（P11） | 七组数各写各的，没有比对器 | `tools/compare_arch.py --x86 a.json --arm b.json`，对每项给容差；CI 两个 runner 各产 JSON，比对失败即红 |
| C5 | 亿次级读取（M2） | ctest 只跑 2 s，读次数随机器变 | `ring_stress` 增加 `CHECK(total_reads >= N)`（例如 1e7，夜间档 1e8），并把次数进结论行 |
| C6 | E2E 396–424 MB/s（M8） | 只打印 | `e2e_test` 加下界断言（1 KB ≥ 300 MB/s，64 B ≥ 100 MB/s），落后 30% 即红 |
| C7 | 认证 128 ns + 0.851 ns/B（M10） | 只打印 | 断言固定开销 < 300 ns、每字节 < 2 ns；按帧长扫一遍进台账 |
| C8 | Service RTT 1.02/5.7 µs（M11） | 只打印 | 断言 `p50 < 5 µs` 且 `p99 < 20 µs`（空载） |
| C9 | metrics 6 ns/op（M13） | 显式"不做性能断言" | 断言 `< 20 ns/op`；把 6.08/6.18 改成"某次值"并标日期 |
| C10 | 参数 200 万次（M14） | ctest 默认 200 ms | 增加 `slow` 标签的 `param_test_long`（`--min-reads 2000000`），或把 200 万写进 `measured.json` 的 reproduce 命令并让门禁每月跑 |
| C11 | 调度 999.96 Hz（M15） | 只打印 | 空载断言 `|hz - 1000| < 1` 且 `overruns == 0` |
| C12 | PhaseLock 0.07–0.17 µs / 7.5%（M16） | 精确数无断言（只有 p50≤5 µs、spin<15%） | 干净窗口下断言 `p50 < 1 µs`、`p99 < 5 µs`、`spin_pct < 10`；不干净时 `[skip]` 并计数 |
| C13 | fault matrix 20431 checks（M21） | 计数会变，文档三处不一致 | 测试断言 `checks >= 20000`，并把实际计数写进台账（`measured.json`） |
| C14 | CDR 7.56/9.0 GB/s（M23） | 只打印 | 断言 1 KB 编码 ≥ 3 GB/s、解码 ≥ 3 GB/s（留 2× 余量防机器漂移） |
| C15 | 44 个公开头（H3） | 今天已 63 | 把数字从文档删掉，只留命令；或 `check_headers.sh` 输出由 `check_docs.py` 读入 |
| C16 | Jetson 72/72（S1） | 手抄 | 每次跑批产出 `verify/jetson.json`（用例数/通过数/耗时/快照哈希），由 `check_measured` 校验 |
| C17 | Jetson 80/80（S2） | 同上，且与 S1 冲突 | 同 C16，一个架构只允许一个当前快照 |
| C18 | RK3588 61/62（S3） | 手抄 + 已知红 | 同 C16，并显式记录 known-fail 列表与其理由 |
| C19 | 30 min soak（S4） | 一次跑批 | `soak_test` 的判据进 ctest 阻断位（RSS/fd/p99 三条），失败即红 |
| C20 | 72 h 15 h 全绿（S5） | 进行中 + CSV 错位 | 跑完出报告；`tools/check_soak.py` 校验 5 条不变量；报告里带 CSV 的列 schema 校验 |
| C21 | TSan 0 报告（S8） | 一次跑批；日志不解析 | CI 里 `grep -E "WARNING: ThreadSanitizer|runtime error"`，命中即红；报告产物入库并记哈希 |

**优先级**：C1、C3、C4、C15 先做——它们分别对应"产品主张的跨架构证据"、
"README 里最显眼的性能数"、"跨架构总称"、"已经错了的头条计数"。

---

## 8. D 类清单：8 条没有支撑（或已被反证）

| # | 对应 | 声明 | 出处 | 为什么是 D | 建议 |
|---:|---|---|---|---|---|
| D1 | H1 | "**80/80 通过**、268.12 s" | [README](../README.md#L13)、[00-index §4](00-index.md#L152) | 今天 `ctest -N` = 92；`-Werror` 构建失败；降级后 4 红。声明与仓库自己的复现命令矛盾 | 删掉所有"当前值"，只留命令；或加一个 `tools/check_status.py` 在 CI 里核对文档里的数 |
| D2 | H2 | "**零 warning**" | [README](../README.md#L13) | 构建在 `gap_f_test.cc:134` 因 `-Werror=unused-result` 失败 | 修那一行（`const ssize_t n = ::write(...); (void)n;` 或 `-Wno-error=unused-result` 只给该文件），再重跑 |
| D3 | P4 | "**过载时的预算隔离**" | [README](../README.md#L26) | 无任何测试；`budget.h` 只做静态算术；文档自己写"未实测" | 造一个双 pipeline 过载实验：A 组件 WCET 超 3×，看 B 的 p99 与队列是否不变；写进 `M-ROB-05` |
| D4 | P5 | "**延迟收敛而非无界增长**" | [README](../README.md#L26) | `M-ROB-05` 无记录；F09 只测"迟到上升→降级"，不测"另一条链路有界" | 同 D3；并给"过载 60 s 后队列深度不再增长"的断言 |
| D5 | P6 | "**静默失效率 0**" | [10 §12](10-verification.md#L268) | 无测量；[52](52-fault-matrix.md) 列出 F02/F04/F08 三条静默损坏 | 要么关掉三个洞（integrity + auth + clock health 接进产品），再测 `M-ROB-03=0`；要么把"对外承诺"改成"已知 3 个边界 + 各自计数器" |
| D6 | H8 | "台账 **PASS ⇒ 已验证**"（隐含口径） | [README](../README.md#L294)、[39](39-metrics-ledger.md) | 47 条 PASS 里 28 条被校验器标 `profile NOT met (blocking condition deltas)`；PASS 只表示"这次量到了" | `measured.json` 加 `profile_met: true/false`；`PASS` 只给 `profile_met=true`，其余记 `PASS-AS-MEASURED` |
| D7 | S6 | "MTBF **≥ 2000 h**" | [10 §12](10-verification.md#L265) | 从未测过，也无测量点 | 从"对外承诺"移到"目标"；或记 `UNMEASURED` 并写清测量方法（现场里程 / 加速寿命） |
| D8 | M26 | "固定大小 chunk 池 + 无动态分配 = **结构上不存在碎片**……**不可能产生碎片**" | [10 §8.1](10-verification.md#L190) | 句子里的机制在当前代码里**不存在**：`include/keel/` 没有 chunk 池，代码块里的 `pool.free_count()` / `pool.capacity()` 也没有对应实现；[12 §10.3](12-audit.md#L304) 已把"引用计数池"整节判为废弃。结论（ring 定长槽不产生碎片）也许仍成立，但这句话写的是另一个机制，且没有测试 | 改写成当前机制（定长槽 + 段内偏移），并给出"长稳后 `RequiredBytes` 不变、无分配失败"的判据；否则删掉 |

**必须立刻处理的**：D1、D2（头条真假）、D3/D4（两条产品主张之一没有证据）、
D5（对外承诺与自己的故障矩阵冲突）。D6/D7 是把"目标"写成"已完成"，属于口径问题，
但会持续误导。

### 8.1 附：文档之间的直接矛盾（不是 D，但同源）

| 声明 A | 声明 B | 现状 |
|---|---|---|
| [15 §6](15-datapath-spec.md#L265)："崩溃恢复 **未实现**" | [26 §SIGKILL](26-loan.md#L150)："写者身份 + 死亡检测 + CAS 接管，`reclaimed=1`" | B 有测试（今天红）；A 从未同步。[26](26-loan.md#L191) 自己写了"15 §6 尚未同步"，但没改 |
| [18 G5](18-open-problems.md#L79)："SIGKILL 后的段清理……**缺自动化用例**" | `loan_xproc_test` [3] 就是那个用例 | 18 写于 12-15，26 的修复在 12-15 晚；18 未回填 |
| [12 §12.6](12-audit.md#L433)："LET 设计成立，**未实测**；预算隔离**未实测**" | [README §3](../README.md#L25)："两条产品主张" | 12 是"保留原文、不改判"的历史审计；但 README 没有指向这条限定 |
| [00-index](00-index.md#L3)："部分验证" | 多篇文档状态"已验证" | 索引口径本身允许（文档级），但 README 头条是项目级；两级混读会得到相反结论 |

---

## 9. 「已验证」在这个仓库里的实际含义

把 55 条声明按证据形态摊开后，"已验证"实际至少有五种用法，而且它们在同一份
README 里混用：

1. **"有人跑过一次，并把数字抄进了 md / measured.json。"**
   这是 C 类 21 条的全部含义。最有说服力的样本是 738×→772.88×：
   数变了，`measured.json` 里的 `S-LOAN-ARM` 还是旧的，`loan_test` 照样绿。
2. **"有测试文件。"**
   `let_test` 有 100+ 断言，但没有一条断言"跨架构指纹"；`phase_test` 有 p50/p99 的
   粗阈值，但没有断言文档里那三个精确数。
3. **"有断言，但不一定在跑 / 今天还红。"**
   `xproc.sh` 的 9 个用例不在 ctest；`yaml_test` 与 `loan_xproc_test` 今天确定红；
   `cli_test` 曾经红过 2 项（[75](75-audit-orphans.md)）；`lat_1mb` 今天起不来。
   A 类 22 条里已经有 2 条是红的——**"有测试"与"测试通过"是两个状态**。
4. **"文档之间互相引用，形成闭环。"**
   README → docs/26 → `measured.json` → README。闭环里没有"今天重跑"这一环，
   所以闭环可以整体过期而没有任何一环报警。
5. **"条件降级后的 PASS。"**
   28/47 条 PASS 是 `as-measured`：机器不是隔离核、没有 `SCHED_FIFO`、负载 1.8、
   共享 VM。台账诚实地标了 `conditions_delta`，但 README 引用时只看 `verdict`。

**一句话**：在这个仓库里，"已验证"≈**"曾经有人在某台机器上跑过一次，并把结果写进了
文档或台账"**，而不是"有回归测试守着这条主张、且今天仍然成立"。
最接近后者的是 A 类的 22 条（尤其 `static_assert` 钉住的 IDL 哈希、512/512 的位翻转、
2000 条的跨进程读），但它们只覆盖断言到的那一小块，且**今天有 2 条红**。

**根因不是"有人撒谎"**，是三个结构性缺失：
- **没有 revision**：无 git，任何声明都无法绑定到"哪棵树"，只能绑到"哪一天"；
- **没有"声明 → 测试"的映射**：`docs/` 与 `tests/` 之间只有人肉引用，
  改代码不会让文档红，改文档也不会让测试红；
- **没有跨架构/跨机器的比对器**：七组"跨架构一致"全靠两次人工跑。

---

## 10. 本次复现记录（2026-12-17，x86 `172.30.2.34`）

推送与构建：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-audv -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-audv -InRepo -Command "bash scripts/build_linux.sh --clean --jobs 16"
```

（`scripts/remote.ps1` / `remote.sh` 未改动。）

### 10.1 头条声明：数与构建

```text
$ ctest --test-dir build/linux -N | tail -3
  Test #92: keel_someip_self
Total Tests: 92

$ bash scripts/build_linux.sh --clean --jobs 16
/tmp/keel-audv/tests/gap_f_test.cc:134:26: error: ignoring return value of
  'ssize_t write(int, const void*, size_t)' declared with attribute 'warn_unused_result'
  [-Werror=unused-result]
cc1plus: all warnings being treated as errors
gmake: *** [Makefile:101：all] 错误 2
[FAIL] 编译失败
```

### 10.2 把那条 warning 降级后重跑（只影响一个文件，不改源码）

```text
$ cmake -S . -B build/audit -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_CXX_FLAGS='-Wno-error=unused-result'
$ cmake --build build/audit -j 16 && ctest --test-dir build/audit -j 4
96% tests passed, 4 tests failed out of 92
The following tests FAILED:
    7 - loan_test (Failed)
    9 - loan_xproc_test (Failed)
   16 - lat_1mb (Failed)
   44 - yaml_test (Failed)
Total Test time (real) = 152.71 sec
```

单跑定位：

```text
$ ./loan_test                       → 1042/1042 checks passed（单跑绿；并行全量时红，原因未定位，按 flaky 记）
$ ./loan_xproc_test        (×2)     → 61/62，两次同一断言红：
    FAIL [sigkill] tests/loan_xproc_test.cc:1085
      mark == ((latest << 1) | 1)   (slot mark=0x0, expected 0x3)
$ ./yaml_test                       → 386 项里 2 项红：
    [FAIL] tests/yaml_test.cc:1000 期望出现含 "设计稿" 的错误
    [FAIL] tests/yaml_test.cc:1001 含 "transport" 的错误列号是 12，期望 1
    实际：第 2 行第 12 列: "transport" 期望 shm|udp 或映射（kind/bind/peer）
$ ./lat_1mb --plan smoke            → [reader] layout mismatch → 起不来
```

### 10.3 三个校验器与头文件

```text
$ python3 tools/check_docs.py .     → OK
$ python3 tools/check_metrics.py .  → OK  31 metrics, 23 head-to-head, 31 referenced in docs
$ python3 tools/check_measured.py . → OK  measured.json satisfies schema 2 …
    records: 61 measurements (29 PASS / 8 FAIL / 24 UNMEASURED)
           + 20 supporting (18 PASS / 2 FAIL / 0 UNMEASURED)
    WARN 28 条：PASS as-measured, but profile NOT met (blocking condition deltas)
$ bash scripts/check_headers.sh      → OK: 63 个公开头文件全部自包含可编译（g++）
```

### 10.4 数已漂的两个样本

```text
$ ./loan_test          # [8] Loan vs Publish
    1 MB   publish= 48979.8 ns  loan= 63.4 ns  ratio=772.88x     # 文档：738×
$ ./fault_matrix_test  # ctest 19.39 s 通过；文档 52 记 20431 checks，
                       # 文档 69 记 20412，文档 70 记 20316
```

---

## 11. 最小修复集（按"能否恢复可信度"排序）

1. **让头条可复现**：修 `gap_f_test.cc:134`、`yaml_test.cc:1000`、
   `loan_xproc_test.cc:1085`（或它们对应的实现），把 `80/80` 换成"以 ctest 汇总行为准",
   并加一个 CI 步骤把实际计数写回 README 的占位符。
2. **把 C 类里最显眼的四条钉住**：LET 指纹（C1）、Loan 比值（C3）、
   跨架构比对器（C4）、头文件计数（C15）。
3. **给 PASS 分级**：`profile_met` 字段 + README 引用 `verdict` 时同时引用它。
4. **给产品主张补实验**：预算隔离（D3/D4）与静默失效率（D5）——这两条不是"补测试"，
   是"补实验设计"，应该单独立项，而不是继续写在 README 的"只主张两件事"里。
5. **把"对外承诺"表拆成"目标 / 已测 / 已知边界"三列**，MTBF 与静默失效率移出"承诺"。

---

## 12. 本次审计的边界

- **只读**：没有改任何源码/测试/脚本/其它文档；远端只建了 `build/`。
- **没有覆盖**：`fuzz_*` 的崩溃数、`replay`/`recorder` 的时序、`rtps`/`gateway` 的
  字节级断言、`supervisor` 的配置层——这些声明同样值得按 A/B/C/D 过一遍，
  但本次以"产品主张 + 头条 + 跨架构"为主。
- **`lat_1mb` 的失败未定性**：`[reader] layout mismatch` 可能是共享 `/dev/shm` 里的
  残留段（机器上确实有别的 agent 的 `keel.ch.soak_4_*`），也可能是真的布局分叉。
  本次只记"今天起不来"，不归因。
- **本文件没有进 [00-index](00-index.md) 的表**：审计任务要求只写本文件；
  按索引 §5 的维护规则，交付方需要另开一次改动加一行。
