# 78 · RK3588 离线：本轮未复验（GCC 11.4 兼容性静态审查 + 一键复验手册）

> 平台：Linux（aarch64，RK3588 / Orange Pi 5 Max，8 核；上一轮实测工具链 `g++ 11.4.0` /
> `glibc 2.35` / `cmake 3.22.1`）。
> 验证状态：**未验证**——板子 `172.30.3.55` 从 2026-12-17 10:21 之前起就不在网络上，
> 本轮**整树构建与 ctest 一项都没跑**，也没有任何 load / 温度 / `/dev/shm` 读数。
> 本文**没有改任何产品/测试代码**，也**没有改** `scripts/remote.ps1` / `scripts/remote.sh`。
> 快照时间 2026-12-17 10:44–11:05；审查期间工作区仍在被改写（§3），所以"当前整棵树"
> 只能按 §3 的哈希认定。

本文回答四个问题：

1. 为什么这一轮没有 RK3588 的结果？→ 板子掉线，三条独立路径 + 三组对照（§2）。
2. 如果 GCC 11.4 真要拦这一轮的新代码，最可能拦在哪？→ 逐文件静态审查，**没有找到**
   只被 13 接受、被 11 拒绝的写法（§4）。
3. GCC 11.4 与 13.3 的差异清单里，哪些能用静态证据排除、哪些**只能上机**？→ §5 的
   四列判据表：11 项里 8 项静态可判，3 项必须上机。
4. 最低编译器要求变了没有？→ **没变**，仍是 GCC ≥ 11；本轮新代码**没有**新增门槛（§6）。

---

## 1. 结论摘要

| 问题 | 答案 | 证据 |
|---|---|---|
| 整树 Release `-Werror` 构建 | **本轮没跑**（板子离线） | §2 |
| 80 项 ctest | **本轮没跑**，真实结果未知 | §2 |
| load / 温度 / `/dev/shm` | **一项都没采到**，不给数字 | §8 |
| `bash scripts/check_headers.sh` | **本轮没跑**；44 个公开头文件清单按脚本规则在本地复算一致 | §4.2、§7 |
| 新代码有没有 GCC 11.4 不支持的写法 | **没有找到**：C++20/23 语法 0 处、C++20 头文件 0 处、特性测试宏 0 处、比对版本更新的 `#pragma diagnostic` 名字 0 处 | §4.2 |
| 最容易在 11.4 上翻车的三处 | ① 布局指纹的 **32 条 `offsetof` 进 constexpr**（`runtime.h`）；② 浮点 `charconv`（`yaml.h`，GCC 11 起才有）；③ `SCHED_DEADLINE` 的可见性（**已证 glibc 2.35 就有**，不成立） | §4.3–§4.5 |
| GCC 11.4 vs 13.3 的差异 | 8 项静态可排除，**3 项只能上机**（`-Wmaybe-uninitialized` / `-Wstringop-overflow` 一类的假阳性差异、aarch64 代码生成、`offsetof` 常量折叠的实测） | §5 |
| 最低编译器要求 | **没变：GCC ≥ 11（libstdc++ 11）**；本轮新代码没有新增版本要求 | §6 |
| 下次怎么一键复验 | §7 给了可直接粘贴的七步命令（含环境采集、`-j 4`、全量 ctest、`check_headers`、指纹跨机对照） | §7 |

一句话：**这一轮 RK3588 的答案是"没有答案"——板子不在线。能给的是一份"如果它在，
GCC 11.4 会从哪儿咬人"的静态审查，和一份板子回来即可执行的复验脚本。**

---

## 2. 离线证据

### 2.1 三条独立路径都指向"主机不在网络上"

| # | 路径 | 结果 |
|---|---|---|
| 1 | `scripts\remote.ps1 -Target rk3588 ...` | 连 `$HOME` 都取不到：`cannot resolve remote $HOME`（脚本第 79 行的 `ssh echo $HOME` 超时） |
| 2 | 裸 `ssh -o ConnectTimeout=15` | `ssh: connect to host 172.30.3.55 port 22: Connection timed out` |
| 3 | 从 x86 中转机（`172.30.2.34`，即基线机）反向探测 | `ping -c 2 172.30.3.55` **100% packet loss**；`timeout 5 bash -c '</dev/tcp/172.30.3.55/22'` **被拒** |

TCP 层单独计数：`6 × 5 s`（30 s）+ `1 × 20 s` + 事后 `2 × 3 s` **全部未建立连接**。
不是"板子忙"——忙的机器内核仍会完成三次握手把连接排进 accept 队列；这里是 SYN 都没有回。

### 2.2 三组对照说明"不是我们这边坏了"

| 对照 | 结果 | 说明 |
|---|---|---|
| `172.30.2.34:22`（x86 基线机） | **通**，`remote.ps1 -Target x86` 能执行命令（`hostname` = `breton-platform`，16 核，load 4.61，`g++ 13.3.0`） | 本机 ssh / askpass / 网络栈正常 |
| `172.30.13.200:22`（Jetson，**另一个子网**） | **通** | 跨子网路由本身工作 |
| `172.30.3.18:22`（**与板子同一个 /24**） | **通** | `172.30.3.0/24` 这一段网络从本机可达；**只有 `.55` 不在** |

第三行是关键：它把"可能是网关不转发 172.30.3.x"这个解释排除掉了。

### 2.3 旁证：板子掉线早于 10:21

`build\ssh\keel-16076-93ec96be.tgz`（34 777 517 B，mtime **10:21:15**）是一次
**没有被清理**的推送残留。`remote.ps1` 的代码路径只有一种会留下它：`-Push` 时
`ssh` 的 prepare 步骤失败（第 111 行 `throw`），此时本地 tar 不会被删除；`scp`
失败反而会删。

也就是说：**10:21 已经有一次对某台 Linux 靶机的推送在 ssh 握手阶段失败**，而本轮
开工时间是 10:44。板子至少 10:21 就已经不可达。

### 2.4 轮询记录（按 lead 的"每 2 分钟一次、最多 15 分钟"）

8 次 TCP/22 探测，间隔 125 s，**全部未建立连接**（10:50:10 → 11:04:45，跨度 14 m 35 s）：

| 时刻 | 结果 | 时刻 | 结果 |
|---|---|---|---|
| 10:50:10 | connect=False | 10:58:30 | connect=False |
| 10:52:15 | connect=False | 11:00:35 | connect=False |
| 10:54:20 | connect=False | 11:02:40 | connect=False |
| 10:56:25 | connect=False | 11:04:45 | connect=False |

轮询按"最多 15 分钟"收尾；收尾时仍未恢复，所以本文**没有**实测章节。

### 2.5 两件需要主动披露的事

1. **扫段**：在"不要扫网段"的指示到达**之前**，我对 `172.30.3.0/24` 做过一次
   **TCP/22 探测**（每个地址一个 SYN；连上就 close，不读 banner、不认证、不发应用层
   数据）。结果是 24 个地址的 22 端口开放，`.55` 不在其中。指示到达后没有再扫；
   §2.2 第三行的 `.18` 也只是单点复核，不是扫段。这条记为流程问题（该先问再动），
   不作为技术结论的依据——真正支撑结论的是 §2.1 的三条路径与 §2.2 的三组对照。
2. **碰了一次 Jetson**：为了回答"glibc 2.35 到底有没有 `SCHED_DEADLINE`"（这决定
   `sched_deadline_test` 在板子上能不能编过），我在 Jetson 上执行了一条**只读**的
   `ldd --version` + `grep`（§4.4）。没有构建、没有跑测试、没有写文件。结果顺带证明
   Jetson 是 `glibc 2.39` / `g++ 13.3`，与 x86 同代，**不能**代替板子的 2.35——所以
   真正的证据改从 glibc 2.35 的源码取（§4.4）。

---

## 3. 快照：这棵树在审查期间还在变

任务说的是"当前整棵树（80 项测试）"。实测发现**这棵树没有冻结**：审查期间
`include/keel/rtps.h` 在 10:47 还是 **47 763 B**，到 **10:50:54 变成 73 129 B**，是
`rtpsdisc` 正在往里加发现协议（`ParseSpdp` / `ParticipantProxyData` 已经出现）。

因此本文的审查对象是下表这一刻的字节（与 `docs/00-index.md` 记录的"80 注册用例、
80/80 通过（x86 / GCC 13.3.0 / 268.12 s）"是同一天的快照，但不是同一毫秒）：

| 文件 | 字节 | mtime | SHA-256（前 16 位） |
|---|---:|---|---|
| `CMakeLists.txt` | 43 795 | 12-17 10:34:14 | `ACAA28635A6AF821` |
| `include/keel/rtps.h` | 73 129 | 12-17 10:50:54 | `D0C640E17C287FAA` |
| `include/keel/context.h` | 113 126 | 12-17 10:35:01 | `14C08C1DE32F1B83` |
| `include/keel/runtime.h` | 117 144 | 12-16 20:30:35 | `D3250E1DEFD2C728` |
| `include/keel/yaml.h` | 132 802 | 12-17 10:30:24 | `15CFEB345D848B97` |
| `tests/sched_deadline_test.cc` | 34 086 | 12-16 20:19:09 | `B91419F5425CB621` |
| `tests/plugin_abi_test.cc` | 25 102 | 12-16 20:31:49 | `3FEF2B47F771F3D3` |
| `tests/yaml_degradation_test.cc` | 46 183 | 12-16 20:17:28 | `8C88473D4FE4821D` |
| `tests/service_graph_test.cc` | 29 608 | 12-17 10:19:12 | `CBE740A0666786ED` |

**对下次复验的直接影响**：即使板子在线，也要么在推送前冻结工作区，要么接受"编到一半
文件被改"。§7 的第 0 步就是先记录 9 个关键文件的哈希，事后对齐。

---

## 4. 静态审查：GCC 11.4 会从哪儿咬人

### 4.1 判据（先说清"能证什么、不能证什么"）

静态审查**不能**替代编译。所以每一条结论只落在三种可判定的问题上：

1. **库实现门槛**：这个标准库设施在 libstdc++ 11 里存在吗？（例：浮点 `from_chars`/
   `to_chars` 是 GCC **11** 才完整的，10 及更早只有整数。）
2. **语言特性门槛**：这段语法在 `-std=c++17` 下是标准写法，还是 C++20/23？（例：
   `consteval`、`<=>`、`[[likely]]`、designated initializers。）
3. **诊断名字门槛**：`#pragma GCC diagnostic ignored "-Wxxx"` 里那个 `-Wxxx` 在 GCC 11
   里存在吗？**不存在就是硬错误**——`-Wpragmas` 会被 `-Werror` 升级成 error。

除此之外的一律归入"只能上机"（§4.7、§5）。

### 4.2 全树机械扫描（44 个公开头 + `src` + `tests` + `tools` + `examples` + `bench`）

| 检查项 | 命中 | 判据 |
|---|---:|---|
| C++20/23 标准库头（`<span> <bit> <ranges> <format> <concepts> <latch> <barrier> <semaphore> <source_location> <compare> <numbers> <syncstream> <coroutine> <any>`） | **0** | 全树实际 include 了 **47 个**不同的标准头（按 `^#include <name>` 去重），最新的一批是 `<optional>`(46 处)、`<initializer_list>`(11)、`<filesystem>`(7)、`<shared_mutex>`(3)、`<charconv>`(2)；**没有** `<string_view>`、`<variant>`、`<any>`、`<execution>`、`<bit>` |
| `std::` C++20/23 设施（`bit_cast`、`endian`、`atomic_ref`、`jthread`、`ssize`、`midpoint`、`lerp`、`to_address`、`erase_if`、`format`、`source_location`、`is_constant_evaluated`、`byteswap`、`popcount`…） | **0** | 正则全树扫描 |
| C++20 语言特性（`consteval`、`constinit`、`concept`、`requires` 子句、`<=>`、`[[likely]]`/`[[unlikely]]`、`[]<...>` 模板 lambda、缩略函数模板 `f(auto x)`、designated initializers `{.a=1}`） | **0** | 8 类启发式扫描，唯一"命中"是 `tools/keel_gen.cc` 里的**关键字黑名单字符串表**（生成 C++ 时拒绝这些词），不是用法 |
| 特性测试宏 `__cpp_lib_*` / `__cpp_*` | **0** | 没有任何"按特性宏降级"的代码——因为压根没用到需要降级的东西 |
| `#pragma GCC diagnostic ignored "-W…"` 的名字 | **2**：`-Winvalid-offsetof`、`-Wdeprecated-declarations` | 两个都是 GCC 4 时代就有的名字，**GCC 11 认识**，不会触发 `-Wpragmas` |
| `__attribute__((target(...)))` / `__builtin_cpu_supports` / `__builtin_ia32_pause` | 都在 `#if defined(__x86_64__)` 里（`e2e.h`、`lat_1mb.cc`、`soak_test.cc`） | aarch64 走 `__asm__(".arch_extension crc\n\tcrc32cx …")`（`e2e.h:281`），是**汇编器级**的，与 GCC 版本无关 |
| `-Werror` 涉及的编译选项 | `-Wall -Wextra -Werror -O2` 三项（`CMakeLists.txt:100-103`） | 没有 `-Wdangling-reference`（GCC 13 才加）一类"新版本专属警告"被无条件写进 CMake |

`CMakeLists.txt` 的测试注册数：**76 个 `keel_add_test(...)` + 4 个独立 `add_test(NAME ...)`**
（`kidl` / `gen_idl` / `keel_run` / `cli_test`）= **80**，与基线一致；默认标签 `fast`，
慢测试另带 `slow;stress|soak|fuzz|bench`（`docs/00-index.md` 记的 `fast 68` 由此而来）。

`check_headers.sh` 的公开头文件清单按脚本自己的排除规则（去掉 `keel/detail/*`、
`keel/test/*`、`*_impl.h`）在本地复算：**44 个**，与索引里的 `OK: 44 个…` 一致。
本轮**没有在板子上跑**这个脚本（没有 g++ 11.4 可用），见 §8。

### 4.3 布局指纹：32 条 `offsetof` 进 `constexpr`（`include/keel/runtime.h:407-596`）

这是本轮新代码里**唯一一处"11 与 13 可能真的不一样"**的地方，也是我花时间最多的地方。

结构：

* 64 位 FNV-1a（`offset basis 14695981039346656037`、`prime 1099511628211`），
  `LayoutFingerprintMix` 逐字节按**小端**混入（跨端序同值同哈希）；
* 混入次序：magic 字符串 → 算法版本 `1` → `kPluginAbi` → 14 个类型的
  `sizeof/alignof` → 5 组字段表共 **32 条 `offsetof`**
  （`ComponentBuildInput` 5 + `deploy::ComponentSpec` 13 + `deploy::ServiceSpec` 9 +
  `deploy::TypeId` 3 + `ContextCallResult` 2 = **32**）；
* 全部是 `inline constexpr` 变量 + `constexpr` 函数，最终落在
  `inline constexpr uint64_t kPluginLayoutFingerprint = …`，再用
  `static_assert(kPluginLayoutFingerprint != 0)` 兜"算法退化成 0"。

GCC 11 相关的两个问题：

1. **`offsetof` 在常量表达式里能不能用**：这里用的是 `__builtin_offsetof`，对
   "布局完整、无虚基类"的类型在**解析期**就折叠成整数常量，GCC 11 与 13 一致。
   这些结构体含 `std::string`/`std::vector`/`std::map`，按 C++17 不是 standard-layout，
   所以 `offsetof` 属于"条件支持"——GCC 会发 `-Winvalid-offsetof`，而
   `runtime.h:469-470` 用 `#pragma GCC diagnostic ignored "-Winvalid-offsetof"` 压掉，
   收尾 `#pragma GCC diagnostic pop` 平衡（`runtime.h:542-543`）。
2. **`-Werror` 把"未知诊断名"变成硬错**：`-Winvalid-offsetof` 是 GCC 4.0 时代的名字，
   GCC 11 认识，**不构成风险**（这是 §4.2 特意把"诊断名字"单列一项的原因）。

正确性不是靠"编译器说没问题"保证的：`tests/plugin_abi_test.cc` 会把**每一条
`offsetof` 与真实对象的成员地址差**逐一比对（`plugin_abi_test.cc:309-361`，注释里
明确写了 `offsetof` 对非 standard-layout 是条件支持，所以要拿真对象钉），再把
"旧头文件编出来的插件"加载进来，用指纹不等来拒绝（`:377-405`）。

**结论**：写法本身是 C++11/14 级别的 `constexpr`，GCC 11.4 支持；风险等级**低**，
但"32 条全是常量表达式"这句话只有真编一次才算数 → 归入 §5 的"低风险、仍需上机"。

### 4.4 `SCHED_DEADLINE`：5 处未保护的用法 + 一个已经证伪的怀疑

**怀疑**：`tests/sched_deadline_test.cc` 里 `SCHED_DEADLINE` 有 5 处**没有**被
`#if defined(SCHED_DEADLINE)` 保护（`:308` `pthread_attr_setschedpolicy`、`:317`
`pthread_setschedparam`、`:416`/`:493`/`:587` 的字面量断言），只有 `:299-301` 的保护。
如果板子的 glibc 2.35 不定义这个宏，**整棵树在 RK3588 上编不过**（x86 的 glibc 2.39
定义它，所以基线全绿也发现不了）。

**证伪**：glibc 2.35 的 `sysdeps/unix/sysv/linux/bits/sched.h` 原文（
[glibc-2.35 分支](https://raw.githubusercontent.com/bminor/glibc/glibc-2.35/sysdeps/unix/sysv/linux/bits/sched.h)）：

```c
#define SCHED_OTHER		0
#define SCHED_FIFO		1
#define SCHED_RR		2
#ifdef __USE_GNU
# define SCHED_BATCH		3
# define SCHED_ISO		4
# define SCHED_IDLE		5
# define SCHED_DEADLINE		6
```

`__USE_GNU` 由 `_GNU_SOURCE` 打开，而 **g++ 在 Linux/glibc 上默认就定义
`_GNU_SOURCE`**（libstdc++ 依赖它）。所以：

* 这个宏在 GCC 11.4 + glibc 2.35 上是可见的，**不是版本差异**；
* `__NR_sched_setattr`：aarch64 走 `asm-generic/unistd.h` 的通用表，该号自 Linux 3.14
  起固定为 **274**（在 Jetson 的同一份 generic 表上实测到 `#define __NR_sched_setattr 274`）。
  板子的 `linux-libc-dev`（Ubuntu 22.04，5.15/5.19）属于同一条通用表，因此
  `src/pal/rt_posix.cc:74` 的 `#if defined(SYS_sched_setattr)` 分支在板子上应当是**开**的
  ——这一条是**推断**（没能在板子上直接 grep），列进下次复验的第一批检查。

PAL 侧的写法本身是"版本无关"的教科书做法：

* 不依赖 glibc 的 `struct sched_attr`（glibc 从 2.35 到 2.39 都不导出），而是
  **照 uapi 逐字段复刻 56 B 结构**（`rt_posix.cc:84-95`），并用
  `static_assert(sizeof(SchedAttr) == 56)` 钉住（`:98`）——`-Werror` 下这是编译期硬约束；
* 调 `syscall(SYS_sched_setattr, 0, &attr, 0)`，返回 **errno 而不是 -1**，让调用方
  能区分 `EINVAL`（参数错）/`EPERM`（无 `CAP_SYS_NICE`）/`ENOSYS`（平台不支持）；
* 三态约定：**能力不可用不算失败**（没有 `CAP_SYS_NICE` → 降级 + `priority_applied=false`），
  `pthread_attr_setschedpolicy(SCHED_DEADLINE) == EINVAL` 反而被当成**正面证据**
  （glibc 白名单里没有 DL，证明"创建期表达不了"）。

**结论**：`sched_deadline_test` 在 GCC 11.4 / glibc 2.35 上**应当能编过**；运行期是否
拿到 `SCHED_DEADLINE` 取决于板子上有没有 `CAP_SYS_NICE`（登录用户是 `orangepi`、非
root，预期走降级分支；测试按三态约定不把"能力不可用"判成失败）。

### 4.5 浮点 `charconv`：这棵树唯一的硬门槛，本轮没有再加一处

`include/keel/config.h` 与 `include/keel/yaml.h` 都用
`std::from_chars(..., std::chars_format::general)` 与 `std::to_chars(..., chars_format::general)`
解析/格式化 `double`。**浮点版 `charconv` 是 libstdc++ 11 才完整实现的**——这是
"GCC ≥ 11"这条最低要求的唯一硬来源（`docs/70` §8 已记录）。

`yaml_degradation_test` 走的正是 `yaml::Deployment`（YAML → `yaml::Deployment::degradations`
→ `config::DegradationSpec` → `supcfg::Validate/Build`），所以它**继承**这条门槛，
**没有新增**调用点。GCC 11.4 满足。

### 4.6 `Context::Build` 的 `many` 检查：三层，且第三层是"回归守卫"

`many` 是本轮"让没实现的能力必须报错"的代表案例，写法上分三层（都不是版本敏感的）：

| 层 | 位置 | 行为 |
|---|---|---|
| 部署层（唯一判据） | `include/keel/deployment.h:2481-2495` | `channel.many == true` → **`E_MANY_UNSUPPORTED`**（error，不是 warning）；`many == false` 且 ≥2 个发布者 → `E_MULTI_PUBLISHER` |
| 装配层（契约守卫） | `include/keel/context.h:1696-1703` | 只在 `diagnostics` 里**没有** `E_MANY_UNSUPPORTED` 时补一条 `E_CONTEXT_MANY_UNSUPPORTED`，避免叠加第二条错误 |
| 装配层（最后防线） | `context.h:1710-1719` | 真的出现两个 Publisher 写同一段 → `E_CONTEXT_MULTI_WRITER` |

第三层不是重复校验，而是"如果哪天 `Validate` 的 many 规则被删掉/回归，装配层也不会把
一个不存在的能力悄悄装出来"。三个错误码的文案都指向同一条出路（拆通道 + 显式汇聚组件
`merger.h` 的 `Merger`），`many` 字段只为兼容旧配置保留、只能写 `false`。

### 4.7 `rtps.h`（1320 行，73 129 B @ 10:50:54）

新加的是 RTPS 最小子集 + SPDP：20 B Header（`RTPS` magic + version + vendor + 12 B GUID
prefix）、4 B 子消息头、`0x15` DATA、4 B 封装头、`ParameterId` 表、`Locator`、SPDP
`ParticipantProxyData` 的解析（`ParseSpdp` / `ParseSpdpPayload`）。

它用到的标准库**只有**：`std::array`、`std::optional`、`std::numeric_limits`、
`std::memcpy/memset/memcmp`（全树扫描：`memcpy` 11 次、`array` 7 次、`numeric_limits`
6 次、`memset` 2 次、`optional` 2 次、`memcmp` 1 次，**没有** `std::string`/`vector`/
`map`/`chrono`）。`inline constexpr` 常量 + `static_assert` 钉宽度（Header 20 B、
Encapsulation 4 B、Duration 8 B、Locator 24 B）都是 C++17 写法。

**结论**：GCC 11.4 无风险。

### 4.8 静态审查**不能**证明什么（诚实清单）

1. `-Werror` 下的**假阳性差异**：GCC 11 有过、GCC 13 已修的
   `-Wmaybe-uninitialized` / `-Wstringop-overflow` / `-Warray-bounds` 误报（典型在
   `-O2` + 内联 + `std::optional`/`std::vector` 路径上）。11.4 是 11.x 最后一个版本，
   大部分已回移，但**这棵树在 13.3 上干净恰恰不能证明它在 11.4 上干净**——反方向的
   蕴含才成立。`docs/73` 记录过 GCC 13 的 `-Warray-bounds` 误报把 ASan 构建挡死，
   说明这一类问题在这棵树上是**真实存在过**的。
2. `constexpr` 求值深度/步数上限：本处规模极小（32 条 × 十几字节），不构成风险，
   但"上限"这件事只能由编译器说了算。
3. aarch64 的代码生成：seqlock 屏障、`-O2` 下的原子降级等，是**架构**问题不是
   **编译器版本**问题，且 `docs/69`/`docs/47` 已有 aarch64 证据——但本轮的
   `sched_deadline`、`rtps`、`yaml_degradation`、`service_graph` 是**新代码**，
   没有 aarch64 执行记录。

---

## 5. GCC 11.4 vs 13.3：差异清单与判据

只列"这一轮新代码可能踩到"的差异；"静态可判"指上表那三类可判定问题。

| # | 差异 | 11.4 vs 13.3 | 本轮新代码是否触碰 | 判据 | 只能上机？ |
|---|---|---|---|---|---|
| 1 | 浮点 `std::from_chars`/`to_chars` | GCC **11** 起完整；10 及更早只有整数 | 触碰（`yaml.h`/`config.h`，`yaml_degradation` 间接） | 静态可判：11.4 满足，**门槛不变** | 否 |
| 2 | C++20/23 语言特性（`consteval`/`<=>`/`requires`/designated init…） | 11 在 `-std=c++17` 下拒绝，13 同样拒绝 | **0 处** | 静态可判 | 否 |
| 3 | C++20 标准库头/设施 | 11 的 C++17 模式下不可用 | **0 处** | 静态可判 | 否 |
| 4 | `#pragma GCC diagnostic ignored "-W…"` 的名字 | 新版本会加新名字；老编译器遇到不认识的名字 → `-Wpragmas` → `-Werror` 硬错 | 只有 `-Winvalid-offsetof`、`-Wdeprecated-declarations`（都存在于 GCC 4） | 静态可判 | 否 |
| 5 | `__attribute__((target("sse4.2")))` / `__builtin_cpu_supports` | 仅 x86 有意义 | 都在 `#if defined(__x86_64__)` 内；aarch64 走 `.arch_extension crc` 内联汇编 | 静态可判 | 否 |
| 6 | `SCHED_DEADLINE` 宏可见性 | 取决于 **glibc**，不取决于 GCC | 触碰（`sched_deadline_test` 5 处不带 `#if`） | 静态可判：glibc 2.35 `bits/sched.h` 有（§4.4） | 否 |
| 7 | `struct sched_attr` / `sched_setattr` 包装 | glibc 2.35 与 2.39 **都没有** | 代码自己复刻 56 B + `syscall(SYS_*)`，`#if defined(SYS_sched_setattr)` 守卫 | 静态可判 | 否 |
| 8 | `-Wall -Wextra` 的**警告集合** | 13 比 11 多（`-Wdangling-reference` 等），但也会**修掉** 11 的假阳性 | 全树都受影响 | **只能上机**：`-Werror` 下 11 独有的假阳性只有 11 能判 | **是** |
| 9 | `offsetof` 在 `constexpr` 里折叠 | 两边都折叠成常量；`-Winvalid-offsetof` 已压制 | 32 条（`runtime.h`） | 低风险；"32 条全是常量表达式"需编译确认 | **是**（低风险） |
| 10 | aarch64 代码生成（屏障/原子/内联汇编） | 与 GCC 版本正交，但 11 与 13 的优化器不同 | 新测试的并发路径 | **只能上机** | **是** |
| 11 | CMake 3.22 vs 3.28+ 语法 | `cmake_minimum_required(3.20)`，未用新语法 | 无 | 静态可判（上一轮 3.22.1 已通过） | 否 |

**给"差异清单"的一句话**：这一轮新代码**没有引入**任何"GCC 11 不支持、GCC 13 支持"的
写法；真正还没被证伪的只剩第 8/9/10 三条，而它们都属于"编译器/架构的执行细节"，
不是"用错了标准"。

---

## 6. 最低编译器要求：**没变**

| 项 | 结论 | 依据 |
|---|---|---|
| 最低 GCC | **仍为 GCC ≥ 11（libstdc++ 11）** | 浮点 `charconv`（`config.h`/`yaml.h`）仍是全树唯一硬门槛（§4.5），本轮没有新增第二类门槛 |
| 本轮是否"更硬" | **没有**。`rtps.h`、`sched_deadline`、`service_graph`、`plugin_abi` 指纹、`Context::Build` many 全部落在 GCC **7 就能编**的 C++17 子集里；只有 `yaml_degradation` 间接继承旧的 charconv 门槛 | §4 |
| 新增的隐含要求 | 两条，都被 GCC 11 满足：① 32 条 `offsetof` 必须能在 `constexpr` 里求值（`__builtin_offsetof` 常量折叠）；② `SCHED_DEADLINE` 宏在 `_GNU_SOURCE` 下可见（glibc 2.35 已证，§4.4） | §4.3、§4.4 |
| 如果哪天要降到 GCC 10 | 会先被**浮点 charconv** 拦住（不是这轮的新代码），其次才是 `offsetof` | §4.5 |
| 如果哪天要支持 clang | 需重新验证 `#pragma GCC diagnostic`（clang 认这个名字）与 `__attribute__((target))` 在 aarch64 的拼写；`CMakeLists.txt` 已经允许 Clang | §4.2 |

---

## 7. 下次一键复验（板子回来照抄）

前提：**不要改** `scripts/remote.ps1` / `remote.sh`；远端 `cd` 被劫持，一律绝对路径；
`-j` ≤ 4；板子上有用户的 `qcar_*` 与 72 h soak（上一轮 PID 3698211）——**不 kill、不清理
不属于本次的 `/dev/shm` 段**。

```powershell
# 0) 先记录本地快照（板子回来前后各一次，事后对齐"编的是哪棵树"）
Get-FileHash include\keel\rtps.h,include\keel\context.h,include\keel\runtime.h,include\keel\yaml.h,`
  tests\sched_deadline_test.cc,tests\plugin_abi_test.cc,tests\yaml_degradation_test.cc,`
  tests\service_graph_test.cc,CMakeLists.txt -Algorithm SHA256 |
  Select-Object @{n='f';e={Split-Path $_.Path -Leaf}},Hash

# 1) 全新目录推树（/tmp/keel-rk5 专用，避免与其它 agent 的 /tmp/keel-* 冲突）
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target rk3588 `
  -Dir /tmp/keel-rk5 -Push -Fresh

# 2) 环境快照（load / 温度 / /dev/shm / soak 与 qcar 是否还活着）
#    远端命令用**单引号**给 PowerShell，`$z` 才不会被本地展开
powershell -NoProfile -ExecutionPolicy Bypass -File scripts\remote.ps1 -Target rk3588 `
  -Dir /tmp/keel-rk5 -Command 'uname -a; g++ --version | head -1; cmake --version | head -1; nproc; uptime; cat /proc/loadavg; free -m; df -h /dev/shm; ls -la /dev/shm | head; pgrep -a soak_test; pgrep -a qcar_ | head -8; for z in /sys/class/thermal/thermal_zone*/temp; do printf "%s " $z; cat $z; done'
```

```bash
# 3) Release + -Werror configure 与构建（-j 4）
cmake -S /tmp/keel-rk5 -B /tmp/keel-rk5/build -DCMAKE_BUILD_TYPE=Release \
      -DKEEL_WERROR=ON 2>&1 | tee /tmp/keel-rk5-configure.log | tail -20
cmake --build /tmp/keel-rk5/build -j 4 2>&1 | tee /tmp/keel-rk5-build.log | tail -5
echo "WARN=$(grep -c 'warning:' /tmp/keel-rk5-build.log) ERR=$(grep -c 'error:' /tmp/keel-rk5-build.log)"

# 4) 全量 ctest（80 项；慢测试 soak/fuzz/stress/bench 也在内）
ctest --test-dir /tmp/keel-rk5/build --output-on-failure -j 4 2>&1 | tee /tmp/keel-rk5-ctest.log | tail -25

# 5) 头文件自包含（44 个公开头）
bash /tmp/keel-rk5/scripts/check_headers.sh -j 4 2>&1 | tee /tmp/keel-rk5-headers.log | tail -5

# 6) 三个重点用例各跑 3 遍（时序类单次不算数）
for t in sched_deadline_test yaml_degradation_test service_graph_test; do
  for i in 1 2 3; do
    /tmp/keel-rk5/build/$t >/tmp/keel-rk5-$t-$i.log 2>&1; rc=$?
    echo "$t run$i rc=$rc $(grep -cE 'FAIL|failed' /tmp/keel-rk5-$t-$i.log) fail-lines"
  done
done

# 6b) plugin_abi_test 需要构建目录做参数（CMake 里是 ARGS ${CMAKE_CURRENT_BINARY_DIR}）
/tmp/keel-rk5/build/plugin_abi_test /tmp/keel-rk5/build >/tmp/keel-rk5-plugin_abi.log 2>&1
echo "plugin_abi rc=$?"

# 7) 跨机指纹对照：aarch64 与 x86 的布局指纹必须相同（同为 LP64 + 同一份 libstdc++ 布局）
#    测试自己会打印 "layout=0x%016llx"（tests/plugin_abi_test.cc:384、:395）
grep -o 'layout=0x[0-9a-f]\{16\}' /tmp/keel-rk5-plugin_abi.log | sort -u

# 8) 收尾再采一次环境（load / 温度 / /dev/shm 残留）
cat /proc/loadavg; df -h /dev/shm; ls -la /dev/shm | head
```

判读口径（与基线一致）：

| 现象 | 判定 |
|---|---|
| `WARN=0 ERR=0` 且最后一行 `Built target …` | 编译期通过（**这是本轮唯一没拿到的东西**） |
| `80 tests, 0 failed` | 与 x86 基线一致；任何 1 红都要按 `docs/70` §6 的方式归因（是时序判据还是功能判据） |
| `OK: 44 个公开头文件全部自包含可编译` | 与索引记录一致 |
| 指纹与 x86 不同 | **严重**：说明 aarch64 与 x86 的布局分叉，插件 ABI 不能跨架构复用，要单独写进 `docs/76`/`docs/70` |
| `sched_deadline_test` 里 `pthread_attr_setschedpolicy` 返回非 22 | 说明 glibc 行为变了，§4.4 的结论要改 |

四个重点用例的**运行时断言数**基线（x86 记录）与它们自己打印的那一行——这两项
静态数不出来（本文件静态数到的 `CHECK*`/`EXPECT*` **宏出现次数**是
`yaml_degradation_test` 185、`service_graph_test` 61，循环里的断言只写一次，
所以运行时数更大）：

| 用例 | 基线断言数 | 认这一行输出 |
|---|---:|---|
| `yaml_degradation_test` | 221 | `=== yaml_degradation_test: 221 checks, 0 failures ===` |
| `service_graph_test` | 102 | `全部 102 项检查通过` |
| `plugin_abi_test` | — | `正常插件     abi=1 layout=0x…`（其后的 32 条 `offsetof` 逐条比对在 `[4]`） |
| `sched_deadline_test` | 109，跳过 2（`docs/66` §11.6 记录，非 root x86） | `检查 N 项，失败 0 项，跳过 K 项` + `ALL PASS`；板子上若以普通用户跑，`K` 会不同（环境 `[skip]` 不算失败） |

---

## 8. 本轮**没有**采集到的数据

| 项 | 状态 |
|---|---|
| 构建 warning/error 计数、`.o`/可执行文件数、wall time | **没有**（没连上） |
| 80 项 ctest 的通过/失败与耗时 | **没有** |
| `loadavg`（qcar + soak 常驻下的真实负载） | **没有**——一个数字都不给，避免把 x86 的 load 当板子的写进本文 |
| SoC / bigcore / littlecore / GPU / NPU 温度 | **没有** |
| `/dev/shm` 占用与残留 | **没有** |
| 72 h soak（PID 3698211）是否还在跑 | **未知**（板子掉线可能意味着它已经随主机一起没了，恢复后第一件事就是查 `pgrep -a soak_test`） |

---

## 9. 与既有文档的关系 / 本轮变更

* 本文是 [`docs/70`](70-rk3588-final.md)（62 项时代的 RK3588 全量复验）的**后续轮次**，
  但**没有取代**它：70 的实测仍然有效，本文只补"这一轮为什么没有实测"与静态审查。
* 本文不动 `docs/36`（最初的 RK3588 验证）、`docs/37`（30 min soak）、
  `docs/51`（72 h soak）的任何结论。
* 本轮只新增本文件与 [`docs/00-index.md`](00-index.md) 的一行索引；产品代码、测试代码、
  `scripts/*` 全部未改。
* 下一次（板子回来）在本文末尾追加"§10 实测结果"，并把验证状态从「未验证」改为
  「部分验证」或「已验证」——按索引 §2 的口径，升级必须有实测证据。
