// Keel L0 PAL：时钟与时间戳。
//
// 两个独立的时间轴，职责严格分开：
//
//   MonotonicNs()  单调时钟，只用于**测量时长**：超时、延迟、周期、停滞。
//                  不受系统时间调整（NTP/PTP/手动改表）影响。
//   RealtimeNs()   墙钟（UTC，纳秒自 Unix epoch），只用于**绝对时间戳**：
//                  跨机日志对齐、E2E 帧的发送时刻、跨进程单向延迟。
//
// 平台映射（**系统级**时基，不是进程启动时清零的计数器）：
//
//   MonotonicNs : clock_gettime(CLOCK_MONOTONIC)。系统启动起算，全系统共享；
//                 不含系统挂起的时间。
//   RealtimeNs  : clock_gettime(CLOCK_REALTIME)。Unix epoch 起算，会被
//                 NTP/PTP 步进或 slew 调整。
//
// 与 std::chrono 的映射：libstdc++ 的 std::chrono::steady_clock 就是
// CLOCK_MONOTONIC，因此本模块的时间轴与 steady_clock 数值一致（都为纳秒计数），
// 需要混用时可互相换算。这里仍然直接调用平台 API，而不是转调 <chrono>，原因有二：
//   - 让映射关系与分辨率在代码里显式可见：steady_clock 只承诺「单调」，不承诺
//     具体时钟源（其他标准库实现可能换成别的），不能作为测量口径的依据；
//   - MonotonicResolutionNs() 必须能报告**真实**分辨率，这需要 clock_getres。
//
// 跨进程 / 跨机语义：
//   - 同机两个进程各自调用 MonotonicNs()，返回值可以直接相减——CLOCK_MONOTONIC
//     是系统级时基。这一点由 tests/clock_test.cc 的
//     「跨进程可比性」用例实测（要求差值 < 50 ms），也是跨进程单向延迟
//     测量成立的前提。
//   - 跨机单向延迟**不能**只靠本模块：即使两台机器的 RealtimeNs 都对齐 UTC，
//     墙钟仍可能差毫秒级。需要 PTP/Sync 等外部同步，并跟踪同步质量。
//   - MonotonicNs 的起点未定义（开机时刻），**不要**持久化；进程重启后无意义。
//   - RealtimeNs 会被 NTP/PTP 调整；用它做超时会因跳变提前/延后触发。
//     超时逻辑一律用 MonotonicNs。
//   - RealtimeNs 在 1970 之前返回 0，绝不回绕成巨大正数。
//
// ClockMonitor：运行期采样两个时间轴，检测
//   - 墙钟相对单调轴的跳变（NTP 步进、手动改表、虚拟机 resume）；
//   - 单调时钟停滞（时钟源故障、虚拟化环境下单调时钟不前进）。
// 默认阈值分别是 1 ms 与 50 ms；每次采样是一对系统调用，成本约数十纳秒
// （vDSO）。
//
// 本模块不依赖 C++ 标准库的时钟来产生读数。ClockMonitor 的注入式构造使用
// std::function，**仅**用于确定性测试/仿真；生产路径 source 为空，直接调
// 平台函数，没有间接调用。
//
// 线程模型：MonotonicNs / RealtimeNs / MonotonicResolutionNs 任意线程可用；
// ClockMonitor 不是线程安全的，每个采样线程应持有自己的实例（或外部串行化）。

#pragma once

#include <cstdint>
#include <functional>
#include <limits>
#include <utility>

namespace keel {
namespace pal {

/// 单调时钟，返回纳秒（CLOCK_MONOTONIC，走 vDSO）。保证同一进程内不倒退
/// （时钟源故障除外）。起点未定义，不要持久化。
uint64_t MonotonicNs();

/// 单调时钟的分辨率（纳秒），即两个读数之间可分辨的最小间隔。
/// 由 clock_getres 报告（Linux 通常报 1 ns，但单次读取成本约 20~30 ns）。
/// 返回 0 表示当前平台无法取得分辨率，调用方应按 1 ns 处理。
uint64_t MonotonicResolutionNs();

/// 墙钟：纳秒自 Unix epoch（UTC）。适合跨进程/跨机的绝对时间戳。
/// 系统时间在 1970 之前时返回 0，绝不回绕成巨大正数。
uint64_t RealtimeNs();

/// TAI 时钟：纳秒自 TAI epoch。成功返回 true。
/// 失败时不写墙钟、不写单调钟，避免和 TAI 轴混用。
bool TryTaiNs(uint64_t* out_ns);

/// TAI 时钟：纳秒自 TAI epoch。无 CLOCK_TAI 时返回 0，不再回退 RealtimeNs。
/// 不自研 gPTP；外部 linuxptp 负责把 CLOCK_TAI 驯到 PTP。
uint64_t TaiNs();

/// 读第一块可用 PHC（/dev/ptp0 …）。没有设备或读失败返回 false。
bool TryPhcNs(uint64_t* out_ns);
bool PhcAvailable();

/// 时钟健康度监控：检测墙钟跳变与单调时钟停滞。
///
/// 跳变判定用的是**两个轴的增量之差**，而不是墙钟增量本身：
///
///     jump = Δrealtime - Δmonotonic
///
/// 稳定运行时 jump 应接近 0（只剩两个读数的抖动）；|jump| 超过 max_jump_ns
/// 说明墙钟在两次采样之间被拨动过。这样定义使阈值与采样间隔无关，也不会把
/// “采样间隔 10 ms、墙钟正常走了 10 ms”误判成暴进。
///
/// 停滞判定需要另一个时间轴：单调时钟停住时，它自己无法度量“停了多久”，
/// 因此用两次采样之间**墙钟的正增量**累计停滞时长（负增量不累计，它会由
/// 跳变检测单独报告）。累计值超过 stall_threshold_ns 即 stalled；单调时钟
/// 恢复前进后 stalled 立即清除。
///
/// 已知边界：
///   - 系统挂起/恢复后，RealtimeNs 前进了挂起时长而 MonotonicNs 没有，因此会
///     报一次 jumped_forward。这是两个轴的真实分歧，不是误报。
///   - NTP 的缓慢 slew（而非步进）会让 jump 随采样间隔线性累积；只要采样周期
///     足够短，正常 slew（典型 ≤ 500 ppm，即 1 s 内 ≤ 0.5 ms）远低于 1 ms/次。
///   - 单调源倒退违反契约（比墙钟跳变更严重）。此时归入 stalled（“时钟没有
///     正常前进”），且不参与跳变判定，以免误报成墙钟暴进。
///   - 两个轴同时冻结（例如整个虚拟机被暂停且恢复后时基没有前进）时没有可
///     观测的增量，本监控无法发现；这种场景需要外部心跳/看门狗。
///   - 墙钟冻结但采样很密（每次 Δmonotonic 都小于 max_jump_ns）时，单次判定
///     不会触发；last_offset_ns 会持续变大，上层可据此做累计漂移监控。
///   - 两个读数不是原子取得的：线程若恰在 MonotonicNs 与 RealtimeNs 之间被
///     抢占，抢占时长会表现为一次向前跳变。默认 1 ms 阈值远大于实测的亚微秒
///     采样抖动；对抢占极度敏感的场合应提高监控线程优先级或改用双读采样。
///   - 第一次 Sample() 只建立基线，不判定。
class ClockMonitor {
public:
    struct Config {
        uint64_t max_jump_ns = 1000000;          // 单次采样跳变超过它算异常（默认 1 ms）
        uint64_t stall_threshold_ns = 50000000;  // 单调时钟停滞超过它算异常（默认 50 ms）
    };

    /// 一次采样得到的两个时间轴读数，单位纳秒。
    struct Reading {
        uint64_t monotonic_ns = 0;
        uint64_t realtime_ns = 0;
    };

    /// 注入式时间源。为空时走平台函数（生产路径）；非空仅用于测试/仿真。
    using TimeSource = std::function<Reading()>;

    /// 生产构造：每次 Sample() 调用 MonotonicNs() + RealtimeNs()。
    ClockMonitor() : ClockMonitor(Config{}, TimeSource{}) {}
    explicit ClockMonitor(Config cfg) : ClockMonitor(std::move(cfg), TimeSource{}) {}

    /// 注入式构造：source 每次返回一对读数，用于确定性地构造跳变/停滞场景。
    ClockMonitor(Config cfg, TimeSource source)
        : cfg_(std::move(cfg)), source_(std::move(source)) {}

    struct Status {
        bool jumped_backward = false;  // 墙钟倒退
        bool jumped_forward = false;   // 墙钟暴进
        bool stalled = false;          // 单调时钟停滞
        uint64_t max_seen_jump_ns = 0;
        uint64_t samples = 0;
        uint64_t anomalies = 0;
        /// 最近一次采样时“墙钟 - 单调时钟”的偏移，用于诊断漂移
        int64_t last_offset_ns = 0;
    };

    /// 每次采样调用一次。返回本次是否发现**任何**异常（跳变或停滞）。
    /// 出现异常时 status() 的对应标志与 anomalies 已更新；未出现时三个标志清零。
    bool Sample();

    const Status& status() const { return status_; }

    /// 清空统计与基线（下一次 Sample() 重新建立基线）。
    void Reset();

private:
    /// now - prev 的有符号纳秒差，溢出时饱和到 int64 边界。
    static int64_t DeltaNs(uint64_t now, uint64_t prev);
    /// a - b，溢出时饱和。
    static int64_t SaturatingSub(int64_t a, int64_t b);
    /// |v|，正确处理 INT64_MIN。
    static uint64_t Magnitude(int64_t v);
    /// a + b，溢出时饱和到 UINT64_MAX。
    static uint64_t SaturatingAdd(uint64_t a, uint64_t b);

    Config cfg_;
    TimeSource source_;
    Status status_;
    Reading last_{};
    bool primed_ = false;
    /// 单调时钟停滞期间，用墙钟正增量累计的时长。
    uint64_t stall_elapsed_ns_ = 0;
};

inline bool ClockMonitor::Sample() {
    const Reading now = source_ ? source_() : Reading{MonotonicNs(), RealtimeNs()};

    ++status_.samples;
    status_.last_offset_ns = DeltaNs(now.realtime_ns, now.monotonic_ns);

    if (!primed_) {
        // 第一次采样只建立基线：没有“上一次”就无从判断增量。
        primed_ = true;
        last_ = now;
        stall_elapsed_ns_ = 0;
        return false;
    }

    const int64_t mono_delta = DeltaNs(now.monotonic_ns, last_.monotonic_ns);
    const int64_t wall_delta = DeltaNs(now.realtime_ns, last_.realtime_ns);

    bool jumped_backward = false;
    bool jumped_forward = false;
    bool stalled = false;

    if (mono_delta < 0) {
        // 单调源倒退违反契约，时长测量已经失效；归入 stalled 并跳过跳变判定。
        stalled = true;
        stall_elapsed_ns_ = 0;
    } else {
        const int64_t jump = SaturatingSub(wall_delta, mono_delta);
        const uint64_t jump_magnitude = Magnitude(jump);
        if (jump_magnitude > status_.max_seen_jump_ns) {
            status_.max_seen_jump_ns = jump_magnitude;
        }
        // 严格大于阈值才算“超过”；恰好等于阈值视为可接受。
        if (jump < 0 && jump_magnitude > cfg_.max_jump_ns) {
            jumped_backward = true;
        } else if (jump > 0 && jump_magnitude > cfg_.max_jump_ns) {
            jumped_forward = true;
        }

        if (now.monotonic_ns == last_.monotonic_ns) {
            // 单调轴原地不动：它无法度量自己停了多久，只能用墙钟正增量累计。
            if (wall_delta > 0) {
                stall_elapsed_ns_ =
                    SaturatingAdd(stall_elapsed_ns_, static_cast<uint64_t>(wall_delta));
            }
            if (stall_elapsed_ns_ > cfg_.stall_threshold_ns) {
                stalled = true;
            }
        } else {
            stall_elapsed_ns_ = 0;
        }
    }

    status_.jumped_backward = jumped_backward;
    status_.jumped_forward = jumped_forward;
    status_.stalled = stalled;

    const bool anomaly = jumped_backward || jumped_forward || stalled;
    if (anomaly) {
        ++status_.anomalies;
    }

    last_ = now;
    return anomaly;
}

inline void ClockMonitor::Reset() {
    status_ = Status{};
    last_ = Reading{};
    primed_ = false;
    stall_elapsed_ns_ = 0;
}

inline int64_t ClockMonitor::DeltaNs(uint64_t now, uint64_t prev) {
    constexpr uint64_t kMax = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if (now >= prev) {
        const uint64_t delta = now - prev;
        return delta > kMax ? std::numeric_limits<int64_t>::max() : static_cast<int64_t>(delta);
    }
    const uint64_t delta = prev - now;
    // delta 可能恰好是 2^63，此时 -delta 溢出，先饱和。
    return delta > kMax ? std::numeric_limits<int64_t>::min() : -static_cast<int64_t>(delta);
}

inline int64_t ClockMonitor::SaturatingSub(int64_t a, int64_t b) {
    constexpr int64_t kMin = std::numeric_limits<int64_t>::min();
    constexpr int64_t kMax = std::numeric_limits<int64_t>::max();
    if (b > 0 && a < kMin + b) {
        return kMin;
    }
    if (b < 0 && a > kMax + b) {
        return kMax;
    }
    return a - b;
}

inline uint64_t ClockMonitor::Magnitude(int64_t v) {
    if (v >= 0) {
        return static_cast<uint64_t>(v);
    }
    // 先加 1 再取负，避免 -INT64_MIN 溢出。
    return static_cast<uint64_t>(-(v + 1)) + 1u;
}

inline uint64_t ClockMonitor::SaturatingAdd(uint64_t a, uint64_t b) {
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    return a > kMax - b ? kMax : a + b;
}

}  // namespace pal
}  // namespace keel
