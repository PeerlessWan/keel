// Keel 自包含 AEAD：ChaCha20-Poly1305（RFC 8439）。
//
// 核心库不链接 OpenSSL。通道 encrypt 与 UDP 中继共用这一份实现。
// 部署与 ChannelOptions 仍注入 16 B 密钥；本层把它扩展成 32 B ChaCha 密钥。
// 缺钥、校验失败一律失败，不回退明文。

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "keel/e2e_auth.h"

namespace keel {
namespace aead {

constexpr size_t kKeySize = 16;
constexpr size_t kNonceSize = 12;
constexpr size_t kTagSize = 16;
constexpr size_t kChaChaKeySize = 32;

namespace detail {

inline uint32_t Load32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void Store32(uint8_t* p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v);
    p[1] = static_cast<uint8_t>(v >> 8);
    p[2] = static_cast<uint8_t>(v >> 16);
    p[3] = static_cast<uint8_t>(v >> 24);
}

inline uint32_t Rotl32(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

inline void QuarterRound(uint32_t* s, int a, int b, int c, int d) {
    s[a] += s[b];
    s[d] ^= s[a];
    s[d] = Rotl32(s[d], 16);
    s[c] += s[d];
    s[b] ^= s[c];
    s[b] = Rotl32(s[b], 12);
    s[a] += s[b];
    s[d] ^= s[a];
    s[d] = Rotl32(s[d], 8);
    s[c] += s[d];
    s[b] ^= s[c];
    s[b] = Rotl32(s[b], 7);
}

inline void ChaCha20Block(const uint8_t key[kChaChaKeySize], uint32_t counter,
                          const uint8_t nonce[kNonceSize], uint8_t out[64]) {
    uint32_t state[16] = {
        0x61707865u, 0x3320646eu, 0x79622d32u, 0x6b206574u,
        Load32(key + 0),  Load32(key + 4),  Load32(key + 8),  Load32(key + 12),
        Load32(key + 16), Load32(key + 20), Load32(key + 24), Load32(key + 28),
        counter,          Load32(nonce + 0), Load32(nonce + 4), Load32(nonce + 8),
    };
    uint32_t working[16];
    std::memcpy(working, state, sizeof(working));
    for (int i = 0; i < 10; ++i) {
        QuarterRound(working, 0, 4, 8, 12);
        QuarterRound(working, 1, 5, 9, 13);
        QuarterRound(working, 2, 6, 10, 14);
        QuarterRound(working, 3, 7, 11, 15);
        QuarterRound(working, 0, 5, 10, 15);
        QuarterRound(working, 1, 6, 11, 12);
        QuarterRound(working, 2, 7, 8, 13);
        QuarterRound(working, 3, 4, 9, 14);
    }
    for (int i = 0; i < 16; ++i) {
        Store32(out + 4 * i, working[i] + state[i]);
    }
}

inline void ChaCha20Xor(const uint8_t key[kChaChaKeySize], uint32_t counter,
                        const uint8_t nonce[kNonceSize], const uint8_t* in, uint8_t* out,
                        size_t len) {
    uint8_t block[64];
    size_t off = 0;
    while (off < len) {
        ChaCha20Block(key, counter, nonce, block);
        const size_t n = (len - off) < 64 ? (len - off) : 64;
        for (size_t i = 0; i < n; ++i) {
            out[off + i] = static_cast<uint8_t>(in[off + i] ^ block[i]);
        }
        off += n;
        ++counter;
    }
}

inline uint64_t Load64(const uint8_t* p) {
    return static_cast<uint64_t>(Load32(p)) | (static_cast<uint64_t>(Load32(p + 4)) << 32);
}

inline void Store64(uint8_t* p, uint64_t v) {
    Store32(p, static_cast<uint32_t>(v));
    Store32(p + 4, static_cast<uint32_t>(v >> 32));
}

// Poly1305（RFC 8439 §2.5），64 位平台用 44 位肢体。
struct Poly1305 {
    uint64_t r[3]{};
    uint64_t h[3]{};
    uint64_t pad[2]{};
};

inline void Poly1305Init(Poly1305* st, const uint8_t key[32]) {
    const uint64_t t0 = Load64(key + 0);
    const uint64_t t1 = Load64(key + 8);
    st->r[0] = t0 & 0xffc0fffffffull;
    st->r[1] = ((t0 >> 44) | (t1 << 20)) & 0xfffffc0ffffull;
    st->r[2] = (t1 >> 24) & 0x00ffffffc0full;
    st->h[0] = st->h[1] = st->h[2] = 0;
    st->pad[0] = Load64(key + 16);
    st->pad[1] = Load64(key + 24);
}

inline void Poly1305Blocks(Poly1305* st, const uint8_t* m, size_t bytes, uint64_t hibit) {
    const uint64_t r0 = st->r[0], r1 = st->r[1], r2 = st->r[2];
    const uint64_t s1 = r1 * 20, s2 = r2 * 20;
    uint64_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2];
    while (bytes >= 16) {
        const uint64_t t0 = Load64(m + 0);
        const uint64_t t1 = Load64(m + 8);
        h0 += t0 & 0xfffffffffffull;
        h1 += ((t0 >> 44) | (t1 << 20)) & 0xfffffffffffull;
        h2 += ((t1 >> 24) & 0x3ffffffffffull) | hibit;
        const unsigned __int128 d0 = static_cast<unsigned __int128>(h0) * r0 +
                                     static_cast<unsigned __int128>(h1) * s2 +
                                     static_cast<unsigned __int128>(h2) * s1;
        const unsigned __int128 d1 = static_cast<unsigned __int128>(h0) * r1 +
                                     static_cast<unsigned __int128>(h1) * r0 +
                                     static_cast<unsigned __int128>(h2) * s2;
        const unsigned __int128 d2 = static_cast<unsigned __int128>(h0) * r2 +
                                     static_cast<unsigned __int128>(h1) * r1 +
                                     static_cast<unsigned __int128>(h2) * r0;
        uint64_t c = static_cast<uint64_t>(d0 >> 44);
        h0 = static_cast<uint64_t>(d0) & 0xfffffffffffull;
        const unsigned __int128 b1 = d1 + c;
        c = static_cast<uint64_t>(b1 >> 44);
        h1 = static_cast<uint64_t>(b1) & 0xfffffffffffull;
        const unsigned __int128 b2 = d2 + c;
        c = static_cast<uint64_t>(b2 >> 42);
        h2 = static_cast<uint64_t>(b2) & 0x3ffffffffffull;
        h0 += c * 5;
        c = h0 >> 44;
        h0 &= 0xfffffffffffull;
        h1 += c;
        m += 16;
        bytes -= 16;
    }
    st->h[0] = h0;
    st->h[1] = h1;
    st->h[2] = h2;
}

inline void Poly1305Pad16(Poly1305* st, const uint8_t* m, size_t len) {
    const size_t full = len - (len % 16);
    if (full != 0) {
        Poly1305Blocks(st, m, full, 1ull << 40);
    }
    const size_t rem = len % 16;
    if (rem == 0) {
        return;
    }
    uint8_t block[16]{};
    std::memcpy(block, m + full, rem);
    Poly1305Blocks(st, block, 16, 1ull << 40);
}

inline void Poly1305Finish(Poly1305* st, uint8_t tag[kTagSize]) {
    uint64_t h0 = st->h[0], h1 = st->h[1], h2 = st->h[2];
    uint64_t c = h1 >> 44;
    h1 &= 0xfffffffffffull;
    h2 += c;
    c = h2 >> 42;
    h2 &= 0x3ffffffffffull;
    h0 += c * 5;
    c = h0 >> 44;
    h0 &= 0xfffffffffffull;
    h1 += c;
    c = h1 >> 44;
    h1 &= 0xfffffffffffull;
    h2 += c;
    c = h2 >> 42;
    h2 &= 0x3ffffffffffull;
    h0 += c * 5;
    c = h0 >> 44;
    h0 &= 0xfffffffffffull;
    h1 += c;

    uint64_t g0 = h0 + 5;
    c = g0 >> 44;
    g0 &= 0xfffffffffffull;
    uint64_t g1 = h1 + c;
    c = g1 >> 44;
    g1 &= 0xfffffffffffull;
    uint64_t g2 = h2 + c - (1ull << 42);

    uint64_t mask = (g2 >> 63) - 1;
    g0 &= mask;
    g1 &= mask;
    g2 &= mask;
    mask = ~mask;
    h0 = (h0 & mask) | g0;
    h1 = (h1 & mask) | g1;
    h2 = (h2 & mask) | g2;

    const uint64_t t0 = (h0 | (h1 << 44));
    const uint64_t t1 = ((h1 >> 20) | (h2 << 24));
    unsigned __int128 f = (static_cast<unsigned __int128>(t1) << 64) | t0;
    f += (static_cast<unsigned __int128>(st->pad[1]) << 64) | st->pad[0];
    Store64(tag + 0, static_cast<uint64_t>(f));
    Store64(tag + 8, static_cast<uint64_t>(f >> 64));
}

inline void ExpandKey(const uint8_t key16[kKeySize], uint8_t out[kChaChaKeySize]) {
    std::memcpy(out, key16, kKeySize);
    const uint8_t label0[12] = {'k', 'e', 'e', 'l', '-', 'a', 'e', 'a', 'd', '-', 'k', '0'};
    const uint8_t label1[12] = {'k', 'e', 'e', 'l', '-', 'a', 'e', 'a', 'd', '-', 'k', '1'};
    const uint64_t a = e2e::SipHash24(key16, kKeySize, label0, sizeof(label0));
    const uint64_t b = e2e::SipHash24(key16, kKeySize, label1, sizeof(label1));
    std::memcpy(out + 16, &a, 8);
    std::memcpy(out + 24, &b, 8);
}

inline bool TagEqual(const uint8_t* a, const uint8_t* b) {
    uint8_t diff = 0;
    for (size_t i = 0; i < kTagSize; ++i) {
        diff = static_cast<uint8_t>(diff | (a[i] ^ b[i]));
    }
    return diff == 0;
}

inline void MakeTag(const uint8_t key32[kChaChaKeySize], const uint8_t nonce[kNonceSize],
                    const uint8_t* aad, size_t aad_len, const uint8_t* cipher, size_t cipher_len,
                    uint8_t tag[kTagSize]) {
    uint8_t poly_key[64];
    ChaCha20Block(key32, 0, nonce, poly_key);
    Poly1305 st;
    Poly1305Init(&st, poly_key);
    if (aad_len != 0 && aad != nullptr) {
        Poly1305Pad16(&st, aad, aad_len);
    }
    if (cipher_len != 0 && cipher != nullptr) {
        Poly1305Pad16(&st, cipher, cipher_len);
    }
    uint8_t lens[16];
    const uint64_t aad_n = aad_len;
    const uint64_t cip_n = cipher_len;
    for (int i = 0; i < 8; ++i) {
        lens[i] = static_cast<uint8_t>((aad_n >> (8 * i)) & 0xFFu);
        lens[8 + i] = static_cast<uint8_t>((cip_n >> (8 * i)) & 0xFFu);
    }
    Poly1305Blocks(&st, lens, 16, 1ull << 40);
    Poly1305Finish(&st, tag);
}

}  // namespace detail

inline void ChannelNonce(const char* name, size_t name_len, uint64_t seq, uint8_t nonce[kNonceSize]) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < name_len; ++i) {
        hash ^= static_cast<uint32_t>(static_cast<uint8_t>(name[i]));
        hash *= 16777619u;
    }
    detail::Store32(nonce, hash);
    for (int i = 0; i < 8; ++i) {
        nonce[4 + i] = static_cast<uint8_t>((seq >> (8 * i)) & 0xFFu);
    }
}

inline void CounterNonce(uint64_t counter, uint8_t nonce[kNonceSize]) {
    detail::Store32(nonce, 0x5044554bu);  // 'KDUP' 小端，标识 UDP 中继
    for (int i = 0; i < 8; ++i) {
        nonce[4 + i] = static_cast<uint8_t>((counter >> (8 * i)) & 0xFFu);
    }
}

/// 密封：写出 cipher_len 字节密文 + 16 B tag。out 至少 plain_len + 16。
inline bool Seal(const uint8_t key16[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* plain,
                 size_t plain_len, uint8_t* out, size_t out_cap) {
    if (key16 == nullptr || nonce == nullptr || out == nullptr) {
        return false;
    }
    if (plain_len != 0 && plain == nullptr) {
        return false;
    }
    if (out_cap < plain_len + kTagSize) {
        return false;
    }
    uint8_t key32[kChaChaKeySize];
    detail::ExpandKey(key16, key32);
    if (plain_len != 0) {
        detail::ChaCha20Xor(key32, 1, nonce, plain, out, plain_len);
    }
    detail::MakeTag(key32, nonce, nullptr, 0, out, plain_len, out + plain_len);
    return true;
}

/// 打开：校验 tag 后写出明文。失败时不交付明文。
inline bool Open(const uint8_t key16[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* sealed,
                 size_t sealed_len, uint8_t* plain, size_t plain_cap) {
    if (key16 == nullptr || nonce == nullptr || sealed == nullptr) {
        return false;
    }
    if (sealed_len < kTagSize) {
        return false;
    }
    const size_t plain_len = sealed_len - kTagSize;
    if (plain_len != 0 && (plain == nullptr || plain_cap < plain_len)) {
        return false;
    }
    uint8_t key32[kChaChaKeySize];
    detail::ExpandKey(key16, key32);
    uint8_t expect[kTagSize];
    detail::MakeTag(key32, nonce, nullptr, 0, sealed, plain_len, expect);
    if (!detail::TagEqual(expect, sealed + plain_len)) {
        return false;
    }
    if (plain_len != 0) {
        detail::ChaCha20Xor(key32, 1, nonce, sealed, plain, plain_len);
    }
    return true;
}

/// 原地打开：sealed 前 plain_len 字节变成明文。失败时缓冲区内容不可用。
inline bool OpenInPlace(const uint8_t key16[kKeySize], const uint8_t nonce[kNonceSize], uint8_t* sealed,
                        size_t sealed_len) {
    return Open(key16, nonce, sealed, sealed_len, sealed, sealed_len);
}

}  // namespace aead
}  // namespace keel
