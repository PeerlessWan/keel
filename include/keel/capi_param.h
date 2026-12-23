// Keel 稳定 C ABI 的参数系统与配置解析部分。
//
// 与 capi.h / capi_runtime.h 的分工：capi.h 覆盖通道数据面，capi_runtime.h
// 覆盖调度器 / 看门狗 / 指标，本文件覆盖"运行期可以改的参数"（param.h）与
// "部署配置文本的校验"（config.h）。实现见 src/capi_param.cc，测试见
// tests/capi_param_test.cc。
//
// 纯 C 边界：本文件只包含 <stddef.h>、<stdint.h> 与 keel/capi.h（前两者正是
// capi.h 自身仅有的依赖），没有 bool、没有命名空间、没有 C++ 类型，可以被 C
// 编译器直接包含；tests/capi_param_test.cc 里有一项自动验证会用
// cc -std=c11 -pedantic -Wall -Wextra -Werror 编译一个同时包含三个公开头文件
// 的临时 .c 文件。
//
// 错误码复用 capi.h 的 keel_error：本文件**不新增**错误码数值，所有 int 返回
// 值都是 KEEL_OK(0) 或 keel_error 的负数值，因此 keel_strerror 对它们全部有效。
// 各函数的映射写在各自的注释里。
//
// 句柄约定与 capi.h / capi_runtime.h 一致：
//   - keel_paramset 是不透明句柄，调用方不得解引用；create 产生，destroy 释放。
//   - destroy(NULL) 与重复 destroy 同一句柄都是安全的空操作。已销毁的句柄再传给
//     其它函数返回 KEEL_ERROR_INVALID_HANDLE，不会崩溃（地址被分配器复用后理论
//     上可能命中新句柄，正常用法是 destroy 之后不再使用该句柄）。
//   - 除注释明确说明可选的参数外，指针参数都不能为 NULL。
//
// 事务句柄为什么是 uint64_t 而不是不透明指针：
//   keel_paramset_txn_set / commit / abort 只接收 uint64_t、不接收 keel_paramset*，
//   所以事务必须由进程级的一张表按 id 定位。好处是调用方无法伪造一个"看起来像
//   指针"的值；代价是 id 只在本进程内有意义，不能落盘或跨进程传递。
//   0 永远不是合法事务号；id 单调递增且不复用，因此一个已提交/已放弃的旧 id 只会
//   得到 KEEL_ERROR_INVALID_HANDLE，不会误命中后面新建的事务。
//
// 线程模型（与 param.h 的约定一致）：
//   - create / declare / destroy 是控制面操作，不得与同一句柄上的其它调用并发；
//   - keel_paramset_get / contains / version 任意多线程并发调用，底层无锁且不会
//     读到"改了一半"的参数集；
//   - 每个线程可以各持一笔事务，commit 内部串行化写者，读者完全不受影响。

#ifndef KEEL_CAPI_PARAM_H_
#define KEEL_CAPI_PARAM_H_

#include <stddef.h>
#include <stdint.h>

#include "keel/capi.h"  // 只为复用 keel_error / KEEL_CAPI_API / KEEL_MAX_NAME_BYTES

#ifdef __cplusplus
extern "C" {
#endif

/// 建议的 errbuf 大小（含结尾 NUL）。错误文案是中文 UTF-8，256 字节足够放下
/// 一条完整的"行号 + 列号 + 说明"。更小的缓冲区同样安全，只是内容会被截断到
/// 最后一个完整 UTF-8 码点。
#define KEEL_CONFIG_ERROR_BYTES 256u

/// 不透明句柄。不要解引用，也不要跨进程传递。
typedef struct keel_paramset keel_paramset;

// ---------------------------------------------------------------------------
// 参数集
//
// 对应 C++ 的 keel::ParamSet（include/keel/param.h）：一组具名标量，整组原子
// 切换。典型用法：
//
//     keel_paramset* set = NULL;
//     keel_paramset_create("control", &set);
//     keel_paramset_declare(set, "kp", 1.5);       // 初始化阶段：声明键与默认值
//     keel_paramset_declare(set, "kd", 0.05);
//
//     uint64_t txn = 0;
//     keel_paramset_begin(set, &txn);              // 之后不再接受 declare
//     keel_paramset_txn_set(txn, "kp", 2.0);
//     keel_paramset_txn_commit(txn);               // 整批生效，版本号 +1
//
//     double kp = 0.0;
//     keel_paramset_get(set, "kp", 0.0, &kp);      // 实时侧：无锁、不撕裂
//
// 生命周期：
//     create → declare × N →（begin → set × N → commit）× N → destroy
//
// 底层是双缓冲 + 读者钉住，因此 get 不会阻塞、也不会看到半更新的参数集；
// 代价是 commit 可能要等一个很短的读者窗口（控制面操作，等是正确的）。
// ---------------------------------------------------------------------------

/// 创建参数集。name 只是诊断用的标签（不要求全局唯一），必须是 NUL 结尾的
/// 非空 UTF-8 字符串，长度 <= KEEL_MAX_NAME_BYTES。
/// 成功时 *out 为非 NULL 句柄；失败时 *out 被置为 NULL，返回
/// KEEL_ERROR_INVALID_ARGUMENT（out/name 为 NULL、name 为空或过长）/
/// KEEL_ERROR_NO_MEMORY / KEEL_ERROR_INTERNAL。
KEEL_CAPI_API int keel_paramset_create(const char* name, keel_paramset** out);

/// 声明一个参数及默认值（幂等：同一 key 重复声明保留第一次的默认值，返回 KEEL_OK）。
///
/// **只能在第一次 keel_paramset_begin 之前调用**。param.h 明确要求声明早于任何
/// 事务（运行期增删键会让读侧的无锁下标失效），C 侧把这条约定变成确定性错误：
/// 已经 begin 过之后调用返回 KEEL_ERROR_BUSY，而不是让它变成数据竞争。
///
/// 返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（句柄或 key 为 NULL、key 为空、
/// default_value 不是有限数——C++ 版会静默忽略这三种情况，C 边界必须明确报错，
/// 否则跨语言调用方无法从后续行为看出声明没有生效）；KEEL_ERROR_BUSY（键集已
/// 封存）；KEEL_ERROR_INVALID_HANDLE（句柄已销毁）。
KEEL_CAPI_API int keel_paramset_declare(keel_paramset* set, const char* key, double default_value);

/// 实时侧读取一个参数。fallback 的用途与 C++ 版一致：**任何失败路径下 *out 都
/// 先被写成 fallback**，所以调用方即使在错误分支里也拿到一个可用值。
///
/// 返回：KEEL_OK（*out = 当前已提交版本里的值）；KEEL_ERROR_INVALID_ARGUMENT
/// （句柄 / key / out 为 NULL，或 key 未声明——未声明是"调用方请求了一个不存在的
/// 参数"，C 边界不静默吞掉，若只想探测存在性请用 keel_paramset_contains）；
/// KEEL_ERROR_INVALID_HANDLE（句柄已销毁）。
KEEL_CAPI_API int keel_paramset_get(keel_paramset* set, const char* key, double fallback,
                                    double* out);

/// 探测 key 是否已声明：1 = 存在，0 = 不存在，负数为错误码
/// （KEEL_ERROR_INVALID_ARGUMENT / KEEL_ERROR_INVALID_HANDLE）。
/// 有了它，调用方可以在不把"未声明"当成错误的情况下实现默认值语义：
///     double value = 0.0;
///     if (keel_paramset_contains(set, "kd") != 1) value = kDefaultKd;
///     else keel_paramset_get(set, "kd", kDefaultKd, &value);
KEEL_CAPI_API int keel_paramset_contains(keel_paramset* set, const char* key);

/// 开启一个事务。成功时 *txn_id 为非 0 的事务号（失败时置 0）。
/// 返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（句柄或 txn_id 为 NULL）；
/// KEEL_ERROR_INVALID_HANDLE（句柄已销毁）；KEEL_ERROR_NO_MEMORY / 内部错误。
///
/// 不同事务可以并存（也可以在不同线程），互不影响；同一事务上的操作由 C 层
/// 串行化。事务号必须在 destroy 该参数集之前用 commit 或 abort 结束，否则
/// destroy 会自动 abort 它（不会泄漏，但那次修改就丢了）。
KEEL_CAPI_API int keel_paramset_begin(keel_paramset* set, uint64_t* txn_id);

/// 记录一个待提交的修改。同一个 key 多次 set 以最后一次为准。
///
/// 这里**只记录、不校验**，与 param.h 的事务语义一致：未声明的 key、NaN/Inf
/// 都允许先写进来（后一次 set 可以覆盖非法值），到 commit 时整体判定。
/// 返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（key 为 NULL）；KEEL_ERROR_INVALID_HANDLE
/// （txn_id 未知，或该事务已提交/已 abort）。
KEEL_CAPI_API int keel_paramset_txn_set(uint64_t txn_id, const char* key, double value);

/// 提交事务：所有修改整体生效（要么全改，要么一个字段都不动）。
///
///   - 成功返回 KEEL_OK，版本号 +1，**事务号立即失效**（之后的 set/commit/abort
///     返回 KEEL_ERROR_INVALID_HANDLE）。没有 set 过任何值的空事务同样返回成功，
///     但版本号不变（没有参数变化，与 param.h 一致）。
///   - 任一 key 未声明、或值为 NaN/Inf：整批失败，返回
///     KEEL_ERROR_INVALID_ARGUMENT，参数值与版本号都不变；具体原因用
///     keel_paramset_txn_error 读出来。**失败后事务号仍然有效**——调用方可以修正
///     非法值后重试，或者 abort 掉它。
///   - txn_id 未知或已失效：KEEL_ERROR_INVALID_HANDLE。
KEEL_CAPI_API int keel_paramset_txn_commit(uint64_t txn_id);

/// 放弃事务：丢弃全部未提交的修改，事务号立即失效（之后再用返回
/// KEEL_ERROR_INVALID_HANDLE，重复 abort 不是空操作，因为 id 是值、无法区分
/// "已放弃"与"从未存在"）。返回 KEEL_OK 表示本次确实放弃了一笔在途事务。
KEEL_CAPI_API int keel_paramset_txn_abort(uint64_t txn_id);

/// 读最近一次 commit 失败的原因（UTF-8，写进 errbuf，保证 NUL 结尾且不越界）。
///
/// 成功写入返回 KEEL_OK（此时 errbuf 里是原因；commit 成功过或从未 commit 过时
/// 是空串）。txn_id 未知或已失效时返回 KEEL_ERROR_INVALID_HANDLE，并向 errbuf
/// 写入一句固定的说明（便于调用方直接打印）。errbuf 为 NULL 或 errbuf_len 为 0
/// 时只返回错误码，什么都不写。
KEEL_CAPI_API int keel_paramset_txn_error(uint64_t txn_id, char* errbuf, size_t errbuf_len);

/// 读当前已提交的版本号：初始为 0，每次成功提交且确实改了参数时 +1，单调不减。
///
/// 这个签名没有错误通道：NULL 或已销毁的句柄返回 0，因此 0 只表示"没有可读
/// 版本"，不能区分"新建的参数集"与"无效句柄"。
KEEL_CAPI_API uint64_t keel_paramset_version(keel_paramset* set);

/// 销毁参数集。destroy(NULL) 与重复 destroy 都是安全的空操作。
///
/// 该参数集名下所有未提交的事务会被自动 abort（事务号随之失效），因此"忘了
/// abort 就 destroy"不会泄漏。已经在另一个线程里进行中的调用会持有内部引用，
/// 对象等那次调用返回后才真正释放；但 destroy 与同一句柄上的 begin / txn_* 并发
/// 属于未定义用法——请先停止并发使用再销毁。
KEEL_CAPI_API void keel_paramset_destroy(keel_paramset* set);

// ---------------------------------------------------------------------------
// 配置解析
//
// 对应 C++ 的 keel::config::Parse（include/keel/config.h）：把一份人写的部署
// 配置文本变成 keel::deploy::GraphSpec。C 侧只做"这段文本合法吗"的校验 + 错误
// 定位，不把 GraphSpec 暴露到 ABI 上（结构体字段是 C++ 的，且 Append-only
// 布局成本高）；需要读字段的绑定层请走 C++ 接口或后续的 _v2 存取器。
//
// 语法与校验规则全部在 config.h 里实现（未知键报错、重复定义报错、行列号按
// 字节计等），这里只负责边界与错误文案，不重复一套会漂移的规则。
// ---------------------------------------------------------------------------

/// 校验一段配置文本。text 必须是 NUL 结尾的 UTF-8，只在本调用期间有效。
///
/// 返回：KEEL_OK(0) = 文本合法；KEEL_ERROR_INVALID_ARGUMENT = 文本有错（或 text
/// 为 NULL）；KEEL_ERROR_NO_MEMORY / KEEL_ERROR_INTERNAL = 环境问题。
/// 也就是说"非 0 即失败"，调用方不需要区分具体错误码就能判断合法性。
///
/// errbuf 的约定：
///   - 失败时写入**首条**错误的 `第 N 行第 M 列: 说明`，多条错误时追加
///     `（共 K 条错误，此处只显示第 1 条）`——定长缓冲区里拼 100 条只会让第一条
///     也读不全；
///   - 成功时写空串（清掉上一次的残留），调用方可以放心把 errbuf 直接打印；
///   - errbuf 为 NULL 或 errbuf_len 为 0：只返回错误码，一个字节都不写；
///   - 始终 NUL 结尾、绝不越界；内容放不下时截断到最后一个完整 UTF-8 码点。
KEEL_CAPI_API int keel_config_parse(const char* text, char* errbuf, size_t errbuf_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* KEEL_CAPI_PARAM_H_ */
