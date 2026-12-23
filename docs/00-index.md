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
| 06 | [路线图与决策](06-roadmap.md) | 里程碑、北极星指标、风险与开放决策 | 未验证 | Linux（x86-64 / aarch64） |
| 07 | [领先性设计](07-leading-edge.md) | 「领先」的可测量定义、LET、AOT 图编译、硬件亲和、尾延迟工程 | 未验证 | Linux（x86-64 / aarch64） |
| 08 | [性能工程](08-performance.md) | 度量口径三分、预算分解、基准方法论、CI 性能门禁 | 已验证 | Linux（x86-64 / aarch64） |
| 09 | [代码质量手册](09-code-quality.md) | 命名、API 规则、并发写法、Review 清单、反面教材 | 未验证 | Linux（x86-64 / aarch64） |
| 10 | [稳定性验证](10-verification.md) | 故障模型、注入矩阵、长稳、确定性回归、发布门禁的定义 | 未验证 | Linux（x86-64 / aarch64） |
| 11 | [指标目录与对比协议](11-metrics.md) | 31 项指标、度量点定义、公平对比协议、反作弊清单；唯一数字源是 `metrics/catalog.json` | 已验证 | Linux（x86-64 / aarch64） |
| 12 | [数据面规格](12-datapath-spec.md) | 内存布局、并发协议、seqlock 踩坑、不变量、原型实测数字 | 已验证 | Linux（x86-64 / aarch64） |
| 13 | [外部依赖登记册](13-dependencies.md) | 「说自研之后还剩哪些不是我们写的」：三档依赖政策 | 已验证 | Linux（x86-64 / aarch64） |
| 14 | [全量测试矩阵](14-test-matrix.md) | 10 层测试、性能用例、故障注入、5 级流水线的「测什么、怎么测」 | 未验证 | Linux（x86-64 / aarch64） |
| 15 | [API 参考](15-api-reference.md) | 逐头文件的公开 API 签名与注释；由 `tools/gen_api_docs.py` 生成（**勿手改**） | 部分验证 | Linux（x86-64 / aarch64） |
| 16 | [发布侧零拷贝（Loan）](16-loan.md) | `Loan` 的 API、语义决策、盈亏平衡点（1–64 KB）与已知限制 | 已验证 | Linux（x86-64 / aarch64） |
| 17 | [Context](17-context.md) | 部署图 → 运行期通道：Build 期校验、类型哈希、与设计稿的差距 | 已验证 | Linux（x86-64 / aarch64） |
| 18 | [组件图与相位调度](18-graph.md) | `NodeSpec` / `BuildSchedule` / `GraphRunner`：相位、周期、跨进程规则 | 已验证 | Linux（x86-64 / aarch64） |
| 19 | [Supervisor](19-supervisor.md) | 降级链执行器：防抖确认、动作超时升级、逐级恢复、动作收尾 API 与有界析构、已知不足 | 已验证 | Linux（x86-64 / aarch64） |
| 20 | [延迟判据](20-latency-criteria.md) | M-LAT-02 按读者模态（阻塞 / 自旋 / 相位锁定）重定义与重测 | 部分验证 | Linux（x86-64，KVM guest） |
| 21 | [CDR 编解码](21-cdr.md) | 零拷贝 POD ↔ DDS CDR 的边界转换、跨字节序黄金字节、吞吐实测 | 已验证 | Linux（x86-64 / aarch64） |
| 22 | [指标台账口径](22-metrics-ledger.md) | schema 2：一条记录长什么样、怎么校验、这份台账能回答什么 | 已验证 | Linux（x86-64 / aarch64） |
| 23 | [部署配置的 YAML 子集](23-yaml.md) | `keel::yaml` 的语法边界、带行列号的错误、到 `GraphSpec` 的映射 | 已验证 | Linux（x86-64） |
| 24 | [相位锁定读](24-phase-lock.md) | 把 `lvis_sweep` 的 phase 模态做成 `keel::PhaseLock` 与自校准规则 | 部分验证 | Linux（x86-64，KVM guest） |
| 25 | [统一门禁](25-gate.md) | `gate.sh` / `gate_all.sh` 的分级、产物与失败判读 | 部分验证 | Linux（x86-64 / aarch64） |
| 26 | [aarch64 读侧屏障重验](26-arm-barrier-verify.md) | `dmb ishld` 的指令级对照与反例级压力测试：去掉屏障即复现撕裂 | 部分验证 | Linux（aarch64，Jetson AGX Thor） |
| 27 | [1 MB 跨进程延迟补测](27-lat-1mb.md) | M-LAT-03 / 04 / 08 的补测与算术：15 µs 对 `L_full` 物理不可能 | 部分验证 | Linux（x86-64，KVM guest） |
| 28 | [72 小时长稳](28-soak-72h.md) | 30 min 已 PASS；2026-12-22 的 72 h 长跑在 1.69 h 时停掉，不得改 M-ROB-04 | 部分验证 | Linux（aarch64，RK3588；30 min PASS，72 h 未跑满） |
| 29 | [故障注入矩阵](29-fault-matrix.md) | F01–F10 每一条「怎么注入 / 多久发现 / 发现了什么 / 有没有静默损坏」 | 未验证 | Linux（x86-64 / aarch64） |
| 30 | [模糊测试](30-fuzzing.md) | 4 个 fuzz 目标的短跑证据，以及 `- - -` 递归栈溢出这个真 DoS 的定案与修复 | 部分验证 | Linux（x86-64；ARM 仅短跑） |
| 31 | [跨进程测试套件](31-xproc.md) | `scripts/xproc.sh` 的 9 个跨进程用例、4 种敌意环境与"撕裂即失败"判据 | 部分验证 | Linux（x86-64） |
| 32 | [`.kidl` 与 `keel-gen`](32-kidl.md) | `.kidl` 的语法与四类生成物、三道编译期门禁、生成期诊断、与裸 schema 的取舍 | 已验证 | Linux（x86-64） |
| 33 | [部署层的服务声明](33-service-spec.md) | `deploy::ServiceSpec`：字段决策、7 个服务错误码的真实输出、服务段进预算的手算式 | 部分验证 | Linux（x86-64） |
| 34 | [网关 CDR 桥](34-gateway-cdr.md) | Keel 通道 ↔ 裸 CDR 的双向闭环：三尺寸关系、bool/端序决策、失败计数与 1 KB/64 KB 吞吐 | 已验证 | Linux（x86-64） |
| 35 | [部署层的执行器（绑核 / 调度策略）](35-deploy-cores.md) | `deploy::ExecutorSpec`：校验为什么分两层、`ExecutorSpec → ScheduleConfig` 的映射与 `pool` 轮转选核 | 已验证 | Linux（x86-64，16 核） |
| 36 | [部署 profile（同一份图，多套部署）](36-profiles.md) | `Profile`：覆盖白名单为什么只有三项时间参数、覆盖后为什么必须重跑 `Validate` | 已验证 | Linux（x86-64，16 核） |
| 37 | [keel-run：部署图变成真在跑的进程](37-keel-run.md) | `--print-plan`、停机对准发布相位、退出码 2/3/4/5 的界线 | 已验证 | Linux（x86-64，16 核） |
| 38 | [E2E 帧认证](38-e2e-auth.md) | SipHash-2-4 整帧标签、密钥管理威胁模型、1 KB/64 KB 实测吞吐 | 已验证 | Linux（x86-64，16 核） |
| 39 | [时钟健康度](39-clock-health.md) | 停摆/跳变怎么判型、`kUncertain` 与锁存、Supervisor 分级接线与 F08 复现证据 | 部分验证 | Linux（x86-64） |
| 40 | [GraphRunner 挂起检测与健康统计](40-runner-health.md) | 心跳时间戳、2×period 判据、F05b 实测与零新增时钟调用的开销 | 已验证 | Linux（x86-64，16 核） |
| 41 | [服务载荷的类型标识](41-service-type.md) | `ServiceSpec::request_type/response_type`、线格式 v2 与 `type_hash` 的 fail-closed 规则 | 已验证 | Linux（x86-64，16 核） |
| 42 | [创建期线程属性：SCHED_RR / nice / 线程栈](42-sched-attrs.md) | `pthread_attr_t` 的创建期顺序、非特权 EPERM、RR 时间片与 nice 矛盾 | 已验证 | Linux（x86-64，16 核，非 root） |
| 43 | [录制回放（Player 定时回放）](43-replay.md) | 按录制时序回灌：时间戳重基、倍速、多通道顺序与 `kLost` 统计 | 已验证 | Linux（x86-64，16 核） |
| 44 | [Merger：多通道时间对齐](44-merger.md) | 窗口等"到齐"还是等"关窗"、掉队写者、`many=true` 为什么不是它的实现 | 已验证 | Linux（x86-64，16 核） |
| 45 | [环层槽位完整性校验（可选 CRC-32C）](45-ring-integrity.md) | CRC 数组放哪、为什么默认关、`kCorrupt` 与实测代价 | 已验证 | Linux（x86-64，16 核） |
| 46 | [数据面帧认证：把认证接进通道](46-channel-auth.md) | 密钥为什么不进部署图、fail-closed、与 E2E CRC 的分工 | 已验证 | Linux（x86-64，16 核） |
| 47 | [Sanitizer 验证](47-sanitizers.md) | ASan+UBSan 与 TSan 跑批、真问题与设计固有报告 | 部分验证 | Linux（x86-64，16 核） |
| 48 | [「测试没跑，ctest 却报通过」](48-silent-pass.md) | 三类"没跑"为什么在日志里长得一样，以及统一的 skip / 失败约定 | 已验证 | Linux（x86-64，16 核） |
| 49 | [RTPS 最小子集：Header + DATA](49-rtps.md) | 线格式仍在 `rtps.h`。会话在 `keel_net`；对端缺席时跳过，见 [51](51-interop.md) | 部分验证 | Linux（x86-64） |
| 50 | [当前方案对照](50-scheme-choices.md) | 按今天的代码列出大模块、小功能与策略的具体方案 | 部分验证 | Linux（x86-64 / aarch64） |
| 51 | [互通对打](51-interop.md) | UDP、QUIC 回环、可选 RDMA、RTPS、ROS 2 桥和 SOME/IP。没有对端时退出 77 | 部分验证 | Linux（x86-64 / aarch64） |
| 52 | [缺口关闭记录](52-gap-close.md) | 2026-12-22 正确性、产品接线、能力子集与本轮测量；未测项保持未测 | 部分验证 | Linux（x86-64 / aarch64） |
| 53 | [剩余 P0/P1 与性能](53-p0p1-perf.md) | 2026-12-23 剩余缺口、跨机默认 AEAD、加密/PHC/RPC 与对打绑核 | 部分验证 | Linux（x86-64 / aarch64） |
| 54 | [v0.1.0 发布说明](54-release-v0.1.0.md) | 首个对外版本：功能、本版修掉的缺陷、已知缺口、性能判定与升级注意 | 部分验证 | Linux（x86-64 / aarch64） |

> 表里的篇数不写死：`ls docs/*.md | wc -l` 的当前值就是总篇数（含本文件）。
> 机械校验：`python tools/check_docs.py .` 报出的 `BROKEN LINK` 为 0 即代表本表没有
> 指向不存在文件的链接。编号从 00 连续排到 54。

---

## 2. 验证状态口径

三档只描述**该文档的结论有没有实测证据**，与代码质量无关：

| 状态 | 判据 |
|---|---|
| **已验证** | 文档的核心结论有可复现的实测支撑（ctest / bench / 校验器），且当前没有已知反例 |
| **部分验证** | 有实测支撑，但存在已知未覆盖面：单平台、单机单次、有 FAIL 记录、或有明确未跑的用例 |
| **未验证** | 结论没有实测支撑：设计稿、规划、清单与规范 |

`15-api-reference.md` 是**生成物**（`tools/gen_api_docs.py`），它的状态行由生成器模板
输出，**不要手改**——要改状态就改生成器再重新生成。本表里的「部分验证」指签名与
`include/keel/` 逐条一致，但不含行为验证。

---

## 3. 当前仍是「未验证」的文档

按上表口径，以下文档**没有任何实测结论**，读的时候请当成设计 / 记录而非证据：

- 论证与决策类：[04 安全设计](04-safety.md)、[05 竞品与定位](05-prior-art.md)、
  [06 路线图](06-roadmap.md)、[07 领先性设计](07-leading-edge.md)
- 规范与清单类：[09 代码质量](09-code-quality.md)、[10 稳定性验证](10-verification.md)、
  [14 测试矩阵](14-test-matrix.md)
- 缺口与测量计划类：[29 故障矩阵](29-fault-matrix.md)（F01–F10 无台账记录）

其中 [07](07-leading-edge.md) 的 LET 部分例外：逐字节一致性已由 `let_test` 在 x86-64 与
aarch64 各跑一遍验证，但尾延迟、端到端可声明、可认证性三项仍无真机证据，所以整篇仍记
「未验证」。

---

## 4. 会过期的数字：一律指向校验器

文档里**不写死**下面这些计数，只写"以哪条命令的输出为准"：

| 会过期的量 | 唯一来源 | 当前值（写这份索引时） |
|---|---|---|
| ctest 用例数、通过数 | `bash scripts/build_linux.sh` 的 ctest 汇总行 | 2026-12-23 三机全量见 [53](53-p0p1-perf.md)；同日冻结后 x86 冒烟见 [54](54-release-v0.1.0.md)。环境不满足的项记 skip，不算通过 |
| 公开头文件数 | `bash scripts/check_headers.sh` 的末行 | 以该命令末行为准 |
| 指标目录（31 项）与目标值 | `python tools/check_metrics.py --summary .` | 31 项 |
| 台账记录数、PASS/FAIL 分布 | `python tools/check_measured.py .` | 以该命令末行为准 |
| 指标级判定（31 项怎么算） | 按台账逐条汇总 | 历史 FAIL 记录仍使对应指标保持 FAIL；本轮新测见 [53](53-p0p1-perf.md) |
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
5. 过期快照、一次性审计和已被现行篇覆盖的设计稿不保留。结论变了就改现行篇，不另开历史副本。
