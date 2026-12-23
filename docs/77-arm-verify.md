# 77. aarch64 复验（第二轮）：整树 80 项在 Jetson Orin 上的一次完整复跑

本轮验的是**在 x86-64 上已经全绿、但从未在 ARM 上跑过**的一批新增：
`rtps.h` + `rtps_test`（RTPS 序列化）、`service_graph_test`（102 项服务边环检测）、
`cli_test`（新入册的 1563 行 shell 端到端）、`sched_deadline_test`（`sched_setattr` 路径）、
`yaml_degradation_test`（221 项）、`Context::Build` 的 `many` 契约守卫、
`plugin_abi_test` 的布局指纹。

**一句话结论：零失败。** 整树 Release `-Werror` 构建 **92 target / 0 error / 0 warning**
（76 s）；**44/44 公开头**全部自包含可编译；全量 ctest **80/80 通过，276.48 s**；
重点 6 个二进制各跑 3 遍、`cli_test` 共跑 4 遍，**断言 0 失败**
（`plugin_abi` 的 3 遍是不带参数的用法探针、exit 2 属用法路径，另带 build dir 跑 1 遍）。
`rtps_test` 在 aarch64 上证明**与宿主端序无关**（黄金帧逐字节相同）；
`sched_deadline_test` 用 **errno=1(EPERM)** 证明 aarch64 的 `sched_setattr`（`__NR=274`）
**可达、且 56 字节 `sched_attr` 被内核接受**——但 DL 真正生效的那条路径因无
`CAP_SYS_NICE` 未跑（2 项 skip），这是本轮**唯一实质性的覆盖缺口**。
本轮新增里**最可能在 aarch64 上出问题**的是 `sched_deadline_test` 的「成功路径」
（架构专属 syscall 号 + 手工复刻的 uapi 结构）与 `cli_test` 的 8 s 夹具窗口
（时序，实测余量 4.40 s，且 `/dev/shm/keel.disc` 是全局共享资源）。

---

## 0. 任务清单与结果

| # | 任务 | 结果 | 证据 |
|---|------|------|------|
| 1 | 整树 Release 构建（`-Werror`），`-- -k` 一次列出所有失败 | **92 target / 0 error / 0 warning**，`BUILD_EXIT=0` | §3 |
| 2 | `bash scripts/check_headers.sh` | **44/44 ok**，exit 0 | §4 |
| 3 | 全量 ctest，每个失败定案 | **80/80 通过，276.48 s，0 失败**（无需定案；假绿反证见 §5.3） | §5 |
| 4 | 重点：`rtps` / `sched_deadline` / `service_graph` / `cli` / `fault_matrix` | 6 个二进制 × 3 遍 + `cli_test` 4 遍（其中 `plugin_abi` 的 3 遍不带参数，exit 2 是用法路径，另跑 1 遍带 build dir），**0 个断言失败** | §6 |
| 5 | 记录 load / 温度 / `/dev/shm` | 见 §2（跑前 / 跑后对照：**温度不变、`/dev/shm` 一个字节没多**） | §2 |
| 6 | 只诊断、不改代码 | 未改任何 `include/ src/ tests/ tools/` 下的文件；只新增了 `armverify/armfinal4/*.sh` | §1.4 |

### 本轮结论边界（**重要**）

被验的不是「此刻磁盘上的树」，而是 **2026-12-17 10:44 推送到 `/tmp/keel-af4` 的那份快照**：

```
find include src tests tools \( -name '*.h' -o -name '*.cc' \) | sort | xargs md5sum | md5sum
b60e06704bc4dd29350cd98f9311b5e4  -     # 145 个文件
```

推送之后，**有另一个并行 agent 在改 RTPS 两件文件**（本地 mtime 10:50:54 / 10:53:16 / 10:53:31）：

| 文件 | 快照里（被验） | 推送后本地（**未被验**） |
|------|----------------|--------------------------|
| `include/keel/rtps.h` | 665 行，md5 `1841e761…` | 推送后又被改写（10:53 已达 1300+ 行 / 73 KB） |
| `tests/rtps_test.cc` | 1007 行，md5 `8cbd3ef3…` | 推送后又被改写（10:53 已达 1800+ 行 / 81949 B） |

两者在 10:50:30 时本地与远端 md5 **逐字节一致**（§1.2 的表就是那次比对），
所以「§6.1 的 RTPS 结论」严格成立于上表左列那份字节；**10:50 之后新写的
RTPS 代码没有在 ARM 上跑过**。截至 10:53 的检查，其余 143 个文件的 mtime 都
早于推送时刻（未被并行改动）。

---

## 1. 被验对象与源码指纹

### 1.1 主机与工具链

```
主机      soc-1011-sh200-224
内核      Linux 6.8.12-tegra #68 SMP PREEMPT (aarch64)
板卡      Jetson Orin，14 个逻辑核（单簇 14 核），max 2601 MHz，governor=schedutil
内存      125769 MiB，无 swap
工具链    g++ (Ubuntu 13.3.0-6ubuntu2~24.04.1) 13.3.0 / target aarch64-linux-gnu
          cmake 3.28.3 / ctest 3.28.3 / glibc 2.39
身份      euid=2002（非 root），ulimit -r 0 → 没有 CAP_SYS_NICE，也没有 RT 优先级
          ulimit -l 16098544 KiB（15.35 GiB，mlockall 相关用例不受限）
远端目录  /tmp/keel-af4（`-Push -Fresh` 全新解包，未复用任何旧构建产物）
```

### 1.2 逐文件指纹（结论绑定的字节）

远端 `md5sum` 与本地同时刻 `Get-FileHash -Algorithm MD5` **逐项相同**：

| 文件 | md5 | 行数（快照） |
|------|-----|--------------|
| `include/keel/rtps.h` | `1841e761048c071b7085a85e601035e8` | 665 |
| `tests/rtps_test.cc` | `8cbd3ef32b248bee4e22f2c68aebb9e1` | 1007 |
| `src/pal/rt_posix.cc` | `f280007cbbd02037fbc0ed0b4209e1a5` | — |
| `include/keel/pal/rt.h` | `cef2317039a1b49f6a08732611a8d0e4` | — |
| `tests/sched_deadline_test.cc` | `c46dd96d5be28d295cb69481c872b9a2` | 750 |
| `tests/service_graph_test.cc` | `875d0ec86931317e44866cf01c1de55a` | — |
| `tests/cli_test.sh` | `a4876ad1ebaf3231c14a0a8553ff3d1e` | 1563 |
| `tests/cli_fixture.cc` | `4ad00567111d0619905bfd936e829030` | — |
| `tests/fault_matrix_test.cc` | `0fbe8a61eaae6eeca642e62a3fb6f458` | — |
| `include/keel/context.h` | `9f1a76ff8fe54178164cd71b2e1b8f82` | — |
| `tests/context_test.cc` | （快照内，mtime 10:35，推送后未变） | — |
| `include/keel/runtime.h` | `c761ea6d76ed80d4f95982117a2f613a` | — |
| `tests/plugin_abi_test.cc` | `80823119496cfb46952d5ae63a4b1d1c` | — |
| `tests/yaml_degradation_test.cc` | `36e79773a3b5bc0a1578aed2461adf99` | — |
| `CMakeLists.txt` | `b4e4e3768b04a74899dddbd517697b2c` | 655 |

头文件计数：`include/keel` 下 **47** 个 `.h`，按 `check_headers.sh` 的排除规则
（`keel/detail/*`、`keel/test/*`、`*_impl.h`）去掉 3 个 → **44 个公开头**。

### 1.3 本轮的验证脚本（不属于产品代码）

`armverify/armfinal4/`：`00_env.sh`（只读快照）、`01_build.sh`、`02_headers.sh`、
`03_ctest.sh`、`04_focus.sh`、`05_env_after.sh`、`06_cli_trace.sh`（时序探针）。
全部只读源码树，只写 `/tmp/keel-af4/logs/`。

### 1.4 没有改产品代码

`git` 不可用（推送时排除了 `.git`），改没改代码用 §1.2 的 md5 与 145 文件总指纹
`b60e0670…` 对照即可：构建前后所有源文件 md5 不变，`build-arm/` 与 `logs/` 之外
没有新增文件。

---

## 2. 环境：为什么这些数字不是环境造出来的

同一台机器，**跑前 / 跑后**对照：

| 指标 | 跑前 10:44:19 | 跑后 10:52:11 | 判读 |
|------|---------------|---------------|------|
| load1 / 5 / 15 | 1.75 / 1.31 / 0.73 | 1.35 / 2.55 / 1.71 | 见下面的归因 |
| `cpu-thermal` | 44750 (44.75 °C) | 44812 (44.81 °C) | **+0.06 °C，全 80 项没把板子跑热** |
| `tj-thermal` | 44937 (44.94 °C) | 44968 (44.97 °C) | 同上 |
| `/dev/shm` 已用 | 472 KiB / 62 GiB | 472 KiB / 62 GiB | **一个字节没多**，没有残留段 |
| `scaling_cur_freq` | 1.404–1.836 GHz | 最高 2.601 GHz | 跑到满频，**没有热降频** |

**负载归因。** 构建期 `-j6`，ctest 期串行，采样到的 load 峰值 3.46（构建中）、
4.76（10:50，`soak_test` 的 14 线程 + `cli_test`）、2.02（`cli_test` 重点重跑前）。
`ps` 里除我自己的进程外，CPU 占用最高的是**内核线程**：

```
root 1663474 7.2% kworker/u28:2-devfreq_wq
root 1615981 6.9% kworker/u28:0-ext4-rsv-conversion
root    1756 2.1% cannelloni        root 321621 1.9% sysmond
```

没有第二个用户/第二个构建进程；`/dev/shm` 里除机器人栈的固定文件外，只有**两条
12 月 15 日 19:47/19:48 的旧 `keel.ch.soak_*`**（上一轮 soak 留下的，本轮开始前就在，
本轮结束后仍是这 472 KiB）。也就是说：load 数字在本机**不是干净的指标**
（D 状态的 kworker 会把 load 抬起来），但「有没有邻居抢核」这个问题由
`ps` + `/dev/shm` + 逐项耗时三路证据一起回答：没有。

温度与频率是这轮最要紧的两项，因为 `fault_matrix_test`（F09 CPU 饱和）、
`phase_test`、`graph_runner_health_test` 都带时限判据；**跑前/跑后温差 0.06 °C、
频率跑到 2.6 GHz**，所以它们即使有抖动也不能归给热降频。

---

## 3. 整树 Release 构建（`-Werror`）

```bash
cmake -S /tmp/keel-af4 -B /tmp/keel-af4/build-arm \
      -DCMAKE_BUILD_TYPE=Release -DKEEL_WERROR=ON -DKEEL_SANITIZERS=OFF \
      -DKEEL_BUILD_TESTS=ON -DKEEL_BUILD_BENCH=ON
cmake --build /tmp/keel-af4/build-arm -j6 -- -k
```

| 项 | 值 |
|----|----|
| `CONFIGURE_EXIT` | 0（configure 0.5 s + generate 0.1 s） |
| `BUILD_EXIT` | **0** |
| `Built target` 行数 | **92** |
| `error:` 行数 | **0** |
| `warning:` 行数 | **0** |
| 构建墙钟 | **76 s**（10:44:20 → 10:45:36），产物 52 MB |
| 实际编译选项 | `-O3 -DNDEBUG -std=c++17 -Wall -Wextra -O2 -Werror` |
| 编译器 target | `aarch64-linux-gnu` |
| 构建目录 | 全新（`rm -rf` 后 configure），没有复用任何 x86 产物 |

`-- -k` 的作用是「一个 TU 失败也继续编完其余」：本轮 0 个失败，所以没有可列出的
失败清单——这正是任务 1 要的结果，而不是「命令没跑」。

> 对比上一轮（docs/69）：77 target → 本轮 **92 target**；80 个 ctest 项。

---

## 4. 44 个公开头文件自包含

```bash
bash /tmp/keel-af4/scripts/check_headers.sh -v -j 6
```

```
OK: 44 个公开头文件全部自包含可编译（g++）
HEADERS_EXIT=0
OK_COUNT=44
```

exit 0、44 条 `ok`、0 条 `FAIL`。每个头都用
`g++ -std=c++17 -Iinclude -fsyntax-only -Wall -Wextra` 单独编一遍，
失败会打印前 8 行报错（本轮机一次都没触发）。

---

## 5. 全量 ctest：80/80

### 5.1 数字

| 项 | 值 |
|----|----|
| `ctest -N` | **Total Tests: 80**（与 x86 基线一致） |
| 执行 | `ctest --test-dir build-arm --output-on-failure --timeout 1200`，**串行**（不并行，见 §5.4） |
| 结果 | **100% tests passed, 0 tests failed out of 80** |
| `CTEST_EXIT` | **0** |
| 总墙钟 | **276.48 s**（10:45:49 → 10:50:26） |
| 失败 / 超时 / Not Run | **0 / 0 / 0** |

### 5.2 逐项耗时（全部 80 项，单位 s）

| # | 测试 | s | # | 测试 | s |
|---|------|---:|---|------|---:|
| 1 | ring_test | 0.11 | 41 | gen_idl | 3.07 |
| 2 | shm_ring_test | 0.01 | 42 | cdr_test | 0.05 |
| 3 | shm_rtt_test | 0.05 | 43 | health_test | 0.11 |
| 4 | wakeup_test | 0.10 | 44 | supervisor_test | 0.24 |
| 5 | borrow_test | 0.00 | 45 | supervisor_config_test | 0.00 |
| 6 | borrow_shm_test | 0.22 | 46 | recorder_test | 0.09 |
| 7 | loan_test | 0.17 | 47 | replay_test | 0.99 |
| 8 | ring_integrity_test | 0.44 | 48 | gateway_test | 0.01 |
| 9 | loan_xproc_test | 1.66 | 49 | gateway_cdr_test | 0.07 |
| 10 | coalesce_test | 2.03 | 50 | **rtps_test** | **0.01** |
| 11 | borrow_bench | 0.03 | 51 | clock_test | 0.12 |
| 12 | scaling_test | 10.24 | 52 | clock_health_test | 0.01 |
| 13 | lvis_inproc | 0.21 | 53 | let_test | 2.87 |
| 14 | phase_test | 9.93 | 54 | discovery_test | 0.52 |
| 15 | lvis_sweep | 6.53 | 55 | qos_test | 0.00 |
| 16 | lat_1mb | 7.33 | 56 | budget_test | 0.01 |
| 17 | ring_stress | 6.51 | 57 | service_test | 0.21 |
| 18 | jit_w5 | 12.14 | 58 | service_spec_test | 0.00 |
| 19 | deployment_test | 0.00 | 59 | service_type_test | 0.01 |
| 20 | context_test | 0.13 | 60 | merger_test | 0.13 |
| 21 | context_call_test | 0.15 | 61 | merger_deep_test | 0.48 |
| 22 | ports_test | 0.00 | 62 | fault_test | 0.04 |
| 23 | channel_test | 0.21 | 63 | **fault_matrix_test** | **19.39** |
| 24 | e2e_test | 1.33 | 64 | rt_test | 0.12 |
| 25 | e2e_auth_test | 2.11 | 65 | deploy_cores_test | 0.07 |
| 26 | channel_auth_test | 0.23 | 66 | keel_run | 9.99 |
| 27 | scheduler_test | 1.45 | 67 | **cli_test** | **11.94** |
| 28 | sched_attr_test | 0.13 | 68 | **plugin_abi_test** | **0.01** |
| 29 | **sched_deadline_test** | **0.21** | 69 | plugin_dso_split_test | 0.00 |
| 30 | graph_test | 0.03 | 70 | capi_test | 0.01 |
| 31 | **service_graph_test** | **0.00** | 71 | capi_runtime_test | 1.07 |
| 32 | graph_runner_health_test | 0.36 | 72 | capi_param_abi_test | 0.04 |
| 33 | config_test | 0.01 | 73 | pipeline | 2.01 |
| 34 | yaml_test | 0.01 | 74 | robot_app | 3.01 |
| 35 | **yaml_degradation_test** | **0.01** | 75 | soak_test | 120.01 |
| 36 | profile_test | 0.00 | 76 | leak_test | 0.29 |
| 37 | metrics_test | 0.37 | 77 | fuzz_e2e | 0.05 |
| 38 | param_test | 0.30 | 78 | fuzz_config | 0.39 |
| 39 | idl_test | 0.00 | 79 | fuzz_recorder | 2.06 |
| 40 | kidl | 16.57 | 80 | fuzz_yaml | 15.63 |

**0 个失败，所以「每个失败定案」这一项没有对象。** 有一个**非失败**的非零退出码
被定案（§6.6）：`plugin_abi_test` 直接运行（不传 build dir）时 exit 2，那是
`用法：plugin_abi_test <build-dir>`，不是断言失败；ctest 会传 `${CMAKE_CURRENT_BINARY_DIR}`
（`CMakeLists.txt:451`）。

### 5.3 为什么这 80 个绿不是假绿

零失败最怕「测试没跑」。下面每条都排除了这种可能：

1. **发现数与执行数一致**：`ctest -N` = 80，日志里 `1/80 … 80/80` 逐条出现，
   没有 `Not Run`、没有 `***Failed`、没有 `***Timeout`。
2. **耗时分布合理**：`soak_test 120.01 s`（它自己的 soak 时长）、`fault_matrix 19.39 s`、
   `kidl 16.57 s`、`fuzz_yaml 15.63 s`——不是一批 0.00 s 的空跑。
3. **测试自带的正向计数**（下面每个都是被测二进制自己打印的）：
   `service_graph 102 项`、`yaml_degradation 221 checks / 0 failures`、
   `fault_matrix 20448 checks / 12 个 case 全部跑完`、`plugin_abi 101 项 / 0 项失败`、
   `cli_test 通过 319 项，失败 0 项`、`sched_deadline 检查 109 项 / 失败 0 / 跳过 2`、
   `rtps PASS: all rtps tests passed`（13 组）。
4. **有一个显式的 skip 被如实打印**：`sched_deadline_test` 的 2 条 `[skip]`
   （没有 `CAP_SYS_NICE`）说明「跳过」在这套测试里是**显式**的，不是静默通过。
5. **失败路径本身被反证过**：`plugin_abi_test` 的第 [5] 组就是「布局指纹不符 →
   必须拒绝」，本轮实测拒绝成功（§6.6）；`cli_test` 自己也有 319 条断言，
   任何一条不成立都会 `FAIL` 并让脚本 exit 1（本轮 4 次运行全 0）。
6. **本轮唯一一次 exit 1 是我探针自己的错**：第一次跑 `06_cli_trace.sh` 时把 build dir
   传成 `.`，脚本按 `$ROOT/.` 解析，找不到 `keel-cli`，`CLI_EXIT=1`；
   改成绝对路径 `/tmp/keel-af4/build-arm` 后 319/0 全过。这是**调用方式**问题，
   不是测试或 ARM 的问题（`cli_test.sh:37-40` 明确要求绝对路径或相对仓库根）。

### 5.4 为什么串行

共享 Jetson 上并行跑 ctest 会把「测试自己超时」和「邻居抢核」混在一起，事后分不开。
本轮 ctest 用默认串行（`-j1`），`fault_matrix_test`（19.39 s，`slow;fault`）、
`soak_test`（120 s）都是独占跑的。构建阶段才用 `-j6`。

### 5.5 失败定案口径（本轮 0 失败，口径先钉死）

任务要求每个失败归入「ARM 真问题 / 环境 / 测试自身时序」之一。本轮的判据是：

| 类别 | 判据（本轮的探针） | 本轮是否出现 |
|------|-------------------|--------------|
| **ARM 真问题** | 直接跑 3/3 必现；与权限无关的那部分断言也失败；字节级/ABI 级 golden 对不上；换构建（debug）仍失败 | **无** |
| **环境** | 与 load/温度/`/dev/shm` 残留/权限相关；低负载重跑即过；日志里能指到具体外部资源 | **无**（温度 44.75→44.81 °C、`/dev/shm` 472 KiB 不变、无邻居进程、无残留段） |
| **测试自身时序** | 重跑即过；失败点落在固定的绝对时间预算上（如 `cli_test` 的 8 s 夹具窗口）；断言数与耗时对不上 | **无**（唯一有时序预算的 `cli_test` 实测用 3.60 s / 8 s，4 次运行全过） |
| **权限相关跳过** | 非 root 下 `EPERM` 分支是设计内降级；测试自己打印 `[skip]` | **有 2 条**（`sched_deadline_test`），已按设计归类，不算失败 |

唯一的非零退出码是 `plugin_abi_test` 不带参数直接运行（exit 2），打印
`用法：plugin_abi_test <build-dir>`——**调用方式问题**，带 build dir 后 101 项全过，
归入「不是失败，只是入口契约」。

---

## 6. 重点模块逐个定案

### 6.1 `rtps_test`：字节序**不是**风险，已证

**为什么它本来最值得怀疑。** RTPS 线格式有 E 位（bit 0 of submessage flags）决定
多字节字段的字节序；aarch64 是弱内存序，而且实现里如果图省事用
`memcpy(&u64, buf, 8)` 或裸 `reinterpret_cast<uint64_t*>`，就会同时踩上
「宿主端序」和「非对齐访问」两个坑。

**源码事实（`include/keel/rtps.h`，md5 `1841e761…`）：**

* 所有多字节读写都是**逐字节移位**，不经过宿主整数布局：
  `StoreU16` 在 `rtps.h:322`、`StoreU64` 在 `341`、`LoadU16` 在 `332`、`LoadU64` 在 `348`；
* `SerializeData` 的 E 位在 `rtps.h:527`（`flags = endian == kLittle ? 0x01 : 0x00`），
  之后 `octetsToNextHeader`（536）、`extraFlags/octetsToInlineQos`（537-538）、
  writerSN（541）全部走 `StoreU*`，**没有一个字段跟宿主端序有关**；
* `EntityId_t` 是 4 个不透明字节，`StoreEntityId`（358）按 b0..b3 落盘、端序无关；
* 载荷只 `memcpy`（545），不做类型双关；头文件里**没有** `reinterpret_cast`
  （grep 全文件仅 `static_cast<uint8_t*>`），没有 `alignas`，没有 `uint64_t*` 解引用。

**实测（`logs/focus_rtps_test.log`，3 遍）：**

```
PASS: all rtps tests passed      ×3    (13 组用例/遍)
payload=1020 frame=1064  28.2 / 29.9 / 30.9 ns/frame   (32–35 Mframe/s)
```

* 黄金帧用例 `rtps_test.cc:223-278` 把 **LE 帧 48 字节**与 **BE 帧 48 字节**逐字节
  钉死（`CHECK_BYTES`）——ARM 上三遍都过，等价于「aarch64 产出的字节与 x86 完全相同」；
* 宿主端序另行确认：`lscpu` 的 `Byte Order: Little Endian`、
  `python3 -c 'sys.byteorder'` = `little`；
* 截断/越界/缓冲不足/畸形帧/1 KB 大载荷/EntityId/CDR 桥接链全部含在 13 组里；
* 吞吐用例（`rtps_test.cc:948-990`）**只打印、不设门槛**，因此 30 ns/frame（x86 是
  17–22 ns，约 1.4–1.8×）不会造成 ARM 上的偶发失败。

**定案：不是问题，而且是「结构上不可能有端序问题」——宿主端序只影响我们写哪个
E 位，不影响字段布局；两种 E 位都有黄金字节覆盖。**

### 6.2 `sched_deadline_test`：syscall 号在 aarch64 上是对的，但「生效路径」没跑

**为什么它本来最值得怀疑。** `sched_setattr` 是**裸 syscall**，x86-64 是 314、
aarch64 走 asm-generic 是 **274**；glibc 既不导出 `sched_setattr()` 包装，也不导出
`struct sched_attr`，实现只能自己按 uapi 复刻一份 56 字节结构。任何一处（syscall 号、
结构体字段顺序/大小/对齐、`size` 字段）错了，内核都会返回 `ENOSYS`/`EINVAL`。

**源码事实：**

* `src/pal/rt_posix.cc:84` 复刻 `SchedAttr`（size/policy/flags/nice/priority/runtime/
  deadline/period/util_min/util_max），`98` 处有
  `static_assert(sizeof(SchedAttr) == 56, ...)`；
* `74-76` 用 `#if defined(__linux__) && defined(SYS_sched_setattr) && defined(SYS_sched_getattr)`
  决定 `KEEL_HAVE_SCHED_ATTR`；`169-182` 的 `DeadlineSet` 直接
  `::syscall(SYS_sched_setattr, 0, &attr, 0)`，`191-202` 的 `DeadlineGet` 同理。
  也就是说**它没有硬编码 314/274**，号来自头文件宏——但「宏在 aarch64 上是否存在、
  值对不对」只能实测。
* `pal/rt.h:145-149` 把 `kNativeSchedDeadline` 固定为 ABI 数值 6
  （`executor_plan.h:95` 还有一条 `static_assert == 6`），`rt_posix.cc:67-70`
  再把它钉在 glibc 的 `SCHED_DEADLINE` 上——编译期就保证了策略号。

**实测（`logs/focus_sched_deadline_test.log`，3 遍，每遍 109 项 / 0 失败 / 2 skip）：**

```
euid=2002 逻辑核=14
DL 能力探测：不可用（会降级） errno=1(Operation not permitted) 回读=0/0 ns
SetCurrentThreadDeadline(200us/1ms) -> 失败 errno=1(Operation not permitted)
[skip] 当前进程没有 CAP_SYS_NICE：DL 的 EPERM 是设计内的降级路径
runtime>period / runtime=1023 / period=0 -> EINVAL（与权限无关）
[PASS] API 形状 / 配置校验 / PAL 原语 / 端到端 / 共存 / 映射与 Build 期
```

这三行 errno 是本轮**最有信息量的 ARM 证据**：

| 观察 | 能推出什么 | 排除了什么 |
|------|-----------|-----------|
| 合法参数 → **EPERM(1)** | 274 号 syscall **存在**，内核走完了参数校验，只差权限 | 排除 `ENOSYS(38)`（号错/未定义宏）、排除 `EINVAL(22)`（56 B 结构或字段错） |
| `runtime>period` → **EINVAL(22)** | 内核**读懂了**我们复刻的 `sched_attr`（`size=56` 被接受，runtime/deadline/period 解析正确） | 排除「结构体布局不对，内核当成垃圾」 |
| `runtime=1023` → EINVAL、`period=0` → EINVAL | 内核的边界校验在 aarch64 上与 x86 同一条路径 | 排除「ARM 内核策略不同」 |
| `pthread_attr_setschedpolicy(SCHED_DEADLINE)` / `pthread_setschedparam(...)` → 打印后断言 EINVAL | glibc 2.39 在 aarch64 上同样不放行 DL 的 pthread 路径 | — |

syscall 号另行钉死（`logs/focus_probe.log` + 现场探针）：

```
$ echo '#include <sys/syscall.h>' | gcc -E -dM -x c - | grep sched_setattr
#define SYS_sched_setattr __NR_sched_setattr
#define SYS_sched_getattr __NR_sched_getattr
$ grep -n '__NR_sched_setattr' /usr/include/asm-generic/unistd.h
665:#define __NR_sched_setattr 274
$ getconf GNU_LIBC_VERSION
glibc 2.39
$ uname -m
aarch64
```

**定案：aarch64 上「syscall 号 + uapi 结构 + 参数校验」全部正确。**
**但必须写清楚覆盖缺口**：本机 `euid=2002`、`ulimit -r 0` → 没有 `CAP_SYS_NICE`，
所以 `sched_setattr` **成功**的那条路径（真的切到 DL、`sched_getattr` 回读
runtime/period 相符、DL 线程真的按 CBS 跑）在本轮**一次都没执行**，
`TestPalPrimitive`/`TestSchedulerDeadline` 各 skip 一次（共 2 skip）。
这条路径在 aarch64 上仍然**未被验证**，见 §7。

### 6.3 `service_graph_test`：102 项，纯计算

`tests/service_graph_test.cc`（md5 `875d0ec8…`）测的是服务边的入图方向
（`client --service--> server`，调度方向 `server -> client`）、环检测
（service+after 混排、互相调用、三节点环、自环）、重复边去重、跨进程服务拒绝、
服务端周期必须 ≤ 调用方周期（`E_GRAPH_SERVICE_PERIOD`）等。

* 3 遍全部 exit 0，末行 `全部 102 项检查通过`；
* 实现只在 `std::vector<size_t>` / `std::set<pair<size_t,size_t>>` 上做下标运算
  （`include/keel/graph.h:607-676`），**没有任何宿主字节序、指针宽度或
  `long`/`size_t` 宽度假设**（LP64 两边一致，且代码用 `size_t` 而不是 `long`）。
* ctest 里 0.00 s，属纯计算，耗时与架构无关。

**定案：没有问题。**

### 6.4 `cli_test`：319 条断言，4 次全过，但有 8 s 窗口与共享注册表两个风险

`tests/cli_test.sh`（md5 `a4876ad1…`，1563 行）是新入册的 shell 端到端：
`doctor / ls / gc / top / graph / analyze` 六条子命令 + 退出码契约（0/1/2/3/4/5）。

**实测：**

| 运行 | 结果 |
|------|------|
| ctest（`ctest -R '^cli_test$'`） | Passed **11.96 s** |
| 直接跑 2 次（`bash tests/cli_test.sh /tmp/keel-af4/build-arm`） | exit 0 / exit 0 |
| 带 `PS4=$EPOCHREALTIME` 的 `bash -x` 时序探针 | exit 0，**通过 319 项、失败 0 项**，总墙钟 **11.96 s** |

**时序风险（本轮唯一的真实脆弱点）。** 脚本用一种「活发布者」夹具验证 `ls/top/gc`
的在用判定：夹具 `--seconds 8`（`cli_test.sh:831`），而所有需要活进程的断言
（ls 在用的通道、top 的「在线 N 条」、`--pid` 过滤、gc 不删活段……）必须在这 8 s 内
跑完，脚本直到 `cli_test.sh:1150` 才 `wait` 夹具。探针时间戳：

```
+T1797475984.781727  cli_fixture run --prefix clifix-1708503 --seconds 8 ...
+T1797475988.377385  wait 1708692
                     ^^^^^^^^^^ 3.60 s
```

**8 s 窗口只用了 3.60 s，余量 4.40 s（约 2.2×）。** 这在本机（load 2.0、无邻居）
是安全的，但它是一个**固定 8 s 的绝对时间预算**：如果哪天 Jetson 被别的 agent
的 `-j6` 构建压住、或 `python3` 启动变慢、或 `timeout 2` 那段被拉长，先失败的会是
`top` 的「在线 ≥ 2 条」和 `ls` 的 `in-use` 断言，而不是真的产品缺陷。
本次 4 次运行（ctest 1 + 直接 2 + 探针 1）都没碰到。

**第二个风险：`/dev/shm/keel.disc` 是全局共享的。** 通道名有唯一前缀
（`PREFIX=clifix-$$`，`cli_test.sh:46`），但发现注册表固定是 `/dev/shm/keel.disc`，
且脚本会记录「跑之前是否已存在」（`252-256`），结束时按记录决定删不删。
同一台机器上两个 checkout/两个用户**同时**跑 `cli_test` 会互相看到对方的槽位，
`top` 的「注册表里共 2 条」「在线 ≥ 2 条」这类计数断言会失败。本轮 `/dev/shm`
在跑前跑后都是 472 KiB、没有 `keel.disc` 残留，只有一个 agent 在用，所以没触发。

**副作用审计：** 脚本自己会临时创建 `/dev/shm/keel.ch.clifix-*`、`sem.keel.*`、
`keel.disc`，并在 `cleanup` 里删**自己建的**那些（`cli_test.sh:220-232`）。
跑完 `/dev/shm` 一个字节没多（§2），说明清理生效。

**定案：通过；风险是测试自身的时序/共享资源，不是 ARM 正确性问题。**

### 6.5 `fault_matrix_test`：20448 项断言、12/12 个 case

`tests/fault_matrix_test.cc`（md5 `0fbe8a61…`）是最大的一块：跨进程故障矩阵
（子进程复用 `/proc/self/exe --child`，`fault_matrix_test.cc:484`），
覆盖崩溃/挂起/信号/段损坏等 12 个 case。ctest 里 **19.39 s**（`slow;fault`，
TIMEOUT 900）。

```
[pass] fault_matrix_test: 12 个 case 中 12 个跑完（20448 checks, 0 failures）
20448 checks, 0 failures, 0 cases without any observable signal, 0 skipped
```

3 遍直接运行全部 exit 0。里面确实有 `sleep_for` 与时限判据
（`fault_matrix_test.cc:212/1334/2823/2884`），但本轮温度不变、频率满格、
无邻居抢核，且 3 遍都过——**没有一条失败需要归因**。

**定案：没有问题。**

### 6.6 其余新项：`yaml_degradation`、`plugin_abi`、`Context::Build` 的 `many`

**`yaml_degradation_test`（md5 `36e79773…`）**：3 遍 exit 0，
`221 checks, 0 failures`。纯 YAML/降级策略计算（`std::atomic<uint64_t>` 计数 +
`Supervisor::Action` 表），无架构相关代码。ctest 0.01 s。

**`plugin_abi_test`（md5 `80823119…`）**：这是本轮**最依赖 ABI 布局**的一项，
但它的判据是「宿主与插件用同一份头编译出来的指纹必须相等」，所以天然跨架构成立。

```
[5] 自动失效：加一个字段（不 bump kPluginAbi）-> 指纹不同 -> 拒绝
  正常插件     abi=1 layout=0x57cb2490c386f5f6
  加字段的插件 abi=1 layout=0xce0123d71428acae（宿主 0x57cb2490c386f5f6）
  拒绝理由：… **布局不符**
[6] 跨 DSO 单例：Counters() host=0xaaaabae800d8 plugin=0xaaaabae800d8
  断言 101 项，失败 0 项 / RESULT: PASS
```

* aarch64 上宿主指纹是 `0x57cb2490c386f5f6`（非 0、64 位）；插件侧同一个值；
  故意加字段的插件得到 `0xce0123d71428acae` → 被拒。**指纹算法在 LP64/aarch64 上
  与 x86 行为一致**（`runtime.h:478` 的成员表 + `:594` 的编译期常量 + `:1998-2002`
  的拒绝逻辑，均与架构无关）。
* `plugin_abi_test` 直接运行（不传 build dir）会 exit 2，打印
  `用法：plugin_abi_test <build-dir>`——这是**用法路径**，不是失败。ctest 传
  `${CMAKE_CURRENT_BINARY_DIR}`（`CMakeLists.txt:451`），那一遍 exit 0、101 项全过。
  这条要写下来，否则下一次有人手动跑看到 exit 2 会误判。

**`Context::Build` 的 `many` 守卫（`context.h:1691-1703`，md5 `9f1a76ff…`）：**

* 设计是「`deploy::Validate` 报 `E_MANY_UNSUPPORTED`；Build 只在**没有**这条时
  才补 `E_CONTEXT_MANY_UNSUPPORTED`」，即防回归的**契约守卫**；
* `tests/context_test.cc:1523-1559` 的 `TestManyRejectedWithoutPrevalidation`
  故意不先 `Validate` 直接 `Build`，断言：`E_MANY_UNSUPPORTED` 在、`many=true` 在、
  `1 个发布者` 在、`Merger` 在，且**不叠加** `E_CONTEXT_MULTI_WRITER` /
  `E_CONTEXT_MANY_UNSUPPORTED`；再做 `many=false` 的正向对照（同一张图必须能 Build）。
  该用例随 `context_test` 在 ctest 里 0.13 s 通过。
* **覆盖缺口（诚实记录）**：`E_CONTEXT_MANY_UNSUPPORTED` 这一支在
  「Validate 的 many 规则没被删」的前提下**不可达**，所以测试只能证明「不重复报」，
  不能证明「Validate 漏报时守卫真的会补上」。这是设计使然（要触发得先改 Validate），
  但与 ARM 无关。

---

## 7. 这一轮新增里，哪个在 aarch64 上最可能有问题

按「真实风险 × 当前证据强度」排序：

### #1 `sched_deadline_test`：架构相关性最高，且成功路径**没跑**

* 它是唯一直接依赖**架构专属 syscall 号**（274 vs 314）与**手工复刻的内核 ABI 结构**
  （56 B `sched_attr`）的新增；`rtps` 的端序、`service_graph` 的图算法都没有这种
  「写错一个字节就全错」的 ABI 面。
* 本轮已经证明的是「**syscall 可达 + 参数被内核读懂**」（EPERM/EINVAL 的区分，
  §6.2）；**没有**证明「DL 真的生效、回读相符、线程按 CBS 跑」——后者需要 root
  或 `CAP_SYS_NICE`，本机 `ulimit -r 0`，2 项 skip。
* 如果 aarch64 上真有问题，最可能的形态是：`sched_setattr` 成功但
  `sched_getattr` 回读的 runtime/period 与请求不符（内核版本差异 / 单位 /
  `sched_flags` 语义），或 DL 线程在 14 核单簇拓扑上的准入（`dl_bw`）与 x86 不同。
  **这两种都不会被本轮的 EPERM 分支覆盖。**
* 可证伪的下一步（需要 root，**不是**本轮该做的事）：
  `sudo ./sched_deadline_test` 或 `sudo setcap cap_sys_nice+ep` 后重跑，
  看 `[4]` 的「有 CAP_SYS_NICE -> 应生效」分支是否 109 项全过、skip 归零。

### #2 `cli_test`：最可能**失败**（但不是 ARM 正确性问题）

* 8 s 活夹具窗口 + 319 条断言，实测 3.60 s / 4.40 s 余量（§6.4）。在本机安全，
  但这是**绝对时间预算**，在共享 Jetson 上被别的构建压住时会先崩 `top`/`ls` 的
  在-used 断言——看起来像「ARM 上 top 采样不到通道」，实际是测试自己等不及。
* `/dev/shm/keel.disc` 是全局单例：同一台机器并行跑两个 `cli_test` 会互相污染。
  这一点与架构无关，但 Jetson 是多 agent 共用的，**本机风险高于 x86 单机**。
* 建议（不改代码，只改使用方式）：arm 上跑 `cli_test` 时独占机器；
  或把 `--seconds 8` 做成环境变量（这属于后续改动，不在本轮范围）。

### #3 `plugin_abi_test`：指纹值本身就是架构相关，但判据不依赖它等于某个常数

* 布局指纹 `0x57cb2490c386f5f6` 是 aarch64/libstdc++ 下的值（x86 上大概率不同），
  但测试只比较「宿主 == 插件」「stale != 宿主」，两边同一构建产出，所以跨架构自洽。
* 真正的风险只在「跨架构预编译插件」——ELF machine 都不同，加载会先失败，
  不属于本测试范围。

### #4 `rtps_test`：结论最硬的一项

* 端序处理全部逐字节移位、黄金帧 LE/BE 双覆盖、无 `reinterpret_cast`/无对齐假设
  （§6.1）。宿主端序只决定写哪个 E 位。**没有发现任何 aarch64 风险。**

### #5 `service_graph_test` / `yaml_degradation_test` / `Context::Build many`

* 纯下标/纯计算/纯诊断文本，无架构相关面。唯一要记的是 §6.6 的
  `E_CONTEXT_MANY_UNSUPPORTED` 不可达（设计使然）。

---

## 8. 结论

1. **整树在 aarch64 上是绿的**：92 target / 0 error / 0 warning、44/44 头、
   ctest **80/80（276.48 s）**。没有任何失败需要归因给 ARM、环境或测试时序。
2. **`rtps_test` 的端序结论是「结构上不可能出错」**，不只是「这次跑过了」：
   逐字节移位 + LE/BE 双黄金帧，ARM 产出的 48 字节与 x86 逐字节相同。
3. **`sched_deadline_test` 证明了 aarch64 的 `sched_setattr` 号（274）与 56 B
   `sched_attr` 是对的**（EPERM 而非 ENOSYS/EINVAL），但 DL **生效**路径因
   `CAP_SYS_NICE` 缺失未跑（2 skip）——这是本轮唯一实质性的覆盖缺口，
   也是下一轮最值得补的一次实验（root 下重跑）。
4. **最可能出问题的新增**：`sched_deadline_test` 的成功路径（架构 ABI 面最大、
   当前证据最弱）；其次是 `cli_test` 的 8 s 窗口与共享 `/dev/shm/keel.disc`
   （会表现为「ARM 上 top/ls 看不到活通道」，实为测试时序/并发问题）。
5. **环境不是解释项**：温度 44.75 → 44.81 °C、频率跑到 2.6 GHz、`/dev/shm`
   前后都是 472 KiB、没有第二个用户进程。load 数字被 D 状态 kworker 抬高，
   不能当「有邻居」的证据。
6. **快照边界**：本轮结论绑定 `b60e06704bc4dd29350cd98f9311b5e4`（145 文件）。
   推送后 `include/keel/rtps.h` 与 `tests/rtps_test.cc` 被并行 agent 重写
   （10:50/10:53），**新字节没有在 ARM 上验过**，需要另行复跑。

---

## 附录 A：复现命令

```bash
# 0) 推送（Windows 侧）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target jetson -Dir /tmp/keel-af4 -Push -Fresh

# 1) 环境快照（只读）
bash /tmp/keel-af4/armverify/armfinal4/00_env.sh

# 2) 整树 Release + -Werror，-k 一次列出所有失败
bash /tmp/keel-af4/armverify/armfinal4/01_build.sh

# 3) 44 个公开头
bash /tmp/keel-af4/armverify/armfinal4/02_headers.sh

# 4) 全量 ctest（串行）
bash /tmp/keel-af4/armverify/armfinal4/03_ctest.sh

# 5) 重点 6 个二进制 ×3 + cli_test（ctest 1 次 + 直接 2 次）+ 探针
bash /tmp/keel-af4/armverify/armfinal4/04_focus.sh

# 6) 跑后环境
bash /tmp/keel-af4/armverify/armfinal4/05_env_after.sh

# 7) cli_test 时序探针（PS4 用 EPOCHREALTIME，不需 fork）
bash /tmp/keel-af4/armverify/armfinal4/06_cli_trace.sh
```

## 附录 B：证据文件（远端 `/tmp/keel-af4/logs/`）

| 文件 | 内容 |
|------|------|
| `env.txt` | 跑前 uname/load/温度/频率/`/dev/shm`/ulimit/工具链/指纹 |
| `env_after.txt` | 跑后同上 |
| `configure.log` / `build.log` / `build_result.txt` | 配置与整树构建（0 error / 0 warning / 92 target） |
| `headers.log` | 44 头逐个 ok |
| `ctest_list.log` / `ctest.log` | `Total Tests: 80` 与 80/80、276.48 s |
| `focus_summary.txt` | 6 个二进制 ×3 的 exit code 汇总 |
| `focus_rtps_test.log` | 13 组用例 ×3、30 ns/frame |
| `focus_sched_deadline_test.log` | euid/EPERM/EINVAL/109 项/2 skip ×3 |
| `focus_service_graph_test.log` | 102 项 ×3 |
| `focus_yaml_degradation_test.log` | 221 checks ×3 |
| `focus_plugin_abi_test.log` | 直接运行的用法 exit 2 |
| `focus_fault_matrix_test.log` | 20448 checks / 12 case ×3 |
| `focus_cli_test.log` | ctest 1 次 + 直接 2 次，319 项/0 失败 |
| `focus_probe.log` | `lscpu` 端序、`sys.byteorder`、`__NR_sched_setattr=274` |
| `cli_trace.out` | `bash -x` + `EPOCHREALTIME` 全轨迹（8 s 窗口用量 3.60 s） |
