// 只在 KEEL_WITH_NGTCP2=ON 且同时有 ngtcp2 与 wolfSSL 时编译。
// latest = DATAGRAM（不重传）。queue = 每个通道一条双向流。
// TLS 1.3 与包保护都走 wolfSSL 的 QUIC 接口，不自研握手。

#include "keel/net/quic.h"

#include <wolfssl/options.h>
#include <wolfssl/ssl.h>
#include <wolfssl/quic.h>
#include <wolfssl/wolfcrypt/asn.h>
#include <wolfssl/wolfcrypt/ecc.h>
#include <wolfssl/wolfcrypt/random.h>

#include <ngtcp2/ngtcp2.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <string>
#include <vector>

#include <poll.h>
#include <unistd.h>

namespace keel::net {
namespace {

constexpr size_t kPayload = 64;

ngtcp2_tstamp NowTs() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<ngtcp2_tstamp>(ts.tv_sec) * 1000000000ull +
           static_cast<ngtcp2_tstamp>(ts.tv_nsec);
}

void FillRandom(uint8_t* dest, size_t n) {
    WC_RNG rng;
    if (wc_InitRng(&rng) == 0) {
        if (wc_RNG_GenerateBlock(&rng, dest, static_cast<word32>(n)) == 0) {
            wc_FreeRng(&rng);
            return;
        }
        wc_FreeRng(&rng);
    }
    for (size_t i = 0; i < n; ++i) dest[i] = static_cast<uint8_t>(i * 17u + 3u);
}

std::string callback_note;

void Note(const std::string& text) { callback_note = text; }

struct Endpoint {
    bool is_server = false;
    ngtcp2_conn* conn = nullptr;
    WOLFSSL* ssl = nullptr;
    ngtcp2_cid dcid{};
    std::vector<uint8_t> dgram;
    std::vector<uint8_t> stream;
    int dgrams = 0;
    int streams = 0;
    std::deque<std::vector<uint8_t>> inbox;
    int fd = -1;
    sockaddr_in local{};
    sockaddr_in remote{};
};

int ExpandLabel(uint8_t* dest, size_t destlen, const uint8_t* secret, size_t secretlen,
                const char* label, size_t labellen) {
    uint8_t info[128];
    uint8_t* p = info;
    *p++ = static_cast<uint8_t>(destlen >> 8);
    *p++ = static_cast<uint8_t>(destlen);
    const char prefix[] = "tls13 ";
    *p++ = static_cast<uint8_t>(sizeof(prefix) - 1 + labellen);
    std::memcpy(p, prefix, sizeof(prefix) - 1);
    p += sizeof(prefix) - 1;
    std::memcpy(p, label, labellen);
    p += labellen;
    *p++ = 0;
    if (wolfSSL_quic_hkdf_expand(dest, destlen, wolfSSL_EVP_sha256(), secret, secretlen, info,
                                 static_cast<size_t>(p - info)) != WOLFSSL_SUCCESS) {
        return -1;
    }
    return 0;
}

void ApplyCryptoCtx(Endpoint* ep, ngtcp2_crypto_level level, bool initial) {
    ngtcp2_crypto_ctx ctx{};
    ctx.aead.native_handle = const_cast<WOLFSSL_EVP_CIPHER*>(wolfSSL_EVP_aes_128_gcm());
    ctx.aead.max_overhead = 16;
    ctx.md.native_handle = const_cast<WOLFSSL_EVP_MD*>(wolfSSL_EVP_sha256());
    ctx.hp.native_handle = const_cast<WOLFSSL_EVP_CIPHER*>(wolfSSL_EVP_aes_128_ctr());
    ctx.max_encryption = 1ull << 23;
    ctx.max_decryption_failure = 1ull << 36;
    if (initial || level == NGTCP2_CRYPTO_LEVEL_INITIAL) {
        ngtcp2_conn_set_initial_crypto_ctx(ep->conn, &ctx);
    } else {
        ngtcp2_conn_set_crypto_ctx(ep->conn, &ctx);
    }
}

int InstallSecret(Endpoint* ep, ngtcp2_crypto_level level, const uint8_t* secret, size_t secretlen,
                  bool encrypt) {
    ApplyCryptoCtx(ep, level, false);
    uint8_t key[16];
    uint8_t iv[12];
    uint8_t hp[16];
    if (ExpandLabel(key, sizeof key, secret, secretlen, "quic key", 8) != 0 ||
        ExpandLabel(iv, sizeof iv, secret, secretlen, "quic iv", 7) != 0 ||
        ExpandLabel(hp, sizeof hp, secret, secretlen, "quic hp", 7) != 0) {
        return -1;
    }
    static const uint8_t zero_iv[16] = {};
    WOLFSSL_EVP_CIPHER_CTX* aead =
        wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_gcm(), key, zero_iv, encrypt ? 1 : 0);
    WOLFSSL_EVP_CIPHER_CTX* hpctx =
        wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_ctr(), hp, nullptr, 1);
    if (aead == nullptr || hpctx == nullptr) {
        if (aead != nullptr) wolfSSL_EVP_CIPHER_CTX_free(aead);
        if (hpctx != nullptr) wolfSSL_EVP_CIPHER_CTX_free(hpctx);
        return -1;
    }
    ngtcp2_crypto_aead_ctx aead_ctx;
    aead_ctx.native_handle = aead;
    ngtcp2_crypto_cipher_ctx hp_ctx;
    hp_ctx.native_handle = hpctx;
    int rv = 0;
    if (level == NGTCP2_CRYPTO_LEVEL_HANDSHAKE) {
        rv = encrypt ? ngtcp2_conn_install_tx_handshake_key(ep->conn, &aead_ctx, iv, sizeof iv,
                                                            &hp_ctx)
                     : ngtcp2_conn_install_rx_handshake_key(ep->conn, &aead_ctx, iv, sizeof iv,
                                                            &hp_ctx);
    } else if (level == NGTCP2_CRYPTO_LEVEL_APPLICATION) {
        rv = encrypt ? ngtcp2_conn_install_tx_key(ep->conn, secret, secretlen, &aead_ctx, iv,
                                                  sizeof iv, &hp_ctx)
                     : ngtcp2_conn_install_rx_key(ep->conn, secret, secretlen, &aead_ctx, iv,
                                                  sizeof iv, &hp_ctx);
    } else {
        wolfSSL_EVP_CIPHER_CTX_free(aead);
        wolfSSL_EVP_CIPHER_CTX_free(hpctx);
        return -1;
    }
    if (rv != 0) {
        wolfSSL_EVP_CIPHER_CTX_free(aead);
        wolfSSL_EVP_CIPHER_CTX_free(hpctx);
    }
    return rv;
}

int InstallInitial(Endpoint* ep) {
    static const uint8_t salt[] = {0x38, 0x76, 0x2c, 0xf7, 0xf5, 0x59, 0x34, 0xb3, 0x4d, 0x17,
                                   0x9a, 0xe6, 0xa4, 0xc8, 0x0c, 0xad, 0xcc, 0xbb, 0x7f, 0x0a};
    uint8_t initial[32];
    if (wolfSSL_quic_hkdf_extract(initial, wolfSSL_EVP_sha256(), ep->dcid.data, ep->dcid.datalen, salt,
                                  sizeof salt) != WOLFSSL_SUCCESS) {
        return -1;
    }
    uint8_t client_secret[32];
    uint8_t server_secret[32];
    if (ExpandLabel(client_secret, sizeof client_secret, initial, sizeof initial, "client in", 9) !=
            0 ||
        ExpandLabel(server_secret, sizeof server_secret, initial, sizeof initial, "server in", 8) !=
            0) {
        return -1;
    }
    const uint8_t* tx = ep->is_server ? server_secret : client_secret;
    const uint8_t* rx = ep->is_server ? client_secret : server_secret;
    uint8_t tx_key[16], tx_iv[12], tx_hp[16], rx_key[16], rx_iv[12], rx_hp[16];
    if (ExpandLabel(tx_key, sizeof tx_key, tx, 32, "quic key", 8) != 0 ||
        ExpandLabel(tx_iv, sizeof tx_iv, tx, 32, "quic iv", 7) != 0 ||
        ExpandLabel(tx_hp, sizeof tx_hp, tx, 32, "quic hp", 7) != 0 ||
        ExpandLabel(rx_key, sizeof rx_key, rx, 32, "quic key", 8) != 0 ||
        ExpandLabel(rx_iv, sizeof rx_iv, rx, 32, "quic iv", 7) != 0 ||
        ExpandLabel(rx_hp, sizeof rx_hp, rx, 32, "quic hp", 7) != 0) {
        return -1;
    }
    static const uint8_t zero_iv[16] = {};
    WOLFSSL_EVP_CIPHER_CTX* rx_aead =
        wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_gcm(), rx_key, zero_iv, 0);
    WOLFSSL_EVP_CIPHER_CTX* tx_aead =
        wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_gcm(), tx_key, zero_iv, 1);
    WOLFSSL_EVP_CIPHER_CTX* rx_hpctx = wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_ctr(), rx_hp, nullptr, 1);
    WOLFSSL_EVP_CIPHER_CTX* tx_hpctx = wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_ctr(), tx_hp, nullptr, 1);
    if (rx_aead == nullptr || tx_aead == nullptr || rx_hpctx == nullptr || tx_hpctx == nullptr) {
        return -1;
    }
    ngtcp2_crypto_aead_ctx rx_actx;
    rx_actx.native_handle = rx_aead;
    ngtcp2_crypto_aead_ctx tx_actx;
    tx_actx.native_handle = tx_aead;
    ngtcp2_crypto_cipher_ctx rx_hctx;
    rx_hctx.native_handle = rx_hpctx;
    ngtcp2_crypto_cipher_ctx tx_hctx;
    tx_hctx.native_handle = tx_hpctx;
    ApplyCryptoCtx(ep, NGTCP2_CRYPTO_LEVEL_INITIAL, true);
    if (ngtcp2_conn_install_initial_key(ep->conn, &rx_actx, rx_iv, &rx_hctx, &tx_actx, tx_iv, &tx_hctx,
                                        sizeof tx_iv) != 0) {
        return -1;
    }
    return 0;
}

bool SetTransportParams(Endpoint* ep) {
    const ngtcp2_transport_params* params = ngtcp2_conn_get_local_transport_params(ep->conn);
    if (params == nullptr) return false;
    uint8_t buf[256];
    const ngtcp2_transport_params_type kind = ep->is_server
                                                   ? NGTCP2_TRANSPORT_PARAMS_TYPE_ENCRYPTED_EXTENSIONS
                                                   : NGTCP2_TRANSPORT_PARAMS_TYPE_CLIENT_HELLO;
    const ngtcp2_ssize n = ngtcp2_encode_transport_params(buf, sizeof buf, kind, params);
    if (n < 0) return false;
    return wolfSSL_set_quic_transport_params(ep->ssl, buf, static_cast<size_t>(n)) == WOLFSSL_SUCCESS;
}

int OnSetSecrets(WOLFSSL* ssl, WOLFSSL_ENCRYPTION_LEVEL level, const uint8_t* read_secret,
                 const uint8_t* write_secret, size_t secret_len) {
    auto* ep = static_cast<Endpoint*>(wolfSSL_get_app_data(ssl));
    if (ep == nullptr || ep->conn == nullptr) return 0;
    const uint8_t* peer_tp = nullptr;
    size_t peer_tplen = 0;
    wolfSSL_get_peer_quic_transport_params(ssl, &peer_tp, &peer_tplen);
    if (peer_tp != nullptr && peer_tplen > 0) {
        ngtcp2_conn_decode_remote_transport_params(ep->conn, peer_tp, peer_tplen);
    }
    ngtcp2_crypto_level mapped = NGTCP2_CRYPTO_LEVEL_INITIAL;
    if (level == wolfssl_encryption_handshake) mapped = NGTCP2_CRYPTO_LEVEL_HANDSHAKE;
    else if (level == wolfssl_encryption_application) mapped = NGTCP2_CRYPTO_LEVEL_APPLICATION;
    else return 1;
    if (read_secret != nullptr && InstallSecret(ep, mapped, read_secret, secret_len, false) != 0) {
        return 0;
    }
    if (write_secret != nullptr && InstallSecret(ep, mapped, write_secret, secret_len, true) != 0) {
        return 0;
    }
    return 1;
}

int OnHandshakeData(WOLFSSL* ssl, WOLFSSL_ENCRYPTION_LEVEL level, const uint8_t* data, size_t len) {
    auto* ep = static_cast<Endpoint*>(wolfSSL_get_app_data(ssl));
    if (ep == nullptr || ep->conn == nullptr) return 0;
    ngtcp2_crypto_level mapped = NGTCP2_CRYPTO_LEVEL_INITIAL;
    if (level == wolfssl_encryption_handshake) mapped = NGTCP2_CRYPTO_LEVEL_HANDSHAKE;
    else if (level == wolfssl_encryption_application) mapped = NGTCP2_CRYPTO_LEVEL_APPLICATION;
    if (ngtcp2_conn_submit_crypto_data(ep->conn, mapped, data, len) != 0) return 0;
    return 1;
}

int OnFlush(WOLFSSL*) { return 1; }

int OnAlert(WOLFSSL*, WOLFSSL_ENCRYPTION_LEVEL, uint8_t alert) {
    Note("alert " + std::to_string(alert));
    return 1;
}

WOLFSSL_QUIC_METHOD QuicMethod() {
    WOLFSSL_QUIC_METHOD method;
    method.set_encryption_secrets = OnSetSecrets;
    method.add_handshake_data = OnHandshakeData;
    method.flush_flight = OnFlush;
    method.send_alert = OnAlert;
    return method;
}

int ClientInitial(ngtcp2_conn* conn, void* user) {
    auto* ep = static_cast<Endpoint*>(user);
    ep->conn = conn;
    if (InstallInitial(ep) != 0 || !SetTransportParams(ep)) {
        Note("client initial setup failed");
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    const int rv = wolfSSL_quic_do_handshake(ep->ssl);
    if (rv <= 0) {
        const int err = wolfSSL_get_error(ep->ssl, rv);
        if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) return NGTCP2_ERR_CRYPTO;
    }
    return 0;
}

int RecvClientInitial(ngtcp2_conn* conn, const ngtcp2_cid* dcid, void* user) {
    auto* ep = static_cast<Endpoint*>(user);
    ep->conn = conn;
    if (dcid != nullptr) ep->dcid = *dcid;
    if (InstallInitial(ep) != 0 || !SetTransportParams(ep)) {
        Note("server initial setup failed");
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
}

int RecvCrypto(ngtcp2_conn* conn, ngtcp2_crypto_level level, uint64_t, const uint8_t* data,
               size_t datalen, void* user) {
    auto* ep = static_cast<Endpoint*>(user);
    ep->conn = conn;
    WOLFSSL_ENCRYPTION_LEVEL mapped = wolfssl_encryption_initial;
    if (level == NGTCP2_CRYPTO_LEVEL_HANDSHAKE) mapped = wolfssl_encryption_handshake;
    else if (level == NGTCP2_CRYPTO_LEVEL_APPLICATION) mapped = wolfssl_encryption_application;
    if (datalen > 0 &&
        wolfSSL_provide_quic_data(ep->ssl, mapped, data, datalen) != WOLFSSL_SUCCESS) {
        Note("provide quic data level " + std::to_string(static_cast<int>(level)));
        return NGTCP2_ERR_CRYPTO;
    }
    if (!ngtcp2_conn_get_handshake_completed(conn)) {
        const int rv = wolfSSL_quic_do_handshake(ep->ssl);
        if (rv == WOLFSSL_SUCCESS) {
            const uint8_t* tp = nullptr;
            size_t tplen = 0;
            wolfSSL_get_peer_quic_transport_params(ep->ssl, &tp, &tplen);
            if (tp != nullptr && tplen > 0 &&
                ngtcp2_conn_decode_remote_transport_params(conn, tp, tplen) != 0) {
                Note("remote transport params");
                return NGTCP2_ERR_CRYPTO;
            }
            ngtcp2_conn_handshake_completed(conn);
        } else {
            const int err = wolfSSL_get_error(ep->ssl, rv);
            if (err != SSL_ERROR_WANT_READ && err != SSL_ERROR_WANT_WRITE) {
                Note(std::string(ep->is_server ? "server" : "client") + " handshake " +
                     std::to_string(err) + " " + callback_note);
                return NGTCP2_ERR_CRYPTO;
            }
        }
    }
    return 0;
}

int Encrypt(uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx* ctx,
            const uint8_t* plaintext, size_t plaintextlen, const uint8_t* nonce, size_t,
            const uint8_t* aad, size_t aadlen) {
    if (wolfSSL_quic_aead_encrypt(dest, static_cast<WOLFSSL_EVP_CIPHER_CTX*>(ctx->native_handle),
                                  plaintext, plaintextlen, nonce, aad, aadlen) != WOLFSSL_SUCCESS) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
}

int Decrypt(uint8_t* dest, const ngtcp2_crypto_aead*, const ngtcp2_crypto_aead_ctx* ctx,
            const uint8_t* ciphertext, size_t ciphertextlen, const uint8_t* nonce, size_t,
            const uint8_t* aad, size_t aadlen) {
    if (wolfSSL_quic_aead_decrypt(dest, static_cast<WOLFSSL_EVP_CIPHER_CTX*>(ctx->native_handle),
                                  ciphertext, ciphertextlen, nonce, aad, aadlen) != WOLFSSL_SUCCESS) {
        return NGTCP2_ERR_DECRYPT;
    }
    return 0;
}

int HpMask(uint8_t* dest, const ngtcp2_crypto_cipher*, const ngtcp2_crypto_cipher_ctx* ctx,
           const uint8_t* sample) {
    auto* actx = static_cast<WOLFSSL_EVP_CIPHER_CTX*>(ctx->native_handle);
    static const uint8_t plain[5] = {};
    int len = 0;
    if (wolfSSL_EVP_EncryptInit_ex(actx, nullptr, nullptr, nullptr, sample) != WOLFSSL_SUCCESS ||
        wolfSSL_EVP_CipherUpdate(actx, dest, &len, plain, 5) != WOLFSSL_SUCCESS ||
        wolfSSL_EVP_EncryptFinal_ex(actx, dest + 5, &len) != WOLFSSL_SUCCESS) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
}

void RandBytes(uint8_t* dest, size_t destlen, const ngtcp2_rand_ctx*) { FillRandom(dest, destlen); }

int NewCid(ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t cidlen, void*) {
    if (cidlen > sizeof cid->data) return NGTCP2_ERR_CALLBACK_FAILURE;
    cid->datalen = cidlen;
    FillRandom(cid->data, cidlen);
    FillRandom(token, NGTCP2_STATELESS_RESET_TOKENLEN);
    return 0;
}

int FillAead(const uint8_t* secret, size_t secretlen, ngtcp2_crypto_aead_ctx* aead_ctx, uint8_t* iv,
             int encrypt) {
    uint8_t key[16];
    uint8_t hp[16];
    if (ExpandLabel(key, sizeof key, secret, secretlen, "quic key", 8) != 0 ||
        ExpandLabel(iv, 12, secret, secretlen, "quic iv", 7) != 0 ||
        ExpandLabel(hp, sizeof hp, secret, secretlen, "quic hp", 7) != 0) {
        return -1;
    }
    static const uint8_t zero_iv[16] = {};
    WOLFSSL_EVP_CIPHER_CTX* aead = wolfSSL_quic_crypt_new(wolfSSL_EVP_aes_128_gcm(), key, zero_iv, encrypt);
    if (aead == nullptr) return -1;
    aead_ctx->native_handle = aead;
    (void)hp;
    return 0;
}

int UpdateKey(ngtcp2_conn*, uint8_t* rx_secret, uint8_t* tx_secret, ngtcp2_crypto_aead_ctx* rx_aead,
              uint8_t* rx_iv, ngtcp2_crypto_aead_ctx* tx_aead, uint8_t* tx_iv,
              const uint8_t* current_rx, const uint8_t* current_tx, size_t secretlen, void*) {
    if (ExpandLabel(rx_secret, secretlen, current_rx, secretlen, "quic ku", 7) != 0 ||
        ExpandLabel(tx_secret, secretlen, current_tx, secretlen, "quic ku", 7) != 0 ||
        FillAead(rx_secret, secretlen, rx_aead, rx_iv, 0) != 0 ||
        FillAead(tx_secret, secretlen, tx_aead, tx_iv, 1) != 0) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
}

void DeleteAead(ngtcp2_conn*, ngtcp2_crypto_aead_ctx* ctx, void*) {
    if (ctx != nullptr && ctx->native_handle != nullptr) {
        wolfSSL_EVP_CIPHER_CTX_free(static_cast<WOLFSSL_EVP_CIPHER_CTX*>(ctx->native_handle));
        ctx->native_handle = nullptr;
    }
}

void DeleteHp(ngtcp2_conn*, ngtcp2_crypto_cipher_ctx* ctx, void*) {
    if (ctx != nullptr && ctx->native_handle != nullptr) {
        wolfSSL_EVP_CIPHER_CTX_free(static_cast<WOLFSSL_EVP_CIPHER_CTX*>(ctx->native_handle));
        ctx->native_handle = nullptr;
    }
}

int PathChallenge(ngtcp2_conn*, uint8_t* data, void*) {
    FillRandom(data, NGTCP2_PATH_CHALLENGE_DATALEN);
    return 0;
}

int VersionNegotiation(ngtcp2_conn*, uint32_t, const ngtcp2_cid*, void*) { return 0; }

int RecvRetry(ngtcp2_conn*, const ngtcp2_pkt_hd*, void*) { return 0; }

int RecvStream(ngtcp2_conn*, uint32_t, int64_t, uint64_t, const uint8_t* data, size_t datalen,
               void* user, void*) {
    auto* ep = static_cast<Endpoint*>(user);
    if (datalen != 0 && data != nullptr) {
        ep->inbox.emplace_back(data, data + datalen);
    }
    if (datalen == kPayload) {
        ep->stream.insert(ep->stream.end(), data, data + datalen);
        ++ep->streams;
    }
    return 0;
}

int RecvDatagram(ngtcp2_conn*, uint32_t, const uint8_t* data, size_t datalen, void* user) {
    auto* ep = static_cast<Endpoint*>(user);
    if (datalen != 0 && data != nullptr) {
        ep->inbox.emplace_back(data, data + datalen);
    }
    if (datalen == kPayload) {
        ep->dgram.insert(ep->dgram.end(), data, data + datalen);
        ++ep->dgrams;
    }
    return 0;
}

ngtcp2_callbacks Callbacks() {
    ngtcp2_callbacks cb;
    std::memset(&cb, 0, sizeof cb);
    cb.client_initial = ClientInitial;
    cb.recv_client_initial = RecvClientInitial;
    cb.recv_crypto_data = RecvCrypto;
    cb.encrypt = Encrypt;
    cb.decrypt = Decrypt;
    cb.hp_mask = HpMask;
    cb.recv_retry = RecvRetry;
    cb.rand = RandBytes;
    cb.get_new_connection_id = NewCid;
    cb.update_key = UpdateKey;
    cb.delete_crypto_aead_ctx = DeleteAead;
    cb.delete_crypto_cipher_ctx = DeleteHp;
    cb.get_path_challenge_data = PathChallenge;
    cb.version_negotiation = VersionNegotiation;
    cb.recv_stream_data = RecvStream;
    cb.recv_datagram = RecvDatagram;
    return cb;
}

void ConfigureParams(ngtcp2_transport_params* params) {
    ngtcp2_transport_params_default(params);
    params->initial_max_stream_data_bidi_local = 256 * 1024;
    params->initial_max_stream_data_bidi_remote = 256 * 1024;
    params->initial_max_stream_data_uni = 256 * 1024;
    params->initial_max_data = 1024 * 1024;
    params->initial_max_streams_bidi = 16;
    params->initial_max_streams_uni = 4;
    params->max_udp_payload_size = 1200;
    params->active_connection_id_limit = 4;
    params->max_datagram_frame_size = 1200;
}

uint8_t g_server_cert[4096];
int g_server_cert_len = 0;

bool TrustServerCert(WOLFSSL_CTX* ctx) {
    if (g_server_cert_len <= 0) {
        return false;
    }
    return wolfSSL_CTX_load_verify_buffer(ctx, g_server_cert, g_server_cert_len,
                                          WOLFSSL_FILETYPE_ASN1) == WOLFSSL_SUCCESS;
}

bool MakeServerCert(WOLFSSL_CTX* ctx) {
    WC_RNG rng;
    if (wc_InitRng(&rng) != 0) return false;
    ecc_key key;
    wc_ecc_init(&key);
    bool ok = false;
    if (wc_ecc_make_key(&rng, 32, &key) == 0) {
        Cert cert;
        wc_InitCert(&cert);
        std::strncpy(cert.subject.country, "US", CTC_NAME_SIZE);
        std::strncpy(cert.subject.state, "CA", CTC_NAME_SIZE);
        std::strncpy(cert.subject.locality, "Lab", CTC_NAME_SIZE);
        std::strncpy(cert.subject.org, "keel", CTC_NAME_SIZE);
        std::strncpy(cert.subject.unit, "quic", CTC_NAME_SIZE);
        std::strncpy(cert.subject.commonName, "keel", CTC_NAME_SIZE);
        cert.daysValid = 1;
        cert.selfSigned = 1;
        cert.sigType = CTC_SHA256wECDSA;
        uint8_t der[4096];
        int der_len = wc_MakeCert(&cert, der, sizeof der, nullptr, &key, &rng);
        if (der_len > 0) {
            der_len = wc_SignCert(cert.bodySz, cert.sigType, der, sizeof der, nullptr, &key, &rng);
        }
        uint8_t key_der[1024];
        const int key_len = wc_EccKeyToDer(&key, key_der, sizeof key_der);
        if (der_len > 0 && key_len > 0 &&
            wolfSSL_CTX_use_certificate_buffer(ctx, der, der_len, WOLFSSL_FILETYPE_ASN1) ==
                WOLFSSL_SUCCESS &&
            wolfSSL_CTX_use_PrivateKey_buffer(ctx, key_der, key_len, WOLFSSL_FILETYPE_ASN1) ==
                WOLFSSL_SUCCESS) {
            std::memcpy(g_server_cert, der, static_cast<size_t>(der_len));
            g_server_cert_len = der_len;
            ok = true;
        }
    }
    wc_ecc_free(&key);
    wc_FreeRng(&rng);
    return ok;
}

bool Forward(Endpoint* dst, ngtcp2_path* dst_path, const uint8_t* packet, size_t len) {
    ngtcp2_pkt_info pi{};
    return ngtcp2_conn_read_pkt(dst->conn, dst_path, &pi, packet, len, NowTs()) == 0;
}

bool Pump(Endpoint* client, Endpoint* server, ngtcp2_path* client_path, ngtcp2_path* server_path,
          std::string* error) {
    uint8_t buf[1500];
    for (int round = 0; round < 32; ++round) {
        bool moved = false;
        for (int side = 0; side < 2; ++side) {
            Endpoint* src = side == 0 ? client : server;
            Endpoint* dst = side == 0 ? server : client;
            ngtcp2_path* src_path = side == 0 ? client_path : server_path;
            ngtcp2_path* dst_path = side == 0 ? server_path : client_path;
            for (;;) {
                ngtcp2_pkt_info pi{};
                const ngtcp2_ssize n =
                    ngtcp2_conn_write_pkt(src->conn, src_path, &pi, buf, sizeof buf, NowTs());
                if (n == 0) break;
                if (n < 0) {
                    if (error != nullptr) {
                        *error = std::string("quic write ") + ngtcp2_strerror(static_cast<int>(n));
                    }
                    return false;
                }
                moved = true;
                ngtcp2_pkt_info read_pi{};
                const int read_rc = ngtcp2_conn_read_pkt(dst->conn, dst_path, &read_pi, buf,
                                                         static_cast<size_t>(n), NowTs());
                if (read_rc != 0) {
                    if (error != nullptr) {
                        *error = std::string("quic read ") + ngtcp2_strerror(read_rc);
                        if (!callback_note.empty()) *error += " " + callback_note;
                    }
                    return false;
                }
            }
        }
        if (!moved) return true;
    }
    if (error != nullptr) *error = "QUIC 握手没有在限定轮次内完成";
    return false;
}

bool SendPayload(Endpoint* src, Endpoint* dst, ngtcp2_path* src_path, ngtcp2_path* dst_path,
                 bool datagram, const uint8_t* payload, std::string* error) {
    uint8_t buf[1500];
    ngtcp2_pkt_info pi{};
    ngtcp2_vec vec;
    vec.base = const_cast<uint8_t*>(payload);
    vec.len = kPayload;
    ngtcp2_ssize n = 0;
    if (datagram) {
        int accepted = 0;
        n = ngtcp2_conn_writev_datagram(src->conn, src_path, &pi, buf, sizeof buf, &accepted,
                                        NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 1, &vec, 1, NowTs());
        if (n < 0 || accepted == 0) {
            if (error != nullptr) *error = "DATAGRAM 写失败";
            return false;
        }
    } else {
        int64_t stream_id = -1;
        if (ngtcp2_conn_open_bidi_stream(src->conn, &stream_id, nullptr) != 0) {
            if (error != nullptr) *error = "queue 通道打不开流";
            return false;
        }
        ngtcp2_ssize accepted = 0;
        n = ngtcp2_conn_writev_stream(src->conn, src_path, &pi, buf, sizeof buf, &accepted,
                                      NGTCP2_WRITE_STREAM_FLAG_FIN, stream_id, &vec, 1, NowTs());
        if (n < 0 || accepted != static_cast<ngtcp2_ssize>(kPayload)) {
            if (error != nullptr) *error = "流写失败";
            return false;
        }
    }
    if (!Forward(dst, dst_path, buf, static_cast<size_t>(n))) {
        if (error != nullptr) *error = "对端没有读到载荷";
        return false;
    }
    return Pump(src, dst, src_path, dst_path, error);
}

}  // namespace

bool QuicExchange(const deploy::GraphSpec& graph, std::string* error) {
    if (graph.udp_peer.empty()) {
        if (error != nullptr) *error = "transport: quic 需要 peer";
        return false;
    }
    int want_dgram = 0;
    int want_stream = 0;
    for (const deploy::ChannelSpec& channel : graph.channels) {
        if (channel.delivery == deploy::Delivery::kQueue) ++want_stream;
        else ++want_dgram;
    }
    if (want_dgram == 0 && want_stream == 0) {
        if (error != nullptr) *error = "transport: quic 没有通道";
        return false;
    }

    wolfSSL_Init();
    const WOLFSSL_QUIC_METHOD method = QuicMethod();
    WOLFSSL_CTX* server_ctx = wolfSSL_CTX_new(wolfTLSv1_3_server_method());
    WOLFSSL_CTX* client_ctx = wolfSSL_CTX_new(wolfTLSv1_3_client_method());
    if (server_ctx == nullptr || client_ctx == nullptr) {
        if (error != nullptr) *error = "wolfSSL 上下文创建失败";
        return false;
    }
    wolfSSL_CTX_set_min_proto_version(server_ctx, TLS1_3_VERSION);
    wolfSSL_CTX_set_max_proto_version(server_ctx, TLS1_3_VERSION);
    wolfSSL_CTX_set_min_proto_version(client_ctx, TLS1_3_VERSION);
    wolfSSL_CTX_set_max_proto_version(client_ctx, TLS1_3_VERSION);
    const char* insecure = std::getenv("KEEL_QUIC_INSECURE");
    wolfSSL_CTX_set_verify(client_ctx,
                           (insecure != nullptr && insecure[0] == '1') ? WOLFSSL_VERIFY_NONE
                                                                      : WOLFSSL_VERIFY_PEER,
                           nullptr);
    if (const char* ca = std::getenv("KEEL_QUIC_CA")) {
        (void)wolfSSL_CTX_load_verify_locations(client_ctx, ca, nullptr);
    }
    if (wolfSSL_CTX_set_quic_method(server_ctx, &method) != WOLFSSL_SUCCESS ||
        wolfSSL_CTX_set_quic_method(client_ctx, &method) != WOLFSSL_SUCCESS ||
        !MakeServerCert(server_ctx) ||
        ((insecure == nullptr || insecure[0] != '1') && !TrustServerCert(client_ctx))) {
        wolfSSL_CTX_free(server_ctx);
        wolfSSL_CTX_free(client_ctx);
        if (error != nullptr) *error = "wolfSSL QUIC 上下文配置失败";
        return false;
    }

    Endpoint client;
    Endpoint server;
    server.is_server = true;
    client.ssl = wolfSSL_new(client_ctx);
    server.ssl = wolfSSL_new(server_ctx);
    wolfSSL_set_app_data(client.ssl, &client);
    wolfSSL_set_app_data(server.ssl, &server);

    FillRandom(client.dcid.data, 8);
    client.dcid.datalen = 8;
    server.dcid = client.dcid;
    ngtcp2_cid client_scid{};
    FillRandom(client_scid.data, 8);
    client_scid.datalen = 8;
    sockaddr_in client_addr{};
    sockaddr_in server_addr{};
    client_addr.sin_family = AF_INET;
    server_addr.sin_family = AF_INET;
    client_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    server_addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    client_addr.sin_port = htons(1);
    server_addr.sin_port = htons(2);
    ngtcp2_path client_path{};
    client_path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&client_addr);
    client_path.local.addrlen = sizeof client_addr;
    client_path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&server_addr);
    client_path.remote.addrlen = sizeof server_addr;
    ngtcp2_path server_path{};
    server_path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&server_addr);
    server_path.local.addrlen = sizeof server_addr;
    server_path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&client_addr);
    server_path.remote.addrlen = sizeof client_addr;

    ngtcp2_callbacks callbacks = Callbacks();
    ngtcp2_settings client_settings;
    ngtcp2_settings server_settings;
    ngtcp2_settings_default(&client_settings);
    ngtcp2_settings_default(&server_settings);
    static uint32_t versions[] = {NGTCP2_PROTO_VER_V1};
    client_settings.initial_ts = NowTs();
    server_settings.initial_ts = client_settings.initial_ts;
    client_settings.preferred_versions = versions;
    client_settings.preferred_versionslen = 1;
    client_settings.original_version = NGTCP2_PROTO_VER_V1;
    server_settings.preferred_versions = versions;
    server_settings.preferred_versionslen = 1;
    ngtcp2_transport_params client_params;
    ngtcp2_transport_params server_params;
    ConfigureParams(&client_params);
    ConfigureParams(&server_params);
    client_params.initial_scid = client_scid;
    server_params.initial_scid = client.dcid;
    server_params.original_dcid = client.dcid;

    const int client_ok = ngtcp2_conn_client_new(&client.conn, &client.dcid, &client_scid, &client_path,
                                                 NGTCP2_PROTO_VER_V1, &callbacks, &client_settings,
                                                 &client_params, nullptr, &client);
    const int server_ok = ngtcp2_conn_server_new(&server.conn, &client_scid, &client.dcid, &server_path,
                                                 NGTCP2_PROTO_VER_V1, &callbacks, &server_settings,
                                                 &server_params, nullptr, &server);
    bool ok = client_ok == 0 && server_ok == 0 && client.conn != nullptr && server.conn != nullptr;
    if (ok) {
        ok = Pump(&client, &server, &client_path, &server_path, error) &&
             ngtcp2_conn_get_handshake_completed(client.conn) != 0 &&
             ngtcp2_conn_get_handshake_completed(server.conn) != 0;
        if (!ok && error != nullptr && error->empty()) {
            *error = "QUIC 握手没有完成";
            if (!callback_note.empty()) *error += " " + callback_note;
        }
    } else if (error != nullptr) {
        *error = "ngtcp2 连接创建失败";
    }
    uint8_t payload[kPayload];
    std::memset(payload, 0x51, sizeof payload);
    if (ok) {
        for (int i = 0; i < want_dgram && ok; ++i) {
            ok = SendPayload(&client, &server, &client_path, &server_path, true, payload, error);
        }
        for (int i = 0; i < want_stream && ok; ++i) {
            ok = SendPayload(&client, &server, &client_path, &server_path, false, payload, error);
        }
    }
    if (ok) {
        ok = server.dgrams == want_dgram && server.streams == want_stream;
        if (ok) {
            for (uint8_t byte : server.dgram) ok = ok && byte == 0x51;
            for (uint8_t byte : server.stream) ok = ok && byte == 0x51;
        }
        if (!ok && error != nullptr) *error = "对端读回的字节与发出的不一致";
    }

    if (client.conn != nullptr) ngtcp2_conn_del(client.conn);
    if (server.conn != nullptr) ngtcp2_conn_del(server.conn);
    wolfSSL_free(client.ssl);
    wolfSSL_free(server.ssl);
    wolfSSL_CTX_free(server_ctx);
    wolfSSL_CTX_free(client_ctx);
    return ok;
}

namespace {

bool SplitAddr(const std::string& text, sockaddr_in* out, std::string* error) {
    const size_t colon = text.rfind(':');
    if (colon == std::string::npos || colon == 0) {
        if (error != nullptr) *error = "地址要写成 host:port，实际是 " + text;
        return false;
    }
    std::memset(out, 0, sizeof *out);
    out->sin_family = AF_INET;
    const std::string host = text.substr(0, colon);
    const int port = std::atoi(text.c_str() + colon + 1);
    if (port <= 0 || port > 65535) {
        if (error != nullptr) *error = "端口不合法：" + text;
        return false;
    }
    if (::inet_pton(AF_INET, host.c_str(), &out->sin_addr) != 1) {
        if (error != nullptr) *error = "地址不是 IPv4：" + text;
        return false;
    }
    out->sin_port = htons(static_cast<uint16_t>(port));
    return true;
}

struct QuicLinkImpl {
    bool server = false;
    Endpoint ep;
    WOLFSSL_CTX* ctx = nullptr;
    ngtcp2_path path{};
    ngtcp2_cid scid{};
};

bool FlushQuic(QuicLinkImpl* link, std::string* error) {
    uint8_t buf[1500];
    for (;;) {
        ngtcp2_pkt_info pi{};
        const ngtcp2_ssize n =
            ngtcp2_conn_write_pkt(link->ep.conn, &link->path, &pi, buf, sizeof buf, NowTs());
        if (n == 0) {
            return true;
        }
        if (n < 0) {
            if (error != nullptr) {
                *error = std::string("quic write ") + ngtcp2_strerror(static_cast<int>(n));
            }
            return false;
        }
        const ssize_t sent =
            ::sendto(link->ep.fd, buf, static_cast<size_t>(n), 0,
                     reinterpret_cast<sockaddr*>(&link->ep.remote), sizeof link->ep.remote);
        if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            if (error != nullptr) *error = "QUIC 发送失败";
            return false;
        }
    }
}

bool DrainQuic(QuicLinkImpl* link, std::string* error) {
    uint8_t buf[2048];
    for (;;) {
        sockaddr_in from{};
        socklen_t from_len = sizeof from;
        const ssize_t n = ::recvfrom(link->ep.fd, buf, sizeof buf, 0, reinterpret_cast<sockaddr*>(&from),
                                     &from_len);
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return true;
            }
            if (error != nullptr) *error = "QUIC 接收失败";
            return false;
        }
        if (n == 0) {
            return true;
        }
        link->ep.remote = from;
        link->path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&link->ep.remote);
        link->path.remote.addrlen = sizeof link->ep.remote;
        ngtcp2_pkt_info pi{};
        const int rc = ngtcp2_conn_read_pkt(link->ep.conn, &link->path, &pi, buf, static_cast<size_t>(n),
                                            NowTs());
        if (rc != 0) {
            if (error != nullptr) {
                *error = std::string("quic read ") + ngtcp2_strerror(rc);
            }
            return false;
        }
    }
}

}  // namespace

QuicLink::~QuicLink() { Close(); }

bool QuicLink::Open(const std::string& bind, const std::string& peer, std::string* error) {
    Close();
    auto* link = new QuicLinkImpl();
    impl_ = link;
    if (!SplitAddr(bind, &link->ep.local, error) || !SplitAddr(peer, &link->ep.remote, error)) {
        Close();
        return false;
    }
    link->server = bind < peer;
    link->ep.is_server = link->server;
    link->ep.fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (link->ep.fd < 0 || ::bind(link->ep.fd, reinterpret_cast<sockaddr*>(&link->ep.local),
                                  sizeof link->ep.local) != 0) {
        if (error != nullptr) *error = "没有 QUIC 对端";
        Close();
        return false;
    }
    const int flags = ::fcntl(link->ep.fd, F_GETFL, 0);
    ::fcntl(link->ep.fd, F_SETFL, flags | O_NONBLOCK);

    wolfSSL_Init();
    const WOLFSSL_QUIC_METHOD method = QuicMethod();
    link->ctx = wolfSSL_CTX_new(link->server ? wolfTLSv1_3_server_method() : wolfTLSv1_3_client_method());
    if (link->ctx == nullptr) {
        if (error != nullptr) *error = "wolfSSL 上下文创建失败";
        Close();
        return false;
    }
    wolfSSL_CTX_set_min_proto_version(link->ctx, TLS1_3_VERSION);
    wolfSSL_CTX_set_max_proto_version(link->ctx, TLS1_3_VERSION);
    const char* insecure = std::getenv("KEEL_QUIC_INSECURE");
    wolfSSL_CTX_set_verify(link->ctx,
                           (insecure != nullptr && insecure[0] == '1') ? WOLFSSL_VERIFY_NONE
                                                                      : WOLFSSL_VERIFY_PEER,
                           nullptr);
    bool client_trust_ok = true;
    std::string peer_host = peer;
    const size_t colon = peer.rfind(':');
    if (colon != std::string::npos) {
        peer_host = peer.substr(0, colon);
    }
    if (!link->server && (insecure == nullptr || insecure[0] != '1')) {
        const char* ca = std::getenv("KEEL_QUIC_CA");
        if (ca == nullptr || ca[0] == '\0') {
            if (error != nullptr) *error = "跨进程 QUIC 需要 KEEL_QUIC_CA，拒绝互信自签证书";
            Close();
            return false;
        }
        client_trust_ok =
            wolfSSL_CTX_load_verify_locations(link->ctx, ca, nullptr) == WOLFSSL_SUCCESS;
    }
    if (wolfSSL_CTX_set_quic_method(link->ctx, &method) != WOLFSSL_SUCCESS ||
        (link->server && !MakeServerCert(link->ctx)) || !client_trust_ok) {
        if (error != nullptr) *error = "wolfSSL QUIC 上下文配置失败";
        Close();
        return false;
    }
    link->ep.ssl = wolfSSL_new(link->ctx);
    wolfSSL_set_app_data(link->ep.ssl, &link->ep);
    if (!link->server && !peer_host.empty()) {
        (void)wolfSSL_UseSNI(link->ep.ssl, WOLFSSL_SNI_HOST_NAME, peer_host.c_str(),
                             static_cast<unsigned short>(peer_host.size()));
        (void)wolfSSL_check_domain_name(link->ep.ssl, peer_host.c_str());
    }
    FillRandom(link->ep.dcid.data, 8);
    link->ep.dcid.datalen = 8;
    FillRandom(link->scid.data, 8);
    link->scid.datalen = 8;
    link->path.local.addr = reinterpret_cast<ngtcp2_sockaddr*>(&link->ep.local);
    link->path.local.addrlen = sizeof link->ep.local;
    link->path.remote.addr = reinterpret_cast<ngtcp2_sockaddr*>(&link->ep.remote);
    link->path.remote.addrlen = sizeof link->ep.remote;
    ngtcp2_callbacks callbacks = Callbacks();
    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    static uint32_t versions[] = {NGTCP2_PROTO_VER_V1};
    settings.initial_ts = NowTs();
    settings.preferred_versions = versions;
    settings.preferred_versionslen = 1;
    settings.original_version = NGTCP2_PROTO_VER_V1;
    ngtcp2_transport_params params;
    ConfigureParams(&params);
    params.initial_scid = link->scid;
    int created = 0;
    if (link->server) {
        created = ngtcp2_conn_server_new(&link->ep.conn, &link->ep.dcid, &link->scid, &link->path,
                                         NGTCP2_PROTO_VER_V1, &callbacks, &settings, &params, nullptr,
                                         &link->ep);
    } else {
        created = ngtcp2_conn_client_new(&link->ep.conn, &link->ep.dcid, &link->scid, &link->path,
                                         NGTCP2_PROTO_VER_V1, &callbacks, &settings, &params, nullptr,
                                         &link->ep);
    }
    if (created != 0 || link->ep.conn == nullptr) {
        if (error != nullptr) *error = "ngtcp2 连接创建失败";
        Close();
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (ngtcp2_conn_get_handshake_completed(link->ep.conn) == 0 &&
           std::chrono::steady_clock::now() < deadline) {
        if (!FlushQuic(link, error) || !DrainQuic(link, error)) {
            Close();
            return false;
        }
        pollfd pfd{};
        pfd.fd = link->ep.fd;
        pfd.events = POLLIN;
        ::poll(&pfd, 1, 20);
    }
    if (ngtcp2_conn_get_handshake_completed(link->ep.conn) == 0) {
        if (error != nullptr) *error = "没有 QUIC 对端";
        Close();
        return false;
    }
    if (!link->server && (insecure == nullptr || insecure[0] != '1')) {
        WOLFSSL_X509* cert = wolfSSL_get_peer_certificate(link->ep.ssl);
        if (cert == nullptr) {
            if (error != nullptr) *error = "QUIC 对端没有证书";
            Close();
            return false;
        }
        wolfSSL_X509_free(cert);
        const long verify = wolfSSL_get_verify_result(link->ep.ssl);
        if (verify != 0) {
            if (error != nullptr) *error = "QUIC 主机名或证书校验失败";
            Close();
            return false;
        }
    }
    return true;
}

bool QuicLink::Send(const void* data, size_t len, bool datagram, std::string* error) {
    auto* link = static_cast<QuicLinkImpl*>(impl_);
    if (link == nullptr || link->ep.conn == nullptr || data == nullptr || len == 0) {
        return false;
    }
    uint8_t buf[1500];
    ngtcp2_pkt_info pi{};
    ngtcp2_vec vec;
    vec.base = const_cast<uint8_t*>(static_cast<const uint8_t*>(data));
    vec.len = len;
    ngtcp2_ssize n = 0;
    if (datagram) {
        int accepted = 0;
        n = ngtcp2_conn_writev_datagram(link->ep.conn, &link->path, &pi, buf, sizeof buf, &accepted,
                                        NGTCP2_WRITE_DATAGRAM_FLAG_NONE, 1, &vec, 1, NowTs());
        if (n < 0 || accepted == 0) {
            if (error != nullptr) *error = "DATAGRAM 写失败";
            return false;
        }
    } else {
        int64_t stream_id = -1;
        if (ngtcp2_conn_open_bidi_stream(link->ep.conn, &stream_id, nullptr) != 0) {
            if (error != nullptr) *error = "queue 通道打不开流";
            return false;
        }
        ngtcp2_ssize accepted = 0;
        n = ngtcp2_conn_writev_stream(link->ep.conn, &link->path, &pi, buf, sizeof buf, &accepted,
                                      NGTCP2_WRITE_STREAM_FLAG_FIN, stream_id, &vec, 1, NowTs());
        if (n < 0 || accepted != static_cast<ngtcp2_ssize>(len)) {
            if (error != nullptr) *error = "流写失败";
            return false;
        }
    }
    if (n > 0) {
        const ssize_t sent =
            ::sendto(link->ep.fd, buf, static_cast<size_t>(n), 0,
                     reinterpret_cast<sockaddr*>(&link->ep.remote), sizeof link->ep.remote);
        if (sent < 0) {
            return false;
        }
    }
    return FlushQuic(link, error);
}

bool QuicLink::Receive(std::vector<uint8_t>* out) {
    auto* link = static_cast<QuicLinkImpl*>(impl_);
    if (link == nullptr || out == nullptr) {
        return false;
    }
    std::string ignore;
    (void)DrainQuic(link, &ignore);
    (void)FlushQuic(link, &ignore);
    if (link->ep.inbox.empty()) {
        return false;
    }
    *out = std::move(link->ep.inbox.front());
    link->ep.inbox.pop_front();
    return true;
}

void QuicLink::Close() {
    auto* link = static_cast<QuicLinkImpl*>(impl_);
    if (link == nullptr) {
        return;
    }
    if (link->ep.conn != nullptr) {
        ngtcp2_conn_del(link->ep.conn);
    }
    if (link->ep.ssl != nullptr) {
        wolfSSL_free(link->ep.ssl);
    }
    if (link->ctx != nullptr) {
        wolfSSL_CTX_free(link->ctx);
    }
    if (link->ep.fd >= 0) {
        ::close(link->ep.fd);
    }
    delete link;
    impl_ = nullptr;
}

}  // namespace keel::net
