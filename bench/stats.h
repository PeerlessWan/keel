// Keel 基准的分位数统计。
//
// 只依赖 C++17 标准库。样本是 uint64_t 纳秒值，调用方保留全量样本；本文件
// 不做采样、不做直方图，避免近似误差。
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace keel {
namespace bench {

struct LatencyStats {
    uint64_t p50 = 0;
    uint64_t p90 = 0;
    uint64_t p99 = 0;
    uint64_t p999 = 0;
    uint64_t max = 0;
};

// 最近秩（nearest-rank）分位数：返回排序后第 ceil(q * n) 小的样本，q ∈ (0, 1]。
// 与线性插值相比，最近秩总是返回一个真实观测值，便于和原始样本对照。
inline uint64_t NearestRankPercentile(const std::vector<uint64_t>& sorted, double quantile) {
    if (sorted.empty())
        return 0;

    const double n = static_cast<double>(sorted.size());
    double rank = std::ceil(quantile * n);
    if (rank < 1.0)
        rank = 1.0;
    if (rank > n)
        rank = n;

    return sorted[static_cast<std::size_t>(rank) - 1];
}

// 原地排序后计算 p50 / p90 / p99 / p99.9 / max。空样本返回全 0。
inline LatencyStats ComputeLatencyStats(std::vector<uint64_t>* samples) {
    LatencyStats stats;
    if (samples == nullptr || samples->empty())
        return stats;

    std::sort(samples->begin(), samples->end());
    stats.p50 = NearestRankPercentile(*samples, 0.50);
    stats.p90 = NearestRankPercentile(*samples, 0.90);
    stats.p99 = NearestRankPercentile(*samples, 0.99);
    stats.p999 = NearestRankPercentile(*samples, 0.999);
    stats.max = samples->back();
    return stats;
}

}  // namespace bench
}  // namespace keel
