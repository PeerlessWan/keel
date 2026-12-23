# 75 三个「代码落了、没汇报」的 agent：交付审计

> 平台：Linux（x86-64，16 核，GCC 13.3.0，Release `-O2 -Wall -Wextra -Werror`，
> 共享测试机 `172.30.2.34`，快照 `/tmp/keel-af`）。日期：2026-12-17。
> 验证状态：**纯审计，未改任何产品代码**；所有结论都有远端实测输出（§8 可复现）。
>
> 审计对象：`manyfix`（`many=true` 在 `Validate` 报 `E_MANY_UNSUPPORTED` + 改
> `deployment_test` 的 `ExpectNoError`）、`capidw`（C ABI 加 `destruct_wait_ns` +
> `struct_size` 平滑兼容）、`dslkeys`（行式 DSL 补通道 `auth`/`integrity` 键 +
> `keel-cli` 能读 YAML）。
>
> 方法说明：这个仓**没有 `.git`**（`git status` 报 `not a repository`），所以无法按
> commit 归属作者。本文审计的是"**树上的状态 vs 声称的范围**"，不是"谁写的"。
> 三个 agent 都在限流里死掉、没交报告，因此每一项都按"证据"重验一遍，不看符号存在与否。
>
> **2026-12-17 复核更新**：§3.2 / §6.3 的 P2（`Context::Build` 不查 `many`）经
> 远端实测为**误报**——`Build` 的第一步就是 `deploy::Validate`，`many=true` +
> 1 发布者同样被 `E_MANY_UNSUPPORTED` 拒绝。已补 `Context` 契约守卫、回归用例
> `TestManyRejectedWithoutPrevalidation`，并改正 `docs/27-context.md` 的兜底口径；
> 本文其余审计结论不变。

---

## 1. 结论

| agent | 声称的范围 | 结论 | 一句话 |
|---|---|---|---|
| `manyfix` | `many=true` → `Validate` 报 `E_MANY_UNSUPPORTED`；`deployment_test` 从 `ExpectNoError` 改 `ExpectCode` | **通过（6/6 项）** | 行为、测试、文档都对；P2"`Context::Build` 不查 `many`"复核为**误报**（Build 第一步就是 `Validate`），已补回归用例、契约守卫与 `docs/27` 口径 |
| `capidw` | C ABI 追加 `destruct_wait_ns`，靠 `struct_size` 平滑兼容 | **通过（4/4 项）** | 追加字段 + 双阈值门控完整，老尺寸越界用 `PROT_NONE` 页取证；ABI 不升有论证 |
| `dslkeys` | 行式 DSL 补 `auth`/`integrity`；`keel-cli` 读 YAML | **通过（4/4 项）**（原判"不完整"，本次已改判） | 功能实测全对；它那 2 条红断言经复核是**测试自己写错**（产品输出是对的），已改对，且 `cli_test.sh` 已挂进 ctest（§10）。`docs/02` 仍未同步（P2 残留，不是 `dslkeys` 的阻塞项） |

**最严重的缺口不是某一行代码，而是验收口径**：`cli_test.sh`（1530 行，唯一覆盖
`keel-cli` 行为断言的脚本）**不在 ctest，也不在 CI**，而它现在是红的
（**316 通过 / 2 失败**）。`manyfix` 的第 ④ 项和 `dslkeys` 的全部 CLI 证据都只由它
承载——所以 "76/76 全绿" 从设计上就不包含这两项。详见 §2、§6.1、§7。

> **本次（2026-12-17 稍后）已修。** 那 2 条红断言复核后确认是**测试自身写错**
> （doctor 的两行输出、mermaid 的 circle vs double-circle；产品一行没改），已改对；
> 并且把 `tests/cli_test.sh` 与 `tests/gen_idl_test.sh` 都注册进了 ctest：
> `ctest -R cli_test` → **Passed 11.4 s**，`ctest -R gen_idl` → **Passed 2.9 s**，
> 全量 **80/80 通过**（此前树上实际是 78 个，不是 76）。
> §2–§9 保留当时的原文（里面的数字都是"修复前"的），只有结论行按本次结果更新；
> 审计 → 修复 → 剩余欠账的完整记录见 **§10**。

---

## 2. 基线复核：76/76 到底是什么

任务书给的基线是"76/76 全绿"。远端 `--clean` 重建后跑了两遍全量 ctest：

> **本次复核更正**：树上实际注册的是 **78** 个（`ctest -N` 的 `Total Tests: 78`），
> `76` 是任务书里的旧数字——审计之后并发 agent 又注册了 2 个（`docs/74` §1 也记了
> "最终树重跑 78/78"）。再加上本次注册的 `cli_test` / `gen_idl`，现在是 **80** 个。
> 下面这张表里的 75/76、76/76 是**当时**两次运行的结果，保留原样。

| 运行 | 结果 | 备注 |
|---|---|---|
| 第 1 次（clean build 后） | **75/76**，`60 - fault_matrix_test (Failed)` | `99% tests passed, 1 tests failed out of 76` |
| 第 2 次（同一构建，原样重跑） | **76/76**，256.16 s | `100% tests passed` |
| `fault_matrix_test` 单跑 ×3（各带 12 个忙线程） | 3/3 通过 | 20413–20457 checks，0 failures |

失败日志被第 2 次运行覆盖（`Testing/Temporary/LastTest.log` 每次重写），**无法归因**。
能确认的只有：`fault_matrix_test` 在"全量套件连续跑"的场景下会抖，在"单跑 + 合成
CPU 负载"下不抖。它不是三个 agent 的模块，但它决定了"76/76"不是一个确定性信号。

另一件更重要的事：**`cli_test.sh` 根本不在这 76 个里**（**现状**：已注册进 ctest，
见 §10）。

```bash
$ ctest -N | grep -iE 'cli|kidl|keel_run'
  Test #39: kidl
  Test #63: keel_run
# 没有 cli
```

`CMakeLists.txt` 只注册了 `kidl`（`:351`）与 `keel_run`（`:420`）两个 shell 测试；
`tests/cli_test.sh` 一次都没注册。README 对此是**知情**的（`README.md:99`：
"构建目标 `keel-cli`，**未进 ctest**（`doctor` 依赖真机能力）"），CI 也只跑
`scripts/gate.sh` → ctest（`.github/workflows/ci.yml:48`、`:75`）。所以：

> **"树是绿的" = "ctest 里那 76 个可执行测试这一次都返回 0"。它不覆盖
> `cli_test.sh` 的 318 项断言，而这两个 agent 的行为证据恰好全在里面。**

`cli_test.sh` 的当前实测：

```text
== 结果 ==
  通过 316 项，失败 2 项
  FAILED
```

两次运行都是同样 2 项（见 §5.2）。脚本本身在失败时会 `exit 1`（末尾），但**没有任何
门禁调用它**——这才是"绿"能盖住它的机制。

---

## 3. `manyfix` 审计（6 项）

### 3.1 逐项

| # | 判据 | 实测证据 | 结论 |
|---|---|---|---|
| ① | `Validate` 对 `many=true` 报 **error** 还是 warning | `include/keel/deployment.h:2489` 用的是 `detail::Error(...)`（不是 `Warning`）；`keel-cli doctor` 打印 `ERROR E_MANY_UNSUPPORTED` 且退出 **3** | **通过** |
| ② | `many=true` + **1 个**发布者 → 报错吗 | DSL 配置 `many1.conf`（1 发布者）→ `exit=3`，消息写明 `本图这条通道实际有 1 个发布者（lidar）` | **通过** |
| ③ | `deployment_test` 的 `TestMultiPublisher` 真改成 `ExpectCode` 了吗 | `tests/deployment_test.cc:165-182`：`ExpectCode(..., "E_MANY_UNSUPPORTED", Diagnostic::Level::kError, ...)`，且**补了 1 发布者用例**；ctest `#19 deployment_test` 通过 | **通过** |
| ④ | `keel-cli` 对含 `many: true` 的图真的退出非 0 吗 | `doctor`：DSL `many2.conf` **exit 3**、YAML `many.yaml` **exit 3**；`graph`：exit 3 且 `部署图校验失败，未导出`，`--out` 文件**不存在** | **通过（实测）** |
| ⑤ | `examples/*.yaml` 有没有 `many: true` 残留 | 全目录扫 `many:\s*true`：**0 处**（`examples/full_stack.yaml` 只有注释里的 `auth`/`integrity` 范例） | **通过** |
| ⑥ | 文档（`docs/02`、`docs/40`）同步了吗 | `docs/02-api.md:776,848,918`；`docs/40-yaml.md:78,204,260,266`；另 `docs/23-api-reference.md:7945`、`docs/68-merger.md §6`、`docs/27`、`docs/60` 均已改口径 | **通过** |

关键输出原文（完整命令见 §8）：

```text
===== 1) many2.conf (DSL, 2 pubs) =====
exit=3
ERROR E_MANY_UNSUPPORTED: 通道 "out" 声明了 many=true，但多发布者未实现：…
…本图这条通道实际有 2 个发布者（lidar、camera）。many 字段只为兼容旧配置而保留，只能写 false

===== 2) many1.conf (DSL, 1 pub) =====
exit=3
…本图这条通道实际有 1 个发布者（lidar）。…

===== 3) many.yaml (YAML, 1 pub) =====
exit=3
…本图这条通道实际有 1 个发布者（lidar）。…

===== 8) graph on many2.conf =====
exit=3
keel-cli graph: 部署图校验失败，未导出
no dot file (good)
```

补充实测：`keel-run --config many.yaml --print-plan` 也 `exit=3` 并报
`E_MANY_UNSUPPORTED`（`keel_run.cc:1280/1319` 走 `Profile::Create → Validate`），
所以**运行入口没有被漏掉**。

### 3.2 残留（P2，原判据）→ 2026-12-17 复核：**误报，已关闭**

原始判据（静态阅读）：`Context::Build` **不检查 `channel.many`**
（`include/keel/context.h:1711-1718` 只判 `pub->second.size() > 1`），所以
`many=true` + 1 个发布者"能装出来且没有诊断"。

复核发现这条判据漏读了同一个函数的**第一步**：`Context::BuildImpl` 在
`include/keel/context.h:1636` **无条件**调用 `deploy::Validate(spec)`，而
`many=true` 在那里是 error 级 `E_MANY_UNSUPPORTED`（无论几个发布者）。`Context`
的构造函数是私有的，四个 `Build` 重载都走 `BuildImpl`——公共 API **没有**
"绕过 Validate 直接 Build"的路径。原先建议的"一行修法"没有可触发的场景。

远端实测（2026-12-17，x86-64，`/tmp/keel-cm`；探针只构造 1 通道 / 1 组件，
`many` 分别取 false/true，每次先 `Validate` 再 `Build`）：

```text
[many=0] Validate diagnostics=1 has_error=0
  WARN W_CHANNEL_UNCONSUMED: 通道 "many_probe_channel" 由组件 solo 发布，但没有任何组件订阅
[many=0] Build ok=1 error=(empty)
[many=1] Validate diagnostics=2 has_error=1
  ERROR E_MANY_UNSUPPORTED: 通道 "many_probe_channel" 声明了 many=true，…实际有 1 个发布者（solo）…
[many=1] Build ok=0 error=ERROR E_MANY_UNSUPPORTED: 通道 "many_probe_channel" 声明了 many=true，…
```

所以真正不成立的是**文档口径**：`docs/27-context.md:807` 的"即使绕过 `Validate`
直接 `Build`，也会被 `E_CONTEXT_MULTI_WRITER` 拒绝"对 `many=true` + 1 发布者
不成立——Build 确实拒绝，但报的是 `E_MANY_UNSUPPORTED`（Validate 那一步），
而且 1 个发布者本来就不是 `E_CONTEXT_MULTI_WRITER` 的形状。

修复方式（不是补一条重复规则）：

- `docs/27-context.md §5/§8/错误码表` 改成"Build 自带校验、没有绕过路径"；
- `tests/context_test.cc` 增加 `TestManyRejectedWithoutPrevalidation`：**不预先
  调 `Validate`**、`many=true` + 1 发布者直接 `Build`，断言 `nullopt` +
  `E_MANY_UNSUPPORTED`；
- `Context::Build` 增加 `E_CONTEXT_MANY_UNSUPPORTED` **契约守卫**：只在
  `Validate` 的 many 规则回归/被删掉时可达，正常路径不叠加第二条诊断。

---

## 4. `capidw` 审计（4 项）

### 4.1 逐项

| # | 判据 | 实测证据 | 结论 |
|---|---|---|---|
| ① | `struct_size` 兼容逻辑对不对？老尺寸**不越界**有测试吗 | 逻辑：`src/capi_runtime.cc:859-882`，先取 `struct_size` 副本，`< v1(40)` 报 `KEEL_ERROR_INVALID_ARGUMENT`，`>= 40` 读前 5 字段，`>= 48` 才读 `destruct_wait_ns`。测试：`tests/capi_runtime_test.cc:1627-1765` 用 `GuardedBytes`（`:1507-1557`，`mmap` + 尾页 `mprotect(PROT_NONE)`）把 v1 结构体**紧贴不可访问页**放置——多读 1 字节就 SIGSEGV | **通过** |
| ② | `KEEL_ABI_VERSION` 升了吗？该不该升 | **没升**（`include/keel/capi.h:51` 仍是 `1u`）。实测 `keel-cli --version`：`ABI: 1（capi.h KEEL_ABI_VERSION=1，链接库 keel_abi_version()=1）一致`。判断：**不该升**——追加字段 + `struct_size` 门控两个方向都兼容（老二进制/新库 → 走默认；新二进制/老库 → 老库只读老字段），论证在 `docs/29-supervisor.md:386-394` | **通过** |
| ③ | 有没有"老尺寸 → 用默认值"的**实测**证据 | `capi_runtime_test` 实跑：`sizeof = 48, v1 struct_size = 40`；`destroy = 100.2 ms (v1 has no destruct_wait_ns -> default 100 ms)`；半字段（`struct_size=44`）`100.2 ms`；超大结构（`>48`）`10.1 ms`（传入值生效） | **通过** |
| ④ | `keel_supervisor_options_init()` 设了默认值吗 | `src/capi_runtime.cc:837-842`：`struct_size=sizeof(...)`、`destruct_wait_ns=100ms`；`tests/capi_runtime_test.cc:1046-1051` 断言 `struct_size` 与 `100 ms` 默认值 | **通过** |

关键输出原文：

```text
[sup] struct_size = v1 (old caller) -> default 100 ms, no out-of-bounds read
  sizeof = 48, v1 struct_size = 40
  destroy = 100.2 ms (v1 has no destruct_wait_ns -> default 100 ms)
[sup] struct_size boundaries: half field / oversized / too small
  half-declared field: destroy = 100.2 ms (falls back to 100 ms default)
  oversized struct: destroy = 10.1 ms (destruct_wait_ns = 10 ms honored)
629 checks, 0 failures
all capi_runtime tests passed
```

三档 `struct_size` 的行为（头文件 `include/keel/capi_runtime.h:258-281` 与
`docs/23-api-reference.md:11057-11078` 逐条对齐）：

```text
<  offsetof(destruct_wait_ns)                  = 40  → INVALID_ARGUMENT，一个字段都不读
>= 40 且 < 48                                       → 读前 5 个，destruct_wait_ns 用默认 100 ms
>= 48                                               → 读 6 个；不回写 struct_size、不碰尾巴
```

### 4.2 结论

**没有发现缺口。** 这一项是三个里最干净的：边界（半字段/超大/过小）都有用例，
"不越界"不是靠"没崩"而是靠页保护取证，默认值、回写约定、文档、ABI 决策齐全。
`KEEL_ABI_VERSION` 不升的决策也与 `docs/02-api.md:1575`（"破坏性变更必须提升"）
不冲突——追加字段不是破坏性变更。

---

## 5. `dslkeys` 审计（4 项）

### 5.1 逐项

| # | 判据 | 实测证据 | 结论 |
|---|---|---|---|
| ① | 行式 DSL 的 `auth`/`integrity` **真的能用**吗 | `include/keel/config.h:862-873` 真赋值（不是只放行键名），取值映射走 `deploy::ParseAuthMode` / `ParseIntegrity`（`:1168-1211`），并按 `:1574-1578` 回写；实测 DSL `auth.conf` → `doctor` **exit 0**，`security.auth_channels=[{"name":"points","mode":"mac64"}]`、`integrity_channels=["points"]`；`badauth.conf`（`auth: mac65`）→ **exit 3** + `只允许 none、mac32 或 mac64` | **通过** |
| ② | `keel-cli doctor --config x.yaml` 能读 YAML 吗 | `tools/keel_cli.cc:479-523` 按**后缀**选解析器（`.yaml/.yml` → YAML，其余 → 行式 DSL）；实测 `auth.yaml` → `config_format= yaml`、`status= ok`；`doctor` 文本 `配置解析  many.yaml（YAML）：1 通道 / 2 组件 / 1 进程`；且 `many.yaml` 真被 YAML 解析器吃下（否则会报 `未知块类型 version`） | **通过** |
| ③ | 默认值是否零影响（不写 = `none`/`off`） | `plain.conf`（不写两键）→ `doctor` **exit 0** + `✅ 通道安全开关  1 条通道全部 auth=none、integrity=off（默认值，段布局与未声明这两个键时逐字节一致）`；`config_test.cc:222-224` 断言默认值；`cli_test.sh:1271` 断言 dot 默认**不加**标签 | **通过** |
| ④ | `cli_test.sh` 有对应断言吗 | **有**（`:515-748` DSL/YAML 等价、doctor 安全开关、非法取值；`:1269-1308` dot/mermaid 标签、DSL 导出），**但这些断言现在红 2 项**（下节），且该脚本不在门禁内 | **不完整** |

"doctor 读什么格式"这个任务书里的关键问题，答案已经落地并被实测：**按后缀**，
后缀与内容不一致时按后缀解析并报错（错误里写明按哪种格式），不做内容嗅探
（`tools/keel_cli.cc:487-494` 写了取舍）。

### 5.2 `cli_test.sh` 的两条红

```text
460:  FAIL 安全开关项是 ⚠️ 不是 ❌
       输出里没有匹配 /⚠.*通道安全开关.*auth=mac64/
1294:  FAIL mermaid 标出 auth / integrity
       输出里没有匹配 /commands\(\(\("commands<br/>auth=mac64 integrity=on"/
```

两条都是**测试自身写错**，产品输出是对的：

**(a) `tests/cli_test.sh:722`** —— 期望 `⚠.*通道安全开关.*auth=mac64` 落在**同一行**，
但 doctor 把标题和明细分成了两行，而 grep 是行内的：

```text
⚠️ 通道安全开关       1 条通道声明 auth（mac64 ×1），1 条开启 integrity
                         "points": auth=mac64 integrity=on
```

`⚠` 在第一行、`auth=mac64` 在第二行，`.*` 跨不过换行 → 永远不匹配。断言意图
（"是 ⚠️ 不是 ❌"）本身是对的，写法不成立。

**(b) `tests/cli_test.sh:1287-1288`** —— 期望 `commands(((`（**三个**左括号，
mermaid 的 double-circle），渲染器实际输出的是 `((`（circle，与 dot 的
`shape=ellipse` 对应）：

```text
expected: commands((("commands<br/>auth=mac64 integrity=on"
actual  : points(("points<br/>auth=mac64 integrity=on"))
```

差一个括号，属笔误级。

### 5.3 为什么这 2 条红能一直没人管

`cli_test.sh` 不在 ctest（§2），CI 也不调；它的 `exit 1` 只对"亲手跑它的人"可见，
而人工调用又经常 `| tail`，退出码在管道里也被忽略。**树绿与它无关**，所以两条红可以
一直躺着。

### 5.4 文档缺口（P2）

`docs/02-api.md` 的 §5.1 明确说"语法**逐字**摘自 `include/keel/config.h` 的文件头"，
但那份片段（`:770-777`）只有 5 个通道键，**没有 `auth` / `integrity`**——而
`config.h:18-19` 的文件头里就有这两个键。同一篇的 `ChannelSpec` 结构（`:842-849`）
也只列到 `many`，缺 `auth`/`integrity` 字段；稳定错误码表（`:912+`）缺
`E_AUTH_MODE_INVALID` / `E_AUTH_PAYLOAD_TOO_LARGE` / `E_INTEGRITY_MODE_INVALID`。

`docs/40-yaml.md:627-629`、`docs/72-channel-auth.md:393`、`docs/71-ring-integrity.md:441`
都已同步，**只有 `docs/02` 这篇手写 API 总览没跟上**。它是"逐字摘自"的自我声明，
所以这算一处硬伤，不算"举例从简"。

### 5.5 一个既有边界（不是缺口，但要说清）

行式 DSL **没有任何执行入口**：`keel-run` 只读 YAML（`docs/40-yaml.md:629` 明说
"`keel-run` 至今不读行式 DSL"）。所以 DSL 里的 `auth`/`integrity` 能做的只有
**声明 → 解析 → `Validate` → 预算 → `doctor`/`graph` 展示**，数据面永远不会因为一份
`.conf` 而真的开认证。这是整个行式格式的既有定位，不是 `dslkeys` 引入的；但它意味着
"DSL 的 auth 能用"这句话的边界要写清楚。

---

## 6. 缺口清单（按严重度）

### 6.1 P0 —— 验收口径不含本轮的行为证据

- **`tests/cli_test.sh` 未注册进 ctest**（`CMakeLists.txt` 里没有它；README:99 承认；
  CI 走 `gate.sh` → ctest，也不含它）。
- 它当前 **316/318**，两条红都在 auth/integrity 断言块（§5.2）。
- 后果：`manyfix` 的第 ④ 项，以及 `dslkeys` ①③ 里的 **CLI/doctor 侧证据**与第 ④ 项，
  **在"76/76"里一项都没被验证**（库层的 `config_test` 覆盖解析与默认值，但覆盖不到
  `keel-cli` 的退出码与输出）。我是人工跑出来的，不是门禁跑出来的。

### 6.2 P1 —— `fault_matrix_test` 抖动

- 两次全量 ctest：75/76（`fault_matrix_test` Failed）→ 76/76；单跑 3 次（含负载）全过。
- 失败日志被覆盖，未归因。它不属三个 agent，但让"76/76"失去确定性。

### 6.3 P2 —— `Context::Build` 不查 `many`（`manyfix` 残留）→ **误报，已关闭**

- 原判据只看了装配段循环，漏了 `BuildImpl` 第一步的 `deploy::Validate`。
- 实测 `many=true` + 1 发布者：`Build` 返回 `nullopt`，错误含
  `E_MANY_UNSUPPORTED`（原始输出见 §3.2）。
- 已补 `TestManyRejectedWithoutPrevalidation` 与 `E_CONTEXT_MANY_UNSUPPORTED`
  契约守卫；`docs/27-context.md` 的 §5/§8/错误码表已改成"Build 自带 Validate，
  没有绕过路径"。

### 6.4 P2 —— `docs/02-api.md` 未同步 `auth`/`integrity`（`dslkeys` 残留）

- DSL 语法片段、`ChannelSpec` 结构、稳定错误码表三处都缺（§5.4）。
- 其余文档（40/71/72/23）都已同步。

### 6.5 非缺口（已确认无问题）

- `many=true` + 0/1/2 发布者：三种都被 `E_MANY_UNSUPPORTED` 拒绝（0 发布者那条只做了
  代码核对，未单独造图）。
- `examples/` 无 `many: true` 残留。
- `KEEL_ABI_VERSION` 不升：双向兼容成立，文档有论证。
- `struct_size` 三档边界：全部有测试（含 `PROT_NONE` 越界取证）。

---

## 7. 「树是绿的」这个信号有多少可信度

**作为"没有编译错误、库层没有回归"的信号：可信。**
`--clean` 重建 `-Werror` 零警告，76 个 ctest 两遍里至少一遍全过，`deployment_test`
/`capi_runtime_test`/`config_test` 这些库层用例是真跑真过的（`capi_runtime_test`
还报了 629 项真实 checks）。

**作为"这三个 agent 的工作做完了"的信号：不可信，而且这次它确实骗了人。**
三条独立理由：

1. **口径不覆盖。** 76 个里没有一个 `keel-cli` 行为断言。`manyfix` 最关键的第 ④ 项
   （"keel-cli 真的退出非 0 吗"）和 `dslkeys` 的全部 CLI 证据，只存在于
   `cli_test.sh`——一个**不在 ctest、不在 CI、当前还是红**的脚本。
2. **不是确定性。** 同一份树、同一个构建，两次全量跑一次 75/76、一次 76/76。
   "绿"里至少有一个用例是抖的。
3. **绿不区分"跑了"和"没跑"。** 这正是 `docs/74-silent-pass.md` 整篇在讲的事：
   ctest 只认 0/非 0，而**根本没注册的测试**连 0/非 0 都没有。`cli_test.sh` 是
   `74` 那三类"没跑"之外的第四类——**不在册**。

所以对"树是绿的"的正确读法是：

> **绿 = "ctest 在册的 76 个用例这一次都过了"。**
> 它不等于"本轮改动被验证"，也不等于"没有任何红"。
> 判断一次交付是否完成，必须再问一句：**"它的证据在不在册？在册的那次是不是红的？"**

具体到本轮：`capidw` 的证据全部在册且真过（还带页保护取证）；`manyfix` 的库层证据
（`deployment_test`）在册，CLI 证据在册外、由我人工补跑；`dslkeys` 的功能对，但证据
不在册、且在册外是红的。**三个 agent 里两个的"完成"是人工补跑才确认的，不是树告诉
我的。**

---

## 8. 复现

### 8.1 基线

```bash
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Dir /tmp/keel-af -Push -Fresh
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Command "cd /tmp/keel-af && bash scripts/build_linux.sh --clean --jobs 16 2>&1 | tail -40"
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target x86 -Command "cd /tmp/keel-af/build/linux && ctest --output-on-failure 2>&1 | tail -25"
```

### 8.2 `cli_test.sh`（不在册的那套）

```bash
cd /tmp/keel-af && bash tests/cli_test.sh build/linux
# 期望看到：通过 316 项，失败 2 项 / FAILED（§5.2 的两行）
```

### 8.3 审计用的夹具

都放在 `/tmp/af`。下面为节省篇幅把 `component` 块压成一行；**实际文件是多行**的
（`component lidar {` / `process: ecu` / … / `}`），否则行式解析器会报格式错。

```text
# many1.conf —— many=true 且只有 1 个发布者
channel solo {
    payload_bytes: 64
    delivery: latest
    subscribers: 1
    many: true
}
component lidar { process: ecu  outputs: [solo]  period_ms: 10  wcet_us: 1000 }
component sink  { process: ecu  inputs:  [solo]  period_ms: 10  wcet_us: 1000 }

# auth.conf —— DSL 的两个安全开关
channel points {
    payload_bytes: 64
    delivery: latest
    subscribers: 1
    auth: mac64
    integrity: on
}
component src  { process: ecu  outputs: [points]  period_ms: 10  wcet_us: 1000 }
component sink { process: ecu  inputs:  [points]  period_ms: 10  wcet_us: 1000 }
```

```bash
CLI=/tmp/keel-af/build/linux/keel-cli

# ① many：DSL / YAML / 1 发布者 / 导出
$CLI doctor --config /tmp/af/many2.conf ; echo "exit=$?"     # 3 + E_MANY_UNSUPPORTED
$CLI doctor --config /tmp/af/many1.conf ; echo "exit=$?"     # 3 + "实际有 1 个发布者"
$CLI doctor --config /tmp/af/many.yaml  ; echo "exit=$?"     # 3（走 YAML 解析器）
$CLI graph  --config /tmp/af/many2.conf --out /tmp/af/many.dot ; echo "exit=$?"  # 3，无 dot

# ② capidw：老尺寸 → 默认值 / 不越界
/tmp/keel-af/build/linux/capi_runtime_test | grep -A4 'struct_size = v1'

# ③ dslkeys：DSL 的 auth 能被看见；YAML 按后缀解析
$CLI doctor --config /tmp/af/auth.conf --json | python3 -c 'import json,sys;print(json.load(sys.stdin)["security"])'
$CLI doctor --config /tmp/af/auth.yaml --json | python3 -c 'import json,sys;print(json.load(sys.stdin)["config_format"])'
$CLI doctor --config /tmp/af/badauth.conf ; echo "exit=$?"   # 3 + 合法取值
$CLI doctor --config /tmp/af/plain.conf   ; echo "exit=$?"   # 0 + "全部 auth=none、integrity=off"
```

---

## 9. 一句话给下一个接手的人

`capidw` 可以直接签收；`manyfix` 可以签收——`Context::Build` 的 P2 经复核为
误报（Build 第一步就调 `Validate`，实测 `many=true` + 1 发布者被
`E_MANY_UNSUPPORTED` 拒绝），已补回归用例、契约守卫与 `docs/27` 口径；
`dslkeys` 的功能可以签收，**签收前必须**把
`cli_test.sh` 的两条断言改对并把它挂进 ctest（否则下一个 agent 还会在同一片
"绿"里踩到同一块地板）。
