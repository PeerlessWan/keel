# gen_api_docs —— 从 `include/keel` 生成 API 参考

> 平台：Linux（x86-64 / aarch64）；生成器本身是纯 Python 3，无第三方依赖。
> 验证状态：部分验证。最后同步：2026-12-16。

`tools/gen_api_docs.py` 逐个头文件扫 `include/keel/**/*.h`，产出
[docs/15-api-reference.md](../docs/15-api-reference.md)。它是**生成物**：改文档要改生成器，
不要手改 Markdown。

```
include/keel/*.h ──> 词法掩码（注释/字符串/预处理指令）
                 ──> 括号配对切声明（namespace / class / struct / union / enum / 函数）
                 ──> 按模块分组 ──> docs/15-api-reference.md
```

## 快速开始

```bash
python tools/gen_api_docs.py --include include/keel --out docs/15-api-reference.md
```

跑完在 stdout 打出规模统计（模块组 / 头文件 / 类 / 枚举 / 方法 / 字段 / 函数 / 常量 /
宏 / 退化警告）。有解析退化时，每个警告单独一行（`--quiet` 只留统计）。

## 参数

| 参数 | 默认值 | 说明 |
| --- | --- | --- |
| `--include` | `include/keel` | 头文件根目录，递归收 `*.h` |
| `--out` | `docs/15-api-reference.md` | 输出 Markdown；目录不存在会创建 |
| `--root` | `.` | 计算相对路径（正文里的 `../include/...` 链接）的仓库根 |
| `--quiet` | 关 | 只输出统计，不逐条打印解析警告 |
| `--exclude-dir` | `detail`、`test` | 按目录名排除私有头；可重复，给了就**替换**默认值 |

## 产物结构

1. **概览**：一张计数表，数字直接来自本次解析结果。
2. **阅读说明**：收录规则、模板与注释的呈现方式。
3. **目录**：模块组 → 头文件 → 类型（含嵌套类型）。
4. **API 索引**：类型索引、自由函数索引、常量/宏/别名索引，按名字排序，链到定义处。
5. **模块正文**：每个头文件一节，标题是相对仓库根的路径；每个类型一个条目，标题下给出
   `文件:行号` 链接。类内顺序固定为「嵌套类型 → 类型别名 → 字段 → 方法」，
   方法保留源码顺序。
6. **解析警告**（仅当有）：无法解析的片段以 `cpp` 代码块原样保留，并在这里列出。
7. **已知边界**：这份文档在哪些地方不可信。

## 收录与不收录

收录：命名空间级自由函数 / `constexpr` 常量 / `using` 与 `typedef` 别名；类、结构体、
联合体、枚举（含嵌套）；`public:` 区段的方法与字段；带文档注释的宏，以及 `KEEL_` 前缀的
取值宏。

不收录：`private:` / `protected:` 区段；`namespace detail`、`*_detail`、`internal`
命名空间；`detail/`、`test/` 目录；`#include`、`static_assert`、前向声明；类外成员定义
（`Class::Method`）与类外嵌套类型定义（`Class::Impl`）——接口以类内声明为准，正文末尾会
标出这类定义被跳过的条数。

## 模板的处理方式

- 模板类/结构体的**标题、目录、类型索引**带模板形参名，例如
  `class keel::ports::InputPort<T>`；形参名从 `template <...>` 里的 `typename T` /
  `class U` / 非类型形参的末标识符推导，解析不出来就不显示。
- 条目的 `**模板**` 元数据保留源码原文（含 `template <>` 的显式特化）。
- 模板**成员函数**的签名保留 `template <...>` 前缀，例如
  `template <typename T> Frame<T> Get(const char* channel)`。
- 显式特化按源码里的名字单独收录（`struct keel::idl::TypeName<std::byte>`）；
  偏特化的参数不展开。

## 幂等与验证

生成器不写时间戳，所有集合按固定顺序输出。同一份输入连跑两次必须逐字节相同：

```bash
python tools/gen_api_docs.py --include include/keel --out /tmp/api1.md
python tools/gen_api_docs.py --include include/keel --out /tmp/api2.md
sha256sum /tmp/api1.md /tmp/api2.md
```

产物入库前还要过两道：

```bash
python tools/check_docs.py .                  # 代码围栏配对 / 相对链接可解析 / 表格完整
```

```bash
# 头文件本身能编译（文档描述的是能编的代码）；在 Linux 远端跑：
bash scripts/check_headers.sh   # 42 个公开头逐个 -fsyntax-only；排除 detail/、test/、*_impl.h
```

## 维护

- **新增头文件**：先把它加进 `MODULE_GROUPS` 对应组的 `headers`。没登记的头文件不会丢，
  但会落到「其它」组并带一条"请补分组表"的提示——那是兜底，不是目的地。
- **新增公开声明**：只要写法在收录范围内，重跑即可；不要手改
  `docs/15-api-reference.md`。
- **解析退化**（产物里出现 `无法解析的片段`）：先看文末「解析警告」定位到文件与行号，
  再改生成器的切分逻辑。不要靠调整头文件来迁就生成器。

## 已知边界

生成器不是编译器，只做正则 + 括号配对的启发式切分：

- 宏展开产生的声明看不见（扫描器只看到宏名）。
- `#if` / `#ifdef` 两个分支的同名声明会各出现一次。
- 默认实参、`noexcept`、`constexpr`、`[[attribute]]` 原样截取，跨行声明会被压成一行。
- 文档注释只取紧邻声明的 `///` 块或同行注释；写在声明中间、或与声明之间隔着其他注释的
  注释会丢。
- 模板形参名是猜的（非类型形参取末标识符）；依赖名与 `requires` 约束不展开。
- 类外定义的模板成员不单独收录，以类内声明为准。
- 注释里「`](`」会被插一个空格，避免 Markdown 把示例代码当链接——这是生成器唯一会改动
  注释字符的地方。
- 类型别名/常量的「命名空间级」判定是启发式的：`using` 模板别名、依赖别名的函数指针
  可能落进别名表而不是自由函数表。

完整且随版本更新的清单见产物文末的「已知边界」一节——以产物为准。
