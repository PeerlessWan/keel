#include "keel/runtime.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <string>

namespace {

class BlobSource final : public keel::Component {
public:
    explicit BlobSource(keel::ComponentContext& ctx) : ctx_(ctx) {}

    bool Step() override {
        if (ctx_.ShouldAbort()) return false;
        if (pub_ == nullptr) {
            pub_ = ctx_.Publish("scan");
            if (pub_ == nullptr) return false;
        }
        if (step_ == 30) {
            char small[64];
            std::memset(small, 0x11, sizeof small);
            (void)pub_->Publish(small, sizeof small);
        }
        if (step_ == 60) {
            char big[4096];
            std::memset(big, 0x22, sizeof big);
            (void)pub_->Publish(big, sizeof big);
        }
        ++step_;
        return true;
    }

private:
    keel::ComponentContext& ctx_;
    keel::Publisher* pub_ = nullptr;
    int step_ = 0;
};

class BlobSink final : public keel::Component {
public:
    explicit BlobSink(keel::ComponentContext& ctx) : ctx_(ctx) {}

    bool Step() override {
        if (ctx_.ShouldAbort()) return false;
        if (sub_ == nullptr) {
            sub_ = ctx_.Subscribe("scan");
            if (sub_ == nullptr) return false;
        }
        uint8_t buf[4096];
        size_t n = 0;
        if (sub_->Read(buf, sizeof buf, nullptr, &n) == keel::dp::ReadStatus::kOk) {
            if (n == 64 && buf[0] == 0x11) saw_small_ = true;
            if (n == 4096 && buf[0] == 0x22) saw_big_ = true;
        }
        if (saw_small_ && saw_big_ && !wrote_) {
            std::ofstream out("/tmp/keel-udp-eye.txt");
            out << "64 4096\n";
            wrote_ = true;
        }
        return true;
    }

private:
    keel::ComponentContext& ctx_;
    keel::Subscriber* sub_ = nullptr;
    bool saw_small_ = false;
    bool saw_big_ = false;
    bool wrote_ = false;
};

std::unique_ptr<keel::Component> MakeSource(const keel::runtime::ComponentBuildInput& input) {
    return std::make_unique<BlobSource>(input.ctx);
}

std::unique_ptr<keel::Component> MakeSink(const keel::runtime::ComponentBuildInput& input) {
    return std::make_unique<BlobSink>(input.ctx);
}

}  // namespace

extern "C" uint64_t keel_runtime_plugin_abi() { return keel::runtime::kPluginAbi; }

extern "C" uint64_t keel_runtime_plugin_layout() {
    return keel::runtime::kPluginLayoutFingerprint;
}

extern "C" void keel_runtime_register(keel::runtime::ComponentRegistry& registry) {
    (void)registry.Register("cam", MakeSource);
    (void)registry.Register("eye", MakeSink);
}
