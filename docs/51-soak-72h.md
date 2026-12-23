# 51 · 72 小时长稳（当前只有 30 min）

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-22。
>
> 边界：RK3588 上 **30 min soak PASS** 有完整数据（[37](37-rk3588-soak.md)）。
> 2026-12-15 那次 72 h 长跑的历史记录仍保留在下文。
> **2026-12-22 11:54:12 +08:00** 在 RK3588 重新脱离会话启动
> `/tmp/keel-s72/build/soak_test --minutes 4320 --readers 4`（pid 1307627）。
> **13:35:35 +08:00** 按要求停掉，已跑 1.69 h。停前窗口速率 10000.0/s，`torn=0`、`evicted=0`，RSS 2716 kB。
> 未满 72 h，不得把 M-ROB-04 改 PASS。
> 8 h / 168 h 仍未跑过，30 min 也不能外推 72 h。

---

## 1. 这项要回答什么

1. 连续跑 72 h（发版前 168 h）时，五条内部不变量是否仍成立：内存不单调增长、fd 不增长、
   计数器守恒、无撕裂、看门狗不丢窗口？
2. 外部漂移是否在判据内：RSS 后 24 h 相对前 24 h 增长 < 1%、延迟 p99 首尾差 < 5%、
   丢弃率无上升趋势、deadline miss 不聚集（[10 §4.2](10-verification.md)）？
3. 哪条不变量会**先**崩？[37 §9.2](37-rk3588-soak.md) 的预测是 **watchdog 先崩**：
   它是五条里唯一带墙钟预算（200 ms）的，30 min 里最坏单步 5.83 ms，余量 34×；
   72 h 把 `Check()` 样本放大 144 倍，极值尾巴会更长。
4. 速率下降是不是比不变量更早出现？[37 §9.3](37-rk3588-soak.md) 发现 30 min 里
   真正先动的是“窗口速率”（最低 9734.3/s，−2.66%），而它**不在**五条判据里。

---

## 2. 现在有什么真实数据

### 2.1 RK3588 30 min：PASS（有完整数据）

| 项 | 结果 | 来源 |
|---|---|---|
| 时长 / 样本 | **1800.00 s**，180 个 10 s 采样点，0 次违规打印 | [37 §1](37-rk3588-soak.md) |
| 吞吐 | 17,985,325 帧；全程 **9991.8/s**，最后窗口 **10000.0/s** | [37 §5](37-rk3588-soak.md) |
| 内存 | 2.5 MB → 2.5 MB，**+0 B**（限额 2,614,158 B），0.00 MB/h | [37 §5](37-rk3588-soak.md) |
| 句柄 | 9 → 9；外部 `/proc/<pid>/fd` 8 → 8 | [37 §5](37-rk3588-soak.md) |
| 计数器 | `published − frames = +1`（限额 64），0 次停滞/回绕 | [37 §5](37-rk3588-soak.md) |
| 撕裂 | `torn=0`、`evicted=0`、`bad=0`、`nonmono=0`；4 读者共 7194 万次读 | [37 §5](37-rk3588-soak.md) |
| 看门狗 | 179,998 次 `Check()`，**0 missed windows**，全程 `kOk` | [37 §5](37-rk3588-soak.md) |
| 温度 / 频率 | 峰值 **76.7 °C**；大核 99.1–99.6% 时间在 2.304 GHz；降频 0 次 | [37 §7](37-rk3588-soak.md) |
| 外部噪声 | 板子不独占：qcar 常驻 ~0.85 核；t≈18–20 min 另有编译风暴，`load1=14.98`、CPU 100% | [37 §8.3](37-rk3588-soak.md) |
| 风暴代价 | 少发 14,675 帧（=1.468 s，0.0815%）；最差 10 s 窗口 9734.3/s（−2.66%）；56 次重对齐 | [37 §9.3](37-rk3588-soak.md) |

**反例对照**（证明判据不是空转）：`soak_test --minutes 2 --readers 4 --leak` 在
`t=70 s` 报内存违规，`+6,373,376 B`、`190.27 MB/h`，只有 `memory=FAIL`，其余四条仍
`OK`（[37 §8.1](37-rk3588-soak.md)）。

### 2.2 72 h：**已在跑**（更正：原先写的「从未启动」是错的）

`/tmp/keel-s72/build/soak_test --minutes 4320 --readers 4`，pid **3698211**（wrapper 3698209，
两者 PPID=1 已脱离会话），**2026-12-15 20:34:34 +08:00** 启动，预期 **2026-12-18 20:34** 结束。
即上一次「被打死」的那次运行，**agent 死了、进程活了下来**，到 2026-12-16 11:43 已跑 **15.1 h**：

| 项 | 实测（elapsed 54 520 s） |
|---|---|
| 吞吐 | 545 141 197 帧 / 54 520 s = **9 998.9/s（99.99%）** |
| 内存 | VmRSS **2 732 kB 全程不变**（183 个 5 min 采样点 min=max） |
| 句柄 / 线程 | fd 8、Threads 9，全程无增长 |
| 撕裂 / 驱逐 | `torn=0`、`evicted=0`，**0 次 `INVARIANT VIOLATED`** |
| 温度峰值 | soc 74.85 / bigcore0 75.77 / bigcore1 75.77 / littlecore 74.85 / center 72.08 / gpu 71.15 / npu 73.00 °C |
| 降频 | 5 个 cooling device `cur_state` 在 183 个采样点**全 0**；`time_in_state` 里 policy4/6 在 2.304 GHz **100.0%**、policy0 在 1.800 GHz **100.0%**，更低 OPP 停留 **0 s** |
| dmesg | 15 h 只新增 2 行（Bluetooth / WiFi），无 thermal / oom / hung task |

* 原始文件：`/tmp/keel-s72/soak72/{soak72.log, soak72.csv.bak, soak72.pre.txt, residency.log}`。
* 8 h（T-S-01 门槛）与 168 h（发版门槛）仍从未跑过（[10 §4.1](10-verification.md)、
  [19 §4.2](19-test-matrix.md)）。
* 详细归因分析（速率缺口落在哪 17 个窗口、CSV 列错位事故）见 §6。

> **“未测”的可核对证据**（2026-12-16 11:25 前后的快照）：`.soak72/` 目录里**只有 3 个文件**
> ——`start.sh`（8863 B）、`watch.sh`（16629 B）、`report.sh`（10700 B）——，
> **没有任何日志 / CSV / pid / exit 产物**。所以“跑过 72 h”这句话在仓库里找不到落点。
>
> 另一方面，`start.sh` 的用法已核对过，与 §4 的命令一致：
> `start.sh [minutes] [readers] [tag]`，默认 `4320 4 soak72`，布局固定为
> `/tmp/keel-s72/{build/soak_test, soak72/}`，并且用
> `ssh -> setsid -> nohup -> wrapper` 整条链脱离会话（wrapper 负责把退出码写进
> `soak72.exit`）。**脚本是能用的，缺的只是“真的跑一次”和它的产物。**
>
> 若后续 `soak72b` 任务已在板上起了 72 h 跑批，**以板上 `/tmp/keel-s72/soak72/`
> 的产物为准**；本节当时只能记录“此刻仓库内无任何长跑证据”。

### 2.3 这 30 min 的边界（不能外推）

* **单次** 30 min，不是 3 次；只覆盖一个板子（RK3588），x86 / Jetson 没有同形长跑。
* 板子**不独占**；外部编译风暴已经让速率掉了 2.66%，但没有触发五条不变量。
* 没有 PREEMPT_RT、没有 `SCHED_FIFO`、没有绑核（`core=-1`）。
* 4 个读者与写者**同进程**，跨进程共享内存的租约/水位路径没有长跑过。
* 没有注入故障（F01–F10），没有环境温度记录，没有高温箱。
* 30 min 的 5.83 ms 最坏单步不能给 72 h 的尾部定上界。

---

## 3. 还缺什么

| 缺口 | 为什么必须补 | 需要什么条件 |
|---|---|---|
| 8 h 先跑 | 72 h 的成本太高，先用 8 h 验证脚本与判据 | 独占板子、稳定供电/网络 |
| 72 h | 144× 样本，热、泄漏、极值都在这段暴露 | **进行中**（12-15 20:34 起）；板子不独占，见 §6.2 |
| 168 h | 发版门禁 | 连续一周独占 |
| 每 6 h 注入一次故障 | [10 §4.1](10-verification.md) 的目标配置 | 依赖 [52](52-fault-matrix.md) 的用例 |
| 跨进程拓扑 | 当前 4 读者同进程 | 多进程 `shm_ring` / `pipeline_ipc` |
| RT 内核 + 绑核 | 200 ms 余量会显著变化 | PREEMPT_RT + `SCHED_FIFO` + 隔离核 |
| 环境温度 / 高温箱 | 现在只有 8.3 °C 余量 | 温箱 + `time_in_state` |
| 第 6 条“速率下限” | 速率比 watchdog 更早动 | 先定阈值（例如窗口 ≥ 99%） |

---

## 4. 怎么测（可执行）

> `.soak72/start.sh` 的路径是写死的 `/tmp/keel-s72`（`build/soak_test` +
> `soak72/`）；**不要改脚本**，把源码推到该目录并按它的布局放好即可。

```bash
# 0) 推代码；确认板子是否真的空（有 qcar 常驻就只能记 shared）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 `
  -Target rk3588 -Dir /tmp/keel-s72 -Push
powershell ... -Target rk3588 -Dir /tmp/keel-s72 `
  -Command "uptime; ps -eo pcpu,comm --sort=-pcpu | head; cat /sys/class/thermal/thermal_zone*/temp"

# 1) 按脚本布局构建 soak_test
powershell ... -Target rk3588 -Dir /tmp/keel-s72 `
  -Command "mkdir -p /tmp/keel-s72/soak72 && cp /tmp/keel-s72/.soak72/* /tmp/keel-s72/soak72/ && cmake -S /tmp/keel-s72 -B /tmp/keel-s72/build -DCMAKE_BUILD_TYPE=Release && cmake --build /tmp/keel-s72/build --target soak_test -j4"

# 2) 先 8 h（480 min），通过后再谈 72 h
powershell ... -Target rk3588 -Dir /tmp/keel-s72 `
  -Command "bash /tmp/keel-s72/soak72/start.sh 480 4 soak8h"

# 3) 8 h 通过后：72 h（4320 min）
powershell ... -Target rk3588 -Dir /tmp/keel-s72 `
  -Command "bash /tmp/keel-s72/soak72/start.sh 4320 4 soak72"

# 4) 跑动中/结束后看报告（CSV 每 60 s 一行；日志块缓冲，约 6 min 刷一次）
powershell ... -Target rk3588 -Dir /tmp/keel-s72 `
  -Command "bash /tmp/keel-s72/soak72/report.sh"

# 5) 收尾证据：降频、dmesg、/dev/shm 残留、频率驻留
powershell ... -Target rk3588 -Dir /tmp/keel-s72 `
  -Command "dmesg | grep -iE 'throttl|critical temperature|_set_limit'; ls /dev/shm | grep -c keel; cat /sys/devices/system/cpu/cpufreq/policy4/stats/time_in_state"
```

**通过判据**：`RESULT: PASS` 且退出码 0；五条不变量全 OK；RSS 后 24 h 相对前 24 h
< 1%；p99 首尾差 < 5%；fd/线程无增长；`missed_windows=0`。**另外报告**窗口速率下限
（当前不是判据，建议先作为观察项）。**记录**环境温度、`load1`、其它进程、二进制
SHA256（`start.sh` 会写 baseline）。

---

## 5. 结论

* 30 min PASS 是真实数据，证明五条判据在 aarch64 上会工作、且内存判据不是空转。
* 72 h **正在跑**（12-15 20:34 起，15 h 时仍全绿，§2.2）：`M-ROB-04` 从 **UNMEASURED**
  变成 **进行中**，但要等 12-18 20:34 跑完才能下结论；“长稳通过”目前仍只能限定为
  “RK3588 单次 30 min + 72 h 已跑 15 h 无违规”。
* 先跑 8 h 是性价比最高的一步：它能在一天内暴露脚本/温控/速率问题，再决定是否值得
  占一周板子跑 72 h。

---

## 6. 72 h 实跑记录与归因（soak72b 补写，2026-12-16 11:45）

> 本节回答两个问题：**这 15 h 里有没有值得现在就看的东西**，以及**看护脚本的 CSV 列错位
> 事故是怎么发生的、为什么 15 h 没人发现**。§1–§5 的 30 min 结论不受影响。

### 6.1 速率缺口：17 个低窗口，全部集中在启动段和一次人为干扰

把 `/tmp/keel-s72/soak72/soak72.log` 的 5 452 个 10 s 窗口解析出来（`rate=` 是窗口速率）：

| 指标 | 值 |
|---|---|
| 窗口数 / 均值 | 5 452 / **9 998.9/s** |
| 最低 / 最高窗口 | **9 661.1/s** / 10 010.4/s |
| 低于 9 900/s 的窗口 | **17 个（0.31%）** |
| 低于 9 500/s 的窗口 | 0 个 |
| 每小时均值 | h01–h13 **全部 10 000.0/s**，最低 9 998.3/s |

17 个低窗口的时刻（t 相对 12-15 20:34:34）：

* **5 个在启动段**：t=140/150/450/640/750（20:36:54–20:47:04，9 703.9–9 895.9/s）；
* **12 个在 11:28:14–11:40:04**（9 661.1–9 897.1/s），最差 t=53 630（11:28:24）9 678.4/s；
* **20:47:04 到次日 11:28:14 之间（14 h 41 min）没有任何一个窗口低于 9 900/s。**

那 12 个窗口正好落在 **soak72b 第二个 soak 的 13 分钟生命期**（11:27:36 启动、11:40:47 停止，
355% CPU）。所以：**缺口不是 `qcar_*` 的周期性行为，是并列跑第二个 soak 造成的核竞争。**
停止第二个 soak 后（11:40:47 起）新采样点又回到 10 000.0/s。

### 6.2 conditions_delta：15 h 里唯一的扰动窗口

| 时段（+08:00） | 板上额外负载 | 对被测进程的影响 |
|---|---|---|
| 12-15 20:34 → 12-16 11:25:45 | 只有 qcar_*（~0.85 核） | 除启动段外，窗口速率 10 000.0/s |
| 12-16 11:25:45 → 11:26:58 | 我的 `cmake -j4` 构建 | 无低窗口 |
| 12-16 11:27:36 → 11:40:47 | **第二个 soak（355% CPU）** | **12 个低窗口，最差 −3.4%** |
| 12-16 11:40:47 之后 | 只剩看护脚本（~0.1% CPU，5 min 一次） | 回到 10 000.0/s |

第二个 soak 已按 lead 决定停止（`exit=143`，wrapper 记录的退出码见
`/tmp/keel-s72b/soak72/soak72.exit`，现场转储见 `death.txt`），**pid 3698211 全程未被触碰**。
它这次启动/脱离会话的完整记录见 [51b](51-soak72.md)。

### 6.3 CSV 列错位事故：56 列表头 vs 49 列数据

**现象**：`soak72.csv.bak` 的表头 56 个字段，数据行 49 个字段。多出来的 7 个是
`freq_cpu0..freq_cpu7`——表头把它们当 8 列，写入时却只写了一个用 `;` 拼起来的
`1800000;1800000;...` 字段。于是**第 32 列之后全部错位 +7**：`freq_cpu4` 位置上坐的是
`freq_policy0`，`soak_frames` 位置上坐的是 `log_bytes`……而错位后的数字**依然是合理的数字**
（频率、帧数、字节数都是正整数），肉眼看不出异常。

**第 1–31 列是可信的**（进程、`/dev/shm`、load、7 个温区、5 个冷却设备在 `freq_cpu0` 之前），
所以 §2.2 的温度/内存/冷却结论仍然成立；**从第 32 列起的数据一律不能用**。

**什么时候引入的**：不是回归——`.soak72/watch.sh` 的第一版（2026-12-15 20:35，比 soak 启动
晚 1 分钟）就带着这个 bug，之后没有改过列结构。也就是说它从第一行数据起就是错的。

**为什么 15 h 没人发现**：

1. 人看的是 `watch.log`（每 5 min 一行的人话摘要：`vmrss=… threads=… tmax=… load1=…`），
   那些值是在 shell 里直接从 `/sys` 和 `/proc` 取的，**从来不走 CSV**，所以叙事通道一直是对的；
2. `report.sh --csv` 本来就印不出列名（见下），没有列名就没有“这一列该是什么”的对照，
   错位表和正常表长得一样；
3. 没有任何环节校验「表头字段数 == 数据字段数」——`tools/check_docs.py` 只管 markdown，
   gate 也不看 CSV。

**同时修掉的另一个同源 bug**：`report.sh --csv` 用 `awk '…' COLS_NAME=x file` 传列名。
awk 里 `VAR=value` 是**文件列表赋值**，不进 `ENVIRON`，所以列名整列印成空白——
这正好把上面第 2 条“掩盖条件”坐实了。已改成 `-v name=...`。

**现在的看护脚本**（已替换 `/tmp/keel-s72/soak72/watch.sh`，旧版备份 `watch.sh.bak`）：

* 57 列，`freq_cpu0..freq_cpu7` 是 8 个真实字段；
* 每次写行前比对「本行字段数 == 表头字段数」，不等就在 `events.log` 写一条
  `CSV_WIDTH` 告警（一次），避免再出现「看起来正常但其实是错的」；
* 解析 soak 日志时只接受**完整行**（`… torn=N` 结尾）：该 run 没有用 `stdbuf -oL`，
  4 KB 块缓冲会把最后一行截断成 `… ws=2.7MB ha`，解析截断行会让 `torn/evicted` 变成 `-`；
* 旧 CSV 已备份为 `soak72.csv.bak`，新 CSV 从 57 列表头重新开始（重启只换看护脚本，
  **没有碰 soak 进程**）。
* 验证方式不是「看一眼像对的」，而是**对拍**：把新 CSV 每行的 `(soak_t_s, soak_frames)` 与
  soak 自己日志里同一 `t` 的 `frames=` 逐行比 —— 连续 3 个采样点、5 行全部命中、0 不匹配。
  错位 +7 的列不可能复现日志里的帧数。
