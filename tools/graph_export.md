# graph_export：把部署配置画成图

> 平台：Linux（x86-64 / aarch64）。验证状态：未验证。最后同步：2026-12-15。

`tools/graph_export.cc` 是单文件命令行工具：读 Keel 部署配置，先跑
`deploy::Validate`，再导出 Graphviz DOT 或 Mermaid 流程图。它只依赖
`include/keel/config.h` 与 `include/keel/deployment.h`（都是 header-only），
不链接 PAL、数据面或任何第三方库。

导出的图把**进程**画成子图、**组件**画成节点、**通道**画成独立节点，
发布边从组件指向通道、订阅边从通道指向组件。多发布者 / 多订阅者因此不会
糊成一条箭头：一眼能看出某条通道由谁写、被谁读。

## 构建

```bash
mkdir -p build/gexp
g++ -O2 -std=c++17 -Wall -Wextra -Werror -Iinclude \
    -o build/gexp/graph_export tools/graph_export.cc
```

诊断信息含中文，源码按 UTF-8 保存；gcc 默认按 UTF-8 读取，不需要额外开关。
工具是单文件、header-only 依赖（`config.h` + `deployment.h`），**不需要**链接
`keel_pal`，也不在 `CMakeLists.txt` 的目标里。

> 本工具**没有**进 ctest，因此"能构建、零警告"属未验证项；上面的命令是唯一
> 已验证过的构建方式（`g++ -O2 -Wall -Wextra -Werror`）。

格式化：

```bash
clang-format -i --style=file tools/graph_export.cc
```

当前 `tools/graph_export.cc` 已按仓库 `.clang-format`（Google + 4 空格，
`ColumnLimit: 100`）格式化。

## 用法

```text
graph_export --config path/to/deploy.conf --format dot|mermaid [--out file] [--show-budget]
```

| 选项 | 说明 |
| --- | --- |
| `--config <file>` | 必填。部署配置路径，走 `config::ParseFile` |
| `--format dot\|mermaid` | 必填。`dot` 或 `mermaid`，大小写不敏感 |
| `--out <file>` | 可选。写到文件；缺省或 `-` 表示 stdout |
| `--show-budget` | 组件节点加 `util=<利用率>`，通道边加 `KB=<载荷>` |
| `-h`, `--help` | 打印帮助 |

`--config=...` / `--format=...` / `--out=...` 的等号形式也支持。

退出码：

| 码 | 含义 |
| --- | --- |
| `0` | 成功（有 warning 也算成功） |
| `1` | 配置解析失败、`deploy::Validate` 有 error、或写输出失败 |
| `2` | 命令行参数错误 |

执行顺序严格是 **解析 → 校验 → 生成文本 → 写输出**：

1. `config::ParseFile` 失败时逐条打印 `path:line:column: error: ...`，返回 1；
2. `deploy::Validate` 的所有诊断都打到 stderr（含 warning）；只要有一条
   error，就**不生成也不写输出文件**，返回 1；
3. 只有校验通过才渲染。无 `--out` 时写 stdout，有 `--out` 时只写文件，
   stdout 保持空。

输出统一用 LF：`--out` 按 `std::ios::binary` 打开，保证在任何平台上都不做
行尾改写（CI 里的 `check_docs.py` / diff 都依赖这一点）。

## DOT 输出

以 `build/gexp/demo.conf`（3 个组件、2 个进程、2 条通道）为例：

```dot
digraph keel {
  rankdir=LR;
  node [shape=box];
  subgraph cluster_perception {
    label="perception";
    "lidar" [label="lidar\n10ms"];
    "detector" [label="detector\n20ms"];
  }
  subgraph cluster_planning {
    label="planning";
    "planner" [label="planner\n50ms"];
  }
  "points" [shape=ellipse];
  "objects" [shape=ellipse];
  "lidar" -> "points" [label="points"];
  "points" -> "detector" [label="points\n256KB"];
  "detector" -> "objects" [label="objects"];
  "objects" -> "planner" [label="objects\n4KB"];
}
```

约定：

- 图名固定 `digraph keel`，`rankdir=LR`；
- 进程按**首次出现顺序**分组为 `subgraph cluster_<process>`，进程名放在
  `label="..."`；进程名含空格/引号等字符时整个子图 ID 加引号
  （如 `subgraph "cluster_perception two"`），Graphviz 仍把它识别为 cluster；
- 组件节点默认矩形：图级 `node [shape=box]`，节点本身只写
  `[label="<名字>\n<周期>ms"]`，这样与格式样例逐字一致；通道节点显式
  `[shape=ellipse]`，覆盖图级默认值；
- 发布边 `组件 -> 通道` 标签只写通道名；投递边 `通道 -> 组件` 再补最大
  payload（`256KB`、`4KB`、`64B`）。订阅者要按这个尺寸准备缓冲，所以把
  尺寸放在投递边上；发布边保持简洁，也与任务给出的样例一致；
- 所有节点 ID 都加双引号并转义。DOT 的 quoted ID 允许空格，因此
  `"detector \"A\" with space"` 是合法的；
- **通道声明了非默认的安全开关时，通道节点会多一行标签**（2026-12-16 补）：

  ```dot
    "commands" [label="commands\nauth=mac64 integrity=on", shape=ellipse];
  ```

  默认值（`auth: none` / `integrity: off`）**不标**——既不给既有图添噪声，也让
  "没有这一行"恰好等于"这两个开关没开"。Mermaid 同样规则，用 `<br/>` 分隔：
  `commands(("commands<br/>auth=mac64 integrity=on"))`。为什么必须画出来：它们改的
  是线格式（槽位内的 e2e 头 + tag）与段布局（段尾 CRC-32C 数组），看图的人看不
  见就会把这条通道当成普通通道。渲染逻辑只有一份（`tools/graph_render.h`），所以
  `graph_export` 与 `keel-cli graph` 的这条标签逐字节相同。

`--show-budget` 在节点标签追加 `util=<wcet_us/(period_ms×1000)>`，保留两位
小数；边标签改用 `KB=<ceil(payload_bytes/1024)>`：

```dot
digraph keel {
  rankdir=LR;
  node [shape=box];
  subgraph cluster_perception {
    label="perception";
    "lidar" [label="lidar\n10ms\nutil=0.20"];
    "detector" [label="detector\n20ms\nutil=0.50"];
  }
  subgraph cluster_planning {
    label="planning";
    "planner" [label="planner\n50ms\nutil=0.20"];
  }
  "points" [shape=ellipse];
  "objects" [shape=ellipse];
  "lidar" -> "points" [label="points\nKB=256"];
  "points" -> "detector" [label="points\nKB=256"];
  "detector" -> "objects" [label="objects\nKB=4"];
  "objects" -> "planner" [label="objects\nKB=4"];
}
```

当前仓库没有 `include/keel/budget.h`，所以没有调用 `budget::Compute`；
上面的利用率是工具按组件自身 `wcet_us / (period_ms × 1000)` 现算的。
如果以后补上 `budget.h`，把这一处换成 `budget::Compute` 即可，图结构不用动。

## Mermaid 输出

同一份配置：

```mermaid
graph LR
  subgraph perception
    lidar["lidar<br/>10ms"]
    detector["detector<br/>20ms"]
  end
  subgraph planning
    planner["planner<br/>50ms"]
  end
  points(("points"))
  objects(("objects"))
  lidar --> points
  points --> detector
  detector --> objects
  objects --> planner
```

约定：

- 固定 `graph LR`，每个进程一个 `subgraph <process>` / `end`；
- 组件 `id["名字<br/>周期ms"]`；通道 `id(("名字"))`。Mermaid 没有椭圆，
  用圆形节点近似 DOT 的 `shape=ellipse`；
- 默认边不带标签，保持图面干净；`--show-budget` 时边写成
  `lidar -->|points KB=256| points`，组件标签追加 `<br/>util=...`：

```mermaid
graph LR
  subgraph perception
    lidar["lidar<br/>10ms<br/>util=0.20"]
    detector["detector<br/>20ms<br/>util=0.50"]
  end
  points(("points"))
  lidar -->|points KB=256| points
  points -->|points KB=256| detector
```

- Mermaid ID 只接受 `[A-Za-z_][A-Za-z0-9_]*`，且 `end`、`graph`、`subgraph`
  等是关键字。名字不安全、是关键字、或与组件/通道重名时，自动换成
  `p0` / `n0` / `c0` 这类合成 ID；**原始名字仍完整出现在 label 里**。
  例如进程 `graph` 会写成 `subgraph p0[graph]`。
- 组件和通道可能同名（配置层允许）。DOT 里通道 ID 会加 `_2` 后缀并额外写
  `label="<原名>"`；Mermaid 里通道改用 `c0`，label 不变。

## 校验失败与警告

`deploy::Validate` 是唯一权威：只要有一条 error，工具就拒绝导出。两个组件
同时发布 `shared` 时（多发布者未实现）：

```text
ERROR E_MULTI_PUBLISHER: 通道 "shared" 有 2 个发布者（a、b）；多发布者未实现（数据面是单写者环）：请拆成多条通道 + 显式汇聚组件（merger.h 的 Merger），而不是声明 many
WARNING W_CHANNEL_UNCONSUMED: 通道 "shared" 由组件 a、b 发布，但没有任何组件订阅
graph_export: 部署图校验失败，未导出
```

stderr 打印，stdout 为空，退出码 1。错误码是稳定字符串（`E_MULTI_PUBLISHER`
等），测试可以直接断言 code，不必匹配中文文案。

`many: true` 同样是 error，而且**只看声明**（哪怕这条通道只有 1 个发布者）：

```text
ERROR E_MANY_UNSUPPORTED: 通道 "shared" 声明了 many=true，但多发布者未实现：数据面是单写者环（一个环只有一个写者，多写者既没有互斥、到达顺序也不确定），Context 无法装配。请拆成多条通道，再用显式汇聚组件（merger.h 的 Merger）合并；本图这条通道实际有 2 个发布者（a、b）。many 字段只为兼容旧配置而保留，只能写 false
```

它以前是"校验放行条"（`Validate` 静默接受、导出照做），2026-12-16 起改成 error
级拒绝，见 [68 §6](../docs/68-merger.md)。

只有 warning 时仍会导出（退出码 0），warning 只走 stderr，不会污染 DOT /
Mermaid 的 stdout。配置语法错误则打印 `path:line:column: error: ...` 并返回 1。

## 转义

配置层允许名字里出现空格、引号、反斜杠、`\n` 等，因此导出层不能把名字
直接拼进标识符。

DOT：

- 节点/通道 ID 一律加引号；`"` → `\"`，`\` → `\\`；
- label 里换行写成 Graphviz 的 `\n`，`\r` 也压成 `\n`，其余控制字符换成
  空格；quoted ID 里的控制字符换成 `_`（ID 只负责定位，显示交给 label）；
- 子图 ID `cluster_<process>` 只有在能裸写时才裸写，否则整体加引号。

Mermaid：

- label 用 Mermaid 实体：`"` → `#quot;`、`\` → `#92;`、`#` → `#35;`、
  `<`/`>` → `#60;`/`#62;`、`[`/`]` → `#91;`/`#93;`、`|` → `#124;`；
- 名字里真实的换行在节点 label 里变 `<br/>`，在子图标题/边标签里压成空格；
- 不能安全当 ID 的名字换成合成 ID；label 保留原文。

特殊字符配置（`build/gexp/special.conf` 的片段）：

```text
channel "points \"raw\" \\ lidar" { ... }

component "detector \"A\" with space" {
    process: "perception two"
    inputs: ["points \"raw\" \\ lidar"]
    ...
}
```

DOT 输出：

```dot
subgraph "cluster_perception two" {
    label="perception two";
    "detector \"A\" with space" [label="detector \"A\" with space\n20ms"];
}
"points \"raw\" \\ lidar" [shape=ellipse];
"points \"raw\" \\ lidar" -> "detector \"A\" with space" [label="points \"raw\" \\ lidar\n1536B"];
```

Mermaid 输出（合成 ID + 实体编码）：

```mermaid
graph LR
  subgraph p0[perception two]
    n0["detector #quot;A#quot; with space<br/>20ms"]
    n1["lidar source<br/>10ms"]
  end
  c0((points #quot;raw#quot; #92; lidar))
  n1 --> c0
  c0 --> n0
```

## 测试方法（可复现）

以下四组测试覆盖任务要求。示例文件放在 `build/gexp/`（构建产物目录，不在
交付的两个文件里），命令都在仓库根目录执行。

### 1. 3 组件 / 2 进程 / 2 通道：DOT 语法检查

`build/gexp/demo.conf`：

```text
channel points {
    payload_bytes: 262144
    history: 1
    delivery: latest
    subscribers: 1
}

channel objects {
    payload_bytes: 4096
    history: 1
    delivery: latest
    subscribers: 1
}

component lidar {
    process: perception
    outputs: [points]
    period_ms: 10
    wcet_us: 2000
}

component detector {
    process: perception
    inputs: [points]
    outputs: [objects]
    period_ms: 20
    wcet_us: 10000
}

component planner {
    process: planning
    inputs: [objects]
    period_ms: 50
    wcet_us: 10000
}
```

导出并检查：

```bash
./build/gexp/graph_export --config build/gexp/demo.conf --format dot --out build/gexp/demo.dot
python3 check_dot.py build/gexp/demo.dot
```

`check_dot.py`（括号配对 + 每条 `->` 两端都已定义 + 引号闭合）：

```python
import re
import sys

STRING = r'"(?:[^"\\]|\\.)*"'
NODE = re.compile(r'^\s*(' + STRING + r')\s*\[')
EDGE = re.compile(r'^\s*(' + STRING + r')\s*->\s*(' + STRING + r')\s*\[')


def unquote(line):
    """去掉引号字符串，避免名字里的 { } -> 被当成语法。"""
    out = []
    i = 0
    while i < len(line):
        if line[i] == '"':
            i += 1
            while i < len(line):
                if line[i] == '\\':
                    i += 2
                    continue
                if line[i] == '"':
                    i += 1
                    break
                i += 1
            else:
                raise SystemExit('unterminated quoted string')
        else:
            out.append(line[i])
            i += 1
    return ''.join(out)


lines = open(sys.argv[1], encoding='utf-8').read().splitlines()
assert lines[0] == 'digraph keel {', 'bad header'
depth = 0
nodes = set()
edges = []
for number, line in enumerate(lines, 1):
    plain = unquote(line)
    depth += plain.count('{') - plain.count('}')
    assert depth >= 0, f'line {number}: unmatched }}'
    node = NODE.match(line)
    if node:
        nodes.add(node.group(1))
    if '->' in plain:
        edge = EDGE.match(line)
        assert edge, f'line {number}: malformed edge'
        edges.append((number, edge.group(1), edge.group(2)))
assert depth == 0, 'brace balance is not zero'
for number, source, target in edges:
    assert source in nodes, f'line {number}: source {source} undefined'
    assert target in nodes, f'line {number}: target {target} undefined'
print(f'OK: {len(nodes)} nodes, {len(edges)} edges')
```

验证记录（旧环境，Linux 上未复核）：

```text
OK: 5 nodes, 4 edges
```

其中 5 个节点是 3 个组件 + 2 个通道，4 条边是 2 条发布 + 2 条投递。
如果机器上装了 Graphviz，再跑一次真正的解析器：

```bash
dot -Tsvg build/gexp/demo.dot -o build/gexp/demo.svg
```

本环境没有 `dot`，验证时用的是 Graphviz 编译的 WASM（`@viz-js/viz`）：
SVG 渲染成功，并确认 `detector/lidar/planner` 是 `box`、`points/objects`
是 `ellipse`，两个 cluster 名分别是 `cluster_perception` 和
`cluster_planning`。

### 2. Mermaid：`subgraph` 与 `end` 配对

```bash
./build/gexp/graph_export --config build/gexp/demo.conf --format mermaid --out build/gexp/demo.mmd
python3 check_mermaid.py build/gexp/demo.mmd
```

```python
import re
import sys

lines = open(sys.argv[1], encoding='utf-8').read().splitlines()
assert lines[0] == 'graph LR', 'bad header'
depth = 0
pairs = 0
for number, line in enumerate(lines[1:], 2):
    stripped = line.strip()
    if stripped.startswith('subgraph '):
        depth += 1
        pairs += 1
    elif stripped == 'end':
        depth -= 1
        assert depth >= 0, f'line {number}: end without subgraph'
assert depth == 0, 'subgraph/end mismatch'

ids = set(re.findall(r'^\s*([A-Za-z_]\w*)(?:\[|\(\()', '\n'.join(lines), re.M))
edges = re.findall(
    r'^\s*([A-Za-z_]\w*)\s*-->(?:\|[^|]*\|)?\s*([A-Za-z_]\w*)',
    '\n'.join(lines),
    re.M,
)
for source, target in edges:
    assert source in ids and target in ids, (source, target)
print(f'OK: {pairs} pairs, {len(ids)} nodes, {len(edges)} edges')
```

验证记录（旧环境，Linux 上未复核）：

```text
OK: 2 pairs, 5 nodes, 4 edges
```

另外用 `mermaid`（v12.4.1）官方解析器 `mermaid.parse()`（Node 下用 jsdom
提供 DOM）解析 `demo.mmd`、`demo-budget.mmd`、`special.mmd`，均返回
`diagramType=flowchart-v2`。如果装了 Mermaid CLI：

```bash
mmdc -i build/gexp/demo.mmd -o build/gexp/demo.svg
```

### 3. 有错配置：非零退出并打印 `E_MULTI_PUBLISHER`

`build/gexp/bad.conf`：

```text
channel shared {
    payload_bytes: 64
    delivery: latest
}

component a {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}

component b {
    process: p
    outputs: [shared]
    period_ms: 10
    wcet_us: 1000
}
```

```bash
./build/gexp/graph_export --config build/gexp/bad.conf --format dot
$LASTEXITCODE   # 1
```

stderr：

```text
ERROR E_MULTI_PUBLISHER: 通道 "shared" 有 2 个发布者（a、b）；多发布者未实现（数据面是单写者环）：请拆成多条通道 + 显式汇聚组件（merger.h 的 Merger），而不是声明 many
WARNING W_CHANNEL_UNCONSUMED: 通道 "shared" 由组件 a、b 发布，但没有任何组件订阅
graph_export: 部署图校验失败，未导出
```

stdout 为空，且**不会创建/截断** `--out` 文件（校验在打开输出之前）。
Python 断言形式：

```python
import subprocess
r = subprocess.run(
    ['build/gexp/graph_export', '--config', 'build/gexp/bad.conf', '--format', 'dot'],
    capture_output=True,
)
assert r.returncode != 0
assert b'E_MULTI_PUBLISHER' in r.stderr
assert r.stdout == b''
```

### 4. 名字带引号/空格：导出后仍语法正确

覆盖两类：`special.conf`（引号、空格、反斜杠）和更狠的 `stress.conf`
（方括号、`#`、真实换行）。关键片段与输出见上面的“转义”一节。

`special.conf` 完整内容：

```text
channel "points \"raw\" \\ lidar" {
    payload_bytes: 1536
    delivery: latest
    subscribers: 1
}

component "detector \"A\" with space" {
    process: "perception two"
    inputs: ["points \"raw\" \\ lidar"]
    period_ms: 20
    wcet_us: 5000
}

component "lidar source" {
    process: "perception two"
    outputs: ["points \"raw\" \\ lidar"]
    period_ms: 10
    wcet_us: 1000
}
```

`stress.conf` 完整内容：

```text
channel "ch \"q\" [x] #1 \\ end" {
    payload_bytes: 1024
    delivery: latest
    subscribers: 1
}

component "comp \"q\" [x] #1 \\ end" {
    process: "proc \"q\" [x] #1 \\ end"
    outputs: ["ch \"q\" [x] #1 \\ end"]
    period_ms: 20
    wcet_us: 5000
}

component "sink\nline" {
    process: "proc \"q\" [x] #1 \\ end"
    inputs: ["ch \"q\" [x] #1 \\ end"]
    period_ms: 40
    wcet_us: 1000
}
```

```bash
./build/gexp/graph_export --config build/gexp/special.conf --format dot --out build/gexp/special.dot
./build/gexp/graph_export --config build/gexp/special.conf --format mermaid --out build/gexp/special.mmd
python3 check_dot.py build/gexp/special.dot
python3 check_mermaid.py build/gexp/special.mmd
```

实测 DOT 通过 Graphviz WASM 渲染（`detector "A" with space:box`、
`points "raw" \ lidar:ellipse`，cluster 为 `cluster_perception two`），
Mermaid 通过官方解析器（`flowchart-v2`）。`stress.conf` 里含真实换行的
组件名 `"sink\nline"` 也通过：DOT 的 ID 用 `sink_line`、label 用 `sink\nline`；
Mermaid 用合成 ID、label 用 `<br/>`。

补充检查（同一套命令，均通过）：

- `--show-budget`：DOT 含 `util=0.50`、`KB=256`；Mermaid 含 `util=0.50`、
  `KB=256`；
- `--out`：stdout 为空，文件按字节检查无 `\r`；
- 只有 warning（`warn.conf`，通道无人订阅）：退出码 0，warning 在 stderr，
  stdout 仍是完整 DOT；
- 语法错误（`badparse.conf`，channel 块未闭合）：退出码 1，打印
  `path:line:column: error: ...`，stdout 为空；
- 非法参数 / 缺 `--config`：退出码 2；
- 组件与通道同名（`reserved.conf`）：DOT 通道 ID 为 `end_2` 且显式
  `label="end"`；Mermaid 用 `n0/c0/p0` 合成 ID。两边解析器均通过。

## 还能在图上表达什么

以下信息 `GraphSpec` 已经有、或很容易从 `Validate` 的中间量拿到，后续可以
继续加：

1. **LET 窗口**：`ComponentSpec::let`、`jitter_bound_ms`，通道的 `history`、
   `delivery`。可以给 LET 组件画虚线边框，标 `LET Δ=2.5ms`；用
   `deploy::LetDepthMin(jitter, source_period)` 算出 `depth_min`，在通道边上
   标 `h=2 (need 3)`，并把 `kQueue` 和 `kLatest` 用实线/点线区分。现在
   `E_LET_HISTORY_TOO_SHALLOW` 只出现在诊断里，图上直接把“差多少”画出来更直观。
2. **核分配**：`GraphSpec` 故意没有 `cores`（`config.h` 里明确说核绑定属于
   部署侧），但可以在进程 cluster 的 `label` 上写 `core=2 util=0.70`，或在
   工具上增加 `--cores map.txt`。`deploy::CoreUtilization(graph, process)` 已经
   给出“同进程所有组件压一颗核”的保守值，直接可用。
3. **进程级 CPU / 内存池余量**：`process_pool_bytes` 和 `CoreUtilization`
   可以标在 cluster label 上，例如 `pool=256MB need=192MB (75%)`；超过阈值
   染红。`E_CPU_OVERRUN` / `E_POOL_TOO_SMALL` 目前只在失败时可见，画出来能
   提前发现“离红线还有多少”。
4. **投递语义与深度**：`latest` / `queue` 用不同箭头（Mermaid `-->` /
   `-.->`，DOT `style=solid/dashed`）；`history`、`subscribers`
   可以做成边的粗细或标签。多发布者通道一律是非法图（`E_MULTI_PUBLISHER`，
   声明 `many: true` 则是 `E_MANY_UNSUPPORTED`），导出层不需要区分“显式 many”
   与“非法多发布”——两者都导不出来。
5. **跨进程边界**：通道两端在不同 cluster 时加 `IPC` 标记或不同颜色；
   同进程内通道可以弱化，突出共享内存 / 跨进程通信的代价。
6. **周期/截止期/相位**：`period_ms`、`wcet_us` 已在节点标签里；可以再加
   deadline、priority、phase（这些字段目前不在 `GraphSpec`，需要扩展配置）。
7. **告警叠加**：把 `W_CHANNEL_UNCONSUMED`、`W_CHANNEL_UNUSED` 画成灰色虚线
   节点或边；把 `E_CYCLE` 的环用红色高亮（校验失败时仍可选择 `--allow-invalid`
   导出诊断图，但默认不应这么做）。
8. **实测数据叠加**：`metrics.h` / `health.h` 的周期抖动、超时次数、CPU
   实测值可以按组件名贴到节点上；DOT 的 `tooltip` 或 Mermaid 的 `click`
   可以放长文本，避免图面过载。

## 设计取舍与限制

- **发布边与投递边的标签不对称**：发布边只写通道名，投递边写
  `通道名\n256KB`，与任务给出的 DOT 样例一致；`--show-budget` 时两边统一
  改成 `KB=256`。如果希望两边都带 payload，改 `BuildDot` 里发布边那一个
  分支即可。
- **Mermaid 没有 ellipse**：通道用 `((...))` 圆形节点；组件仍是矩形。
- **没有 `budget.h`**：不调用不存在的 `budget::Compute`；`util` 由组件
  `wcet_us / (period_ms × 1000)` 现算。等 `budget.h` 落地后替换这一处即可。
- **名字即标识符的代价**：DOT 用 quoted ID，Mermaid 对不安全名字用合成 ID；
  两种格式都保证“原始名字出现在 label 里”，但 Mermaid 的边端点会是 `n0/c0`
  这类 ID，不是原始名字。这是 Mermaid ID 语法的硬限制。
- **校验优先**：工具不会导出校验失败的图。确实需要“诊断图”时，应该加显式
  的 `--allow-invalid` 并在图上标红，而不是让默认行为悄悄放过错误。
- 本工具没有修改 `include/keel/`、`CMakeLists.txt`、`scripts/`、`tests/`、
  `docs/`、`examples/` 的任何文件；只新增 `tools/graph_export.cc` 和本文件。
