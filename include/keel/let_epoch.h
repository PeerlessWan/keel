// 跨进程 LET 的共享逻辑起点。第一个进程写入 TAI 时刻，其余进程等到非 0。
// 段名固定为 keel.let.epoch。测试并行时各自用独立 shm 目录隔离。

#pragma once

#include "keel/pal/clock.h"
#include "keel/pal/shm.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <thread>

namespace keel {

struct LetEpochSlot {
    std::atomic<uint64_t> start_ns;
    std::atomic<uint32_t> ready;
    uint32_t reserved;
};

inline constexpr const char* kLetEpochName = "keel.let.epoch";

class LetEpoch {
public:
    LetEpoch() = default;
    LetEpoch(const LetEpoch&) = delete;
    LetEpoch& operator=(const LetEpoch&) = delete;

    bool OpenOrCreate(std::string* error) {
        auto created = pal::ShmSegment::Create(kLetEpochName, sizeof(LetEpochSlot));
        if (created.has_value()) {
            segment_ = std::move(*created);
            owner_ = true;
        } else {
            auto opened = pal::ShmSegment::Open(kLetEpochName, sizeof(LetEpochSlot));
            if (!opened.has_value()) {
                if (error != nullptr) {
                    *error = "无法创建或打开 LET 纪元段";
                }
                return false;
            }
            segment_ = std::move(*opened);
        }
        slot_ = static_cast<LetEpochSlot*>(segment_.data());
        return slot_ != nullptr;
    }

    uint64_t PublishOrWait(uint64_t candidate_ns, uint64_t timeout_ns, std::string* error) {
        if (slot_ == nullptr) {
            if (error != nullptr) {
                *error = "LET 纪元段未打开";
            }
            return 0;
        }
        uint64_t expected = 0;
        if (candidate_ns != 0 &&
            slot_->start_ns.compare_exchange_strong(expected, candidate_ns,
                                                    std::memory_order_acq_rel)) {
            slot_->ready.store(1, std::memory_order_release);
            return candidate_ns;
        }
        const uint64_t begin = pal::MonotonicNs();
        while (slot_->ready.load(std::memory_order_acquire) == 0) {
            if (timeout_ns != 0 && pal::MonotonicNs() - begin > timeout_ns) {
                if (error != nullptr) {
                    *error = "等待 LET 纪元超时";
                }
                return 0;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        return slot_->start_ns.load(std::memory_order_acquire);
    }

    void Close() {
        slot_ = nullptr;
        if (owner_) {
            segment_.Unlink();
        }
        segment_ = pal::ShmSegment{};
        owner_ = false;
    }

    ~LetEpoch() { Close(); }

private:
    pal::ShmSegment segment_;
    LetEpochSlot* slot_ = nullptr;
    bool owner_ = false;
};

}  // namespace keel
