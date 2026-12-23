# 02 · 核心 API

> 平台：Linux（x86-64 / aarch64）。验证状态：已验证。最后同步：2026-12-23。

> **本文档与代码的同步状态：2026-12-15，以 `include/keel/` 为准。**
>
> 本文件最初是 2026-11 的设计草案（可评审的接口契约，不是实现）。2026-12-15 按实际代码逐节改写：
>
> - 接口签名**逐字**摘自头文件，每个接口标注所在文件；类内直接定义的短函数只抄到参数表为止（原文件其后是 `{ ... }`），签名部分未改动。
> - 设计稿有、代码里没有的接口，全部移入 [§14 尚未实现](#14-尚未实现代码里没有的接口)，逐条标注。
> - 设计稿完全没提、实现里已存在的重要接口，收进 [§15 实现新增](#15-实现新增草案未提的接口)。
> - 每一条的对照依据、三类统计与设计稿内部矛盾见 [25 API 漂移报告](25-api-drift.md)。
>
> **快照边界**：逐条对照的基准是 2026-12-15 15:50 的 `include/keel/`（21 个头文件）。此后新增的头文件与工具登记在 [§19](#19-快照后新增的模块)，**不入** 42 条设计账本。公开头个数以 `bash scripts/check_headers.sh` 末行为准，不要把历史快照里的 33 / 44 当成当前值。v0.1.0 的发现表、C ABI 与 AEAD 以本节后续修订和 [91](91-release-v0.1.0.md) 为准。

| 项 | 数量 |
|---|---|
| 设计稿中的可验收契约 | 42 |
| 已实现且一致 | 8 |
| 已实现但签名或语义不同（含 2 项部分实现） | 16 |
| 未实现 | 18（2026-12-17 重算后完全没有接口的剩 3 条，见 [§14](#14-尚未实现代码里没有的接口)） |
| 实现新增（草案未提） | 23 |
| 设计稿内部自相矛盾 | 10 |

阅读标记：`✅` 已实现且一致；`⚠` 已实现但有差异；`❌` 未实现。

### 0.1 文件索引

| 模块 | 头文件 | 本文位置 |
|---|---|---|
| 通道（发布/订阅/借用） | [channel.h](../include/keel/channel.h) | §3 |
| 发布侧零拷贝 `Loan` | [channel.h](../include/keel/channel.h) | §3.7 |
| 数据面环形缓冲 | [dp/ring.h](../include/keel/dp/ring.h) | §3.4 |
| 组件与单线程执行器 | [executor.h](../include/keel/executor.h) | §4.1、§4.2 |
| 组件依赖图与相位调度 | [graph.h](../include/keel/graph.h) | §19（专文 [28](28-graph.md)） |
| 多线程固定节拍调度器 | [scheduler.h](../include/keel/scheduler.h) | §4.3 |
| LET 执行器 | [let.h](../include/keel/let.h) | §4.5 |
| 运行期上下文（部署图→通道） | [context.h](../include/keel/context.h) | §19（专文 [27](27-context.md)） |
| 部署配置文本解析 | [config.h](../include/keel/config.h) | §5.1、§5.2 |
| 部署规格与加载期校验 | [deployment.h](../include/keel/deployment.h) | §5.3、§5.4 |
| IDL 类型布局 | [idl.h](../include/keel/idl.h) | §6 |
| CDR 编解码 | [cdr.h](../include/keel/cdr.h) | §19（专文 [32](32-cdr.md)） |
| 参数系统 | [param.h](../include/keel/param.h) | §7 |
| 健康监控/看门狗 | [health.h](../include/keel/health.h) | §8.1 |
| 降级链执行器 | [supervisor.h](../include/keel/supervisor.h) | §19（专文 [29](29-supervisor.md)） |
| 指标 | [metrics.h](../include/keel/metrics.h) | §8.2 |
| 录制与回放 | [recorder.h](../include/keel/recorder.h) | §9 |
| 端到端校验 | [e2e.h](../include/keel/e2e.h) | §10 |
| 同步服务（通道化 RPC） | [service.h](../include/keel/service.h) | §19 |
| 对端网关 | [gateway.h](../include/keel/gateway.h) | §11.1 |
| 跨进程服务发现 | [discovery.h](../include/keel/discovery.h) | §11.2 |
| 稳定 C ABI（数据面） | [capi.h](../include/keel/capi.h) | §12 |
| 稳定 C ABI（运行时） | [capi_runtime.h](../include/keel/capi_runtime.h) | §12 |
| 共享内存段 / 唤醒原语 | [pal/shm.h](../include/keel/pal/shm.h)、[pal/notify.h](../include/keel/pal/notify.h) | §3.8 |
| 时钟与时钟健康度 | [pal/clock.h](../include/keel/pal/clock.h) | §3.9 |

### 0.2 一句话现状

设计稿描述的是**声明式组件图 + 类型化端口 + 统一 `Status`** 的应用面；实现提供的是**定长字节通道 + 手工装配 + 分模块枚举**的库面。两者不是"同一个 API 的不同版本"，而是**两个不同抽象层次**。2026-12-15 傍晚的变化是：`Loan` 已实现（形态与 `ctx.Loan` 不同，§3.7），`Context` 已有一个**只负责部署绑定**的部分实现（[27](27-context.md)），`Supervisor` 与 CDR 也有了落点；类型化端口有了**库内形态**（`ports::InputPort<T>`/`OutputPort<T>`/`ComponentPorts`，见 [27](27-context.md) §4.5，不是设计稿的 `Configure(Config&)` 形态）；但 `Status`/`Config`/消息头仍不存在，`Qos` 只有数据模型、没有接进通道。按设计稿原样写的应用代码仍然无法编译。

### 0.3 差异索引

16 条"有差异"的接口按正文位置索引（逐条设计/实现/处置见 [25 §2.2](25-api-drift.md)）：

| 编号 | 接口 | 本文位置 |
|---|---|---|
| M-01 | 组件生命周期与触发（`Configure`/`Process` → `Step`） | §4.1 |
| M-02 | 组件端口绑定（`Input<T>`/`Output<T>` → `ChannelOptions`） | §2.1、§3.2、§3.3 |
| M-03 | 消息边界（消息头 + 变长段 → 定长槽） | §3.5 |
| M-04 | 发布侧零拷贝（`ctx.Loan` → `Publisher::LoanSlot/Commit`，形态不同） | §3.7 |
| M-05 | 错误类型（统一 `Status` → 三套枚举） | §13 |
| M-06 | 参数 API（`cfg.Param` → `ParamSet`） | §7.1 |
| M-07 | 健康 API（`ReportHealth` → `Watchdog`） | §8.1 |
| M-08 | 指标 API（`ctx.Counter().Inc()` → `Registry`） | §8.2 |
| M-09 | 录制 API（`Open` + Zstd/rotate → `Create` + 自有格式） | §9.1 |
| M-10 | IDL 写法（`.kidl` → 手写 `KEEL_FIELD`） | §6.1 |
| M-11 | 部署描述（YAML → 行式文本 + `GraphSpec`） | §5.3 |
| M-12 | 执行器形态（dedicated/pool → `Executor`/`Scheduler`） | §4.3 |
| M-13 | C ABI 面（`ctx`/`loan` → 通道/调度/看门狗/指标） | §12 |
| M-14 | 回放语义（SimClock → `Player` 顺序读） | §9.2 |
| U-05 | 运行期上下文（`ctx.*` → `Context::Build` + `ComponentContext`，**部分实现**；编号沿用原未实现清单） | §14.1、§19 |
| U-15 | 降级链（YAML `degradations` → `Supervisor` + C++ 规则；编号沿用原未实现清单） | §14.1、§19 |

8 条"一致"项（C-01..C-08）在正文对应位置带 ✅，明细见 [25 §2.1](25-api-drift.md)；18 条未实现见 [§14](#14-尚未实现代码里没有的接口)；23 条实现新增见 [§15](#15-实现新增草案未提的接口)。

---

## 1. 设计取向：哪些守住了

设计理由仍然值得保留，因此逐条对照而不是删掉。

| 取向 | 设计稿的选择与理由 | 代码现状 | 判定 |
|---|---|---|---|
| 错误处理 | `Status`/`Result<T>` 返回值，默认不抛异常 —— safety profile 需 `-fno-exceptions`，异常跨组件边界破坏确定性 | 不抛异常做到了；`Status`/`Result<T>` 不存在，改用 `bool`/枚举/`std::optional`/`error()` 字符串 | ⚠ |
| 生命周期 | 显式 `Configure → Activate → Process → Finalize` —— 资源分配前置，运行期无隐式分配 | 只有 `Step()` 一个入口，资源在组件构造函数/`Open()` 里手工申请，没有加载期钩子 | ⚠ |
| 数据访问 | 指针 / `span`，零拷贝 —— 避免 API 层引入拷贝 | 读侧有 `Borrow()`（指针 + 长度）；发布侧有 `LoanSlot()`（可写指针 + `Commit`），同时保留拷贝式 `Publish` | ⚠ |
| 配置 | 类型化且带校验（`Range`、`Enum`）—— 参数错误在加载期暴露 | 加载期校验很强（稳定错误码见 §5.4），但对象是**文本部署图**，不是类型化参数；无 `Range`/`Enum` 绑定 | ⚠ |
| 异步 | 只有 `Loan`（发布侧写时预留）是"异步"，其余同步 —— 回调/未来式让确定性分析变复杂 | `Loan` 已实现（`Publisher::LoanSlot/Commit`），但不在 `ctx` 上；`Watchdog::SetCallback` 是回调（只在状态变化时触发）；`Scheduler` 是同步固定节拍 | ⚠ |
| ABI | 公开面全部 C++17，另提供完整 C ABI —— 跨编译器/跨语言稳定 | C++17、仅标准库、INTERFACE 库 ✅；C ABI 存在但覆盖面是通道/调度/看门狗/指标，不是设计里的 `ctx`/`loan` | ⚠ |

仍然成立、且被代码强化的两条理由：

1. **不抛异常是对的**。`config.h` 对任意输入（空文件、乱码、超长行、嵌 NUL）返回 `ok=false` 加行列号；`recorder.h` 用 `nothrow new` 把分配失败转成返回值。这条取向在实现里没有一处被破坏。
2. **"无数据不是错误"是对的**。`dp::ReadStatus::kEmpty` 是独立状态而非错误，调用方必须显式处理——这比返回 `nullptr` 更难写错。

失守最彻底的是**"生命周期前置"**：没有 `Configure`/`Finalize`，就没有"加载期全部分配完、运行期不再分配"的强制点。`deploy::Validate` 能校验声明的内存池够不够，但校验的是文本图，不是真实装配。

---

## 2. 最小可运行示例（可编译）

### 2.1 一个组件加一条通道

这是按 `executor.h` + `channel.h` 真实签名写的最小骨架（对应 `examples/pipeline.cc`，那边是完整版）。

```cpp
#include "keel/channel.h"
#include "keel/executor.h"

#include <chrono>
#include <cstdint>
#include <memory>

namespace {

struct Frame {
    uint64_t seq = 0;
    double value = 0.0;
};

keel::ChannelOptions Options(const char* name, size_t depth) {
    keel::ChannelOptions options;
    options.name = name;                     // 通道名 = 共享内存段名
    options.payload_bytes = sizeof(Frame);   // 单条定长槽
    options.depth = depth;                   // 必须是 2 的幂
    options.max_subscribers = 1;
    options.delivery = keel::Delivery::kQueue;
    return options;
}

class Producer final : public keel::Component {
public:
    bool Open(const keel::ChannelOptions& options) {
        auto publisher = keel::Publisher::Create(options);
        if (!publisher.has_value()) {
            return false;
        }
        publisher_ = std::move(*publisher);
        return true;
    }

    bool Step() override {
        Frame frame;
        frame.seq = next_seq_;
        frame.value = static_cast<double>(next_seq_);
        // 返回值只区分"成功/任何失败"。要区分环满与载荷超限，用 PublishEx()（§3.2）。
        if (!publisher_.Publish(&frame, sizeof(frame))) {
            return true;  // 环满：本拍不发，序号不推进，下一拍重试
        }
        ++next_seq_;
        return true;
    }

private:
    keel::Publisher publisher_;
    uint64_t next_seq_ = 0;
};

class Consumer final : public keel::Component {
public:
    bool Open(const keel::ChannelOptions& options) {
        auto subscriber = keel::Subscriber::Open(options);
        if (!subscriber.has_value()) {
            return false;
        }
        subscriber_ = std::move(*subscriber);
        return true;
    }

    bool Step() override {
        Frame frame{};
        const keel::dp::ReadStatus status = subscriber_.Read(&frame, sizeof(frame));
        if (status == keel::dp::ReadStatus::kEmpty) {
            return true;  // 本轮无新数据：正常路径，不是错误
        }
        if (status != keel::dp::ReadStatus::kOk) {
            ++read_errors_;
            return true;
        }
        last_ = frame;
        ++received_;
        return true;
    }

private:
    keel::Subscriber subscriber_;
    Frame last_{};
    uint64_t received_ = 0;
    uint64_t read_errors_ = 0;
};

}  // namespace

int main() {
    const keel::ChannelOptions options = Options("keel.doc.example", 8);

    // 顺序很重要：发布者先建段，订阅者才能按名字挂上去。
    auto producer = std::make_unique<Producer>();
    auto consumer = std::make_unique<Consumer>();
    if (!producer->Open(options) || !consumer->Open(options)) {
        return 1;
    }

    keel::Executor executor;
    executor.Add(std::move(producer), "producer");
    executor.Add(std::move(consumer), "consumer");
    if (!executor.Run(1000.0, std::chrono::milliseconds(200))) {
        return 1;
    }
    executor.PrintStats();  // 每组件 steps / overruns / mean_us / max_us
    return 0;
}
```

要点（与设计稿的差别都在这里）：

- 组件只实现 `Step()`，返回 `false` 表示"请求停掉整个执行器"，**不是**"本轮跳过"。没有 `Status::Skip()`。
- 通道参数是**数据**（`ChannelOptions`），不是模板参数。类型信息在 `payload_bytes` 里已经丢掉了。
- `Publisher::Create` / `Subscriber::Open` 都可能失败（布局错配、段不存在、参数非法），必须检查——这是设计稿"加载期校验"在库层的实际形态。
- 发布有两条路：`Publish` 拷贝，`LoanSlot` 预留后直接写（§3.7）。小帧用前者，大帧用后者；读侧另有 `Borrow()`（§3.6）。

### 2.2 装配与加载期校验

加载期校验的对象是文本部署图，不是 C++ 装配代码。两步都是显式调用：

```cpp
#include "keel/config.h"
#include "keel/deployment.h"

keel::config::ParseResult parsed = keel::config::ParseFile("deploy.txt");
if (!parsed.ok) {
    for (const keel::config::ParseError& error : parsed.errors) {
        // line / column 从 1 起算，column 按字节计
        std::fprintf(stderr, "%d:%d %s\n", error.line, error.column, error.message.c_str());
    }
    return 4;
}

const std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(parsed.graph);
if (!diagnostics.empty()) {
    std::printf("%s", keel::deploy::Format(diagnostics).c_str());
}
if (keel::deploy::HasError(diagnostics)) {
    return 4;  // error 级诊断 = 拒绝启动；warning 只提示
}
```

**这里有一个必须知道的空档**：直接用 `Publisher::Create` / `Subscriber::Open` 时，`GraphSpec`（文本）与真实 `ChannelOptions`（代码）之间没有机器可校验的关联——`examples/robot_app.cc` 就把同一组通道参数写了两遍（`ChannelDef` 与 `ChannelSpec`），`Validate` 只校验文本图自洽。`context.h` 的 `Context::Build` 是补这个空档的路径（`ChannelOptionsFrom` 是唯一推导点，[27](27-context.md)），但它要求应用改用 `ComponentContext` 取通道；不用 Context 的代码仍有这个空档。

### 2.3 原设计稿示例的意图（代码不可编译，仅存意图）

原稿 §2.1 的写法是：

- 声明式端口：`cfg.Input<PointCloud>("lidar.front").Qos(...).Required()`，端口类型进类型系统；
- 零拷贝发布：`auto loan = ctx.Loan(out_, cap)`，写 chunk 即发布；
- 时间戳显式继承：`keel::Header::Inherit(*pc)`；
- 协作式中断：`ctx.ShouldAbort()`。

这四条的**设计理由**（写起来顺手、类型错误编译期暴露、时间语义不丢、降级可控）都成立。实现只兑现了其中一半：`Loan` 已有发布侧形态（§3.7），`Context` 有部署绑定器的部分实现（[27](27-context.md)），类型化端口有库内形态（`ports::InputPort<T>`/`OutputPort<T>`，[27](27-context.md) §4.5）；`Config`/`Header` 仍不存在，`ctx.ShouldAbort()` 已实现（`BindStopFlag` 约定）。签名与去向见 [§14](#14-尚未实现代码里没有的接口)，不要照原稿写代码。

---

## 3. 通道与数据面

### 3.1 投递语义与通道参数 ⚠

`include/keel/channel.h`：

```cpp
/// 投递语义。
enum class Delivery {
    kLatest,  // 只保留最新；慢读者会跳过中间帧（可丢）
    kQueue,   // 不覆盖未消费的槽；写者在环满处等待（可靠、可原地借用）
};

struct ChannelOptions {
    std::string name;            // 唯一名，用作共享内存段名
    size_t payload_bytes = 64;   // 单条最大尺寸
    size_t depth = 8;            // 槽位数，必须是 2 的幂
    size_t max_subscribers = 4;  // 读者槽位上限
    Delivery delivery = Delivery::kLatest;
    uint64_t lease_timeout_ns = 200ull * 1000 * 1000;  // 读者失联判定
    // 其后还有 auth / integrity / header / notify / encrypt 等字段，完整签名以
    // include/keel/channel.h 与 docs/23-api-reference.md 为准。encrypt 是
    // ChaCha20-Poly1305，与 Loan、帧认证互斥。
};
```

约束（实现校验，不满足即 `nullopt`）：

- `name` 非空；`depth` 必须是 2 的幂；`payload_bytes != 0`；`max_subscribers != 0`。
- 订阅者还会把**段头记录的实际布局**与本地 `ChannelOptions` 逐项比对（`slot_count`/`slot_size`/`max_readers`），不匹配直接拒绝——静默接受错配布局会读到垃圾。

设计稿对应物：`Qos::Sensor()`/`Derived()`/`Control()`/`TransientLocal()` ❌（见 U-03）。实际等价物是三元组：`delivery` + `depth` + `lease_timeout_ns`。`transient_local`（晚启动节点拿历史）没有实现。

### 3.2 发布端 ⚠

```cpp
/// 发布端。单线程使用（数据面是单写者）。
class Publisher {
public:
    Publisher() = default;

    static std::optional<Publisher> Create(const ChannelOptions& opts);

    /// 发布一条。返回 false 表示环满（仅 `kQueue`）或载荷超限——
    /// 两者对生产者意味着不同的处置（重试 vs 改代码），需要区分时用 `PublishEx`。
    bool Publish(const void* data, size_t len);

    dp::PublishStatus PublishEx(const void* data, size_t len);

    uint64_t published() const;
    size_t subscribers() const;
    const std::string& name() const;
    size_t payload_bytes() const;
    Delivery delivery() const;
    bool valid() const;

    dp::Ring* ring();
};
```

- `PublishEx` 返回 `dp::PublishStatus{kOk, kPayloadTooLarge, kFull, kNotInitialized}`：环满该退让重试，载荷超限是布局 bug，必须分开看。
- `published()` 返回 `latest_seq()`，`subscribers()` 返回 `attached_readers()`——排障入口。
- 单写者：同一 `Publisher` 不要跨线程调用。
- 发布侧零拷贝的 `LoanSlot`/`Commit`/`Discard` 与内嵌 `Loan` 单列在 §3.7；它们不改变"单写者"约束。

设计稿对应物：`cfg.Output<T>` ❌（U-07）；`loan.Commit()` ⚠ 已由 `Publisher::Commit` 兑现（M-04，§3.7）。`Publish` 的名字和"发布一条"语义一致，但**不预留、不返回 loan**；要预留请用 `LoanSlot`。

### 3.3 订阅端 ⚠

```cpp
/// 订阅端。每个订阅者独占一个线程。
class Subscriber {
public:
    Subscriber() = default;
    ~Subscriber();                 // 归还读者槽位

    Subscriber(Subscriber&& other) noexcept;
    Subscriber& operator=(Subscriber&& other) noexcept;
    Subscriber(const Subscriber&) = delete;
    Subscriber& operator=(const Subscriber&) = delete;

    /// 显式归还槽位（析构时自动调用）。调用后本对象不再可用。
    void Close();

    static std::optional<Subscriber> Open(const ChannelOptions& opts);

    dp::ReadStatus Read(void* out, size_t out_len, uint64_t* out_seq = nullptr);
    dp::ReadStatus ReadNext(void* out, size_t out_len, uint64_t* out_seq = nullptr);
    dp::ReadStatus ReadLatest(void* out, size_t out_len, uint64_t* out_seq = nullptr);

    dp::ReadStatus Borrow(const void** out, size_t* out_len, uint64_t* out_seq = nullptr);
    void Release();

    size_t payload_bytes() const;
    const std::string& name() const;
    bool valid() const;
    uint32_t id() const;
};
```

`Read` 按通道语义分派：`kLatest` → `ReadLatest`，`kQueue` → `ReadNext`。`ReadNext`/`ReadLatest` 可以显式覆盖通道语义（`gateway.h` 就靠 `ReadNext` 保证"每帧都有归宿"）。

设计稿对应物：`ctx.Get(input)` 返回 `const T*` 的形态 ❌（U-05 只部分关闭：`Context` 已存在，但没有 `ctx.Get`）。语义上"`nullptr`/无新数据不是错误"这一条被 `kEmpty` 保留了 ✅（C-05）。

### 3.4 数据面：`dp::Ring`（实现新增）

`include/keel/dp/ring.h`。SPMC 单写者广播环，**偏移量布局**，段内不存指针，进程内/跨进程同一套实现。

```cpp
enum class Overwrite {
    kForbid,  // queue 语义：不覆盖未消费的槽，环满返回 kFull
    kAllow,   // latest 语义：允许覆盖，读者靠 seqlock 发现撕裂
};

enum class PublishStatus { kOk, kPayloadTooLarge, kFull, kNotInitialized };
enum class ReadStatus { kOk, kEmpty, kTooSmall, kTorn, kNotInitialized };

class Ring {
public:
    Ring(size_t slot_count, size_t slot_size, size_t max_readers);
    Ring(void* base, size_t bytes, size_t slot_count, size_t slot_size, size_t max_readers,
         bool init);

    static size_t RequiredBytes(size_t slot_count, size_t slot_size, size_t max_readers);

    struct SegmentInfo {
        bool valid = false;
        size_t slot_count = 0;
        size_t slot_size = 0;
        size_t max_readers = 0;
    };

    /// 只读段头，不构造对象、不改任何状态。
    static SegmentInfo Inspect(const void* base, size_t bytes);

    bool initialized() const;
    void SetLeaseTimeout(uint64_t ns);
    size_t slot_count() const;
    size_t slot_size() const;
    uint64_t latest_seq() const;
    uint64_t torn_count() const;
    uint64_t evicted_count() const;

    PublishStatus Publish(const void* data, size_t len, Overwrite policy,
                          uint64_t* out_seq = nullptr);

    std::optional<uint32_t> AttachReader();
    void DetachReader(uint32_t reader);
    size_t attached_readers() const;
    void Touch(uint32_t reader);
    ReadStatus ReadLatest(uint32_t reader, void* out, size_t out_len, uint64_t* out_seq = nullptr);
    ReadStatus ReadNext(uint32_t reader, void* out, size_t out_len, uint64_t* out_seq = nullptr);
    ReadStatus BorrowNext(uint32_t reader, const void** out, size_t* out_len,
                          uint64_t* out_seq = nullptr);
    void ReleaseBorrow(uint32_t reader);

    uint64_t reader_cursor(uint32_t reader) const;
};
```

三条不变量（改动前必读，来自头注释）：单写者；每个 reader 的操作只能由它自己的线程调用；水位缓存同时依赖"老化"与"读者集合变化（`readers_epoch`）"，缺任一条慢读者会被覆盖。

### 3.5 定长槽语义（最容易踩的坑）

通道只记录 `slot_size`，**不记录每次写入的实际长度**：

- 读者读出的永远是 `payload_bytes` 字节；
- 短写时环把没写到的尾部清成 0，不再留下上一帧的字节。尾部零仍属于这一帧，读者分不出「没写」和「写了零」；
- 因此 `payload_bytes` 必须等于 `sizeof(你的类型)`（`idl.h` 的用法注释就是这么建议的：`channel 的 payload_bytes 直接取 sizeof(Quote)`）；
- 需要真实长度时，把长度编码进载荷（E2E 头 12 B 里就有 `length` 字段，§10）。

设计稿的 `[fixed, max=N]` 内联数组 + `optional` + 变长数组 ❌（U-13）。实现里没有"变长段"这回事。

### 3.6 借用与释放（零拷贝读）✅

```cpp
dp::ReadStatus Borrow(const void** out, size_t* out_len, uint64_t* out_seq = nullptr);
void Release();
```

- **钉槽契约**：`Borrow` / `BorrowNext` 先钉住当前槽再复核。`kQueue` 与 `kLatest` 在借出期间都不得覆盖该槽。
- latest 回绕若碰到钉槽，写者得到 `kFull`。`kDropOldest` 只推进未钉住的读者。归还前指针内容保持不变。
- 用完必须 `Release()`，否则写者会在环满处等待（或该读者被租约驱逐）。
- 同一订阅者一次只能有一笔未归还的借用。

这是设计稿 §1"数据访问：指针/span 零拷贝"在实现中的落点 ✅（C-04），但只在读侧。

### 3.7 发布侧零拷贝 `Loan`（已实现，形态与设计稿不同）⚠

设计稿 §2.1 的写法是：

```text
auto loan = ctx.Loan(out_, pc->points.size());
loan->header = keel::Header::Inherit(*pc);
return loan.Commit();      // 发布；此后 loan 失效
```

实现保留了"预留槽位 → 写 → 提交"的语义，但宿主是 `Publisher` 而不是 `ctx`（`include/keel/channel.h`）：

```cpp
auto loan = pub.LoanSlot(len);            // std::optional<Loan>；环满/超长/已有一笔未完成时为空
if (!loan) return false;
std::memcpy(loan->data, src, len);        // 或者就地生成，直接写共享内存
return pub.Commit(*loan);                 // seq 前进，读者才可见
```

- `LoanSlotEx` / `CommitEx` 返回具体的 `dp::LoanStatus`：`kOk` / `kBusy` / `kPayloadTooLarge` / `kFull` / `kNotInitialized` / `kStale` / `kOwnerGone` / `kInvalidArgument`。
- 未 Commit 的槽位读者看不到；`Loan` 析构自动 Discard（计 `discarded`）；重复 Commit 返回 `kStale`；Publisher 先死时 Loan 不碰已释放的 Ring，只计 `leaked`。
- **与设计稿的差异**：没有 `ctx.Loan`（必须持有 `Publisher`）、没有消息头、没有变长段；槽位容量固定等于 `payload_bytes`，实际写入多少字节不记录；同一发布者同时只允许一笔未完成 Loan（第二笔 `kBusy`）；数据面仍是单写者。
- **不是"总是更快"**：固定开销约 60 ns。1 KB 以内 `Publish` 的 memcpy 更便宜（**1 KB 慢 6×**），1 MB 才快 **738×**，盈亏平衡点在 1–64 KB。完整语义、实测与已知限制见 [26 发布侧零拷贝](26-loan.md)。
- 跨进程 Loan 没有独立用例，崩溃回收（持有 Loan 时被 `SIGKILL`）也未做；这两条与 `Publish` 路径的既有缺口相同。

### 3.8 段名与跨进程约定 ✅

```cpp
namespace detail {
inline std::string SegmentName(const std::string& channel) {
    return "keel.ch." + channel;
}
}
```

- 通道名直接决定段名，因此**没有层级**：设计稿 §2.2 的 `fusion/lidar.front` 与代码里的扁平名 `lidar.front` 是两套无法互推的命名（见 [25](25-api-drift.md) S-08）。
- 跨进程订阅只需要通道名 + 同一份布局参数；布局参数错配由段头比对拒绝。`pal::ShmSegment::Create/Open` 负责段生命周期，`pal::Notifier` 负责跨进程唤醒（`Create/Open/Signal/Wait/Drain/Unlink`）。

### 3.9 时钟与时钟健康度（`pal/clock.h`，实现新增）

两个互不替代的时间轴，职责严格分开：

```cpp
namespace keel::pal {

/// 单调时钟，返回纳秒。保证同一进程内不倒退（平台时钟源故障除外）。
uint64_t MonotonicNs();

/// 单调时钟的分辨率（纳秒）。返回 0 表示当前平台无法取得，调用方应按 1 ns 处理。
uint64_t MonotonicResolutionNs();

/// 墙钟：纳秒自 Unix epoch（UTC）。系统时间在 1970 之前时返回 0，绝不回绕。
uint64_t RealtimeNs();

class ClockMonitor {
public:
    struct Config {
        uint64_t max_jump_ns = 1000000;          // 单次采样跳变超过它算异常（默认 1 ms）
        uint64_t stall_threshold_ns = 50000000;  // 单调时钟停滞超过它算异常（默认 50 ms）
    };

    struct Reading {
        uint64_t monotonic_ns = 0;
        uint64_t realtime_ns = 0;
    };

    using TimeSource = std::function<Reading()>;

    explicit ClockMonitor(Config cfg = {});
    ClockMonitor(Config cfg, TimeSource source);

    struct Status {
        bool jumped_backward = false;  // 墙钟倒退
        bool jumped_forward = false;   // 墙钟暴进
        bool stalled = false;          // 单调时钟停滞
        uint64_t max_seen_jump_ns = 0;
        uint64_t samples = 0;
        uint64_t anomalies = 0;
        int64_t last_offset_ns = 0;    // 最近一次采样时"墙钟 - 单调时钟"的偏移
    };

    bool Sample();
    const Status& status() const;
    void Reset();
};

}
```

规则（照头注释）：

- 测量时长、超时、周期一律用 `MonotonicNs()`；`RealtimeNs()` 只用于绝对时间戳（跨机日志对齐、E2E 发送时刻）。
- 跳变判定用的是**两个轴的增量之差**（`Δrealtime - Δmonotonic`），不是墙钟增量本身；因此阈值与采样间隔无关。
- 停滞判定用两次采样之间墙钟的**正**增量累计（单调时钟停住时，它自己无法度量停了多久）。
- 第一次 `Sample()` 只建立基线，不判定。
- 平台映射：**只有 Linux**——`SteadyClock` = `CLOCK_MONOTONIC`，`SystemClock` = `CLOCK_REALTIME`（`clock_gettime`，走 vDSO）。Windows 的 QPC 分支已随平台决策删除。`TimeSource` 注入只用于确定性测试/仿真。

设计稿对应物：`keel_now_ns(keel_ctx*, int32_t clock_id, int64_t* out)` 与 `Clock`/`SimClock` ❌（U-06；U-05 的 `Context::NowNs` 只读单调时钟，没有时钟注入）。实现给的是"两条系统时间轴 + 健康度监控"，**没有**逻辑时钟/仿真时钟接口——所以回放不能切换时钟（§9.2）。

---

## 4. 组件、执行器与调度

### 4.1 `keel::Component` ⚠

`include/keel/executor.h`：

```cpp
/// 用户组件基类。子类实现 Step()。
class Component {
public:
    virtual ~Component() = default;

    /// 返回 false 表示请求停止整个执行器。
    virtual bool Step() = 0;

    /// 执行器注入的名称（用于统计）。
    void set_name(std::string n);
    const std::string& name() const;
};
```

```cpp
struct ComponentStats {
    std::string name;
    uint64_t steps = 0;
    uint64_t overruns = 0;  // 单步超过周期
    uint64_t max_step_ns = 0;
    uint64_t total_step_ns = 0;

    double mean_us() const;
    double max_us() const;
};
```

与设计稿的差异：设计稿是 `Configure(Config&) → Activate → Process(Context&) → Finalize`，`Process` 返回 `Status`；实现只有一个无参 `Step()`，返回 `bool` 表示"继续/停止"。没有配置钩子、没有终结钩子、没有上下文参数（M-01）。

### 4.2 `keel::Executor`（单线程）✅

```cpp
/// 固定周期执行器。
class Executor {
public:
    void Add(std::unique_ptr<Component> c, std::string name);

    size_t size() const;

    /// 以 `rate_hz` 跑 `duration`。返回是否全部正常结束。
    bool Run(double rate_hz, std::chrono::milliseconds duration);

    const std::vector<ComponentStats>& stats() const;

    void PrintStats(std::FILE* out = stdout) const;
};
```

语义（照实现写，不美化）：

- 所有组件在**同一个线程**里按加入顺序串行执行，一拍内每个组件调一次 `Step()`；
- 节拍是固定绝对周期点，落后超过一个周期就重新对齐，避免"追赶雪崩"；
- 任一组件的 `Step()` 返回 `false`，整个执行器停止；
- 短等待自旋、长等待 `sleep_for`——`sleep_for` 的实际粒度由内核 HZ 与调度器决定（Linux 上通常远小于 1 ms，但**不保证**），毫秒级周期仍以自旋对齐 + 绝对时刻推进为准。

### 4.3 `keel::Scheduler`（多线程）⚠

`include/keel/scheduler.h`：

```cpp
/// 单个组件的调度配置。
struct ScheduleConfig {
    std::string name;         // 统计名；同时写入组件
    double rate_hz = 1000.0;  // 固定节拍
    int core = -1;            // -1 = 不绑核；>= 0 = 尝试绑到该逻辑核
    int priority = 0;         // > 0 时尝试提升线程优先级，失败不算错
    uint64_t budget_ns = 0;   // 0 = 不限制；> 0 时单步超过它也算 overrun
};

/// 多线程固定节拍调度器。
class Scheduler {
public:
    struct Stats {
        std::string name;
        uint64_t steps = 0;
        uint64_t overruns = 0;  // 单步超过 period 或 budget
        uint64_t max_step_ns = 0;
        uint64_t total_step_ns = 0;
        int core_actual = -1;  // 实际绑上的核，-1 表示没绑上

        double mean_us() const;
        double max_us() const;
    };

    explicit Scheduler(std::vector<ScheduleConfig> configs);
    Scheduler(std::vector<ScheduleConfig> configs,
              std::vector<std::unique_ptr<Component>> components);
    ~Scheduler();

    bool SetComponent(size_t index, std::unique_ptr<Component> component);
    size_t size() const;
    bool running() const;
    bool Start();
    void Stop();
    bool Run(std::chrono::milliseconds duration);
    std::vector<Stats> stats() const;
    void PrintStats(std::FILE* out = stdout) const;
};
```

- 每个 `ScheduleConfig` = 一条独占线程；`core_actual` 记录**实际**绑上的核（失败就是 -1，不算错误）。
- 绑定/优先级都是尽力而为：Linux 用 `pthread_setaffinity_np`/`pthread_setschedparam(SCHED_FIFO)`（非 root 且无 `CAP_SYS_NICE` 时必然失败）；失败只记录，不影响节拍。Windows 的 `SetThreadAffinityMask`/`SetThreadPriority` 分支已删除。
- `budget_ns` 是设计稿 `DeclareLatencyBudget` 在实现里唯一的影子：单步超预算计入 `overruns`，**不参与加载期可行性校验**（U-16）。
- 显式禁止：不得在 `Step()` 内调用 `Start`/`Stop`/`SetComponent`（会 join 线程或持有生命周期锁，死锁）。

设计稿的 `dedicated`/`pool` 执行器声明 ❌（U-14）：实现里没有 pool executor，一个组件一条线程，线程数 = 组件数。SCHED_FIFO 不是配置项，是"priority > 0 时尽力尝试"。

### 4.4 两种执行器怎么选

| 场景 | 选 | 理由 |
|---|---|---|
| 多组件确定性最强、组件间无并行需求 | `Executor` | 单线程顺序执行，无锁、无跨线程可见性问题 |
| 组件需要不同频率或并行 | `Scheduler` | 每组件一条线程、各自固定节拍；代价是共享状态要自己同步 |
| 需要逐比特可复现且输入有抖动 | `LetExecutor`（§4.5） | 读冻结、写延迟生效，输出与物理执行时刻解耦 |

### 4.5 `LetExecutor`（LET，实现新增）✅

`include/keel/let.h`。设计稿只在 §1 提了"LET 概念"和"异步只有 Loan"，没有给任何 LET API；实现里有完整的执行器。

```cpp
class LetContext {
public:
    virtual ~LetContext() = default;

    virtual size_t input_count() const = 0;
    virtual bool InputValid(size_t index) const = 0;
    virtual const void* InputData(size_t index) const = 0;
    virtual size_t InputSize(size_t index) const = 0;
    virtual uint64_t InputSeq(size_t index) const = 0;
    virtual bool Emit(const void* data, size_t len) = 0;
    virtual uint64_t logical_time_ns() const = 0;
};

class LetComponent {
public:
    virtual ~LetComponent() = default;
    virtual void Compute(uint64_t logical_time_ns) = 0;
    void set_context(LetContext* context);
    LetContext* context() const;
};

class LetExecutor : public LetContext {
public:
    struct Config {
        std::string name;
        double rate_hz = 100.0;
        uint64_t latency_ns = 0;  // L：逻辑执行时间窗
    };

    struct Stats {
        uint64_t ticks = 0;
        uint64_t overruns = 0;          // Compute 耗时超过 L（L > 0 时才有意义）
        uint64_t input_misses = 0;      // 某个输入在该逻辑时刻取不到应有的输入
        uint64_t outputs_deferred = 0;  // 进入延迟生效门的输出数（= Emit 成功的 tick 数）
        uint64_t output_drops = 0;      // 输出通道发布失败（环满等）的次数
        uint64_t max_compute_ns = 0;
        uint64_t total_compute_ns = 0;

        double mean_us() const;
        double max_us() const;
    };

    using OutputSink =
        std::function<void(uint64_t effective_time_ns, const void* data, size_t len)>;

    explicit LetExecutor(Config config);

    const Config& config() const;
    bool valid() const;
    uint64_t period_ns() const;

    struct InputInfo {
        std::string channel;
        uint64_t source_period_ns = 0;
        uint64_t jitter_bound_ns = 0;
        uint64_t depth_min = 0;
        size_t history = 0;    // 段头读出的实际 depth
        uint64_t samples = 0;  // 累计读到的帧数（每次 Run 清零）
    };

    InputInfo input_info(size_t index) const;

    bool AddInput(std::unique_ptr<Subscriber> sub, uint64_t source_period_ns,
                  uint64_t jitter_bound_ns, std::string* error);
    void SetComponent(std::unique_ptr<LetComponent> component);
    bool SetOutput(std::unique_ptr<Publisher> publisher, std::string* error);
    void SetOutputSink(OutputSink sink);
    bool Run(std::chrono::milliseconds duration);

    const Stats& stats() const;
};
```

三条语义（实现逐条落实）：读在逻辑时刻 `t` 冻结；`Compute` 物理执行可落在 `[t, t+L]` 任意位置且中间结果不外泄；输出在逻辑时刻 `t+L` 才对下游可见。

`AddInput` 的加载期校验就是设计稿 §5.3 那条 LET 规则的实际落点：`depth_min = ceil(jitter_bound_ns / source_period_ns) + 1`，`history < depth_min` 直接拒绝启动，错误信息里带具体数字。头文件同时明确声明了**未做**的部分：多组件图、反馈环、跨进程发布门控未实现。时间基准可以是 `steady`、外部 linuxptp 驯服的 `CLOCK_TAI`，或注入的 `SimClock`。消息头打开时 `t_capture` 写在 24 字节头里；默认关闭，所以默认路径仍是按通道顺序每 tick 消费一帧。

---

## 5. 配置与部署

### 5.1 文本格式（`config.h`）⚠

设计稿是 YAML（`.kgraph.yaml` / `.kdep.yaml`），实现是行式文本。语法**逐字**摘自 `include/keel/config.h` 的文件头：

```text
channel points {              # 块头：channel <名字> {
    payload_bytes: 262144     # 必填：单条消息最大字节数（十进制非负整数）
    history: 4                # 可选：历史深度，默认 1
    delivery: queue           # 必填：latest | queue
    subscribers: 2            # 可选：订阅者数，默认 1
    many: false               # 保留键：只能写 false（多发布者未实现，true 见
                              #   deploy::Validate 的 E_MANY_UNSUPPORTED）
    auth: mac64               # 可选：帧认证 none | mac32 | mac64，默认 none
    integrity: on             # 可选：槽位 CRC-32C 校验 off | on，默认 off
}

component detector {          # 块头：component <名字> {
    process: perception       # 必填：所在进程
    inputs: [points]          # 可选：输入通道列表，缺省为空
    outputs: [objects]        # 可选：输出通道列表，缺省为空
    period_ms: 20             # 必填：执行周期（毫秒）
    wcet_us: 5000             # 必填：最坏执行时间（微秒）
    let: true                 # 可选：是否 LET 组件，默认 false
    jitter_bound_ms: 2.5      # 可选：LET 输入抖动上界，默认 0
    input_delivery: points queue   # 可选、可重复：订阅方对某通道的语义要求
}

deploy {                      # 全文件最多一个 deploy 块
    cpu_threshold: 0.9        # 可选：单核利用率阈值，默认 0.9
    process perception {      # 进程声明（可重复，名字不可重复）
        memory_pool_bytes: 268435456   # 必填：该进程的内存池字节数
    }
}

degradation perception.fatal {  # 块头：degradation <触发源名> {
    from: normal                # 必填：级别名 normal | degraded | safe_stop | emergency
    to: safe_stop               # 必填：级别名
    confirm_ms: 200             # 必填：确认窗口（毫秒，十进制非负整数）
    action: limit_speed         # 必填：动作名（应用在 Build 期注册）
}
```

四条设计取舍值得记住：

- **未知键报错，不静默忽略**：拼错 `payload_bytes` 会同时报"未知键"与"缺少必填键"。
- **不抛异常、不 abort**：任何输入都返回 `ok=false` 加行列号；单行上限 64 KiB、单文件上限 16 MiB、最多收集 100 条错误。
- **`auth` / `integrity` 写错就报错、不降级**（2026-12-16 接入本格式）：`auth: mac65`、`integrity: true` 都被拒（`E_AUTH_MODE_INVALID` / `E_INTEGRITY_MODE_INVALID`；别把 `true` 当成 `on`）。两个键只声明**模式**，**密钥永不进本文件**——由 `ContextOptions::auth_keys`（`AuthKeyring`）在 Build 期注入，声明了认证却没注入是 `E_CONTEXT_AUTH_KEY_MISSING`，不静默降级成 `none`。两者都参与段布局与内存池核算（auth 的开销在槽位内，integrity 的在段尾），默认值下布局与加这两个键之前逐字节一致，详见 [72 数据面帧认证](72-channel-auth.md) / [71 环层完整性校验](71-ring-integrity.md)。
- **不支持 `cores` / `executors`**：`GraphSpec` 已有执行器字段（`executors` / `component_executor`，见 [59 执行器](59-deploy-cores.md)），但本行式格式还没接入；写了会报未知键——头注释明确说"静默丢弃一项真实的部署约束比报错危险得多"。

### 5.2 解析与序列化 ⚠

```cpp
namespace keel::config {

/// 一条解析错误。line / column 从 1 起算，column 按字节计。
struct ParseError {
    int line = 0;
    int column = 0;
    std::string message;
};

struct ParseResult {
    bool ok = false;
    deploy::GraphSpec graph;
    std::vector<ParseError> errors;
};

inline ParseResult Parse(const std::string& text);
inline ParseResult ParseFile(const std::string& path);
inline std::string Serialize(const deploy::GraphSpec& graph);

}
```

`Serialize` 显式输出每个字段（含默认值），因此 `Parse(Serialize(g))` 与 `g` 逐字段相等（NaN 例外）。

`keel validate` 与 `keel-cli doctor` 走同一套校验。打不开文件时退出码与 doctor 的 I/O 码一致（5），图不合法是 3。`keel run` 转发到 `keel-run`，不另写一套运行时。

### 5.3 部署规格 ⚠

`include/keel/deployment.h`：

```cpp
namespace keel::deploy {

enum class Delivery { kLatest, kQueue };

/// 帧认证模式（ChannelSpec::auth）。
enum class AuthMode { kNone, kMac32, kMac64 };

/// 槽位完整性校验开关（ChannelSpec::integrity）。
enum class Integrity { kOff, kOn };

struct ChannelSpec {
    std::string name;
    size_t payload_bytes = 64;  // 单条消息的最大尺寸（字节）
    size_t history = 1;         // 保留的历史深度；有抖动的 LET 输入不能只是 1
    Delivery delivery = Delivery::kLatest;
    size_t subscribers = 1;  // 订阅者数量，用于内存池核算
    bool many = false;       // 多发布者声明：保留字段，只能写 false（true 报 E_MANY_UNSUPPORTED）

    TypeId type;                           // 线格式（可选）：设置后 size 必须等于 payload_bytes
    AuthMode auth = AuthMode::kNone;       // 帧认证（可选）：参与段布局，密钥不进部署图
    Integrity integrity = Integrity::kOff; // 槽位 CRC-32C（可选）：段尾 CRC 数组，参与内存池核算
};

struct ComponentSpec {
    std::string name;
    std::string process;               // 所在进程
    std::vector<std::string> inputs;   // 输入通道名
    std::vector<std::string> outputs;  // 输出通道名
    bool let = false;                  // 是否 LET（逻辑执行时间）组件
    double period_ms = 10.0;           // 执行周期
    double wcet_us = 1000.0;           // 最坏执行时间估计
    double jitter_bound_ms = 0.0;      // 仅 LET 组件有意义：输入允许的最大抖动

    std::map<std::string, Delivery> input_delivery;

    std::map<std::string, TypeId> input_types;           // 代码期望的输入线格式（可选）
    std::map<std::string, TypeId> output_types;          // 代码期望的输出线格式（可选）
    std::map<std::string, TypeId> service_request_types;  // 组件在该服务上期望的请求类型
    std::map<std::string, TypeId> service_response_types; // 组件在该服务上期望的响应类型
};

struct GraphSpec {
    std::vector<ChannelSpec> channels;
    std::vector<ComponentSpec> components;
    std::vector<ServiceSpec> services;   // 服务声明（2026-12-16 起）

    /// 单核利用率阈值；取 (0, 1] 之外的值时回落到 kDefaultCpuThreshold。
    double cpu_threshold = kDefaultCpuThreshold;

    std::map<std::string, size_t> process_pool_bytes;

    std::vector<ExecutorSpec> executors;                    // 执行器声明：绑核 / 策略 / 优先级 / 栈
    std::map<std::string, std::string> component_executor;  // 组件 → 执行器名
};

struct Diagnostic {
    enum class Level { kError, kWarning };

    Level level = Level::kError;
    std::string code;     // 稳定错误码，如 "E_MULTI_PUBLISHER"
    std::string message;  // 人类可读，含具体通道名/组件名
};

}
```

`ServiceSpec`（服务声明，[56](56-service-spec.md)）与 `ExecutorSpec`（执行器声明，[59](59-deploy-cores.md)）在同一文件里，字段表见那两篇；上面列的是图的主干。

与设计稿 YAML 的差异：`executors` 已支持（`type: thread|isolated|pool`、`cores`、`policy`（含 `deadline`）、`priority`、`nice`、`stack_kb`、`deadline_runtime_ns` / `deadline_period_ns` → `GraphSpec::executors`，装配到 `ScheduleConfig`，见 [59 执行器](59-deploy-cores.md) 与 [66 §11](66-sched-attrs.md)）；`profiles` 由 `profile.h` 支持（选择 + 逐字段白名单覆盖，见 [60 profiles](60-profiles.md)）；`degradations` 也已支持（行式文本的 `degradation <源> { … }` 与 YAML 的 `degradations:` 都落到 `config::DegradationSpec`，语义层是 `supervisor_config.h` 的 `Validate` / `Build`，见 [40 §5.6](40-yaml.md) 与 [29 §8.8](29-supervisor.md)）。**仍然没有** `transport`、`memory.pool.chunk_sizes`、`watchdog`（M-11、U-14）：这些字段不存在于结构体里，写进文本会报"未知键"。

### 5.4 加载期校验 ✅

```cpp
/// 是否包含 error 级诊断；为真时调用方**必须拒绝启动**。
inline bool HasError(const std::vector<Diagnostic>& diagnostics);

/// 诊断的稳定文本形式，一行一条，供 CLI / 日志打印。
inline std::string Format(const std::vector<Diagnostic>& diagnostics);

/// LET 输入所需的最小历史深度：depth_min = ceil(jitter_bound_ms / source_period_ms) + 1
inline size_t LetDepthMin(double jitter_bound_ms, double source_period_ms);

/// 向上取整到不小于 value 的最小 2 的幂。
inline size_t RoundUpPow2(size_t value);

/// 单个进程的单核利用率：Σ(wcet_us / (period_ms × 1000))。
inline double CoreUtilization(const GraphSpec& graph, const std::string& process);

/// 校验整张图。返回空表示通过；error 级存在时必须拒绝启动。
inline std::vector<Diagnostic> Validate(const GraphSpec& graph);
```

通道 / 图 / 线格式 / 认证这一层共 **27 个**稳定码（测试与文档按 `code` 断言，不随文案变化）。
`deploy::Validate` 的权威清单在 `include/keel/deployment.h` 文件头：另有服务 `E_SERVICE_*` 14 个
（[56](56-service-spec.md)、[65](65-service-type.md)）与执行器 `E_EXECUTOR_*` 21 个
（[59](59-deploy-cores.md)、[66](66-sched-attrs.md)，其中 4 个是 Build 期才判的），合计 62 个。

| 代码 | 触发条件 |
|---|---|
| `E_UNKNOWN_CHANNEL` | input/output 引用了未声明的通道 |
| `E_DUPLICATE_CHANNEL` | 同一通道名声明两次 |
| `E_DUPLICATE_COMPONENT` | 同一组件名出现在两个进程，或同进程内重复声明 |
| `E_INVALID_TIMING` | `period_ms <= 0`、`wcet_us < 0`、LET 的 `jitter_bound_ms < 0` |
| `E_MULTI_PUBLISHER` | 通道有多个 output（多发布者未实现） |
| `E_MANY_UNSUPPORTED` | 通道声明了 `many: true`（多发布者未实现，声明即拒绝） |
| `E_NO_PUBLISHER` | 组件的 input 通道没有任何发布者 |
| `E_DELIVERY_MISMATCH` | 同一通道同时被要求 `kLatest` 与 `kQueue` |
| `E_LET_DELIVERY_LATEST` | LET 输入通道使用 `kLatest`（`history` 声明形同虚设） |
| `E_LET_HISTORY_TOO_SHALLOW` | LET 输入通道 `history < depth_min` |
| `E_CPU_OVERRUN` | 进程单核利用率超过阈值（默认 90%） |
| `E_POOL_TOO_SMALL` | 声明内存池小于该进程要建的段字节数。口径是 `PoolSegmentBytes`（头页 + 每个读者一页，通道段再加 2 个调试读者页 + 槽位标记 + 载荷，与 `dp::Ring::RequiredBytes` 相同），不是 `history × payload_bytes × subscribers` |
| `E_CYCLE` | 组件同步依赖构成环（Kahn 消元后回溯出一条真实路径）。通道边（publisher → consumer）与**服务边**（`server → client`）放同一张图判定，诊断里点明哪几步是 `ctx.Call` |
| `E_INVALID_PAYLOAD` | `payload_bytes == 0`（数据面建不出段） |
| `E_INVALID_HISTORY` | `history == 0`，或大到无法向上取整到 2 的幂 |
| `E_TYPE_INVALID` | `ChannelSpec::type` 只填了一部分（哈希 / size / 名字必须同时给） |
| `E_TYPE_SIZE_MISMATCH` | `type.size` 与 `payload_bytes` 不一致 |
| `E_TYPE_UNKNOWN_PORT` | `input_types` / `output_types` 引用了不在 `inputs` / `outputs` 里的通道 |
| `E_TYPE_UNDECLARED` | 组件声明了期望类型，但通道没有声明类型，无法校验 |
| `E_TYPE_MISMATCH` | 组件期望的线格式与通道声明的类型不一致（`layout_hash` 或 size） |
| `E_AUTH_MODE_INVALID` | `ChannelSpec::auth` 不是 `none` / `mac32` / `mac64`（不会降级成 `none`） |
| `E_AUTH_PAYLOAD_TOO_LARGE` | `auth != none` 且 `payload_bytes > 65535`（认证帧的长度字段是 16 位，装不下） |
| `E_INTEGRITY_MODE_INVALID` | `ChannelSpec::integrity` 不是 `off` / `on`（不会降级成 `off`） |
| `E_WATCHDOG_TIMEOUT` | `watchdog` 已启用但 `timeout_ns == 0`（每个组件第一次检查都会被当成超期） |
| `E_GRAPH_SERVICE_PERIOD` | 服务调用方的周期不是服务端周期的整数倍 |
| `E_GRAPH_SERVICE_TIMEOUT` | 服务 `timeout_ns` 不小于调用方周期 |
| `W_CHANNEL_UNCONSUMED` | （警告）通道有发布者但没有订阅者 |
| `W_CHANNEL_UNUSED` | （警告）通道既没有发布者也没有订阅者 |
| `W_TYPE_UNCHECKED` | （警告）通道声明了类型，但组件未声明期望类型 |
| `W_AUTH_MAC32_WEAK` | （警告）`auth: mac32` 是降级安全档（4 B 标签、无 key id，见 [72](72-channel-auth.md)） |

设计稿 §12.2 说的"反模式加载期告警"只落实了通道利用率类；`queue > 8`、`Process` 内 `new`/`sleep`/建线程这几条**没有**实现（见 §16.2）。

---

## 6. IDL 与类型

### 6.1 用法（`idl.h`）⚠

```cpp
#include "keel/idl.h"

struct Quote {
    uint64_t seq;
    double bid;
    double ask;
    uint32_t venue;
    uint32_t flags;
};
static_assert(keel::idl::IsZeroCopySafe<Quote>(), "Quote 不能零拷贝直读");

constexpr keel::idl::FieldDesc kQuoteFields[] = {
    KEEL_FIELD(Quote, seq),
    KEEL_FIELD(Quote, bid),
    KEEL_FIELD(Quote, ask),
    KEEL_FIELD(Quote, venue),
    KEEL_FIELD(Quote, flags),
};
constexpr keel::idl::TypeDesc kQuoteDesc =
    keel::idl::MakeTypeDesc<Quote>("Quote", kQuoteFields, 5);

static_assert(kQuoteDesc.size == sizeof(Quote), "size 必须逐字节等于 sizeof");
```

```cpp
template <typename T>
constexpr bool IsZeroCopySafe();

struct FieldDesc {
    const char* name;
    uint32_t offset;
    uint32_t size;
    const char* type_name;
};

struct TypeDesc {
    const char* name;
    uint32_t size;
    uint32_t align;
    const FieldDesc* fields;
    size_t field_count;
    uint64_t layout_hash;
};

template <typename T>
struct TypeName {
    static constexpr const char* value = detail::TypeNameImpl<T>::value;
};

constexpr uint64_t HashLayout(const char* type_name, const FieldDesc* fields, size_t n);

template <typename T>
constexpr TypeDesc MakeTypeDesc(const char* name, const FieldDesc* fields, size_t n);

inline std::string Describe(const TypeDesc& t);
inline bool SameLayout(const TypeDesc& a, const TypeDesc& b);
inline bool Validate(const TypeDesc& t, std::string* error);

#define KEEL_FIELD(Type, member)
```

- `IsZeroCopySafe<T>()` = trivially copyable + standard layout + trivially destructible，编译期可判定。
- `HashLayout` 是 FNV-1a 64，喂入"算法域串 + 类型名 + 字段数 + 每字段 (name, offset, size, type_name)"；字符串连结尾 `'\0'` 一起算，数值固定 8 字节低字节先入，因此**与主机端序无关**，x86-64 / ARM64 得出同一个哈希。
- `Validate` 抓：元数据非法、字段越界、字段重叠、字段名重复、覆盖不全（尾部填充必须显式声明 padding 字段）、哈希过期。
- `SameLayout` **不比较** `layout_hash`（派生数据，归 `Validate` 查），只逐字段比 (name, offset, size, type_name)。

### 6.2 线格式的硬约束

这些是 `Validate` 查不出来、只能靠类型设计与 review 的规矩（照头注释）：

- 不放指针、引用成员：共享内存里存的是另一个进程的地址。
- 不放位域：`offsetof` 对位域 ill-formed，`KEEL_FIELD` 直接编不过。
- 不用 `bool`：取值的规范化与填充没有跨编译器保证，线格式用 `uint8_t`。
- 不加虚函数/继承/访问控制分叉：破坏 standard layout。
- 不用 `#pragma pack`：两端必须同 ABI，压缩还会引入非对齐访问。
- 字段按对齐从大到小排：省空间，且尾部没有填充。
- 不做字节序转换：头文件有 `static_assert` 钉死"必须小端"，大端平台编译失败而不是静默读错。

### 6.3 版本演进策略（与设计稿不同）

设计稿走"同一 schema 双编码（layout + CDR）"。实现在同一通道内**布局逐字节固定**，`layout_hash` 不同就是不同通道，握手直接拒绝。演进只有两条路：

- **新通道名 + 双写过渡**：新写者同时写旧通道（旧布局）与新通道（新布局），旧读者不受影响。
- **显式版本化载荷**：固定前缀 + 版本号 + 变长体——但那就不是零拷贝直读了。

头注释明确写了不做"按字段名猜布局"的兼容层："错配被静默容忍，比直接拒绝危险得多。"

设计稿对应物：`.kidl` DSL 与生成器 ⚠（U-13：`tools/keel_gen.cc` 已解析 `.kidl` 并生成类型 / 通道 / 图 / manifest，构建目标 `keel-gen` 已在 `CMakeLists.txt` 里，缺的是 `--check-compat`）；CDR 编码 ✅（`cdr.h`，[32](32-cdr.md)）。本仓库自己的类型仍手写 `KEEL_FIELD`（§6.1），生成器目前只被 `tests/kidl_test.sh` 使用（见 [55](55-kidl.md)）。

---

## 7. 参数系统

### 7.1 `ParamSet` ⚠

`include/keel/param.h`。双缓冲 + 读者 pin，读侧无锁、不撕裂。

```cpp
class ParamSet {
public:
    using Value = double;

    explicit ParamSet(std::string name);

    ParamSet(const ParamSet&) = delete;
    ParamSet& operator=(const ParamSet&) = delete;
    ParamSet(ParamSet&&) = delete;
    ParamSet& operator=(ParamSet&&) = delete;

    const std::string& name() const;

    /// 声明一个参数及默认值（初始化阶段调用，之后不可增删）。
    /// 幂等：同一 key 重复声明保留第一次的默认值；空 key 或非有限默认值被忽略。
    void Declare(const std::string& key, Value default_value);

    bool Contains(const std::string& key) const;
    size_t size() const;

    class Transaction;
    class Snapshot;

    /// 开启一个事务。控制面调用；不同线程可以各自持有事务。
    Transaction Begin();

    /// 钉住当前已提交版本，供跨字段一致读取。实时侧调用，无锁。
    Snapshot Read() const;

    /// 实时侧读取：无锁快照读。未知 key 返回 fallback。
    Value Get(const std::string& key, Value fallback = 0.0) const;

    /// 版本号：最近一次成功发布的版本，初始为 0，每发布一次 +1。
    uint64_t version() const;
};
```

```cpp
class ParamSet::Transaction {
public:
    Transaction(Transaction&& other) noexcept;
    Transaction& operator=(Transaction&& other) noexcept;
    Transaction(const Transaction&) = delete;
    Transaction& operator=(const Transaction&) = delete;

    /// 记录一个待提交的修改；非法值（未知 key / NaN / Inf）留到 Commit() 判定。
    void Set(const std::string& key, Value value);

    /// 全部合法才整体生效；任一非法则整体回滚（返回 false，error() 说明原因）。
    bool Commit();

    const std::string& error() const;
};

class ParamSet::Snapshot {
public:
    Snapshot() = default;
    ~Snapshot();

    Snapshot(Snapshot&& other) noexcept;
    Snapshot& operator=(Snapshot&& other) noexcept;
    Snapshot(const Snapshot&) = delete;
    Snapshot& operator=(const Snapshot&) = delete;

    /// 读取快照内某个参数；未知 key 返回 fallback。
    Value Get(const std::string& key, Value fallback = 0.0) const;

    /// 这份数据对应的已提交版本。
    uint64_t version() const;

    /// 是否钉住了一份数据（默认构造的、被移走的快照为 false）。
    bool valid() const;
};
```

（上面两个块是 `ParamSet` 的嵌套类型。`param.h` 里它们定义在 `ParamSet` 内部、位于 `Begin()` 之前；这里为了排版独立成块并加了限定名，成员签名逐字未改。）

### 7.2 语义要点（这些细节比签名更重要）

- **整组提交**：`Set` 只记录；`Commit` 先整体校验（未知 key、NaN/Inf），任一非法则**一个字段都不改、版本号不变**；成功才写非当前 slab 并原子切索引。设计稿"先校验再原子提交"的要求 ✅（C-07），"跨节点"部分 ❌（U-09）。
- **一致性粒度**：单次 `Get()` 的值一定来自某个已提交版本；多次 `Get()` 之间可能跨过一次提交。要跨字段一致就用 `Read()` 拿 `Snapshot`，`snapshot.version()` 与它读到的值同属一个版本。
- **pin 的代价**：写者复用 slab 前要等钉住它的读者全部离开。所以 `Snapshot` 不要长期持有。
- **线程模型**：`Declare` 必须在任何 `Get`/`Commit` 之前且不并发；`Get`/`Read`/`version` 任意多线程无锁；`Begin`/`Set` 各线程各自持有事务，`Commit` 内部用 mutex 串行化写者。不得在持有 `Snapshot` 的同一线程上 `Commit()`（写者会等这个读者，自锁）。
- **值类型只有 `double`**：设计稿的 `cfg.Param("max_obstacles", &max_obs_)`（int）、`model_path_`（string）都没有对应物。

设计稿对应物：`Range`/`Enum`/`HotReload`/`ReadOnly`/`Required`/`Describe` ❌（U-08）；`keel param get|set|dump` ❌（U-19）。

---

## 8. 健康与指标

### 8.1 `Watchdog` ⚠

`include/keel/health.h`。

```cpp
enum class HealthState { kOk, kDegraded, kFatal };

inline const char* HealthStateName(HealthState state);

struct HealthRecord {
    std::string name;
    HealthState state = HealthState::kOk;
    uint64_t beats = 0;           // 累计心跳
    uint64_t missed_windows = 0;  // 超期次数（每次 Check 观测到超期记 1 次）
    uint64_t last_beat_ns = 0;    // 最近一次心跳时刻；0 表示从未心跳
    uint64_t max_gap_ns = 0;      // 观测到的最大心跳间隔（首次心跳无间隔，记 0）
};

class Watchdog {
public:
    using Callback = std::function<void(const HealthRecord&)>;
    using NowFn = std::function<uint64_t()>;

    /// timeout_ns：多久没心跳算超期；fatal_after：连续超期多少次升级为 kFatal。
    Watchdog(std::vector<std::string> names, uint64_t timeout_ns, uint32_t fatal_after = 3,
             NowFn now = nullptr);

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    size_t size() const;

    bool Beat(size_t index);
    bool Beat(const std::string& name);

    void Check();

    HealthState state(size_t index) const;
    HealthRecord record(size_t index) const;
    std::vector<HealthRecord> snapshot() const;
    bool all_ok() const;
    bool any_fatal() const;

    void SetCallback(Callback cb);
};
```

状态机（每个对象独立）：

```text
kOk --第 1 次超期--> kDegraded --连续第 fatal_after 次超期--> kFatal
 ^                        |                                    |
 +----------- 心跳恢复（elapsed < timeout_ns） ----------------+
```

退化输入的语义（测试逐条钉死，照抄比转述可靠）：

| 输入 | 行为 |
|---|---|
| `timeout_ns == 0` | 每次 `Check()` 都算超期，哪怕刚 `Beat` 过（0 表示"没有预算"） |
| `fatal_after == 0` | 按 1 处理（第一次超期即 `kFatal`） |
| 从未 `Beat` | 从构造时刻起算宽限期；心跳时间戳仍为 0 |
| 时钟回退 | 该窗口跳过判定，既不算超期也不判恢复 |
| `Beat(index)` 越界 / `Beat(name)` 未注册 | 返回 `false`，不记录心跳、不崩溃 |
| `state(index)` 越界 | 返回 `kFatal`（未知即故障，绝不返回静默的 `kOk`） |

线程模型：`Beat` 任意线程、无锁、无分配（RT 线程可直接调）；`Check` 只应由**一个**监控线程调用；回调只在状态变化时触发一次，且运行在 `Check` 所在线程，必须短小不阻塞。

设计稿对应物：`ctx.ReportHealth(Health::Degraded("lidar dropout 120ms"))` ❌（U-10）——注意差别：设计是"组件主动上报一条带原因的事件"，实现是"监控方按心跳超时推断状态"。后者不需要组件配合写原因，但也无法表达"我降级了，因为 X"。

### 8.2 指标 ⚠

`include/keel/metrics.h`。

```cpp
class Counter {
public:
    Counter() = default;
    Counter(const Counter&) = delete;
    Counter& operator=(const Counter&) = delete;

    void Add(uint64_t n = 1) noexcept;
    uint64_t value() const noexcept;
};

class Histogram {
public:
    static constexpr uint64_t kMaxValue = metrics_detail::kMaxValue;      // 2^30 ns
    static constexpr size_t kNumBuckets = metrics_detail::kNumBuckets;    // 433
    static constexpr double kMaxRelativeError = 1.0 / 16.0;               // 6.25%

    Histogram() noexcept;
    Histogram(const Histogram&) = delete;
    Histogram& operator=(const Histogram&) = delete;
    Histogram(Histogram&&) = delete;
    Histogram& operator=(Histogram&&) = delete;

    void Record(uint64_t ns) noexcept;

    struct Snapshot {
        uint64_t count = 0;
        uint64_t min = 0, max = 0, sum = 0;

        double mean() const noexcept;
        uint64_t Quantile(double q) const noexcept;
        std::string ToJson() const;
    };

    Snapshot Take() const noexcept;
    Snapshot Reset() noexcept;
};

class Registry {
public:
    ::keel::Counter& Counter(const std::string& name);
    ::keel::Histogram& Histogram(const std::string& name);
    std::string ToJson() const;
};
```

必须知道的口径（头注释已经写明，这里不重复美化）：

- `Quantile()` 返回命中桶的**上界**，不插值、不假装是观测值；对 `v >= 16` 的观测相对高估 `<= 6.25%`，`v < 16` 精确。
- `min`/`max`/`sum`/`mean` 也由桶上界推导，属于保守高估。
- `Record` 热路径：一次纯算术 + 一次 relaxed `fetch_add`，无锁、无分配、无重试。
- `Registry` 注册会分配 `std::map` 节点，只应在初始化阶段做；注册与 `ToJson()` 之间**没有加锁**，约定"初始化完成后只读、单线程导出"。
- `Reset()` 只允许一个导出线程调用；`Take()` 可与 `Record`/`Reset` 并发。

设计稿对应物：`ctx.Counter(name).Inc()` / `ctx.Histogram(name).Observe(ms)` / `ctx.Gauge(name).Set(n)` ❌（U-11）——形态差异是"通过上下文取具名指标" vs "自己持有 `Registry` 并缓存引用"；`Observe(ms)` 的时间单位也从毫秒变成了纳秒（`Record(uint64_t ns)`），这一条会静默算错分位数，**迁移时最容易踩**。

---

## 9. 录制与回放

### 9.1 `Recorder` ⚠

`include/keel/recorder.h`。

```cpp
/// 一条记录：通道名 + 序号 + 时间戳 + 载荷。
struct Record {
    std::string channel;
    uint64_t seq = 0;
    uint64_t ts_ns = 0;
    std::vector<uint8_t> payload;
};

class Recorder {
public:
    struct Options {
        std::string path;
        bool fsync_per_record = false;  // 默认不 fsync（快），崩溃可丢尾部
        size_t max_bytes = 0;           // 0 = 不限；含 12 字节文件头
    };

    static std::unique_ptr<Recorder> Create(const Options& opts);
    ~Recorder();

    Recorder(const Recorder&) = delete;
    Recorder& operator=(const Recorder&) = delete;

    bool Append(const Record& r);
    bool Close();

    uint64_t count() const;
    uint64_t bytes_written() const;
    const std::string& error() const;

    static const std::string& last_create_error();
};
```

- 与设计稿的形态差异：设计要求栈上对象 `keel::Recorder rec;` + `rec.Open(...)`；实现是工厂 `Create` 返回 `unique_ptr`，失败给 `nullptr`，原因在**线程局部**的 `last_create_error()`（工厂没有对象可以承载 `error()`）。
- `max_bytes` 不是"轮转到下一个文件"，而是"超过就拒绝本条，之后仍可写更小的记录"——**没有 rotate**（U-12）。
- `fsync_per_record` 下 fsync 失败时记录字节可能已写进流，但返回 `false` 且 Recorder 被锁定；**不要重试**，否则文件里留重复记录。

### 9.2 `Player` ⚠

```cpp
class Player {
public:
    struct Config {
        double speed = 1.0;             // 倍速
        bool preserve_timing = true;    // true=按录制时序；false=尽快灌完
        bool rebase_timestamps = true;  // 时间戳重基到首个 Next 的 now_ns
    };
    struct Item {
        std::string channel;
        const std::byte* data;   // 指向 Player 内部缓冲，下一次 Next 后失效
        size_t len;
        uint64_t seq;            // 原始序号（对齐 e2e::Checker）
        uint64_t record_ts_ns;   // 录制内相对时间（未按 speed 缩放）
        uint64_t target_ns;      // 应发布时刻（重基 + 按 speed 缩放）
    };

    // 顺序读取模式（analyze/fuzz 使用；行为不变）
    static std::unique_ptr<Player> Open(const std::string& path);
    bool Next(Record* out);
    bool SeekTime(uint64_t ts_ns);
    void SetChannelFilter(std::vector<std::string> channels);

    // 定时回放模式
    static std::optional<Player> Open(const char* path, const Config&, std::string* error);
    bool Next(Item& out, uint64_t now_ns);
    bool finished() const;
    size_t total_frames() const;   // Open 扫描时算好
    size_t played_frames() const;
    bool SeekToRecordTime(uint64_t record_ts_ns, uint64_t now_ns);

    ~Player();

    Player(const Player&) = delete;
    Player& operator=(const Player&) = delete;

    const std::string& error() const;

    static const std::string& last_open_error();
};
```

- `SeekTime` 是顺序扫描（O(文件大小)），因为文件里不存索引；时间戳不要求单调，找的是"文件顺序上的第一条"。
- 一旦判定损坏/截断，`Player` 进入终止状态，不再继续读（帧边界已不可信）。需要重读时调 `SeekTime()`。
- `error()` 为空 + `Next()` 返回 false = **正常 EOF**。
- 定时回放（`Open(path, Config, error)`）：Open 顺序扫描整份录制并验 CRC，所以
  `total_frames()` 准确、损坏文件在 Open 期失败（错误带偏移）。`Next(Item&, now_ns)`
  在到期时返回 true；未到期返回 false 并只填 `Item.target_ns`，调用方据此睡到该时刻。
  默认把时间戳重基到"首次 Next 的 now_ns"（`target = anchor + 相对时间/speed`），
  因为录制里的绝对单调钟换一次启动就不可比；`rebase_timestamps=false` 只适合
  调用方与录制同源的时钟。序号原样保留：完整回放 `kLost=0`，从中间跳转时每个
  跳变产生 1 个 `kLost`（`Checker` 报的是"不连续事件"，不是丢帧数），把
  `Checker` 的 `initial_seq` 设成第一条 `Item.seq` 即可对齐。决策与实测见
  [67 录制回放](67-replay.md)。

设计稿对应物：`keel replay --clock sim --rate 1.0` 的 SimClock 驱动 ❌（U-06、U-19）。
实现现在提供"按录制时序重新发布"（含倍速/跳转/尽快灌完），但仍然**没有时钟注入**：
组件侧仍是自己的系统时钟与线程节拍，所以不是确定性回放；`--deterministic`
单线程逐比特复现也仍未实现。

### 9.3 文件格式 v1（自有格式，不是 MCAP）

```text
文件头（12 字节）：魔数 "KEELREC\0" + u32 版本（= 1）

记录（顺序追加，无文件尾索引）：
  u32 frame_size    长度字段之后、本记录剩余的字节数
  u32 channel_len
  u32 payload_len
  u64 seq
  u64 ts_ns
  u8  channel[channel_len]
  u8  payload[payload_len]
  u32 crc32c

不变量：frame_size = 28 + channel_len + payload_len
        CRC 覆盖 [frame_size 字段 .. payload 末尾]，长度字段本身也在 CRC 输入里
```

设计稿的 `.mcap` + Zstd + 4096 MB + rotate ❌（U-12）。实现选自有格式的理由写在头注释里：写路径要能纯流式、崩溃只丢用户态缓冲尾部、损坏必须被 CRC 挡住——MCAP 的索引与压缩会把这些性质变成"依赖第三方库的行为"。

---

## 10. 端到端校验（E2E）

**设计稿完全没提这个模块**，但它是"应用层完整性"的唯一落点，且被 `robot_app` 示例当成必需件。

### 10.1 线格式（`e2e.h`）

```text
偏移  0 ..  3   crc       CRC-32C，覆盖 [seq, payload]，即偏移 [4, 12+len)
偏移  4 ..  7   seq       发送侧单调递增的 32 位序号（回绕）
偏移  8 ..  9   data_id   通道标识，用于检出"伪装"（来自错误源）
偏移 10 .. 11   length    载荷长度 0..65535
偏移 12 ..      payload
```

```cpp
namespace keel::e2e {

constexpr size_t kHeaderSize = 12;
constexpr size_t kCrcFieldSize = 4;
constexpr size_t kMaxPayloadSize = 0xFFFF;

struct Header {
    uint32_t crc;
    uint32_t seq;
    uint16_t data_id;
    uint16_t length;
};

inline uint32_t Crc32c(const void* data, size_t len, uint32_t seed = 0);

inline size_t Seal(uint8_t* out, size_t out_cap, const void* payload, size_t len, uint16_t data_id,
                   uint32_t seq);

enum class Verdict { kOk, kBadCrc, kBadDataId, kLost, kDuplicate, kReordered, kTruncated };

inline const char* VerdictName(Verdict v);

class Checker {
public:
    explicit Checker(uint16_t data_id, uint32_t initial_seq = 0);

    Verdict Verify(const void* frame, size_t frame_len, const uint8_t** payload,
                   size_t* payload_len);

    uint32_t expected_seq() const;
};

}
```

`Crc32c` 的 seed 约定：返回值即"上一次调用的结果"，因此 `Crc32c(a||b) == Crc32c(b, len_b, Crc32c(a, len_a))`；`seed = 0` 时就是标准 CRC-32C（`"123456789"` → `0xE3069283`）。查表在编译期生成（`constexpr` 构造 + 两条 `static_assert` 钉住首项）。

### 10.2 判定优先级（这个顺序是刻意的）

1. 长度自洽（`frame_len == 12 + length`）——帧边界都不可信就谈不上别的；
2. `data_id` 身份——**先于** CRC：伪装源要检出的是"这帧不属于本通道"，先验 CRC 会把 `data_id` 位翻转退化成 `kBadCrc`，失去独立信号；
3. CRC 完整性——先于序号：CRC 不过的帧其 `seq` 同样不可信，不能拿它推进状态机；
4. 序号状态机——模 2^32 差值，`kLost` 也重新锚定（否则一次丢帧之后每帧都永远报 `kLost`）。

`payload` 只在 `kOk` 与 `kLost`（帧完整且是新帧）时写出，其余判定一律 `nullptr`/0。

**为什么这不是中间件该做的事**：头注释写得很清楚——链路层 CRC（以太网 FCS、TCP 校验和）看不到篡改、伪装源、丢失、重复、乱序；E2E 库只管这些，超时/死线不归它。这一层刻意留在应用层、按通道选择是否启用。

---

## 11. 网关与服务发现

### 11.1 `Gateway`（实现新增）

`include/keel/gateway.h`。定位是**进程外**边界：DDS/ROS 2 的发现、线程池、分配器与 CVE 面留在网关进程里，核心进程不链接对端实现。

```cpp
class IPeerTransport {
public:
    virtual ~IPeerTransport() = default;

    /// 把一段字节发到对端。返回 false 表示失败（连接断、队列满）。
    virtual bool Send(const std::string& topic, const void* data, size_t len) = 0;

    /// 轮询对端来的一条。返回 false 表示当前没有数据。实现不得阻塞。
    virtual bool Poll(std::string* topic, std::vector<uint8_t>* payload) = 0;

    /// 传输层标识，用于统计与诊断。
    virtual const char* name() const = 0;
};

struct GatewayConfig {
    std::string name;
    std::vector<std::pair<std::string, std::string>> outbound;  // Keel 通道 -> 对端 topic
    std::vector<std::pair<std::string, std::string>> inbound;   // 对端 topic -> Keel 通道
    size_t payload_bytes = 64;
    size_t depth = 8;
    uint64_t budget_ns = 0;
};

struct GatewayStats {
    uint64_t out_frames = 0;
    uint64_t out_dropped = 0;
    uint64_t in_frames = 0;
    uint64_t in_dropped = 0;
    uint64_t overruns = 0;
    uint64_t max_latency_ns = 0;
};

class Gateway {
public:
    Gateway(GatewayConfig cfg, std::unique_ptr<IPeerTransport> transport);

    Gateway(const Gateway&) = delete;
    Gateway& operator=(const Gateway&) = delete;

    bool Start();
    size_t Poll();
    const GatewayStats& stats() const;
    void PrintStats(std::FILE* out = stdout) const;
    bool healthy() const;
};
```

固定帧长是当前实现的硬约束：通道只记 `slot_size`，不记实际长度，所以出方向把整槽 `payload_bytes` 原样交给 transport，入方向短则右补 0、长则丢弃并计 `in_dropped`。头注释也承认了下一步该做什么（per-route 布局下放），这里不假装已经做了。

### 11.2 `disc::Registry`（实现新增）

`include/keel/discovery.h`。解决的问题很具体：`Subscriber::Open` 必须知道 `payload_bytes`/`depth`/`max_subscribers` 才能算段大小并映射；跨进程时这套参数只能人工约定，错配就静默读垃圾。

```cpp
namespace keel::disc {

struct ChannelInfo {
    std::string name;
    size_t payload_bytes = 0;
    size_t depth = 0;
    size_t max_subscribers = 0;
    int delivery = 0;  // 0 = latest, 1 = queue, 2 = drop_oldest
    uint64_t segment_bytes = 0;
    uint64_t publisher_pid = 0;
    uint64_t heartbeat_ns = 0;
    size_t slot_bytes = 0;
    bool header = false;
    bool integrity = false;
    bool hugepage = false;
    int auth = 0;  // 0 = none, 1 = mac32, 2 = mac64；密钥不进发现表
    bool auth_key_id = false;
    bool notify = false;
    bool encrypt = false;  // 密钥不进发现表
};

inline ChannelInfo FromOptions(const keel::ChannelOptions& opts, uint64_t publisher_pid = 0);
inline keel::ChannelOptions ToSubscriberOptions(const ChannelInfo& info);

inline VerifyResult Verify(const ChannelInfo& info);

class Registry {
public:
    static std::unique_ptr<Registry> OpenOrCreate(const std::string& registry_name = "keel.disc",
                                                  size_t max_entries = kDefaultMaxEntries);

    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;
    ~Registry();

    bool Register(const ChannelInfo& info);
    bool Unregister(const std::string& name);
    std::optional<ChannelInfo> Find(const std::string& name) const;
    std::vector<ChannelInfo> List() const;
    void Heartbeat(const std::string& name);
    size_t Reap(uint64_t max_silence_ns);
    size_t size() const;
    size_t capacity() const;
    bool creator() const;
    bool valid() const;
    void Destroy();
};

}
```

- 段内是定长表头 + 定长槽位，槽位按**索引**寻址，不存指针；每槽 `state`（free/reserved/committed + CAS）与 `version`（seqlock）两套机制并存：`state` 保证"只读完整条目"，`version` 防 ABA。
- 崩溃容忍是显式设计：写者死在 `Register` 中段 → 槽位停在 `reserved`，读者跳过，`Reap` 在 `max(kClaimGraceNs=5s, max_silence_ns)` 后回收；死在 `committed` → 心跳停止后回收。
- 析构**不** unlink 段（别的进程还在用），最后一个进程显式 `Destroy()`。
- `Verify` 交叉校验注册表与段头：**段头是权威**，不一致返回 `kStaleRegistry`。
- 注册表版本是 `kRegistryVersion = 3`。表内带 `slot_bytes`、`header`、`integrity`、`auth` 模式、`hugepage`、`notify` 与 `encrypt`。密钥不进表。旧版 `keel.disc` 打不开，升级后要先删掉残留段。`keel-cli ls --shm-dir` 只读该目录里的注册表。

设计稿对应物：无（草案把"类型兼容/QoS 契约"放在加载期，没提运行时发现）。

---

## 12. C ABI

### 12.1 约定 ⚠

`include/keel/capi.h` + `include/keel/capi_runtime.h`。两个头文件都只依赖 `<stddef.h>`/`<stdint.h>`，可被 C 编译器直接包含。

约定（照抄，与设计稿冲突处已标注）：

- 错误码是稳定负整数（`keel_error`），不依赖 `errno`，枚举数值是 ABI 的一部分，"只允许追加，不允许修改或复用"。
- 函数签名和枚举数值只增不改；破坏性变更必须提升 `KEEL_ABI_VERSION`（当前 `1u`）。
- 句柄是不透明类型；`destroy(NULL)` 与重复 `destroy` 同一句柄都是安全的空操作。
- **名字一律 NUL 结尾**（`const char*`），扩展参数用 `keel_channel_options` 的 `struct_size` 兼容锚点。
- 设计稿 §9 的"字符串一律 `const char* + len`，不用 NUL 结尾"**已作废**：实现全部相反（见 [25](25-api-drift.md) S-06）。
- 下面的原型省略了 `KEEL_CAPI_API` 导出修饰（定义见 `capi.h` 顶部），参数表与返回类型逐字未改。

```c
#define KEEL_ABI_VERSION 1u
#define KEEL_MAX_DEPTH 1048576u
#define KEEL_MAX_PAYLOAD_BYTES 1073741824u
#define KEEL_MAX_NAME_BYTES 1024u
#define KEEL_MAX_SUBSCRIBERS 4096u

typedef enum keel_error {
    KEEL_OK = 0,
    KEEL_ERROR_INVALID_ARGUMENT = -1,
    KEEL_ERROR_EMPTY = -2,
    KEEL_ERROR_INVALID_HANDLE = -3,
    KEEL_ERROR_OPEN_FAILED = -4,
    KEEL_ERROR_TOO_LARGE = -5,
    KEEL_ERROR_BUFFER_TOO_SMALL = -6,
    KEEL_ERROR_FULL = -7,
    KEEL_ERROR_TORN = -8,
    KEEL_ERROR_NOT_INITIALIZED = -9,
    KEEL_ERROR_NO_MEMORY = -10,
    KEEL_ERROR_INTERNAL = -11,
    KEEL_ERROR_BUSY = -12
} keel_error;

typedef enum keel_delivery { KEEL_DELIVERY_LATEST = 0, KEEL_DELIVERY_QUEUE = 1 } keel_delivery;
```

### 12.2 数据面（`capi.h`）⚠

```c
typedef struct keel_channel_options {
    size_t struct_size;
    const char* name;
    size_t payload_bytes;
    size_t depth;
    size_t max_subscribers;
    int delivery;  // KEEL_DELIVERY_LATEST / KEEL_DELIVERY_QUEUE / DROP_OLDEST
    uint64_t lease_timeout_ns;
    int header;
    int notify;
    int auth;       // 0 = none, 1 = mac32, 2 = mac64
    int integrity;  // 0 = off, 1 = on
    int encrypt;    // 0/1
    const void* auth_key;
    size_t auth_key_size;
    const void* encrypt_key;
    size_t encrypt_key_size;
} keel_channel_options;

typedef struct keel_stats {
    uint64_t received;
    uint64_t dropped;
    uint64_t torn;
} keel_stats;

typedef struct keel_publisher keel_publisher;
typedef struct keel_subscriber keel_subscriber;

uint32_t keel_abi_version(void);
const char* keel_strerror(int code);
void keel_channel_options_init(keel_channel_options* options);

int keel_publisher_create(const char* name, size_t payload_bytes, size_t depth,
                          int delivery, keel_publisher** out);
int keel_publisher_create_v2(const keel_channel_options* options, keel_publisher** out);
int keel_publish(keel_publisher* publisher, const void* data, size_t len);
int64_t keel_publish_ex(keel_publisher* publisher, const void* data, size_t len);
void keel_publisher_destroy(keel_publisher* publisher);

int keel_subscriber_open(const char* name, size_t payload_bytes, size_t depth,
                         int delivery, keel_subscriber** out);
int keel_subscriber_open_v2(const keel_channel_options* options, keel_subscriber** out);
int keel_subscriber_wait(keel_subscriber* subscriber, uint64_t timeout_ns);
int keel_subscribe(keel_subscriber* subscriber, void* out, size_t out_len, uint64_t* seq);
int keel_subscriber_borrow(keel_subscriber* subscriber, const void** data, size_t* len,
                           uint64_t* seq);
void keel_subscriber_release(keel_subscriber* subscriber);
int keel_subscriber_stats(keel_subscriber* subscriber, keel_stats* out);
void keel_subscriber_destroy(keel_subscriber* subscriber);
```

关键语义：

- `keel_publish_ex` 成功返回**帧序号**（从 0 开始，`int64_t`），失败返回负错误码；`keel_publish` 只有 0/-err。
- `keel_subscribe` 成功返回 `payload_bytes`（定长槽大小），不是"实际写入长度"。
- `keel_subscriber_borrow` 同一订阅者一次只能有一笔未归还借用：重复 borrow 或借出期间 subscribe 返回 `KEEL_ERROR_BUSY`。
- `keel_stats.dropped` 只对 latest 通道有意义（按 seq 间隔算被覆盖跳过的帧）；queue 通道恒 0；torn 单独计。
- 旧调用方的 `struct_size` 若只覆盖到 `lease_timeout_ns` 或 `header`，追加字段按 0 / NULL，行为与追加前一致。`auth` / `encrypt` 打开但缺钥时创建失败。
- `keel_subscriber_wait`：有未读帧或被唤醒返回 `KEEL_OK`；超时仍无数据返回 `KEEL_ERROR_EMPTY`。`timeout_ns == 0` 只探测一次。

### 12.3 运行时面（`capi_runtime.h`）⚠

```c
typedef struct keel_scheduler keel_scheduler;
typedef int (*keel_step_fn)(void* user);

typedef struct keel_scheduler_stats {
    size_t struct_size;  // [in] 调用方填入 sizeof(keel_scheduler_stats)
    uint64_t steps;
    uint64_t overruns;
    uint64_t max_step_ns;
    uint64_t total_step_ns;
    int core_actual;
} keel_scheduler_stats;

int keel_scheduler_create(size_t count, keel_scheduler** out);
int keel_scheduler_configure(keel_scheduler* scheduler, size_t index, const char* name,
                             double rate_hz, int core, int priority, uint64_t budget_ns);
int keel_scheduler_set_component(keel_scheduler* scheduler, size_t index, keel_step_fn fn,
                                 void* user);
int keel_scheduler_start(keel_scheduler* scheduler);
int keel_scheduler_stop(keel_scheduler* scheduler);
int keel_scheduler_get_stats(keel_scheduler* scheduler, size_t index,
                             keel_scheduler_stats* out);
int keel_scheduler_running(keel_scheduler* scheduler);
int keel_scheduler_last_error(keel_scheduler* scheduler);
void keel_scheduler_destroy(keel_scheduler* scheduler);

typedef struct keel_watchdog keel_watchdog;

int keel_watchdog_create(size_t count, uint64_t timeout_ns, uint32_t fatal_after,
                         keel_watchdog** out);
int keel_watchdog_set_name(keel_watchdog* watchdog, size_t index, const char* name);
int keel_watchdog_beat(keel_watchdog* watchdog, size_t index);
int keel_watchdog_check(keel_watchdog* watchdog);
int keel_watchdog_state(keel_watchdog* watchdog, size_t index);
int keel_watchdog_any_fatal(keel_watchdog* watchdog);
void keel_watchdog_destroy(keel_watchdog* watchdog);

typedef struct keel_metrics keel_metrics;

int keel_metrics_create(keel_metrics** out);
int keel_metrics_counter_add(keel_metrics* metrics, const char* name, uint64_t delta);
int keel_metrics_histogram_record(keel_metrics* metrics, const char* name, uint64_t ns);
int keel_metrics_export_json(keel_metrics* metrics, char* buf, size_t buf_len, size_t* out_len);
void keel_metrics_destroy(keel_metrics* metrics);
```

- 回调约定：每个下标的回调在它自己的调度线程里**串行**调用，不同下标可能并发；返回 0 请求停止整个调度器；回调内**不得**调用 `start`/`stop`/`destroy`/`configure`/`set_component`（死锁）。
- 回调里抛出的 C++ 异常不穿过 C 边界：边界处捕获，记 `KEEL_ERROR_INTERNAL`（`std::bad_alloc` 记 `KEEL_ERROR_NO_MEMORY`）并请求停止。
- `keel_watchdog_beat` 严格说**不是无锁路径**：C 层每次调用要先查一次句柄注册表（一次 `shared_mutex` 读锁）。要求完全无锁的 RT 线程应直接用 C++ 接口。
- 指标：C 层用一把互斥锁串行化所有 metrics 调用，适合低频/单线程；高频采集请用 C++ 接口把 `Counter&`/`Histogram&` 缓存到热路径。

### 12.4 参数与配置（`capi_param.h`，快照后新增）

```c
typedef struct keel_paramset keel_paramset;

int keel_paramset_create(const char* name, keel_paramset** out);
int keel_paramset_declare(keel_paramset* set, const char* key, double default_value);
int keel_paramset_get(keel_paramset* set, const char* key, double fallback, double* out);
int keel_paramset_contains(keel_paramset* set, const char* key);
int keel_paramset_begin(keel_paramset* set, uint64_t* txn_id);
int keel_paramset_txn_set(uint64_t txn_id, const char* key, double value);
int keel_paramset_txn_commit(uint64_t txn_id);
int keel_paramset_txn_abort(uint64_t txn_id);
int keel_paramset_txn_error(uint64_t txn_id, char* errbuf, size_t errbuf_len);
uint64_t keel_paramset_version(keel_paramset* set);
void keel_paramset_destroy(keel_paramset* set);

int keel_config_parse(const char* text, char* errbuf, size_t errbuf_len);
```

设计稿对应物：`keel_param_get_double(keel_ctx* ctx, const char* name, double* out)`。能力对上了（读/写/版本），形态不同：设计是"从上下文取一个参数"，实现是"独立参数集句柄 + 事务 ID"；`keel_config_parse` 则是把 §5.1 的文本配置暴露给 C 调用方。

设计稿对应物：`keel_ctx`/`keel_component`/`keel_loan`/`keel_ctx_get`/`keel_ctx_loan`/`keel_loan_commit`/`keel_loan_abort`/`keel_now_ns` ❌（U-05）。C ABI 存在，但暴露的是**库面**（通道/调度/看门狗/指标/参数），不是设计稿的应用面（组件上下文/loan）。

---

## 13. 错误模型（实际）

设计稿 §10 是一张 7 类 `Status` 的表。实现里没有统一状态类型，同一件事在不同层有不同的表达。这张表就是迁移指南：

| 场景 | 实际返回 | 设计稿分类 | 差异 |
|---|---|---|---|
| 本轮无新数据 | `dp::ReadStatus::kEmpty` / `KEEL_ERROR_EMPTY` | `Skip`（非错误） | ✅ C++ 侧是状态不是错误；⚠ C 侧用了负错误码表达"非错误" |
| 环满 / 池耗尽 | `dp::PublishStatus::kFull` / `KEEL_ERROR_FULL` | `ResourceExhausted` | ⚠ 名字不同；实现多一个 `kPayloadTooLarge` |
| 载荷超限 | `dp::PublishStatus::kPayloadTooLarge` / `KEEL_ERROR_TOO_LARGE` | 无对应分类 | 实现新增（部署期错误，不该在运行期出现） |
| 读到被覆盖的帧 | `dp::ReadStatus::kTorn` / `KEEL_ERROR_TORN` / `keel_stats.torn` | 无对应分类（最接近 `InvalidInput`） | 实现新增（latest 语义的必然产物） |
| 输出缓冲太小 | `dp::ReadStatus::kTooSmall` / `KEEL_ERROR_BUFFER_TOO_SMALL` | 无对应分类 | 实现新增 |
| 句柄/段未初始化 | `dp::ReadStatus::kNotInitialized` / `KEEL_ERROR_NOT_INITIALIZED` | 无对应分类 | 实现新增 |
| 组件主动中止本轮 | 无（`Step()` 返回 `false` 是"停止执行器"，不是"丢弃本轮"） | `Aborted` | ❌ U-04 |
| 服务超时 | `ContextCallResult::Status::kTimeout`（`ctx.Call`）/ `CallStatus::kTimeout`（裸 `ServiceClient`） | `Timeout` | ⚠ 能力已有；`ctx.Call` 的接口名/签名与设计稿不同（见 §14 U-17） |
| 对端进程消失 | 无运行期检测；`disc::Reap` 只回收注册表条目 | `Unavailable` | ⚠ 只有发现层的心跳回收 |
| 应用内部错误 | C ABI：`KEEL_ERROR_INTERNAL`（仅表示回调抛异常）；C++：无 | `Internal` | ⚠ 只在 C 边界有 |
| 参数非法 | `Transaction::Commit()` 返回 `false` + `error()` 字符串 | 无对应分类 | 实现新增（控制面，不是数据面） |
| 部署图非法 | `deploy::Diagnostic{level, code, message}`，稳定 code 见 §5.4 | 无对应分类 | 实现新增（加载期） |

设计稿那句"原则"仍然成立且被实现强化：

> `Process` 不因"环境不好"而失败——无数据返回 `Skip`，资源紧张返回 `ResourceExhausted` 并让中间件决定策略。应用只对**自己的逻辑错误**负责。

实现把它拆成了具体的枚举值，并且做到了一件设计稿没写的事：**"损坏"和"没有数据"是不同状态**（`kTorn` vs `kEmpty`），不会混成一个 `bool`。

---

## 14. 尚未实现（代码里没有的接口）

下面仍是设计稿原名与现在代码的对照。2026-12-17 之后，18 行里完全没有接口的剩 3 条（U-01、U-10、U-18）。编号与 [25](25-api-drift.md) §2.3 的历史清单一致；U-05/U-15 的关闭记录见 §14.1。

这些接口没有"所在文件"可标（文件本身就不存在）；右列给的是最接近的**已实现**接口，其签名与所在文件见正文对应小节（例如 `ChannelOptions` 在 `include/keel/channel.h`，§3.1）。

> **2026-12-17**：下表按代码重算。18 行里仍完全没有对应接口的是 **3** 条（U-01 总头、U-10 带原因的健康事件、U-18 Rust）。其余 15 条能力已经落地，但名字或范围与设计稿不同，所以留在本表、标 ⚠，不把它们算成"代码里没有"。旧的「8 / 16 / 18 未重算」不再沿用。全库 C/M/U 的另一套分类仍以 [25](25-api-drift.md) 的 2026-12-15 审计为历史记录，本轮不改那篇。

| 编号 | 设计稿中的接口 | 状态与最近替代物 |
|---|---|---|
| U-01 | `#include <keel/keel.h>` | ❌ 无总头文件；按模块 include |
| U-02 | `KEEL_REGISTER_COMPONENT(ObstacleFusion)` | ⚠ `config_api.h` 的宏包一层 `keel_runtime_register`。一个插件一个组件。`tests/gap_a_test.cc` 不覆盖宏本身 |
| U-03 | `Qos::Sensor()` / `Derived()` / `Control()` / `TransientLocal()` | ⚠ 四个预设在 `qos.h`。`ChannelSpec::has_qos` 经 `ToChannelParams` 装配；reliable 得到 `kQueue`。deadline 只上报。见 `tests/gap_b_test.cc` |
| U-04 | `Status` / `Result<T>` / `keel::Ok()` / `Status::Skip()` / `ResourceExhausted()` / `Aborted()` / `NotFound()` | ⚠ 新 API 用 `status.h` 的 `Status` / `Result<T>`。旧的 `ReadStatus` / `ContextCallResult` 不改名 |
| U-06 | `keel::Header` / `Header::Inherit()` / `t_acquire` / `Clock` / `SimClock` / `clock_id` / `Millis` | ⚠ 可选 24 字节消息头（默认关）、`SimClock`、`Millis`。没有 `Header::Inherit`。时钟不确定时 LET 拒发。见 `tests/gap_b_test.cc` |
| U-07 | `keel::Config&` 上的 `Input<T>()` / `Output<T>()` / `Param()` / `DeclareLatencyBudget()` | ⚠ `config_api.h`：`Input<T>` / `Output<T>` / `Param` / `DeclareLatencyBudget`。文本解析器仍叫 `keel::config` |
| U-08 | `.Range(0.5, 10.0)` / `.ReadOnly()` / `.Required()` / `.Describe()` / `.HotReload()` | ⚠ `ParamAttr` 有范围、只读、必填、描述。没有 `HotReload` 和枚举。见 `tests/gap_a_test.cc` |
| U-09 | 跨节点参数两阶段提交 | ⚠ 同机 `CommitParams`（`param_2pc.h`）：校验不过或超时则都不提交。没有多机共识 |
| U-10 | `ctx.ReportHealth(Health::Degraded("..."))` / `cfg.SubscribeHealth()` | ❌ `Watchdog` 只按心跳超时推断状态（§8.1） |
| U-11 | `Gauge`（`ctx.Gauge(name).Set(n)`） | ⚠ **能力已兑现**：`metrics.h` 的 `Gauge`（`Set` / `Add` / `value`）+ `ComponentContext::Gauge(name)`（注册名自动加 `"<组件名>."` 前缀），`ctx->Gauge(name).Set(n)` 能编译（`ctx` 是 `ComponentContext*`）；`Registry::ToJson()` 多出的 `"gauges"` 键**只在注册过 Gauge 时出现**（没用 Gauge 的应用导出逐字节不变）。差异只剩宿主是 `ComponentContext` 而不是设计稿的 `Context` 上帝对象。见 §8.2、[27](27-context.md) |
| U-12 | 录制 `.channels` / `.compression=Zstd` / `.max_size_mb` / `.rotate` / `.mcap` | ⚠ `Recorder` 有 `max_bytes`（拒绝而非轮转），无通道选择、无压缩（§9.1） |
| U-13 | `.kidl` 语法 / `keel-gen` / `--check-compat` | ⚠ `keel-gen --check-compat` 只允许尾部追加，`--reflect` 写出字段偏移。有界 `string<N>` / `sequence` / `enum` / `optional` 在 `cdr.h`。没有 Rust 生成。规则见 `include/keel/layout_compat.h`，`tests/gap_b_test.cc` |
| U-14 | `.kgraph.yaml` / `.kdep.yaml` / `profiles` / `executors` / `cores` / `transport` / `memory.pool` / `watchdog` | ⚠ `transport: shm\|udp` 与 `watchdog` 已进图。`quic` 在未打开 `KEEL_WITH_NGTCP2` 时加载期报「未构建」。`memory.pool.chunk_sizes` 仍拒绝。见 `tests/gap_a_test.cc`、`tests/gap_c_test.cc` |
| U-16 | `cfg.DeclareLatencyBudget()` 与全局预算可行性校验 | ⚠ `ScheduleConfig::budget_ns` 只做单步超期计数（§4.3） |
| U-17 | `keel::Service<Req,Rep>` / `KEEL_REGISTER_SERVICE` / `ctx.Call(req, &rep, timeout)` | ⚠ `ctx.Call` 已存在，但签名是部署图驱动的 `ctx.Call(service, request, request_bytes, response, response_capacity, timeout_ns)`（[27 §2.5](27-context.md#25-服务调用ctxcall2026-12-16)）；`Service<Req,Rep>` 模板与 `KEEL_REGISTER_SERVICE` 仍不存在。`service.h` 用通道对 + 命名信号量实现同步 RPC（`ServiceClient::Call`，裸接口的 `timeout_ns` 默认 100 ms；`ctx.Call` 不隐藏默认值），见 §19 |
| U-18 | Rust 绑定（`use keel::{...}`、`keel::register!`） | ⚠ `bindings/rust` 只包 `capi.cc` 已导出的运行时调用，不生成 IDL，也没有 `keel::register!`。`proto/keel-dp/` 仍是独立原型 |
| U-19 | `keel` CLI（run/validate/graph/list/echo/hz/latency/param/health/rec/replay/bench/analyze/trace）+ `--output json` | ⚠ `tools/keel.cc` 提供 validate / list / echo / hz / latency / param / health / trace / rec。`rec --mcap` 在没有 libmcap 时失败，KEELREC 仍可用。run 仍是 `keel-run`，analyze 仍是 `keel-cli`。见 `tests/gap_g_test.cc` |
| U-20 | `keel::Millis(15)` | ⚠ `config_api.h` 的 `keel::Millis` 做纳秒换算。见 `tests/gap_b_test.cc` |

### 14.1 已从本表移出（2026-12-15 傍晚）

| 编号 | 设计稿中的接口 | 现状 |
|---|---|---|
| U-05 | `keel::Context` 与 `ctx.Get()` / `Loan()` / `ShouldAbort()` / `Call()` / `ReportHealth()` / `Counter()` / `Histogram()` / `Gauge()` | ⚠ **接口名已全部落地，只剩 `keel::Config` 容器**：`context.h` 的 `ComponentContext` 已提供 `Get<T>`（`BorrowFrame`）/ `Loan`（`ChannelLoan`）/ `ShouldAbort` / `Call`（`CallEx`，`ServiceSpec` 落地后 2026-12-16 接线，[27 §2.5](27-context.md#25-服务调用ctxcall2026-12-16)）/ `ReportHealth` / `Counter` / `Gauge` / `Histogram`（外加 `Publish`/`Subscribe`/`Params`/`NowNs`/`LastError`/`AccessErrors`）；类型化端口由 `ports.h` 的 `InputPort<T>`/`OutputPort<T>` 提供（[27](27-context.md) §4.5），**不是**设计稿的 `Configure(Config&)` 形态。仍缺 `keel::Config`（参数 + 端口 + QoS 的声明式容器）。定位仍是**部署绑定器**，不是设计稿的"上下文上帝对象" |
| U-15 | `degradations` 降级链与 Supervisor 的 `set_param`/`switch_input`/`activate` | ⚠ 机制、YAML 与三条内置动作都在。`supervisor_actions.h` 注册 `set_param:` / `switch_input:` / `activate:`。会进入的级别缺规则时 `Validate` 拒绝。见 `tests/gap_a_test.cc` |

仍完全没有的是总头文件（U-01）和带原因字符串的健康事件（U-10）。Rust 只有 `bindings/rust` 对 C ABI 的包装，没有 `keel::register!`（U-18）。消息头默认关闭，QoS 的 deadline 只上报，参数两阶段提交只在同一台机器上，`memory.pool.chunk_sizes` 继续拒绝。这些边界由 `tests/gap_a_test.cc` 到 `tests/gap_g_test.cc` 覆盖。

---

## 15. 实现新增（草案未提的接口）

这 23 项在设计稿里一个字都没有（或只有一句愿景），但已经是实现的公开面。详细签名见对应小节；N-16..N-23 是快照之后新增的模块，摘要见 [§19](#19-快照后新增的模块)。

| 编号 | 接口 | 位置 | 为什么重要 |
|---|---|---|---|
| N-01 | `Subscriber::Borrow` / `Release` | §3.6 | 读侧零拷贝路径；写侧另有 `LoanSlot`（§3.7） |
| N-02 | `Publisher::PublishEx` | §3.2 | 区分环满与载荷超限，生产者处置不同 |
| N-03 | `published()` / `subscribers()` / `valid()` / `id()` | §3.2、§3.3 | 统计与排障入口；`Gateway` 的统计闭合依赖它 |
| N-04 | `dp::Ring` + `Ring::Inspect` | §3.4 | 跨进程布局握手的权威来源（段头） |
| N-05 | `Scheduler` + `ScheduleConfig` + `Stats` | §4.3 | 唯一的多线程执行路径；绑核/预算都在这 |
| N-06 | `LetExecutor` / `LetComponent` / `LetContext` | §4.5 | LET 的唯一落地形态，含 `depth_min` 加载期校验 |
| N-07 | `ParamSet` 双缓冲 + pin | §7 | 无锁参数读；设计稿只给了外观 |
| N-08 | `Watchdog` + `HealthRecord` | §8.1 | 心跳→降级→致命，带 `max_gap_ns` 取证 |
| N-09 | `Counter` / `Histogram` / `Registry` | §8.2 | 定点分桶直方图（误差可证明）+ JSON 导出 |
| N-10 | `e2e::Seal` / `Checker` / `Crc32c` | §10 | 应用层完整性；设计稿完全没提 |
| N-11 | `Player::SeekTime` / `SetChannelFilter` | §9.2 | 按时间戳定位回放、按通道过滤 |
| N-12 | `Gateway` / `IPeerTransport` / `GatewayStats` | §11.1 | DDS/ROS 2 桥接的唯一接缝，进程外 |
| N-13 | `disc::Registry` / `Verify` / `FromOptions` | §11.2 | 订阅端只需要通道名，不用人工传布局 |
| N-14 | `config::Parse` / `ParseFile` / `Serialize` | §5.1、§5.2 | 加载期第一道门 + 规范序列化 |
| N-15 | `pal::MonotonicNs` / `RealtimeNs` / `ClockMonitor` | §3.9 | 两条时间轴分离 + 时钟跳变/停滞监控；设计稿只有 `keel_now_ns` |
| N-16 | `Qos` / `CheckCompatibility` / `ToChannelParams` | §19 | QoS 语义（可靠性/持久性/历史）第一次有了显式表达与两端兼容性检查 |
| N-17 | `ServiceServer` / `ServiceClient::Call` | §19 | 通道化的同步 RPC，显式超时与迟到响应丢弃；设计稿的 `Service<Req,Rep>` 仍缺 |
| N-18 | `keel_paramset_*` / `keel_config_parse` | §19 | 参数与配置的 C ABI；设计稿只给了 `keel_param_get_double` |
| N-19 | `ResourceBudget` / `Compute` / `Check` | §19 | 从部署图算内存/CPU 预算并在启动前校验，替代"拍脑袋定池子" |
| N-20 | `fault::Injector` / `Preset` | §19 | 丢帧/重复/乱序/翻位/延迟的可复现故障注入 |
| N-21 | `Merger` / `MergerOptions` | §19 | 多路按时间戳配对合成一路（多传感器时间对齐） |
| N-22 | `pal::RtConfig` / `LockProcessMemory` / `SetCurrentThreadName` | §19 | 绑核/优先级/mlock/线程名/高分辨率定时器的可复用封装 |
| N-23 | `BuildSchedule` / `Schedule` / `GraphRunner` | §19 | 组件依赖图 → 相位调度；补上 Executor/Scheduler 都没有的"谁先谁后"（专文 [28](28-graph.md)） |

---

## 16. 典型用法与反模式（按实际代码）

### 16.1 推荐

| 场景 | 写法 |
|---|---|
| 传感器到感知 | `Delivery::kLatest` + `depth` 小（1~2），慢读者跳帧是有意设计 |
| 控制指令 | `Delivery::kQueue` + `depth` 小，环满即 `kFull`，让生产者显式退让 |
| 一帧不丢的管线 | `kQueue` + 足够 `depth` 吸收下游停顿；`ReadNext` 排空积压 |
| 大帧（1 MB 以上） | 读侧 `Borrow()`；写侧 `LoanSlot` + `Commit`（1 MB 快 738×）。小帧（≤1 KB）仍用 `Publish`，`Loan` 的固定开销反而慢 6×（[26](26-loan.md)） |
| 需要并行 | `Scheduler`，一个 `ScheduleConfig` 对一条线程；不要在组件内自己开线程 |
| 逐比特可复现 | `LetExecutor`：读冻结 + 输出延迟到 `t+L` 生效；输入必须 `kQueue` 且 `history >= depth_min` |
| 热更新参数 | `ParamSet::Transaction` 整体提交；跨字段一致用 `Snapshot` |
| 保完整性 | 每帧 `e2e::Seal` + `Checker`；`payload_bytes` 取 `12 + sizeof(T)` |
| 配置错误 | 走 `config::ParseFile` + `deploy::Validate` + `HasError` 拒绝启动 |

### 16.2 反模式（以及实现能不能检测）

设计稿 §12.2 给了一张反模式表并声称"加载期告警，CI 可升级为错误"。**实际检测能力如下，不要假设有保护**：

| 反模式 | 后果 | 当前能检测吗 |
|---|---|---|
| `Step()` 里 `new` / `malloc` | 运行期不可预测延迟 | ❌ 无编译期拦截（无 `-fno-exceptions` 之外的 safety profile），无运行期计数 |
| `Step()` 里 `sleep` / 阻塞等锁 | 直接吃满 deadline | ✅ `Watchdog` 能抓到（`max_gap_ns` + 连续超期）；`Scheduler::overruns` 计数 |
| 组件内创建线程 | 绕过调度器，无法分析 | ❌ 无线程数校验 |
| `depth` 开很大应对慢订阅者 | 延迟累积且不报错 | ❌ `deploy::Validate` 没有 `depth > 8` 告警 |
| 驱动层用 `now()` 打时间戳 | 多传感器无法对齐 | ❌ 无 `t_acquire` 约束（消息头本身不存在） |
| 跨进程传 `std::vector` | 隐式深拷贝 | ⚠ `idl::IsZeroCopySafe` 能在静态断言处拦住（要求 trivially copyable），但通道层只搬字节，拦不住手写 `memcpy(std::vector.data())` |
| 在 `Configure` 之外改参数 | 状态不一致 | ❌ 无 `HotReload` 概念；任何线程持有 `Transaction` 都能提交 |
| 同一通道两端布局参数抄错 | 静默读垃圾 | ✅ 段头比对拒绝；`disc::Verify` 还能交叉校验注册表 |

---

## 17. 待评审分歧点：代码已经替我们做的选择

设计稿 §13 列了 6 个待拍板的取舍。实现（ knowingly 或 not）已经各选了一边，记录在此，避免"文档说待定、代码已定"。

| # | 分歧 | 设计稿建议 | 代码事实 | 结论 |
|---|---|---|---|---|
| Q1 | 数据获取风格 | 指针（`ctx.Get` 返回 `const T*`） | 两种并存：`Read(out, len)` 拷贝式 + `Borrow(&ptr, &len)` 指针式；写侧另有 `LoanSlot` 返回可写指针 | 事实上是 A；`ctx.Get` 不存在，指针出现在读侧 `Borrow` 与写侧 `Loan` 两条路径上 |
| Q2 | `Process` 触发语义 | 中间件决定（数据到/周期到） | `Executor`/`Scheduler` 都是**周期**触发；没有数据触发 | 事实是 A 的一半：只有周期，没有数据触发 |
| Q3 | 异常 | 普通 profile 允许但禁跨边界；safety 禁用 | 普通路径不抛；`scheduler.h` 自己 `try/catch` 兜线程创建；**没有** `-fno-exceptions` 构建剖面 | 事实是 B 的保守版；A 未验证，也没有构建目标证明能过 |
| Q4 | Rust 与 C++ 同进程 | 是 | `bindings/rust` 链接 `keel_c`。没有 IDL 生成，没有 `keel::register!`。`proto/keel-dp` 仍是独立原型 | 只包现有 C ABI |
| Q5 | 兼容 flatbuffers schema | 否，但布局规则对齐 | 手写 C++ 布局 + FNV 哈希；没有 offset 表，与 flatbuffers 无任何对齐关系 | 事实是"否，且未对齐" |
| Q6 | `std::vector` 友好封装 | 显式命名 `CopyTo()`，绝不隐式 | `Read(out, len)` 就是一次隐式拷贝，没有 `CopyTo` 这个名字 | 事实与建议**相反**：拷贝存在且未显式命名 |

Q3、Q5、Q6 建议提回评审：不是"实现没跟上"，而是"实现选了另一边，但文档没记录"。这正是 [25 §6](25-api-drift.md) 说的"缺决策记录"。

---

## 18. 与设计稿的自相矛盾（摘要）

设计稿自身有 10 处前后冲突，逐条分析在 [25 §3](25-api-drift.md)。这里只列一句话摘要，方便引用：

| # | 矛盾 |
|---|---|
| S-01 | `t_acquire`（§2.1）与 `t_capture`（§4.1）混用同一字段 |
| S-02 | §2.1"写入即发布"与同节 `return loan.Commit()` 冲突 |
| S-03 | §1"其余同步，回调会让确定性分析变复杂"与 §7 的 `SubscribeHealth` 回调冲突 |
| S-04 | `ctx.Loan(out_, pc->points.size())` 传容量，与 §3.2"定长内联、偏移固定"冲突 |
| S-05 | `ctx.Call(map_srv_, ...)` 的 `map_srv_` 全文没有获取途径 |
| S-06 | §9"字符串一律 `const char* + len`"与同节 `keel_param_get_double(..., const char* name, ...)` 冲突 |
| S-07 | §9"所有返回值用 `keel_status`"与同节 `void keel_loan_abort` 冲突 |
| S-08 | 图里 `fusion/lidar.front`（层级名）与代码/录制列表的 `lidar.front`（扁平名）冲突 |
| S-09 | `[fixed, max=2_000_000]` 的 `PointXYZI`（32 MB）装不进 §2.3 声明的 4 MB 最大 chunk |
| S-10 | §12.1 提到的 `Processor` 类型全文未定义，也没有"挂到某个 executor"的 API |

---

## 19. 快照后新增的模块

§1–§18 的逐条对照以 **2026-12-15 15:50** 的 `include/keel/` 为快照（21 个头文件）。此后新增的头文件与工具**不改变** 42 条设计账本的分类（账本问的是设计稿里那些接口名在不在），但必须登记，否则读者会以为 `Qos`、服务、参数 C ABI、`Context`、`Supervisor`、CDR 与组件图调度根本不存在。公开头个数以 `bash scripts/check_headers.sh` 为准；下文表格不是完整清单。v0.1.0 新增 `aead.h`（ChaCha20-Poly1305）。

| 文件 | 提供什么 | 与设计稿的关系 |
|---|---|---|
| `qos.h` | `Reliability`/`Durability`/`History` 三个枚举、`Qos` 结构、`Incompatibility`、`CheckCompatibility(offered, requested)`、`ToString`、`ChannelParams`、`ToChannelParams`、`kKeepAllDepth` | 把设计稿 §2.1 的 **QoS 语义**（best_effort/reliable、transient_local、keep_last 深度）做成了数据 + 兼容性检查；**不是** `Qos::Sensor()` 这类预设工厂（U-03 仍成立） |
| `service.h` | `ServiceOptions`、`ServiceServer::Create/Poll/clients`、`ServiceClient::Open/Call/CallEx`、`CallStatus`/`CallResult`、`kCall*` 错误码；请求/响应各一条通道 + 命名信号量 | 实现了设计稿 §5 的**同步 RPC 能力**（超时、correlation id、迟到响应丢弃），但**没有** `Service<Req,Rep>` 模板、`KEEL_REGISTER_SERVICE`；`ctx.Call` 已在 `context.h` 接线（2026-12-16），U-17 只剩前两个接口名 |
| `capi_param.h` | `keel_paramset_create/declare/get/contains/begin/txn_set/txn_commit/txn_abort/txn_error/version/destroy`、`keel_config_parse` | 设计稿 §9 的 `keel_param_get_double` 以"参数集句柄 + 事务"形态落地，见 §12.4 |
| `budget.h` | `ResourceBudget`/`ChannelCost`/`ProcessCost`、`Compute(const deploy::GraphSpec&)`、`Check(budget, memory_limit_bytes, ...)` | 核算**内存/CPU** 预算（段大小、载荷、读者页），不是设计稿的**延迟**预算（U-16 仍成立） |
| `fault.h` | `FaultKind`/`FaultSpec`/`Injector`/`Preset(name)`：丢帧、重复、乱序、翻位、发布失败、延迟注入 | 设计稿 §12.2 只列了反模式，没有故障注入 API；属实现新增 |
| `merger.h` | `MergerOptions`、`Merger::Create/AddInput/Poll`、`Stats{merged, unpaired, skipped}`：多路按时间戳配对合并成一路 | 设计稿没有；属实现新增（多传感器时间对齐）。YAML `merge_from` 由运行期装配 |
| `aead.h` | ChaCha20-Poly1305：`Seal` / `Open`，Channel `encrypt` 与 UDP 中继共用 | 设计稿没有；属实现新增。核心不链接 OpenSSL |
| `pal/rt.h` | `RtConfig`/`RtStatus`、`LockProcessMemory`、`LockMemoryRange`、`SetCurrentThreadName`、`EnableHighResolutionTimers`、`IsCurrentThreadOnCore` | 把 `scheduler.h` 里"尽力绑核/提优先级"做成可复用 PAL，并补 `mlock`/线程名/定时器分辨率 |
| `test/leak.h` | 堆/句柄/段泄漏探针（`TakeHeapMark`/`MeasureSince`/`WatchSegment`/`OpenSegmentCount`） | 测试基础设施，不是产品 API |
| `context.h` | `Context::Build/For/Params/service_server`、`ComponentContext{Publish,Subscribe,Call,Loan,Get<T>,ReportHealth,Counter,Gauge,Histogram,ShouldAbort,Params,NowNs,ComponentName,LastError,AccessErrors}`、`PortAccess`、`ChannelOptionsFrom`/`ServiceOptionsFrom`、`ContextCallResult`、`ContextError` 段 | **部分实现**设计稿 §2 的 `Context`（U-05）：部署图到通道/服务的绑定、Build 期校验，外加 `Call`/`Get<T>`/`Loan`/`ShouldAbort`/`ReportHealth`/`Counter`/`Gauge`/`Histogram`；仍没有 `Config`；见 [27](27-context.md) |
| `supervisor.h` | `Level`、`DegradationRule`、`Supervisor::Report/Tick/ConfirmRecovery/Retry/OnAction/SetLevelCallback`、`Stats`；配置层在 `supervisor_config.h`（`Rule`/`Build`/`ActionTable`） | 实现设计稿 §2.3 降级链的**机制**（U-15），规则可由 C++ 构造参数、`degradation` 块（`supervisor_config.h`）或 YAML 的 `degradations:`（[40 §5.6](40-yaml.md)）给出；动作是回调而非内置 `set_param`/`switch_input`/`activate`；配置层由 `tests/supervisor_config_test.cc` 覆盖（`keel_add_test(supervisor_config_test)`，逐条拒绝理由各一个用例）；见 [29](29-supervisor.md) |
| `cdr.h` | `Encoding`、`Encode`/`Decode`、`EncodeEncapsulated`/`DecodeEncapsulated`、`Codec::Compile`、`RegisterType` | 实现设计稿 §3 的 **CDR 跨机编码**（U-13 的一部分）；`.kidl` 解析与生成器在 `tools/keel_gen.cc`（构建目标 `keel-gen`，由 `tests/kidl_test.sh` 驱动），只剩 `--check-compat` 与 `--reflect` 没做；见 [32](32-cdr.md)、[55](55-kidl.md) |
| `graph.h` | `NodeSpec`、`GraphOptions`、`BuildSchedule`、`Schedule{phases,depth,order,gates,base_period_ns}`、`GraphRunner`、`GateWaitFn` | 设计稿没有；补 Executor/Scheduler 都缺的"谁必须在谁之前"（N-23）；见 [28](28-graph.md) |

`channel.h` 里另有发布侧零拷贝 `Publisher::LoanSlot/Commit/Discard` 与 `Loan`（M-04，见 §3.7 与 [26](26-loan.md)），它不是新文件，但能力是快照后补上的。

同时出现的工具：`tools/keel_gen.cc`（`keel-gen`：解析 `.kidl` → C++ 类型 + 通道 + 图 + manifest，**构建目标 `keel-gen`**；由 `tests/kidl_test.sh` 端到端驱动，见 [55](55-kidl.md)）、`tools/gen_idl.cc`（更早的更简版：从极简 schema 生成 C++ 结构体 + 字段描述表；由 `tests/gen_idl_test.sh` 驱动）、`tools/keel_cli.cc`（**已有构建目标 `keel-cli`**，`doctor`/`top`/`ls`/`gc`/`analyze`/`graph` 6 条命令，前 4 类只读命令支持 `--json`）、`tools/graph_export.cc`（单文件工具，仍无 CMake 目标；其 `graph_render.h` 被 `keel-cli graph` 复用）、`tools/gen_api_docs.py`（生成 API 参考，产物未入库）。

两点必须说明：

1. 这 12 个文件中有多个在本文写作期间仍在被并行修改（`service.h`、`context.h`、`supervisor.h`、`cdr.h`、`graph.h`），签名与行号可能已变。以头文件为准，不要引用本文的转述。
2. `qos.h`/`service.h`/`capi_param.h`/`context.h`/`supervisor.h`/`cdr.h` 让设计稿 §2/§2.3/§3/§5/§6 的**能力**从"没有"变成"以另一种形态有"。§14 的 U-03/U-05/U-13/U-15/U-17 只对**接口名**成立；引用时不要再说"服务/参数/上下文/降级/CDR 完全没实现"。

> 本轮已把 U-05/U-15 从 §14 移入 §14.1（部分/机制实现），并在 §0.3 的差异索引中登记；§19 仍未并入 §3–§12 正文。**2026-12-15 晚**又补齐了 U-05 的 `Get/Loan/ShouldAbort/ReportHealth/Counter/Gauge/Histogram`、兑现了 U-11 与 U-13 的能力，但这次**只改行内状态、没有移动行、没有重算 8/16/18**（见 §14 的复核注）。下一轮对齐应做这次合并，并按同一口径重算统计：设计账本是否要把"能力已实现但接口名不同"从 U 改判为 M。
