// 本轮缺口：LET 反馈环、discipline/TT、poll_mode、SOME/IP-TP、RTPS 安全子集、
// dma-buf 句柄、UDP 事件等待。

#include "keel/deployment.h"
#include "keel/device_handle.h"
#include "keel/let_epoch.h"
#include "keel/net/rtps_sec.h"
#include "keel/net/rtps_session.h"
#include "keel/net/someip.h"
#include "keel/net/udp.h"
#include "keel/runtime.h"

#include "keel/aead.h"
#include "keel/channel.h"
#include "keel/hsm.h"
#include "keel/net/ros_bridge.h"
#include "keel/pal/clock.h"
#include "keel/service.h"

#include <dlfcn.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <vector>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

keel::deploy::ChannelSpec Queue(const char* name) {
    keel::deploy::ChannelSpec channel;
    channel.name = name;
    channel.payload_bytes = 8;
    channel.history = 8;
    channel.delivery = keel::deploy::Delivery::kQueue;
    channel.subscribers = 1;
    return channel;
}

keel::deploy::ComponentSpec Comp(const char* name, const char* process, bool let) {
    keel::deploy::ComponentSpec component;
    component.name = name;
    component.process = process;
    component.period_ms = 10;
    component.wcet_us = 100;
    component.let = let;
    component.jitter_bound_ms = 10;
    return component;
}

void TestLetFeedbackAndCombinatorial() {
    keel::deploy::GraphSpec feedback;
    feedback.cpu_threshold = 1.0;
    feedback.channels = {Queue("ab"), Queue("ba")};
    auto left = Comp("left", "p", true);
    left.inputs = {"ba"};
    left.outputs = {"ab"};
    auto right = Comp("right", "p", true);
    right.inputs = {"ab"};
    right.outputs = {"ba"};
    feedback.components = {left, right};
    bool cycle_error = false;
    bool feedback_warn = false;
    for (const auto& d : keel::deploy::Validate(feedback)) {
        if (d.code == "E_CYCLE") {
            cycle_error = true;
        }
        if (d.code == "W_LET_FEEDBACK_LOOP") {
            feedback_warn = true;
        }
    }
    CHECK(!cycle_error);
    CHECK(feedback_warn);

    keel::deploy::GraphSpec combo = feedback;
    combo.components[0].let = false;
    combo.components[1].let = false;
    bool combo_cycle = false;
    for (const auto& d : keel::deploy::Validate(combo)) {
        if (d.code == "E_CYCLE") {
            combo_cycle = true;
        }
    }
    CHECK(combo_cycle);
}

void TestDisciplineAndPoll() {
    keel::deploy::GraphSpec graph;
    graph.cpu_threshold = 1.0;
    graph.channels = {Queue("c")};
    auto producer = Comp("prod", "p", true);
    producer.outputs = {"c"};
    producer.latency_ms = 10;
    auto consumer = Comp("cons", "p", false);
    consumer.inputs = {"c"};
    consumer.discipline = "tt";
    consumer.period_ms = 10;
    graph.components = {producer, consumer};
    bool aligned_ok = true;
    for (const auto& d : keel::deploy::Validate(graph)) {
        if (d.code == "E_LET_TT_UNALIGNED") {
            aligned_ok = false;
        }
    }
    CHECK(aligned_ok);
    graph.components[1].period_ms = 7;
    bool unaligned = false;
    for (const auto& d : keel::deploy::Validate(graph)) {
        if (d.code == "E_LET_TT_UNALIGNED") {
            unaligned = true;
        }
    }
    CHECK(unaligned);

    keel::deploy::ExecutorSpec pool;
    pool.name = "workers";
    pool.type = "pool";
    pool.poll_mode = "spin";
    graph.executors = {pool};
    bool pool_spin = false;
    for (const auto& d : keel::deploy::Validate(graph)) {
        if (d.code == "E_POOL_SPIN") {
            pool_spin = true;
        }
    }
    CHECK(pool_spin);
}

void TestLetEpoch() {
    keel::LetEpoch epoch;
    std::string error;
    CHECK(epoch.OpenOrCreate(&error));
    const uint64_t start = epoch.PublishOrWait(123456789ull, 100000000ull, &error);
    CHECK(start == 123456789ull);
}

void TestSomeipTpAndSec() {
    keel::net::SomeipHeader header;
    header.service_id = 1;
    header.method_id = 2;
    std::vector<uint8_t> payload(2000, 7);
    std::vector<std::vector<uint8_t>> frames;
    CHECK(keel::net::EncodeSomeipTp(header, payload.data(), payload.size(), &frames));
    CHECK(frames.size() >= 2);
    keel::net::SomeipTpAssembly assembly;
    for (const auto& frame : frames) {
        CHECK(assembly.Push(frame.data(), frame.size()));
    }
    CHECK(assembly.complete);
    CHECK(assembly.bytes == payload);

    const uint8_t key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    const uint8_t plain[] = {'r', 't', 'p', 's'};
    std::vector<uint8_t> wrapped;
    CHECK(keel::net::WrapRtpsSecure(plain, sizeof plain, key, sizeof key, &wrapped));
    std::vector<uint8_t> back;
    CHECK(keel::net::UnwrapRtpsSecure(wrapped.data(), wrapped.size(), key, sizeof key, &back));
    CHECK(back.size() == sizeof plain);

    uint8_t nack[52] = {};
    nack[0] = 'R';
    nack[1] = 'T';
    nack[2] = 'P';
    nack[3] = 'S';
    nack[4] = 2;
    nack[5] = 3;
    nack[20] = keel::net::kSmNackFrag;
    nack[21] = 1;
    nack[22] = 28;
    keel::net::ParsedMessage parsed;
    CHECK(keel::net::ParseMessage(nack, sizeof nack, &parsed));
    CHECK(!parsed.submessages.empty());
    CHECK(parsed.submessages.back().id == keel::net::kSmNackFrag);
}

void PutLe16(std::vector<uint8_t>* out, uint16_t v) {
    out->push_back(static_cast<uint8_t>(v));
    out->push_back(static_cast<uint8_t>(v >> 8));
}
void PutLe32(std::vector<uint8_t>* out, uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        out->push_back(static_cast<uint8_t>(v >> (8 * i)));
    }
}
void PutSedpString(std::vector<uint8_t>* out, uint16_t pid, const std::string& text) {
    std::vector<uint8_t> value;
    PutLe32(&value, static_cast<uint32_t>(text.size() + 1));
    value.insert(value.end(), text.begin(), text.end());
    value.push_back(0);
    while ((value.size() % 4) != 0) {
        value.push_back(0);
    }
    PutLe16(out, pid);
    PutLe16(out, static_cast<uint16_t>(value.size()));
    out->insert(out->end(), value.begin(), value.end());
}

void TestSedpParse() {
    std::vector<uint8_t> payload = {0x00, 0x03, 0x00, 0x00};
    PutLe16(&payload, 0x8007);
    PutLe16(&payload, 4);
    payload.insert(payload.end(), {1, 0, 0, 0});
    PutSedpString(&payload, 0x0005, "rt/chatter");
    PutSedpString(&payload, 0x4007, "std_msgs::msg::dds_::String_");
    PutLe16(&payload, 0x0001);
    PutLe16(&payload, 0);
    keel::net::EndpointDesc remote;
    CHECK(keel::net::RtpsSession::ParseSedpEndpoint(payload, &remote));
    CHECK(remote.topic == "rt/chatter");
    CHECK(remote.type_name == "std_msgs::msg::dds_::String_");

    std::vector<uint8_t> qos = payload;
    PutLe16(&qos, 0x001A);
    PutLe16(&qos, 4);
    PutLe32(&qos, 2);
    PutLe16(&qos, 0x001D);
    PutLe16(&qos, 4);
    PutLe32(&qos, 1);
    keel::net::EndpointDesc qos_remote;
    CHECK(keel::net::RtpsSession::ParseSedpEndpoint(qos, &qos_remote) ||
          keel::net::RtpsSession::ParseSedpList(qos.data() + 4, qos.size() - 4,
                                                keel::rtps::Endianness::kLittle, &qos_remote));
}

void TestQosRejectAndCertAndEncrypt() {
    keel::net::EndpointDesc writer;
    writer.topic = "rt/chatter";
    writer.type_name = "std_msgs::msg::dds_::String_";
    writer.writer = true;
    writer.has_reliability = true;
    writer.reliable = false;
    keel::net::EndpointDesc reader = writer;
    reader.writer = false;
    reader.reliable = true;
    CHECK(!keel::net::QosCompatible(reader, writer));
    writer.reliable = true;
    CHECK(keel::net::QosCompatible(reader, writer));

    const char* cert_path = "/tmp/keel-dds-cert.pem";
    {
        std::FILE* fp = std::fopen(cert_path, "wb");
        CHECK(fp != nullptr);
        if (fp != nullptr) {
            std::fputs("CERT", fp);
            std::fclose(fp);
        }
    }
    uint8_t cert_key[16]{};
    CHECK(keel::net::LoadCertKey(cert_path, cert_key, sizeof cert_key));

    uint8_t key[16] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16};
    keel::ChannelOptions opts;
    opts.name = "gap.encrypt." + std::to_string(::getpid());
    opts.payload_bytes = 16;
    opts.depth = 4;
    opts.encrypt = true;
    opts.encrypt_key = reinterpret_cast<const std::byte*>(key);
    opts.encrypt_key_size = 16;
    auto pub = keel::Publisher::Create(opts);
    CHECK(pub.has_value());
    auto sub = keel::Subscriber::Open(opts);
    CHECK(sub.has_value());
    if (pub.has_value() && sub.has_value()) {
        uint8_t plain[16];
        std::memset(plain, 0x5A, sizeof plain);
        CHECK(pub->Publish(plain, sizeof plain));
        uint8_t out[16]{};
        CHECK(sub->Read(out, sizeof out) == keel::dp::ReadStatus::kOk);
        CHECK(std::memcmp(out, plain, sizeof plain) == 0);
        CHECK(!pub->LoanSlot(16).has_value());
    }

    keel::ChannelOptions missing = opts;
    missing.name = "gap.encrypt.nokey." + std::to_string(::getpid());
    missing.encrypt_key = nullptr;
    missing.encrypt_key_size = 0;
    CHECK(!keel::Publisher::Create(missing).has_value());

    uint8_t other[16] = {16, 15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1};
    keel::ChannelOptions wrong = opts;
    wrong.name = "gap.encrypt.wrong." + std::to_string(::getpid());
    auto wrong_pub = keel::Publisher::Create(wrong);
    CHECK(wrong_pub.has_value());
    wrong.encrypt_key = reinterpret_cast<const std::byte*>(other);
    auto wrong_sub = keel::Subscriber::Open(wrong);
    CHECK(wrong_sub.has_value());
    if (wrong_pub.has_value() && wrong_sub.has_value()) {
        uint8_t plain[16];
        std::memset(plain, 0x3C, sizeof plain);
        CHECK(wrong_pub->Publish(plain, sizeof plain));
        uint8_t out[16]{};
        CHECK(wrong_sub->Read(out, sizeof out) == keel::dp::ReadStatus::kCorrupt);
    }

    uint8_t nonce[keel::aead::kNonceSize]{};
    keel::aead::ChannelNonce("scan", 4, 7, nonce);
    uint8_t sealed[16 + keel::aead::kTagSize];
    uint8_t plain[16];
    std::memset(plain, 0x11, sizeof plain);
    CHECK(keel::aead::Seal(key, nonce, plain, sizeof plain, sealed, sizeof sealed));
    uint8_t opened[16]{};
    CHECK(keel::aead::Open(key, nonce, sealed, sizeof sealed, opened, sizeof opened));
    CHECK(std::memcmp(opened, plain, sizeof plain) == 0);
    sealed[0] ^= 0x01;
    CHECK(!keel::aead::Open(key, nonce, sealed, sizeof sealed, opened, sizeof opened));

    // RFC 8439 §2.8.2：用标准 32 B 密钥核对 ChaCha20-Poly1305 实现。
    uint8_t rfc_key[32];
    for (int i = 0; i < 32; ++i) {
        rfc_key[i] = static_cast<uint8_t>(0x80 + i);
    }
    const uint8_t rfc_nonce[12] = {0x07, 0x00, 0x00, 0x00, 0x40, 0x41,
                                   0x42, 0x43, 0x44, 0x45, 0x46, 0x47};
    const uint8_t rfc_aad[12] = {0x50, 0x51, 0x52, 0x53, 0xc0, 0xc1,
                                 0xc2, 0xc3, 0xc4, 0xc5, 0xc6, 0xc7};
    const char rfc_plain[] =
        "Ladies and Gentlemen of the class of '99: If I could offer you only one tip for the "
        "future, sunscreen would be it.";
    const size_t rfc_plain_len = sizeof(rfc_plain) - 1;
    uint8_t rfc_cipher[128];
    keel::aead::detail::ChaCha20Xor(rfc_key, 1, rfc_nonce,
                                    reinterpret_cast<const uint8_t*>(rfc_plain), rfc_cipher,
                                    rfc_plain_len);
    uint8_t rfc_tag[16];
    keel::aead::detail::MakeTag(rfc_key, rfc_nonce, rfc_aad, sizeof(rfc_aad), rfc_cipher,
                                rfc_plain_len, rfc_tag);
    const uint8_t rfc_expect_tag[16] = {0x1a, 0xe1, 0x0b, 0x59, 0x4f, 0x09, 0xe2, 0x6a,
                                        0x7e, 0x90, 0x2e, 0xcb, 0xd0, 0x60, 0x06, 0x91};
    CHECK(std::memcmp(rfc_tag, rfc_expect_tag, 16) == 0);
    const uint8_t rfc_expect_cipher0[4] = {0xd3, 0x1a, 0x8d, 0x34};
    CHECK(std::memcmp(rfc_cipher, rfc_expect_cipher0, 4) == 0);

    uint64_t phc = 0;
    if (!keel::pal::PhcAvailable()) {
        std::printf("SKIP phc\n");
    } else {
        CHECK(keel::pal::TryPhcNs(&phc));
    }

    uint8_t hsm_key[16]{};
    if (!keel::TryLoadPkcs11Key(hsm_key, sizeof hsm_key)) {
        std::printf("SKIP hsm\n");
    }
    CHECK(keel::net::RosRequestTopic("rq/addRequest"));
    CHECK(keel::net::RosServiceName("rq/addRequest") == "add");
}

void TestAckNackBitmap() {
    keel::rtps::Header header;
    header.guid_prefix = {0x01, 0xF0, 0x4B, 0, 0, 0, 0, 0, 1, 2, 3, 4};
    keel::net::MessageBuilder builder(header);
    builder.AckNack(1, 5, 0x1fu, keel::rtps::kEntityIdSedpPublicationsReader,
                    keel::rtps::kEntityIdSedpPublicationsWriter, 1);
    const auto& bytes = builder.bytes();
    CHECK(bytes.size() >= 20 + 4 + 28);
    const uint8_t* ack = bytes.data() + 20;
    CHECK(ack[0] == keel::net::kSmAckNack);
    CHECK(ack[1] == 0x01);
    CHECK(ack[2] == 28);
    CHECK(ack[3] == 0);
    // nbits=5、bit0..4 置位：小端 uint32 0xF8000000 → 00 00 00 f8
    CHECK(ack[4 + 20] == 0x00);
    CHECK(ack[4 + 21] == 0x00);
    CHECK(ack[4 + 22] == 0x00);
    CHECK(ack[4 + 23] == 0xf8);
    keel::net::ParsedMessage parsed;
    CHECK(keel::net::ParseMessage(bytes.data(), bytes.size(), &parsed));
    CHECK(!parsed.submessages.empty());
    CHECK(parsed.submessages.back().ack_base == 1);
    CHECK(parsed.submessages.back().ack_bits == 5);

    keel::net::MessageBuilder pre(header);
    pre.AckNack(0, 0, 0, keel::rtps::kEntityIdSedpPublicationsReader,
                keel::rtps::kEntityIdSedpPublicationsWriter, 2);
    const auto& pre_bytes = pre.bytes();
    CHECK(pre_bytes.size() == 20 + 4 + 24);
    CHECK(pre_bytes[20 + 2] == 24);
}

void TestDmaBufAndUdpWait() {
    if (!keel::DmaBufAvailable()) {
        std::printf("SKIP dma-buf\n");
    } else {
        int socks[2] = {-1, -1};
        CHECK(::socketpair(AF_UNIX, SOCK_STREAM, 0, socks) == 0);
        const int memfd = static_cast<int>(::syscall(__NR_memfd_create, "keel-gpu", 0));
        CHECK(memfd >= 0);
        CHECK(::ftruncate(memfd, 64) == 0);
        keel::DeviceHandle out;
        out.fd = memfd;
        out.size = 64;
        out.generation = 3;
        CHECK(keel::SendDeviceHandle(socks[1], out));
        keel::DeviceHandle in;
        CHECK(keel::RecvDeviceHandle(socks[0], &in));
        CHECK(in.generation == 3);
        CHECK(in.returns == 1);
        CHECK(keel::CheckGeneration(in, 3));
        void* mapped = keel::MapDmaBuf(in);
        CHECK(mapped != nullptr);
        if (mapped != nullptr) {
            static_cast<char*>(mapped)[0] = 'G';
            keel::UnmapDmaBuf(mapped, in.size);
        }
        int pipefd[2] = {-1, -1};
        CHECK(::pipe(pipefd) == 0);
        CHECK(::write(pipefd[1], "x", 1) == 1);
        CHECK(keel::WaitFence(pipefd[0], 50));
        ::close(pipefd[0]);
        ::close(pipefd[1]);
        if (in.fd >= 0) {
            ::close(in.fd);
        }
        ::close(memfd);
        ::close(socks[0]);
        ::close(socks[1]);
    }

    keel::net::UdpTransport udp;
    std::string error;
    CHECK(udp.Bind("127.0.0.1", 0, &error));
    CHECK(!udp.WaitReadable(1));
}

}  // namespace

int main() {
    TestLetFeedbackAndCombinatorial();
    TestDisciplineAndPoll();
    TestLetEpoch();
    TestSomeipTpAndSec();
    TestSedpParse();
    TestQosRejectAndCertAndEncrypt();
    TestAckNackBitmap();
    TestDmaBufAndUdpWait();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_round2_test ok\n");
    return 0;
}
