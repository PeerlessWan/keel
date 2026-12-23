// Keel 稳定 C ABI 的运行时部分：调度器 / 看门狗 / 降级链 / 指标。
//
// 与 capi.h 的分工：capi.h 覆盖通道数据面（publisher / subscriber），本文件
// 覆盖运行期另外四件事——谁在跑（keel_scheduler）、还活着吗（keel_watchdog）、
// 坏了怎么办（keel_supervisor）、跑了多少（keel_metrics）。实现见
// src/capi_runtime.cc，测试见 tests/capi_runtime_test.cc。
//
// 纯 C 边界：本文件只包含 C 标准头，传递闭包恰好是 <stddef.h> 与 <stdint.h>
// （capi.h 自身也只包含这两个）；没有 bool、没有命名空间、没有 C++ 类型，
// 可以直接被 C 编译器包含。
//
// 错误码复用 capi.h 的 keel_error：本文件**不新增**错误码数值，所有 int 返回
// 值为 KEEL_OK(0) 或 keel_error 的负数值，因此 keel_strerror 对它们全部有效。
// 需要区分"回调抛了异常 / 内存不足"这类原因时复用 KEEL_ERROR_INTERNAL /
// KEEL_ERROR_NO_MEMORY，并用 keel_scheduler_last_error 让调用方读到具体原因。
// （若将来必须追加错误码，数值只能从 -13 向后取，且必须写回 capi.h 的枚举，
// 不能在两个头文件里各定义一套。）
//
// 句柄约定与 capi.h 一致：
//   - 不透明类型，调用方不得解引用；create 产生，destroy 释放。
//   - destroy(NULL) 与重复 destroy 同一句柄都是安全的空操作。
//   - destroy 之后的句柄再传给其它函数返回 KEEL_ERROR_INVALID_HANDLE，
//     不会崩溃（但这已经不是合法用法，地址被复用后理论上可能命中新句柄）。
//   - 除注释明确说明可选的参数外，指针参数都不能为 NULL；NULL 句柄按
//     KEEL_ERROR_INVALID_ARGUMENT 处理（与 capi.cc 的既有约定一致）。
//
// 线程模型：三个句柄都可以跨线程使用，但 keel_scheduler_start/stop/destroy
// 与 keel_watchdog_check 有明确的调用方线程约束，见各函数注释。

#ifndef KEEL_CAPI_RUNTIME_H_
#define KEEL_CAPI_RUNTIME_H_

#include <stddef.h>
#include <stdint.h>

#include "keel/capi.h"  // 只为复用 keel_error / KEEL_CAPI_API / KEEL_MAX_NAME_BYTES

#ifdef __cplusplus
extern "C" {
#endif

// ---------------------------------------------------------------------------
// 调度器
//
// 对应 C++ 的 keel::Scheduler（include/keel/scheduler.h）：每个配置项一个
// 独占线程、固定节拍、尽力绑核。C 侧把"组件"退化成一对 (回调, user) 指针，
// 因此非 C++ 调用方也能被固定节拍驱动。
//
// 生命周期：
//     create → configure(每个下标一次) → set_component(每个下标) → start
//            → ... → stop → 再次 start / destroy
//
// 统计在每次 start 时从 0 开始（底层 Scheduler 重新构造）；stop 不清零，
// 所以"stop 之后读最后一轮的数字"是正常用法。
//
// 回调约定：
//   - 每个下标的回调在它自己的调度线程里**串行**调用；不同下标的回调可能
//     同时运行，必须自己保证线程安全。
//   - 返回值 0 表示请求停止整个调度器；非 0 表示继续。
//   - 回调内**不得**调用 keel_scheduler_start / stop / destroy / configure /
//     set_component（前三个会 join 当前线程，后两个要拿生命周期锁），否则
//     会死锁。get_stats / running / last_error 可以在回调里安全调用。
//   - 回调里抛出的 C++ 异常不会穿过 C 边界：边界处捕获，记 KEEL_ERROR_INTERNAL
//     （std::bad_alloc 记 KEEL_ERROR_NO_MEMORY）并请求停止，原因见
//     keel_scheduler_last_error。
// ---------------------------------------------------------------------------

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_scheduler keel_scheduler;

/// 单步回调。返回 0 表示请求停止；user 是 set_component 时传进来的裸指针。
typedef int (*keel_step_fn)(void* user);

/// 单槽位统计。字段语义与 keel::Scheduler::Stats 一一对应。
///
/// struct_size 是 ABI 兼容锚点：调用方填自己编译时看到的尺寸，实现按
/// "小于已知尺寸报错、大于则只填已知部分" 处理，从而允许未来追加字段。
typedef struct keel_scheduler_stats {
    size_t struct_size;  // [in] 调用方填入 sizeof(keel_scheduler_stats)
    uint64_t steps;      // 已执行的步数
    uint64_t overruns;   // 单步超过周期或 budget 的次数
    uint64_t max_step_ns;
    uint64_t total_step_ns;
    int core_actual;  // 实际绑上的核；-1 表示没绑上（绑核失败不算错）
} keel_scheduler_stats;

/// 创建 count 个调度槽位。此时还没有任何配置和组件。
/// count 必须 >= 1 且 <= 4096；失败时 *out 被置为 NULL。
KEEL_CAPI_API int keel_scheduler_create(size_t count, keel_scheduler** out);

/// 配置第 index 个槽位。必须在 start 之前、且每个下标只能配置一次：
///   - index 越界、name 为 NULL/空串/超过 KEEL_MAX_NAME_BYTES、
///     rate_hz 非有限或 <= 0、core < -1、priority < 0 返回
///     KEEL_ERROR_INVALID_ARGUMENT；
///   - 该下标已配置过，或调度器正在运行，返回 KEEL_ERROR_BUSY。
/// core = -1 表示不绑核；budget_ns = 0 表示不限制单步预算。
KEEL_CAPI_API int keel_scheduler_configure(keel_scheduler* scheduler, size_t index,
                                           const char* name, double rate_hz, int core, int priority,
                                           uint64_t budget_ns);

/// 为第 index 个槽位绑定步进回调。user 的所有权始终在调用方手里，只要求它在
/// 绑定期间一直有效（destroy 之前不要释放）。可以重复绑定时替换，但同样必须
/// 在 start 之前：index 越界或 fn 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT，
/// 运行中返回 KEEL_ERROR_BUSY。
KEEL_CAPI_API int keel_scheduler_set_component(keel_scheduler* scheduler, size_t index,
                                               keel_step_fn fn, void* user);

/// 起线程并立即返回（不阻塞）。成功返回 KEEL_OK，之后必须用 stop 回收线程。
///   - 还有槽位没 configure 或没 set_component：KEEL_ERROR_INVALID_ARGUMENT；
///   - 已经在运行，或某次回调已经请求停止但还没 stop：KEEL_ERROR_BUSY；
///   - 线程创建失败等内部错误：KEEL_ERROR_INTERNAL。
KEEL_CAPI_API int keel_scheduler_start(keel_scheduler* scheduler);

/// 请求停止并 join 所有调度线程，返回时保证回调不再被调用。
/// 没 start 过、或重复调用都是安全的空操作（返回 KEEL_OK）。
/// 统计不清零，stop 之后仍然可以用 keel_scheduler_get_stats 读最后一轮。
/// 不得在回调内调用（会 join 当前线程）。
KEEL_CAPI_API int keel_scheduler_stop(keel_scheduler* scheduler);

/// 单槽位统计快照。out->struct_size 必须由调用方先填成本次编译时看到的
/// sizeof(keel_scheduler_stats)：
///   - struct_size 小于该值返回 KEEL_ERROR_INVALID_ARGUMENT，且一个字段都不写
///     （实现只读 struct_size 本身）；
///   - 大于该值时只填已知的前 sizeof 字节，绝不碰尾巴上的扩展字段；
///   - 实现不回写 struct_size。
/// 从未 start 过时字段全为 0（core_actual = -1）。运行中调用是安全的。
/// 下标越界/out 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT。
KEEL_CAPI_API int keel_scheduler_get_stats(keel_scheduler* scheduler, size_t index,
                                           keel_scheduler_stats* out);

/// 是否"正在驱动组件"：1 = 已 start 且没有任何回调请求停止，0 = 没有。
/// 回调返回 0 或抛异常后立刻变 0，但线程还要等 keel_scheduler_stop() 才回收。
/// 失败返回负的错误码（因此调用方要按 "< 0 判错" 而不是 "!= 0 判错"）。
KEEL_CAPI_API int keel_scheduler_running(keel_scheduler* scheduler);

/// 最近一次运行里回调抛异常的错误码：KEEL_OK 表示没有异常，
/// KEEL_ERROR_INTERNAL / KEEL_ERROR_NO_MEMORY 表示捕获到并已请求停止。
/// 每次 keel_scheduler_start 会把它清零。
KEEL_CAPI_API int keel_scheduler_last_error(keel_scheduler* scheduler);

/// 停止并销毁。NULL 与重复调用都是安全的空操作。
/// 句柄还登记在注册表里时才会真正析构；如果另一线程正在调用本句柄的函数，
/// 析构会推迟到那次调用返回之后（注册表持有 shared_ptr）。
KEEL_CAPI_API void keel_scheduler_destroy(keel_scheduler* scheduler);

// ---------------------------------------------------------------------------
// 看门狗
//
// 对应 C++ 的 keel::Watchdog（include/keel/health.h）。被监控方周期性
// keel_watchdog_beat，监控方周期性 keel_watchdog_check 推进状态机：
//
//     kOk(0) --第 1 次超期--> kDegraded(1) --连续 fatal_after 次--> kFatal(2)
//       ^                          |                                  |
//       +---------------- 心跳恢复（elapsed < timeout_ns） ------------+
//
// 状态只在 check 里改变：beat 只记录心跳，不碰状态机。
// timeout_ns = 0 表示"没有预算"：每次 check 都算超期（与 C++ 侧语义一致）。
// fatal_after = 0 按 1 处理（第一次超期即 kFatal）。
// 名字目前只作为健康记录里的标签保存：底层 Watchdog 的槽位名在构造时固定，
// 所以 set_name 必须在**首次使用**（beat/check/state/any_fatal）之前调用。
// ---------------------------------------------------------------------------

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_watchdog keel_watchdog;

/// 创建 count 个被监控对象。count 必须 >= 1 且 <= 4096。
/// 宽限期从创建（或首次使用，因为底层对象是惰性构造的）时刻起算。
KEEL_CAPI_API int keel_watchdog_create(size_t count, uint64_t timeout_ns, uint32_t fatal_after,
                                       keel_watchdog** out);

/// 设置第 index 个对象的监控名。name 为 NULL/空串/超长、index 越界返回
/// KEEL_ERROR_INVALID_ARGUMENT；已经有 beat/check/state 发生（底层对象已构造）
/// 返回 KEEL_ERROR_BUSY。
KEEL_CAPI_API int keel_watchdog_set_name(keel_watchdog* watchdog, size_t index, const char* name);

/// 记录一次心跳。任意线程安全；底层 Watchdog::Beat 本身无锁，但 C 层每次
/// 调用要先查一次句柄注册表（一次 shared_mutex 读锁），所以严格来说不是
/// 无锁路径——要求完全无锁的 RT 线程应直接用 C++ 接口。
/// index 越界返回 KEEL_ERROR_INVALID_ARGUMENT。
KEEL_CAPI_API int keel_watchdog_beat(keel_watchdog* watchdog, size_t index);

/// 推进一个监控窗口并触发状态迁移回调（C 层没有回调，只更新状态）。
/// 只允许**一个**监控线程调用，不支持并发/可重入。
KEEL_CAPI_API int keel_watchdog_check(keel_watchdog* watchdog);

/// 第 index 个对象的状态：0 = ok，1 = degraded，2 = fatal；
/// index 越界或句柄无效返回负的错误码。
KEEL_CAPI_API int keel_watchdog_state(keel_watchdog* watchdog, size_t index);

/// 是否有对象处于 fatal：1 = 有，0 = 没有；失败返回负的错误码。
/// 拿到 1 之后调用方应自行进入安全状态（看门狗不重启进程）。
KEEL_CAPI_API int keel_watchdog_any_fatal(keel_watchdog* watchdog);

/// 销毁。NULL 与重复调用都是安全的空操作。
KEEL_CAPI_API void keel_watchdog_destroy(keel_watchdog* watchdog);

// ---------------------------------------------------------------------------
// 降级链
//
// 对应 C++ 的 keel::Supervisor（include/keel/supervisor.h）：把"某路不健康"经过
// 防抖确认后迁移级别，并把迁入动作派发到独立线程。它只提供机制——有几级、什么
// 条件降到哪一级、每一级做什么，全部由调用方声明。
//
// 与 C++ 的差异（都是有意的）：
//   - 动作注册成 (回调, user) 指针；回调在 Supervisor 自己的线程里执行，可以阻塞，
//     返回 0 表示失败（按 C++ 语义升级），非 0 表示成功。回调抛出的 C++ 异常在
//     边界处捕获并按失败处理，绝不穿过 C ABI。
//   - 级别迁移回调不暴露：需要观测时轮询 keel_supervisor_level（原子读）。
//   - 时间源不注入：C 边界固定用 steady_clock。
//
// 线程模型与 C++ 一致：report/level 任意线程；tick 只允许一个监控线程调用；
// set_action 必须在首次 tick 之前完成（C 层用一把互斥锁与 tick 串行化，运行中
// 注册不会撕裂，但"运行中换动作"仍属于配置错误）。
//
// 生命周期：
//     create → set_action × N →（report → tick）× N → destroy
//
// 动作线程的收尾：destroy 内部做**有界等待**（`Options::destruct_wait_ns`，默认
// 100 ms），预算内等到动作返回，超预算按与运行期相同的语义放弃。预算由
// keel_supervisor_options::destruct_wait_ns 给出：快速动作的场景可以调小（把退出
// 延迟压到微秒级），有合法长动作的场景必须调大（调到 >= 最慢的合法动作）。
// 它是**追加字段**，不传的老调用方按默认 100 ms 处理，见下面 struct_size 的规则。
//
// 因此动作回调不得捕获 Supervisor 句柄或任何比它短命的对象；被放弃的动作仍可能
// 访问它捕获的对象，user 指针的生命周期由调用方保证。
// ---------------------------------------------------------------------------

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_supervisor keel_supervisor;

/// 降级级别。数值是 ABI 的一部分：0 normal < 1 degraded < 2 safe_stop < 3 emergency。
typedef enum keel_level {
    KEEL_LEVEL_NORMAL = 0,
    KEEL_LEVEL_DEGRADED = 1,
    KEEL_LEVEL_SAFE_STOP = 2,
    KEEL_LEVEL_EMERGENCY = 3
} keel_level;

/// 动作回调。level 是**要进入**的目标级别（KEEL_LEVEL_*）。
/// 返回非 0 表示动作成功；返回 0 或抛异常表示失败，Supervisor 会继续升级。
typedef int (*keel_supervisor_action_fn)(void* user, int level);

/// 一条降级规则。字符串只在本调用期间有效，create 会复制它们。
///
/// `from` / `to` 必须是 KEEL_LEVEL_*；`to` 必须比 `from` 严重（from < to），
/// 否则该规则被视为非法：create 仍然成功，但规则被丢弃并计入
/// keel_supervisor_stats.invalid_rules（与 C++ 侧一致）。
typedef struct keel_degradation_rule {
    const char* trigger;  // 触发源名字，如 "perception.fatal"
    int from;             // 从哪一级开始适用：current >= from
    int to;               // 迁到哪一级
    uint64_t confirm_ns;  // 持续多久才确认（防抖）；0 = 下一拍就确认
    const char* action;   // 动作名，由 keel_supervisor_set_action 注册
} keel_degradation_rule;

/// 创建参数。必须先用 keel_supervisor_options_init 初始化。
///
/// `struct_size` 是 ABI 兼容锚点：实现**只读 `struct_size` 本身**来决定哪些字段
/// 存在，所以本结构体只允许在末尾追加字段，老调用方不会被读越界：
///   - `struct_size >= offsetof(destruct_wait_ns)`（= v1 尺寸；LP64 上是 40）：
///     合法的"老调用方"。前五个字段全部读取，destruct_wait_ns 按默认 100 ms；
///   - `struct_size >= offsetof(destruct_wait_ns) + sizeof(uint64_t)`
///     （= 当前尺寸；LP64 上是 48）：新调用方，destruct_wait_ns 用传入的值；
///   - 两种情况之间（字段只声明了一半，例如 44）：按"没有这个字段"处理，用默认
///     值，**一个字节都不读**；
///   - 小于 v1 尺寸：返回 KEEL_ERROR_INVALID_ARGUMENT，且一个字段都不读；
///   - 大于当前尺寸（未来的头文件）：只读已知字段，不报错，也绝不写调用方的内存。
///
/// 由 keel_supervisor_options_init 填好 `struct_size` 是最省事的正确做法；只有
/// 手写结构体（跨语言绑定、老版本生成的代码）才需要自己保证它不小于 v1 尺寸。
typedef struct keel_supervisor_options {
    size_t struct_size;
    uint64_t action_timeout_ns;   // 单个动作超时；0 = 不设超时
    uint64_t recovery_hold_ns;    // 恢复前的静默期；0 = 不需要静默期
    int confirmation_from;        // 从这一级起恢复必须显式确认
    size_t max_inflight_actions;  // 同时在飞的动作上限；0 按 1 处理
    /// 析构时等动作收尾的预算（追加字段，v1 没有它）。
    /// 0 = 不设上限（destroy 可能永久阻塞）；默认 100 ms（与 C++ 侧一致）。
    /// 有**合法**长动作（CAN 下发、执行器使能）时必须调到 >= 最慢的合法动作，
    /// 否则 destroy 可能在动作还在写捕获对象时就返回（见上面的收尾说明）。
    uint64_t destruct_wait_ns;
} keel_supervisor_options;

/// 用默认值填充 options（与 keel::Supervisor::Options 的默认值一致）：
/// action_timeout_ns=100ms、recovery_hold_ns=1s、
/// confirmation_from=KEEL_LEVEL_SAFE_STOP、max_inflight_actions=4、
/// destruct_wait_ns=100ms；同时把 struct_size 填成 sizeof(keel_supervisor_options)。
/// options 为 NULL 时安全返回。
KEEL_CAPI_API void keel_supervisor_options_init(keel_supervisor_options* options);

/// 创建降级链。rules 只在调用期间有效；rule_count 为 0 时 rules 可为 NULL。
///
/// 返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（out 为 NULL、rules 为 NULL 且
/// rule_count > 0、rule_count 超上限、from/to/confirmation_from 不是合法级别、
/// trigger/action 非 NULL 时超过 KEEL_MAX_NAME_BYTES、options->struct_size 小于
/// v1 尺寸 offsetof(destruct_wait_ns)）；KEEL_ERROR_NO_MEMORY /
/// KEEL_ERROR_INTERNAL。失败时 *out 被置为 NULL。
KEEL_CAPI_API int keel_supervisor_create(const keel_degradation_rule* rules, size_t rule_count,
                                         const keel_supervisor_options* options,
                                         keel_supervisor** out);

/// 注册（或替换）一个具名动作。必须在首次 tick 之前调用，且不与 tick 并发；
/// name 为 NULL/空串/超长或 fn 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT。
/// user 的所有权始终在调用方手里，只要求动作回调执行期间有效。
KEEL_CAPI_API int keel_supervisor_set_action(keel_supervisor* supervisor, const char* name,
                                             keel_supervisor_action_fn fn, void* user);

/// 上报一个触发源的状态。healthy != 0 表示恢复，0 表示不健康。
/// 返回 1 = 触发源已声明且已记录；0 = 触发源未在规则里声明；负数为错误码。
/// 任意线程可调用；只改原子状态，不迁移级别（级别只由 tick 推进）。
KEEL_CAPI_API int keel_supervisor_report(keel_supervisor* supervisor, const char* trigger,
                                         int healthy);

/// 推进状态机。只允许一个监控线程调用，不支持并发/可重入；每次最多迁移一级。
/// 动作超时检测、结果回收与恢复判定都发生在这里，返回前不等待动作线程。
KEEL_CAPI_API int keel_supervisor_tick(keel_supervisor* supervisor);

/// 当前级别（KEEL_LEVEL_*）；失败返回负的错误码。任意线程可读。
KEEL_CAPI_API int keel_supervisor_level(keel_supervisor* supervisor);

/// 显式确认可以离开 confirmation_from 及以上的级别。
/// 返回 1 = 已登记授权，0 = 当前不需要确认或还有触发源不健康，负数为错误码。
/// 一次授权只允许降一级。
KEEL_CAPI_API int keel_supervisor_confirm_recovery(keel_supervisor* supervisor);

/// 显式重试当前级别最后一次失败的动作（仅到顶且动作失败时有效）。
/// 返回 1 = 已登记重试，0 = 没有待重试项，负数为错误码。
KEEL_CAPI_API int keel_supervisor_retry(keel_supervisor* supervisor);

/// 计数快照。字段语义与 keel::Supervisor::Stats 一一对应。
///
/// struct_size 规则与 keel_scheduler_stats 相同：调用方先填 sizeof；小于已知
/// 尺寸返回 KEEL_ERROR_INVALID_ARGUMENT 且一个字段都不写；大于时只填已知部分。
typedef struct keel_supervisor_stats {
    size_t struct_size;  // [in] 调用方填入 sizeof(keel_supervisor_stats)
    uint64_t reports;
    uint64_t unknown_triggers;
    uint64_t transitions;
    uint64_t recoveries;
    uint64_t escalations;
    uint64_t retries;
    uint64_t action_ok;
    uint64_t action_failed;
    uint64_t action_timed_out;
    uint64_t action_missing;
    uint64_t action_dropped;
    uint64_t discarded_results;
    uint64_t confirm_windows;
    uint64_t clock_regressions;
    uint64_t invalid_rules;
} keel_supervisor_stats;

/// 读计数快照。out 的 struct_size 必须由调用方预先填写；永远不回写。
KEEL_CAPI_API int keel_supervisor_get_stats(keel_supervisor* supervisor,
                                            keel_supervisor_stats* out);

/// 销毁。NULL 与重复调用都是安全的空操作；不 join 仍在执行的动作线程。
KEEL_CAPI_API void keel_supervisor_destroy(keel_supervisor* supervisor);

// ---------------------------------------------------------------------------
// 指标
//
// 对应 C++ 的 keel::Registry / Counter / Histogram / Gauge（include/keel/metrics.h）。
// counter 是单调计数器，histogram 是覆盖 [0, 2^30) ns 的对数分桶延迟直方图
// （分位数返回命中桶的上界，保守高估 <= 6.25%），gauge 是可增可减的瞬时值。
//
// 名字必须非 NULL、非空串、不超过 KEEL_MAX_NAME_BYTES；同名 counter /
// histogram / gauge 复用同一个对象。Registry 本身不加锁（注册会改 std::map），
// C 层用一把互斥锁串行化所有 metrics 调用，所以这些函数适合低频/单线程使用；
// 高频采集请用 C++ 接口把 Counter&/Histogram&/Gauge& 缓存到热路径上。
// ---------------------------------------------------------------------------

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_metrics keel_metrics;

/// 不透明 Gauge 句柄。由 keel_gauge_create 产生，绑定到创建它的 keel_metrics。
/// 不要解引用，也不要跨进程传递。
typedef struct keel_gauge keel_gauge;

/// 创建一张空注册表。
KEEL_CAPI_API int keel_metrics_create(keel_metrics** out);

/// 取（或创建）名为 name 的 Gauge。同名重复调用共享同一个底层对象：通过任一
/// 句柄 Set/Add 后，其它同名句柄都能读到同一个值（与 C++ 的 Registry::Gauge
/// 一致）。成功时 *out 为非 NULL 句柄；失败时 *out 为 NULL。
///
/// 返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（metrics/name/out 为 NULL、name 为空
/// 或超过 KEEL_MAX_NAME_BYTES）；KEEL_ERROR_INVALID_HANDLE（metrics 已销毁）。
KEEL_CAPI_API int keel_gauge_create(keel_metrics* metrics, const char* name, keel_gauge** out);

/// 设置当前值。允许任意 double（含负数、NaN、Inf）：JSON 导出时 NaN 写成 null，
/// 超过 1e308 的值钳到 ±1e308，保证输出永远是合法 JSON。任意线程可调用。
KEEL_CAPI_API int keel_gauge_set(keel_gauge* gauge, double value);

/// 在当前值上增减 delta（可为负）。并发 Add 之间不丢更新（底层是 CAS 循环），
/// 但最终顺序不确定。任意线程可调用。
KEEL_CAPI_API int keel_gauge_add(keel_gauge* gauge, double delta);

/// 读取当前值。out 不能为 NULL；快照是 relaxed 原子读，与并发写之间没有同步语义。
KEEL_CAPI_API int keel_gauge_get(const keel_gauge* gauge, double* out);

/// 释放 Gauge 句柄。只销毁 C 层句柄，**不注销**注册表里的指标（与 Counter /
/// Histogram 没有注销入口一致）；同名再 create 会拿回同一个底层 Gauge 对象。
/// NULL、重复 destroy、以及 metrics 已销毁后再 destroy 都是安全的空操作。
KEEL_CAPI_API void keel_gauge_destroy(keel_gauge* gauge);

/// 给名为 name 的计数器加 delta（delta = 0 合法，用于"注册但先不加"）。
KEEL_CAPI_API int keel_metrics_counter_add(keel_metrics* metrics, const char* name, uint64_t delta);

/// 给名为 name 的直方图记录一次延迟（ns）。
KEEL_CAPI_API int keel_metrics_histogram_record(keel_metrics* metrics, const char* name,
                                                uint64_t ns);

/// 把
///   {"counters":{"名字":整数,...},"histograms":{"名字":{"count":..,"min":..,
///    "max":..,"sum":..,"mean":..,"p50":..,"p90":..,"p99":..,"p999":..},...}}
/// 写进调用方缓冲区，并保证 NUL 结尾。键按字典序输出，键名做 JSON 转义。
///
/// **契约**：只有注册过 Gauge 时才会在末尾多出 `"gauges":{"名字":数字,...}`；
/// 从没用过 Gauge 的注册表（含空表）导出与旧版逐字节一致，空表固定是
/// `{"counters":{},"histograms":{}}`。Gauge 的 NaN 写成 null，非有限值钳到
/// ±1e308——新键不会让既有 JSON 解析器拿到非法字面量。
///
/// *out_len 必填：算得出长度时（成功 / 缓冲区不足）写入**所需字节数（含结尾
/// NUL）**，句柄无效时写 0。
///   - buf 为 NULL 或 buf_len < 所需字节数：返回 KEEL_ERROR_INVALID_ARGUMENT
///     （按接口约定，这里不用 KEEL_ERROR_BUFFER_TOO_SMALL），调用方可以先用
///     buf = NULL 探长度再分配；
///   - 成功返回 KEEL_OK，buf 中是 NUL 结尾的 JSON。
/// out_len 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT。
KEEL_CAPI_API int keel_metrics_export_json(keel_metrics* metrics, char* buf, size_t buf_len,
                                           size_t* out_len);

/// 销毁。NULL 与重复调用都是安全的空操作。
KEEL_CAPI_API void keel_metrics_destroy(keel_metrics* metrics);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* KEEL_CAPI_RUNTIME_H_ */
