// 固定槽日志环。热路径不分配。写满丢弃并计数。可整体关闭。不链接 spdlog。

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

namespace keel {

class LogRing {
public:
    static constexpr size_t kSlotBytes = 128;

    LogRing(size_t slots, bool enabled) : slots_(slots < 2 ? 2 : slots), enabled_(enabled) {
        bytes_.assign(slots_ * kSlotBytes, 0);
    }

    void SetEnabled(bool enabled) { enabled_.store(enabled); }

    bool Write(const char* text) {
        if (!enabled_.load(std::memory_order_relaxed) || text == nullptr) {
            return false;
        }
        const size_t index = write_.fetch_add(1, std::memory_order_relaxed);
        if (index - read_.load(std::memory_order_acquire) >= slots_) {
            ++dropped_;
            return false;
        }
        char* slot = bytes_.data() + (index % slots_) * kSlotBytes;
        std::memset(slot, 0, kSlotBytes);
        std::strncpy(slot, text, kSlotBytes - 1);
        return true;
    }

    bool Read(std::string* out) {
        if (out == nullptr) {
            return false;
        }
        const size_t cursor = read_.load(std::memory_order_relaxed);
        if (cursor == write_.load(std::memory_order_acquire)) {
            return false;
        }
        const char* slot = bytes_.data() + (cursor % slots_) * kSlotBytes;
        *out = slot;
        read_.store(cursor + 1, std::memory_order_release);
        return true;
    }

    uint64_t dropped() const { return dropped_; }

private:
    size_t slots_;
    std::atomic<bool> enabled_;
    std::string bytes_;
    std::atomic<size_t> write_{0};
    std::atomic<size_t> read_{0};
    uint64_t dropped_ = 0;
};

}  // namespace keel
