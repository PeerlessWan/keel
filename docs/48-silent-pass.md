# 48 · 「测试没跑，ctest 却报通过」：三态约定与 6 处修复

> 平台：Linux（x86-64，16 核，GCC 13.3.0，Release `-O2 -Wall -Wextra -Werror`，
> `/dev/shm` 7.9 GB，共享测试机 `172.30.2.34`）。验证状态：**已修复并实测**
> （6 个测试文件 + `CMakeLists.txt` 注释；§5 是人为制造失败时的真实输出）。
> 最后同步：2026-12-17（`lvis_test --cross` 的代码、CMake 注释与 §1/§3 表格在
> 2026-12-16 落地；§4.6 / §5.7 的验证与实测在 2026-12-17 补齐）。
>
> 起因：扫描（`lat1mbfix` 的 5 处 + `silentpass` 的 `lvis_test --cross`）列出的
> 6 处"没跑但报过"。这篇回答四个问题：**这类缺陷长什么样、统一用什么约定判、
> 每处怎么改的、全仓还剩哪些同类**。

---

## 1. 结论

| 位置 | 缺陷（修之前） | 修法 | 现在 |
|---|---|---|---|
| `tests/shm_ring_test.cc` | `/dev/shm` 不够 → 一行 `[skip] … less than N bytes free` + `return 0`：整条跨进程用例没跑，日志里和通过没有区别（没说实际剩多少、也没有"本次什么都没验证"的结论）。建段失败虽然返回 2，但只印一句 `[parent] create failed`：**空间导致的失败被记成硬错误，非空间的失败无法归因** | 先量空间：不够 → `[skip] <原因>`（带 need/free）+ 第二条结论行 + exit 0；**空间够却建不出段**（名字/权限/代码 bug）→ `[fail]` + exit 1；空间原因的建段失败（`ENOSPC`/复测不足）→ `[skip]` | §5.1 / §5.2 / §5.3 |
| `tests/borrow_shm_test.cc` | 完全相同的模式（两个段 + 控制段） | 同上（`ReportCreateFailure`），子进程握手失败 → exit 1 | §5.1 / §5.2 |
| `tests/shm_rtt_test.cc` | 完全相同的模式（req / ack 两个段） | 同上 | §5.1 / §5.2 |
| `tests/lvis_sweep.cc` | `main` 末尾无条件 `return 0`；`[skip] reader never became ready` 不计数、不影响退出码 | 每个 case 三态计数（产生测量 / skip / fail）；读者**已退出** → `[fail]` + exit 1，读者**仍存活只是没 CPU** → `[skip]`；末尾 `[summary]` + 全部跳过时的明确结论 | §5.4 |
| `tests/fault_matrix_test.cc` | `g_skips` 只打印，`return (g_failures == 0 && residual == 0)` 不含它 | 汇总里**单独列出跳过了哪些、为什么**；结论行写 `N skipped`；`--only` 没匹配到用例 → exit 2 | §5.5 |
| `tests/lvis_test.cc` | `--cross` 的 `RunCross` 是 `void`：`/dev/shm` 不足、建段失败、spawn 失败、握手超时都只打印一句就返回，`main` 无条件 `return 0`；`--cross --only BOGUS` 还会把 `--only` 当成 0 秒，跑出一个"0 个样本的通过" | `RunCross` 返回 0/1/3；新增 case 表 + `--only`；`main` 汇总成 0/1/2（**一个 case 都没执行 → 2**）；`[summary]` + 全部跳过时的明确结论 | §5.7 |

整树验证：`bash scripts/build_linux.sh --clean`（`-Werror` 零警告）+
`ctest` = **72/72 通过**（第一轮当时注册的 72 个；交付时树里别的 agent 又注册了
2 个，共 74 个，不在第一轮范围，见 §5.6）。第二轮（`lvis_test --cross`）在
2026-12-17 的整树上重跑：**76/76 通过**（`Total Test time (real) = 259.16 sec`）；
并发 agent 之后又注册了 2 个测试，最终树重跑 **78/78**（261.12 sec，0 warning）。
各被改测试的 ctest 用时与改前同量级（shm_ring 0.00 s、shm_rtt 0.03 s、
borrow_shm 0.21 s、lvis_sweep 7.2 s、fault_matrix 19.4 s）——没有为了变绿而
放宽判据，也没有把测试变慢。

> **对清单的一条更正**：清单说三个 shm 测试"把两种情况都 return 0 了"。核对源码后
> 只有 `/dev/shm` 空间不足那一条是 `return 0`（按约定它本来就该是合法 skip）；
> `Create` 失败分支原本就返回 2。所以这三处的修复目标不是"把 0 改成非 0"，而是
> **让跳过可见、让失败可归因**：跳过要写清 need/free 和"本次什么都没验证"，
> 建段失败要按 errno + 复测空间分成 `[skip]`（确实是空间）与 `[fail]`（其余一切）。
> 详见 §5.2。

---

## 2. 缺陷模式：三种"没跑"

"测试没跑"在日志里长得几乎一样，但**责任完全不同**。这次把三者拆开：

### 2.1 环境确实不满足（可以 skip）

`/dev/shm` 被别的 agent 填满、容器只给了 64 MB、找不到两个空闲核、没有 RT 权限……
这些都是"**这条判据在这台机器上无法验证**"。把它判红会让 CI 变成噪声，所以约定：
打印 `[skip] <原因>` + exit 0，但**必须在日志里留下痕迹**，并且**只能在预先声明
的环境门限上触发**。

### 2.2 前置条件本该成立，却没跑起来（必须报错）

空间够却建不出段（名字冲突 / 权限 / 非法名字 / 代码 bug）、子进程没起、
`AttachReader` 失败、握手超时。这些是**测试自身或产品的问题**，一行验证也没做。
在别的测试里（§6.1）它们和 2.1 共用 `return 0`，于是"没跑"和"跑过了"在 ctest 里
完全一样；在三个 shm 测试里则是**不可归因的 2**——非 0 但不告诉你是不是环境问题。

### 2.3 跑了，但判据没被执行（必须计数）

`fault_matrix_test` 的 F09：环境分辨不出饱和对调度迟到的影响 → 该判据跳过；
`lvis_sweep` 的某个 case：读者没拿到 CPU。这些用例"参与"了运行，但**什么都没证明**。
必须计数、必须在结论行里出现，否则"12/12 全过"和"F09 根本没验证"在日志里分不清。

### 为什么以前发现不了

ctest 只认 0 / 非 0。`return 0` 在错误分支里和"通过"是同一个退出码；而
`printf("[skip] ...")` 很容易被当成普通输出跳过。所以判据必须是：
**退出码 + 可 grep 的标记 + 结论行** 三件套，缺一不可。

---

## 3. 统一的三态约定（已写进 5 个测试的文件头注释）

```text
0   **跑了并通过**，或**环境确实不满足**：打印 `[skip] <原因>` 后 exit 0
    （ctest 只认 0/非 0，这是 ctest 意义上的跳过）。
    只有预先声明的环境门限（/dev/shm 空间不足、找不到空闲核、没有权限）才允许走这条。
非 0  **测试没跑起来**（建段失败、子进程没起、握手超时、环初始化失败），
    或**跑起来了但判据不成立**（数据不一致、torn、evicted、发布失败）。
```

关键区别（写进了每个文件头）：

> **"环境确实不支持" ≠ "我以为的代码路径没被执行"**。前者可以 skip，后者必须报错。

配套的三条硬规则：

1. `[skip]` 必须带原因，且可 `grep -F '[skip]'`：`[skip] <测试名>: <原因>（need=… free=…）`。
2. 跳过要**计数**，并在**结论行**出现：`[summary] … [skip] N，[fail] M`；
   全部跳过时打 `[skip] 全部 N 个 case 都因环境跳过`（exit 0，但一眼可见）。
3. "什么都没跑"是非 0：`lvis_sweep` 一个 case 都没生成 → exit 1；
   `fault_matrix_test --only` 没匹配到 → exit 2。

各文件的退出码细分（便于归因，均为非 0 语义等价）：

| 文件 | 0 | 1 | 2 |
|---|---|---|---|
| `shm_ring_test` | pass / `[skip]` | setup：create / spawn / 握手 / 子进程没能打开段 | 判据：载荷不一致 / torn / evicted / publish 失败 |
| `borrow_shm_test` | pass / `[skip]` | setup：create / spawn / 握手 / 子进程没能打开段 | 判据：借用没挡住写者、内容被覆盖、torn |
| `shm_rtt_test` | pass / `[skip]` | setup：create / spawn / attach / 握手 | 判据：publish 失败、0 个样本、子进程报错 |
| `lvis_sweep` | 有测量 / `[skip]` | case 没跑起来或判据不成立；plan 没产生任何 case | 参数错误 |
| `fault_matrix_test` | pass（含 skip，汇总写 N skipped） | 判据失败 / `/dev/shm` 残留 | 用法错误；`--only` 没匹配到 |
| `lvis_test --cross` | 有测量 / 全部 case `[skip]` | 建段失败（空间充足）/ spawn 失败 / 子进程退出码非 0 / 0 个样本 / torn > 0 | 用法错误；`--only` 没匹配到 / case 表为空（一个 case 都没执行） |

`lvis_test --cross` 的**单个 case** 还有第三种返回：3 = N/A（环境不满足）。它不会
从 `main` 直接返回，而是被汇总成 0（全部跳过）或 1（还有别的失败）——即 §3 的
0/非 0 二态在顶层仍然成立，3 只用于 case 之间的区分（与 `lat_1mb` 对齐）。

---

## 4. 逐处修法

### 4.1 三个 shm 测试共用的两个小工具

三个文件各自带同样的实现（仓库里 `ShmHasRoom` 本来就是三份复制，不新增头文件）：

```cpp
constexpr uint64_t kShmFreeUnknown = ~0ull;
constexpr uint64_t kShmMargin = 1ull << 20;      // 给信号量/目录项留余量

uint64_t ShmFreeBytes();                          // statvfs("/dev/shm") -> f_bavail*frsize
int ReportCreateFailure(name, bytes, err);        // 0 = 空间确实不够（[skip]），1 = setup 失败
```

`ReportCreateFailure` 的判定顺序（这是"两种失败"分开的关键）：

1. `errno == ENOSPC` → 环境（`[skip]`）。**创建失败后再量一次空间**，因为
   "先检查、后建段"之间有竞态：别的 agent 可能刚好在这几微秒里把 `/dev/shm` 填满。
2. 失败后**复量**的空间仍然 `< bytes + 1 MiB` → 环境（`[skip]`）。
3. 其余一律 `[fail]` + exit 1：`EEXIST`（名字冲突）、`EACCES`（权限）、
   名字非法/超长（`Sanitize` 在 `shm_open` 之前就拒绝，`errno` 保持 0）、代码 bug。

还有一个容易踩的细节：调用 `Create` **之前先 `errno = 0`**。`ShmSegment::Create`
在"名字非法 / bytes==0"时直接 `return nullopt`，**不动 errno**；不清零就会把上一次
系统调用残留的 `ENOSPC` 当成这次的失败原因，把 setup 失败误判成"空间不足"而 skip。

### 4.2 `shm_ring_test` / `borrow_shm_test` / `shm_rtt_test` 的其余改动

- 预检在**建段之前**，不够就直接 `[skip]`，并补一句
  `[skip] <测试>: 本次没有验证任何跨进程行为 -> exit 0（ctest 跳过）`，
  让"这一轮什么都没证明"成为一条独立可 grep 的结论。
- `statvfs` 本身失败（极少见）→ `[warn]` 后**继续**，让 `Create` 用真实 errno 报错
  （不能因为"查不到空间"就当成"空间不足"而跳过）。
- 其余错误分支全部改文案为 `[fail] …（测试没跑起来）`，返回码按 §3 的 1/2 分开。
- 成功路径补 `[pass] …`，让"真的跑了"也有可 grep 的正面证据。
- 子进程退出码按含义分段：`2/3/4`（打不开段 / 环没初始化 / attach 失败）= setup（1）；
  `5+`（数据不一致 / 超时 / torn）= 判据（2）。退出码本身仍保留，日志里能对上
  `RunChild` 的 `return` 值。

### 4.3 `lvis_sweep`：从"无条件 return 0"到 case 级三态

- 新增三个计数：`g_cases_total / g_cases_skipped / g_cases_failed`，
  以及明细 `g_case_notes`（含 `[skip]` / `[fail]` 前缀）。
- `RunCase` 入口 `++g_cases_total`；每个出口必须落到"push 一条 Result"或"记一次 skip/fail"。
- 握手超时（500 ms）**分类处理**：

  ```cpp
  const pid_t got = waitpid(child, &status, WNOHANG);
  if (got == child) {           // 子进程已退出：它没能 attach / 环没初始化 / 绑核失败
      ... [fail] 读者进程在就绪前退出 rc=%d（测试没跑起来）  // g_cases_failed++
  } else {                      // 还活着，只是 500 ms 没等到 CPU
      ... [skip] 读者 500 ms 内没就绪（子进程仍存活：环境没给它 CPU） // g_cases_skipped++
  }
  ```

  这条区分来自 `lat_1mb` 的 `hard_fail` / `na_reason`：**起不来是硬错误，测不出来是 N/A**。
- `CaseLabel(cfg)` 从原来的收尾代码里抽出来，好让"还没算出结果"的分支也能打出
  `spin/diff/1ms` 这样的名字（否则 `[skip]` 行只有 `"?"`）。
- `mmap/fork/环初始化/样本数超限` 四条硬失败路径统一加 `[fail]` 前缀并 `exit(1)`。
- 进程内对照 `AttachReader` 失败也计数（它是 extras 里唯一的"环本身多快"基准）。
- `main` 末尾：`[summary] lvis_sweep plan=…: case 总数 N，产生测量 N，[skip] N，[fail] N`
  → 明细逐行列出 → `fail != 0` 时 exit 1；`total == 0` 时 exit 1；
  全部跳过时 `[skip] 全部 N 个 case 都因环境跳过：本次没有产生任何测量 -> exit 0`。

### 4.4 `fault_matrix_test`：让 skip 进结论行

- `CaseSummary` 加了 `skip_reason`。**注意实现方式**：改成带默认实参的构造函数，
  而不是直接加数据成员——后者会让十几处 `ReportCase({"F10", ...})` 触发
  `-Wmissing-field-initializers`（整树 `-Werror` 下直接编译失败）。
- `PrintSummary` 在计数行之后单独打印 SKIP 明细：

  ```text
  [skip] 1 个用例因环境不满足而跳过——这些判据本次**没有被验证**：
    [skip] F09 CPU 饱和：环境分辨不出饱和对调度迟到的影响（饱和期平均迟到 ≤ 2× 空载基线）
           （跳过 ≠ 通过；要判这一条，请在闲置机器上重跑 --only <id>）
  ```

- `RunAll` 末尾给出显式判决：`[fail] …`（exit 1）/ `[skip] 全部 N 个 case …`（exit 0）/
  `[pass] fault_matrix_test: N 个 case 中 M 个跑完（K checks, 0 failures），N skipped
  （判据本次未验证，见上面的 SKIP 明细）`。
- `g_summaries.empty()`（`--only BOGUS` 之类）→ `[fail] 没有任何用例被执行` + exit 2。
  修之前这种情况会打印 `0 checks, 0 failures` 然后 exit 0。

### 4.5 `CMakeLists.txt`

只加注释，不改注册方式：在三个 shm 测试、`lvis_sweep`、`fault_matrix_test` 的
`keel_add_test` 上方写明三态约定与"不要把'没跑'改成 exit 0"；第二轮在
`lvis_test` 的注册处补了同样的注释（`--cross` 不进 ctest，由 `xproc.sh` 调用）。

### 4.6 `lvis_test --cross`：从 `void RunCross` 到 case 级三态

`--cross` 原来是 `void RunCross()` + `main` 末尾无条件 `return 0`，四条错误路径
（`/dev/shm` 不足、建段失败、`posix_spawn` 失败、10 s 没 attach）都只打印一句就
`return`；`--cross --only BOGUS` 还会把 `--only` 当成 0 秒。改动：

- `RunCross` 返回 `0`（量到了）/ `1`（没跑起来或判据不成立）/ `3`（N/A：环境不
  满足），与 `lat_1mb` 的 0/1/3 对齐；`2` 只留给顶层用法错误。`3` 不会从 `main`
  直接返回，而是被汇总成 0（全部跳过）或 1（还有别的失败）。
- 归因规则（与 `shm_ring_test` 的 `ReportCreateFailure` 同一套）：
  - `/dev/shm` 预检不够 → `[skip] M-LAT-02: …（need=… free=…）` + `3`；
  - 建段失败后 **`errno == ENOSPC` 或复量空间仍不够** → `3`；其余（`EEXIST` /
    `EACCES` / 名字非法 / 代码 bug）→ `[fail] … 但空间充足`（带 name/need/free/
    errno）+ `1`；
  - `posix_spawn` 失败 → `1`；
  - 10 s 没 attach / 环满 5 s 仍发布不出去：**子进程已退出 → `1`**，
    **子进程仍存活只是没拿到 CPU → `3`**（"起不来是硬错误，测不出来是 N/A"，
    与 `lvis_sweep` / `lat_1mb` 同一条区分）；
  - 收尾：`child exit != 0` / `0 个样本` / `torn > 0` → `1`。
- 每次 `Create` 前 `errno = 0`：`ShmSegment::Create` 在"名字非法/bytes==0"时不碰
  `errno`，不清零会把上一次系统调用残留的 `ENOSPC` 误判成空间不足（§4.1）。
- 新增 case 表 `kCrossCases` + `--only <case>`；位置参数只接受 `--cross` 的
  **正整数**秒数，`--only` 必须带非空名字并匹配到一个 case。
- `RunCrossMode` 汇总成 `measured / skipped / failed`：
  - `failed > 0` → `[fail] lvis_test --cross: N 个 case 没跑起来或判据不成立` + exit 1；
  - `measured == 0`（且 `failed == 0`，即全部落在预先声明的环境门限上）→
    `[skip] 全部 N 个 case 都因环境跳过` + exit 0；
  - 否则 `[pass] …` + exit 0；
  - **一个 case 都没执行**（case 表为空 / `--only` 没匹配到）→
    `[fail] 没有任何 case 被执行` + exit 2。
- 结论行与 `lvis_sweep` 同一格式：
  `[summary] lvis_test plan=cross: case 总数 N，产生测量 N，[skip] N，[fail] N`。

`scripts/xproc.sh` 的 `classify()` 里，`lvis_cross` 的 rc 现在是**权威判据**；
同时把 `[skip]` 的 grep 挪到了 rc 判据**之后**（原来顺序相反，"打了行首 `[skip]`
却以非 0 退出"会被判成 SKIP）。第二道防线（核对 `child exit` 与 `samples`）保留：
拿旧二进制来跑时它仍然能判红，实测见 §5.7(g)。

---

## 5. 人为制造失败：真实输出

方法：**不改仓库代码**，用 `LD_PRELOAD` 垫片改系统调用的返回（或者用一个环境变量
把段名弄非法），跑的就是上面这些二进制。垫片源码见 §7。

### 5.1 环境不满足 → `[skip]` + exit 0（合法跳过）

让 `statvfs("/dev/shm")` 报"只剩 64 KiB"（真实 `/dev/shm` 一个字节都没动）：

```text
$ LD_PRELOAD=/tmp/spdemo/libstatvfs.so build/linux/shm_ring_test
[skip] shm_ring_test: /dev/shm 空间不足（need=25600 free=65536），跳过整个跨进程用例
[skip] shm_ring_test: 本次没有验证任何跨进程行为 -> exit 0（ctest 跳过）
exit=0
```

`borrow_shm_test` / `shm_rtt_test` 同一条路径：

```text
$ LD_PRELOAD=/tmp/spdemo/libstatvfs.so build/linux/borrow_shm_test
[skip] borrow_shm_test: /dev/shm 空间不足（need=4206864 free=65536），跳过整个跨进程用例
[skip] borrow_shm_test: 本次没有验证任何跨进程借用行为 -> exit 0（ctest 跳过）
exit=0

$ LD_PRELOAD=/tmp/spdemo/libstatvfs.so build/linux/shm_rtt_test
[skip] shm_rtt_test: /dev/shm 空间不足（need=26624 free=65536），跳过整个跨进程用例
[skip] shm_rtt_test: 本次没有量到任何 RTT -> exit 0（ctest 跳过）
exit=0
```

注意 `need=` 现在会跟着 reason 一起打出来：读日志的人能立刻判断"差多少"，
而不是看到一句 "less than N bytes free" 却不知道实际剩多少。

### 5.2 空间充足、建段失败 → `[fail]` + exit 1（失败归因）

同一个二进制，让 `shm_open` 对 `keel_shm_test_*` 返回 `EACCES`（空间是 8.37 GB，够）：

```text
$ LD_PRELOAD=/tmp/spdemo/libeacces.so build/linux/shm_ring_test
[fail] shm_ring_test: 建段失败但空间充足（name=keel_shm_test_2048401_2599506095079812 need=25600 free=8378658816 errno=13 Permission denied）
       这不是环境限制：名字冲突/权限/非法名字/代码 bug 都属于“测试没跑起来”
       （errno=0 说明名字在 shm_open 之前就被判非法：空名 / 含 NUL / 超过 NAME_MAX）
exit=1

$ LD_PRELOAD=/tmp/spdemo/libeacces.so build/linux/borrow_shm_test
[fail] borrow_shm_test: 建段失败但空间充足（name=keel_borrow_2048402_2599506097342743.ring need=4206848 free=8378658816 errno=13 Permission denied）
       这不是环境限制：…
       （errno=0 说明名字在 shm_open 之前就被判非法：空名 / 含 NUL / 超过 NAME_MAX）
exit=1

$ LD_PRELOAD=/tmp/spdemo/libeacces.so build/linux/shm_rtt_test
[fail] shm_rtt_test: 建段失败但空间充足（name=keel_rtt_2048403_2599506099866532_req need=13312 free=8378658816 errno=13 Permission denied）
       这不是环境限制：…
       （errno=0 说明名字在 shm_open 之前就被判非法：空名 / 含 NUL / 超过 NAME_MAX）
exit=1
```

**这里要先纠正清单里的一条前提**：三个 shm 测试修之前的 `Create` 失败分支
**确实返回 2（非 0）**，不是 `return 0`；真正"return 0"的错误分支只有
`/dev/shm` 空间不足那一条（§5.1，且按约定它本来就该是 skip）。所以这三处不是
"建段失败被当成通过"，而是：

1. **跳过不可见**：只有一行 `[skip] … less than N bytes free`，没有实际剩余空间、
   没有"本次没有验证任何跨进程行为"的结论，和"真的跑过了"在日志里长得一样；
2. **失败不可归因**：`[parent] create failed` 既不说 errno 也不说剩余空间。
   于是"别的 agent 刚把 /dev/shm 填满导致的 ENOSPC"会被当成硬错误（假红），
   而"名字冲突 / 权限 / 越界名字"没有任何线索（难查）。

修完之后 `Create` 失败只有三种结果：`[skip]`（量到空间确实不够 / `ENOSPC`）、
`[fail]`（其余一切，带 name/need/free/errno）、或成功。§5.2 的 `EACCES` 实验
就是"空间够、建不出来"这一支：它**现在**打印 `[fail] … errno=13 Permission denied`
并 exit 1，而且明确写着"这不是环境限制"。

### 5.3 不借助垫片的最小复现：把段名弄非法

`tests/xproc_tag.h` 的 `KEEL_XPROC_TAG` 会把标签拼进段名；标签长到超过
`NAME_MAX`(255) 时 `ShmSegment::Create` 在 `shm_open` 之前就拒绝（`errno` 不变）：

```text
$ TAG=$(head -c 300 /dev/zero | tr '\0' 'x'); KEEL_XPROC_TAG="$TAG" build/linux/shm_ring_test
[fail] shm_ring_test: 建段失败但空间充足（name=keel_shm_test_2048407_2599506105539841.xxxx… need=25600 free=8378658816 errno=0 Success）
       这不是环境限制：名字冲突/权限/非法名字/代码 bug 都属于“测试没跑起来”
       （errno=0 说明名字在 shm_open 之前就被判非法：空名 / 含 NUL / 超过 NAME_MAX）
exit=1
```

这条不需要任何工具链配合，最适合放进复现清单。

### 5.4 `lvis_sweep`：两种"读者没就绪"分开了

(a) 读者进程在就绪前**退出**（`sched_setaffinity` 被垫片改成 `EINVAL`，
`RunReader` 返回 10）：

```text
spin/diff/1ms                   [fail] 读者进程在就绪前退出 rc=10（测试没跑起来）
  [fail] 退出码含义见 RunReader：10=绑核失败 11=环初始化失败 12=AttachReader 失败
sem/diff/1ms                    [fail] 读者进程在就绪前退出 rc=10（测试没跑起来）
...
[summary] lvis_sweep plan=smoke: case 总数 4，产生测量 0，[skip] 0，[fail] 4
  spin/diff/1ms：[fail] 读者进程在就绪前退出 rc=10
  sem/diff/1ms：[fail] 读者进程在就绪前退出 rc=10
  hybrid/diff/1ms/b50：[fail] 读者进程在就绪前退出 rc=10
  phase/diff/1ms/b50：[fail] 读者进程在就绪前退出 rc=10
[fail] lvis_sweep: 4 个 case 没跑起来或判据不成立 -> exit 1
exit=1
```

(b) 读者**仍存活**、只是 500 ms 内没拿到 CPU（`sched_setaffinity` 垫片里先睡 2 s）：

```text
spin/diff/1ms                   [skip] 读者 500 ms 内没就绪（子进程仍存活：环境没给它 CPU）
sem/diff/1ms                    [skip] 读者 500 ms 内没就绪（子进程仍存活：环境没给它 CPU）
hybrid/diff/1ms/b50             [skip] 读者 500 ms 内没就绪（子进程仍存活：环境没给它 CPU）
phase/diff/1ms/b50              [skip] 读者 500 ms 内没就绪（子进程仍存活：环境没给它 CPU）

[summary] lvis_sweep plan=smoke: case 总数 4，产生测量 0，[skip] 4，[fail] 0
  spin/diff/1ms：[skip] 读者 500 ms 内没就绪（环境没给它 CPU）
  ...
[skip] 全部 4 个 case 都因环境跳过：本次没有产生任何测量 -> exit 0
exit=0
```

修之前这两个场景都是：打印一行 `[skip] reader never became ready` + exit 0，
`main` 无条件 `return 0`。

### 5.5 `fault_matrix_test`：skip 进结论行

F09 的跳过依赖"这台机器分辨不出饱和对调度迟到的影响"，不容易稳定制造。
验证用的是**只把环境判据强制成 false 的临时副本**（`timing_resolvable = false`，
编译产物 `/tmp/spdemo/fault_matrix_skip`，验证完源码立刻还原并重新编译；
除这一行外和仓库代码逐字节相同）：

```text
$ /tmp/spdemo/fault_matrix_skip --only F09 --quick
...
13 checks, 0 failures, 0 cases without any observable signal, 1 skipped

[skip] 1 个用例因环境不满足而跳过——这些判据本次**没有被验证**：
  [skip] F09 CPU 饱和：环境分辨不出饱和对调度迟到的影响（饱和期平均迟到 ≤ 2× 空载基线）
         （跳过 ≠ 通过；要判这一条，请在闲置机器上重跑 --only <id>）

[skip] 全部 1 个 case 都因环境跳过：本次没有验证任何故障注入判据 -> exit 0
exit=0
```

跳过一条、其余照跑（这正是以前"整体 PASS 但没人知道 F09 没验证"的场景）：

```text
$ /tmp/spdemo/fault_matrix_skip --quick
18745 checks, 0 failures, 0 cases without any observable signal, 1 skipped
[skip] 1 个用例因环境不满足而跳过——这些判据本次**没有被验证**：
  [skip] F09 CPU 饱和：环境分辨不出饱和对调度迟到的影响（饱和期平均迟到 ≤ 2× 空载基线）
         （跳过 ≠ 通过；要判这一条，请在闲置机器上重跑 --only <id>）
[pass] fault_matrix_test: 12 个 case 中 11 个跑完（18745 checks, 0 failures），1 skipped（判据本次未验证，见上面的 SKIP 明细）
exit=0
```

正常的全量（这台机器上 F09 能分辨出来，所以 0 skipped）：

```text
$ build/linux/fault_matrix_test --quick
18723 checks, 0 failures, 0 cases without any observable signal, 0 skipped
[pass] fault_matrix_test: 12 个 case 中 12 个跑完（18723 checks, 0 failures）
exit=0
```

`--only` 打错（修之前：`0 checks, 0 failures` + exit 0）：

```text
$ build/linux/fault_matrix_test --only BOGUS
0 checks, 0 failures, 0 cases without any observable signal, 0 skipped
[fail] 没有任何用例被执行（--only 没匹配到任何 Fxx？）-> exit 2
exit=2
```

### 5.6 整树

```text
$ bash scripts/build_linux.sh --clean --jobs 14      # -Werror，零警告
$ ctest --test-dir build/linux --output-on-failure
100% tests passed, 0 tests failed out of 72
Total Test time (real) = 257.37 sec

$ ctest -R 'shm_ring_test|borrow_shm_test|shm_rtt_test|lvis_sweep|fault_matrix_test'
100% tests passed, 0 tests failed out of 5
```

> 说明：第一次整树 ctest 里 `fault_matrix_test` 红过一次（71/72）。随后
> **单跑 5/5 全绿**、**第二次整树 72/72 全绿**。这次改动只动了汇总/退出码、
> 没有新增任何判据，所以那一次是共享机负载引起的既有计时抖动
> （F09/F10 里有绝对时间断言，见 §8）。失败输出没有保留下来（ctest 的
> `LastTest.log` 被重跑覆盖），这里如实记录，不当作"已修"。

> **交付时的树状态（多人同时改同一棵树，必须按快照读）**：
>
> - `ctest 72/72`（`Total 257.37 s`）是在 2026-12-16 16:47 那个**全树可编译**的快照上
>   得到的；当时 ctest 注册 72 个测试。
> - 之后仓库里别的 agent 又注册了 2 个测试（第一轮交付时 `ctest -N` = **74**；
>   第二轮已是 **76**），并且
>   `include/keel/supervisor.h`（header-only 化）、`tests/supervisor_test.cc`、
>   `tests/plugin_probe.cc`（`keel::cdr::LookupRegisteredType` 改名）陆续进入中间态，
>   整树 `cmake --build` 会停在这些文件上——**与第一轮改动的 6 个文件无关**。
> - 在最终推上去的快照上，第一轮的 5 个目标单独构建（`-Werror`，0 warning、0 error）
>   并运行（该快照的 `.cc` 与本地 md5 逐个核对一致）：
>
> ```text
> $ cmake --build build/linux --target shm_ring_test --target borrow_shm_test \
>       --target shm_rtt_test --target lvis_sweep --target fault_matrix_test
> ... Built target shm_ring_test / borrow_shm_test / shm_rtt_test / lvis_sweep / fault_matrix_test
> $ ctest -R 'shm_ring_test|borrow_shm_test|shm_rtt_test|lvis_sweep|fault_matrix_test'
> 100% tests passed, 0 tests failed out of 5
> ```
>
> 等那三处中间态改完，整树应恢复全绿（当时预期 74/74）；第一轮没有触碰它们。
> 第二轮（2026-12-17）整树实测 **76/76**（§5.7(h)）。

### 5.7 `lvis_test --cross`：三态与修复前后的真实输出

验证机：Linux x86-64，16 核，GCC 13.3.0，`-O2 -Wall -Wextra -Werror`；树是
2026-12-17 推到 `/tmp/keel-lc3` 的快照（旧二进制见 (b)）。

**(a) 正常：真的量到了 → exit 0**（5 s / 5000 个样本）

```text
$ build/linux/lvis_test --cross 5
=== M-LAT-02  cross-process, 64 B, 1 kHz ===
samples   : 5000 requested 5000 (catalog min 600000)
p50       :    4.897 us
p90       :    5.394 us
p99       :   12.081 us   target <= 15.000 us  -> PASS
torn / evicted: 0 / 0
child exit: 0
  [pass] M-LAT-02: 5000 个样本，torn=0，读者进程正常退出

[summary] lvis_test plan=cross: case 总数 1，产生测量 1，[skip] 0，[fail] 0
[pass] lvis_test --cross: 1 个 case 中 1 个产生测量（0 个因环境跳过，0 个失败）
exit=0
```

**(b) `--only BOGUS`：修之前 exit 0，修之后 exit 2**

修之前的二进制就是 §6.1 原先引用的那份（`int main` 在 `:313`，325 行，
md5 `b80f6ff3aa780693a5361c8f07917f17`；本地留档 `build/lc3demo/lvis_sp.cc`，
远端 `/tmp/keel-sp/tests/lvis_test.cc`），按原样重编译。`--cross --only BOGUS`
把 `--only` 解析成 0 秒；子进程 `count == 0` 时 attach/detach 在同一毫秒内完成，
父进程的 1 ms 轮询看不到它，于是 10 s 后打印一句就 `return`：

```text
$ lvis_test_old --cross --only BOGUS      # 连跑 3 次，结果一致
child never attached
exit=0
```

更早的 10947 字节快照（`build/ssh/keel-svcs.tgz`，md5
`2183e5ce1ab99e8bd2c930d19fd5f03e`）则走到另一条同样 exit 0 的路径
（`samples : 0 requested 0` + p99=0 "PASS"）——两个快照都是"没量到任何东西，
但退出码是 0"。修之后：

```text
$ build/linux/lvis_test --cross --only BOGUS
[fail] 没有任何 case 被执行：--only "BOGUS" 没有匹配到任何 case
       可用 case（1 个）: mlat02
       用法: lvis_test --cross [秒数] [--only <case>]
[fail] lvis_test --cross: 0 个 case 被执行 -> exit 2
exit=2
```

同一套参数检查还覆盖：`--cross 0`（"无法解析秒数"）、`--cross --bogus`
（"未知参数"）、`--only` 后跟空串，全部 exit 2。

**(c) 子进程崩了 → exit 1**

`LD_PRELOAD` 里让 `posix_spawn` 成功返回后立刻 `SIGKILL` 子进程（垫片源码见 §7）：

```text
$ LD_PRELOAD=/tmp/lc3demo/libkillchild.so build/linux/lvis_test --cross 2
  [fail] M-LAT-02: 读者进程在 attach 之前就退出了（exit=-1）：测试没跑起来

[summary] lvis_test plan=cross: case 总数 1，产生测量 0，[skip] 0，[fail] 1
[fail] lvis_test --cross: 1 个 case 没跑起来或判据不成立 -> exit 1
exit=1
```

**(d) 空间充足但建段失败 → exit 1**（`shm_open("keel_lvis_*")` 返回 `EACCES`）

```text
$ LD_PRELOAD=/tmp/lc3demo/libeacces.so build/linux/lvis_test --cross 1
  [fail] M-LAT-02: 建 ring 段失败但空间充足（name=keel_lvis_2224631_2662653745283711.ring need=45056 free=8378355712 errno=13 Permission denied）
         这不是环境限制：名字冲突/权限/非法名字/代码 bug 都属于测试没跑起来

[summary] lvis_test plan=cross: case 总数 1，产生测量 0，[skip] 0，[fail] 1
[fail] lvis_test --cross: 1 个 case 没跑起来或判据不成立 -> exit 1
exit=1
```

同一个垫片跑旧二进制：只打印 `create failed`，**exit 0**——正是本次要消掉的静默通过。

**(e) 环境不满足 → `[skip]` + exit 0**

让 `statvfs("/dev/shm")` 报只剩 64 KiB（真实 `/dev/shm` 一个字节都没动）：

```text
$ LD_PRELOAD=/tmp/lc3demo/libstatvfs.so build/linux/lvis_test --cross 1
  [skip] M-LAT-02: /dev/shm 空间不足（need=3245056 free=65536），跳过整个跨进程用例

[summary] lvis_test plan=cross: case 总数 1，产生测量 0，[skip] 1，[fail] 0
[skip] 全部 1 个 case 都因环境跳过：本次没有量到任何跨进程延迟 -> exit 0
exit=0
```

**(f) case 表为空 → exit 2**（只把 `kCrossCaseCount` 改成 0 的临时副本；验证
"没有 case"和"`--only` 没匹配到"分开报）

```text
$ lvis_empty --cross 1
[fail] 没有任何 case 被执行：跨进程 case 表为空（tests/lvis_test.cc 的 kCrossCases）-> exit 2
exit=2
```

**(g) `scripts/xproc.sh` 确实消费退出码**

真二进制跑一轮（`--cases lvis_cross --reps 1 --lvis-seconds 2`）：

```text
[normal ] lvis_cross   #1 PASS      2008ms torn=0    shm:2->2 leak=0
lvis_cross   1/1     no      0      0        2008      0        PASS
XP_SUMMARY runs=1 fail=0 skip=0 flaky=0 torn=0 leak=0 rc=0
exit=0
```

用假二进制（只替换 `/tmp/lc3fake/lvis_test`）逐条验证分类：

```text
fake exit 0 + 行首 [skip] 全部…       -> SKIP，XP_SUMMARY … fail=0 skip=1 rc=0
fake exit 1                           -> FAIL，XP_SUMMARY … fail=1 skip=0 rc=1
fake exit 2                           -> FAIL，XP_SUMMARY … fail=1 skip=0 rc=1
fake 行首 [skip] 但 exit 1            -> FAIL（rc 判据在 [skip] 之前；改顺序前是 SKIP）
旧二进制 + EACCES（rc 0，无 samples）  -> FAIL（第二道防线：child exit 缺失 / samples=0）
```

**(h) 整树**：`bash scripts/build_linux.sh --clean --jobs 14`（`-Werror` 零警告）+
全量 `ctest` = **76/76 通过**（10:17 快照，`Total Test time (real) = 259.16 sec`）。
并发 agent 之后又注册了 2 个测试（`rtps_test` 等），最终树重跑 = **78/78 通过**
（261.12 sec，构建日志 0 个 `warning:`）。

---

## 6. 全仓还有哪些同类隐患

扫描方法：`grep -n 'return 0;' tests/*.cc`，看**错误分支**（`if (!x)` / `failed` /
`[skip]` 之后）里的 `return 0`；再看 `main` 的返回值是否真的包含它。2026-12-17
按当前树重扫了一遍（下面的行号是当前行号；把 `lvis_test --cross` 从 §6.1 移到了
§6.3）。结论：

### 6.1 同一类（整条判据跳过了，退出码仍是 0）

| 位置 | 现在会怎样 | 建议 |
|---|---|---|
| `tests/loan_test.cc:306` | `TestBenefit` 的 4 个尺寸里任一 `Publisher::Create` 失败 → `[skip] 建段失败` + `continue`；`main` 只看 `g_failures` → exit 0 | 计数 + 结论行写 N skipped；建段失败若是空间不足也应先量空间 |
| `tests/coalesce_test.cc:306-308` + `:437` | 单核绑不上 → `pin_ok=false` → 4 个回归场景全部 `continue`，`ok` 仍为 true → exit 0（只有 `[check] … skipped` 一行） | 跳过场景数进结论行；全部跳过时打 `[skip] 全部…` |
| `tests/capi_param_test.cc:940-952` | `TestPureCCompile`：找不到仓库根 / 没有 C 编译器 / 临时文件建不出来 → `[skip]` + return；`main` exit 0，无计数 | 计数；至少汇总行写 N skipped |
| `tests/scheduler_test.cc:175,281,304` | 子测试 `[2] 并发性`、`[4] 绑核` 在核不足 / cgroup 拒绝绑核时整体 `return`；`main` 只看 `g_failures` | 同上（这三个子测试如果全跳，等于"调度器并发/绑核判据一次都没验证"） |
| `tests/scaling_test.cc:173` | 核数不够的读者数档位 `continue`，最终判决只由跑过的档位决定 | 记录跳过档位并在结论行提示"扫描不完整" |
| `tests/clock_test.cc:184` | 平台分辨率 > 1 ms 时跳过"严格断言"（`CHECK(resolution <= kMs)`），仍 exit 0 | 计数；或在结论行注明"严格分辨率判据未验证" |
| `tests/let_test.cc:916` | 上游线程推进不足 → `[skip]` + return，跳过的是 immediate 对照 | 计数（对照缺失时统计结论强度不同） |

### 6.2 同一类但更轻（计数了，但判决行不说）

| 位置 | 现状 |
|---|---|
| `tests/deploy_cores_test.cc:929-933` | 打印 `检查 N 项，失败 N 项，跳过 N 项`，然后 `if (g_failures == 0) { "ALL PASS"; return 0; }`——判决行不写跳过数。全部跳过时就是"0 项检查的 ALL PASS" |
| `tests/sched_attr_test.cc:800-804` | 同上 |
| `tests/fault_matrix_test.cc:3311`（`ScanResidualShm`） | `opendir("/dev/shm")` 失败时返回 0（= 没有残留）。扫不到 ≠ 没残留，应报错（本轮只修了 F09 skip 的计数，这一处没动） |

### 6.3 不算隐患（已正确区分）

`lat_1mb.cc`（`hard_fail` vs `na_reason`，0/1/3 三态）、`jit_w5.cc`（`--gate`
的 `[PASS]/[skip]/[FAIL]`）、`rt_test.cc` / `phase_test.cc` / `sched_attr_test.cc` /
`ring_stress.cc` 的 `[skip]`：都是"能力不可用"而不是"错误分支里 return 0"。
其中 `ring_stress.cc:435,453` 的两条 `[skip]` 是**子判据**没被触发（场景仍按其它
判据 PASS），影响面比 §6.1 小，但严格说也应计数。
第二轮修完的 `lvis_test --cross` 也属于这一类：单个 case 的 3 = N/A 只在预先
声明的环境门限上返回，顶层仍汇总成 0/1/2（§4.6 / §5.7）。

---

## 7. 复现实验（含垫片源码）

远端配方（`scripts/remote.ps1` **未改动**；第一轮用 `/tmp/keel-sp`，第二轮用
`/tmp/keel-lc3`）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-sp -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-sp -InRepo -Command "bash scripts/build_linux.sh --clean --jobs 14"
```

垫片（`/tmp/spdemo/*.so`，只在演示进程里生效，不影响真实 `/dev/shm`）：

```c
/* libstatvfs.so：让 /dev/shm 看起来只剩 64 KiB → 验证 [skip] 分支 */
int statvfs(const char* path, struct statvfs* buf) {
    static int (*real)(const char*, struct statvfs*);
    if (!real) real = dlsym(RTLD_NEXT, "statvfs");
    int rc = real(path, buf);
    if (rc == 0 && strcmp(path, "/dev/shm") == 0)
        buf->f_bavail = 64u * 1024u / (buf->f_frsize ? buf->f_frsize : buf->f_bsize);
    return rc;
}

/* libeacces.so：空间充足但建段被拒（EACCES）→ 验证 [fail] 分支 */
int shm_open(const char* name, int oflag, mode_t mode) {
    static int (*real)(const char*, int, mode_t);
    if (!real) real = dlsym(RTLD_NEXT, "shm_open");
    if (name && (strncmp(name, "/keel_shm_test_", 15) == 0 ||
                 strncmp(name, "/keel_borrow_", 13) == 0 ||
                 strncmp(name, "/keel_rtt_", 10) == 0)) {
        errno = EACCES;
        return -1;
    }
    return real(name, oflag, mode);
}

/* libpin.so：sched_setaffinity 永远 EINVAL → 读者 rc=10 退出（验证 lvis_sweep 的 [fail]） */
int sched_setaffinity(pid_t pid, size_t n, const cpu_set_t* mask) {
    errno = EINVAL;
    return -1;
}

/* libdelay.so：sched_setaffinity 先睡 2 s → 读者"存活但 500 ms 没就绪"（验证全部 [skip]） */
int sched_setaffinity(pid_t pid, size_t n, const cpu_set_t* mask) {
    static int (*real)(pid_t, size_t, const cpu_set_t*);
    if (!real) real = dlsym(RTLD_NEXT, "sched_setaffinity");
    sleep(2);
    return real(pid, n, mask);
}

/* libkillchild.so：posix_spawn 成功后立刻 SIGKILL 子进程 → 验证 lvis_test --cross
 * 在"子进程崩了"时 exit 1（§5.7(c)） */
int posix_spawn(pid_t* pid, const char* path, const posix_spawn_file_actions_t* fa,
                const posix_spawnattr_t* attr, char* const argv[], char* const envp[]) {
    static int (*real)(pid_t*, const char*, const posix_spawn_file_actions_t*,
                       const posix_spawnattr_t*, char* const[], char* const[]);
    if (!real) real = dlsym(RTLD_NEXT, "posix_spawn");
    int rc = real(pid, path, fa, attr, argv, envp);
    if (rc == 0 && pid) kill(*pid, SIGKILL);
    return rc;
}

/* libeacces.so 的 lvis 版：只拦 keel_lvis_* → 验证"空间够但建不出段"是 [fail]
 * 而不是 [skip]（§5.7(d)） */
int shm_open(const char* name, int oflag, mode_t mode) {
    static int (*real)(const char*, int, mode_t);
    if (!real) real = dlsym(RTLD_NEXT, "shm_open");
    if (name && strstr(name, "keel_lvis_")) {
        errno = EACCES;
        return -1;
    }
    return real(name, oflag, mode);
}
```

编译：`gcc -shared -fPIC -O2 -o libX.so X.c -ldl`。lvis_sweep 的两条用
`LD_PRELOAD=… build/linux/lvis_sweep --plan smoke` 即可。`xproc.sh` 的分类实验用
五个假二进制（`/tmp/lc3fake/lvis_test`）：exit 0 + 行首 `[skip]`、exit 1、exit 2、
行首 `[skip]` 但 exit 1、旧二进制 + `libeacces.so`（见 §5.7(g)）。

---

## 8. 边界、没做的事、可选后续

- **ctest 上层仍然显示 `Passed`**：`[skip]` 约定是 exit 0（与 `lat_1mb --plan smoke`、
  `jit_w5 --gate` 一致），所以 ctest 汇总里它还是绿的。要让它显示 `***Skipped`，
  CMake 有 `SKIP_RETURN_CODE`（例如 77）：本轮的约定是 lead 指定的 exit 0，
  没有改；如果以后想让 ctest 自己区分，只改 `CMakeLists.txt` 的
  `set_tests_properties(... PROPERTIES SKIP_RETURN_CODE 77)` 加各测试的跳过返回值，
  判据不用动。
- **`shm_rtt_test` 子进程中途死亡会挂到 ctest timeout**：父进程的 ack 等待循环没有
  超时（`ReadStatus::kEmpty` 时无限 `yield`）。它不会静默通过（timeout 是非 0），
  但会浪费 300 s。这是"没跑"的另一种表现，本轮没动（改它要引入新的超时判据）。
- **`fault_matrix_test` 的 F09 / F10 有绝对时间断言**：F09 的"饱和期迟到 > 2× 基线"
  已经在不可分辨时 skip，但 F10 的 10 s 分区、200 ms 心跳阈值在整机重载时仍可能红
  （§5.6 记录过一次）。这类抖动是既有行为，不是本次改动引入的。
- **没有改 `scripts/remote.ps1` / `remote.sh`**，也没有新增测试文件；
  三个 shm 测试共用的小工具是各自文件内的匿名命名空间实现（不新增头文件）。
  `scripts/xproc.sh` 只改了 `classify()` 的判据顺序（rc 先于 `[skip]`），
  没有改用例列表 / 超时 / 敌意环境矩阵。
- **整树可编译性依赖别人的改动**：交付时 `tests/supervisor_test.cc`（`TickUntil`）
  与 `tests/plugin_probe.cc`（`keel::cdr::LookupRegisteredType`）正处于别的 agent
  的中间态，整树构建会红；第一轮的 5 个目标单独构建零警告、5/5 通过（§5.6）。
  第二轮（2026-12-17）整树已恢复全绿：`lvis_test` 和另外 75 个测试一起构建
  （`-Werror` 零警告）并跑完 **76/76**；并发 agent 又注册 2 个后，最终树
  **78/78**（§5.7(h)）。
- `docs/53`（aarch64 全量验证）里的表格不区分"跑过"与"跳过"；那份数据里的
  `shm_ring_test 0.01 s` 现在可以用 `[pass]` / `[skip]` 行区分了，本轮没有回填。
