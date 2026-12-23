// 只用于反汇编取证：把 Ring::ReadLatest / ReadNext 各钉进一个 noinline 包装，
// 使内联后的机器码可以被 objdump 单独看到。不参与产品构建，也不改产品代码。
//
//   g++ -std=c++17 -O2 -I include -c armverify/probe.cc -o armverify/probe.o
//   objdump -d --no-show-raw-insn armverify/probe.o
#include "keel/dp/ring.h"

#include <cstddef>
#include <cstdint>

using keel::dp::ReadStatus;
using keel::dp::Ring;

__attribute__((noinline)) ReadStatus ProbeReadLatest(Ring& ring, uint32_t reader, void* out,
                                                     size_t out_len, uint64_t* seq) {
    return ring.ReadLatest(reader, out, out_len, seq);
}

__attribute__((noinline)) ReadStatus ProbeReadNext(Ring& ring, uint32_t reader, void* out,
                                                   size_t out_len, uint64_t* seq) {
    return ring.ReadNext(reader, out, out_len, seq);
}
