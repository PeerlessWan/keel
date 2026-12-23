// Keel 运行期指标：单调计数器与延迟直方图。
//
// 设计目标：采集本身不能成为瓶颈。热路径（Add/Record）不做任何可能阻塞或
// 分配内存的事：
//   - Counter::Add：恰好一次 relaxed fetch_add，没有 CAS、没有重试循环。
//   - Histogram::Record：纯算术算出桶下标 + 恰好一次 relaxed fetch_add。
//     没有锁、没有分配；桶数组是 Histogram 的成员数组，对象大小固定。
//   - 分位数、min/max/sum/mean 全部在 Take()/Reset()（导出侧）扫描桶时计算。
//     导出频率远低于采集频率，单次扫描固定 kNumBuckets(=433) 次原子读。
//
// 分桶设计（2 的幂分段 + 线性细分）：
//     [0]              → 单独一桶（0 ns 精确落桶）
//     [1, 16)          → 每个值一个桶（1..15 精确）
//     [2^e, 2^(e+1))   → e = 4..29，每段 16 个等宽桶，桶宽 2^(e-4)
//     [2^30, +inf)     → 饱和桶，捡 UINT64_MAX 这类极端值，不越界
//   覆盖 [0, 2^30) ns（约 1.07 s），完整包含 [1, 1e9) ns；
//   2^30 ns 及以上落进最后一个桶，该桶的"上界"记为 UINT64_MAX。
//
// 精度（诚实声明，测试里逐条钉死）：
//   * Quantile() 返回命中桶的**上界**，不做插值、不假装是观测值。
//   * 对 e >= 4 的观测 v，命中桶上界 u 满足 0 <= u - v <= 2^(e-4)，
//     且 v >= 2^e，因此 (u - v) / v <= 1/16 = 6.25%（桶下边界处取等号）。
//     v < 16 时精确。饱和桶（>= 2^30 ns）无法给出有意义的相对误差。
//   * min/max/sum/mean 也由桶上界推导，属于保守高估（min 取最低非空桶的
//     上界）。sum 用饱和加法，不会回绕；溢出时返回 UINT64_MAX。
//   * 一次观测的误差最多"一档"（至多一个桶宽）。16 细分是 4 KB 固定内存
//     下 6.25% 的折中：细分再多内存线性上涨，再少（如 8 细分）误差到 12.5%。
//   * Take() 与并发 Record 之间不是严格同一瞬间的切片，但结果内部自洽
//     （count 等于快照内各桶计数之和）。每个桶的 load/exchange 是原子的，
//     同一条观测只会落在一个快照里；不同桶之间可能相差若干次 Record。
//   * Reset() 只允许一个导出线程调用；两个 Reset() 并发会把计数拆到两个
//     返回值里。Take() 可与 Record/Reset 并发。Counter::value() 与 Take()
//     都是 relaxed 近似值，用于监控，不用于同步。
//
// 内存：Histogram 约 433 * 8 = 3464 B，构造后大小固定，Record 不分配。
// Snapshot 是值类型，含桶计数副本（约 3.5 KB），Quantile 在快照上离线算。
//
// Registry 只负责把具名指标聚在一起导出。注册（Counter()/Histogram()）会
// 分配 std::map 节点，只应在初始化阶段做；运行期用返回的引用采集。注册与
// ToJson() 之间没有加锁，约定"初始化完成后注册表只读、单线程导出"。
//
// 本模块 header-only，不依赖 PAL，也不链接任何源文件。

#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <map>
#include <string>

namespace keel {

namespace metrics_detail {

constexpr size_t kLowExactBuckets = 16;  // [0, 16)：值 0..15 各一桶
constexpr size_t kSubBuckets = 16;       // 每个 2 的幂分段内的线性细分数
constexpr unsigned kMinExponent = 4;     // 从 16 ns 开始细分（更小的值已精确）
constexpr unsigned kMaxExponent = 29;    // 最高一段 [2^29, 2^30)
constexpr size_t kRegularBuckets =
    kLowExactBuckets + (kMaxExponent - kMinExponent + 1) * kSubBuckets;
constexpr size_t kNumBuckets = kRegularBuckets + 1;                // 末尾是饱和桶
constexpr uint64_t kMaxValue = uint64_t{1} << (kMaxExponent + 1);  // 2^30

/// 向下取整的 log2。只在 v >= 1 时调用；分支极少，热路径上可预测。
inline unsigned Log2Floor(uint64_t v) noexcept {
    unsigned e = 0;
    if (v >= (uint64_t{1} << 32)) {
        v >>= 32;
        e += 32;
    }
    if (v >= (uint64_t{1} << 16)) {
        v >>= 16;
        e += 16;
    }
    if (v >= (uint64_t{1} << 8)) {
        v >>= 8;
        e += 8;
    }
    if (v >= (uint64_t{1} << 4)) {
        v >>= 4;
        e += 4;
    }
    if (v >= (uint64_t{1} << 2)) {
        v >>= 2;
        e += 2;
    }
    if (v >= (uint64_t{1} << 1)) {
        e += 1;
    }
    return e;
}

/// ns → 桶下标。纯计算，不触碰任何共享状态。
/// 桶下标按数值单调递增，Take() 的顺序扫描因此就是从小到大的分位数扫描。
inline size_t BucketIndex(uint64_t ns) noexcept {
    if (ns == 0) {
        return 0;
    }
    if (ns >= kMaxValue) {
        return kNumBuckets - 1;  // 饱和桶
    }
    if (ns < kLowExactBuckets) {
        return static_cast<size_t>(ns);
    }
    const unsigned e = Log2Floor(ns);  // 4..29
    const unsigned shift = e - kMinExponent;
    const size_t base = kLowExactBuckets + static_cast<size_t>(e - kMinExponent) * kSubBuckets;
    const size_t sub = static_cast<size_t>((ns - (uint64_t{1} << e)) >> shift);
    return base + sub;
}

/// 桶上界（含）。饱和桶返回 UINT64_MAX，保证任何真实值都 <= 返回值。
inline uint64_t BucketUpper(size_t index) noexcept {
    if (index == 0) {
        return 0;
    }
    if (index < kLowExactBuckets) {
        return static_cast<uint64_t>(index);
    }
    if (index >= kRegularBuckets) {
        return std::numeric_limits<uint64_t>::max();
    }
    const size_t rel = index - kLowExactBuckets;
    const unsigned e = kMinExponent + static_cast<unsigned>(rel / kSubBuckets);
    const unsigned sub = static_cast<unsigned>(rel % kSubBuckets);
    const uint64_t width = uint64_t{1} << (e - kMinExponent);
    return (uint64_t{1} << e) + static_cast<uint64_t>(sub + 1) * width;
}

inline uint64_t SaturatingAdd(uint64_t a, uint64_t b) noexcept {
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    return a > max - b ? max : a + b;
}

inline uint64_t SaturatingMul(uint64_t a, uint64_t b) noexcept {
    if (a == 0 || b == 0) {
        return 0;
    }
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    if (a > max / b) {
        return max;
    }
    return a * b;
}

/// 追加一个 JSON 字符串字面量（含两侧引号）。键里的引号、反斜杠、控制字符
/// 必须转义，否则导出的 JSON 会被解析器拒绝。
inline void AppendJsonString(std::string& out, const std::string& text) {
    out.push_back('"');
    for (char ch : text) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (c) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\b':
                out += "\\b";
                break;
            case '\f':
                out += "\\f";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                if (c < 0x20) {
                    char buf[7];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    // >= 0x20 的字节原样输出（含合法 UTF-8 多字节序列）。
                    out.push_back(ch);
                }
                break;
        }
    }
    out.push_back('"');
}

/// 格式化 mean 为 JSON 数字，固定三位小数，不依赖 locale 的小数点。
/// NaN/负值按 0 处理；达到或超过 uint64 上限的值（含 +inf）饱和到上限。
inline std::string FormatFixed3(double v) {
    const double kUint64Max = static_cast<double>(std::numeric_limits<uint64_t>::max());
    if (!(v >= 0.0)) {
        return "0.0";
    }
    if (v >= kUint64Max) {
        return std::to_string(std::numeric_limits<uint64_t>::max());
    }
    uint64_t whole = static_cast<uint64_t>(v);
    uint64_t milli = static_cast<uint64_t>((v - static_cast<double>(whole)) * 1000.0 + 0.5);
    if (milli >= 1000) {
        milli = 0;
        if (whole != std::numeric_limits<uint64_t>::max()) {
            ++whole;
        }
    }
    char frac[8];
    std::snprintf(frac, sizeof(frac), ".%03llu", static_cast<unsigned long long>(milli));
    return std::to_string(whole) + frac;
}

/// Gauge 的 JSON 数字：非有限值输出 null（JSON 没有 NaN/Inf 字面量），负数保留符号。
///
/// FormatFixed3 只处理非负数（内部 static_cast<uint64_t>(v) 对负数是 UB），所以
/// 这里先取绝对值、再补符号。Gauge 允许负值（温度偏差、队列增长量之类），不能
/// 直接复用计数器那套格式化。
inline std::string FormatGauge(double v) {
    if (v != v) {
        return "null";  // NaN
    }
    if (v > 1e308) {
        return "1e308";  // +inf 与溢出：给一个有限上界，保证 JSON 合法
    }
    if (v < -1e308) {
        return "-1e308";
    }
    if (v < 0.0) {
        return "-" + FormatFixed3(-v);
    }
    return FormatFixed3(v);
}

}  // namespace metrics_detail

/// 单调计数器。热路径只有一次 relaxed 原子加。
///
/// 线程安全：Add/value 可被任意线程并发调用。value() 读的是当前值的一个
/// 原子快照，与并发 Add 之间没有同步语义（监控用途足够）。
class Counter {
public:
    Counter() = default;

    Counter(const Counter&) = delete;
    Counter& operator=(const Counter&) = delete;

    void Add(uint64_t n = 1) noexcept { value_.fetch_add(n, std::memory_order_relaxed); }

    uint64_t value() const noexcept { return value_.load(std::memory_order_relaxed); }

private:
    std::atomic<uint64_t> value_{0};
};

/// 延迟直方图：对数分桶，内存固定，无动态分配。
///
/// 分桶与误差定义见文件头部注释。简言之：Record 一次纯计算 + 一次原子加；
/// Quantile 返回桶上界，相对真实值保守高估，误差 <= 6.25%（至多一档）。
class Histogram {
public:
    /// 可精确/近似覆盖的值域上界（不含）：2^30 ns ≈ 1.07 s。
    static constexpr uint64_t kMaxValue = metrics_detail::kMaxValue;
    /// 桶数（含 0 值桶、精确低值桶与末尾饱和桶）。
    static constexpr size_t kNumBuckets = metrics_detail::kNumBuckets;
    /// 单条非饱和观测的最大相对高估比例（1/16）。
    static constexpr double kMaxRelativeError = 1.0 / 16.0;

    Histogram() noexcept {
        for (size_t i = 0; i < kNumBuckets; ++i) {
            buckets_[i].store(0, std::memory_order_relaxed);
        }
    }

    Histogram(const Histogram&) = delete;
    Histogram& operator=(const Histogram&) = delete;
    Histogram(Histogram&&) = delete;
    Histogram& operator=(Histogram&&) = delete;

    /// 记录一次延迟（ns）。热路径：一次纯算术 + 一次 relaxed 原子加。
    /// 无锁、无分配、不检查失败。0 与 UINT64_MAX 都是合法输入。
    void Record(uint64_t ns) noexcept {
        const size_t index = metrics_detail::BucketIndex(ns);
        buckets_[index].fetch_add(1, std::memory_order_relaxed);
    }

    /// 导出快照，不清零。扫描期间允许并发 Record。
    struct Snapshot {
        uint64_t count = 0;
        uint64_t min = 0, max = 0, sum = 0;

        double mean() const noexcept {
            return count == 0 ? 0.0 : static_cast<double>(sum) / static_cast<double>(count);
        }

        /// 分位数（0..1）。返回命中桶的**上界**；空直方图、q<0 或 NaN 返回 0。
        /// q>1 按 1 处理。所有派生统计都基于桶上界（保守高估）。
        uint64_t Quantile(double q) const noexcept {
            if (count == 0) {
                return 0;
            }
            if (!(q >= 0.0)) {  // 同时挡住 NaN 与负数，避免 NaN→uint64 的未定义转换
                return 0;
            }
            if (q > 1.0) {
                q = 1.0;
            }
            // 最近秩：target = ceil(q * count)，再夹到 [1, count]。
            const double raw = q * static_cast<double>(count);
            uint64_t target = static_cast<uint64_t>(raw);
            if (static_cast<double>(target) < raw) {
                ++target;
            }
            if (target == 0) {
                target = 1;  // q == 0 时返回最低非空桶的上界
            }
            if (target > count) {
                target = count;
            }
            uint64_t cumulative = 0;
            for (size_t i = 0; i < kNumBuckets; ++i) {
                cumulative += buckets_[i];
                if (cumulative >= target) {
                    return metrics_detail::BucketUpper(i);
                }
            }
            return max;  // 理论上不可达；保持有界的兜底
        }

        /// 导出为单个 JSON 对象（自己拼字符串，不引第三方）。
        /// 字段：count/min/max/sum/mean/p50/p90/p99/p999。
        std::string ToJson() const {
            std::string out;
            out.reserve(192);
            out += "{\"count\":";
            out += std::to_string(count);
            out += ",\"min\":";
            out += std::to_string(min);
            out += ",\"max\":";
            out += std::to_string(max);
            out += ",\"sum\":";
            out += std::to_string(sum);
            out += ",\"mean\":";
            out += metrics_detail::FormatFixed3(mean());
            out += ",\"p50\":";
            out += std::to_string(Quantile(0.50));
            out += ",\"p90\":";
            out += std::to_string(Quantile(0.90));
            out += ",\"p99\":";
            out += std::to_string(Quantile(0.99));
            out += ",\"p999\":";
            out += std::to_string(Quantile(0.999));
            out += "}";
            return out;
        }

    private:
        friend class Histogram;
        // 快照持有桶计数副本，Quantile 在副本上离线算，互不干扰。
        std::array<uint64_t, metrics_detail::kNumBuckets> buckets_{};
    };

    /// 取值，不清零。与并发 Record 不构成同一瞬间的切片，但内部自洽。
    Snapshot Take() const noexcept {
        std::array<uint64_t, kNumBuckets> counts{};
        for (size_t i = 0; i < kNumBuckets; ++i) {
            counts[i] = buckets_[i].load(std::memory_order_relaxed);
        }
        return BuildSnapshot(counts);
    }

    /// 取值并清零。只允许一个导出线程调用（不能与另一个 Reset 并发）；
    /// 并发 Record 的观测要么旧快照、要么下一次快照，不会永久丢失。
    Snapshot Reset() noexcept {
        std::array<uint64_t, kNumBuckets> counts{};
        for (size_t i = 0; i < kNumBuckets; ++i) {
            counts[i] = buckets_[i].exchange(0, std::memory_order_relaxed);
        }
        return BuildSnapshot(counts);
    }

private:
    static Snapshot BuildSnapshot(const std::array<uint64_t, kNumBuckets>& counts) noexcept {
        Snapshot snap;
        uint64_t total = 0;
        for (size_t i = 0; i < kNumBuckets; ++i) {
            snap.buckets_[i] = counts[i];
            total += counts[i];
        }
        snap.count = total;
        if (total == 0) {
            return snap;
        }

        bool have_min = false;
        uint64_t sum = 0;
        for (size_t i = 0; i < kNumBuckets; ++i) {
            if (snap.buckets_[i] == 0) {
                continue;
            }
            const uint64_t upper = metrics_detail::BucketUpper(i);
            if (!have_min) {
                snap.min = upper;
                have_min = true;
            }
            snap.max = upper;  // 桶下标单调递增，最后一个非空桶即最大值桶
            sum = metrics_detail::SaturatingAdd(
                sum, metrics_detail::SaturatingMul(snap.buckets_[i], upper));
        }
        snap.sum = sum;
        return snap;
    }

    // 每个桶独立原子计数；同一地址的 fetch_add 在 x64 上是单条 lock xadd。
    std::atomic<uint64_t> buckets_[kNumBuckets];
};

static_assert(std::atomic<uint64_t>::is_always_lock_free, "指标热路径要求 64 位原子操作无锁");

/// 瞬时值（可增可减）：队列深度、跟踪数、当前连接数之类。
///
/// 与 Counter 的区别只有一个：值不是单调递增的。线程安全：Set/value 任意线程；
/// Add 是 compare_exchange 循环（不加锁，但高竞争时可能重试），不要放在最热的
/// 路径上——需要累加的次数请用 Counter。
class Gauge {
public:
    Gauge() = default;

    Gauge(const Gauge&) = delete;
    Gauge& operator=(const Gauge&) = delete;

    void Set(double v) noexcept { value_.store(v, std::memory_order_relaxed); }

    /// 在当前值上增减。并发 Add 之间不丢更新（CAS 循环），但顺序不确定。
    void Add(double delta) noexcept {
        double expected = value_.load(std::memory_order_relaxed);
        while (!value_.compare_exchange_weak(expected, expected + delta, std::memory_order_relaxed,
                                             std::memory_order_relaxed)) {
        }
    }

    double value() const noexcept { return value_.load(std::memory_order_relaxed); }

private:
    std::atomic<double> value_{0.0};
};

/// 一组具名指标，便于整体导出。
///
/// 注册会分配 std::map 节点，只应在初始化阶段调用；运行期用返回的引用采集。
/// 注册与 ToJson() 之间没有加锁：约定初始化完成后不再注册，ToJson() 由单个
/// 导出线程调用。Counter()/Histogram()/Gauge() 返回的引用在 Registry 生命周期内有效。
class Registry {
public:
    /// 取（或创建）具名计数器。同一名字重复调用返回同一个对象。
    ::keel::Counter& Counter(const std::string& name) {
        return counters_.try_emplace(name).first->second;
    }

    /// 取（或创建）具名直方图。
    ::keel::Histogram& Histogram(const std::string& name) {
        return histograms_.try_emplace(name).first->second;
    }

    /// 取（或创建）具名 Gauge。
    ::keel::Gauge& Gauge(const std::string& name) {
        return gauges_.try_emplace(name).first->second;
    }

    /// {"counters":{...},"histograms":{...}}。键按字典序输出，键名做 JSON 转义。
    ///
    /// 只有**注册过 Gauge** 时才会多出 `"gauges":{...}`（非有限值输出 null）：
    /// 不用 Gauge 的应用导出与旧版逐字节一致，C ABI 的既有 JSON 契约不变。
    std::string ToJson() const {
        std::string out;
        out.reserve(256);
        out += "{\"counters\":{";
        bool first = true;
        for (const auto& entry : counters_) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            metrics_detail::AppendJsonString(out, entry.first);
            out.push_back(':');
            out += std::to_string(entry.second.value());
        }
        out += "},\"histograms\":{";
        first = true;
        for (const auto& entry : histograms_) {
            if (!first) {
                out.push_back(',');
            }
            first = false;
            metrics_detail::AppendJsonString(out, entry.first);
            out.push_back(':');
            out += entry.second.Take().ToJson();
        }
        out += "}";
        if (!gauges_.empty()) {
            out += ",\"gauges\":{";
            bool first_gauge = true;
            for (const auto& entry : gauges_) {
                if (!first_gauge) {
                    out.push_back(',');
                }
                first_gauge = false;
                metrics_detail::AppendJsonString(out, entry.first);
                out.push_back(':');
                out += metrics_detail::FormatGauge(entry.second.value());
            }
            out += "}";
        }
        out += "}";
        return out;
    }

private:
    std::map<std::string, ::keel::Counter> counters_;
    std::map<std::string, ::keel::Histogram> histograms_;
    std::map<std::string, ::keel::Gauge> gauges_;
};

}  // namespace keel
