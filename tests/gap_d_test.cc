// Phase D：会话对会话。尽力、可靠、大于 MTU。对端不在这里假装通过。

#include "keel/net/rtps_session.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace {

int g_failures = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

void TestMultiSubmessage() {
    std::printf("multi submessage\n");
    std::array<uint8_t, 12> prefix{};
    prefix[0] = 1;
    keel::net::RtpsSession session(prefix);
    keel::net::MessageBuilder builder(session.header());
    builder.InfoTs(12, 34);
    uint8_t dst[12] = {};
    dst[1] = 9;
    builder.InfoDst(dst);
    builder.Pad(4);
    const char payload[] = "best";
    CHECK(builder.Data(1, payload, 4, 0x102));
    keel::net::ParsedMessage parsed;
    CHECK(keel::net::ParseMessage(builder.bytes().data(), builder.bytes().size(), &parsed));
    CHECK(parsed.has_ts);
    CHECK(parsed.info_ts_sec == 12);
    bool saw_data = false;
    bool saw_dst = false;
    bool saw_pad = false;
    for (const auto& sm : parsed.submessages) {
        if (sm.id == keel::net::kSmPad) saw_pad = true;
        if (sm.has_dst && sm.dst_prefix[1] == 9) saw_dst = true;
        if (sm.id == keel::rtps::kSubmessageIdData) {
            saw_data = true;
            CHECK(sm.writer_id == 0x102);
            CHECK(sm.payload.size() == 4);
            CHECK(std::memcmp(sm.payload.data(), "best", 4) == 0);
        }
    }
    CHECK(saw_data && saw_dst && saw_pad);
    const auto& wire = builder.bytes();
    bool saw_entity = false;
    for (size_t i = 0; i + 4 <= wire.size(); ++i) {
        if (wire[i] == 0x00 && wire[i + 1] == 0x00 && wire[i + 2] == 0x01 && wire[i + 3] == 0x02) {
            saw_entity = true;
            break;
        }
    }
    CHECK(saw_entity);
    bool saw_d_flag = false;
    for (size_t i = 0; i + 2 <= wire.size(); ++i) {
        if (wire[i] == keel::rtps::kSubmessageIdData && (wire[i + 1] & 0x04) != 0) {
            saw_d_flag = true;
            break;
        }
    }
    CHECK(saw_d_flag);
}

void TestSpdpLease() {
    std::printf("spdp lease\n");
    std::array<uint8_t, 12> prefix{};
    prefix[2] = 7;
    keel::net::RtpsSession session(prefix);
    keel::rtps::ParticipantProxyData self;
    self.guid_prefix = prefix;
    self.domain_id = 0;
    self.lease_duration.seconds = 1;
    self.vendor_id = {0x01, 0xF0};
    const auto frame = session.Announce(self, 1);
    CHECK(!frame.empty());
    session.NoteSpdp(frame.data(), frame.size(), 1000);
    CHECK(session.participants() == 1);
    CHECK(session.Expire(1000 + 500000000ull) == 0);
    CHECK(session.Expire(1000 + 2000000000ull) == 1);
    CHECK(session.participants() == 0);
}

void TestSedp() {
    std::printf("sedp match\n");
    std::array<uint8_t, 12> prefix{};
    keel::net::RtpsSession session(prefix);
    session.AddLocal({"scan", "Pose", true, {}});
    CHECK(session.NoteRemote({"scan", "Pose", false, {}}));
    CHECK(session.matches() == 1);
    CHECK(!session.NoteRemote({"scan", "Other", false, {}}));
    CHECK(session.match_failures() == 1);
}

void TestReliableAndFrag() {
    std::printf("reliable and frag\n");
    std::array<uint8_t, 12> prefix{};
    keel::net::RtpsSession session(prefix, /*cache=*/2, /*mtu=*/40);
    char payload[16];
    std::memset(payload, 1, sizeof payload);
    CHECK(!session.WriteReliable(payload, sizeof payload, 1).empty());
    CHECK(!session.WriteReliable(payload, sizeof payload, 1).empty());
    CHECK(session.WriteReliable(payload, sizeof payload, 1).empty());
    CHECK(session.send_failures() == 1);
    session.OnAck(2);
    CHECK(session.cached() == 1);
    const auto gap = session.GapFor(3, 4, 1);
    keel::net::ParsedMessage gap_msg;
    CHECK(keel::net::ParseMessage(gap.data(), gap.size(), &gap_msg));

    std::string big(100, 'Q');
    const auto frag = session.WriteReliable(big.data(), big.size(), 1);
    CHECK(!frag.empty());
    keel::net::ParsedMessage parsed;
    CHECK(keel::net::ParseMessage(frag.data(), frag.size(), &parsed));
    std::vector<uint8_t> sample;
    CHECK(session.Reassemble(parsed, &sample));
    CHECK(sample.size() == 100);
    CHECK(sample[0] == 'Q');
}

void TestInlineQos() {
    std::printf("inline qos\n");
    std::array<uint8_t, 12> prefix{};
    keel::net::MessageBuilder builder(keel::net::RtpsSession(prefix).header());
    const char payload[] = "qos";
    CHECK(builder.DataQos(3, payload, 3, 1, true, 10000000));
    keel::net::ParsedMessage parsed;
    CHECK(keel::net::ParseMessage(builder.bytes().data(), builder.bytes().size(), &parsed));
    CHECK(!parsed.submessages.empty());
    CHECK(parsed.submessages[0].inline_qos);
    CHECK(parsed.submessages[0].reliable);
    CHECK(parsed.submessages[0].deadline_ns == 10000000);
    CHECK(parsed.submessages[0].payload.size() == 3);
}

}  // namespace

int main() {
    TestMultiSubmessage();
    TestSpdpLease();
    TestSedp();
    TestReliableAndFrag();
    TestInlineQos();
    if (g_failures != 0) {
        std::printf("%d failure(s)\n", g_failures);
        return 1;
    }
    std::printf("gap_d_test ok\n");
    return 0;
}
