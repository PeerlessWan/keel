// Keel 稳定 C ABI。
//
// 本文件是跨语言绑定的公开边界：只包含 C 类型和不透明句柄，不出现任何 C++
// 类型，因此可以被 C 编译器直接包含。实现见 src/capi.cc，测试见
// tests/capi_test.cc。
//
// 稳定性约定：
//   - 错误码是稳定的负整数（见 keel_error），不依赖 errno，也不随编译器变化。
//   - 函数签名和枚举数值只增不改；破坏性变更必须提升 KEEL_ABI_VERSION。
//   - 句柄是不透明类型，调用方不得解引用。句柄由对应的 create/open 产生，
//     必须用对应的 destroy 释放；destroy(NULL) 和重复 destroy 同一句柄都是
//     安全的空操作。
//   - 除函数注释明确说明可选的参数外，指针参数都不能为 NULL。
//   - 成功/失败统一用整数返回：成功时为 0 或非负的长度/序号
//     （keel_subscribe/keel_subscriber_borrow 返回 payload_bytes，
//     keel_publish_ex 返回帧序号），负数为 keel_error。
//
// 通道参数：name 必须是 NUL 结尾的 UTF-8 字符串；payload_bytes 是单条消息
// 的定长槽大小；depth 必须是 2 的幂；delivery 只能取 KEEL_DELIVERY_*。旧
// keel_publisher_create / keel_subscriber_open 固定 max_subscribers=4、
// lease_timeout_ns=200ms（与 ChannelOptions 默认值一致）；_v2 版本使用
// keel_channel_options 中的值。底层是定长槽环，keel_subscribe 成功时返回的
// 是槽大小 payload_bytes，不跟踪单条消息的实际写入长度。短写时环把没写到的
// 尾部清成 0，不再留下上一帧的字节；尾部零仍然会被读者当成这一帧的内容。
//
// 本文件除通道数据面外，还提供发布侧零拷贝（keel_publisher_loan）与 CDR
// 编解码（keel_cdr_*，网关接 DDS / ROS 2 用）；两者都不改变既有符号的行为。
//
// 扩展接口以 _v2 / _ex / borrow 等命名追加，旧符号的行为保持不变。

#ifndef KEEL_CAPI_H_
#define KEEL_CAPI_H_

#include <stddef.h>
#include <stdint.h>

// 导出可见性：C ABI 必须在动态符号表里可见。Linux 下默认可见，但一旦构建打开
// -fvisibility=hidden（或链接版本脚本），没有标注的 keel_* 会全部变成本地符号，
// dlopen 的使用方一个也找不到，所以这里显式标 default。GCC/Clang 在
// -std=c11 -pedantic 下接受 __attribute__，C 编译器可以直接包含本头文件。
#if defined(__GNUC__) || defined(__clang__)
#define KEEL_CAPI_API __attribute__((visibility("default")))
#else
#define KEEL_CAPI_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define KEEL_ABI_VERSION 1u

/// 每个通道的槽位数上限。取 2^20，既够大又能保证布局计算不溢出。
#define KEEL_MAX_DEPTH 1048576u

/// 单条消息的字节数上限（1 GiB），保证 keel_subscribe 的返回值能放进 int。
#define KEEL_MAX_PAYLOAD_BYTES 1073741824u

/// 通道名的字节数上限（不含结尾 NUL）。
#define KEEL_MAX_NAME_BYTES 1024u

/// max_subscribers 的上限，防止布局计算/共享内存申请出现异常大值。
#define KEEL_MAX_SUBSCRIBERS 4096u

/// 稳定错误码。数值是 ABI 的一部分，只允许追加，不允许修改或复用。
typedef enum keel_error {
    KEEL_OK = 0,
    KEEL_ERROR_INVALID_ARGUMENT = -1,
    KEEL_ERROR_EMPTY = -2,
    KEEL_ERROR_INVALID_HANDLE = -3,
    KEEL_ERROR_OPEN_FAILED = -4,
    KEEL_ERROR_TOO_LARGE = -5,
    KEEL_ERROR_BUFFER_TOO_SMALL = -6,
    KEEL_ERROR_FULL = -7,
    KEEL_ERROR_TORN = -8,
    KEEL_ERROR_NOT_INITIALIZED = -9,
    KEEL_ERROR_NO_MEMORY = -10,
    KEEL_ERROR_INTERNAL = -11,
    KEEL_ERROR_BUSY = -12,
    /// 槽位完整性校验失败：帧写完了，但内容被改过（与 KEEL_ERROR_TORN 不同——
    /// 撕裂是"还没写完"，重试即可；损坏是"写完了但数据错了"，必须报警）。
    /// 只在通道开启完整性校验、且环层检测到 CRC 不符时返回。
    KEEL_ERROR_CORRUPT = -13
} keel_error;

/// 投递语义。0 = 只保留最新，1 = 不覆盖未消费数据。
typedef enum keel_delivery {
    KEEL_DELIVERY_LATEST = 0,
    KEEL_DELIVERY_QUEUE = 1,
    KEEL_DELIVERY_DROP_OLDEST = 2
} keel_delivery;

/// 创建/打开通道的可扩展参数。
///
/// 必须先用 keel_channel_options_init 初始化。`struct_size` 是 ABI 兼容锚点：
///   - 小于旧字段末尾（lease_timeout_ns 之后）时返回 KEEL_ERROR_INVALID_ARGUMENT；
///   - 大于等于旧字段末尾时接受。缺某个追加字段时按 0 / NULL。
///
/// `name` 指向的字符串只需在调用期间有效；create/open 会拷贝它。
/// 密钥指针不拥有，调用期间必须保持有效；auth/encrypt 打开但缺钥时创建失败。
typedef struct keel_channel_options {
    size_t struct_size;
    const char* name;
    size_t payload_bytes;
    size_t depth;
    size_t max_subscribers;
    int delivery;  // KEEL_DELIVERY_LATEST / KEEL_DELIVERY_QUEUE
    uint64_t lease_timeout_ns;
    int header;     // 0 = 定长槽，1 = 24 B 消息头。旧调用方 struct_size 不含本字段时按 0
    int notify;     // 0/1
    int auth;       // 0 = none, 1 = mac32, 2 = mac64
    int integrity;  // 0 = off, 1 = on
    int encrypt;    // 0/1
    const void* auth_key;
    size_t auth_key_size;
    const void* encrypt_key;
    size_t encrypt_key_size;
} keel_channel_options;

/// 订阅侧累计统计。
///
/// received: 成功交付的帧数（keel_subscribe 或 keel_subscriber_borrow 成功）。
/// dropped: 仅 latest 通道有意义，统计自订阅打开以来按 seq 间隔计算出的
///          被覆盖跳过的帧数；queue 通道恒为 0。torn 事件单独计入 torn。
/// torn:    读取或借用返回 KEEL_ERROR_TORN 的次数。
typedef struct keel_stats {
    uint64_t received;
    uint64_t dropped;
    uint64_t torn;
} keel_stats;

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_publisher keel_publisher;
typedef struct keel_subscriber keel_subscriber;

/// 返回本实现编译时的 ABI 版本，调用方应与 KEEL_ABI_VERSION 比较。
KEEL_CAPI_API uint32_t keel_abi_version(void);

/// 返回错误码的稳定英文文案；未知错误码返回 "unknown error"。
KEEL_CAPI_API const char* keel_strerror(int code);

/// 用默认值填充 options：payload=64, depth=8, max_subscribers=4,
/// delivery=LATEST, lease_timeout_ns=200ms。options 为 NULL 时安全返回。
KEEL_CAPI_API void keel_channel_options_init(keel_channel_options* options);

/// 创建发布端。成功时 *out 为非 NULL 句柄；失败时 *out 被置为 NULL。
/// 参数非法返回 KEEL_ERROR_INVALID_ARGUMENT；同名发布端已存在、共享内存
/// 创建失败等返回 KEEL_ERROR_OPEN_FAILED。
KEEL_CAPI_API int keel_publisher_create(const char* name, size_t payload_bytes, size_t depth,
                                        int delivery, keel_publisher** out);

/// 使用可扩展参数创建发布端。参数校验规则同 keel_publisher_create；
/// max_subscribers / lease_timeout_ns 使用 options 中的值。
KEEL_CAPI_API int keel_publisher_create_v2(const keel_channel_options* options,
                                           keel_publisher** out);

/// 发布一条消息。data 必须非 NULL，len 必须在 [1, payload_bytes] 内。
/// latest 通道允许覆盖最旧数据；queue 通道满时返回 KEEL_ERROR_FULL。
KEEL_CAPI_API int keel_publish(keel_publisher* publisher, const void* data, size_t len);

/// 与 keel_publish 相同，但成功时返回该帧的序号（从 0 开始）；失败返回负数
/// 错误码。队列满返回 KEEL_ERROR_FULL，载荷超限返回 KEEL_ERROR_TOO_LARGE。
KEEL_CAPI_API int64_t keel_publish_ex(keel_publisher* publisher, const void* data, size_t len);

/// 销毁发布端。NULL 与重复调用都是安全的空操作。
KEEL_CAPI_API void keel_publisher_destroy(keel_publisher* publisher);

/// 打开订阅端。通道必须已由 keel_publisher_create 创建，且布局参数一致。
/// 成功时 *out 为非 NULL 句柄；失败时 *out 被置为 NULL。
KEEL_CAPI_API int keel_subscriber_open(const char* name, size_t payload_bytes, size_t depth,
                                       int delivery, keel_subscriber** out);

/// 使用可扩展参数打开订阅端。参数校验规则同 keel_subscriber_open；
/// max_subscribers / lease_timeout_ns 使用 options 中的值。
KEEL_CAPI_API int keel_subscriber_open_v2(const keel_channel_options* options,
                                          keel_subscriber** out);

/// 等待订阅端出现未读帧。timeout_ns 为 0 时只探测一次。
/// 有数据或被唤醒返回 KEEL_OK；超时仍无数据返回 KEEL_ERROR_EMPTY。
KEEL_CAPI_API int keel_subscriber_wait(keel_subscriber* subscriber, uint64_t timeout_ns);

/// 读取一条消息。out、seq 不能为 NULL，out_len 必须 >= payload_bytes。
/// 成功返回 payload_bytes（定长槽大小），并写入该帧序号；KEEL_ERROR_EMPTY
/// 表示暂无数据（seq 保持不变）；其它负数为错误码，常见的是
/// KEEL_ERROR_BUFFER_TOO_SMALL、KEEL_ERROR_TORN、KEEL_ERROR_INVALID_HANDLE。
KEEL_CAPI_API int keel_subscribe(keel_subscriber* subscriber, void* out, size_t out_len,
                                 uint64_t* seq);

/// 零拷贝借用下一帧。借出期间钉住槽位，写者不能覆盖这一槽；latest 回绕碰到
/// 钉槽时返回 KEEL_ERROR_FULL。成功返回 payload_bytes，*data 指向共享内存，
/// 仅在 release/destroy 之前有效。
///
/// 同一订阅者一次只能有一笔未归还的借用：重复 borrow 或借出期间 subscribe
/// 返回 KEEL_ERROR_BUSY；失败时 *data = NULL、*len = 0，seq 不变。
KEEL_CAPI_API int keel_subscriber_borrow(keel_subscriber* subscriber, const void** data,
                                         size_t* len, uint64_t* seq);

/// 归还借用并推进读者游标。NULL、重复调用、没有未归还借用时都是空操作。
KEEL_CAPI_API void keel_subscriber_release(keel_subscriber* subscriber);

/// 读取累计统计。out 会先清零再填充；NULL out 返回 KEEL_ERROR_INVALID_ARGUMENT，
/// 无效/已销毁句柄返回 KEEL_ERROR_INVALID_HANDLE。
KEEL_CAPI_API int keel_subscriber_stats(keel_subscriber* subscriber, keel_stats* out);

/// 销毁订阅端。NULL 与重复调用都是安全的空操作。
KEEL_CAPI_API void keel_subscriber_destroy(keel_subscriber* subscriber);

// ---------------------------------------------------------------------------
// 发布侧零拷贝（Loan）
//
// 对应 C++ 的 keel::Publisher::LoanSlot / Commit / Discard（include/keel/channel.h）。
// keel_publish 要先把载荷 memcpy 进槽位；大帧（图像、点云）因此多一次全量拷贝。
// Loan 把槽位直接借给调用方写：写进去的字节就是读者看到的字节，数据面只多
// 一次函数调用。
//
// 生命周期：
//     keel_publisher_loan → 写 data[0..capacity) → keel_loan_commit
//                                             └→ keel_loan_discard / keel_loan_destroy
//
//   - 同一发布端同时只允许一笔未提交的 loan：第二笔返回 KEEL_ERROR_BUSY。
//   - 成功返回后 *data 指向共享内存，只在 commit/discard/destroy 之前有效；
//     *capacity 等于通道的 payload_bytes（keel_subscribe 读到的也是这个长度）。
//     提交的是**整个槽位**，与 keel_publish 的定长槽语义一致；size 只约束调用方
//     打算写多少，不改变帧长度。
//   - commit 成功即发布：读者读到整槽内容，帧序号 +1。commit 失败（重复提交、
//     已被 keel_publish 作废、发布端已销毁）返回负的 keel_error，这笔 loan 都
//     自此失效。
//   - discard 放弃这一帧：不推进序号，读者读不到它（槽位标记停在"写入中"，
//     下一笔写会重新声明该槽位）。
//   - C 句柄是**单次使用**的：commit / discard / destroy 都会回收句柄，之后再用
//     返回 KEEL_ERROR_INVALID_HANDLE；discard / destroy 返回 void，重复调用是
//     安全的空操作。同一笔 loan 不得被多个线程同时操作（数据面本来就是单写者）。
//   - 发布端先销毁时，未提交的 loan 句柄仍可安全 discard / destroy（不会访问已
//     释放的共享内存），但 commit 返回 KEEL_ERROR_INVALID_HANDLE。
// ---------------------------------------------------------------------------

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_loan keel_loan;

/// 预留一个槽位直接写入（零拷贝）。size 是本次打算写的字节数，必须在
/// [1, payload_bytes] 内；成功时 *data 非 NULL、*capacity == payload_bytes、
/// *out 非 NULL。
///
/// 失败时 *data = NULL、*capacity = 0、*out = NULL，返回：
///   KEEL_ERROR_INVALID_ARGUMENT — 任一指针为 NULL，或 size == 0；
///   KEEL_ERROR_INVALID_HANDLE   — publisher 已销毁；
///   KEEL_ERROR_TOO_LARGE        — size > payload_bytes；
///   KEEL_ERROR_FULL             — queue 通道环满（读者还没让出槽位）；
///   KEEL_ERROR_BUSY             — 已有一笔未提交的 loan；
///   KEEL_ERROR_NOT_INITIALIZED  — 底层环未初始化。
KEEL_CAPI_API int keel_publisher_loan(keel_publisher* publisher, size_t size, void** data,
                                      size_t* capacity, keel_loan** out);

/// 提交这笔 loan：发布整槽内容并推进序号。成功返回 KEEL_OK。
/// 失败返回负的错误码（重复提交 / 已被 keel_publish 作废 / 发布端已销毁），
/// 这笔 loan 都自此失效。无论成功还是失败，句柄都会被回收。
KEEL_CAPI_API int keel_loan_commit(keel_loan* loan);

/// 放弃这笔 loan：不发布、不推进序号，读者读不到这一帧。
/// NULL、重复调用、已提交或已销毁的句柄都是安全的空操作。
KEEL_CAPI_API void keel_loan_discard(keel_loan* loan);

/// 放弃并回收句柄（等价于 discard，语义上对应 C++ Loan 的析构）。
/// 给"拿了 loan 但决定不用"的清理路径用。NULL、重复调用、已提交的句柄都是
/// 安全的空操作；正常路径用 commit / discard 即可。
KEEL_CAPI_API void keel_loan_destroy(keel_loan* loan);

// ---------------------------------------------------------------------------
// CDR 编解码
//
// 对应 C++ 的 keel::cdr（include/keel/cdr.h）：把 keel 的零拷贝 POD（主机内存
// 布局）与 DDS 的 CDR 线格式互转，供网关接 DDS / ROS 2。C 侧不暴露 keel::idl
// 的 C++ 结构体，而是用下面的 keel_cdr_type / keel_cdr_field 描述同一份布局。
//
// 用法（低频路径）：
//     static const keel_cdr_field kTickFields[] = {
//         {"seq", "uint64", offsetof(Tick, seq), sizeof(((Tick*)0)->seq)},
//         ...
//     };
//     keel_cdr_type type;
//     keel_cdr_type_init(&type);
//     type.name = "Tick";
//     type.fields = kTickFields;
//     type.field_count = sizeof(kTickFields) / sizeof(kTickFields[0]);
//     type.size = sizeof(Tick);
//     type.align = _Alignof(Tick);
//
//     char err[256];
//     keel_cdr_codec* codec = NULL;
//     if (keel_cdr_codec_create(&type, KEEL_CDR_LITTLE, KEEL_CDR_XCDR1, err, sizeof(err),
//                               &codec) != KEEL_OK) { ... }
//     size_t n = keel_cdr_encoded_size(codec);      // 预分配
//     keel_cdr_encode(codec, &tick, wire, cap, &n);
//     keel_cdr_decode(codec, wire, n, &out);
//
// 适用范围与 C++ 侧完全一致：**定长、无指针、可零拷贝**的类型。字符串、变长
// sequence、optional、union、enum 不支持。嵌套结构体必须先用
// keel_cdr_register_type 注册（外层字段的 type_name 填嵌套类型的 name），否则
// 编译 codec 时返回 KEEL_ERROR_INVALID_ARGUMENT。codec 编译后只读，可被多线程
// 并发 Encode / Decode；注册表只在编译期查询，热路径不查表。
//
// 字段约定（与 idl.h 相同）：
//   - offset 是字段在 POD 里的字节偏移（C 侧用 offsetof 生成），size 是字段占用
//     的字节数；定长数组按"元素类型 + 总字节数"描述（type_name 是元素类型）。
//   - 字段必须**恰好覆盖** [0, size)：中间填充允许，尾部填充必须显式声明成字段
//     （例如 uint8_t reserved[3]）。名字形如 tail_padding 且确实位于末尾的 uint8
//     字段会被当作 ABI 尾部填充跳过（gen_idl 的约定）。
//   - name / type_name 是 UTF-8，长度 <= KEEL_MAX_NAME_BYTES，只在调用期间
//     读取，实现会复制它们。
// ---------------------------------------------------------------------------

/// 线格式端序。数值是 ABI 的一部分：0 = CDR_LE（DDS 的 0x0001），
/// 1 = CDR_BE（0x0000）。与 C++ 的 keel::cdr::Endianness 一致。
typedef enum keel_cdr_endianness { KEEL_CDR_LITTLE = 0, KEEL_CDR_BIG = 1 } keel_cdr_endianness;

/// 线格式版本：0 = XCDR1（对齐上限 8，ROS 2 / Fast DDS 默认），
/// 1 = XCDR2/PLAIN_CDR2（对齐上限 4）。与 C++ 的 keel::cdr::Version 一致。
typedef enum keel_cdr_version { KEEL_CDR_XCDR1 = 0, KEEL_CDR_XCDR2 = 1 } keel_cdr_version;

/// 一个字段的线格式描述。与 keel::idl::FieldDesc 一一对应，只把 POD 偏移/尺寸
/// 放宽到 uint64_t 以便 C 侧直接传 offsetof/sizeof 的结果（实现会做上界检查）。
typedef struct keel_cdr_field {
    const char* name;       // 字段名（诊断用，必须非空）
    const char* type_name;  // 元素类型名：内建类型或已注册的嵌套类型名
    uint64_t offset;        // 在 POD 里的字节偏移
    uint64_t size;          // 字段占用的字节数（数组是元素宽度 * 元素个数）
} keel_cdr_field;

/// 一个类型的布局描述。必须先用 keel_cdr_type_init 初始化。
///
/// `struct_size` 是 ABI 兼容锚点：小于 sizeof(keel_cdr_type) 返回
/// KEEL_ERROR_INVALID_ARGUMENT，且实现只读取 struct_size 本身；大于等于时
/// 只读取已知字段（允许未来头文件追加字段）。
typedef struct keel_cdr_type {
    size_t struct_size;  // [in] 调用方填入 sizeof(keel_cdr_type)
    const char* name;    // 类型名（非空；嵌套引用靠它匹配）
    const keel_cdr_field* fields;
    size_t field_count;  // 必须 >= 1
    uint64_t size;       // 类型总字节数（sizeof(POD)），必须能被字段覆盖
    uint64_t align;      // 对齐（_Alignof(POD)）；只用于描述校验，CDR 不使用
} keel_cdr_type;

/// 不透明句柄。不要解引用，也不要跨进程传递。编译后只读，可并发使用。
typedef struct keel_cdr_codec keel_cdr_codec;

/// 用默认值填充 type：struct_size = sizeof(keel_cdr_type)，其余字段清零，
/// align = 1。type 为 NULL 时安全返回。
KEEL_CAPI_API void keel_cdr_type_init(keel_cdr_type* type);

/// 注册一个嵌套类型（供其它 type 的字段引用）。type 只在调用期间有效，实现
/// 会复制字段表与字符串，并持有它们直到 unregister / clear。
///
/// 返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（描述非法，或同名类型已注册且
/// 布局不同）；KEEL_ERROR_NO_MEMORY / KEEL_ERROR_INTERNAL。
/// errbuf 的约定与 keel_config_parse 相同：失败时写入原因（UTF-8、NUL 结尾、
/// 不越界、截断到完整码点），成功时写空串；errbuf 为 NULL 或长度为 0 时只返回
/// 错误码。同名同布局重复注册是幂等的。
KEEL_CAPI_API int keel_cdr_register_type(const keel_cdr_type* type, char* errbuf,
                                         size_t errbuf_len);

/// 注销一个已注册的嵌套类型。返回 1 = 确实删掉了一条，0 = 没有这个类型，
/// 负数为错误码。已编译的 codec 不受影响（布局在编译时已经展开）。
/// 注册/注销是控制面操作：不要与"正在编译引用该类型的 codec"并发（编译期间
/// 会读取字段表，注销会释放它）；编译完成的 codec 与注册表无关。
KEEL_CAPI_API int keel_cdr_unregister_type(const char* name);

/// 清空 C 侧注册表。主要给测试 / 网关重启用；不要在并发编译 codec 时调用。
KEEL_CAPI_API void keel_cdr_clear_types(void);

/// 编译一份布局描述。成功时 *out 为非 NULL 句柄；失败时 *out = NULL 并返回
/// KEEL_ERROR_INVALID_ARGUMENT（type / out 为 NULL、struct_size 过小、描述非法、
/// 嵌套类型未注册、endianness / version 越界）、KEEL_ERROR_NO_MEMORY 或
/// KEEL_ERROR_INTERNAL。errbuf 约定同 keel_cdr_register_type。
///
/// endianness / version 分别取 KEEL_CDR_* 枚举值。编译后句柄只读，编码/解码
/// 可被多线程并发调用；注册表之后再变不影响已编译的 codec。
KEEL_CAPI_API int keel_cdr_codec_create(const keel_cdr_type* type, int endianness, int version,
                                        char* errbuf, size_t errbuf_len, keel_cdr_codec** out);

/// 编码后的字节数（用 keel_cdr_encode 之前预分配缓冲区）。句柄无效 / 已销毁
/// 返回 0（合法布局的编码长度一定 > 0，所以 0 不会有歧义）。
KEEL_CAPI_API size_t keel_cdr_encoded_size(const keel_cdr_codec* codec);

/// 把 POD 编码成 CDR 写进 buf。成功返回 KEEL_OK 并令 *written = 编码长度。
///   - KEEL_ERROR_INVALID_ARGUMENT：codec/pod/buf/written 为 NULL；
///   - KEEL_ERROR_BUFFER_TOO_SMALL：capacity 不够（*written 仍写入所需长度）；
///   - KEEL_ERROR_INVALID_HANDLE：codec 已销毁。
/// 失败时不写 buf。
KEEL_CAPI_API int keel_cdr_encode(const keel_cdr_codec* codec, const void* pod, void* buf,
                                  size_t capacity, size_t* written);

/// 把 CDR 解码回 POD。len 必须 >= 编码长度（多出的尾部字节被忽略）。
/// 返回 KEEL_OK / KEEL_ERROR_INVALID_ARGUMENT（指针为 NULL）/
/// KEEL_ERROR_BUFFER_TOO_SMALL（len 不足）/ KEEL_ERROR_INVALID_HANDLE。
/// 失败时不写 POD（长度在入口检查，之后不会再有失败分支）。
/// 只写描述表覆盖的字段；POD 的 C padding 保持调用方原值。
KEEL_CAPI_API int keel_cdr_decode(const keel_cdr_codec* codec, const void* buf, size_t len,
                                  void* pod);

/// 销毁 codec。NULL 与重复调用都是安全的空操作。
KEEL_CAPI_API void keel_cdr_codec_destroy(keel_cdr_codec* codec);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* KEEL_CAPI_H_ */
