# 39 · 指标台账口径（schema 2）

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-16。
> 说明：两份 JSON + 校验器 + 本文。
>
> 本文说明 [`metrics/catalog.json`](../metrics/catalog.json) 与
> [`metrics/measured.json`](../metrics/measured.json) 从 schema 1 升到 schema 2 的口径：
> 一条记录长什么样、目标值与实测值怎么对齐、为什么 `M-LAT-02` 要分档、
> 校验器加了哪些检查，以及**这份台账现在能回答什么、不能回答什么**。

---

## 1. 结论摘要

| 问题 | 答案 |
|---|---|
| 31 项指标是否都有台账行 | **是**。7 项有测量记录（`M-LAT-01` / `02` / `03` / `04` / `08` / `09` / `M-JIT-01`），23 项标 `UNMEASURED`，`M-LAT-07` 合并进 `M-LAT-02#spin` |
| 有没有指标在 catalog 声明的条件下被验证 | **只有两条记录**（`conditions_exact=true`）：x86 `M-LAT-02/phase` 的 run A / run B 满足 phase 档的 p99 ≤ 3 µs、CPU ≤ 15%、`sleep_fraction` ≥ 0.9，且八键条件具体。但 phase **整档**在 Jetson 上 FAIL（5 轮 p99 中位 38.38 µs），所以不能称为"已验证的档位"。`profile_met` 仍是 **1/37** |
| 项目达标了吗 | **不能这么说**。23/31 未测；4 项 FAIL（`M-JIT-01`、`M-LAT-02`、`M-LAT-03`、`M-LAT-04`）；`M-LAT-02` 与 `M-LAT-03` 的 15 µs RT 档从未在自身条件下测过 |
| 台账能不能支撑对外数字 | **只能支撑带条件的数字**。每条记录都给了 `run_id`、平台、样本量、load1 与 `conditions_delta`；没有这些限定语的引用一律不合格 |

一句话：**schema 2 把"目标值、判据、实测值、条件、证据"绑成一条可校验的记录**。
2026-12-16 又往前走了一步：延迟指标的阈值按路径/模态拆档，**每一档都必须带 `basis`**（校验器强制），
不可能达到的目标被改成可达值并写明物理下限。这让"已经测过的 6 项"从"判据不成立、判决无意义"
变成"可判定"——但 23 项没测仍然是没测，它不会自动产生"达标"这个结论。

---

## 2. 旧口径的三个问题

doc-refresh 与 lat2b 从不同角度指出了同一件事：**catalog 与 measured 说的不是同一种语言**。

1. **记录数量对不上**。旧 `measured.json` 只有 12 条（README 甚至写 6 条），而实际跑过的
   远不止：`M-LAT-01` 的 1 KB / 100 万样本、`M-LAT-02` 的六模态横评、`M-JIT-01` 的三台机器、
   E2E CRC 吞吐、Loan 盈亏平衡、跨进程自旋 RTT……这些数字散在
   [08](08-performance.md) / [11](11-metrics.md) / [15](15-datapath-spec.md) / [26](26-loan.md) /
   [30](30-sanitizers.md) / [31](31-latency-criteria.md) 与 `bench/GATE.md` 正文里，
   没有一条能按 `id` 查回来。
2. **条件不是同一套字段**。catalog 的 `conditions` 是自由文本（"x86_64，隔离核，SCHED_FIFO…"），
   measured 的 `conditions_delta` 是另一套自由文本（"载荷 64 B，catalog 要求 1 KB"）。
   两边没有共同的键，无法机器比较，也无法回答"这条到底哪几个条件没满足"。
3. **一个数不能描述多个模态**。`M-LAT-02` 的 15 µs 同时挂在"默认阻塞""自旋""相位锁定"上，
   三者 p99 差 120×（0.52 µs vs 28.62 µs，[31 §5.1](31-latency-criteria.md)）。
   不分模态的单一阈值，在共享虚拟机上必然变成掷硬币。

lat2b 的七条建议（拆 `shared-vm` / `rt-isolated`、加 `modality` 与 `cpu_budget_pct`、
`M-LAT-07` 并入 02-S、`stats_note`、CPU 作为一等判据、复核 `M-LAT-09`、清 `provisional`）
是这次 schema 2 的直接来源。**第 7 条没有执行**：`M-LAT-02` 的 15 µs 仍未在 RT 条件下验证，
清掉 `provisional` 会变成"用共享机的数字担保 RT 的承诺"；等 E2 测台补测后再清。

---

## 3. schema 2：一条记录必须有什么

### 3.1 字段

| 字段 | 作用 | 校验规则 |
|---|---|---|
| `run_id` | 记录的唯一键 | 全局唯一；前缀 = `id`（测量）或 `S-*`（supporting） |
| `id` | 指向 catalog 指标 | 测量必须存在于 catalog；supporting 用 `S-*`，不占 catalog id |
| `catalog_variant` | 分档指标的哪一档 | 指标有 `variants` 时**必填**（否则一条共享机记录会被拿去比 E2 档的目标）；值必须是该指标 `variants` 里的键 |
| `statement` | 测的是什么 | 非空；必须含载荷/拓扑/统计量 |
| `target` | 目标值 + 单位 + 统计量 + 方向 + 来源 | 与 catalog（或 variant）逐字段一致；`kind` 为 `catalog` / `doc` / `claim` |
| `measured` | 实测值（分位数 + 样本 + CPU%） | PASS/FAIL 必须有 `value` 和 target.stat 对应字段；UNMEASURED 必须 `null` |
| `conditions` | **结构化**条件，八键 | 八键全非空：`arch` / `cpu` / `kernel` / `load` / `isolation` / `rt_priority` / `modality` / `samples` |
| `conditions_scope` | 这是实测条件还是要求条件 | `actual`（PASS/FAIL）或 `required`（UNMEASURED） |
| `conditions_delta` | 与 catalog 条件的偏差 | 每条 `{field, required, actual, impact, severity}`；`severity` ∈ `blocking` / `context` |
| `profile_check` | 整档判据（分档指标必填） | 覆盖率 catalog 的 `criteria`；`met` 由校验器重算 |
| `verdict` | 单条结论 | 只能是 `PASS` / `FAIL` / `UNMEASURED`，且由 `target vs measured` 重算 |
| `evidence` | 哪个测试、怎么复现、哪份文档 | 三个字段都非空；`source` 的路径必须存在 |
| `missing` | UNMEASURED 缺什么 | 非空列表；每条写清缺的条件与测试 |
| `informs` | supporting 记录支撑哪个指标 | 可选；引用的 id 必须在 catalog 里 |

### 3.2 `verdict` 与 `profile_met` 是两件事

- `verdict` **只回答一个数**：`target` 与 `measured` 的方向比较。
  `lower_is_better` 时 `measured <= target` 为 PASS，`higher_is_better` 时相反。
- `profile_met`（不落盘，由校验器汇总）回答**整档是否成立**：`profile_check` 全 PASS，
  且没有 `severity: blocking` 的 `conditions_delta`。
- 一条记录可以 `verdict = PASS` 但 `profile_met = false`。例如
  `M-LAT-02/notify-shared-vm` 的中位数 p99 26.41 µs ≤ 50 µs（PASS），但 p99.9 上界 2094 µs
  > 500 µs、`profile_check.met = false`，而且没有隔离核（`blocking`）。**这种 PASS 不能用来
  宣称 02-N 达标**，校验器会打 `WARN`。
- 反过来，`FAIL` 没有"条件豁免"：即使条件很差，只要数值没过目标就记 FAIL，偏差写在
  `conditions_delta` 里供判读。

### 3.3 `conditions` 的八键

| 键 | 写什么 | 例 |
|---|---|---|
| `arch` | 架构 | `x86_64`，或 `aarch64` / `x86_64 + aarch64` |
| `cpu` | CPU 型号、核数、绑核 | `Xeon w7-2495X KVM 16 vCPU；发布者 cpu4、读者 cpu5` |
| `kernel` | 内核版本 + PREEMPT 配置 | `7.0.0-42-generic（PREEMPT_DYNAMIC）` |
| `load` | 测量的负载条件 | `load1 4.33（同机其他 agent 在编译）`；未知就写 `未记录` 并给 `blocking` 偏差 |
| `isolation` | 隔离档 | `shared-vm：未隔离核`；`rt-isolated：isolcpus + nohz_full + 独占核` |
| `rt_priority` | 调度优先级 | `none：SCHED_OTHER；SCHED_FIFO EPERM`；`SCHED_FIFO 80 + mlockall` |
| `modality` | 读者怎么被唤醒 | `notify` / `spin` / `phase` / `hybrid` / `same-thread-inline` |
| `samples` | 样本数（整数或文字说明） | `20000`；`20000/run × 3 runs` |

catalog 里用**同一套键**写"要求满足什么"，measured 里写"实际是什么"。这样两边的条件
第一次可以对读；`conditions_delta` 的 `field` 必须引用这八键（或
`workload.*` / `clock` / `cpu_pct` / `method` 等白名单路径）。

### 3.4 `conditions_exact`：为什么允许"零偏差"

schema 1 规定 `conditions_delta` 至少 1 条，理由是"没有零偏差的实测"。但 `M-LAT-02/phase`
这一档的判据本身就允许 shared-vm、无 RT、非空载（只要记录 load1），于是第一次出现了
真正条件精确的记录（run A / run B 都是 2 万样本、1 kHz、64 B、相位锁定、CPU 4.5/4.8%）。
继续强制写偏差会逼人编一条。

替代规则比原来更严：

- 只有显式 `conditions_exact: true` 才允许 `conditions_delta: []`；
- 八键里不得出现 `未记录` / `unknown` / `n/a`；
- `samples` 必须达到 catalog / variant 的 `samples_min`；
- 一旦有 `blocking` 偏差，`profile_met` 就是 false。

这不是放松，而是把"偏差"从"必须至少一条"改成"要么条件精确、要么每条偏差都写清楚"。

---

## 4. catalog 改了什么

1. **`conditions` 从字符串变成八键对象**（31 项全部）。见 §3.3。
2. **`M-LAT-02` 分五档**（`variants`）：
   - `notify-shared-vm`：50 µs p99 + p99.9 ≤ 500 µs + CPU < 2%（共享机/无 RT）
   - `notify-rt-isolated`：15 µs（隔离核 + SCHED_FIFO + mlockall + C-state 禁用，**未测**）
   - `spin`：3 µs p99 + CPU ≤ 100%（必须声明独占核；原 `M-LAT-07`）
   - `phase`：3 µs p99 + CPU ≤ 15% + `sleep_fraction` ≥ 0.9（周期已知才适用）
   - `hybrid`：诊断档，p99 ≤ 50 µs；**不作为验收档**（CPU 5.4%，不如 phase）

   每档带 `cpu_budget_pct`、`criteria`、`samples_min` 与自己的 `conditions`；2026-12-16 起每档还必须带 `basis`（见 §4.1）。
3. **`M-LAT-07` 合并**：`merged_into = "M-LAT-02#spin"`，保留 id 作为别名，不再单独测量；
   校验器要求它的 3 µs / p99 / us / lower_is_better 与 spin 档完全一致，且不得有记录。
4. **`M-LAT-09` 目标复核 → 已签字**（2026-12-16）：`0.3 µs p99` 改为 `p50 ≤ 0.35 / p99 ≤ 0.5`
   （`criteria` 两项），`target_status = "signed"`，`revision`/`target_review` 保留原委与证据
   （`docs/31 §7 #6`、`docs/19 §6.3.5`）。原来的 0.3 µs 小于本机单次 `clock_gettime` + 跨核
   cache-line 传递，3 次 run 的 p99 0.36–0.41 全部不达标——这是"判据不可能"，不是"实现不达标"。
5. **`stats_note`**：`M-LAT-03/04/08` 的"6000 样本下 p99.9 无意义"扩到 `M-LAT-02`
   （p99.9 只在 ≥ 1 万样本时报告，共享机上与宿主噪声不可区分）与 `M-JIT-01`
   （p99.9 需 ≥ 60 万样本，跨运行不可比）。
6. **CPU 占用成为一等判据**：`measured.cpu_pct` + variant 的 `cpu_budget_pct` +
   `criteria` 里的 `cpu_pct`。只报延迟不报 CPU 的记录会被校验器要求补 `cpu_pct`。
7. **`workload_note`**：`M-LAT-01` 明确写出 definition 的 1 KB 与 W1 的 64 B 是两个口径，
   两者都测、不可直接比较。

### 4.1 2026-12-16：拆档 + "不可能阈值"修订

三处结构性改动，全部由 `docs/31 §11` 与 `docs/48 §7` 的实测支撑：

| 指标 | 改法 | 旧 → 新 | 效果 |
|---|---|---|---|
| `M-LAT-03` | 按**路径**拆四档：`loan-spin`（3 µs）/ `loan-notify`（500 µs）/ `publish-copy`（150 µs，advisory）/ `loan-rt-isolated`（15 µs，provisional） | 三条路径共用一个 15 µs | `loan-spin` 3 条、`loan-notify` 1 条、`publish-copy`（自旋）1 条 FAIL → PASS；`publish-copy`（notify，315.16 µs）仍 FAIL |
| `M-LAT-08` | 按**读者模态**拆两档：`loan-spin`（100 µs）/ `loan-notify`（600 µs） | 115 µs（模型推导，含一个只在自旋+独占核下成立的 15 µs） | 自旋 69.08 保持 PASS；notify 475.94 FAIL → PASS |
| `M-LAT-04` | 目标 40 → **100 µs** | 40 低于单次 1 MiB 拷贝的实测下限（40.4 热 / 48.5 本机） | loan 拷出 73.38、原地读 88.18 FAIL → PASS；publish 143.47 仍 FAIL |

配套的三条**口径约束**（都写进了校验器，不是口头约定）：

1. **`basis` 是必填**：每一档必须有 `basis` + `source` + `gate`，否则 `check_metrics.py` 非零退出。
   阈值不能再是一个光秃秃的数字。
2. **`provisional` 必须显式且可执行**：`provisional: true` 的档必须给出 `provisional_reason` 与
   非空 `missing`；目前只有 `M-LAT-02#notify-rt-isolated` 与 `M-LAT-03#loan-rt-isolated` 两档，
   各写 `["隔离核", "SCHED_FIFO", "mlockall"]`。反过来，**已由实测反推的阈值必须清掉标记**
   （`M-LAT-08` / `M-LAT-09` 已清），否则标记本身会失去意义。
3. **分档指标必须点档**：`catalog_variant` 是必填，且 `target` 必须与那一档逐字段一致。
   没有这一条，"共享机 + 2500 样本"的记录会被静默拿去比 E2 的 15 µs。

**没有放松的地方**：`profile_met` 仍要求 `profile_check` 全 PASS 且无 `blocking` 偏差；
`conditions_exact` 规则不变；`profile-met` 仍是 **1/37**。改完之后 8 条 FAIL 仍在（见 §5）。

---

## 5. 台账现在有什么

### 5.1 数量

| 类别 | 条数 | 说明 |
|---|---:|---|
| measurements | 61 | 7 个指标：`M-LAT-02` 16、`M-LAT-01` 6、`M-LAT-03` 6、`M-JIT-01` 4、`M-LAT-04` 3、`M-LAT-08` 2、`M-LAT-09` 1；其余 23 项各 1 条 UNMEASURED |
| ├ PASS | 29 | 几乎全是"as-measured PASS"（带 blocking 偏差）；2026-12-16 由 FAIL 转来的 6 条见 §4.1 |
| ├ FAIL | 8 | `M-LAT-02` 4 条（sem-grid / Jetson sem-pinned / Jetson phase / Jetson hybrid）、`M-JIT-01` 2 条（RK3588 / Jetson-load19）、`M-LAT-03` 1 条（Publish+notify 315.16）、`M-LAT-04` 1 条（Publish 两次搬移 143.47） |
| └ UNMEASURED | 24 | 23 项未测 + `M-LAT-02#notify-rt-isolated` |
| supporting | 20 | x86 6 条 + Jetson 8 条 + 跨架构 claim 6 条：CRC 吞吐、Loan 平衡点、跨进程 RTT、借用 vs 拷贝、sanitizer、LET 指纹、调度节拍、CDR 吞吐、六模态扫描 |
| ├ PASS | 18 | 跨架构对比 claim（如 ARM 2.2×、Loan 平衡点一致）与验证状态 |
| └ FAIL | 2 | `S-CRC-THR`（0.40–0.42 GB/s）与 `S-E2E-THR-ARM`（0.187 GB/s），均对 docs/19 的 10 GB/s 预算 |
| **合计** | **81** | 校验器逐条检查 |

> 上表与 `python tools/check_measured.py .` 的汇总行一一对应（当前输出：`61 measurements (29 PASS / 8 FAIL / 24 UNMEASURED) + 20 supporting (18 PASS / 2 FAIL / 0 UNMEASURED)`，另 `condition-exact 2`、`profile-met 1/37`）。
> **以校验器输出为准**：台账一变就重跑，再同步本表与 [11 §4.1](11-metrics.md) 的引用句——两处都不该手抄数字。

### 5.2 指标级结论

| 指标 | 记录 | 结论 | 依据 |
|---|---|---|---|
| `M-LAT-01` | 6 | **PASS**（as-measured） | 1 KB / 100 万样本 p99 x86 0.047 µs、Jetson 0.102 µs；64 B / 5 万样本 x86 0.44、RK3588 0.292、Jetson 0.361 µs |
| `M-LAT-02` | 16 | **FAIL**（按档看） | spin PASS（x86 0.52–0.57、Jetson 0.593 µs）；phase FAIL（x86 0.58 达标，Jetson 38.38）；notify-shared FAIL（x86 p99 中位 26.41 但 p99.9 上界 2094；Jetson 绑核 181.75、不绑核 5.09）；notify-rt UNMEASURED；hybrid FAIL（Jetson 197.97） |
| `M-LAT-03` | 6 | **FAIL**（按路径看） | `loan-spin` PASS（0.566 / 0.532 / 0.353 µs vs 3）；`loan-notify` PASS（235.74 vs 500）；`publish-copy`：自旋 76.62 PASS、notify 315.16 **FAIL**（load1 9.6–12.7 主批）；`loan-rt-isolated` UNMEASURED + provisional |
| `M-LAT-04` | 3 | **FAIL**（有一条路径做不到） | `loan` + 拷出 73.38、原地读 88.18 PASS（100）；`publish` 143.47 **FAIL**——这条路径在交付区间里搬两次 1 MiB |
| `M-LAT-08` | 2 | **PASS**（按档看） | 自旋 69.08 vs 100；notify 475.94 vs 600。两者都是 as-measured；p99.9 的 ~421 ms 宿主 stall 只作观测 |
| `M-JIT-01` | 4 | **FAIL** | x86 0.59 µs、Jetson 轻载 2.55 µs 达标；RK3588 35.6 µs、Jetson load19 60.8 µs 不达标 |
| `M-LAT-09` | 1 | **PASS** | p99 0.36 ≤ 0.5、p50（最差一轮）0.35 ≤ 0.35；eventfd 路径未测 |
| 其余 23 项 | 23 | **UNMEASURED** | 每条都有 `missing`：缺测试、缺条件、缺被测量 |
| `M-LAT-07` | 0 | **MERGED** | → `M-LAT-02#spin` |

### 5.3 supporting：不进 catalog 但真跑过的数

| id | 结论 | 数字 | 支撑谁 |
|---|---|---|---|
| `S-CRC-THR` | **FAIL** | x86 0.396–0.424 GB/s、Jetson 0.214 GB/s（64 B，README）vs 10 GB/s 预算 | 判 `M-LAT-08` 的可行性 |
| `S-LOAN` | PASS | 1 KB 0.17×（慢 6 倍）、64 KB 25.9×、1 MB 738×；平衡点 (1 KB, 64 KB] | `M-LAT-03` / `M-LAT-04` |
| `S-SHM-RTT` | PASS | 20 000 轮 p50 0.85 / p99 1.16 µs，torn=0 | `M-LAT-02` 的链路前提 |
| `S-BORROW` | PASS | 1 MB：45 µs vs 112 µs（2.48×） | `M-LAT-04` |
| `S-SANITIZER` | PASS | 48/48 测试，ASan/UBSan/LSan/TSan 报告 0 | 验证状态（非性能） |
| `S-LET` | PASS | x86 与 aarch64 指纹相同 `0x9ba5f7c9073750b9` | `M-DET-01` 的强证据 |
| `S-SHM-RTT-ARM` | PASS | Jetson 自旋往返 p99 2.56 µs（x86 1.16 µs，2.2×），torn=0 | `M-LAT-02` 的链路前提 |
| `S-SCHED-TICK-ARM` | PASS | Jetson 调度节拍 999.971 Hz（x86 999.96 Hz） | `M-JIT-02` 的前提 |
| `S-E2E-THR-ARM` | **FAIL** | Jetson 0.187 GB/s（1 KB）vs 10 GB/s 预算（53×） | 判 `M-LAT-08` 的可行性 |
| `S-BORROW-ARM` | PASS | Jetson 1 MB：36.97 µs vs 82.55 µs（2.24×） | `M-LAT-04` |
| `S-METRICS-REC-ARM` | PASS | Jetson `Record` 6.18 ns（x86 6.08 ns） | `M-RES-01` 的旁证 |
| `S-CDR-ARM` | PASS | Jetson 1 KB 编解码 8.58 / 9.17 GB/s（x86 7.56 / 9.0） | 网关侧参考 |
| `S-LOAN-ARM` | PASS | Jetson 1 MB 402×、64 KB 9.1×、1 KB 0.32×；平衡点仍在 1–64 KB | `M-LAT-03` / `M-LAT-04` |
| `S-LVIS-SWEEP-ARM` | PASS | Jetson 六模态 14 组：spin 0.56–0.59 µs 稳定；sem/hybrid/phase 的 p99 由绑核与负载决定 | `M-LAT-02` |

> ARM 的 6 条跨架构 supporting 用 `kind=claim`，不是 `kind=doc`：README §7.1 的 x86 数字是
> **实测基线**，不是目标值。用 x86 值当阈值会把"ARM 比 x86 慢"误记成 FAIL；claim 只断言
> 可被数据验证的跨架构事实（如"仍远低于 15 µs""平衡点仍在 1–64 KB"）。

---

## 6. 校验器加了什么

[`tools/check_measured.py`](../tools/check_measured.py) 从 schema 1 的 6 条检查扩到下面这些。
失败即非零退出；**没有为了通过而放松的检查**：

> catalog 侧同时由 [`tools/check_metrics.py`](../tools/check_metrics.py) 校验：31 项
> `conditions` 必须是八键对象、`variants` 必须有 target/stat/unit/direction/samples_min/
> conditions、`criteria` 的 stat/bound/direction 必须齐全。两份文件的条件字段第一次
> 由同一个键集合约束。

1. 顶层 `schema == 2`；`measurements` / `supporting` 必须是数组。
2. 每条记录必须有 `run_id` / `id` / `statement` / `target` / `measured` /
   `conditions` / `verdict` / `evidence`；`run_id` 全局唯一。
3. `verdict` 只能是 `PASS` / `FAIL` / `UNMEASURED`；PASS/FAIL 由 `target vs measured`
   重新计算，方向不一致直接报错。
4. `measured` 必须给出 target.stat 对应的字段（`p99.9` → `p99_9`），且
   `measured.value` 必须等于它；`unit` 必须与 target 一致；`stat` 必须一致。
5. `conditions` 必须是对象，八键全非空；UNMEASURED 的 `scope` 必须是 `required`，
   PASS/FAIL 必须是 `actual`。
6. `conditions_delta` 每条必须是五字段对象，`field` 必须在条件键/白名单里，
   `severity` 只能是 `blocking` / `context`；空列表只在 `conditions_exact=true` 时允许，
   且此时八键不得出现 `未记录` / `unknown` / `n/a`。
7. `measured.samples` 与 `conditions.samples` 同时为整数时必须相等；
   低于 catalog / variant 的 `samples_min` 时必须有一条 `field=samples` 的偏差。
8. 分档指标必须给 `profile_check`：stats 集合与 catalog `criteria` 完全一致，
   `bound` / `direction` 一致，`measured` 与 `measured.*` 一致，逐项 verdict 与 `met`
   全部重算；CPU 超过 `cpu_budget_pct` 时必须有 `field=cpu_pct` 的偏差。
9. `evidence` 的 `producer` / `reproduce` / `source` 都非空，`source` 里的文件路径必须存在。
10. `target.value/unit/stat/direction` 必须与 catalog（或 variant）逐字段一致；
    `catalog_variant` 必须存在；`target.source` 必须以 `metrics/catalog.json#` 开头、
    包含指标 id，并在分档时指向 `/variants/<variant>`。
11. 每条 catalog 指标都必须被覆盖（有记录，或被 `merged_into` 合并）；
    merged 条目不得有自己的记录，且目标值必须与合并目标的 variant 一致。
12. supporting 的 `id` 必须 `S-*`，`target.kind` 只能是 `doc` / `claim`；
    claim 必须有 `verdict_reason`；`informs` 里的 id 必须存在。
13. 汇总输出：每条指标的状态、**每个带 `variants` 的指标的每档状态**（`M-LAT-02` / `M-LAT-03` / `M-LAT-08`）、
    `profile_met` 计数、"PASS 但 profile 不成立"与"PASS 但在 provisional 目标上"的 `WARN` 列表。
14. **分档指标必须点档**（2026-12-16）：指标有 `variants` 时 `catalog_variant` 必填——
    没有这一条，一条"共享机 + 2500 样本"的记录会被静默拿去比 E2 档的 15 µs。
15. **阈值必须带依据**（2026-12-16，`check_metrics.py`）：每档必须有 `basis` + `source` + `gate`；
    `provisional: true` 的档必须同时有 `provisional_reason` 与非空 `missing`；
    `provisional` 必须是布尔；`cpu_budget_pct` 必须是正数。
16. **provisional 上的 PASS 必须可见**（2026-12-16）：在 `provisional: true` 的档上拿到 PASS 时打
    `WARN ... do not quote it`；顶层 `provisional` 缺 `provisional_reason` 直接报错。
17. 每条新检查都用一次故意破坏验证过：删掉某档的 `basis` → 报错；删掉 `missing` → 报错；
    删掉一条 `M-LAT-08` 记录的 `catalog_variant` → 报错；在 `spin` 档上伪造 `provisional` 再跑 →
    出现 `provisional target` 的 `WARN`。**没有一条检查因为挡路被删掉或放宽。**

> 唯一一处规则语义变化是 §3.4 的 `conditions_exact`。它替代了"至少一条偏差"的硬规则，
> 但增加了"八键必须具体 + samples 达标 + 有 blocking 偏差则 profile_met=false"三条硬检查。

---

## 7. 现在能回答"这个项目到底达没达标"吗？

**能回答"哪些指标测过、测出来多少、离目标差多少、缺什么"；不能回答"已经达标"。**

已经能下的结论（都带条件）：

- 进程内 1 KB：p99 **0.047 µs**（100 万样本，x86）与 **0.102 µs**（100 万样本，Jetson），
  目标 1.5 µs——**数值上大幅达标**；x86 那条 kernel/load/isolation 没记录，ARM 那条
  governor/load 不满足 catalog，两条都不能当"catalog 条件已满足"。
- 进程内 64 B：x86 **0.44 µs**、RK3588 0.292 µs（被 291 ns 时钟量化）、Jetson **0.361 µs**，
  目标 1.5 µs——三台都过，但载荷/样本/隔离条件与 catalog 不一致。
- 跨进程 64 B、相位锁定（x86）：p99 **0.58 µs**、CPU **4.5–4.8%**，两次独立 run 一致，
  其**唯一 `profile_met` 的那条记录**是 run B（run A 的 p99.9 1567.9 µs 超过 10 µs 档，
  所以 `profile-met` 计数是 1/37 而不是 2）；但 Jetson 同配置 5 轮 p99 为 1.62 / 8.66 / 38.38 /
  79.14 / 1836.69 µs（中位 38.38），**phase 整档在 ARM 上 FAIL**，且它只对"周期已知"的通道成立。
- 跨进程 64 B、纯自旋：x86 p99 **0.52–0.57 µs**、Jetson **0.593 µs**，CPU 99.9–100%——
  数值过 3 µs，但前提是独占核；读者核上多一个忙线程 p99 涨到 2240 µs（4300×），
  当前共享 KVM/只 pin 未隔离的 Jetson **都不满足**这个前提。
- 跨进程 64 B、通知唤醒：x86 11 次 run 的 p99 中位数 26.41 µs（过 50 µs 档），但 p99.9 上界
  2094 µs（不过 500 µs 档），且 1/11 的 p99 超过 50 µs；Jetson 绑核 181.75 µs FAIL、
  不绑核 5.09 µs PASS（仅 3000 样本）——**02-N 档整体不成立**。
- 跨进程 64 B、catalog 原始 RT 档（15 µs）：**从未测过**，`provisional` 保留在该档上，
  `missing` = 隔离核 / SCHED_FIFO / mlockall。
- 4 KB @ 10 kHz jitter：x86 0.59 µs、Jetson 轻载 2.55 µs 过 20 µs；RK3588 35.6 µs、
  Jetson load19 60.8 µs 不过——**平台/负载决定结论**，不能只报最好那次。
- 跨进程 64 B、唤醒延迟（`M-LAT-09`）：p99 **0.36 µs**、p50（最差一轮）**0.35 µs**，
  过 2026-12-16 落地的 `p50 ≤ 0.35 / p99 ≤ 0.5` 分位数口径；旧口径 0.3 µs 的 p99 3 次全不过，
  因为 0.3 µs 小于本机单次 `clock_gettime`（64–68 ns）+ 跨核 cache-line 传递。**eventfd 路径仍未测。**
- 跨进程 1 MB 的 `L_vis`（`M-LAT-03`，2026-12-16 拆档后）：
  `loan-spin` p99 **0.566 / 0.532 / 0.353 µs**（3 条记录，均 vs 3 µs）；
  `loan-notify` p99 **235.74 µs**（5 轮 231.06–244.75，vs 500 µs）；
  `publish-copy` 自旋 **76.62 µs** 过、notify **315.16 µs** 不过（vs 150 µs，advisory，
  且那一批 load1 9.6–12.7）。**1 MB 的 15 µs 只在零拷贝 + 自旋下成立**，这条结论现在写在三档里。
- 跨进程 1 MB 的 `L_full`（`M-LAT-04`）：`loan` + 拷出 **73.38 µs**、原地读 **88.18 µs** 过 100 µs；
  `publish`（交付区间里搬两次 1 MiB）**143.47 µs** 不过——它量的是内存带宽，不是中间件。
- 跨进程 1 MB 含校验（`M-LAT-08`）：自旋 **69.08 µs** 过 100 µs、notify **475.94 µs** 过 600 µs，
  前提是硬件 4 路 CRC（25.26 GB/s）；查表实现的 2570 / 4677.89 µs 不得再当验收数字。

**不能下的结论**：

- "31 项指标达标" / "M-LAT-02 达标" / "跨进程延迟 0.58 µs"（后者只是 x86 phase 档、共享机、
  周期已知通道的典型值；p99.9 可到 1.5 ms、max 到 3.6 ms；ARM 同配置 p99 中位 38.38 µs）。
- "跨进程 1 MB 15 µs"（不带任何限定语的版本）：`loan-spin` 0.57 µs 与 `publish-copy` 76.62 µs
  差 134×，两个数字必须各自带路径与读者模态；只说"15 µs 达标"等于把拷贝路径藏起来。
- "1 MB 含校验 115 µs"：115 µs 是按"15 µs L_vis + 100 µs CRC"推的模型值，notify 路径上不可能
  （睡 100 ms 后 1 MiB 离开 cache，冷读 ~4.7 GB/s）；已按读者模态拆成 100 / 600 µs。
- "确定性 / 长稳 / 故障恢复 / 吞吐 / 资源"：对应 23 项全是 UNMEASURED。

**要让答案变成"达标"，至少还缺**：

1. E2 测台（isolcpus + nohz_full + SCHED_FIFO + mlockall + C-state 禁用）上的
   `M-LAT-02` / `M-LAT-03` 两个 15 µs RT 档，以及 `M-JIT-02/03`；
2. W2 的 1 MB 三个用例在 **E2 条件**下重测（现在是 shared-vm、2500 样本、load1 0.05–12.7 的
   as-measured；publish 路径的 143.47 / 315.16 仍 FAIL）；
3. W4 / W5 的端到端、确定性回放、8 h/72 h 长稳、故障注入矩阵；
4. `perf stat` 的 cycles / LLC miss（`M-RES-01/02`）；
5. 与 iceoryx2 / ROS 2 的同机对照（`M-CMP-01` 与 05/06 的对照列）。

---

## 8. 口径债务与未决问题

1. **`M-LAT-01` 的 1 KB vs 64 B**：catalog `definition` 与 W1 负载表冲突；已在
   `workload_note` 写明"两者都测、不可直接比"，但没有改目标值（需要 owner 决定以哪个为准）。
2. **两个 15 µs RT 档仍未验证**：`M-LAT-02#notify-rt-isolated` 与 `M-LAT-03#loan-rt-isolated`
   都带 `provisional: true` + `missing`（隔离核 / SCHED_FIFO / mlockall）；共享机的 50 / 500 µs
   不能替代。这是两条指标保留 `provisional` 的唯一理由。
3. **p99.9 在共享机上不可复现**：`M-LAT-02/phase` 两次 run 差 1300×、`M-JIT-01` Jetson
   差 24×。台账保留 p99.9 作为观测值，但不把它当门禁（`M-LAT-02/phase` 的 criteria 不含
   p99.9；`M-JIT-01` 的目标就是 p99.9，只能按平台分档看）。
4. **`M-LAT-09` 已签字（2026-12-16）**：0.3 µs 比本机单次 `clock_gettime` + 跨核 cache-line
   传递还小，改为 `p50 ≤ 0.35 / p99 ≤ 0.5` 的分位数口径。**遗留**：p50 的 measured 取 3 次 run
   的上界 0.35（记录里原本只有 `range.p50 = [0.25, 0.35]`，没有逐 run 的 p50）；eventfd 路径
   仍未测，引用本项时必须带上这两句。
5. **`M-LAT-08` 的预算依赖 CRC 实现**：目标已按读者模态拆开（100 / 600 µs），但 **100 µs 只在
   硬件多路 CRC 下成立**（4 路 31.88 GB/s；单链 9.4–10.7 GB/s 压线；查表 0.44 GB/s 差 20–40×）。
   验收时必须看实现分支，不看"有硬件 CRC"这个字样；aarch64 的 `crc32cd` 多路没有测。
6. **三台机器都不空闲**：所有绝对值都是"普通脏条件"下的上界；`load1` 已逐条记录，
   但没有一条是空载。跨机器/跨天的比较只能在同一次运行内做。
7. **文档旧计数（已修，保留记录）**：[11 §4.1](11-metrics.md)（"12 条 / 28 项未测"）与根
   [README](../README.md) §7.1（"6 条"）曾是 schema 1 时代的说法，与本目录不一致；
   schema 2 落地时只改了 `metrics/` 与本文，2026-12-15 晚才把这两处改成**指向校验器输出**
   （`python tools/check_measured.py .`），并把本文定为口径的唯一来源。
   保留这条是因为它记录的是**失败模式**：记录数、指标态、测试数三类计数各自独立演化，
   任何一处手抄都会在下一次记录入库时过期。
8. **跨架构数字不是达标判据**：Jetson 的 1 KB 进程内 0.102 µs（x86 的 2.17×）、自旋往返
   2.56 µs（2.21×）、phase 38.38 µs（x86 的 66×）都只是"同一口径下的跨架构对照"。
   README §7.1 的 x86 值是**实测基线**，不是目标值；supporting 里用 `kind=claim` 记录
   对比事实，不能把"ARM 比 x86 慢"记成 FAIL。
9. **Jetson 批次的元数据**：顶层 `aarch64_jetson_batch`（load 历史、`/dev/shm` 快照、
   污染声明、`not_measured`）不属于 schema 2 的记录字段，校验器**不校验**它。它记录的是
   19:52–20:07 的性能批次；[33 aarch64 全量验证](33-arm-verification.md) 记录的是同机
   19:43–19:47 的功能全量（47/48），两者不是同一批。任何引用必须先看该批次的 `load`
   与并发进程声明。
10. **拆档只解决"判据"，不解决"没测"**：2026-12-16 的修订让 6 条记录从 FAIL 变 PASS，
    但指标级 UNMEASURED 仍然是 **23 项**——它们缺的是测量。反过来，两条新设的路径档
    （`M-LAT-03/publish-copy` 的 315.16、`M-LAT-04` 的 143.47）**仍然 FAIL**，
    它们量的是"把拷贝留在交付路径里"的代价，不该被当成回归，也不该被当成能通过的判据。

---

## 9. 复现与维护

```bash
# 校验（都必须通过）
python tools/check_measured.py .
python tools/check_metrics.py .
python tools/check_docs.py .

# 看 catalog 摘要
python tools/check_metrics.py --summary

# 主要测量工具（Linux）
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/lvis_inproc                  # M-LAT-01，1 KB，100 万样本
./build/lvis_sweep --plan final      # M-LAT-02 六模态 / 2 万样本
./build/lvis_sweep --plan grid       # 4 间隔 × 4 模态 × 3 绑核
./build/lvis_sweep --plan extras     # 进程内对照 / timer 底噪 / RT 尝试
ctest --test-dir build -R 'shm_rtt_test|e2e_test|loan_test|let_test' -V
```

新增一条记录的流程：

1. 先确认指标在 catalog 里有 `id`、`target`、`conditions`、`samples_min`；
   分档指标还要有 `variant` 与 `criteria`。
2. 写 `run_id`（`<id>/<平台>-<配置>`）、`statement`、`target`、`measured`（分位数 +
   `samples` + `cpu_pct`）、八键 `conditions`、`conditions_delta`。
3. 跑 `python tools/check_measured.py .`；报错就改记录，**不要改校验器放行**。
4. 如果这条记录改变了一个指标的结论，同步更新 `metrics/README.md` 与本文的计数；
   文档里的数字必须能追到 `run_id`。

---

## 10. 附：完整记录

完整的一条记录（含 `profile_check` 与 `conditions_exact`）见
[`metrics/README.md` §1](../metrics/README.md)。字段规则、verdict 与 `profile_met`
的区别、`conditions_exact` 的适用条件都在该文件 §2 与本文 §3。
