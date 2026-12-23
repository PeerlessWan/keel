// DDS Security 子集：RTPS SEC_PREFIX / SEC_BODY / SEC_POSTFIX + 预共享密钥。
// 不做完整 PKI。密钥不进 YAML。

#pragma once

#include "keel/e2e_auth.h"

#include <cstdint>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

namespace keel::net {

inline constexpr uint8_t kSmSecPrefix = 0x31;
inline constexpr uint8_t kSmSecBody = 0x30;
inline constexpr uint8_t kSmSecPostfix = 0x32;

inline bool WrapRtpsSecure(const uint8_t* plain, size_t n, const uint8_t* key, size_t key_len,
                           std::vector<uint8_t>* out) {
    if (plain == nullptr || out == nullptr || key == nullptr || key_len < 16) {
        return false;
    }
    const uint64_t tag = e2e::SipHash24(key, 16, plain, n);
    out->assign(4 + n + 8, 0);
    (*out)[0] = kSmSecPrefix;
    (*out)[1] = 0x01;
    (*out)[2] = static_cast<uint8_t>(n);
    (*out)[3] = static_cast<uint8_t>(n >> 8);
    std::memcpy(out->data() + 4, plain, n);
    std::memcpy(out->data() + 4 + n, &tag, 8);
    return true;
}

inline bool UnwrapRtpsSecure(const uint8_t* in, size_t n, const uint8_t* key, size_t key_len,
                             std::vector<uint8_t>* plain) {
    if (in == nullptr || plain == nullptr || key == nullptr || key_len < 16 || n < 12) {
        return false;
    }
    if (in[0] != kSmSecPrefix) {
        return false;
    }
    const size_t body = static_cast<size_t>(in[2] | (in[3] << 8));
    if (4 + body + 8 > n) {
        return false;
    }
    const uint64_t expect = e2e::SipHash24(key, 16, in + 4, body);
    uint64_t got = 0;
    std::memcpy(&got, in + 4 + body, 8);
    if (got != expect) {
        return false;
    }
    plain->assign(in + 4, in + 4 + body);
    return true;
}

/// 有证书文件才走 PKI 子集：用证书字节派生 16 B 钥。完整厂商 PKI 不在本轮。
inline bool LoadCertKey(const std::string& path, uint8_t* key, size_t key_len) {
    if (key == nullptr || key_len < 16 || path.empty()) {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (bytes.empty()) {
        return false;
    }
    const uint8_t salt[16] = {'k', 'e', 'e', 'l', '-', 'd', 'd', 's', '-', 'c', 'e', 'r', 't', 0, 0, 1};
    const uint64_t h0 = e2e::SipHash24(salt, 16, bytes.data(), bytes.size());
    const uint64_t h1 = e2e::SipHash24(salt, 16, &h0, sizeof h0);
    std::memcpy(key, &h0, 8);
    std::memcpy(key + 8, &h1, 8);
    return true;
}

inline bool MixPskAndCert(const uint8_t* psk, size_t psk_len, const uint8_t* cert_key,
                          uint8_t* out, size_t out_len) {
    if (psk == nullptr || cert_key == nullptr || out == nullptr || psk_len < 16 || out_len < 16) {
        return false;
    }
    for (size_t i = 0; i < 16; ++i) {
        out[i] = static_cast<uint8_t>(psk[i] ^ cert_key[i]);
    }
    return true;
}

}  // namespace keel::net
