// Keel 健康监控与看门狗。
//
// 规格见 docs/03-runtime.md §4.7（看门狗）与 docs/04-safety.md §2.5 / §4.1
// （时间维度的 FFI：预算超限必须产生可观测的违约事件；超时逻辑不得受系统时间跳变影响）。
//
// 职责：回答两个问题——
//   ① 某个组件是不是卡住了？
//   ② 整张图还活着吗？
//
// 用法：被监控方每轮循环调用 Beat()；监控方按自己的周期调用 Check() 推进状态机。
// 看门狗**不重启进程**（进程生命周期归 launch 层），只上报状态；调用方拿到
// kFatal 后应自行进入安全状态。这与 docs/03-runtime.md §4.7 的定位一致。
//
// 每个对象的状态机（彼此独立）：
//
//     kOk --第 1 次超期--> kDegraded --连续第 fatal_after 次超期--> kFatal
//      ^                        |                                    |
//      +----------- 心跳恢复（elapsed < timeout_ns） ----------------+
//
//   - 每次 Check() 是一个"监控窗口"：该窗口内判定超期则 missed_windows + 1。
//     所以 Check 的调用周期就是业务声明的监控周期（由调用方负责）。
//   - 心跳恢复时立刻回到 kOk，并把**连续超期计数**清零；missed_windows 只增不减，
//     保留历史（降级/恢复的取证需要它）。
//   - 回调只在 state 变化时触发，而不是每次 Check——否则持续超期会把日志刷爆。
//   - 状态迁移只发生在 Check() 里：Beat() 只记录心跳，恢复由下一次 Check
//     观测到心跳新鲜时生效（Beat 的 RT 路径不碰状态机，也不调用回调）。
//
// 线程模型：
//   - Beat()：任意线程安全、无锁、无堆分配、不调用用户代码，正常路径只有几个
//     原子操作（含一次 CAS 抬高 max_gap），可以在 RT 线程里直接调用。
//   - Check()：只应由**一个**监控线程调用；不支持并发/可重入 Check。
//   - state() / record() / snapshot()：任意线程可读。记录内部各字段分别原子读，
//     但不同字段之间不保证是同一瞬间的值（监控/日志用途足够）。
//   - SetCallback()：可与 Check() 并发。Check 在入口拷贝一次回调后即释放锁，
//     因此回调里可以安全地调用 SetCallback()；代价是进行中的那次 Check 可能仍然
//     使用旧回调。回调运行在 Check() 所在线程，必须短小且不得阻塞。
//
// 时间基准：只用 std::chrono::steady_clock，绝不用系统墙钟（NTP 跳变会破坏超时
// 逻辑）。构造参数里的 NowFn 注入**只用于确定性测试**；生产路径永远是 steady_clock。
//
// 退化输入的语义（测试里逐条钉死）：
//   - timeout_ns == 0：每次 Check() 都算超期，哪怕刚刚 Beat 过（0 表示"没有预算"）。
//   - fatal_after == 0：按 1 处理（第一次超期即 kFatal）。
//   - 从未 Beat：从构造时刻起算宽限期，第一个 timeout 内不算超期；心跳时间戳仍为 0。
//   - 时钟回退（now < 最近心跳）：该窗口**跳过判定**——既不算超期，也不判恢复，
//     且不会算出巨大的 gap。steady_clock 本应单调，这是纯防御。
//   - Beat(index) 越界 / Beat(name) 未注册：返回 false，不记录心跳、不崩溃。
//   - state(index) 越界：返回 kFatal（未知即故障，绝不返回静默的 kOk）。
//
// 本模块 header-only，不依赖 PAL，也不需要链接任何源文件。

#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

namespace keel {

enum class HealthState { kOk, kDegraded, kFatal };

/// 状态名（日志 / 测试失败信息用）。
inline const char* HealthStateName(HealthState state) {
    switch (state) {
        case HealthState::kOk:
            return "ok";
        case HealthState::kDegraded:
            return "degraded";
        case HealthState::kFatal:
            return "fatal";
    }
    return "unknown";
}

/// 每个被监控对象的健康记录。
struct HealthRecord {
    std::string name;
    HealthState state = HealthState::kOk;
    uint64_t beats = 0;           // 累计心跳
    uint64_t missed_windows = 0;  // 超期次数（每次 Check 观测到超期记 1 次）
    uint64_t last_beat_ns = 0;    // 最近一次心跳时刻；0 表示从未心跳
    uint64_t max_gap_ns = 0;      // 观测到的最大心跳间隔（首次心跳无间隔，记 0）
};

namespace detail {

/// Watchdog 的每对象存储。
///
/// 并发约定：
///   - name 在构造后只读；baseline_ns 只在构造时写入、之后只读。
///   - beats / last_beat_ns / max_gap_ns 由 Beat() 写、其他线程读。
///   - state / missed_windows 由 Check() 写、其他线程读。
///   - consecutive_misses / transitioned 只由 Check 线程读写（Check 不并发）。
struct WatchdogSlot {
    std::string name;
    std::atomic<uint64_t> beats{0};
    std::atomic<uint64_t> last_beat_ns{0};
    std::atomic<uint64_t> max_gap_ns{0};
    std::atomic<uint64_t> missed_windows{0};
    std::atomic<HealthState> state{HealthState::kOk};
    std::atomic<bool> has_beat{false};
    uint32_t consecutive_misses = 0;  // 连续超期窗口数；恢复时清零
    uint64_t baseline_ns = 0;         // 构造时刻，首次 Beat 前作为宽限起点
    bool transitioned = false;        // 本窗口发生了状态变化，待第二遍回调
};

}  // namespace detail

/// 看门狗：被监控方调用 Beat()，监控方周期性 Check()。
class Watchdog {
public:
    /// 状态变化回调（触发降级 / 记录事件）。运行在 Check() 线程。
    using Callback = std::function<void(const HealthRecord&)>;

    /// 单调时间源，返回纳秒。为空时直接用 steady_clock（生产路径没有间接调用）；
    /// 注入非空函数仅用于确定性测试。
    using NowFn = std::function<uint64_t()>;

    /// timeout_ns：多久没心跳算超期；fatal_after：连续超期多少次升级为 kFatal。
    ///
    /// `fatal_after == 0` 按 1 处理。`now` 为空时使用 steady_clock。
    Watchdog(std::vector<std::string> names, uint64_t timeout_ns, uint32_t fatal_after = 3,
             NowFn now = nullptr)
        : timeout_ns_(timeout_ns),
          fatal_after_(fatal_after == 0 ? 1u : fatal_after),
          now_(std::move(now)),
          count_(names.size()),
          slots_(std::make_unique<detail::WatchdogSlot[]>(names.size())) {
        // 宽限期从构造时刻起算：组件还没开始跑时，不应立即被判超期。
        const uint64_t start = NowNs();
        for (size_t i = 0; i < count_; ++i) {
            slots_[i].name = std::move(names[i]);
            slots_[i].baseline_ns = start;
        }
    }

    Watchdog(const Watchdog&) = delete;
    Watchdog& operator=(const Watchdog&) = delete;

    /// 被监控对象数量。
    size_t size() const { return count_; }

    /// 被监控方调用（任意线程安全）。
    /// 返回 false 表示 index 越界：未记录心跳，调用方应视为配置错误。
    bool Beat(size_t index) {
        if (index >= count_) {
            return false;
        }
        detail::WatchdogSlot& slot = slots_[index];
        const uint64_t now = NowNs();
        const bool has_prev = slot.has_beat.load(std::memory_order_relaxed);
        const uint64_t prev = slot.last_beat_ns.load(std::memory_order_relaxed);

        // 时钟回退防御：时间戳单调不减，间隔永不为负，也不会出现"巨大 gap"。
        const uint64_t stamp = (has_prev && now < prev) ? prev : now;
        if (has_prev && stamp > prev) {
            const uint64_t gap = stamp - prev;
            uint64_t seen = slot.max_gap_ns.load(std::memory_order_relaxed);
            while (gap > seen &&
                   !slot.max_gap_ns.compare_exchange_weak(seen, gap, std::memory_order_relaxed,
                                                          std::memory_order_relaxed)) {
            }
        }

        slot.beats.fetch_add(1, std::memory_order_relaxed);
        // release：Check 侧先看到 has_beat，就能安全读到对应的 last_beat_ns。
        slot.last_beat_ns.store(stamp, std::memory_order_release);
        slot.has_beat.store(true, std::memory_order_release);
        return true;
    }

    /// 按名字 Beat。返回 false 表示名字未注册（不记录心跳，不静默成功）。
    ///
    /// 重复名字匹配第一个。监控对象通常是"每 RT 线程一个"，数量很小，
    /// 因此这里用线性扫描：Beat 热路径上不引入哈希表、锁或分配。
    bool Beat(const std::string& name) {
        for (size_t i = 0; i < count_; ++i) {
            if (slots_[i].name == name) {
                return Beat(i);
            }
        }
        return false;
    }

    /// 监控方周期性调用，推进状态机。只允许一个监控线程调用。
    ///
    /// 分两遍扫描：第一遍只推进状态（不调用用户代码），第二遍才按对象顺序回调。
    /// 这样回调里的 any_fatal() / snapshot() 看到的是**完整窗口**后的状态，
    /// 不会因为"另一个对象的致命状态还没轮到扫描"而漏掉安全动作。
    void Check() {
        const uint64_t now = NowNs();

        // 只在入口拷贝一次回调：避免持锁调用用户代码（回调里可再 SetCallback）。
        Callback callback;
        {
            std::lock_guard<std::mutex> lock(callback_mutex_);
            callback = callback_;
        }

        for (size_t i = 0; i < count_; ++i) {
            detail::WatchdogSlot& slot = slots_[i];
            slot.transitioned = false;
            const bool has_beat = slot.has_beat.load(std::memory_order_acquire);
            const uint64_t last_beat = slot.last_beat_ns.load(std::memory_order_acquire);
            const uint64_t reference = has_beat ? last_beat : slot.baseline_ns;

            // 首次心跳与 Check 并发时，last_beat_ns 可能先于 has_beat 可见：
            // 非零时间戳本身就是心跳已写入的证据，不要因此误报一个超期窗口。
            if (!has_beat && last_beat != 0) {
                continue;  // 有心跳就一定未超期
            }

            // 时钟回退：本窗口不做任何判定（既不放行、也不误判恢复）。
            if (now < reference) {
                continue;
            }

            const uint64_t gap = now - reference;
            const bool overdue = gap >= timeout_ns_;

            const HealthState before = slot.state.load(std::memory_order_relaxed);
            HealthState after = before;
            if (overdue) {
                slot.missed_windows.fetch_add(1, std::memory_order_relaxed);
                if (slot.consecutive_misses < fatal_after_) {
                    ++slot.consecutive_misses;
                }
                after = slot.consecutive_misses >= fatal_after_ ? HealthState::kFatal
                                                                : HealthState::kDegraded;
            } else {
                // 恢复：连续计数清零（missed_windows 是历史，不动）。
                slot.consecutive_misses = 0;
                after = HealthState::kOk;
            }

            if (after == before) {
                continue;  // 状态不变：绝不重复回调
            }
            slot.state.store(after, std::memory_order_release);
            slot.transitioned = true;
        }

        // 所有对象的新状态都已发布，再调用用户回调。
        for (size_t i = 0; i < count_; ++i) {
            if (!slots_[i].transitioned) {
                continue;
            }
            slots_[i].transitioned = false;
            if (callback) {
                callback(record(i));
            }
        }
    }

    /// 单对象状态。越界返回 kFatal（未知即故障，不做静默的 kOk）。
    HealthState state(size_t index) const {
        if (index >= count_) {
            return HealthState::kFatal;
        }
        return slots_[index].state.load(std::memory_order_acquire);
    }

    /// 单对象记录快照。越界返回 name 为空、state 为 kFatal 的记录。
    HealthRecord record(size_t index) const {
        if (index >= count_) {
            HealthRecord invalid;
            invalid.state = HealthState::kFatal;
            return invalid;
        }
        const detail::WatchdogSlot& slot = slots_[index];
        HealthRecord r;
        r.name = slot.name;
        r.state = slot.state.load(std::memory_order_acquire);
        r.beats = slot.beats.load(std::memory_order_relaxed);
        r.missed_windows = slot.missed_windows.load(std::memory_order_relaxed);
        r.last_beat_ns = slot.last_beat_ns.load(std::memory_order_acquire);
        r.max_gap_ns = slot.max_gap_ns.load(std::memory_order_relaxed);
        return r;
    }

    /// 全量快照，顺序与构造时的名字顺序一致。会分配，仅用于监控/日志路径。
    std::vector<HealthRecord> snapshot() const {
        std::vector<HealthRecord> out;
        out.reserve(count_);
        for (size_t i = 0; i < count_; ++i) {
            out.push_back(record(i));
        }
        return out;
    }

    /// 是否所有对象都是 kOk。没有监控对象时返回 true（空洞真）。
    bool all_ok() const {
        for (size_t i = 0; i < count_; ++i) {
            if (slots_[i].state.load(std::memory_order_acquire) != HealthState::kOk) {
                return false;
            }
        }
        return true;
    }

    /// 一旦有 kFatal，调用方应进入安全状态。
    bool any_fatal() const {
        for (size_t i = 0; i < count_; ++i) {
            if (slots_[i].state.load(std::memory_order_acquire) == HealthState::kFatal) {
                return true;
            }
        }
        return false;
    }

    /// 状态变化回调。传 nullptr 关闭。
    void SetCallback(Callback cb) {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        callback_ = std::move(cb);
    }

private:
    /// 生产路径直接走 steady_clock；只有测试注入时才经过 std::function。
    uint64_t NowNs() const { return now_ ? now_() : SteadyNowNs(); }

    static uint64_t SteadyNowNs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    }

    const uint64_t timeout_ns_;
    const uint32_t fatal_after_;
    const NowFn now_;
    const size_t count_;
    const std::unique_ptr<detail::WatchdogSlot[]> slots_;

    std::mutex callback_mutex_;
    Callback callback_;
};

}  // namespace keel
