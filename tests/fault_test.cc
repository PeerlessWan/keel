// Keel 故障注入框架的测试。
//
// 覆盖（对应 docs/14-test-matrix.md §4 的注入要求与 docs/10-verification.md §3）：
//   1. Rng：同 seed 同序列、seed=0 不退化、NextDouble ∈ [0,1) 且分布均匀
//   2. 端到端确定性：同 seed 跑两遍，Stats 与每帧输出字节完全一致；换 seed 结果不同
//   3. kDropFrame p=0.5 × 10000 -> dropped ∈ [4500, 5500]
//   4. kCorruptPayload：只改一位、位置精确、未命中帧零改动、计数准确、越界不注入
//   5. kPublishFail p=1.0 -> 全部失败且不改缓冲区
//   6. kDelayNs 100 µs × 100 -> 总耗时 >= 9 ms，delayed / delayed_ns 准确
//   7. kReorder：扣留 param 纳秒（同样测 >= 9 ms）
//   8. 账本：每次调用 total == 各分类之和（每帧恰好一个结局）
//   9. 组合优先级：specs 顺序即优先级，第一命中者决定结局；串联两个 Injector 可同帧叠加
//  10. Preset：drop10 / corrupt5 / reorder1 / corrupt@17 / delay100us 解析正确；
//      未知名字抛 std::invalid_argument（选抛错而不是空表，见 header 注释）
//  11. 空 spec 与 p=0：零副作用
//  12. kDuplicateFrame：只做标记与计数，缓冲区不变
//  13. 调用方违约（len == nullptr）：显式 failed，不解引用空指针
//  14. 构造期校验：probability 越界 / NaN 抛 std::invalid_argument
//
// 与仓库其他测试一致：不用 gtest，CHECK 计数 + main 返回退出码。

#include "keel/fault.h"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <stdexcept>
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
        const long long value_a = static_cast<long long>(a);                                   \
        const long long value_b = static_cast<long long>(b);                                   \
        if (value_a != value_b) {                                                              \
            std::printf("  FAIL %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        value_a, value_b);                                                     \
            ++g_failures;                                                                      \
        }                                                                                      \
    } while (0)

#define CHECK_NEAR(actual, expected, tol)                                                        \
    do {                                                                                         \
        const double near_a = static_cast<double>(actual);                                       \
        const double near_b = static_cast<double>(expected);                                     \
        if (std::fabs(near_a - near_b) > static_cast<double>(tol)) {                             \
            std::printf("  FAIL %s:%d  %s ≈ %s (%.17g vs %.17g)\n", __FILE__, __LINE__, #actual, \
                        #expected, near_a, near_b);                                              \
            ++g_failures;                                                                        \
        }                                                                                        \
    } while (0)

#define CHECK_THROWS_INVALID_ARGUMENT(expr)                                                       \
    do {                                                                                          \
        bool threw_ = false;                                                                      \
        try {                                                                                     \
            (void)(expr);                                                                         \
        } catch (const std::invalid_argument&) {                                                  \
            threw_ = true;                                                                        \
        }                                                                                         \
        if (!threw_) {                                                                            \
            std::printf("  FAIL %s:%d  expected std::invalid_argument: %s\n", __FILE__, __LINE__, \
                        #expr);                                                                   \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

using keel::fault::FaultKind;
using keel::fault::FaultSpec;
using keel::fault::Injector;
using keel::fault::Outcome;
using keel::fault::Preset;
using keel::fault::Rng;

constexpr size_t kPayload = 64;

/// 确定性的帧内容：不用随机数生成器，保证跨进程/跨次运行逐字节一致。
void FillPattern(std::vector<uint8_t>* buf, uint64_t frame) {
    for (size_t i = 0; i < buf->size(); ++i) {
        (*buf)[i] = static_cast<uint8_t>((frame * 131u + i * 37u + 11u) & 0xFFu);
    }
}

/// FNV-1a：把"每帧输出字节"压成一个可比较的哈希，避免存全部帧。
uint64_t Hash(const uint8_t* data, size_t len) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < len; ++i) {
        h ^= data[i];
        h *= 1099511628211ull;
    }
    return h;
}

/// 账本不平就是统计不可信，任何用例结束时都该过一遍。
void CheckAccounted(const Injector::Stats& s) {
    if (s.total != s.Accounted()) {
        std::printf("  FAIL 账本不平: total=%llu accounted=%llu\n",
                    static_cast<unsigned long long>(s.total),
                    static_cast<unsigned long long>(s.Accounted()));
        ++g_failures;
    }
}

void CheckStatsEqual(const Injector::Stats& a, const Injector::Stats& b) {
    CHECK_EQ(a.total, b.total);
    CHECK_EQ(a.dropped, b.dropped);
    CHECK_EQ(a.duplicated, b.duplicated);
    CHECK_EQ(a.reordered, b.reordered);
    CHECK_EQ(a.corrupted, b.corrupted);
    CHECK_EQ(a.failed, b.failed);
    CHECK_EQ(a.delayed, b.delayed);
    CHECK_EQ(a.passed, b.passed);
    CHECK_EQ(a.delayed_ns, b.delayed_ns);
}

// [1] 随机源本身：这是"可复现"的根，先把它钉死。
void TestRng() {
    std::printf("[1] Rng：同 seed 同序列 / seed=0 不退化 / NextDouble ∈ [0,1)\n");

    Rng a(42);
    Rng b(42);
    Rng c(43);
    bool same = true;
    bool differs = false;
    for (int i = 0; i < 1000; ++i) {
        const uint64_t x = a.Next();
        const uint64_t y = b.Next();
        if (x != y) {
            same = false;
        }
        if (x != c.Next()) {
            differs = true;
        }
    }
    CHECK(same);
    CHECK(differs);

    // 黄金序列：钉住算法本身，而不只是"同进程两次一致"。故障序列的可复现
    // 依赖的是跨平台逐位一致；换随机源、改位移量或位宽都会先在这里红。
    const uint64_t golden[] = {0x56ce4ab7719ba3a0ull, 0xc841eb53ebbb2ddaull, 0xca466be0c9980276ull};
    Rng pinned(42);
    for (const uint64_t want : golden) {
        const uint64_t got = pinned.Next();
        if (got != want) {
            std::printf("  FAIL 黄金序列不匹配: got %016llx want %016llx\n",
                        static_cast<unsigned long long>(got),
                        static_cast<unsigned long long>(want));
            ++g_failures;
        }
    }

    // 全零是 xorshift 的不动点：seed=0 必须被替换，否则 Next() 恒为 0。
    Rng zero_seed(0);
    uint64_t any = 0;
    for (int i = 0; i < 100; ++i) {
        any |= zero_seed.Next();
    }
    CHECK(any != 0);

    Rng d(7);
    double min = 1.0;
    double max = 0.0;
    double sum = 0.0;
    uint64_t outside = 0;
    for (int i = 0; i < 100000; ++i) {
        const double v = d.NextDouble();
        if (!(v >= 0.0 && v < 1.0)) {
            ++outside;
        }
        min = v < min ? v : min;
        max = v > max ? v : max;
        sum += v;
    }
    std::printf("       min=%.6f max=%.6f mean=%.6f\n", min, max, sum / 100000.0);
    CHECK_EQ(outside, 0);
    CHECK(min < 0.001);
    CHECK(max > 0.999);
    CHECK_NEAR(sum / 100000.0, 0.5, 0.01);
}

/// 一次脚本化运行的结果，用于两次运行逐项比对。
struct RunResult {
    Injector::Stats stats;
    std::vector<uint64_t> hashes;
    std::vector<size_t> lens;
    std::vector<uint8_t> allowed;  // 1 = 允许发布
};

/// 固定故障列表 + 固定帧序列；seed 是唯一变量。
RunResult RunScript(uint64_t seed) {
    const std::vector<FaultSpec> specs = {
        {FaultKind::kDropFrame, 0.20, 0},
        {FaultKind::kCorruptPayload, 0.30, 17},
        {FaultKind::kDuplicateFrame, 0.10, 0},
        {FaultKind::kReorder, 0.05, 20 * 1000},   // 20 µs 扣留
        {FaultKind::kDelayNs, 0.02, 100 * 1000},  // 100 µs
    };
    Injector inj(specs, seed);

    RunResult out;
    for (uint64_t frame = 0; frame < 2000; ++frame) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, frame);
        size_t len = buf.size();
        const bool ok = inj.BeforePublish(buf.data(), &len);
        out.allowed.push_back(ok ? 1 : 0);
        out.lens.push_back(len);
        out.hashes.push_back(Hash(buf.data(), len));
    }
    out.stats = inj.stats();
    return out;
}

// [2] 端到端确定性：同 seed 跑两遍，统计与每一帧的输出字节必须一模一样。
void TestDeterminism() {
    std::printf("[2] 端到端确定性：同 seed 两次运行的 Stats 与输出字节\n");

    const RunResult first = RunScript(1234567);
    const RunResult second = RunScript(1234567);
    const RunResult other = RunScript(7654321);

    CheckStatsEqual(first.stats, second.stats);
    CHECK(first.hashes == second.hashes);
    CHECK(first.lens == second.lens);
    CHECK(first.allowed == second.allowed);

    // 换 seed 必须真的改变序列（否则随机源等于没接上）。
    CHECK(first.hashes != other.hashes);
    CheckAccounted(first.stats);

    std::printf(
        "       total=%llu dropped=%llu corrupted=%llu duplicated=%llu reordered=%llu "
        "delayed=%llu failed=%llu passed=%llu\n",
        static_cast<unsigned long long>(first.stats.total),
        static_cast<unsigned long long>(first.stats.dropped),
        static_cast<unsigned long long>(first.stats.corrupted),
        static_cast<unsigned long long>(first.stats.duplicated),
        static_cast<unsigned long long>(first.stats.reordered),
        static_cast<unsigned long long>(first.stats.delayed),
        static_cast<unsigned long long>(first.stats.failed),
        static_cast<unsigned long long>(first.stats.passed));
    std::printf("       同 seed 两次哈希链相同 = %s\n",
                first.hashes == second.hashes ? "是" : "否");
}

// [3] 丢帧比例：p=0.5 × 10000 次，落在 [4500, 5500]（约 ±10σ，不会偶发红）。
void TestDropRate() {
    std::printf("[3] kDropFrame p=0.5 × 10000\n");

    constexpr int kTrials = 10000;
    Injector inj({FaultSpec{FaultKind::kDropFrame, 0.5, 0}}, 20250601);

    uint64_t published = 0;
    uint64_t touched = 0;
    uint64_t len_changed = 0;
    for (int i = 0; i < kTrials; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        const std::vector<uint8_t> before = buf;
        size_t len = buf.size();
        if (inj.BeforePublish(buf.data(), &len)) {
            ++published;
        }
        if (buf != before) {
            ++touched;
        }
        if (len != buf.size()) {
            ++len_changed;
        }
    }

    const Injector::Stats& s = inj.stats();
    const double rate = static_cast<double>(s.dropped) * 100.0 / static_cast<double>(kTrials);
    std::printf("       dropped=%llu published=%llu (%.2f%%), 偏差 %+.2f 个百分点\n",
                static_cast<unsigned long long>(s.dropped),
                static_cast<unsigned long long>(published), rate, rate - 50.0);

    CHECK_EQ(s.total, kTrials);
    CHECK(s.dropped >= 4500 && s.dropped <= 5500);
    CHECK_EQ(s.dropped + s.passed, kTrials);
    CHECK_EQ(s.corrupted, 0);
    CHECK_EQ(s.failed, 0);
    CHECK_EQ(s.delayed_ns, 0);
    CHECK_EQ(touched, 0);      // 丢弃不改字节
    CHECK_EQ(len_changed, 0);  // 也不改长度
    CheckAccounted(s);
}

// [4] 位翻转：只改一位、位置精确、未命中帧零改动、越界不注入。
void TestCorruptPayload() {
    std::printf("[4] kCorruptPayload：只翻一位，未命中帧字节不变\n");

    constexpr uint64_t kBit = 17;  // 第 2 字节（0 基）的 bit 1，掩码 0x02
    constexpr int kTrials = 4000;

    Injector inj({FaultSpec{FaultKind::kCorruptPayload, 0.25, kBit}}, 424242);
    uint64_t hits = 0;
    uint64_t misses = 0;
    uint64_t bad_hit = 0;   // 命中但改动不是"恰好一位、位置正确"
    uint64_t bad_miss = 0;  // 未命中但字节/长度被动了

    for (int i = 0; i < kTrials; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        const std::vector<uint8_t> before = buf;
        size_t len = buf.size();
        const bool ok = inj.BeforePublish(buf.data(), &len);
        const bool corrupted = inj.last_outcome() == Outcome::kCorrupted;

        if (corrupted) {
            ++hits;
            size_t diffs = 0;
            size_t diff_index = 0;
            uint8_t delta = 0;
            for (size_t j = 0; j < kPayload; ++j) {
                if (buf[j] != before[j]) {
                    ++diffs;
                    diff_index = j;
                    delta = static_cast<uint8_t>(buf[j] ^ before[j]);
                }
            }
            const uint8_t want_delta = static_cast<uint8_t>(1u << (kBit % 8));
            if (!ok || diffs != 1 || diff_index != kBit / 8 || delta != want_delta ||
                len != kPayload) {
                ++bad_hit;
            }
        } else {
            ++misses;
            if (!ok || buf != before || len != kPayload) {
                ++bad_miss;
            }
        }
    }

    const Injector::Stats& s = inj.stats();
    const double rate = static_cast<double>(s.corrupted) * 100.0 / static_cast<double>(kTrials);
    std::printf("       corrupted=%llu (%.2f%%), passed=%llu, 期望 25%%\n",
                static_cast<unsigned long long>(s.corrupted), rate,
                static_cast<unsigned long long>(s.passed));

    CHECK_EQ(bad_hit, 0);
    CHECK_EQ(bad_miss, 0);
    CHECK_EQ(hits, s.corrupted);
    CHECK_EQ(hits + misses, kTrials);
    CHECK(s.corrupted >= 800 && s.corrupted <= 1200);  // 25% ± 5%（约 ±7σ）
    CHECK_EQ(s.dropped, 0);
    CheckAccounted(s);

    // 精确位置：p=1.0 时逐位核对（含跨字节边界 7/8、末字节 63）。
    const uint64_t bits[] = {0, 7, 8, 15, 63};
    for (const uint64_t bit : bits) {
        Injector exact({FaultSpec{FaultKind::kCorruptPayload, 1.0, bit}}, 0);
        std::vector<uint8_t> buf(kPayload, 0x5A);
        const std::vector<uint8_t> before = buf;
        size_t len = buf.size();
        CHECK(exact.BeforePublish(buf.data(), &len));
        CHECK_EQ(exact.last_outcome(), Outcome::kCorrupted);
        CHECK_EQ(len, kPayload);
        size_t diffs = 0;
        for (size_t j = 0; j < kPayload; ++j) {
            const uint8_t want =
                (j == bit / 8) ? static_cast<uint8_t>(before[j] ^ (1u << (bit % 8))) : before[j];
            if (buf[j] != want) {
                ++diffs;
            }
        }
        CHECK_EQ(diffs, 0);
    }

    // bit 超出载荷（64 B = 512 bit）：不注入、不计数、不改字节。
    Injector out_of_range({FaultSpec{FaultKind::kCorruptPayload, 1.0, 512}}, 7);
    std::vector<uint8_t> buf(kPayload, 0x33);
    const std::vector<uint8_t> before = buf;
    size_t len = buf.size();
    CHECK(out_of_range.BeforePublish(buf.data(), &len));
    CHECK_EQ(out_of_range.last_outcome(), Outcome::kPassed);
    CHECK_EQ(out_of_range.stats().corrupted, 0);
    CHECK_EQ(out_of_range.stats().passed, 1);
    CHECK(buf == before);

    // 空载荷 / 空指针：没有可翻的位，按未命中处理。
    Injector empty_frame({FaultSpec{FaultKind::kCorruptPayload, 1.0, 0}}, 8);
    size_t zero_len = 0;
    CHECK(empty_frame.BeforePublish(buf.data(), &zero_len));
    CHECK_EQ(empty_frame.stats().passed, 1);
    size_t some_len = kPayload;
    CHECK(empty_frame.BeforePublish(nullptr, &some_len));
    CHECK_EQ(empty_frame.stats().passed, 2);
    CheckAccounted(empty_frame.stats());
}

// [5] 发布失败 p=1.0：全部失败，且不改缓冲区。
void TestPublishFail() {
    std::printf("[5] kPublishFail p=1.0 × 1000\n");

    constexpr int kTrials = 1000;
    Injector inj({FaultSpec{FaultKind::kPublishFail, 1.0, 0}}, 5150);
    uint64_t allowed = 0;
    uint64_t touched = 0;
    for (int i = 0; i < kTrials; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        const std::vector<uint8_t> before = buf;
        size_t len = buf.size();
        if (inj.BeforePublish(buf.data(), &len)) {
            ++allowed;
        }
        if (buf != before || len != buf.size()) {
            ++touched;
        }
        if (inj.last_outcome() != Outcome::kFailed) {
            ++touched;
        }
    }

    const Injector::Stats& s = inj.stats();
    std::printf("       failed=%llu allowed=%llu\n", static_cast<unsigned long long>(s.failed),
                static_cast<unsigned long long>(allowed));
    CHECK_EQ(allowed, 0);
    CHECK_EQ(s.failed, kTrials);
    CHECK_EQ(s.total, kTrials);
    CHECK_EQ(s.passed, 0);
    CHECK_EQ(s.dropped, 0);
    CHECK_EQ(touched, 0);
    CheckAccounted(s);
}

// [6] 延迟：100 µs × 100 次，总耗时 >= 9 ms，且统计与请求时长一致。
void TestDelayNs() {
    std::printf("[6] kDelayNs 100 µs × 100\n");

    constexpr uint64_t kDelayNs = 100 * 1000;
    constexpr int kTrials = 100;
    Injector inj({FaultSpec{FaultKind::kDelayNs, 1.0, kDelayNs}}, 1000);

    std::vector<uint8_t> buf(kPayload);
    FillPattern(&buf, 0);
    const std::vector<uint8_t> before = buf;

    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kTrials; ++i) {
        size_t len = buf.size();
        CHECK(inj.BeforePublish(buf.data(), &len));
        CHECK_EQ(len, kPayload);
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();

    const Injector::Stats& s = inj.stats();
    const double elapsed_ms = static_cast<double>(elapsed) / 1e6;
    std::printf("       elapsed=%.3f ms（下界 10.000 ms，判据 >= 9 ms）\n", elapsed_ms);

    CHECK(elapsed >= 9 * 1000 * 1000);
    CHECK_EQ(s.delayed, kTrials);
    CHECK_EQ(s.delayed_ns, kDelayNs * kTrials);
    CHECK_EQ(s.total, kTrials);
    CHECK(buf == before);
    CheckAccounted(s);
}

// [7] 乱序：命中时扣留 param 纳秒（"延迟一帧"），这段时间必须真的发生。
void TestReorder() {
    std::printf("[7] kReorder 扣留 100 µs × 100\n");

    constexpr uint64_t kHoldNs = 100 * 1000;
    constexpr int kTrials = 100;
    Injector inj({FaultSpec{FaultKind::kReorder, 1.0, kHoldNs}}, 31);

    std::vector<uint8_t> buf(kPayload);
    FillPattern(&buf, 7);
    const std::vector<uint8_t> before = buf;

    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < kTrials; ++i) {
        size_t len = buf.size();
        CHECK(inj.BeforePublish(buf.data(), &len));
        CHECK_EQ(inj.last_outcome(), Outcome::kReordered);
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();

    const Injector::Stats& s = inj.stats();
    std::printf("       elapsed=%.3f ms, reordered=%llu, delayed_ns=%llu\n",
                static_cast<double>(elapsed) / 1e6, static_cast<unsigned long long>(s.reordered),
                static_cast<unsigned long long>(s.delayed_ns));

    CHECK(elapsed >= 9 * 1000 * 1000);
    CHECK_EQ(s.reordered, kTrials);
    CHECK_EQ(s.delayed_ns, kHoldNs * kTrials);
    CHECK_EQ(s.delayed, 0);  // 扣留记在 reordered 里，不重复计入 delayed
    CHECK(buf == before);
    CheckAccounted(s);
}

// [8] 账本：混合故障下，每次调用的 total 都必须等于各分类之和。
void TestAccounting() {
    std::printf(
        "[8] 账本：total == dropped+duplicated+reordered+corrupted+failed+delayed+passed\n");

    const std::vector<FaultSpec> specs = {
        {FaultKind::kDropFrame, 0.15, 0},      {FaultKind::kDuplicateFrame, 0.10, 0},
        {FaultKind::kReorder, 0.05, 1000},     {FaultKind::kDelayNs, 0.05, 2000},
        {FaultKind::kCorruptPayload, 0.20, 9}, {FaultKind::kPublishFail, 0.10, 0},
    };
    Injector inj(specs, 8888);

    constexpr int kTrials = 5000;
    uint64_t unbalanced = 0;
    uint64_t published = 0;
    for (int i = 0; i < kTrials; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        size_t len = buf.size();
        if (inj.BeforePublish(buf.data(), &len)) {
            ++published;
        }
        if (inj.stats().total != inj.stats().Accounted()) {
            ++unbalanced;
        }
    }

    const Injector::Stats& s = inj.stats();
    std::printf(
        "       total=%llu dropped=%llu duplicated=%llu reordered=%llu corrupted=%llu "
        "failed=%llu delayed=%llu passed=%llu published=%llu\n",
        static_cast<unsigned long long>(s.total), static_cast<unsigned long long>(s.dropped),
        static_cast<unsigned long long>(s.duplicated), static_cast<unsigned long long>(s.reordered),
        static_cast<unsigned long long>(s.corrupted), static_cast<unsigned long long>(s.failed),
        static_cast<unsigned long long>(s.delayed), static_cast<unsigned long long>(s.passed),
        static_cast<unsigned long long>(published));

    CHECK_EQ(unbalanced, 0);
    CHECK_EQ(s.total, kTrials);
    CHECK_EQ(s.total, s.Accounted());
    // 放行的帧 = 除 dropped / failed 之外的全部结局。
    CHECK_EQ(published, s.total - s.dropped - s.failed);
    CheckAccounted(s);
}

// [9] 顺序即优先级：同一帧只记一个结局，第一个命中的 spec 说了算。
void TestPriority() {
    std::printf("[9] 组合优先级：specs 顺序决定结局\n");

    // drop 在前：全部丢弃，corrupt 不再执行。
    Injector drop_first(
        {FaultSpec{FaultKind::kDropFrame, 1.0, 0}, FaultSpec{FaultKind::kCorruptPayload, 1.0, 0}},
        3);
    std::vector<uint8_t> a(kPayload, 0x11);
    const std::vector<uint8_t> a_before = a;
    for (int i = 0; i < 100; ++i) {
        size_t len = a.size();
        CHECK(!drop_first.BeforePublish(a.data(), &len));
    }
    CHECK_EQ(drop_first.stats().dropped, 100);
    CHECK_EQ(drop_first.stats().corrupted, 0);
    CHECK_EQ(drop_first.stats().passed, 0);
    CHECK(a == a_before);
    CheckAccounted(drop_first.stats());

    // corrupt 在前：全部翻位后放行，drop 不再执行。
    Injector corrupt_first(
        {FaultSpec{FaultKind::kCorruptPayload, 1.0, 0}, FaultSpec{FaultKind::kDropFrame, 1.0, 0}},
        3);
    for (int i = 0; i < 100; ++i) {
        // 每帧重新造，否则同一块缓冲区会被逐帧翻转两次、变回原值。
        std::vector<uint8_t> b(kPayload, 0x22);
        size_t len = b.size();
        CHECK(corrupt_first.BeforePublish(b.data(), &len));
        CHECK_EQ(b[0], 0x23);  // 0x22 ^ 0x01
        CHECK_EQ(len, kPayload);
    }
    CHECK_EQ(corrupt_first.stats().corrupted, 100);
    CHECK_EQ(corrupt_first.stats().dropped, 0);
    CHECK_EQ(corrupt_first.stats().passed, 0);
    CheckAccounted(corrupt_first.stats());
}

// [9b] 同帧组合：单帧钩子做不到"叠加"，但两个 Injector 串联可以；两本账各自准确。
void TestChainedInjectors() {
    std::printf("[9b] 串联两个 Injector：同一帧叠加两位翻转\n");

    Injector first({FaultSpec{FaultKind::kCorruptPayload, 1.0, 0}}, 10);
    Injector second({FaultSpec{FaultKind::kCorruptPayload, 1.0, 1}}, 20);
    for (int i = 0; i < 64; ++i) {
        std::vector<uint8_t> buf(kPayload, 0x00);
        size_t len = buf.size();
        CHECK(first.BeforePublish(buf.data(), &len));
        CHECK(second.BeforePublish(buf.data(), &len));  // 第二个看到的是已翻过位的缓冲区
        CHECK_EQ(len, kPayload);
        CHECK_EQ(buf[0], 0x03);  // bit0 | bit1
        CHECK_EQ(first.last_outcome(), Outcome::kCorrupted);
        CHECK_EQ(second.last_outcome(), Outcome::kCorrupted);
    }
    CHECK_EQ(first.stats().corrupted, 64);
    CHECK_EQ(second.stats().corrupted, 64);
    CHECK_EQ(first.stats().total, 64);
    CHECK_EQ(second.stats().total, 64);
    CheckAccounted(first.stats());
    CheckAccounted(second.stats());
}

// [10] Preset：名字 → 参数，未知名字必须炸，而不是静默变成"不注入"。
void TestPreset() {
    std::printf("[10] Preset 解析\n");

    const std::vector<FaultSpec> drop10 = Preset("drop10");
    CHECK_EQ(drop10.size(), 1);
    if (drop10.size() == 1) {
        CHECK(drop10[0].kind == FaultKind::kDropFrame);
        CHECK_NEAR(drop10[0].probability, 0.1, 1e-12);
        CHECK_EQ(drop10[0].param, 0);
    }

    const std::vector<FaultSpec> corrupt5 = Preset("corrupt5");
    CHECK_EQ(corrupt5.size(), 1);
    if (corrupt5.size() == 1) {
        CHECK(corrupt5[0].kind == FaultKind::kCorruptPayload);
        CHECK_NEAR(corrupt5[0].probability, 0.05, 1e-12);
        CHECK_EQ(corrupt5[0].param, 0);
    }

    const std::vector<FaultSpec> reorder1 = Preset("reorder1");
    CHECK_EQ(reorder1.size(), 1);
    if (reorder1.size() == 1) {
        CHECK(reorder1[0].kind == FaultKind::kReorder);
        CHECK_NEAR(reorder1[0].probability, 0.01, 1e-12);
    }

    const std::vector<FaultSpec> duplicate1 = Preset("duplicate1");
    CHECK_EQ(duplicate1.size(), 1);
    if (duplicate1.size() == 1) {
        CHECK(duplicate1[0].kind == FaultKind::kDuplicateFrame);
        CHECK_NEAR(duplicate1[0].probability, 0.01, 1e-12);
    }

    const std::vector<FaultSpec> fail2 = Preset("fail2");
    CHECK_EQ(fail2.size(), 1);
    if (fail2.size() == 1) {
        CHECK(fail2[0].kind == FaultKind::kPublishFail);
        CHECK_NEAR(fail2[0].probability, 0.02, 1e-12);
    }

    // 小数百分比：drop0.5 = 0.5%。
    const std::vector<FaultSpec> drop_half = Preset("drop0.5");
    CHECK_EQ(drop_half.size(), 1);
    if (drop_half.size() == 1) {
        CHECK_NEAR(drop_half[0].probability, 0.005, 1e-12);
    }

    // 位翻转点号形式：corrupt@17 -> 100% 翻第 17 位。
    const std::vector<FaultSpec> bit17 = Preset("corrupt@17");
    CHECK_EQ(bit17.size(), 1);
    if (bit17.size() == 1) {
        CHECK(bit17[0].kind == FaultKind::kCorruptPayload);
        CHECK_NEAR(bit17[0].probability, 1.0, 1e-12);
        CHECK_EQ(bit17[0].param, 17);
    }

    // 延迟：单位换算。
    const std::vector<FaultSpec> delay_us = Preset("delay100us");
    CHECK_EQ(delay_us.size(), 1);
    if (delay_us.size() == 1) {
        CHECK(delay_us[0].kind == FaultKind::kDelayNs);
        CHECK_EQ(delay_us[0].param, 100000);
        CHECK_NEAR(delay_us[0].probability, 1.0, 1e-12);
    }
    const std::vector<FaultSpec> delay_ms = Preset("delay2ms");
    CHECK_EQ(delay_ms.size(), 1);
    if (delay_ms.size() == 1) {
        CHECK_EQ(delay_ms[0].param, 2000000);
    }
    const std::vector<FaultSpec> delay_bare = Preset("delay250");
    CHECK_EQ(delay_bare.size(), 1);
    if (delay_bare.size() == 1) {
        CHECK_EQ(delay_bare[0].param, 250);  // 无单位按 ns
    }

    // 不注入。
    CHECK(Preset("").empty());
    CHECK(Preset("none").empty());

    // 未知 / 非法名字：抛 invalid_argument（拼错不能静默变"不注入"）。
    CHECK_THROWS_INVALID_ARGUMENT(Preset("banana"));
    CHECK_THROWS_INVALID_ARGUMENT(Preset("drop"));
    CHECK_THROWS_INVALID_ARGUMENT(Preset("drop101"));
    CHECK_THROWS_INVALID_ARGUMENT(Preset("drop-10"));
    CHECK_THROWS_INVALID_ARGUMENT(Preset("corrupt@x"));
    CHECK_THROWS_INVALID_ARGUMENT(Preset("corrupt@"));
    CHECK_THROWS_INVALID_ARGUMENT(Preset("delay10parsec"));

    // 概率语义的端到端校验：drop10 在 20000 帧上应接近 10%。
    Injector inj(Preset("drop10"), 99);
    constexpr int kTrials = 20000;
    uint64_t published = 0;
    for (int i = 0; i < kTrials; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        size_t len = buf.size();
        if (inj.BeforePublish(buf.data(), &len)) {
            ++published;
        }
    }
    const Injector::Stats& s = inj.stats();
    const double rate = static_cast<double>(s.dropped) * 100.0 / static_cast<double>(kTrials);
    std::printf("       Preset(\"drop10\") 实测 dropped=%llu (%.3f%%)，期望 10%%\n",
                static_cast<unsigned long long>(s.dropped), rate);
    CHECK_EQ(s.total, kTrials);
    CHECK(s.dropped >= 1700 && s.dropped <= 2300);  // 10% ± 3%（约 ±7σ）
    CHECK_EQ(published, s.passed);
    CheckAccounted(s);
}

// [11] 没有故障时：空 spec 与 p=0 都必须零副作用。
void TestNoFault() {
    std::printf("[11] 空 spec / p=0：零副作用\n");

    Injector none({}, 1);
    uint64_t touched = 0;
    for (int i = 0; i < 256; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        const std::vector<uint8_t> before = buf;
        size_t len = buf.size();
        if (!none.BeforePublish(buf.data(), &len) || buf != before || len != buf.size()) {
            ++touched;
        }
    }
    CHECK_EQ(touched, 0);
    CHECK_EQ(none.stats().passed, 256);
    CHECK_EQ(none.stats().total, 256);
    CheckAccounted(none.stats());

    Injector zero(
        {
            {FaultKind::kDropFrame, 0.0, 0},
            {FaultKind::kCorruptPayload, 0.0, 5},
            {FaultKind::kDuplicateFrame, 0.0, 0},
            {FaultKind::kReorder, 0.0, 100 * 1000},
            {FaultKind::kDelayNs, 0.0, 100 * 1000},
            {FaultKind::kPublishFail, 0.0, 0},
        },
        2);
    touched = 0;
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 256; ++i) {
        std::vector<uint8_t> buf(kPayload);
        FillPattern(&buf, static_cast<uint64_t>(i));
        const std::vector<uint8_t> before = buf;
        size_t len = buf.size();
        if (!zero.BeforePublish(buf.data(), &len) || buf != before || len != buf.size()) {
            ++touched;
        }
    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - start)
                             .count();
    CHECK_EQ(touched, 0);
    CHECK_EQ(zero.stats().passed, 256);
    // p=0 不许偷偷 sleep：计数与累计时长都必须为 0（比计时断言稳，不受负载影响）。
    CHECK_EQ(zero.stats().delayed, 0);
    CHECK_EQ(zero.stats().delayed_ns, 0);
    CHECK(elapsed < 1000 * 1000);  // 1 s 兜底：256 次空调用不该出现可感知停顿
    CheckAccounted(zero.stats());
}

// [12] 重复发送：只做标记，缓冲区与返回值都不该变。
void TestDuplicate() {
    std::printf("[12] kDuplicateFrame p=1.0：只标记，调用方负责重发\n");

    Injector inj({FaultSpec{FaultKind::kDuplicateFrame, 1.0, 0}}, 4321);
    std::vector<uint8_t> buf(kPayload);
    FillPattern(&buf, 3);
    const std::vector<uint8_t> before = buf;
    for (int i = 0; i < 100; ++i) {
        size_t len = buf.size();
        CHECK(inj.BeforePublish(buf.data(), &len));
        CHECK_EQ(inj.last_outcome(), Outcome::kDuplicated);
        CHECK_EQ(len, kPayload);
    }
    CHECK_EQ(inj.stats().duplicated, 100);
    CHECK_EQ(inj.stats().passed, 0);
    CHECK(buf == before);
    CheckAccounted(inj.stats());
}

// [13] 调用方违约：len 为空必须显式失败，不能解引用空指针。
void TestNullLenGuard() {
    std::printf("[13] len == nullptr：显式 failed，不解引用\n");

    Injector inj({FaultSpec{FaultKind::kDropFrame, 1.0, 0}}, 1);
    std::vector<uint8_t> buf(kPayload);
    CHECK(!inj.BeforePublish(buf.data(), nullptr));
    CHECK_EQ(inj.stats().failed, 1);
    CHECK_EQ(inj.stats().total, 1);
    CHECK_EQ(inj.stats().dropped, 0);
    CHECK_EQ(inj.last_outcome(), Outcome::kFailed);
    CheckAccounted(inj.stats());
}

// [14] 构造期校验：概率越界必须炸，避免"故障永不触发"的静默失效。
void TestBadProbability() {
    std::printf("[14] 构造期校验：probability 越界抛 invalid_argument\n");

    CHECK_THROWS_INVALID_ARGUMENT(Injector({FaultSpec{FaultKind::kDropFrame, -0.1, 0}}, 1));
    CHECK_THROWS_INVALID_ARGUMENT(Injector({FaultSpec{FaultKind::kDropFrame, 1.5, 0}}, 1));
    CHECK_THROWS_INVALID_ARGUMENT(Injector({FaultSpec{FaultKind::kDropFrame, std::nan(""), 0}}, 1));
}

}  // namespace

int main() {
    std::printf("=== Keel fault injection tests ===\n");
    TestRng();
    TestDeterminism();
    TestDropRate();
    TestCorruptPayload();
    TestPublishFail();
    TestDelayNs();
    TestReorder();
    TestAccounting();
    TestPriority();
    TestChainedInjectors();
    TestPreset();
    TestNoFault();
    TestDuplicate();
    TestNullLenGuard();
    TestBadProbability();

    if (g_failures == 0) {
        std::printf("\nALL PASS\n");
        return 0;
    }
    std::printf("\n%d FAILURE(S)\n", g_failures);
    return 1;
}
