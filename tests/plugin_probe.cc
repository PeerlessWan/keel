// tests/plugin_probe.cc —— 一个**合规**的组件插件，专门用来观测"跨 DSO 的单例"。
//
// 为什么要单独一个 .so：`detail::Counters()`（loan 诊断计数）与
// `cdr::detail::GetRegistry()`（CDR 类型表）都是 inline 函数里的函数级 static。
// 宿主和插件各自编译一份，**只有在两个 DSO 里各取一次地址**才看得出它们是不是
// 同一个对象；同一个可执行文件里测不出来。
//
// 它除三个必须的入口符号（keel_runtime_plugin_abi / keel_runtime_plugin_layout /
// keel_runtime_register）之外，还导出下面这些**观测点**（`keel_probe_*`，都不属于
// keel 的 ABI，只有本测试用）：
//
//   keel_probe_counters()          插件这份代码看到的 Counters() 地址
//   keel_probe_cdr_registry()      插件这份代码看到的 GetRegistry() 地址
//   keel_probe_bump_loan_created() 插件侧 +1（宿主应当立刻看见）
//   keel_probe_read_loan_created() 插件侧读
//   keel_probe_register_type()     插件侧注册一个 CDR 嵌套类型
//   keel_probe_has_type()          插件侧查表（宿主注册的类型插件看不看得到）
//
// 判据与实测见 tests/plugin_abi_test.cc 与 include/keel/dso.h。

#include <cstdint>
#include <memory>

#include "keel/cdr.h"
#include "keel/runtime.h"

namespace {

namespace kr = keel::runtime;

/// 这个插件的价值在观测点，不在数据面：一个什么都不做的组件。
class ProbeComponent final : public keel::Component {
public:
    bool Step() override { return true; }
};

std::unique_ptr<keel::Component> MakeProbe(const kr::ComponentBuildInput& input) {
    (void)input;
    return std::make_unique<ProbeComponent>();
}

/// 插件侧注册的嵌套类型。字段表与描述表必须活到进程结束——cdr 注册表只保存指针。
struct ProbeNested {
    uint32_t id;
};

const keel::idl::FieldDesc kProbeNestedFields[] = {
    KEEL_FIELD(ProbeNested, id),
};

const keel::idl::TypeDesc kProbeNestedDesc = keel::idl::MakeTypeDesc<ProbeNested>(
    "probe_nested", kProbeNestedFields, sizeof(kProbeNestedFields) / sizeof(kProbeNestedFields[0]));

}  // namespace

// ---------------------------------------------------------------- 插件入口

/// ABI 版本：插件编译时看到的 `kPluginAbi`。宿主拿它与自己的值比，不相等就拒绝。
extern "C" uint64_t keel_runtime_plugin_abi() {
    return kr::kPluginAbi;
}

/// 布局指纹：与宿主不一致时 `LoadPlugin` 会拒绝（见 runtime.h 的组成说明）。
extern "C" uint64_t keel_runtime_plugin_layout() {
    return kr::kPluginLayoutFingerprint;
}

/// 注册本插件提供的组件（注册表由主程序创建并持有，插件只往里加）。
extern "C" void keel_runtime_register(kr::ComponentRegistry& registry) {
    (void)registry.Register("plugin_probe", MakeProbe);
}

// ---------------------------------------------------------------- 观测点

extern "C" void* keel_probe_counters() {
    return &keel::detail::Counters();
}

extern "C" void* keel_probe_cdr_registry() {
    return &keel::cdr::detail::GetRegistry();
}

extern "C" void keel_probe_bump_loan_created() {
    keel::detail::Counters().created.fetch_add(1, std::memory_order_relaxed);
}

extern "C" uint64_t keel_probe_read_loan_created() {
    return keel::detail::Counters().created.load(std::memory_order_relaxed);
}

/// 插件侧注册一个嵌套类型（宿主应当按自己的 GetRegistry() 查得到）。
extern "C" int keel_probe_register_type() {
    return keel::cdr::RegisterType(kProbeNestedDesc) ? 1 : 0;
}

/// 插件侧按名字查表（用来验证"宿主注册的类型插件也看得到"）。
extern "C" int keel_probe_has_type(const char* name) {
    keel::idl::TypeDesc desc{};
    return keel::cdr::detail::LookupRegisteredType(name, &desc) ? 1 : 0;
}
