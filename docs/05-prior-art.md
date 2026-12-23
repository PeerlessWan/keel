# 05 · 竞品与定位

> 平台：Linux（x86-64 / aarch64）。验证状态：未验证。最后同步：2026-12-15。

> 数据核实时间：2026-12-15。版本号均取自官方发行页 / 官方文档 / 仓库，不凭记忆。
> 标注：✅ 一手来源支撑 ｜ ⚠️ 二手或存疑（见 §10）

---

## 1. ROS 2：生态最强，但默认路径不是为 L4 设计的

### 1.1 版本事实

| 项 | 事实 |
|---|---|
| 最新 LTS | **Lyrical Luth**（2026-05 发布，支持至 2031-05） |
| Rolling | Rolling Ridley；下一 LTS 为 Makoa Mata-mata（2027-05） |
| 在役 LTS | Humble（2027-05 EOL）、Jazzy（2029-05 EOL）、Lyrical（2031-05 EOL） |
| 默认 RMW | **仍是 `rmw_fastrtps_cpp`** —— 2026-04 的 RMW freeze 讨论中明确本周期不换默认 |
| Tier 1 中间件 | Fast DDS 3.6.x / Cyclone DDS 11.0.x / Connext 7.7.0 / **Zenoh 1.8.0**（Tier 1 但非默认） |
| 语言基线 | C++20 / Python 3.12–3.14 |
| Tier 1 平台 | Ubuntu 26.04；Windows 11。**Ubuntu 24.04 已降为 Tier 3** |

来源：[Release-Lyrical-Luth](https://docs.ros.org/en/rolling/Releases/Release-Lyrical-Luth.html)、[Middleware vendors](https://docs.ros.org/en/lyrical/ROS-Framework/middleware/About-Different-Middleware-Vendors.html)、[RMW freeze 讨论](https://discourse.openrobotics.org/t/upcomming-rmw-feature-freeze-april-6th-2026-ros-lyrical/53696/6)

### 1.2 已核实的能力进展

- **Lyrical 引入 `rosidl::Buffer` + BufferBackend**：可把 GPU 显存直通给 ROS 消息 —— **但只有 `rmw_fastrtps_cpp` 和 `rmw_zenoh_cpp` 支持**
- `rmw_zenoh_cpp` 自 Kilted 起进入二进制发行，Lyrical 为 Tier 1
- **官方明确：跨 RMW 不保证互通**，建议全系统同 ROS 版本 + 同 RMW

来源：[Buffer Backends](https://docs.ros.org/en/lyrical/ROS-Framework/interfaces/Working-with-interfaces/Buffer-Backends/About-Buffer-Backends.html)

### 1.3 七个已核实的痛点

| # | 痛点 | 证据 |
|---|---|---|
| 1 | **发现开销与规模退化**：Fast DDS 在 >50 台机器人 swarm 中失稳；Cyclone 在多订阅者下退化 | [ACM CSUR《ROS 2 in a Nutshell》2026-08](https://dl.acm.org/doi/full/10.1145/3815113) |
| 2 | **QoS 语义复杂且跨厂商行为不一致** | 同上 |
| 3 | **大消息默认就丢**：Autoware 官方直言不调 `rmem_max` 就收不到点云/图像 | [Autoware DDS settings](https://github.com/autowarefoundation/autoware-documentation/blob/main/docs/installation/additional-settings-for-developers/network-configuration/dds-settings.md) |
| 4 | **序列化/拷贝是主开销**：Autoware.Universe L4 车上"感知→决策"端到端平均延迟 ~**522 ms**（原 ROS 2 管线） | [IEEE 2026](https://xplorestaging.ieee.org/document/11624004) |
| 5 | **执行器行为不确定**：真实系统存在部分因果链、动态执行路径、非 FIFO 访问、不受 executor 管控的线程 | [ACM TIoT 2026-04](https://dl.acm.org/doi/full/10.1145/3772083) |
| 6 | **零拷贝碎片化**：5 条互不兼容路径（Fast DDS data-sharing、Cyclone+iceoryx、Zenoh SHM、Agnocast、iceoryx2） | [Buffer Backends](https://docs.ros.org/en/lyrical/ROS-Framework/interfaces/Working-with-interfaces/Buffer-Backends/About-Buffer-Backends.html) |
| 7 | **无开箱安全认证** | [The Construct 2026-08](https://www.theconstruct.ai/alternatives-to-ros/) |

### 1.4 一个尖锐的生态裂缝（2026 年最值得注意）

**Autoware 默认用 Cyclone DDS，而 Cyclone 不支持 Lyrical 的 `rosidl::Buffer`。**

NVIDIA 明确说明：用 `rmw_cyclonedds_cpp` 时，**Isaac ROS 节点发布的数据到不了其他进程的订阅者**。

也就是说：**当前最主流的 L4 开源栈（Autoware）与最主流的 GPU 零拷贝路线（Isaac ROS 5）不兼容。**

来源：[Stereolabs Isaac ROS 集成说明](https://docs.stereolabs.com/docs/integrations/isaac-ros)、[Isaac ROS 5 release notes](https://nvidia-isaac-ros.github.io/v/release-5.1/releases/index.html)

---

## 2. DDS 三家

| | eProsima Fast DDS | Eclipse Cyclone DDS | RTI Connext |
|---|---|---|---|
| 当前版本 | **3.6.x**（3.6.3 补丁；3.5 已 EOL） | **11.1.0**（2026-11-09） | **7.7 LTS**（2026-04）；8.0.0 为 **EAR，不得用于生产** |
| 定位 | ROS 2 默认、开源里最 feature-complete | 轻量、面向实时确定性 | 商业级、安全关键 |
| 许可证 | Apache-2.0 | EPL-2.0 / EDL-1.0 | 商业；**NCL 不得商用量产** |
| 零拷贝 | Data-sharing + loan（需 bounded 类型） | iceoryx(1) PSMX（**默认关闭**） | FlatData + SHM 引用传递 |
| 安全认证 | **无**；CVE 密集（CVE-2025-62799 CVSS 9.8 等） | 无 | **Connext Cert：TÜV SÜD ISO 26262 ASIL D**，可满足 DO-178C DAL A |

> 结论：**开源 DDS 无认证产物，且高频修 CVE**。自研 DDS 只会继承同样的 CVE 面 —— 这是"不该重造"的第一条硬理由。

---

## 3. iceoryx2：最好的零件，但还不是产品

| 项 | 事实 |
|---|---|
| 版本 | **v0.10.1（2026-11）**，0.10.0 于 2026-09-19 |
| 1.0 GA | **仍未排期**。"Blocker for 1.0" 跟踪 issue 中 17 项完成 5 项；维护者明确"等有了发布日期再定硬阻塞项" |
| API | loan → 写 → send；`max_loaned_samples`、`unable_to_deliver_strategy` |
| 范式 | pub/sub、event、request/response 已就绪；**pipeline、blackboard 仍在计划** |
| 语言 | Rust / C / C++ / Python 官方；C# 社区仓库**已归档**；Go 进行中 |
| 平台 | Linux **tier 2**（目标 tier 1）；**QNX 仅 tier 3**；RTEMS/FreeRTOS/VxWorks 为 planned |
| iceoryx(1) | 已进维护模式，EOL 绑定 iceoryx2 首个稳定版 |

**最关键的一条外部证据**：Autoware/Agnocast 团队公开说明 —— iceoryx 系（含 iceoryx2）虽支持真零拷贝，但**无法同时满足**三个要求：

1. 支持 ROS 2 全部消息类型（**尤其 unsized**）
2. 可**选择性**启用零拷贝
3. 保留跨主机常规通信

因此他们自研了 Agnocast。这直接说明：**2026 年把 iceoryx2 当作自驾主数据面仍不成立。**

来源：[iceoryx2#1530](https://github.com/eclipse-iceoryx/iceoryx2/issues/1530)、[0.10 发布](https://ekxide.io/blog/iceoryx2-0.10-release/)、[Agnocast 博文](https://autoware.org/agnocast-a-true-zero-copy-publish-subscribe-ipc/)

---

## 4. Zenoh / CyberRT / Autoware / AUTOSAR AP

### 4.1 Zenoh

- **1.10.x "Mucalinda"（2026-08）**，EPL-2.0
- 定位：统一"共享内存 ↔ 车内 ↔ 边缘 ↔ 广域"的位置透明 pub/sub + queryable
- 1.9 引入 Regions（打破 router/peer/client 三层限制）、QUIC multistream；1.10 引入 io_uring 收包与时间戳栈
- ROS 2 两条集成路径：`rmw_zenoh_cpp`（Tier 1 直连）与 `zenoh-bridge-ros2dds`（旁路桥接）
- **不适合硬实时**：卖点是吞吐/广域/拓扑灵活，QoS 取向与 DDS 的强契约相反，无 WCET/时间触发类保证

### 4.2 Apollo CyberRT

- **仍在活跃**：Apollo 11.0（2026-01-27，功能型无人车规模化）、Apollo 12.0（2026-12-14，数据驱动/模型上车）
- CyberRT 侧进展：arena protobuf、共享内存内 proto 实例预分配、按通道 arena 配置、**端到端时延监控**、io monitor
- 但主干提交稀疏（第三方快照 master 最新提交 2026-04）
- **价值判断**：CyberRT 证明了"同机零拷贝 + 显式调度 + e2e 监控"这条路可行，但它的生态没有外溢

### 4.3 Autoware

- **2.0.0（2026-10-29）**：generator–selector 规划架构、模型迁 Hugging Face、Autoware Index
- ROS 2 支持：Ubuntu 22.04+Humble / 24.04+Jazzy 双支持；Lyrical 2026-12 进 CI，2027-01 起全支持
- **仍以 Cyclone DDS 为推荐**，同时引入 **Agnocast**（`ENABLE_AGNOCAST=1` 可选启用）
- Agnocast 是**目前最贴近 L4 量产需求的开源零拷贝方案**：rclcpp 兼容、支持全部 ROS 消息类型（含 unsized）、CallbackIsolatedExecutor

### 4.4 AUTOSAR AP —— 2026 年最大的变量

| 事实 | 影响 |
|---|---|
| 规范 **R26-11** 已发布（2026-12-03） | — |
| `ara::com` 底层同时支持 **SOME/IP 与 DDS**，安全可配 TLS/DTLS/SecOC/IPSec/MACsec | — |
| **CAPI 1.0 于 2026-08 宣布、10 月发布**：首个 AP 通用实现，含源码 + 代码生成器，**覆盖全部 15 个功能簇（含 Communication）**，对 AUTOSAR 伙伴开放 | **AP 基础服务的自研价值被清零** —— 只剩"AP ↔ 机器人栈"的网关价值 |

---

## 5. 新兴项目速览

| 项目 | 状态 | 含义 |
|---|---|---|
| **dora-rs** | 1.0.0（2026-09）→ 1.2.0（2026-12） | Rust 数据流中间件已跨过 1.0，定位 AI 数据流而非车规总线 |
| **MCAP** | 2.1.x；**自 ROS 2 Iron 起为 rosbag2 默认** | 录制格式已事实标准化，**不要重造** |
| **Foxglove** | 2024-03 起闭源；`foxglove_bridge` 仍 MIT；社区 fork **Lichtblick**（MPL-2.0） | 可视化双轨：闭源 SaaS + OSS fork，集成而非自研 |
| **Isaac ROS** | 5.1.0（2026-11）；迁 Lyrical；**移除 NITROS，改用 `rosidl::Buffer` + CUDA backend** | GPU 零拷贝正在向 ROS 2 原生 Buffer 收敛 |
| **Agnocast** | rclcpp 兼容真零拷贝，支持 unsized；Autoware 2.0 可选启用 | 最接近量产需求的同机方案 |
| **rerun** | 0.33（2026-05） | 可视化/记录层，不能当传输层 |

---

## 6. 六个结构性空白

1. **没有"一个数据面覆盖四级"的方案**：MCU/端侧 → 同机多进程 → 车内以太网 → 云边。今天必须拼 2–4 套，且语义不通。
2. **QoS/契约不可组合**：ROS 官方承认跨 RMW 不保证互通；DDS 的强 QoS 与 Zenoh 的"几乎无不可兼容 QoS"是两种哲学，**没有中间契约层**。
3. **端到端确定性无人负责**：ROS 2 只提供 per-message deadline；**链级**（感知→规划→控制）的 deadline/budget 传播、优先级继承、WCET 证据链在开源栈中**缺位**。
4. **安全认证断层**：唯一有 ASIL-D/DO-178C 证据包的是 RTI Connext Cert（商业、昂贵）；开源栈零认证产物。
5. **GPU/加速器零拷贝刚起步且被 RMW 分裂**：`rosidl::Buffer` 只在 Fast DDS/Zenoh 可用，Cyclone 不支持。
6. **性能包络不可声明**：没有任何方案能让上层写"这条链路保证 P99 ≤ 5 ms，条件是这些"，并让工具链验证它。

---

## 7. 方案对比

> 「实时确定性」指**可论证的确定性**（WCET / 时间触发 / 优先级），不是"平均延迟低"。

| 方案 | 实时确定性 | 零拷贝 | 生态 | 安全认证 | 许可证 | 成熟度 |
|---|---|---|---|---|---|---|
| ROS 2 + Fast DDS | ★★ | ★★（需 bounded） | ★★★ | — | Apache-2.0 | 生产（最广） |
| ROS 2 + Cyclone（Autoware 默认） | ★★ | ★★（默认关） | ★★★ | — | EPL-2.0 | 生产 |
| ROS 2 + Zenoh | ★★ | ★★ | ★★★ | — | EPL-2.0 | 生产（新） |
| iceoryx2 | ★★★（同机） | ★★★ | ★ | —（设计目标） | Apache-2.0/MIT | **0.10，未 1.0** |
| Zenoh 独立 | ★（跨域无硬实时） | ★★ | ★★ | — | EPL-2.0 | 生产 |
| Apollo CyberRT | ★★★（同机） | ★★★ | ★★ | — | Apache-2.0 | 生产（年更） |
| AUTOSAR AP / CAPI 1.0 | ★★★ | ★★ | ★★★ | ★★★（流程/证据） | 规范开放；CAPI 仅伙伴 | 量产 |
| RTI Connext + Cert | ★★★ | ★★★ | ★★ | **★★★（ASIL-D / DAL A）** | 商业（NCL 不可量产） | 量产 |
| Agnocast | ★★★（同机） | ★★★（含 unsized） | ★（仅 Autoware） | — | Apache-2.0 | 早期生产 |
| **Keel（本文定位）** | ★★★ | ★★★ | ★★★（寄生 ROS 2） | ★★★（证据包） | 待定 | — |

---

## 8. 定位修正：不做管子，做契约与证据

这份调研对最初的设计草案提出了**实质挑战**，必须写进结论。

### 8.1 三条被推翻的假设

| 原设想 | 现实 | 修正 |
|---|---|---|
| 自研 IDL 与序列化 | 重造 CDR/IDL 即失去 ROS 生态；rosidl 已解决类型与代码生成 | **IDL 收敛为 CDR 可映射子集**，同时生成零拷贝布局；双编码显式转换 |
| 自研零拷贝 IPC 内核 | 曾判断复用 iceoryx2 更划算；后经成本核算推翻 | **最终决定：数据面 100% 自研，iceoryx2 完全移除**（[14](14-rebuild-from-scratch.md)）——复用它的共享引用计数，无法在「多订阅者扩展」轴上超过它 |

> **注（2026-12 修订）**：上表的"复用"结论已被 [13 §2](13-crush-plan.md) 部分推翻。若目标是**性能碾压**而非生态兼容，则不能复用一个共享引用计数的实现——热路径必须自研。变长/跨机场景仍复用。
| 靠"性能更好"取胜 | 传输层已是红海，DDS 厂商在打价格战 | **靠契约、端到端确定性、认证证据取胜** |

### 8.2 修正后的产品边界

**Keel 自研（差异化）**

- 图模型 + 契约（QoS / 端到端延迟预算）
- 确定性调度（TT / RMA / 预算隔离）
- 链级 deadline 传播与归因
- E2E 保护 + 时钟健康度 + 降级机制
- 证据生成（WCET 报告 / AoU / DFA 支撑 / 测试覆盖）

**Keel 复用（不自研）**

- iceoryx2 → 同机零拷贝后端（经自有 `ITransport` 接口）
- DDS / RTPS → 车内以太网互操作
- Zenoh → 云边与广域
- MCAP → 录制格式
- rosidl → 类型系统与生态互操作
- linuxptp → gPTP

**Keel 桥接（寄生生态）**

- ROS 2（bridge 优先，rmw 实现其次）
- `ara::com` / SOME-IP · CyberRT · Gazebo / Isaac Sim / CARLA

### 8.3 机会窗口

**窗口期约 12–24 个月（2026Q4–2027Q4）**，依据是四条时间线同时到位又同时留缝：

1. ROS 2 Lyrical 刚发布（2026-05，锁到 2031），生态将围绕它重构 3–5 年 → **新中间件必须"寄生"在 ROS 2 语义上，而不是替代**
2. iceoryx2 停在 0.10.1、1.0 无排期，而 Agnocast 用"unsized + 选择性零拷贝"证明需求未被满足 → **同机零拷贝层还有 12–18 个月空档**
3. Zenoh 已是 Tier 1 但非默认、无车规 → **跨域层无人收口**
4. AUTOSAR CAPI 1.0 开源了 AP 基础实现 → **AP 侧自研价值清零，只剩"AP ↔ 机器人栈"网关价值**

**反向风险**同样明确：ROS 2 生态锁定极强、DDS 厂商价格战、Apollo/CyberRT 在国内是免费替代、头部 OEM 倾向自研。

> **判断**：如果 2027 年底前拿不出"跨 DDS/Zenoh/SHM 的统一契约 + 端到端 deadline + 可认证证据包"这三件套，这个立项就只剩系统集成与人力服务 —— 而那门生意不需要"自研中间件"这个名字。

---

## 9. 明确不做

| 不做 | 理由 |
|---|---|
| 序列化/IDL 与代码生成 | 重造即失去 ROS 生态 |
| 发现协议（RTPS / SOME-IP-SD / Zenoh 路由） | DDS/Zenoh 已把"发现"做成多年积累的坑 |
| DDS 实现本身 | 开源实现已免费且高频修 CVE，自研只会继承同样的 CVE |
| 零拷贝 IPC 基础库（作为 v1 目标） | iceoryx2 已到 0.10；正面竞争无胜算（保留接口，M2 再评估） |
| 录制格式与可视化 | MCAP 已是 rosbag2 默认；Foxglove/Rerun 已覆盖 |
| AP 基础服务（`ara::com`、EM、PHM、UCM） | CAPI 1.0 已开源实现 |
| 安全标准 / RTOS / hypervisor | 只做"证据生成与映射"，不做标准 |

---

## 10. 存疑清单

以下条目仅有二手来源或一手证据不足，**不得作为硬引用**：

- Fast DDS **Pro** 的具体能力边界（TSN / 低带宽 / IP Mobility）
- AUTOSAR R26-11 中 `ara::com` 的具体变更条目（R26-11 已发布，一手 SWS 未取得）
- Connext 8.0.0 是否仍为 EAR、有无 GA 日期
- DriveWorks SDK 版本号（仅核实 DriveOS 7.2.5.1）
- Zenoh 是否已有 1.11（最新可查为 1.10.1）
- rerun / MCAP 最新补丁号
- Cyclone DDS + iceoryx 的 `transient_local` 迟加入订阅者 bug（一手 issue 未读）
- Apollo 12.0 的技术细节（仅有发版新闻，RELEASE.md 未更新）
- "ROS 2 在 L4 头部玩家中普遍不用于车端主链路"（除 Apollo/Autoware 外无公开一手证据）