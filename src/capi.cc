// Keel 稳定 C ABI 的实现。
//
// 边界规则：
//   - 所有导出函数都在 extern "C" 中，并且不向调用方抛异常；内部异常在
//     边界处映射为稳定错误码。
//   - 句柄不是直接 new/delete 的所有权传递，而是登记在一张以句柄地址为键的
//     注册表里（见 LiveRegistry）。destroy 等价于"从注册表摘除 + 延迟释放"。
//
// 为什么重复 destroy 安全：
//   1. destroy(NULL) 直接返回；
//   2. 第一次 destroy 在独占锁下把 shared_ptr 从注册表移出，之后表里不再有
//      这个键；
//   3. 第二次 destroy 查表失败，直接返回，**不会解引用这个指针**，更不会
//      再次 delete；
//   4. shared_ptr 还顺带保证并发安全：如果另一线程正在 publish/subscribe，
//      它手里有一份 shared_ptr，对象会等那次调用返回后才析构。
//
// 这里选注册表而不是"在句柄里放标记位"：标记位要么要求句柄内存永不释放
// （每创建一个通道泄漏一块），要么需要在已经释放的内存上读写（UAF）。
// 地址被分配器复用后，陈旧指针理论上可能命中新句柄（ABA）；正常用法是
// destroy 之后不再使用该句柄，C ABI 在"地址即句柄"的形态下无法彻底消除
// 这一点。
//
// 句柄内部现在直接使用 keel::Publisher / keel::Subscriber：后者的析构/Close
// 已经负责 DetachReader，Open 也已经按段头真实布局校验。C 侧只额外维护
// 借用状态和累计统计；统计需要读打开时的游标，因此 Open 时临时多映射一次
// Ring 视图（仅 latest 通道，用于 dropped 基线）。

#include "keel/capi.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "keel/cdr.h"
#include "keel/channel.h"

struct keel_publisher {
    keel::Publisher impl;
};

/// 发布侧零拷贝句柄：weak_ptr 只用来判断发布端还在不在（commit 需要它的
/// CommitEx），loan 本身持有底层 keel::Publisher::Loan，生命周期独立于发布端。
struct keel_loan {
    std::weak_ptr<keel_publisher> owner;
    keel::Publisher::Loan impl;
};

/// CDR codec 句柄：编译后只读，可被多线程并发 Encode/Decode。
struct keel_cdr_codec {
    keel::cdr::Codec impl;
};

struct keel_subscriber {
    keel::Subscriber impl;
    size_t payload_bytes = 0;
    bool header = false;
    keel::Delivery delivery = keel::Delivery::kLatest;
    bool borrowed = false;  // 是否有未归还的 Borrow
    uint64_t received = 0;
    uint64_t dropped = 0;
    uint64_t torn = 0;
    uint64_t next_seq = 0;  // latest 通道上期望交付的下一个序号
};

namespace {

using PublisherPtr = std::shared_ptr<keel_publisher>;
using SubscriberPtr = std::shared_ptr<keel_subscriber>;

constexpr size_t kDefaultPayloadBytes = 64;
constexpr size_t kDefaultDepth = 8;
constexpr size_t kDefaultMaxSubscribers = 4;
constexpr size_t kMaxSubscribers = KEEL_MAX_SUBSCRIBERS;
constexpr size_t kMaxPayloadBytes = KEEL_MAX_PAYLOAD_BYTES;
constexpr size_t kMaxDepth = KEEL_MAX_DEPTH;
constexpr size_t kMaxNameBytes = KEEL_MAX_NAME_BYTES;
constexpr uint64_t kDefaultLeaseTimeoutNs = 200ull * 1000 * 1000;

struct LiveRegistry {
    std::shared_mutex mutex;
    std::unordered_map<keel_publisher*, PublisherPtr> publishers;
    std::unordered_map<keel_subscriber*, SubscriberPtr> subscribers;
    std::unordered_map<keel_loan*, std::shared_ptr<keel_loan>> loans;
    std::unordered_map<keel_cdr_codec*, std::shared_ptr<keel_cdr_codec>> codecs;
};

LiveRegistry& Registry() {
    static LiveRegistry registry;
    return registry;
}

PublisherPtr FindPublisher(keel_publisher* handle) {
    LiveRegistry& registry = Registry();
    std::shared_lock<std::shared_mutex> lock(registry.mutex);
    const auto it = registry.publishers.find(handle);
    if (it == registry.publishers.end())
        return nullptr;
    return it->second;
}

SubscriberPtr FindSubscriber(keel_subscriber* handle) {
    LiveRegistry& registry = Registry();
    std::shared_lock<std::shared_mutex> lock(registry.mutex);
    const auto it = registry.subscribers.find(handle);
    if (it == registry.subscribers.end())
        return nullptr;
    return it->second;
}

void RegisterPublisher(const PublisherPtr& handle) {
    LiveRegistry& registry = Registry();
    std::unique_lock<std::shared_mutex> lock(registry.mutex);
    registry.publishers.emplace(handle.get(), handle);
}

void RegisterSubscriber(const SubscriberPtr& handle) {
    LiveRegistry& registry = Registry();
    std::unique_lock<std::shared_mutex> lock(registry.mutex);
    registry.subscribers.emplace(handle.get(), handle);
}

/// 原子地摘除 loan 句柄：commit / discard / destroy 都只允许第一次调用真正
/// 生效，后续调用拿到 INVALID_HANDLE 或安全空操作。返回被摘除的句柄（可能为空）。
std::shared_ptr<keel_loan> TakeLoan(keel_loan* handle) {
    LiveRegistry& registry = Registry();
    std::unique_lock<std::shared_mutex> lock(registry.mutex);
    const auto it = registry.loans.find(handle);
    if (it == registry.loans.end())
        return nullptr;
    std::shared_ptr<keel_loan> taken = std::move(it->second);
    registry.loans.erase(it);
    return taken;
}

std::shared_ptr<keel_cdr_codec> FindCodec(const keel_cdr_codec* handle) {
    LiveRegistry& registry = Registry();
    std::shared_lock<std::shared_mutex> lock(registry.mutex);
    const auto it = registry.codecs.find(const_cast<keel_cdr_codec*>(handle));
    if (it == registry.codecs.end())
        return nullptr;
    return it->second;
}

bool ValidChannelArgs(const char* name, size_t payload_bytes, size_t depth, size_t max_subscribers,
                      int delivery) {
    if (name == nullptr || name[0] == '\0')
        return false;
    if (std::strlen(name) > kMaxNameBytes)
        return false;
    if (payload_bytes == 0 || payload_bytes > kMaxPayloadBytes)
        return false;
    if (depth == 0 || depth > kMaxDepth || (depth & (depth - 1)) != 0)
        return false;
    if (max_subscribers == 0 || max_subscribers > kMaxSubscribers)
        return false;
    return delivery == KEEL_DELIVERY_LATEST || delivery == KEEL_DELIVERY_QUEUE ||
           delivery == KEEL_DELIVERY_DROP_OLDEST;
}

constexpr size_t kChannelOptionsV1Size = offsetof(keel_channel_options, header);

bool ChannelOptionsReadable(const keel_channel_options* options) {
    return options != nullptr && options->struct_size >= kChannelOptionsV1Size;
}

bool FieldPresent(const keel_channel_options* options, size_t end) {
    return options != nullptr && options->struct_size >= end;
}

int ChannelHeaderFlag(const keel_channel_options* options) {
    if (!FieldPresent(options, offsetof(keel_channel_options, header) + sizeof(int))) {
        return 0;
    }
    return options->header;
}

keel::ChannelOptions MakeOptions(const char* name, size_t payload_bytes, size_t depth,
                                 size_t max_subscribers, int delivery, uint64_t lease_timeout_ns,
                                 int header = 0) {
    keel::ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload_bytes;
    opts.depth = depth;
    opts.max_subscribers = max_subscribers;
    if (delivery == KEEL_DELIVERY_QUEUE) {
        opts.delivery = keel::Delivery::kQueue;
    } else if (delivery == KEEL_DELIVERY_DROP_OLDEST) {
        opts.delivery = keel::Delivery::kDropOldest;
    } else {
        opts.delivery = keel::Delivery::kLatest;
    }
    opts.lease_timeout_ns = lease_timeout_ns;
    opts.header = header != 0;
    return opts;
}

keel::ChannelOptions MakeOptionsV2(const keel_channel_options* options) {
    keel::ChannelOptions opts =
        MakeOptions(options->name, options->payload_bytes, options->depth, options->max_subscribers,
                    options->delivery, options->lease_timeout_ns, ChannelHeaderFlag(options));
    if (FieldPresent(options, offsetof(keel_channel_options, notify) + sizeof(int))) {
        opts.notify = options->notify != 0;
    }
    if (FieldPresent(options, offsetof(keel_channel_options, auth) + sizeof(int))) {
        if (options->auth == 1) {
            opts.auth = keel::e2e::AuthMode::kMac32;
        } else if (options->auth == 2) {
            opts.auth = keel::e2e::AuthMode::kMac64;
        } else {
            opts.auth = keel::e2e::AuthMode::kNone;
        }
    }
    if (FieldPresent(options, offsetof(keel_channel_options, integrity) + sizeof(int))) {
        opts.integrity = options->integrity != 0 ? keel::Integrity::kOn : keel::Integrity::kOff;
    }
    if (FieldPresent(options, offsetof(keel_channel_options, encrypt) + sizeof(int))) {
        opts.encrypt = options->encrypt != 0;
    }
    if (FieldPresent(options, offsetof(keel_channel_options, auth_key) + sizeof(const void*))) {
        opts.auth_key = static_cast<const std::byte*>(options->auth_key);
    }
    if (FieldPresent(options, offsetof(keel_channel_options, auth_key_size) + sizeof(size_t))) {
        opts.auth_key_size = options->auth_key_size;
    }
    if (FieldPresent(options, offsetof(keel_channel_options, encrypt_key) + sizeof(const void*))) {
        opts.encrypt_key = static_cast<const std::byte*>(options->encrypt_key);
    }
    if (FieldPresent(options,
                     offsetof(keel_channel_options, encrypt_key_size) + sizeof(size_t))) {
        opts.encrypt_key_size = options->encrypt_key_size;
    }
    return opts;
}

uint64_t ReaderCursorAtOpen(const keel::ChannelOptions& opts, uint32_t reader) {
    // Subscriber::Open 会把读者游标设在当前 latest_seq。这里再映射一次段，
    // 直接读该读者的游标，作为"打开时已经消费到哪一帧"的统计基线。
    const size_t readers = keel::dp::WithDebugReaders(opts.max_subscribers);
    const size_t slot_bytes = keel::detail::SlotBytes(opts);
    const bool integrity = opts.integrity == keel::Integrity::kOn;
    const size_t bytes =
        keel::dp::Ring::RequiredBytes(opts.depth, slot_bytes, readers, integrity, opts.hugepage);
    auto segment = keel::pal::ShmSegment::Open(keel::detail::SegmentName(opts.name), bytes);
    if (!segment.has_value())
        return 0;
    keel::dp::Ring ring(segment->data(), segment->size(), opts.depth, slot_bytes, readers,
                        /*init=*/false, 0, integrity, 0, opts.hugepage);
    return ring.reader_cursor(reader);
}

void NoteDelivered(keel_subscriber* subscriber, uint64_t seq) {
    if (subscriber->delivery == keel::Delivery::kLatest) {
        if (seq > subscriber->next_seq)
            subscriber->dropped += seq - subscriber->next_seq;
        subscriber->next_seq = seq + 1;
    }
    ++subscriber->received;
}

// ---------------------------------------------------------------------------
// CDR：C 布局描述 → keel::idl::TypeDesc
// ---------------------------------------------------------------------------

/// 描述转换的产物。TypeDesc 只存指针，所以 strings / fields 必须比它活得久：
/// codec 编译期间由栈上对象担保，注册类型则由下面的注册表持有。
struct CdrDescStorage {
    std::vector<std::string> strings;
    std::vector<keel::idl::FieldDesc> fields;
    keel::idl::TypeDesc desc{};
};

/// 已注册的嵌套类型。cdr.h 的全局注册表保存 TypeDesc 的**副本**，字段指针仍
/// 指向这里的 storage，因此这个对象必须活到 unregister / clear。
struct CdrRegisteredType {
    CdrDescStorage storage;
    std::string name;
};

std::mutex& CdrTypesMutex() {
    static std::mutex mutex;
    return mutex;
}

std::map<std::string, std::unique_ptr<CdrRegisteredType>>& CdrTypes() {
    static std::map<std::string, std::unique_ptr<CdrRegisteredType>> types;
    return types;
}

/// 字段数上限：真正的 IDL 类型只有几十个字段，这个上限只用来挡住畸形输入
/// 导致的巨额分配（与调度槽位同一口径）。
constexpr size_t kMaxCdrFields = 4096;

/// 写错误文案：始终 NUL 结尾、不越界；截断时回退到完整 UTF-8 码点。
void WriteCdrError(char* errbuf, size_t errbuf_len, const std::string& text) {
    if (errbuf == nullptr || errbuf_len == 0)
        return;
    size_t keep = text.size();
    if (keep > errbuf_len - 1) {
        keep = errbuf_len - 1;
        while (keep > 0 && keep < text.size() &&
               (static_cast<unsigned char>(text[keep]) & 0xC0u) == 0x80u) {
            --keep;  // 截断点落在多字节序列中间：退到这个码点的起点之前
        }
    }
    std::memcpy(errbuf, text.data(), keep);
    errbuf[keep] = '\0';
}

bool ValidCdrName(const char* text) {
    return text != nullptr && text[0] != '\0' && std::strlen(text) <= kMaxNameBytes;
}

/// 校验并转换一份 C 描述。失败时 error 里是可读原因（UTF-8）。
/// 先做逐字段的范围检查，再交给 idl::Validate 查重叠 / 覆盖 / 哈希——规则只
/// 实现一遍，避免 C 侧和 C++ 侧各有一套会漂移的校验。
bool BuildCdrDesc(const keel_cdr_type* type, CdrDescStorage* storage, std::string* error) {
    if (type == nullptr) {
        *error = "type 为 NULL";
        return false;
    }
    if (type->struct_size < sizeof(keel_cdr_type)) {
        *error = "struct_size 小于当前 keel_cdr_type 的尺寸（先用 keel_cdr_type_init 初始化）";
        return false;
    }
    if (!ValidCdrName(type->name)) {
        *error = "类型名必须是长度不超过 KEEL_MAX_NAME_BYTES 的非空 UTF-8 串";
        return false;
    }
    if (type->field_count == 0 || type->fields == nullptr) {
        *error = "fields 为 NULL 或 field_count 为 0：字段表必须非空";
        return false;
    }
    if (type->field_count > kMaxCdrFields) {
        *error = "field_count 超过上限 " + std::to_string(kMaxCdrFields);
        return false;
    }
    if (type->size == 0 || type->size > std::numeric_limits<uint32_t>::max()) {
        *error = "size 必须在 [1, UINT32_MAX] 内";
        return false;
    }
    if (type->align == 0 || type->align > std::numeric_limits<uint32_t>::max()) {
        *error = "align 必须在 [1, UINT32_MAX] 内";
        return false;
    }

    storage->strings.clear();
    storage->fields.assign(type->field_count, keel::idl::FieldDesc{});
    // 先一次性 reserve 到位：后面取 c_str() 的指针必须保持稳定。
    storage->strings.reserve(type->field_count * 2 + 1);
    storage->strings.emplace_back(type->name);

    for (size_t i = 0; i < type->field_count; ++i) {
        const keel_cdr_field& field = type->fields[i];
        const std::string index = "字段 #" + std::to_string(i) + " ";
        if (!ValidCdrName(field.name)) {
            *error = index + "的 name 为 NULL / 空 / 超过 KEEL_MAX_NAME_BYTES";
            return false;
        }
        if (!ValidCdrName(field.type_name)) {
            *error = index + "的 type_name 为 NULL / 空 / 超过 KEEL_MAX_NAME_BYTES";
            return false;
        }
        if (field.offset > std::numeric_limits<uint32_t>::max()) {
            *error = index + "的 offset 超过 32 位（CDR 计划的 POD 偏移是 uint32）";
            return false;
        }
        if (field.size == 0 || field.size > std::numeric_limits<uint32_t>::max()) {
            *error = index + "的 size 必须在 [1, UINT32_MAX] 内";
            return false;
        }
        storage->strings.emplace_back(field.name);
        storage->strings.emplace_back(field.type_name);
        keel::idl::FieldDesc& converted = storage->fields[i];
        converted.name = storage->strings[storage->strings.size() - 2].c_str();
        converted.offset = static_cast<uint32_t>(field.offset);
        converted.size = static_cast<uint32_t>(field.size);
        converted.type_name = storage->strings[storage->strings.size() - 1].c_str();
    }

    keel::idl::TypeDesc& desc = storage->desc;
    desc.name = storage->strings[0].c_str();
    desc.size = static_cast<uint32_t>(type->size);
    desc.align = static_cast<uint32_t>(type->align);
    desc.fields = storage->fields.data();
    desc.field_count = type->field_count;
    desc.layout_hash = keel::idl::HashLayout(desc.name, desc.fields, desc.field_count);
    return keel::idl::Validate(desc, error);
}

keel::cdr::Encoding MakeCdrEncoding(int endianness, int version, bool* valid) {
    *valid = false;
    keel::cdr::Encoding enc;
    switch (endianness) {
        case KEEL_CDR_LITTLE:
            enc.endianness = keel::cdr::Endianness::kLittle;
            break;
        case KEEL_CDR_BIG:
            enc.endianness = keel::cdr::Endianness::kBig;
            break;
        default:
            return enc;
    }
    switch (version) {
        case KEEL_CDR_XCDR1:
            enc.version = keel::cdr::Version::kXcdr1;
            break;
        case KEEL_CDR_XCDR2:
            enc.version = keel::cdr::Version::kXcdr2;
            break;
        default:
            return enc;
    }
    *valid = true;
    return enc;
}

int CreatePublisher(const keel::ChannelOptions& opts, keel_publisher** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    try {
        PublisherPtr handle = std::make_shared<keel_publisher>();
        auto created = keel::Publisher::Create(opts);
        if (!created.has_value())
            return KEEL_ERROR_OPEN_FAILED;

        handle->impl = std::move(*created);
        RegisterPublisher(handle);
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

int OpenSubscriber(const keel::ChannelOptions& opts, keel_subscriber** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    try {
        SubscriberPtr handle = std::make_shared<keel_subscriber>();
        auto opened = keel::Subscriber::Open(opts);
        if (!opened.has_value())
            return KEEL_ERROR_OPEN_FAILED;

        handle->impl = std::move(*opened);
        handle->payload_bytes = opts.payload_bytes;
        handle->header = opts.header;
        handle->delivery = opts.delivery;
        if (opts.delivery == keel::Delivery::kLatest)
            handle->next_seq = ReaderCursorAtOpen(opts, handle->impl.id());
        RegisterSubscriber(handle);
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

}  // namespace

extern "C" uint32_t keel_abi_version(void) {
    return KEEL_ABI_VERSION;
}

extern "C" const char* keel_strerror(int code) {
    switch (code) {
        case KEEL_OK:
            return "ok";
        case KEEL_ERROR_INVALID_ARGUMENT:
            return "invalid argument";
        case KEEL_ERROR_EMPTY:
            return "no data available";
        case KEEL_ERROR_INVALID_HANDLE:
            return "invalid handle";
        case KEEL_ERROR_OPEN_FAILED:
            return "failed to create or open channel";
        case KEEL_ERROR_TOO_LARGE:
            return "payload too large";
        case KEEL_ERROR_BUFFER_TOO_SMALL:
            return "output buffer too small";
        case KEEL_ERROR_FULL:
            return "channel full";
        case KEEL_ERROR_TORN:
            return "torn read";
        case KEEL_ERROR_NOT_INITIALIZED:
            return "channel not initialized";
        case KEEL_ERROR_NO_MEMORY:
            return "out of memory";
        case KEEL_ERROR_INTERNAL:
            return "internal error";
        case KEEL_ERROR_BUSY:
            return "subscriber busy";
        default:
            return "unknown error";
    }
}

extern "C" void keel_channel_options_init(keel_channel_options* options) {
    if (options == nullptr)
        return;
    options->struct_size = sizeof(keel_channel_options);
    options->name = nullptr;
    options->payload_bytes = kDefaultPayloadBytes;
    options->depth = kDefaultDepth;
    options->max_subscribers = kDefaultMaxSubscribers;
    options->delivery = KEEL_DELIVERY_LATEST;
    options->lease_timeout_ns = kDefaultLeaseTimeoutNs;
    options->header = 0;
    options->notify = 0;
    options->auth = 0;
    options->integrity = 0;
    options->encrypt = 0;
    options->auth_key = nullptr;
    options->auth_key_size = 0;
    options->encrypt_key = nullptr;
    options->encrypt_key_size = 0;
}

extern "C" int keel_publisher_create(const char* name, size_t payload_bytes, size_t depth,
                                     int delivery, keel_publisher** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    if (!ValidChannelArgs(name, payload_bytes, depth, kDefaultMaxSubscribers, delivery))
        return KEEL_ERROR_INVALID_ARGUMENT;
    return CreatePublisher(MakeOptions(name, payload_bytes, depth, kDefaultMaxSubscribers, delivery,
                                       kDefaultLeaseTimeoutNs),
                           out);
}

extern "C" int keel_publisher_create_v2(const keel_channel_options* options, keel_publisher** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    if (!ChannelOptionsReadable(options))
        return KEEL_ERROR_INVALID_ARGUMENT;
    if (!ValidChannelArgs(options->name, options->payload_bytes, options->depth,
                          options->max_subscribers, options->delivery))
        return KEEL_ERROR_INVALID_ARGUMENT;
    return CreatePublisher(MakeOptionsV2(options), out);
}

extern "C" int64_t keel_publish_ex(keel_publisher* publisher, const void* data, size_t len) {
    if (publisher == nullptr || data == nullptr || len == 0)
        return KEEL_ERROR_INVALID_ARGUMENT;

    try {
        PublisherPtr handle = FindPublisher(publisher);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        if (len > handle->impl.payload_bytes())
            return KEEL_ERROR_TOO_LARGE;

        const auto status = handle->impl.PublishEx(data, len);
        switch (status) {
            case keel::dp::PublishStatus::kOk: {
                const uint64_t published = handle->impl.published();
                if (published == 0)
                    return KEEL_ERROR_INTERNAL;
                return static_cast<int64_t>(published - 1);
            }
            case keel::dp::PublishStatus::kPayloadTooLarge:
                return KEEL_ERROR_TOO_LARGE;
            case keel::dp::PublishStatus::kPayloadShort:
                return KEEL_ERROR_INVALID_ARGUMENT;
            case keel::dp::PublishStatus::kFull:
                return KEEL_ERROR_FULL;
            case keel::dp::PublishStatus::kNotInitialized:
                return KEEL_ERROR_NOT_INITIALIZED;
            case keel::dp::PublishStatus::kPoisoned:
                return KEEL_ERROR_CORRUPT;
        }
        return KEEL_ERROR_INTERNAL;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_publish(keel_publisher* publisher, const void* data, size_t len) {
    const int64_t result = keel_publish_ex(publisher, data, len);
    return result >= 0 ? KEEL_OK : static_cast<int>(result);
}

extern "C" void keel_publisher_destroy(keel_publisher* publisher) {
    if (publisher == nullptr)
        return;
    try {
        PublisherPtr doomed;
        {
            LiveRegistry& registry = Registry();
            std::unique_lock<std::shared_mutex> lock(registry.mutex);
            const auto it = registry.publishers.find(publisher);
            if (it == registry.publishers.end())
                return;  // 已销毁或从未创建：空操作，绝不解引用该指针。
            doomed = std::move(it->second);
            registry.publishers.erase(it);
        }
    } catch (...) {
        // 销毁路径不允许把异常抛过 C 边界；极端情况下宁可泄漏也不 terminate。
    }
}

extern "C" int keel_subscriber_open(const char* name, size_t payload_bytes, size_t depth,
                                    int delivery, keel_subscriber** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    if (!ValidChannelArgs(name, payload_bytes, depth, kDefaultMaxSubscribers, delivery))
        return KEEL_ERROR_INVALID_ARGUMENT;
    return OpenSubscriber(MakeOptions(name, payload_bytes, depth, kDefaultMaxSubscribers, delivery,
                                      kDefaultLeaseTimeoutNs),
                          out);
}

extern "C" int keel_subscriber_open_v2(const keel_channel_options* options, keel_subscriber** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    if (!ChannelOptionsReadable(options))
        return KEEL_ERROR_INVALID_ARGUMENT;
    if (!ValidChannelArgs(options->name, options->payload_bytes, options->depth,
                          options->max_subscribers, options->delivery))
        return KEEL_ERROR_INVALID_ARGUMENT;
    return OpenSubscriber(MakeOptionsV2(options), out);
}

extern "C" int keel_subscriber_wait(keel_subscriber* subscriber, uint64_t timeout_ns) {
    if (subscriber == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    try {
        SubscriberPtr handle = FindSubscriber(subscriber);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        if (timeout_ns == 0) {
            return handle->impl.HasUnread() ? KEEL_OK : KEEL_ERROR_EMPTY;
        }
        return handle->impl.WaitNotify(timeout_ns) ? KEEL_OK : KEEL_ERROR_EMPTY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_subscribe(keel_subscriber* subscriber, void* out, size_t out_len,
                              uint64_t* seq) {
    if (subscriber == nullptr || out == nullptr || out_len == 0 || seq == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;

    try {
        SubscriberPtr handle = FindSubscriber(subscriber);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        if (handle->borrowed)
            return KEEL_ERROR_BUSY;

        size_t got = 0;
        const auto status = handle->impl.Read(out, out_len, seq, &got);
        switch (status) {
            case keel::dp::ReadStatus::kOk:
                NoteDelivered(handle.get(), *seq);
                return static_cast<int>(handle->header ? got : handle->payload_bytes);
            case keel::dp::ReadStatus::kEmpty:
                return KEEL_ERROR_EMPTY;
            case keel::dp::ReadStatus::kTooSmall:
                return KEEL_ERROR_BUFFER_TOO_SMALL;
            case keel::dp::ReadStatus::kTorn:
                ++handle->torn;
                return KEEL_ERROR_TORN;
            case keel::dp::ReadStatus::kCorrupt:
                // 损坏与撕裂必须分开上报：撕裂重试即可，损坏要报警。
                // keel_stats 不加字段（那会改 ABI），只在这里如实返回错误码。
                return KEEL_ERROR_CORRUPT;
            case keel::dp::ReadStatus::kPoisoned:
                return KEEL_ERROR_CORRUPT;
            case keel::dp::ReadStatus::kNotInitialized:
                return KEEL_ERROR_NOT_INITIALIZED;
        }
        return KEEL_ERROR_INTERNAL;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_subscriber_borrow(keel_subscriber* subscriber, const void** data, size_t* len,
                                      uint64_t* seq) {
    if (subscriber == nullptr || data == nullptr || len == nullptr || seq == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *data = nullptr;
    *len = 0;

    try {
        SubscriberPtr handle = FindSubscriber(subscriber);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        if (handle->borrowed)
            return KEEL_ERROR_BUSY;

        const auto status = handle->impl.Borrow(data, len, seq);
        switch (status) {
            case keel::dp::ReadStatus::kOk:
                handle->borrowed = true;
                NoteDelivered(handle.get(), *seq);
                return static_cast<int>(*len);
            case keel::dp::ReadStatus::kEmpty:
                return KEEL_ERROR_EMPTY;
            case keel::dp::ReadStatus::kTooSmall:
                return KEEL_ERROR_BUFFER_TOO_SMALL;
            case keel::dp::ReadStatus::kTorn:
                ++handle->torn;
                return KEEL_ERROR_TORN;
            case keel::dp::ReadStatus::kCorrupt:
                // 损坏与撕裂必须分开上报：撕裂重试即可，损坏要报警。
                // keel_stats 不加字段（那会改 ABI），只在这里如实返回错误码。
                return KEEL_ERROR_CORRUPT;
            case keel::dp::ReadStatus::kPoisoned:
                return KEEL_ERROR_CORRUPT;
            case keel::dp::ReadStatus::kNotInitialized:
                return KEEL_ERROR_NOT_INITIALIZED;
        }
        return KEEL_ERROR_INTERNAL;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_subscriber_release(keel_subscriber* subscriber) {
    if (subscriber == nullptr)
        return;
    try {
        SubscriberPtr handle = FindSubscriber(subscriber);
        if (!handle || !handle->borrowed)
            return;
        handle->impl.Release();
        handle->borrowed = false;
    } catch (...) {
        // 归还路径不向 C 边界抛异常。
    }
}

extern "C" int keel_subscriber_stats(keel_subscriber* subscriber, keel_stats* out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    out->received = 0;
    out->dropped = 0;
    out->torn = 0;
    if (subscriber == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;

    try {
        SubscriberPtr handle = FindSubscriber(subscriber);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        out->received = handle->received;
        out->dropped = handle->dropped;
        out->torn = handle->torn;
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_subscriber_destroy(keel_subscriber* subscriber) {
    if (subscriber == nullptr)
        return;
    try {
        SubscriberPtr doomed;
        {
            LiveRegistry& registry = Registry();
            std::unique_lock<std::shared_mutex> lock(registry.mutex);
            const auto it = registry.subscribers.find(subscriber);
            if (it == registry.subscribers.end())
                return;
            doomed = std::move(it->second);
            registry.subscribers.erase(it);
        }
    } catch (...) {
        // 同 keel_publisher_destroy：销毁路径不抛异常。
    }
}

// ---------------------------------------------------------------------------
// 发布侧零拷贝（Loan）
// ---------------------------------------------------------------------------

extern "C" int keel_publisher_loan(keel_publisher* publisher, size_t size, void** data,
                                   size_t* capacity, keel_loan** out) {
    if (publisher == nullptr || data == nullptr || capacity == nullptr || out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *data = nullptr;
    *capacity = 0;
    *out = nullptr;
    if (size == 0)
        return KEEL_ERROR_INVALID_ARGUMENT;

    try {
        PublisherPtr owner = FindPublisher(publisher);
        if (!owner)
            return KEEL_ERROR_INVALID_HANDLE;

        std::shared_ptr<keel_loan> handle = std::make_shared<keel_loan>();
        const auto status = owner->impl.LoanSlotEx(size, &handle->impl);
        switch (status) {
            case keel::dp::LoanStatus::kOk:
                break;
            case keel::dp::LoanStatus::kBusy:
                return KEEL_ERROR_BUSY;
            case keel::dp::LoanStatus::kPayloadTooLarge:
                return KEEL_ERROR_TOO_LARGE;
            case keel::dp::LoanStatus::kFull:
                return KEEL_ERROR_FULL;
            case keel::dp::LoanStatus::kNotInitialized:
                return KEEL_ERROR_NOT_INITIALIZED;
            case keel::dp::LoanStatus::kStale:
            case keel::dp::LoanStatus::kOwnerGone:
                return KEEL_ERROR_INVALID_HANDLE;
            case keel::dp::LoanStatus::kInvalidArgument:
                return KEEL_ERROR_INVALID_ARGUMENT;
        }

        handle->owner = owner;  // weak_ptr：commit 时用它找回发布端
        {
            LiveRegistry& registry = Registry();
            std::unique_lock<std::shared_mutex> lock(registry.mutex);
            registry.loans.emplace(handle.get(), handle);
        }
        *data = handle->impl.data;
        *capacity = handle->impl.capacity;
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_loan_commit(keel_loan* loan) {
    if (loan == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;

    try {
        // 先摘除句柄再提交：并发的第二次 commit/discard 只能拿到空句柄，不会
        // 碰同一笔 loan 的状态。数据面本来约定单写者，这里只是防御性处理。
        std::shared_ptr<keel_loan> handle = TakeLoan(loan);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;

        PublisherPtr owner = handle->owner.lock();
        if (!owner)
            return KEEL_ERROR_INVALID_HANDLE;  // 发布端已销毁：槽位随段一起消失

        const auto status = owner->impl.CommitWholeSlot(handle->impl);
        switch (status) {
            case keel::dp::LoanStatus::kOk:
                return KEEL_OK;
            case keel::dp::LoanStatus::kStale:
            case keel::dp::LoanStatus::kOwnerGone:
                // 重复提交 / 已被 keel_publish 作废：这笔 loan 已经不代表任何槽位。
                return KEEL_ERROR_INVALID_HANDLE;
            case keel::dp::LoanStatus::kNotInitialized:
                return KEEL_ERROR_NOT_INITIALIZED;
            case keel::dp::LoanStatus::kBusy:
            case keel::dp::LoanStatus::kPayloadTooLarge:
            case keel::dp::LoanStatus::kFull:
            case keel::dp::LoanStatus::kInvalidArgument:
                return KEEL_ERROR_INTERNAL;  // 提交阶段不应产生这些状态
        }
        return KEEL_ERROR_INTERNAL;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_loan_discard(keel_loan* loan) {
    if (loan == nullptr)
        return;
    try {
        std::shared_ptr<keel_loan> handle = TakeLoan(loan);
        if (!handle)
            return;
        PublisherPtr owner = handle->owner.lock();
        if (owner) {
            owner->impl.Discard(handle->impl);  // 槽位作废，不推进序号
        }
        // owner 已销毁时什么都不用做：handle 析构时 Loan 看到 guard.alive == false，
        // 不会去碰已经解除映射的 Ring。
    } catch (...) {
        // 放弃路径不向 C 边界抛异常。
    }
}

extern "C" void keel_loan_destroy(keel_loan* loan) {
    keel_loan_discard(loan);
}

// ---------------------------------------------------------------------------
// CDR 编解码
// ---------------------------------------------------------------------------

extern "C" void keel_cdr_type_init(keel_cdr_type* type) {
    if (type == nullptr)
        return;
    type->struct_size = sizeof(keel_cdr_type);
    type->name = nullptr;
    type->fields = nullptr;
    type->field_count = 0;
    type->size = 0;
    type->align = 1;  // CDR 不按结构体对齐；1 让只关心字段的描述也能通过校验
}

extern "C" int keel_cdr_register_type(const keel_cdr_type* type, char* errbuf, size_t errbuf_len) {
    WriteCdrError(errbuf, errbuf_len, "");
    try {
        std::unique_ptr<CdrRegisteredType> entry = std::make_unique<CdrRegisteredType>();
        std::string error;
        if (!BuildCdrDesc(type, &entry->storage, &error)) {
            WriteCdrError(errbuf, errbuf_len, error);
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        entry->name = entry->storage.desc.name;

        std::lock_guard<std::mutex> lock(CdrTypesMutex());
        const auto existing = CdrTypes().find(entry->name);
        if (existing != CdrTypes().end()) {
            if (keel::idl::SameLayout(existing->second->storage.desc, entry->storage.desc)) {
                return KEEL_OK;  // 同名同布局：幂等
            }
            WriteCdrError(errbuf, errbuf_len, "同名类型已注册且布局不同: " + entry->name);
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        // 先挂进 C 注册表，再注册到 cdr.h 的全局表：TypeDesc 里的字段指针指向
        // entry->storage，所以 entry 必须先有稳定地址。
        const std::string name = entry->name;
        CdrTypes().emplace(name, std::move(entry));
        const auto inserted = CdrTypes().find(name);
        if (!keel::cdr::RegisterType(inserted->second->storage.desc)) {
            CdrTypes().erase(inserted);
            WriteCdrError(errbuf, errbuf_len, "同名类型已被其它注册方占用且布局不同: " + name);
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        WriteCdrError(errbuf, errbuf_len, "内存不足");
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        WriteCdrError(errbuf, errbuf_len, "内部错误");
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_cdr_unregister_type(const char* name) {
    if (name == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    try {
        std::lock_guard<std::mutex> lock(CdrTypesMutex());
        const auto it = CdrTypes().find(name);
        if (it == CdrTypes().end())
            return 0;
        keel::cdr::UnregisterType(it->first.c_str());
        CdrTypes().erase(it);
        return 1;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_cdr_clear_types(void) {
    try {
        std::lock_guard<std::mutex> lock(CdrTypesMutex());
        for (const auto& entry : CdrTypes()) {
            keel::cdr::UnregisterType(entry.first.c_str());
        }
        CdrTypes().clear();
    } catch (...) {
        // 清理路径不向 C 边界抛异常。
    }
}

extern "C" int keel_cdr_codec_create(const keel_cdr_type* type, int endianness, int version,
                                     char* errbuf, size_t errbuf_len, keel_cdr_codec** out) {
    if (out == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *out = nullptr;
    WriteCdrError(errbuf, errbuf_len, "");

    bool valid_encoding = false;
    const keel::cdr::Encoding encoding = MakeCdrEncoding(endianness, version, &valid_encoding);
    if (!valid_encoding) {
        WriteCdrError(errbuf, errbuf_len, "endianness / version 不是合法的 KEEL_CDR_* 枚举值");
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        CdrDescStorage storage;
        std::string error;
        if (!BuildCdrDesc(type, &storage, &error)) {
            WriteCdrError(errbuf, errbuf_len, error);
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        keel::cdr::Codec impl = keel::cdr::Codec::Compile(storage.desc, encoding, &error);
        if (!impl.valid()) {
            WriteCdrError(errbuf, errbuf_len, error.empty() ? "布局编译失败" : error);
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        std::shared_ptr<keel_cdr_codec> handle = std::make_shared<keel_cdr_codec>();
        handle->impl = std::move(impl);
        {
            LiveRegistry& registry = Registry();
            std::unique_lock<std::shared_mutex> lock(registry.mutex);
            registry.codecs.emplace(handle.get(), handle);
        }
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        WriteCdrError(errbuf, errbuf_len, "内存不足");
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        WriteCdrError(errbuf, errbuf_len, "内部错误");
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" size_t keel_cdr_encoded_size(const keel_cdr_codec* codec) {
    if (codec == nullptr)
        return 0;
    try {
        std::shared_ptr<keel_cdr_codec> handle = FindCodec(codec);
        if (!handle)
            return 0;
        return handle->impl.encoded_size();
    } catch (...) {
        return 0;
    }
}

extern "C" int keel_cdr_encode(const keel_cdr_codec* codec, const void* pod, void* buf,
                               size_t capacity, size_t* written) {
    if (codec == nullptr || pod == nullptr || buf == nullptr || written == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    *written = 0;
    try {
        std::shared_ptr<keel_cdr_codec> handle = FindCodec(codec);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        const size_t needed = handle->impl.encoded_size();
        *written = needed;  // 失败时也告诉调用方需要多大
        if (capacity < needed)
            return KEEL_ERROR_BUFFER_TOO_SMALL;
        if (handle->impl.Encode(pod, static_cast<std::byte*>(buf), capacity) != needed)
            return KEEL_ERROR_INTERNAL;  // 入口已检查容量，理论上不可达
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_cdr_decode(const keel_cdr_codec* codec, const void* buf, size_t len,
                               void* pod) {
    if (codec == nullptr || buf == nullptr || pod == nullptr)
        return KEEL_ERROR_INVALID_ARGUMENT;
    try {
        std::shared_ptr<keel_cdr_codec> handle = FindCodec(codec);
        if (!handle)
            return KEEL_ERROR_INVALID_HANDLE;
        if (len < handle->impl.encoded_size())
            return KEEL_ERROR_BUFFER_TOO_SMALL;
        if (!handle->impl.Decode(static_cast<const std::byte*>(buf), len, pod))
            return KEEL_ERROR_INTERNAL;  // 入口已检查长度，理论上不可达
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_cdr_codec_destroy(keel_cdr_codec* codec) {
    if (codec == nullptr)
        return;
    try {
        LiveRegistry& registry = Registry();
        std::unique_lock<std::shared_mutex> lock(registry.mutex);
        registry.codecs.erase(codec);
    } catch (...) {
        // 销毁路径不抛异常。
    }
}
