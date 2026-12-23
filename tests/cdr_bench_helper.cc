// CDR 吞吐测量的隔离层。
//
// cdr_test.cc 里的 Codec::Encode / Decode 是 header-only 的 inline 函数。如果
// 基准循环和它们编译在同一个翻译单元，编译器在 -O2 下完全可能把"相同输入、相同
// 输出"的计算提到循环外，只剩下一串 store——测出来的是内存带宽，不是编解码。
//
// 把调用放进单独的 .cc（不启用 LTO），cdr_test.cc 只能看到一个外部符号，无法
// 展开、无法证明无副作用，必须每轮真的调用。这几个函数只用于测试，不进入库。

#include <cstddef>

#include "keel/cdr.h"

namespace keel_cdr_bench {

size_t Encode(const keel::cdr::Codec& codec, const void* pod, std::byte* buf, size_t cap) {
    return codec.Encode(pod, buf, cap);
}

bool Decode(const keel::cdr::Codec& codec, const std::byte* buf, size_t len, void* pod) {
    return codec.Decode(buf, len, pod);
}

size_t EncodeFree(const keel::idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap,
                  keel::cdr::Encoding encoding) {
    return keel::cdr::Encode(desc, pod, buf, cap, encoding);
}

bool DecodeFree(const keel::idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod,
                keel::cdr::Encoding encoding) {
    return keel::cdr::Decode(desc, buf, len, pod, encoding);
}

}  // namespace keel_cdr_bench
