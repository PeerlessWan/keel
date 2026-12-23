// 类型布局只允许尾部追加。插字段、改已有字段的偏移或大小都拒绝。

#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace keel {

struct FieldLayout {
    std::string name;
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct TypeLayout {
    std::string name;
    uint64_t size = 0;
    uint64_t layout_hash = 0;
    std::vector<FieldLayout> fields;
};

inline bool AppendOnlyCompatible(const TypeLayout& older, const TypeLayout& newer, std::string* why) {
    if (older.name != newer.name) {
        if (why != nullptr) {
            *why = "类型名不同";
        }
        return false;
    }
    if (newer.fields.size() < older.fields.size()) {
        if (why != nullptr) {
            *why = "字段变少了";
        }
        return false;
    }
    for (size_t i = 0; i < older.fields.size(); ++i) {
        const FieldLayout& before = older.fields[i];
        const FieldLayout& after = newer.fields[i];
        if (before.name != after.name || before.offset != after.offset || before.size != after.size) {
            if (why != nullptr) {
                *why = "字段 " + before.name + " 的名字、偏移或大小变了";
            }
            return false;
        }
    }
    for (size_t i = older.fields.size(); i < newer.fields.size(); ++i) {
        if (newer.fields[i].offset < older.size) {
            if (why != nullptr) {
                *why = "字段 " + newer.fields[i].name + " 插在了旧布局中间";
            }
            return false;
        }
    }
    if (older.fields.empty() && older.layout_hash != 0 && older.layout_hash != newer.layout_hash) {
        if (why != nullptr) {
            *why = "旧 manifest 没有字段偏移，layout_hash 又变了，不能当成尾部追加";
        }
        return false;
    }
    return true;
}

}  // namespace keel
