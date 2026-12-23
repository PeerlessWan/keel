// 跨进程套件的运行标签（scripts/xproc.sh 使用）。
//
// 为什么需要这个
// --------------
// /dev/shm 是全局命名空间，套件要能**只凭段名**回答两个问题：
//   1. 这个残留段是不是本次运行留下的？（归因）
//   2. 这段垃圾是我不干净，还是共享测试机上别的 agent 同时在跑？
//
// 只靠 pid + 时间戳只能证明"段是新的"，证明不了"是谁建的"：共享机上
// 同时跑着 soak_test / robot 示例的 agent，全局 grep 'keel' 会把它们的段
// 算到我们头上（实测：本套件跑 loan_xproc 时 /dev/shm 里就有一个别的
// agent 的 keel.ch.soak_4_* ）。把标签嵌进段名之后，泄漏判定从"期间新增
// 的所有段"收紧成"名字里带本次标签的段"，不会误伤别人，也不会漏判。
//
// scripts/xproc.sh 对每个 (环境, 用例, 轮次) 组合设置唯一标签
//   KEEL_XPROC_TAG=xproc-<env>-r<N>-<case>
// 用例把它拼进自己创建的每一个段名/通道名。标签为空时（ctest、手工单跑）
// 名字与历史版本完全一致，行为不变。
#pragma once

#include <cstdlib>
#include <string>

/// 本次运行的标签；未设置时为空串。
inline std::string XprocTag() {
    const char* tag = std::getenv("KEEL_XPROC_TAG");
    return tag != nullptr ? std::string(tag) : std::string();
}

/// <name> 有标签时 → <name>.<tag>；无标签时原样返回。
///
/// 用 '.' 连接：pal 层把层级名里的 '/' 也改写成 '.'，所以点号在段名里合法，
/// 且不会把已有名字的 `<pid>_<ns>` 结构搅乱（泄漏判定要按前缀筛）。
inline std::string XprocNamed(const std::string& name) {
    const std::string tag = XprocTag();
    return tag.empty() ? name : name + "." + tag;
}

/// "" 或 "-<tag>"：给"已经用 '_' 拼接、再包一层会看不清结构"的调用点用
/// （例如 loan_xproc 的 RunId()，它同时是段名与残留自查的判据）。
inline std::string XprocTagSuffix() {
    const std::string tag = XprocTag();
    return tag.empty() ? std::string() : "-" + tag;
}
