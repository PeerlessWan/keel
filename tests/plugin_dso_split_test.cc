// tests/plugin_dso_split_test.cc —— **故意不导出动态符号**的宿主：`LoadPlugin` 必须
// 明确拒绝插件，而不是让进程级单例静默分家。
//
// 这是 tests/plugin_abi_test.cc 的负向另一半。同一个仓库、同一份头文件，唯一的区别
// 是本目标**没有** `ENABLE_EXPORTS`（没有 `-rdynamic`）：
//
//   * 宿主那份 `detail::Counters()` / `cdr::detail::GetRegistry()` 不在 `.dynsym` 里；
//   * 插件里的同名 inline 代码只能拿到它自己那份 static；
//   * 于是 loan 计数各记一半、插件注册的 CDR 类型宿主永远查不到，**零报错**。
//
// 旧实现会把这种宿主当成"加载成功"。现在的判据是：加载期发现两个锚点不可见就拒绝，
// 并在错误信息里直接给出修法（`-rdynamic` / CMake `ENABLE_EXPORTS`）。
//
// 用法：plugin_dso_split_test <build-dir>

#include <dlfcn.h>

#include <cstdio>
#include <string>

#include "keel/dso.h"
#include "keel/runtime.h"

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool ok, const char* what, int line, const std::string& detail = std::string()) {
    ++g_checks;
    if (!ok) {
        std::printf("  FAIL %s:%d  %s\n", __FILE__, line, what);
        if (!detail.empty()) {
            std::printf("        %s\n", detail.c_str());
        }
        ++g_failures;
    }
}
#define CHECK(cond) Check((cond), #cond, __LINE__)

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("用法：plugin_dso_split_test <build-dir>\n");
        return 2;
    }
    const std::string build_dir = argv[1];
    const std::string probe = build_dir + "/keel_plugin_probe.so";

    std::printf("== 宿主没有导出动态符号时，LoadPlugin 必须拒绝 ==\n");

    // 前提：本二进制**确实**没有导出那两个锚点。如果这里成立而后面 LoadPlugin 却
    // 成功了，说明闸门没生效；如果这里不成立（比如有人给测试目标加了
    // ENABLE_EXPORTS），这条负向用例就不再证明任何东西，直接判失败。
    const bool host_exports = ::dlsym(RTLD_DEFAULT, keel::dso::kLoanCountersAnchor) != nullptr ||
                              ::dlsym(RTLD_DEFAULT, keel::dso::kCdrRegistryAnchor) != nullptr;
    Check(!host_exports, "前提：本测试二进制没有导出进程级单例锚点", __LINE__,
          "这个目标不该带 ENABLE_EXPORTS / -rdynamic");

    keel::runtime::ComponentRegistry registry = keel::runtime::BuiltInRegistry();
    const size_t before = registry.size();
    std::string error;
    bool ok = false;
    if (!host_exports) {
        ok = keel::runtime::LoadPlugin(probe, &registry, &error);
        CHECK(!ok);
        CHECK(error.find("ENABLE_EXPORTS") != std::string::npos ||
              error.find("-rdynamic") != std::string::npos);
        CHECK(error.find(keel::dso::kLoanCountersAnchor) != std::string::npos);
        CHECK(registry.size() == before);
        // 插件代码没有执行：它注册的组件不该出现（闸门在 register_fn 之前）。
        CHECK(registry.Find("plugin_probe") == nullptr);
        std::printf("  拒绝原因：%s\n", error.c_str());
    }

    std::printf("\n== 汇总 ==\n  断言 %d 项，失败 %d 项\n", g_checks, g_failures);
    if (g_failures != 0) {
        std::printf("RESULT: FAIL\n");
        return 1;
    }
    std::printf("RESULT: PASS\n");
    return 0;
}
