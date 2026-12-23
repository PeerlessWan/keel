// Keel 参数系统：一组具名标量，整组原子切换。
//
// 机器人栈里的参数（控制增益、阈值）需要在不重启的情况下更新，而实时控制
// 循环不能读到"改了一半"的参数集。这里用**双缓冲 + 读者钉住**做到这一点：
//
//   - 两份完整的参数值（slab）。任意时刻只有一份是"已发布版本"，由原子索引
//     current_ 指向。
//   - 读者先原子读 current_，给对应 slab 的 readers 计数 +1，然后**复验**
//     current_ 仍是它；变了说明写者刚切换过，换一份重来。读完 -1。
//   - 写者（控制面）把新值写进"非当前"的那份 slab，写完原子切换索引；复用
//     某份 slab 之前必须等到它的 readers 归零。
//
// 为什么不能只切索引：读者拿到索引后可能被调度走，写者在下一轮复用旧 slab
// 时就会覆盖它正在读的数据。钉住计数把这个窗口堵死。代价是写者可能要等一个
// 慢读者——参数提交是控制面操作，让它等是正确的一侧；读者从不等待写者，
// 只在"读索引"和"复验索引"之间那条极窄的窗口里重试（lock-free，不是 wait-free）。
//
// 一致性粒度：
//   - 单次 Get() 的值一定来自某个已提交版本；
//   - 多次 Get() 之间可能跨过一次提交。需要跨字段一致时用 Read() 拿一个
//     Snapshot，把若干字段钉在同一个版本上：
//         auto s = params.Read();
//         const double kp = s.Get("kp");
//         const double kd = s.Get("kd");   // 与 kp 同属一个已提交版本
//   - Snapshot::version() 与它读到的值来自同一个已提交版本。
//
// 线程模型（重要）：
//   - Declare()：初始化阶段调用，必须早于任何 Get/Commit，且不得与其他线程
//     并发；运行期不支持增删参数（否则要重排 slab，读侧无法无锁）。
//   - Get()/Read()/version()：任意多线程并发调用，无锁、不等待。
//   - Begin()/Set()：控制面各自持有事务即可；Commit() 内部用一把 mutex 串行化
//     写者，保证版本号线性递增。读者完全不碰这把 mutex。
//   - Snapshot / Transaction 不得比 ParamSet 活得久；也不要持有 Snapshot 的同一
//     线程上 Commit()（写者会等这个读者，形成自锁）。
//
// Declare 的重复语义：同一 key 重复声明是**幂等**的——保留第一次声明的默认值，
// 后续调用被忽略（不报错，也不改动已提交的值）。空 key 或非有限的默认值同样
// 被忽略（该参数不会建立）。

#pragma once

#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <limits>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace keel {

/// 参数集：一组具名标量。实时侧读取无锁、无阻塞、不撕裂。
///
/// 核心不变量：`current_` 指向的 slab 一定是完整发布过的版本；写者只写
/// "非当前" slab，并在复用前等读者离开。
class ParamSet {
public:
    using Value = double;

    explicit ParamSet(std::string name) : name_(std::move(name)) {}

    ParamSet(const ParamSet&) = delete;
    ParamSet& operator=(const ParamSet&) = delete;
    // 不提供移动：快照用"对象地址 + slab 下标"定位数据，移动会让它们失效。
    ParamSet(ParamSet&&) = delete;
    ParamSet& operator=(ParamSet&&) = delete;

    const std::string& name() const { return name_; }

    /// 声明期属性。范围默认无界；`read_only` 的键任何 Commit 都拒绝改写。
    struct ParamAttr {
        Value min_value = -std::numeric_limits<Value>::infinity();
        Value max_value = std::numeric_limits<Value>::infinity();
        bool read_only = false;
        bool required = false;
        std::string description;
    };

    /// 声明一个参数及默认值（初始化阶段调用，之后不可增删）。
    ///
    /// 幂等：同一 key 重复声明保留第一次的默认值，后续调用被忽略；
    /// 空 key 或非有限的默认值被忽略（参数不会建立）。调用方可以用
    /// size() / Contains() 检查声明是否生效。
    void Declare(const std::string& key, Value default_value) {
        Declare(key, default_value, ParamAttr{});
    }

    void Declare(const std::string& key, Value default_value, const ParamAttr& attr) {
        if (key.empty() || !std::isfinite(default_value))
            return;
        if (attr.min_value > attr.max_value || default_value < attr.min_value ||
            default_value > attr.max_value)
            return;
        if (index_.find(key) != index_.end())
            return;
        const size_t index = keys_.size();
        keys_.push_back(key);
        index_.emplace(key, index);
        attrs_.push_back(attr);
        satisfied_.push_back(!attr.required);
        for (Slab& slab : slabs_)
            slab.values.push_back(default_value);
    }

    /// 必填参数是否都至少成功提交过一次。
    bool RequiredSatisfied() const {
        for (bool ok : satisfied_) {
            if (!ok)
                return false;
        }
        return true;
    }

    const ParamAttr* FindAttr(const std::string& key) const {
        const size_t index = IndexOf(key);
        if (index == kNoIndex)
            return nullptr;
        return &attrs_[index];
    }

    bool Contains(const std::string& key) const { return index_.find(key) != index_.end(); }

    size_t size() const { return keys_.size(); }

    /// 事务：一组待提交的修改。Set() 只记录，Commit() 一次性生效。
    ///
    /// 语义：
    ///   - 同一个 key 多次 Set() 以最后一次为准（覆盖，不追加），所以 Commit()
    ///     校验的是每个 key 的最终值；非法值也允许被后一次 Set() 修正。
    ///   - Commit() 先整体校验再整体发布：任一 key 未声明或值为 NaN/Inf，整批
    ///     失败、一个字段都不改、版本号不变。
    ///   - 空事务 Commit() 返回 true，但不改版本号（没有参数变化）。
    ///   - 成功提交后再 Commit() 会失败（避免重复发布同一个事务）。
    class Transaction {
    public:
        Transaction(Transaction&& other) noexcept
            : set_(other.set_),
              changes_(std::move(other.changes_)),
              error_(std::move(other.error_)),
              committed_(other.committed_) {
            other.set_ = nullptr;
        }

        Transaction& operator=(Transaction&& other) noexcept {
            if (this != &other) {
                set_ = other.set_;
                changes_ = std::move(other.changes_);
                error_ = std::move(other.error_);
                committed_ = other.committed_;
                other.set_ = nullptr;
            }
            return *this;
        }

        Transaction(const Transaction&) = delete;
        Transaction& operator=(const Transaction&) = delete;

        /// 记录一个待提交的修改；非法值（未知 key / NaN / Inf）留到 Commit() 判定。
        void Set(const std::string& key, Value value) {
            for (Change& change : changes_) {
                if (change.key == key) {
                    change.value = value;  // 同一 key 以最后一次为准
                    return;
                }
            }
            changes_.push_back(Change{key, value});
        }

        /// 全部合法才整体生效；任一非法则整体回滚（返回 false，error() 说明原因）。
        bool Commit();

        const std::string& error() const { return error_; }

    private:
        friend class ParamSet;

        struct Change {
            std::string key;
            Value value = 0.0;
        };

        explicit Transaction(ParamSet* set) : set_(set) {}

        ParamSet* set_ = nullptr;
        std::vector<Change> changes_;
        std::string error_;
        bool committed_ = false;
    };

    /// 一个已提交版本的一致快照：钉住数据，直到析构。
    ///
    /// 快照只持有索引、不拷贝整组参数，所以读是 O(1) 且不分配内存。
    /// 不要把快照长期持有——写者提交时会等钉住的读者离开。
    class Snapshot {
    public:
        Snapshot() = default;
        ~Snapshot() { Release(); }

        Snapshot(Snapshot&& other) noexcept;
        Snapshot& operator=(Snapshot&& other) noexcept;
        Snapshot(const Snapshot&) = delete;
        Snapshot& operator=(const Snapshot&) = delete;

        /// 读取快照内某个参数；未知 key 返回 fallback。
        Value Get(const std::string& key, Value fallback = 0.0) const;

        /// 这份数据对应的已提交版本。
        uint64_t version() const { return version_; }

        /// 是否钉住了一份数据（默认构造的、被移走的快照为 false）。
        bool valid() const { return owner_ != nullptr; }

    private:
        friend class ParamSet;

        Snapshot(const ParamSet* owner, size_t slab);

        void Release() {
            if (owner_ != nullptr) {
                owner_->Unpin(slab_);
                owner_ = nullptr;
            }
        }

        const ParamSet* owner_ = nullptr;
        size_t slab_ = 0;
        uint64_t version_ = 0;
    };

    /// 开启一个事务。控制面调用；不同线程可以各自持有事务。
    Transaction Begin() { return Transaction(this); }

    /// 钉住当前已提交版本，供跨字段一致读取。实时侧调用，无锁。
    Snapshot Read() const;

    /// 实时侧读取：无锁快照读。未知 key 返回 fallback。
    Value Get(const std::string& key, Value fallback = 0.0) const;

    /// 版本号：最近一次成功发布的版本，初始为 0，每发布一次 +1。
    /// 返回值与当前已发布的数据一致，且随时间单调不减。
    uint64_t version() const;

private:
    static constexpr size_t kSlabCount = 2;
    static constexpr size_t kNoIndex = static_cast<size_t>(-1);
    static constexpr uint32_t kSpinBeforeYield = 1024;

    /// 一份完整的参数值。发布后不再改动；被下一次提交选中复用时，写者已经
    /// 等到钉在它上面的读者全部离开。
    struct Slab {
        std::vector<Value> values;
        mutable std::atomic<uint32_t> readers{0};  // 钉在本 slab 上的读者数
        std::atomic<uint64_t> version{0};          // 本 slab 数据对应的版本
    };

    size_t IndexOf(const std::string& key) const {
        const auto it = index_.find(key);
        return it == index_.end() ? kNoIndex : it->second;
    }

    /// 钉住当前 slab：返回后直到 Unpin()，写者不会覆盖它。
    ///
    /// 读侧无锁：两次 acquire 读 + 一次计数增减；只有"读索引"和"复验索引"
    /// 之间写者刚好切换过时才重试。
    ///
    /// 为什么这套顺序在 ARM（弱内存序）上也成立，逐条对应：
    ///   - readers 的 fetch_add 用 **acq_rel**，两个方向都不能少：
    ///       release —— 保证这次加计数不会推迟到复验读之后。否则写者可能先
    ///         读到 readers==0、复用并覆盖这块 slab，读者才把计数加上去，
    ///         于是"我钉住了"完全没有保护作用。
    ///       acquire —— 保证复验读不会提前到加计数之前。否则读者可能先读到
    ///         旧索引就等于 slab，再去读已经被写者复用的数据（撕裂）。
    ///     缺任一半都会在 aarch64 上留下窗口；x86 的 TSO 恰好掩盖这两种重排，
    ///     所以这个 bug 在 x86 上测不出来（本条由 ARM 实测 + TSan 复核）。
    ///   - 写者的 current_.store(release) 与读者的 load(acquire) 配对：读者看到
    ///     新索引时，写者在此之前写进 slab 的值与 version 都已可见。
    ///   - 因此复验读一旦成功，读者手里就是**某个完整的已提交版本**，不会看到
    ///     半新半旧的字段组合（tests/param_test.cc 的 200 万次快照读验证）。
    size_t Pin() const {
        uint32_t spins = 0;
        for (;;) {
            const size_t slab = current_.load(std::memory_order_acquire);
            const Slab& pinned = slabs_[slab];
            pinned.readers.fetch_add(1, std::memory_order_acq_rel);
            if (current_.load(std::memory_order_acquire) == slab)
                return slab;
            pinned.readers.fetch_sub(1, std::memory_order_release);
            // 写者连续提交时才会走到这里；让出时间片，避免白白烧核。
            if (++spins >= kSpinBeforeYield) {
                std::this_thread::yield();
                spins = 0;
            }
        }
    }

    void Unpin(size_t slab) const { slabs_[slab].readers.fetch_sub(1, std::memory_order_release); }

    /// 写者专用：等到没有读者钉在 `slab` 上。
    void WaitReadersDrained(size_t slab) const {
        uint32_t spins = 0;
        while (slabs_[slab].readers.load(std::memory_order_acquire) != 0) {
            if (++spins >= kSpinBeforeYield) {
                std::this_thread::yield();
                spins = 0;
            }
        }
    }

    std::string name_;
    std::vector<std::string> keys_;  // 声明顺序；下标与 slab.values 一一对应
    std::vector<ParamAttr> attrs_;
    std::vector<bool> satisfied_;
    std::unordered_map<std::string, size_t> index_;
    std::array<Slab, kSlabCount> slabs_{};
    std::atomic<size_t> current_{0};  // 当前已发布 slab 的下标
    std::mutex commit_mutex_;         // 只串行化写者；读者不碰
    uint64_t next_version_ = 1;       // 仅写者访问（commit_mutex_ 保护）
};

inline ParamSet::Snapshot ParamSet::Read() const {
    return Snapshot(this, Pin());
}

inline ParamSet::Value ParamSet::Get(const std::string& key, Value fallback) const {
    const size_t index = IndexOf(key);
    if (index == kNoIndex)
        return fallback;
    const size_t slab = Pin();
    const Value value = slabs_[slab].values[index];
    Unpin(slab);
    return value;
}

inline uint64_t ParamSet::version() const {
    return Read().version();
}

inline ParamSet::Snapshot::Snapshot(const ParamSet* owner, size_t slab)
    : owner_(owner),
      slab_(slab),
      version_(owner->slabs_[slab].version.load(std::memory_order_relaxed)) {}

inline ParamSet::Snapshot::Snapshot(Snapshot&& other) noexcept
    : owner_(other.owner_), slab_(other.slab_), version_(other.version_) {
    other.owner_ = nullptr;
    other.slab_ = 0;
    other.version_ = 0;
}

inline ParamSet::Snapshot& ParamSet::Snapshot::operator=(Snapshot&& other) noexcept {
    if (this != &other) {
        Release();
        owner_ = other.owner_;
        slab_ = other.slab_;
        version_ = other.version_;
        other.owner_ = nullptr;
        other.slab_ = 0;
        other.version_ = 0;
    }
    return *this;
}

inline ParamSet::Value ParamSet::Snapshot::Get(const std::string& key, Value fallback) const {
    if (owner_ == nullptr)
        return fallback;
    const size_t index = owner_->IndexOf(key);
    if (index == kNoIndex)
        return fallback;
    return owner_->slabs_[slab_].values[index];
}

inline bool ParamSet::Transaction::Commit() {
    if (set_ == nullptr) {
        error_ = "事务已失效（已被移动）";
        return false;
    }
    ParamSet& set = *set_;
    std::lock_guard<std::mutex> lock(set.commit_mutex_);
    if (committed_) {
        error_ = "事务已提交，不能重复提交";
        return false;
    }

    // 先整体校验：只要有一项非法，就一个字段也不动。
    for (const Change& change : changes_) {
        const size_t index = set.IndexOf(change.key);
        if (index == ParamSet::kNoIndex) {
            error_ = "未声明的参数: " + change.key;
            return false;
        }
        if (!std::isfinite(change.value)) {
            error_ = "参数值不是有限数（NaN/Inf）: " + change.key;
            return false;
        }
        const ParamAttr& attr = set.attrs_[index];
        if (attr.read_only) {
            error_ = "参数只读: " + change.key;
            return false;
        }
        if (change.value < attr.min_value || change.value > attr.max_value) {
            error_ = "参数超出范围: " + change.key;
            return false;
        }
    }

    // 空事务：什么都不发布，版本号也不动（没有"参数换过"）。
    if (changes_.empty()) {
        committed_ = true;
        error_.clear();
        return true;
    }

    const size_t current = set.current_.load(std::memory_order_acquire);
    const size_t target = (current + 1) % ParamSet::kSlabCount;

    // 复用 target 之前，必须等钉在它上面的读者全部离开。
    set.WaitReadersDrained(target);

    // 以当前已发布版本为底板再覆盖本次修改：没提到的参数保持不变。
    Slab& dst = set.slabs_[target];
    dst.values = set.slabs_[current].values;

    for (const Change& change : changes_) {
        // 校验阶段已保证每个 key 都存在。
        const size_t index = set.IndexOf(change.key);
        dst.values[index] = change.value;
        set.satisfied_[index] = true;
    }

    const uint64_t new_version = set.next_version_;
    dst.version.store(new_version, std::memory_order_relaxed);
    // release：读者 acquire 到新索引时，上面写入的值与版本号都已经可见。
    set.current_.store(target, std::memory_order_release);
    set.next_version_ = new_version + 1;
    committed_ = true;
    error_.clear();
    return true;
}

}  // namespace keel
