// tools/keel_run_plugin_demo.cc —— 一个**真能跑**的 keel 组件插件（.so）。
//
// 这个文件存在的唯一理由：`include/keel/runtime.h` 的 `LoadPlugin()` 在此之前
// **没有任何调用点**。dlopen / dlsym / ABI 闸门 / 工厂注册 / 跨模块构造与析构，
// 全都只有"能编过"，没有"跑过"。把一个 .so 摆进仓库、再由
// `tests/keel_run_test.sh` 用它真跑一次，这条路径才从"编译通过"变成"被执行过"。
//
// ================================================================ 它实现什么
//
// 两个组件，行为都能在 `keel-run` 的报告里被**逐字读到**：
//
//   plugin_source    没有输入；每拍发一帧 value = 1000（基数）、hops = 0。
//   plugin_plus_one  排空输入、取最后一帧；value + 1、hops + 1 后往所有输出发。
//
// 1000 是刻意的：内置示例的 source 发的是 value = 1，所以报告里一旦出现
// value = 1000 / 1001，这些字节就**只能**来自本插件（内置实现里没有任何一处会写出
// 1000）。测试断言的就是这两个数，见 tests/keel_run_test.sh 的"插件端到端"一节。
//
// 两个组件都实现 `InstrumentedComponent`（可选自检接口，见 runtime.h）：
//
//   camera   steps=… out=… last_value_out=1000
//   detector … in=… out=… last_value_in=1000 last_value_out=1001
//   tracker  … last_value=1001 last_hops=1            <- 内置 sink 收到的是插件写的字节
//
// 其中 `last_value_in` / `last_value_out` 是插件**自己的**成员变量，不是运行期
// 替它算的：这一行就是"数据真的流过插件代码、且 +1 生效"的直接证据。
//
// ================================================================ 插件契约（三条）
//
// 1. **数据面是纯头文件；少数薄封装要 PAL**。`Publisher::Publish` / `Subscriber::Read`
//    / `Counter` / `Histogram` 全是 inline 的；但 `ComponentContext::NowNs()` 内部调
//    `pal::MonotonicNs()`（实现在 src/pal/clock_posix.cc），所以本插件链接了
//    `keel::pal`。这是**测出来**的，不是猜的：本目标开着 `-Wl,--no-undefined`，
//    第一次构建就是被它挡下的（`undefined reference to keel::pal::MonotonicNs()`）。
//    链进来的是插件**自己的**那份副本，宿主不需要 `-rdynamic` 导出任何符号，
//    所以同一个 .so 能被任意一份 keel-run 加载。反过来说：**不要**依赖宿主导出
//    符号——可执行文件默认不导出动态符号，那会变成客户现场的 dlopen 失败。
//    （C++ 运行期库同理：插件的 `std::string` / `std::function` 与宿主是同一份
//    libstdc++，这是"插件与主程序必须同一个 C++ 运行期"的前提。）
//
// 2. **导出三个 `extern "C"` 符号**（名字是 runtime.h 的契约，改一个就加载不了）：
//
//        uint64_t keel_runtime_plugin_abi();                  // 必须 == kPluginAbi
//        uint64_t keel_runtime_plugin_layout();               // 必须 == kPluginLayoutFingerprint
//        void     keel_runtime_register(ComponentRegistry&);  // 注册组件
//
//    顺序由宿主保证（先查版本 + 布局指纹、再调注册函数）：`keel_runtime_register`
//    一旦执行就在写主程序的注册表，版本或布局不匹配时那次调用本身已经是 UB
//    （虚表布局不同 = 跳到错误的槽位；结构体布局不同 = 读错字段偏移），所以它
//    不能自己承担"发现不匹配"的责任。
//
//    ABI 版本不是一个可有可无的序号：`Component` / `ComponentContext` 的虚表布局、
//    `ComponentBuildInput` 的字段偏移、`ComponentRegistry` 的布局，全部是 ABI 的
//    一部分。头文件改了一处而插件没重编，`Step()` 就跳到别的槽位上去了。版本号
//    管虚表/语义；布局指纹（编译期常量，见 runtime.h）管 sizeof/alignof/字段偏移，
//    加一个字段就自动失效，不依赖人记得 bump。
//
// 3. **载荷布局是与"图"的契约，不是与运行期的契约**。本插件复用 runtime.h 里的
//    示例线格式 `demo::Frame`（40 B、可平凡复制），因此可以直接塞进
//    examples/full_stack.yaml（payload_bytes: 40）而不必改图。真实组件当然可以
//    定义自己的线格式，代价是图里的 payload_bytes 要跟着改——想让它变成 Build 期
//    错误，就用 `PortAccess::type` / `TypeDesc` 在图上声明类型（见 docs/27-context.md）。
//
// ================================================================ 生命周期（谁拥有谁）
//
//     .so  ──(dlopen，一次，进程级)──>  主程序
//      │                                    │
//      ├──注册──> ComponentRegistry 里的 std::function（代码指针在 .so 里）
//      │                                    │
//      └────────> Component 实例（虚表也在 .so 里）
//
// 三样东西必须同时活着：.so 的代码、注册表里的工厂、实例的虚表。`keel-run` 里
// 三者都活到进程退出，所以宿主"永不 dlclose"是唯一正确的策略（理由与替代方案
// 见 runtime.h 的 `LoadPlugin` 注释）。本文件里组件的**析构函数因此要能安全地
// 跑在 main 返回之后**——它确实会（Scheduler 析构 → 组件析构 → 之后才轮到
// 静态析构）。反过来说：不要在插件里注册任何"依赖进程已退出"的 atexit 钩子。

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "keel/runtime.h"

namespace {

namespace kr = keel::runtime;

/// 本插件的线格式：与内置示例组件同一个 `demo::Frame`（40 B），这样插件组件
/// 能直接放进 examples/full_stack.yaml 与内置 source/sink 混跑。
using Frame = kr::demo::Frame;

/// plugin_source 的负载基数。内置 source 发 1，这里发 1000：报告里一眼分得清
/// 哪个数来自插件。**不要**改成 1——测试靠"出现 1000/1001"来证明字节来自插件。
constexpr int32_t kSourceValue = 1000;

/// 每拍最多排空的帧数。与内置实现同口径（runtime.h 的 kMaxDrainPerStep）：
/// 生产者远快于消费者时，这一拍也必须返回，否则超期会被误报成实时性问题。
constexpr size_t kMaxDrainPerStep = 64;

/// 装配失败的诊断出口：`input.error` 会被 Runtime 连同组件名/实现名一起报出来
/// （`组件 "X" 的实现 "Y" 构建失败：<这里写的这句话>`，退出码 4）。
std::unique_ptr<keel::Component> Reject(const kr::ComponentBuildInput& input,
                                        const std::string& reason) {
    if (input.error != nullptr) {
        *input.error = reason;
    }
    return nullptr;
}

std::string JoinNames(const std::vector<std::string>& names) {
    std::string text;
    for (size_t i = 0; i < names.size(); ++i) {
        if (i != 0) {
            text += "、";
        }
        text += names[i];
    }
    return text.empty() ? std::string("（无）") : text;
}

/// 两个演示组件共用的骨架：解析端口、注册指标、每拍计时、排空输入。
///
/// 注意它做的事与 runtime.h 里的 `DemoComponent` 是同构的——这不是复制粘贴的
/// 偷懒，而是本文件的论点：**组件需要的东西全在公开头文件里**，一个仓库外的
/// 插件作者照着自己写一遍就够了（PAL 那层薄封装自己链进来即可），不需要运行期
/// 为插件做任何特殊照顾。
class PluginComponent : public keel::Component, public kr::InstrumentedComponent {
public:
    explicit PluginComponent(const kr::ComponentBuildInput& input)
        : ctx_(input.ctx), spec_(input.spec), services_(input.services) {}

    /// 按图上的名字解析端口并缓存指标指针。由工厂在构造之后立刻调用；
    /// 失败返回 false 并写 `*error`。
    bool Resolve(std::string* error) {
        for (const std::string& name : spec_.outputs) {
            keel::Publisher* publisher = ctx_.Publish(name.c_str());
            if (publisher == nullptr) {
                return Fail(error, "组件 \"" + spec_.name + "\" 的输出通道 \"" + name +
                                       "\" 拿不到发布端：" + ctx_.LastError());
            }
            OutputPort port;
            port.name = name;
            port.publisher = publisher;
            outputs_.push_back(std::move(port));
        }
        for (const std::string& name : spec_.inputs) {
            keel::Subscriber* subscriber = ctx_.Subscribe(name.c_str());
            if (subscriber == nullptr) {
                return Fail(error, "组件 \"" + spec_.name + "\" 的输入通道 \"" + name +
                                       "\" 拿不到订阅端：" + ctx_.LastError());
            }
            InputPort port;
            port.name = name;
            port.subscriber = subscriber;
            // 缓冲区就是槽位大小：读永远不会 kTooSmall，也就不会出现"读了半帧"。
            port.buffer.resize(subscriber->payload_bytes());
            inputs_.push_back(std::move(port));
        }

        // 指标走 ComponentContext（而不是自己 new）：注册名会自动带组件名前缀，
        // 于是 `keel-run` 的 metrics JSON 里能看到 camera.steps / detector.steps，
        // 与内置组件同一套命名。
        latency_ = &ctx_.Histogram("step_ns");
        steps_ = &ctx_.Counter("steps");
        frames_in_ = &ctx_.Counter("frames_in");
        frames_out_ = &ctx_.Counter("frames_out");
        digest_errors_ = &ctx_.Counter("digest_errors");
        short_frames_ = &ctx_.Counter("short_frames");
        publish_failures_ = &ctx_.Counter("publish_failures");
        svc_calls_ = &ctx_.Counter("svc_calls");
        svc_ok_ = &ctx_.Counter("svc_ok");
        svc_err_ = &ctx_.Counter("svc_err");

        // 本组件是客户端的那些服务：每条服务每拍调一次，校验响应是请求的原样回显。
        // 这一条穿过的是**另一条**跨模块路径：`ctx.Call` 的实现整个在主程序里，
        // 插件只经由虚函数表调它，返回值 `ContextCallResult` 是跨模块按值传递的
        // 结构体——它最能证明"两个模块用的是同一份头文件"（ABI 一旦不同，这里
        // 读到的是错位的字段，而不会链接失败）。
        for (const keel::deploy::ServiceSpec* service : services_) {
            if (service == nullptr) {
                continue;
            }
            if (service->request_bytes == 0 || service->response_bytes == 0) {
                return Fail(error, "组件 \"" + spec_.name + "\" 的服务客户端 \"" + service->name +
                                       "\" 载荷为 0：request_bytes / response_bytes 必须是正数");
            }
            ServiceProbe probe;
            probe.spec = service;
            // 请求长度取 min(request, response)：回显要放得进响应槽位。
            probe.request.assign(std::min(service->request_bytes, service->response_bytes), 0);
            probe.response.assign(service->response_bytes, 0);
            probes_.push_back(std::move(probe));
        }
        return true;
    }

    /// `keel-run` 的"数据流"一节读的就是这里。
    std::vector<std::pair<std::string, uint64_t>> FlowCounters() const override {
        std::vector<std::pair<std::string, uint64_t>> out;
        out.emplace_back("steps", steps_->value());
        // 名字必须是 in / out：`keel-run` 的端到端判据按这两个名字取数
        // （tools/keel_run.cc 的 ComputeE2E）。这是一个**没有被类型系统表达出来**
        // 的约定，插件若改名，e2e 那一节就会把它们当成"没有计数"。
        if (!inputs_.empty()) {
            out.emplace_back("in", frames_in_->value());
        }
        if (!outputs_.empty()) {
            out.emplace_back("out", frames_out_->value());
        }
        if (!inputs_.empty()) {
            out.emplace_back("last_value_in", static_cast<uint64_t>(last_value_in_));
        }
        out.emplace_back("last_value_out", static_cast<uint64_t>(last_value_out_));
        if (digest_errors_->value() != 0) {
            out.emplace_back("digest_err", digest_errors_->value());
        }
        if (short_frames_->value() != 0) {
            out.emplace_back("short", short_frames_->value());
        }
        if (publish_failures_->value() != 0) {
            out.emplace_back("pub_fail", publish_failures_->value());
        }
        if (!probes_.empty()) {
            out.emplace_back("svc_calls", svc_calls_->value());
            out.emplace_back("svc_ok", svc_ok_->value());
            out.emplace_back("svc_err", svc_err_->value());
        }
        return out;
    }

    const keel::Histogram& StepLatency() const override { return *latency_; }

protected:
    struct OutputPort {
        std::string name;
        keel::Publisher* publisher = nullptr;
    };

    struct InputPort {
        std::string name;
        keel::Subscriber* subscriber = nullptr;
        std::vector<std::byte> buffer;
        uint64_t last_seq = 0;
        bool have_seq = false;  // kLatest 通道上"同一帧会被反复读到"的去重依据
    };

    /// 一条服务的探针（本组件是客户端的那些服务）。
    struct ServiceProbe {
        const keel::deploy::ServiceSpec* spec = nullptr;
        std::vector<uint8_t> request;
        std::vector<uint8_t> response;
    };

    /// 往所有输出端口发同一帧。载荷装不下时**不发**并计数：发半帧只会让读侧把
    /// "图配置错了"误当成"帧损坏"。
    void PublishFrame(const Frame& frame) {
        for (OutputPort& port : outputs_) {
            if (port.publisher->payload_bytes() < sizeof(Frame)) {
                short_frames_->Add(1);
                continue;
            }
            if (!port.publisher->Publish(&frame, sizeof(Frame))) {
                publish_failures_->Add(1);
                continue;
            }
            frames_out_->Add(1);
        }
        last_value_out_ = frame.value;
    }

    /// 排空一个输入端口，只保留最后一帧。返回读到的帧数。
    ///
    /// 与内置实现同一套语义：kQueue 通道把积压全部消费掉（下游按自己的节奏跟），
    /// kLatest 通道读同一个 seq 第二次就停（否则会空转）。
    size_t DrainPort(InputPort& port, Frame* last, bool* have_last) {
        size_t count = 0;
        for (size_t i = 0; i < kMaxDrainPerStep; ++i) {
            uint64_t seq = 0;
            const keel::dp::ReadStatus status =
                port.subscriber->Read(port.buffer.data(), port.buffer.size(), &seq);
            if (status != keel::dp::ReadStatus::kOk) {
                break;  // kEmpty（没新帧）/ kTorn（被覆盖，下一拍再看）：都不是错误
            }
            if (port.have_seq && seq == port.last_seq) {
                break;  // kLatest：没有新帧
            }
            port.have_seq = true;
            port.last_seq = seq;
            ++count;
            frames_in_->Add(1);
            if (port.buffer.size() < sizeof(Frame)) {
                short_frames_->Add(1);
                continue;
            }
            std::memcpy(last, port.buffer.data(), sizeof(Frame));
            *have_last = true;
            if (kr::demo::FrameDigest(*last) != last->digest) {
                digest_errors_->Add(1);
            }
        }
        return count;
    }

    /// 每拍对每个"本组件是客户端"的服务各调用一次，并校验响应是请求的原样回显。
    ///
    /// 为什么由组件自己调、而不是运行期代劳：`ctx.Call()` 的权限与尺寸契约是按
    /// **组件**判定的（clients 列表、request/response 上限），代劳会让"这个组件到底
    /// 有没有在调服务"从图上看不出来。运行期只负责把服务端 Poll 起来。
    void ProbeServices() {
        for (ServiceProbe& probe : probes_) {
            if (probe.spec == nullptr || probe.request.empty()) {
                continue;
            }
            std::fill(probe.request.begin(), probe.request.end(), static_cast<uint8_t>(0xA5));
            if (probe.request.size() >= sizeof(uint64_t)) {
                const uint64_t id = svc_calls_->value() + 1;
                std::memcpy(probe.request.data(), &id, sizeof(id));
            }
            const uint64_t timeout_ns =
                probe.spec->timeout_ns != 0 ? probe.spec->timeout_ns : 1000000ull;
            const keel::ContextCallResult result =
                ctx_.Call(probe.spec->name.c_str(), probe.request.data(), probe.request.size(),
                          probe.response.data(), probe.response.size(), timeout_ns);
            svc_calls_->Add(1);
            const bool echoed =
                result.ok() && result.response_bytes == probe.request.size() &&
                std::memcmp(probe.response.data(), probe.request.data(), probe.request.size()) == 0;
            (echoed ? svc_ok_ : svc_err_)->Add(1);
        }
    }

    /// 每拍收尾：记一次耗时、一步、一次心跳（`keel-run` 默认不建看门狗，
    /// ReportHealth 返回 false 是正常的，不要因此报错）。
    void FinishStep(uint64_t start_ns) {
        latency_->Record(ctx_.NowNs() - start_ns);
        steps_->Add(1);
        (void)ctx_.ReportHealth();
    }

    keel::ComponentContext& ctx_;
    const keel::deploy::ComponentSpec& spec_;
    std::vector<const keel::deploy::ServiceSpec*> services_;
    std::vector<InputPort> inputs_;
    std::vector<OutputPort> outputs_;
    std::vector<ServiceProbe> probes_;

    keel::Histogram* latency_ = nullptr;
    keel::Counter* steps_ = nullptr;
    keel::Counter* frames_in_ = nullptr;
    keel::Counter* frames_out_ = nullptr;
    keel::Counter* digest_errors_ = nullptr;
    keel::Counter* short_frames_ = nullptr;
    keel::Counter* publish_failures_ = nullptr;
    keel::Counter* svc_calls_ = nullptr;
    keel::Counter* svc_ok_ = nullptr;
    keel::Counter* svc_err_ = nullptr;

    int32_t last_value_in_ = 0;
    int32_t last_value_out_ = 0;

private:
    static bool Fail(std::string* error, const std::string& message) {
        if (error != nullptr) {
            *error = message;
        }
        return false;
    }
};

/// 源：没有输入，每拍发一帧（value = 1000、hops = 0）。
class PluginSource final : public PluginComponent {
public:
    using PluginComponent::PluginComponent;

    bool Step() override {
        const uint64_t start_ns = ctx_.NowNs();
        if (ctx_.ShouldAbort()) {
            return false;  // 主线程请求停机：Scheduler 会 join 掉本线程
        }
        ProbeServices();
        Frame frame;
        frame.seq = ++seq_;
        frame.src_seq = frame.seq;
        frame.ns = ctx_.NowNs();
        frame.hops = 0;
        frame.value = kSourceValue;
        frame.digest = kr::demo::FrameDigest(frame);
        PublishFrame(frame);
        FinishStep(start_ns);
        return true;
    }

private:
    uint64_t seq_ = 0;
};

/// 滤镜：排空输入取最后一帧，value + 1 / hops + 1 后往所有输出发。
///
/// "+1" 就是本插件的全部业务。它之所以够用，是因为它**不可能**由内置实现产生：
/// 内置 source 的基数是 1，本插件 source 的基数是 1000，所以报告里出现 1001
/// 只可能是"数据流过了本文件里的这一行 `frame.value += 1`"。
class PluginPlusOne final : public PluginComponent {
public:
    using PluginComponent::PluginComponent;

    bool Step() override {
        const uint64_t start_ns = ctx_.NowNs();
        if (ctx_.ShouldAbort()) {
            return false;
        }
        ProbeServices();
        Frame latest{};
        bool have = false;
        for (InputPort& port : inputs_) {
            DrainPort(port, &latest, &have);
        }
        if (have) {
            last_value_in_ = latest.value;
            latest.value += 1;  // <- 要被观测到的那个 +1
            latest.hops += 1;
            latest.seq = ++seq_;
            latest.ns = ctx_.NowNs();
            latest.digest = kr::demo::FrameDigest(latest);
            PublishFrame(latest);
            last_value_out_ = latest.value;
        }
        FinishStep(start_ns);
        return true;
    }

private:
    uint64_t seq_ = 0;
};

std::unique_ptr<keel::Component> MakePluginSource(const kr::ComponentBuildInput& input) {
    if (!input.spec.inputs.empty()) {
        return Reject(input, "plugin_source 是源（0 个输入），而图上的组件 \"" + input.spec.name +
                                 "\" 声明了 " + std::to_string(input.spec.inputs.size()) +
                                 " 个输入（" + JoinNames(input.spec.inputs) +
                                 "）：用 --component 把它绑到一个纯源组件上");
    }
    if (input.spec.outputs.empty()) {
        return Reject(input, "plugin_source 需要至少 1 个输出，而图上的组件 \"" + input.spec.name +
                                 "\" 没有输出");
    }
    auto component = std::make_unique<PluginSource>(input);
    if (!component->Resolve(input.error)) {
        return nullptr;
    }
    return component;
}

std::unique_ptr<keel::Component> MakePluginPlusOne(const kr::ComponentBuildInput& input) {
    if (input.spec.inputs.empty()) {
        return Reject(input, "plugin_plus_one 需要至少 1 个输入，而图上的组件 \"" +
                                 input.spec.name + "\" 没有输入");
    }
    if (input.spec.outputs.empty()) {
        return Reject(input, "plugin_plus_one 需要至少 1 个输出，而图上的组件 \"" +
                                 input.spec.name + "\" 没有输出（它是纯汇）：用 --component " +
                                 "把它绑到一个既读又写的组件上");
    }
    auto component = std::make_unique<PluginPlusOne>(input);
    if (!component->Resolve(input.error)) {
        return nullptr;
    }
    return component;
}

/// 注册一个组件；失败时大声打一行 stderr。
///
/// 为什么是 stderr 而不是返回值：`keel_runtime_register` 的签名是 `void`（runtime.h
/// 的 PluginRegisterFn），插件**没有**回传错误的通道。宿主那边的判据是"注册表 size
/// 有没有变"：一个都没注册上时 `LoadPlugin` 会返回 false（见 docs/61 §12.7），但
/// "**为什么**没注册上"只有插件知道，所以每个 Register 的失败原因必须打出来。
void RegisterOne(kr::ComponentRegistry* registry, const char* name, kr::ComponentFactory factory) {
    std::string error;
    if (!registry->Register(name, std::move(factory), &error)) {
        std::fprintf(stderr, "keel 插件 %s: %s\n", "keel_plugin_demo", error.c_str());
    }
}

}  // namespace

// ---------------------------------------------------------------- 插件入口

/// ABI 版本：插件编译时看到的 `kPluginAbi`。宿主拿它与自己的值比，不相等就拒绝加载
/// （返回值之后宿主才 dlsym `keel_runtime_register`，所以本函数必须是**纯的**：
/// 不碰注册表、不分配、不依赖任何初始化顺序）。
extern "C" uint64_t keel_runtime_plugin_abi() {
    return kr::kPluginAbi;
}

/// 布局指纹：插件编译时看到的 `kPluginLayoutFingerprint`。宿主与自己的比，不相等就
/// 拒绝加载。它和上面的版本号是**两个独立的值**：版本号可以一样，而结构体布局已经
/// 因为"加了一个字段但没人 bump"变得不同——那种情况下只有这个值会变。
extern "C" uint64_t keel_runtime_plugin_layout() {
    return kr::kPluginLayoutFingerprint;
}

/// 注册本插件提供的组件。`registry` 由主程序创建并持有，插件只往里面加。
extern "C" void keel_runtime_register(kr::ComponentRegistry& registry) {
    RegisterOne(&registry, "plugin_source", MakePluginSource);
    RegisterOne(&registry, "plugin_plus_one", MakePluginPlusOne);
}
