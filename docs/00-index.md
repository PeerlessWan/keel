# 00 · 文档索引

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-23。

> 本文件是文档集的唯一入口：**除本文件外，每篇 `docs/*.md` 都必须在下面的表里出现一行**，
> 新增文档时在同一个改动里加行。表里的"验证状态"是**该文档结论**的证据状态，不是它描述的
> 代码的状态。
> 链接与表格形式由 `python tools/check_docs.py .` 校验；指标数字由
> `python tools/check_metrics.py .` 校验；台账记录由 `python tools/check_measured.py .` 校验。

---

## 1. 文档总表

| # | 文档 | 一句话 | 验证状态 | 平台 |
|---:|---|---|---|---|
| 01 | [总体架构](01-architecture.md) | Keel 由哪些部分组成、边界在哪、为什么这样切；机制细节见 03 | 已验证 | Linux（x86-64 / aarch64） |
| 02 | [核心 API](02-api.md) | 按 `include/keel/` 逐节改写的实际 API，含与设计稿的逐条差异 | 已验证 | Linux（x86-64 / aarch64） |
| 03 | [运行时内核](03-runtime.md) | 「怎么实现」：传输选择、零拷贝内存、执行与调度、时间同步、预算分解 | 已验证 | Linux（x86-64 / aarch64） |
| 04 | [安全设计](04-safety.md) | 功能安全 / SOTIF / 信息安全与确定性执行；条文以二手交叉验证为主 | 未验证 | Linux（x86-64 / aarch64） |
| 05 | [竞品与定位](05-prior-art.md) | 2026-12 生态核实、五类空白、机会窗口、明确不做 | 未验证 | Linux（x86-64 / aarch64） |
| 06 | [路线图与决策](06-roadmap.md) | 里程碑、北极星指标、风险与 6 个开放决策 | 未验证 | Linux（x86-64 / aarch64） |
| 07 | [领先性设计](07-leading-edge.md) | 「领先」的可测量定义、LET、AOT 图编译、硬件亲和、尾延迟工程 | 未验证 | Linux（x86-64 / aarch64） |
| 08 | [性能工程](08-performance.md) | 度量口径三分、预算分解、基准方法论、CI 性能门禁 | 已验证 | Linux（x86-64 / aarch64） |
| 09 | [代码质量手册](09-code-quality.md) | 命名、API 规则、并发写法、Review 清单、反面教材 | 未验证 | Linux（x86-64 / aarch64） |
| 10 | [稳定性验证](10-verification.md) | 故障模型、注入矩阵、长稳、确定性回归、发布门禁的定义 | 未验证 | Linux（x86-64 / aarch64） |
| 11 | [指标目录与对比协议](11-metrics.md) | 31 项指标、度量点定义、公平对比协议、反作弊清单；唯一数字源是 `metrics/catalog.json` | 已验证 | Linux（x86-64 / aarch64） |
| 12 | [设计审计](12-audit.md) | 对竞品是否达到「碾压」的审计记录（保留原文，不改判） | 未验证 | Linux（x86-64 / aarch64） |
| 13 | [碾压路线](13-crush-plan.md) | 只打性能与稳定性的 90 天作战方案与止损条件 | 未验证 | Linux（x86-64 / aarch64） |
| 14 | [完全重构评估](14-rebuild-from-scratch.md) | 不用 iceoryx2 自研数据面的代价、收益、14.5 人月预算 | 未验证 | Linux（x86-64 / aarch64） |
| 15 | [数据面规格](15-datapath-spec.md) | 内存布局、并发协议、seqlock 踩坑、不变量、原型实测数字 | 已验证 | Linux（x86-64 / aarch64） |
| 16 | [外部依赖登记册](16-dependencies.md) | 「说自研之后还剩哪些不是我们写的」：三档依赖政策 | 已验证 | Linux（x86-64 / aarch64） |
| 17 | [自研优劣势](17-selfbuild-analysis.md) | 17 个自研模块逐项对比主流：3 条真优势、2 条结构性劣势 | 未验证 | Linux（x86-64 / aarch64） |
| 18 | [未解问题](18-open-problems.md) | 距离「全面超越」还剩什么：硬缺口、待证伪假设、战略矛盾 | 未验证 | Linux（x86-64 / aarch64） |
| 19 | [全量测试矩阵](19-test-matrix.md) | 10 层测试、性能用例、故障注入、5 级流水线的「测什么、怎么测」 | 未验证 | Linux（x86-64 / aarch64） |
| 22 | [POSIX 移植审计](22-posix-portability.md) | 移植前审计记录（4 P0 / 6 P1 / 3 P2）+ §13 三台真机复核 | 已验证 | Linux（x86-64 / aarch64） |
| 23 | [API 参考](23-api-reference.md) | 逐头文件的公开 API 签名与注释；由 `tools/gen_api_docs.py` 生成（**勿手改**） | 部分验证 | Linux（x86-64 / aarch64） |
| 25 | [API 漂移报告](25-api-drift.md) | 设计稿 42 条契约与 `include/keel/` 的逐项对账 | 已验证 | Linux（x86-64 / aarch64） |
| 26 | [发布侧零拷贝（Loan）](26-loan.md) | `Loan` 的 API、语义决策、盈亏平衡点（1–64 KB）与已知限制 | 已验证 | Linux（x86-64 / aarch64） |
| 27 | [Context](27-context.md) | 部署图 → 运行期通道：Build 期校验、类型哈希、与设计稿的差距 | 已验证 | Linux（x86-64 / aarch64） |
| 28 | [组件图与相位调度](28-graph.md) | `NodeSpec` / `BuildSchedule` / `GraphRunner`：相位、周期、跨进程规则 | 已验证 | Linux（x86-64 / aarch64） |
| 29 | [Supervisor](29-supervisor.md) | 降级链执行器：防抖确认、动作超时升级、逐级恢复、动作收尾 API 与有界析构、已知不足 | 已验证 | Linux（x86-64 / aarch64） |
| 30 | [Sanitizer 验证](30-sanitizers.md) | ASan + UBSan / TSan 全量跑批与修复记录 | 部分验证 | Linux（x86-64） |
| 31 | [延迟判据](31-latency-criteria.md) | M-LAT-02 按读者模态（阻塞 / 自旋 / 相位锁定）重定义与重测 | 部分验证 | Linux（x86-64，KVM guest） |
| 32 | [CDR 编解码](32-cdr.md) | 零拷贝 POD ↔ DDS CDR 的边界转换、跨字节序黄金字节、吞吐实测 | 已验证 | Linux（x86-64 / aarch64） |
| 33 | [aarch64 全量验证](33-arm-verification.md) | Jetson AGX Thor 上的 Release 全量跑批 + ARM 三条编译期前提取证 | 部分验证 | Linux（aarch64，Jetson AGX Thor） |
| 34 | [aarch64 sanitizer 验证](34-arm-sanitizers.md) | ARM 上 TSan 有完整跑批、ASan/UBSan 仍缺：哪些结论只能靠 x86 外推 | 部分验证 | Linux（aarch64，Jetson AGX Thor） |
| 36 | [RK3588 全量验证](36-rk3588-verification.md) | RK3588 / 8 核 / g++ 11.4 / CMake 3.22 上的全量 ctest 与告警面 | 部分验证 | Linux（aarch64，RK3588） |
| 37 | [RK3588 长稳测试](37-rk3588-soak.md) | 30 min soak 下的内存 / fd / 延迟漂移与回收行为 | 部分验证 | Linux（aarch64，RK3588） |
| 39 | [指标台账口径](39-metrics-ledger.md) | schema 2：一条记录长什么样、怎么校验、这份台账能回答什么 | 已验证 | Linux（x86-64 / aarch64） |
| 40 | [部署配置的 YAML 子集](40-yaml.md) | `keel::yaml` 的语法边界、带行列号的错误、到 `GraphSpec` 的映射 | 已验证 | Linux（x86-64） |
| 43 | [相位锁定读](43-phase-lock.md) | 把 `lvis_sweep` 的 phase 模态做成 `keel::PhaseLock` 与自校准规则 | 部分验证 | Linux（x86-64，KVM guest） |
| 44 | [统一门禁](44-gate.md) | `gate.sh` / `gate_all.sh` 的分级、产物与失败判读 | 部分验证 | Linux（x86-64 / aarch64） |
| 47 | [aarch64 读侧屏障重验](47-arm-barrier-verify.md) | `dmb ishld` 的指令级对照与反例级压力测试：去掉屏障即复现撕裂 | 部分验证 | Linux（aarch64，Jetson AGX Thor） |
| 48 | [1 MB 跨进程延迟补测](48-lat-1mb.md) | M-LAT-03 / 04 / 08 的补测与算术：15 µs 对 `L_full` 物理不可能；按路径拆目标已于 2026-12-16 落地（[31 §11](31-latency-criteria.md)） | 部分验证 | Linux（x86-64，KVM guest） |
| 49 | [W5 混合负载抖动](49-jit-w5.md) | M-JIT-02 / 03 的正式口径：W5 拓扑的 p99.9 为什么至今没有基线，`--gate` 只判放大倍数 | 未验证 | Linux（x86-64 / aarch64） |
| 50 | [服务声明（缺口分析）](50-service-declaration.md) | 部署图没有服务声明时，预算 / 校验 / Context 装配各自漏掉什么；落地前的测量计划与落地后的复核 | 未验证 | Linux（x86-64 / aarch64） |
| 51 | [72 小时长稳](51-soak-72h.md) | 30 min 已 PASS；2026-12-22 的 72 h 长跑在 1.69 h 时停掉，不得改 M-ROB-04 | 部分验证 | Linux（aarch64，RK3588；30 min PASS，72 h 未跑满） |
| 51b | [72 h 启动记录](51-soak72.md) | 一次真正脱离 SSH 会话的 72 h 启动：命令、PID、脱离会话的验证、前 10 分钟采样、看护字段、72 h 后怎么判读 | 部分验证 | Linux（aarch64，RK3588） |
| 52 | [故障注入矩阵](52-fault-matrix.md) | F01–F10 每一条「怎么注入 / 多久发现 / 发现了什么 / 有没有静默损坏」 | 未验证 | Linux（x86-64 / aarch64） |
| 53 | [模糊测试](53-fuzzing.md) | 4 个 fuzz 目标的短跑证据，以及 `- - -` 递归栈溢出这个真 DoS 的定案与修复 | 部分验证 | Linux（x86-64；ARM 仅短跑） |
| 54 | [跨进程测试套件](54-xproc.md) | `scripts/xproc.sh` 的 9 个跨进程用例、4 种敌意环境与"撕裂即失败"判据 | 部分验证 | Linux（x86-64） |
| 55 | [`.kidl` 与 `keel-gen`](55-kidl.md) | `.kidl` 的语法与四类生成物、三道编译期门禁、生成期诊断、与裸 schema 的取舍 | 已验证 | Linux（x86-64） |
| 56 | [部署层的服务声明](56-service-spec.md) | `deploy::ServiceSpec`：字段决策、7 个服务错误码的真实输出、服务段进预算的手算式 | 部分验证 | Linux（x86-64） |
| 57 | [两个测试的校准与定案](57-test-calibration.md) | `fuzz_yaml` 与 `jit_w5` 为什么被摘下 ctest、怎么定案修好，附带一个真栈溢出 DoS | 已验证 | Linux（x86-64，16 核） |
| 58 | [网关 CDR 桥](58-gateway-cdr.md) | Keel 通道 ↔ 裸 CDR 的双向闭环：三尺寸关系、bool/端序决策、失败计数与 1 KB/64 KB 吞吐 | 已验证 | Linux（x86-64） |
| 59 | [部署层的执行器（绑核 / 调度策略）](59-deploy-cores.md) | `deploy::ExecutorSpec`：校验为什么分两层（静态 / Build 期）、`ExecutorSpec → ScheduleConfig` 的映射与 `pool` 轮转选核、线程栈不进内存池的决策、`profiles` 该由谁做 | 已验证 | Linux（x86-64，16 核） |
| 60 | [部署 profile（同一份图，多套部署）](60-profiles.md) | `Profile`：覆盖白名单为什么只有三项时间参数、覆盖后为什么必须重跑 `Validate`、审计输出与错误码原文，以及"profile 不是多环境万能开关"的诚实评估 | 已验证 | Linux（x86-64，16 核） |
| 61 | [keel-run：部署图变成真在跑的进程](61-keel-run.md) | `tools/keel_run.cc`：运维要的那一屏（`--print-plan` 的线程/绑核/周期/预算）、停机为什么必须对准发布相位（排空窗口）、`source 帧数 == sink 帧数` 与 SIGINT 后 `/dev/shm` 无残留的实测，以及退出码 2/3/4/5 的界线 | 已验证 | Linux（x86-64，16 核） |
| 62 | [E2E 帧认证](62-e2e-auth.md) | 给 CRC 补上"这帧是谁发的"：SipHash-2-4 整帧标签为什么能挡住"知道 DataID 且重算 CRC"的伪造（F04）、keyed CRC 为什么必然失败、密钥管理的威胁模型、1 KB/64 KB 实测吞吐，以及"还缺什么才算完整"的清单 | 已验证 | Linux（x86-64，16 核） |
| 63 | [时钟健康度](63-clock-health.md) | 给 `ClockMonitor` 找消费者：停摆/跳变怎么判型、`kUncertain` 与锁存、Supervisor 分级接线与 F08 复现证据 | 部分验证 | Linux（x86-64） |
| 64 | [GraphRunner 挂起检测与健康统计](64-runner-health.md) | 单线程执行器为什么不能靠计数发现挂起：心跳时间戳、2×period 判据、F05b 实测与零新增时钟调用的开销 | 已验证 | Linux（x86-64，16 核） |
| 65 | [服务载荷的类型标识](65-service-type.md) | `ServiceSpec::request_type/response_type`：线格式 v1→v2（头仍是 32 B，`sent_ns` 让位给 `type_hash`）、同尺寸换序在加载期与逐消息两层被拒、`type_hash=0` 的向后兼容与 fail-closed 规则、以及"服务该不该像通道一样强制类型"的结论 | 已验证 | Linux（x86-64，16 核） |
| 66 | [创建期线程属性：SCHED_RR / nice / 线程栈](66-sched-attrs.md) | 执行器映射层最后三个"表达不了"的字段怎么落地：`pthread_attr_t` 的创建期顺序、非特权 EPERM 发生在 create 而不是 set 的证据、RR 时间片与 1 kHz 环的结论、nice 矛盾为什么判错误、真线程池为什么不做 | 已验证 | Linux（x86-64，16 核，非 root） |
| 67 | [录制回放（Player 定时回放）](67-replay.md) | 把 KEELREC v1 按录制时序重新灌回通道：时间戳重基、倍速、`preserve_timing=false`、序号/E2E 决策、多通道顺序、端到端 `kLost` 统计与诚实价值评估 | 已验证 | Linux（x86-64，16 核） |
| 68 | [Merger：多通道时间对齐](68-merger.md) | 窗口等"到齐"还是等"关窗"（各自代价）、掉队写者为什么不阻塞但会断流、`many=true` 为什么既不是它的替代品也不是它的实现、17 个用例的真实结果，以及这个模块今天该不该存在 | 已验证 | Linux（x86-64，16 核） |
| 69 | [aarch64 终验：Jetson Orin 整树复验](69-arm-final.md) | 本轮新增 7 个（弱内存序敏感的）模块在 aarch64 上的第一次整树复验：`-Werror` 77 target 0 error 0 warning、42 个公开头自包含、72 项 ctest **全绿**（257.58 s）、重点 9 项各 3 遍、aarch64 TSan 4 个二进制 0 报告（含 ASLR 对照与本机"不需要 `-R`"的实测），以及"空绿反证"（20450 / 127 / 135 / 130 项真实检查数）；末尾按"执行了不同指令且自洽测试抓不到"给出风险排序：**ring 的硬件 CRC 路径**第一、graph 的 health 快照契约第二 | 已验证 | Linux（aarch64，Jetson Orin，14 核） |
| 70 | [RK3588 整树复验](70-rk3588-final.md) | 整棵树在 GCC 11.4 / CMake 3.22 上的复验：`-Werror` 0 warning、62 项 ctest 61 过 1 红（`phase_test` 时序判据）、GCC 11 门槛与"带常驻负载"条件说明 | 部分验证 | Linux（aarch64，RK3588） |
| 71 | [环层槽位完整性校验（可选 CRC-32C）](71-ring-integrity.md) | 关掉 F02 的"环层无 CRC"：CRC 数组放哪、为什么默认关、`kCorrupt` 为什么不复用 `kTorn`、Loan 为什么在 Commit 时算、Borrow 为什么照样验、64 B~64 KB 的实测代价与"什么时候该开"的判据（N=4 KB / M=10 kHz），以及正面回应"这不该在 E2E 层做吗" | 已验证 | Linux（x86-64，16 核） |
| 72 | [数据面帧认证：把认证接进通道](72-channel-auth.md) | 关掉 F04 在产品层的敞口：密钥为什么不进部署图（AuthKeyring + 三种来源的威胁模型）、fail-closed 与 `auth_rejections`、单向开启为什么在 Open 阶段就被点名（认证模式参与段布局）、与 E2E CRC 的分工决策（MAC 覆盖整帧 ⇒ 接收侧不再算 CRC）、实测 `128 ns + 0.851 ns/B` 与"什么帧大小以下可以开"的判据（10 kHz → ≤1 KB），以及默认关 / 按通道开 mac64 的结论 | 已验证 | Linux（x86-64，16 核） |
| 73 | [Sanitizer 验证（第二轮）](73-sanitizers-round2.md) | 本轮新增 7 个模块（ring 完整性 / channel 认证 / keel-run 等）的 ASan+UBSan 与 TSan 跑批：ASan 构建先被 GCC 13 `-Warray-bounds` 误报挡死（`-Werror` 把它升级成硬错误）、UBSan 真报 `Publish(nullptr, 0)`、TSan 真报 `fault_matrix_test` 的跨线程普通变量，以及 `LoadPlugin` / `clock_health` 这两处"没跑过 ≠ 干净"的盲区 | 部分验证 | Linux（x86-64，16 核） |
| 74 | [「测试没跑，ctest 却报通过」](74-silent-pass.md) | 三类"没跑"（环境 skip / 前置失败 / 判据没执行）为什么在日志里长得一样、统一用什么约定判，以及 5 处修复：跳过要写出 need/free 与"本次什么都没验证"、建段失败要按 errno 归因、汇总要单列 skip 数 | 已验证 | Linux（x86-64，16 核） |
| 75 | [三个「代码落了、没汇报」的 agent：交付审计](75-audit-orphans.md) | `manyfix` / `capidw` / `dslkeys` 三份孤儿交付的逐项实测：`many` 的 error 级拒绝（含 1 发布者与 YAML 路径）、`struct_size` 老尺寸不越界的 `PROT_NONE` 取证、行式 DSL 的 `auth`/`integrity` 与 `doctor` 按后缀读 YAML；以及最关键的一条——`cli_test.sh` 不在 ctest 却已红 2 项，所以「76/76 全绿」不覆盖本轮的行为证据 | 已验证（纯审计，未改代码） | Linux（x86-64，16 核） |
| 76 | [RTPS 最小子集：Header + DATA](76-rtps.md) | 线格式仍在 `rtps.h`。会话（SEDP、可靠、分片、inline QoS）在 `keel_net`，本机回环见 `gap_d_test`；对端缺席时跳过，见 [80](80-interop.md) | 部分验证 | Linux（x86-64） |
| 77 | [Jetson 上复验 80 项（aarch64 零失败）](77-arm-verify.md) | 整树 92 target 零警告；全量 ctest **80/80**（276.48 s）；rtps 字节序、sched_setattr syscall 号、布局指纹在 aarch64 上的实测；唯一覆盖缺口：无 CAP_SYS_NICE，DL 生效路径 2 项 skip | 部分验证 | Linux（aarch64，Jetson） |
| 80 | [互通对打](80-interop.md) | UDP、QUIC 回环、可选 RDMA、RTPS、ROS 2 桥和 SOME/IP。没有 DDS 二进制或 RDMA 设备时退出 77 | 部分验证 | Linux（x86-64 / aarch64） |
| 78 | [RK3588 离线：本轮未复验](78-rk3588-verify.md) | 板子 `172.30.3.55` 掉线的三条独立证据与三组对照（含 `10:21` 的推送残留旁证），以及"板子不在时还能做什么"：GCC 11.4 兼容性静态审查（C++20 语法/头文件 0 处、32 条 `offsetof` 进 `constexpr`、`SCHED_DEADLINE` 在 glibc 2.35 确有、浮点 `charconv` 仍是唯一硬门槛）、11 项 11.4↔13.3 差异的"静态可判 / 只能上机"四列判据、最低编译器要求未变，以及板子回来即可照抄的七步复验命令 | 未验证（板子离线，构建与 ctest 一项未跑） | Linux（aarch64，RK3588） |
| 79 | [当前方案对照](79-scheme-choices.md) | 按今天的代码列出大模块、小功能与策略的具体方案。§6 已按落地情况改写；iceoryx2 记为已决定移除 | 部分验证 | Linux（x86-64 / aarch64） |
| 79 | [API 契约漂移审计](79-audit-api.md) | U-nn 逐条对账；结构体字段、错误码表、函数签名 | 未验证 | Linux（x86-64 / aarch64） |
| 81 | [跨文档矛盾审计](81-audit-conflicts.md) | 10 个主题级矛盾，逐条判谁对 | 未验证 | Linux（x86-64） |
| 83 | [测试覆盖缺口审计](83-audit-tests.md) | 63 头映射、错误码触发、在册与不在册 | 未验证 | Linux（x86-64） |
| 84 | [数字一致性审计](84-audit-numbers.md) | 真值表 + 88 条不一致（过期 56 / 快照 28） | 未验证 | Linux（x86-64） |
| 86 | [跨层契约审计](86-audit-contracts.md) | 四层检查项矩阵；层间空隙 4 处 | 未验证 | Linux（x86-64） |
| 87 | [声明与证据审计](87-audit-claims.md) | A/B/C/D 分类；C 类会腐烂，D 类 8 条 | 未验证 | Linux（x86-64） |
| 88 | [构建与脚本审计](88-audit-build.md) | target 对账、CMake 选项、门禁可失败性 | 未验证 | Linux（x86-64） |
| 89 | [缺口关闭记录](89-gap-close.md) | 2026-12-22 正确性、产品接线、能力子集与本轮测量；未测项保持未测 | 部分验证 | Linux（x86-64 / aarch64） |
| 90 | [剩余 P0/P1 与性能](90-p0p1-perf.md) | 2026-12-23 剩余缺口、跨机默认 AEAD、加密/PHC/RPC 与对打绑核；未测项保持未测 | 部分验证 | Linux（x86-64 / aarch64） |
| 91 | [v0.1.0 发布说明](91-release-v0.1.0.md) | 首个对外版本：功能、本版修掉的缺陷、已知缺口、性能判定与升级注意 | 部分验证 | Linux（x86-64 / aarch64） |

> 表里的篇数不写死：`ls docs/*.md | wc -l` 的当前值就是总篇数（含本文件）。
> 机械校验：`python tools/check_docs.py .` 报出的 `BROKEN LINK` 为 0 即代表本表没有
> 指向不存在文件的链接。
>
> **编号不连续是正常的**：缺号是拆分时并入相邻篇留下的，不代表丢失，也不代表已验收。
> **当前没有文件的编号**（2026-12-16 17:0x 快照，随时会变）：`20`–`21`、`24`、`35`、`38`、
> `41`–`42`、`45`–`46`。**没有文件就不进表**：本表只索引已存在的文档，缺号落地时
> 按 §5 的规则各加一行。`74` 与本轮之前的 `73` 一样，此前只在 `docs/` 里、没进表，
> 本轮补上；`69` 是 aarch64 终验补进来的。
>
> **缺号里有一个是被代码引用的**：`include/keel/supervisor_config.h` 的文件头写
> "规格见 `docs/42-supervisor-config.md`"，但 `42` 至今没有文件——这是一条悬空引用
> （`.h` 注释不在 `check_docs.py` 的校验范围里）。要么补那篇文档，要么改注释，
> 两者必居其一；在那之前，`degradation` 配置层的行为以 `supervisor_config.h` 的注释
> 与 [29 §8.8](29-supervisor.md) 为准。

---

## 2. 验证状态口径

三档只描述**该文档的结论有没有实测证据**，与代码质量无关：

| 状态 | 判据 |
|---|---|
| **已验证** | 文档的核心结论有可复现的实测支撑（ctest / bench / 校验器），且当前没有已知反例 |
| **部分验证** | 有实测支撑，但存在已知未覆盖面：单平台、单机单次、有 FAIL 记录、或有明确未跑的用例 |
| **未验证** | 结论没有实测支撑：设计稿、规划、审计记录、清单与规范 |

`23-api-reference.md` 是**生成物**（`tools/gen_api_docs.py`），它的状态行由生成器模板
输出，**不要手改**——要改状态就改生成器再重新生成。本表里的「部分验证」指签名与
`include/keel/` 逐条一致，但不含行为验证。

---

## 3. 当前仍是「未验证」的文档

按上表口径，以下文档**没有任何实测结论**，读的时候请当成设计 / 记录而非证据：

- 论证与决策类：[04 安全设计](04-safety.md)、[05 竞品与定位](05-prior-art.md)、
  [06 路线图](06-roadmap.md)、[07 领先性设计](07-leading-edge.md)、
  [12 设计审计](12-audit.md)、[13 碾压路线](13-crush-plan.md)、
  [14 完全重构](14-rebuild-from-scratch.md)、[17 自研优劣势](17-selfbuild-analysis.md)、
  [18 未解问题](18-open-problems.md)
- 规范与清单类：[09 代码质量](09-code-quality.md)、[10 稳定性验证](10-verification.md)、
  [19 测试矩阵](19-test-matrix.md)
- 缺口与测量计划类（**结论是"还没有证据"，不是"已经不行"**）：
  [49 W5 抖动](49-jit-w5.md)（p99.9 口径未测）、
  [50 服务声明缺口](50-service-declaration.md)（落地前的分析；落地后的证据在
  [56](56-service-spec.md)）、[52 故障矩阵](52-fault-matrix.md)（F01–F10 无台账记录）

其中 [07](07-leading-edge.md) 的 LET 部分例外：逐字节一致性已由 `let_test` 在 x86-64 与
aarch64 各跑一遍验证，但尾延迟、端到端可声明、可认证性三项仍无真机证据，所以整篇仍记
「未验证」。

---

## 4. 会过期的数字：一律指向校验器

文档里**不写死**下面这些计数，只写"以哪条命令的输出为准"：

| 会过期的量 | 唯一来源 | 当前值（写这份索引时） |
|---|---|---|
| ctest 用例数、通过数 | `bash scripts/build_linux.sh` 的 ctest 汇总行 | 2026-12-23 三机全量见 [90](90-p0p1-perf.md)；同日冻结后 x86 冒烟见 [91](91-release-v0.1.0.md)。环境不满足的项记 skip，不算通过 |
| 公开头文件数 | `bash scripts/check_headers.sh` 的末行 | 66 个（2026-12-22 x86 复测 `OK: 66 个公开头文件全部自包含可编译`；`detail/`、`test/`、`*_impl.h` 按脚本规则排除） |
| 指标目录（31 项）与目标值 | `python tools/check_metrics.py --summary .` | 31 项 |
| 台账记录数、PASS/FAIL 分布 | `python tools/check_measured.py .` | 以该命令末行为准（2026-12-23 补测后为 101 measurements + 23 supporting） |
| 指标级判定（31 项怎么算） | 按台账逐条汇总 | 历史 FAIL 记录仍使对应指标保持 FAIL；本轮新测见 [90](90-p0p1-perf.md) |
| 文档链接与表格完整性 | `python tools/check_docs.py .` | 0 issue |

「当前值」只是**写这份索引那一刻**的快照，任何时候以命令输出为准；两者不一致时，
改文档而不是改命令。

---

## 5. 维护规则

1. **新增一篇文档 = 本表加一行**（编号、一句话、状态、平台四项都要有）。
2. 一句话摘要写"这篇回答什么问题"，不写"本文介绍了……"。
3. 状态升级必须有证据：从「未验证」升到「已验证」，要能在 `tests/` 或 `tools/` 里指出
   对应的用例或校验器。
4. 内部链接用相对路径（同目录直接写 `xx-name.md`，跨目录写 `../path`）；改文件名要
   同时改引用，`tools/check_docs.py` 会把断链打成 `BROKEN LINK`。
5. 历史审计记录（[12](12-audit.md)、[22](22-posix-portability.md)）**不删不改判**，
   结论变了就加"后续复核"小节，保留原文。
