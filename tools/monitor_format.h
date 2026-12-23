// keel-monitor 用的布局打印。认 keel-gen 的 manifest.json（format
// keel.kidl.manifest.v1）：通道名 -> 类型名 -> 字段表。没有对应类型时调用方打十六进制。

#pragma once

#include <cctype>
#include <cstdint>
#include <map>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace keel {
namespace monitor {

struct FieldView {
    std::string name;
    uint32_t offset = 0;
    uint32_t size = 0;
    std::string type;
};

struct Manifest {
    std::map<std::string, std::string> channel_type;
    std::map<std::string, std::vector<FieldView>> types;
};

namespace detail {

struct Json {
    enum class Kind { kNull, kString, kNumber, kObject, kArray };
    Kind kind = Kind::kNull;
    std::string text;
    double number = 0;
    std::map<std::string, Json> object;
    std::vector<Json> array;
};

class Parser {
public:
    explicit Parser(const std::string& text) : text_(text) {}

    bool Parse(Json* out, std::string* error) {
        Skip();
        if (!Value(out)) {
            if (error != nullptr) {
                *error = "manifest 不是合法的 JSON（位置 " + std::to_string(index_) + "）";
            }
            return false;
        }
        Skip();
        if (index_ != text_.size()) {
            if (error != nullptr) {
                *error = "manifest 在 JSON 值之后还有多余内容";
            }
            return false;
        }
        return true;
    }

private:
    void Skip() {
        while (index_ < text_.size() &&
               std::isspace(static_cast<unsigned char>(text_[index_])) != 0) {
            ++index_;
        }
    }

    bool Value(Json* out) {
        Skip();
        if (index_ >= text_.size()) {
            return false;
        }
        const char c = text_[index_];
        if (c == '{') {
            return Object(out);
        }
        if (c == '[') {
            return Array(out);
        }
        if (c == '"') {
            out->kind = Json::Kind::kString;
            return String(&out->text);
        }
        if (c == '-' || std::isdigit(static_cast<unsigned char>(c)) != 0) {
            return Number(out);
        }
        if (text_.compare(index_, 4, "true") == 0 || text_.compare(index_, 5, "false") == 0 ||
            text_.compare(index_, 4, "null") == 0) {
            const size_t n = c == 'f' ? 5 : 4;
            index_ += n;
            out->kind = Json::Kind::kNull;
            return true;
        }
        return false;
    }

    bool Object(Json* out) {
        ++index_;
        out->kind = Json::Kind::kObject;
        Skip();
        if (Consume('}')) {
            return true;
        }
        while (index_ < text_.size()) {
            Skip();
            std::string key;
            if (!String(&key)) {
                return false;
            }
            Skip();
            if (!Consume(':')) {
                return false;
            }
            Json child;
            if (!Value(&child)) {
                return false;
            }
            out->object.emplace(std::move(key), std::move(child));
            Skip();
            if (Consume('}')) {
                return true;
            }
            if (!Consume(',')) {
                return false;
            }
        }
        return false;
    }

    bool Array(Json* out) {
        ++index_;
        out->kind = Json::Kind::kArray;
        Skip();
        if (Consume(']')) {
            return true;
        }
        while (index_ < text_.size()) {
            Json child;
            if (!Value(&child)) {
                return false;
            }
            out->array.push_back(std::move(child));
            Skip();
            if (Consume(']')) {
                return true;
            }
            if (!Consume(',')) {
                return false;
            }
        }
        return false;
    }

    bool String(std::string* out) {
        if (!Consume('"')) {
            return false;
        }
        out->clear();
        while (index_ < text_.size()) {
            const char c = text_[index_++];
            if (c == '"') {
                return true;
            }
            if (c == '\\' && index_ < text_.size()) {
                const char e = text_[index_++];
                out->push_back(e == 'n' ? '\n' : e);
                continue;
            }
            out->push_back(c);
        }
        return false;
    }

    bool Number(Json* out) {
        const size_t begin = index_;
        if (text_[index_] == '-') {
            ++index_;
        }
        while (index_ < text_.size() &&
               (std::isdigit(static_cast<unsigned char>(text_[index_])) != 0 ||
                text_[index_] == '.')) {
            ++index_;
        }
        try {
            out->number = std::stod(text_.substr(begin, index_ - begin));
        } catch (...) {
            return false;
        }
        out->kind = Json::Kind::kNumber;
        out->text = text_.substr(begin, index_ - begin);
        return true;
    }

    bool Consume(char expect) {
        if (index_ < text_.size() && text_[index_] == expect) {
            ++index_;
            return true;
        }
        return false;
    }

    const std::string& text_;
    size_t index_ = 0;
};

inline const Json* Find(const Json& object, const char* key) {
    if (object.kind != Json::Kind::kObject) {
        return nullptr;
    }
    const auto it = object.object.find(key);
    return it == object.object.end() ? nullptr : &it->second;
}

inline uint64_t LoadLe(const uint8_t* data, uint32_t size) {
    uint64_t value = 0;
    for (uint32_t i = 0; i < size && i < 8; ++i) {
        value |= static_cast<uint64_t>(data[i]) << (8 * i);
    }
    return value;
}

inline std::string HexBytes(const uint8_t* data, size_t len) {
    static const char* kDigits = "0123456789abcdef";
    std::string out;
    const size_t shown = len < 64 ? len : 64;
    out.reserve(shown * 3);
    for (size_t i = 0; i < shown; ++i) {
        if (i != 0) {
            out.push_back(' ');
        }
        out.push_back(kDigits[data[i] >> 4]);
        out.push_back(kDigits[data[i] & 0x0f]);
    }
    if (len > shown) {
        out += " ...";
    }
    return out;
}

}  // namespace detail

/// 读一份 keel-gen manifest。失败时 error 里是一句人话。
inline bool LoadManifest(const std::string& text, Manifest* out, std::string* error) {
    detail::Json root;
    detail::Parser parser(text);
    if (!parser.Parse(&root, error)) {
        return false;
    }
    const detail::Json* format = detail::Find(root, "format");
    if (format == nullptr || format->kind != detail::Json::Kind::kString ||
        format->text != "keel.kidl.manifest.v1") {
        if (error != nullptr) {
            *error = "manifest 的 format 必须是 keel.kidl.manifest.v1";
        }
        return false;
    }
    out->channel_type.clear();
    out->types.clear();
    if (const detail::Json* channels = detail::Find(root, "channels")) {
        if (channels->kind == detail::Json::Kind::kObject) {
            for (const auto& entry : channels->object) {
                const detail::Json* type = detail::Find(entry.second, "type");
                if (type != nullptr && type->kind == detail::Json::Kind::kString &&
                    !type->text.empty()) {
                    out->channel_type[entry.first] = type->text;
                }
            }
        }
    }
    if (const detail::Json* types = detail::Find(root, "types")) {
        if (types->kind == detail::Json::Kind::kObject) {
            for (const auto& entry : types->object) {
                const detail::Json* fields = detail::Find(entry.second, "fields");
                if (fields == nullptr || fields->kind != detail::Json::Kind::kArray) {
                    continue;
                }
                std::vector<FieldView> table;
                for (const detail::Json& field : fields->array) {
                    const detail::Json* name = detail::Find(field, "name");
                    const detail::Json* offset = detail::Find(field, "offset");
                    const detail::Json* size = detail::Find(field, "size");
                    const detail::Json* type = detail::Find(field, "type");
                    if (name == nullptr || offset == nullptr || size == nullptr ||
                        name->kind != detail::Json::Kind::kString ||
                        offset->kind != detail::Json::Kind::kNumber ||
                        size->kind != detail::Json::Kind::kNumber) {
                        continue;
                    }
                    FieldView view;
                    view.name = name->text;
                    view.offset = static_cast<uint32_t>(offset->number);
                    view.size = static_cast<uint32_t>(size->number);
                    if (type != nullptr && type->kind == detail::Json::Kind::kString) {
                        view.type = type->text;
                    }
                    table.push_back(std::move(view));
                }
                out->types[entry.first] = std::move(table);
            }
        }
    }
    return true;
}

/// 按字段表打印一帧。字段越出缓冲时返回空串，调用方改打十六进制。
inline std::string FormatFields(const std::vector<FieldView>& fields, const uint8_t* data,
                                size_t len) {
    if (fields.empty() || data == nullptr) {
        return {};
    }
    std::ostringstream out;
    for (const FieldView& field : fields) {
        if (field.size == 0 ||
            static_cast<size_t>(field.offset) + static_cast<size_t>(field.size) > len) {
            return {};
        }
        const uint8_t* bytes = data + field.offset;
        out << "  " << field.name << " = ";
        const bool is_signed = field.type.rfind("int", 0) == 0 && field.type.rfind("uint", 0) != 0;
        if (field.size <= 8 && (field.type.find("int") != std::string::npos || field.type.empty() ||
                                field.type == "byte")) {
            const uint64_t raw = detail::LoadLe(bytes, field.size);
            if (is_signed && field.size < 8) {
                const uint32_t bits = field.size * 8;
                const uint64_t sign = 1ull << (bits - 1);
                if ((raw & sign) != 0) {
                    const int64_t negative =
                        static_cast<int64_t>(raw | (~0ull << bits));
                    out << negative;
                } else {
                    out << static_cast<int64_t>(raw);
                }
            } else if (is_signed && field.size == 8) {
                out << static_cast<int64_t>(raw);
            } else {
                out << raw;
            }
        } else {
            out << detail::HexBytes(bytes, field.size);
        }
        if (!field.type.empty()) {
            out << "  (" << field.type << ")";
        }
        out << "\n";
    }
    return out.str();
}

inline std::string FormatHex(const uint8_t* data, size_t len) {
    std::ostringstream out;
    out << "  槽长 " << len << " B\n  " << detail::HexBytes(data, len) << "\n";
    return out.str();
}

/// 有 manifest 且通道对得上类型时按字段打，否则按槽长打十六进制。
inline std::string FormatFrame(const Manifest* manifest, const std::string& channel,
                               const uint8_t* data, size_t len) {
    if (manifest != nullptr) {
        const auto type = manifest->channel_type.find(channel);
        if (type != manifest->channel_type.end()) {
            const auto fields = manifest->types.find(type->second);
            if (fields != manifest->types.end()) {
                const std::string text = FormatFields(fields->second, data, len);
                if (!text.empty()) {
                    return text;
                }
            }
        }
    }
    return FormatHex(data, len);
}

}  // namespace monitor
}  // namespace keel
