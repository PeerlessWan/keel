# pipeline_ipc —— 双进程管线示例

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证（x86-64 实机，g++ 13.3.0，`produced=consumed=2000 lost=0`，子进程退出码 0）。最后同步：2026-12-15。

> `CMakeLists.txt` 尚未注册该目标：本示例按下面的命令单独编译，不进入 `ctest`
> （避免改变已注册测试的数量，当前 50 个）。跨进程能力另有 `tests/shm_ring_test.cc`、
> `tests/shm_rtt_test.cc`、`tests/borrow_shm_test.cc` 覆盖；单进程三级管线见
> `examples/pipeline.cc`。

同一个可执行文件跑两个进程：父进程跑 L1 + L3，子进程跑 L2，中间两条通道都是共享内存段。
两个进程之间**只共享名字和布局参数**，没有 socket、没有 RPC、没有序列化。

```
父进程  (pipeline_ipc)                      子进程  (pipeline_ipc --child)
┌──────────────────────────────┐            ┌──────────────────────────────┐
│ L1.producer                  │            │                              │
│   │ Publish              ch1 │            │                              │
│   └───────── kQueue ─────────┼───────────▶│ L2.relay                     │
│                              │            │   Read(ch1) → value * 2      │
│                              │            │   Publish(ch2)               │
│   ┌───────── kQueue ─────────│◀───────────┼───┘                          │
│   │ Read                 ch2 │            │                              │
│ L3.consumer                  │            │                              │
└──────────────────────────────┘            └──────────────────────────────┘
        ch1 / ch2 / status 都是命名共享内存段（`keel.ch.*` / `keel.*`）
```

## 怎么跑

```bash
# 仓库根目录。CMake 不包含本示例，直接编译（本示例 + POSIX 平台层）
mkdir -p build/ipc
g++ -std=c++17 -Wall -Wextra -Werror -O2 -Iinclude examples/pipeline_ipc.cc \
    src/pal/shm_posix.cc src/pal/notify_posix.cc \
    src/pal/clock_posix.cc src/pal/rt_posix.cc -pthread -o build/ipc/pipeline_ipc
./build/ipc/pipeline_ipc          # 父进程（fork + execl 拉起子进程）
./build/ipc/pipeline_ipc --child  # 子进程（一般由父进程启动）
```

- 退出码 `0`：三级自检全过（`lost=0`、序号连续、载荷逐字节一致、子进程退出码 0、共享内存段已回收）。
- 退出码 `1`：失败。输出里会写清是哪一项——建段失败、握手超时、自检不过、子进程退出码非 0。
- 退出码 `2`：`--child` 单跑（等 5 s 也没等到父进程建段）。

窗口里会交错出现两份报告（子进程先收工先打印），最后一行是父进程的 `RESULT:`。

### 让它失败一次（证明不是永远打印 OK 的空壳）

`KEEL_IPC_SELFTEST_DROP=N` 让 L2 每 N 帧丢 1 帧（默认 0 = 关闭，正常构建里是死代码）。
把上面的编译命令再加 `-DKEEL_IPC_SELFTEST_DROP=97`，实测输出（2000 帧丢 21 帧，只摘相关行）：

```
L2 relay    : received=2000 forwarded=1979 steps=2011 retries=0 last_in_seq=1999
              gaps=0 seq_mismatch=0 payload_mismatch=0 value_mismatch=0 read_errors=0 dropped=21 stop_seen=1
RESULT: FAILED (see counters above)          ← 子进程自检失败，退出码 1
L3 consumer : received=1979 steps=2000 last_seq=1999
              gaps=21 seq_mismatch=1979 ...
produced=2000 consumed=1979 lost=21 last_seq=1999
child exit code: 1  stop frame sent: yes
RESULT: FAILED (see counters above)          ← 父进程退出码 1
```

三级各自独立抓到了问题：L2 自己知道 `forwarded != received`，L3 看到 `lost=21` 和 `gaps=21`，
父进程又从子进程的退出码和共享控制块里对上了一遍。

### 让子进程中途死掉

跑起来 0.8 s 后杀掉子进程（`kill -9 <child pid>`，pid 在父进程输出的 `child : pid=` 那行），
父进程会自己发现：

```
--- executor stats (parent, 1801.3 ms wall clock) ---
L1.producer             868          1      1077.97    935211.21     ← 一步等了 935 ms 才发现对端没了
L1 producer : produced=867 published_steps=868 retries=14636424 stalled=0 lost_peer=1 subscribers=0
L2 relay    : (child pid 357928, exit 137) steps=803 received=802 forwarded=802
child exit code: 137  stop frame sent: yes
produced=867 consumed=802 lost=65 last_seq=801
segments released: ch1=yes ch2=NO status=yes
RESULT: FAILED (see counters above)          ← 父进程退出码 1，没有挂死、没有留孤儿
```

`exit 137` = `128 + SIGKILL`。注意 `ch2=NO`：ch2 的段是**子进程**建的，`SIGKILL` 让它来不及
`shm_unlink`，于是 `/dev/shm` 里留下 `keel.ch.keel.example.pipeline_ipc.doubled`。下一次运行
会因为它已存在而建段失败——手工清掉即可：

```bash
rm -f /dev/shm/keel.ch.keel.example.pipeline_ipc.* /dev/shm/keel.example.pipeline_ipc.*
```

这正是下面第 5 条"没有生命周期归属"的具体后果。

## 看到什么（一次正常运行的完整输出）

```
keel 3-stage pipeline across two processes: 64 B frames, 1000 Hz, 2 s
  [parent] L1.producer + L3.consumer
  [child ] L2.relay (same exe, spawned with --child)
  channel 1: keel.example.pipeline_ipc.raw (queue, depth 64)  created by parent
  channel 2: keel.example.pipeline_ipc.doubled (queue, depth 64)  created by child
  status   : keel.example.pipeline_ipc.status (256 B control block, created by parent)
  child    : pid=8476
[child 8476] L2.relay: 64 B frames, 1000 Hz, waits for the parent's stop frame
[child 8476] attached: ch1 subscribed, ch2 created, ready
  handshake: child attached to ch1 and ready in 12.27 ms

--- executor stats (child 8476, 2009.0 ms wall clock) ---
component             steps   overruns      mean_us       max_us
L2.relay               2010          0         0.87        21.00

--- per stage (child) ---
L2 relay    : received=2000 forwarded=2000 steps=2010 retries=0 last_in_seq=1999
              gaps=0 seq_mismatch=0 payload_mismatch=0 value_mismatch=0 read_errors=0 dropped=0 stop_seen=1

RESULT: OK (child: every frame read was forwarded, no gap)

--- executor stats (parent, 2000.0 ms wall clock) ---
component             steps   overruns      mean_us       max_us
L1.producer            2000          0         0.60        25.60
L3.consumer            2000          0         0.32        27.20

--- per stage ---
L1 producer : produced=2000 published_steps=2000 retries=0 stalled=0 lost_peer=0 subscribers=0 (0 = child already gone)
L2 relay    : (child pid 8476, exit 0) steps=2010 received=2000 forwarded=2000 retries=0
              gaps=0 errors=0 dropped=0 stop_seen=1
L3 consumer : received=2000 steps=2000 last_seq=1999
              gaps=0 seq_mismatch=0 payload_mismatch=0 value_mismatch=0 read_errors=0

--- end to end ---
produced=2000 consumed=2000 lost=0 last_seq=1999
child exit code: 0  stop frame sent: yes
effective rate: 1000.0 frames/s over 2.000 s

--- cleanup ---
segments released: ch1=yes ch2=yes status=yes

RESULT: OK (lossless across two processes, contiguous, payload verified)
```

连续跑 3 次，每次都是 `produced=consumed=2000 lost=0`、`child exit code: 0`、三段 `released`、
父进程退出码 0。端到端 2000 帧、零丢失、零乱序。

## 这演示了什么

1. **数据面真的跨进程**：`std::memcpy` 进 mmap 出来的槽位，另一个进程直接读出来。
   没有任何中间人、没有拷贝到内核、没有格式化/解析。
2. **靠"名字 + 布局"对接**：`Publisher::Create` / `Subscriber::Open` 只吃通道名和
   `payload_bytes/depth/max_subscribers`，`Subscriber::Open` 还会拿段头里的真实布局比对，
   错配直接拒绝——所以两个进程可以各自独立启动，只要参数一致。
3. **背压下的零丢失**：两条通道都是 `Delivery::kQueue`（不覆盖未消费的槽），
   环满时生产者重试而不是丢帧，端到端 2000/2000。
4. **两进程的完整生命周期**：握手（建段 → 拉进程 → 重试 Open → 等订阅挂上）、
   并行跑 2 s、停止帧收工、`waitpid` 取退出码、析构后共享内存段被回收（探针验证）。

## 父子进程怎么握手、怎么同步

| 顺序 | 父进程 | 子进程 |
| --- | --- | --- |
| ① | `Publisher::Create(ch1)`：ch1 由父进程建 | — |
| ② | `ShmSegment::Create(status)` + 写 `magic`（最后写，当"已就绪"标志） | — |
| ③ | `fork` + `execl("<self>" --child)` | 进程启动（exec 丢弃继承的映射） |
| ④ | 重试 `Subscriber::Open(ch2)`（段还不存在，失败就 1 ms 后再试） | 重试 `Subscriber::Open(ch1)`；`Open(status)`；`Publisher::Create(ch2)`：**ch2 由子进程建** |
| ⑤ | 等 `pub->subscribers() >= 1` **且** `status.ready == 1` | `status.ready = 1`（在进入执行器之前） |
| ⑥ | `Executor::Run(1000 Hz, 2 s)`：L1 每拍发 1 帧，L3 每拍抽干 ch2 | `Executor::Run(1000 Hz, 30 s 上限)`：每拍抽干 ch1 并转发 |
| ⑦ | 发停止帧（`seq == ~0ull`），然后一边排空 ch2 一边等子进程退出 | 读到停止帧 → 不转发、`Step()` 返回 false → 执行器停 |
| ⑧ | `waitpid(WNOHANG)` 轮询取退出码；析构所有 Publisher/Subscriber → 段被回收 | 写 `status.exit_code`，正常返回 |

几个必须这么做的点：

- **④ 的重试不是礼貌，是必须**：`ShmSegment::Open` 在段没建好时直接失败，谁先启动不确定。
- **⑤ 必须在发布第一帧之前完成**：`AttachReader` 会把读游标直接对齐到 `latest_seq`，
  晚挂上就是"从中间开始读"，`kQueue` 也补不回来。这就是等 `subscribers() >= 1` 的原因。
- **⑦ 的停止帧是唯一的数据面控制信号**：子进程不共享父进程的任何变量，
  只能从通道里读到"该停了"。
- **⑦ 之后父进程要一边排空 ch2 一边等**：如果不管 ch2，子进程可能正卡在满环的
  `Publish` 重试里，永远读不到停止帧（互相等 = 死锁）。

## 几个工程取舍（代码里都有注释）

- **ch1 父建、ch2 子建**：`pal::ShmSegment` 的约定是"Create 的一方负责销毁"，
  而 `Publisher` 只有 `Create`、没有 `Open`。所以每条通道的**发布者**就是它的创建者。
  父进程因此要反过来等子进程把 ch2 建出来。
- **1 s 租约**（`lease_timeout_ns`）：默认 200 ms 在跨进程场景偏紧——读者可能被抢走
  CPU 上百毫秒，一被误判为死读者就会丢帧。1 s 足够宽，代价是死读者回收慢一点。
- **背压时的"顺手排空下游"**：L1 遇到 `kFull` 会先调用 L3 的 `Drain()` 再重试。
  两条队列 + 两个进程时，`ch1 满等 L2` / `ch2 满等 L3` / `L3 等 L1 这一拍` 是可能互锁的，
  让生产侧顺手把下游抽干就能打破环。超过 2 s 仍拿不到槽位就报 `stalled` 而不是挂死。
- **控制块（status 段）**：不是数据面，只用来让父进程看到 L2 的计数和自检结果，
  以及双方互判存活（各自的推进计数）。都是 `std::atomic<uint64_t>`，无锁、无指针。
- **没用 `pal::Notifier`**：按 1 kHz 固定节拍自旋的消费者不需要被唤醒，
  命名信号量的开销（一次内核往返）反而更贵。等有"睡着的消费者"时才值得接。
- **停止帧而不是共享停止标志**：停止帧顺带保证"停止之前的所有帧都已经被处理"，
  共享标志还要另外同步"发完没有"。

## 跨进程部署还缺什么

按"真部署会踩到"的顺序排：

1. **`Publisher` 没有 `Open`/`Attach`**。现在只有 `Create`（段必须自己建）。
   想"父进程建好所有段、子进程只挂上去"，或者想在同一进程里挂两次同一个通道，都做不到。
   示例里 ch2 由子进程建，就是被这个缺口逼出来的。
2. **崩溃检测是"猜"的不是"知"的**。现在的三条线索都是间接的：
   - `pub->subscribers()` 掉到 0——但要等租约超时 + 写者每 4096 次发布扫一次死读者；
   - 生产者卡在 `kFull` 超过 2 s（`stalled`）——这只能说明"没进展"；
   - `waitpid` + 退出码——只有子进程**真的退出**才拿得到（`SIGKILL` 时是 `128+信号`）。
   缺的是：进程死亡的即时通知（`pidfd_open` / `PR_SET_PDEATHSIG` / cgroup v2 `cgroup.events`）
   让父进程在子进程一死就收到事件，缺一个"读者死亡"的显式事件，也缺 `keel` 自己的
   heartbeat/lease 回调。更根本的是**没法区分"慢"和"死"**——租约超时是唯一判据。
3. **没有 ack，停止协议是单向的**。父进程发停止帧后只能靠等退出码确认；
   如果子进程在读停止帧之前崩了，父进程只能等到 5 s 超时再**强制终止**（`SIGKILL`）。
   需要"关机握手"：子进程把最终计数 + `stop_ack` 写回控制块，父进程等到 ack 再收段。
4. **没有载荷层的版本/ABI 协商**。段头里有 `version`，`Subscriber::Open` 也比对
   `slot_count/slot_size/max_readers`，但那只保证"环的结构对得上"：两端若是不同版本的可执行文件，
   `Frame` 布局、`Delivery` 语义、停止帧编码（`seq == ~0ull`）都可能不一样，而 `version` 现在是恒定的 1。
   应该把它升级成"布局指纹"（载荷结构体大小 + 字段偏移哈希 + 控制块版本）并做双向校验。
5. **没有生命周期归属**。谁负责 `Unlink`、段要不要活过创建者，现在靠约定。POSIX 的命名对象
   有内核持久性：段名必须靠 `shm_unlink` 删除，进程被 `SIGKILL` 就永久留在 `/dev/shm`
   （本示例杀子进程时会把 ch2 留在那里，见上文；根因见 [22 §3](../docs/22-posix-portability.md)）。
6. **没有时间基准**。两个进程的 `steady_clock` 基准不同（`keel::Clock` 还是进程内相对时间），
   所以控制块里只敢放"计数器"不敢放"时间戳"。要做延迟统计（每帧的端到端时延）需要一个
   全系统一致的时钟——Linux 上就是 `CLOCK_MONOTONIC`（同机全系统一致，`clock_gettime` 走 vDSO）。
7. **没有权限/安全模型**。段按创建者的 umask 给权限（Linux 上是 `/dev/shm/keel.*`，默认 0600）：
   同一用户下的进程都能直接读写通道。真部署要么收紧权限/命名空间，要么至少别把不可信数据
   当成已校验（现在的 seqlock 只防撕裂，不防恶意写）。
8. **没有多订阅者之外的拓扑**。SPMC 只有单写者广播；多写者、请求/响应、以及
   "L2 起三个实例分摊"这类拓扑都没有 API，得自己在通道命名上做文章。

## 已知限制

- **不进入 `ctest`**：拉子进程用的是 `fork` + `execl`，`exec` 会丢弃继承来的段映射，
  所以子进程仍然"只靠名字对接"；但如果只 `fork` 不 `exec`（或 `exec` 失败走了 `_exit(127)`），
  子进程会带着父进程已映射的段跑，那就不是同名对接了。测试用例依赖"进程镜像干净"这一前提，
  所以本示例只在文档里手工运行，不注册成 ctest 目标。
- 帧结构、`1000 Hz`、`2 s`、通道名都写死在示例里；`kDepth = 64`（≈64 ms 缓冲）是
  按"跨进程抖动比进程内大一个量级"选的。
- 两个进程各占一个核自旋（固定节拍执行器的设计如此），CPU 占用不是零。
- 同一台机器、同一会话内通信；跨机器要靠网络，那是另一个中间件。
