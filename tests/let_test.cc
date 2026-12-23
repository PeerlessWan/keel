// LET 执行器测试：输入冻结、输出延迟生效、逐比特决定性、超期、深度校验。
//
// 判据：
//   1. 100 Hz × 500 ms：ticks == 50，outputs_deferred == ticks，overruns == 0，
//      每条输出的逻辑生效时刻严格等于 t + L
//   2. 决定性 A：同一输入序列跑两遍（不注入延迟），输出逐字节相同
//   3. 决定性 B：第二遍注入 0~3L 随机 Compute 延迟，输出仍逐字节相同 ← 核心用例
//   4. 超期：Compute 睡 2L → overruns > 0，但 ticks 与输出序列仍然完整
//   5. 深度校验：history < depth_min → AddInput 返回 false，error 含 depth_min 与具体数字
//   6. 输入冻结：Compute 期间往输入通道写新帧，本 tick 读到的仍是 tick 开始的快照，
//      下一 tick 才看到新帧
//   7. 反例（第 3 条为什么不是空转）：同一个组件换到 immediate 语义的上下文
//      （Input() 读"当下最新帧"），同样的延迟注入会让输出序列发生变化。
//      即：LET 版本逐比特相同，immediate 版本不同 —— 决定性来自 LET 语义本身。
//
// 测试里的"睡眠"一律忙等：内核唤醒延迟会把亚毫秒级 sleep 拉长，注入的延迟就
// 不再是"Compute 多花了 N ns"，掩盖真正要测的东西（见 scheduler_test.cc）。
//
// 输入通道一律 kQueue（部署期对 LET 输入拒绝 kLatest，见 docs/01 §5.3），
// 并且在 Subscriber attach **之后**才灌数据 —— Subscriber::Open 会把读者游标
// 设成"当前最新序号"，顺序反了就永远读不到第 0 帧。

#include "keel/let.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

using Clock = std::chrono::steady_clock;

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

/// 忙等。不能用 sleep：毫秒级以下的 sleep 会被内核唤醒延迟拉长。
void BusyWait(uint64_t ns) {
    const uint64_t deadline = NowNs() + ns;
    while (NowNs() < deadline) {
    }
}

// ---------------------------------------------------------------------------
// 线上格式：输入/输出都用固定布局，便于逐字节比较。
// ---------------------------------------------------------------------------

struct InFrame {
    uint64_t seq;
    uint64_t payload;
};

struct OutFrame {
    uint64_t logical_ns;     // Compute 收到的逻辑时刻
    uint64_t input_seq;      // 冻结快照的通道序号
    uint64_t input_payload;  // 冻结快照的内容
    uint64_t mix;            // 三者的混合，任何一比特不同都会体现在这里
};

static_assert(sizeof(InFrame) == 16, "InFrame layout");
static_assert(sizeof(OutFrame) == 32, "OutFrame layout");

uint64_t Mix(uint64_t a, uint64_t b, uint64_t c) {
    uint64_t hash = 1469598103934665603ull;
    const auto eat = [&hash](uint64_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    eat(a);
    eat(b);
    eat(c);
    return hash;
}

struct Captured {
    uint64_t effective_ns = 0;
    std::vector<uint8_t> bytes;

    bool operator==(const Captured& other) const {
        return effective_ns == other.effective_ns && bytes == other.bytes;
    }
    bool operator!=(const Captured& other) const { return !(*this == other); }
};

bool SameOutputs(const std::vector<Captured>& a, const std::vector<Captured>& b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i])
            return false;
    }
    return true;
}

uint64_t OutputHash(const std::vector<Captured>& outputs) {
    uint64_t hash = 1469598103934665603ull;
    const auto eat = [&hash](const void* data, size_t len) {
        const auto* bytes = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < len; ++i) {
            hash ^= bytes[i];
            hash *= 1099511628211ull;
        }
    };
    for (const Captured& captured : outputs) {
        eat(&captured.effective_ns, sizeof(captured.effective_ns));
        eat(captured.bytes.data(), captured.bytes.size());
    }
    return hash;
}

bool DecodeOutput(const Captured& captured, OutFrame* out) {
    if (captured.bytes.size() != sizeof(OutFrame))
        return false;
    std::memcpy(out, captured.bytes.data(), sizeof(OutFrame));
    return true;
}

void PrintDiff(const char* label, const std::vector<Captured>& a, const std::vector<Captured>& b) {
    if (a.size() != b.size()) {
        std::printf("  %s: 输出条数不同（%llu vs %llu）\n", label,
                    static_cast<unsigned long long>(a.size()),
                    static_cast<unsigned long long>(b.size()));
        return;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i] == b[i])
            continue;
        OutFrame first{};
        OutFrame second{};
        const bool decoded = DecodeOutput(a[i], &first) && DecodeOutput(b[i], &second);
        std::printf("  %s: 第 %llu 条不同（effective %llu vs %llu）\n", label,
                    static_cast<unsigned long long>(i),
                    static_cast<unsigned long long>(a[i].effective_ns),
                    static_cast<unsigned long long>(b[i].effective_ns));
        if (decoded) {
            std::printf("    t=%llu input_seq=%llu mix=%llu  |  t=%llu input_seq=%llu mix=%llu\n",
                        static_cast<unsigned long long>(first.logical_ns),
                        static_cast<unsigned long long>(first.input_seq),
                        static_cast<unsigned long long>(first.mix),
                        static_cast<unsigned long long>(second.logical_ns),
                        static_cast<unsigned long long>(second.input_seq),
                        static_cast<unsigned long long>(second.mix));
        }
        return;
    }
}

void PrintInputSeq(const char* label, const std::vector<Captured>& outputs, size_t limit = 8) {
    std::printf("  %s input_seq:", label);
    const size_t count = outputs.size() < limit ? outputs.size() : limit;
    for (size_t i = 0; i < count; ++i) {
        OutFrame frame{};
        if (DecodeOutput(outputs[i], &frame)) {
            std::printf(" %llu", static_cast<unsigned long long>(frame.input_seq));
        }
    }
    std::printf("\n");
}

uint64_t MaxInputSeq(const std::vector<Captured>& outputs) {
    uint64_t max_seq = 0;
    for (const Captured& captured : outputs) {
        OutFrame frame{};
        if (DecodeOutput(captured, &frame) && frame.input_seq > max_seq)
            max_seq = frame.input_seq;
    }
    return max_seq;
}

// ---------------------------------------------------------------------------
// 通道/命名辅助
// ---------------------------------------------------------------------------

std::string UniqueName(const char* prefix) {
    static int counter = 0;
    ++counter;
    return std::string(prefix) + "_" + std::to_string(counter);
}

keel::ChannelOptions MakeOptions(const std::string& name, size_t depth) {
    keel::ChannelOptions options;
    options.name = name;
    options.payload_bytes = sizeof(InFrame);
    options.depth = depth;  // 必须是 2 的幂
    options.max_subscribers = 4;
    options.delivery = keel::Delivery::kQueue;
    return options;
}

// ---------------------------------------------------------------------------
// 测试组件
// ---------------------------------------------------------------------------

/// 每个 tick 发一条输出，不读输入。用于基本节拍/延迟生效。
class TickComponent : public keel::LetComponent {
public:
    void Compute(uint64_t logical_time_ns) override {
        OutFrame output{};
        output.logical_ns = logical_time_ns;
        output.mix = Mix(logical_time_ns, 0, 0);
        context()->Emit(&output, sizeof(output));
    }
};

/// 把冻结的输入与逻辑时刻混成输出；可选注入执行延迟。
///
/// 延迟注入发生在**读输入之前**：如果输入不是 tick 开始的快照（而是读的时候
/// 才去通道取最新帧），延迟越长读到的帧越新，输出就会随延迟变化。
class MixComponent : public keel::LetComponent {
public:
    MixComponent(uint64_t seed, uint64_t max_jitter_ns)
        : rng_(seed), max_jitter_ns_(max_jitter_ns) {}

    void Compute(uint64_t logical_time_ns) override {
        if (max_jitter_ns_ > 0u) {
            const uint64_t delay = rng_() % (max_jitter_ns_ + 1u);
            BusyWait(delay);
        }

        InFrame input{};
        keel::LetContext* ctx = context();
        if (ctx != nullptr && ctx->input_count() > 0u && ctx->InputValid(0)) {
            const void* data = ctx->InputData(0);
            if (data != nullptr)
                std::memcpy(&input, data, sizeof(input));
        }

        OutFrame output{};
        output.logical_ns = logical_time_ns;
        output.input_seq = input.seq;
        output.input_payload = input.payload;
        output.mix = Mix(input.seq, input.payload, logical_time_ns);
        if (ctx != nullptr)
            ctx->Emit(&output, sizeof(output));
    }

private:
    std::mt19937_64 rng_;
    uint64_t max_jitter_ns_;
};

/// 固定耗时 2L 的组件：验证超期只计数、不中断输出。
class SlowComponent : public keel::LetComponent {
public:
    explicit SlowComponent(uint64_t compute_ns) : compute_ns_(compute_ns) {}

    void Compute(uint64_t logical_time_ns) override {
        BusyWait(compute_ns_);
        OutFrame output{};
        output.logical_ns = logical_time_ns;
        output.mix = Mix(logical_time_ns, 0, 0);
        context()->Emit(&output, sizeof(output));
    }

private:
    uint64_t compute_ns_;
};

struct FreezeObservation {
    bool valid = false;
    InFrame before{};
    InFrame after{};
    size_t size = 0;
    uint64_t seq = 0;
};

/// 输入冻结的探针：Compute 期间自己往输入通道里再写一帧，然后立刻再读一次输入。
/// 本 tick 的两次读取必须完全一致；新帧只能在下一 tick 出现。
class FreezeComponent : public keel::LetComponent {
public:
    explicit FreezeComponent(keel::Publisher* publisher) : publisher_(publisher) {}

    void Compute(uint64_t logical_time_ns) override {
        keel::LetContext* ctx = context();
        FreezeObservation observation;
        observation.valid = ctx->InputValid(0);
        observation.size = ctx->InputSize(0);
        observation.seq = ctx->InputSeq(0);
        if (const void* data = ctx->InputData(0); data != nullptr)
            std::memcpy(&observation.before, data, sizeof(observation.before));

        // 模拟"上游在 Compute 执行期间又写了一帧"。
        InFrame update{};
        update.seq = tick_ + 1;
        update.payload = 0x1000 + tick_;
        publisher_->Publish(&update, sizeof(update));

        if (const void* data = ctx->InputData(0); data != nullptr)
            std::memcpy(&observation.after, data, sizeof(observation.after));

        observations.push_back(observation);
        ++tick_;

        OutFrame output{};
        output.logical_ns = logical_time_ns;
        output.input_seq = observation.before.seq;
        output.input_payload = observation.before.payload;
        output.mix = Mix(observation.before.seq, observation.before.payload, logical_time_ns);
        ctx->Emit(&output, sizeof(output));
    }

    std::vector<FreezeObservation> observations;

private:
    keel::Publisher* publisher_;
    uint64_t tick_ = 0;
};

/// immediate 语义的对照上下文：Input() 时才去通道读**当下最新帧**，没有快照。
/// 同一个 MixComponent 接到它上面，就等于"算完/算到一半才去看输入"的普通执行器。
class LiveContext : public keel::LetContext {
public:
    LiveContext(keel::Subscriber* subscriber, std::vector<Captured>* outputs)
        : subscriber_(subscriber), outputs_(outputs) {}

    /// 每个逻辑 tick 开始前调用，丢弃上一个 tick 的取值。
    void Begin(uint64_t logical_ns) {
        logical_ns_ = logical_ns;
        sampled_ = false;
        valid_ = false;
        seq_ = 0;
    }

    size_t input_count() const override { return 1u; }

    bool InputValid(size_t) const override {
        Sample();
        return valid_;
    }

    const void* InputData(size_t) const override {
        Sample();
        return valid_ ? &buffer_ : nullptr;
    }

    size_t InputSize(size_t) const override {
        Sample();
        return valid_ ? sizeof(buffer_) : 0u;
    }

    uint64_t InputSeq(size_t) const override {
        Sample();
        return seq_;
    }

    bool Emit(const void* data, size_t len) override {
        if (data == nullptr || len == 0u)
            return false;
        Captured captured;
        captured.effective_ns = logical_ns_;
        const auto* bytes = static_cast<const uint8_t*>(data);
        captured.bytes.assign(bytes, bytes + len);
        outputs_->push_back(std::move(captured));
        return true;
    }

    uint64_t logical_time_ns() const override { return logical_ns_; }

private:
    /// 一个 tick 内只采样一次：模拟"读一次输入"的普通组件。
    void Sample() const {
        if (sampled_)
            return;
        sampled_ = true;
        valid_ =
            subscriber_->ReadLatest(&buffer_, sizeof(buffer_), &seq_) == keel::dp::ReadStatus::kOk;
    }

    keel::Subscriber* subscriber_;
    std::vector<Captured>* outputs_;
    mutable InFrame buffer_{};
    mutable bool sampled_ = false;
    mutable bool valid_ = false;
    mutable uint64_t seq_ = 0;
    uint64_t logical_ns_ = 0;
};

/// 高频率上游：每 500 µs 写一帧。用来让 immediate 上下文"每次读到的都是新帧"。
class LiveProducer {
public:
    LiveProducer(keel::Publisher* publisher, uint64_t period_ns)
        : publisher_(publisher), period_ns_(period_ns) {}

    ~LiveProducer() { Stop(); }

    void Start(uint64_t first_seq) {
        stop_.store(false, std::memory_order_release);
        thread_ = std::thread([this, first_seq] {
            uint64_t seq = first_seq;
            while (!stop_.load(std::memory_order_acquire)) {
                InFrame frame{};
                frame.seq = seq++;
                frame.payload = 0x7000 + frame.seq;
                // 环满返回 false：丢帧即可，测试不依赖一帧不丢。
                publisher_->Publish(&frame, sizeof(frame));
                BusyWait(period_ns_);
            }
        });
    }

    void Stop() {
        stop_.store(true, std::memory_order_release);
        if (thread_.joinable())
            thread_.join();
    }

private:
    keel::Publisher* publisher_;
    uint64_t period_ns_;
    std::atomic<bool> stop_{false};
    std::thread thread_;
};

// ---------------------------------------------------------------------------
// 1) 基本跑通：100 Hz × 500 ms
// ---------------------------------------------------------------------------
void TestBasic() {
    std::printf("\n[1] 基本：100 Hz × 500 ms，L = 10 ms\n");

    keel::LetExecutor::Config config;
    config.name = "basic";
    config.rate_hz = 100.0;
    config.latency_ns = 10000000;
    keel::LetExecutor executor(config);
    executor.SetComponent(std::make_unique<TickComponent>());

    std::vector<Captured> outputs;
    executor.SetOutputSink([&outputs](uint64_t effective_ns, const void* data, size_t len) {
        Captured captured;
        captured.effective_ns = effective_ns;
        const auto* bytes = static_cast<const uint8_t*>(data);
        captured.bytes.assign(bytes, bytes + len);
        outputs.push_back(std::move(captured));
    });

    CHECK(executor.Run(std::chrono::milliseconds(500)));
    executor.PrintStats();

    const keel::LetExecutor::Stats& stats = executor.stats();
    CHECK(stats.ticks == 50);
    CHECK(stats.outputs_deferred == stats.ticks);
    CHECK(stats.overruns == 0);
    CHECK(stats.input_misses == 0);
    CHECK(outputs.size() == static_cast<size_t>(stats.ticks));

    // 逻辑生效时刻 = t + L，与实际发布时刻无关。
    bool effective_ok = true;
    for (size_t i = 0; i < outputs.size(); ++i) {
        const uint64_t expected = static_cast<uint64_t>(i) * 10000000ull + 10000000ull;
        if (outputs[i].effective_ns != expected)
            effective_ok = false;
    }
    CHECK(effective_ok);
    std::printf("  %llu 条输出，生效时刻 t+L 全部正确，hash=%016llx\n",
                static_cast<unsigned long long>(outputs.size()),
                static_cast<unsigned long long>(OutputHash(outputs)));
}

// ---------------------------------------------------------------------------
// 2)+3) 决定性：同一输入序列跑三遍（无延迟 / 无延迟 / 0~3L 随机延迟）
// ---------------------------------------------------------------------------
struct DeterministicResult {
    std::vector<Captured> outputs;
    keel::LetExecutor::Stats stats;
    bool run_ok = false;
};

DeterministicResult RunDeterministicLet(uint64_t seed, uint64_t max_jitter_ns) {
    constexpr uint64_t kPeriodNs = 10000000;  // 100 Hz
    constexpr uint64_t kLatencyNs = 8000000;  // L = 8 ms（留出抢占余量，避免误报超期）
    constexpr size_t kInputFrames = 64;
    constexpr size_t kTicks = 30;

    DeterministicResult result;

    const keel::ChannelOptions options = MakeOptions(UniqueName("let_det"), 64);
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    if (!publisher.has_value() || !subscriber.has_value()) {
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        return result;
    }

    // attach 之后再灌：见文件头。
    for (size_t i = 0; i < kInputFrames; ++i) {
        InFrame frame{};
        frame.seq = i;
        frame.payload = 0x2000 + i * 7;
        CHECK(publisher->Publish(&frame, sizeof(frame)));
    }

    keel::LetExecutor::Config config;
    config.name = "det";
    config.rate_hz = 100.0;
    config.latency_ns = kLatencyNs;
    keel::LetExecutor executor(config);

    std::string error;
    const bool added = executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)),
                                         kPeriodNs, 0, &error);
    CHECK(added);
    if (!added) {
        std::printf("  AddInput 失败：%s\n", error.c_str());
        return result;
    }

    executor.SetComponent(std::make_unique<MixComponent>(seed, max_jitter_ns));
    executor.SetOutputSink([&result](uint64_t effective_ns, const void* data, size_t len) {
        Captured captured;
        captured.effective_ns = effective_ns;
        const auto* bytes = static_cast<const uint8_t*>(data);
        captured.bytes.assign(bytes, bytes + len);
        result.outputs.push_back(std::move(captured));
    });

    result.run_ok = executor.Run(std::chrono::milliseconds(static_cast<long long>(kTicks) * 10));
    result.stats = executor.stats();
    return result;
}

void PrintDeterministicRun(const char* label, const DeterministicResult& result) {
    std::printf("  %-9s ticks=%llu overruns=%llu deferred=%llu outputs=%llu hash=%016llx\n", label,
                static_cast<unsigned long long>(result.stats.ticks),
                static_cast<unsigned long long>(result.stats.overruns),
                static_cast<unsigned long long>(result.stats.outputs_deferred),
                static_cast<unsigned long long>(result.outputs.size()),
                static_cast<unsigned long long>(OutputHash(result.outputs)));
}

void TestDeterminism() {
    std::printf("\n[2] 决定性 A：同一输入序列跑两遍（无延迟注入）\n");
    const DeterministicResult base = RunDeterministicLet(1, 0);
    const DeterministicResult repeat = RunDeterministicLet(2, 0);
    PrintDeterministicRun("base", base);
    PrintDeterministicRun("repeat", repeat);
    PrintInputSeq("base  ", base.outputs);

    CHECK(base.run_ok);
    CHECK(repeat.run_ok);
    CHECK(base.stats.ticks == 30);
    CHECK(base.outputs.size() == 30);
    CHECK(base.stats.overruns == 0);
    CHECK(SameOutputs(base.outputs, repeat.outputs));
    if (!SameOutputs(base.outputs, repeat.outputs))
        PrintDiff("base vs repeat", base.outputs, repeat.outputs);

    // 输入确实在逐 tick 变化（否则"逐字节相同"可能只是常量输出的假象）。
    bool input_sequence_ok = true;
    for (size_t i = 0; i < base.outputs.size(); ++i) {
        OutFrame frame{};
        if (!DecodeOutput(base.outputs[i], &frame)) {
            input_sequence_ok = false;
            break;
        }
        if (frame.input_seq != i || frame.logical_ns != static_cast<uint64_t>(i) * 10000000ull) {
            input_sequence_ok = false;
            break;
        }
    }
    CHECK(input_sequence_ok);

    std::printf("\n[3] 决定性 B：第二遍注入 0~3L 随机 Compute 延迟（核心用例）\n");
    const uint64_t three_l = 3ull * 8000000ull;
    const DeterministicResult jittered = RunDeterministicLet(7, three_l);
    PrintDeterministicRun("jittered", jittered);

    CHECK(jittered.stats.ticks == base.stats.ticks);
    CHECK(jittered.outputs.size() == base.outputs.size());
    CHECK(jittered.stats.overruns > 0);  // 0~3L 必然有超过 L 的 tick
    CHECK(SameOutputs(base.outputs, jittered.outputs));
    if (!SameOutputs(base.outputs, jittered.outputs))
        PrintDiff("base vs jittered", base.outputs, jittered.outputs);
    std::printf("  base 与 jittered 输出逐字节%s\n",
                SameOutputs(base.outputs, jittered.outputs) ? "相同" : "不同");
}

// ---------------------------------------------------------------------------
// 4) 超期：Compute 耗时 2L，只计数、不中断
// ---------------------------------------------------------------------------
void TestOverrun() {
    std::printf("\n[4] 超期：Compute 睡 2L（L = 2 ms）\n");

    keel::LetExecutor::Config config;
    config.name = "overrun";
    config.rate_hz = 100.0;
    config.latency_ns = 2000000;
    keel::LetExecutor executor(config);
    executor.SetComponent(std::make_unique<SlowComponent>(4000000));  // 2L

    std::vector<Captured> outputs;
    executor.SetOutputSink([&outputs](uint64_t effective_ns, const void* data, size_t len) {
        Captured captured;
        captured.effective_ns = effective_ns;
        const auto* bytes = static_cast<const uint8_t*>(data);
        captured.bytes.assign(bytes, bytes + len);
        outputs.push_back(std::move(captured));
    });

    CHECK(!executor.Run(std::chrono::milliseconds(200)));  // 有超期 → false
    executor.PrintStats();

    const keel::LetExecutor::Stats& stats = executor.stats();
    CHECK(stats.ticks == 20);
    CHECK(stats.overruns > 0);
    CHECK(stats.outputs_deferred == stats.ticks);
    CHECK(outputs.size() == static_cast<size_t>(stats.ticks));

    // 输出序列仍然完整：tick k 的输出在，逻辑时刻也对。
    bool complete = true;
    for (size_t i = 0; i < outputs.size(); ++i) {
        OutFrame frame{};
        if (!DecodeOutput(outputs[i], &frame) ||
            frame.logical_ns != static_cast<uint64_t>(i) * 10000000ull) {
            complete = false;
            break;
        }
    }
    CHECK(complete);
    std::printf("  overruns=%llu / ticks=%llu，输出仍为 %llu 条\n",
                static_cast<unsigned long long>(stats.overruns),
                static_cast<unsigned long long>(stats.ticks),
                static_cast<unsigned long long>(outputs.size()));
}

// ---------------------------------------------------------------------------
// 5) 深度校验：history < depth_min → 拒绝启动
// ---------------------------------------------------------------------------
void TestDepthValidation() {
    std::printf("\n[5] 深度校验：depth_min = ceil(jitter/source_period) + 1\n");

    constexpr uint64_t kSourcePeriodNs = 10000000;  // 10 ms
    constexpr uint64_t kJitterNs = 20000000;        // 20 ms → depth_min = 3

    keel::LetExecutor::Config config;
    config.name = "depth";
    config.rate_hz = 100.0;
    config.latency_ns = 5000000;
    keel::LetExecutor executor(config);

    {
        const keel::ChannelOptions options = MakeOptions(UniqueName("let_depth_shallow"), 2);
        auto publisher = keel::Publisher::Create(options);
        auto subscriber = keel::Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value())
            return;

        std::string error;
        const bool added =
            executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)),
                              kSourcePeriodNs, kJitterNs, &error);
        CHECK(!added);
        CHECK(!error.empty());
        std::printf("  error = %s\n", error.c_str());
        CHECK(error.find("depth_min=3") != std::string::npos);
        CHECK(error.find("history=2") != std::string::npos);
        CHECK(executor.input_count() == 0u);
    }

    {
        // 同样的参数，depth = 4 足够 → 可以通过。
        const keel::ChannelOptions options = MakeOptions(UniqueName("let_depth_ok"), 4);
        auto publisher = keel::Publisher::Create(options);
        auto subscriber = keel::Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value())
            return;

        std::string error;
        const bool added =
            executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)),
                              kSourcePeriodNs, kJitterNs, &error);
        CHECK(added);
        CHECK(error.empty());
        CHECK(executor.input_count() == 1u);
        const keel::LetExecutor::InputInfo info = executor.input_info(0);
        CHECK(info.channel == options.name);
        CHECK(info.history == 4u);
        CHECK(info.depth_min == 3u);
        CHECK(info.source_period_ns == kSourcePeriodNs);
        CHECK(info.jitter_bound_ns == kJitterNs);
    }

    {
        // source_period = 0 时公式无定义，同样是非法配置。
        const keel::ChannelOptions options = MakeOptions(UniqueName("let_depth_zero"), 4);
        auto publisher = keel::Publisher::Create(options);
        auto subscriber = keel::Subscriber::Open(options);
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        if (!publisher.has_value() || !subscriber.has_value())
            return;

        std::string error;
        const bool added = executor.AddInput(
            std::make_unique<keel::Subscriber>(std::move(*subscriber)), 0, 0, &error);
        CHECK(!added);
        CHECK(error.find("source_period_ns") != std::string::npos);
    }
}

// ---------------------------------------------------------------------------
// 6) 输入冻结：Compute 期间写入的新帧不得影响本 tick
// ---------------------------------------------------------------------------
void TestFreeze() {
    std::printf("\n[6] 输入冻结：Compute 期间塞新帧\n");

    const keel::ChannelOptions options = MakeOptions(UniqueName("let_freeze"), 16);
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value())
        return;

    // 第 0 帧先就位；之后每一帧都由组件在自己的 Compute 里写进去。
    InFrame seed{};
    seed.seq = 0;
    seed.payload = 0xAA;
    CHECK(publisher->Publish(&seed, sizeof(seed)));

    keel::LetExecutor::Config config;
    config.name = "freeze";
    config.rate_hz = 100.0;
    config.latency_ns = 5000000;
    keel::LetExecutor executor(config);
    std::string error;
    CHECK(executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)), 10000000, 0,
                            &error));

    auto component = std::make_unique<FreezeComponent>(&*publisher);
    FreezeComponent* raw = component.get();
    executor.SetComponent(std::move(component));

    CHECK(executor.Run(std::chrono::milliseconds(200)));
    executor.PrintStats();

    CHECK(raw->observations.size() == 20u);
    bool frozen_ok = true;
    bool sequence_ok = true;
    for (size_t i = 0; i < raw->observations.size(); ++i) {
        const FreezeObservation& observation = raw->observations[i];
        // 同一 tick 内发布前/发布后读到的快照必须完全一致。
        if (!observation.valid || observation.size != sizeof(InFrame) ||
            observation.before.seq != observation.after.seq ||
            observation.before.payload != observation.after.payload) {
            frozen_ok = false;
        }
        // tick 0 读第 0 帧；tick k 读到的是 tick k-1 的 Compute 里写入的那一帧。
        const uint64_t expected_payload = i == 0 ? 0xAA : 0x1000 + (i - 1);
        if (observation.before.seq != i || observation.before.payload != expected_payload)
            sequence_ok = false;
    }
    CHECK(frozen_ok);
    CHECK(sequence_ok);
    std::printf("  20 个 tick 内快照均未被 Compute 期间的写入改动；新帧只在下一 tick 可见\n");
}

// ---------------------------------------------------------------------------
// 7) 反例：同一组件 + immediate 上下文 → 输出随延迟变化
// ---------------------------------------------------------------------------
struct LiveRunResult {
    std::vector<Captured> outputs;
    keel::LetExecutor::Stats stats;
    bool run_ok = false;
};

/// 一次完整的实时跑：新通道 + 新上游线程 + 新执行器（或 immediate 循环）。
LiveRunResult RunLive(bool use_let, uint64_t jitter_ns) {
    constexpr size_t kTicks = 20;
    constexpr uint64_t kPeriodNs = 10000000;
    constexpr uint64_t kLatencyNs = 2000000;  // L = 2 ms
    constexpr uint64_t kProducerPeriodNs = 500000;
    constexpr uint64_t kSeededFrames = 32;

    LiveRunResult result;
    const keel::ChannelOptions options =
        MakeOptions(UniqueName(use_let ? "let_live" : "imm_live"), 4096);
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    if (!publisher.has_value() || !subscriber.has_value()) {
        CHECK(publisher.has_value());
        CHECK(subscriber.has_value());
        return result;
    }

    // 先把前 32 帧灌满：LET 版本恰好只消费 0..19，与上游线程的快慢无关；
    // immediate 版本会一律读到"当下最新"，从第 31 帧之后开始随上游漂移。
    for (uint64_t i = 0; i < kSeededFrames; ++i) {
        InFrame frame{};
        frame.seq = i;
        frame.payload = 0x4000 + i;
        CHECK(publisher->Publish(&frame, sizeof(frame)));
    }

    LiveProducer producer(&*publisher, kProducerPeriodNs);
    producer.Start(kSeededFrames);

    if (use_let) {
        keel::LetExecutor::Config config;
        config.name = "live_let";
        config.rate_hz = 100.0;
        config.latency_ns = kLatencyNs;
        keel::LetExecutor executor(config);

        std::string error;
        const bool added =
            executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)),
                              kProducerPeriodNs, 0, &error);
        CHECK(added);
        if (!added) {
            std::printf("  AddInput 失败：%s\n", error.c_str());
            producer.Stop();
            return result;
        }
        executor.SetComponent(std::make_unique<MixComponent>(1, jitter_ns));
        executor.SetOutputSink([&result](uint64_t effective_ns, const void* data, size_t len) {
            Captured captured;
            captured.effective_ns = effective_ns;
            const auto* bytes = static_cast<const uint8_t*>(data);
            captured.bytes.assign(bytes, bytes + len);
            result.outputs.push_back(std::move(captured));
        });
        result.run_ok = executor.Run(std::chrono::milliseconds(200));
        result.stats = executor.stats();
    } else {
        // immediate 语义：没有快照，Input() 时读通道里的最新帧。
        auto component = std::make_unique<MixComponent>(1, jitter_ns);
        LiveContext live(&*subscriber, &result.outputs);
        component->set_context(&live);

        const uint64_t start_ns = NowNs();
        for (size_t k = 0; k < kTicks; ++k) {
            while (NowNs() < start_ns + k * kPeriodNs) {
            }
            live.Begin(k * kPeriodNs);
            component->Compute(k * kPeriodNs);
        }
        result.run_ok = true;
    }

    producer.Stop();
    return result;
}

void TestImmediateVsLet() {
    std::printf("\n[7] 反例：immediate 上下文在同样延迟下输出会变\n");

    constexpr uint64_t kFixedJitterNs = 6000000;  // 3L

    const LiveRunResult let_a = RunLive(true, 0);
    const LiveRunResult let_b = RunLive(true, kFixedJitterNs);
    const LiveRunResult imm_a = RunLive(false, 0);
    const LiveRunResult imm_b = RunLive(false, kFixedJitterNs);

    PrintDeterministicRun("let_a", DeterministicResult{let_a.outputs, let_a.stats, let_a.run_ok});
    PrintDeterministicRun("let_b", DeterministicResult{let_b.outputs, let_b.stats, let_b.run_ok});
    std::printf("  let_a  outputs=%llu hash=%016llx\n",
                static_cast<unsigned long long>(let_a.outputs.size()),
                static_cast<unsigned long long>(OutputHash(let_a.outputs)));
    std::printf("  let_b  outputs=%llu hash=%016llx\n",
                static_cast<unsigned long long>(let_b.outputs.size()),
                static_cast<unsigned long long>(OutputHash(let_b.outputs)));
    std::printf("  imm_a  outputs=%llu hash=%016llx\n",
                static_cast<unsigned long long>(imm_a.outputs.size()),
                static_cast<unsigned long long>(OutputHash(imm_a.outputs)));
    std::printf("  imm_b  outputs=%llu hash=%016llx\n",
                static_cast<unsigned long long>(imm_b.outputs.size()),
                static_cast<unsigned long long>(OutputHash(imm_b.outputs)));
    PrintInputSeq("imm_a", imm_a.outputs);
    PrintInputSeq("imm_b", imm_b.outputs);

    CHECK(let_a.outputs.size() == 20u);
    CHECK(let_b.outputs.size() == 20u);
    CHECK(let_b.stats.overruns > 0);
    CHECK(SameOutputs(let_a.outputs, let_b.outputs));
    if (!SameOutputs(let_a.outputs, let_b.outputs))
        PrintDiff("let_a vs let_b", let_a.outputs, let_b.outputs);

    // LET 版本消费的是确定的前 20 帧（0..19），与上游快慢无关。
    bool let_sequence_ok = true;
    for (size_t i = 0; i < let_a.outputs.size(); ++i) {
        OutFrame frame{};
        if (!DecodeOutput(let_a.outputs[i], &frame) || frame.input_seq != i) {
            let_sequence_ok = false;
            break;
        }
    }
    CHECK(let_sequence_ok);

    // 上游确实跑起来了才有对照意义；否则 skip（不把环境问题算成失败）。
    if (MaxInputSeq(imm_a.outputs) < 100u || MaxInputSeq(imm_b.outputs) < 100u) {
        std::printf("  [skip] 上游线程推进不足（max seq %llu / %llu），immediate 对照无效\n",
                    static_cast<unsigned long long>(MaxInputSeq(imm_a.outputs)),
                    static_cast<unsigned long long>(MaxInputSeq(imm_b.outputs)));
        return;
    }

    CHECK(imm_a.outputs.size() == 20u);
    CHECK(imm_b.outputs.size() == 20u);
    const bool immediate_same = SameOutputs(imm_a.outputs, imm_b.outputs);
    // 这一条是上面"let_a == let_b"的意义所在：同样的组件、同样的延迟，
    // 只要把输入从"冻结快照"换成"读最新帧"，输出就不再可复现。
    CHECK(!immediate_same);
    if (immediate_same) {
        std::printf("  FAIL: immediate 版本两种延迟下输出相同，测试没有抓到不确定性\n");
    } else {
        PrintDiff("imm_a vs imm_b", imm_a.outputs, imm_b.outputs);
    }
    std::printf("  LET 版本逐字节相同，immediate 版本不同 —— 决定性来自冻结+延迟生效\n");
}

// ---------------------------------------------------------------------------
// 8) 输入缺失：通道里从来没有数据
// ---------------------------------------------------------------------------
void TestInputMiss() {
    std::printf("\n[8] 输入缺失：通道从未发布\n");

    const keel::ChannelOptions options = MakeOptions(UniqueName("let_miss"), 8);
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value())
        return;

    keel::LetExecutor::Config config;
    config.name = "miss";
    config.rate_hz = 100.0;
    config.latency_ns = 1000000;
    keel::LetExecutor executor(config);
    std::string error;
    CHECK(executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*subscriber)), 10000000, 0,
                            &error));
    executor.SetComponent(std::make_unique<MixComponent>(1, 0));

    CHECK(executor.Run(std::chrono::milliseconds(100)));
    executor.PrintStats();
    CHECK(executor.stats().ticks == 10);
    CHECK(executor.stats().input_misses == executor.stats().ticks);
}

// ---------------------------------------------------------------------------
// 9) 输出通道：t+L 生效的输出真的发布到了 Publisher
// ---------------------------------------------------------------------------
void TestOutputChannel() {
    std::printf("\n[9] 输出通道：生效输出发布到 Publisher\n");

    const keel::ChannelOptions input_options = MakeOptions(UniqueName("let_out_in"), 32);
    auto input_publisher = keel::Publisher::Create(input_options);
    auto input_subscriber = keel::Subscriber::Open(input_options);
    CHECK(input_publisher.has_value());
    CHECK(input_subscriber.has_value());
    if (!input_publisher.has_value() || !input_subscriber.has_value())
        return;
    for (uint64_t i = 0; i < 20; ++i) {
        InFrame frame{};
        frame.seq = i;
        frame.payload = 0x9000 + i;
        CHECK(input_publisher->Publish(&frame, sizeof(frame)));
    }

    keel::ChannelOptions output_options;
    output_options.name = UniqueName("let_out");
    output_options.payload_bytes = sizeof(OutFrame);
    output_options.depth = 32;
    output_options.max_subscribers = 4;
    output_options.delivery = keel::Delivery::kQueue;
    auto output_publisher = keel::Publisher::Create(output_options);
    auto output_subscriber = keel::Subscriber::Open(output_options);
    CHECK(output_publisher.has_value());
    CHECK(output_subscriber.has_value());
    if (!output_publisher.has_value() || !output_subscriber.has_value())
        return;

    keel::LetExecutor::Config config;
    config.name = "out";
    config.rate_hz = 100.0;
    config.latency_ns = 5000000;
    keel::LetExecutor executor(config);
    std::string error;
    CHECK(executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*input_subscriber)),
                            10000000, 0, &error));
    CHECK(executor.SetOutput(std::make_unique<keel::Publisher>(std::move(*output_publisher)),
                             &error));
    executor.SetComponent(std::make_unique<MixComponent>(1, 0));

    std::vector<Captured> sink_outputs;
    executor.SetOutputSink([&sink_outputs](uint64_t effective_ns, const void* data, size_t len) {
        Captured captured;
        captured.effective_ns = effective_ns;
        const auto* bytes = static_cast<const uint8_t*>(data);
        captured.bytes.assign(bytes, bytes + len);
        sink_outputs.push_back(std::move(captured));
    });

    CHECK(executor.Run(std::chrono::milliseconds(200)));
    executor.PrintStats();
    CHECK(executor.stats().ticks == 20);
    CHECK(executor.stats().outputs_deferred == 20);
    CHECK(executor.stats().output_drops == 0);
    CHECK(sink_outputs.size() == 20u);

    // 通道里的 20 条必须与 sink 看到的逐字节一致（发布的就是冻结那一刻的字节）。
    bool channel_ok = sink_outputs.size() == 20u;
    for (size_t i = 0; channel_ok && i < 20; ++i) {
        OutFrame frame{};
        uint64_t seq = 0;
        const keel::dp::ReadStatus status =
            output_subscriber->ReadNext(&frame, sizeof(frame), &seq);
        if (status != keel::dp::ReadStatus::kOk || sink_outputs[i].bytes.size() != sizeof(frame) ||
            std::memcmp(&frame, sink_outputs[i].bytes.data(), sizeof(frame)) != 0 ||
            frame.input_seq != i || frame.logical_ns != static_cast<uint64_t>(i) * 10000000ull) {
            channel_ok = false;
        }
    }
    CHECK(channel_ok);

    OutFrame extra{};
    uint64_t extra_seq = 0;
    CHECK(output_subscriber->ReadNext(&extra, sizeof(extra), &extra_seq) ==
          keel::dp::ReadStatus::kEmpty);
    std::printf("  20 条输出已按 t+L 发布，通道内容与 sink 逐字节一致\n");
}

}  // namespace

int main() {
    std::printf("keel let test\n");

    TestBasic();
    TestDeterminism();
    TestOverrun();
    TestDepthValidation();
    TestFreeze();
    TestImmediateVsLet();
    TestInputMiss();
    TestOutputChannel();

    std::printf("\n%s：%d 个失败\n", g_failures == 0 ? "PASS" : "FAIL", g_failures);
    return g_failures == 0 ? 0 : 1;
}
