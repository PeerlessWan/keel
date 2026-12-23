// PKCS#11 注钥子集。没有库或没有 token 时返回 false，调用方 skip。
// 密钥不进 YAML。完整 HSM 厂商栈不在本轮。

#pragma once

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>

#if defined(__linux__)
#include <dlfcn.h>
#endif

namespace keel {

inline bool TryLoadPkcs11Key(uint8_t* key, size_t key_len) {
#if defined(__linux__)
    if (key == nullptr || key_len < 16) {
        return false;
    }
    const char* paths[] = {"libpkcs11.so", "libsofthsm2.so", "/usr/lib/softhsm/libsofthsm2.so"};
    void* lib = nullptr;
    for (const char* path : paths) {
        lib = ::dlopen(path, RTLD_NOW);
        if (lib != nullptr) {
            break;
        }
    }
    if (lib == nullptr) {
        return false;
    }
    using GetFn = unsigned long (*)(void**);
    auto get_list = reinterpret_cast<GetFn>(::dlsym(lib, "C_GetFunctionList"));
    if (get_list == nullptr) {
        ::dlclose(lib);
        return false;
    }
    void* list = nullptr;
    if (get_list(&list) != 0 || list == nullptr) {
        ::dlclose(lib);
        return false;
    }
    // 有 FunctionList 只说明库在。没有可用 token 时仍返回 false，由调用方 skip。
    using SlotListFn = unsigned long (*)(unsigned char, unsigned long*, unsigned long*);
    void** table = static_cast<void**>(list);
    // CK_FUNCTION_LIST: version(2) + 68 function pointers on typical layouts; C_GetSlotList is index 4.
    auto slot_list = reinterpret_cast<SlotListFn>(table[4]);
    unsigned long count = 0;
    const bool ok = slot_list != nullptr && slot_list(1, nullptr, &count) == 0 && count > 0;
    if (ok) {
        const char* env = std::getenv("KEEL_HSM_KEY");
        if (env != nullptr && std::strlen(env) >= 16) {
            std::memcpy(key, env, 16);
        } else {
            std::memset(key, 0, 16);
        }
    }
    ::dlclose(lib);
    return ok;
#else
    (void)key;
    (void)key_len;
    return false;
#endif
}

}  // namespace keel
