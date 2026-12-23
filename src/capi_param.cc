// Keel 稳定 C ABI 的参数系统与配置解析实现。
//
// 边界规则（与 src/capi.cc、src/capi_runtime.cc 一致）：
//   - 所有导出函数都在 extern "C" 中，且绝不向调用方抛异常：内部异常在边界处
//     映射为稳定错误码（内存不足单独区分，其余归 KEEL_ERROR_INTERNAL）。
//   - 参数集句柄登记在以地址为键的注册表里（shared_mutex + shared_ptr）：
//     destroy = "从注册表摘除 + 延迟释放"，因此 destroy(NULL)、重复 destroy、
//     从未创建过的指针都是安全的空操作，且不会解引用该指针。
//   - 事务句柄没有句柄地址可用（ABI 规定是 uint64_t），改为登记在进程级的
//     id → TxnEntry 表里。id 单调递增、永不复用，0 保留给"无效事务"。
//
// 事务的生命周期（本文件最需要说清的部分）：
//   - begin：分配 id，把 keel::ParamSet::Transaction 放进一条 TxnEntry；条目同时
//     持有参数集的 shared_ptr（keep_alive），所以即使另一线程正在 destroy 句柄，
//     事务也不会踩到已释放的 ParamSet——最坏情况是事务操作返回
//     KEEL_ERROR_INVALID_HANDLE，而不是崩溃。
//   - commit 成功 / abort：条目从表里摘除 → Transaction 析构 → id 立即失效。
//     commit **失败**时条目保留（与 param.h 语义一致：事务可修正非法值后重试），
//     因此失败路径同样不泄漏。
//   - destroy 参数集：把归属该句柄的所有条目一次性摘下并标记 closed，等价于自动
//     abort，所以"忘了 abort 就 destroy"不会泄漏。
//
// 锁序（避免死锁的唯一规则）：事务表锁可以嵌套 entry 锁，entry 锁内绝不再申请
// 事务表锁。所以 commit 先放掉 entry 锁、再去表里删除条目；destroy 则持表锁把
// 条目标记 closed 并摘下。参数集注册表的锁与事务表锁从不嵌套。
//
// 为什么 begin 在登记之后还要复验句柄仍然存活：
//   与 destroy 并发时，begin 可能已经拿到 shared_ptr、却在 destroy 摘除句柄之后
//   才把事务登记进表，那样事务表里会留下一条 destroy 再也清理不到的孤儿事务
//   （它 keep_alive 住整个参数集，就是真实泄漏）。复验失败就撤销刚登记的条目并
//   返回 KEEL_ERROR_INVALID_HANDLE。
//
// 配置解析只做边界工作：真正的语法/语义校验全部复用 keel::config::Parse
// （header-only，见 include/keel/config.h），C 层只负责错误文案格式与定长缓冲区
// 的安全截断，不重复实现一套会漂移的规则。

#include "keel/capi_param.h"

#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "keel/config.h"
#include "keel/param.h"

// ---------------------------------------------------------------------------
// 句柄定义
// ---------------------------------------------------------------------------

struct keel_paramset {
    explicit keel_paramset(std::string param_name) : params(std::move(param_name)) {}

    keel::ParamSet params;

    /// Declare 的"键集封存"判定。param.h 要求声明早于任何事务（运行期增删键会让
    /// 读侧的无锁下标失效），第一次 begin 之后 sealed 为 true，后续 declare 返回
    /// KEEL_ERROR_BUSY，把违反约定变成确定性错误而不是数据竞争。
    std::mutex declare_mutex;
    bool sealed = false;
};

namespace {

// ---------------------------------------------------------------------------
// 注册表与辅助函数
// ---------------------------------------------------------------------------

using ParamSetPtr = std::shared_ptr<keel_paramset>;

struct ParamSetRegistry {
    std::shared_mutex mutex;
    std::unordered_map<keel_paramset*, ParamSetPtr> sets;
};

ParamSetRegistry& Params() {
    static ParamSetRegistry registry;
    return registry;
}

/// 查句柄对应的参数集；已销毁或从未创建过返回 nullptr（不解引用该指针）。
ParamSetPtr FindParamSet(keel_paramset* handle) {
    ParamSetRegistry& registry = Params();
    std::shared_lock<std::shared_mutex> lock(registry.mutex);
    const auto it = registry.sets.find(handle);
    if (it == registry.sets.end()) {
        return nullptr;
    }
    return it->second;
}

/// 一笔在途事务。
///
/// 成员顺序是有意的：keep_alive 最后析构，于是 Transaction 先于 ParamSet 释放。
/// （~Transaction 其实不碰 ParamSet，但让所有权顺序自己对得起眼睛，比"恰好没踩
/// 到"更容易长期维护。）
struct TxnEntry {
    std::shared_ptr<keel_paramset> keep_alive;
    keel_paramset* owner = nullptr;
    keel::ParamSet::Transaction txn;
    /// 最近一次 commit 失败的原因，给 keel_paramset_txn_error 用。
    std::string error;
    bool closed = false;
    /// 串行化同一事务上的 set / commit / abort / destroy。
    std::mutex mutex;

    TxnEntry(std::shared_ptr<keel_paramset> handle, keel_paramset* owner_handle)
        : keep_alive(std::move(handle)), owner(owner_handle), txn(keep_alive->params.Begin()) {}
};

struct TxnRegistry {
    std::mutex mutex;  // 同时保护 txns 与 next_id
    std::unordered_map<uint64_t, std::shared_ptr<TxnEntry>> txns;
    uint64_t next_id = 0;
};

TxnRegistry& Txns() {
    static TxnRegistry registry;
    return registry;
}

std::shared_ptr<TxnEntry> FindTxn(uint64_t txn_id) {
    TxnRegistry& registry = Txns();
    std::lock_guard<std::mutex> lock(registry.mutex);
    const auto it = registry.txns.find(txn_id);
    if (it == registry.txns.end()) {
        return nullptr;
    }
    return it->second;
}

uint64_t RegisterTxn(const std::shared_ptr<TxnEntry>& entry) {
    TxnRegistry& registry = Txns();
    std::lock_guard<std::mutex> lock(registry.mutex);
    ++registry.next_id;
    if (registry.next_id == 0) {
        ++registry.next_id;  // 0 保留给"无效事务"；2^64 次 begin 之后才有意义
    }
    registry.txns.emplace(registry.next_id, entry);
    return registry.next_id;
}

void EraseTxn(uint64_t txn_id) {
    TxnRegistry& registry = Txns();
    std::lock_guard<std::mutex> lock(registry.mutex);
    registry.txns.erase(txn_id);
}

/// destroy 专用：把归属 handle 的全部事务摘下并标记失效。
///
/// 返回值是摘下来的条目（持有 ParamSet 的 shared_ptr），临时对象出语句即析构，
/// 所以调用方可以直接丢弃。锁序见文件头：表锁 → entry 锁，而 commit 在持 entry
/// 锁时不再申请表锁，因此不会形成环。
std::vector<std::shared_ptr<TxnEntry>> TakeTxnsOf(keel_paramset* handle) {
    std::vector<std::shared_ptr<TxnEntry>> taken;
    TxnRegistry& registry = Txns();
    std::lock_guard<std::mutex> lock(registry.mutex);
    for (auto it = registry.txns.begin(); it != registry.txns.end();) {
        if (it->second->owner != handle) {
            ++it;
            continue;
        }
        std::lock_guard<std::mutex> entry_lock(it->second->mutex);
        it->second->closed = true;
        taken.push_back(std::move(it->second));
        it = registry.txns.erase(it);
    }
    return taken;
}

// ---------------------------------------------------------------------------
// 错误文案与定长缓冲区
// ---------------------------------------------------------------------------

/// 把 text[0, length) 尽力写进 errbuf：最多 errbuf_len - 1 字节 + NUL，绝不越界。
///
/// 截断点退到 UTF-8 码点边界上：errbuf 里放半个中文字符比截断本身更难用（很多
/// 日志/JSON 出口会直接判定为非法 UTF-8）。errbuf 为 NULL 或长度为 0 时什么都不写。
void CopyToBuffer(const char* text, size_t length, char* errbuf, size_t errbuf_len) {
    if (errbuf == nullptr || errbuf_len == 0) {
        return;
    }
    const size_t capacity = errbuf_len - 1;
    size_t size = length < capacity ? length : capacity;
    while (size > 0 && size < length && (static_cast<unsigned char>(text[size]) & 0xC0) == 0x80) {
        --size;
    }
    if (size > 0) {
        std::memcpy(errbuf, text, size);
    }
    errbuf[size] = '\0';
}

void CopyToBuffer(const std::string& text, char* errbuf, size_t errbuf_len) {
    CopyToBuffer(text.data(), text.size(), errbuf, errbuf_len);
}

/// 字面量重载：异常处理路径上不能分配内存，所以单独留一条不含 std::string 的路。
void CopyToBuffer(const char* text, char* errbuf, size_t errbuf_len) {
    CopyToBuffer(text, std::strlen(text), errbuf, errbuf_len);
}

void ClearBuffer(char* errbuf, size_t errbuf_len) {
    if (errbuf != nullptr && errbuf_len > 0) {
        errbuf[0] = '\0';
    }
}

/// 把首条错误格式化成 "第 N 行第 M 列: 说明"，多条时追加总数。
///
/// 行列均从 1 起算（与 config.h 的 ParseError 一致）；只写第一条是有意的：errbuf
/// 是定长缓冲区，把 100 条错误拼进去只会让第一条也读不全。
std::string FormatFirstError(const keel::config::ParseResult& result) {
    if (result.errors.empty()) {
        return "配置解析失败（解析器没有给出具体原因）";
    }
    const keel::config::ParseError& first = result.errors.front();
    std::string message = "第 " + std::to_string(first.line) + " 行第 " +
                          std::to_string(first.column) + " 列: " + first.message;
    if (result.errors.size() > 1) {
        message += "（共 " + std::to_string(result.errors.size()) + " 条错误，此处只显示第 1 条）";
    }
    return message;
}

}  // namespace

// ---------------------------------------------------------------------------
// 参数集
// ---------------------------------------------------------------------------

extern "C" int keel_paramset_create(const char* name, keel_paramset** out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    if (name == nullptr || name[0] == '\0') {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    if (std::strlen(name) > KEEL_MAX_NAME_BYTES) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    try {
        const ParamSetPtr handle = std::make_shared<keel_paramset>(std::string(name));
        {
            ParamSetRegistry& registry = Params();
            std::unique_lock<std::shared_mutex> lock(registry.mutex);
            registry.sets.emplace(handle.get(), handle);
        }
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_declare(keel_paramset* set, const char* key, double default_value) {
    if (set == nullptr || key == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    // param.h 对空 key 与非有限默认值是静默忽略的；C 边界不能沉默，因为调用方
    // 无法从后续行为看出这次声明没有生效。
    if (key[0] == '\0' || !std::isfinite(default_value)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    try {
        const ParamSetPtr handle = FindParamSet(set);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(handle->declare_mutex);
        if (handle->sealed) {
            return KEEL_ERROR_BUSY;
        }
        handle->params.Declare(key, default_value);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_get(keel_paramset* set, const char* key, double fallback,
                                 double* out) {
    if (out != nullptr) {
        *out = fallback;  // 任何失败路径上 *out 都是一个可用值
    }
    if (set == nullptr || key == nullptr || out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    try {
        const ParamSetPtr handle = FindParamSet(set);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (!handle->params.Contains(key)) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        *out = handle->params.Get(key, fallback);
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_contains(keel_paramset* set, const char* key) {
    if (set == nullptr || key == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    try {
        const ParamSetPtr handle = FindParamSet(set);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        return handle->params.Contains(key) ? 1 : 0;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" uint64_t keel_paramset_version(keel_paramset* set) {
    if (set == nullptr) {
        return 0;
    }
    try {
        const ParamSetPtr handle = FindParamSet(set);
        if (!handle) {
            return 0;
        }
        return handle->params.version();
    } catch (...) {
        return 0;
    }
}

extern "C" void keel_paramset_destroy(keel_paramset* set) {
    if (set == nullptr) {
        return;
    }
    try {
        ParamSetPtr doomed;
        {
            ParamSetRegistry& registry = Params();
            std::unique_lock<std::shared_mutex> lock(registry.mutex);
            const auto it = registry.sets.find(set);
            if (it == registry.sets.end()) {
                return;  // 已销毁或从未创建：空操作，绝不解引用该指针。
            }
            doomed = std::move(it->second);
            registry.sets.erase(it);
        }
        // 该参数集名下未提交的事务全部自动 abort："忘写 abort 就 destroy"不泄漏。
        // 摘下来的条目是临时对象，本条语句结束即析构（Transaction 释放、id 失效）；
        // doomed 保证 ParamSet 活到那之后。
        TakeTxnsOf(set);
    } catch (...) {
        // 销毁路径不允许把异常抛过 C 边界；极端情况下宁可泄漏也不 terminate。
    }
}

// ---------------------------------------------------------------------------
// 事务
// ---------------------------------------------------------------------------

extern "C" int keel_paramset_begin(keel_paramset* set, uint64_t* txn_id) {
    if (set == nullptr || txn_id == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *txn_id = 0;
    try {
        const ParamSetPtr handle = FindParamSet(set);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        {
            // 先封存键集：之后任何 declare 都会被拒绝，因此事务进行期间不会再有人
            // 改动 slab 的列数（那才是 param.h 禁止运行期增删键的真正原因）。
            // 即使本次 begin 随后因内存不足失败，保持封存也是更安全的一侧。
            std::lock_guard<std::mutex> lock(handle->declare_mutex);
            handle->sealed = true;
        }
        const uint64_t id = RegisterTxn(std::make_shared<TxnEntry>(handle, set));
        // 复验：与 destroy 撞车时句柄可能已被摘除，撤销这条孤儿事务（见文件头）。
        if (FindParamSet(set) != handle) {
            EraseTxn(id);
            return KEEL_ERROR_INVALID_HANDLE;
        }
        *txn_id = id;
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_txn_set(uint64_t txn_id, const char* key, double value) {
    if (key == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    try {
        const std::shared_ptr<TxnEntry> entry = FindTxn(txn_id);
        if (!entry) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(entry->mutex);
        if (entry->closed) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        // 只记录不校验：未声明的 key、NaN/Inf 都留到 commit 整体判定，这样后一次
        // set 可以覆盖掉先前写错的非法值（与 param.h 的 Transaction 一致）。
        entry->txn.Set(key, value);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_txn_commit(uint64_t txn_id) {
    try {
        const std::shared_ptr<TxnEntry> entry = FindTxn(txn_id);
        if (!entry) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        bool committed = false;
        {
            std::lock_guard<std::mutex> lock(entry->mutex);
            if (entry->closed) {
                return KEEL_ERROR_INVALID_HANDLE;
            }
            committed = entry->txn.Commit();
            entry->error = entry->txn.error();  // 成功时 Commit 已清空 error_
            entry->closed = committed;          // 失败时事务保持可用，可以重试
        }
        if (!committed) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        // 已发布：id 立即失效。这一句必须在 entry 锁之外（锁序见文件头）。
        EraseTxn(txn_id);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_txn_abort(uint64_t txn_id) {
    try {
        const std::shared_ptr<TxnEntry> entry = FindTxn(txn_id);
        if (!entry) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        {
            std::lock_guard<std::mutex> lock(entry->mutex);
            if (entry->closed) {
                return KEEL_ERROR_INVALID_HANDLE;
            }
            entry->closed = true;
        }
        // 摘除后 Transaction 才真正析构；同样必须在 entry 锁之外做。
        EraseTxn(txn_id);
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_paramset_txn_error(uint64_t txn_id, char* errbuf, size_t errbuf_len) {
    try {
        const std::shared_ptr<TxnEntry> entry = FindTxn(txn_id);
        if (!entry) {
            CopyToBuffer("事务句柄无效或已失效", errbuf, errbuf_len);
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::string message;
        {
            std::lock_guard<std::mutex> lock(entry->mutex);
            message = entry->error;
        }
        CopyToBuffer(message, errbuf, errbuf_len);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        CopyToBuffer("内存不足，无法取回错误信息", errbuf, errbuf_len);
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        CopyToBuffer("内部错误", errbuf, errbuf_len);
        return KEEL_ERROR_INTERNAL;
    }
}

// ---------------------------------------------------------------------------
// 配置解析
// ---------------------------------------------------------------------------

extern "C" int keel_config_parse(const char* text, char* errbuf, size_t errbuf_len) {
    try {
        if (text == nullptr) {
            CopyToBuffer("配置文本为 NULL", errbuf, errbuf_len);
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        const keel::config::ParseResult result = keel::config::Parse(std::string(text));
        if (result.ok) {
            ClearBuffer(errbuf, errbuf_len);
            return KEEL_OK;
        }
        CopyToBuffer(FormatFirstError(result), errbuf, errbuf_len);
        return KEEL_ERROR_INVALID_ARGUMENT;
    } catch (const std::bad_alloc&) {
        CopyToBuffer("内存不足：解析配置时分配失败", errbuf, errbuf_len);
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        CopyToBuffer("内部错误：解析配置时抛出异常", errbuf, errbuf_len);
        return KEEL_ERROR_INTERNAL;
    }
}
