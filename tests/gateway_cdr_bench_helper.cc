// CdrBridge 吞吐测量的隔离翻译单元。
//
// gateway_cdr.h 的 PumpOutbound / PumpInbound 是 header-only inline 函数。如果基准
// 循环和它们编在同一个 TU，编译器在 -O2 下可能把“相同输入、相同输出”的调用提到
// 循环外，测出来的就只剩一次内存写。把调用放进单独的 .cc（不启用 LTO），
// gateway_cdr_test.cc 只能看到外部符号，无法展开，必须每轮真的调用。
#include <cstddef>
#include <cstring>

#include "keel/gateway_cdr.h"

namespace keel_gw_cdr_bench {

size_t PumpOut(keel::CdrBridge& bridge, keel::Subscriber& src, std::byte* out, size_t cap) {
    return bridge.PumpOutbound(src, out, cap);
}

bool PumpIn(keel::CdrBridge& bridge, keel::Publisher& dst, const std::byte* in, size_t len) {
    return bridge.PumpInbound(dst, in, len);
}

void Copy(void* dst, const void* src, size_t n) {
    std::memcpy(dst, src, n);
}

}  // namespace keel_gw_cdr_bench
