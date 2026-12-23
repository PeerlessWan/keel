// Keel 头文件里的**进程级单例**与 DSO 边界：为什么它们会分家，以及宿主必须做什么。
//
// 背景：`include/keel/channel.h` 的 `detail::Counters()`（loan 诊断计数）与
// `include/keel/cdr.h` 的 `cdr::detail::GetRegistry()`（CDR 类型注册表）都是
// 「inline 函数里的函数级 static」：
//
//     inline LoanCounters& Counters() { static LoanCounters counters; return counters; }
//
// 头文件里这么写是为了整库 header-only。代价是**每个 DSO 各编译一份**：宿主可执行
// 文件里有一份，每个 dlopen 进来的插件里也各有一份。GCC 会把这种 static 标成
// `STB_GNU_UNIQUE`（`nm` 里是小写 `u`），但 UNIQUE **不等于**跨 DSO 去重：
//
//   * UNIQUE 的合并只发生在"两个模块都通过**动态链接器**解析同一个符号"的时候；
//   * 主程序默认**不导出**动态符号（没有 `-rdynamic`），宿主那份在静态链接期就已经
//     绑定成私有副本，根本不在 `.dynsym` 里；
//   * 于是插件里的查找只能命中插件自己那份 —— 两份对象，零报错。
//
// 实测（x86-64 / GCC 13.3 / glibc 2.39，见 tests/plugin_abi_test.cc）：
//
//   宿主链接选项           Counters() 地址        宿主 store(0)+插件 +1 后宿主读到
//   --------------------   ---------------------  -----------------------------
//   默认（不加 -rdynamic） 两份不同                0（插件自己那份变成 1）
//   -rdynamic / -Wl,-E     两份相同                1
//
// 所以**加载插件的宿主必须导出动态符号**（`-rdynamic`；CMake 里是
// `set_target_properties(<host> PROPERTIES ENABLE_EXPORTS ON)`）。`LoadPlugin`
// 在调用插件的注册函数之前会用 `dlsym(RTLD_DEFAULT, ...)` 检查下面两个锚点，缺失
// 就**拒绝加载**并给出修法——把"统计少一半 / 注册的类型查不到"这种没有任何报错的
// 故障提前成一条装配失败。
//
// 插件侧的两个前提（都被现有的入口符号要求隐含）：
//   * 插件不能用 `-fvisibility=hidden` 编译（否则它那两份 static 会变成 LOCAL，
//     而且连 `keel_runtime_register` 都不会被导出，插件根本加载不了）；
//   * 插件不能加 `-Wl,-Bsymbolic`（那会让插件优先绑定自己那份）。
//
// 锚点本身不是单例，只是「**这个名字**在全局动态符号表里可见吗」的探针：它们是
// `extern "C"` + `weak` + `used` 的空壳函数，返回各自单例的地址；名字一旦改动，
// 就得同步改本文件的两个常量和 `LoadPlugin` 的检查（测试会立刻失败）。

#pragma once

namespace keel::dso {

/// `channel.h` 里 `detail::Counters()` 的锚点符号名（由 channel.h 定义）。
constexpr const char* kLoanCountersAnchor = "keel_process_loan_counters";

/// `cdr.h` 里 `cdr::detail::GetRegistry()` 的锚点符号名（由 cdr.h 定义）。
constexpr const char* kCdrRegistryAnchor = "keel_process_cdr_registry";

}  // namespace keel::dso
