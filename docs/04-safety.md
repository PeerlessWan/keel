# 04 · 安全设计

> 平台：Linux（x86-64 / aarch64）。验证状态：未验证。最后同步：2026-12-15。

> 本篇同时覆盖**功能安全（ISO 26262）**、**预期功能安全（ISO 21448）**、**信息安全（ISO/SAE 21434 / UN R155/R156）**与**确定性执行**。
> 内容基于 2026-12 的公开资料核实，标准条文以二手交叉验证为主 —— 正式发布前须由标准部门用付费原文校对条号。

---

## 1. 先定位：中间件在安全论证中是什么

这是最重要的一节。定位错了，后面全是白工。

### 1.1 中间件是 SEooC，不是 Item

按 **ISO 26262-10 Clause 9（Safety Element out of Context）**，中间件作为**脱离具体车型开发的安全元素**，其交付物是：

- **ASR（Assumed Safety Requirements）**：假定上层会提出的安全需求
- **AoU（Assumptions of Use）**：假定集成方会满足的使用条件

集成方（OEM/Tier-1）必须验证 ASR 被系统级需求覆盖、AoU 在目标系统中成立，并完成 Item 级集成测试与安全论证。

### 1.2 「已认证」到底意味着什么

业界宣传中的"ASIL D 认证"全部属于**产品级 SEooC 认证包**，**没有一个是整车 Item 级达标**：

| 产品 | 机构 | 等级 | 性质 |
|---|---|---|---|
| RTI Connext Cert | TÜV SÜD | ASIL D | platform-independent，换 OS/网络无需重认证 |
| QNX OS for Safety | TÜV Rheinland | ASIL D + SIL 3 | 预认证 OS（配套 Filesystem 为 ASIL B） |
| eProsima Safe DDS | — | ASIL D | 与 Fast DDS **代码库不共享**，为安全从零设计 |
| Vector MICROSAR Classic Safe | exida | ASIL D | 含 memory FFI、WCET 上界分析方法、多核隔离模块 |
| 东软睿驰 NeuSAR cCore / aCore | — | ASIL D / ASIL B | CP 与 AP 两条线 |
| 普华 灵智 CP | TÜV Rheinland | ASIL D | OS、WdgM、E2EL、Crc、NvM 等模块 |
| Red Hat In-Vehicle OS | exida | ASIL B（SEooC） | 混合关键性 FFI，带完整 AoU 文档 |

**正确表述**：*"Keel 可作为 SEooC 支持 ASIL-B/D 项目的开发"*，而不是"Keel 是 ASIL D 产品"。

**反面证据**：主流 ROS 2 中间件（Fast DDS / CycloneDDS 开源版 / rmw）**没有任何 ISO 26262 认证**。eProsima 的策略是另起炉灶做 Safe DDS、不与 Fast DDS 共享代码库 —— 这本身说明开源 ROS 2 栈不能直接用于 ASIL 项目。

### 1.3 标准地图：不是一条线，是三层栈

```
ISO 26262  ──► 故障引起的危害（malfunctioning behavior）
ISO 21448  ──► 功能不足 / 合理可预见误用引起的危害（functional insufficiency）
ISO/PAS 8800 ─► AI 元素的安全性
ISO/TS 5083 ──► 自动驾驶系统安全设计 / 验证 / 安全论证
ISO/SAE 21434 ► 网络安全（威胁可利用性，与上面正交）
```

**重要澄清**：ISO 26262 与 ISO 21448 **没有合并计划**。ISO 26262 第三版（DIS 已于 2026-10 分发，预计 2027–2029 发布）的方向是**加强两者衔接**，不是合并。任何"二合一标准"的说法都是误读。

---

## 2. 功能安全设计

### 2.1 混合 ASIL 共宿：默认按最高等级处理

**ISO 26262-6:2018 §7.4.10** 的硬规定：

> 若嵌入式软件包含不同 ASIL 的组件，或安全相关与非安全相关组件共存，则**全部软件须按最高 ASIL 处理**，除非满足 ISO 26262-9:2011 Cl.6 的共存准则。

这条规则的实际含义：**如果你在同一个中间件里跑 ASIL-B 的控制逻辑和 QM 的感知，默认你整个中间件都要按 ASIL-B 开发** —— 除非你能用 FFI 论证证明二者互不干扰。

而 **AUTOSAR 官方自己承认**（`AUTOSAR_EXP_FunctionalSafetyMeasures`）：

> "The implementation of task-level partitioning is **not mandatory** for AUTOSAR OS… Freedom from Interference within the OS-Application may be therefore **not supported**."
>
> "**No Basic Software Partitioning.** The current specification of the Basic Software **does not specify memory partitioning for Basic Software Components with different ASIL ratings from different suppliers**."

**结论**：**FFI 论证责任落在中间件供应商身上**，不能靠"AUTOSAR 合规"搪塞。这是 Keel 的安全架构必须自己解决的问题。

### 2.2 ASIL 分解

按 **ISO 26262-9:2018 Cl.5**，允许的分解组合：

| 安全目标 | 元素 1 | 元素 2 |
|---|---|---|
| D | C(D) | A(D) |
| D | B(D) | B(D) |
| D | D | QM |
| C | B(C) | A(C) |
| B | A(B) | A(B) |

`ASIL X(Y)` 的含义：元素按 **X** 级要求开发（针对随机硬件故障），但作为 **Y** 级目标的一部分，**系统性故障流程严格度仍按 Y 执行**。

**分解的三个硬前提**（缺一不可）：

1. **充分独立性** —— 必须做 DFA（Dependent Failure Analysis）论证，不能只是"拆成两个模块"
2. **需求完整覆盖** —— 分解后不能有覆盖缺口
3. **不降低 FFI 要求** —— "Irrespective of a potential decomposition, freedom from interference must always be ensured."

> 工程现实：分解很少能真正省成本。两个 ASIL-B 元素往往比一个 ASIL-D 元素更贵（要做两套论证 + DFA）。**建议：v1 不做分解，把中间件整体按目标 ASIL 设计，用 FFI 把 QM 部分隔离出去。**

### 2.3 FFI 三个维度

**定义**：两个元素之间不存在可能导致违反安全要求的级联失效。

| 维度 | 威胁 | Keel 的机制 |
|---|---|---|
| **空间（Memory）** | 野指针、越界、use-after-free、分配器 DoS | 进程边界（MMU）；SHM 段单向只读映射；chunk 边界校验；池耗尽返回错误而非崩溃 |
| **时间（Timing）** | 高优先级饥饿、CPU 独占、死锁、WCET 超限 | 分区调度 + 执行预算；deadline 监控；看门狗；无锁 RT 路径 |
| **信息交换（Communication）** | 伪造、丢失、重复、乱序、延迟、伪装源 | E2E 保护（CRC + counter + DataID + timeout）；DataID 全局唯一；传输层 ACL |

**验收方法**（可写进测试用例）：

- 空间：QM 分区向 ASIL 分区写入 → **必须触发 MPU/MMU fault**，而不是静默损坏
- 时间：注入一个跑飞的 QM 任务 → ASIL 任务 P99.9 延迟劣化 **< 5%**
- 通信：注入位翻转 / 丢帧 / 重放 / 乱序 / 伪造源，**全部检出并上报**

### 2.4 E2E 保护

#### 2.4.1 不是可选项

即便传输层有 CRC（以太网 FCS、TCP 校验和），**E2E 仍然必需**，因为：

- 校验和只覆盖链路层，不覆盖**端到端**（中间节点的内存错误、软件 bug 不会被链路 CRC 发现）
- 不检测**重复、丢失、乱序、超时** —— 而这些正是 FFI 通信维度要防的
- 不提供**数据身份**（DataID），无法防伪装

#### 2.4.2 Profile 选择

AUTOSAR E2E Profile 全集：`1, 2, 4, 5, 6, 7, 8, 11, 22, 44` + 方法类变体 `4m, 7m, 8m, 44m`。

| Profile | CRC | Counter | DataID | 头部 | 载荷 | 适用 |
|---|---|---|---|---|---|---|
| **P1** | CRC-8-SAE J1850 | 4 bit | 16 bit | 1 B | ≤ 30 B | 经典 CAN 8 字节报文 |
| **P4** | CRC-32 | 16 bit | 32 bit | 96 bit | 变长 | 以太网/FlexRay 大报文，低开销 |
| **P4m** | CRC-32 | 16 bit | 32 bit + msgType + sourceId | 128 bit | 变长 | Method 调用（请求/响应） |
| **P5** | CRC-16/CCITT | 8 bit | 16 bit（隐式） | 24 bit | **定长** | 定长传感器数据，资源受限 |
| **P7** | CRC-64 | 32 bit | 32 bit | 160 bit | 变长 | 高可靠长周期报文。**不建议用于 > 64 KB 载荷**——CRC 成本会压垮延迟目标，见 §2.4.5 |
| **P11** | CRC-8-SAE J1850 | 4 bit | 12/16 bit | 1 B | ≤ 30 B | **P1 的总线兼容升级版**，新项目首选 |
| **P22** | CRC-8 | 4 bit | 预配置列表 | 16 bit | 短 | 多数据流复用同一通道 |

**Keel 的选择**：

| 通道类型 | Profile | 理由 |
|---|---|---|
| 控制指令（小、高频、不可丢） | **P11** | 与 P1 总线兼容，接收端行为更严格，新项目首选 |
| 感知结果（中大、变长） | **P4** | 开销低，覆盖完整 |
| 图像 / 点云（大） | **不用 P7** | 改用**语义层 P4 + 载荷层 CRC-32C 硬件校验**，见 §2.4.5 |
| 服务调用 | **P4m** | 唯一支持 Method 语义的变体 |

#### 2.4.3 E2E 库不做、必须中间件补的四件事

AUTOSAR 官方文档明确承认的能力边界：

> "If one of the method requests is **not invoked periodically**, then some communication failure modes (**loss, delay**) may **not be detected**."
>
> "As the defined E2E protection mechanisms assume **no a priori knowledge at the server about the client** (N:1 communication), communication failure modes (**repetition, insertion**) which are **client specific** may **not be detected**."

因此 Keel 必须补齐：

1. **超时 / 死线监控** —— E2E 库只做样本级校验与状态机，**超时不在其职责内**
2. **N:1 场景的 per-client 计数器状态** —— E2E 库假设 1:1
3. **DataID 全局唯一性治理** —— 冲突 = 伪装检测静默失效；两端 `DataIDMode` 不一致会静默误判
4. **E2E 失败 → 诊断 DTC + 降级策略的联动** —— 连续 N 次 CRC 错 → 上报 DTC → 触发降级

#### 2.4.4 配置即安全数据

E2E 的配置（DataID、Profile、DataIDMode、阈值参数）**属于安全相关数据**，必须：

- 纳入配置管理与版本控制
- 有**跨端一致性校验**（加载期比对发布端与订阅端的 DataID/Profile/Mode，不一致拒绝启动）
- 变更需走影响分析
- 进入软件版本标识（RXSWIN）

#### 2.4.5 大载荷：E2E 与零拷贝的冲突（必须显式取舍）

这是一个**必然发生**的架构冲突，早期版本没写清楚，补在这里。

**冲突**：零拷贝把"读载荷"的成本从发布方转移给了消费方；而 E2E 校验恰恰要求**完整读一遍载荷**才能算 CRC。

**代价是可计算的**：

| 校验方式 | 1 MB 耗时 | 与 M-LAT-03 的 15 µs 目标相比 |
|---|---|---|
| CRC-64 软件（P7，约 1.5 GB/s） | ≈ 670 µs | 45× |
| CRC-32C 硬件加速（10–20 GB/s） | 50–100 µs | 3–7× |
| 不校验载荷 | 0 | 达标，但安全论证不成立 |

**结论：P7 不适合大载荷。** 任何宣称"1 MB 帧 15 µs 且全载荷 E2E"的方案，二者必有一项是假的。

**Keel 的分层方案**：

| 层 | 覆盖 | Profile / 算法 | 成本 |
|---|---|---|---|
| **语义层** | 控制字段、元数据、时间戳、序号、源身份 | **P11**（小报文）/ **P4**（变长） | < 1 µs |
| **载荷层** | 图像、点云的全部字节 | **CRC-32C + SSE4.2 / ARMv8 硬件指令** | ≈ 50 µs/MB |

载荷层校验的执行方式：

- **发布时增量计算**：生产者在写 buffer 的过程中顺带算（可与业务写入重叠）
- **消费时校验**：与业务读取同一遍遍历，不额外增加一次内存扫描
- **超时即失败**：校验未在声明时间内完成，视为该帧不可用，走缺数据路径

对延迟指标的影响：大帧延迟必须**拆成两个指标**——`M-LAT-03`（无校验）与 `M-LAT-08`（含载荷校验）。二者都要报，只报前者等于隐瞒成本。

---

### 2.5 时间维度的 FFI：预算与隔离

（调度机制见 [03-runtime §4](03-runtime.md)，此处只讲安全论证要求。）

**三条必须同时具备**：

1. **分区**：不同关键等级的 pipeline 有独立的执行预算（`SCHED_DEADLINE` 带宽或分区调度表）
2. **预算超限可见**：超预算必须产生**可观测的违约事件**，不能静默降级
3. **端到端 deadline 监控**：链级的，不是 per-message 的

第 3 条是开源栈的真空地带 —— ROS 2 只有 per-message deadline，**没有链级预算传播**。这正是 Keel 的差异化点之一。

### 2.6 Rust 在安全论证中的位置

这是 2026 年必须回答的问题，因为 Rust 已具备**工具资格**，但生态仍不完整。

**已具备的**：

| 项 | 状态 |
|---|---|
| 合格编译器 | **Ferrocene**（Ferrous Systems）经 TÜV SÜD 认证，可用于 ISO 26262 **ASIL D**、IEC 61508 SIL 3、IEC 62304 Class C |
| 认证 core 子集 | 仅到 **ISO 26262 ASIL B** / IEC 61508 SIL 2 |
| 车规 MCU 支持 | HighTec 提供 TriCore / Arm 的合格 Rust 编译器；QNX SDP 8.0 已支持 Ferrocene |

**仍缺的**（Rust 官方 2026-01 自述）：

- 没有 MATLAB/Simulink 的 Rust 代码生成
- 没有 OSEK / AUTOSAR Classic 兼容、且一等支持 Rust 的 RTOS
- 工具资格 ≠ 应用合格：**MC/DC 覆盖率工具链仍在成熟**

**Keel 的策略**：

| 场景 | 语言 | 依据 |
|---|---|---|
| QM 组件 | **Rust 优先** | 内存安全降低 FFI 论证负担，且无认证压力 |
| ASIL-B 组件 | Rust 可用 | 认证 core 子集覆盖 ASIL B；需 `no_std` + Ferrocene + `unsafe` 逐条论证 |
| ASIL-D 组件 | **C++17 默认** | C++ 的车规工具链、MISRA/AUTOSAR 指南、MC/DC 工具链成熟度显著领先 |

**Rust 的真实优势（不是"更安全"这种空话）**：

空间 FFI 的三类威胁 —— use-after-free、缓冲区溢出、重复释放 —— 在 Rust 中**由类型系统消除**，不需要靠静态分析去证明。对"混合关键性共宿"这类架构，论证工作量能实质下降。

**但两条铁律不变**：

1. **`unsafe` 代码按最高 ASIL 处理** —— 类型系统的保证在 `unsafe` 块内失效，与 C++ 同等对待
2. **编译器合格 ≠ 代码合格** —— 仍需 WCET 分析、覆盖度、需求追溯，一条都不能少

---

## 3. SOTIF：把中间件写成「接口契约」，不是「合规声明」

### 3.1 因果链

```
触发条件（Triggering Conditions）
    ↓
性能局限（Performance Limitations）
    ↓
危害行为（Hazardous Behavior）   ← 无对策则发生
    ↓
不合理风险（Unreasonable Risk）
```

**ISO 21448:2022 §4.4.3** 要求：为达成 SOTIF，必须描述不同系统（硬件与软件）之间的**接口**；每个系统的**边界**都要被仔细评估。这被定义为"SOTIF-relevant generic element"。

中间件正是这样一个通用元素。

### 3.2 中间件的性能局限如何映射到 SOTIF

| 中间件行为 | SOTIF 概念 | 触发条件示例 |
|---|---|---|
| 端到端延迟 P99 超标 | performance insufficiency | 网络拥塞、CPU 抢占、内存回收 |
| 抖动导致融合时间窗错配 | performance insufficiency | 混合关键性负载、TSN 配置失配 |
| 时间戳错误 / 时钟失步 | performance insufficiency | GM 切换、GNSS 失锁、PTP 报文丢失 |
| 消息丢失 / 重复 / 乱序 | performance insufficiency | 缓冲区溢出、QoS 配置错误 |
| 降级策略设计不足 | specification insufficiency（车辆级） | ODD 边界外场景 |

### 3.3 正确的措辞

**不要写**："本中间件满足 ISO 21448。"

**应该写**："Keel 为 ISO 21448 活动提供**可测量的性能包络与失效可观测性** —— 延迟/抖动/时间戳误差/丢包率的运行时可观测，加上触发条件上报接口 —— 使上层 SOTIF 分析能把 Keel 作为**已刻画性能局限的通用元素**纳入论证。"

**依据**：exida 的 SOTIF 评估报告明确评审"性能不足与对策"项；且官方强调 SOTIF "**should not be defined and used in isolation**"，必须与 ISO 26262、21434 协同。

---

## 4. 确定性执行

### 4.1 硬约束清单

| 项 | 要求 | 理由 |
|---|---|---|
| 内存 | 启动后**零动态分配**；固定池 + placement new；`mlockall` | WCET 可分析；避免缺页 |
| 异常 | `-fno-exceptions` | 展开路径的 WCET 不可分析，且 unwind 表膨胀代码 |
| RTTI | `-fno-rtti` | 同上 |
| 递归 | 禁用，或深度可静态证明 | 循环上界 |
| 循环 | 所有循环有可证明上界 | aiT 需要循环注解 |
| 间接调用 | 虚函数/函数指针目标静态可解析（优先模板/CRTP） | 间接调用目标确定 |
| 锁 | 全部 PI mutex；或 lock-free 且**无自旋等待** | RT 上自旋会活锁 |
| 栈 | `-fstack-usage` + 链接期栈分析；显式声明栈大小 | 溢出不可预测 |
| 日志 | 有界、无阻塞、无分配；生产构建可全关 | 日志是最常见抖动源 |
| 时间 | 只用 `CLOCK_MONOTONIC_RAW`；禁止 `gettimeofday` | NTP 跳变破坏超时逻辑 |

### 4.2 一个必须知道的坑：`mlockall` 不等于没有缺页

`mlockall(MCL_CURRENT | MCL_FUTURE)` 保证页常驻 RAM，但**不阻止 minor page fault**：

- **COW（写时复制）**：fork 之后的首次写入
- **THP 拆分**：透明大页被拆分时
- **页迁移 / 内存规整（compaction）**：可造成毫秒级停顿

**对策**：启动时**预热所有代码路径，包括错误分支和日志分支**。只跑一遍正常路径是不够的 —— 首次进入 `ResourceExhausted` 分支时机器的表现，才是真实的最坏情况。

### 4.3 WCET 分析方法：静态、测量、混合

| 方法 | 代表工具 | 性质 | 局限 |
|---|---|---|---|
| **纯静态** | aiT（AbsInt） | 分析二进制，覆盖所有输入与 cache/pipeline 状态，结论对所有执行有效 | 复杂 SoC（多级共享 cache、DDR 仲裁、NPU 抢带宽）上**极度悲观**，高估可达 10× |
| **纯测量** | 插桩计时 | 在目标硬件上测 | 只能得到 **high-water mark（历史最高值）**，**无法证明最坏情况**；插桩本身改变时序 |
| **混合** | RapiTime（Rapita） | 测量 + 路径分析 + infeasible path 标注 | 需要人工标注，成本高 |

**行业实践是三层法**（非标准强制，但在第三方评估中被接受）：

1. **架构层隔离**：CPU 隔离、cache 分区/锁定、内存带宽 QoS —— **先把不确定性源移走，比任何分析都有效**
2. **组件级静态分析**：对可分析的小块（算法内核、中断处理）用 aiT 求安全上界
3. **系统级混合分析 + 安全裕度**：对含 OS/驱动/DMA 的完整路径用 RapiTime 类方法测，加经验系数（常见 1.2–2.0，**系数来源必须在安全案例中论证**）

> Vector 的 ASIL D 认证明确包含"新引入的分析方法保证模块执行时间上界"，说明这套方法能被第三方评估接受。

---

## 5. 信息安全

### 5.1 ISO/SAE 21434:2021

2021-08 发布，取代 SAE J3061:2016，全文 **118 条** requirement/recommendation。

对中间件最直接的两章：

| 章 | 内容 | 要求数 |
|---|---|---|
| **Cl.9 概念阶段** | Item 定义（边界/功能/初步架构）→ TARA → 风险处理 → 网络安全目标/声明 → 网络安全概念 | 11 |
| **Cl.10 产品开发** | 网络安全规格 → 架构设计 → 集成与验证 | 11 |
| Cl.15 | TARA 方法：资产识别 → 威胁场景 → 影响等级 → 攻击路径 → 攻击可行性 → 风险值 | — |

**CAL（Cybersecurity Assurance Level）1–4** 类比 ASIL，但反映**攻击者能力**而非随机失效率，决定验证严格度（渗透测试深度等）。

### 5.2 对中间件的具体要求

| 要求域 | Keel 的机制 |
|---|---|
| 通信完整性/真实性 | SecOC（CAN）、TLS 1.3 / DTLS（以太网）、DDS Security（若走 DDS 后端） |
| 访问控制 | 最小权限 + RBAC：谁能发布/订阅哪个 channel；信任边界划分 |
| 密钥管理 | HSM/SHE 支撑的密钥存储与轮换；密钥不明文传输 |
| 安全启动 / 完整性 | Secure Boot、dm-verity/fs-verity、IPE（Linux 6.12 引入） |
| 诊断安全 | UDS 0x27 / 0x29 鉴权；写保护 |
| 审计与监控 | 安全事件日志、IDS/IDPS 接口、异常检测上报 |
| 供应链 | 与每个 Tier-N 的网络安全接口协议（CIA） |

### 5.3 UN R155 / R156 对架构的硬约束

**R155（网络安全）**：两层结构 —— **CSMS 体系认证** + **车辆网络安全型式认证（VTA）**。必须证明 CSMS 不是静态文件，各阶段有实际运行记录。

**R156（软件升级）**：

- **SUMS 认证是 VTA 的前提** —— 没有 SUMS 证书，技术服务机构不会开展目击实验
- **RXSWIN（法规软件识别码）已是强制要求**，需建立**可审计的 RXSWIN 登记册**，记录软件版本 ↔ 型式批准的对应关系
- 要求升级失败**回滚**且回滚后仍处于安全状态

**这对中间件的直接影响**：

| 法规要求 | 架构后果 | 可后期追加？ |
|---|---|---|
| RXSWIN 可查询 | 运行时必须能读出软件版本/配置版本（UDS DID 或服务接口） | 可，需预留 DID 空间 |
| 升级失败回滚 | A/B 分区 + 原子切换 + 回滚后满足安全状态 | **不可逆** |
| 升级包完整性 | 签名验证链，根密钥在 HSM/OTP | **不可逆** |
| 安全启动 | Boot ROM → bootloader → OS → 中间件 逐级验签 | **不可逆** |
| 访问控制/信任边界 | 进程/分区边界 = 安全边界 | **不可逆** |
| 安全事件日志 | 独立防篡改分区 + 单调计数器 | 半可逆 |

---

## 6. 时钟健康度：被标准遗漏、却被现实反复击中的一环

### 6.1 为什么必须自己做

IEEE 在 2026 年的产业报告中直言：

> "While 802.1AS is intended to achieve 1 µs sync end-to-end, **many implementations are 10x or 100x worse** than this over fewer hops — particularly automotive devices."
>
> "**Monitoring: performance and safety monitors of End Station clocks are largely outside the IEEE spec, yet critical** for us to understand system health."

**标准只规定"如何同步"，不规定"如何知道同步已经不可信"。**

### 6.2 Keel 的时钟健康度模型

| 监控项 | 阈值（示例） | 超限动作 |
|---|---|---|
| offset 漂移 | > 10 µs 持续 100 ms | 告警 |
| offset 漂移 | > 1 ms | **禁用跨传感器融合** |
| rate ratio | > 100 ppm | 告警 |
| GM 切换 / BMCA 重选 | 事件 | 记录 + 观察窗口 |
| sync 报文超时 | > 3 个 sync 周期 | 降级 |
| 距上次可信同步 | > 1000 ms | 时间戳标 `untrusted`，融合拒绝使用 |

**接口**：`Header.sync_quality_ppb` + `Header.sync_age_ms`（见 [03-runtime §5.3](03-runtime.md)），让上层能自行判断"这两个样本能不能融合"。

**验收**：拔掉 Grandmaster，系统必须在声明的 N ms 内进入降级状态并上报。

---

## 7. 可观测性：安全与信息安全共用的底座

把下面三件事**分成三套系统实现**是常见错误：

| 需求来源 | 需要对什么可观测 |
|---|---|
| ISO 26262 安全机制诊断覆盖 | deadline miss、budget overrun、E2E 错误、数据校验失败 |
| ISO/SAE 21434 运行监控 | 认证失败、权限越界、异常流量、配置篡改 |
| ISO 21448 运行阶段监控 | 性能包络偏离、时钟漂移、降级历史 |

三者对"事件 + 时间戳 + 上下文 + 防篡改"的需求高度重叠。**Keel 用同一条事件总线同时服务三方**，避免三套日志三套时序。

**硬要求**：日志有界、无阻塞、无分配、可关；安全事件写独立防篡改分区；计数器单调。

---

## 8. 「支持 ASIL-B/D 项目」必须做到的 10 条

这是**设计约束清单**，不是营销清单。每条都附验收方式。

| # | 要求 | 为什么 | 验收 |
|---|---|---|---|
| ① | **强制 SEooC 化**：显式输出 ASR + AoU，且**机器可校验**（不是 PDF，是可被集成方 CI 读的约束集：最大延迟、最大抖动、允许核数、必需内核配置、必需 MPU 配置、时间同步精度） | ISO 26262-10 Cl.9；所有已认证产品的实际交付形态 | 集成方能在 CI 中自动检查 AoU 是否满足 |
| ② | **时间 FFI**：分区调度 + 执行预算 + 端到端 deadline 三重机制，超限产生**可观测违约事件** | ISO 26262-6 表 3「恰当的调度属性」；E2E 库不做 deadline | 注入跑飞的 QM 任务，ASIL 任务 P99.9 劣化 < 5% |
| ③ | **空间 FFI**：不同 ASIL 组件在不同地址空间/分区；跨分区只走消息；SHM 单向只读或 SPSC | AUTOSAR 官方承认 BSW 无内存分区规范，责任在中间件 | QM 分区写 ASIL 分区 → 触发 MPU fault |
| ④ | **每条消息带身份 + 顺序 + 完整性 + 时效**：E2E 强制；外加超时与 per-client 计数 | PRS_E2EProtocol / SWS_CM 的官方局限声明 | 位翻转/丢帧/重放/乱序/伪装源全部检出 |
| ⑤ | **时间戳是「物理采样时刻」且带不确定度**：`t_capture` + `clock_domain_id` + `sync_age`；相机用曝光中心；提供 per-sensor offset 标定接口 | 「戳的时刻 ≠ 测量有效时刻」 | 两路异构传感器在同一物理事件上的偏差可测且 < 声明值 |
| ⑥ | **时钟健康度是一等公民**：可监控、可降级，而不是继续用坏时钟 | IEEE 明确端站时钟监控"largely outside the spec, yet critical" | 拔掉 GM，N ms 内进入已声明降级态 |
| ⑦ | **确定性执行环境**：静态内存 + 无异常 + 有界循环 + 无自旋 + 全 PI 锁 | ISO 26262-6 表 3；PREEMPT_RT 的 `kmalloc` 约束与 seqcount 活锁 | 关键路径可给出 WCET 上界；长压测无 page fault |
| ⑧ | **可量化性能包络 + 运行时违约可观测**：每 API/通道的延迟/抖动/吞吐/丢包率包络，并声明测试条件 | ISO 21448 §4.4.3 要求描述接口与边界 | 违约计数器可被诊断读取并映射到 DTC |
| ⑨ | **配置即安全数据**：E2E DataID、调度表、QoS、分区边界全部纳入配置管理与签名保护，版本进 RXSWIN | UN R156 要求软件版本与型式批准可追溯 | 任意配置变更可追溯到影响分析与回归记录 |
| ⑩ | **安全与信息安全共用可观测性底座** | 26262 / 21434 / 21448 三方需求高度重叠 | 单个事件同时满足三方证据需求 |

> 若只能保留 8 条，**②③④ 不可删** —— 它们是 FFI 与通信安全的骨架。

---

## 9. 会导致架构不可逆的决策

判断标准：后期修改代价 ≥ 重写，或会破坏已认证的证据链。

### 9.1 绝对不可逆（定错只能重来）

| # | 决策 | 为什么不可逆 | 定错的后果 |
|---|---|---|---|
| **1** | **隔离机制**：进程（MMU）/ 分区（MPU）/ 单地址空间 | 决定部署拓扑、IPC 机制、时序预算、内存开销 | 单地址空间后要加 FFI → 重写调度与内存管理；多进程后发现 IPC 延迟超标 → 无解 |
| **2** | **时间域与时间戳语义**：谁是 GM、几个时间域、消息头字段 | 消息头是**跨所有模块的 ABI** | 后期加 `t_capture` → 全链路 ABI 断裂 + E2E 长度重算 + 重新认证 |
| **3** | **E2E Profile 与 DataID 分配方案** | 决定头部大小、CRC 覆盖范围、最大载荷；DataID 是全局命名空间 | 后期 P1→P11 → 接收端行为变化；DataID 冲突 → 伪装检测静默失效 |
| **4** | **信任根与安全启动链**：SoC 的 Boot ROM / OTP / HSM 能力 | 熔丝烧了不能改 | 选了无 HSM/安全启动的 SoC → R155/R156 无法合规，只能换芯片 |
| **5** | **OTA 分区布局与回滚**：A/B、分区大小、引导切换 | 写死在 flash 分区表与 bootloader | 后期加 A/B → 容量不够，已售车辆无法升级 |
| **6** | **调度模型**：静态分区表 / 动态优先级 / EDF | 决定 WCET 分析方法与可调度性证明形式 | 换模型 → 所有任务优先级与预算重新分析，安全案例重写 |
| **7** | **是否依赖 TSN 保证** | 决定交换机/PHY 选型、拓扑、是否需要应用层缓冲 | 假设有 802.1Qbv → 实际不支持 → 只能加缓冲（增延迟）或改拓扑 |
| **8** | **API 的阻塞语义与内存所有权** | 是所有上层应用的编程契约 | 拷贝↔零拷贝切换 → 所有应用重写 + 生命周期 bug |

### 9.2 强不可逆（代价很高）

| # | 决策 |
|---|---|
| 9 | 异常 / RTTI 的启用策略（一旦有代码依赖异常，后期禁用要改所有错误处理路径） |
| 10 | 日志 / 追踪框架（替换会影响所有模块的时序特征，需重测 WCET） |
| 11 | 序列化格式（决定跨语言/跨版本兼容性与 WCET，影响 E2E 的 CRC 覆盖范围） |
| 12 | 单核 / 多核 / 多 SoC 的部署边界（影响 FFI 论证范围与 DFA 边界） |
| 13 | 是否支持运行时动态加载/插件（与"静态可分析"直接冲突） |

### 9.3 可后期调整（不必早期过度设计）

具体 QoS 参数、日志级别、DTC 编码、E2E 状态机阈值、线程优先级数值、加密算法套件。

> **评审建议**：1–8 项在 P0 阶段用一页纸定死并签字；9–13 项在 P1 冻结；其余留给配置。任何在 P1 之后提出的"能不能加个……"，先问"会不会动到 1–8"。

---

## 10. 能力边界：主动披露

写清边界比宣称全覆盖更可信，也是功能安全评审的实际期望。AUTOSAR 自己就公开承认了三处局限。

### 10.1 Keel 明确**不做**的安全承诺

| 不做 | 原因 | 补偿机制 |
|---|---|---|
| 不承诺 µs 级硬实时（< 10 µs） | Linux 用户态在 ARM SoC 上 worst-case 抖动可达数百 µs，来源是内存层次争用而非调度器 | 明确目标区间 100 µs–10 ms；µs 级闭环交给 MCU + RTOS |
| 不承诺跨平台一致的延迟数字 | 抖动强依赖 SoC、内存带宽、散热、负载 | 性能包络必须标注平台与测试条件；`keel-bench` 随包提供，用户自测 |
| 不提供 Item 级 ASIL 达标 | 中间件是 SEooC | 提供 ASR/AoU + 安全手册 + 证据包 |
| 不检测 N:1 场景的 per-client 重复/插入 | 底层 E2E 库的固有限制 | 中间件层补 per-client 计数器状态（见 §2.4.3） |
| 不保证跨 RMW/跨协议互通 | 与 ROS 2 官方口径一致：不保证所有情形可通信 | 跨域只经显式 Bridge，且 Bridge 做类型与 QoS 转换校验 |
| 不做 AI 模型安全性 | 属 ISO/PAS 8800 范畴 | 提供输入输出数据的可观测性与版本追溯 |

### 10.2 未核实事项（发布前需人工确认）

- ISO 26262 第三版的**确切发布日期**（DIS 2026-10 已确认，FDIS 与出版时间无公开确定信息；各方给出 2027/2028/2029 三种说法）
- E2E **Profile 8 / 44** 的字段级定义（本次仅核实其存在，未取得原文）
- E2E P5 "+120 bit"、P11/P22 "+112 bit" 的长度配置规则（疑为特定配置工具行为，非规范要求）
- ISO 21448 修订版内容（仅知处于 WD 阶段，项目号 93071）
- ISO/SAE 21434 是否有第二版计划（未检索到工作项）