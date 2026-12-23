// Keel C ABI 的测试。
//
// 这个文件可以用 C++17 编译，但只通过 include/keel/capi.h 暴露的 C 接口
// 使用实现，不直接触碰任何 C++ 类型。

#include "keel/capi.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

std::string UniqueName(const char* tag) {
    static std::atomic<unsigned long long> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto n = counter.fetch_add(1);
    return std::string("capi.") + tag + "." + std::to_string(stamp) + "." + std::to_string(n);
}

bool NonEmpty(const char* text) {
    return text != nullptr && text[0] != '\0';
}

// keel_strerror 的文案是稳定英文（不做本地化）：必须全部是可打印 ASCII，这样
// 在任何 Linux 终端的 locale / 编码下都不会显示成乱码。
bool PrintableAscii(const char* text) {
    if (text == nullptr) {
        return false;
    }
    for (const unsigned char* cursor = reinterpret_cast<const unsigned char*>(text);
         *cursor != '\0'; ++cursor) {
        if (*cursor < 0x20 || *cursor > 0x7E) {
            return false;
        }
    }
    return true;
}

bool ValidMessage(const char* text) {
    return NonEmpty(text) && PrintableAscii(text);
}

// ---------------------------------------------------------------- ABI 基础

void TestAbiVersion() {
    std::printf("[abi] version\n");
    CHECK(keel_abi_version() == KEEL_ABI_VERSION);
}

void TestStrerror() {
    std::printf("[abi] strerror\n");
    // 文案是稳定英文：直接打到终端，确认 Linux 下不依赖 locale、没有乱码。
    for (int code = 0; code >= -12; --code) {
        std::printf("  %3d  %s\n", code, keel_strerror(code));
    }
    CHECK(ValidMessage(keel_strerror(KEEL_OK)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_INVALID_ARGUMENT)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_EMPTY)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_INVALID_HANDLE)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_OPEN_FAILED)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_TOO_LARGE)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_BUFFER_TOO_SMALL)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_FULL)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_TORN)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_NOT_INITIALIZED)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_NO_MEMORY)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_INTERNAL)));
    CHECK(ValidMessage(keel_strerror(KEEL_ERROR_BUSY)));
    CHECK(std::strcmp(keel_strerror(123456), "unknown error") == 0);
    CHECK(std::strcmp(keel_strerror(-123456), "unknown error") == 0);
}

// ---------------------------------------------------------------- 数据路径

void TestEndToEnd() {
    std::printf("[core] publish/subscribe\n");
    const std::string name = UniqueName("e2e");

    keel_publisher* publisher = nullptr;
    CHECK(keel_publisher_create(name.c_str(), 64, 8, KEEL_DELIVERY_LATEST, &publisher) == KEEL_OK);
    CHECK(publisher != nullptr);
    if (publisher == nullptr)
        return;

    keel_subscriber* subscriber = nullptr;
    CHECK(keel_subscriber_open(name.c_str(), 64, 8, KEEL_DELIVERY_LATEST, &subscriber) == KEEL_OK);
    CHECK(subscriber != nullptr);
    if (subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        return;
    }

    unsigned char first[64] = {};
    std::memcpy(first, "keel-c-abi", 10);
    unsigned char second[64] = {};
    std::memcpy(second, "second-frame", 12);
    unsigned char out[64] = {};

    uint64_t seq = 12345;
    CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == KEEL_ERROR_EMPTY);
    CHECK(seq == 12345);  // 失败时不应改写 seq

    CHECK(keel_publish(publisher, first, sizeof(first)) == KEEL_OK);
    std::memset(out, 0, sizeof(out));
    CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == 64);
    CHECK(seq == 0);
    CHECK(std::memcmp(out, first, sizeof(first)) == 0);

    CHECK(keel_publish(publisher, second, sizeof(second)) == KEEL_OK);
    std::memset(out, 0, sizeof(out));
    CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == 64);
    CHECK(seq == 1);
    CHECK(std::memcmp(out, second, sizeof(second)) == 0);

    CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == KEEL_ERROR_EMPTY);
    CHECK(keel_subscribe(subscriber, out, 8, &seq) == KEEL_ERROR_BUFFER_TOO_SMALL);
    CHECK(keel_subscribe(subscriber, out, sizeof(out), nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    std::vector<unsigned char> too_big(65, 0);
    CHECK(keel_publish(publisher, too_big.data(), too_big.size()) == KEEL_ERROR_TOO_LARGE);

    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);
}

void TestQueueDelivery() {
    std::printf("[core] queue delivery\n");
    const std::string name = UniqueName("queue");
    constexpr size_t kPayload = sizeof(int32_t);

    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create(name.c_str(), kPayload, 2, KEEL_DELIVERY_QUEUE, &publisher) ==
          KEEL_OK);
    CHECK(keel_subscriber_open(name.c_str(), kPayload, 2, KEEL_DELIVERY_QUEUE, &subscriber) ==
          KEEL_OK);
    if (publisher == nullptr || subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        keel_subscriber_destroy(subscriber);
        return;
    }

    const int32_t values[3] = {11, 22, 33};
    unsigned char frame[kPayload] = {};
    uint64_t seq = 0;

    CHECK(keel_publish(publisher, &values[0], sizeof(values[0])) == KEEL_OK);
    CHECK(keel_publish(publisher, &values[1], sizeof(values[1])) == KEEL_OK);
    // 读者还没消费，depth=2 的队列已满。
    CHECK(keel_publish(publisher, &values[2], sizeof(values[2])) == KEEL_ERROR_FULL);

    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &seq) == static_cast<int>(kPayload));
    int32_t value = 0;
    std::memcpy(&value, frame, sizeof(value));
    CHECK(seq == 0);
    CHECK(value == 11);

    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &seq) == static_cast<int>(kPayload));
    std::memcpy(&value, frame, sizeof(value));
    CHECK(seq == 1);
    CHECK(value == 22);

    CHECK(keel_publish(publisher, &values[2], sizeof(values[2])) == KEEL_OK);
    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &seq) == static_cast<int>(kPayload));
    std::memcpy(&value, frame, sizeof(value));
    CHECK(seq == 2);
    CHECK(value == 33);

    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);
}

// ---------------------------------------------------------------- 参数校验

void TestInvalidArguments() {
    std::printf("[args] validation\n");
    const std::string name = UniqueName("args");
    const std::string missing = UniqueName("missing");
    const char* channel = name.c_str();
    const unsigned char byte = 0x5A;
    const auto pub_sentinel = reinterpret_cast<keel_publisher*>(static_cast<uintptr_t>(1));
    const auto sub_sentinel = reinterpret_cast<keel_subscriber*>(static_cast<uintptr_t>(1));
    const auto fake = reinterpret_cast<keel_publisher*>(static_cast<uintptr_t>(0xDEADBEEF));

    keel_publisher* publisher = pub_sentinel;
    CHECK(keel_publisher_create(nullptr, 64, 8, KEEL_DELIVERY_LATEST, &publisher) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(publisher == nullptr);

    publisher = pub_sentinel;
    CHECK(keel_publisher_create(channel, 64, 8, KEEL_DELIVERY_LATEST, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);

    publisher = pub_sentinel;
    CHECK(keel_publisher_create("", 64, 8, KEEL_DELIVERY_LATEST, &publisher) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(publisher == nullptr);

    struct CreateCase {
        size_t payload_bytes;
        size_t depth;
        int delivery;
    };
    const CreateCase bad_cases[] = {
        {0, 8, KEEL_DELIVERY_LATEST},
        {64, 0, KEEL_DELIVERY_LATEST},
        {64, 3, KEEL_DELIVERY_LATEST},
        {64, 8, 99},
        {64, 8, -1},
    };
    for (const CreateCase& bad : bad_cases) {
        publisher = pub_sentinel;
        CHECK(keel_publisher_create(channel, bad.payload_bytes, bad.depth, bad.delivery,
                                    &publisher) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(publisher == nullptr);
    }

    keel_subscriber* subscriber = sub_sentinel;
    CHECK(keel_subscriber_open(nullptr, 64, 8, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(subscriber == nullptr);

    subscriber = sub_sentinel;
    CHECK(keel_subscriber_open(channel, 64, 8, KEEL_DELIVERY_LATEST, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);

    subscriber = sub_sentinel;
    CHECK(keel_subscriber_open(channel, 0, 8, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(subscriber == nullptr);

    subscriber = sub_sentinel;
    CHECK(keel_subscriber_open(channel, 64, 8, 99, &subscriber) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(subscriber == nullptr);

    // 通道不存在：必须失败且 *out 保持 NULL。
    subscriber = sub_sentinel;
    CHECK(keel_subscriber_open(missing.c_str(), 64, 8, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_ERROR_OPEN_FAILED);
    CHECK(subscriber == nullptr);

    // 正常创建后继续测 NULL 参数与陈旧句柄。
    publisher = nullptr;
    CHECK(keel_publisher_create(channel, 64, 8, KEEL_DELIVERY_LATEST, &publisher) == KEEL_OK);
    CHECK(publisher != nullptr);
    if (publisher == nullptr)
        return;

    // 同名创建失败，*out 必须是 NULL。
    keel_publisher* duplicate = pub_sentinel;
    CHECK(keel_publisher_create(channel, 64, 8, KEEL_DELIVERY_LATEST, &duplicate) ==
          KEEL_ERROR_OPEN_FAILED);
    CHECK(duplicate == nullptr);

    CHECK(keel_publish(nullptr, &byte, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish(publisher, nullptr, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish(publisher, &byte, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish(fake, &byte, 1) == KEEL_ERROR_INVALID_HANDLE);

    subscriber = nullptr;
    CHECK(keel_subscriber_open(channel, 64, 8, KEEL_DELIVERY_LATEST, &subscriber) == KEEL_OK);
    CHECK(subscriber != nullptr);
    if (subscriber != nullptr) {
        unsigned char out[64] = {};
        uint64_t seq = 0;
        CHECK(keel_subscribe(nullptr, out, sizeof(out), &seq) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_subscribe(subscriber, nullptr, sizeof(out), &seq) ==
              KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_subscribe(subscriber, out, 0, &seq) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_subscribe(subscriber, out, sizeof(out), nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_subscribe(reinterpret_cast<keel_subscriber*>(static_cast<uintptr_t>(0xDEADBEEF)),
                             out, sizeof(out), &seq) == KEEL_ERROR_INVALID_HANDLE);
        keel_subscriber_destroy(subscriber);
    }

    keel_publisher_destroy(publisher);
}

// ---------------------------------------------------------------- 生命周期

void TestDestroySafety() {
    std::printf("[life] destroy\n");
    keel_publisher_destroy(nullptr);
    keel_publisher_destroy(nullptr);
    keel_subscriber_destroy(nullptr);
    keel_subscriber_destroy(nullptr);
    keel_publisher_destroy(reinterpret_cast<keel_publisher*>(static_cast<uintptr_t>(1)));
    keel_subscriber_destroy(reinterpret_cast<keel_subscriber*>(static_cast<uintptr_t>(1)));

    const std::string name = UniqueName("destroy");
    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create(name.c_str(), 32, 4, KEEL_DELIVERY_LATEST, &publisher) == KEEL_OK);
    CHECK(keel_subscriber_open(name.c_str(), 32, 4, KEEL_DELIVERY_LATEST, &subscriber) == KEEL_OK);
    if (publisher == nullptr || subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        keel_subscriber_destroy(subscriber);
        return;
    }

    keel_publisher_destroy(publisher);
    keel_publisher_destroy(publisher);  // 重复销毁：必须是空操作
    keel_subscriber_destroy(subscriber);
    keel_subscriber_destroy(subscriber);

    // destroy 之后的句柄不再有效，但调用必须安全返回错误码而不是崩溃。
    const char byte = 'x';
    CHECK(keel_publish(publisher, &byte, 1) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_publish_ex(publisher, &byte, 1) == KEEL_ERROR_INVALID_HANDLE);
    unsigned char out[32] = {};
    uint64_t seq = 0;
    CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == KEEL_ERROR_INVALID_HANDLE);

    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    CHECK(keel_subscriber_borrow(subscriber, &borrowed, &borrowed_len, &seq) ==
          KEEL_ERROR_INVALID_HANDLE);
    CHECK(borrowed == nullptr);
    CHECK(borrowed_len == 0);
    keel_subscriber_release(subscriber);

    keel_stats stats = {};
    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(stats.received == 0);

    // 借出未归还时 destroy 也必须安全（detach 会释放读者槽位）。
    const std::string borrow_name = UniqueName("destroy.borrow");
    keel_publisher* borrow_publisher = nullptr;
    keel_subscriber* borrow_subscriber = nullptr;
    CHECK(keel_publisher_create(borrow_name.c_str(), 4, 2, KEEL_DELIVERY_QUEUE,
                                &borrow_publisher) == KEEL_OK);
    CHECK(keel_subscriber_open(borrow_name.c_str(), 4, 2, KEEL_DELIVERY_QUEUE,
                               &borrow_subscriber) == KEEL_OK);
    if (borrow_publisher != nullptr && borrow_subscriber != nullptr) {
        const int32_t value = 7;
        CHECK(keel_publish(borrow_publisher, &value, sizeof(value)) == KEEL_OK);
        const void* data = nullptr;
        size_t len = 0;
        CHECK(keel_subscriber_borrow(borrow_subscriber, &data, &len, &seq) ==
              static_cast<int>(sizeof(value)));
    }
    keel_subscriber_destroy(borrow_subscriber);
    keel_publisher_destroy(borrow_publisher);
}

void TestReaderSlotReuse() {
    std::printf("[life] reader slot reuse\n");
    const std::string name = UniqueName("reuse");
    keel_publisher* publisher = nullptr;
    CHECK(keel_publisher_create(name.c_str(), 8, 2, KEEL_DELIVERY_LATEST, &publisher) == KEEL_OK);
    if (publisher == nullptr)
        return;

    // max_subscribers 固定为 4；如果 destroy 不归还读者槽位，第 5 次 open 会失败。
    for (int i = 0; i < 8; ++i) {
        keel_subscriber* subscriber = nullptr;
        CHECK(keel_subscriber_open(name.c_str(), 8, 2, KEEL_DELIVERY_LATEST, &subscriber) ==
              KEEL_OK);
        CHECK(subscriber != nullptr);
        keel_subscriber_destroy(subscriber);
    }

    keel_publisher_destroy(publisher);
}

void TestLayoutMismatch() {
    std::printf("[args] layout mismatch\n");
    const std::string name = UniqueName("layout");
    keel_publisher* publisher = nullptr;
    CHECK(keel_publisher_create(name.c_str(), 128, 8, KEEL_DELIVERY_LATEST, &publisher) == KEEL_OK);
    if (publisher == nullptr)
        return;

    // 请求的段尺寸更小，映射阶段本身不会失败；必须由段头校验拒绝。
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_subscriber_open(name.c_str(), 64, 8, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_ERROR_OPEN_FAILED);
    CHECK(subscriber == nullptr);

    subscriber = nullptr;
    CHECK(keel_subscriber_open(name.c_str(), 128, 4, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_ERROR_OPEN_FAILED);
    CHECK(subscriber == nullptr);

    // 参数一致时仍然能打开。
    subscriber = nullptr;
    CHECK(keel_subscriber_open(name.c_str(), 128, 8, KEEL_DELIVERY_LATEST, &subscriber) == KEEL_OK);
    CHECK(subscriber != nullptr);
    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);
}

// ---------------------------------------------------------------- 扩展接口

void TestPublishEx() {
    std::printf("[publish] ex\n");
    const std::string name = UniqueName("pubex");
    keel_publisher* publisher = nullptr;
    CHECK(keel_publisher_create(name.c_str(), 8, 4, KEEL_DELIVERY_LATEST, &publisher) == KEEL_OK);
    if (publisher == nullptr)
        return;

    unsigned char data[8] = {1};
    CHECK(keel_publish_ex(publisher, data, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish_ex(publisher, data, 8) == 0);
    CHECK(keel_publish_ex(publisher, data, 8) == 1);
    CHECK(keel_publish(publisher, data, 8) == KEEL_OK);
    CHECK(keel_publish_ex(publisher, data, 8) == 3);
    CHECK(keel_publish_ex(publisher, data, 9) == KEEL_ERROR_TOO_LARGE);
    CHECK(keel_publish_ex(publisher, nullptr, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish_ex(publisher, data, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish_ex(nullptr, data, 1) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publish_ex(reinterpret_cast<keel_publisher*>(static_cast<uintptr_t>(0xDEADBEEF)),
                          data, 1) == KEEL_ERROR_INVALID_HANDLE);
    keel_publisher_destroy(publisher);

    const std::string queue_name = UniqueName("pubexq");
    keel_publisher* queue_publisher = nullptr;
    keel_subscriber* queue_subscriber = nullptr;
    CHECK(keel_publisher_create(queue_name.c_str(), sizeof(int32_t), 2, KEEL_DELIVERY_QUEUE,
                                &queue_publisher) == KEEL_OK);
    CHECK(keel_subscriber_open(queue_name.c_str(), sizeof(int32_t), 2, KEEL_DELIVERY_QUEUE,
                               &queue_subscriber) == KEEL_OK);
    if (queue_publisher != nullptr && queue_subscriber != nullptr) {
        int32_t value = 10;
        CHECK(keel_publish_ex(queue_publisher, &value, sizeof(value)) == 0);
        value = 20;
        CHECK(keel_publish_ex(queue_publisher, &value, sizeof(value)) == 1);
        value = 30;
        CHECK(keel_publish_ex(queue_publisher, &value, sizeof(value)) == KEEL_ERROR_FULL);

        unsigned char frame[sizeof(int32_t)] = {};
        uint64_t seq = 0;
        CHECK(keel_subscribe(queue_subscriber, frame, sizeof(frame), &seq) ==
              static_cast<int>(sizeof(frame)));
        CHECK(seq == 0);
        CHECK(keel_publish_ex(queue_publisher, &value, sizeof(value)) == 2);
    }
    keel_subscriber_destroy(queue_subscriber);
    keel_publisher_destroy(queue_publisher);
}

void TestChannelOptions() {
    std::printf("[options] v2 / struct_size\n");
    keel_channel_options_init(nullptr);

    keel_channel_options options;
    keel_channel_options_init(&options);
    CHECK(options.struct_size == sizeof(keel_channel_options));
    CHECK(options.name == nullptr);
    CHECK(options.payload_bytes == 64);
    CHECK(options.depth == 8);
    CHECK(options.max_subscribers == 4);
    CHECK(options.delivery == KEEL_DELIVERY_LATEST);
    CHECK(options.lease_timeout_ns == 200ull * 1000 * 1000);

    const std::string name = UniqueName("opts");
    const auto pub_sentinel = reinterpret_cast<keel_publisher*>(static_cast<uintptr_t>(1));
    const auto sub_sentinel = reinterpret_cast<keel_subscriber*>(static_cast<uintptr_t>(1));

    keel_publisher* publisher = pub_sentinel;
    CHECK(keel_publisher_create_v2(nullptr, &publisher) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(publisher == nullptr);
    CHECK(keel_publisher_create_v2(nullptr, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publisher_create_v2(&options, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    keel_subscriber* subscriber = sub_sentinel;
    CHECK(keel_subscriber_open_v2(nullptr, &subscriber) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(subscriber == nullptr);
    CHECK(keel_subscriber_open_v2(nullptr, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_subscriber_open_v2(&options, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    // 小于旧字段末尾（header 之前）必须拒绝，且不能读取 struct_size 之后的字段。
    // sizeof-1 仍覆盖旧字段，按 ABI 接受并把缺省 header 当成 0。
    options.name = name.c_str();
    options.struct_size = offsetof(keel_channel_options, header) - 1;
    publisher = pub_sentinel;
    CHECK(keel_publisher_create_v2(&options, &publisher) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(publisher == nullptr);
    subscriber = sub_sentinel;
    CHECK(keel_subscriber_open_v2(&options, &subscriber) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(subscriber == nullptr);

    options.struct_size = sizeof(keel_channel_options);
    options.payload_bytes = 32;
    options.depth = 4;
    options.max_subscribers = 2;
    options.delivery = KEEL_DELIVERY_QUEUE;
    options.lease_timeout_ns = 50ull * 1000 * 1000;

    keel_channel_options bad_delivery = options;
    bad_delivery.delivery = 99;
    publisher = pub_sentinel;
    CHECK(keel_publisher_create_v2(&bad_delivery, &publisher) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(publisher == nullptr);

    keel_channel_options no_name = options;
    no_name.name = nullptr;
    publisher = pub_sentinel;
    CHECK(keel_publisher_create_v2(&no_name, &publisher) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(publisher == nullptr);

    publisher = nullptr;
    CHECK(keel_publisher_create_v2(&options, &publisher) == KEEL_OK);
    CHECK(publisher != nullptr);
    if (publisher == nullptr)
        return;

    keel_subscriber* first = nullptr;
    keel_subscriber* second = nullptr;
    CHECK(keel_subscriber_open_v2(&options, &first) == KEEL_OK);
    CHECK(keel_subscriber_open_v2(&options, &second) == KEEL_OK);

    // max_subscribers=2：第三个必须失败；释放一个槽位后可以再打开。
    keel_subscriber* third = nullptr;
    CHECK(keel_subscriber_open_v2(&options, &third) == KEEL_ERROR_OPEN_FAILED);
    CHECK(third == nullptr);
    keel_subscriber_destroy(first);
    first = nullptr;
    CHECK(keel_subscriber_open_v2(&options, &first) == KEEL_OK);

    // 自定义 payload_bytes/depth 确实传到了底层布局。
    if (first != nullptr && second != nullptr) {
        unsigned char frame[32] = {};
        for (size_t i = 0; i < sizeof(frame); ++i)
            frame[i] = static_cast<unsigned char>(i);
        CHECK(keel_publish(publisher, frame, sizeof(frame)) == KEEL_OK);

        unsigned char out[32] = {};
        uint64_t seq = 0;
        CHECK(keel_subscribe(second, out, sizeof(out), &seq) == static_cast<int>(sizeof(out)));
        CHECK(seq == 0);
        CHECK(std::memcmp(out, frame, sizeof(frame)) == 0);
    }

    keel_subscriber_destroy(first);
    keel_subscriber_destroy(second);
    keel_publisher_destroy(publisher);

    // 更大的 struct_size 表示调用方来自更新的头文件：只读已知字段，应当成功。
    struct ExtendedOptions {
        keel_channel_options base;
        uint64_t future_field;
    };
    ExtendedOptions extended = {};
    keel_channel_options_init(&extended.base);
    extended.future_field = 0x1234;
    extended.base.struct_size = sizeof(ExtendedOptions);
    const std::string extended_name = UniqueName("opts.ext");
    extended.base.name = extended_name.c_str();
    extended.base.payload_bytes = 16;
    extended.base.depth = 2;
    extended.base.max_subscribers = 1;
    extended.base.delivery = KEEL_DELIVERY_LATEST;

    keel_publisher* extended_publisher = nullptr;
    keel_subscriber* extended_subscriber = nullptr;
    CHECK(keel_publisher_create_v2(&extended.base, &extended_publisher) == KEEL_OK);
    CHECK(keel_subscriber_open_v2(&extended.base, &extended_subscriber) == KEEL_OK);
    if (extended_publisher != nullptr && extended_subscriber != nullptr) {
        unsigned char frame[16] = {};
        const int32_t value = 42;
        std::memcpy(frame, &value, sizeof(value));
        CHECK(keel_publish(extended_publisher, frame, sizeof(frame)) == KEEL_OK);
        unsigned char out[16] = {};
        uint64_t seq = 0;
        CHECK(keel_subscribe(extended_subscriber, out, sizeof(out), &seq) ==
              static_cast<int>(sizeof(out)));
        CHECK(seq == 0);
        int32_t got = 0;
        std::memcpy(&got, out, sizeof(got));
        CHECK(got == value);
    }
    keel_subscriber_destroy(extended_subscriber);
    keel_publisher_destroy(extended_publisher);

    // 旧调用方 struct_size 只覆盖到 header：必须继续读 header，新字段按 0。
    keel_channel_options legacy = {};
    keel_channel_options_init(&legacy);
    legacy.struct_size = offsetof(keel_channel_options, notify);
    legacy.header = 1;
    const std::string legacy_name = UniqueName("opts.legacy");
    legacy.name = legacy_name.c_str();
    legacy.payload_bytes = 16;
    legacy.depth = 2;
    legacy.max_subscribers = 1;
    keel_publisher* legacy_publisher = nullptr;
    keel_subscriber* legacy_subscriber = nullptr;
    CHECK(keel_publisher_create_v2(&legacy, &legacy_publisher) == KEEL_OK);
    CHECK(keel_subscriber_open_v2(&legacy, &legacy_subscriber) == KEEL_OK);
    keel_subscriber_destroy(legacy_subscriber);
    keel_publisher_destroy(legacy_publisher);
}

void TestChannelSwitchesAndWait() {
    std::printf("[options] notify/auth/integrity/encrypt + wait\n");
    keel_channel_options options;
    keel_channel_options_init(&options);
    const std::string notify_name = UniqueName("opts.notify");
    options.name = notify_name.c_str();
    options.payload_bytes = 16;
    options.depth = 4;
    options.max_subscribers = 2;
    options.notify = 1;

    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create_v2(&options, &publisher) == KEEL_OK);
    CHECK(keel_subscriber_open_v2(&options, &subscriber) == KEEL_OK);
    if (publisher != nullptr && subscriber != nullptr) {
        unsigned char frame[16] = {7};
        CHECK(keel_publish(publisher, frame, sizeof(frame)) == KEEL_OK);
        CHECK(keel_subscriber_wait(subscriber, 100ull * 1000 * 1000) == KEEL_OK);
        unsigned char out[16] = {};
        uint64_t seq = 0;
        CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == 16);
        CHECK(out[0] == 7);
        CHECK(keel_subscriber_wait(subscriber, 0) == KEEL_ERROR_EMPTY);
    }
    CHECK(keel_subscriber_wait(nullptr, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);

    unsigned char key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    keel_channel_options enc;
    keel_channel_options_init(&enc);
    const std::string enc_name = UniqueName("opts.enc");
    enc.name = enc_name.c_str();
    enc.payload_bytes = 16;
    enc.depth = 4;
    enc.max_subscribers = 1;
    enc.encrypt = 1;
    publisher = nullptr;
    CHECK(keel_publisher_create_v2(&enc, &publisher) == KEEL_ERROR_OPEN_FAILED);
    CHECK(publisher == nullptr);
    enc.encrypt_key = key;
    enc.encrypt_key_size = 16;
    CHECK(keel_publisher_create_v2(&enc, &publisher) == KEEL_OK);
    subscriber = nullptr;
    CHECK(keel_subscriber_open_v2(&enc, &subscriber) == KEEL_OK);
    if (publisher != nullptr && subscriber != nullptr) {
        unsigned char frame[16];
        std::memset(frame, 0x3C, sizeof(frame));
        CHECK(keel_publish(publisher, frame, sizeof(frame)) == KEEL_OK);
        unsigned char out[16] = {};
        uint64_t seq = 0;
        CHECK(keel_subscribe(subscriber, out, sizeof(out), &seq) == 16);
        CHECK(std::memcmp(out, frame, sizeof(frame)) == 0);
    }
    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);

    keel_channel_options auth = enc;
    const std::string auth_name = UniqueName("opts.auth");
    auth.name = auth_name.c_str();
    auth.encrypt = 0;
    auth.encrypt_key = nullptr;
    auth.encrypt_key_size = 0;
    auth.auth = 2;
    auth.auth_key = key;
    auth.auth_key_size = 16;
    auth.integrity = 1;
    publisher = nullptr;
    subscriber = nullptr;
    CHECK(keel_publisher_create_v2(&auth, &publisher) == KEEL_OK);
    CHECK(keel_subscriber_open_v2(&auth, &subscriber) == KEEL_OK);
    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);
}

void TestBorrowQueue() {
    std::printf("[borrow] queue blocks writer\n");
    const std::string name = UniqueName("borrowq");
    constexpr size_t kPayload = sizeof(int32_t);

    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create(name.c_str(), kPayload, 2, KEEL_DELIVERY_QUEUE, &publisher) ==
          KEEL_OK);
    CHECK(keel_subscriber_open(name.c_str(), kPayload, 2, KEEL_DELIVERY_QUEUE, &subscriber) ==
          KEEL_OK);
    if (publisher == nullptr || subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        keel_subscriber_destroy(subscriber);
        return;
    }

    int32_t value = 100;
    CHECK(keel_publish(publisher, &value, sizeof(value)) == KEEL_OK);

    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    uint64_t borrowed_seq = 999;
    CHECK(keel_subscriber_borrow(subscriber, &borrowed, &borrowed_len, &borrowed_seq) ==
          static_cast<int>(kPayload));
    CHECK(borrowed != nullptr);
    CHECK(borrowed_len == kPayload);
    CHECK(borrowed_seq == 0);
    int32_t got = 0;
    std::memcpy(&got, borrowed, sizeof(got));
    CHECK(got == 100);

    // 未归还时不允许再次借用或读取。
    const void* second_borrow = nullptr;
    size_t second_len = 0;
    uint64_t second_seq = 0;
    CHECK(keel_subscriber_borrow(subscriber, &second_borrow, &second_len, &second_seq) ==
          KEEL_ERROR_BUSY);
    CHECK(second_borrow == nullptr);
    CHECK(second_len == 0);
    unsigned char frame[kPayload] = {};
    uint64_t read_seq = 0;
    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &read_seq) == KEEL_ERROR_BUSY);

    // queue 语义：借出期间游标不动，depth=2 时写者最多再写一帧。
    value = 200;
    CHECK(keel_publish(publisher, &value, sizeof(value)) == KEEL_OK);
    value = 300;
    CHECK(keel_publish(publisher, &value, sizeof(value)) == KEEL_ERROR_FULL);

    // 被借的槽位没有被覆盖（queue 路径水位仍挡住它）。
    std::memcpy(&got, borrowed, sizeof(got));
    CHECK(got == 100);

    keel_stats stats = {};
    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 1);
    CHECK(stats.dropped == 0);
    CHECK(stats.torn == 0);

    keel_subscriber_release(subscriber);
    keel_subscriber_release(subscriber);  // 重复归还安全
    CHECK(keel_publish(publisher, &value, sizeof(value)) == KEEL_OK);

    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &read_seq) ==
          static_cast<int>(kPayload));
    CHECK(read_seq == 1);
    std::memcpy(&got, frame, sizeof(got));
    CHECK(got == 200);

    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &read_seq) ==
          static_cast<int>(kPayload));
    CHECK(read_seq == 2);
    std::memcpy(&got, frame, sizeof(got));
    CHECK(got == 300);

    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 3);
    CHECK(stats.dropped == 0);
    CHECK(stats.torn == 0);

    // 空读与 NULL 参数。
    const void* empty_data = nullptr;
    size_t empty_len = 0;
    uint64_t empty_seq = 123;
    CHECK(keel_subscriber_borrow(subscriber, &empty_data, &empty_len, &empty_seq) ==
          KEEL_ERROR_EMPTY);
    CHECK(empty_data == nullptr);
    CHECK(empty_len == 0);
    CHECK(empty_seq == 123);
    CHECK(keel_subscriber_borrow(nullptr, &empty_data, &empty_len, &empty_seq) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_subscriber_borrow(subscriber, nullptr, &empty_len, &empty_seq) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_subscriber_borrow(subscriber, &empty_data, nullptr, &empty_seq) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_subscriber_borrow(subscriber, &empty_data, &empty_len, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    const auto fake_subscriber =
        reinterpret_cast<keel_subscriber*>(static_cast<uintptr_t>(0xDEADBEEF));
    CHECK(keel_subscriber_borrow(fake_subscriber, &empty_data, &empty_len, &empty_seq) ==
          KEEL_ERROR_INVALID_HANDLE);
    keel_subscriber_release(fake_subscriber);
    keel_subscriber_release(nullptr);

    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);
}

void TestBorrowLatestOverwrite() {
    std::printf("[borrow] latest pins borrowed slot\n");
    const std::string name = UniqueName("borrowl");
    constexpr size_t kPayload = sizeof(int32_t);

    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create(name.c_str(), kPayload, 2, KEEL_DELIVERY_LATEST, &publisher) ==
          KEEL_OK);
    CHECK(keel_subscriber_open(name.c_str(), kPayload, 2, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_OK);
    if (publisher == nullptr || subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        keel_subscriber_destroy(subscriber);
        return;
    }

    int32_t value = 100;
    CHECK(keel_publish(publisher, &value, sizeof(value)) == KEEL_OK);

    const void* borrowed = nullptr;
    size_t borrowed_len = 0;
    uint64_t borrowed_seq = 0;
    CHECK(keel_subscriber_borrow(subscriber, &borrowed, &borrowed_len, &borrowed_seq) ==
          static_cast<int>(kPayload));
    CHECK(borrowed != nullptr);
    CHECK(borrowed_seq == 0);
    int32_t got = 0;
    std::memcpy(&got, borrowed, sizeof(got));
    CHECK(got == 100);

    // 钉槽：depth=2 时第二帧可写另一槽，第三帧碰到借出槽必须失败。
    value = 200;
    CHECK(keel_publish(publisher, &value, sizeof(value)) == KEEL_OK);
    value = 300;
    CHECK(keel_publish(publisher, &value, sizeof(value)) != KEEL_OK);
    std::memcpy(&got, borrowed, sizeof(got));
    CHECK(got == 100);

    keel_stats stats = {};
    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 1);
    CHECK(stats.dropped == 0);

    keel_subscriber_release(subscriber);
    unsigned char frame[kPayload] = {};
    uint64_t read_seq = 0;
    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &read_seq) ==
          static_cast<int>(kPayload));
    std::memcpy(&got, frame, sizeof(got));
    CHECK(got == 200);

    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 2);
    CHECK(stats.torn == 0);

    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);
}

void TestStats() {
    std::printf("[stats] received / dropped / torn\n");
    const std::string name = UniqueName("stats");
    constexpr size_t kPayload = sizeof(int32_t);

    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create(name.c_str(), kPayload, 8, KEEL_DELIVERY_LATEST, &publisher) ==
          KEEL_OK);
    CHECK(keel_subscriber_open(name.c_str(), kPayload, 8, KEEL_DELIVERY_LATEST, &subscriber) ==
          KEEL_OK);
    if (publisher == nullptr || subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        keel_subscriber_destroy(subscriber);
        return;
    }

    keel_stats stats = {};
    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 0);
    CHECK(stats.dropped == 0);
    CHECK(stats.torn == 0);

    for (int32_t i = 0; i < 5; ++i)
        CHECK(keel_publish(publisher, &i, sizeof(i)) == KEEL_OK);

    unsigned char frame[kPayload] = {};
    uint64_t seq = 0;
    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &seq) == static_cast<int>(kPayload));
    CHECK(seq == 4);
    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 1);
    CHECK(stats.dropped == 4);  // seq 0..3 在首次读取前已被覆盖

    for (int32_t i = 5; i < 8; ++i)
        CHECK(keel_publish(publisher, &i, sizeof(i)) == KEEL_OK);
    CHECK(keel_subscribe(subscriber, frame, sizeof(frame), &seq) == static_cast<int>(kPayload));
    CHECK(seq == 7);
    CHECK(keel_subscriber_stats(subscriber, &stats) == KEEL_OK);
    CHECK(stats.received == 2);
    CHECK(stats.dropped == 6);  // 0..3 以及 5、6 被 latest 覆盖跳过
    CHECK(stats.torn == 0);

    // NULL / 失效句柄路径。
    CHECK(keel_subscriber_stats(nullptr, &stats) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(stats.received == 0);
    CHECK(stats.dropped == 0);
    CHECK(stats.torn == 0);
    CHECK(keel_subscriber_stats(subscriber, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    const auto fake = reinterpret_cast<keel_subscriber*>(static_cast<uintptr_t>(0xDEADBEEF));
    keel_stats fake_stats = {};
    fake_stats.received = 7;
    CHECK(keel_subscriber_stats(fake, &fake_stats) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(fake_stats.received == 0);

    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);

    // 打开之前已经发布的帧不应计入 dropped：reader 游标从打开时的 latest 开始。
    const std::string late_name = UniqueName("stats.late");
    keel_publisher* late_publisher = nullptr;
    CHECK(keel_publisher_create(late_name.c_str(), kPayload, 8, KEEL_DELIVERY_LATEST,
                                &late_publisher) == KEEL_OK);
    if (late_publisher != nullptr) {
        for (int32_t i = 0; i < 3; ++i)
            CHECK(keel_publish(late_publisher, &i, sizeof(i)) == KEEL_OK);

        keel_subscriber* late_subscriber = nullptr;
        CHECK(keel_subscriber_open(late_name.c_str(), kPayload, 8, KEEL_DELIVERY_LATEST,
                                   &late_subscriber) == KEEL_OK);
        if (late_subscriber != nullptr) {
            const int32_t value = 99;
            CHECK(keel_publish(late_publisher, &value, sizeof(value)) == KEEL_OK);
            CHECK(keel_subscribe(late_subscriber, frame, sizeof(frame), &seq) ==
                  static_cast<int>(kPayload));
            CHECK(seq == 3);
            CHECK(keel_subscriber_stats(late_subscriber, &stats) == KEEL_OK);
            CHECK(stats.received == 1);
            CHECK(stats.dropped == 0);
        }
        keel_subscriber_destroy(late_subscriber);
        keel_publisher_destroy(late_publisher);
    }
}

// ---------------------------------------------------------------- 发布侧零拷贝

void TestLoan() {
    std::printf("[loan] zero-copy publish / commit / discard\n");
    const std::string name = UniqueName("loan");
    constexpr size_t kPayload = 1024;

    keel_publisher* publisher = nullptr;
    keel_subscriber* subscriber = nullptr;
    CHECK(keel_publisher_create(name.c_str(), kPayload, 4, KEEL_DELIVERY_QUEUE, &publisher) ==
          KEEL_OK);
    CHECK(keel_subscriber_open(name.c_str(), kPayload, 4, KEEL_DELIVERY_QUEUE, &subscriber) ==
          KEEL_OK);
    if (publisher == nullptr || subscriber == nullptr) {
        keel_publisher_destroy(publisher);
        keel_subscriber_destroy(subscriber);
        return;
    }

    void* data = nullptr;
    size_t capacity = 0;
    keel_loan* loan = nullptr;
    CHECK(keel_publisher_loan(publisher, 64, &data, &capacity, &loan) == KEEL_OK);
    CHECK(data != nullptr);
    CHECK(capacity == kPayload);
    CHECK(loan != nullptr);
    if (data == nullptr || loan == nullptr) {
        keel_loan_discard(loan);
        keel_subscriber_destroy(subscriber);
        keel_publisher_destroy(publisher);
        return;
    }

    // 同一发布端同时只允许一笔未提交的 loan；失败时三个出参都被重置。
    void* second_data = reinterpret_cast<void*>(static_cast<uintptr_t>(1));
    size_t second_capacity = 123;
    keel_loan* second = reinterpret_cast<keel_loan*>(static_cast<uintptr_t>(1));
    CHECK(keel_publisher_loan(publisher, 64, &second_data, &second_capacity, &second) ==
          KEEL_ERROR_BUSY);
    CHECK(second_data == nullptr);
    CHECK(second_capacity == 0);
    CHECK(second == nullptr);

    std::memset(data, 0x5A, capacity);
    CHECK(keel_loan_commit(loan) == KEEL_OK);
    CHECK(keel_loan_commit(loan) == KEEL_ERROR_INVALID_HANDLE);  // C 句柄单次使用

    std::vector<unsigned char> frame(kPayload, 0);
    uint64_t seq = 999;
    CHECK(keel_subscribe(subscriber, frame.data(), frame.size(), &seq) ==
          static_cast<int>(kPayload));
    CHECK(seq == 0);
    bool all_5a = true;
    for (unsigned char byte : frame)
        all_5a = all_5a && byte == 0x5A;
    CHECK(all_5a);

    // discard：不发布、不推进序号，读者读不到这一帧。
    CHECK(keel_publisher_loan(publisher, 16, &data, &capacity, &loan) == KEEL_OK);
    keel_loan_discard(loan);
    keel_loan_discard(loan);  // 重复调用安全
    uint64_t empty_seq = 1234;
    CHECK(keel_subscribe(subscriber, frame.data(), frame.size(), &empty_seq) == KEEL_ERROR_EMPTY);
    CHECK(empty_seq == 1234);

    // keel_publish 会作废未完成的 loan：commit 必须失败，且不能发布混合内容。
    CHECK(keel_publisher_loan(publisher, 16, &data, &capacity, &loan) == KEEL_OK);
    const char* tag = "publish-wins";
    std::vector<unsigned char> tagged(kPayload, 0);
    std::memcpy(tagged.data(), tag, std::strlen(tag) + 1);
    CHECK(keel_publish(publisher, tagged.data(), tagged.size()) == KEEL_OK);
    CHECK(keel_loan_commit(loan) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_subscribe(subscriber, frame.data(), frame.size(), &seq) ==
          static_cast<int>(kPayload));
    CHECK(seq == 1);
    CHECK(std::memcmp(frame.data(), tag, std::strlen(tag) + 1) == 0);

    // queue 语义：depth=4 且读者不消费时，第 5 笔 loan 得不到槽位。
    for (int i = 0; i < 4; ++i) {
        CHECK(keel_publisher_loan(publisher, 8, &data, &capacity, &loan) == KEEL_OK);
        if (loan != nullptr) {
            std::memset(data, i, capacity);
            CHECK(keel_loan_commit(loan) == KEEL_OK);
        }
    }
    CHECK(keel_publisher_loan(publisher, 8, &data, &capacity, &loan) == KEEL_ERROR_FULL);

    for (int i = 0; i < 4; ++i) {
        CHECK(keel_subscribe(subscriber, frame.data(), frame.size(), &seq) ==
              static_cast<int>(kPayload));
        CHECK(seq == static_cast<uint64_t>(2 + i));
        CHECK(frame[0] == static_cast<unsigned char>(i));
    }

    // 参数与句柄校验。
    CHECK(keel_publisher_loan(nullptr, 8, &data, &capacity, &loan) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publisher_loan(publisher, 0, &data, &capacity, &loan) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publisher_loan(publisher, kPayload + 1, &data, &capacity, &loan) ==
          KEEL_ERROR_TOO_LARGE);
    CHECK(keel_publisher_loan(publisher, 8, nullptr, &capacity, &loan) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publisher_loan(publisher, 8, &data, nullptr, &loan) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_publisher_loan(publisher, 8, &data, &capacity, nullptr) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_loan_commit(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    keel_loan_discard(nullptr);
    keel_loan_destroy(nullptr);

    const auto fake_loan = reinterpret_cast<keel_loan*>(static_cast<uintptr_t>(0xDEADBEEF));
    CHECK(keel_loan_commit(fake_loan) == KEEL_ERROR_INVALID_HANDLE);
    keel_loan_discard(fake_loan);  // 不解引用伪造指针
    keel_loan_destroy(fake_loan);

    keel_subscriber_destroy(subscriber);
    keel_publisher_destroy(publisher);

    // 发布端先销毁：未提交的 loan 句柄仍可安全回收，commit 明确失败。
    const std::string orphan_name = UniqueName("loan.orphan");
    keel_publisher* orphan_publisher = nullptr;
    CHECK(keel_publisher_create(orphan_name.c_str(), 64, 2, KEEL_DELIVERY_LATEST,
                                &orphan_publisher) == KEEL_OK);
    if (orphan_publisher != nullptr) {
        void* orphan_data = nullptr;
        size_t orphan_capacity = 0;
        keel_loan* orphan = nullptr;
        CHECK(keel_publisher_loan(orphan_publisher, 8, &orphan_data, &orphan_capacity, &orphan) ==
              KEEL_OK);
        keel_publisher_destroy(orphan_publisher);
        CHECK(keel_loan_commit(orphan) == KEEL_ERROR_INVALID_HANDLE);
        keel_loan_discard(orphan);
    }
}

// ---------------------------------------------------------------- CDR

struct CdrPacket {
    uint8_t kind;
    uint32_t seq;
    uint8_t flags;
    uint8_t tail_padding[3];  // ABI 尾部填充：CDR 不编码，但字段表必须覆盖到末尾
};

struct CdrWide {
    uint8_t tag;
    double value;
};

struct CdrPoint {
    float x;
    float y;
};

struct CdrTrack {
    uint32_t id;
    CdrPoint point;
};

keel_cdr_type MakeCdrType(const char* name, const keel_cdr_field* fields, size_t count, size_t size,
                          size_t align) {
    keel_cdr_type type;
    keel_cdr_type_init(&type);
    type.name = name;
    type.fields = fields;
    type.field_count = count;
    type.size = size;
    type.align = align;
    return type;
}

bool SameBytes(const void* actual, const unsigned char* expected, size_t size) {
    return std::memcmp(actual, expected, size) == 0;
}

void TestCdr() {
    std::printf("[cdr] encode / decode / encoded_size\n");

    const keel_cdr_field kPacketFields[] = {
        {"kind", "uint8", offsetof(CdrPacket, kind), sizeof(((CdrPacket*)nullptr)->kind)},
        {"seq", "uint32", offsetof(CdrPacket, seq), sizeof(((CdrPacket*)nullptr)->seq)},
        {"flags", "uint8", offsetof(CdrPacket, flags), sizeof(((CdrPacket*)nullptr)->flags)},
        {"tail_padding", "uint8", offsetof(CdrPacket, tail_padding),
         sizeof(((CdrPacket*)nullptr)->tail_padding)},
    };
    const keel_cdr_type packet_type =
        MakeCdrType("CdrPacket", kPacketFields, 4, sizeof(CdrPacket), alignof(CdrPacket));

    char errbuf[256] = {};
    keel_cdr_codec* codec = nullptr;
    CHECK(keel_cdr_codec_create(&packet_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, errbuf,
                                sizeof(errbuf), &codec) == KEEL_OK);
    CHECK(codec != nullptr);
    CHECK(errbuf[0] == '\0');  // 成功时清空
    if (codec == nullptr) {
        return;
    }
    CHECK(keel_cdr_encoded_size(codec) == 9);  // 12 字节的 POD 线格式只有 9 字节

    CdrPacket packet = {};
    packet.kind = 7;
    packet.seq = 0x11223344u;
    packet.flags = 9;

    unsigned char wire[16] = {};
    size_t written = 0;
    CHECK(keel_cdr_encode(codec, &packet, wire, sizeof(wire), &written) == KEEL_OK);
    CHECK(written == 9);
    const unsigned char expected_le[9] = {0x07, 0x00, 0x00, 0x00, 0x44, 0x33, 0x22, 0x11, 0x09};
    CHECK(SameBytes(wire, expected_le, sizeof(expected_le)));

    CdrPacket decoded = {};
    CHECK(keel_cdr_decode(codec, wire, written, &decoded) == KEEL_OK);
    CHECK(decoded.kind == 7);
    CHECK(decoded.seq == 0x11223344u);
    CHECK(decoded.flags == 9);

    // 容量不足：写出所需长度，一个字节都不写。
    unsigned char tiny[4] = {0xAA, 0xAA, 0xAA, 0xAA};
    size_t needed = 0;
    CHECK(keel_cdr_encode(codec, &packet, tiny, sizeof(tiny), &needed) ==
          KEEL_ERROR_BUFFER_TOO_SMALL);
    CHECK(needed == 9);
    CHECK(tiny[0] == 0xAA && tiny[3] == 0xAA);
    CHECK(keel_cdr_decode(codec, wire, 8, &decoded) == KEEL_ERROR_BUFFER_TOO_SMALL);
    CHECK(keel_cdr_decode(codec, wire, sizeof(wire), &decoded) == KEEL_OK);  // 尾部多余字节忽略

    // 大端：逐值反转，宽度由字段类型决定。
    keel_cdr_codec* be = nullptr;
    CHECK(keel_cdr_codec_create(&packet_type, KEEL_CDR_BIG, KEEL_CDR_XCDR1, nullptr, 0, &be) ==
          KEEL_OK);
    if (be != nullptr) {
        CHECK(keel_cdr_encoded_size(be) == 9);
        CHECK(keel_cdr_encode(be, &packet, wire, sizeof(wire), &written) == KEEL_OK);
        const unsigned char expected_be[9] = {0x07, 0x00, 0x00, 0x00, 0x11, 0x22, 0x33, 0x44, 0x09};
        CHECK(SameBytes(wire, expected_be, sizeof(expected_be)));
        CdrPacket be_decoded = {};
        CHECK(keel_cdr_decode(be, wire, written, &be_decoded) == KEEL_OK);
        CHECK(be_decoded.seq == 0x11223344u);
        keel_cdr_codec_destroy(be);
        keel_cdr_codec_destroy(be);  // 重复 destroy 安全
    }

    // XCDR2 把对齐上限压到 4：同一个 {uint8; double} 从 16 字节变成 12 字节。
    const keel_cdr_field kWideFields[] = {
        {"tag", "uint8", offsetof(CdrWide, tag), sizeof(((CdrWide*)nullptr)->tag)},
        {"value", "double", offsetof(CdrWide, value), sizeof(((CdrWide*)nullptr)->value)},
    };
    const keel_cdr_type wide_type =
        MakeCdrType("CdrWide", kWideFields, 2, sizeof(CdrWide), alignof(CdrWide));
    keel_cdr_codec* wide1 = nullptr;
    keel_cdr_codec* wide2 = nullptr;
    CHECK(keel_cdr_codec_create(&wide_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, nullptr, 0, &wide1) ==
          KEEL_OK);
    CHECK(keel_cdr_codec_create(&wide_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR2, nullptr, 0, &wide2) ==
          KEEL_OK);
    CHECK(keel_cdr_encoded_size(wide1) == 16);
    CHECK(keel_cdr_encoded_size(wide2) == 12);
    keel_cdr_codec_destroy(wide1);
    keel_cdr_codec_destroy(wide2);

    // 嵌套结构体：先注册内层类型，外层用 type_name 引用。
    const keel_cdr_field kPointFields[] = {
        {"x", "float32", offsetof(CdrPoint, x), sizeof(((CdrPoint*)nullptr)->x)},
        {"y", "float32", offsetof(CdrPoint, y), sizeof(((CdrPoint*)nullptr)->y)},
    };
    const keel_cdr_type point_type =
        MakeCdrType("CdrPoint", kPointFields, 2, sizeof(CdrPoint), alignof(CdrPoint));
    const keel_cdr_field kTrackFields[] = {
        {"id", "uint32", offsetof(CdrTrack, id), sizeof(((CdrTrack*)nullptr)->id)},
        {"point", "CdrPoint", offsetof(CdrTrack, point), sizeof(((CdrTrack*)nullptr)->point)},
    };
    const keel_cdr_type track_type =
        MakeCdrType("CdrTrack", kTrackFields, 2, sizeof(CdrTrack), alignof(CdrTrack));

    // 未注册时编译失败，errbuf 指明是哪个类型。
    keel_cdr_codec* unregistered = nullptr;
    errbuf[0] = '\0';
    CHECK(keel_cdr_codec_create(&track_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, errbuf,
                                sizeof(errbuf), &unregistered) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(unregistered == nullptr);
    CHECK(std::string(errbuf).find("CdrPoint") != std::string::npos);

    CHECK(keel_cdr_register_type(&point_type, nullptr, 0) == KEEL_OK);
    CHECK(keel_cdr_register_type(&point_type, nullptr, 0) == KEEL_OK);  // 幂等
    keel_cdr_codec* track_codec = nullptr;
    CHECK(keel_cdr_codec_create(&track_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, nullptr, 0,
                                &track_codec) == KEEL_OK);
    CHECK(track_codec != nullptr);
    if (track_codec != nullptr) {
        CHECK(keel_cdr_encoded_size(track_codec) == 12);
        CdrTrack track = {};
        track.id = 42;
        track.point.x = 1.5f;
        track.point.y = -2.25f;
        unsigned char track_wire[12] = {};
        size_t track_size = 0;
        CHECK(keel_cdr_encode(track_codec, &track, track_wire, sizeof(track_wire), &track_size) ==
              KEEL_OK);
        CHECK(track_size == 12);
        CdrTrack track_out = {};
        CHECK(keel_cdr_decode(track_codec, track_wire, track_size, &track_out) == KEEL_OK);
        CHECK(track_out.id == 42);
        CHECK(track_out.point.x == 1.5f);
        CHECK(track_out.point.y == -2.25f);
        keel_cdr_codec_destroy(track_codec);
    }
    CHECK(keel_cdr_unregister_type("CdrPoint") == 1);
    CHECK(keel_cdr_unregister_type("CdrPoint") == 0);
    CHECK(keel_cdr_unregister_type(nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    keel_cdr_clear_types();  // 空表下安全

    // 描述校验：非法字段 / 非法枚举 / struct_size 过小。
    keel_cdr_codec* probe = nullptr;
    keel_cdr_type broken = packet_type;
    broken.field_count = 0;
    CHECK(keel_cdr_codec_create(&broken, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, errbuf, sizeof(errbuf),
                                &probe) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(probe == nullptr);
    CHECK(errbuf[0] != '\0');

    broken = packet_type;
    broken.struct_size = sizeof(keel_cdr_type) - 1;
    probe = reinterpret_cast<keel_cdr_codec*>(static_cast<uintptr_t>(1));
    CHECK(keel_cdr_codec_create(&broken, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, nullptr, 0, &probe) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(probe == nullptr);

    CHECK(keel_cdr_codec_create(&packet_type, 7, KEEL_CDR_XCDR1, errbuf, sizeof(errbuf), &probe) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(probe == nullptr);
    CHECK(keel_cdr_codec_create(&packet_type, KEEL_CDR_LITTLE, 7, nullptr, 0, &probe) ==
          KEEL_ERROR_INVALID_ARGUMENT);

    // 非法描述：字段越界。
    keel_cdr_field bad_fields[4] = {kPacketFields[0], kPacketFields[1], kPacketFields[2],
                                    kPacketFields[3]};
    bad_fields[2].offset = sizeof(CdrPacket);
    keel_cdr_type bad_type =
        MakeCdrType("CdrBad", bad_fields, 4, sizeof(CdrPacket), alignof(CdrPacket));
    CHECK(keel_cdr_codec_create(&bad_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, errbuf, sizeof(errbuf),
                                &probe) == KEEL_ERROR_INVALID_ARGUMENT);

    // 参数与句柄校验。
    CHECK(keel_cdr_codec_create(nullptr, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, nullptr, 0, &probe) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_cdr_codec_create(&packet_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, nullptr, 0,
                                nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    keel_cdr_type_init(nullptr);  // NULL 安全
    CHECK(keel_cdr_register_type(nullptr, nullptr, 0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_cdr_unregister_type("never.registered") == 0);

    keel_cdr_codec* check = nullptr;
    CHECK(keel_cdr_codec_create(&packet_type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, nullptr, 0,
                                &check) == KEEL_OK);
    if (check != nullptr) {
        CHECK(keel_cdr_encoded_size(check) == 9);
        CHECK(keel_cdr_encode(check, nullptr, wire, sizeof(wire), &written) ==
              KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_cdr_encode(check, &packet, nullptr, sizeof(wire), &written) ==
              KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_cdr_encode(check, &packet, wire, sizeof(wire), nullptr) ==
              KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_cdr_decode(check, nullptr, 9, &decoded) == KEEL_ERROR_INVALID_ARGUMENT);
        CHECK(keel_cdr_decode(check, wire, 9, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
        keel_cdr_codec_destroy(check);
        CHECK(keel_cdr_encoded_size(check) == 0);  // 已销毁
        CHECK(keel_cdr_encode(check, &packet, wire, sizeof(wire), &written) ==
              KEEL_ERROR_INVALID_HANDLE);
        CHECK(keel_cdr_decode(check, wire, 9, &decoded) == KEEL_ERROR_INVALID_HANDLE);
        keel_cdr_codec_destroy(check);  // 重复 destroy 安全
    }
    keel_cdr_codec_destroy(nullptr);
    const auto fake_codec = reinterpret_cast<keel_cdr_codec*>(static_cast<uintptr_t>(0xDEADBEEF));
    CHECK(keel_cdr_encoded_size(fake_codec) == 0);
    CHECK(keel_cdr_encode(fake_codec, &packet, wire, sizeof(wire), &written) ==
          KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_cdr_decode(fake_codec, wire, 9, &decoded) == KEEL_ERROR_INVALID_HANDLE);
    keel_cdr_codec_destroy(fake_codec);
    keel_cdr_codec_destroy(codec);
}

}  // namespace

int main() {
    TestAbiVersion();
    TestStrerror();
    TestEndToEnd();
    TestQueueDelivery();
    TestPublishEx();
    TestChannelOptions();
    TestChannelSwitchesAndWait();
    TestBorrowQueue();
    TestBorrowLatestOverwrite();
    TestStats();
    TestInvalidArguments();
    TestDestroySafety();
    TestReaderSlotReuse();
    TestLayoutMismatch();
    TestLoan();
    TestCdr();

    if (g_failures != 0) {
        std::printf("capi_test: %d checks, %d failure(s)\n", g_checks, g_failures);
        return 1;
    }
    std::printf("capi_test: %d checks passed\n", g_checks);
    return 0;
}
