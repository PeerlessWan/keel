// qos_test.cc —— QoS 契约与两端兼容性判定的回归测试。
//
// 覆盖 docs/01-architecture.md §4.3 / §5.3：相同声明零不兼容、每条 RxO 规则各一个
// 反例（断言 field 精确匹配）、一次报全多条不兼容、ToString 的可 grep 形式、
// ToChannelParams 的可靠/深度/keep_all 映射，以及 depth=0、deadline=0 的边界。
//
// 退出码 0 表示全部通过。

#include "keel/qos.h"

#include <cstddef>
#include <cstdio>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

namespace {

using keel::ChannelParams;
using keel::Durability;
using keel::History;
using keel::Incompatibility;
using keel::Qos;
using keel::Reliability;

int g_checks = 0;
int g_failures = 0;

void Fail(const char* file, int line, const std::string& what) {
    ++g_failures;
    std::printf("[FAIL] %s:%d %s\n", file, line, what.c_str());
}

void Check(bool condition, const char* expression, int line) {
    ++g_checks;
    if (!condition) {
        Fail(__FILE__, line, std::string("断言失败: ") + expression);
    }
}

#define CHECK(expr) Check((expr), #expr, __LINE__)

bool Contains(const std::string& text, const std::string& needle) {
    return text.find(needle) != std::string::npos;
}

// 非默认值齐全的一份 QoS，用于"完全相同"与 ToString 测试。
Qos FullQos() {
    Qos qos;
    qos.reliability = Reliability::kReliable;
    qos.durability = Durability::kTransientLocal;
    qos.history = History::kKeepLast;
    qos.depth = 4;
    qos.deadline_ns = 10'000'000;
    qos.lifespan_ns = 2'000'000;
    qos.liveliness_ns = 500'000'000;
    return qos;
}

std::string FieldsOf(const std::vector<Incompatibility>& problems) {
    std::string text;
    for (size_t i = 0; i < problems.size(); ++i) {
        if (i != 0) {
            text += ", ";
        }
        text += problems[i].field;
    }
    return text;
}

std::string ExpectedText(std::initializer_list<const char*> expected) {
    std::string text;
    bool first = true;
    for (const char* field : expected) {
        if (!first) {
            text += ", ";
        }
        first = false;
        text += field;
    }
    return text;
}

std::string DetailOf(const std::vector<Incompatibility>& problems) {
    return problems.empty() ? std::string() : problems.front().detail;
}

// 断言不兼容项的 field 序列完全匹配（顺序即检查顺序）。
void ExpectFields(const std::vector<Incompatibility>& problems,
                  std::initializer_list<const char*> expected, int line) {
    ++g_checks;
    std::vector<std::string> actual;
    for (const Incompatibility& problem : problems) {
        actual.push_back(problem.field);
    }
    bool matches = actual.size() == expected.size();
    if (matches) {
        size_t index = 0;
        for (const char* field : expected) {
            if (actual[index] != field) {
                matches = false;
                break;
            }
            ++index;
        }
    }
    if (!matches) {
        Fail(__FILE__, line,
             "不兼容字段不符：期望 [" + ExpectedText(expected) + "]，实际 [" + FieldsOf(problems) +
                 "]");
        return;
    }
    for (const Incompatibility& problem : problems) {
        ++g_checks;
        if (problem.detail.empty()) {
            Fail(__FILE__, line, "不兼容项 " + problem.field + " 的 detail 为空");
        }
    }
}

// ---------------------------------------------------------------- 1. 完全兼容

void TestIdentical() {
    CHECK(keel::CheckCompatibility(Qos{}, Qos{}).empty());

    const Qos qos = FullQos();
    CHECK(keel::CheckCompatibility(qos, qos).empty());
}

// ---------------------------------------------------------------- 2. 每条规则

void TestRuleReliability() {
    Qos requested;
    requested.reliability = Reliability::kReliable;
    const std::vector<Incompatibility> problems = keel::CheckCompatibility(Qos{}, requested);
    ExpectFields(problems, {"reliability"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "reliable"));
    CHECK(Contains(DetailOf(problems), "best_effort"));

    // 反向不是冲突：reliable 发布者满足 best_effort 订阅者。
    Qos offered;
    offered.reliability = Reliability::kReliable;
    CHECK(keel::CheckCompatibility(offered, Qos{}).empty());
}

void TestRuleDurability() {
    Qos requested;
    requested.durability = Durability::kTransientLocal;
    const std::vector<Incompatibility> problems = keel::CheckCompatibility(Qos{}, requested);
    ExpectFields(problems, {"durability"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "transient_local"));
    CHECK(Contains(DetailOf(problems), "volatile"));

    Qos offered;
    offered.durability = Durability::kTransientLocal;
    CHECK(keel::CheckCompatibility(offered, Qos{}).empty());
}

void TestRuleDeadline() {
    Qos requested;
    requested.deadline_ns = 10'000'000;

    // offered=0 表示不承诺（无限期），满足不了任何有限 deadline。
    std::vector<Incompatibility> problems = keel::CheckCompatibility(Qos{}, requested);
    ExpectFields(problems, {"deadline"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "deadline_ns=10000000"));

    // 提供方周期更长 = 发布更慢，仍然不满足。
    Qos offered;
    offered.deadline_ns = 20'000'000;
    problems = keel::CheckCompatibility(offered, requested);
    ExpectFields(problems, {"deadline"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "deadline_ns=20000000"));
    CHECK(Contains(DetailOf(problems), "更长"));

    // 提供方更快：兼容。
    offered.deadline_ns = 5'000'000;
    CHECK(keel::CheckCompatibility(offered, requested).empty());

    // 相等：兼容。
    offered.deadline_ns = requested.deadline_ns;
    CHECK(keel::CheckCompatibility(offered, requested).empty());

    // 请求方不设 deadline：任何提供方都满足（包括 0）。
    Qos relaxed;
    CHECK(keel::CheckCompatibility(Qos{}, relaxed).empty());
}

void TestRuleLiveliness() {
    Qos requested;
    requested.liveliness_ns = 1'000'000'000;

    std::vector<Incompatibility> problems = keel::CheckCompatibility(Qos{}, requested);
    ExpectFields(problems, {"liveliness"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "liveliness_ns=1000000000"));

    Qos offered;
    offered.liveliness_ns = 2'000'000'000;
    problems = keel::CheckCompatibility(offered, requested);
    ExpectFields(problems, {"liveliness"}, __LINE__);

    offered.liveliness_ns = 500'000'000;  // 租期更短：更严格，兼容
    CHECK(keel::CheckCompatibility(offered, requested).empty());

    offered.liveliness_ns = requested.liveliness_ns;
    CHECK(keel::CheckCompatibility(offered, requested).empty());
}

void TestRuleHistory() {
    Qos requested;
    requested.history = History::kKeepAll;
    const std::vector<Incompatibility> problems = keel::CheckCompatibility(Qos{}, requested);
    ExpectFields(problems, {"history"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "keep_all"));
    CHECK(Contains(DetailOf(problems), "keep_last"));

    // 反向兼容：keep_all 提供方满足 keep_last 请求。
    Qos offered;
    offered.history = History::kKeepAll;
    CHECK(keel::CheckCompatibility(offered, Qos{}).empty());

    // 两端都 keep_all：兼容。
    CHECK(keel::CheckCompatibility(offered, requested).empty());
}

void TestRuleDepth() {
    Qos requested;
    requested.depth = 3;
    const std::vector<Incompatibility> problems = keel::CheckCompatibility(Qos{}, requested);
    ExpectFields(problems, {"depth"}, __LINE__);
    CHECK(Contains(DetailOf(problems), "depth=3"));
    CHECK(Contains(DetailOf(problems), "depth=1"));

    // 提供方同样深或更深：兼容。
    Qos offered;
    offered.depth = 3;
    CHECK(keel::CheckCompatibility(offered, requested).empty());
    offered.depth = 8;
    CHECK(keel::CheckCompatibility(offered, requested).empty());
}

// ---------------------------------------------------------------- 3. 一次报全

void TestMultipleIncompatibilities() {
    Qos offered;  // best_effort / volatile / keep_last(1) / deadline=0
    Qos requested;
    requested.reliability = Reliability::kReliable;
    requested.durability = Durability::kTransientLocal;
    requested.deadline_ns = 10'000'000;

    const std::vector<Incompatibility> problems = keel::CheckCompatibility(offered, requested);
    CHECK(problems.size() == 3);
    ExpectFields(problems, {"reliability", "durability", "deadline"}, __LINE__);
    if (problems.size() == 3) {  // 失败时也安全：上面的 CHECK 不中断函数
        CHECK(Contains(problems[0].detail, "reliable"));
        CHECK(Contains(problems[1].detail, "transient_local"));
        CHECK(Contains(problems[2].detail, "deadline"));
    }
}

// ---------------------------------------------------------------- 4. ToString

void TestToString() {
    const std::string text = keel::ToString(FullQos());
    CHECK(Contains(text, "reliability=reliable"));
    CHECK(Contains(text, "durability=transient_local"));
    CHECK(Contains(text, "history=keep_last"));
    CHECK(Contains(text, "depth=4"));
    CHECK(Contains(text, "deadline_ns=10000000"));
    CHECK(Contains(text, "lifespan_ns=2000000"));
    CHECK(Contains(text, "liveliness_ns=500000000"));
    CHECK(text.find('\n') == std::string::npos);

    CHECK(keel::ToString(Qos{}) ==
          "reliability=best_effort durability=volatile history=keep_last depth=1 "
          "deadline_ns=0 lifespan_ns=0 liveliness_ns=0");
}

// ---------------------------------------------------------------- 5. 数据面映射

void TestChannelParams() {
    // 默认：latest(1)。
    {
        const ChannelParams params = keel::ToChannelParams(Qos{});
        CHECK(params.depth == 1);
        CHECK(!params.queue_semantics);
        CHECK(params.drop_oldest);
    }
    // reliable → 必须用队列语义。
    {
        Qos qos;
        qos.reliability = Reliability::kReliable;
        const ChannelParams params = keel::ToChannelParams(qos);
        CHECK(params.queue_semantics);
        CHECK(params.depth == 1);
    }
    // keep_last(depth=3)：即使 best_effort 也把深度原样带下去。
    {
        Qos qos;
        qos.depth = 3;
        const ChannelParams params = keel::ToChannelParams(qos);
        CHECK(params.depth == 3);
        CHECK(!params.queue_semantics);
        CHECK(params.drop_oldest);
    }
    // reliable + keep_last(3)：控制指令的典型形态。
    {
        Qos qos;
        qos.reliability = Reliability::kReliable;
        qos.depth = 3;
        const ChannelParams params = keel::ToChannelParams(qos);
        CHECK(params.depth == 3);
        CHECK(params.queue_semantics);
    }
    // keep_all：深度无界，映射到哨兵，且必须用队列语义。
    {
        Qos qos;
        qos.history = History::kKeepAll;
        const ChannelParams params = keel::ToChannelParams(qos);
        CHECK(params.depth == keel::kKeepAllDepth);
        CHECK(params.depth == std::numeric_limits<size_t>::max());
        CHECK(params.queue_semantics);
    }
    // transient_local 需要历史留得住，因此也用队列语义。
    {
        Qos qos;
        qos.durability = Durability::kTransientLocal;
        CHECK(keel::ToChannelParams(qos).queue_semantics);
    }
    // depth=0 视为未声明，落到数据面至少 1 个槽。
    {
        Qos qos;
        qos.depth = 0;
        const ChannelParams params = keel::ToChannelParams(qos);
        CHECK(params.depth == 1);
        CHECK(!params.queue_semantics);
        CHECK(params.drop_oldest);
    }
    // keep_all 时 depth 字段被哨兵覆盖，不再看原始值。
    {
        Qos qos;
        qos.history = History::kKeepAll;
        qos.depth = 0;
        CHECK(keel::ToChannelParams(qos).depth == keel::kKeepAllDepth);
    }
}

// ---------------------------------------------------------------- 6. 边界

void TestZeroBoundaries() {
    // depth=0 两端相同、时间字段全 0：不误报。
    Qos zero;
    zero.depth = 0;
    CHECK(keel::CheckCompatibility(zero, zero).empty());

    // 提供方更深、发布更快、租期更短：都不误报。
    Qos offered;
    offered.depth = 8;
    offered.deadline_ns = 5'000'000;
    offered.liveliness_ns = 1'000'000;
    Qos requested;
    requested.depth = 2;
    requested.deadline_ns = 10'000'000;
    requested.liveliness_ns = 2'000'000;
    CHECK(keel::CheckCompatibility(offered, requested).empty());

    // 请求方 depth=0 / deadline=0 / liveliness=0：不设要求，不误报。
    Qos relaxed;
    relaxed.depth = 0;
    relaxed.deadline_ns = 0;
    relaxed.liveliness_ns = 0;
    CHECK(keel::CheckCompatibility(offered, relaxed).empty());

    // lifespan 不参与 RxO：两端差异不产生不兼容。
    Qos short_lived;
    short_lived.lifespan_ns = 1'000'000;
    Qos long_lived;
    long_lived.lifespan_ns = 9'000'000;
    CHECK(keel::CheckCompatibility(short_lived, long_lived).empty());
    CHECK(keel::CheckCompatibility(long_lived, short_lived).empty());
}

}  // namespace

int main() {
    TestIdentical();
    TestRuleReliability();
    TestRuleDurability();
    TestRuleDeadline();
    TestRuleLiveliness();
    TestRuleHistory();
    TestRuleDepth();
    TestMultipleIncompatibilities();
    TestToString();
    TestChannelParams();
    TestZeroBoundaries();

    if (g_failures != 0) {
        std::printf("%s 项检查中有 %s 项失败\n", std::to_string(g_checks).c_str(),
                    std::to_string(g_failures).c_str());
        return 1;
    }
    std::printf("全部 %s 项检查通过\n", std::to_string(g_checks).c_str());
    return 0;
}
