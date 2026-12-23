// Keel Supervisor：降级链执行器（header-only）。
//
// 规格见 docs/01-architecture.md §11.2（降级链由 Supervisor 执行，中间件只提供机制、
// 不内置业务决策）与 docs/03-runtime.md §4.7（看门狗只上报状态，不重启进程）。
// 接口、决策理由与已知不足见 docs/29-supervisor.md；`degradations` 的原始设计稿
// 见 docs/02-api.md §14（U-15：有降级策略、没有执行者）。
//
// 它只做四件事：
//   ① 收集触发源（Report）：把"某路健康/不健康"写进一张小表，不读时钟、不分配；
//   ② 防抖确认（Tick）：不健康必须连续保持 confirm_ns 才算确认，中间恢复就清零；
//   ③ 执行动作（Tick）：按规则迁移级别，把动作派发到独立线程，自己从不等待；
//   ④ 保守恢复（Tick）：所有触发源都健康 + 静默期 + （必要时）人工确认，逐级下降。
//
// 它是**机制**不是策略：有几级、什么条件降到哪一级、每一级做什么，全部由调用方用
// DegradationRule + OnAction 声明。中间件不知道"限速"是什么意思，也不替应用决定
// "感知丢了能不能继续开"——那是 ODD / MRM 的职责（docs/04-safety.md）。
//
// ── 五个核心决策（完整理由见 docs/29-supervisor.md §4）────────────────────────
//
// 1. 防抖：确认窗口按"规则的适用期"计时。触发源一旦恢复（Report(trigger, true)）
//    窗口立即作废；即使恢复发生在两次 Tick 之间，epoch 也会让窗口重来。所以偶发
//    丢一帧不会降级，而"降级后一直不恢复"会稳定地逐级升级。
//
// 2. 动作失败：**不重试，直接升级**；一次降级事件里每一级只尝试一次。降级动作失败
//    说明系统比预期更坏（刹车指令发不出去），把剩下的时间预算再花在同一条已经失败
//    的通路上，是拿风险换重试；而升级是朝"更安全"方向的单调搜索。到达 kEmergency
//    后不再升级，也不再自动重试——软件降级链的尽头是硬件或人。
//
// 3. 恢复：**逐级 + 静默期 + 从 confirmation_from 起必须显式确认**，一次只降一级，
//    每级重新安静 recovery_hold_ns；任何触发源再次不健康就作废静默期与确认。
//    kSafeStop 默认必须 ConfirmRecovery()，因为"刚停下就自动恢复"是真实系统里最
//    危险的抖动：人还没反应过来，车又开始加速。
//
// 4. 多触发源：同时确认时取**最严一级**（Level 序号最大者），与谁先上报无关；只执行
//    该级别的动作，较轻的级别不执行。`from` 的语义是"最早从哪一级开始生效"，即
//    `current >= from`，所以一条从 kNormal 声明的规则在已经降到 kDegraded 之后仍然
//    有效——否则三条规则并发确认时，谁先到点谁说话，结果取决于 Tick 的对齐。
//
// 5. Tick 实时性：动作在独立线程跑，Tick 只做原子读写，从不等待动作。动作超过
//    action_timeout_ns 没返回就按失败处理（升级），卡住的线程被放弃（detached，
//    结果丢弃）。并发动作数由 max_inflight_actions 硬限，槽位耗尽时级别照常迁移
//    但不派发动作（计入 action_dropped），不会无限开线程。
//
// ── 动作收尾与析构语义（本次新增的公开契约）──────────────────────────────────
//
// "动作写完了没有"必须是**一个 API**，而不是每个调用方自己发明的 sleep / 轮询
// stats()。这条握手以前被三份测试各自发明了一次，其中两份发明错了（TSan 实报
// 数据竞争），所以这里把它变成类型上的一件事：
//
//   1. ActionCount()         已派发到动作线程的动作累计数（单调；含线程创建失败的尝试）。
//   2. CompletedActionCount() 已收尾的动作累计数（动作线程返回后 +1，先于唤醒等待者）。
//   3. PendingActions()      已派发但还没返回的动作数。可轮询、无锁、不分配。
//   4. WaitForActions(t)     等"调用时刻已派发"的动作**全部**返回；返回是否等到。
//   5. WaitForCompletedActions(n, t)
//                            等到累计收尾数 >= n；用于"有动作故意卡着，但另一个必须完成"。
//
// 两个 Wait 都只建立 happens-before，**不**替你 Tick（Tick 只能由唯一监控线程调用）：
// 返回 true 之后，调用方可以安全销毁任何被动作捕获的对象；要让 stats()/level() 反映
// 结果，再 Tick 一拍即可。timeout_ns == 0 表示不设上限（与 action_timeout_ns 的 0 一致）。
//
// **析构语义的决策：析构先 WaitForActions(destruct_wait_ns)，即有界等待。**
//
// 为什么析构要等（而不是"文档要求调用方自己等"）：不等的时候，"动作捕获的对象必须
// 活得比动作久"这条契约在每次忘记时就是 UAF。它已经被三个测试文件各违反过一次
// （tests/supervisor_test.cc、tests/fault_matrix_test.cc 的 F05/F06、
// tests/supervisor_config_test.cc），说明"靠文档"不成立。默认安全 > 默认快。
//
// 为什么是**有界**等待（而不是 join 到底）：卡死的动作是本类**明确允许**的（超时即
// 按失败升级、线程被放弃）。无限等待会把"一个动作卡死"升级成"进程无法退出"——在
// 安全路径上后者更糟。所以取 Options::destruct_wait_ns（默认 100 ms）为预算：
//   - 代价：析构最坏多花 destruct_wait_ns。正常动作远快于此，等于不花。
//   - 残留：超预算的动作线程仍可能访问它捕获的对象。此时老契约（捕获对象必须活得
//     比动作久）继续生效——这条残留无法用任何 API 消除（C++ 不能取消线程），只能由
//     调用方用 WaitForActions(0) 把它变成硬保证。
//
// 为什么不用 shared_from_this / weak_ptr：动作线程**从来没有碰过 Supervisor**（只碰
// shared_ptr<Job> 与 shared_ptr<ActionTracker>，所以析构后它写的仍是自己的堆对象）。
// 危险的是动作里捕获的**调用方对象**，weak_ptr 管不到它们；而且 shared_from_this 会
// 禁止栈上构造（本仓库的测试与胶水全是栈上 / unique_ptr）。唯一能把"调用方对象"与
// "动作线程"排出先后的手段是 happens-before，也就是等。
//
// ── 线程模型 ────────────────────────────────────────────────────────────────
//
//   - Report()/Clear()/level()/stats()：任意线程。Report 只有两次原子操作，不读时钟、
//     不分配、不调用用户代码，可以放在 RT 线程里（与 Watchdog::Beat 同一约束）。
//   - Tick()：只应由**一个**监控线程调用（同 Watchdog::Check），不支持并发/可重入。
//   - OnAction()/SetLevelCallback()：初始化或控制面调用；OnAction 必须早于第一次
//     Tick，且不与 Tick 并发（注册表在 Tick 里线性查找，没有加锁）。
//   - ConfirmRecovery()/Retry()：控制面调用，与 Tick 并发安全——它们只写原子标志，
//     真正的状态迁移一律发生在 Tick 里。
//   - 级别回调：运行在 Tick() 所在线程，必须短小且不得调用 Tick()（会自锁/重入）。
//     回调里可以安全地调用 Report()。
//   - 动作：运行在 Supervisor 自己起的线程里，可以阻塞；**不得捕获 Supervisor 自身**。
//     捕获的对象必须活到 WaitForActions() 返回（或析构返回）为止：析构会**有界地**
//     等动作收尾；超预算被放弃的动作仍然受老契约约束（捕获对象必须活得比动作久）。
//
// ── 时间基准 ────────────────────────────────────────────────────────────────
//
// 只用 steady_clock；NowFn 注入只用于确定性测试。时钟回退（now < 上一拍）时整个
// Tick 被跳过并计入 clock_regressions：既不放行、也不误判恢复（同 health.h）。
// 代价是回退期间状态机冻结在上一拍，这是纯防御路径，生产用 steady_clock 不会触发。
//
// ── 退化输入的语义（测试里逐条钉死）──────────────────────────────────────────
//
//   - 空规则集：任何 Report 都是未知触发源（返回 false，不崩溃），级别永远 kNormal。
//   - from >= to 的规则、空 trigger：配置错误，构造时丢弃并计入 invalid_rules。
//   - 空 action 名 / 未注册的 action 名：级别照常迁移（安全状态不依赖动作是否注册），
//     计入 action_missing——安全决策与动作执行是两件事，前者不能等后者。
//   - confirm_ns == 0：第一次 Tick 就确认（不需要等下一拍）。
//   - action_timeout_ns == 0：不设超时（动作可以永久跑）。与 health.h 的 0 语义相反，
//     因为"动作 0 预算"没有意义，而"不设上限"是明确的选择。
//   - recovery_hold_ns == 0：不需要静默期（仍然逐级、仍然要过确认门）。
//   - max_inflight_actions == 0：按 1 处理；上限 kMaxJobs。
//   - Report 未知触发源：返回 false，不静默成功（同 Watchdog::Beat 的约定）。

#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace keel {

/// 降级级别。序号即严重度：kNormal < kDegraded < kSafeStop < kEmergency。
///
/// 只有 4 级是刻意的：级别越多，"当前在哪一级"越难在几十毫秒内达成一致，而且每一级
/// 都要有真实可执行的动作——没有动作的级别只是把风险藏起来（见 action_missing）。
enum class Level : uint8_t {
    kNormal = 0,     // 正常
    kDegraded = 1,   // 降级：限速 / 降频 / 切备用输入
    kSafeStop = 2,   // 最小风险策略：减速靠边停车
    kEmergency = 3,  // 紧急：立即停车 / 断电 / 交给人或硬件
};

/// 级别名（日志 / 测试失败信息用）。
inline const char* LevelName(Level level) {
    switch (level) {
        case Level::kNormal:
            return "normal";
        case Level::kDegraded:
            return "degraded";
        case Level::kSafeStop:
            return "safe_stop";
        case Level::kEmergency:
            return "emergency";
    }
    return "unknown";
}

/// 一条降级规则：当 `trigger` 被确认为不健康、当前级别满足 `from <= level < to` 时，
/// 保持 `confirm_ns` 后迁到 `to`，并调用名为 `action` 的动作。
///
/// `trigger` / `action` 是**字符串常量**，Supervisor 在构造时复制一份，之后调用方
/// 不必维持它们的生命周期。
struct DegradationRule {
    const char* trigger;  // 触发条件名，如 "perception.fatal"
    Level from;           // 从哪一级开始适用（current >= from）
    Level to;             // 迁到哪一级（必须比 from 严重，否则规则非法）
    uint64_t confirm_ns;  // 持续多久才确认（防抖）；0 = 下一拍就确认
    const char* action;   // 动作名，由应用用 OnAction() 注册
};

/// 降级链执行器。一个进程一个（或每个控制域一个），由监控线程按固定周期 Tick()。
class Supervisor {
public:
    /// 动作：入参是**要进入的目标级别**，返回 false 表示动作执行失败。
    ///
    /// 运行在 Supervisor 自己的线程里（不在 Tick 线程），可以阻塞，但必须可被放弃：
    /// 超时后 Supervisor 会把它当成失败并继续升级，迟到的结果直接丢弃。
    ///
    /// 捕获对象的生命周期：必须活到 WaitForActions() 返回（或 Supervisor 析构返回）。
    /// 只要动作在 destruct_wait_ns 内返回，析构本身就是那条 happens-before 边；超过
    /// 预算被放弃的动作只能由调用方自己保证（见文件头"动作收尾与析构语义"）。
    using Action = std::function<bool(Level)>;

    /// 级别迁移回调（日志 / 上层联动）。运行在 Tick() 线程，必须短小。
    using LevelCallback = std::function<void(Level from, Level to)>;

    /// 单调时间源，返回纳秒。为空时直接用 steady_clock；注入只用于确定性测试。
    using NowFn = std::function<uint64_t()>;

    struct Options {
        /// 单个动作的超时。0 = 不设超时（动作可以永久阻塞）。
        /// 超时按"动作失败"处理：升级到下一级，卡住的线程被放弃。
        uint64_t action_timeout_ns = 100ull * 1000 * 1000;

        /// 析构时等动作收尾的预算。0 = 不设上限（析构可能永久阻塞）。
        ///
        /// 它只决定"卡死的动作最多能把析构拖多久"，默认与 action_timeout_ns 同量级：
        /// 运行期已经把超过这个预算的动作当成失败，收尾时再等更久也买不到正确性。
        /// 如果某个级别有**合法**的长动作（CAN 下发、执行器使能），把它调到 >= 最慢
        /// 合法动作，否则析构可能在动作还在写捕获对象时就返回。
        uint64_t destruct_wait_ns = 100ull * 1000 * 1000;

        /// 恢复前的静默期：所有触发源健康、且没有动作在飞，连续安静这么久才降一级。
        /// 0 = 不需要静默期（仍然逐级、仍然要过确认门）。
        uint64_t recovery_hold_ns = 1ull * 1000 * 1000 * 1000;

        /// 从这一级起，恢复需要显式 ConfirmRecovery()（人工 / 更高层决策）。
        /// 默认 kSafeStop：kDegraded -> kNormal 自动，kSafeStop / kEmergency 必须确认。
        Level confirmation_from = Level::kSafeStop;

        /// ConfirmRecovery 授权的有效期。0 = 不超时（与旧行为一致）。
        /// 超过后下一次 Tick 丢弃授权，调用方必须重新确认。
        uint64_t recovery_auth_ns = 0;

        /// 为 true 时，从 kDegraded 到最严重的降级目标之间，每一级都必须有一条
        /// from < to 的规则。空表不检查。关掉它才能写"跳级"配置。
        bool require_level_coverage = true;

        /// 同时允许在飞的动作数（含卡死的）。上限 kMaxJobs，0 按 1 处理。
        /// 槽位耗尽时不再派发动作：级别照常迁移，计入 action_dropped。
        size_t max_inflight_actions = 4;

        /// 单调时间源；为空用 steady_clock。
        NowFn now = nullptr;
    };

    /// 计数快照。全部是累计值（单调不减），进程重启才清零。
    struct Stats {
        uint64_t reports = 0;            // Report() 调用次数（含 healthy）
        uint64_t unknown_triggers = 0;   // 未在规则里声明的触发源
        uint64_t transitions = 0;        // 向更严重级别的迁移次数
        uint64_t recoveries = 0;         // 向更轻级别的迁移次数
        uint64_t escalations = 0;        // 其中由"动作失败/超时"触发的升级
        uint64_t retries = 0;            // 显式 Retry() 生效次数
        uint64_t action_ok = 0;          // 动作返回 true
        uint64_t action_failed = 0;      // 动作返回 false / 抛异常
        uint64_t action_timed_out = 0;   // 动作超时（按失败处理）
        uint64_t action_missing = 0;     // 动作名为空或未注册
        uint64_t action_dropped = 0;     // 没有空闲槽位 / 线程创建失败
        uint64_t discarded_results = 0;  // 超时或被更严重降级接管后才返回的结果（丢弃）
        uint64_t confirm_windows = 0;    // 进入确认窗口的次数（抖动越频繁越大）
        uint64_t clock_regressions = 0;  // Tick 看到时钟回退的次数
        uint64_t invalid_rules = 0;      // 构造时丢弃的非法规则
        uint64_t last_event_ns = 0;      // 最近一次派发动作的时刻
        std::string last_action;         // 最近一次派发的动作名
        std::string last_trigger;        // 最近一次 Report 的触发源
    };

    /// `rules` 在构造时复制一份；非法规则被丢弃并计入 stats().invalid_rules。
    ///
    /// （这里不用 `Options options = Options{}` 作默认实参：嵌套类的默认成员初始化器
    /// 在类内默认实参里不可见，clang 会直接报错。）
    explicit Supervisor(std::vector<DegradationRule> rules)
        : Supervisor(std::move(rules), Options{}) {}
    Supervisor(std::vector<DegradationRule> rules, Options options);

    Supervisor(const Supervisor&) = delete;
    Supervisor& operator=(const Supervisor&) = delete;
    // 不提供移动：动作线程持有内部槽位，迁移对象没有意义。
    Supervisor(Supervisor&&) = delete;
    Supervisor& operator=(Supervisor&&) = delete;

    /// 析构：先 WaitForActions(destruct_wait_ns)（有界），再销毁。
    ///
    /// 动作线程只持有 shared_ptr<Job> + shared_ptr<ActionTracker>，从不碰 Supervisor
    /// 的成员，所以"超预算被放弃的动作"不会访问已析构的 Supervisor；它可能访问的是
    /// 自己捕获的**调用方对象**，那部分只能由调用方保证（见文件头）。
    ~Supervisor();

    /// 注册动作。同名重复注册以最后一次为准；空名字或空函数被忽略。
    ///
    /// 初始化阶段调用，必须早于第一次 Tick()，且不得与 Tick() 并发。
    void OnAction(const char* name, Action fn);

    /// 喂一个事件：来自看门狗 / 应用自检 / 外部命令。
    ///
    /// `healthy == false` 表示触发源不健康；`true` 表示解除。返回 false 表示这个
    /// 触发源没有在规则里声明（不记录、不崩溃、不静默成功）。任意线程可调用。
    ///
    /// 注意：这里只改"触发源状态"，**不迁移级别**。级别只由 Tick() 推进，所以
    /// 从 Report 到降级最多有一个 Tick 的延迟（默认 10-100 ms）。
    bool Report(const char* trigger, bool healthy);

    /// 触发源解除（= Report(trigger, true)）。**不会**立即把级别降回去：恢复要走
    /// 静默期 + 确认门，见 Tick()。名字叫 Clear 是因为它不是"恢复系统"，只是
    /// "这条触发源不再成立"。
    bool Clear(const char* trigger) { return Report(trigger, true); }

    /// 推进状态机。只允许一个监控线程调用；每次最多迁移一级。
    ///
    /// Tick 的周期同时决定了三件事的分辨率：确认窗口、静默期、动作超时检测。
    /// 它从不等待动作：动作在自己的线程里跑，这里只轮询结果。
    void Tick();

    /// 当前级别。任意线程可读（原子读）。
    Level level() const { return level_.load(std::memory_order_acquire); }

    /// 显式确认可以离开 kSafeStop / kEmergency（人工确认或更高层决策）。
    ///
    /// 语义是"授权"不是"立即恢复"：返回 true 只表示登记了授权，真正的下降仍要等
    /// Tick 满足静默期。一次授权只允许降一级；任何新故障都会作废它。
    /// 返回 false 表示现在不需要确认（级别低于 confirmation_from）或还有触发源
    /// 不健康（此时给了也不会被采用）。
    bool ConfirmRecovery();

    /// 显式重试当前级别**最后一次失败**的动作（控制面操作）。
    ///
    /// 只有"已经到顶（kEmergency）且动作失败/超时"时才有待重试项；它是一次性的，
    /// 用完即失效，失败后会重新登记。除了这个入口，Supervisor 不会自动重试任何动作。
    /// 返回 false 表示没有待重试项。
    bool Retry();

    /// 级别迁移回调。传 nullptr 关闭。与 Tick() 并发安全（Tick 入口拷贝一次）。
    void SetLevelCallback(LevelCallback cb);

    /// 计数快照。
    Stats stats() const;

    /// 已派发到动作线程的动作累计数（单调不减）。
    ///
    /// 只统计**真的起了线程**的动作：动作名为空/未注册（action_missing）、槽位耗尽
    /// （action_dropped）不计入——它们在 stats() 里各有计数器。任意线程可读。
    uint64_t ActionCount() const { return tracker_->dispatched.load(std::memory_order_acquire); }

    /// 已收尾的动作累计数（动作线程返回后 +1，含超时/被放弃之后才返回的动作）。
    uint64_t CompletedActionCount() const {
        return tracker_->completed.load(std::memory_order_acquire);
    }

    /// 已派发但**还没返回**的动作数（= ActionCount() - CompletedActionCount()）。
    ///
    /// 0 表示没有任何动作线程还在跑，可以安全销毁动作捕获的对象。可轮询：只读两个
    /// 原子量，不加锁、不分配、不调用用户代码。任意线程可读。
    size_t PendingActions() const {
        const uint64_t dispatched = tracker_->dispatched.load(std::memory_order_acquire);
        const uint64_t completed = tracker_->completed.load(std::memory_order_acquire);
        return dispatched > completed ? static_cast<size_t>(dispatched - completed) : 0;
    }

    /// 等**调用时刻已派发**的动作全部返回。返回是否在预算内等到。
    ///
    /// 返回 true 时，所有动作线程对捕获对象的访问都已结束（release/acquire 配对），
    /// 调用方从此可以安全销毁这些对象。它**不**回收结果：要更新 stats()/level()，
    /// 由唯一的 Tick 线程再 Tick 一拍。调用时刻之后新派发的动作不在等待范围内。
    ///
    /// `timeout_ns == 0` 表示不设上限——它与 `action_timeout_ns == 0` 同一约定，不是
    /// "立刻返回"。超预算返回 false，`PendingActions()` 会告诉你还剩几个。
    ///
    /// 不得在动作内部调用（会等到自己）；与析构并发调用属于调用方违约（同 Tick）。
    bool WaitForActions(uint64_t timeout_ns);

    /// 等**累计收尾数**达到 `completed_count`。用于"某个动作故意卡着，但另一个必须
    /// 完成"的场合（例如验证卡死的动作没有堵住降级链）。返回是否在预算内等到。
    ///
    /// 与 WaitForActions 一样只建立 happens-before、不回收结果；`timeout_ns == 0`
    /// 表示不设上限。
    bool WaitForCompletedActions(uint64_t completed_count, uint64_t timeout_ns);

    /// 规则 / 触发源数量（配置自检用）。
    size_t rule_count() const { return rules_.size(); }
    size_t trigger_count() const { return triggers_.size(); }

    /// 某个触发源当前是否不健康；未声明返回 false。
    bool trigger_unhealthy(const char* trigger) const;

    /// 是否有动作正在飞（或已派发未回收）。
    bool action_in_flight() const {
        return (flags_.load(std::memory_order_acquire) & kFlagActionInFlight) != 0;
    }

    /// 静默期已满足、不需要确认就会在下一拍降级（恢复路径自检用）。
    bool recovery_ready() const {
        return (flags_.load(std::memory_order_acquire) & kFlagRecoveryReady) != 0;
    }

    /// 静默期已满足，只差一次 ConfirmRecovery()。
    bool awaiting_confirmation() const {
        return (flags_.load(std::memory_order_acquire) & kFlagAwaitingConfirmation) != 0;
    }

private:
    static constexpr size_t kNoIndex = static_cast<size_t>(-1);
    static constexpr uint64_t kNoAttempt = 0;
    static constexpr size_t kMaxJobs = 8;
    /// Wait 的预算上限（≈285 年）：只是把 uint64 -> int64 的时长转换封在安全区里，
    /// 免得一个巨大值转成负数后变成"立刻超时"。
    static constexpr uint64_t kMaxWaitNs = 9'000'000'000'000'000'000ull;

    /// 动作槽位的状态。只有 Tick() 会把它置回 kFree（kJobQueued 由 Tick 写，
    /// kJobRunning/kJobOk/kJobFailed 由动作线程写，kJobTimedOut 由 Tick 竞争写）。
    enum JobState : int {
        kJobFree = 0,
        kJobQueued = 1,
        kJobRunning = 2,
        kJobOk = 3,
        kJobFailed = 4,
        kJobTimedOut = 5,
    };

    /// 一个动作槽位。由 Supervisor 与动作线程共享（shared_ptr），所以 Supervisor
    /// 析构后动作线程仍然安全：它只写自己的槽位，不碰 Supervisor。
    struct Job {
        std::atomic<int> state{kJobFree};
        std::shared_ptr<Action> fn;  // 注册时构造好的副本：派发时只拷 shared_ptr，不分配
        Level level = Level::kNormal;
        uint64_t attempt = kNoAttempt;
        uint64_t posted_ns = 0;
    };

    /// 动作收尾的账本。与 Job 一样用 shared_ptr 与动作线程共享：Supervisor 析构后
    /// 线程仍然只写这块堆内存，不会 UAF。
    ///
    /// 两个计数是原子量（任意线程可轮询，不加锁）；mutex + cv **只**用于"睡-醒"握手，
    /// 不保护计数本身。这样 PendingActions() 这条热路径（测试轮询）完全不碰锁。
    struct ActionTracker {
        std::atomic<uint64_t> dispatched{0};
        std::atomic<uint64_t> completed{0};
        std::mutex mutex;
        std::condition_variable cv;
    };

    /// 触发源。name 构造后只读；其余字段任意线程可读写（原子）。
    ///
    /// `epochs` 在每次"健康状态真正翻转"时 +1，用来让确认窗口能感知两次 Tick 之间
    /// 发生的"恢复又故障"——否则 10 ms 的 Tick 会把一段 1 ms 的恢复吃掉，窗口继续
    /// 累计，防抖就名存实亡。
    struct TriggerSlot {
        std::string name;
        std::atomic<bool> unhealthy{false};
        std::atomic<uint64_t> epochs{0};
    };

    /// 一条规则的运行期状态。armed_* 只由 Tick() 线程读写。
    struct RuleState {
        std::string trigger;
        std::string action;
        Level from = Level::kNormal;
        Level to = Level::kNormal;
        uint64_t confirm_ns = 0;
        size_t trigger_index = 0;
        bool armed = false;        // 确认窗口是否已开始
        uint64_t armed_ns = 0;     // 窗口起点（Tick 时刻）
        uint64_t armed_epoch = 0;  // 窗口绑定在触发源的哪个 epoch 上
    };

    struct ActionEntry {
        std::string name;
        std::shared_ptr<Action> fn;
    };

    /// 本拍要执行的迁移（Tick 内部的一次性决策）。
    struct Decision {
        bool change = false;
        bool escalation = false;  // 由动作失败/超时触发
        Level to = Level::kNormal;
        const char* action = nullptr;
    };

    static constexpr uint32_t kFlagActionInFlight = 1u << 0;
    static constexpr uint32_t kFlagRecoveryReady = 1u << 1;
    static constexpr uint32_t kFlagAwaitingConfirmation = 1u << 2;
    static constexpr uint32_t kFlagRetryPending = 1u << 3;

    uint64_t NowNs() const;
    static void FinishAction(const std::shared_ptr<ActionTracker>& tracker);
    bool WaitCompleted(uint64_t target_completed, uint64_t timeout_ns);
    size_t FindTrigger(const char* name) const;
    size_t InternTrigger(const std::string& name);
    std::shared_ptr<Action> FindAction(const char* name) const;
    const char* ActionForLevel(Level level) const;
    bool AnyUnhealthy() const;

    Decision PollActions(uint64_t now);
    Decision EvaluateRules(uint64_t now);
    Decision TryRecover(uint64_t now);
    void ApplyTransition(Level from, const Decision& decision, uint64_t now);
    void PostAction(Level level, const char* name, uint64_t now);
    void PublishFlags(uint64_t now);

    // 顺序与构造函数的初始化列表一致（-Wreorder）。
    Options options_;
    // TriggerSlot 里是原子量（不可移动），所以用 unique_ptr 装，避免 vector 扩容时移动。
    std::vector<std::unique_ptr<TriggerSlot>> triggers_;
    std::vector<RuleState> rules_;
    std::vector<ActionEntry> actions_;
    std::vector<std::shared_ptr<Job>> jobs_;
    std::shared_ptr<ActionTracker> tracker_ = std::make_shared<ActionTracker>();

    std::atomic<Level> level_{Level::kNormal};
    std::atomic<uint32_t> flags_{0};
    std::atomic<bool> confirmed_{false};      // 人工确认授权（ConfirmRecovery 写，Tick 消费）
    std::atomic<uint64_t> confirmed_at_ns_{0};
    std::string last_action_;
    std::string last_trigger_;
    uint64_t last_event_ns_ = 0;
    std::atomic<bool> retry_pending_{false};  // 到顶后动作失败，等显式 Retry()
    std::atomic<bool> retry_requested_{false};

    mutable std::mutex callback_mutex_;
    LevelCallback level_callback_;

    struct Counters {
        std::atomic<uint64_t> reports{0};
        std::atomic<uint64_t> unknown_triggers{0};
        std::atomic<uint64_t> transitions{0};
        std::atomic<uint64_t> recoveries{0};
        std::atomic<uint64_t> escalations{0};
        std::atomic<uint64_t> retries{0};
        std::atomic<uint64_t> action_ok{0};
        std::atomic<uint64_t> action_failed{0};
        std::atomic<uint64_t> action_timed_out{0};
        std::atomic<uint64_t> action_missing{0};
        std::atomic<uint64_t> action_dropped{0};
        std::atomic<uint64_t> discarded_results{0};
        std::atomic<uint64_t> confirm_windows{0};
        std::atomic<uint64_t> clock_regressions{0};
        std::atomic<uint64_t> invalid_rules{0};
    };
    Counters counters_;

    // 以下字段只由 Tick() 线程读写。
    uint64_t last_tick_ns_ = 0;
    bool has_ticked_ = false;
    uint64_t attempt_seq_ = 0;
    uint64_t current_attempt_ = kNoAttempt;
    bool calm_armed_ = false;
    uint64_t calm_since_ns_ = 0;
};

// ============================================================== 实现

inline uint64_t Supervisor::NowNs() const {
    if (options_.now) {
        return options_.now();
    }
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

inline void Supervisor::FinishAction(const std::shared_ptr<ActionTracker>& tracker) {
    // 先记账再唤醒。release 保证动作对捕获对象的所有访问都先于这次递增；等待方用
    // acquire 读 completed，读到之后就能安全销毁那些对象（TSan 认这条边）。
    tracker->completed.fetch_add(1, std::memory_order_release);
    {
        // 空临界区：让"检查谓词 -> 入睡"与"递增 -> 唤醒"不可能交错，否则会丢唤醒。
        // 计数本身不用这把锁保护（见 ActionTracker 的注释）。
        std::lock_guard<std::mutex> lock(tracker->mutex);
    }
    tracker->cv.notify_all();
}

inline bool Supervisor::WaitCompleted(uint64_t target_completed, uint64_t timeout_ns) {
    const auto done = [this, target_completed]() {
        return tracker_->completed.load(std::memory_order_acquire) >= target_completed;
    };
    if (done()) {
        return true;
    }
    std::unique_lock<std::mutex> lock(tracker_->mutex);
    if (timeout_ns == 0) {
        // 与 action_timeout_ns 的 0 同一约定：不设上限。
        tracker_->cv.wait(lock, done);
        return true;
    }
    const uint64_t budget_ns = timeout_ns > kMaxWaitNs ? kMaxWaitNs : timeout_ns;
    return tracker_->cv.wait_for(lock, std::chrono::nanoseconds(static_cast<int64_t>(budget_ns)),
                                 done);
}

inline bool Supervisor::WaitForActions(uint64_t timeout_ns) {
    // 快照"调用时刻已派发"的数量：之后新派发的动作不在这次等待的范围内（调用方按
    // 语义自己再等一次即可）。析构时没有并发 Tick，所以快照就是全部。
    return WaitCompleted(tracker_->dispatched.load(std::memory_order_acquire), timeout_ns);
}

inline bool Supervisor::WaitForCompletedActions(uint64_t completed_count, uint64_t timeout_ns) {
    return WaitCompleted(completed_count, timeout_ns);
}

inline Supervisor::~Supervisor() {
    // 有界等待（0 = 无限，由调用方显式选择）。超预算的动作被放弃，见文件头的决策说明。
    WaitForActions(options_.destruct_wait_ns);
}

inline Supervisor::Supervisor(std::vector<DegradationRule> rules, Options options)
    : options_(std::move(options)) {
    if (options_.max_inflight_actions == 0) {
        options_.max_inflight_actions = 1;
    }
    if (options_.max_inflight_actions > kMaxJobs) {
        options_.max_inflight_actions = kMaxJobs;
    }
    jobs_.reserve(options_.max_inflight_actions);
    for (size_t i = 0; i < options_.max_inflight_actions; ++i) {
        jobs_.push_back(std::make_shared<Job>());
    }

    for (const DegradationRule& rule : rules) {
        RuleState state;
        state.trigger = (rule.trigger != nullptr) ? rule.trigger : "";
        state.action = (rule.action != nullptr) ? rule.action : "";
        state.from = rule.from;
        state.to = rule.to;
        state.confirm_ns = rule.confirm_ns;
        // 非法规则：空触发源、或 from >= to（"降级"不能往更轻的方向走，
        // 同级别更是无意义）。丢弃并计数，而不是让它在运行期变成一次静默的无效迁移。
        if (state.trigger.empty() || state.from >= state.to) {
            counters_.invalid_rules.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        state.trigger_index = InternTrigger(state.trigger);
        rules_.push_back(std::move(state));
    }
}

inline void Supervisor::OnAction(const char* name, Action fn) {
    if (name == nullptr || *name == '\0' || !fn) {
        return;
    }
    std::shared_ptr<Action> shared = std::make_shared<Action>(std::move(fn));
    for (ActionEntry& entry : actions_) {
        if (entry.name == name) {
            entry.fn = std::move(shared);
            return;
        }
    }
    actions_.push_back(ActionEntry{name, std::move(shared)});
}

inline size_t Supervisor::FindTrigger(const char* name) const {
    if (name == nullptr) {
        return kNoIndex;
    }
    for (size_t i = 0; i < triggers_.size(); ++i) {
        if (triggers_[i]->name == name) {
            return i;
        }
    }
    return kNoIndex;
}

inline size_t Supervisor::InternTrigger(const std::string& name) {
    for (size_t i = 0; i < triggers_.size(); ++i) {
        if (triggers_[i]->name == name) {
            return i;
        }
    }
    triggers_.push_back(std::make_unique<TriggerSlot>());
    triggers_.back()->name = name;
    return triggers_.size() - 1;
}

inline std::shared_ptr<Supervisor::Action> Supervisor::FindAction(const char* name) const {
    if (name == nullptr) {
        return nullptr;
    }
    for (const ActionEntry& entry : actions_) {
        if (entry.name == name) {
            return entry.fn;
        }
    }
    return nullptr;
}

inline const char* Supervisor::ActionForLevel(Level level) const {
    for (const RuleState& rule : rules_) {
        if (rule.to == level && !rule.action.empty()) {
            return rule.action.c_str();
        }
    }
    return nullptr;
}

inline bool Supervisor::AnyUnhealthy() const {
    for (const std::unique_ptr<TriggerSlot>& trigger : triggers_) {
        if (trigger->unhealthy.load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

inline bool Supervisor::Report(const char* trigger, bool healthy) {
    counters_.reports.fetch_add(1, std::memory_order_relaxed);
    if (trigger != nullptr) {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        last_trigger_ = trigger;
        last_event_ns_ = NowNs();
    }
    const size_t index = FindTrigger(trigger);
    if (index == kNoIndex) {
        counters_.unknown_triggers.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    TriggerSlot& slot = *triggers_[index];
    if (healthy) {
        // 先写状态再抬 epoch：Tick 看到新 epoch 时，unhealthy 一定已经是 false。
        slot.unhealthy.store(false, std::memory_order_release);
        slot.epochs.fetch_add(1, std::memory_order_acq_rel);
    } else {
        const bool was = slot.unhealthy.exchange(true, std::memory_order_acq_rel);
        if (!was) {
            slot.epochs.fetch_add(1, std::memory_order_acq_rel);
        }
    }
    return true;
}

inline bool Supervisor::trigger_unhealthy(const char* trigger) const {
    const size_t index = FindTrigger(trigger);
    return index != kNoIndex && triggers_[index]->unhealthy.load(std::memory_order_acquire);
}

inline bool Supervisor::ConfirmRecovery() {
    if (level_.load(std::memory_order_acquire) < options_.confirmation_from) {
        return false;  // 不需要确认
    }
    if (AnyUnhealthy()) {
        return false;  // 还有故障：给了也不会被采用，别让调用方误以为已授权
    }
    confirmed_at_ns_.store(NowNs(), std::memory_order_relaxed);
    confirmed_.store(true, std::memory_order_release);
    return true;
}

inline bool Supervisor::Retry() {
    if (!retry_pending_.exchange(false, std::memory_order_acq_rel)) {
        return false;
    }
    retry_requested_.store(true, std::memory_order_release);
    return true;
}

inline void Supervisor::SetLevelCallback(LevelCallback cb) {
    std::lock_guard<std::mutex> lock(callback_mutex_);
    level_callback_ = std::move(cb);
}

inline Supervisor::Stats Supervisor::stats() const {
    Stats out;
    out.reports = counters_.reports.load(std::memory_order_relaxed);
    out.unknown_triggers = counters_.unknown_triggers.load(std::memory_order_relaxed);
    out.transitions = counters_.transitions.load(std::memory_order_relaxed);
    out.recoveries = counters_.recoveries.load(std::memory_order_relaxed);
    out.escalations = counters_.escalations.load(std::memory_order_relaxed);
    out.retries = counters_.retries.load(std::memory_order_relaxed);
    out.action_ok = counters_.action_ok.load(std::memory_order_relaxed);
    out.action_failed = counters_.action_failed.load(std::memory_order_relaxed);
    out.action_timed_out = counters_.action_timed_out.load(std::memory_order_relaxed);
    out.action_missing = counters_.action_missing.load(std::memory_order_relaxed);
    out.action_dropped = counters_.action_dropped.load(std::memory_order_relaxed);
    out.discarded_results = counters_.discarded_results.load(std::memory_order_relaxed);
    out.confirm_windows = counters_.confirm_windows.load(std::memory_order_relaxed);
    out.clock_regressions = counters_.clock_regressions.load(std::memory_order_relaxed);
    out.invalid_rules = counters_.invalid_rules.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        out.last_event_ns = last_event_ns_;
        out.last_action = last_action_;
        out.last_trigger = last_trigger_;
    }
    return out;
}

inline void Supervisor::Tick() {
    const uint64_t now = NowNs();

    // 时钟回退：整拍跳过，不做任何判定（同 health.h 的防御）。
    if (has_ticked_ && now < last_tick_ns_) {
        counters_.clock_regressions.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    last_tick_ns_ = now;
    has_ticked_ = true;

    LevelCallback callback;
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        callback = level_callback_;
    }

    const Level from = level_.load(std::memory_order_acquire);

    // ① 显式重试：只在没有在飞动作时生效（否则会同时跑两份同级别动作）。
    if (current_attempt_ == kNoAttempt && retry_requested_.load(std::memory_order_acquire) &&
        retry_requested_.exchange(false, std::memory_order_acq_rel)) {
        counters_.retries.fetch_add(1, std::memory_order_relaxed);
        PostAction(from, ActionForLevel(from), now);
    }

    // ② 回收动作结果并判超时；失败/超时 → 升级。
    // ③ 前向规则：只在 ② 没有决定升级时才看，保证"一次 Tick 最多迁移一级"。
    // ④ 恢复：只有前两者都安静时才考虑。
    Decision decision = PollActions(now);
    if (!decision.change) {
        decision = EvaluateRules(now);
    }
    if (!decision.change) {
        decision = TryRecover(now);
    }

    if (decision.change) {
        ApplyTransition(from, decision, now);
    }
    PublishFlags(now);

    if (decision.change && callback) {
        callback(from, decision.to);
    }
}

inline Supervisor::Decision Supervisor::PollActions(uint64_t now) {
    Decision decision;
    for (const std::shared_ptr<Job>& job : jobs_) {
        int state = job->state.load(std::memory_order_acquire);
        if (state == kJobFree) {
            continue;
        }
        const bool current = (current_attempt_ != kNoAttempt && job->attempt == current_attempt_);

        if (state == kJobQueued || state == kJobRunning) {
            // 超时判定。0 表示不设上限（动作可以永久跑，由调用方负责）。
            if (options_.action_timeout_ns == 0 || now < job->posted_ns ||
                now - job->posted_ns < options_.action_timeout_ns) {
                continue;
            }
            int expected = state;
            if (!job->state.compare_exchange_strong(
                    expected, kJobTimedOut, std::memory_order_acq_rel, std::memory_order_acquire)) {
                state = expected;  // 和动作线程撞上了：按它写下的最终态继续处理
            } else {
                counters_.action_timed_out.fetch_add(1, std::memory_order_relaxed);
                if (current && !decision.change) {
                    current_attempt_ = kNoAttempt;
                    if (job->level < Level::kEmergency) {
                        decision.change = true;
                        decision.escalation = true;
                        decision.to = static_cast<Level>(static_cast<uint8_t>(job->level) + 1);
                        decision.action = ActionForLevel(decision.to);
                    } else {
                        // 已经到顶：不再升级，只登记"可显式重试"。
                        retry_pending_.store(true, std::memory_order_release);
                    }
                }
                // 槽位继续占着：动作线程可能永远不返回（max_inflight 就是它的上限）。
                continue;
            }
        }

        if (state == kJobTimedOut) {
            continue;  // 等动作线程返回后回收
        }

        // state == kJobOk / kJobFailed：动作线程已经收尾，可以释放槽位。
        job->state.store(kJobFree, std::memory_order_release);
        if (state == kJobOk) {
            counters_.action_ok.fetch_add(1, std::memory_order_relaxed);
        } else {
            counters_.action_failed.fetch_add(1, std::memory_order_relaxed);
        }

        if (!current) {
            // 超时后 / 被更严重降级接管后才回来的结果：只记账，不影响状态机。
            counters_.discarded_results.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        current_attempt_ = kNoAttempt;
        if (state == kJobFailed && !decision.change) {
            if (job->level < Level::kEmergency) {
                decision.change = true;
                decision.escalation = true;
                decision.to = static_cast<Level>(static_cast<uint8_t>(job->level) + 1);
                decision.action = ActionForLevel(decision.to);
            } else {
                retry_pending_.store(true, std::memory_order_release);
            }
        }
    }
    return decision;
}

inline Supervisor::Decision Supervisor::EvaluateRules(uint64_t now) {
    Decision decision;
    const Level current = level_.load(std::memory_order_acquire);
    Level best = current;
    const char* best_action = nullptr;

    for (RuleState& rule : rules_) {
        const TriggerSlot& trigger = *triggers_[rule.trigger_index];
        const bool unhealthy = trigger.unhealthy.load(std::memory_order_acquire);
        const uint64_t epoch = trigger.epochs.load(std::memory_order_acquire);

        // 适用条件：触发源不健康、当前级别已经到达 from、还没到 to。
        // 不适用就清掉窗口——确认窗口只在"这条规则本来就会生效"的期间累计。
        if (!unhealthy || current < rule.from || current >= rule.to) {
            rule.armed = false;
            continue;
        }
        if (!rule.armed || rule.armed_epoch != epoch) {
            // 窗口起点取"本拍"而不是触发源的上报时刻：这样每一级都有自己的驻留时间，
            // 一条从 kNormal 声明的规则在降级后不会带着已经攒了几秒的窗口立刻再跳一级。
            rule.armed = true;
            rule.armed_ns = now;
            rule.armed_epoch = epoch;
            counters_.confirm_windows.fetch_add(1, std::memory_order_relaxed);
        }
        if (now - rule.armed_ns >= rule.confirm_ns && rule.to > best) {
            best = rule.to;
            best_action = rule.action.c_str();
        }
    }

    if (best > current) {
        decision.change = true;
        decision.to = best;
        decision.action = best_action;
    }
    return decision;
}

inline Supervisor::Decision Supervisor::TryRecover(uint64_t now) {
    Decision decision;
    const Level current = level_.load(std::memory_order_acquire);
    if (current == Level::kNormal) {
        calm_armed_ = false;
        return decision;
    }
    // 动作还在飞就不恢复：否则会出现"降级动作没跑完就开始撤销降级"。
    if (current_attempt_ != kNoAttempt) {
        calm_armed_ = false;
        return decision;
    }
    if (AnyUnhealthy()) {
        // 任何触发源再次不健康：静默期重来，且作废已给的人工确认。
        calm_armed_ = false;
        confirmed_.store(false, std::memory_order_release);
        return decision;
    }
    if (!calm_armed_) {
        calm_armed_ = true;
        calm_since_ns_ = now;
    }
    if (now - calm_since_ns_ < options_.recovery_hold_ns) {
        return decision;
    }
    if (current >= options_.confirmation_from) {
        if (confirmed_.load(std::memory_order_acquire) && options_.recovery_auth_ns > 0) {
            const uint64_t at = confirmed_at_ns_.load(std::memory_order_relaxed);
            if (now > at && now - at > options_.recovery_auth_ns) {
                confirmed_.store(false, std::memory_order_release);
            }
        }
        if (!confirmed_.load(std::memory_order_acquire)) {
            return decision;  // 静默期够了，等人
        }
        // 一次确认只降一级：下一级要重新确认（kSafeStop -> kDegraded -> kNormal
        // 只需要一次确认，因为 kDegraded 以下本来就自动）。
        confirmed_.store(false, std::memory_order_release);
    }
    decision.change = true;
    decision.to = static_cast<Level>(static_cast<uint8_t>(current) - 1);
    return decision;
}

inline void Supervisor::ApplyTransition(Level from, const Decision& decision, uint64_t now) {
    level_.store(decision.to, std::memory_order_release);
    if (decision.to > from) {
        counters_.transitions.fetch_add(1, std::memory_order_relaxed);
        if (decision.escalation) {
            counters_.escalations.fetch_add(1, std::memory_order_relaxed);
        }
    } else {
        counters_.recoveries.fetch_add(1, std::memory_order_relaxed);
    }
    // 迁移后静默期与确认都作废：任何一级都要重新安静下来才谈下一级。
    calm_armed_ = false;
    confirmed_.store(false, std::memory_order_release);
    retry_pending_.store(false, std::memory_order_release);

    if (decision.to > from) {
        PostAction(decision.to, decision.action, now);
    } else {
        // 恢复不派发动作：降级动作名表达的是"进入更安全的一级"，恢复往往是
        // "把参数改回去 / 重新使能"，语义不同（见 docs §4.3）。应用用级别回调
        // 自己恢复；如果它的恢复失败，重新 Report 一次故障即可，链条自然接手。
        current_attempt_ = kNoAttempt;
    }
}

inline void Supervisor::PostAction(Level level, const char* name, uint64_t now) {
    {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        last_event_ns_ = now;
        last_action_ = name != nullptr ? name : "";
    }
    if (name == nullptr || *name == '\0') {
        counters_.action_missing.fetch_add(1, std::memory_order_relaxed);
        current_attempt_ = kNoAttempt;
        return;
    }
    std::shared_ptr<Action> fn = FindAction(name);
    if (!fn) {
        // 配置错误：级别照常迁移（安全状态不能依赖动作有没有注册），但要够响。
        counters_.action_missing.fetch_add(1, std::memory_order_relaxed);
        current_attempt_ = kNoAttempt;
        return;
    }
    std::shared_ptr<Job> job;
    for (const std::shared_ptr<Job>& candidate : jobs_) {
        if (candidate->state.load(std::memory_order_acquire) == kJobFree) {
            job = candidate;
            break;
        }
    }
    if (!job) {
        // 在飞动作已达上限（多半是前面的动作卡死了）：不再开线程，级别照常迁移。
        counters_.action_dropped.fetch_add(1, std::memory_order_relaxed);
        current_attempt_ = kNoAttempt;
        return;
    }

    job->fn = std::move(fn);
    job->level = level;
    job->posted_ns = now;
    job->attempt = ++attempt_seq_;
    current_attempt_ = job->attempt;
    job->state.store(kJobQueued, std::memory_order_release);
    // 先记账再起线程：这样"等已派发动作收尾"的调用方一定看得见这一笔。线程创建立刻
    // 失败时没有线程替它记账，由下面的 catch 补一笔。
    tracker_->dispatched.fetch_add(1, std::memory_order_release);

    // 线程创建失败（EAGAIN / 资源耗尽）必须当作动作失败，而不是让异常冒到 Tick。
    // 这里不在 Tick 里等待动作：线程起来就返回，结果靠下一次 Tick 轮询。
    try {
        // 只捕获 job 与 tracker（都是 shared_ptr），**不捕获 this**：析构后这条线程
        // 仍然只写自己的堆对象，不会碰 Supervisor 的成员。
        std::thread([job, tracker = tracker_]() {
            // CAS 而不是 store：如果 Tick 已经把这个槽位判成超时，就不要把它改回
            // "运行中"——否则下一次 Tick 会重复计一次超时。
            int expected = kJobQueued;
            job->state.compare_exchange_strong(expected, kJobRunning, std::memory_order_acq_rel,
                                               std::memory_order_acquire);
            bool ok = false;
            try {
                ok = (*job->fn)(job->level);
            } catch (...) {
                // 动作抛异常 = 动作失败。让它冒出去会 std::terminate 整个进程，
                // 而安全路径上"进程直接死掉"恰恰是最不该发生的一种。
                ok = false;
            }
            job->state.store(ok ? kJobOk : kJobFailed, std::memory_order_release);
            // 收尾记账必须放在最后：此后这条线程不再碰 Action，也不再碰任何被捕获
            // 的对象，所以"completed 里数到它"就等于"它的捕获对象可以安全销毁"。
            FinishAction(tracker);
        }).detach();
    } catch (...) {
        job->state.store(kJobFailed, std::memory_order_release);
        FinishAction(tracker_);
    }
}

inline void Supervisor::PublishFlags(uint64_t now) {
    uint32_t flags = 0;
    if (current_attempt_ != kNoAttempt) {
        flags |= kFlagActionInFlight;
    }
    if (retry_pending_.load(std::memory_order_relaxed)) {
        flags |= kFlagRetryPending;
    }
    const Level current = level_.load(std::memory_order_acquire);
    const bool calm =
        calm_armed_ && now >= calm_since_ns_ && now - calm_since_ns_ >= options_.recovery_hold_ns;
    if (current != Level::kNormal && current_attempt_ == kNoAttempt && calm && !AnyUnhealthy()) {
        if (current >= options_.confirmation_from) {
            flags |= kFlagAwaitingConfirmation;
        } else {
            flags |= kFlagRecoveryReady;
        }
    }
    flags_.store(flags, std::memory_order_release);
}

}  // namespace keel
