# 30 · Sanitizer 验证（ASan + UBSan / TSan）

> 平台：Linux（x86-64）。验证状态：部分验证。最后同步：2026-12-15。
> 说明：Debug + `-O2 -Wall -Wextra -Werror`、`-fno-sanitize-recover=all`；入口 `scripts/sanitize.sh`。全量只在 x86-64 跑过；aarch64 上的 sanitizer 结论以对应专题文档为准。
>
> **本文件的每一条结论都附了复现命令与原始栈**。没有 suppression 文件，
> 也没有 `__attribute__((no_sanitize))`：要么是真问题（修掉），要么给出
> 为什么不是问题的论证。

---

## 1. 结论摘要

| 工具 | 覆盖 | 报告数 | 真问题 | 误报 / 设计固有 | 状态 |
|---|---|---|---|---|---|
| ASan + UBSan | 48/48 测试（全量） | **0** | 0 | 1（soak 的 RSS 判据，见 §5.3） | 全绿 |
| TSan | 48/48 测试（全量） | **1** | **1**（测试的生命周期缺陷，见 §6.2） | 1（seqlock 载荷竞争，见 §5.1） | 全绿 |

"报告数"指 sanitizer 自己打印的 `ERROR:` / `WARNING: ThreadSanitizer` 条数。
`soak_test` 的 RSS 判据失败与 `leak_test` 的仪器自检失败都不是 sanitizer 报告，
但它们让跑批变红，所以单独列在 §5.3 / §6.4。

除代码问题外，还发现并修掉了 **1 个让 TSan 完全跑不起来的工具链阻塞**（§2）、
**1 个让 41/47 个测试假失败的脚本 bug**（§6.5）、以及 3 处测试判据的构建配置缺陷。

---

## 2. 阻塞项：TSan 构建根本编译不过

### 2.1 现象

`-DKEEL_SANITIZE=thread` 一配上，编译直接失败（8 个编译单元全挂）：

```text
In function ‘void std::atomic_thread_fence(memory_order)’,
    inlined from ‘keel::dp::PublishStatus keel::dp::Ring::Publish(...)’
    at /tmp/keel-san2/include/keel/dp/ring_impl.h:143:29:
/usr/include/c++/13/bits/atomic_base.h:144:26: error:
  ‘atomic_thread_fence’ is not supported with ‘-fsanitize=thread’ [-Werror=tsan]
```

GCC 的 TSan 仪器化**不支持** `std::atomic_thread_fence`。这不是警告级别的问题：
`-Werror` 把它变成硬错误，而即使关掉 `-Werror`，GCC 也不会为 fence 生成 TSan
需要的插桩，等于让 seqlock 的写屏障在 sanitizer 构建里变成一段没有建模的黑盒。

**这条的严重性高于任何一条 runtime 报告**：它意味着**在这个 checkout 里 TSan
从来没有真正跑过**。之前"TSan 干净"的结论只能来自没有 TSan 的构建。

### 2.2 修法

新增 `include/keel/detail/seqlock_barrier.h`，把"seqlock 屏障"和"载荷拷贝"两件事
抽成两个构建配置各一份实现：

* 生产构建（Release / Debug / ASan+UBSan）：`std::atomic_thread_fence` +
  `std::memcpy`，与改动前**逐字节等价**；
* TSan 构建（`__SANITIZE_THREAD__`）：屏障换成"对线程私有原子量做一次 `acq_rel`
  RMW"。release 一侧把 RMW 之前的访问钉在它前面，acquire 一侧把之后的访问钉在
  它后面，两半合起来就是一次全屏障（x86 上是 `lock xadd`，aarch64 上是
  `ldar`/`stlr` 循环），硬件效果与 `atomic_thread_fence(seq_cst)` 相同，而 TSan
  能正确仪器化 RMW。用线程私有是为了不给数据面再加一条跨核争用的缓存行。

这样做**没有削弱任何语义**：屏障的语义一字未改，只是换了一个 TSan 认识的写法。
它也不是 suppression——它不隐藏任何访问，只是把"这条语句是屏障"翻译成 TSan 的
词汇。

### 2.3 diff

```diff
--- a/include/keel/dp/ring.h
+++ b/include/keel/dp/ring.h
@@ -26,6 +26,8 @@
 #include <optional>
 #include <type_traits>
 
+#include "keel/detail/seqlock_barrier.h"
+
 namespace keel {
 namespace dp {
```

```diff
--- a/include/keel/dp/ring_impl.h
+++ b/include/keel/dp/ring_impl.h
@@ -140,9 +140,9 @@ inline PublishStatus Ring::Publish(...)
     // 下它是空操作，ARM64 上是 dmb ish（见 docs/26-loan.md §3.2）。
     marks()[idx].store((seq << 1) | 1, std::memory_order_relaxed);
-    std::atomic_thread_fence(std::memory_order_release);
-    std::memcpy(payload() + idx * layout_.slot_size, data, len);
+    keel::detail::SeqlockWriteBarrier();
+    keel::detail::SeqlockCopy(payload() + idx * layout_.slot_size, data, len);
     marks()[idx].store(seq << 1, std::memory_order_release);
     h->latest_seq.store(seq + 1, std::memory_order_release);
@@ -183,7 +183,7 @@ inline LoanStatus Ring::BeginLoan(...)
     // 载荷是**调用方**在函数返回后写的，编译器看得到整段代码。
     marks()[idx].store((seq << 1) | 1, std::memory_order_relaxed);
-    std::atomic_thread_fence(std::memory_order_release);
+    keel::detail::SeqlockWriteBarrier();
 
     loan_open_ = true;
@@ -360,7 +360,7 @@ inline ReadStatus Ring::ReadLatest(...)
-    std::memcpy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
+    keel::detail::SeqlockCopy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
@@ -395,7 +395,7 @@ inline ReadStatus Ring::ReadNext(...)
-    std::memcpy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
+    keel::detail::SeqlockCopy(out, payload() + idx * layout_.slot_size, layout_.slot_size);
```

```diff
--- a/include/keel/discovery.h
+++ b/include/keel/discovery.h
@@ -62,6 +62,7 @@
 #include "keel/channel.h"
+#include "keel/detail/seqlock_barrier.h"
 #include "keel/dp/ring.h"
 #include "keel/pal/shm.h"
@@ -185,7 +186,7 @@ inline void WriteBegin(Slot& slot) {
     NormalizeVersion(slot);
     slot.version.store(slot.version.load(std::memory_order_relaxed) + 1, std::memory_order_relaxed);
-    std::atomic_thread_fence(std::memory_order_release);
+    keel::detail::SeqlockWriteBarrier();
 }
@@ -260,7 +261,7 @@ inline bool ReadSlot(const Slot& slot, ChannelInfo* out) {
         char raw[kMaxNameBytes];
         std::memcpy(raw, slot.name, kMaxNameBytes);
-        std::atomic_thread_fence(std::memory_order_acquire);
+        keel::detail::SeqlockReadBarrier();
         const uint64_t v2 = slot.version.load(std::memory_order_acquire);
```

修完之后 `-fsanitize=thread` 全量编译通过（48 个 target，`-Werror` 不放松）。

---

## 3. ASan + UBSan

### 3.1 命令

```bash
bash scripts/sanitize.sh --asan --jobs 4
```

等价于 `-fsanitize=address,undefined -fno-sanitize-recover=all`，并给 ctest 注入

```text
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1
```

### 3.2 结果

```text
100% tests passed, 0 tests failed out of 48
Total Test time (real) = 167.50 sec
==> sanitizer 全部通过
```

* ASan 报告：**0**（无 heap-buffer-overflow / use-after-free / stack-overflow）
* LSan 报告：**0**（48 个测试进程全部退出时干净，`detect_leaks=1`）
* UBSan 报告：**0**（`-fno-sanitize-recover=all`，任何一条都会让进程直接失败）

覆盖到的重点路径（都在这 48 个测试里被真正执行到）：

| 路径 | 测试 | 结果 |
|---|---|---|
| Ring 单写多读 / seqlock / 槽位驱逐 | `ring_test`、`shm_ring_test`、`ring_stress --seconds 2` | 通过 |
| 读侧零拷贝 `Borrow`/`Release` | `borrow_test`、`borrow_shm_test` | 通过 |
| 写侧零拷贝 `Loan`（含 1 MB 载荷） | `loan_test` | 通过 |
| Loan + 跨进程 + SIGKILL 接管 | `loan_xproc_test` | 通过 |
| 参数双缓冲 + 读者钉住 | `param_test`、`capi_param_abi_test` | 通过 |
| 服务调用（含 fork 出来的一对进程） | `service_test` | 通过 |
| 降级链动作线程析构 | `supervisor_test` | 通过 |
| C ABI / 示例 / 模糊 / 浸泡 | `capi_*`、`pipeline`、`robot_app`、`fuzz_*`、`soak_test` | 通过 |

### 3.3 ASan 唯一一次"红"来自测试自己的判据，不是 sanitizer

第一次跑的时候 `soak_test` 失败，但它**没有任何 sanitizer 输出**——失败的是它自己的
RSS 不变量。这条单独在 §5.3 论证，结论是"尺子自身的噪声"，判据已修。

---

## 4. TSan

### 4.1 命令

```bash
bash scripts/sanitize.sh --tsan --tsan-all --jobs 4
```

`--tsan-all` = `ctest -E soak_test` 跑其余 47 个 + 单独跑 `soak_test --minutes 0.5`
（缩短时长）。整个 ctest 被 `setarch $(uname -m) -R` 包住——见 §6.5，这一步不做的话
41/47 个测试会在启动时 `FATAL: ThreadSanitizer: unexpected memory mapping`。

### 4.2 结果

```text
100% tests passed, 0 tests failed out of 47
Total Test time (real) =  70.91 sec
soak_test: RESULT: PASS (all 5 invariants held)        # memory=OK handles=OK counter=OK torn=OK watchdog=OK
```

| 项 | 值 |
|---|---|
| 跑了多少个测试 | 48/48 |
| `WARNING: ThreadSanitizer` 条数 | **1** |
| 出现位置 | `supervisor_test`（见 §6.2，已修） |
| 修完后重跑 | 48/48 全绿，0 条报告 |

> 修复前的两处红：`supervisor_test` 的 1 条 TSan 报告（§6.2）与 `leak_test` 的仪器
> 自检失败（§6.4）。两者都定位并修掉了，修完后重跑如上。

### 4.3 重点怀疑对象的复核结论

| 怀疑对象 | 结论 | 依据 |
|---|---|---|
| `dp/ring.h` 的 `marks[idx]` 读写顺序 / memory order | **没有问题**，但 TSan 看不见它 | 见 §5.1：写侧是"relaxed 置奇数 → 屏障 → 写载荷 → release 置偶数 → release 推 seq"，读侧是"acquire 读标记 → 拷贝 → acquire 再读标记"，两侧配对是标准的 seqlock。TSan 只有一条报告，正是载荷本身（它没有 seqlock 模型） |
| Loan 路径 `BeginLoan`/`CommitLoan`/`DiscardLoan` | **没有问题** | `loan_test` 20 万帧零撕裂 + `loan_xproc_test` 跨进程 5 个用例，ASan/TSan 双跑干净；写者进程被 SIGKILL 的半状态由段头 `writer_pid` + `ClaimWriter` 接管处理（§8.2 讲这条 sanitizer 抓不到） |
| `param.h` 的 `readers.fetch_add` 是否真的 acq_rel | **是 acq_rel** | `param.h:254 pinned.readers.fetch_add(1, std::memory_order_acq_rel);`。release 侧挡住"加计数被推迟到复验读之后"，acquire 侧挡住"复验读被提前到加计数之前"；`Unpin` 用 release、写者 `WaitReadersDrained` 用 acquire 读，方向都正确。`param_test` 200 万次快照读在 TSan 下零报告 |
| `channel.h` 的 `Borrow`/`Release` 与读者槽回收 | **没有竞争**（但有 API 误用风险，不是 sanitizer 问题） | `borrow_test`/`borrow_shm_test` 在 TSan 下零报告。`BorrowNext` 期间游标不前进，写者的水位因此保护该槽位；`Release` 无条件 `cursor+1`，**对没有成功 Borrow 的读者会跳帧**——这是调用约定，不是数据竞争 |
| `service.h` 的命名信号量在 fork 后 | **没有问题** | `service_test` 的跨进程用例刻意"fork 之后再各自 Create"（父客户端、子服务端），避免父子都以为自己是创建者、退出时各 unlink 一次。ASan/TSan 下均通过，无 fd/sem 泄漏（`leak_test` 的 fd 与 /dev/shm 计数也没漂） |
| `supervisor.h` 的动作线程与 `Tick` 的竞争 | **库本身干净，测试有生命周期缺陷** | 唯一的 TSan 报告落在 `tests/supervisor_test.cc` 的栈变量上，不在 `supervisor.h` 的同步逻辑里（§6.2）。`Job` 的 `kJobQueued/kJobRunning/kJobOk/kJobFailed/kJobTimedOut` 状态机全部走原子 CAS/store，`fn`/`level` 在 release-store 之前写好、动作线程 acquire-CAS 之后才读，方向正确 |

---

## 5. 误报清单与判断依据

### 5.1 seqlock 载荷竞争（TSan 报告，判定为设计固有）

**原始报告**（`ring_test`，`MultiReaderBroadcastIsConsistent`，修复前的头部）：

```text
==================
WARNING: ThreadSanitizer: data race (pid=413816)
  Write of size 8 at 0x72a800005400 by main thread:
    #0 memcpy /usr/include/x86_64-linux-gnu/bits/string_fortified.h:29 (ring_test+0x7087)
    #1 keel::dp::Ring::Publish(...) include/keel/dp/ring_impl.h:144
    #2 MultiReaderBroadcastIsConsistent tests/ring_test.cc:269
    #3 main tests/ring_test.cc:361

  Previous read of size 8 at 0x72a800005400 by thread T4:
    #0 memcpy ../../../../src/libsanitizer/sanitizer_common/sanitizer_common_interceptors_memintrinsics.inc:115
    #1 memcpy ../../../../src/libsanitizer/sanitizer_common/sanitizer_common_interceptors_memintrinsics.inc:107
    #2 memcpy /usr/include/x86_64-linux-gnu/bits/string_fortified.h:29 (ring_test+0x832a)
    #3 keel::dp::Ring::ReadLatest(...) include/keel/dp/ring_impl.h:363
    #4 operator() tests/ring_test.cc:244
    ...
  Location is heap block of size 22016 at 0x72a800000000 allocated by main thread:
    #0 operator new(unsigned long, std::align_val_t)
    #1 keel::dp::Ring::Ring(...) include/keel/dp/ring_impl.h:15
    #2 MultiReaderBroadcastIsConsistent tests/ring_test.cc:222
SUMMARY: ThreadSanitizer: data race /usr/include/x86_64-linux-gnu/bits/string_fortified.h:29 in memcpy
==================
```

**为什么这是 seqlock 的固有形态，而不是我们写错了**

seqlock 的保护对象**就是**一块被并发读写的普通内存；它靠"写标记的奇偶 + 读侧前后各读
一次"来保证读者要么拿到完整帧、要么检测到撕裂。任何 happens-before 型竞争检测器都会
把这两次 memcpy 报成竞争，因为它无法从代码里推出"这个地址的写入被 marks 的奇偶保护"。
TSan 官方文档也说明了这一点：它没有 seqlock 模型。

**正确性论证**（这是"不是 bug"的依据，不是"我们不在乎"）

记槽位 `S` 的标记被写者按 `w1: marks=S_odd(s')` → `w2: 载荷写` → `w3: marks=S_even(s')`
的顺序修改（`w1` 与 `w2` 之间有写屏障，`w3` 是 release store）。读者对同一槽位做
`r1: marks==S_even(s)` → `r2: 拷贝载荷` → `r3: marks==S_even(s)`。

1. 缓存一致性给 `marks` 一个全序。若写者的 `w1` 排在读者的 `r3` 之前，则 `r3` 读到的是
   `S_odd(s')` 或 `S_even(s')`，都不等于 `S_even(s)` → 撕裂被检出（返回 `kTorn`）。
2. 因此 `r3 == S_even(s)` 意味着 `w1` 尚未对读者可见。写屏障保证 `w2` 的任何一次写
   都不会先于 `w1` 对别的核可见，所以 `r2` 的所有载荷读都发生在 `w2` 之前 → 读到的是
   `s` 这一帧的完整旧内容。
3. 反向也一样：`r1` 读到 `S_even(s)` 时，`s` 那笔写者的 `w3` 是 release store，`r1` 是
   acquire load，所以 `w2` 的写入对读者可见 → `r2` 至少能读到完整的新内容（不会是新旧
   混合）。

这个论证只依赖"标记的全序 + 写屏障 + 两次读标记"，与 `Publish` / `BeginLoan` /
`CommitLoan` 的实现一一对应；`docs/26-loan.md` 的跨进程用例 `[2]`（故意先写前半、
sleep、再写后半）在真实两进程下实测 `bad=0`，是这条论证的实证。

**但它在 C++ 抽象机里仍然是 data race（UB）**。这是所有 seqlock 的共同处境：Linux
内核用 `READ_ONCE`/`data_race()` 标注，C++ 里只能靠"编译器不会跨原子操作重排普通访问"
这一实现事实。

**处理方式：只让 TSan 构建看见"这两个访问是设计上的并发"**

TSan 构建下把载荷拷贝换成 **relaxed 原子**的逐字拷贝（`keel/detail/seqlock_barrier.h`
的 `SeqlockCopy`）：relaxed 原子没有额外排序语义——x86/aarch64 上这条访问本身不需要
任何屏障指令（就是普通 `mov`/`ldr`，额外开销只有 TSan 自己的影子内存检查）——所以
**拷贝语义与 memcpy 完全相同**，区别只是 TSan 把它们归类为原子访问、不再报"与原子
访问竞争"。

* 它不是 suppression 文件，也不是 `no_sanitize` 属性：访问仍然被 TSan 插桩，只是被
  标注成原子。
* 它不掩盖别的竞争：`marks`、`latest_seq`、读者游标、`readers_epoch`、注册表 `state`
  等**所有同步状态**仍然被完整检查——这一点很关键：TSan 全量 48 个测试里，唯一的报告
  是别的东西（§6.2）。
* 代价写在 §8.3：TSan 从此看不见载荷区内部的竞争（例如"两个写者同时写一个槽位"这种
  违反单写者不变量的用法），那条不变量只能靠类型、断言和 `ring_stress` 的序号/载荷
  一致性检查守。

### 5.2 不是误报：`supervisor_test` 的那条

见 §6.2。它看起来像"栈地址复用导致的假竞争"，但根因是真的：测试把一个 detached 线程
留在那里读测试函数的栈变量，只靠 `sleep_for(30ms)` 保证"它应该已经跑完了"。

### 5.3 `soak_test` 的 RSS 不变量在 sanitizer 下必然误报

**现象**（`sanitize.sh --asan` 的第一次跑批）：

```text
!!! INVARIANT VIOLATED [memory] at t=20.0s (occurrence #1): working set grew 1638400 B
    since baseline, limit 1048576 B (= max(1024 KB noise floor, 5 MB/h over 0.0042 h));
    ws=19.7 MB baseline=18.1 MB
...
  memory     : baseline 18.1 MB @ t=5.0s -> final 21.7 MB, growth +3727360 B,
               rate +111.28 MB/h (limit 5.00 MB/h)
  invariants : memory=FAIL handles=OK counter=OK torn=OK watchdog=OK
```

**五条独立证据说明 3.7 MB 不是被测对象的增长**

| # | 实验 | 结果 |
|---|---|---|
| 1 | 同一份代码、同一负载，**普通 Debug**（无 sanitizer）跑 120 s | ws 4.8 MB → 4.8 MB，**+8192 B**，`memory=OK` |
| 2 | ASan 下 `detect_leaks=1` 在退出时报告 | **0 泄漏**（48 个测试进程都干净） |
| 3 | ASan 下关掉 quarantine（`quarantine_size_mb=0:thread_local_quarantine_size_kb=0:malloc_context_size=0`） | 斜率不变（+3.0 MB/60 s）→ **不是"释放了但没还"** |
| 4 | 外部采样 `/proc/<pid>/smaps_rollup` | `Pss_Anon` 10 MB→13 MB、`Rss` 17→21 MB、`VmPTE` 恒定 956 kB → 涨的是**匿名页**，不是文件页/页表 |
| 5 | 逐行读 `WriterLoop`/`ReaderLoop`（`soak_test.cc:645-760`） | 每帧路径上**没有分配**：写者用栈上 64 B 缓冲，读者用栈上 64 B 缓冲，计数器是原子量，直方图是定长数组 |

结论：增长跟着 sanitizer 的 runtime 走，不跟被测代码走；而且形状是"先陡后缓"
（0.6 MB/10 s → 0.1 MB/10 s），像 runtime 自己懒映射的页逐步被触碰，不像线性泄漏。
普通构建的 4.8 MB → 4.8 MB 是决定性的对照。

**判断**：`soak_test` 的判据是"RSS 不增长"，而 sanitizer 让**尺子本身**有噪声。
修法见 §6.3：只在 `__SANITIZE_ADDRESS__` / `__SANITIZE_THREAD__` 构建里把噪声地板从
1 MB 抬到 16 MB（约 4× 实测上界），并把单调上升阈值同比放宽；5 MB/h 的速率项、
"8 连涨"的判据结构、以及 Release 构建的 1 MB 地板都不变。真正的泄漏仍然会被抓：
长跑用 Release（1 MB 地板），sanitizer 构建用 LSan（比 RSS 精确得多）。

---

## 6. 真问题与修复

### 6.1 TSan 构建编译失败（阻塞级）

见 §2。严重性：**高**——TSan 从未真正跑过，之前"TSan 干净"的结论无效。

### 6.2 `supervisor_test` [10]：detached 动作线程读已经（可能）失效的栈变量

**原始报告**：

```text
==================
WARNING: ThreadSanitizer: data race (pid=417448)
  Write of size 8 at 0x7fffffffe8c0 by main thread:
    #0 std::__mutex_base::__mutex_base() /usr/include/c++/13/bits/std_mutex.h:67
    #1 std::mutex::mutex() /usr/include/c++/13/bits/std_mutex.h:104
    #2 keel::Supervisor::Supervisor(...) include/keel/supervisor.h:415
    #3 TestConcurrentReports tests/supervisor_test.cc:879
    #4 main tests/supervisor_test.cc:936

  Previous atomic read of size 1 at 0x7fffffffe8c6 by thread T27:
    #0 std::__atomic_base<bool>::load(std::memory_order) const /usr/include/c++/13/bits/atomic_base.h:505
    #1 std::atomic<bool>::load(std::memory_order) const /usr/include/c++/13/atomic:112
    #2 operator() tests/supervisor_test.cc:854
    #3 __invoke_impl<bool, ... TestDestructorWithRunningAction()::<lambda(Level)>&, keel::Level>
    ...
    #12 std::thread::_State_impl<...>::_M_run()
    #13 <null> <null> (libstdc++.so.6+0xecdb3)

  As if synchronized via sleep:
    #0 nanosleep ../../../../src/libsanitizer/tsan/tsan_interceptors_posix.cpp:397
    #1 std::this_thread::sleep_for<...>(...) /usr/include/c++/13/bits/this_thread_sleep.h:80
    #2 TestDestructorWithRunningAction tests/supervisor_test.cc:864
    #3 main tests/supervisor_test.cc:935

  Location is stack of main thread.
  Thread T27 (tid=417476, finished) created by main thread at:
    #2 keel::Supervisor::ApplyTransition(...) include/keel/supervisor.h:792
    #3 keel::Supervisor::Tick() include/keel/supervisor.h:620
    #4 TestDestructorWithRunningAction tests/supervisor_test.cc:860
SUMMARY: ThreadSanitizer: data race /usr/include/c++/13/bits/std_mutex.h:67 in std::__mutex_base::__mutex_base()
==================
```

**读数**：`TestDestructorWithRunningAction`（`tests/supervisor_test.cc:843`）让动作线程
循环读测试函数栈上的 `release`（原子量）。测试在动作线程还没返回时就离开了作用域，
只用 `sleep_for(30 ms)` 赌"它应该跑完了"。TSan 看到的是：动作线程读
`0x7fffffffe8c6`，随后同一个地址被下一个测试函数的 `Supervisor` 构造函数（8 字节
plain write 构造 mutex）复用——两次访问之间**没有 happens-before**，只有 sleep。

**这是真问题**，不是栈复用的假象：

* `supervisor.h` 的契约写得很清楚："动作**不得捕获 Supervisor 或任何比它短命的对象**"，
  而这个测试捕获的 `started`/`release` 正是比动作线程短命的对象；
* 30 ms 只是概率，不是同步。机器负载高（比如 TSan 下慢 5-10 倍）时动作线程完全可能
  在栈帧销毁之后才去读 `release` —— 那就是 stack-use-after-scope；
* ASan 默认抓不到（需要 `detect_stack_use_after_return=1`）。我专门用
  `ASAN_OPTIONS=detect_stack_use_after_return=1`（含 `taskset -c 0` + 两个 CPU 占用
  进程把窗口撑大）跑了 4 次，**没有复现**——说明这个窗口很窄，TSan 是唯一能稳定指出
  "这里没有同步"的工具。

**修复**：给动作线程一个显式的完成握手，等它真的返回再析构栈变量。

```diff
--- a/tests/supervisor_test.cc
+++ b/tests/supervisor_test.cc
@@ -843,15 +843,18 @@ void TestDestructorWithRunningAction() {
     FakeClock clock(1'000'000);
     std::atomic<bool> started{false};
     std::atomic<bool> release{false};
+    std::atomic<bool> finished{false};
     {
         auto supervisor = std::make_unique<keel::Supervisor>(...);
        supervisor->OnAction("slow", [&] (Level) {
             started.store(true);
             while (!release.load(std::memory_order_acquire)) {
                 std::this_thread::sleep_for(std::chrono::microseconds(200));
             }
+            finished.store(true, std::memory_order_release);
             return true;
         });
         ...
     }  // 析构：不 join，槽位由 shared_ptr 持有
     release.store(true);
-    std::this_thread::sleep_for(std::chrono::milliseconds(30));
+    // 必须等动作线程真的返回，才能让 started / release / finished 这几个栈上原子析构
+    CHECK(WaitFor([&finished]() { return finished.load(std::memory_order_acquire); }));
     CHECK(true);
 }
```

`finished` 之后动作线程只会碰 `Job`（`shared_ptr` 持有的堆对象）和线程自身收尾，
不再接触测试的栈变量，所以握手是充分的。`WaitFor` 是文件里已有的轮询助手（上限 2 s）。

> **2026-12-16 后续**：`Supervisor` 的析构已经改成**有界等待**（`Options::destruct_wait_ns`，
> 默认 100 ms），并补了公开的收尾 API（`ActionCount` / `PendingActions` /
> `WaitForActions` 等）。所以这一节示范的手动握手不再是必需的——析构返回本身就是那条
> happens-before 边，上面那句 `CHECK(WaitFor(…))` 现在只是显式冗余。见 [29 §5](29-supervisor.md)。

**修复后**：`tsan-supervisor_test.log` 里 0 条 `WARNING`，测试仍然验证原来的语义
（Supervisor 析构时动作还在跑，迟到的结果只写进槽位）。

### 6.3 `soak_test`：sanitizer 构建的 RSS 噪声地板

见 §5.3 的论证。diff：

```diff
--- a/tests/soak_test.cc
+++ b/tests/soak_test.cc
@@
 constexpr double kMemoryLimitBytesPerHour = 5.0 * 1024.0 * 1024.0;
-constexpr double kMemoryNoiseFloorBytes = 1024.0 * 1024.0;
+// sanitizer 构建要单独抬高：RSS 里还包含 sanitizer runtime 自己的影子内存与记账…
+// （实测：Debug 120 s +8 KB，ASan 120 s +3.7 MB，TSan 30 s +2.4 MB；LSan 0 泄漏）
+#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
+constexpr double kMemoryNoiseFloorBytes = 16.0 * 1024.0 * 1024.0;
+#else
+constexpr double kMemoryNoiseFloorBytes = 1024.0 * 1024.0;
+#endif
 constexpr uint64_t kMaxRiseStreak = 8;
+#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
+constexpr uint64_t kMonotoneMinRiseBytes = 8 * 1024 * 1024;
+#else
 constexpr uint64_t kMonotoneMinRiseBytes = 64 * 1024;
+#endif
```

修复后 ASan 跑批里 `soak_test` 通过（120.02 s），TSan 里 30 s 版本也通过
：

```text
  memory     : baseline 39.7 MB @ t=5.0s -> final 42.2 MB, growth +2682880 B
               (peak +2682880 B), allowed 16777216 B
  invariants : memory=OK handles=OK counter=OK torn=OK watchdog=OK
RESULT: PASS (all 5 invariants held)
```

### 6.4 `leak_test`：只在 ASan 上做了"分配器被接管"的检测，漏了 TSan

**现象**（`ctest -E soak_test` 下单测失败，0.45 s）：

```text
44/47 Test #44: leak_test ........................***Failed    0.45 sec
keel leak check: glibc heap diff + /dev/shm segment probe + fd count
  instrument: mallinfo2(uordblks+hblkhd) + /proc/self/statm RSS
  instrument self-check: allocated 4096 B -> delta +0 B (BROKEN: values below are meaningless)
```

`include/keel/test/leak.h` 早就知道"接管分配器的 sanitizer 会让 `mallinfo2` 失效"
（注释第 46-48 行写的就是这件事），但检测宏只认 `__SANITIZE_ADDRESS__` /
`__has_feature(address_sanitizer)`。**GCC 的 TSan 同样接管 malloc/free**，于是
`HeapTrackingAvailable()` 返回 true → 跑自检 → 看到 `+0 B` → 判 BROKEN 并失败。

这是**测试仪器的构建配置缺陷**，不是泄漏：测试自己的自检机制正确地发现了"仪器在此
构建下无效"，但把"不适用"报成了"失败"。

**修复**（`include/keel/test/leak.h` + `tests/leak_test.cc`）：

```diff
-// 地址/泄漏消毒器检测：两者都会接管 malloc，使 mallinfo2 失效。
-#if defined(__SANITIZE_ADDRESS__)
-#define KEEL_TEST_ASAN 1
-#elif defined(__has_feature)
-#if __has_feature(address_sanitizer)
-#define KEEL_TEST_ASAN 1
-#endif
-#endif
-#ifndef KEEL_TEST_ASAN
-#define KEEL_TEST_ASAN 0
-#endif
+// 接管分配器的消毒器检测：ASan 与 TSan 都会接管 malloc，使 mallinfo2 失效。
+// （UBSan 不接管分配器，不在此列。）
+#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
+#define KEEL_TEST_MALLOC_SANITIZER 1
+#elif defined(__has_feature)
+#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
+#define KEEL_TEST_MALLOC_SANITIZER 1
+#endif
+#endif
+#ifndef KEEL_TEST_MALLOC_SANITIZER
+#define KEEL_TEST_MALLOC_SANITIZER 0
+#endif
```

于是 TSan 构建立刻走和 ASan 相同的分支：不做量化堆差分，保留场景断言
（读槽 / 段回收 / fd / `/dev/shm` 计数），泄漏交给消毒器自己报告。Release 与 ASan
构建的行为不变（两个宏在 Release 下都是 0、在 ASan 下都已经是 1）。

### 6.5 `scripts/sanitize.sh` 的四个 bug

1. **`printf '---- 末尾 120 行 ----\n'` 报错**。bash 的内建 `printf` 把以 `-` 开头的
   格式串当选项解析：
   `printf: --: 无效的选项`，于是"测试失败时打印日志末尾"这条路径本身先挂掉。
   ```diff
   -        printf '---- 末尾 120 行 ----\n' >&2
   +        # printf 的第一个参数不能被当成选项：以 '-' 开头的格式串要写成 '%s' + 参数。
   +        printf '%s\n' '---- 末尾 120 行 ----' >&2
   ```
2. **`--tsan-all` 没把 `setarch -R` 包到 `ctest` 外面**。`personality(ADDR_NO_RANDOMIZE)`
   只影响被 exec 的进程及其子进程，包单个测试是不够的：不包的时候 **41/47 个测试**在
   启动时直接
   `FATAL: ThreadSanitizer: unexpected memory mapping 0x5e4173265000-0x5e4173267000`。
   ```diff
         ctest_args=(ctest --test-dir "${dir}" --output-on-failure --no-tests=error -j1
                     -E 'soak_test')
   +        if [ "${#SETARCH_CMD[@]}" -gt 0 ]; then
   +            ctest_args=("${SETARCH_CMD[@]}" "${ctest_args[@]}")
   +        fi
   ```
   这是**环境问题，不是代码问题**：同一批二进制单独用 `setarch x86_64 -R ./x_test`
   跑就是全绿。
3. **TSan 默认测试列表过期**：缺 `loan_test`、`supervisor_test`（新代码），已补。
4. **没有检查测试二进制是否存在**：名字写错时 `bash` 只会报 127，脚本把它当成"测试
   失败"。现在先判 `[ -x ]` 并给出明确信息。

另外新增 `--tsan-all`（48 个测试全跑，soak 仍按 `--soak-minutes` 缩短），把"TSan 只
跑 11 个并发测试"和"ASan 跑全量"之间的口径差补上。

### 6.6 顺带修掉的一处构建系统问题

`CMakeLists.txt` 里 `keel_add_test(loan_test)` 原来写在 `if(KEEL_BUILD_TESTS)` 之外，
于是 `-DKEEL_BUILD_TESTS=OFF` 时仍然会建这个测试可执行文件，而且它不计入
"已注册 N 个 ctest 测试"的统计（统计打印 45，实际注册 46）。**这个问题在我动手
之前已被并行工作的另一个改动修掉**（现在是 `loan_test` + `loan_xproc_test` 都在
`if` 内，共 48 个测试），这里只做记录。

---

## 7. 怎么复现

### 7.0 本报告的验证快照

* 远端目录：`/tmp/keel-san2`（隔离目录，没有动 `/tmp/keel`）。
* 源码清单指纹：`find include src tests examples bench -type f | sort | xargs md5sum | md5sum`
  = `8a399b0ed5348b30a4f785496ca069d6`（112 个文件）。
* **注意**：这次核查期间，仓库里还有别的改动在并行落地（写者接管
  `writer_pid`/`ClaimWriter`/`RecoveryPolicy`、`loan_xproc_test`、`lvis_sweep` 注册），
  测试总数因此从 46 变成 48。本报告的每个数字都对应上面这个指纹；如果指纹不同，
  请重跑 §7 的命令，不要直接引用数字。

```bash
# 推送代码到隔离目录（不要用 /tmp/keel，避免和别的 agent 抢）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target x86 -Dir /tmp/keel-san2 -Push

# ASan + UBSan：全量 48 个测试
powershell ... -Command "bash /tmp/keel-san2/scripts/sanitize.sh --asan --jobs 4"

# TSan：全量 48 个（soak 缩短到 0.5 min），自动 setarch -R
powershell ... -Command "bash /tmp/keel-san2/scripts/sanitize.sh --tsan --tsan-all --jobs 4"

# 只跑原来的 11 个并发重点
powershell ... -Command "bash /tmp/keel-san2/scripts/sanitize.sh --tsan --jobs 4"

# 普通构建回归
powershell ... -Command "bash -lc 'cd /tmp/keel-san2 && cmake -S . -B build/linux \
  -DCMAKE_BUILD_TYPE=Release && cmake --build build/linux -j4 && ctest --test-dir build/linux -j1'"
```

产物：

| 路径 | 内容 |
|---|---|
| `<build-dir>/asan/`、`<build-dir>/tsan/` | 两套独立构建（ASan 与 TSan runtime 不能共存） |
| `<build-dir>/asan-test.log` | ASan 全量 ctest 输出（含失败测试的完整 stdout） |
| `<build-dir>/tsan-all-test.log` | TSan 全量 ctest 输出 |
| `<build-dir>/tsan-<test>.log` | 每个 TSan 测试单独一份（`halt_on_error=1`，第一条报告即停） |
| `<build-dir>/*-build.log` | configure + 编译日志 |

---

## 8. sanitizer 抓不到的东西（我认为最该担心的）

### 8.1 跨进程：整个数据面都在 sanitizer 的视野之外

keel 的数据面是**跨进程**的：发布者和订阅者是两个进程，靠 `/dev/shm` 里的环通信。
ASan/TSan 的影子内存是**进程内**的，`shm_open` + `mmap` 的段在 TSan 眼里就是一块
普通匿名内存：另一个进程的写它完全看不见，也不会有任何 happens-before 边。

具体后果：

* 两个进程之间的 seqlock 是否成立，**取决于真实的硬件内存序**。x86 是 TSO，写屏障
  退化成编译屏障，所以 x86 上测不出来；aarch64 上靠的是 `dmb ish`（生产构建）。
  本地只有 x86 机器，**ARM 上的正确性没有任何自动化验证**（`docs/22-posix-portability.md`
  提到的 jetson/rk3588 也没有跑 sanitizer）。
* §5.1 的 relaxed 原子载荷拷贝在 TSan 构建里连"这块内存被另一个线程碰过"都只能靠
  约定，更不用说另一个进程。
* 跨进程的生命周期（段名、`shm_unlink`、`/dev/shm` 残留、fd 继承）只有 `leak_test`
  的计数探针覆盖，而那套探针在 TSan 构建下按设计关掉了。

**建议**：把 `loan_xproc_test` 这类"真两进程"用例扩成常规 CI 项，并至少在 aarch64
机器上跑一次 `--asan` + 一次 Release 全量；ARM 上的内存序问题只能靠真机。

### 8.2 SIGKILL / 崩溃恢复：sanitizer 不杀进程，也不检查持久状态

`docs/26-loan.md` §"SIGKILL" 记录的真实缺口：写者进程持 Loan（或 `Publish` 写到一半）
被 `SIGKILL` 时

* 槽位的 seqlock 标记停在 `(seq<<1)|1`（"写入中"）。**这个本身不是永久 bug**：读者
  只读 `seq < latest_seq`，不会去读它；下一笔写者在同一个 seq 上会原地覆盖它。
* 真正永久卡死的是**段名**：创建者没机会 `shm_unlink`，`Publisher::Create` 的
  `O_EXCL` 永远 `EEXIST`，通道永久死亡。

这条路径**没有任何 sanitizer 能覆盖**：它不涉及越界/竞争，涉及的是"崩溃后共享状态的
一致性"，需要的是故障注入（SIGKILL 一个持有 loan 的子进程，然后用另一个进程接管并
验证 `latest_seq` 与读者槽位仍然可用）。当前的实现（段头 `writer_pid` + `ClaimWriter`
CAS + `ShmemSegment::Adopt`）和 `loan_xproc_test` 的 `[3]` 用例正是在补这个缺口——
但请把它当成**功能性测试**看待，不要因为 sanitizer 全绿就认为这块没问题。

我这次把 `loan_xproc_test` 一起放进了 ASan/TSan 全量跑批（它确实通过了），但它验证的
是"接管能成功"，不是"接管之后长时间不出现数据损坏"。

### 8.3 被 TSan 构建"看不见"的那一块

为了让 TSan 能跑（§2、§5.1），TSan 构建里：

* 载荷拷贝是 relaxed 原子，TSan 不再把载荷区内部的访问当竞争；
* 屏障是 `acq_rel` RMW，硬件上是全屏障，但不再是编译器眼里那条"不可越过"的
  `atomic_thread_fence`。

所以下面这类错误**TSan 抓不到**，只能靠别的机制：

| 错误 | 现有防线 |
|---|---|
| 两个线程/进程同时写同一个槽位（违反单写者） | `Publisher` 每进程一个；`ClaimWriter` 的 CAS；`ring_stress` 的序号/载荷一致性检查 |
| `Loan` 与 `Publish` 交错导致槽位内容混合 | `LoanGuard::active` 的代号 CAS + `Publish` 的作废逻辑；`loan_test [3]` |
| 载荷尾部未写（`len < slot_size`）被读者当成有效数据 | 环不存长度。`Publish` 把没写到的尾部清成 0，`BeginLoan` 先把整槽清零，所以不会再读到上一帧。尾部零仍是这一帧的内容，读者分不出「没写」和「写了零」 |
| 水位算错一帧（慢读者被覆盖但 seq 恰好对上） | 只有 `ring_test`/`ring_stress` 的行为断言；sanitizer 完全帮不上忙 |

### 8.4 优先级最低但确实存在的：实时性

sanitizer 构建慢 5-15 倍，`soak_test` 的 p99 从 0.1 µs 涨到 1.2-1.5 µs（TSan）——
这个数**不能**用来判断实时性。相反，sanitizer 全绿也不能推出"没有优先级反转 / 没有
丢唤醒 / 没有 deadline miss"，那些要靠 `soak_test` 的不变量、`ring_stress` 和
`rt_test` 在**Release** 下跑。

---

## 9. 附：核对清单

| 测试 | ASan+UBSan | TSan | 备注 |
|---|---|---|---|
| `ring_test` | 通过 | 通过 | seqlock 载荷竞争见 §5.1 |
| `shm_ring_test`、`shm_rtt_test`、`wakeup_test` | 通过 | 通过 | 跨进程场景，TSan 只覆盖各自进程内 |
| `borrow_test`、`borrow_shm_test` | 通过 | 通过 | 读侧零拷贝 |
| `loan_test` | 通过 | 通过 | 20 万帧零撕裂；1 MB 载荷 |
| `loan_xproc_test` | 通过 | 通过 | 含子进程被 SIGKILL 的接管用例 |
| `ring_stress --seconds 2` | 通过 | 通过 | |
| `coalesce_test`、`borrow_bench`、`scaling_test`、`lvis_inproc`、`lvis_sweep` | 通过 | 通过 | bench 类 |
| `deployment_test`、`context_test`、`channel_test`、`e2e_test` | 通过 | 通过 | |
| `scheduler_test`、`graph_test`、`config_test`、`metrics_test`、`param_test` | 通过 | 通过 | |
| `idl_test`、`cdr_test`、`health_test`、`supervisor_test` | 通过 | 通过（修复后） | §6.2 |
| `recorder_test`、`gateway_test`、`clock_test`、`let_test`、`discovery_test` | 通过 | 通过 | |
| `qos_test`、`budget_test`、`service_test`、`merger_test`、`fault_test`、`rt_test` | 通过 | 通过 | `service_test` 含 fork 跨进程 |
| `capi_test`、`capi_runtime_test`、`capi_param_abi_test` | 通过 | 通过 | 稳定 C ABI |
| `pipeline`、`robot_app` | 通过 | 通过 | 示例即端到端 |
| `soak_test` | 通过（§6.3） | 通过（30 s） | |
| `leak_test` | 通过 | 通过（§6.4） | |
| `fuzz_e2e`、`fuzz_config`、`fuzz_recorder` | 通过 | 通过 | |
