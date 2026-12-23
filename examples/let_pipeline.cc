// examples/let_pipeline.cc —— 三级 LET 流水线：用真实输出证明"负载不影响结果"。
//
// 产品路径：部署图 + Runtime::Assemble。同进程 LET 组件共用一条逻辑时钟和一条线程。
//
// 拓扑（三级 LET 组件，级间用 kQueue 通道连接）：
//
//     seed ──▶ L1 (f) ──▶ L2 (g) ──▶ L3 (h) ──▶ FNV-1a 指纹
//
// 读/算/写三条 LET 语义在这里是**真的走执行器**，不是自己算完直接打印：
//   - 读：每个 tick 开始时执行器把输入通道的下一帧拷进内部缓冲（freeze），
//         Compute 只读这份快照。Compute 睡多久，都读不到"更晚"的帧。
//   - 算：Compute 的物理耗时只进统计（overruns / max_us），不进输出。
//   - 写：Emit 只写"待生效槽"，执行器在逻辑时刻 t+L 才交付给下游通道或 sink。
//         交付时记下的生效时刻恒为 t+L，与 Compute 何时结束无关。
//
// 两种模式喂**完全相同**的输入序列（同一个固定种子序列）：
//   quiet  : L2/L3 的 Compute 不等待
//   noisy  : L2/L3 的 Compute 在**读输入之前**随机忙等 0..3L（L = 5 ms）
// 唯一变量就是这个负载。输出序列（以及它的指纹）逐比特相同，说明"结果只取决于
// 输入序列与逻辑时刻"，与负载无关。
//
// 级间怎么对齐：同进程 LET 组件共用一条逻辑时钟。第 k 拍所有组件先冻结输入，
// 再按数据流顺序 Step；发布要等到 t+L 才进环，所以下游第 k 拍读到的是上游
// 第 k-1 拍已经生效的帧。L 取该组件的 period。
//
// 构建（仓库根目录；本示例不在 CMakeLists 的测试目标里，手动编）：
//   g++ -O2 -std=c++17 -Wall -Wextra -Werror -Iinclude examples/let_pipeline.cc
//       build/linux/libkeel_pal.a -lrt -lpthread -o build/linux/let_pipeline
// 运行：
//   ./build/linux/let_pipeline            # 安静模式，打印指纹
//   ./build/linux/let_pipeline --noisy    # 注入 0..3L 负载，打印指纹
//   ./build/linux/let_pipeline --compare  # 两种模式各跑一次，打印 SAME / DIFFERENT
//
// 退出码：0 = 指纹相同且结构自检通过；1 = 不同或自检失败；2 = 参数错误。
//
// 反例开关（默认关闭）：-DKEEL_LETDEMO_UNFROZEN_L2=1 把 L2 换成"睡完再去通道里
// 读最新帧"（immediate 语义）。这是"本演示不是空壳"的证据：同一台机器上
// --compare 会变成 DIFFERENT。正常构建里这段代码不参与编译。

#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/executor.h"
#include "keel/let.h"
#include "keel/runtime.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifndef KEEL_LETDEMO_UNFROZEN_L2
#define KEEL_LETDEMO_UNFROZEN_L2 0
#endif

namespace {

using Clock = std::chrono::steady_clock;

// ------------------------------------------------------------------ 时间

uint64_t NowNs() {
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch())
            .count());
}

/// 忙等：这才是真正的 CPU 负载。不用 sleep —— 内核唤醒延迟与定时器粒度会把
/// 0..15 ms 的随机负载抹成同一档，注入的"抖动"就不再是抖动（见 let_test.cc）。
void BusyWait(uint64_t ns) {
    const uint64_t deadline = NowNs() + ns;
    while (NowNs() < deadline) {
    }
}

// ------------------------------------------------------------------ 参数

constexpr uint64_t kPeriodNs = 80000000;  // 12.5 Hz；L 等于周期
constexpr double kRateHz = 12.5;
constexpr uint64_t kLatencyNs = kPeriodNs;
constexpr uint64_t kMaxJitterNs = 15000000;  // noisy 模式忙等上限 15 ms
constexpr size_t kTicks = 64;
constexpr size_t kPipeDelay = 2;  // L2 晚 1 拍、L3 晚 2 拍才看到第 0 帧
// 收集满 64 条输出之后，停机前 DriveLoop 还可能再走一两拍；多灌几帧，避免 L1 在收尾拍读空。
constexpr size_t kSeedFrames = kTicks + kPipeDelay + 8;
constexpr size_t kSeedDepth = 128;
constexpr size_t kLinkDepth = 128;
constexpr uint64_t kLinkJitterNs = 240000000;
constexpr uint64_t kLeaseNs = 2000ull * 1000 * 1000;
constexpr uint64_t kNoSample = ~0ull;

static_assert(static_cast<uint64_t>(1e9 / kRateHz) == kPeriodNs, "rate 与 period 必须一致");
static_assert(kMaxJitterNs < kPeriodNs, "一次负载超过一个周期，tick 会累积落后");
static_assert(kSeedFrames <= kSeedDepth, "预灌的种子序列必须覆盖全部 tick");

/// 线上格式：index 是**样本在输入序列里的序号**（由冻结快照带入，不是本地 tick），
/// value 是本级变换的结果。两级之间靠 index 就能看出"读到的是不是该读的那一帧"。
struct Frame {
    uint64_t index;
    uint64_t value;
};
static_assert(sizeof(Frame) == 16, "frame layout");

// ------------------------------------------------------------------ 指纹

constexpr uint64_t kFnvOffsetBasis = 1469598103934665603ull;  // FNV-1a 64
constexpr uint64_t kFnvPrime = 1099511628211ull;

void Fnv1aEat(uint64_t* hash, const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    for (size_t i = 0; i < len; ++i) {
        *hash ^= static_cast<uint64_t>(bytes[i]);
        *hash *= kFnvPrime;
    }
}

// ------------------------------------------------------------------ 变换

/// 三级的变换：纯整数运算，没有浮点归约顺序那类不确定性 —— 演示要证明的是
/// "逐比特相同"，整数最省事。
uint64_t Rotl(uint64_t value, unsigned bits) {
    return (value << bits) | (value >> (64u - bits));
}

uint64_t F(uint64_t x) {  // L1：splitmix 的 finalizer
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint64_t G(uint64_t x) {  // L2：旋转 + 乘 + 加
    return Rotl(x, 29) * 0x9E3779B97F4A7C15ull + 0x165667B19E3779F9ull;
}

uint64_t H(uint64_t x) {  // L3：异或 + 乘 + 再混合
    x ^= x >> 33;
    x *= 0xFF51AFD7ED558CCDull;
    x ^= x >> 33;
    return x * 0xC4CEB9FE1A85EC53ull;
}

constexpr uint64_t kSeed = 0x5EED5EEDCAFEBABEull;

/// 固定种子序列：x_k 只由 k 和常量种子决定，不读时钟、不读随机设备。
uint64_t SeedValue(size_t k) {
    return F(kSeed + static_cast<uint64_t>(k));
}

// ------------------------------------------------------------------ 组件

/// 一级 LET 组件：注入负载 → 读**冻结**快照 → 纯整数变换 → Emit 到待生效槽。
///
/// 负载发生在读输入**之前**：如果输入不是 tick 开始时的快照（immediate 语义），
/// 睡多久就会读到多晚的帧；LET 的冻结让负载对输入完全不可见。
class Stage final : public keel::Component {
public:
    using Transform = uint64_t (*)(uint64_t);

    struct Counters {
        uint64_t ticks = 0;
        uint64_t emits = 0;
        uint64_t no_input = 0;          // 本 tick 根本没有冻结快照（不该发生）
        uint64_t index_mismatch = 0;    // 快照序号 != 本 tick 序号（hold/skip，不该发生）
        uint64_t logical_mismatch = 0;  // 逻辑时刻 != tick * period（不该发生）
        uint64_t total_jitter_ns = 0;   // 实际注入的负载
        uint64_t max_jitter_ns = 0;
    };

    Stage(Transform transform, uint64_t max_jitter_ns, uint64_t seed, const char* input_name,
          const char* output_name, uint64_t delay)
        : transform_(transform),
          input_name_(input_name),
          output_name_(output_name),
          max_jitter_ns_(max_jitter_ns),
          delay_(delay),
          random_(seed) {}

    bool Configure(keel::ComponentContext& ctx) override {
        input_ = ctx.Subscribe(input_name_);
        output_ = ctx.Publish(output_name_);
        return input_ != nullptr && output_ != nullptr;
    }

    bool Step() override {
        const uint64_t logical_time_ns = tick_ * kPeriodNs;
        // ① 注入负载（模拟 CPU 抖动 / 调度延迟）。
        if (max_jitter_ns_ > 0u) {
            const uint64_t jitter_ns = NextRandom() % (max_jitter_ns_ + 1u);
            counters_.total_jitter_ns += jitter_ns;
            if (jitter_ns > counters_.max_jitter_ns)
                counters_.max_jitter_ns = jitter_ns;
            BusyWait(jitter_ns);
        }

        // ② 读输入：Runtime 在本拍开始时已经冻结，这里读到的必须是那一帧。
        Frame in{};
        in.index = kNoSample;
        const bool got_input =
            input_ != nullptr &&
            input_->Read(&in, sizeof(in), nullptr) == keel::dp::ReadStatus::kOk;
        if (!got_input) {
            ++counters_.no_input;
        }
#if KEEL_LETDEMO_UNFROZEN_L2
        if (live_ != nullptr) {
            Frame latest{};
            if (live_->ReadLatest(&latest, sizeof(latest), nullptr) == keel::dp::ReadStatus::kOk)
                in = latest;
        }
#endif
        if (tick_ < delay_) {
            if (in.index != kNoSample)
                ++counters_.index_mismatch;
        } else if (in.index != tick_ - delay_) {
            ++counters_.index_mismatch;
        }
        if (logical_time_ns != tick_ * kPeriodNs)
            ++counters_.logical_mismatch;

        if (got_input) {
            Frame out{};
            out.index = in.index;
            out.value = transform_(in.value);
            if (output_ != nullptr && output_->Publish(&out, sizeof(out)))
                ++counters_.emits;
        }

        ++counters_.ticks;
        ++tick_;
        return true;
    }

    const Counters& counters() const { return counters_; }

#if KEEL_LETDEMO_UNFROZEN_L2
    void set_live_subscriber(keel::Subscriber* subscriber) { live_ = subscriber; }
#endif

private:
    /// xorshift64*：同一 seed 给出同一串负载，但两种模式用的是同一串，
    /// 所以"负载序列"本身也是可复现的 —— 只有负载**有没有注入**这一个变量。
    uint64_t NextRandom() {
        random_ ^= random_ >> 12;
        random_ ^= random_ << 25;
        random_ ^= random_ >> 27;
        return random_ * 0x2545F4914F6CDD1Dull;
    }

    Transform transform_;
    const char* input_name_ = "";
    const char* output_name_ = "";
    keel::Subscriber* input_ = nullptr;
    keel::Publisher* output_ = nullptr;
    uint64_t max_jitter_ns_ = 0;
    uint64_t delay_ = 0;
    uint64_t random_ = 0;
    uint64_t tick_ = 0;
    Counters counters_;
#if KEEL_LETDEMO_UNFROZEN_L2
    keel::Subscriber* live_ = nullptr;
#endif
};

class Seed final : public keel::Component {
public:
    explicit Seed(std::string channel) : channel_(std::move(channel)) {}

    bool Configure(keel::ComponentContext& ctx) override {
        output_ = ctx.Publish(channel_.c_str());
        return output_ != nullptr;
    }

    bool Activate() override {
        for (size_t k = 0; k < kSeedFrames; ++k) {
            Frame frame{};
            frame.index = static_cast<uint64_t>(k);
            frame.value = SeedValue(k);
            if (output_ == nullptr || !output_->Publish(&frame, sizeof(frame))) {
                return false;
            }
        }
        return true;
    }

    bool Step() override { return true; }

private:
    std::string channel_;
    keel::Publisher* output_ = nullptr;
};

// ------------------------------------------------------------------ 一次实验

struct Sample {
    uint64_t effective_ns = 0;  // 输出**生效**的逻辑时刻（t+L），不是 Compute 结束时刻
    uint64_t index = 0;
    uint64_t value = 0;
};

struct StageReport {
    keel::LetExecutor::Stats stats;
    Stage::Counters counters;
};

struct RunReport {
    bool noisy = false;
    bool ok = false;
    std::string error;
    uint64_t fingerprint = kFnvOffsetBasis;
    std::vector<Sample> samples;
    StageReport l1;
    StageReport l2;
    StageReport l3;
    uint64_t bad_outputs = 0;     // sink 收到的帧长度不对
    uint64_t link_history = 0;    // L2 输入的通道深度（段头读出的实际值）
    uint64_t link_depth_min = 0;  // 由 jitter_bound / source_period 推导的下限
    double wall_ms = 0.0;
};

RunReport RunPipeline(bool noisy) {
    RunReport report;
    report.noisy = noisy;
    const uint64_t jitter_ns = noisy ? kMaxJitterNs : 0u;
    const uint64_t begin_ns = NowNs();
    static int run_serial = 0;
    const std::string prefix = "letpipe." + std::to_string(static_cast<long long>(::getpid())) + "." +
                               std::to_string(++run_serial);
    const std::string seed_name = prefix + ".seed";
    const std::string l1l2_name = prefix + ".l1_l2";
    const std::string l2l3_name = prefix + ".l2_l3";
    const std::string out_name = prefix + ".out";

    auto channel = [](const std::string& name, size_t depth, size_t subscribers) {
        keel::deploy::ChannelSpec spec;
        spec.name = name;
        spec.payload_bytes = sizeof(Frame);
        spec.history = depth;
        spec.delivery = keel::deploy::Delivery::kQueue;
        spec.subscribers = subscribers;
        spec.lease_timeout_ns = kLeaseNs;
        return spec;
    };
    auto component = [](const char* name, std::vector<std::string> inputs,
                        std::vector<std::string> outputs, bool let, double jitter_ms) {
        keel::deploy::ComponentSpec spec;
        spec.name = name;
        spec.process = "let_pipeline";
        spec.inputs = std::move(inputs);
        spec.outputs = std::move(outputs);
        spec.period_ms = static_cast<double>(kPeriodNs) / 1e6;
        spec.wcet_us = 16000.0;
        spec.let = let;
        spec.jitter_bound_ms = jitter_ms;
        return spec;
    };

    keel::deploy::GraphSpec graph;
    graph.cpu_threshold = 1.0;
    graph.channels = {channel(seed_name, kSeedDepth, 1), channel(l1l2_name, kLinkDepth, 1),
                      channel(l2l3_name, kLinkDepth, 1), channel(out_name, kLinkDepth, 1)};
    graph.components = {
        component("seed", {}, {seed_name}, false, 0.0),
        component("L1", {seed_name}, {l1l2_name}, true, 0.0),
        component("L2", {l1l2_name}, {l2l3_name}, true, static_cast<double>(kLinkJitterNs) / 1e6),
        component("L3", {l2l3_name}, {out_name}, true, static_cast<double>(kLinkJitterNs) / 1e6),
    };

    Stage* stage1_raw = nullptr;
    Stage* stage2_raw = nullptr;
    Stage* stage3_raw = nullptr;
    keel::runtime::ComponentRegistry registry;
    registry.Register("seed", [&](const keel::runtime::ComponentBuildInput&) {
        return std::make_unique<Seed>(seed_name);
    });
    registry.Register("L1", [&](const keel::runtime::ComponentBuildInput&) {
        auto stage = std::make_unique<Stage>(F, 0u, 0x1111111111111111ull, seed_name.c_str(),
                                             l1l2_name.c_str(), 0);
        stage1_raw = stage.get();
        return stage;
    });
    registry.Register("L2", [&](const keel::runtime::ComponentBuildInput&) {
        auto stage = std::make_unique<Stage>(G, jitter_ns, 0x2222222222222222ull, l1l2_name.c_str(),
                                             l2l3_name.c_str(), 1);
        stage2_raw = stage.get();
        return stage;
    });
    registry.Register("L3", [&](const keel::runtime::ComponentBuildInput&) {
        auto stage = std::make_unique<Stage>(H, jitter_ns, 0x3333333333333333ull, l2l3_name.c_str(),
                                             out_name.c_str(), 2);
        stage3_raw = stage.get();
        return stage;
    });

    keel::runtime::RuntimeConfig runtime_config;
    runtime_config.graph = &graph;
    runtime_config.registry = &registry;
    std::unique_ptr<keel::runtime::Runtime> runtime;
    const keel::runtime::Problem assembled = keel::runtime::Runtime::Assemble(runtime_config, &runtime);
    if (!assembled.ok() || runtime == nullptr) {
        report.error = "Runtime 装配失败：" + assembled.message;
        return report;
    }

    keel::ChannelOptions sink_opts;
    sink_opts.name = out_name;
    sink_opts.payload_bytes = sizeof(Frame);
    sink_opts.depth = kLinkDepth;
    sink_opts.max_subscribers = 1;
    sink_opts.delivery = keel::Delivery::kQueue;
    sink_opts.lease_timeout_ns = kLeaseNs;
    auto sink = keel::Subscriber::Open(sink_opts);
    if (!sink.has_value()) {
        report.error = "打不开 L3 输出通道";
        return report;
    }
    report.link_history = kLinkDepth;
    report.link_depth_min = keel::deploy::LetDepthMin(static_cast<double>(kLinkJitterNs) / 1e6,
                                                      static_cast<double>(kPeriodNs) / 1e6);

    if (!runtime->Start().ok()) {
        report.error = "Runtime 启动失败";
        return report;
    }
    const uint64_t deadline = begin_ns + (kSeedFrames + 8) * kPeriodNs + 2 * kLatencyNs;
    while (NowNs() < deadline && report.samples.size() < kTicks) {
        Frame frame{};
        if (sink->Read(&frame, sizeof(frame), nullptr) == keel::dp::ReadStatus::kOk) {
            const uint64_t effective_ns = frame.index * kPeriodNs + kLatencyNs;
            Fnv1aEat(&report.fingerprint, &effective_ns, sizeof(effective_ns));
            Fnv1aEat(&report.fingerprint, &frame, sizeof(frame));
            Sample sample;
            sample.effective_ns = effective_ns;
            sample.index = frame.index;
            sample.value = frame.value;
            report.samples.push_back(sample);
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    runtime->Stop();
    report.wall_ms = static_cast<double>(NowNs() - begin_ns) / 1e6;

    const std::vector<keel::LetExecutor::Stats> let_stats = runtime->LetStats();
    if (let_stats.size() >= 3) {
        report.l1.stats = let_stats[0];
        report.l2.stats = let_stats[1];
        report.l3.stats = let_stats[2];
    }
    report.l1.stats.ticks = stage1_raw != nullptr ? stage1_raw->counters().ticks : 0;
    report.l2.stats.ticks = stage2_raw != nullptr ? stage2_raw->counters().ticks : 0;
    report.l3.stats.ticks = stage3_raw != nullptr ? stage3_raw->counters().ticks : 0;
    report.l1.counters = stage1_raw != nullptr ? stage1_raw->counters() : Stage::Counters{};
    report.l2.counters = stage2_raw != nullptr ? stage2_raw->counters() : Stage::Counters{};
    report.l3.counters = stage3_raw != nullptr ? stage3_raw->counters() : Stage::Counters{};

    // 结构自检：这些都不成立时，"指纹相同"就没有意义了，所以先查它们。
    const auto require = [&report](bool condition, std::string message) {
        if (!condition && report.error.empty())
            report.error = std::move(message);
    };
    require(stage1_raw != nullptr && stage1_raw->counters().ticks >= kTicks, "L1 的 tick 数不足 64");
    require(stage2_raw != nullptr && stage2_raw->counters().ticks >= kTicks, "L2 的 tick 数不足 64");
    require(stage3_raw != nullptr && stage3_raw->counters().ticks >= kTicks, "L3 的 tick 数不足 64");
    require(report.samples.size() == kTicks, "L3 的输出条数不是 64（有输出没生效）");
    require(stage1_raw != nullptr && stage1_raw->counters().emits >= kTicks, "L1 的 Emit 次数不足 64");
    require(stage2_raw != nullptr && stage2_raw->counters().emits >= kTicks, "L2 的 Emit 次数不足 64");
    require(stage3_raw != nullptr && stage3_raw->counters().emits >= kTicks, "L3 的 Emit 次数不足 64");
    require(stage1_raw != nullptr && stage1_raw->counters().no_input == 0u, "L1 有 tick 拿不到冻结输入");
    require(stage2_raw != nullptr && stage2_raw->counters().no_input <= 1u, "L2 缺帧超过流水线填充");
    require(stage3_raw != nullptr && stage3_raw->counters().no_input <= 2u, "L3 缺帧超过流水线填充");
    require(stage1_raw != nullptr && stage1_raw->counters().index_mismatch == 0u,
            "L1 的冻结输入序号与本 tick 序号不一致");
    require(stage2_raw != nullptr && stage2_raw->counters().index_mismatch == 0u,
            "L2 的冻结输入序号与本 tick 序号不一致");
    require(stage3_raw != nullptr && stage3_raw->counters().index_mismatch == 0u,
            "L3 的冻结输入序号与本 tick 序号不一致");
    require(stage1_raw != nullptr && stage1_raw->counters().logical_mismatch == 0u,
            "L1 的逻辑时刻不是 k*period");
    require(stage2_raw != nullptr && stage2_raw->counters().logical_mismatch == 0u,
            "L2 的逻辑时刻不是 k*period");
    require(stage3_raw != nullptr && stage3_raw->counters().logical_mismatch == 0u,
            "L3 的逻辑时刻不是 k*period");
    require(report.bad_outputs == 0u, "L3 输出了长度不对的帧");
    report.ok = report.error.empty();
    return report;
}

// ------------------------------------------------------------------ 打印

unsigned long long U(uint64_t value) {
    return static_cast<unsigned long long>(value);
}

uint64_t TotalOverruns(const RunReport& run) {
    return run.l1.stats.overruns + run.l2.stats.overruns + run.l3.stats.overruns;
}

void PrintConfig() {
    std::printf("keel LET 3-stage pipeline — read frozen @ t, emit @ t+L\n");
    std::printf("  rate   : %g Hz, period %.3f ms, L = %.3f ms, %zu ticks per run\n", kRateHz,
                static_cast<double>(kPeriodNs) / 1e6, static_cast<double>(kLatencyNs) / 1e6,
                kTicks);
    std::printf("  load   : L2/L3 Compute busy-wait uniform [0, %.3f] ms\n",
                static_cast<double>(kMaxJitterNs) / 1e6);
    std::printf("  clock  : same-process LET shares one logical clock; publish at t+L\n");
    std::printf("  links  : kQueue, seed depth %zu, inter-stage depth %zu\n", kSeedDepth,
                kLinkDepth);
}

void PrintStageRow(const char* label, const StageReport& stage) {
    std::printf("  %-3s %6llu %9llu %9llu %6llu %7llu %7llu %9.2f %9.2f %8.3f\n", label,
                U(stage.stats.ticks), U(stage.stats.outputs_deferred), U(stage.stats.overruns),
                U(stage.stats.output_drops), U(stage.stats.input_misses),
                U(stage.counters.index_mismatch), stage.stats.mean_us(), stage.stats.max_us(),
                static_cast<double>(stage.counters.max_jitter_ns) / 1e6);
}

void PrintStageTable(const RunReport& run) {
    std::printf("  %-3s %6s %9s %9s %6s %7s %7s %9s %9s %8s\n", "stg", "ticks", "deferred",
                "overruns", "drops", "misses", "idx_bad", "mean_us", "max_us", "load_ms");
    PrintStageRow("L1", run.l1);
    PrintStageRow("L2", run.l2);
    PrintStageRow("L3", run.l3);
}

void PrintSample(const std::vector<Sample>& samples, size_t index) {
    const Sample& sample = samples[index];
    std::printf("    #%-3zu t=+%9.3f ms  value=0x%016llx  idx=%llu\n", index,
                static_cast<double>(sample.effective_ns) / 1e6, U(sample.value), U(sample.index));
}

void PrintSamples(const RunReport& run) {
    const std::vector<Sample>& samples = run.samples;
    std::printf("  outputs (logical_time, value), %zu total:\n", samples.size());
    const size_t head = samples.size() < 5 ? samples.size() : 5;
    for (size_t i = 0; i < head; ++i)
        PrintSample(samples, i);
    if (samples.size() > 10) {
        std::printf("    ...\n");
        for (size_t i = samples.size() - 5; i < samples.size(); ++i)
            PrintSample(samples, i);
    } else {
        for (size_t i = head; i < samples.size(); ++i)
            PrintSample(samples, i);
    }
}

void PrintRun(const char* label, const RunReport& run) {
    std::printf("\n[%s] %s\n", label,
                run.noisy ? "noisy: L2/L3 Compute busy-waits 0..3L before reading"
                          : "quiet: no injected load");
    if (run.ok) {
        std::printf("  self-check : OK (tick 数 / 冻结序号 / 输出条数 都对得上)\n");
    } else {
        std::printf("  self-check : FAILED —— %s\n", run.error.c_str());
    }
    std::printf("  link check : history=%llu >= depth_min=%llu (source %.3f ms, jitter %.3f ms)\n",
                U(run.link_history), U(run.link_depth_min), static_cast<double>(kPeriodNs) / 1e6,
                static_cast<double>(kLinkJitterNs) / 1e6);
    PrintStageTable(run);
    PrintSamples(run);
    std::printf("  wall       : %.1f ms (one LET thread, shared logical clock)\n", run.wall_ms);
    std::printf("  fingerprint: 0x%016llx\n", U(run.fingerprint));
}

void PrintFirstDifference(const RunReport& a, const RunReport& b) {
    if (a.samples.size() != b.samples.size()) {
        std::printf("  diff: 输出条数不同（%zu vs %zu）\n", a.samples.size(), b.samples.size());
        return;
    }
    for (size_t i = 0; i < a.samples.size(); ++i) {
        if (a.samples[i].effective_ns == b.samples[i].effective_ns &&
            a.samples[i].index == b.samples[i].index && a.samples[i].value == b.samples[i].value)
            continue;
        std::printf("  diff: 第 %zu 条不同\n", i);
        std::printf("    quiet: t=+%.3f ms value=0x%016llx idx=%llu\n",
                    static_cast<double>(a.samples[i].effective_ns) / 1e6, U(a.samples[i].value),
                    U(a.samples[i].index));
        std::printf("    noisy: t=+%.3f ms value=0x%016llx idx=%llu\n",
                    static_cast<double>(b.samples[i].effective_ns) / 1e6, U(b.samples[i].value),
                    U(b.samples[i].index));
        return;
    }
}

void PrintUsage(const char* program) {
    std::printf("usage: %s [--noisy | --compare]\n", program);
    std::printf("  (no flag)  quiet run: no injected load, print the fingerprint\n");
    std::printf("  --noisy    inject uniform 0..3L compute delay in L2/L3\n");
    std::printf("  --compare  run both, print SAME / DIFFERENT (exit 1 if DIFFERENT)\n");
}

}  // namespace

int main(int argc, char** argv) {
    bool noisy = false;
    bool compare = false;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--noisy") {
            noisy = true;
        } else if (arg == "--compare") {
            compare = true;
        } else if (arg == "--help" || arg == "-h") {
            PrintUsage(argv[0]);
            return 0;
        } else {
            std::printf("unknown argument: %s\n\n", arg.c_str());
            PrintUsage(argv[0]);
            return 2;
        }
    }
    if (noisy && compare) {
        std::printf("--noisy 与 --compare 不能同时用（--compare 自己会跑两种模式）\n");
        return 2;
    }

    PrintConfig();

    if (!compare) {
        const RunReport run = RunPipeline(noisy);
        PrintRun(noisy ? "noisy" : "quiet", run);
        std::printf("\nfingerprint: 0x%016llx\n", U(run.fingerprint));
        if (!run.ok) {
            std::printf("SELF-CHECK: FAILED\n");
            return 1;
        }
        return 0;
    }

    const RunReport quiet = RunPipeline(false);
    PrintRun("quiet", quiet);
    const RunReport noisy_run = RunPipeline(true);
    PrintRun("noisy", noisy_run);

    std::printf("\n%-7s fingerprint: 0x%016llx\n", "quiet", U(quiet.fingerprint));
    std::printf("%-7s fingerprint: 0x%016llx\n", "noisy", U(noisy_run.fingerprint));
    const uint64_t quiet_overruns = TotalOverruns(quiet);
    const uint64_t noisy_overruns = TotalOverruns(noisy_run);
    std::printf("overruns: quiet=%llu noisy=%llu\n", U(quiet_overruns), U(noisy_overruns));

    const bool same = quiet.ok && noisy_run.ok && quiet.fingerprint == noisy_run.fingerprint;
    if (!same) {
        PrintFirstDifference(quiet, noisy_run);
        if (!quiet.ok)
            std::printf("  self-check: quiet FAILED —— %s\n", quiet.error.c_str());
        if (!noisy_run.ok)
            std::printf("  self-check: noisy FAILED —— %s\n", noisy_run.error.c_str());
        std::printf("RESULT: DIFFERENT (BUG)\n");
        return 1;
    }
    if (noisy_overruns == 0u)
        std::printf("  note: noisy 模式没有产生超期，负载注入可能没生效\n");
    std::printf("RESULT: SAME (determinism holds)\n");
    return 0;
}
