// Keel 参数系统测试：声明、读取、事务提交/回滚、并发一致性。
//
// 覆盖：
//   1. 声明 + 读取默认值；快照读；未知 key / 空 key 返回 fallback
//   2. 事务提交后读到新值，version() 递增；没提到的参数保持旧值
//   3. 回滚：未知 key / NaN / Inf → Commit() 失败，所有值保持旧值，版本不变
//   4. 事务语义：同一 key 后写覆盖、失败可修正后重试、空事务、重复提交
//   5. Declare 幂等：重复声明保留首次默认值；空 key / 非有限默认值被忽略
//   6. 未知 key 的 fallback 语义（Get 与 Snapshot 都覆盖）
//   7. 多读者一致性：4 个读者线程持续读，主线程反复提交，跑 200 ms；
//      写者第 i 次提交 (a=i, b=2i)，读者断言同一次快照里 b == 2a、
//      version() == a，且版本不回退——任何"半新半旧"或版本/数据错配都会被抓到
//   8. 版本号在并发下单调：读者高频采样 version()，写者持续提交，断言不回退
//
// 命令行走参（默认就是 CI 用的 200 ms，长跑用更大值）：
//   --consistency-ms N   第 7 项的一致性窗口，默认 200
//   --min-reads N        要求第 7 项至少完成 N 次快照读（0 = 不要求）
// 例：`.param_test --consistency-ms 500 --min-reads 2000000` 用于"200 万次
//     快照读、零撕裂"的验收。ARM 的弱内存序问题只会在足够多的读/提交交错里
//     暴露，短窗口容易被误判成通过。
//
// 退出码 0 表示全部通过。

#include "keel/param.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>
#include <utility>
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

const double kNaN = std::numeric_limits<double>::quiet_NaN();
const double kInf = std::numeric_limits<double>::infinity();

/// 长跑参数：CI 用默认值（200 ms），验收用更大的窗口与最小读数。
struct Options {
    int consistency_ms = 200;
    uint64_t min_reads = 0;
};

Options g_options;

void ParseArgs(int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        const char* arg = argv[i];
        const bool has_value = (i + 1) < argc;
        if (std::strcmp(arg, "--consistency-ms") == 0 && has_value) {
            const long parsed = std::strtol(argv[++i], nullptr, 10);
            if (parsed > 0)
                g_options.consistency_ms = static_cast<int>(parsed);
        } else if (std::strcmp(arg, "--min-reads") == 0 && has_value) {
            const unsigned long long parsed = std::strtoull(argv[++i], nullptr, 10);
            g_options.min_reads = static_cast<uint64_t>(parsed);
        } else {
            std::printf("usage: %s [--consistency-ms N] [--min-reads N]\n", argv[0]);
            std::exit(2);
        }
    }
}

void TestDeclareAndDefaults() {
    std::printf("[1] declare + read defaults\n");
    keel::ParamSet params("ctrl");
    CHECK(params.name() == "ctrl");
    CHECK(params.size() == 0);
    CHECK(params.version() == 0);

    params.Declare("kp", 1.5);
    params.Declare("kd", 0.25);
    CHECK(params.size() == 2);
    CHECK(params.Contains("kp"));
    CHECK(params.Contains("kd"));
    CHECK(params.Get("kp") == 1.5);
    CHECK(params.Get("kd") == 0.25);

    // 快照读与单次 Get 一致
    const auto snapshot = params.Read();
    CHECK(snapshot.valid());
    CHECK(snapshot.Get("kp") == 1.5);
    CHECK(snapshot.version() == 0);

    // 未知 key / 空 key → fallback
    CHECK(params.Get("nope", 42.0) == 42.0);
    CHECK(params.Get("nope") == 0.0);
    CHECK(params.Get("", 7.0) == 7.0);
    CHECK(snapshot.Get("nope", -1.0) == -1.0);

    // 默认构造的快照是无效的，读 fallback
    keel::ParamSet::Snapshot empty;
    CHECK(!empty.valid());
    CHECK(empty.Get("kp", 9.0) == 9.0);
}

void TestCommitPublishes() {
    std::printf("[2] commit publishes + version increments\n");
    keel::ParamSet params("ctrl");
    params.Declare("kp", 1.0);
    params.Declare("kd", 2.0);

    {
        auto tx = params.Begin();
        tx.Set("kp", 3.0);
        CHECK(tx.Commit());
        CHECK(tx.error().empty());
    }
    CHECK(params.Get("kp") == 3.0);
    CHECK(params.Get("kd") == 2.0);  // 没提到的参数保持旧值
    CHECK(params.version() == 1);

    {
        auto tx = params.Begin();
        tx.Set("kd", 4.0);
        CHECK(tx.Commit());
    }
    CHECK(params.Get("kd") == 4.0);
    CHECK(params.version() == 2);

    // 快照的版本与数据来自同一版本
    const auto snapshot = params.Read();
    CHECK(snapshot.version() == 2);
    CHECK(snapshot.Get("kp") == 3.0);
    CHECK(snapshot.Get("kd") == 4.0);
}

void TestRollback() {
    std::printf("[3] rollback: one bad entry rejects the whole batch\n");
    keel::ParamSet params("rollback");
    params.Declare("a", 1.0);
    params.Declare("b", 2.0);
    params.Declare("c", 3.0);
    {
        auto tx = params.Begin();
        tx.Set("a", 10.0);
        tx.Set("b", 20.0);
        tx.Set("c", 30.0);
        CHECK(tx.Commit());
    }
    CHECK(params.version() == 1);
    CHECK(params.Get("a") == 10.0);
    CHECK(params.Get("b") == 20.0);
    CHECK(params.Get("c") == 30.0);

    // 未知 key：整批失败，合法项也不生效
    {
        auto tx = params.Begin();
        tx.Set("a", 11.0);
        tx.Set("ghost", 1.0);
        CHECK(!tx.Commit());
        CHECK(!tx.error().empty());
        CHECK(tx.error().find("ghost") != std::string::npos);
    }
    CHECK(params.Get("a") == 10.0);
    CHECK(params.version() == 1);

    // NaN：同批其他合法值也不能生效
    {
        auto tx = params.Begin();
        tx.Set("a", 12.0);
        tx.Set("b", kNaN);
        CHECK(!tx.Commit());
        CHECK(tx.error().find("b") != std::string::npos);
    }
    CHECK(params.Get("a") == 10.0);
    CHECK(params.Get("b") == 20.0);
    CHECK(params.version() == 1);

    // Inf：同样整批失败
    {
        auto tx = params.Begin();
        tx.Set("a", 13.0);
        tx.Set("c", kInf);
        CHECK(!tx.Commit());
    }
    CHECK(params.Get("a") == 10.0);
    CHECK(params.Get("c") == 30.0);
    CHECK(params.version() == 1);

    // 一批里混入多个非法项
    {
        auto tx = params.Begin();
        tx.Set("a", 14.0);
        tx.Set("ghost", 1.0);
        tx.Set("b", kNaN);
        CHECK(!tx.Commit());
    }
    CHECK(params.Get("a") == 10.0);
    CHECK(params.Get("b") == 20.0);
    CHECK(params.Get("c") == 30.0);
    CHECK(params.version() == 1);

    // 失败之后新事务照常提交，版本从 1 继续
    {
        auto tx = params.Begin();
        tx.Set("a", 100.0);
        CHECK(tx.Commit());
    }
    CHECK(params.Get("a") == 100.0);
    CHECK(params.Get("b") == 20.0);
    CHECK(params.version() == 2);
}

void TestTransactionSemantics() {
    std::printf("[4] transaction semantics\n");
    keel::ParamSet params("tx");
    params.Declare("x", 1.0);
    params.Declare("y", 2.0);

    // 同一个 key 多次 Set：以最后一次为准
    {
        auto tx = params.Begin();
        tx.Set("x", 5.0);
        tx.Set("x", 6.0);
        CHECK(tx.Commit());
    }
    CHECK(params.Get("x") == 6.0);
    CHECK(params.version() == 1);

    // 失败的事务可以修正后重试（校验的是每个 key 的最终值）
    {
        auto tx = params.Begin();
        tx.Set("x", 7.0);
        tx.Set("y", kNaN);
        CHECK(!tx.Commit());
        tx.Set("y", 8.0);
        CHECK(tx.Commit());
        CHECK(tx.error().empty());
    }
    CHECK(params.Get("x") == 7.0);
    CHECK(params.Get("y") == 8.0);
    CHECK(params.version() == 2);

    // 空事务：成功，但不发布、不改版本
    {
        auto tx = params.Begin();
        CHECK(tx.Commit());
        CHECK(tx.error().empty());
    }
    CHECK(params.version() == 2);

    // 同一个事务重复提交：失败，且不重复发布
    {
        auto tx = params.Begin();
        tx.Set("x", 9.0);
        CHECK(tx.Commit());
        CHECK(params.version() == 3);
        CHECK(!tx.Commit());
        CHECK(!tx.error().empty());
        CHECK(params.version() == 3);
        CHECK(params.Get("x") == 9.0);
    }

    // 事务可以移动；被移走的事务不可再提交
    {
        auto tx = params.Begin();
        tx.Set("x", 10.0);
        auto moved = std::move(tx);
        CHECK(!tx.Commit());  // 移走之后失效
        CHECK(moved.Commit());
    }
    CHECK(params.Get("x") == 10.0);
    CHECK(params.version() == 4);
}

void TestDeclareSemantics() {
    std::printf("[5] declare: duplicate is idempotent, invalid ignored\n");
    keel::ParamSet params("decl");
    params.Declare("kp", 3.0);
    params.Declare("kp", 99.0);  // 幂等：保留第一次声明的默认值
    CHECK(params.size() == 1);
    CHECK(params.Get("kp") == 3.0);

    // 空 key / 非有限默认值：忽略声明
    params.Declare("", 1.0);
    params.Declare("nan", kNaN);
    params.Declare("inf", kInf);
    CHECK(params.size() == 1);
    CHECK(!params.Contains(""));
    CHECK(!params.Contains("nan"));
    CHECK(!params.Contains("inf"));
    CHECK(params.Get("nan", 7.0) == 7.0);

    // 提交之后再重复声明：仍然幂等，不改已提交值、不改版本
    {
        auto tx = params.Begin();
        tx.Set("kp", 4.0);
        CHECK(tx.Commit());
    }
    params.Declare("kp", 5.0);
    CHECK(params.size() == 1);
    CHECK(params.Get("kp") == 4.0);
    CHECK(params.version() == 1);
}

void TestUnknownKeyFallback() {
    std::printf("[6] unknown key -> fallback\n");
    keel::ParamSet params("fb");
    params.Declare("known", 1.0);
    CHECK(params.Get("missing") == 0.0);
    CHECK(params.Get("missing", -3.5) == -3.5);
    CHECK(params.Get("", 2.0) == 2.0);

    const auto snapshot = params.Read();
    CHECK(snapshot.Get("missing") == 0.0);
    CHECK(snapshot.Get("missing", 8.0) == 8.0);

    // fallback 只影响返回值，不会建立参数
    CHECK(!params.Contains("missing"));
    CHECK(params.size() == 1);
    CHECK(params.version() == 0);
}

/// 多读者一致性：写者每次提交 (a=i, b=2i)，读者在同一个快照里断言
/// b == 2a 且 version() == a。实现一旦撕裂或版本/数据错配，这里就会失败。
void TestConcurrentConsistency() {
    std::printf("[7] concurrent consistency: 4 readers + hot commits, %d ms\n",
                g_options.consistency_ms);
    keel::ParamSet params("hot");
    params.Declare("a", 0.0);
    params.Declare("b", 0.0);

    constexpr int kReaders = 4;
    const auto duration = std::chrono::milliseconds(g_options.consistency_ms);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> reads{0};
    std::atomic<uint64_t> pair_mismatch{0};
    std::atomic<uint64_t> version_mismatch{0};
    std::atomic<uint64_t> version_regression{0};
    std::atomic<uint64_t> version_changes{0};
    std::atomic<uint64_t> commit_failures{0};

    struct Sample {
        bool hit = false;
        double a = 0.0;
        double b = 0.0;
        uint64_t version = 0;
    };
    std::vector<Sample> pair_samples(static_cast<size_t>(kReaders));
    std::vector<Sample> version_samples(static_cast<size_t>(kReaders));

    std::vector<std::thread> readers;
    readers.reserve(static_cast<size_t>(kReaders));
    for (int t = 0; t < kReaders; ++t) {
        readers.emplace_back([&, t] {
            uint64_t local_reads = 0;
            uint64_t local_pair = 0;
            uint64_t local_version = 0;
            uint64_t local_regression = 0;
            uint64_t local_changes = 0;
            uint64_t last_version = 0;
            Sample pair_sample;
            Sample version_sample;
            while (!stop.load(std::memory_order_relaxed)) {
                const keel::ParamSet::Snapshot snapshot = params.Read();
                const double a = snapshot.Get("a", -1.0);
                const double b = snapshot.Get("b", -1.0);
                const uint64_t version = snapshot.version();
                ++local_reads;

                // 不变量：第 i 次提交后 a == i、b == 2i、version == i；
                // 初始状态 a == b == 0、version == 0。半新半旧或版本错配
                // 都会打破它们。
                const bool pair_ok = (b == a * 2.0);
                const bool version_ok =
                    (a >= 0.0) && (a <= 9.0e15) && (version == static_cast<uint64_t>(a));
                if (!pair_ok)
                    ++local_pair;
                if (!version_ok)
                    ++local_version;
                if (version < last_version)
                    ++local_regression;
                if (version != last_version)
                    ++local_changes;
                if (!pair_ok && !pair_sample.hit) {
                    pair_sample.hit = true;
                    pair_sample.a = a;
                    pair_sample.b = b;
                    pair_sample.version = version;
                }
                if (!version_ok && !version_sample.hit) {
                    version_sample.hit = true;
                    version_sample.a = a;
                    version_sample.b = b;
                    version_sample.version = version;
                }
                last_version = version;
            }
            reads.fetch_add(local_reads, std::memory_order_relaxed);
            pair_mismatch.fetch_add(local_pair, std::memory_order_relaxed);
            version_mismatch.fetch_add(local_version, std::memory_order_relaxed);
            version_regression.fetch_add(local_regression, std::memory_order_relaxed);
            version_changes.fetch_add(local_changes, std::memory_order_relaxed);
            pair_samples[static_cast<size_t>(t)] = pair_sample;
            version_samples[static_cast<size_t>(t)] = version_sample;
        });
    }

    uint64_t commits = 0;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < duration) {
        const double next = static_cast<double>(commits + 1);
        auto tx = params.Begin();
        tx.Set("a", next);
        tx.Set("b", next * 2.0);
        if (!tx.Commit()) {
            commit_failures.fetch_add(1, std::memory_order_relaxed);
            break;
        }
        ++commits;
    }
    stop.store(true, std::memory_order_relaxed);
    for (std::thread& reader : readers)
        reader.join();

    const uint64_t total_reads = reads.load();
    const uint64_t pair_bad = pair_mismatch.load();
    const uint64_t version_bad = version_mismatch.load();
    const uint64_t regression_bad = version_regression.load();
    std::printf("  commits=%llu reads=%llu version_changes=%llu\n",
                static_cast<unsigned long long>(commits),
                static_cast<unsigned long long>(total_reads),
                static_cast<unsigned long long>(version_changes.load()));
    std::printf("  bad: pair=%llu version=%llu regression=%llu\n",
                static_cast<unsigned long long>(pair_bad),
                static_cast<unsigned long long>(version_bad),
                static_cast<unsigned long long>(regression_bad));
    for (size_t i = 0; i < pair_samples.size(); ++i) {
        if (pair_samples[i].hit) {
            std::printf("  first torn pair thread=%llu a=%.17g b=%.17g version=%llu\n",
                        static_cast<unsigned long long>(i), pair_samples[i].a, pair_samples[i].b,
                        static_cast<unsigned long long>(pair_samples[i].version));
        }
        if (version_samples[i].hit) {
            std::printf("  first version skew thread=%llu a=%.17g version=%llu\n",
                        static_cast<unsigned long long>(i), version_samples[i].a,
                        static_cast<unsigned long long>(version_samples[i].version));
        }
    }

    CHECK(commit_failures.load() == 0);
    CHECK(commits > 0);
    CHECK(total_reads > 0);
    if (g_options.min_reads > 0) {
        // 长跑验收：确认窗口真的够长，别拿一次"刚好跑了几万次"当 200 万次的证据。
        CHECK(total_reads >= g_options.min_reads);
        if (total_reads < g_options.min_reads) {
            std::printf(
                "  reads below the requested minimum (%llu < %llu): lengthen "
                "--consistency-ms\n",
                static_cast<unsigned long long>(total_reads),
                static_cast<unsigned long long>(g_options.min_reads));
        }
    }
    CHECK(version_changes.load() > 0);  // 读者确实跨越了提交，不是空跑
    CHECK(pair_bad == 0);
    CHECK(version_bad == 0);
    CHECK(regression_bad == 0);
    CHECK(params.version() == commits);
    CHECK(params.Get("a") == static_cast<double>(commits));
    CHECK(params.Get("b") == static_cast<double>(commits) * 2.0);
}

/// 版本号并发单调：读者只采样 version()，写者持续提交 1..N。
void TestVersionMonotonicConcurrent() {
    std::printf("[8] version monotonic under concurrency\n");
    keel::ParamSet params("mono");
    params.Declare("x", 0.0);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> samples{0};
    std::atomic<uint64_t> regressions{0};

    constexpr int kReaders = 4;
    std::vector<std::thread> readers;
    readers.reserve(static_cast<size_t>(kReaders));
    for (int t = 0; t < kReaders; ++t) {
        readers.emplace_back([&] {
            uint64_t last = 0;
            uint64_t local_samples = 0;
            uint64_t local_bad = 0;
            while (!stop.load(std::memory_order_relaxed)) {
                const uint64_t version = params.version();
                ++local_samples;
                if (version < last)
                    ++local_bad;
                last = version;
            }
            samples.fetch_add(local_samples, std::memory_order_relaxed);
            regressions.fetch_add(local_bad, std::memory_order_relaxed);
        });
    }

    uint64_t commits = 0;
    const auto start = std::chrono::steady_clock::now();
    while (std::chrono::steady_clock::now() - start < std::chrono::milliseconds(100)) {
        auto tx = params.Begin();
        tx.Set("x", static_cast<double>(commits + 1));
        if (!tx.Commit())
            break;
        ++commits;
    }
    stop.store(true, std::memory_order_relaxed);
    for (std::thread& reader : readers)
        reader.join();

    std::printf("  commits=%llu version_samples=%llu regressions=%llu\n",
                static_cast<unsigned long long>(commits),
                static_cast<unsigned long long>(samples.load()),
                static_cast<unsigned long long>(regressions.load()));
    CHECK(commits > 0);
    CHECK(samples.load() > 0);
    CHECK(regressions.load() == 0);
    CHECK(params.version() == commits);
    CHECK(params.Get("x") == static_cast<double>(commits));
}

}  // namespace

int main(int argc, char** argv) {
    ParseArgs(argc, argv);
    std::printf("keel param_test\n");
    if (g_options.consistency_ms != 200 || g_options.min_reads != 0) {
        std::printf("  config: consistency window %d ms, min reads %llu\n",
                    g_options.consistency_ms, static_cast<unsigned long long>(g_options.min_reads));
    }
    TestDeclareAndDefaults();
    TestCommitPublishes();
    TestRollback();
    TestTransactionSemantics();
    TestDeclareSemantics();
    TestUnknownKeyFallback();
    TestConcurrentConsistency();
    TestVersionMonotonicConcurrent();

    if (g_failures != 0) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("PASS: all checks\n");
    return 0;
}
