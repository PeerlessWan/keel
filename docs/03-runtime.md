# 03 · 运行时内核

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

> 本篇是「怎么实现」：传输选择、零拷贝内存、执行与调度、时间同步、性能预算分解。
> 预期读者是内核开发者；应用开发者只需读 [02 API](02-api.md)。
>
> 2026-12-17：跨机字节在静态库 `keel_net`（UDP）。核心 `keel` 仍是 INTERFACE，`channel.h` 不包含套接字。`Step()` 里不做转发。QUIC 只有 `KEEL_WITH_NGTCP2=ON` 且找到 ngtcp2 时才编译，缺依赖时 CMake 直接失败。

---

## 1. 传输矩阵

### 1.1 四类路径

```mermaid
flowchart LR
    P["Publisher"] --> D{"选择器<br/>Selector"}
    D -->|同进程| I["IntraProc<br/>直接投递"]
    D -->|同机跨进程| S["SHM<br/>零拷贝"]
    D -->|跨机·可丢小消息| U["QUIC DATAGRAM<br/>(RFC 9221)"]
    D -->|跨机·需可靠| Q["QUIC Stream<br/>每通道一条"]
    D -->|跨机·线速大流| T["RDMA<br/>（按需）"]
    D -->|外部系统| X["插件<br/>DDS / Zenoh"]
```

### 1.2 选择规则（加载期确定，运行期不再变）

| 条件 | 路径 | 依据 |
|---|---|---|
| 发布者与订阅者在同一进程 | `IntraProc` | 直接函数调用 + 引用计数，无系统调用 |
| 同机、跨进程、消息 ≤ `shm_max`（默认 4 MB） | `SHM` | 零拷贝，延迟最低 |
| 同机、跨进程、消息 > `shm_max` | `SHM`（分块） | 不走网络回环 |
| 跨机、`latest` 语义（可丢） | `QUIC DATAGRAM` | 不重传不排序，过期即丢 |
| 跨机、需可靠 | `QUIC Stream`（每通道一条） | 通道内保序，通道间无队头阻塞 |
| 跨机、线速大流（> 10 GbE 点云回传） | `RDMA`（按需） | QUIC 无内核旁路，达不到线速 |

**为什么不是 TCP**：单流 TCP 丢包时会阻塞后续所有数据（队头阻塞）。QUIC 用**每通道一条流**解决——通道内保序、通道间互不阻塞；`latest` 通道直接用 DATAGRAM，不重传。

### 1.3 路径选择对应用透明

应用只声明 `Qos`，路径由 deployment 的 `transport` 与运行环境自动决定。同一份代码，改 deployment 即可从进程内切到跨机。

---

## 2. 零拷贝内存

> 本节是概览。完整规格见 [15](15-datapath-spec.md)，成本与取舍见 [14 §4](14-rebuild-from-scratch.md)、[17 §8.2](17-selfbuild-analysis.md)。
> **早期版本描述的是 chunk 池 + 共享引用计数（iceoryx2 风格），该设计已废弃**，此处整体重写。

### 2.1 三个内存域

| 域 | 分配方式 | 生命周期 | 序列化 |
|---|---|---|---|
| 进程内 | `std::pmr` arena + `shared_ptr` | 引用计数 | 无 |
| 进程间 | **每发布者一个段，段内 K 个固定槽位** | **读者游标 + 水位**（无引用计数） | 无（布局直读） |
| 跨机 | 每线程发送缓冲池 | 发送完成即回收 | 有（QUIC 载荷） |

| 域 | 实现 | 语义 |
|---|---|---|
| 进程内 | `shared_ptr`（实现手段） | **同样受租约约束**：`Sample<T>` 是有限期借用，超期触发与跨进程一致的丢弃/阻塞策略 |
| 进程间 | 游标 + 水位 | 同上 |

> **语义必须一致，只有实现不同。** 若进程内允许无限期持有、跨进程只允许有限期，那么"同一张图换 deployment"就会改变行为——这直接违背 [01 §5](01-architecture.md) 的图/部署解耦承诺，也让仿真单进程与实车多进程的结论不可迁移。
>
> 因此 `Sample<T>` 在两种域里都是**租约**；进程内实现可继续用 `shared_ptr` 记账，但在 debug 构建下断言"持有时间 ≤ 通道声明上限"，任何超期都视为缺陷而不是优化。

### 2.2 段布局

```
/keel/<graph>/<publisher>
┌ SegmentHeader（magic / version / layout_hash / slot_size / slot_count）
├ ControlBlock（latest_seq，独占缓存行）
├ ReaderTable[capacity]（每项独占缓存行：cursor / lease / state / pid）
├ SlotSeq[K]（seqlock 标记：偶数=稳定，奇数=写入中）
└ Payload[K × slot_size]（2 MB 对齐，hugetlb 友好）
```

**分区映射**：`Payload` 对读者 `PROT_READ`；`ReaderTable` 按页隔离，读者只把自己那一页映射为可写。这样"读者回写 cursor"与"载荷不可写坏"同时成立。

### 2.3 生命周期：水位，不是引用计数

**缓存水位，不是每圈检查。** 写 `seq` 覆盖持有 `seq-K` 的槽，因此要求 `min_cursor > seq-K`；用缓存的最小游标判断，只在两件事发生时重扫：

1. **老化**：`seq >= cached_min + K`
2. **读者集合变化**：`readers_epoch` 自增（attach / evict），与写者记录的 `cached_epoch` 不一致

- 热点路径只有一次 `release` 存储与自缓存行的游标写，**零 RMW**
- 允许读者落后到 **K-1**，重扫次数与读者进度相关、与发布速率无关
- 无存活读者时，扫描返回**扫描时刻的** `seq` 而不是 `u64::MAX`——后者在 C++ 回绕、在 Rust 饱和，两种都不是可用的哨兵
- `latest` 通道**完全不查水位**，慢读者不会把 latest 堵成 queue

> 完整实现（含 epoch 失效与并发推导）见 [14 §4.3](14-rebuild-from-scratch.md)；旧版"每圈查 `cursor ≥ seq`"已被取代，因为它让落后 1 条的读者阻塞。

### 2.4 两种通道策略（按需二选一）

| 策略 | 写者 | 读者 | 代价 |
|---|---|---|---|
| `latest` | 随时覆盖 | **拷出**后使用 | 多一次拷贝 |
| `queue` | 水位处**原地等待** | 原地借用 | 读者慢会拖慢写者 |

借用、无租约、覆盖三者只能取二，不可能同时满足（[15 §7.1](15-datapath-spec.md)）。

### 2.5 通知机制

| 场景 | 机制 | 单次开销 |
|---|---|---|
| 同进程 | 原子标志 + futex 直调 | 0.3–1 µs |
| 跨进程，低频 | `eventfd` + `epoll` | 1–3 µs |
| 跨进程，高频 | 直接 futex | 0.8–2 µs |
| 跨进程，批量 | 通知合并：仅在 0→1 时写 eventfd | < 0.2 µs/条 |

**通知合并**主要抑制尾延迟，不是吞吐的救命稻草。`tests/coalesce_test.cc` 在 Linux 上跑通，但**合并收益的具体数字未实测**（旧的一组 100 kHz / 7% 唤醒节省是 Windows 命名信号量下的结果，已作废，不再引用）。当消费者比生产者慢、积压真正形成时，合并的收益才会显著——那个场景尚未测量。

---

## 3. 跨机传输

### 3.1 QUIC（默认跨机路径）

**决策**：跨机可靠传输**不自研**，改用 QUIC。自研 ARQ + 拥塞控制是另一个多年工程，而 QUIC 已经把这些做完了——包括我们最需要的那项：**不可靠数据报**。

#### 用哪两个模式

| 通道语义 | QUIC 模式 | 说明 |
|---|---|---|
| `latest` / `best_effort` | **DATAGRAM（RFC 9221）** | 不重传、不排序，与我们"过期即丢"的语义完全吻合 |
| `queue` / `reliable` | **Stream**（每通道一条流） | 通道内保序，通道间无队头阻塞 |

#### 为什么是 ngtcp2

| 项 | 说明 |
|---|---|
| 语言 / 许可 | **C / MIT**，可直接被 C++17 内核链接 |
| **sans-io 回调式** | **不拥有线程、不内建事件循环** —— 由我们的执行器驱动 IO，不破坏确定性 |
| 扩展支持 | 明确实现 **Unreliable Datagram Extension** |
| 拥塞控制 | 内置 CUBIC / **BBR**，可切换到 BBR 以优化低延迟 |
| TLS 后端 | 5 种可选（OpenSSL / BoringSSL / wolfSSL / GnuTLS / picotls），可挑最轻的 |

> **sans-io 这一点是决定性的**：DDS / Zenoh 之所以必须进程外，是因为它们带自己的线程与调度。ngtcp2 不带——它是一组回调，谁调用谁驱动。所以 QUIC 可以做成**核心内的 P1 传输插件**，而不是又一个网关进程。

#### 顺带解决的问题：加密

QUIC **强制 TLS 1.3**。这本来是负担——但现在它让我们**一次拿到两样东西**：可靠传输 + 满足 UN R155 / ISO 21434 的传输加密。

原本这两件事要分开做（自研 ARQ + 单独上 TLS），现在合并了。代价是引入了 TLS 后端依赖（见 [16](16-dependencies.md)）。

#### 保留下来的自研部分

QUIC 只管"把字节可靠/不可靠地送到对端"。仍然由我们做的：

- **通道语义映射**：`latest` → DATAGRAM，`queue` → Stream，以及二者的背压
- **过期丢弃**：QUIC 不认 `t_acquire`，收发两端仍需按 `lifespan` 丢弃陈旧帧
- **与应用层 flush 策略**：DATAGRAM 在拥塞窗口满时**立即丢弃而非排队**，这正是我们要的

#### 已知代价

| 代价 | 说明 |
|---|---|
| TLS 依赖 | 核心仓库首次引入密码学库（此前明令禁止）。但它只在跨机插件里，不进单机路径 |
| 每包加密开销 | AES-GCM + AES-NI 约 1–2 cycles/byte，1 KB ≈ 1–2 µs |
| 默认参数面向 Web | 缓冲、pacing、初始 cwnd 都需按低延迟重调；`M-LAT-05` 的 250 µs 目标**要重新基线** |
| 无内核旁路 | 25 GbE 以上线速仍需 RDMA，两者并存 |

### 3.2 带宽预算

1 Gb 链路实际可用约 110 MB/s。若点云回传需 300 MB/s，必须上 10 Gb 或 RDMA —— 这是**部署决策**。`keel analyze net` 根据 deployment 声明的通道带宽与频率估算链路占用，超 70% 即告警。

> RDMA 当前**未选型**（是 `verbs` 还是 `PCIe P2P` 取决于"板内互联"还是"跨机"，两者不是一回事），见 [16 §7](16-dependencies.md)。默认构建不含 RDMA。

---

## 4. 执行与调度

### 4.1 线程创建清单（每个 RT 线程必做）

```cpp
pthread_attr_t attr;
pthread_attr_init(&attr);
pthread_attr_setstacksize(&attr, 256 * 1024);          // 显式栈，不用默认 8 MB
pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);
pthread_attr_setschedpolicy(&attr, SCHED_FIFO);
sched_param p{};                       // C++17：不能用指定初始化器（C++20）
p.sched_priority = prio;
pthread_attr_setschedparam(&attr, &p);
// 创建后
pthread_setaffinity_np(th, sizeof(cpu_set_t), &cpuset);
pthread_setname_np(th, "keel.ctrl");                   // 便于 top/ps 排查
mlockall(MCL_CURRENT | MCL_FUTURE);                    // 进程级，启动时一次
```

### 4.2 系统配置清单（`keel doctor` 逐项检查并在启动时告警）

这张表是**踩坑清单**，不是可选项。很多团队以为"上了 PREEMPT_RT 就实时了"，结果被 C-state 与 THP 打回原形。

| 项 | 要求 | 不满足的后果 |
|---|---|---|
| 内核 | PREEMPT_RT。**Linux 6.12 起已合入主线**（2024-11），可直接用 vanilla 内核 | 调度抖动从 µs 级劣化到 ms 级 |
| `isolcpus` | `isolcpus=managed_irq,domain,nohz` | 通用调度器把任务放到 RT 核 |
| `nohz_full` | 隔离核关闭 tick。**注意：它会提高内核→用户态的转换延迟**，适合长驻用户态、系统调用少的负载；短周期高频系统调用的负载反而应保留 tick | 周期 tick 引入抖动 / 或 syscall 路径变慢 |
| `rcu_nocbs` | 隔离核不承担 RCU 回调 | RCU 软中断长尾 |
| `irqaffinity` | 默认中断不落在 RT 核 | 中断风暴破坏实时性 |
| C-state | `processor.max_cstate=1` 或 `idle=poll` | 深度睡眠唤醒延迟 50–200 µs |
| 频率调节 | `performance` governor | 降频导致 WCET 漂移 |
| THP | 关闭，或对 SHM 显式用 hugetlb | 内存规整（compaction）引入毫秒级停顿 |
| `RLIMIT_MEMLOCK` | `unlimited` | `mlockall(MCL_FUTURE)` 后续分配失败 |
| `sched_rt_runtime_us` | 保留默认 `950000/1000000`；若设 `-1` 需确认新内核仍保留 deadline server 带宽（内核要求 runtime/period > 0.05） | RT 线程跑飞饿死整机，或 deadline 任务拿不到带宽 |

> **必须澄清的认知**：`isolcpus` **只是"尽力而为"的放置提示**，不会阻止已绑定到该核的内核线程、定时器与中断。隔离效果必须用 `osnoise` / `timerlat` / `rtla` **实测**，不能假设。`keel doctor` 内置这一测量。

### 4.3 抖动目标的现实边界

| 平台 | 实测 worst-case 抖动量级 | 数据来源性质 |
|---|---|---|
| x86 + 隔离核 + 良好调优 | 3–12 µs（空载），干扰下 36–39 µs | 公开实测 |
| ARM SoC（共享 LLC、DDR 竞争、NPU 抢带宽），250 Hz 控制环重压 | 约 **220 µs**（占 4 ms 周期的 5.6%） | 公开实测 |

**架构结论（写入设计约束）**：

- **Keel 不承诺 µs 级硬实时闭环**（电机电流环、力矩环这类 < 10 µs 的场景应交给 MCU + RTOS）
- Keel 的目标区间是 **100 µs – 10 ms**：感知、规划、通信调度、车身控制
- 因此 README 中的抖动指标必须标注平台与负载条件，**不得把它当作跨平台保证**
- 残余抖动的主要来源是**内存层次争用**，不是调度器 —— 这也是为什么 §2 的零拷贝与缓存行对齐如此重要

**本仓库自己的 scheduler 实测（Linux，2026-12-15）**：1000 Hz 名义节拍实测 **999.96 Hz**；调度器自身 CPU 占用从 99.96% 降到 **~1%**（空载组件、无绑核优化）。这组数字只说明"节拍与自身开销可控"，**不代表**上表的 worst-case 抖动。

### 4.4 调度策略

**DataTriggered（默认）**：数据到达 → 推入 executor 就绪队列 → 线程按优先级取任务。同优先级 FIFO。

**TimeTriggered（硬实时推荐）**：离线生成调度表，每核一个 timer 线程按下表派发：

```
offset(µs)   component          budget(µs)
   0         lidar_driver          200
 500         fusion                800
1300         planner              1500
2800         controller            300
3100         (idle)
...
10000        ← 下一周期
```

生成：`keel analyze sched --deploy ... --wcet wcet.json --out schedule.yaml`。算法为带约束的贪心 + 局部搜索（非全局最优，但可解释、可人工调整）。

**PriorityDriven**：速率单调分配优先级，加载期做 RMA 判定 `U = Σ(WCET_i / T_i) ≤ n(2^(1/n) − 1)`。不满足则**拒绝启动**并指出哪个组件超预算 —— 远好于运行期随机丢帧。

### 4.5 SCHED_DEADLINE 的取舍

若需要**带宽隔离**（一个 pipeline 超时不拖垮另一个），`SCHED_DEADLINE` 优于 `SCHED_FIFO`。但它有一组硬约束，必须在设计期就接受：

| 约束                                           | 后果                                                              |
| -------------------------------------------- | --------------------------------------------------------------- |
| 必须做准入控制                                      | 不做则"no guarantee can be given on the actual scheduling"（内核文档原话） |
| `runtime ≥ WCET`、`deadline = D`、`period ≤ P` | 参数填错直接失去可调度性保证                                                  |
| `runtime > deadline` 被内核拒绝                   | 配置必须自洽                                                          |
| **不能 fork**                                  | 子进程模型不可用                                                        |
| `sched_setaffinity()` **无效**                 | 必须用 cgroup v2 的 `cpuset.cpus.partition` 建受限 root domain         |
| `sched_yield()` = 立即自我限流                     | 不能在 dl 任务里用 yield 做让出                                           |
| 带宽记在 RT 预算账上                                 | 与 `sched_rt_runtime_us` 相互挤压                                    |
| 超额即 throttled 到下一周期                          | 超时后**无法补偿**，只会整周期丢失                                             |

**Keel 的策略**：`dedicated` executor 默认 `SCHED_FIFO`（简单、可预测）；`isolation: bandwidth` 选项切到 `SCHED_DEADLINE` + cgroup 分区，并在加载期自动做准入计算。

### 4.6 优先级反转

- RT 路径**全程无锁**（无锁池 + 原子索引），从根上避免
- 非 RT 路径使用 `PTHREAD_PRIO_INHERIT` 互斥量 —— **默认 mutex 没有优先级继承**，必须显式设置
- 禁止在 RT 线程中调用可能阻塞的系统调用（`keel validate` 静态检查 + 运行期采样告警）
- **禁止"自旋等标志位"**：在 PREEMPT_RT 上 `spinlock_t` 已变成可睡眠锁，自旋等待会被高优先级线程抢占而**活锁**。需要序列保护时用 `seqcount_spinlock_t` / `seqcount_mutex_t`

### 4.7 看门狗

每个 RT 线程在 SHM 维护心跳（`last_beat_ns`），独立看门狗线程（最高优先级、独占核）周期检查：

- 超时 → 记录 `deadline_miss`（含组件名、截止时刻、实际耗时）
- 连续 N 次 → 通知 Supervisor 触发降级
- 看门狗**不重启进程**（进程生命周期归 launch 层），只上报

---

## 5. 时间同步

### 5.1 分层时间源

```
GNSS/PPS ──► PHC（网卡硬件时钟）──► gPTP 主时钟 ──► 各节点 PHC ──► CLOCK_REALTIME
                                        │
                                        └──► 传感器触发信号（相机曝光 / 激光雷达扫描起始）
```

实现：`linuxptp`（`ptp4l` 用硬件时间戳 + `phc2sys` 同步 PHC 到系统时钟）。

标准基线：**IEEE 802.1AS-2020 + 802.1ASdm-2024（热备 + 时钟漂移误差降低）+ 802.1ASdr-2024（术语与时间完整性）**。

> 注意：`802.1AS-2020-Rev`（roll-up 修订）截至 2026-12 仍在小范围工作组投票，**尚未发布**。合规声明不要写"符合最新版 802.1AS"，应列具体 amendment。

### 5.2 精度：标准愿望 vs 工程现实

标准意图是端到端 1 µs，但 IEEE 自己在 2026 年的产业报告中直言：**"many implementations are 10x or 100x worse than this over fewer hops — particularly automotive devices"**。

器件级可达指标（车规 PHY 带 1588 硬件时间戳）：1PPS 同步 offset 变化 ±30 ns，单周期抖动 ±15 ns；点对点优化配置可到 ±1 ns。

**结论**：误差预算必须由**实测**给出，不能引用标准数字。`keel doctor` 提供 gPTP 精度与稳定性测量。

### 5.3 消息头必须携带的不止一个时间戳

```cpp
struct Header {
  uint64_t seq;              // 发布序号
  int64_t  t_capture;        // 物理采样/曝光中心时刻（硬件时钟域）
  int64_t  t_publish;        // 发布时刻
  int64_t  t_host;           // 主机收到时刻
  uint32_t clock_domain_id;  // 时间域
  uint16_t sync_quality_ppb; // 当前时钟同步质量（频率偏差估计）
  uint16_t sync_age_ms;      // 距上次可信同步的时长
  uint32_t source_id;
};
```

只有 `t_capture` 能用于融合；`t_publish` / `t_host` 只用于诊断。`sync_age_ms` 让上层能判断"这两个样本的时间戳还可信吗"。

### 5.4 相机时间戳的正确算法：曝光中心

这是量产中最容易被忽略的细节：

- **全局快门**：首行曝光中心即整帧中心
- **卷帘快门**：`t_frame = t_row0_exposure_center + (row × row_period)`
- 触发左对齐 / 右对齐会影响读数方式

不同快门类型、不同触发模式必须分别处理，否则在高速场景下会产生与速度成正比的系统性偏差。

### 5.5 "时间戳时刻 ≠ 测量有效时刻"

即使所有传感器在同一时间域打戳，**戳代表的瞬间与实际测量有效瞬间之间仍有 offset**，融合前必须逐传感器标定。中间件提供机制（`sensor_delay_ns` 标定参数 + `t_capture` 扣除），标定工作属于感知/标定团队。

量产域控的实测参考：LiDAR–相机 < 100 µs，LiDAR–IMU < 50 µs，GNSS 短时失锁仍优于 200 µs；对应 mAP +5.8%、ID Switch −40%。

### 5.6 时钟健康度监控（标准之外，但必需）

gPTP 只规定"如何同步"，**不规定"如何知道同步已经不可信"**。Keel 必须自己实现：

| 监控项 | 阈值示例 | 超限动作 |
|---|---|---|
| offset 漂移 | > 10 µs 持续 100 ms | 告警；> 1 ms 则禁用跨传感器融合 |
| rate ratio 漂移 | > 100 ppm | 告警 |
| GM 切换 / BMCA 重选 | 事件 | 记录 + 观察窗口 |
| sync 报文超时 | > 3 个 sync 周期 | 降级 |
| `sync_age_ms` | > 1000 ms | 时间戳标记 `untrusted`，融合拒绝使用 |

> 这是 SOTIF 与时间同步的交汇点：时钟失效是**触发条件**，不监控就等于把性能局限留给运气。

### 5.7 时间戳传递链铁律

```
传感器中断/DMA 完成
   └─► 驱动读硬件时间戳 → t_capture（此后不可变）
         └─► 中间件：只填 t_publish / t_host
               └─► 算法：用 t_capture 融合
                     └─► 录制：全部字段落盘
```

**禁止**任何中间层"刷新" `t_capture`。CI 检查：`t_publish − t_capture > 50 ms` 视为链路异常积压（阈值可配）。

---

## 6. 背压与丢帧的运行时实现

| 策略 | 触发 | 行为 | 指标 |
|---|---|---|---|
| `drop_oldest` | latest 通道被覆盖 | 旧样本 refcount 归零 | `dropped_total` |
| `drop_newest` | 队列满 | 新样本不发布，返回 `ResourceExhausted` | `dropped_total` |
| `block(bounded)` | 队列满 | 发布者等待，超时升级为 deadline miss | `block_us` 直方图 |
| `pool_exhausted` | chunk 池空 | 覆盖最旧可回收 chunk；无可回收则失败 | `pool_exhausted_total` |

**所有丢弃必须可见**：`keelctl latency <topic>` 同时显示延迟分位与丢弃率。这个设计针对的是一个真实的失败模式 —— 系统"看起来正常"，实际已经丢掉了一半数据。
