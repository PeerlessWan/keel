// L1 字节传输。没有类型、没有 QoS、没有发现。核心头文件不包含本目录。

#pragma once

#include <cstddef>
#include <cstdint>

namespace keel::net {

class ITransport {
public:
    virtual ~ITransport() = default;
    virtual bool Send(const void* data, size_t len) = 0;
    virtual bool Receive(void* data, size_t cap, size_t* out_len) = 0;
    virtual uint64_t drops() const = 0;
};

}  // namespace keel::net
