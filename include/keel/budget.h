// Keel 资源预算模型（header-only）：一张图要多少共享内存、多少 CPU、装得下吗。
//
// 三条设计原则：
//
// 1. **只认真实布局公式**。通道的段字节数直接调 dp::Ring::RequiredBytes(...)，
//    与 channel.h 里 Publisher::Create / Subscriber::Open 建段时是同一个函数；
//    载荷/读者页的拆分也取自同一份布局（载荷 = slot_count × slot_size，
//    读者页 = max_readers × kReaderStride）。自己乘一遍“depth × payload”会漏掉
//    段头页、每读者一页的读者槽位与槽位标记——估算值系统性偏小，CI 里显示
//    “只用了 60%”的图，上线时 shm 建段失败直接起不来。预算与分配必须是同一套
//    公式，否则这份模型只是又一份会过期的文档。
//
// 2. **读者页可能远大于载荷**（反直觉但真实）。读者槽位每读者独占一页 4 KB
//    （ring.h 的 kReaderStride：mmap 的保护粒度是 4 KB，紧排会让同页的多个读者
//    共享可写权限，破坏“读者不能写坏别人游标”的隔离）。max_subscribers=16、
//    payload=64 B、depth=8 的通道：载荷 8×64 = 512 B，读者页 16×4096 = 65536 B，
//    是载荷的 128 倍。所以 ChannelCost 把两者拆开报——“小消息省内存”只在订阅者
//    很少时成立，小消息 × 多订阅者是共享内存的隐形放大器。
//
// 3. **口径与 deployment.h 对齐**：CPU 利用率 = Σ(wcet_us / (period_ms × 1000))，
//    按“同进程所有组件压在一颗核”的保守口径（GraphSpec 不含核绑定）；深度按
//    RoundUpPow2 取整到数据面要求的 2 的幂；subscribers == 0 视为 1 个读者。
//
// 只依赖标准库与数据面的布局函数，不依赖 PAL，`keel analyze` 与 CI 可以离线跑。
//
// **只对"能建出来"的图算预算**：本模型不校验图的合法性，也不建模多发布者——
// `ChannelSpec::many == true`，或一条通道有 ≥ 2 个发布组件，都会被
// `deploy::Validate` 以 `E_MANY_UNSUPPORTED` / `E_MULTI_PUBLISHER` 拒绝（数据面是
// 单写者环，不存在"一个段多个写者"的拓扑）。这类图仍然算得出数字，但**算得出来
// 不等于建得出来**：先跑 `deploy::Validate`，再信这里的预算。`many` 不参与任何
// 段大小计算，所以它以前才会成为"预算通过、装配失败"的静默漏洞（docs/44 §6）。
//
// 本模型**没有**覆盖的开销（一律会低估实际占用，宁可在别处留余量）：
//   - 页表/TLB：段按页计费，页表项与 TLB 压力不在字节数里；
//   - 缓存占用：跨进程共享段在消费者核上的 LLC 占用与带宽成本；
//   - 内核对象：每个段的 shmem 文件 / section 对象、句柄、通知对象（eventfd 等）；
//   - 物理页何时真正触到：段按 max_subscribers 上限预留，即便只有 1 个读者在线，
//     那 16 个读者页也已计入段长（物理页可能尚未全部触到，预算按最坏情况收）；
//   - CPU 侧的隐藏成本：wcet 之外的上下文切换、缓存冷启动、写者等待（kQueue
//     满时阻塞）都不在 utilization 里。

#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "keel/deployment.h"

// ring.h 的 ReaderSlot / RingHeader 用 alignas(64) 让每个槽位独占缓存行，
// 这是数据面的设计意图（避免假共享），不是可以「优化掉」的填充。
#include "keel/dp/ring.h"

namespace keel {

/// 一张图的资源预算：共享内存按通道拆、CPU 按进程拆。
struct ResourceBudget {
    /// 单条通道的共享内存占用。
    ///
    /// 三项的关系是
    ///   `segment_bytes = 头页 + reader_bytes + 槽位标记 + payload_bytes (+对齐)`
    /// 因此 `segment_bytes - payload_bytes - reader_bytes` 就是这条通道的固定开销。
    struct ChannelCost {
        std::string name;
        uint64_t segment_bytes = 0;  // 段总字节（含头、读者页、槽位）
        uint64_t payload_bytes = 0;  // 其中载荷部分
        uint64_t reader_bytes = 0;   // 其中读者槽位（每读者一页）
    };

    std::vector<ChannelCost> channels;  // 按 GraphSpec.channels 的声明顺序（重名只算一次）

    /// 一条服务的共享内存占用。
    ///
    /// 服务不是一条通道，而是 max_clients 对：请求段（每个客户端槽位一条，由客户端
    /// 建）+ 响应段（每个客户端槽位一条，由服务端建）。所以一条服务占
    /// `2 × max_clients` 条段，全部计入 total_segment_bytes ——漏掉它们就意味着
    /// "预算说装得下、上线建服务段时失败"。
    struct ServiceCost {
        std::string name;
        uint64_t request_segment_bytes = 0;   // 单条请求段
        uint64_t response_segment_bytes = 0;  // 单条响应段
        uint64_t segment_bytes = 0;           // 2 × max_clients 条段的合计
        size_t segments = 0;                  // 2 × max_clients
    };

    std::vector<ServiceCost> services;  // 按 GraphSpec.services 的声明顺序（重名只算一次）
    uint64_t total_segment_bytes = 0;
    uint64_t total_payload_bytes = 0;

    /// 每进程的 CPU 预算。
    struct ProcessCost {
        std::string process;
        double utilization = 0.0;  // Σ(wcet / period)
        size_t component_count = 0;
    };

    std::vector<ProcessCost> processes;  // 按进程在 GraphSpec.components 中首次出现的顺序
};

namespace budget_detail {

/// 布局参数的合理上界。真实部署远到不了这个量级（1M 槽位 × 1 MB 载荷已是 TB 级），
/// 超过它就当“装不下”饱和处理，而不是让 RequiredBytes 内部的 size_t 乘加回绕成
/// 一个很小的数、把超限的图伪装成装得下。
inline constexpr size_t kMaxLayoutArg = size_t{1} << 20;

inline uint64_t SaturatingAdd(uint64_t a, uint64_t b) {
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    return a > max - b ? max : a + b;
}

inline uint64_t SaturatingMul(uint64_t a, uint64_t b) {
    const uint64_t max = std::numeric_limits<uint64_t>::max();
    if (a == 0 || b == 0) {
        return 0;
    }
    return a > max / b ? max : a * b;
}

/// 去掉定点小数末尾的零与多余的小数点："95.00" -> "95"，"95.50" -> "95.5"。
inline std::string TrimZeros(std::string text) {
    const size_t dot = text.find('.');
    if (dot == std::string::npos) {
        return text;
    }
    const size_t last = text.find_last_not_of('0');
    if (last == dot) {
        text.erase(dot);  // 小数部分全是零，连小数点一起删
    } else {
        text.erase(last + 1);
    }
    return text;
}

/// 倍率的紧凑文本：0.5 -> "0.5"，0.9567 -> "0.9567"，NaN/inf 有明确写法。
/// 与 deployment.h 的 detail::Num 同形，本地实现以免依赖别的模块的 detail 命名空间。
inline std::string Num(double value) {
    if (std::isnan(value)) {
        return "NaN";
    }
    if (std::isinf(value)) {
        return value > 0.0 ? "inf" : "-inf";
    }
    const double magnitude = std::fabs(value);
    if (magnitude != 0.0 && (magnitude < 1e-6 || magnitude >= 1e15)) {
        // 极端量级用科学计数法，避免 1e-308 被定点写法显示成 "0"。
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.6g", value);
        return std::string(buffer);
    }
    return TrimZeros(std::to_string(value));
}

/// 百分比的紧凑文本：0.5 -> "50%"，0.9567 -> "95.67%"。
inline std::string Percent(double ratio) {
    const double percent = ratio * 100.0;
    if (!std::isfinite(percent) || std::fabs(percent) >= 1e6) {
        char buffer[32];
        std::snprintf(buffer, sizeof(buffer), "%.6g", percent);
        return TrimZeros(std::string(buffer)) + "%";
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.2f", percent);
    return TrimZeros(std::string(buffer)) + "%";
}

/// 部署层 history（逻辑深度）-> 数据面槽位数。环要求槽位数是 2 的幂
/// （ring.h / docs/01 §5.3），装配器建环时向上取整，预算必须跟着取整：
/// 否则 history=3 的通道会少算一槽，预算与实际分配漂移。
inline size_t RingDepth(size_t history) {
    if (history <= 1) {
        return 1;
    }
    const size_t rounded = deploy::RoundUpPow2(history);
    return rounded == 0 ? history : rounded;  // 无法表示时退回原值，由 kMaxLayoutArg 兜底
}

/// 一条通道的段字节数：直接问数据面要（与建段同一个函数）。
/// 极端参数（大到乘出界）饱和成“装不下”，绝不因整数回绕报“装得下”。
///
/// `integrity` 必须与建段时的开关一致：打开后每个槽位多 4 B CRC（段尾多一块
/// AlignUp(depth × 4, 64) 的 CRC 数组），算少了会让预算显示“装得下”、上线建段
/// 失败——正是本文件开头第 1 条原则要消灭的漂移。
inline uint64_t SegmentBytes(size_t depth, size_t payload, size_t readers, bool integrity = false) {
    if (depth > kMaxLayoutArg || payload > kMaxLayoutArg || readers > kMaxLayoutArg) {
        return std::numeric_limits<uint64_t>::max();
    }
    return static_cast<uint64_t>(dp::Ring::RequiredBytes(depth, payload, readers, integrity));
}

}  // namespace budget_detail

/// 按部署图算资源占用。
///
/// 共享内存：逐条通道调 dp::Ring::RequiredBytes(depth, payload, max_subscribers)，
/// 与 channel.h 建段用的是同一个函数，所以预算不会与实际分配漂移。depth 取
/// RoundUpPow2(history)（见 budget_detail::RingDepth）。
///
/// CPU：每进程 Σ(wcet_us / (period_ms × 1000))，口径与 deployment.h 的
/// CoreUtilization 一致（不绑核，按“全部压一颗核”保守估计）。period_ms <= 0 的
/// 组件已由 E_INVALID_TIMING 拒绝，不参与求和，避免 inf/NaN 污染结果；负 wcet
/// 同样非法，按 0 计而不是让利用率变成负数。
///
/// 服务：一条服务占 `2 × max_clients` 条段（每个客户端槽位一对 req/resp），段字节数
/// 走 deploy::Service{Request,Response}SegmentBytes —— 与服务模块 ReqChannel /
/// RespChannel 建段时同一套布局。总数与 deployment.h 的 E_POOL_TOO_SMALL 是同口径：
/// 同一张图在预算里看到的服务段，就是加载期校验与运行期真建出来的那些段。
///
/// 只声明不使用的通道也计入（声明即分配，保守口径）；重名通道只计一次——
/// 段名就是通道名（channel.h 的 detail::SegmentName），同一段只有一份分配，
/// 重复计费会让预算虚高（重名本身由 E_DUPLICATE_CHANNEL 拒绝）。
///
/// `channel_integrity == true` 时按**所有通道都开启槽位 CRC-32C** 的布局算
/// （每槽 4 B，见 docs/45-ring-integrity.md）。默认 false 与建段默认一致，所以
/// 不开启的部署算出来的数字与旧版本逐字节相同。
///
/// 部署图现在有**逐通道**开关（`ChannelSpec::integrity`）：某条通道自己声明了
/// `kOn` 时，无论本参数是什么都按开启算（布尔或）。本参数的含义因此收窄成
/// "把没声明的通道也当成开启"——一个 what-if 旋钮，而不是唯一的开关来源。
/// 这样 `E_POOL_TOO_SMALL`（deployment.h，逐通道）与本预算报告的段字节数不会
/// 各说一套。
inline ResourceBudget Compute(const deploy::GraphSpec& graph, bool channel_integrity = false) {
    ResourceBudget budget;

    // ---- 通道：共享内存 -------------------------------------------------------
    std::vector<std::string> counted;  // 已计费的通道名
    for (const deploy::ChannelSpec& spec : graph.channels) {
        if (std::find(counted.begin(), counted.end(), spec.name) != counted.end()) {
            continue;
        }
        counted.push_back(spec.name);

        const size_t depth = budget_detail::RingDepth(spec.history);
        // 载荷为 0 的通道建不出段（Publisher::Create 直接拒绝），按 1 B 计，
        // 保证开销是有限值而不是 0。
        const size_t payload = std::max<size_t>(spec.payload_bytes, 1);
        // 读者上限为 0 同样建不出段；口径与 deployment.h 的内存池核算一致
        // （subscribers == 0 视为 1 个读者）。
        // 调试读者页进段字节（与 Publisher::Create 同一口径），不进下面的 CPU 利用率。
        const size_t readers = dp::WithDebugReaders(std::max<size_t>(spec.subscribers, 1));

        ResourceBudget::ChannelCost cost;
        cost.name = spec.name;
        // 逐通道声明优先：图里写了 integrity: on 的通道，预算必须按开启算——
        // 否则 analyze 说"装得下"、Validate 按开启口径说 E_POOL_TOO_SMALL，两套口径。
        const bool integrity = channel_integrity || spec.integrity == deploy::Integrity::kOn;
        cost.segment_bytes = budget_detail::SegmentBytes(depth, payload, readers, integrity);
        // 载荷 = slot_count × slot_size；读者页 = max_readers × kReaderStride。
        // 读者页的 stride 直接取 ring.h 的 kReaderStride，不用本地魔数——数据面
        // 改布局时，拆分口径不会先于总量漂移。
        cost.payload_bytes = budget_detail::SaturatingMul(static_cast<uint64_t>(depth),
                                                          static_cast<uint64_t>(payload));
        cost.reader_bytes = budget_detail::SaturatingMul(
            static_cast<uint64_t>(readers), static_cast<uint64_t>(dp::detail::kReaderStride));

        budget.total_segment_bytes =
            budget_detail::SaturatingAdd(budget.total_segment_bytes, cost.segment_bytes);
        budget.total_payload_bytes =
            budget_detail::SaturatingAdd(budget.total_payload_bytes, cost.payload_bytes);
        budget.channels.push_back(std::move(cost));
    }

    // ---- 服务：共享内存（req/resp 各 max_clients 条段） -----------------------
    // 口径与 deployment.h 的 E_POOL_TOO_SMALL 完全一致：段字节数取
    // deploy::ServiceRequestSegmentBytes / ServiceResponseSegmentBytes（那是服务模块
    // ReqChannel/RespChannel 的布局），条数是 2 × max_clients（最坏情况：槽位全满）。
    // 重名服务只计一次（E_SERVICE_DUPLICATE 已拒绝；同一批段只有一份分配）。去重键取
    // 规范化后的名字，与 Validate 判重名同一口径——"a/b" 与 "a.b" 在 /dev/shm 里
    // 是同一批段，按原始字符串去重会把同一批段算两遍。
    std::vector<std::string> counted_services;
    for (const deploy::ServiceSpec& spec : graph.services) {
        const std::string key = deploy::NormalizedShmName(spec.name);
        if (std::find(counted_services.begin(), counted_services.end(), key) !=
            counted_services.end()) {
            continue;
        }
        counted_services.push_back(key);

        ResourceBudget::ServiceCost cost;
        cost.name = spec.name;
        cost.request_segment_bytes =
            static_cast<uint64_t>(deploy::ServiceRequestSegmentBytes(spec));
        cost.response_segment_bytes =
            static_cast<uint64_t>(deploy::ServiceResponseSegmentBytes(spec));
        const uint64_t clients = static_cast<uint64_t>(spec.max_clients);
        cost.segment_bytes = budget_detail::SaturatingAdd(
            budget_detail::SaturatingMul(clients, cost.request_segment_bytes),
            budget_detail::SaturatingMul(clients, cost.response_segment_bytes));
        // 条数：上限是 2 × max_clients。max_clients 大到 2× 溢出时饱和（那已经不是
        // 能装下的图，Check 会先报内存超限）。
        cost.segments = spec.max_clients > std::numeric_limits<size_t>::max() / 2
                            ? std::numeric_limits<size_t>::max()
                            : spec.max_clients * 2;

        budget.total_segment_bytes =
            budget_detail::SaturatingAdd(budget.total_segment_bytes, cost.segment_bytes);
        // 载荷口径同样拆开：请求槽位 = depth × (32 B 头 + request_bytes)，
        // 响应槽位 = depth × (32 B 头 + response_bytes)。
        const uint64_t depth = static_cast<uint64_t>(deploy::kServiceChannelDepth);
        const uint64_t request_slot = static_cast<uint64_t>(deploy::kServiceHeaderBytes) +
                                      static_cast<uint64_t>(spec.request_bytes);
        const uint64_t response_slot = static_cast<uint64_t>(deploy::kServiceHeaderBytes) +
                                       static_cast<uint64_t>(spec.response_bytes);
        budget.total_payload_bytes = budget_detail::SaturatingAdd(
            budget.total_payload_bytes,
            budget_detail::SaturatingAdd(
                budget_detail::SaturatingMul(clients,
                                             budget_detail::SaturatingMul(depth, request_slot)),
                budget_detail::SaturatingMul(clients,
                                             budget_detail::SaturatingMul(depth, response_slot))));
        budget.services.push_back(std::move(cost));
    }

    // ---- 进程：CPU ------------------------------------------------------------
    for (const deploy::ComponentSpec& component : graph.components) {
        size_t index = budget.processes.size();
        for (size_t i = 0; i < budget.processes.size(); ++i) {
            if (budget.processes[i].process == component.process) {
                index = i;
                break;
            }
        }
        if (index == budget.processes.size()) {
            ResourceBudget::ProcessCost cost;
            cost.process = component.process;
            budget.processes.push_back(std::move(cost));
        }
        // 重新取引用：push_back 之后旧引用/迭代器可能已失效。
        ResourceBudget::ProcessCost& cost = budget.processes[index];
        ++cost.component_count;
        if (component.period_ms > 0.0) {
            const double wcet_us = component.wcet_us > 0.0 ? component.wcet_us : 0.0;
            cost.utilization += wcet_us / (component.period_ms * 1000.0);
        }
    }

    return budget;
}

/// 一条超限判定。`what` 是维度，`detail` 带具体名字与数字，能直接定位。
struct BudgetViolation {
    std::string what;  // "memory" / "cpu" / "channel"
    std::string detail;
};

/// 判定是否超限。返回空表示通过。
///
/// - `memory`：段总计超过 memory_limit_bytes；detail 给出总计、上限、超出量与
///   最大的那条通道。
/// - `channel`：单条通道的段本身就超过 memory_limit_bytes。总量超限时它指名道姓
///   告诉你先砍哪条（段是独立分配的，单条装不下就是单条装不下）。
/// - `cpu`：任一进程单核利用率超过 cpu_limit_per_process，detail 带进程名、
///   利用率与阈值。
///
/// memory_limit_bytes == 0 表示“不限制”，跳过内存相关判定（与 deployment.h 里
/// process_pool_bytes 为 0 即跳过内存池校验同一约定）。cpu_limit_per_process 落在
/// (0, 1] 之外时回落到 deploy::kDefaultCpuThreshold（90%），与 E_CPU_OVERRUN 同口径。
inline std::vector<BudgetViolation> Check(const ResourceBudget& budget, uint64_t memory_limit_bytes,
                                          double cpu_limit_per_process = 0.9) {
    std::vector<BudgetViolation> violations;

    if (memory_limit_bytes != 0) {
        if (budget.total_segment_bytes > memory_limit_bytes) {
            std::string detail =
                "段总计 " + std::to_string(budget.total_segment_bytes) + " B 超过内存上限 " +
                std::to_string(memory_limit_bytes) + " B（超出 " +
                std::to_string(budget.total_segment_bytes - memory_limit_bytes) + " B";
            const ResourceBudget::ChannelCost* largest = nullptr;
            for (const ResourceBudget::ChannelCost& channel : budget.channels) {
                if (largest == nullptr || channel.segment_bytes > largest->segment_bytes) {
                    largest = &channel;
                }
            }
            if (largest != nullptr) {
                const double reader_share = largest->segment_bytes == 0
                                                ? 0.0
                                                : static_cast<double>(largest->reader_bytes) /
                                                      static_cast<double>(largest->segment_bytes);
                detail += "；" + std::to_string(budget.channels.size()) + " 条通道中最大的是 \"" +
                          largest->name + "\" " + std::to_string(largest->segment_bytes) +
                          " B，其中读者页 " + std::to_string(largest->reader_bytes) + " B 占 " +
                          budget_detail::Percent(reader_share);
            }
            if (!budget.services.empty()) {
                uint64_t service_bytes = 0;
                for (const ResourceBudget::ServiceCost& service : budget.services) {
                    service_bytes =
                        budget_detail::SaturatingAdd(service_bytes, service.segment_bytes);
                }
                detail += "；另有 " + std::to_string(budget.services.size()) + " 条服务占 " +
                          std::to_string(service_bytes) + " B（2 × max_clients 条 req/resp 段）";
            }
            detail += "）";
            violations.push_back(BudgetViolation{"memory", std::move(detail)});
        }

        for (const ResourceBudget::ChannelCost& channel : budget.channels) {
            if (channel.segment_bytes <= memory_limit_bytes) {
                continue;
            }
            violations.push_back(BudgetViolation{
                "channel", "通道 \"" + channel.name + "\" 单条段 " +
                               std::to_string(channel.segment_bytes) + " B 已超过内存上限 " +
                               std::to_string(memory_limit_bytes) + " B（载荷 " +
                               std::to_string(channel.payload_bytes) + " B、读者页 " +
                               std::to_string(channel.reader_bytes) +
                               " B）；多订阅者场景优先减小 max_subscribers 或合并通道"});
        }
    }

    const double limit = (cpu_limit_per_process > 0.0 && cpu_limit_per_process <= 1.0)
                             ? cpu_limit_per_process
                             : deploy::kDefaultCpuThreshold;
    for (const ResourceBudget::ProcessCost& cost : budget.processes) {
        // 用加法容差比较：恰好等于阈值的图性质上装得下。
        if (!(cost.utilization > limit + 1e-12)) {
            continue;
        }
        violations.push_back(BudgetViolation{
            "cpu", "进程 \"" + cost.process + "\" 单核利用率 " +
                       budget_detail::Num(cost.utilization) + "（" +
                       budget_detail::Percent(cost.utilization) + "）超过阈值 " +
                       budget_detail::Num(limit) + "（" + budget_detail::Percent(limit) + "），" +
                       std::to_string(cost.component_count) + " 个组件都压在这颗核上"});
    }

    return violations;
}

}  // namespace keel
