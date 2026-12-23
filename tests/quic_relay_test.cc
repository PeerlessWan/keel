// QUIC 转发依赖可选构建。没有 ngtcp2、或对端握不上手时退出 77，不记功能失败。

#include "keel/net/quic.h"

#include <iostream>
#include <string>

int main() {
#if !defined(KEEL_WITH_NGTCP2)
    std::cout << "SKIP need=quic\n";
    return 77;
#else
    keel::deploy::GraphSpec graph;
    graph.udp_peer = "127.0.0.1:1";
    keel::deploy::ChannelSpec latest;
    latest.name = "lat";
    latest.delivery = keel::deploy::Delivery::kLatest;
    graph.channels.push_back(latest);
    std::string error;
    if (!keel::net::QuicExchange(graph, &error)) {
        if (error.find("没有 QUIC") != std::string::npos) {
            std::cout << "SKIP need=quic\n";
            return 77;
        }
        std::cerr << error << "\n";
        return 1;
    }
    std::cout << "quic_relay=ok\n";
    return 0;
#endif
}
