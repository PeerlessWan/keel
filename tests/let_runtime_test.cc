// 产品 LET：Runtime 驱动 LetExecutor。同一输入、注入延迟后指纹一致；
// header 上未来 t_capture 本拍不入选；跨进程 LET 需要 tai；LET 反馈环放行。

#include "keel/channel.h"
#include "keel/let.h"
#include "keel/let_epoch.h"
#include "keel/pal/clock.h"
#include "keel/runtime.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <unistd.h>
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

constexpr uint64_t kPeriodNs = 20000000;
constexpr size_t kFrames = 8;

struct Frame {
    uint64_t index;
    uint64_t value;
};

uint64_t Mix(uint64_t x) { return x * 0x9e3779b97f4a7c15ull + 1; }

class Seed final : public keel::Component {
public:
    explicit Seed(std::string channel) : channel_(std::move(channel)) {}
    bool Configure(keel::ComponentContext& ctx) override {
        out_ = ctx.Publish(channel_.c_str());
        return out_ != nullptr;
    }
    bool Activate() override {
        for (size_t i = 0; i < kFrames; ++i) {
            Frame frame{i, Mix(i)};
            if (out_ == nullptr || !out_->Publish(&frame, sizeof frame)) {
                return false;
            }
        }
        return true;
    }
    bool Step() override { return true; }

private:
    std::string channel_;
    keel::Publisher* out_ = nullptr;
};

class Stage final : public keel::Component {
public:
    Stage(std::string in, std::string out, uint64_t jitter_ns, uint64_t seed)
        : in_(std::move(in)), out_name_(std::move(out)), jitter_ns_(jitter_ns), random_(seed) {}
    bool Configure(keel::ComponentContext& ctx) override {
        input_ = ctx.Subscribe(in_.c_str());
        output_ = ctx.Publish(out_name_.c_str());
        return input_ != nullptr && output_ != nullptr;
    }
    bool Step() override {
        if (jitter_ns_ != 0) {
            random_ ^= random_ >> 12;
            random_ ^= random_ << 25;
            random_ ^= random_ >> 27;
            const uint64_t wait = (random_ * 0x2545F4914F6CDD1Dull) % (jitter_ns_ + 1);
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(wait);
            while (std::chrono::steady_clock::now() < deadline) {
            }
        }
        Frame in{};
        if (input_ != nullptr &&
            input_->Read(&in, sizeof in) == keel::dp::ReadStatus::kOk) {
            Frame out{in.index, Mix(in.value)};
            if (output_ != nullptr) {
                (void)output_->Publish(&out, sizeof out);
            }
            samples_.push_back(out);
        }
        return true;
    }
    const std::vector<Frame>& samples() const { return samples_; }

private:
    std::string in_;
    std::string out_name_;
    keel::Subscriber* input_ = nullptr;
    keel::Publisher* output_ = nullptr;
    uint64_t jitter_ns_ = 0;
    uint64_t random_ = 1;
    std::vector<Frame> samples_;
};

uint64_t RunOnce(bool noisy, std::vector<Frame>* samples) {
    static int serial = 0;
    const std::string prefix = "letrt." + std::to_string(::getpid()) + "." + std::to_string(++serial);
    const std::string seed = prefix + ".seed";
    const std::string mid = prefix + ".mid";
    const std::string out = prefix + ".out";

    auto channel = [](const std::string& name) {
        keel::deploy::ChannelSpec spec;
        spec.name = name;
        spec.payload_bytes = sizeof(Frame);
        spec.history = 32;
        spec.delivery = keel::deploy::Delivery::kQueue;
        spec.subscribers = 1;
        return spec;
    };
    auto component = [](const char* name, std::vector<std::string> inputs,
                        std::vector<std::string> outputs, bool let) {
        keel::deploy::ComponentSpec spec;
        spec.name = name;
        spec.process = "p";
        spec.inputs = std::move(inputs);
        spec.outputs = std::move(outputs);
        spec.period_ms = static_cast<double>(kPeriodNs) / 1e6;
        spec.wcet_us = 6000;
        spec.let = let;
        spec.jitter_bound_ms = 20;
        return spec;
    };

    keel::deploy::GraphSpec graph;
    graph.cpu_threshold = 1.0;
    graph.channels = {channel(seed), channel(mid), channel(out)};
    graph.components = {component("seed", {}, {seed}, false),
                        component("L1", {seed}, {mid}, true),
                        component("L2", {mid}, {out}, true)};

    Stage* l2 = nullptr;
    keel::runtime::ComponentRegistry registry;
    registry.Register("seed", [&](const keel::runtime::ComponentBuildInput&) {
        return std::make_unique<Seed>(seed);
    });
    registry.Register("L1", [&](const keel::runtime::ComponentBuildInput&) {
        return std::make_unique<Stage>(seed, mid, noisy ? 5000000ull : 0, 1);
    });
    registry.Register("L2", [&](const keel::runtime::ComponentBuildInput&) {
        auto stage = std::make_unique<Stage>(mid, out, noisy ? 5000000ull : 0, 2);
        l2 = stage.get();
        return stage;
    });

    keel::runtime::RuntimeConfig config;
    config.graph = &graph;
    config.registry = &registry;
    std::unique_ptr<keel::runtime::Runtime> runtime;
    const auto assembled = keel::runtime::Runtime::Assemble(config, &runtime);
    if (!assembled.ok()) {
        std::printf("assemble: %s\n", assembled.message.c_str());
    }
    CHECK(assembled.ok());
    CHECK(runtime != nullptr);
    if (runtime == nullptr) {
        return 0;
    }
    CHECK(runtime->Start().ok());
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    while (std::chrono::steady_clock::now() < deadline &&
           (l2 == nullptr || l2->samples().size() < kFrames)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    runtime->Stop();
    uint64_t hash = 1469598103934665603ull;
    if (l2 != nullptr) {
        *samples = l2->samples();
        for (const Frame& frame : *samples) {
            hash ^= frame.index;
            hash *= 1099511628211ull;
            hash ^= frame.value;
            hash *= 1099511628211ull;
        }
    }
    return hash;
}

void TestFingerprint() {
    std::vector<Frame> quiet;
    std::vector<Frame> noisy;
    const uint64_t a = RunOnce(false, &quiet);
    const uint64_t b = RunOnce(true, &noisy);
    CHECK(quiet.size() == kFrames);
    CHECK(noisy.size() == kFrames);
    CHECK(a == b);
}

void TestFutureCapture() {
    keel::ChannelOptions opts;
    opts.name = std::string("let_hdr_") + std::to_string(::getpid());
    opts.payload_bytes = sizeof(Frame);
    opts.depth = 8;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    uint64_t capture = 1000;
    opts.now_ns = []() -> uint64_t { return 5000; };
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    Frame frame{1, 2};
    CHECK(pub->Publish(&frame, sizeof frame));

    class Sink final : public keel::LetComponent {
    public:
        int seen = 0;
        void Compute(uint64_t) override {
            if (context()->InputValid(0)) {
                ++seen;
            }
        }
    };
    keel::LetExecutor::Config cfg;
    cfg.name = "hdr";
    cfg.rate_hz = 100.0;
    cfg.latency_ns = 10000000;
    keel::LetExecutor executor(cfg);
    std::string error;
    CHECK(executor.AddInput(std::make_unique<keel::Subscriber>(std::move(*sub)), 10000000, 0,
                            &error));
    auto sink = std::make_unique<Sink>();
    Sink* raw = sink.get();
    executor.SetComponent(std::move(sink));
    executor.SetRunStart(0);
    CHECK(executor.FreezeAndCompute(1000));
    CHECK(raw->seen == 0);
    CHECK(executor.FreezeAndCompute(5000));
    CHECK(raw->seen == 1);
    (void)capture;
}

void TestCrossProcessAndCycle() {
    keel::deploy::GraphSpec graph;
    graph.cpu_threshold = 1.0;
    keel::deploy::ChannelSpec channel;
    channel.name = "c";
    channel.payload_bytes = 8;
    channel.history = 8;
    channel.delivery = keel::deploy::Delivery::kQueue;
    channel.subscribers = 1;
    graph.channels = {channel};
    keel::deploy::ComponentSpec a;
    a.name = "a";
    a.process = "p1";
    a.outputs = {"c"};
    a.period_ms = 10;
    a.wcet_us = 100;
    a.let = true;
    keel::deploy::ComponentSpec b;
    b.name = "b";
    b.process = "p2";
    b.inputs = {"c"};
    b.period_ms = 10;
    b.wcet_us = 100;
    b.let = true;
    graph.components = {a, b};
    const auto diagnostics = keel::deploy::Validate(graph);
    bool cross = false;
    for (const auto& d : diagnostics) {
        if (d.code == "E_LET_CROSS_PROCESS") {
            cross = true;
        }
    }
    CHECK(cross);
    graph.time_base = "tai";
    bool cross_tai = false;
    for (const auto& d : keel::deploy::Validate(graph)) {
        if (d.code == "E_LET_CROSS_PROCESS") {
            cross_tai = true;
        }
    }
    CHECK(!cross_tai);

    keel::deploy::GraphSpec cycle;
    cycle.cpu_threshold = 1.0;
    keel::deploy::ChannelSpec c1 = channel;
    c1.name = "ab";
    keel::deploy::ChannelSpec c2 = channel;
    c2.name = "ba";
    cycle.channels = {c1, c2};
    keel::deploy::ComponentSpec left;
    left.name = "left";
    left.process = "p";
    left.inputs = {"ba"};
    left.outputs = {"ab"};
    left.period_ms = 10;
    left.wcet_us = 100;
    left.let = true;
    left.jitter_bound_ms = 10;
    keel::deploy::ComponentSpec right = left;
    right.name = "right";
    right.inputs = {"ab"};
    right.outputs = {"ba"};
    cycle.components = {left, right};

    class Nop final : public keel::Component {
    public:
        bool Step() override { return true; }
    };
    keel::runtime::ComponentRegistry registry;
    registry.Register("left", [](const keel::runtime::ComponentBuildInput&) {
        return std::make_unique<Nop>();
    });
    registry.Register("right", [](const keel::runtime::ComponentBuildInput&) {
        return std::make_unique<Nop>();
    });
    keel::runtime::RuntimeConfig config;
    config.graph = &cycle;
    config.registry = &registry;
    std::unique_ptr<keel::runtime::Runtime> runtime;
    bool feedback = false;
    bool cycle_error = false;
    for (const auto& d : keel::deploy::Validate(cycle)) {
        if (d.code == "W_LET_FEEDBACK_LOOP") {
            feedback = true;
        }
        if (d.code == "E_CYCLE") {
            cycle_error = true;
        }
    }
    CHECK(feedback);
    CHECK(!cycle_error);
    const auto problem = keel::runtime::Runtime::Assemble(config, &runtime);
    CHECK(problem.ok());
    if (runtime != nullptr) {
        runtime->Stop();
    }

    keel::deploy::GraphSpec combo = cycle;
    combo.components[0].let = false;
    combo.components[1].let = false;
    bool combo_cycle = false;
    for (const auto& d : keel::deploy::Validate(combo)) {
        if (d.code == "E_CYCLE") {
            combo_cycle = true;
        }
    }
    CHECK(combo_cycle);
}

void TestTaiCaptureClock() {
    keel::ChannelOptions options;
    options.name = "tai.cap." + std::to_string(::getpid());
    options.payload_bytes = 8;
    options.depth = 4;
    options.delivery = keel::Delivery::kQueue;
    options.header = true;
    options.clock_id = 2;
    options.now_ns = []() -> uint64_t {
        uint64_t ns = 0;
        return keel::pal::TryTaiNs(&ns) ? ns : 0;
    };
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher.has_value() || !subscriber.has_value()) {
        return;
    }
    const uint64_t before = keel::pal::TaiNs();
    uint64_t payload = 7;
    CHECK(publisher->Publish(&payload, sizeof payload));
    uint64_t out = 0;
    CHECK(subscriber->Read(&out, sizeof out) == keel::dp::ReadStatus::kOk);
    const uint64_t after = keel::pal::TaiNs();
    const uint64_t captured = subscriber->last_header().t_capture_ns;
    CHECK(before > 0);
    CHECK(captured >= before);
    CHECK(captured <= after + 1000000ull);
    CHECK(subscriber->last_header().clock_id == 2u);
}

void TestCrossProcessLetGate() {
    const std::string name = "let.xproc." + std::to_string(::getpid());
    keel::ChannelOptions options;
    options.name = name;
    options.payload_bytes = 8;
    options.depth = 4;
    options.delivery = keel::Delivery::kQueue;
    options.header = true;
    options.clock_id = 2;
    options.now_ns = []() -> uint64_t {
        uint64_t ns = 0;
        return keel::pal::TryTaiNs(&ns) ? ns : 0;
    };
    auto publisher = keel::Publisher::Create(options);
    CHECK(publisher.has_value());
    if (!publisher.has_value()) {
        return;
    }
    publisher->ArmLogicalHold();
    int ready[2] = {-1, -1};
    CHECK(::pipe(ready) == 0);
    const pid_t child = ::fork();
    CHECK(child >= 0);
    if (child == 0) {
        ::close(ready[0]);
        auto subscriber = keel::Subscriber::Open(options);
        if (!subscriber.has_value()) {
            _exit(2);
        }
        const char ready_byte = 1;
        if (::write(ready[1], &ready_byte, 1) != 1) {
            _exit(5);
        }
        uint64_t out = 0;
        const uint64_t begin = keel::pal::MonotonicNs();
        while (keel::pal::MonotonicNs() - begin < 500000000ull) {
            if (subscriber->Read(&out, sizeof out) == keel::dp::ReadStatus::kOk) {
                _exit(out == 42 ? 0 : 3);
            }
        }
        _exit(4);
    }
    ::close(ready[1]);
    char ok = 0;
    CHECK(::read(ready[0], &ok, 1) == 1);
    uint64_t payload = 42;
    CHECK(publisher->Publish(&payload, sizeof payload));
    uint64_t held = 0;
    {
        auto probe = keel::Subscriber::Open(options);
        CHECK(probe.has_value());
        if (probe.has_value()) {
            CHECK(probe->Read(&held, sizeof held) != keel::dp::ReadStatus::kOk);
        }
    }
    keel::LetEpoch epoch;
    std::string error;
    CHECK(epoch.OpenOrCreate(&error));
    uint64_t tai = 0;
    CHECK(keel::pal::TryTaiNs(&tai));
    CHECK(epoch.PublishOrWait(tai, 1000000000ull, &error) != 0);
    CHECK(publisher->ReleaseLogicalHold());
    int status = 0;
    CHECK(::waitpid(child, &status, 0) == child);
    if (!(WIFEXITED(status) && WEXITSTATUS(status) == 0)) {
        std::printf("  LET xproc child status=%d exited=%d code=%d\n", status,
                    WIFEXITED(status) ? 1 : 0, WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    ::close(ready[0]);
}

}  // namespace

int main() {
    TestFingerprint();
    TestFutureCapture();
    TestCrossProcessAndCycle();
    TestTaiCaptureClock();
    TestCrossProcessLetGate();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("let_runtime_test ok\n");
    return 0;
}
