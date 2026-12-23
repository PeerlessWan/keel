// keel 统一入口用的操作。不另写一套运行时。

#pragma once

#include "keel/channel.h"
#include "keel/deployment.h"
#include "keel/recorder.h"
#include "keel/yaml.h"

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

namespace keel::cli {

inline int ValidateText(const std::string& text, std::string* error) {
    const yaml::DeploymentResult parsed = yaml::ParseDeployment(text);
    if (!parsed.ok) {
        if (error) *error = yaml::Format(parsed.errors);
        return 3;
    }
    const std::vector<deploy::Diagnostic> diagnostics = deploy::Validate(parsed.deployment.graph);
    for (const deploy::Diagnostic& diagnostic : diagnostics) {
        if (diagnostic.level == deploy::Diagnostic::Level::kError) {
            if (error) *error = diagnostic.code + " " + diagnostic.message;
            return 3;
        }
    }
    return 0;
}

inline const char* McapUnavailable() {
    return "MCAP 写出失败";
}

inline void McapAppendU16(std::vector<uint8_t>* out, uint16_t value) {
    out->push_back(static_cast<uint8_t>(value));
    out->push_back(static_cast<uint8_t>(value >> 8));
}

inline void McapAppendU32(std::vector<uint8_t>* out, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        out->push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

inline void McapAppendU64(std::vector<uint8_t>* out, uint64_t value) {
    for (int i = 0; i < 8; ++i) {
        out->push_back(static_cast<uint8_t>(value >> (8 * i)));
    }
}

inline void McapAppendString(std::vector<uint8_t>* out, const std::string& text) {
    McapAppendU32(out, static_cast<uint32_t>(text.size()));
    out->insert(out->end(), text.begin(), text.end());
}

inline void McapAppendRecord(std::vector<uint8_t>* file, uint8_t opcode,
                             const std::vector<uint8_t>& body) {
    file->push_back(opcode);
    McapAppendU64(file, body.size());
    file->insert(file->end(), body.begin(), body.end());
}

inline bool WriteMcap(const std::string& path, const std::string& channel, const void* data,
                      size_t len, uint64_t log_time_ns, std::string* error) {
    const uint8_t magic[8] = {0x89, 'M', 'C', 'A', 'P', '0', '\r', '\n'};
    std::vector<uint8_t> file(magic, magic + 8);
    std::vector<uint8_t> header;
    McapAppendString(&header, "");
    McapAppendString(&header, "keel");
    McapAppendRecord(&file, 0x01, header);
    std::vector<uint8_t> channel_rec;
    McapAppendU16(&channel_rec, 1);
    McapAppendU16(&channel_rec, 0);
    McapAppendString(&channel_rec, channel);
    McapAppendString(&channel_rec, "raw");
    McapAppendU32(&channel_rec, 0);
    McapAppendRecord(&file, 0x04, channel_rec);
    std::vector<uint8_t> message;
    McapAppendU16(&message, 1);
    McapAppendU32(&message, 1);
    McapAppendU64(&message, log_time_ns);
    McapAppendU64(&message, log_time_ns);
    const auto* bytes = static_cast<const uint8_t*>(data);
    if (bytes != nullptr && len != 0) {
        message.insert(message.end(), bytes, bytes + len);
    }
    McapAppendRecord(&file, 0x05, message);
    std::vector<uint8_t> footer;
    McapAppendU64(&footer, 0);
    McapAppendU64(&footer, 0);
    McapAppendU32(&footer, 0);
    McapAppendRecord(&file, 0x02, footer);
    file.insert(file.end(), magic, magic + 8);
    std::FILE* out = std::fopen(path.c_str(), "wb");
    if (out == nullptr) {
        if (error) *error = "无法创建 MCAP";
        return false;
    }
    const size_t wrote = std::fwrite(file.data(), 1, file.size(), out);
    std::fclose(out);
    if (wrote != file.size()) {
        if (error) *error = "MCAP 写入不完整";
        return false;
    }
    return true;
}

inline bool WriteKeelRec(const std::string& path, const void* data, size_t len, std::string* error) {
    Recorder::Options options;
    options.path = path;
    options.max_bytes = 0;
    auto recorder = Recorder::Create(options);
    if (recorder == nullptr) {
        if (error) *error = "无法创建 KEELREC";
        return false;
    }
    Record record;
    record.channel = "rec";
    record.payload.assign(static_cast<const uint8_t*>(data),
                          static_cast<const uint8_t*>(data) + len);
    if (!recorder->Append(record)) {
        if (error) *error = "KEELREC 写入失败";
        return false;
    }
    return true;
}

inline int EchoOnce(const std::string& channel, size_t payload, std::string* printed) {
    ChannelOptions options;
    options.name = channel;
    options.payload_bytes = payload;
    options.depth = 4;
    options.max_subscribers = 2;
    std::string error;
    auto subscriber = Subscriber::Open(options, &error);
    if (!subscriber) {
        if (printed) *printed = error.empty() ? "段不存在" : error;
        return 4;
    }
    std::vector<uint8_t> buf(payload);
    size_t n = 0;
    dp::ReadStatus status = dp::ReadStatus::kEmpty;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(300);
    while (std::chrono::steady_clock::now() < deadline) {
        status = subscriber->Read(buf.data(), buf.size(), nullptr, &n);
        if (status == dp::ReadStatus::kOk) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (status != dp::ReadStatus::kOk) {
        if (printed) *printed = "没有可读的帧";
        return 4;
    }
    if (printed) {
        printed->assign(reinterpret_cast<const char*>(buf.data()), n == 0 ? payload : n);
    }
    return 0;
}

inline int CountHz(const std::string& channel, size_t payload, int milliseconds, uint64_t* frames) {
    ChannelOptions options;
    options.name = channel;
    options.payload_bytes = payload;
    options.depth = 8;
    options.max_subscribers = 2;
    options.delivery = Delivery::kQueue;
    auto subscriber = Subscriber::Open(options);
    if (!subscriber) return 4;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(milliseconds);
    uint64_t n = 0;
    std::vector<uint8_t> buf(payload);
    while (std::chrono::steady_clock::now() < deadline) {
        if (subscriber->Read(buf.data(), buf.size()) == dp::ReadStatus::kOk) {
            ++n;
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    if (frames) *frames = n;
    return 0;
}

}  // namespace keel::cli
