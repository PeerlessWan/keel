// M-CMP-02：AOT 静态装配与运行时 YAML GraphSpec 的每消息耗时对照。
// 口径：同一条 5 级转发。运行时路径每跳按名字查表；AOT 路径缓存 Publisher/Subscriber
// 指针。收益不到 5% 则保留运行时路径。

#include "keel/context.h"
#include "keel/pal/clock.h"
#include "keel/yaml.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unistd.h>
#include <vector>

namespace {

uint64_t Cycles() {
#if defined(__x86_64__)
    unsigned aux = 0;
    return __builtin_ia32_rdtscp(&aux);
#else
    return keel::pal::MonotonicNs();
#endif
}

std::string ChannelName(const char* tag, int i) {
    return std::string("aot.") + tag + "." + std::to_string(static_cast<int>(::getpid())) + "." +
           std::to_string(i);
}

keel::deploy::GraphSpec MakeGraph(const char* tag) {
    keel::deploy::GraphSpec graph;
    graph.cpu_threshold = 1.0;
    for (int i = 0; i < 5; ++i) {
        keel::deploy::ChannelSpec channel;
        channel.name = ChannelName(tag, i);
        channel.payload_bytes = 64;
        channel.history = 8;
        channel.delivery = keel::deploy::Delivery::kQueue;
        channel.subscribers = 1;
        graph.channels.push_back(channel);
    }
    for (int i = 0; i < 5; ++i) {
        keel::deploy::ComponentSpec component;
        component.name = std::string("s") + std::to_string(i);
        component.process = "pipe";
        component.period_ms = 10;
        component.wcet_us = 100;
        if (i > 0) {
            component.inputs.push_back(ChannelName(tag, i - 1));
        }
        component.outputs.push_back(ChannelName(tag, i));
        graph.components.push_back(component);
    }
    return graph;
}

std::string MakeYaml(const char* tag) {
    std::string yaml = "version: 1\ncpu_threshold: 1.0\nprocesses:\n  pipe:\n    memory_bytes: 1048576\nchannels:\n";
    for (int i = 0; i < 5; ++i) {
        yaml += "  - name: " + ChannelName(tag, i) +
                "\n    payload_bytes: 64\n    history: 8\n    delivery: queue\n    subscribers: 1\n";
    }
    yaml += "components:\n";
    for (int i = 0; i < 5; ++i) {
        yaml += "  - name: s" + std::to_string(i) + "\n    process: pipe\n    period_ms: 10\n    wcet_us: 100\n";
        if (i > 0) {
            yaml += "    inputs: [" + ChannelName(tag, i - 1) + "]\n";
        }
        yaml += "    outputs: [" + ChannelName(tag, i) + "]\n";
    }
    return yaml;
}

uint64_t RunRuntime(int frames) {
    const std::string yaml = MakeYaml("rt");
    keel::deploy::GraphSpec graph;
    std::vector<keel::yaml::ParseError> errors;
    if (!keel::yaml::ParseDeploymentYaml(yaml, &graph, &errors)) {
        std::printf("aot_cmp yaml parse failed\n");
        return 0;
    }
    std::string error;
    auto ctx = keel::Context::Build(graph, "pipe", &error);
    if (!ctx.has_value()) {
        std::printf("aot_cmp runtime build failed: %s\n", error.c_str());
        return 0;
    }
    std::vector<uint8_t> buf(64, 1);
    const uint64_t t0 = Cycles();
    for (int n = 0; n < frames; ++n) {
        keel::ComponentContext* src = ctx->For("s0");
        keel::Publisher* src_pub =
            src == nullptr ? nullptr : src->Publish(ChannelName("rt", 0).c_str());
        if (src_pub == nullptr || !src_pub->Publish(buf.data(), buf.size())) {
            std::printf("aot_cmp runtime publish failed\n");
            return 0;
        }
        for (int i = 1; i < 5; ++i) {
            keel::ComponentContext* stage = ctx->For(("s" + std::to_string(i)).c_str());
            size_t got = 0;
            keel::Subscriber* sub =
                stage == nullptr ? nullptr : stage->Subscribe(ChannelName("rt", i - 1).c_str());
            keel::Publisher* pub =
                stage == nullptr ? nullptr : stage->Publish(ChannelName("rt", i).c_str());
            if (sub == nullptr || pub == nullptr ||
                sub->Read(buf.data(), buf.size(), nullptr, &got) != keel::dp::ReadStatus::kOk) {
                continue;
            }
            (void)pub->Publish(buf.data(), buf.size());
        }
    }
    const uint64_t t1 = Cycles();
    return frames == 0 ? 0 : (t1 - t0) / static_cast<uint64_t>(frames);
}

uint64_t RunAot(int frames) {
    const keel::deploy::GraphSpec graph = MakeGraph("aot");
    std::string error;
    auto ctx = keel::Context::Build(graph, "pipe", &error);
    if (!ctx.has_value()) {
        std::printf("aot_cmp aot build failed: %s\n", error.c_str());
        return 0;
    }
    keel::Publisher* pubs[5] = {};
    keel::Subscriber* subs[5] = {};
    for (int i = 0; i < 5; ++i) {
        keel::ComponentContext* stage = ctx->For(("s" + std::to_string(i)).c_str());
        if (stage == nullptr) {
            std::printf("aot_cmp aot stage missing\n");
            return 0;
        }
        pubs[i] = stage->Publish(ChannelName("aot", i).c_str());
        if (i > 0) {
            subs[i] = stage->Subscribe(ChannelName("aot", i - 1).c_str());
        }
        if (pubs[i] == nullptr || (i > 0 && subs[i] == nullptr)) {
            std::printf("aot_cmp aot bind failed\n");
            return 0;
        }
    }
    std::vector<uint8_t> buf(64, 1);
    const uint64_t t0 = Cycles();
    for (int n = 0; n < frames; ++n) {
        (void)pubs[0]->Publish(buf.data(), buf.size());
        for (int i = 1; i < 5; ++i) {
            size_t got = 0;
            if (subs[i]->Read(buf.data(), buf.size(), nullptr, &got) == keel::dp::ReadStatus::kOk) {
                (void)pubs[i]->Publish(buf.data(), buf.size());
            }
        }
    }
    const uint64_t t1 = Cycles();
    return frames == 0 ? 0 : (t1 - t0) / static_cast<uint64_t>(frames);
}

}  // namespace

int main(int argc, char** argv) {
    int kFrames = 20000;
    if (argc > 1) {
        const int parsed = std::atoi(argv[1]);
        if (parsed > 0) {
            kFrames = parsed;
        }
    }
    const uint64_t runtime_c = RunRuntime(kFrames);
    const uint64_t aot_c = RunAot(kFrames);
    if (runtime_c == 0 || aot_c == 0) {
        return 1;
    }
    const double gain = (static_cast<double>(runtime_c) - static_cast<double>(aot_c)) * 100.0 /
                        static_cast<double>(runtime_c);
    std::printf("aot_cmp runtime_cycles=%llu aot_cycles=%llu gain_pct=%.3f target=5\n",
                static_cast<unsigned long long>(runtime_c),
                static_cast<unsigned long long>(aot_c), gain);
    return 0;
}
