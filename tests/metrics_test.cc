// Keel 运行期指标的测试。
//
// 覆盖三类断言：
//   1. 功能：Counter 加法/并发、Histogram 分位数单调、空直方图、Reset。
//   2. 精度：分桶误差的**上界**（不是"大约"）——单条 <= 6.25%，并用固定值
//      1000 ns 复现任务要求的 [1000, 1100] 区间。
//   3. 导出：Registry::ToJson 用测试内置的严格 JSON 解析器验证（键转义、
//      控制字符、数字格式）；另外 ./metrics_test --dump-json 可把样例打到
//      stdout，便于用 python -c "import json..." 二次验证。
//
// 末尾的 RecordCostReport 只打印单次 Record 的实测开销，不做性能断言
// （CI 机器负载不可控）；它同时验证 3000 万次记录后计数仍然精确。
//
// 退出码 0 表示全部通过。

#include "keel/metrics.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <type_traits>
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

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        auto va = (a);                                                                         \
        auto vb = (b);                                                                         \
        if (!(va == vb)) {                                                                     \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        (long long)va, (long long)vb);                                         \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

// 编译期把"固定内存"钉死：桶数组是成员数组，对象大小可预期。
static_assert(sizeof(keel::Histogram) <= 8 * 1024, "Histogram 必须是固定大小的桶数组");
static_assert(!std::is_copy_constructible<keel::Histogram>::value,
              "Histogram 含原子成员，不可拷贝");
static_assert(!std::is_copy_constructible<keel::Counter>::value, "Counter 含原子成员，不可拷贝");
static_assert(keel::Histogram::kNumBuckets == 433, "桶数变了就要重算误差上界");

// ---------------------------------------------------------------- JSON 校验

/// 严格 JSON 语法校验器（只验语法，不建 DOM）。
/// 支持对象/数组/字符串/数字/true/false/null，拒绝尾逗号、未转义控制字符、
/// 非法转义。足够证明 ToJson 的输出是合法 JSON。
class JsonParser {
public:
    explicit JsonParser(const std::string& text) : text_(text) {}

    bool Validate() {
        SkipSpace();
        if (!ParseValue()) {
            return false;
        }
        SkipSpace();
        return pos_ == text_.size();
    }

private:
    bool Consume(char expected) {
        if (pos_ < text_.size() && text_[pos_] == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    void SkipSpace() {
        while (pos_ < text_.size()) {
            const char c = text_[pos_];
            if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
                return;
            }
            ++pos_;
        }
    }

    bool ParseValue() {
        if (pos_ >= text_.size()) {
            return false;
        }
        switch (text_[pos_]) {
            case '{':
                return ParseObject();
            case '[':
                return ParseArray();
            case '"':
                return ParseString();
            case 't':
                return ParseLiteral("true");
            case 'f':
                return ParseLiteral("false");
            case 'n':
                return ParseLiteral("null");
            default:
                return ParseNumber();
        }
    }

    bool ParseLiteral(const char* literal) {
        const size_t len = std::strlen(literal);
        if (text_.compare(pos_, len, literal) != 0) {
            return false;
        }
        pos_ += len;
        return true;
    }

    bool ParseString() {
        if (!Consume('"')) {
            return false;
        }
        while (pos_ < text_.size()) {
            const unsigned char c = static_cast<unsigned char>(text_[pos_++]);
            if (c == '"') {
                return true;
            }
            if (c < 0x20) {
                return false;  // 控制字符必须转义
            }
            if (c == '\\') {
                if (pos_ >= text_.size()) {
                    return false;
                }
                const char escaped = text_[pos_++];
                if (escaped == 'u') {
                    for (int i = 0; i < 4; ++i) {
                        if (pos_ >= text_.size() || !IsHex(text_[pos_++])) {
                            return false;
                        }
                    }
                } else if (escaped != '"' && escaped != '\\' && escaped != '/' && escaped != 'b' &&
                           escaped != 'f' && escaped != 'n' && escaped != 'r' && escaped != 't') {
                    return false;
                }
            }
        }
        return false;
    }

    static bool IsDigit(char c) { return c >= '0' && c <= '9'; }

    static bool IsHex(char c) {
        return IsDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
    }

    bool ParseNumber() {
        Consume('-');
        if (pos_ >= text_.size()) {
            return false;
        }
        if (text_[pos_] == '0') {
            ++pos_;
        } else if (text_[pos_] >= '1' && text_[pos_] <= '9') {
            ++pos_;
            while (pos_ < text_.size() && IsDigit(text_[pos_])) {
                ++pos_;
            }
        } else {
            return false;
        }
        if (Consume('.')) {
            if (pos_ >= text_.size() || !IsDigit(text_[pos_])) {
                return false;
            }
            while (pos_ < text_.size() && IsDigit(text_[pos_])) {
                ++pos_;
            }
        }
        if (pos_ < text_.size() && (text_[pos_] == 'e' || text_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < text_.size() && (text_[pos_] == '+' || text_[pos_] == '-')) {
                ++pos_;
            }
            if (pos_ >= text_.size() || !IsDigit(text_[pos_])) {
                return false;
            }
            while (pos_ < text_.size() && IsDigit(text_[pos_])) {
                ++pos_;
            }
        }
        return true;
    }

    bool ParseObject() {
        if (!Consume('{')) {
            return false;
        }
        SkipSpace();
        if (Consume('}')) {
            return true;
        }
        while (true) {
            SkipSpace();
            if (!ParseString()) {
                return false;
            }
            SkipSpace();
            if (!Consume(':')) {
                return false;
            }
            SkipSpace();
            if (!ParseValue()) {
                return false;
            }
            SkipSpace();
            if (Consume('}')) {
                return true;
            }
            if (!Consume(',')) {
                return false;
            }
        }
    }

    bool ParseArray() {
        if (!Consume('[')) {
            return false;
        }
        SkipSpace();
        if (Consume(']')) {
            return true;
        }
        while (true) {
            SkipSpace();
            if (!ParseValue()) {
                return false;
            }
            SkipSpace();
            if (Consume(']')) {
                return true;
            }
            if (!Consume(',')) {
                return false;
            }
        }
    }

    const std::string& text_;
    size_t pos_ = 0;
};

bool JsonValid(const std::string& text) {
    JsonParser parser(text);
    return parser.Validate();
}

// ---------------------------------------------------------------- Counter

void CounterBasic() {
    keel::Counter counter;
    CHECK_EQ(counter.value(), 0ull);
    counter.Add();
    CHECK_EQ(counter.value(), 1ull);
    counter.Add(41);
    CHECK_EQ(counter.value(), 42ull);
    counter.Add(0);
    CHECK_EQ(counter.value(), 42ull);
}

void CounterConcurrent() {
    constexpr int kThreads = 4;
    constexpr uint64_t kPerThread = 25000;
    keel::Counter counter;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&counter, kPerThread]() {
            for (uint64_t i = 0; i < kPerThread; ++i) {
                counter.Add();
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    CHECK_EQ(counter.value(), kThreads * kPerThread);
}

// ---------------------------------------------------------------- Histogram

void HistogramMonotonicity() {
    keel::Histogram hist;
    for (uint64_t v = 1; v <= 10000; ++v) {
        hist.Record(v);
    }
    const auto snap = hist.Take();
    CHECK_EQ(snap.count, 10000ull);
    CHECK(snap.Quantile(0.5) <= snap.Quantile(0.9));
    CHECK(snap.Quantile(0.9) <= snap.Quantile(0.99));
    CHECK(snap.Quantile(0.99) <= snap.max);
    CHECK_EQ(snap.Quantile(0.0), snap.min);
    CHECK_EQ(snap.Quantile(1.0), snap.max);
    CHECK(snap.min >= 1);
    CHECK(snap.max >= 10000);  // 上界估计，不可能小于真实最大值

    // 0..1 全程扫描都必须单调（不只是三个点）。
    uint64_t previous = snap.Quantile(0.0);
    for (int i = 1; i <= 1000; ++i) {
        const uint64_t current = snap.Quantile(static_cast<double>(i) / 1000.0);
        CHECK(current >= previous);
        previous = current;
    }
    CHECK_EQ(previous, snap.max);
    std::printf("  INFO 1..10000ns p50=%llu p90=%llu p99=%llu max=%llu\n",
                static_cast<unsigned long long>(snap.Quantile(0.5)),
                static_cast<unsigned long long>(snap.Quantile(0.9)),
                static_cast<unsigned long long>(snap.Quantile(0.99)),
                static_cast<unsigned long long>(snap.max));
}

void HistogramPrecision() {
    // 覆盖 0 值桶、精确低值区、各个 2 的幂分段边界和 1e9 附近。
    const uint64_t values[] = {1, 2, 15, 16, 17, 100, 1000, 4096, 12345, 999999, 1000000000};
    constexpr uint64_t kSamples = 1000;
    for (uint64_t v : values) {
        keel::Histogram hist;
        for (uint64_t i = 0; i < kSamples; ++i) {
            hist.Record(v);
        }
        const auto snap = hist.Take();
        const uint64_t q = snap.Quantile(0.5);
        // 理论上界：v + v/16；+1 吸收整数除法与精确低值区的边界。
        const uint64_t limit = v + v / 16 + 1;
        CHECK_EQ(snap.count, kSamples);
        CHECK(q >= v);
        CHECK(q <= limit);
        CHECK(snap.min >= v);
        CHECK(snap.min <= limit);
        CHECK(snap.max >= v);
        CHECK(snap.max <= limit);
        CHECK(snap.sum >= v * kSamples);
        CHECK(snap.sum <= limit * kSamples);
        CHECK(snap.mean() >= static_cast<double>(v));
        CHECK(snap.mean() <= static_cast<double>(limit));
    }

    // 任务要求的定点用例：全 1000 ns，q50 必须落在 [1000, 1000*1.1]。
    keel::Histogram fixed;
    for (int i = 0; i < 1000; ++i) {
        fixed.Record(1000);
    }
    const auto snap = fixed.Take();
    CHECK(snap.Quantile(0.5) >= 1000);
    CHECK(snap.Quantile(0.5) <= 1100);
    std::printf("  INFO all-1000ns p50=%llu (true=1000, overestimate=%.2f%%)\n",
                static_cast<unsigned long long>(snap.Quantile(0.5)),
                (static_cast<double>(snap.Quantile(0.5)) - 1000.0) / 10.0);
}

void HistogramEmpty() {
    keel::Histogram hist;
    const auto snap = hist.Take();
    CHECK_EQ(snap.count, 0ull);
    CHECK_EQ(snap.min, 0ull);
    CHECK_EQ(snap.max, 0ull);
    CHECK_EQ(snap.sum, 0ull);
    CHECK(snap.mean() == 0.0);

    const double quantiles[] = {
        -1.0, 0.0, 0.5, 0.99, 1.0, 2.0, std::numeric_limits<double>::quiet_NaN()};
    for (double q : quantiles) {
        CHECK_EQ(snap.Quantile(q), 0ull);
    }
    CHECK(JsonValid(snap.ToJson()));

    const auto cleared = hist.Reset();
    CHECK_EQ(cleared.count, 0ull);
    CHECK_EQ(cleared.Quantile(0.5), 0ull);
    CHECK(JsonValid(cleared.ToJson()));
}

/// 非均匀分布下的误差上界：逐分位数与真实最近秩比较，报告值必须是真值的
/// 上界，且高估不超过一档（<= 1/16）。样本里特意放入每个 2 的幂（桶下边界），
/// 那是相对误差最大的位置。
void HistogramErrorBoundMixed() {
    constexpr uint64_t kSamples = 20000;
    keel::Histogram hist;
    std::vector<uint64_t> samples;
    samples.reserve(static_cast<size_t>(kSamples) + 32);
    uint64_t state = 0x9E3779B97F4A7C15ull;
    for (uint64_t i = 0; i < kSamples; ++i) {
        state = state * 6364136223846793005ull + 1442695040888963407ull;
        const uint64_t value = state % 1000000000ull + 1;
        samples.push_back(value);
        hist.Record(value);
    }
    for (unsigned e = 4; e <= 29; ++e) {
        const uint64_t value = uint64_t{1} << e;
        samples.push_back(value);
        hist.Record(value);
    }
    std::sort(samples.begin(), samples.end());

    const auto snap = hist.Take();
    CHECK_EQ(snap.count, samples.size());
    const double quantiles[] = {0.0, 0.25, 0.5, 0.9, 0.99, 0.999, 1.0};
    for (double q : quantiles) {
        const double raw = q * static_cast<double>(snap.count);
        uint64_t target = static_cast<uint64_t>(raw);
        if (static_cast<double>(target) < raw) {
            ++target;
        }
        if (target == 0) {
            target = 1;
        }
        if (target > snap.count) {
            target = snap.count;
        }
        const uint64_t truth = samples[static_cast<size_t>(target - 1)];
        const uint64_t reported = snap.Quantile(q);
        CHECK(reported >= truth);
        CHECK(reported <= truth + truth / 16 + 1);
    }
}

void HistogramReset() {
    keel::Histogram hist;
    hist.Record(1000);
    hist.Record(2000);
    hist.Record(3000);
    const auto before = hist.Take();
    CHECK_EQ(before.count, 3ull);

    const auto cleared = hist.Reset();
    CHECK_EQ(cleared.count, before.count);
    CHECK_EQ(cleared.min, before.min);
    CHECK_EQ(cleared.max, before.max);
    CHECK_EQ(cleared.sum, before.sum);
    CHECK_EQ(cleared.Quantile(0.99), before.Quantile(0.99));

    const auto empty = hist.Take();
    CHECK_EQ(empty.count, 0ull);
    CHECK_EQ(empty.sum, 0ull);
    CHECK_EQ(empty.Quantile(0.5), 0ull);

    hist.Record(500);
    const auto after = hist.Take();
    CHECK_EQ(after.count, 1ull);
    CHECK(after.Quantile(0.5) >= 500);
    CHECK(after.Quantile(0.5) <= 500 + 500 / 16 + 1);
}

void HistogramConcurrent() {
    constexpr int kThreads = 4;
    constexpr uint64_t kPerThread = 25000;
    keel::Histogram hist;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&hist, t, kPerThread]() {
            for (uint64_t i = 0; i < kPerThread; ++i) {
                hist.Record(static_cast<uint64_t>(t) * 1000 + i % 1000 + 1);
            }
        });
    }
    for (auto& thread : threads) {
        thread.join();
    }
    const auto snap = hist.Take();
    CHECK_EQ(snap.count, kThreads * kPerThread);
    CHECK(snap.sum > 0);
    CHECK(snap.Quantile(0.99) <= snap.max);
}

// ---------------------------------------------------------------- 导出

void RegistryJson() {
    keel::Registry registry;
    keel::Counter& requests = registry.Counter("requests");
    keel::Counter& requests_again = registry.Counter("requests");
    CHECK(&requests == &requests_again);
    requests.Add(42);
    CHECK_EQ(requests_again.value(), 42ull);
    registry.Counter("frames.dropped").Add(7);
    registry.Counter("weird\"key\\with\nnewline\tand\ttab\x01").Add(1);
    registry.Counter("链路.延迟").Add(2);

    keel::Histogram& latency = registry.Histogram("latency.ns");
    for (int i = 0; i < 1000; ++i) {
        latency.Record(static_cast<uint64_t>(i) + 1);
    }
    latency.Record(0);
    registry.Histogram("empty");

    keel::Gauge& depth = registry.Gauge("queue.depth");
    depth.Set(3.5);
    depth.Add(-0.5);  // 3.0：Gauge 允许负增量，Counter 不允许
    CHECK(depth.value() == 3.0);

    const std::string json = registry.ToJson();
    CHECK(JsonValid(json));
    CHECK(json.find("\"counters\"") != std::string::npos);
    CHECK(json.find("\"histograms\"") != std::string::npos);
    CHECK(json.find("\"gauges\"") != std::string::npos);
    CHECK(json.find("\"queue.depth\":3.000") != std::string::npos);
    CHECK(json.find("\"requests\":42") != std::string::npos);
    CHECK(json.find("\"frames.dropped\":7") != std::string::npos);
    CHECK(json.find("\\u0001") != std::string::npos);  // 控制字符必须转义
    CHECK(json.find("\\n") != std::string::npos);
    CHECK(json.find("\\t") != std::string::npos);
    CHECK(json.find("\\\"") != std::string::npos);
    CHECK(json.find("\\\\") != std::string::npos);
    CHECK(json.find("\"latency.ns\":{\"count\":1001") != std::string::npos);
    CHECK(json.find("\"empty\":{\"count\":0") != std::string::npos);

    // Snapshot 自己也是合法 JSON 对象。
    CHECK(JsonValid(latency.Take().ToJson()));

    keel::Registry empty_registry;
    // 没注册过 Gauge：导出与旧版逐字节一致（C ABI 的既有 JSON 契约不变）。
    CHECK(empty_registry.ToJson() == std::string("{\"counters\":{},\"histograms\":{}}"));
    std::printf("  INFO registry json bytes=%llu\n", static_cast<unsigned long long>(json.size()));
}

// ---------------------------------------------------------------- 极端值

void HistogramExtremes() {
    keel::Histogram only_zero;
    only_zero.Record(0);
    const auto zero = only_zero.Take();
    CHECK_EQ(zero.count, 1ull);
    CHECK_EQ(zero.min, 0ull);
    CHECK_EQ(zero.max, 0ull);
    CHECK_EQ(zero.sum, 0ull);
    CHECK(zero.mean() == 0.0);
    CHECK_EQ(zero.Quantile(0.0), 0ull);
    CHECK_EQ(zero.Quantile(0.5), 0ull);
    CHECK_EQ(zero.Quantile(1.0), 0ull);
    CHECK(JsonValid(zero.ToJson()));

    keel::Histogram hist;
    hist.Record(0);
    hist.Record(1);
    hist.Record(999999999);
    hist.Record(1000000000);                      // 仍在 [2^29, 2^30) 的规则区
    hist.Record(static_cast<uint64_t>(1) << 30);  // 饱和桶
    hist.Record(std::numeric_limits<uint64_t>::max() - 1);
    hist.Record(std::numeric_limits<uint64_t>::max());
    const auto snap = hist.Take();
    CHECK_EQ(snap.count, 7ull);
    CHECK_EQ(snap.min, 0ull);
    CHECK_EQ(snap.max, std::numeric_limits<uint64_t>::max());
    CHECK_EQ(snap.sum, std::numeric_limits<uint64_t>::max());  // 饱和，不回绕
    CHECK_EQ(snap.Quantile(0.0), 0ull);
    CHECK_EQ(snap.Quantile(1.0), std::numeric_limits<uint64_t>::max());
    CHECK(JsonValid(snap.ToJson()));

    keel::Histogram huge;
    huge.Record(std::numeric_limits<uint64_t>::max());
    const auto huge_snap = huge.Take();
    CHECK_EQ(huge_snap.count, 1ull);
    CHECK_EQ(huge_snap.Quantile(0.5), std::numeric_limits<uint64_t>::max());
    CHECK(huge_snap.mean() > 1.0e18);
    CHECK(JsonValid(huge_snap.ToJson()));

    keel::Histogram near_top;
    near_top.Record(keel::Histogram::kMaxValue - 1);
    const auto near_snap = near_top.Take();
    CHECK_EQ(near_snap.count, 1ull);
    CHECK(near_snap.Quantile(0.5) >= keel::Histogram::kMaxValue - 1);
    CHECK(near_snap.Quantile(0.5) <= keel::Histogram::kMaxValue);
}

// ---------------------------------------------------------------- 开销实测

void RecordCostReport() {
    constexpr uint64_t kOps = 10000000;
    constexpr int kRounds = 3;
    constexpr uint64_t kWarmup = 100000;

    keel::Histogram hist;
    for (uint64_t i = 0; i < kWarmup; ++i) {
        hist.Record((i & 0xFFFF) + 1);
    }
    double best_hist = 1.0e100;
    for (int round = 0; round < kRounds; ++round) {
        const auto t0 = std::chrono::steady_clock::now();
        for (uint64_t i = 0; i < kOps; ++i) {
            hist.Record((i & 0xFFFF) + 1);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double per_op =
            static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
            static_cast<double>(kOps);
        if (per_op < best_hist) {
            best_hist = per_op;
        }
    }
    CHECK_EQ(hist.Take().count, kWarmup + kRounds * kOps);

    // 对照基线：同一循环里只有一次裸 relaxed fetch_add。
    std::atomic<uint64_t> raw{0};
    double best_raw = 1.0e100;
    for (int round = 0; round < kRounds; ++round) {
        const auto t0 = std::chrono::steady_clock::now();
        for (uint64_t i = 0; i < kOps; ++i) {
            raw.fetch_add(1, std::memory_order_relaxed);
        }
        const auto t1 = std::chrono::steady_clock::now();
        const double per_op =
            static_cast<double>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(t1 - t0).count()) /
            static_cast<double>(kOps);
        if (per_op < best_raw) {
            best_raw = per_op;
        }
    }
    CHECK_EQ(raw.load(), static_cast<uint64_t>(kRounds) * kOps);

    std::printf("  INFO Record: %.2f ns/op (Histogram, single thread, best of %d)\n", best_hist,
                kRounds);
    std::printf("  INFO baseline: %.2f ns/op (bare atomic fetch_add), sizeof(Histogram)=%llu B\n",
                best_raw, static_cast<unsigned long long>(sizeof(keel::Histogram)));
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::string(argv[1]) == "--dump-json") {
        keel::Registry registry;
        registry.Counter("requests").Add(42);
        registry.Counter("frames.dropped").Add(3);
        registry.Counter("weird\"key\\with\nnewline\tand\x01").Add(1);
        keel::Histogram& latency = registry.Histogram("链路.延迟 ns");
        for (int i = 0; i < 1000; ++i) {
            latency.Record(static_cast<uint64_t>(i) * 10 + 1);
        }
        latency.Record(0);
        std::printf("%s\n", registry.ToJson().c_str());
        return 0;
    }

    struct {
        const char* name;
        void (*fn)();
    } cases[] = {
        {"CounterBasic", CounterBasic},
        {"CounterConcurrent", CounterConcurrent},
        {"HistogramMonotonicity", HistogramMonotonicity},
        {"HistogramPrecision", HistogramPrecision},
        {"HistogramEmpty", HistogramEmpty},
        {"HistogramErrorBoundMixed", HistogramErrorBoundMixed},
        {"HistogramReset", HistogramReset},
        {"HistogramConcurrent", HistogramConcurrent},
        {"RegistryJson", RegistryJson},
        {"HistogramExtremes", HistogramExtremes},
        {"RecordCostReport", RecordCostReport},
    };

    int passed = 0;
    for (const auto& c : cases) {
        const int before = g_failures;
        c.fn();
        if (g_failures == before) {
            std::printf("ok    %s\n", c.name);
            ++passed;
        } else {
            std::printf("FAIL  %s\n", c.name);
        }
    }

    std::printf("\n%d/%zu passed, %d failure(s)\n", passed, sizeof(cases) / sizeof(cases[0]),
                g_failures);
    return g_failures == 0 ? 0 : 1;
}
