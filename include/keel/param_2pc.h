// 同机参数两阶段提交。各进程先经 service.h 校验，全部通过才提交；
// 任一方拒绝或超时则全部回到提交前的值。不做多机共识。

#pragma once

#include "keel/param.h"
#include "keel/service.h"
#include "keel/status.h"

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace keel {

inline bool ParamWriteAllowed(const ParamSet& set, const std::string& key, double value) {
    const ParamSet::ParamAttr* attr = set.FindAttr(key);
    if (attr == nullptr || attr->read_only) {
        return false;
    }
    if (value < attr->min_value || value > attr->max_value) {
        return false;
    }
    return set.Contains(key);
}

using ParamClock = uint64_t (*)();

inline bool RestoreParam(ParamSet& set, const std::string& key, double previous) {
    auto tx = set.Begin();
    tx.Set(key, previous);
    return tx.Commit();
}

/// now_ns 在准备阶段看一次。clock 非空时，提交前再看一次；超时则一个都不改。
inline Status CommitParams(const std::vector<ParamSet*>& sets, const std::string& key, double value,
                           uint64_t deadline_ns, uint64_t now_ns, ParamClock clock = nullptr) {
    if (sets.empty() || key.empty()) {
        return Status::kInvalid;
    }
    if (deadline_ns != 0 && now_ns > deadline_ns) {
        return Status::kTimeout;
    }
    for (ParamSet* set : sets) {
        if (set == nullptr || !ParamWriteAllowed(*set, key, value)) {
            return Status::kRejected;
        }
    }
    const uint64_t second = clock != nullptr ? clock() : now_ns;
    if (deadline_ns != 0 && second > deadline_ns) {
        return Status::kTimeout;
    }
    struct Saved {
        ParamSet* set = nullptr;
        double previous = 0;
    };
    std::vector<Saved> committed;
    committed.reserve(sets.size());
    for (ParamSet* set : sets) {
        const double previous = set->Get(key, 0.0);
        auto tx = set->Begin();
        tx.Set(key, value);
        if (!tx.Commit()) {
            for (const Saved& saved : committed) {
                RestoreParam(*saved.set, key, saved.previous);
            }
            return Status::kRejected;
        }
        committed.push_back(Saved{set, previous});
    }
    return Status::kOk;
}

enum class Param2pcPhase : uint8_t { kPrepare = 1, kCommit = 2, kAbort = 3 };

/// 一个进程上的参数参与者。Prepare 只记下意图，Commit 才发布，Abort 恢复旧值。
struct Param2pcParticipant {
    ParamSet* set = nullptr;
    bool prepared = false;
    bool committed = false;
    std::string key;
    double value = 0;
    double previous = 0;
};

inline bool EncodeParam2pc(std::vector<uint8_t>* out, Param2pcPhase phase, const std::string& key,
                           double value) {
    if (out == nullptr || key.empty() || key.size() > 256) {
        return false;
    }
    out->assign(1 + 2 + key.size() + 8, 0);
    (*out)[0] = static_cast<uint8_t>(phase);
    (*out)[1] = static_cast<uint8_t>(key.size());
    (*out)[2] = static_cast<uint8_t>(key.size() >> 8);
    std::memcpy(out->data() + 3, key.data(), key.size());
    std::memcpy(out->data() + 3 + key.size(), &value, sizeof value);
    return true;
}

inline size_t ServeParam2pc(Param2pcParticipant* part, const void* req, size_t n, void* out,
                            size_t cap) {
    if (out == nullptr || cap < 1) {
        return 0;
    }
    uint8_t* dst = static_cast<uint8_t*>(out);
    auto finish = [&](Status status) {
        dst[0] = static_cast<uint8_t>(status);
        return size_t{1};
    };
    if (part == nullptr || part->set == nullptr || req == nullptr || n < 1 + 2 + 8) {
        return finish(Status::kInvalid);
    }
    const auto* bytes = static_cast<const uint8_t*>(req);
    const auto phase = static_cast<Param2pcPhase>(bytes[0]);
    const uint16_t key_len = static_cast<uint16_t>(bytes[1] | (bytes[2] << 8));
    if (key_len == 0 || n < static_cast<size_t>(3 + key_len + 8)) {
        return finish(Status::kInvalid);
    }
    const std::string key(reinterpret_cast<const char*>(bytes + 3), key_len);
    double value = 0;
    std::memcpy(&value, bytes + 3 + key_len, sizeof value);
    if (phase == Param2pcPhase::kPrepare) {
        if (!ParamWriteAllowed(*part->set, key, value)) {
            part->prepared = false;
            return finish(Status::kRejected);
        }
        part->key = key;
        part->value = value;
        part->previous = part->set->Get(key, 0.0);
        part->prepared = true;
        part->committed = false;
        return finish(Status::kOk);
    }
    if (phase == Param2pcPhase::kAbort) {
        if (part->committed) {
            RestoreParam(*part->set, part->key, part->previous);
        }
        part->prepared = false;
        part->committed = false;
        return finish(Status::kOk);
    }
    if (phase != Param2pcPhase::kCommit || !part->prepared || part->key != key) {
        return finish(Status::kRejected);
    }
    auto tx = part->set->Begin();
    tx.Set(part->key, part->value);
    if (!tx.Commit()) {
        part->prepared = false;
        return finish(Status::kRejected);
    }
    part->committed = true;
    part->prepared = false;
    return finish(Status::kOk);
}

/// 经 ServiceClient::Call 做准备、提交。失败时对已经准备或已经提交的对端发 Abort。
inline Status CommitParamsRemote(const std::vector<ServiceClient*>& clients, const std::string& key,
                                 double value, uint64_t deadline_ns, uint64_t now_ns) {
    if (clients.empty() || key.empty()) {
        return Status::kInvalid;
    }
    if (deadline_ns != 0 && now_ns > deadline_ns) {
        return Status::kTimeout;
    }
    const uint64_t timeout_ns = deadline_ns == 0 ? 200000000ull : deadline_ns;
    auto exchange = [&](Param2pcPhase phase, ServiceClient& client, Status* status) {
        std::vector<uint8_t> req;
        if (!EncodeParam2pc(&req, phase, key, value)) {
            *status = Status::kInvalid;
            return false;
        }
        uint8_t resp = 0xFF;
        const int n = client.Call(req.data(), req.size(), &resp, 1, timeout_ns);
        if (n <= 0) {
            *status = Status::kTimeout;
            return false;
        }
        *status = static_cast<Status>(resp);
        return *status == Status::kOk;
    };
    std::vector<ServiceClient*> prepared;
    for (ServiceClient* client : clients) {
        if (client == nullptr || !client->valid()) {
            return Status::kInvalid;
        }
        Status status = Status::kInvalid;
        if (!exchange(Param2pcPhase::kPrepare, *client, &status)) {
            for (ServiceClient* done : prepared) {
                Status ignored = Status::kOk;
                exchange(Param2pcPhase::kAbort, *done, &ignored);
            }
            return status;
        }
        prepared.push_back(client);
    }
    std::vector<ServiceClient*> committed;
    for (ServiceClient* client : prepared) {
        Status status = Status::kInvalid;
        if (!exchange(Param2pcPhase::kCommit, *client, &status)) {
            for (ServiceClient* done : committed) {
                Status ignored = Status::kOk;
                exchange(Param2pcPhase::kAbort, *done, &ignored);
            }
            for (ServiceClient* pending : prepared) {
                Status ignored = Status::kOk;
                exchange(Param2pcPhase::kAbort, *pending, &ignored);
            }
            return status;
        }
        committed.push_back(client);
    }
    return Status::kOk;
}

}  // namespace keel
