// Keel 稳定 C ABI 的运行时扩展实现：调度器 / 看门狗 / 指标。
//
// 边界规则（与 src/capi.cc 完全一致）：
//   - 所有导出函数都在 extern "C" 中，且绝不向调用方抛异常：内部异常在边界处
//     映射为稳定错误码。用户回调抛出的异常也在这里被截住（见 StepAdapter），
//     否则线程函数里逃逸的异常会直接 std::terminate。
//   - 句柄不是 new/delete 的所有权传递，而是登记在以句柄地址为键的注册表里
//     （见 HandleRegistry）。destroy = "从注册表摘除 + 延迟释放"，因此
//     destroy(NULL)、重复 destroy、从未创建过的指针值都是安全的空操作，
//     而且不会解引用该指针。
//   - 句柄可以跨线程使用：注册表返回 shared_ptr，另一线程正在调用时对象不会
//     被析构。这和 capi.cc 用的是同一套理由，这里只是把三个句柄放进三个表。
//
// 调度器为什么要额外包一层 RunState：
//   keel::Scheduler 的约定是"Step() 返回 false 只停该组件自己的线程，其余线程
//   继续跑"。C ABI 承诺的是"回调返回 0 → 整个调度器停止"，所以每个适配器
//   共享一个 RunState：任一回调请求停止后，其余线程在下一次 Step 入口就返回
//   false，全部线程自然退出。注意此时 Scheduler::running() 仍然是 true（它只在
//   Stop() 里清位），因此"线程已退出但还没 join"这件事由 C 层单独表达：
//   keel_scheduler_running 返回 0，start 返回 KEEL_ERROR_BUSY，直到调用方
//   调用 stop() 把线程 join 掉。
//
//   RunState 是被回调线程唯一接触的共享状态：适配器不持有 keel_scheduler
//   指针，所以 destroy 与正在执行的 Step 之间不存在 use-after-free——注册表的
//   shared_ptr 保证句柄活到那次调用返回，而适配器本身根本不看句柄。
//
// struct_size 的取舍：
//   输出结构（keel_scheduler_stats / keel_supervisor_stats）：只读不写、只填已知
//   部分。小于已知尺寸直接报错且一个字段都不写（不越界），大于已知尺寸只写前
//   sizeof(...) 字节（不碰调用方的扩展字段），也不回写 struct_size（它由调用方
//   填，回写会让调用方无法区分 "实现认识多大" 与 "我传了多大"，且与 capi.cc 里
//   options->struct_size 的只读约定保持一致）。
//
//   输入结构（keel_supervisor_options）：门槛是**字段**而不是整个结构体。老调用方
//   的 struct_size 只覆盖到它自己那版字段，所以"读第 N 个字段"的前提是
//   struct_size >= offsetof(第 N 个字段) + sizeof(该字段)——见
//   kSupervisorOptionsV1Size / kSupervisorOptionsSizeWithDestructWait。若沿用输出
//   结构的"小于当前 sizeof 就报错"，追加字段的那一刻就会把所有老调用方变成硬错误
//   （那正是 capi.cc 里 keel_channel_options / keel_cdr_type 今天的状态，也是这 8
//   字节当初被认为"加不了"的原因）。
//
// 指标为什么要加锁：
//   keel::Registry 明确约定"注册与 ToJson() 之间不加锁，初始化后只读、单线程
//   导出"。C ABI 无法约束调用方线程，所以 C 层用一把互斥锁串行化全部 metrics
//   调用。代价是热路径上多一次加锁：需要跑在 RT 线程上的采集应改用 C++ 接口
//   把 Counter&/Histogram& 缓存下来（C ABI 这一层做不到，因为名字 → 对象的
//   解析必须经过 map）。

#include "keel/capi_runtime.h"

#include <atomic>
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

#include "keel/executor.h"
#include "keel/health.h"
#include "keel/metrics.h"
#include "keel/scheduler.h"
#include "keel/supervisor.h"

// ---------------------------------------------------------------------------
// 句柄定义
// ---------------------------------------------------------------------------

namespace {

/// 一次 start 的共享状态。回调线程只读写这里，不碰句柄本身。
struct RunState {
    std::atomic<bool> stop_requested{false};
    std::atomic<int> error{KEEL_OK};

    /// 请求整个调度器停止（幂等）。
    void RequestStop() { stop_requested.store(true, std::memory_order_release); }

    /// 记录错误码并请求停止。多次触发时保留最后一次的成因。
    void RecordError(int code) {
        error.store(code, std::memory_order_relaxed);
        RequestStop();
    }
};

/// 把 C 回调适配成 keel::Component。
///
/// 这是"回调不能跨 C++ 边界抛异常"的落地点：fn_ 在 try 里调用，bad_alloc 与
/// 其它异常分别映射成稳定错误码，然后请求停止——异常绝不逃出 Step()，
/// 更不会逃进 std::thread 的入口（那会 std::terminate）。
class StepAdapter final : public keel::Component {
public:
    StepAdapter(keel_step_fn fn, void* user, std::shared_ptr<RunState> state)
        : fn_(fn), user_(user), state_(std::move(state)) {}

    bool Step() override {
        RunState& state = *state_;
        if (state.stop_requested.load(std::memory_order_acquire)) {
            return false;  // 别的下标已经请求停止：本线程也退，等 stop() 统一 join
        }
        int rc = 0;
        try {
            rc = fn_(user_);
        } catch (const std::bad_alloc&) {
            state.RecordError(KEEL_ERROR_NO_MEMORY);
            return false;
        } catch (...) {
            state.RecordError(KEEL_ERROR_INTERNAL);
            return false;
        }
        if (rc == 0) {
            state.RequestStop();  // 回调返回 0：请求停止（不是"本组件退出"）
            return false;
        }
        return true;
    }

private:
    keel_step_fn fn_;
    void* user_;
    std::shared_ptr<RunState> state_;
};

}  // namespace

struct keel_scheduler {
    size_t count = 0;
    std::vector<keel::ScheduleConfig> configs;
    std::vector<char> configured;  // 0/1；用 char 而不是 vector<bool>
    std::vector<keel_step_fn> steps;
    std::vector<void*> users;
    std::vector<char> bound;

    /// 串行化 configure / set_component / start / stop（生命周期操作）。
    std::mutex ops;
    /// 只保护下面两个指针的读写，**绝不**跨越 join 持有。
    std::mutex ptr_mutex;
    std::shared_ptr<keel::Scheduler> sched;
    std::shared_ptr<RunState> run;

    ~keel_scheduler() {
        // 句柄析构时线程必须已经 join 完，否则回调对象先于线程消失。
        // Scheduler 的析构本来也会 Stop()，这里只是把"先 join"写明确。
        if (sched) {
            sched->Stop();
        }
    }
};

struct keel_watchdog {
    size_t count = 0;
    uint64_t timeout_ns = 0;
    uint32_t fatal_after = 0;
    std::vector<std::string> names;

    /// 只用于"首次构造"与"改名字"这两件低频事。
    std::mutex build_mutex;
    std::unique_ptr<keel::Watchdog> owned;
    /// Beat 路径上避免每次都拿 build_mutex 的入口：一次 acquire load 拿到裸指针。
    /// owned 的生命周期由句柄（以及注册表的 shared_ptr）保证，指针一旦发布
    /// 就不再变化，所以 beat/check 线程不需要从指针推导任何所有权。
    std::atomic<keel::Watchdog*> fast{nullptr};
};

struct keel_metrics {
    /// keel::Registry 自身不加锁（见文件头注释），所以 C 层全部串行化。
    std::mutex mutex;
    keel::Registry registry;
};

/// Gauge 句柄。只持有"注册表对象"的弱引用与稳定的 Gauge 地址：
///   - metrics 被销毁后 weak_ptr 过期，句柄上的操作返回 INVALID_HANDLE，
///     不会解引用悬垂的 keel::Gauge*；
///   - Registry 的 std::map 节点在插入其它指标时不会搬动，Gauge& 在 metrics
///     生命周期内稳定；
///   - 同名 create 会为同一个 Gauge 再发一个句柄（与 Counter/Histogram 的
///     "同名复用"语义一致），销毁其中一个句柄不影响底层指标。
struct keel_gauge {
    std::weak_ptr<keel_metrics> owner;
    keel::Gauge* gauge = nullptr;
};

/// 降级链句柄。control 只串行化 set_action / tick 这类会碰 Supervisor 配置和
/// 状态机的调用；report / level / stats 不拿它，保持与 C++ 侧一致的并发能力。
struct keel_supervisor {
    std::mutex control;
    std::unique_ptr<keel::Supervisor> impl;
};

namespace {

// ---------------------------------------------------------------------------
// 注册表：以句柄地址为键，保证重复 destroy 安全
// ---------------------------------------------------------------------------

/// 每个句柄类型一张表。destroy 先把 shared_ptr 摘出来再让它在锁外析构：
/// 这样"另一线程正在调用"时对象会活到那次调用返回，而销毁路径可能需要的
/// join 也不会发生在锁内。
template <typename Handle>
class HandleRegistry {
public:
    void Add(const std::shared_ptr<Handle>& handle) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        live_.emplace(handle.get(), handle);
    }

    std::shared_ptr<Handle> Find(Handle* key) {
        std::shared_lock<std::shared_mutex> lock(mutex_);
        const auto it = live_.find(key);
        if (it == live_.end()) {
            return nullptr;
        }
        return it->second;
    }

    /// 成功返回 true 并把被摘除的句柄交给 out（由调用方在锁外释放）。
    bool Remove(Handle* key, std::shared_ptr<Handle>* out) {
        std::unique_lock<std::shared_mutex> lock(mutex_);
        const auto it = live_.find(key);
        if (it == live_.end()) {
            return false;
        }
        *out = std::move(it->second);
        live_.erase(it);
        return true;
    }

private:
    std::shared_mutex mutex_;
    std::unordered_map<Handle*, std::shared_ptr<Handle>> live_;
};

HandleRegistry<keel_scheduler>& SchedulerRegistry() {
    static HandleRegistry<keel_scheduler> registry;
    return registry;
}

HandleRegistry<keel_watchdog>& WatchdogRegistry() {
    static HandleRegistry<keel_watchdog> registry;
    return registry;
}

HandleRegistry<keel_metrics>& MetricsRegistry() {
    static HandleRegistry<keel_metrics> registry;
    return registry;
}

HandleRegistry<keel_gauge>& GaugeRegistry() {
    static HandleRegistry<keel_gauge> registry;
    return registry;
}

HandleRegistry<keel_supervisor>& SupervisorRegistry() {
    static HandleRegistry<keel_supervisor> registry;
    return registry;
}

// ---------------------------------------------------------------------------
// 公共校验
// ---------------------------------------------------------------------------

constexpr size_t kMaxSlots = 4096;            // 每个句柄的槽位上限：既够大，又能挡住畸形计算
constexpr size_t kMaxSupervisorRules = 4096;  // 规则数与调度槽位同一口径

// keel_supervisor_options 的两个 struct_size 门槛（见头文件里 struct_size 的规则）。
//
// v1 = 还没追加 destruct_wait_ns 的版本。老调用方编译时看到的 sizeof 恰好等于
// offsetof(destruct_wait_ns)：它们的结构体到 max_inflight_actions 就结束了，那 8
// 个字节根本不属于它们声明的内存——只有 struct_size 覆盖到字段末尾时才允许读。
constexpr size_t kSupervisorOptionsDestructWaitOffset =
    offsetof(keel_supervisor_options, destruct_wait_ns);
constexpr size_t kSupervisorOptionsV1Size = kSupervisorOptionsDestructWaitOffset;
constexpr size_t kSupervisorOptionsSizeWithDestructWait =
    kSupervisorOptionsDestructWaitOffset + sizeof(uint64_t);

static_assert(sizeof(keel_supervisor_options) == kSupervisorOptionsSizeWithDestructWait,
              "destruct_wait_ns 是当前版本最后一个字段（且没有尾部填充）：如果以后追加"
              "字段，请把它当成新的一版并核对上面两个门槛——v1 前缀永远停在 "
              "destruct_wait_ns 的偏移上，插入字段会平移老调用方的全部字段");

/// 名字必须是 NUL 结尾、非空、不超过 KEEL_MAX_NAME_BYTES 的 UTF-8 串。
bool ValidName(const char* name) {
    return name != nullptr && name[0] != '\0' && std::strlen(name) <= KEEL_MAX_NAME_BYTES;
}

/// C ABI 把级别当 int 传，必须在 static_cast 进枚举前挡住越界值。
bool ValidLevel(int level) {
    return level >= static_cast<int>(keel::Level::kNormal) &&
           level <= static_cast<int>(keel::Level::kEmergency);
}

/// 与 keel::Scheduler::ValidConfig 同一套条件，另加 value 域的上下界：
/// 在 configure 时就报错，比等 Start() 失败更好定位。
bool ValidScheduleArgs(const char* name, double rate_hz, int core, int priority) {
    if (!ValidName(name)) {
        return false;
    }
    if (!std::isfinite(rate_hz) || !(rate_hz > 0.0)) {
        return false;
    }
    if (core < -1) {
        return false;  // -1 = 不绑核；>= 0 交给底层尽力绑，失败只是 core_actual = -1
    }
    if (priority < 0) {
        return false;
    }
    return true;
}

/// 把 C 动作回调包成 keel::Supervisor::Action。
///
/// 回调在 Supervisor 自己的线程里执行，异常必须在这里截住：
///   - 返回 0 = 动作失败（C++ 侧会升级）；
///   - 抛异常同样按失败处理，绝不让异常逃进 std::thread 入口（会 std::terminate）。
keel::Supervisor::Action MakeSupervisorAction(keel_supervisor_action_fn fn, void* user) {
    return [fn, user](keel::Level level) -> bool {
        try {
            return fn(user, static_cast<int>(level)) != 0;
        } catch (...) {
            return false;
        }
    };
}

/// 读"是否正在驱动"。ptr_mutex 只在读指针与原子标志时短暂持有，不跨越 join。
bool IsDriving(const keel_scheduler& scheduler) {
    if (!scheduler.sched || !scheduler.sched->running()) {
        return false;
    }
    // 回调已请求停止时，线程正在退出：C ABI 把这种情况报成"没在驱动"，
    // 与 keel_scheduler_running 的语义保持一致。
    return !(scheduler.run && scheduler.run->stop_requested.load(std::memory_order_acquire));
}

/// 惰性构造底层 Watchdog：名字必须在构造前落地（底层槽位名构造后只读）。
keel::Watchdog* WatchdogImpl(keel_watchdog& watchdog) {
    keel::Watchdog* impl = watchdog.fast.load(std::memory_order_acquire);
    if (impl != nullptr) {
        return impl;
    }
    std::lock_guard<std::mutex> lock(watchdog.build_mutex);
    impl = watchdog.fast.load(std::memory_order_relaxed);
    if (impl != nullptr) {
        return impl;  // 双检：另一个线程刚刚建好
    }
    watchdog.owned =
        std::make_unique<keel::Watchdog>(watchdog.names, watchdog.timeout_ns, watchdog.fatal_after);
    impl = watchdog.owned.get();
    watchdog.fast.store(impl, std::memory_order_release);
    return impl;
}

}  // namespace

// ---------------------------------------------------------------------------
// 调度器
// ---------------------------------------------------------------------------

extern "C" int keel_scheduler_create(size_t count, keel_scheduler** out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    if (count == 0 || count > kMaxSlots) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = std::make_shared<keel_scheduler>();
        handle->count = count;
        handle->configs.resize(count);  // 占位，start 前必须逐个 configure
        handle->configured.assign(count, 0);
        handle->steps.assign(count, nullptr);
        handle->users.assign(count, nullptr);
        handle->bound.assign(count, 0);
        SchedulerRegistry().Add(handle);
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_configure(keel_scheduler* scheduler, size_t index, const char* name,
                                        double rate_hz, int core, int priority,
                                        uint64_t budget_ns) {
    if (scheduler == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    if (!ValidScheduleArgs(name, rate_hz, core, priority)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (index >= handle->count) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        std::lock_guard<std::mutex> lock(handle->ops);
        if (handle->configured[index] != 0) {
            return KEEL_ERROR_BUSY;  // 每个下标只配置一次：静默改配置会让统计失去意义
        }
        bool driving = false;
        {
            std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
            driving = IsDriving(*handle);
        }
        if (driving) {
            return KEEL_ERROR_BUSY;  // 运行中改配置会与线程里的 config 拷贝不一致
        }

        keel::ScheduleConfig config;
        config.name = name;  // 这里会分配：bad_alloc 由下面的 catch 兜住
        config.rate_hz = rate_hz;
        config.core = core;
        config.priority = priority;
        config.budget_ns = budget_ns;
        handle->configs[index] = std::move(config);
        handle->configured[index] = 1;
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_set_component(keel_scheduler* scheduler, size_t index,
                                            keel_step_fn fn, void* user) {
    if (scheduler == nullptr || fn == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (index >= handle->count) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        std::lock_guard<std::mutex> lock(handle->ops);
        bool driving = false;
        {
            std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
            driving = IsDriving(*handle);
        }
        if (driving) {
            return KEEL_ERROR_BUSY;  // 运行中换组件会让线程手里的适配器悬空
        }
        handle->steps[index] = fn;
        handle->users[index] = user;
        handle->bound[index] = 1;
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_start(keel_scheduler* scheduler) {
    if (scheduler == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }

        std::lock_guard<std::mutex> lock(handle->ops);
        {
            std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
            if (handle->sched && handle->sched->running()) {
                // 两种情形都返回 BUSY：真的在跑，或者回调已请求停止但线程还没 join。
                // 后者必须先 stop() 才能重新 start，语义唯一、不会静默丢线程。
                return KEEL_ERROR_BUSY;
            }
        }
        for (size_t i = 0; i < handle->count; ++i) {
            if (handle->configured[i] == 0) {
                return KEEL_ERROR_INVALID_ARGUMENT;  // 有槽位没配置
            }
            if (handle->bound[i] == 0) {
                return KEEL_ERROR_INVALID_ARGUMENT;  // 有槽位没绑组件
            }
        }

        std::shared_ptr<RunState> run = std::make_shared<RunState>();
        std::shared_ptr<keel::Scheduler> sched = std::make_shared<keel::Scheduler>(handle->configs);
        for (size_t i = 0; i < handle->count; ++i) {
            auto adapter = std::make_unique<StepAdapter>(handle->steps[i], handle->users[i], run);
            if (!sched->SetComponent(i, std::move(adapter))) {
                return KEEL_ERROR_INTERNAL;  // 刚构造、没运行，理论上不会失败
            }
        }
        if (!sched->Start()) {
            return KEEL_ERROR_INTERNAL;  // 配置已在 configure 阶段校验过，剩下的是建线程失败
        }

        std::shared_ptr<keel::Scheduler> previous;
        {
            std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
            previous = std::move(handle->sched);
            handle->sched = sched;
            handle->run = run;
        }
        previous.reset();  // 锁外析构：旧 Scheduler 的 Stop()/join 不应该在锁内跑
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_stop(keel_scheduler* scheduler) {
    if (scheduler == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }

        std::shared_ptr<keel::Scheduler> sched;
        {
            std::lock_guard<std::mutex> lock(handle->ops);
            std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
            sched = handle->sched;
        }
        // 锁外 join：回调里若调用 get_stats/last_error，只需要 ptr_mutex，
        // 不会被这次 join 卡住（回调里调用 stop/start 本身是禁止的）。
        if (sched) {
            sched->Stop();
        }
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_get_stats(keel_scheduler* scheduler, size_t index,
                                        keel_scheduler_stats* out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    if (out->struct_size < sizeof(keel_scheduler_stats)) {
        // 比已知尺寸小：一个字段都不写，避免踩到调用方更短的结构体。
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    out->steps = 0;
    out->overruns = 0;
    out->max_step_ns = 0;
    out->total_step_ns = 0;
    out->core_actual = -1;
    if (scheduler == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (index >= handle->count) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        std::shared_ptr<keel::Scheduler> sched;
        {
            std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
            sched = handle->sched;
        }
        if (!sched) {
            return KEEL_OK;  // 从未 start：全零，core_actual = -1
        }

        // Scheduler 只提供整张表（每个 Stats 带一份 name 字符串），因此单槽位
        // 也要付一次 vector 分配。取统计是监控路径，不在热循环里。
        const std::vector<keel::Scheduler::Stats> all = sched->stats();
        if (index >= all.size()) {
            return KEEL_ERROR_INTERNAL;
        }
        out->steps = all[index].steps;
        out->overruns = all[index].overruns;
        out->max_step_ns = all[index].max_step_ns;
        out->total_step_ns = all[index].total_step_ns;
        out->core_actual = all[index].core_actual;
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_running(keel_scheduler* scheduler) {
    if (scheduler == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
        return IsDriving(*handle) ? 1 : 0;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_scheduler_last_error(keel_scheduler* scheduler) {
    if (scheduler == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_scheduler> handle = SchedulerRegistry().Find(scheduler);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> ptr_lock(handle->ptr_mutex);
        if (!handle->run) {
            return KEEL_OK;
        }
        return handle->run->error.load(std::memory_order_relaxed);
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_scheduler_destroy(keel_scheduler* scheduler) {
    if (scheduler == nullptr) {
        return;
    }
    try {
        std::shared_ptr<keel_scheduler> doomed;
        if (!SchedulerRegistry().Remove(scheduler, &doomed)) {
            return;  // 已销毁或从未创建：空操作，绝不解引用该指针
        }
        // doomed 在这里析构：可能 join 回调线程，锁已经释放。
    } catch (...) {
        // 销毁路径不允许把异常抛过 C 边界；极端情况下宁可泄漏也不 terminate。
    }
}

// ---------------------------------------------------------------------------
// 看门狗
// ---------------------------------------------------------------------------

extern "C" int keel_watchdog_create(size_t count, uint64_t timeout_ns, uint32_t fatal_after,
                                    keel_watchdog** out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    if (count == 0 || count > kMaxSlots) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_watchdog> handle = std::make_shared<keel_watchdog>();
        handle->count = count;
        handle->timeout_ns = timeout_ns;    // 0 = 没有预算，每次 check 都算超期
        handle->fatal_after = fatal_after;  // 0 由底层按 1 处理
        handle->names.resize(count);
        for (size_t i = 0; i < count; ++i) {
            handle->names[i] = "watchdog[" + std::to_string(i) + "]";
        }
        WatchdogRegistry().Add(handle);
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_watchdog_set_name(keel_watchdog* watchdog, size_t index, const char* name) {
    if (watchdog == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    if (!ValidName(name)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_watchdog> handle = WatchdogRegistry().Find(watchdog);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (index >= handle->count) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }

        std::lock_guard<std::mutex> lock(handle->build_mutex);
        if (handle->fast.load(std::memory_order_relaxed) != nullptr) {
            // 底层 Watchdog 的槽位名构造后只读，改名只会在 C 层造成"记录里的
            // 名字和调用方以为的不一样"，所以明确报错而不是静默失效。
            return KEEL_ERROR_BUSY;
        }
        handle->names[index] = name;  // 分配失败由下面的 catch 兜住
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_watchdog_beat(keel_watchdog* watchdog, size_t index) {
    if (watchdog == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_watchdog> handle = WatchdogRegistry().Find(watchdog);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (index >= handle->count) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        // 首次调用会构造底层对象（有锁）；之后只剩一次原子读再转给无锁的
        // Watchdog::Beat。注意注册表查找本身要拿一次 shared_mutex 读锁，
        // 所以这不是严格意义上的无锁路径（见头文件说明）。
        if (!WatchdogImpl(*handle)->Beat(index)) {
            return KEEL_ERROR_INTERNAL;
        }
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_watchdog_check(keel_watchdog* watchdog) {
    if (watchdog == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_watchdog> handle = WatchdogRegistry().Find(watchdog);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        WatchdogImpl(*handle)->Check();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_watchdog_state(keel_watchdog* watchdog, size_t index) {
    if (watchdog == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_watchdog> handle = WatchdogRegistry().Find(watchdog);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        if (index >= handle->count) {
            // 这里不沿用 health.h 的"越界即 kFatal"：C ABI 有错误码通道，
            // 谎报 fatal 会让调用方误进安全状态。
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        return static_cast<int>(WatchdogImpl(*handle)->state(index));
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_watchdog_any_fatal(keel_watchdog* watchdog) {
    if (watchdog == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_watchdog> handle = WatchdogRegistry().Find(watchdog);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        return WatchdogImpl(*handle)->any_fatal() ? 1 : 0;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_watchdog_destroy(keel_watchdog* watchdog) {
    if (watchdog == nullptr) {
        return;
    }
    try {
        std::shared_ptr<keel_watchdog> doomed;
        if (!WatchdogRegistry().Remove(watchdog, &doomed)) {
            return;
        }
    } catch (...) {
        // 同 keel_scheduler_destroy：销毁路径不抛异常。
    }
}

// ---------------------------------------------------------------------------
// 降级链
// ---------------------------------------------------------------------------

extern "C" void keel_supervisor_options_init(keel_supervisor_options* options) {
    if (options == nullptr) {
        return;
    }
    options->struct_size = sizeof(keel_supervisor_options);
    options->action_timeout_ns = 100ull * 1000 * 1000;
    options->recovery_hold_ns = 1ull * 1000 * 1000 * 1000;
    options->confirmation_from = KEEL_LEVEL_SAFE_STOP;
    options->max_inflight_actions = 4;
    options->destruct_wait_ns = 100ull * 1000 * 1000;
}

extern "C" int keel_supervisor_create(const keel_degradation_rule* rules, size_t rule_count,
                                      const keel_supervisor_options* options,
                                      keel_supervisor** out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    if (rules == nullptr && rule_count != 0) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    if (rule_count > kMaxSupervisorRules) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    keel::Supervisor::Options impl_options;
    if (options != nullptr) {
        // struct_size 是"哪些字段存在"的唯一依据：先把它读进局部变量，后面每一个
        // "这个字段能不能读"的判断都只看这份副本。
        const size_t struct_size = options->struct_size;
        if (struct_size < kSupervisorOptionsV1Size) {
            // 比 v1 还短：不存在这样的已发布版本，报错而不是按默认值猜测——
            // 猜测会让"结构体布局搞错了"变成一次静默的默认值运行。
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        if (!ValidLevel(options->confirmation_from)) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        impl_options.action_timeout_ns = options->action_timeout_ns;
        impl_options.recovery_hold_ns = options->recovery_hold_ns;
        impl_options.confirmation_from = static_cast<keel::Level>(options->confirmation_from);
        impl_options.max_inflight_actions = options->max_inflight_actions;
        // 追加字段：只有 struct_size 覆盖到它的 8 个字节末尾才读。老调用方那里
        // 这 8 字节不属于它们声明的结构体（读就是越界），保持 impl_options 里的
        // 默认值 100 ms；"字段只声明了一半"同样按没有处理。
        if (struct_size >= kSupervisorOptionsSizeWithDestructWait) {
            impl_options.destruct_wait_ns = options->destruct_wait_ns;
        }
    }

    // 先校验所有级别与名字长度再构造：把非法枚举值挡在 static_cast 之前，
    // 也避免接受一个 report/set_action 永远无法使用（超长）的名字。
    for (size_t i = 0; i < rule_count; ++i) {
        if (!ValidLevel(rules[i].from) || !ValidLevel(rules[i].to)) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        if (rules[i].trigger != nullptr && std::strlen(rules[i].trigger) > KEEL_MAX_NAME_BYTES) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        if (rules[i].action != nullptr && std::strlen(rules[i].action) > KEEL_MAX_NAME_BYTES) {
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
    }

    try {
        // DegradationRule 只存 const char*，Supervisor 构造时复制字符串。必须先
        // 把所有字符串放进一个不会扩容的存储里，再取 c_str() 指针，否则 vector
        // 扩容会让前面已经取出的指针悬垂。
        std::vector<std::string> storage;
        storage.reserve(rule_count * 2);
        for (size_t i = 0; i < rule_count; ++i) {
            storage.emplace_back(rules[i].trigger != nullptr ? rules[i].trigger : "");
            storage.emplace_back(rules[i].action != nullptr ? rules[i].action : "");
        }

        std::vector<keel::DegradationRule> converted;
        converted.reserve(rule_count);
        for (size_t i = 0; i < rule_count; ++i) {
            keel::DegradationRule rule;
            rule.trigger = storage[i * 2].c_str();
            rule.from = static_cast<keel::Level>(rules[i].from);
            rule.to = static_cast<keel::Level>(rules[i].to);
            rule.confirm_ns = rules[i].confirm_ns;
            rule.action = storage[i * 2 + 1].c_str();
            converted.push_back(rule);
        }

        std::shared_ptr<keel_supervisor> handle = std::make_shared<keel_supervisor>();
        handle->impl =
            std::make_unique<keel::Supervisor>(std::move(converted), std::move(impl_options));
        SupervisorRegistry().Add(handle);
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_set_action(keel_supervisor* supervisor, const char* name,
                                          keel_supervisor_action_fn fn, void* user) {
    if (supervisor == nullptr || !ValidName(name) || fn == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(handle->control);
        handle->impl->OnAction(name, MakeSupervisorAction(fn, user));
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_report(keel_supervisor* supervisor, const char* trigger,
                                      int healthy) {
    if (supervisor == nullptr || !ValidName(trigger)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        return handle->impl->Report(trigger, healthy != 0) ? 1 : 0;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_tick(keel_supervisor* supervisor) {
    if (supervisor == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        // 与 set_action 串行化：动作表在 Tick 里线性查找，不允许注册线程改到一半。
        std::lock_guard<std::mutex> lock(handle->control);
        handle->impl->Tick();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_level(keel_supervisor* supervisor) {
    if (supervisor == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        return static_cast<int>(handle->impl->level());
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_confirm_recovery(keel_supervisor* supervisor) {
    if (supervisor == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        return handle->impl->ConfirmRecovery() ? 1 : 0;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_retry(keel_supervisor* supervisor) {
    if (supervisor == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        return handle->impl->Retry() ? 1 : 0;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_supervisor_get_stats(keel_supervisor* supervisor, keel_supervisor_stats* out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    if (out->struct_size < sizeof(keel_supervisor_stats)) {
        // 比已知尺寸小：一个字段都不写，避免踩到调用方更短的结构体。
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    // 先清零已知字段，保留调用方填的 struct_size（与 scheduler_get_stats 一致）。
    out->reports = 0;
    out->unknown_triggers = 0;
    out->transitions = 0;
    out->recoveries = 0;
    out->escalations = 0;
    out->retries = 0;
    out->action_ok = 0;
    out->action_failed = 0;
    out->action_timed_out = 0;
    out->action_missing = 0;
    out->action_dropped = 0;
    out->discarded_results = 0;
    out->confirm_windows = 0;
    out->clock_regressions = 0;
    out->invalid_rules = 0;
    if (supervisor == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_supervisor> handle = SupervisorRegistry().Find(supervisor);
        if (!handle || !handle->impl) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        const keel::Supervisor::Stats stats = handle->impl->stats();
        out->reports = stats.reports;
        out->unknown_triggers = stats.unknown_triggers;
        out->transitions = stats.transitions;
        out->recoveries = stats.recoveries;
        out->escalations = stats.escalations;
        out->retries = stats.retries;
        out->action_ok = stats.action_ok;
        out->action_failed = stats.action_failed;
        out->action_timed_out = stats.action_timed_out;
        out->action_missing = stats.action_missing;
        out->action_dropped = stats.action_dropped;
        out->discarded_results = stats.discarded_results;
        out->confirm_windows = stats.confirm_windows;
        out->clock_regressions = stats.clock_regressions;
        out->invalid_rules = stats.invalid_rules;
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_supervisor_destroy(keel_supervisor* supervisor) {
    if (supervisor == nullptr) {
        return;
    }
    try {
        std::shared_ptr<keel_supervisor> doomed;
        if (!SupervisorRegistry().Remove(supervisor, &doomed)) {
            return;
        }
        // doomed 在锁外析构：动作线程不持有 Supervisor 指针（只持有自己的
        // shared_ptr 槽位），所以析构不会等待它们，也不会用到已释放的内存。
    } catch (...) {
        // 销毁路径不抛异常。
    }
}

// ---------------------------------------------------------------------------
// 指标
// ---------------------------------------------------------------------------

extern "C" int keel_metrics_create(keel_metrics** out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;

    try {
        std::shared_ptr<keel_metrics> handle = std::make_shared<keel_metrics>();
        MetricsRegistry().Add(handle);
        *out = handle.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_gauge_create(keel_metrics* metrics, const char* name, keel_gauge** out) {
    if (out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out = nullptr;
    if (metrics == nullptr || !ValidName(name)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_metrics> handle = MetricsRegistry().Find(metrics);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        keel::Gauge* gauge = nullptr;
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            gauge = &handle->registry.Gauge(name);
        }
        std::shared_ptr<keel_gauge> wrapper = std::make_shared<keel_gauge>();
        wrapper->owner = handle;
        wrapper->gauge = gauge;
        GaugeRegistry().Add(wrapper);
        *out = wrapper.get();
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_gauge_set(keel_gauge* gauge, double value) {
    if (gauge == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_gauge> handle = GaugeRegistry().Find(gauge);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::shared_ptr<keel_metrics> owner = handle->owner.lock();
        if (!owner) {
            return KEEL_ERROR_INVALID_HANDLE;  // metrics 已销毁
        }
        std::lock_guard<std::mutex> lock(owner->mutex);
        handle->gauge->Set(value);
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_gauge_add(keel_gauge* gauge, double delta) {
    if (gauge == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_gauge> handle = GaugeRegistry().Find(gauge);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::shared_ptr<keel_metrics> owner = handle->owner.lock();
        if (!owner) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(owner->mutex);
        handle->gauge->Add(delta);
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_gauge_get(const keel_gauge* gauge, double* out) {
    if (gauge == nullptr || out == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_gauge> handle = GaugeRegistry().Find(const_cast<keel_gauge*>(gauge));
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::shared_ptr<keel_metrics> owner = handle->owner.lock();
        if (!owner) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(owner->mutex);
        *out = handle->gauge->value();
        return KEEL_OK;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_gauge_destroy(keel_gauge* gauge) {
    if (gauge == nullptr) {
        return;
    }
    try {
        std::shared_ptr<keel_gauge> doomed;
        if (!GaugeRegistry().Remove(gauge, &doomed)) {
            return;
        }
    } catch (...) {
        // 同 keel_metrics_destroy：销毁路径不抛异常。
    }
}

extern "C" int keel_metrics_counter_add(keel_metrics* metrics, const char* name, uint64_t delta) {
    if (metrics == nullptr || !ValidName(name)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_metrics> handle = MetricsRegistry().Find(metrics);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(handle->mutex);
        handle->registry.Counter(name).Add(delta);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_metrics_histogram_record(keel_metrics* metrics, const char* name, uint64_t ns) {
    if (metrics == nullptr || !ValidName(name)) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_metrics> handle = MetricsRegistry().Find(metrics);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }
        std::lock_guard<std::mutex> lock(handle->mutex);
        handle->registry.Histogram(name).Record(ns);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" int keel_metrics_export_json(keel_metrics* metrics, char* buf, size_t buf_len,
                                        size_t* out_len) {
    if (out_len == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }
    *out_len = 0;
    if (metrics == nullptr) {
        return KEEL_ERROR_INVALID_ARGUMENT;
    }

    try {
        std::shared_ptr<keel_metrics> handle = MetricsRegistry().Find(metrics);
        if (!handle) {
            return KEEL_ERROR_INVALID_HANDLE;
        }

        std::string json;
        {
            std::lock_guard<std::mutex> lock(handle->mutex);
            json = handle->registry.ToJson();
        }
        const size_t needed = json.size() + 1;  // 含结尾 NUL
        *out_len = needed;
        if (buf == nullptr || buf_len < needed) {
            // 按接口约定：缓冲区不足返回 INVALID_ARGUMENT（不用
            // KEEL_ERROR_BUFFER_TOO_SMALL），并且一定写出所需长度。
            return KEEL_ERROR_INVALID_ARGUMENT;
        }
        std::memcpy(buf, json.c_str(), needed);
        return KEEL_OK;
    } catch (const std::bad_alloc&) {
        return KEEL_ERROR_NO_MEMORY;
    } catch (...) {
        return KEEL_ERROR_INTERNAL;
    }
}

extern "C" void keel_metrics_destroy(keel_metrics* metrics) {
    if (metrics == nullptr) {
        return;
    }
    try {
        std::shared_ptr<keel_metrics> doomed;
        if (!MetricsRegistry().Remove(metrics, &doomed)) {
            return;
        }
    } catch (...) {
        // 同 keel_scheduler_destroy：销毁路径不抛异常。
    }
}
