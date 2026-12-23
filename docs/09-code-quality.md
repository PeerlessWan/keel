# 09 · 代码质量手册

> 平台：Linux（x86-64 / aarch64）。验证状态：未验证。最后同步：2026-12-15。
> 说明：规范文档；`keel/core/`、`tests/unit/` 等目录尚未建立，见 §6 / §8 的状态注记。

> 目标不是"写得漂亮"，而是**让下一个人能安全地改**。
> 三条判据：**可读**（30 分钟能追踪一条消息的完整路径）、**可改**（改一处不需要理解全部）、**可证**（关键路径有测试与不变量）。

---

## 1. 十条铁律

| # | 铁律 | 违反的代价 |
|---|---|---|
| 1 | **一个文件一个概念** | 文件变成杂物间后，没人敢删任何东西 |
| 2 | **公开头文件自包含**，不 `#include "detail/..."` | 实现细节泄漏成事实上的 ABI |
| 3 | **函数 ≤ 40 行，嵌套 ≤ 3 层，参数 ≤ 4 个** | 超过就必须拆，或用参数结构体 |
| 4 | **不写"聪明"代码**：位技巧、深层模板、宏魔法一律拒绝 | 编译期省 3 行，维护期赔 3 天 |
| 5 | **错误用返回值，不用异常**（核心层） | 异常路径的 WCET 不可分析 |
| 6 | **热路径零分配、零锁、零系统调用** | 这三样是尾延迟的唯一来源 |
| 7 | **所有跨线程共享结构显式标注内存序** | 无标注的原子操作等于碰运气 |
| 8 | **注释解释"为什么"，代码表达"是什么"** | 注释复述代码是最快的腐烂方式 |
| 9 | **每个公开 API 的文档里有一个可编译的例子** | 例子编译不过 = 文档已过期 |
| 10 | **每个 bug 修复必须附带一个失败的测试** | 否则同一个 bug 会回来 |

---

## 2. 命名与文件组织

### 2.1 命名

| 对象 | 规则 | 例 |
|---|---|---|
| 类型 / 概念 | `PascalCase` | `Component`, `SpscRing`, `LatencyBudget` |
| 函数 / 变量 | `snake_case` | `try_push()`, `point_count` |
| 成员变量 | `snake_case_`（尾下划线） | `head_`, `pool_` |
| 常量 / 编译期 | `kPascalCase` | `kMaxSubscribers`, `kMask` |
| 宏 | `KEEL_UPPER_SNAKE` | `KEEL_REGISTER_COMPONENT` |
| 命名空间 | 全小写，单层 | `keel::comm` |
| 文件名 | `snake_case.h/.cc` | `spsc_ring.h`, `chunk_pool.cc` |

### 2.2 目录

```
include/keel/          公开头文件（ABI 面）
  core/                组件、图、上下文
  comm/                通道、QoS、服务
  runtime/             执行器、调度
  idl/                 生成类型的入口
  detail/              实现细节 —— 公开头文件禁止引用
src/
  core/ comm/ runtime/ pal/ transport/
tools/                 工具链（独立构建，不链接运行时）
tests/
  unit/ integration/ determinism/ bench/
  fixtures/            共享测试数据
```

**规则**：`src/x/foo.cc` 只实现 `include/keel/x/foo.h` 声明的东西。命名对应关系必须一一对应，否则半年后没人能定位实现。

---

## 3. API 设计规则

### 3.1 显式优于隐式

| 规则 | 反例 | 正例 |
|---|---|---|
| 单参数构造一律 `explicit` | `Duration d = 5;` | `Duration d{5};` |
| 所有权用类型表达 | `T* take()` | `Unique<T> take()` / `Loan<T>` |
| 只读参数用视图 | `void f(std::vector<Point>)` | `void f(Span<const Point>)`（C++17 无 `std::span`） |
| 可选返回用 `optional` | `bool get(T& out)` | `std::optional<T> get()` |
| 错误用 `Result` | `int f()` + errno | `Result<T> f()` |

### 3.2 一个反面教材

```cpp
// ❌ 坏：4 个出参、布尔标志、超时单位不明、失败原因丢失
bool get_topic(const char* name, void** data, int* len, int timeout, bool copy);
```

问题不在风格，在**信息丢失**：调用方无法区分"不存在""超时""长度不够"；`timeout` 是毫秒还是微秒；`copy` 为真时谁释放内存。

```cpp
// ✅ 好：每个失败都有自己的类型，所有权在类型里
class Subscriber {
 public:
  /// 取最近一帧。无新数据返回 nullopt（不是错误）。
  /// 返回的 Sample 持有引用计数，析构时自动归还 chunk。
  std::optional<Sample<const PointCloud>> Latest() const;

  /// 阻塞等待新数据。超时返回 DeadlineExceeded。
  Result<Sample<const PointCloud>> Wait(Duration timeout) const;
};
```

### 3.3 参数超过 4 个就用结构体

```cpp
// ❌
void Configure(int queue_depth, bool reliable, Duration deadline,
               Duration lifespan, int priority, size_t stack_size);

// ✅ 具名、可默认、可扩展
struct ChannelOptions {
  int      queue_depth = 1;
  bool     reliable    = false;
  Duration deadline{};
  Duration lifespan{};
};
void Configure(const ChannelOptions& opts);
```

---

## 4. 错误处理

### 4.1 `Result<T>`，不用异常

```cpp
template <class T>
class [[nodiscard]] Result {
 public:
  static Result Ok(T value);
  static Result Err(Status status);

  bool ok() const noexcept;
  explicit operator bool() const noexcept { return ok(); }

  /// 前置条件：ok()。违反时为未定义行为，因此调用点必须先判断。
  T& value() &;
  Status status() const noexcept;
};
```

`[[nodiscard]]` 是关键：**忽略错误必须显式写 `(void)`**，评审时一眼能看见。

### 4.2 传播错误不要用宏

```cpp
// ❌ 宏隐藏控制流，调试器跳不过去
KEEL_TRY(auto v, LoadConfig(path));

// ✅ 显式，虽然多两行
auto cfg = LoadConfig(path);
if (!cfg) return Err(cfg.status());
```

### 4.3 区分「错误」与「正常但无结果」

| 情形 | 返回 |
|---|---|
| 本轮没有新数据 | `nullopt` / `Status::Skip` —— **不是错误** |
| 调用方参数非法 | `Status::InvalidArgument` |
| 资源暂时不可用 | `Status::ResourceExhausted` |
| 对端消失 | `Status::Unavailable` |

这条区分直接影响指标：把 `Skip` 算进错误率，监控就永远报警。

---

## 5. 并发代码：最难读的部分，必须最规整

### 5.1 内存序必须显式且配注释

```cpp
/// 单生产者单消费者无锁环。
///
/// 约定（违反即数据竞争）：
///   - TryPush 只由生产者线程调用
///   - TryPop  只由消费者线程调用
///   - head_ 与 tail_ 位于不同缓存行，避免伪共享
///
/// 内存序：
///   relaxed  读自己的下标 —— 只有本线程会改它
///   acquire  读对方的下标 —— 必须先看到对方写入的数据
///   release  写自己的下标 —— 保证数据先于下标可见
template <class T, size_t Capacity>
class SpscRing {
  static_assert(IsPowerOfTwo(Capacity), "Capacity 必须是 2 的幂");

 public:
  /// 仅生产者调用。环满返回 false。
  bool TryPush(const T& value) {
    const size_t head = head_.load(std::memory_order_relaxed);
    if (head - tail_.load(std::memory_order_acquire) == Capacity) {
      return false;
    }
    buf_[head & kMask] = value;
    head_.store(head + 1, std::memory_order_release);
    return true;
  }

  /// 仅消费者调用。环空返回 false。
  bool TryPop(T& out) {
    const size_t tail = tail_.load(std::memory_order_relaxed);
    if (tail == head_.load(std::memory_order_acquire)) {
      return false;
    }
    out = buf_[tail & kMask];
    tail_.store(tail + 1, std::memory_order_release);
    return true;
  }

 private:
  static constexpr size_t kMask = Capacity - 1;

  alignas(64) std::atomic<size_t> head_{0};   // 生产者写
  alignas(64) std::atomic<size_t> tail_{0};   // 消费者写
  alignas(64) std::array<T, Capacity> buf_{};
};
```

### 5.2 并发代码的四条约定

1. **谁写哪个字段，写在注释里** —— 不是写在 wiki 里
2. **每个原子操作标注内存序** —— 默认 `seq_cst` 是性能税，`relaxed` 滥用是 bug
3. **`alignas(64)` 显式标注** —— 不要指望读者知道缓存行是 64 字节
4. **无锁结构必须有模型检验**（见 [10 §5](10-verification.md)），不能只靠代码评审

---

## 6. 语言约束：C++17

### 6.1 缺什么，用什么替代

C++17 没有 concepts、`std::span`、指定初始化器、`std::bit_cast`、`std::atomic_ref`。替代方案必须统一，不能各写各的：

| C++20 特性 | C++17 替代 | 位置 |
|---|---|---|
| `std::span` | `keel::Span<T>`（双指针 + 长度，40 行） | `include/keel/core/span.h` |
| `concept` | `static_assert` + 可读的消息，或 `if constexpr` 分支 | 就地 |
| 指定初始化器 `{.a=1}` | `T v{}; v.a = 1;` | 就地 |
| `std::has_single_bit` | `IsPowerOfTwo(n)`（`(n & (n-1)) == 0 && n != 0`） | `keel/core/bits.h` |
| `std::bit_cast` | `BitCast<To>(from)`（`memcpy` 包装，编译器会优化成单条指令） | `keel/core/bits.h` |
| `std::atomic_ref` | 不用；需要时改为 `std::atomic<T>` 成员 | — |
| `std::latch/barrier` | 不用；用条件变量或自旋（仅测试代码） | — |

**规则**：新增替代工具必须先进 `keel/core/` 并且**只有一份**。禁止在业务代码里重复实现 `Span`、`IsPowerOfTwo`。

> 2026-12-15 状态：`include/keel/core/` **尚未建立**，上表是目标约定而不是现状；目前 `PowerOfTwo` 在 `channel.h::detail`，`Span`/`BitCast` 没有统一落点。`tests/unit/`、`tests/integration/`、`tests/doctest_api.cc` 同样不存在，§8 的分层是目标而不是当前目录结构。

### 6.2 模板规则

| 允许 | 不允许 |
|---|---|
| `static_assert` 做类型约束，消息写成人话 | SFINAE 堆叠（`enable_if` 两层以上） |
| `if constexpr` 做编译期分支 | 用模板做运行时多态（那是虚函数的事） |
| `constexpr` 函数做编译期计算 | 模板元编程做数值计算（不可调试） |
| 单一策略参数（`Allocator`、`Clock`） | 策略爆炸（4 个正交策略 = 16 个实例） |

```cpp
// ✅ C++17 的类型约束：报错信息直接可读
template <class T>
class SpscRing {
  static_assert(std::is_trivially_copyable_v<T>,
                "SpscRing 要求 T 可平凡复制：跨进程共享内存不能有虚表或自定义拷贝");
  static_assert(IsPowerOfTwo(Capacity), "Capacity 必须是 2 的幂");
};
```

**编译期预算**：每个公开头文件的解析时间 ≤ 30 ms。CI 用 `-ftime-trace` 监控，超预算就拆头文件或改用前置声明。

**为什么**：模板报错的长度与嵌套深度是平方关系。一个 3 层 SFINAE 的错误信息可以长到没人读——这直接违反"可读"。

### 6.3 Rust 约定

Rust 用于工具链与 QM 组件（见 [01 §2.4](01-architecture.md)），约定同样强制：

| 项 | 规则 |
|---|---|
| 格式 / 静态检查 | `rustfmt` + `clippy -D warnings`，CI 零告警 |
| `unsafe` | **只允许出现在 `keel-ffi` crate**；每个 `unsafe` 块必须有 `// SAFETY:` 注释说明前提 |
| `unwrap()` / `expect()` | 生产代码**禁止**（测试代码允许）；错误一律 `?` 向上传播 |
| `panic` | 不得跨越 FFI 边界。`release`/`safety` 剖面用 `panic = "abort"` |
| 分配 | 组件 crate 用 `#![no_std]` + 固定缓冲；`Box`/`Vec`/`String` 只在工具链中允许 |
| 异步 | 运行期路径**禁用 async**（会引入不可分析的调度）；工具链可用 `tokio` |
| 类型来源 | 跨语言类型只能来自 IDL 生成代码，禁止手写 `#[repr(C)]` 结构体 |
| 错误类型 | 组件层用 `Status`（无分配）；工具链层可用 `thiserror` |
| 切片优先 | 参数用 `&[T]` / `&str`，不用 `Vec<T>` / `String` |

**为什么 `unsafe` 集中在一个 crate**：审计面积从"整个仓库"缩小到"一个文件集"。这是 Rust 在安全论证中唯一的可审计抓手——`unsafe` 散落各处，等于回到了 C++ 的论证成本。

---

## 7. 注释与文档

### 7.1 注释写"为什么"

```cpp
// ❌ 复述代码
// 把 head 加一
head_.store(head + 1, std::memory_order_release);

// ✅ 解释约束
// release 而非 relaxed：消费者必须先看到 buf_ 的写入，
// 才能看到新的 head。反过来会导致读到未初始化的槽位。
head_.store(head + 1, std::memory_order_release);
```

### 7.2 公开 API 的文档模板

```cpp
/// 在共享内存池中预留一块可容纳 `capacity` 字节的 chunk。
///
/// 返回的 Loan 在 Commit() 或析构前有效。未 Commit 直接析构等价于放弃，
/// chunk 会立即归还 —— 因此异常路径不需要额外清理。
///
/// 复杂度：O(1)。无锁。无系统调用。
///
/// 示例：
/// @code
///   auto loan = publisher.LoanSlot(capacity);
///   if (!loan) return dp::LoanStatus::kFull;   // 环满：下一拍重试
///   std::memcpy(loan->data, src, len);
///   if (!publisher.Commit(*loan)) return dp::LoanStatus::kStale;
/// @endcode
std::optional<Loan> LoanSlot(size_t capacity);
```

**约定（尚未落地）**：本意是由 `tests/doctest_api.cc` 抽取 `@code` 块并编译，例子编译不过 CI 就红；**当前仓库没有这个测试**，所以上面的示例仍是手工维护的，改动 `Publisher::LoanSlot` 的签名时必须同步改这里（见 [25 §6.3](25-api-drift.md) 的防漂移措施）。

---

## 8. 测试的最小要求

| 类型 | 要求 | 位置 |
|---|---|---|
| 单元 | 每个公开函数至少 1 个正常 + 1 个边界 | `tests/unit/` |
| 属性测试 | 容器/编解码器必须有不变量测试（如"push 后再 pop 得到相同值"） | `tests/unit/` |
| 并发 | 无锁结构必须有压力测试 + 模型检验 | `tests/unit/concurrency/` |
| 集成 | 每条标准链一条端到端测试 | `tests/integration/` |
| 确定性 | 回放两次，输出逐比特相同 | `tests/determinism/` |
| 基准 | 性能回归基线 | `tests/bench/` |

**覆盖率不是目标**：分支覆盖率 ≥ 80% 是底线，但**关键路径要求 100% 分支覆盖 + 故障注入覆盖**。用覆盖率凑数是最常见的自欺。

---

## 9. 工具链（不可协商）

| 工具 | 用途 | 门禁 |
|---|---|---|
| `clang-format` | 格式统一 | CI 检查 diff |
| `clang-tidy` | bugprone / performance / modernize | 零告警 |
| `include-what-you-use` | 头文件卫生 | 零多余 include |
| `-Wall -Wextra -Werror` | 基础 | 必须 |
| `-Wconversion -Wshadow -Wsign-conversion` | 隐式转换 | 必须（核心层） |
| ASan / TSan / UBSan / MSan | 内存与数据竞争 | CI 全绿 |
| `-ftime-trace` | 编译期预算 | 单头 ≤ 30 ms |
| `cppcheck` 或 `clang --analyze` | 静态分析 | 零高危 |
| `rustfmt` + `clippy -D warnings` | Rust 格式与静态检查 | 零告警 |
| `cargo-fuzz` | Rust 侧模糊测试 | 见 [10 §7](10-verification.md) |
| `miri` | Rust `unsafe` 的未定义行为检测 | 对 `keel-ffi` 全跑 |

---

## 10. Review 清单

评审时按此顺序看，**不通过就退回**：

- [ ] 新增的公开 API 有 `@code` 例子，且能编译
- [ ] 热路径上没有分配、锁、系统调用（`git diff` 里搜 `new`、`malloc`、`mutex`、`write(`）
- [ ] 所有原子操作有内存序标注与注释
- [ ] 所有跨线程共享结构有 `alignas(64)`
- [ ] 错误路径有测试（不只是 happy path）
- [ ] 函数 ≤ 40 行、嵌套 ≤ 3 层、参数 ≤ 4 个
- [ ] 没有新增模板特化 / SFINAE
- [ ] 注释解释的是"为什么"，不是"是什么"
- [ ] 若是 bug 修复，附带一个在修复前会失败的测试
- [ ] 若改变行为，更新对应 ADR（`docs/adr/`）
- [ ] Rust 改动：`unsafe` 块有 `// SAFETY:`，且未新增 `unsafe` 到 `keel-ffi` 之外
- [ ] Rust 改动：无 `unwrap()` / `expect()` / `panic!` 进入生产路径
- [ ] 未引入 C++20 特性（`span`、`concept`、指定初始化器）——CI 用 `-std=c++17` 强制

---

## 11. 反面教材：一段"聪明"的代码

```cpp
// ❌ 作者觉得很酷，读者需要 5 分钟
#define K_POP(q) ((q)->h - (q)->t ? (q)->b[(q)->t++ & (q)->m] : 0)
```

它隐藏了：返回 0 既可能是空也可能是合法值；`t` 的推进在宏里发生（副作用）；`&` 优先级依赖调用者加括号。

```cpp
// ✅ 同样的功能，三次函数调用，零歧义
if (auto sample = ring.TryPop(); sample) {
  consume(*sample);
}
```

多一行代码，省一次线上事故。**"优雅"的反面从来不是"啰嗦"，而是"需要解释才能懂"。**

---

## 12. 上手路径（30 分钟读懂代码库）

新人入职第一天应能按这个顺序读完：

1. `include/keel/executor.h` —— 组件与执行器是什么（149 行）
2. `include/keel/channel.h` —— 数据怎么流（491 行）
3. `include/keel/dp/ring.h` + `ring_impl.h` —— 环形缓冲的内存布局与并发协议（280 + 392 行）
4. `src/pal/shm_posix.cc` —— 数据怎么跨进程（158 行）
5. `examples/pipeline.cc` —— 一条完整的三级链路（325 行）

若读不完，说明代码组织有问题，**这是架构缺陷，不是新人的问题**。
*** End Patch
