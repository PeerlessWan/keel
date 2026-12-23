# 发布侧零拷贝（Loan）

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。
> 说明：x86-64 实机（GCC 13.3）；aarch64 未单独跑。

## 为什么需要它

`Publisher::Publish(data, len)` 把调用方的缓冲 **memcpy 进环里的槽位**。对 64 B 的小消息这无所谓；对 1 MB 的点云，每帧就多一次整块拷贝。

`Loan` 把"写"拆成三段，让应用**直接往共享内存里写**：

```cpp
auto loan = pub.LoanSlot(len);      // 借一个槽位，拿到可写指针
if (!loan) return;                  // 环满 / 太大 / 已有一笔未完成
std::memcpy(loan->data, my_data, len);   // 或者就地生成数据，完全跳过中间缓冲
pub.Commit(*loan);                  // 提交：seq 前进，读者可见
```

不 Commit 也行——`Loan` 析构会自动 Discard，槽位归还、seq **不**前进。

## API

```cpp
class Publisher {
    class Loan {
    public:
        std::byte* data;      // 可写载荷指针，直接指向共享内存
        size_t capacity;      // 可写字节数（通常等于 payload_bytes）
        uint64_t seq() const; // Commit 之后才有意义
        bool valid() const;   // 还能提交吗（未被 Discard / 未被抢走）
        bool owner_alive() const;  // Publisher 还在吗
    };
    std::optional<Loan> LoanSlot(size_t size);
    dp::LoanStatus LoanSlotEx(size_t size, Loan* out);  // 带具体原因
    bool Commit(Loan&);
    dp::LoanStatus CommitEx(Loan&);
    void Discard(Loan&);
};
```

`dp::LoanStatus`：`kOk` / `kBusy` / `kPayloadTooLarge` / `kFull` / `kNotInitialized` / `kStale` / `kOwnerGone` / `kInvalidArgument`。

## 语义决策

| 问题 | 决策 | 理由 |
|---|---|---|
| 未提交的槽位读者能看到吗 | **看不到**，seq 不前进 | seqlock 的写标记在 Commit 时才落定；读者要么看到旧帧，要么看到完整新帧 |
| 能同时开两笔 Loan 吗 | **不能**，第二笔返回 `kBusy` | 单写者环只有一个写游标；允许两笔会让 Commit 顺序与 seq 顺序脱钩 |
| Loan 泄漏（既不提交也不丢弃） | 析构时自动 Discard，计入 `discarded` | 异常路径安全，不需要 try/catch |
| Publisher 先死、Loan 后死 | 不碰已释放的 Ring，只计 `leaked` | 共享的 `LoanGuard` 里的 `alive` 标记 |
| 重复 Commit | `kStale` | 通过 `generation_` 的 CAS 保证只能提交一次 |
| 短于槽位的提交 | 只把 `[len, slot)` 清成 0 | `BeginLoan` 不再整槽清零。`Commit(loan)` 在通道上带的是 `LoanSlot` 的长度；长度等于槽长时不再 `memset`。长度不写入段 |

## 实测：盈亏平衡点在 1 KB 到 64 KB 之间

x86-64 / GCC 13.3 / Release，每档 2 万次（64 KB 以上 2 千次）：

| 载荷 | `Publish` | `LoanSlot+Commit` | 比值 |
|---|---|---|---|
| 64 B | 4.0 ns | 63.1 ns | **0.06×**（Loan 慢 16 倍） |
| 1 KB | 10.7 ns | 63.4 ns | **0.17×**（Loan 慢 6 倍） |
| 64 KB | 1341 ns | 51.8 ns | **25.9×** |
| 1 MB | 40410 ns | 54.7 ns | **738×** |

**这不是缺陷，是必须说清楚的事实**：`Loan` 的固定开销约 60 ns（Begin/Commit 的簿记、CAS、seqlock 标记），而 `Publish` 的 memcpy 在 1 KB 以内只要几纳秒。**小消息用 `Publish`，大消息才用 `Loan`。**

注意上表的 `Loan` 一列**只写了 8 字节**代表"应用自己填数据"，没有把应用真正生成数据的时间算进去——所以 738× 是"省掉整块拷贝"这个上限，不是端到端加速比。真实收益取决于应用本来要不要先在某块缓冲里把数据拼出来：如果本来就要拼，`Loan` 让你省掉那一次拷贝；如果数据是现成的，`Publish` 的 memcpy 可能就是最便宜的路径。

## 测试覆盖（`tests/loan_test.cc`，1043 项断言）

| 用例 | 钉住什么 |
|---|---|
| [1] 基本回路 | Loan → 写 → Commit → 读者读到完整数据，seq 只在 Commit 后前进 |
| [2] Discard | 读者读不到这一帧，seq 不前进，之后能正常发下一帧 |
| [3] 嵌套 | 第二笔 `kBusy`，第一笔仍可提交 |
| [4] 超长 | `kPayloadTooLarge`，不越界 |
| [5] 泄漏记账 | 析构自动 Discard，计 `discarded` 而非 `leaked`，槽位可复用 |
| [6] 所有者先死 | 不碰已释放的 Ring，只计 `leaked`，不崩溃 |
| [7] 并发读者 | 20 万帧 Loan 写入期间读者并发读，**bad=0**（零撕裂） |
| [8] 收益 | 盈亏平衡点实测 |
| [9] kLatest | 覆盖语义下 Loan 同样成立 |

[7] 是关键：写者在 Loan 拿到指针后**先写前半再写后半**，中间天然存在"写了一半"的窗口。读者的 `Read` 要么返回旧帧，要么返回完整新帧，绝不能返回拼起来的数据。实测 198100 次读、`bad=0`。

## 已知限制

1. **单写者**：`kBusy` 是硬约束，不支持同一发布者并发借多个槽位。
2. **没有长度前缀**：无 header 时 `Loan` 借出的是整个槽位（`capacity == payload_bytes`），实际写了多少字节不记录。打开 header 后 `Commit` 把 `LoanSlot` 的长度写入 `payload_len`。带 header 的认证通道可以 Loan，Commit 时对「头 + 实际载荷」封标签；无 header 的认证通道仍拒绝 Loan。
3. **不校验内容**：`Commit` 不检查你写了多少、写没写——写越界是 UB。`capacity` 是唯一的护栏。
4. **跨进程未测**：本文件的 [6][7] 是单进程；跨进程 Loan 的正确性依赖与 `Publish` 相同的 seqlock，但没有独立的跨进程用例。
5. **崩溃语义**：进程在持有 Loan 时被 `SIGKILL`，槽位会停在"写标记已置位"的半状态。当前 Ring 没有对此做超时回收（`Publish` 路径同样没有）。这是一个真实的缺口。

## 跨进程实测（Linux x86-64 / GCC 13.3，2026-12-15）

> 本节补的是上面「已知限制」第 4、5 条的缺口。旧文保留原样，作为缺口存在时的记录。

### 测试方法

`tests/loan_xproc_test.cc`（CMake target `loan_xproc_test`）用两个真实进程跑，不靠 fork 继承映射：

- 父进程先建一个控制段（普通 `/dev/shm` 段，只放握手原子量与诊断计数），再 `fork`；
- 子进程 `execl("/proc/self/exe", "/proc/self/exe", "--child", <mode>, <channel>, <ctl>, nullptr)`；
- 父子进程都只凭**名字**打开通道段和控制段。`execl` 丢掉 fork 继承的全部映射，所以"父进程映射地址碰巧还能用"的假通过不可能发生；
- 通道名是 `keel.ch.loanx.<pid>.<case>`，控制段名是 `keel.loanxctl.<pid>.<case>`。每个用例结束检查自己的两个段名都已消失；测试最后扫描 `/dev/shm`，只对本进程的名字判失败（并行跑 ctest 时不会误伤别的测试）；
- 失败时打印用例名、文件行、帧号/序号/状态；`[2]` 的帧级失败还会打印第一个不一致的 64 位字。

### 五个用例与实测结果

| 用例 | 实测 |
|---|---|
| [1] 基本回路：子进程 `LoanSlot` → 写 → `Commit`；父进程 `Borrow` 1000 帧 | **1000/1000 帧，零丢失、零撕裂**：`frames=1000 empty_polls=386 torn=0 child_exit=0` |
| [2] 半写窗口：先写前半 → `sleep` 100 µs → 写后半；父进程并发读 10 万次 | **100000 次读，bad=0**：`ReadLatest: ok=22 torn=0 empty=99978 bad=0`；另有故意落后 `depth` 帧的 `ReadNext` 读者：`reads=10000 bad=0`，`ok/torn` 随调度变化（三次实测分别是 `0/10000`、`5070/4930`、`9738/258`） |
| [3] 子进程持 Loan 时被 `SIGKILL` | 槽位停在 `latest_seq=1`、`slot=1`、`mark=0x3`（写入中）；幸存读者 `Borrow → kEmpty`；严格 `Create` 失败，默认 `Create` **接管成功**并继续发布 seq=1，读者读到完整帧 |
| [4] 子进程正常退出但没 `Commit` | `Loan` 析构自动 `Discard`：丢弃窗口内父进程 100 次 `Borrow` 全是 `kEmpty`，随后同一个 seq=1 被重新借出并提交，父进程读到完整帧，`child_exit=0` |
| [5] 两个写进程抢同一个环 | **恰好一个成功**：`winner=parent (parent=1 child=0)`；输的一方拿到 `nullopt`，没有第二个写者 |

合计 **62/62 项断言，0 失败**，运行约 1.6 s。

`[2]` 需要解释一下：`ReadLatest` 读的是 `latest - 1`，而正在 loan 的 seq **还没有推进 `latest_seq`**，所以它在 10 万次里大多返回 `kEmpty`——这是"未提交的帧对读者不可见"的直接证据，不是测试没命中。为了真正读"可能正被覆盖的那个槽位"，测试又开了一个故意落后 `depth` 帧的 `ReadNext` 读者（`cursor == latest - K`）：它读的正是写者当前写的槽位，返回 `kTorn`（撞上"写入中"或标记已换代）或完整旧帧，**没有一次返回拼起来的数据**。

### SIGKILL：父进程看到什么，以及一个真正的永久卡死

修复前先用一个独立探针复现（发布者是段创建者，持 Loan 时被 `SIGKILL`）：

```text
[parent] base frame seq=0 len=256
[parent] child (pid=412013) entered half-write window, sending SIGKILL
[parent] child reaped: wait status=0x9 (SIGKILL -> 9)
[parent] after SIGKILL: latest_seq=1  slot_idx=1  mark=0x3 (WRITING(odd))
[parent] surviving subscriber Borrow -> kEmpty
[parent] Publisher::Create on the stale name -> nullopt (permanently stuck)
[parent] ShmSegment::Create (O_EXCL) on the stale name -> nullopt, errno=17 (File exists)
```

父进程观察到三件事：

1. `latest_seq` 停在 1（基线帧 seq=0 已提交，loan 的 seq=1 没有提交）；
2. 槽位 `latest & (K-1)` 的 seqlock 标记停在 `(seq << 1) | 1`，即"写入中"；
3. 段名还在 `/dev/shm` 里（`SIGKILL` 不会跑 `ShmSegment::~ShmSegment`，所以 `shm_unlink` 没执行）。

**槽位的"写入中"标记本身不是永久 bug。** 读者只读 `seq < latest_seq`，不会去读这个 seq；下一笔写者在**同一个 seq** 上 `BeginLoan`/`Publish` 时会先写一次同样的"写入中"标记、再写载荷、最后落稳定标记，把它原地覆盖。正常 `Discard` 留下的奇数标记也是同一个道理，`[4]` 已经实测了"Discard 后重新借同一个 seq 并提交"。

**真正永久卡死的是段名。** 被 `SIGKILL` 的进程恰好是段的创建者（通道只有一个合法发布者），它没机会 `shm_unlink`；`Publisher` 没有 `Open`，`Publisher::Create` 的 `O_EXCL` 会永远 `EEXIST`。触发条件：

- 发布者进程是段的创建者；
- 它在持有一笔未完成 loan（或 `Publish` 写到一半）时被 `SIGKILL`/`_exit`，析构没有运行；
- 同一通道名需要原地重启一个发布者，而已有订阅者不能/不想重新 `Open`。

手动 `rm /dev/shm/keel.ch.<name>` **不算恢复**：新 `Create` 会建一个全新的段，而老订阅者仍映射在旧段上，永远看不到新帧。必须有一种"接管旧段、保留 `latest_seq` 与读者槽位"的机制。

### 修复：写者身份 + 死亡检测 + CAS 接管

改动很小，全部在控制面（`Create` / 段头初始化），数据面 `BeginLoan` / `CommitLoan` / `Read*` 没有新增原子操作：

| 文件 | 改动 |
|---|---|
| `include/keel/dp/ring.h` | 段头原来的 `reserved` 字段改为 `writer_pid`（布局大小与 `kVersion` 不变）；`SegmentInfo` 带 `writer_pid`；新增 `Ring::writer_pid()` / `ClaimWriter(expected, desired)`；共享内存构造多一个 `writer_pid` 参数 |
| `include/keel/dp/ring_impl.h` | `InitMemory` 在写 `magic` **之前**写 `writer_pid`：别的进程一旦看到有效 `magic`，就一定能读到写者身份 |
| `include/keel/pal/process.h` / `src/pal/process_posix.cc` | `ProcessAlive(pid)`：`kill(pid, 0)` + `/proc/<pid>/stat`；**僵尸（Z）算死**。读不到 `/proc` 或 `EPERM` 时保守算活 |
| `include/keel/pal/shm.h` | `ShmSegment::Adopt()`：接管一个已 `Open` 的段，析构时由接管者 `shm_unlink` |
| `include/keel/channel.h` | `RecoveryPolicy::{kFailIfExists, kReclaimDeadWriter}`；`Create` 默认 `kReclaimDeadWriter`；`reclaimed()` 诊断 |

`Create` 的接管流程：

1. 先走原来的 `shm_open(O_CREAT|O_EXCL)`；名字不存在就正常新建；
2. 名字已存在且策略允许时，`Open` + `Inspect`，校验 `depth` / `payload_bytes` / `max_subscribers` 与段头一致；
3. 段头 `writer_pid == 0`（旧段）或 `ProcessAlive(writer_pid)` 为真 → **拒绝**；
4. 构造 `init=false` 的 `Ring`，用 `ClaimWriter(old_pid, getpid())` 做一次 CAS：两个监管者同时接管时只有一个成功；
5. `Adopt()` 接管段名，`latest_seq`、读者槽位、`readers_epoch` **全部保留**，不重置环；
6. 接管者的第一笔 `Publish`/`BeginLoan` 落在 `latest_seq` 上，正好覆盖死写者留下的"写入中"槽位。

写者还活着时行为不变：仍然是 `O_EXCL` 失败，`[5]` 的"两个写进程只有一个成功"没有放松。需要旧语义的调用方可以显式用：

```cpp
auto strict = keel::Publisher::Create(opts, keel::RecoveryPolicy::kFailIfExists);
auto pub    = keel::Publisher::Create(opts);  // 默认：写者已死则接管
if (pub && pub->reclaimed()) { /* 这是一次崩溃恢复，按需记录/告警 */ }
```

`[3]` 还专门覆盖了监管者的自然顺序：`kill` 之后**先不 `waitpid`**，让子进程停在僵尸态，然后立刻 `Publisher::Create`。如果只检查 `kill(pid, 0)`，僵尸会让恢复永远失败；`/proc/<pid>/stat` 的 `Z` 判定把这条路走通了。之后才 `waitpid` 收尸。

### 仍未覆盖的边界

1. **PID 复用**：旧写者死后 pid 被无关进程复用，`ProcessAlive` 会算活，接管被拒绝。这是**安全**的失败方向（宁可拒绝，不能抢活写者），但需要人工清理。
2. **PID 命名空间 / 跨容器共享 `/dev/shm`**：`kill`/`/proc` 的 pid 视角不一致，判定不可靠；恢复逻辑假设父子在同一个 PID 命名空间。
3. **`Create` 内部、`magic` 落段之前崩溃**：`magic` 无效，`Inspect` 不认，自动接管无法证明布局，仍然会留下无法识别的段；需要人工清理。这是很小的窗口，但确实存在。
4. **正常析构仍会 unlink**：发布者正常销毁后段名消失，晚加入的订阅者必须重新 `Open`（这是 `Create` 方负责销毁的既有生命周期约定，不是崩溃恢复能改变的）。
5. **`delivery` / `lease_timeout_ns` 不在段头布局里**：接管使用新 `opts` 的值，和跨进程订阅者使用错配参数一样，属于调用方责任。
6. **活进程内线程带 Loan 退出**：`loan_open_` 是 `Ring` 的进程内状态，线程 `pthread_exit` 不会清它，之后同一 `Publisher` 的 `LoanSlot` 会一直 `kBusy`。本修复只处理**进程级**死亡（`SIGKILL` / `_exit`），不改变单写者 API 对进程内线程的假设。
7. **旧版本段**：`writer_pid == 0` 一律拒绝接管（旧二进制把该字段当 `reserved`），不会误抢。

`docs/12-datapath-spec.md` §6 的"崩溃恢复：未实现"一条尚未同步；本次按任务要求只改本文件。

### 崩溃回收该由库负责还是由应用负责？

**机制必须由库负责，策略应该由应用负责。**

- **库负责机制**的理由：只有库知道段头布局、`latest_seq`、seqlock 标记和读者槽位；"接管"必须是一个原子的 CAS，并且必须保留读者状态。把这件事丢给应用，等于让每个应用自己解析私有段头、自己 `rm /dev/shm`——前者会随布局演进而碎，后者会造出两个写者，或者让老订阅者永久留在被 unlink 的旧段上。
- **应用负责策略**的理由：要不要接管是语义决定，不是内存安全问题。PID 复用、PID 命名空间、写者"活着但挂起/分区"、重启后是否接受数据缺口，这些只有应用知道。所以库只提供"可证明写者已死"这一窄触发条件，并把决定权暴露成 `RecoveryPolicy` + `reclaimed()`；默认 `kReclaimDeadWriter` 是因为不接管的结果是**通道永久死亡**，而接管的前提已经足够窄（段头写者 pid 可证明已死）。
- **应用仍需做的事**：监督并 `waitpid`（僵尸也可恢复，但收尸是应用责任）、决定重启时机、处理缺口/重复帧、在需要更强代际语义时使用唯一通道名或上层 generation id、避免跨 PID 命名空间共享 `/dev/shm`。

### 回归

- `loan_xproc_test`：**62/62**，0 失败（约 1.6 s）。
- `loan_test`：**1042/1042**，0 失败（任务描述里写的是 1043；本 checkout 的二进制实际打印 1042，测试文件未改，确认 0 失败）。
- `borrow_test`：**3/3**；`channel_test`、`shm_ring_test`、`borrow_shm_test` 均通过。
- 全量 `ctest -L fast`：**39/39** 通过。
