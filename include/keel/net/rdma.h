#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace keel::net {

#if defined(KEEL_WITH_RDMA)
/// 部署显式选择 RDMA 时才调用。默认 transport 不会进这里。
bool RdmaSelected(const std::string& peer, std::string* error);

class RdmaLink {
public:
    RdmaLink() = default;
    ~RdmaLink();
    RdmaLink(const RdmaLink&) = delete;
    RdmaLink& operator=(const RdmaLink&) = delete;

    bool Open(const std::string& bind, const std::string& peer, std::string* error);
    bool Send(const void* data, size_t len, std::string* error);
    bool Receive(std::vector<uint8_t>* out);
    void Close();

private:
    void* impl_ = nullptr;
};
#endif

}  // namespace keel::net
