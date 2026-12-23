# 70 · RK3588 整树复验（aarch64 / g++ 11.4.0 / 62 项 ctest）

> 平台：Linux（aarch64，RK3588 / Orange Pi 5 Max，8 核）。验证状态：**整树已复验，1 项时序测试红**。
> 最后同步：2026-12-16 14:28 快照。Release 构建；62 项 ctest 中 61 项通过、`phase_test` 失败（负载导致，§6.1）。
> 本文**没有改任何产品/测试代码**，也没有改 `scripts/remote.ps1` / `remote.sh`。

本文回答四个问题：

1. 当前整棵树在 **GCC 11.4**（比基线 GCC 13.3 老两个大版本）上能不能用 `-Werror` 编过？→ 能，0 warning / 0 error（§4）。
2. 62 项 ctest 的真实结果是什么？→ 61 过 1 红，红的是时序判据（§5、§6）。
3. 这一轮新代码有没有引入 **GCC 11.4 不支持**的 C++17 特性？→ 没有（§7）。
4. 项目对编译器的最低要求变了吗？→ **没变，仍是 GCC 11**；但这轮把"GCC 11 门槛"从 2 处调用点扩到了 3 处（§8）。

---

## 1. 结论摘要

| 问题 | 答案 | 证据 |
|---|---|---|
| `cmake 3.22.1` 能否 configure？ | **能**，无需改动 | §3，62 项测试全部注册 |
| Release + `-Werror` 能否构建？ | **能，0 warning / 0 error** | §4，75 个 `.o`、65 个可执行文件、245 s（load 8.9–12.3） |
| 62 项 ctest 的真实结果 | **61 通过 / 1 失败**；失败是 `phase_test` 的 p99 判据 | §5、§6.1 |
| 四个重点测试 | `fault_matrix` 三次 20 302–20 316 断言 **0 失败**；`graph_test` 352 项检查（偶发 1 项墙钟下界失败）；`scheduler_test` 10 次中 4 次失败（步数下界）；`service_test` 全过 | §6 |
| 跨进程套件（`docs/54`） | `xproc.sh` **27/27**，torn=0，flaky=0，`/dev/shm` 泄漏=0 | §6.8 |
| 有没有 GCC 11.4 不支持的 C++17 特性？ | **没有**。没有 C++20 语法/头文件；唯一"晚实现"的 C++17 库设施是浮点 `charconv`，GCC 11 起就有 | §7.1、§7.2 |
| GCC 11.4 vs 13.3 的可观察差异 | **编译期 0 差异**；运行期没有发现语义差异。所有红项都能用"宿主负载"解释，且同一二进制的中位数指标仍是干净的 | §7.3–§7.5 |
| 编译器最低要求变了吗？ | **没变：GCC ≥ 11（libstdc++ 11）**；本轮新增的 `yaml.h` 又加了一处浮点 `from_chars`，门槛更硬 | §8 |
| 负载 / 温度 / `/dev/shm` | load 7.9→12.3→7.8；温度 69.3–75.8 °C；`/dev/shm` 只剩 72 h soak 的 164 KB，测试零残留 | §2、§9 |

一句话：**这棵树在 GCC 11.4 上是"编译全绿、功能面全绿、时序面在 soak + 机器人常驻负载下按预期红"**。没有出现任何"老编译器编不过 / 编过了但语义不同"的证据。

---

## 2. 环境与条件（`conditions_delta`）

**这一节的数据不是干净环境测出来的，不要当成基准性能数据引用。**

| 项目 | 值 | 说明 |
|---|---|---|
| 机器 | Orange Pi 5 Max / RK3588，kernel `6.1.99-rockchip-rk3588` | 4×Cortex-A55（max 1.8 GHz）+ 4×Cortex-A76（max 2.304 GHz），8 核 |
| 工具链 | `g++ (Ubuntu 11.4.0-1ubuntu1~22.04.3)`、`cmake 3.22.1`、`GNU ld 2.38`、`glibc 2.35` | `_GLIBCXX_RELEASE=11`、`__cpp_lib_to_chars=201611`（`-std=c++17`） |
| 备选编译器 | `g++-12.3.0`（`_GLIBCXX_RELEASE=12`）、`clang++ 14` | 只用于 §7.3 的 `charconv` 对拍，没有做全项目构建 |
| **常驻负载 1** | `soak_test --minutes 4320 --readers 4`，PID 3698211，**510 % CPU**，已跑 18 h 11 m | 任务点名的 72 h soak。**全程未触碰**；它自己的段 `keel.ch.soak_4_693554328617882` 一直在 |
| **常驻负载 2** | `qcar_camera_node` 38 %、`qcar_perception` 21 %、`qcar_remote_node` 11 %、`qcar_sync_node` 9 %、`qcar_health_node` 7 %、`qcar_lidar_node` 3 % 等 | 用户的机器人进程，已跑 8 天。**全程未触碰**，合计约 0.9–1 个核 |
| 负载 | `loadavg`：开始 7.92 → 构建 8.85–12.28 → ctest 11.68 → 结束 7.75 | 8 核机器上 load 8–12 意味着**外部进程已经占满约 6–7 个核**（soak 5.1 + qcar 0.9 + ssh/其它），留给测试的只有 1–2 个核 |
| 温度 | 69.3–75.8 °C（soc 72.1–75.8、bigcore0/1 73.9–75.8、littlecore 73.0–74.8、center 70.2–72.1、gpu 69.3–71.2、npu 70.2–72.1） | 未观察到 throttle |
| `/dev/shm` | tmpfs **7.8 GB**，测试前后都只占 **164 KB / 1 %** | 唯一内容是 72 h soak 的段，见 §9 |
| 构建参数 | `-DCMAKE_BUILD_TYPE=Release`、`-Wall -Wextra -Werror -O2`、`-j 4` | sanitizer 关闭（§3） |

**与 soak/机器人的协调**：整轮验证按"不打扰"执行——没有 kill 任何 `qcar_*`/`soak_test`，没有清理 `/dev/shm` 里不属于本次的段，没有改 `scripts/*`。代价是 §6 的时序类测试必然受宿主负载影响，这一点在每一处都如实标注了。

---

## 3. CMake 3.22.1 configure

```bash
cmake -S /tmp/keel-rkf -B /tmp/keel-rkf/build -DCMAKE_BUILD_TYPE=Release
```

`CONFIGURE_OK`。关键输出：

```text
-- The CXX compiler identification is GNU 11.4.0
-- Found Threads: TRUE
-- keel: Threads::Threads -> libc（新版 glibc 已并入 pthread）
-- keel: librt -> /usr/lib/aarch64-linux-gnu/librt.a（老 glibc 需要，新 glibc 为空壳）
-- keel: 已注册 62 个 ctest 测试（ctest -L fast 只跑 fast）
-- keel: build type      = Release
-- keel: sanitizers      = OFF
-- keel: warnings-as-err = ON
-- keel: tests/bench     = ON/ON
-- Configuring done
-- Generating done
```

`CMakeLists.txt` 没有使用 3.22 之后的语法；`cmake_minimum_required(VERSION 3.20)` 的地板未变，实测 3.22.1 通过。

**注意**：这一轮注册数从旧文档记的 48/49 涨到了 **62**（+13）。新增测试都能在 3.22.1 下注册成功，没有出现 `add_test` / `set_tests_properties` 的版本问题。

---

## 4. 构建

```bash
cmake --build /tmp/keel-rkf/build -j 4 > /tmp/keel-rkf-build.log 2>&1
```

| 指标 | 值 |
|---|---|
| 编译单元（`.o`） | **75** |
| 可执行文件 | **65**（61 个测试二进制 + `pipeline_ipc` + `keel-cli` + `keel-gen` + `keel_bench`） |
| 构建日志 | 210 行 |
| **warning 数** | **0**（`grep -c 'warning:'` = 0） |
| **error 数** | **0**（`grep -c 'error:'` = 0） |
| wall time | **245 s**（14:28:51 → 14:32:56，`-j 4`，同期 load 8.85–12.28） |
| 构建目录体积 | 29 MB |

成功判据链（因为 PowerShell 把 `$?` 展开成了 `True`，第一次的 `BUILD_EXIT=` 标记不可信，故补验）：

1. 日志最后两行是 `[100%] Linking CXX executable keel-cli` / `[100%] Built target keel-cli`；
2. 第二次 `cmake --build /tmp/keel-rkf/build -j 4` 返回 **`REBUILD_OK`**（无工作可做），说明全部目标已生成；
3. `grep -c 'warning:'` = 0、`grep -c 'error:'` = 0。

实际命令行（`build/compile_commands.json` 第一条，其余同构）：

```text
/usr/bin/c++  -I/tmp/keel-rkf/include -O3 -DNDEBUG -Wall -Wextra -O2 -Werror -std=c++17 \
    -o CMakeFiles/keel_pal.dir/src/pal/shm_posix.cc.o -c /tmp/keel-rkf/src/pal/shm_posix.cc
```

即 **严格 `-std=c++17`**（`CMAKE_CXX_EXTENSIONS=OFF`，不是 `gnu++17`）、Release 的 `-O3 -DNDEBUG` 之后又用 `-O2` 覆盖，`-Werror` 全程在线。这是"GCC 11.4 在 C++17 严格模式下接受整棵树"的直接证据。

**零 warning 在 GCC 11.4 上不是理所当然的**：两个版本的 `-Wall` 检查项集合并不完全重叠——GCC 12/13 新增了 `-Wdangling-reference`、更强的 `-Warray-bounds` / `-Wstringop-overflow`，GCC 11 在 `-O2` 下的 `-Wmaybe-uninitialized` 行为也与 13 不同。11.4 在 `-Wall -Wextra -Werror` 下干净，说明这棵树没有依赖"某个编译器特有的警告"来兜底。

对照：上一次同机（48 项、`-j 6`、负载更低）是 59 个 `.o` / 50 个可执行文件 / 70 s；这次 75/65、245 s，差异主要来自**测试数量 + 宿主负载**，不是编译器变慢（同机 `g++-12` 未做全树构建，不能直接比较）。

---

## 5. 全量 ctest 结果

调用方式与 `scripts/build_linux.sh` 一致（全量，不带 `-L fast`）：

```bash
ctest --test-dir /tmp/keel-rkf/build --output-on-failure --no-tests=error
```

**结果：62 项执行，61 项 Passed，1 项 Failed（`phase_test`）。`ctest` 报告 `Total Test time (real) = 504.39 s`。**

### 5.1 逐项结果

| # | 测试 | 标签 | 结果 | 秒 |
|---|---|---|---|---|
| 1 | `ring_test` | fast | Passed | 0.09 |
| 2 | `shm_ring_test` | fast | Passed | 0.01 |
| 3 | `shm_rtt_test` | fast | Passed¹ | 0.12 |
| 4 | `wakeup_test` | fast | Passed¹ | 0.15 |
| 5 | `borrow_test` | fast | Passed | 0.01 |
| 6 | `borrow_shm_test` | fast | Passed | 0.22 |
| 7 | `loan_test` | fast | Passed | 0.48 |
| 8 | `loan_xproc_test` | fast | Passed | 2.21 |
| 9 | `coalesce_test` | slow;bench | Passed¹ | 2.07 |
| 10 | `borrow_bench` | slow;bench | Passed¹ | 0.13 |
| 11 | `scaling_test` | slow;bench | Passed¹ | 7.80 |
| 12 | `lvis_inproc` | fast | Passed¹ | 0.54 |
| 13 | **`phase_test`** | fast | **Failed** | 11.01 |
| 14 | `lvis_sweep` | slow;bench | Passed¹ | 6.74 |
| 15 | `lat_1mb` | slow;bench | Passed² | **207.89** |
| 16 | `ring_stress` | slow;stress | Passed | 6.52 |
| 17 | `jit_w5` | fast | Passed³ | 12.14 |
| 18 | `deployment_test` | fast | Passed | 0.01 |
| 19 | `context_test` | fast | Passed | 0.13 |
| 20 | `context_call_test` | fast | Passed | 0.17 |
| 21 | `ports_test` | fast | Passed | 0.01 |
| 22 | `channel_test` | fast | Passed | 0.21 |
| 23 | `e2e_test` | fast | Passed | 1.96 |
| 24 | `scheduler_test` | fast | Passed⁴ | 1.45 |
| 25 | `graph_test` | fast | Passed⁴ | 0.08 |
| 26 | `config_test` | fast | Passed | 0.01 |
| 27 | `yaml_test` | fast | Passed | 0.01 |
| 28 | `profile_test` | fast | Passed | 0.01 |
| 29 | `metrics_test` | fast | Passed | 0.44 |
| 30 | `param_test` | fast | Passed | 0.31 |
| 31 | `idl_test` | fast | Passed | 0.01 |
| 32 | `kidl` | fast | Passed | 46.30 |
| 33 | `cdr_test` | fast | Passed | 0.09 |
| 34 | `health_test` | fast | Passed | 0.10 |
| 35 | `supervisor_test` | fast | Passed | 0.21 |
| 36 | `supervisor_config_test` | fast | Passed | 0.01 |
| 37 | `recorder_test` | fast | Passed | 0.12 |
| 38 | `gateway_test` | fast | Passed | 0.01 |
| 39 | `gateway_cdr_test` | fast | Passed | 0.22 |
| 40 | `clock_test` | fast | Passed | 0.10 |
| 41 | `let_test` | fast | Passed¹ | 2.88 |
| 42 | `discovery_test` | fast | Passed | 0.54 |
| 43 | `qos_test` | fast | Passed | 0.01 |
| 44 | `budget_test` | fast | Passed | 0.01 |
| 45 | `service_test` | fast | Passed | 0.30 |
| 46 | `service_spec_test` | fast | Passed | 0.01 |
| 47 | `merger_test` | fast | Passed | 0.14 |
| 48 | `fault_test` | fast | Passed | 0.05 |
| 49 | `fault_matrix_test` | slow;fault | Passed | 19.45 |
| 50 | `rt_test` | fast | Passed | 0.17 |
| 51 | `deploy_cores_test` | fast | Passed | 0.07 |
| 52 | `capi_test` | fast | Passed | 0.02 |
| 53 | `capi_runtime_test` | fast | Passed | 0.62 |
| 54 | `capi_param_abi_test` | fast | Passed | 0.09 |
| 55 | `pipeline` | fast | Passed | 2.01 |
| 56 | `robot_app` | fast | Passed | 3.01 |
| 57 | `soak_test` | slow;soak | Passed⁵ | 120.03 |
| 58 | `leak_test` | fast | Passed | 0.87 |
| 59 | `fuzz_e2e` | slow;fuzz | Passed | 0.17 |
| 60 | `fuzz_config` | slow;fuzz | Passed | 1.25 |
| 61 | `fuzz_recorder` | slow;fuzz | Passed | 2.40 |
| 62 | `fuzz_yaml` | slow;fuzz | Passed | 40.13 |

¹ 含时间/性能判据；**"通过"只说明没触发失败阈值，不代表数字在 load 8–12 的板子上有意义**。
² `lat_1mb` 的"通过"是**空判**：两轮都被 `[INVALID: gate/ovr]` 标成 `INCONCLUSIVE`，见 §6.5。
³ `jit_w5` 通过的是**显式 `[skip] env-busy` 路径**（exit 0），不是"抖动判据通过"，见 §6.4。
⁴ `scheduler_test` / `graph_test` 在本轮多次重跑中会失败，见 §6.2 / §6.3；ctest 这一次是过。
⁵ 这是 ctest 里的 **120 s 短 soak**，不是 PID 3698211 的 72 h soak；两者段名不同，互不干扰。

### 5.2 标签汇总（ctest 自报）

```text
bench     = 224.62 sec*proc (5 tests)
fast      =  89.77 sec*proc (50 tests)
fault     =  19.45 sec*proc (1 test)
fuzz      =  43.94 sec*proc (4 tests)
slow      = 414.57 sec*proc (12 tests)
soak      = 120.03 sec*proc (1 test)
stress    =   6.52 sec*proc (1 test)
```

`fast` 50 项 + `slow` 12 项 = 62。全量墙钟 504 s，其中 `lat_1mb` 208 s、`soak_test` 120 s、`bench` 组 225 s，其余 50 项 fast 合计不到 90 s。

---

## 6. 失败与时序噪声（逐项）

### 6.1 `phase_test`：**唯一稳定复现的红**，p99 判据被宿主抢占打穿

ctest 首次（load 11.68）：

```text
13/62 Test #13: phase_test .......................***Failed   11.01 sec
[1] 1000 次偏差分布：相位锁定 vs 纯 clock_nanosleep
  clock_nanosleep(ABS)       n=1000  p50=  60.021 p90= 166.134 p99= 979.335 max= 5156.397  cpu=  0.0%
  PhaseLock(auto)            n=1000  p50=   0.183 p90=  71.427 p99=1285.628 max= 4478.141  cpu= 11.7%
  PhaseLock(head=200us)      n=1000  p50=   0.171 p90=  53.704 p99=1279.783 max= 4831.407  cpu= 12.7%
  auto: head=200000ns wake_p99=313820ns wake_max=4677850ns calibrations=116 late=101
  FAIL tests/phase_test.cc:386  auto_dist.p99 <= 500.0 (1285 vs 500)
```

单独重跑两次（load 9.3–9.5），**两次都红**：

| 次 | `auto` p50 | `auto` p90 | `auto` p99 | 判据 | 其它失败 |
|---|---|---|---|---|---|
| ctest | 0.183 µs | 71.4 µs | **1285.6 µs** | ≤ 500 | — |
| 重跑 1 | 0.184 µs | 91.6 µs | **999.4 µs** | ≤ 500 | `[3] head=0` CPU 75.4 % < 80 %（纯自旋被抢占，`phase_test.cc:465`） |
| 重跑 2 | 0.177 µs | 84.4 µs | **965.8 µs** | ≤ 500 | — |

定性：**p50 0.18 µs 说明代码路径是好的**（干净机器上文档值是 0.07–0.17 µs）；p90/p99 被"每 100 拍一次 1–3 ms 的宿主抢占"抬到 1 ms 量级。这不是相位锁定能修的东西（线程根本不在跑），也不是 GCC 11 的代码生成问题——同一份二进制的中位数完全正常。见 `docs/43-phase-lock.md` §"p99.9 及以上属于宿主"。

**判定：环境红（宿主负载），不是代码回归，不是编译器差异。**

### 6.2 `scheduler_test`：10 次里 4 次失败，失败点固定在"步数下界"

ctest 里 1.45 s 通过。共 10 次运行（ctest 1 次 + ctest 之外单跑 9 次：1 + 3 + 5），**4 次失败**，全部是同一条：

```text
[2] 并发性：两个组件各忙等 0.5 ms，200 ms
component             steps   overruns ...
spin_a                  176          6  ...
spin_b                  189          5  ...
  FAIL tests/scheduler_test.cc:195  s.steps >= kMinSteps
  max concurrent Step() = 2
```

另一次失败是 `spin_a=169, spin_b=180`。`kMinSteps = 180`（200 ms × 1000 Hz 的容差），失败时 `spin_a` 只有 169/176 步；`max concurrent Step() = 2` 仍然成立，说明"并行"这条**结构性判据没有被破坏**，只是两个线程在 200 ms 窗口里被宿主各抢走了 10–15 % 的 CPU。

**判定：环境红（时序阈值紧 + load 8–12），不是代码/编译器问题。** 这台板上 `scheduler_test` 的 180 步下界只有 10 % 余量，而 soak 一项就占 5.1 个核，失败率约 40 %（本轮样本）。若要把它变成硬门禁，应当像 `jit_w5` 一样在外部负载高时打 `[skip]`，或把下界改成"相对空载基线"，而不是 180 这个绝对数。

### 6.3 `graph_test`：15 次里 2 次失败，失败点是 5 ms 墙钟下界

ctest 0.08 s 通过；ctest 之外单跑 14 次（1 + 3 + 10），**2 次失败**，都是同一条：

```text
== GraphRunner Run(duration)
[FAIL] tests/graph_test.cc:1230 [Runner 墙钟运行] 断言失败: runner->ticks() >= 3
  5 ms 跑了 2 拍
352 项检查中有 1 项失败
```

测试设计是"1 ms 基准拍跑 5 ms，理想 5 拍，给 3..8 的容差"；注释写的是"机器被抢占时也只多不少"，但实际被抢占时会**少**（本次 2 拍）。其余 351 项检查全过。

**判定：环境红（墙钟下界 + 5 ms 太短），不是 `GraphRunner` 的调度逻辑错误**——同一次运行里 `GraphRunner` 的 tick 数、相位顺序、门控计数（`a/b/c` 各 3 步、`ticks=3`、`deadline_misses=0`）都是对的。

### 6.4 `jit_w5`：正确地自判 `skip`，不要读成"抖动通过"

ctest 12.14 s 通过；单独 `jit_w5 --gate` 也 exit 0，但原因是：

```text
[skip] 外部负载过高（外部 CPU 80.1%，load1 10.43，核数 8）：空载基线不可信
GATE {"verdict":"skip","reason":"env-busy", ... "amplification":33.397,
      "limit_us":18.385,"violations":3,"violations_allowed":1}
```

这是这套测试**设计上正确的行为**：它判的是"加载后 p99 相对空载基线的放大倍数"，宿主外部 CPU 已 80 % 时基线不可信，于是明确 skip 并 exit 0。`jit_w5` 的这次"Passed"**不能**当成 M-JIT-02 通过；真实抖动数字要等空载窗口或换机器。

### 6.5 `lat_1mb`：208 s 的"通过"是空判

ctest 报 207.89 s（文档写的是 smoke ≈ 20 s）。单独重跑的日志解释了时间花在哪：

```text
cpu pick : gate timeout 90s, using pub=cpu3 read=cpu0 (busy 89%/95%)
[1/2] ... [gate] round 0 timeout 10s: pub=cpu3 44% read=cpu0 58%
  ... gate=10.3s [INVALID: gate/ovr]
  AGG  INCONCLUSIVE valid=0/1 ...
cpu pick : gate timeout 90s, using pub=cpu0 read=cpu3 (busy 70%/84%)
[2/2] ... [gate] round 0 timeout 10s: pub=cpu0 100% read=cpu3 53%
  ... gate=10.3s [INVALID: gate/ovr]
  AGG  INCONCLUSIVE valid=0/1 ...
lat_1mb: OK
```

* 两次 `cpu pick` 各等满 **90 s** 才放弃"找一对安静核"；每轮又有 10 s 的 quiet gate 超时。90×2 + 10×2 + 采样 ≈ 208 s。
* 两档结果都被标 `INVALID: gate/ovr`，聚合是 `INCONCLUSIVE valid=0/1`，但进程仍然 exit 0（测试的判据是"跑完且没有数据损坏"，不是"延迟达标"）。
* 实测数字（不可引用）：`L_vis p99` 91.29 µs / 5450.32 µs，`L_full p99` 484.16 µs，`L_e2e p99` 5847.86 µs。`torn=0 mismatch=0 bad_verify=0`，说明**数据面正确性没问题**，只是延迟被噪声污染。

**判定：环境红（空判），不是代码/编译器问题。** 需要空载窗口重跑才能得到 M-LAT-03/04/08 的数字。

### 6.6 `fault_matrix_test`：三次全过，20 302–20 316 断言 0 失败

这是本轮**最重**的功能测试，也是任务点名的重点。三次运行（load 8–12）：

| 次 | 断言数 | 失败 | 无任何可观测信号的用例 | skip |
|---|---|---|---|---|
| ctest | 20 302 | **0** | 0 | 1（F09 CPU 饱和） |
| 单跑 1 | 20 316 | **0** | 0 | 0 |
| 单跑 2 | 20 305 | **0** | 0 | 0 |

* 断言数不是固定值：F09（CPU 饱和）在外部负载高时按相对基线判据 `[skip]`，且部分用例的采样次数随观测窗变化，所以同一台机器三次是 20 302 / 20 305 / 20 316。**±10 的差异来自采样窗口，不是编译器。**
* x86 文档记的是 20 412（`docs/52-fault-matrix.md`）；与本次的 20 316 差 96，**没有做逐用例对拍**，不能归因于 GCC（快照也可能差一次编辑）。可以确定的是：**0 失败、0 静默损坏、0 无信号用例**这三条在 aarch64/GCC 11.4 上成立。
* F09 的 skip 是这套测试"共享机不判绝对迟到"的设计，不是失败。

### 6.7 `service_test` / `graph_test` / 其它重点项

* `service_test`：ctest 0.30 s，单跑 3/3 全过，输出 `ALL PASS`（10 个 section：handler 超长截断、服务端未启动、请求环满、非法参数、服务端消失、槽位回收、最长服务名等）。
* `graph_test`：352 项检查，除 §6.3 的墙钟下界外全过；`GraphRunner` 的相位顺序、门控、周期校验、空图拒绝都对。
* 这一轮新增的其它测试全部通过：`yaml_test`（0.01 s）、`profile_test`（0.01 s）、`deploy_cores_test`（0.07 s）、`context_call_test`（0.17 s）、`ports_test`（0.01 s）、`service_spec_test`（0.01 s）、`gateway_cdr_test`（0.22 s）、`supervisor_config_test`（0.01 s）、`kidl`（46.30 s，10 步验收自带两次 `g++ -Werror` 编译）、`fuzz_yaml`（40.13 s，50 000 iter）。
* README 里记的两个"已知失败"（`jit_w5`、`fuzz_yaml`）本次都没有以失败形式出现：`fuzz_yaml` 实打实通过，`jit_w5` 走 skip（§6.4）。

### 6.8 跨进程套件 `scripts/xproc.sh`：27/27，torn=0，零泄漏

ctest 对跨进程用例只各跑一次，且没有 `lvis --cross` / `pipeline_ipc` / 泄漏检查；`docs/54` 的验收入口是单独的 `xproc.sh`，本次补跑：

```bash
KEEL_BUILD_DIR=/tmp/keel-rkf/build bash /tmp/keel-rkf/scripts/xproc.sh --reps 3
```

```text
gateway      3/3  ...  PASS
pipeline_ipc 3/3  ...  PASS
运行次数      : 27（9 用例 x 3 次 x 1 环境）
FAIL/TIMEOUT  : 0
SKIP          : 0
flaky 用例    : 0
torn > 0 的跑 : 0
/dev/shm 泄漏 : 0 次
XP_SUMMARY runs=27 fail=0 skip=0 flaky=0 torn=0 leak=0 rc=0
结果: PASS（全部用例稳定、torn 全 0、/dev/shm 无新增）
```

覆盖 `shm_ring` / `shm_rtt` / `borrow_shm` / `loan_xproc` / `lvis_cross` / `discovery` / `service` / `gateway` / `pipeline_ipc` 九个用例。**只跑了 `normal` 环境**，没有跑 `--env all` 的"打满 CPU / taskset 2 核 / ulimit 256 MB"敌意矩阵——那会在这块已有 72 h soak（5.1 核）+ 机器人进程的板上再故意打满 CPU，可能干扰 soak 的 latency 判据，属于"不打扰"原则之外。

---

## 7. GCC 11.4 与 GCC 13.3 的差异清单

### 7.1 特性审计（源码 grep + 构建验证）

结论先说：**这棵树没有用任何 GCC 11.4 不支持的 C++17 特性，也没有用任何 C++20 语法/头文件。**

| 特性 | 最低 GCC | 本仓库是否使用 | 依据 |
|---|---|---|---|
| `std::to_chars(double, chars_format)` | **GCC 11** | **使用（1 处）** | `include/keel/config.h:1410-1411` 的 `FormatDouble()`，无条件调用 |
| `std::from_chars(double, chars_format)` | **GCC 11** | **使用（2 处）** | `include/keel/config.h:1081-1082` 的 `ParseDoubleValue()`；**本轮新增** `include/keel/yaml.h:1351-1352` 的 YAML 浮点解析 |
| 整型 `to_chars` / `from_chars` | GCC 8 | 使用 | `config.h:1031`、`yaml.h:1317`（size_t/uint64），GCC 11 完全支持 |
| `std::filesystem` | GCC 9（GCC 8 需 `-lstdc++fs`） | 使用 | `tools/keel_gen.cc`、`tools/gen_idl.cc`、`bench/*`、`tests/recorder_test.cc`、`tests/replay_test.cc`、`tests/fuzz_driver.h`；链接不需要额外库 |
| `std::optional` | GCC 7 | 使用（159 行命中，含注释） | 新代码 `profile.h` / `deployment.h` / `ports.h` / `gateway_cdr.h` / `context.h` 等 |
| `std::shared_mutex` / `shared_lock` | GCC 7 | 使用 | `src/capi.cc`、`src/capi_runtime.cc`、`src/capi_param.cc` |
| `std::gcd` | GCC 7 | 使用 | `include/keel/graph.h:682` |
| `std::byte` / structured bindings / `if constexpr` | GCC 7 | 使用 | 全仓；GCC 11.4 无问题 |
| `std::variant` / `std::string_view` | GCC 7 | **未使用** | 全仓 0 命中（所以不存在"variant visit 的编译器差异"） |
| `std::atomic::wait` / `notify_one`（C++20） | GCC 11 + `-std=c++20` | **未使用** | 0 命中；通知走 POSIX 命名信号量 |
| `std::bit_cast` / `std::span` / `std::jthread` / `std::format` / `<ranges>` / concepts / `<=>` / `[[likely]]` / `consteval` / `constinit`（C++20/23） | GCC 10–13 | **未使用** | 全仓 grep 0 命中；`tools/gen_idl.cc` / `tools/keel_gen.cc` 里的 `"concept"`、`"consteval"` 等是 **C++ 关键字表的字符串字面量**，不是语言特性 |
| `[[nodiscard("reason")]]` / `std::is_constant_evaluated` | C++20 | **未使用** | 0 命中 |

**唯一的版本敏感点**就是表里前两行：浮点 `charconv`。整型 `charconv` 从 GCC 8 就有，但**浮点重载是 libstdc++ 11 才实现**的；这棵树不仅用了，而且**没有任何 `#if __cpp_lib_to_chars` 降级分支**（`config.h:1410`、`config.h:1081`、`yaml.h:1351` 都是无条件调用）。

### 7.2 本轮新代码引入的"新增敏感点"

| 新文件/改动 | 用到的设施 | 对最低编译器的影响 |
|---|---|---|
| `include/keel/yaml.h`（YAML 子集解析器，新） | 浮点 `std::from_chars` | **把 GCC 11 门槛复制到了第二条配置解析路径**；GCC 10 会在 `yaml.h:1351` 直接编不过 |
| `tools/keel_gen.cc`（`.kidl` 生成器，新） | `std::filesystem` | 要求 GCC ≥ 9（GCC 8 需要 `-lstdc++fs`）；GCC 11 无影响 |
| `include/keel/gateway_cdr.h`（新） | `std::optional` / `std::byte` / `memcpy` | GCC 7+，无影响 |
| `include/keel/profile.h` / `deployment.h` / `ports.h` / `executor_plan.h`（新） | `std::optional`、`std::array`、`std::gcd`、`if constexpr` | GCC 7+，无影响 |
| `include/keel/e2e.h` 的 aarch64 路径 | 内联汇编 `.arch_extension crc` + `crc32cx` | 依赖 **binutils**（2.38 OK），不依赖 GCC 版本；见 §7.4 |
| 新测试（`fault_matrix` / `phase` / `lat_1mb` / `profile` 等） | `std::optional`、`<chrono>`、`<filesystem>` | GCC 7–9，无影响 |

**没有任何一项把地板抬到 GCC 12 或 13。** 如果这一轮悄悄用了 `std::format` / `std::span` / `std::jthread`，GCC 11.4 的构建会在第一分钟就红；实际是 0 warning 0 error。

### 7.3 实测对拍：libstdc++ 11 vs libstdc++ 12 的浮点 `charconv`

同一块板子上装了 `g++ 11.4.0`（`_GLIBCXX_RELEASE=11`）和 `g++ 12.3.0`（`_GLIBCXX_RELEASE=12`）。用一个临时探针（**不属于仓库源码**，本地在 `build/rkprobe/charconv_probe.cc`，远端在 `/tmp/charconv_probe.cc`）对拍：

* `from_chars(double)` 34 个边界输入：空串、`-0`、`+1.5`（应拒绝）、`1.`、`.5`、`1e309`（range）、`1e-400`（range）、`nan`/`inf`、`0x1p3`（只吃 `0`）、`1e`（只吃 `1`）、denormal 最小值、`DBL_MAX`、超长整数 等。
* `to_chars(double, general)` 20 个值：`-0`、`1/3`、`1e±300`、`5e-324`、`1.797…e308`、`9007199254740992` 等。
* 200 000 个确定性随机 bit pattern 的 `to_chars` → `from_chars` 往返：统计 FNV-1a 哈希 + 失败数。

结果：

```text
g++ 11.4 / libstdc++ 11:  RT hash=f8539a9471b6d5c2 bad=0
g++ 12.3 / libstdc++ 12:  RT hash=f8539a9471b6d5c2 bad=0
diff: 只有第一行版本横幅不同（libstdc++=20230528 vs 20230510），其余 55 行逐字节相同
```

也就是说：**最短往返表示和解析行为在 libstdc++ 11 与 12 上完全一致**。这覆盖了 `config.h` 和本轮新增 `yaml.h` 的全部数值文本路径，是"GCC 11 不会把配置数字读成另一个值"的直接证据。

> 边界：这台板子没有 GCC 13，13.3 的对照只在 x86 上有（`docs/36` 的结论 + 本次 x86 门禁）。libstdc++ 12 与 13 之间没有已知的 Ryu 最短表示变更；若要更硬，需在 x86 上用同一探针再跑一遍并 diff。

### 7.4 aarch64 内联汇编 / target 属性

`include/keel/e2e.h` 在 aarch64 上用内联汇编实现 CRC32C：

```cpp
__asm__(".arch_extension crc\n\tcrc32cx %w0, %w0, %1" : "+r"(c) : "r"(word));
```

这是**最容易被老工具链打掉**的一类写法（`.arch_extension` 只影响汇编器）。实测（同一块板子，GCC 11.4 + binutils 2.38）：

```text
hardware=1 backend=aarch64-crc32
hw=e3069283 sw=e3069283 expect=e3069283 match=1   # CRC-32C("123456789")
```

即：**硬件 CRC 路径真的被选中并算对了**，不是静默退化成 slice-by-8。`e2e_test` 也覆盖了 `kHardware` / `kSliceBy8` / `kAuto` 三条内核（1.96 s 通过）。

x86 专用的 `__attribute__((target("sse4.2")))` 和 `__builtin_cpu_supports("sse4.2")` 都在 `#if defined(__x86_64__)` 里，aarch64 构建不会碰到。

### 7.5 差异清单（结论形式）

| 维度 | GCC 13.3 / x86-64（基线） | GCC 11.4 / RK3588（本次） | 差异 |
|---|---|---|---|
| C++17 语言特性 | 全支持 | 全支持 | **无** |
| 本项目用到的库特性 | 全支持 | 全支持 | **无** |
| 浮点 `charconv` | 支持 | 支持（且与 libstdc++ 12 对拍一致） | **无** |
| `std::filesystem` | 支持 | 支持（GCC 9+ 不需 `-lstdc++fs`） | **无** |
| `-Wall -Wextra -Werror` 警告 | 0（x86 门禁） | **0** | **无**（但两边的检查项集合并不完全重叠：GCC 13 多了 `-Wdangling-reference` 等，GCC 11 在 `-O2` 下的 `-Wmaybe-uninitialized` 行为也不同；"某一边干净"不能推出"另一边也干净"，本仓库是两边都实测干净） |
| aarch64 内联汇编（CRC32X） | —（x86 走 SSE4.2） | 编译+运行正确，backend=aarch64-crc32 | **无** |
| 架构 | x86-64 | aarch64，2 cluster / 8 核 | 影响**性能与抢占行为**，不影响正确性 |
| 运行时行为 | 49/49 项全绿（x86 门禁，空载） | 61/62（1 项时序红） | 红项全部由**负载**解释（§6），不是编译器 |
| CMake | 3.28 | 3.22.1 | 地板 3.20，**无影响** |
| glibc | 2.39 | 2.35 | ≥ 2.34，`librt` 都是空壳，**无影响** |

**这一轮新代码引入的差异：0 条。** 新增的 `yaml.h` 是"又一处浮点 `from_chars`"，但它落在 GCC 11 已经支持的能力里；新增的 `keel_gen.cc` 是"又一处 `std::filesystem`"，落在 GCC 9 的能力里。没有任何新代码要求 GCC 12/13。

---

## 8. 对编译器版本的最低要求

**结论：没有变。仍是 GCC ≥ 11（libstdc++ 11），GCC 11.4.0 已实机全量验证。**

依据：

1. `include/keel/config.h:1410-1411` 无条件调用 `std::to_chars(char*, char*, double, std::chars_format::general)`。
2. `include/keel/config.h:1081-1082` 无条件调用 `std::from_chars(..., double&, std::chars_format::general)`。
3. **本轮新增** `include/keel/yaml.h:1351-1352` 同样无条件调用浮点 `std::from_chars`。
4. libstdc++ 的**浮点** `to_chars`/`from_chars` 从 **GCC 11** 才有（GCC 8 只有整型；GCC 10 及更早调用浮点重载直接编译失败）。本机 `__cpp_lib_to_chars = 201611L`、`_GLIBCXX_RELEASE = 11`，浮点重载编译+运行均正确（§7.3）。
5. 没有 `#if defined(__cpp_lib_to_chars)` 之类的降级分支——所以地板是硬的，不是"理论上可以降"。

| 编译器 | 判定 | 依据 |
|---|---|---|
| GCC ≤ 10 | ❌ **不行** | 浮点 `charconv` 缺失，`config.h` 与 `yaml.h` 共 3 处直接编不过 |
| **GCC 11.0 – 11.4** | ✅ **地板；11.4.0 本次已整树 + 62 项 ctest 验证** | 本文 |
| GCC 12 | ✅ 预期可以 | 同机 `g++-12.3` 的 `charconv` 对拍一致；**未做全树构建** |
| **GCC 13.3** | ✅ 基线（x86 / jetson 全绿） | `docs/36`、`docs/44` |
| Clang ≤ 13 + libstdc++ ≤ 10 | ❌ 不行（取决于 libstdc++ 版本） | 推断 |
| Clang 14 + libstdc++ 12 | ⚠️ 未验证 | 只做过 `charconv` 对拍 |

**"变了没有"的准确回答**：

* **门槛数值没变**（GCC 11），也没有升到 12/13 的任何证据。
* **门槛的暴露面变大了**：从 2 处调用点变成 3 处，而且新增的那处在 YAML 部署解析器里——也就是说，**未来想支持 GCC 10，需要改的地方比上一轮更多，不是更少**。
* 如果将来要去掉这个门槛，唯一要做的是给 `FormatDouble` / `ParseDoubleValue` / `yaml.h` 的浮点解析加 `#if defined(__cpp_lib_to_chars)` 降级分支（`ostringstream` + `setprecision(17)` / `strtod`），但会丢掉"最短往返 + 无 locale 依赖"的确定性。按当前产品定位（Linux 车规，Ubuntu 22.04 / GCC 11.4 是常见 LTS 底盘），**建议保持 GCC ≥ 11 并写进 README，而不是加降级分支**。

---

## 9. `/dev/shm` 与残留

| 时点 | 容量/占用 | 内容 |
|---|---|---|
| 验证开始（14:27） | 7.8 GB / 164 KB / 1 % | `keel.ch.soak_4_693554328617882`（167 936 B，72 h soak 的段，owner `orangepi`，创建于 12-15 20:34） |
| 构建后（14:33） | 同上 | 同上 |
| 全量 ctest 后（14:41） | 同上 | 同上 |
| 三个 `fault_matrix` + 多次 `phase/scheduler/graph/service/lat_1mb` + `xproc.sh` 27 次后（14:54） | 同上 | 同上 |

**62 项测试跑完没有留下任何 `keel.*` / `keel_disc_*` / `sem.keel*` 残留。** 唯一的那 164 KB 是 72 h soak 自己的，不属于本次验证，也没有被清理或触碰。

> 备注（与本次无关，但复验时值得记一笔）：`docs/22-posix-portability.md` 的验收命令是 `ls /dev/shm | grep -c '^keel\.'` 必须为 0；但 `discovery_test` 的段名是 `keel_disc_*`、服务信号量是 `sem.keel*`，都不匹配 `^keel\.`。建议把验收改成 `grep -c keel` 或统一前缀。这次没有出现 `keel_disc_*` 残留，所以不影响结论。

---

## 10. 未测项 / 后续建议

| 项 | 状态 | 建议 |
|---|---|---|
| `phase_test` 的 p99 判据 | **红（3/3 复现）**，判定环境 | 在空载窗口重跑；或把 `auto_dist.p99` 改成"相对空载基线"并在外部 busy > 70 % 时 `[skip]`（与 `jit_w5` 同构） |
| `scheduler_test` 的 180 步下界 | **10 次 4 红**，判定环境 | 阈值加 skip 或改相对判据；当前 10 % 余量在 8 核共享机上不够 |
| `graph_test` 的 5 ms/3 tick 下界 | **15 次 2 红**，判定环境 | 把 5 ms 拉长到 20 ms，或把下界改成"≥ 1 且 deadline_misses == 0" |
| `lat_1mb` 的 M-LAT-03/04/08 数字 | **空判（INCONCLUSIVE）** | 换空载窗口或 jetson 重跑；当前 `L_vis p99` 5.4 ms 不可引用 |
| `lvis_*` / `scaling` / `coalesce` 的数字 | 通过但不可引用 | 同上 |
| ASan/UBSan（Debug） | **未跑**（本轮只做 Release） | 本机 `-DKEEL_SANITIZERS=ON` 可补；冷跑约 263 s（`docs/44` 记录） |
| `g++-12` 全树构建 | 只做了 `charconv` 对拍 | 若要把它写进支持矩阵，需完整 `cmake --build` + `ctest` |
| GCC 11 vs 13 的 `to_chars` 逐字节对比 | 做了 11 vs 12 | 13.3 在 x86 上；需要同一探针跨机跑 |
| `xproc.sh --env all` 敌意矩阵 | **未跑**（只跑 normal，27 次） | 它会故意打满 CPU / `taskset` 2 核 / 限内存；在这块已有 72 h soak 的板子上跑可能干扰对方判据，建议换空载时段或 jetson |
| 72 h soak | **未触碰**（PID 3698211，510 % CPU） | 让它跑完；本次只在旁边做短测，没有干扰 |
| **快照之后新写的代码** | **未覆盖** | 见 §11 的快照说明：14:34–14:48 工作区又新增了 `clock_health.h` / `e2e_auth.h` / `sched_attr_test.cc` / `graph_runner_health_test.cc` / `service_type_test.cc` 等，属于下一轮；本轮的 12 个功能都在 14:28 快照里 |

---

## 11. 复现命令与快照

### 11.1 命令

```bash
# 0) Windows 侧：推送（不动 scripts/remote.ps1）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target rk3588 -Dir /tmp/keel-rkf -Push -Fresh

# 1) configure
cmake -S /tmp/keel-rkf -B /tmp/keel-rkf/build -DCMAKE_BUILD_TYPE=Release

# 2) build（8 核 + 72h soak 占 5.1 核，-j 4 约 245 s；空载会快很多）
cmake --build /tmp/keel-rkf/build -j 4 > /tmp/keel-rkf-build.log 2>&1

# 3) 全量 ctest（本次 504 s）
ctest --test-dir /tmp/keel-rkf/build --output-on-failure --no-tests=error

# 4) 重点单跑
./build/fault_matrix_test          # 20 302–20 316 checks, 0 failures
./build/graph_test                 # 352 checks（墙钟下界偶发）
./build/scheduler_test             # 10 次里 4 次在 load 8–12 下失败
./build/service_test               # ALL PASS
./build/phase_test                 # 负载下 p99 红
./build/jit_w5 --gate              # 外部 busy 高时 [skip] env-busy
./build/lat_1mb --plan smoke       # 负载下 INCONCLUSIVE
```

### 11.2 快照钉住

本次验证的是 **2026-12-16 14:28 推送的快照**（`/tmp/keel-rkf`，279 个文件 / 7.9 MB，构建后 1 192 个文件 / 39 MB）。工作区不是 git 检出，且验证期间被其它 agent 继续编辑，所以用哈希钉住：

```text
ecb8dca85dc1af57e57fb1cfa925a5f3c69ad6af5e7172e90fa051f98cefdb73  CMakeLists.txt        (19 758 B)
ae094ea3438b395ecaa550d41bcd8e62146b661561fbbef3f6d1434f0952f57b  include/keel/config.h (65 983 B)
5f83137f5df944ee59cb100a75176cc52da49c6a383d4baece7a0b86c4cbb5b0  include/keel/yaml.h   (98 206 B)
fd5b673f55a6f06c50e7c4f70b49ae2f18061a03c29aba3a5c6b26ca3bfc1e82  include/keel/profile.h
d45c76a42f07838800b10acea532a1856e5d69236876786007c5cf1db972df46  include/keel/e2e.h
df98b79e98128a0d2a4e2de9258afe2262c6adaff7ed9a9250ccd92f65b2350b  tests/fault_matrix_test.cc (146 316 B)
d5a8f50884a02fa30504d4f3dc01fa815b2fe25d2d247715fa1c835ef959a853  tests/phase_test.cc
aee8bcbc2b225898d9cf201b951fb3832828535fb6102c67319d28d6ebb16309  tests/graph_test.cc
481334af4134d67e05606e9d196e79f152cbe1f4591b229dd0570d90b2e63ef7  tests/scheduler_test.cc
```

**重要**：本地工作区在 14:34–14:48 又被改过（`CMakeLists.txt` 19 758 → 22 133 B、`yaml.h` 98 206 → 104 339 B、`fault_matrix_test.cc` 146 316 → 150 126 B，并新增了 `include/keel/clock_health.h`、`include/keel/e2e_auth.h`、`tests/sched_attr_test.cc`、`tests/graph_runner_health_test.cc`、`tests/service_type_test.cc` 等）。**本文所有结论只对上面这份 14:28 快照成立**；要复核下一轮，请重新 `-Push -Fresh` 后重跑 1–4。这也正是 `docs/44` §9 提醒过的"门禁只对稳定快照跑"。

本次对仓库的唯一写入是本文 `docs/70-rk3588-final.md`；临时探针只写在 `build/rkprobe/`（构建目录，已被 `-Push` 的 tar 排除）和远端 `/tmp/`，没有改任何产品/测试源码。
