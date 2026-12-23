# 36 RK3588 全量验证（aarch64 / g++ 11.4 / CMake 3.22）

> 平台：Linux（aarch64，RK3588 / Orange Pi 5 Max）。验证状态：部分验证。最后同步：2026-12-15。
> 说明：Release 构建；47/48 项 ctest 通过，`soak_test` 按负载协调要求未跑（kernel 6.1.99-rockchip，Ubuntu 22.04，g++ 11.4.0，CMake 3.22.1，8 核）。

本文的目的是回答一个具体问题：**同一个代码库换到更老的 GCC（11.4）和另一颗 ARM 芯片（RK3588，8 核）上，会不会红？** 结论在 §1，证据在 §2–§8，与 GCC 13.3（x86-64）的差异清单在 §7。

---

## 1. 结论摘要

| 问题 | 答案 | 证据 |
|---|---|---|
| `cmake 3.22.1` 能否 configure？ | **能**，无需任何改动 | §3，`cmake_minimum_required(3.20)`，全量 48 项测试注册成功 |
| Release 构建能否成功（`-Werror`）？ | **能，零 warning 零 error** | §4，`BUILD_EXIT=0`，59 个对象 / 50 个可执行文件，构建 70 s |
| 48 项测试的真实结果 | **47 项已跑，47 项全过**；`soak_test` 未跑（见 §2） | §5 |
| 有没有 GCC 11.4 不支持某个 C++17 特性的失败？ | **没有**。48 项里没有任何一项因编译器版本变红 | §7 特性审计（逐项 grep + 实测） |
| 对编译器版本的最低要求 | **GCC 11（libstdc++ 11）是硬地板**，原因是浮点 `std::to_chars` / `std::from_chars` | §8 |

一句话：**jetson/x86 绿、rk3588 也绿**。GCC 11.4 与 GCC 13.3 在本仓库上**没有任何可观察的行为差异**——不是"没测出来"，而是本仓库根本没有使用 GCC 12/13 才有的特性（§7 逐项确认），唯一的版本敏感点是 `config.h` 里两处浮点 `charconv`，那正好是 GCC 11 的门槛，而 11.4 已越过。

---

## 2. 环境与条件（`conditions_delta`）

**这一节的数据不是干净环境测出来的，不要当成基准性能数据引用。**

| 项目 | 值 | 说明 |
|---|---|---|
| 机器 | Orange Pi 5 Max / RK3588，kernel `6.1.99-rockchip-rk3588` | 4×Cortex-A55（cpu0-3，max 1.8 GHz）+ 4×Cortex-A76（cpu4-7，max 2.304 GHz），2 个 cluster |
| 工具链 | `g++ (Ubuntu 11.4.0-1ubuntu1~22.04.3)`、`cmake 3.22.1`、`GNU ld 2.38`、`glibc 2.35` | glibc ≥ 2.34，`librt` 是空壳（configure 里探到的 `librt.a` 链接进去无副作用） |
| cpufreq | 8 核全是 `ondemand`：cpu0-3 `max=1800000`，cpu4-7 `max=2304000` | 观察时 cur=1.416/1.8 GHz（小核）、0.6–1.2 GHz（大核） |
| 温度 | 51.7–53.6 °C（soc/bigcore/littlecore/gpu/npu 六个 zone） | 无 throttle 记录 |
| **常驻干扰** | `qcar_camera_node` 36 % CPU（已跑 7 天 8 小时）、`qcar_perception` 20.7 %、`qcar_remote_node` 11.5 %、`qcar_sync_node` 9.5 %、`qcar_health_node` 7.4 %、`mpp_worker_7` 3 % | **用户自己的机器人进程，全程未触碰**。合计约 0.85 个核的常驻占用 |
| 其它编译负载 | 期间本机还有别的 agent 在 `/tmp/keel-bench`、`/tmp/keel-config`、`/tmp/keel-contract`、`/tmp/keel-pal`、`/tmp/keel-rks`、`/tmp/keel-rkx` 六个工作副本上编译 | 观察到一个非本任务的 `cc1plus` 以 101 % CPU 运行 |
| 负载 | `loadavg`：构建前 2.23 → 构建中 3.72–6.30 → ctest 期间 3.85–6.30 → 结束后 4.71 | 8 核机器，load 4–6 意味着**大约一半的核在忙** |
| `/dev/shm` | tmpfs **7.8 GB**（不是容器的 64 MB），初始 0 使用 | §9 |

**与 soak 的协调**：任务执行到一半时接到负载协调要求（`rk-soak` 要在这块板上跑 30 分钟稳定性测试）。处理如下，如实记录：

* 构建在协调消息到达**之前**已经以 `-j 6` 完成（`BUILD_EXIT=0`）；没有为了配合而重跑，也没有降到 `-j 2` 重测。
* 第一轮全量 ctest 在 `#31 let_test` 处被我**主动 `kill -9` 中断**（PID 3617850 + `pkill -9 -f '^/tmp/keel-rk/build/'`），中断时 #1–#30 已完成，全部 Passed。
* 剩余测试改为 `nice -n 19` 分批跑，且**跳过了 `soak_test`**（`rk-soak` 正在用同名 soak）。19:48:50 的 `ps` 显示 `soak_test` 已由对端启动（PID 3628710，514 % CPU），我此后再未运行任何 `keel-rk` 测试。
* 按协调要求本应完全避开的 5 项（`shm_rtt`、`lvis`、`scheduler`、`scaling`、`coalesce`）**在协调消息到达前的那 30 秒窗口里已经跑完并 Passed**。它们"通过"这个结论有效（判据是功能性的），但**其中的延迟/吞吐数字在 load 4–6 下不可引用**。后续如需这些数字，应当换到 jetson 或空载时段重跑。

---

## 3. CMake 3.22.1 configure

```
cmake -S /tmp/keel-rk -B /tmp/keel-rk/build -DCMAKE_BUILD_TYPE=Release
```

`EXIT=0`。关键输出：

```
-- The CXX compiler identification is GNU 11.4.0
-- Found Threads: TRUE
-- keel: Threads::Threads -> libc（新版 glibc 已并入 pthread）
-- keel: librt -> /usr/lib/aarch64-linux-gnu/librt.a（老 glibc 需要，新 glibc 为空壳）
-- keel: 已注册 48 个 ctest 测试（ctest -L fast 只跑 fast）
-- keel: build type      = Release
-- keel: sanitizers      = OFF
-- keel: warnings-as-err = ON
-- keel: tests/bench     = ON/ON
-- Configuring done
-- Generating done
```

**CMake 版本兼容性核查**（任务要求：如果 3.22 不支持某个命令就记录，不改 CMakeLists）：

| CMakeLists 用法 | 最低版本 | 3.22.1 |
|---|---|---|
| `cmake_minimum_required(VERSION 3.20)` | 3.20 | ✅ |
| `add_link_options()` | 3.13 | ✅ |
| `cmake_parse_arguments()` | 3.5 | ✅ |
| `target_compile_features(... cxx_std_17)` | 3.8 | ✅ |
| `set_tests_properties(... LABELS)` | 3.0 | ✅ |
| `get_property(... DIRECTORY PROPERTY TESTS)` | 3.0 | ✅ |
| `CMAKE_EXPORT_COMPILE_COMMANDS` | 3.5 | ✅ |

**结论：`CMakeLists.txt` 没有使用 3.22 之后的语法，无需绕过，也没有做过任何绕过。** 本仓库的 CMake 地板是 3.20，实测 3.22.1 通过；x86 侧记录是 3.28（`docs/29-supervisor.md`），两者都在地板之上。

---

## 4. 构建

```
cmake --build /tmp/keel-rk/build -j 6
BUILD_EXIT=0
```

| 指标 | 值 |
|---|---|
| 编译单元（`.o`） | 59 |
| 可执行文件 | 50（48 tests + `keel-cli` + `keel_bench`） |
| 构建日志 | 163 行 |
| **warning 数** | **0**（`grep -ci warning build.log` = 0，`-Werror` 全程开启） |
| wall time | ≈ **70 s**（首个 `.o` 19:44:28.6 → 最后一个 `.o` 19:45:34.2；`-j 6`，8 核） |
| 构建目录体积 | 16 MB |

零 warning 这一点值得单独强调：GCC 11 和 GCC 13 的 `-Wall -Wextra` 检查项并不完全重叠（GCC 12/13 新增 `-Wdangling-reference`、`-Warray-bounds` 的更多情形等），GCC 11.4 在 `-Werror` 下干净，说明代码没有依赖"新编译器才报的警告"来发现问题。

---

## 5. 全量 ctest 结果

调用方式与 `scripts/build_linux.sh` 一致（全量、不带 `-L fast`）：

```
ctest --test-dir /tmp/keel-rk/build --output-on-failure --no-tests=error
```

**结果：47 项已执行，47 项 Passed，0 项 Failed；`soak_test` 未执行（§2）。**

### 5.1 逐项结果

| # | 测试 | 标签 | 结果 | 秒 |
|---|---|---|---|---|
| 1 | `ring_test` | fast | Passed | 0.08 |
| 2 | `shm_ring_test` | fast | Passed | 0.01 |
| 3 | `shm_rtt_test` | fast | Passed¹ | 0.03 |
| 4 | `wakeup_test` | fast | Passed¹ | 0.07 |
| 5 | `borrow_test` | fast | Passed | 0.00 |
| 6 | `borrow_shm_test` | fast | Passed | 0.22 |
| 7 | `loan_test` | fast | Passed | 0.26 |
| 8 | `loan_xproc_test` | fast | Passed | 1.67 |
| 9 | `coalesce_test` | slow;bench | Passed¹ | 1.02 |
| 10 | `borrow_bench` | slow;bench | Passed¹ | 0.07 |
| 11 | `scaling_test` | slow;bench | Passed¹ | 7.70 |
| 12 | `lvis_inproc` | fast | Passed¹ | 0.20 |
| 13 | `lvis_sweep` | slow;bench | Passed¹ | 6.53 |
| 14 | `ring_stress` | slow;stress | Passed¹ | 6.51 |
| 15 | `deployment_test` | fast | Passed | 0.00 |
| 16 | `context_test` | fast | Passed | 0.01 |
| 17 | `channel_test` | fast | Passed | 0.21 |
| 18 | `e2e_test` | fast | Passed | 0.51 |
| 19 | `scheduler_test` | fast | Passed¹ | 1.45 |
| 20 | `graph_test` | fast | Passed | 0.04 |
| 21 | `config_test` | fast | Passed | 0.01 |
| 22 | `metrics_test` | fast | Passed | 0.43 |
| 23 | `param_test` | fast | Passed | 0.31 |
| 24 | `idl_test` | fast | Passed | 0.00 |
| 25 | `cdr_test` | fast | Passed | 0.11 |
| 26 | `health_test` | fast | Passed | 0.10 |
| 27 | `supervisor_test` | fast | Passed | 0.15 |
| 28 | `recorder_test` | fast | Passed | 0.17 |
| 29 | `gateway_test` | fast | Passed | 0.01 |
| 30 | `clock_test` | fast | Passed | 0.10 |
| 31 | `let_test` | fast | Passed | 2.87 |
| 32 | `discovery_test` | fast | Passed | 0.52 |
| 33 | `qos_test` | fast | Passed | 0.01 |
| 34 | `budget_test` | fast | Passed | 0.01 |
| 35 | `service_test` | fast | Passed | 0.21 |
| 36 | `merger_test` | fast | Passed | 0.14 |
| 37 | `fault_test` | fast | Passed | 0.05 |
| 38 | `rt_test` | fast | Passed | 0.13 |
| 39 | `capi_test` | fast | Passed | 0.01 |
| 40 | `capi_runtime_test` | fast | Passed | 0.62 |
| 41 | `capi_param_abi_test` | fast | Passed | 0.04 |
| 42 | `pipeline` | fast | Passed | 2.01 |
| 43 | `robot_app` | fast | Passed | 3.01 |
| 44 | `soak_test` | slow;soak | **未运行**² | — |
| 45 | `leak_test` | fast | Passed | 0.26 |
| 46 | `fuzz_e2e` | slow;fuzz | Passed | 0.09 |
| 47 | `fuzz_config` | slow;fuzz | Passed | 0.81 |
| 48 | `fuzz_recorder` | slow;fuzz | Passed | 0.78 |

¹ 含时间判据或性能判据；**"通过"只说明没触发失败阈值，不代表这些数字在 load 4–6 的板子上有意义**（§2）。
² `rk-soak` 此刻正在这块板上跑 30 分钟 soak；在 `nice -n 19` 下再叠一个 soak 会污染对方的 latency/watchdog 判据，因此主动不跑。这是本次唯一没覆盖的测试。

### 5.2 批次与耗时

| 批次 | 命令 | 项数 | ctest 报告的总耗时 |
|---|---|---|---|
| 第 1 批（被主动中断于 #31） | 全量 | 30 | 逐项之和 ≈ 28 s |
| 第 2 批 | `nice -n 19 ctest -R '^(let_test\|discovery_test\|qos_test\|budget_test\|service_test\|merger_test\|fault_test\|rt_test\|capi_test\|capi_runtime_test\|capi_param_abi_test\|pipeline\|robot_app\|leak_test)$'` | 14 | `real = 9.89 s` |
| 第 3 批 | `nice -n 19 ctest -R '^(fuzz_e2e\|fuzz_config\|fuzz_recorder)$'` | 3 | `real = 1.69 s` |

三批合计 47 项，墙钟 ≈ **40 s**。对照 x86-64 / GCC 13.3 的 48/48 ≈ 161 s——**不可直接比较**：x86 那 161 s 里含 `soak_test`（本机未跑），而且本机 load 4–6、x86 侧是 16 vCPU 空载。真要比较应看"同一台机器 GCC 11 vs GCC 13"或"同一编译器 x86 vs RK3588"，本表两者都不满足，仅作为"跑完了、很便宜"的记录。

---

## 6. 失败输出

**无。47 项执行、47 项 Passed，`ctest` 没有打印任何失败段，因此没有"每个失败的完整输出"可记录。**

`--output-on-failure` 全程开启，三份日志（`/tmp/keel-rk/ctest.log`、`ctest2.log`、`ctest3.log`）里没有任何 `***Failed`、`SEGFAULT`、`Timeout` 或非零退出码。零 warning、零失败这一点同时给了两个方向的信息：

* GCC 11.4 不会因为少了某个 C++17 库特性而编译失败（否则会有 error，而不是"测试红"）；
* 也没有出现"能编译但语义不同"的编译器相关行为差异（否则 48 项里通常会有 1–2 项在 UB/优化假设上红）。

---

## 7. GCC 11.4 与 GCC 13.3 的差异清单

任务里点名怀疑的三类特性（`std::atomic::wait`、`std::bit_cast`、structured bindings 的某些用法）**逐项查过，本仓库一处都没用**。

### 7.1 特性审计（源码 grep + 构建验证）

| 特性 | 最低 GCC | 本仓库是否使用 | 使用位置 / 依据 |
|---|---|---|---|
| `std::atomic::wait/notify_one/all`（C++20） | GCC 11（且需要 `-std=c++20`） | **未使用** | 全仓 grep `.wait(` / `atomic_wait`：0 命中。PAL 的通知走 `src/pal/notify_posix.cc` 的 **POSIX 命名信号量**（`sem_open`/`sem_clockwait`，老 glibc 回退 `sem_timedwait`），与 `std::atomic` 无关 |
| `std::bit_cast`（C++20） | GCC 11 + `-std=c++20` | **未使用** | grep `bit_cast`：0 命中；位转换用 `std::memcpy` |
| `std::jthread` / `std::stop_token`（C++20） | GCC 10 | **未使用** | grep：0 命中 |
| `std::format` / `<format>`（C++20） | GCC 13 | **未使用** | grep：0 命中；格式化用 `std::snprintf` / `std::to_string` |
| `std::span` / `<span>`（C++20） | GCC 10 | **未使用** | grep：0 命中；切片用裸指针 + 长度 |
| concepts / `requires` / `<ranges>`（C++20） | GCC 10 / 12 | **未使用** | `tools/gen_idl.cc:155` 与 `build/genidl/gen_idl.before.cc` 里的 `"requires"`、`"concept"`、`"consteval"`、`"constinit"`、`"char8_t"` 都是 **C++ 关键字表的字符串字面量**，不是语言特性 |
| `[[likely]]` / `[[unlikely]]`（C++20） | GCC 9 | **未使用** | grep：0 命中 |
| `<=>`（C++20） | GCC 10 | **未使用** | grep：0 命中（`<=>` 只在注释里作等价符号） |
| `std::latch/barrier/counting_semaphore`（C++20） | GCC 11 | **未使用** | grep：0 命中 |
| `std::atomic_ref` / `std::endian` / `std::popcount`（C++20） | GCC 10/11 | **未使用** | grep：0 命中 |
| structured bindings（C++17） | GCC 7 | 使用 | GCC 11.4 完全支持；没有"绑到 bit-field"之类 GCC 13 才放宽的用法 |
| `if constexpr` / `std::optional` / `std::variant` / `std::string_view` / `std::shared_mutex` / `std::filesystem` | GCC 7–8 | 使用 | 11.4 全部支持；`std::filesystem` 在 GCC 9+ 已并入 `libstdc++`，无需 `-lstdc++fs` |
| **`std::to_chars(double, chars_format)`** | **GCC 11** | **使用** | `include/keel/config.h` 的 `FormatDouble()`（`read` 行号 1383–1397，`to_chars` 调用在 1391–1392） |
| **`std::from_chars(double, chars_format)`** | **GCC 11** | **使用** | `include/keel/config.h` 的 `ParseDoubleValue()`（1060 行附近的 `+` 前导处理，1078–1079 的 `from_chars`） |

**唯一的版本敏感点就是最后两行**：整型 `charconv` 从 GCC 8 就有，但**浮点重载是 libstdc++ 11 才实现的**（见 §8 的出处）。本仓库两处都用的是浮点重载，且**没有 `#if __cpp_lib_to_chars` 之类的降级分支**（`config.h:1391` 与 `config.h:1078` 都是无条件调用）。

### 7.2 实测交叉验证（同一台 RK3588）

这台板子除了 `g++-11` 还装了 `g++-12` 和 `clang++-14`，顺手做了三个交叉检查：

| 编译器 | `std::to_chars(double)` / `from_chars(double)` | `__cpp_lib_to_chars` | `_GLIBCXX_RELEASE` | `keel/config.h + dp/ring.h + capi.h + graph.h + supervisor.h` 的 `-fsyntax-only`（`-Wall -Wextra -Werror`） |
|---|---|---|---|---|
| `g++ 11.4.0` | ✅ ec=ok，`1.25` 往返一致 | 201611 | 11 | **OK**（且整个项目 0 warning 编译通过） |
| `g++ 12.3.0` | ✅ | 201611 | 12 | OK |
| `clang 14.0.0`（配 libstdc++ 12） | ✅ | 201611 | 12 | OK |

第三列用同一段测试程序实测：`std::to_chars(buf, buf+64, 1.25, std::chars_format::general)` 返回 `ec_ok=1 len=4 text=1.25`，再 `std::from_chars` 回来得到 `1.250000`。也就是说 **`-std=c++17` 下 GCC 11.4 的浮点 charconv 是完整可用的**，不是"能编译但精度不对"。

> 注：`clang++-14` 在这台机器上默认配的是 libstdc++ **12**（`_GLIBCXX_RELEASE=12`），所以它证明的是"Clang 前端 + libstdc++"，不证明 libstdc++ 11 在 Clang 下也行。Clang 只做了头文件语法检查，**没有做全项目构建，不能算"已验证"**。

### 7.3 差异清单（结论形式）

| 维度 | GCC 13.3 / x86-64（基线） | GCC 11.4 / RK3588（本次） | 差异 |
|---|---|---|---|
| C++17 语言特性 | 全支持 | 全支持 | **无** |
| 本项目用到的库特性 | 全支持 | 全支持 | **无** |
| 浮点 `charconv` | 支持 | 支持 | **无** |
| `-Wall -Wextra -Werror` 警告 | 0 | **0** | **无**（两边都干净；但检查项并不完全重叠，见 §4） |
| CMake | 3.28 | 3.22.1 | CMakeLists 地板 3.20，**无影响** |
| glibc | 2.39（x86） | 2.35 | ≥ 2.34，`librt` 都是空壳，**无影响** |
| 架构 | x86-64 | aarch64，2 cluster / 8 核 | 影响**性能**，不影响正确性（§5 全过） |
| `std::atomic` 宽度与 lock-free | — | `is_always_lock_free` 由 libstdc++/`__atomic` 决定 | 未出现差异；`ring_test`/`shm_ring_test`/`borrow_test` 全过 |

**没能查的一条（诚实记录）**：`config.h` 里的 `FormatDouble()` 依赖 `to_chars` 的"最短往返"表示给出与 x86 完全一致的文本。C++17 标准要求最短往返，两个 libstdc++ 版本都是 Ryu 实现，`config_test` 全过说明文本输出符合预期；但**没有做"GCC 11 vs GCC 13 对同一批 double 的输出逐字节对比"**，因为 `/tmp/keel-rk` 的快照在跑完后被别的 agent 的工作副本混在同一个 `/tmp` 下、也没有在 x86 上跑同一测试。若要把这条变成硬结论，应当：在两台机器上跑同一段 `FormatDouble` 的黄金样例并 diff。

---

## 8. 对编译器版本的最低要求

**结论：GCC 11（libstdc++ 11）是硬地板。低于 11 会在编译期就红，而不是测试红。**

依据：

1. `include/keel/config.h` 的 `FormatDouble()` 无条件调用 `std::to_chars(char*, char*, double, std::chars_format::general)`（`config.h:1391-1392`），`ParseDoubleValue()` 无条件调用 `std::from_chars(..., double&, std::chars_format::general)`（`config.h:1078-1079`）。
2. libstdc++ 的**浮点** `to_chars`/`from_chars` 从 **GCC 11** 才有（GCC 8 只有整型重载；GCC 10 及更早调用 `std::to_chars(double)` 直接编译失败，"call of overloaded 'to_chars' is ambiguous"）。出处：[gcc PR 100146 / gcc-bugs 邮件列表](https://gcc.gnu.org/pipermail/gcc-bugs/2021-April/736905.html)、[SeqAn 的 libstdc++ charconv 对照表](http://docs.seqan.de/seqan3/3.2.0/group__std__charconv.html#1)、[StackOverflow: to_chars on double](https://stackoverflow.com/questions/63963961/what-is-the-correct-way-to-call-stdto-chars#comment132418003_63963961)。
3. 本机实测：`g++ 11.4` 的 `_GLIBCXX_RELEASE=11`、`__cpp_lib_to_chars=201611`（`-std=c++17`），浮点重载编译+运行均正确（§7.2）。

因此：

| 编译器 | 判定 | 依据 |
|---|---|---|
| GCC ≤ 10 | ❌ **不行** | 浮点 `charconv` 缺失，`config.h` 两处直接编不过 |
| **GCC 11.0 – 11.4** | ✅ 地板，**11.4.0 已实机全量验证** | 本次 |
| GCC 12 | ✅ 预期可以（`g++-12` 头文件语法检查 OK，`charconv` 实测 OK） | §7.2；**未做全项目构建** |
| **GCC 13.3** | ✅ 基线（x86-64 48/48） | `docs/22-posix-portability.md`、`README` |
| Clang ≤ 13 + libstdc++ ≤ 10 | ❌ 不行（同上，取决于 libstdc++ 版本） | 推断 |
| Clang 14 + libstdc++ 12 | ⚠️ 头文件语法检查 OK，**未全量构建** | §7.2 |

**建议写法**：`README` 里"平台"一行可以直接写 **"GCC ≥ 11（11.4 与 13.3 已实机验证），C++17，CMake ≥ 3.20"**。如果将来想去掉这个门槛，唯一要做的是给 `FormatDouble` / `ParseDoubleValue` 加一个 `#if defined(__cpp_lib_to_chars)` 的降级分支（`std::ostringstream` + `setprecision(17)` / `strtod`），但那样会丢掉"最短往返"的确定性和无 locale 依赖——按现在的产品定位（Linux 车规，GCC 11.4 的 Ubuntu 22.04 是常见 LTS 底盘），**建议保持 GCC ≥ 11 并写进 README，而不是加降级分支**。

---

## 9. `/dev/shm` 与残留

| 时点 | 容量 | 内容 |
|---|---|---|
| 测试前（19:44） | 7.8 GB tmpfs，0 使用 | 空 |
| 首轮 ctest 被中断（19:46:23）后 | — | **未单独探测**（下一次观测就是下面 19:47:27 那一行） |
| 全量功能测试后（19:47:27） | 4.0 KB / 1 % | **一个残留**：`keel_disc_crash_690728285781204_26`（1664 B，owner `orangepi`） |
| 清理并单跑 `discovery_test` 两轮后 | 0 | 空（两轮都不留残留） |
| 本次工作结束时（19:48:50） | 164 KB / 1 % | `keel.ch.soak_4_690785503489911`（167936 B）——**这是 `rk-soak` 的 soak 段，不是我的** |

关于那个 `keel_disc_crash_*` 残留，**如实说明**：

* 名字来自 `tests/discovery_test.cc:59-66` 的 `UniqueName()`：`"keel_disc_" + tag + "_" + tick + "_" + counter`，`tag == "crash"` 对应 `TestCrashReap()`（父进程 `SIGKILL` 子进程、模拟发布者崩溃）。
* **不可复现**：删掉后把 `discovery_test` 单独跑两轮，`/dev/shm` 两轮都是空的（`run1 exit=0`、`run2 exit=0`，段全清）。所以它更可能来自**同一台机器上另一个 agent 被 `SIGKILL` 掉的 `ctest`/测试进程**（当时 `/tmp` 下还有 6 个别的 `keel-*` 工作副本在跑），而不是本仓库在正常退出路径上的泄漏。
* 值得记一笔的**真问题（与本次无关但顺手发现）**：`docs/22-posix-portability.md` §9.4 / §13 规定的验收命令是 `ls /dev/shm | grep -c '^keel\.'` **必须为 0**。但 `discovery_test` 的段名是 `keel_disc_*`（下划线），`service.h` 的命名信号量是 `sem.keel...`，**都不匹配 `^keel\.`**。也就是说这条验收命令会漏掉这两类名字。建议把验收改成 `ls /dev/shm | grep -c 'keel'`，或统一命名前缀。

---

## 10. 未测项 / 后续建议

| 项 | 状态 | 建议 |
|---|---|---|
| `soak_test`（slow;soak） | **未跑** | 让 `rk-soak` 跑完 30 分钟 soak 后再补；或直接在 jetson 上跑 |
| 时间敏感判据的真实数字（`shm_rtt`、`lvis_*`、`scaling`、`coalesce`、`scheduler`、`borrow_bench`） | 通过，但**数字不可用**（load 4–6 + 常驻机器人进程） | 换 jetson，或在本机空载时段重跑；引用时务必带上 §2 的条件 |
| `g++-12` / `clang++-14` 全项目构建 | 只做了头文件 `-fsyntax-only` | 若要把它们写进支持矩阵，需要各自完整 `cmake --build` + `ctest` |
| GCC 11 vs 13 的 `to_chars` 输出逐字节比对 | 未做 | 见 §7.3 末尾 |
| ASan/UBSan（Debug） | 未跑（本轮只做 Release） | rk3588 上 `-DKEEL_SANITIZERS=ON` 可补；参见 `docs/30-sanitizers.md` |

---

## 11. 复现命令

```bash
# 0) 本机 -> rk3588（Windows 侧，脚本自带 askpass，仓库内不改任何 scripts/）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target rk3588 -Dir /tmp/keel-rk -Push

# 1) configure（cmake 3.22.1）
cmake -S /tmp/keel-rk -B /tmp/keel-rk/build -DCMAKE_BUILD_TYPE=Release

# 2) build（8 核实测 -j 6 约 70 s；与 rk-soak 抢机器时降 -j 2）
cmake --build /tmp/keel-rk/build -j 6

# 3) 全量测试
ctest --test-dir /tmp/keel-rk/build --output-on-failure --no-tests=error

# 3b) 与别的 agent 共用机器时：低优先级 + 跳过 soak
nice -n 19 ctest --test-dir /tmp/keel-rk/build --output-on-failure -E '^soak_test$'
```

本次被验证的快照（`/tmp/keel-rk`，2026-12-15 19:44 push）用哈希钉住，因为它不是 git 检出（没有 `.git`），且期间工作区被别的 agent 改动过：

```
fd1fe04a71d71e323dbea868875ba574b306607dd382e03164a96d10ff8b4cdf  include/keel/config.h   (56780 B)
69d31f80401367b52fdf74a71e3ad6ae0dde65a25d10c627480cba5064a84e1a  CMakeLists.txt
```

（本地 `include/keel/config.h` 在我 push 之后被并发编辑过——19:49 时已是 65684 B。**本文所有结论只对上面这个快照成立**；如果要复核当前工作区，请重新 push 并重跑 1–3。）
