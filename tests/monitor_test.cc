// 调试读者：名额在 max_subscribers 之外，不挡住 queue 的写者，离开后可以再挂。
// 字段打印认 keel-gen 的 manifest；对不上就退回十六进制。

#include "keel/channel.h"
#include "keel/dp/ring.h"

#include "../tools/monitor_format.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <string>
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

std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return std::string("keel_mon_") + tag + "_" + std::to_string(tick) + "_" +
           std::to_string(counter);
}

size_t Attached(const keel::ChannelOptions& options) {
    const size_t readers = keel::dp::WithDebugReaders(options.max_subscribers);
    const size_t bytes =
        keel::dp::Ring::RequiredBytes(options.depth, options.payload_bytes, readers);
    auto segment = keel::pal::ShmSegment::Open(keel::detail::SegmentName(options.name), bytes);
    if (!segment.has_value()) {
        return static_cast<size_t>(-1);
    }
    keel::dp::Ring ring(segment->data(), segment->size(), options.depth, options.payload_bytes,
                        readers, /*init=*/false);
    return ring.attached_readers();
}

void TestDebugSlotsDoNotStallQueue() {
    std::printf("debug slots\n");
    keel::ChannelOptions options;
    options.name = UniqueName("q");
    options.payload_bytes = 64;
    options.depth = 4;
    options.max_subscribers = 1;
    options.delivery = keel::Delivery::kQueue;

    auto publisher = keel::Publisher::Create(options);
    auto debug_a = keel::Subscriber::OpenDebug(options);
    auto debug_b = keel::Subscriber::OpenDebug(options);
    auto debug_c = keel::Subscriber::OpenDebug(options);
    CHECK(publisher.has_value());
    CHECK(debug_a.has_value());
    CHECK(debug_b.has_value());
    CHECK(!debug_c.has_value());

    // 调试读者挂着但不读。它们不进水位，queue 仍能连续发布。
    uint8_t payload[64] = {};
    bool blocked = false;
    for (int i = 0; i < 16; ++i) {
        payload[0] = static_cast<uint8_t>(i);
        if (publisher->PublishEx(payload, sizeof payload) != keel::dp::PublishStatus::kOk) {
            blocked = true;
            break;
        }
    }
    CHECK(!blocked);

    auto app = keel::Subscriber::Open(options);
    auto second_app = keel::Subscriber::Open(options);
    CHECK(app.has_value());
    CHECK(!second_app.has_value());
    CHECK(Attached(options) == 3);

    // 应用读者仍占水位：挂上后不读，环绕一圈就返回 kFull。
    bool filled = false;
    for (int i = 0; i < 8; ++i) {
        payload[0] = static_cast<uint8_t>(100 + i);
        const auto status = publisher->PublishEx(payload, sizeof payload);
        if (status == keel::dp::PublishStatus::kFull) {
            filled = true;
            break;
        }
        CHECK(status == keel::dp::PublishStatus::kOk);
    }
    CHECK(filled);

    debug_a.reset();
    debug_b.reset();
    CHECK(Attached(options) == 1);
    auto again = keel::Subscriber::OpenDebug(options);
    CHECK(again.has_value());
    CHECK(Attached(options) == 2);
    uint8_t out[64] = {};
    uint64_t seq = 0;
    CHECK(again->Read(out, sizeof out, &seq) == keel::dp::ReadStatus::kOk);
    CHECK(out[0] == 103);
}

void TestManifestFields() {
    std::printf("manifest fields\n");
    const char* text = R"({
      "format": "keel.kidl.manifest.v1",
      "types": {
        "Frame": {
          "fields": [
            {"name": "seq", "offset": 0, "size": 8, "type": "uint64"},
            {"name": "value", "offset": 8, "size": 4, "type": "int32"}
          ]
        }
      },
      "channels": {
        "frames": {"type": "Frame"}
      }
    })";
    keel::monitor::Manifest manifest;
    std::string error;
    CHECK(keel::monitor::LoadManifest(text, &manifest, &error));
    uint8_t frame[12] = {};
    frame[0] = 7;
    frame[8] = 0xff;
    frame[9] = 0xff;
    frame[10] = 0xff;
    frame[11] = 0xff;
    const std::string printed =
        keel::monitor::FormatFrame(&manifest, "frames", frame, sizeof frame);
    CHECK(printed.find("seq = 7") != std::string::npos);
    CHECK(printed.find("value = -1") != std::string::npos);
    const std::string hex = keel::monitor::FormatFrame(nullptr, "frames", frame, sizeof frame);
    CHECK(hex.find("槽长 12 B") != std::string::npos);
}

}  // namespace

int main() {
    TestDebugSlotsDoNotStallQueue();
    TestManifestFields();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("ok\n");
    return 0;
}
