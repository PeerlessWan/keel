// tests/plugin_empty.cc —— 一个**合规但什么都不注册**的插件。
//
// 它存在的理由只有一个：把 `LoadPlugin` 的**size 判据**单独钉住。
// 入口符号齐全、ABI 版本也对，但 `keel_runtime_register` 一个组件都不加——旧实现
// 会返回 `true`、`error` 为空（这正是 docs/47 §5.3 那条静默失败的最小形态），现在
// 必须返回 false 并明确说"加载成功，但没有注册任何组件"。
//
// 与"同一个 .so 加载两次"的区别：那条走的是重复加载的快速拒绝；这里走的是
// **注册函数真的执行过、但注册表 size 没变**的主判据。

#include "keel/runtime.h"

extern "C" uint64_t keel_runtime_plugin_abi() {
    return keel::runtime::kPluginAbi;
}

/// 布局指纹也必须导出：本插件的价值是"合规但什么都不注册"，四个入口值都得对。
extern "C" uint64_t keel_runtime_plugin_layout() {
    return keel::runtime::kPluginLayoutFingerprint;
}

/// 故意空着：本插件不提供任何组件。
extern "C" void keel_runtime_register(keel::runtime::ComponentRegistry& registry) {
    (void)registry;
}
