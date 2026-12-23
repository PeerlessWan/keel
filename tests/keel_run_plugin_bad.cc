// tests/keel_run_plugin_bad.cc —— 五个"坏插件"，只为一件事存在：证明
// `keel-run --plugin` 在插件**不合格**时给出明确的错误码，而不是 UB 或崩溃。
//
// 同一个源文件编多次（CMake 的多个 MODULE 目标），形态由宏选择：
//
//   keel_plugin_nosym  （-DKEEL_PLUGIN_BAD_NOSYM）
//       一个能 dlopen 的 .so，但**一个 keel 入口符号都没有**——它不是组件插件。
//       宿主必须停在"没有导出 keel_runtime_register"。
//
//   keel_plugin_noabi  （-DKEEL_PLUGIN_BAD_NOABI）
//       只导出 keel_runtime_register，**不导出** keel_runtime_plugin_abi。
//       这就是"ABI 版本约定之前编出来的旧插件"的样子。宿主必须拒绝：旧插件里的
//       `Component` 虚表布局可能和本进程不一样，让它进来就等于把虚调用交给运气。
//
//   keel_plugin_badabi
//       导出 register 与 abi（**不导出** layout），且 keel_runtime_plugin_abi() 返回
//       999（宿主的 kPluginAbi 是 1）。这就是"插件是用另一版头文件编的"的样子。
//       宿主必须在**调用注册函数之前**就发现它——注册函数一执行就在写主程序的注册表。
//
//   keel_plugin_nolayout （-DKEEL_PLUGIN_BAD_NO_LAYOUT）
//       版本号是对的（CMake 从 runtime.h 解析出当前 kPluginAbi 传进来），但**不导出**
//       keel_runtime_plugin_layout。这就是"布局指纹约定之前编出来的插件"的样子：
//       宿主无法确认它的结构体布局，必须拒绝。
//
//   keel_plugin_badlayout （-DKEEL_PLUGIN_BAD_LAYOUT）
//       版本号对、布局指纹是编造的："版本对但布局不符"。这一条专门钉住新闸门——
//       如果实现只比版本号，它会**通过**，测试就会失败。
//
// 这些文件都**不包含**任何 keel 头文件（版本号由 CMake 注入）：它们要证明的是
// "宿主怎么拒绝一个 .so"，
// 与被拒绝的插件里有什么代码无关。这也顺便证明 ABI 闸门不依赖插件先跑起来。
//
// `keel_runtime_register` 里那句 stderr 是**绊线**：如果宿主在没有通过 ABI 检查
// 的情况下调用了它，测试会看到这行字并判失败（tests/keel_run_test.sh）。

#include <cstdint>
#include <cstdio>

#if !defined(KEEL_PLUGIN_BAD_NOSYM)

namespace {

/// 被拒绝的插件**不应**跑到这里。真跑到了说明宿主的检查顺序错了。
void Tripwire() {
    std::fprintf(stderr,
                 "keel-run: 坏插件样例的 keel_runtime_register 被调用了——"
                 "宿主没有先做 ABI 检查\n");
}

}  // namespace

#endif  // !KEEL_PLUGIN_BAD_NOSYM

#if defined(KEEL_PLUGIN_BAD_NOSYM)

// 合法的 .so，但它不认识 keel 的任何入口名。
extern "C" int keel_not_a_plugin_entry() {
    return 0;
}

#elif defined(KEEL_PLUGIN_BAD_NOABI)

// 旧插件：只有注册函数，没有 ABI 版本。
extern "C" void keel_runtime_register(void* registry) {
    (void)registry;
    Tripwire();
}

#elif defined(KEEL_PLUGIN_BAD_LAYOUT) || defined(KEEL_PLUGIN_BAD_NO_LAYOUT)

// 这两种形态的共同点：**版本号必须是对的**，否则用例会退化成"版本不符"，证明不了
// 布局闸门。不要把 1 写死：下一次 bump kPluginAbi 之后写死的值就错了。CMake 从
// runtime.h 里解析出当前值再作为 KEEL_PLUGIN_TEST_ABI 传进来（见 CMakeLists.txt）。
#ifndef KEEL_PLUGIN_TEST_ABI
#error "KEEL_PLUGIN_TEST_ABI 必须由 CMake 注入（当前的 kPluginAbi）"
#endif

extern "C" uint64_t keel_runtime_plugin_abi() {
    return KEEL_PLUGIN_TEST_ABI;
}

#if defined(KEEL_PLUGIN_BAD_LAYOUT)
// 故意与宿主不同：宿主的值由 runtime.h 里的 FNV-1a 在编译期算出。这条用例要证明
// 的是"版本号相同、布局指纹不同 -> 拒绝"，所以这个值只需要**不相等**。
extern "C" uint64_t keel_runtime_plugin_layout() {
    return 0x0BADF00DDEADBEEFull;
}
#endif
// KEEL_PLUGIN_BAD_NO_LAYOUT：故意不导出 keel_runtime_plugin_layout()。

// 签名写 `void*` 而不是 `ComponentRegistry&`：本文件不 include keel 头文件，
// 而两者在 ABI 上是同一个指针。宿主**不应该**调用到它（闸门在它之前）。
extern "C" void keel_runtime_register(void* registry) {
    (void)registry;
    Tripwire();
}

#else  // KEEL_PLUGIN_BAD_ABI（默认形态）

// "另一版头文件"的插件：版本号对不上（与宿主 keel::runtime::kPluginAbi 不同即可）。
extern "C" uint64_t keel_runtime_plugin_abi() {
    return 999;
}

// 签名写 `void*` 而不是 `ComponentRegistry&`：本文件不 include keel 头文件，
// 而两者在 ABI 上是同一个指针。宿主**不应该**调用到它（ABI 闸门在它之前）。
extern "C" void keel_runtime_register(void* registry) {
    (void)registry;
    Tripwire();
}

#endif
