// UDP 传输。长度前缀放在同一个数据报里。对端不可达时 Send 返回 false，不阻塞。

#pragma once

#include "keel/net/transport.h"

#include <cstdint>
#include <string>

namespace keel::net {

class UdpTransport : public ITransport {
public:
    UdpTransport() = default;
    ~UdpTransport() override;

    UdpTransport(const UdpTransport&) = delete;
    UdpTransport& operator=(const UdpTransport&) = delete;

    bool Bind(const std::string& host, uint16_t port, std::string* error);
    bool Connect(const std::string& host, uint16_t port, std::string* error);
    uint16_t local_port() const { return local_port_; }

    bool Send(const void* data, size_t len) override;
    bool Receive(void* data, size_t cap, size_t* out_len) override;
    /// 不带 4 B 长度前缀。RTPS / ROS 2 / DDS 线格式必须走这条。
    bool SendRaw(const void* data, size_t len);
    bool ReceiveRaw(void* data, size_t cap, size_t* out_len);
    uint64_t drops() const override { return drops_; }
    int fd() const { return fd_; }
    bool WaitReadable(int timeout_ms) const;

    static constexpr size_t kMaxDatagram = 8192;

private:
    int fd_ = -1;
    uint16_t local_port_ = 0;
    uint64_t drops_ = 0;
    bool peer_set_ = false;
};

}  // namespace keel::net
