// 声明式外观。内部落到 ports.h、ParamSet 和 QoS，不另造一套运行时。
// 名字不叫 config：那个名字已经是文本解析器 keel::config。

#pragma once

#include "keel/param.h"
#include "keel/ports.h"
#include "keel/qos.h"
#include "keel/runtime.h"

#include <cstdint>

namespace keel {

constexpr uint64_t Millis(uint64_t ms) { return ms * 1000000ull; }

template <typename T>
using Input = ports::InputPort<T>;

template <typename T>
using Output = ports::OutputPort<T>;

using Param = ParamSet;

struct LatencyBudget {
    uint64_t ns = 0;
};

inline LatencyBudget DeclareLatencyBudget(uint64_t ns) { return LatencyBudget{ns}; }

}  // namespace keel

/// 包一层已有的插件入口。一个插件一个组件。
#define KEEL_REGISTER_COMPONENT(registered_name, factory)                                     \
    extern "C" void keel_runtime_register(keel::runtime::ComponentRegistry& registry) {      \
        (void)registry.Register(registered_name, factory);                                    \
    }
