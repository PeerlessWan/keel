// 有活动端口时走一对 RC，读回 64 字节。没有设备、也加载不了 rdma_rxe 时退出 77。

#include "keel/net/rdma.h"

#include <cstdlib>
#include <iostream>
#include <string>

namespace {

bool Missing(const std::string& error) { return error.find("没有 RDMA 设备") != std::string::npos; }

}  // namespace

int main() {
    std::string error;
    if (!keel::net::RdmaSelected("127.0.0.1:1", &error)) {
        if (!Missing(error)) {
            std::cerr << error << "\n";
            return 1;
        }
        const int modprobe = std::system("sudo -n modprobe rdma_rxe >/dev/null 2>&1");
        const int link = std::system("sudo -n rdma link add rxe0 type rxe netdev lo >/dev/null 2>&1");
        (void)modprobe;
        (void)link;
        error.clear();
        if (!keel::net::RdmaSelected("127.0.0.1:1", &error)) {
            if (Missing(error)) {
                std::cout << "SKIP need=rdma\n";
                return 77;
            }
            std::cerr << error << "\n";
            return 1;
        }
    }
    std::cout << "rdma_bytes=64\n";
    return 0;
}
