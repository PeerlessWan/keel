# 34 · aarch64 sanitizer 验证（TSan 有结果，ASan 未跑）

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-16。
>
> 边界：aarch64 上只有 **TSan** 有一次完整跑批（Jetson，52 项，0 条报告）；
> **ASan + UBSan 没有结果**（`arm-asan` 被限流打断）。x86 的 sanitizer 结论见
> [30](30-sanitizers.md)，不能外推到 ARM。

---

## 1. 这项要回答什么

1. `aarch64` 上整棵测试树在 **ASan + UBSan + LSan** 下是否干净：越界、use-after-free、
   泄漏、未定义行为有没有？
2. `aarch64` 上 **TSan** 是否报告数据竞争？重点是 x86 的 TSO 会掩盖、只有 ARM 才可能
   暴露的那几处：seqlock 的 `marks` / `latest_seq`、读者槽位、注册表 `state`、`param`
   双缓冲的读者计数。
3. TSan 的“0 报告”能不能证明 `dmb ishld` 读侧屏障正确？
4. 跨进程数据面（`/dev/shm` 里的环）在 ARM 上是否安全？

---

## 2. 现在有什么真实数据

### 2.1 TSan：Jetson 52 项、50 通过、0 条报告（有数据）

| 项 | 值 | 来源 |
|---|---|---|
| 机器 | Jetson AGX Thor，aarch64，14 核 | [47 §1](47-arm-barrier-verify.md) |
| 构建 | `RelWithDebInfo`，`KEEL_SANITIZERS=ON`，`KEEL_SANITIZE=thread` | [47 §4.1](47-arm-barrier-verify.md) |
| 跑法 | `setarch aarch64 -R ctest --test-dir ... -E lat_1mb --output-on-failure` | [47 §4.1](47-arm-barrier-verify.md) |
| 测试数 | **52 项：50 通过，2 失败** | [47 §4.1](47-arm-barrier-verify.md) |
| TSan 报告 | **0**（`grep -c ThreadSanitizer` = 0） | [47 §4.1](47-arm-barrier-verify.md) |
| 总耗时 | **212.62 s** | [47 §4.1](47-arm-barrier-verify.md) |
| 失败项 | `jit_w5`、`fuzz_yaml` | [47 §4.3](47-arm-barrier-verify.md) |
| 负载 | load1 4.06 → 6.27，共享机（别的 agent 在跑） | [47 §1](47-arm-barrier-verify.md) |

两个失败都**不是数据竞争**，也都不在 `dp::Ring` 上：

* `jit_w5`：TSan 下 jitter p99.9 = 2987 / 4938 µs；同一测试在 **Release 下也失败**
  （`--plan smoke`，当时 load 5.2，报 8 个问题：sensor p999 1742 µs、control 549 µs、
  ctrl1k 2980 µs）。它测的是控制环抖动的绝对门限，共享机负载和 TSan 的 5–20× 插桩
  都会让它失败（[47 §4.3](47-arm-barrier-verify.md)）。
* `fuzz_yaml`：`fuzzer 自检失败：种子 24 期望 ok=0，实际 ok=1`，0.02 s 内确定性失败；
  Release 下同样失败。**后续定案是测试装置用 `const char*` 存种子、在 NUL 处截断**，
  不是解析器放行控制字节；修复已落在 `tests/fuzz_yaml.cc`，但本轮没有修复后的跑批日志
  （见 [53](53-fuzzing.md)）。

> **这条数据只证明“同步状态没有竞争”。** TSan 构建里 `SeqlockReadBarrier()` 走的是
> `thread_local` 原子量的 acq_rel RMW，不是 `dmb ishld`；所以它证明 `marks` /
> `latest_seq` / 游标 / 注册表 `state` 的同步状态没有竞争，**不能**证明屏障指令本身
> （[47 §4.4](47-arm-barrier-verify.md)、[30 §8.3](30-sanitizers.md)）。

### 2.2 ASan + UBSan：未测

* `arm-asan` agent **被限流打断**，没有产出 ctest 日志、报告计数或失败测试清单。
* [33 §6](33-arm-verification.md) 记录到同期有一个 ASan `soak_test` 进程在跑
  （PID 1762451，514% CPU）——那只是“别的任务正在跑”，不是一次完成的 ASan 全量，
  也没有报告计数，**不能当结果**。
* 因此 aarch64 的内存安全结论是 **未测**，不是“通过”。

### 2.3 x86 基线与 ARM 功能面（只作对照）

| 项 | 结果 | 来源 |
|---|---|---|
| x86 ASan + UBSan（48 项） | 48/48，167.50 s，报告 0 | [30 §3.2](30-sanitizers.md) |
| x86 TSan（48 项，修复后） | 48/48，70.91 s，报告 0 | [30 §4.2](30-sanitizers.md) |
| ARM Release 功能面（sanitizer OFF） | 48 项 47 通过，唯一失败已定案为测试缺陷 | [33 §2](33-arm-verification.md) |
| 台账 `S-SANITIZER` | PASS（x86，48/48） | `metrics/measured.json` |

最后一行只覆盖 x86；ARM 的功能通过不含内存安全结论。

---

## 3. 还缺什么

| 缺口 | 为什么现在答不了 | 缺什么条件 |
|---|---|---|
| aarch64 ASan + UBSan 全量 | 主缺口：`arm-asan` 被打断，0 条日志 | 空闲 Jetson、同一源码快照、至少 4 核可用 |
| aarch64 TSan 在空载机复跑 | 当前是共享机（load 4–6），且有 2 个已知失败 | 独占窗口，别的 agent 停跑 |
| Release / TSan 同一快照 | 50 项与 52 项来自不同快照（20:31 vs 20:38） | 先冻结文件指纹，再各跑一遍（[47 §4.2](47-arm-barrier-verify.md)） |
| 跨进程数据面 | sanitizer 的影子内存是进程内的，看不到 `/dev/shm` 另一端 | 只能靠跨进程压力 + 撕裂计数（[30 §8.1](30-sanitizers.md)） |
| 屏障指令本身 | TSan 构建把屏障换成了 acq_rel RMW | `objdump` 指令级对照 + 去屏障反例（[47 §2](47-arm-barrier-verify.md)、[47 §7](47-arm-barrier-verify.md)） |
| 32 位 ARM / 大端 | 没有硬件，也没有跑过 | 目标硬件 + 交叉工具链 |

---

## 4. 怎么测（可执行）

```bash
# 0) 推代码到隔离目录；先记录负载与源码指纹（两个架构都记）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target jetson -Dir /tmp/keel-d7 -Push
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target jetson -Dir /tmp/keel-d7 `
  -Command "uptime; nproc; free -g; find /tmp/keel-d7/include /tmp/keel-d7/src /tmp/keel-d7/tests -type f | sort | xargs md5sum | md5sum"

# 1) 缺的那条：ASan + UBSan + LSan 全量
powershell ... -Target jetson -Dir /tmp/keel-d7 `
  -Command "bash /tmp/keel-d7/scripts/sanitize.sh --asan --jobs 4"

# 2) TSan 全量（同一快照复跑；脚本内部已用 setarch -R）
powershell ... -Target jetson -Dir /tmp/keel-d7 `
  -Command "bash /tmp/keel-d7/scripts/sanitize.sh --tsan --tsan-all --jobs 4"

# 3) 数报告（日志路径以 find 结果为准）
powershell ... -Target jetson -Dir /tmp/keel-d7 `
  -Command "find /tmp/keel-d7/build -name '*asan*test.log' -o -name '*tsan*test.log'"
powershell ... -Target jetson -Dir /tmp/keel-d7 `
  -Command "grep -cE 'ERROR: (AddressSanitizer|LeakSanitizer|UndefinedBehaviorSanitizer)' <asan-log>; grep -c 'WARNING: ThreadSanitizer' <tsan-log>"
```

**通过判据**：ctest 全过；ASan/LSan/UBSan 报告 0；TSan `WARNING: ThreadSanitizer` 0。
任何一条不为 0，先保留完整日志、测试名与（若有）seed，再定位；不接受“重跑就绿”。

**必须一起记录**：`uname -a`、CPU 型号、`load1`、governor、是否有别的 agent 在跑、
源码指纹。没有这些，分位数与失败都不可复现。

---

## 5. 结论

* aarch64 的 **TSan** 在 Jetson 上跑过：52 项 50 通过，**0 条 TSan 报告**；两个失败
  分别是抖动门限与模糊测试自检，不是竞争。
* aarch64 的 **ASan + UBSan 未测**；因此不能声明“ARM 内存安全已验证”。
* 下一步优先补 **ASan**，而不是再跑一次 TSan：越界/UAF/UB 是 TSan 看不见的那一半。
