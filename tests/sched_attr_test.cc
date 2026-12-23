// sched_attr_test.cc —— 创建期线程属性（栈 / SCHED_FIFO / SCHED_RR）、nice、降级语义。
//
// 这条测试补的是执行器映射层原先逐条警告 "Scheduler 表达不了" 的三项：
//   policy=rr、nice、stack_kb。现在的落点是：
//     - stack_kb：pthread_attr_setstacksize，**在 pthread_create 之前**；
//     - policy=fifo/rr：pthread_attr_setinheritsched(PTHREAD_EXPLICIT_SCHED) +
//       pthread_attr_setschedpolicy + pthread_attr_setschedparam，同样在创建之前；
//     - nice：没有 pthread_attr_t 表达方式（sched_param 只有 sched_priority），
//       只能在线程入口第一件事 setpriority，仍早于第一次 Step()。
//
// 判据分四类，严格区分"实现坏了"与"环境做不到"：
//   1. [1] 栈大小：256 KiB / 1 MiB 两条线程，在组件里用 pthread_getattr_np 读回，
//      必须**恰好等于**请求值；不设 stack_kb 的对照组必须是平台默认（≠ 请求值）。
//   2. [2] 创建期属性的**结构证据**：ConfigureThreadAttributes 之后直接读
//      pthread_attr_t 的 stacksize / inheritsched / schedpolicy / schedparam。
//      这一项不需要任何特权，因此"属性在 create 之前就设好"是永远可验证的。
//   3. [3] 非特权降级：attr 带 SCHED_RR 时非 root 的 pthread_create 会**直接**
//      返回 EPERM（不是建好再 set 失败）。Start() 必须成功、线程照跑、
//      create_error == EPERM、priority_applied == false。create_error 这个字段
//      本身就是"创建期属性真的进了 attr"的证据：默认属性的 pthread_create 永远
//      不会返回 EPERM。
//   4. [4] 第一拍：组件第一次 Step() 里读 pthread_getschedparam。有 CAP_SYS_NICE
//      时必须是请求的实时策略；没有时打 [skip]（并把"第一拍确实是 SCHED_OTHER"
//      钉住——降级必须是完整的，不能出现"半实时"状态）。
//
// [skip] 的约定与 rt_test / scheduler_test 一致：能力不可用不算失败。
// 判断依据是**实测结果**（create_error / priority_at_create），不是 geteuid，
// 因为 RLIMIT_RTPRIO > 0 时非 root 也能设实时优先级。
//
// 退出码 0 表示全部通过。

#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1  // pthread_getattr_np / pthread_setname_np 等 GNU 扩展
#endif

#include "keel/deployment.h"
#include "keel/executor_plan.h"
#include "keel/scheduler.h"

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>

namespace {

using keel::SchedPolicy;
using keel::ScheduleConfig;
using keel::Scheduler;

int g_checks = 0;
int g_failures = 0;
int g_skips = 0;

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        ++g_failures;
        std::printf("[FAIL] %s:%d %s\n", __FILE__, line, expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

#define CHECK_EQ(a, b)                                                                         \
    do {                                                                                       \
        const long long value_a = static_cast<long long>(a);                                   \
        const long long value_b = static_cast<long long>(b);                                   \
        ++g_checks;                                                                            \
        if (value_a != value_b) {                                                              \
            ++g_failures;                                                                      \
            std::printf("[FAIL] %s:%d  %s == %s (%lld vs %lld)\n", __FILE__, __LINE__, #a, #b, \
                        value_a, value_b);                                                     \
        }                                                                                      \
    } while (0)

void Skip(const std::string& why) {
    ++g_skips;
    std::printf("       [skip] %s\n", why.c_str());
}

// ---------------------------------------------------------------- 平台小工具

/// 当前线程真实的栈大小（KiB）。pthread_getattr_np 是 GNU 扩展，但读的是内核/
/// libc 给这条线程登记的值——"我请求了 256 KiB"和"这条线程真的是 256 KiB"是两件事。
size_t CurrentThreadStackKb() {
    pthread_attr_t attr;
    if (::pthread_attr_init(&attr) != 0) {
        return 0;
    }
    size_t bytes = 0;
    if (::pthread_getattr_np(::pthread_self(), &attr) == 0) {
        (void)::pthread_attr_getstacksize(&attr, &bytes);
    }
    ::pthread_attr_destroy(&attr);
    return bytes / 1024;
}

/// 当前线程此刻的调度策略 + sched_priority。失败时返回 SCHED_OTHER / 0。
void CurrentSched(int* policy, int* priority) {
    int current_policy = SCHED_OTHER;
    sched_param param{};
    if (::pthread_getschedparam(::pthread_self(), &current_policy, &param) == 0) {
        *policy = current_policy;
        *priority = param.sched_priority;
        return;
    }
    *policy = SCHED_OTHER;
    *priority = 0;
}

/// 当前线程此刻的 nice 值。getpriority 的 -1 既是合法值也是错误哨兵，必须读 errno。
int CurrentNice(int* error) {
    errno = 0;
    const int nice = ::getpriority(PRIO_PROCESS, 0);
    const int code = errno;
    if (error != nullptr) {
        *error = code;
    }
    return code == 0 ? nice : 0;
}

const char* PolicyText(int policy) {
    switch (policy) {
        case SCHED_OTHER:
            return "SCHED_OTHER";
        case SCHED_FIFO:
            return "SCHED_FIFO";
        case SCHED_RR:
            return "SCHED_RR";
        default:
            break;
    }
    return "其它策略";
}

/// 第一次 Step() 就把当时的调度状态记下来——这就是"第一拍"的实证。
/// 之后不再采样：这个测试要证明的是**入口即正确**，不是"跑一会儿之后正确"。
class FirstTickProbe : public keel::Component {
public:
    bool Step() override {
        if (calls.fetch_add(1, std::memory_order_acq_rel) == 0) {
            int policy = SCHED_OTHER;
            int priority = 0;
            CurrentSched(&policy, &priority);
            int nice_error = 0;
            const int nice = CurrentNice(&nice_error);
            first_policy.store(policy, std::memory_order_release);
            first_priority.store(priority, std::memory_order_release);
            first_nice.store(nice_error == 0 ? nice : 0, std::memory_order_release);
            first_nice_ok.store(nice_error == 0, std::memory_order_release);
            first_stack_kb.store(CurrentThreadStackKb(), std::memory_order_release);
            probed.store(true, std::memory_order_release);
        }
        return true;
    }

    std::atomic<int> calls{0};          // Step 被调用的次数
    std::atomic<int> first_policy{-1};  // 第一拍的调度策略（-1 = 没采到）
    std::atomic<int> first_priority{0};
    std::atomic<int> first_nice{0};
    std::atomic<bool> first_nice_ok{false};
    std::atomic<size_t> first_stack_kb{0};
    std::atomic<bool> probed{false};
};

ScheduleConfig MakeConfig(const char* name, double rate_hz = 1000.0) {
    ScheduleConfig config;
    config.name = name;
    config.rate_hz = rate_hz;
    return config;
}

// ---------------------------------------------------------------- 1. 栈大小

void TestStackSizeFromAttr() {
    std::printf(
        "[1] 栈大小：stack_kb 在 pthread_create 之前生效（组件内 pthread_getattr_np 读回）\n");

    std::vector<ScheduleConfig> configs;
    configs.push_back(MakeConfig("thin_256k"));
    configs.back().stack_kb = 256;
    configs.push_back(MakeConfig("fat_1m"));
    configs.back().stack_kb = 1024;
    configs.push_back(MakeConfig("default_stack"));  // 0 = 平台默认，对照组

    Scheduler scheduler(configs);
    std::vector<FirstTickProbe*> probes;
    for (size_t i = 0; i < configs.size(); ++i) {
        auto component = std::make_unique<FirstTickProbe>();
        probes.push_back(component.get());
        CHECK(scheduler.SetComponent(i, std::move(component)));
    }
    CHECK(scheduler.Start());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const std::vector<Scheduler::Stats> stats = scheduler.stats();
    scheduler.Stop();

    CHECK_EQ(stats.size(), 3u);
    if (probes.size() != 3u) {
        return;
    }
    for (size_t i = 0; i < probes.size(); ++i) {
        std::printf("       %-13s 请求 stack_kb=%-5zu 实测=%-5zu KiB  steps=%llu\n",
                    configs[i].name.c_str(), configs[i].stack_kb,
                    probes[i]->first_stack_kb.load(std::memory_order_acquire),
                    static_cast<unsigned long long>(stats[i].steps));
        CHECK(probes[i]->probed.load(std::memory_order_acquire));
        CHECK(stats[i].steps > 0u);
    }

    // 关键判据：请求多少就是多少（glibc 对 256 KiB / 1 MiB 这类页对齐值不做取整）。
    //
    // 这个精确值成立的前提是**进程里还没有更大的空闲栈块**：glibc 会把退出线程的
    // 栈放进缓存，之后把更大的缓存块复用给较小的请求（见 [3] 的说明与 docs/42 §2.4）。
    // 本用例是 main 里第一个建线程的地方，所以 thin_256k 一定拿到新映射的 256 KiB。
    CHECK_EQ(probes[0]->first_stack_kb.load(std::memory_order_acquire), 256u);
    CHECK_EQ(probes[1]->first_stack_kb.load(std::memory_order_acquire), 1024u);
    // 对照组：不设 stack_kb 的线程必须是平台默认（glibc 8 MiB），不能"碰巧 256"。
    const size_t default_kb = probes[2]->first_stack_kb.load(std::memory_order_acquire);
    CHECK(default_kb > 1024u);
    CHECK(default_kb != 256u);

    // 主线程（创建者）的栈没有被这些 attr 影响。
    const size_t main_kb = CurrentThreadStackKb();
    std::printf("       main thread stack=%zu KiB（不受 worker 的 attr 影响）\n", main_kb);
    CHECK(main_kb != 256u);
}

// ---------------------------------------------------------------- 2. 创建期属性结构证据

void TestAttributeConstruction() {
    std::printf("[2] 创建期属性：ConfigureThreadAttributes 之后 attr 里的内容（不需要特权）\n");

    // ---- fifo：栈 + EXPLICIT_SCHED + 策略 + 优先级，四项都要在 create 之前 ----
    ScheduleConfig fifo = MakeConfig("fifo_attr");
    fifo.policy = SchedPolicy::kFifo;
    fifo.priority = 80;
    fifo.stack_kb = 512;

    pthread_attr_t attr;
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(keel::ConfigureThreadAttributes(fifo, &attr), 0);

    size_t stack_bytes = 0;
    CHECK_EQ(::pthread_attr_getstacksize(&attr, &stack_bytes), 0);
    CHECK_EQ(stack_bytes, 512u * 1024u);

    int inheritsched = -1;
    CHECK_EQ(::pthread_attr_getinheritsched(&attr, &inheritsched), 0);
    CHECK_EQ(inheritsched, PTHREAD_EXPLICIT_SCHED);

    int policy = -1;
    CHECK_EQ(::pthread_attr_getschedpolicy(&attr, &policy), 0);
    CHECK_EQ(policy, SCHED_FIFO);

    sched_param param{};
    CHECK_EQ(::pthread_attr_getschedparam(&attr, &param), 0);
    CHECK_EQ(param.sched_priority, 80);
    ::pthread_attr_destroy(&attr);

    // ---- rr：同一套 attr，只有策略不同 ----
    ScheduleConfig rr = MakeConfig("rr_attr");
    rr.policy = SchedPolicy::kRr;
    rr.priority = 40;
    rr.stack_kb = 128;
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(keel::ConfigureThreadAttributes(rr, &attr), 0);
    CHECK_EQ(::pthread_attr_getstacksize(&attr, &stack_bytes), 0);
    CHECK_EQ(stack_bytes, 128u * 1024u);
    policy = -1;
    CHECK_EQ(::pthread_attr_getschedpolicy(&attr, &policy), 0);
    CHECK_EQ(policy, SCHED_RR);
    param = sched_param{};
    CHECK_EQ(::pthread_attr_getschedparam(&attr, &param), 0);
    CHECK_EQ(param.sched_priority, 40);
    ::pthread_attr_destroy(&attr);

    // ---- other：栈照样设；但**不**强制 EXPLICIT_SCHED（继承创建者的策略，
    //      这是 std::thread 的既有语义，也避免把 RT 父线程的工作线程悄悄降级）----
    ScheduleConfig other = MakeConfig("other_attr");
    other.policy = SchedPolicy::kOther;
    other.nice = 5;
    other.stack_kb = 256;
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(keel::ConfigureThreadAttributes(other, &attr), 0);
    CHECK_EQ(::pthread_attr_getstacksize(&attr, &stack_bytes), 0);
    CHECK_EQ(stack_bytes, 256u * 1024u);
    inheritsched = -1;
    CHECK_EQ(::pthread_attr_getinheritsched(&attr, &inheritsched), 0);
    CHECK_EQ(inheritsched, PTHREAD_INHERIT_SCHED);
    policy = -1;
    CHECK_EQ(::pthread_attr_getschedpolicy(&attr, &policy), 0);
    CHECK_EQ(policy, SCHED_OTHER);
    ::pthread_attr_destroy(&attr);

    // ---- 非法栈（> 1 GiB）在写 attr 之前就被挡住，不会溢出成一个小栈 ----
    ScheduleConfig absurd = MakeConfig("absurd_stack");
    absurd.stack_kb = keel::kMaxThreadStackKb + 1;
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(keel::ConfigureThreadAttributes(absurd, &attr), EINVAL);
    ::pthread_attr_destroy(&attr);

    // ---- 0 = 平台默认：不调用 setstacksize，读回的是 libc 的默认值 ----
    ScheduleConfig plain = MakeConfig("plain_attr");
    CHECK_EQ(::pthread_attr_init(&attr), 0);
    CHECK_EQ(keel::ConfigureThreadAttributes(plain, &attr), 0);
    size_t default_bytes = 0;
    CHECK_EQ(::pthread_attr_getstacksize(&attr, &default_bytes), 0);
    std::printf("       stack_kb=0 时 attr 的栈默认值 = %zu KiB（不主动改）\n",
                default_bytes / 1024);
    CHECK(default_bytes != 256u * 1024u);
    ::pthread_attr_destroy(&attr);
}

// ---------------------------------------------------------------- 3. 非特权降级

void TestRealtimeDegradeInsteadOfFail() {
    std::printf("[3] SCHED_FIFO/RR + 非特权：pthread_create EPERM 只降级，不失败\n");

    std::vector<ScheduleConfig> configs;
    configs.push_back(MakeConfig("fifo_40"));
    configs.back().policy = SchedPolicy::kFifo;
    configs.back().priority = 40;
    configs.back().stack_kb = 256;
    configs.push_back(MakeConfig("rr_40"));
    configs.back().policy = SchedPolicy::kRr;
    configs.back().priority = 40;
    configs.back().stack_kb = 256;

    Scheduler scheduler(configs);
    std::vector<FirstTickProbe*> probes;
    for (size_t i = 0; i < configs.size(); ++i) {
        auto component = std::make_unique<FirstTickProbe>();
        probes.push_back(component.get());
        CHECK(scheduler.SetComponent(i, std::move(component)));
    }
    // 关键：Start() 必须成功。权限不足不是配置错误，绝不能变成启动失败。
    CHECK(scheduler.Start());
    CHECK(scheduler.start_error().empty());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    const std::vector<Scheduler::Stats> stats = scheduler.stats();
    scheduler.Stop();

    CHECK_EQ(stats.size(), 2u);
    if (stats.size() != 2u || probes.size() != 2u) {
        return;
    }
    int degraded = 0;
    for (size_t i = 0; i < stats.size(); ++i) {
        const Scheduler::Stats& s = stats[i];
        std::printf(
            "       %-8s steps=%-5llu create_error=%-2d priority_at_create=%d "
            "priority_applied=%d priority_error=%-2d 第一拍=%s/%d stack=%zu KiB\n",
            s.name.c_str(), static_cast<unsigned long long>(s.steps), s.create_error,
            static_cast<int>(s.priority_at_create), static_cast<int>(s.priority_applied),
            s.priority_error, PolicyText(probes[i]->first_policy.load()),
            probes[i]->first_priority.load(),
            probes[i]->first_stack_kb.load(std::memory_order_acquire));

        // 降级也要跑：线程真的在跑，节拍没停。
        CHECK(s.steps > 0u);
        CHECK(probes[i]->probed.load(std::memory_order_acquire));

        if (s.priority_at_create) {
            // 有 CAP_SYS_NICE（root 或 setcap）：创建期属性生效，两个字段必须自洽。
            CHECK(s.priority_applied);
            CHECK_EQ(s.create_error, 0);
            CHECK_EQ(s.priority_error, 0);
            continue;
        }

        // 创建期没生效：必须有一个 errno 解释，且**不能**声称 applied。
        CHECK(!s.priority_applied);
        CHECK(s.create_error != 0 || s.priority_error != 0);
        // 栈属性与调度属性是分开的：调度降级不能连栈一起丢。
        //
        // 这里只断言"至少 256 KiB，且不是默认的 8 MiB"，不要求恰好 256：glibc 的
        // 线程栈缓存会把**更大**的空闲栈块复用给较小的请求（实测：先建再销毁一条
        // 1 MiB 线程后，请求 256 KiB 的线程 pthread_getattr_np 读回的仍是 1024 KiB）。
        // "恰好等于请求值"只在进程内该尺寸没有任何更大的缓存块时成立，[1] 用进程
        // 里第一条线程钉住了这个精确值；此处只证明 attr 真的生效了（不是默认栈）。
        const size_t observed_stack_kb = probes[i]->first_stack_kb.load(std::memory_order_acquire);
        CHECK(observed_stack_kb >= 256u);
        CHECK(observed_stack_kb != 8192u);
        // 降级必须是"完整的普通线程"：不能留下半截实时状态。
        CHECK_EQ(probes[i]->first_policy.load(), SCHED_OTHER);
        CHECK_EQ(probes[i]->first_priority.load(), 0);

        if (s.create_error == EPERM) {
            // 这是"创建期属性确实进了 attr"的直接证据：默认属性的 pthread_create
            // 永远不会返回 EPERM，只有显式 schedpolicy/schedparam 才会。
            ++degraded;
        } else {
            // 其他 errno 不是设计中的降级路径：要么 attr 写坏了（EINVAL），要么
            // 资源不足（EAGAIN）。如实报失败，不要用 [skip] 掩盖实现问题。
            ++g_checks;
            ++g_failures;
            std::printf("[FAIL] %s:%d 非特权降级路径拿到了非 EPERM 的 create_error=%d (%s)\n",
                        __FILE__, __LINE__, s.create_error, std::strerror(s.create_error));
        }
    }
    if (degraded > 0) {
        Skip("非特权（uid=" + std::to_string(::geteuid()) +
             "）：创建期实时属性被内核拒绝（EPERM），已按设计降级为 SCHED_OTHER；"
             "有 CAP_SYS_NICE 时本用例会走 priority_at_create 分支");
    }
}

// ---------------------------------------------------------------- 4. 第一拍

void TestFirstTickPolicy() {
    std::printf("[4] 第一拍：Step() 里第一次 pthread_getschedparam 是否已是请求的策略\n");

    ScheduleConfig config = MakeConfig("first_tick", 1000.0);
    config.policy = SchedPolicy::kRr;
    config.priority = 45;
    config.stack_kb = 256;

    Scheduler scheduler({config});
    auto component = std::make_unique<FirstTickProbe>();
    FirstTickProbe* probe = component.get();
    CHECK(scheduler.SetComponent(0, std::move(component)));

    // 用 Start() 而不是 Run()：要在第一拍读完之后立刻取 stats。
    CHECK(scheduler.Start());
    for (int i = 0; i < 100 && !probe->probed.load(std::memory_order_acquire); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const Scheduler::Stats stats = scheduler.stats().at(0);
    scheduler.Stop();

    CHECK(probe->probed.load(std::memory_order_acquire));
    const int observed_policy = probe->first_policy.load(std::memory_order_acquire);
    const int observed_priority = probe->first_priority.load(std::memory_order_acquire);
    std::printf("       priority_at_create=%d priority_applied=%d create_error=%d 第一拍=%s/%d\n",
                static_cast<int>(stats.priority_at_create),
                static_cast<int>(stats.priority_applied), stats.create_error,
                PolicyText(observed_policy), observed_priority);

    if (stats.priority_at_create) {
        // 创建期生效：第一拍读到的必须是 SCHED_RR/45，而不是"稍后才被改正"。
        CHECK_EQ(observed_policy, SCHED_RR);
        CHECK_EQ(observed_priority, 45);
        CHECK(stats.priority_applied);
        CHECK_EQ(stats.create_error, 0);
    } else {
        // 非特权：第一拍只可能看到降级后的 SCHED_OTHER/0。结构证据在 [2]、[3]：
        // attr 里确实写了 SCHED_RR（[2]），pthread_create 返回 EPERM（[3]）。
        CHECK_EQ(observed_policy, SCHED_OTHER);
        CHECK_EQ(observed_priority, 0);
        CHECK_EQ(stats.create_error, EPERM);
        Skip(
            "非特权：无法端到端验证「第一拍已在 SCHED_RR 上」——创建期 attr 已被内核"
            "以 EPERM 拒绝；结构证据见 [2]（attr 读回）与 [3]（create_error=EPERM）。"
            "用 root 或 setcap cap_sys_nice+ep 跑本用例即可覆盖");
    }
}

// ---------------------------------------------------------------- 5. nice

void TestNice() {
    std::printf("[5] nice：只在 SCHED_OTHER 有效；fifo/rr + nice 是矛盾配置\n");

    // ---- a) 部署层 Validate：fifo + nice 必须报错（不是警告）----
    {
        keel::deploy::GraphSpec graph;
        keel::deploy::ChannelSpec channel;
        channel.name = "points";
        channel.payload_bytes = 64;
        channel.delivery = keel::deploy::Delivery::kLatest;
        graph.channels.push_back(channel);
        keel::deploy::ComponentSpec component;
        component.name = "detector";
        component.process = "p";
        component.period_ms = 1.0;
        component.outputs.push_back("points");
        graph.components.push_back(component);
        keel::deploy::ExecutorSpec executor;
        executor.name = "rt";
        executor.type = "thread";
        executor.cores.push_back(0);
        executor.policy = "fifo";
        executor.priority = 50;
        executor.nice = -5;
        graph.executors.push_back(executor);
        graph.component_executor["detector"] = "rt";

        const std::vector<keel::deploy::Diagnostic> diagnostics = keel::deploy::Validate(graph);
        CHECK(keel::deploy::HasError(diagnostics));  // 决策：错误，不是警告
        bool found = false;
        for (const keel::deploy::Diagnostic& diagnostic : diagnostics) {
            if (diagnostic.code == "E_EXECUTOR_NICE_CONFLICT") {
                found = true;
                CHECK(diagnostic.message.find("nice") != std::string::npos);
                CHECK(diagnostic.message.find("fifo") != std::string::npos);
                break;
            }
        }
        CHECK(found);
        if (!found) {
            std::printf("       Validate 实际诊断：\n%s",
                        keel::deploy::Format(diagnostics).c_str());
        }

        // rr + nice 同样矛盾。
        graph.executors[0].policy = "rr";
        const std::vector<keel::deploy::Diagnostic> rr_diagnostics = keel::deploy::Validate(graph);
        CHECK(keel::deploy::HasError(rr_diagnostics));
    }

    // ---- b) ScheduleConfig 层同一条判据：手写配置不经部署层，Start() 必须拒绝 ----
    {
        ScheduleConfig conflict = MakeConfig("fifo_nice");
        conflict.policy = SchedPolicy::kFifo;
        conflict.priority = 50;
        conflict.nice = -5;
        CHECK(!keel::ScheduleConfigError(conflict).empty());

        Scheduler scheduler({conflict});
        CHECK(scheduler.SetComponent(0, std::make_unique<FirstTickProbe>()));
        CHECK(!scheduler.Start());
        std::printf("       Start() 拒绝原因：%s\n", scheduler.start_error().c_str());
        CHECK(scheduler.start_error().find("nice") != std::string::npos);
        CHECK(!scheduler.running());
    }

    // ---- c) SCHED_OTHER + nice 真的落地：组件第一拍 getpriority 读回 5 ----
    {
        ScheduleConfig config = MakeConfig("nice_5");
        config.policy = SchedPolicy::kOther;
        config.nice = 5;  // 非特权只能把 nice 调**大**（降优先级），这不需要权限
        config.stack_kb = 256;

        Scheduler scheduler({config});
        auto component = std::make_unique<FirstTickProbe>();
        FirstTickProbe* probe = component.get();
        CHECK(scheduler.SetComponent(0, std::move(component)));
        CHECK(scheduler.Start());
        for (int i = 0; i < 100 && !probe->probed.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const Scheduler::Stats stats = scheduler.stats().at(0);
        scheduler.Stop();

        std::printf("       nice=5: 第一拍 getpriority=%d stats.nice_applied=%d nice_error=%d\n",
                    probe->first_nice.load(), static_cast<int>(stats.nice_applied),
                    stats.nice_error);
        CHECK(probe->first_nice_ok.load());
        CHECK(stats.nice_applied);
        CHECK_EQ(stats.nice_error, 0);
        CHECK_EQ(probe->first_nice.load(), 5);
    }

    // ---- d) 非特权把 nice 调小（提高优先级）→ EACCES，降级但不失败 ----
    {
        ScheduleConfig config = MakeConfig("nice_minus10");
        config.policy = SchedPolicy::kOther;
        config.nice = -10;

        Scheduler scheduler({config});
        auto component = std::make_unique<FirstTickProbe>();
        FirstTickProbe* probe = component.get();
        CHECK(scheduler.SetComponent(0, std::move(component)));
        CHECK(scheduler.Start());  // 权限不足不是启动失败
        for (int i = 0; i < 100 && !probe->probed.load(std::memory_order_acquire); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        const Scheduler::Stats stats = scheduler.stats().at(0);
        scheduler.Stop();

        std::printf(
            "       nice=-10: nice_applied=%d nice_error=%d(%s) 第一拍 nice=%d steps=%llu\n",
            static_cast<int>(stats.nice_applied), stats.nice_error,
            stats.nice_error == 0 ? "-" : std::strerror(stats.nice_error), probe->first_nice.load(),
            static_cast<unsigned long long>(stats.steps));
        CHECK(stats.steps > 0u);
        if (stats.nice_applied) {
            CHECK_EQ(probe->first_nice.load(), -10);  // root / CAP_SYS_NICE
        } else {
            CHECK(stats.nice_error == EACCES || stats.nice_error == EPERM);
            CHECK_EQ(probe->first_nice.load(), 0);  // 没改成，仍是默认 nice
            Skip("非特权：把 nice 调小需要 CAP_SYS_NICE（EACCES），已按设计降级运行");
        }
    }

    // ---- e) 旧写法（只给 priority）+ nice：kAuto 落成 fifo，同样矛盾 ----
    {
        ScheduleConfig legacy = MakeConfig("legacy");
        legacy.priority = 10;  // policy 保持默认 kAuto → 等价 fifo
        legacy.nice = 5;
        CHECK(legacy.effective_policy() == SchedPolicy::kFifo);
        CHECK(!keel::ScheduleConfigError(legacy).empty());
    }
}

// ---------------------------------------------------------------- 6. 配置校验

void TestConfigValidation() {
    std::printf("[6] ScheduleConfigError：非法组合逐个拒绝（Start 也拒绝）\n");

    // 默认配置（kAuto + priority 0）合法：既有 scheduler_test 的写法不受影响。
    const ScheduleConfig plain = MakeConfig("plain");
    CHECK(keel::ScheduleConfigError(plain).empty());
    CHECK(plain.effective_policy() == SchedPolicy::kOther);

    // 旧写法：只给 priority > 0 → kAuto 落成 fifo，仍然合法（向后兼容）。
    ScheduleConfig legacy = MakeConfig("legacy_fifo");
    legacy.priority = 10;
    CHECK(legacy.effective_policy() == SchedPolicy::kFifo);
    CHECK(keel::ScheduleConfigError(legacy).empty());

    struct Case {
        const char* what;
        ScheduleConfig config;
        const char* needle;  // 错误文案里必须出现的词
    };
    std::vector<Case> cases;

    {
        ScheduleConfig config = MakeConfig("bad_rate");
        config.rate_hz = 0.0;
        cases.push_back({"rate_hz=0", config, "rate_hz"});
    }
    {
        ScheduleConfig config = MakeConfig("bad_core");
        config.core = -2;
        cases.push_back({"core=-2", config, "core"});
    }
    {
        ScheduleConfig config = MakeConfig("bad_nice");
        config.nice = 20;
        cases.push_back({"nice=20", config, "nice"});
    }
    {
        ScheduleConfig config = MakeConfig("small_stack");
        config.stack_kb = 4;
        cases.push_back({"stack_kb=4", config, "stack_kb"});
    }
    {
        ScheduleConfig config = MakeConfig("big_stack");
        config.stack_kb = keel::kMaxThreadStackKb * 2;
        cases.push_back({"stack_kb=2GiB", config, "stack_kb"});
    }
    {
        ScheduleConfig config = MakeConfig("other_priority");
        config.policy = SchedPolicy::kOther;
        config.priority = 5;
        cases.push_back({"other + priority=5", config, "priority"});
    }
    {
        ScheduleConfig config = MakeConfig("fifo_no_priority");
        config.policy = SchedPolicy::kFifo;
        config.priority = 0;
        cases.push_back({"fifo + priority=0", config, "priority"});
    }
    {
        ScheduleConfig config = MakeConfig("rr_priority_high");
        config.policy = SchedPolicy::kRr;
        config.priority = 120;
        cases.push_back({"rr + priority=120", config, "priority"});
    }
    {
        ScheduleConfig config = MakeConfig("fifo_nice");
        config.policy = SchedPolicy::kFifo;
        config.priority = 10;
        config.nice = -1;
        cases.push_back({"fifo + nice", config, "nice"});
    }

    for (const Case& item : cases) {
        const std::string error = keel::ScheduleConfigError(item.config);
        ++g_checks;
        if (error.empty() || error.find(item.needle) == std::string::npos) {
            ++g_failures;
            std::printf("[FAIL] %s:%d 配置 %s 没有被正确拒绝：%s\n", __FILE__, __LINE__, item.what,
                        error.c_str());
        } else {
            std::printf("       %-22s -> %s\n", item.what, error.c_str());
        }
    }

    // Start() 对非法配置返回 false，且不留下半启动的线程组。
    ScheduleConfig bad = MakeConfig("bad");
    bad.policy = SchedPolicy::kFifo;
    bad.priority = 10;
    bad.nice = -1;
    Scheduler scheduler({bad});
    CHECK(scheduler.SetComponent(0, std::make_unique<FirstTickProbe>()));
    CHECK(!scheduler.Start());
    CHECK(!scheduler.running());
    CHECK(!scheduler.start_error().empty());
    CHECK(scheduler.stats().at(0).steps == 0u);
    // 改好配置之后还能启动（没有留下坏状态）。
    scheduler.Stop();
    CHECK(!scheduler.running());
    std::printf("       Start 拒绝后状态干净（steps=0, running=false）\n");
}

// ---------------------------------------------------------------- 7. 映射层

void TestPlanMapping() {
    std::printf("[7] 映射层：rr / nice / stack_kb 全部进 ScheduleConfig，且无 \"表达不了\" 警告\n");

    keel::deploy::GraphSpec graph;
    keel::deploy::ChannelSpec channel;
    channel.name = "points";
    channel.payload_bytes = 64;
    channel.delivery = keel::deploy::Delivery::kLatest;
    graph.channels.push_back(channel);

    keel::deploy::ComponentSpec component;
    component.name = "detector";
    component.process = "p";
    component.period_ms = 1.0;
    component.wcet_us = 200.0;
    component.outputs.push_back("points");
    graph.components.push_back(component);

    keel::deploy::ExecutorSpec executor;
    executor.name = "rr_exec";
    executor.type = "isolated";
    executor.cores.push_back(0);
    executor.policy = "rr";
    executor.priority = 55;
    executor.stack_kb = 256;
    graph.executors.push_back(executor);
    graph.component_executor["detector"] = "rr_exec";

    CHECK(!keel::deploy::HasError(keel::deploy::Validate(graph)));

    keel::deploy::ExecutorHost host;
    host.core_count = 8;
    host.privileged = true;
    const keel::SchedulePlan plan = keel::BuildSchedulePlan(graph, host);
    CHECK(!keel::deploy::HasError(plan.diagnostics));
    for (const keel::deploy::Diagnostic& diagnostic : plan.diagnostics) {
        CHECK(diagnostic.code != "W_EXECUTOR_UNSUPPORTED");
    }
    CHECK_EQ(plan.configs.size(), 1u);
    if (plan.configs.size() == 1u) {
        const ScheduleConfig& config = plan.configs[0];
        std::printf("       detector -> policy=%s priority=%d nice=%d stack_kb=%zu core=%d\n",
                    keel::SchedPolicyName(config.policy), config.priority, config.nice,
                    config.stack_kb, config.core);
        CHECK(config.policy == SchedPolicy::kRr);
        CHECK_EQ(config.priority, 55);
        CHECK_EQ(config.nice, 0);
        CHECK_EQ(config.stack_kb, 256u);
        CHECK_EQ(config.core, 0);
        // 映射结果必须自己合法（能直接交给 Scheduler）。
        CHECK(keel::ScheduleConfigError(config).empty());
    }

    // nice 在 other 下如实映射。
    graph.executors[0].policy = "other";
    graph.executors[0].priority = 0;
    graph.executors[0].nice = -3;
    const keel::SchedulePlan nice_plan = keel::BuildSchedulePlan(graph, host);
    CHECK_EQ(nice_plan.configs.size(), 1u);
    if (nice_plan.configs.size() == 1u) {
        CHECK(nice_plan.configs[0].policy == SchedPolicy::kOther);
        CHECK_EQ(nice_plan.configs[0].nice, -3);
        CHECK(keel::ScheduleConfigError(nice_plan.configs[0]).empty());
    }
}

void Run(const char* name, void (*test)()) {
    const int before = g_failures;
    test();
    std::printf("[%s] %s\n", g_failures == before ? "PASS" : "FAIL", name);
}

}  // namespace

int main() {
    std::printf("== Keel 创建期线程属性 / SCHED_RR / nice 测试 ==\n");
    std::printf("   euid=%d  逻辑核=%u  默认栈=%zu KiB\n", static_cast<int>(::geteuid()),
                std::thread::hardware_concurrency(), CurrentThreadStackKb());

    Run("栈大小：创建期 attr 生效（pthread_getattr_np 实测）", TestStackSizeFromAttr);
    Run("创建期属性：attr 内容（栈/策略/优先级/继承方式）", TestAttributeConstruction);
    Run("非特权：EPERM 只降级不失败", TestRealtimeDegradeInsteadOfFail);
    Run("第一拍：Step 里读到的调度策略", TestFirstTickPolicy);
    Run("nice：只在 SCHED_OTHER 有效 / 冲突判错", TestNice);
    Run("配置校验", TestConfigValidation);
    Run("映射层：rr/nice/stack 全部落地", TestPlanMapping);

    std::printf("\n检查 %d 项，失败 %d 项，跳过 %d 项\n", g_checks, g_failures, g_skips);
    if (g_failures == 0) {
        std::printf("ALL PASS\n");
        return 0;
    }
    std::printf("FAILED\n");
    return 1;
}
