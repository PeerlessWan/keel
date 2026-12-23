// 同机数据面加强回归：标记初始化、借用钉住、短缓冲、认证、唤醒、只读映射、
// 默认变长和大页。

#include "keel/channel.h"
#include "keel/dp/ring.h"
#include "keel/dp/ring_impl.h"
#include "keel/e2e_auth.h"
#include "keel/pal/shm.h"
#include "keel/yaml.h"

#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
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

std::string Unique(const char* tag) {
    static uint64_t n = 0;
    return std::string("dph_") + tag + "_" + std::to_string(++n) + "_" +
           std::to_string(static_cast<long long>(::getpid()));
}

void TestMarks() {
    keel::ChannelOptions opts;
    opts.name = Unique("mark");
    opts.payload_bytes = 64;
    opts.depth = 8;
    opts.max_subscribers = 1;
    auto pub = keel::Publisher::Create(opts);
    CHECK(pub.has_value());
    const size_t readers = keel::dp::WithDebugReaders(opts.max_subscribers);
    const auto layout = keel::dp::ComputeLayout(opts.depth, opts.payload_bytes, readers);
    auto seg = keel::pal::ShmSegment::Open(keel::detail::SegmentName(opts.name), layout.total_bytes);
    CHECK(seg.has_value());
    if (!seg.has_value()) {
        return;
    }
    for (size_t i = 0; i < 8; ++i) {
        uint64_t mark = 0;
        std::memcpy(&mark, static_cast<uint8_t*>(seg->data()) + layout.off_marks + i * 64,
                    sizeof mark);
        CHECK(mark == ~0ull);
    }
}

void TestPadAfterDetach() {
    keel::dp::Ring ring(8, 16, 1);
    auto reader = ring.AttachReader();
    CHECK(reader.has_value());
    uint8_t frame[16];
    std::memset(frame, 1, sizeof frame);
    for (int i = 0; i < 8; ++i) {
        CHECK(ring.Publish(frame, sizeof frame, keel::dp::Overwrite::kDropOldest) ==
              keel::dp::PublishStatus::kOk);
    }
    const void* borrowed = nullptr;
    size_t len = 0;
    CHECK(ring.BorrowNext(*reader, &borrowed, &len, nullptr) == keel::dp::ReadStatus::kOk);
    ring.DetachReader(*reader);
    auto again = ring.AttachReader();
    CHECK(again.has_value());
    CHECK(ring.Publish(frame, sizeof frame, keel::dp::Overwrite::kDropOldest) ==
          keel::dp::PublishStatus::kOk);
}

void TestShortHeaderRead() {
    keel::ChannelOptions opts;
    opts.name = Unique("short");
    opts.payload_bytes = 16;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    uint8_t payload[8];
    std::memset(payload, 0x5a, sizeof payload);
    CHECK(pub->Publish(payload, sizeof payload));
    uint8_t tiny[2];
    size_t n = 0;
    CHECK(sub->Read(tiny, sizeof tiny, nullptr, &n) == keel::dp::ReadStatus::kTooSmall);
    uint8_t out[16];
    CHECK(sub->Read(out, sizeof out, nullptr, &n) == keel::dp::ReadStatus::kOk);
    CHECK(n == sizeof payload);
    CHECK(std::memcmp(out, payload, sizeof payload) == 0);
}

void TestReleaseWithoutBorrow() {
    keel::ChannelOptions opts;
    opts.name = Unique("rel");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    uint64_t first = 1;
    uint64_t second = 2;
    CHECK(pub->Publish(&first, sizeof first));
    CHECK(pub->Publish(&second, sizeof second));
    sub->Release();
    uint64_t got = 0;
    CHECK(sub->Read(&got, sizeof got) == keel::dp::ReadStatus::kOk);
    CHECK(got == 1);
}

void TestAuthKeyId() {
    std::byte key[16];
    std::memset(key, 0x11, sizeof key);
    keel::e2e::AuthMaterial material;
    material.key = key;
    material.key_len = sizeof key;
    material.key_id_enabled = true;
    material.key_id = 7;
    auto auth = keel::e2e::Authenticator::Create(keel::e2e::AuthMode::kMac64, material);
    CHECK(auth.ok());
    uint8_t buf[32];
    std::memset(buf, 0x22, 8);
    CHECK(auth.SealBytes(buf, 8));
    CHECK(auth.VerifyBytes(buf, 8 + auth.TagSize()));
}

void TestAuthLoan() {
    keel::ChannelOptions opts;
    opts.name = Unique("loan");
    opts.payload_bytes = 16;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    opts.auth = keel::e2e::AuthMode::kMac32;
    static std::byte key[16];
    std::memset(key, 0x33, sizeof key);
    opts.auth_key = key;
    opts.auth_key_size = 16;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    auto loan = pub->LoanSlot(4);
    CHECK(loan.has_value());
    std::memset(loan->data, 0x44, 4);
    CHECK(pub->Commit(*loan));
    uint8_t out[16];
    size_t n = 0;
    CHECK(sub->Read(out, sizeof out, nullptr, &n) == keel::dp::ReadStatus::kOk);
    CHECK(n == 4);
    CHECK(out[0] == 0x44);
}

void TestLatestPin() {
    keel::ChannelOptions opts;
    opts.name = Unique("pin");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kLatest;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    uint64_t first = 11;
    uint64_t second = 22;
    CHECK(pub->Publish(&first, sizeof first));
    const void* view = nullptr;
    size_t len = 0;
    CHECK(sub->Borrow(&view, &len, nullptr) == keel::dp::ReadStatus::kOk);
    // latest + depth=4：后 3 帧写到其它槽，第 4 帧回绕碰到钉住的槽才失败。
    for (int i = 0; i < 3; ++i) {
        uint64_t value = 20 + static_cast<uint64_t>(i);
        CHECK(pub->Publish(&value, sizeof value));
    }
    CHECK(pub->PublishEx(&second, sizeof second) != keel::dp::PublishStatus::kOk);
    CHECK(*static_cast<const uint64_t*>(view) == 11);
    sub->Release();
    CHECK(pub->Publish(&second, sizeof second));
}

void TestNotify() {
    keel::ChannelOptions opts;
    opts.name = Unique("nt");
    opts.payload_bytes = 8;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.notify = true;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    uint64_t value = 9;
    CHECK(pub->Publish(&value, sizeof value));
    uint64_t got = 0;
    CHECK(sub->Wait(1000000000ull, &got, sizeof got) == keel::dp::ReadStatus::kOk);
    CHECK(got == 9);
    CHECK(pub->Publish(&value, sizeof value));
    CHECK(pub->Publish(&value, sizeof value));
    CHECK(sub->Wait(1000000000ull, &got, sizeof got) == keel::dp::ReadStatus::kOk);
}

void TestReadonly() {
    keel::ChannelOptions opts;
    opts.name = Unique("ro");
    opts.payload_bytes = 64;
    opts.depth = 4;
    opts.max_subscribers = 1;
    auto pub = keel::Publisher::Create(opts);
    CHECK(pub.has_value());
    const pid_t child = ::fork();
    if (child == 0) {
        auto sub = keel::Subscriber::Open(opts);
        if (!sub.has_value()) {
            _exit(2);
        }
        auto layout = keel::dp::ComputeLayout(opts.depth, opts.payload_bytes,
                                              keel::dp::WithDebugReaders(opts.max_subscribers));
        const std::string needle = keel::detail::SegmentName(opts.name);
        std::ifstream maps("/proc/self/maps");
        std::string line;
        uintptr_t base = 0;
        while (std::getline(maps, line)) {
            if (line.find(needle) == std::string::npos) {
                continue;
            }
            base = static_cast<uintptr_t>(std::strtoull(line.c_str(), nullptr, 16));
            break;
        }
        if (base == 0) {
            _exit(3);
        }
        volatile uint8_t* payload =
            reinterpret_cast<volatile uint8_t*>(base + layout.off_payload);
        payload[0] = 1;
        _exit(0);
    }
    int status = 0;
    ::waitpid(child, &status, 0);
    // 只读映射上的写必须让子进程死掉。内核默认 SIGSEGV；ASan 会先接住
    // 这次故障再以退出码 1 结束（abort_on_error=0），夹具自己的 2/3 仍算失败。
    const bool crashed = WIFSIGNALED(status) ||
                         (WIFEXITED(status) && WEXITSTATUS(status) == 1);
    CHECK(crashed);
    uint8_t frame[64];
    std::memset(frame, 7, sizeof frame);
    CHECK(pub->Publish(frame, sizeof frame));
}

void TestDefaultVariable() {
    const char* yaml =
        "version: 1\n"
        "channels:\n"
        "  - name: c\n"
        "    payload_bytes: 16\n"
        "    history: 4\n"
        "    delivery: queue\n"
        "components:\n"
        "  - name: p\n"
        "    process: a\n"
        "    outputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n"
        "  - name: s\n"
        "    process: a\n"
        "    inputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n";
    keel::deploy::GraphSpec graph;
    std::vector<keel::yaml::ParseError> errors;
    CHECK(keel::yaml::ParseDeploymentYaml(yaml, &graph, &errors));
    CHECK(!graph.channels.empty());
    if (graph.channels.empty()) {
        return;
    }
    CHECK(graph.channels[0].variable);
    CHECK(graph.channels[0].header);

    const char* fixed =
        "version: 1\n"
        "channels:\n"
        "  - name: c\n"
        "    payload_bytes: 16\n"
        "    history: 4\n"
        "    delivery: queue\n"
        "    variable: false\n"
        "components:\n"
        "  - name: p\n"
        "    process: a\n"
        "    outputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n"
        "  - name: s\n"
        "    process: a\n"
        "    inputs: [c]\n"
        "    period_ms: 10\n"
        "    wcet_us: 100\n";
    keel::deploy::GraphSpec graph2;
    CHECK(keel::yaml::ParseDeploymentYaml(fixed, &graph2, &errors));
    CHECK(!graph2.channels.empty());
    if (!graph2.channels.empty()) {
        CHECK(!graph2.channels[0].variable);
        CHECK(!graph2.channels[0].header);
    }

    keel::ChannelOptions opts;
    opts.name = Unique("var");
    opts.payload_bytes = 16;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.delivery = keel::Delivery::kQueue;
    opts.header = true;
    auto pub = keel::Publisher::Create(opts);
    auto sub = keel::Subscriber::Open(opts);
    CHECK(pub.has_value() && sub.has_value());
    if (!pub.has_value() || !sub.has_value()) {
        return;
    }
    uint8_t payload[5] = {1, 2, 3, 4, 5};
    CHECK(pub->Publish(payload, sizeof payload));
    uint8_t out[16];
    size_t n = 0;
    CHECK(sub->Read(out, sizeof out, nullptr, &n) == keel::dp::ReadStatus::kOk);
    CHECK(n == 5);
}

void TestHugepage() {
    keel::ChannelOptions opts;
    opts.name = Unique("hp");
    opts.payload_bytes = 64;
    opts.depth = 4;
    opts.max_subscribers = 1;
    opts.hugepage = true;
    auto pub = keel::Publisher::Create(opts);
    if (!pub.has_value()) {
        auto plain = opts;
        plain.hugepage = false;
        plain.name = Unique("hpplain");
        auto fallback = keel::Publisher::Create(plain);
        CHECK(fallback.has_value());
        return;
    }
    const size_t bytes =
        keel::dp::Ring::RequiredBytes(opts.depth, opts.payload_bytes,
                                      keel::dp::WithDebugReaders(opts.max_subscribers), false,
                                      true);
    CHECK(bytes % (2u * 1024u * 1024u) == 0);
}

}  // namespace

int main() {
    std::printf("marks\n");
    std::fflush(stdout);
    TestMarks();
    std::printf("pad\n");
    TestPadAfterDetach();
    std::printf("short\n");
    TestShortHeaderRead();
    std::printf("release\n");
    TestReleaseWithoutBorrow();
    std::printf("auth\n");
    TestAuthKeyId();
    std::printf("loan\n");
    TestAuthLoan();
    std::printf("pin\n");
    TestLatestPin();
    std::printf("notify\n");
    TestNotify();
    std::printf("ro\n");
    TestReadonly();
    std::printf("var\n");
    TestDefaultVariable();
    std::printf("hp\n");
    TestHugepage();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("datapath_harden_test ok\n");
    return 0;
}
