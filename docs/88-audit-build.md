# 88 · 构建系统与脚本审计

> 审计对象：`CMakeLists.txt`、`scripts/`（13 个脚本）、`.github/workflows/ci.yml`、
> `docs/44-gate.md`、`docs/` 与 `build/` 的交叉引用。
> 快照：2026-12-17 16:39 CST 推送的整棵树（`/tmp/keel-audb`，`-Push -Fresh`）。
> 宿主：`breton-platform`，x86_64 / 16 核 / GCC 13.3.0 / CMake 3.28.3 / Ubuntu 24.04。
> 审计期间宿主 load 9–24（同机有其它 agent 在跑 gate/ctest），下文所有"墙钟失败"都按
> 这个前提读。
> 铁律：**只读**。仓库里只新增了本文件；所有破坏性实验都在 `/tmp/keel-audb` 的副本里做，
> 做完已恢复（`CMakeLists.txt`、`bench/baseline-x86_64.json` 逐字节回滚）。
>
> 与 [83](83-audit-tests.md)、[84](84-audit-numbers.md)、[81](81-audit-conflicts.md) 的分工：
> 那三份分别审"测试覆盖 / 数字一致性 / 文档冲突"，本文只审**构建系统、选项、脚本、门禁、
> 构建污染**；数字漂移只在门禁语境下重述，不重复它们的表。

---

## 0. 结论摘要

1. **只建 target、不进 ctest**：`CMakeLists.txt` 里 `keel_add_test()` 之外的
   `add_executable` 共 **10 个**，其中 **8 个没有自己的 `add_test`**；真正**没有任何
   自动化执行**的是 **3 个**：`keel_bench`（故意，`bench/README.md` 手动跑）、
   `keel-monitor`、`keel_front`（**漏了**，gate 的 `exe` 项每次运行都会把它们打成
   `ORPHAN` WARN）。另有 `keel-rec` 是条件目标（没 mcap 就不建）。
2. **注册面与守卫**：CMake 自己报"已注册 **90** 个 ctest"，`ctest -N` 实际是 **92**。
   差的 2 个是 `keel_ros_bridge_self` / `keel_someip_self`，`add_test` 写在
   `if(KEEL_BUILD_TESTS)` **外面**，且**没有 label**（既不是 `fast` 也不是 `slow`）。
   把 `KEEL_BUILD_TESTS` 关掉，这两条会被**静默丢弃**（不报错、不生成
   `CTestTestfile.cmake`），而 `keel-ros-bridge` / `keel-someip` 目标照建。
3. **从没被开过的选项**（`scripts/` + CI 范围内）：`KEEL_WITH_NGTCP2`、`KEEL_WITH_RDMA`
   从未 ON；`KEEL_WERROR=OFF`、`KEEL_BUILD_TESTS=OFF` 整个仓库没有任何脚本用过；
   `KEEL_BUILD_BENCH=OFF` 只在 `armverify/`；`KEEL_SANITIZE=thread` 只在手工
   `scripts/sanitize.sh` 与 `armverify/`。本机实测 `-DKEEL_WITH_RDMA=ON` **能配置、能
   构建**（`rdma_loop_test` 链接通过），但门禁永远不编它。
4. **孤儿脚本**：**0 个**"没人调用且不在文档里"。**6 个**"没有任何自动化调用者"
   （`analyze.sh` / `check_posix.sh` / `leakcheck.sh` / `sanitize.sh` / `test.sh` /
   `check-style.sh`）；`gate.sh` 只调 `check_headers.sh` 与 `xproc.sh` 两个，
   `gate_all.sh` 只调 `remote.{sh,ps1}`。`scripts/remote.sh` 与 `remote.ps1` 的开关
   表面一致（`-Target/-Command/-Push/-Fresh/-Dir/-InRepo`），但**默认目录、认证方式、
   tar 包名**三处不一致，其中 `remote.sh` 的固定 tar 名是 `remote.ps1` 注释里明确
   修过的并发竞态——修在 ps1，没修在 sh。
5. **9 项门禁里没有"能失败"证明的**：`format`（三台测试机都没装 clang-format，恒
   `SKIP`；连"缺 `.clang-format` → FAIL"这条分支都排在工具探测之后，永远到不了）和
   `shm`（**默认只能 WARN**，只有 `KEEL_GATE_STRICT_SHM=1` 才 FAIL；CI 与
   `gate_all.sh` 都不设这个变量）。其余 7 项都有可复现的 FAIL 证据（`headers` 由
   gatehdr 独立验过，见 §4.1；本次实测 `PASS 63` 只证明它现在是绿的）。另外 `asan`
   的"报告计数"分支、`bench` 的"最终 FAIL"分支本次用注入证明了（不是靠读代码）。
6. **最脆的地方**：`-Werror` × 发行版默认 `_FORTIFY_SOURCE=3`（`gap_f_test.cc:134`
   的 `(void)::write` 在 Ubuntu 24.04 / GCC 13.3 上直接红，和 `ubuntu-latest` 同一套
   工具链）；注册面（92 vs 文档 80）与守卫外的 `add_test`；两套可选传输从不编译；
   `exe` 项因 2 个孤儿目标**永远 WARN、永远不会 PASS**。

---

## 1. ① target 与测试的对账

### 1.1 口径

`CMakeLists.txt` 里只有两种注册方式：

* `keel_add_test(<name> ...)`（函数，`CMakeLists.txt:215`）：`add_executable` +
  `add_test` + `LABELS fast`（默认），**只有这一个函数里的 target 保证进 ctest**；
* 裸 `add_test(NAME ...)`：`kidl`(:410)、`gen_idl`(:417)、`keel_run`(:486)、
  `cli_test`(:496) 在 `if(KEEL_BUILD_TESTS)` 内；`keel_ros_bridge_self` /
  `keel_someip_self`(:596–597) 在**守卫外**。

`keel_add_test` 的调用面：顶层 86 条 + 条件块 2 条（`quic_loop_test` :353、
`rdma_loop_test` :356，默认 OFF 时不注册）。

```
86（守卫内 keel_add_test）+ 4（守卫内裸 add_test）+ 2（守卫外裸 add_test）= 92 = ctest -N
CMake 自己打印的"已注册 90"= 前两项之和，不含守卫外的 2 条。
```

### 1.2 `keel_add_test` 之外的 10 个 `add_executable`

| # | target（行） | 有自己的 `add_test`？ | 实际由谁执行 | 判定 |
|---|---|---|---|---|
| 1 | `pipeline_ipc` (:534) | 否 | `scripts/xproc.sh` 的 `pipeline_ipc` 用例（gate 每次跑） | **故意**，注释写明了理由（跨进程示例不进默认 ctest） |
| 2 | `keel-cli` (:566) | 否 | ctest `cli_test` → `tests/cli_test.sh` 真跑 6 条子命令 | 间接覆盖，**可以** |
| 3 | `keel-monitor` (:571) | 否 | **没有人执行**（`monitor_test` 测的是 `tools/monitor_format.h`，不是这个二进制） | **漏了**（`exe` 项报 ORPHAN） |
| 4 | `keel-ros-bridge` (:584) | 是，但守卫外 (:596) | ctest `keel_ros_bridge_self`；`--fast` 不跑（无 label） | 半覆盖 |
| 5 | `keel-someip` (:588) | 是，但守卫外 (:597) | 同上 | 半覆盖 |
| 6 | `keel_front` (:592，产物名 `keel`) | 否 | **没有人执行** | **漏了**（`exe` 项报 ORPHAN；`docs/25` 还写着"没有名为 `keel` 的 CLI"） |
| 7 | `keel-run` (:599) | 否 | ctest `keel_run` → `tests/keel_run_test.sh`（含 `--plugin` 全链） | 间接覆盖，**可以** |
| 8 | `keel-rec` (:616，条件) | 否 | 本机没 mcap，**根本没建** | 条件目标；建出来也没有测试 |
| 9 | `keel-gen` (:797) | 否 | `kidl_test.sh` **自己重新编** `tools/keel_gen.cc`（`gen_idl_test.sh` 编的是 `tools/gen_idl.cc`，那个工具**没有 CMake target**） | 源码覆盖，target 本身没被执行 |
| 10 | `keel_bench` (:803) | 否 | **没有人执行**；`bench` 项编的是 `bench/runner.cc`，不是 `bench_main.cc` | **故意**（`bench/README.md` 手动跑），但 gate 完全不碰 `bench_main.cc` |

**"只建 target 不进 ctest"的精确定义**：

* 字面（没有自己的 `add_test`）：**8 个**；
* 其中"任何门禁路径都不执行"：**3 个**（`keel-monitor`、`keel_front`、`keel_bench`；
  `keel-rec` 条件不满足时不算）；
* 其中"连源码都不编"：**0 个**（3 个都随 `all` 编译）；
* 另有 **1 个库** `keel_c_shared`（:206）**没有任何测试链接**——所有 C ABI 测试链的是
  静态 `keel_c`，`libkeel_c.so` 只被 `exe` 项检查"文件存在"。

> 历史对照：[75](75-audit-orphans.md) 的 `jit_w5` / `fuzz_yaml` 已经补上 `add_test`
> （本次实测两者都在册并有执行）。当前问题换成了"工具类目标没有白名单/没有测试"。

### 1.3 `KEEL_BUILD_TESTS=OFF` 实测（守卫漏了）

```text
$ cmake -S . -B /tmp/kb-off -DCMAKE_BUILD_TYPE=Release -DKEEL_BUILD_TESTS=OFF -DKEEL_BUILD_BENCH=OFF
configure rc=0
-- keel: tests/bench     = OFF/OFF
$ ls /tmp/kb-off/CTestTestfile.cmake
ls: 无法访问 ... 没有那个文件或目录
$ ctest --test-dir /tmp/kb-off -N
Total Tests: 0
$ cmake --build /tmp/kb-off --target help | grep -E 'keel-ros-bridge|keel-someip|keel-cli'
... keel-cli
... keel-ros-bridge
... keel-someip
```

结论：`KEEL_BUILD_TESTS=OFF` **不会报错**，只是把 90 条测试整个拿掉、并让
`keel_ros_bridge_self` / `keel_someip_self` 两条 `add_test` 变成无声的摆设；两个
`--self-test` 二进制照建，却再没有任何测试跑它们。守卫外的 `add_test` 应移进
`if(KEEL_BUILD_TESTS)` 并补 `LABELS fast`（或至少 `slow`），否则它们在 `--fast`
里永远不跑（§4.1）。

### 1.4 可执行检查命令

```bash
# 1) 注册面：CMake 自己说的 vs ctest 实际看到的
cmake -S . -B /tmp/aud-cfg -DCMAKE_BUILD_TYPE=Release >/tmp/aud-cfg.log 2>&1
grep '已注册' /tmp/aud-cfg.log
ctest --test-dir /tmp/aud-cfg -N | tail -1
ctest --test-dir /tmp/aud-cfg -N -L fast | tail -1
ctest --test-dir /tmp/aud-cfg -N -L slow | tail -1

# 2) 找出"没有 fast/slow label"的测试（当前应输出 keel_ros_bridge_self / keel_someip_self）
ctest --test-dir /tmp/aud-cfg -N | sed -n 's/^  Test *#[0-9]*: //p' | sort >/tmp/all.txt
ctest --test-dir /tmp/aud-cfg -N -L fast | sed -n 's/^  Test *#[0-9]*: //p' | sort >/tmp/fast.txt
ctest --test-dir /tmp/aud-cfg -N -L slow | sed -n 's/^  Test *#[0-9]*: //p' | sort >/tmp/slow.txt
comm -23 /tmp/all.txt <(sort /tmp/fast.txt /tmp/slow.txt)

# 3) 列出 keel_add_test 之外的 add_executable / add_test 位置
grep -n 'add_executable' CMakeLists.txt
grep -n 'add_test(NAME' CMakeLists.txt
grep -nE '^  keel_add_test\(' CMakeLists.txt | wc -l   # 86
```

---

## 2. ② CMake 选项

### 2.1 全量清单与覆盖

| 选项 / 变量 | 默认 | 谁设过（`scripts/` + CI） | gate/CI 覆盖 | 备注 |
|---|---|---|---|---|
| `KEEL_BUILD_TESTS` | ON (:57) | gate `=ON` | 是 | `OFF` **全仓库没跑过**（只有 [30](30-sanitizers.md):563 的示例）；OFF 有§1.3 的守卫漏 |
| `KEEL_BUILD_BENCH` | ON (:58) | gate `=ON` | 是 | `OFF` 只在 `armverify/` 的两个 TSan 脚本（`armfinal/run_tsan.sh`、`armfinal3/05_tsan.sh`）与 [69](69-arm-final.md):546 |
| `KEEL_WERROR` | ON (:59) | gate、sanitize | 是（ON） | **`OFF` 从未被用过**；`keel_apply_build_flags` 的 `if(KEEL_WERROR)` 假分支无覆盖 |
| `KEEL_SANITIZERS` | Debug=ON，其它=OFF (:62–68) | gate `=ON`（asan 项）、`build_linux.sh --asan`、`sanitize.sh`、`leakcheck.sh` | 是（gate asan） | `=OFF` 只在 `armverify/` 显式写过 |
| `KEEL_SANITIZE` | `address,undefined` (:72) | gate（`address,undefined`）、`sanitize.sh`（`thread`） | 仅 `address,undefined` | **`thread` 不在 gate/CI**，只在手工 `sanitize.sh --tsan` 与 `armverify/*/run_tsan.sh` |
| `KEEL_WITH_NGTCP2` | OFF (:153) | **没有** | **否** | 开了会加编 `src/net/quic_transport.cc` + `tests/quic_loop_test.cc`；本机 `-D=ON` 配置直接 FATAL（没有 ngtcp2/wolfSSL） |
| `KEEL_WITH_RDMA` | OFF (:175) | **没有** | **否** | 开了会加编 `src/net/rdma_transport.cc` + `tests/rdma_loop_test.cc`；**本机 `-D=ON` 配置成功且 `rdma_loop_test` 构建通过**（见 2.2） |
| `KEEL_PLUGIN_TEST_ABI` | 配置期从 `runtime.h` 解析 (:660–667) | — | 配置期 | 解析失败即 FATAL，写法正确 |
| `ENABLE_EXPORTS`（target 属性，不是 option） | 仅 `plugin_abi_test`(:512) 与 `keel-run`(:607) | — | **有正反两侧测试** | `plugin_abi_test` 断言宿主/插件单例同址（`dlsym(RTLD_DEFAULT,...)`）；`plugin_dso_split_test` **故意不开**并断言被拒；`keel_run_test.sh` 用 `--plugin` 真跑 `keel-run` |

### 2.2 实测：可选路径能不能编

```text
$ cmake -S . -B /tmp/kb-quic -DKEEL_WITH_NGTCP2=ON
configure rc=1
  KEEL_WITH_NGTCP2=ON，但没有同时找到 ngtcp2 与 wolfSSL。

$ cmake -S . -B /tmp/kb-rdma -DKEEL_WITH_RDMA=ON
configure rc=0
$ cmake --build /tmp/kb-rdma --target rdma_loop_test -j 8
build rc=0
[100%] Built target rdma_loop_test
```

也就是说：**本机具备 rdma-core，RDMA 路径是"能编但门禁从不编"**；QUIC 路径连配置
都过不去。两条可选传输合计 2 个 `.cc` + 2 个测试，**在 CI 和三机门禁里一次都没被
编译过**（[80](80-interop.md) 记录的是人工在 aarch64 上跑过）。这类代码的 bit rot
不会有任何门禁信号。

### 2.3 开了会改变行为、但没有测试覆盖的

| 开关 | 行为变化 | 覆盖情况 |
|---|---|---|
| `KEEL_WITH_RDMA=ON` | 多编一个传输 + 一个测试；`keel_net` 多链 `ibverbs` | 无（本机可编，见 2.2） |
| `KEEL_WITH_NGTCP2=ON` | 多编 QUIC 传输 + 测试；`keel::keel` 获得 `KEEL_WITH_NGTCP2=1` 宏 | 无（本机配置失败） |
| `KEEL_BUILD_TESTS=OFF` | 全部测试消失；2 条守卫外 `add_test` 无声消失 | 无（§1.3 实测） |
| `KEEL_WERROR=OFF` | 编译告警从 FAIL 降为 WARN；`gap_f_test` 这类问题会被放行 | 无 |
| `KEEL_SANITIZE=thread` | 换 TSan；`-fsanitize` 组合、`setarch -R` 依赖全变 | 只在手工脚本；gate 只跑 ASan/UBSan |
| `KEEL_BUILD_BENCH=OFF` | 不建 `keel_bench` | 只有 `armverify/` 的 TSan 脚本；gate 白名单仍列着它（无害） |

> 补充：`build/` 里还有一批 `host_*.py` / `run_34_55.py`（16:15–16:19 的临时脚本）手工组合过
> `-DKEEL_WITH_NGTCP2=ON -DKEEL_WITH_RDMA=ON -DKEEL_BUILD_TESTS=OFF` 这些开关，说明
> "这些组合没人试过"不准确——**准确说法是"只有 gitignored 的 build/ 临时脚本试过"**，
> 门禁与 CI 里没有。`build/` 一清，这些证据与经验就没了（§5）。

### 2.4 可执行检查命令

```bash
# 1) 所有 option / 缓存变量
grep -nE '^\s*option\(|CACHE (STRING|BOOL|PATH)' CMakeLists.txt

# 2) scripts/ 与 CI 到底设过哪些 -DKEEL_*
grep -rn -- '-DKEEL_' scripts/ .github/
# 当前只有：WERROR=ON, BUILD_TESTS=ON, BUILD_BENCH=ON, SANITIZERS=ON,
#           SANITIZE=address,undefined|thread, POSIX_NO_SEM_CLOCKWAIT=1

# 3) 可选路径（只配置/构建到 /tmp，不碰 build/）
cmake -S . -B /tmp/kb-rdma -DKEEL_WITH_RDMA=ON && \
  cmake --build /tmp/kb-rdma --target rdma_loop_test -j 8
cmake -S . -B /tmp/kb-quic -DKEEL_WITH_NGTCP2=ON   # 预期 FATAL

# 4) 关测试会怎样
cmake -S . -B /tmp/kb-off -DKEEL_BUILD_TESTS=OFF >/dev/null && \
  ctest --test-dir /tmp/kb-off -N | tail -1 && \
  ls /tmp/kb-off/CTestTestfile.cmake
```

---

## 3. ③ 脚本

### 3.1 调用关系（`scripts/` 下 13 个）

| 脚本 | 被谁调用 | 在 gate 链里？ | 在 CI 里？ | 文档 |
|---|---|---|---|---|
| `gate.sh` | CI `fast`/`full`、`gate_all.sh`、人 | 本体 | **是** | [44](44-gate.md) |
| `gate_all.sh` | 人（CI 只在注释里提） | 否 | 否 | 44 §7 |
| `check_headers.sh` | `gate.sh`（headers/format 两项）、`armverify/*` | **是** | 间接 | 44 §3.8 |
| `xproc.sh` | `gate.sh`（xproc 项）、人 | **是** | 间接 | 54 |
| `remote.sh` | `gate_all.sh`、`test.sh`、人 | 间接 | 否 | 多处 |
| `remote.ps1` | `gate_all.sh`（Windows 工作站）、人 | 间接 | 否 | 多处 |
| `build_linux.sh` | `check_posix.sh --cmake`、`test.sh`、人 | **否** | **否** | README 等 40 个文件 |
| `test.sh` | **没有人**（自己调 `remote.sh` + `build_linux.sh`） | 否 | 否 | README:135、01 |
| `check-style.sh` | **没有人** | 否 | **否**（CI 注释明确说不进） | 44 §10.4 |
| `sanitize.sh` | **没有人** | 否 | 否 | 44 §10.4、30、34、53、73 |
| `leakcheck.sh` | **没有人** | 否 | 否 | 44 §10.4、22 |
| `analyze.sh` | **没有人** | 否 | 否 | 44 §10.4、01 |
| `check_posix.sh` | **没有人**（只在 `--cmake` 时调 `build_linux.sh`） | 否 | 否 | 44 §10.4、22 |

**孤儿定义**（没人调用、也不在文档里）：**0 个**。所有 13 个脚本在 `docs/` 或
`README` 里都有入口说明。
**"自动化孤儿"**（没有任何脚本/CI 调用、只能人手跑）：**6 个**——
`analyze.sh`、`check_posix.sh`、`leakcheck.sh`、`sanitize.sh`、`test.sh`、
`check-style.sh`。[44 §10.4](44-gate.md) 把前四个+style 明确列为"已知不在门禁里"，
`test.sh` 没在那张表里，但它同样没有调用者（`gate_all.sh` 不复用它，而是自己拼
`remote.sh + gate.sh` 命令）。

两条值得单独说：

* **`build_linux.sh` 不在 CI**：README 把它写成主入口，但 `gate.sh` 自己另写了一套
  `cmake -DCMAKE_BUILD_TYPE=Release -DKEEL_WERROR=ON ...`。两套配置参数目前一致，
  但没有任何检查保证它们继续一致（`-DKEEL_BUILD_BENCH`、`--asan` 的目录名等）。
* **`test.sh` 与 `gate_all.sh` 是两套并行远端驱动**：前者"推 + `build_linux.sh`"，
  后者"推 + `gate.sh --fast`"，都各自维护 `-Dir`/`-Push`/`-Fresh` 语义。只有
  `gate_all.sh` 进了文档的三机流程，`test.sh` 的路径（`/tmp/keel-test`、`-j 2` 默认）
  和 `gate_all.sh`（`/tmp/keel-gate`）互不知情。

### 3.2 `remote.sh` vs `remote.ps1` 接口

表面开关完全一致（这是"我一直用 `-Dir`/`-Command` 没出问题"的原因）：

```
-Target x86|rk3588|jetson   -Command "..."   -Push   -Fresh   -Dir DIR   -InRepo
```

差异在**默认值与实现**：

| 维度 | `remote.ps1` | `remote.sh` | 影响 |
|---|---|---|---|
| `-Dir` 默认 | `/tmp/keel` | `$HOME/keel` | 同一条命令在 Windows/Linux 上落到不同目录 |
| 密码来源 | 硬编码 `$hosts` 表（x86 是 `' '`），**没有环境变量覆盖** | `KEEL_SSH_PASSWORD` / `KEEL_SSH_PASSWORD_<TARGET>` → 表 | 轮换密码必须改仓库文件（ps1）；另有一份明文在 `docs/test-machine` |
| 认证 | 只走 password（`PubkeyAuthentication=no`） | 先试密钥，再 sshpass/askpass | 配了密钥的机器上 sh 更快；ps1 仍走密码 |
| askpass 位置 | 仓库 `build\ssh\askpass.cmd` | `$TMPDIR/keel-ssh/askpass.sh` | ps1 会在仓库里产生文件（`build/` 已 ignore） |
| Push tar 包名 | `keel-<pid>-<guid>.tgz`（**唯一**，:95） | 固定 `build/ssh/keel.tgz`（:164） | **并发推同一 `-Dir` 会互相覆盖/打包半成品**；ps1 的注释正是记录这次修复，sh 没同步 |
| 解包 | `builtin cd DIR && tar xzf FILE && rm` | `tar xzf DIR/FILE -C DIR && rm` | 等价 |
| known_hosts | `build\ssh\known_hosts`，`GlobalKnownHostsFile=NUL` | `build/ssh/known_hosts`，`/dev/null` | 等价（平台差异） |
| `-h/--help` | 无 | 有 | 小差异 |
| 退出码 | 远端命令的 `$LASTEXITCODE` | 远端命令的 `$?` | 等价 |

**结论**：`-Dir`/`-Command` 语义一致（以 `/` 开头为绝对路径，`-InRepo` 才 `cd`），
可以继续用；但 `remote.sh` 的固定 tar 名在多 agent 并行时是**真实故障源**（本仓库
长期多 agent 并行），建议把 ps1 的"每次唯一 tar 名"移植过去。

### 3.3 可执行检查命令

```bash
# 1) 每个脚本被谁引用（路径级，排除自身）
for s in scripts/*.sh scripts/*.ps1; do
  n=$(basename "$s")
  echo "== $n"
  grep -rn --exclude-dir=build --exclude-dir=.git -- "$n" \
    CMakeLists.txt .github docs README.md scripts tests tools bench examples 2>/dev/null |
    grep -v "^scripts/$n" | head -5
done

# 2) 远程工具接口对照（不连远端也能看）
grep -nE '^param\(|\[switch\]|\[string\]\$Dir' scripts/remote.ps1
bash scripts/remote.sh -h
grep -n 'TAR=' scripts/remote.sh
grep -n 'keel-{0}-{1}' scripts/remote.ps1

# 3) 确认 gate 只调了两个脚本
grep -n 'bash "${ROOT}/scripts/' scripts/gate.sh
```

---

## 4. ④ 门禁

### 4.1 九项的实际判定点

| 项 | 实际动作（`gate.sh`） | FAIL 分支 | 本次是否有"能失败"证据 |
|---|---|---|---|
| `build` | `cmake` 配置（Release/WERROR/TESTS/BENCH）+ `cmake --build` | 配置/构建非 0、日志有 `error:`、超时 | **有（真实）**：`-Werror=unused-result` |
| `exe` | `--target help` 枚举 + 每个 `link.txt` 找产物 + `ctest --show-only` 找孤儿 | 缺产物/不可执行/枚举失败 | **有（真实）**：构建半途失败时 61/108 缺产物；[§3.7](44-gate.md) 的 `chmod -x` 亦有历史证据 |
| `headers` | `check_headers.sh` | 非 0、汇总行缺失、`FAIL: N/M` | 归 gatehdr 已验（本次 `PASS 63`） |
| `format` | `clang-format --dry-run --Werror` 逐个公开头 | 超时、`.clang-format` 缺失、未格式化 | **无**：三台测试机都没装（[44 §2](44-gate.md)；本机 `which clang-format` 为空），永远 `SKIP` |
| `ctest` | `ctest --no-tests=error`（fast 时 `-L fast -E phase_test`），失败按名字重试 | 超时、无汇总、有失败 | **有（真实）**：`loan_xproc_test` / `yaml_test` |
| `asan` | Debug + `-fsanitize=address,undefined` 构建 + ctest；grep 报告 | 超时、`reports>0`、无汇总、测试失败 | **有（真实+注入）**：真实测试失败；注入堆溢出得到 `1 report(s)` |
| `xproc` | `xproc.sh --gate`，读 `XP_SUMMARY` | 超时、exit 2、无 `XP_SUMMARY`、rc≠0 | **有（真实）**：4/36 失败（`loan_xproc`） |
| `bench` | 选基线 + 编 `runner.cc` + 1..3 次测量 + `bench_gate.py` | 无基线/输入错/超时/指标回归 | **有（真实 WARN + 注入 FAIL）**：load 高时 attempt 1–2 FAIL；注入基线得到 `2 regression(s)` |
| `shm` | 前后快照差集 | **默认只 WARN**；仅 `STRICT=1` 时 FAIL | **默认无**；注入 `+STRICT=1` 得到 FAIL |

### 4.2 两次整表实测

**(A) 原样 `gate.sh --fast`（build 直接红在 gap_f）**

```text
[FAIL] build          1 error(s), 0 warning(s) ... -Werror=unused-result
[FAIL] exe            61/108 target(s) broken (no binary: ...)
[PASS] headers        63 public headers self-contained, 4s
[SKIP] format         clang-format not installed
[FAIL] ctest          28/77 (49 failed after 2 retry), 46s, excluded phase_test
[FAIL] asan           11/12 (1 failed after 2 retry), 0 report(s), 53s
[FAIL] xproc          xproc.sh environment error, exit 2
[WARN] bench          flaky: W1.p50 on attempt 1, PASS on attempt 2/3, coverage 2/6, 124s
[PASS] shm            clean
VERDICT: FAIL (5 failures)          总耗时 269s
```

**(B) 只加 `-Wno-error=unused-result`（`CXXFLAGS`，不改源码）+ 干净 `build/gate`**

```text
[WARN] build          108 targets, 0 error, 1 warning
[WARN] exe            95 executables + 13 libraries, all present, 1s;
                      2 built but no ctest runs it: keel-monitor keel_front
[PASS] headers        63 public headers self-contained, 3s
[SKIP] format         clang-format not installed (set CLANG_FORMAT=... to enable)
[FAIL] ctest          75/77 (2 failed after 2 retry), 79s, excluded phase_test
[FAIL] asan           11/12 (1 failed after 2 retry), 0 report(s), 46s
[FAIL] xproc          9 cases x 2 x {normal,taskset}: 4/36 failed, flaky=0, torn=0, leak=0, 27s
[WARN] bench          flaky: W1.p50 on attempt 1, PASS on attempt 3/3, coverage 2/6, 184s
[PASS] shm            clean
VERDICT: FAIL (3 failures)          总耗时 404s
```

两次失败**都不是"门禁坏了"，是快照真的红了**（与 [83 §9.2](83-audit-tests.md) 一致）：
`yaml_test` 三次重跑输出逐字节相同（期望"设计稿"/列 1，解析器给 `"transport"`/列 12），
`loan_xproc_test` 三次重跑都红（`loan_xproc_test.cc:1085` 的 `mark` 期望 `0x3` 得 `0x0`）。
`loan_xproc_test` 同时把 `asan` 与 `xproc` 拉红——这正是"一个测试挂三处"的噪声。

### 4.3 注入证明（副本里做，已恢复）

```text
# asan：真堆溢出探针（临时加一个 target + add_test，跑完删）
[FAIL] asan   1 report(s)  [cause=code]
==...==ERROR: AddressSanitizer: heap-buffer-overflow ...

# bench：把 baseline 的 p50/p99 各除以 20，RETRY=0 / rounds=1
FAIL  W1.p50  base=19 ns  cur=381 ns  (+1905.3%)
FAIL  W3.p50  base=63 ns  cur=1257 ns (+1895.2%)
[FAIL] bench  2 regression(s)  [cause=unknown]

# shm：运行期间造一个 keel* 段
[WARN] shm  1 keel segment(s) appeared during this run        # 默认
[FAIL] shm  1 keel segment(s) appeared during this run        # KEEL_GATE_STRICT_SHM=1
```

### 4.4 `gate_all.sh` 的汇总列

`print_summary()`（`scripts/gate_all.sh:330–345`）实际打印：

```text
host  arch  build  ctest  asan  xproc  bench  verdict
```

* **没有 `shm` 列**，也**没有** `exe` / `headers` / `format`；
* 项目列是 **5 项**（build/ctest/asan/xproc/bench），不是 6；
* `verdict` 取 gate 表的 `VERDICT:`，所以新三项即使 FAIL 也会让该机 `FAIL`——
  **结论不会漏，但看不到是哪一项**；三机并排时 `exe` 的孤儿 WARN、`headers` 的
  头文件数都不会出现在汇总里。

### 4.5 `docs/44` 与实际的不一致

| # | docs/44 说 | 实际 | 性质 |
|---|---|---|---|
| 1 | 公开头 **44** 个（:43、:353、:535、:789、:912） | **63**（`check_headers.sh --list \| wc -l`） | 快照漂移（84 已列） |
| 2 | 注册 ctest **80**、fast **68**（:18–20） | **92**、fast **78**（另有 2 个无 label） | 快照漂移 |
| 3 | **81** targets = 75 exe + 6 libs（:132、:836） | **108** = 95 exe + 13 libs | 快照漂移 |
| 4 | §7 的示例表有 `shm` 列（:594） | `gate_all.sh` **不打印** shm 列 | 文档/实现不一致 |
| 5 | "列固定为 **6 项**"（:670、:915） | 实际 **5 个**项目列 + host/arch/verdict | 计数错 |
| 6 | xproc 判据"退出码 0 且输出里有 `RESULT: OK`"（:203） | gate 只看 `rc==0` + 有 `XP_SUMMARY`；`RESULT: OK` 只是 `xproc.sh` 对 `pipeline_ipc` 单用例的要求 | 描述与实现不符 |
| 7 | §5 表列 `shm` 超时 60/120 s、`KEEL_GATE_SHM_TIMEOUT`（:508） | 变量定义了（:258）但 **`item_shm` 从来没用过**，改它没有任何效果 | 死旋钮 |
| 8 | §9.1 "`exe` 必须 PASS（81 个目标全部存在）"（:836） | 当前 `exe` **恒为 WARN**（2 个孤儿），永远到不了 PASS | 判据已不成立 |
| 9 | §3.7 的白名单只有 5 个工具 | 实际还有 `keel-monitor` / `keel_front` / `keel-ros-bridge` / `keel-someip` / `keel-rec`，前两个不在白名单也没测试 | 白名单过期 |
| 10 | §3.2 "`--fast` 默认排除 `phase_test`" | 一致（`EXPERIMENTAL_TESTS=(phase_test)`） | ✅ |
| 11 | §3.3 "`--fast` ASan 12 个测试" | 一致（`ASAN_FAST_TARGETS` 12 项） | ✅ |
| 12 | §9 "两个 C++ job 都只调 gate.sh" | 一致（另有 rust / docs 两个 job，文档未列） | 基本一致 |

### 4.6 可执行检查命令

```bash
# 1) 九项全跑（干净副本；当前树需要先绕过 gap_f 的 -Werror，见 §6.1）
rm -rf build/gate
CXXFLAGS='-Wno-error=unused-result' bash scripts/gate.sh --fast --jobs 8 \
  --out /tmp/gate-summary.txt; cat /tmp/gate-summary.txt

# 2) 单独复现某一项（不需要跑全表）
sed -n '1,/printf .keel gate./p' scripts/gate.sh | head -n -1 >/tmp/gate-lib.sh
cat >/tmp/item-exe.sh <<'EOF'
set -u; cd "$1"; set --; source /tmp/gate-lib.sh
mkdir -p "$GATE_DIR" "$BIN_DIR"; item_exe
for i in "${!ITEM_NAME[@]}"; do echo "[${ITEM_STATE[$i]}] ${ITEM_NAME[$i]} ${ITEM_DETAIL[$i]}"; done
EOF
bash /tmp/item-exe.sh "$PWD"

# 3) 验 shm 的 strict 分支
grep -n 'STRICT_SHM' scripts/gate.sh
KEEL_GATE_STRICT_SHM=1 bash scripts/gate.sh --fast   # 需要运行期间真出现 keel* 段

# 4) gate_all 的列（不连远端也能看）
sed -n '/^print_summary()/,/^}/p' scripts/gate_all.sh

# 5) docs/44 与实际的数字对照
grep -nE '44 个|80 个|81 个|6 项|shm' docs/44-gate.md | head -20
bash scripts/check_headers.sh --list | wc -l
ctest --test-dir build/gate/build -N | tail -1
```

---

## 5. ⑤ 构建污染

### 5.1 `build/` 与 `.gitignore`

仓库**不是 git repo**（`ls -d .git` → 不存在），所以没有"误提交"的历史可查；能审的是
排除规则与文档引用。`.gitignore` 现有 129 字节：

```text
build/  out/  cmake-build-*/  target/  .vscode/  .idea/  *.user  *.swp  Thumbs.db  .DS_Store
```

`build/`、`out/`、`target/` 都排除了，方向正确。**没排除的**：

| 路径 | 大小 | 是什么 | 风险 |
|---|---|---|---|
| `--exclude=build`（仓库根，文件名就是这串） | **34,964,406 B** | 一个 **gzip**（`1f 8b 08`），几乎可以确定是某人跑了 `tar -czf --exclude=build .`——`-f` 把 `--exclude=build` 当成了归档名 | 不在 ignore 里，会被 `remote.*` 的 `tar --exclude=build` **原样打包上传**（34.9 MB/次）；而且任何 `--exclude=build` 规则匹配的是名为 `build` 的路径，永远命中不了这个文件名 |
| `0`（仓库根） | 14 B | UTF-16LE 的 `1600\r\n`（`ff fe 31 00 36 00 30 00 30 00 0d 00 0a 00`），典型的 `... > 0` 重定向手误 | 同上，会进推送包 |
| `.rks/`（13 个文件，其中 11 个 `.sh`/`.py`） | — | RK3588 soak 测试台脚本 + 采集数据 | [37](37-rk3588-soak.md) 有文档，但没 ignore → 真实 git 仓里会被提交 |
| `.soak72/`、`.soak72b/`（各 3 个脚本） | — | 72 h soak 启动/看护/报告脚本 | [51](51-soak72.md) 有文档；没 ignore |
| `build/gen23-test.md`、`build/48-lat-1mb.md.bak`、`build/CMakeLists.txt.bak` | — | **文档/构建文件的草稿与备份躺在 build/ 里** | `build/` 一删就没；说明"文档工作"也发生在构建目录 |
| `docs/test-machine`（104 B，**在 docs/ 里，不被 ignore**） | — | 三台测试机的明文 `user@host 密码`（第三行还写着"密码一个空格"） | 和 `remote.ps1` / `remote.sh` 里硬编码的密码同源；真实 git 仓里会被提交。`build/host_accept.py` 正是从它读凭据的 |

`remote.ps1` / `remote.sh` 的打包排除项只有 `build .git target node_modules`，所以上表
前两项**每次推送都会带上**（本次 16:39 的推送就带了）。这不是门禁问题，是仓库卫生 +
带宽问题。

### 5.2 文档引用 `build/` 里的东西

| 文档 | 引用 | 性质 |
|---|---|---|
| [62](62-e2e-auth.md):512 | `build/e2e-auth-ref/siphash_ref.py`、`build/e2e-auth-ref/keyed_crc_demo.py` | **证据脚本只在 build/**。文档自己写了"构建目录，不进仓库"，等于承认"清理 build/ 后这段证据不可复现" |
| [70](70-rk3588-final.md):104 | `build/compile_commands.json` | 运行时产物（`CMAKE_EXPORT_COMPILE_COMMANDS`），可重生成，可接受 |
| `bench/GATE.md`:607 | `build/bench/current.json` | 运行时产物，可接受 |
| [44](44-gate.md):541–542、:583 | `build/gate/bench-attemptN.log`、`bench-retryN.json`、`build/gate/all.txt` | 门禁产物，可重生成，可接受 |
| `bench/README.md`:45/54/73 | `build/linux/keel_bench`、`build/bench/bench`、`bench/out/report.json` | `bench/out/` 被 `out/` 规则忽略；`report.json` 是历史产物（文档自己也说"不要当当前平台数字"） |

结论：**只有 docs/62 的证据脚本是"文档依赖了 build/ 里的、不可重建的东西"**；其余都是
可重生成的运行时路径或已标注的历史产物。但 `build/` 里同时躺着 `gen23-test.md` 这类
"看起来像文档"的草稿，容易被误当正式文档引用。

### 5.3 可执行检查命令

```bash
# 1) 根目录不该有的东西（当前会列出 --exclude=build 与 0）
find . -maxdepth 1 -type f -size +1M -printf '%s %p\n'
file --mime-type './--exclude=build' './0'
od -An -tx1 -N16 './0'

# 2) ignore 覆盖
git check-ignore -v .rks .soak72 './--exclude=build' 2>/dev/null || true  # 非 git 仓时跳过
grep -nE 'build/|out/|target/' .gitignore

# 3) 文档引用了 build/ 下的什么
grep -rn --include='*.md' -E 'build/[A-Za-z0-9_./-]+\.(md|json|py|txt|log|sh)' \
  docs README.md bench tools tests examples | grep -v 'build/gate/'

# 4) 推送包到底带了什么（不真发，只看清单）
tar -czf /tmp/audit-pack.tgz --exclude=build --exclude=.git --exclude=target \
  --exclude=node_modules . && tar -tzf /tmp/audit-pack.tgz | grep -E '^\./(--exclude=build|0|\.rks|\.soak72)' ; \
  ls -l /tmp/audit-pack.tgz
```

---

## 6. 构建系统现在最脆的地方

按"一次改动就能让门禁与事实脱节"的容易程度排序。

### 6.1 `-Werror` × 发行版 `_FORTIFY_SOURCE=3`（已发生）

`tests/gap_f_test.cc:134`：

```cpp
(void)::write(fds[1], response.data(), response.size());
```

在 Ubuntu 24.04 的 GCC 13.3 上（默认 `-D_FORTIFY_SOURCE=3`，`write` 被换成 fortify 的
inline 包装），`(void)` 不再能抑制这条 `-Werror=unused-result`；关掉 fortify 就过：

```text
plain                        rc=1  error: ignoring return value ... [-Werror=unused-result]
-D_FORTIFY_SOURCE=0          rc=0
-Wno-error=unused-result     rc=0
```

仓库自己的 CI 跑 `ubuntu-latest`（写这份文档时的 runner 镜像就是 Ubuntu 24.04 /
GCC 13），且 `gate.sh` 的 build 项固定带 `-DKEEL_WERROR=ON`——**当前这份快照在 CI 上
同样会在 build 项红**。这不是"某台机器的怪癖"，是发行版 hardening 默认值与
`-Werror` 的耦合：只要代码里有一个 `(void)printf/write` 风格的"我知道返回值不重要"，
换一个编译器版本就翻脸。
**建议**：要么用 `if (::write(...) < 0) {}` / `ssize_t n = ::write(...); (void)n;`
写死不依赖 fortify 的实现细节，要么在 CMake 里显式 `-U_FORTIFY_SOURCE`（不推荐），
要么给 `warning` 留出 `-Wno-error=` 的集中白名单（`keel_apply_build_flags` 目前是
一刀切）。最不该做的是在 gate 里加 `-Wno-error=unused-result` 把整类问题静音。

### 6.2 注册面在漂移，且守卫外还有两条测试

* `CMake` 说 90，`ctest` 看到 92，文档写 80——三个数字都"有出处"，没有一个是当前真值
  （92；`fast` 78；`slow` 12；2 条无 label）。
* `keel_ros_bridge_self` / `keel_someip_self` 在 `if(KEEL_BUILD_TESTS)` 外、无 label：
  `--fast` 永远不跑它们；`KEEL_BUILD_TESTS=OFF` 时静默消失。**这两条是"看起来有
  测试、实际在快跑里没有"的典型。**
* 删掉一个 `keel_add_test` 仍然全绿（[44 §8.4](44-gate.md) 已承认），`exe` 项只能抓
  "target 还在、add_test 没了"的一半。

**建议**：把守卫外的 `add_test` 移进守卫并打 label；在 `CMakeLists.txt` 的**最末尾**
再取一次 `get_property(... DIRECTORY TESTS)`，与 `keel_test_count` 比较（本快照会得到
92 vs 90），能立刻抓住"守卫外又加了一条测试"这类漂移。

### 6.3 两套可选传输从不编译

`KEEL_WITH_RDMA` 在本机**能配能编**，`KEEL_WITH_NGTCP2` 在本机配置就失败；两者在
`scripts/` 和 CI 里都从未 ON。`src/net/rdma_transport.cc`、`src/net/quic_transport.cc`
以及两个 `*_loop_test.cc` 因此是"仓库里的死代码"，只有人工验证（[80](80-interop.md)）。
可选依赖的 FATAL 逻辑（找不到库就失败）写得很好，但**没有一条门禁会在有人改坏
`keel_net`/这些传输时变红**。

**建议**：给 RDMA 加一个"有 ibverbs 就编、没有就 SKIP 记日志"的门禁子项；QUIC 至少在
CI 的某一台机上装 `libngtcp2-dev`+`libwolfssl-dev` 跑一次配置+构建（不跑网络用例）。

### 6.4 `exe` 项永远不会 PASS，孤儿信号被 WARN 淹没

当前每次 `gate.sh` 都会得到：

```text
[WARN] exe  95 executables + 13 libraries, all present; 2 built but no ctest runs it: keel-monitor keel_front
```

`keel-monitor` 与 `keel_front` 是**产品工具**，不是测试：它们天然没有 ctest。但
`EXE_KNOWN_TOOLS` 只列了 5 个（`keel-cli keel-run keel-gen keel_bench pipeline_ipc`），
于是 `exe` 项**每次都是 WARN**。WARN 不阻断，但"每次都有 WARN"会让真正的新孤儿
（比如以后有人加了 target 忘了测试）看起来像常态噪声。同时 `keel_ros_bridge`/
`keel_someip` 因为 ctest JSON 里能 grep 到名字而"不算孤儿"，哪怕它们在 `--fast`
里根本不跑——判据是"有没有被 ctest 引用"，不是"有没有被执行"。

**建议**：把工具类目标全部放进 `EXE_KNOWN_TOOLS`（或用 `--target help` 的注释/属性
标记 `TOOL`），并给 `keel-monitor --once`、`keel_front list` 各加一条极小的
self-test；孤儿判据改成"`ctest --show-only` 里出现且 label 覆盖"，而不是纯字符串匹配。

### 6.5 `format` 与 `shm` 是"结构性无证据"

* `format`：三台测试机都没装 clang-format（[44 §2](44-gate.md) 记录；本机 `which
  clang-format` 为空），`item_format` 在工具探测处就 `SKIP` 返回；
  连"`.clang-format` 缺失 → FAIL"这一条都排在工具探测之后，**永远到不了**。所以
  `gate_all.sh` 的三机绿表里，格式这一层是空的（[44 §8.11](44-gate.md) 已写明，
  但 §9.1 又把它当成"已满足"）。
* `shm`：默认只 WARN；`KEEL_GATE_STRICT_SHM=1` 不在 CI、不在 `gate_all.sh`，也没有
  任何文档化的日常用法。也就是说，**默认门禁永远不会因为 `/dev/shm` 残留变红**。

**建议**：`format` 在 CI 里装一个固定版本 clang-format 的 job（或 `pip install
clang-format==18.1.8`）；`shm` 在独占基准机上把 `STRICT=1` 写进 `gate_all.sh` 的
环境，而不是留给"记得的人"。

### 6.6 `remote.sh` 的并发竞态与两套远端驱动

`remote.sh` 用固定 `build/ssh/keel.tgz`；`remote.ps1` 的注释明确记录了"两个 agent
同时推会互相删包/打包半成品"的事故并改成了唯一文件名。**sh 没改。** 本仓库的日常
就是多 agent 并行（本次审计期间同机有 5 个 `/tmp/keel-aud*` 在跑），这条迟早会再
咬一次。另外 `test.sh` 与 `gate_all.sh` 是两套独立远端驱动，`-Dir` 默认值、push
语义、构建入口都不同，文档只覆盖了后者。

**建议**：把 ps1 的唯一 tar 名/清理逻辑移植到 `remote.sh`；让 `test.sh` 直接调用
`gate.sh`（或删掉它，把能力并进 `gate_all.sh --hosts x86`）。

### 6.7 门禁"一个测试挂三处"的放大效应

`loan_xproc_test` 同时出现在 `ctest`、`asan --fast`、`xproc` 三个项里；它一红，
表里三行红（本次 run B 就是），`VERDICT` 数到 3 个 failure。反过来，`ctest`/`asan`
把这类失败记成 `cause=code`、`xproc` 记成 `unknown`，而 `--retry 2` 又会把第一次红、
第二次绿的用例洗成 `WARN (flaky)`。**门禁的"红/绿"读法必须带日志**，`VERDICT` 行
本身不足以判断是代码问题还是宿主负载。

---

## 附录 A · 本次实测的复现方式

```bash
# 0) 推一份独立快照（不要复用别人的目录；不要改 scripts/remote.ps1）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-audb -Push -Fresh

# 1) 原样门禁（当前树会在 build 项红）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-audb -InRepo \
  -Command "bash scripts/gate.sh --fast --jobs 8"

# 2) 绕过 gap_f 的编译告警后再跑（只影响 build 项的一个 warning）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-audb -InRepo \
  -Command "rm -rf build/gate && CXXFLAGS=-Wno-error=unused-result bash scripts/gate.sh --fast --jobs 8 --out /tmp/g2.txt"

# 3) 单测确定性（不经过 ctest；注意用单引号，别让 PowerShell 吃掉 $?）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-audb -InRepo \
  -Command 'cd build/gate/build && for i in 1 2 3; do ./yaml_test >/dev/null 2>&1; echo yaml=$?; ./loan_xproc_test >/dev/null 2>&1; echo loan=$?; done'

# 4) 选项实验
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 \
  -Target x86 -Dir /tmp/keel-audb -InRepo \
  -Command "cmake -S . -B /tmp/kb-rdma -DKEEL_WITH_RDMA=ON >/dev/null && cmake --build /tmp/kb-rdma --target rdma_loop_test -j8 && cmake -S . -B /tmp/kb-quic -DKEEL_WITH_NGTCP2=ON >/dev/null; echo quic_rc=\$?; cmake -S . -B /tmp/kb-off -DKEEL_BUILD_TESTS=OFF >/dev/null && ctest --test-dir /tmp/kb-off -N | tail -1"
```

单项注入（`item_asan` / `item_bench` / `item_shm`）的做法：把 `gate.sh` 在
`printf 'keel gate'` 之前截断成库（本审计用的就是这一份），`source` 之后只调用一个
`item_*` 函数；注入物（ASan 探针、doctored baseline、`/dev/shm/keel_audit_probe_*`）
都在 `/tmp` 副本里，跑完恢复。这一手法不依赖 `gate.sh` 的未文档化接口，也不改仓库。

## 附录 B · 本次观测到的关键数字

| 量 | 值 | 命令 |
|---|---|---|
| 注册 ctest | **92**（CMake 自报 90） | `ctest -N \| tail -1`；configure 日志 |
| `fast` / `slow` / 无 label | **78 / 12 / 2** | `ctest -N -L {fast,slow}` |
| 公开头 | **63**（`include/` 下 66 个 `.h`） | `check_headers.sh --list \| wc -l` |
| 构建目标 | **108** = 95 exe + 13 libs | `gate` 的 `exe.log` 汇总行 |
| 孤儿（只建不测、且不在白名单） | **2**：`keel-monitor`、`keel_front` | `grep ORPHAN build/gate/exe.log` |
| 门禁表项 | **9** | `gate.sh` 的 `item_*` |
| `gate_all.sh` 项目列 | **5**（build/ctest/asan/xproc/bench） | `print_summary()` |
| 从没 ON 过的可选构建 | **2**（`KEEL_WITH_NGTCP2`、`KEEL_WITH_RDMA`） | `grep -rn -- -DKEEL_ scripts/ .github/` |
| 自动化孤儿脚本 | **6** | §3.1 表 |
