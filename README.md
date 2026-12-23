# Keel — 机器人 / 无人驾驶通用实时中间件

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-23。

> **说明**：核心模块的功能面在 x86-64 与 aarch64 上都有实测。指标级判定以
> `python tools/check_measured.py .` 为准：仍有 UNMEASURED 与历史 FAIL，所以整份 README 记「部分验证」而不是「已验证」。判断口径见
> [docs/00-index.md](docs/00-index.md) §2。

> **一句话**：一个中间件，**两个剖面** —— `throughput` 剖面目标**打平** ROS 2 / CyberRT；`deterministic` 剖面只在**两条轴**上主张领先。

| 项 | 值 |
|---|---|
| 状态 | **v0.1.0 可运行内核（Linux）**。发布说明见 [91](docs/91-release-v0.1.0.md) 与 [CHANGELOG.md](CHANGELOG.md)。用例数与通过数以 `bash scripts/build_linux.sh` 的 `ctest` 汇总行为准。2026-12-23 三机全量记录见 [90](docs/90-p0p1-perf.md)；同日功能冻结后的 x86 冒烟见 [91](docs/91-release-v0.1.0.md)。环境不满足的项记 skip。指标判定以 `python tools/check_measured.py .` 为准。结论仍是「功能面可跑，但有已知未覆盖面」，**不是「零缺陷」** |
| 文档语言 | 中文 |
| 实现语言 | **C++17**（内核与实时路径）+ 稳定 C ABI（唯一边界）+ **Rust**（工具链与 QM 组件） |
| 绑定 | C ABI 为唯一稳定边界；`bindings/rust` 与 `bindings/python`（ctypes）包这一层 |
| 平台 | **已验证 Linux**：x86_64（GCC 13.3）、Jetson aarch64（13.3）、RK3588 aarch64（11.4）。Windows 已废弃（CMake 在 `project()` 前 `FATAL_ERROR`）。QNX 有 PAL 骨架，无 SDP 未上机 |
| 许可证 | 待定（见 [路线图 · 开放决策](docs/06-roadmap.md)） |
| 数据核实 | 2026-12-15（见 [竞品与定位](docs/05-prior-art.md)） |

### 只主张两件事

| 轴 | 主张 | 为什么能站住 |
|---|---|---|
| **逐比特确定性** | 相同输入 → 相同输出，与 CPU 负载无关（LET） | 架构属性，竞品要改执行模型才能追（[07 §2](docs/07-leading-edge.md)） |
| **过载下有界** | 预算隔离 + 拒绝优于降级，延迟收敛而非无界增长 | x86 上 60 s latest 过载尾/头 p99 比 0.728；双流水线一条慢读者时另一条 p99 比 0.504。条件不是隔离核 W5，详见 [89](docs/89-gap-close.md) |

### 明确**不**主张

| 轴 | 现状 |
|---|---|
| 单跳延迟 | 目标 ≤0.85× iceoryx2。x86 同口径 as-measured 比值 **1.0097**（Keel p99 30.321 µs / iceoryx2 p99 30.031 µs），未达标。详见台账 M-CMP-01 与 [90](docs/90-p0p1-perf.md) |
| 峰值带宽 | 受 DDR / PCIe 限制，软件空间 < 20% |
| 大帧零拷贝 | 发布侧 `Loan` 已实现（1 MB 省一次拷贝，快 738×），但槽位定长、无长度前缀、崩溃回收未做；读侧 Borrow 钉槽，latest 回绕碰到钉槽返回 `kFull`（[15](docs/15-datapath-spec.md)、[89](docs/89-gap-close.md)） |
| 常驻内存 | 固定槽位放大，分档后 12 MB → 约 5.5 MB（**估算，未实测**），仍高于按需分配 |
| 生态 / 认证 / 生产里程 | **时间函数**，不是努力函数 |

> 完整论证与自我否定记录见 [17 §8](docs/17-selfbuild-analysis.md)、[12 §10](docs/12-audit.md)、[18](docs/18-open-problems.md)。

### 已实现的核心模块

> 本表只写**不随测试增长而变**的事实与出处；用例数、断言数、耗时这类会过期的计数一律
> **以 `ctest` 全量输出为准**（当前注册用例见本节末尾的命令），不在这里复制。
> 每个模块的完整论证在它对应的专题文档里，表里给链接。

**数据面**

| 模块 | 文件 | 验证 |
|---|---|---|
| 环形缓冲（SPMC，偏移量布局） | `dp/ring.h` | `ring_test` / `shm_ring_test` / `ring_stress` / `ring_integrity_test`；跨进程 2000 条无损，亿次级读取零违例（不变量见 [15](docs/15-datapath-spec.md)）。**可选的槽位完整性校验**（`Ring(..., integrity=true)`）：每槽 4 B CRC-32C，Loan 在 `Commit` 时算、`Borrow` 照样验，校验失败返回 `ReadStatus::kCorrupt` 并计入 `corrupt_count`；默认关，关掉时热路径与实测字节完全一致，代价与"什么时候该开"的判据见 [71](docs/71-ring-integrity.md) |
| 共享内存 / 唤醒 / 时钟 / 实时线程 / 进程 | `pal/{shm,notify,clock,rt,process}.h` | `shm_rtt_test` / `wakeup_test` / `clock_test` / `rt_test`；`shm_open`、`sem_*`、`futex` 路径在 x86-64 与 aarch64 上实跑 |
| 通道 API（含认证 / 完整性 / AEAD） | `channel.h` + `aead.h` | `channel_test`（含布局错配与借用）+ `channel_auth_test` + `ring_integrity_test` + `gap_round2_test`；`auth`（SipHash-2-4）、`integrity`（槽位 CRC-32C）、`encrypt`（ChaCha20-Poly1305）都参与 Open 阶段的段布局，默认关。`encrypt` 与 Loan、帧认证互斥；缺 16 B 密钥 fail-closed。API 面见 [02](docs/02-api.md)，决策见 [71](docs/71-ring-integrity.md) / [72](docs/72-channel-auth.md) / [91](docs/91-release-v0.1.0.md) |
| **类型化端口层（声明即清单）** | `ports.h` | `ports_test`；`InputPort<T>` / `OutputPort<T>` / `ChannelLoan<T>` 的零拷贝读写、`Frame<T>` 归还语义、Build 期访问清单；`T` 不满足零拷贝条件或 `alignof(T)` 超限时**编译期**拒绝（[27](docs/27-context.md)） |
| **发布侧零拷贝（Loan）** | `channel.h`（`Publisher::LoanSlot/Commit/Discard`） | `loan_test` + `loan_xproc_test`（fork 双进程、半写窗口、持有者被 SIGKILL 后的回收与恢复）；1 MB 比 `Publish` 快 **738×**、1 KB 慢 **6×**，盈亏平衡 1–64 KB（[26](docs/26-loan.md)） |
| 多写者汇聚 | `merger.h` | `merger_test` + `merger_deep_test` + `coalesce_test`；时间对齐窗口，窗口外数据不堆积。YAML `merge_from` 由运行期装配 Merger 并 Poll |
| 服务发现 | `discovery.h` | `discovery_test`；注册表 **v3**，登记 `notify` / `encrypt`（密钥不进表）；订阅端可只凭名字 Open |
| 同步服务（RPC） | `service.h` | `service_test`；请求/响应通道对 + 命名信号量。同机跨进程同步 `Call()` 由 `E_GRAPH_CROSS_PROCESS` 在加载期拒绝；往返延迟见 §7.1 |

**执行与确定性**

| 模块 | 文件 | 验证 |
|---|---|---|
| 组件模型 + 单线程执行器 | `executor.h` | `pipeline`（三级管线）+ `robot_app` 端到端示例 |
| **组件依赖图 + 相位调度** | `graph.h` | `graph_test` + `graph_runner_health_test`；相位 = 最长路径深度；环、非整数倍周期、跨进程依赖在加载期拒绝；`GraphRunner` 的挂起检测按 2×period 心跳判据（[28](docs/28-graph.md)、[64](docs/64-runner-health.md)） |
| **运行期上下文（部署图→通道）** | `context.h` | `context_test` + `context_call_test`；Build 期一次校验拼写/类型/装配。同步 `Call()` 要求服务端与客户端同进程。组件窄接口：`ctx.Call`（超时 / 权限 / 尺寸 / 类型，[27](docs/27-context.md) §2.5、[65](docs/65-service-type.md)）、`Loan`/`Get<T>`/`BorrowFrame`、`ReportHealth`、`Counter`/`Gauge`/`Histogram`、`ShouldAbort`。可选 `ContextOptions.discovery` 接入发现表。**仍未校验**的是 `Get<T>` 的字段级布局（`sizeof` 相同、字段换序的类型运行期分不出，[27](docs/27-context.md) §4.4） |
| 多线程调度器 | `scheduler.h` | `scheduler_test`；名义 1000 Hz，实测频率与自身 CPU 占用以测试输出为准（Jetson 侧 999.97 Hz 记在台账 `S-SCHED-TICK-ARM`） |
| **执行器计划（绑核 / 线程预算）** | `executor_plan.h` | `deploy_cores_test` + `sched_attr_test`；`ExecutorSpec → SchedulePlan` 的 `pool` 轮转选核、静态 / Build 期两层校验、创建期线程属性（[59](docs/59-deploy-cores.md)、[66](docs/66-sched-attrs.md)） |
| **运行期装配（部署图 → 进程）** | `runtime.h` + [`tools/keel_run.cc`](tools/keel_run.cc) | `runtime.h` 是 header-only 装配层（`Assemble`/`Start`/`Stop` 与报告）；`bash scripts/check_headers.sh` 逐个 `g++ -std=c++17 -fsyntax-only` 检查公开头（个数以该命令末行为准；`detail/`、`test/` 与 `*_impl.h` 按规则排除，`dp/ring_impl.h` 是 `ring.h` 末尾的片段、不能单独编）；`tools/keel_run.cc` 的端到端验收在 `tests/keel_run_test.sh`（`--print-plan` 与真跑共用同一份 `BuildLaunchPlan`、`--profile`/`--process`/`--json`、退出码 0/2/3/4/5、`--require-e2e` 帧数相等、SIGINT 优雅停机、跑完 `/dev/shm` 无残留）——2026-12-16 16:2x 的全量**通过**（此前红过：5 项端到端不符）；运维要的那一屏与"停机必须对准发布相位"的理由见 [61](docs/61-keel-run.md) |
| **LET 逻辑执行时间** | `let.h` | `let_test`；注入 0~3L 随机延迟后输出**逐字节相同**，x86 与 aarch64 指纹相同（`0x9ba5f7c9073750b9`，台账 `S-LET`） |
| **相位锁定读** | `phase.h` | `phase_test`；`PhaseLock` 默认关、自身默认自校准；1 kHz 实测 p99 0.07–0.17 µs、读者 CPU 7.5%（固定 `head=200 µs` 时 15.0%）——单机单次，见 [43](docs/43-phase-lock.md) |

**安全与契约**

| 模块 | 文件 | 验证 |
|---|---|---|
| E2E 校验（CRC-32C + 序号） | `e2e.h` | `e2e_test`；位翻转全扫；载荷吞吐 x86 **396–424 MB/s**、Jetson **214 MB/s** |
| **降级链执行器（Supervisor）** | `supervisor.h` + `supervisor_config.h` | `supervisor_test`（含真实时钟与析构路径）；确认窗口防抖、动作超时即升级、逐级 + 静默期恢复；规则可由配置文件声明（[29](docs/29-supervisor.md)） |
| 部署校验 | `deployment.h` | `deployment_test`；错误码以 `deployment.h` 文件头为准，加载期拒绝 |
| QoS 契约兼容性 | `qos.h` | `qos_test`；**6 个策略**的兼容性判定 |
| 资源预算 | `budget.h` | `budget_test`；揭示读者页可占段 92.75% |
| 健康监控 / 看门狗 | `health.h` | `health_test`；回调只在状态边界触发 |
| **时钟健康度** | `clock_health.h` | `clock_health_test`；墙钟跳变 / 单调钟停摆 / 监控饿死 / NTP slew 不误报、`kUncertain` 与锁存期、Supervisor 分级接线（[63](docs/63-clock-health.md)） |
| **E2E 帧认证（SipHash-2-4）** | `e2e_auth.h` + `channel.h` | `e2e_auth_test` + `channel_auth_test`；整帧标签（含 seq）挡住"知道 DataID 且重算 CRC"的伪造（F04）；已接到数据面（`ChannelOptions::auth`：写端 Seal / 读端 Verify、无标签与伪造帧丢弃并计数、密钥由 `AuthKeyring` 注入而非进部署图）；`AuthMode::kNone` 与 `e2e.h` 的输出逐字节相同，所以既有 E2E 黄金向量与基线不受影响（[62](docs/62-e2e-auth.md)、[72](docs/72-channel-auth.md)） |
| 故障注入 | `fault.h` | `fault_test`；**6 类故障**，确定性可复现 |

**观测、配置与工具**

| 模块 | 文件 | 验证 |
|---|---|---|
| 指标（直方图） | `metrics.h` | `metrics_test`；Record 约 6 ns/op（Jetson 6.18 ns 记在台账 `S-METRICS-REC-ARM`），误差上界可证明 6.25% |
| 录制 / 回放 | `recorder.h` | `recorder_test` + `replay_test` + `fuzz_recorder`；损坏与截断检测；`Player` 按录制时序回放（时间戳重基、倍速、多通道顺序，[67](docs/67-replay.md)）；吞吐**未在 Linux 上实测** |
| 参数系统 | `param.h` | `param_test`；200 万次快照读零撕裂 |
| 配置解析（行式 DSL） | `config.h` | `config_test` + `fuzz_config`；往返一致 |
| **YAML 部署配置** | `yaml.h` | `yaml_test`；语法子集刻意画死，边界外一律报错并给行列号；映射到 `GraphSpec` 后走同一个 `deploy::Validate`（[40](docs/40-yaml.md)） |
| **部署 profile（同一份图，多套部署）** | `profile.h` | `profile_test`；覆盖白名单只有三项时间参数、覆盖后必须重跑 `Validate`、`Audit()` 输出与错误码（[60](docs/60-profiles.md)） |
| IDL 布局 | `idl.h` + `tools/keel_gen.cc` | `idl_test` + `tests/kidl_test.sh`（生成器端到端 10 步）；布局哈希编译期固定（`Tick 0x17207bc96067a6ea`，跨架构一致） |
| **CDR 编解码** | `cdr.h` | `cdr_test`；零拷贝 POD ↔ DDS CDR（LE/BE、XCDR1/2），黄金字节逐字节比对；1 KB `Codec` 吞吐 x86-64 **7.3–12.8 GB/s**、aarch64 **8.58 GB/s**（台账 `S-CDR-ARM`，[32](docs/32-cdr.md)） |
| 对端网关 | `gateway.h` + `gateway_cdr.h` | `gateway_test`（双向路由、统计闭合）+ `gateway_cdr_test`（通道 ↔ 裸 CDR 双向闭环、三尺寸、bool/端序、失败计数、1 KB/64 KB 吞吐；[58](docs/58-gateway-cdr.md)） |
| **运维 CLI** | [`tools/keel_cli.cc`](tools/keel_cli.cc) | [`tests/cli_test.sh`](tests/cli_test.sh) 已注册为 ctest `cli_test`（fast）；端到端跑 `doctor`/`top`/`ls`/`gc`/`analyze`/`graph` 并校验退出码契约；`gc` 是唯一会删文件的；全局 `--json`。手册 [`tools/keel_cli.md`](tools/keel_cli.md) |
| 基准回归门禁 | `bench/runner.cc` + `tools/bench_gate.py` | 基线在 x86_64 Linux 上重打（[bench/GATE.md](bench/GATE.md)） |
| 统一门禁 | `scripts/gate.sh` / `scripts/gate_all.sh` | **九项**检查（`build` / `exe` / `headers` / `format` / `ctest` / `asan` / `xproc` / `bench` / `shm`）；分级、跳过与重试语义见 [44](docs/44-gate.md) |
| 跨进程套件 | `scripts/xproc.sh` | 一张「跨进程健康度」视图，可切正常/敌意环境（`--env all`）；用例与判据见 [54](docs/54-xproc.md) |

**对外接口**

| 模块 | 文件 | 验证 |
|---|---|---|
| 稳定 C ABI | `capi.h` | `capi_test`，C/C++ 双向。`keel_channel_options` 按 `struct_size` 向后追加 `notify` / `auth` / `integrity` / `encrypt`；另有 `keel_subscriber_wait`。旧 `struct_size` 行为不变 |
| C ABI（调度/监控） | `capi_runtime.h` | `capi_runtime_test` |
| C ABI（参数/配置） | `capi_param.h` | `capi_param_abi_test`；事务句柄 + 错误定位 |

一条命令验证（Linux，仓库根目录）：

```bash
bash scripts/build_linux.sh              # configure + build + 全量 ctest
bash scripts/build_linux.sh --fast       # 只跑 ctest -L fast（跳过 soak/fuzz/stress/bench）
bash scripts/build_linux.sh --list       # 列出已注册测试与标签
bash scripts/build_linux.sh --asan       # Debug + ASan/UBSan，独立目录 build/linux-asan
bash scripts/check-style.sh              # clang-format 检查（不碰 build/）
bash scripts/sanitize.sh                 # ASan+UBSan / TSan 全量入口
bash scripts/leakcheck.sh                # ASan/LSan + Release 堆/段/fd 探针
bash scripts/analyze.sh                  # GCC -fanalyzer 静态分析
bash scripts/check_posix.sh              # PAL POSIX 自检（编译/链接/冒烟）
bash scripts/gate.sh                     # 单机门禁：构建 + 测试 + ASan + 基准回归
bash scripts/gate_all.sh                 # 三机（x86 / Jetson / RK3588）门禁
bash scripts/xproc.sh                    # 跨进程用例套件（--env all 跑敌意环境）
python tools/check_docs.py .             # 文档链接 / 表格 / 代码围栏
python tools/check_metrics.py .          # 指标目录与文档里的目标值是否一致
python tools/check_measured.py .         # 台账 schema 2 与 catalog 是否一致
```

> 用例数、通过数、耗时都以最后一行 ctest 汇总为准，**改了测试就改注释，不要改结论**。

远端（推到 Linux 测试机上跑）：`bash scripts/test.sh -t x86|jetson|rk3588`，加 `--with-docs`
会顺带跑三个 `tools/check_*.py`；只想推代码或执行单条命令时用
`bash scripts/remote.sh -Target x86 -Push` / `bash scripts/remote.sh -Target x86 -Command "..."`。

> `scripts/remote.ps1` 是 **Windows 工作站侧**的等价脚本（不是产品代码、不参与构建），
> 参数与 `remote.sh` 一致；在 Linux 上一律用 `.sh` 版本。

---

## 1. 为什么还要再造一个

先说结论：**空白不在"搬字节"，在两件事**——谁能对上层承诺"这条链路保证 P99 ≤ 5 ms 且逐比特可复现"，以及谁能在过载时保持有界。

数据面之所以也自研，不是为了更快，而是因为**共享引用计数既挡住了多订阅者扩展，也挡住了"按通道选择拷贝或借用"的自由度**（[14](docs/14-rebuild-from-scratch.md)）。

### 1.1 现状（已核实，2026-12）

| 方案 | 真正强项 | 到今天仍未解决的问题 |
|---|---|---|
| **ROS 2 / DDS** | 生态、人才、工具、社区。Lyrical Luth（2026-05）锁到 2031 | 默认 RMW 仍是 Fast DDS；**跨 RMW 不保证互通**；Autoware L4 车上"感知→决策"实测端到端 **~522 ms**；5 条互不兼容的零拷贝路径；**零认证产物** |
| **iceoryx2** | 同机零拷贝做得最干净 | **仍是 0.10.1，1.0 无排期**；QNX 仅 tier 3；**不支持 unsized 消息** —— 这正是 Autoware 自研 Agnocast 的原因 |
| **Zenoh** | 云边/广域路由无可替代，已是 ROS 2 Tier 1 | 非默认；**无硬实时保证**，QoS 取向与 DDS 的强契约相反 |
| **Apollo CyberRT** | 同机零拷贝 + 显式调度 + e2e 监控，工程化程度高 | 生态没有外溢；主干提交稀疏（年更） |
| **AUTOSAR AP / CAPI 1.0** | 车规标准与认证路径 | **CAPI 1.0（2026-10）已开源全部 15 个功能簇** —— AP 基础服务自研价值被清零 |
| **RTI Connext Cert** | 唯一有 ASIL-D / DAL A 证据包 | 商业授权，NCL 不得量产 |

### 1.2 这些方案共同留下的空白

1. **没有"一个数据面覆盖四级"的方案** —— MCU/端侧 → 同机多进程 → 车内以太网 → 云边，今天必须拼 2–4 套，语义还不通
2. **QoS/契约不可组合** —— DDS 的强契约与 Zenoh 的"几乎无不可兼容 QoS"是两种哲学，中间没有契约层
3. **端到端确定性无人负责** —— ROS 2 只有 per-message deadline；**链级**预算传播、优先级继承、WCET 证据链在开源栈中缺位
4. **安全认证断层** —— 唯一有 ASIL-D 证据包的是商业产品
5. **GPU 零拷贝被 RMW 分裂** —— `rosidl::Buffer` 只在 Fast DDS/Zenoh 可用，而 Autoware 默认的 Cyclone **不支持**
6. **性能包络不可声明** —— 没人能对上层说"这条链路保证 P99 ≤ 5 ms，条件是这些"

**Keel 只做第 3、4、6 项，并为第 1、2 项提供契约。**

## 2. 战略选择：做哪一层

这是本方案最重要的判断，也是与初稿相比**被调研推翻的部分**。

| 层面 | 谁在做 | Keel 的态度 |
|---|---|---|
| 序列化 / IDL / 代码生成 | rosidl、CDR、Protobuf、FlatBuffers | **复用**。自研即失去生态 |
| 发现协议 | RTPS、SOME-IP-SD、Zenoh 路由 | **复用**。这是多年的坑 |
| 零拷贝 IPC | iceoryx2、Agnocast、CyberRT | **自研**（[15](docs/15-datapath-spec.md)）；iceoryx2 仅作对照基线 |
| DDS 实现 | Fast DDS、Cyclone | **复用**，只做桥接 |
| 录制 / 可视化 | MCAP（rosbag2 默认）、Foxglove、Rerun | **复用** |
| **契约（QoS / 预算 / 类型约束）** | — | **自研** |
| **确定性调度与链级 deadline** | — | **自研** |
| **E2E / 时钟健康度 / 降级机制** | — | **自研** |
| **安全证据生成（AoU / WCET / FFI）** | 仅商业产品 | **自研** |

**一句话**：管子要做，但只为两个目的——**零 RMW 的扩展性**，和**按通道可选的拷贝/借用语义**。契约与证据仍是差异化的主战场。

## 3. 核心主张

### P1 · Graph-first（图优先）

应用 = **有类型的组件图** + **部署描述** + **调度策略**，三者分离。

- 加载期即可静态校验：类型兼容、QoS 契约、延迟预算可行性、CPU 预算、内存上界、线程数上界
- 逻辑图（Graph）与物理部署（Deployment）解耦 → **同一份图，多种部署**：仿真单进程 / 实车多进程 / 分布式
- 裸 pub/sub 保留为逃生舱口，但不是主路径

### P2 · Zero-copy first, transport pluggable（零拷贝优先，传输可插拔）

- 进程内：`pmr` arena + 引用计数，无序列化、无拷贝
- 进程间：**自研环形槽 + 读者游标 + 水位回收**，经 `ITransport` 抽象接入（[15](docs/15-datapath-spec.md)）
- 消息布局直接可读（flatbuffer 风格 offset 寻址），**序列化只发生在跨机与落盘**
- 同一份 schema 生成**双编码**：零拷贝布局（本地）+ CDR（互操作）

### P3 · Deterministic time（确定性时间）

- 显式时间域：`system` / `steady` / `ptp` / `sim`
- 消息携带**采集时刻** `t_capture`（曝光中心 / DMA 完成）、`clock_domain_id`、`sync_age_ms` —— 中间件**永不重写**时间戳
- **LET（逻辑执行时间）语义**：输出在逻辑时刻生效，与物理执行时刻无关 → 相同输入逐比特相同输出（[07 §2](docs/07-leading-edge.md)）
- 支持时间触发（TT）静态调度表与确定性回放
- **仿真、回放、实车三者同构**：同一份二进制、同一套时间语义

### X1 · Safety-ready

E2E 保护、FFI 三维度（空间/时间/通信）、静态内存、双通道、故障注入框架，可从 QM 裁剪到 ASIL-B 项目（见 [安全设计](docs/04-safety.md)）。

### X2 · Observable

端到端延迟直方图、队列水位、deadline miss **可归因**到具体组件与具体边 —— 而不是只报一个总数。这是 SOTIF 论证的接口契约（ISO 21448 §4.4.3）。

## 4. 架构速览

![Keel 分层架构](docs/assets/architecture.png)

> 依赖方向严格单向。下层**不得**依赖上层的具体类型，只能通过注册的接口回调 —— 这是能通过 ASIL 免于干扰（FFI）论证的前提。

> 图中绿色为自研（差异化所在），灰色为复用（不自研），黄色为横切能力。图源：`tools/diagrams/render_arch.py`。

## 5. 文档地图

**全部文档（含每篇的验证状态与平台）见 [docs/00-index.md](docs/00-index.md)** —— 那张表是唯一
入口，新增文档必须在同一份改动里加行。下面是按"想解决什么问题"挑的入口：

| 想解决的问题 | 先读 |
|---|---|
| 这一版有什么、修了什么、还缺什么 | [91 v0.1.0 发布说明](docs/91-release-v0.1.0.md) · [CHANGELOG.md](CHANGELOG.md) |
| 这套东西由哪些部分组成、边界在哪 | [01 总体架构](docs/01-architecture.md) |
| 我要写应用，API 长什么样 | [02 核心 API](docs/02-api.md) · [23 API 参考](docs/23-api-reference.md) · [25 漂移报告](docs/25-api-drift.md) |
| 它到底快不快、数字可不可信 | [11 指标目录](docs/11-metrics.md) · [39 指标台账口径](docs/39-metrics-ledger.md) · [31 延迟判据](docs/31-latency-criteria.md) |
| 凭什么叫"确定性" | [07 领先性设计](docs/07-leading-edge.md) · [15 数据面规格](docs/15-datapath-spec.md) · [43 相位锁定读](docs/43-phase-lock.md) |
| 哪些机器上验过 | [22 POSIX 移植审计](docs/22-posix-portability.md) · [33 aarch64 全量验证](docs/33-arm-verification.md) · [36 RK3588 全量验证](docs/36-rk3588-verification.md) · [47 读侧屏障重验](docs/47-arm-barrier-verify.md) |
| 出故障会怎样、能撑多久 | [10 稳定性验证](docs/10-verification.md) · [29 Supervisor](docs/29-supervisor.md) · [37 RK3588 长稳](docs/37-rk3588-soak.md) |
| 怎么一条命令验完 | [44 统一门禁](docs/44-gate.md) · [19 测试矩阵](docs/19-test-matrix.md) |
| 决策依据与自我否定记录 | [05 竞品](docs/05-prior-art.md) · [06 路线图](docs/06-roadmap.md) · [12 审计](docs/12-audit.md) · [17 自研优劣势](docs/17-selfbuild-analysis.md) · [18 未解问题](docs/18-open-problems.md) |

## 6. 非目标（v1 明确不做）

- **不重造序列化 / IDL / 发现协议 / DDS 实现** —— 详见 [05 §9](docs/05-prior-art.md)
- **不做仿真器、不做算法库** —— 只做与 Gazebo / Isaac Sim / CARLA 的桥接
- **不做云原生编排平台** —— 提供云边桥接插件，不自建 K8s 调度
- **不承诺 µs 级硬实时** —— 目标区间是 100 µs – 10 ms；µs 级闭环交给 MCU + RTOS
- **不做通用 RPC 框架** —— Service 只服务于车载内的低延迟查询
- **Python 绑定只包 C ABI** —— 不把 Python 运行时链进核心；数据侧也可走 MCAP，由生态工具消费

## 7. 北极星指标

设计目标，需在 M1/M2 用 `keel-bench` 验证或修正。**所有数字必须标注平台与测试条件**（详见 [06 §2](docs/06-roadmap.md)）：

| ID | 场景 | 指标 | 目标 | 平台前提 | 实测（Linux） |
|---|---|---|---|---|---|
| M-LAT-01 | 进程内 1 KB 消息 | pub → sub 延迟 p99 | ≤ 1.5 µs | x86，单核，预热后 | **0.047 µs**（100 万样本）PASS |
| M-LAT-02 | 跨进程 64 B（控制指令） | 端到端 p99 | ≤ 15 µs | x86，隔离核 | **按读者模态分档后整体 FAIL**：`spin` x86 p99 **0.52–0.57 µs** / Jetson **0.59 µs** PASS；`notify` x86 **59.45 µs** / Jetson **181.7 µs** FAIL；`phase` x86 PASS（0.51–1.2 µs）但 Jetson FAIL（**38.4 µs**）；`hybrid` x86 PASS / Jetson FAIL；`notify-rt-isolated` **未测**。判据见 [31](docs/31-latency-criteria.md)、[43](docs/43-phase-lock.md)，逐条记录查台账 |
| M-LAT-03 | 跨进程 1 MB（点云一帧） | **发布→可见** p99 | ≤ 15 µs（E2 档；路径档见 catalog `variants`） | 同上（`L_vis`，不含读完时间） | 2026-12-16 起按路径拆档（[48 §7](docs/48-lat-1mb.md)）：`loan-spin` 3 µs → 实测 **0.57 µs** PASS；`loan-notify` 500 µs → **235.74 µs** PASS；`publish-copy` 150 µs（advisory）→ 自旋 **76.62 µs** PASS、notify **315.16 µs** FAIL；`loan-rt-isolated` 15 µs **provisional / 未测** |
| M-LAT-04 | 跨进程 1 MB 完整读取 | 流式消费 | ≈ 100 µs | ≥ 10 GB/s 有效读带宽（`L_full`，advisory） | `loan` + 拷出 p99 **73.38 µs** PASS、原地读 **88.18 µs** PASS；`publish`（搬两次）**143.47 µs** FAIL。旧目标 40 µs 低于单次 1 MB 拷贝的实测下限，2026-12-16 改为 100 µs（[48 §7](docs/48-lat-1mb.md)） |
| M-JIT-01 | 跨进程 4 KB @ 10 kHz | 抖动 p99.9 | ≤ 20 µs | 同上 | 历史：x86 0.59 µs PASS；RK3588 35.6 µs FAIL。2026-12-22 复测：x86 中位 2.480 µs、RK3588 中位 0.544 µs（as-measured PASS；旧 FAIL 记录仍在台账） |
| M-LAT-05 | 同交换机 QUIC 1 KB | 端到端 p99 | ≤ 250 µs | 千兆直连 | 未实测。本轮 x86↔RK3588 UDP 往返不是该口径，见 [89](docs/89-gap-close.md) |
| M-JIT-02 | 控制环抖动 | p99.9 | ≤ 100 µs | **x86 隔离核**；ARM SoC 实测可达 ~220 µs，不承诺 | x86 30 s、4 忙等 as-measured p99.9 **23.963 µs** PASS（2026-12-23）；非整档（无隔离核，不是 600 s × 5 轮） |
| M-THR-04 | 100 组件图冷启动 | 时间 | ≤ 500 ms | 静态发现 | x86 as-measured p99 **1.885 ms** PASS（2026-12-23） |
| M-RES-04 | 嵌入式静态库体积 | 二进制 | ≤ 6 MB | `embedded` 构建剖面 | x86 `-Os`+strip 后 `libkeel_c.a` **0.448 MB** as-measured PASS；catalog 的 aarch64 交叉剖面仍未单独做 |
| M-LAT-09 | 唤醒延迟（发布到首条指令） | p99（另 p50 ≤ 0.35） | ≤ 0.5 µs | x86，自旋读者 | p99 **0.36 µs** / p50 最差一轮 **0.35 µs** PASS；eventfd 路径未测（旧目标 0.3 µs 低于单次 `clock_gettime` + 跨核传递，2026-12-16 改分位数口径，见 [39 §8](docs/39-metrics-ledger.md)） |

> **口径说明**：`L_vis`（可见延迟）是中间件能承诺的指标；`L_full`（读完时间）受内存带宽支配，不应写进 SLA。详见 [08 §1](docs/08-performance.md)。
> **完整性**：以上仅 10 项摘要，全部 31 项指标见 [11 指标目录](docs/11-metrics.md)；目标值以
> [`metrics/catalog.json`](metrics/catalog.json) 为准（`python tools/check_metrics.py .` 校验），
> 实测值与判定以 [`metrics/measured.json`](metrics/measured.json) 为准
> （`python tools/check_measured.py .` 校验）。**两者任一漂移，改文档而不是改结论。**

### 7.1 已实测的非指标项（同批 Linux 真机）

| 项 | 数字 | 平台 / 条件 |
|---|---|---|
| 跨进程自旋往返（`shm_rtt_test`） | p50 **0.85 µs** / p99 **1.16 µs** | x86-64；两端自旋，无系统调用 |
| 调度器频率（`scheduler_test`） | **999.96 Hz**（名义 1000 Hz）；自身 CPU **99.96% → ~1%** | x86-64，空载组件 |
| LET 输出指纹（`let_test`） | x86 与 aarch64 **相同**：`0x9ba5f7c9073750b9` | 两架构各跑一遍，逐字节比对 |
| IDL 布局哈希（`idl_test`） | `Tick = 0x17207bc96067a6ea` | x86-64 与 aarch64 一致 |
| E2E 载荷吞吐（`e2e_test`） | x86 **396–424 MB/s**；Jetson **214 MB/s** | 单核，CRC-32C |
| 借用 vs 拷贝 1 MB（`borrow_bench`） | **45 µs vs 112 µs（2.48×）** | 深度 4，200 帧 |
| Loan vs Publish（`loan_test`） | 1 MB **738×**（40.4 µs → 54.7 ns）；1 KB **慢 6×**（10.7 ns → 63.4 ns）；平衡点 1–64 KB | x86-64 / GCC 13.3 / Release，每档 2 万次 |
| Service 往返（`service_test`） | p50 **1.02 µs** / p99 **5.7 µs** | x86-64 空载 |
| Metrics Record（`metrics_test`） | x86 **6.08 ns** / Jetson **6.18 ns**（台账 `S-METRICS-REC-ARM`） | 单线程，热缓存 |
| CDR Codec（`cdr_test`） | 1 KB 编码 **7.56 GB/s** / 解码 **9.0 GB/s**；三次运行全档 **7.3–12.8 GB/s** | x86-64，L1 热，单翻译单元 |

> 指标类数字的口径与偏差记录在 [`metrics/measured.json`](metrics/measured.json)：**条数以 `python tools/check_measured.py .` 的输出为准（当前 84 条 measurements + 23 条 supporting = 107 条，50 PASS / 10 FAIL / 24 UNMEASURED（measurements）+ 20 PASS / 3 FAIL / 0 UNMEASURED（supporting）；31 项指标 = 19 PASS / 5 FAIL / 6 UNMEASURED / 1 合并），口径与字段规则以 [39 指标台账口径](docs/39-metrics-ledger.md) 为准**，可获得性缺口见 [`metrics/README.md`](metrics/README.md)。W1 64 B 那组（p99 0.44 µs、5 万样本）与 1 KB / 100 万样本的 0.047 µs 载荷、样本量都不同，不能直接比。

---

**下一步**：D1 的平台选择已按"只支持 Linux（x86-64 / aarch64）"落地，待正式签字；先拍板 [路线图](docs/06-roadmap.md) 中的 D2（认证目标）与 D6（首个落地场景），再补同机对照与隔离核下的延迟基线。
