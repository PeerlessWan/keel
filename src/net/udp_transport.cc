#include "keel/net/udp.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

namespace keel::net {
namespace {

bool ParseHost(const std::string& host, uint16_t port, sockaddr_in* out, std::string* error) {
    std::memset(out, 0, sizeof(*out));
    out->sin_family = AF_INET;
    out->sin_port = htons(port);
    if (::inet_pton(AF_INET, host.c_str(), &out->sin_addr) != 1) {
        if (error != nullptr) {
            *error = "UDP 地址不是 IPv4：" + host;
        }
        return false;
    }
    return true;
}

}  // namespace

UdpTransport::~UdpTransport() {
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
}

bool UdpTransport::Bind(const std::string& host, uint16_t port, std::string* error) {
    if (fd_ >= 0) {
        ::close(fd_);
    }
    fd_ = ::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        if (error != nullptr) {
            *error = "socket() 失败";
        }
        return false;
    }
    sockaddr_in addr{};
    if (!ParseHost(host, port, &addr, error)) {
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    if (::bind(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        if (error != nullptr) {
            *error = std::string("bind() 失败: ") + std::strerror(errno);
        }
        ::close(fd_);
        fd_ = -1;
        return false;
    }
    sockaddr_in bound{};
    socklen_t len = sizeof bound;
    if (::getsockname(fd_, reinterpret_cast<sockaddr*>(&bound), &len) == 0) {
        local_port_ = ntohs(bound.sin_port);
    }
    return true;
}

bool UdpTransport::Connect(const std::string& host, uint16_t port, std::string* error) {
    if (fd_ < 0) {
        if (error != nullptr) {
            *error = "还没有 Bind";
        }
        return false;
    }
    sockaddr_in addr{};
    if (!ParseHost(host, port, &addr, error)) {
        return false;
    }
    if (::connect(fd_, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
        if (error != nullptr) {
            *error = std::string("connect() 失败: ") + std::strerror(errno);
        }
        return false;
    }
    peer_set_ = true;
    return true;
}

bool UdpTransport::Send(const void* data, size_t len) {
    if (fd_ < 0 || !peer_set_ || (data == nullptr && len != 0) || len > kMaxDatagram) {
        ++drops_;
        return false;
    }
    uint8_t frame[4 + kMaxDatagram];
    const uint32_t n = static_cast<uint32_t>(len);
    std::memcpy(frame, &n, 4);
    if (len != 0) {
        std::memcpy(frame + 4, data, len);
    }
    const ssize_t sent = ::send(fd_, frame, 4 + len, MSG_DONTWAIT);
    if (sent < 0) {
        ++drops_;
        return false;
    }
    return static_cast<size_t>(sent) == 4 + len;
}

bool UdpTransport::SendRaw(const void* data, size_t len) {
    if (fd_ < 0 || !peer_set_ || (data == nullptr && len != 0) || len > kMaxDatagram) {
        ++drops_;
        return false;
    }
    const ssize_t sent = ::send(fd_, data, len, MSG_DONTWAIT);
    if (sent < 0) {
        ++drops_;
        return false;
    }
    return static_cast<size_t>(sent) == len;
}

bool UdpTransport::ReceiveRaw(void* data, size_t cap, size_t* out_len) {
    if (out_len != nullptr) {
        *out_len = 0;
    }
    if (fd_ < 0 || data == nullptr) {
        return false;
    }
    const ssize_t n = ::recv(fd_, data, cap, MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return false;
        }
        ++drops_;
        return false;
    }
    if (out_len != nullptr) {
        *out_len = static_cast<size_t>(n);
    }
    return n > 0;
}

bool UdpTransport::Receive(void* data, size_t cap, size_t* out_len) {
    if (out_len != nullptr) {
        *out_len = 0;
    }
    if (fd_ < 0 || data == nullptr) {
        return false;
    }
    uint8_t frame[4 + kMaxDatagram];
    const ssize_t n = ::recv(fd_, frame, sizeof frame, MSG_DONTWAIT);
    if (n < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return false;
        }
        ++drops_;
        return false;
    }
    if (n < 4) {
        ++drops_;
        return false;
    }
    uint32_t len = 0;
    std::memcpy(&len, frame, 4);
    if (len > kMaxDatagram || static_cast<size_t>(n) < 4u + len || len > cap) {
        ++drops_;
        return false;
    }
    if (len != 0) {
        std::memcpy(data, frame + 4, len);
    }
    if (out_len != nullptr) {
        *out_len = len;
    }
    return true;
}

bool UdpTransport::WaitReadable(int timeout_ms) const {
    if (fd_ < 0) {
        return false;
    }
    pollfd pfd{};
    pfd.fd = fd_;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1, timeout_ms);
    return rc > 0 && (pfd.revents & POLLIN) != 0;
}

}  // namespace keel::net
