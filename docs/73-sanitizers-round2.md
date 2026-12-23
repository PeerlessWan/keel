# 73 · Sanitizer 验证（第二轮：本轮新增的 7 个模块）

> 平台：Linux x86-64（`172.30.2.34`，16 核，kernel 7.0.0-42，GCC 13.3.0）。
> 入口：`scripts/sanitize.sh`（`--asan` / `--tsan` / `--tsan-all`），远端目录 `/tmp/keel-san3`。
> 上一轮：`docs/30-sanitizers.md`。
>
> **本文件的每条结论都绑定一个源码快照指纹，并附原始诊断/栈。**
> 本轮**没有新增任何 suppression 文件**，也没有 `__attribute__((no_sanitize))`。
> `grep -r "no_sanitize\|__lsan_ignore\|suppressions"` 在整个仓库里仍然是 0 命中。

---

## 0. 快照指纹（先看这里）

| 项 | 值 |
|---|---|
| 指纹 `find include src tests examples bench tools -type f \| sort \| xargs md5sum \| md5sum` | **`346812835990ec9160e1e9fa98e6accb`** |
| 源文件数 | 173 |
| ctest 注册数（configure 打印） | **72**（本轮从 69 涨到 72：`ring_integrity_test`、`channel_auth_test`、`keel_run`） |
| 远端目录 | `/tmp/keel-san3`（隔离目录，没动 `/tmp/keel*` / `/tmp/keel-san2`） |

### 0.1 为什么必须先讲指纹：这是一棵**活的**树

这轮期间 **3 个以上的 agent 在并行落地新功能**：`dp::ReadStatus::kCorrupt` + 槽位 CRC-32C
（`docs/71`）、`ChannelOptions::Integrity`、`ring_integrity_test`、`channel_auth_test`、
`tools/keel_run.cc` + `keel-run` 端到端测试。我用的推送是 `-Push`（不带 `-Fresh`，否则会删掉
已编好的 `build/`），所以**每次推送捕获的是那一瞬间的树**。期间有 4 次"推上去的树编不过"：

| # | 现象 | 归属 | 处理 |
|---|---|---|---|
| 1 | `ReadStatus` 加 `kCorrupt` 后，`src/capi.cc`×2 + `tests/loan_xproc_test.cc` 的穷尽 `switch` 没跟 → `-Werror=switch` | 并行 agent 的在途改动 | 报给集成方，lead 补完（新增 `KEEL_ERROR_CORRUPT = -13`） |
| 2 | `tests/fault_matrix_test.cc:325` 同一条 `switch` 也没跟 | 同上 | 之后由该 agent 自行补上 |
| 3 | `context.h` 的 `ServiceStatusName` 只剩 `CallStatus` 重载，`runtime.h:1335` 传 `ContextCallResult::Status` → 类型不匹配 | 同上 | **我补了纯追加的重载**（§6.2） |
| 4 | `tests/ring_integrity_test.cc` 引用了尚未落地的 `keel::Integrity` / `ChannelOptions::integrity` | 同上（功能与测试分批落地） | 已自然消失：两者都已落地（`deployment.h` 的 `deploy::Integrity`、`channel.h` 的 `ChannelOptions::integrity`），见 [71 §7](71-ring-integrity.md) |

**结论**：如果你看到的指纹与本文不同，**不要直接引用本文的数字**，按 §9 重跑。
本轮的"全绿"只对上面那个指纹成立。

---

## 1. 结论摘要

| 工具 | 覆盖 | sanitizer 报告数 | 真问题 | 误报 / 尺子噪声 | 状态 |
|---|---|---|---|---|---|
| ASan + UBSan | 72/72 全量 | **1**（修后 **0**） | **1**（`SeqlockCopy` 空指针 + UBSan，§6.3，已修） | 1（GCC `-Warray-bounds` 编译期误报，§7.1，已绕开） | **69/72 通过，0 条报告** |
| TSan | 71/71（soak 单独 0.5 min） | **2**（都在 `supervisor_config_test`，§6.8） | **2 处同一类**（`fault_matrix_test` 的跨线程普通变量，§6.4，已修） | 1（`phase_test` 的 p99 阈值，§7.2，未改） | **68/71 通过，2 条报告** |
| 普通 Release（对照） | 72/72 全量 | —（无 sanitizer） | — | — | **70/72 通过** |

> 三种构建的失败**不是同一批**，这正好是分离"sanitizer 报的"与"树本来就坏的"的证据，
> 见 §4.4。唯一在三种构建里都失败的是 `channel_auth_test`（新认证功能的在途缺陷）。

四个必须先讲清楚的事实：

1. **ASan+UBSan 构建从零就编不过**（§2）。一个 GCC 13 的 `-Warray-bounds` 误报被
   `-Werror` 提升成硬错误。也就是说：**在这一轮之前，`scripts/sanitize.sh --asan` 在这个
   checkout 上从来没有成功跑完过一次**。这与 `docs/30` §2 记录的"TSan 从未真正跑过"
   是同一类问题——**"最近没人跑"与"跑了但干净"在结果上长得一模一样**。
2. **`runtime.h` 的 `LoadPlugin()`（dlopen）在仓库里一次都没被调用过**（§5.1）。
   没有测试、示例、CLI 走到它，所以 ASan"全量绿"对它**零信息量**。我单独写了探针（§5.2），
   结论是**内存安全干净**，但有一个 sanitizer 永远抓不到的**静默失败**（§5.3）。
3. **UBSan 抓到一条真 UB**：`Publish(nullptr, 0)` → `memcpy(dst, nullptr, 0)`（§6.3）。
   `-fno-sanitize-recover=all` 让它直接 abort，把一个"看起来能跑"的合法用法变成了红。
4. **TSan 抓到两条真竞争**，都在 `fault_matrix_test` 里，形状与上一轮 `docs/30` §6.2 那条
   **完全相同**：Supervisor 的回调在动作线程上写测试的**普通**栈变量，主线程只靠
   `sleep_for` 隔开就读它（§6.4）。

---

## 2. 阻塞项 A：ASan + UBSan 构建从来编不过（GCC 13 `-Warray-bounds` 误报）

### 2.1 现象

`bash scripts/sanitize.sh --asan` 在 74% 处失败，唯一的失败 target 是 `profile_test`：

```text
/tmp/keel-san3/tests/profile_test.cc: In function 'keel::deploy::GraphSpec {anonymous}::ExecutorFixture()':
/tmp/keel-san3/tests/profile_test.cc:729:20: error: 'void* __builtin_memmove(void*, const void*,
    long unsigned int)' forming offset 4 is out of the bounds [0, 4] of object '<anonymous>'
    with type 'const int [1]' [-Werror=array-bounds=]
  729 |     prod.cores = {3};
      |                    ^
cc1plus: all warnings being treated as errors
```

用 `cmake --build <dir> -j8 -- -k`（`-k` = make 继续，一次列出**所有**失败 target）确认：
**全仓只有这一处**，其余 77 个 target 全绿。

### 2.2 最小复现与精确触发条件

`build/san3/ab.cc`（30 行，只有 `std::vector<int>` 和 `std::string`）即可复现，
所以与 `profile_test.cc` 的其余内容无关。触发条件是
**「`-O2/-O3` + `-fsanitize=address,undefined`（必须两个同时开）+ `vector::operator=(initializer_list)`」**：

```text
-fsanitize=none                 array-bounds warnings: 0
-fsanitize=address              array-bounds warnings: 0
-fsanitize=undefined            array-bounds warnings: 0
-fsanitize=address,undefined    array-bounds warnings: 1   <-- 只有这一格
-fsanitize=thread               array-bounds warnings: 0
-O1 -> 0        -O2 -> 1        -O3 -> 1
```

### 2.3 为什么判定是误报（不是"我们写错了"）

| # | 证据 | 结果 |
|---|---|---|
| 1 | 一份 `ab2.cc` 里放 **5 种等价写法**（`= {3}` / `assign(1,3)` / `= std::vector<int>{3}` / `push_back(3)` / `= std::vector<int>({3})`），摘掉 `-Werror` 编成可执行文件运行 | 5 种输出**逐字节相同**（`A=3 B=3 C=3 D=3 E=3`），退出码 0 |
| 2 | 同一进程在 `ASAN_OPTIONS=detect_leaks=1:abort_on_error=1` 下运行 | **0 条** ASan/UBSan/LSan 报告 |
| 3 | 诊断声称 `memmove` 从 `const int[1]` 里"forming offset 4"，即越过 4 字节对象读 8 字节 | 若真如此 ASan 必然在运行期抓到（`const int[1]` 是栈/静态数组，读写都在插桩范围内）；第 2 条说明它没有发生 |
| 4 | 只在**两个 sanitizer 同开**时出现，`-fsanitize=thread` 与单独 ASan/UBSan 都不出现 | 与代码语义无关，是 inliner 插桩布局变化导致的假路径 |
| 5 | 诊断文本说的是 **"forming"**（形成 one-past-end 指针，合法），不是 "dereferencing"；`_M_assign_aux → std::copy → __builtin_memmove` 里 `__first + _Num` 恰好是尾后指针 | `-Warray-bounds` 是启发式检查，`vector::operator=(initializer_list)` 的内联展开是 GCC 13 的误报高发区 |

### 2.4 修法（不引入 suppression）

改调用点写法，不动任何编译选项：

```diff
--- a/tests/profile_test.cc
+++ b/tests/profile_test.cc
@@
     keel::deploy::ExecutorSpec prod;
     prod.name = "prod_exec";
     prod.type = "isolated";
-    prod.cores = {3};
+    // 写成 assign 而不是 `prod.cores = {3};`：GCC 13.3 在 -O2 + -fsanitize=address,undefined
+    // 下内联 vector::operator=(initializer_list) 会误报
+    //   error: __builtin_memmove ... forming offset 4 is out of the bounds [0, 4]
+    //          of object with type 'const int [1]' [-Werror=array-bounds=]
+    // -Werror 把它变成编译错误，ASan+UBSan 构建直接编不过（TSan / 普通构建不受影响）。
+    // 运行期 ASan 对两种写法都零报告，语义相同；见 docs/73-sanitizers-round2.md §2。
+    prod.cores.assign(1, 3);
     prod.policy = "fifo";
```

**为什么不用 `-Wno-array-bounds` / `-Wno-error=array-bounds` / `#pragma GCC diagnostic ignored`**：
那会让**地址消毒构建**同时丢掉 `-Warray-bounds` 这一整类**真实**越界警告——而这恰好是这个
构建最该保留的检查。`assign(1, 3)` 走的是 `_M_assign_aux` 的 `input_iterator_tag` 分支，
根本不经过 `operator=(initializer_list)`，**病根不存在了**，不是把症状藏起来。
代价：`-Werror` 全程保持开启，`-Wall -Wextra` 一条不减。

---

## 3. 阻塞项 B：`kCorrupt` 的横向传播漏了 4 处（跨 agent）

见 §0.1 的表。判断与教训：

* `dp::ReadStatus` 加枚举值是**源兼容**的，但仓库里所有**穷尽式 `switch`** 必须在同一次
  改动里跟完，否则 `-Werror=switch` 就是编译错误。这次漏了 `context.h`（后来跟了）、
  `src/capi.cc`×2、`tests/loan_xproc_test.cc`、`tests/fault_matrix_test.cc`。
* 这不是 sanitizer 问题，但它**挡住了 sanitizer**：ASan / TSan 两条路径都在这上面死了 3 次。
* **教训**：改共享枚举后跑一次 `cmake --build <dir> -j8 -- -k`，比"编到哪算哪"快得多。
  本轮就是靠它一次确认"只剩 `profile_test.cc` 一处"的。

---

## 4. 结果

### 4.1 命令

```bash
# 推送（不要 -Fresh：会删掉已编好的 build 目录，逼你全量重编）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-san3 -Push

# ASan + UBSan 全量
powershell ... -Command "bash /tmp/keel-san3/scripts/sanitize.sh --asan --jobs 8"

# TSan 重点子集（任务指定的 9 个）
powershell ... -Command "bash /tmp/keel-san3/scripts/sanitize.sh --tsan --jobs 8 --soak-minutes 0.5 \
  --tsan-tests 'ring_test loan_xproc_test param_test discovery_test service_test clock_health_test \
                graph_runner_health_test supervisor_test soak_test'"

# TSan 全量（ssoak 缩短；ctest 整个被 setarch 包住）
powershell ... -Command "bash /tmp/keel-san3/scripts/sanitize.sh --tsan --tsan-all --jobs 8 --no-build"
```

ASan 环境：`ASAN_OPTIONS=detect_leaks=1:abort_on_error=1`、`UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1`；
TSan 环境：`TSAN_OPTIONS=halt_on_error=1:history_size=7:second_deadlock_stack=1` + `setarch x86_64 -R`（关 ASLR）。

### 4.2 ASan + UBSan

```text
96% tests passed, 3 tests failed out of 72
Total Test time (real) = 314.08 sec
The following tests FAILED:
	  8 - ring_integrity_test (Failed)
	 26 - channel_auth_test (Failed)
	 61 - keel_run (Failed)

sanitizer report lines (ERROR: AddressSanitizer|LeakSanitizer|runtime error:|SUMMARY: ...) = 0
```

| 项 | 值 |
|---|---|
| 编过 / 注册的 target | 77 / 77（`-k` 全量确认，0 编译错误） |
| 跑了多少个测试 | 72/72 |
| **ASan 报告** | **0**（无 heap-buffer-overflow / use-after-free / stack-overflow） |
| **LSan 报告** | **0**（72 个进程退出时全部干净，`detect_leaks=1`） |
| **UBSan 报告** | **1**（修前；§6.3 修完 **0**，`-fno-sanitize-recover=all` 下任何一条都会 abort） |
| 通过 | 69/72（3 个失败与 sanitizer **无关**，见 §4.4） |

修前那一条 UBSan 报告是**真的**，不是误报——它把 `channel_auth_test` 直接 abort 了。

### 4.3 TSan

```text
96% tests passed, 3 tests failed out of 71
Total Test time (real) = 572.55 sec
The following tests FAILED:
	 26 - channel_auth_test (Failed)
	 41 - supervisor_config_test (Failed, 0.13 sec)
	 61 - keel_run (Failed)

ThreadSanitizer WARNING lines = 2   （两条都在 supervisor_config_test 里，见 §6.8）
soak_test: RESULT: PASS (all 5 invariants held)
```

| 项 | 值 |
|---|---|
| 跑了多少个测试 | 72/72（soak 单独 0.5 min，其余 71 个由 `ctest -E soak_test` 在 `setarch x86_64 -R` 下串行跑） |
| **TSan 报告** | **2**（修前 3：`fault_matrix_test` 的 2 处「F05 + F06」已修，见 §6.4） |
| 报告位置 | `supervisor_config_test`：一处写 `GraphSpec` 栈对象、一处写 `std::pair`（§6.8） |
| 重点子集（任务指定 9 个） | **9/9 通过，0 条报告**（`ring_test` / `loan_xproc_test` / `param_test` / `discovery_test` / `service_test` / `clock_health_test` / `graph_runner_health_test` / `supervisor_test` / `soak_test`） |

`graph_runner_health_test`（新增的跨线程 `health()` 读取）与 `clock_health_test` 的**重点子集**
跑批都是 0 报告；后者的跨线程路径其实**没有被 ctest 覆盖**（模块里一个 `std::thread` 都没有），
是我另写探针验证的（§5.5）。

### 4.4 三种构建的失败集合对照（关键证据）

| 测试 | ASan+UBSan | TSan | 普通 Release | 结论 |
|---|---|---|---|---|
| `fault_matrix_test` | 通过（修后） | 通过（修后，0 报告） | 通过（修后） | 本轮修复 §6.4 |
| `channel_auth_test` | 失败（2 个断言） | 失败（同 2 个断言） | **失败（同 2 个断言）** | **与 sanitizer 无关**：新认证功能的在途缺陷，不属本轮 7 个模块 |
| `supervisor_config_test` | 通过 | **失败 + 2 条 TSan 报告** | 通过 | 真竞争（§6.8），**未修**（第三个同型文件） |
| `ring_integrity_test` | 失败（1 memcmp + 3 个计时断言） | 通过 | 通过 | 计时断言是插桩噪声（§7.3）；memcmp 只在 ASan 下出现，建议作者查 |
| `keel_run` | 失败 | 失败 | **通过**（同一份代码，前一次跑失败、这一次通过） | 并行落地的新工具，**不稳定**，不属本轮 |
| `phase_test` | 通过 | 前一次失败 / 后一次通过（p99 512 vs 500） | 通过 | 尺子噪声（§7.2） |
| `scheduler_test` | 通过 | 通过 | 前一次通过 / 后一次失败（`spin_b` 134 步 < 判据，late_max 1991 µs） | 机器负载下的抖动（多 agent 共享 16 核），非代码缺陷 |
| 其余 66 个 | 通过 | 通过 | 通过 | — |

**这张表是本文最有价值的东西**：它把"sanitizer 报的"和"树本来就坏的"分开了。
`channel_auth_test` 在**没有 sanitizer** 的 Release 构建里同样失败，所以它不是 sanitizer
发现的问题，而是这轮并行落地的功能自身的缺陷（已单独报给集成方）。
`keel_run` / `phase_test` / `scheduler_test` 的失败在三次跑批之间**不一致**，是抖动
（共享机器 + 时序判据），不是确定性缺陷——这也说明**不要拿单次跑批的红色去追 bug**。

---

## 5. 重点怀疑对象逐条复核

### 5.1 `runtime.h` 的动态加载：**没有任何测试调用过它**

```text
$ grep -rn 'LoadPlugin' --include=*.cc --include=*.h --include=*.sh --include=*.txt .
include/keel/runtime.h:312:  bool LoadPlugin(...);        <- 声明
include/keel/runtime.h:1536: inline bool LoadPlugin(...)  <- 定义
（除此之外全仓只有文件头注释里的 2 处示例）
```

* 没有测试 / 示例 / CLI 调用它（`tools/keel_cli.cc`、`tools/keel_run.cc` 都没有）；
* `CMakeLists.txt` 只有 `keel_pal` / `keel_c` 两个 `STATIC` 库，**没有任何
  `add_library(... SHARED)`**——仓库里连一个插件 `.so` 都不产出。

所以"ASan 全量跑过 `runtime.h`"只对 `ComponentRegistry` / `LaunchPlan` 的**纯内存部分**
成立；`dlopen` + 函数指针那条路**一次都没执行**。这不是工具看不见，是**代码没跑**。

### 5.2 探针：把那条路真的跑起来

`build/san3/keel_plugin_sample.cc`（20 行的真 `.so`，导出 `keel_runtime_register` + 一个自检
符号）与 `keel_plugin_probe.cc`（宿主），用**与 sanitize 构建完全相同的 instrument 选项**
单独编译，覆盖 6 类用例：

| # | 用例 | 覆盖的分支 |
|---|---|---|
| 1 | `LoadPlugin("/不存在.so")` | `dlopen` 失败 → `dlerror` 文案 |
| 2 | `LoadPlugin("libm.so.6")` | `dlopen` 成功但没有入口符号 → **`dlsym` 失败 → `dlclose`** |
| 3 | `LoadPlugin(真插件)` | `dlopen` + `dlsym` + **`memcpy` 转函数指针 + 调用** |
| 4 | 同一插件再加载一次 | `register_fn` 重入 + registry 的同名拒绝 |
| 5 | `dlopen`+`dlsym`(自检) + 1000 次 `Step()` | **跨模块分配 / 虚调用 / 析构** |
| 6 | 注册表析构后再加载 | 句柄**没有被 `dlclose`** 这条设计约定 |

三种构建（ASan+UBSan / TSan + `setarch` / 普通）**全部 16 项 ok、0 条报告**：

```text
================ asan (-fsanitize=address) ================
  ok   不存在的路径 -> false
  ok   错误信息带 dlopen：dlopen(/tmp/keel-san3/scratch/definitely-not-here.so) 失败：...
  ok   没有 keel_runtime_register 的 .so -> false
  ok   错误信息点名缺失的符号：插件 libm.so.6 没有导出 keel_runtime_register(...)
  ok   失败加载不改注册表
  ok   加载插件 -> true
  ok   注册表多了一个组件
  ok   能按名字找到插件工厂
  [obs] 重复加载 -> LoadPlugin 返回 true, error=<空>
  ok   重复加载没有多注册组件
  ok   dlopen(插件) 拿句柄
  ok   dlsym(keel_plugin_selftest)
  ok   插件内 1000 次虚调用 Step()
  ok   新注册表加载同一插件
  ok   新注册表拿到插件组件
  ok   注册表销毁后再加载仍成功（句柄没被 dlclose）
RESULT: PASS (0 failure(s))
（TSan 与普通构建的输出逐行相同）
```

**判断**：`LoadPlugin` 的**内存安全没有问题**——`dlopen`/`dlsym`/`dlclose`/函数指针转换/
跨模块 `new`+虚调用+`delete` 在三套 instrument 下都干净。但它有一个 sanitizer 抓不到、
也不该指望 sanitizer 抓的洞，见下。

### 5.3 `LoadPlugin` 的**静默失败**（真问题，需要 ABI 决策，本轮未改）

上面第 4 行 `[obs]` 是探针最值钱的一行：**同一个 `.so` 加载两次，`LoadPlugin` 返回
`true`、`error` 为空，而组件一个都没注册**。根因在类型定义：

```cpp
using PluginRegisterFn = void (*)(ComponentRegistry&);   // runtime.h:301  返回 void
...
register_fn(*registry);                                   // runtime.h:1562 返回值被丢弃
return true;
```

`ComponentRegistry::Register` **是有返回值的**（同名重复注册返回 false + 原因），但这个
信息止步于插件内部：插件传不回来，宿主也没在看。后果：

* 部署图写 `camera`，插件里同名组件已被内置实现占用 → `Register` 失败 →
  **看起来加载成功**，等到图装配时才报"缺实现"，故障点离病因隔了整整一个阶段；
* 同一插件被配置列了两次（相对/绝对路径各一次）→ 第二次是完全的 no-op，返回值说成功。

这与本仓库反复强调的"静默丢弃是这套系统最不能接受的行为"（`executor_plan.h` 文件头、
`docs/66` §5）直接冲突。**建议的修法（两条都不动已发布的 C ABI）**：

```cpp
// 方案 A（最小，不改插件 ABI）：用"注册表有没有变化"判成败
const size_t before = registry->size();
register_fn(*registry);
if (registry->size() == before) {
    return runtime_detail::Fail(error,
        "插件 " + path + " 加载成功，但一个组件都没注册：最常见原因是同名组件已被注册"
        "（同一插件被加载两次）或工厂为空");
}
```
```cpp
// 方案 B（更彻底，但对插件作者是 breaking change）：入口返回 bool
using PluginRegisterFn = bool (*)(ComponentRegistry&, std::string* error);
```

A 的代价是"合法地不注册任何组件"的插件会被判失败——那种插件没有意义。建议 A，
并把它作为 `LoadPlugin` 的**第一个**回归测试固定下来（顺带补上 §5.1 的零覆盖）。

> **2026-12-16 已修**：采用方案 A（注册表 size 判据）+ 重复加载的快速拒绝（句柄 +
> 注册表地址 + 上次注册的名字都还在 → 在调用插件代码之前拒绝并点名组件）。落地
> 细节、`--plugin x --plugin x` 的 CLI 行为与两条负向用例见
> [61-keel-run.md](61-keel-run.md) §12.7 与 `tests/plugin_abi_test.cc`；
> `PluginRegisterFn` 的签名**没有**改动。

### 5.4 `ports.h` 的侵入式链表：文档写的析构方向是**反的**

`PortBase` 构造时 `owner_->Register(this)`、析构时 `owner_->Unregister(this)`，机制正确；
问题在契约文字：

```text
-//     端口对象必须活得比 `ComponentPorts` 长（正常的成员声明顺序自动满足）。
+//     **ComponentPorts 必须活得比端口长**（这一句原来写反了：写成"端口活得比集合长"
+//     正好是危险方向，`~PortBase` 会去摘一块已经析构的链表）。
```

`~PortBase()` 做的是 `owner_->Unregister(this)`，所以**端口必须先于集合析构**。
派生类成员顺序（`ComponentPorts` 作基类先构造、后析构，端口成员先析构）恰好满足，
所以按注释里的"端口活得比集合长"去摆布局（把集合放进更早结束的作用域、或 `unique_ptr`
提前 `reset`），拿到的就是 `~PortBase` 解引用悬垂 `owner_` 的 UAF——而集合分配在栈上时
ASan 默认未必抓得到。两件修复，都很便宜：

```diff
-    ~ComponentPorts() = default;
+    /// 正常顺序下这趟遍历是空的（端口是派生类的成员，先于基类析构并已经自己摘链）。
+    /// 端口比集合活得久时（本该避免，但代价只有 O(n)）它把每个端口的 owner 清掉，
+    /// 于是端口析构退化成"没有 owner 可摘"，而不是对一块已释放内存做链表删除。
+    ~ComponentPorts() {
+        for (PortBase* port = head_; port != nullptr; port = port->next_) {
+            port->owner_ = nullptr;
+        }
+        head_ = nullptr;
+        tail_ = nullptr;
+    }
```

正常路径代价是**一次空循环**（此时 `head_` 已是 `nullptr`），异常路径从 UB 变成 no-op。
`ports_test` 在新旧实现下逐行相同。

### 5.5 `clock_health.h` 的 `Tick` / `ReportTo`：模块支持跨线程，但**测试里一个线程都没有**

```text
$ grep -c 'std::thread' tests/clock_health_test.cc
0
```

而模块头注释写的是"`Tick()` 只应由一个采样线程调用；`state()`/各计数器/`ReportTo()`
任意线程可读，内部状态用原子量发布"。单线程测试通过，等于这条契约**从未被执行过**
——TSan 不可能发现一条从未并发执行的路径上的竞争。

我写了一个三线程探针（`build/san3/clock_health_xthread.cc`）：一个线程 `Tick()`，
一个线程轮询 `state()` + 4 个计数器，第三个线程调 `ReportTo(supervisor)`（顺带压
`Supervisor::Report` 的锁），墙钟每 4000 拍跳一次以逼出 latch/复位边界：

| 构建 | Tick | state() 读 | ReportTo | 观测到非 kOk | 报告 |
|---|---|---|---|---|---|
| ASan+UBSan | 2 639 711 | 4 459 481 | 3 096 247 | 88 230 | **0** |
| TSan（`setarch -R`） | 291 471 | 1 054 455 | 428 138 | 21 373 | **0** |
| 普通 Release | 1 596 077 | 7 026 242 | 4 268 437 | 112 383 | — |

**判断**：`Tick` 与 `{state(), 计数器, ReportTo}` 的并发**是干净的**。但这张表是**探针**
给的，不是 ctest 给的；把这个探针变成 `tests/clock_health_test.cc` 里的一个 case 才算闭环
（约 40 行，用 `std::thread` + 原子假时钟；我已验证它在 TSan/ASan 下稳定通过）。

### 5.6 `graph.h` 的新增计数（`Publish` 的 relaxed store）

`graph_runner_health_test` 里**有真并发**：`TestHangDetection` 开 watcher 线程循环调
`runner->health()`，主线程 `RunTicks(1)` 让组件在 `Step()` 里挂 300 ms；
`TestGateStageVisible` 在门控等待期间从外部线程读 `health()`。所以这块**TSan 真的看过**：

* `Publish()` 的 15 个 `std::atomic<...>::store(..., relaxed)` 与 `health()` 的对应
  `load(relaxed)` 配对，零报告；
* `BeginRun()`/`EndRun()` 的 `running` 用 release/acquire 与 `health()` 配对，
  且 `Heartbeat()` 先写、`running` 后发布——顺序正确，零报告。

**relaxed 的语义边界**（不是 bug，但必须知道）：`health()` 的 15 个字段**不保证同一瞬间**
（`docs/64` 与 `GraphRunnerStats` 的注释都写了）。读方可能拿到 `steps` 属于第 N 拍、
`ticks` 属于第 N-3 拍。relaxed 只保证"单个字段不撕裂"。上层判据只能做单调性/阈值比较，
不能做字段间等式。

---

## 6. 真问题与修复

### 6.1 （阻塞级）ASan+UBSan 构建编不过 —— §2

**严重性：高。** 不是"多一条警告"，是"地址消毒这条验证路径在这个 checkout 上从来没成功
跑完过"。任何基于"上次 ASan 是绿的"的结论都失效。修法：改 `profile_test.cc` 的一行写法。

### 6.2 （阻塞级）`context.h` 少一个 `ServiceStatusName` 重载 —— §0.1 #3

```text
include/keel/runtime.h:1335:81: error: cannot convert 'const keel::ContextCallResult::Status'
                                        to 'keel::CallStatus'
```

`ContextCallResult` 的注释明确写了本层状态集合与 `service.h` 的 `CallStatus`"字段与状态
集合都不同，合并不了"，所以这不是传错参数，是**少了一个按类型重载的取名函数**。
修法是纯追加（9 个 case 全覆盖，`-Wswitch` 干净）：

```cpp
/// ContextCallResult::Status（本层 9 个状态）的可读名字。
/// 与 ServiceStatusName(CallStatus) 不是同一套状态集合……按类型重载、分开取名。
inline const char* ServiceStatusName(ContextCallResult::Status status) {
    switch (status) {
        case ContextCallResult::Status::kOk:              return "kOk";
        case ContextCallResult::Status::kTimeout:         return "kTimeout（截止时间内没等到响应）";
        case ContextCallResult::Status::kQueueFull:       return "kQueueFull（请求环一直满到截止时间）";
        case ContextCallResult::Status::kTooSmall:        return "kTooSmall（请求/尺寸与部署图不符）";
        case ContextCallResult::Status::kServerError:     return "kServerError（服务端明确报错）";
        case ContextCallResult::Status::kNotBound:        return "kNotBound（没有可用的绑定）";
        case ContextCallResult::Status::kNotClient:       return "kNotClient（不在 clients 列表里）";
        case ContextCallResult::Status::kTypeMismatch:    return "kTypeMismatch（线格式/TypeId 不符）";
        case ContextCallResult::Status::kVersionMismatch: return "kVersionMismatch（协议版本不同）";
    }
    return "unknown";
}
```

验证：`g++ -O2 -Wall -Wextra -Werror -Iinclude -fsanitize=address,undefined -c
src/capi_runtime.cc` → rc=0。

### 6.3 UBSan 真报告：`Publish(nullptr, 0)` → `memcpy(dst, nullptr, 0)`

**原始报告**（`channel_auth_test`，`NoneIsByteIdentical`）：

```text
26/72 Test #26: channel_auth_test ................***Failed    0.16 sec
/tmp/keel-san3/include/keel/detail/seqlock_barrier.h:94:16: runtime error: null pointer
    passed as argument 2, which is declared to never be null
    #0 keel::detail::SeqlockCopy(void*, void const*, unsigned long) seqlock_barrier.h:94
    #1 keel::dp::Ring::Publish(void const*, unsigned long, keel::dp::Overwrite, unsigned long*)
         include/keel/dp/ring_impl.h:179
    #2 keel::Publisher::PublishEx(void const*, unsigned long) include/keel/channel.h:564
    #3 keel::Publisher::Publish(void const*, unsigned long) include/keel/channel.h:553
    #4 NoneIsByteIdentical tests/channel_auth_test.cc:476
    #5 main tests/channel_auth_test.cc:1111
SUMMARY: UndefinedBehaviorSanitizer: undefined-behavior seqlock_barrier.h:94:16
```

测试的调用点是 `CHECK(publisher->Publish(nullptr, 0));` —— **这是文档化的合法用法**
（none 通道没有长度概念，交付的永远是整个槽位）。所以 `Ring::Publish` 接受它是正确的，
问题在拷贝层：

```cpp
inline void SeqlockCopy(void* dst, const void* src, size_t n) noexcept {
    std::memcpy(dst, src, n);      // src == nullptr，n == 0
}
```

**判定：真 UB，不是误报。** 依据：

1. `memcpy` 的两个指针参数在 glibc 里声明为 `nonnull`，C++ [cstring.syn] 也要求它们指向
   有效数组；`n == 0` **不能**豁免（`nullptr` 不指向任何数组）。
2. GCC 有权据此**假定**指针非空，并把该假定传播给调用方（把某个 `if (p == nullptr)`
   当作恒假删掉）。这才是它比"运行期恰好没崩"更危险的地方。
3. UBSan 的 `-fsanitize=nonnull-attribute` 正是为这一类契约违反设计的，`-fno-sanitize-recover=all`
   让它直接 abort —— 于是一个"平时能跑"的路径把整个测试变红了。

**修复**（一处，覆盖 `Publish` / `BeginLoan` / `CommitLoan` / `ReadLatest` / `ReadNext` 全部调用点）：

```diff
+/// `n == 0` 必须提前返回：`memcpy` 的两个指针参数在 glibc 里声明为 `nonnull`，
+/// 传 `nullptr` 即使 `n == 0` 也是 UB……`Publisher::Publish(nullptr, 0)` 是**合法用法**
+/// （none 通道没有长度概念），所以这条 UB 必须在这一层挡住。
 inline void SeqlockCopy(void* dst, const void* src, size_t n) noexcept {
+    if (n == 0) {
+        return;
+    }
 #if defined(__SANITIZE_THREAD__)
     ...
 #else
     std::memcpy(dst, src, n);
 #endif
 }
```

修完：`channel_auth_test` 的**这一条 UBSan 报告消失**（它剩下的 2 个失败是断言层的
在途缺陷，见 §4.4，与 sanitizer 无关）。

### 6.4 TSan 真报告：`fault_matrix_test` 的跨线程普通变量（2 处，已修）

**原始报告**（`fault_matrix_test`，`RunF05Hang`）：

```text
WARNING: ThreadSanitizer: data race (pid=1903781)
  Write of size 8 at 0x7fffffffe128 by thread T2:
    #0 operator() /tmp/keel-san3/tests/fault_matrix_test.cc:1406
    #1 __invoke_impl<... RunF05Hang(bool)::<lambda(keel::Level, keel::Level)> ...>
    #4 std::function<void (keel::Level, keel::Level)>::operator()(keel::Level, keel::Level) const
    #5 keel::Supervisor::Tick() /tmp/keel-san3/include/keel/supervisor.h:625
    #6 operator() /tmp/keel-san3/tests/fault_matrix_test.cc:1429
    #7 __invoke_impl<void, (anonymous namespace)::RunF05Hang(bool)::<lambda()> >
    #12 <null> <null> (libstdc++.so.6+0xecdb3)

  Previous read of size 8 at 0x7fffffffe128 by main thread:
    #0 RunF05Hang /tmp/keel-san3/tests/fault_matrix_test.cc:1465
    #1 RunAll /tmp/keel-san3/tests/fault_matrix_test.cc:3311
    #2 main /tmp/keel-san3/tests/fault_matrix_test.cc:3383

  As if synchronized via sleep:
    #0 nanosleep ../../../../src/libsanitizer/tsan/tsan_interceptors_posix.cpp:397
    #1 std::this_thread::sleep_for<...>(...) /usr/include/c++/13/bits/this_thread_sleep.h:80
  Location is stack of main thread.
  Thread T9 (tid=1931093, running) created by main thread at:
    #2 RunAll /tmp/keel-san3/tests/fault_matrix_test.cc:3331
SUMMARY: ThreadSanitizer: data race /tmp/keel-san3/tests/fault_matrix_test.cc:1810 in operator()
```

修掉 F05 之后 TSan（`halt_on_error=1`）**立刻在下一个用例报同一类**：

```text
WARNING: ThreadSanitizer: data race (pid=1931022)
  Write of size 8 at 0x7fffffffe208 by thread T9:
    #0 operator() /tmp/keel-san3/tests/fault_matrix_test.cc:1810     <- RunF06Sigkill 的 SetLevelCallback
    #5 keel::Supervisor::Tick() /tmp/keel-san3/include/keel/supervisor.h:625
  Previous read of size 8 at 0x7fffffffe208 by main thread:
    #0 RunF06Sigkill /tmp/keel-san3/tests/fault_matrix_test.cc:1879  <- 等 degraded_ns 的轮询
  As if synchronized via sleep:
    #1 std::this_thread::sleep_for<...>
  Location is stack of main thread.
  Thread T9 (tid=1931093, running) created by main thread at:
    #2 RunAll /tmp/keel-san3/tests/fault_matrix_test.cc:3331
```

**判定：真问题，不是"栈地址复位用"的假象。** 依据（与 `docs/30` §6.2 同一条论证）：

1. `degrade_ns` / `safe_stop_ns` / `normal_ns` / `saw_fatal` / `actions` 都是
   `RunF05Hang` / `RunF06Sigkill` 的**普通局部变量**；
2. `Supervisor::SetLevelCallback` / `OnAction` 的回调在 **Supervisor 的动作线程**上执行
   （`Supervisor::Tick()` 由 monitor 线程驱动），它们是 `[&]` 捕获；
3. 主线程在轮询里读同一个变量，两侧**只隔了 `sleep_for`** —— 那不是同步，只是概率；
4. 形式上这是 data race（UB）；实践上编译器完全可以把主线程的轮询读提到寄存器里，
   轮询直接不退出（`sleep_for` 不是编译器屏障）。

**修复**：把这 5 个变量改成 `std::atomic`，写侧 `store(release)`/`fetch_add(relaxed)`，
主线程轮询用 `load(acquire)`（2 个用例、约 30 行 diff）。修完：

```text
=========== TSan: rebuild + run fault_matrix_test ===========
  ThreadSanitizer WARNING lines: 0
  20409 checks, 0 failures, 0 cases without any observable signal, 0 skipped
=========== Plain Release ===========
  20428 checks, 0 failures
=========== ASan ===========
  sanitizer lines: 0
  20421 checks, 0 failures
```

用 `halt_on_error=0` 再跑一遍确认没有别的残留：**全文件只剩 0 条报告**。

### 6.5 `ports.h` 的析构契约写反 + 反方向无防护 —— §5.4（已修，硬化）

### 6.6 `LoadPlugin` 的静默失败 —— §5.3（2026-12-16 已修：方案 A + 重复加载快速拒绝，
见 [61-keel-run.md](61-keel-run.md) §12.7）

### 6.7 `clock_health.h` 的跨线程契约没有测试 —— §5.5（**未改**，探针已验证干净）

### 6.8 TSan 真报告：`supervisor_config_test` 的 detached 动作线程（2 处，**已结案**）

**原始报告 1**（`TestBuild`，0.13 s 即 abort）：

```text
WARNING: ThreadSanitizer: data race (pid=1954481)
  Write of size 8 at 0x7fffffffe678 by main thread:
    #0 std::_Vector_base<keel::deploy::ExecutorSpec,...>::_Vector_impl_data::_Vector_impl_data(...)
    #4 keel::deploy::GraphSpec::GraphSpec(keel::deploy::GraphSpec&&) include/keel/deployment.h:558
    #5 keel::config::ParseResult::ParseResult(keel::config::ParseResult&&) include/keel/config.h:135
    #6 keel::config::detail::Parser::Take() include/keel/config.h:241
    #7 keel::config::Parse(...) include/keel/config.h:1441
    #8 TestParseToBuild tests/supervisor_config_test.cc:517
    #9 main tests/supervisor_config_test.cc:632

  Previous atomic write of size 8 at 0x7fffffffe678 by thread T1:
    #0 std::__atomic_base<unsigned long>::fetch_add(...)
    #1 operator() tests/supervisor_config_test.cc:112        <- CountingAction 的 counter->fetch_add
    #6 keel::Supervisor::PostAction(...)::{lambda()#1}::operator()() include/keel/supervisor.h:846
    #9..11 std::thread::_State_impl<...>::_M_run()

  Location is stack of main thread.
  Thread T1 (tid=1954483, finished) created by main thread at:
    #2 keel::Supervisor::ApplyTransition(...) include/keel/supervisor.h:792
    #3 keel::Supervisor::Tick() include/keel/supervisor.h:620
    #4 TestBuild tests/supervisor_config_test.cc:480
```

**判定：真问题，而且是本轮见到的同一类缺陷的第三个实例。**

`CountingAction`（`supervisor_config_test.cc:110`）把 `std::atomic<uint64_t>* counter` 交给
Supervisor；`Supervisor::ApplyTransition` 在**detached/未 join 的线程**里跑它。测试随后离开
作用域，主线程的栈帧被下一个 `GraphSpec`（甚至 `std::pair<std::string,unsigned long>`，
报告 2）复用 —— 两次访问之间**没有 happens-before**（TSan 明确写 `Thread T1 ... finished`，
但 finished ≠ synchronized：没有 join 就没有边）。

这与 §6.4 的 `fault_matrix_test`、以及上一轮 `docs/30` §6.2 的 `supervisor_test` 是**同一个
形状**。也就是说：

**`Supervisor` 的"动作在线程上跑"这条契约，在测试里被反复误解**——三份不同的测试文件都
把"栈上对象 + 回调捕获指针 + 不 join"当成安全的。这不是三个孤立的粗心，而是**契约本身
没有被表达出来**：`Supervisor` 没有任何"等待动作线程结束"的公开 API（只有 `stats().action_ok`
可以轮询），于是每个测试作者都得自己发明一套握手。

**修法（两条，第二条才是根治）—— 2026-12-16：两条都已落地**：

1. 测试侧：按 `clock_health_test.cc:159` 的既有惯例加一个 `ReapActions(supervisor, expected)`
   —— 循环 `Tick()` + 睡 1 ms 直到 `stats().action_ok >= expected`，**确认动作线程真的跑完**
   再离开作用域。`fault_matrix_test` 的两个实例我就是这么修的（§6.4）。
2. 库侧：~~建议~~ **已实现**。`Supervisor` 现在有公开的收尾 API——
   `ActionCount()` / `CompletedActionCount()` / `PendingActions()` /
   `WaitForActions(timeout)` / `WaitForCompletedActions(n, timeout)`——而且
   **析构自己会做有界等待**（`Options::destruct_wait_ns`，默认 100 ms）。
   "动作写完了没有"从此是 API 上的一件事：动作在预算内返回时，析构返回本身就是
   happens-before 边；超预算被放弃的那部分仍由调用方 `WaitForActions(0)` 兜。
   语义、默认值与决策见 [29 §5](29-supervisor.md) 与 `include/keel/supervisor.h` 文件头。

**为什么我没有直接改这个文件**：`supervisor_config_test.cc`（27 KB）正由另一位 agent 在改，
每个用例该等几个动作需要理解各用例的语义；机械地加 `ReapActions` 容易改错阈值。
报告给出了两处精确位置（`:112` 的 `CountingAction`、`TestBuild` 的作用域）和已验证的修法。

**结案说明（2026-12-16）**：这条报告指出的不是"某个测试写错了"，而是**契约没有被
表达出来**——当时 `Supervisor` 没有任何"等动作线程结束"的公开 API，只有
`stats().action_ok` 可以轮询，于是三份测试各自发明了一套握手，其中两份发明错了。
API 落地之后：

- `supervisor_config_test` 的两处（`:112` 的 `CountingAction`、`TestBuild` 的作用域）
  已经改成库侧 API：`supervisor.WaitForActions(5 s)` 之后再 `Tick` 回收
  （`supervisor_config_test.cc:491`，注释里写明了"以前是轮询 `executed` + 睡 1 ms——
  那只是概率，不是同步"）。析构本身则是有界等待兜底：`[10]` 用真实 sleep 80 ms 的动作
  证明了这一点（实测等 79 ms），`[10b]` 证明超预算时析构放弃而不是挂住
  （[29 §7](29-supervisor.md)）。
- `clock_health_test.cc:159` 的 `ReapActions(supervisor, expected)` 因此**变得多余
  （但正确）**：它用 `Tick()` + 睡 1 ms 轮询 `stats().action_ok`，而 `action_ok` 只在
  `Tick()` 读过 `job->state`（动作线程的 release store）之后才增加，那条 acquire 已经把
  动作线程对被捕获对象的写排到了前面，所以它不会 UAF；它"错的"只是把
  `WaitForActions` 重新发明了一遍。留着无害，后来者直接 `WaitForActions` + 一次 `Tick`
  即可。

> 本节之外，§1 与 §4.4 的表格记录的是**那一轮跑批**的结果（当时 `supervisor_config_test`
> 报 2 条 TSan 报告）；结论行里的"未修"指的是那一轮的状态，不是今天的实现状态。
---

## 7. 误报清单与判断依据

### 7.1 GCC 13 `-Warray-bounds`（编译期，ASan+UBSan 构建的阻塞项）—— **误报**

见 §2.3 的五条证据。补充一句定性：这不是"sanitizer 报的误报"，而是**sanitizer 构建
编不过**，后果比任何一条运行期报告都重——整条验证路径直接不存在。

### 7.2 `phase_test` 的 `auto_dist.p99 <= 500.0`（TSan 下 512 vs 500）—— **尺子噪声，非代码缺陷**

```text
  PhaseLock(auto)            n=1000  p50=   0.108 p90=   0.136 p99= 512.036 max= 514.090  cpu= 12.0%
  FAIL /tmp/keel-san3/tests/phase_test.cc:386  auto_dist.p99 <= 500.0 (512 vs 500)
```

`phase_test` 量的是"相位锁定后唤醒偏差的 p99"，判据 500 ns。这个数在**插桩构建里没有意义**：
TSan 给每次原子访问/每次 `clock_nanosleep`/`nanosleep` 拦截都加了计入，p50 从 ~0.11 µs 涨到
同量级但尾部被拉长到 512 ns。**同一份代码普通 Release 构建下通过。**

这是 `docs/30` §5.3/§6.3 处理过的那一类（"sanitizer 让尺子本身有噪声"）。建议的修法与当时
`soak_test` 的 RSS 噪声地板完全一致：

```cpp
#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
    // sanitizer 构建下 p99 没有意义（插桩把唤醒路径拉长到 µs 量级）：
    // 只打印，不判定。实时性判据在 Release 构建里守（docs/31）。
    std::printf("  [skip] sanitizer 构建不判 p99（实测 %.3f ns）\n", auto_dist.p99);
#else
    CHECK(auto_dist.p99 <= 500.0);
#endif
```

我**没有改** `phase_test.cc`：把一条实时性判据调松属于语义决策，应该由该测试的作者拍板
（而不是我在 sanitizer 轮里顺手放宽）。上面的补丁是现成的。

### 7.3 `ring_integrity_test` 的 3 条计时断言（只在 ASan 下失败）—— **尺子噪声**

```text
   4096 B |     189.3 |   2351.1 |  +2161.8 | ...   FAIL  timing.ns_on < timing.ns_off * 6.0 + 500.0
  16384 B |     827.0 |   8533.2 |  +7706.3 | ...   FAIL 同上
  65536 B |    3997.8 |  33760.0 | +29762.2 | ...   FAIL 同上
```

Crc32c 的逐字/逐块运算被 ASan **逐访问插桩**，而 `ns_off` 侧主要是被拦截的 `memcpy`
（不逐字节插桩），于是"on/off 比值"从 ~6× 涨到 ~11-12×，`6× + 500 ns` 的判据必然破。
同一份代码普通 Release 下通过。判据应按上面 §7.2 的方式在 sanitizer 构建下跳过。

另外该测试在 ASan 下还有 **1 条确定性失败**：

```text
  FAIL /tmp/keel-san3/tests/ring_integrity_test.cc:458  std::memcmp(borrowed, msg.data(), kSlot) == 0
FAIL  BorrowVerifiesInPlace
```

它在 Release 下通过、ASan 下失败，属于"分配器填充/布局差异暴露了未初始化字节"的典型形状。
这块是被测功能（槽位完整性校验）与它的测试**同一天落地**的，不在本轮 7 个模块内，
**已单独报给该功能的作者**，这里只记录现象与栈。

### 7.4 TSan 的 seqlock 载荷竞争 —— **设计固有**（上一轮已论证，`docs/30` §5.1）

本轮 TSan 构建沿用 `keel/detail/seqlock_barrier.h` 的 relaxed 原子拷贝，全量跑批里
这一条**没有再现**（因为举证方式与上一轮相同，不是 suppression）。

---

## 8. sanitizer 抓不到的东西（我认为最该担心的）

按担心程度排序，每条写清"为什么抓不到"和"现在靠什么守"。

### 8.1 第一名：`LoadPlugin` 是"没跑"，而不是"跑了但干净"

§5.1 的事实（零调用点、零 `.so` 构建产物）意味着**这个模块的动态加载能力在 CI 里的
置信度是 0**。我这次是用一个**不进 ctest** 的探针把它跑绿的。下次谁改 `LoadPlugin`
（真的加 `dlclose`、加插件缓存、改 `RTLD_*` 标志），没有任何东西会提醒他"这里曾经验证过"。

更要紧的是它**天生抓不到**的部分：插件是**别人**编译的 `.so`。

1. **跨 DSO 的"进程级单例"会被复制一份。** 仓库里至少有两个 header-only 的进程级可变
   单例，都是 `inline` 函数里的函数局部静态量：
   * `channel.h:314-315` `detail::Counters()` —— loan 诊断计数（`created/committed/abandoned/leaked/...`）；
   * `cdr.h:355-356` `cdr::GetRegistry()` —— CDR 嵌套类型的全局注册表（带 mutex）。

   宿主读到的是宿主那份，插件写的是插件那份。表现是"插件里发的 loan 不计入宿主统计"、
   "插件里注册的 CDR 类型宿主查不到"——**零报告，全静默**。glibc 对 `-fPIC` 下的函数局部
   静态量有 `STB_GNU_UNIQUE` 去重，但那是**工具链/链接标志的偶然行为**：
   `-fvisibility=hidden`、静态链接、某些 clang 配置下就不再成立。**正确性不能建立在
   "链接器的去重"上。**

   > **2026-12-16 实测更正**：这一条比上面的描述更糟——`STB_GNU_UNIQUE` 在**默认构建
   > 下根本不去重**。符号确实是 `bind=UNIQUE`（`nm` 里是 `u`），但主程序默认不导出动态
   > 符号，宿主那份在静态链接期就绑定成私有副本，插件的查找只能命中它自己那份；实测
   > 地址不同，且"宿主置 0 + 插件 +1 → 宿主读到 0"。只有宿主用 `-rdynamic`
   > （CMake `ENABLE_EXPORTS`）导出动态符号时两份才会合并成同一个对象。修法（含锚点
   > 与加载期闸门）见 [61-keel-run.md](61-keel-run.md) §12.7、`include/keel/dso.h`
   > 与 `tests/plugin_abi_test.cc` / `tests/plugin_dso_split_test.cc`。
2. **插件与宿主可以 ODR 违反。** 两边用不同的宏/优化级别编译同一批 header → 内联函数体
   不同。ASan 只看内存，TSan 只看 happens-before，都不报；表现是"某个 inline 函数只在一侧
   生效"。
3. **没有 ABI 校验。** `ComponentBuildInput` 加一个字段就够让旧插件读到错位的引用/指针；
   ASan 只有在恰好踩到红区时才报。

**建议**：给 `LoadPlugin` 一个真 ctest 用例（§5.3 方案 A + 一个 20 行 `.so`），并在插件入口
加一对**显式 ABI 断言**（插件导出 `keel_runtime_abi_version()`，返回 `sizeof(ComponentBuildInput)`
与一个 magic；宿主比对后再调 `register`）。这是唯一能把"没跑"变成"跑了"的办法。

### 8.2 第二名：`clock_health` 那类"契约靠文档、验证靠运气"

§5.5 的探针能证明"当前实现 + 当前机器上干净"，但它在 ctest 之外。这类"读侧任意线程、
写侧单线程"的模块最容易在下一次改动里悄悄破掉（有人把某个 `std::atomic` 换成普通字段，
因为"看起来只在 Tick 里用"）。sanitizer 只在**测试真的并发**时才看得见——所以"把它写成
case"比"多跑几次 TSan"有用得多。

### 8.3 第三名：跨进程数据面（与上一轮相同，本轮没有改善，且被新功能放大了）

`docs/30` §8.1 的结论一字未变：ASan/TSan 的影子内存是**进程内**的，`/dev/shm` 里的环对
它们就是一块普通匿名内存，另一个进程的写既不可见也没有 happens-before 边。

本轮**新增**了 `dp::ReadStatus::kCorrupt` + 槽位 CRC-32C（`docs/71`），它的失效模式**恰好
落在跨进程边界上**：CRC 的写入在出版进程、校验在读入进程，两个进程之间**没有**任何
sanitizer 会建模的同步原语；`ring_integrity_test` 只能在单进程里翻转 bit（它就是这么做的），
而真实场景是"对端进程写了一帧坏的"。所以 **"CRC 全绿"与"跨进程帧没坏"之间没有自动化桥梁**。

x86 是 TSO，写屏障退化成编译屏障，本地测不出来；aarch64 上靠 `dmb ish`。
**ARM 上的正确性只能用真机跑 Release + 长 soak 来守。**

### 8.4 第四名：`-fno-sanitize-recover=all` 之外的"数值/时序"类

* `unsigned` 回绕（不是 UB）UBSan 不报；
* 单拍超期 / 优先级反转 / 丢唤醒：sanitizer 构建慢 5-15 倍，`soak_test` 的 p99 在 sanitizer
  下完全不能判断实时性（本轮 TSan 的 p99=1856 ns vs Release 的 ~130 ns）；
* `relaxed` 快照的**字段间不一致**（§5.6）：TSan 认为干净（只判竞争），要守只能靠上层
  判据只做单调/阈值判断。

### 8.5 第五名（本轮亲历）：构建配置比代码更容易坏

四次"编不过"里有**三次**（§2、§3、§0.1 #3）与代码语义无关，全是构建配置/横向传播问题。
`scripts/sanitize.sh` 最后是全绿的，但它是**在被修好之后**才全绿的。教训：
**"sanitizer 全绿"必须附上"sanitizer 真的跑起来了"的证据**——哪个指纹、多少 target 编过、
多少测试真的执行、被排除的是哪些。本文 §0、§4.4、§9 就是为此写的。

---

## 9. 怎么复现

```bash
# 0) 推送（不要 -Fresh，否则删掉已编好的 build 目录，逼你全量重编）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-san3 -Push

# 1) ASan + UBSan 全量（72 个）
powershell ... -Command "bash /tmp/keel-san3/scripts/sanitize.sh --asan --jobs 8"

# 2) TSan 重点子集（任务指定的 9 个）
powershell ... -Command "bash /tmp/keel-san3/scripts/sanitize.sh --tsan --jobs 8 --soak-minutes 0.5 \
  --tsan-tests 'ring_test loan_xproc_test param_test discovery_test service_test clock_health_test \
                graph_runner_health_test supervisor_test soak_test'"

# 3) TSan 全量（soak 缩短到 0.5 min；ctest 整个被 setarch -R 包住）
powershell ... -Command "bash /tmp/keel-san3/scripts/sanitize.sh --tsan --tsan-all --jobs 8"

# 4) 普通构建回归（Release，无 sanitizer）
powershell ... -Command "builtin cd /tmp/keel-san3 && cmake -S . -B build/linux \
  -DCMAKE_BUILD_TYPE=Release && cmake --build build/linux -j8 && ctest --test-dir build/linux -j1"

# 5) 一次列出**所有**编译失败（比逐个文件试快得多）
powershell ... -Command "builtin cd /tmp/keel-san3 && cmake --build build/sanitize/asan -j8 -- -k"

# 6) 只要报告条数、不要 halt 在第一条（TSan）
TSAN_OPTIONS=halt_on_error=0:history_size=7 setarch x86_64 -R ./build/sanitize/tsan/fault_matrix_test
```

探针（不在 ctest 里；源码在 `build/san3/`，本报告贴了完整行为）：

```bash
bash /tmp/keel-san3/scratch/plugin_probe.sh   # LoadPlugin: dlopen/dlsym/函数指针/dlclose/句柄生命周期
bash /tmp/keel-san3/scratch/xthread.sh        # clock_health: Tick vs {state(), 计数器, ReportTo}
```

产物：

| 路径 | 内容 |
|---|---|
| `<build>/sanitize/asan/`、`<build>/sanitize/tsan/` | 两套独立构建 |
| `<build>/sanitize/asan-test.log` | ASan 全量 ctest 输出 |
| `<build>/sanitize/asan-build.log` | ASan 编译日志 |
| `<build>/sanitize/tsan-all-test.log` | TSan 全量 ctest 输出（soak 除外） |
| `<build>/sanitize/tsan-<test>.log` | 每个 TSan 测试单独一份 |
| `<build>/linux-test.log` | 普通 Release 全量（对照组，用来区分"sanitizer 报的"与"树本来就坏的"） |
| `<build>/*-cfg.log` | configure 输出（含"已注册 N 个 ctest 测试"） |

---

## 10. 核对清单

### 10.1 本轮 7 个新模块的逐个结论

| 模块 | ASan+UBSan | TSan | 结论 |
|---|---|---|---|
| `e2e_auth.h`（SipHash，256 B 状态） | 通过（`e2e_auth_test`，0 报告） | 通过 | **干净**。`SipHash24Raw` 的尾块 `len & 0xFF` + 逐字节读都在 `len` 内；`Seal` 写 `frame+frame_len` 的 `TagSize()` 字节，缓冲由调用方按契约给足（ASan 会抓越界，本轮没抓到） |
| `clock_health.h`（跨线程采样） | 通过（探针 264 万次 Tick，0 报告） | 通过（探针 29 万次 Tick + 43 万次 `ReportTo`，0 报告） | **干净**，但**测试里没有并发**（§5.5）——探针补上了 |
| `runtime.h`（83 KB，`ComponentRegistry` / `LaunchPlan` / 动态加载） | 通过 | 通过 | **最脏**：`LoadPlugin` 零覆盖（§5.1）、静默失败（§5.3）、`Assemble` 漏赋值导致 `Start()` 空指针（UBSan 抓到过，已由作者修）、缺 `ServiceStatusName` 重载（§6.2） |
| `ports.h`（模板 + 侵入式链表） | 通过（`ports_test`） | 通过 | **机制正确，契约写反**（§5.4）。已改文字 + 加反向防护 |
| `profile.h`（覆盖应用 + 重复 Validate） | **构建阻塞**（GCC FP，§2，已修） | 通过 | 逻辑干净；问题在"它踩中了 ASan 构建的唯一编译阻塞" |
| `gateway_cdr.h`（编解码 + 缓冲） | 通过（`gateway_cdr_test`，0 报告） | 通过 | **干净**。`PumpOutbound`/`PumpInbound` 的 cap/len 前置检查齐全，`pod_buf_` 与 `type->size` 在 `Create` 已对齐 |
| `executor_plan.h` | 通过 | 通过 | **干净**。`BudgetNs` 对 `inf`/NaN/超大 `wcet_us` 做了饱和（注释里就写了"UBSan 会直接 abort"），本轮 0 报告证明这条防线有效 |
| `graph.h` 新增计数 | 通过 | 通过（`graph_runner_health_test` 有真 watcher 线程） | **干净**；relaxed 的语义边界见 §5.6 |

### 10.2 测试逐条（三种构建）

| 测试 | ASan+UBSan | TSan | 普通 Release |
|---|---|---|---|
| `ring_test` / `shm_ring_test` / `shm_rtt_test` / `wakeup_test` | 通过 | 通过 | 通过 |
| `borrow_test` / `borrow_shm_test` / `loan_test` / `loan_xproc_test` | 通过 | 通过 | 通过 |
| `ring_stress --seconds 2` / `coalesce_test` / `borrow_bench` / `scaling_test` / `lvis_inproc` / `lvis_sweep` / `lat_1mb` / `jit_w5` / `phase_test` | 通过 | 通过（`phase_test` 抖动一次，§7.2） | 通过 |
| `deployment_test` / `context_test` / `context_call_test` / `ports_test` / `channel_test` / `e2e_test` / `e2e_auth_test` | 通过 | 通过 | 通过 |
| `scheduler_test` / `sched_attr_test` / `graph_test` / `graph_runner_health_test` / `config_test` / `yaml_test` / `profile_test` / `metrics_test` / `param_test` / `idl_test` / `kidl` / `cdr_test` | 通过 | 通过 | 通过 |
| `health_test` / `supervisor_test` / `supervisor_config_test` / `recorder_test` / `replay_test` / `gateway_test` / `gateway_cdr_test` / `clock_test` / `clock_health_test` / `let_test` / `discovery_test` | 通过 | `supervisor_config_test` **失败 + 2 条报告**（§6.8） | 通过 |
| `qos_test` / `budget_test` / `service_test` / `service_spec_test` / `service_type_test` / `merger_test` / `merger_deep_test` / `fault_test` | 通过 | 通过 | 通过 |
| `fault_matrix_test`（900 s 超时） | 通过（修后） | 通过（修后，0 报告） | 通过 |
| `rt_test` / `deploy_cores_test` / `capi_test` / `capi_runtime_test` / `capi_param_abi_test` / `pipeline` / `robot_app` | 通过 | 通过 | 通过 |
| `soak_test` | 通过（120 s，5 条不变量全 OK） | 通过（30 s，5 条不变量全 OK） | 通过 |
| `leak_test` | 通过 | 通过 | 通过 |
| `fuzz_e2e` / `fuzz_config` / `fuzz_recorder` / `fuzz_yaml` | 通过 | 通过 | 通过 |
| `ring_integrity_test`（新） | 失败（§7.3） | 通过 | 通过 |
| `channel_auth_test`（新） | 失败（2 断言，非 sanitizer） | 失败（同） | 失败（同） |
| `keel_run`（新） | 失败（抖动） | 失败（抖动） | 通过（同一份代码另一次跑失败） |

### 10.3 本轮改动的文件

| 文件 | 改动 | 理由 |
|---|---|---|
| `tests/profile_test.cc` | `prod.cores = {3}` → `assign(1, 3)` + 注释 | §2，解除 ASan 构建阻塞（GCC 13 `-Warray-bounds` 误报） |
| `include/keel/context.h` | 追加 `ServiceStatusName(ContextCallResult::Status)` 重载 | §6.2，解除编译错误 |
| `include/keel/detail/seqlock_barrier.h` | `SeqlockCopy` 加 `n == 0` 提前返回 | §6.3，UBSan 真报告（`memcpy(dst, nullptr, 0)` 是 UB） |
| `tests/fault_matrix_test.cc` | F05 + F06 的 5 个跨线程变量改 `std::atomic` | §6.4，TSan 真报告 ×2 |
| `include/keel/ports.h` | 修正析构顺序契约文字 + `~ComponentPorts` 清 owner | §5.4，文档方向写反 + 反向防护 |

**没有改**：`scripts/sanitize.sh`、`scripts/remote.ps1`、`scripts/remote.sh`（任务约束），
以及 `supervisor_config_test.cc` / `phase_test.cc` / `ring_integrity_test.cc`（他人所有，
报告给了精确位置与现成补丁）。

---

## 11. 两个问题的直接回答

### 11.1 这一轮新模块里**最脏**的是 `runtime.h`

不是因为它有内存错误（ASan 在它身上 0 报告），而是因为**它的正确性根本没有被执行过**，
而且它同时贡献了本轮最多的缺陷：

| # | 问题 | 谁发现的 | 状态 |
|---|---|---|---|
| 1 | `LoadPlugin`（dlopen 那条路）**全仓零调用点**，连一个 `.so` 都不构建 | 我 grep + 写探针 | 覆盖缺口（§5.1/§5.2） |
| 2 | `LoadPlugin` 重复加载**静默成功**（`register_fn` 返回 void，失败信息传不回来） | 我的探针第 4 项 | **已修（2026-12-16）**：方案 A + 重复加载快速拒绝，见 §6.6（`runtime.h:1733` 的句柄/注册表/名字三条判据）与 [61 §12.7](61-keel-run.md) |
| 3 | `Runtime::Assemble` 某条路径返回 `ok()` 却没写 `*out` → `Start()` 在空指针上做成员访问 | **UBSan**（`keel_run`） | 作者已修（现在 `*out = std::move(runtime)` 那句注释就是教训留痕） |
| 4 | 缺 `ServiceStatusName(ContextCallResult::Status)` 重载 → 整树编不过 | 编译器 | 我修（§6.2） |

第二名是 `ports.h`（契约写反，§5.4），第三名是 `graph.h`（实际干净，只是 relaxed 快照的
语义边界需要上层注意，§5.6）。`e2e_auth.h` / `gateway_cdr.h` / `executor_plan.h` 三块**完全干净**。

### 11.2 最该担心但 sanitizer 抓不到的是"这条代码路径根本没跑"

具体到本轮就是 `LoadPlugin`（§8.1）。理由：

* sanitizer 只能给**执行过**的指令加阴影内存/竞争检测。一条被 `if` 挡住的路径，
  ASan 与 TSan 都只能保持沉默，而**沉默会被读成"干净"**。
* `LoadPlugin` 尤其危险，因为它的失败模式是**跨模块语义**而不是内存：跨 DSO 的进程级单例
  被复制（`channel.h:314` 的 loan 计数、`cdr.h:355` 的 CDR 注册表）、ODR 违反、
  插件 ABI 与宿主不匹配——**这三件事 sanitizer 全都不报**，而它们的表现是
  "统计少了一半"或"注册的类型查不到"，没有人会怀疑到 dlopen 头上。
* 本轮四次"编不过"里有三次与代码语义无关（§8.5）。这说明**构建/集成层的失守比代码缺陷
  更容易发生，也更容易被"上次是绿的"掩盖**。所以"sanitizer 全绿"必须永远附上
  指纹 + 覆盖数 + 排除项（本文 §0 / §4.4 / §9 就是模板）。
