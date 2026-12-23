// Keel 服务发现测试：注册表语义 + 跨进程可见性 + 与段头交叉校验 + 崩溃回收。
//
// 覆盖：
//   1. 注册 3 条 → Find 逐条核对字段
//   2. List() 返回 3 条
//   3. 同名 Register 覆盖字段（表项数不变）
//   3b. 并发心跳期间 Find 不得 miss
//   4. Unregister 后 Find 返回 nullopt
//   5. Reap：只心跳一条 → 另一条被静默回收
//   6. 名字超长（> 63）→ false，不崩溃
//   7. 表满 → false，不崩溃，已有条目不受影响
//   8. 跨进程：父进程注册，子进程 Find 得到完全一致的字段；子进程析构不销毁段
//      8b. 多进程并发注册：3 个进程同时写同一块注册表，一条不丢、不重名
//   9. 交叉校验：用注册表里的 segment_bytes 打开段，段头布局必须一致；
//      注册表过期（布局被改 / 段大小被改）时 Verify 报 kStaleRegistry
//  10. 进程崩溃：子进程注册后被硬杀（没有 Unregister），父进程 Reap 回收
//  11. 生命周期：析构不销毁段；显式 Destroy 之后同名可重建
//
// 每个用例用独立的注册表名，互不干扰。退出码 0 表示全部通过。

#include "keel/discovery.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstddef>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include "xproc_tag.h"

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

using keel::ChannelOptions;
using keel::Delivery;
using keel::Publisher;
using keel::Subscriber;
using keel::disc::ChannelInfo;
using keel::disc::Registry;

// Reap 的阈值与等待时间要留足余量：Linux 的 CFS 时间片是几 ms 量级，
// SIGKILL 之后被杀进程还可能被父进程/调度器拖上一下，太紧会偶发假失败。
constexpr size_t kReapSilence = 100ull * 1000 * 1000;  // 100 ms
constexpr uint64_t kSleepForReap = 250;                // 250 ms

std::string UniqueName(const char* tag) {
    static uint64_t counter = 0;
    ++counter;
    const uint64_t tick =
        static_cast<uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    return XprocNamed(std::string("keel_disc_") + tag + "_" + std::to_string(tick) + "_" +
                      std::to_string(counter));
}

/// 构造一条注册信息。segment_bytes 按 Ring 布局算，和真实发布者一致。
ChannelInfo MakeInfo(const std::string& name, size_t payload, size_t depth, size_t max_subs,
                     int delivery, uint64_t pid, uint64_t heartbeat_ns) {
    ChannelInfo info;
    info.name = name;
    info.payload_bytes = payload;
    info.depth = depth;
    info.max_subscribers = max_subs;
    info.delivery = delivery;
    info.slot_bytes = payload;
    info.segment_bytes = static_cast<uint64_t>(
        keel::dp::Ring::RequiredBytes(depth, payload, keel::dp::WithDebugReaders(max_subs)));
    info.publisher_pid = pid;
    info.heartbeat_ns = heartbeat_ns;
    return info;
}

bool SameInfo(const ChannelInfo& a, const ChannelInfo& b) {
    return a.name == b.name && a.payload_bytes == b.payload_bytes && a.depth == b.depth &&
           a.max_subscribers == b.max_subscribers && a.delivery == b.delivery &&
           a.segment_bytes == b.segment_bytes && a.publisher_pid == b.publisher_pid &&
           a.heartbeat_ns == b.heartbeat_ns && a.slot_bytes == b.slot_bytes && a.header == b.header &&
           a.integrity == b.integrity && a.auth == b.auth;
}

void DumpInfo(const ChannelInfo& info) {
    std::printf("name=%s payload=%zu depth=%zu subs=%zu delivery=%d seg=%llu pid=%llu hb=%llu\n",
                info.name.c_str(), info.payload_bytes, info.depth, info.max_subscribers,
                info.delivery, static_cast<unsigned long long>(info.segment_bytes),
                static_cast<unsigned long long>(info.publisher_pid),
                static_cast<unsigned long long>(info.heartbeat_ns));
}

/// 字段级比对（比 CHECK(SameInfo(...)) 好诊断：失败时把两边都打出来）。
void ExpectSameInfo(const ChannelInfo& want, const std::optional<ChannelInfo>& got, int line) {
    if (got.has_value() && SameInfo(want, *got))
        return;
    std::printf("  FAIL %s:%d  info mismatch\n", __FILE__, line);
    std::printf("    want: ");
    DumpInfo(want);
    if (got.has_value()) {
        std::printf("    got : ");
        DumpInfo(*got);
    } else {
        std::printf("    got : <nullopt>\n");
    }
    ++g_failures;
}

#define EXPECT_INFO(want, got) ExpectSameInfo((want), (got), __LINE__)

void SleepMs(uint64_t ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

// ------------------------------------------------------------------ 子进程

/// 异步启动子进程并取回退出码（写法参考 tests/shm_ring_test.cc）。
class ChildProcess {
public:
    ChildProcess() = default;
    ~ChildProcess() { Kill(); }

    ChildProcess(const ChildProcess&) = delete;
    ChildProcess& operator=(const ChildProcess&) = delete;

    bool Start(const char* exe, const char* mode, const std::string& registry,
               const std::string& arg1 = std::string(), const std::string& arg2 = std::string());
    int Wait();   // 返回退出码；-1 表示等待失败
    void Kill();  // 硬杀并回收，确保进程真的不在了

private:
    long long pid_ = -1;
};

bool ChildProcess::Start(const char* exe, const char* mode, const std::string& registry,
                         const std::string& arg1, const std::string& arg2) {
    const pid_t pid = ::fork();
    if (pid < 0)
        return false;
    if (pid == 0) {
        ::execl(exe, exe, mode, registry.c_str(), arg1.c_str(), arg2.c_str(),
                static_cast<char*>(nullptr));
        ::_exit(127);
    }
    pid_ = static_cast<long long>(pid);
    return true;
}

int ChildProcess::Wait() {
    if (pid_ <= 0)
        return -1;
    int status = 0;
    ::waitpid(static_cast<pid_t>(pid_), &status, 0);
    pid_ = -1;
    if (WIFEXITED(status))
        return WEXITSTATUS(status);
    return -1;
}

void ChildProcess::Kill() {
    if (pid_ <= 0)
        return;
    ::kill(static_cast<pid_t>(pid_), SIGKILL);
    ::waitpid(static_cast<pid_t>(pid_), nullptr, 0);
    pid_ = -1;
}

// ------------------------------------------------- 跨进程用例共用的期望值

constexpr size_t kXPayload = 128;
constexpr size_t kXDepth = 16;
constexpr size_t kXSubs = 2;
constexpr int kXDelivery = 1;
constexpr uint64_t kXPid = 4242;
constexpr uint64_t kXHeartbeat = 777777;
constexpr size_t kXEntries = 8;

/// 子进程模式 1：只靠名字查注册表，核对字段。证明"参数来自注册表"这条路通了。
int RunFindChild(const char* registry_name, const char* channel) {
    // 故意传一个和父进程不同的表项上限：加入时应以段头记录的为准。
    auto reg = Registry::OpenOrCreate(registry_name, 64);
    if (!reg) {
        std::printf("[child] open registry failed\n");
        return 2;
    }
    if (reg->capacity() != kXEntries) {
        std::printf("[child] capacity=%zu, want %zu\n", reg->capacity(), kXEntries);
        return 3;
    }
    const auto info = reg->Find(channel);
    if (!info) {
        std::printf("[child] channel '%s' not found\n", channel);
        return 4;
    }
    if (info->name != channel || info->payload_bytes != kXPayload || info->depth != kXDepth ||
        info->max_subscribers != kXSubs || info->delivery != kXDelivery ||
        info->publisher_pid != kXPid || info->heartbeat_ns != kXHeartbeat ||
        info->segment_bytes !=
            static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(
                kXDepth, kXPayload, keel::dp::WithDebugReaders(kXSubs)))) {
        std::printf("[child] info mismatch: ");
        DumpInfo(*info);
        return 5;
    }
    if (reg->List().size() != 1 || reg->size() != 1) {
        std::printf("[child] expect exactly 1 entry, got list=%zu size=%zu\n", reg->List().size(),
                    reg->size());
        return 6;
    }
    std::printf("[child] found '%s' payload=%zu depth=%zu subs=%zu seg=%llu pid=%llu\n",
                info->name.c_str(), info->payload_bytes, info->depth, info->max_subscribers,
                static_cast<unsigned long long>(info->segment_bytes),
                static_cast<unsigned long long>(info->publisher_pid));
    // 注意：这里不 Destroy——段还被父进程使用，子进程只是"加入者"。
    return 0;
}

/// 子进程模式 2：注册两条后长睡，等父进程硬杀（模拟崩溃，没有 Unregister）。
int RunCrashChild(const char* registry_name) {
    auto reg = Registry::OpenOrCreate(registry_name, 64);
    if (!reg) {
        std::printf("[child] open registry failed\n");
        return 2;
    }
    const char* names[] = {"crash_a", "crash_b"};
    for (size_t i = 0; i < 2; ++i) {
        auto info = MakeInfo(names[i], 64, 8, 2, 0, 0, 0);  // hb=0 → 注册时刻兜底
        if (!reg->Register(info)) {
            std::printf("[child] register '%s' failed\n", names[i]);
            return 3;
        }
    }
    std::printf("[child] registered 2 channels, sleeping\n");
    std::fflush(stdout);
    std::this_thread::sleep_for(std::chrono::seconds(60));
    return 0;  // 正常情况下不会走到这里
}

/// 子进程模式 3：并发写入者。只注册、不改别的，退出时也不 Destroy。
int RunRegisterChild(const char* registry_name, const char* prefix, const char* count_text) {
    auto reg = Registry::OpenOrCreate(registry_name, 32);
    if (!reg) {
        std::printf("[child] open registry failed\n");
        return 2;
    }
    const int count = std::atoi(count_text);
    for (int i = 0; i < count; ++i) {
        const std::string name = std::string(prefix) + "_" + std::to_string(i);
        const auto info =
            MakeInfo(name, 64, 8, 2, 0, keel::disc::CurrentPid(), keel::disc::NowNs());
        if (!reg->Register(info)) {
            std::printf("[child] register '%s' failed\n", name.c_str());
            return 3;
        }
    }
    std::printf("[child] '%s' registered %d channels\n", prefix, count);
    return 0;
}

// ------------------------------------------------------------------ 用例

/// 1 + 2：注册 3 条、逐条核对、List 全量。
void TestRegisterAndFind() {
    std::printf("[case] register 3 / find / list\n");
    auto reg = Registry::OpenOrCreate(UniqueName("basic"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;
    CHECK(reg->size() == 0);
    CHECK(reg->capacity() == 8);

    const ChannelInfo want[3] = {
        MakeInfo(UniqueName("imu"), 64, 8, 2, 0, 1111, 10),
        MakeInfo(UniqueName("img"), 4096, 16, 4, 1, 2222, 20),
        MakeInfo(UniqueName("can"), 256, 4, 1, 0, 3333, 30),
    };
    for (size_t i = 0; i < 3; ++i)
        CHECK(reg->Register(want[i]));
    CHECK(reg->size() == 3);

    for (size_t i = 0; i < 3; ++i) {
        const auto found = reg->Find(want[i].name);
        CHECK(found.has_value());
        EXPECT_INFO(want[i], found);
    }

    const auto list = reg->List();
    CHECK(list.size() == 3);
    for (size_t i = 0; i < 3; ++i) {
        size_t hits = 0;
        for (const auto& item : list) {
            if (SameInfo(item, want[i]))
                ++hits;
        }
        CHECK(hits == 1);
    }
    CHECK(!reg->Find("no_such_channel").has_value());
    reg->Destroy();
}

/// 3：同名 Register 覆盖旧字段，且不会多出表项。
void TestUpdate() {
    std::printf("[case] update existing entry\n");
    auto reg = Registry::OpenOrCreate(UniqueName("upd"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    const std::string name = UniqueName("cam");
    const ChannelInfo before = MakeInfo(name, 64, 8, 2, 0, 1111, 10);
    const ChannelInfo after = MakeInfo(name, 1024, 32, 8, 1, 9999, 123456789);
    CHECK(reg->Register(before));
    CHECK(reg->size() == 1);
    CHECK(reg->Register(after));
    CHECK(reg->size() == 1);
    EXPECT_INFO(after, reg->Find(name));
    reg->Destroy();
}

/// 心跳占用槽位期间 Find 必须仍能看到条目，不能把 reserved 当成消失。
void TestFindDuringHeartbeat() {
    std::printf("[case] find during concurrent heartbeat\n");
    auto reg = Registry::OpenOrCreate(UniqueName("hbfind"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;
    const ChannelInfo info = MakeInfo(UniqueName("live"), 64, 8, 2, 0, 1111, keel::disc::NowNs());
    CHECK(reg->Register(info));
    std::atomic<bool> stop{false};
    std::thread beat([&]() {
        while (!stop.load(std::memory_order_relaxed)) {
            reg->Heartbeat(info.name);
        }
    });
    int misses = 0;
    for (int i = 0; i < 20000; ++i) {
        if (!reg->Find(info.name).has_value())
            ++misses;
    }
    stop.store(true, std::memory_order_relaxed);
    beat.join();
    CHECK(misses == 0);
    CHECK(reg->Find(info.name).has_value());
    reg->Destroy();
}

/// 4：注销。
void TestUnregister() {
    std::printf("[case] unregister\n");
    auto reg = Registry::OpenOrCreate(UniqueName("unreg"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    const ChannelInfo keep = MakeInfo(UniqueName("keep"), 64, 8, 2, 0, 1111, 10);
    const ChannelInfo drop = MakeInfo(UniqueName("drop"), 64, 8, 2, 0, 2222, 20);
    CHECK(reg->Register(keep));
    CHECK(reg->Register(drop));
    CHECK(reg->size() == 2);

    CHECK(reg->Unregister(drop.name));
    CHECK(!reg->Find(drop.name).has_value());
    CHECK(reg->size() == 1);
    EXPECT_INFO(keep, reg->Find(keep.name));
    CHECK(!reg->Unregister(drop.name));  // 再注销一次返回 false，不崩溃
    reg->Destroy();
}

/// 5：Reap 只回收心跳停掉的条目。
void TestReap() {
    std::printf("[case] reap by heartbeat\n");
    auto reg = Registry::OpenOrCreate(UniqueName("reap"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    const ChannelInfo alive = MakeInfo(UniqueName("alive"), 64, 8, 2, 0, 1111, keel::disc::NowNs());
    const ChannelInfo dead = MakeInfo(UniqueName("dead"), 64, 8, 2, 0, 2222, keel::disc::NowNs());
    CHECK(reg->Register(alive));
    CHECK(reg->Register(dead));
    SleepMs(kSleepForReap);  // 两条都过龄

    reg->Heartbeat(alive.name);  // 只给一条心跳
    CHECK(reg->Find(alive.name).has_value());
    CHECK(reg->size() == 2);

    // 心跳还在的这条不能被回收：先给一个很宽的阈值
    CHECK(reg->Reap(60ull * 1000 * 1000 * 1000) == 0);

    const size_t reaped = reg->Reap(kReapSilence);
    CHECK(reaped == 1);
    std::printf("  reaped=%zu (silence=%zu ms)\n", reaped, kReapSilence / 1000000);
    CHECK(reg->Find(dead.name) == std::nullopt);
    CHECK(reg->Find(alive.name).has_value());
    CHECK(reg->size() == 1);
    CHECK(reg->Reap(kReapSilence) == 0);  // 幂等：再扫一次没有新尸体
    reg->Destroy();
}

/// 6：名字长度边界。
void TestNameLimit() {
    std::printf("[case] name length limit\n");
    auto reg = Registry::OpenOrCreate(UniqueName("name"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    // 段内是 char name[64]，要留 1 字节 NUL，所以可用长度上限是 63。
    const std::string max_ok(keel::disc::kMaxNameLength, 'y');
    const std::string too_long(keel::disc::kMaxNameBytes + 16, 'x');
    CHECK(too_long.size() > keel::disc::kMaxNameBytes);
    CHECK(reg->Register(MakeInfo(max_ok, 64, 8, 2, 0, 1111, 10)));
    CHECK(!reg->Register(MakeInfo(too_long, 64, 8, 2, 0, 2222, 20)));
    // 64 字节刚好放不下（NUL 没地方）——同样拒绝，不做截断。
    const std::string exactly64(keel::disc::kMaxNameBytes, 'z');
    CHECK(!reg->Register(MakeInfo(exactly64, 64, 8, 2, 0, 4444, 40)));
    CHECK(reg->size() == 1);
    CHECK(reg->Find(max_ok).has_value());
    CHECK(!reg->Find(too_long).has_value());
    // 空名字也拒绝
    CHECK(!reg->Register(MakeInfo(std::string(), 64, 8, 2, 0, 3333, 30)));
    reg->Destroy();
}

/// 7：表满。
void TestTableFull() {
    std::printf("[case] table full\n");
    const size_t kEntries = 4;
    auto reg = Registry::OpenOrCreate(UniqueName("full"), kEntries);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    ChannelInfo first;
    for (size_t i = 0; i < kEntries; ++i) {
        const auto info = MakeInfo(UniqueName("slot"), 64, 8, 2, 0, 1000 + i, 10 + i);
        if (i == 0)
            first = info;
        CHECK(reg->Register(info));
    }
    CHECK(reg->size() == kEntries);
    CHECK(!reg->Register(MakeInfo(UniqueName("overflow"), 64, 8, 2, 0, 9999, 99)));
    CHECK(reg->size() == kEntries);
    CHECK(reg->Find(first.name).has_value());  // 已有条目没被破坏

    // 表满只挡住新名字，同名覆盖仍然可以（发布者重启不会因为表满而失败）。
    first.payload_bytes = 512;
    first.depth = 32;
    first.segment_bytes = static_cast<uint64_t>(keel::dp::Ring::RequiredBytes(32, 512, 2));
    CHECK(reg->Register(first));
    EXPECT_INFO(first, reg->Find(first.name));
    reg->Destroy();
}

/// 8：跨进程可见性。
void TestCrossProcess(const char* exe) {
    std::printf("[case] cross process find\n");
    const std::string reg_name = UniqueName("xproc");
    auto reg = Registry::OpenOrCreate(reg_name, kXEntries);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    const std::string channel = UniqueName("ch");
    const ChannelInfo info =
        MakeInfo(channel, kXPayload, kXDepth, kXSubs, kXDelivery, kXPid, kXHeartbeat);
    CHECK(reg->Register(info));

    ChildProcess child;
    CHECK(child.Start(exe, "find", reg_name, channel));
    const int code = child.Wait();
    std::printf("  child exit=%d\n", code);
    CHECK(code == 0);
    if (code != 0)
        std::printf("  FAIL %s:%d  cross-process find returned %d\n", __FILE__, __LINE__, code);

    // 子进程只是"加入者"：它退出不能销毁段，父进程这边必须完好。
    CHECK(reg->valid());
    EXPECT_INFO(info, reg->Find(channel));
    reg->Destroy();
}

/// 8b：多个进程并发注册（每个进程一条独立的写路径，槽位靠 CAS 抢）。
/// 单进程测试证明不了这一点：竞态只有在"两个地址空间同时写同一块段"时才会暴露。
void TestConcurrentWriters(const char* exe) {
    std::printf("[case] concurrent multi-process writers\n");
    const std::string reg_name = UniqueName("multi");
    const size_t kWorkers = 3;
    const int kPerWorker = 4;
    auto reg = Registry::OpenOrCreate(reg_name, 32);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    ChildProcess workers[3];
    for (size_t w = 0; w < kWorkers; ++w) {
        const std::string prefix = "w" + std::to_string(w);
        CHECK(workers[w].Start(exe, "register", reg_name, prefix, std::to_string(kPerWorker)));
    }
    for (size_t w = 0; w < kWorkers; ++w) {
        const int code = workers[w].Wait();
        std::printf("  worker %zu exit=%d\n", w, code);
        CHECK(code == 0);
    }

    // 一个都不能少、也不能多：跨进程 CAS 抢槽不能丢条目，也不能写出重名。
    CHECK(reg->size() == static_cast<size_t>(kWorkers) * static_cast<size_t>(kPerWorker));
    for (size_t w = 0; w < kWorkers; ++w) {
        for (int i = 0; i < kPerWorker; ++i) {
            const std::string name = "w" + std::to_string(w) + "_" + std::to_string(i);
            const auto found = reg->Find(name);
            CHECK(found.has_value());
            if (found)
                CHECK(found->name == name && found->payload_bytes == 64 && found->depth == 8);
        }
    }
    CHECK(reg->List().size() == reg->size());
    reg->Destroy();
}

/// 9：注册表 vs 段头交叉校验（含注册表过期场景）。
void TestCrossCheckWithSegment() {
    std::printf("[case] cross check with ring header\n");
    const std::string channel = UniqueName("ch");

    ChannelOptions opts;
    opts.name = channel;
    opts.payload_bytes = 128;
    opts.depth = 8;
    opts.max_subscribers = 2;
    opts.delivery = Delivery::kQueue;

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub)
        return;

    auto reg = Registry::OpenOrCreate(UniqueName("xcheck"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    const ChannelInfo info = keel::disc::FromOptions(opts);
    CHECK(reg->Register(info));
    const auto found = reg->Find(channel);
    CHECK(found.has_value());
    if (!found)
        return;

    // (a) 用注册表里的 segment_bytes 打开段，段头布局必须与注册表完全一致。
    auto seg = keel::pal::ShmSegment::Open(keel::detail::SegmentName(channel),
                                           static_cast<size_t>(found->segment_bytes));
    CHECK(seg.has_value());
    if (seg) {
        const auto layout = keel::dp::Ring::Inspect(seg->data(), seg->size());
        CHECK(layout.valid);
        CHECK(layout.slot_count == found->depth);
        CHECK(layout.slot_size == (found->slot_bytes != 0 ? found->slot_bytes : found->payload_bytes));
        CHECK(layout.max_readers == keel::dp::WithDebugReaders(found->max_subscribers));
        CHECK(layout.app_readers == found->max_subscribers);
    }
    const auto verified = keel::disc::Verify(*found);
    CHECK(verified.status == keel::disc::VerifyStatus::kOk);
    if (!verified.ok())
        std::printf("  verify=%s\n", keel::disc::VerifyStatusName(verified.status));

    // (b) 订阅端只靠发现结果就能打开通道——这正是发现机制存在的意义。
    const auto sub_opts = keel::disc::ToSubscriberOptions(*found);
    auto sub = Subscriber::Open(sub_opts);
    CHECK(sub.has_value());
    if (sub) {
        uint8_t payload[128] = {};
        CHECK(pub->Publish(payload, sizeof(payload)));
        const auto st = sub->Read(payload, sizeof(payload));
        CHECK(st == keel::dp::ReadStatus::kOk);
    }

    // (c) 注册表过期 A：布局字段与段头不符（段头是权威）。
    ChannelInfo stale = *found;
    stale.depth = 32;
    stale.max_subscribers = 4;
    CHECK(reg->Register(stale));
    const auto stale_result = keel::disc::Verify(*reg->Find(channel));
    CHECK(stale_result.status == keel::disc::VerifyStatus::kStaleRegistry);
    CHECK(stale_result.actual.slot_count == 8);  // 从段头读到的真实值
    CHECK(!stale_result.ok());

    // (d) 注册表过期 B：布局字段对，但 segment_bytes 记错（映射会失败）。
    ChannelInfo stale_size = *found;
    stale_size.segment_bytes += 4096;
    CHECK(reg->Register(stale_size));
    const auto stale_size_result = keel::disc::Verify(*reg->Find(channel));
    CHECK(stale_size_result.status == keel::disc::VerifyStatus::kStaleRegistry);

    // (e) 修正记录后恢复一致；段不存在时单独报告 kNoSegment。
    CHECK(reg->Register(*found));
    CHECK(keel::disc::Verify(*found).status == keel::disc::VerifyStatus::kOk);
    const ChannelInfo ghost = MakeInfo(UniqueName("ghost"), 64, 8, 2, 0, 1, 1);
    CHECK(keel::disc::Verify(ghost).status == keel::disc::VerifyStatus::kNoSegment);
    reg->Destroy();
}

/// header + auth + integrity 通道：发现结果必须能还原布局，订阅端只凭名字 Open。
void TestHeaderAuthDiscovery() {
    std::printf("[case] header auth integrity discovery\n");
    const std::string channel = UniqueName("hai");
    std::vector<std::byte> key(keel::e2e::kAuthKeySize, std::byte{0x5a});

    ChannelOptions opts;
    opts.name = channel;
    opts.payload_bytes = 64;
    opts.depth = 8;
    opts.max_subscribers = 2;
    opts.delivery = Delivery::kQueue;
    opts.header = true;
    opts.integrity = keel::Integrity::kOn;
    opts.auth = keel::e2e::AuthMode::kMac64;
    opts.auth_key = key.data();
    opts.auth_key_size = key.size();

    auto pub = Publisher::Create(opts);
    CHECK(pub.has_value());
    if (!pub)
        return;

    auto reg = Registry::OpenOrCreate(UniqueName("hai_reg"), 8);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    const ChannelInfo info = keel::disc::FromOptions(opts);
    CHECK(info.header);
    CHECK(info.integrity);
    CHECK(info.auth == static_cast<int>(keel::e2e::AuthMode::kMac64));
    CHECK(info.slot_bytes > info.payload_bytes);
    CHECK(reg->Register(info));
    const auto found = reg->Find(channel);
    CHECK(found.has_value());
    if (!found)
        return;
    CHECK(found->header);
    CHECK(found->integrity);
    CHECK(found->slot_bytes == info.slot_bytes);
    CHECK(keel::disc::Verify(*found).status == keel::disc::VerifyStatus::kOk);

    auto sub_opts = keel::disc::ToSubscriberOptions(*found);
    sub_opts.auth_key = key.data();
    sub_opts.auth_key_size = key.size();
    auto sub = Subscriber::Open(sub_opts);
    CHECK(sub.has_value());
    if (sub) {
        uint8_t payload[64] = {1, 2, 3, 4};
        CHECK(pub->Publish(payload, sizeof(payload)));
        uint8_t out[64] = {};
        size_t n = 0;
        CHECK(sub->Read(out, sizeof(out), nullptr, &n) == keel::dp::ReadStatus::kOk);
        CHECK(n == sizeof(payload));
        CHECK(out[0] == 1);
    }
    reg->Destroy();
}

void TestNotifyEncryptDiscovery() {
    std::printf("[case] notify encrypt discovery\n");
    const std::string notify_name = UniqueName("ntf");
    ChannelOptions notify_opts;
    notify_opts.name = notify_name;
    notify_opts.payload_bytes = 32;
    notify_opts.depth = 4;
    notify_opts.max_subscribers = 2;
    notify_opts.notify = true;
    auto notify_pub = Publisher::Create(notify_opts);
    CHECK(notify_pub.has_value());
    auto notify_reg = Registry::OpenOrCreate(UniqueName("ntf_reg"), 8);
    CHECK(notify_reg != nullptr);
    if (notify_pub && notify_reg) {
        const ChannelInfo info = keel::disc::FromOptions(notify_opts);
        CHECK(info.notify);
        CHECK(notify_reg->Register(info));
        const auto found = notify_reg->Find(notify_name);
        CHECK(found.has_value());
        if (found) {
            CHECK(found->notify);
            auto sub = Subscriber::Open(keel::disc::ToSubscriberOptions(*found));
            CHECK(sub.has_value());
            if (sub) {
                uint8_t payload[32] = {9};
                CHECK(notify_pub->Publish(payload, sizeof(payload)));
                CHECK(sub->WaitNotify(100ull * 1000 * 1000));
                uint8_t out[32] = {};
                CHECK(sub->Read(out, sizeof(out)) == keel::dp::ReadStatus::kOk);
                CHECK(out[0] == 9);
            }
        }
        notify_reg->Destroy();
    }

    const std::string enc_name = UniqueName("enc");
    uint8_t key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    ChannelOptions enc_opts;
    enc_opts.name = enc_name;
    enc_opts.payload_bytes = 16;
    enc_opts.depth = 4;
    enc_opts.max_subscribers = 2;
    enc_opts.encrypt = true;
    enc_opts.encrypt_key = reinterpret_cast<const std::byte*>(key);
    enc_opts.encrypt_key_size = 16;
    auto enc_pub = Publisher::Create(enc_opts);
    CHECK(enc_pub.has_value());
    auto enc_reg = Registry::OpenOrCreate(UniqueName("enc_reg"), 8);
    CHECK(enc_reg != nullptr);
    if (enc_pub && enc_reg) {
        const ChannelInfo info = keel::disc::FromOptions(enc_opts);
        CHECK(info.encrypt);
        CHECK(enc_reg->Register(info));
        const auto found = enc_reg->Find(enc_name);
        CHECK(found.has_value());
        if (found) {
            CHECK(found->encrypt);
            auto missing = keel::disc::ToSubscriberOptions(*found);
            CHECK(!Subscriber::Open(missing).has_value());
            missing.encrypt_key = enc_opts.encrypt_key;
            missing.encrypt_key_size = 16;
            auto sub = Subscriber::Open(missing);
            CHECK(sub.has_value());
            if (sub) {
                uint8_t payload[16];
                std::memset(payload, 0x5A, sizeof(payload));
                CHECK(enc_pub->Publish(payload, sizeof(payload)));
                uint8_t out[16] = {};
                CHECK(sub->Read(out, sizeof(out)) == keel::dp::ReadStatus::kOk);
                CHECK(std::memcmp(out, payload, sizeof(payload)) == 0);
            }
        }
        enc_reg->Destroy();
    }
}

/// 10：发布者进程崩溃后被回收（没有 Unregister，也没有析构）。
void TestCrashReap(const char* exe) {
    std::printf("[case] crashed publisher reaped\n");
    const std::string reg_name = UniqueName("crash");
    auto reg = Registry::OpenOrCreate(reg_name, kXEntries);
    CHECK(reg != nullptr);
    if (!reg)
        return;

    ChildProcess child;
    CHECK(child.Start(exe, "crash", reg_name));

    // 等子进程把它那两条登记完。
    const char* names[] = {"crash_a", "crash_b"};
    bool seen = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (std::chrono::steady_clock::now() < deadline) {
        if (reg->Find(names[0]).has_value() && reg->Find(names[1]).has_value()) {
            seen = true;
            break;
        }
        SleepMs(5);
    }
    CHECK(seen);
    CHECK(reg->size() == 2);
    if (!seen) {
        child.Kill();
        reg->Destroy();
        return;
    }

    child.Kill();            // SIGKILL：进程直接消失，没有析构、没有 Unregister
    SleepMs(kSleepForReap);  // 心跳停了，超过阈值
    const size_t reaped = reg->Reap(kReapSilence);
    CHECK(reaped == 2);
    std::printf("  hard-killed publisher, reaped=%zu stale entries\n", reaped);
    CHECK(reg->size() == 0);
    CHECK(!reg->Find(names[0]).has_value());
    CHECK(!reg->Find(names[1]).has_value());
    reg->Destroy();
}

/// 11：生命周期（析构不销毁段 / 显式 Destroy 之后同名可重建）。
void TestLifecycle() {
    std::printf("[case] lifecycle\n");
    const std::string reg_name = UniqueName("life");
    auto creator = Registry::OpenOrCreate(reg_name, 4);
    CHECK(creator != nullptr);
    if (!creator)
        return;

    const ChannelInfo info = MakeInfo(UniqueName("life_ch"), 64, 8, 2, 0, 4321, 10);
    CHECK(creator->Register(info));

    {
        // 第二个"进程"加入：看到的是同一份表。
        auto joiner = Registry::OpenOrCreate(reg_name, 4);
        CHECK(joiner != nullptr);
        if (joiner) {
            CHECK(joiner->capacity() == 4);
            EXPECT_INFO(info, joiner->Find(info.name));
        }
        // joiner 析构：不能 unlink 段，创建者那边必须照常工作。
    }
    CHECK(creator->valid());
    EXPECT_INFO(info, creator->Find(info.name));

    // 最后一个进程显式销毁：magic 清零，本对象后续调用安全地失败而不是崩。
    creator->Destroy();
    CHECK(!creator->valid());
    CHECK(!creator->Find(info.name).has_value());
    CHECK(creator->List().empty());
    CHECK(creator->size() == 0);
    CHECK(!creator->Register(info));
    creator->Destroy();  // 幂等
    creator.reset();

    // 段已销毁 → 同名重新创建，且是全新的空表。
    auto fresh = Registry::OpenOrCreate(reg_name, 4);
    CHECK(fresh != nullptr);
    if (fresh) {
        CHECK(fresh->size() == 0);
        CHECK(fresh->capacity() == 4);
        fresh->Destroy();
    }
}

int RunAll(const char* exe) {
    TestRegisterAndFind();
    TestUpdate();
    TestFindDuringHeartbeat();
    TestUnregister();
    TestReap();
    TestNameLimit();
    TestTableFull();
    TestCrossProcess(exe);
    TestConcurrentWriters(exe);
    TestCrossCheckWithSegment();
    TestHeaderAuthDiscovery();
    TestNotifyEncryptDiscovery();
    TestCrashReap(exe);
    TestLifecycle();

    if (g_failures == 0) {
        std::printf("\nall discovery tests passed\n");
        return 0;
    }
    std::printf("\n%d failure(s)\n", g_failures);
    return 1;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "find") == 0)
        return RunFindChild(argv[2], argv[3]);
    if (argc >= 3 && std::strcmp(argv[1], "crash") == 0)
        return RunCrashChild(argv[2]);
    if (argc >= 5 && std::strcmp(argv[1], "register") == 0)
        return RunRegisterChild(argv[2], argv[3], argv[4]);
    return RunAll(argv[0]);
}
