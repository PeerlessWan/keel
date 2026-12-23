// Keel C ABI 参数系统（capi_param）与配置解析的测试。
//
// 这个文件用 C++17 编译，但只通过 include/keel/capi_param.h 暴露的 C 接口使用
// 实现，不直接触碰任何 C++ 类型——与 tests/capi_test.cc 的约定一致。
//
// 覆盖（编号与任务清单对齐）：
//   1. 声明 + 读默认值 → 事务提交 → 读新值，version 增加；
//   2. 事务里混入未知 key → commit 失败，值不变，version 不变；
//   3. abort 之后 txn_id 失效（set/commit/abort 全部返回错误码）；
//   4. destroy 时有未提交事务 → 不崩溃，事务号失效；
//   5. 合法配置 → keel_config_parse 返回 0，errbuf 被清空；
//   6. 错误配置 → 返回非 0，errbuf 含行号与列号；
//   7. errbuf 只有 8 字节 → 不越界（金丝雀字节）且 NUL 结尾；
//   8. 纯 C 编译验证：临时 .c 文件用 cc -std=c11 -pedantic 编译通过后删除。
// 另外覆盖 NULL 参数、句柄失效、重复 destroy、声明校验、空事务、多参数集互不
// 影响等边界——C ABI 的事故几乎都出在这些地方。
//
// 退出码 0 表示全部通过。

#include "keel/capi_param.h"

#include <unistd.h>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>

namespace {

int g_failures = 0;
int g_checks = 0;

#define CHECK(cond)                                                       \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

#define CHECK_MSG(cond, message)                                          \
    do {                                                                  \
        ++g_checks;                                                       \
        if (!(cond)) {                                                    \
            std::printf("  FAIL %s:%d  %s\n", __FILE__, __LINE__, #cond); \
            std::printf("        %s\n", std::string(message).c_str());    \
            ++g_failures;                                                 \
        }                                                                 \
    } while (0)

bool Near(double a, double b) {
    return std::fabs(a - b) < 1e-12;
}

bool Contains(const std::string& text, const char* needle) {
    return text.find(needle) != std::string::npos;
}

/// 校验字节串是合法 UTF-8：errbuf 的截断承诺是"不会留下半个码点"。
bool ValidUtf8(const std::string& text) {
    size_t index = 0;
    while (index < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[index]);
        size_t extra = 0;
        if (lead < 0x80) {
            extra = 0;
        } else if ((lead & 0xE0) == 0xC0) {
            extra = 1;
        } else if ((lead & 0xF0) == 0xE0) {
            extra = 2;
        } else if ((lead & 0xF8) == 0xF0) {
            extra = 3;
        } else {
            return false;
        }
        const size_t end = index + 1 + extra;
        if (end > text.size()) {
            return false;
        }
        for (size_t i = index + 1; i < end; ++i) {
            if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80) {
                return false;
            }
        }
        index = end;
    }
    return true;
}

keel_paramset* MakeSet(const char* name) {
    keel_paramset* set = nullptr;
    CHECK(keel_paramset_create(name, &set) == KEEL_OK);
    CHECK(set != nullptr);
    return set;
}

// ---------------------------------------------------------------- 句柄

void TestCreateAndDestroy() {
    std::printf("[handle] create / destroy / 失效句柄\n");

    CHECK(keel_paramset_create("capi_param.null_out", nullptr) == KEEL_ERROR_INVALID_ARGUMENT);

    keel_paramset* set = nullptr;
    CHECK(keel_paramset_create(nullptr, &set) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(set == nullptr);
    CHECK(keel_paramset_create("", &set) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(set == nullptr);

    const std::string too_long(KEEL_MAX_NAME_BYTES + 1, 'a');
    CHECK(keel_paramset_create(too_long.c_str(), &set) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(set == nullptr);

    CHECK(keel_paramset_create("capi_param.handle", &set) == KEEL_OK);
    CHECK(set != nullptr);
    if (set == nullptr) {
        return;
    }
    CHECK(keel_paramset_version(set) == 0);

    // 空参数集上的空事务：成功，但版本号不动（没有参数变化）。
    uint64_t txn = 0;
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(txn != 0);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);
    CHECK(keel_paramset_version(set) == 0);

    keel_paramset_destroy(set);
    keel_paramset_destroy(set);      // 重复 destroy：安全空操作
    keel_paramset_destroy(nullptr);  // NULL：安全空操作

    // 已销毁的句柄：所有入口都返回错误码，不解引用指针、不崩溃。
    // （这一段之后不要再创建参数集，避免地址被复用导致陈旧指针命中新句柄。）
    double value = 0.0;
    CHECK(keel_paramset_get(set, "kp", 7.0, &value) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(Near(value, 7.0));
    CHECK(keel_paramset_contains(set, "kp") == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_declare(set, "kp", 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_begin(set, &txn) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(txn == 0);
    CHECK(keel_paramset_version(set) == 0);
}

// ---------------------------------------------------------------- 声明与读取

void TestDeclareAndRead() {
    std::printf("[param] declare / get / contains\n");

    keel_paramset* set = MakeSet("capi_param.declare");
    if (set == nullptr) {
        return;
    }

    CHECK(keel_paramset_declare(set, "kp", 1.5) == KEEL_OK);
    CHECK(keel_paramset_declare(set, "kd", 0.05) == KEEL_OK);
    // 重复声明是幂等的：保留第一次的默认值。
    CHECK(keel_paramset_declare(set, "kp", 99.0) == KEEL_OK);
    CHECK(keel_paramset_contains(set, "kp") == 1);
    CHECK(keel_paramset_contains(set, "kd") == 1);
    CHECK(keel_paramset_contains(set, "nope") == 0);

    double value = 0.0;
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 1.5));
    CHECK(keel_paramset_get(set, "kd", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 0.05));

    // 未知 key：返回错误码，同时 *out 被写成 fallback（两条承诺一起验证）。
    CHECK(keel_paramset_get(set, "unknown", 42.5, &value) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(Near(value, 42.5));

    // NULL 参数一律是 KEEL_ERROR_INVALID_ARGUMENT。
    CHECK(keel_paramset_get(nullptr, "kp", 0.0, &value) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_get(set, nullptr, 3.0, &value) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(Near(value, 3.0));
    CHECK(keel_paramset_get(set, "kp", 0.0, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_contains(nullptr, "kp") == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_contains(set, nullptr) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_declare(nullptr, "kp", 1.0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_declare(set, nullptr, 1.0) == KEEL_ERROR_INVALID_ARGUMENT);

    // C++ 版会静默忽略的三种声明，在 C 边界必须明确报错（否则调用方看不出
    // 声明压根没生效）。
    CHECK(keel_paramset_declare(set, "", 1.0) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_declare(set, "nan", std::numeric_limits<double>::quiet_NaN()) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_declare(set, "inf", std::numeric_limits<double>::infinity()) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_declare(set, "ninf", -std::numeric_limits<double>::infinity()) ==
          KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_contains(set, "nan") == 0);
    CHECK(keel_paramset_contains(set, "inf") == 0);
    CHECK(keel_paramset_contains(set, "ninf") == 0);

    // 声明不产生版本：只有提交才算"参数换过"。
    CHECK(keel_paramset_version(set) == 0);

    keel_paramset_destroy(set);
}

// ---------------------------------------------------------------- 事务提交

void TestCommit() {
    std::printf("[param] 事务提交 → 新值 + version 增加\n");

    keel_paramset* set = MakeSet("capi_param.commit");
    if (set == nullptr) {
        return;
    }
    CHECK(keel_paramset_declare(set, "kp", 1.5) == KEEL_OK);
    CHECK(keel_paramset_declare(set, "kd", 0.05) == KEEL_OK);
    const uint64_t version0 = keel_paramset_version(set);

    uint64_t txn = 0;
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(txn != 0);
    CHECK(keel_paramset_txn_set(txn, "kp", 2.5) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kd", 0.25) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kp", 3.5) == KEEL_OK);  // 同一 key 以最后一次为准

    // 提交之前，读者看不到新值。
    double value = 0.0;
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 1.5));
    CHECK(keel_paramset_version(set) == version0);

    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 3.5));
    CHECK(keel_paramset_get(set, "kd", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 0.25));
    CHECK(keel_paramset_version(set) == version0 + 1);

    // 提交成功后事务号立即失效。
    CHECK(keel_paramset_txn_set(txn, "kp", 9.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_abort(txn) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 3.5));
    CHECK(keel_paramset_version(set) == version0 + 1);

    // 只提交部分键：没提到的参数保持不变。
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kd", 0.5) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);
    CHECK(keel_paramset_version(set) == version0 + 2);
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 3.5));
    CHECK(keel_paramset_get(set, "kd", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 0.5));

    // 两个事务并存、先后提交：版本号各自 +1。
    uint64_t first = 0;
    uint64_t second = 0;
    CHECK(keel_paramset_begin(set, &first) == KEEL_OK);
    CHECK(keel_paramset_begin(set, &second) == KEEL_OK);
    CHECK(first != second);
    CHECK(keel_paramset_txn_set(first, "kp", 4.0) == KEEL_OK);
    CHECK(keel_paramset_txn_set(second, "kp", 5.0) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(first) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(second) == KEEL_OK);
    CHECK(keel_paramset_version(set) == version0 + 4);
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 5.0));

    keel_paramset_destroy(set);
}

// ---------------------------------------------------------------- 未知 key

void TestUnknownKeyCommit() {
    std::printf("[param] 未知 key / 非有限值 → commit 失败，值不变\n");

    keel_paramset* set = MakeSet("capi_param.unknown_key");
    if (set == nullptr) {
        return;
    }
    CHECK(keel_paramset_declare(set, "kp", 1.5) == KEEL_OK);
    const uint64_t version0 = keel_paramset_version(set);

    uint64_t txn = 0;
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kp", 9.0) == KEEL_OK);
    // 未知 key 在 set 时不报错（与 C++ 事务一致：先记录，commit 时整体判定）。
    CHECK(keel_paramset_txn_set(txn, "no_such_key", 1.0) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_ERROR_INVALID_ARGUMENT);

    double value = 0.0;
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 1.5));  // 整批回滚：合法的那一项也没生效
    CHECK(keel_paramset_version(set) == version0);

    // 失败原因可以读出来，并且指名道姓。
    char error[KEEL_CONFIG_ERROR_BYTES] = {};
    CHECK(keel_paramset_txn_error(txn, error, sizeof(error)) == KEEL_OK);
    CHECK_MSG(Contains(error, "no_such_key"), error);
    CHECK_MSG(ValidUtf8(error), error);

    // 失败之后事务仍然有效：abort 掉它就是干净的收尾（也不会泄漏）。
    CHECK(keel_paramset_txn_error(txn, nullptr, 0) == KEEL_OK);
    CHECK(keel_paramset_txn_abort(txn) == KEEL_OK);
    CHECK(keel_paramset_txn_abort(txn) == KEEL_ERROR_INVALID_HANDLE);

    // NaN 走同一套校验：先写 NaN 必失败，改回有限值后能提交。
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kp", std::numeric_limits<double>::quiet_NaN()) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_version(set) == version0);
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 1.5));
    CHECK(keel_paramset_txn_error(txn, error, sizeof(error)) == KEEL_OK);
    CHECK_MSG(Contains(error, "kp"), error);

    CHECK(keel_paramset_txn_set(txn, "kp", 4.5) == KEEL_OK);  // 覆盖非法值
    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 4.5));
    CHECK(keel_paramset_version(set) == version0 + 1);

    keel_paramset_destroy(set);
}

// ---------------------------------------------------------------- abort

void TestAbort() {
    std::printf("[param] abort → txn_id 失效\n");

    keel_paramset* set = MakeSet("capi_param.abort");
    if (set == nullptr) {
        return;
    }
    CHECK(keel_paramset_declare(set, "kp", 1.5) == KEEL_OK);
    const uint64_t version0 = keel_paramset_version(set);

    uint64_t txn = 0;
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kp", 100.0) == KEEL_OK);
    CHECK(keel_paramset_txn_abort(txn) == KEEL_OK);

    // 放弃的修改没有生效，版本号也不动。
    double value = 0.0;
    CHECK(keel_paramset_get(set, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 1.5));
    CHECK(keel_paramset_version(set) == version0);

    // abort 之后 id 失效：三种入口都返回错误码，不崩溃。
    CHECK(keel_paramset_txn_set(txn, "kp", 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_abort(txn) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_error(txn, nullptr, 0) == KEEL_ERROR_INVALID_HANDLE);

    // 未知 / 越界 / 0 号事务。
    CHECK(keel_paramset_txn_set(0, "kp", 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_commit(0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_abort(0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_set(UINT64_MAX, "kp", 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_commit(UINT64_MAX) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_abort(UINT64_MAX) == KEEL_ERROR_INVALID_HANDLE);

    char error[KEEL_CONFIG_ERROR_BYTES] = {};
    CHECK(keel_paramset_txn_error(UINT64_MAX, error, sizeof(error)) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(error[0] != '\0');  // 无效 id 也会写一句说明，方便直接打印

    // 有效事务上的 NULL key 是参数错误，不是句柄错误。
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, nullptr, 1.0) == KEEL_ERROR_INVALID_ARGUMENT);
    // 空 key 同样留到 commit 判定（此时它就是一个"未声明的参数"）。
    CHECK(keel_paramset_txn_set(txn, "", 1.0) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(keel_paramset_version(set) == version0);
    CHECK(keel_paramset_txn_abort(txn) == KEEL_OK);

    keel_paramset_destroy(set);
}

// ---------------------------------------------------------------- 多参数集

void TestMultipleParamSets() {
    std::printf("[param] 多参数集互不影响\n");

    keel_paramset* left = MakeSet("capi_param.left");
    keel_paramset* right = MakeSet("capi_param.right");
    if (left == nullptr || right == nullptr) {
        keel_paramset_destroy(left);
        keel_paramset_destroy(right);
        return;
    }

    CHECK(keel_paramset_declare(left, "kp", 1.0) == KEEL_OK);
    CHECK(keel_paramset_declare(right, "kp", 2.0) == KEEL_OK);
    CHECK(keel_paramset_contains(left, "kd") == 0);
    CHECK(keel_paramset_contains(right, "kd") == 0);

    uint64_t txn = 0;
    CHECK(keel_paramset_begin(left, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kp", 10.0) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);
    CHECK(keel_paramset_version(left) == 1);
    CHECK(keel_paramset_version(right) == 0);

    double value = 0.0;
    CHECK(keel_paramset_get(left, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 10.0));
    CHECK(keel_paramset_get(right, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 2.0));

    // 一边销毁，另一边照常工作。
    keel_paramset_destroy(left);
    CHECK(keel_paramset_get(right, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 2.0));
    keel_paramset_destroy(right);
}

// ---------------------------------------------------------------- 声明时机

void TestDeclareAfterBegin() {
    std::printf("[param] begin 之后 declare → KEEL_ERROR_BUSY\n");

    keel_paramset* set = MakeSet("capi_param.sealed");
    if (set == nullptr) {
        return;
    }
    CHECK(keel_paramset_declare(set, "kp", 1.0) == KEEL_OK);

    uint64_t txn = 0;
    CHECK(keel_paramset_begin(set, &txn) == KEEL_OK);
    // param.h 要求声明早于任何事务（运行期增删键会让读侧的无锁下标失效）。
    CHECK(keel_paramset_declare(set, "kd", 0.5) == KEEL_ERROR_BUSY);
    CHECK(keel_paramset_contains(set, "kd") == 0);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);

    // 键集一旦封存就不再打开：事务结束也不会恢复。
    CHECK(keel_paramset_declare(set, "kd", 0.5) == KEEL_ERROR_BUSY);
    CHECK(keel_paramset_contains(set, "kd") == 0);

    keel_paramset_destroy(set);
}

// ---------------------------------------------------------------- destroy 清理

void TestDestroyWithPendingTxn() {
    std::printf("[param] destroy 时有未提交事务 → 自动 abort\n");

    keel_paramset* set = MakeSet("capi_param.pending");
    if (set == nullptr) {
        return;
    }
    CHECK(keel_paramset_declare(set, "kp", 1.0) == KEEL_OK);

    uint64_t first = 0;
    uint64_t second = 0;
    CHECK(keel_paramset_begin(set, &first) == KEEL_OK);
    CHECK(keel_paramset_begin(set, &second) == KEEL_OK);
    CHECK(keel_paramset_txn_set(first, "kp", 7.0) == KEEL_OK);
    CHECK(keel_paramset_txn_set(second, "kp", 8.0) == KEEL_OK);

    // 两笔都在途：destroy 必须自己收尾（不崩溃、不泄漏、事务号随之失效）。
    keel_paramset_destroy(set);
    keel_paramset_destroy(set);  // 重复 destroy 仍然是空操作

    CHECK(keel_paramset_txn_set(first, "kp", 1.0) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_commit(first) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_commit(second) == KEEL_ERROR_INVALID_HANDLE);
    CHECK(keel_paramset_txn_abort(second) == KEEL_ERROR_INVALID_HANDLE);

    // 注册表没有被搞坏：新参数集照常创建、声明、提交。
    keel_paramset* fresh = MakeSet("capi_param.pending.after");
    if (fresh == nullptr) {
        return;
    }
    CHECK(keel_paramset_declare(fresh, "kp", 2.0) == KEEL_OK);
    uint64_t txn = 0;
    CHECK(keel_paramset_begin(fresh, &txn) == KEEL_OK);
    CHECK(keel_paramset_txn_set(txn, "kp", 3.0) == KEEL_OK);
    CHECK(keel_paramset_txn_commit(txn) == KEEL_OK);
    double value = 0.0;
    CHECK(keel_paramset_get(fresh, "kp", 0.0, &value) == KEEL_OK);
    CHECK(Near(value, 3.0));
    keel_paramset_destroy(fresh);
}

// ---------------------------------------------------------------- 配置解析

/// 合法配置：channel / component / deploy 三层齐全，必填键都有。
const char* kValidConfig =
    "# 一份合法配置\n"
    "channel points {\n"
    "    payload_bytes: 262144\n"
    "    history: 4\n"
    "    delivery: queue\n"
    "    subscribers: 2\n"
    "}\n"
    "\n"
    "component detector {\n"
    "    process: perception\n"
    "    inputs: [points]\n"
    "    outputs: []\n"
    "    period_ms: 20\n"
    "    wcet_us: 5000\n"
    "    let: true\n"
    "    jitter_bound_ms: 2.5\n"
    "    input_delivery: points queue\n"
    "}\n"
    "\n"
    "deploy {\n"
    "    cpu_threshold: 0.75\n"
    "    process perception {\n"
    "        memory_pool_bytes: 268435456\n"
    "    }\n"
    "}\n";

/// 错误配置：第 2 行把 payload_bytes 拼成 paylod_bytes。
/// 解析器会同时报"未知键"（第 2 行第 5 列）与"缺少必填键"（第 1 行），共 2 条。
const char* kBrokenConfig =
    "channel points {\n"
    "    paylod_bytes: 262144\n"
    "    delivery: queue\n"
    "}\n";

void TestConfigParseOk() {
    std::printf("[config] 合法配置 → 0\n");

    char errbuf[KEEL_CONFIG_ERROR_BYTES];
    std::memset(errbuf, 'Z', sizeof(errbuf));
    CHECK(keel_config_parse(kValidConfig, errbuf, sizeof(errbuf)) == KEEL_OK);
    CHECK(errbuf[0] == '\0');  // 成功时清空，调用方可以直接把 errbuf 打印出去
    CHECK(ValidUtf8(errbuf));

    // 最小合法配置（channel 只需要 payload_bytes + delivery）。
    const char* minimal =
        "channel c {\n"
        "    payload_bytes: 64\n"
        "    delivery: latest\n"
        "}\n";
    CHECK(keel_config_parse(minimal, errbuf, sizeof(errbuf)) == KEEL_OK);
    CHECK(errbuf[0] == '\0');

    // CRLF 版本同样合法（配置常被不同编辑器保存）。
    std::string crlf(kValidConfig);
    std::string crlf_text;
    for (char ch : crlf) {
        if (ch == '\n') {
            crlf_text += '\r';
        }
        crlf_text += ch;
    }
    CHECK(keel_config_parse(crlf_text.c_str(), errbuf, sizeof(errbuf)) == KEEL_OK);

    // errbuf 可以是 NULL / 长度 0：只看返回码。
    CHECK(keel_config_parse(kValidConfig, nullptr, 0) == KEEL_OK);
    CHECK(keel_config_parse(kValidConfig, nullptr, sizeof(errbuf)) == KEEL_OK);

    // 空文本不是合法配置（"什么都没声明"是配置事故，不是空操作）。
    CHECK(keel_config_parse("", errbuf, sizeof(errbuf)) != KEEL_OK);
    CHECK(errbuf[0] != '\0');
    CHECK(ValidUtf8(errbuf));
}

void TestConfigParseError() {
    std::printf("[config] 错误配置 → 非 0 + 行列号\n");

    char errbuf[KEEL_CONFIG_ERROR_BYTES] = {};
    const int rc = keel_config_parse(kBrokenConfig, errbuf, sizeof(errbuf));
    CHECK(rc != 0);
    CHECK(rc == KEEL_ERROR_INVALID_ARGUMENT);  // "非 0 即失败"；这里具体是输入非法

    const std::string message(errbuf);
    // 文案是中文 UTF-8：打到终端确认 Linux 下的显示（以及后面的 ValidUtf8 断言）。
    std::printf("  errbuf = %s\n", message.c_str());
    CHECK_MSG(Contains(message, "第 2 行"), message);
    CHECK_MSG(Contains(message, "第 5 列"), message);
    CHECK_MSG(Contains(message, "未知键"), message);
    CHECK_MSG(Contains(message, "paylod_bytes"), message);
    // 这份输入有两条独立错误：未知键 + 缺少必填键。只显示第一条，但报出总数。
    CHECK_MSG(Contains(message, "共 2 条错误"), message);
    CHECK_MSG(ValidUtf8(message), message);

    // 未闭合花括号：错误行号落在块头那一行。
    const char* unclosed =
        "channel points {\n"
        "    payload_bytes: 4096\n"
        "    delivery: queue\n";
    CHECK(keel_config_parse(unclosed, errbuf, sizeof(errbuf)) != KEEL_OK);
    CHECK_MSG(Contains(std::string(errbuf), "第 1 行"), errbuf);
    CHECK_MSG(Contains(std::string(errbuf), "没有对应的 }"), errbuf);

    // NULL 文本：不是崩溃，而是明确的参数错误 + 说明。
    CHECK(keel_config_parse(nullptr, errbuf, sizeof(errbuf)) == KEEL_ERROR_INVALID_ARGUMENT);
    CHECK(errbuf[0] != '\0');
    CHECK_MSG(ValidUtf8(errbuf), errbuf);
}

void TestConfigParseTinyBuffer() {
    std::printf("[config] errbuf 只有 8 字节 → 不越界 + NUL 结尾\n");

    // 金丝雀：errbuf 之后的字节如果被写过，值就不再是 0x5A。
    unsigned char guard[16];
    char* buffer = reinterpret_cast<char*>(guard);

    std::memset(guard, 0x5A, sizeof(guard));
    CHECK(keel_config_parse(kBrokenConfig, buffer, 8) != KEEL_OK);
    // NUL 一定落在前 8 个字节内（截断退到 UTF-8 码点边界，所以可能不是第 8 个）。
    CHECK(std::memchr(buffer, '\0', 8) != nullptr);
    CHECK(std::strlen(buffer) < 8);
    for (size_t i = 8; i < sizeof(guard); ++i) {
        CHECK(guard[i] == 0x5A);
    }
    // 截断点退到 UTF-8 码点边界：不会留下半个中文字符。
    CHECK(ValidUtf8(std::string(buffer)));

    // 只有 1 字节：只能写下 NUL。
    std::memset(guard, 0x5A, sizeof(guard));
    CHECK(keel_config_parse(kBrokenConfig, buffer, 1) != KEEL_OK);
    CHECK(guard[0] == 0);
    CHECK(guard[1] == 0x5A);

    // 长度为 0 但指针非 NULL：一个字节都不写。
    std::memset(guard, 0x5A, sizeof(guard));
    CHECK(keel_config_parse(kBrokenConfig, buffer, 0) != KEEL_OK);
    for (size_t i = 0; i < sizeof(guard); ++i) {
        CHECK(guard[i] == 0x5A);
    }

    // 2~7 字节：每一种长度都必须 NUL 结尾且不越过 errbuf_len。
    for (size_t length = 2; length <= 7; ++length) {
        std::memset(guard, 0x5A, sizeof(guard));
        CHECK(keel_config_parse(kBrokenConfig, buffer, length) != KEEL_OK);
        CHECK(std::memchr(buffer, '\0', length) != nullptr);
        CHECK(std::strlen(buffer) < length);
        CHECK(guard[length] == 0x5A);
        CHECK(ValidUtf8(std::string(buffer)));
    }
}

// ---------------------------------------------------------------- 纯 C 编译

/// 待编译的 .c 源码（原始字符串，少一层转义更容易核对）。
///
/// 它做两件事：
///   1. 同时包含 capi.h / capi_runtime.h / capi_param.h，用 C11 编译器验证三个
///      公开头文件真的没有 C++ 依赖（-pedantic 下也不许有扩展用法）；
///   2. 用一张函数指针表把每个导出函数的**签名**钉死：参数类型漂移或混进 C++
///      类型，cc 会直接编译失败。
/// 不定义 main：只编译（-c），不链接。
const char kPureCSource[] = R"c(
#include <stddef.h>
#include <stdint.h>

#include "keel/capi.h"
#include "keel/capi_param.h"
#include "keel/capi_runtime.h"

/* 每个成员的类型就是对应导出函数的完整签名。 */
typedef struct keel_capi_signatures {
    /* capi.h：数据面 */
    uint32_t (*abi_version)(void);
    const char* (*strerror)(int);
    void (*channel_options_init)(keel_channel_options*);
    int (*publisher_create)(const char*, size_t, size_t, int, keel_publisher**);
    int (*publisher_create_v2)(const keel_channel_options*, keel_publisher**);
    int (*publish)(keel_publisher*, const void*, size_t);
    int64_t (*publish_ex)(keel_publisher*, const void*, size_t);
    void (*publisher_destroy)(keel_publisher*);
    int (*subscriber_open)(const char*, size_t, size_t, int, keel_subscriber**);
    int (*subscriber_open_v2)(const keel_channel_options*, keel_subscriber**);
    int (*subscribe)(keel_subscriber*, void*, size_t, uint64_t*);
    int (*subscriber_borrow)(keel_subscriber*, const void**, size_t*, uint64_t*);
    void (*subscriber_release)(keel_subscriber*);
    int (*subscriber_stats)(keel_subscriber*, keel_stats*);
    void (*subscriber_destroy)(keel_subscriber*);

    /* capi.h：发布侧零拷贝 */
    int (*publisher_loan)(keel_publisher*, size_t, void**, size_t*, keel_loan**);
    int (*loan_commit)(keel_loan*);
    void (*loan_discard)(keel_loan*);
    void (*loan_destroy)(keel_loan*);

    /* capi.h：CDR 编解码 */
    void (*cdr_type_init)(keel_cdr_type*);
    int (*cdr_register_type)(const keel_cdr_type*, char*, size_t);
    int (*cdr_unregister_type)(const char*);
    void (*cdr_clear_types)(void);
    int (*cdr_codec_create)(const keel_cdr_type*, int, int, char*, size_t, keel_cdr_codec**);
    size_t (*cdr_encoded_size)(const keel_cdr_codec*);
    int (*cdr_encode)(const keel_cdr_codec*, const void*, void*, size_t, size_t*);
    int (*cdr_decode)(const keel_cdr_codec*, const void*, size_t, void*);
    void (*cdr_codec_destroy)(keel_cdr_codec*);

    /* capi_runtime.h：调度器 */
    int (*scheduler_create)(size_t, keel_scheduler**);
    int (*scheduler_configure)(keel_scheduler*, size_t, const char*, double, int, int,
                               uint64_t);
    int (*scheduler_set_component)(keel_scheduler*, size_t, keel_step_fn, void*);
    int (*scheduler_start)(keel_scheduler*);
    int (*scheduler_stop)(keel_scheduler*);
    int (*scheduler_get_stats)(keel_scheduler*, size_t, keel_scheduler_stats*);
    int (*scheduler_running)(keel_scheduler*);
    int (*scheduler_last_error)(keel_scheduler*);
    void (*scheduler_destroy)(keel_scheduler*);

    /* capi_runtime.h：看门狗 */
    int (*watchdog_create)(size_t, uint64_t, uint32_t, keel_watchdog**);
    int (*watchdog_set_name)(keel_watchdog*, size_t, const char*);
    int (*watchdog_beat)(keel_watchdog*, size_t);
    int (*watchdog_check)(keel_watchdog*);
    int (*watchdog_state)(keel_watchdog*, size_t);
    int (*watchdog_any_fatal)(keel_watchdog*);
    void (*watchdog_destroy)(keel_watchdog*);

    /* capi_runtime.h：指标 */
    int (*metrics_create)(keel_metrics**);
    int (*gauge_create)(keel_metrics*, const char*, keel_gauge**);
    int (*gauge_set)(keel_gauge*, double);
    int (*gauge_add)(keel_gauge*, double);
    int (*gauge_get)(const keel_gauge*, double*);
    void (*gauge_destroy)(keel_gauge*);
    int (*metrics_counter_add)(keel_metrics*, const char*, uint64_t);
    int (*metrics_histogram_record)(keel_metrics*, const char*, uint64_t);
    int (*metrics_export_json)(keel_metrics*, char*, size_t, size_t*);
    void (*metrics_destroy)(keel_metrics*);

    /* capi_runtime.h：降级链 */
    void (*supervisor_options_init)(keel_supervisor_options*);
    int (*supervisor_create)(const keel_degradation_rule*, size_t,
                             const keel_supervisor_options*, keel_supervisor**);
    int (*supervisor_set_action)(keel_supervisor*, const char*, keel_supervisor_action_fn, void*);
    int (*supervisor_report)(keel_supervisor*, const char*, int);
    int (*supervisor_tick)(keel_supervisor*);
    int (*supervisor_level)(keel_supervisor*);
    int (*supervisor_confirm_recovery)(keel_supervisor*);
    int (*supervisor_retry)(keel_supervisor*);
    int (*supervisor_get_stats)(keel_supervisor*, keel_supervisor_stats*);
    void (*supervisor_destroy)(keel_supervisor*);

    /* capi_param.h：参数集 */
    int (*paramset_create)(const char*, keel_paramset**);
    int (*paramset_declare)(keel_paramset*, const char*, double);
    int (*paramset_get)(keel_paramset*, const char*, double, double*);
    int (*paramset_contains)(keel_paramset*, const char*);
    int (*paramset_begin)(keel_paramset*, uint64_t*);
    int (*paramset_txn_set)(uint64_t, const char*, double);
    int (*paramset_txn_commit)(uint64_t);
    int (*paramset_txn_abort)(uint64_t);
    int (*paramset_txn_error)(uint64_t, char*, size_t);
    uint64_t (*paramset_version)(keel_paramset*);
    void (*paramset_destroy)(keel_paramset*);

    /* capi_param.h：配置解析 */
    int (*config_parse)(const char*, char*, size_t);
} keel_capi_signatures;

/* 静态初始化器要求每一项都是兼容的函数指针类型：任何签名漂移都编译失败。 */
static const keel_capi_signatures kSignatures = {
    keel_abi_version,
    keel_strerror,
    keel_channel_options_init,
    keel_publisher_create,
    keel_publisher_create_v2,
    keel_publish,
    keel_publish_ex,
    keel_publisher_destroy,
    keel_subscriber_open,
    keel_subscriber_open_v2,
    keel_subscribe,
    keel_subscriber_borrow,
    keel_subscriber_release,
    keel_subscriber_stats,
    keel_subscriber_destroy,
    keel_publisher_loan,
    keel_loan_commit,
    keel_loan_discard,
    keel_loan_destroy,
    keel_cdr_type_init,
    keel_cdr_register_type,
    keel_cdr_unregister_type,
    keel_cdr_clear_types,
    keel_cdr_codec_create,
    keel_cdr_encoded_size,
    keel_cdr_encode,
    keel_cdr_decode,
    keel_cdr_codec_destroy,
    keel_scheduler_create,
    keel_scheduler_configure,
    keel_scheduler_set_component,
    keel_scheduler_start,
    keel_scheduler_stop,
    keel_scheduler_get_stats,
    keel_scheduler_running,
    keel_scheduler_last_error,
    keel_scheduler_destroy,
    keel_watchdog_create,
    keel_watchdog_set_name,
    keel_watchdog_beat,
    keel_watchdog_check,
    keel_watchdog_state,
    keel_watchdog_any_fatal,
    keel_watchdog_destroy,
    keel_metrics_create,
    keel_gauge_create,
    keel_gauge_set,
    keel_gauge_add,
    keel_gauge_get,
    keel_gauge_destroy,
    keel_metrics_counter_add,
    keel_metrics_histogram_record,
    keel_metrics_export_json,
    keel_metrics_destroy,
    keel_supervisor_options_init,
    keel_supervisor_create,
    keel_supervisor_set_action,
    keel_supervisor_report,
    keel_supervisor_tick,
    keel_supervisor_level,
    keel_supervisor_confirm_recovery,
    keel_supervisor_retry,
    keel_supervisor_get_stats,
    keel_supervisor_destroy,
    keel_paramset_create,
    keel_paramset_declare,
    keel_paramset_get,
    keel_paramset_contains,
    keel_paramset_begin,
    keel_paramset_txn_set,
    keel_paramset_txn_commit,
    keel_paramset_txn_abort,
    keel_paramset_txn_error,
    keel_paramset_version,
    keel_paramset_destroy,
    keel_config_parse,
};

/* keel_supervisor_options 在 v2 追加了 destruct_wait_ns（C 用户可以调析构预算）。
   字段本身不改变任何函数签名，但它的**位置**是 ABI 的一部分：老调用方的
   struct_size 只到 v1，实现靠 "struct_size >= 偏移 + sizeof" 才允许读这 8 字节。
   两条静态断言把 C 侧能看到的事实钉死（与 tests/capi_runtime_test.cc 的 C++ 断言
   一一对应）：它在所有既有字段之后，并且在末尾、没有尾部填充。 */
_Static_assert(offsetof(keel_supervisor_options, destruct_wait_ns) >
                   offsetof(keel_supervisor_options, max_inflight_actions),
               "destruct_wait_ns must be appended after every v1 field");
_Static_assert(offsetof(keel_supervisor_options, destruct_wait_ns) + sizeof(uint64_t) ==
                   sizeof(keel_supervisor_options),
               "destruct_wait_ns must be the last field without tail padding");

int keel_capi_c_check(void);
int keel_capi_c_check(void) {
    /* 能通过上面的静态初始化，三个头文件的每个导出签名就都对得上；本翻译单元
       只用于 -c 编译验证，不链接、不运行，因此不会调用任何 keel 函数。 */
    return kSignatures.abi_version == NULL ? 1 : 0;
}
)c";

/// 从当前目录与 /proc/self/exe 起向上最多找 8 层，定位含 include/keel/capi_param.h
/// 的仓库根目录。ctest 的工作目录是构建目录，向上两级就是仓库根。
std::string FindSourceRoot() {
    std::string starts[2];
    char buffer[4096];
    if (::getcwd(buffer, sizeof(buffer)) != nullptr) {
        starts[0] = buffer;
    }
    const ssize_t length = ::readlink("/proc/self/exe", buffer, sizeof(buffer) - 1);
    if (length > 0) {
        buffer[length] = '\0';
        const std::string executable(buffer);
        const size_t slash = executable.find_last_of('/');
        if (slash != std::string::npos) {
            starts[1] = executable.substr(0, slash);
        }
    }
    for (const std::string& start : starts) {
        std::string directory = start;
        for (int depth = 0; depth < 8 && !directory.empty(); ++depth) {
            if (::access((directory + "/include/keel/capi_param.h").c_str(), R_OK) == 0) {
                return directory;
            }
            const size_t slash = directory.find_last_of('/');
            if (slash == std::string::npos) {
                break;
            }
            directory = (slash == 0) ? "/" : directory.substr(0, slash);
        }
    }
    return std::string();
}

/// 优先 $CC；否则依次试 cc / gcc / clang。返回空串表示一个都没有。
std::string FindCCompiler() {
    const char* from_env = std::getenv("CC");
    if (from_env != nullptr && from_env[0] != '\0') {
        return from_env;
    }
    const char* candidates[] = {"cc", "gcc", "clang"};
    for (const char* candidate : candidates) {
        const std::string probe = std::string("command -v ") + candidate + " >/dev/null 2>&1";
        if (std::system(probe.c_str()) == 0) {
            return candidate;
        }
    }
    return std::string();
}

/// 用 mkstemp 建一个唯一临时文件并立刻关闭；返回路径，失败返回空串。
/// mkstemp 要求模板的最后 6 个字符就是 XXXXXX，所以 ".c" 后缀由调用方拼。
std::string MakeTempPath() {
    const char* tmp_dir = std::getenv("TMPDIR");
    const std::string pattern =
        std::string(tmp_dir != nullptr && tmp_dir[0] != '\0' ? tmp_dir : "/tmp") +
        "/keel_capi_c_XXXXXX";
    if (pattern.size() + 1 > 4096) {
        return std::string();
    }
    char buffer[4096];
    std::memcpy(buffer, pattern.c_str(), pattern.size() + 1);
    const int descriptor = ::mkstemp(buffer);
    if (descriptor < 0) {
        return std::string();
    }
    ::close(descriptor);
    return std::string(buffer);
}

bool WriteTempSource(const std::string& path, const char* text) {
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (file == nullptr) {
        return false;
    }
    const size_t length = std::strlen(text);
    const bool ok = std::fwrite(text, 1, length, file) == length;
    std::fclose(file);
    return ok;
}

void TestPureCCompile() {
    std::printf("[c] 纯 C 编译验证（cc -std=c11 -pedantic -Werror）\n");

    const std::string root = FindSourceRoot();
    if (root.empty()) {
        std::printf("  [skip] 找不到 include/keel/capi_param.h 所在的仓库根目录\n");
        return;
    }
    const std::string compiler = FindCCompiler();
    if (compiler.empty()) {
        std::printf("  [skip] 找不到 C 编译器（$CC / cc / gcc / clang）\n");
        return;
    }
    const std::string temp_path = MakeTempPath();
    if (temp_path.empty()) {
        std::printf("  [skip] 临时文件建不出来\n");
        return;
    }
    const std::string source_path = temp_path + ".c";
    const std::string object_path = temp_path + ".o";
    if (std::rename(temp_path.c_str(), source_path.c_str()) != 0) {
        std::printf("  [skip] 临时 .c 文件改名失败：%s\n", temp_path.c_str());
        std::remove(temp_path.c_str());
        return;
    }
    if (!WriteTempSource(source_path, kPureCSource)) {
        std::printf("  [skip] 临时 .c 文件写不进去：%s\n", source_path.c_str());
        std::remove(source_path.c_str());
        return;
    }

    // -pedantic：三个头文件里不许出现任何 GNU 扩展用法；
    // -Werror：头文件在 C 模式下一个警告都不许有（与 C++ 侧的构建门禁一致）。
    const std::string command = compiler + " -std=c11 -pedantic -Wall -Wextra -Werror -I\"" + root +
                                "/include\" -c \"" + source_path + "\" -o \"" + object_path + "\"";
    std::printf("  %s\n", command.c_str());
    const int status = std::system(command.c_str());

    // "编译通过后删除"：无论成败都清掉临时文件。
    std::remove(source_path.c_str());
    std::remove(object_path.c_str());

    if (status != 0) {
        std::printf("  失败命令：%s\n", command.c_str());
    }
    CHECK(status == 0);
}

}  // namespace

int main() {
    std::printf("keel C ABI param/config (capi_param) tests\n");

    TestCreateAndDestroy();
    TestDeclareAndRead();
    TestCommit();
    TestUnknownKeyCommit();
    TestAbort();
    TestMultipleParamSets();
    TestDeclareAfterBegin();
    TestDestroyWithPendingTxn();
    TestConfigParseOk();
    TestConfigParseError();
    TestConfigParseTinyBuffer();
    TestPureCCompile();

    std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
    if (g_failures == 0) {
        std::printf("all capi_param tests passed\n");
    }
    return g_failures == 0 ? 0 : 1;
}
