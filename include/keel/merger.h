// Keel 组件层：多写者汇聚（Merger），header-only。
//
// 数据面（include/keel/channel.h）只支持**每通道单写者**：这是零 RMW、读者集合
// 可枚举、到达顺序确定的前提（docs/14-rebuild-from-scratch.md §4.1）。多路传感器
// 要合成一路，必须在组件层显式汇聚（同文件 §4.6）：
//
//     lidar  ─┐
//     camera ─┼─► Merger ──► 单一输出通道 ──► 下游
//     radar  ─┘
//
// 本文件只做"按时间戳对齐 + 拼接 + 计数"，复用 channel.h，不自己碰共享内存。
// 合并策略因此是**可测、可观测的组件行为**，而不是库内部的隐式语义。
//
// ---------------------------------------------------------------------------
// 输入约定
// ---------------------------------------------------------------------------
//   - 每一路输入帧的前 8 字节是 uint64_t ts_ns（**小端**，单位纳秒）：
//         偏移 0 .. 7   ts_ns
//         偏移 8 ..     该路自己的数据（Merger 不解释，原样搬运）
//     时间戳允许来自传感器自己的时钟域（不要求与本进程 steady_clock 同源）。
//     **本组件不要求同一路的时间戳单调**：倒退的帧照常参与对齐，否则时钟回拨后
//     永远恢复不了；代价是 merged_ts 也可能倒退，下游**不得**假设输出时间戳单调
//     （见下面"时间戳倒退"与 Stats::regressed）。
//   - 每路输入都是普通通道：生产方先 Publisher::Create，再调用 AddInput。
//   - 输入帧必须**写满** payload_bytes。定长 none 通道拒绝短写；Merger 按整槽
//     搬运、不猜实际长度（ReadLatest 也不回报长度）。
//   - 每路只缓存**一帧**（该路最新读到的帧）。不缓冲历史、不重放：汇聚要的是
//     "同一时刻的几路样本"，不是补齐过去。
//
// ---------------------------------------------------------------------------
// 对齐算法（每轮 Poll）
// ---------------------------------------------------------------------------
// 记第 i 路的待合并帧为 p_i、时间戳为 t_i：
//   1. 每路 ReadLatest 一次（非阻塞），把"最新一帧"读进该路在输出缓冲里的槽位；
//   2. 超期清理：上一轮遗留、且在本进程 steady_clock 上等待已超过
//      sync_window_ns 的待合并帧，丢弃并计 unpaired（窗口同时是**等待预算**）；
//   3. 不是**所有**路都有待合并帧 -> 本轮不产出。缺路期间其它路的数据不会
//      堆积：每路只占一帧，会被 2/5 与"新帧顶旧帧"不断清掉；
//   4. 全部到齐且 max(t_i) - min(t_i) <= sync_window_ns -> 拼成一帧发布。
//      参考窗口取 [min(t_i), min(t_i) + sync_window_ns]；
//   5. 全部到齐但时间差超窗 -> 丢掉**最旧**那一帧（计 unpaired）后本轮结束。
//      最旧的帧不可能再等到同窗口的搭档（同一路后续帧只会更晚，其它路的新帧
//      也只会更晚），该路从下一帧重新开始；其余帧留着等它补齐，或自己超期。
//   6. 某一路读成 kTorn（拷贝期间被写者覆盖）-> 本轮该路没有可用的新帧，并且
//      槽位里可能已经是新旧混合，因此连它的待合并帧一起丢掉（计 skipped）。
//      环形缓冲只保证"标记变了"，不保证"拷贝没落进缓冲区"，半帧绝不能发布。
//
// 输出永远是"齐"的：绝不为了凑一帧而漏掉某一路。缺一路就是缺一路——上游没
// 数据时下游宁可看到"没有新帧"，也不该看到某一槽里塞着上一轮的旧样本。
//
// 所以 sync_window_ns 同时是两件事：时间戳容差（决定**语义**上能否合并）与
// 墙钟等待预算（决定缺路时**什么时候放弃**）。一个组件只有一个可调参数，
// 汇聚引入的额外延迟因此可以直接写成 "<= sync_window_ns" 来预算。
//
// 每轮 Poll 最多产出一帧（每路最多一帧可对齐）。需要更高吞吐就多调 Poll：
// 汇聚不是重放器，读侧跳过的中间帧按 skipped 计数后丢弃。
//
// ---------------------------------------------------------------------------
// 时间戳倒退（本组件不拒绝，但要能看见）
// ---------------------------------------------------------------------------
// 每一路记住"上一次成功读到的 ts"，新帧更小就累加 Stats::regressed，然后**照常**
// 把它当作该路的待合并帧。两种后果都由窗口决定：
//   - 与其它路的时间差 <= window：正常合并，merged_ts 比上一帧小；
//   - 时间差 > window：它是最旧的，被 DropOldest 丢掉（计 unpaired），其余路等它
//     追上来。永久错位就是永久不合并（每轮丢一帧）。
// 不在这里"纠正"倒退的帧（比如丢弃或夹到上一帧）：上游时钟回拨是**事实**，
// 替它编一个时间戳会让下游把错误的时刻当成真的。能做的只有计数 + 让 merged_ts
// 如实反映这批数据的最大采样时刻。
//
// ---------------------------------------------------------------------------
// 输出格式（小端，固定 16 字节头 + 定长体）
// ---------------------------------------------------------------------------
//   偏移  0 ..  7   merged_ts_ns  uint64  合并时刻 = 各输入时间戳的**最大值**
//                                          （这批数据里最晚的采样时刻；窗口内
//                                          差值 <= sync_window_ns。它**不是**本机
//                                          墙钟时间，下游可直接与输入时间戳比较）
//   偏移  8 .. 11   stride_bytes  uint32  每路在体中占用的字节数
//                                          （= MergerOptions::payload_bytes）
//   偏移 12 .. 15   input_count   uint32  参与合并的路数（按 AddInput 顺序）
//   偏移 16 ..      body：input_count × stride_bytes，按 AddInput 顺序依次拼接，
//                   每条就是该路**完整的输入帧**（含它自己的前 8 字节时间戳）。
//
//   载荷总长 = 16 + input_count × stride_bytes。定长、无变长字段：下游不必先
//   解得长度才能切片；每路时间戳仍在自己的槽里，"最旧 / 最新"能从输出本身还原。
//   哪一路占第几个槽由**装配期**的 AddInput 顺序决定（与通道布局一样是部署契约）。
//
// 输出通道：
//   - delivery = kLatest：汇聚组件不因下游慢而阻塞（慢读者按 kLatest 跳帧）；
//   - depth 取 MergerOptions::depth（必须是 2 的幂）；
//   - 读者槽位固定 kOutputMaxSubscribers 个（见下面 Merger 的常量）；
//   - **在第一次 Poll 时才建立**：输出槽宽依赖输入路数，而输入集合在第一次 Poll
//     才冻结，Create 时算不出来。因此 Start 之前 Subscriber::Open 必然失败。
//
// ---------------------------------------------------------------------------
// 计数语义（Stats）
// ---------------------------------------------------------------------------
//   merged   ：成功发布的合并帧数。
//   unpaired ：**帧**数——有数据但没能进入任何合并帧的输入帧：
//                (a) 时间差超窗被丢掉的最旧帧；(b) 等待超预算被丢掉的帧
//                （缺路时可能是多路同时超期）。
//   skipped  ：被新帧顶掉的旧帧数：同路缓存被下一帧顶替，加上读侧按"最新帧"
//              跳过的中间帧（用环形缓冲序号差统计），加上撕裂读（kTorn）作废的
//              待合并帧。
//   regressed：该路时间戳比上一帧小的**帧**数。与上面三个计数器**正交**：一帧
//              可能既记 regressed，又被合并/超期/顶掉。它是"上游时钟回拨或乱序"
//              的唯一信号——只看 unpaired 分不清"传感器掉线"和"时钟被拨回去"。
//   merged / unpaired / skipped 三者互斥：一帧最多记一次。首次读取只建立序号
//   基线，不回溯统计 Merger 挂上之前的帧——那些帧的归属不归本组件。
//
// ---------------------------------------------------------------------------
// 代价（相对"数据面原生多写者"，另见 docs/17-selfbuild-analysis.md §8.4）
// ---------------------------------------------------------------------------
//   1. 多一次对齐等待：输出最多晚 sync_window_ns（原生多写者没有对齐概念）；
//   2. 多 N 次共享内存读 + N 个读者槽位（原生多写者是一次写）；
//   3. 多一次逐路拷贝：每路帧从输入段读进输出缓冲（原生多写者是就地写自己那格，
//      零拷贝）；本实现刻意直接读进输出槽位，把拷贝次数压到"读一次 + 发布一次"；
//   4. 顺序语义搬到了组件层：窗口 / 丢弃策略要自己写测试、自己预算延迟。
//      换回来的是策略显式可观测，而不是藏在"谁先到"的竞争里。
//
// 明确未做（不假装有）：
//   - 不做插值 / 重采样 / 取最近邻：只拼同一窗口里**已经存在**的帧。
//   - 不做历史缓冲（每路 1 帧）：Poll 太慢时中间样本不会补发。
//   - 不做多线程：与 dp::Ring 一样是单线程组件，放进一个 executor 的 Step()。
//   - 不做时钟同步 / 漂移补偿：时间戳的**含义**由上游负责，不在本文件范围内。
//   - 不强制时间戳单调：只计 regressed（见上面"时间戳倒退"）。

#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "keel/channel.h"

namespace keel {

/// 汇聚配置。
struct MergerOptions {
    std::string output_channel;  // 合成后的输出通道名（Merger 是创建者）
    size_t payload_bytes = 64;   // 单路输入帧的定长字节数（>= 8：前 8 B 是 ts_ns）
    size_t depth = 16;           // 输出通道槽位数（必须是 2 的幂）
    /// 各路的时间对齐窗口：只有时间戳落在同一窗口内的输入才会被合并。
    uint64_t sync_window_ns = 50ull * 1000 * 1000;  // 50 ms
    size_t max_subscribers = 8;  // 输出通道读者槽；部署装配时跟 ChannelSpec 对齐
    Delivery delivery = Delivery::kLatest;
    /// 输出通道的其余布局（header/notify/encrypt 等）。name 为空时只用上面的字段。
    ChannelOptions output_layout;
};

namespace merger_detail {

/// 输出载荷的固定头长（见文件头"输出格式"）。
constexpr size_t kHeaderBytes = 16;
/// 输入帧至少要能装下一个时间戳。
constexpr size_t kTimestampBytes = 8;
/// 输入路数上限：输出槽宽 = 16 + 路数 × 帧宽，且整个输出帧要装进一个
/// dp::Ring 槽位（slot_size 是 32 位）。路数再多属于装配期错误，早拒绝。
constexpr size_t kMaxInputs = 64;
/// 输出通道的读者槽位：汇聚后的数据通常有多个下游消费者。
constexpr size_t kOutputMaxSubscribers = 8;

inline bool IsPowerOfTwo(size_t v) {
    return v != 0 && (v & (v - 1)) == 0;
}

/// 本进程单调时钟（纳秒）。只用于**等待预算**，绝不与帧内时间戳比较
/// （帧时间戳可能来自传感器时钟域，两个域不可比）。
inline uint64_t SteadyNowNs() {
    using namespace std::chrono;
    return static_cast<uint64_t>(
        duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count());
}

// 输入/输出都是字节流：显式小端，逐字节读写，无对齐假设、无严格别名问题
// （与 e2e.h 的处理方式一致）。
inline uint32_t LoadLe32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline uint64_t LoadLe64(const uint8_t* p) {
    return static_cast<uint64_t>(p[0]) | (static_cast<uint64_t>(p[1]) << 8) |
           (static_cast<uint64_t>(p[2]) << 16) | (static_cast<uint64_t>(p[3]) << 24) |
           (static_cast<uint64_t>(p[4]) << 32) | (static_cast<uint64_t>(p[5]) << 40) |
           (static_cast<uint64_t>(p[6]) << 48) | (static_cast<uint64_t>(p[7]) << 56);
}

inline void StoreLe32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

inline void StoreLe64(uint8_t* p, uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        p[i] = static_cast<uint8_t>((v >> (8 * i)) & 0xFFu);
    }
}

}  // namespace merger_detail

/// 多输入汇聚组件：把若干单写者通道按时间戳对齐，拼成一条输出通道。
///
/// 线程模型：与 dp::Ring 一样是单线程组件——AddInput / Poll / 析构都只能由
/// 同一个线程调用。典型用法是放进一个 executor 的 Step() 里。
///
/// 生命周期：
///   Create -> AddInput × N -> Poll（隐式 Start：冻结输入集合、建立输出通道）
///   -> 反复 Poll。
/// AddInput 在第一次 Poll 之后一律返回 false：输入集合是输出布局的一部分。
class Merger {
public:
    /// 输出载荷的固定头长（16 B），见文件头"输出格式"。
    static constexpr size_t kHeaderBytes = merger_detail::kHeaderBytes;
    /// 输入路数上限（装配期约束，超出即 AddInput 失败）。
    static constexpr size_t kMaxInputs = merger_detail::kMaxInputs;
    /// 输出通道的读者槽位数。
    static constexpr size_t kOutputMaxSubscribers = merger_detail::kOutputMaxSubscribers;

    /// 统计。merged / unpaired / skipped 三者互斥（一帧只记一次）；
    /// regressed 与它们正交（同一帧可以既倒退又被合并/丢弃）。
    struct Stats {
        uint64_t merged = 0;
        uint64_t unpaired = 0;  // 某一路有数据但凑不齐窗口内其它路
        uint64_t skipped = 0;   // 被新帧挤掉的旧帧
        uint64_t regressed = 0; // 该路时间戳比上一帧小的帧（时钟回拨/乱序）
        uint64_t corrupt = 0;   // 完整性校验失败：坏帧不得当成 kEmpty 吞掉
    };

    Merger() = default;
    // 输出 Publisher 与输入 Subscriber 都是 move-only。显式声明移动以支持
    // std::optional<Merger> 返回值；不要显式 delete 拷贝构造——那会连带抑制
    // 隐式移动构造，optional 就没法用了。
    Merger(Merger&&) = default;
    Merger& operator=(Merger&&) = default;

    /// 校验配置并构造（**不建共享内存**：输出布局依赖输入路数，见 output_options）。
    ///
    /// 返回 nullopt 的条件（全是装配期错误）：
    ///   - output_channel 为空；
    ///   - payload_bytes < 8（装不下时间戳），或大到 32 位槽宽放不下；
    ///   - depth 不是 2 的幂（dp::Ring 的布局要求）。
    /// Create 成功只代表配置合法；输出通道要等第一次 Poll 才建立。
    static std::optional<Merger> Create(const MergerOptions& opts) {
        if (opts.output_channel.empty()) {
            return std::nullopt;
        }
        if (opts.payload_bytes < merger_detail::kTimestampBytes) {
            return std::nullopt;
        }
        // 至少要能放下"单路输出帧"：16 B 头 + 1 路。
        if (opts.payload_bytes > std::numeric_limits<uint32_t>::max() - kHeaderBytes) {
            return std::nullopt;
        }
        if (!merger_detail::IsPowerOfTwo(opts.depth)) {
            return std::nullopt;
        }
        if (opts.max_subscribers == 0) {
            return std::nullopt;
        }

        Merger merger;
        merger.opts_ = opts;
        return merger;
    }

    /// 加一路输入。返回 false 的条件（全部是装配期错误，不是运行期状态）：
    ///   - 已经 Start（第一次 Poll）过：输入集合是输出布局的一部分，不再接受；
    ///   - 未配置 output_channel（默认构造的 Merger 是惰性的）；
    ///   - channel_name 为空 / 与 in_opts.name 不一致 / 与输出通道同名（自环）
    ///     / 与已加入的输入重名；
    ///   - in_opts.payload_bytes != MergerOptions::payload_bytes：输出体是定长槽，
    ///     混合尺寸会让下游无法单凭帧本身切分；需要混合尺寸时由上游先补齐；
    ///   - 路数超过 kMaxInputs，或输出槽宽会超过 32 位；
    ///   - 输入通道不存在 / 布局与 in_opts 不匹配（Subscriber::Open 失败）。
    ///
    /// 输入通道必须**已经存在**：生产方先 Publisher::Create，再 AddInput。
    /// 每路占掉一个读者槽位，生存期与 Merger 一致。
    ///
    /// 读取策略固定为"最新帧优先"（内部用 ReadLatest），与 in_opts.delivery 无关：
    /// kQueue 上游的积压帧会被整体跳过（计 skipped），**不会反压上游**——汇聚
    /// 组件一旦成为数据面的背压源，排查会比丢帧难得多。
    bool AddInput(const std::string& channel_name, const ChannelOptions& in_opts) {
        if (started_) {
            return false;
        }
        if (opts_.output_channel.empty()) {
            return false;
        }
        if (channel_name.empty()) {
            return false;
        }
        if (!in_opts.name.empty() && in_opts.name != channel_name) {
            return false;
        }
        if (channel_name == opts_.output_channel) {
            return false;  // 自环：把自己的输出当输入
        }
        if (in_opts.payload_bytes != opts_.payload_bytes) {
            return false;
        }
        if (inputs_.size() >= kMaxInputs) {
            return false;
        }
        for (const Input& in : inputs_) {
            if (in.channel == channel_name) {
                return false;
            }
        }

        // 输出槽宽 = 16 + 路数 × 定长帧，必须能写进 dp::Ring 的 32 位 slot_size。
        const uint64_t stride = static_cast<uint64_t>(opts_.payload_bytes);
        const uint64_t out_bytes = static_cast<uint64_t>(kHeaderBytes) +
                                   (static_cast<uint64_t>(inputs_.size()) + 1) * stride;
        if (out_bytes > std::numeric_limits<uint32_t>::max()) {
            return false;
        }

        ChannelOptions open = in_opts;
        open.name = channel_name;  // 以参数为准，避免两处名字打架
        auto sub = Subscriber::Open(open);
        if (!sub.has_value()) {
            return false;
        }

        Input input;
        input.channel = channel_name;
        input.sub = std::move(*sub);
        inputs_.push_back(std::move(input));
        return true;
    }

    /// 非阻塞合并一轮，返回本轮产出的合并帧数（0 或 1）。
    ///
    /// 第一次调用会冻结输入集合、建立输出通道（隐式 Start，见 output_ready()）；
    /// 之后每次只读共享内存 + 写共享内存，不睡眠、不等唤醒。
    ///
    /// 调用周期必须远小于（最好 <=）sync_window_ns：窗口既是时间戳容差也是等待
    /// 预算，Poll 太慢会让本该配对的帧在两次 Poll 之间超期。反过来，同一次 Poll
    /// 里读到的帧总能得到一次配对机会（超期检查只针对上一轮遗留的帧）。
    size_t Poll() {
        if (!started_) {
            if (inputs_.empty()) {
                return 0;
            }
            started_ = true;
            output_ready_ = Start();
        }
        if (!output_ready_) {
            return 0;
        }

        ++poll_id_;
        const uint64_t now_ns = merger_detail::SteadyNowNs();
        for (size_t i = 0; i < inputs_.size(); ++i) {
            DrainOne(i, now_ns);
        }
        ExpireStale(now_ns);

        // 一轮只做一件事：要么产出一帧，要么丢掉一个不可能再配对的最旧帧。
        // 每路最多一帧，所以不会出现"产出之后还能再对齐一组"的情况。
        if (!AllPending()) {
            return 0;
        }
        uint64_t oldest = 0;
        uint64_t newest = 0;
        PendingSpan(&oldest, &newest);
        if (newest - oldest > opts_.sync_window_ns) {
            // 全部到齐但时间差超窗：最旧的帧等不来搭档了。丢掉它，该路从下一帧
            // 重新开始；其余帧留着等这一路补齐，或者自己超期。
            DropOldest();
            return 0;
        }

        if (!Emit(newest)) {
            // 输出不可写（kLatest 下不应发生）：这些帧没进入任何输出，
            // 按未配对计，不假装成功。
            stats_.unpaired += static_cast<uint64_t>(inputs_.size());
            ClearPending();
            return 0;
        }
        ++stats_.merged;
        ClearPending();
        return 1;
    }

    const Stats& stats() const { return stats_; }

    size_t input_count() const { return inputs_.size(); }
    const MergerOptions& options() const { return opts_; }
    /// 第一次 Poll 之后为 true（输入集合已冻结）。
    bool started() const { return started_; }
    /// 输出通道是否已经建立；false 时 Poll 恒返回 0。
    bool output_ready() const { return output_ready_; }

    /// 输出通道的布局，供下游 Subscriber::Open 使用。
    /// Start 之后返回值就是实际布局；Start 之前给出的是"按当前输入路数算出的
    /// 布局"（路数还可能变），因此不要据此提前派发订阅者。
    ChannelOptions output_options() const {
        ChannelOptions out = opts_.output_layout;
        out.name = opts_.output_channel;
        out.payload_bytes = kHeaderBytes + inputs_.size() * opts_.payload_bytes;
        out.depth = opts_.depth;
        out.max_subscribers = opts_.max_subscribers;
        out.delivery = opts_.delivery;
        return out;
    }

private:
    /// 一路输入的状态。帧内容不放这里：直接读进输出缓冲的对应槽位，少一次拷贝。
    struct Input {
        std::string channel;              // 通道名（装配期去重 / 诊断）
        Subscriber sub;                   // 读端：独占一个读者槽位
        uint64_t pending_ts = 0;          // 待合并帧的时间戳（帧内前 8 B）
        uint64_t pending_arrival_ns = 0;  // 读入时刻（本进程 steady_clock）
        uint64_t pending_poll_id = 0;     // 读入时的轮次：本轮读入的帧豁免超期检查
        uint64_t last_seq = 0;            // 已读到的最大序号（skipped 基线）
        uint64_t last_ts = 0;             // 上一次成功读到的帧时间戳（regressed 基线）
        bool has_pending = false;
        bool have_seq = false;
        bool have_ts = false;
    };

    /// 建立输出通道。失败（重名 / 内存不足 / 槽宽越界）后 Poll 恒返回 0。
    bool Start() {
        if (inputs_.empty()) {
            return false;
        }
        const ChannelOptions out = output_options();
        if (out.payload_bytes > std::numeric_limits<uint32_t>::max()) {
            return false;
        }
        auto pub = Publisher::Create(out);
        if (!pub.has_value()) {
            return false;
        }
        output_ = std::move(*pub);
        // 待合并帧与最终发布共用这一块缓冲：ReadLatest 直接写进第 i 个槽位，
        // 发布时只需补 16 B 头，省掉"输入缓冲 -> 拼接缓冲"的一次拷贝。
        out_frame_.assign(out.payload_bytes, 0);
        return true;
    }

    /// 读该路的最新一帧到输出缓冲槽位 i。没有新帧时什么都不改。
    void DrainOne(size_t index, uint64_t now_ns) {
        Input& in = inputs_[index];
        uint8_t* const slot = out_frame_.data() + kHeaderBytes + index * opts_.payload_bytes;
        uint64_t seq = 0;
        const dp::ReadStatus st = in.sub.ReadLatest(slot, opts_.payload_bytes, &seq);
        if (st == dp::ReadStatus::kTorn) {
            // 撕裂读：ReadLatest 在拷贝期间被覆盖时游标照常前进，但**看不出**
            // 拷贝有没有落进缓冲区（进入拷贝后才变的标记会走到这里）。槽位里
            // 可能已经是新旧混合，此时若还留着上一轮的待合并帧，下一次 Emit 就
            // 会把这个半帧当成那一帧发布出去。宁可丢一帧（计 skipped：丢掉它的
            // 原因是有更新的帧），也不发布半帧。
            if (in.has_pending) {
                in.has_pending = false;
                ++stats_.skipped;
            }
            return;
        }
        if (st == dp::ReadStatus::kCorrupt || st == dp::ReadStatus::kPoisoned) {
            // 完整性故障与 kEmpty 不是一类：坏帧已经写完，重试不会自己变好。
            // 清掉待合并帧，单独计数，避免把损坏静默当成“本轮没有新帧”。
            if (in.has_pending) {
                in.has_pending = false;
                ++stats_.skipped;
            }
            ++stats_.corrupt;
            return;
        }
        if (st != dp::ReadStatus::kOk) {
            // kEmpty：本轮没有新帧，保留上一轮的待合并帧（等待预算由 ExpireStale
            // 负责）。其它状态（kTooSmall / kNotInitialized）在装配期就被排除，
            // 这里同样什么都不改，避免把状态机弄脏。
            return;
        }

        // 上一帧还没等到搭档就被这一帧顶掉：计入 skipped，不是 unpaired——
        // 它的丢弃原因是有更新的帧，而不是窗口里没有别人。
        if (in.has_pending) {
            ++stats_.skipped;
        }
        if (in.have_seq && seq > in.last_seq) {
            stats_.skipped += seq - in.last_seq - 1;  // 读侧按最新帧跳过的中间帧
        }
        in.have_seq = true;
        in.last_seq = seq;

        const uint64_t ts = merger_detail::LoadLe64(slot);
        if (in.have_ts && ts < in.last_ts) {
            // 只记录，不纠正：上游时钟回拨是事实，替它编时间戳会让下游把错误的
            // 时刻当真。倒退幅度由窗口裁决（见文件头"时间戳倒退"）。
            ++stats_.regressed;
        }
        in.have_ts = true;
        in.last_ts = ts;

        in.pending_ts = ts;
        in.pending_arrival_ns = now_ns;
        in.pending_poll_id = poll_id_;
        in.has_pending = true;
    }

    /// 丢弃上一轮遗留、且等待已超过 sync_window_ns 的待合并帧。
    /// 本轮刚读入的帧不检查——否则窗口很小的配置下，帧可能在同一轮里
    /// 还没机会配对就被判超期。
    void ExpireStale(uint64_t now_ns) {
        for (Input& in : inputs_) {
            if (!in.has_pending || in.pending_poll_id == poll_id_) {
                continue;
            }
            if (now_ns - in.pending_arrival_ns > opts_.sync_window_ns) {
                in.has_pending = false;
                ++stats_.unpaired;
            }
        }
    }

    /// 丢掉时间戳最小的待合并帧（超窗时它不可能再配对）。
    void DropOldest() {
        Input* oldest = nullptr;
        for (Input& in : inputs_) {
            if (!in.has_pending) {
                continue;
            }
            if (oldest == nullptr || in.pending_ts < oldest->pending_ts) {
                oldest = &in;
            }
        }
        if (oldest == nullptr) {
            return;
        }
        oldest->has_pending = false;
        ++stats_.unpaired;
    }

    bool AllPending() const {
        if (inputs_.empty()) {
            return false;
        }
        for (const Input& in : inputs_) {
            if (!in.has_pending) {
                return false;
            }
        }
        return true;
    }

    /// 所有待合并帧的时间戳区间。调用前必须保证每路都有待合并帧。
    void PendingSpan(uint64_t* oldest, uint64_t* newest) const {
        bool first = true;
        for (const Input& in : inputs_) {
            if (!in.has_pending) {
                continue;
            }
            if (first) {
                *oldest = in.pending_ts;
                *newest = in.pending_ts;
                first = false;
                continue;
            }
            if (in.pending_ts < *oldest) {
                *oldest = in.pending_ts;
            }
            if (in.pending_ts > *newest) {
                *newest = in.pending_ts;
            }
        }
    }

    /// 写头 + 发布。体已经按 AddInput 顺序躺在 out_frame_ 的槽位里。
    bool Emit(uint64_t merged_ts) {
        merger_detail::StoreLe64(out_frame_.data(), merged_ts);
        merger_detail::StoreLe32(out_frame_.data() + 8, static_cast<uint32_t>(opts_.payload_bytes));
        merger_detail::StoreLe32(out_frame_.data() + 12, static_cast<uint32_t>(inputs_.size()));
        if (auto loan = output_.LoanSlot(out_frame_.size()); loan.has_value()) {
            std::memcpy(loan->data, out_frame_.data(), out_frame_.size());
            return output_.Commit(*loan);
        }
        return output_.PublishEx(out_frame_.data(), out_frame_.size()) == dp::PublishStatus::kOk;
    }

    void ClearPending() {
        for (Input& in : inputs_) {
            in.has_pending = false;
        }
    }

    MergerOptions opts_;
    std::vector<Input> inputs_;
    Publisher output_;
    std::vector<uint8_t> out_frame_;  // 16 B 头 + 每路一个定长槽
    Stats stats_{};
    uint64_t poll_id_ = 0;
    bool started_ = false;
    bool output_ready_ = false;
};

}  // namespace keel
