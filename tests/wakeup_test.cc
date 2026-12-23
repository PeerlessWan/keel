// 跨进程「睡眠—唤醒」往返延迟实测。
//
// 与 shm_rtt_test 的区别：
//   shm_rtt_test  两端全程自旋，测的是**缓存一致性往返**（0.4 µs）
//   本测试        两端真正睡在信号量上，测的是**内核唤醒路径**（微秒级）
//
// 后者才是 M-LAT-01 的真实对手：环形缓冲本身只要几十纳秒，
// 但"把对方从睡眠中叫醒"要走内核 + 调度器。
//
// 拓扑：父 --Signal(req)--> 子 Sleep→Wake→读→写→Signal(ack) --> 父 Sleep→Wake
// 因此一次 RTT 包含**两次唤醒**；报告里同时给出单次唤醒的估算值。

#include "keel/dp/ring.h"
#include "keel/pal/notify.h"
#include "keel/pal/shm.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <sys/wait.h>
#include <unistd.h>

namespace {

constexpr size_t kSlots = 8;
constexpr size_t kSlotSize = 64;
constexpr size_t kReaders = 2;
constexpr uint64_t kRounds = 5000;
constexpr uint64_t kTimeoutNs = 2000ull * 1000 * 1000;

struct Message {
    uint64_t seq;
    uint64_t t0_ns;
};

void Encode(const Message& m, void* buf) {
    std::memset(buf, 0, kSlotSize);
    std::memcpy(buf, &m, sizeof(m));
}

Message Decode(const void* buf) {
    Message m{};
    std::memcpy(&m, buf, sizeof(m));
    return m;
}

long ProcessId() {
    return static_cast<long>(::getpid());
}

int RunChild(const std::string& req_name, const std::string& ack_name) {
    const size_t bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);

    std::optional<keel::pal::ShmSegment> req_seg, ack_seg;
    std::optional<keel::pal::Notifier> req_sig, ack_sig;
    for (int i = 0; i < 300; ++i) {
        req_seg = keel::pal::ShmSegment::Open(req_name, bytes);
        ack_seg = keel::pal::ShmSegment::Open(ack_name, bytes);
        req_sig = keel::pal::Notifier::Open(req_name + ".sig");
        ack_sig = keel::pal::Notifier::Open(ack_name + ".sig");
        if (req_seg && ack_seg && req_sig && ack_sig)
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (!req_seg || !ack_seg || !req_sig || !ack_sig) {
        std::printf("[child] open failed\n");
        return 2;
    }

    keel::dp::Ring req(req_seg->data(), req_seg->size(), kSlots, kSlotSize, kReaders, false);
    keel::dp::Ring ack(ack_seg->data(), ack_seg->size(), kSlots, kSlotSize, kReaders, false);
    auto me = req.AttachReader();
    if (!me.has_value()) {
        std::printf("[child] attach failed\n");
        return 3;
    }

    uint8_t in[kSlotSize] = {};
    uint64_t handled = 0;

    while (handled < kRounds) {
        if (!req_sig->Wait(kTimeoutNs)) {
            std::printf("[child] wait timeout at %llu\n", static_cast<unsigned long long>(handled));
            return 4;
        }
        // 一次信号可能对应多条消息：排空到空为止，减少往返次数。
        while (true) {
            uint64_t seq = 0;
            const auto st = req.ReadNext(*me, in, sizeof(in), &seq);
            if (st != keel::dp::ReadStatus::kOk)
                break;
            while (true) {
                const auto ps = ack.Publish(in, kSlotSize, keel::dp::Overwrite::kForbid);
                if (ps == keel::dp::PublishStatus::kOk)
                    break;
                if (ps == keel::dp::PublishStatus::kFull) {
                    std::this_thread::yield();
                    continue;
                }
                std::printf("[child] ack publish failed\n");
                return 5;
            }
            ack_sig->Signal();
            ++handled;
        }
    }

    std::printf("[child] handled %llu rounds\n", static_cast<unsigned long long>(handled));
    return 0;
}

struct Child {
    pid_t pid = -1;
    bool ok = false;
    bool Start(const char* exe, const std::string& a, const std::string& b) {
        pid = ::fork();
        if (pid < 0)
            return false;
        if (pid == 0) {
            ::execl(exe, exe, "child", a.c_str(), b.c_str(), static_cast<char*>(nullptr));
            ::_exit(127);
        }
        ok = true;
        return true;
    }
    int Wait() {
        if (!ok)
            return -1;
        int status = 0;
        ::waitpid(pid, &status, 0);
        return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    }
};

int RunParent(const char* exe) {
    const std::string base =
        "keel_wake_" + std::to_string(static_cast<long long>(ProcessId())) + "_" +
        std::to_string(
            static_cast<long long>(std::chrono::steady_clock::now().time_since_epoch().count()));
    const std::string req_name = base + "_req";
    const std::string ack_name = base + "_ack";

    const size_t bytes = keel::dp::Ring::RequiredBytes(kSlots, kSlotSize, kReaders);
    auto req_seg = keel::pal::ShmSegment::Create(req_name, bytes);
    auto ack_seg = keel::pal::ShmSegment::Create(ack_name, bytes);
    auto req_sig = keel::pal::Notifier::Create(req_name + ".sig");
    auto ack_sig = keel::pal::Notifier::Create(ack_name + ".sig");
    if (!req_seg || !ack_seg || !req_sig || !ack_sig) {
        std::printf("[parent] create failed\n");
        return 2;
    }

    keel::dp::Ring req(req_seg->data(), req_seg->size(), kSlots, kSlotSize, kReaders, true);
    keel::dp::Ring ack(ack_seg->data(), ack_seg->size(), kSlots, kSlotSize, kReaders, true);

    Child child;
    if (!child.Start(exe, req_name, ack_name)) {
        std::printf("[parent] spawn failed\n");
        return 3;
    }

    auto me = ack.AttachReader();
    if (!me.has_value()) {
        std::printf("[parent] attach failed\n");
        return 4;
    }

    const auto hs = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (req.attached_readers() == 0) {
        if (std::chrono::steady_clock::now() > hs) {
            std::printf("[parent] child never attached\n");
            return 5;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    std::vector<uint64_t> samples;
    samples.reserve(kRounds);
    uint8_t buf[kSlotSize] = {};
    uint8_t in[kSlotSize] = {};

    auto now_ns = []() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    };

    for (uint64_t seq = 0; seq < kRounds; ++seq) {
        Message m{};
        m.seq = seq;
        m.t0_ns = now_ns();
        Encode(m, buf);

        while (true) {
            const auto st = req.Publish(buf, kSlotSize, keel::dp::Overwrite::kForbid);
            if (st == keel::dp::PublishStatus::kOk)
                break;
            if (st == keel::dp::PublishStatus::kFull) {
                std::this_thread::yield();
                continue;
            }
            std::printf("[parent] publish failed\n");
            return 6;
        }
        req_sig->Signal();

        // 睡到 ack
        if (!ack_sig->Wait(kTimeoutNs)) {
            std::printf("[parent] ack timeout at %llu\n", static_cast<unsigned long long>(seq));
            return 7;
        }
        uint64_t aseq = 0;
        while (ack.ReadNext(*me, in, sizeof(in), &aseq) == keel::dp::ReadStatus::kOk) {
            const Message r = Decode(in);
            const uint64_t now = now_ns();
            if (r.seq == seq && now > r.t0_ns)
                samples.push_back(now - r.t0_ns);
        }
    }

    const int code = child.Wait();

    if (samples.empty()) {
        std::printf("[parent] no samples\n");
        return 8;
    }
    std::sort(samples.begin(), samples.end());
    auto pct = [&](double p) { return samples[static_cast<size_t>(p * (samples.size() - 1))]; };

    std::printf("\n=== cross-process round-trip WITH sleep/wakeup ===\n");
    std::printf("rounds        : %zu\n", samples.size());
    std::printf("p50           : %.2f us\n", pct(0.50) / 1000.0);
    std::printf("p90           : %.2f us\n", pct(0.90) / 1000.0);
    std::printf("p99           : %.2f us\n", pct(0.99) / 1000.0);
    std::printf("max           : %.2f us\n", samples.back() / 1000.0);
    std::printf("half (1 wake) : p50 %.2f us / p99 %.2f us   <- 粗估，含单向传输\n",
                pct(0.50) / 2000.0, pct(0.99) / 2000.0);
    std::printf("conditions    : 2 processes, named semaphore, no affinity, Release\n");
    std::printf("child exit    : %d\n", code);

    return code == 0 ? 0 : 9;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && std::strcmp(argv[1], "child") == 0)
        return RunChild(argv[2], argv[3]);
    return RunParent(argv[0]);
}
