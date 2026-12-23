// tests/plugin_abi_test.cc —— 组件插件的**装载语义**：`LoadPlugin` 的成败判定、
// 跨 DSO 单例，以及"被拒绝的插件一行代码都没执行"。
//
// 为什么需要这套测试：`LoadPlugin` 在补上之前只有"能编过"，仓库里没有任何一个
// 测试真的 dlopen 过东西（docs/47 §5.1）。它有两个 sanitizer 抓不到的洞：
//
//   1. **静默失败**：`keel_runtime_register` 的签名是 `void(ComponentRegistry&)`
//      （已发布的 ABI，不改），`ComponentRegistry::Register` 的失败信息止步于插件
//      内部。于是"同一个 .so 加载两次"在旧实现里返回 true、error 为空、一个组件都
//      没多——直到装配阶段才报"缺实现"，故障点离病因隔了一整个阶段。
//      现在的判据：**注册表 size 有没有变**（docs/47 §5.3 方案 A）。
//
//   2. **跨 DSO 单例分裂**：`detail::Counters()` / `cdr::detail::GetRegistry()` 是
//      inline 函数里的 static，宿主与插件各一份。GCC 会把它们标成 STB_GNU_UNIQUE，
//      但 UNIQUE 只在"宿主也导出了这个符号"时才跨 DSO 合并；默认构建下宿主不导出
//      动态符号，于是计数各记一半、CDR 类型表各一份，**零报错**。现在的判据：
//      宿主与插件各取一次地址，必须相等；语义也要对（宿主置 0 + 插件 +1 → 宿主
//      读到 1；插件注册的类型宿主查得到）。宿主的导出靠 `ENABLE_EXPORTS`
//      （CMake）/ `-rdynamic`，见 include/keel/dso.h。
//
// 本文件是**带导出**的那一半（正常路径）；tests/plugin_dso_split_test.cc 是故意
// 不带导出的另一半，断言 `LoadPlugin` 会拒绝而不是让单例静默分家。
//
// 用法：plugin_abi_test <build-dir>          （CMake 传 ${CMAKE_CURRENT_BINARY_DIR}）

#include <dlfcn.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>

#include "keel/cdr.h"
#include "keel/dso.h"
#include "keel/runtime.h"

namespace {

namespace kr = keel::runtime;

int g_failures = 0;
int g_checks = 0;

void Check(bool ok, const char* what, int line) {
    ++g_checks;
    if (!ok) {
        std::printf("  FAIL %s:%d  %s\n", __FILE__, line, what);
        ++g_failures;
    }
}
#define CHECK(cond) Check((cond), #cond, __LINE__)

void CheckText(bool ok, const char* what, int line, const std::string& detail) {
    ++g_checks;
    if (!ok) {
        std::printf("  FAIL %s:%d  %s\n        %s\n", __FILE__, line, what, detail.c_str());
        ++g_failures;
    }
}

/// 断言错误信息里出现了 `needle`（失败时把完整 error 打出来，不然查不动）。
void CheckContains(const std::string& text, const char* needle, int line) {
    CheckText(text.find(needle) != std::string::npos, needle, line, "error = " + text);
}
#define CHECK_CONTAINS(text, needle) CheckContains((text), (needle), __LINE__)

std::string JoinPath(std::string dir, const char* name) {
    while (!dir.empty() && dir.back() == '/') {
        dir.pop_back();
    }
    return dir + "/" + name;
}

template <typename Fn>
Fn LoadSymbol(void* handle, const char* name) {
    void* symbol = ::dlsym(handle, name);
    if (symbol == nullptr) {
        std::printf("  FAIL dlsym(%s): %s\n", name, ::dlerror());
        ++g_failures;
        return nullptr;
    }
    Fn fn = nullptr;
    static_assert(sizeof(fn) == sizeof(symbol), "函数指针与 void* 尺寸不同");
    std::memcpy(&fn, &symbol, sizeof(fn));
    return fn;
}

/// 插件导出的两个"身份值"。宿主与插件先各自编译，再靠这两个值确认彼此看到的
/// 是同一份头文件：版本号（手工）与布局指纹（编译期自动算）。
struct PluginExports {
    bool ok = false;
    uint64_t abi = 0;
    uint64_t layout = 0;
};

/// 直接 dlopen 插件读它导出的值。用于断言"版本相同、布局不同"这个关键组合——
/// 只靠 LoadPlugin 的返回值看不出是哪一道闸门拦的。
PluginExports ReadPluginExports(const std::string& path) {
    PluginExports exports;
    void* handle = ::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (handle == nullptr) {
        std::printf("  FAIL dlopen(%s): %s\n", path.c_str(), ::dlerror());
        ++g_failures;
        return exports;
    }
    const auto abi_fn = LoadSymbol<kr::PluginAbiFn>(handle, "keel_runtime_plugin_abi");
    const auto layout_fn = LoadSymbol<kr::PluginLayoutFn>(handle, "keel_runtime_plugin_layout");
    if (abi_fn != nullptr) {
        exports.abi = abi_fn();
    }
    if (layout_fn != nullptr) {
        exports.layout = layout_fn();
    }
    exports.ok = abi_fn != nullptr && layout_fn != nullptr;
    ::dlclose(handle);  // 这里只是我们自己的额外引用；LoadPlugin 那份归进程
    return exports;
}

/// 把 stderr 临时重定向到临时文件。
///
/// 用途：坏插件在 `keel_runtime_register` 里打一行**绊线**。只断言"返回 false"证不了
/// "插件代码没被执行"——被拒绝的插件也可能是执行之后才发现不合格。把 stderr 抓下来
/// 断言绊线从不出现，才是"闸门在注册函数之前"的直接证据。
class StderrCapture {
public:
    StderrCapture() {
        std::fflush(stderr);
        saved_ = ::dup(STDERR_FILENO);
        file_ = std::tmpfile();
        if (saved_ >= 0 && file_ != nullptr) {
            ::dup2(::fileno(file_), STDERR_FILENO);
        }
    }
    ~StderrCapture() { (void)Stop(); }

    std::string Stop() {
        if (file_ == nullptr) {
            return std::string();
        }
        std::fflush(stderr);
        if (saved_ >= 0) {
            ::dup2(saved_, STDERR_FILENO);
            ::close(saved_);
            saved_ = -1;
        }
        std::string text;
        char buffer[512];
        std::rewind(file_);
        size_t read = 0;
        while ((read = std::fread(buffer, 1, sizeof(buffer), file_)) > 0) {
            text.append(buffer, read);
        }
        std::fclose(file_);
        file_ = nullptr;
        return text;
    }

private:
    FILE* file_ = nullptr;
    int saved_ = -1;
};

/// 坏插件的绊线（见 tests/keel_run_plugin_bad.cc）。
constexpr const char* kTripwire = "没有先做 ABI 检查";

/// 成员地址减对象地址 = 真实偏移。用来验证下面每一条 offsetof 确实是真实布局，
/// 而不是实现碰巧返回的某个常数（offsetof 对非 standard-layout 类型是条件支持的）。
size_t MemberOffset(const void* object, const void* member) {
    return static_cast<size_t>(static_cast<const char*>(member) - static_cast<const char*>(object));
}

#define CHECK_MEMBER_OFFSET(members, index, object, member)                     \
    Check((members)[index].offset == MemberOffset(&(object), &(object).member), \
          #member " 的 offsetof 等于真实地址差", __LINE__)

/// 一个只用来断言"插件到底注册了什么"的注册表：名字与内置实现同源，所以插件里
/// 与内置实现撞名的情况也能复现。
kr::ComponentRegistry MakeRegistry() {
    return kr::BuiltInRegistry();
}

/// 宿主侧注册的嵌套类型（与插件侧那个不同名，用来验证两个方向的可见性）。
struct HostNested {
    uint64_t stamp;
};

const keel::idl::FieldDesc kHostNestedFields[] = {
    KEEL_FIELD(HostNested, stamp),
};

const keel::idl::TypeDesc& HostTypeDesc() {
    static const keel::idl::TypeDesc desc = keel::idl::MakeTypeDesc<HostNested>(
        "host_nested", kHostNestedFields, sizeof(kHostNestedFields) / sizeof(kHostNestedFields[0]));
    return desc;
}

// ---------------------------------------------------------------- [1] 正常加载

void TestLoadOk(const std::string& demo) {
    std::printf("[1] 正常加载：size 必须增加，工厂必须能按名字找到\n");
    kr::ComponentRegistry registry = MakeRegistry();
    const size_t before = registry.size();
    std::string error;
    const bool ok = kr::LoadPlugin(demo, &registry, &error);
    CHECK(ok);
    CheckText(ok, "LoadPlugin(demo) == true", __LINE__, "error = " + error);
    CHECK(registry.size() == before + 2);
    CHECK(registry.Find("plugin_source") != nullptr);
    CHECK(registry.Find("plugin_plus_one") != nullptr);
    if (!ok) {
        std::printf("  跳过后续断言（插件没加载成功）\n");
        return;
    }
    std::printf("  注册表 %zu -> %zu，plugin_source / plugin_plus_one 都在\n", before,
                registry.size());
}

// ---------------------------------------------------------------- [2] 重复加载

void TestDuplicate(const std::string& demo) {
    std::printf("[2] 重复加载同一个 .so：必须 false + 点名已注册的组件\n");
    kr::ComponentRegistry registry = MakeRegistry();
    std::string error;
    CHECK(kr::LoadPlugin(demo, &registry, &error));
    const size_t after_first = registry.size();

    error.clear();
    const bool second = kr::LoadPlugin(demo, &registry, &error);
    CHECK(!second);
    CheckText(!second, "同一个 .so + 同一个注册表 -> false", __LINE__, "error = " + error);
    CHECK_CONTAINS(error, "已经加载过");
    // 点名它上次注册了哪个组件：只报"没有注册任何组件"能定位，但不点名就还得
    // 自己去 --list-components 里翻。
    CHECK_CONTAINS(error, "plugin_source");
    CHECK(registry.size() == after_first);
    CHECK(registry.Find("plugin_source") != nullptr);

    // 换个路径写法指的是同一个文件（glibc 的 dlopen 按 inode 去重，句柄相同）：
    // "相对/绝对路径各写一次"正是现场最容易出现的重复加载形态。
    std::string odd = demo;
    const size_t slash = odd.rfind('/');
    if (slash != std::string::npos) {
        odd.insert(slash + 1, "./");
    }
    error.clear();
    const bool third = kr::LoadPlugin(odd, &registry, &error);
    CHECK(!third);
    CHECK(registry.size() == after_first);
    std::printf("  换个路径写法再加载：%s\n", error.c_str());

    // 同一个 .so 进**另一个**注册表是合法的（每个注册表各自有一份名字空间）：
    // 这条用来防止"重复加载"的检查被写成"一个进程只能加载一次"。它同时覆盖一个
    // 隐蔽的坑：注册表建在栈上时，销毁后的新注册表会复用到**同一个地址**，所以
    // "重复加载"不能只比指针，还要看上次注册的名字是否还在（见 LoadPlugin）。
    kr::ComponentRegistry other = MakeRegistry();
    error.clear();
    const size_t other_before = other.size();
    const bool into_other = kr::LoadPlugin(demo, &other, &error);
    CheckText(into_other, "同一个 .so 进另一个注册表 -> true", __LINE__,
              "error = " + error + "（size " + std::to_string(other_before) + " -> " +
                  std::to_string(other.size()) + "）");
    CHECK(other.Find("plugin_source") != nullptr);
}

// ---------------------------------------------------------------- [3] 坏插件

void TestBadPlugins(const std::string& dir) {
    std::printf("[3] 不合格/空插件：拒绝 + 说明原因（闸门在注册之前的，插件代码一行都不执行）\n");
    struct Case {
        const char* file;
        const char* needle;
        const char* label;
    };
    const Case cases[] = {
        {"keel_plugin_nosym.so", "没有导出 keel_runtime_register", "没有入口符号"},
        {"keel_plugin_noabi.so", "没有导出 keel_runtime_plugin_abi", "旧插件（没有 ABI 符号）"},
        {"keel_plugin_badabi.so", "ABI 版本是 999", "ABI 版本不符"},
        {"keel_plugin_nolayout.so", "没有导出 keel_runtime_plugin_layout",
         "旧插件（没有布局指纹符号）"},
        {"keel_plugin_badlayout.so", "布局不符", "版本对但布局指纹不符"},
        {"keel_plugin_empty.so", "没有注册任何组件", "合规但什么都不注册（size 判据）"},
    };
    for (const Case& item : cases) {
        kr::ComponentRegistry registry = MakeRegistry();
        const size_t before = registry.size();
        std::string error;
        bool ok = false;
        std::string noise;
        {
            StderrCapture capture;
            ok = kr::LoadPlugin(JoinPath(dir, item.file), &registry, &error);
            noise = capture.Stop();
        }
        CHECK(!ok);
        CheckText(!ok, item.label, __LINE__, "error = " + error);
        CHECK_CONTAINS(error, item.needle);
        CHECK(registry.size() == before);
        CheckText(noise.find(kTripwire) == std::string::npos,
                  "被拒绝的插件：keel_runtime_register 一次都没执行", __LINE__,
                  "stderr = " + noise);
        const std::string brief = error.size() > 96 ? error.substr(0, 96) + "…" : error;
        std::printf("  %-22s -> %s\n", item.file, brief.c_str());
    }
}

// ---------------------------------------------------------------- [4] 指纹输入自检

void TestLayoutFingerprintInputs() {
    std::printf("[4] 指纹输入：每条 offsetof 必须等于真实成员地址\n");
    // 这些结构体含 std::string / vector / map，C++17 里不是 standard-layout，
    // offsetof 属于"条件支持"（runtime.h 因此压制了 -Winvalid-offsetof）。这里拿
    // **真实对象**的成员地址逐项比对：如果编译器给出的不是真实偏移，指纹就建立在
    // 沙子上，下面这些断言会先把前提打掉。
    using kr::runtime_detail::kComponentSpecMembers;
    using kr::runtime_detail::kContextCallResultMembers;
    using kr::runtime_detail::kServiceSpecMembers;
    using kr::runtime_detail::kTypeIdMembers;

    const keel::deploy::ComponentSpec spec{};
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 0, spec, name);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 1, spec, process);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 2, spec, inputs);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 3, spec, outputs);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 4, spec, let);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 5, spec, period_ms);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 6, spec, wcet_us);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 7, spec, jitter_bound_ms);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 8, spec, input_delivery);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 9, spec, input_types);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 10, spec, output_types);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 11, spec, service_request_types);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 12, spec, service_response_types);
    CHECK_MEMBER_OFFSET(kComponentSpecMembers, 13, spec, latency_ms);

    const keel::deploy::ServiceSpec service{};
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 0, service, name);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 1, service, server);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 2, service, clients);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 3, service, request_bytes);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 4, service, response_bytes);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 5, service, max_clients);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 6, service, timeout_ns);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 7, service, request_type);
    CHECK_MEMBER_OFFSET(kServiceSpecMembers, 8, service, response_type);

    const keel::deploy::TypeId type_id{};
    CHECK_MEMBER_OFFSET(kTypeIdMembers, 0, type_id, layout_hash);
    CHECK_MEMBER_OFFSET(kTypeIdMembers, 1, type_id, size);
    CHECK_MEMBER_OFFSET(kTypeIdMembers, 2, type_id, name);

    const keel::ContextCallResult call{};
    CHECK_MEMBER_OFFSET(kContextCallResultMembers, 0, call, status);
    CHECK_MEMBER_OFFSET(kContextCallResultMembers, 1, call, response_bytes);

    // ComponentBuildInput 的成员里有引用，`&object.spec` 拿到的是被引用对象的地址
    // （引用是透明的），没法用地址差验证；但第一个成员的偏移必定是 0，这条能钉住
    // "offsetof 至少没有把引用当成别的东西"。
    CHECK(kr::runtime_detail::kComponentBuildInputMembers[0].offset == 0);
    CHECK(kr::runtime_detail::kComponentBuildInputMembers[1].offset == sizeof(void*));
    CHECK(sizeof(kr::runtime_detail::kComponentBuildInputMembers) /
              sizeof(kr::runtime_detail::kComponentBuildInputMembers[0]) ==
          5);
}

// ---------------------------------------------------------------- [5] 自动失效

/// 最关键的用例：**版本号相同，只因为头文件给 ComponentBuildInput 加了一个字段**，
/// 布局指纹就必须不同，LoadPlugin 必须拒绝。
///
/// 那个"多了一个字段"的插件由 CMake 在 build 目录里生成：它 include 的是
/// include/keel 的一份副本，副本的 ComponentBuildInput 末尾多了一个 uint64_t，
/// kPluginAbi 一个字都没动（见 CMakeLists.txt）。源树里的头文件不受影响，所以这条
/// 用例可以重复跑、也可以在 CI 上跑。
///
/// 先从插件里直接读出两个值（断言 abi 相等、layout 不等），再走 LoadPlugin 断言
/// 拒绝理由确实是布局——只看返回值会把"版本不符"误当成"指纹生效"。
void TestAutomaticLayoutFingerprint(const std::string& dir) {
    std::printf("[5] 自动失效：加一个字段（不 bump kPluginAbi）-> 指纹不同 -> 拒绝\n");

    const PluginExports demo_exports = ReadPluginExports(JoinPath(dir, "keel_plugin_demo.so"));
    CheckText(demo_exports.ok, "正常插件导出 abi + layout", __LINE__, "插件不是用当前头文件编的");
    CHECK(demo_exports.abi == kr::kPluginAbi);
    CHECK(demo_exports.layout == kr::kPluginLayoutFingerprint);
    std::printf("  正常插件     abi=%llu layout=0x%016llx\n",
                static_cast<unsigned long long>(demo_exports.abi),
                static_cast<unsigned long long>(demo_exports.layout));

    const std::string stale_path = JoinPath(dir, "keel_plugin_stale_layout.so");
    const PluginExports stale = ReadPluginExports(stale_path);
    CheckText(stale.ok, "加字段的插件也导出了 abi + layout", __LINE__,
              "keel_plugin_stale_layout.so 没建出来？");
    if (!stale.ok) {
        return;
    }
    std::printf("  加字段的插件 abi=%llu layout=0x%016llx（宿主 0x%016llx）\n",
                static_cast<unsigned long long>(stale.abi),
                static_cast<unsigned long long>(stale.layout),
                static_cast<unsigned long long>(kr::kPluginLayoutFingerprint));
    // 这两条合起来才是"自动"的证据：手工版本号完全一样，指纹不一样。
    CheckText(stale.abi == kr::kPluginAbi, "加字段的插件 ABI 版本号与宿主相同（版本闸门拦不住它）",
              __LINE__, "abi=" + std::to_string(stale.abi));
    CheckText(stale.layout != kr::kPluginLayoutFingerprint,
              "加字段的插件布局指纹与宿主不同（指纹闸门必须拦）", __LINE__,
              "两边都是 " + std::to_string(stale.layout) +
                  "：sizeof(ComponentBuildInput) 的变化没有进指纹");

    kr::ComponentRegistry registry = MakeRegistry();
    const size_t before = registry.size();
    std::string error;
    bool ok = false;
    std::string noise;
    {
        StderrCapture capture;
        ok = kr::LoadPlugin(stale_path, &registry, &error);
        noise = capture.Stop();
    }
    CHECK(!ok);
    CheckText(!ok, "版本对但布局不符 -> LoadPlugin 返回 false", __LINE__, "error = " + error);
    CHECK_CONTAINS(error, "布局不符");
    CHECK_CONTAINS(error, "ComponentBuildInput");
    // 不能是版本闸门拦的：否则这条用例证明不了指纹。
    CHECK(error.find("ABI 版本是") == std::string::npos);
    CHECK(registry.size() == before);
    CheckText(noise.find(kTripwire) == std::string::npos,
              "布局不符的插件：keel_runtime_register 一次都没执行", __LINE__, "stderr = " + noise);
    const std::string brief = error.size() > 140 ? error.substr(0, 140) + "…" : error;
    std::printf("  拒绝理由：%s\n", brief.c_str());
}

// ---------------------------------------------------------------- [6] 跨 DSO 单例

void TestCrossDsoSingletons(const std::string& probe_path) {
    std::printf("[6] 跨 DSO 单例：宿主与插件必须是同一个对象\n");
    kr::ComponentRegistry registry = MakeRegistry();
    std::string error;
    if (!kr::LoadPlugin(probe_path, &registry, &error)) {
        CheckText(false, "加载探针插件", __LINE__, "error = " + error);
        return;
    }
    CHECK(registry.Find("plugin_probe") != nullptr);

    // 注意：这里再 dlopen 一次只是为了拿句柄调观测点；LoadPlugin 不 dlclose，所以
    // 拿到的句柄与它内部那个是同一个（引用计数 +1，本进程不从这上面减）。
    void* handle = ::dlopen(probe_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    CHECK(handle != nullptr);
    if (handle == nullptr) {
        return;
    }

    auto probe_counters = LoadSymbol<void* (*)()>(handle, "keel_probe_counters");
    auto probe_registry = LoadSymbol<void* (*)()>(handle, "keel_probe_cdr_registry");
    auto bump = LoadSymbol<void (*)()>(handle, "keel_probe_bump_loan_created");
    auto read = LoadSymbol<uint64_t (*)()>(handle, "keel_probe_read_loan_created");
    auto register_type = LoadSymbol<int (*)()>(handle, "keel_probe_register_type");
    auto has_type = LoadSymbol<int (*)(const char*)>(handle, "keel_probe_has_type");
    if (probe_counters == nullptr || probe_registry == nullptr || bump == nullptr ||
        read == nullptr || register_type == nullptr || has_type == nullptr) {
        return;
    }

    // ---- 地址：同一个对象的最直接证据
    void* host_counters = &keel::detail::Counters();
    void* plugin_counters = probe_counters();
    void* host_registry = &keel::cdr::detail::GetRegistry();
    void* plugin_registry = probe_registry();
    std::printf("  Counters()    host=%p plugin=%p\n", host_counters, plugin_counters);
    std::printf("  GetRegistry() host=%p plugin=%p\n", host_registry, plugin_registry);
    CheckText(host_counters == plugin_counters,
              "detail::Counters() 在宿主与插件里是同一个对象（地址相等）", __LINE__,
              "两份 static 说明宿主导出的动态符号没生效：见 include/keel/dso.h");
    CheckText(host_registry == plugin_registry,
              "cdr::detail::GetRegistry() 在宿主与插件里是同一个对象（地址相等）", __LINE__,
              "两份 static 说明宿主导出的动态符号没生效：见 include/keel/dso.h");

    // ---- 语义：插件写、宿主读（"统计少一半"那类现场就是这个）
    keel::detail::Counters().created.store(0, std::memory_order_relaxed);
    bump();
    const uint64_t host_seen = keel::detail::Counters().created.load(std::memory_order_relaxed);
    const uint64_t plugin_seen = read();
    std::printf("  宿主置 0 -> 插件 +1 -> 宿主读到 %llu，插件读到 %llu\n",
                static_cast<unsigned long long>(host_seen),
                static_cast<unsigned long long>(plugin_seen));
    CHECK(host_seen == 1);
    CHECK(plugin_seen == 1);

    // ---- CDR 类型表：插件注册的类型，宿主按自己的 GetRegistry() 必须查得到
    CHECK(register_type() == 1);
    keel::idl::TypeDesc desc{};
    const bool host_found = keel::cdr::detail::LookupRegisteredType("probe_nested", &desc);
    CheckText(host_found, "插件注册的 CDR 类型宿主查得到", __LINE__,
              "插件写进了自己那份注册表：跨 DSO 的 GetRegistry 没合并");

    // ---- 反向：宿主注册的类型，插件也必须看得到
    CHECK(keel::cdr::RegisterType(HostTypeDesc()));
    CheckText(has_type("host_nested") == 1, "宿主注册的 CDR 类型插件看得到", __LINE__,
              "插件查的是自己那份注册表：跨 DSO 的 GetRegistry 没合并");

    // 本进程确实把两个锚点导出到了动态符号表（正常路径的前提；失败时上面的地址
    // 断言会先报，这里只是把"为什么"直接摆出来）。
    CHECK(::dlsym(RTLD_DEFAULT, keel::dso::kLoanCountersAnchor) != nullptr);
    CHECK(::dlsym(RTLD_DEFAULT, keel::dso::kCdrRegistryAnchor) != nullptr);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("用法：plugin_abi_test <build-dir>\n");
        return 2;
    }
    const std::string dir = argv[1];

    std::printf("== 组件插件装载语义（LoadPlugin / 跨 DSO 单例）==\n");
    const std::string demo = JoinPath(dir, "keel_plugin_demo.so");
    const std::string probe = JoinPath(dir, "keel_plugin_probe.so");

    TestLoadOk(demo);
    TestDuplicate(demo);
    TestBadPlugins(dir);
    TestLayoutFingerprintInputs();
    TestAutomaticLayoutFingerprint(dir);
    TestCrossDsoSingletons(probe);

    std::printf("\n== 汇总 ==\n  断言 %d 项，失败 %d 项\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::printf("RESULT: FAIL\n");
        return 1;
    }
    std::printf("RESULT: PASS\n");
    return 0;
}
