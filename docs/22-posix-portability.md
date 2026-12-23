# 22 · POSIX 移植审计：把「从没编译过的 Linux 代码」变成「可核查的 Linux 代码」

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-15。
> 说明：结论以 §13 的三台真机复核为准；正文是移植前审计记录。

> **本文是移植前审计记录（过程证据，保留原文）**。审计当天下午移植完成并跑通；文中的"未在 Linux 编译/运行""本机是 Windows""Windows 全绿 27/27"等表述**描述的是审计当时的状态**，现已作废。
> 移植后的实测结果见文末 **§13 移植后复核**：x86-64 / Jetson aarch64 / RK3588 aarch64 三台机器上 **41/41 ctest 全绿**，GCC 13.3/11.4 `-Wall -Wextra -Werror` 零警告。**该 41/41 是移植当天的记录，保留不改**；测试总数随后增至 **50/50**（当前数量以 `scripts/build_linux.sh` 的 ctest 汇总行为准）。
> §3–§5 的 P0/P1/P2 修复项与 §9 的逐条验证状态，一起在 §13 里对账；**§9 中仍有未被覆盖的条目**，请以 §13 为准。

> 审计时间：2026-12-15 ｜ 审计对象：`src/pal/shm_posix.cc`、`src/pal/notify_posix.cc`、POSIX 相关的构建与绑定核分支
> 审计立场：**假设这些代码在 Linux 上一定跑不起来**，逐条找反例；凡是本机无法证实的，一律标成「未验证」，不用静态推理冒充真机结论。
> 结论先说：找到 **4 个 P0、6 个 P1、3 个 P2**，其中 P0/P1 已全部修掉；另有 **3 条任务书里的怀疑经核对不成立**（代码本来是对的），以及 **14 项只能上真机验证**（§9，本文最重要的一节）。

---

## 1. 结论摘要

| 级别 | 含义 | 数量 | 状态 |
|---|---|---|---|
| **P0** | 在 Linux 上必然行为错误（不是"可能"） | 4 | 已修 |
| **P1** | 特定条件下崩/挂/难诊断 | 6 | 已修 |
| **P2** | 构建/链接/一致性隐患 | 3 | 已修（1 项受修改范围限制只报告） |
| — | 任务书怀疑但实际不成立 | 3 | 无需改，见 §7 |

一句话：**原来的 POSIX 实现不是"有点小问题"，而是"第一轮 ctest 跑完就会在 /dev/shm 里留下一堆垃圾、第二次同名创建永久失败、跨进程唤醒可能各自拿到不同信号量"**——这三件事在 Windows 上都被内核的"最后一个句柄关闭即回收"掩盖了，所以 Windows 全绿完全不能说明 POSIX 分支是对的。

最需要记住的一条（审计当时成立）：**Windows 构建 + ctest 全绿（当时 27/27），与 POSIX 分支是否可编译、可运行，零相关性**。`CMakeLists.txt` 里的 `if(UNIX AND NOT APPLE)` 分支在 Windows 上根本不会被求值（见 §9.3）。这也是后来直接砍掉 Windows 构建的原因——留着它只会制造"全绿"的错觉。

---

## 2. 审计方法与它的边界

审计当时本机是 Windows，没有 g++/clang++、没有 Linux 头文件；msys 的 `bash.exe`/`sh.exe` 被沙箱的命名管道限制挡住（`couldn't create signal pipe, Win32 error 5`），WSL 被拒绝（`Wsl/E_ACCESSDENIED`）。所以当时只能用下面这些替代手段（移植后这些手段全部被真机取代，见 §13）：

| 手段 | 能证明什么 | **不能**证明什么 |
|---|---|---|
| 逐行读代码 + 对照 man 手册（shm_open(3)、sem_open(3)、sem_wait(3)、sem_overview(7)） | 语义、错误码、名字规则、生命周期 | 本机头文件里符号到底可不可见 |
| MSVC + 自写 POSIX 桩头文件编译（§2.1） | C++ 语法、类型、成员访问、`#if` 分支、强转 | 真实函数签名、特性宏、链接 |
| bash 结构检查器（heredoc/引号/块关键字/行尾） | 脚本结构自洽、LF 行尾 | `bash -n` 级别的完整语法 |
| Windows 全量构建 + ctest | **只**证明 Windows 分支没被改坏 | POSIX 分支的任何事 |
| ~~真机 Linux 构建 + ctest~~（移植后补上） | 全部：编译、链接、运行时行为 | — |

> **明确不做的事**：不声称"审计过就等于能跑"。§9 列出的 14 项，静态审计一项都替代不了。

### 2.1 替代编译（只证明语法，不证明可移植性）

用 MSVC 编译两个 POSIX 源文件，配一套自写桩头文件（`sys/mman.h`、`semaphore.h`、`unistd.h`、`fcntl.h`、`sys/stat.h`、`sys/types.h`），并把 `include/keel/pal/{shm,notify}.h` 里 `#if defined(_WIN32)` 的成员选择强制走 POSIX 分支（因为 MSVC 必然定义 `_WIN32`）：

```
cl /nologo /std:c++17 /utf-8 /EHsc /W4 /I<stub>/inc /I<stub> /FI<stub>/posix_extra.h /c src/pal/shm_posix.cc
cl ... /c src/pal/notify_posix.cc
cl ... /DKEEL_POSIX_USE_SEM_CLOCKWAIT=1 /c src/pal/notify_posix.cc   # 另一条分支
cl ... /c <从 check_posix.sh 里抽出的 smoke.cc>
```

结果：**4 次编译全部 0 error / 0 warning（/W4）**。这能排除拼写错误、类型错误、`#if` 写反、强转丢失这类"一上 Linux 就编译失败"的低级问题，但**桩头文件的签名是我按 man 手册手写的**，所以它证明不了真头文件一定兼容——这正是 §9.1 的第一条。

### 2.2 脚本检查（`scripts/check_posix.sh` 本身）

- 结构检查器：`heredoc` 终止符成对、引号不跨行、`if/fi`（12/12）、`for/done`（4/4）、`case/esac`（2/2）、`{ }`（3/3）平衡，行尾全 LF（CRLF 会让 Linux 上的 shebang 直接失效）→ **通过**。
- `bash-parser`（npm，纯 JS）AST 解析：该工具不支持数组字面量、嵌套 `$(...)`、以及 heredoc 正文里的圆括号，对我的脚本报"Unclosed $("，这是**工具缺陷不是脚本错误**（同样输入的最小复现也失败）→ 记录为未验证项，见 §9.13。
- **没能执行 `bash -n`**。这是本交付里唯一"我连机械验证都没做全"的部分，必须在 Linux 上补跑。

---

## 3. P0：在 Linux 上必然行为错误

### P0-1 `ShmSegment` 析构不 `shm_unlink` → 段名泄漏，且同名创建**永久**失败

**原代码**

```cpp
ShmSegment::~ShmSegment() { Close(); }        // 只 munmap + close(fd)
void ShmSegment::Unlink() { if (!owner_) return; ...; Close(); }
```

`include/keel/pal/shm.h` 的契约写的是"析构时若仍是创建者会自动调用 [Unlink]"——Windows 实现靠"最后一个句柄关闭即回收"天然满足，POSIX 实现**直接违约**。

**为什么 Linux 上是必然错误**

- `shm_open(3)`：`shm_unlink()` 才移除名字；"once all processes have unmapped the object, deallocates and destroys the contents"。名字不 unlink 就一直在 `/dev/shm` 里。
- 于是 `Create(name,…)`（`O_CREAT|O_EXCL`）在**任何一次进程异常退出、或调用方忘了显式 `Unlink()`** 之后都会永远返回 `nullopt`。
- 全仓库 `tests/` 里 **0 处**调用 `Unlink()`（grep 确认），全指望析构。也就是说 Linux 上每跑一次测试就往 `/dev/shm` 里丢若干段；容器默认 `/dev/shm` 只有 64 MB，跑够次数后 `ftruncate` 仍会成功、`memset` 写入时收 **SIGBUS**（见 §9.4）。

**这不是理论问题：现有测试会直接红**

`tests/channel_test.cc` 的 “duplicate channel name is rejected” 用例（约 614-619 行）写着“创建者销毁后名字可以复用”，并在 `first.reset()` 之后
断言 `Publisher::Create(opts)` 成功。Windows 上成立（最后一个句柄关闭即回收），旧 POSIX 实现下
必然失败：段名还在 `/dev/shm`，`O_CREAT|O_EXCL` 返回 `EEXIST`，`Create` 返回 `nullopt`。
也就是说 **`channel_test` 会在 Linux 上第一个暴露 P0-1**，不需要任何压测或长跑。

反过来，`tests/discovery_test.cc` 的生命周期用例（约 703-712 行）要求**加入者的析构不能 unlink**：`Registry` 的 `Open()` 一侧 `owner_` 为假，`Unlink()` 是 no-op，这一点新旧实现都满足；修完 P0-1 后仍然满足。

**修法**

- 析构改调 `Unlink()`（`owner_` 为假时等价于 `Close()`，无副作用）。
- 移动赋值在覆盖自身字段前也调 `Unlink()`，否则"移动进一个已持有名字的对象"同样泄漏。

```cpp
ShmSegment::~ShmSegment() { Unlink(); }
ShmSegment& ShmSegment::operator=(ShmSegment&& other) noexcept {
    if (this != &other) { Unlink(); /* 再接管 other 的字段 */ }
    ...
}
```

### P0-2 `Notifier` 析构不 `sem_unlink`；且 `Create` 先 `sem_unlink` 再 `O_EXCL` 制造竞争

**原代码**

```cpp
Notifier::~Notifier() { Close(); }                       // 只 sem_close
::sem_unlink(full.c_str());                              // Create 里先删名字
sem_t* s = ::sem_open(full.c_str(), O_CREAT | O_EXCL, 0600, 0);
```

两个独立问题：

1. **内核持久性**：`sem_overview(7)` —— "POSIX named semaphores have kernel persistence: if not removed by `sem_unlink(3)`, a semaphore will exist until the system is shut down." 不 unlink 就是永久泄漏（`/dev/shm/sem.*`）。
2. **预清理破坏 O_EXCL 契约**：`notify.h` 写的是"同名已存在时失败"，Windows 实现也确实在 `ERROR_ALREADY_EXISTS` 时返回 `nullopt`。POSIX 版先 unlink 再 O_EXCL，结果是：
   - 两个进程**同时** `Create("x")` 都会成功，各自拿到一个同名但不同实的信号量 → `Signal()` 发不到对方，唤醒**永久丢失**（`wakeup_test` 这类跨进程用例在 Linux 上会表现为随机超时，且极难复现）；
   - 如果旧进程还持有/等待旧信号量，名字被删掉后它会一直等一个再也不会被 post 的对象。

**修法**

- 析构/移动赋值 → `Unlink()`（与 P0-1 同构）。
- 删掉预清理，严格 `O_CREAT|O_EXCL`；崩溃残留由调用方显式 `Unlink()`/`sem_unlink` 处理（名字里已经带 pid+时间戳，正常测试不会撞）。

> 代价：Linux 上"上次被 `kill -9` 留下的名字"不会再被自动吞掉，`Create` 会失败。这是**故意的**：宁可失败得清楚，也不要两个进程各拿一个信号量还以为在通信。

### P0-3 `sem_timedwait` 只认 `CLOCK_REALTIME`：系统时间一跳，等待就错

**原代码** `clock_gettime(CLOCK_REALTIME, &ts)` + `sem_timedwait(sem, &ts)`，且 `clock_gettime` 的返回值没有检查。

`sem_wait(3)` 明确：`abs_timeout` 是"absolute timeout in seconds and nanoseconds **since the Epoch**"。也就是说：

- NTP 把时间往**前**调 1 s → 所有 2 s 超时的等待提前 1 s 返回，`Wait()` 返回 `false`，上层看到"丢唤醒"；
- 往**后**调 → 等待被拉长，可能卡住整个握手（测试会挂到 10 s 握手超时）。

这在数据面里是**误判**而不是"性能问题"：`kLatest` 通道会把一次超时当成一帧丢失。

**修法**（`notify_posix.cc`）

```cpp
#ifndef _GNU_SOURCE                 // 必须在任何系统头之前
#define _GNU_SOURCE 1
#endif
...
#if !defined(KEEL_POSIX_NO_SEM_CLOCKWAIT) && defined(__GLIBC__) && \
    (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 30))
#define KEEL_POSIX_USE_SEM_CLOCKWAIT 1
#else
#define KEEL_POSIX_USE_SEM_CLOCKWAIT 0
#endif
...
#if KEEL_POSIX_USE_SEM_CLOCKWAIT
    sem_clockwait(sem, CLOCK_MONOTONIC, &deadline);   // 单调钟，跳变免疫
#else
    sem_timedwait(sem, &deadline);                    // CLOCK_REALTIME 兼容路径
#endif
```

依据：glibc 的 `semaphore.h` 里 `sem_clockwait` 被 `#ifdef __USE_GNU` 包着（而 `__USE_GNU` 来自 `_GNU_SOURCE`），符号版本 `GLIBC_2.30`；glibc < 2.30 与 musl 都没有它，所以必须留兼容分支，并给出 `-DKEEL_POSIX_NO_SEM_CLOCKWAIT=1` 的显式退路。

> 注意：兼容路径仍然是 `CLOCK_REALTIME`，**在旧发行版上这个缺陷无法彻底消除**（除非改用 futex/eventfd）。这是设计取舍，已写进 §11 差异表。

### P0-4 `shm_open` / `sem_open` 的名字不规范 → Linux 上 `EINVAL`

**原代码**

```cpp
// shm_posix.cc
std::string NormalizeName(const std::string& name) {
    if (!name.empty() && name.front() == '/') return name;   // 带 '/' 就原样返回
    return "/" + name;                                       // 内部 '/' 不管
}
// notify_posix.cc：前缀 "keel.sem." 只在不以 '/' 开头时加
```

`shm_open(3)`：名字是"an initial slash, followed by one or more characters, **none of which are slashes**"。所以：

- 通道名里只要有 `/`（`channel.h` 的 `detail::SegmentName()` 是 `"keel.ch." + channel`，层级命名 `sensor/imu` 完全合法且常见）→ 系统调用返回 `EINVAL`，`Create`/`Open` 静默 `nullopt`；
- 调用方传 `"/foo"` 时，shm 与 sem 的规范化规则**不一致**（shm 原样用，sem 也原样用 → 绕过 `keel.sem.` 命名空间），两套名字容易撞；
- 超长名字：`shm_open` 上限是 `NAME_MAX`（含前导 `/`）；`sem_open` 在 Linux 上更紧，`sem_overview(7)` 说明命名信号量存在 `/dev/shm/sem.<name>`，所以上限是 **`NAME_MAX-4`**（251），不是 255。

**修法**

- 统一规范化：丢掉前导 `/`（`foo`、`/foo`、`//foo` 落到同一命名空间），内部 `/` 改写为 `.`，拒绝空名/内嵌 `\0`/超长名。
- 长度：shm 用 `NAME_MAX`（含 `/`），sem 用 `NAME_MAX-4`（再加上 `keel.sem.` 前缀）。
- `Notifier::name_` 存"逻辑名"，`Unlink()` 用同一个函数复原系统名，避免存两套名字。

**已知代价（写进 §11）**：`a/b` 与 `a.b` 会映射到同一段；这是"让 Windows 上能跑的层级名继续可用"换来的，静态审计无法判断哪个更符合业务预期，需要产品层面拍板。

---

## 4. P1：特定条件下崩溃或极难诊断

### P1-1 `Open` 不校验段实际大小 → 首次访问越界页收 SIGBUS

`mmap` 的长度可以超过文件（对象）实际大小：映射会成功，访问超出 EOF 的那一页时内核发 `SIGBUS`，进程直接被杀，**没有任何 errno**。旧 `Open()` 完全信任调用方传的 `bytes`：

```cpp
const int fd = ::shm_open(...);
void* p = ::mmap(nullptr, bytes, ...);   // bytes 比段大 → mmap 成功
// 上层一读 ring 头就 SIGBUS
```

**修法**：`fstat` 校验 `st_size >= bytes`，不足就 `close` + 返回 `nullopt`（同时挡掉"上一次崩溃留下的半截段"）。

### P1-2 `off_t` 可能是 32 位，`size_t` → `off_t` 强转静默截断

`static_cast<off_t>(bytes)`：在 32 位 Linux（未定义 `_FILE_OFFSET_BITS=64`）上 `off_t` 是 32 位有符号，`bytes = 3 GB` 会截断成一个"看起来成功"的小段，之后全盘错位。

**修法**：`FitsOffT()` 用 `uintmax_t` 比较 `numeric_limits<off_t>::max()`，超了直接失败。

### P1-3 `clock_gettime` 返回值未检查 + `tv_sec` 溢出

旧代码把 `clock_gettime` 当不会失败；`timeout_ns` 也直接加到 `tv_sec`（`uint64_t` 上限 1.8e19 ns ≈ 584 年，`time_t` 可能是 32 位 → 溢出 UB）。

**修法**：检查返回值；超时钳到 10 年（`kMaxWaitNs`），先算进位再归一化 `tv_nsec`。

### P1-4 `Wait(0)` 的语义与 Windows 不一致

`notify_win.cc` 把 0 抬到 1 ms（`WaitForSingleObject(..., ms == 0 ? 1 : ms)`），所以"0 超时"在 Windows 上可能返回 `true`；POSIX 旧代码会拿 `now` 当截止时刻去 `sem_timedwait`，行为依赖 man page 里"能立刻拿到就不报超时"的细则，语义含糊且多一次系统调用。

**修法**：`timeout_ns == 0` 走 `sem_trywait`（纯非阻塞），语义明确、不睡 1 ms；差异记录在 §11。

### P1-5 `Drain()` 遇 `EINTR` 会提前收工，留下未清空的计数

`while (sem_trywait(sem) == 0) {}`：`sem_trywait` 返回 -1 且 `errno == EINTR` 时循环结束，计数没排空 → 下一次 `Wait()` 立刻返回 `true`，被当成"新数据到了"。

**修法**：`EINTR` 继续循环，只有 `EAGAIN` 才算排空。

### P1-6 失败清理路径覆盖 `errno`，诊断信息丢失

`Create` 的失败路径先 `close()` 再 `shm_unlink()`，两个调用都可能改 `errno`，调用方看到的就不是 `shm_open`/`ftruncate` 的真实原因（`EEXIST`/`ENOSPC` 被冲成 `EBADF`/`ENOENT`）。在 Linux 上排障时这一条会直接让人查错方向。

**修法**：每条失败路径 `const int saved = errno; …; errno = saved;`。

---

## 5. P2：构建 / 链接 / 一致性

### P2-1 `CMakeLists.txt` 没有为 POSIX 分支加链接库

`keel_pal` 是 `STATIC` 库，`shm_open`/`clock_gettime` 在 glibc < 2.34 属于 `librt`，`sem_*`/`pthread_*` 属于 `libpthread`；不显式链接的话，**库能编过、测试可执行文件链接失败**（undefined reference to `shm_open`）。这类错误在 Windows 上永远看不到。

**修法**（只动了 POSIX 链接这一处）：

```cmake
# POSIX 平台层：老 glibc（< 2.34）里 shm_open/clock_gettime 在 librt、POSIX
# 信号量与 pthread 在 libpthread，必须显式链接；glibc 2.34 起二者已并入 libc，
# 重复链接是空操作。macOS 没有 librt，且不支持 sem_timedwait，故排除。
if(UNIX AND NOT APPLE)
  target_link_libraries(keel_pal PUBLIC rt pthread)
endif()
```

`PUBLIC` 是必须的：所有测试/示例都只链 `keel_pal`，符号要能传递过去。

### P2-2 `-pthread` 编译选项仍缺（受改动范围限制，只记录）

`pthread` 只给了 `-lpthread` 链接项，没有 `-pthread`（后者额外带 `-D_REENTRANT` 并影响链接顺序）。现代 glibc 头文件不再依赖 `_REENTRANT`，所以**大概率无事**；但规范做法是 `find_package(Threads REQUIRED)` + `Threads::Threads`。本次任务只允许加链接库，故不做，记在 §9.3。

### P2-3 `scheduler.h` 的 `pthread_setaffinity_np` 缺 `_GNU_SOURCE`（不在允许修改范围）

`pthread_setaffinity_np`、`CPU_ZERO`、`CPU_SET`、`CPU_SETSIZE` 在 glibc 里都是 GNU 扩展，声明被 `__USE_GNU` 包着。g++ 编译 C++ 时通常预定义 `_GNU_SOURCE`（libstdc++ 依赖它），所以多半能过；但 clang++/libc++、`-U_GNU_SOURCE`、或换 libc 时就会失败，而且报错会是"`cpu_set_t` 未声明"这种看不出根因的形式。

**建议修法**（交给允许改该文件的人）：在 `scheduler.h` 顶部、`#include <pthread.h>` 之前加

```cpp
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
```

或（更省事）在 CMake 的 POSIX 分支给 `keel` INTERFACE 加 `target_compile_definitions(keel INTERFACE _GNU_SOURCE)`。**注意**：这会改动 `check_posix.sh` 之外的东西，超出本次授权，故未做。

---

## 6. 字节序与对齐

**pal 层没有假设 x86**：段基址由 `mmap` 保证页对齐（≥ `alignof(std::max_align_t)`），`off_t` 偏移固定 0，pal 只做映射不解释内容。`uintmax_t` 比较也与字节序无关。

**风险在段内布局（`dp::Ring`），不在本文件**：

| 项 | 现状 | 结论 |
|---|---|---|
| 字节序 | `std::atomic<uint64_t>` 等按本机字节序写 | 小端 x86_64 ↔ aarch64 互通；**大端（s390x/ppc64 BE）不互通** |
| 字宽 | 段内若含 `size_t`/指针宽度字段，ILP32 与 LP64 布局不同 | 32 位与 64 位进程**不能**共享同一段 |
| 对齐 | 页对齐基址满足 8 字节原子对齐 | OK（但跨架构仍需真机验证，见 §9.11） |
| 原子性 | `std::atomic` 放在共享内存上工作，但 C++ 标准不保证跨进程语义 | 实践可行；建议在文档里把它写成"依赖平台 ABI 的假设" |

---

## 7. 任务书里怀疑、但核对后**不成立**的三条

审计要能说"这条不是问题"，否则等于把清单当结论抄一遍。

| 任务书条目 | 核对结果 |
|---|---|
| **#6 `ftruncate` 失败后未 unlink** | 原代码**已经**在 `ftruncate` 失败后 `close` + `shm_unlink`（旧 62–66 行），`mmap` 失败路径也做了。真正的缺陷是**析构不 unlink**（P0-1），不是这条。本次只补了 `errno` 保留。 |
| **#7 `mmap` 用 `nullptr` 判 `MAP_FAILED`** | 原代码**就是**和 `MAP_FAILED` 比的（旧 69、96 行）。`Close()` 里 `data_ != nullptr` 也没问题，因为 `MAP_FAILED` 从未被存进 `data_`。无改动。 |
| **#8 `sem_timedwait` 的 `EINTR` 没重试** | 原代码**有**重试（旧 94–99 行），而且写法是对的：复用同一个**绝对** `ts`，没有重算超时（重算会把等待窗口越拖越长）。本次只是把它写清楚，并把同样的处理补到 `sem_trywait`（`Drain`/`Wait(0)`）。 |

另外两条任务书提到的缺失头文件：`std::abort` 这两个文件根本没用；`std::memset`/`errno` 原本就有 `<cstring>`/`<cerrno>`。真正缺的是 `<climits>`（`NAME_MAX`）和 `<string>`/`<cstdint>` 的显式包含（原来只靠传递包含），已补。

---

## 8. 不在允许修改范围内、但会挡住 Linux 的发现

| 文件 | 问题 | 影响 | 建议 |
|---|---|---|---|
| `include/keel/scheduler.h` | `pthread_setaffinity_np`/`CPU_SET` 没有 `_GNU_SOURCE`（§5 P2-3） | 换编译器就编译失败 | 头部加宏，或 CMake `target_compile_definitions(keel INTERFACE _GNU_SOURCE)` |
| `include/keel/scheduler.h` | `CPU_SET(core,&set)` 前有 `core < CPU_SETSIZE` 检查 ✅ | 无 | 保持 |
| `tests/scaling_test.cc`（`PinToCore`） | **非 Windows 一律**走 `cpu_set_t`/`pthread_setaffinity_np` 分支 → macOS/FreeBSD 直接编译失败；且 `CPU_SET(core, …)` 没有 `core < CPU_SETSIZE` 越界检查（栈上 `cpu_set_t` 被写越界是 UB）；也没有 `_GNU_SOURCE` | Linux 上多半能编（g++ 预定义宏），但越界写是真实风险；macOS 必挂 | 分支收窄到 `__linux__`，加 `_GNU_SOURCE` 与 `core < CPU_SETSIZE` |
| `tests/scheduler_test.cc` | `#elif defined(__linux__)` 已收窄 ✅，但同样缺 `_GNU_SOURCE` 和 `CPU_SETSIZE` 检查；恢复亲和的 `previous` 未校验 | 同上 | 同上 |
| `examples/pipeline_ipc.cc` | 文件头 `#error` 只允许 Windows | **不是问题**：CMake 只在 `if(WIN32)` 下添加该目标，Linux configure/build 不受影响；`#error` 属于防御性写法，值得保留 |
| `src/pal/clock_posix.cc`（并行新增） | 依赖 `clock_gettime`/`clock_getres` | 本次 CMake 的 `rt` 链接行**同时覆盖**了它（老 glibc 上正需要） | 无需额外改动 |

---

## 9. 只有上真机才能发现的问题（本节最重要）

下面每一条都**不是**静态审计能替代的，按"先做哪个"排序。

### 9.1 真实头文件/特性宏的可见性 —— 第一个 `g++ -fsyntax-only` 见分晓

桩编译用我手写的 `semaphore.h`/`sys/mman.h`，只能证明 C++ 层面正确。真机上可能第一秒就红：

- `sem_clockwait` 是否真的被声明：它被 `#ifdef __USE_GNU` 包着（glibc 源码可查），但**旧发行版的 `semaphore.h` 老到没有这个符号**、或 `_GNU_SOURCE` 被构建系统提前定义成别的值，都会变成 implicit declaration（C++ 里是硬错误）；
- `NAME_MAX` 是否可见：它属于 `<limits.h>` 的 POSIX 部分，特性宏不对时不存在（我加了 `#ifndef NAME_MAX` 兜底，但兜底值 255 是否与目标系统一致，只有真机知道）；
- `CPU_SET`/`CPU_SETSIZE`/`pthread_setaffinity_np` 在 `scheduler.h` 里是否可见（P2-3）；
- `off_t`/`mode_t`/`ssize_t` 的实际宽度与符号性（桩里我写的是 `long`/`unsigned int`）。

> 验证：`bash scripts/check_posix.sh`（第一段就是 `-fsyntax-only`）。

### 9.2 链接期：`-lrt` / `-pthread` 到底要不要、名字对不对

静态审计只能推断"老 glibc 需要 librt"。真机上可能遇到：`-lrt` 不存在（musl）、`-lrt` 存在但符号已经在 libc（glibc ≥ 2.34，空壳库）、`-lpthread` 与 `-pthread` 的差别、静态链接时 `-pthread` 必须放在正确位置。

> 验证：`bash scripts/check_posix.sh` 的链接段（它先试 `-lrt`，失败再退回不带 `-lrt`，两种情况都会打印）。

### 9.3 CMake 的 POSIX 分支是否真的被求值

**Windows 构建完全没有走过 `if(UNIX AND NOT APPLE)` 这一行**——它只在 Linux 上 `cmake -S . -B build` 时才被求值。也就是说：本次"Windows 全绿"对这条改动**零证据**。真正要跑的是：

```bash
cmake -S . -B build-linux -DCMAKE_BUILD_TYPE=Release
cmake --build build-linux -j
ctest --test-dir build-linux --output-on-failure
```

只有这一步能暴露：CMake 语法错误、`rt`/`pthread` 名字不被识别、`-Werror` 下 `include/keel/scheduler.h` 的 GNU 扩展、测试目标链接顺序问题。`scripts/check_posix.sh --cmake` 会做这件事。

### 9.4 `/dev/shm` 的挂载、容量与 `SIGBUS`

这是最典型的"静态审计永远想不到、真机第一分钟就踩"的坑：

- 容器默认 `/dev/shm` 是 **64 MB**；`ftruncate` 在 tmpfs 上**不预留空间**，所以 `Create(100 MB)` 会"成功"，随后 `memset`/首次写入时进程收 **SIGBUS** 被杀（我们的 `Create` 里就有 `memset`，会立刻撞上）；
- `/dev/shm` 可能没挂载、被 `noexec`/`nosuid` 无关地限制、或被 SELinux/AppArmor 拦 `shm_open`；
- 多用户机器上 `/dev/shm/keel.*` 的 0600 权限是否够（跨用户进程共享会 `EACCES`）。

> 验证：`df -h /dev/shm`、`mount | grep shm`、`ls /dev/shm | head`，然后在 `check_posix.sh` 的 smoke 之后 `ls /dev/shm | grep keel` 看有没有残留。

### 9.5 `sem_clockwait` 是否真的走单调钟（用改时间验证）

代码里 `#if` 判断的是 glibc 版本，不是行为。真实验证要制造墙钟跳变：

```bash
# root: 把系统时间往前跳 1 小时，看 2 s 超时的 Wait 是否提前返回
date -s '+1 hour'
```

或更安全地用 `libfaketime`/`faketime` 包裹测试进程。若没有 root，就只能在 `gdb` 里断在 `MakeDeadline`，确认 `clockid_t` 传的是 `CLOCK_MONOTONIC`。

### 9.6 唤醒延迟与抖动的真实分布

Windows 的 `std::chrono::steady_clock` 走 QPC、`WaitForSingleObject` 走内核等待；Linux 走 vDSO + futex，**延迟量级和抖动完全不同**。`wakeup_test`/`lvis_test`/`coalesce_test` 的超时是 2 s（足够宽松，不太会 flake），但：

- `lvis_test` 的 p99、`scaling_test` 的扩展比、`coalesce_test` 的合并收益，**都不能从 Windows 数据外推**；
- 若 Linux 上 futex 唤醒比 Windows 快一个量级，`kTimeoutNs` 这类阈值可能需要重新标定（目前 2 s 有余量）。

### 9.7 `EINTR` 的真实路径

glibc 的 `sem_timedwait` 底层是 futex；被信号打断时**是否真的返回 `EINTR`**、还是内部重启，与内核/glibc 版本有关。重试逻辑看着对，但只有注入信号才能验证：

```bash
# 用 SIGALRM 周期性打断一个正在 Wait 的进程，确认超时时间不被"续命"
```

### 9.8 多进程 / fork-exec 时序

`wakeup_test`、`shm_ring_test`、`shm_rtt_test` 都是父进程 `fork`+`execl` 子进程，靠"重试 Open"握手。Linux 上要看的：子进程能否在父进程 `Create` 之后立刻 `Open` 到（`/dev/shm` 目录项可见性）、`sem_open` 在 `fork` 后的引用计数、`FD_CLOEXEC`（`shm_open` 自动设置）是否让子进程拿不到 fd（我们的子进程是重新 `Open`，所以没事，但这是隐含假设）。

### 9.9 资源泄漏的实测

静态审计只能推断"析构会 unlink"。实测分两层，`scripts/leakcheck.sh` 把两层串起来：

```bash
bash scripts/leakcheck.sh              # 默认 ASan + Release 两套都跑
bash scripts/leakcheck.sh --asan       # 第一层：权威口径，LSan 报分配点
bash scripts/leakcheck.sh --release    # 第二层：mallinfo2 差分，普通构建即可
bash scripts/leakcheck.sh --valgrind   # 可选：valgrind memcheck 复核（慢一个量级）

ls /dev/shm | grep -c '^keel\.'         # 旁证：跑测试前后都必须回到 0
lsof -p <pid> | grep /dev/shm           # fd 是否都关了
```

两套都要跑的理由：ASan 接管分配器后 `mallinfo2()` 看到的 glibc 堆是空的，差分恒为 0；而普通构建没有分配点信息，只能看"净增长"。各自的盲区由另一套补上。两个构建都会跑一次 `leak_test --leak-canary`（故意漏 64 KiB）：ASan 侧要求 LSan 报出 `Direct leak of 65536 byte(s)`（退出码 23），Release 侧要求差分看到 ≥ 65536 B。没有这一步，"0 泄漏"和"探针根本没接上"在输出上无法区分。

> **口径变更（Windows → Linux）**：`include/keel/test/leak.h` 原先只支持 MSVC 调试堆（`_CrtMemCheckpoint`），`scripts/leakcheck.ps1` 也只服务 `/MDd`。两者现已随平台决策替换：
> - 堆：`mallinfo2()`（glibc ≥ 2.33，更老退回 `mallinfo`）的 `uordblks + hblkhd` 差值，配 `/proc/self/statm` 的 resident 作驻留集旁证；`HeapTrackingAvailable()` 在 Linux 上返回 true。
> - 段：POSIX 段在 `/dev/shm/<name>`，用 `shm_open(O_RDONLY)` 探测"这个名字还在不在"，语义等价于原来的 `OpenFileMapping`。
> - fd：`/proc/self/fd` 目录项数，替代 `GetProcessHandleCount`。
> - glibc 不暴露"存活块数"，因此 `HeapBlocksAvailable()` 为 false，块计数列在 Linux 上显示 `n/a`；判定改用"翻倍迭代后差分是否也翻倍"。
> - `scripts/leakcheck.ps1` 删除，由 `scripts/leakcheck.sh` 取代；valgrind 仍可用，但不再是默认手段。

尤其是 `channel.h` 的 `Publisher::Create` 里"段建好了但 ring 初始化失败 → `return nullopt`"这条路径：靠析构 unlink，静态看没问题，实测才知道有没有漏。

### 9.10 绑核与实时优先级在容器/CI 下的行为

`scheduler_test` 会尝试 `pthread_setaffinity_np` 和 `SCHED_FIFO`：

- CI 容器的 cpuset 可能只有 2 个核，`core=3` 会 `EINVAL` → 代码必须优雅降级（`core_actual = -1`），测试是否把它当失败？
- `SCHED_FIFO` 需要 `CAP_SYS_NICE`，普通用户必然失败 → 代码忽略返回值 ✅，但**测试是否断言了优先级**只有真机知道；
- `CPU_SET(core)` 在 `core >= CPU_SETSIZE` 时越界写（`scaling_test` 没有检查，见 §8）。

### 9.11 32 位 / ARM / 大端

- 32 位：`off_t` 宽度（我已加 `FitsOffT`，但边界值要真机验）、`size_t` 参与段内布局；
- aarch64：内存序比 x86 弱，`dp::Ring` 的 acquire/release 是否足够，x86 上测不出来；
- 大端：段内原子按本机字节序，跨架构不互通（§6）。

### 9.12 消毒器与并发

`-fsanitize=address,undefined` 跑一遍全量 ctest；`-fsanitize=thread` 跑 `scaling_test`/`ring_stress`。共享内存上的原子操作在 TSan 下会报"data race on mmap'd region"（TSan 不认跨进程同步），需要人工判断哪些是真问题。

### 9.13 `scripts/check_posix.sh` 自身的 `bash -n`

本机 msys bash 被沙箱挡住、WSL 被拒、`bash-parser` 有已知缺陷（§2.2），所以**这个脚本从未被 bash 解析过**。上机第一件事：

```bash
bash -n scripts/check_posix.sh && shellcheck scripts/check_posix.sh
```

预期问题只可能是拼写/引号级别，但必须真跑。

### 9.14 musl（Alpine）与 macOS

- **musl**：没有 `sem_clockwait`（走 `CLOCK_REALTIME` 兼容路径）、可能没有独立的 `librt`（CMake 的 `rt` 那一行在 Alpine 上可能直接链接失败）；
- **macOS**：`sem_timedwait` 长期未实现（`ENOSYS`）、命名信号量名字上限只有 31 字节、没有 `librt`。本次 CMake 用 `NOT APPLE` 排除，属"明确不支持"而非"已适配"。

---

## 10. 一条命令验证

```bash
bash scripts/check_posix.sh            # 语法 → 编译 → 链接 → 运行时冒烟
bash scripts/check_posix.sh --no-run   # 只验编译/链接（交叉编译、/dev/shm 不可用时）
bash scripts/check_posix.sh --cmake    # 额外跑 CMake 配置 + 构建 + ctest（§9.3）
CXX=clang++ bash scripts/check_posix.sh
```

脚本做四件事：

1. 对每个 `src/pal/*_posix.cc`（自动发现，含并行的 `clock_posix.cc`）跑 `g++ -std=c++17 -Wall -Wextra -Werror -pthread -fsyntax-only`；
2. 额外用 `-DKEEL_POSIX_NO_SEM_CLOCKWAIT=1` 再编一次 `notify_posix.cc`，保证**旧 glibc/musl 的兼容分支也能编译**；
3. 编译成 `.o`，链接一个最小冒烟程序（建段→写→开→读、建信号量→`Wait(0)`→`Signal`→`Wait`→超时、重复 `Create` 必须失败、**请求超过段大小的 `Open` 必须失败**）；
4. 运行冒烟程序；`--cmake` 再跑整仓库构建与 ctest。

**它不覆盖**：§9.1–§9.14 的任何一项（它自己就是一环）。

---

## 11. 与 Windows 的行为差异（有意为之，需上层知晓）

| 行为 | Windows（`*_win.cc`） | POSIX（本次实现） |
|---|---|---|
| 命名对象生命周期 | 最后一个句柄关闭即回收 | 必须 `shm_unlink`/`sem_unlink`；析构已自动做（P0-1/P0-2） |
| `Create` 同名冲突 | `ERROR_ALREADY_EXISTS` → `nullopt` | `O_EXCL` → `nullopt`（**去掉了旧的预清理**，语义终于一致） |
| 崩溃残留 | 内核回收，无残留 | `/dev/shm` 里留垃圾；下次 `Create` 失败，需人工 `rm`/`sem_unlink` |
| `Wait(0)` | 抬到 1 ms，可能返回 `true` | 纯 `sem_trywait`，不阻塞 |
| 超时基准 | `WaitForSingleObject` 的相对超时 | glibc ≥ 2.30：`CLOCK_MONOTONIC`；否则 `CLOCK_REALTIME`（受墙钟跳变影响） |
| 名字规范化 | `Local\keel.<name>`，允许 `/` | 前导 `/` 去掉、内部 `/` → `.`、`NAME_MAX` 限制 |
| `name()` 返回值 | 调用方传入的原名 | 规范化后的逻辑名（正常名字两者相同） |
| 段大小校验 | `MapViewOfFile` 按 `bytes` 映射 | `fstat` 校验，不足直接失败（防 SIGBUS） |
| 创建者析构但还有别的进程持有 | 最后一个句柄关闭才回收：**名字仍在**，新进程还能 Open | 析构即 `shm_unlink`：名字立刻消失，已有映射继续有效，但**新进程 Open 失败** |

---

> 最后一行值得单独说：`include/keel/discovery.h` 的 `Registry` 析构**不**调用 `Destroy()`（只是释放自己的 `ShmSegment`）。于是 POSIX 上"创建者进程退出、但别的进程还挂着"时，注册表的**名字**随创建者一起消失——已加入的进程继续看到同一份内存，但新进程无法再加入；Windows 上只要还有别人持有句柄，名字就还在。这是 `shm.h` 契约（"创建者负责销毁"）的直接后果，但需要 discovery 的负责人确认是否接受。若不接受，正确做法是显式表达 "交接所有权"，而不是靠析构。

## 12. 上机复核顺序（照做即可）

1. `bash -n scripts/check_posix.sh`（§9.13）。
2. `bash scripts/check_posix.sh`（§9.1、§9.2）。
3. `bash scripts/check_posix.sh --cmake`（§9.3）——这一步才是 `CMakeLists.txt` 改动的第一次真实验证。
4. `df -h /dev/shm`，再跑 `bash scripts/check_posix.sh`，完了 `ls /dev/shm | grep keel` 必须为空（§9.4、§9.9）。
5. 跑全量 `ctest --output-on-failure`，记录 flaky 项（§9.6、§9.10）。
6. 用 `faketime` 或 `date -s` 验证超时不受墙钟跳变影响（§9.5）。
7. 注入信号验证 `EINTR` 重试（§9.7）。
8. ASAN/UBSAN 全量、TSAN 跑并发用例（§9.12）。
9. 有余力再上 aarch64 / 32 位 / musl（§9.11、§9.14）。

**审计当天的正确说法是"POSIX 分支已审计、语法已用桩编译验证、但从未在 Linux 上编译和运行过"——不是"POSIX 已支持"。** 移植完成后，这句判断按 §13 更新。

---

## 13. 移植后复核（2026-12-15，Linux 真机）

### 13.1 结论

| 项 | 结果 |
|---|---|
| 构建 | `bash scripts/build_linux.sh` 在三台机器上通过（x86-64 GCC 13.3 / Jetson aarch64 GCC 13.3 / RK3588 aarch64 GCC 11.4） |
| 警告 | `-Wall -Wextra -Werror` **零警告** |
| 测试 | **41/41 ctest 全绿**（含 `shm_ring` / `shm_rtt` / `wakeup` / `coalesce` / `channel` / `discovery` / `leak`） |
| Windows | **已删除**：`CMakeLists.txt` 在 `project()` 之前对 `WIN32` 直接 `FATAL_ERROR`；`src/pal/*_win.cc`、`scripts/build.ps1`、`scripts/leakcheck.ps1` 全部移除 |
| 泄漏检查 | `scripts/leakcheck.sh`（ASan/LSan + `mallinfo2` 差分 + `/dev/shm` 探测 + `/proc/self/fd` 计数）+ `scripts/check_posix.sh` |

### 13.2 §9 逐条对账（哪些已经验过、哪些仍然未验证）

| §9 条目 | 状态 | 依据 |
|---|---|---|
| 9.1 真实头文件/特性宏 | ✅ 已验证 | `scripts/check_posix.sh` 的 `-fsyntax-only` 段在三台机器上通过；`sem_clockwait`、`NAME_MAX`、`CPU_SET` 均可见 |
| 9.2 链接期 `-lrt`/`-pthread` | ✅ 已验证 | CMake 用 `find_package(Threads)` + 可选 `rt`；两台 aarch64 与 x86 都链接成功 |
| 9.3 CMake 的 POSIX 分支 | ✅ 已验证 | 三台机器 `cmake -S . -B build` 均走到 POSIX 分支并注册 41 个测试 |
| 9.4 `/dev/shm` 容量与 SIGBUS | ✅ 已验证（常规容量） | 测试后 `ls /dev/shm \| grep -c '^keel\.'` 回到 0；**超大段（> 容器 64 MB）未测** |
| 9.5 `sem_clockwait` 单调钟 | ❌ **未验证** | 没有做墙钟跳变注入（`date -s` / `faketime`） |
| 9.6 唤醒延迟与抖动分布 | ❌ **未验证** | `wakeup_test` 只验行为，不产出分位数；跨进程 64 B 的实测是 M-LAT-02（p99 228.9 µs FAIL），见 [15 §1.3.1](15-datapath-spec.md) |
| 9.7 `EINTR` 真实路径 | ❌ **未验证** | 没有注入 `SIGALRM` |
| 9.8 多进程 / fork-exec 时序 | ✅ 已验证 | `shm_ring_test` / `shm_rtt_test` / `wakeup_test` 的父子进程握手在 Linux 上通过 |
| 9.9 资源泄漏实测 | ✅ 已验证 | `scripts/leakcheck.sh` 两套（ASan + Release）都跑；`leak_test --leak-canary` 能分别被两侧抓到 |
| 9.10 绑核与 RT 优先级 | ⚠️ 部分 | 容器里 `CAP_SYS_NICE` 缺失时优雅降级有测试；**SCHED_FIFO 真正生效未验证**（测试机未给权限） |
| 9.11 32 位 / ARM / 大端 | ⚠️ 部分 | aarch64 已验证（Jetson / RK3588）；**32 位与大端未验证** |
| 9.12 消毒器与并发 | ⚠️ 部分 | ASan/UBSan 构建（`--asan`）可用；**TSan 未跑** |
| 9.13 `check_posix.sh` 的 `bash -n` | ✅ 已验证 | 脚本在 Linux 上被 bash 正常解析并执行 |
| 9.14 musl / macOS | ❌ **未验证** | 明确不支持：CMake 只对 Linux 验证，macOS 被 `NOT APPLE` 排除 |

> 一句话：**"能编译、能跑、41/41 全绿"已经成立；"POSIX 路径的延迟分布与墙钟/信号鲁棒性"仍未验证。** 后者不影响可用性，但影响任何对外性能承诺。
