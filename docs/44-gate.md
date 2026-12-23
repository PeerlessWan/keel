# 44 · 统一门禁（gate.sh / gate_all.sh）

> 平台：Linux（x86-64 / aarch64）。验证状态：x86 / jetson / rk3588 三机实测（2026-12-16）。
> 最后同步：2026-12-17。
> 说明：入口 `scripts/gate.sh`、`scripts/gate_all.sh`；三机结果与耗时见 §4、§7。
>
> 目标只有一个：**一条命令回答"这台机器上项目健康吗"**，并且把"哪一项、
> 哪一行、哪个日志"直接指出来。

> **2026-12-16 17:2x 的复测口径更新**（整棵树，x86-64 / GCC 13.3 / 16 核）：
> 公开头文件 **43** 个（多了 `supervisor_config.h`，`bash scripts/check_headers.sh`
> 输出 `OK: 43 个公开头文件全部自包含可编译（g++）`）；注册 ctest **74** 个，
> 其中 `fast` 标签 **62** 个（`ctest` 全量 74/74 通过，`Total Test time = 253.68 s`）。
> §2、§3.7、§4 里出现的 `42` / `59` / `81` / `75 executables + 6 libraries` 是各自
> 那一轮快照的数字，**不是今天的值**；判据、脚本、退出码与项数（九项）没有变。

> **2026-12-17 10:4x 的复测口径**（同一棵树，x86-64 / GCC 13.3.0 / 16 核，Release）：
> 公开头文件 **44** 个（多了 `rtps.h`，`bash scripts/check_headers.sh` 输出
> `OK: 44 个公开头文件全部自包含可编译（g++）`）；注册 ctest **80** 个，其中 `fast`
> 标签 **68** 个（`ctest` 全量 **80/80 通过**，`Total Test time (real) = 268.12 s`）。
> 上面那段 43 / 74 / 62 是 12-16 的快照，保留原样；门禁判据本身没有变。

---

## 1. 结论摘要

在仓库根目录：

```bash
bash scripts/gate.sh --fast          # CI / 提交前：x86 基线机目标 2.5 分钟（实测见 §4）
bash scripts/gate.sh                 # 全量：构建 + 全部 ctest + 全量 ASan + 基准 5 轮
bash scripts/gate.sh --skip phase_test --retry 2   # 排除实验性测试、失败重跑
bash scripts/gate_all.sh             # 三台测试机依次跑 --fast，汇总一张表
```

`gate.sh` 把此前分散在 `build_linux.sh`、`sanitize.sh`、`xproc.sh`、
`bench/GATE.md` 里的检查串成一条判定链，但**不改变**这些工具的语义：

| 项目 | 实际动作 | 日志 |
|---|---|---|
| `build` | `cmake -DCMAKE_BUILD_TYPE=Release -DKEEL_WERROR=ON` + `cmake --build` | `build/gate/build.log` |
| `exe` | 用 `cmake --target help` 枚举被编译的目标，按各自 `link.txt` 找产物：可执行文件不存在/不可执行即 FAIL，库只要求存在；"只建不测"的目标记 WARN | `build/gate/exe.log` |
| `headers` | `scripts/check_headers.sh`：公开头文件逐个 `g++ -fsyntax-only`（个数以该命令末行为准；默认 16 路并行） | `build/gate/headers.log` |
| `format` | `clang-format --dry-run --Werror --style=file` 检查同一批 44 个头文件；**没装 clang-format 记 SKIP** | `build/gate/format.log` |
| `ctest` | `ctest --output-on-failure --no-tests=error`（`--fast` 时 `-L fast`） | `build/gate/ctest.log` |
| `asan` | Debug + `-fsanitize=address,undefined`，构建后跑测试 | `build/gate/asan.log` |
| `xproc` | `scripts/xproc.sh`：9 个跨进程用例 × 轮数 × 环境（`--fast` 为 36 次运行） | `build/gate/xproc.log` |
| `bench` | `bench/runner.cc` 产 JSON，按 `uname -m` + CPU 指纹选基线后用 `tools/bench_gate.py` 比对 | `build/gate/bench.log` |
| `shm` | `/dev/shm` 里 keel 命名段的快照差集 | `build/gate/shm.log` |

退出码：

| 退出码 | 含义 |
|---|---|
| `0` | 没有 FAIL。WARN（例如共享机上别人的 `/dev/shm` 残留）和 SKIP 不阻断 |
| `1` | 至少一项 FAIL |
| `2` | 用法错误 / 缺工具（cmake、ctest、GNU timeout） |

---

## 2. 表格怎么读

一次典型的 `--fast` 输出（2026-12-16 x86 实测：16 核、load 8.3/12.9/11.4、
59 个 fast 测试；测试数与目标数随仓库当前注册数变化）：

```text
[PASS] build          81 targets, 0 error, 0 warning  [cause=-]
[PASS] exe            75 executables + 6 libraries, all present, 1s  [cause=-]
[PASS] headers        42 public headers self-contained, 2s  [cause=-]
[SKIP] format         clang-format not installed (set CLANG_FORMAT=... to enable)  [cause=-]
[PASS] ctest          59/59, 58s, excluded phase_test  [cause=-]
[PASS] asan           12/12 tests (fast subset), 0 reports, 7s  [cause=-]
[PASS] xproc          9 cases x 2 x {normal,taskset}: 36 runs, torn=0, leak=0, flaky=0, 27s  [cause=-]
[PASS] bench          worst W3.p50 +8.9% vs baseline, coverage 2/6, 62s  [cause=-]
[WARN] shm            3 keel segment(s) appeared during this run (shared host? see log)  [cause=env]
VERDICT: PASS (1 warning)
```

`format` 这一行在三台测试机上恒为 `SKIP`（都没装 clang-format），只在装了的机器
上真跑；`SKIP` 不阻断退出码，但**它意味着这一层没有证据**（§8.11）。

| 状态 | 含义 | 影响退出码 |
|---|---|---|
| `PASS` | 该项判据满足 | 否 |
| `WARN` | 有值得人看一眼的信号，但不足以判定项目坏了 | 否 |
| `FAIL` | 该项判据不满足 | 是 |
| `SKIP` | 被 `--skip-*` 显式关闭，或平台不具备条件 | 否 |

bench 的 `coverage` 是**这台机器上真正被判的门禁指标数 / 总数**。为 0 时
这一行记 `WARN` 且明细以 `N/A (not comparable)` 开头，绝不能读成"性能通过"；
没有匹配基线时直接记 `SKIP`（见 §3.5）。这两种情况下整张表的 `VERDICT`
行会带 `, bench N/A`（退出码不变），所以 summary 不会被误读成性能通过。

每行末尾的 `[cause=...]` 回答"红了该找谁"：

| cause | 含义 | 典型来源 |
|---|---|---|
| `code` | 先怀疑代码 / 编译器差异 | 编译错误、测试断言失败、sanitizer 报告 |
| `env` | 宿主环境或共享机导致 | 超时、相位/延迟阈值、别的进程留下的 `/dev/shm` 段 |
| `unknown` | 现有证据不足 | 跨进程运行时失败、bench_gate 输入错误以外的回归 |
| `-` | PASS / SKIP，无需归因 | |

cause 是**启发式**，不是证明：`ctest` 的失败测试名落在相位/延迟类测试
（`phase_test`、`lvis_*`、`soak_test`、`ring_stress`，以及按墙钟步数断言的
`scheduler_test` / `graph_test`）时归 `env`，其余归 `code`；
`--retry` 重试后通过的项记 `WARN cause=env`。看日志核实。

**WARN 不是"通过"的同义词。** 例如 `shm` 的 WARN 说明机器上出现了段，
只是无法证明是本次门禁留下的（三台测试机都是共享的）。独占的基准机可以把
`KEEL_GATE_STRICT_SHM=1` 打开，让"本次运行期间新出现的段"直接 FAIL。

---

## 3. 九个检查项

> 新增的 `exe` / `headers` / `format` 三项写在 3.7–3.9，**3.1–3.6 的编号故意不动**：
> 正文里 "§3.2"、"§3.5" 这类交叉引用很多，重排编号会让它们全部指错地方。
> 表格里的顺序是执行顺序（`build` → `exe` → `headers` → `format` → `ctest` → …）。

### 3.1 build

```text
cmake -S . -B build/gate/build -DCMAKE_BUILD_TYPE=Release \
      -DKEEL_WERROR=ON -DKEEL_BUILD_TESTS=ON -DKEEL_BUILD_BENCH=ON
cmake --build build/gate/build -j $(nproc)
```

判据：退出码 0 且日志里没有 `error:`。`-Werror` 保证编译告警会在这里变成
失败；`0 warning` 是期望值，出现链接器告警时该项降为 WARN。

`targets` 是日志里 `Built target` 的条数，包含全部测试可执行文件、`keel_pal` /
`keel_c` 两个库、`keel-cli` / `keel-run` / `keel-gen` / `keel_bench` 四个工具、
`pipeline_ipc`，以及 `keel_plugin_*` 这类 `MODULE` 库（2026-12-16 是 81 个）。
这个数字只说明"链接步骤跑了"，**不说明产物还在、还能执行**——那是 §3.7 `exe` 项
的事，两项互为补充。

### 3.2 ctest

全量跑所有注册测试；`--fast` 只跑 `-L fast`。`--skip-soak` 在全量模式下
排除 `soak_test`（默认 2 分钟）。

测试数不做硬编码：CMake 注册多少就跑多少。`48/48`、`41/41` 这类数字来自
`ctest` 自己的汇总行，新增测试会自动进入统计——这一点很重要，见 §8.4。

失败后的重试：`--retry N`（默认 2）会**按失败测试名** `ctest -R '^(a|b)$'`
只重跑失败项，最多 N 次。重试后全绿记为 **WARN、cause=env**（"flaky"，不是
干净的绿）；仍失败才记 FAIL，并按失败测试名给 cause。`--retry 0` 关闭重试。

不能用 `ctest --rerun-failed`：首次运行带 `-L/-E` 时 ctest 的测试编号会被
过滤改变，而不带过滤的 `--rerun-failed` 按编号重跑的是**别的**测试。
2026-12-16 实测：`--fast` 下 #19 从 `context_call_test` 变成 `context_test`、
#26 从 `yaml_test` 变成 `config_test`，两个真失败被"重试通过"洗成 WARN。
修复后 `ctest-retry*.log` 里只会出现真正的失败测试名（jetson 的
`shm_ring_test`、rk3588 的 `jit_w5` 都是这样重跑对的）。

`--skip NAME`（可重复）从 ctest 与 ASan 中排除指定测试。`--fast` 还会默认
排除 `EXPERIMENTAL_TESTS` 列表里的测试（当前只有 `phase_test`）：还在开发中
的测试不应该把"提交前快跑"拖红。**无参数的完整门禁仍然会跑它们**——快跑
可以跳过实验品，发版证据不行。

### 3.3 asan

```bash
cmake -S . -B build/gate/asan -DCMAKE_BUILD_TYPE=Debug \
      -DKEEL_SANITIZERS=ON -DKEEL_SANITIZE=address,undefined -DKEEL_WERROR=ON
ASAN_OPTIONS=detect_leaks=1:abort_on_error=1 \
UBSAN_OPTIONS=print_stacktrace=1:halt_on_error=1 ctest ...
```

日志里出现 `ERROR: AddressSanitizer`、`ERROR: LeakSanitizer` 或
`runtime error:` 即 FAIL，**不管 ctest 自己的退出码**。`-fno-sanitize-recover=all`
已在 `CMakeLists.txt` 里，UBSan 不会被"打印后继续"掩盖。

`--fast` 只构建并运行 12 个关键测试（数据面 + 跨进程 + 服务 + 参数）：

```text
ring_test shm_ring_test shm_rtt_test loan_test loan_xproc_test borrow_test
discovery_test service_test param_test channel_test e2e_test scheduler_test
```

这是 `--fast` 最明确的一处裁剪。全量模式不裁剪。

测试失败且 **0 条 sanitizer 报告**时，ASan 项也按 `--retry` 重试（同样按
失败测试名 `-R`，理由见 §3.2）；重试通过记 WARN（cause=env），仍失败才 FAIL。
有 sanitizer 报告时**不重试**：内存/UB 错误重跑没有意义。

### 3.4 xproc

跨进程能力不能只看"单进程测试通过"。这里逐个跑：

```text
shm_ring_test  shm_rtt_test  borrow_shm_test  loan_xproc_test
lvis_test --cross  discovery_test  service_test  gateway_test
pipeline_ipc（父进程 + fork/exec 出来的子进程）
```

9 个用例由 `scripts/xproc.sh` 直接调用二进制（`lvis_test --cross` 带参数），
每个用例有 `KEEL_GATE_XPROC_TEST_TIMEOUT`（默认 180 s）兜底。`--fast` 跑
2 轮 × {normal,taskset}，共 36 次运行；全量是 3 轮 × 4 环境，共 108 次。
`pipeline_ipc` 不在 ctest 里，但新 `CMakeLists.txt` 已把它做成构建目标，
直接复用 `build/gate/build/pipeline_ipc`。

判据：退出码 0，且输出里有 `RESULT: OK`。

### 3.5 bench

```bash
g++ -O2 -std=c++17 -Wall -Wextra -Werror -Iinclude -pthread \
    bench/runner.cc -o build/gate/bin/bench_runner
# gate.sh 先按 arch + CPU 指纹挑基线；挑不到就 SKIP，不测量
python3 tools/bench_gate.py --select-baseline
build/gate/bin/bench_runner --out build/gate/bench-current.json --rounds N
python3 tools/bench_gate.py --baseline bench/baseline-x86_64.json \
        --current build/gate/bench-current.json
```

规则完全沿用 [`bench/GATE.md`](../bench/GATE.md)：p99 恶化 > 15%、p50 恶化
> 10%、基线 < 1 µs 时改用 0.5 µs 绝对阈值、缺负载即 FAIL；基线带 `gating`
> 块时用标定阈值，并跳过标为 `gated: false` 的指标。`--fast` 用
> `--rounds 3`，全量用 `--rounds 5`（与基线一致）。

**基线按 `uname -m` + CPU 指纹选，不再只按架构挑。** `bench_gate.py` 从
`/proc/device-tree/model`（ARM 板级型号）或 `/proc/cpuinfo` 的 `model name`
读本机 CPU 串，只接受 `platform.arch` 与 `platform.cpu` 都一致的基线；多个
文件同时匹配时优先 `baseline-<arch>.json`、再优先 schema 更高者。挑不到时
`gate.sh` 记 `bench SKIP`，明细写明本机 `arch/cpu` 和候选基线，**不测量**
（省掉约 60 s 的无效运行）。

2026-12-16 的 rk3588 就是这样空判的：它和 Jetson 都是 aarch64，旧逻辑只按
架构挑中了 Jetson 的 `baseline-aarch64.json`，CPU 指纹不符使 6 个指标全被标
`not gated`，`bench_gate.py` 返回 0，`gate.sh` 记 PASS。现在 rk3588 会选中
`bench/baseline-aarch64-rk3588.json`；如果那台机器上还没有基线，bench 列是
`SKIP (N/A)`，不是绿色。

**`coverage: 0 of N` 是"没有结论"，不是通过。** `bench_gate.py` 的退出码：

| 退出码 | 含义 | `gate.sh` 的记录 |
|---|---|---|
| `0` | 至少判了一个指标且没有 FAIL | `PASS`（可能带 warning） |
| `1` | 有指标 FAIL | 重试后仍复现才 `FAIL`，否则 `WARN` |
| `2` | 输入文件缺失/格式错误、runner 执行失败 | `FAIL`（cause=code/unknown） |
| `3` | **NOT COMPARABLE**：本机没有可比基线，或 `coverage: 0 of N` | 选基线失败记 `SKIP (N/A)`；测量后 0 个指标被判记 `WARN N/A (not comparable)` |

`3` 是这次修复的核心：以前"一个指标都没判"会走到 `0`，和"全部通过"共用
同一个退出码。CI 必须把 `3` 和 `0` 分开；`gate.sh` 的 bench 行会带
`coverage N/M`，`N=0` 时明细以 `N/A (not comparable)` 开头。

共享测试机上的一个特别处理：如果 `bench_gate.py` 自己把某条 FAIL 标成
`the FAIL may be noise`（恶化量落在本次运行的轮间极差内），并且**所有**
指标级 FAIL 都被这样标记，`gate.sh` 把 bench 降为 WARN 而不是 FAIL。
明细仍然完整写在日志里；独占的基准机上不会出现这种降级。代价是"真实但
幅度小于宿主抖动"的回归会被降级，见 §8.3。这个降级**只在单次测量**
（`--retry 0`）时生效；默认的 3 次测量里同一指标每次都 FAIL 时，不再把它
当噪声（见下）。

**bench 也吃 `--retry`。** 默认 `--retry 2` 表示最多测量 3 次（同一份
编译出的 runner，每次重新采样）：

* 第 1 次就干净：`PASS`；
* 第 1 次红、后面某次绿：`WARN (flaky, cause=env)`，**不是 PASS**——同代码
  同二进制在共享 runner 上本来就会这样（Jetson 的 W1.p99 四次跑出
  -1.4% / +37% / +7.4% / +1.8%）；
* 3 次都红：按**每次尝试都失败**的指标（交集）判定。任何一个非 W2 指标在
  每次尝试里都超限 → `FAIL`；不同指标各红一次、没有交集的 → `WARN flaky`；
  只有 `W2.p99` 复现 → `WARN`（§8.10 的显式盲区）。

重试只能把 FAIL 降为 WARN，不能把 FAIL 洗成 PASS；runner 崩溃、超时、
bench_gate 输入错误不重试（没有指标级结论，重跑只会掩盖问题）。最坏情况
是 3 次测量，`--fast` 的 bench 时间从约 62 s 涨到约 186 s，只在第一次红时
发生。

**W2（1 MB / 10 Hz）在共享机器上没有判决力**：它每轮只有 50 个样本，
`p99` 实际上就是 `max`，一次 OS 调度抖动就能让 p99 翻倍。基线里 W2 的
轮间 p99 可以在 153–230 µs 之间跳。看到 W2 的 PASS/FAIL 都应该先看
`bench.log` 里的 `round-to-round spread` 和 `the FAIL may be noise`；
**不要因为 W2 是绿色就认为大帧路径没有回归**。真正有判决力的是 W1/W3
的 p50/p99 与 5 轮基线。

因此 `gate.sh` 对 W2 做了一处显式降级：如果复现（或单次测量）的指标级
失败**只有** `W2.p99`，该项记 WARN（cause=env），不阻断；`W2.p50` 失败仍
然是 FAIL。这是"共享机上的 W2 尾部不可判定"的工程选择，不是通过——
独占基准机上应该重打基线，让 W2.p99 也进入可判定区间。

### 3.6 shm

在所有测试之前拍一次 `/dev/shm` 里 `keel*` / `sem.keel*` 的快照，结束后再拍
一次，差集写进 `shm.log`：

* 运行前就存在的段：WARN（可能是别的 agent 的孤儿段）；
* 运行期间新出现的段：默认 WARN，`KEEL_GATE_STRICT_SHM=1` 时 FAIL；
* 没有段：PASS。

为什么默认不 FAIL：三台测试机是共享的（`GATE.md` 记录过同一个时段别人在
编译）。仅凭"快照差集"无法证明段是本门禁创建的，硬判 FAIL 会让门禁在共享
机器上随机变红，最后所有人都学会重跑——这比漏报更糟。

### 3.7 exe

`add_executable` 写了、二进制却没产出，说明构建系统坏了；而 `build` 项的
"81 targets, 0 error"看不出来——它数的是日志里 `Built target` 的条数，写进去
但没被 `all` 依赖的目标、`chmod -x` 掉的二进制、被 `EXCLUDE_FROM_ALL` 摘出去的
目标，都能让它保持全绿。

做法（不解析 `CMakeLists.txt`，全部以 CMake 自己说的话为准）：

```text
cmake --build build/gate/build --target help        # CMake 给出的目标清单
→ 每个有 CMakeFiles/<name>.dir 的目标（= 真的被编译的目标）：
    读 CMakeFiles/<name>.dir/link.txt
      `-o <artifact>`  → 产物名（可执行文件或 MODULE/SHARED 库）
      `ar qc <artifact>` → 静态库产物名
    产物不存在                   → FAIL（no binary）
    产物是 .a / .so              → 库：只要求存在
    产物是可执行文件             → 还要求 +x（chmod -x 就是被这一条抓住的）
```

为什么不用正则解析 `CMakeLists.txt`：条件分支、`keel_add_test` 这类包装、别名、
`EXCLUDE_FROM_ALL` 用文本匹配必然数错；`--target help` 是 configure 之后的事实。

**也不能靠"名字像不像库"来分类。** 第一版用 `lib<name>.a|.so` 猜，结果把
`MODULE` 库（dlopen 插件）全判成"缺二进制"——`set_target_properties(... PREFIX "")`
让插件产物叫 `keel_plugin_demo.so`，既没有 `lib` 前缀也不是可执行文件：

```text
[FAIL] exe            3/80 target(s) broken (no binary: keel_plugin_badabi keel_plugin_demo keel_plugin_noabi; see build/gate/exe.log)  [cause=code]
```

改成读 `link.txt` 之后是 `75 executables + 6 libraries, all present`。修好之后
再人为 `chmod -x build/gate/build/keel_bench`：

```text
[FAIL] exe            1/81 target(s) broken (not executable: keel_bench; see build/gate/exe.log)  [cause=code]
VERDICT: FAIL (1 failure)
```

第二条判据只告警、不影响退出码：**二进制产出了，但没有任何 ctest 用例执行它**，
也不在 `EXE_KNOWN_TOOLS`（`keel-cli` / `keel-run` / `keel-gen` / `keel_bench` /
`pipeline_ipc`）里，记为

```text
[WARN] exe            75 executables + 6 libraries, all present, 0s; 5 built but no ctest runs it: keel-cli keel-gen keel-run keel_bench pipeline_ipc  [cause=code]
```

这正是 `jit_w5` / `fuzz_yaml` 在 [57](57-test-calibration.md) 定案之前的形态：
只建不测，代码从未被执行过，门禁却全绿。只告警不 FAIL，是因为工具类目标本来就
可以没有测试；要收紧就往白名单之外加 `add_test`，而不是靠人记着。
上面那行是把 `EXE_KNOWN_TOOLS` 临时清空后跑出来的实测输出（退出码仍是 0）：
5 个工具类目标一个不少地被点出来。

### 3.8 headers

```bash
bash scripts/check_headers.sh     # 44 个公开头文件 × g++ -std=c++17 -fsyntax-only -Wall -Wextra
```

为什么需要这一项：公开头文件是 header-only 的主体，但**不是每个都被某个 `.cc`
include**。`runtime.h` 曾经 1960 行、83 KB，文档生成器把它的 11 个类、28 个方法列
得整整齐齐，而它当时编译不过——全仓库没有一处 include 它。`build` / `ctest` /
`asan` 三项只编"被 include 到的东西"，这个洞只有逐个 `-fsyntax-only` 才堵得上。
**文档能读 ≠ 能编译。**

判据：脚本退出码 0 且打出汇总行 `OK: N 个公开头文件全部自包含可编译`。有失败时
明细是 `1 of 44 public headers do not compile`（44 = 43 + 人为加进去的坏头），
`headers.log` 里有 `FAIL  keel/xxx.h` 和前 8 行编译器输出。环境问题（找不到
编译器、`include/keel` 不存在）时 `check_headers.sh` 退 2，本项记 FAIL、
cause=env——不能因为"工具没跑起来"就记绿。

排除项只写在 `check_headers.sh` 里（gate 不重复这套规则）：`keel/detail/`、
`keel/test/`（内部实现，不保证自包含）、`*_impl.h`（要被别的头在尾部包含的片段，
单独编必然失败）。

并行：默认 `-j $(nproc)`。x86/16 核实测 **2–3 s**（`-j 1` 串行是 17.5 s）；并行不
改变判据，只是把 43 次 fork 摊开——`--fast` 的预算靠的就是这 15 s。

### 3.9 format

```bash
clang-format --dry-run --Werror --style=file -- include/keel/<each>.h   # 44 个，逐个
```

* 范围 = `check_headers.sh --list`，和 headers 项是**同一批文件**（同一个排除规则、
  同一个数字），否则两行会慢慢漂开；
* `--dry-run --Werror`：不改工作区，也不接受"格式化之后就会过"的通过；
* **没装 clang-format 记 SKIP，不 FAIL**——三台测试机都没有它，这是已知情况；
* 版本太老（没有 `--dry-run`/`--Werror`）也 SKIP，并提示改用
  `scripts/check-style.sh --force-compare`；
* `.clang-format` 缺失 → FAIL（拒绝猜风格），与 `check-style.sh` 的语义一致。

明细里带版本号（`clang-format 18.1.3`），因为**各版本输出有差异**：同一份代码在
17 和 19 下可能一红一绿（`scripts/check-style.sh` 的注释、§10.4 都记着这件事）。
看到 format FAIL 先看版本，再决定改代码还是换格式化器。

这一项只覆盖"公开头文件"这一层；全仓库（`include/ src/ tests/ bench/ examples/
tools/`）的格式检查仍然是独立的 `scripts/check-style.sh`。

---

## 4. `--fast` 的时间预算

`--fast` 的设计目标（2026-12-16 修订）：**x86 基线机 2.5 分钟内**。三机实测
（同一套源码，
冷跑在早 5 分钟的快照上、热跑用最终树；rk3588 上有用户的 `qcar_*` 和两个
72 h soak，load 8–11）：

| 机器 | 冷跑（`-Fresh`） | 热跑（增量构建） | 热跑分项 |
|---|---|---|---|
| x86（16 核，gcc 13.3，load 0.05） | 225 s | 145 s | build 9 + ctest 39 + asan 7 + xproc 28 + bench 62 |
| jetson（14 核，gcc 13.3，load 0.3） | 236 s | 167 s | build 2 + ctest 43 + asan 32 + xproc 28 + bench 62 |
| rk3588（8 核，gcc 11.4，load 8.5） | 671 s | 282 s | build 1 + ctest 71 + asan 104 + xproc 34 + bench 71 |

**为什么把目标改成 2.5 分钟，而不是继续减项：** x86 的 145 s 是**空闲**
（load 0.05）下测的，不是宿主负载：build 9 + ctest 39 + asan 7 + xproc 28 +
bench 62。旧版的 100–107 s 对应 40 个 fast 测试（ctest 16–25 s）；现在
fast 测试是 49 个，ctest 固定在 39–43 s，这部分是测试覆盖增长的结构性成本，
不该靠删测试补回来。三个候选：

1. **bench 3→2 轮**：省约 21 s，49 测试时 145→124 s，确实能落进 2.5 分钟。
   但 `--fast` 现在就是 3 轮（"5→3" 已经做过了，不是待选项）；再降到 2 轮会
   把中位数变成两个值的平均，轮间极差只剩一个差值，`bench_gate.py` 的
   `rounds 5 -> 2` 不可比 WARN 也更刺眼。噪声变大后失败会触发重测（每次
   41–62 s），平均耗时反而可能超过 3 轮。为省 21 s 削弱统计口径，不划算。
2. **bench 移出 `--fast`**：确实能到 83 s，但 `gate_all.sh` 固定用 `--fast`
   驱动三台测试机，CI 的 fast job 也只调用 `--fast`——这等于把刚修好的性能
   门禁从快跑里删掉，而不是让它变快。full job 仍会跑 bench，但反馈延迟到
   90 分钟级；这是覆盖回退，不采纳。
3. **目标改成 2.5 分钟**：当时的六个检查项全保留（现在九项，见 §4.1），49 个 fast 测试时 x86 空闲热跑
   145 s 落在 150 s 的 SLO 内；GitHub 托管的 `ubuntu-latest` 因为没有匹配
   CPU 的基线，bench 在测量前就 `SKIP`，fast job 反而约 83 s。代价是"2 分钟"
   这个旧数字不再成立——这里明确写出来，不默默放宽。

2.5 分钟是**开发机 SLO**，不是 CI 超时：CI 的 fast job 上限是 25 分钟。
bench 最坏情况（第 1 次红、重试到 3 次）会再多约 124 s，合计约 270 s；
这只在第一次测量真的 FAIL 时发生。

本次修复的最终 x86 复测（load 0.94，56 个 fast 测试）是 **142 s**，其中
ctest 45 s、asan 7 s、xproc 27 s、bench 63 s；同一棵树在 load 6.3 时是
157 s，49 个测试时是 145 s。2.5 分钟的 SLO 在空闲时满足，宿主负载会再吃掉
10–15 s。`--fast` 的目标必须跟着 fast 测试数和宿主负载读；测试集再涨时要么
重估目标，要么削减覆盖，不能把超时当成没发生。

`--fast` 裁掉了三样东西，这是它比全量门禁快的原因：

1. `ctest` 只跑 `fast` 标签（不含 soak / fuzz / stress / 慢基准）；
2. ASan 只构建并运行 12 个关键测试，而不是全部；
3. bench 每个负载只跑 3 轮（基线是 5 轮，统计噪声更大，见 §8.2）。

需要完整结论时用无参数的 `gate.sh`；CI 的 full job 就是这么做的。

### 4.1 加入 `exe` / `headers` / `format` 之后（2026-12-16）

同一台 x86（16 核、59 个 fast 测试、load 8.3/12.9/11.4）的 `--fast` 全表**每项自己
的计时**加起来是 158 s：

| 项 | 耗时 | 说明 |
|---|---|---|
| `build` | 1 s | 增量构建（81 targets）；冷构建约 28 s |
| `exe` | 1 s | 只读：`--target help` + 每个目标的 `link.txt` + 一次 `ctest --show-only` |
| `headers` | 2 s | 42 个头 × 16 路并行（串行 17.5 s，§3.8） |
| `format` | 0 s | 测试机没有 clang-format → SKIP；装了约 2 s |
| `ctest` | 58 s | 59 个 fast 测试 |
| `asan` | 7 s | 12 个关键测试（热构建） |
| `xproc` | 27 s | 36 次运行 |
| `bench` | 62 s | 3 轮，无重试 |

新增三项的边际成本是 **3 s**（`exe` 1 + `headers` 2 + `format` 0，都取自上表的分项
计时，没有分摊到其它项里）。若测试机装了 clang-format，再加约 2 s。

158 s 里的大头是 ctest 58 s 与 bench 62 s，**不是这次加项造成的**：`--fast` 的 fast
测试从 56 涨到 59，同一台机器上 ctest 就从 45 s 涨到 58 s；同一时刻 load 是 8–13。
按空闲宿主的 ctest（45 s / 56 测试）推算，这棵树空闲时约 147 s，仍在 2.5 分钟 SLO
内；共享机负载会再吃掉 10–15 s，这一点 §4 前面已经写明，不是新问题。

如果一定要在负载下也压回 150 s，能动的都不是这次新加的项：

1. `headers` 已经是并行 + 只做 `-fsyntax-only`，再省只能减少覆盖（只查"被 include
   的头"等于取消这一项）；
2. `format` 在没有工具的机器上已经是 0 s，不需要挪进 `--full`；
3. `exe` 已经只读，没有可省的时间；
4. 真正的大头只有 bench 3→2 轮（省约 21 s，但削弱统计口径，前面论证过不划算）
   或 `ctest -j` 并行（省得更多，但测试之间有固定 `/dev/shm` 段名，并发会互相抢，
   见本文件开头的"不要并发跑两个 gate"）。

结论：**2.5 分钟 SLO 的形状不变，三项的新增成本 3 s**；超出的那几秒来自测试数
增长与宿主负载，不该算在新项账上，也不该为了 8 s 去砍任何一项。

同一棵树在共享机抖动时的实测（同一天，load 3.8–9.9）：`--fast` 总耗时 **285 s**，
其中 bench 两次 FAIL、第 3 次通过（`WARN flaky`）用了 183 s，asan 的 `ring_test`
重试一次（10 s）。这不是新增项造成的，而是既有 `--retry` 的已知代价（§8.9、§4
前面写的"bench 最坏情况约 270 s"）。**新三项在任何情况下都只占 3 s。**

---

## 5. 超时

每个项目都有独立的 GNU `timeout`；一个测试挂住不会卡死整个门禁。默认值：

| 项目 | `--fast` | 全量 | 环境变量 |
|---|---|---|---|
| build | 300 s | 1200 s | `KEEL_GATE_BUILD_TIMEOUT` |
| exe | 60 s | 120 s | `KEEL_GATE_EXE_TIMEOUT` |
| headers | 180 s | 600 s | `KEEL_GATE_HEADERS_TIMEOUT` |
| format | 60 s（每个文件） | 120 s（每个文件） | `KEEL_GATE_FORMAT_TIMEOUT` |
| ctest | 300 s | 2400 s | `KEEL_GATE_CTEST_TIMEOUT` |
| asan | 600 s | 3600 s | `KEEL_GATE_ASAN_TIMEOUT` |
| xproc | 300 s | 900 s | `KEEL_GATE_XPROC_TIMEOUT` |
| 单个跨进程用例 | 180 s | 180 s | `KEEL_GATE_XPROC_TEST_TIMEOUT` |
| bench | 300 s | 1200 s | `KEEL_GATE_BENCH_TIMEOUT` |
| shm | 60 s | 120 s | `KEEL_GATE_SHM_TIMEOUT` |

另外：

* `ctest` 传 `--timeout`（fast 120 s / 全量 300 s），没有显式 `TIMEOUT`
  属性的测试也有兜底；带 `TIMEOUT` 属性的测试仍以自己的属性为准。
* `timeout --kill-after=15s`：先 TERM，15 s 后 KILL，避免测试进程忽略 TERM。
* `gate_all.sh` 还有单机外层超时（默认 1200 s，`--timeout` 可改）。
* `--retry N` 会给重试额外的超时预算：ctest 每次 `-R <失败名>` 重跑重新计
  `CTEST_TIMEOUT`，bench 每次重测重新计 `BENCH_TIMEOUT`。默认 2 次重试意味着
  最坏情况是首次 + 2 次重跑。

环境变量覆盖示例：

```bash
KEEL_GATE_CTEST_TIMEOUT=600 bash scripts/gate.sh --fast
```

---

## 6. 失败怎么定位

日志按项目分文件，失败时终端也会打印尾部：

```text
build/gate/build.log    configure + 编译
build/gate/exe.log      目标清单快照（exe-targets.txt）与产物检查
build/gate/headers.log  44 个头逐个 -fsyntax-only 的完整输出
build/gate/format.log   clang-format 版本、逐文件诊断（每个文件最多 4 行）
build/gate/ctest.log    ctest 完整输出（含失败测试名）
build/gate/asan.log     ASan 构建 + 测试 + sanitizer 报告
build/gate/xproc.log    每个跨进程用例一段
build/gate/bench.log    runner 输出 + bench_gate 逐指标判定（所有尝试串在一起）
build/gate/bench-attemptN.log  第 N 次 bench 测量 + 判定的原始日志
build/gate/bench-retryN.json   重测 N 的原始结果（bench-current.json 是第 1 次）
build/gate/shm.log      前后快照与差集
build/gate/summary.txt  最近一次的表格
```

新三项都可以绕过整条门禁单独复现：

```bash
bash scripts/check_headers.sh              # 等价于 headers 项的判定
bash scripts/check_headers.sh --list       # format 项用的同一份文件清单
bash scripts/check_headers.sh -v -j 1      # 串行 + 逐个头的结果
cmake --build build/gate/build --target help   # exe 项的目标清单来源
grep ORPHAN build/gate/exe.log             # 只建不测的目标（WARN 的完整名单）
```

常用复现命令：

```bash
# 只重跑失败的 ctest（按名字；不要用 --rerun-failed，理由见 §3.2）
ctest --test-dir build/gate/build -R '^(context_call_test|yaml_test)$' --output-on-failure
# 单独调试一个测试
ctest --test-dir build/gate/build -R '^service_test$' -V
# 只重跑 ASan 的一个测试
ctest --test-dir build/gate/asan -R '^shm_rtt_test$' --output-on-failure
# 重跑基准
python3 tools/bench_gate.py --select-baseline      # 看本机应该用哪个基线
build/gate/bin/bench_runner --out /tmp/cur.json --rounds 5
python3 tools/bench_gate.py --baseline bench/baseline-x86_64.json --current /tmp/cur.json
```

`build/gate/` 是门禁独占目录，不会碰 `build/linux`、`build/sanitize` 等
已有构建；需要干净构建时 `rm -rf build/gate`，不要删整个 `build/`。

---

## 7. 三机汇总 `gate_all.sh`

```bash
bash scripts/gate_all.sh
bash scripts/gate_all.sh --hosts x86,jetson
bash scripts/gate_all.sh --no-push          # 复用远端已有代码
bash scripts/gate_all.sh --out build/gate/all.txt
```

流程（每台机器独立，失败不阻断后面的机器）：

1. 用 `remote.sh`（Linux/macOS）或 `remote.ps1`（Windows 工作站，从 Git Bash
   调用时自动关闭 MSYS 路径转换）推送工作区到 `/tmp/keel-gate`；
2. 在远端仓库根目录执行 `bash scripts/gate.sh --fast`；
3. 解析远端表格，汇总主机 / 架构 / 各项目状态。

```text
host      arch      build  ctest   asan   xproc   bench   shm    verdict
x86       x86_64    PASS   49/49   PASS   36/36   PASS    PASS   PASS
jetson    aarch64   PASS   49/49   PASS   36/36   PASS    WARN   PASS
rk3588    aarch64   PASS   49/49*  PASS   36/36   PASS†   WARN   PASS
```

这是 2026-12-16 的实测结果：热跑用最终冻结快照（11:50:55，233 个文件，
聚合 SHA256 `9877e5ad…`），冷跑用早 5 分钟的同一套源码快照（只差 5 个
文件，构建目标数相同）；每台先 `-Push -Fresh` 冷跑，再原地热跑；推送串行。
跑的时候仓库仍有其他 agent 在改，表只代表这份快照：

* `ctest` 是 49 个 fast 测试；`xproc` 是 36 次运行（9 用例 × 2 轮 ×
  {normal,taskset}），不是 6 个。`gate_all.sh` 的汇总表没有 `shm` 列，
  上表的 `shm` 来自各机 `build/gate/summary.txt`。
* `*` 有重试：rk3588 的 `scheduler_test` 在 load 8.5 下失败一次、重跑通过
  （`WARN cause=env`，不是干净的绿）；jetson 的最终热跑没有重试（另一个
  时刻的 run3 曾有 `shm_ring_test` 1 次重试，也是 env）。
* `†` rk3588 的 bench 是**空判**：它用的是 Jetson 的
  `baseline-aarch64.json`，CPU/编译器指纹不同，`bench_gate.py` 把 6 个
  指标全标成 `not gated` 并返回 0，`gate.sh` 记 PASS。实测 W1.p99 288 µs、
  W3.max 11 ms 全是负载噪声，不能当性能结论（§3.5）。该缺陷已在本次修复中
  关闭：`gate.sh` 现在按 CPU 指纹选中 `baseline-aarch64-rk3588.json`，见下方
  复测。
* x86 的 bench 只判了 2/6 个指标（W1.p50、W3.p50），其余标成 not gateable；
  空闲热跑里这两项是改善（-10.3% / -11.7%），之前 load 10–15 的热跑是
  +3.7% / +0.8%。
* jetson 四次运行里只有 1 次 bench FAIL（**W1.p99 +37%**，load 2.15）；
  冷跑、run3 和最终热跑同代码同二进制都通过（-1.4% / +7.4% / +1.8%）。
  FAIL 时 p50 反而 -10.9%，说明是宿主抖动而不是代码回归。当时 bench 没有
  重试，单次 FAIL 无法自愈——这是 §9.1 的 CI 阻塞项之一，现已修复（见下方
  复测）。
* rk3588 全程 load 8.5–11（用户的 `qcar_*` + 两个 72 h soak），冷跑 671 s、
  热跑 282 s；ctest 71 s、ASan 104 s（冷跑 263 s）、build 冷跑约 200 s
  （默认超时 300 s），已经接近超时线，但没有 FAIL。

**2026-12-16 修复后复测**（同一套源码继续被并行修改，此时 fast 测试已从
49 涨到 56；x86 是增量热跑，rk3588 是 `-Push -Fresh` 冷跑）：

```text
x86    PASS  build 74 targets  ctest 56/56 45s  asan 12/12 7s  xproc 36/36 27s
             bench PASS  worst W1.p50 -6.3%, coverage 2/6, 63s
             shm clean        总耗时 142s（load 0.94；load 6.3 时 157s）
rk3588 PASS  build 74 targets  ctest 56/56 103s (2 retry, flaky: jit_w5)
             asan 12/12 284s (1 retry, flaky: shm_ring_test)  xproc 36/36 32s
             bench PASS  worst W2.p50 -1.2%, coverage 1/6, 70s
             shm 1 pre-existing 总耗时 742s（load 8.46，冷构建）
```

* rk3588 的 bench 基线现在是 `baseline-aarch64-rk3588.json`（日志开头有
  `# baseline:` 行），`coverage` 是 **1 of 6** 而不是 0：这颗 SoC 的时钟步进
  291 ns，W1/W3 的 p50 被量化成常数、p99 波动 197%–1983%，基线只把
  `W2.p50` 标成可门禁。读 `PASS` 时必须带上 `coverage 1/6`——它只证明
  大帧 p50 没有回归，不证明 W1/W3。
* 重试行为在同一台 x86 上用临时 shim 验证过（只改远端工作副本，不改仓库）：
  第 1 次人为 FAIL、第 2 次真实通过 → `WARN flaky: W1.p50 on attempt 1,
  PASS on attempt 2/3`；连续 3 次人为 FAIL → `FAIL W1.p50 regressed in all
  3 attempts`。前者不会记 PASS，后者不会被重试洗掉。
* 空判路径也做了端到端验证：把 `baseline-x86_64.json` 的所有指标临时改成
  `gated: false` 后，bench 行是
  `[WARN] bench N/A (not comparable): coverage 0/6 gated`，整张表是
  `VERDICT: PASS (1 warning, bench N/A)`，退出码仍是 0——CI 不会因此变红，
  但 summary 不能再被读成性能通过。
* 完全没有匹配基线时：`[SKIP] bench N/A: no baseline calibrated for
  x86_64/Intel(R) Xeon(R) w7-2495X ...`，bench 在测量前就退出（该次总耗时
  72 s，没有 62 s 的 bench），整张表是 `VERDICT: PASS (bench N/A)`。

关键约束：

* **不用 `-Fresh`**：`/tmp/keel-gate` 保留增量构建，`--fast` 才有意义。
  代码通过 tar 覆盖更新；只有需要彻底干净时才手工删远端目录。
  本文的三机实测为了量冷构建，先用 `-Push -Fresh` 冷跑再原地热跑；
  日常 `gate_all.sh` 仍然不加 `-Fresh`。
* 推送失败、远端没有输出、或超时：该行标 `UNREACH` / `TIMEOUT`，其余机器
  继续跑。
* 不要在同一台机器并发跑两个 gate：`pipeline_ipc` 使用固定共享内存段名。

`gate_all.sh` 的汇总表**没有** `exe` / `headers` / `format` 三列（它的列固定为
6 项，`gate_all.sh` 本次没改）。三台机器上这三项的结论要看各机的
`build/gate/summary.txt`；要进汇总表就得改 `gate_all.sh`，那是另一件事。

---

## 8. 最容易被绕过的地方

这一节是给自己挑刺。按"绕过成本从低到高"排序。

### 8.1 `--skip-asan` / `--skip-bench` 是显式后门

两个开关的存在是为了"机器被占满时先看其它项"，但它们确实能让红变绿。
**CI 不使用任何 `--skip-*`**；`gate_all.sh` 固定跑 `--fast`，也不透传
skip 开关。如果有人在本机用 skip 跑出绿色，那个绿色不代表门禁通过。

建议的团队规则：PR 里贴出的表格如果带 `SKIP`，必须同时贴出跳过原因。

`--skip NAME` 和 `--fast` 的实验性测试列表是同一类口子：把 `phase_test`
从快跑里拿掉，等于快跑不覆盖相位锁。它仍在无参数的完整门禁和 CI 的 full
job 里跑；但只看 fast 的人不会知道。实验列表必须随测试成熟而清空。

### 8.2 `--fast` 的 ASan 只覆盖 12 个测试

这是最实质的覆盖缺口。数据面、跨进程、服务、参数这些高风险路径在，
但 `soak_test`、`fuzz_*`、`ring_stress`、`lvis_*` 的 ASan 只在全量模式跑。
`--fast` 是"提交前快速反馈"，不是"发版证据"。

同理，`--fast` 的 bench 只跑 3 轮（基线 5 轮），中位数对噪声仍然敏感；
一次 `+13%` 的 WARN/FAIL 可能只是宿主在编译。看 `bench.log` 里的
`round-to-round spread` 行再决定是否相信它。`bench_gate.py` 自己有
"may be noise" 诊断时，`gate.sh` 会把 bench 降为 WARN（§3.5）——这既是
降噪，也是一个真实的漏报口子。默认 `--retry 2` 会重测：第一次红、后面绿
只记 WARN flaky；只有同一指标在每次测量里都 FAIL 才判 FAIL，而且这时不再
套用单次的 may-be-noise 降级。

### 8.3 基准的"重打基线"是最容易的作弊面

`bench/baseline-*.json` 是提交进仓库的。把基线重打成当前较慢的结果，门禁
立刻变绿。`bench/GATE.md` 要求重打基线必须把 diff 贴进 PR 并 review，
但**脚本无法强制**这件事。可核查的信号：

* `platform` 字段（CPU / 编译器 / 轮数）是否与目标机一致；
* `WARN platform ... baseline may be stale` 行；
* 同一份二进制的重复运行是否稳定。

### 8.4 删除测试不会让门禁变红

`ctest` 的汇总行只说"注册了多少、过了多少"。把 `keel_add_test(...)`
删掉一个，`47/47` 依然 100% 通过。当前门禁**没有**把"期望测试数"钉死
（硬编码测试数会在每次新增测试时误报）。补偿手段是 code review 看
`CMakeLists.txt` 的 diff，以及 CI 里 `full` job 必须存在。

要更硬，可以后续加 `KEEL_GATE_MIN_TESTS`（低于阈值即 FAIL）或从
`tests/*.cc` 的 glob 推导期望数；本版没有做。

2026-12-16 起的 `exe` 项把其中**一半**变可见了：如果 `add_test` 被删掉而
`add_executable` 还在，那一行会变成 `WARN ... built but no ctest runs it: xxx_test`
（§3.7）。两个都删掉的话，仍然只能靠 review——这条口子没有关。

### 8.5 `shm` 默认只 WARN

共享机器上无法归因，于是本次运行期间新出现的段也只 WARN（§3.6）。真正
的段泄漏会被记录、但不会阻断。独占的基准机应设 `KEEL_GATE_STRICT_SHM=1`。

### 8.6 `gate_all.sh --no-push` + 陈旧远端目录

`--no-push` 会复用远端上一次的代码。如果忘了推，跑的是旧代码，表格却
显示 PASS。默认行为是每次都推；`--no-push` 只应在明确知道远端代码就是
当前 HEAD 时使用。

### 8.7 增量构建目录可能掩盖"干净构建"问题

为了 `--fast` 的速度，`build/gate/build` 会保留。增量构建对日常开发是
对的，但 CMake cache / 生成文件损坏、或者依赖了残留产物时，只有
`rm -rf build/gate` 后的冷构建能暴露。建议每周至少一次干净全量
（CI 的 full job 是干净 runner，天然覆盖）。

### 8.8 超时把"挂住"变成"失败"，但不会告诉你原因

所有项都有超时，所以挂住不会拖死门禁；代价是日志可能停在半截。看到
`timed out` 时先看日志最后一条 `Start`：是测试本身死锁，还是机器被别的
负载压住。`--fast` 的 2 分钟目标不包含这种排查时间。

### 8.9 重试会把"不稳定"洗成 WARN

`--retry 2` 之后，第一次红、后面绿的测试只记 `WARN (flaky)`，退出码仍是
0。它诚实标记了 flaky，但**一个每三次才失败一次的并发缺陷也可能这样被
放过**。判断依据是 `ctest-retry*.log`：如果同一个测试反复以同一种方式失败，
不要把它当环境噪声；把 `--retry 0` 跑一次看它是否稳定复现。

bench 的重试是同一逻辑：3 次测量里只要有一次干净就只记 `WARN (flaky)`，
**不会记成 PASS**；3 次都失败且同一指标每次都在交集里才 `FAIL`。因此一个
每 3 次才复现一次的 p99 回归会被降为 WARN——这是可接受的噪声代价；但一个
稳定复现的回归不会被"取较好值"洗掉。要检查某个 WARN 是否真实，跑
`--retry 0` 看单次结果。

2026-12-16 之前还有一层更糟的问题：重试用 `ctest --rerun-failed`，在带
`-L/-E` 的首次运行后会按编号重跑成别的测试（§3.2），真失败会被记成 flaky
WARN。现在重试命令是 `ctest -R <失败名>`；`ctest-retry*.log` 里出现的测试名
就是真正失败的那一个，这层误判已经关掉。

### 8.10 W2.p99 是显式盲区

为了不让共享机的 W2 尾部抖动把门禁随机打红，`gate.sh` 在"全部失败都只是
`W2.p99`"时只记 WARN（§3.5）。代价很直接：**1 MB 大帧路径的 p99 回归
不会被 fast 门禁拦住**。W2.p50 仍然判 FAIL；真正要守大帧尾部，必须在
独占基准机上重打基线，并把 W2 从"不可判定"名单里移出去。

### 8.11 新三项（exe / headers / format）各自的盲区

这三项都**不运行代码**，边界必须写清楚，否则会被当成比实际更强的证据：

* **`headers` 只查"自包含可编译"**：`g++ -std=c++17 -fsyntax-only` 过了，不等于
  在 C++20 / clang / MSVC 下也能过，更不等于模板被实例化过（模板里的错误只有用
  到才报）。它是"没被任何 `.cc` include 的头也至少被编译器看过一遍"的兜底，不是
  跨编译器保证。
* **`format` 在没装 clang-format 的机器上恒为 SKIP**：三台测试机都是这样，所以
  在三台机器上跑出的绿**不含任何格式证据**；`--fast` 的绿色不能证明提交符合
`.clang-format`。即使跑起来，也只覆盖 44 个公开头文件（`src/`、`tests/`、
  `tools/` 的格式仍归 `scripts/check-style.sh`）。
* **`exe` 只证明产物存在且可执行，不证明它能跑**：一个一启动就崩的二进制在这里
  是 PASS（能跑归 ctest / xproc 管）；`build/gate/bin/bench_runner` 这种门禁自己
  现编的二进制也不在它的清单里。
* **`exe` 的"孤儿"判据只覆盖"target 还在、`add_test` 没了"**：两个一起删，门禁
  全绿（§8.4"删掉测试不会让门禁变红"这类问题在这里只补了一半）。

---

## 9. CI

`.github/workflows/ci.yml` 的两个 C++ job 都只调用 `gate.sh`：

```yaml
fast:
  run: bash scripts/gate.sh --fast --out build/gate/summary.txt
full:
  run: bash scripts/gate.sh --skip-soak --out build/gate/summary.txt
```

`fast` 是 PR 的主门禁（25 分钟上限），`full` 覆盖全量 ctest + 全量 ASan
（90 分钟上限）。两个 job 都上传 `build/gate/*.log` 与 `summary.txt`，
失败时不用重新跑就能看到逐项日志。`exe` 项另外在 `build/gate/` 下留
`exe-targets.txt`（目标清单快照）和 `exe-ctest.json`（ctest 的命令清单）——
这两个不在 `*.log` 通配里，需要时按 `exe.log` 里的名字手工取。

CI 不使用 `--skip-asan` / `--skip-bench`。`--skip-soak` 只排除 2 分钟的
`soak_test`，其余全量；72 h 长稳本来就不在 CI 里。
`fast` 会默认排除实验性的 `phase_test`（§3.2）；`full` 不排除，因此
phase 锁的回归最终会被 full job 拦住。

### 9.1 现在能不能进 CI（2026-12-16 结论）

**可以作为 required gate 进 CI（`fast` 必须先跑稳），但性能门禁在云端
runner 上是 N/A，不是绿。** 逐条状态：

| # | 放行条件 | 2026-12-16 修订后的状态 |
|---|---|---|
| 1 | 2 分钟目标 | **已修订**：目标改为 x86 基线机 2.5 分钟（§4）。这是明确记录的 SLO 调整，不是 gate 能力变化 |
| 2 | bench 空判 | **已修复**：`gate.sh` 按 arch + CPU 指纹选基线；`bench_gate.py` 在 `coverage == 0` 时退出 **3**，`gate.sh` 记 `WARN N/A (not comparable)` 或 `SKIP`，绝不记 PASS |
| 3 | bench 无重试 | **已修复**：`--retry` 覆盖 bench；只有同一指标在**每次**测量里都 FAIL 才判 FAIL，第一次红/后面绿 = `WARN flaky`，不是 PASS |
| 4 | 4 vCPU 冷跑超时未验证 | **仍开放**：build 300 s / ASan 600 s 的冷构建没有在 4 vCPU 上实测。这是 required gate 唯一还没量过的运行前提 |
| 5 | 代码树稳定 | **CI 天然满足**：干净 checkout；本地门禁被并行编辑污染不是门禁缺陷 |
| 6 | 三机矩阵不进 GitHub CI | **不变**：jetson / rk3588 仍是自托管 nightly；rk3588 跑前看 load |
| 7 | `headers` 必须 PASS | **已满足**：44 个公开头文件 2–3 s 全绿（2026-12-17 复测 `OK: 44 个公开头文件全部自包含可编译`）。人为新增一个"没有任何东西 include 的坏头文件"→ `FAIL 1 of 44 public headers do not compile`，退出码 1（§3.8） |
| 8 | `format` 可以是 SKIP，但不能被读成通过 | **已满足并写明**：没装 clang-format 记 SKIP（§3.9、§8.11）。云端 runner 自带 clang-format 时会真跑；版本差异导致的 FAIL 先看明细里的版本号，再决定改代码还是换工具 |
| 9 | `exe` 必须 PASS | **已满足**：81 个目标 = 75 可执行 + 6 库，全部存在。人为 `chmod -x` → `FAIL 1/81 target(s) broken`，退出码 1（§3.7） |

**bench_gate.py 的退出码语义（这次修的就是它）：**

| 退出码 | 含义 | 读法 |
|---|---|---|
| `0` | 至少一个指标被判且无 FAIL | 通过 |
| `1` | 至少一个指标 FAIL | 回归 |
| `2` | 输入错误 / runner 失败 | 门禁本身坏了，不是性能结论 |
| `3` | **NOT COMPARABLE**：无匹配基线或 `coverage: 0 of N` | **N/A，不是通过** |

`gate.sh` 自己的退出码仍是 `0`（无 FAIL；WARN/SKIP 不阻断）、`1`（有 FAIL）、
`2`（用法/缺工具）。bench 的 `3` 不会直接冒泡成 gate 退出码——它先被翻译成
表里的 `WARN`/`SKIP`；这样 `ubuntu-latest` 上的 bench 不会随机打红 required
check，但 summary 里必须读作 N/A。

结论：

* **可以进**：`fast` 作为 PR required check、`full` 作为全量 required / nightly。
  空判和单次抖动这两个"红/绿都不可信"的问题已经处理；`ubuntu-latest` 上
  bench 会在测量前 SKIP，不再产生假绿。
* **但 CI 的快速门禁里没有性能结论**：云端 runner 的 CPU 与任何提交的基线都
  不匹配，bench 恒为 `SKIP (N/A)`。要把性能当 required，需要自托管、
  已标定的 runner（或按 runner 标签显式给基线），那是 `ci.yml` 的改动，
  不在本次范围。
* **进 required 之前做一次 4 vCPU 冷跑**：确认 build < 300 s、ASan < 600 s；
  只影响 CI runner 规模，不影响本机门禁结论。
* **新增三项改变的是"哪类缺陷能在提交前被发现"**：`headers` 让"头文件没人
  include 且编不过"（runtime.h 那一类）第一次进了门禁；`exe` 让"声明了目标却没
  产物 / 只建不测"有了信号；`format` 只在装了 clang-format 的机器上提供证据，
  三台测试机上的绿**不含格式结论**。

---

## 10. 维护

### 10.1 新增一个 ctest 测试

不需要改 `gate.sh`。`ctest` 项自动包含它；如果它属于跨进程关键路径，
把它加进 `XP_SUITES`（§3.4），否则至少会被全量 ctest 覆盖。
新增的测试目标也会自动进入 `exe` 项的清单：二进制没产出会 FAIL，只有
`add_executable` 没有 `add_test` 会 WARN（§3.7）。

### 10.2 新增一个门禁项

在 `gate.sh` 里写一个 `item_xxx()`，内部用
`timeout ... <command> >>"${GATE_DIR}/xxx.log"`，结束时调用
`record xxx PASS|FAIL|WARN|SKIP "detail"`，然后在主流程里调用它。
`record` 会自动累计失败数并生成表格行。

三条现成的写法可以直接照抄：

* 外部脚本型（判据留在脚本里）：`item_headers` 调 `scripts/check_headers.sh`，
  gate 只翻退出码和一行汇总（§3.8）；
* 只读检查型：`item_exe` 不编译、只读构建目录（§3.7）；
* 可选工具型：`item_format` 找不到工具就记 SKIP，绝不记 PASS（§3.9）。

别忘了在有超时的 `timeout` 之外再给一个 `KEEL_GATE_XXX_TIMEOUT`，并在
§5 的表里登记——没有超时的门禁项就是能把整条门禁拖死的项。

### 10.3 基线过期

按 `bench/GATE.md` 第 6 节重打本机基线（`bench/baseline-<arch>.json`；同一
架构有多台机器时用 `baseline-<arch>-<machine>.json`），把 diff 贴进 PR。
`gate.sh` 只会选中 `platform.arch` + `platform.cpu` 与本机一致的基线；换机器
后旧基线不会被自动接受，bench 会记 `SKIP (N/A)` 直到本机基线提交进来。

### 10.4 已知不在门禁里的事

以下工具与维度仍然在 `gate.sh` 之外：

| 工具 | 为什么不在门禁里 |
|---|---|
| `scripts/sanitize.sh --tsan` | TSan 构建与运行时间长，且需要 `setarch -R`；单独跑 |
| `scripts/leakcheck.sh` | fd / 段 / 堆的长跑探针，分钟级 |
| `scripts/analyze.sh` | GCC `-fanalyzer` 静态分析，与构建时间同量级 |
| `scripts/check-style.sh` | 全仓库（`include/ src/ tests/ bench/ examples/ tools/`）的格式检查；gate 的 `format` 项只覆盖 44 个公开头文件 |
| `scripts/check_posix.sh` | 交叉编译 / 容器环境的轻量自检 |
| 文档里的 C++ 代码示例 | **从未编译**：`docs/` 与 `README.md` 里的代码块没有任何检查。"文档写得漂亮、代码编不过"正是 runtime.h 的教训，这一维度目前只有人读 |
| `gate_all.sh` 的三机汇总表 | 列固定为 6 项，新三项不进表（§7） |
| README / 文档里的数字 | "81 targets"、"59/59"、"72 个 CTest" 这类数字靠人手写，门禁不核对文档与实现的漂移 |

门禁的目标是"每次提交都能跑"，不是把所有工具塞进一条命令。
