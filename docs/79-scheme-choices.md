# 79 · 当前方案对照

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-23。

> 本篇回答：今天代码里，各大模块、小功能和策略**具体用了哪套方案**，对照主流中间件差在机制上的哪一点，优点、缺点，以及本仓库已经测到的性能差。
>
> 方案以 `include/keel/` 为准。性能数字只引用已有实测文档与 `metrics/measured.json`。x86 同口径对照见台账 M-CMP-01：比值 1.0097，as-measured FAIL。
>
> [17 自研优劣势](17-selfbuild-analysis.md) 是 2026-12-15 的设计期判断。其中「跨机已改用 QUIC」「录制走 MCAP」「线程池做 work-stealing」和今天的代码不一致。现状以本篇 §6 为准。

验证状态取「部分验证」：方案清单能对着头文件核对。x86 同口径单跳对照已进台账，比值 1.0097，未达到 0.85。

---

## 1. 三档状态

| 状态 | 含义 |
|---|---|
| **已落地** | 头文件里有实现，测试或规格文档能指出行为 |
| **子集** | 有代码，但只覆盖主流方案的一小块，互操作或语义不完整 |
| **仅设计** | [01](01-architecture.md) / [03](03-runtime.md) / [17](17-selfbuild-analysis.md) 写过，当前树里没有对应实现 |

和相邻文档的分工：

| 文档 | 它回答的问题 |
|---|---|
| [01](01-architecture.md) / [03](03-runtime.md) | 打算怎么切、运行时打算怎么做。含尚未落地的传输与绑定 |
| [05](05-prior-art.md) | 2026-12 竞品各自到了哪一版 |
| [17](17-selfbuild-analysis.md) | 设计期对 17 个自研模块的优劣判断 |
| 本篇 | 今天真正在跑的方案，以及它和主流差在哪 |

---

## 2. 总表

| 块 | 当前方案 | 状态 | 主流对照 | 一句话取舍 |
|---|---|---|---|---|
| 同机数据面 | 单写者广播环，seqlock + 读者游标 + 水位，零 RMW | 已落地 | iceoryx2 的 chunk 池 + 引用计数；Fast DDS data-sharing；Cyclone + iceoryx | 用「大帧可能要拷贝、不能 MPMC」换「热点路径没有跨核 RMW」 |
| 发布 API | `Publish` 拷进槽；`Loan` 两阶段原地写 | 已落地 | iceoryx2 `loan/send`；ROS 2 loaned messages | 小消息走拷贝，大消息走借用。盈亏平衡在 1–64 KB |
| 历史语义 | `latest` 覆盖 / `queue` 不覆盖，二选一 | 已落地 | DDS `KEEP_LAST` + 可靠重传；ROS 2 默认队列 | 感知默认丢旧帧并计数。`latest` 上 Borrow 会钉住当前槽，写者覆盖前若槽被钉住则失败 |
| QoS | 6 维契约，不兼容则拒绝启动 | 已落地 | DDS 22 个策略，运行期可能静默降级 | 表达力换加载期可判定 |
| 执行 | 单线程 `Executor`、每组件一线程的 `Scheduler`、相位 `GraphRunner`、单组件 `LetExecutor` | 已落地 | ROS 2 executor；CyberRT 协程；AUTOSAR 时间触发 | 静态节拍可复现。没有回调图。`type: pool` 另有有界 work-stealing，图步进仍单线程 |
| 调度属性 | 创建期 `SCHED_FIFO` / `RR`；`DEADLINE` 在线程入口 `sched_setattr`；无权限则降到 `OTHER` 并记账 | 已落地 | ROS 2 多数节点停在 `SCHED_OTHER`；车规 OS 的分区调度 | 1 kHz 独占核用 FIFO 就够。DL 只在多环共核、要带宽隔离时有意义 |
| 读者等待 | 自旋 / 命名信号量阻塞 / 相位锁定，三选一 | 已落地 | 通用中间件的条件变量或 listener 回调 | 已知周期才能把 p99 压到自旋附近，同时不占满核 |
| 部署配置 | 手写 YAML 子集 **和** 行式 DSL，都进同一个 `GraphSpec` | 已落地 | ROS 2 launch / XML；AUTOSAR ARXML；yaml-cpp | 用不到的语法直接报错。运行时因此自带一份解析器 |
| profile | 只覆盖 `period_ms` / `wcet_us` / `jitter_bound_ms`，覆盖后重跑 `Validate` | 已落地 | launch 里任意重写 remap、参数、进程布局 | 同一张图换节拍，不能换拓扑和槽位 |
| 服务 | 每客户端一对 SPMC 通道 + correlation id；头 32 B，`type_hash` 占原 `sent_ns` | 已落地 | DDS RPC / ROS 2 service / SOME/IP method | 结构上不会串包。客户端 Open 在 200 ms 内等待服务端。跨机与同机跨进程同步 Call 都在加载期拒绝 |
| 发现 | 共享内存定长表 v3，CAS + seqlock + 心跳回收 | 已落地 | DDS SPDP/SEDP；ROS 2 daemon；Zenoh | 同机 O(1) 查布局，含 header/integrity/auth/`notify`/`encrypt`。密钥不进表。跨机发现用 UDS / 静态 peer 表，不做 mDNS |
| 参数 | 双缓冲 + 读者钉住；同地址空间的两阶段提交 | 已落地 | ROS 2 参数服务；CyberRT 配置热更新 | 读者永不读到写了一半的一组值。不是多机共识 |
| 降级 | `Supervisor` 只跑调用方声明的链：防抖、失败即升级、逐级恢复 | 已落地 | AUTOSAR PHM / 看门狗管理；ROS diagnostics | 中间件不做「该不该靠边」的决策 |
| 完整性 | 默认关。可选槽位 CRC-32C；可选 SipHash-2-4 整帧标签 | 已落地 | AUTOSAR E2E Profile；DDS Security；SecOC | CRC 防随机损坏，MAC 防会重算 CRC 的伪造。密钥不进 YAML |
| 类型 | 主机布局直读 + 布局哈希；边界上才做 CDR | 已落地 | rosidl/CDR 全程序列化；protobuf arena；FlatBuffers | 同机零解析。跨编译器、跨端序必须走网关 |
| 录制 | `KEELREC` v1 保留；`keel rec --mcap` 写最小 MCAP | 已落地 | rosbag2 / MCAP（ROS 2 默认） | 最小 MCAP 含通道、原始字节、时间戳，可供 Foxglove 打开。完整索引与压缩仍不在本轮 |
| 多源汇聚 | 组件层 `Merger`，等齐再发，缺一路就断流 | 已落地 | iceoryx2 / DDS 的多写者主题 | 多写者不进环。YAML `merge_from` 由运行期装配。汇聚多一跳，语义显式 |
| 跨机 | UDP 中继为默认可跑路径；可选 QUIC / RDMA | 子集 | DDS/RTPS、Zenoh、QUIC、SOME/IP-TP | UDP 有界重传与简单拥塞窗口。QUIC 默认校验证书。`ITransport` 不进 Channel 热路径 |
| DDS 线格式 | RTPS Header + DATA + SPDP | 子集 | Fast DDS / Cyclone / Connext 全协议 | 线格式仍是 `rtps.h` 的子集。会话在 `keel_net`：SEDP 按 topic 与类型匹配，DATA 可写 reliability 与 deadline。不认识且 must-understand 的参数拒绝该端点。对端二进制缺席时测试退出 77 |
| ROS 2 | `keel-ros-bridge` 进程把通道打成 RTPS DATA；`--listen` 绑定 UDP 7400，发 SPDP/SEDP，订用户样本 | 子集 | `rmw`、`rclcpp` | 核心不链接 ROS。SEDP QoS 不兼容会拒绝匹配。变长样本走 header。服务 topic 映射到现有请求/响应通道。完整 `rmw` 仍不在本轮 |
| SOME/IP | 16 B 头 + Request/Response/Notification + SD Offer/Find/Subscribe + TP 分片 | 子集 | Vector / EB 栈、`vsomeip` | 无厂商授权。无 ARXML、无 OEM 扩展。单片仍受数据报上限约束 |
| 看门狗 / 时钟 | 心跳状态机不重启进程；时钟异常锁存后再交给 Supervisor | 已落地 | systemd 看门狗；linuxptp 自身的告警 | 时间跳变不会只闪一个采样点。进程拉起不在中间件里 |

---

## 3. 大模块

### 3.1 数据面：固定槽位环，不用引用计数

**方案。** 每个发布者一块共享内存段：段头、独占缓存行的 `latest_seq`、每读者一页的游标、seqlock 标记、K 个定长槽。写者一次 release 存储，读者只写自己的游标。`latest` 允许覆盖，读者发现撕裂就重试或拷出；`queue` 在水位处停下，读者可以原地借用。段内不存指针，进程内和跨进程同一份 `Ring`。可选的 CRC-32C 数组接在载荷后面，默认关，两端不一致就拒绝挂载。规格见 [15](15-datapath-spec.md)，完整性见 [71](71-ring-integrity.md)。

**对照。**

| | Keel | iceoryx2 | ROS 2 零拷贝（五条路径并存，见 [05](05-prior-art.md)） |
|---|---|---|---|
| 生命周期 | 游标 + 水位 | chunk 引用计数 | data-sharing、iceoryx、loaned message，互不兼容 |
| 写者 | 单写者 | 可多写者 | 视 RMW |
| 载荷 | 部署缺省变长（24 B 头里的 `payload_len`）；槽仍按最大尺寸常驻 | 变长 chunk | 受 bounded type / 具体 RMW 限制 |
| 读者持有 | `queue` 与 `latest` 的 Borrow 都钉住当前槽，归还前写者不能覆盖 | 借到的 chunk 在归还前不会被覆盖 | loan 语义依 RMW，默认路径仍是拷贝 |
| 热路径原子操作 | 无 RMW | 引用计数是 RMW，订阅者越多越容易抢同一缓存行 | 通常还有序列化 |

**优点。** 内存上限在加载期就算得出来（`budget.h` 直接调用 `Ring::RequiredBytes`）。订阅端把载荷、mark、CRC 映射成只读，写坏通道是 SIGSEGV。`hugepage: true` 时用 hugetlb 2 MB 页，映射失败就拒绝启动。慢读者盖不住 `latest`：覆盖语义不会被一个落后的订阅者堵成队列。

**缺点。** 点云这种变长、大帧、单读者的路径不占优：槽按最大尺寸留空，`latest` 读者还要再拷一次。多传感器写同一主题做不到，必须在组件层加 `Merger`，多一跳。崩溃后的段回收没有 iceoryx2 那几年的现场记录。订阅者一多，读者页会比载荷大：16 个订阅者、64 B 载荷时，读者页是载荷的 128 倍（`budget.h` 里的例子）。

**性能（本仓库）。** 小消息的机制成本是纳秒，跨进程醒过来是微秒。[15](15-datapath-spec.md) 的单线程往返：64 B 约 8.1 ns，这是两次拷贝加原子存储，不含唤醒。[08](08-performance.md) 记录的跨进程自旋往返 p50 0.85 µs、p99 1.16 µs。阻塞唤醒在无隔离的虚拟机上 p99 从 5 µs 到几十微秒来回跳，同一配置不能当一个数用，见 [31](31-latency-criteria.md)。1 MB 走 `Loan` 时，看见第一个字节的 p99 是 0.52–0.57 µs，和 64 B 相同；把 1 MB 拷出来要 60–70 µs 量级，见 [48](48-lat-1mb.md)。

[08](08-performance.md) §2.1 那张「chunk 池弹栈 / 引用计数」的阶段表描述的是已经废弃的生命周期。今天的固定开销以 [26](26-loan.md) 为准：`Publish` 64 B 约 4.0 ns，`Loan` 的 Begin/Commit 约 60 ns。

### 3.2 两条发布路径：拷贝和借用

**方案。** `Publish` 把字节拷进下一个槽再发布。`Loan` 先占住槽，调用方原地写，再 `Commit`。同一发布者同时只有一笔未完成的 loan。`Commit` 时如果开了完整性校验，CRC 在这一步算。

**对照。** iceoryx2 和 ROS 2 的 loaned message 都是「先借再发」，小消息也走这条路径。Keel 把两条路径都留着，因为 60 ns 的簿记在小消息上比 memcpy 贵。

**优点。** 调用方可以按尺寸选。大帧避开一次用户缓冲到槽位的拷贝。

**缺点。** 选错路径会更慢，而且 API 上两套都合法，中间件不会替你改。`latest` 上借到的槽仍可能被下一圈覆盖，借用不等于独占到归还。

**性能（[26](26-loan.md)，x86-64，Release）。**

| 尺寸 | `Publish` | `Loan` | Loan / Publish |
|---|---:|---:|---:|
| 64 B | 4.0 ns | 63.1 ns | 0.06×（Loan 更慢） |
| 1 KB | 10.7 ns | 63.4 ns | 0.17× |
| 64 KB | 1341 ns | 51.8 ns | 25.9× |
| 1 MB | 40410 ns | 54.7 ns | 738× |

盈亏平衡点在 1 KB 和 64 KB 之间。控制指令用 `Publish`，图像和点云用 `Loan`。

### 3.3 执行：四套驱动，都不是回调执行器

今天有四套，职责不重叠：

| 实现 | 线程 | 它保证什么 | 它不做什么 |
|---|---|---|---|
| `executor.h` 的 `Executor` | 一个线程跑完全部组件 | 绝对周期点（`clock_nanosleep` + `TIMER_ABSTIME`），顺序固定 | 不绑核、不设优先级、不看依赖 |
| `scheduler.h` 的 `Scheduler` | 每个组件一个线程 | 创建期写入栈、策略、优先级；节拍不累积漂移 | 不看组件依赖，不是线程池 |
| `graph.h` 的 `GraphRunner` | 单线程，按相位 | 相位 = 最长路径深度；周期必须成整数倍；同层按声明顺序 | 跨进程依赖默认拒绝 |
| `let.h` 的 `LetExecutor` | 单线程、一个组件；Runtime 里每个 `let: true` 组件各配一个，共用一条逻辑钟 | 输入在 tick 开始时冻结，输出在逻辑时刻 t+L 才可见 | 默认 `steady_clock`，图上可写 `time_base: tai`。跨进程 LET 仅在 TAI + ClockMonitor 下按逻辑拍门控。谐波多周期放行。同拍组合环拒绝；跨帧反馈环警告并写出 ΣL |

**对照。** ROS 2 的 executor 能跑任意回调、定时器和服务，过载时队列变长且默认不报错。CyberRT 用协程把调度让给运行时。AUTOSAR 的时间触发更接近 `GraphRunner`，但配套的是完整的执行管理和分区。Keel 的加载期利用率检查（默认同核 90%）写在 `deploy::Validate` 里，它是静态估算，运行期超了记 `deadline miss`，不会自动把任务偷到别的核。

**优点。** 同一输入序列在 LET 下得到逐比特相同的输出，和本次 `Compute` 实际花了多久无关（`let_test` 用 0～3L 的随机延迟覆盖过）。相位划分有下界：层数等于关键路径，不会为了好看再拆。周期不成整数倍就拒绝，避免把 100 Hz 静默改成 30 Hz。

**缺点。** 四套 API 并存。`type: pool` 现在会构造 `WorkPool`，队列满拒绝并计数；phase / LET 仍单线程。跨进程 LET 依赖外部 linuxptp 驯服的 TAI，本仓库不自研 gPTP。`Executor` 没有停止标志，协作式中断只接到了 `Context::ShouldAbort`，执行器仍靠 `Step()` 返回 false 停下来（[01 §11.2](01-architecture.md) 的后续复核）。

**调度策略的性能含义（[66](66-sched-attrs.md)）。** 1 kHz 环每个周期只占几百微秒就睡眠，`SCHED_RR` 的时间片（默认 100 ms）几乎不会轮到。独占核 + FIFO 再换成 `SCHED_DEADLINE` 不会更快；DL 的收益是多个环共用一核时，谁也不能把别人饿死。创建期把属性写进 `pthread_attr_t` 省下的是约 1.2 µs 的设置调用，相对 1000 µs 周期可以忽略。真正要避免的是线程已经跑了若干个周期才被抬进实时类。无 `CAP_SYS_NICE` 时创建失败被降成 `SCHED_OTHER`，启动继续，证据记在 `create_error` / `priority_applied`。

**读者等待（[31](31-latency-criteria.md)、[43](43-phase-lock.md)）。** 同一台机器上三种模态：

| 模态 | p99 | 读者 CPU | 适用 |
|---|---:|---:|---|
| 纯自旋 | 0.52 µs | 100% | 独占核的最高频环 |
| 阻塞（信号量；glibc 无竞争时走 futex） | 约 28.6 µs，且多轮极差可以到 10 倍以上 | 约 1% | 事件驱动、周期未知 |
| 相位锁定：睡到到达前，再短自旋 | 0.58 µs | 4.8% | 周期已知的控制环 |

产品里的唤醒原语是 `sem_open` 命名信号量（`pal/notify.h`）。通道热路径本身不发这个信号；服务调用用它叫醒对应槽位的客户端。自旋一旦和别人抢核，p99 会从 0.52 µs 掉到毫秒（[31](31-latency-criteria.md) 记录到 2240 µs）。相位锁定的前提是周期稳定，变周期通道用它会锁错相位。

### 3.4 部署：一份图，两种前端，三样东西能换

**方案。** 逻辑拓扑和进程、核、优先级写在同一份 `GraphSpec` 里。前端有两个：`yaml.h` 的 YAML 子集，和 `config.h` 的行式文本。两边都交给 `deploy::Validate`。profile 只能改三个时间字段，改完必须再校验一次（[60](60-profiles.md)）。[01 §5](01-architecture.md) 里的 `.kgraph.yaml` / `.kdep.yaml` 拆成两个文件、以及「配置在构建期编成二进制、运行时零解析」，当前树里没有。

**对照。** ROS 2 launch 能改 remap、命名空间、参数和进程划分，灵活，也因此很难在启动前证明「这张图的槽位和预算仍成立」。AUTOSAR 用 ARXML，表达力足够上车，工具链和厂商绑定也在那里。yaml-cpp 能解析完整 YAML，同时把锚点、合并键、多文档带进部署文件。

**优点。** 写错的配置失败在解析或 `Validate`，并带行列号。锚点、多行标量、标签这些用不到的语法一律报错，避免「解析成功但意思不是你想的」。profile 改周期把利用率打超，会得到 `E_CPU_OVERRUN`，不会悄悄跑起来。

**缺点。** 运行时链接了一份自有解析器。这和 [16](16-dependencies.md)「YAML 留在工具链、运行时只 mmap 二进制」的政策是两套说法，以代码为准：解析器在 `include/keel/yaml.h`。换环境不能改槽位大小、投递语义、进程划分和连线，那些被当成另一张图。小系统会觉得比一个 launch 文件啰嗦。

预算模型只认 `Ring::RequiredBytes`，避免「文档里按 depth × payload 乘出来、上线时建段失败」。它仍然低估页表、通知对象和缓存占用，CPU 利用率按「同进程所有组件挤在一核」估算，比真实绑核更保守。

### 3.5 通信语义：契约少，不符合就不起来

**QoS。** `reliability`、`durability`、`history`+`depth`、`deadline`、`lifespan`、`liveliness`。方向是 offered 对 requested：可靠发布可以喂给尽力订阅，反过来拒绝。`lifespan` 不参与两端匹配，它约束样本自己的时效。默认是最弱一档（尽力、易失、keep-last 1），和 DDS 的默认一样：不写就不承诺。

落到数据面是有损的。环上真正实现的是 `latest` / `queue`。部署缺省变长。跨机 UDP 按 1200 字节分片；`kQueue` 做有界重传。transient-local 的历史补发仍不在 UDP 传输里。

**优点。** 不兼容在加载期变成一条诊断，运行期没有「帮你降成 best-effort」这种静默路径。六个维度可以在评审里讲完。

**缺点。** 从 DDS 迁过来的系统会丢策略：分区、所有权、传输优先级、lifespan 与 deadline 的组合语义，这里都没有。跨 RMW 那种「同一份 QoS、两家行为不同」的问题，Keel 用拒绝启动避开了，也因此接不进已经按 22 个策略配好的网络。

**服务。** 环是单写者，所以 N 个客户端不能共用一条请求通道。每个槽位一对 `req.<i>` / `resp.<i>`，槽位用「名字已被占用则 Create 失败」抢占。correlation id 只解决同一客户端里迟到的响应，不负责把包从 A 客户端分到 B。线格式 v2 把头保持在 32 B，用 `type_hash` 换掉没人读的 `sent_ns`（[65](65-service-type.md)）。任一端声明了类型，对端的哈希必须相等，发送端为 0 也拒绝。

对照 ROS 2 service 和 SOME/IP method：那些允许多个客户端写同一服务端点，靠中间件排队和分发。Keel 把排队拆成 N 条环，服务端 `Poll` 必须单线程。客户端 `Open` 在 200 ms 内等待服务端。空闲槽位靠 `client_idle_ns` 回收，这是 best-effort。

**发现。** `disc::Registry` 是一块所有进程映射的定长表，当前版本 3。登记用 CAS 抢槽，内容用 seqlock，崩溃停在一半的条目读者直接跳过，心跳停了由 `Reap` 回收。订阅端只拿名字就能查出 `payload_bytes`、`slot_bytes`、header / integrity / auth / notify / encrypt 和段长。密钥不进表。

对照 DDS 的 SPDP/SEDP：DDS 能在没人预先写部署文件的情况下加入域，代价是启动期多播、规模上去之后发现本身成为故障源（[05 §1.3](05-prior-art.md)）。Keel 的注册表不出网卡，加一个部署文件里没有的进程不会自动获得预算和类型检查。`rtps.h` 里的 SPDP 只服务于对端网关那条线，业务通道不走它。会话层的 SEDP 在 `keel_net`，按 topic 与类型匹配；失配会计数并写日志（[76](76-rtps.md)、[80](80-interop.md)）。

**多源。** `many: true` 和「一条通道两个 output」在 `Validate` 里拒绝。多路传感器用 `Merger`：每路只留最新一帧，全部到齐且时间戳落在 `sync_window_ns` 内才拼成一帧发出；缺一路就不发，超窗丢掉最旧的那路（[68](68-merger.md)）。YAML `merge_from` 由输出通道所属进程装配 Merger 并在运行期 `Poll`。这和「多写者主题最后会有一帧」不同。掉队的写者不会堵住别人，但下游会断流。

### 3.6 完整性：默认都关，CRC 和 MAC 分工

| 层 | 算法 | 挡住什么 | 挡不住什么 | 默认 |
|---|---|---|---|---|
| 环槽位（[71](71-ring-integrity.md)） | CRC-32C，硬件指令优先 | 槽里的位翻转、撕裂之外的静默损坏 | 会重算 CRC 的伪造 | 关 |
| 应用层 E2E（`e2e.h`） | CRC-32C + 序号 + DataID | 随机损坏、重复、乱序、拿错 DataID | 知道线格式就能重算 CRC | 调用方自己封帧 |
| 帧认证（[62](62-e2e-auth.md)、[72](72-channel-auth.md)） | SipHash-2-4，mac32 或 mac64 | 知道 DataID、会重算 CRC 的伪造 | 密钥泄漏；mac32 的穷举空间是 2^32 | 关。密钥来自 keyring，不进部署文件 |

MAC 盖住整帧（含 CRC 字段）时，接收侧不再重算 CRC。keyed CRC 不可用：CRC 在 GF(2) 上是仿射的，见到一帧合法明文就能伪造任意同长度帧，密钥会被消掉。这是 [62](62-e2e-auth.md) 里已经写死的结论。

**对照。** AUTOSAR E2E 库是应用自己调用的 Profile，有多年使用记录和厂商认证包，一般不在共享内存热路径上。DDS Security 做的是域级的认证、加密和访问控制，重量和依赖都在另一个量级。SecOC 面向 CAN/以太网帧，不是进程内槽位。

**优点。** 三个开关互相独立，信任域内的 10 kHz 小环可以一个都不开。打开之后，模式写进段头，一端开一端不开会在 `Open` 失败，不会降级成「假装验过」。损坏（`kCorrupt`）和撕裂（`kTorn`）分开计数；连续失败会把通道毒化成 `kPoisoned`，重试不会自己变好。

**缺点。** 没有 ASIL 证据包，不能拿去替换已经认证的 E2E 库。mac32 是带宽折中，不是 mac64 的等价物。密钥管理停在进程内 keyring，没有轮换、没有硬件安全模块。

**性能。**

| 开关 | 实测代价 | 什么时候开 |
|---|---|---|
| 槽位 CRC-32C | 64 KB 约 +4.6 µs（[71](71-ring-integrity.md)）。硬件路径在 64 KB 上约 24 GB/s；1 KB 只有约 8.5 GB/s，固定开销占比大 | 跨信任边界、或曾经出现过静默位翻转。10 kHz 且帧 ≥ 4 KB 时再考虑 |
| SipHash-2-4 | 约 90 ns/帧 + 0.75 ns/B（[72](72-channel-auth.md)）。1 KB 约 +1 µs，64 KB 约 +49 µs | 10 kHz 下帧长 ≤ 1 KB 才进得了 1% 单核预算。更大的帧只适合 1 kHz 及以下 |

### 3.7 类型与对外协议：同机不序列化，出边界才编码

**同机。** `idl.h` 要求 trivially copyable 的标准布局。类型名和每个字段的名字、偏移、大小进 FNV-1a 64。布局只允许尾部追加（`layout_compat.h`），插字段、改已有字段的偏移或大小都拒绝。发布者把结构体写进槽，订阅者按同一哈希去读。

**边界。** `cdr.h` 把这份 POD 收成 DDS CDR，或把 CDR 收成 POD。bool 必须是 0/1，端序显式读写，不靠把结构体 memcpy 进线。`gateway.h` 只搬固定 `payload_bytes`，短了补 0，长了丢弃并计数，两个方向都是尽力而为。`gateway_cdr.h` 把通道和裸 CDR 接成闭环（[58](58-gateway-cdr.md)）。

**三条对外子集，都还不是对端实现：**

| 协议 | 现在有的 | 明确没有的 | 对照物的差距 |
|---|---|---|---|
| RTPS（[76](76-rtps.md)） | 20 B 头、DATA、4 B 封装头、SPDP、会话层 SEDP / 可靠 / 分片、`NACK_FRAG`、预共享密钥安全子集 | 完整 DDS Security PKI、厂商互操作认证 | Fast DDS / Cyclone 靠完整可靠与安全才进产品。对端缺席时测试退出 77 |
| ROS 2 桥 | 独立进程，按路由把载荷打成 RTPS DATA；`--listen` 发 SPDP/SEDP 并订用户样本。SEDP QoS 映射到通道，不兼容拒绝匹配。变长走 header。服务 topic 映射到现有请求/响应通道。不链接 `rclcpp` | 完整 `rmw`、厂商 DDS PKI | `rmw` 是进程内中间件实现。这条桥是旁路，核心崩溃面里没有 ROS |
| SOME/IP | 大端 16 B 头，Request / Response / Notification，SD 的 Offer / Find / Subscribe，以及 TP 分片 | 完整 SD 选项、E2E 选项、ARXML 导入 | Vector / EB / `vsomeip` 能过 ECU 互操作和 OEM 扩展。这里是「线格式能组包」 |
| UDP | `ITransport`：长度前缀放在同一个数据报里，对端不可达则 `Send` 返回 false。中继事件驱动，可选 AEAD | 多流、默认开启的加密 | ngtcp2 QUIC 不进默认构建。可选构建在握手完成后传 DATAGRAM 与一条双向流；测试机上回环各 64 字节 |

**优点。** 单机核心不链接 Fast DDS、Cyclone、Zenoh、OpenSSL。这些库的线程、分配器和 CVE 留在网关进程外面，这是 [01 §12](01-architecture.md) 的边界，代码和这句话一致。CDR 的 `Codec` 路径在 [32](32-cdr.md) 里测到约 7–13 GB/s（视端序和方向），只在出边界时付这笔钱。自由函数路径约 1 GB/s，留给低频。

**缺点。** 「和 ROS 2 / DDS / AUTOSAR 互通」在产品意义上仍是子集：已能订变长用户样本，SEDP QoS 不兼容会拒绝匹配，服务 topic 可映射到现有请求/响应通道。完整可靠、厂商 DDS PKI 与 `rmw` 仍缺。手写 CDR 和 RTPS 子集要自己守端序和填充，主流栈这些坑已经在互操作测试里踩过。FlatBuffers 同样是零解析布局，工具链（schema 演化、多语言、反射）比 `.kidl` 成熟；Keel 多出来的是「同一类型在槽里直读、在边界上收成 CDR」，不是「发明了零拷贝」。

### 3.8 框架服务

**参数。** 两份 slab，原子索引指向已发布的那份。读者先钉住再复验索引，写者复用一块 slab 前要等它的读者归零。`Get` 单字段可能跨版本；要 kp/kd 来自同一次提交，用 `Snapshot`。`CommitParams` 对调用方已经拿在手里的若干 `ParamSet` 先全部校验，再提交；超时则一个都不写。没有网络往返。对照 ROS 2 参数服务：那边能跨进程、能按节点推送，读者也可能观察到部分更新。这里的一致性更硬，范围只到同一地址空间里调用方递进来的对象。

**降级与健康。** `health.h` 的看门狗只上报 `kOk` / `kDegraded` / `kFatal`，不 `fork`、不重启。`Beat()` 无锁，恢复由下一次 `Check()` 观测。`ClockHealth` 把墙钟跳变和单调钟停摆分开，异常锁存默认 1 s，避免 10 ms 的脉冲被 Supervisor 的防抖吃掉；监控自己停采样则报 `kUncertain`（[63](63-clock-health.md)）。`Supervisor` 的规则、级别和动作全由调用方声明，中间件执行防抖、失败即升级、静默后逐级恢复（[29](29-supervisor.md)）。

对照 systemd 看门狗和 AUTOSAR PHM：那些会重启进程或切换到预认证的安全状态。Keel 把「重启」留在 launch 层，把「最小风险策略」留在应用。好处是安全决策不会藏在库里；坏处是只接上中间件、没有人写降级链时，系统不会自己变安全。

**录制回放。** 文件魔数 `KEELREC`，版本 1，记录自带长度和 CRC-32C，默认不 `fsync`。截断只丢掉最后一条未写完的记录；CRC 失败则播放器停止，不再猜测下一帧边界。回放按录制时间戳重定基准，可倍速，也可关闭定时（[67](67-replay.md)）。

对照 rosbag2 / MCAP：MCAP 已是 ROS 2 的默认 bag，Foxglove 和 Lichtblick 直接打开。KEELREC 的写路径没有压缩库、没有索引，崩溃窗口只剩用户态缓冲。代价是不能丢进现成的可视化工具，要另做转换。这和 [01 §13](01-architecture.md)、[16](16-dependencies.md) 里「录制格式用 MCAP」的设计不同，以 `recorder.h` 为准。

**C ABI 与插件。** 稳定边界在 `capi.h`，逻辑仍在 C++ 头里。插件用 `dlopen`。头文件里的函数级 static（loan 计数、CDR 注册表）在每个 DSO 各有一份，宿主必须 `-rdynamic`，否则插件改的是自己的副本，宿主读到的仍是 0。`LoadPlugin` 在注册前检查锚点符号，缺失就拒绝加载（`dso.h`）。对照 ROS 2 component container 和 iceoryx2 的官方多语言绑定：这边的 C ABI 是唯一跨模块边界。`bindings/rust` 与 `bindings/python` 包这一层。`proto/keel-dp` 只是数据面算法的参考实现。

---

## 4. 小功能与策略

这些决定散落在大模块里，但每条都是单独的取舍。

| 策略 | 具体做法 | 对照主流时的差异 | 代价 |
|---|---|---|---|
| 失败要响 | 不兼容 QoS、多发布者、LET 配 `latest`、认证模式不一致、布局哈希不一致，全部拒绝启动或拒绝 `Open` | DDS / ROS 2 里不少组合会降级继续跑 | 迁移现有系统时，启动期比运行期更痛 |
| 绝对节拍 | 下次唤醒点是 `next += period`，不是「本次花了多久再加一个周期」 | 相对睡眠会把超期累积进相位 | 落后时连续补 tick，CPU 瞬间打满；这是确定性的一部分 |
| 创建期线程属性 | 栈、`EXPLICIT_SCHED`、FIFO/RR、优先级写进 `pthread_attr_t` 再 `pthread_create` | 很多框架先 `std::thread` 再 `setschedparam`，中间有一段默认策略窗口 | `DEADLINE` 没有 pthread 属性位，只能在线程入口第一件事里 `sched_setattr`，出生瞬间仍是 `OTHER` |
| 无权限不失败 | 没有 `CAP_SYS_NICE` 时丢掉调度属性重建线程，错误码留下 | 车规进程通常直接拒绝启动 | 开发机上「看起来跑起来了」不等于实时策略生效。要看 `priority_applied` |
| DL 形状收窄 | 只支持 deadline = period、每线程一个实体 | 内核还支持 deadline < period、GRUB | 加载期不算整机带宽总和：分母含本进程看不见的实体 |
| nice 与实时类互斥 | FIFO/RR 再写非零 nice，`Start` 直接拒绝 | CFS 的 nice 和实时优先级经常被配在一起，后者完全不看 nice | 部署文件少一种「看起来能用」的组合 |
| 读者页按 4 KB 隔离 | 每个读者独占一页，只把自己那页映射成可写 | iceoryx 的共享控制块更省 | 小消息、多订阅者时共享内存的大头是控制页 |
| 槽位数取 2 的幂 | 预算和环用同一套取整 | 按「深度 × 尺寸」估算会系统性偏小 | 声明 depth = 3 时实际槽位是 4 |
| 历史深度服务 LET | `depth_min = ceil(jitter_bound / source_period) + 1`，不够就拒绝 | 默认 keep-last 1 在 LET 下会把「t 时刻该读的那帧」覆盖掉，而且不报错 | 感知通道不能顺手标成 LET |
| 相位只在进程内 | 跨进程边默认拒绝 | DDS 不关心你的进程边界 | 跨进程链路要自己变成事件，不能假装还在同一张静态表里 |
| 周期必须谐波 | 100 Hz 依赖 30 Hz 拒绝，不把快的改成慢的 | 执行器常把「来晚了的上游」当成普通超时 | 传感器节拍要在设计时对齐 |
| 服务头不长 | v1 到 v2 仍是 32 B，类型哈希替换 `sent_ns` | 加字段通常加长帧，预算和旧读者一起坏 | 丢了发送时间戳。往返由客户端自己打点 |
| 类型只追加 | 旧字段的名字、偏移、大小必须原样保留 | protobuf 可以保留字段号并改语义（不推荐，但做得到） | 改语义必须换类型名 |
| 密钥不进仓库 | `auth: mac64` 只声明模式；16 字节密钥走 keyring | 不少示例把 PSK 写在 YAML 里 | 部署和密钥是两条交付路径，缺一条就会 fail-closed |
| 毒化锁存 | 连续损坏或认证失败之后，通道返回 `kPoisoned` | 很多栈每帧独立判 CRC，坏一阵又自己好 | 恢复要显式处理，不能靠下一帧碰运气 |
| 网关定长 | 通道没有「本帧实际长度」，网关按槽长搬 | DDS 样本自带长度 | 变长消息要把长度编进载荷。短帧右侧补 0 |
| 录制不 fsync | 一条记录是拼帧、CRC、写流 | rosbag2 可以换存储插件并做索引 | 崩溃丢掉尾缓冲；换来的是写路径不跟磁盘排队 |
| 回放重定基准 | 按录制间隔播放，序号和 E2E 不伪装成原始在线帧 | 有的回放直接重发原始包，把旧 CRC 也带上 | 在线消费者要能接受「这是回放」 |
| 插件单例可见性 | 宿主导出动态符号，否则拒绝加载 | 一般插件教程不提 `STB_GNU_UNIQUE` | 忘记 `-rdynamic` 时，故障从「计数永远是 0」变成装配失败 |
| 单机核心无第三方运行时库 | 不链接 yaml-cpp、spdlog、protobuf、OpenSSL、ngtcp2 | ROS 2 / DDS 的依赖树就是产品的一部分 | 跨机加密、标准 bag、完整 YAML 都得自己做或放在别的进程。日志环（[17 §4](17-selfbuild-analysis.md) 提到的那条）当前树里没有 |

---

## 5. 性能差怎么读

下面每一行都是 **Keel 自己的两条路径**，不是「比 Fast DDS 快多少」。测量条件在被引用的文档里，换机器、换隔离核，数字会变。

| 问题 | 实测 | 出处 |
|---|---|---|
| 小消息该不该 Loan？ | 64 B：Loan 63 ns，Publish 4 ns | [26](26-loan.md) |
| 大消息该不该 Loan？ | 1 MB：Loan 55 ns，Publish 40 µs，约 738 倍 | [26](26-loan.md) |
| 零拷贝之后，延迟还跟帧长有关吗？ | 看见首字节：1 MB 与 64 B 同为 p99 0.52 µs 这一档。读完 1 MB 仍要按内存带宽付 40 µs 以上 | [48](48-lat-1mb.md) |
| 阻塞等待能不能当 15 µs 的承诺？ | 无 RT 的共享机上，同一配置的 p99 可以差一个数量级。15 µs 只在隔离核 + `SCHED_FIFO` + `mlockall` 下讨论，这条至今没有「条件完全符合」的台账 | [31](31-latency-criteria.md) |
| 想要自旋的延迟、又不想占满核？ | 相位锁定 p99 0.58 µs，CPU 4.8%；纯自旋 p99 0.52 µs，CPU 100% | [31](31-latency-criteria.md) |
| CRC 该不该常开？ | 64 KB 槽位校验约 +4.6 µs | [71](71-ring-integrity.md) |
| MAC 该不该常开？ | 约 90 ns + 0.75 ns/B。10 kHz、1% 单核 → 帧长约 1 KB 封顶 | [72](72-channel-auth.md) |
| CDR 放不放进控制环？ | `Codec` 约 7–13 GB/s，仍然是整帧重写。控制环走 POD 直读，CDR 只放网关 | [32](32-cdr.md) |

和主流比，能说死的只有机制，不能说死的是倍数：

- **对 iceoryx2。** x86 同口径 64 B / 1 kHz / notify / 600000 样本，双方绑 cpu0/cpu1：Keel p99 30.321 µs，iceoryx2 p99 30.031 µs，比值 1.0097，目标 0.85，as-measured FAIL。16 订阅者扩展比仍未测。大帧、单读者、需要「借到就独占」时，引用计数的 loan 更合适，Keel 的 `latest` 会多一次拷贝。
- **对 ROS 2 默认 RMW。** 默认同机路径含序列化和队列。Keel 同机不序列化，过载时丢旧帧并计数，而不是把队列堆长。Autoware 那类「端到端几百毫秒」里，算法占大头，不能把差额记成中间件的胜利。跨机 UDP 数据报上限 8192 字节，中继按 1200 字节分片；DDS 可靠大消息仍不是这条路径的同口径对照。
- **对 Zenoh / QUIC。** 它们的卖点是跨主机、多流、不队头阻塞。可选构建把这件事交给 ngtcp2 与 wolfSSL，握手完成后 `latest` 走 DATAGRAM、`queue` 走一条双向流。默认构建不链接这两套库，UDP 路径仍然没有拥塞控制，丢包行为是「这一包没了」。
- **对 Connext Cert / 厂商 SOME/IP。** 性能不是差距所在。差距是认证证据、ARXML、和真实 ECU 的互操作记录。Keel 这些都没有。

---

## 6. 设计稿和今天的代码

读 [01](01-architecture.md)、[03](03-runtime.md)、[16](16-dependencies.md)、[17](17-selfbuild-analysis.md) 时，以这一表的右列判断现状：

| 设计稿里的说法 | 今天的代码 |
|---|---|
| 跨机默认 QUIC（ngtcp2，DATAGRAM 或每通道一条流），TLS 只在跨机构建里链接 | 默认传输仍是共享内存，默认构建不链接 ngtcp2 与 wolfSSL。`KEEL_WITH_NGTCP2` 打开且缺任一库时配置失败。打开之后先完成 TLS 1.3 握手，再让 `latest` 走 DATAGRAM、`queue` 走一条双向流。测试机上回环读回 64 字节 datagram 和 64 字节流 |
| 25 GbE 以上走 RDMA | 选型仍是 rdma-core。`KEEL_WITH_RDMA` 默认关；打开但找不到库则配置失败。部署写成 `transport: rdma` 且有活动端口时，建一对 RC，把 64 字节写进对端注册内存再读回。没有 RNIC、也加载不了 `rdma_rxe` 时测试打印 `SKIP need=rdma` 并退出 77。`172.30.2.34` 上用回环 `rxe0` 读回了 64 字节。默认 `transport` 不变 |
| 录制用 MCAP，压缩放在独立进程 | 核心仍写 KEELREC，写满拒绝。找到 libmcap 与 zstd 才编译 `keel-rec`，压缩只发生在这个进程。它读 KEELREC 或一条已有通道段，按 `max_bytes` 轮转。测试机上小 `max_bytes` 写出两个分片。没有库时 `keel rec --mcap` 明确失败 |
| 运行时不解析 YAML，`keel-gen` 产出二进制配置 | `keel-gen --graph --deploy --emit-bin` 写出 KEELBIN3。`keel-run` 看到魔数就 `LoadGraph`，这条路径不调用 YAML 解析器。`yaml.h` 仍供 `keel-gen` 与 `keel-cli` 校验 |
| 图文件和部署文件分开 | 拓扑与部署分两份 YAML，生成器合成一份 `GraphSpec`。运行时只看见这一份 |
| `pool` 执行器、work-stealing | `type: pool` 启用 `WorkPool`（有界、满了拒绝并计数）。`GraphRunner` 与 `LetExecutor` 仍单线程 |
| 动态发现用 Unix 域套接字或 mDNS | 共享内存注册表之外有 `UdsRegistry`。不引入 mDNS |
| LET 的时间基准是 gPTP | 不自研 gPTP。`LetExecutor` 可选 `steady`、`CLOCK_TAI`（外部 linuxptp）或 `SimClock`。时钟不确定或 sync age 超限时拒发并计数 |
| Rust 语言绑定、Python 不官方支持但 C ABI 已接好脚本语言 | `bindings/rust` 覆盖 publish/subscribe、loan/borrow、scheduler、param。`bindings/python` 用 ctypes 包 C ABI。`keel-gen --rust` 写出布局常量。`examples/cabi_frame.py` 仍可对一条已有通道读一帧 |
| 日志环替代 spdlog | `LogRing`：固定槽、热路径不分配、写满丢弃并计数、可整体关闭。不链接 spdlog |
| iceoryx2 作数据面后端 | 已决定移除。数据面就是 `dp/ring.h`，不把 iceoryx2 加回构建 |

---

## 7. 这份对照会在哪里过期

方案行以头文件开头的注释为准。某块从「子集」变成「能和 Fast DDS 互通」或「默认构建链上 ngtcp2」时，改本篇对应的行，并改 [00 索引](00-index.md) 那一行的摘要。

性能行只许引用 `docs/` 里已经写明平台和用例的数字，以及 `metrics/measured.json`。16 订阅者对 iceoryx2、或 UDP 对 Cyclone 的同交换机 p99 仍未进台账。
