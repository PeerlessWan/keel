# 52 · 故障注入矩阵（F01–F10）

> 平台：Linux（x86-64；aarch64 未跑）。验证状态：**已接入 ctest 并在 x86 上跑通**。
> 最后同步：2026-12-16。
>
> 边界：矩阵**覆盖的是单进程 + 真实子进程的注入面**（`fault::Injector`、真实
> SIGSTOP/SIGKILL、真实忙线程、真实 shm 资源耗尽、注入式时钟源）。
> 它**不覆盖**外部故障手段（`tc`/netns、PTP 失步、磁盘满、fd 耗尽）与组合故障
> （F23），这些仍然没有用例——见 §4。

---

## 1. 这项要回答什么

对 F01–F10 的每一条，回答四个问题：

1. **怎么注入**：能不能用固定 seed / 真实子进程 / 真实资源耗尽复现？
2. **多久发现**：从注入到第一个可观测信号（计数器、状态、级别迁移）的毫秒数是多少？
3. **发现了什么**：是哪个计数器、哪个状态、哪一级降级？还是只有“进程没了”？
4. **有没有静默损坏**：数据错了但没人发现——这是最关键的一列，也是 `M-ROB-03`
   要求为 **0** 的量。

对应的指标：`M-ROB-02` 恢复时间 p99 ≤ **500 ms**；`M-ROB-03` 静默失效率 **0**；
`M-ROB-05` 过载延迟有界性（[10 §3.1](10-verification.md)、[19 §4.1](19-test-matrix.md)）。

## 2. 现在有什么真实数据

### 2.1 矩阵：x86 全绿

`tests/fault_matrix_test.cc`（约 3200 行）已在 `CMakeLists.txt` 注册：

```cmake
keel_add_test(fault_matrix_test TIMEOUT 900 LABELS "slow;fault")
```

x86 实测（2026-12-16，`RelWithDebInfo`/Release，`-Wall -Wextra -Werror`）：

```text
$ ./build/linux/fault_matrix_test
20431 checks, 0 failures, 0 cases without any observable signal, 0 skipped
```

### 2.2 这份草稿第一次进编译器时，错的是**测试自己的测量**

草稿从未被编译、也从未被运行过。接进构建后，编译期只有两处问题——匿名 namespace 里
一个 `VerdictName` 转发函数与 `keel::e2e::VerdictName` 在 ADL 下二义，以及一个从未
被调用的辅助函数在 `-Werror=unused-function` 下变成硬错误。**真正的问题在运行期**：
第一次全量运行有 13 条断言不成立（下表按根因归并成 11 类），逐条查下来**全部是测量点
或期望值写错**，没有一条是产品缺陷。记在这里，因为它们是“看起来在测、其实没测”的典型：

| 用例 | 原来的断言 | 为什么不成立 | 改法 |
|---|---|---|---|
| F01 | 丢 1% 帧 → 环里出现同样数量的 `torn` 洞 | 丢帧发生在写者 `Publish` **之前**，环的序号是连续的，洞里根本没有洞（3 次跑均 `torn=0`） | 断言 `gap_sum == 丢帧数` 且 `torn` 不涨 |
| F05 | L1 检测 < 500 ms | 级别回调在**恢复**路径上也会进入 `kDegraded`（`safe_stop → degraded`），时间戳被覆盖，量出来是“挂起时长 + 静默期” | 只记第一次 `from < to` 的迁移 |
| F05 | 挂起期 sensor 步数 ≥ hang_ms × 100 Hz / 3 | 观测窗在“L2 检出”那一拍就关了（约 200 ms，远早于 `hang_ms`），期望值却按挂起时长算 | 期望值改按实测窗口算 |
| F06 | `E2E gap == 0` | 读者是在写者开始发布**之后**才 Attach 的，第一帧在订阅前就发布了；那 1~2 帧间隙是晚加入，不是崩溃丢帧 | 断言“跨过 SIGKILL 之后间隙不再增长” |
| F06 | 收尾仍断言 `level == normal` | 先后顺序反了：先让子进程按协议退出，监控线程**正确地**报告“写者消失”并降级，断言变成对调度顺序的赌博 | 先停监控线程再停子进程；时间戳只记首次降级 |
| F07 | 读者消费 2 帧后写者应被水位挡住 | 池深 8、只消费 2 帧时环里还有 6 帧在飞、只剩 2 个空槽；写第 3 帧才满 | 先把空槽填满，再断言 `kFull` |
| F07 | 驱逐计数 `evicted == 1`、复活读者 `kTorn ≥ 1` | 上一条没真的写满，就没触发租约驱逐，后面两条一起失去意义 | 同上 |
| F08 | 40 拍（约 40 ms）内级别恢复 | `recovery_hold_ns` 是 100 ms，观测窗比静默期还短 | 窗口放到 400 ms，恢复后再多采几十拍 |
| F09 | `max_late_ns > 2 ms` 且比基线大 | `max_late_ns` 是**累计最大值**、永不重置，一次开机抖动就钉死；拿它比两个阶段永远相等 | 改用**阶段平均迟到**（`total_late_ns/steps` 的差分） |
| F09 | 迟到判据用绝对阈值 | 共享测试机上绝对迟到没有可比性 | 与 [57](57-test-calibration.md) / `jit_w5` 同构：判“相对基线的 2×”，机器分辨不出时打 `[skip]` |
| F10 | 收尾断言 `registry->Find(channel)` 有值 | 对端收到 stop 后按协议 `Unregister`，在 `child.Wait()` **之后**查注册表必然为空 | 在“恢复那一刻”取样 `registry_present_at_recovery` |

**教训**：一个从未编译过的测试里，最容易错的不是语法，而是“我以为我在测什么”。
上面 11 行里有 5 行属于**观测窗/取样时刻**写错——这类错误永远不会让产品变红，
只会让测试在错误的地方变红或变绿。

### 2.3 已有的单点能力（不是矩阵）

| 证据 | 覆盖 | 来源 |
|---|---|---|
| `fault.h` 六类注入：drop / duplicate / corrupt / reorder / publish-fail / delay | 注入器机制与 `Stats` 计数 | [02 §19](02-api.md)（N-20） |
| `fault_test` | x86 0.03 s、RK3588 0.05 s、ASan/TSan 下通过 | [33 §2](33-arm-verification.md)、[36 §4](36-rk3588-verification.md)、[30 §9](30-sanitizers.md) |
| `supervisor_test` | 降级链的防抖、级别迁移、动作超时 | [29](29-supervisor.md) |
| `loan_xproc_test` | 写者被 SIGKILL 后的段接管 | [26](26-loan.md)、[33 §5](33-arm-verification.md) |
| `e2e_test` | CRC-32C 的封/验 | [32](32-cdr.md) |

矩阵回答的是“端到端响应”：检测时延、恢复时间、静默损坏统计、组合故障。

---

## 3. F01–F10 逐条实测（x86，Release）

`detect` 列 = 从注入到第一个可观测信号的毫秒数。

| 编号 | 故障 | 注入方式 | detect | 发现了什么 | 静默损坏 | 恢复 |
|---|---|---|---|---|---|---|
| F01 | 通道丢帧 1% | `Injector(drop1, seed=42)`，2000 帧 | 0.000 | E2E `kLost`，`gap_sum == 丢帧数`；环 `torn` 不涨 | **无** | 关注入后 300 帧全 `kOk` |
| F02 | 位翻转 | `Injector(corrupt@bit=100, seed=7)` | 0.000 | E2E `kBadCrc` 200/200；接受 0 次 | **有（环层，默认关）**：消费者不接 E2E 时坏载荷会被静默交付；打开 `integrity` 后环层返回 `kCorrupt` 且不交付（[71](71-ring-integrity.md)） | 关注入后 100 帧 `kOk` |
| F03 | 重放旧帧 / 重复投递 | 序号状态机回放 + 10% 重复 | 0.000 | `kReordered`（旧帧）/ `kDuplicate` | 无（载荷不交出） | 下一个正确序号起 100 帧干净 |
| F04 | 伪装源（改 DataID） | 改写 DataID / 异通道 | 0.001 | `kBadDataId` + Supervisor 降级 + security 动作 | **部分**：知道 DataID 且重算 CRC 的伪造会被接受（E2E 无认证） | 清事件后级别回 normal |
| F05 | 组件挂起 3 s | planner 在 `Step()` 内 sleep，独立线程调度 | 101.552 | Watchdog `kDegraded→kFatal`（`missed_windows≥3`）；Supervisor `L1→L2(safe_stop)`；sensor 照常跑 | 无（0 torn / 0 CRC 错） | 心跳恢复后逐级回 normal |
| F05b | 单线程 `GraphRunner` 挂起 | 同一挂起放进单线程执行器 | 20.337 | `health()` 心跳（`last_tick_ns`/`last_progress_ns`）冻结 >2×period，外部定位 `stage=step phase=1 node=1`（planner）；返回后 `max_step_ns`/`max_tick_ns`=500.188/500.189 ms、`overruns+1`、`stalled_ticks+1` | 无（挂起期间心跳年龄可见；返回后 `max_step_ns` 记下时长） | 结束后继续跑，计数追认，见 [64](64-runner-health.md) |
| F06 | 写者进程 SIGKILL | 真实子进程，发布 ~470 帧后 `SIGKILL` | 2.268 | `ProcessAlive=false`、心跳超期 → degraded；故障期只有 `kEmpty` | 无（跨崩溃 E2E 间隙不增长、`torn=0`、`bad_crc=0`） | 新写者 `reclaimed=1` 接管同名段并续号 |
| F06b | 写者死在 loan 中途 | `LoanSlot` 写半帧后 `SIGKILL` | 21.380 | `latest_seq` 不推进 → `kEmpty`；半截载荷从未被交付 | 无（接管者用同一 seq 覆盖后逐字节校验通过） | `reclaimed=1`，50 帧全 `kOk` |
| F07 | 槽位池耗尽 | `depth=4` 填满 + 停读读者 + `max_subscribers=1` | 0.001 | `PublishEx=kFull`（同步状态码）、租约驱逐 `evicted+1`、第二个 `Subscriber::Open=nullopt` | 无（池满时环不前进；复活读者读到被覆盖槽位时 `kTorn`，载荷校验通过） | 排空后写者恢复、第一订阅者继续可用 |
| F08 | 墙钟前跳 250 ms | 注入式时钟源（单调轴不受影响） | 0.000 | `ClockMonitor jumped_forward`、`anomalies+1`、`max_seen_jump≈250 ms` | **有**：融合层 `merged` 归零、`unpaired` 增长，但没有“时钟异常”信号（缺陷 D-F08-1） | 墙钟不再跳后标志清零、级别回 normal；时间戳重新对齐后融合恢复 |
| F09 | CPU 饱和 | `nproc+2` 个真实忙线程压 300 ms | 5.673 | 调度平均迟到 基线 → 饱和上升（判据：超过基线 2×）→ 降级 + throttle 动作 | 无（已发布帧 0 丢、0 错；但迟到与“告警”之间没有产品侧接线） | 饱和结束后迟到收敛、级别回 normal |
| F10 | 链路分区 10 s | 真实子进程被 `SIGSTOP`（链路黑洞） | 203.482 | 心跳静默 > 200 ms → `Reap` + Supervisor degraded + `switch_standby`；分区期改用备用源 | 无（主链路恢复后序号连续；备用源独立计数，坏帧 0） | `SIGCONT` 后重新注册，主链路首帧 4.495 ms 恢复 |

失败注入器一律固定 seed；清理用 RAII（`ShmCleaner`）逐名字 `shm_unlink`，`main`
末尾再扫一遍 `/dev/shm` 里本次 run id 的残留（非 0 即失败）。

### 3.1 矩阵暴露的三个产品侧缺口（不是测试问题）

1. **D-F08-1 / 时钟健康度没有消费者**：`ClockMonitor` 只在测试里被接到 Supervisor，
   产品代码里没有任何地方读它。融合层只能报 `unpaired`，无法把“对端时钟被拨了”
   与“对端掉线了”区分开——这一列登记为**有静默损坏**，因为它不是数据错，而是
   **输出静默停摆且没有专用告警**。
2. **E2E 没有认证**：F04 里“知道 DataID 且重算 CRC”的伪造被接受。CRC 只防偶然
   错误，不防蓄意伪造；安全等级的结论要按这个边界写，不能写“伪装源 100% 检出”。
3. **环层没有 CRC**（已有可选答案）：F02 的坏载荷只有接 E2E 的消费者才拦得住；
   直接读环的路径会被静默交付。**后续**：环层现在有可选的槽位 CRC-32C
   （`ChannelOptions::integrity = Integrity::kOn`），打开后坏帧返回
   `dp::ReadStatus::kCorrupt` 且不写调用方缓冲区；默认关（零开销），代价与
   "什么时候该开"的判据见 [71](71-ring-integrity.md)。这条边界**没有消失**：
   既不接 E2E、也不开开关的通道仍然没有完整性保护。
4. **单线程执行器的实时检测**（F05b）：挂起期间 `deadline_misses` 不增长是对的——被卡住
   的线程写不了计数；补的是 `GraphRunner::health()` 的心跳（`last_tick_ns` /
   `last_progress_ns` / `stage` / `phase` / `node`），外部按 2×period 判定，10 ms 周期上
   实测 20.337 ms 检出并定位到 planner。执行器仍然只**观测**，降级/重启动作仍归
   Watchdog → Supervisor，见 [64](64-runner-health.md) 与 [03 §4.7](03-runtime.md)。

---

## 4. 还缺什么

| 缺口 | 影响 | 需要什么条件 |
|---|---|---|
| ARM 覆盖 | 只有 x86 实测 | Jetson / RK3588 各跑一遍（`ctest -R fault_matrix_test`） |
| 外部故障手段 | F08/F09/F10 现在是**进程内可复现**版本，不是真网卡/真 PHC | PHC/ptp、`stress-ng`、netns + `tc`、`ip link down` |
| 组合故障（F23） | 矩阵的核心之一，当前 0 条 | 至少两两组合，固定 seed |
| 长时间浸泡 | 当前每条 ≤ 10 s | 与 [51](51-soak-72h.md) 的 72 h 浸泡合并 |
| fd / 磁盘耗尽 | 同属 F07 家族但没有用例 | `ulimit -n`、tmpfs 配额 |
| 恢复时间 p99 | 单条用例有恢复时间，但没有 p99 分布 | 每条重复 N 次取样，统计 p99（`M-ROB-02`） |

---

## 5. 怎么跑

```bash
# 构建（已在 CMakeLists.txt 注册）
bash scripts/build_linux.sh --build --jobs 8 --target fault_matrix_test

# 全量（约 15 s；F05 挂起 3 s + F10 分区 10 s 是主要开销）
./build/linux/fault_matrix_test

# 缩短短挂起与分区（约 4 s），用于快速回归
./build/linux/fault_matrix_test --quick

# 单条定位
./build/linux/fault_matrix_test --only F02
./build/linux/fault_matrix_test --only F06

# ctest（标签 slow;fault，全量 ctest 会跑到）
ctest --test-dir build/linux -R fault_matrix_test --output-on-failure
```

**通过判据**：`0 failures` 且 `0 cases without any observable signal`；每条 F 都记录
“注入 → 首个可观测信号 → 恢复”的三段时延；**静默损坏按 §3.1 的口径判**（不是简单的
“没崩”）。`[skip]` 只允许出现在 F09 的迟到判据上：共享测试机被别的负载压满、
饱和期平均迟到超不过基线 2× 时，按 [57](57-test-calibration.md) 的约定打 `[skip]`
并计数，数据完整性判据照跑。

---

## 6. 结论

* F01–F10 在 x86 上**已实测**：`20431 checks / 0 failures`，每条都有注入方式、
  检测时延、可观测信号与静默损坏结论。
* 静默损坏**不是 0**：F02（环层无 CRC）、F08（融合输出停摆无专用告警）、F04（E2E
  无认证）三条有明确边界，必须按 §3.1 的口径表述，不能说“矩阵全绿 = 静默失效率 0”。
* 还缺 ARM、外部故障手段、组合故障与 p99 统计；在这些补齐前，只能说“单进程 +
  真实子进程的注入面已覆盖”，不能说“故障矩阵完整”。
