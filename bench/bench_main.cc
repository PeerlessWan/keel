// keel-bench：测量 keel::dp::Ring 从发布到读者可见的延迟（L_vis）。
//
// 负载（单进程、latest 语义、环深 16）：
//   W1  1 写 -> 1 读   64 B    1 kHz    10 s
//   W3  1 写 -> 4 读   4 KB    10 kHz   5 s
//   W2  1 写 -> 1 读   1 MB    10 Hz    5 s
//
// W1/W3：写者在 Publish 前取时间戳，读者在 ReadLatest 返回后取一次 now()。
// W2：先把 1 MB 写进 loan，再打时间戳并 Commit。读者 Borrow 后先记可见时间，
// 再把整槽拷出，记一次读侧拷贝。两行分别对应 L_vis 和 L_full。

#include "keel/dp/ring.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "stats.h"

namespace {

using keel::bench::ComputeLatencyStats;
using keel::bench::LatencyStats;
using keel::dp::LoanStatus;
using keel::dp::Overwrite;
using keel::dp::PublishStatus;
using keel::dp::ReadStatus;
using keel::dp::Ring;

constexpr size_t kRingDepth = 16;
constexpr size_t kTimestampBytes = sizeof(uint64_t);
constexpr uint64_t kNsPerSecond = 1000000000ull;
constexpr const char* kConditions = "single-process, in-process ring, latest semantics";

struct Workload {
    const char* name;
    size_t payload_bytes;
    uint32_t subscribers;
    uint64_t rate_hz;
    uint64_t duration_s;
};

struct ReaderResult {
    std::vector<uint64_t> samples;
    uint64_t empty = 0;
    uint64_t torn = 0;
    uint64_t too_small = 0;
    uint64_t clock_errors = 0;
};

struct RunResult {
    Workload workload{};
    bool ok = false;
    uint64_t published = 0;
    uint64_t dropped = 0;
    uint64_t empty = 0;
    uint64_t torn = 0;
    uint64_t too_small = 0;
    uint64_t clock_errors = 0;
    uint64_t samples = 0;
    LatencyStats latency;
    double measured_rate_hz = 0.0;
    double elapsed_s = 0.0;
    std::vector<uint64_t> samples_per_reader;
};

uint64_t NowNs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
}

// 1 kHz / 10 kHz 的周期不能用 sleep
// 对齐；这里用忙等换取确定的发布时刻。
void BusyWaitUntil(std::chrono::steady_clock::time_point deadline) {
    while (std::chrono::steady_clock::now() < deadline) {
    }
}

void WriteTimestamp(std::vector<std::byte>& payload, uint64_t timestamp_ns) {
    std::memcpy(payload.data(), &timestamp_ns, kTimestampBytes);
}

uint64_t ReadTimestamp(const std::vector<std::byte>& payload) {
    uint64_t timestamp_ns = 0;
    std::memcpy(&timestamp_ns, payload.data(), kTimestampBytes);
    return timestamp_ns;
}

RunResult RunWorkload(const Workload& workload) {
    RunResult result;
    result.workload = workload;
    result.ok = true;

    const uint64_t total_frames = workload.rate_hz * workload.duration_s;
    const uint64_t period_ns = kNsPerSecond / workload.rate_hz;

    Ring ring(kRingDepth, workload.payload_bytes, workload.subscribers);

    // 预热：填满所有槽并触碰全部载荷页，避免首次 1 MB memcpy 的缺页开销落进
    // 测量窗口。此阶段还没有读者，读取游标在 AttachReader 时对齐到最新序号。
    std::vector<std::byte> payload(workload.payload_bytes, std::byte{0x5a});
    for (uint64_t i = 0; i < kRingDepth; ++i) {
        WriteTimestamp(payload, NowNs());
        const PublishStatus status =
            ring.Publish(payload.data(), payload.size(), Overwrite::kAllow);
        if (status != PublishStatus::kOk) {
            std::fprintf(stderr, "[%s] warm-up publish failed (status=%d)\n", workload.name,
                         static_cast<int>(status));
            result.ok = false;
            return result;
        }
    }

    std::vector<uint32_t> reader_ids;
    reader_ids.reserve(workload.subscribers);
    for (uint32_t i = 0; i < workload.subscribers; ++i) {
        const std::optional<uint32_t> id = ring.AttachReader();
        if (!id.has_value()) {
            std::fprintf(stderr, "[%s] AttachReader failed\n", workload.name);
            result.ok = false;
            return result;
        }
        reader_ids.push_back(*id);
    }

    std::vector<ReaderResult> reader_results(workload.subscribers);
    std::atomic<uint32_t> ready{0};
    std::atomic<uint32_t> running{0};
    std::atomic<uint32_t> polling{0};
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};

    const auto reader_body = [&](uint32_t index) {
        ReaderResult& local = reader_results[index];
        local.samples.reserve(static_cast<size_t>(total_frames) + 16);
        std::vector<std::byte> out(workload.payload_bytes, std::byte{0});

        ready.fetch_add(1, std::memory_order_release);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        running.fetch_add(1, std::memory_order_release);

        // 先做一次空轮询，向主线程确认已进入读循环（此时写者尚未开始，读不到
        // 数据），避免测量窗口的第一帧落在读者启动的空档里。
        ring.ReadLatest(reader_ids[index], out.data(), out.size(), nullptr);
        ring.Touch(reader_ids[index]);
        polling.fetch_add(1, std::memory_order_release);

        while (!stop.load(std::memory_order_relaxed)) {
            const ReadStatus status =
                ring.ReadLatest(reader_ids[index], out.data(), out.size(), nullptr);
            if (status == ReadStatus::kOk) {
                const uint64_t read_ns = NowNs();
                const uint64_t publish_ns = ReadTimestamp(out);
                if (read_ns >= publish_ns) {
                    local.samples.push_back(read_ns - publish_ns);
                } else {
                    ++local.clock_errors;
                }
            } else if (status == ReadStatus::kEmpty) {
                ++local.empty;
            } else if (status == ReadStatus::kTorn) {
                ++local.torn;
            } else {
                ++local.too_small;
            }
            ring.Touch(reader_ids[index]);
        }
    };

    std::vector<std::thread> threads;
    threads.reserve(workload.subscribers);
    for (uint32_t i = 0; i < workload.subscribers; ++i) {
        threads.emplace_back(reader_body, i);
    }

    while (ready.load(std::memory_order_acquire) < workload.subscribers) {
        std::this_thread::yield();
    }
    go.store(true, std::memory_order_release);
    while (running.load(std::memory_order_acquire) < workload.subscribers) {
        std::this_thread::yield();
    }
    while (polling.load(std::memory_order_acquire) < workload.subscribers) {
        std::this_thread::yield();
    }

    const auto start = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < total_frames; ++i) {
        const auto deadline = start + std::chrono::nanoseconds(static_cast<int64_t>(i * period_ns));
        BusyWaitUntil(deadline);

        WriteTimestamp(payload, NowNs());
        const PublishStatus status =
            ring.Publish(payload.data(), payload.size(), Overwrite::kAllow);
        if (status == PublishStatus::kOk) {
            ++result.published;
        } else {
            ++result.dropped;
        }
    }

    const auto scheduled_end =
        start + std::chrono::seconds(static_cast<int64_t>(workload.duration_s));
    BusyWaitUntil(scheduled_end);
    const auto end = std::chrono::steady_clock::now();
    result.elapsed_s = std::chrono::duration<double>(end - start).count();

    // 留出排空时间，确保最后一帧也被读者取走；这段不计入 elapsed_s。
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true, std::memory_order_release);
    for (std::thread& thread : threads) {
        thread.join();
    }

    size_t total_samples = 0;
    for (const ReaderResult& local : reader_results) {
        total_samples += local.samples.size();
    }

    std::vector<uint64_t> all_samples;
    all_samples.reserve(total_samples);
    result.samples_per_reader.reserve(workload.subscribers);
    for (const ReaderResult& local : reader_results) {
        result.samples_per_reader.push_back(static_cast<uint64_t>(local.samples.size()));
        result.empty += local.empty;
        result.torn += local.torn;
        result.too_small += local.too_small;
        result.clock_errors += local.clock_errors;
        all_samples.insert(all_samples.end(), local.samples.begin(), local.samples.end());
    }
    result.samples = static_cast<uint64_t>(all_samples.size());
    result.latency = ComputeLatencyStats(&all_samples);

    if (result.elapsed_s > 0.0) {
        result.measured_rate_hz = static_cast<double>(result.published) / result.elapsed_s;
    }
    return result;
}

// 1 MB：准备阶段的写入不进计时。L_vis 停在首字节可见，L_full 加上读者的一次拷贝。
bool RunLoanWorkload(const Workload& workload, RunResult* vis, RunResult* full) {
    if (vis == nullptr || full == nullptr) {
        return false;
    }
    *vis = RunResult{};
    *full = RunResult{};
    vis->workload = workload;
    full->workload = workload;
    full->workload.name = "W2full";
    vis->ok = true;
    full->ok = true;

    const uint64_t total_frames = workload.rate_hz * workload.duration_s;
    const uint64_t period_ns = kNsPerSecond / workload.rate_hz;
    Ring ring(kRingDepth, workload.payload_bytes, 1);

    std::vector<std::byte> payload(workload.payload_bytes, std::byte{0x5a});
    for (uint64_t i = 0; i < kRingDepth; ++i) {
        keel::dp::WriteLoan loan;
        if (ring.BeginLoan(payload.size(), Overwrite::kForbid, &loan) != LoanStatus::kOk ||
            loan.data == nullptr) {
            vis->ok = false;
            full->ok = false;
            return false;
        }
        std::memcpy(loan.data, payload.data(), payload.size());
        if (ring.CommitLoan(loan) != LoanStatus::kOk) {
            vis->ok = false;
            full->ok = false;
            return false;
        }
    }

    const std::optional<uint32_t> reader_id = ring.AttachReader();
    if (!reader_id.has_value()) {
        vis->ok = false;
        full->ok = false;
        return false;
    }

    std::vector<uint64_t> vis_samples;
    std::vector<uint64_t> full_samples;
    vis_samples.reserve(static_cast<size_t>(total_frames) + 16);
    full_samples.reserve(static_cast<size_t>(total_frames) + 16);
    std::atomic<bool> go{false};
    std::atomic<bool> stop{false};
    std::atomic<uint64_t> torn{0};
    std::atomic<uint64_t> empty{0};

    std::thread reader([&] {
        std::vector<std::byte> copy(workload.payload_bytes);
        while (!go.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        while (!stop.load(std::memory_order_relaxed)) {
            const void* data = nullptr;
            size_t len = 0;
            const ReadStatus status = ring.BorrowNext(*reader_id, &data, &len, nullptr);
            if (status != ReadStatus::kOk || data == nullptr || len < kTimestampBytes) {
                if (status == ReadStatus::kEmpty) {
                    empty.fetch_add(1, std::memory_order_relaxed);
                } else if (status == ReadStatus::kTorn) {
                    torn.fetch_add(1, std::memory_order_relaxed);
                }
                continue;
            }
            uint64_t publish_ns = 0;
            std::memcpy(&publish_ns, data, kTimestampBytes);
            const uint64_t vis_ns = NowNs();
            std::memcpy(copy.data(), data, len);
            const uint64_t full_ns = NowNs();
            ring.ReleaseBorrow(*reader_id);
            if (vis_ns >= publish_ns) {
                vis_samples.push_back(vis_ns - publish_ns);
            }
            if (full_ns >= publish_ns) {
                full_samples.push_back(full_ns - publish_ns);
            }
        }
    });

    go.store(true, std::memory_order_release);
    const auto start = std::chrono::steady_clock::now();
    for (uint64_t i = 0; i < total_frames; ++i) {
        const auto deadline = start + std::chrono::nanoseconds(static_cast<int64_t>(i * period_ns));
        BusyWaitUntil(deadline);

        keel::dp::WriteLoan loan;
        if (ring.BeginLoan(payload.size(), Overwrite::kForbid, &loan) != LoanStatus::kOk ||
            loan.data == nullptr) {
            ++vis->dropped;
            ++full->dropped;
            continue;
        }
        std::memcpy(loan.data, payload.data(), payload.size());
        const uint64_t stamp = NowNs();
        std::memcpy(loan.data, &stamp, kTimestampBytes);
        if (ring.CommitLoan(loan) == LoanStatus::kOk) {
            ++vis->published;
            ++full->published;
        } else {
            ++vis->dropped;
            ++full->dropped;
        }
    }
    const auto end = std::chrono::steady_clock::now();
    const double elapsed = std::chrono::duration<double>(end - start).count();
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.store(true, std::memory_order_release);
    reader.join();

    auto finish = [&](RunResult* result, std::vector<uint64_t>* samples) {
        result->samples = static_cast<uint64_t>(samples->size());
        result->latency = ComputeLatencyStats(samples);
        result->elapsed_s = elapsed;
        result->torn = torn.load(std::memory_order_relaxed);
        result->empty = empty.load(std::memory_order_relaxed);
        result->samples_per_reader.push_back(result->samples);
        if (elapsed > 0.0) {
            result->measured_rate_hz = static_cast<double>(result->published) / elapsed;
        }
    };
    finish(vis, &vis_samples);
    finish(full, &full_samples);
    return vis->samples != 0 && full->samples != 0;
}

void PrintTable(const std::vector<RunResult>& results) {
    std::printf("\n%-8s %10s %5s %10s %12s %10s %10s %10s %10s %10s %6s\n", "workload", "payload",
                "subs", "samples", "rate_hz", "p50_ns", "p90_ns", "p99_ns", "p999_ns", "max_ns",
                "torn");
    for (const RunResult& result : results) {
        std::printf("%-8s %10llu %5u %10llu %12.2f %10llu %10llu %10llu %10llu %10llu %6llu\n",
                    result.workload.name,
                    static_cast<unsigned long long>(result.workload.payload_bytes),
                    static_cast<unsigned int>(result.workload.subscribers),
                    static_cast<unsigned long long>(result.samples), result.measured_rate_hz,
                    static_cast<unsigned long long>(result.latency.p50),
                    static_cast<unsigned long long>(result.latency.p90),
                    static_cast<unsigned long long>(result.latency.p99),
                    static_cast<unsigned long long>(result.latency.p999),
                    static_cast<unsigned long long>(result.latency.max),
                    static_cast<unsigned long long>(result.torn));
    }
    std::printf(
        "\nsamples = all successful ReadLatest calls across subscribers; empty polls are not "
        "drops.\n");
}

bool WriteReport(const std::filesystem::path& path, const std::vector<RunResult>& results) {
    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::error_code error;
        std::filesystem::create_directories(parent, error);
        if (error) {
            std::fprintf(stderr, "cannot create %s: %s\n", parent.string().c_str(),
                         error.message().c_str());
            return false;
        }
    }

    std::ofstream out(path, std::ios::binary);
    if (!out) {
        std::fprintf(stderr, "cannot open %s for writing\n", path.string().c_str());
        return false;
    }

    out << "{\n  \"runs\": [\n";
    for (size_t i = 0; i < results.size(); ++i) {
        const RunResult& result = results[i];
        out << "    {\n";
        out << "      \"workload\": \"" << result.workload.name << "\",\n";
        out << "      \"payload_bytes\": " << result.workload.payload_bytes << ",\n";
        out << "      \"subscribers\": " << result.workload.subscribers << ",\n";
        out << "      \"samples\": " << result.samples << ",\n";
        out << "      \"latency_ns\": {\"p50\": " << result.latency.p50
            << ", \"p90\": " << result.latency.p90 << ", \"p99\": " << result.latency.p99
            << ", \"p999\": " << result.latency.p999 << ", \"max\": " << result.latency.max
            << "},\n";
        out << "      \"torn\": " << result.torn << ",\n";
        out << "      \"conditions\": \"" << kConditions << "\",\n";
        out << "      \"target_rate_hz\": " << result.workload.rate_hz << ",\n";
        out << "      \"measured_rate_hz\": " << std::fixed << std::setprecision(2)
            << result.measured_rate_hz << ",\n";
        out << "      \"elapsed_s\": " << std::fixed << std::setprecision(3) << result.elapsed_s
            << ",\n";
        out << "      \"published\": " << result.published << ",\n";
        out << "      \"dropped\": " << result.dropped << ",\n";
        out << "      \"empty_reads\": " << result.empty << ",\n";
        out << "      \"samples_per_subscriber\": [";
        for (size_t j = 0; j < result.samples_per_reader.size(); ++j) {
            if (j != 0)
                out << ", ";
            out << result.samples_per_reader[j];
        }
        out << "]\n";
        out << "    }" << (i + 1 < results.size() ? "," : "") << "\n";
    }
    out << "  ],\n";
    out << "  \"note\": \"单进程机制测量，非 IPC\"\n";
    out << "}\n";
    out.flush();

    if (!out.good()) {
        std::fprintf(stderr, "failed while writing %s\n", path.string().c_str());
        return false;
    }
    return true;
}

}  // namespace

int main() {
    const Workload workloads[] = {
        {"W1", 64, 1, 1000, 10},
        {"W3", 4096, 4, 10000, 5},
        {"W2", 1048576, 1, 10, 5},
    };

    std::printf("keel-bench: in-process SPMC ring, depth=%llu\n",
                static_cast<unsigned long long>(kRingDepth));
    std::printf("W1/W3 latest + ReadLatest. W2 loan: L_vis at first byte, W2full adds one read copy.\n\n");

    std::vector<RunResult> results;
    results.reserve(sizeof(workloads) / sizeof(workloads[0]));
    for (const Workload& workload : workloads) {
        std::printf("[%s] %llu B x %u reader(s), %llu Hz x %llu s ...\n", workload.name,
                    static_cast<unsigned long long>(workload.payload_bytes),
                    static_cast<unsigned int>(workload.subscribers),
                    static_cast<unsigned long long>(workload.rate_hz),
                    static_cast<unsigned long long>(workload.duration_s));
        std::fflush(stdout);

        const size_t before = results.size();
        if (workload.payload_bytes >= 1048576) {
            RunResult vis;
            RunResult full;
            if (!RunLoanWorkload(workload, &vis, &full)) {
                std::fprintf(stderr, "[%s] loan run failed\n", workload.name);
                return 1;
            }
            results.push_back(vis);
            results.push_back(full);
        } else {
            results.push_back(RunWorkload(workload));
        }
        for (size_t i = before; i < results.size(); ++i) {
            const RunResult& result = results[i];
            if (!result.ok || result.samples == 0) {
                std::fprintf(stderr, "[%s] run failed\n", result.workload.name);
                return 1;
            }
            std::printf("[%s] published=%llu samples=%llu torn=%llu empty=%llu\n",
                        result.workload.name, static_cast<unsigned long long>(result.published),
                        static_cast<unsigned long long>(result.samples),
                        static_cast<unsigned long long>(result.torn),
                        static_cast<unsigned long long>(result.empty));
        }
    }

    PrintTable(results);

    const std::filesystem::path report_path =
        std::filesystem::path("bench") / "out" / "report.json";
    if (!WriteReport(report_path, results))
        return 1;

    std::printf("\nreport: %s\n", report_path.string().c_str());
    return 0;
}
