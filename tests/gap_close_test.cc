// 缺口关闭回归：TAI 时钟、DeviceHandle 往返、header 序号新鲜性。

#include "keel/channel.h"
#include "keel/device_handle.h"
#include "keel/pal/clock.h"
#include "keel/time_domain.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <unistd.h>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

std::string Unique(const char* tag) {
    static int serial = 0;
    return std::string("gapclose.") + tag + "." + std::to_string(static_cast<long long>(::getpid())) +
           "." + std::to_string(++serial);
}

void TestTaiAndDomain() {
    CHECK(keel::pal::TaiNs() > 0);
    CHECK(keel::NowInDomain(keel::TimeDomain::kTai) > 0);
    CHECK(keel::ClockId(keel::TimeDomainFromName("tai")) == 2u);
}

void TestDeviceHandleRoundtrip() {
    keel::ChannelOptions options;
    options.name = Unique("dev");
    options.payload_bytes = sizeof(keel::DeviceHandle);
    options.depth = 4;
    options.max_subscribers = 2;
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher || !subscriber) {
        return;
    }
    keel::DeviceHandle out;
    out.fd = 7;
    out.size = 4096;
    out.device_id = 3;
    out.fence = 9;
    CHECK(publisher->Publish(&out, sizeof(out)));
    keel::DeviceHandle in;
    size_t n = 0;
    CHECK(subscriber->Read(&in, sizeof(in), nullptr, &n) == keel::dp::ReadStatus::kOk);
    CHECK(n == sizeof(in));
    CHECK(in.fd == 7 && in.size == 4096 && in.device_id == 3 && in.fence == 9);
}

void TestHeaderFreshness() {
    keel::ChannelOptions options;
    options.name = Unique("fresh");
    options.payload_bytes = 8;
    options.depth = 4;
    options.max_subscribers = 2;
    options.header = true;
    options.delivery = keel::Delivery::kQueue;
    auto publisher = keel::Publisher::Create(options);
    auto subscriber = keel::Subscriber::Open(options);
    CHECK(publisher.has_value());
    CHECK(subscriber.has_value());
    if (!publisher || !subscriber) {
        return;
    }
    const char a[] = "abcdefgh";
    CHECK(publisher->Publish(a, 8));
    char buf[8] = {};
    CHECK(subscriber->Read(buf, sizeof(buf)) == keel::dp::ReadStatus::kOk);
    CHECK(publisher->Publish(a, 8));
    CHECK(subscriber->Read(buf, sizeof(buf)) == keel::dp::ReadStatus::kOk);
}

}  // namespace

int main() {
    TestTaiAndDomain();
    TestDeviceHandleRoundtrip();
    TestHeaderFreshness();
    if (g_failures != 0) {
        std::printf("FAIL gap_close %d\n", g_failures);
        return 1;
    }
    std::printf("PASS gap_close\n");
    return 0;
}
