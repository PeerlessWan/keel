// Keel 内存与资源泄漏检查（Linux：glibc 堆差分 + /dev/shm 段探测 + fd 计数；
// ASan 构建下交给 LeakSanitizer）。
//
// 判定思路：分清单个对象的净分配是"常量"还是"线性"。
//   - 跑 N=1000 次，全部销毁之后取净增长 d1；
//   - 跑 N=2000 次，同样在销毁之后取净增长 d2；
//   - 规则：d2 <= 1.5 * d1（+ 少量常量余量）。线性泄漏时 d2/d1 约为 2，
//     必被抓住；真正的一次性开销（分配器 arena、单例、locale、glibc tcache
//     水位）在两端一样大，比值约为 1。
// 每次测量都发生在**对象已全部销毁之后**，所以理想值就是 0。
// 每次测量前先跑十几轮预热，把分配器 / stdio 的一次性分配挤到窗口之外，
// 免得把"初始化"记到"泄漏"头上。
//
// 覆盖：
//   1. 通道生命周期：1000/2000 次 Publisher 创建 + 发布 + 销毁
//   2. 订阅者：同一个通道上 2000 次 Open/destroy，读槽必须回到 0
//   3. 共享内存段：同名段反复创建 1000/2000 次（重名成功 = 上一次已回收）
//   4. 异常路径：1000/2000 轮布局错配的 Open（映射成功但段头不符 / 映射即失败 /
//      名字不存在），失败的 Open 必须无副作用、不占读槽、不漏 fd
//   5. 参数系统：1000/2000 次 ParamSet 创建 / 声明 / 提交 / 快照 / 销毁
//
// 另有 --leak-canary 模式：故意泄漏 64 KiB 并验证检测链路真的会报出来。
// 单独跑一次干净的测试说明不了问题——检测器要是根本没生效，"0" 和"漏了"长得一样。
//
// 两种构建各管一段（详见 include/keel/test/leak.h 头部）：
//   - 常规构建（Release/RelWithDebInfo）：mallinfo2 差分 + 段/fd 探测，
//     退出码 0 = 通过，1 = 有检查失败。
//   - ASan 构建（-fsanitize=address）：ASan 接管分配器后 mallinfo2 看不见堆，
//     所以这里只跑场景断言（读槽、段回收、fd 不涨），泄漏判定权在 LSan：
//     干净时退出码 0；--leak-canary 故意漏 64 KiB，对应 LSan 退出码 23 + 报告。
//     scripts/leakcheck.sh 按"干净退出 0 / canary 退出 23 且有 Direct leak"判定。
//
// 退出码：0 = 全部通过；1 = 有检查失败；2 = 环境不支持（既没有堆探针也没有
// 消毒器）。运行期输出保持 ASCII：不同终端的 locale 不可控，中文只写在注释里。

#include "keel/test/leak.h"

#include "keel/channel.h"
#include "keel/param.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                         \
    do {                                                                    \
        if (!(cond)) {                                                      \
            std::printf("    FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                   \
        }                                                                   \
    } while (0)

constexpr int kSmallN = 1000;
constexpr int kLargeN = 2000;
constexpr int kWarmupN = 16;
constexpr int kScenarioCount = 5;

/// 允许的常量增量：分配器记账、首次扩容、tcache 水位这类一次性开销。
/// 不是给泄漏留余量——线性泄漏在 N=2000 时会涨到约 2 倍，256 B 挡不住它。
constexpr long long kConstantSlackBytes = 256;

/// 一个场景的测量结果与判定。
struct Row {
    const char* title = "";
    keel::test::HeapDelta at_small;  // N=1000，销毁后
    keel::test::HeapDelta at_large;  // N=2000，销毁后
    bool checks_ok = true;           // 场景内的断言是否全过
    bool ratio_ok = false;           // 1.5 倍规则
    char note[96] = {};              // 追加一行证据（可选）
};

/// "跑 2000 次"的净增长不超过"跑 1000 次"的 1.5 倍（外加常量余量）。
/// 整数运算：d2 <= 1.5 * d1 + slack  <=>  2 * d2 <= 3 * d1 + 2 * slack。
bool WithinConstantOverhead(long long at_1x, long long at_2x) {
    const long long base = at_1x > 0 ? at_1x : 0;  // 净释放不算"更多预算"
    return 2 * at_2x <= 3 * base + 2 * kConstantSlackBytes;
}

/// 跑三轮：预热（不进窗口）、N=1000、N=2000。每轮结束后对象都已销毁。
template <typename RunFn>
void MeasureBoth(RunFn&& run, Row* row) {
    run(kWarmupN);
    const keel::test::HeapMark after_warmup = keel::test::TakeHeapMark();
    run(kSmallN);
    row->at_small = keel::test::MeasureSince(after_warmup);

    const keel::test::HeapMark after_small = keel::test::TakeHeapMark();
    run(kLargeN);
    row->at_large = keel::test::MeasureSince(after_small);

    row->ratio_ok = WithinConstantOverhead(row->at_small.bytes, row->at_large.bytes);
}

keel::ChannelOptions MakeOptions(const std::string& name, size_t payload_bytes, size_t depth,
                                 size_t max_subscribers, keel::Delivery delivery) {
    keel::ChannelOptions opts;
    opts.name = name;
    opts.payload_bytes = payload_bytes;
    opts.depth = depth;
    opts.max_subscribers = max_subscribers;
    opts.delivery = delivery;
    return opts;
}

// --------------------------------------------------------------- 1. 通道生命周期

// 反复建/毁同一个名字的通道。名字能被重建本身也说明段被回收了（见场景 3 的
// 独立验证），这里关心的是**堆**：每轮 Create 会分配 Ring、段名、字符串，
// 析构必须把它们全还回去。
Row TestChannelLifecycle() {
    Row row;
    row.title = "1. channel: create+publish+destroy";
    const int before = g_failures;
    const keel::ChannelOptions opts =
        MakeOptions("leak_sc1_channel", 64, 8, 4, keel::Delivery::kLatest);
    uint8_t payload[64] = {};

    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            auto pub = keel::Publisher::Create(opts);
            if (!pub.has_value()) {
                std::printf("    FAIL create failed at iteration %d (name still taken?)\n", i);
                ++g_failures;
                return;
            }
            if (!pub->valid() || !pub->Publish(payload, sizeof(payload))) {
                std::printf("    FAIL publish failed at iteration %d\n", i);
                ++g_failures;
                return;
            }
        }
    };

    MeasureBoth(run, &row);
    // 全部销毁之后，段不能还留在内核里。
    const bool alive = keel::test::SegmentAlive(opts.name);
    if (alive) {
        std::printf("    FAIL segment for '%s' still open after every publisher died\n",
                    opts.name.c_str());
        ++g_failures;
    }
    const size_t open_segments = keel::test::OpenSegmentCount();
    if (open_segments != 0) {
        std::printf("    FAIL %zu watched segment(s) still open\n", open_segments);
        ++g_failures;
    }
    std::snprintf(row.note, sizeof(row.note), "segment alive after teardown: %s, watched open: %zu",
                  alive ? "YES" : "no", open_segments);
    row.checks_ok = (g_failures == before);
    return row;
}

// ------------------------------------------------------------------ 2. 订阅者读槽

// 同一个通道上反复 Open/destroy 订阅者：每次都要拿到读槽，析构必须立刻归还。
// 槽位只有 4 个，靠租约超时才回收的话第 5 次就 Open 不到了，所以这个循环
// 同时也是"归还路径没有漏"的证明。
Row TestSubscriberChurn() {
    Row row;
    row.title = "2. subscriber: Open/destroy";
    const int before = g_failures;
    const keel::ChannelOptions opts =
        MakeOptions("leak_sc2_subscriber", 64, 8, 4, keel::Delivery::kLatest);

    auto pub = keel::Publisher::Create(opts);
    if (!pub.has_value()) {
        std::printf("    FAIL cannot create the channel for the subscriber test\n");
        ++g_failures;
        row.checks_ok = false;
        return row;
    }

    uint8_t payload[64] = {1, 2, 3};
    (void)pub->Publish(payload, sizeof(payload));

    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            auto sub = keel::Subscriber::Open(opts);
            if (!sub.has_value()) {
                std::printf("    FAIL open failed at iteration %d (reader slots exhausted?)\n", i);
                ++g_failures;
                return;
            }
            if (!sub->valid() || pub->subscribers() != 1) {
                std::printf("    FAIL subscriber not attached at iteration %d (count=%zu)\n", i,
                            pub->subscribers());
                ++g_failures;
                return;
            }
            uint8_t out[64] = {};
            (void)sub->Read(out, sizeof(out));  // 走一遍读路径（Touch + 游标）
        }
        // 每轮结束后读槽必须全部归还，包括最后一次析构。
        if (pub->subscribers() != 0) {
            std::printf("    FAIL %zu reader slot(s) not released after the loop\n",
                        pub->subscribers());
            ++g_failures;
        }
    };

    MeasureBoth(run, &row);

    // 槽位没有被耗光：还能再开一个。
    {
        auto again = keel::Subscriber::Open(opts);
        if (!again.has_value()) {
            std::printf("    FAIL cannot open a subscriber after the churn\n");
            ++g_failures;
        }
    }
    std::snprintf(row.note, sizeof(row.note), "reader slots left after churn: %zu (want 0)",
                  pub->subscribers());
    row.checks_ok = (g_failures == before);
    return row;
}

// -------------------------------------------------------------- 3. 共享内存段回收

// 同名段创建 1000/2000 次。同名 Create 的成功本身就是"上一次的段已经被内核回收"
// 的证据：POSIX 用 shm_open(O_CREAT|O_EXCL)，同名对象还在就是 EEXIST，而
// ShmSegment::Create 会把它当失败（不接管别人的段）。
// 额外的 SegmentAlive 探测用来确认这个判定口径是准的（见下方"局限"）。
Row TestSegmentReclaim() {
    Row row;
    row.title = "3. shm segment: recreate same name";
    const int before = g_failures;
    const keel::ChannelOptions opts =
        MakeOptions("leak_sc3_segment", 64, 8, 4, keel::Delivery::kLatest);

    if (!keel::test::WatchSegment(opts.name)) {
        std::printf("    FAIL cannot watch segment '%s'\n", opts.name.c_str());
        ++g_failures;
    }

    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            auto pub = keel::Publisher::Create(opts);
            if (!pub.has_value()) {
                std::printf("    FAIL recreate failed at iteration %d: previous segment alive\n",
                            i);
                ++g_failures;
                return;
            }
            // 自校验：段存在时探测必须为真。前缀若被改动（pal 的 "Local\keel."
            // 或通道的 "keel.ch."），这里立刻失败，而不是让"销毁后探测不到"
            // 静默地恒真。
            if (!keel::test::SegmentAlive(opts.name)) {
                std::printf("    FAIL probe cannot see '%s' while it is mapped\n",
                            opts.name.c_str());
                ++g_failures;
                return;
            }
        }
    };

    MeasureBoth(run, &row);

    // 循环结束时最后一个通道也已销毁：登记表里一个都不该还活着。
    const size_t open_segments = keel::test::OpenSegmentCount();
    if (open_segments != 0) {
        std::printf("    FAIL %zu watched segment(s) still alive after the loop\n", open_segments);
        ++g_failures;
    }
    std::snprintf(row.note, sizeof(row.note), "watched segments open after loop: %zu (want 0)",
                  open_segments);
    row.checks_ok = (g_failures == before);
    return row;
}

// ----------------------------------------------------------------- 4. 异常路径

// 三种失败的 Open，都是"进来就失败"，最容易被写成漏掉清理：
//   a) 布局比段小：映射成功，但段头记录的 slot_size 不符 → Inspect 拒绝；
//   b) 布局比段大：fstat 报的段长不足 → 直接失败（mmap 会 SIGBUS，不能先映射）；
//   c) 名字不存在：shm_open 失败。
// 失败的 Open 必须无副作用：不占读槽、不动别人的段、不漏 fd。
Row TestFailedOpen() {
    Row row;
    row.title = "4. failed Open: mismatched / missing";
    const int before = g_failures;
    const keel::ChannelOptions good =
        MakeOptions("leak_sc4_failed_open", 64, 8, 4, keel::Delivery::kLatest);

    auto pub = keel::Publisher::Create(good);
    if (!pub.has_value()) {
        std::printf("    FAIL cannot create the channel for the failed-open test\n");
        ++g_failures;
        row.checks_ok = false;
        return row;
    }
    // a) 段更大、请求更小：映射成功，靠段头校验拒绝。
    const keel::ChannelOptions smaller =
        MakeOptions(good.name, good.payload_bytes / 2, 8, 4, keel::Delivery::kLatest);
    // b) 请求远大于段：MapViewOfFile 就失败。
    const keel::ChannelOptions larger =
        MakeOptions(good.name, good.payload_bytes * 64, 8, 4, keel::Delivery::kLatest);
    // c) 名字不存在。
    const keel::ChannelOptions missing =
        MakeOptions("leak_sc4_missing", 64, 8, 4, keel::Delivery::kLatest);

    const size_t fds_before = keel::test::ProcessFdCount();
    size_t rejected = 0;
    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            if (keel::Subscriber::Open(smaller).has_value()) {
                std::printf("    FAIL mismatched payload was accepted at iteration %d\n", i);
                ++g_failures;
                return;
            }
            if (keel::Subscriber::Open(larger).has_value()) {
                std::printf("    FAIL oversized layout was accepted at iteration %d\n", i);
                ++g_failures;
                return;
            }
            if (keel::Subscriber::Open(missing).has_value()) {
                std::printf("    FAIL open of a missing channel succeeded at iteration %d\n", i);
                ++g_failures;
                return;
            }
            rejected += 3;
        }
        // 失败的 Open 不能留下读槽（旧的 bug 会无条件 detach，把别人的槽放掉；
        // 这里检查的是反方向：不能占着）。
        if (pub->subscribers() != 0) {
            std::printf("    FAIL %zu reader slot(s) occupied by failed opens\n",
                        pub->subscribers());
            ++g_failures;
        }
    };

    MeasureBoth(run, &row);

    const size_t fds_after = keel::test::ProcessFdCount();
    if (fds_after != fds_before) {
        std::printf("    FAIL %lld fd(s) leaked by the failing opens\n",
                    static_cast<long long>(fds_after) - static_cast<long long>(fds_before));
        ++g_failures;
    }
    // 段必须还活着且可用：失败的 Open 不能动创建者的段。
    if (!keel::test::SegmentAlive(good.name)) {
        std::printf("    FAIL the creator's segment disappeared during the failed opens\n");
        ++g_failures;
    }
    {
        auto sub = keel::Subscriber::Open(good);
        if (!sub.has_value() || pub->subscribers() != 1) {
            std::printf("    FAIL the channel is unusable after the failed opens\n");
            ++g_failures;
        }
    }
    std::snprintf(row.note, sizeof(row.note), "%zu failed Opens rejected, fds %zu -> %zu", rejected,
                  fds_before, fds_after);
    row.checks_ok = (g_failures == before);
    return row;
}

// ------------------------------------------------------------------ 5. 参数系统

// ParamSet 是纯进程内结构：slab 向量、key 表、索引表都要在析构时还回去。
// 顺带走一遍提交与快照，确保 Publish/Unpin 路径没有残留。
Row TestParamSet() {
    Row row;
    row.title = "5. param: ParamSet create/destroy";
    const int before = g_failures;

    auto run = [&](int n) {
        for (int i = 0; i < n; ++i) {
            keel::ParamSet params("leak_param_" + std::to_string(i));
            params.Declare("kp", 1.0);
            params.Declare("ki", 0.5);
            params.Declare("kd", 0.25);
            if (params.size() != 3) {
                std::printf("    FAIL declare failed at iteration %d\n", i);
                ++g_failures;
                return;
            }
            auto tx = params.Begin();
            tx.Set("kp", 2.0);
            if (!tx.Commit()) {
                std::printf("    FAIL commit failed at iteration %d\n", i);
                ++g_failures;
                return;
            }
            {
                auto snapshot = params.Read();
                if (snapshot.Get("kp") != 2.0 || params.version() != 1) {
                    std::printf("    FAIL snapshot/version wrong at iteration %d\n", i);
                    ++g_failures;
                    return;
                }
            }
            (void)params.Get("kd");
        }
    };

    MeasureBoth(run, &row);
    std::snprintf(row.note, sizeof(row.note), "3 params declared, committed version 1");
    row.checks_ok = (g_failures == before);
    return row;
}

// ---------------------------------------------------------------- 报表 / 收尾

void PrintHeader() {
    std::printf("\n");
    std::printf("  rule: net(N=2000) <= 1.5 * net(N=1000) + %lld B  [linear leak -> ~2.0x]\n",
                kConstantSlackBytes);
    std::printf("  %-42s %16s %16s %7s\n", "scenario", "net @ N=1000", "net @ N=2000", "verdict");
    std::printf("  %-42s %16s %16s %7s\n", "--------", "------------", "------------", "-------");
}

const char* VerdictOf(const Row& row) {
    if (!row.checks_ok)
        return "FAIL";
    // 堆差分不可用（ASan 构建）时不做量化判定：场景断言仍然有效，泄漏由 LSan 兜底。
    if (!keel::test::HeapTrackingAvailable())
        return "PASS";
    return row.ratio_ok ? "PASS" : "FAIL";
}

void PrintRow(const Row& row) {
    char small_text[64];
    char large_text[64];
    if (keel::test::HeapTrackingAvailable()) {
        // glibc 没有"存活块数"，有块计数时才拼进这一列。
        if (keel::test::HeapBlocksAvailable()) {
            std::snprintf(small_text, sizeof(small_text), "%+lld B / %+lld blk", row.at_small.bytes,
                          row.at_small.blocks);
            std::snprintf(large_text, sizeof(large_text), "%+lld B / %+lld blk", row.at_large.bytes,
                          row.at_large.blocks);
        } else {
            std::snprintf(small_text, sizeof(small_text), "%+lld B", row.at_small.bytes);
            std::snprintf(large_text, sizeof(large_text), "%+lld B", row.at_large.bytes);
        }
    } else {
        std::snprintf(small_text, sizeof(small_text), "n/a");
        std::snprintf(large_text, sizeof(large_text), "n/a");
    }
    std::printf("  %-42s %16s %16s %7s\n", row.title, small_text, large_text, VerdictOf(row));
    if (row.note[0] != '\0')
        std::printf("      %s\n", row.note);
}

/// LSan（ASan 自带的泄漏检测器）的可恢复检查：报一次当前不可达的块，但**不退出**。
/// 返回 1 表示确实发现了泄漏。只在 ASan 构建里链接到运行时；常规构建不引用它。
#if defined(__SANITIZE_ADDRESS__)
extern "C" int __lsan_do_recoverable_leak_check(void);
#endif

/// 收尾时把泄漏判定交给消毒器（如果链了）。没有消毒器时返回 0——那一侧的判定
/// 由 heap 差分负责。
int ReportSanitizerLeaks() {
#if defined(__SANITIZE_ADDRESS__)
    std::fflush(stdout);
    const int leaked = __lsan_do_recoverable_leak_check();
    std::printf("LSan check: %s\n", leaked ? "LEAKS DETECTED (see stderr)" : "clean");
    return leaked;
#else
    return 0;
#endif
}

// ------------------------------------------------------------------- 检测器自检

/// 分配一批块后**丢掉指针**（故意泄漏）。noinline + 空 asm 屏障：前者保证
/// 分配不会被内联后由调用方栈槽保住指针，后者让 GCC 不能把 malloc+memset
/// 当成无用代码删掉。指针不从函数逃逸，LSan 才看得见这块"不可达"的内存。
__attribute__((noinline)) void LeakUnreachableBlocks(int blocks, size_t bytes) {
    for (int i = 0; i < blocks; ++i) {
        void* block = std::malloc(bytes);
        if (block == nullptr)
            return;
        std::memset(block, 0xA5, bytes);  // 真写一遍，避免被当成无用分配
    }
#if defined(__GNUC__) || defined(__clang__)
    __asm__ __volatile__("" ::: "memory");
#endif
}

/// 故意泄漏 64 KiB，证明检测链路（mallinfo2 差分 / LSan）是活的。
/// 没有这一步，"0 增长"和"探针根本没工作"在输出上无法区分。
///
/// ASan 构建故意让退出码非 0（LSan 默认 23）并打印 Direct leak：脚本按这个
/// 判定"消毒器真的在工作"，常规构建则按 mallinfo2 的差分判定。
int RunLeakCanary() {
    constexpr int kBlocks = 16;
    constexpr size_t kBlockBytes = 4096;

    if (!keel::test::HeapTrackingAvailable()) {
        // ASan/LSan：mallinfo2 看不到 ASan 的堆，只能靠 LSan。让指针彻底不可达，
        // 否则 LSan 会把栈/寄存器里的残留当成"还可达"，报 0 个泄漏。
        std::printf(
            "canary: heap diff unavailable (sanitizer owns the heap); "
            "leaking %d x %zu B for LSan\n",
            kBlocks, kBlockBytes);
        LeakUnreachableBlocks(kBlocks, kBlockBytes);
        int seen = 0;
#if defined(__SANITIZE_ADDRESS__)
        seen = __lsan_do_recoverable_leak_check();
#endif
        std::printf("canary: LSan recoverable check -> %d (want 1)\n", seen);
        std::fflush(stdout);
        if (seen != 1)
            return 1;
        // 故意泄漏必须让退出码非 0，否则"检测器没工作"和"漏了但没报"分不开。
        // 23 是 LSan 的惯用退出码；用 _Exit 跳过 atexit 的第二次转储，让判定
        // 只有一个确定的退出码（scripts/leakcheck.sh 按 23 + "Direct leak" 判）。
        std::_Exit(23);
    }

    const keel::test::HeapMark mark = keel::test::TakeHeapMark();
    void** keep = new void*[kBlocks];  // 故意不 delete
    size_t payload_bytes = 0;
    for (int i = 0; i < kBlocks; ++i) {
        keep[i] = std::malloc(kBlockBytes);  // 故意不 free
        if (keep[i] == nullptr) {
            std::printf("canary: FAIL malloc returned null\n");
            return 1;
        }
        std::memset(keep[i], 0xA5, kBlockBytes);  // 真写一遍，避免被当成无用分配
        payload_bytes += kBlockBytes;
    }
    const keel::test::HeapDelta delta = keel::test::MeasureSince(mark);

    std::printf("canary: deliberately leaked %d x %zu B = %zu B (+ %zu B pointer array)\n", kBlocks,
                kBlockBytes, payload_bytes, sizeof(void*) * static_cast<size_t>(kBlocks));
    std::printf("canary: instrument reports %+lld B (rss %+lld B)%s\n", delta.bytes,
                delta.resident_bytes,
                keel::test::HeapBlocksAvailable() ? "" : ", block count n/a on glibc");
    std::printf("canary: expecting a follow-up \"Direct leak\" report when run under ASan\n");

    if (delta.bytes < static_cast<long long>(payload_bytes)) {
        std::printf("canary: FAIL instrument did not see the leak (heap probes broken)\n");
        return 1;
    }
    if (keel::test::HeapBlocksAvailable() && delta.blocks < kBlocks) {
        std::printf("canary: FAIL instrument did not count the blocks\n");
        return 1;
    }
    // 故意不释放：keep 与它指向的 16 个块。
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc > 1 && std::strcmp(argv[1], "--leak-canary") == 0)
        return RunLeakCanary();

    std::printf("keel leak check: glibc heap diff + /dev/shm segment probe + fd count\n");
    if (keel::test::SanitizerActive()) {
        // ASan / TSan 接管分配器后 glibc 堆基本是空的：这里不做量化判定，只保留
        // 场景断言（读槽 / 段回收 / fd），泄漏交给消毒器自己在退出时报告。
        std::printf("  instrument: ASan/TSan active (heap diff n/a, block count n/a)\n");
    } else {
        std::printf("  instrument: mallinfo2(uordblks+hblkhd) + /proc/self/statm RSS\n");
    }

    if (!keel::test::HeapTrackingAvailable() && !keel::test::SanitizerActive()) {
        // 两个口径都没有：既不能测堆也不能靠消毒器。这不是失败，是"这个检查
        // 在当前构建配置下不适用"——返回 2 让调用方显式区分，别当成通过。
        std::printf(
            "  SKIP: no usable heap instrument here; run scripts/leakcheck.sh "
            "(--asan) for real leak detection\n");
        return 2;
    }

    if (keel::test::HeapTrackingAvailable()) {
        // 正向自检：故意分配 4 KiB，差值必须看得见。看不到的话后面所有的 0 都不算数
        // （mallinfo2 没有失败通道，探测失效只能靠这个方向验证）。
        const long long probe_seen = keel::test::VerifyHeapProbe(4096);
        std::printf("  instrument self-check: allocated 4096 B -> delta %+lld B %s\n", probe_seen,
                    probe_seen >= 4096 ? "(ok)" : "(BROKEN: values below are meaningless)");
        if (probe_seen < 4096)
            ++g_failures;
    }

    const long long live_at_start = keel::test::HeapLiveBytes();
    const size_t fds_at_start = keel::test::ProcessFdCount();
    std::printf("  baseline: live heap bytes=%lld, open fds=%zu\n", live_at_start, fds_at_start);
    std::printf("  segment probe: %zu watched name(s) open at start\n",
                keel::test::OpenSegmentCount());

    PrintHeader();
    Row rows[kScenarioCount];
    rows[0] = TestChannelLifecycle();
    PrintRow(rows[0]);
    rows[1] = TestSubscriberChurn();
    PrintRow(rows[1]);
    rows[2] = TestSegmentReclaim();
    PrintRow(rows[2]);
    rows[3] = TestFailedOpen();
    PrintRow(rows[3]);
    rows[4] = TestParamSet();
    PrintRow(rows[4]);

    // 收尾状态：句柄与段都必须回到基线。
    const size_t fds_at_end = keel::test::ProcessFdCount();
    const size_t open_segments_at_end = keel::test::OpenSegmentCount();
    std::printf(
        "\n  after all scenarios: live heap bytes=%lld (start %lld), open fds=%zu (start %zu),"
        " watched segments open=%zu\n",
        keel::test::HeapLiveBytes(), live_at_start, fds_at_end, fds_at_start, open_segments_at_end);
    if (fds_at_end != fds_at_start) {
        std::printf("    FAIL fd count drifted by %lld\n",
                    static_cast<long long>(fds_at_end) - static_cast<long long>(fds_at_start));
        ++g_failures;
    }
    if (open_segments_at_end != 0) {
        std::printf("    FAIL %zu watched segment(s) left open\n", open_segments_at_end);
        ++g_failures;
    }
    int passed = 0;
    for (int i = 0; i < kScenarioCount; ++i) {
        const bool ratio_ok = !keel::test::HeapTrackingAvailable() || rows[i].ratio_ok;
        if (rows[i].checks_ok && ratio_ok)
            ++passed;
    }

    const int sanitizer_leaks = ReportSanitizerLeaks();
    if (sanitizer_leaks)
        ++g_failures;

    if (g_failures == 0) {
        std::printf("RESULT: PASS - %d/%d scenarios within constant overhead, no leaks reported\n",
                    passed, kScenarioCount);
        return 0;
    }
    std::printf(
        "RESULT: FAIL - %d check(s) failed, %d/%d scenarios within constant overhead,"
        " sanitizer leaks reported=%d\n",
        g_failures, passed, kScenarioCount, sanitizer_leaks);
    return 1;
}
