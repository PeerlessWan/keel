// Keel 故障注入框架（header-only）。
//
// 目标：把"故障场景"变成可重复、可配置、可度量的实验，而不是靠手改代码。
// 故障模型与验收矩阵见 docs/10-verification.md §3 与 docs/19-test-matrix.md §4。
//
// 三条硬要求在这里的落地方式：
//
//   1. 可复现：每帧按 specs 顺序逐个判定，命中即停；随机源是 xorshift64*，
//      同 seed 同序列。判定只依赖 seed、specs、调用序列和当次 *len —— 不依赖
//      时钟、地址、线程调度。同 seed 跑两遍，Stats 与每帧的输出字节都一致。
//   2. 可组合：specs 是列表，多种故障可以同时挂；但**同一帧只记一个结局**——
//      列表里第一个命中的 spec 决定本帧命运，后续 spec 不再判定。于是
//          total == dropped + duplicated + reordered + corrupted + failed + delayed + passed
//      恒成立，统计可加、可对账。需要"同帧叠加"（比如先延迟再丢）时，把两个
//      Injector 串起来用即可——这比在单帧钩子里定义一套叠加语义更可验证。
//   3. 可追溯：Stats 逐类计数；last_outcome() 给出本帧结局，写 trace 或断言
//      "注入真的发生了"时用它，而不是靠猜计数。
//
// 用法：
//
//   keel::fault::Injector inj(keel::fault::Preset("drop10"), /*seed=*/42);
//   for (...) {
//       std::size_t len = frame.size();
//       if (inj.BeforePublish(frame.data(), &len)) {
//           publisher.Publish(frame.data(), len);
//       }
//   }
//
// 边界（本框架**不**做的事，写清楚以免被当成万能的）：
//
//   - 不发布、不重发：钩子只能放行 / 拦下 / 改写缓冲区。kDuplicateFrame 只做
//     标记（duplicated 计数），真正发两次要调用方按这个标记再 Publish 一次。
//   - kReorder 做不到"交换相邻两帧"：单帧钩子上没有下一帧可换。这里把"延迟
//     一帧"实现为扣留 param 纳秒（param 取一个帧周期即等价于迟到一帧），对该
//     帧而言相对其他流的到达顺序因此改变；param=0 时退化为纯标记。严格的帧序
//     对调必须由调用方同时持有两帧（或放在网关层做），本钩子无能为力。
//   - 不模拟内存分配失败、线程卡死、进程崩溃：那些要挂在池 / 线程 / 进程上，
//     不是发布路径上的字节变换（对应 docs/10-verification.md §2.1 的组件类、
//     进程类故障）。
//
// 线程模型：Injector 非线程安全，挂在单写者发布路径上（与 Publisher 一致）。
// 依赖：只用标准库，不依赖 PAL。生产构建不包含本头文件即可（编译期移除），
// 避免注入能力成为攻击面（docs/10-verification.md §3）。

#pragma once

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace keel {
namespace fault {

/// 故障类型。每一类都对应 docs/19-test-matrix.md §4 的注入项。
enum class FaultKind {
    kDropFrame,       // 丢弃：命中则 BeforePublish 返回 false，本帧不发布
    kDuplicateFrame,  // 重复：命中则标记，调用方应按 duplicated 计数再发一次
    kReorder,         // 乱序：命中则扣留 param 纳秒（"延迟一帧"）后放行
    kCorruptPayload,  // 位翻转：命中则翻转载荷第 param 位（0 基），不改 len
    kDelayNs,         // 固定延迟：命中则等到 param 纳秒后再放行
    kPublishFail,     // 发布失败：命中则 BeforePublish 返回 false，模拟发布端错误
};

struct FaultSpec {
    FaultKind kind;
    /// 每帧命中概率，0..1。0 与 1 是确定边界，不消耗随机数。
    double probability = 1.0;
    /// kCorruptPayload：bit 位置（0 基，bit 0 = 首字节最低位）；
    /// kDelayNs / kReorder：纳秒。
    uint64_t param = 0;
};

/// 确定性伪随机源：xorshift64*。
///
/// 选它的理由不是"随机性有多好"，而是**可复现且状态只有一个 64 位字**：
/// 同 seed 同序列，跨平台逐位一致（没有浮点运算，没有实现定义的取模）。
/// 概率注入用不到密码学强度，需要的是"同一个种子能重放同一条故障序列"。
class Rng {
public:
    /// seed 为 0 时不原样使用：全零是 xorshift 的不动点（序列恒为 0），
    /// 替换成黄金比例常量，让 seed=0 也能得到正常序列。
    explicit Rng(uint64_t seed) : state_(seed != 0 ? seed : 0x9E3779B97F4A7C15ull) {}

    uint64_t Next() {
        uint64_t x = state_;
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
        state_ = x;
        return x * 0x2545F4914F6CDD1Dull;
    }

    /// [0, 1)：取高 53 位（double 尾数位宽），每个可取值等概率。
    double NextDouble() { return static_cast<double>(Next() >> 11) * (1.0 / 9007199254740992.0); }

private:
    uint64_t state_;
};

/// 单帧结局。BeforePublish 每调用一次恰好产生一个结局，与 Stats 的分类一一对应。
enum class Outcome {
    kPassed,      // 未命中任何故障
    kDropped,     // kDropFrame 命中
    kDuplicated,  // kDuplicateFrame 命中（本帧已放行，调用方负责重发）
    kReordered,   // kReorder 命中（已扣留 param 纳秒）
    kCorrupted,   // kCorruptPayload 命中且确实翻了一位
    kFailed,      // kPublishFail 命中，或调用方违约（len == nullptr）
    kDelayed,     // kDelayNs 命中
};

/// 故障注入器：包在发布路径上。
///
/// 生命周期内保持一个 Rng 与一份 Stats；构造后 specs 不可变（避免运行期改配置
/// 破坏"同 seed 同序列"）。复制一个 Injector 会连随机状态一起复制，两条副本
/// 之后会走出**完全相同**的故障序列——这正是确定性测试需要的性质。
class Injector {
public:
    /// specs 顺序即优先级（第一个命中者决定结局）。probability 不在 [0,1]
    /// 或为 NaN 时抛 std::invalid_argument：配置错误应在加载期炸掉，而不是
    /// 悄悄变成"某类故障永不触发"。
    Injector(std::vector<FaultSpec> specs, uint64_t seed);

    /// 判定本帧命运，并按需改写缓冲区。
    ///
    /// 返回 true  = 允许发布。
    /// 返回 false = 本帧被丢弃（kDropFrame）或发布应失败（kPublishFail）；
    ///              用 last_outcome() 区分这两种情况。
    ///
    /// 副作用：
    ///   - 命中 kCorruptPayload 时翻转 buf 里的一个 bit（长度不变）；
    ///   - 命中 kDelayNs / kReorder 时真的等待（≥ param 纳秒）；
    ///   - 未命中的帧一个字节都不改，*len 也不变（参数保留 len 指针是为了
    ///     将来加截断/填充类故障时接口不动）。
    ///
    /// 前置条件：*len 是 buf 可写字节数。len == nullptr 属于调用方违约，按
    /// failed 计并返回 false（不解引用空指针，也不假装成功）。
    bool BeforePublish(void* buf, size_t* len);

    /// 逐类计数。**每帧恰好落在其中一个分类里**，因此
    ///     total == dropped + duplicated + reordered + corrupted + failed + delayed + passed
    /// 恒成立（右边就是 Accounted()）。
    ///
    /// delayed / passed 是在给定骨架之外补的两项：没有它们，干净帧既不在
    /// dropped 也不在 failed，total 永远对不上分类之和，统计就没法当门禁用。
    /// delayed_ns 是**请求的**延迟总时长，不是帧数，不参与上面的求和。
    struct Stats {
        uint64_t total = 0;       // BeforePublish 调用次数
        uint64_t dropped = 0;     // kDropFrame 命中
        uint64_t duplicated = 0;  // kDuplicateFrame 命中（尚需调用方重发）
        uint64_t reordered = 0;   // kReorder 命中（已扣留 param 纳秒）
        uint64_t corrupted = 0;   // kCorruptPayload 命中且确实翻了一位
        uint64_t failed = 0;      // kPublishFail 命中（或 len 违约）
        uint64_t delayed = 0;     // kDelayNs 命中
        uint64_t passed = 0;      // 未命中任何故障
        uint64_t delayed_ns = 0;  // kDelayNs / kReorder 累计注入的纳秒数

        uint64_t Accounted() const {
            return dropped + duplicated + reordered + corrupted + failed + delayed + passed;
        }
    };

    const Stats& stats() const { return stats_; }

    /// 最近一次 BeforePublish 的结局（未调用过时为 kPassed）。
    Outcome last_outcome() const { return last_; }

    /// 构造时传入的故障列表（顺序即优先级）。
    const std::vector<FaultSpec>& specs() const { return specs_; }

private:
    /// 按 probability 判定命中。0 与 1 是确定边界且不消耗随机数：这样往列表
    /// 末尾加一条 p=1 的 spec 不会改变其他 spec 的判定序列，测试好写好读。
    bool Hit(const FaultSpec& spec);

    /// 翻转第 bit 位（0 基）。bit 超出载荷、buf 为空或 len 为 0 时返回 false，
    /// 不修改任何字节、也不计数。
    static bool FlipBit(void* buf, size_t len, uint64_t bit);

    /// 等到至少 now + ns。1 ms 以内纯自旋（让出 CPU 会让实际时长被调度粒度放大，
    /// 测出来的就不是注入的延迟）；
    /// 更长延迟先睡掉大头，最后 50 µs 自旋对齐，只保证下界、不保证上界。
    static void SleepNs(uint64_t ns);

    std::vector<FaultSpec> specs_;
    Rng rng_;
    Stats stats_;
    Outcome last_ = Outcome::kPassed;
};

namespace detail {

inline bool StartsWith(const std::string& text, const char* prefix) {
    const size_t len = std::strlen(prefix);
    return text.size() >= len && text.compare(0, len, prefix) == 0;
}

/// 构造一个带上下文的 invalid_argument（不直接 throw，方便调用点保持一行）。
inline std::invalid_argument BadPreset(const std::string& name, const char* why) {
    return std::invalid_argument(std::string("keel::fault::Preset: ") + why + " in '" + name + "'");
}

/// 解析非负十进制数；必须整串都是数字，不接受 "10abc"。
inline double ParseNumber(const std::string& text, const std::string& name) {
    if (text.empty()) {
        throw BadPreset(name, "missing number");
    }
    size_t pos = 0;
    double value = 0.0;
    try {
        value = std::stod(text, &pos);
    } catch (const std::exception&) {
        throw BadPreset(name, "bad number");
    }
    // value >= 0.0 同时挡掉 NaN（NaN 的所有比较都是 false）。
    if (pos != text.size() || !(value >= 0.0)) {
        throw BadPreset(name, "bad number");
    }
    return value;
}

/// 百分比 → 概率。例如 "10" → 0.10。
inline std::vector<FaultSpec> PercentSpec(FaultKind kind, const std::string& number,
                                          const std::string& name) {
    const double percent = ParseNumber(number, name);
    if (percent > 100.0) {
        throw BadPreset(name, "percentage above 100");
    }
    return {FaultSpec{kind, percent / 100.0, 0}};
}

/// bit 位置：纯十进制非负整数，允许大于 63（载荷可以是几百字节）。
inline uint64_t ParseBit(const std::string& text, const std::string& name) {
    if (text.empty()) {
        throw BadPreset(name, "missing bit index");
    }
    for (const char ch : text) {
        if (std::isdigit(static_cast<unsigned char>(ch)) == 0) {
            throw BadPreset(name, "bit index must be an unsigned integer");
        }
    }
    try {
        return std::stoull(text);
    } catch (const std::exception&) {
        throw BadPreset(name, "bit index out of range");
    }
}

/// 时长：<数字><单位>，单位 ns/us/ms/s，省略单位按 ns。
inline uint64_t ParseDuration(const std::string& text, const std::string& name) {
    size_t digits = 0;
    while (digits < text.size() &&
           (std::isdigit(static_cast<unsigned char>(text[digits])) != 0 || text[digits] == '.')) {
        ++digits;
    }
    const std::string number = text.substr(0, digits);
    const std::string unit = text.substr(digits);
    const double value = ParseNumber(number, name);

    double scale = 1.0;
    if (unit.empty() || unit == "ns") {
        scale = 1.0;
    } else if (unit == "us") {
        scale = 1000.0;
    } else if (unit == "ms") {
        scale = 1e6;
    } else if (unit == "s") {
        scale = 1e9;
    } else {
        throw BadPreset(name, "unknown delay unit (use ns/us/ms/s)");
    }

    const double ns = value * scale;
    // 上界取 1.8e19（< 2^64），再大就不是"延迟"而是时钟溢出了。
    if (!(ns >= 0.0) || ns >= 1.8e19) {
        throw BadPreset(name, "delay out of range");
    }
    return static_cast<uint64_t>(ns);
}

}  // namespace detail

/// 从场景名构造一组故障，便于测试参数化。命名约定（大小写敏感）：
///
///   none / ""               → 空列表，等价于"不注入"
///   drop<P>                 → 丢失 P%（可带小数：drop0.5 = 0.5%）
///   duplicate<P>            → 重复 P%
///   reorder<P>              → 扣留 P% 的帧，param=0（纯标记，见文件头的边界说明）
///   corrupt<P>              → 翻转 P% 的帧的第 0 位
///   corrupt@<bit>           → 100% 翻转第 bit 位，对应 F02 的 bitflip --bit 17
///   fail<P>                 → 发布失败 P%
///   delay<D><unit>          → 固定延迟 D，单位 ns/us/ms/s，例如 delay50us
///
/// 未知名字抛 std::invalid_argument，**不返回空表**：拼错的 preset 若静默变成
/// "不注入"，整组故障测试会假绿。概率超过 100% 同样抛。
inline std::vector<FaultSpec> Preset(const std::string& name) {
    if (name.empty() || name == "none") {
        return {};
    }
    // "corrupt@<bit>" 必须排在 "corrupt<P>" 前面，否则 '@' 会被当成百分比的尾巴。
    if (detail::StartsWith(name, "corrupt@")) {
        const uint64_t bit = detail::ParseBit(name.substr(8), name);
        return {FaultSpec{FaultKind::kCorruptPayload, 1.0, bit}};
    }
    if (detail::StartsWith(name, "duplicate")) {
        return detail::PercentSpec(FaultKind::kDuplicateFrame, name.substr(9), name);
    }
    if (detail::StartsWith(name, "drop")) {
        return detail::PercentSpec(FaultKind::kDropFrame, name.substr(4), name);
    }
    if (detail::StartsWith(name, "reorder")) {
        return detail::PercentSpec(FaultKind::kReorder, name.substr(7), name);
    }
    if (detail::StartsWith(name, "corrupt")) {
        return detail::PercentSpec(FaultKind::kCorruptPayload, name.substr(7), name);
    }
    if (detail::StartsWith(name, "delay")) {
        const uint64_t ns = detail::ParseDuration(name.substr(5), name);
        return {FaultSpec{FaultKind::kDelayNs, 1.0, ns}};
    }
    if (detail::StartsWith(name, "fail")) {
        return detail::PercentSpec(FaultKind::kPublishFail, name.substr(4), name);
    }
    throw detail::BadPreset(name, "unknown preset");
}

inline Injector::Injector(std::vector<FaultSpec> specs, uint64_t seed)
    : specs_(std::move(specs)), rng_(seed) {
    for (const FaultSpec& spec : specs_) {
        // NaN 也在这里被拦下：它既不 >= 0 也不 <= 1。
        if (!(spec.probability >= 0.0 && spec.probability <= 1.0)) {
            throw std::invalid_argument("keel::fault::Injector: probability must be within [0, 1]");
        }
    }
}

inline bool Injector::BeforePublish(void* buf, size_t* len) {
    ++stats_.total;
    if (len == nullptr) {
        ++stats_.failed;
        last_ = Outcome::kFailed;
        return false;
    }

    for (const FaultSpec& spec : specs_) {
        if (!Hit(spec)) {
            continue;
        }
        switch (spec.kind) {
            case FaultKind::kDropFrame:
                ++stats_.dropped;
                last_ = Outcome::kDropped;
                return false;
            case FaultKind::kPublishFail:
                ++stats_.failed;
                last_ = Outcome::kFailed;
                return false;
            case FaultKind::kDuplicateFrame:
                ++stats_.duplicated;
                last_ = Outcome::kDuplicated;
                return true;
            case FaultKind::kReorder:
                ++stats_.reordered;
                stats_.delayed_ns += spec.param;
                SleepNs(spec.param);
                last_ = Outcome::kReordered;
                return true;
            case FaultKind::kDelayNs:
                ++stats_.delayed;
                stats_.delayed_ns += spec.param;
                SleepNs(spec.param);
                last_ = Outcome::kDelayed;
                return true;
            case FaultKind::kCorruptPayload:
                if (FlipBit(buf, *len, spec.param)) {
                    ++stats_.corrupted;
                    last_ = Outcome::kCorrupted;
                    return true;
                }
                // param 指向载荷之外（例如 64 B 载荷配 bit=600）：这个 bit 不存在，
                // 本 spec 视为未命中，继续看后面的 spec。
                continue;
        }
    }

    ++stats_.passed;
    last_ = Outcome::kPassed;
    return true;
}

inline bool Injector::Hit(const FaultSpec& spec) {
    if (!(spec.probability > 0.0)) {
        return false;
    }
    if (spec.probability >= 1.0) {
        return true;
    }
    return rng_.NextDouble() < spec.probability;
}

inline bool Injector::FlipBit(void* buf, size_t len, uint64_t bit) {
    if (buf == nullptr || len == 0) {
        return false;
    }
    const uint64_t byte_index = bit / 8;
    if (byte_index >= static_cast<uint64_t>(len)) {
        return false;
    }
    const unsigned offset = static_cast<unsigned>(bit % 8);
    auto* bytes = static_cast<unsigned char*>(buf);
    bytes[static_cast<size_t>(byte_index)] ^= static_cast<unsigned char>(1u << offset);
    return true;
}

inline void Injector::SleepNs(uint64_t ns) {
    if (ns == 0) {
        return;
    }
    // chrono 的纳秒计数是 int64；把"几百年"这种荒谬值夹住，避免溢出成负数。
    constexpr uint64_t kMaxNs = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    const uint64_t clamped = std::min(ns, kMaxNs);

    // 1 ms 以内纯自旋：定时器粒度会把 100 µs 放大成 1~15.6 ms，注入的延迟
    // 就不可度量了。自旋只保证下界（测量延迟时下界才是硬约束）。
    constexpr uint64_t kSpinOnlyNs = 1000 * 1000;
    // 更长延迟先睡掉大头，最后 50 µs 自旋对齐，既不烧 CPU 也不丢精度。
    constexpr uint64_t kSpinTailNs = 50 * 1000;

    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::nanoseconds(static_cast<int64_t>(clamped));
    if (clamped > kSpinOnlyNs) {
        const uint64_t sleep_ns = clamped - kSpinTailNs;
        std::this_thread::sleep_for(std::chrono::nanoseconds(static_cast<int64_t>(sleep_ns)));
    }
    while (std::chrono::steady_clock::now() < deadline) {
        // 自旋到点：steady_clock 在各平台都映射到单调时基，且不引入 PAL 依赖。
    }
}

}  // namespace fault
}  // namespace keel
