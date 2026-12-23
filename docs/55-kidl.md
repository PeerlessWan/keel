# 55 · `.kidl` 与 `keel-gen`

> 平台：Linux（x86-64）。验证状态：**已验证**。最后同步：2026-12-16。
> 入口：`tools/keel_gen.cc`（构建目标 `keel-gen`）；端到端验收 `tests/kidl_test.sh`
> （10 步；已注册进 ctest，测试名 `kidl`，标签 `fast`）。
> 相关：[02 核心 API](02-api.md) §6/§19（`idl.h` 的字段表与布局哈希）、
> [15 数据面规格](15-datapath-spec.md)（槽位布局）、[27 Context](27-context.md)
> （`GraphSpec` 的消费方）、[40 YAML 子集](40-yaml.md)（另一条产出 `GraphSpec` 的路）。

`tools/keel_gen.cc` 把一份声明式的 `.kidl` 编译成四类产物：

| 产物 | 内容 |
|---|---|
| `<Type>_gen.h` | 每个 `struct` 一个头：结构体 + `FieldDesc` 表 + `TypeDesc` + 布局钉子 |
| `channels_gen.h` | 每条 `channel` 一个 `constexpr ChannelDecl` + 一个 `inline const deploy::ChannelSpec` |
| `graph_gen.h` | 同 package 的 channel + component 聚成 `deploy::GraphSpec` 常量 |
| `manifest.json` | 类型名 → `{ size, align, layout_hash }`，外加通道与组件的形状 |

---

## 1. 它解决什么问题：三处抄写

不用生成器时，加一个上线类型要改四个地方（三处结构体侧 + 一处部署侧），而且**每一处都可能改错**：

```text
struct Scan { ... };                              // 1. 结构体
constexpr FieldDesc kScan_fields[] = { ... };     // 2. 字段表（漏一个字段 = Validate 拒绝）
constexpr TypeDesc  kScan_desc = ...;             // 3. 哈希 / size（改字段忘了改 = 哈希过期）
graph.channels.push_back({"points", 1488, ...});  // 4. 槽位大小（和 sizeof 脱钩 = 线上错位）
```

第 4 处最危险：`payload_bytes` 与 `sizeof(Scan)` 是两个独立的数字，写错一个不会
有任何编译错误，`deploy::Validate` 的 `E_TYPE_SIZE_MISMATCH` 也要等到**加载期**
才拒绝——而如果有人手工改过生成物、或者通道根本没声明 `type`，连这道门都躲得过。

`.kidl` 把上面四处收成一处，并在**构建期**钉死它们之间的关系：

```text
.kidl --(keel-gen)--> <Type>_gen.h + channels_gen.h + graph_gen.h + manifest.json
                         |                 |                 |
                         |                 |                 +-- publisher / subscribers 必须是已声明组件
                         |                 +-- payload == sizeof(T)（编译期 static_assert）
                         +-- 结构体 + 字段表 + TypeDesc + layout_hash 钉子
```

一条 `.kidl` 的形状：

```kidl
package robot.perception;

struct Pose {
    double x;
    double y;
    double theta;
    uint32 flags;
};

struct Scan {
    uint64 stamp_ns;
    Pose origin;
    float[360] ranges;
    uint32 count;
};

component detector {
    period_ms: 10;
    wcet_us: 200;
    process: perception;
};

component planner {
    period_ms: 20;
    wcet_us: 300;
    process: perception;
};

channel points : Scan {
    payload: 1488;
    history: 8;
    delivery: latest;
    publisher: detector;
    subscribers: [planner, recorder];
};
```

## 2. 语法

```text
file      := package { decl }
package   := 'package' IDENT { '.' IDENT } ';'          // 只能出现一次
decl      := struct | component | channel
struct    := 'struct' IDENT '{' { field } '}' [ ';' ]
field     := type [ '[' INT ']' ] IDENT ';'             // 数组长度写在类型后面
component := 'component' IDENT '{' { comp_opt } '}' [ ';' ]
comp_opt  := ( 'period_ms' | 'wcet_us' ) ':' NUMBER ';'
           | 'process' ':' IDENT ';'
channel   := 'channel' IDENT ':' IDENT '{' { chan_opt } '}' [ ';' ]
chan_opt  := 'payload' ':' INT ';'
           | 'history' ':' INT ';'
           | 'delivery' ':' ( 'latest' | 'queue' ) ';'
           | 'publisher' ':' IDENT ';'
           | 'subscribers' ':' '[' [ IDENT { ',' IDENT } ] ']' ';'
```

类型只有 `idl.h` 认可的那 11 个标量（`bool int8 int16 int32 int64 uint8 uint16
uint32 uint64 float double`）加"更早定义好的 `struct`"，再加定长数组 `T[N]`。
**先定义后使用**：没有前置声明、没有循环引用，布局在解析期一次算完（因此不需要
拓扑排序，也就没有"排序结果随实现变化"的可能）。

默认值与省略规则：

| 选项 | 省略时 | 约束 |
|---|---|---|
| `payload` | `sizeof(<类型>)` | 显式写就必须等于 `sizeof`，否则**编译失败**（§4） |
| `history` | `1` | `>= 1`（`0` 建不出环，生成期拒绝） |
| `delivery` | `latest` | 只允许 `latest` / `queue` |
| `publisher` | 无默认，必须写 | 必须是同 package 里声明过的 `component` |
| `subscribers` | 空列表 | 每个名字都必须是同 package 的 `component`，且不能是 publisher 自己 |
| `period_ms` | `10.0` | `> 0`（否则 `deploy::Validate` 会以 `E_INVALID_TIMING` 拒绝） |
| `wcet_us` | `1000.0` | `>= 0` |
| `process` | `main` | 组件落在哪个进程 |

"同一 package"是**生成期**的硬检查，不是风格建议：`deploy::Validate` 只按名字查表，
一个从没声明过的 `planner` 在它眼里只是"没有发布者"之类的二手症状；生成器能指着
`.kidl` 的那一行说"这个组件不存在"。

## 3. 生成物

### 3.1 `<Type>_gen.h`

`Pose`（`double x; double y; double theta; uint32 flags;`，布局 28 → 对齐到 32）生成：

```cpp
// Pose：.kidl 第 6 行；布局模型 size=32 align=8，尾部填充 4 字节。
struct Pose {
    double x;
    double y;
    double theta;
    std::uint32_t flags;
    std::uint8_t tail_padding[4];  // 尾部对齐填充：字段表必须覆盖到 sizeof
};

constexpr keel::idl::FieldDesc kPose_fields[] = {
    KEEL_FIELD(Pose, x),
    ...
};
constexpr keel::idl::TypeDesc kPose_desc =
    keel::idl::MakeTypeDesc<Pose>("Pose", kPose_fields, 5);

static_assert(offsetof(Pose, flags) == 24u, "Pose.flags: offset 与生成器布局模型不符");
static_assert(sizeof(std::declval<Pose&>().flags) == 4u, "Pose.flags: size 与生成器布局模型不符");
static_assert(kPose_desc.size == sizeof(Pose), "Pose: TypeDesc.size 必须等于 sizeof(Pose)");
static_assert(kPose_fields[4].offset + kPose_fields[4].size == sizeof(Pose),
              "Pose: 字段表必须覆盖 [0, sizeof) 整个类型（尾部填充已补齐）");
static_assert(keel::idl::IsZeroCopySafe<Pose>(), "Pose: 必须满足零拷贝直读");
static_assert(kPose_desc.layout_hash == 0xd137cf05720630a5ull,
              "Pose: 生成器算出的 layout_hash 与 idl.h::HashLayout 不符（manifest.json 会因此过期）");
```

三条设计要点，都是被 `idl.h` 的规矩逼出来的：

1. **尾部填充分要显式成字段**。`keel::idl::Validate` 要求字段表恰好覆盖
   `[0, sizeof)`，而 ABI 会在结构体尾巴补对齐填充——这部分不属于任何 schema 字段。
   生成器自己按目标 ABI 算一遍布局，把填充生成成 `std::uint8_t tail_padding[N]`
   并放进字段表（`gen_idl.cc` 同一套逻辑，见 [02](02-api.md) §6）。
2. **每个字段一对 `static_assert`**（`offsetof` / `sizeof` 对生成器的布局模型）。
   布局模型算错、或者换了个 ABI，错误停在**构建期**，不会变成线上错位。
3. **嵌套类型的 `TypeName` 特化**由 `<Type>_gen.h` 自己带，并且 `Scan_gen.h` 会
   `#include "Pose_gen.h"`——所以 `Scan.origin` 的 `type_name` 是 `"Pose"` 而不是默认的 `"pod"`。

### 3.2 `channels_gen.h`

每条通道一个**编译期**声明 + 一个**运行期**规格常量：

```cpp
struct ChannelDecl {
    const char* name;                // 通道名
    std::size_t payload_bytes;       // 槽位大小，必须等于 type->size
    std::size_t history;             // 保留的历史深度
    keel::deploy::Delivery delivery; // latest / queue
    const char* publisher;           // 发布组件名
    const char* const* subscribers;  // 订阅组件名数组（可为 nullptr）
    std::size_t subscriber_count;    // 订阅者数量
    const keel::idl::TypeDesc* type; // 线格式（布局哈希在里面）
};

// points：.kidl 第 38 行；线格式 Scan。
constexpr const char* kPoints_subscribers[] = {"planner", "recorder"};
constexpr ChannelDecl kPoints_decl = {
    "points", 1488ull, 8ull, keel::deploy::Delivery::kLatest,
    "detector", kPoints_subscribers, 2u, &kScan_desc,
};

static_assert(sizeof(Scan) == 1488u,
              "robot.kidl:39: 通道 'points' 的 payload=1488 与 sizeof(Scan) 不一致：槽位大小必须等于线格式尺寸");

inline const keel::deploy::ChannelSpec kPoints_spec = MakePointsChannelSpec();
```

**为什么不是 `constexpr deploy::ChannelSpec`**：`ChannelSpec` 有 `std::string` /
`std::vector` 成员，C++17 里不是字面类型，`constexpr ChannelSpec` 根本写不出来
（`constexpr std::string` 要 C++20 的 constexpr 分配）。所以生成物给的是
**`constexpr ChannelDecl`（纯字面量，能在 `static_assert` 里用）+ `inline const
ChannelSpec`（动态初始化一次）**这一对。`inline const` 的初始化顺序问题是真实的：
在别的全局对象的动态初始化里读它可能读到未初始化值——那种场景请直接调
`MakePointsChannelSpec()`（[27](27-context.md) 装配流程就是这么做的）。

`ChannelDecl` 存在的意义不只是"绕开 constexpr 限制"：它让"这条通道的 payload 等于
`sizeof(Scan)`"这件事能在**编译期**断言（`static_assert(kPoints_decl.payload_bytes ==
sizeof(Scan))`），而 `ChannelSpec` 只能在运行期读。

### 3.3 `graph_gen.h`

同一 package 的 channel 与 component 聚成一张图，**`inputs` / `outputs` 与期望类型
全部由 channel 反推**，不存在第二处手写：

```cpp
namespace robot::perception {
namespace gen {

inline constexpr const char* kPackageName = "robot.perception";

inline keel::deploy::ComponentSpec MakeDetectorComponent() {
    keel::deploy::ComponentSpec component;
    component.name = "detector";
    component.process = "perception";
    component.period_ms = 10.0;
    component.wcet_us = 200.0;
    component.outputs.push_back("points");
    component.output_types.emplace("points", MakeTypeId(*kPoints_decl.type));
    return component;
}

// planner / recorder 同理：inputs.push_back("points") + input_types。

inline keel::deploy::GraphSpec MakeGraphSpec() {
    keel::deploy::GraphSpec graph;
    graph.channels.push_back(MakePointsChannelSpec());
    graph.components.push_back(MakeDetectorComponent());
    graph.components.push_back(MakePlannerComponent());
    graph.components.push_back(MakeRecorderComponent());
    return graph;
}

inline const keel::deploy::GraphSpec kGraphSpec = MakeGraphSpec();

}  // namespace gen
}  // namespace robot::perception
```

`GraphSpec` 含 `std::vector` / `std::string`，同样写不出 `constexpr`，所以是
`inline const`（`MakeGraphSpec()` 给需要控制初始化时机的调用方）。**它能直接被
`keel::deploy::Validate` 校验**：每个组件的 `input_types` / `output_types` 都填了
`TypeId`（哈希 + size + 名字），所以"通道按 `Scan` 建、组件按 `PointCloud` 读"会在
加载期被 `E_TYPE_MISMATCH` 拒绝，而不是在运行期读出错位的字节。`tests/kidl_test.sh`
既断言 `Validate` 对生成图**一条诊断都没有**，也把 `payload_bytes += 1` 的副本喂进去
证明它确实会以 `E_TYPE_SIZE_MISMATCH` 拒绝（Validate 不是空转）。

### 3.4 `manifest.json`

```json
{
  "format": "keel.kidl.manifest.v1",
  "package": "robot.perception",
  "namespace": "robot::perception",
  "source": "robot.kidl",
  "types": {
    "Pose": { "align": 8, "layout_hash": "0xd137cf05720630a5", "size": 32 },
    "Scan": { "align": 8, "layout_hash": "0x4317b7a26619e578", "size": 1488 }
  },
  "channels": {
    "points": {
      "delivery": "latest", "history": 8, "payload": 1488,
      "publisher": "detector", "subscribers": ["planner", "recorder"], "type": "Scan"
    }
  },
  "components": {
    "detector": { "period_ms": 10.0, "process": "perception", "wcet_us": 200.0 }
  }
}
```

（实际文件是逐行展开的缩进格式，这里为了篇幅压成了单行；成员按字母序、类型按声明
序，同一份 `.kidl` 的输出逐字节相同。）

用途：让**不编译 C++ 的下游**（`keel analyze`、预算核算、CI 门禁、跨版本比对）也能
知道线格式的形状与哈希。哈希值不是生成器自己拍的数字：每个 `<Type>_gen.h` 里都有一条
`static_assert(kXxx_desc.layout_hash == <生成器算出的值>ull)`，一旦 `idl.h` 的哈希实现
或生成器的实现漂移，**编译就失败**——manifest 不可能在没人发现的情况下过期。

## 4. 三道编译期门禁

| 门禁 | 触发条件 | 结果 |
|---|---|---|
| `static_assert(sizeof(T) == <payload>)` | `payload` 与线格式尺寸不符 | 编译失败，错误信息带 `.kidl` 的**行号** |
| 每个字段的 `offsetof` / `sizeof` 断言 | 生成器的布局模型与编译器 ABI 不一致 | 编译失败（不会静默错位） |
| `layout_hash` 断言 | `manifest.json` / 生成器模型与 `idl.h::HashLayout` 不一致 | 编译失败 |

第一条是刻意的设计：**生成器不检查 payload**。生成期检查会把手上的编译期门禁降级成
"生成期报错"——手工改生成物、或者绕过生成器直接用旧头文件，都能躲过去；而
`static_assert` 连着生成物一起被拷到哪里都还在。真实输出（payload 写成 1490）：

```text
bad/payload/channels_gen.h:61:28: error: static assertion failed:
  bad_payload.kidl:39: 通道 'points' 的 payload=1490 与 sizeof(Scan) 不一致：槽位大小必须等于线格式尺寸
   61 | static_assert(sizeof(Scan) == 1490u,
      |               ~~~~~~~~~~~~~^~~~~~~~
... note: the comparison reduces to '(1488 == 1490)'
```

编译器不认识的 `static_assert` 消息不会这么具体，所以生成器把 `<文件>:<行>:` 写进了
断言消息本身——**报错位置在生成物里，但指向的是 `.kidl` 的那一行**。

## 5. 生成期诊断：非零退出 + 行号

格式固定为 `keel-gen: <文件>:<行>: 错误: <原因>`，退出码 1（`.kidl` 有错）/ 2（参数或
IO 错）。**解析失败不落盘**：所有产物在内存里生成完才写文件，坏输入不会留下半成品
（测试逐个检查输出目录不存在）。

测试覆盖的六类（真实输出，来自 `tests/kidl_test.sh` 第 8 步）：

```text
keel-gen: .../bad_subscriber.kidl:43: 错误: channel 'points' 的 subscribers 引用了组件 'ghost'，
  但它没有在 package 'robot.perception' 里定义（subscribers 只能引用同一 package 的 component）
keel-gen: .../bad_duplicate_struct.kidl:7: 错误: 重复定义类型 'Pose'（第一次定义在第 3 行）
keel-gen: .../bad_missing_semicolon.kidl:4: 错误: 字段 'count' 后缺少分号 ';'（下一个记号是 '}'，在第 5 行）
keel-gen: .../bad_unknown_type.kidl:4: 错误: 未知类型 'flot'（内建类型: bool, int8, ...）
keel-gen: .../bad_history.kidl:12: 错误: channel 'frame' 的 history 不能为 0（至少要保留一帧）
```

最容易写错的几个位置都单独有诊断：缺分号报**字段那一行**（而不是"下一个记号"的
行）、重复 `struct` 报**第二次定义**的行并指出第一次在哪、`publisher` / `subscribers`
引用未声明组件报**引用那一行**。"缺分号"这条额外有价值：`.kidl` 的字段块没有分隔符，
真正出问题的位置往往离报错位置很远，所以消息里把"下一个记号在第几行"也写出来。

## 6. 幂等与可复现

- 不写时间戳、不写主机名、不写绝对路径（`--out-dir` 在注释里写成 `<目录>` 占位符）。
- 行尾固定 LF，文件以换行结尾（写文件走 `std::ios::binary`，不随平台变 CRLF）。
- 所有顺序都取自 `.kidl` 的声明顺序；JSON 成员按字母序。
- 同一份 `.kidl` 生成到两个不同目录，**5 个文件 SHA256 全同**（测试第 7 步）。
  这条比"生成两次比哈希"更强：它同时证明产物与输出目录无关。

## 7. 与裸 schema（`tools/gen_idl.cc`）的关系

仓库里有两个生成器，刻意不合并：

| | `tools/gen_idl.cc` | `tools/keel_gen.cc` |
|---|---|---|
| 输入 | 极简 schema（只有 `struct`） | `.kidl`（`package` + `struct` + `component` + `channel`） |
| 产物 | 一个头文件（类型 + 字段表） | 类型头 + `channels_gen.h` + `graph_gen.h` + `manifest.json` |
| 通道 / 部署图 | 无 | 有，且能直接过 `deploy::Validate` |
| 编译期门禁 | 布局钉子 + 哈希自洽 | 同上，再加 `payload == sizeof` |
| 验收 | `tests/gen_idl_test.sh` | `tests/kidl_test.sh` |
| 构建目标 | 无（脚本自己编） | `keel-gen` |

为什么不合并：任务约束明确要求不改 `gen_idl.cc`（它已经全绿、有 8 步验收）。
代价是**两份布局模型**——这是当前最大的隐性成本。缓解手段是把两份实现都钉在
生成物里：每个类型头都有一条 `static_assert(kXxx_desc.layout_hash == <生成器算出的值>)`，
`idl.h` 或任一生成器改错，构建期就会炸。**但缓解不等于消除**：真正干净的做法是把
ABI 布局模型（标量表 + 尾部填充 + FNV-1a）抽成一个共用的头文件，两个工具都 include 它，
再把 `manifest.json` 的哈希与编译期哈希对拍。这件事没做，应该记在台账上。

## 8. 已知限制（都是刻意不做的）

- **`constexpr deploy::ChannelSpec` 写不出来**（C++17），只有 `constexpr ChannelDecl`
  + `inline const ChannelSpec`；后者有全局对象初始化顺序问题，见 §3.2。
- **生成物不进仓库**：需要 `keel-gen` 或者手工跑一次；构建系统没有把生成步骤挂进
  CMake（`keel-gen` 只是被构建，不被任何 target 依赖）。
- **一个 `.kidl` 一个 package**：不支持跨 package 引用。部署图天然按 package 切分，
  跨 package 的图应该由上层装配器拼，而不是让每个生成器互相认识。
- **`bool` 出现在线格式里没有告警**（`gen_idl.cc` 有）。`idl.h` 的规矩仍然成立：
  `bool` 的取值规范化与填充没有跨编译器保证，线格式用 `uint8`。
- **没有 `--check-compat`、`--reflect`、Rust 生成**：设计稿里的兼容性检查与反射
  代码生成都没做。布局演进仍按 [02](02-api.md) 的"新通道名 + 双写"策略走。
- **没有变长 / 可选字段**：定长数组就是线格式的一部分，`float[360]` 改成 `float[720]`
  等于换了一个类型（`layout_hash` 会变），这是零拷贝直读的必然代价。
- **生成代码不做 clang-format**：它的排版是生成器直接拼的（列对齐、注释位置固定），
  目的是可读与逐字节稳定；`tools/keel_gen.cc` 本身过 `clang-format --dry-run -Werror`。

## 9. 怎么跑

```bash
# 1) 单独编生成器（不经 CMake）
g++ -std=c++17 -O2 -Wall -Wextra -Werror tools/keel_gen.cc -o build/keel-gen
build/keel-gen --input robot.kidl --out-dir gen/ --namespace robot::perception
build/keel-gen --help                            # 语法摘要与退出码

# 2) CMake 构建（目标 keel-gen）
bash scripts/build_linux.sh
ctest --test-dir build/linux -R '^kidl$' -V      # 单独跑本文件的验收

# 3) 不用 CMake：脚本自己编生成器，10 步全绿才算过
bash tests/kidl_test.sh
bash tests/kidl_test.sh --keep                   # 保留 build/kidl（生成物 + log_*.txt）
```

退出码：`0` 成功；`1` `.kidl` 有错（诊断带 `<文件>:<行>:`）；`2` 参数 / IO 错误。

`tests/kidl_test.sh` 的 10 步：

| # | 步骤 | 证明什么 |
|---:|---|---|
| 1 | 编译生成器 + CLI 冒烟 | `-Wall -Wextra -Werror` 零警告；`--help` 退出 0；无参数退出 2 |
| 2 | 写 `.kidl` 并生成 | 2 类型 / 3 组件 / 1 通道 / 命名空间 |
| 3 | 检查 5 个产物 | 类型头 ×2 + `channels_gen.h` + `graph_gen.h` + `manifest.json`，JSON 合法 |
| 4 | 只 include 生成头 | 自包含、可重复 include、include 顺序无关、零警告 |
| 5 | 编译并运行验收程序 | `idl::Validate` / `deploy::Validate` / 通道字段 / 图结构；坏副本被拒 |
| 6 | manifest 哈希对拍 | `manifest.json` 的哈希 == 编译期 `kScan_desc.layout_hash` |
| 7 | 幂等 | 两个目录 5 个文件 SHA256 全同；只用 LF；以换行结尾 |
| 8 | 坏输入 | 6 类错误：payload 不符（**编译失败** + 行号）、组件不存在、重复 struct、缺分号、未知类型、`history: 0` |
| 9 | 变体 `.kidl` | 隐式 payload / 空 subscribers / `queue` / 同类型双通道 / 无 `--namespace` |
| 10 | `layout_hash` | 打出机器可读行，供 x86-64 与 aarch64 逐字节比对 |

## 10. 证据

x86-64 / g++ 上的真实输出（`bash tests/kidl_test.sh`，末尾）：

```text
== [9/10] 变体 .kidl：隐式 payload / 空 subscribers / queue / 同类型双通道
     WARNING W_CHANNEL_UNCONSUMED: 通道 "raw" 由组件 source 发布，但没有任何组件订阅
     VARIANT raw_payload=8 typed_history=3
     PASS: 隐式 payload / 空订阅者 / queue 都生成正确
== [10/10] layout_hash（跨架构比对：x86-64 与 aarch64 必须一致）
     LAYOUT_HASH Pose size=32 align=8 fields=5 hash=0xd137cf05720630a5
     LAYOUT_HASH Scan size=1488 align=8 fields=5 hash=0x4317b7a26619e578

PASS: keel-gen 端到端验收全过（生成 -> 编译 -> idl::Validate -> deploy::Validate ->
      manifest -> 幂等 -> 诊断 -> layout_hash）
```

两个哈希与 `manifest.json` 逐字节一致。`Scan` 的 1488 = 8 + 32 + 1440 + 4 + 4：`stamp_ns`
8、`origin` 32、`ranges` 1440（360 × 4）、`count` 4、尾部填充 4；`points` 声明的
`payload: 1488` 就是这个数。`Pose` 的 32 = 24（三个 `double`）+ 4（`flags`）+ 4（尾部填充）。

跨架构：布局哈希的算法（FNV-1a 64 + 固定域串 + 固定 8 字节小端整数）在 `idl.h` 与
`tools/keel_gen.cc` 里各有一份，两边由 `static_assert` 钉住。算法本身与主机端序无关
（数值固定低字节先入），所以同一份 `.kidl` 在 aarch64 上**应当**得到相同哈希——但
**本次只在 x86-64 上实测**，aarch64 没跑（[33](33-arm-verification.md) 的 ARM 全量
跑批没有覆盖这条链路）。要把它变成 aarch64 证据，需要在那台机器上跑一次
`bash tests/kidl_test.sh` 并比对上面两行 `LAYOUT_HASH`。

## 11. `.kidl` 相对裸 schema 值不值得：诚实评估

**值得，但不是因为"少打字"。** 生成器本身是 ~2200 行 C++ 加 ~800 行测试，比手写几个
`KEEL_FIELD` 贵得多；真正换来的是三件事从"部署期才发现的错"变成"构建期发现不了就
编不过"：

1. **`payload` 与 `sizeof` 的耦合**。这是零拷贝直读最容易踩的坑：两个数字各自独立，
   错了不会编译失败。生成物里的 `static_assert` 让它变成编译错误，并且报错信息指向
   `.kidl` 的那一行。
2. **组件与通道的双向引用**。`publisher` / `subscribers` 在 `.kidl` 里是名字，生成器
   在**生成期**检查它们在同一个 package 里定义过；`graph_gen.h` 再由通道反推出每个
   组件的 `inputs` / `outputs` / `input_types` / `output_types`。手写这份图时，"通道
   加了订阅者但组件没加 input"是 `deploy::Validate` 的 `E_NO_PUBLISHER` 之类的二手
   症状，定位成本高。
3. **布局哈希的三方对拍**（`.kidl` → 生成器模型 → `idl.h` → `manifest.json`）。零拷贝
   直读要求两端对同一块字节的解释完全相同，哈希是唯一的握手依据；让它在编译期被钉住，
   比在部署期发现 `E_TYPE_MISMATCH` 便宜。

**不值得的部分，也说清楚**：

- 如果你的项目只有 2–3 个类型、1 条通道，手写 `KEEL_FIELD` 更快，而且调试生成物比
  调试手写代码烦——报错位置在生成的文件里（我们的 `static_assert` 消息带了 `.kidl`
  行号，但编译器对**生成物其它部分**的报错仍然只指向生成物）。
- `.kidl` 没有让线格式更安全：指针、位域、`bool`、`#pragma pack` 这些坑一条都没消失，
  生成器只管布局与引用一致性。**线格式的规矩仍然只能靠类型设计 + review**（[02](02-api.md) §6）。
- 它多了一层"生成物与 `.kidl` 可能不同步"的风险。缓解手段是"生成物不入库 + ctest 里
  每次重新生成并编译"，代价是构建时间（本测试约 15 s，其中大部分是编生成物）。
- 本仓库自己的类型仍然手写 `KEEL_FIELD`（[02](02-api.md) §6.1），只有 `tests/kidl_test.sh`
  在用生成器。也就是说：**这条链路的真实用户目前只有测试**。它是否值得长期维护，
  取决于后续是否真把 `include/keel/` 的线格式类型迁到 `.kidl`；如果不迁，这就是一份
  有完整验收但没被生产代码使用的工具——这是当前最诚实的结论。

一句话：**`.kidl` 的价值在于把"三处抄写"收成一处并让错配停在构建期；这个价值对
"多类型 × 多通道 × 多组件"的部署图成立，对本仓库当前的规模只是边际收益。**
