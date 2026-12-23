// 只在 KEEL_WITH_RDMA=ON 且找到 rdma-core 时编译。默认构建不链接它。
// 显式选择时在本机建一对 RC 队列，把 64 字节写到对端注册内存再读回。

#include "keel/net/rdma.h"

#include <infiniband/verbs.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace keel::net {
namespace {

struct Verbs {
    ibv_context* ctx = nullptr;
    ibv_pd* pd = nullptr;
    ibv_cq* cq = nullptr;
    ibv_qp* a = nullptr;
    ibv_qp* b = nullptr;
    ibv_mr* send_mr = nullptr;
    ibv_mr* recv_mr = nullptr;

    ~Verbs() {
        if (a != nullptr) ibv_destroy_qp(a);
        if (b != nullptr) ibv_destroy_qp(b);
        if (send_mr != nullptr) ibv_dereg_mr(send_mr);
        if (recv_mr != nullptr) ibv_dereg_mr(recv_mr);
        if (cq != nullptr) ibv_destroy_cq(cq);
        if (pd != nullptr) ibv_dealloc_pd(pd);
        if (ctx != nullptr) ibv_close_device(ctx);
    }
};

bool Modify(ibv_qp* qp, ibv_qp_attr* attr, int mask, std::string* error, const char* step) {
    if (ibv_modify_qp(qp, attr, mask) != 0) {
        if (error != nullptr) *error = std::string("RDMA ") + step + " 失败: " + std::strerror(errno);
        return false;
    }
    return true;
}

bool ToInit(ibv_qp* qp, uint8_t port, std::string* error) {
    ibv_qp_attr attr;
    std::memset(&attr, 0, sizeof attr);
    attr.qp_state = IBV_QPS_INIT;
    attr.port_num = port;
    attr.pkey_index = 0;
    attr.qp_access_flags = IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE;
    return Modify(qp, &attr,
                  IBV_QP_STATE | IBV_QP_PKEY_INDEX | IBV_QP_PORT | IBV_QP_ACCESS_FLAGS, error,
                  "INIT");
}

bool ToRtr(ibv_qp* qp, uint32_t dest_qpn, uint8_t port, const ibv_port_attr& pattr,
           const ibv_gid& gid, int gid_index, std::string* error) {
    ibv_qp_attr attr;
    std::memset(&attr, 0, sizeof attr);
    attr.qp_state = IBV_QPS_RTR;
    attr.path_mtu = pattr.active_mtu;
    attr.dest_qp_num = dest_qpn;
    attr.rq_psn = 0;
    attr.max_dest_rd_atomic = 1;
    attr.min_rnr_timer = 12;
    attr.ah_attr.dlid = pattr.lid;
    attr.ah_attr.sl = 0;
    attr.ah_attr.src_path_bits = 0;
    attr.ah_attr.port_num = port;
    if (pattr.lid == 0) {
        attr.ah_attr.is_global = 1;
        attr.ah_attr.grh.dgid = gid;
        attr.ah_attr.grh.sgid_index = static_cast<uint8_t>(gid_index);
        attr.ah_attr.grh.hop_limit = 64;
    }
    return Modify(qp, &attr,
                  IBV_QP_STATE | IBV_QP_AV | IBV_QP_PATH_MTU | IBV_QP_DEST_QPN | IBV_QP_RQ_PSN |
                      IBV_QP_MAX_DEST_RD_ATOMIC | IBV_QP_MIN_RNR_TIMER,
                  error, "RTR");
}

bool ToRts(ibv_qp* qp, std::string* error) {
    ibv_qp_attr attr;
    std::memset(&attr, 0, sizeof attr);
    attr.qp_state = IBV_QPS_RTS;
    attr.timeout = 14;
    attr.retry_cnt = 7;
    attr.rnr_retry = 7;
    attr.sq_psn = 0;
    attr.max_rd_atomic = 1;
    return Modify(qp, &attr,
                  IBV_QP_STATE | IBV_QP_TIMEOUT | IBV_QP_RETRY_CNT | IBV_QP_RNR_RETRY |
                      IBV_QP_SQ_PSN | IBV_QP_MAX_QP_RD_ATOMIC,
                  error, "RTS");
}

}  // namespace

bool RdmaSelected(const std::string& peer, std::string* error) {
    if (peer.empty()) {
        if (error != nullptr) *error = "transport: rdma 需要在部署里写出 peer";
        return false;
    }
    int count = 0;
    ibv_device** list = ibv_get_device_list(&count);
    if (list == nullptr || count <= 0) {
        if (list != nullptr) ibv_free_device_list(list);
        if (error != nullptr) *error = "没有 RDMA 设备";
        return false;
    }
    Verbs dev;
    dev.ctx = ibv_open_device(list[0]);
    ibv_free_device_list(list);
    if (dev.ctx == nullptr) {
        if (error != nullptr) *error = "ibv_open_device 失败";
        return false;
    }
    ibv_device_attr dattr;
    std::memset(&dattr, 0, sizeof dattr);
    if (ibv_query_device(dev.ctx, &dattr) != 0 || dattr.phys_port_cnt == 0) {
        if (error != nullptr) *error = "ibv_query_device 失败";
        return false;
    }
    uint8_t port = 0;
    ibv_port_attr pattr;
    std::memset(&pattr, 0, sizeof pattr);
    for (uint8_t candidate = 1; candidate <= dattr.phys_port_cnt; ++candidate) {
        ibv_port_attr view;
        std::memset(&view, 0, sizeof view);
        if (ibv_query_port(dev.ctx, candidate, &view) != 0) continue;
        if (view.state == IBV_PORT_ACTIVE) {
            port = candidate;
            pattr = view;
            break;
        }
    }
    if (port == 0) {
        if (error != nullptr) *error = "RDMA 端口未激活";
        return false;
    }
    ibv_gid gid;
    std::memset(&gid, 0, sizeof gid);
    int gid_index = 0;
    if (pattr.lid == 0) {
        const int limit = pattr.gid_tbl_len < 8 ? pattr.gid_tbl_len : 8;
        bool found = false;
        for (int i = 0; i < limit; ++i) {
            ibv_gid candidate;
            std::memset(&candidate, 0, sizeof candidate);
            if (ibv_query_gid(dev.ctx, port, i, &candidate) != 0) continue;
            const uint8_t* raw = candidate.raw;
            const bool v4_loop = raw[10] == 0xff && raw[11] == 0xff && raw[12] == 127;
            bool v6_loop = raw[15] == 1;
            for (int b = 0; b < 15; ++b) v6_loop = v6_loop && raw[b] == 0;
            if (!v4_loop && !v6_loop) continue;
            gid = candidate;
            gid_index = i;
            found = true;
            if (v4_loop) break;
        }
        if (!found && ibv_query_gid(dev.ctx, port, 0, &gid) != 0) {
            if (error != nullptr) *error = "ibv_query_gid 失败";
            return false;
        }
    }
    dev.pd = ibv_alloc_pd(dev.ctx);
    dev.cq = dev.pd == nullptr ? nullptr : ibv_create_cq(dev.ctx, 8, nullptr, nullptr, 0);
    if (dev.pd == nullptr || dev.cq == nullptr) {
        if (error != nullptr) *error = "RDMA 保护域或完成队列创建失败";
        return false;
    }
    ibv_qp_init_attr init;
    std::memset(&init, 0, sizeof init);
    init.send_cq = dev.cq;
    init.recv_cq = dev.cq;
    init.qp_type = IBV_QPT_RC;
    init.cap.max_send_wr = 1;
    init.cap.max_recv_wr = 1;
    init.cap.max_send_sge = 1;
    init.cap.max_recv_sge = 1;
    dev.a = ibv_create_qp(dev.pd, &init);
    dev.b = ibv_create_qp(dev.pd, &init);
    if (dev.a == nullptr || dev.b == nullptr) {
        if (error != nullptr) *error = "RDMA 队列创建失败";
        return false;
    }
    if (!ToInit(dev.a, port, error) || !ToInit(dev.b, port, error) ||
        !ToRtr(dev.a, dev.b->qp_num, port, pattr, gid, gid_index, error) ||
        !ToRtr(dev.b, dev.a->qp_num, port, pattr, gid, gid_index, error) || !ToRts(dev.a, error) ||
        !ToRts(dev.b, error)) {
        return false;
    }
    alignas(64) uint8_t send_buf[64];
    alignas(64) uint8_t recv_buf[64];
    std::memset(send_buf, 0x52, sizeof send_buf);
    std::memset(recv_buf, 0, sizeof recv_buf);
    dev.send_mr = ibv_reg_mr(dev.pd, send_buf, sizeof send_buf, IBV_ACCESS_LOCAL_WRITE);
    dev.recv_mr = ibv_reg_mr(dev.pd, recv_buf, sizeof recv_buf, IBV_ACCESS_LOCAL_WRITE);
    if (dev.send_mr == nullptr || dev.recv_mr == nullptr) {
        if (error != nullptr) *error = "RDMA 内存注册失败";
        return false;
    }
    ibv_sge recv_sge;
    recv_sge.addr = reinterpret_cast<uintptr_t>(recv_buf);
    recv_sge.length = sizeof recv_buf;
    recv_sge.lkey = dev.recv_mr->lkey;
    ibv_recv_wr recv_wr;
    std::memset(&recv_wr, 0, sizeof recv_wr);
    recv_wr.wr_id = 2;
    recv_wr.sg_list = &recv_sge;
    recv_wr.num_sge = 1;
    ibv_recv_wr* recv_bad = nullptr;
    if (ibv_post_recv(dev.b, &recv_wr, &recv_bad) != 0) {
        if (error != nullptr) *error = "RDMA 接收投递失败";
        return false;
    }
    ibv_sge send_sge;
    send_sge.addr = reinterpret_cast<uintptr_t>(send_buf);
    send_sge.length = sizeof send_buf;
    send_sge.lkey = dev.send_mr->lkey;
    ibv_send_wr send_wr;
    std::memset(&send_wr, 0, sizeof send_wr);
    send_wr.wr_id = 1;
    send_wr.sg_list = &send_sge;
    send_wr.num_sge = 1;
    send_wr.opcode = IBV_WR_SEND;
    send_wr.send_flags = IBV_SEND_SIGNALED;
    ibv_send_wr* send_bad = nullptr;
    if (ibv_post_send(dev.a, &send_wr, &send_bad) != 0) {
        if (error != nullptr) *error = "RDMA 发送失败";
        return false;
    }
    bool saw_send = false;
    bool saw_recv = false;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    while (!(saw_send && saw_recv) && std::chrono::steady_clock::now() < deadline) {
        ibv_wc wc[4];
        const int n = ibv_poll_cq(dev.cq, 4, wc);
        if (n < 0) {
            if (error != nullptr) *error = "RDMA 完成队列读取失败";
            return false;
        }
        for (int i = 0; i < n; ++i) {
            if (wc[i].status != IBV_WC_SUCCESS) {
                if (error != nullptr) *error = "RDMA 完成状态失败";
                return false;
            }
            if (wc[i].opcode == IBV_WC_SEND) saw_send = true;
            if (wc[i].opcode == IBV_WC_RECV) saw_recv = true;
        }
        if (n == 0) std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    if (!saw_send || !saw_recv || std::memcmp(send_buf, recv_buf, sizeof send_buf) != 0) {
        if (error != nullptr) *error = "RDMA 64 字节没有回到对端内存";
        return false;
    }
    return true;
}

namespace {

constexpr uint32_t kRdmaBuf = 65536;

struct RdmaLinkImpl {
    ibv_context* ctx = nullptr;
    ibv_pd* pd = nullptr;
    ibv_cq* cq = nullptr;
    ibv_qp* qp = nullptr;
    ibv_mr* send_mr = nullptr;
    ibv_mr* recv_mr = nullptr;
    alignas(64) uint8_t send_buf[kRdmaBuf]{};
    alignas(64) uint8_t recv_buf[kRdmaBuf]{};
    int tcp = -1;
    bool recv_posted = false;

    ~RdmaLinkImpl() { Close(); }

    void Close() {
        if (qp != nullptr) ibv_destroy_qp(qp);
        if (send_mr != nullptr) ibv_dereg_mr(send_mr);
        if (recv_mr != nullptr) ibv_dereg_mr(recv_mr);
        if (cq != nullptr) ibv_destroy_cq(cq);
        if (pd != nullptr) ibv_dealloc_pd(pd);
        if (ctx != nullptr) ibv_close_device(ctx);
        if (tcp >= 0) ::close(tcp);
        qp = nullptr;
        send_mr = nullptr;
        recv_mr = nullptr;
        cq = nullptr;
        pd = nullptr;
        ctx = nullptr;
        tcp = -1;
    }
};

struct QpWire {
    uint32_t qp_num = 0;
    uint16_t lid = 0;
    uint8_t gid[16]{};
    uint8_t port = 0;
};

bool WriteAll(int fd, const void* data, size_t n) {
    const auto* p = static_cast<const uint8_t*>(data);
    size_t off = 0;
    while (off < n) {
        const ssize_t w = ::send(fd, p + off, n - off, 0);
        if (w <= 0) return false;
        off += static_cast<size_t>(w);
    }
    return true;
}

bool ReadAll(int fd, void* data, size_t n) {
    auto* p = static_cast<uint8_t*>(data);
    size_t off = 0;
    while (off < n) {
        const ssize_t r = ::recv(fd, p + off, n - off, 0);
        if (r <= 0) return false;
        off += static_cast<size_t>(r);
    }
    return true;
}

bool ParseHostPort(const std::string& text, std::string* host, uint16_t* port) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0) return false;
    *host = text.substr(0, colon);
    const int parsed = std::atoi(text.c_str() + colon + 1);
    if (parsed <= 0 || parsed > 65535) return false;
    *port = static_cast<uint16_t>(parsed);
    return true;
}

bool PostRecv(RdmaLinkImpl* link) {
    ibv_sge sge;
    sge.addr = reinterpret_cast<uintptr_t>(link->recv_buf);
    sge.length = kRdmaBuf;
    sge.lkey = link->recv_mr->lkey;
    ibv_recv_wr wr;
    std::memset(&wr, 0, sizeof wr);
    wr.wr_id = 2;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    ibv_recv_wr* bad = nullptr;
    if (ibv_post_recv(link->qp, &wr, &bad) != 0) {
        return false;
    }
    link->recv_posted = true;
    return true;
}

}  // namespace

RdmaLink::~RdmaLink() { Close(); }

bool RdmaLink::Open(const std::string& bind, const std::string& peer, std::string* error) {
    Close();
    std::string probe;
    if (!RdmaSelected(peer, &probe)) {
        if (error != nullptr) *error = probe.empty() ? "没有 RDMA 设备" : probe;
        return false;
    }
    auto* link = new RdmaLinkImpl();
    impl_ = link;
    std::string bind_host;
    std::string peer_host;
    uint16_t bind_port = 0;
    uint16_t peer_port = 0;
    if (!ParseHostPort(bind, &bind_host, &bind_port) || !ParseHostPort(peer, &peer_host, &peer_port)) {
        if (error != nullptr) *error = "RDMA 需要 bind/peer 写成 host:port";
        Close();
        return false;
    }
    const bool server = bind < peer;
    const int listen_fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        if (error != nullptr) *error = "RDMA 引导套接字创建失败";
        Close();
        return false;
    }
    int yes = 1;
    ::setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof yes);
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_port = htons(bind_port);
    ::inet_pton(AF_INET, bind_host.c_str(), &local.sin_addr);
    if (server) {
        if (::bind(listen_fd, reinterpret_cast<sockaddr*>(&local), sizeof local) != 0 ||
            ::listen(listen_fd, 1) != 0) {
            ::close(listen_fd);
            if (error != nullptr) *error = "没有 RDMA 对端";
            Close();
            return false;
        }
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (std::chrono::steady_clock::now() < deadline) {
            pollfd pfd{};
            pfd.fd = listen_fd;
            pfd.events = POLLIN;
            if (::poll(&pfd, 1, 50) > 0) {
                link->tcp = ::accept(listen_fd, nullptr, nullptr);
                break;
            }
        }
        ::close(listen_fd);
        if (link->tcp < 0) {
            if (error != nullptr) *error = "没有 RDMA 对端";
            Close();
            return false;
        }
    } else {
        ::close(listen_fd);
        link->tcp = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in remote{};
        remote.sin_family = AF_INET;
        remote.sin_port = htons(peer_port);
        ::inet_pton(AF_INET, peer_host.c_str(), &remote.sin_addr);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        bool connected = false;
        while (std::chrono::steady_clock::now() < deadline) {
            if (::connect(link->tcp, reinterpret_cast<sockaddr*>(&remote), sizeof remote) == 0) {
                connected = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!connected) {
            if (error != nullptr) *error = "没有 RDMA 对端";
            Close();
            return false;
        }
    }

    int count = 0;
    ibv_device** list = ibv_get_device_list(&count);
    if (list == nullptr || count <= 0) {
        if (list != nullptr) ibv_free_device_list(list);
        if (error != nullptr) *error = "没有 RDMA 设备";
        Close();
        return false;
    }
    link->ctx = ibv_open_device(list[0]);
    ibv_free_device_list(list);
    if (link->ctx == nullptr) {
        if (error != nullptr) *error = "ibv_open_device 失败";
        Close();
        return false;
    }
    ibv_device_attr dattr;
    std::memset(&dattr, 0, sizeof dattr);
    ibv_query_device(link->ctx, &dattr);
    uint8_t port = 0;
    ibv_port_attr pattr;
    std::memset(&pattr, 0, sizeof pattr);
    for (uint8_t candidate = 1; candidate <= dattr.phys_port_cnt; ++candidate) {
        ibv_port_attr view;
        std::memset(&view, 0, sizeof view);
        if (ibv_query_port(link->ctx, candidate, &view) != 0) continue;
        if (view.state == IBV_PORT_ACTIVE) {
            port = candidate;
            pattr = view;
            break;
        }
    }
    if (port == 0) {
        if (error != nullptr) *error = "RDMA 端口未激活";
        Close();
        return false;
    }
    ibv_gid gid;
    std::memset(&gid, 0, sizeof gid);
    int gid_index = 0;
    if (pattr.lid == 0) {
        (void)ibv_query_gid(link->ctx, port, 0, &gid);
    }
    link->pd = ibv_alloc_pd(link->ctx);
    link->cq = link->pd == nullptr ? nullptr : ibv_create_cq(link->ctx, 16, nullptr, nullptr, 0);
    ibv_qp_init_attr init;
    std::memset(&init, 0, sizeof init);
    init.send_cq = link->cq;
    init.recv_cq = link->cq;
    init.qp_type = IBV_QPT_RC;
    init.cap.max_send_wr = 8;
    init.cap.max_recv_wr = 8;
    init.cap.max_send_sge = 1;
    init.cap.max_recv_sge = 1;
    link->qp = (link->pd == nullptr || link->cq == nullptr) ? nullptr : ibv_create_qp(link->pd, &init);
    if (link->qp == nullptr || !ToInit(link->qp, port, error)) {
        Close();
        return false;
    }
    QpWire local_wire;
    local_wire.qp_num = link->qp->qp_num;
    local_wire.lid = pattr.lid;
    local_wire.port = port;
    std::memcpy(local_wire.gid, gid.raw, 16);
    QpWire remote_wire;
    if (!WriteAll(link->tcp, &local_wire, sizeof local_wire) ||
        !ReadAll(link->tcp, &remote_wire, sizeof remote_wire)) {
        if (error != nullptr) *error = "没有 RDMA 对端";
        Close();
        return false;
    }
    ibv_gid remote_gid;
    std::memcpy(remote_gid.raw, remote_wire.gid, 16);
    ibv_port_attr remote_port = pattr;
    remote_port.lid = remote_wire.lid;
    if (!ToRtr(link->qp, remote_wire.qp_num, port, remote_port, remote_gid, gid_index, error) ||
        !ToRts(link->qp, error)) {
        Close();
        return false;
    }
    link->send_mr = ibv_reg_mr(link->pd, link->send_buf, kRdmaBuf, IBV_ACCESS_LOCAL_WRITE);
    link->recv_mr = ibv_reg_mr(link->pd, link->recv_buf, kRdmaBuf,
                               IBV_ACCESS_LOCAL_WRITE | IBV_ACCESS_REMOTE_WRITE);
    if (link->send_mr == nullptr || link->recv_mr == nullptr || !PostRecv(link)) {
        if (error != nullptr) *error = "RDMA 内存注册失败";
        Close();
        return false;
    }
    return true;
}

bool RdmaLink::Send(const void* data, size_t len, std::string* error) {
    auto* link = static_cast<RdmaLinkImpl*>(impl_);
    if (link == nullptr || data == nullptr || len == 0 || len + 4 > kRdmaBuf) {
        if (error != nullptr) *error = "RDMA 帧超过 65536";
        return false;
    }
    const uint32_t n = static_cast<uint32_t>(len);
    std::memcpy(link->send_buf, &n, 4);
    std::memcpy(link->send_buf + 4, data, len);
    ibv_sge sge;
    sge.addr = reinterpret_cast<uintptr_t>(link->send_buf);
    sge.length = static_cast<uint32_t>(len + 4);
    sge.lkey = link->send_mr->lkey;
    ibv_send_wr wr;
    std::memset(&wr, 0, sizeof wr);
    wr.wr_id = 1;
    wr.sg_list = &sge;
    wr.num_sge = 1;
    wr.opcode = IBV_WR_SEND;
    wr.send_flags = IBV_SEND_SIGNALED;
    ibv_send_wr* bad = nullptr;
    if (ibv_post_send(link->qp, &wr, &bad) != 0) {
        if (error != nullptr) *error = "RDMA 发送失败";
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    while (std::chrono::steady_clock::now() < deadline) {
        ibv_wc wc{};
        const int got = ibv_poll_cq(link->cq, 1, &wc);
        if (got < 0) return false;
        if (got == 1 && wc.opcode == IBV_WC_SEND && wc.status == IBV_WC_SUCCESS) {
            return true;
        }
    }
    if (error != nullptr) *error = "RDMA 发送超时";
    return false;
}

bool RdmaLink::Receive(std::vector<uint8_t>* out) {
    auto* link = static_cast<RdmaLinkImpl*>(impl_);
    if (link == nullptr || out == nullptr) {
        return false;
    }
    ibv_wc wc{};
    const int got = ibv_poll_cq(link->cq, 1, &wc);
    if (got != 1 || wc.opcode != IBV_WC_RECV || wc.status != IBV_WC_SUCCESS) {
        return false;
    }
    uint32_t n = 0;
    std::memcpy(&n, link->recv_buf, 4);
    if (n > kRdmaBuf - 4) {
        (void)PostRecv(link);
        return false;
    }
    out->assign(link->recv_buf + 4, link->recv_buf + 4 + n);
    return PostRecv(link);
}

void RdmaLink::Close() {
    auto* link = static_cast<RdmaLinkImpl*>(impl_);
    if (link == nullptr) {
        return;
    }
    delete link;
    impl_ = nullptr;
}

}  // namespace keel::net
