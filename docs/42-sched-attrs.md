# 42 · 创建期线程属性：`SCHED_RR` / `nice` / 线程栈（附 `SCHED_DEADLINE`）

本文补的是执行器映射层最后三个"逐条警告 `W_EXECUTOR_UNSUPPORTED`"的字段：

| 字段 | 旧状态（docs/35 §4.1、§9） | 现在 |
|---|---|---|
| `policy: rr` | `ScheduleConfig` 只会切 `SCHED_FIFO`，警告后按 FIFO 跑 | 如实映射成 `SCHED_RR` |
| `nice` | `ScheduleConfig` 没有这个字段，警告后丢弃 | 线程入口 `setpriority` 落地；`other` 专用 |
| `stack_kb` | "必须在 `pthread_create` 之前设 attr"，警告后丢弃（实际用 8 MiB 默认栈） | `pthread_attr_setstacksize`，**创建期**生效 |

改动落在 `include/keel/scheduler.h`、`include/keel/executor_plan.h`、
`include/keel/deployment.h`（一条新错误码）、`include/keel/pal/rt.h` 与
`src/pal/rt_posix.cc`；验收在 `tests/sched_attr_test.cc`。`W_EXECUTOR_UNSUPPORTED`
这个错误码**已经没有生产者**（错误码表里保留仅为兼容旧日志）。

---

## 1. 为什么"跑起来再设优先级"是错的

旧路径（`Scheduler::ThreadMain` 的第一段）：

```cpp
std::thread(...);                       // 默认属性：SCHED_OTHER、8 MiB 栈、继承创建者的亲和性
// —— 线程已经可以被调度，但还没被"改正" ——
PinCurrentThread(config.core);          // ① 事后绑核
TrySetPriority(config.priority, ...);   // ② 事后切 SCHED_FIFO
```

`docs/03-runtime.md` §4.1 的创建期清单要求的是**在 `pthread_create` 之前**把
`pthread_attr_setstacksize` / `pthread_attr_setinheritsched(PTHREAD_EXPLICIT_SCHED)` /
`pthread_attr_setschedpolicy` / `pthread_attr_setschedparam` 全部设好。理由有三层，
严重程度递增：

1. **窗口**：从 `pthread_create` 返回到 ② 执行完之间，线程是一个普通的 CFS 任务，
   可能被抢占、被迁移到别的核，再被"提升"。窗口本身只有两次系统调用
   （本机微基准 `sched_setaffinity` 374 ns + `pthread_setschedparam` 826 ns ≈
   **1.2 µs**，200k 次平均），但它是**不可控**的：线程什么时候第一次被调度由 CFS
   决定，系统忙时可以到毫秒级。
2. **顺序**：① 先于 ②，所以绑定与优先级不是一次原子的调度决策。绑核要在正确的
   优先级下才有意义（否则 RT 线程可能在错误的核上先跑一段，把 cache 状态带偏）。
3. **栈根本改不了**：`pthread_attr_setstacksize` 是**创建期唯一**的入口，运行期
   没有任何 API 能改线程栈。`stack_kb: 256` 写在部署图里、运行时用 8 MiB，
   这行配置就是谎言——正是 docs/35 当初打警告的原因。

所以本次把 ①②③ 一起搬到创建期。`nice` 是唯一例外（见 §4）：内核的
`sched_param` 只有 `sched_priority`，nice 没有 attr 表达方式，只能在线程入口
第一件事 `setpriority`，仍早于第一次 `Step()`。

---

## 2. 创建期属性怎么落地

### 2.1 代码路径

`ScheduleConfig` 新增三个字段（`policy` 用独立枚举，避免 scheduler.h 依赖
deployment.h 的数据模型）：

```cpp
enum class SchedPolicy { kAuto, kOther, kFifo, kRr };   // kAuto = 旧写法兼容

struct ScheduleConfig {
    ...
    SchedPolicy policy = SchedPolicy::kAuto;  // kAuto: priority > 0 等价 fifo
    int priority = 0;                         // fifo/rr 的 sched_priority
    int nice = 0;                             // 只有 other 有效
    size_t stack_kb = 0;                      // 0 = 平台默认
};
```

创建期只有一段代码，公开成 `keel::ConfigureThreadAttributes`（装配器自己建线程
时也必须用它，否则同样的 bug 会重演）：

```cpp
int ConfigureThreadAttributes(const ScheduleConfig& config, pthread_attr_t* attr) {
    if (config.stack_kb != 0) {
        pthread_attr_setstacksize(attr, clamp(config.stack_kb * 1024, PTHREAD_STACK_MIN));
    }
    if (config.effective_policy() == SchedPolicy::kOther) return 0;  // 继承创建者
    pthread_attr_setinheritsched(attr, PTHREAD_EXPLICIT_SCHED);      // 不设这行，下面两行不生效
    pthread_attr_setschedpolicy(attr, NativePolicy(policy));         // SCHED_FIFO / SCHED_RR
    sched_param p{}; p.sched_priority = config.priority;
    return pthread_attr_setschedparam(attr, &p);
}
```

`Scheduler::Start` 的创建序列（`CreateThread`）：

```
pthread_attr_init
  → ConfigureThreadAttributes
  → pthread_create(&tid, &attr, ThreadTrampoline, &contexts_[i])
  → pthread_attr_destroy
```

线程入口（`ThreadMain`）按固定顺序做四件事，全部早于第一次 `Step()`：

```
① pthread_getschedparam  → 记录"创建期属性到底生效了没有"（priority_at_create）
② sched_setaffinity      → 绑核（抓不到就 core_actual = -1）
③ 创建期没生效时再 pthread_setschedparam 补救一次（非特权必失败，如实记录）
④ setpriority(PRIO_PROCESS, 0, nice)  → nice（没有 attr 表达方式）
```

### 2.2 关键坑：`EPERM` 发生在 `pthread_create`，不是 `pthread_setschedparam`

这是本任务最容易写错的一处。给 `pthread_attr_t` 设了 `SCHED_FIFO` / `SCHED_RR`
之后，**非特权进程的 `pthread_create` 直接返回 `EPERM`**——内核在创建线程时就要
确定调度类，不给你"先建后改"的机会。如果按旧思路（创建成功后 `setschedparam`
失败才降级）写，`Start()` 会在非 root 机器上直接失败，整棵树的红线就断了。

`Start` 的降级路径：

```cpp
rc = pthread_create(&tid, &attr, trampoline, ctx);      // attr 带 fifo/rr
if (rc != 0 && policy != kOther) {
    slot.create_error = rc;                              // 记为 EPERM
    ScheduleConfig fallback = config;
    fallback.policy = kOther;                            // 只丢掉调度属性
    rebuild attr (仍然带 stack_kb)  → pthread_create     // 栈不能跟着一起丢
}
```

降级后的线程以 `SCHED_OTHER` 照常跑满节拍，`stats()` 报告
`priority_applied=false`、`priority_error=EPERM`、`create_error=EPERM`。
**权限不足不是启动失败**，与 `pal/rt.h` 文件头的"失败不致命"是同一条约定。

### 2.3 实测证据

远端：x86-64 / 16 逻辑核 / g++ 13.3.0 / glibc 2.39 / 内核 7.0.0-42 / 非 root
（uid=1000，`ulimit -r` = 0，`PTHREAD_STACK_MIN` = 16 KiB，`sched_rt_runtime_us` = 950000）。

栈（组件里 `pthread_getattr_np` + `pthread_attr_getstacksize` 读回）：

```
[1] 栈大小：stack_kb 在 pthread_create 之前生效（组件内 pthread_getattr_np 读回）
       thin_256k     请求 stack_kb=256   实测=256   KiB  steps=61
       fat_1m        请求 stack_kb=1024  实测=1024  KiB  steps=61
       default_stack 请求 stack_kb=0     实测=8192  KiB  steps=61
       main thread stack=8184 KiB（不受 worker 的 attr 影响）
```

属性结构（不需要特权，直接读 `pthread_attr_t`）：

```
fifo + priority=80 + stack_kb=512 → stacksize=512 KiB
                                    inheritsched=PTHREAD_EXPLICIT_SCHED
                                    schedpolicy=SCHED_FIFO
                                    schedparam.sched_priority=80
rr   + priority=40 + stack_kb=128 → schedpolicy=SCHED_RR, sched_priority=40
other（无实时请求）               → stacksize 照设，inheritsched=PTHREAD_INHERIT_SCHED
```

创建期 vs 运行期的区别，在非特权机器上也是可观测的：

```
[3] fifo_40  create_error=1  priority_at_create=0 priority_applied=0 priority_error=1 第一拍=SCHED_OTHER/0
    rr_40    create_error=1  priority_at_create=0 priority_applied=0 priority_error=1 第一拍=SCHED_OTHER/0
```

`create_error=1`（EPERM）由 `pthread_create` 返回——**默认属性的 `pthread_create`
永远不会返回 EPERM**，这本身就是"创建期调度属性确实进了 attr"的直接证据。
`[3]` 同时断言 `Start()` 成功、线程跑满 61 步、第一拍是完整的
`SCHED_OTHER/0`（没有"半实时"状态）。

有 `CAP_SYS_NICE`（root 或 `setcap cap_sys_nice+ep`）时同一个用例走另一条分支：
`create_error=0`、`priority_at_create=1`，组件第一拍读到 `SCHED_FIFO|SCHED_RR + 45`。
本次测试机是非 root，这一支打 `[skip]`；结构证据由上面两段覆盖。

### 2.4 一个坑：`stack_kb` 是"至少"，glibc 会把更大的缓存栈复用给小请求

`pthread_attr_setstacksize(n)` 之后，`pthread_getattr_np` 读回的**不一定**是 `n`：
glibc 有线程栈缓存，退出线程的栈块会被留下来复用，而且是"更大也可以用"。
独立探针实测（同机）：

```
fat(1024) first                measured=1024 KiB
thin(256) after fat freed      measured=1024 KiB   ← 请求 256，拿到复用的 1024 块
mid(512) after thin freed      measured=1024 KiB
```

所以：

- 部署图里的 `stack_kb` 语义是**请求值/下限**，不是硬上限；`stack_kb: 256` 的线程
  在进程内曾经退出过一条 1 MiB 线程之后，可能拿到 1 MiB 的复用块。
- 它**绝不会**退化成默认的 8 MiB（那才是原 bug 的表现），也绝不会小于请求值。
- `tests/sched_attr_test.cc` 的 `[1]` 用进程里第一条线程钉住"恰好 256 KiB"这个
  精确值；`[3]` 只断言 `>= 256 && != 8192`（因为此时缓存里已经有 1 MiB 块）。
- `deploy::ExecutorStackBytes` 的核算是按请求值算的（docs/35 §6），比真实值小；
  这仍然比"假装栈免费"好，而且复用不增加新映射。要严格上限需要自己
  `mmap`+`pthread_attr_setstack`，本次不做（见 §9）。

---

## 3. `SCHED_RR` 该不该用

### 3.1 机制差别只有一条：时间片

| | `SCHED_FIFO` | `SCHED_RR` |
|---|---|---|
| 同优先级多线程 | **不轮转**：当前线程一直跑，直到阻塞/让出/被更高优先级抢占 | 按时间片轮转 |
| 时间片 | 无 | 默认 100 ms（`/proc/sys/kernel/sched_rr_timeslice_ms`，整机参数，最小 1 ms） |
| 优先级范围 | 1..99 | 1..99 |
| 权限 | `CAP_SYS_NICE` 或 `RLIMIT_RTPRIO > 0` | 同上 |

时间片是**整机**参数，不是每线程属性：没有一个 per-thread 的 timeslice 设置。
这一点直接决定了下面的结论。

### 3.2 对 1 kHz 控制环意味着什么

1 kHz 环每 1000 µs 醒一次、算几百 µs、再主动睡眠。它每毫秒就让出 CPU，所以
**RR 的 100 ms 时间片几乎永远不会走完**——两条同优先级的 1 kHz 线程在 RR 下
与 FIFO 下的行为几乎一样。

反过来说，如果时间片真的走完了（说明有个同优先级的线程连续算了 100 ms 不让
CPU），对这个 1 kHz 环来说已经**丢了 100 个周期**。RR 的"公平"在这里不是保护，
而是"把灾难推迟到 100 ms 之后"。

```text
FIFO：一条同优先级线程跑飞 → 另一条 1 kHz 环永远不跑（饿死）
RR  ：一条同优先级线程跑飞 → 另一条每 100 ms 拿到一个片 → 仍然丢 100 个周期
```

### 3.3 结论与建议

**对 1 kHz（以及任何 ≤ 1 kHz、每周期主动睡眠的）控制环，没有理由用 `SCHED_RR`：
用 `SCHED_FIFO` + 每优先级一条线程 + 独占核。** 保留 RR 不是因为它在控制环上有
优势，而是为了：

1. **如实表达既有部署声明**：`policy: rr` 是部署图里合法的一档，映射层不能把它
   偷偷变成 FIFO（那是文档说谎）；
2. **映射表完整**：`other` / `fifo` / `rr` 与 Linux 调度类一一对应，不做"部分支持"；
3. 确有 RR 合理的那一类负载（见下）。

**什么场景该用 RR**（有说服力的适用面）：

| 场景 | 用 RR？ | 原因 |
|---|---|---|
| 多个**同优先级、CPU-bound、可能长时间不让出**的 RT 线程共享一核（数据搬运、编解码、日志落盘） | 是 | FIFO 下第一条会把其余饿死；RR 把饿死时间限制在一个时间片内 |
| 独占核 + 每优先级只有一条线程的周期环 | **否**（FIFO） | 没有同优先级竞争者，RR 只增加片边界上的额外抢占点 |
| 不确定某条 RT 线程会不会跑飞，想要"防呆兜底" | 可以，但**必须同时把 `sched_rr_timeslice_ms` 调小** | 100 ms 默认片对 1 kHz 环毫无保护意义；这是整机部署决策 |
| 既有系统/团队规范要求 `rr` | 是（兼容） | 部署图说了算；但要知道它不会让 1 kHz 环更实时 |

> 如果目标是"既不饿死又保证截止时间"，正确的工具是 `SCHED_DEADLINE`
> （内核的 CBS 带宽控制），不是 RR。**本仓库已实现**，见 §11——但它和 RR/FIFO
> 走的不是同一条落地路径（DL 没有创建期表达方式）。

### 3.4 怎么在代码里选

```cpp
config.policy = keel::SchedPolicy::kFifo;   // 控制环
config.priority = 80;
// 或
config.policy = keel::SchedPolicy::kRr;     // 同优先级 CPU-bound 工作线程
config.priority = 50;
```

两者都用同一套 `pthread_attr_t` 创建期路径；差别只在 `pthread_attr_setschedpolicy`
的入参。`pal::RtConfig` 也加了 `policy` 字段（默认 `kFifo`，保持旧调用方语义）。

---

## 4. `nice` 的处置：矛盾判**错误**，不是警告

### 4.1 事实

- nice 是 **CFS（`SCHED_OTHER`）的权重**。实时类按调度类分派，根本不查 nice；
  `setpriority` 改的 nice 对 `SCHED_FIFO`/`SCHED_RR` 线程**没有任何效果**。
- nice 没有 `pthread_attr_t` 表达方式（`sched_param` 只有 `sched_priority`），
  所以它不能像栈/策略那样走创建期，只能在线程入口第一件事 `setpriority`。
- 非特权进程只能把 nice 调**大**（降优先级）；调小（提高优先级）返回 `EACCES`。

### 4.2 决策：`E_EXECUTOR_NICE_CONFLICT`，静态错误

`policy: fifo` + `nice: -5` 是**自相矛盾**的配置：写它的人相信 nice 会生效。
两种处理方式：

- 警告 + 忽略 nice：运行期行为与部署图的字面意思不符，而且警告很容易被日志淹掉。
  这正是本仓库最不能接受的行为（docs/35 开篇的"部署图不能说谎"）。
- **错误 + 拒绝启动**（本次选择）：与 `E_EXECUTOR_PRIORITY`（`other` + 非零
  priority 判错）完全同一条约定——"两个字段不可能同时成立"就是输入错误，
  不是环境限制。

落地在两层，判据只有一个：

| 入口 | 行为 |
|---|---|
| `deploy::ValidateExecutors`（YAML / `keel analyze` / CI） | `E_EXECUTOR_NICE_CONFLICT`（error，`HasError` 为真必须拒绝启动） |
| `keel::ScheduleConfigError`（手写 `ScheduleConfig`） | 非空原因；`Scheduler::Start()` 返回 false，`start_error()` 给出完整句子 |

`nice` 只在 `other` 下合法，且：

- `nice=0` 永远合法（表示不改）；
- `policy=other` + `nice=5` → 线程入口 `setpriority` 成功，第一拍 `getpriority` 读回 5；
- `policy=other` + `nice=-10` + 非 root → `EACCES`，`nice_applied=false`、
  `nice_error=13`，线程照常跑（降级，不是失败）；
- `policy=fifo/rr` + `nice!=0` → 上述错误；
- 旧写法 `priority=10` + `nice=5`（policy 留默认 `kAuto`）→ 等价 fifo，同样报错。

实测：

```
nice=5:   第一拍 getpriority=5  stats.nice_applied=1  nice_error=0
nice=-10: nice_applied=0        nice_error=13(Permission denied)  第一拍 nice=0
Start() 拒绝原因：第 0 个调度项（"fifo_nice"）配置非法：policy=fifo 与 nice=-5 矛盾：
                 nice 是 SCHED_OTHER（CFS）的权重，实时类按调度类分派、完全不看它。
                 删掉 nice（0 = 不改），或把 policy 改成 other
```

---

## 5. 真线程池：**没有做**（也不做假的）

现状没变：`type: pool` 在 `deploy::BuildExecutorPlan` 里仍然是**轮转绑核**，
`Scheduler` 仍然"每组件一条线程"。

"真线程池"意味着 **M 条线程跑 N 个组件（N > M）**，组件要能跨线程调度。代价清单：

| 要改的东西 | 影响 |
|---|---|
| `Step()` 的调用者不再是固定线程 | 组件的线程局部状态（`thread_local`、FP 环境、信号掩码、errno、栈上缓冲）不再有稳定归属；组件作者必须知道"我可能在任何线程上被调用" |
| `Slot` 归属 | 统计从"每线程一槽"变成"每任务一槽"，写入者变成多个 worker，`stats()` 语义与缓存行布局一起改 |
| 每线程属性（core / policy / priority / nice / stack） | 这些属性属于**线程**，不再属于组件；部署图里"执行器 → 组件"的映射失去直接含义，"把组件 A 绑到核 3"需要变成"任务调度策略" |
| 停机和生命周期 | `Stop()` 现在 join 固定线程；池要处理队列排空、在飞任务、组件热替换 |
| 确定性 | 同组件的两次 `Step` 可能落在不同核（cache 亲和性没了），与 `isolated` 执行器的语义直接冲突 |
| 现有验收 | `scheduler_test`（并发/节拍/提前退出）、`deploy_cores_test`（轮转绑核）、`capi_runtime`（每组件线程的 `keel_scheduler_*` 语义）都要重写判据 |

这不是"加个任务队列"就能完成的改动，等于重写执行器层的语义；而且它与本仓库
"每组件一条固定线程 + 确定性"的核心模型冲突。**本次跳过**，理由记录在此；
真要做应该单独立项（设计文档 + 新的执行器类型，而不是让 `pool` 偷偷改变语义）。

轮转绑核的现状与理由仍见 docs/35 §4.2——它不假装是线程池，只是把池的核集合
摊开给 N 条线程。

---

## 6. 失败语义（明确不变）

| 情形 | 结果 |
|---|---|
| 非 root + `policy: fifo/rr` | `pthread_create` 返回 `EPERM` → 保留栈属性重建 → 线程以 `SCHED_OTHER` 跑；`create_error=EPERM`、`priority_applied=false`、`priority_error=EPERM`；**`Start()` 成功** |
| cgroup cpuset 不含目标核 | `sched_setaffinity` 失败 → `core_actual=-1`，照常跑 |
| 非 root + `nice<0` | `setpriority` 返回 `EACCES` → `nice_applied=false`、`nice_error=13`，照常跑 |
| `policy: fifo/rr` + `nice!=0` | 加载期错误（`E_EXECUTOR_NICE_CONFLICT`）；手写配置下 `Start()` 返回 false |
| `stack_kb` 非法 / `priority` 越界 / `other`+priority | `ScheduleConfigError` + `Start()` 返回 false（配置错误，不是环境限制） |
| `pthread_create` 因其它原因失败（EAGAIN 等） | `Start()` 返回 false，`start_error()` 给出 errno |

`Scheduler::Stats` 新增/变更字段：

| 字段 | 含义 |
|---|---|
| `priority_applied` | 请求的实时策略+优先级是否生效（创建期或入口补救成功） |
| `priority_at_create` | **创建期**是否就已生效（`true` 才说明 `pthread_attr_t` 这条路成功） |
| `priority_error` | 没生效时的 errno（EPERM=1、EINVAL=22……） |
| `create_error` | 带实时属性的 `pthread_create` 返回码；`EPERM` = 非特权降级。默认属性的 create 永不返回 EPERM，所以它是"创建期属性真的进了 attr"的证据 |
| `nice_applied` / `nice_error` | 请求的 nice 是否生效 / 失败 errno（只对 `other`） |

`PrintStats` 的列没有变（`prio` 列仍是 `Y` / `N` / `-`），避免影响既有日志解析。

一个边角（既有行为，本次没改）：`policy=other` 时**不**强制
`PTHREAD_EXPLICIT_SCHED`，普通线程继承创建者的调度策略（与 `std::thread` 一致）。
如果从一条 `SCHED_FIFO` 线程里 `Start()`，worker 会继承那条实时策略，配置写
`other` 也不生效。部署时应在普通线程里装配并启动 `Scheduler`。

---

## 7. 测试

`tests/sched_attr_test.cc`（新增，130 项断言 / 0 失败 / 3 个环境 `[skip]`）：

| 用例 | 覆盖 |
|---|---|
| `[1]` 栈大小 | 256 KiB / 1 MiB / 默认 三组，组件里 `pthread_getattr_np` 读回；主线程不受影响 |
| `[2]` 创建期属性 | 不需要特权：直接读 `pthread_attr_t` 的 stacksize / inheritsched / schedpolicy / schedparam（fifo 与 rr 各一组）；`stack_kb=0` 不主动改 |
| `[3]` 降级 | 非 root：`Start()` 成功、线程跑满、`create_error=EPERM`、`priority_applied=false`、第一拍为完整的 `SCHED_OTHER/0`；栈属性没有被降级一起丢掉 |
| `[4]` 第一拍 | `Step()` 里第一次 `pthread_getschedparam`；有 `CAP_SYS_NICE` 时必须是请求的实时策略，没有时 `[skip]` 并钉住"降级是完整的" |
| `[5]` nice | 部署层 `E_EXECUTOR_NICE_CONFLICT`（fifo/rr 各一）；`ScheduleConfigError` 同判据；`nice=5` 第一拍读回 5；`nice=-10` 非 root `EACCES` 降级；`kAuto+priority+nice` 同样拒绝 |
| `[6]` 配置校验 | rate / core / nice / stack / other+priority / fifo+0 / rr+120 / fifo+nice 逐个拒绝；`Start()` 拒绝后状态干净 |
| `[7]` 映射 | `rr + priority + stack_kb` 与 `other + nice` 全字段进 `ScheduleConfig`，且**没有** `W_EXECUTOR_UNSUPPORTED` |

`SCHED_DEADLINE` 的验收在 **`tests/sched_deadline_test.cc`**（新增，**109 项断言 /
0 失败 / 2 个环境 `[skip]`**，约 0.2 s）：API 形状（§11.1 的三条 EINVAL/不存在）、
两层配置校验、PAL 原语的 `EPERM` vs `EINVAL`、端到端生效或完整降级、`other`+
`fifo`+`deadline` 共存、以及 Build 期的 period 区间与单核带宽警告。判据与实测见
§11.6。

既有测试的联动：

- `scheduler_test`：**不改一行**，8 个用例全过（旧写法 `priority=10` 经 `kAuto`
  仍等价于"请求 FIFO"；非 root 的 `EPERM` 仍只报告不失败）。
- `deploy_cores_test`：原先把 `rr`/`nice`/`stack_kb` 断言成三条警告的三处，改为
  断言"如实映射 + 没有 `W_EXECUTOR_UNSUPPORTED`"，并新增一条
  `E_EXECUTOR_NICE_CONFLICT`；**152 项断言 / 0 失败 / 1 个 `[skip]`**。
- `rt_test`：`RtConfig` 加了 `policy`（默认 `kFifo`），旧用例一字未改，全过。
- 依赖 `Scheduler` 的其它目标（`jit_w5`、`fault_matrix_test`、`soak_test`、
  `capi_*`、`robot_app`、`pipeline`）全部重跑通过。

远端（x86-64，16 核，非 root）：

```
ctest -R 'sched|deploy_cores|rt_test|fault_matrix|jit_w5|soak|capi|robot_app|pipeline'
100% tests passed, 0 tests failed out of 12
```

整树全量（`bash scripts/build_linux.sh --jobs 12` = configure + build + 全量 ctest，
`-Wall -Wextra -Werror`，构建日志 **0 warning / 0 error**）：**69/69 通过**。
（69 = 本条改动前的基线 62 + 同期其它轨道新增的 6 个目标 + 本条的
`sched_attr_test`；62/62 的基线在同一棵树上、改动之前单独跑过。）

`--asan`（Debug + ASan/UBSan）下 `sched_attr_test` 仍是 **130 项 / 0 失败**，
256 KiB 栈在 sanitizer 下也成立（`pthread_getattr_np` 读回 256 / 1024 / 8192，
与 Release 一致）。

---

## 8. 创建期 vs 运行期设优先级：1 kHz 下到底差多少

把问题拆成"稳态"与"启动"两段，答案不一样：

### 8.1 稳态（每秒 1000 个周期中除第一拍以外的所有拍）

**差距 ≈ 0。** 只要优先级已经生效，无论它是创建期设的还是运行期设的，第 2..N
拍的调度行为完全一样。1 kHz 环的稳态抖动由内核调度延迟、cache/内存争用、C-state
决定（docs/03 §4.3：隔离核 3–12 µs，干扰下 36–220 µs），与"何时设优先级"无关。

### 8.2 启动第一拍（以及每次重启线程组）

差距是**结构性**的，而且远大于"两次系统调用"：

- 直接成本：`sched_setaffinity` + `pthread_setschedparam` 两次 syscall，
  本机微基准 **~1.2 µs**（374 + 826 ns，相对 1000 µs 周期 = 0.12%），单看可以忽略。
- 真实成本：在提升之前，线程是一个**普通 CFS 任务**。它什么时候第一次被调度、
  会不会先被迁移到另一颗核，由 CFS 决定——16 核跑满时可能是 **1–10 ms**，
  也就是 **1–10 个周期**。这跟"多花 3 µs"完全不是一个量级。
- 更糟的是**不可观测**：`stats()` 的 `late` 从 `start_ns` 开始算，而 `start_ns`
  取在提升**之后**。所以旧实现里"第一拍晚到 5 个周期"这件事在数据里根本不存在，
  看起来一切正常。机器人上电、系统最忙的时候正好是启动时刻——这正是最需要
  数据可信的时候。
- 栈是**运行期根本补不了**的：`stack_kb: 256` 如果没在创建期落地，这条线程整个
  生命周期都在用 8 MiB（地址空间 + 缺页行为 + TLB 全部不同），不存在"晚一点改"。

### 8.3 结论

| 维度 | 创建期 vs 运行期 |
|---|---|
| 稳态 1 kHz 抖动 | 无差别（都是已生效的 RT 策略） |
| 启动第一拍是否可信 | **决定性**：旧实现可能晚 1–10 个周期且测不出来；新实现第一拍就在目标策略/栈上 |
| 栈 / nice | 栈只有创建期（运行期无 API）；nice 只有入口（无 attr），两者都不是"可以晚点做"的项 |
| 失败语义 | 不变：非特权仍是降级 + 报告，不是失败 |

一句话：**在 1 kHz 控制环里，创建期属性的价值不在"省了 3 µs"，而在于
"第一拍的调度状态是确定的、可观测的、与部署图一致的"**，而这是"先跑再改"
无论怎么优化都换不来的。

---

## 9. 边界与刻意不做

| 项 | 状态 | 原因 |
|---|---|---|
| `SCHED_DEADLINE` | **已实现**（§11） | 需要 CBS 带宽声明（runtime/deadline/period）与 **运行期** `sched_setattr`，确实不是"策略枚举再加一项"；`deadline < period`（显式截止期）仍不做 |
| `sched_rr_timeslice_ms` 调优 | 不做（检测/文档） | 整机参数（`/proc/sys/kernel/sched_rr_timeslice_ms`），影响所有 RR 线程；属于部署决策，见 §3.3 |
| 每线程 cpuset（`cpu_set_t`） | 不做 | `ScheduleConfig::core` 是 `int`；改公开结构是另一件事（docs/35 §4.2 同一结论） |
| 真线程池 | 不做 | §5 的代价清单；需要重写执行器语义 |
| 栈的硬上限（自己 `mmap` + `pthread_attr_setstack`） | 不做 | 要自己管 guard page / 与 ASan 交互；当前 `stack_kb` 是请求值（§2.4） |
| 把 `nice` 应用在创建期 | 不可能 | 内核 `sched_param` 只有 `sched_priority`，nice 没有 attr 表达方式 |
| `W_EXECUTOR_UNSUPPORTED` | 已无生产者 | 三项全部落地；错误码表保留仅为兼容旧日志 |

---

---

## 11. `SCHED_DEADLINE`：CBS 带宽，以及它为什么只能在运行期落地

§3.3 的结论是「想要'不饿死 + 有截止时间'，正确的工具是 `SCHED_DEADLINE`，不是
RR」。这一节补的就是 DL：**它确实不是"策略枚举再加一项"**——落地路径与 §2 的
创建期原则正面冲突，取舍写在 §11.3。

支持范围（刻意收窄，见 §11.6）：

- **隐式 deadline**：`deadline == period`。执行器只声明 `deadline_runtime_ns` /
  `deadline_period_ns` 两个字段，内核里的 `sched_deadline` 等于 `period`。
- 每线程一个 DL 实体（`Scheduler` 的"每组件一条线程"模型不变）。
- 不做 `deadline < period`、不做 GRUB / 带宽静态推导、不做 `util_min/max`
  （`sched_attr` 里那两个字段恒 0 = 不做 clamp）。

### 11.1 API 选择：`pthread_attr_*` 不是"不完整"，是**结构性不可能**

实测环境：x86-64 / glibc 2.39-0ubuntu8.13 / 内核 7.0.0-42 / g++ 13.3.0 / 非 root。

| 候选 API | 实测结果 | 说明 |
|---|---|---|
| `pthread_attr_setdeadline(attr, ns)` | **不存在** | `nm -D /lib/x86_64-linux-gnu/libc.so.6 \| grep -i deadline` **无输出**；`<pthread.h>` 与 `bits/pthread*` 里也没有声明；调用它直接编译错误 `'pthread_attr_setdeadline' was not declared`。它是 2010 年提交过、从未进 glibc 的提案 |
| `pthread_attr_setschedpolicy(attr, SCHED_DEADLINE)` | `EINVAL` | glibc 只放行 `OTHER/FIFO/RR/BATCH/IDLE`；`pthread_attr_getschedpolicy` 回读仍是 `SCHED_OTHER`（请求没进去） |
| `pthread_setschedparam(self, SCHED_DEADLINE, …)` | `EINVAL` | 同一条 glibc 白名单校验 |
| `sched_setscheduler(2)`（即使绕过 glibc） | `EINVAL` | 它只能从 `sched_param` 取 **sched_priority**，构造出的 `sched_attr` 里 runtime/deadline/period 全是 0 → 内核 `__checkparam_dl` 直接拒 |
| **`sched_setattr(2)`** | **可用**（非 root 是 `EPERM`，参数被接受） | 唯一能同时传三个参数的接口 |

所以结论不是"glibc 版本老"，而是：**DL 的三个参数没有 POSIX 表达方式**。任何
想"在 `pthread_create` 之前设好 DL"的写法，最后都会落到一个只带 `sched_priority`
的接口上，被内核以 `EINVAL` 拒绝。

glibc 连 `sched_setattr` 的包装函数都没导出，内核 uapi 的 `struct sched_attr` 也
不在 glibc 头里。落地方式（`src/pal/rt_posix.cc`）：

```cpp
struct SchedAttr {            // uapi VER1 = 56 B，字段顺序就是内核 ABI
    uint32_t size, sched_policy;  uint64_t sched_flags;
    int32_t sched_nice;  uint32_t sched_priority;
    uint64_t sched_runtime, sched_deadline, sched_period;
    uint32_t sched_util_min, sched_util_max;
};
syscall(SYS_sched_setattr, 0 /* 当前线程 */, &attr, 0);
syscall(SYS_sched_getattr, 0, &out, sizeof(out), 0);   // 回读
```

`SYS_sched_*attr` 不存在（非 Linux / 头文件太旧）时返回 `ENOSYS`，按"能力不可用"
降级，不假装成功。

### 11.2 内核的参数规则（全部实测，非文档推断）

参数校验发生在**权限检查之前**，所以下面这些边界在非 root 机器上也能测：合法的
参数得到 `EPERM`（只差权限），非法的得到 `EINVAL`。

| 规则 | 实测边界 |
|---|---|
| `runtime > deadline` | `EINVAL`（`runtime=600 µs, deadline=500 µs` 被拒） |
| `deadline > period` | `EINVAL`（`deadline=1 ms, period=500 µs` 被拒） |
| `period` 下界 | `sched_deadline_period_min_us`（默认 **100 µs**）：99 µs → `EINVAL`，100 µs → `EPERM`（合法） |
| `period` 上界 | `sched_deadline_period_max_us`（默认 **4 s** = 4194304 µs）：4194304 µs → 合法，4194305 µs → `EINVAL` |
| `runtime` 下界 | **1024 ns**，且**与 period 无关**（二分实测：1023 → `EINVAL`，1024 → 合法；period = 100 µs / 1 ms / 10 ms / 4 s 的上边界都是 1024 ns） |
| `period = 0` | 允许（内核回落 `deadline`），但执行器不允许：0 在部署图里是"没声明" |
| `sched_priority != 0` | `EINVAL`（DL 没有优先级） |
| `sched_deadline < period` | 允许（相对截止期），本实现不用 |
| 无 `CAP_SYS_NICE` | `EPERM`。**`RLIMIT_RTPRIO` 对 DL 无效**（那是 FIFO/RR 的后门，`ulimit -r` 是多少都不影响 DL） |
| 带宽准入失败 | `EBUSY`（root 才观测得到；见 §11.4） |

两个 sysctl 都是**宿主可调**的，因此 period 的区间校验放在 Build 期
（`E_EXECUTOR_DEADLINE_PERIOD_RANGE`，读 `/proc/sys/kernel/sched_deadline_period_*`），
不写死在离线 `Validate` 里；`runtime >= 1024 ns` 是内核里的固定粒度（不是 sysctl），
所以进离线静态校验。YAML 层（`yaml.h` 的 `MapExecutors`）按同一判据在解析期就拒绝
`runtime < 1024 ns` / `runtime > period` 并指出行列号；它与 `deploy::Validate`
不重复实现规则、只重复**报错位置**（见 §11.7）。

### 11.3 创建期 vs 运行期：接受妥协，并把代价定量

§2 与 §8 的结论是「fifo/rr 必须在 `pthread_create` 之前写进 `pthread_attr_t`」——
那条原则的**证据**是"非特权进程带 FIFO 属性的 `pthread_create` 会直接 `EPERM`，
默认属性的 create 永远不会"。DL 拿不到这条路径（§11.1）。

**决策**：DL 走运行期，且是线程的**第一件事**：

```
ThreadMain（入口，早于第一次 Step）
  ① pthread_getschedparam           记录"创建期属性到底生效了没有"（DL 恒 false）
  ② sched_setaffinity              绑核。**放在 DL 之前**：DL 的带宽准入按 root
                                   domain 计算，先定亲和性再申请带宽
  ③ sched_setattr(SCHED_DEADLINE)   DL 落地（本文件唯一一处）
  ④ sched_getattr                  回读：policy == SCHED_DEADLINE 且 runtime/period
                                   逐项相符，才算 applied
  ⑤ setpriority(nice)              other 专用（DL 不看 nice，Validate 已拒绝）
  ⑥ 进入固定节拍循环，第一次 Step
```

**代价（写清楚，不粉饰）**：

| 代价 | 影响 | 缓解 |
|---|---|---|
| 线程出生时是**普通 CFS 任务** | 从 `pthread_create` 返回到 ③ 成功之间，它可能被迁移、被别的负载饿着——§8.2 说的"第一拍可能晚 1–10 个周期"对 DL 仍然存在，**且拿不到创建期那条路** | ③ 是线程自己的第一条指令之后立即执行：**没有任何用户代码（更没有任何 `Step()`）能在 DL 落地之前跑**。所以"第一拍是否在 DL 上"仍然可判且可断言（有 `CAP_SYS_NICE` 时第一拍必须是 `SCHED_DEADLINE`；没有时必须是**完整**的 `SCHED_OTHER`） |
| `create_error` 不再是证据 | attr 里不带调度策略，非 root 的 `pthread_create` **不会** `EPERM`，`create_error` 恒 0 | 降级证据改由 `priority_error`（`EPERM`/`EBUSY`/`EINVAL`/`ENOSYS`）与 `deadline_runtime_ns`/`deadline_period_ns` 回读（未生效时恒 0）给出 |
| `priority_at_create` 恒 `false` | 这一位对 DL 没有意义 | 语义改为"创建期是否就已生效"，DL 永不成立；不是 bug，是事实 |
| 一旦落地，无法"降级回带优先级的 RT" | `sched_setattr` 只改策略，不会替你挑一个 `sched_priority` | 需要优先级就该用 fifo/rr；DL 与 fifo 是两种保证（§11.7） |

`Stats` 新增两个字段承载"实测"：

| 字段 | 含义 |
|---|---|
| `deadline_runtime_ns` / `deadline_period_ns` | `sched_getattr` 回读的 DL 参数（纳秒）。0 = 当前不是 DL（没请求 / 被降级）。这是"DL 真的生效了"的直接证据 |
| `priority_error` | DL 失败时的 errno：`EPERM`=没有 `CAP_SYS_NICE`、`EBUSY`=带宽准入失败、`EINVAL`=参数被内核拒、`ENOSYS`=平台没有 `sched_setattr` |

`PrintStats` 的列没有变（`prio` 列仍是 `Y`/`N`/`-`，DL 生效显示 `Y`），既有日志
解析不受影响。

### 11.4 带宽核算的分层：谁算、算到哪一步为止

任务书里的原话是「带宽 `runtime/period` 与会话内其他实体合计不能超 100%」。**这条
说法需要更正**，否则会把正确的部署图判死：

> Linux 的 DL 准入是**每个 root domain 聚合**的，上限是
> `0.95 × root domain 的 CPU 数`（`0.95 = sched_rt_runtime_us / sched_rt_period_us`，
> 默认 950000/1000000；`sched_rt_runtime_us = -1` 时无上限）。root domain 通常是
> 整机（`isolcpus` 不切 root domain）。所以 16 核机器上「两个 DL 线程各 100%」是
> **合法**的（200% < 1520%），"合计超 100% 就 EBUSY"是错的。

因此分三层，判据各归其位：

| 层 | 能知道什么 | 判什么 | 判不了什么 |
|---|---|---|---|
| **层 1：离线静态**（`ScheduleConfigError` / `deploy::Validate` / YAML `MapExecutors`） | 单条配置 | `runtime > 0`、`period > 0`、`runtime <= period`、`runtime >= 1024 ns`（内核固定粒度）；`priority == 0`、`nice == 0`；非 deadline 策略不得声明 `deadline_*` | 带宽和（分母是宿主事实 + 会话外实体） |
| **层 2：Build 期**（`deploy::BuildExecutorPlan`，有 `ExecutorHost`） | 宿主核数、有无 `CAP_SYS_NICE`、两个 period sysctl、**每条绑定的核号** | ① period 是否在宿主 `[min, max]` → `E_EXECUTOR_DEADLINE_PERIOD_RANGE`（内核必然 `EINVAL`，确定性错误）<br>② 同一颗核上 Σ(runtime/period) > 100% → `W_EXECUTOR_DEADLINE_CORE_BW`（**警告**：内核会准入，但单核排不下，保证不成立）<br>③ 无特权 → `W_EXECUTOR_FIFO_UNPRIVILEGED`（含"DL 只认 CAP_SYS_NICE"） | ① 会话外其它进程/线程已占的 DL 带宽<br>② root domain 的真实划分<br>③ `sched_rt_runtime_us` 是否被设成 -1 |
| **层 3：运行期**（`sched_setattr`） | 内核的准入结论 | `EBUSY` 就是权威结论：记 `priority_error=EBUSY`，线程降级为 `SCHED_OTHER` 照常跑 | —— |

**为什么不把"图内 Σ 带宽 > 100%"判成错误**：分母是 `0.95 × CPU 数`，16 核就是
1520%；把它判错会拒掉一张完全合法的图（两个独占核各 100%）。**为什么不把"图内 Σ >
0.95 × 核数"判成错误**：root domain 可能被切分、`sched_rt_runtime_us` 可能是 -1，
而且会话外还有别的 DL 线程；把它判错会在"已经调过 sysctl 的机器"上误拒。这两条都
只在 Build 期给数字与警告，最终结论交给内核（层 3）——这正是本仓库"能离线判的进
`Validate`、要问宿主机的进 Build、真正落地看实测"的既有分层。

**单核 Σ 带宽为什么是警告而不是错误**：`runtime` 是**最坏占用上界**（WCET），不是
需求。两个 `runtime=600 µs / period=1 ms` 的线程在同一颗核上，实际各只跑 200 µs 时
完全能按期完成；把它们判死等于要求作者"按实测平均值声明"——那会让 CBS 的保护失效。
所以只警告："内核会准入，但保证在这颗核上不成立"。

### 11.5 降级语义（与 fifo/rr 完全一致：失败不致命）

| 情形 | 结果 |
|---|---|
| 非 root + `policy: deadline` | `sched_setattr` → `EPERM`；`Start()` **成功**、线程跑满节拍、`priority_applied=false`、`priority_error=1`、回读 `deadline_*=0`、`create_error=0`、`priority_at_create=false` |
| 带宽已被占满（root） | `sched_setattr` → `EBUSY`，同上降级（`priority_error=16`） |
| period 越界 / runtime 越界（手写 `ScheduleConfig`，跳过了 YAML 与 `Validate` 两层静态校验） | `sched_setattr` → `EINVAL`，同上降级（`priority_error=22`），但 `ScheduleConfigError` 本该先拒 |
| 非 Linux / 头文件太旧 | `ENOSYS`（`priority_error=38`） |
| 内核没开 `CONFIG_SCHED_DEADLINE` | 与 `EINVAL` 同类：降级 + 报告，不失败 |

### 11.6 实测证据（非 root 机器，2026-12-16）

远端 x86-64 / 16 核 / glibc 2.39 / 内核 7.0 / uid=1000（`CapEff=0`，`ulimit -r`=0）：

```
[1] pthread_attr_setschedpolicy(SCHED_DEADLINE) = 22 (Invalid argument)
    pthread_setschedparam(SCHED_DEADLINE)        = 22 (Invalid argument)
    ConfigureThreadAttributes(deadline)：栈 256 KiB 照设，inheritsched=INHERIT，policy=SCHED_OTHER
[3] SetCurrentThreadDeadline(200us/1ms) -> 失败 errno=1(Operation not permitted)
    runtime>period / runtime=1023 / period=0 -> EINVAL（与权限无关）
[4] steps=78 create_error=0 priority_at_create=0 priority_applied=0
    priority_error=1 回读=0/0 ns 第一拍policy=0(SCHED_OTHER)
[5] plain_cfs   steps=119 applied=0 error=0  nice_applied=1 DL=0/0
    fifo_rt     steps=121 applied=0 error=1  nice_applied=0 DL=0/0
    deadline_rt steps=118 applied=0 error=1  nice_applied=0 DL=0/0
[6] detector -> policy=deadline priority=0 DL=200000/1000000 core=2
    QueryExecutorHost: core_count=16 privileged=0 DL period=[100000, 4194304000] ns
```

`[3]` 的 `EPERM`（而不是 `EINVAL`）是"三个参数确实到了内核、且被内核接受"的证据：
内核先做参数校验、再查 `CAP_SYS_NICE`，参数不合法会先得到 `EINVAL`（`[3]` 的后三条
就是它的对照）。有 `CAP_SYS_NICE`（root 或 `setcap cap_sys_nice+ep`）时同一个用例走
另一条分支：`priority_applied=1`、回读 `200000/1000000`、第一拍 `policy=SCHED_DEADLINE`；
本机是非 root，这一支打 `[skip]`（判据已写好，见 `tests/sched_deadline_test.cc` §[4]）。

`[5]` 是同一条 `Scheduler` 里 `other`+`fifo`+`deadline` 三种策略共存：三条线程都
跑满节拍，FIFO 与 DL 各自 `EPERM` 降级，互不影响（一个降级不拖累别人）。

### 11.7 这个项目里 `SCHED_DEADLINE` 到底有没有真实用途

**诚实结论：有，但范围很窄；对本仓库当前的示例负载，它的收益接近零。**

| 场景 | 该用 DL 吗 | 理由 |
|---|---|---|
| 1 kHz 控制环、**独占核 + FIFO** | **不该** | 没有竞争者，FIFO 已经保证它跑；换 DL 不会更快，反而多两个风险：`EBUSY` 准入失败、以及"带宽上限"会在 `runtime` 估小时把环推迟到下一个周期 |
| **多个**周期环共用一个核（核数不够、或想省核） | **该用** | 这正是 CBS 的用途：每个环声明 `runtime/period`，内核按比例分配，谁都不会被另一个饿死；FIFO 在同优先级下必然有人饿死，RR 只是把饿死推迟 100 ms |
| 与大量 CFS 负载共核（日志、编解码、Python 脚本） | **该用** | FIFO 会把 CFS 饿死（进而触发 RT throttling 把自己也停掉，`sched_rt_runtime_us` 的 95% 上限）；DL 的带宽是**声明过的合同**，对系统其它部分更友好，也更可预测 |
| 需要"这段代码一个周期最多只能拿 X% CPU"的**合同**（防止自己写飞） | **该用** | DL 的 `runtime` 是硬上限：超了会被推到下个周期。FIFO 没有任何上限 |
| 需要**严格优先级**（安全环 > 感知环） | **不该用** | DL 没有优先级，只有带宽。优先级语义要 fifo/rr |
| 0.1 ms 级、需要极高唤醒确定性 | **不该用** | DL 的准入与 CBS 记账带来额外抖动；IRQ/隔离核仍是主要手段 |

所以本仓库目前的示例（`examples/pipeline.cc`、`examples/robot_app.cc`、`jit_w5`、
`soak_test`）**一个都用不上 DL**：它们要么单环独占、要么就是测 FIFO 的抖动。
DL 的真实用途出现在**部署形态**上——"核不够，多个控制环必须共核，且要保证每个环
都能拿到自己的那一份"。这条形态现在可以用部署图表达（`policy: deadline` +
两个带宽字段），这就是它值得实现的原因；如果部署形态始终是"每环独占一核"，那 DL
就只是"Linux 支持所以我也支持"，本仓库不需要它。

**YAML 已经能表达 DL（2026-12-17 补，原缺口关闭）**。`executors[]` 新增的两个键与
`ExecutorSpec` 的字段逐字同名（`yaml.h` 的 `MapExecutors` 白名单已加上它们）：

```yaml
executors:
  - name: mix
    cores: [4]
    policy: deadline
    deadline_runtime_ns: 200000    # 200 µs；内核下限 1024 ns
    deadline_period_ns: 1000000    # 1 ms；隐式 deadline = period
components:
  - name: detector
    process: perception
    period_ms: 20
    executor: mix
```

判据的位置（与 §11.4 的三层严格对应）：

| 判据 | 层次 | 错误 / 警告 |
|---|---|---|
| `policy: deadline` 缺键、写 0、与其它 policy 矛盾 | YAML 层（`MapExecutors`，带行列号）+ `deploy::Validate` | `ParseError` / `E_EXECUTOR_DEADLINE`、`E_EXECUTOR_DEADLINE_CONFLICT` |
| `runtime < 1024 ns`、`runtime > period` | 同上（内核固定规则，与宿主无关） | 同上 |
| `period` 超出宿主 `[min, max]`（默认 100 µs .. 4 s） | Build 期（`BuildExecutorPlan` 读 sysctl） | `E_EXECUTOR_DEADLINE_PERIOD_RANGE` |
| 单核带宽和 > 100% | Build 期 | `W_EXECUTOR_DEADLINE_CORE_BW`（警告） |
| `EPERM` / `EBUSY` | 运行期 `sched_setattr` | 降级 + `priority_error`（§11.5） |

单位选**纳秒**而不是微秒，理由与 `ExecutorSpec` 的字段注释一致：内核 runtime 下限是
1024 ns，µs 无法整除表达 1.024 µs；而 `executor_plan.h` 映射出的
`ScheduleConfig::deadline_*_ns` 也是纳秒，零换算才能逐位对齐。YAML 的键名沿用字段名
（本块所有键都是同名字段：`stack_kb` / `priority` / `nice`），不引入"全局默认单位"
这种隐含约定。

**为什么 period 的默认区间不写成 YAML 层的硬错误**：`100 µs .. 4 s` 只是
`sched_deadline_period_{min,max}_us` 的默认值，root 可以改；写死在离线层会把"确实调过
内核参数的机器"误拒——与 §11.4「能离线判的进静态层、要问宿主机的进 Build 期」是同一条
分层。错误消息仍然把这个默认边界写出来（`runtime ≥ 1024 ns 且 runtime ≤ period；
period 默认 ∈ [100 µs, 4 s]`），写配置的人不用翻文档就知道该填什么。

具体用例（缺参数 / 冲突 / `runtime=1023` / `runtime > period` / 类型错 / 不写键时既有行为
不变）在 `tests/yaml_test.cc` 的 `TestExecutorDeadlineBandwidth`，逐条断言行号与错误
文本。手写 `deploy::ExecutorSpec` / `keel::ScheduleConfig` 的入口不变
（`tests/sched_deadline_test.cc` 仍然覆盖它），两条入口现在都通。

---

## 12. 复现

```bash
# 本地
bash scripts/build_linux.sh --build --target sched_attr_test --target scheduler_test \
                            --target deploy_cores_test --target rt_test
ctest --test-dir build/linux -R 'sched_attr|scheduler|deploy_cores|rt_test' -V

# 远端测试机（Windows 工作站）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-rr -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-rr `
  -Command "builtin cd /tmp/keel-rr && bash scripts/build_linux.sh --jobs 12"
```

有 `CAP_SYS_NICE` 的机器（root 或 `setcap cap_sys_nice+ep build/linux/sched_attr_test`）
会额外覆盖 `[3]`/`[4]` 的 `priority_at_create` 分支——也就是"第一拍就真的在
`SCHED_FIFO`/`SCHED_RR` 上"的端到端证明。
