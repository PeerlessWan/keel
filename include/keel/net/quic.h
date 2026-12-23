#pragma once

#include "keel/deployment.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace keel::net {

#if defined(KEEL_WITH_NGTCP2)
/// latest 用 DATAGRAM，queue 每个通道一条双向流。只在跨机构建里链接。
bool QuicExchange(const deploy::GraphSpec& graph, std::string* error);

class QuicLink {
public:
    QuicLink() = default;
    ~QuicLink();
    QuicLink(const QuicLink&) = delete;
    QuicLink& operator=(const QuicLink&) = delete;

    bool Open(const std::string& bind, const std::string& peer, std::string* error);
    bool Send(const void* data, size_t len, bool datagram, std::string* error);
    bool Receive(std::vector<uint8_t>* out);
    void Close();

private:
    void* impl_ = nullptr;
};
#endif

}  // namespace keel::net
