// 未测指标的 as-measured 采集。catalog 条件（隔离核 / FIFO / 5 进程 W4）不满足时
// 仍打印数字，由台账标 conditions_delta。用法：
//   fill_metrics            # 全套，墙钟约 2–4 min
//   fill_metrics --quick    # 缩短样本，给冒烟

#include "keel/channel.h"
#include "keel/context.h"
#include "keel/discovery.h"
#include "keel/gateway.h"
#include "keel/let.h"
#include "keel/pal/clock.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {

bool g_quick = false;

std::string Tag() {
    return std::to_string(static_cast<int>(::getpid()));
}

uint64_t Percentile(std::vector<uint64_t>* v, double q) {
    if (v->empty()) {
        return 0;
    }
    std::sort(v->begin(), v->end());
    const size_t idx = static_cast<size_t>((v->size() - 1) * q);
    return (*v)[idx];
}

uint64_t HashBytes(const void* data, size_t len, uint64_t seed) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint64_t hash = seed;
    for (size_t i = 0; i < len; ++i) {
        hash ^= bytes[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

uint64_t RssKb() {
    FILE* f = std::fopen("/proc/self/statm", "r");
    if (f == nullptr) {
        return 0;
    }
    unsigned long size = 0;
    unsigned long rss = 0;
    const int n = std::fscanf(f, "%lu %lu", &size, &rss);
    std::fclose(f);
    if (n != 2) {
        return 0;
    }
    const long page = sysconf(_SC_PAGESIZE);
    return static_cast<uint64_t>(rss) * static_cast<uint64_t>(page) / 1024ull;
}

class EchoLet : public keel::LetComponent {
public:
    void Compute(uint64_t) override {
        keel::LetContext* ctx = context();
        if (ctx == nullptr || !ctx->InputValid(0)) {
            return;
        }
        (void)ctx->Emit(ctx->InputData(0), ctx->InputSize(0));
    }
};

uint64_t RunLetOnce(const std::string& in_name, const std::string& out_name, int frames) {
    keel::ChannelOptions in;
    in.name = in_name;
    in.payload_bytes = 16;
    in.depth = 64;
    in.delivery = keel::Delivery::kQueue;
    in.max_subscribers = 2;
    keel::ChannelOptions out = in;
    out.name = out_name;

    auto pub_in = keel::Publisher::Create(in);
    auto sub_in = keel::Subscriber::Open(in);
    auto pub_out = keel::Publisher::Create(out);
    if (!pub_in.has_value() || !sub_in.has_value() || !pub_out.has_value()) {
        return 0;
    }
    uint8_t frame[16];
    for (int i = 0; i < frames; ++i) {
        std::memset(frame, 0, sizeof(frame));
        const uint64_t seq = static_cast<uint64_t>(i + 1);
        std::memcpy(frame, &seq, sizeof(seq));
        if (!pub_in->Publish(frame, sizeof(frame))) {
            return 0;
        }
    }

    keel::LetExecutor::Config cfg;
    cfg.name = "echo";
    cfg.rate_hz = 100.0;
    cfg.latency_ns = 10ull * 1000 * 1000;
    keel::LetExecutor let(cfg);
    std::string error;
    auto sub_ptr = std::make_unique<keel::Subscriber>(std::move(*sub_in));
    if (!let.AddInput(std::move(sub_ptr), 10ull * 1000 * 1000, 0, &error)) {
        std::printf("fill_metrics let AddInput: %s\n", error.c_str());
        return 0;
    }
    auto pub_ptr = std::make_unique<keel::Publisher>(std::move(*pub_out));
    if (!let.AddOutput(std::move(pub_ptr), &error)) {
        std::printf("fill_metrics let AddOutput: %s\n", error.c_str());
        return 0;
    }
    uint64_t hash = 1469598103934665603ull;
    let.SetComponent(std::make_unique<EchoLet>());
    let.SetOutputSink([&](uint64_t effective, const void* data, size_t len) {
        hash = HashBytes(&effective, sizeof(effective), hash);
        hash = HashBytes(data, len, hash);
    });
    (void)let.Run(std::chrono::milliseconds(frames * 10 + 50));
    return hash;
}

void MeasureDet() {
    const int runs = g_quick ? 8 : 100;
    const int frames = 20;
    uint64_t first = 0;
    int same = 0;
    for (int i = 0; i < runs; ++i) {
        const std::string tag = Tag() + "." + std::to_string(i);
        const uint64_t hash = RunLetOnce("fm.det.in." + tag, "fm.det.out." + tag, frames);
        if (hash == 0) {
            std::printf("M-DET-01 run=%d failed\n", i);
            return;
        }
        if (i == 0) {
            first = hash;
        }
        if (hash == first) {
            ++same;
        }
    }
    const double ratio = static_cast<double>(same) / static_cast<double>(runs);
    std::printf("M-DET-01 samples=%d same=%d ratio=%.4f hash=%llu\n", runs, same, ratio,
                static_cast<unsigned long long>(first));

    const int cores = static_cast<int>(std::thread::hardware_concurrency());
    const int loads[3] = {0, std::max(1, cores / 2), std::max(1, cores)};
    int diffs = 0;
    const int per = g_quick ? 2 : 10;
    for (int band = 0; band < 3; ++band) {
        std::atomic<bool> stop{false};
        std::vector<std::thread> workers;
        for (int t = 0; t < loads[band]; ++t) {
            workers.emplace_back([&stop]() {
                while (!stop.load(std::memory_order_relaxed)) {
                }
            });
        }
        for (int i = 0; i < per; ++i) {
            const std::string tag =
                Tag() + ".d2." + std::to_string(band) + "." + std::to_string(i);
            const uint64_t hash = RunLetOnce("fm.d2.in." + tag, "fm.d2.out." + tag, frames);
            if (hash != first) {
                ++diffs;
            }
        }
        stop.store(true, std::memory_order_relaxed);
        for (auto& worker : workers) {
            worker.join();
        }
    }
    std::printf("M-DET-02 diffs=%d trials=%d\n", diffs, per * 3);
}

void MeasureThr01() {
    keel::ChannelOptions opts;
    opts.name = "fm.thr01." + Tag();
    opts.payload_bytes = 64;
    opts.depth = 8;
    opts.delivery = keel::Delivery::kLatest;
    opts.max_subscribers = 1;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    if (!pub.has_value() || !sub.has_value()) {
        std::printf("M-THR-01 create failed\n");
        return;
    }
    uint8_t buf[64];
    std::memset(buf, 1, sizeof(buf));
    const uint64_t duration_ns = g_quick ? 200000000ull : 2000000000ull;
    const uint64_t t0 = keel::pal::MonotonicNs();
    uint64_t n = 0;
    uint64_t got_n = 0;
    while (keel::pal::MonotonicNs() - t0 < duration_ns) {
        if (pub->Publish(buf, sizeof(buf))) {
            ++n;
        }
        size_t got = 0;
        if (sub->Read(buf, sizeof(buf), nullptr, &got) == keel::dp::ReadStatus::kOk) {
            ++got_n;
        }
    }
    const double sec = static_cast<double>(keel::pal::MonotonicNs() - t0) / 1e9;
    const double rate = sec > 0.0 ? static_cast<double>(got_n) / sec : 0.0;
    std::printf("M-THR-01 published=%llu observed=%llu msg_per_s=%.0f seconds=%.3f\n",
                static_cast<unsigned long long>(n), static_cast<unsigned long long>(got_n), rate,
                sec);
}

void MeasureThr02() {
    constexpr int kPubs = 4;
    constexpr size_t kBytes = 1024 * 1024;
    keel::Publisher pubs[kPubs];
    keel::Subscriber subs[kPubs];
    for (int i = 0; i < kPubs; ++i) {
        keel::ChannelOptions opts;
        opts.name = "fm.thr02." + Tag() + "." + std::to_string(i);
        opts.payload_bytes = kBytes;
        opts.depth = 4;
        opts.delivery = keel::Delivery::kLatest;
        opts.max_subscribers = 1;
        auto pub = keel::Publisher::Create(opts);
        auto sub = keel::Subscriber::Open(opts);
        if (!pub.has_value() || !sub.has_value()) {
            std::printf("M-THR-02 create failed\n");
            return;
        }
        pubs[i] = std::move(*pub);
        subs[i] = std::move(*sub);
    }
    std::vector<uint8_t> buf(kBytes, 7);
    const uint64_t duration_ns = g_quick ? 200000000ull : 1000000000ull;
    const uint64_t t0 = keel::pal::MonotonicNs();
    uint64_t bytes = 0;
    while (keel::pal::MonotonicNs() - t0 < duration_ns) {
        for (int i = 0; i < kPubs; ++i) {
            if (pubs[i].Publish(buf.data(), buf.size())) {
                size_t got = 0;
                if (subs[i].Read(buf.data(), buf.size(), nullptr, &got) ==
                    keel::dp::ReadStatus::kOk) {
                    bytes += got;
                }
            }
        }
    }
    const double sec = static_cast<double>(keel::pal::MonotonicNs() - t0) / 1e9;
    const double gbps = sec > 0.0 ? (static_cast<double>(bytes) / sec) / 1e9 : 0.0;
    std::printf("M-THR-02 publishers=%d bytes=%llu gb_per_s=%.3f seconds=%.3f\n", kPubs,
                static_cast<unsigned long long>(bytes), gbps, sec);
}

void MeasureThr04() {
    const int rounds = g_quick ? 8 : 100;
    std::vector<uint64_t> samples;
    samples.reserve(static_cast<size_t>(rounds));
    for (int r = 0; r < rounds; ++r) {
        keel::deploy::GraphSpec graph;
        graph.cpu_threshold = 1.0;
        const std::string tag = Tag() + "." + std::to_string(r);
        for (int i = 0; i < 100; ++i) {
            keel::deploy::ChannelSpec channel;
            channel.name = "fm.t4." + tag + "." + std::to_string(i);
            channel.payload_bytes = 64;
            channel.history = 4;
            channel.delivery = keel::deploy::Delivery::kLatest;
            channel.subscribers = 1;
            graph.channels.push_back(channel);
            keel::deploy::ComponentSpec component;
            component.name = "c" + std::to_string(i);
            component.process = "pipe";
            component.period_ms = 1000;
            component.wcet_us = 50;
            component.outputs.push_back(channel.name);
            graph.components.push_back(component);
        }
        const uint64_t t0 = keel::pal::MonotonicNs();
        std::string error;
        auto ctx = keel::Context::Build(graph, "pipe", &error);
        if (!ctx.has_value()) {
            std::printf("M-THR-04 build failed: %s\n", error.c_str());
            return;
        }
        uint8_t buf[64] = {};
        auto* first = ctx->For("c0");
        if (first == nullptr || first->Publish(graph.channels[0].name.c_str()) == nullptr ||
            !first->Publish(graph.channels[0].name.c_str())->Publish(buf, sizeof(buf))) {
            std::printf("M-THR-04 first frame failed\n");
            return;
        }
        samples.push_back(keel::pal::MonotonicNs() - t0);
    }
    const uint64_t p99 = Percentile(&samples, 0.99);
    std::printf("M-THR-04 samples=%zu p99_ns=%llu p99_ms=%.3f\n", samples.size(),
                static_cast<unsigned long long>(p99), static_cast<double>(p99) / 1e6);
}

void MeasureThr05() {
    const int rounds = g_quick ? 8 : 100;
    std::vector<uint64_t> samples;
    samples.reserve(static_cast<size_t>(rounds));
    for (int r = 0; r < rounds; ++r) {
        const std::string reg_name = "fm.t5." + Tag() + "." + std::to_string(r);
        auto reg = keel::disc::Registry::OpenOrCreate(reg_name, 128);
        if (reg == nullptr) {
            std::printf("M-THR-05 registry failed\n");
            return;
        }
        const uint64_t t0 = keel::pal::MonotonicNs();
        for (int i = 0; i < 100; ++i) {
            keel::ChannelOptions opts;
            opts.name = reg_name + ".ch." + std::to_string(i);
            opts.payload_bytes = 64;
            opts.depth = 4;
            auto pub = keel::Publisher::Create(opts);
            if (!pub.has_value()) {
                std::printf("M-THR-05 pub failed\n");
                return;
            }
            keel::disc::ChannelInfo info = keel::disc::FromOptions(opts);
            if (!reg->Register(info)) {
                std::printf("M-THR-05 register failed\n");
                return;
            }
        }
        int found = 0;
        for (int i = 0; i < 100; ++i) {
            const std::string name = reg_name + ".ch." + std::to_string(i);
            if (reg->Find(name).has_value()) {
                ++found;
            }
        }
        if (found != 100) {
            std::printf("M-THR-05 found=%d\n", found);
            return;
        }
        samples.push_back(keel::pal::MonotonicNs() - t0);
        reg->Destroy();
    }
    const uint64_t p99 = Percentile(&samples, 0.99);
    std::printf("M-THR-05 samples=%zu p99_ns=%llu p99_ms=%.3f\n", samples.size(),
                static_cast<unsigned long long>(p99), static_cast<double>(p99) / 1e6);
}

void MeasureRes03() {
    const int rounds = g_quick ? 4 : 30;
    std::vector<uint64_t> deltas;
    for (int i = 0; i < rounds; ++i) {
        const uint64_t before = RssKb();
        keel::ChannelOptions opts;
        opts.name = "fm.res03." + Tag() + "." + std::to_string(i);
        opts.payload_bytes = 64;
        opts.depth = 4;
        auto pub = keel::Publisher::Create(opts);
        if (!pub.has_value()) {
            std::printf("M-RES-03 create failed\n");
            return;
        }
        const uint64_t after = RssKb();
        deltas.push_back(after > before ? after - before : 0);
    }
    const uint64_t p50 = Percentile(&deltas, 0.50);
    std::printf("M-RES-03 samples=%zu rss_delta_kb_p50=%llu\n", deltas.size(),
                static_cast<unsigned long long>(p50));
}

void MeasureRob02() {
    const int rounds = g_quick ? 8 : 100;
    std::vector<uint64_t> samples;
    for (int i = 0; i < rounds; ++i) {
        keel::ChannelOptions opts;
        opts.name = "fm.rob02." + Tag() + "." + std::to_string(i);
        opts.payload_bytes = 64;
        opts.depth = 4;
        const pid_t child = ::fork();
        if (child == 0) {
            auto pub = keel::Publisher::Create(opts);
            if (!pub.has_value()) {
                _exit(2);
            }
            uint8_t buf[64] = {};
            (void)pub->Publish(buf, sizeof(buf));
            for (;;) {
                ::pause();
            }
        }
        if (child < 0) {
            std::printf("M-ROB-02 fork failed\n");
            return;
        }
        usleep(20000);
        const uint64_t t0 = keel::pal::MonotonicNs();
        ::kill(child, SIGKILL);
        int status = 0;
        (void)::waitpid(child, &status, 0);
        bool recovered = false;
        for (int spin = 0; spin < 500; ++spin) {
            auto pub = keel::Publisher::Create(opts);
            if (pub.has_value()) {
                recovered = true;
                break;
            }
            usleep(1000);
        }
        const uint64_t dt = keel::pal::MonotonicNs() - t0;
        if (!recovered) {
            std::printf("M-ROB-02 recover failed trial=%d\n", i);
            return;
        }
        samples.push_back(dt);
    }
    const uint64_t p99 = Percentile(&samples, 0.99);
    std::printf("M-ROB-02 samples=%zu p99_ns=%llu p99_ms=%.3f\n", samples.size(),
                static_cast<unsigned long long>(p99), static_cast<double>(p99) / 1e6);
}

class EchoTransport : public keel::IPeerTransport {
public:
    bool Send(const std::string&, const void* data, size_t len) override {
        topic_ = "echo.in";
        payload_.assign(static_cast<const uint8_t*>(data),
                        static_cast<const uint8_t*>(data) + len);
        pending_ = true;
        return true;
    }
    bool Poll(std::string* topic, std::vector<uint8_t>* payload) override {
        if (!pending_) {
            return false;
        }
        *topic = topic_;
        *payload = payload_;
        pending_ = false;
        return true;
    }
    const char* name() const override { return "echo"; }

private:
    std::string topic_;
    std::vector<uint8_t> payload_;
    bool pending_ = false;
};

void MeasureLat10() {
    const int samples_n = g_quick ? 2000 : 60000;
    keel::ChannelOptions direct;
    direct.name = "fm.lat10.d." + Tag();
    direct.payload_bytes = 64;
    direct.depth = 8;
    direct.delivery = keel::Delivery::kQueue;
    auto dpub = keel::Publisher::Create(direct);
    auto dsub = keel::Subscriber::Open(direct);
    if (!dpub.has_value() || !dsub.has_value()) {
        std::printf("M-LAT-10 direct create failed\n");
        return;
    }
    uint8_t buf[64];
    std::vector<uint64_t> direct_lat;
    direct_lat.reserve(static_cast<size_t>(samples_n));
    for (int i = 0; i < samples_n; ++i) {
        const uint64_t t0 = keel::pal::MonotonicNs();
        std::memcpy(buf, &t0, sizeof(t0));
        (void)dpub->Publish(buf, sizeof(buf));
        size_t got = 0;
        while (dsub->Read(buf, sizeof(buf), nullptr, &got) != keel::dp::ReadStatus::kOk) {
        }
        const uint64_t now = keel::pal::MonotonicNs();
        uint64_t t_src = 0;
        std::memcpy(&t_src, buf, sizeof(t_src));
        if (now >= t_src) {
            direct_lat.push_back(now - t_src);
        }
    }

    keel::ChannelOptions out_ch = direct;
    out_ch.name = "fm.lat10.out." + Tag();
    keel::ChannelOptions in_ch = direct;
    in_ch.name = "fm.lat10.in." + Tag();
    out_ch.max_subscribers = 4;
    in_ch.max_subscribers = 4;
    auto gpub = keel::Publisher::Create(out_ch);
    if (!gpub.has_value()) {
        std::printf("M-LAT-10 gateway pub failed\n");
        return;
    }
    keel::GatewayConfig cfg;
    cfg.name = "fm";
    cfg.payload_bytes = 64;
    cfg.depth = 8;
    cfg.outbound.push_back({out_ch.name, "echo.out"});
    cfg.inbound.push_back({"echo.in", in_ch.name});
    keel::Gateway gw(cfg, std::make_unique<EchoTransport>());
    if (!gw.Start()) {
        std::printf("M-LAT-10 gateway start failed\n");
        return;
    }
    auto gsub = keel::Subscriber::Open(in_ch);
    if (!gsub.has_value()) {
        std::printf("M-LAT-10 gateway sub failed\n");
        return;
    }
    std::vector<uint64_t> gw_lat;
    gw_lat.reserve(static_cast<size_t>(samples_n));
    for (int i = 0; i < samples_n; ++i) {
        const uint64_t t0 = keel::pal::MonotonicNs();
        std::memcpy(buf, &t0, sizeof(t0));
        (void)gpub->Publish(buf, sizeof(buf));
        size_t hops = 0;
        while (gw.Poll() == 0 && hops < 1000) {
            ++hops;
        }
        size_t got = 0;
        int spins = 0;
        while (gsub->Read(buf, sizeof(buf), nullptr, &got) != keel::dp::ReadStatus::kOk) {
            (void)gw.Poll();
            if (++spins > 100000) {
                std::printf("M-LAT-10 gateway read timeout\n");
                return;
            }
        }
        const uint64_t now = keel::pal::MonotonicNs();
        uint64_t t_src = 0;
        std::memcpy(&t_src, buf, sizeof(t_src));
        if (now >= t_src) {
            gw_lat.push_back(now - t_src);
        }
    }
    const uint64_t d_p99 = Percentile(&direct_lat, 0.99);
    const uint64_t g_p99 = Percentile(&gw_lat, 0.99);
    const uint64_t extra = g_p99 > d_p99 ? g_p99 - d_p99 : 0;
    std::printf("M-LAT-10 samples=%d direct_p99_ns=%llu gateway_p99_ns=%llu extra_p99_us=%.3f\n",
                samples_n, static_cast<unsigned long long>(d_p99),
                static_cast<unsigned long long>(g_p99), static_cast<double>(extra) / 1000.0);
}

void MeasureCycles() {
    keel::ChannelOptions opts;
    opts.name = "fm.res." + Tag();
    opts.payload_bytes = 64;
    opts.depth = 8;
    opts.delivery = keel::Delivery::kQueue;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    if (!pub.has_value() || !sub.has_value()) {
        std::printf("M-RES-01 create failed\n");
        return;
    }
    uint8_t buf[64];
    std::memset(buf, 3, sizeof(buf));
    const int n = g_quick ? 20000 : 600000;
    const uint64_t t0 = keel::pal::MonotonicNs();
#if defined(__x86_64__)
    unsigned aux = 0;
    const uint64_t c0 = __builtin_ia32_rdtscp(&aux);
#endif
    int ok = 0;
    for (int i = 0; i < n; ++i) {
        if (!pub->Publish(buf, sizeof(buf))) {
            continue;
        }
        size_t got = 0;
        if (sub->Read(buf, sizeof(buf), nullptr, &got) == keel::dp::ReadStatus::kOk) {
            ++ok;
        }
    }
#if defined(__x86_64__)
    const uint64_t c1 = __builtin_ia32_rdtscp(&aux);
    const uint64_t cycles = ok == 0 ? 0 : (c1 - c0) / static_cast<uint64_t>(ok);
#else
    const uint64_t cycles = 0;
#endif
    const uint64_t dt = keel::pal::MonotonicNs() - t0;
    std::printf("M-RES-01 samples=%d cycles_per_msg=%llu ns_per_msg=%.1f\n", ok,
                static_cast<unsigned long long>(cycles),
                ok == 0 ? 0.0 : static_cast<double>(dt) / static_cast<double>(ok));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--quick") == 0) {
        g_quick = true;
    }
    if (argc > 1 && std::strcmp(argv[1], "--cycles") == 0) {
        MeasureCycles();
        return 0;
    }
    MeasureDet();
    MeasureThr01();
    MeasureThr02();
    MeasureThr04();
    MeasureThr05();
    MeasureRes03();
    MeasureRob02();
    MeasureLat10();
    MeasureCycles();
    return 0;
}
