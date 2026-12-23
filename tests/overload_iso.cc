// 双流水线过载隔离：A 读者每帧忙等 3 ms，B 读者只记 L_vis。
// 对照：B 单独跑同样时长。打印两条 p99 与比值。

#include "keel/channel.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include <unistd.h>

namespace {

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

double PercentileUs(std::vector<uint64_t>* samples, double q) {
    if (samples->empty()) return 0;
    std::sort(samples->begin(), samples->end());
    const size_t i = static_cast<size_t>(q * static_cast<double>(samples->size() - 1));
    return static_cast<double>((*samples)[i]) / 1000.0;
}

keel::ChannelOptions MakeOpts(const std::string& name) {
    keel::ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = 64;
    opts.depth = 8;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kLatest;
    return opts;
}

struct PipeResult {
    std::vector<uint64_t> samples;
    uint64_t observed = 0;
};

void RunPipe(const std::string& name, double seconds, bool slow_reader, PipeResult* out) {
    auto opts = MakeOpts(name);
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    if (!pub.has_value() || !sub.has_value()) {
        std::printf("FAIL open %s\n", name.c_str());
        return;
    }
    std::atomic<uint32_t> stop{0};
    std::thread reader([&] {
        uint8_t buf[64];
        uint64_t last = 0;
        while (stop.load(std::memory_order_acquire) == 0) {
            uint64_t seq = 0;
            if (sub->ReadLatest(buf, sizeof buf, &seq) == keel::dp::ReadStatus::kOk && seq != last) {
                uint64_t stamp = 0;
                std::memcpy(&stamp, buf, sizeof stamp);
                const uint64_t now = NowNs();
                if (now >= stamp) out->samples.push_back(now - stamp);
                last = seq;
                ++out->observed;
                if (slow_reader) {
                    const uint64_t until = NowNs() + 3000000ull;
                    while (NowNs() < until) {
                    }
                }
            }
        }
    });
    uint8_t frame[64] = {};
    const uint64_t start = NowNs();
    const uint64_t deadline = start + static_cast<uint64_t>(seconds * 1e9);
    uint64_t sent = 0;
    while (NowNs() < deadline) {
        const uint64_t due = start + sent * 1000000ull;
        while (NowNs() < due) {
        }
        const uint64_t stamp = NowNs();
        std::memcpy(frame, &stamp, sizeof stamp);
        pub->Publish(frame, sizeof frame);
        ++sent;
    }
    stop.store(1, std::memory_order_release);
    reader.join();
}

}  // namespace

int main() {
    const double seconds = 8.0;
    const int pid = static_cast<int>(::getpid());
    PipeResult baseline;
    RunPipe("ovl_base_" + std::to_string(pid), seconds, false, &baseline);

    PipeResult slow;
    PipeResult iso;
    std::thread a([&] { RunPipe("ovl_a_" + std::to_string(pid), seconds, true, &slow); });
    std::thread b([&] { RunPipe("ovl_b_" + std::to_string(pid), seconds, false, &iso); });
    a.join();
    b.join();

    const double base_p99 = PercentileUs(&baseline.samples, 0.99);
    const double iso_p99 = PercentileUs(&iso.samples, 0.99);
    const double slow_p99 = PercentileUs(&slow.samples, 0.99);
    const double ratio = base_p99 > 0 ? iso_p99 / base_p99 : 0;
    std::printf(
        "overload_iso seconds=%.1f base_n=%zu iso_n=%zu slow_n=%zu "
        "base_p99_us=%.3f iso_p99_us=%.3f slow_p99_us=%.3f ratio=%.3f\n",
        seconds, baseline.samples.size(), iso.samples.size(), slow.samples.size(), base_p99, iso_p99,
        slow_p99, ratio);
    return (baseline.samples.empty() || iso.samples.empty()) ? 1 : 0;
}
