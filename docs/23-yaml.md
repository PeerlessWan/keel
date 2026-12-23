# 23 · 部署配置的 YAML 子集：语法、错误与到 GraphSpec 的映射

> 平台：Linux（x86-64）。验证状态：已验证。最后同步：2026-12-17。
> 说明：x86-64 真机（GCC 13.3，Release `-O2 -Wall -Wextra -Werror`；另跑 Debug + ASan/UBSan）。

## 1. 结论摘要

`include/keel/yaml.h` 是一个 header-only 的 YAML **子集**解析器，把 `docs/02-api.md` §5 里那种 YAML 部署配置读成 `keel::deploy::GraphSpec`，再交给同一个 `deploy::Validate()`。它不依赖 yaml-cpp、不依赖 PAL、不抛异常、不修改 `config.h`。

| 能力 | 状态 | 证据 |
|---|---|---|
| 缩进嵌套 / `key: value` / 块列表 `- item` / 行内列表 `[a, b]` | 已实现 | `yaml_test` 完整配置 + 行内/块列表等价用例 |
| 整数 / 浮点 / 布尔 / 字符串 / null 类型推断 | 已实现 | `8` `"8"` `true` `1e3` `.5` `null` 逐类型断言 |
| 注释、空行、CRLF、孤立 CR、UTF-8 BOM | 已实现 | 同一份完整配置分别用 LF / CRLF / 孤立 CR / BOM 解析 |
| 缩进错误（Tab / 跳级 / 不对齐）带行列号 | 已实现 | 每类一条断言，列号精确到字节 |
| 字段错误（重复键 / 类型不匹配 / 未知键 / 越界）带行列号 | 已实现 | 语法层与语义层共用 `ParseError` + `Format()` |
| 映射到 `GraphSpec` 并通过 `deploy::Validate` | 已实现 | 完整配置映射后 `Validate` 零诊断（连警告都没有） |
| 明确不支持的语法逐个报错 | 已实现 | `|` `>` `&` `*` `!!` `{}` `---` `...` `%` `?` `@` 反引号、多行标量 |
| 失败时不返回半成品 | 已实现 | `ParseDeploymentYaml` 失败时 `graph` 保持调用前的值 |
| 逐通道安全开关（`auth` / `integrity` / `encrypt`） | 已实现 | `auth: mac64` / `integrity: on` / `encrypt: aead` 映射到 `ChannelSpec`；默认关；非法值与大小写错误带行列号（§5.2.1） |
| 汇聚 `merge_from` | 已实现 | 输出通道列出输入通道名；运行期由所属进程装配 Merger。汇聚输出不得再声明普通发布者 |
| 降级链（`degradations:`） | 已实现 | YAML 声明 → `Deployment::degradations`（直接复用 `config::DegradationSpec`）→ `supcfg::Validate` / `Build`；非法级别名、动作未注册、重复 `(from,to)`、`confirm_ms=0` 等在 Build 期**带 YAML 行号**拒绝（§5.6、[19 §8.9](19-supervisor.md)） |
| 执行器 `policy: deadline`（`SCHED_DEADLINE` 带宽） | 已实现 | `deadline_runtime_ns` / `deadline_period_ns`（纳秒）映射到 `ExecutorSpec`；缺键 / 与 policy 矛盾 / runtime 越界都带行列号；period 的宿主区间留给 Build 期（§5.5.1、[42 §11.7](42-sched-attrs.md)） |
| 规模 | 1 个头文件 ~2.9k 行 + 2 个测试（`yaml_test` 386 项 / `yaml_degradation_test` 221 项） | `tests/yaml_test.cc`、`tests/yaml_degradation_test.cc` |

**一句话结论**：语法子集是刻意画死的，边界外**一律报错**。最危险的失败不是“加载失败”，而是“加载成功但行为不是你以为的那样”，所以这里没有“尽力猜”的分支。

## 2. 定位：为什么另起 `keel::yaml`

`include/keel/config.h` 的行式 DSL 已经能覆盖 `GraphSpec` 的全部字段，且有 370 项断言。但 `docs/01-architecture.md` §5.3、`docs/02-api.md` §5.3 描述的是 YAML：

```yaml
deployment:
  profiles:
    vehicle:
      processes:
        - name: perception
          executors:
            - {name: io, type: dedicated, cores: [2], policy: SCHED_FIFO, priority: 80}
          transport: {intra: direct, inter: shm}
```

`executors` / `profiles` / `degradations` / `watchdog` / `transport` 都有字段。`transport: shm|udp` 可以加载；`quic` 在没有 `KEEL_WITH_NGTCP2` 时直接报「未构建」。`memory.pool.chunk_sizes` 仍然报错。见 `tests/gap_a_test.cc` 与 `tests/gap_c_test.cc`。

1. **语法**：把 YAML 子集读成树，给出可定位的错误——这是 `yaml.h` 做的事；
2. **语义**：把树映射到 `GraphSpec`，能映射的映射，映射不了的**报错而不是丢弃**——这也是 `yaml.h` 做的事，外加 `Deployment::process_cores` 这个旁路表。

两套格式并存是现实，不是理想：`config.h` 有 370 项断言，改它的风险远大于新增一个独立命名空间。`keel::yaml` 只为 `config::DegradationSpec` 这一个 POD include `config.h`（§5.6：降级声明必须与行式 DSL 同一类型，否则校验逻辑就要写两遍），不调用它的任何解析函数；也**不** include `supervisor_config.h` / `supervisor.h`——语法层不依赖执行层。`config.h` 不知道 `yaml.h` 存在。

## 3. 支持的子集（完整清单）

### 3.1 语法

| 语法 | 写法 | 说明 |
|---|---|---|
| 注释 | `# 到行尾` | `#` 在行首、或前面是空白、且不在引号内才生效；`"a # b"` 里的 `#` 是内容 |
| 空行 | 任意空白 | 忽略 |
| 映射 | `key: value` | 冒号后必须是空白或行尾；键可以加引号 |
| 嵌套 | 换行 + 更深缩进 | 见 §3.2 |
| 块列表 | `- item` / `- key: value` | `- ` 之后可以直接起一个映射 |
| 行内列表 | `[a, b, c]`、`[[1, 2], [3]]` | 支持嵌套；元素可以是标量或带引号的字符串 |
| 空值 | `key:` / `null` / `~` | `NodeKind::kNull` |
| 字符串 | 裸词、`"..."`、`'...'` | 双引号支持 `\\ \" \/ \n \t \r \0 \a \b \f \v \xNN \uNNNN`；单引号里 `''` 表示一个 `'` |
| 布尔 | `true/True/TRUE`、`false/False/FALSE` | 大小写不敏感（YAML core schema 的六种写法） |
| 整数 | `[+-]?[0-9]+` | 64 位有符号；溢出**报错**，不截断 |
| 浮点 | `[+-]?(digits[.digits]\|[.digits])([eE][+-]?digits)?` | 例如 `1e3`、`.5`、`2.`、`-1.5e-2` |

一份完整例子（`tests/yaml_test.cc` 里的 `FullDeploymentText()`）：

```yaml
version: 1
cpu_threshold: 0.85

channels:
  - name: points          # 点云通道
    payload_bytes: 320
    history: 8
    delivery: queue
    subscribers: 2
    many: false            # 保留键：只能写 false（多发布者未实现，见 §5.2）
  - name: objects
    payload_bytes: 1024
    history: 4
    delivery: latest
    subscribers: 1

processes:
  perception:
    cores: [0, 1]         # 语法上接受并校验，但不进 GraphSpec（见 §5.4）
    memory_bytes: 1048576
  planning:
    cores: [2]
    memory_bytes: 1048576

components:
  - name: lidar
    process: perception
    period_ms: 10
    wcet_us: 2000
    outputs: [points]
  - name: detector
    process: perception
    period_ms: 20
    wcet_us: 5000
    inputs: [points]
    outputs: [objects]
    input_delivery:
      points: queue
  - name: planner
    process: planning
    period_ms: 50
    wcet_us: 5000
    inputs: [objects]
```

### 3.2 缩进规则（本文件最“不 YAML”的地方）

真实 YAML 允许子块缩进任意多于父级、也允许 3 空格；本实现为了**能判定“跳级/不对齐”**，采用严格规则：

1. 缩进只能用空格。行首出现 Tab 直接报错，列号指向 Tab。
2. 缩进单位取**首个缩进行的空格数**，只允许 **2 或 4**；整份文件统一。
3. 子块缩进必须恰好等于 `父级缩进 + 单位`。多一格是“缩进跳级”，少一格是“缩进不对齐”。
4. `- key: value` 的映射缩进是 `-` 的列 + 2（对齐 `- ` 之后的第一个字符），这是唯一不按单位走的缩进；它的子块仍然按“该映射缩进 + 单位”。
5. 同一映射/列表里的兄弟节点必须严格对齐。

2 空格风格（最常用）：

```yaml
channels:
  - name: points        # '-' 在第 3 列，映射键从第 5 列开始
    payload_bytes: 320  # 与 name 对齐
```

4 空格风格同样支持，但注意 `- ` 之后的映射键对齐在 `-` 的列 + 2，子块再 + 4：

```yaml
components:
    - name: detector    # '-' 在第 5 列，映射键从第 7 列开始
      inputs:           # 与 name 对齐
          - points      # inputs 的子块：6 + 4 = 10 空格
```

第 3 条是“合法 YAML 也可能被拒”的主要来源：例如 4 空格单位下把 `- points` 写在 8 空格。这是刻意取舍——**宁可拒绝并给出精确的“应为 10 空格”，也不要猜**。§10 会讨论这个代价。

### 3.3 标量类型推断

只对**未加引号**的标量生效；加引号一律是字符串。

| 字面量 | 类型 | 说明 |
|---|---|---|
| `null` / `Null` / `NULL` / `~` / `key:` | 空值 | 字段位置上的空值由映射层报“期望 X，实际是空值” |
| `true` / `True` / `TRUE` / `false` / `False` / `FALSE` | 布尔 | |
| `[+-]?[0-9]+` | 64 位有符号整数 | `+5` = 5，`010` = 十进制 10（不按八进制） |
| `[+-]?(digits[.digits]\|[.digits])([eE][+-]?digits)?` | `double` | `1e3`、`.5`、`2.` 都是浮点 |
| 其余裸词 | 字符串 | `latest`、`points`、`two words` |

两条容易踩的规则：

* **以数字开头、且只由数字/符号组成的裸词按数字处理**：`0x10`、`0b101`、`1_000`、`1e400` 都**报错**，不会悄悄降级成字符串。理由：一旦字符串化，错误会推迟到语义层，甚至可能因为字段本身是字符串而被接受。
* 想表达 `"8"` 这种字符串必须加引号（`"8"` / `'8'`）。`8` 是整数——这正是任务要求的推断规则。

### 3.4 明确不支持（出现即报错）

| 语法 | 报错信息（节选） |
|---|---|
| 多行字符串 `|` / `>` | `不支持多行字符串（| / >）；请用 "..." 写单行字符串` |
| 锚点 `&name` | `不支持锚点（&name）` |
| 别名 `*name` | `不支持别名（*name）` |
| 标签 `!!type` / `!type` | `不支持标签（!!type / !type）` |
| 流式映射 `{a: b}` | `不支持 flow mapping（{a: b}）；请用缩进映射` |
| 文档分隔符 `---` / `...` | `不支持文档分隔符 "---"；一个文件只能有一份顶层映射` |
| 指令 `%YAML` / `%TAG` | `不支持 YAML 指令 "%YAML"` |
| 多行标量（`key:` 换行后写裸标量） | `期望 "key: value" 或 "- item"，实际是 "name"：不支持多行标量` |
| 显式键 `? key` | `不支持显式键（? key）` |
| 保留字符 `@` / 反引号开头的标量 | `保留字符 "@" 不能出现在未加引号的标量开头` |
| 非十进制整数 `0x` / `0b` / `0o` | `不支持 0x/0b/0o 进制的整数 "0x10"；请写成十进制` |
| 数字分隔符 `1_000` | `不支持数字分隔符 "_"："1_000"` |
| 未加引号字符串里的 `": "` | `未加引号的字符串里出现 ":"（后跟空白或行尾）；请用引号包起来` |

## 4. 错误模型与真实错误信息

所有错误都是 `keel::yaml::ParseError{line, column, message}`，行列从 1 起算、列按字节计；`Format()` 输出稳定的一行：

```text
第 7 行第 3 列: 期望 ":"，实际是 "-"
```

### 4.1 任务要求的 8 类错误（`yaml_test` 逐条断言，下面是真实输出）

| # | 输入要点 | 真实错误信息 |
|---|---|---|
| 1 | 行首 Tab 缩进 | `第 2 行第 1 列: 缩进中出现 Tab 字符；YAML 只允许空格缩进` |
| 2 | 缩进跳级（2 → 6，应为 4） | `第 3 行第 7 列: 缩进跳级：字段 "perception" 之后应缩进 4 空格（父级 2 + 缩进单位 2），实际是 6 空格` |
| 3 | 映射里出现平级列表项（缺冒号） | `第 3 行第 3 列: 期望 ":"，实际是 "-"：列表项不能与映射键同级` |
| 4 | 重复键 | `第 4 行第 5 列: 重复的键 "history"（首次出现在第 3 行）` |
| 5 | 类型不匹配（`"320"` 给整数） | `第 3 行第 20 列: "channels[0]" 的字段 "payload_bytes" 期望非负整数，实际是字符串 "320"` |
| 6 | 未知顶层键 | `第 2 行第 1 列: 未知的顶层键 "chanels"；支持的顶层键：version、channels、components、processes、cpu_threshold` |
| 7 | 未闭合的 `[` | `第 5 行第 13 列: 行内列表缺少收尾的 "]"（开头在第 5 行第 13 列）` |
| 8 | 非法缩进对齐（从 4 退回 3） | `第 4 行第 4 列: 缩进不对齐：第 4 行缩进 3 空格，所在的映射缩进 2 空格，缩进单位 2 空格` |

### 4.2 其它常见错误

```text
第 3 行第 20 列: 整数 "99999999999999999999" 超出 64 位有符号整数范围
第 3 行第 20 列: 不支持 0x/0b/0o 进制的整数 "0x10"；请写成十进制
第 5 行第 5 列: "channels[0]" 里未知的键 "histroy"；支持的键：name、payload_bytes、history、delivery、subscribers、many、auth、integrity
第 2 行第 5 列: "channels[0]" 缺少必填键 "name"
第 5 行第 11 列: "channels[0]" 的字段 "auth" 只能是 "none"、"mac32" 或 "mac64"，实际是 "sha256"；取值区分大小写，只能写成小写
第 5 行第 16 列: "channels[0]" 的字段 "integrity" 只能是 "off" 或 "on"，实际是 "onn"；取值区分大小写，只能写成小写（true/false 也不接受）
第 5 行第 16 列: "channels[0]" 的字段 "integrity" 期望字符串 "off" 或 "on"，实际是布尔值 true；请写成 integrity: on / integrity: off
第 6 行第 10 列: "components[0]" 的 input_delivery["p"] 只能是 "latest" 或 "queue"，实际是 "drop"
第 3 行第 12 列: "processes[p]" 的字段 "cores" 期望整数列表（[0, 1]），实际是整数 0
第 1 行第 1 列: 顶层键 "transport" 只能是 shm、udp、quic 或 rdma；quic / rdma 在未打开对应选项时加载期报「未构建」
第 2 行第 11 列: "profiles" 期望映射（profile 名: {executor, overrides}），实际是列表；写法见 docs/36-profiles.md §2
```

### 4.3 一次报全与错误上限

* 语法层：出错的块整体跳过，后续块继续解析；未闭合的列表/字符串只影响当前行。
* 语义层：每个字段独立检查，一个 `channels[i]` 里的多个问题一次报完（但该条目不会写进 graph）。
* 单次最多 100 条（`detail::kMaxErrors`），超出后继续解析但不再追加；不返回半成品。

## 5. 映射到 GraphSpec

```cpp
namespace keel::yaml {

inline ParseResult Parse(const std::string& text);              // 语法 + DOM
inline DeploymentResult ParseDeployment(const std::string& text);  // 语法 + 映射
inline bool ParseDeploymentYaml(const std::string& text, deploy::GraphSpec* graph,
                                std::vector<ParseError>* errors);
}
```

`ParseDeploymentYaml` 成功时 `*graph` 可以直接交给 `deploy::Validate()`；失败时返回 false，`*errors` 至少一条，`*graph` **不被修改**。

### 5.1 顶层字段

| 键 | 类型 | 映射到 | 说明 |
|---|---|---|---|
| `version` | 整数 | `Deployment::version` | 可选；写了就必须是 `1` |
| `cpu_threshold` | 数字 | `GraphSpec::cpu_threshold` | 可选；必须在 `(0, 1]`，否则报错（`Validate` 会静默回落默认值，所以在这里拦住） |
| `channels` | 列表 | `GraphSpec::channels` | 见 §5.2 |
| `components` | 列表 | `GraphSpec::components` | 见 §5.3 |
| `processes` | 映射 | `process_pool_bytes` + `Deployment::process_cores` | 见 §5.4 |
| `executors` | 列表 | `GraphSpec::executors` | 见 §5.5；字段与校验见 [35 执行器](35-deploy-cores.md) |
| `component_executor` | 映射：组件名 → 执行器名 | `GraphSpec::component_executor` | 见 §5.5 |
| `profiles` | 映射：profile 名 → `{executor, overrides}` | `Deployment::profiles` → 物化进 `GraphSpec` | 语义在 `profile.h`，见 [36 profiles](36-profiles.md) |
| `degradations` | 列表：每条一个触发源 | `Deployment::degradations`（`config::DegradationSpec`） | 语义在 `supervisor_config.h`，见 §5.6 |

顶层未知键报错。`transport` 已映射到 `GraphSpec`（`shm` / `udp` / `quic`）。`memory.pool.chunk_sizes` 与 `watchdog` 仍拒绝，不静默忽略。

### 5.2 `channels[]`

| 键 | 必填 | 类型 | 默认 |
|---|---|---|---|
| `name` | 是 | 非空字符串 | — |
| `payload_bytes` | 是 | 非负整数 | — |
| `delivery` | 是 | `latest` / `queue` | — |
| `history` | 否 | 非负整数 | 1（`ChannelSpec` 默认值） |
| `subscribers` | 否 | 非负整数 | 1 |
| `many` | 否 | 布尔，**只接受 `false`** | false |
| `auth` | 否 | `none` / `mac32` / `mac64` | `none` |
| `integrity` | 否 | `off` / `on` | `off` |
| `notify` | 否 | 布尔 | false |
| `encrypt` | 否 | `none` / `aead`（也接受布尔） | 关 |
| `merge_from` | 否 | 字符串列表 | 空 |

`history=0`、`payload_bytes=0` 这类**语义**范围不在解析器里重复实现，交给 `deploy::Validate()` 报 `E_INVALID_HISTORY` / `E_INVALID_PAYLOAD`——两套格式共用同一套图语义，避免解析器与 `Validate` 漂移。

`many` 也一样：解析器接受这个键（旧文件不会因为多了一个键就"格式错误"），但**语义上只接受 `false`**。写 `many: true` 是"声明多发布者"，而数据面是单写者环、运行期没有多发布者实现，因此 `deploy::Validate()` 报 error 级 `E_MANY_UNSUPPORTED`（无论这条通道有几个发布者）。多源请拆成多条通道再用显式汇聚组件（`merger.h` 的 `Merger`），见 [44 §6](44-merger.md)。

#### 5.2.1 `auth` 与 `integrity`（逐通道安全开关）

```yaml
channels:
  - name: commands
    payload_bytes: 40
    history: 8
    delivery: queue
    subscribers: 1
    auth: mac64        # none | mac32 | mac64，默认 none
    integrity: on      # off | on，默认 off
```

两个词都**精确匹配、区分大小写**（`MAC64` / `Mac64` / `ON` 全部拒绝，错误里写明"只能写成小写"）。这与 `delivery` / `policy` / `type` 的既有约定一致：同一个词在 C++ 部署图里只能是小写，两套格式不该有两种拼法。`integrity` 也**不接受** `true` / `false`——`on` / `off` 才是部署决策的写法，写成布尔的会得到"请写成 integrity: on / integrity: off"。

| 键 | 落到 | 参与段布局 | 需要密钥 |
|---|---|---|---|
| `auth: mac32/mac64` | `ChannelSpec::auth` | 槽位内 `payload + 12 + tag`（mac64 +20 B，mac32 +16 B） | **是**（`ContextOptions::auth_keys`） |
| `integrity: on` | `ChannelSpec::integrity` | 段尾 `AlignUp(depth × 4, 64)` 的 CRC-32C 数组（槽位大小不变） | 否 |
| `encrypt: aead` | `ChannelSpec::encrypt` | 槽内 `[密文][16 B tag]`；ChaCha20-Poly1305 | **是**（装配层注入 16 B，不进 YAML） |

**YAML 只声明模式，密钥永远不进 YAML**（[38](38-e2e-auth.md) §4 的结构性决定：写进部署图的密钥会被复制、打印、进日志、进版本库）。于是 `auth: mac64` 在 YAML 里是**可声明但不可自足**的：

* `deploy::Validate` 通过（它只关心图：模式合法、`payload_bytes <= 65535`、`mac32` 给 `W_AUTH_MAC32_WEAK`）；
* `Context::Build` 会逐通道查 `AuthKeyring`，缺钥直接失败 `E_CONTEXT_AUTH_KEY_MISSING`（含通道名与"**不会**降级成 auth=none"），**不是**静默不认证。

这条分工是刻意的，而且**三层工具的行为各不相同**（实测见 §9.1）：

| 命令 | 走到哪一层 | `auth: mac64` 但本机没有密钥时 |
|---|---|---|
| `keel-cli doctor --config f.yaml` | `ParseDeployment` → `deploy::Validate` + 预算 | **通过**（不碰 `Context::Build`，不读密钥） |
| `keel-cli graph --config f.yaml` | 同上 + 导出 | **通过**（图是合法契约，密钥不是它的事） |
| `keel-run --config f.yaml --print-plan` | 同上 + `BuildLaunchPlan` | **通过**（只算计划，不建段） |
| `keel-run --config f.yaml --seconds 1` | 上面 + `Context::Build` | **失败**：`ERROR E_CONTEXT_AUTH_KEY_MISSING: 通道 "commands" 声明了 auth=mac64，但装配层没有为它注入 16 B 密钥……**不会**降级成 auth=none` |

如果反过来（让静态校验因为"本机没有密钥文件"报错），CI 就会在没有密钥的环境里永久红——而它本来根本不需要密钥：密钥是**装配**的输入，不是**图**的属性。

**这是不是伪能力？**——不是，但它是**半截能力**，边界必须写清：YAML 能表达的是"这张图要求这条通道被认证"，这是一份**契约**（评审、审计、`keel-cli doctor` / `graph`、生成物都能看见），而不是"已经保护好了"。密钥注入必须由装配层完成。真正不可接受的是另一种设计：YAML 里写密钥（泄密）或"声明了但跑起来悄悄不认证"（假保护）。当前实现两头都不占。反向的代价是：一份只在 YAML 里写了 `auth: mac64` 的图**跑不起来**，这恰好是最安全的失败方式——它不会给你一个以为受保护、实际裸奔的进程。

`integrity: on` 不需要任何外部材料，因此是**完全自足**的：YAML 声明即可端到端生效（`channel.h` 的 CRC 数组、段头开关、两端一致性检查全部自动）。两端开关不一致时 `Subscriber::Open` 直接失败，不会降级成不校验（[45](45-ring-integrity.md)）。

**预算跟着开关走**，所以"图校验通过、建段失败"不会发生：`E_POOL_TOO_SMALL` 与建段用的是同一个函数（`dp::Ring::RequiredBytes`）。通道段的读者数是应用订阅者再加 2 个调试读者页。真实输出（`tests/yaml_test.cc`，`memory_bytes: 17408` 配 `history: 8 / payload_bytes: 64 / subscribers: 1`，`integrity: on`）：

```text
ERROR E_POOL_TOO_SMALL: 进程 "perception" 声明的内存池 17408 B 不足：需要 17472 B（"points" 8 槽 × 64 B（含槽位 CRC 数组 +64 B） × 1 读者 = 17472 B）
```

同一条通道把 `integrity` 改回 `off`（或删掉这一行）时，17408 B 恰好够用、零诊断。多出来的 8192 B 是两个调试读者页，不是完整性开关。`keel-cli doctor` / `graph` 的资源预算（`budget.h`）也按逐通道开关算，与这里的口径一致。

两个开关**正交、可同开**：`auth` 的开销在槽位内、`integrity` 的在段尾；同开时两份 CRC 都算（[45](45-ring-integrity.md) §5 讨论了这份重复付费什么时候值得）。

### 5.3 `components[]`

| 键 | 必填 | 类型 | 默认 |
|---|---|---|---|
| `name` | 是 | 非空字符串 | — |
| `process` | 是 | 非空字符串 | — |
| `period_ms` | 是 | 数字 | — |
| `wcet_us` | 否 | 数字 | 1000（`ComponentSpec` 默认值） |
| `let` | 否 | 布尔 | false |
| `jitter_bound_ms` | 否 | 数字 | 0 |
| `inputs` / `outputs` | 否 | 字符串列表 | 空 |
| `input_delivery` | 否 | 映射：通道名 → `latest`/`queue` | 空 |
| `executor` | 否 | 非空字符串（执行器名） | 空 = 不绑核、`SCHED_OTHER`；见 §5.5 |

`period_ms <= 0`、`wcet_us < 0`、LET 输入用 `latest`、历史深度不足、调度环、多发布者……全部由 `deploy::Validate()` 判定（错误码 `E_INVALID_TIMING`、`E_LET_DELIVERY_LATEST`、`E_CYCLE`、`E_MULTI_PUBLISHER`、`E_MANY_UNSUPPORTED` 等）。

### 5.4 `processes.<name>`

| 键 | 类型 | 映射到 |
|---|---|---|
| `memory_bytes` | 非负整数 | `GraphSpec::process_pool_bytes[name]` |
| `cores` | 整数列表 | `Deployment::process_cores[name]`（**不进 GraphSpec**） |

`cores` 是设计稿里真实存在的部署约束，但 `GraphSpec` 没有核绑定字段（`config.h` 文件头对此有说明：写了 `cores` 会报未知键，而不是静默丢弃）。YAML 层没有把它丢掉，而是保留在 `Deployment` 的旁路表里，装配器可以取用。`ParseDeploymentYaml(..., GraphSpec*, ...)` 只返回 `GraphSpec`，需要 `cores` 的调用方用 `ParseDeployment()` 拿 `Deployment`。

需要**受校验**的绑核请改用 §5.5 的 `executors`：`processes.<name>.cores` 只作信息保留，不进 `GraphSpec`、也不参与 `deploy::Validate()`。两者不合并、不互相推导（避免“两个来源、各说一套”）。

### 5.5 `executors[]` 与 `component_executor`

| 键 | 必填 | 类型 | 默认 |
|---|---|---|---|
| `name` | 是 | 非空字符串 | — |
| `type` | 否 | `thread` / `isolated` / `pool` | `thread` |
| `cores` | 否 | 整数列表，每项 `[0, 4096]` | 空 = 不绑核 |
| `policy` | 否 | `other` / `fifo` / `rr` / `deadline` | `other` |
| `priority` | 否 | `fifo`/`rr` 要求 `1..99`；`other`/`deadline` 必须 `0` | 0 |
| `stack_kb` | 否 | 非负整数；`0` = 平台默认 | 0 |
| `nice` | 否 | `-20..19`；只有 `other` 能用 | 0 |
| `deadline_runtime_ns` | 否 | 非负整数（**纳秒**） | 0 = 不声明；`policy: deadline` 时必填 |
| `deadline_period_ns` | 否 | 非负整数（**纳秒**） | 0 = 不声明；`policy: deadline` 时必填 |

```yaml
executors:
  - name: rt
    type: isolated
    cores: [3]
    policy: fifo
    priority: 80
    stack_kb: 256
  - name: mix                  # SCHED_DEADLINE：多个环共用一颗核时的带宽合同
    cores: [4]
    policy: deadline
    deadline_runtime_ns: 200000   # 200 µs（内核下限 1024 ns）
    deadline_period_ns: 1000000   # 1 ms（隐式 deadline = period）
component_executor:
  detector: rt
```

“组件 → 执行器”有两种等价写法：写在组件里（`components[].executor: rt`）或写在顶层
`component_executor`（`detector: rt`）。**同一个组件两处都写是错误**，不是“后者覆盖”。

`type` / `policy` 的取值在**解析期**就查一次（带行列号），`deploy::Validate()` 再查一次
（服务于程序化构造图的调用方）；核号越界、非 root 请求 `fifo` 只能在 Build 期
（`ExecutorHost`）发现。分层的原因与全部错误码见 [35 §2 / §8](35-deploy-cores.md)。

#### 5.5.1 `policy: deadline` 的带宽（`SCHED_DEADLINE`）

YAML 能表达 DL，靠的就是上面最后两个键。语义与内核边界见 [42 §11](42-sched-attrs.md)；
这里只写配置面的三件事。

**单位是纳秒，不换成微秒。** 两个键与 `ExecutorSpec::deadline_runtime_ns` /
`deadline_period_ns` **逐字同名**（本块的 `stack_kb` / `priority` / `nice` 也都是同名字段），
本文件的约定是“键名自带单位”（`period_ms`、`wcet_us`、`timeout_ns`），不存在一个全局
默认单位。更深一层的原因是内核的 runtime 下限是 **1024 ns**：µs 既不能整除表达 1.024 µs，
又会把 `1024 ns` 逼成 `1 µs`（非法）或 `2 µs`（翻倍）。纳秒也是
`executor_plan.h` 映射到 `ScheduleConfig` 的单位，零换算才能逐位对齐。读取用
`ReadUint64` 而不是 `ReadSize`：字段类型是 `uint64_t`，而 32 位目标上的 `size_t`
装不下 5 s 的纳秒数（与 `services[].timeout_ns` 是同一个理由）。

**判据分三层，YAML 只判与宿主无关的部分**：

| 判据 | 在内核里的性质 | 谁判 |
|---|---|---|
| 缺键 / 写 0 / `policy` 不是 deadline 却给了非 0 带宽 | 配置自相矛盾 | **YAML 层**（本节；`deploy::Validate` 对程序化构造的图再判一次） |
| `runtime < 1024 ns`、`runtime > period` | 内核固定规则，任何宿主都 `EINVAL` | **YAML 层**（本节）+ `deploy::Validate` |
| `period` 落在 `[100 µs, 4 s]` 之外 | 宿主 sysctl（`sched_deadline_period_{min,max}_us`，默认 100 µs / 4 s）：调过的机器可以合法 | **Build 期**（`BuildExecutorPlan` 读实际值 → `E_EXECUTOR_DEADLINE_PERIOD_RANGE`） |
| 同一颗核上的带宽和 > 100% | 内核按 root domain 准入，单核保证不成立 | **Build 期**（`W_EXECUTOR_DEADLINE_CORE_BW`，警告） |
| 权限 / 准入（`EPERM` / `EBUSY`） | 运行期事实 | **运行期**（`sched_setattr` → 降级，记 `priority_error`） |

`period` 的默认区间**没有**写成 YAML 层的硬错误，是刻意的：`[100 µs, 4 s]` 只是默认
sysctl，写死在静态层会把“确实调过内核参数的机器”误拒，而放过与否只有宿主知道。
错误消息里照样把这个边界写出来，让人知道该填什么（真实输出，第 4 行第 26 列是
`deadline_runtime_ns` 的值）：

```text
第 4 行第 26 列: "executors[0]" 的 deadline_runtime_ns=1023 低于内核下限 1024 ns（__checkparam_dl 的固定粒度：实测 1023 拒 / 1024 过，与 period 无关）：sched_setattr 会返回 EINVAL。边界：runtime ≥ 1024 ns 且 runtime ≤ period（本实现取 deadline = period）；period 默认 ∈ [100 µs, 4 s]，实际区间由宿主 sched_deadline_period_{min,max}_us 决定，Build 期按实际值校验
```

另外两类错误（都带行列号；完整用例见 `tests/yaml_test.cc` 的
`TestExecutorDeadlineBandwidth`）：

```text
# policy: deadline 只写了一个键 → 指向 policy 的值（第 3 行第 13 列）
第 3 行第 13 列: "executors[0]" 的 policy=deadline 缺少带宽声明 deadline_period_ns（两个键必须同时写、单位纳秒、都 > 0）：内核按 runtime/period 分配 DL 带宽，缺一个（或写 0）sched_setattr 会直接 EINVAL。边界：……

# policy: fifo + 非 0 带宽 → 指向第一个带宽键（第 5 行第 26 列）
第 5 行第 26 列: "executors[0]" 的 policy=fifo 却声明了 deadline_runtime_ns=200000 / deadline_period_ns=1000000：这两个键只对 policy=deadline（SCHED_DEADLINE）有效，别的策略下它们不会生效——把 policy 改成 deadline，或删掉这两个键（0 = 不声明）。边界：……
```

不写这两个键时，`GraphSpec::executors` 与加入它们之前**逐字段相同**（`deadline_*` 保持 0，
`deploy::Validate` 不会凭空报 DL 诊断）；`policy: other` 显式写 0 也放行——0 的含义是
“不声明”，与 `E_EXECUTOR_DEADLINE_CONFLICT` 的口径一致。

合法用例的端到端链路（`yaml_test` 逐项断言）：

```text
policy: deadline + runtime=200000 / period=1000000
  → ParseDeployment（无错误）
  → ExecutorSpec{deadline_runtime_ns=200000, deadline_period_ns=1000000}
  → deploy::Validate（无 error）
  → BuildExecutorPlan（binding.policy=kDeadline, priority=0）
  → ToScheduleConfig（ScheduleConfig{policy=kDeadline, deadline_*=同值}）
  → ScheduleConfigError == ""（调度层接受）
```

### 5.6 `degradations[]`（降级链）

```yaml
degradations:
  - trigger: "imu.timeout"      # 触发源名：Supervisor::Report() 的第一个参数
    levels:                     # 链的每一步，按声明顺序
      - from: normal
        to: degraded
        confirm_ms: 50          # 确认窗（必填，语义上必须 > 0）
        actions: [reduce_rate]  # 今天只能有 1 个动作名（见下）
      - from: degraded
        to: safe_stop
        confirm_ms: 100
        actions: [safe_stop]
    recovery:                   # 可选：一条恢复规则
      from: safe_stop
      to: normal
      hold_ms: 500              # 恢复窗口（必填，<= Options::recovery_hold_ns）
      actions: [resume_rate]
```

| 键 | 必填 | 类型 | 落到 `config::DegradationSpec` |
|---|---|---|---|
| `trigger` | 是 | 非空字符串 | `name`（= `Supervisor::Report` 的触发源名） |
| `levels[]` | 是（非空） | 列表 | 每项展开成**一条**声明 |
| `levels[].from` / `.to` | 是 | 级别名：`normal` / `degraded` / `safe_stop` / `emergency`（区分大小写） | `from` / `to`；方向由语义层判（`from < to` 降级、`from > to` 恢复） |
| `levels[].confirm_ms` | 是 | 非负整数（语义要求 `> 0`） | `confirm_ms`（语义层换算成 `confirm_ns`） |
| `levels[].actions` / `.action` | 是 | `[name]` 或 `name` | `action`（动作名，应用在 `ActionTable` 里注册） |
| `recovery` | 否 | 映射 | 展开成一条**恢复规则** |
| `recovery.from` / `.to` | 是 | 同上 | `from` / `to` |
| `recovery.hold_ms` | 是 | 非负整数（语义要求 `> 0` 且 `<= Options::recovery_hold_ns`） | `confirm_ms`（恢复规则的申报确认窗） |
| `recovery.actions` / `.action` | 是 | 同上 | `action`（由应用在级别回调里执行，见 `supcfg::FindRecoveryRule`） |

**每条规则一条声明。** 语义层的规则粒度是 `(from, to)`，YAML 的块粒度是"一个触发源"，
所以一个 `degradations` 元素会展开成 `levels.size()` 条声明（有 `recovery` 时再加一条）。
`Deployment::degradations` 就是那个 vector，**与 `config.h` 的 `ParseResult::degradations`
同类型**（`config::DegradationSpec`），所以语义层一行转换都不用写。

**行号怎么填**（这是"YAML 声明带行号进语义层"的答案）：

| 字段 | YAML 里取什么 |
|---|---|
| `line` | 规则**自己的**声明行：`levels[i]` 取 `- from:` 那一行，`recovery` 取 `recovery:` 键所在行。`supcfg::Validate` 的"重复"错误引用它（"与第 N 行的 ... 重复"），所以它必须指向**另一条规则**，而不是触发源块头 |
| `from_line` / `to_line` / `confirm_ms_line` | 对应键所在行 |
| `action_line` | 动作名**值**所在行（块列表里各占一行；行内列表里同一行不同列） |

于是语义层的每条错误都指得回 YAML 的具体行（下面是真实输出；`actions` 写成行内列表时
`action_line` 是那个名字所在的同一行，写成块列表时是它自己那一行）：

```text
第 7 行第 1 列: degradation "imu.timeout" 的 confirm_ms=0 非法：确认窗口必须大于 0 毫秒（0 表示下一拍立刻降级，等于绕过防抖）
第 8 行第 1 列: degradation "imu.timeout" 的 action "notify_operator" 没有在动作表里注册：Build 期拒绝（运行期只会把 stats().action_missing 加一，级别照常迁移）
第 9 行第 1 列: degradation "imu.timeout" 与第 5 行的 "imu.timeout" 重复：同一条 from -> to（normal -> degraded）只能有一条规则
```

`config::DegradationSpec` 没有列号字段，而 `supcfg::Validate` 报错时列固定为 1；YAML 的
列号优势用在**本层**的形状错误上（缺键、类型错、动作数不对都指到具体列）。

**动作从哪来。** YAML 只写名字，动作是代码——与行式 DSL 完全同一条入口：应用构造
`supcfg::ActionTable`，再交给 `supcfg::Validate` / `Build`。

```cpp
keel::yaml::DeploymentResult parsed = keel::yaml::ParseDeployment(text);
if (!parsed.ok) { /* keel::yaml::Format(parsed.errors) 每条都带行列号 */ }

keel::supcfg::ActionTable actions;                    // 名字 -> 实现，唯一来源
actions.Add("reduce_rate", [] (keel::Level) { /* ... */ return true; });
actions.Add("safe_stop", [] (keel::Level) { /* ... */ return true; });
actions.Add("resume_rate", [] (keel::Level) { /* ... */ return true; });

keel::Supervisor::Options options;
options.recovery_hold_ns = 500ull * 1000 * 1000;      // 与 YAML 的 hold_ms 对齐（见下）
keel::supcfg::Result built =
    keel::supcfg::Build(parsed.deployment.degradations, actions, {}, options);
if (!built.ok) { /* built.errors 已带 YAML 行号 */ }
// built.supervisor 直接 Tick()；built.rules 供 FindRecoveryRule 取恢复动作
```

`Build` 在构造 `Supervisor` 之前就把"配置写了动作、代码忘了注册"变成一条**带行号的启动期
错误**；运行期 `stats().action_missing` 只会把它变成一个数字（[19 §8.3](19-supervisor.md)）。

**`hold_ms` 与 `recovery_hold_ns` 谁说了算：运行期参数。** `Supervisor::TryRecover()` 只读
`Options::recovery_hold_ns`，配置改不了它；`hold_ms` 是"恢复规则的申报确认窗"，由
`supcfg::Validate` 拿去做一次一致性检查——`hold_ms × 1e6 <= recovery_hold_ns`，超了就在
Build 期报错（静默期一到就会恢复，申报的窗口永远等不到）：

```text
第 12 行第 1 列: degradation "imu.timeout" 的 confirm_ms=1500 比 Supervisor 的 recovery_hold_ns=1000000000 ns 长：静默期一到就会恢复，与配置声明的确认窗口矛盾（调大 recovery_hold_ns，或把 confirm_ms 改到不超过它）
```

YAML 层**不会**把 `hold_ms` 写回 `Options`：一条规则改全局静默期会让别的规则跟着变。
要让两者一致，就在构造 `Options` 时显式取同一个数（上面那段代码）；申报值比运行期短是
允许的（恢复只会比申报的更慢，不会更快）。

**`actions` 今天只能有 1 个名字。** `actions: [a, b]` 是**带行列号的硬错误**，不是解析器
的口味——它是引擎模型的上限：`Supervisor` 一次级别迁移只派发**一个**动作（`TryDegrade`
取第一条 `to` 最大的规则、`ActionForLevel` 取第一条 `to == level` 的规则），而
`supcfg::Validate` 把重复的 `(from, to)` 判成配置错误。所以"降级到 safe_stop 时既停车又
通知运维"必须写成**一个**动作（例如 `safe_stop_and_notify`），配置里引用它：

```text
第 8 行第 32 列: "degradations[0].levels[0]" 的 "actions" 有 2 个动作名，但 Supervisor 一次级别迁移只派发 1 个动作（TryDegrade 取第一条 to 最大的规则，ActionForLevel 取第一条 to 匹配的规则），而且 supcfg::Validate 拒绝同一条 (from, to) 的第二条规则；要同时做两件事，请在代码里注册一个组合动作（例如 safe_stop_and_notify 内部先停车再通知），这里引用它。见 docs/19-supervisor.md §8.9
```

列表形状保留下来，是为了将来引擎支持动作序列时语法不用改。完整论证见
[19 §8.9](19-supervisor.md)；同一个约束在行式 DSL 里也存在（它的 `action` 天生是单值），
所以两套格式在这一点上是同构的，不是 YAML 少了什么。

**与行式 DSL 的一致性。** 同一份规则用两种格式写，`supcfg::Validate` 出来的 `Rule` 表逐字段
相同（`trigger` / `from` / `to` / `confirm_ns` / `action` / `is_recovery`），`Build` 出来的
`Supervisor` 在同一个脚本驱动下级别轨迹也相同——`tests/yaml_degradation_test.cc` 的
`TestMatchesLineDsl` 断言的就是这两件事（声明逐字段相等 + `Validate`/`Build` 结果相等 +
驱动轨迹 `normal → degraded → safe_stop → degraded` 相等）。

**没有 `degradations:` 块时行为不变**：`Deployment::degradations` 为空，`Build` 出 0 条规则
的 `Supervisor`，graph 与加入本块之前逐字段相同。三种写法等价：不写、`degradations: []`、
`degradations:`（空值）。

**恢复规则按 `from` 匹配，一个级别只写一条。** `supcfg::FindRecoveryRule(rules, from)` 返回
**第一条** `from` 匹配的恢复规则。同一个 `from` 写两条恢复规则（例如 `safe_stop -> normal` 与
`safe_stop -> degraded`）不会被 `Validate` 拒绝（`(from,to)` 不同），但应用只会取到第一条；
而 `Supervisor` 本身是**逐级**恢复的（`recovery_hold_ns` 到了才降一级），所以规则里的 `to`
只是"这次恢复的目标级别"（日志与自检用），不决定一次降几级（[19 §4.3](19-supervisor.md)）。

**本层只判形状。** 级别名合法性、动作是否注册、`(from,to)` 是否重复、`confirm_ms` 上下界、
恢复期与 `recovery_hold_ns` 是否矛盾——一条都不在这里重复实现，全部由 `supcfg::Validate`
在 Build 期判。与 `channels` / `components` 交给 `deploy::Validate` 是同一条分工。

## 6. 与设计文档的差距

`docs/02-api.md` §5.3 与 §14 的 U-14 列出的设计字段，本实现的处理如下：

| 设计稿字段 | 现状 | 原因 |
|---|---|---|
| `.kgraph.yaml` / `.kdep.yaml` 两个文件 | 只支持单文件 | 当前 `GraphSpec` 是“逻辑图 + 部署”的合并体，拆两个文件需要先拆数据结构 |
| `deployment` / `vehicle` 等 profile 继承 | **报错**（明确提示设计稿字段） | 本实现只做“`profiles` + 逐字段白名单覆盖”（见 `profile.h`），没有通用继承链 |
| `profiles` | **已支持**（`profile.h` + `Deployment::profiles`） | 选择与覆盖语义在 [36 profiles](36-profiles.md)；`GraphSpec` 只装选中后的那一套 |
| `executors`（`type` / `cores` / `policy` / `priority` / `stack_kb` / `nice` / `deadline_runtime_ns` / `deadline_period_ns`） | **已支持**（含 `policy: deadline`） | `GraphSpec::executors` 是载体，装配路径是 `BuildSchedulePlan` → `ScheduleConfig`；见 §5.5.1 与 [35 执行器](35-deploy-cores.md) |
| `transport` | **接受** `shm` / `udp`；`quic` 未构建则报错 | `GraphSpec::transport`。UDP 搬运在 `keel_net`，不进 `Step()` |
| `memory.pool.chunk_sizes` 等 | **报错**；只支持 `processes.<name>.memory_bytes` | 内存池是进程级单值，没有 chunk 分级 |
| `watchdog` | **接受** `timeout_ns` / `fatal_after` | 映射到 `GraphSpec::watchdog`。见 `tests/gap_a_test.cc` |
| `degradations`（`trigger` / `levels` / `recovery`） | **已支持** | 声明面见 §5.6；语义层复用 `supervisor_config.h`（同一份 `Validate` / `Build`），是 [19 §8.8](19-supervisor.md) 里"YAML 那一半" |
| `cores`（`processes.<name>` 下） | 接受并校验，存 `Deployment::process_cores`（不进 `GraphSpec`） | 见 §5.4；要受校验的绑核用 §5.5 的 `executors` |
| 多文档 / 锚点复用 / 多行字符串 | **报错** | 部署文件用不到，且会让“解析成功”与“你以为的展开”脱节 |

**差距的关键从来不是语法，是数据模型**：`executors` 之所以曾经只能报错，是因为 `GraphSpec` 装不下它。
本次补上了载体（`GraphSpec::executors` / `component_executor`）**和**装配路径
（`BuildExecutorPlan` → `ScheduleConfig`）。`degradations` 走的是另一条路：降级规则是**策略**
不是图，所以它不进 `GraphSpec`，而是放在 `Deployment::degradations` 并复用语义层（§5.6）。
`transport` / `watchdog` 仍然停在“数据模型 + 装配路径都缺”的状态——它们的处理方式不变：
**报错，不静默忽略**。

## 7. 限制

| 项 | 上限 | 行为 |
|---|---|---|
| 单文件 | 4 MiB | 超过返回错误 |
| 单行 | 64 KiB | 超过报错并终止 |
| 嵌套深度 | 32 层 | 超过报错 |
| 单次错误数 | 100 条 | 超出继续解析但不追加 |
| 多文档 | 不支持 | `---` / `...` 报错 |
| 行内列表跨行 | 不支持 | 列表必须在同一行闭合 |

行内列表只在单行内解析，因此 `inputs: [a,` 换行继续写会在第 1 行报“缺少收尾的 ]”。这是刻意限制：跨行流式结构让缩进错误定位失去意义。

## 8. 与 `config.h` 的关系

| | `keel::config`（config.h） | `keel::yaml`（yaml.h） |
|---|---|---|
| 语法 | 行式 DSL：`channel points { payload_bytes: 1 }` | YAML 子集 |
| 入口 | `Parse` / `ParseFile` / `Serialize` | `Parse` / `ParseDeployment` / `ParseDeploymentYaml` |
| 产物 | `deploy::GraphSpec` + `ParseResult::degradations` | `deploy::GraphSpec`（+ `Deployment` 旁路表）+ `Deployment::degradations` |
| 降级声明 | `degradation <触发源名> { from / to / confirm_ms / action }` | `degradations: [{trigger, levels[], recovery}]`（§5.6） |
| 校验 | 图：`deploy::Validate`；降级链：`supcfg::Validate` / `Build` | 两个都是**同一个** |
| 断言 | 370 项（未改动） | 386 项 + 221 项（`yaml_degradation_test`） |

两者都“不抛异常、未知键报错、失败不返回半成品”。**`config.h` 一个字都没改**，`config_test` 在改动后重新跑过：370 项全过。选哪一种格式由调用方决定，不要在同一个文件里混用。
唯一的代码依赖是 `yaml.h` 为了复用 `config::DegradationSpec` 而 `#include "keel/config.h"`——只借类型，不借解析器（§2）。

## 9. 验证

```bash
# Release（GCC 13.3，-O2 -Wall -Wextra -Werror）
cmake -S /tmp/keel-yaml -B /tmp/keel-yaml/build -DCMAKE_BUILD_TYPE=Release
cmake --build /tmp/keel-yaml/build --target yaml_test -j 4
/tmp/keel-yaml/build/yaml_test          # ALL PASS（386 项断言）

# Debug + ASan/UBSan（-fno-sanitize-recover=all）
cmake -S /tmp/keel-yaml -B /tmp/keel-yaml/build-asan -DCMAKE_BUILD_TYPE=Debug
cmake --build /tmp/keel-yaml/build-asan --target yaml_test -j 4
/tmp/keel-yaml/build-asan/yaml_test     # ALL PASS

# 回归：config.h 的 370 项断言不受影响
/tmp/keel-yaml/build/config_test        # ALL PASS（370 项）

# 降级链：YAML -> Validate -> Build -> Supervisor（+ 与行式 DSL 的等价）
cmake --build /tmp/keel-yaml/build --target yaml_degradation_test -j 4
/tmp/keel-yaml/build/yaml_degradation_test   # 221 项断言，0 失败
```

全量 ctest（2026-12-17，x86-64 / 16 核，GCC 13.3，Release，`-Wall -Wextra -Werror`）：
**76/76 通过**（含 soak / fuzz / stress）。同一棵树上 `yaml_test` 386 项、`config_test` 370 项、
`deploy_cores_test` 152 项、`yaml_degradation_test` 221 项，均 0 失败。
（`degradations` 落地那一轮的基线是 74/74，当时 `phase_test` / `service_graph_test` /
`keel_run` 的失败属于并行模块，与 YAML 层无关；这一轮全量已全部转绿。）

另跑了一次性随机 fuzz（220k 个输入：随机字节串 200k + 对合法模板做 1–6 处变异 20k，ASan/UBSan 下 220k 全部无崩溃、无 UB、无死循环；驱动未入库）。

### 9.1 `auth` / `integrity` 的端到端证据（2026-12-16，x86-64 真机）

`yaml_test` 新增 75 项断言（258 → 333），本节的每条结论都来自真机输出。

**默认值不动既有行为**：同一份"不写这两个键"的 YAML，映射出的 `ChannelSpec` 与手工构造的旧基线逐字段相同，`deploy::Format(Validate(...))` **逐字符相同**（图里只有 `W_CHANNEL_UNUSED` 警告，两边一模一样）。

**`integrity: on` 是自足的**（不需要密钥）。1 通道 / 2 组件、`history: 8 / payload_bytes: 40 / subscribers: 1 / integrity: on`，真跑起来：

```text
$ keel-run --config /tmp/yk_integ.yaml --seconds 1      # 退出码 0
  组件      camera（perception，实现 camera）、detector（perception，实现 detector）
  时长      1.05 s（--seconds 1 + 排空 42 ms）
  停机      到期（正常退出）
  camera      perception  camera        40.00      27     0      1.4      5.4      6.3
  detector    perception  detector       5.00     210     0      0.5      1.2      2.4
  camera  steps=27 out=27 last_seq=27
```

**同一条通道换成 `auth: mac64` + `integrity: on`**（其余不变）→ 装配期 fail-closed：

```text
$ keel-run --config /tmp/yk_auth.yaml --seconds 1       # 退出码 4
keel-run: 装配失败：以下部署进程的 Context 建不起来（尝试 1 轮）
  [perception]
    ERROR E_CONTEXT_AUTH_KEY_MISSING: 通道 "commands" 声明了 auth=mac64，但装配层没有为它注入
    16 B 密钥（没有提供 ContextOptions::auth_keys）。密钥不进部署图（docs/38 §4），请在进程
    启动时从密钥文件/环境变量/KMS 读到后放进 AuthKeyring；**不会**降级成 auth=none
```

**同一个缺钥的图，静态层全部放行**（fail-closed 只发生在装配期，不在校验期）：

```text
$ keel-run --config /tmp/yk_auth.yaml --print-plan      # 退出码 0，计划照常打出
```

`keel-cli doctor --config` / `keel-cli graph --config` 在 2026-12-16 **之后**按
**后缀**选解析器（`.yaml`/`.yml` → `yaml::ParseDeployment`，其余 → `config::ParseFile`），
所以 YAML 部署图现在能走完 CLI 的解析 → 校验 → 预算 → 安全开关全链（`doctor` 的
`配置解析` 行会写明 `（YAML）`）。在此之前这两条命令只认行式 DSL：行式解析器连
`channels:` 都不认识，一份 `.yaml` 进去只会得到"未知块类型 version"——即上表里
"通过"的两行当时其实是做不到的，本轮把这条边界补齐了。
另一侧同步补齐：**行式 DSL 也有了 `auth` / `integrity` 通道键**（`include/keel/config.h`，
取值与语义跟本节逐字同义）。YAML 仍然是 `keel-run` 的**唯一**生产输入（经
`profile.h` → `yaml::ParseDeployment`）——`keel-run` 至今不读行式 DSL。

**映射链逐层核对**（`ChannelOptionsFrom` 的真实输出）：

```text
on_ch   ChannelSpec{integrity=on  auth=mac64} -> ChannelOptions{integrity=1 auth=2 depth=8 slot=40}
off_ch  ChannelSpec{integrity=off auth=none } -> ChannelOptions{integrity=0 auth=0 depth=8 slot=40}
```

**预算与 ring 布局对账**：`PoolSegmentBytes` 走 `dp::Ring::RequiredBytes`，读者数是 `WithDebugReaders(应用订阅者)`。`yaml_test` 钉住的三组是 `(8,64,1) 17408→17472`、`(4,256,2) 21760→21824`、`(8,64,16) 78848→78912`。打开完整性只多 `AlignUp(depth×4, 64)`（这里都是 64 B）。裸 `Ring`、不加成调试读者时的旧数字（9216 / 13568 / 70656）不再是内存池口径。

`yaml_test` 覆盖：完整配置逐字段核对 + `Validate` 零诊断、任务书示例片段、8 类错误、空文件/纯注释/单键/超长行/CRLF/BOM/孤立 CR、行内与块列表等价、数字边界（负数/溢出/`0x10`/`0b`/`_`/浮点溢出/long long 两端）、类型推断、12 种不支持语法、注释与转义、空值与未知嵌套键、设计稿字段、`ParseDeploymentYaml` 失败不写 graph、多错误一次报全、通道 `auth` / `integrity`（显式值 / 默认值 / 非法值 / 大小写 / 段字节数与 ring 布局对账 / `E_POOL_TOO_SMALL` 的开关口径）。

## 10. 决策复盘：自己写 YAML 解析器，对不对？

**在当前约束下，是对的；把它当作长期 YAML 战略，是错的。** 分开说。

### 10.1 为什么这次是对的

1. **需求面窄且可枚举**。部署配置只用到映射、列表、标量、注释、缩进，一共四种结构。完整 YAML 的锚点/别名/标签/多行/多文档/流式映射，这里一个都用不上，而且每多支持一种，就多一条“解析成功但语义不是你以为的”路径。
2. **错误定位是验收标准，不是附属品**。任务要求“第 7 行第 3 列: 期望 \":\"，实际是 \"-\"”。yaml-cpp 会给 mark，但“未知键/缺必填键/类型不匹配/缩进跳级”这些**语义**错误仍然要自己写一遍，而且它的异常/分配策略与 `config.h`“不抛异常、失败返回错误码”的约定不一致。
3. **没有网络，不能拉依赖**。自己写是唯一能在本环境交付并验证的路径；~2.9k 行头文件、386 项断言、ASan/UBSan + fuzz 全部通过，成本可控。
4. **与现有代码同构**。不抛异常、行列号从 1 起算、未知键报错、失败不返回半成品、`deploy::Validate` 兜底——这些约定直接沿用 `config.h`，调用方不需要学两套错误处理。

### 10.2 代价与风险（诚实说）

1. **这是方言，不是 YAML**。合法 YAML 可能被拒：3 空格缩进、跳级缩进、4 空格风格下把子块写在“看起来对”的 8 空格、跨行流式列表。用户从网上抄一段 YAML 过来，很可能先撞上“不支持”。报错比静默好，但**兼容性债是真实存在的**。
2. **规范永远追不完**。今天不支持锚点，明天就会有人要“复用一段 executor 配置”；不支持多行字符串，就有人要写长注释。每加一条，解析器和测试都要长，最终会走到“不如用库”的临界点。
3. **第二套格式 = 第二套测试、第二套 bug、第二套文档**。`config.h` 的 370 项断言还在，`yaml.h` 又加了 386 项；同一个 `GraphSpec` 有两条加载路径，行为漂移的风险长期存在（例如一边允许 `history=0`、另一边拒绝）。
4. **真正的差距不在解析器**。`executors` 与 `profiles` 是等到 `GraphSpec` 装得下它们之后才落地的（[35](35-deploy-cores.md)、[36](36-profiles.md)），`degradations` 同样先有 `Deployment::degradations` 这个落点才接进来（§5.6）；`transport` / `watchdog` 至今在数据模型里没有字段，写再完整的解析器也变不出这些语义。这是数据模型和装配路径的活，不是解析器的活。把“YAML 支持”当成解析器任务，会掩盖这个差距。
5. **schema 校验还是手写的**。字段类型、必填、未知键的检查是 `Mapper` 里一串 `if`，没有可复用的 schema 描述。字段一多，`MapChannels`/`MapComponents` 会继续膨胀。

### 10.3 如果重来 / 下一步

* **短期（现在这样）**：把 `keel::yaml` 定位成“部署文件方言”，文档第一行就写清楚子集边界；用一个 `version: 1` 钉住语义；CI 跑 `yaml_test`。不要宣称“支持 YAML”。
* **中期（要成为主格式时）**：
  1. 先补数据模型——`cores`/`executors`/`transport` 进 `GraphSpec` 或独立的 `DeploymentSpec`，并打通到 `Scheduler`/`Context` 的装配；
  2. 再把解析器换成成熟库（`libfyaml` 是 C、可配分配器、不抛异常；或 `yaml-cpp`），把 `Mapper` 保留为“DOM → GraphSpec”的独立层——这一层才是真正的业务价值，也是换库时不用重写的部分；
  3. 或者更彻底：把 YAML 解析放到构建期工具（`keel-cli`），运行期只读序列化后的二进制 `GraphSpec`，加载期零解析、零分配。
* **不建议**：长期维护手写 YAML 解析器去追规范。YAML 的坑（缩进、流式、类型解析、锚点展开、Unicode）不值得一个实时中间件团队反复踩。

**结论**：在“无网络 + 子集 + 错误定位优先”的约束下，自己写是正确决策，而且这次交付把该守的边界都守住了（报错而不是静默、失败不返回半成品、`config.h` 零改动）。但它是**一次性、可替换的适配层**，不是长期战略；如果 YAML 要成为一等配置格式，下一步该做的是数据模型和装配，而不是继续加语法。
