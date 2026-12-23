# keel-cli：Keel 运维命令行

`keel-cli` 是 Keel 的运维面：回答"这台机器能不能跑"、"现在有哪些通道"、"崩溃
留下了什么"、"这份录制有什么问题"，并为监控/CI 提供稳定的机器可读输出。

实现只有一个文件：[`tools/keel_cli.cc`](keel_cli.cc)。构建目标 `keel-cli` 由
`CMakeLists.txt` 定义，只支持 Linux（依赖 `/dev/shm`、`/proc`、`sched_*`）。

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target keel-cli -j 4

./build/keel-cli doctor
./build/keel-cli ls --json
./build/keel-cli gc --dry-run
```

## 1. 命令总览

| 命令 | 作用 | 会写文件系统？ | 主要退出码 |
| --- | --- | --- | --- |
| `doctor` | 机器能力体检 + 部署配置校验 + 预算；`--fix` 给出修复命令 | 否（探测后立即还原） | 0 / 2 / 3 / 5 |
| `top` | 实时看注册表里的进程/通道与数据面计数，并给最近 N 拍的**迟到分位** | 否 | 0 / 2 / 4 / 5 |
| `ls` | 列 `/dev/shm` 的 keel 段/信号量，标出孤儿 | 否 | 0 / 1 / 2 / 4 / 5 |
| `gc` | 回收"无进程映射 + 注册表无活条目"的真孤儿 | **是**（唯一） | 0 / 1 / 2 / 5 |
| `analyze` | 分析录制文件：帧数/时长/间隔分布/E2E | 否 | 0 / 2 / 4 / 5 |
| `graph` | 导出部署图（DOT / mermaid） | 只有 `--out` 时写目标文件 | 0 / 2 / 3 / 5 |

每条命令都支持 `-h/--help`。全局还有 `--version`，它除了 CLI 自己的版本，还报
**链接进来的库 C ABI**：

```
$ keel-cli --version
keel-cli 0.1.0
  ABI: 1（capi.h KEEL_ABI_VERSION=1，链接库 keel_abi_version()=1）一致
```

为什么要两个都报：头文件里的 `KEEL_ABI_VERSION` 是"编它时的期望"，
`keel_abi_version()` 是"实际链接进来的实现"。两者不一致说明这个二进制是用另一版
头文件编出来的，`--version` 会额外在 stderr 说明并返回 **1**（策略性失败），
CI 可以直接拦下来。

## 2. 退出码契约

退出码是给 CI 分流的，不是"错误日志的另一种写法"：

| 码 | 含义 | 典型场景 |
| --- | --- | --- |
| `0` | 成功（含 warning） | `doctor` 有 ⚠️/❌ 环境项；`ls` 有孤儿但没加 `--strict` |
| `1` | 策略性失败：命令跑完了，但结果需要人介入，且不属于 2–5 | `ls --strict` 发现孤儿；`gc` 因可见性不足拒绝删除 |
| `2` | 用法错误 | 未知子命令/参数、缺必填项、`gc` 没给 `--dry-run`/`--yes` |
| `3` | 配置不合法 | 配置解析错误、部署图校验 error、预算装不下（`doctor --config`、`graph`） |
| `4` | 数据损坏 | 录制截断/CRC 不符/魔数不对、注册表段头 magic/版本不符 |
| `5` | IO 错误 | 文件/目录打不开或读不了、`--out` 写不了、shm 打不开 |

两条容易混淆的边界：

* **"配置读不到"是 5，不是 3。** 3 表示"文件读到了，内容不合法"；路径写错、
  权限不足、指向目录属于环境/IO 问题。`doctor` 和 `graph` 都先探测可读性再解析。
* **`analyze` 打不开录制是 5，读到一半损坏是 4。** 损坏时已经读出的部分仍然
  统计，文本模式在 stderr 说明，JSON 模式给出 `record.complete=false`。

## 3. 机器可读输出（`--json`）

`doctor` / `ls` / `top` / `gc` / `analyze` 支持 `--json`。约定：

* **stdout 只有 JSON**，不带 ANSI 颜色、不带人类提示；错误信息走 stderr。
* 每个文档都有 `"schema": 1`（不兼容改动递增）和 `"command"` 字段。
* 字段名是稳定契约（snake_case）；只增不改，缺失用 `null` 而不是编造 0。
* `ls` / `doctor` / `gc` / `analyze` 输出**一个 JSON 对象 + 换行**。
* `top` 输出 **NDJSON**：每拍一行、每行一个完整 JSON 对象。`--count 1` 时整个
  stdout 就是一个合法 JSON 文档；流式消费方逐行 `json.loads` 即可。
  JSON 模式**不跳过没有变化的采样**（监控要的是心跳，不是省流量）。

验证：

```bash
./build/keel-cli ls --json | python3 -c 'import json,sys; json.load(sys.stdin)'
./build/keel-cli gc --dry-run --json | python3 -c 'import json,sys; json.load(sys.stdin)'
./build/keel-cli top --json --count 1 | python3 -c 'import json,sys; json.load(sys.stdin)'
./build/keel-cli top --json --count 3 |
    python3 -c 'import json,sys; [json.loads(l) for l in sys.stdin]'
```

### 3.1 `ls --json` 字段

```json
{"schema":1,"version":"keel-cli 0.1.0","command":"ls",
 "shm_dir":"/dev/shm","silence_ms":5000,
 "registry":{"present":true,"valid":true,"opened":true,"header_readable":true,
             "entries":2,"alive":2},
 "scan":{"proc_accessible":true,"unreadable_maps":0,"hidepid":false,
         "subset_pid":false,"nested_pid_namespace":false,"complete":true},
 "summary":{"objects":3,"in_use":3,"orphans":0,"suspects":0,"unknown":0,"dangling":0},
 "objects":[
   {"name":"keel.ch.perception.points","kind":"channel","size_bytes":15360,
    "orphan":false,"orphan_state":"in-use","suspect":false,"pids":[1234],
    "channel_name":"perception/points",
    "registry":{"present":true,"alive":true,"heartbeat_age_ns":2000000,"delivery":"latest"},
    "ring":{"mapped":true,"valid":true,"mapped_bytes":15360,"slot_count":8,
            "slot_size":320,"max_readers":2,"latest_seq":42,"torn":0,"evicted":0,
            "attached_readers":1}}
 ],
 "orphans":[],
 "dangling":[]}
```

* `kind`：`registry` / `channel` / `semaphore` / `other`。
* `orphan_state`：`in-use` / `orphan` / `suspect`（无映射但注册表仍在线）/
  `unknown`（信号量：占用无法判定，见 §5.3）。
* `summary.orphans` 只统计可判定的孤儿，不含 `unknown`。
* `scan.complete=false` 表示孤儿判定可能漏看进程，原因见 `scan` 各布尔字段。
* `registry.opened=false` 但 `header_readable=true`（`ls` 退出码 4）表示段头能
  读、magic/版本/布局不对；`header_readable=false`（退出码 5）表示连段头都
  打不开（权限或 shm 子系统问题）。

### 3.2 `top --json` 字段（每行）

```json
{"schema":1,"version":"keel-cli 0.1.0","command":"top","mode":"sample","sample":1,
 "interval_ms":1000,"silence_ms":5000,"latency_ns":42300,"scan_ns":12400,
 "registry":{"present":true,"valid":true,"capacity":64,"used":2,"alive":2,"stale":0},
 "filter":{"channel":[],"pid":null,"matched":2,"hidden":0},
 "sort":{"field":"pid","descending":false,"explicit":false},
 "history":{"unit":"ns","capacity":600,"window":600,"samples":600,"seen":600,
            "dropped":0,"window_s":600.000,"min":8000,"p50":12000,"p90":21000,
            "p99":42300,"p999":1200000,"max":1600000,"mean":15000},
 "channels":[
   {"name":"perception/points","publisher_pid":1234,"process":"perception","alive":true,
    "heartbeat_age_ns":2000000,"delivery":"latest","segment_bytes":15360,"verify":"ok",
    "ring":{"mapped":true,"valid":true,"slot_count":8,"slot_size":320,"max_readers":2,
            "latest_seq":42,"torn":0,"evicted":0,"attached_readers":1}}
 ]}
```

* `verify`：`ok` / `no-segment` / `bad-segment` / `stale-registry`（段头是权威）。
* `attached_readers` 在只映射了段头时为 `null`（不知道就不猜）。
* `registry.present=false` 表示 `keel.disc` 不存在（没有任何 keel 进程）。
* `registry.used` / `alive` / `stale` **永远是注册表真值**，不受 `--channel` /
  `--pid` 影响；`filter.matched` 是这一屏显示了几条，`filter.hidden` 是筛掉几条。
  两者相加等于 `registry.used`（脚本可以直接核对）。
* `sort.explicit=false` 表示用的是默认顺序（pid 升序，同 pid 按通道名）。
* `mode`：`sample`（实时采样）/ `replay`（`--history-input` 的离线分位核对，
  §4.2）。`replay` 的文档没有 `registry` / `filter` / `sort` / `channels`，
  换成 `input`（`path` / `points`）——它压根不读注册表。
* `latency_ns`：这一拍的**迟到** = 计划采样时刻 → 本拍数据读完的耗时（唤醒迟到
  + 扫描耗时）。`scan_ns` 是其中真正读注册表/段头的那一段，恒有
  `latency_ns >= scan_ns`（落后一个周期以上时不补拍，见 §4.2）。
* `history`：最近 N 拍迟到的分布，`unit` 固定 `ns`：
  * `capacity`：环形缓冲容量（`--history`，默认 600）；
  * `window`：参与分位的最近点数上限（`--window`，默认 = `capacity`）；
  * `samples`：实际参与统计的点数（早期没填满时 < `window`）；
  * `seen`：累计观察数；`dropped`：已经被挤出窗口的点数（`seen - samples` 在
    没有 `--window` 时成立，有 `--window` 时 `samples` 会小于 `capacity`）；
  * `window_s`：窗口覆盖时长（按 `--interval` 估算，仅供参考，不是实测）；
  * `p50/p90/p99/p999/max`：**精确排序分位**（nearest-rank，见 §4.2），不是
    直方图近似、更不是平均值；
  * `mean`：算术平均，**只作参考**，别拿它当分位。
* 两种"没有历史"必须分得开：
  * `--history 0`：整个 `history` 是 `null`（明确关闭了历史）；
  * `samples=0`（例如 `--history-input` 喂了个空文件）：`history` 对象在，但
    `min/p50/p90/p99/p999/max/mean` 全是 `null`。**不会写 0**——0 ns 是一个
    合法观测值，用 0 冒充"没有数据"会让脚本把"还没开始"读成"完美"。

### 3.3 `analyze --json` 字段

```json
{"schema":1,"version":"keel-cli 0.1.0","command":"analyze",
 "record":{"path":"/tmp/run.rec","size_bytes":303420,"stat_ok":true,
           "complete":true,"error":null},
 "totals":{"frames":1168,"channels":2,"payload_bytes":230000,"avg_payload_bytes":198,
           "first_ts_ns":2523669697320225,"last_ts_ns":2523677677408282,
           "duration_ns":7980088060,"frame_rate_hz":146.36},
 "e2e":{"valid":753,"bad_crc":15,"absent":400},
 "channels":[
   {"name":"perception/points","frames":768,"payload_bytes":205824,
    "first_ts_ns":0,"last_ts_ns":7980000000,"duration_ns":7980000000,
    "payload":{"min_bytes":268,"max_bytes":268,"avg_bytes":268},
    "interval_ns":{"count":767,"min":7401000,"p50":9961472,"p90":11010048,
                   "p99":20971520,"max":20483000},
    "seq":{"first":1,"last":799,"gaps":31,"backwards":0},
    "e2e":{"valid":753,"bad_crc":15,"absent":0}}
 ],
 "interval_bands":[{"label":"< 0.1 ms","count":0}],
 "interval_count":1166,
 "largest_gaps":[{"gap_ns":20823000,"channel":"planning/traj","ts_ns":0}]}
```

* `interval_bands` 固定 10 档（即使某档为 0 也出现），`label` 是给人看的文本，
  顺序稳定；机器消费请按数组顺序而不是 label 文本做匹配。
* 没有帧/没有间隔时 `first_ts_ns`、`interval_ns`、`frame_rate_hz` 等为 `null`。
* `complete=false` 时 `error` 是损坏原因，统计覆盖损坏点之前的所有帧。

### 3.4 `doctor --json` 字段

`schema` / `version` / `command` / `host` / `kernel` / `machine` /
`config_path` / `config_status`（`not-requested`/`ok`/`invalid`/`io`）/
`config_failed` / `config_format`（`dsl`/`yaml`/`null`）/ `security` /
`checks[]`（`title`、`grade`=`ok|warn|bad`、`detail`、`notes[]`）/
`summary`（`ok`/`warn`/`bad`）/ `fixes`。

`config_format` 是 **`--config` 实际交给哪个解析器**（`dsl` = `keel::config` 的
行式 DSL，`yaml` = `keel::yaml`；没给 `--config` 时为 `null`）。这条字段存在的原因
很具体：两套格式产出同一个 `GraphSpec`，肉眼无法从结论反推"我这份 `.yaml` 到底被
谁读了"。

`security` 是通道安全开关的结构化视图（配置没给或没解析成功时为 **`null`**，
不是空对象——空对象会被读成"查过了，没有认证通道"）：

```json
{"security":{"auth_channels":[{"name":"commands","mode":"mac64"}],
             "integrity_channels":["commands","telemetry"],
             "needs_assembly_keys":true,
             "key_source":"none",
             "note":"密钥不在部署图里：声明了 auth 的通道需要装配层注入 ContextOptions::auth_keys；…"}}
```

`needs_assembly_keys` 是"这份图对装配层的要求"；`key_source` 恒为 `"none"`——
keel-cli **没有任何密钥来源**（它不读密钥文件、不读环境变量），所以它无法回答
"密钥在不在"，只能回答"要求了什么"。把它写成 `true/false` 会伪装成一个结论。

`fixes` 只在给了 `--fix` 时是数组，否则是 **`null`**（`[]` 会被脚本读成"查过了，
没问题"）。`fixes[]` 每项：

```json
{"check":"SCHED_FIFO","grade":"warn",
 "problem":"SCHED_FIFO 被拒绝（sched_rt_runtime_us=950000，RLIMIT_RTPRIO=0）",
 "evidence":"CapEff=0x0（无 CAP_SYS_NICE）、RLIMIT_RTPRIO 软=0 硬=0、…",
 "level":"partial","verification":"已实测 setrlimit(RLIMIT_RTPRIO, 硬上限=0) 仍拿不到 RT…",
 "commands":[{"text":"sudo setcap cap_sys_nice+ep /usr/local/bin/keel-cli",
              "note":"给这个二进制单独发 CAP_SYS_NICE…","alternative":false}]}
```

`level` 是稳定枚举：`verified` / `partial` / `unverified`（含义见 §4.1）。
`commands` 里的每一项都是**一行可直接粘进 shell 的命令**（`alternative=true` 表示
"或"分支）。`commands: []` 表示这类问题没有可自动执行的命令，原因写在
`verification` 里。

### 3.5 `gc --json` 字段

```json
{"schema":1,"version":"keel-cli 0.1.0","command":"gc",
 "mode":"dry-run","shm_dir":"/dev/shm","silence_ms":5000,"force":false,
 "registry":{"present":true,"valid":true,"opened":true,"header_readable":true,
             "entries":2,"alive":0},
 "scan":{"proc_accessible":true,"unreadable_maps":0,"hidepid":false,
         "subset_pid":false,"nested_pid_namespace":false,"complete":true},
 "summary":{"objects":3,"in_use":1,"candidates":1,"deleted":0,"skipped":2,
            "failed":0,"unverifiable":0,"refused":false},
 "candidates":[{"name":"keel.ch.perception.points","kind":"channel","size_bytes":15360}],
 "deleted":[],
 "skipped":[{"name":"sem.keel.perception","kind":"semaphore","size_bytes":32,
             "verdict":"keep-semaphore","stage":"plan",
             "reason":"信号量占用无法用 /proc/maps 判定"}],
 "unverifiable":[],
 "failed":[],
 "refusal":{"refused":false,"reasons":[]},
 "result":"dry-run"}
```

* `mode`：`dry-run` / `yes`；`result`：`dry-run` / `deleted` / `nothing-to-do` /
  `refused` / `recheck-refused`。`result` 与退出码一一对应（`refused*` → 1）。
* `candidates` 是**计划**要删的；`deleted` 是**实际**删掉的；`failed` 是 `unlink`
  失败的（此时退出码 5）。dry-run 下 `deleted` 恒为空。
* `skipped[].verdict`：`keep-mapped`（有进程映射）/ `keep-live`（注册表仍在线）/
  `keep-semaphore`（信号量永不删）/ `keep-unknown-kind`（不认识的 `keel.*`）/
  `keep-no-registry`（注册表不可读，无法判定）；`stage=recheck` 表示是删除前复核
  才发现的（此时 `verdict` 固定 `recheck-skip`，原因在 `reason`）。
* `unverifiable[]` 是 `skipped` 里 `verdict=keep-no-registry` 的子集（"无法判定"的
  就是这一批）；`summary.unverifiable` 与它等长。
* `refusal.reasons` 是拒绝删除的具体原因（与文本模式的 `拒绝删除：` 下面几行一致）。

## 4. 命令详解

### 4.1 `doctor`

```
keel-cli doctor [--config <file>] [--fix] [--json] [--no-color]
```

检查项：时钟分辨率与实测最小增量、`/dev/shm` 空间/挂载参数、`mlock`、
`SCHED_FIFO`、CPU/NUMA、内核抢占、调频策略、透明大页；带 `--config` 时追加
配置解析、部署图校验、通道安全开关、内存预算、CPU 预算。

**退出码只看配置**：环境项再红也返回 0，否则 CI 里一个非 root 跑 doctor 就会
把整条流水线染红。配置解析/校验/预算失败返回 3；配置文件读不到（不存在、
权限、目录）返回 5。`--json` 的 `config_status` 与退出码一一对应。

#### `--config` 读的是哪套格式（2026-12-16 起）

Keel 有两套部署配置格式，**产出同一个 `deploy::GraphSpec`**：

| 后缀 | 解析器 | 语法 | 文档 |
| --- | --- | --- | --- |
| `.yaml` / `.yml` | `keel::yaml`（`ParseDeployment`） | YAML 子集 | [docs/40](../docs/40-yaml.md) |
| 其余（`.conf`、`.txt`、无后缀…） | `keel::config`（`ParseFile`） | 行式 DSL | [`include/keel/config.h`](../include/keel/config.h) 文件头 |

这条规则是**按后缀**、不看内容：嗅探的失败模式不是"报错"，而是"用一个不认识这种
语法的解析器去解释另一份配置"（行式解析器会把 `version: 1` 报成"未知块类型
version"，看起来像配置写错了）。后缀是用户显式声明过的意图，而且能写进输出——
`配置解析` 那一行的 detail 里会写明 `（YAML）` 还是 `（行式 DSL）`。

代价：后缀与内容不一致（把 YAML 存成 `deploy.conf`）会按 DSL 解析并失败。错误里
同样会写明按哪种格式解析的，改后缀即可——**不会**静默选一个格式。

> 历史：在 2026-12-16 之前这两条命令只认行式 DSL，于是"用 YAML 写的部署图完全没法
> 用 CLI 校验"——而抓 `auth` / `integrity` 这类安全开关恰恰是 CLI 最该做的事（缺钥
> 这种错误只在 `keel-run` 装配时才炸）。同步补上的还有行式 DSL 的 `auth` /
> `integrity` 通道键（`include/keel/config.h`），两套格式现在在这两个键上逐字同义。

#### 通道安全开关（`auth` / `integrity`）

这一项判 **⚠️ 而不是 ❌**，也不影响退出码。理由：声明了认证**不等于配置错了**
——正确的部署一定声明它；真正缺的那一半是"密钥有没有接上"，而 keel-cli 这一侧
**没有任何可读来源**（密钥永远不在部署图里，见 [docs/62](../docs/62-e2e-auth.md) §4）。
所以它只报告两件事：

```text
⚠️ 通道安全开关         2 条通道声明 auth（mac64 ×1），1 条开启 integrity
                         "commands": auth=mac64 integrity=on
                         密钥不在部署图里：需要装配层注入（ContextOptions::auth_keys / AuthKeyring）…
                         缺密钥时 Context::Build 直接失败（E_CONTEXT_AUTH_KEY_MISSING），不会降级成 auth=none
                         keel-run（runtime.h）目前不注入 auth_keys：用它启动这张图会在 Build 期失败…
                         integrity: on 参与段布局（段尾多 AlignUp(depth×4,64) B 的 CRC-32C 数组）…
```

把它判成 ❌ 会让 CI 里每一张"正确地声明了认证"的图都变红，那等于教人删掉认证；
把它判成 ✅ 又会让人以为密钥已经就位。⚠️ + 一句"这不是错误，是提示"是唯一不会
误导的档位。要确认密钥真的注入了，只能看装配侧（`Context::Build` 的诊断）。

#### `--fix`：把问题变成这一台机器上的命令

`--fix` 为每个 ❌/⚠️ 项追加一段"修复建议"：

```
⚠️ SCHED_FIFO 被拒绝（sched_rt_runtime_us=950000，RLIMIT_RTPRIO=0）
   本机: CapEff=0x0（无 CAP_SYS_NICE）、RLIMIT_RTPRIO 软=0 硬=0、二进制 /usr/local/bin/keel-cli 无 security.capability
   建议: sudo setcap cap_sys_nice+ep /usr/local/bin/keel-cli
          给这个二进制单独发 CAP_SYS_NICE（最小授权：只影响它自己）；当前挂载点 / 无 nosuid
   或:   sudo sh -c 'echo "alice - rtprio 99" >> /etc/security/limits.d/30-keel.conf'
          或给用户 alice 放开 RT 优先级（写 /etc/security/limits.d/30-keel.conf，现有文件：10-gamemode.conf 25-pw-rlimits.conf）；写入后要重新登录才生效
   验证: 部分验证 — 已实测 setrlimit(RLIMIT_RTPRIO, 硬上限=0) 仍拿不到 RT（硬上限本身就已经是天花板）；真正的修复要 root，本机未执行（无法验证最终生效）
```

三条不能破的规矩：

1. **只给命令，一条都不执行**——doctor 仍然只读。
2. **每条建议都由本机实测状态算出**：核数与核号来自 `/sys/.../cpu/online`，
   limits 来自 `getrlimit`，内核参数来自 `/proc/cmdline`，二进制路径来自
   `/proc/self/exe`，limits.d 的文件名按现有最大数字前缀 +10 算（保证最后读到），
   `setcap` 的目标还核对过挂载点是否带 `nosuid`（带 nosuid 时 file capability
   会被内核忽略）。
3. **每条都标验证等级**，不敢跑就写"未验证"：

   | 等级 | 含义 |
   | --- | --- |
   | `已验证` | 刚才在本进程里做了等价操作（提 rlimit 后重试 `SCHED_FIFO` / `mlock`，随后还原） |
   | `部分验证` | 诊断与前置条件（缺哪个 capability、有无 `security.capability`、挂载点选项）实测成立，但最后一步要 root，没跑 |
   | `未验证` | 需要 root / 重启 / 换内核，本进程内无法确认 |

没有可自动执行命令的项（例如虚拟机里没有 `cpufreq` 接口）仍会出现，但
`commands` 为空、`verification` 说明为什么不是命令能修的——而不是编一条跑不通
的命令。

### 4.2 `top`

```
keel-cli top [--interval <ms>] [--count <n>] [--silence <ms>]
             [--sort <field>] [--channel <glob>] [--pid <n>] [--json] [--no-color]
```

只读：mmap 段头并读几个原子量，不 `AttachReader`、不 `Reap`、不创建段，不会
挤掉真实订阅者。文本模式没有新数据时不刷新；JSON 模式每拍都输出。
`--count 0`（默认）表示一直跑到 Ctrl-C；`timeout` 发 SIGTERM 也会走正常收尾。

通道一多，一屏 20 行就不够用了，所以有三个只影响"看哪些、按什么顺序看"的选项：

| 选项 | 取值 | 说明 |
| --- | --- | --- |
| `--sort <field>` | `pid`(默认) / `name` / `seq` / `hb` / `torn` / `evicted` / `readers` / `size` | 字段前加 `-` 表示降序（`--sort -seq`）；同值时按通道名+pid 定序，保证"同一屏两次采样顺序一致" |
| `--channel <glob>` | 支持 `*` 与 `?`，可重复给多个（并集） | 按通道名过滤；只认这两个元字符，不引 `fnmatch`（`[]`/转义在不同 locale 下行为不一致） |
| `--pid <n>` | 非负整数 | 只看这个发布者 pid 的通道 |

过滤/排序**不改变** `registry.used/alive`（那是注册表真值），只改变显示哪些；
文本模式会多打一行 `过滤/排序: …（匹配 N/M 条）`，JSON 里对应 `filter` 与 `sort`
两个对象。`readers` 排序时"未知读者数"排在最后（不伪装成 0）。

### 4.3 `ls`

```
keel-cli ls [--shm-dir <dir>] [--silence <ms>] [--strict] [--json] [--no-color]
```

孤儿 = **没有任何进程映射该段**（`/proc/<pid>/maps`）**且注册表没有活条目**
（心跳在 `--silence` 内）。默认只列出并给 `rm -f` 提示，不删除；要删请用 `gc`。

`--strict` 在有孤儿时返回 1（策略性失败）。注册表段存在但打不开返回 5，
段头 magic/版本不符返回 4；损坏类退出码优先于 `--strict` 的 1（先报环境问题）。
`--shm-dir` 只扫描该目录，注册表也只读该目录里的 `keel.disc`。发现表升到
v2 之后，默认 `/dev/shm/keel.disc` 若仍是旧版，`ls` 返回 4，需要先删掉残留段。

`ls` 与 `gc` 共用同一套扫描和同一个"孤儿"定义——两个命令对"什么算孤儿"
必须永远一致，否则会出现"ls 说能删、gc 不敢删"。

### 4.4 `gc`（唯一会删文件的命令）

```
keel-cli gc (--dry-run | --yes) [--shm-dir <dir>] [--silence <ms>] [--force]
            [--json] [--no-color]
```

**必须且只能**给 `--dry-run` 或 `--yes`，否则是用法错误（2）。

判据（两条必须同时成立）：

1. 没有任何进程映射它（扫描 `/proc/<pid>/maps`，排除自己）；
2. 注册表里没有活条目（心跳年龄 > `--silence`，或根本没有条目）。

`keel.disc` 本体按同一判据处理：只要它内部还有"活"条目（心跳未超时），即使没
有进程映射也先跳过——发布者刚崩的那几秒里，等心跳超时后再回收更保守。

#### 安全闸门

删除前检查"判定前提是否成立"：

* `/proc` 里是否有读不到的 `maps`（别人的进程/权限不足）；
* `/proc` 是否以 `hidepid=1/2` 或 `subset=pid` 挂载；
* 自己是否处在嵌套 PID namespace（`/proc/self/status` 的 `NSpid` 有多项）；
* 注册表段是否存在但不可读（无法确认"无活条目"）。

只要存在候选、或存在因注册表不可读而无法判定的对象，且任一前提不成立时，
`--yes` **拒绝删除**、返回 **1**、一个文件都不动。`--dry-run` 仍然列出候选并
提示"`--yes` 会拒绝"，返回 0（它本来就不删）。用 root + 完整 `/proc` 运行可
消除权限盲区（嵌套 PID namespace 除外）；确认风险后可以 `--force`，但**不推荐**。

`--force` 只跳过"可见性/注册表不可读"这两条前提，**不会**删：
有进程映射的段、注册表仍认为在线的通道。信号量任何情况下都不删（见 §5.3）。

#### 删除过程

1. 生成计划（候选 / 跳过及原因）；
2. 删除前**重新扫描** `/proc` 与注册表：复核时出现新映射、心跳转在线、
   文件消失的候选全部跳过；
3. 逐个 `lstat` 确认是普通文件，再 `unlink`；
4. 每个成功删除打印一行 `已删除 <name>（<size>，<kind>）`，最后给
   `汇总: 已删除 N 个，跳过 M 个，失败 K 个`。

#### `--json`

stdout 只有一个 JSON 对象，字段见 §3.5：`candidates[]`（计划要删）、`deleted[]`
（实际删了）、`skipped[]`（含 `verdict`/`stage`/`reason`）、`unverifiable[]`
（注册表不可读导致无法判定）、`failed[]`、`refusal`。文本模式与 JSON 模式从
**同一份** `GcReport` 渲染，不会出现"人看到的是 A、脚本读到的是 B"。
拒绝删除时 JSON 仍然完整（`result=refused`，退出码 1）。

#### `--shm-dir` 的限制

`--shm-dir` 只改变**文件枚举目录**；注册表固定按 `keel.disc` 从系统 shm 打开
（库的 `pal::ShmSegment` 只认名字，不认目录）。它主要用于测试/只读演练，
不要在"把 /dev/shm 挂到别处"的生产环境里依赖它做删除判断。

### 4.5 `analyze`

```
keel-cli analyze --record <file> [--top <n>] [--json] [--no-color]
```

统计：帧数、时长、平均帧率、每通道间隔 min/p50/p90/p99/max、载荷尺寸、序号
跳跃/倒退、E2E 有效/CRC 不符/缺失、间隔直方图、最大的 N 个间隔。
帧边界与 CRC 由 `recorder.h` 的 `Player` 负责；分位数复用 `metrics.h` 的定点
直方图（误差 ≤ 6.25%）。

E2E 判定不依赖 data_id：载荷 ≥ 12 字节、`length` 字段自洽、CRC32C 相符即视为
带 E2E；否则计入"无 E2E 头"（分不清裸载荷还是头损坏）。

### 4.6 `graph`

```
keel-cli graph --config <file> [--format dot|mermaid] [--out <file>] [--show-budget]
```

导出前跑 `deploy::Validate`：有 error 级诊断时不导出并返回 3。配置解析失败
返回 3；配置读不到或 `--out` 写不了返回 5。渲染逻辑与 `tools/graph_export.cc`
共用 `tools/graph_render.h`（因此两条命令的导出逐字节相同）。

`--config` 的格式按后缀自动选，与 `doctor` 同一套规则（见 §4.1）；YAML 部署图
同样能导出。

**安全开关画在通道节点上**：声明了非默认值的通道，节点标签会多一行
`auth=mac64 integrity=on`（DOT 用 `\n`，mermaid 用 `<br/>`）。默认值
（`auth=none` / `integrity=off`）**不标**——既不给既有图添噪声，也让"没有这一行"
恰好等于"这两个开关没开"。为什么必须画：它们改的是线格式（槽位内的 e2e 头 +
tag）与段布局（段尾 CRC 数组），看图的人看不见就会把这条通道当成普通通道。

## 5. 孤儿判定与误删风险

### 5.1 "无进程映射"到底看什么

`/proc/<pid>/maps` 是唯一能同时看到发布者和订阅者的地方（注册表只登记发布者）。
扫描时**排除自己**（`ls` 会 mmap 段头，`gc` 会 mmap 注册表），否则工具会把自己
当成使用者永远不敢删。

### 5.2 已知盲区（gc 会拒绝或保守处理）

| 盲区 | 检测方式 | gc 行为 |
| --- | --- | --- |
| 别人的进程 maps 读不到 | `unreadable_maps > 0` | 有候选时拒绝删除（1），`--force` 可越过 |
| `/proc` 挂载 `hidepid=1/2` | 解析 `/proc/mounts` | 同上 |
| `/proc` 挂载 `subset=pid` | 解析 `/proc/mounts` | 同上 |
| 嵌套 PID namespace | `/proc/self/status` 的 `NSpid` 项数 > 1 | 同上 |
| 注册表段损坏/打不开 | 段存在但 `valid()==false` / 打开失败 | 同上 |
| 整个 `/proc` 被伪造/替换（极端沙箱） | **无法检测** | 只能人工确认；`--force` 不是安全保证 |

### 5.3 信号量为什么永不删除

POSIX 命名信号量在 `/dev/shm` 里叫 `sem.keel.*`，**没有注册表条目**。更关键的
是 glibc 的 `sem_open` 实现：创建者 mmap 的是 `sem.XXXXXX` 这样的**随机临时
文件**（`/proc/maps` 里显示为 `sem.XXXXXX (deleted)`），最终名字只是它的硬链接。
因此"没有任何进程映射 `sem.keel.*`"**证明不了没人用它**——删掉可能拆掉一个
存活服务的唤醒通道（创建者继续用旧 inode，新客户端却打开一个新信号量，产生
split-brain）。

所以：`ls` 把无映射的信号量标成 `unknown`（⚠️，不列孤儿、不触发 `--strict`），
`gc` 一律跳过。需要清理时请人工确认"没有服务在跑"后 `rm -f`。

### 5.4 `gc` 最大的误删风险

**不是权限检查本身，而是"/proc 里根本没有那个进程"的不可检测盲区。**

具体来说：只要一个使用共享内存的进程**整条不出现在本进程的 `/proc` 视图里**，
`/proc/<pid>/maps` 扫描就看不到它，`unreadable_maps` 也会是 0，工具会认为
"没有进程映射"。`gc` 能识别 hidepid、`subset=pid`、嵌套 PID namespace 这三种
常见原因并拒绝删除，但识别不了"整个 `/proc` 被替换/过滤"的环境（某些沙箱、
自定义 procfs 视图、把 `/proc/1/...` 也伪造掉的容器运行时）。

第二位的风险是 **TOCTOU**：从最后一次扫描到 `unlink` 之间，仍可能有新进程
正好 `shm_open` + `mmap` 同一个名字。`gc` 用"删除前完整复核一遍"把窗口缩到
最小，但用户态无法做到"按 inode 原子删除"。因此 `--yes` 应只用于维护窗口内、
确认没有新进程会启动的场景。

实践建议：

* 优先在 root + 完整 `/proc` 的维护窗口运行 `gc --yes`；
* 先跑 `gc --dry-run` 人工核对候选清单；
* 不要在业务启动/重启期间运行；
* 非 root 时把预期当作"只读工具"：它会在有候选时拒绝删除，这是正确行为。

## 6. 测试

端到端测试：[`tests/cli_test.sh`](../tests/cli_test.sh)。它现场编译
`tests/cli_fixture.cc`（真实 Publisher/Recorder），把 6 条命令的文本输出、
JSON 结构、退出码与 `gc` 的三种安全场景都跑一遍，另外覆盖 `doctor --fix` 的
建议格式与验证等级、`top` 的过滤/排序、`gc --json` 的结构化清单、
`--version` 的 ABI 行、**YAML 部署图（按后缀自动选解析器）与 `auth` /
`integrity` 在 doctor / graph 两侧的表现**（含"YAML 与行式 DSL 的同构图导出
逐字节相同"）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target keel-cli -j 4
bash tests/cli_test.sh build
```

`gc` 的删除用例使用临时目录（假文件），不会动 `/dev/shm` 里的真实对象；
真实 `/dev/shm` 只做 `--dry-run` 验证（以及 `--leak` 夹具造的孤儿）。

## 7. 已知限制 / 后续

* `gc` 不清理信号量（§5.3）。
* `--shm-dir` 不改变注册表路径（§4.4）。
* **配置格式按后缀选**（`.yaml`/`.yml` → YAML，其余 → 行式 DSL）：后缀与内容
  不一致时会用错解析器并失败（错误信息里写明按哪种格式解析的）。没有
  `--config-format` 之类的显式覆盖开关——两套格式并存本身是要还的技术债，
  不该再用一个开关把它固化成长期用法（见 §7 最后一条）。
* **`doctor` 判不了"密钥在不在"**：它只能报告"这份图要求哪些通道被认证"。确认
  密钥注入要看装配侧（`Context::Build` 的 `E_CONTEXT_AUTH_KEY_MISSING`）。
  顺带一条现状：`keel-run`（`runtime.h`）目前不注入 `auth_keys`，所以**任何**
  声明了 `auth` 的图用 `keel-run` 都起不来——这是装配侧的缺口，不是 CLI 的。
* `analyze` 的分位数是直方图上界（保守高估，误差 ≤ 6.25%），不是原始样本精确值。
* `doctor --fix` 的"已验证"等级只覆盖能在一个进程内安全复现的修复（提 rlimit 后
  重试调度/锁页）。需要 root 或重启的修复一律标"未验证"——这是刻意的：一条
  "看起来对但没人验证过"的命令，比没有命令更危险。
* 还没有 `ls --watch`；如果有监控需求，按现有 `schema` 约定追加即可。
* 设计稿 `docs/02-api.md` §14 U-19 的 14 条 `keel` 命令，现有 6 条命令里只有
  5 条对应得上（`gc` 是新增的回收命令）；本工具优先把"看得见/看得懂/敢清理"
  做扎实，而不是堆命令名。
