# 83 · 测试覆盖审计：头文件映射、在册/不在册、断言密度、错误码

> **审计对象**：`D:\workspace\keel` 在 2026-12-17 16:41（CST）推送到远端 `/tmp/keel-audt` 的**快照**。
> 构建/运行机：x86 测试机，GCC 13.3.0，16 vCPU，Linux 7.0.0-42-generic。
> **只读约定**：本文件是本次审计**唯一**写入的文件。产品代码、测试、`CMakeLists.txt`、`scripts/*` 一字未改；所有构建产物与日志只落在远端 `/tmp/keel-audt/`。
> **基线声明**：80/80 全绿。**这个数字在本快照上复现不出来**——当前注册 92 项，实测 88/92，且树的默认 `-Werror` 配置下有一个测试编译不过。详见 §9。

---

## 0. 一页结论

| 问题 | 结论 |
|---|---|
| 44 个公开头里几个**没有直接测试**？ | **5 个**（没有门禁用例直接 `#include` 它）：`status.h`、`net/transport.h`、`net/ros_bridge.h`、`net/quic.h`、`net/rdma.h`。其中 **`net/quic.h` / `net/rdma.h` 的测试目标在默认构建里根本不存在**（`KEEL_WITH_NGTCP2=OFF`、`KEEL_WITH_RDMA=OFF`），等于零覆盖；另 3 个是间接覆盖（传递 include / 黑盒 `--self-test`）。**公开头实际是 63 个，不是 44 个**（§1）。 |
| 多少个错误码**从未被触发**？ | `deployment.h` 实际定义 **53** 个稳定错误码（不是 62）。**3 个从未出现在任何测试的断言里**：`E_TYPE_INVALID`、`E_TYPE_UNDECLARED`、`E_TYPE_UNKNOWN_PORT`；其中 `E_TYPE_UNKNOWN_PORT` 在整个 `tests/` 里**一次都没出现**。9 个 `W_*` 警告码里 `W_TYPE_UNCHECKED` 也从未被断言（§6）。 |
| **不在册**的测试有哪些？ | 真跑不到的只有两个：`tests/quic_loop_test.cc`、`tests/rdma_loop_test.cc`（条件注册，默认 OFF）。另有两条路径**不在 ctest、只在 `scripts/xproc.sh` 里**：`lvis_test --cross` 与 `examples/pipeline_ipc.cc`。其余 7 个 `tests/*.cc` 是夹具/插件，被在册用例使用（§4）。 |
| "**80/80 全绿**"可信吗？ | **不能当作"当前树是绿的 / 公开面被覆盖了"的证据**。它只说明"2026-12-17 10:44 那份只有 80 个用例的快照在 Jetson 上跑完没红"。当前树已经 92 项、Jetson 那轮之后新增的 12 项一项都没上过 ARM；`docs/78` 的 RK3588 一轮**明确没跑 ctest**；本次快照实测 88/92（3 项确定性失败）、`gap_f_test.cc:134` 在 `-Werror` 下编不过、`lvis_inproc` 无条件 `return 0`。见 §9。 |

---

## 1. 先校准口径（任务前提与磁盘上的树不一致）

审计的第一条发现是：**任务书里的三个数字都已经过期**，而且差值不是"统计口径不同"，是树在这半天里长过了。

| 项 | 任务书 / 文档 | 本次实测 | 证据与差异来源 |
|---|---|---|---|
| 公开头文件 | **44**（[docs/77](77-arm-verify.md) §1.2：`include/keel` 下 47 个 `.h` − 3 个排除项） | **63** | 权威口径就是 `scripts/check_headers.sh --list`，远端实测 `wc -l` = **63**。排除规则同 `check_headers.sh:88-95`（`keel/detail/*`、`keel/test/*`、`*_impl.h`）：66 − `detail/seqlock_barrier.h` − `test/leak.h` − `dp/ring_impl.h` = 63。docs/77 的快照是 47 → 44，**这半天里 `include/keel` 下的 `.h` 净增 19 个**（重命名也会计入）。 |
| ctest 用例 | **80**（docs/77 §5.1 `Total Tests: 80`） | **92**（`ctest -N`；`bash scripts/build_linux.sh --list` 输出 `Total Tests: 92`） | 逐项对差：**新增 12、删掉 0**：`monitor_test`、`gap_a_test`、`gap_b_test`、`gap_c_test`、`gap_c_relay_test`、`gap_d_test`、`gap_d_peer_test`、`gap_f_test`、`gap_g_test`、`scheme_test`、`keel_ros_bridge_self`、`keel_someip_self`。这 12 项**从未在 ARM 上跑过**（docs/77 的 ARM 那一轮在它们之前）。 |
| `deployment.h` 错误码 | **62**（[docs/02](02-api.md) §5.4：27 + 14 + 21） | **53**（23 + 12 + 18） | 对 `deployment.h` 的**字符串字面量**做精确统计：`E_SERVICE_*` 12、`E_EXECUTOR_*` 18、其余 23。文档的 27/14/21 三段没有一段对得上（§6）。 |
| 测试/产品行数 | 66,853 / 39,192（1.71×） | 60,715 / 35,514（**1.71×**） | 测试 = `tests/**/*.cc` 57,753 + `tests/*.sh` 2,962（97 个文件）；产品 = `src/**` + `include/**` 的 `.cc/.h`（77 个文件）。**比值一样、绝对值都小约 9%**，像是另一个时间点的快照，不是定义差异。 |

> 结论：本审计一律以**磁盘上的树**为准；任务书里的 44/80/62 三个数在正文中凡出现都会被标注成"旧口径"。

---

## 2. 方法（每条结论都可复算）

1. **用例注册面**：远端 `bash scripts/build_linux.sh --list`（内部 `ctest -N`），得到 92 个用例名、标签与 `fast` 子集（78 项）。
2. **头 → 用例**：对 `tests/**/*.cc` 逐个抽取 `#include "keel/..."`，只保留**公开头**，再按 `CMakeLists.txt` 的 target→test 映射（含 `TEST_NAME`、`SOURCES`、`add_test(... .sh)`）换算成 ctest 名。**只算直接 include**；传递 include 单独标注。
3. **在册/不在册**：`tests/` 下 93 个 `.cc` + 4 个 `.sh`，与 `CMakeLists.txt` 的 target 集合求差；再对 `scripts/xproc.sh` 的 9 个 case 求差。
4. **断言密度**：静态统计 `CHECK*(` / `EXPECT*(` / `FUZZ_FAIL(` 调用点（**排除 `#define` 行**），再与运行期自报的 "N 项 / N checks" 对照。
5. **错误码**：从 `deployment.h` 抽 `"E_XXX"` 字面量，逐码在 `tests/` 里做**两个**统计：整串出现次数、**带引号字面量**出现次数。⚠ 只用 `\bE_X\b` 会漏：`。（U+3002）` 邻接时 .NET 的 `\b` 不成立，而 `E_TYPE_INVALID` 又会**子串命中** `E_SERVICE_TYPE_INVALID`——两个方向都会把结论带偏（§6.2）。
6. **平台/跳过**：读本次运行日志里的 `[skip]` 行 + [docs/77](77-arm-verify.md)（Jetson）与 [docs/78](78-rk3588-verify.md)（RK3588）的原始记录。

复验命令见 §10。

---

## 3. ① 头文件 → ctest 用例 映射（63 个公开头）

列含义：**行** = 头文件行数；**门禁用例数** = 直接 `#include` 该头、且**在 ctest 里注册**的用例个数（去重）；**用例** = 具体名字；**备注** = 单点 / 袋装 / 间接 / 无。

| 头文件 | 行 | 门禁用例数 | 覆盖它的 ctest 用例 | 备注 |
|---|---:|---:|---|---|
| `keel/budget.h` | 302 | 3 | budget_test ring_integrity_test service_spec_test |  |
| `keel/capi.h` | 195 | 2 | capi_param_abi_test capi_test |  |
| `keel/capi_param.h` | 113 | 1 | capi_param_abi_test | 单点 |
| `keel/capi_runtime.h` | 204 | 2 | capi_param_abi_test capi_runtime_test |  |
| `keel/cdr.h` | 889 | 4 | cdr_test gap_b_test plugin_abi_test rtps_test |  |
| `keel/channel.h` | 1454 | 16 | channel_auth_test channel_test cli_test context_test fault_matrix_test lat_1mb leak_test loan_test loan_xproc_test merger_deep_test merger_test monitor_test ports_test ring_integrity_test rtps_test soak_test |  |
| `keel/cli_ops.h` | 104 | 1 | gap_g_test | cli_test 是黑盒（不 include） |
| `keel/clock_health.h` | 280 | 1 | clock_health_test | 单点 |
| `keel/config.h` | 1441 | 2 | config_test fuzz_config |  |
| `keel/config_api.h` | 23 | 1 | gap_b_test | 单点·袋装 |
| `keel/context.h` | 2182 | 7 | channel_auth_test context_call_test context_test gap_a_test gap_b_test ports_test service_type_test |  |
| `keel/deployment.h` | 2800 | 12 | channel_auth_test context_call_test context_test deployment_test deploy_cores_test fuzz_yaml ports_test sched_attr_test sched_deadline_test service_graph_test service_spec_test service_type_test |  |
| `keel/discovery.h` | 556 | 4 | cli_test discovery_test fault_matrix_test gap_a_test |  |
| `keel/dp/ring.h` | 415 | 21 | borrow_bench borrow_shm_test borrow_test budget_test coalesce_test deployment_test fault_matrix_test jit_w5 loan_xproc_test lvis_sweep lvis_inproc monitor_test ring_integrity_test ring_stress ring_test scaling_test service_spec_test shm_ring_test shm_rtt_test wakeup_test yaml_test |  |
| `keel/dso.h` | 32 | 2 | plugin_abi_test plugin_dso_split_test |  |
| `keel/e2e.h` | 510 | 12 | cli_test e2e_auth_test e2e_test fault_matrix_test fuzz_e2e gap_a_test gateway_test jit_w5 lat_1mb recorder_test replay_test ring_integrity_test |  |
| `keel/e2e_auth.h` | 444 | 2 | e2e_auth_test gap_a_test |  |
| `keel/executor.h` | 153 | 5 | channel_test context_test fault_matrix_test jit_w5 phase_test |  |
| `keel/executor_plan.h` | 178 | 4 | deploy_cores_test sched_attr_test sched_deadline_test yaml_test | 无同名测试 |
| `keel/fault.h` | 327 | 2 | fault_matrix_test fault_test |  |
| `keel/gateway.h` | 295 | 1 | gateway_test | 单点 |
| `keel/gateway_cdr.h` | 371 | 2 | gateway_cdr_test rtps_test |  |
| `keel/graph.h` | 1257 | 4 | fault_matrix_test graph_runner_health_test graph_test service_graph_test |  |
| `keel/graph_bin.h` | 136 | 1 | scheme_test | 单点·袋装 |
| `keel/health.h` | 235 | 5 | context_test fault_matrix_test health_test soak_test supervisor_test |  |
| `keel/idl.h` | 412 | 5 | context_test idl_test ports_test rtps_test service_type_test |  |
| `keel/layout_compat.h` | 57 | 1 | gap_b_test | 单点·袋装 |
| `keel/let.h` | 501 | 3 | gap_b_test let_test scheme_test |  |
| `keel/log_ring.h` | 52 | 1 | scheme_test | 单点·袋装 |
| `keel/merger.h` | 395 | 3 | fault_matrix_test merger_deep_test merger_test |  |
| `keel/metrics.h` | 403 | 3 | context_test metrics_test soak_test |  |
| `keel/param.h` | 311 | 4 | context_test gap_a_test leak_test param_test |  |
| `keel/param_2pc.h` | 199 | 1 | gap_b_test | 单点·袋装 |
| `keel/phase.h` | 468 | 1 | phase_test | 单点 |
| `keel/pool.h` | 110 | 1 | scheme_test | 单点·袋装 |
| `keel/ports.h` | 622 | 1 | ports_test | 单点 |
| `keel/profile.h` | 479 | 1 | profile_test | 单点 |
| `keel/qos.h` | 215 | 2 | gap_b_test qos_test |  |
| `keel/recorder.h` | 861 | 4 | cli_test fuzz_recorder recorder_test replay_test |  |
| `keel/rec_rotate.h` | 18 | 1 | scheme_test | 单点·袋装 |
| `keel/rtps.h` | 1175 | 1 | rtps_test | 单点 |
| `keel/runtime.h` | 2066 | 3 | gap_a_test plugin_abi_test plugin_dso_split_test | pipeline_ipc 用但不在册 |
| `keel/scheduler.h` | 736 | 7 | fault_matrix_test gap_a_test jit_w5 scheduler_test sched_attr_test sched_deadline_test soak_test |  |
| `keel/service.h` | 757 | 5 | context_call_test gap_a_test service_spec_test service_test service_type_test |  |
| `keel/status.h` | 15 | 0 | — | 间接：param_2pc.h → gap_b_test |
| `keel/supervisor.h` | 759 | 2 | fault_matrix_test supervisor_test |  |
| `keel/supervisor_actions.h` | 69 | 1 | gap_a_test | 单点·袋装 |
| `keel/supervisor_config.h` | 323 | 3 | gap_a_test supervisor_config_test yaml_degradation_test |  |
| `keel/yaml.h` | 2731 | 7 | deploy_cores_test fuzz_yaml gap_a_test gap_b_test gap_c_test yaml_degradation_test yaml_test |  |
| `keel/net/quic.h` | 8 | 0 | — | 唯一测试 quic_loop_test 未注册（KEEL_WITH_NGTCP2=OFF） |
| `keel/net/rdma.h` | 7 | 0 | — | 唯一测试 rdma_loop_test 未注册（KEEL_WITH_RDMA=OFF） |
| `keel/net/ros_bridge.h` | 77 | 0 | — | keel_ros_bridge_self（黑盒 --self-test） |
| `keel/net/rtps_session.h` | 424 | 2 | gap_d_peer_test gap_d_test |  |
| `keel/net/someip.h` | 145 | 1 | gap_f_test | 单点 |
| `keel/net/transport.h` | 13 | 0 | — | 间接：net/udp.h → gap_c/gap_f |
| `keel/net/udp.h` | 26 | 2 | gap_c_test gap_f_test |  |
| `keel/net/udp_relay.h` | 211 | 1 | gap_c_relay_test | 单点 |
| `keel/net/uds_registry.h` | 110 | 1 | scheme_test | 单点·袋装 |
| `keel/pal/clock.h` | 241 | 3 | clock_test context_test fault_matrix_test |  |
| `keel/pal/notify.h` | 32 | 3 | coalesce_test lvis_inproc wakeup_test |  |
| `keel/pal/process.h` | 14 | 2 | fault_matrix_test gap_a_test |  |
| `keel/pal/rt.h` | 159 | 2 | rt_test sched_deadline_test |  |
| `keel/pal/shm.h` | 42 | 10 | borrow_shm_test coalesce_test fault_matrix_test gap_a_test lat_1mb loan_xproc_test lvis_inproc shm_ring_test shm_rtt_test wakeup_test |  |


**分布**：0 个门禁用例 **5** 个；恰好 1 个 **19** 个；≥2 个 **39** 个。

**"袋装测试"标记说明**：`scheme_test`、`gap_a_test`、`gap_b_test` 三个用例各自 `#include` 了 6–13 个公开头，那些头**没有同名测试**，只在这类"按设计文档章节打包"的用例里被顺带 include。它们有覆盖，但**没有以该头为主语的用例**——出问题时的定位成本高一个数量级。

---

## 4. ② 在册 vs 不在册

### 4.1 `tests/` 的 97 个源文件

`tests/` 下 **93 个 `.cc` + 4 个 `.sh`**。`.sh` 四项全部在册：

| 脚本 | ctest 名 | 注册处 |
|---|---|---|
| `tests/kidl_test.sh` | `kidl` | `CMakeLists.txt:410` |
| `tests/gen_idl_test.sh` | `gen_idl` | `CMakeLists.txt:417` |
| `tests/keel_run_test.sh` | `keel_run` | `CMakeLists.txt:486` |
| `tests/cli_test.sh` | `cli_test` | `CMakeLists.txt:496` |

`.cc` 里有 **9 个不构成独立 ctest 用例**，逐个定案：

| 文件 | 为什么不在册 | 定的什么案 | 证据 |
|---|---|---|---|
| `quic_loop_test.cc` | `if(KEEL_WITH_NGTCP2)` 才 `keel_add_test`，而 `option(KEEL_WITH_NGTCP2 ... OFF)` | **真没跑**（本次 `--list` 里没有） | `CMakeLists.txt:153`、`:352-354` |
| `rdma_loop_test.cc` | 同上，`KEEL_WITH_RDMA` 默认 `OFF`；即便打开还有 `SKIP_RETURN_CODE 77` | **真没跑** | `CMakeLists.txt:175`、`:355-358` |
| `cli_fixture.cc` | 夹具，**刻意不进 CMake**，由 `cli_test.sh` 在测试期现场编译 | 算在 `cli_test` 里 | `CMakeLists.txt:494` |
| `cdr_bench_helper.cc` | 拆出的翻译单元（防内联），是 `cdr_test` 的 `SOURCES` | 算在 `cdr_test` 里 | `CMakeLists.txt:420` |
| `gateway_cdr_bench_helper.cc` | 同上，`gateway_cdr_test` 的 `SOURCES` | 算在 `gateway_cdr_test` 里 | `CMakeLists.txt:436-437` |
| `plugin_probe.cc` | `MODULE` 插件靶子，被 `plugin_abi_test` / `plugin_dso_split_test` dlopen | 算在那两个用例里 | `CMakeLists.txt:701-705`、`:787-790` |
| `plugin_empty.cc` | 同上（合规但什么都不注册的插件） | 算在 `plugin_abi_test` 里 | `CMakeLists.txt:709-714` |
| `keel_run_plugin_bad.cc` | 同一个源编五次，产出五个"坏插件"，给 `keel_run` 的负向用例 | 算在 `keel_run` 里 | `CMakeLists.txt:669-690` |
| `udp_blob_plugin.cc` | 插件靶子，只被 `examples/pipeline_ipc.cc`（`xproc.sh` 用例）用 | **不在 ctest** | `scripts/xproc.sh:179` |

> 换句话说：**"tests/ 下有文件不在 ctest"的名单是 2 个真测试（quic/rdma）+ 6 个夹具/插件 + 1 个只服务 xproc 的插件**。没有任何"曾经在册、后来被摘掉且没恢复"的残留——本次相对 docs/77 是**净增 12、净减 0**。任务书提到的 `jit_w5` / `fuzz_yaml` / `service_graph_test` 三处"摘出后恢复"，本次逐个核过，注册都在：`CMakeLists.txt:320`（`jit_w5 ARGS --gate`）、`:550`（`fuzz_yaml`）、`:381`（`service_graph_test`）。

### 4.2 `scripts/xproc.sh` 的 9 个 case：2 个不在 ctest

`DEFAULT_CASES=(shm_ring shm_rtt borrow_shm loan_xproc lvis_cross discovery service gateway pipeline_ipc)`（`scripts/xproc.sh:73`）。其中：

- `lvis_cross` → `lvis_test --cross`。**ctest 注册的是 `lvis_inproc`（进程内）**，`--cross` 一次都不跑。而 `lvis_inproc` 的实现是 `RunInProcess(1000000); return 0;`（`tests/lvis_test.cc:637-638`）——**它不可能失败**。M-LAT-02 的真正判据（有测量 / skip / fail 三态）只在 xproc 里。
- `pipeline_ipc` → `examples/pipeline_ipc.cc`，**只构建、不 add_test**（`CMakeLists.txt:534-536` 与 `:526-530` 的注释）。

`xproc.sh` 不在 `build_linux.sh` 的链路里，由 `scripts/gate.sh` 单独作为 `xproc` 项调用。所以：**ctest 全绿 ≠ xproc 全绿**。

### 4.3 新增的 12 项（相对 docs/77 的 80 项）

`monitor_test`、`gap_a_test`、`gap_b_test`、`gap_c_test`、`gap_c_relay_test`、`gap_d_test`、`gap_d_peer_test`、`gap_f_test`、`gap_g_test`、`scheme_test`、`keel_ros_bridge_self`、`keel_someip_self`。

这 12 项是 **13 个公开头的唯一门禁**：

| 新增用例 | 它唯一门禁的公开头 |
|---|---|
| `gap_a_test` | `supervisor_actions.h` |
| `gap_b_test` | `config_api.h`、`layout_compat.h`、`param_2pc.h` |
| `gap_c_relay_test` | `net/udp_relay.h` |
| `gap_f_test` | `net/someip.h` |
| `gap_g_test` | `cli_ops.h` |
| `scheme_test` | `graph_bin.h`、`log_ring.h`、`pool.h`、`rec_rotate.h`、`net/uds_registry.h` |
| `keel_ros_bridge_self` | `net/ros_bridge.h`（黑盒 `--self-test`） |

（`monitor_test`、`gap_c_test`、`gap_d_test`、`gap_d_peer_test`、`keel_someip_self` 不是"唯一门禁"：它们覆盖的头还有别的注册用例也在用。）

也就是说：**"80/80"那一轮里，这 13 个头没有任何门禁**；它们全部是 2026-12-17 10:44 之后才被门禁接住的。

---

## 5. ③ 断言密度

### 5.1 总量

- 静态断言点：**8,830** 个 `CHECK*/EXPECT*` 调用 + **13** 个 `FUZZ_FAIL` = **8,843**；测试源码 60,715 行 → **14.6 个断言/百行**。
- 运行期自报（本次实测节选）：`capi_runtime_test` 629 checks、`loan_test` 1042 checks、`capi_test` 411、`config_test` 399、`yaml_test` 386、`fault_matrix_test` 20448 checks / 12 case（docs/77 §6.5）、`cli_test` 319 项、`context_test` 303、`capi_param_abi_test` 284、`profile_test` 281、`yaml_degradation_test` 221、`ports_test` 210、`supervisor_config_test` 199、`deploy_cores_test` 152、`service_type_test` 135、`context_call_test` 132、`sched_attr_test` 130、`sched_deadline_test` 109、`plugin_abi_test` 101。
- **21 个在册用例没有任何 `CHECK` 宏**：`shm_ring`、`shm_rtt`、`wakeup`、`borrow_shm`、`coalesce`、`borrow_bench`、`scaling`、`lvis_inproc`、`lvis_sweep`、`lat_1mb`、`ring_stress`、`jit_w5`、`gap_d_peer`、`pipeline`、`robot_app`、`soak`、`fuzz_e2e`、`fuzz_config`、`fuzz_recorder`、`fuzz_yaml`、`leak_test`。这 21 个里 **20 个有判据**（退出码 / `FUZZ_FAIL` / 自报 RESULT），只有 **`lvis_inproc` 无条件返回 0**。

### 5.2 逐用例表

列：**源行** = 该用例的源文件总行（含 `SOURCES` 里的 helper）；**断言点** = 静态调用点；**密度** = 断言点/百行；**显式用例函数** = `Test*/Case*` 形式的函数个数（**0 表示整份测试只有一个 `main`，属于单点覆盖**）；**公开头** = 该用例直接 include 的公开头个数；**运行期** = 自报的 checks/项数（`—` 表示该用例不自报数量）。

| 用例 | 源行 | 断言点 | 密度 | 用例函数 | 公开头 | 运行期 |
|---|---:|---:|---:|---:|---:|---:|
| `ring_test` | 357 | 52 | 14.6 | 0 | 1 | 12 |
| `shm_ring_test` | 304 | 0 | 0.0 | 0 | 2 | — |
| `shm_rtt_test` | 354 | 0 | 0.0 | 0 | 2 | — |
| `wakeup_test` | 251 | 0 | 0.0 | 0 | 3 | — |
| `borrow_test` | 160 | 22 | 13.8 | 0 | 1 | 3 |
| `borrow_shm_test` | 360 | 0 | 0.0 | 0 | 2 | — |
| `loan_test` | 395 | 52 | 13.2 | 9 | 1 | 1042 |
| `ring_integrity_test` | 770 | 119 | 15.5 | 0 | 4 | 13 |
| `loan_xproc_test` | 1310 | 86 | 6.6 | 0 | 3 | 62 |
| `coalesce_test` | 420 | 0 | 0.0 | 0 | 3 | — |
| `borrow_bench` | 125 | 0 | 0.0 | 0 | 1 | — |
| `scaling_test` | 199 | 0 | 0.0 | 0 | 1 | — |
| `lvis_inproc` | 601 | 0 | 0.0 | 0 | 3 | — |
| `phase_test` | 782 | 81 | 10.4 | 7 | 2 | — |
| `lvis_sweep` | 1601 | 0 | 0.0 | 0 | 1 | — |
| `lat_1mb` | 2088 | 0 | 0.0 | 0 | 3 | — |
| `ring_stress` | 704 | 0 | 0.0 | 0 | 1 | — |
| `jit_w5` | 1874 | 0 | 0.0 | 0 | 4 | — |
| `deployment_test` | 480 | 33 | 6.9 | 16 | 2 | — |
| `context_test` | 1502 | 272 | 18.1 | 16 | 9 | 303 |
| `context_call_test` | 831 | 132 | 15.9 | 10 | 3 | 132 |
| `ports_test` | 697 | 174 | 25.0 | 6 | 5 | 210 |
| `channel_test` | 762 | 225 | 29.5 | 9 | 2 | — |
| `monitor_test` | 151 | 19 | 12.6 | 2 | 2 | — |
| `e2e_test` | 853 | 153 | 17.9 | 0 | 1 | 24 |
| `e2e_auth_test` | 899 | 145 | 16.1 | 0 | 2 | 12 |
| `channel_auth_test` | 1019 | 223 | 21.9 | 0 | 3 | — |
| `gap_a_test` | 533 | 72 | 13.5 | 12 | 13 | — |
| `gap_b_test` | 362 | 73 | 20.2 | 9 | 8 | — |
| `gap_c_test` | 106 | 21 | 19.8 | 2 | 2 | — |
| `gap_c_relay_test` | 147 | 11 | 7.5 | 0 | 1 | — |
| `gap_d_test` | 139 | 34 | 24.5 | 5 | 1 | — |
| `gap_d_peer_test` | 114 | 0 | 0.0 | 0 | 1 | — |
| `gap_f_test` | 176 | 45 | 25.6 | 2 | 2 | — |
| `gap_g_test` | 83 | 8 | 9.6 | 2 | 1 | — |
| `scheme_test` | 149 | 35 | 23.5 | 6 | 6 | — |
| `scheduler_test` | 572 | 72 | 12.6 | 8 | 1 | — |
| `sched_attr_test` | 748 | 115 | 15.4 | 7 | 3 | 130 |
| `sched_deadline_test` | 686 | 125 | 18.2 | 6 | 4 | 109 |
| `graph_test` | 1204 | 147 | 12.2 | 11 | 1 | — |
| `service_graph_test` | 616 | 60 | 9.7 | 6 | 2 | — |
| `graph_runner_health_test` | 554 | 114 | 20.6 | 6 | 1 | — |
| `config_test` | 1014 | 142 | 14.0 | 15 | 1 | 399 |
| `yaml_test` | 1550 | 205 | 13.2 | 24 | 3 | 386 |
| `yaml_degradation_test` | 963 | 182 | 18.9 | 6 | 2 | 221 |
| `profile_test` | 1021 | 165 | 16.2 | 10 | 1 | 281 |
| `metrics_test` | 662 | 100 | 15.1 | 0 | 1 | 11 |
| `param_test` | 533 | 113 | 21.2 | 6 | 1 | — |
| `idl_test` | 609 | 125 | 20.5 | 0 | 1 | — |
| `kidl` | 684（脚本） | — | — | 10 步 | — | — |
| `gen_idl` | 335（脚本） | — | — | 8 步 | — | — |
| `cdr_test` | 1379 | 276 | 20.0 | 10 | 1 | — |
| `health_test` | 530 | 172 | 32.5 | 0 | 1 | — |
| `supervisor_test` | 966 | 265 | 27.4 | 0 | 2 | — |
| `supervisor_config_test` | 581 | 165 | 28.4 | 7 | 1 | 199 |
| `recorder_test` | 950 | 206 | 21.7 | 0 | 2 | 11 |
| `replay_test` | 902 | 107 | 11.9 | 0 | 2 | 7 |
| `gateway_test` | 807 | 123 | 15.2 | 0 | 2 | — |
| `gateway_cdr_test` | 1124 | 255 | 22.7 | 1 | 1 | — |
| `rtps_test` | 1802 | 425 | 23.6 | 23 | 5 | — |
| `clock_test` | 487 | 68 | 14.0 | 0 | 1 | — |
| `clock_health_test` | 576 | 93 | 16.1 | 0 | 1 | — |
| `let_test` | 1013 | 89 | 8.8 | 8 | 1 | — |
| `discovery_test` | 650 | 113 | 17.4 | 0 | 1 | — |
| `qos_test` | 372 | 58 | 15.6 | 11 | 1 | — |
| `budget_test` | 424 | 49 | 11.6 | 11 | 2 | — |
| `service_test` | 766 | 110 | 14.4 | 10 | 1 | — |
| `service_spec_test` | 728 | 76 | 10.4 | 13 | 4 | — |
| `service_type_test` | 959 | 135 | 14.1 | 16 | 4 | 135 |
| `merger_test` | 819 | 235 | 28.7 | 8 | 2 | — |
| `merger_deep_test` | 1220 | 226 | 18.5 | 9 | 2 | — |
| `fault_test` | 798 | 157 | 19.7 | 0 | 1 | — |
| `fault_matrix_test` | 3313 | 326 | 9.8 | 0 | 14 | 20448 |
| `rt_test` | 456 | 41 | 9.0 | 0 | 1 | — |
| `deploy_cores_test` | 856 | 142 | 16.6 | 12 | 3 | 152 |
| `keel_run` | 580（脚本） | — | — | — | — | — |
| `cli_test` | 1363（脚本）+352（夹具） | — | — | — | 4 | 319 |
| `plugin_abi_test` | 479 | 61 | 12.7 | 5 | 3 | 101 |
| `plugin_dso_split_test` | 76 | 5 | 6.6 | 0 | 2 | 6 |
| `capi_test` | 1210 | 366 | 30.2 | 15 | 1 | 411 |
| `capi_runtime_test` | 1722 | 513 | 29.8 | 23 | 1 | 629 |
| `capi_param_abi_test` | 934 | 221 | 23.7 | 12 | 3 | 284 |
| `pipeline` | 366 | 0 | 0.0 | 0 | 2 | — |
| `robot_app` | 1058 | 0 | 0.0 | 0 | 8 | — |
| `soak_test` | 1183 | 0 | 0.0 | 0 | 4 | — |
| `leak_test` | 562 | 0 | 0.0 | 0 | 2 | — |
| `fuzz_e2e` | 525 | 0 | 0.0 | 0 | 1 | 8 |
| `fuzz_config` | 597 | 0 | 0.0 | 0 | 1 | 1 |
| `fuzz_recorder` | 615 | 0 | 0.0 | 0 | 1 | 4 |
| `fuzz_yaml` | 1004 | 0 | 0.0 | 0 | 2 | 0 |
| `keel_ros_bridge_self` | —（二进制 self-test） | — | — | — | 1（`net/ros_bridge.h`） | — |
| `keel_someip_self` | —（二进制 self-test） | — | — | — | — | — |


### 5.3 两类异常

**(a) 用例多但断言少（形式化风险）**

| 用例 | 显式用例 | 断言点 | 源行 | 判读 |
|---|---|---|---|---|
| `gap_g_test` | 2 | 8 | 83 | 83 行、2 个用例函数、**8 个断言**；验的是"退出码 + 一行 echo + REC 文件可写"，判据薄。 |
| `monitor_test` | 2 | 19 | 151 | 断言集中在"名额外的读者不掉数据"，字段打印几乎无断言。 |
| `borrow_test` | 0（单一 main） | 22 | 160 | 3 个运行期 case（`borrow_test` 自报 `3/3 passed`），密度 13.8 尚可。 |
| `gap_c_relay_test` | 0 | 11 | 147 | 跨进程 UDP 转发 64 B / 4 KB，只有 11 个断言。 |
| `deployment_test` | 16 | 33 | 480 | **16 个用例只有 33 个断言**（2.1 个/用例），密度 6.9/百行——全表最低的一档。它验的正是 `deploy::Validate` 的错误码与规则，却平均每个用例只断言两次。 |
| `loan_xproc_test` | 0 | 86 | 1310 | 密度 6.6/百行，且本次就红在这一份（§9）。 |

**(b) 断言多但只有一个用例（单点覆盖）**

| 用例 | 断言点 | 源行 | 显式用例 | 判读 |
|---|---|---|---|---|
| `gateway_cdr_test` | 255 | 1124 | **1** | 一个 `TestThroughput` 里堆了 255 个断言，功能正确性只靠这一条路径。 |
| `leak_test` | 0 | 562 | 0 | **没有任何 `CHECK` 宏**：判据是 `Row` 的 `checks_ok`/`ratio_ok` 汇总 + `RESULT:` 行的退出码。 |
| `fault_matrix_test` | 326 | 3313 | 0 | 表驱动，12 个 case 全靠 `main` 里的表——用例函数计 0 是**形态**问题，不是覆盖问题（docs/77 §6.5 有 20448 checks）。 |
| `rtps_test` | 425 | 1802 | 23 | 反面：密度高、用例多，属健康样本（23.6/百行）。 |

> 结论：**"测试代码 1.71× 于产品代码"这个比值主要来自 7 份 1500–3300 行的巨型测试**（`fault_matrix` 3313、`lat_1mb` 2088、`jit_w5` 1874、`rtps_test` 1802、`capi_runtime_test` 1722、`lvis_sweep` 1601、`yaml_test` 1550）。行数不是覆盖：其中 `lat_1mb`/`jit_w5`/`lvis_sweep` 三份共 5,563 行**一个 `CHECK` 都没有**，全部判据在退出码里。

---

## 6. ④ 错误码：53 个里 3 个从未被触发

### 6.1 先纠正"62"

`deployment.h` 里**有字符串字面量**的错误码共 **53** 个：

| 家族 | 实测 | docs/02 §5.4 声称 |
|---|---:|---:|
| `E_SERVICE_*` | **12** | 14 |
| `E_EXECUTOR_*` | **18** | 21 |
| 其余（通道/图/线格式/认证） | **23** | 27 |
| **合计** | **53** | **62** |

文件头注释（`deployment.h:9-42`）自己只列了 23 个错误码 + 4 个警告，与"其余 23"一致。docs/02 的 27/14/21 三段没有一段对得上，且 `E_CHANNEL_*`（[docs/23](23-api-reference.md) 里提到的家族）**在代码里一个都不存在**。**建议**：把 docs/02 §5.4 的"62"改成"53（12 + 18 + 23）"，否则按 62 做的"逐个覆盖"检查永远差 9 个不存在的码。

### 6.2 方法上的两个坑（必须先排掉）

1. **`\b` 在 CJK 旁失效**：用 `\bE_TYPE_UNDECLARED\b` 统计得到 **0**，但 `E_TYPE_UNDECLARED。` 在 `tests/context_test.cc:1430` 的注释里确实存在——`。` 让 .NET 的词边界判断不成立。**改用整串子串匹配**。
2. **子串假阳性**：`E_TYPE_INVALID` 作为**子串**出现在 `E_SERVICE_TYPE_INVALID` 里（5 次），`E_TYPE_UNDECLARED` 同理（`E_SERVICE_TYPE_UNDECLARED`，5 次）。**必须只统计带引号的字面量** `"E_XXX"`。

### 6.3 结果

- **53 个码里，50 个在 `tests/` 里至少有一处 `"E_XXX"` 字面量**（通常是 `CountCode(...)` / `Contains(error, ...)` / `ExpectBuildRejects(...)` / `EXPECT_DIAGNOSTICS(...)` 的期望值）。
- **3 个从未被断言**：

| 码 | 触发条件（`deployment.h`） | tests/ 里的字面量 | tests/ 里的整串出现 | 判读 |
|---|---|---:|---:|---|
| `E_TYPE_INVALID` | `ChannelSpec::type` 只填了一部分（哈希/size/名字必须同时给） | **0** | 5（全是 `E_SERVICE_TYPE_INVALID` 的子串） | 分支只在 `deployment.h:1906`、`:1950`，**无测试构造"半填 TypeId"的通道** |
| `E_TYPE_UNDECLARED` | 组件声明了期望类型、通道没声明类型 | **0** | 5（4 次子串 + 1 次 `context_test.cc:1430` 的**注释**） | `context_test.cc:1430` 的注释明说"不能调 `ExpectAllPorts`……是 `E_TYPE_UNDECLARED`"——**知道有这个分支，但没有断言** |
| `E_TYPE_UNKNOWN_PORT` | `input_types`/`output_types` 引用了不在 `inputs`/`outputs` 里的通道 | **0** | **0** | 整个仓库的 `tests/` 里**一次都没出现**，连注释都没有 |

- 另有 **12 个码只有 1 处字面量**（单点断言，改一处文案/分支就可能全丢）：`E_EXECUTOR_NICE`、`E_EXECUTOR_DUPLICATE`、`E_EXECUTOR_TYPE`、`E_EXECUTOR_POLICY`、`E_EXECUTOR_CORE_DUPLICATE`、`E_EXECUTOR_UNKNOWN_COMPONENT`、`E_EXECUTOR_DEADLINE_CONFLICT`、`E_INVALID_PAYLOAD`、`E_INVALID_HISTORY`、`E_INTEGRITY_MODE_INVALID`、`E_DUPLICATE_CHANNEL`、`E_SERVICE_TOO_MANY_CLIENTS`。
- **警告码**（`W_*`，9 个）：`W_TYPE_UNCHECKED` **从未被断言**（0 次）；其余 8 个都有 2–6 处字面量。

---

## 7. ⑤ 平台覆盖与"永远 skip"

### 7.1 本次 x86 运行实际发生的 `[skip]`（7 条）

| 用例 | 条数 | 原因（原文节选） |
|---|---:|---|
| `sched_attr_test` | 3 | `[skip] 非特权（uid=1000）：创建期实时属性被内核拒绝（EPERM），已按设计降级为 SCHED_OTHER` / `…无法端到端验证「第一拍已在 SCHED_RR 上」` / `…把 nice 调小需要 CAP_SYS_NICE（EACCES）` |
| `sched_deadline_test` | 2 | `[skip] 当前进程没有 CAP_SYS_NICE：DL 的 EPERM 是设计内的降级路径` / `[skip] 非 root：DL 的 EPERM 走了降级路径（Start 成功、线程跑满、回读 0）` |
| `rt_test` | 1 | `[skip] 未观察到显著差异：baseline=1.071 ms enabled=1.071 ms` |
| `deploy_cores_test` | 1 | `[skip] 当前进程非 root：fifo 的 EPERM 降级是设计行为` |

### 7.2 "在所有机器上都 skip"的判定

| 用例/分支 | 判定 | 依据 |
|---|---|---|
| `quic_loop_test`、`rdma_loop_test` | **在所有机器上都不存在**（不是 skip，是没编译）。连带 `include/keel/net/quic.h`、`net/rdma.h`，以及 **925 行产品代码**（`src/net/quic_transport.cc` 677 行 + `src/net/rdma_transport.cc` 248 行）在任何默认构建里都不参与编译/测试。 | `CMakeLists.txt:153/175`；`src/net/*_transport.cc` 只在 `target_sources` 的条件分支里（`:170`、`:184`） |
| `sched_deadline_test` 的 2 条 | **在已核实的每台机器上都 skip**：x86 非 root（本次，109 项 / 2 skip）、Jetson（[docs/77](77-arm-verify.md) §6.4，3 遍都是 109 项 / 2 skip）。RK3588 无法判定——[docs/78](78-rk3588-verify.md) 自己写着"本轮整树构建与 ctest 一项都没跑"。"有 CAP_SYS_NICE → DL 真的生效"这条路径**没有任何一次实机验证**。 | docs/77 §6.4；本次日志 |
| `scaling_test` 的 16 读者档 | **在 ≤16 vCPU 的机器上永远跳过，而唯一的失败判据只挂在 16 读者档上**：`if (hw > 0 && n + 2 > hw) { [skip] }`，而 `if (r.readers == 16 && ratio > 1.2) pass = false;`。16 vCPU 上 16+2>16 → 跳过 → **这条用例不可能失败**（只会 PASS）。 | `tests/scaling_test.cc:171-175`、`:207-208`；本机 `16 vCPU`（lat_1mb 自报） |
| `gap_d_peer_test` | 需要外部 DDS 对端（`ddsperf`/`fastdds`），找不到就 `return 77`（`SKIP_RETURN_CODE 77`）。**只有 x86 上装了 `/usr/bin/ddsperf`，所以只有 x86 真跑过**；其余机器等于 skip。 | `tests/gap_d_peer_test.cc:23-39`；`CMakeLists.txt:362`；远端 `ls -l /usr/bin/ddsperf` 命中 |
| `lvis_inproc` | **不是 skip，是"不可能失败"**：`RunInProcess(1000000); return 0;`。它的 `PASS/FAIL` 只打印。 | `tests/lvis_test.cc:637-638` |
| `jit_w5`（`--gate`） | 环境不足（核数 <8、load1 > 核数、cgroup 限额）时 `[skip]` + exit 0；本次通过。 | `tests/jit_w5.cc:49`、`:1760` |
| `lat_1mb` / `lvis_sweep` | 环境 N/A 时 `[skip]` + exit 0（严格判定要 `--gate`，ctest 不传）。 | `CMakeLists.txt:303-310`、`docs/74` §3 |

---

## 8. 四类缺口清单（按"该先补哪个"排序）

**缺口 1（最硬）：两个头 + 925 行产品代码完全不在任何门禁里。**
`net/quic.h`、`net/rdma.h` 的唯一测试目标因两个 `option(... OFF)` 从不生成；对应实现 `src/net/quic_transport.cc`（677 行）、`src/net/rdma_transport.cc`（248 行）也不参与编译。**修法**：至少在 CI 里加一条 `-DKEEL_WITH_NGTCP2=ON -DKEEL_WITH_RDMA=ON` 的"能编过"的构建档（哪怕测试靠 `SKIP_RETURN_CODE 77` 跳过），否则这两块是"删掉也没人知道"的状态。

**缺口 2：3 个错误码 + 1 个警告码从未被断言，其中 `E_TYPE_UNKNOWN_PORT` 连注释都没有。**
`E_TYPE_INVALID`、`E_TYPE_UNDECLARED`、`E_TYPE_UNKNOWN_PORT`、`W_TYPE_UNCHECKED`。前两个还暴露了 `deployment_test` 的密度问题（16 个用例 / 33 个断言），**加 3 个用例即可闭环**。

**缺口 3：注册了但不能失败的用例，以及"真正的判据在 ctest 之外"。**
`lvis_inproc`（无条件 0）、`scaling_test`（唯一 FAIL 判据挂在必跳过的档上）、`sched_deadline_test`（DL 生效路径永 skip）。同时 `lvis_test --cross`、`pipeline_ipc` 只在 `xproc.sh` 里——**ctest 绿不代表 M-LAT-02 绿**。

**缺口 4：19 个头只有一个门禁用例，其中 9 个是"袋装测试"顺带 include 的。**
`config_api`、`layout_compat`、`param_2pc`、`supervisor_actions`、`graph_bin`、`log_ring`、`pool`、`rec_rotate`、`uds_registry` 没有以自己为主语的用例；`gateway`、`rtps`、`ports`、`phase`、`profile`、`cli_ops` 是单点但至少是专测。单点不是错，**但任何一个断言的语义变化都会让整块覆盖归零**，且定位成本高。

**缺口 5（口径）：文档的三处数字需要先改，否则审计无法收敛。**
44→63、80→92、62→53。见 §1。

---

## 9. "80/80 全绿"这个信号的可信度

### 9.1 这个数字**曾经**是什么

[docs/77](77-arm-verify.md) §5.1 记录得很清楚，它是一次**真实执行**：`ctest -N` = 80、串行跑、`100% tests passed, 0 tests failed out of 80`、276.48 s、`CTEST_EXIT=0`、0 超时 0 Not Run，且有逐项耗时表。**作为"2026-12-17 10:44 那份快照在 Jetson 上"的证据，它是合格的。**

### 9.2 它**不能**推出什么

**(a) 它不代表当前树。** 当前注册 **92** 项（§1）。docs/77 之后新增的 12 项（8 个 `gap_*` + `scheme_test` + `monitor_test` + 2 个 self-test）**一项都没上过 ARM**，而其中 7 项恰好是 **13 个公开头的唯一门禁**（§4.3）。

**(b) RK3588 那一轮根本没跑。** [docs/78](78-rk3588-verify.md) 开头就写"本轮**整树构建与 ctest 一项都没跑**，也没有任何 load / 温度 / `/dev/shm` 读数"，表格里"80 项 ctest | **本轮没跑，真实结果未知**"。所以"RK3588 也 80/80"这个印象**没有证据**。

**(c) 本次在 x86 上按默认配置复跑，结果不是全绿。** 92 项 → **88 passed / 4 failed**，总墙钟 277.89 s：

| # | 用例 | 结果 | 关键证据 | 重跑 |
|---:|---|---|---|---|
| 9 | `loan_xproc_test` | **Failed** | `[3] SIGKILL` 分支：`FAIL loan_xproc_test.cc:1085  mark == ((latest << 1) \| 1)  (slot mark=0x0, expected 0x3)` | 仍红 |
| 14 | `phase_test` | **Failed** | `FAIL phase_test.cc:386  auto_dist.p99 <= 500.0 (2001 vs 500)`；当时 `loadavg 27.50`、`psi_cpu=63.85` | **重跑转绿**（负载相关） |
| 16 | `lat_1mb` | **Failed** | `[config] loan-queue-spin … reader never became ready` → `[FAIL] 起不来` | 仍红 |
| 44 | `yaml_test` | **Failed** | `检查 386 项，失败 2 项`：期望错误里含"设计稿"、列号 1，实际是 `"transport" 期望 shm\|udp 或映射`、列号 12（`yaml_test.cc:1000-1001`） | 仍红 |

> 归因：`phase_test` 是负载敏感的（重跑即绿，当时的 `loadavg 27.50` 是并行任务造成的）；`loan_xproc_test`、`lat_1mb`、`yaml_test` **重跑仍红**，属于快照上的确定性问题——其中 `yaml_test` 明显是"测试期望与解析器现状漂移"（2/386），`loan_xproc_test` 是 SIGKILL 后槽位标记的语义。

**(d) 默认配置下有一个用例编不过。** 未加任何改动地 `bash scripts/build_linux.sh -j 16` 在 `gap_f_test` 上失败：

```
tests/gap_f_test.cc:134:26: error: ignoring return value of 'ssize_t write(int, const void*, size_t)'
declared with attribute 'warn_unused_result' [-Werror=unused-result]
```

门禁开后 `-Werror`（`keel_apply_build_flags`），所以**这份快照连"构建"这一关都过不去**。为继续做覆盖审计，本次唯一的偏离是加 `-DCMAKE_CXX_FLAGS=-Wno-error=unused-result` 重新配置——**只影响这一个编译告警，不影响任何运行期判据**。

**(e) 即使全绿，也有 5 个公开头没有直接门禁（其中 2 个连测试目标都不存在）、1 个注册用例不能失败、1 个错误码零出现。**
"绿"是"已注册的用例都退出 0"，不是"公开面都被覆盖"。本次审计找到的缺口里，**没有一条会表现为红色**：
- `quic/rdma` 的测试目标不存在 → 不注册、不红；
- `lvis_inproc` 无条件 0 → 不红；
- `scaling_test` 的 FAIL 判据在必跳过的档上 → 不红；
- `sched_deadline_test` 的 DL 生效路径永远 skip → 不红（skip 不算失败）；
- `E_TYPE_UNKNOWN_PORT` 没有任何测试 → 不红。

### 9.3 一句话

> **"80/80 全绿"是"80 个当时注册的用例在 Jetson 上串行跑完、退出码全 0"的忠实记录；它不是"当前树是绿的"，更不是"公开头都被测到了"。**
> 可信度评估：**作为历史快照记录 = 高（有逐项耗时与 `ctest -N` 对照）；作为当前树的健康信号 = 低**（用例数已从 80 变 92、树在默认 `-Werror` 下编不过、实测 88/92、且多处"结构性绿"与覆盖无关）。

---

## 10. 复验命令（只读，全部落在 `/tmp`）

```powershell
# 1) 推一份快照（不要复用别人的目录）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audt -Push -Fresh

# 2) 注册面（configure + ctest -N，不构建）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audt -InRepo `
  -Command "bash scripts/build_linux.sh --list | tail -30"

# 3) 公开头清单（与本文 §3 的 63 个对齐）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audt -InRepo `
  -Command "bash scripts/check_headers.sh --list | wc -l"

# 4) 全量构建 + ctest（当前树需要先绕过 gap_f_test 的 -Werror=unused-result，见 §9.2(d)）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audt -InRepo `
  -Command "bash scripts/build_linux.sh -j 16 -- -DCMAKE_CXX_FLAGS=-Wno-error=unused-result"

# 5) 错误码覆盖（两个方向都要查：整串 + 带引号字面量）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audt -InRepo `
  -Command "grep -rho '\"E_[A-Z_]*\"' tests/ | sort -u | wc -l"

# 6) 不在册核对
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-audt -InRepo `
  -Command "ctest --test-dir build/linux -N | tail -3; ls tests/*.cc | wc -l"
```

---

## 附录 A · 本次 92 项的运行面

- **标签分布**：`fast` 78 项、`slow` 12、`bench` 5、`fuzz` 4、`soak` 1、`stress` 1、`fault` 1。
- **耗时**：总 277.89 s（与 docs/77 的 276.48 s 巧合地接近，但那次是 80 项串行，这次是 92 项串行）。
- **失败**：4 项（§9.2(c)）。**重跑后**：3 项仍红（`loan_xproc_test`、`lat_1mb`、`yaml_test`），1 项转绿（`phase_test`）。
- **`[skip]`**：7 条（§7.1）。
- **`ctest` 认的"跳过"**：0 项（本次没有任何测试返回 `SKIP_RETURN_CODE`——`gap_d_peer_test` 因为 x86 上装了 `ddsperf` 而真跑了）。

---

## 附录 B · 与 docs/75（孤儿目标审计）的衔接

[docs/75](75-audit-orphans.md) 解决的是"**二进制产出了但没有任何 ctest 执行它**"；本文解决的是它的反面与侧面：

1. **有测试源、但没有注册**（`quic_loop_test.cc`、`rdma_loop_test.cc`）——docs/75 的孤儿扫描看不到，因为这两个目标压根没被编译；
2. **有注册、但不可能失败**（`lvis_inproc`）——孤儿扫描也看不到，它有 ctest 名；
3. **有注册、但唯一判据在别的 harness 里**（`--cross`、`pipeline_ipc`）——需要 `xproc.sh` 才能覆盖。

这三类都不会让 `ctest` 变红，也不会让 `gate.sh` 的 `exe` 项报警——**它们是"绿"的盲区，不是"孤儿"**。
