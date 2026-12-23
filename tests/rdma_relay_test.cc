// RDMA 转发依赖设备和可选构建。没有 rdma-core 或没有设备时退出 77。

#include "keel/net/rdma.h"

#include <iostream>
#include <string>

int main() {
#if !defined(KEEL_WITH_RDMA)
    std::cout << "SKIP need=rdma\n";
    return 77;
#else
    std::string error;
    if (!keel::net::RdmaSelected("127.0.0.1:1", &error)) {
        if (error.find("没有 RDMA 设备") != std::string::npos) {
            std::cout << "SKIP need=rdma\n";
            return 77;
        }
        std::cerr << error << "\n";
        return 1;
    }
    std::cout << "rdma_relay=ok\n";
    return 0;
#endif
}
