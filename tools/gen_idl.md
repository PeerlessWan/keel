# gen_idl —— 从 schema 生成 Keel IDL 类型与字段描述表

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。

`tools/gen_idl.cc` 把一份极简 schema 翻译成 C++：

```
schema ──> struct Pose { ... };                          // 字段顺序与 schema 一致
           constexpr keel::idl::FieldDesc kPose_fields[]; // KEEL_FIELD 逐字段展开
           constexpr keel::idl::TypeDesc kPose_desc;      // MakeTypeDesc，size/align/hash 由编译器算
           static_assert(...);                            // 布局钉子 + 覆盖检查
```

## 为什么需要它

`include/keel/idl.h` 的约定是：**结构体的内存布局就是线上格式**，而描述必须自洽——
`TypeDesc.size == sizeof(T)`、字段表恰好覆盖 `[0, sizeof)`、`layout_hash` 由字段表算出。

手写这些表有两个问题：

1. **容易漏改**。加一个字段忘了进 `kXxxFields`，编译照过，`Validate` 在部署握手时才拒绝，
   或者更糟——字段表少覆盖几个字节，offset 全对，问题只在换了通道的两端才暴露。
2. **尾部填充无法手写**。ABI 给结构体尾部补的对齐填充不属于任何字段，`Validate` 却要求
   字段表覆盖到 `sizeof`。schema 的作者不可能预知填充量，只能由生成器算。

生成器把"结构体定义"和"字段表"从同一份 schema 一次性产出，两边不可能不一致。

## 快速开始

```bash
# 1. 构建（-Wall -Wextra -Werror，零警告）
mkdir -p build/genidl
g++ -std=c++17 -O2 -Wall -Wextra -Werror -Iinclude \
    tools/gen_idl.cc -o build/genidl/gen_idl

# 2. 生成
build/genidl/gen_idl --schema pose.schema --out generated/pose_gen.h --namespace demo
```

```
用法：
  gen_idl --schema <文件> --out <文件> [--namespace <名字>]

  --schema <路径>     输入 schema（UTF-8，可带 BOM；支持 // 与 /* */ 注释）
  --out <路径>        输出头文件；目录不存在会自动创建
  --namespace <名字>  生成代码的命名空间，支持 'a.b' / 'a::b' 多级；默认 keel_gen
  -h, --help          打印帮助
```

退出码：

| 码 | 含义 |
|----|------|
| 0 | 成功 |
| 1 | schema 有错（stderr 上是 `文件:行: 错误: 原因`） |
| 2 | 参数 / 文件 IO 错误 |

生成的代码用 `#include "keel/idl.h"`，所以调用方的 include 路径里必须有仓库的 `include/`
（本仓库的 CMake 目标已经带了 `-Iinclude`）。

## schema 语法

```
struct Pose {
  double x;
  double y;
  double theta;
  uint32 flags;
}

struct Scan {
  uint64 stamp_ns;
  Pose origin;        // 嵌套类型必须先定义（不支持前置声明与循环引用）
  float[360] ranges;  // 数组长度写在**类型**后面
  uint32 count;
}
```

语法就四条：

```ebnf
file    = { struct } ;
struct  = "struct" IDENT "{" { field } "}" [ ";" ] ;
field   = type [ "[" INT "]" ] IDENT ";" ;
type    = "bool" | "int8" | ... | "double" | IDENT ;   (* IDENT = 更早定义的结构体名 *)
```

细节：

- **数组长度写在类型后面**（`float[360] ranges`），不是 C 的 `float ranges[360]`。写反了会得到
  一条明确报错，不是含糊的"语法错"。
- `}` 后面的分号可有可无；字段后面的分号必须有。
- 注释 `//` 与 `/* */` 都支持。
- `[N]` 必须 `>= 1`；`N * sizeof(元素)` 超过 `uint32_t` 会报错（`FieldDesc::size` 是 `uint32_t`）。
- 空结构体会被拒绝：`Validate` 不接受零字段类型，提前在生成期报出来更好。
- 字段名 / 类型名不能用 C++ 关键字、不能与内建类型重名、同一个 struct 里不能重名。
- 类型名与 `--namespace` 不能用 `std` / `keel`：生成代码用这两个限定名去引用标准库和
  `keel::idl`，同名类型会把它们遮蔽掉（`struct keel` 会让 `keel::idl::FieldDesc` 解析到
  `demo::keel::idl::FieldDesc`）。这类名字解析期直接拒绝。

支持的类型：

| schema | C++ | size / align | 字段表里的 type_name |
|--------|-----|--------------|----------------------|
| `bool` | `bool` | 1 / 1 | `bool` |
| `int8` / `int16` / `int32` / `int64` | `std::int8_t` … | 1,2,4,8 / 同宽 | `int8` … `int64` |
| `uint8` / `uint16` / `uint32` / `uint64` | `std::uint8_t` … | 1,2,4,8 / 同宽 | `uint8` … `uint64` |
| `float` | `float` | 4 / 4 | `float32` |
| `double` | `double` | 8 / 8 | `float64` |
| `T[N]` | `T name[N]` | 元素 align / `N * sizeof(T)` | 元素类型名 |
| 已定义的结构体 | 直接内嵌 | 由该结构体决定 | 结构体名（见下） |

`type_name` 一列是 `idl.h` 里 `ArithmeticTypeName` / `TypeName` 的产出，**不是** C++ 拼写：
它按"宽度 + 符号"命名，所以 `std::uint64_t` 在 LP64（`unsigned long`）与 LLP64
（`unsigned long long`）上都是 `uint64`，`layout_hash` 才能跨目标比对。

`bool` 能用，但会收到一条 warning：`idl.h` 的线格式规矩里写明了 bool 的取值规范化与填充没有
跨编译器保证，线上格式建议用 `uint8`。生成器只警告，不改退出码。

## 生成物

以 `struct Pose { double x; double y; double theta; uint32 flags; }` 为例（`--namespace demo`，
略去文件头注释、`#pragma once` 与 include）：

```cpp
namespace demo {

// Pose：schema 第 2 行；布局模型 size=32 align=8，尾部填充 4 字节。
struct Pose {
    double x;
    double y;
    double theta;
    std::uint32_t flags;
    std::uint8_t tail_padding[4];  // 尾部对齐填充：字段表必须覆盖到 sizeof
};

}  // namespace demo

// 类型名注册：让嵌套字段的 type_name 显示结构体名，而不是默认的 "pod"。
namespace keel {
namespace idl {

template <>
struct TypeName<demo::Pose> {
    static constexpr const char* value = "Pose";
};

}  // namespace idl
}  // namespace keel

namespace demo {

// Pose 的字段表（顺序与 schema 一致）。
constexpr keel::idl::FieldDesc kPose_fields[] = {
    KEEL_FIELD(Pose, x),
    KEEL_FIELD(Pose, y),
    KEEL_FIELD(Pose, theta),
    KEEL_FIELD(Pose, flags),
    KEEL_FIELD(Pose, tail_padding),
};
constexpr keel::idl::TypeDesc kPose_desc =
    keel::idl::MakeTypeDesc<Pose>("Pose", kPose_fields, 5);

// 布局钉子：下面是生成器按目标 ABI 算出的值，编译器算不出同样的结果就编译
// 失败——ABI 假设错了必须停在构建期，不能拖到部署校验甚至线上错位。
static_assert(offsetof(Pose, x) == 0u, "Pose.x: offset 与生成器布局模型不符");
static_assert(sizeof(std::declval<Pose&>().x) == 8u, "Pose.x: size 与生成器布局模型不符");
// （y / theta 各有一对同样的断言，此处略）
static_assert(offsetof(Pose, flags) == 24u, "Pose.flags: offset 与生成器布局模型不符");
static_assert(sizeof(std::declval<Pose&>().flags) == 4u, "Pose.flags: size 与生成器布局模型不符");
static_assert(offsetof(Pose, tail_padding) == 28u, "Pose.tail_padding: offset 与生成器布局模型不符");
static_assert(sizeof(std::declval<Pose&>().tail_padding) == 4u, "Pose.tail_padding: size 与生成器布局模型不符");

// 描述与类型本身自洽：size / align / 字段数 / 覆盖范围 / 零拷贝直读。
static_assert(kPose_desc.size == sizeof(Pose),
              "Pose: TypeDesc.size 必须等于 sizeof(Pose)");
static_assert(kPose_desc.align == alignof(Pose),
              "Pose: TypeDesc.align 必须等于 alignof(Pose)");
static_assert(kPose_desc.field_count == 5u,
              "Pose: 字段表条目数必须等于 5");
static_assert(kPose_fields[4].offset + kPose_fields[4].size == sizeof(Pose),
              "Pose: 字段表必须覆盖 [0, sizeof) 整个类型（尾部填充已补齐）");
static_assert(keel::idl::IsZeroCopySafe<Pose>(),
              "Pose: 必须满足零拷贝直读");

}  // namespace demo
```

命名规则：`<命名空间>::k<类型名>_fields` / `k<类型名>_desc`，也就是 `demo::kPose_desc`。
这些名字都是 `constexpr`（内部链接），头文件可以安全地被多个 TU 包含。

### 三个设计决定

**1. 尾部填充必须显式声明成字段。**
`Validate` 要求 `max(offset + size) == TypeDesc::size`，即字段表要覆盖到最后一个字节。
编译器给 `Pose` 补的 4 字节尾部填充不属于任何字段，于是"字段按 schema 原样生成"的结构体
必然过不了 `Validate`。生成器自己按 ABI 算布局，把尾部填充补成 `std::uint8_t tail_padding[N]`
并放进字段表（若 schema 里已有同名成员，会退让成 `tail_padding1`、`tail_padding2`……）。
字段之间的空洞不用管：`Validate` 允许空洞，只禁止"未描述的尾巴"。

**2. 每个字段都有 offset / size 的 static_assert。**
生成器对 ABI 的假设（标量 align == 宽度、结构体 align 取成员最大值、size 向上取整）一旦与
目标编译器不一致，这里直接编译失败。ABI 假设错了必须停在构建期，不能变成线上错位。
生成器**不猜** `offset`/`size`：字段表里的值仍然由 `KEEL_FIELD`（即 `offsetof` / `sizeof`）产生，
static_assert 只是把模型值与编译器值钉在一起。

**3. 嵌套类型的 `type_name` 靠 `TypeName` 特化。**
`KEEL_FIELD` 对非算术类型默认报 `"pod"`，诊断输出就看不出字段到底是什么类型了。
生成器为每个类型生成一份 `keel::idl::TypeName<T>` 特化，所以 `Scan::origin` 的
`type_name` 是 `"Pose"`。特化必须出现在字段表之前——生成顺序（全部 struct → 全部特化 →
全部字段表）就是为此安排的。

## 幂等

同一份 schema、同一条命令，重复生成**逐字节相同**：

- 不写时间戳、主机名、绝对路径（文件头注释里只写 schema 的 basename）；
- 行尾固定 LF（输出流以二进制模式打开，不受平台影响）；
- 类型顺序 = schema 顺序，所有标识符都由 schema 推导；
- 无随机、无哈希序容器遍历。

所以生成的产物可以进版本库，也可以在 CI 里做"生成物是否过期"的检查
（`tests/gen_idl_test.sh` 第 6 步就做这件事：生成两次比 SHA256）。

## 诊断

所有报错都是 `文件:行: 错误: 原因`，退出码 1，并且**不留下半成品头文件**
（解析全部成功之后才写文件）：

```
$ gen_idl --schema bad.schema --out gen/bad.h --namespace demo
gen_idl: bad.schema:3: 错误: 未知类型 'flot'（内建类型: bool, int8, int16, ...；嵌套结构体必须先定义，不支持前置声明与循环引用）

$ cat bad.schema
struct Bad {
  uint32 a;
  flot b;      <- 第 3 行
}
```

覆盖的错误：未知类型、重复字段名、数组长度非法（0 / 负数 / 非数字 / 过大）、缺分号、
缺 `}`、缺 `{`、空结构体、重复定义类型、C++ 关键字作名字、与内建类型重名、非法字符、
未闭合注释、数组长度写到字段名后面（会提示正确写法）、会遮蔽 `std::` / `keel::` 的名字。

## 能做的事和做不到的事

### 它解决的是"手写字段表"这一类问题

- 结构体与字段表不可能不同步；
- 尾部填充自动补齐，`Validate` 必过；
- 布局假设在编译期就验，不靠 review；
- 一个 schema 出三样东西（结构体 / 字段表 / TypeDesc），少写一半代码。

### 真实 IDL 会卡在哪

这个生成器刻意只覆盖"零拷贝直读能表达的子集"。以下能力它**没有**，而且不是加几行就能有的：

1. **变长数组 / 字符串**。`std::string`、`std::vector`、`uint8 payload[len]` 都不可平凡复制，
   也不能零拷贝直读——`IsZeroCopySafe` 会直接拒。要支持它们就得引入"前缀 + 偏移 + 池"的
   寻址方案（比如 capnproto 的 arena、FlatBuffers 的 offset），那时线格式不再是"结构体内存
   布局"，`FieldDesc` 的 `offset/size` 语义也不够用了：需要一个真正的位置表达式（vtable 偏移、
   相对指针、长度前缀），`idl.h` 的 `FieldDesc` 得先扩展。本生成器一碰这个就是重新设计。

2. **字符串**。除上面的变长问题外，还有编码与长度语义（`char*` / `std::string_view` /
   固定 `char[N]`）三者线格式完全不同。生成器现在只会把它们当"非法类型"拒绝。

3. **optional / 缺省字段**。布局里没有"这个字段在不在"的位置：`std::optional<T>` 不是
   trivially copyable，而"用 0 表示没有"是语义约定、不是布局事实，生成器无法验证。真要做，
   只能在 schema 里显式写成 `T present` + 哨兵值字段，那仍然是 schema 作者的责任。

4. **位域 / 打包**。`offsetof` 对位域是 ill-formed，`KEEL_FIELD` 直接编不过；`#pragma pack`
   会破坏 ABI 假设与对齐访问，`idl.h` 明令禁止。生成器也拒绝（位域语法根本不支持）。

5. **枚举 / union / 联合类型**。`enum` 只要指定底层类型就能当标量用（`uint32` 语义），
   但生成器现在不认 `enum`，得手工退化成 `uint32` 并靠注释沟通。`union` 的字段会重叠，
   `Validate` 的重叠检查会拒——需要给 `FieldDesc` 加"互斥区间"的概念。

6. **跨版本演进**。schema 改了就是新布局、新 `layout_hash`；`idl.h` 的立场是"同通道内布局
   逐字节固定，升级走新通道 + 双写"。生成器完全服从这个立场，**不做**任何向后兼容的胶水。
   想给旧读者留字段，只能靠 schema 里手写的 `reserved` 字段。

7. **ABI 覆盖范围**。布局模型只覆盖"小端、无 pack、无位域、标量 align == 宽度"这一族
   （x86-64 SysV / ARM64 的常见情况）。换 ABI 不会静默出错——每个字段的
   static_assert 会编译失败——但要用就得先扩展模型。已在真机上验过的那一族见
   [实测：x86-64 与 aarch64](#实测x86-64-与-aarch64)。

8. **没有的东西**：跨文件 include、类型别名、常量/枚举定义、注释进描述、给字段加单位或
   取值范围等元数据、按 schema 生成序列化/反序列化、按 schema 生成通道注册代码。
   这些都不是"生成器写得不够多"，而是 `idl.h` 目前的数据模型不承载它们。

换句话说：**它把"布局"这件事自动化了，但"线格式能表达什么"仍然由 `idl.h` 决定**。
在 `FieldDesc` 还是 `(name, offset, size, type_name)` 四元组的阶段，变长数据无解；
等真要上变长数组时，该改的是 `idl.h` 的描述模型，而不是这个生成器。

## 接入构建

本仓库的 `CMakeLists.txt` 没有把 `tools/` 纳入构建（生成器是开发期工具，不进库），
所以两种用法：

1. 需要时手工跑（见"快速开始"），生成的头文件提交进版本库，CI 里跑一次
   `tests/gen_idl_test.sh` 确认生成物没过期；
2. 或者在本地 CMake 里加一个 `add_custom_command`，把 `gen_idl` 挂到目标之前。
   （要改 `CMakeLists.txt` 的话请单独提，生成器本身不依赖构建系统。）

## 测试

```bash
bash tests/gen_idl_test.sh          # 成功后清掉 build/genidl
bash tests/gen_idl_test.sh --keep   # 保留生成物与日志
CXX=clang++ bash tests/gen_idl_test.sh
```

脚本做八件事，全部通过才返回 0：

1. `-Wall -Wextra -Werror` 构建生成器，再冒烟测 `--help`（退出 0）与无参数（退出 2）；
2. 写一份含 3 个 struct 的 schema（`Pose` 纯标量、`ImuSample` 含数组、`Scan` 含嵌套，
   三个都有尾部填充），生成 `build/genidl/gen/demo_gen.h`；
3. 生成并检查报告（3 个类型、size 合计、bool 警告带行号）；
4. `-c` 编译一个**只 include 生成头文件**的 .cc（还 include 两次，验证 guard）——
   证明它自包含、不依赖前置声明；
5. 编译并运行校验程序：三个类型 `Validate` 全过，`desc.size == sizeof`、
   `desc.align == alignof`、字段顺序与 schema 一致、`offset == offsetof`、
   数组的 `type_name`/`size`、嵌套类型名是 `Pose`、`IsZeroCopySafe`，退出码 0；
6. 同一份 schema 再生成一次，SHA256 必须相同，且文件只有 LF；
7. 四份错误 schema（未知类型 / 重复字段 / 数组长度 0 / 缺分号），逐份确认非零退出、
   报出的行号正确、且没有生成半成品头文件。
8. 打印三个类型的 `layout_hash`（`LAYOUT_HASH <类型> size=.. align=.. hash=0x..`），
   给跨架构比对用：同一份 schema 在不同 ABI 上生成的哈希必须逐字节相同。

产物与日志都在 `build/genidl/`（`log_*.txt` 是编译器与生成器的完整输出）。
成功后整个 `build/genidl/` 会被删掉；失败时一定保留——日志是排查的唯一线索。

## 实测：x86-64 与 aarch64

同一份 schema（上面那三个类型）、同一份 `idl.h`，在两种真机上生成 + 编译 + 校验：

| 类型 | x86-64 (GCC 13.3, Ubuntu 24.04) | aarch64 (GCC 11.4, RK3588) | 一致 |
|------|--------------------------------|---------------------------|------|
| `Pose` | `size=32 align=8` `0xd137cf05720630a5` | `size=32 align=8` `0xd137cf05720630a5` | 是 |
| `ImuSample` | `size=40 align=8` `0x4dcdfbfde50906de` | `size=40 align=8` `0x4dcdfbfde50906de` | 是 |
| `Scan` | `size=1488 align=8` `0xc68c13e107d3e16e` | `size=1488 align=8` `0xc68c13e107d3e16e` | 是 |

生成的头文件本身也逐字节相同（SHA256 前 16 位 `4ea441c101e245a4`）。
这不奇怪：布局模型只用到"标量 align == 宽度、结构体 align 取成员最大值、size 向上取整"，
而 x86-64 SysV 与 AAPCS64 在**这些标量**上没有分歧。真正可能分歧的是
`long double`（两架构宽度与对齐都不同）、`__int128`、以及带 pack 的结构体——生成器
不接受这些类型，而每个字段的 static_assert 会在模型与编译器不一致时把构建停住。
