# metrics：目标值、判据与实测台账

> 平台：Linux（x86-64 / aarch64）。验证状态：台账 schema 2（2026-12-15 起）。最后同步：2026-12-15。

本目录只有两份 JSON，没有第二套数字来源：

| 文件 | 是什么 | 不是什么 |
|---|---|---|
| [`catalog.json`](catalog.json) | 31 项指标的**目标值 + 判据 + 结构化 `conditions`**；`M-LAT-02` 按读者模态分档（`variants`），`provisional` 标记表示目标尚未由实测反推 | 不是实测结果；标了 `provisional` 的数字不得对外引用 |
| [`measured.json`](measured.json) | **实测台账**（schema 2）：每条带 `target` / `measured` / 八键 `conditions` / `conditions_delta` / `verdict` / `evidence` | 不是目标值；有 `blocking` 偏差的条目只能当 "as-measured" 参考 |

两份文件的口径说明见 [22 指标台账](../docs/22-metrics-ledger.md)；`M-LAT-02` 的分档依据见
[20 延迟判据](../docs/20-latency-criteria.md)。校验命令（都必须通过）：

```bash
python tools/check_measured.py .   # schema、字段、verdict 方向、conditions、覆盖
python tools/check_metrics.py .    # catalog 自身、文档引用、目标值表格
python tools/check_docs.py .       # 链接、表格、代码围栏
```

## 1. 一条记录长什么样

```json
{
  "run_id": "M-LAT-02/x86-phase-runA",
  "id": "M-LAT-02",
  "catalog_variant": "phase",
  "statement": "跨进程 64 B、1 kHz 的 L_vis p99，读者相位锁定（run A）",
  "target": {
    "kind": "catalog",
    "value": 3,
    "unit": "us",
    "stat": "p99",
    "direction": "lower_is_better",
    "source": "metrics/catalog.json#M-LAT-02/variants/phase"
  },
  "measured": {
    "stat": "p99",
    "value": 0.58,
    "unit": "us",
    "p50": 0.41,
    "p99": 0.58,
    "p99_9": 1567.9,
    "max": 3598.0,
    "samples": 20000,
    "cpu_pct": 4.5,
    "sleep_fraction": 1.0,
    "aggregate": "single-run（2 万样本）"
  },
  "conditions_scope": "actual",
  "conditions": {
    "arch": "x86_64",
    "cpu": "Intel Xeon w7-2495X KVM guest / 16 vCPU；发布者 taskset cpu4、读者 taskset cpu5",
    "kernel": "7.0.0-42-generic（PREEMPT_DYNAMIC）",
    "load": "load1 4.33（同机其他 agent 在编译）",
    "isolation": "shared-vm：未隔离核、未关 SMT、未 mlockall",
    "rt_priority": "none：SCHED_FIFO 返回 EPERM（RLIMIT_RTPRIO=0）",
    "modality": "phase（睡到预计到达前，再自旋；budget=200 µs，slack=默认 50 µs）",
    "samples": 20000
  },
  "conditions_delta": [],
  "conditions_exact": true,
  "profile_check": {
    "met": true,
    "checks": [
      {"stat": "p99", "bound": 3, "direction": "lower_is_better", "measured": 0.58, "verdict": "PASS"},
      {"stat": "cpu_pct", "bound": 15, "direction": "lower_is_better", "measured": 4.5, "verdict": "PASS"},
      {"stat": "sleep_fraction", "bound": 0.9, "direction": "higher_is_better", "measured": 1.0, "verdict": "PASS"}
    ]
  },
  "verdict": "PASS",
  "evidence": {
    "producer": "tests/lvis_sweep.cc --plan final（run A, phase/diff/1ms b=200）",
    "reproduce": "./build/lvis_sweep --plan final",
    "source": "docs/20-latency-criteria.md §5.1/§5.5"
  },
  "notes": "p99 两次独立 run 都是 0.58 µs，但 p99.9 差 1300×；02-P 不设 p99.9 判据，对外引用必须同时给 p99.9 与 max。"
}
```

## 2. 字段规则

| 字段 | 必填 | 规则 |
|---|---|---|
| `run_id` | 是 | 全局唯一；前缀必须是 `id`（测量）或 `S-*`（supporting） |
| `id` | 是 | 测量必须在 `catalog.json` 里；supporting 用 `S-*` 且不进 catalog |
| `catalog_variant` | 否 | 仅 `M-LAT-02`：`notify-shared-vm` / `notify-rt-isolated` / `spin` / `phase` / `hybrid` |
| `statement` | 是 | 测的是什么；必须含载荷、拓扑、统计量 |
| `target` | 是 | `{kind, value, unit, stat, direction, source}`；`value/unit/stat/direction` 必须与 catalog（或 variant）逐字段一致 |
| `measured` | 是 | PASS/FAIL 为对象，至少含 `value`、target.stat 对应的分位字段（`p99.9` → `p99_9`）、`samples`（未知则 `null` + `samples_note`）；UNMEASURED 必须为 `null` |
| `conditions` | 是 | 八键全非空：`arch` / `cpu` / `kernel` / `load` / `isolation` / `rt_priority` / `modality` / `samples` |
| `conditions_scope` | 是 | `actual`（真实条件）或 `required`（UNMEASURED 要求什么条件） |
| `conditions_delta` | PASS/FAIL 必填 | `[{field, required, actual, impact, severity}]`；`severity` ∈ `blocking` / `context`；为空时必须显式 `conditions_exact: true` |
| `profile_check` | 分档指标必填 | 覆盖率 catalog 的 `criteria`；`met` 由校验器重算；CPU 作为一等判据 |
| `missing` | UNMEASURED 必填 | 缺哪些条件/测试才能测；每条非空 |
| `verdict` | 是 | 只能是 `PASS` / `FAIL` / `UNMEASURED`；PASS/FAIL 由 `target vs measured` 重算 |
| `evidence` | 是 | `producer`（哪个测试）、`reproduce`（可复现命令）、`source`（文档段落，路径必须存在） |

**`verdict` 与 `profile_met` 是两件事**：`verdict` 只回答"这个数有没有过 catalog 目标"；
`profile_met` 回答"整档判据（p99 + p99.9 + CPU + sleep_fraction）以及 catalog 条件是否都成立"。
一条 `PASS` 可以有 `blocking` 偏差——例如"共享机上 PASS、但没有隔离核"，这时它只是
"as-measured PASS"，不能用来宣称 catalog 达标。校验器会把这类记录打成 `WARN`。

**为什么允许 `conditions_delta: []`**：schema 1 规定"至少一条偏差"，但 `M-LAT-02/phase`
的共享机判据本身就允许 shared-vm / 无 RT / 非空载，第一次出现了真正条件精确的记录。
继续强制写偏差会逼人造假。替代规则更严：只有显式 `conditions_exact: true` 才允许为空，
且八键里不得出现 `未记录` / `unknown` / `n/a`，`samples` 必须达到 catalog 下限。

## 3. 当前状态（2026-12-16，延迟指标拆档后）

- **31 项指标全部有台账行**：3 PASS（`M-LAT-01`、`M-LAT-08`、`M-LAT-09`）、
  4 FAIL（`M-LAT-02`、`M-LAT-03`、`M-LAT-04`、`M-JIT-01`）、23 UNMEASURED、
  1 合并（`M-LAT-07` → `M-LAT-02#spin`）。
- **81 条记录**：61 条测量（29 PASS / 8 FAIL / 24 UNMEASURED）+ 20 条 supporting
  （18 PASS / 2 FAIL）。supporting 是不进 catalog 但真跑过的对照：CRC 吞吐（x86/ARM）、
  Loan 盈亏平衡、跨进程自旋往返、借用 vs 拷贝、sanitizer、LET 指纹、调度节拍、CDR 吞吐等。
- **37 条 PASS/FAIL 测量里，只有 2 条 `conditions_exact`**（`M-LAT-02/phase` 的 x86 run A / run B），
  `profile_met` 只有 **1/37**。其余都有 `blocking` 偏差（隔离/RT/负载/样本），只能当 as-measured 参考。
- **`M-LAT-02` 按档**：
  - `spin` PASS（x86 0.52–0.57 µs、Jetson 0.593 µs；前提都是读者独占一核）；
  - `phase` **FAIL**：x86 两条 0.58 µs 达标且 `conditions_exact`，但 Jetson 5 轮 p99 为
    1.62 / 8.66 / 38.38 / 79.14 / 1836.69 µs，中位 38.38 µs > 3 µs——相位锁定在 ARM 共享机上
    一旦被抢就整段崩，不能算达标；
  - `notify-shared-vm` **FAIL**：x86 p99 中位 26.41 ≤ 50 但 p99.9 上界 2094 > 500；
    Jetson 绑核 181.75 µs FAIL、不绑核 5.09 µs PASS（3000 样本，精度不足）；
  - `notify-rt-isolated` **UNMEASURED + provisional**（缺隔离核 / SCHED_FIFO / mlockall，见 `missing`）；
  - `hybrid` FAIL（诊断档：x86 18.19 µs PASS，Jetson 197.97 µs FAIL）。
- **`M-LAT-03` 按路径**（2026-12-16 拆档）：
  - `loan-spin` PASS：0.566（10 Hz 5 轮）/ 0.532（kLatest）/ 0.353（1 kHz）µs，目标 3 µs；
  - `loan-notify` PASS：235.74 µs（5 轮 231.06–244.75，目标 500 µs）；
  - `publish-copy` **FAIL**：自旋 76.62 µs 过 150 µs（advisory），notify 315.16 µs 不过
    （load1 9.6–12.7 的主批）；
  - `loan-rt-isolated` **UNMEASURED + provisional**（15 µs，缺同样的三样）。
- **`M-LAT-04` 按路径**：`loan` + 拷出 73.38 µs、原地读 88.18 µs 过 100 µs；
  `publish` 143.47 µs **FAIL**（交付区间里搬两次 1 MiB，量的是内存带宽）。
- **`M-LAT-08` 按读者模态**：自旋 69.08 µs 过 100 µs、notify 475.94 µs 过 600 µs；
  两者都要求硬件多路 CRC（4 路 31.88 GB/s / 默认自动 25.26 GB/s）。
- **`M-LAT-09` PASS**（2026-12-16 签字）：p99 0.36 µs、p50（最差一轮）0.35 µs，
  过新口径 `p50 ≤ 0.35 / p99 ≤ 0.5`；旧口径 0.3 µs 的 p99 3 次全不过。eventfd 路径仍未测。
- **`M-JIT-01` FAIL**：x86 0.59 µs、Jetson 轻载 2.55 µs 达标；RK3588 35.6 µs、Jetson
  load19 60.8 µs 不达标。同一台机器两次差 24 倍，说明这个数由负载决定。
- **`M-LAT-01` 的 ARM 对照**：Jetson 1 KB / 100 万样本 p99 **0.102 µs**（5 轮 0.101–0.102），
  x86 同口径 0.047 µs → ARM 2.17×。这是台账里第一条同时满足"1 KB + 100 万样本"的 ARM 记录。
- **未测的 23 项**都在台账里标了 `UNMEASURED` + `missing`（缺什么条件、用哪个测试补），
  不再只写"没有实测"。

> **一句话结论**：台账现在能回答"哪些指标测过、测出来的数是多少、离目标差多少、缺什么"；
> **不能**回答"项目已经达标"——31 项里 23 项未测；已测的 8 项里只有 `M-LAT-01/08/09` 在数值上过，
> 且没有一项是在 catalog 声明的 RT/隔离核条件下验证的（唯一 `profile_met` 的是 x86 `M-LAT-02/phase`
> 的一条记录，但 phase 整档在 Jetson 上 FAIL，且只适用于周期已知的通道）。

## 4. 口径债务（引用数字前必须知道）

1. **`M-LAT-01` 的载荷口径自相矛盾**：catalog `definition` 写 1 KB，W1 负载表写 64 B。
   两条都测了：1 KB / 100 万样本 p99 0.047 µs，64 B / 5 万样本 p99 0.44 µs（x86）。
   不可直接比较（见 catalog `workload_note`）。
2. **两个 15 µs RT 档仍未验证**：`M-LAT-02#notify-rt-isolated` 与 `M-LAT-03#loan-rt-isolated`
   都带 `provisional` + `missing`；共享机的 50 / 500 µs 是另一档，不能替代。
3. **共享机上 p99.9 不可复现**：同一配置两次 run 可差 1300×（`M-LAT-02/phase`），
   24×（`M-JIT-01` Jetson）。任何 p99.9 必须同时给 p99、CPU%、load1 与样本数。
4. **`M-LAT-08` 的预算依赖 CRC 实现**：100 µs（自旋）只在硬件多路 CRC 下成立
   （4 路 31.88 GB/s；单链 9.4–10.7 GB/s 压线；查表 0.44 GB/s 差 20–40×）。
   notify 档的 600 µs 由"10 Hz 深睡唤醒 + 冷读 1 MiB"决定，与 CRC 实现无关。
5. **三台机器都不空闲**：x86 load1 4.6–8.2、RK3588 2–5、Jetson 1.4–19。所有绝对值都是
   "普通脏条件"下的上界；相对比较仍有效（同进程、同一时刻）。
6. **文档里的旧计数**：`docs/11 §4.1` 与根 `README` §7.1 已在 2026-12-15/16 改成指向校验器输出；
   如果它们再次漂移，以本目录与校验器输出为准。


## 5. 数字纪律

- 文档里出现的性能数字必须能追到 `measured.json`（`run_id`）、`catalog.json`（目标）、
  `supporting`（非指标实测）或某个具名测试（`tests/*.cc`、`bench/*.cc`）的输出；
  追不到的一律写"未实测"。
- **不许为了让校验通过而放松校验**：`tools/check_measured.py` 只能加检查。新增指标时先改
  `catalog.json`（目标 + 判据 + `conditions` + `samples_min`），再写记录，最后跑三个校验器。
- 失败/超时/丢帧必须计数并报告，不得从样本中剔除；`MIN` 或中位数聚合不能替代失败计数。
