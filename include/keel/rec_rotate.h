#pragma once

#include <cstddef>
#include <cstdint>

namespace keel {

/// 独立录制进程按 max_bytes 轮转。0 = 不轮转。核心 Recorder 不调用这里。
struct RecRotate {
    uint64_t max_bytes = 0;
    uint64_t written = 0;
    uint32_t part = 0;

    bool Admit(size_t bytes) {
        if (max_bytes != 0 && written != 0 && written + bytes > max_bytes) {
            ++part;
            written = 0;
        }
        written += bytes;
        return true;
    }
};

}  // namespace keel
