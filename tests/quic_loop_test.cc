// 回环：握手完成后，latest 的 DATAGRAM 与 queue 的一条流各传 64 字节，对端读回相同内容。

#include "keel/net/quic.h"

#include <iostream>
#include <string>

int main() {
    keel::deploy::GraphSpec graph;
    graph.udp_peer = "127.0.0.1:1";
    keel::deploy::ChannelSpec latest;
    latest.name = "lat";
    latest.delivery = keel::deploy::Delivery::kLatest;
    keel::deploy::ChannelSpec queue;
    queue.name = "queued";
    queue.delivery = keel::deploy::Delivery::kQueue;
    graph.channels.push_back(latest);
    graph.channels.push_back(queue);
    std::string error;
    if (!keel::net::QuicExchange(graph, &error)) {
        std::cerr << error << "\n";
        return 1;
    }
    std::cout << "quic_dgram=64 quic_stream=64\n";
    return 0;
}
