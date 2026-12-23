# Keel API 参考

> 平台：Linux（x86-64 / aarch64）。验证状态：部分验证。最后同步：2026-12-16。
>
> 本文件由 `tools/gen_api_docs.py` 自动生成，请勿手工编辑。
>
> 生成命令：`python tools/gen_api_docs.py --include include/keel --out docs/23-api-reference.md`

<a id="overview"></a>
## 概览

| 指标 | 数量 |
| --- | --- |
| 模块组 | 10 |
| 头文件（节） | 72 |
| 类 / 结构体 / 联合体 | 220 |
| 枚举 | 51 |
| 类内公开方法 | 884 |
| 公开字段 | 931 |
| 类型别名（类内 + 命名空间级） | 30 |
| 命名空间级自由函数 | 374 |
| 命名空间级常量 | 131 |
| 宏 | 13 |
| 解析退化警告 | 0 |

<a id="rules"></a>
## 阅读说明

- 按**模块分组**：每组开头一句话说明这一层负责什么，组内每个头文件一节；`class keel::X` / `struct keel::X` / `enum keel::X` 为一个条目，标题下给出**文件路径 + 行号**链接（可点击跳到源码）。
- 类成员按「嵌套类型 → 类型别名 → 字段 → 方法」排列，方法保留源码中的顺序。
- 模板类/结构体在标题、目录与索引里带模板形参（`class keel::ports::InputPort<T>`，形参名取自源码里的 `template <...>`）；模板成员函数保留 `template <...>` 前缀。
- 注释取自紧邻声明的 `///` 块，或字段/枚举值同一行的 `//` / `///<` 注释，内容按原样保留（仅做 Markdown 转义）。
- 不收录：`private:` / `protected:` 区段、`namespace detail` 与 `*_detail` 命名空间、`internal` 命名空间、`detail/` 与 `test/` 目录下的私有头、`#include`、`static_assert`、前向声明、类外成员定义、类外嵌套类型定义。
- 宏只收录带文档注释的宏，以及 `KEEL_` 前缀的取值宏（函数式宏按原样给出名字与形参，不展开宏体）；由宏**生成**的声明不在本文件的覆盖范围内（见文末说明）。
- 解析采用正则 + 括号配对启发式，不使用 libclang；无法解析的片段会以 `cpp` 代码块原样保留（并在文件末尾列出警告）。

## 目录

- [概览](#overview)
- [阅读说明](#rules)
- [API 索引](#index)
- [数据面](#group-dataplane)
  - [`include/keel/channel.h`](#mod-channel-h) · 3 枚举 · 6 类 · 86 方法 · 1 函数
    - [enum `keel::Delivery`](#e-keel-delivery)
    - [enum `keel::RecoveryPolicy`](#e-keel-recoverypolicy)
    - [enum `keel::Integrity`](#e-keel-integrity)
    - [struct `keel::ChannelOptions`](#s-keel-channeloptions)
    - [class `keel::Publisher`](#c-keel-publisher)
      - [class `keel::Publisher::Loan`](#c-keel-publisher-loan)
      - [struct `keel::Publisher::LoanStats`](#s-keel-publisher-loanstats)
    - [class `keel::Subscriber`](#c-keel-subscriber)
      - [struct `keel::Subscriber::AuthStats`](#s-keel-subscriber-authstats)
  - [`include/keel/dp/ring.h`](#mod-dp-ring-h) · 4 枚举 · 6 类 · 45 方法 · 2 函数 · 1 常量
    - [enum `keel::dp::Overwrite`](#e-keel-dp-overwrite)
    - [enum `keel::dp::PublishStatus`](#e-keel-dp-publishstatus)
    - [enum `keel::dp::ReadStatus`](#e-keel-dp-readstatus)
    - [enum `keel::dp::LoanStatus`](#e-keel-dp-loanstatus)
    - [struct `keel::dp::RingLayout`](#s-keel-dp-ringlayout)
    - [struct `keel::dp::WriteLoan`](#s-keel-dp-writeloan)
    - [struct `keel::dp::ReaderSlot`](#s-keel-dp-readerslot)
    - [struct `keel::dp::RingHeader`](#s-keel-dp-ringheader)
    - [class `keel::dp::Ring`](#c-keel-dp-ring)
      - [struct `keel::dp::Ring::SegmentInfo`](#s-keel-dp-ring-segmentinfo)
  - [`include/keel/dp/ring_impl.h`](#mod-dp-ring-impl-h)
  - [`include/keel/qos.h`](#mod-qos-h) · 3 枚举 · 3 类 · 4 方法 · 4 函数 · 1 常量
    - [enum `keel::Reliability`](#e-keel-reliability)
    - [enum `keel::Durability`](#e-keel-durability)
    - [enum `keel::History`](#e-keel-history)
    - [struct `keel::Qos`](#s-keel-qos)
    - [struct `keel::Incompatibility`](#s-keel-incompatibility)
    - [struct `keel::ChannelParams`](#s-keel-channelparams)
  - [`include/keel/e2e.h`](#mod-e2e-h) · 2 枚举 · 3 类 · 3 方法 · 9 函数 · 3 常量
    - [enum `keel::e2e::Crc32cKernel`](#e-keel-e2e-crc32ckernel)
    - [struct `keel::e2e::Header`](#s-keel-e2e-header)
    - [struct `keel::e2e::Crc32cThroughputResult`](#s-keel-e2e-crc32cthroughputresult)
    - [enum `keel::e2e::Verdict`](#e-keel-e2e-verdict)
    - [class `keel::e2e::Checker`](#c-keel-e2e-checker)
  - [`include/keel/e2e_auth.h`](#mod-e2e-auth-h) · 1 枚举 · 2 类 · 13 方法 · 2 函数 · 4 常量
    - [enum `keel::e2e::AuthMode`](#e-keel-e2e-authmode)
    - [struct `keel::e2e::AuthMaterial`](#s-keel-e2e-authmaterial)
    - [class `keel::e2e::Authenticator`](#c-keel-e2e-authenticator)
  - [`include/keel/merger.h`](#mod-merger-h) · 3 类 · 12 方法
    - [struct `keel::MergerOptions`](#s-keel-mergeroptions)
    - [class `keel::Merger`](#c-keel-merger)
      - [struct `keel::Merger::Stats`](#s-keel-merger-stats)
  - [`include/keel/discovery.h`](#mod-discovery-h) · 1 枚举 · 3 类 · 16 方法 · 6 函数 · 4 常量
    - [struct `keel::disc::ChannelInfo`](#s-keel-disc-channelinfo)
    - [enum `keel::disc::VerifyStatus`](#e-keel-disc-verifystatus)
    - [struct `keel::disc::VerifyResult`](#s-keel-disc-verifyresult)
    - [class `keel::disc::Registry`](#c-keel-disc-registry)
  - [`include/keel/service.h`](#mod-service-h) · 1 枚举 · 4 类 · 31 方法 · 9 常量
    - [struct `keel::ServiceOptions`](#s-keel-serviceoptions)
    - [enum `keel::CallStatus`](#e-keel-callstatus)
    - [struct `keel::CallResult`](#s-keel-callresult)
    - [class `keel::ServiceServer`](#c-keel-serviceserver)
    - [class `keel::ServiceClient`](#c-keel-serviceclient)
  - [`include/keel/ports.h`](#mod-ports-h) · 5 类 · 58 方法 · 4 函数 · 1 宏
    - [class `keel::ports::PortBase`](#c-keel-ports-portbase)
    - [class `keel::ports::ComponentPorts`](#c-keel-ports-componentports)
    - [class `keel::ports::ChannelLoan<T>`](#c-keel-ports-channelloan)
    - [class `keel::ports::OutputPort<T>`](#c-keel-ports-outputport)
    - [class `keel::ports::InputPort<T>`](#c-keel-ports-inputport)
- [平台适配层（PAL）](#group-pal)
  - [`include/keel/pal/shm.h`](#mod-pal-shm-h) · 1 类 · 16 方法
    - [class `keel::pal::ShmSegment`](#c-keel-pal-shmsegment)
  - [`include/keel/pal/notify.h`](#mod-pal-notify-h) · 1 类 · 12 方法 · 2 函数
    - [class `keel::pal::Notifier`](#c-keel-pal-notifier)
  - [`include/keel/pal/clock.h`](#mod-pal-clock-h) · 4 类 · 6 方法 · 7 函数
    - [class `keel::pal::ClockMonitor`](#c-keel-pal-clockmonitor)
      - [struct `keel::pal::ClockMonitor::Config`](#s-keel-pal-clockmonitor-config)
      - [struct `keel::pal::ClockMonitor::Reading`](#s-keel-pal-clockmonitor-reading)
      - [struct `keel::pal::ClockMonitor::Status`](#s-keel-pal-clockmonitor-status)
  - [`include/keel/pal/process.h`](#mod-pal-process-h) · 2 函数
  - [`include/keel/pal/rt.h`](#mod-pal-rt-h) · 1 枚举 · 2 类 · 9 函数 · 2 常量
    - [enum `keel::pal::RtPolicy`](#e-keel-pal-rtpolicy)
    - [struct `keel::pal::RtConfig`](#s-keel-pal-rtconfig)
    - [struct `keel::pal::RtStatus`](#s-keel-pal-rtstatus)
- [执行与确定性](#group-exec)
  - [`include/keel/executor.h`](#mod-executor-h) · 3 类 · 14 方法
    - [struct `keel::ComponentStats`](#s-keel-componentstats)
    - [class `keel::Component`](#c-keel-component)
    - [class `keel::Executor`](#c-keel-executor)
  - [`include/keel/scheduler.h`](#mod-scheduler-h) · 2 枚举 · 3 类 · 19 方法 · 3 函数 · 5 常量
    - [enum `keel::SchedPolicy`](#e-keel-schedpolicy)
    - [struct `keel::ScheduleConfig`](#s-keel-scheduleconfig)
      - [enum `keel::ScheduleConfig::OverrunPolicy`](#e-keel-scheduleconfig-overrunpolicy)
    - [class `keel::Scheduler`](#c-keel-scheduler)
      - [struct `keel::Scheduler::Stats`](#s-keel-scheduler-stats)
  - [`include/keel/executor_plan.h`](#mod-executor-plan-h) · 1 类 · 3 函数
    - [struct `keel::SchedulePlan`](#s-keel-scheduleplan)
  - [`include/keel/graph.h`](#mod-graph-h) · 2 枚举 · 11 类 · 27 方法 · 6 函数 · 1 常量
    - [enum `keel::CrossProcessMode`](#e-keel-crossprocessmode)
    - [struct `keel::ServiceCallSpec`](#s-keel-servicecallspec)
    - [struct `keel::NodeSpec`](#s-keel-nodespec)
    - [struct `keel::ServiceRoute`](#s-keel-serviceroute)
    - [struct `keel::GraphOptions`](#s-keel-graphoptions)
    - [struct `keel::Gate`](#s-keel-gate)
    - [struct `keel::Schedule`](#s-keel-schedule)
      - [struct `keel::Schedule::Phase`](#s-keel-schedule-phase)
      - [struct `keel::Schedule::ServiceEdge`](#s-keel-schedule-serviceedge)
    - [struct `keel::GraphNodeStats`](#s-keel-graphnodestats)
    - [enum `keel::GraphRunnerStage`](#e-keel-graphrunnerstage)
    - [struct `keel::GraphRunnerStats`](#s-keel-graphrunnerstats)
    - [class `keel::GraphRunner`](#c-keel-graphrunner)
  - [`include/keel/phase.h`](#mod-phase-h) · 3 类 · 14 方法
    - [class `keel::PhaseLock`](#c-keel-phaselock)
      - [struct `keel::PhaseLock::Config`](#s-keel-phaselock-config)
      - [struct `keel::PhaseLock::Stats`](#s-keel-phaselock-stats)
  - [`include/keel/let.h`](#mod-let-h) · 2 枚举 · 8 类 · 56 方法
    - [class `keel::SimClock`](#c-keel-simclock)
    - [enum `keel::TimeBase`](#e-keel-timebase)
    - [enum `keel::LetClockState`](#e-keel-letclockstate)
    - [struct `keel::ClockMonitor`](#s-keel-clockmonitor)
    - [class `keel::LetContext`](#c-keel-letcontext)
    - [class `keel::LetComponent`](#c-keel-letcomponent)
    - [class `keel::LetExecutor`](#c-keel-letexecutor)
      - [struct `keel::LetExecutor::Config`](#s-keel-letexecutor-config)
      - [struct `keel::LetExecutor::Stats`](#s-keel-letexecutor-stats)
      - [struct `keel::LetExecutor::InputInfo`](#s-keel-letexecutor-inputinfo)
  - [`include/keel/context.h`](#mod-context-h) · 2 枚举 · 9 类 · 91 方法 · 15 函数
    - [class `keel::AuthKeyring`](#c-keel-authkeyring)
    - [enum `keel::PortDirection`](#e-keel-portdirection)
    - [struct `keel::PortAccess`](#s-keel-portaccess)
    - [struct `keel::ContextCallResult`](#s-keel-contextcallresult)
      - [enum `keel::ContextCallResult::Status`](#e-keel-contextcallresult-status)
    - [class `keel::ChannelLoan`](#c-keel-channelloan)
    - [struct `keel::BorrowedFrame`](#s-keel-borrowedframe)
    - [class `keel::Frame<T>`](#c-keel-frame)
    - [class `keel::ComponentContext`](#c-keel-componentcontext)
    - [struct `keel::ContextOptions`](#s-keel-contextoptions)
    - [class `keel::Context`](#c-keel-context)
- [运行期装配](#group-runtime)
  - [`include/keel/runtime.h`](#mod-runtime-h) · 1 枚举 · 11 类 · 30 方法 · 10 函数 · 1 常量
    - [enum `keel::runtime::ErrorKind`](#e-keel-runtime-errorkind)
    - [struct `keel::runtime::Problem`](#s-keel-runtime-problem)
    - [struct `keel::runtime::ComponentBuildInput`](#s-keel-runtime-componentbuildinput)
    - [class `keel::runtime::ComponentRegistry`](#c-keel-runtime-componentregistry)
    - [class `keel::runtime::InstrumentedComponent`](#c-keel-runtime-instrumentedcomponent)
    - [struct `keel::runtime::LaunchPlan`](#s-keel-runtime-launchplan)
    - [struct `keel::runtime::ThreadBudget`](#s-keel-runtime-threadbudget)
    - [struct `keel::runtime::RuntimeConfig`](#s-keel-runtime-runtimeconfig)
    - [class `keel::runtime::Runtime`](#c-keel-runtime-runtime)
      - [struct `keel::runtime::Runtime::ProcessSlot`](#s-keel-runtime-runtime-processslot)
      - [struct `keel::runtime::Runtime::ServiceReport`](#s-keel-runtime-runtime-servicereport)
    - [struct `keel::runtime::demo::Frame`](#s-keel-runtime-demo-frame)
- [安全与契约](#group-safety)
  - [`include/keel/supervisor.h`](#mod-supervisor-h) · 1 枚举 · 4 类 · 27 方法 · 1 函数
    - [enum `keel::Level`](#e-keel-level)
    - [struct `keel::DegradationRule`](#s-keel-degradationrule)
    - [class `keel::Supervisor`](#c-keel-supervisor)
      - [struct `keel::Supervisor::Options`](#s-keel-supervisor-options)
      - [struct `keel::Supervisor::Stats`](#s-keel-supervisor-stats)
  - [`include/keel/supervisor_config.h`](#mod-supervisor-config-h) · 3 类 · 7 方法 · 5 函数
    - [struct `keel::supcfg::Rule`](#s-keel-supcfg-rule)
    - [class `keel::supcfg::ActionTable`](#c-keel-supcfg-actiontable)
    - [struct `keel::supcfg::Result`](#s-keel-supcfg-result)
  - [`include/keel/fault.h`](#mod-fault-h) · 2 枚举 · 4 类 · 9 方法 · 1 函数
    - [enum `keel::fault::FaultKind`](#e-keel-fault-faultkind)
    - [struct `keel::fault::FaultSpec`](#s-keel-fault-faultspec)
    - [class `keel::fault::Rng`](#c-keel-fault-rng)
    - [enum `keel::fault::Outcome`](#e-keel-fault-outcome)
    - [class `keel::fault::Injector`](#c-keel-fault-injector)
      - [struct `keel::fault::Injector::Stats`](#s-keel-fault-injector-stats)
  - [`include/keel/health.h`](#mod-health-h) · 1 枚举 · 2 类 · 13 方法 · 1 函数
    - [enum `keel::HealthState`](#e-keel-healthstate)
    - [struct `keel::HealthRecord`](#s-keel-healthrecord)
    - [class `keel::Watchdog`](#c-keel-watchdog)
  - [`include/keel/clock_health.h`](#mod-clock-health-h) · 1 枚举 · 3 类 · 14 方法 · 1 函数
    - [class `keel::ClockHealth`](#c-keel-clockhealth)
      - [enum `keel::ClockHealth::State`](#e-keel-clockhealth-state)
      - [struct `keel::ClockHealth::Config`](#s-keel-clockhealth-config)
      - [struct `keel::ClockHealth::Options`](#s-keel-clockhealth-options)
  - [`include/keel/budget.h`](#mod-budget-h) · 5 类 · 2 函数
    - [struct `keel::ResourceBudget`](#s-keel-resourcebudget)
      - [struct `keel::ResourceBudget::ChannelCost`](#s-keel-resourcebudget-channelcost)
      - [struct `keel::ResourceBudget::ServiceCost`](#s-keel-resourcebudget-servicecost)
      - [struct `keel::ResourceBudget::ProcessCost`](#s-keel-resourcebudget-processcost)
    - [struct `keel::BudgetViolation`](#s-keel-budgetviolation)
  - [`include/keel/deployment.h`](#mod-deployment-h) · 6 枚举 · 12 类 · 2 方法 · 35 函数 · 16 常量
    - [enum `keel::deploy::Delivery`](#e-keel-deploy-delivery)
    - [enum `keel::deploy::AuthMode`](#e-keel-deploy-authmode)
    - [enum `keel::deploy::Integrity`](#e-keel-deploy-integrity)
    - [struct `keel::deploy::TypeId`](#s-keel-deploy-typeid)
    - [struct `keel::deploy::ChannelSpec`](#s-keel-deploy-channelspec)
    - [struct `keel::deploy::ComponentSpec`](#s-keel-deploy-componentspec)
    - [struct `keel::deploy::ServiceSpec`](#s-keel-deploy-servicespec)
    - [enum `keel::deploy::SchedulePolicy`](#e-keel-deploy-schedulepolicy)
    - [struct `keel::deploy::ExecutorSpec`](#s-keel-deploy-executorspec)
    - [struct `keel::deploy::GraphSpec`](#s-keel-deploy-graphspec)
      - [struct `keel::deploy::GraphSpec::WatchdogSpec`](#s-keel-deploy-graphspec-watchdogspec)
      - [enum `keel::deploy::GraphSpec::TransportKind`](#e-keel-deploy-graphspec-transportkind)
    - [struct `keel::deploy::Diagnostic`](#s-keel-deploy-diagnostic)
      - [enum `keel::deploy::Diagnostic::Level`](#e-keel-deploy-diagnostic-level)
    - [struct `keel::deploy::ExecutorHost`](#s-keel-deploy-executorhost)
    - [struct `keel::deploy::ScheduleBinding`](#s-keel-deploy-schedulebinding)
    - [struct `keel::deploy::ExecutorPlan`](#s-keel-deploy-executorplan)
    - [struct `keel::deploy::ServiceChannelMatch`](#s-keel-deploy-servicechannelmatch)
- [配置与参数](#group-config)
  - [`include/keel/config.h`](#mod-config-h) · 3 类 · 4 函数
    - [struct `keel::config::ParseError`](#s-keel-config-parseerror)
    - [struct `keel::config::DegradationSpec`](#s-keel-config-degradationspec)
    - [struct `keel::config::ParseResult`](#s-keel-config-parseresult)
  - [`include/keel/yaml.h`](#mod-yaml-h) · 1 枚举 · 8 类 · 1 方法 · 8 函数
    - [struct `keel::yaml::ParseError`](#s-keel-yaml-parseerror)
    - [enum `keel::yaml::NodeKind`](#e-keel-yaml-nodekind)
    - [struct `keel::yaml::Node`](#s-keel-yaml-node)
    - [struct `keel::yaml::Document`](#s-keel-yaml-document)
    - [struct `keel::yaml::ParseResult`](#s-keel-yaml-parseresult)
    - [struct `keel::yaml::ProfileOverrideSpec`](#s-keel-yaml-profileoverridespec)
    - [struct `keel::yaml::ProfileSpec`](#s-keel-yaml-profilespec)
    - [struct `keel::yaml::Deployment`](#s-keel-yaml-deployment)
    - [struct `keel::yaml::DeploymentResult`](#s-keel-yaml-deploymentresult)
  - [`include/keel/profile.h`](#mod-profile-h) · 2 类 · 8 方法
    - [class `keel::Profile`](#c-keel-profile)
      - [struct `keel::Profile::Override`](#s-keel-profile-override)
  - [`include/keel/param.h`](#mod-param-h) · 4 类 · 32 方法
    - [class `keel::ParamSet`](#c-keel-paramset)
      - [struct `keel::ParamSet::ParamAttr`](#s-keel-paramset-paramattr)
      - [class `keel::ParamSet::Transaction`](#c-keel-paramset-transaction)
      - [class `keel::ParamSet::Snapshot`](#c-keel-paramset-snapshot)
- [类型与互操作](#group-interop)
  - [`include/keel/idl.h`](#mod-idl-h) · 4 类 · 6 函数 · 1 宏
    - [struct `keel::idl::FieldDesc`](#s-keel-idl-fielddesc)
    - [struct `keel::idl::TypeDesc`](#s-keel-idl-typedesc)
    - [struct `keel::idl::TypeName<T>`](#s-keel-idl-typename)
    - [struct `keel::idl::TypeName<std::byte>`](#s-keel-idl-typename-std-byte)
  - [`include/keel/cdr.h`](#mod-cdr-h) · 3 枚举 · 3 类 · 8 方法 · 16 函数 · 1 常量
    - [enum `keel::cdr::Endianness`](#e-keel-cdr-endianness)
    - [enum `keel::cdr::Version`](#e-keel-cdr-version)
    - [struct `keel::cdr::Encoding`](#s-keel-cdr-encoding)
    - [class `keel::cdr::Codec`](#c-keel-cdr-codec)
    - [enum `keel::cdr::BoundedKind`](#e-keel-cdr-boundedkind)
    - [struct `keel::cdr::BoundedType`](#s-keel-cdr-boundedtype)
  - [`include/keel/gateway.h`](#mod-gateway-h) · 4 类 · 12 方法
    - [class `keel::IPeerTransport`](#c-keel-ipeertransport)
    - [struct `keel::GatewayConfig`](#s-keel-gatewayconfig)
    - [struct `keel::GatewayStats`](#s-keel-gatewaystats)
    - [class `keel::Gateway`](#c-keel-gateway)
  - [`include/keel/gateway_cdr.h`](#mod-gateway-cdr-h) · 3 类 · 19 方法
    - [class `keel::CdrBridge`](#c-keel-cdrbridge)
      - [struct `keel::CdrBridge::Config`](#s-keel-cdrbridge-config)
      - [struct `keel::CdrBridge::Stats`](#s-keel-cdrbridge-stats)
- [观测与工具](#group-observability)
  - [`include/keel/metrics.h`](#mod-metrics-h) · 5 类 · 26 方法
    - [class `keel::Counter`](#c-keel-counter)
    - [class `keel::Histogram`](#c-keel-histogram)
      - [struct `keel::Histogram::Snapshot`](#s-keel-histogram-snapshot)
    - [class `keel::Gauge`](#c-keel-gauge)
    - [class `keel::Registry`](#c-keel-registry)
  - [`include/keel/recorder.h`](#mod-recorder-h) · 6 类 · 33 方法
    - [struct `keel::Record`](#s-keel-record)
    - [class `keel::Recorder`](#c-keel-recorder)
      - [struct `keel::Recorder::Options`](#s-keel-recorder-options)
    - [class `keel::Player`](#c-keel-player)
      - [struct `keel::Player::Config`](#s-keel-player-config)
      - [struct `keel::Player::Item`](#s-keel-player-item)
- [对外 C ABI](#group-capi)
  - [`include/keel/capi.h`](#mod-capi-h) · 4 枚举 · 4 类 · 29 函数 · 5 宏
    - [enum `keel_error`](#e-keel-error)
    - [enum `keel_delivery`](#e-keel-delivery)
    - [struct `keel_channel_options`](#s-keel-channel-options)
    - [struct `keel_stats`](#s-keel-stats)
    - [enum `keel_cdr_endianness`](#e-keel-cdr-endianness)
    - [enum `keel_cdr_version`](#e-keel-cdr-version)
    - [struct `keel_cdr_field`](#s-keel-cdr-field)
    - [struct `keel_cdr_type`](#s-keel-cdr-type)
  - [`include/keel/capi_param.h`](#mod-capi-param-h) · 12 函数 · 1 宏
  - [`include/keel/capi_runtime.h`](#mod-capi-runtime-h) · 1 枚举 · 4 类 · 36 函数
    - [struct `keel_scheduler_stats`](#s-keel-scheduler-stats)
    - [enum `keel_level`](#e-keel-level)
    - [struct `keel_degradation_rule`](#s-keel-degradation-rule)
    - [struct `keel_supervisor_options`](#s-keel-supervisor-options)
    - [struct `keel_supervisor_stats`](#s-keel-supervisor-stats)
- [其它](#group-other)
  - [`include/keel/aead.h`](#mod-aead-h) · 5 函数 · 4 常量
  - [`include/keel/cli_ops.h`](#mod-cli-ops-h) · 11 函数
  - [`include/keel/config_api.h`](#mod-config-api-h) · 1 类 · 2 函数 · 2 常量 · 1 宏
    - [struct `keel::LatencyBudget`](#s-keel-latencybudget)
  - [`include/keel/device_handle.h`](#mod-device-handle-h) · 5 类 · 10 函数 · 4 宏
    - [struct `keel::DeviceHandle`](#s-keel-devicehandle)
    - [struct `keel::keel_dma_heap_allocation_data`](#s-keel-keel-dma-heap-allocation-data)
    - [struct `keel::keel_drm_mode_create_dumb`](#s-keel-keel-drm-mode-create-dumb)
    - [struct `keel::keel_drm_mode_destroy_dumb`](#s-keel-keel-drm-mode-destroy-dumb)
    - [struct `keel::keel_drm_prime_handle`](#s-keel-keel-drm-prime-handle)
  - [`include/keel/dso.h`](#mod-dso-h) · 2 常量
  - [`include/keel/graph_bin.h`](#mod-graph-bin-h) · 20 函数 · 3 常量
  - [`include/keel/hsm.h`](#mod-hsm-h) · 1 函数
  - [`include/keel/layout_compat.h`](#mod-layout-compat-h) · 2 类 · 1 函数
    - [struct `keel::FieldLayout`](#s-keel-fieldlayout)
    - [struct `keel::TypeLayout`](#s-keel-typelayout)
  - [`include/keel/let_epoch.h`](#mod-let-epoch-h) · 2 类 · 7 方法 · 1 常量
    - [struct `keel::LetEpochSlot`](#s-keel-letepochslot)
    - [class `keel::LetEpoch`](#c-keel-letepoch)
  - [`include/keel/log_ring.h`](#mod-log-ring-h) · 1 类 · 5 方法
    - [class `keel::LogRing`](#c-keel-logring)
  - [`include/keel/net/byte_relay.h`](#mod-net-byte-relay-h) · 2 类 · 6 方法 · 3 函数
    - [class `keel::net::QuicRelay`](#c-keel-net-quicrelay)
    - [class `keel::net::RdmaRelay`](#c-keel-net-rdmarelay)
  - [`include/keel/net/quic.h`](#mod-net-quic-h) · 1 类 · 8 方法 · 1 函数
    - [class `keel::net::QuicLink`](#c-keel-net-quiclink)
  - [`include/keel/net/rdma.h`](#mod-net-rdma-h) · 1 类 · 8 方法 · 1 函数
    - [class `keel::net::RdmaLink`](#c-keel-net-rdmalink)
  - [`include/keel/net/ros_bridge.h`](#mod-net-ros-bridge-h) · 2 类 · 2 方法 · 4 函数
    - [struct `keel::net::RosRoute`](#s-keel-net-rosroute)
    - [struct `keel::net::RosBridge`](#s-keel-net-rosbridge)
  - [`include/keel/net/rtps_sec.h`](#mod-net-rtps-sec-h) · 4 函数 · 3 常量
  - [`include/keel/net/rtps_session.h`](#mod-net-rtps-session-h) · 6 类 · 33 方法 · 13 函数 · 9 常量
    - [struct `keel::net::ParsedSubmessage`](#s-keel-net-parsedsubmessage)
    - [struct `keel::net::ParsedMessage`](#s-keel-net-parsedmessage)
    - [class `keel::net::MessageBuilder`](#c-keel-net-messagebuilder)
    - [struct `keel::net::ParticipantLease`](#s-keel-net-participantlease)
    - [struct `keel::net::EndpointDesc`](#s-keel-net-endpointdesc)
    - [class `keel::net::RtpsSession`](#c-keel-net-rtpssession)
  - [`include/keel/net/someip.h`](#mod-net-someip-h) · 2 枚举 · 4 类 · 3 方法 · 8 函数 · 6 常量
    - [enum `keel::net::SomeipType`](#e-keel-net-someiptype)
    - [struct `keel::net::SomeipHeader`](#s-keel-net-someipheader)
    - [enum `keel::net::SdEntry`](#e-keel-net-sdentry)
    - [struct `keel::net::SomeipTpAssembly`](#s-keel-net-someiptpassembly)
    - [struct `keel::net::SdPhase`](#s-keel-net-sdphase)
    - [struct `keel::net::SomeipEndpoint`](#s-keel-net-someipendpoint)
  - [`include/keel/net/transport.h`](#mod-net-transport-h) · 1 类 · 4 方法
    - [class `keel::net::ITransport`](#c-keel-net-itransport)
  - [`include/keel/net/udp.h`](#mod-net-udp-h) · 1 类 · 14 方法
    - [class `keel::net::UdpTransport`](#c-keel-net-udptransport)
  - [`include/keel/net/udp_relay.h`](#mod-net-udp-relay-h) · 2 类 · 11 方法
    - [class `keel::net::UdpRelay`](#c-keel-net-udprelay)
      - [struct `keel::net::UdpRelay::Leg`](#s-keel-net-udprelay-leg)
  - [`include/keel/net/uds_registry.h`](#mod-net-uds-registry-h) · 1 类 · 5 方法
    - [class `keel::net::UdsRegistry`](#c-keel-net-udsregistry)
  - [`include/keel/pal/qnx/clock.h`](#mod-pal-qnx-clock-h)
  - [`include/keel/param_2pc.h`](#mod-param-2pc-h) · 1 枚举 · 1 类 · 6 函数
    - [enum `keel::Param2pcPhase`](#e-keel-param2pcphase)
    - [struct `keel::Param2pcParticipant`](#s-keel-param2pcparticipant)
  - [`include/keel/pool.h`](#mod-pool-h) · 1 类 · 7 方法 · 1 函数
    - [class `keel::WorkPool`](#c-keel-workpool)
  - [`include/keel/rec_rotate.h`](#mod-rec-rotate-h) · 1 类 · 1 方法
    - [struct `keel::RecRotate`](#s-keel-recrotate)
  - [`include/keel/rtps.h`](#mod-rtps-h) · 1 枚举 · 7 类 · 37 函数 · 53 常量
    - [enum `keel::rtps::Endianness`](#e-keel-rtps-endianness)
    - [struct `keel::rtps::Header`](#s-keel-rtps-header)
    - [struct `keel::rtps::Encapsulation`](#s-keel-rtps-encapsulation)
    - [struct `keel::rtps::Duration`](#s-keel-rtps-duration)
    - [struct `keel::rtps::Locator`](#s-keel-rtps-locator)
    - [struct `keel::rtps::ParticipantProxyData`](#s-keel-rtps-participantproxydata)
    - [struct `keel::rtps::DataSubmessage`](#s-keel-rtps-datasubmessage)
    - [struct `keel::rtps::ParameterView`](#s-keel-rtps-parameterview)
  - [`include/keel/status.h`](#mod-status-h) · 1 枚举 · 2 类 · 6 方法
    - [enum `keel::Status`](#e-keel-status)
    - [struct `keel::Outcome`](#s-keel-outcome)
    - [struct `keel::Result<T>`](#s-keel-result)
  - [`include/keel/supervisor_actions.h`](#mod-supervisor-actions-h) · 1 类 · 1 函数
    - [struct `keel::supcfg::BuiltinHooks`](#s-keel-supcfg-builtinhooks)
  - [`include/keel/time_domain.h`](#mod-time-domain-h) · 1 枚举 · 3 函数
    - [enum `keel::TimeDomain`](#e-keel-timedomain)

<a id="index"></a>
## API 索引

按名字排序，用于从符号直接跳到定义；完整签名与说明在对应的类/头文件节里。

**类型索引（271）**

| 类型 | 种类 | 模块 | 位置 |
| --- | --- | --- | --- |
| [`keel::AuthKeyring`](#c-keel-authkeyring) | class | 执行与确定性 | [`include/keel/context.h:293`](../include/keel/context.h#L293) |
| [`keel::BorrowedFrame`](#s-keel-borrowedframe) | struct | 执行与确定性 | [`include/keel/context.h:848`](../include/keel/context.h#L848) |
| [`keel::BudgetViolation`](#s-keel-budgetviolation) | struct | 安全与契约 | [`include/keel/budget.h:347`](../include/keel/budget.h#L347) |
| [`keel::CallResult`](#s-keel-callresult) | struct | 数据面 | [`include/keel/service.h:121`](../include/keel/service.h#L121) |
| [`keel::CallStatus`](#e-keel-callstatus) | enum | 数据面 | [`include/keel/service.h:106`](../include/keel/service.h#L106) |
| [`keel::cdr::BoundedKind`](#e-keel-cdr-boundedkind) | enum | 类型与互操作 | [`include/keel/cdr.h:967`](../include/keel/cdr.h#L967) |
| [`keel::cdr::BoundedType`](#s-keel-cdr-boundedtype) | struct | 类型与互操作 | [`include/keel/cdr.h:969`](../include/keel/cdr.h#L969) |
| [`keel::cdr::Codec`](#c-keel-cdr-codec) | class | 类型与互操作 | [`include/keel/cdr.h:433`](../include/keel/cdr.h#L433) |
| [`keel::cdr::Encoding`](#s-keel-cdr-encoding) | struct | 类型与互操作 | [`include/keel/cdr.h:141`](../include/keel/cdr.h#L141) |
| [`keel::cdr::Endianness`](#e-keel-cdr-endianness) | enum | 类型与互操作 | [`include/keel/cdr.h:129`](../include/keel/cdr.h#L129) |
| [`keel::cdr::Version`](#e-keel-cdr-version) | enum | 类型与互操作 | [`include/keel/cdr.h:135`](../include/keel/cdr.h#L135) |
| [`keel::CdrBridge`](#c-keel-cdrbridge) | class | 类型与互操作 | [`include/keel/gateway_cdr.h:167`](../include/keel/gateway_cdr.h#L167) |
| [`keel::CdrBridge::Config`](#s-keel-cdrbridge-config) | struct | 类型与互操作 | [`include/keel/gateway_cdr.h:169`](../include/keel/gateway_cdr.h#L169) |
| [`keel::CdrBridge::Stats`](#s-keel-cdrbridge-stats) | struct | 类型与互操作 | [`include/keel/gateway_cdr.h:190`](../include/keel/gateway_cdr.h#L190) |
| [`keel::ChannelLoan`](#c-keel-channelloan) | class | 执行与确定性 | [`include/keel/context.h:797`](../include/keel/context.h#L797) |
| [`keel::ChannelOptions`](#s-keel-channeloptions) | struct | 数据面 | [`include/keel/channel.h:105`](../include/keel/channel.h#L105) |
| [`keel::ChannelParams`](#s-keel-channelparams) | struct | 数据面 | [`include/keel/qos.h:135`](../include/keel/qos.h#L135) |
| [`keel::ClockHealth`](#c-keel-clockhealth) | class | 安全与契约 | [`include/keel/clock_health.h:78`](../include/keel/clock_health.h#L78) |
| [`keel::ClockHealth::Config`](#s-keel-clockhealth-config) | struct | 安全与契约 | [`include/keel/clock_health.h:88`](../include/keel/clock_health.h#L88) |
| [`keel::ClockHealth::Options`](#s-keel-clockhealth-options) | struct | 安全与契约 | [`include/keel/clock_health.h:106`](../include/keel/clock_health.h#L106) |
| [`keel::ClockHealth::State`](#e-keel-clockhealth-state) | enum | 安全与契约 | [`include/keel/clock_health.h:81`](../include/keel/clock_health.h#L81) |
| [`keel::ClockMonitor`](#s-keel-clockmonitor) | struct | 执行与确定性 | [`include/keel/let.h:84`](../include/keel/let.h#L84) |
| [`keel::Component`](#c-keel-component) | class | 执行与确定性 | [`include/keel/executor.h:125`](../include/keel/executor.h#L125) |
| [`keel::ComponentContext`](#c-keel-componentcontext) | class | 执行与确定性 | [`include/keel/context.h:927`](../include/keel/context.h#L927) |
| [`keel::ComponentStats`](#s-keel-componentstats) | struct | 执行与确定性 | [`include/keel/executor.h:109`](../include/keel/executor.h#L109) |
| [`keel::config::DegradationSpec`](#s-keel-config-degradationspec) | struct | 配置与参数 | [`include/keel/config.h:138`](../include/keel/config.h#L138) |
| [`keel::config::ParseError`](#s-keel-config-parseerror) | struct | 配置与参数 | [`include/keel/config.h:124`](../include/keel/config.h#L124) |
| [`keel::config::ParseResult`](#s-keel-config-parseresult) | struct | 配置与参数 | [`include/keel/config.h:155`](../include/keel/config.h#L155) |
| [`keel::Context`](#c-keel-context) | class | 执行与确定性 | [`include/keel/context.h:1125`](../include/keel/context.h#L1125) |
| [`keel::ContextCallResult`](#s-keel-contextcallresult) | struct | 执行与确定性 | [`include/keel/context.h:769`](../include/keel/context.h#L769) |
| [`keel::ContextCallResult::Status`](#e-keel-contextcallresult-status) | enum | 执行与确定性 | [`include/keel/context.h:770`](../include/keel/context.h#L770) |
| [`keel::ContextOptions`](#s-keel-contextoptions) | struct | 执行与确定性 | [`include/keel/context.h:1075`](../include/keel/context.h#L1075) |
| [`keel::Counter`](#c-keel-counter) | class | 观测与工具 | [`include/keel/metrics.h:243`](../include/keel/metrics.h#L243) |
| [`keel::CrossProcessMode`](#e-keel-crossprocessmode) | enum | 执行与确定性 | [`include/keel/graph.h:102`](../include/keel/graph.h#L102) |
| [`keel::DegradationRule`](#s-keel-degradationrule) | struct | 安全与契约 | [`include/keel/supervisor.h:164`](../include/keel/supervisor.h#L164) |
| [`keel::Delivery`](#e-keel-delivery) | enum | 数据面 | [`include/keel/channel.h:75`](../include/keel/channel.h#L75) |
| [`keel::deploy::AuthMode`](#e-keel-deploy-authmode) | enum | 安全与契约 | [`include/keel/deployment.h:248`](../include/keel/deployment.h#L248) |
| [`keel::deploy::ChannelSpec`](#s-keel-deploy-channelspec) | struct | 安全与契约 | [`include/keel/deployment.h:389`](../include/keel/deployment.h#L389) |
| [`keel::deploy::ComponentSpec`](#s-keel-deploy-componentspec) | struct | 安全与契约 | [`include/keel/deployment.h:474`](../include/keel/deployment.h#L474) |
| [`keel::deploy::Delivery`](#e-keel-deploy-delivery) | enum | 安全与契约 | [`include/keel/deployment.h:232`](../include/keel/deployment.h#L232) |
| [`keel::deploy::Diagnostic`](#s-keel-deploy-diagnostic) | struct | 安全与契约 | [`include/keel/deployment.h:873`](../include/keel/deployment.h#L873) |
| [`keel::deploy::Diagnostic::Level`](#e-keel-deploy-diagnostic-level) | enum | 安全与契约 | [`include/keel/deployment.h:874`](../include/keel/deployment.h#L874) |
| [`keel::deploy::ExecutorHost`](#s-keel-deploy-executorhost) | struct | 安全与契约 | [`include/keel/deployment.h:923`](../include/keel/deployment.h#L923) |
| [`keel::deploy::ExecutorPlan`](#s-keel-deploy-executorplan) | struct | 安全与契约 | [`include/keel/deployment.h:992`](../include/keel/deployment.h#L992) |
| [`keel::deploy::ExecutorSpec`](#s-keel-deploy-executorspec) | struct | 安全与契约 | [`include/keel/deployment.h:776`](../include/keel/deployment.h#L776) |
| [`keel::deploy::GraphSpec`](#s-keel-deploy-graphspec) | struct | 安全与契约 | [`include/keel/deployment.h:809`](../include/keel/deployment.h#L809) |
| [`keel::deploy::GraphSpec::TransportKind`](#e-keel-deploy-graphspec-transportkind) | enum | 安全与契约 | [`include/keel/deployment.h:847`](../include/keel/deployment.h#L847) |
| [`keel::deploy::GraphSpec::WatchdogSpec`](#s-keel-deploy-graphspec-watchdogspec) | struct | 安全与契约 | [`include/keel/deployment.h:839`](../include/keel/deployment.h#L839) |
| [`keel::deploy::Integrity`](#e-keel-deploy-integrity) | enum | 安全与契约 | [`include/keel/deployment.h:328`](../include/keel/deployment.h#L328) |
| [`keel::deploy::ScheduleBinding`](#s-keel-deploy-schedulebinding) | struct | 安全与契约 | [`include/keel/deployment.h:973`](../include/keel/deployment.h#L973) |
| [`keel::deploy::SchedulePolicy`](#e-keel-deploy-schedulepolicy) | enum | 安全与契约 | [`include/keel/deployment.h:633`](../include/keel/deployment.h#L633) |
| [`keel::deploy::ServiceChannelMatch`](#s-keel-deploy-servicechannelmatch) | struct | 安全与契约 | [`include/keel/deployment.h:1307`](../include/keel/deployment.h#L1307) |
| [`keel::deploy::ServiceSpec`](#s-keel-deploy-servicespec) | struct | 安全与契约 | [`include/keel/deployment.h:572`](../include/keel/deployment.h#L572) |
| [`keel::deploy::TypeId`](#s-keel-deploy-typeid) | struct | 安全与契约 | [`include/keel/deployment.h:376`](../include/keel/deployment.h#L376) |
| [`keel::DeviceHandle`](#s-keel-devicehandle) | struct | 其它 | [`include/keel/device_handle.h:34`](../include/keel/device_handle.h#L34) |
| [`keel::disc::ChannelInfo`](#s-keel-disc-channelinfo) | struct | 数据面 | [`include/keel/discovery.h:76`](../include/keel/discovery.h#L76) |
| [`keel::disc::Registry`](#c-keel-disc-registry) | class | 数据面 | [`include/keel/discovery.h:451`](../include/keel/discovery.h#L451) |
| [`keel::disc::VerifyResult`](#s-keel-disc-verifyresult) | struct | 数据面 | [`include/keel/discovery.h:344`](../include/keel/discovery.h#L344) |
| [`keel::disc::VerifyStatus`](#e-keel-disc-verifystatus) | enum | 数据面 | [`include/keel/discovery.h:323`](../include/keel/discovery.h#L323) |
| [`keel::dp::LoanStatus`](#e-keel-dp-loanstatus) | enum | 数据面 | [`include/keel/dp/ring.h:79`](../include/keel/dp/ring.h#L79) |
| [`keel::dp::Overwrite`](#e-keel-dp-overwrite) | enum | 数据面 | [`include/keel/dp/ring.h:39`](../include/keel/dp/ring.h#L39) |
| [`keel::dp::PublishStatus`](#e-keel-dp-publishstatus) | enum | 数据面 | [`include/keel/dp/ring.h:45`](../include/keel/dp/ring.h#L45) |
| [`keel::dp::ReaderSlot`](#s-keel-dp-readerslot) | struct | 数据面 | [`include/keel/dp/ring.h:239`](../include/keel/dp/ring.h#L239) |
| [`keel::dp::ReadStatus`](#e-keel-dp-readstatus) | enum | 数据面 | [`include/keel/dp/ring.h:54`](../include/keel/dp/ring.h#L54) |
| [`keel::dp::Ring`](#c-keel-dp-ring) | class | 数据面 | [`include/keel/dp/ring.h:289`](../include/keel/dp/ring.h#L289) |
| [`keel::dp::Ring::SegmentInfo`](#s-keel-dp-ring-segmentinfo) | struct | 数据面 | [`include/keel/dp/ring.h:322`](../include/keel/dp/ring.h#L322) |
| [`keel::dp::RingHeader`](#s-keel-dp-ringheader) | struct | 数据面 | [`include/keel/dp/ring.h:253`](../include/keel/dp/ring.h#L253) |
| [`keel::dp::RingLayout`](#s-keel-dp-ringlayout) | struct | 数据面 | [`include/keel/dp/ring.h:181`](../include/keel/dp/ring.h#L181) |
| [`keel::dp::WriteLoan`](#s-keel-dp-writeloan) | struct | 数据面 | [`include/keel/dp/ring.h:230`](../include/keel/dp/ring.h#L230) |
| [`keel::Durability`](#e-keel-durability) | enum | 数据面 | [`include/keel/qos.h:39`](../include/keel/qos.h#L39) |
| [`keel::e2e::Authenticator`](#c-keel-e2e-authenticator) | class | 数据面 | [`include/keel/e2e_auth.h:331`](../include/keel/e2e_auth.h#L331) |
| [`keel::e2e::AuthMaterial`](#s-keel-e2e-authmaterial) | struct | 数据面 | [`include/keel/e2e_auth.h:311`](../include/keel/e2e_auth.h#L311) |
| [`keel::e2e::AuthMode`](#e-keel-e2e-authmode) | enum | 数据面 | [`include/keel/e2e_auth.h:84`](../include/keel/e2e_auth.h#L84) |
| [`keel::e2e::Checker`](#c-keel-e2e-checker) | class | 数据面 | [`include/keel/e2e.h:636`](../include/keel/e2e.h#L636) |
| [`keel::e2e::Crc32cKernel`](#e-keel-e2e-crc32ckernel) | enum | 数据面 | [`include/keel/e2e.h:55`](../include/keel/e2e.h#L55) |
| [`keel::e2e::Crc32cThroughputResult`](#s-keel-e2e-crc32cthroughputresult) | struct | 数据面 | [`include/keel/e2e.h:474`](../include/keel/e2e.h#L474) |
| [`keel::e2e::Header`](#s-keel-e2e-header) | struct | 数据面 | [`include/keel/e2e.h:72`](../include/keel/e2e.h#L72) |
| [`keel::e2e::Verdict`](#e-keel-e2e-verdict) | enum | 数据面 | [`include/keel/e2e.h:582`](../include/keel/e2e.h#L582) |
| [`keel::Executor`](#c-keel-executor) | class | 执行与确定性 | [`include/keel/executor.h:150`](../include/keel/executor.h#L150) |
| [`keel::fault::FaultKind`](#e-keel-fault-faultkind) | enum | 安全与契约 | [`include/keel/fault.h:64`](../include/keel/fault.h#L64) |
| [`keel::fault::FaultSpec`](#s-keel-fault-faultspec) | struct | 安全与契约 | [`include/keel/fault.h:73`](../include/keel/fault.h#L73) |
| [`keel::fault::Injector`](#c-keel-fault-injector) | class | 安全与契约 | [`include/keel/fault.h:125`](../include/keel/fault.h#L125) |
| [`keel::fault::Injector::Stats`](#s-keel-fault-injector-stats) | struct | 安全与契约 | [`include/keel/fault.h:155`](../include/keel/fault.h#L155) |
| [`keel::fault::Outcome`](#e-keel-fault-outcome) | enum | 安全与契约 | [`include/keel/fault.h:110`](../include/keel/fault.h#L110) |
| [`keel::fault::Rng`](#c-keel-fault-rng) | class | 安全与契约 | [`include/keel/fault.h:87`](../include/keel/fault.h#L87) |
| [`keel::FieldLayout`](#s-keel-fieldlayout) | struct | 其它 | [`include/keel/layout_compat.h:11`](../include/keel/layout_compat.h#L11) |
| [`keel::Frame<T>`](#c-keel-frame) | class | 执行与确定性 | [`include/keel/context.h:865`](../include/keel/context.h#L865) |
| [`keel::Gate`](#s-keel-gate) | struct | 执行与确定性 | [`include/keel/graph.h:165`](../include/keel/graph.h#L165) |
| [`keel::Gateway`](#c-keel-gateway) | class | 类型与互操作 | [`include/keel/gateway.h:138`](../include/keel/gateway.h#L138) |
| [`keel::GatewayConfig`](#s-keel-gatewayconfig) | struct | 类型与互操作 | [`include/keel/gateway.h:78`](../include/keel/gateway.h#L78) |
| [`keel::GatewayStats`](#s-keel-gatewaystats) | struct | 类型与互操作 | [`include/keel/gateway.h:100`](../include/keel/gateway.h#L100) |
| [`keel::Gauge`](#c-keel-gauge) | class | 观测与工具 | [`include/keel/metrics.h:427`](../include/keel/metrics.h#L427) |
| [`keel::GraphNodeStats`](#s-keel-graphnodestats) | struct | 执行与确定性 | [`include/keel/graph.h:995`](../include/keel/graph.h#L995) |
| [`keel::GraphOptions`](#s-keel-graphoptions) | struct | 执行与确定性 | [`include/keel/graph.h:155`](../include/keel/graph.h#L155) |
| [`keel::GraphRunner`](#c-keel-graphrunner) | class | 执行与确定性 | [`include/keel/graph.h:1126`](../include/keel/graph.h#L1126) |
| [`keel::GraphRunnerStage`](#e-keel-graphrunnerstage) | enum | 执行与确定性 | [`include/keel/graph.h:1014`](../include/keel/graph.h#L1014) |
| [`keel::GraphRunnerStats`](#s-keel-graphrunnerstats) | struct | 执行与确定性 | [`include/keel/graph.h:1049`](../include/keel/graph.h#L1049) |
| [`keel::HealthRecord`](#s-keel-healthrecord) | struct | 安全与契约 | [`include/keel/health.h:83`](../include/keel/health.h#L83) |
| [`keel::HealthState`](#e-keel-healthstate) | enum | 安全与契约 | [`include/keel/health.h:67`](../include/keel/health.h#L67) |
| [`keel::Histogram`](#c-keel-histogram) | class | 观测与工具 | [`include/keel/metrics.h:262`](../include/keel/metrics.h#L262) |
| [`keel::Histogram::Snapshot`](#s-keel-histogram-snapshot) | struct | 观测与工具 | [`include/keel/metrics.h:290`](../include/keel/metrics.h#L290) |
| [`keel::History`](#e-keel-history) | enum | 数据面 | [`include/keel/qos.h:45`](../include/keel/qos.h#L45) |
| [`keel::idl::FieldDesc`](#s-keel-idl-fielddesc) | struct | 类型与互操作 | [`include/keel/idl.h:214`](../include/keel/idl.h#L214) |
| [`keel::idl::TypeDesc`](#s-keel-idl-typedesc) | struct | 类型与互操作 | [`include/keel/idl.h:234`](../include/keel/idl.h#L234) |
| [`keel::idl::TypeName<T>`](#s-keel-idl-typename) | struct | 类型与互操作 | [`include/keel/idl.h:275`](../include/keel/idl.h#L275) |
| [`keel::idl::TypeName<std::byte>`](#s-keel-idl-typename-std-byte) | struct | 类型与互操作 | [`include/keel/idl.h:281`](../include/keel/idl.h#L281) |
| [`keel::Incompatibility`](#s-keel-incompatibility) | struct | 数据面 | [`include/keel/qos.h:102`](../include/keel/qos.h#L102) |
| [`keel::Integrity`](#e-keel-integrity) | enum | 数据面 | [`include/keel/channel.h:100`](../include/keel/channel.h#L100) |
| [`keel::IPeerTransport`](#c-keel-ipeertransport) | class | 类型与互操作 | [`include/keel/gateway.h:62`](../include/keel/gateway.h#L62) |
| [`keel::keel_dma_heap_allocation_data`](#s-keel-keel-dma-heap-allocation-data) | struct | 其它 | [`include/keel/device_handle.h:185`](../include/keel/device_handle.h#L185) |
| [`keel::keel_drm_mode_create_dumb`](#s-keel-keel-drm-mode-create-dumb) | struct | 其它 | [`include/keel/device_handle.h:195`](../include/keel/device_handle.h#L195) |
| [`keel::keel_drm_mode_destroy_dumb`](#s-keel-keel-drm-mode-destroy-dumb) | struct | 其它 | [`include/keel/device_handle.h:204`](../include/keel/device_handle.h#L204) |
| [`keel::keel_drm_prime_handle`](#s-keel-keel-drm-prime-handle) | struct | 其它 | [`include/keel/device_handle.h:207`](../include/keel/device_handle.h#L207) |
| [`keel::LatencyBudget`](#s-keel-latencybudget) | struct | 其它 | [`include/keel/config_api.h:25`](../include/keel/config_api.h#L25) |
| [`keel::LetClockState`](#e-keel-letclockstate) | enum | 执行与确定性 | [`include/keel/let.h:81`](../include/keel/let.h#L81) |
| [`keel::LetComponent`](#c-keel-letcomponent) | class | 执行与确定性 | [`include/keel/let.h:142`](../include/keel/let.h#L142) |
| [`keel::LetContext`](#c-keel-letcontext) | class | 执行与确定性 | [`include/keel/let.h:105`](../include/keel/let.h#L105) |
| [`keel::LetEpoch`](#c-keel-letepoch) | class | 其它 | [`include/keel/let_epoch.h:25`](../include/keel/let_epoch.h#L25) |
| [`keel::LetEpochSlot`](#s-keel-letepochslot) | struct | 其它 | [`include/keel/let_epoch.h:17`](../include/keel/let_epoch.h#L17) |
| [`keel::LetExecutor`](#c-keel-letexecutor) | class | 执行与确定性 | [`include/keel/let.h:173`](../include/keel/let.h#L173) |
| [`keel::LetExecutor::Config`](#s-keel-letexecutor-config) | struct | 执行与确定性 | [`include/keel/let.h:175`](../include/keel/let.h#L175) |
| [`keel::LetExecutor::InputInfo`](#s-keel-letexecutor-inputinfo) | struct | 执行与确定性 | [`include/keel/let.h:218`](../include/keel/let.h#L218) |
| [`keel::LetExecutor::Stats`](#s-keel-letexecutor-stats) | struct | 执行与确定性 | [`include/keel/let.h:181`](../include/keel/let.h#L181) |
| [`keel::Level`](#e-keel-level) | enum | 安全与契约 | [`include/keel/supervisor.h:137`](../include/keel/supervisor.h#L137) |
| [`keel::LogRing`](#c-keel-logring) | class | 其它 | [`include/keel/log_ring.h:13`](../include/keel/log_ring.h#L13) |
| [`keel::Merger`](#c-keel-merger) | class | 数据面 | [`include/keel/merger.h:218`](../include/keel/merger.h#L218) |
| [`keel::Merger::Stats`](#s-keel-merger-stats) | struct | 数据面 | [`include/keel/merger.h:229`](../include/keel/merger.h#L229) |
| [`keel::MergerOptions`](#s-keel-mergeroptions) | struct | 数据面 | [`include/keel/merger.h:144`](../include/keel/merger.h#L144) |
| [`keel::net::EndpointDesc`](#s-keel-net-endpointdesc) | struct | 其它 | [`include/keel/net/rtps_session.h:395`](../include/keel/net/rtps_session.h#L395) |
| [`keel::net::ITransport`](#c-keel-net-itransport) | class | 其它 | [`include/keel/net/transport.h:10`](../include/keel/net/transport.h#L10) |
| [`keel::net::MessageBuilder`](#c-keel-net-messagebuilder) | class | 其它 | [`include/keel/net/rtps_session.h:112`](../include/keel/net/rtps_session.h#L112) |
| [`keel::net::ParsedMessage`](#s-keel-net-parsedmessage) | struct | 其它 | [`include/keel/net/rtps_session.h:57`](../include/keel/net/rtps_session.h#L57) |
| [`keel::net::ParsedSubmessage`](#s-keel-net-parsedsubmessage) | struct | 其它 | [`include/keel/net/rtps_session.h:29`](../include/keel/net/rtps_session.h#L29) |
| [`keel::net::ParticipantLease`](#s-keel-net-participantlease) | struct | 其它 | [`include/keel/net/rtps_session.h:390`](../include/keel/net/rtps_session.h#L390) |
| [`keel::net::QuicLink`](#c-keel-net-quiclink) | class | 其它 | [`include/keel/net/quic.h:16`](../include/keel/net/quic.h#L16) |
| [`keel::net::QuicRelay`](#c-keel-net-quicrelay) | class | 其它 | [`include/keel/net/byte_relay.h:120`](../include/keel/net/byte_relay.h#L120) |
| [`keel::net::RdmaLink`](#c-keel-net-rdmalink) | class | 其它 | [`include/keel/net/rdma.h:14`](../include/keel/net/rdma.h#L14) |
| [`keel::net::RdmaRelay`](#c-keel-net-rdmarelay) | class | 其它 | [`include/keel/net/byte_relay.h:304`](../include/keel/net/byte_relay.h#L304) |
| [`keel::net::RosBridge`](#s-keel-net-rosbridge) | struct | 其它 | [`include/keel/net/ros_bridge.h:71`](../include/keel/net/ros_bridge.h#L71) |
| [`keel::net::RosRoute`](#s-keel-net-rosroute) | struct | 其它 | [`include/keel/net/ros_bridge.h:20`](../include/keel/net/ros_bridge.h#L20) |
| [`keel::net::RtpsSession`](#c-keel-net-rtpssession) | class | 其它 | [`include/keel/net/rtps_session.h:424`](../include/keel/net/rtps_session.h#L424) |
| [`keel::net::SdEntry`](#e-keel-net-sdentry) | enum | 其它 | [`include/keel/net/someip.h:97`](../include/keel/net/someip.h#L97) |
| [`keel::net::SdPhase`](#s-keel-net-sdphase) | struct | 其它 | [`include/keel/net/someip.h:171`](../include/keel/net/someip.h#L171) |
| [`keel::net::SomeipEndpoint`](#s-keel-net-someipendpoint) | struct | 其它 | [`include/keel/net/someip.h:179`](../include/keel/net/someip.h#L179) |
| [`keel::net::SomeipHeader`](#s-keel-net-someipheader) | struct | 其它 | [`include/keel/net/someip.h:21`](../include/keel/net/someip.h#L21) |
| [`keel::net::SomeipTpAssembly`](#s-keel-net-someiptpassembly) | struct | 其它 | [`include/keel/net/someip.h:141`](../include/keel/net/someip.h#L141) |
| [`keel::net::SomeipType`](#e-keel-net-someiptype) | enum | 其它 | [`include/keel/net/someip.h:18`](../include/keel/net/someip.h#L18) |
| [`keel::net::UdpRelay`](#c-keel-net-udprelay) | class | 其它 | [`include/keel/net/udp_relay.h:27`](../include/keel/net/udp_relay.h#L27) |
| [`keel::net::UdpRelay::Leg`](#s-keel-net-udprelay-leg) | struct | 其它 | [`include/keel/net/udp_relay.h:29`](../include/keel/net/udp_relay.h#L29) |
| [`keel::net::UdpTransport`](#c-keel-net-udptransport) | class | 其它 | [`include/keel/net/udp.h:12`](../include/keel/net/udp.h#L12) |
| [`keel::net::UdsRegistry`](#c-keel-net-udsregistry) | class | 其它 | [`include/keel/net/uds_registry.h:17`](../include/keel/net/uds_registry.h#L17) |
| [`keel::NodeSpec`](#s-keel-nodespec) | struct | 执行与确定性 | [`include/keel/graph.h:131`](../include/keel/graph.h#L131) |
| [`keel::Outcome`](#s-keel-outcome) | struct | 其它 | [`include/keel/status.h:18`](../include/keel/status.h#L18) |
| [`keel::pal::ClockMonitor`](#c-keel-pal-clockmonitor) | class | 平台适配层（PAL） | [`include/keel/pal/clock.h:114`](../include/keel/pal/clock.h#L114) |
| [`keel::pal::ClockMonitor::Config`](#s-keel-pal-clockmonitor-config) | struct | 平台适配层（PAL） | [`include/keel/pal/clock.h:116`](../include/keel/pal/clock.h#L116) |
| [`keel::pal::ClockMonitor::Reading`](#s-keel-pal-clockmonitor-reading) | struct | 平台适配层（PAL） | [`include/keel/pal/clock.h:122`](../include/keel/pal/clock.h#L122) |
| [`keel::pal::ClockMonitor::Status`](#s-keel-pal-clockmonitor-status) | struct | 平台适配层（PAL） | [`include/keel/pal/clock.h:138`](../include/keel/pal/clock.h#L138) |
| [`keel::pal::Notifier`](#c-keel-pal-notifier) | class | 平台适配层（PAL） | [`include/keel/pal/notify.h:21`](../include/keel/pal/notify.h#L21) |
| [`keel::pal::RtConfig`](#s-keel-pal-rtconfig) | struct | 平台适配层（PAL） | [`include/keel/pal/rt.h:159`](../include/keel/pal/rt.h#L159) |
| [`keel::pal::RtPolicy`](#e-keel-pal-rtpolicy) | enum | 平台适配层（PAL） | [`include/keel/pal/rt.h:138`](../include/keel/pal/rt.h#L138) |
| [`keel::pal::RtStatus`](#s-keel-pal-rtstatus) | struct | 平台适配层（PAL） | [`include/keel/pal/rt.h:197`](../include/keel/pal/rt.h#L197) |
| [`keel::pal::ShmSegment`](#c-keel-pal-shmsegment) | class | 平台适配层（PAL） | [`include/keel/pal/shm.h:19`](../include/keel/pal/shm.h#L19) |
| [`keel::Param2pcParticipant`](#s-keel-param2pcparticipant) | struct | 其它 | [`include/keel/param_2pc.h:78`](../include/keel/param_2pc.h#L78) |
| [`keel::Param2pcPhase`](#e-keel-param2pcphase) | enum | 其它 | [`include/keel/param_2pc.h:75`](../include/keel/param_2pc.h#L75) |
| [`keel::ParamSet`](#c-keel-paramset) | class | 配置与参数 | [`include/keel/param.h:61`](../include/keel/param.h#L61) |
| [`keel::ParamSet::ParamAttr`](#s-keel-paramset-paramattr) | struct | 配置与参数 | [`include/keel/param.h:76`](../include/keel/param.h#L76) |
| [`keel::ParamSet::Snapshot`](#c-keel-paramset-snapshot) | class | 配置与参数 | [`include/keel/param.h:199`](../include/keel/param.h#L199) |
| [`keel::ParamSet::Transaction`](#c-keel-paramset-transaction) | class | 配置与参数 | [`include/keel/param.h:139`](../include/keel/param.h#L139) |
| [`keel::PhaseLock`](#c-keel-phaselock) | class | 执行与确定性 | [`include/keel/phase.h:227`](../include/keel/phase.h#L227) |
| [`keel::PhaseLock::Config`](#s-keel-phaselock-config) | struct | 执行与确定性 | [`include/keel/phase.h:229`](../include/keel/phase.h#L229) |
| [`keel::PhaseLock::Stats`](#s-keel-phaselock-stats) | struct | 执行与确定性 | [`include/keel/phase.h:266`](../include/keel/phase.h#L266) |
| [`keel::Player`](#c-keel-player) | class | 观测与工具 | [`include/keel/recorder.h:438`](../include/keel/recorder.h#L438) |
| [`keel::Player::Config`](#s-keel-player-config) | struct | 观测与工具 | [`include/keel/recorder.h:441`](../include/keel/recorder.h#L441) |
| [`keel::Player::Item`](#s-keel-player-item) | struct | 观测与工具 | [`include/keel/recorder.h:452`](../include/keel/recorder.h#L452) |
| [`keel::PortAccess`](#s-keel-portaccess) | struct | 执行与确定性 | [`include/keel/context.h:743`](../include/keel/context.h#L743) |
| [`keel::PortDirection`](#e-keel-portdirection) | enum | 执行与确定性 | [`include/keel/context.h:730`](../include/keel/context.h#L730) |
| [`keel::ports::ChannelLoan<T>`](#c-keel-ports-channelloan) | class | 数据面 | [`include/keel/ports.h:633`](../include/keel/ports.h#L633) |
| [`keel::ports::ComponentPorts`](#c-keel-ports-componentports) | class | 数据面 | [`include/keel/ports.h:316`](../include/keel/ports.h#L316) |
| [`keel::ports::InputPort<T>`](#c-keel-ports-inputport) | class | 数据面 | [`include/keel/ports.h:817`](../include/keel/ports.h#L817) |
| [`keel::ports::OutputPort<T>`](#c-keel-ports-outputport) | class | 数据面 | [`include/keel/ports.h:720`](../include/keel/ports.h#L720) |
| [`keel::ports::PortBase`](#c-keel-ports-portbase) | class | 数据面 | [`include/keel/ports.h:215`](../include/keel/ports.h#L215) |
| [`keel::Profile`](#c-keel-profile) | class | 配置与参数 | [`include/keel/profile.h:108`](../include/keel/profile.h#L108) |
| [`keel::Profile::Override`](#s-keel-profile-override) | struct | 配置与参数 | [`include/keel/profile.h:115`](../include/keel/profile.h#L115) |
| [`keel::Publisher`](#c-keel-publisher) | class | 数据面 | [`include/keel/channel.h:462`](../include/keel/channel.h#L462) |
| [`keel::Publisher::Loan`](#c-keel-publisher-loan) | class | 数据面 | [`include/keel/channel.h:472`](../include/keel/channel.h#L472) |
| [`keel::Publisher::LoanStats`](#s-keel-publisher-loanstats) | struct | 数据面 | [`include/keel/channel.h:1050`](../include/keel/channel.h#L1050) |
| [`keel::Qos`](#s-keel-qos) | struct | 数据面 | [`include/keel/qos.h:52`](../include/keel/qos.h#L52) |
| [`keel::Record`](#s-keel-record) | struct | 观测与工具 | [`include/keel/recorder.h:116`](../include/keel/recorder.h#L116) |
| [`keel::Recorder`](#c-keel-recorder) | class | 观测与工具 | [`include/keel/recorder.h:209`](../include/keel/recorder.h#L209) |
| [`keel::Recorder::Options`](#s-keel-recorder-options) | struct | 观测与工具 | [`include/keel/recorder.h:211`](../include/keel/recorder.h#L211) |
| [`keel::RecoveryPolicy`](#e-keel-recoverypolicy) | enum | 数据面 | [`include/keel/channel.h:82`](../include/keel/channel.h#L82) |
| [`keel::RecRotate`](#s-keel-recrotate) | struct | 其它 | [`include/keel/rec_rotate.h:9`](../include/keel/rec_rotate.h#L9) |
| [`keel::Registry`](#c-keel-registry) | class | 观测与工具 | [`include/keel/metrics.h:455`](../include/keel/metrics.h#L455) |
| [`keel::Reliability`](#e-keel-reliability) | enum | 数据面 | [`include/keel/qos.h:33`](../include/keel/qos.h#L33) |
| [`keel::ResourceBudget`](#s-keel-resourcebudget) | struct | 安全与契约 | [`include/keel/budget.h:63`](../include/keel/budget.h#L63) |
| [`keel::ResourceBudget::ChannelCost`](#s-keel-resourcebudget-channelcost) | struct | 安全与契约 | [`include/keel/budget.h:69`](../include/keel/budget.h#L69) |
| [`keel::ResourceBudget::ProcessCost`](#s-keel-resourcebudget-processcost) | struct | 安全与契约 | [`include/keel/budget.h:97`](../include/keel/budget.h#L97) |
| [`keel::ResourceBudget::ServiceCost`](#s-keel-resourcebudget-servicecost) | struct | 安全与契约 | [`include/keel/budget.h:84`](../include/keel/budget.h#L84) |
| [`keel::Result<T>`](#s-keel-result) | struct | 其它 | [`include/keel/status.h:26`](../include/keel/status.h#L26) |
| [`keel::rtps::DataSubmessage`](#s-keel-rtps-datasubmessage) | struct | 其它 | [`include/keel/rtps.h:547`](../include/keel/rtps.h#L547) |
| [`keel::rtps::Duration`](#s-keel-rtps-duration) | struct | 其它 | [`include/keel/rtps.h:396`](../include/keel/rtps.h#L396) |
| [`keel::rtps::Encapsulation`](#s-keel-rtps-encapsulation) | struct | 其它 | [`include/keel/rtps.h:349`](../include/keel/rtps.h#L349) |
| [`keel::rtps::Endianness`](#e-keel-rtps-endianness) | enum | 其它 | [`include/keel/rtps.h:187`](../include/keel/rtps.h#L187) |
| [`keel::rtps::Header`](#s-keel-rtps-header) | struct | 其它 | [`include/keel/rtps.h:303`](../include/keel/rtps.h#L303) |
| [`keel::rtps::Locator`](#s-keel-rtps-locator) | struct | 其它 | [`include/keel/rtps.h:454`](../include/keel/rtps.h#L454) |
| [`keel::rtps::ParameterView`](#s-keel-rtps-parameterview) | struct | 其它 | [`include/keel/rtps.h:596`](../include/keel/rtps.h#L596) |
| [`keel::rtps::ParticipantProxyData`](#s-keel-rtps-participantproxydata) | struct | 其它 | [`include/keel/rtps.h:484`](../include/keel/rtps.h#L484) |
| [`keel::runtime::ComponentBuildInput`](#s-keel-runtime-componentbuildinput) | struct | 运行期装配 | [`include/keel/runtime.h:290`](../include/keel/runtime.h#L290) |
| [`keel::runtime::ComponentRegistry`](#c-keel-runtime-componentregistry) | class | 运行期装配 | [`include/keel/runtime.h:307`](../include/keel/runtime.h#L307) |
| [`keel::runtime::demo::Frame`](#s-keel-runtime-demo-frame) | struct | 运行期装配 | [`include/keel/runtime.h:1558`](../include/keel/runtime.h#L1558) |
| [`keel::runtime::ErrorKind`](#e-keel-runtime-errorkind) | enum | 运行期装配 | [`include/keel/runtime.h:168`](../include/keel/runtime.h#L168) |
| [`keel::runtime::InstrumentedComponent`](#c-keel-runtime-instrumentedcomponent) | class | 运行期装配 | [`include/keel/runtime.h:686`](../include/keel/runtime.h#L686) |
| [`keel::runtime::LaunchPlan`](#s-keel-runtime-launchplan) | struct | 运行期装配 | [`include/keel/runtime.h:717`](../include/keel/runtime.h#L717) |
| [`keel::runtime::Problem`](#s-keel-runtime-problem) | struct | 运行期装配 | [`include/keel/runtime.h:175`](../include/keel/runtime.h#L175) |
| [`keel::runtime::Runtime`](#c-keel-runtime-runtime) | class | 运行期装配 | [`include/keel/runtime.h:819`](../include/keel/runtime.h#L819) |
| [`keel::runtime::Runtime::ProcessSlot`](#s-keel-runtime-runtime-processslot) | struct | 运行期装配 | [`include/keel/runtime.h:822`](../include/keel/runtime.h#L822) |
| [`keel::runtime::Runtime::ServiceReport`](#s-keel-runtime-runtime-servicereport) | struct | 运行期装配 | [`include/keel/runtime.h:834`](../include/keel/runtime.h#L834) |
| [`keel::runtime::RuntimeConfig`](#s-keel-runtime-runtimeconfig) | struct | 运行期装配 | [`include/keel/runtime.h:771`](../include/keel/runtime.h#L771) |
| [`keel::runtime::ThreadBudget`](#s-keel-runtime-threadbudget) | struct | 运行期装配 | [`include/keel/runtime.h:751`](../include/keel/runtime.h#L751) |
| [`keel::SchedPolicy`](#e-keel-schedpolicy) | enum | 执行与确定性 | [`include/keel/scheduler.h:149`](../include/keel/scheduler.h#L149) |
| [`keel::Schedule`](#s-keel-schedule) | struct | 执行与确定性 | [`include/keel/graph.h:175`](../include/keel/graph.h#L175) |
| [`keel::Schedule::Phase`](#s-keel-schedule-phase) | struct | 执行与确定性 | [`include/keel/graph.h:177`](../include/keel/graph.h#L177) |
| [`keel::Schedule::ServiceEdge`](#s-keel-schedule-serviceedge) | struct | 执行与确定性 | [`include/keel/graph.h:194`](../include/keel/graph.h#L194) |
| [`keel::ScheduleConfig`](#s-keel-scheduleconfig) | struct | 执行与确定性 | [`include/keel/scheduler.h:204`](../include/keel/scheduler.h#L204) |
| [`keel::ScheduleConfig::OverrunPolicy`](#e-keel-scheduleconfig-overrunpolicy) | enum | 执行与确定性 | [`include/keel/scheduler.h:215`](../include/keel/scheduler.h#L215) |
| [`keel::SchedulePlan`](#s-keel-scheduleplan) | struct | 执行与确定性 | [`include/keel/executor_plan.h:239`](../include/keel/executor_plan.h#L239) |
| [`keel::Scheduler`](#c-keel-scheduler) | class | 执行与确定性 | [`include/keel/scheduler.h:419`](../include/keel/scheduler.h#L419) |
| [`keel::Scheduler::Stats`](#s-keel-scheduler-stats) | struct | 执行与确定性 | [`include/keel/scheduler.h:422`](../include/keel/scheduler.h#L422) |
| [`keel::ServiceCallSpec`](#s-keel-servicecallspec) | struct | 执行与确定性 | [`include/keel/graph.h:125`](../include/keel/graph.h#L125) |
| [`keel::ServiceClient`](#c-keel-serviceclient) | class | 数据面 | [`include/keel/service.h:380`](../include/keel/service.h#L380) |
| [`keel::ServiceOptions`](#s-keel-serviceoptions) | struct | 数据面 | [`include/keel/service.h:83`](../include/keel/service.h#L83) |
| [`keel::ServiceRoute`](#s-keel-serviceroute) | struct | 执行与确定性 | [`include/keel/graph.h:147`](../include/keel/graph.h#L147) |
| [`keel::ServiceServer`](#c-keel-serviceserver) | class | 数据面 | [`include/keel/service.h:290`](../include/keel/service.h#L290) |
| [`keel::SimClock`](#c-keel-simclock) | class | 执行与确定性 | [`include/keel/let.h:69`](../include/keel/let.h#L69) |
| [`keel::Status`](#e-keel-status) | enum | 其它 | [`include/keel/status.h:14`](../include/keel/status.h#L14) |
| [`keel::Subscriber`](#c-keel-subscriber) | class | 数据面 | [`include/keel/channel.h:1274`](../include/keel/channel.h#L1274) |
| [`keel::Subscriber::AuthStats`](#s-keel-subscriber-authstats) | struct | 数据面 | [`include/keel/channel.h:1945`](../include/keel/channel.h#L1945) |
| [`keel::supcfg::ActionTable`](#c-keel-supcfg-actiontable) | class | 安全与契约 | [`include/keel/supervisor_config.h:67`](../include/keel/supervisor_config.h#L67) |
| [`keel::supcfg::BuiltinHooks`](#s-keel-supcfg-builtinhooks) | struct | 其它 | [`include/keel/supervisor_actions.h:20`](../include/keel/supervisor_actions.h#L20) |
| [`keel::supcfg::Result`](#s-keel-supcfg-result) | struct | 安全与契约 | [`include/keel/supervisor_config.h:98`](../include/keel/supervisor_config.h#L98) |
| [`keel::supcfg::Rule`](#s-keel-supcfg-rule) | struct | 安全与契约 | [`include/keel/supervisor_config.h:44`](../include/keel/supervisor_config.h#L44) |
| [`keel::Supervisor`](#c-keel-supervisor) | class | 安全与契约 | [`include/keel/supervisor.h:173`](../include/keel/supervisor.h#L173) |
| [`keel::Supervisor::Options`](#s-keel-supervisor-options) | struct | 安全与契约 | [`include/keel/supervisor.h:191`](../include/keel/supervisor.h#L191) |
| [`keel::Supervisor::Stats`](#s-keel-supervisor-stats) | struct | 安全与契约 | [`include/keel/supervisor.h:229`](../include/keel/supervisor.h#L229) |
| [`keel::TimeBase`](#e-keel-timebase) | enum | 执行与确定性 | [`include/keel/let.h:79`](../include/keel/let.h#L79) |
| [`keel::TimeDomain`](#e-keel-timedomain) | enum | 其它 | [`include/keel/time_domain.h:12`](../include/keel/time_domain.h#L12) |
| [`keel::TypeLayout`](#s-keel-typelayout) | struct | 其它 | [`include/keel/layout_compat.h:17`](../include/keel/layout_compat.h#L17) |
| [`keel::Watchdog`](#c-keel-watchdog) | class | 安全与契约 | [`include/keel/health.h:117`](../include/keel/health.h#L117) |
| [`keel::WorkPool`](#c-keel-workpool) | class | 其它 | [`include/keel/pool.h:21`](../include/keel/pool.h#L21) |
| [`keel::yaml::Deployment`](#s-keel-yaml-deployment) | struct | 配置与参数 | [`include/keel/yaml.h:265`](../include/keel/yaml.h#L265) |
| [`keel::yaml::DeploymentResult`](#s-keel-yaml-deploymentresult) | struct | 配置与参数 | [`include/keel/yaml.h:294`](../include/keel/yaml.h#L294) |
| [`keel::yaml::Document`](#s-keel-yaml-document) | struct | 配置与参数 | [`include/keel/yaml.h:211`](../include/keel/yaml.h#L211) |
| [`keel::yaml::Node`](#s-keel-yaml-node) | struct | 配置与参数 | [`include/keel/yaml.h:176`](../include/keel/yaml.h#L176) |
| [`keel::yaml::NodeKind`](#e-keel-yaml-nodekind) | enum | 配置与参数 | [`include/keel/yaml.h:160`](../include/keel/yaml.h#L160) |
| [`keel::yaml::ParseError`](#s-keel-yaml-parseerror) | struct | 配置与参数 | [`include/keel/yaml.h:152`](../include/keel/yaml.h#L152) |
| [`keel::yaml::ParseResult`](#s-keel-yaml-parseresult) | struct | 配置与参数 | [`include/keel/yaml.h:216`](../include/keel/yaml.h#L216) |
| [`keel::yaml::ProfileOverrideSpec`](#s-keel-yaml-profileoverridespec) | struct | 配置与参数 | [`include/keel/yaml.h:228`](../include/keel/yaml.h#L228) |
| [`keel::yaml::ProfileSpec`](#s-keel-yaml-profilespec) | struct | 配置与参数 | [`include/keel/yaml.h:241`](../include/keel/yaml.h#L241) |
| [`keel_cdr_endianness`](#e-keel-cdr-endianness) | enum | 对外 C ABI | [`include/keel/capi.h:314`](../include/keel/capi.h#L314) |
| [`keel_cdr_field`](#s-keel-cdr-field) | struct | 对外 C ABI | [`include/keel/capi.h:322`](../include/keel/capi.h#L322) |
| [`keel_cdr_type`](#s-keel-cdr-type) | struct | 对外 C ABI | [`include/keel/capi.h:334`](../include/keel/capi.h#L334) |
| [`keel_cdr_version`](#e-keel-cdr-version) | enum | 对外 C ABI | [`include/keel/capi.h:318`](../include/keel/capi.h#L318) |
| [`keel_channel_options`](#s-keel-channel-options) | struct | 对外 C ABI | [`include/keel/capi.h:101`](../include/keel/capi.h#L101) |
| [`keel_degradation_rule`](#s-keel-degradation-rule) | struct | 对外 C ABI | [`include/keel/capi_runtime.h:248`](../include/keel/capi_runtime.h#L248) |
| [`keel_delivery`](#e-keel-delivery) | enum | 对外 C ABI | [`include/keel/capi.h:87`](../include/keel/capi.h#L87) |
| [`keel_error`](#e-keel-error) | enum | 对外 C ABI | [`include/keel/capi.h:66`](../include/keel/capi.h#L66) |
| [`keel_level`](#e-keel-level) | enum | 对外 C ABI | [`include/keel/capi_runtime.h:232`](../include/keel/capi_runtime.h#L232) |
| [`keel_scheduler_stats`](#s-keel-scheduler-stats) | struct | 对外 C ABI | [`include/keel/capi_runtime.h:78`](../include/keel/capi_runtime.h#L78) |
| [`keel_stats`](#s-keel-stats) | struct | 对外 C ABI | [`include/keel/capi.h:126`](../include/keel/capi.h#L126) |
| [`keel_supervisor_options`](#s-keel-supervisor-options) | struct | 对外 C ABI | [`include/keel/capi_runtime.h:271`](../include/keel/capi_runtime.h#L271) |
| [`keel_supervisor_stats`](#s-keel-supervisor-stats) | struct | 对外 C ABI | [`include/keel/capi_runtime.h:334`](../include/keel/capi_runtime.h#L334) |

**自由函数索引（374）**

| 函数 | 模块 | 位置 |
| --- | --- | --- |
| [`AllocDmaHeapBuf`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:217`](../include/keel/device_handle.h#L217) |
| [`AppendBool`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:107`](../include/keel/graph_bin.h#L107) |
| [`AppendDeliveryMap`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:150`](../include/keel/graph_bin.h#L150) |
| [`AppendF64`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:95`](../include/keel/graph_bin.h#L95) |
| [`AppendOnlyCompatible`](#mod-layout-compat-h) | 其它 | [`include/keel/layout_compat.h:24`](../include/keel/layout_compat.h#L24) |
| [`AppendQos`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:133`](../include/keel/graph_bin.h#L133) |
| [`AppendStr`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:102`](../include/keel/graph_bin.h#L102) |
| [`AppendStringList`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:143`](../include/keel/graph_bin.h#L143) |
| [`AppendTypeId`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:127`](../include/keel/graph_bin.h#L127) |
| [`AppendTypeMap`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:159`](../include/keel/graph_bin.h#L159) |
| [`AppendU32`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:87`](../include/keel/graph_bin.h#L87) |
| [`AppendU64`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:91`](../include/keel/graph_bin.h#L91) |
| [`AppendU8`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:85`](../include/keel/graph_bin.h#L85) |
| [`ApplyEndpointQos`](#mod-net-ros-bridge-h) | 其它 | [`include/keel/net/ros_bridge.h:58`](../include/keel/net/ros_bridge.h#L58) |
| [`ApplyToCurrentThread`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:246`](../include/keel/pal/rt.h#L246) |
| [`AuthDiagnosis`](#mod-channel-h) | 数据面 | [`include/keel/channel.h:2528`](../include/keel/channel.h#L2528) |
| [`AuthFrameOverhead`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:298`](../include/keel/deployment.h#L298) |
| [`AuthModeName`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:255`](../include/keel/deployment.h#L255) |
| [`AuthModeName`](#mod-e2e-auth-h) | 数据面 | [`include/keel/e2e_auth.h:91`](../include/keel/e2e_auth.h#L91) |
| [`BindServiceCalls`](#mod-graph-h) | 执行与确定性 | [`include/keel/graph.h:939`](../include/keel/graph.h#L939) |
| [`Build`](#mod-supervisor-config-h) | 安全与契约 | [`include/keel/supervisor_config.h:354`](../include/keel/supervisor_config.h#L354) |
| [`Build`](#mod-supervisor-config-h) | 安全与契约 | [`include/keel/supervisor_config.h:382`](../include/keel/supervisor_config.h#L382) |
| [`BuildExecutorPlan`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1016`](../include/keel/deployment.h#L1016) |
| [`BuildLaunchPlan`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:747`](../include/keel/runtime.h#L747) |
| [`BuildRelayLegs`](#mod-net-byte-relay-h) | 其它 | [`include/keel/net/byte_relay.h:28`](../include/keel/net/byte_relay.h#L28) |
| [`BuildSchedule`](#mod-graph-h) | 执行与确定性 | [`include/keel/graph.h:241`](../include/keel/graph.h#L241) |
| [`BuildSchedule`](#mod-graph-h) | 执行与确定性 | [`include/keel/graph.h:246`](../include/keel/graph.h#L246) |
| [`BuildSchedule`](#mod-graph-h) | 执行与确定性 | [`include/keel/graph.h:490`](../include/keel/graph.h#L490) |
| [`BuildSchedule`](#mod-graph-h) | 执行与确定性 | [`include/keel/graph.h:920`](../include/keel/graph.h#L920) |
| [`BuildSchedulePlan`](#mod-executor-plan-h) | 执行与确定性 | [`include/keel/executor_plan.h:258`](../include/keel/executor_plan.h#L258) |
| [`BuiltInRegistry`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:361`](../include/keel/runtime.h#L361) |
| [`ChannelNonce`](#mod-aead-h) | 其它 | [`include/keel/aead.h:265`](../include/keel/aead.h#L265) |
| [`ChannelOptionsFrom`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:564`](../include/keel/context.h#L564) |
| [`ChannelOptionsFromGraph`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:686`](../include/keel/context.h#L686) |
| [`Check`](#mod-budget-h) | 安全与契约 | [`include/keel/budget.h:364`](../include/keel/budget.h#L364) |
| [`CheckCompatibility`](#mod-qos-h) | 数据面 | [`include/keel/qos.h:120`](../include/keel/qos.h#L120) |
| [`CheckGeneration`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:146`](../include/keel/device_handle.h#L146) |
| [`ClearRegisteredTypes`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:426`](../include/keel/cdr.h#L426) |
| [`ClockHealthStateName`](#mod-clock-health-h) | 安全与契约 | [`include/keel/clock_health.h:205`](../include/keel/clock_health.h#L205) |
| [`ClockId`](#mod-time-domain-h) | 其它 | [`include/keel/time_domain.h:18`](../include/keel/time_domain.h#L18) |
| [`CommitParams`](#mod-param-2pc-h) | 其它 | [`include/keel/param_2pc.h:37`](../include/keel/param_2pc.h#L37) |
| [`CommitParamsRemote`](#mod-param-2pc-h) | 其它 | [`include/keel/param_2pc.h:158`](../include/keel/param_2pc.h#L158) |
| [`ComponentIsLet`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:709`](../include/keel/deployment.h#L709) |
| [`ComponentIsTt`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:713`](../include/keel/deployment.h#L713) |
| [`Compute`](#mod-budget-h) | 安全与契约 | [`include/keel/budget.h:228`](../include/keel/budget.h#L228) |
| [`ComputeLayout`](#mod-dp-ring-h) | 数据面 | [`include/keel/dp/ring.h:200`](../include/keel/dp/ring.h#L200) |
| [`ConfigureThreadAttributes`](#mod-scheduler-h) | 执行与确定性 | [`include/keel/scheduler.h:379`](../include/keel/scheduler.h#L379) |
| [`CoreUtilization`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:903`](../include/keel/deployment.h#L903) |
| [`CounterNonce`](#mod-aead-h) | 其它 | [`include/keel/aead.h:277`](../include/keel/aead.h#L277) |
| [`CountHz`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:165`](../include/keel/cli_ops.h#L165) |
| [`Crc32c`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:402`](../include/keel/e2e.h#L402) |
| [`Crc32cActiveKernel`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:469`](../include/keel/e2e.h#L469) |
| [`Crc32cBackendName`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:458`](../include/keel/e2e.h#L458) |
| [`Crc32cKernelName`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:442`](../include/keel/e2e.h#L442) |
| [`Crc32cThroughput`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:486`](../include/keel/e2e.h#L486) |
| [`Crc32cWithKernel`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:414`](../include/keel/e2e.h#L414) |
| [`CurrentPid`](#mod-discovery-h) | 数据面 | [`include/keel/discovery.h:111`](../include/keel/discovery.h#L111) |
| [`CurrentProcessId`](#mod-pal-process-h) | 平台适配层（PAL） | [`include/keel/pal/process.h:15`](../include/keel/pal/process.h#L15) |
| [`DataFrameSize`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:563`](../include/keel/rtps.h#L563) |
| [`DeadlineMissed`](#mod-qos-h) | 数据面 | [`include/keel/qos.h:94`](../include/keel/qos.h#L94) |
| [`DeclareLatencyBudget`](#mod-config-api-h) | 其它 | [`include/keel/config_api.h:29`](../include/keel/config_api.h#L29) |
| [`Decode`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:862`](../include/keel/cdr.h#L862) |
| [`Decode`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:869`](../include/keel/cdr.h#L869) |
| [`DecodeBoundedString`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:1055`](../include/keel/cdr.h#L1055) |
| [`DecodeEncapsulated`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:927`](../include/keel/cdr.h#L927) |
| [`DecodeSomeip`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:75`](../include/keel/net/someip.h#L75) |
| [`DeliveryCode`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:109`](../include/keel/graph_bin.h#L109) |
| [`DeliveryFromCode`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:121`](../include/keel/graph_bin.h#L121) |
| [`Describe`](#mod-idl-h) | 类型与互操作 | [`include/keel/idl.h:336`](../include/keel/idl.h#L336) |
| [`DisableHighResolutionTimers`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:311`](../include/keel/pal/rt.h#L311) |
| [`DmaBufAvailable`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:45`](../include/keel/device_handle.h#L45) |
| [`DurationFromNanoseconds`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:430`](../include/keel/rtps.h#L430) |
| [`DurationToNanoseconds`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:420`](../include/keel/rtps.h#L420) |
| [`EchoOnce`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:134`](../include/keel/cli_ops.h#L134) |
| [`EffectiveReaders`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1182`](../include/keel/deployment.h#L1182) |
| [`EnableHighResolutionTimers`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:307`](../include/keel/pal/rt.h#L307) |
| [`EncapsulatedSize`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:885`](../include/keel/cdr.h#L885) |
| [`Encode`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:849`](../include/keel/cdr.h#L849) |
| [`Encode`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:856`](../include/keel/cdr.h#L856) |
| [`EncodeBoundedString`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:1037`](../include/keel/cdr.h#L1037) |
| [`EncodedSize`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:837`](../include/keel/cdr.h#L837) |
| [`EncodedSize`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:843`](../include/keel/cdr.h#L843) |
| [`EncodeEncapsulated`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:898`](../include/keel/cdr.h#L898) |
| [`EncodeParam2pc`](#mod-param-2pc-h) | 其它 | [`include/keel/param_2pc.h:87`](../include/keel/param_2pc.h#L87) |
| [`EncodeSomeip`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:52`](../include/keel/net/someip.h#L52) |
| [`EncodeSomeipTp`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:104`](../include/keel/net/someip.h#L104) |
| [`EntityIdBytes`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:204`](../include/keel/rtps.h#L204) |
| [`ExecutorStackBytes`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1035`](../include/keel/deployment.h#L1035) |
| [`ExecutorStackBytes`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1903`](../include/keel/deployment.h#L1903) |
| [`ExecutorThreadCounts`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1022`](../include/keel/deployment.h#L1022) |
| [`ExportGpuDmaBuf`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:253`](../include/keel/device_handle.h#L253) |
| [`FindMember`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:322`](../include/keel/yaml.h#L322) |
| [`FindRecoveryRule`](#mod-supervisor-config-h) | 安全与契约 | [`include/keel/supervisor_config.h:413`](../include/keel/supervisor_config.h#L413) |
| [`FixedSdPhase`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:177`](../include/keel/net/someip.h#L177) |
| [`Format`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:885`](../include/keel/deployment.h#L885) |
| [`Format`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:345`](../include/keel/yaml.h#L345) |
| [`Format`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:351`](../include/keel/yaml.h#L351) |
| [`FormatPlanJson`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:766`](../include/keel/runtime.h#L766) |
| [`FormatPlanText`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:762`](../include/keel/runtime.h#L762) |
| [`FrameDigest`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:1570`](../include/keel/runtime.h#L1570) |
| [`FromOptions`](#mod-discovery-h) | 数据面 | [`include/keel/discovery.h:396`](../include/keel/discovery.h#L396) |
| [`FutexWait`](#mod-pal-notify-h) | 平台适配层（PAL） | [`include/keel/pal/notify.h:58`](../include/keel/pal/notify.h#L58) |
| [`FutexWake`](#mod-pal-notify-h) | 平台适配层（PAL） | [`include/keel/pal/notify.h:59`](../include/keel/pal/notify.h#L59) |
| [`GpuDeviceAvailable`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:167`](../include/keel/device_handle.h#L167) |
| [`GraphRunnerStageName`](#mod-graph-h) | 执行与确定性 | [`include/keel/graph.h:1022`](../include/keel/graph.h#L1022) |
| [`GraphUsesPool`](#mod-pool-h) | 其它 | [`include/keel/pool.h:119`](../include/keel/pool.h#L119) |
| [`HasError`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:882`](../include/keel/deployment.h#L882) |
| [`HashLayout`](#mod-idl-h) | 类型与互操作 | [`include/keel/idl.h:248`](../include/keel/idl.h#L248) |
| [`HealthStateName`](#mod-health-h) | 安全与契约 | [`include/keel/health.h:70`](../include/keel/health.h#L70) |
| [`HexNibble`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:220`](../include/keel/context.h#L220) |
| [`IntegrityName`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:334`](../include/keel/deployment.h#L334) |
| [`IsCurrentThreadOnCore`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:319`](../include/keel/pal/rt.h#L319) |
| [`IsGraphBinV1`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:29`](../include/keel/graph_bin.h#L29) |
| [`IsGraphBinV2`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:33`](../include/keel/graph_bin.h#L33) |
| [`IsGraphBinV3`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:37`](../include/keel/graph_bin.h#L37) |
| [`IsInfiniteDuration`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:415`](../include/keel/rtps.h#L415) |
| [`IsMergeSource`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:654`](../include/keel/context.h#L654) |
| [`IsRealtimePolicy`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:681`](../include/keel/deployment.h#L681) |
| [`IsValidAuthMode`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:268`](../include/keel/deployment.h#L268) |
| [`IsValidDiscipline`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:700`](../include/keel/deployment.h#L700) |
| [`IsValidExecutorType`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:687`](../include/keel/deployment.h#L687) |
| [`IsValidIntegrity`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:345`](../include/keel/deployment.h#L345) |
| [`IsValidOverrunPolicy`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:696`](../include/keel/deployment.h#L696) |
| [`IsValidPollMode`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:705`](../include/keel/deployment.h#L705) |
| [`IsValidSchedulePolicy`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:692`](../include/keel/deployment.h#L692) |
| [`IsWirePayload`](#mod-ports-h) | 数据面 | [`include/keel/ports.h:150`](../include/keel/ports.h#L150) |
| [`IsZeroCopySafe`](#mod-idl-h) | 类型与互操作 | [`include/keel/idl.h:99`](../include/keel/idl.h#L99) |
| [`keel_abi_version`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:137`](../include/keel/capi.h#L137) |
| [`keel_cdr_clear_types`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:368`](../include/keel/capi.h#L368) |
| [`keel_cdr_codec_create`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:377`](../include/keel/capi.h#L377) |
| [`keel_cdr_codec_destroy`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:401`](../include/keel/capi.h#L401) |
| [`keel_cdr_decode`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:397`](../include/keel/capi.h#L397) |
| [`keel_cdr_encode`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:389`](../include/keel/capi.h#L389) |
| [`keel_cdr_encoded_size`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:382`](../include/keel/capi.h#L382) |
| [`keel_cdr_register_type`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:358`](../include/keel/capi.h#L358) |
| [`keel_cdr_type_init`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:348`](../include/keel/capi.h#L348) |
| [`keel_cdr_unregister_type`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:365`](../include/keel/capi.h#L365) |
| [`keel_channel_options_init`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:144`](../include/keel/capi.h#L144) |
| [`keel_config_parse`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:202`](../include/keel/capi_param.h#L202) |
| [`keel_gauge_add`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:397`](../include/keel/capi_runtime.h#L397) |
| [`keel_gauge_create`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:389`](../include/keel/capi_runtime.h#L389) |
| [`keel_gauge_destroy`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:405`](../include/keel/capi_runtime.h#L405) |
| [`keel_gauge_get`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:400`](../include/keel/capi_runtime.h#L400) |
| [`keel_gauge_set`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:393`](../include/keel/capi_runtime.h#L393) |
| [`keel_loan_commit`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:257`](../include/keel/capi.h#L257) |
| [`keel_loan_destroy`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:266`](../include/keel/capi.h#L266) |
| [`keel_loan_discard`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:261`](../include/keel/capi.h#L261) |
| [`keel_metrics_counter_add`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:408`](../include/keel/capi_runtime.h#L408) |
| [`keel_metrics_create`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:381`](../include/keel/capi_runtime.h#L381) |
| [`keel_metrics_destroy`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:435`](../include/keel/capi_runtime.h#L435) |
| [`keel_metrics_export_json`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:431`](../include/keel/capi_runtime.h#L431) |
| [`keel_metrics_histogram_record`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:411`](../include/keel/capi_runtime.h#L411) |
| [`keel_paramset_begin`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:128`](../include/keel/capi_param.h#L128) |
| [`keel_paramset_contains`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:119`](../include/keel/capi_param.h#L119) |
| [`keel_paramset_create`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:89`](../include/keel/capi_param.h#L89) |
| [`keel_paramset_declare`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:101`](../include/keel/capi_param.h#L101) |
| [`keel_paramset_destroy`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:175`](../include/keel/capi_param.h#L175) |
| [`keel_paramset_get`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:110`](../include/keel/capi_param.h#L110) |
| [`keel_paramset_txn_abort`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:153`](../include/keel/capi_param.h#L153) |
| [`keel_paramset_txn_commit`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:148`](../include/keel/capi_param.h#L148) |
| [`keel_paramset_txn_error`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:161`](../include/keel/capi_param.h#L161) |
| [`keel_paramset_txn_set`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:136`](../include/keel/capi_param.h#L136) |
| [`keel_paramset_version`](#mod-capi-param-h) | 对外 C ABI | [`include/keel/capi_param.h:167`](../include/keel/capi_param.h#L167) |
| [`keel_publish`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:159`](../include/keel/capi.h#L159) |
| [`keel_publish_ex`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:163`](../include/keel/capi.h#L163) |
| [`keel_publisher_create`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:149`](../include/keel/capi.h#L149) |
| [`keel_publisher_create_v2`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:154`](../include/keel/capi.h#L154) |
| [`keel_publisher_destroy`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:166`](../include/keel/capi.h#L166) |
| [`keel_publisher_loan`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:251`](../include/keel/capi.h#L251) |
| [`keel_scheduler_configure`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:97`](../include/keel/capi_runtime.h#L97) |
| [`keel_scheduler_create`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:89`](../include/keel/capi_runtime.h#L89) |
| [`keel_scheduler_destroy`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:144`](../include/keel/capi_runtime.h#L144) |
| [`keel_scheduler_get_stats`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:128`](../include/keel/capi_runtime.h#L128) |
| [`keel_scheduler_last_error`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:139`](../include/keel/capi_runtime.h#L139) |
| [`keel_scheduler_running`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:134`](../include/keel/capi_runtime.h#L134) |
| [`keel_scheduler_set_component`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:105`](../include/keel/capi_runtime.h#L105) |
| [`keel_scheduler_start`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:112`](../include/keel/capi_runtime.h#L112) |
| [`keel_scheduler_stop`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:118`](../include/keel/capi_runtime.h#L118) |
| [`keel_strerror`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:140`](../include/keel/capi.h#L140) |
| [`keel_subscribe`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:186`](../include/keel/capi.h#L186) |
| [`keel_subscriber_borrow`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:195`](../include/keel/capi.h#L195) |
| [`keel_subscriber_destroy`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:206`](../include/keel/capi.h#L206) |
| [`keel_subscriber_open`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:170`](../include/keel/capi.h#L170) |
| [`keel_subscriber_open_v2`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:175`](../include/keel/capi.h#L175) |
| [`keel_subscriber_release`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:199`](../include/keel/capi.h#L199) |
| [`keel_subscriber_stats`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:203`](../include/keel/capi.h#L203) |
| [`keel_subscriber_wait`](#mod-capi-h) | 对外 C ABI | [`include/keel/capi.h:180`](../include/keel/capi.h#L180) |
| [`keel_supervisor_confirm_recovery`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:324`](../include/keel/capi_runtime.h#L324) |
| [`keel_supervisor_create`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:298`](../include/keel/capi_runtime.h#L298) |
| [`keel_supervisor_destroy`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:358`](../include/keel/capi_runtime.h#L358) |
| [`keel_supervisor_get_stats`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:354`](../include/keel/capi_runtime.h#L354) |
| [`keel_supervisor_level`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:319`](../include/keel/capi_runtime.h#L319) |
| [`keel_supervisor_options_init`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:289`](../include/keel/capi_runtime.h#L289) |
| [`keel_supervisor_report`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:311`](../include/keel/capi_runtime.h#L311) |
| [`keel_supervisor_retry`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:328`](../include/keel/capi_runtime.h#L328) |
| [`keel_supervisor_set_action`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:305`](../include/keel/capi_runtime.h#L305) |
| [`keel_supervisor_tick`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:316`](../include/keel/capi_runtime.h#L316) |
| [`keel_watchdog_any_fatal`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:192`](../include/keel/capi_runtime.h#L192) |
| [`keel_watchdog_beat`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:180`](../include/keel/capi_runtime.h#L180) |
| [`keel_watchdog_check`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:184`](../include/keel/capi_runtime.h#L184) |
| [`keel_watchdog_create`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:168`](../include/keel/capi_runtime.h#L168) |
| [`keel_watchdog_destroy`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:195`](../include/keel/capi_runtime.h#L195) |
| [`keel_watchdog_set_name`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:174`](../include/keel/capi_runtime.h#L174) |
| [`keel_watchdog_state`](#mod-capi-runtime-h) | 对外 C ABI | [`include/keel/capi_runtime.h:188`](../include/keel/capi_runtime.h#L188) |
| [`LetDepthMin`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:892`](../include/keel/deployment.h#L892) |
| [`LetStateFromHealth`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:957`](../include/keel/runtime.h#L957) |
| [`LevelName`](#mod-supervisor-h) | 安全与契约 | [`include/keel/supervisor.h:145`](../include/keel/supervisor.h#L145) |
| [`LoadBe16`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:40`](../include/keel/net/someip.h#L40) |
| [`LoadBe32`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:43`](../include/keel/net/someip.h#L43) |
| [`LoadCertKey`](#mod-net-rtps-sec-h) | 其它 | [`include/keel/net/rtps_sec.h:59`](../include/keel/net/rtps_sec.h#L59) |
| [`LoadGraph`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:282`](../include/keel/graph_bin.h#L282) |
| [`LoadPlugin`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:676`](../include/keel/runtime.h#L676) |
| [`LoadRoutes`](#mod-net-ros-bridge-h) | 其它 | [`include/keel/net/ros_bridge.h:126`](../include/keel/net/ros_bridge.h#L126) |
| [`LoadSeq`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:106`](../include/keel/net/rtps_session.h#L106) |
| [`LoadU16`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:74`](../include/keel/net/rtps_session.h#L74) |
| [`LoadU16Endian`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:87`](../include/keel/net/rtps_session.h#L87) |
| [`LoadU32`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:77`](../include/keel/net/rtps_session.h#L77) |
| [`LoadU32Endian`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:90`](../include/keel/net/rtps_session.h#L90) |
| [`LoadU64`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:82`](../include/keel/net/rtps_session.h#L82) |
| [`LoadU64Endian`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:95`](../include/keel/net/rtps_session.h#L95) |
| [`LockMemoryRange`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:297`](../include/keel/pal/rt.h#L297) |
| [`LockProcessMemory`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:280`](../include/keel/pal/rt.h#L280) |
| [`LooksLikeGraphBin`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:21`](../include/keel/graph_bin.h#L21) |
| [`MakeEntityId`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:198`](../include/keel/rtps.h#L198) |
| [`MakeTypeDesc`](#mod-idl-h) | 类型与互操作 | [`include/keel/idl.h:304`](../include/keel/idl.h#L304) |
| [`MakeUdpV4Locator`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:469`](../include/keel/rtps.h#L469) |
| [`MapCallStatus`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:909`](../include/keel/context.h#L909) |
| [`MapDmaBuf`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:119`](../include/keel/device_handle.h#L119) |
| [`MapLoanStatus`](#mod-ports-h) | 数据面 | [`include/keel/ports.h:923`](../include/keel/ports.h#L923) |
| [`MapPublishStatus`](#mod-ports-h) | 数据面 | [`include/keel/ports.h:911`](../include/keel/ports.h#L911) |
| [`MapReadStatus`](#mod-ports-h) | 数据面 | [`include/keel/ports.h:898`](../include/keel/ports.h#L898) |
| [`MatchServiceChannel`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1319`](../include/keel/deployment.h#L1319) |
| [`McapAppendRecord`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:62`](../include/keel/cli_ops.h#L62) |
| [`McapAppendString`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:57`](../include/keel/cli_ops.h#L57) |
| [`McapAppendU16`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:40`](../include/keel/cli_ops.h#L40) |
| [`McapAppendU32`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:45`](../include/keel/cli_ops.h#L45) |
| [`McapAppendU64`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:51`](../include/keel/cli_ops.h#L51) |
| [`McapUnavailable`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:36`](../include/keel/cli_ops.h#L36) |
| [`MergeGraphDeploy`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:42`](../include/keel/graph_bin.h#L42) |
| [`MergeOwnerProcess`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:665`](../include/keel/context.h#L665) |
| [`Millis`](#mod-config-api-h) | 其它 | [`include/keel/config_api.h:15`](../include/keel/config_api.h#L15) |
| [`MixPskAndCert`](#mod-net-rtps-sec-h) | 其它 | [`include/keel/net/rtps_sec.h:79`](../include/keel/net/rtps_sec.h#L79) |
| [`MonotonicNs`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:61`](../include/keel/pal/clock.h#L61) |
| [`MonotonicResolutionNs`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:66`](../include/keel/pal/clock.h#L66) |
| [`NodeKindName`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:301`](../include/keel/yaml.h#L301) |
| [`NormalizedShmName`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1266`](../include/keel/deployment.h#L1266) |
| [`NowInDomain`](#mod-time-domain-h) | 其它 | [`include/keel/time_domain.h:30`](../include/keel/time_domain.h#L30) |
| [`NowNs`](#mod-discovery-h) | 数据面 | [`include/keel/discovery.h:104`](../include/keel/discovery.h#L104) |
| [`Open`](#mod-aead-h) | 其它 | [`include/keel/aead.h:306`](../include/keel/aead.h#L306) |
| [`OpenInPlace`](#mod-aead-h) | 其它 | [`include/keel/aead.h:332`](../include/keel/aead.h#L332) |
| [`PackFrame`](#mod-net-byte-relay-h) | 其它 | [`include/keel/net/byte_relay.h:85`](../include/keel/net/byte_relay.h#L85) |
| [`ParameterSize`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:585`](../include/keel/rtps.h#L585) |
| [`ParamWriteAllowed`](#mod-param-2pc-h) | 其它 | [`include/keel/param_2pc.h:17`](../include/keel/param_2pc.h#L17) |
| [`Parse`](#mod-config-h) | 配置与参数 | [`include/keel/config.h:1549`](../include/keel/config.h#L1549) |
| [`Parse`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:3241`](../include/keel/yaml.h#L3241) |
| [`ParseAuthKeyHex`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:242`](../include/keel/context.h#L242) |
| [`ParseAuthMode`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:274`](../include/keel/deployment.h#L274) |
| [`ParseBoundedType`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:975`](../include/keel/cdr.h#L975) |
| [`ParseData`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:576`](../include/keel/rtps.h#L576) |
| [`ParseData`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1095`](../include/keel/rtps.h#L1095) |
| [`ParseDeployment`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:3248`](../include/keel/yaml.h#L3248) |
| [`ParseDeploymentYaml`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:3267`](../include/keel/yaml.h#L3267) |
| [`ParseEncapsulatedPayload`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:684`](../include/keel/rtps.h#L684) |
| [`ParseEncapsulation`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:674`](../include/keel/rtps.h#L674) |
| [`ParseFile`](#mod-config-h) | 配置与参数 | [`include/keel/config.h:1556`](../include/keel/config.h#L1556) |
| [`ParseIntegrity`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:352`](../include/keel/deployment.h#L352) |
| [`ParseLevelName`](#mod-supervisor-config-h) | 安全与契约 | [`include/keel/supervisor_config.h:144`](../include/keel/supervisor_config.h#L144) |
| [`ParseMessage`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:277`](../include/keel/net/rtps_session.h#L277) |
| [`ParseParameter`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:605`](../include/keel/rtps.h#L605) |
| [`ParsePolicy`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:657`](../include/keel/deployment.h#L657) |
| [`ParseSpdp`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:662`](../include/keel/rtps.h#L662) |
| [`ParseSpdp`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1503`](../include/keel/rtps.h#L1503) |
| [`ParseSpdpParameterList`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:625`](../include/keel/rtps.h#L625) |
| [`ParseSpdpParameterList`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1289`](../include/keel/rtps.h#L1289) |
| [`ParseSpdpPayload`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:643`](../include/keel/rtps.h#L643) |
| [`ParseSpdpPayload`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1441`](../include/keel/rtps.h#L1441) |
| [`PhcAvailable`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:82`](../include/keel/pal/clock.h#L82) |
| [`PlanThreads`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:758`](../include/keel/runtime.h#L758) |
| [`PolicyName`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:641`](../include/keel/deployment.h#L641) |
| [`PortDirectionName`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:735`](../include/keel/context.h#L735) |
| [`Preset`](#mod-fault-h) | 安全与契约 | [`include/keel/fault.h:304`](../include/keel/fault.h#L304) |
| [`ProcessAlive`](#mod-pal-process-h) | 平台适配层（PAL） | [`include/keel/pal/process.h:24`](../include/keel/pal/process.h#L24) |
| [`QosCompatible`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:408`](../include/keel/net/rtps_session.h#L408) |
| [`QueryCurrentThreadDeadline`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:271`](../include/keel/pal/rt.h#L271) |
| [`QueryExecutorHost`](#mod-executor-plan-h) | 执行与确定性 | [`include/keel/executor_plan.h:145`](../include/keel/executor_plan.h#L145) |
| [`QuicExchange`](#mod-net-quic-h) | 其它 | [`include/keel/net/quic.h:14`](../include/keel/net/quic.h#L14) |
| [`RdmaSelected`](#mod-net-rdma-h) | 其它 | [`include/keel/net/rdma.h:12`](../include/keel/net/rdma.h#L12) |
| [`RealtimeNs`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:70`](../include/keel/pal/clock.h#L70) |
| [`ReclaimDeadChannelSegments`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:2295`](../include/keel/runtime.h#L2295) |
| [`RecvDeviceHandle`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:86`](../include/keel/device_handle.h#L86) |
| [`RegisterBuiltinAction`](#mod-supervisor-actions-h) | 其它 | [`include/keel/supervisor_actions.h:28`](../include/keel/supervisor_actions.h#L28) |
| [`RegisterType`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:393`](../include/keel/cdr.h#L393) |
| [`RestoreParam`](#mod-param-2pc-h) | 其它 | [`include/keel/param_2pc.h:30`](../include/keel/param_2pc.h#L30) |
| [`RosRequestTopic`](#mod-net-ros-bridge-h) | 其它 | [`include/keel/net/ros_bridge.h:28`](../include/keel/net/ros_bridge.h#L28) |
| [`RosServiceName`](#mod-net-ros-bridge-h) | 其它 | [`include/keel/net/ros_bridge.h:33`](../include/keel/net/ros_bridge.h#L33) |
| [`RoundUpPow2`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:896`](../include/keel/deployment.h#L896) |
| [`RuntimeOverrunReport`](#mod-runtime-h) | 运行期装配 | [`include/keel/runtime.h:964`](../include/keel/runtime.h#L964) |
| [`SameLayout`](#mod-idl-h) | 类型与互操作 | [`include/keel/idl.h:370`](../include/keel/idl.h#L370) |
| [`SaveGraph`](#mod-graph-bin-h) | 其它 | [`include/keel/graph_bin.h:167`](../include/keel/graph_bin.h#L167) |
| [`SchedPolicyName`](#mod-scheduler-h) | 执行与确定性 | [`include/keel/scheduler.h:158`](../include/keel/scheduler.h#L158) |
| [`ScheduleConfigError`](#mod-scheduler-h) | 执行与确定性 | [`include/keel/scheduler.h:269`](../include/keel/scheduler.h#L269) |
| [`Seal`](#mod-aead-h) | 其它 | [`include/keel/aead.h:285`](../include/keel/aead.h#L285) |
| [`Seal`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:521`](../include/keel/e2e.h#L521) |
| [`SealInPlace`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:560`](../include/keel/e2e.h#L560) |
| [`SendDeviceHandle`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:58`](../include/keel/device_handle.h#L58) |
| [`SequenceAt`](#mod-yaml-h) | 配置与参数 | [`include/keel/yaml.h:335`](../include/keel/yaml.h#L335) |
| [`Serialize`](#mod-config-h) | 配置与参数 | [`include/keel/config.h:1591`](../include/keel/config.h#L1591) |
| [`SerializeData`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:568`](../include/keel/rtps.h#L568) |
| [`SerializeData`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1031`](../include/keel/rtps.h#L1031) |
| [`SerializeDegradations`](#mod-config-h) | 配置与参数 | [`include/keel/config.h:1664`](../include/keel/config.h#L1664) |
| [`SerializeEncapsulatedPayload`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:678`](../include/keel/rtps.h#L678) |
| [`SerializeEncapsulation`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:670`](../include/keel/rtps.h#L670) |
| [`SerializeParameter`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:591`](../include/keel/rtps.h#L591) |
| [`SerializeSpdp`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:653`](../include/keel/rtps.h#L653) |
| [`SerializeSpdp`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1472`](../include/keel/rtps.h#L1472) |
| [`SerializeSpdpParameterList`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:613`](../include/keel/rtps.h#L613) |
| [`SerializeSpdpParameterList`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1265`](../include/keel/rtps.h#L1265) |
| [`SerializeSpdpPayload`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:638`](../include/keel/rtps.h#L638) |
| [`SerializeSpdpPayload`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:1411`](../include/keel/rtps.h#L1411) |
| [`ServeParam2pc`](#mod-param-2pc-h) | 其它 | [`include/keel/param_2pc.h:101`](../include/keel/param_2pc.h#L101) |
| [`ServiceChannelName`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1283`](../include/keel/deployment.h#L1283) |
| [`ServiceChannelSegmentBytes`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1291`](../include/keel/deployment.h#L1291) |
| [`ServiceOptionsFrom`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:712`](../include/keel/context.h#L712) |
| [`ServiceRequestSegmentBytes`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1297`](../include/keel/deployment.h#L1297) |
| [`ServiceResponseSegmentBytes`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:1302`](../include/keel/deployment.h#L1302) |
| [`SetChannelType`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:191`](../include/keel/context.h#L191) |
| [`SetCurrentThreadDeadline`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:264`](../include/keel/pal/rt.h#L264) |
| [`SetCurrentThreadName`](#mod-pal-rt-h) | 平台适配层（PAL） | [`include/keel/pal/rt.h:301`](../include/keel/pal/rt.h#L301) |
| [`SetServiceRequestType`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:199`](../include/keel/context.h#L199) |
| [`SetServiceResponseType`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:205`](../include/keel/context.h#L205) |
| [`SetServiceTypes`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:211`](../include/keel/context.h#L211) |
| [`SipHash24`](#mod-e2e-auth-h) | 数据面 | [`include/keel/e2e_auth.h:291`](../include/keel/e2e_auth.h#L291) |
| [`SkipUnknownMember`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:1074`](../include/keel/cdr.h#L1074) |
| [`SpdpFrameSize`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:647`](../include/keel/rtps.h#L647) |
| [`SpdpMulticastPort`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:267`](../include/keel/rtps.h#L267) |
| [`SpdpParameterListSize`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:609`](../include/keel/rtps.h#L609) |
| [`SpdpPayloadSize`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:629`](../include/keel/rtps.h#L629) |
| [`SpdpUnicastPort`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:273`](../include/keel/rtps.h#L273) |
| [`StoreBe16`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:33`](../include/keel/net/someip.h#L33) |
| [`StoreBe32`](#mod-net-someip-h) | 其它 | [`include/keel/net/someip.h:37`](../include/keel/net/someip.h#L37) |
| [`StoreSeq`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:102`](../include/keel/net/rtps_session.h#L102) |
| [`StoreU16`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:64`](../include/keel/net/rtps_session.h#L64) |
| [`StoreU32`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:68`](../include/keel/net/rtps_session.h#L68) |
| [`StoreU64`](#mod-net-rtps-session-h) | 其它 | [`include/keel/net/rtps_session.h:71`](../include/keel/net/rtps_session.h#L71) |
| [`TaiNs`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:78`](../include/keel/pal/clock.h#L78) |
| [`TimeDomainFromName`](#mod-time-domain-h) | 其它 | [`include/keel/time_domain.h:20`](../include/keel/time_domain.h#L20) |
| [`ToAuthMode`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:533`](../include/keel/context.h#L533) |
| [`ToChannelParams`](#mod-qos-h) | 数据面 | [`include/keel/qos.h:161`](../include/keel/qos.h#L161) |
| [`ToScheduleConfig`](#mod-executor-plan-h) | 执行与确定性 | [`include/keel/executor_plan.h:201`](../include/keel/executor_plan.h#L201) |
| [`ToString`](#mod-qos-h) | 数据面 | [`include/keel/qos.h:124`](../include/keel/qos.h#L124) |
| [`ToSubscriberOptions`](#mod-discovery-h) | 数据面 | [`include/keel/discovery.h:426`](../include/keel/discovery.h#L426) |
| [`TryLoadPkcs11Key`](#mod-hsm-h) | 其它 | [`include/keel/hsm.h:17`](../include/keel/hsm.h#L17) |
| [`TryPhcNs`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:81`](../include/keel/pal/clock.h#L81) |
| [`TryTaiNs`](#mod-pal-clock-h) | 平台适配层（PAL） | [`include/keel/pal/clock.h:74`](../include/keel/pal/clock.h#L74) |
| [`TypeIdFrom`](#mod-context-h) | 执行与确定性 | [`include/keel/context.h:180`](../include/keel/context.h#L180) |
| [`UnmapDmaBuf`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:135`](../include/keel/device_handle.h#L135) |
| [`UnpackAndPublish`](#mod-net-byte-relay-h) | 其它 | [`include/keel/net/byte_relay.h:98`](../include/keel/net/byte_relay.h#L98) |
| [`UnregisterType`](#mod-cdr-h) | 类型与互操作 | [`include/keel/cdr.h:410`](../include/keel/cdr.h#L410) |
| [`UnwrapRtpsSecure`](#mod-net-rtps-sec-h) | 其它 | [`include/keel/net/rtps_sec.h:36`](../include/keel/net/rtps_sec.h#L36) |
| [`UserMulticastPort`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:280`](../include/keel/rtps.h#L280) |
| [`UserUnicastPort`](#mod-rtps-h) | 其它 | [`include/keel/rtps.h:286`](../include/keel/rtps.h#L286) |
| [`Validate`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:906`](../include/keel/deployment.h#L906) |
| [`Validate`](#mod-idl-h) | 类型与互操作 | [`include/keel/idl.h:422`](../include/keel/idl.h#L422) |
| [`Validate`](#mod-supervisor-config-h) | 安全与契约 | [`include/keel/supervisor_config.h:197`](../include/keel/supervisor_config.h#L197) |
| [`ValidateExecutors`](#mod-deployment-h) | 安全与契约 | [`include/keel/deployment.h:917`](../include/keel/deployment.h#L917) |
| [`ValidateText`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:20`](../include/keel/cli_ops.h#L20) |
| [`VerdictName`](#mod-e2e-h) | 数据面 | [`include/keel/e2e.h:593`](../include/keel/e2e.h#L593) |
| [`Verify`](#mod-discovery-h) | 数据面 | [`include/keel/discovery.h:352`](../include/keel/discovery.h#L352) |
| [`VerifyStatusName`](#mod-discovery-h) | 数据面 | [`include/keel/discovery.h:330`](../include/keel/discovery.h#L330) |
| [`WaitFence`](#mod-device-handle-h) | 其它 | [`include/keel/device_handle.h:150`](../include/keel/device_handle.h#L150) |
| [`WithDebugReaders`](#mod-dp-ring-h) | 数据面 | [`include/keel/dp/ring.h:97`](../include/keel/dp/ring.h#L97) |
| [`WrapRtpsSecure`](#mod-net-rtps-sec-h) | 其它 | [`include/keel/net/rtps_sec.h:20`](../include/keel/net/rtps_sec.h#L20) |
| [`WriteKeelRec`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:114`](../include/keel/cli_ops.h#L114) |
| [`WriteMcap`](#mod-cli-ops-h) | 其它 | [`include/keel/cli_ops.h:69`](../include/keel/cli_ops.h#L69) |

**常量 / 宏 / 类型别名索引（163）**

| 名称 | 种类 | 模块 | 位置 |
| --- | --- | --- | --- |
| [`Clock`](#mod-executor-h) | 类型别名 | 执行与确定性 | [`include/keel/executor.h:47`](../include/keel/executor.h#L47) |
| [`ComponentFactory`](#mod-runtime-h) | 类型别名 | 运行期装配 | [`include/keel/runtime.h:301`](../include/keel/runtime.h#L301) |
| [`DegradationSpec`](#mod-yaml-h) | 类型别名 | 配置与参数 | [`include/keel/yaml.h:255`](../include/keel/yaml.h#L255) |
| [`GateWaitFn`](#mod-graph-h) | 类型别名 | 执行与确定性 | [`include/keel/graph.h:1118`](../include/keel/graph.h#L1118) |
| [`Input`](#mod-config-api-h) | 常量 | 其它 | [`include/keel/config_api.h:17`](../include/keel/config_api.h#L17) |
| [`kAuthKeySize`](#mod-e2e-auth-h) | 常量 | 数据面 | [`include/keel/e2e_auth.h:104`](../include/keel/e2e_auth.h#L104) |
| [`kAuthMaxPayloadBytes`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:314`](../include/keel/deployment.h#L314) |
| [`kAuthTagSizeMac32`](#mod-e2e-auth-h) | 常量 | 数据面 | [`include/keel/e2e_auth.h:108`](../include/keel/e2e_auth.h#L108) |
| [`kAuthTagSizeMac64`](#mod-e2e-auth-h) | 常量 | 数据面 | [`include/keel/e2e_auth.h:109`](../include/keel/e2e_auth.h#L109) |
| [`kAuthTagSizeNone`](#mod-e2e-auth-h) | 常量 | 数据面 | [`include/keel/e2e_auth.h:107`](../include/keel/e2e_auth.h#L107) |
| [`kBuiltinEndpointParticipantMessageReader`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:243`](../include/keel/rtps.h#L243) |
| [`kBuiltinEndpointParticipantMessageWriter`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:242`](../include/keel/rtps.h#L242) |
| [`kBuiltinEndpointSetDiscovery`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:248`](../include/keel/rtps.h#L248) |
| [`kBuiltinEndpointSetSpdp`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:246`](../include/keel/rtps.h#L246) |
| [`kBuiltinMulticastOffset`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:259`](../include/keel/rtps.h#L259) |
| [`kBuiltinUnicastOffset`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:260`](../include/keel/rtps.h#L260) |
| [`kCallBadArgument`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:127`](../include/keel/service.h#L127) |
| [`kCallNoServer`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:132`](../include/keel/service.h#L132) |
| [`kCallNotOpen`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:128`](../include/keel/service.h#L128) |
| [`kCallPublishFailed`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:129`](../include/keel/service.h#L129) |
| [`kCallQueueFull`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:130`](../include/keel/service.h#L130) |
| [`kCallServerError`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:133`](../include/keel/service.h#L133) |
| [`kCallTooSmall`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:131`](../include/keel/service.h#L131) |
| [`kCallTypeMismatch`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:134`](../include/keel/service.h#L134) |
| [`kCallVersionMismatch`](#mod-service-h) | 常量 | 数据面 | [`include/keel/service.h:135`](../include/keel/service.h#L135) |
| [`kCdrRegistryAnchor`](#mod-dso-h) | 常量 | 其它 | [`include/keel/dso.h:48`](../include/keel/dso.h#L48) |
| [`kChaChaKeySize`](#mod-aead-h) | 常量 | 其它 | [`include/keel/aead.h:21`](../include/keel/aead.h#L21) |
| [`kCrcFieldSize`](#mod-e2e-h) | 常量 | 数据面 | [`include/keel/e2e.h:66`](../include/keel/e2e.h#L66) |
| [`kDataFieldsSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:167`](../include/keel/rtps.h#L167) |
| [`kDataInlineQosNone`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:178`](../include/keel/rtps.h#L178) |
| [`kDataPrefixSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:171`](../include/keel/rtps.h#L171) |
| [`kDebugReaderSlots`](#mod-dp-ring-h) | 常量 | 数据面 | [`include/keel/dp/ring.h:93`](../include/keel/dp/ring.h#L93) |
| [`kDefaultCpuThreshold`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:228`](../include/keel/deployment.h#L228) |
| [`kDefaultMaxEntries`](#mod-discovery-h) | 常量 | 数据面 | [`include/keel/discovery.h:99`](../include/keel/discovery.h#L99) |
| [`kDefaultThreadStackKb`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:749`](../include/keel/deployment.h#L749) |
| [`kDiscBuiltinEndpointParticipantAnnouncer`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:236`](../include/keel/rtps.h#L236) |
| [`kDiscBuiltinEndpointParticipantDetector`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:237`](../include/keel/rtps.h#L237) |
| [`kDiscBuiltinEndpointPublicationsAnnouncer`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:238`](../include/keel/rtps.h#L238) |
| [`kDiscBuiltinEndpointPublicationsDetector`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:239`](../include/keel/rtps.h#L239) |
| [`kDiscBuiltinEndpointSubscriptionsAnnouncer`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:240`](../include/keel/rtps.h#L240) |
| [`kDiscBuiltinEndpointSubscriptionsDetector`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:241`](../include/keel/rtps.h#L241) |
| [`kDomainIdGain`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:257`](../include/keel/rtps.h#L257) |
| [`KEEL_ABI_VERSION`](#mod-capi-h) | 宏 | 对外 C ABI | [`include/keel/capi.h:51`](../include/keel/capi.h#L51) |
| [`keel_cdr_codec`](#mod-capi-h) | 类型别名 | 对外 C ABI | [`include/keel/capi.h:344`](../include/keel/capi.h#L344) |
| [`KEEL_CONFIG_ERROR_BYTES`](#mod-capi-param-h) | 宏 | 对外 C ABI | [`include/keel/capi_param.h:53`](../include/keel/capi_param.h#L53) |
| [`KEEL_DMA_HEAP_IOCTL_ALLOC`](#mod-device-handle-h) | 宏 | 其它 | [`include/keel/device_handle.h:191`](../include/keel/device_handle.h#L191) |
| [`KEEL_DRM_IOCTL_MODE_CREATE_DUMB`](#mod-device-handle-h) | 宏 | 其它 | [`include/keel/device_handle.h:212`](../include/keel/device_handle.h#L212) |
| [`KEEL_DRM_IOCTL_MODE_DESTROY_DUMB`](#mod-device-handle-h) | 宏 | 其它 | [`include/keel/device_handle.h:213`](../include/keel/device_handle.h#L213) |
| [`KEEL_DRM_IOCTL_PRIME_HANDLE_TO_FD`](#mod-device-handle-h) | 宏 | 其它 | [`include/keel/device_handle.h:214`](../include/keel/device_handle.h#L214) |
| [`KEEL_FIELD`](#mod-idl-h) | 宏 | 类型与互操作 | [`include/keel/idl.h:529`](../include/keel/idl.h#L529) |
| [`keel_gauge`](#mod-capi-runtime-h) | 类型别名 | 对外 C ABI | [`include/keel/capi_runtime.h:378`](../include/keel/capi_runtime.h#L378) |
| [`keel_loan`](#mod-capi-h) | 类型别名 | 对外 C ABI | [`include/keel/capi.h:238`](../include/keel/capi.h#L238) |
| [`KEEL_MAX_DEPTH`](#mod-capi-h) | 宏 | 对外 C ABI | [`include/keel/capi.h:54`](../include/keel/capi.h#L54) |
| [`KEEL_MAX_NAME_BYTES`](#mod-capi-h) | 宏 | 对外 C ABI | [`include/keel/capi.h:60`](../include/keel/capi.h#L60) |
| [`KEEL_MAX_PAYLOAD_BYTES`](#mod-capi-h) | 宏 | 对外 C ABI | [`include/keel/capi.h:57`](../include/keel/capi.h#L57) |
| [`KEEL_MAX_SUBSCRIBERS`](#mod-capi-h) | 宏 | 对外 C ABI | [`include/keel/capi.h:63`](../include/keel/capi.h#L63) |
| [`keel_metrics`](#mod-capi-runtime-h) | 类型别名 | 对外 C ABI | [`include/keel/capi_runtime.h:374`](../include/keel/capi_runtime.h#L374) |
| [`keel_paramset`](#mod-capi-param-h) | 类型别名 | 对外 C ABI | [`include/keel/capi_param.h:56`](../include/keel/capi_param.h#L56) |
| [`KEEL_PORTS_ZERO_COPY_REASON`](#mod-ports-h) | 宏 | 数据面 | [`include/keel/ports.h:156`](../include/keel/ports.h#L156) |
| [`keel_publisher`](#mod-capi-h) | 类型别名 | 对外 C ABI | [`include/keel/capi.h:133`](../include/keel/capi.h#L133) |
| [`KEEL_REGISTER_COMPONENT`](#mod-config-api-h) | 宏 | 其它 | [`include/keel/config_api.h:34`](../include/keel/config_api.h#L34) |
| [`keel_scheduler`](#mod-capi-runtime-h) | 类型别名 | 对外 C ABI | [`include/keel/capi_runtime.h:69`](../include/keel/capi_runtime.h#L69) |
| [`keel_subscriber`](#mod-capi-h) | 类型别名 | 对外 C ABI | [`include/keel/capi.h:134`](../include/keel/capi.h#L134) |
| [`keel_supervisor`](#mod-capi-runtime-h) | 类型别名 | 对外 C ABI | [`include/keel/capi_runtime.h:229`](../include/keel/capi_runtime.h#L229) |
| [`keel_watchdog`](#mod-capi-runtime-h) | 类型别名 | 对外 C ABI | [`include/keel/capi_runtime.h:164`](../include/keel/capi_runtime.h#L164) |
| [`kEncapsulationHeaderSize`](#mod-cdr-h) | 常量 | 类型与互操作 | [`include/keel/cdr.h:153`](../include/keel/cdr.h#L153) |
| [`kEntityIdParticipant`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:216`](../include/keel/rtps.h#L216) |
| [`kEntityIdParticipantMessageReader`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:231`](../include/keel/rtps.h#L231) |
| [`kEntityIdParticipantMessageWriter`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:230`](../include/keel/rtps.h#L230) |
| [`kEntityIdSedpPublicationsReader`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:225`](../include/keel/rtps.h#L225) |
| [`kEntityIdSedpPublicationsWriter`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:224`](../include/keel/rtps.h#L224) |
| [`kEntityIdSedpSubscriptionsReader`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:227`](../include/keel/rtps.h#L227) |
| [`kEntityIdSedpSubscriptionsWriter`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:226`](../include/keel/rtps.h#L226) |
| [`kEntityIdSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:174`](../include/keel/rtps.h#L174) |
| [`kEntityIdSpdpReader`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:220`](../include/keel/rtps.h#L220) |
| [`kEntityIdSpdpWriter`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:219`](../include/keel/rtps.h#L219) |
| [`kEntityIdUnknown`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:181`](../include/keel/rtps.h#L181) |
| [`kGraphBinMagic`](#mod-graph-bin-h) | 常量 | 其它 | [`include/keel/graph_bin.h:19`](../include/keel/graph_bin.h#L19) |
| [`kGraphBinMagicV1`](#mod-graph-bin-h) | 常量 | 其它 | [`include/keel/graph_bin.h:17`](../include/keel/graph_bin.h#L17) |
| [`kGraphBinMagicV2`](#mod-graph-bin-h) | 常量 | 其它 | [`include/keel/graph_bin.h:18`](../include/keel/graph_bin.h#L18) |
| [`kHeaderSize`](#mod-e2e-h) | 常量 | 数据面 | [`include/keel/e2e.h:63`](../include/keel/e2e.h#L63) |
| [`kHeaderSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:160`](../include/keel/rtps.h#L160) |
| [`kKeepAllDepth`](#mod-qos-h) | 常量 | 数据面 | [`include/keel/qos.h:132`](../include/keel/qos.h#L132) |
| [`kKeySize`](#mod-aead-h) | 常量 | 其它 | [`include/keel/aead.h:18`](../include/keel/aead.h#L18) |
| [`kLetEpochName`](#mod-let-epoch-h) | 常量 | 其它 | [`include/keel/let_epoch.h:23`](../include/keel/let_epoch.h#L23) |
| [`kLoanCountersAnchor`](#mod-dso-h) | 常量 | 其它 | [`include/keel/dso.h:45`](../include/keel/dso.h#L45) |
| [`kLocatorKindUdpV4`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:450`](../include/keel/rtps.h#L450) |
| [`kLocatorKindUdpV6`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:451`](../include/keel/rtps.h#L451) |
| [`kLocatorSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:452`](../include/keel/rtps.h#L452) |
| [`kMaxCoreIndex`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:745`](../include/keel/deployment.h#L745) |
| [`kMaxEntriesLimit`](#mod-discovery-h) | 常量 | 数据面 | [`include/keel/discovery.h:101`](../include/keel/discovery.h#L101) |
| [`kMaxExecutorStackKb`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:723`](../include/keel/deployment.h#L723) |
| [`kMaxNameBytes`](#mod-discovery-h) | 常量 | 数据面 | [`include/keel/discovery.h:96`](../include/keel/discovery.h#L96) |
| [`kMaxNameLength`](#mod-discovery-h) | 常量 | 数据面 | [`include/keel/discovery.h:97`](../include/keel/discovery.h#L97) |
| [`kMaxNice`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:739`](../include/keel/deployment.h#L739) |
| [`kMaxNice`](#mod-scheduler-h) | 常量 | 执行与确定性 | [`include/keel/scheduler.h:129`](../include/keel/scheduler.h#L129) |
| [`kMaxPayloadSize`](#mod-e2e-h) | 常量 | 数据面 | [`include/keel/e2e.h:69`](../include/keel/e2e.h#L69) |
| [`kMaxRealtimePriority`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:727`](../include/keel/deployment.h#L727) |
| [`kMaxRealtimePriority`](#mod-scheduler-h) | 常量 | 执行与确定性 | [`include/keel/scheduler.h:133`](../include/keel/scheduler.h#L133) |
| [`kMaxServiceClients`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:1258`](../include/keel/deployment.h#L1258) |
| [`kMaxServiceNameBytes`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:1260`](../include/keel/deployment.h#L1260) |
| [`kMaxServicePayloadBytes`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:1259`](../include/keel/deployment.h#L1259) |
| [`kMaxThreadStackKb`](#mod-scheduler-h) | 常量 | 执行与确定性 | [`include/keel/scheduler.h:125`](../include/keel/scheduler.h#L125) |
| [`kMinDeadlineRuntimeNs`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:735`](../include/keel/deployment.h#L735) |
| [`kMinDeadlineRuntimeNs`](#mod-pal-rt-h) | 常量 | 平台适配层（PAL） | [`include/keel/pal/rt.h:156`](../include/keel/pal/rt.h#L156) |
| [`kMinExecutorStackKb`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:719`](../include/keel/deployment.h#L719) |
| [`kMinFrameSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:184`](../include/keel/rtps.h#L184) |
| [`kMinNice`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:738`](../include/keel/deployment.h#L738) |
| [`kMinNice`](#mod-scheduler-h) | 常量 | 执行与确定性 | [`include/keel/scheduler.h:128`](../include/keel/scheduler.h#L128) |
| [`kMinRealtimePriority`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:726`](../include/keel/deployment.h#L726) |
| [`kMinThreadStackKb`](#mod-scheduler-h) | 常量 | 执行与确定性 | [`include/keel/scheduler.h:124`](../include/keel/scheduler.h#L124) |
| [`kNativeSchedDeadline`](#mod-pal-rt-h) | 常量 | 平台适配层（PAL） | [`include/keel/pal/rt.h:150`](../include/keel/pal/rt.h#L150) |
| [`kNonceSize`](#mod-aead-h) | 常量 | 其它 | [`include/keel/aead.h:19`](../include/keel/aead.h#L19) |
| [`kParticipantIdGain`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:258`](../include/keel/rtps.h#L258) |
| [`kPidBuiltinEndpointSet`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:388`](../include/keel/rtps.h#L388) |
| [`kPidDefaultMulticastLocator`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:386`](../include/keel/rtps.h#L386) |
| [`kPidDefaultUnicastLocator`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:382`](../include/keel/rtps.h#L382) |
| [`kPidDomainId`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:379`](../include/keel/rtps.h#L379) |
| [`kPidExpectsInlineQos`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:385`](../include/keel/rtps.h#L385) |
| [`kPidMetatrafficMulticastLocator`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:384`](../include/keel/rtps.h#L384) |
| [`kPidMetatrafficUnicastLocator`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:383`](../include/keel/rtps.h#L383) |
| [`kPidMustUnderstandFlag`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:392`](../include/keel/rtps.h#L392) |
| [`kPidPad`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:376`](../include/keel/rtps.h#L376) |
| [`kPidParticipantGuid`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:387`](../include/keel/rtps.h#L387) |
| [`kPidParticipantLeaseDuration`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:378`](../include/keel/rtps.h#L378) |
| [`kPidProtocolVersion`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:380`](../include/keel/rtps.h#L380) |
| [`kPidSentinel`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:377`](../include/keel/rtps.h#L377) |
| [`kPidVendorId`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:381`](../include/keel/rtps.h#L381) |
| [`kPidVendorSpecificFlag`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:391`](../include/keel/rtps.h#L391) |
| [`kPluginAbi`](#mod-runtime-h) | 常量 | 运行期装配 | [`include/keel/runtime.h:385`](../include/keel/runtime.h#L385) |
| [`kPortBase`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:256`](../include/keel/rtps.h#L256) |
| [`kServiceChannelDepth`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:1257`](../include/keel/deployment.h#L1257) |
| [`kServiceHeaderBytes`](#mod-deployment-h) | 常量 | 安全与契约 | [`include/keel/deployment.h:1256`](../include/keel/deployment.h#L1256) |
| [`kSmAckNack`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:20`](../include/keel/net/rtps_session.h#L20) |
| [`kSmDataFrag`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:25`](../include/keel/net/rtps_session.h#L25) |
| [`kSmGap`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:22`](../include/keel/net/rtps_session.h#L22) |
| [`kSmHeartbeat`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:21`](../include/keel/net/rtps_session.h#L21) |
| [`kSmHeartbeatFrag`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:27`](../include/keel/net/rtps_session.h#L27) |
| [`kSmInfoDst`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:24`](../include/keel/net/rtps_session.h#L24) |
| [`kSmInfoTs`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:23`](../include/keel/net/rtps_session.h#L23) |
| [`kSmNackFrag`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:26`](../include/keel/net/rtps_session.h#L26) |
| [`kSmPad`](#mod-net-rtps-session-h) | 常量 | 其它 | [`include/keel/net/rtps_session.h:19`](../include/keel/net/rtps_session.h#L19) |
| [`kSmSecBody`](#mod-net-rtps-sec-h) | 常量 | 其它 | [`include/keel/net/rtps_sec.h:17`](../include/keel/net/rtps_sec.h#L17) |
| [`kSmSecPostfix`](#mod-net-rtps-sec-h) | 常量 | 其它 | [`include/keel/net/rtps_sec.h:18`](../include/keel/net/rtps_sec.h#L18) |
| [`kSmSecPrefix`](#mod-net-rtps-sec-h) | 常量 | 其它 | [`include/keel/net/rtps_sec.h:16`](../include/keel/net/rtps_sec.h#L16) |
| [`kSomeipHeaderBytes`](#mod-net-someip-h) | 常量 | 其它 | [`include/keel/net/someip.h:15`](../include/keel/net/someip.h#L15) |
| [`kSomeipMaxDatagram`](#mod-net-someip-h) | 常量 | 其它 | [`include/keel/net/someip.h:16`](../include/keel/net/someip.h#L16) |
| [`kSomeipSdPort`](#mod-net-someip-h) | 常量 | 其它 | [`include/keel/net/someip.h:14`](../include/keel/net/someip.h#L14) |
| [`kSomeipTpChunk`](#mod-net-someip-h) | 常量 | 其它 | [`include/keel/net/someip.h:49`](../include/keel/net/someip.h#L49) |
| [`kSomeipTpFlag`](#mod-net-someip-h) | 常量 | 其它 | [`include/keel/net/someip.h:47`](../include/keel/net/someip.h#L47) |
| [`kSomeipTpHeaderBytes`](#mod-net-someip-h) | 常量 | 其它 | [`include/keel/net/someip.h:48`](../include/keel/net/someip.h#L48) |
| [`kSubmessageHeaderSize`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:163`](../include/keel/rtps.h#L163) |
| [`kSubmessageIdData`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:157`](../include/keel/rtps.h#L157) |
| [`kTagSize`](#mod-aead-h) | 常量 | 其它 | [`include/keel/aead.h:20`](../include/keel/aead.h#L20) |
| [`kUnscheduledNode`](#mod-graph-h) | 常量 | 执行与确定性 | [`include/keel/graph.h:172`](../include/keel/graph.h#L172) |
| [`kUserMulticastOffset`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:261`](../include/keel/rtps.h#L261) |
| [`kUserUnicastOffset`](#mod-rtps-h) | 常量 | 其它 | [`include/keel/rtps.h:262`](../include/keel/rtps.h#L262) |
| [`Output`](#mod-config-api-h) | 常量 | 其它 | [`include/keel/config_api.h:20`](../include/keel/config_api.h#L20) |
| [`Param`](#mod-config-api-h) | 类型别名 | 其它 | [`include/keel/config_api.h:23`](../include/keel/config_api.h#L23) |
| [`ParamClock`](#mod-param-2pc-h) | 类型别名 | 其它 | [`include/keel/param_2pc.h:28`](../include/keel/param_2pc.h#L28) |
| [`PluginAbiFn`](#mod-runtime-h) | 类型别名 | 运行期装配 | [`include/keel/runtime.h:619`](../include/keel/runtime.h#L619) |
| [`PluginLayoutFn`](#mod-runtime-h) | 类型别名 | 运行期装配 | [`include/keel/runtime.h:620`](../include/keel/runtime.h#L620) |
| [`PluginRegisterFn`](#mod-runtime-h) | 类型别名 | 运行期装配 | [`include/keel/runtime.h:621`](../include/keel/runtime.h#L621) |

<a id="group-dataplane"></a>
## 模块：数据面

> 通道、环形缓冲、类型化端口、QoS、E2E、多写者汇聚、服务发现与同步 RPC——数据路径上的全部构件。

<a id="mod-channel-h"></a>
### include/keel/channel.h

[`include/keel/channel.h`](../include/keel/channel.h) · 2558 行 · 3 枚举 · 6 类 · 86 方法 · 1 函数

> Keel 核心 API：通道、发布者、订阅者。

<a id="e-keel-delivery"></a>
#### enum keel::Delivery

**位置**：[`include/keel/channel.h:75`](../include/keel/channel.h#L75)

投递语义。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kLatest` | 只保留最新；慢读者会跳过中间帧（可丢） |
| `kQueue` | 不覆盖未消费的槽；写者在环满处等待（可靠、可原地借用） |
| `kDropOldest` | 写者不阻塞；只丢还没被借用的最旧槽。全部借出时返回 kFull |

<a id="e-keel-recoverypolicy"></a>
#### enum keel::RecoveryPolicy

**位置**：[`include/keel/channel.h:82`](../include/keel/channel.h#L82)

同名段已经存在时 `Publisher::Create` 的行为。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kFailIfExists` | 严格 O_EXCL：名字存在就失败（旧行为） |
| `kReclaimDeadWriter` | 段头记录的写者进程已死则接管旧段（默认） |

<a id="e-keel-integrity"></a>
#### enum keel::Integrity

**位置**：[`include/keel/channel.h:100`](../include/keel/channel.h#L100)

槽位完整性校验（CRC-32C，见 docs/71-ring-integrity.md）。

解决的是 docs/52 的 F02：不接 e2e::Checker 的消费者会把位翻转后的载荷静默
交付。打开后，环层在发布时记一次 CRC、在读取/借用时校验一次，坏帧返回
dp::ReadStatus::kCorrupt，不再交给调用方（且 kCorrupt 时调用方缓冲区不被写）。

默认 kOff：关闭时布局与热路径与旧实现逐字节一致（不多一条指令）；打开时每槽
多 4 B（段长增加 AlignUp(depth × 4, 64)），每帧多两次 CRC（发布一次、读取一次）。
代价实测见 docs/71 §4——64 B@10 kHz 可忽略（0.01% 单核），64 KB@10 kHz 是 4.6%
单核。文档里有"什么时候该开"的具体判据。

通道两端必须一致：不一致时 Subscriber::Open / 接管式 Publisher::Create 直接
失败，不会"降级成不校验"。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOff` | 不存 CRC、不校验（默认） |
| `kOn` | 每槽存 CRC-32C，发布时写、读取/借用时验 |

<a id="s-keel-channeloptions"></a>
#### struct keel::ChannelOptions

**位置**：[`include/keel/channel.h:105`](../include/keel/channel.h#L105)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 唯一名，用作共享内存段名 | [`L106`](../include/keel/channel.h#L106) |
| `size_t payload_bytes = 64` | 单条最大尺寸 | [`L107`](../include/keel/channel.h#L107) |
| `size_t depth = 8` | 槽位数，必须是 2 的幂 | [`L108`](../include/keel/channel.h#L108) |
| `size_t max_subscribers = 4` | 读者槽位上限 | [`L109`](../include/keel/channel.h#L109) |
| `Delivery delivery = Delivery::kLatest` | — | [`L110`](../include/keel/channel.h#L110) |
| `uint64_t lease_timeout_ns = 200ull * 1000 * 1000` | 读者失联判定 | [`L111`](../include/keel/channel.h#L111) |
| `e2e::AuthMode auth = e2e::AuthMode::kNone` | 帧认证模式（`e2e::AuthMode`）。默认 kNone = 与加认证之前逐字节一致。<br><br>开启后：槽位里是 `[12 B e2e 头][载荷][tag]`，写端签名、读端验签，验签失败<br>丢弃并计数。模式**参与段布局**，所以两端必须一致（否则 Open 阶段就失败）。 | [`L117`](../include/keel/channel.h#L117) |
| `const std::byte* auth_key = nullptr` | 认证密钥：**恰好 16 B**（SipHash 的 128 位密钥），**不拥有**。<br><br>调用方必须保证这 16 字节在 Publisher/Subscriber 存活期间有效：<br>`Authenticator::Create` 只是把它读成 k0/k1 存进自己（之后不再引用指针）。<br><br>为什么是"注入指针"而不是"从环境变量/文件读"：密钥来源是装配策略<br>（docs/62 §4 明确禁止把密钥写进部署图），本层只声明数据类型。生产路径用<br>`context.h` 的 `AuthKeyring`（Context::Build 注入）；测试/单进程应用直接<br>指着一段 16 字节常量即可。<br><br>`auth == kNone` 时必须留空：给了密钥却选 kNone 是"以为自己在保护这路流量"<br>的典型写法，Create/Open 会拒绝，而不是悄悄丢掉密钥。 | [`L131`](../include/keel/channel.h#L131) |
| `size_t auth_key_size = 0` | — | [`L132`](../include/keel/channel.h#L132) |
| `const std::byte* auth_prev_key = nullptr` | 上一把钥（轮换窗口）。空 = 只认 `auth_key`。不拥有，生命周期与 `auth_key` 相同。 | [`L135`](../include/keel/channel.h#L135) |
| `size_t auth_prev_key_size = 0` | — | [`L136`](../include/keel/channel.h#L136) |
| `bool auth_key_id = false` | 为 true 时标签前多 1 字节 key id，并进入 MAC。默认 false：线格式与旧版相同。 | [`L139`](../include/keel/channel.h#L139) |
| `uint8_t auth_key_id_value = 0` | — | [`L140`](../include/keel/channel.h#L140) |
| `uint64_t auth_boot_epoch = 0` | 非 0 时混进 MAC、不写到线上。进程重启后换一个值，旧帧验签失败。 | [`L143`](../include/keel/channel.h#L143) |
| `uint32_t poison_after = 0` | 连续多少次损坏或验签失败后锁存毒化。0 = 不锁存（单次 kCorrupt 仍按原语义返回）。 | [`L146`](../include/keel/channel.h#L146) |
| `bool header = false` | 槽内固定消息头。默认关：线格式与加头之前逐字节一致。<br>打开后槽位前缀 24 字节：t_capture_ns、clock_id、payload_len、seq。<br>短帧按 payload_len 截断，不再把上一帧的尾巴当成数据。<br>可与 auth 同开。线格式是 [可选 24 B 头][载荷][可选 tag]，tag 覆盖头和载荷。<br>auth == none 且 header == false 时，槽内布局与旧通道逐字节相同。 | [`L153`](../include/keel/channel.h#L153) |
| `uint32_t clock_id = 0` | — | [`L154`](../include/keel/channel.h#L154) |
| `uint64_t (*now_ns)() = nullptr` | 采集时钟。空 = steady_clock。测试注入 SimClock 的 Now。 | [`L156`](../include/keel/channel.h#L156) |
| `Integrity integrity = Integrity::kOff` | 槽位完整性校验（CRC-32C）。默认 kOff = 与关闭之前逐字节一致。<br>打开后槽位不变（仍是 `payload_bytes + 认证开销`），段尾多一块<br>`AlignUp(depth × 4, 64)` 的 CRC 数组；两端必须一致。 | [`L161`](../include/keel/channel.h#L161) |
| `uint64_t deadline_ns = 0` | QoS 投递约束。0 表示不启用。lifespan 非 0 时 header 必须打开。 | [`L164`](../include/keel/channel.h#L164) |
| `uint64_t lifespan_ns = 0` | — | [`L165`](../include/keel/channel.h#L165) |
| `uint64_t chain_deadline_ns = 0` | — | [`L166`](../include/keel/channel.h#L166) |
| `bool replay_retained = false` | transient_local：新订阅者从环里还留着的最旧一帧读起。 | [`L168`](../include/keel/channel.h#L168) |
| `bool notify = false` | 发布后合并唤醒订阅者。默认关：热路径不碰信号量。 | [`L170`](../include/keel/channel.h#L170) |
| `bool hugepage = false` | 用 hugetlb 2 MB 页映射段。默认关。打开后映射失败即创建失败。 | [`L172`](../include/keel/channel.h#L172) |
| `bool encrypt = false` | 载荷加密（ChaCha20-Poly1305）。默认关。打开后与 Loan、帧认证互斥；<br>缺 16 B 密钥创建失败。密钥不进 YAML。 | [`L175`](../include/keel/channel.h#L175) |
| `const std::byte* encrypt_key = nullptr` | — | [`L176`](../include/keel/channel.h#L176) |
| `size_t encrypt_key_size = 0` | — | [`L177`](../include/keel/channel.h#L177) |

<a id="c-keel-publisher"></a>
#### class keel::Publisher

**位置**：[`include/keel/channel.h:462`](../include/keel/channel.h#L462)

发布端。单线程使用（数据面是单写者）。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`class keel::Publisher::Loan`](#c-keel-publisher-loan) | [`L472`](../include/keel/channel.h#L472) |
| [`struct keel::Publisher::LoanStats`](#s-keel-publisher-loanstats) | [`L1050`](../include/keel/channel.h#L1050) |

**方法**

##### `Publisher() = default`

[`L554`](../include/keel/channel.h#L554)

##### `~Publisher()`

[`L555`](../include/keel/channel.h#L555)

##### `Publisher(Publisher&&) noexcept = default`

[`L557`](../include/keel/channel.h#L557)

##### `Publisher& operator=(Publisher&& other) noexcept`

[`L560`](../include/keel/channel.h#L560)

不能 `= default`：被覆盖的那份状态里可能还有一笔未完成的 loan，必须先
把存活标志关掉并记一笔，否则旧 Loan 之后会去 Discard 一个已释放的 Ring。

##### `Publisher(const Publisher&) = delete`

[`L588`](../include/keel/channel.h#L588)

##### `Publisher& operator=(const Publisher&) = delete`

[`L589`](../include/keel/channel.h#L589)

##### `static std::optional<Publisher> Create( const ChannelOptions& opts, RecoveryPolicy policy = RecoveryPolicy::kReclaimDeadWriter, std::string* error = nullptr)`

[`L603`](../include/keel/channel.h#L603)

创建发布者。

默认策略 `kReclaimDeadWriter`：如果同名段还在、但段头记录的写者进程
已经死了（SIGKILL / `_exit` 没跑析构），就接管这个段——保留 `latest_seq`
与读者槽位，已经映射的订阅者继续工作。写者还活着时仍然严格失败，
所以"两个写进程抢同一个环只有一个成功"的 O_EXCL 语义不变。

接管不重置环：死写者停在"写入中"的那个槽位会被接管者的下一笔
Publish/BeginLoan 原地覆盖（序号没推进，读者从来看不到它）。

`error`（可选）拿到的是一句能直接定位的失败原因。认证通道最常见的一条是
"对端 auth 与本端不同"——它由段头布局反推出来（见 `detail::LayoutMismatchText`）。

##### `bool reclaimed() const`

[`L764`](../include/keel/channel.h#L764)

本对象是不是通过接管一个"写者已死"的旧段创建的（诊断/测试用）。

##### `e2e::AuthMode auth_mode() const`

[`L767`](../include/keel/channel.h#L767)

本通道的帧认证模式（kNone = 裸载荷）。

##### `size_t slot_bytes() const`

[`L770`](../include/keel/channel.h#L770)

环槽位的真实字节数（认证通道比 payload_bytes 多 12 + tag）。

##### `uint64_t auth_seal_failures() const`

[`L774`](../include/keel/channel.h#L774)

签名失败次数（**装配期就该是 0**：Seal 只会在形状不自洽/对象无效时失败）。
统计的是"写端根本没签出去"的帧——不是读端拒绝，读端拒绝在 Subscriber 侧。

##### `bool Publish(const void* data, size_t len)`

[`L778`](../include/keel/channel.h#L778)

发布一条。返回 false 表示环满（仅 `kQueue`）或载荷超限——
两者对生产者意味着不同的处置（重试 vs 改代码），需要区分时用 `PublishEx`。

##### `bool PublishPadded(const void* data, size_t len)`

[`L784`](../include/keel/channel.h#L784)

定长 none 通道要求写满槽位。产品路径若手里只有实际字节数，在这里补零再发。
header / 认证通道仍按实际长度走 `Publish`。

##### `void ArmLogicalHold()`

[`L805`](../include/keel/channel.h#L805)

LET 同进程发布门控：PublishEx 先留在本对象，ReleaseLogicalHold 才进环。

##### `bool ReleaseLogicalHold()`

[`L812`](../include/keel/channel.h#L812)

##### `uint64_t oversize_rejects() const`

[`L823`](../include/keel/channel.h#L823)

##### `void SetPublishHook(std::function<bool(const void*, size_t)> hook)`

[`L825`](../include/keel/channel.h#L825)

##### `void ClearPublishHook()`

[`L828`](../include/keel/channel.h#L828)

##### `dp::PublishStatus PublishEx(const void* data, size_t len)`

[`L830`](../include/keel/channel.h#L830)

##### `std::optional<Loan> LoanSlot(size_t size)`

[`L895`](../include/keel/channel.h#L895)

预留一个槽位直接写入（发布侧零拷贝）。

成功时返回的 `Loan` 持有段内载荷的可写指针：写进去的字节就是读者将看到的
字节，**不经过任何 memcpy**。写完调用 `Commit` 发布；不要就 `Discard`
（或直接让 `Loan` 析构，等价于 Discard）。

失败返回 nullopt：载荷超限 / 环满（仅 kQueue）/ 已有一笔未完成的 loan /
句柄无效。需要区分原因时用 `LoanSlotEx`。

同一 Publisher 同时只允许一笔未完成的 loan——序号只能从 latest_seq 推导，
两笔并存的 loan 会算出同一个槽位（docs/26-loan.md §4）。

##### `dp::LoanStatus LoanSlotEx(size_t size, Loan* out)`

[`L912`](../include/keel/channel.h#L912)

`LoanSlot` 的显式版本：返回具体状态，不用猜 nullopt 的含义。
`out` 上若已有一笔未完成的 loan，会先被放弃（RAII 语义）。

**认证通道上恒返回 `kInvalidArgument`**：标签必须覆盖最终字节，而
`Publisher::Loan` 在 Commit 时没有"写了多少载荷"的信息（它发布整个槽位），
所以无法在不回读载荷的前提下签出一帧。要么走 `Publish`（多一次 memcpy），
要么给 Loan 增加显式长度——那是另一个 API 变更，见 docs/72 §6。

##### `bool Commit(Loan& loan)`

[`L967`](../include/keel/channel.h#L967)

提交：把刚预留的槽位发布出去（写稳定标记 + 推进 seq + 通知读者）。
之后 `loan` 失效（`valid()` 为 false）；重复提交返回 false。

##### `dp::LoanStatus CommitWholeSlot(Loan& loan)`

[`L971`](../include/keel/channel.h#L971)

C ABI 的 loan 提交整槽：`size` 只约束调用方打算写多少，帧长度仍是槽位。
无消息头的定长槽若按短长度清尾，调用方写进 `capacity` 的后半段会被抹掉。

##### `dp::LoanStatus CommitEx(Loan& loan)`

[`L978`](../include/keel/channel.h#L978)

##### `void Discard(Loan& loan)`

[`L1042`](../include/keel/channel.h#L1042)

放弃：槽位作废，不推进 seq，读者读不到这一帧。幂等（重复调用无副作用）。

##### `bool pending_loan() const`

[`L1045`](../include/keel/channel.h#L1045)

是否有一笔未完成的 loan（诊断 / 断言用）。

##### `static LoanStats loan_stats() noexcept`

[`L1060`](../include/keel/channel.h#L1060)

##### `static uint64_t abandoned_loans() noexcept`

[`L1074`](../include/keel/channel.h#L1074)

泄漏诊断：Publisher 被销毁时还没提交的 loan 笔数（进程内累计）。

##### `uint64_t published() const`

[`L1078`](../include/keel/channel.h#L1078)

##### `size_t subscribers() const`

[`L1079`](../include/keel/channel.h#L1079)

##### `const std::string& name() const`

[`L1080`](../include/keel/channel.h#L1080)

##### `size_t payload_bytes() const`

[`L1081`](../include/keel/channel.h#L1081)

##### `Delivery delivery() const`

[`L1082`](../include/keel/channel.h#L1082)

##### `bool header_enabled() const`

[`L1083`](../include/keel/channel.h#L1083)

##### `bool valid() const`

[`L1084`](../include/keel/channel.h#L1084)

##### `dp::Ring* ring()`

[`L1086`](../include/keel/channel.h#L1086)

<a id="c-keel-publisher-loan"></a>
##### class keel::Publisher::Loan

**位置**：[`include/keel/channel.h:472`](../include/keel/channel.h#L472)

发布侧零拷贝的写句柄（Loan）。

有效区间：`LoanSlot` 成功返回 → `Commit` / `Discard` / 析构。
**未提交就析构等价于 Discard**（docs/09-code-quality.md 里"未 Commit 直接
析构等于放弃"的约定），不需要额外的 try/catch 或 goto 清理。

只能移动、不能拷贝；移动后源句柄失效。`data` 指向段内载荷，写进去的
字节就是读者将看到的字节。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::byte* data = nullptr` | 可写载荷（段内地址，零拷贝） | [`L474`](../include/keel/channel.h#L474) |
| `size_t capacity = 0` | 可写字节数，等于通道的 payload_bytes | [`L475`](../include/keel/channel.h#L475) |

**方法**

###### `Loan() = default`

[`L477`](../include/keel/channel.h#L477)

###### `Loan(const Loan&) = delete`

[`L478`](../include/keel/channel.h#L478)

###### `Loan& operator=(const Loan&) = delete`

[`L479`](../include/keel/channel.h#L479)

###### `Loan(Loan&& other) noexcept`

[`L480`](../include/keel/channel.h#L480)

###### `Loan& operator=(Loan&& other) noexcept`

[`L481`](../include/keel/channel.h#L481)

###### `~Loan()`

[`L488`](../include/keel/channel.h#L488)

###### `uint64_t seq() const noexcept`

[`L491`](../include/keel/channel.h#L491)

这笔 loan 提交后会得到的序号（尚未发布时 latest_seq 仍是它）。

###### `bool valid() const noexcept`

[`L494`](../include/keel/channel.h#L494)

句柄还能提交：既没 Commit/Discard，宿主也还活着。

###### `bool owner_alive() const noexcept`

[`L500`](../include/keel/channel.h#L500)

宿主 Publisher 是否还在（诊断用）。泄漏的 loan 在宿主销毁后返回 false，
此时 `data` 指向的映射已经消失，只能读这两个标志，不能再读写载荷。

<a id="s-keel-publisher-loanstats"></a>
##### struct keel::Publisher::LoanStats

**位置**：[`include/keel/channel.h:1050`](../include/keel/channel.h#L1050)

进程内累计的 loan 计数（跨通道、跨 Publisher，不跨进程）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t created = 0` | — | [`L1051`](../include/keel/channel.h#L1051) |
| `uint64_t committed = 0` | — | [`L1052`](../include/keel/channel.h#L1052) |
| `uint64_t discarded = 0` | 显式 Discard + 析构自动放弃 | [`L1053`](../include/keel/channel.h#L1053) |
| `uint64_t abandoned = 0` | Publisher 析构时仍未完成（泄漏） | [`L1054`](../include/keel/channel.h#L1054) |
| `uint64_t leaked = 0` | Loan 比 Publisher 活得久 | [`L1055`](../include/keel/channel.h#L1055) |
| `uint64_t invalidated = 0` | 被 Publish 作废 | [`L1056`](../include/keel/channel.h#L1056) |
| `uint64_t stale = 0` | 提交被拒 | [`L1057`](../include/keel/channel.h#L1057) |

<a id="c-keel-subscriber"></a>
#### class keel::Subscriber

**位置**：[`include/keel/channel.h:1274`](../include/keel/channel.h#L1274)

订阅端。每个订阅者独占一个线程。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Subscriber::AuthStats`](#s-keel-subscriber-authstats) | [`L1945`](../include/keel/channel.h#L1945) |

**方法**

##### `Subscriber() = default`

[`L1276`](../include/keel/channel.h#L1276)

##### `~Subscriber()`

[`L1283`](../include/keel/channel.h#L1283)

析构时归还读者槽位。不归还的话，反复创建/销毁订阅者会耗尽
max_subscribers（槽位只能靠租约超时回收）。

注意 `attached_`：Open 失败时 `reader_` 还是默认值 0，
若无条件 detach 会把**别人的** 0 号槽释放掉——失败的 Open 必须无副作用。

##### `Subscriber(Subscriber&& other) noexcept`

[`L1285`](../include/keel/channel.h#L1285)

##### `Subscriber& operator=(Subscriber&& other) noexcept`

[`L1332`](../include/keel/channel.h#L1332)

##### `Subscriber(const Subscriber&) = delete`

[`L1383`](../include/keel/channel.h#L1383)

##### `Subscriber& operator=(const Subscriber&) = delete`

[`L1384`](../include/keel/channel.h#L1384)

##### `void Close()`

[`L1387`](../include/keel/channel.h#L1387)

显式归还槽位（析构时自动调用）。调用后本对象不再可用。

##### `static std::optional<Subscriber> Open(const ChannelOptions& opts, std::string* error = nullptr)`

[`L1395`](../include/keel/channel.h#L1395)

应用订阅者。只占用 `[0, max_subscribers)`，满了就失败，不会去抢调试槽。

##### `static std::optional<Subscriber> OpenDebug(const ChannelOptions& opts, std::string* error = nullptr)`

[`L1402`](../include/keel/channel.h#L1402)

调试读者。只占用预留的尾部槽位，读路径固定按最新一帧采样（不排空 queue）。
槽位用完返回空；析构或 `Close` 之后名额可以再挂。

##### `static std::optional<Subscriber> OpenSeat(const ChannelOptions& opts, bool debug, std::string* error)`

[`L1415`](../include/keel/channel.h#L1415)

打开订阅端（只映射已存在的段，不建段）。

`error`（可选）拿到能直接定位的失败原因：认证通道上最常见的是"对端 auth
与本端不同"——本函数会从段头记录的槽位大小反推对端模式（`InferPeerAuth`），
于是"一端开、一端没开"在**第一帧之前**就被点名，而不是表现成"能跑但一帧
都收不到"（docs/72 §4）。

##### `dp::ReadStatus Wait(uint64_t timeout_ns, void* out, size_t out_len, uint64_t* out_seq = nullptr, size_t* out_bytes = nullptr)`

[`L1582`](../include/keel/channel.h#L1582)

等到一次合并唤醒，然后按原语义 Read。notify 关闭时直接 Read。

##### `bool poisoned() const`

[`L1608`](../include/keel/channel.h#L1608)

拷出读取。按通道投递语义分派：
  kLatest → 读最新一条（慢读者平滑跳过中间帧）
  kQueue  → 按序读下一条（被覆盖的帧返回 kTorn）

认证通道上：`out_len` 必须 &gt;= `payload_bytes`（与 kNone 路径同口径，保证
帧不会因为"读完才发现装不下"而丢），返回的是**验签通过后的载荷**。
验签失败返回 `kTorn`（帧不可用）并把 `auth_rejections()` 加一：调用方按
"这一帧不能交付"处理，绝不要把它当成"没有新帧"（kEmpty）重试。
`out_bytes`（可选）：实际写进 `out` 的字节数。
  - 认证通道：帧里声明的**载荷长度**（可以小于 `payload_bytes`，0 合法）；
  - kNone 通道：`slot_bytes`（= `payload_bytes`；环里没有长度字段，交出来
    的就是整个槽位），与加认证之前完全一致。

##### `bool WaitNotify(uint64_t timeout_ns)`

[`L1611`](../include/keel/channel.h#L1611)

等到 notify 或超时。不消费帧。notify 关闭时查 HasUnread，不睡固定切片。

##### `bool HasUnread() const`

[`L1639`](../include/keel/channel.h#L1639)

有尚未消费的帧。不推进游标，给跨进程门控等待用。

##### `bool header_enabled() const`

[`L1646`](../include/keel/channel.h#L1646)

##### `const detail::MessageHeader& last_header() const`

[`L1649`](../include/keel/channel.h#L1649)

最近一次成功 Read 的消息头。header 关闭时全 0。

##### `uint64_t deadline_misses() const`

[`L1651`](../include/keel/channel.h#L1651)

##### `uint64_t lifespan_drops() const`

[`L1652`](../include/keel/channel.h#L1652)

##### `uint64_t chain_deadline_misses() const`

[`L1653`](../include/keel/channel.h#L1653)

##### `bool KeepDelivered()`

[`L1656`](../include/keel/channel.h#L1656)

交付前的 lifespan 丢弃。返回 false 表示这一帧已丢掉，调用方应再读下一帧。

##### `void BeginLetFreeze()`

[`L1659`](../include/keel/channel.h#L1659)

LET 读时冻结：本拍只交付 tick 开始时已经在环里的下一帧。

##### `void EndLetFreeze()`

[`L1689`](../include/keel/channel.h#L1689)

##### `dp::ReadStatus Read(void* out, size_t out_len, uint64_t* out_seq = nullptr, size_t* out_bytes = nullptr)`

[`L1696`](../include/keel/channel.h#L1696)

##### `dp::ReadStatus ReadDispatched(bool latest, void* out, size_t out_len, uint64_t* out_seq, size_t* out_bytes)`

[`L1724`](../include/keel/channel.h#L1724)

##### `dp::ReadStatus ReadNext(void* out, size_t out_len, uint64_t* out_seq = nullptr, size_t* out_bytes = nullptr)`

[`L1744`](../include/keel/channel.h#L1744)

显式按序读下一条，忽略通道语义（kLatest 通道上也可用）。

##### `dp::ReadStatus ReadLatest(void* out, size_t out_len, uint64_t* out_seq = nullptr, size_t* out_bytes = nullptr)`

[`L1766`](../include/keel/channel.h#L1766)

显式读最新一条，忽略通道语义。

##### `dp::ReadStatus Borrow(const void** out, size_t* out_len, uint64_t* out_seq = nullptr)`

[`L1792`](../include/keel/channel.h#L1792)

原地借用（零拷贝）。借出期间钉住槽位，写者不能覆盖这一槽。

认证通道上先**原地验签**再交付：返回的指针指向载荷（跳过 12 B e2e 头），
长度是帧里声明的载荷长度。验签失败时归还槽位并返回 `kTorn` + 计数，
绝不把未认证的字节交出去。

##### `void ServeFrozen(const void* data, size_t len, uint64_t seq)`

[`L1884`](../include/keel/channel.h#L1884)

##### `void ServeFrozenEmpty()`

[`L1897`](../include/keel/channel.h#L1897)

##### `void ClearServeFrozen()`

[`L1905`](../include/keel/channel.h#L1905)

##### `void Release()`

[`L1912`](../include/keel/channel.h#L1912)

##### `size_t payload_bytes() const`

[`L1932`](../include/keel/channel.h#L1932)

##### `Delivery delivery() const`

[`L1933`](../include/keel/channel.h#L1933)

##### `size_t slot_bytes() const`

[`L1935`](../include/keel/channel.h#L1935)

环槽位的真实字节数（认证通道比 payload_bytes 多 12 + tag）。

##### `e2e::AuthMode auth_mode() const`

[`L1936`](../include/keel/channel.h#L1936)

##### `const std::string& name() const`

[`L1937`](../include/keel/channel.h#L1937)

##### `bool valid() const`

[`L1938`](../include/keel/channel.h#L1938)

##### `uint32_t id() const`

[`L1939`](../include/keel/channel.h#L1939)

##### `AuthStats auth_stats() const`

[`L1964`](../include/keel/channel.h#L1964)

##### `uint64_t auth_rejections() const`

[`L1973`](../include/keel/channel.h#L1973)

被认证层拒绝的帧数（= `auth_stats().rejected()`）。

<a id="s-keel-subscriber-authstats"></a>
##### struct keel::Subscriber::AuthStats

**位置**：[`include/keel/channel.h:1945`](../include/keel/channel.h#L1945)

认证计数（单调递增；只在认证通道上有意义，kNone 通道恒为 0）。

**`rejected()` 是 fail-closed 的证据**：声明了认证的通道收到无标签帧、
伪造帧、或用错密钥的帧，一律进这里，绝不回退 kNone、绝不交付载荷。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t accepted = 0` | 验签通过并交付的帧。 | [`L1947`](../include/keel/channel.h#L1947) |
| `uint64_t rejected_bad_length = 0` | 帧长度/形状不自洽：e2e 头声明的载荷超过通道 payload_bytes，或"帧 + tag"<br>放不进槽位。合法的对端不可能发出这种帧——它意味着对端按另一套布局在写，<br>或者有人改了 length 字段。 | [`L1951`](../include/keel/channel.h#L1951) |
| `uint64_t rejected_bad_tag = 0` | 标签对不上：伪造帧 / 篡改 / **两端密钥不一致** / **无标签帧**。<br><br>为什么"无标签帧"也落在这里而不是单列一类：认证帧的长度由 e2e 头的<br>length 字段给出，所以"没有标签的帧"与"标签字段是垃圾的帧"在**长度上<br>完全不可区分**（槽位里那 8 个字节本来就存在，只是内容不是合法标签）。<br>区分它们需要额外元数据，而多一种可伪造的元数据只会扩大攻击面。结论：<br>两者都在 Verify 处被拒，都算 bad_tag，都 fail-closed——这正是<br>tests/channel_auth_test.cc 的 `UntaggedFrameRejected` 钉住的行为。 | [`L1960`](../include/keel/channel.h#L1960) |

**方法**

###### `uint64_t rejected() const`

[`L1961`](../include/keel/channel.h#L1961)

<a id="fn-channel-h"></a>
#### 自由函数（1）

##### `std::string AuthDiagnosis(const Subscriber::AuthStats& stats, e2e::AuthMode mode)`

[`L2528`](../include/keel/channel.h#L2528)

认证计数的诊断文案：把"收不到帧"翻译成"最可能是什么"。

现场最容易犯的错是把"认证全丢"当成超时/网络问题去查（docs/72 §4）。这里给出
三条按"能排除什么"排序的判据：
  1. `accepted == 0 && rejected_bad_tag > 0`：布局是对上的（否则 Open 阶段就
     失败了），但一帧都验不过 → 最可能是**两端密钥不一致**（换钥没同刻完成 /
     供应流程给错钥），其次才是有人在同一段里注入伪造帧；
  2. `accepted == 0 && rejected_bad_length > 0`：对端按**另一套布局**在写
     （模式/载荷大小不一致），或长度字段被改过；
  3. `accepted > 0 && rejected() > 0`：正常流量与坏帧并存 → 按安全事件处理
     （计数 + DTC + Supervisor），不要只当线路噪声（docs/62 §7.3 第 2 条）。

<a id="mod-dp-ring-h"></a>
### include/keel/dp/ring.h

[`include/keel/dp/ring.h`](../include/keel/dp/ring.h) · 526 行 · 4 枚举 · 6 类 · 45 方法 · 2 函数 · 1 常量

> Keel 数据面：单写者广播环（SPMC），**偏移量布局**，可直接落在共享内存段上。

<a id="e-keel-dp-overwrite"></a>
#### enum keel::dp::Overwrite

**位置**：[`include/keel/dp/ring.h:39`](../include/keel/dp/ring.h#L39)

**取值**

| 取值 | 说明 |
| --- | --- |
| `kForbid` | queue 语义：不覆盖未消费的槽，环满返回 kFull |
| `kAllow` | latest 语义：允许覆盖，读者靠 seqlock 发现撕裂 |
| `kDropOldest` | 不阻塞；丢掉还没被借用的最旧槽。全部借出时返回 kFull |

<a id="e-keel-dp-publishstatus"></a>
#### enum keel::dp::PublishStatus

**位置**：[`include/keel/dp/ring.h:45`](../include/keel/dp/ring.h#L45)

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | — |
| `kPayloadTooLarge` | — |
| `kPayloadShort` | 定长通道要求写满 payload_bytes；短写会在槽尾留下上一帧 |
| `kFull` | — |
| `kNotInitialized` | — |
| `kPoisoned` | — |

<a id="e-keel-dp-readstatus"></a>
#### enum keel::dp::ReadStatus

**位置**：[`include/keel/dp/ring.h:54`](../include/keel/dp/ring.h#L54)

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | — |
| `kEmpty` | — |
| `kTooSmall` | — |
| `kTorn` | 帧还没写完（标记仍是奇数），或读拷贝期间被写者覆盖：**暂时性竞争**，重试即可。 |
| `kNotInitialized` | — |
| `kCorrupt` | 帧已经写完、标记也稳定，但内容与发布时记下的 CRC-32C 不符：**数据坏了**。<br><br>**不能**与 kTorn 合并：撕裂是"还没写完"（重试），损坏是"写完了但内容错了"<br>（该报警 / 上报 DTC）。两者在 `RingHeader` 里分别计数（torn / corrupt）。<br>仅在开启槽位完整性校验时出现；kCorrupt 时调用方的 out 缓冲区**一个字节都<br>不会被写**（校验发生在拷贝之前），所以不存在"返回 kCorrupt 但坏数据已经<br>躺进 out"的静默通道。 |
| `kPoisoned` | 通道已被毒化锁存：连续损坏或认证失败达到阈值之后，后续读写都返回它，<br>不再把后面的槽位当成好数据。与单次 kCorrupt 不同，重试不会自己恢复。 |

<a id="e-keel-dp-loanstatus"></a>
#### enum keel::dp::LoanStatus

**位置**：[`include/keel/dp/ring.h:79`](../include/keel/dp/ring.h#L79)

发布侧两阶段写（Loan）的状态码。

前五个由 `Ring` 产生，后三个由通道层（`Publisher`）补上。两层共用一套枚举，
调用方拿到状态后不需要再做一次映射——这也是为什么它不叫 `BeginLoanStatus`：
预留在 Ring、提交在 Publisher，而用户只关心"这一笔 loan 到底怎么了"。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | — |
| `kBusy` | 已有一笔未完成的 loan（同一写者同时只允许一笔，见 BeginLoan） |
| `kPayloadTooLarge` | size &gt; slot_size |
| `kFull` | 仅 queue 语义：环满（槽位仍被读者占着） |
| `kNotInitialized` | Ring / Publisher 未就绪 |
| `kStale` | 句柄失效：重复提交 / 已被放弃 / 被 Publish 作废 / 属于别的环 |
| `kOwnerGone` | 宿主 Publisher 已销毁（只比共享存活记录，不解引用旧 Ring） |
| `kInvalidArgument` | out == nullptr |

<a id="s-keel-dp-ringlayout"></a>
#### struct keel::dp::RingLayout

**位置**：[`include/keel/dp/ring.h:181`](../include/keel/dp/ring.h#L181)

段内布局计算。所有字段都是字节偏移，不含指针。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t slot_count` | — | [`L182`](../include/keel/dp/ring.h#L182) |
| `size_t slot_size` | — | [`L183`](../include/keel/dp/ring.h#L183) |
| `size_t max_readers` | — | [`L184`](../include/keel/dp/ring.h#L184) |
| `bool integrity` | 槽位是否带 CRC-32C。由构造参数决定；跨进程时必须与段头一致。 | [`L186`](../include/keel/dp/ring.h#L186) |
| `size_t off_header` | — | [`L188`](../include/keel/dp/ring.h#L188) |
| `size_t off_readers` | — | [`L189`](../include/keel/dp/ring.h#L189) |
| `size_t off_marks` | — | [`L190`](../include/keel/dp/ring.h#L190) |
| `size_t off_payload` | — | [`L191`](../include/keel/dp/ring.h#L191) |
| `size_t off_crc` | 每槽 4 B 的 CRC 数组起点；`integrity == false` 时为 0（段里根本没有这块）。<br><br>**放在载荷之后**：关闭校验时 off_header/off_readers/off_marks/off_payload<br>及 total_bytes 与旧布局完全相同，已有段、已有预算数字都不动。 | [`L196`](../include/keel/dp/ring.h#L196) |
| `size_t total_bytes` | — | [`L197`](../include/keel/dp/ring.h#L197) |

<a id="s-keel-dp-writeloan"></a>
#### struct keel::dp::WriteLoan

**位置**：[`include/keel/dp/ring.h:230`](../include/keel/dp/ring.h#L230)

两阶段写的句柄（`Ring::BeginLoan` 的产物）。

**不落段**：它只在写者进程里存在，因此可以带指针。段内只写 seqlock 标记与
latest_seq —— 读者看不到这个结构，也就不可能读到本进程的地址。

`owner` 只用于归属校验（指针比较），任何路径都不会解引用它：一个被
Publisher 重建过的旧句柄必须能被安全拒绝，而不是先崩溃。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const Ring* owner = nullptr` | — | [`L231`](../include/keel/dp/ring.h#L231) |
| `std::byte* data = nullptr` | 指向段内载荷，可直接写 | [`L232`](../include/keel/dp/ring.h#L232) |
| `size_t capacity = 0` | 可写字节数（= slot_size） | [`L233`](../include/keel/dp/ring.h#L233) |
| `uint64_t seq = 0` | 这笔 loan 将发布的序号 | [`L234`](../include/keel/dp/ring.h#L234) |
| `size_t index = 0` | 槽位下标（= seq & (slot_count - 1)） | [`L235`](../include/keel/dp/ring.h#L235) |

<a id="s-keel-dp-readerslot"></a>
#### struct keel::dp::ReaderSlot

**位置**：[`include/keel/dp/ring.h:239`](../include/keel/dp/ring.h#L239)

每个读者独占一页；内部所有字段由它自己的线程写。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::atomic<uint64_t> cursor` | — | [`L240`](../include/keel/dp/ring.h#L240) |
| `std::atomic<uint64_t> lease_ns` | — | [`L241`](../include/keel/dp/ring.h#L241) |
| `std::atomic<uint32_t> state` | — | [`L242`](../include/keel/dp/ring.h#L242) |
| `std::atomic<uint32_t> pad` | — | [`L243`](../include/keel/dp/ring.h#L243) |

<a id="s-keel-dp-ringheader"></a>
#### struct keel::dp::RingHeader

**位置**：[`include/keel/dp/ring.h:253`](../include/keel/dp/ring.h#L253)

段头。`magic` 最后写入，作为"初始化完成"的标志。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::atomic<uint64_t> magic` | — | [`L254`](../include/keel/dp/ring.h#L254) |
| `std::atomic<uint32_t> version` | — | [`L255`](../include/keel/dp/ring.h#L255) |
| `std::atomic<uint32_t> slot_count` | — | [`L256`](../include/keel/dp/ring.h#L256) |
| `std::atomic<uint32_t> slot_size` | — | [`L257`](../include/keel/dp/ring.h#L257) |
| `std::atomic<uint32_t> max_readers` | — | [`L258`](../include/keel/dp/ring.h#L258) |
| `std::atomic<uint64_t> latest_seq` | — | [`L259`](../include/keel/dp/ring.h#L259) |
| `std::atomic<uint64_t> readers_epoch` | — | [`L260`](../include/keel/dp/ring.h#L260) |
| `std::atomic<uint64_t> torn` | — | [`L261`](../include/keel/dp/ring.h#L261) |
| `std::atomic<uint64_t> evicted` | — | [`L262`](../include/keel/dp/ring.h#L262) |
| `std::atomic<uint64_t> lease_timeout_ns` | — | [`L263`](../include/keel/dp/ring.h#L263) |
| `std::atomic<uint64_t> writer_pid` | 写者进程 pid。0 = 未记录（旧版本段 / 非发布者创建的段）。<br>在 magic 之前写入：别的进程一旦看到有效 magic，就一定能读到写者身份。 | [`L266`](../include/keel/dp/ring.h#L266) |
| `std::atomic<uint32_t> integrity` | 槽位完整性校验：1 = 每槽带 4 B CRC-32C，0 = 不校验。旧段/未初始化为 0。<br>与 magic 同一套顺序：看到有效 magic 时该字段已经落段。 | [`L269`](../include/keel/dp/ring.h#L269) |
| `std::atomic<uint32_t> poisoned` | 毒化锁存：0 = 健康，1 = 已锁存。旧段这个字段本来就是 0，布局不变。 | [`L271`](../include/keel/dp/ring.h#L271) |
| `std::atomic<uint64_t> corrupt` | 读者检出 kCorrupt 的累计次数（跨进程）。torn 是竞争，corrupt 是数据错误，<br>两者分开计数，告警路径才不会把"写者太快"当成"数据坏了"。 | [`L274`](../include/keel/dp/ring.h#L274) |
| `std::atomic<uint32_t> app_readers` | 参与队列水位的应用读者数。下标 `[0, app_readers)` 是应用槽，<br>`[app_readers, max_readers)` 是调试槽。0 只会出现在未写完的段头上，<br>读侧把它当成"全部都是应用读者"（与 v3 之前的环一致）。 | [`L278`](../include/keel/dp/ring.h#L278) |
| `std::atomic<uint32_t> notify` | 1 = 本段启用发布后唤醒。两端必须一致。 | [`L280`](../include/keel/dp/ring.h#L280) |
| `std::atomic<uint32_t> notify_pending` | 合并唤醒：0 到 1 时发布端才 sem_post 一次。 | [`L282`](../include/keel/dp/ring.h#L282) |

<a id="c-keel-dp-ring"></a>
#### class keel::dp::Ring

**位置**：[`include/keel/dp/ring.h:289`](../include/keel/dp/ring.h#L289)

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::dp::Ring::SegmentInfo`](#s-keel-dp-ring-segmentinfo) | [`L322`](../include/keel/dp/ring.h#L322) |

**方法**

##### `Ring(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity = false, size_t app_readers = 0, bool hugepage = false)`

[`L298`](../include/keel/dp/ring.h#L298)

段内自建（进程内使用）。内存由 Ring 自己分配。

`integrity == true` 时每个槽位多存一个 4 B 的 CRC-32C（段长增加
AlignUp(slot_count × 4, 64) 字节），Publish/CommitLoan 写、Read*/Borrow 验。
默认关闭：关闭时布局与热路径与旧实现逐字节一致（零开销）。
`app_readers == 0` 表示全部槽位都是应用读者。通道段传入更小的值，
尾部 `max_readers - app_readers` 个槽位留给调试读者。

##### `Ring(void* base, size_t bytes, size_t slot_count, size_t slot_size, size_t max_readers, bool init, uint64_t writer_pid = 0, bool integrity = false, size_t app_readers = 0, bool hugepage = false)`

[`L307`](../include/keel/dp/ring.h#L307)

挂到外部内存（共享内存段）。`bytes` 必须等于 ComputeLayout(...).total_bytes。
`init` 为 true 时初始化；为 false 时校验 magic 后直接使用。

`integrity` 必须与段头记录的值一致：布局由它决定，不一致时算出来的偏移
（尤其是 CRC 数组位置）就是错的。init=false 且与段头不符时 abort——这与
现有的"bytes 不足就 abort"同一口径，把错配挡在第一次读写之前。

##### `~Ring()`

[`L311`](../include/keel/dp/ring.h#L311)

##### `Ring(const Ring&) = delete`

[`L312`](../include/keel/dp/ring.h#L312)

##### `Ring& operator=(const Ring&) = delete`

[`L313`](../include/keel/dp/ring.h#L313)

##### `static size_t RequiredBytes(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity = false, bool hugepage = false)`

[`L315`](../include/keel/dp/ring.h#L315)

##### `static SegmentInfo Inspect(const void* base, size_t bytes)`

[`L336`](../include/keel/dp/ring.h#L336)

只读段头，不构造对象、不改任何状态。`bytes` 至少要有 `detail::kHeaderSize`。

##### `bool initialized() const`

[`L338`](../include/keel/dp/ring.h#L338)

##### `void SetLeaseTimeout(uint64_t ns)`

[`L343`](../include/keel/dp/ring.h#L343)

##### `size_t slot_count() const`

[`L344`](../include/keel/dp/ring.h#L344)

##### `size_t slot_size() const`

[`L345`](../include/keel/dp/ring.h#L345)

##### `uint64_t latest_seq() const`

[`L346`](../include/keel/dp/ring.h#L346)

##### `uint64_t torn_count() const`

[`L347`](../include/keel/dp/ring.h#L347)

##### `uint64_t evicted_count() const`

[`L348`](../include/keel/dp/ring.h#L348)

##### `uint64_t corrupt_count() const`

[`L350`](../include/keel/dp/ring.h#L350)

读者检出 kCorrupt 的累计次数（跨进程）。&gt; 0 就是"有人交付过坏帧"的证据。

##### `bool integrity() const`

[`L352`](../include/keel/dp/ring.h#L352)

本环是否启用槽位完整性校验（与段头一致）。

##### `uint64_t writer_pid() const`

[`L356`](../include/keel/dp/ring.h#L356)

段头记录的写者进程 id（0 = 未记录/旧段）。跨进程的崩溃回收靠它判断
"上一任写者是否还活着"；普通数据通路不读它。

##### `bool poisoned() const`

[`L359`](../include/keel/dp/ring.h#L359)

毒化锁存（跨进程，存在段头）。一旦置位，调用方应停止交付后续帧。

##### `void MarkPoisoned()`

[`L360`](../include/keel/dp/ring.h#L360)

##### `bool ClaimWriter(uint64_t expected, uint64_t desired)`

[`L366`](../include/keel/dp/ring.h#L366)

认领写者身份：仅当段内 writer_pid 仍等于 `expected` 时改成 `desired`。

两个监管进程同时接管一个死写者的段时，CAS 保证只有一个成功——另一个
必须放弃，否则又变成两个写者。返回 false 也表示段未初始化 / desired==0。

##### `PublishStatus Publish(const void* data, size_t len, Overwrite policy, uint64_t* out_seq = nullptr)`

[`L373`](../include/keel/dp/ring.h#L373)

一次发布。开启完整性校验时，在 seqlock 的"写入中"区间内顺带算一次
CRC-32C（覆盖**整个槽位** slot_size 字节，即读者会读到的全部字节），
存在槽位旁的 CRC 数组里，然后才 release 稳定标记。

##### `LoanStatus BeginLoan(size_t len, Overwrite policy, WriteLoan* out)`

[`L399`](../include/keel/dp/ring.h#L399)

---------------------------------------------------------- 写侧两阶段（Loan）

把一次发布拆成"预留 + 提交"两段，让调用方**直接写进槽位**，省掉一次
全帧 memcpy。seqlock 的处理是：

  BeginLoan   : 把 marks[idx] 置成 (seq&lt;&lt;1)|1（"写入中"），再做一次写屏障，
                然后才把指针交出去。此后读者看这个槽位一律 kTorn。
  调用方写载荷: 直接写 *loan.data，环不参与。
  CommitLoan  : marks[idx] 置 (seq&lt;&lt;1)（release），latest_seq 前进（release）。
                **序号在这里才推进**，所以读者在此之前根本不会尝试读这一帧。
                开启完整性校验时，CRC 也**在这里**算（此时调用方才刚写完载荷，
                BeginLoan 时数据还不存在，提前算等于算半截）。
                BeginLoan 不再把整槽清零。无长度的 CommitLoan 表示调用方写满了
                整个槽。CommitLoan(loan, len) 在 len 小于槽长时只把尾部清成 0，
                读者仍按整槽读取，长度不写入段布局。
  DiscardLoan : 什么都不发；latest_seq 不动，标记停在"写入中"（该槽位内容
                已经脏了，恢复旧标记等于把半截数据当旧帧发布）。

同一 Ring 同时只允许一笔未完成的 loan：序号由 latest_seq 推导，两笔并存的
loan 会算到同一个槽位上。第二笔返回 kBusy，而不是 UB。

与 Publish 交错调用：成功的 Publish 会把开着的 loan 作废（槽位已被新内容
覆盖），之后的 CommitLoan 返回 kStale。

##### `LoanStatus CommitLoan(const WriteLoan& loan)`

[`L401`](../include/keel/dp/ring.h#L401)

调用方已经写满 `loan.capacity`。不清理槽位。

##### `LoanStatus CommitLoan(const WriteLoan& loan, size_t len)`

[`L404`](../include/keel/dp/ring.h#L404)

只发布前 `len` 字节。`len < slot_size` 时把 `[len, slot_size)` 清成 0，
读者按整槽读到的尾部就是 0。`len == slot_size` 与无长度的重载相同。

##### `LoanStatus DiscardLoan(const WriteLoan& loan)`

[`L405`](../include/keel/dp/ring.h#L405)

##### `bool loan_open() const`

[`L408`](../include/keel/dp/ring.h#L408)

是否有未完成的 loan（写者本地状态，不跨进程）。

##### `uint64_t loans_discarded() const`

[`L410`](../include/keel/dp/ring.h#L410)

被放弃的 loan 笔数（写者本地诊断计数）。

##### `uint64_t loans_invalidated() const`

[`L412`](../include/keel/dp/ring.h#L412)

被 Publish 作废的 loan 笔数（交错使用的证据）。

##### `std::optional<uint32_t> AttachReader()`

[`L416`](../include/keel/dp/ring.h#L416)

##### `std::optional<uint32_t> AttachDebugReader()`

[`L419`](../include/keel/dp/ring.h#L419)

挂上一个调试读者。只占用 `[app_readers, max_readers)`，不参与队列水位。
没有预留名额、或名额都占着时返回空。正常退出要 `DetachReader`，槽位才能复用。

##### `void DetachReader(uint32_t reader)`

[`L421`](../include/keel/dp/ring.h#L421)

主动释放读者槽位（正常退出时调用，避免耗尽 max_readers）。

##### `size_t attached_readers() const`

[`L423`](../include/keel/dp/ring.h#L423)

已挂上的读者数（握手与诊断用）。

##### `void Touch(uint32_t reader)`

[`L424`](../include/keel/dp/ring.h#L424)

##### `ReadStatus ReadLatest(uint32_t reader, void* out, size_t out_len, uint64_t* out_seq = nullptr)`

[`L427`](../include/keel/dp/ring.h#L427)

拷出读取。开启完整性校验时**先校验段内数据、再拷贝**：kCorrupt 时 out 一个
字节都不会被写；kCorrupt/kTorn 都会推进游标（否则读者会永远卡在坏帧上）。

##### `ReadStatus ReadNext(uint32_t reader, void* out, size_t out_len, uint64_t* out_seq = nullptr)`

[`L428`](../include/keel/dp/ring.h#L428)

##### `ReadStatus BorrowNext(uint32_t reader, const void** out, size_t* out_len, uint64_t* out_seq = nullptr)`

[`L440`](../include/keel/dp/ring.h#L440)

原地借用下一条（零拷贝）。**只能在 `kForbid` 通道上使用**：
借出期间游标不前进，水位因此会挡住写者，槽位不会被覆盖。
用完必须调用 `ReleaseBorrow`，否则写者会在环满处等待（或该读者被租约驱逐）。

开启完整性校验时，借用返回前会**原地**重算一次 CRC（只读一遍、不拷贝），
不匹配返回 kCorrupt。`kForbid` 下槽位在整个借用期被水位钉住，所以这次校验
对整段借用期都有效；`kAllow` 下借用本来就不安全（内容随时可能被覆盖），
此时的校验只是借用时刻的快照。

返回的指针指向段内载荷，仅在 `ReleaseBorrow` 之前有效。

##### `void ReleaseBorrow(uint32_t reader)`

[`L444`](../include/keel/dp/ring.h#L444)

归还借用：游标前进一条，写者恢复可写。

##### `void RewindToRetained(uint32_t reader)`

[`L447`](../include/keel/dp/ring.h#L447)

晚加入者从环里还留着的最旧一帧读起。已经被覆盖的样本不重放。

##### `uint64_t dropped_frames() const`

[`L450`](../include/keel/dp/ring.h#L450)

本写者因为 drop_oldest 推进过的读者游标次数。不进段头，不改变旧段布局。

##### `uint64_t reader_cursor(uint32_t reader) const`

[`L452`](../include/keel/dp/ring.h#L452)

##### `void SetNotify(bool on)`

[`L453`](../include/keel/dp/ring.h#L453)

##### `bool notify_enabled() const`

[`L454`](../include/keel/dp/ring.h#L454)

##### `bool ArmNotify()`

[`L455`](../include/keel/dp/ring.h#L455)

##### `void ClearNotify()`

[`L456`](../include/keel/dp/ring.h#L456)

##### `uint32_t* NotifyWord()`

[`L457`](../include/keel/dp/ring.h#L457)

<a id="s-keel-dp-ring-segmentinfo"></a>
##### struct keel::dp::Ring::SegmentInfo

**位置**：[`include/keel/dp/ring.h:322`](../include/keel/dp/ring.h#L322)

段内实际布局（从段头读，**不是**调用方算出来的那份）。
跨进程打开时必须用它校验，否则错配的订阅者会按错误 stride 静默读垃圾。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool valid = false` | — | [`L323`](../include/keel/dp/ring.h#L323) |
| `size_t slot_count = 0` | — | [`L324`](../include/keel/dp/ring.h#L324) |
| `size_t slot_size = 0` | — | [`L325`](../include/keel/dp/ring.h#L325) |
| `size_t max_readers = 0` | — | [`L326`](../include/keel/dp/ring.h#L326) |
| `size_t app_readers = 0` | 参与水位的应用读者数。0 = 段头没写这个字段，调用方按 max_readers 理解。 | [`L328`](../include/keel/dp/ring.h#L328) |
| `bool integrity = false` | 段头记录的完整性校验开关。打开时每个槽位多 4 B CRC，段也更大。 | [`L330`](../include/keel/dp/ring.h#L330) |
| `uint64_t writer_pid = 0` | 段头记录的写者进程 id（0 = 没有记录，例如旧版本段）。 | [`L332`](../include/keel/dp/ring.h#L332) |

<a id="fn-dp-ring-h"></a>
#### 自由函数（2）

##### `size_t WithDebugReaders(size_t app_readers)`

[`L97`](../include/keel/dp/ring.h#L97)

通道段的读者槽位数：应用订阅者 + 调试名额。溢出时返回 size_t 最大值，
调用方按"装不下"处理。

##### `RingLayout ComputeLayout(size_t slot_count, size_t slot_size, size_t max_readers, bool integrity = false, bool hugepage = false)`

[`L200`](../include/keel/dp/ring.h#L200)

<a id="const-dp-ring-h"></a>
#### 常量（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kDebugReaderSlots = 2` | 通道段在应用订阅者之外预留的调试读者数。只给监视器临时挂上，不参与队列水位。<br>原始 `Ring`（测试里按精确读者数自建的那份）不自动加这块：调用方把<br>`app_readers` 留成 0 时，全部槽位仍是应用读者。 | [`L93`](../include/keel/dp/ring.h#L93) |

<a id="mod-dp-ring-impl-h"></a>
### include/keel/dp/ring_impl.h

[`include/keel/dp/ring_impl.h`](../include/keel/dp/ring_impl.h) · 745 行

> Ring 的内联实现。

本文件没有新增公开声明。

（45 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-qos-h"></a>
### include/keel/qos.h

[`include/keel/qos.h`](../include/keel/qos.h) · 289 行 · 3 枚举 · 3 类 · 4 方法 · 4 函数 · 1 常量

> Keel QoS 契约模型与两端兼容性判定（header-only）。

<a id="e-keel-reliability"></a>
#### enum keel::Reliability

**位置**：[`include/keel/qos.h:33`](../include/keel/qos.h#L33)

可靠性：样本丢了要不要重传。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kBestEffort` | 不重传；丢就丢了 |
| `kReliable` | 重传直到送达或超时 |

<a id="e-keel-durability"></a>
#### enum keel::Durability

**位置**：[`include/keel/qos.h:39`](../include/keel/qos.h#L39)

持久性：晚加入的订阅者能不能收到加入之前的历史样本。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kVolatile` | 只投递给已存在的订阅者 |
| `kTransientLocal` | 发布者保留历史，晚加入者可以补收（地图、标定） |

<a id="e-keel-history"></a>
#### enum keel::History

**位置**：[`include/keel/qos.h:45`](../include/keel/qos.h#L45)

历史：保留多少样本。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kKeepLast` | 只保留最近 depth 条 |
| `kKeepAll` | 保留全部未消费样本（深度无界） |

<a id="s-keel-qos"></a>
#### struct keel::Qos

**位置**：[`include/keel/qos.h:52`](../include/keel/qos.h#L52)

一条通道的两端 QoS 声明。默认值是最弱的一档（best_effort / volatile /
keep_last(1)），与 DDS 的默认一致：不声明就不承诺任何东西。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Reliability reliability = Reliability::kBestEffort` | — | [`L53`](../include/keel/qos.h#L53) |
| `Durability durability = Durability::kVolatile` | — | [`L54`](../include/keel/qos.h#L54) |
| `History history = History::kKeepLast` | — | [`L55`](../include/keel/qos.h#L55) |
| `size_t depth = 1` | 仅 keep_last 有意义：保留的样本条数 | [`L56`](../include/keel/qos.h#L56) |
| `uint64_t deadline_ns = 0` | 期望的最大发布间隔；0 = 不设 | [`L57`](../include/keel/qos.h#L57) |
| `uint64_t lifespan_ns = 0` | 样本最大有效期；0 = 无限 | [`L58`](../include/keel/qos.h#L58) |
| `uint64_t liveliness_ns = 0` | 发布者存活租期；0 = 不设 | [`L59`](../include/keel/qos.h#L59) |

**方法**

##### `static Qos Sensor()`

[`L61`](../include/keel/qos.h#L61)

##### `static Qos Control()`

[`L68`](../include/keel/qos.h#L68)

##### `static Qos Derived()`

[`L76`](../include/keel/qos.h#L76)

##### `static Qos TransientLocal()`

[`L83`](../include/keel/qos.h#L83)

<a id="s-keel-incompatibility"></a>
#### struct keel::Incompatibility

**位置**：[`include/keel/qos.h:102`](../include/keel/qos.h#L102)

一条两端不兼容。field 是稳定的字段名（测试与日志按它断言），detail 给人看。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string field` | "reliability" / "durability" / "deadline" ... | [`L103`](../include/keel/qos.h#L103) |
| `std::string detail` | 人类可读，含两端取值 | [`L104`](../include/keel/qos.h#L104) |

<a id="s-keel-channelparams"></a>
#### struct keel::ChannelParams

**位置**：[`include/keel/qos.h:135`](../include/keel/qos.h#L135)

从 QoS 推导出数据面需要的通道参数（depth、delivery 的 bool 形式）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t depth = 1` | — | [`L136`](../include/keel/qos.h#L136) |
| `bool queue_semantics = false` | true 时用 kQueue（环满则背压） | [`L137`](../include/keel/qos.h#L137) |
| `bool drop_oldest = false` | best_effort + keep_last：丢最旧的未借用槽 | [`L138`](../include/keel/qos.h#L138) |

<a id="fn-qos-h"></a>
#### 自由函数（4）

##### `bool DeadlineMissed(uint64_t previous_publish_ns, uint64_t now_ns, uint64_t deadline_ns)`

[`L94`](../include/keel/qos.h#L94)

deadline 超期只用于上报。返回 true 表示该记一笔，不在这里重传。

##### `std::vector<Incompatibility> CheckCompatibility(const Qos& offered, const Qos& requested)`

[`L120`](../include/keel/qos.h#L120)

判定 offered 能否满足 requested（DDS 的 Requested/Offered 兼容性）。

规则（与 docs §4.3 / §5.3 一致，检查顺序固定为 reliability → durability →
deadline → liveliness → history → depth）：

  reliability  requested=reliable 而 offered=best_effort
  durability   requested=transient_local 而 offered=volatile
  deadline     requested&gt;0 且 offered==0（无限期）或 offered&gt;requested
  liveliness   同 deadline
  history      requested=keep_all 而 offered=keep_last
  depth        requested.depth &gt; offered.depth

返回空表示兼容；允许多条不兼容同时返回（一次报全，避免修一条重启一次）。

##### `std::string ToString(const Qos& q)`

[`L124`](../include/keel/qos.h#L124)

把 QoS 转成一行摘要（诊断用）。字段名与 Qos 成员一致，时间统一为纳秒整数，
不做单位换算：日志里 grep 得到，也不会出现 1.5e+07 这种看不清的写法。

##### `ChannelParams ToChannelParams(const Qos& q)`

[`L161`](../include/keel/qos.h#L161)

把 QoS 投影到数据面通道参数。

  depth            keep_last → max(1, q.depth)（0 视为未声明，环不允许 0 槽）；
                   keep_all  → kKeepAllDepth（无界哨兵）
  queue_semantics  reliable / keep_all / transient_local 任一成立 → true

`queue_semantics` 为 true 表示数据面必须用 kQueue（不覆盖未消费的槽、写者在满处
等待）。reliable 要求不丢样本；keep_all 要求不覆盖历史；transient_local 要求
历史留得住——三者都只能是 kQueue。`drop_oldest` 为 true 时 best_effort + keep_last
走丢最旧未借用槽，不再投影成 kLatest。

这个投影是**有损**的，下列语义不进入 ChannelParams：
  - deadline / liveliness：需要在事件层（超期告警、失联检测）另行落实；
  - lifespan：需要在投递前按样本时间戳丢弃，ChannelParams 表达不了；
  - durability 的晚加入者历史回放：kQueue 只保证"不覆盖"，不保证发现层会把
    历史样本重放给新订阅者；
  - reliability 的跨机重传：进程内通道恒可靠，跨机由传输层负责。

depth 是**逻辑深度**，不是环的槽位数：数据面要求 slot_count 是 2 的幂
（include/keel/dp/ring.h），装配器仍需用 deploy::RoundUpPow2 取整。

<a id="const-qos-h"></a>
#### 常量（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kKeepAllDepth = std::numeric_limits<size_t>::max()` | keep_all 在数据面上的映射值（哨兵）。<br><br>keep_all 语义上要求"保留全部历史"，深度无上界；而数据面的环必须定长。这里用<br>size_t 最大值表示"无界"，调用方看到它必须显式拒绝或给出部署上限，**不能**直接<br>拿去建环。用哨兵而不是报错，是因为 ChannelParams 没有错误通道，且 header-only<br>层不应替调用方决定"拒绝启动"还是"截断到某个上限"。 | [`L132`](../include/keel/qos.h#L132) |

<a id="mod-e2e-h"></a>
### include/keel/e2e.h

[`include/keel/e2e.h`](../include/keel/e2e.h) · 701 行 · 2 枚举 · 3 类 · 3 方法 · 9 函数 · 3 常量

> Keel 端到端（E2E）校验：CRC-32C + 单调序号 + DataID。

<a id="e-keel-e2e-crc32ckernel"></a>
#### enum keel::e2e::Crc32cKernel

**位置**：[`include/keel/e2e.h:55`](../include/keel/e2e.h#L55)

CRC-32C 实现选择：只影响"用哪条路径算"，不影响结果。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kAuto` | 硬件指令可用时走硬件，否则 slice-by-8（默认） |
| `kByteTable` | 逐字节查表：可移植参考实现 |
| `kSliceBy8` | 软件切片：8 张表、每轮 8 字节 |
| `kHardware` | x86 SSE4.2 / aarch64 CRC 扩展；不可用时退化为 slice-by-8 |

<a id="s-keel-e2e-header"></a>
#### struct keel::e2e::Header

**位置**：[`include/keel/e2e.h:72`](../include/keel/e2e.h#L72)

头部的内存表示（不是线上表示，见文件头注释）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint32_t crc` | 覆盖 [seq, payload]；本字段自身不参与计算 | [`L73`](../include/keel/e2e.h#L73) |
| `uint32_t seq` | 单调递增，用于检出丢失/重复/乱序 | [`L74`](../include/keel/e2e.h#L74) |
| `uint16_t data_id` | 通道标识，用于检出"伪装" | [`L75`](../include/keel/e2e.h#L75) |
| `uint16_t length` | 载荷长度 | [`L76`](../include/keel/e2e.h#L76) |

<a id="s-keel-e2e-crc32cthroughputresult"></a>
#### struct keel::e2e::Crc32cThroughputResult

**位置**：[`include/keel/e2e.h:474`](../include/keel/e2e.h#L474)

Crc32cThroughput() 的返回值：吞吐、单次耗时与自校验值。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `double gb_per_second = 0.0` | 10^9 字节/秒 | [`L475`](../include/keel/e2e.h#L475) |
| `double ns_per_call = 0.0` | 单次 Crc32c 调用（len 字节）的平均墙钟时间 | [`L476`](../include/keel/e2e.h#L476) |
| `size_t reps = 0` | 实际调用次数 | [`L477`](../include/keel/e2e.h#L477) |
| `uint32_t checksum = 0` | 链式调用最后的 CRC（防止编译器把循环优化掉） | [`L478`](../include/keel/e2e.h#L478) |

<a id="e-keel-e2e-verdict"></a>
#### enum keel::e2e::Verdict

**位置**：[`include/keel/e2e.h:582`](../include/keel/e2e.h#L582)

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | 校验通过、序号连续 |
| `kBadCrc` | CRC 不符 |
| `kBadDataId` | data_id 不符（伪装） |
| `kLost` | 序号跳跃（丢失） |
| `kDuplicate` | 序号重复 |
| `kReordered` | 序号倒退 |
| `kTruncated` | 长度不足 |

<a id="c-keel-e2e-checker"></a>
#### class keel::e2e::Checker

**位置**：[`include/keel/e2e.h:636`](../include/keel/e2e.h#L636)

接收侧：维护 expected_seq（下一帧应有的序号），对每一帧给出判定。

判定优先级与理由：
  1. 长度自洽（frame_len == 12 + length）—— 连帧边界都不可信，谈不上别的
  2. data_id 身份 —— **先于** CRC：伪装源要检出的是"这帧不属于本通道"，
     而改坏的 data_id 无论 CRC 成立与否都该报 kBadDataId；反过来若先验 CRC，
     任何 data_id 字段的位翻转都会退化成 kBadCrc，伪装就失去独立信号
  3. CRC 完整性 —— 先于序号：CRC 不过的帧其 seq 字段同样不可信，
     不能拿它去推进状态机（否则一次位翻转就能把接收端拖到任意序号）
  4. 序号状态机 —— 模 2^32 差值判连续/丢失/重复/倒退

状态机语义（只有被接受的新帧才推进 expected_）：
  seq == expected_              → kOk，expected_ = seq + 1
  seq - expected_ ∈ [1, 2^31)   → kLost，expected_ = seq + 1（本帧数据可用）
  seq - expected_ == 0xFFFFFFFF → kDuplicate，不推进
  其余（倒退 &gt; 1 帧）           → kReordered，不推进

kLost 也重新锚定（resync）：一次丢帧若不让 expected_ 前进，之后的每一帧都会
永远报 kLost，状态机就失去分辨力。丢帧的深度由上层计数器/日志统计，
而"是否采纳 kLost 这一帧"由调用方决定。

payload / payload_len 仅在 kOk 与 kLost（帧完整且是新帧）时写出，
其余判定一律置 nullptr / 0，避免重放或损坏的数据被当成新样本消费。

**方法**

##### `explicit Checker(uint16_t data_id, uint32_t initial_seq = 0)`

[`L638`](../include/keel/e2e.h#L638)

##### `Verdict Verify(const void* frame, size_t frame_len, const uint8_t** payload, size_t* payload_len)`

[`L641`](../include/keel/e2e.h#L641)

##### `uint32_t expected_seq() const`

[`L693`](../include/keel/e2e.h#L693)

下一帧应有的序号（诊断/日志用）。

<a id="fn-e2e-h"></a>
#### 自由函数（9）

##### `uint32_t Crc32c(const void* data, size_t len, uint32_t seed = 0)`

[`L402`](../include/keel/e2e.h#L402)

CRC-32C（Castagnoli 多项式 0x1EDC6F41，反射形式 0x82F63B78）。

seed 的约定：返回值为"上一次调用的结果"，因此可以无缝拼接
  Crc32c(a||b) == Crc32c(b, len_b, Crc32c(a, len_a))
seed = 0 时就是标准 CRC-32C（寄存器初值 0xFFFFFFFF，结果再异或 0xFFFFFFFF），
故 Crc32c("123456789", 9) == 0xE3069283。
data 为 nullptr 或 len == 0 时不消耗任何字节，原样返回 seed。

##### `uint32_t Crc32cWithKernel(Crc32cKernel kernel, const void* data, size_t len, uint32_t seed = 0)`

[`L414`](../include/keel/e2e.h#L414)

用指定实现计算 CRC-32C：语义与 Crc32c 完全一致（同一个 seed 约定）。

存在的目的是"跨实现/跨架构对拍"与基准：kHardware 在没有硬件指令的机器上
自动退化为 slice-by-8，因此任何平台上都可以调用。

##### `const char* Crc32cKernelName(Crc32cKernel kernel)`

[`L442`](../include/keel/e2e.h#L442)

实现名（日志/报告用）。

##### `const char* Crc32cBackendName()`

[`L458`](../include/keel/e2e.h#L458)

kAuto 实际选中的后端："x86-sse4.2" / "aarch64-crc32" / "slice-by-8"。
跨架构对拍时把它一并打印，用来证明数据到底走了哪条路径。

##### `Crc32cKernel Crc32cActiveKernel()`

[`L469`](../include/keel/e2e.h#L469)

kAuto 实际选中的内核（kHardware 或 kSliceBy8）。

##### `Crc32cThroughputResult Crc32cThroughput(Crc32cKernel kernel, const void* data, size_t len, double min_seconds = 0.05)`

[`L486`](../include/keel/e2e.h#L486)

基准入口：对 data[0..len) 连续做 min_seconds 秒的 CRC，返回吞吐。

调用方自备缓冲区（本函数不分配内存）。种子链式传递，所以每次调用都在算一个
不同的 CRC；checksum 可用于确认循环真的执行过。每批至少 1 MB 再读一次时钟，
避免 steady_clock 的 ~20 ns 开销摊进 1 KB 档。

##### `size_t Seal(uint8_t* out, size_t out_cap, const void* payload, size_t len, uint16_t data_id, uint32_t seq)`

[`L521`](../include/keel/e2e.h#L521)

发送侧：把 Header + payload 写进 out，返回写入的总字节数（12 + len）。

失败返回 0，不写任何字节。失败条件：
  - out 为空
  - len &gt; 0xFFFF（length 字段放不下，必须由上层分片）
  - len &gt; 0 但 payload 为空
  - out_cap &lt; 12 + len

##### `size_t SealInPlace(uint8_t* frame, size_t frame_cap, size_t len, uint16_t data_id, uint32_t seq)`

[`L560`](../include/keel/e2e.h#L560)

载荷已经位于 `frame + 12`。只填写 12 字节头并就地计算 CRC，不再拷贝载荷。

覆盖范围与 `Seal` 相同：`[4, 12+len)`。成功时二者逐字节相同。
失败返回 0，并且不改动 `frame`（校验失败发生在写头之前）。
失败条件：
  - frame 为空
  - len &gt; 0xFFFF
  - frame_cap &lt; 12 + len

##### `const char* VerdictName(Verdict v)`

[`L593`](../include/keel/e2e.h#L593)

判定名，用于日志与 DTC 上报（docs/04-safety.md §2.4.3 第 4 条的联动）。

<a id="const-e2e-h"></a>
#### 常量（3）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kHeaderSize = 12` | 头部固定字节数。 | [`L63`](../include/keel/e2e.h#L63) |
| `constexpr size_t kCrcFieldSize = 4` | crc 字段的字节数：CRC 的有效输入从偏移 4 起，故收侧扫描起点 = 此值。 | [`L66`](../include/keel/e2e.h#L66) |
| `constexpr size_t kMaxPayloadSize = 0xFFFF` | 单帧载荷上限：length 字段只有 16 bit。 | [`L69`](../include/keel/e2e.h#L69) |

<a id="mod-e2e-auth-h"></a>
### include/keel/e2e_auth.h

[`include/keel/e2e_auth.h`](../include/keel/e2e_auth.h) · 617 行 · 1 枚举 · 2 类 · 13 方法 · 2 函数 · 4 常量

> Keel 端到端**帧认证**（E2E authentication）：在 CRC-32C 之上补一层带密钥的完整性。

<a id="e-keel-e2e-authmode"></a>
#### enum keel::e2e::AuthMode

**位置**：[`include/keel/e2e_auth.h:84`](../include/keel/e2e_auth.h#L84)

认证模式。kNone 就是现在的行为（只有 CRC），用于**不能**加标签的链路
（旧设备、带宽/时延预算极紧的通道），它不提供任何抗伪造能力。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kNone` | 不认证：帧与 e2e::Seal 的输出逐字节相同 |
| `kMac32` | 4 B 标签（64 位 SipHash 截断到低 32 位） |
| `kMac64` | 8 B 标签（完整 SipHash-2-4 输出） |

<a id="s-keel-e2e-authmaterial"></a>
#### struct keel::e2e::AuthMaterial

**位置**：[`include/keel/e2e_auth.h:311`](../include/keel/e2e_auth.h#L311)

装配层交给 `Authenticator::Create` 的密钥材料。

默认（previous 空、key_id_enabled 假、boot_epoch 为 0）与只传一把钥的旧
`Create` 逐字节相同：标签紧跟 e2e 帧，MAC 只覆盖 e2e 帧。

`key_id_enabled` 时线上多 1 字节 key id，放在标签前面，并且进入 MAC。
`boot_epoch != 0` 时 epoch 的 8 字节小端也进入 MAC，但不写到线上：重启后换
一个 epoch，旧帧的标签就对不上。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const std::byte* key = nullptr` | — | [`L312`](../include/keel/e2e_auth.h#L312) |
| `size_t key_len = 0` | — | [`L313`](../include/keel/e2e_auth.h#L313) |
| `const std::byte* previous = nullptr` | — | [`L314`](../include/keel/e2e_auth.h#L314) |
| `size_t previous_len = 0` | — | [`L315`](../include/keel/e2e_auth.h#L315) |
| `bool key_id_enabled = false` | — | [`L316`](../include/keel/e2e_auth.h#L316) |
| `uint8_t key_id = 0` | — | [`L317`](../include/keel/e2e_auth.h#L317) |
| `uint64_t boot_epoch = 0` | — | [`L318`](../include/keel/e2e_auth.h#L318) |

<a id="c-keel-e2e-authenticator"></a>
#### class keel::e2e::Authenticator

**位置**：[`include/keel/e2e_auth.h:331`](../include/keel/e2e_auth.h#L331)

带密钥的帧认证。

生命周期：`Create` 成功 → `ok()` 为 true → `TagSize()`/`Seal`/`Verify` 可用。
`Create` 失败返回一个 `ok() == false` 的无效对象（**不是** kNone：失败必须
fail-closed，绝不能悄悄退化成"不认证"），它的 `TagSize()` 是 0、`Seal`/`Verify`
一律返回 false。默认构造的对象同样无效，可以安全地作为成员初值。

缓冲区约定：`Seal` 的签名里没有容量参数，**调用方必须保证** frame 之后还有
`TagSize()` 字节可写。建议的用法是让 `e2e::Seal` 先写 12+len 字节，再
`auth.Seal(buf, n)`，总线上发 `n + auth.TagSize()` 字节。

**方法**

##### `static Authenticator Create(AuthMode mode, const std::byte* key, size_t key_len)`

[`L343`](../include/keel/e2e_auth.h#L343)

构造一个认证器。密钥由装配层注入，本对象只保存派生的 k0/k1。

失败条件（全部 fail-closed，返回 `ok() == false`）：
  - mode 不是枚举里的三个合法值之一
  - kMac32 / kMac64 且 key == nullptr 或 key_len &lt; 16（空密钥、短密钥）
  - kNone 却传了密钥——调用方以为自己在保护这路流量，静默丢弃密钥是
    安全缺陷，必须让它在装配期就失败

key_len &gt; 16 时只取前 16 字节（SipHash 的密钥空间就是 128 位，多余字节
不增加强度也不削弱强度）。

##### `static Authenticator Create(AuthMode mode, const AuthMaterial& material)`

[`L344`](../include/keel/e2e_auth.h#L344)

##### `Authenticator() = default`

[`L346`](../include/keel/e2e_auth.h#L346)

##### `Authenticator(const Authenticator&) = default`

[`L347`](../include/keel/e2e_auth.h#L347)

##### `Authenticator& operator=(const Authenticator&) = default`

[`L348`](../include/keel/e2e_auth.h#L348)

##### `~Authenticator()`

[`L349`](../include/keel/e2e_auth.h#L349)

##### `bool ok() const`

[`L352`](../include/keel/e2e_auth.h#L352)

是否可用。任何 Seal/Verify 之前都应先看它。

##### `AuthMode mode() const`

[`L355`](../include/keel/e2e_auth.h#L355)

创建时选定的模式（无效对象返回 kNone）。

##### `size_t TagSize() const`

[`L358`](../include/keel/e2e_auth.h#L358)

标签字节数：kNone = 0，kMac32 = 4，kMac64 = 8。开了 key id 再加 1。无效对象为 0。

##### `bool Seal(void* frame, size_t frame_len) const`

[`L369`](../include/keel/e2e_auth.h#L369)

计算并写入标签。frame_len 是**e2e 帧**的长度（12 + payload），也就是
`e2e::Seal` 的返回值；标签写在 `frame + frame_len`。

返回 false（且一个字节都不写）当：对象无效、frame 为空、或者 frame 的
形状不自洽（frame_len &lt; 12，或 length 字段 != frame_len - 12）。kNone 也
做同样的形状检查，只是不写标签。

它**不校验 CRC**（那是 e2e.h 的 Checker 的职责）：`Seal` 只保证标签覆盖
调用方交给它的这些字节，帧内容对不对由下游判定。

##### `bool SealBytes(void* data, size_t data_len) const`

[`L373`](../include/keel/e2e_auth.h#L373)

给任意字节盖标签。`data_len` 是被覆盖的长度，标签写在它后面。
header 与 auth 同开时用这条，不要求 e2e 的 12 字节头。

##### `bool VerifyBytes(const void* frame, size_t frame_len) const`

[`L374`](../include/keel/e2e_auth.h#L374)

##### `bool Verify(const void* frame, size_t frame_len) const`

[`L381`](../include/keel/e2e_auth.h#L381)

校验标签。frame_len 是**收到的总长**（12 + payload + TagSize()）。

只回答"这帧是不是持钥方发的"：不看 CRC、不推序号（那是 Checker 的事），
也不告诉你失败原因（统一 false，避免给攻击者一个预言机）。kNone 时退化为
形状检查。

<a id="fn-e2e-auth-h"></a>
#### 自由函数（2）

##### `const char* AuthModeName(AuthMode mode)`

[`L91`](../include/keel/e2e_auth.h#L91)

模式名（日志 / 报告 / DTC 用）。

##### `uint64_t SipHash24(const void* key, size_t key_len, const void* data, size_t len)`

[`L291`](../include/keel/e2e_auth.h#L291)

SipHash-2-4 原语，公开出来是为了**跨实现对拍**（多厂商 ECU / 另一门语言的
参考实现必须算出同一串标签）。认证标签就是它作用在整帧上的结果（见文件头）。

key 必须是 16 字节；key 为空、data 为空而 len != 0、或 key_len != 16 时返回 0
（fail-closed：调用方必须自己判 ok，不能把 0 当成合法标签）。len == 0 时 data
可以是 nullptr。

<a id="const-e2e-auth-h"></a>
#### 常量（4）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kAuthKeySize = 16` | SipHash-2-4 的密钥长度：SipHash 的密钥就是两个 64 位字，恰好 128 位。 | [`L104`](../include/keel/e2e_auth.h#L104) |
| `constexpr size_t kAuthTagSizeNone = 0` | 各模式的标签字节数。 | [`L107`](../include/keel/e2e_auth.h#L107) |
| `constexpr size_t kAuthTagSizeMac32 = 4` | — | [`L108`](../include/keel/e2e_auth.h#L108) |
| `constexpr size_t kAuthTagSizeMac64 = 8` | — | [`L109`](../include/keel/e2e_auth.h#L109) |

（另有 11 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-merger-h"></a>
### include/keel/merger.h

[`include/keel/merger.h`](../include/keel/merger.h) · 607 行 · 3 类 · 12 方法

> Keel 组件层：多写者汇聚（Merger），header-only。

<a id="s-keel-mergeroptions"></a>
#### struct keel::MergerOptions

**位置**：[`include/keel/merger.h:144`](../include/keel/merger.h#L144)

汇聚配置。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string output_channel` | 合成后的输出通道名（Merger 是创建者） | [`L145`](../include/keel/merger.h#L145) |
| `size_t payload_bytes = 64` | 单路输入帧的定长字节数（&gt;= 8：前 8 B 是 ts_ns） | [`L146`](../include/keel/merger.h#L146) |
| `size_t depth = 16` | 输出通道槽位数（必须是 2 的幂） | [`L147`](../include/keel/merger.h#L147) |
| `uint64_t sync_window_ns = 50ull * 1000 * 1000` | 各路的时间对齐窗口：只有时间戳落在同一窗口内的输入才会被合并。 | [`L149`](../include/keel/merger.h#L149) |
| `size_t max_subscribers = 8` | 输出通道读者槽；部署装配时跟 ChannelSpec 对齐 | [`L150`](../include/keel/merger.h#L150) |
| `Delivery delivery = Delivery::kLatest` | — | [`L151`](../include/keel/merger.h#L151) |
| `ChannelOptions output_layout` | 输出通道的其余布局（header/notify/encrypt 等）。name 为空时只用上面的字段。 | [`L153`](../include/keel/merger.h#L153) |

<a id="c-keel-merger"></a>
#### class keel::Merger

**位置**：[`include/keel/merger.h:218`](../include/keel/merger.h#L218)

多输入汇聚组件：把若干单写者通道按时间戳对齐，拼成一条输出通道。

线程模型：与 dp::Ring 一样是单线程组件——AddInput / Poll / 析构都只能由
同一个线程调用。典型用法是放进一个 executor 的 Step() 里。

生命周期：
  Create -&gt; AddInput × N -&gt; Poll（隐式 Start：冻结输入集合、建立输出通道）
  -&gt; 反复 Poll。
AddInput 在第一次 Poll 之后一律返回 false：输入集合是输出布局的一部分。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Merger::Stats`](#s-keel-merger-stats) | [`L229`](../include/keel/merger.h#L229) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr size_t kHeaderBytes = merger_detail::kHeaderBytes` | 输出载荷的固定头长（16 B），见文件头"输出格式"。 | [`L221`](../include/keel/merger.h#L221) |
| `static constexpr size_t kMaxInputs = merger_detail::kMaxInputs` | 输入路数上限（装配期约束，超出即 AddInput 失败）。 | [`L223`](../include/keel/merger.h#L223) |
| `static constexpr size_t kOutputMaxSubscribers = merger_detail::kOutputMaxSubscribers` | 输出通道的读者槽位数。 | [`L225`](../include/keel/merger.h#L225) |

**方法**

##### `Merger() = default`

[`L237`](../include/keel/merger.h#L237)

##### `Merger(Merger&&) = default`

[`L241`](../include/keel/merger.h#L241)

##### `Merger& operator=(Merger&&) = default`

[`L242`](../include/keel/merger.h#L242)

##### `static std::optional<Merger> Create(const MergerOptions& opts)`

[`L251`](../include/keel/merger.h#L251)

校验配置并构造（**不建共享内存**：输出布局依赖输入路数，见 output_options）。

返回 nullopt 的条件（全是装配期错误）：
  - output_channel 为空；
  - payload_bytes &lt; 8（装不下时间戳），或大到 32 位槽宽放不下；
  - depth 不是 2 的幂（dp::Ring 的布局要求）。
Create 成功只代表配置合法；输出通道要等第一次 Poll 才建立。

##### `bool AddInput(const std::string& channel_name, const ChannelOptions& in_opts)`

[`L290`](../include/keel/merger.h#L290)

加一路输入。返回 false 的条件（全部是装配期错误，不是运行期状态）：
  - 已经 Start（第一次 Poll）过：输入集合是输出布局的一部分，不再接受；
  - 未配置 output_channel（默认构造的 Merger 是惰性的）；
  - channel_name 为空 / 与 in_opts.name 不一致 / 与输出通道同名（自环）
    / 与已加入的输入重名；
  - in_opts.payload_bytes != MergerOptions::payload_bytes：输出体是定长槽，
    混合尺寸会让下游无法单凭帧本身切分；需要混合尺寸时由上游先补齐；
  - 路数超过 kMaxInputs，或输出槽宽会超过 32 位；
  - 输入通道不存在 / 布局与 in_opts 不匹配（Subscriber::Open 失败）。

输入通道必须**已经存在**：生产方先 Publisher::Create，再 AddInput。
每路占掉一个读者槽位，生存期与 Merger 一致。

读取策略固定为"最新帧优先"（内部用 ReadLatest），与 in_opts.delivery 无关：
kQueue 上游的积压帧会被整体跳过（计 skipped），**不会反压上游**——汇聚
组件一旦成为数据面的背压源，排查会比丢帧难得多。

##### `size_t Poll()`

[`L348`](../include/keel/merger.h#L348)

非阻塞合并一轮，返回本轮产出的合并帧数（0 或 1）。

第一次调用会冻结输入集合、建立输出通道（隐式 Start，见 output_ready()）；
之后每次只读共享内存 + 写共享内存，不睡眠、不等唤醒。

调用周期必须远小于（最好 &lt;=）sync_window_ns：窗口既是时间戳容差也是等待
预算，Poll 太慢会让本该配对的帧在两次 Poll 之间超期。反过来，同一次 Poll
里读到的帧总能得到一次配对机会（超期检查只针对上一轮遗留的帧）。

##### `const Stats& stats() const`

[`L394`](../include/keel/merger.h#L394)

##### `size_t input_count() const`

[`L396`](../include/keel/merger.h#L396)

##### `const MergerOptions& options() const`

[`L397`](../include/keel/merger.h#L397)

##### `bool started() const`

[`L399`](../include/keel/merger.h#L399)

第一次 Poll 之后为 true（输入集合已冻结）。

##### `bool output_ready() const`

[`L401`](../include/keel/merger.h#L401)

输出通道是否已经建立；false 时 Poll 恒返回 0。

##### `ChannelOptions output_options() const`

[`L406`](../include/keel/merger.h#L406)

输出通道的布局，供下游 Subscriber::Open 使用。
Start 之后返回值就是实际布局；Start 之前给出的是"按当前输入路数算出的
布局"（路数还可能变），因此不要据此提前派发订阅者。

<a id="s-keel-merger-stats"></a>
##### struct keel::Merger::Stats

**位置**：[`include/keel/merger.h:229`](../include/keel/merger.h#L229)

统计。merged / unpaired / skipped 三者互斥（一帧只记一次）；
regressed 与它们正交（同一帧可以既倒退又被合并/丢弃）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t merged = 0` | — | [`L230`](../include/keel/merger.h#L230) |
| `uint64_t unpaired = 0` | 某一路有数据但凑不齐窗口内其它路 | [`L231`](../include/keel/merger.h#L231) |
| `uint64_t skipped = 0` | 被新帧挤掉的旧帧 | [`L232`](../include/keel/merger.h#L232) |
| `uint64_t regressed = 0` | 该路时间戳比上一帧小的帧（时钟回拨/乱序） | [`L233`](../include/keel/merger.h#L233) |
| `uint64_t corrupt = 0` | 完整性校验失败：坏帧不得当成 kEmpty 吞掉 | [`L234`](../include/keel/merger.h#L234) |

<a id="mod-discovery-h"></a>
### include/keel/discovery.h

[`include/keel/discovery.h`](../include/keel/discovery.h) · 790 行 · 1 枚举 · 3 类 · 16 方法 · 6 函数 · 4 常量

> Keel L2 服务发现：跨进程通道注册表（header-only）。

<a id="s-keel-disc-channelinfo"></a>
#### struct keel::disc::ChannelInfo

**位置**：[`include/keel/discovery.h:76`](../include/keel/discovery.h#L76)

一条通道的注册信息。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L77`](../include/keel/discovery.h#L77) |
| `size_t payload_bytes = 0` | — | [`L78`](../include/keel/discovery.h#L78) |
| `size_t depth = 0` | — | [`L79`](../include/keel/discovery.h#L79) |
| `size_t max_subscribers = 0` | — | [`L80`](../include/keel/discovery.h#L80) |
| `int delivery = 0` | 0 = latest, 1 = queue, 2 = drop_oldest | [`L81`](../include/keel/discovery.h#L81) |
| `uint64_t segment_bytes = 0` | — | [`L82`](../include/keel/discovery.h#L82) |
| `uint64_t publisher_pid = 0` | — | [`L83`](../include/keel/discovery.h#L83) |
| `uint64_t heartbeat_ns = 0` | 发布者最后一次心跳（机器级单调时钟） | [`L84`](../include/keel/discovery.h#L84) |
| `size_t slot_bytes = 0` | 含 header/auth 开销后的槽长；0 表示与 payload_bytes 相同 | [`L85`](../include/keel/discovery.h#L85) |
| `bool header = false` | — | [`L86`](../include/keel/discovery.h#L86) |
| `bool integrity = false` | — | [`L87`](../include/keel/discovery.h#L87) |
| `bool hugepage = false` | — | [`L88`](../include/keel/discovery.h#L88) |
| `int auth = 0` | 0 = none, 1 = mac32, 2 = mac64；密钥不进发现表 | [`L89`](../include/keel/discovery.h#L89) |
| `bool auth_key_id = false` | — | [`L90`](../include/keel/discovery.h#L90) |
| `bool notify = false` | — | [`L91`](../include/keel/discovery.h#L91) |
| `bool encrypt = false` | 密钥不进发现表 | [`L92`](../include/keel/discovery.h#L92) |

<a id="e-keel-disc-verifystatus"></a>
#### enum keel::disc::VerifyStatus

**位置**：[`include/keel/discovery.h:323`](../include/keel/discovery.h#L323)

交叉校验结果：注册表说一套、段头说另一套时，**段头是权威**。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | 注册表与段头一致 |
| `kNoSegment` | 段不存在（发布者还没建好，或已经退出） |
| `kBadSegment` | 段存在但段头无效（magic/version 不对） |
| `kStaleRegistry` | 段头有效但与注册表不一致 → 注册表条目过期，应重新发现 |

<a id="s-keel-disc-verifyresult"></a>
#### struct keel::disc::VerifyResult

**位置**：[`include/keel/discovery.h:344`](../include/keel/discovery.h#L344)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `VerifyStatus status = VerifyStatus::kNoSegment` | — | [`L345`](../include/keel/discovery.h#L345) |
| `keel::dp::Ring::SegmentInfo actual` | 段头读到的真实布局 | [`L346`](../include/keel/discovery.h#L346) |

**方法**

##### `bool ok() const`

[`L347`](../include/keel/discovery.h#L347)

<a id="c-keel-disc-registry"></a>
#### class keel::disc::Registry

**位置**：[`include/keel/discovery.h:451`](../include/keel/discovery.h#L451)

注册表：所有进程共享的一块段，登记"有哪些通道、在哪、多大"。
表项上限在创建时固定；并发安全由每项的 CAS 保证，没有跨进程 mutex。

**方法**

##### `Registry(const Registry&) = delete`

[`L453`](../include/keel/discovery.h#L453)

##### `Registry& operator=(const Registry&) = delete`

[`L454`](../include/keel/discovery.h#L454)

##### `~Registry() = default`

[`L457`](../include/keel/discovery.h#L457)

析构**不**销毁段：其他进程可能还在用。最后一个进程调 Destroy()。

##### `static std::unique_ptr<Registry> OpenOrCreate(const std::string& registry_name = "keel.disc", size_t max_entries = kDefaultMaxEntries)`

[`L462`](../include/keel/discovery.h#L462)

创建（第一个进程）或加入（后续进程）。表项上限固定。
加入时以段头记录的 max_entries 为准——调用方传的值只对"创建"有意义，
传入不同的值不会破坏已有的段。

##### `bool Register(const ChannelInfo& info)`

[`L526`](../include/keel/discovery.h#L526)

登记一条通道（发布者启动时调用）。同名条目就地更新（字段全量覆盖）。
返回 false：名字空/超长、表满、或条目正被并发改写（调用方可重试）。

##### `bool Unregister(const std::string& name)`

[`L582`](../include/keel/discovery.h#L582)

注销（发布者正常退出时调用）。

##### `std::optional<ChannelInfo> Find(const std::string& name) const`

[`L617`](../include/keel/discovery.h#L617)

按名字查询。找不到（或条目正忙）返回 nullopt。

##### `std::vector<ChannelInfo> List() const`

[`L631`](../include/keel/discovery.h#L631)

列出全部已提交条目（不含空槽与正在写的槽位）。

##### `void Heartbeat(const std::string& name)`

[`L648`](../include/keel/discovery.h#L648)

心跳：发布者周期调用，用于判断在线状态。
条目已不存在（被 Reap 回收）时静默返回——发布者应自行 Find 后重新 Register。
心跳只写 `heartbeat_ns` 这个原子量，不把槽位打成 reserved。否则 Find 会在
心跳窗口里把活条目看成消失。写完后复核名字与 committed，避免写进已复用槽。

##### `size_t Reap(uint64_t max_silence_ns)`

[`L673`](../include/keel/discovery.h#L673)

清理超过 `max_silence_ns` 没心跳的条目，返回清理数量。
顺带回收"写者崩溃在 Register 中段"留下的 reserved 槽位
（租约取 max(kClaimGraceNs, max_silence_ns)，避免把慢写者当尸体）。

##### `size_t size() const`

[`L717`](../include/keel/discovery.h#L717)

##### `size_t capacity() const`

[`L730`](../include/keel/discovery.h#L730)

表项上限（加入时以段头为准）。

##### `bool creator() const`

[`L733`](../include/keel/discovery.h#L733)

本对象是不是这段的创建者（决定 Destroy 时是否能真正 unlink）。

##### `bool valid() const`

[`L736`](../include/keel/discovery.h#L736)

段是否还可用（Destroy 之后所有读写都变成安全的 no-op）。

##### `void Destroy()`

[`L740`](../include/keel/discovery.h#L740)

显式销毁（只有最后一个进程该调用；析构函数**不**做这件事）。
先清 magic 再解除映射：别的进程的映射仍然有效，但会立刻看到"已销毁"。

<a id="fn-discovery-h"></a>
#### 自由函数（6）

##### `uint64_t NowNs()`

[`L104`](../include/keel/discovery.h#L104)

机器级单调时钟（纳秒）。**跨进程可比**：原点固定为开机时刻。

##### `uint64_t CurrentPid()`

[`L111`](../include/keel/discovery.h#L111)

当前进程号（写进 ChannelInfo 给诊断用）。

##### `const char* VerifyStatusName(VerifyStatus status)`

[`L330`](../include/keel/discovery.h#L330)

##### `VerifyResult Verify(const ChannelInfo& info)`

[`L352`](../include/keel/discovery.h#L352)

打开通道段并与注册表条目比对。注册表自己的布局不做任何校验的前提是
有这一步：订阅者拿错参数时要么在这里发现，要么在 Subscriber::Open 失败。

##### `ChannelInfo FromOptions(const keel::ChannelOptions& opts, uint64_t publisher_pid = 0)`

[`L396`](../include/keel/discovery.h#L396)

由发布端的 ChannelOptions 生成注册信息（段大小按 Ring 布局算出来）。
只做换算、不做合法性校验：Publisher::Create 才是权威校验者。

##### `keel::ChannelOptions ToSubscriberOptions(const ChannelInfo& info)`

[`L426`](../include/keel/discovery.h#L426)

由发现结果构造订阅参数：这就是本机制存在的意义——订阅端只需要通道名。

<a id="const-discovery-h"></a>
#### 常量（4）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kMaxNameBytes = 64` | 段内名字字段大小。名字要带结尾 NUL，因此可用长度上限是 63。 | [`L96`](../include/keel/discovery.h#L96) |
| `constexpr size_t kMaxNameLength = kMaxNameBytes - 1` | — | [`L97`](../include/keel/discovery.h#L97) |
| `constexpr size_t kDefaultMaxEntries = 64` | — | [`L99`](../include/keel/discovery.h#L99) |
| `constexpr size_t kMaxEntriesLimit = 4096` | 表项上限的硬上限：布局按"定长条目 × 表项数"算，必须有个界。 | [`L101`](../include/keel/discovery.h#L101) |

<a id="mod-service-h"></a>
### include/keel/service.h

[`include/keel/service.h`](../include/keel/service.h) · 839 行 · 1 枚举 · 4 类 · 31 方法 · 9 常量

> Keel 服务调用（service/client）：在通道之上构造请求-响应模型。

<a id="s-keel-serviceoptions"></a>
#### struct keel::ServiceOptions

**位置**：[`include/keel/service.h:83`](../include/keel/service.h#L83)

服务描述。服务端与客户端必须给**完全相同**的 request_bytes / response_bytes /
depth / max_clients / request_type / response_type：通道布局由它们决定，不一致时
Subscriber::Open 会拒绝连接（比静默按错误 stride 读垃圾要好）；尺寸相同但类型
不同时 Open 察觉不了，靠头部 type_hash 在收包时拒绝（见 ServeRequest / CallEx）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 服务名，用作通道名前缀 | [`L84`](../include/keel/service.h#L84) |
| `size_t request_bytes = 64` | 单次请求最大载荷 | [`L85`](../include/keel/service.h#L85) |
| `size_t response_bytes = 64` | 单次响应最大载荷 | [`L86`](../include/keel/service.h#L86) |
| `size_t depth = 8` | 每条通道的槽位数，必须是 2 的幂 | [`L87`](../include/keel/service.h#L87) |
| `size_t max_clients = 4` | 同时可用的客户端数，即 req/resp 通道对的数量 | [`L88`](../include/keel/service.h#L88) |
| `uint64_t client_idle_ns = 2000000000ull` | 槽位空闲多久后可被服务端回收（纳秒）。只影响"客户端异常退出后能否重连"，<br>0 表示不回收（槽位会一直占着，直到服务端重启）。 | [`L91`](../include/keel/service.h#L91) |
| `deploy::TypeId request_type` | 请求/响应线格式（可选）。结构就是 deploy::TypeId（layout_hash + size + name），<br>与 ChannelSpec::type 完全一致——"省几个字节"不值得让两层用两套标识。<br><br>  - 空（三项全 0/空）= 不校验：收发两端都不比对 type_hash，行为与升版本前一致；<br>  - 设置后必须三项齐全，且 size == request_bytes / response_bytes，否则<br>    ValidOptions 拒绝（Create/Open 返回 nullopt，不会带着错误参数建段）；<br>  - 接收端声明了类型时，发送端的 type_hash 必须与它相等（发送端 0 也拒绝）。 | [`L100`](../include/keel/service.h#L100) |
| `deploy::TypeId response_type` | — | [`L101`](../include/keel/service.h#L101) |

<a id="e-keel-callstatus"></a>
#### enum keel::CallStatus

**位置**：[`include/keel/service.h:106`](../include/keel/service.h#L106)

Call() 的结果细分。`Call()` 只返回长度，需要区分"超时 / 空响应 / 截断"时用
`CallEx()`。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | 成功，bytes 为响应长度（可能是截断后的长度） |
| `kTimeout` | 超时：没在 deadline 内等到响应（服务端没起来/没在 Poll） |
| `kInvalidArgument` | 参数非法 |
| `kNotOpen` | 客户端未 Open |
| `kPublishFailed` | 请求发布失败（通道未初始化等，非环满） |
| `kQueueFull` | 请求环满且一直等到超时：服务端没来取 |
| `kTooSmall` | resp_cap 小于响应长度，已按 resp_cap 截断写入 |
| `kNoServer` | 响应通道不可用 |
| `kServerError` | 服务端报错（未设置 handler / 请求被拒 / 响应头非法） |
| `kTypeMismatch` | 请求或响应的线格式与对端声明的 TypeId 不符 |
| `kVersionMismatch` | 对端协议版本不同（新旧版本二进制混跑） |

<a id="s-keel-callresult"></a>
#### struct keel::CallResult

**位置**：[`include/keel/service.h:121`](../include/keel/service.h#L121)

一次调用的完整结果。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `CallStatus status = CallStatus::kInvalidArgument` | — | [`L122`](../include/keel/service.h#L122) |
| `size_t bytes = 0` | — | [`L123`](../include/keel/service.h#L123) |

<a id="c-keel-serviceserver"></a>
#### class keel::ServiceServer

**位置**：[`include/keel/service.h:290`](../include/keel/service.h#L290)

服务端。单线程使用：Poll() 必须始终由同一个线程调用。

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Handler = std::function<size_t(const void* req, size_t req_len, void* out, size_t out_cap)>` | 处理函数：读 req，把响应写进 out（容量 out_cap），返回**实际写入的字节数**。<br>返回 0 表示空响应；返回 &gt; out_cap 视为违约，服务端会截断到 out_cap。<br>必须不抛异常。 | [`L295`](../include/keel/service.h#L295) |

**方法**

##### `ServiceServer() = default`

[`L298`](../include/keel/service.h#L298)

##### `ServiceServer(const ServiceServer&) = delete`

[`L299`](../include/keel/service.h#L299)

##### `ServiceServer& operator=(const ServiceServer&) = delete`

[`L300`](../include/keel/service.h#L300)

##### `ServiceServer(ServiceServer&&) noexcept = default`

[`L301`](../include/keel/service.h#L301)

##### `ServiceServer& operator=(ServiceServer&&) noexcept = default`

[`L302`](../include/keel/service.h#L302)

##### `static std::optional<ServiceServer> Create(const ServiceOptions& opts)`

[`L306`](../include/keel/service.h#L306)

创建服务端：建 max_clients 条响应通道 + max_clients 个唤醒信号量。
名字已被占用、参数非法、或资源创建失败时返回 nullopt。

##### `size_t Poll()`

[`L310`](../include/keel/service.h#L310)

非阻塞：取走每个槽位已到达的请求，逐一处理并写回响应。返回本次处理的请求数。
单个槽位每次最多处理 kMaxRequestsPerSlotPerPoll 条，剩下的留给下一次 Poll。

##### `void SetHandler(Handler h)`

[`L313`](../include/keel/service.h#L313)

设置处理函数。必须在开始 Poll 之前调用（之后调用不是线程安全的）。

##### `uint64_t handled() const`

[`L316`](../include/keel/service.h#L316)

累计成功处理的请求数（已发布响应的）。

##### `size_t clients() const`

[`L321`](../include/keel/service.h#L321)

当前已挂接的客户端槽位数。

##### `uint64_t rejected() const`

[`L328`](../include/keel/service.h#L328)

被丢弃的请求数（头非法 / client_id 与槽位不符）。

##### `uint64_t type_mismatches() const`

[`L333`](../include/keel/service.h#L333)

因载荷线格式不符被拒绝的请求数（本端声明了 request_type 才可能非零）。

##### `uint64_t version_mismatches() const`

[`L338`](../include/keel/service.h#L338)

因协议版本不符被拒绝的请求数（旧/新版本二进制混跑）。

##### `bool valid() const`

[`L342`](../include/keel/service.h#L342)

##### `const std::string& name() const`

[`L343`](../include/keel/service.h#L343)

<a id="c-keel-serviceclient"></a>
#### class keel::ServiceClient

**位置**：[`include/keel/service.h:380`](../include/keel/service.h#L380)

客户端。每个实例一个线程使用；N 个客户端并发就是 N 个实例。

**方法**

##### `ServiceClient() = default`

[`L382`](../include/keel/service.h#L382)

##### `ServiceClient(const ServiceClient&) = delete`

[`L383`](../include/keel/service.h#L383)

##### `ServiceClient& operator=(const ServiceClient&) = delete`

[`L384`](../include/keel/service.h#L384)

##### `ServiceClient(ServiceClient&&) noexcept = default`

[`L385`](../include/keel/service.h#L385)

##### `ServiceClient& operator=(ServiceClient&&) noexcept = default`

[`L386`](../include/keel/service.h#L386)

##### `static std::optional<ServiceClient> Open(const ServiceOptions& opts)`

[`L390`](../include/keel/service.h#L390)

打开客户端：抢一个空槽位（Create 请求通道）并接上响应通道与唤醒信号量。
服务端尚未出现时在租约内等待；超时仍没有 → nullopt。槽位已满 → nullopt。

##### `int Call(const void* req, size_t req_len, void* resp, size_t resp_cap, uint64_t timeout_ns = 100000000ull)`

[`L404`](../include/keel/service.h#L404)

发请求并阻塞等响应。

返回：
  &gt; 0  响应字节数（handler 违约被截断时是截断后的长度）
  = 0  超时；handler 返回 0 字节的响应也是 0（要区分请用 CallEx）
  &lt; 0  错误码，见 kCall*：
       kCallBadArgument / kCallNotOpen / kCallPublishFailed /
       kCallQueueFull / kCallTooSmall / kCallNoServer / kCallServerError /
       kCallTypeMismatch / kCallVersionMismatch

超时后请求仍可能被服务端执行（本模型没有取消机制），其迟到响应会被下一个
Call 按 correlation id 丢弃。超时不产生任何待处理表项，因此不会泄漏 ID。

##### `CallResult CallEx(const void* req, size_t req_len, void* resp, size_t resp_cap, uint64_t timeout_ns)`

[`L408`](../include/keel/service.h#L408)

带状态的版本：区分超时 / 空响应 / 截断。`bytes` 在 kOk、kTooSmall 时有效。

##### `bool valid() const`

[`L411`](../include/keel/service.h#L411)

##### `const std::string& name() const`

[`L412`](../include/keel/service.h#L412)

##### `size_t slot() const`

[`L413`](../include/keel/service.h#L413)

##### `uint64_t timeouts() const`

[`L414`](../include/keel/service.h#L414)

##### `uint64_t stale_responses() const`

[`L416`](../include/keel/service.h#L416)

收到的迟到响应数（correlation id 不匹配，已丢弃）。

##### `uint64_t truncated_responses() const`

[`L418`](../include/keel/service.h#L418)

服务端报告"handler 输出被截断"的响应数。

##### `uint64_t protocol_errors() const`

[`L420`](../include/keel/service.h#L420)

响应头非法（magic / version / client_id / payload_len 越界）的次数。

##### `uint64_t type_mismatches() const`

[`L422`](../include/keel/service.h#L422)

响应线格式与本端声明的 response_type 不符的次数（同尺寸换序只有这里能发现）。

<a id="const-service-h"></a>
#### 常量（9）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr int kCallBadArgument = -1` | Call() 的负返回码。&gt;= 0 为响应字节数，0 为超时。 | [`L127`](../include/keel/service.h#L127) |
| `constexpr int kCallNotOpen = -2` | — | [`L128`](../include/keel/service.h#L128) |
| `constexpr int kCallPublishFailed = -3` | — | [`L129`](../include/keel/service.h#L129) |
| `constexpr int kCallQueueFull = -4` | — | [`L130`](../include/keel/service.h#L130) |
| `constexpr int kCallTooSmall = -5` | — | [`L131`](../include/keel/service.h#L131) |
| `constexpr int kCallNoServer = -6` | — | [`L132`](../include/keel/service.h#L132) |
| `constexpr int kCallServerError = -7` | — | [`L133`](../include/keel/service.h#L133) |
| `constexpr int kCallTypeMismatch = -8` | — | [`L134`](../include/keel/service.h#L134) |
| `constexpr int kCallVersionMismatch = -9` | — | [`L135`](../include/keel/service.h#L135) |

（另有 9 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-ports-h"></a>
### include/keel/ports.h

[`include/keel/ports.h`](../include/keel/ports.h) · 959 行 · 5 类 · 58 方法 · 4 函数 · 1 宏

> 类型化端口层（Config 的可用形态）：组件在**声明处**说清自己要哪条通道、线格式是什么。

<a id="c-keel-ports-portbase"></a>
#### class keel::ports::PortBase

**位置**：[`include/keel/ports.h:215`](../include/keel/ports.h#L215)

端口基类（非模板）：名字、方向、线格式、`sizeof(T)`，以及 Bind 状态。

存在的理由只有两个：
  - `ComponentPorts` 要在一个链表上遍历"这个组件的所有端口"，而链表节点不能是
    模板（`InputPort<Pose>` 与 `OutputPort<Tracks>` 是不同类型）；
  - Bind / 错误处理 / 访问清单只需要这些与 `T` 无关的信息，放在基类里只写一遍。

不拥有通道，也不拥有 `ComponentContext`：两者都由 `Context` 拥有，端口只借指针。

**方法**

##### `PortBase(const PortBase&) = delete`

[`L217`](../include/keel/ports.h#L217)

##### `PortBase& operator=(const PortBase&) = delete`

[`L218`](../include/keel/ports.h#L218)

##### `PortBase(PortBase&&) = delete`

[`L219`](../include/keel/ports.h#L219)

##### `PortBase& operator=(PortBase&&) = delete`

[`L220`](../include/keel/ports.h#L220)

##### `const char* name() const noexcept`

[`L223`](../include/keel/ports.h#L223)

声明处的通道名（通常是字符串字面量）。未命名的端口返回 nullptr。

##### `PortDirection direction() const noexcept`

[`L225`](../include/keel/ports.h#L225)

##### `const idl::TypeDesc* type() const noexcept`

[`L228`](../include/keel/ports.h#L228)

声明处的线格式（可能为空：不声明类型的端口只按 `sizeof(T)` 校验）。

##### `size_t element_bytes() const noexcept`

[`L231`](../include/keel/ports.h#L231)

`sizeof(T)`。

##### `bool bound() const noexcept`

[`L234`](../include/keel/ports.h#L234)

是否已经 `Bind` 到一个 `ComponentContext`。

##### `ComponentContext* context() const noexcept`

[`L237`](../include/keel/ports.h#L237)

Bind 时的上下文（未 Bind 时为空）。生命周期由 `Context` 保证。

##### `const std::string& last_error() const noexcept`

[`L244`](../include/keel/ports.h#L244)

该端口最近一次操作失败的原因（成功或"没有新帧"时为空）。

消息前缀标明了拒绝发生的层：`[Bind 期]` / `[读]` / `[写]` / `[零拷贝]`。
**编译期**拒绝没有运行期消息（是 `static_assert`）；**Build 期**拒绝在
`Context::Build` 的 `error` 里（`E_CONTEXT_*`）。

##### `bool BindTo(ComponentContext& ctx)`

[`L247`](../include/keel/ports.h#L247)

用声明时的名字绑定。见 `InputPort::Bind` / `OutputPort::Bind`。

##### `bool BindExplicit(ComponentContext& ctx, const char* channel)`

[`L250`](../include/keel/ports.h#L250)

显式绑定：给"未在声明处注册"的端口补一个通道名，然后同 `BindTo`。

<a id="c-keel-ports-componentports"></a>
#### class keel::ports::ComponentPorts

**位置**：[`include/keel/ports.h:316`](../include/keel/ports.h#L316)

组件的端口集合：一次性 `BindAll`，并生成严格 Build 用的访问清单。

用法是继承 + 成员声明（C++17 没有反射，只能靠成员构造时自注册）：

    struct PerceptionPorts final : keel::ports::ComponentPorts {
        keel::ports::InputPort&lt;Pose&gt; scan{*this, "scan", &kPoseType};
        keel::ports::OutputPort&lt;Tracks&gt; tracks{*this, "tracks", &kTracksType};
    };

注意 `*this`：端口在自己的构造函数里把自己挂到基类链表上，遍历顺序就是成员声明
顺序（`ComponentPorts` 是基类，一定先于成员构造完成）。端口与集合**不可拷贝、
不可移动**：链表里存的是成员地址，搬走集合就等于留一排悬垂节点。

忘了写 `*this` 的端口不会被遍历到，因此也不会出现在 `Accesses()` 里：此时严格
Build 报 `E_CONTEXT_MISSING_ACCESS`（图里有、清单里没有），**不会静默放过**。

**方法**

##### `explicit ComponentPorts(const char* component = nullptr)`

[`L319`](../include/keel/ports.h#L319)

`component` 是部署图里的组件名（`ComponentSpec::name`），用于 `Accesses()`。

##### `ComponentPorts(const ComponentPorts&) = delete`

[`L320`](../include/keel/ports.h#L320)

##### `ComponentPorts& operator=(const ComponentPorts&) = delete`

[`L321`](../include/keel/ports.h#L321)

##### `ComponentPorts(ComponentPorts&&) = delete`

[`L322`](../include/keel/ports.h#L322)

##### `ComponentPorts& operator=(ComponentPorts&&) = delete`

[`L323`](../include/keel/ports.h#L323)

##### `~ComponentPorts()`

[`L329`](../include/keel/ports.h#L329)

正常顺序下这趟遍历是空的（端口是派生类的成员，先于基类析构并已经自己摘链）。
端口比集合活得久时（本该避免，但代价只有 O(n)）它把每个端口的 owner 清掉，
于是端口析构退化成"没有 owner 可摘"，而不是对一块已释放内存做链表删除——
后者是 ASan 只在集合分配在堆上时才抓得到的 use-after-free。

##### `const char* component_name() const noexcept`

[`L338`](../include/keel/ports.h#L338)

声明处给的组件名（可能为空）。

##### `size_t size() const noexcept`

[`L341`](../include/keel/ports.h#L341)

已声明的端口个数。

##### `PortBase* Find(const char* name, PortDirection direction) const noexcept`

[`L344`](../include/keel/ports.h#L344)

按（名字, 方向）找端口；`name == nullptr` 返回 nullptr。诊断/测试用。

##### `PortBase* FindAnyDirection(const char* name) const noexcept`

[`L347`](../include/keel/ports.h#L347)

未知方向的同名端口（诊断用：能区分"没有这个端口"与"方向写反了"）。

##### `bool BindAll(ComponentContext& ctx, std::string* error = nullptr)`

[`L354`](../include/keel/ports.h#L354)

逐个绑定所有已声明端口：**全部尝试**，把每条失败原因都收进 `error`。

已成功的端口保持绑定（不因为别的端口失败而回滚）：这与 Build 的"任一步失败就
返回 nullopt"不同，因为 Bind 失败只可能是 Build 之后图/段被改动过，属于装配
期的硬错误，多报几条能直接定位。

##### `std::vector<PortAccess> Accesses(const char* component = nullptr) const`

[`L361`](../include/keel/ports.h#L361)

严格 Build 用的代码侧访问清单（一个组件一份）。

`component` 为空时用构造时给的组件名。空名字会让 Build 报
`E_CONTEXT_UNKNOWN_COMPONENT`——这是刻意的：宁可 Build 失败，也不要生成一份
组件名为空的清单去"碰巧通过"。

##### `void AppendAccesses(std::vector<PortAccess>& out, const char* component = nullptr) const`

[`L369`](../include/keel/ports.h#L369)

把本组件的清单追加进 `out`（一个进程多个组件时先合并，再交给 Build）。

    std::vector&lt;keel::PortAccess&gt; accesses;
    sensor_ports.AppendAccesses(accesses);
    filter_ports.AppendAccesses(accesses);
    Context::Build(graph, "ecu", accesses, &error);

##### `std::string Describe() const`

[`L372`](../include/keel/ports.h#L372)

一行诊断，例如 `perception: scan(输入):Pose、tracks(输出):Tracks`。

<a id="c-keel-ports-channelloan"></a>
#### class keel::ports::ChannelLoan&lt;T&gt;

**位置**：[`include/keel/ports.h:633`](../include/keel/ports.h#L633) · **模板**：`template <typename T>`

`OutputPort<T>::Loan()` 的返回值：类型化零拷贝写句柄。

相对裸 `keel::ChannelLoan`，多出来的只有三件事：
  1. **载荷类型化**：`get()` 是 `T*`，写字段不需要 `memcpy`，也不需要自己算长度；
  2. **尺寸自证**：构造时复核 `capacity == sizeof(T)`。`OutputPort<T>::Bind` 已经
     要求 `payload_bytes == sizeof(T)`，所以正常路径一定成立；这条复核是针对
     "从别处接管的裸句柄"的兜底——不成立就**丢弃**，宁可不发布也不发布错尺寸；
  3. **Commit 不带尺寸**：发布多少字节由 `T` 决定（Ring 的槽位是定长的，
     `Commit` 发布的就是整槽），所以这里没有"传错长度"这一类错误。

生命周期与裸句柄完全一致：未 `Commit` 就析构 = `Discard`（不产生帧、不推进序号）；
只能移动，不能拷贝。

**方法**

##### `ChannelLoan() = default`

[`L641`](../include/keel/ports.h#L641)

##### `explicit ChannelLoan(keel::ChannelLoan raw)`

[`L644`](../include/keel/ports.h#L644)

接管一个裸句柄。容量与 `sizeof(T)` 不符时丢弃，原因留在 `error()`。

##### `ChannelLoan(const ChannelLoan&) = delete`

[`L664`](../include/keel/ports.h#L664)

##### `ChannelLoan& operator=(const ChannelLoan&) = delete`

[`L665`](../include/keel/ports.h#L665)

##### `ChannelLoan(ChannelLoan&&) noexcept = default`

[`L666`](../include/keel/ports.h#L666)

##### `ChannelLoan& operator=(ChannelLoan&&) noexcept = default`

[`L667`](../include/keel/ports.h#L667)

##### `~ChannelLoan() = default`

[`L669`](../include/keel/ports.h#L669)

未提交即析构 = Discard（由裸句柄的析构完成，不产生帧）。

##### `explicit operator bool() const noexcept`

[`L672`](../include/keel/ports.h#L672)

合法且可写：既没 Commit/Discard，容量也通过了 `sizeof(T)` 复核。

##### `T* get() noexcept`

[`L675`](../include/keel/ports.h#L675)

段内载荷（零拷贝）。句柄失效后返回 nullptr。

##### `const T* get() const noexcept`

[`L676`](../include/keel/ports.h#L676)

##### `T* operator->() noexcept`

[`L679`](../include/keel/ports.h#L679)

##### `const T* operator->() const noexcept`

[`L680`](../include/keel/ports.h#L680)

##### `T& operator*() noexcept`

[`L681`](../include/keel/ports.h#L681)

##### `const T& operator*() const noexcept`

[`L682`](../include/keel/ports.h#L682)

##### `size_t capacity() const noexcept`

[`L685`](../include/keel/ports.h#L685)

槽位容量（正常路径恒等于 `sizeof(T)`）。

##### `uint64_t seq() const noexcept`

[`L688`](../include/keel/ports.h#L688)

提交后（未提交时是"将要"）得到的序号。

##### `bool Commit()`

[`L691`](../include/keel/ports.h#L691)

发布这一帧。重复提交 / 已被 Publish 作废 / 宿主已销毁时返回 false（不崩溃）。

##### `void Discard() noexcept`

[`L694`](../include/keel/ports.h#L694)

放弃这一帧（幂等）。不调用也可以：析构会自动放弃。

##### `const std::string& error() const noexcept`

[`L697`](../include/keel/ports.h#L697)

容量复核失败的原因（空表示没有失败）。

##### `static ChannelLoan Failed(std::string reason)`

[`L703`](../include/keel/ports.h#L703)

一个"带回失败原因的空句柄"：`OutputPort::Loan()` 失败时用它把原因交给调用方。

不接管任何资源，`operator bool` 为 false。有了它，调用方不必再去翻
`port.last_error()` 才能知道为什么没借到槽位（两处内容相同）。

<a id="c-keel-ports-outputport"></a>
#### class keel::ports::OutputPort&lt;T&gt;

**位置**：[`include/keel/ports.h:720`](../include/keel/ports.h#L720) · **模板**：`template <typename T>` · **继承**：`final : public PortBase`

类型化输出端口：`Publish(const T&)` 或 `Loan()` 零拷贝写。

只接受本组件的**输出**通道：`Bind` 走 `ComponentContext::Publish`，所以
方向写反/名字拼错在这里就失败（并且 `AccessErrors()` 会计数），而不是等到第一帧。

**方法**

##### `OutputPort()`

[`L729`](../include/keel/ports.h#L729)

未注册、未命名的输出端口：方向和 `sizeof(T)` 必须在基类就定下来。

##### `explicit OutputPort(ComponentPorts& owner, const char* channel, const idl::TypeDesc* type = nullptr)`

[`L732`](../include/keel/ports.h#L732)

声明式构造：挂进 `owner` 的遍历链表（`owner` 必须是本对象的基类子对象）。

##### `bool Bind(ComponentContext& ctx, const char* channel)`

[`L737`](../include/keel/ports.h#L737)

显式绑定（未注册端口的形态；也用于"换一个 Context 重新 Bind"）。

##### `bool Bind(ComponentContext& ctx)`

[`L740`](../include/keel/ports.h#L740)

用声明处的名字绑定。

##### `Outcome Publish(const T& value)`

[`L746`](../include/keel/ports.h#L746)

发布一条：一次拷贝进环（`Publisher::PublishEx`），载荷就是 `T` 的内存布局。

失败原因写进 `last_error()`：`kFull` 是 kQueue 的背压（退避重试，不是错误），
`kPayloadTooLarge` 说明 `T` 与通道尺寸不符（Bind 期已拦，走到这里说明段被换过）。

##### `ChannelLoan<T> Loan()`

[`L774`](../include/keel/ports.h#L774)

失败（环满 / 上一笔没提交 / 端口未 Bind）返回一个"空句柄"（`operator bool` 为
false，`error()` 与 `last_error()` 有同一份原因），不抛异常、不崩溃。

<a id="c-keel-ports-inputport"></a>
#### class keel::ports::InputPort&lt;T&gt;

**位置**：[`include/keel/ports.h:817`](../include/keel/ports.h#L817) · **模板**：`template <typename T>` · **继承**：`final : public PortBase`

类型化输入端口：`Read(Frame<T>&)` 零拷贝借用一条，析构/重新 Read 自动归还。

只接受本组件的**输入**通道。两条额外的运行期规则来自 `BorrowFrame`（本层不复制、
不放松）：通道必须是 `kQueue` 语义（零拷贝借用期间写者可能覆盖槽位，`kLatest` 上
没有定义），且必须在部署图里声明了线格式（`ChannelSpec::type`，否则 `sizeof(T)`
没有可比对的对象）。**它们只在第一次 `Read` 时才被检查**——Bind 期拿不到通道的
交付语义与线格式（`ComponentContext` 不暴露它们），失败原因原样放在 `last_error()`。

**方法**

##### `InputPort()`

[`L826`](../include/keel/ports.h#L826)

未注册、未命名的输入端口：方向和 `sizeof(T)` 必须在基类就定下来。

##### `explicit InputPort(ComponentPorts& owner, const char* channel, const idl::TypeDesc* type = nullptr)`

[`L828`](../include/keel/ports.h#L828)

##### `bool Bind(ComponentContext& ctx, const char* channel)`

[`L832`](../include/keel/ports.h#L832)

##### `bool Bind(ComponentContext& ctx)`

[`L834`](../include/keel/ports.h#L834)

##### `Outcome Read(Frame<T>& out)`

[`L845`](../include/keel/ports.h#L845)

借出下一条帧。`true` = 借到了（`out` 里是段内指针，离开作用域自动归还）。

`false` 有两种含义，用 `last_error()` 区分：
  - 空：**没有新帧**（`kEmpty`），不是错误；
  - 非空：失败原因（未 Bind / kLatest / 通道没声明线格式 / 上一帧未归还 / 段布局
    与 `sizeof(T)` 不符）。

`out` 里若还有一帧未归还，会**先归还**再借下一帧，所以
`while (port.Read(frame)) { use(*frame); }` 这种复用写法是正确且推荐的。

<a id="fn-ports-h"></a>
#### 自由函数（4）

##### `template <typename T> constexpr bool IsWirePayload()`

[`L150`](../include/keel/ports.h#L150)

编译期：`T` 能不能作为类型化端口的载荷。

两条：① 零拷贝直读（`idl::IsZeroCopySafe`，与 `Get<T>` 同一口径）；
② `alignof(T)` 不超过 Ring 载荷区的对齐上限。第二条不是洁癖：`dp::Ring` 的载荷
区按 `dp::detail::kMarkStride`（64 B）对齐，槽位偏移是 `sizeof(T)` 的整数倍，
所以只要 `alignof(T) <= 64` 且 `payload_bytes == sizeof(T)`，`reinterpret_cast<T*>`
就一定是自然对齐的。放宽这一条等于允许非对齐访问——在 ARM64 上是真会出错的。

##### `Status MapReadStatus(dp::ReadStatus status)`

[`L898`](../include/keel/ports.h#L898)

##### `Status MapPublishStatus(dp::PublishStatus status)`

[`L911`](../include/keel/ports.h#L911)

##### `Status MapLoanStatus(dp::LoanStatus status)`

[`L923`](../include/keel/ports.h#L923)

<a id="macro-ports-h"></a>
#### 宏（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `#define KEEL_PORTS_ZERO_COPY_REASON "类型化端口的 T 必须能零拷贝直读：trivially copyable + standard layout + " "trivially destructible（共享内存里直接 reinterpret_cast，不做序列化）。" "这是**编译期拒绝**，不是 Build 期：改 T 的定义或改用原始字节访问"` | 编译期拒绝的理由，供 static_assert 复用（信息里点明"编译期"）。 | [`L156`](../include/keel/ports.h#L156) |

（另有 14 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="group-pal"></a>
## 模块：平台适配层（PAL）

> 共享内存、通知、时钟、进程身份与实时线程：把 OS 差异收敛到 L0，向上只暴露最小原语。

<a id="mod-pal-shm-h"></a>
### include/keel/pal/shm.h

[`include/keel/pal/shm.h`](../include/keel/pal/shm.h) · 73 行 · 1 类 · 16 方法

> Keel L0 PAL：命名的共享内存段。

<a id="c-keel-pal-shmsegment"></a>
#### class keel::pal::ShmSegment

**位置**：[`include/keel/pal/shm.h:19`](../include/keel/pal/shm.h#L19)

**方法**

##### `ShmSegment() = default`

[`L21`](../include/keel/pal/shm.h#L21)

##### `~ShmSegment()`

[`L22`](../include/keel/pal/shm.h#L22)

##### `ShmSegment(ShmSegment&& other) noexcept`

[`L24`](../include/keel/pal/shm.h#L24)

##### `ShmSegment& operator=(ShmSegment&& other) noexcept`

[`L25`](../include/keel/pal/shm.h#L25)

##### `ShmSegment(const ShmSegment&) = delete`

[`L26`](../include/keel/pal/shm.h#L26)

##### `ShmSegment& operator=(const ShmSegment&) = delete`

[`L27`](../include/keel/pal/shm.h#L27)

##### `static std::optional<ShmSegment> Create(const std::string& name, size_t bytes, bool hugepage = false)`

[`L30`](../include/keel/pal/shm.h#L30)

创建并清零指定大小的段。同名已存在时失败。

##### `static std::optional<ShmSegment> Open(const std::string& name, size_t bytes, bool hugepage = false)`

[`L34`](../include/keel/pal/shm.h#L34)

打开已存在的段并映射。

##### `bool Protect(size_t offset, size_t length, bool read_only)`

[`L38`](../include/keel/pal/shm.h#L38)

把 [offset, offset+length) 设为只读或恢复可写。失败返回 false。

##### `void* data() const`

[`L40`](../include/keel/pal/shm.h#L40)

##### `size_t size() const`

[`L41`](../include/keel/pal/shm.h#L41)

##### `bool valid() const`

[`L42`](../include/keel/pal/shm.h#L42)

##### `const std::string& name() const`

[`L43`](../include/keel/pal/shm.h#L43)

##### `void Unlink()`

[`L46`](../include/keel/pal/shm.h#L46)

显式销毁（仅创建者应调用）。析构时若仍是创建者会自动调用。

##### `void Adopt()`

[`L53`](../include/keel/pal/shm.h#L53)

接管一个已经 Open 的段：析构时由本对象负责 shm_unlink。

只用于崩溃回收：创建者进程被 SIGKILL 后段名还在，新的发布者 Open
这个段继续用，同时把"名字归我销毁"的责任接过来（见 Publisher::Create）。
对 Create 出来的段是空操作（它本来就是 owner）。

##### `void Relinquish()`

[`L59`](../include/keel/pal/shm.h#L59)

放弃销毁责任，析构只解除映射。用来模拟“创建者已死、名字还在”的段。

<a id="mod-pal-notify-h"></a>
### include/keel/pal/notify.h

[`include/keel/pal/notify.h`](../include/keel/pal/notify.h) · 62 行 · 1 类 · 12 方法 · 2 函数

> Keel L0 PAL：跨进程唤醒原语。

<a id="c-keel-pal-notifier"></a>
#### class keel::pal::Notifier

**位置**：[`include/keel/pal/notify.h:21`](../include/keel/pal/notify.h#L21)

**方法**

##### `Notifier() = default`

[`L23`](../include/keel/pal/notify.h#L23)

##### `~Notifier()`

[`L24`](../include/keel/pal/notify.h#L24)

##### `Notifier(Notifier&& other) noexcept`

[`L26`](../include/keel/pal/notify.h#L26)

##### `Notifier& operator=(Notifier&& other) noexcept`

[`L27`](../include/keel/pal/notify.h#L27)

##### `Notifier(const Notifier&) = delete`

[`L28`](../include/keel/pal/notify.h#L28)

##### `Notifier& operator=(const Notifier&) = delete`

[`L29`](../include/keel/pal/notify.h#L29)

##### `static std::optional<Notifier> Create(const std::string& name)`

[`L32`](../include/keel/pal/notify.h#L32)

创建（计数初值 0）。同名已存在时失败。

##### `static std::optional<Notifier> Open(const std::string& name)`

[`L35`](../include/keel/pal/notify.h#L35)

打开已存在的命名信号量。

##### `void Signal()`

[`L38`](../include/keel/pal/notify.h#L38)

唤醒一个等待者（计数 +1）。

##### `bool Wait(uint64_t timeout_ns)`

[`L41`](../include/keel/pal/notify.h#L41)

等待被唤醒。返回 true 表示被唤醒，false 表示超时。

##### `void Drain()`

[`L44`](../include/keel/pal/notify.h#L44)

丢弃已累积的信号（用于复用同一次等待）。

##### `void Unlink()`

[`L46`](../include/keel/pal/notify.h#L46)

<a id="fn-pal-notify-h"></a>
#### 自由函数（2）

##### `bool FutexWait(uint32_t* word, uint32_t expected, uint64_t timeout_ns)`

[`L58`](../include/keel/pal/notify.h#L58)

段内 futex 唤醒。Linux 上对共享字做 FUTEX_WAIT / FUTEX_WAKE；其它平台返回 false。

##### `void FutexWake(uint32_t* word)`

[`L59`](../include/keel/pal/notify.h#L59)

<a id="mod-pal-clock-h"></a>
### include/keel/pal/clock.h

[`include/keel/pal/clock.h`](../include/keel/pal/clock.h) · 286 行 · 4 类 · 6 方法 · 7 函数

> Keel L0 PAL：时钟与时间戳。

<a id="c-keel-pal-clockmonitor"></a>
#### class keel::pal::ClockMonitor

**位置**：[`include/keel/pal/clock.h:114`](../include/keel/pal/clock.h#L114)

时钟健康度监控：检测墙钟跳变与单调时钟停滞。

跳变判定用的是**两个轴的增量之差**，而不是墙钟增量本身：

    jump = Δrealtime - Δmonotonic

稳定运行时 jump 应接近 0（只剩两个读数的抖动）；|jump| 超过 max_jump_ns
说明墙钟在两次采样之间被拨动过。这样定义使阈值与采样间隔无关，也不会把
“采样间隔 10 ms、墙钟正常走了 10 ms”误判成暴进。

停滞判定需要另一个时间轴：单调时钟停住时，它自己无法度量“停了多久”，
因此用两次采样之间**墙钟的正增量**累计停滞时长（负增量不累计，它会由
跳变检测单独报告）。累计值超过 stall_threshold_ns 即 stalled；单调时钟
恢复前进后 stalled 立即清除。

已知边界：
  - 系统挂起/恢复后，RealtimeNs 前进了挂起时长而 MonotonicNs 没有，因此会
    报一次 jumped_forward。这是两个轴的真实分歧，不是误报。
  - NTP 的缓慢 slew（而非步进）会让 jump 随采样间隔线性累积；只要采样周期
    足够短，正常 slew（典型 ≤ 500 ppm，即 1 s 内 ≤ 0.5 ms）远低于 1 ms/次。
  - 单调源倒退违反契约（比墙钟跳变更严重）。此时归入 stalled（“时钟没有
    正常前进”），且不参与跳变判定，以免误报成墙钟暴进。
  - 两个轴同时冻结（例如整个虚拟机被暂停且恢复后时基没有前进）时没有可
    观测的增量，本监控无法发现；这种场景需要外部心跳/看门狗。
  - 墙钟冻结但采样很密（每次 Δmonotonic 都小于 max_jump_ns）时，单次判定
    不会触发；last_offset_ns 会持续变大，上层可据此做累计漂移监控。
  - 两个读数不是原子取得的：线程若恰在 MonotonicNs 与 RealtimeNs 之间被
    抢占，抢占时长会表现为一次向前跳变。默认 1 ms 阈值远大于实测的亚微秒
    采样抖动；对抢占极度敏感的场合应提高监控线程优先级或改用双读采样。
  - 第一次 Sample() 只建立基线，不判定。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::pal::ClockMonitor::Config`](#s-keel-pal-clockmonitor-config) | [`L116`](../include/keel/pal/clock.h#L116) |
| [`struct keel::pal::ClockMonitor::Reading`](#s-keel-pal-clockmonitor-reading) | [`L122`](../include/keel/pal/clock.h#L122) |
| [`struct keel::pal::ClockMonitor::Status`](#s-keel-pal-clockmonitor-status) | [`L138`](../include/keel/pal/clock.h#L138) |

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using TimeSource = std::function<Reading()>` | 注入式时间源。为空时走平台函数（生产路径）；非空仅用于测试/仿真。 | [`L128`](../include/keel/pal/clock.h#L128) |

**方法**

##### `ClockMonitor()`

[`L131`](../include/keel/pal/clock.h#L131)

生产构造：每次 Sample() 调用 MonotonicNs() + RealtimeNs()。

##### `explicit ClockMonitor(Config cfg)`

[`L132`](../include/keel/pal/clock.h#L132)

##### `ClockMonitor(Config cfg, TimeSource source)`

[`L135`](../include/keel/pal/clock.h#L135)

注入式构造：source 每次返回一对读数，用于确定性地构造跳变/停滞场景。

##### `bool Sample()`

[`L151`](../include/keel/pal/clock.h#L151)

每次采样调用一次。返回本次是否发现**任何**异常（跳变或停滞）。
出现异常时 status() 的对应标志与 anomalies 已更新；未出现时三个标志清零。

##### `const Status& status() const`

[`L153`](../include/keel/pal/clock.h#L153)

##### `void Reset()`

[`L156`](../include/keel/pal/clock.h#L156)

清空统计与基线（下一次 Sample() 重新建立基线）。

<a id="s-keel-pal-clockmonitor-config"></a>
##### struct keel::pal::ClockMonitor::Config

**位置**：[`include/keel/pal/clock.h:116`](../include/keel/pal/clock.h#L116)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t max_jump_ns = 1000000` | 单次采样跳变超过它算异常（默认 1 ms） | [`L117`](../include/keel/pal/clock.h#L117) |
| `uint64_t stall_threshold_ns = 50000000` | 单调时钟停滞超过它算异常（默认 50 ms） | [`L118`](../include/keel/pal/clock.h#L118) |

<a id="s-keel-pal-clockmonitor-reading"></a>
##### struct keel::pal::ClockMonitor::Reading

**位置**：[`include/keel/pal/clock.h:122`](../include/keel/pal/clock.h#L122)

一次采样得到的两个时间轴读数，单位纳秒。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t monotonic_ns = 0` | — | [`L123`](../include/keel/pal/clock.h#L123) |
| `uint64_t realtime_ns = 0` | — | [`L124`](../include/keel/pal/clock.h#L124) |

<a id="s-keel-pal-clockmonitor-status"></a>
##### struct keel::pal::ClockMonitor::Status

**位置**：[`include/keel/pal/clock.h:138`](../include/keel/pal/clock.h#L138)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool jumped_backward = false` | 墙钟倒退 | [`L139`](../include/keel/pal/clock.h#L139) |
| `bool jumped_forward = false` | 墙钟暴进 | [`L140`](../include/keel/pal/clock.h#L140) |
| `bool stalled = false` | 单调时钟停滞 | [`L141`](../include/keel/pal/clock.h#L141) |
| `uint64_t max_seen_jump_ns = 0` | — | [`L142`](../include/keel/pal/clock.h#L142) |
| `uint64_t samples = 0` | — | [`L143`](../include/keel/pal/clock.h#L143) |
| `uint64_t anomalies = 0` | — | [`L144`](../include/keel/pal/clock.h#L144) |
| `int64_t last_offset_ns = 0` | 最近一次采样时“墙钟 - 单调时钟”的偏移，用于诊断漂移 | [`L146`](../include/keel/pal/clock.h#L146) |

<a id="fn-pal-clock-h"></a>
#### 自由函数（7）

##### `uint64_t MonotonicNs()`

[`L61`](../include/keel/pal/clock.h#L61)

单调时钟，返回纳秒（CLOCK_MONOTONIC，走 vDSO）。保证同一进程内不倒退
（时钟源故障除外）。起点未定义，不要持久化。

##### `uint64_t MonotonicResolutionNs()`

[`L66`](../include/keel/pal/clock.h#L66)

单调时钟的分辨率（纳秒），即两个读数之间可分辨的最小间隔。
由 clock_getres 报告（Linux 通常报 1 ns，但单次读取成本约 20~30 ns）。
返回 0 表示当前平台无法取得分辨率，调用方应按 1 ns 处理。

##### `uint64_t RealtimeNs()`

[`L70`](../include/keel/pal/clock.h#L70)

墙钟：纳秒自 Unix epoch（UTC）。适合跨进程/跨机的绝对时间戳。
系统时间在 1970 之前时返回 0，绝不回绕成巨大正数。

##### `bool TryTaiNs(uint64_t* out_ns)`

[`L74`](../include/keel/pal/clock.h#L74)

TAI 时钟：纳秒自 TAI epoch。成功返回 true。
失败时不写墙钟、不写单调钟，避免和 TAI 轴混用。

##### `uint64_t TaiNs()`

[`L78`](../include/keel/pal/clock.h#L78)

TAI 时钟：纳秒自 TAI epoch。无 CLOCK_TAI 时返回 0，不再回退 RealtimeNs。
不自研 gPTP；外部 linuxptp 负责把 CLOCK_TAI 驯到 PTP。

##### `bool TryPhcNs(uint64_t* out_ns)`

[`L81`](../include/keel/pal/clock.h#L81)

读第一块可用 PHC（/dev/ptp0 …）。没有设备或读失败返回 false。

##### `bool PhcAvailable()`

[`L82`](../include/keel/pal/clock.h#L82)

（另有 6 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-pal-process-h"></a>
### include/keel/pal/process.h

[`include/keel/pal/process.h`](../include/keel/pal/process.h) · 27 行 · 2 函数

> Keel L0 PAL：进程身份与存活探测。

<a id="fn-pal-process-h"></a>
#### 自由函数（2）

##### `uint64_t CurrentProcessId()`

[`L15`](../include/keel/pal/process.h#L15)

当前进程 id。写进段头作为写者身份（不跨 PID 命名空间使用）。

##### `bool ProcessAlive(uint64_t pid)`

[`L24`](../include/keel/pal/process.h#L24)

`pid` 是否仍能执行代码。

僵尸进程返回 false：它已经不可能再写共享内存，只是父进程还没 wait；
此时 `kill(pid, 0)` 仍然成功，单靠它会把崩溃回收永久卡住。

判定是保守的：PID 命名空间不同、/proc 不可读、或 kill 返回 EPERM 时，
都当作"存活"——宁可拒绝接管，也不能把活写者的段抢走。

<a id="mod-pal-rt-h"></a>
### include/keel/pal/rt.h

[`include/keel/pal/rt.h`](../include/keel/pal/rt.h) · 322 行 · 1 枚举 · 2 类 · 9 函数 · 2 常量

> Keel L0 PAL：实时线程的落地配置。

<a id="e-keel-pal-rtpolicy"></a>
#### enum keel::pal::RtPolicy

**位置**：[`include/keel/pal/rt.h:138`](../include/keel/pal/rt.h#L138)

实时调度策略。覆盖三个实时类：本模块的 `priority` 语义是「提高优先级」，
而 SCHED_OTHER 的 sched_priority 恒为 0（降级不是本模块的职责，调用方要
降级自己 pthread_setschedparam）。

`kNone` 只出现在 RtStatus::policy_actual 里，表示「当前不是实时类」。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kNone` | 非实时策略（SCHED_OTHER / BATCH / IDLE） |
| `kFifo` | SCHED_FIFO：同优先级不轮转，跑到底或被更高优先级抢占 |
| `kRr` | SCHED_RR：同优先级按时间片轮转（默认 100 ms） |
| `kDeadline` | SCHED_DEADLINE：CBS，按 runtime/period 分配带宽（只能 sched_setattr） |

<a id="s-keel-pal-rtconfig"></a>
#### struct keel::pal::RtConfig

**位置**：[`include/keel/pal/rt.h:159`](../include/keel/pal/rt.h#L159)

RT 线程的期望配置。字段的语义是「请求」，允许平台做不到。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 线程名，便于 top/ps/调试器定位。空 = 不改名。<br>截断到 15 字节（内核 TASK_COMM_LEN 限制）。 | [`L162`](../include/keel/pal/rt.h#L162) |
| `int core = -1` | 期望独占的逻辑核号（0 基，系统编号）。-1 = 不绑核（默认）。<br>其他负值、以及超出平台可表达范围的核号会被拒绝并写入 warning。 | [`L166`](../include/keel/pal/rt.h#L166) |
| `int priority = 0` | &gt;0 时尝试提高调度优先级；0 = 不改（默认）。<br>映射到 `policy` 指定的实时类 + sched_priority（上限受 RLIMIT_RTPRIO 限制）。<br>非特权用户通常失败。<br><br>**policy == kDeadline 时不使用本字段**：DL 没有 sched_priority（内核要求<br>它是 0），带宽由 deadline_runtime_ns / deadline_period_ns 描述；此时非零的<br>priority 会被忽略并记一条 warning。 | [`L175`](../include/keel/pal/rt.h#L175) |
| `RtPolicy policy = RtPolicy::kFifo` | 请求的实时调度策略，只在 priority &gt; 0（或 policy == kDeadline）时生效。<br>默认 kFifo 是历史行为：旧调用方只填 priority，语义就是「切 SCHED_FIFO +<br>sched_priority」。 | [`L180`](../include/keel/pal/rt.h#L180) |
| `uint64_t deadline_runtime_ns = 0` | SCHED_DEADLINE 的 runtime 与 period（纳秒）。**隐含 deadline = period**<br>（周期任务的标准形式，也是执行器唯一能表达的形式）。<br><br>只在 policy == kDeadline 时使用；两者都必须 &gt; 0，且<br>`kMinDeadlineRuntimeNs <= runtime <= period`。全 0 表示「没声明」。 | [`L187`](../include/keel/pal/rt.h#L187) |
| `uint64_t deadline_period_ns = 0` | — | [`L188`](../include/keel/pal/rt.h#L188) |
| `bool lock_memory = false` | true 时尝试锁定进程内存（防止换页造成的不可预测延迟）。<br>进程级、幂等，成功一次即可；受 RLIMIT_MEMLOCK / 工作集配额限制。 | [`L192`](../include/keel/pal/rt.h#L192) |

<a id="s-keel-pal-rtstatus"></a>
#### struct keel::pal::RtStatus

**位置**：[`include/keel/pal/rt.h:197`](../include/keel/pal/rt.h#L197)

一次 ApplyToCurrentThread 的**实测**结果。全部为 false 表示「什么都没做成，
但进程照常运行」——这是合法状态。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool affinity_applied = false` | 亲和性是否已按要求生效（事后查询确认，非 API 返回值）。 | [`L199`](../include/keel/pal/rt.h#L199) |
| `int core_actual = -1` | 当前线程实际独占绑定的核号；未独占（绑了多个核、没绑、或查询失败）为 -1。<br>即使 affinity_applied=false 也会填写，用于诊断「到底绑到哪了」。 | [`L203`](../include/keel/pal/rt.h#L203) |
| `bool priority_applied = false` | 优先级是否已按要求提高（切到了请求的实时类且 sched_priority 相符）。 | [`L206`](../include/keel/pal/rt.h#L206) |
| `int priority_actual = 0` | 设置后的实际 sched_priority。失败时同样填写当前真实值，便于诊断。 | [`L209`](../include/keel/pal/rt.h#L209) |
| `RtPolicy policy_actual = RtPolicy::kNone` | 设置后（或调用前）的实测调度策略。kNone = 当前不是实时策略<br>（SCHED_OTHER / BATCH / IDLE），此时 priority_actual 恒为 0。 | [`L213`](../include/keel/pal/rt.h#L213) |
| `bool deadline_applied = false` | DL 是否已按要求生效：`sched_getattr` 回读 policy == SCHED_DEADLINE **且**<br>runtime/period 与请求相符。请求 policy != kDeadline 时恒为 false。 | [`L217`](../include/keel/pal/rt.h#L217) |
| `uint64_t deadline_runtime_actual_ns = 0` | 回读到的 DL 参数（纳秒）。未生效 / 不是 DL 时为 0。<br>诊断用：非 root 时可以确认「内核到底有没有接受这三个参数」。 | [`L221`](../include/keel/pal/rt.h#L221) |
| `uint64_t deadline_period_actual_ns = 0` | — | [`L222`](../include/keel/pal/rt.h#L222) |
| `int deadline_error = 0` | 应用 DL 失败时的 errno（EPERM=1、EINVAL=22、EBUSY=16、ENOSYS=38）。<br>0 表示没失败（含「没请求 DL」）。 | [`L226`](../include/keel/pal/rt.h#L226) |
| `bool memory_locked = false` | 进程内存是否处于锁定状态（含「之前某次调用已经成功」的情形）。 | [`L229`](../include/keel/pal/rt.h#L229) |
| `std::string warning` | 所有非致命失败、降级、以及「生效了但语义有折扣」的说明<br>（例如 priority 被 sched_get_priority_max 夹紧），多条以 "; " 连接。<br>空字符串 = 全部如请求生效且语义无折扣。 | [`L234`](../include/keel/pal/rt.h#L234) |

<a id="fn-pal-rt-h"></a>
#### 自由函数（9）

##### `RtStatus ApplyToCurrentThread(const RtConfig& cfg)`

[`L246`](../include/keel/pal/rt.h#L246)

把**当前线程**按配置设置好，在 RT 线程的入口处调用。不抛异常、不 abort。

执行顺序：绑核 → 优先级（或 DL） → 锁内存 → 改名。顺序不构成契约，但绑核放在最前：
它决定线程之后的 cache 归属，越早越省一次迁移。
任何一项失败都只写 warning，后续项继续尝试（一项失败不该拖累另一项）。

返回值是「实测结果」，不是「请求被接受」。典型失败：非特权用户设
SCHED_FIFO / SCHED_RR / SCHED_DEADLINE -&gt; priority_applied / deadline_applied
= false + warning。

##### `bool SetCurrentThreadDeadline(uint64_t runtime_ns, uint64_t period_ns, int* error)`

[`L264`](../include/keel/pal/rt.h#L264)

把**当前线程**切到 SCHED_DEADLINE（runtime/period，隐含 deadline = period）。

这是 DL 的**唯一**落地方式：POSIX 的 pthread_attr_t / pthread_setschedparam 只能
表达 sched_priority，装不下这三个参数（实测见文件头）。返回 true 表示内核接受了
参数并完成了准入（EBUSY 也会返回 false，见 *error）。

失败时把 errno 写进 *error（可为 nullptr）并返回 false：
  EPERM  没有 CAP_SYS_NICE（非 root 必然如此，RLIMIT_RTPRIO 对 DL 无效）
  EBUSY  准入控制失败：runtime/period 之和超过 root domain 的
         0.95 × CPU 数（`sched_rt_runtime_us / sched_rt_period_us`），
         或与其它 DL 线程/进程抢同一份带宽
  EINVAL 参数非法（runtime &gt; period、runtime &lt; 1024 ns、period 不在
         [sched_deadline_period_min_us, sched_deadline_period_max_us] 内）
  ENOSYS 本平台/本 libc 没有 sched_setattr（非 Linux，或头文件太旧）

不抛异常、不 abort：与 ApplyToCurrentThread 的「失败不致命」同一条约定。

##### `bool QueryCurrentThreadDeadline(uint64_t* runtime_ns, uint64_t* period_ns, int* error)`

[`L271`](../include/keel/pal/rt.h#L271)

回读当前线程的 DL 参数（sched_getattr）。

返回 true 表示当前线程**确实**是 SCHED_DEADLINE，此时把实测的 runtime/period
写进出参（可为 nullptr）。返回 false 表示不是 DL，或查询失败；此时出参被清 0，
*error 只在查询**失败**时非 0（「不是 DL」不是错误）。

##### `bool LockProcessMemory(std::string* error)`

[`L280`](../include/keel/pal/rt.h#L280)

尝试锁定整个进程的内存（POSIX: mlockall(MCL_CURRENT|MCL_FUTURE)）。

幂等，进程级，成功一次之后后续调用直接返回 true。失败时把原因写入
*error（可为 nullptr）：POSIX 通常是 EPERM/EAGAIN，指向 RLIMIT_MEMLOCK
或 CAP_IPC_LOCK。
成功时会把 *error 清空，因此调用方可以复用同一个 string：「*error 非空」
恒等于「本次没有得到请求的效果」，不需要在每次调用前手动重置。

##### `bool LockMemoryRange(void* address, size_t bytes, std::string* error)`

[`L297`](../include/keel/pal/rt.h#L297)

锁定一段已映射的内存（mlock）。

存在的理由：LockProcessMemory 作用于**整个进程**，而调用方常常只关心少数
热缓冲区（SHM 段、环形缓冲、索引表）——本模块不知道哪些是热路径，所以提供
这个更细粒度的原语，语义与 mlockall 一致。

受 RLIMIT_MEMLOCK 约束：超出配额时 mlock 返回 ENOMEM，调用方应记 warning
并降级运行，而不是当成致命错误。

没有配对的 Unlock：本模块的定位是「进程生命周期内常驻的热缓冲区」，
锁到进程退出由内核回收。若需要锁后释放（例如轮换大缓冲区），请直接调用
munlock，不要绕道本模块。

address 需页对齐以外的偏移也可（内核按页处理），但 bytes 为 0 或
address 为空时返回 false。

##### `bool SetCurrentThreadName(const std::string& name, std::string* error)`

[`L301`](../include/keel/pal/rt.h#L301)

给**当前线程**改名（pthread_setname_np，Linux 上限 15 字节）。
名字只是诊断信息，失败一律非致命；*error 可为 nullptr。

##### `bool EnableHighResolutionTimers()`

[`L307`](../include/keel/pal/rt.h#L307)

尝试把进程切到高精度定时器模式。返回本次之后是否处于高精度模式（幂等）。

Linux: 无需操作（nanosleep/clock_nanosleep 直接由 hrtimer 驱动），恒返回 true。
保留接口是为了让调用方的「启动 / 收尾」成对写法跨平台一致。

##### `void DisableHighResolutionTimers()`

[`L311`](../include/keel/pal/rt.h#L311)

撤销一次 EnableHighResolutionTimers。Linux 上没有需要撤销的内核状态，
因此是空操作；未 Enable 过时调用同样安全。

##### `bool IsCurrentThreadOnCore(int core)`

[`L319`](../include/keel/pal/rt.h#L319)

当前线程是否**恰好**被绑定在 core 这一个核上（验证用）。

语义是「独占」：亲和性集合必须等于 {core}。绑在 {3,4} 上问 core=3 返回 false
——验证「真的绑住了」这个用途上，独占判定才有意义。
另需注意：这只证明**允许**在 core 上运行，不证明此刻正跑在 core 上；
要后者请用 sched_getcpu。

<a id="const-pal-rt-h"></a>
#### 常量（2）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr int kNativeSchedDeadline = 6` | Linux 的 SCHED_DEADLINE 数值（ABI 从 3.14 起固定为 6）。<br><br>不直接用 glibc 的 `SCHED_DEADLINE` 宏：它只在 `_GNU_SOURCE` 下可见，而本头文件<br>会被上层（include/keel/scheduler.h）include——上层不该为了一个数值被迫定义特性<br>宏。src/pal/rt_posix.cc 用 static_assert 把它钉在 `SCHED_DEADLINE` 上。 | [`L150`](../include/keel/pal/rt.h#L150) |
| `constexpr uint64_t kMinDeadlineRuntimeNs = 1024` | DL 的 runtime 下界（纳秒）：内核 `__checkparam_dl` 拒绝更小的值。实测边界是<br>1023 ns -&gt; EINVAL、1024 ns -&gt; 通过，**与 period 无关**（100 µs 与 4 s 的 period<br>上边界相同）。它不是 sysctl 而是内核里的固定粒度；本模块据此在**应用之前**<br>挡住必然 EINVAL 的配置，而不是等 sched_setattr 失败后降级。 | [`L156`](../include/keel/pal/rt.h#L156) |

<a id="group-exec"></a>
## 模块：执行与确定性

> 组件模型、执行器、调度器、依赖图、相位锁定与运行期上下文，决定「谁在什么时候跑」。

<a id="mod-executor-h"></a>
### include/keel/executor.h

[`include/keel/executor.h`](../include/keel/executor.h) · 225 行 · 3 类 · 14 方法

> Keel 执行模型：组件、执行器。

<a id="s-keel-componentstats"></a>
#### struct keel::ComponentStats

**位置**：[`include/keel/executor.h:109`](../include/keel/executor.h#L109)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L110`](../include/keel/executor.h#L110) |
| `uint64_t steps = 0` | — | [`L111`](../include/keel/executor.h#L111) |
| `uint64_t overruns = 0` | 单步超过周期 | [`L112`](../include/keel/executor.h#L112) |
| `uint64_t max_step_ns = 0` | — | [`L113`](../include/keel/executor.h#L113) |
| `uint64_t total_step_ns = 0` | — | [`L114`](../include/keel/executor.h#L114) |

**方法**

##### `double mean_us() const`

[`L116`](../include/keel/executor.h#L116)

##### `double max_us() const`

[`L119`](../include/keel/executor.h#L119)

<a id="c-keel-component"></a>
#### class keel::Component

**位置**：[`include/keel/executor.h:125`](../include/keel/executor.h#L125)

用户组件基类。子类实现 Step()。只写 Step() 的旧代码不用改。

**方法**

##### `virtual ~Component() = default`

[`L127`](../include/keel/executor.h#L127)

##### `virtual bool Configure(ComponentContext&)`

[`L130`](../include/keel/executor.h#L130)

取端口、缓存发布端和订阅端。返回 false 时进程不起线程。

##### `virtual bool Activate()`

[`L133`](../include/keel/executor.h#L133)

Configure 成功之后、进入周期之前调用。

##### `virtual void Finalize()`

[`L136`](../include/keel/executor.h#L136)

Stop 之后、Context 析构之前调用。

##### `virtual bool Step() = 0`

[`L139`](../include/keel/executor.h#L139)

返回 false 表示请求停止整个执行器。

##### `void set_name(std::string n)`

[`L142`](../include/keel/executor.h#L142)

执行器注入的名称（用于统计）。

##### `const std::string& name() const`

[`L143`](../include/keel/executor.h#L143)

<a id="c-keel-executor"></a>
#### class keel::Executor

**位置**：[`include/keel/executor.h:150`](../include/keel/executor.h#L150)

固定周期执行器。

**方法**

##### `void Add(std::unique_ptr<Component> c, std::string name)`

[`L152`](../include/keel/executor.h#L152)

##### `size_t size() const`

[`L159`](../include/keel/executor.h#L159)

##### `bool Run(double rate_hz, std::chrono::milliseconds duration)`

[`L162`](../include/keel/executor.h#L162)

以 `rate_hz` 跑 `duration`。返回是否全部正常结束。

##### `const std::vector<ComponentStats>& stats() const`

[`L208`](../include/keel/executor.h#L208)

##### `void PrintStats(std::FILE* out = stdout) const`

[`L210`](../include/keel/executor.h#L210)

<a id="alias-executor-h"></a>
#### 类型别名（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Clock = std::chrono::steady_clock` | — | [`L47`](../include/keel/executor.h#L47) |

<a id="mod-scheduler-h"></a>
### include/keel/scheduler.h

[`include/keel/scheduler.h`](../include/keel/scheduler.h) · 1037 行 · 2 枚举 · 3 类 · 19 方法 · 3 函数 · 5 常量

> Keel 多线程调度器：每个组件独占一个线程、固定节拍、尽力绑核。

<a id="e-keel-schedpolicy"></a>
#### enum keel::SchedPolicy

**位置**：[`include/keel/scheduler.h:149`](../include/keel/scheduler.h#L149)

调度策略。对应 Linux 的调度类：

  kAuto  → **兼容旧写法**：priority &gt; 0 视为 kFifo，否则 kOther。
           旧代码只填 `priority` 就表示"要实时优先级"，本字段是后加的，
           不能让既有调用方突然变成"policy=other + priority=80"的非法配置。
  kOther → SCHED_OTHER（CFS，普通分时，任何用户可用；nice 只在这里有效）
  kFifo  → SCHED_FIFO（实时、同优先级不轮转；需 CAP_SYS_NICE）
  kRr    → SCHED_RR（实时、同优先级按时间片轮转；需 CAP_SYS_NICE）
  kDeadline → SCHED_DEADLINE（CBS：按 deadline_runtime_ns / deadline_period_ns
           分配带宽；隐式 deadline = period；需 CAP_SYS_NICE）。
           **只能运行期落地**（sched_setattr），没有 pthread_attr_t 表达方式。

与部署层 `deploy::SchedulePolicy` 是两个独立枚举：deployment.h 是加载期
纯数据层，不该为了复用枚举把 pthread/sched 拖进来；映射在 executor_plan.h。

**取值**：`kAuto`、`kOther`、`kFifo`、`kRr`、`kDeadline`

<a id="s-keel-scheduleconfig"></a>
#### struct keel::ScheduleConfig

**位置**：[`include/keel/scheduler.h:204`](../include/keel/scheduler.h#L204)

单个组件的调度配置。

字段分两类：
  - **创建期**（必须在 pthread_create 之前生效）：`stack_kb`、`policy` 与
    `priority`（fifo/rr）。由 ConfigureThreadAttributes 写进 pthread_attr_t。
  - **入口期**（线程跑起来后第一件事，仍早于第一次 Step）：绑核、nice、
    `policy=kDeadline` 的整个 DL 落地（sched_setattr），以及创建期降级后的补救
    （非特权进程的 EPERM）。栈与 fifo/rr 的调度策略无法在运行期补救，这也是
    它们必须走创建期的原因；DL 相反——它**只能**在运行期落地（见文件头与
    docs/66 §11）。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`enum keel::ScheduleConfig::OverrunPolicy`](#e-keel-scheduleconfig-overrunpolicy) | [`L215`](../include/keel/scheduler.h#L215) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 统计名；同时写入组件 | [`L205`](../include/keel/scheduler.h#L205) |
| `double rate_hz = 1000.0` | 固定节拍 | [`L206`](../include/keel/scheduler.h#L206) |
| `int core = -1` | -1 = 不绑核；&gt;= 0 = 尝试绑到该逻辑核 | [`L207`](../include/keel/scheduler.h#L207) |
| `SchedPolicy policy = SchedPolicy::kAuto` | kAuto 时由 priority 决定（旧写法） | [`L208`](../include/keel/scheduler.h#L208) |
| `int priority = 0` | fifo/rr 的 sched_priority（1..99）；other 必须 0 | [`L209`](../include/keel/scheduler.h#L209) |
| `int nice = 0` | -20..19；只有 SCHED_OTHER 有效（0 = 不改） | [`L210`](../include/keel/scheduler.h#L210) |
| `size_t stack_kb = 0` | 0 = 平台默认栈；否则 pthread_attr_setstacksize | [`L211`](../include/keel/scheduler.h#L211) |
| `uint64_t budget_ns = 0` | 0 = 不限制；&gt; 0 时单步超过它也算 overrun | [`L212`](../include/keel/scheduler.h#L212) |
| `OverrunPolicy overrun_policy = OverrunPolicy::kCount` | — | [`L216`](../include/keel/scheduler.h#L216) |
| `std::atomic<bool>* abort_flag = nullptr` | kAbort 时置真。不拥有。空 = 只计数。 | [`L218`](../include/keel/scheduler.h#L218) |
| `void (*on_overrun)(const char* name, uint64_t step_ns, void* user) = nullptr` | kReport 时调用。空 = 只计数。 | [`L220`](../include/keel/scheduler.h#L220) |
| `void* overrun_user = nullptr` | — | [`L221`](../include/keel/scheduler.h#L221) |
| `uint64_t deadline_runtime_ns = 0` | SCHED_DEADLINE 的带宽声明（纳秒，**隐含 deadline = period**）。<br><br>policy=kDeadline 时两个都必须 &gt; 0，且 runtime ∈ [1024, period]；其它策略必须<br>为 0（给了就是矛盾配置，Start() 直接拒绝——与「fifo + 非零 nice」同一条约定，<br>因为写它的人相信这两个字段会生效）。<br><br>语义是**最坏**占用（WCET 量级），不是实测平均：内核按它做准入，并按它保证<br>每个周期能拿到的 CPU 时间。周期环填「一个周期里最长的那次 Step」即可。 | [`L231`](../include/keel/scheduler.h#L231) |
| `uint64_t deadline_period_ns = 0` | — | [`L232`](../include/keel/scheduler.h#L232) |
| `std::string poll_mode` | 空 / adaptive / block / spin。adaptive：短自旋 → yield → 阻塞。 | [`L235`](../include/keel/scheduler.h#L235) |
| `uint64_t slot_offset_ns = 0` | TT 静态时隙：第一拍相对启动时刻的偏移。0 表示与周期起点对齐。 | [`L238`](../include/keel/scheduler.h#L238) |

**方法**

##### `SchedPolicy effective_policy() const`

[`L242`](../include/keel/scheduler.h#L242)

kAuto 的落点：priority &gt; 0 是旧 API 的"请求实时优先级"，等价于 kFifo。
显式给了 kOther/kFifo/kRr/kDeadline 时原样返回（不会被 priority 改写）。

<a id="e-keel-scheduleconfig-overrunpolicy"></a>
##### enum keel::ScheduleConfig::OverrunPolicy

**位置**：[`include/keel/scheduler.h:215`](../include/keel/scheduler.h#L215)

超期之后做什么。默认只计数，不改变现有停机行为。

**取值**：`kCount`、`kReport`、`kAbort`

<a id="c-keel-scheduler"></a>
#### class keel::Scheduler

**位置**：[`include/keel/scheduler.h:419`](../include/keel/scheduler.h#L419)

多线程固定节拍调度器。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Scheduler::Stats`](#s-keel-scheduler-stats) | [`L422`](../include/keel/scheduler.h#L422) |

**方法**

##### `explicit Scheduler(std::vector<ScheduleConfig> configs)`

[`L482`](../include/keel/scheduler.h#L482)

##### `Scheduler(std::vector<ScheduleConfig> configs, std::vector<std::unique_ptr<Component>> components)`

[`L489`](../include/keel/scheduler.h#L489)

便捷构造：configs 与 components 按下标一一对应。
尺寸不一致时组件全部保持未绑定，Start() 会返回 false。

##### `~Scheduler()`

[`L501`](../include/keel/scheduler.h#L501)

##### `Scheduler(const Scheduler&) = delete`

[`L503`](../include/keel/scheduler.h#L503)

##### `Scheduler& operator=(const Scheduler&) = delete`

[`L504`](../include/keel/scheduler.h#L504)

##### `bool SetComponent(size_t index, std::unique_ptr<Component> component)`

[`L508`](../include/keel/scheduler.h#L508)

为第 index 个调度项绑定组件（接管所有权）。必须在 Start() 之前调用。
运行中返回 false，避免线程手里的裸指针失效。

##### `size_t size() const`

[`L518`](../include/keel/scheduler.h#L518)

##### `bool running() const`

[`L520`](../include/keel/scheduler.h#L520)

##### `const std::string& start_error() const`

[`L525`](../include/keel/scheduler.h#L525)

最近一次 Start() 失败的原因；空字符串表示没失败（成功时清空）。
只在调用 Start() 的线程上读（不加锁：与 running_ 一样属于"生命周期由
调用方串行化"的约定）。

##### `bool Start()`

[`L532`](../include/keel/scheduler.h#L532)

为每个 config 起一个独占线程。重复调用是幂等的（已有线程时直接返回 true）。

失败（返回 false）只有三种原因：配置非法（见 ScheduleConfigError）、组件没绑全、
线程创建失败。**权限不足不是失败**：非特权的 SCHED_FIFO/RR 会降级成
SCHED_OTHER 并在 stats() 里报告，见文件头。

##### `void Stop()`

[`L584`](../include/keel/scheduler.h#L584)

停止并 join 所有线程。没 Start 过、或重复调用都安全。

##### `bool Run(std::chrono::milliseconds duration)`

[`L599`](../include/keel/scheduler.h#L599)

跑 duration 后自动停（内部 Start → sleep → Stop）。
返回 false 表示 Start() 失败，或期间有组件通过 Step() 返回 false 提前退出。

##### `std::vector<Stats> stats() const`

[`L610`](../include/keel/scheduler.h#L610)

每个组件一份统计快照。线程运行中调用也安全（逐字段原子读取）。

##### `void PrintStats(std::FILE* out = stdout) const`

[`L635`](../include/keel/scheduler.h#L635)

<a id="s-keel-scheduler-stats"></a>
##### struct keel::Scheduler::Stats

**位置**：[`include/keel/scheduler.h:422`](../include/keel/scheduler.h#L422)

每个组件一份统计。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L423`](../include/keel/scheduler.h#L423) |
| `uint64_t steps = 0` | — | [`L424`](../include/keel/scheduler.h#L424) |
| `uint64_t overruns = 0` | 单步超过 period 或 budget | [`L425`](../include/keel/scheduler.h#L425) |
| `uint64_t max_step_ns = 0` | — | [`L426`](../include/keel/scheduler.h#L426) |
| `uint64_t total_step_ns = 0` | — | [`L427`](../include/keel/scheduler.h#L427) |
| `uint64_t max_late_ns = 0` | 等待截止时刻后实际开始 Step 的最大迟到量 | [`L428`](../include/keel/scheduler.h#L428) |
| `uint64_t total_late_ns = 0` | 迟到量累计（分母见 steps，统计"唤醒抖动"） | [`L429`](../include/keel/scheduler.h#L429) |
| `int core_actual = -1` | 实际绑上的核，-1 表示没绑上 | [`L430`](../include/keel/scheduler.h#L430) |
| `bool priority_applied = false` | 请求的实时策略（fifo/rr 的优先级，或 DL 的带宽）是否真的生效。<br>  - fifo/rr：创建期 attr 生效，或入口期 pthread_setschedparam 补救成功；<br>  - deadline：入口期 sched_setattr 成功**且** sched_getattr 回读相符<br>    （DL 没有创建期路径，所以 priority_at_create 对 DL 恒为 false）。 | [`L436`](../include/keel/scheduler.h#L436) |
| `bool priority_at_create = false` | 是否**创建期**就已生效（true = pthread_attr_t 那条路径成功）。<br>`priority_applied && !priority_at_create` 表示创建期失败、入口补救成功<br>——在 Linux 上极罕见（两者查的是同一个 CAP_SYS_NICE/RLIMIT_RTPRIO）。<br>**policy=deadline 恒为 false**：DL 只能运行期落地（见文件头）。 | [`L442`](../include/keel/scheduler.h#L442) |
| `int priority_error = 0` | 没生效时的 errno（EPERM=1、EINVAL=22……）。 | [`L445`](../include/keel/scheduler.h#L445) |
| `uint64_t deadline_runtime_ns = 0` | DL 的实测回读（sched_getattr）：runtime / period，单位纳秒。<br>0 = 当前不是 SCHED_DEADLINE（没请求 DL，或请求被降级）。<br>这是「DL 真的生效了」的**直接证据**：非 root 时它们是 0，有 CAP_SYS_NICE<br>时必须是请求的那个值（见 docs/66 §11.4）。 | [`L451`](../include/keel/scheduler.h#L451) |
| `uint64_t deadline_period_ns = 0` | — | [`L452`](../include/keel/scheduler.h#L452) |
| `int create_error = 0` | 带实时属性的 pthread_create 返回码。0 = 用显式调度属性创建成功；<br>EPERM = 非特权降级（保留了栈属性，策略退回 SCHED_OTHER）。<br>这个字段是"创建期属性确实进了 attr"的直接证据：默认属性的<br>pthread_create 永远不会返回 EPERM。<br>**policy=deadline 恒为 0**：attr 里不带调度策略（装不下 DL 参数），<br>pthread_create 不会因权限失败；DL 的权限证据在 priority_error。 | [`L460`](../include/keel/scheduler.h#L460) |
| `bool nice_applied = false` | 请求的 nice 是否生效（只有 SCHED_OTHER 会设；0 = 没请求）。 | [`L463`](../include/keel/scheduler.h#L463) |
| `int nice_error = 0` | 没生效时的 errno：非特权进程把 nice 调**小**（提高优先级）会 EACCES。 | [`L466`](../include/keel/scheduler.h#L466) |

**方法**

###### `double mean_us() const`

[`L468`](../include/keel/scheduler.h#L468)

###### `double max_us() const`

[`L473`](../include/keel/scheduler.h#L473)

###### `double mean_late_us() const`

[`L474`](../include/keel/scheduler.h#L474)

###### `double max_late_us() const`

[`L479`](../include/keel/scheduler.h#L479)

<a id="fn-scheduler-h"></a>
#### 自由函数（3）

##### `const char* SchedPolicyName(SchedPolicy policy)`

[`L158`](../include/keel/scheduler.h#L158)

策略的稳定文本形式，只用于诊断（与部署层 YAML 里的词一致）。

##### `std::string ScheduleConfigError(const ScheduleConfig& config)`

[`L269`](../include/keel/scheduler.h#L269)

配置合法性检查。返回空字符串表示合法；否则是**静态**失败原因（含字段与区间）。

判据（全部是"配置自相矛盾"或"落不了地"的输入错误，不是环境限制）：
  - rate_hz 必须是有限正数（否则节拍无意义，PeriodNs 会被迫兜底）；
  - core 只能 -1 或 &gt;= 0；nice 落在 [-20, 19]；stack_kb 落在 [16 KiB, 1 GiB]；
  - other（含 kAuto + priority 0）：sched_priority 必须为 0，nice 可用；
  - fifo/rr：priority 落在 1..99，**nice 必须为 0**——实时类完全不看 nice，
    两个字段同时写等于作者相信 nice 会生效，静默丢掉它就是让配置说谎。
    这与部署层 E_EXECUTOR_PRIORITY（other + priority）是同一条约定。
  - deadline：priority 与 nice 必须为 0（DL 没有 sched_priority，也不看 nice）；
    deadline_runtime_ns / deadline_period_ns 必须 &gt; 0、runtime &lt;= period，
    且 runtime &gt;= 1024 ns（内核 `__checkparam_dl` 的固定粒度，实测 1023 拒 /
    1024 过）。非 deadline 策略给了这两个字段同样是错误。

**单条配置的带宽之和不在这一层判**：Linux 的准入分母是 root domain 的
0.95 × CPU 数（`sched_rt_runtime_us / sched_rt_period_us`），还包含会话外其它
进程已占的 DL 带宽——那是宿主事实，静态校验拿不到。运行期由内核给出 EBUSY，
记进 stats().priority_error（见 docs/66 §11.3 的分层）。

环境限制（EPERM/cpuset）不在这里判：那是 Start() 的降级路径，记进 stats()。

##### `int ConfigureThreadAttributes(const ScheduleConfig& config, pthread_attr_t* attr)`

[`L379`](../include/keel/scheduler.h#L379)

把一条 ScheduleConfig 里**必须在线程创建之前**生效的属性写进 attr：
  - 栈大小（pthread_attr_setstacksize，0 表示不动 → 平台默认）；
  - PTHREAD_EXPLICIT_SCHED + 调度策略 + sched_priority（仅 fifo/rr）。

**kDeadline 只写栈，不碰任何调度字段**：DL 的 runtime/deadline/period 装不进
sched_param，`pthread_attr_setschedpolicy(SCHED_DEADLINE)` 在 glibc 2.39 上直接
返回 EINVAL（实测），`pthread_attr_setdeadline` 根本不存在。所以 DL 线程按普通
属性创建，由 Scheduler::ThreadMain 的入口期 sched_setattr 落地（见文件头）。
调用方自己建线程时也必须照这个顺序做，否则 attr 里的 EINVAL 会变成创建失败。

调用方负责 pthread_attr_init / pthread_attr_destroy（本函数不 init、不 destroy）。
返回 0 表示成功；非 0 是 pthread_attr_* 的错误码（EINVAL 等）。

**为什么必须单独暴露**：std::thread 没有设 attr 的接口；装配器若自己建线程，
必须复用这同一段代码，否则"部署图写 256 KiB 栈、运行时用 8 MiB 默认栈"会重演。
另外 kOther 不设 EXPLICIT_SCHED：普通线程继承创建者的策略，这是 std::thread
的既有语义（也避免把 RT 父线程里创建的工作线程悄悄降级）。

**调用方必须处理的副作用**：attr 里带实时策略时，**非特权进程的 pthread_create
会直接返回 EPERM**（内核在创建新线程时就要设调度类），而不是创建成功后再
pthread_setschedparam 失败。Scheduler::Start 的降级路径就是这么写的。

<a id="const-scheduler-h"></a>
#### 常量（5）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kMinThreadStackKb = 16` | 线程栈的合法区间（KiB），0 表示"用平台默认"。<br><br>与部署层 `deploy::kMinExecutorStackKb` / `kMaxExecutorStackKb` 同值；<br>executor_plan.h 用 static_assert 钉住这两对常量，避免"部署层放行、调度层<br>拒绝"或反过来。 | [`L124`](../include/keel/scheduler.h#L124) |
| `constexpr size_t kMaxThreadStackKb = 1024 * 1024` | — | [`L125`](../include/keel/scheduler.h#L125) |
| `constexpr int kMinNice = -20` | nice 的合法区间（内核的 [-20, 19]）。与 deploy::kMinNice / kMaxNice 同值。 | [`L128`](../include/keel/scheduler.h#L128) |
| `constexpr int kMaxNice = 19` | — | [`L129`](../include/keel/scheduler.h#L129) |
| `constexpr int kMaxRealtimePriority = 99` | SCHED_FIFO / SCHED_RR 的 sched_priority 上限（Linux 是 1..99）。<br>SCHED_DEADLINE 不使用它：DL 没有 sched_priority，内核要求它为 0。 | [`L133`](../include/keel/scheduler.h#L133) |

<a id="mod-executor-plan-h"></a>
### include/keel/executor_plan.h

[`include/keel/executor_plan.h`](../include/keel/executor_plan.h) · 273 行 · 1 类 · 3 函数

> Keel 执行器装配：把部署层的 `ExecutorSpec` 落成 `ScheduleConfig`（header-only）。

<a id="s-keel-scheduleplan"></a>
#### struct keel::SchedulePlan

**位置**：[`include/keel/executor_plan.h:239`](../include/keel/executor_plan.h#L239)

一次执行器装配的完整结果。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<ScheduleConfig> configs` | 与 graph.components 一一对应、同序；可直接交给 `Scheduler(configs)`。 | [`L241`](../include/keel/executor_plan.h#L241) |
| `std::vector<deploy::ScheduleBinding> bindings` | 同序的绑定（原始部署数据）。`ScheduleConfig` 已经能表达全部调度字段，这里<br>保留绑定是为了诊断/审计时能把"这条线程来自哪个执行器"对回去。 | [`L245`](../include/keel/executor_plan.h#L245) |
| `std::vector<deploy::Diagnostic> diagnostics` | Build 期诊断（核号越界、无特权请求 FIFO）。映射期已无"字段不生效"这一类，<br>全部字段都有落点（见文件头的映射表）。<br>与 `deploy::Validate` 的诊断同构：`deploy::HasError(...)` 为真时必须拒绝启动。 | [`L250`](../include/keel/executor_plan.h#L250) |

<a id="fn-executor-plan-h"></a>
#### 自由函数（3）

##### `deploy::ExecutorHost QueryExecutorHost()`

[`L145`](../include/keel/executor_plan.h#L145)

探测宿主事实：逻辑核数 + 当前进程有没有 CAP_SYS_NICE（root 视为有）。

为什么 `core_count` 用 `hardware_concurrency()` 而不是 `sysconf(_SC_NPROCESSORS_ONLN)`
或 `sched_getaffinity`：后者在 cgroup cpuset 限定下更准，但 deployment.h 的
`ExecutorHost` 语义是"核号上界"，用**可用核数**判上界会把"绑到 cpuset 之外的核"
判成越界（其实是能跑、只是不在当前允许集合里——Pal 会降级成没绑上）。
这里的目标只是拦住"core 99 在 8 核机器上"这类输入错误，所以取
`hardware_concurrency()`（失败返回 0 = 未知，跳过校验）。

另外读两个 DL 相关的 sysctl（`sched_deadline_period_{min,max}_us`）：period 的
合法区间是**宿主可调**的，因此它和 core_count 一样属于 Build 期事实，而不是
`deploy::Validate` 里可以写死的常量。读不到时填 0 = 未知，Build 期跳过区间校验
（与 core_count == 0 的处理一致：探测失败不该让整张图起不来）。

##### `ScheduleConfig ToScheduleConfig(const deploy::ScheduleBinding& binding)`

[`L201`](../include/keel/executor_plan.h#L201)

一条 ScheduleBinding → 一条 ScheduleConfig。

这是**映射函数本体**，单独拿出来是因为它也是"手写一条配置"的入口：
调用方可以只映射自己关心的那一条，不必把整张图过一遍。

##### `SchedulePlan BuildSchedulePlan(const deploy::GraphSpec& graph, const deploy::ExecutorHost& host)`

[`L258`](../include/keel/executor_plan.h#L258)

一张图的完整装配：Validate 通过之后调用，产出 configs + bindings + 诊断。

前置条件：`deploy::Validate(graph)` 没有 error。本函数不重复做静态校验，
只做 Build 期（需要 host）的判定。全部字段都有落点，映射期不再产生诊断——
手写配置的合法性统一由 `ScheduleConfigError`（scheduler.h）判，Start() 会拒绝。

<a id="mod-graph-h"></a>
### include/keel/graph.h

[`include/keel/graph.h`](../include/keel/graph.h) · 1570 行 · 2 枚举 · 11 类 · 27 方法 · 6 函数 · 1 常量

> Keel 组件依赖图与相位调度。

<a id="e-keel-crossprocessmode"></a>
#### enum keel::CrossProcessMode

**位置**：[`include/keel/graph.h:102`](../include/keel/graph.h#L102)

跨进程依赖的处置方式。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kReject = 0` | 默认：拒绝。本地拓扑序无法保证远端节点的完成时刻。 |
| `kChannelGate = 1` | 降级：记成"等通道有新数据"，不进本地相位排序。 |

<a id="s-keel-servicecallspec"></a>
#### struct keel::ServiceCallSpec

**位置**：[`include/keel/graph.h:125`](../include/keel/graph.h#L125)

一条同步服务调用：本节点在自己的 Step 里调 `server` 的服务并阻塞等响应。

字段与 `deploy::ServiceSpec` 的对应：`service` &lt;- `name`（只有诊断用途，可为
空串），`server` &lt;- `server`，`timeout_ns` &lt;- `timeout_ns`；`clients` 的每一项
展开成"该节点的一条 calls"（`BindServiceCalls` 做这件事）。

指针生命周期与 `after` 相同：必须比传给 BuildSchedule 的节点表活得久。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* service = nullptr` | 服务名（诊断用）；空时诊断里用 server 名字代替 | [`L126`](../include/keel/graph.h#L126) |
| `const char* server = nullptr` | 提供服务的节点名；必须在本图里 | [`L127`](../include/keel/graph.h#L127) |
| `uint64_t timeout_ns = 0` | 调用方给的阻塞上限；0 = 未声明（不做静态检查） | [`L128`](../include/keel/graph.h#L128) |

<a id="s-keel-nodespec"></a>
#### struct keel::NodeSpec

**位置**：[`include/keel/graph.h:131`](../include/keel/graph.h#L131)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* name = nullptr` | 非空，且整张图内唯一 | [`L132`](../include/keel/graph.h#L132) |
| `uint64_t period_ns = 0` | 必须 &gt; 0 | [`L133`](../include/keel/graph.h#L133) |
| `std::vector<const char*> after` | 必须在本次触发之前完成的节点名 | [`L134`](../include/keel/graph.h#L134) |
| `std::vector<const char*> inputs` | 本节点消费的通道（只用于跨进程门控选通道） | [`L135`](../include/keel/graph.h#L135) |
| `std::vector<const char*> outputs` | 本节点产出的通道（同上） | [`L136`](../include/keel/graph.h#L136) |
| `std::vector<ServiceCallSpec> calls` | 本节点同步调用的服务（边 server -&gt; 本节点） | [`L137`](../include/keel/graph.h#L137) |
| `const char* process = nullptr` | 所在进程名。nullptr / "" 表示"跟随 GraphOptions::process"（调用方所在进程）。 | [`L139`](../include/keel/graph.h#L139) |

<a id="s-keel-serviceroute"></a>
#### struct keel::ServiceRoute

**位置**：[`include/keel/graph.h:147`](../include/keel/graph.h#L147)

一条服务声明（`deploy::ServiceSpec` 在本层的纯数据副本）。

存在的理由：`NodeSpec::calls` 是**按调用方**写的（与 after 同一视角），部署图
是**按服务**写的（server + clients）。两种视角之间的映射只写一处，就是
`BindServiceCalls`，别让每个调用方各自展开一遍 clients。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* service = nullptr` | 服务名（诊断用） | [`L148`](../include/keel/graph.h#L148) |
| `const char* server = nullptr` | 提供服务的节点名 | [`L149`](../include/keel/graph.h#L149) |
| `std::vector<const char*> clients` | 调用它的节点名 | [`L150`](../include/keel/graph.h#L150) |
| `uint64_t timeout_ns = 0` | 调用方默认超时（0 = 未声明） | [`L151`](../include/keel/graph.h#L151) |

<a id="s-keel-graphoptions"></a>
#### struct keel::GraphOptions

**位置**：[`include/keel/graph.h:155`](../include/keel/graph.h#L155)

BuildSchedule 的选项。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* process = nullptr` | 调用方所在进程名。nullptr 表示不分进程：所有节点都当本地节点，一条跨<br>进程边也不会出现（等价于单进程图）。 | [`L158`](../include/keel/graph.h#L158) |
| `CrossProcessMode cross_process = CrossProcessMode::kReject` | 跨进程依赖怎么处理。默认拒绝。 | [`L160`](../include/keel/graph.h#L160) |

<a id="s-keel-gate"></a>
#### struct keel::Gate

**位置**：[`include/keel/graph.h:165`](../include/keel/graph.h#L165)

一条跨进程门控：consumer 在每次 Step 之前要等 producer 经由 channel 产出一帧
新数据。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t consumer = 0` | 本地节点下标 | [`L166`](../include/keel/graph.h#L166) |
| `std::string producer` | 远端节点名（不在本地调度里） | [`L167`](../include/keel/graph.h#L167) |
| `std::string channel` | 用来判定"有新数据"的通道（consumer.inputs ∩ producer.outputs） | [`L168`](../include/keel/graph.h#L168) |

<a id="s-keel-schedule"></a>
#### struct keel::Schedule

**位置**：[`include/keel/graph.h:175`](../include/keel/graph.h#L175)

构建调度的结果。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Schedule::Phase`](#s-keel-schedule-phase) | [`L177`](../include/keel/graph.h#L177) |
| [`struct keel::Schedule::ServiceEdge`](#s-keel-schedule-serviceedge) | [`L194`](../include/keel/graph.h#L194) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<Phase> phases` | — | [`L180`](../include/keel/graph.h#L180) |
| `std::vector<size_t> depth` | 每个节点的深度（相位下标 == depth）。跨进程节点（不参与本地调度）是<br>kUnscheduledNode。 | [`L183`](../include/keel/graph.h#L183) |
| `std::vector<uint64_t> period_ns` | 每个节点声明的周期，按输入下标对齐（执行器按它判断"这拍该不该跑"）。 | [`L185`](../include/keel/graph.h#L185) |
| `std::vector<std::string> node_names` | 每个节点的名字，按输入下标对齐（诊断与统计用）。 | [`L187`](../include/keel/graph.h#L187) |
| `std::vector<size_t> order` | 展平的拓扑序：phases 依次拼接。同一相位内是声明下标升序。 | [`L189`](../include/keel/graph.h#L189) |
| `std::vector<Gate> gates` | 跨进程门控（只有 kChannelGate 模式才会非空）。 | [`L191`](../include/keel/graph.h#L191) |
| `std::vector<ServiceEdge> service_edges` | — | [`L198`](../include/keel/graph.h#L198) |
| `uint64_t base_period_ns = 0` | 基准拍 = 所有本地节点周期的最大公约数（gcd），不是最小周期。静态循环<br>执行器按它推进；gcd 保证每个本地周期都是它的整数倍（2 ms + 3 ms → 1 ms）。 | [`L201`](../include/keel/graph.h#L201) |

**方法**

##### `size_t local_count() const`

[`L204`](../include/keel/graph.h#L204)

参与本地调度的节点数（= order.size()）。

##### `size_t size() const`

[`L206`](../include/keel/graph.h#L206)

节点总数（含跨进程节点）。

##### `bool empty() const`

[`L207`](../include/keel/graph.h#L207)

##### `bool Runnable(std::string* error = nullptr) const`

[`L221`](../include/keel/graph.h#L221)

这份调度能否被 GraphRunner 执行（不看组件指针、GateWaitFn 这类调用方参数）。

检查：非空、base_period_ns &gt; 0、period_ns / node_names / depth 长度一致、
phases 是本地节点的一个划分且 depth == 相位号、order == phases 拼接、
每个**本地**节点周期是 base 的整数倍、门控 consumer 是本地下标。
另外复核服务边的方向：两端都是本地节点，且 depth[server] &lt; depth[client]
（服务调用是同步的，服务端同相位或更晚都等于"等到超时"）。
跨进程节点不消费基准拍，不参与周期检查。

失败时 *error 的第一段与 GraphRunner::Create 用同一个错误码：
  E_GRAPH_EMPTY / E_GRAPH_INVALID_PERIOD / E_GRAPH_RUNNER_PERIOD /
  E_GRAPH_SCHEDULE_INCONSISTENT

##### `std::string Describe() const`

[`L224`](../include/keel/graph.h#L224)

诊断用的多行文本。测试与 CLI 都按这个格式断言/打印。

<a id="s-keel-schedule-phase"></a>
##### struct keel::Schedule::Phase

**位置**：[`include/keel/graph.h:177`](../include/keel/graph.h#L177)

拓扑排序结果：同一相位内的节点可并行，相位之间串行。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<size_t> nodes` | 节点下标，升序 | [`L178`](../include/keel/graph.h#L178) |

<a id="s-keel-schedule-serviceedge"></a>
##### struct keel::Schedule::ServiceEdge

**位置**：[`include/keel/graph.h:194`](../include/keel/graph.h#L194)

服务边：server 必须在 client 之前完成本拍（client --service--&gt; server）。
只含本地边：calls 指向远端节点在构建期就被拒绝（见文件头"未实现"）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t client = 0` | 调用方节点下标 | [`L195`](../include/keel/graph.h#L195) |
| `size_t server = 0` | 提供服务端的节点下标 | [`L196`](../include/keel/graph.h#L196) |

<a id="s-keel-graphnodestats"></a>
#### struct keel::GraphNodeStats

**位置**：[`include/keel/graph.h:995`](../include/keel/graph.h#L995)

单个节点的运行统计。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L996`](../include/keel/graph.h#L996) |
| `uint64_t steps = 0` | — | [`L997`](../include/keel/graph.h#L997) |
| `uint64_t overruns = 0` | 单步耗时超过该节点自己的周期 | [`L998`](../include/keel/graph.h#L998) |
| `uint64_t gate_misses = 0` | 门控没等到新数据，本拍跳过 | [`L999`](../include/keel/graph.h#L999) |
| `uint64_t max_step_ns = 0` | — | [`L1000`](../include/keel/graph.h#L1000) |
| `uint64_t total_step_ns = 0` | — | [`L1001`](../include/keel/graph.h#L1001) |

**方法**

##### `double mean_us() const`

[`L1003`](../include/keel/graph.h#L1003)

##### `double max_us() const`

[`L1008`](../include/keel/graph.h#L1008)

<a id="e-keel-graphrunnerstage"></a>
#### enum keel::GraphRunnerStage

**位置**：[`include/keel/graph.h:1014`](../include/keel/graph.h#L1014) · **底层类型**：`uint8_t`

单拍进行到哪一步。外部看门狗用它区分"卡在组件 Step"与"卡在门控等待"：
两者对 last_progress_ns 的影响相同（都不再推进），处置却完全不同——前者是
组件故障，后者可能只是对端没出数据。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kIdle = 0` | Run / RunTicks 之外 |
| `kTick = 1` | 已进入一拍：相位之间，或刚跑完一拍 |
| `kGate = 2` | 正在等门控（对端数据），等待函数可能合法地阻塞很久 |
| `kStep = 3` | 正在跑某个组件的 Step |

<a id="s-keel-graphrunnerstats"></a>
#### struct keel::GraphRunnerStats

**位置**：[`include/keel/graph.h:1049`](../include/keel/graph.h#L1049)

GraphRunner 的健康快照：整拍级 + 每节点。

字段命名与语义和 Scheduler::Stats 对齐（steps / overruns / max_step_ns /
total_step_ns / mean_us() / max_us()）：上层工具不需要为两种执行器写两套
读取逻辑。Scheduler 没有的字段是单线程执行器才需要的"整拍"视角：

  ticks / deadline_misses / stalled_ticks  整拍计数
  max_tick_ns                              最长整拍
  last_tick_ns                             最后一拍**完成**时刻
  last_progress_ns / stage / phase / node  心跳：最后一次进展在哪

`health()` 运行中取快照也安全（逐字段原子读；不同字段不保证同一瞬间，与
Scheduler::stats() 的约定一致）。所有时间戳都是 steady_clock 纳秒。

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using PerNode = GraphNodeStats` | 与 stats() 同一个类型：每节点字段只定义一次，避免两份定义漂移。 | [`L1051`](../include/keel/graph.h#L1051) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t ticks = 0` | — | [`L1053`](../include/keel/graph.h#L1053) |
| `uint64_t deadline_misses = 0` | — | [`L1054`](../include/keel/graph.h#L1054) |
| `uint64_t steps = 0` | Σ per_node.steps | [`L1055`](../include/keel/graph.h#L1055) |
| `uint64_t overruns = 0` | Σ per_node.overruns（单步 &gt; 该节点自己的周期） | [`L1056`](../include/keel/graph.h#L1056) |
| `uint64_t gate_misses = 0` | Σ per_node.gate_misses | [`L1057`](../include/keel/graph.h#L1057) |
| `uint64_t total_step_ns = 0` | Σ per_node.total_step_ns | [`L1058`](../include/keel/graph.h#L1058) |
| `uint64_t max_step_ns = 0` | max per_node.max_step_ns | [`L1059`](../include/keel/graph.h#L1059) |
| `uint64_t max_tick_ns = 0` | 最长整拍（Tick 入口到出口，不含 Run 的睡眠） | [`L1060`](../include/keel/graph.h#L1060) |
| `uint64_t stalled_ticks = 0` | 整拍 &gt; 2 × base_period_ns 的次数 | [`L1061`](../include/keel/graph.h#L1061) |
| `uint64_t last_tick_ns = 0` | 最后一拍完成时刻；0 = 还没完整跑过一拍 | [`L1062`](../include/keel/graph.h#L1062) |
| `uint64_t last_progress_ns = 0` | 最后一次心跳时刻；0 = 从未开始 | [`L1063`](../include/keel/graph.h#L1063) |
| `uint64_t phase = 0` | stage 对应的相位号 | [`L1064`](../include/keel/graph.h#L1064) |
| `uint64_t node = kUnscheduledNode` | stage 对应的节点下标；kUnscheduledNode = 无 | [`L1065`](../include/keel/graph.h#L1065) |
| `GraphRunnerStage stage = GraphRunnerStage::kIdle` | — | [`L1066`](../include/keel/graph.h#L1066) |
| `bool running = false` | Run / RunTicks 是否正在执行 | [`L1067`](../include/keel/graph.h#L1067) |
| `std::vector<PerNode> per_node` | 与 components 对齐（本地节点下标升序） | [`L1068`](../include/keel/graph.h#L1068) |

**方法**

##### `double mean_us() const`

[`L1070`](../include/keel/graph.h#L1070)

##### `double max_us() const`

[`L1075`](../include/keel/graph.h#L1075)

##### `uint64_t tick_age_ns(uint64_t now_ns) const`

[`L1078`](../include/keel/graph.h#L1078)

距最后一拍完成的年龄；last_tick_ns == 0（还没跑完过一拍）或 now 更早时 0。

##### `uint64_t progress_age_ns(uint64_t now_ns) const`

[`L1083`](../include/keel/graph.h#L1083)

距最后一次心跳的年龄；语义同上。

##### `bool stalled(uint64_t now_ns, uint64_t period_ns) const`

[`L1095`](../include/keel/graph.h#L1095)

挂起判定：running 且最后一次进展距 now 超过 2 × period_ns。

取 last_tick_ns / last_progress_ns 的较大者：一拍跑完时两者都推进；卡在
一拍内部时只有 last_progress_ns 停在那里（tick 尚未完成）。running 为
false（跑完了或还没开始）永远不算挂起——否则空闲的 runner 会被误判。

阈值是 2× 而不是 1×：正常唤醒抖动会让单拍略超 period，Run() 也允许落后
一拍再重新对齐；1× 会把普通抖动算成挂起，2× 意味着已经丢掉整整一拍。

<a id="c-keel-graphrunner"></a>
#### class keel::GraphRunner

**位置**：[`include/keel/graph.h:1126`](../include/keel/graph.h#L1126)

静态循环执行器：按 Schedule 的相位驱动同进程组件。

与 Scheduler 的关系：Scheduler 一个组件一个线程，没有顺序；GraphRunner
一个线程按相位顺序跑，换来"上游先完成"这条保证。两者驱动的是同一个
Component 接口，同一批组件可以在两种模式下切换（但顺序保证不同，这点必须
明确，见 docs/28-graph.md §7）。

**方法**

##### `static std::optional<GraphRunner> Create(const Schedule& schedule, std::vector<Component*> components, std::string* error = nullptr)`

[`L1131`](../include/keel/graph.h#L1131)

components 按**本地节点下标升序**一一对应（跨进程节点不占位，调用方也
实例化不了远端组件）。图里有门控时必须提供等待函数，否则拒绝创建：
少一个门控就等于按错误顺序跑，不能静默降级。

##### `static std::optional<GraphRunner> Create(const Schedule& schedule, std::vector<Component*> components, GateWaitFn gate_wait, std::string* error = nullptr)`

[`L1134`](../include/keel/graph.h#L1134)

##### `bool Run(std::chrono::milliseconds duration)`

[`L1140`](../include/keel/graph.h#L1140)

按真实时间跑 duration，内部按**绝对**截止时刻推进基准拍。
返回 false 表示被打断：某个组件的 Step() 返回了 false。

##### `bool RunTicks(uint64_t ticks)`

[`L1143`](../include/keel/graph.h#L1143)

只跑逻辑拍、不做节拍等待（确定性测试与回放用）。语义与 Run 相同。

##### `const Schedule& schedule() const`

[`L1145`](../include/keel/graph.h#L1145)

##### `uint64_t base_period_ns() const`

[`L1146`](../include/keel/graph.h#L1146)

##### `uint64_t ticks() const`

[`L1147`](../include/keel/graph.h#L1147)

##### `uint64_t deadline_misses() const`

[`L1148`](../include/keel/graph.h#L1148)

##### `const std::vector<GraphNodeStats>& stats() const`

[`L1149`](../include/keel/graph.h#L1149)

##### `GraphRunnerStats health() const`

[`L1158`](../include/keel/graph.h#L1158)

健康快照：可以在 Run / RunTicks 执行期间从另一个线程调用。

与 stats() 的分工：
  stats()    每节点明细，跑完后取；**不**与其他线程并发（与接入前一致）。
  health()   整拍 + 每节点，逐字段原子读，运行中也能取（字段之间不保证
             是同一瞬间）。挂起检测只需要它：last_tick_ns/last_progress_ns
             的年龄超过 2×base_period_ns 且 running 为真，就说明没有进展。

##### `void SetStatsEnabled(bool enabled)`

[`L1165`](../include/keel/graph.h#L1165)

是否发布整拍级健康统计（默认 true）。

关闭后 `stats()` 的每节点统计照旧（与接入前行为一致），但 health() 的
tick 级字段停止更新：省掉每拍 O(节点数) 的发布和心跳写，代价是外部再也
看不到挂起。用于热路径，以及测试里做"开/关统计"的开销对比。

##### `bool stats_enabled() const`

[`L1166`](../include/keel/graph.h#L1166)

##### `void SetOverrunPolicy(const std::string& policy)`

[`L1168`](../include/keel/graph.h#L1168)

##### `const std::string& overrun_policy() const`

[`L1169`](../include/keel/graph.h#L1169)

##### `void PrintStats(std::FILE* out = stdout) const`

[`L1171`](../include/keel/graph.h#L1171)

<a id="fn-graph-h"></a>
#### 自由函数（6）

##### `std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes, const GraphOptions& options, std::string* error = nullptr)`

[`L241`](../include/keel/graph.h#L241)

构建调度。有环、周期不成整数倍、依赖不存在 → 返回 nullopt 并写 *error。

error 的第一段是稳定错误码，测试与文档按它断言，不随文案变化：
  E_GRAPH_INVALID_NODE / E_GRAPH_DUPLICATE_NODE / E_GRAPH_INVALID_PERIOD
  E_GRAPH_UNKNOWN_DEP / E_GRAPH_CYCLE / E_GRAPH_PERIOD_NOT_HARMONIC
  E_GRAPH_SERVICE_PERIOD / E_GRAPH_SERVICE_TIMEOUT
  E_GRAPH_CROSS_PROCESS / E_GRAPH_CROSS_PROCESS_NO_CHANNEL / E_GRAPH_NO_LOCAL_NODE

检查顺序：字段 → 引用 → 环 → 周期。返回**第一个**错误、不做聚合——图的错
误经常互相掩盖（引用错了连边都不存在，谈周期没有意义）。

成功时保证 Schedule::Runnable() 为真（跨进程门控还需要调用方提供等待函数，
那是 GraphRunner::Create 的事）：base_period_ns 取本地周期的 gcd，每个本地
周期都必然是它的整数倍。空图是唯一例外——可构建（0 个节点），但不可执行。

##### `std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes, std::string* error = nullptr)`

[`L246`](../include/keel/graph.h#L246)

单进程快捷入口：等价于 GraphOptions{}（所有节点都是本地节点）。

##### `std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes, const GraphOptions& options, std::string* error)`

[`L490`](../include/keel/graph.h#L490)

##### `std::optional<Schedule> BuildSchedule(const std::vector<NodeSpec>& nodes, std::string* error)`

[`L920`](../include/keel/graph.h#L920)

##### `bool BindServiceCalls(std::vector<NodeSpec>& nodes, const std::vector<ServiceRoute>& routes, std::string* error = nullptr)`

[`L939`](../include/keel/graph.h#L939)

把服务声明（服务名 / 服务端 / 客户端表）绑到节点表的 `calls` 上。

这是 `deploy::ServiceSpec`（name / server / clients / timeout_ns）到本层的**唯一**
映射：每个 client 追加一条 `calls{service, server, timeout_ns}`，于是
"client --service--&gt; server" 变成 `server -> client` 的排序边。返回 false 表示
有名字在节点表里找不到（*error 写明是谁）——静默跳过一条服务边，就是让
`E_GRAPH_CYCLE` 漏掉一个环，正是本函数存在的理由。

指针生命周期：`routes` 里的字符串必须比 `nodes` 活得久（与 `NodeSpec::after`
同一约定；`calls` 只存指针，不复制）。

幂等性：**不**去重。同一个 (client, server) 被两条服务引用会得到两条 calls，
但 BuildSchedule 会把它们折成一条边和一条 `Schedule::service_edges` 记录；两条
服务各自的名字仍会出现在诊断里（用户需要知道自己写的是哪一条）。

##### `const char* GraphRunnerStageName(GraphRunnerStage stage)`

[`L1022`](../include/keel/graph.h#L1022)

状态名（日志 / 测试失败信息用）。

<a id="const-graph-h"></a>
#### 常量（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kUnscheduledNode = static_cast<size_t>(-1)` | 跨进程节点在 Schedule::depth 里的取值。 | [`L172`](../include/keel/graph.h#L172) |

<a id="alias-graph-h"></a>
#### 类型别名（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using GateWaitFn = std::function<bool(const Gate& gate, uint64_t deadline_ns)>` | 门控等待函数。<br><br>在 consumer 的 Step 之前调用；deadline_ns 是本拍（所有相位）的绝对截止时刻<br>（steady_clock 时间轴），0 表示"没有节拍约束"（RunTicks / 确定性回放）。<br><br>返回值语义：<br>  true  = 可以跑（等到了新数据，或明确选择"用上一帧继续跑"）<br>  false = 本拍不跑，计入 gate_misses；控制环该跳一拍还是读老数据，只有应用<br>          自己知道，所以这个策略放在等待函数里，不写死在执行器里。 | [`L1118`](../include/keel/graph.h#L1118) |

（另有 13 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-phase-h"></a>
### include/keel/phase.h

[`include/keel/phase.h`](../include/keel/phase.h) · 642 行 · 3 类 · 14 方法

> Keel L1：相位锁定等待（PhaseLock）。

<a id="c-keel-phaselock"></a>
#### class keel::PhaseLock

**位置**：[`include/keel/phase.h:227`](../include/keel/phase.h#L227)

相位锁定等待器。

一次 WaitUntil 的生命周期（head_ns &gt; 0 且 spin_ns &gt; 0 时）：

    now ──── 睡到 (T - head) ──── 醒着的一段 ────▶
                │                    │
                │                    └─ 无谓词：止于 T（到点就返回）
                │                       谓词：止于 醒来 + spin（可以跨过 T）
                └─ 记录唤醒过冲

**head 与 spin 的关系**：head 是"落在截止之前的那一段"，spin 是整个醒着
预算。EffectiveHead 保证 head ≤ spin，所以 spin − head 就是**截止之后的
抖动余量**——生产者晚到多久还愿意等。docs/31 里 `budget` 参数等价于
`head = budget/2, spin = budget`（到达前后各 budget/2）。

唤醒过冲（醒来时刻 - 请求时刻）是自校准的输入：它只取决于定时器 + 调度器，
**与 head 无关**，所以"测出来 → 调 head"是一个开环估计，不会震荡。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::PhaseLock::Config`](#s-keel-phaselock-config) | [`L229`](../include/keel/phase.h#L229) |
| [`struct keel::PhaseLock::Stats`](#s-keel-phaselock-stats) | [`L266`](../include/keel/phase.h#L266) |

**方法**

##### `PhaseLock()`

[`L297`](../include/keel/phase.h#L297)

##### `explicit PhaseLock(Config cfg)`

[`L298`](../include/keel/phase.h#L298)

##### `~PhaseLock()`

[`L299`](../include/keel/phase.h#L299)

##### `PhaseLock(const PhaseLock&) = delete`

[`L301`](../include/keel/phase.h#L301)

##### `PhaseLock& operator=(const PhaseLock&) = delete`

[`L302`](../include/keel/phase.h#L302)

##### `int64_t WaitUntil(uint64_t absolute_deadline_ns)`

[`L307`](../include/keel/phase.h#L307)

等到 absolute_deadline_ns（CLOCK_MONOTONIC）。返回实际偏差：正 = 晚了。

保证不早于截止返回；已经过了截止时立即返回（不睡、不旋、计入 late_waits）。

##### `template <typename Ready> int64_t WaitUntil(uint64_t absolute_deadline_ns, Ready&& ready)`

[`L319`](../include/keel/phase.h#L319)

带"事件就绪"谓词的重载。

语义与无谓词版本相同，另外：
  - 进来时 ready() 已为真 → 立即返回（偏差为负，计入 early_returns）；
  - 自旋段每轮调用一次 ready()，为真立即返回（偏差为负）；
  - 自旋持续到"醒来 + spin_ns"而不是截止时刻，所以**能接住晚到的
    事件**（spin − head 就是这段余量）；
  - 预算用完而仍未就绪 → 立即返回负偏差，**不**替调用方睡下去
    （睡了就听不见事件），由调用方接阻塞等待。
ready 必须无阻塞、不抛异常；它会在自旋循环里被高频调用。

##### `Stats stats() const`

[`L324`](../include/keel/phase.h#L324)

##### `Config config() const`

[`L330`](../include/keel/phase.h#L330)

##### `uint64_t head_ns() const`

[`L333`](../include/keel/phase.h#L333)

当前生效的提前量（自校准 + spin 夹紧 + 半周期夹紧之后）。

##### `uint64_t period_estimate_ns() const`

[`L336`](../include/keel/phase.h#L336)

相邻两次截止时刻的间隔估计（0 = 还看不出来）。只用于夹紧 head。

##### `bool timer_slack_applied() const`

[`L339`](../include/keel/phase.h#L339)

##### `int timer_slack_errno() const`

[`L340`](../include/keel/phase.h#L340)

##### `uint64_t timer_slack_before_ns() const`

[`L341`](../include/keel/phase.h#L341)

<a id="s-keel-phaselock-config"></a>
##### struct keel::PhaseLock::Config

**位置**：[`include/keel/phase.h:229`](../include/keel/phase.h#L229)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t head_ns = 200000` | 提前量：睡到"截止前 head_ns"再开始自旋。<br>0 = 不睡（纯自旋退化形态）。<br><br>默认 200 µs 只是**初值**：auto_calibrate 打开后会被实测过冲修正<br>（docs/31 §5.8 的公式 head &gt; timer_slack + 唤醒 p99）。 | [`L235`](../include/keel/phase.h#L235) |
| `uint64_t spin_ns = 200000` | 自旋上限，同时也是 head 的上界。0 = 不自旋（纯 clock_nanosleep）。<br><br>对**无谓词**版本，自旋止于截止：`spin_ns` 只是保证"提前量不会被<br>浪费在睡着的时候"。对**有谓词**版本，自旋从醒来一直持续到<br>`醒来 + spin_ns`，可以跨过截止——`spin_ns - head_ns` 就是留给<br>"生产者晚到"的抖动余量（docs/31 的 budget/2 前后各半）。<br><br>它同时是 head 的上界：head &gt; spin 会变成 sleep→spin→sleep，中途再<br>睡一次要付完整的定时器过冲，等于把相位锁定做成负优化。 | [`L246`](../include/keel/phase.h#L246) |
| `uint64_t timer_slack_ns = 0` | 0 = **不动**进程/线程的 PR_SET_TIMERSLACK（默认）。<br>非 0 = 构造时设为该值、析构时恢复旧值（推荐 1，见 docs/43 §4）。<br><br>为什么默认不动：50 µs 的默认 slack **不影响相位锁定的延迟**（head<br>会把它吸收掉，docs/31 §5.1 的 p99 0.58 µs 就是默认 slack 下测的），<br>只影响 CPU；而它是 per-task 且被 fork/新线程继承的，库不该替整个<br>进程做这个决定。 | [`L255`](../include/keel/phase.h#L255) |
| `bool auto_calibrate = true` | 用实测唤醒过冲的 p99 × 2 修正 head（见 docs/43 §5）。 | [`L258`](../include/keel/phase.h#L258) |
| `uint64_t min_head_ns = 20000` | 自校准的下界/上界。head 另外还会被"半个周期"夹紧（周期由相邻两次<br>截止时刻的间隔估计），避免 head 大到跨过上一拍。 | [`L262`](../include/keel/phase.h#L262) |
| `uint64_t max_head_ns = 2000000` | — | [`L263`](../include/keel/phase.h#L263) |

<a id="s-keel-phaselock-stats"></a>
##### struct keel::PhaseLock::Stats

**位置**：[`include/keel/phase.h:266`](../include/keel/phase.h#L266)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t waits = 0` | WaitUntil 调用次数（deadline == 0 的空调用不计）。 | [`L268`](../include/keel/phase.h#L268) |
| `uint64_t slept_ns = 0` | 累计睡眠时长（含自旋预算用完后的补睡）。 | [`L270`](../include/keel/phase.h#L270) |
| `uint64_t spun_ns = 0` | 累计自旋时长（墙钟；被抢占的时间也计在内，所以它 CPU% 的上界）。 | [`L272`](../include/keel/phase.h#L272) |
| `uint64_t late_waits = 0` | "没能在截止前醒来"的次数：进来时已过期，或睡醒时已过截止。 | [`L274`](../include/keel/phase.h#L274) |
| `uint64_t spin_capped = 0` | 自旋预算用完仍未到截止的次数（随后无谓词版本会补睡）。 | [`L278`](../include/keel/phase.h#L278) |
| `uint64_t over_budget_waits = 0` | 返回偏差 &gt; spin_ns 的次数 = "这一拍已经拖尾到自旋预算之外"。 | [`L280`](../include/keel/phase.h#L280) |
| `uint64_t early_returns = 0` | 谓词在截止前就满足、提前返回的次数。 | [`L282`](../include/keel/phase.h#L282) |
| `uint64_t calibrations = 0` | 自校准执行次数。 | [`L284`](../include/keel/phase.h#L284) |
| `uint64_t head_ns = 0` | 当前生效的提前量（已含 spin/周期夹紧）。 | [`L286`](../include/keel/phase.h#L286) |
| `uint64_t wake_p99_ns = 0` | 最近一个校准窗口里唤醒过冲的 p99（ns）。 | [`L288`](../include/keel/phase.h#L288) |
| `uint64_t wake_max_ns = 0` | 观察到的最大唤醒过冲（ns）。 | [`L290`](../include/keel/phase.h#L290) |

（另有 11 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-let-h"></a>
### include/keel/let.h

[`include/keel/let.h`](../include/keel/let.h) · 837 行 · 2 枚举 · 8 类 · 56 方法

> Keel LET（Logical Execution Time）执行器。

<a id="c-keel-simclock"></a>
#### class keel::SimClock

**位置**：[`include/keel/let.h:69`](../include/keel/let.h#L69)

可注入的逻辑时钟。回放与测试用它，不读墙上时间。

**方法**

##### `void Set(uint64_t ns)`

[`L71`](../include/keel/let.h#L71)

##### `void Advance(uint64_t ns)`

[`L72`](../include/keel/let.h#L72)

##### `uint64_t Now() const`

[`L73`](../include/keel/let.h#L73)

<a id="e-keel-timebase"></a>
#### enum keel::TimeBase

**位置**：[`include/keel/let.h:79`](../include/keel/let.h#L79)

**取值**：`kSteady`、`kTai`、`kSim`

<a id="e-keel-letclockstate"></a>
#### enum keel::LetClockState

**位置**：[`include/keel/let.h:81`](../include/keel/let.h#L81)

**取值**：`kSynced`、`kUncertain`

<a id="s-keel-clockmonitor"></a>
#### struct keel::ClockMonitor

**位置**：[`include/keel/let.h:84`](../include/keel/let.h#L84)

不自研 gPTP。外部同步进程把状态写进来；不确定或 sync age 超限时 LET 拒发。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `LetClockState state = LetClockState::kSynced` | — | [`L85`](../include/keel/let.h#L85) |
| `uint64_t sync_age_ns = 0` | — | [`L86`](../include/keel/let.h#L86) |
| `uint64_t max_sync_age_ns = 0` | — | [`L87`](../include/keel/let.h#L87) |

**方法**

##### `bool AllowPublish() const`

[`L89`](../include/keel/let.h#L89)

<a id="c-keel-letcontext"></a>
#### class keel::LetContext

**位置**：[`include/keel/let.h:105`](../include/keel/let.h#L105)

组件眼里的 LET 运行时：只读冻结输入、写待生效输出。

生命周期：Compute() 期间有效。Compute 外调用 Emit() 返回 false，读输入
返回 nullptr / 0 / false。下标越界同样返回空值，不崩溃（诊断路径不该
因为一个下标 bug 把进程带走）。

**方法**

##### `virtual ~LetContext() = default`

[`L107`](../include/keel/let.h#L107)

##### `virtual size_t input_count() const = 0`

[`L110`](../include/keel/let.h#L110)

已声明的输入个数。

##### `virtual bool InputValid(size_t index) const = 0`

[`L114`](../include/keel/let.h#L114)

本 tick 是否有可用样本。取不到新帧时沿用上一帧（closest sample），
只有从未取到过样本才为 false。

##### `virtual const void* InputData(size_t index) const = 0`

[`L117`](../include/keel/let.h#L117)

冻结快照的字节指针，长度见 InputSize()。只在本 tick 的 Compute 内有意义。

##### `virtual size_t InputSize(size_t index) const = 0`

[`L120`](../include/keel/let.h#L120)

冻结快照的字节数（即通道的 payload_bytes）。

##### `virtual uint64_t InputSeq(size_t index) const = 0`

[`L123`](../include/keel/let.h#L123)

该快照在通道里的序号（诊断/测试用；无样本时为 0）。

##### `virtual bool Emit(const void* data, size_t len) = 0`

[`L127`](../include/keel/let.h#L127)

写入本 tick 的输出（**不发布**）。同一 tick 内多次调用以最后一次为准。
返回 false：不在 Compute 内、data 为空、len 为 0、或超过输出容量。

##### `virtual bool EmitAt(size_t index, const void* data, size_t len)`

[`L130`](../include/keel/let.h#L130)

写入第 index 路输出。默认实现只接受 index == 0 并转给 Emit。

##### `virtual uint64_t logical_time_ns() const = 0`

[`L135`](../include/keel/let.h#L135)

本 tick 的逻辑时刻（相对本次 Run 起点，纳秒）。

<a id="c-keel-letcomponent"></a>
#### class keel::LetComponent

**位置**：[`include/keel/let.h:142`](../include/keel/let.h#L142)

LET 组件基类。子类实现 Compute()。

组件**不能**直接发布：读输入走 context()，写输出走 context()-&gt;Emit()。
这两条限制正是 LET 的读冻结/写延迟能成立的前提。

**方法**

##### `virtual ~LetComponent() = default`

[`L144`](../include/keel/let.h#L144)

##### `virtual void Compute(uint64_t logical_time_ns) = 0`

[`L148`](../include/keel/let.h#L148)

在逻辑时刻 logical_time_ns 处理**已冻结的**输入，写出输出（不直接发布）。
物理执行耗时可以超过 L——超期会被执行器计数，但不会中断输出。

##### `void set_context(LetContext* context)`

[`L152`](../include/keel/let.h#L152)

执行器在 Run 前注入上下文。用户代码只应读 context()，不应调用它；
公开是为了让测试能注入 immediate 语义的对照上下文（见 let_test.cc）。

##### `LetContext* context() const`

[`L155`](../include/keel/let.h#L155)

本组件绑定的上下文；未绑定时为 nullptr。

<a id="c-keel-letexecutor"></a>
#### class keel::LetExecutor

**位置**：[`include/keel/let.h:173`](../include/keel/let.h#L173) · **继承**：`: public LetContext`

LET 执行器：驱动一个 LetComponent，保证逐比特确定性。

用法：
    LetExecutor::Config cfg;
    cfg.name = "tracker";
    cfg.rate_hz = 100.0;
    cfg.latency_ns = 10'000'000;          // L = 10 ms
    LetExecutor let(cfg);
    let.AddInput(std::move(subscriber), 10'000'000, 0, &error);
    let.SetComponent(std::make_unique&lt;Tracker&gt;());
    let.SetOutputSink(...);                // 可选：观察生效的输出
    if (!let.Run(std::chrono::milliseconds(500))) { ... }  // false = 有超期

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::LetExecutor::Config`](#s-keel-letexecutor-config) | [`L175`](../include/keel/let.h#L175) |
| [`struct keel::LetExecutor::Stats`](#s-keel-letexecutor-stats) | [`L181`](../include/keel/let.h#L181) |
| [`struct keel::LetExecutor::InputInfo`](#s-keel-letexecutor-inputinfo) | [`L218`](../include/keel/let.h#L218) |

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using OutputSink = std::function<void(uint64_t effective_time_ns, const void* data, size_t len)>` | 输出生效观察者：在输出**生效**时调用（不是 Compute 结束时）。<br>effective_time_ns 是逻辑生效时刻 t+L；data 指向执行器内部缓冲，<br>回调返回后失效，需要留存请自行拷贝。回调必须短小、不得阻塞。 | [`L201`](../include/keel/let.h#L201) |

**方法**

##### `explicit LetExecutor(Config config)`

[`L204`](../include/keel/let.h#L204)

##### `LetExecutor(const LetExecutor&) = delete`

[`L209`](../include/keel/let.h#L209)

##### `LetExecutor& operator=(const LetExecutor&) = delete`

[`L210`](../include/keel/let.h#L210)

##### `const Config& config() const`

[`L212`](../include/keel/let.h#L212)

##### `bool valid() const`

[`L213`](../include/keel/let.h#L213)

##### `uint64_t period_ns() const`

[`L214`](../include/keel/let.h#L214)

##### `size_t input_count() const override`

[`L215`](../include/keel/let.h#L215)

##### `InputInfo input_info(size_t index) const`

[`L227`](../include/keel/let.h#L227)

##### `bool AddInput(std::unique_ptr<Subscriber> sub, uint64_t source_period_ns, uint64_t jitter_bound_ns, std::string* error)`

[`L251`](../include/keel/let.h#L251)

声明一个输入：从 sub 读，历史深度必须 &gt;= depth_min。

    depth_min = ceil(jitter_bound_ns / source_period_ns) + 1

`depth` 从通道段头读实际布局（Subscriber 不暴露 depth）。深度不足时
返回 false 并在 error 里写清楚 history 与 depth_min 的具体数字——**拒绝
启动**，而不是跑到一半再发现"该读的那一帧已经被覆盖"。

失败时 sub 的所有权随入参一起销毁（调用方需要重开一个订阅者）；
成功时执行器接管。

##### `bool BindInput(Subscriber* sub, uint64_t source_period_ns, uint64_t jitter_bound_ns, std::string* error)`

[`L289`](../include/keel/let.h#L289)

绑定组件已经打开的订阅者。不接管所有权，订阅者必须比执行器活得久。

##### `bool BindOutput(Publisher* publisher, std::string* error)`

[`L315`](../include/keel/let.h#L315)

##### `void EnableComponentPorts(bool enable)`

[`L325`](../include/keel/let.h#L325)

##### `void SetComponent(std::unique_ptr<LetComponent> component)`

[`L328`](../include/keel/let.h#L328)

绑定组件（接管所有权）。重复调用会替换旧组件。

##### `bool SetOutput(std::unique_ptr<Publisher> publisher, std::string* error)`

[`L336`](../include/keel/let.h#L336)

声明输出通道：Emit 的字节在生效时刻发布到 publisher。
不声明也能跑（输出只走 sink），用于测试/监控。

##### `bool AddOutput(std::unique_ptr<Publisher> publisher, std::string* error)`

[`L347`](../include/keel/let.h#L347)

##### `bool FreezeAndCompute(uint64_t logical_ns)`

[`L358`](../include/keel/let.h#L358)

单步冻结并计算。输出只进待生效槽，不在这里发布。

##### `void SetRunStart(uint64_t run_start_ns)`

[`L366`](../include/keel/let.h#L366)

##### `void PublishReady(uint64_t now_ns)`

[`L368`](../include/keel/let.h#L368)

##### `void FlushReady()`

[`L370`](../include/keel/let.h#L370)

##### `void SetOutputSink(OutputSink sink)`

[`L373`](../include/keel/let.h#L373)

输出生效观察者。传 nullptr 关闭。

##### `bool Run(std::chrono::milliseconds duration)`

[`L383`](../include/keel/let.h#L383)

跑 duration。返回 false 表示有超期（overrun）或配置非法。

tick 数 = ceil(duration / period)；落后不丢 tick，连续补齐。Run 结束时
把仍在途的输出立即生效（否则最后 L 窗口内的输出会丢），它们的生效时刻
仍记为 t+L。

每次 Run 都从逻辑时刻 0、空统计、空冻结状态开始；但不回卷输入通道的
读者游标，重复 Run 会接着消费后面的帧（复现同一段输入请用新订阅者）。

##### `bool StepAt(uint64_t logical_ns)`

[`L422`](../include/keel/let.h#L422)

不睡觉的单步。logical_ns 是本拍逻辑时刻，带头的输入按 t_capture 选最近样本。

##### `void SetSimClock(const SimClock* clock)`

[`L432`](../include/keel/let.h#L432)

##### `void SetTimeBase(TimeBase base)`

[`L437`](../include/keel/let.h#L437)

##### `uint64_t CurrentTimeNs() const`

[`L438`](../include/keel/let.h#L438)

##### `void SetClockMonitor(const ClockMonitor* monitor)`

[`L439`](../include/keel/let.h#L439)

##### `uint64_t refused_publishes() const`

[`L440`](../include/keel/let.h#L440)

##### `uint64_t last_capture_ns() const`

[`L441`](../include/keel/let.h#L441)

##### `const Stats& stats() const`

[`L443`](../include/keel/let.h#L443)

##### `bool InputValid(size_t index) const override`

[`L447`](../include/keel/let.h#L447)

##### `const void* InputData(size_t index) const override`

[`L451`](../include/keel/let.h#L451)

##### `size_t InputSize(size_t index) const override`

[`L455`](../include/keel/let.h#L455)

##### `uint64_t InputSeq(size_t index) const override`

[`L459`](../include/keel/let.h#L459)

##### `bool Emit(const void* data, size_t len) override`

[`L463`](../include/keel/let.h#L463)

##### `bool EmitAt(size_t index, const void* data, size_t len) override`

[`L465`](../include/keel/let.h#L465)

##### `uint64_t logical_time_ns() const override`

[`L484`](../include/keel/let.h#L484)

##### `void PrintStats(std::FILE* out = stdout) const`

[`L488`](../include/keel/let.h#L488)

<a id="s-keel-letexecutor-config"></a>
##### struct keel::LetExecutor::Config

**位置**：[`include/keel/let.h:175`](../include/keel/let.h#L175)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L176`](../include/keel/let.h#L176) |
| `double rate_hz = 100.0` | — | [`L177`](../include/keel/let.h#L177) |
| `uint64_t latency_ns = 0` | L：逻辑执行时间窗 | [`L178`](../include/keel/let.h#L178) |

<a id="s-keel-letexecutor-stats"></a>
##### struct keel::LetExecutor::Stats

**位置**：[`include/keel/let.h:181`](../include/keel/let.h#L181)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t ticks = 0` | — | [`L182`](../include/keel/let.h#L182) |
| `uint64_t overruns = 0` | Compute 耗时超过 L（L &gt; 0 时才有意义） | [`L183`](../include/keel/let.h#L183) |
| `uint64_t input_misses = 0` | 某个输入在该逻辑时刻取不到应有的输入 | [`L184`](../include/keel/let.h#L184) |
| `uint64_t outputs_deferred = 0` | 进入延迟生效门的输出数（= Emit 成功的 tick 数） | [`L185`](../include/keel/let.h#L185) |
| `uint64_t output_drops = 0` | 输出通道发布失败（环满等）的次数 | [`L186`](../include/keel/let.h#L186) |
| `uint64_t max_compute_ns = 0` | 单次 Compute 最大耗时 | [`L187`](../include/keel/let.h#L187) |
| `uint64_t total_compute_ns = 0` | — | [`L188`](../include/keel/let.h#L188) |

**方法**

###### `double mean_us() const`

[`L190`](../include/keel/let.h#L190)

###### `double max_us() const`

[`L195`](../include/keel/let.h#L195)

<a id="s-keel-letexecutor-inputinfo"></a>
##### struct keel::LetExecutor::InputInfo

**位置**：[`include/keel/let.h:218`](../include/keel/let.h#L218)

单个输入的声明快照（加载期诊断/部署报告用）。越界返回全零。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string channel` | — | [`L219`](../include/keel/let.h#L219) |
| `uint64_t source_period_ns = 0` | — | [`L220`](../include/keel/let.h#L220) |
| `uint64_t jitter_bound_ns = 0` | — | [`L221`](../include/keel/let.h#L221) |
| `uint64_t depth_min = 0` | — | [`L222`](../include/keel/let.h#L222) |
| `size_t history = 0` | 段头读出的实际 depth | [`L223`](../include/keel/let.h#L223) |
| `uint64_t samples = 0` | 累计读到的帧数（每次 Run 清零） | [`L224`](../include/keel/let.h#L224) |

<a id="mod-context-h"></a>
### include/keel/context.h

[`include/keel/context.h`](../include/keel/context.h) · 2607 行 · 2 枚举 · 9 类 · 91 方法 · 15 函数

> Keel 运行期上下文（Context / ComponentContext）——把部署图装配成真实通道。

<a id="c-keel-authkeyring"></a>
#### class keel::AuthKeyring

**位置**：[`include/keel/context.h:293`](../include/keel/context.h#L293)

认证密钥环：通道名 -&gt; 16 B 密钥。**装配层**（不是部署图）注入。

为什么不放部署图（本层最重要的决策）：部署图会被复制、打印进诊断、进日志、
进版本库、进 CI 缓存。密钥一旦在那里，SipHash 的 128 位密钥就等于公开——
docs/62 §4 明确禁止。因此：
  - 部署图只写"这条通道要认证"（`ChannelSpec::auth`）；
  - 密钥在进程启动时由供应流程读入（0600 密钥文件 / 环境变量 / KMS），
    放进 `AuthKeyring`，通过 `ContextOptions::auth_keys` 交给 Build；
  - Build 期解析每条认证通道的密钥，缺一条就**拒绝启动**
    （`E_CONTEXT_AUTH_KEY_MISSING`），绝不降级成 `auth: none`。

威胁模型与三种来源的取舍见 docs/72 §2（表：环境变量 / 文件 / KMS 各自挡住
什么、向谁暴露）。要点：环境变量对**同 uid 的任何进程**可见
（`/proc/<pid>/environ`），只适合开发机；产线用 0600 root 文件或 KMS。

生命周期：AuthKeyring 必须比 Context 活得久。`Authenticator::Create` 只把
前 16 字节读成 k0/k1，之后不再引用这里的指针。

**方法**

##### `AuthKeyring() = default`

[`L295`](../include/keel/context.h#L295)

##### `AuthKeyring(const AuthKeyring&) = delete`

[`L296`](../include/keel/context.h#L296)

##### `AuthKeyring& operator=(const AuthKeyring&) = delete`

[`L297`](../include/keel/context.h#L297)

##### `AuthKeyring(AuthKeyring&& other) noexcept`

[`L298`](../include/keel/context.h#L298)

##### `AuthKeyring& operator=(AuthKeyring&& other) noexcept`

[`L299`](../include/keel/context.h#L299)

##### `~AuthKeyring()`

[`L306`](../include/keel/context.h#L306)

##### `bool Set(const std::string& channel, const std::byte* key, size_t key_size)`

[`L311`](../include/keel/context.h#L311)

写入/覆盖一条通道的密钥。`key_size` 必须 &gt;= 16（SipHash 的密钥空间就是
128 位；多余字节不增加强度也不削弱强度，只取前 16 字节）。
空通道名 / 空指针 / 短密钥返回 false（不写入）。

##### `bool SetPrevious(const std::string& channel, const std::byte* key, size_t key_size)`

[`L329`](../include/keel/context.h#L329)

上一把钥，供轮换窗口。当前钥必须已经 Set。短钥 / 未知通道返回 false。

##### `bool SetPreviousHex(const std::string& channel, const std::string& hex)`

[`L349`](../include/keel/context.h#L349)

##### `bool EnableKeyId(const std::string& channel, uint8_t key_id)`

[`L358`](../include/keel/context.h#L358)

打开线上 key id（标签前 1 字节）。默认关，线格式不变。

##### `void SetBootEpoch(uint64_t epoch)`

[`L369`](../include/keel/context.h#L369)

非 0 时所有通道的 MAC 都混入这个 epoch（不写到线上）。

##### `uint64_t boot_epoch() const`

[`L370`](../include/keel/context.h#L370)

##### `bool SetHex(const std::string& channel, const std::string& hex)`

[`L373`](../include/keel/context.h#L373)

从十六进制字符串写入（32 个 hex 字符 = 16 B），见 `ParseAuthKeyHex`。

##### `const std::byte* Find(const std::string& channel, size_t* key_size) const`

[`L382`](../include/keel/context.h#L382)

查找一条通道的密钥。返回 nullptr 表示**没有注入**（Build 会因此拒绝启动）。

##### `const std::byte* FindPrevious(const std::string& channel, size_t* key_size) const`

[`L396`](../include/keel/context.h#L396)

##### `bool KeyIdEnabled(const std::string& channel) const`

[`L410`](../include/keel/context.h#L410)

##### `uint8_t KeyId(const std::string& channel) const`

[`L415`](../include/keel/context.h#L415)

##### `bool Contains(const std::string& channel) const`

[`L420`](../include/keel/context.h#L420)

##### `size_t size() const`

[`L421`](../include/keel/context.h#L421)

##### `std::string Describe() const`

[`L425`](../include/keel/context.h#L425)

诊断：只列通道名（**绝不打印密钥本体，也不打印指纹**——指纹在多设备
同钥的场景下会帮攻击者确认"哪些设备共用了同一把钥"）。

##### `void Clear()`

[`L441`](../include/keel/context.h#L441)

清零并清空（析构时自动调用）。尽力而为：挡不住 core dump / swap，见
docs/62 §4。

<a id="e-keel-portdirection"></a>
#### enum keel::PortDirection

**位置**：[`include/keel/context.h:730`](../include/keel/context.h#L730)

端口方向。与 ComponentSpec::inputs/outputs 的划分一致。

**取值**：`kInput`、`kOutput`

<a id="s-keel-portaccess"></a>
#### struct keel::PortAccess

**位置**：[`include/keel/context.h:743`](../include/keel/context.h#L743)

代码侧的一条通道访问声明（严格 Build 用）。

只声明"代码会按这个名字、这个方向访问"，不重复声明布局参数——布局参数的
唯一来源仍然是 GraphSpec。Build 会把它与图中该组件的 inputs/outputs 对齐。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string component` | — | [`L744`](../include/keel/context.h#L744) |
| `std::string channel` | — | [`L745`](../include/keel/context.h#L745) |
| `PortDirection direction = PortDirection::kInput` | — | [`L746`](../include/keel/context.h#L746) |
| `const idl::TypeDesc* type = nullptr` | 代码侧声明的线格式（可选）。<br><br>非空时 Build 做两件事：① `idl::Validate(*type)` 抓描述自身过期（哈希过期、<br>字段越界、字段重叠）；② 与通道的 `ChannelSpec::type` 比 layout_hash 与 size。<br>任一不符都是 Build 失败（E_CONTEXT_TYPE_INVALID / E_CONTEXT_TYPE_UNDECLARED /<br>E_CONTEXT_TYPE_MISMATCH）。<br><br>空表示"这一端不声明类型"：Build 不校验代码侧布局，`Get<T>()` 只按部署图声明<br>的通道类型比 sizeof(T)（若部署图也没声明类型，`Get<T>()` 直接拒绝）。 | [`L757`](../include/keel/context.h#L757) |

<a id="s-keel-contextcallresult"></a>
#### struct keel::ContextCallResult

**位置**：[`include/keel/context.h:769`](../include/keel/context.h#L769)

`ComponentContext::Call()` 的返回值。

为什么没有直接叫 `keel::CallResult`：`include/keel/service.h` 已经用这个名字
表示 `ServiceClient::CallEx()` 的结果（`CallStatus status; size_t bytes`）。
那是运行期服务模块的细粒度结果，本结构是"部署图绑定之后"的结果——两者字段与
状态集合都不同，合并不了，而 service.h 是既有公开 API，不能为这一层改名。
因此上下文层用 `ContextCallResult`；语义按设计稿的 7 个状态。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`enum keel::ContextCallResult::Status`](#e-keel-contextcallresult-status) | [`L770`](../include/keel/context.h#L770) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Status status = Status::kNotBound` | — | [`L782`](../include/keel/context.h#L782) |
| `size_t response_bytes = 0` | kOk 时是响应长度；底层截断（kTooSmall）时是实际写入的长度；Context 预检<br>拒绝尺寸时为 0（请求没有发出）。 | [`L785`](../include/keel/context.h#L785) |

**方法**

##### `bool ok() const`

[`L787`](../include/keel/context.h#L787)

<a id="e-keel-contextcallresult-status"></a>
##### enum keel::ContextCallResult::Status

**位置**：[`include/keel/context.h:770`](../include/keel/context.h#L770)

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | 成功；response_bytes 是实际响应长度 |
| `kTimeout` | 截止时间内没等到响应（服务端没启动/没 Poll/卡住） |
| `kQueueFull` | 请求环一直满到截止时间（服务端在 Poll 但取不走或处理不过来） |
| `kTooSmall` | 请求/响应尺寸与部署图不符；请求未发出 |
| `kServerError` | 服务端明确报错（无 handler / 请求头非法 / 响应头非法） |
| `kNotBound` | 没有可用的绑定：服务不存在、超时两个来源都是 0 |
| `kNotClient` | 本组件不在该服务的 clients 列表里（无权限） |
| `kTypeMismatch` | 请求/响应的线格式与对端声明的 TypeId 不符 |
| `kVersionMismatch` | 对端协议版本不同（新旧版本二进制混跑） |

<a id="c-keel-channelloan"></a>
#### class keel::ChannelLoan

**位置**：[`include/keel/context.h:797`](../include/keel/context.h#L797)

`ComponentContext::Loan()` 的返回值：自带提交能力的零拷贝写句柄。

语义完全是 `Publisher::Loan` 的转手，多出来的只有 `Commit()`/`Discard()`：
组件不需要保存 `Publisher*`。未提交就析构等价于 Discard（`Publisher::Loan` 的
既有约定：docs/09-code-quality.md）。只能移动，不能拷贝。

**方法**

##### `ChannelLoan() = default`

[`L799`](../include/keel/context.h#L799)

##### `ChannelLoan(Publisher* owner, Publisher::Loan loan)`

[`L800`](../include/keel/context.h#L800)

##### `ChannelLoan(const ChannelLoan&) = delete`

[`L802`](../include/keel/context.h#L802)

##### `ChannelLoan& operator=(const ChannelLoan&) = delete`

[`L803`](../include/keel/context.h#L803)

##### `ChannelLoan(ChannelLoan&&) noexcept = default`

[`L804`](../include/keel/context.h#L804)

##### `ChannelLoan& operator=(ChannelLoan&&) noexcept = default`

[`L805`](../include/keel/context.h#L805)

##### `~ChannelLoan() = default`

[`L807`](../include/keel/context.h#L807)

未提交即析构 = Discard（由 Publisher::Loan 的析构完成）。

##### `std::byte* data() noexcept`

[`L810`](../include/keel/context.h#L810)

可写载荷（段内地址，零拷贝）。`capacity()` 等于通道的 payload_bytes。

##### `const std::byte* data() const noexcept`

[`L811`](../include/keel/context.h#L811)

##### `size_t capacity() const noexcept`

[`L812`](../include/keel/context.h#L812)

##### `uint64_t seq() const noexcept`

[`L815`](../include/keel/context.h#L815)

提交后这一帧会得到的序号（尚未提交时是"将要"的序号）。

##### `bool valid() const noexcept`

[`L818`](../include/keel/context.h#L818)

还能提交：既没 Commit/Discard，宿主也还活着。

##### `bool Commit()`

[`L821`](../include/keel/context.h#L821)

发布这一帧。重复提交 / 已被 Publish 作废 / 宿主已销毁时返回 false（不崩溃）。

##### `void Discard() noexcept`

[`L831`](../include/keel/context.h#L831)

放弃这一帧（幂等）。不调用也可以：析构会自动放弃。

<a id="s-keel-borrowedframe"></a>
#### struct keel::BorrowedFrame

**位置**：[`include/keel/context.h:848`](../include/keel/context.h#L848)

借出的一帧的裸信息。`subscriber == nullptr` 表示没有借到。

由 `ComponentContext::BorrowFrame()` 返回；正常代码用 `Get<T>()`，不直接用这个。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const void* data = nullptr` | — | [`L849`](../include/keel/context.h#L849) |
| `size_t bytes = 0` | — | [`L850`](../include/keel/context.h#L850) |
| `uint64_t seq = 0` | — | [`L851`](../include/keel/context.h#L851) |
| `Subscriber* subscriber = nullptr` | — | [`L852`](../include/keel/context.h#L852) |
| `bool* outstanding = nullptr` | 视图的"借用中"标志，Frame 归还时清零 | [`L853`](../include/keel/context.h#L853) |

<a id="c-keel-frame"></a>
#### class keel::Frame&lt;T&gt;

**位置**：[`include/keel/context.h:865`](../include/keel/context.h#L865) · **模板**：`template <typename T>`

类型化借用的一帧（零拷贝）。析构自动归还槽位。

    if (auto frame = ctx.Get&lt;PointCloud&gt;("scan")) {
        use(*frame);          // 直接读段内载荷，不经过 memcpy
    }                         // 离开作用域归还

为什么同时只允许一个未归还的 Frame：`dp::Ring::BorrowNext` 把读者游标留在原处，
第二笔借用会指向同一个槽位；两次 Release 又会白跳一帧。Context 在视图里记录
"借用中"并在第二次借用时拒绝（写进 LastError），而不是静默丢帧。

**方法**

##### `Frame() = default`

[`L868`](../include/keel/context.h#L868)

##### `explicit Frame(const BorrowedFrame& raw)`

[`L869`](../include/keel/context.h#L869)

##### `Frame(const Frame&) = delete`

[`L871`](../include/keel/context.h#L871)

##### `Frame& operator=(const Frame&) = delete`

[`L872`](../include/keel/context.h#L872)

##### `Frame(Frame&& other) noexcept`

[`L873`](../include/keel/context.h#L873)

##### `Frame& operator=(Frame&& other) noexcept`

[`L874`](../include/keel/context.h#L874)

##### `~Frame()`

[`L882`](../include/keel/context.h#L882)

##### `explicit operator bool() const noexcept`

[`L885`](../include/keel/context.h#L885)

是否借到了一帧。

##### `const T* get() const noexcept`

[`L887`](../include/keel/context.h#L887)

##### `const T* operator->() const noexcept`

[`L888`](../include/keel/context.h#L888)

##### `const T& operator*() const noexcept`

[`L889`](../include/keel/context.h#L889)

##### `size_t bytes() const noexcept`

[`L890`](../include/keel/context.h#L890)

##### `uint64_t seq() const noexcept`

[`L891`](../include/keel/context.h#L891)

##### `void Release() noexcept`

[`L894`](../include/keel/context.h#L894)

归还槽位（幂等）。不调用也可以：析构会自动归还。

<a id="c-keel-componentcontext"></a>
#### class keel::ComponentContext

**位置**：[`include/keel/context.h:927`](../include/keel/context.h#L927)

组件运行期能看到的全部东西。由 Context 派生，组件不自己 new 通道。

生命周期：Build 成功后由 Context 持有，直到 Context 析构。组件只保存指针。

**方法**

##### `virtual ~ComponentContext() = default`

[`L929`](../include/keel/context.h#L929)

##### `virtual Publisher* publisher(const char* channel) = 0`

[`L936`](../include/keel/context.h#L936)

按部署图里的名字取发布端。只有 ComponentSpec::outputs 里的通道可发布。

返回 nullptr 表示这个名字不是本组件的输出通道（拼错/方向不对/未声明），
同时把原因写进 LastError()。Build 成功后通道一定已经建好，nullptr 只可能
是"访问了不该访问的名字"，不会是"段没建出来"。

##### `Publisher* Publish(const char* channel)`

[`L939`](../include/keel/context.h#L939)

旧名字。新代码用 publisher()。

##### `virtual Subscriber* Subscribe(const char* channel) = 0`

[`L943`](../include/keel/context.h#L943)

按部署图里的名字取订阅端。只有 ComponentSpec::inputs 里的通道可订阅。
失败语义与 Publish 相同。

##### `virtual ContextCallResult Call(const char* service, const void* request, size_t request_bytes, void* response, size_t response_capacity, uint64_t timeout_ns = 0) = 0`

[`L978`](../include/keel/context.h#L978)

按服务名调用（同步、阻塞到响应或超时）。请求/响应尺寸由部署图的
`deploy::ServiceSpec` 决定，见下面的 §"服务调用"。

服务名按 `deploy::NormalizedShmName` 规范化后匹配（PAL 会把 '/' 改写成 '.'，
所以 `pose/imu` 与 `pose.imu` 指向同一条服务；部署层也按规范化名判重）。

`timeout_ns` 的解析顺序：
  1. 显式 `timeout_ns != 0` → 用它（可以比 Spec 的默认值更长/更短）；
  2. 否则用 `ServiceSpec::timeout_ns`；
  3. 两者都是 0 → 返回 `kNotBound`，`LastError()` 说明部署图与调用都没给超时。
**没有任何隐藏默认值**：不会悄悄用 service.h `Call()` 的 100 ms 默认实参。

权限：只有 `ServiceSpec::clients` 里列出的组件能调；否则 `kNotClient`，
`AccessErrors()` 计数。服务端组件自己不在 clients 里时同样不能调。

尺寸契约（在发请求之前检查，失败返回 `kTooSmall`，请求不会到达服务端）：
  - `request_bytes <= ServiceSpec::request_bytes`；
  - `response_capacity >= ServiceSpec::response_bytes`。后者是部署图的
    "最坏响应"承诺：接受更小的缓冲区就等于允许一次合法的响应被静默截断。
    更大的容量合法（多出来的字节不会被写）。

类型契约（两层，缺一不可）：
  - **Build 期**：`ServiceSpec::request_type/response_type` 与组件声明的期望
    （`ComponentSpec::service_request_types/service_response_types`）逐字段比对，
    不一致 Build 失败（`E_SERVICE_TYPE_MISMATCH`）——同尺寸换序（Pose /
    PoseSwapped 都是 32 B）在这里被拦住，不花一次调用；
  - **运行期**：请求/响应头里的 `type_hash` 与两端声明的 `TypeId` 不符 →
    `kTypeMismatch`；协议版本不同 → `kVersionMismatch`。对端字节不会被按本端
    布局解释（详见 docs/65-service-type.md）。

线程：同一个 `ComponentContext` 的 `Call` 不能并发（`ServiceClient` 非线程
安全，与 Publish/Loan 的边界一致）；不同组件的 `Call` 可以并发，因为它们
持有各自独立的 `ServiceClient` 与槽位。

##### `virtual std::optional<ChannelLoan> Loan(const char* channel) = 0`

[`L989`](../include/keel/context.h#L989)

零拷贝写：预留一个槽位直接写，写完 `Commit()`。

透出 `Publisher::LoanSlotEx`：组件不需要保存 `Publisher*`。失败返回 nullopt，
原因写进 `LastError()`，两种情况分开计：
  - 名字不是本组件的输出通道 → **计入** `AccessErrors()`（与 Publish 同一套判定）；
  - 通道忙（已有一笔未完成）/ kQueue 环满 / 载荷超限 → **不**计入
    `AccessErrors()`：这是流控，不是访问错误，退避重试是正常用法。

##### `virtual BorrowedFrame BorrowFrame(const char* channel, size_t element_bytes) = 0`

[`L995`](../include/keel/context.h#L995)

类型化零拷贝读的底层：借出下一条帧，`sizeof(T)` 由调用方给。用 `Get<T>()`。

只支持 kQueue 通道。失败时返回 `data == nullptr` 的 `BorrowedFrame` 并写
`LastError()`；"没有新帧"（kEmpty）不算错误，`LastError()` 会被清空。

##### `virtual BorrowedFrame BorrowFrameChecked(const char* channel, size_t element_bytes, uint64_t layout_hash, uint32_t declared_size)`

[`L999`](../include/keel/context.h#L999)

`layout_hash != 0` 时必须与通道声明的哈希一致；`declared_size != 0` 时必须等于
`element_bytes`。两者都为 0 时与 `BorrowFrame` 相同。

##### `template <typename T> Frame<T> Get(const char* channel, const idl::TypeDesc* type = nullptr)`

[`L1016`](../include/keel/context.h#L1016)

`BorrowFrame` 的类型化包装：`if (auto frame = ctx.Get<Sample>("raw")) ...`。

**能校验的**：`T` 必须能零拷贝直读（编译期 static_assert）；`sizeof(T)` 必须
等于部署图为该通道声明的类型尺寸（运行期，借用时）；若严格模式下
`PortAccess::type` 声明了类型，`layout_hash` 在 **Build 阶段** 已与通道的
线格式比对过。

**不能校验的**：`T` 的字段布局本身。C++17 没有反射，`sizeof` 相同、字段换序的
类型（Sample / SampleSwapped）在运行期无法区分——要么在 `PortAccess::type`
里声明 TypeDesc 让 Build 拦住，要么接受这个风险。详见 docs/27-context.md §4.4。

##### `virtual bool ReportHealth() = 0`

[`L1029`](../include/keel/context.h#L1029)

心跳：透出 `Watchdog::Beat`，组件不需要自己保存 Watchdog 指针。

返回 false 表示没有配置看门狗（`ContextOptions::health_timeout_ns == 0`）
或本组件没有心跳槽位——这两种都是装配问题，不是"心跳丢了"。

##### `virtual ::keel::Counter& Counter(const char* name) = 0`

[`L1039`](../include/keel/context.h#L1039)

具名计数器（`Counter::Add`）。返回的引用在 Context 生命周期内有效。

注册名**自动加 `"<组件名>."` 前缀**：组件 `sensor` 的 `Counter("frames")` 是
`"sensor.frames"`，组件 `filter` 的同名计数器是 `"filter.frames"`，不会互相
覆盖。`name == nullptr` 按空名字处理（注册名就是前缀本身），不报错。

注册会往 `metrics::Registry` 的 map 里插节点：只在初始化阶段取一次并缓存引用，
不要每帧调用。

##### `virtual ::keel::Gauge& Gauge(const char* name) = 0`

[`L1042`](../include/keel/context.h#L1042)

具名 Gauge（当前值，可 Set 可 Add）。前缀规则与 Counter 相同。

##### `virtual ::keel::Histogram& Histogram(const char* name) = 0`

[`L1045`](../include/keel/context.h#L1045)

具名直方图（`Histogram::Record(ns)`）。前缀规则与 Counter 相同。

##### `virtual bool ShouldAbort() const = 0`

[`L1049`](../include/keel/context.h#L1049)

执行器停止信号：`Context::BindStopFlag()` 绑定的标志为 true 时返回 true。
没有绑定标志时恒为 false。任意线程可读（atomic acquire）。

##### `virtual ParamSet& Params() = 0`

[`L1054`](../include/keel/context.h#L1054)

本进程的参数集（所有组件共享一份）。语义就是 ParamSet 本身：Get/Read/
Begin/Commit/version 的行为与直接持有 ParamSet 完全一致，Context 不包装、
不改版本号。

##### `virtual uint64_t NowNs() const = 0`

[`L1057`](../include/keel/context.h#L1057)

单调时钟（纳秒）。与 pal::MonotonicNs() 同一时间轴，跨进程可直接相减。

##### `virtual const char* ComponentName() const = 0`

[`L1060`](../include/keel/context.h#L1060)

部署图里的组件名。返回的指针在 Context 生命周期内稳定。

##### `virtual const std::string& LastError() const = 0`

[`L1064`](../include/keel/context.h#L1064)

最近一次 Publish/Subscribe 失败的诊断（成功访问后清空）。
返回引用，下一次访问前有效；包含可用通道列表。

##### `virtual uint64_t AccessErrors() const = 0`

[`L1068`](../include/keel/context.h#L1068)

Publish/Subscribe/Loan/BorrowFrame 因名字、方向或类型被拒绝的累计次数。
流控失败（Loan 的环满/忙、Borrow 的 kEmpty）不计入。

<a id="s-keel-contextoptions"></a>
#### struct keel::ContextOptions

**位置**：[`include/keel/context.h:1075`](../include/keel/context.h#L1075)

`Context` 的可选能力。默认值（全 0）与补齐这些能力之前的 Build 行为逐位一致：
不创建 Watchdog，不装配任何额外东西。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t health_timeout_ns = 0` | 看门狗超时（纳秒）。0 = 不创建 Watchdog：`ReportHealth()` 恒返回 false。<br>大于 0 时 Context 为**本进程的每个组件**建一个心跳槽，槽位名就是组件名。 | [`L1078`](../include/keel/context.h#L1078) |
| `uint32_t health_fatal_after = 3` | 连续多少个监控窗口超期升级为 kFatal（0 按 1；与 Watchdog 的语义一致）。 | [`L1081`](../include/keel/context.h#L1081) |
| `const AuthKeyring* auth_keys = nullptr` | 认证密钥环（**不拥有**，必须比 Context 活得久）。0 = 没有注入任何密钥。<br><br>部署图只声明 `ChannelSpec::auth`，密钥只从这里来（docs/62 §4 禁止密钥进<br>部署图）。声明了认证的通道在这里找不到 16 B 密钥时，Build 失败<br>（`E_CONTEXT_AUTH_KEY_MISSING`）——**不会**降级成 `auth: none`。<br><br>典型来源（应用自己读，本库不读文件/环境变量）：<br>  - 产线：0600 root 拥有的密钥文件，在降权之前读入；<br>  - 开发机：`keys.SetHex("scan", std::getenv("KEEL_AUTH_KEY_SCAN"))`；<br>  - 强模型：KMS/HSM 在 provisioning 时下发到 tmpfs。<br>威胁模型见 docs/72 §2。 | [`L1094`](../include/keel/context.h#L1094) |
| `disc::Registry* discovery = nullptr` | 非空时：发布端 Build 成功后 Register，订阅端打开失败则在租约内轮询 Find。<br>不拥有。空 = 不发现，订阅端立刻失败（与旧行为一致）。 | [`L1098`](../include/keel/context.h#L1098) |
| `bool udp_ingress = false` | transport: udp 时，本进程只订阅的通道由本进程建段，转发线程负责写入。<br>默认关。同机共享内存路径不受影响。 | [`L1102`](../include/keel/context.h#L1102) |

<a id="c-keel-context"></a>
#### class keel::Context

**位置**：[`include/keel/context.h:1125`](../include/keel/context.h#L1125)

从 GraphSpec 构建的上下文工厂：一次解析，组件按名字取，不再手写 ChannelOptions。

一个进程一个 Context。Build 只装配 `process_name` 名下的组件：
  - 这些组件的 outputs 在本进程建发布段（Publisher::Create）；
  - 这些组件的 inputs 在本进程打开订阅（Subscriber::Open）。
同一条通道的发布端可能属于另一个进程，因此**发布者进程必须先 Build**，
否则订阅端在这里拿到 E_CONTEXT_SUBSCRIBER_OPEN（而不是跑到一半才发现）。
同理，服务端组件所在的进程必须先 Build，否则客户端在这里拿到
E_CONTEXT_SERVICE_CLIENT_OPEN。

**GraphSpec 必须比 Context 活得久**：组件视图直接指向图里的 ComponentSpec，
Call 的绑定直接指向 ServiceSpec（都不复制）。这与 `deploy::Validate` 的
值语义不冲突——Context 只保存指针，因为图在进程生命周期内是只读常量。

**Build 自带校验**：第一步无条件调用 `deploy::Validate`；调用方不需要先跑它，
也不存在"只装配、不校验"的公共入口（构造函数私有，四个 Build 重载都走
`BuildImpl`）。装配段追加的检查只针对 Validate 看不到的事实（密钥、读者容量、
段能否建/开、代码侧访问清单），不复制图规则。`context_test` 的
`TestValidateAndBuildNeverDiverge` 与 `TestManyRejectedWithoutPrevalidation`
钉住这条契约。

**方法**

##### `Context(Context&&) noexcept`

[`L1127`](../include/keel/context.h#L1127)

##### `Context& operator=(Context&&) noexcept`

[`L1128`](../include/keel/context.h#L1128)

##### `Context(const Context&) = delete`

[`L1129`](../include/keel/context.h#L1129)

##### `Context& operator=(const Context&) = delete`

[`L1130`](../include/keel/context.h#L1130)

##### `~Context()`

[`L1131`](../include/keel/context.h#L1131)

##### `static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name, std::string* error)`

[`L1138`](../include/keel/context.h#L1138)

宽松模式：只校验部署图与装配能力。

图里的每个 error 都会让 Build 失败（与 deploy::Validate 同一套结果），
警告保留在 diagnostics() 里。代码侧的字面量拼写不在本重载的校验范围内：
需要"拼错的通道名在 Build 阶段失败"时用下面的 PortAccess 重载。

##### `static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name, const std::vector<PortAccess>& accesses, std::string* error)`

[`L1147`](../include/keel/context.h#L1147)

严格模式：额外校验代码侧的访问清单。

`accesses` 可以是全进程共享的清单（别的进程的条目会被忽略，由那个进程
自己校验）。对本进程的每个组件，清单必须与 ComponentSpec 的 inputs/outputs
**完全一致**：多一条、少一条、方向不对、通道名不在 channels 里都让 Build
失败。错误信息带可用通道名，能直接定位拼写。

##### `static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name, const ContextOptions& options, std::string* error)`

[`L1152`](../include/keel/context.h#L1152)

带可选能力的宽松 / 严格 Build（`ContextOptions` 见上）。

##### `static std::optional<Context> Build(const deploy::GraphSpec& spec, const char* process_name, const std::vector<PortAccess>& accesses, const ContextOptions& options, std::string* error)`

[`L1155`](../include/keel/context.h#L1155)

##### `ComponentContext* For(const char* component_name)`

[`L1160`](../include/keel/context.h#L1160)

取一个组件视图。组件不存在或不属于本进程时返回 nullptr。

##### `ServiceServer* service_server(const char* service)`

[`L1173`](../include/keel/context.h#L1173)

取本进程建的服务端（按规范化服务名查）。三种情况返回 nullptr：
服务不存在、该服务的 `server` 组件不属于本进程、Context 已被 move 走。

Context 只负责**建**服务端，不负责驱动：
  - 应用在第一次 Poll 之前调用 `SetHandler()`（service.h 的约束）；
  - 应用在自己的线程里周期性调用 `Poll()`（Context 不建线程）。

返回的指针在 Context 生命周期内稳定（服务端对象由 Context 通过
`unique_ptr` 持有），即使 Context 被 move 也不失效。
调用方必须**先停止 Poll 线程、再销毁 Context**：服务端对象归 Context 所有，
析构之后这个指针就悬垂了。

##### `Publisher* publisher(const char* channel)`

[`L1176`](../include/keel/context.h#L1176)

本进程持有的发布端（组件输出，或 udp 入站代理）。没有则 nullptr。

##### `size_t PollMergers()`

[`L1179`](../include/keel/context.h#L1179)

本进程持有的 Merger 跑一轮。没有汇聚时返回 0。

##### `bool has_mergers() const`

[`L1180`](../include/keel/context.h#L1180)

##### `ParamSet& Params()`

[`L1183`](../include/keel/context.h#L1183)

本进程的参数集。所有 ComponentContext::Params() 返回同一个对象。

##### `void BindStopFlag(std::atomic<bool>* flag)`

[`L1198`](../include/keel/context.h#L1198)

绑定执行器的停止标志（不拥有；传 nullptr 解绑）。任意线程可读写。

executor.h 的 `Executor` 自己没有停止标志：`Component::Step()` 只能通过返回
false 停止整个执行器，外部线程无法让它提前退出。本轮**没有**改 executor.h
（改它要动组件接口与 tests/examples/src 里 8 个使用点），而是约定：

    std::atomic&lt;bool&gt; stop{false};
    ctx-&gt;BindStopFlag(&stop);                       // 主线程/信号处理器
    // 组件里：
    bool MyComponent::Step() { if (ctx-&gt;ShouldAbort()) return false; ... }

于是"外部请求停止"与"执行器停止"就接上了，代价只有一行 Step 判断。
`TestShouldAbortStopsExecutor` 用真的 `Executor::Run` 钉住这个约定。

##### `bool ShouldAbort() const`

[`L1201`](../include/keel/context.h#L1201)

与组件视图的 ShouldAbort() 同值（应用主循环也能查）。

##### `::keel::Registry& metrics()`

[`L1205`](../include/keel/context.h#L1205)

本进程的指标注册表（Context 拥有，按进程一份）。
组件视图的 Counter()/Gauge() 都注册到这里；导出用 `metrics().ToJson()`。

##### `Watchdog* watchdog()`

[`L1212`](../include/keel/context.h#L1212)

看门狗（未配置 `ContextOptions::health_timeout_ns` 时为 nullptr）。

**调用方**负责周期性 `Check()`：Context 不建监控线程，也不替应用决定超期后
做什么（Watchdog 只上报状态）。槽位顺序与 Build 时本进程组件的顺序一致，
槽位名就是组件名。

##### `const std::string& process_name() const`

[`L1214`](../include/keel/context.h#L1214)

##### `const std::vector<deploy::Diagnostic>& diagnostics() const`

[`L1218`](../include/keel/context.h#L1218)

Build 成功时保留的诊断（只可能是警告，例如 W_CHANNEL_UNCONSUMED）。
Build 失败时返回空向量；失败原因在 error 字符串里。

##### `bool valid() const`

[`L1221`](../include/keel/context.h#L1221)

是否持有有效装配（被 move 走之后为 false）。

<a id="fn-context-h"></a>
#### 自由函数（15）

##### `deploy::TypeId TypeIdFrom(const idl::TypeDesc& type)`

[`L180`](../include/keel/context.h#L180)

从 IDL 类型描述生成部署层的类型快照。

用法（类型描述由 MakeTypeDesc 在编译期生成，不需要运行期反射）：

    constexpr idl::FieldDesc kFields[] = {KEEL_FIELD(PointCloud, stamp), ...};
    constexpr idl::TypeDesc kPointCloud =
        idl::MakeTypeDesc&lt;PointCloud&gt;("PointCloud", kFields, 2);
    ChannelSpec channel;
    keel::SetChannelType(channel, kPointCloud);   // 同时写 type 与 payload_bytes

##### `void SetChannelType(deploy::ChannelSpec& channel, const idl::TypeDesc& type)`

[`L191`](../include/keel/context.h#L191)

一次写入通道的线格式：type 与 payload_bytes 必须相等，分开写迟早不一致。

##### `void SetServiceRequestType(deploy::ServiceSpec& service, const idl::TypeDesc& type)`

[`L199`](../include/keel/context.h#L199)

一次写入服务的请求线格式：request_type 与 request_bytes 必须相等，分开写迟早
不一致（与 SetChannelType 同一约定）。服务端与客户端都从这一份 ServiceSpec 推导
ServiceOptions，因此两端拿到的类型必然相同。

##### `void SetServiceResponseType(deploy::ServiceSpec& service, const idl::TypeDesc& type)`

[`L205`](../include/keel/context.h#L205)

一次写入服务的响应线格式：response_type 与 response_bytes 同时写。

##### `void SetServiceTypes(deploy::ServiceSpec& service, const idl::TypeDesc& request, const idl::TypeDesc& response)`

[`L211`](../include/keel/context.h#L211)

请求 + 响应一次写全。只声明一个方向也合法（另一个方向不校验）。

##### `int HexNibble(char c)`

[`L220`](../include/keel/context.h#L220)

十六进制字符 -&gt; 半字节；非法字符返回 -1。

##### `bool ParseAuthKeyHex(const std::string& text, std::byte* out)`

[`L242`](../include/keel/context.h#L242)

把 32 个十六进制字符解析成 16 B 认证密钥（`e2e::kAuthKeySize`）。

允许 `0x` 前缀，以及 `:`/`-`/`_`/空白作为分隔（`00:11:22:…` 这类写法直接可用）。
长度不是恰好 32 个十六进制数字、或出现非法字符时返回 false 且**不改 out**
（不留下半截密钥——半截密钥比没有密钥更糟）。

为什么只提供"解析"、不提供"读取"：**从哪里读密钥是供应流程的策略**。本库
不读文件、不读环境变量（与 e2e_auth.h 的约定一致，docs/62 §4）。应用启动时
自己决定读 0600 文件、环境变量还是 KMS，把结果交给 `AuthKeyring::Set`。

##### `e2e::AuthMode ToAuthMode(deploy::AuthMode mode)`

[`L533`](../include/keel/context.h#L533)

部署层的认证模式 -&gt; 数据面的 `e2e::AuthMode`。两边枚举刻意同构，映射只写一处。

非法值（`static_cast<deploy::AuthMode>(7)`）返回 kNone，但这条路走不到：
`deploy::Validate` 已经用 `E_AUTH_MODE_INVALID` 拒绝，而 `Build` 先跑 Validate。

##### `ChannelOptions ChannelOptionsFrom(const deploy::ChannelSpec& channel, const AuthKeyring* keys = nullptr, uint64_t chain_deadline_ns = 0, uint32_t clock_id = 0)`

[`L564`](../include/keel/context.h#L564)

GraphSpec -&gt; ChannelOptions 的**唯一**推导函数。

\| ChannelOptions 字段 | 来源 |
\|---|---|
\| name | ChannelSpec::name |
\| payload_bytes | ChannelSpec::payload_bytes（与 type.size 相等，Validate 保证） |
\| depth | RoundUpPow2(ChannelSpec::history)：数据面要求槽位数是 2 的幂 |
\| max_subscribers | EffectiveReaders(ChannelSpec)：subscribers == 0 视为 1 |
\| delivery | deploy::Delivery 同值映射到 keel::Delivery |
\| lease_timeout_ns | ChannelSpec::lease_timeout_ns；0 保留 ChannelOptions 默认值 |
\| auth | deploy::AuthMode 同值映射到 e2e::AuthMode |
\| auth_key / auth_key_size | `keys->Find(ChannelSpec::name)`；**缺密钥就留空** |
\| integrity | deploy::Integrity 同值映射到 keel::Integrity（默认 off） |

depth 与 max_subscribers 的取整/下限口径和 deploy::Validate 的内存池核算
（E_POOL_TOO_SMALL）完全一致：同一份图算出来的预算就是同一份图建出来的段。
`integrity` 也一样：它参与段布局，`E_POOL_TOO_SMALL` 按同一个开关加钱。

##### `bool IsMergeSource(const deploy::GraphSpec& spec, const std::string& name)`

[`L654`](../include/keel/context.h#L654)

##### `std::string MergeOwnerProcess(const deploy::GraphSpec& spec, const deploy::ChannelSpec& channel)`

[`L665`](../include/keel/context.h#L665)

##### `ChannelOptions ChannelOptionsFromGraph(const deploy::GraphSpec& spec, const deploy::ChannelSpec& channel, const AuthKeyring* keys = nullptr, uint64_t chain_deadline_ns = 0, uint32_t clock_id = 0)`

[`L686`](../include/keel/context.h#L686)

##### `ServiceOptions ServiceOptionsFrom(const deploy::ServiceSpec& service)`

[`L712`](../include/keel/context.h#L712)

GraphSpec.services -&gt; ServiceOptions 的**唯一**推导函数（与 ChannelOptionsFrom
同一套"部署层是唯一事实来源"的规则）。

\| ServiceOptions 字段 | 来源 | 说明 |
\|---|---|---|
\| `name` | `ServiceSpec::name` | 派生 `svc.<name>.{req,resp}.<slot>` |
\| `request_bytes` / `response_bytes` | `ServiceSpec` 同名字段 | Validate 保证 &gt; 0 且 &lt;= 1 MiB |
\| `request_type` / `response_type` | `ServiceSpec` 同名字段 | 可选；size 与字节数一致 |
\| `max_clients` | `ServiceSpec::max_clients` | 槽位对数；每客户端一个槽位 |
\| `depth` | `deploy::kServiceChannelDepth` | 部署层刻意不暴露（服务通道的槽位数不是部署决策） |
\| `client_idle_ns` | 不推导 | 保留 ServiceOptions 默认 2 s：异常退出后的回收策略 |

`ServiceSpec::timeout_ns` 不在这里：它不是服务模块的字段，而是 `ctx.Call()` 的
默认超时，运行期由 `ComponentContext::Call` 解析（显式 &gt; Spec &gt; 拒绝）。

##### `const char* PortDirectionName(PortDirection direction)`

[`L735`](../include/keel/context.h#L735)

##### `Status MapCallStatus(CallStatus status)`

[`L909`](../include/keel/context.h#L909)

（另有 22 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="group-runtime"></a>
## 模块：运行期装配

> 把部署图 + 组件实现 + 执行器计划装成真在跑的进程：注册表、启动计划、线程预算与 Runtime 生命周期。

<a id="mod-runtime-h"></a>
### include/keel/runtime.h

[`include/keel/runtime.h`](../include/keel/runtime.h) · 3489 行 · 1 枚举 · 11 类 · 30 方法 · 10 函数 · 1 常量

> Keel 运行期装配：从「部署图」到「真在跑的进程」（header-only）。

<a id="e-keel-runtime-errorkind"></a>
#### enum keel::runtime::ErrorKind

**位置**：[`include/keel/runtime.h:168`](../include/keel/runtime.h#L168)

装配/运行失败的**分类**，直接对应 CLI 退出码。

为什么不是"返回 bool + 一个字符串"：调用方需要区分"配置写错了（改文件）"、
"装不起来（查环境/依赖）"、"跑起来之后出错（查运行日志）"——三者的下一步动作
完全不同，让调用方去嗅探字符串是最容易写错的那种接口。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kNone` | 没有错误 |
| `kConfig` | 部署图/参数不合法（对应退出码 3） |
| `kAssembly` | 装配失败：缺实现、建段失败、调度器起不来（退出码 4） |
| `kRuntime` | 已经跑起来之后的错误（退出码 5） |

<a id="s-keel-runtime-problem"></a>
#### struct keel::runtime::Problem

**位置**：[`include/keel/runtime.h:175`](../include/keel/runtime.h#L175)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `ErrorKind kind = ErrorKind::kNone` | — | [`L176`](../include/keel/runtime.h#L176) |
| `std::string message` | — | [`L177`](../include/keel/runtime.h#L177) |

**方法**

##### `bool ok() const`

[`L179`](../include/keel/runtime.h#L179)

<a id="s-keel-runtime-componentbuildinput"></a>
#### struct keel::runtime::ComponentBuildInput

**位置**：[`include/keel/runtime.h:290`](../include/keel/runtime.h#L290)

一个组件实例的构建输入。

为什么把 `deploy::ComponentSpec` 交出去：图上这个组件的**通道名、周期、名字**
是它唯一能知道的部署信息。把名字写死在实现里（`Publish("scan")`）在示例里好看，
在真实部署里等于每换一个图就要改代码；而"按图上的名字访问"让同一个实现能出现在
任意一张图里——严格 Build 的访问清单也正是从图上推出来的（见 `Runtime::Assemble`）。

`services` 是本组件在 `ServiceSpec::clients` 里出现的那些服务：它们才是这个组件
**有权限**调用的服务（Context 会对越权调用返回 kNotClient，但装配期就知道更好）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const deploy::ComponentSpec& spec` | — | [`L291`](../include/keel/runtime.h#L291) |
| `ComponentContext& ctx` | — | [`L292`](../include/keel/runtime.h#L292) |
| `std::string process` | — | [`L293`](../include/keel/runtime.h#L293) |
| `std::vector<const deploy::ServiceSpec*> services` | — | [`L294`](../include/keel/runtime.h#L294) |
| `std::string* error = nullptr` | 工厂失败时的诊断出口（可为 nullptr）。返回 nullptr 之前写一句话，调用方会<br>把它连同组件名/实现名一起报出来。 | [`L298`](../include/keel/runtime.h#L298) |

<a id="c-keel-runtime-componentregistry"></a>
#### class keel::runtime::ComponentRegistry

**位置**：[`include/keel/runtime.h:307`](../include/keel/runtime.h#L307)

组件名 → 工厂。名字是**运行时契约**：部署图只写名字，代码注册名字。

同名重复注册是错误（而不是"后者覆盖"）：两张图/两个插件各自注册 `camera` 时，
覆盖会让"跑的是哪个 camera"取决于链接顺序，那是无法从日志复现的故障。

**方法**

##### `bool Register(std::string name, ComponentFactory factory, std::string* error = nullptr)`

[`L309`](../include/keel/runtime.h#L309)

##### `const ComponentFactory* Find(const std::string& name) const`

[`L326`](../include/keel/runtime.h#L326)

查找工厂；未注册返回 nullptr（调用方负责报"缺实现"并列出可用名字）。

##### `std::vector<std::string> Names() const`

[`L331`](../include/keel/runtime.h#L331)

##### `size_t size() const`

[`L340`](../include/keel/runtime.h#L340)

<a id="c-keel-runtime-instrumentedcomponent"></a>
#### class keel::runtime::InstrumentedComponent

**位置**：[`include/keel/runtime.h:686`](../include/keel/runtime.h#L686)

组件可选实现的自检接口：报告自己的数据流计数与每拍耗时分位。

为什么不在 `keel::Component` 上加虚函数：那是公开接口，加一个纯虚函数会打断所有
既有实现（examples/ 与 tests/ 里 8 个使用点）。运行期只在**报告**时需要这些
数字，用可选接口（`dynamic_cast`）比改基类便宜得多。没实现的组件在报告里显示
"—"，不假装有数据。

**方法**

##### `virtual ~InstrumentedComponent() = default`

[`L688`](../include/keel/runtime.h#L688)

##### `virtual std::vector<std::pair<std::string, uint64_t>> FlowCounters() const = 0`

[`L691`](../include/keel/runtime.h#L691)

数据流计数，例如 {"out", 190}。名字不加组件前缀（报告表格里有组件列）。

##### `virtual const ::keel::Histogram& StepLatency() const = 0`

[`L694`](../include/keel/runtime.h#L694)

每拍耗时直方图（纳秒）。导出侧用 `Take()` 取快照算分位。

##### `std::string FlowSummary() const`

[`L697`](../include/keel/runtime.h#L697)

一行人类可读的流统计（"out=190 last_seq=190"）。

<a id="s-keel-runtime-launchplan"></a>
#### struct keel::runtime::LaunchPlan

**位置**：[`include/keel/runtime.h:717`](../include/keel/runtime.h#L717)

一次启动要做什么：起哪些部署进程、按什么顺序、每个进程里哪些组件。

它是 `--print-plan` 的唯一数据来源，也是 `Runtime::Assemble` 的唯一输入——
打印的计划和真跑的计划**不可能不一致**，因为它们是同一份对象。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string process_filter` | `--process` 的值；空 = 单机模式（本进程 Build 全部部署进程）。 | [`L719`](../include/keel/runtime.h#L719) |
| `std::vector<std::string> processes` | 本进程要 Build 的部署进程，**已按启动顺序排序**（拓扑序 + 声明顺序）。 | [`L722`](../include/keel/runtime.h#L722) |
| `std::vector<std::string> external_processes` | 不在本进程的部署进程（单进程模式下非空）。 | [`L725`](../include/keel/runtime.h#L725) |
| `std::vector<size_t> components` | 本进程要跑的组件：`graph.components` 的下标，按图的声明顺序。 | [`L728`](../include/keel/runtime.h#L728) |
| `std::vector<std::string> external_components` | 属于别的进程、本次不启动的组件名（按图序）。 | [`L731`](../include/keel/runtime.h#L731) |
| `SchedulePlan schedule` | executor_plan.h 的结果（configs / bindings 与 graph.components 一一对应）。 | [`L736`](../include/keel/runtime.h#L736) |
| `std::vector<deploy::Diagnostic> diagnostics` | 计划期诊断：`deploy::Validate` + `BuildSchedulePlan` + 本文件的进程排序。 | [`L739`](../include/keel/runtime.h#L739) |

<a id="s-keel-runtime-threadbudget"></a>
#### struct keel::runtime::ThreadBudget

**位置**：[`include/keel/runtime.h:751`](../include/keel/runtime.h#L751)

本进程要建的进程数 / 线程数（`--print-plan` 与报告共用）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t scheduler = 0` | 每组件一条 | [`L752`](../include/keel/runtime.h#L752) |
| `size_t service_poll = 0` | 每个"在本进程里拥有服务端"的部署进程一条 | [`L753`](../include/keel/runtime.h#L753) |
| `size_t main = 1` | 节拍/信号 | [`L754`](../include/keel/runtime.h#L754) |

**方法**

##### `size_t total() const`

[`L755`](../include/keel/runtime.h#L755)

<a id="s-keel-runtime-runtimeconfig"></a>
#### struct keel::runtime::RuntimeConfig

**位置**：[`include/keel/runtime.h:771`](../include/keel/runtime.h#L771)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const deploy::GraphSpec* graph = nullptr` | 部署图。**必须比 Runtime 活得久**：Context 只保存指向它的指针（context.h 的<br>约定），复制一份图就多一个"两份图不一致"的可能。 | [`L774`](../include/keel/runtime.h#L774) |
| `const ComponentRegistry* registry = nullptr` | 组件实现注册表。同样必须比 Runtime 活得久。 | [`L777`](../include/keel/runtime.h#L777) |
| `std::map<std::string, std::string> bindings` | 组件名 → 注册名。没有条目时按同名匹配。 | [`L780`](../include/keel/runtime.h#L780) |
| `std::string process` | 空 = 单机模式（每个部署进程各一个 Context）；否则只跑这个部署进程。 | [`L783`](../include/keel/runtime.h#L783) |
| `deploy::ExecutorHost host = QueryExecutorHost()` | 宿主事实。默认值在构造时探测一次（`QueryExecutorHost`）。 | [`L786`](../include/keel/runtime.h#L786) |
| `uint64_t health_timeout_ns = 0` | 看门狗超时（ns）。0 = 不建 Watchdog，除非图里写了 `watchdog:`。 | [`L789`](../include/keel/runtime.h#L789) |
| `const AuthKeyring* auth_keys = nullptr` | 认证密钥。不拥有，必须比 Runtime 活得久。空 = 图里不能声明 auth。 | [`L792`](../include/keel/runtime.h#L792) |
| `disc::Registry* discovery = nullptr` | 非空时发布端登记、订阅端在租约内等待。不拥有。 | [`L795`](../include/keel/runtime.h#L795) |
| `bool reclaim_dead_segments = false` | 启动前回收「属主已死」且名字属于本图的通道段。活进程的段不动。 | [`L798`](../include/keel/runtime.h#L798) |
| `int build_attempts = 1` | 装配轮数：&gt;1 时失败会重试整轮（每个进程最多一次 Build/轮），用于"对端进程<br>比我晚起来"的分进程部署。单机模式没有对端，设 1。 | [`L802`](../include/keel/runtime.h#L802) |
| `std::chrono::milliseconds retry_delay{20}` | 重试退避：首轮延迟 retry_delay，之后翻倍，封顶 retry_max_delay。 | [`L805`](../include/keel/runtime.h#L805) |
| `std::chrono::milliseconds retry_max_delay{400}` | — | [`L806`](../include/keel/runtime.h#L806) |
| `bool lock_memory = false` | 为 true 时 Start 调用 LockProcessMemory（mlockall）。失败只记警告，不拒绝启动。 | [`L809`](../include/keel/runtime.h#L809) |

<a id="c-keel-runtime-runtime"></a>
#### class keel::runtime::Runtime

**位置**：[`include/keel/runtime.h:819`](../include/keel/runtime.h#L819)

一次装配好的运行期：持有 Context、组件、服务端与调度器。

生命周期（**不可交换**）：
    Assemble()  只建段/建服务端/建客户端，不起任何线程；
    Start()     先起服务 Poll 线程，再起调度线程（顺序见文件头）；
    Stop()      停调度器（等当前拍跑完）+ 停 Poll 线程；
    ~Runtime()  销毁组件 + 销毁 Context（段在这里被 unlink）。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::runtime::Runtime::ProcessSlot`](#s-keel-runtime-runtime-processslot) | [`L822`](../include/keel/runtime.h#L822) |
| [`struct keel::runtime::Runtime::ServiceReport`](#s-keel-runtime-runtime-servicereport) | [`L834`](../include/keel/runtime.h#L834) |

**方法**

##### `~Runtime()`

[`L842`](../include/keel/runtime.h#L842)

##### `Runtime(const Runtime&) = delete`

[`L844`](../include/keel/runtime.h#L844)

##### `Runtime& operator=(const Runtime&) = delete`

[`L845`](../include/keel/runtime.h#L845)

##### `static Problem Assemble(const RuntimeConfig& config, std::unique_ptr<Runtime>* out)`

[`L848`](../include/keel/runtime.h#L848)

装配。失败时 `*out` 保持不变，`Problem::kind` 说明下一步该改什么。

##### `Problem Start()`

[`L851`](../include/keel/runtime.h#L851)

起线程。失败时已经起的 Poll 线程会被收回。

##### `void Stop()`

[`L854`](../include/keel/runtime.h#L854)

停调度器与 Poll 线程（幂等）。可重复调用；没 Start 过也安全。

##### `const LaunchPlan& plan() const`

[`L856`](../include/keel/runtime.h#L856)

##### `const std::vector<std::string>& impl_names() const`

[`L857`](../include/keel/runtime.h#L857)

##### `bool started() const`

[`L858`](../include/keel/runtime.h#L858)

##### `std::vector<std::string> BuiltProcesses() const`

[`L861`](../include/keel/runtime.h#L861)

已经 Build 的部署进程名，按计划的启动顺序。

##### `std::vector<Scheduler::Stats> Stats() const`

[`L864`](../include/keel/runtime.h#L864)

每个组件一条，顺序与 `plan().components` 一致。

##### `std::vector<std::vector<std::pair<std::string, uint64_t>>> Flow() const`

[`L867`](../include/keel/runtime.h#L867)

与 `Stats()` 同序：组件的流计数；没有实现 InstrumentedComponent 时为空表。

##### `std::vector<Histogram::Snapshot> Latency() const`

[`L870`](../include/keel/runtime.h#L870)

与 `Stats()` 同序：每拍耗时快照（空图元件的 count == 0）。

##### `std::vector<LetExecutor::Stats> LetStats() const`

[`L873`](../include/keel/runtime.h#L873)

与 LET 组件装配顺序相同。没有 LET 组件时为空。

##### `std::vector<ServiceReport> Services() const`

[`L875`](../include/keel/runtime.h#L875)

##### `std::string MetricsJson()`

[`L878`](../include/keel/runtime.h#L878)

`{"<部署进程>": <metrics::Registry::ToJson()>, ...}`。

##### `uint64_t PollRounds() const`

[`L881`](../include/keel/runtime.h#L881)

服务 Poll 循环的总轮数（诊断"Poll 线程是不是真的在跑"）。

##### `size_t process_count() const`

[`L884`](../include/keel/runtime.h#L884)

组装完之后、Start 之前的不变量（供测试断言）。

##### `Context* context_for(const std::string& process)`

[`L887`](../include/keel/runtime.h#L887)

装配完成后按部署进程名取 Context。转发线程用它找发布端，不在 Step() 里调用。

##### `size_t component_count() const`

[`L891`](../include/keel/runtime.h#L891)

<a id="s-keel-runtime-runtime-processslot"></a>
##### struct keel::runtime::Runtime::ProcessSlot

**位置**：[`include/keel/runtime.h:822`](../include/keel/runtime.h#L822)

一个部署进程的装配结果。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L823`](../include/keel/runtime.h#L823) |
| `std::unique_ptr<Context> context` | — | [`L824`](../include/keel/runtime.h#L824) |
| `std::vector<ServiceServer*> servers` | 本进程建的服务端（`Context` 拥有对象，这里只借用指针）。 | [`L827`](../include/keel/runtime.h#L827) |
| `std::thread poll_thread` | — | [`L829`](../include/keel/runtime.h#L829) |
| `uint64_t poll_rounds = 0` | 只在 PollLoop 里写，Stop 之后读 | [`L830`](../include/keel/runtime.h#L830) |

<a id="s-keel-runtime-runtime-servicereport"></a>
##### struct keel::runtime::Runtime::ServiceReport

**位置**：[`include/keel/runtime.h:834`](../include/keel/runtime.h#L834)

服务端的运行统计（报告用）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L835`](../include/keel/runtime.h#L835) |
| `std::string process` | — | [`L836`](../include/keel/runtime.h#L836) |
| `uint64_t handled = 0` | — | [`L837`](../include/keel/runtime.h#L837) |
| `size_t clients = 0` | — | [`L838`](../include/keel/runtime.h#L838) |
| `uint64_t rejected = 0` | — | [`L839`](../include/keel/runtime.h#L839) |

<a id="s-keel-runtime-demo-frame"></a>
#### struct keel::runtime::demo::Frame

**位置**：[`include/keel/runtime.h:1558`](../include/keel/runtime.h#L1558)

示例组件的线格式。40 B、可平凡复制、无指针——可以原样放进共享内存槽位。

`digest` 覆盖 seq/src_seq/ns/hops/value：读侧据此区分"拿到一整帧"与"拿到半帧/
别人的字节"。这不是 E2E（e2e.h 有真正的 CRC-32C + 序号链），只是让示例的端到端
断言能证明"内容完整"而不只是"长度对"。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t seq = 0` | 本组件的发布序号（从 1 起） | [`L1559`](../include/keel/runtime.h#L1559) |
| `uint64_t src_seq = 0` | 源组件的序号，滤镜原样透传 | [`L1560`](../include/keel/runtime.h#L1560) |
| `uint64_t ns = 0` | 发布时刻（steady_clock 纳秒） | [`L1561`](../include/keel/runtime.h#L1561) |
| `uint64_t digest = 0` | 上面四个字段 + hops/value 的摘要 | [`L1562`](../include/keel/runtime.h#L1562) |
| `uint32_t hops = 0` | 经过几个组件（源 = 0） | [`L1563`](../include/keel/runtime.h#L1563) |
| `int32_t value = 0` | 负载：源 = 1，每跳 +1 | [`L1564`](../include/keel/runtime.h#L1564) |

<a id="fn-runtime-h"></a>
#### 自由函数（10）

##### `ComponentRegistry BuiltInRegistry()`

[`L361`](../include/keel/runtime.h#L361)

随库附带的示例实现。注册名见下方实现处的说明。

##### `bool LoadPlugin(const std::string& path, ComponentRegistry* registry, std::string* error)`

[`L676`](../include/keel/runtime.h#L676)

dlopen 一个组件插件、校验 ABI、再让它注册组件。

失败原因分八类，全部返回 false 且把完整诊断写进 `*error`（调用方按"装配失败"
处理，即退出码 4）：

  1. 插件不存在/不是可加载的 .so（dlopen 失败）；
  2. 没有导出入口符号（不是 keel 插件）；
  3. 没有导出 ABI 符号（ABI 约定之前的旧插件）；
  4. ABI 版本不符（另一版头文件编的）；
  5. 没有导出布局指纹符号（用本轮之前的头文件编的插件：有版本号但没有指纹）；
  6. **布局指纹不符**：ABI 版本号可能相同，但 sizeof/alignof/字段偏移不同——
     这正是"加了一个字段却忘了 bump kPluginAbi"的形态，也是本闸门存在的理由；
  7. 宿主没有导出进程级单例（缺 `-rdynamic` / `ENABLE_EXPORTS`，见 keel/dso.h）：
     放进来会得到"loan 计数各记一半、CDR 类型表各一份"的静默错误，所以拒绝；
  8. **加载成功但一个组件都没注册**——`keel_runtime_register` 的签名是
     `void(ComponentRegistry&)`（已发布的 ABI，不改），失败信息传不回来，所以
     成败用"注册表 size 有没有变"判：没变就是失败。最常见的原因是同一个 .so 被
     加载了两次（第二次的同名注册全部被拒），或者是插件要注册的组件名已经被
     别的实现占用。**没有任何一种会退化成 UB**：1–7 全部发生在调用插件代码之前。

一条**已知的判据边界**：判据只看 size，所以"注册了一半"（有的名字撞名被拒、
有的成功）仍算加载成功——要拦住它必须知道插件**打算**注册哪些名字，那需要新的
插件导出（会动 ABI），本轮不做。插件的 `Register` 失败原因应当打在它自己的
stderr 上（`tools/keel_run_plugin_demo.cc` 的 `RegisterOne` 就是这么做的）。

线程安全：`LoadPlugin` 维护"已加载插件"的静态表，**不是**线程安全的；在起任何
线程之前调用（keel-run 就是在读配置之前一次性加载完）。

所有权：句柄归**进程**，永不 dlclose。理由是三样东西必须同时活着——
(1) `ComponentRegistry` 里的 `std::function` 持有插件的代码指针；
(2) 组件实例的虚表在插件里；
(3) 插件自己的静态数据（计数器、常量）在它被 dlclose 时就没了。
一个正确的卸载点必须同时满足"注册表里不再引用它"且"所有实例已析构"，而在
`Runtime` 里这两个条件分别属于 `config.registry` 与 `scheduler_`——它们的生命
周期由**调用方**决定，`LoadPlugin` 看不见。引用计数能解决，代价是把生命周期
钩子塞进 `ComponentRegistry::Find`、工厂与每个实例：为了一个"进程运行中卸载
插件"的用例去改公开接口不合算。所以这里选**进程级所有权**，代价是插件的 `.so`
在退出前一直映射着（虚拟内存，不是 RSS 大户）。需要热更新的部署应该换进程
（exec 新版本），而不是在进程内换 .so。

插件只需要 `include/keel/runtime.h`：它拿到的注册表对象由本进程创建，组件通过
`ComponentContext` 的虚函数访问数据面。数据面（`Publisher` / `Subscriber` /
`Counter` / `Histogram`）是纯头文件，但 `ComponentContext::NowNs()` 这类薄封装
内部调 PAL（`pal::MonotonicNs()`），所以插件通常还要链接 `keel_pal`——链进去的
是它自己那份副本，**PAL 不需要**宿主 `-rdynamic`。样例见
tools/keel_run_plugin_demo.cc：那份样例用 `-Wl,--no-undefined` 把"插件到底还
缺哪个符号"变成链接期错误，而不是等到客户现场的 dlopen 才失败。

**但宿主仍然需要导出动态符号**：`detail::Counters()` / `cdr::detail::GetRegistry()`
是 inline 函数里的 static，插件各编一份，靠 ELF 的 UNIQUE 符号只能在"宿主也导出
了它"时合并。所以加载插件的宿主必须用 `-rdynamic`（CMake：
`set_target_properties(<host> PROPERTIES ENABLE_EXPORTS ON)`）。第 5 类失败就是
为漏掉这一步准备的，实测与原理见 `include/keel/dso.h`。

##### `LaunchPlan BuildLaunchPlan(const deploy::GraphSpec& graph, const std::string& process_filter, const deploy::ExecutorHost& host)`

[`L747`](../include/keel/runtime.h#L747)

展开一张图：进程过滤 + 启动顺序 + 执行器计划。

前置条件：`deploy::Validate(graph)` 没有 error（调用方先校验，本函数会再跑一次
并把结果并进 diagnostics——重复校验很便宜，而"计划里悄悄修正了一张非法图"是
绝对不能有的行为）。

##### `ThreadBudget PlanThreads(const LaunchPlan& plan, const deploy::GraphSpec& graph)`

[`L758`](../include/keel/runtime.h#L758)

##### `std::string FormatPlanText(const LaunchPlan& plan, const deploy::GraphSpec& graph, const std::string& source_label)`

[`L762`](../include/keel/runtime.h#L762)

`--print-plan` 的人类可读输出。`source_label` 形如
`examples/full_stack.yaml（profile prod）`，只用于抬头。

##### `std::string FormatPlanJson(const LaunchPlan& plan, const deploy::GraphSpec& graph, const std::string& source_label)`

[`L766`](../include/keel/runtime.h#L766)

`--print-plan --json` 的机器可读输出（单个 JSON 对象）。

##### `LetClockState LetStateFromHealth(ClockHealth::State state)`

[`L957`](../include/keel/runtime.h#L957)

##### `void RuntimeOverrunReport(const char* name, uint64_t step_ns, void*)`

[`L964`](../include/keel/runtime.h#L964)

##### `uint64_t FrameDigest(const Frame& frame)`

[`L1570`](../include/keel/runtime.h#L1570)

##### `void ReclaimDeadChannelSegments(const deploy::GraphSpec& graph)`

[`L2295`](../include/keel/runtime.h#L2295)

<a id="const-runtime-h"></a>
#### 常量（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr uint64_t kPluginAbi = 1` | 插件 ABI 版本（**手工**递增的那一半）。插件用 `keel_runtime_plugin_abi()` 报出它<br>编译时看到的这一个值，`LoadPlugin` 与自己的比，不相等就**拒绝加载**。<br><br>为什么版本是必需的，而不是可选的自报家门：插件与主程序各自编译一次，共享的<br>只有头文件。下面这些全是 ABI，不是"源码兼容"就能糊过去的：<br>  * `Component` 的虚表布局（加一个虚函数就整体错位）；<br>  * `ComponentContext` 的虚表布局（组件每拍都通过它访问数据面）；<br>  * `ComponentBuildInput` / `deploy::ComponentSpec` 的字段偏移；<br>  * `ComponentRegistry` 的布局（插件会直接调用它的 `Register`）。<br>头文件改了一处而插件没重编，`Step()` 就跳到别的槽位上去了——那是 UB，不是<br>"加载失败"。所以版本检查必须发生在**调用插件代码之前**（注册函数一执行就在写<br>注册表），而"没有导出 ABI 符号"的插件（本约定之前编译的）一律拒绝：<br>在这里"可能兼容"等价于"可能 UB"。<br><br>它现在与下面的 `kPluginLayoutFingerprint` **分工**：<br>  * 数据布局（sizeof / alignof / 字段偏移）由指纹**自动**覆盖：加一个字段却<br>    忘了递增这个数字，旧插件照样会被拒绝（见下一节的组成与边界）；<br>  * 指纹覆盖不到的仍然靠它：**虚表布局**（加/删/换序虚函数不改变 sizeof）、<br>    同尺寸字段换类型（`uint32_t` → `float`）、枚举值与字段语义的变化。<br><br>升级规则（收窄之后）：**改变虚表布局或跨模块语义**时递增它。纯数据布局改动<br>不必再靠人记得——但递增也不会错，指纹里也包含这个数字。 | [`L385`](../include/keel/runtime.h#L385) |

<a id="alias-runtime-h"></a>
#### 类型别名（4）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using ComponentFactory = std::function<std::unique_ptr<Component>(const ComponentBuildInput&)>` | — | [`L301`](../include/keel/runtime.h#L301) |
| `using PluginAbiFn = uint64_t (*)()` | 插件入口符号（三个都必须导出，`extern "C"`，否则符号会被 C++ 名字修饰改掉）：<br>  `extern "C" uint64_t keel_runtime_plugin_abi();`<br>  `extern "C" uint64_t keel_runtime_plugin_layout();`<br>  `extern "C" void keel_runtime_register(keel::runtime::ComponentRegistry&);` | [`L619`](../include/keel/runtime.h#L619) |
| `using PluginLayoutFn = uint64_t (*)()` | — | [`L620`](../include/keel/runtime.h#L620) |
| `using PluginRegisterFn = void (*)(ComponentRegistry&)` | — | [`L621`](../include/keel/runtime.h#L621) |

（另有 17 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="group-safety"></a>
## 模块：安全与契约

> 降级链、故障注入、健康监控、资源预算与部署校验——系统在异常输入与故障下的行为契约。

<a id="mod-supervisor-h"></a>
### include/keel/supervisor.h

[`include/keel/supervisor.h`](../include/keel/supervisor.h) · 1085 行 · 1 枚举 · 4 类 · 27 方法 · 1 函数

> Keel Supervisor：降级链执行器（header-only）。

<a id="e-keel-level"></a>
#### enum keel::Level

**位置**：[`include/keel/supervisor.h:137`](../include/keel/supervisor.h#L137) · **底层类型**：`uint8_t`

降级级别。序号即严重度：kNormal &lt; kDegraded &lt; kSafeStop &lt; kEmergency。

只有 4 级是刻意的：级别越多，"当前在哪一级"越难在几十毫秒内达成一致，而且每一级
都要有真实可执行的动作——没有动作的级别只是把风险藏起来（见 action_missing）。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kNormal = 0` | 正常 |
| `kDegraded = 1` | 降级：限速 / 降频 / 切备用输入 |
| `kSafeStop = 2` | 最小风险策略：减速靠边停车 |
| `kEmergency = 3` | 紧急：立即停车 / 断电 / 交给人或硬件 |

<a id="s-keel-degradationrule"></a>
#### struct keel::DegradationRule

**位置**：[`include/keel/supervisor.h:164`](../include/keel/supervisor.h#L164)

一条降级规则：当 `trigger` 被确认为不健康、当前级别满足 `from <= level < to` 时，
保持 `confirm_ns` 后迁到 `to`，并调用名为 `action` 的动作。

`trigger` / `action` 是**字符串常量**，Supervisor 在构造时复制一份，之后调用方
不必维持它们的生命周期。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* trigger` | 触发条件名，如 "perception.fatal" | [`L165`](../include/keel/supervisor.h#L165) |
| `Level from` | 从哪一级开始适用（current &gt;= from） | [`L166`](../include/keel/supervisor.h#L166) |
| `Level to` | 迁到哪一级（必须比 from 严重，否则规则非法） | [`L167`](../include/keel/supervisor.h#L167) |
| `uint64_t confirm_ns` | 持续多久才确认（防抖）；0 = 下一拍就确认 | [`L168`](../include/keel/supervisor.h#L168) |
| `const char* action` | 动作名，由应用用 OnAction() 注册 | [`L169`](../include/keel/supervisor.h#L169) |

<a id="c-keel-supervisor"></a>
#### class keel::Supervisor

**位置**：[`include/keel/supervisor.h:173`](../include/keel/supervisor.h#L173)

降级链执行器。一个进程一个（或每个控制域一个），由监控线程按固定周期 Tick()。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Supervisor::Options`](#s-keel-supervisor-options) | [`L191`](../include/keel/supervisor.h#L191) |
| [`struct keel::Supervisor::Stats`](#s-keel-supervisor-stats) | [`L229`](../include/keel/supervisor.h#L229) |

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Action = std::function<bool(Level)>` | 动作：入参是**要进入的目标级别**，返回 false 表示动作执行失败。<br><br>运行在 Supervisor 自己的线程里（不在 Tick 线程），可以阻塞，但必须可被放弃：<br>超时后 Supervisor 会把它当成失败并继续升级，迟到的结果直接丢弃。<br><br>捕获对象的生命周期：必须活到 WaitForActions() 返回（或 Supervisor 析构返回）。<br>只要动作在 destruct_wait_ns 内返回，析构本身就是那条 happens-before 边；超过<br>预算被放弃的动作只能由调用方自己保证（见文件头"动作收尾与析构语义"）。 | [`L183`](../include/keel/supervisor.h#L183) |
| `using LevelCallback = std::function<void(Level from, Level to)>` | 级别迁移回调（日志 / 上层联动）。运行在 Tick() 线程，必须短小。 | [`L186`](../include/keel/supervisor.h#L186) |
| `using NowFn = std::function<uint64_t()>` | 单调时间源，返回纳秒。为空时直接用 steady_clock；注入只用于确定性测试。 | [`L189`](../include/keel/supervisor.h#L189) |

**方法**

##### `explicit Supervisor(std::vector<DegradationRule> rules)`

[`L254`](../include/keel/supervisor.h#L254)

`rules` 在构造时复制一份；非法规则被丢弃并计入 stats().invalid_rules。

（这里不用 `Options options = Options{}` 作默认实参：嵌套类的默认成员初始化器
在类内默认实参里不可见，clang 会直接报错。）

##### `Supervisor(std::vector<DegradationRule> rules, Options options)`

[`L256`](../include/keel/supervisor.h#L256)

##### `Supervisor(const Supervisor&) = delete`

[`L258`](../include/keel/supervisor.h#L258)

##### `Supervisor& operator=(const Supervisor&) = delete`

[`L259`](../include/keel/supervisor.h#L259)

##### `Supervisor(Supervisor&&) = delete`

[`L261`](../include/keel/supervisor.h#L261)

##### `Supervisor& operator=(Supervisor&&) = delete`

[`L262`](../include/keel/supervisor.h#L262)

##### `~Supervisor()`

[`L269`](../include/keel/supervisor.h#L269)

析构：先 WaitForActions(destruct_wait_ns)（有界），再销毁。

动作线程只持有 shared_ptr&lt;Job&gt; + shared_ptr&lt;ActionTracker&gt;，从不碰 Supervisor
的成员，所以"超预算被放弃的动作"不会访问已析构的 Supervisor；它可能访问的是
自己捕获的**调用方对象**，那部分只能由调用方保证（见文件头）。

##### `void OnAction(const char* name, Action fn)`

[`L274`](../include/keel/supervisor.h#L274)

注册动作。同名重复注册以最后一次为准；空名字或空函数被忽略。

初始化阶段调用，必须早于第一次 Tick()，且不得与 Tick() 并发。

##### `bool Report(const char* trigger, bool healthy)`

[`L283`](../include/keel/supervisor.h#L283)

喂一个事件：来自看门狗 / 应用自检 / 外部命令。

`healthy == false` 表示触发源不健康；`true` 表示解除。返回 false 表示这个
触发源没有在规则里声明（不记录、不崩溃、不静默成功）。任意线程可调用。

注意：这里只改"触发源状态"，**不迁移级别**。级别只由 Tick() 推进，所以
从 Report 到降级最多有一个 Tick 的延迟（默认 10-100 ms）。

##### `bool Clear(const char* trigger)`

[`L288`](../include/keel/supervisor.h#L288)

触发源解除（= Report(trigger, true)）。**不会**立即把级别降回去：恢复要走
静默期 + 确认门，见 Tick()。名字叫 Clear 是因为它不是"恢复系统"，只是
"这条触发源不再成立"。

##### `void Tick()`

[`L294`](../include/keel/supervisor.h#L294)

推进状态机。只允许一个监控线程调用；每次最多迁移一级。

Tick 的周期同时决定了三件事的分辨率：确认窗口、静默期、动作超时检测。
它从不等待动作：动作在自己的线程里跑，这里只轮询结果。

##### `Level level() const`

[`L297`](../include/keel/supervisor.h#L297)

当前级别。任意线程可读（原子读）。

##### `bool ConfirmRecovery()`

[`L305`](../include/keel/supervisor.h#L305)

显式确认可以离开 kSafeStop / kEmergency（人工确认或更高层决策）。

语义是"授权"不是"立即恢复"：返回 true 只表示登记了授权，真正的下降仍要等
Tick 满足静默期。一次授权只允许降一级；任何新故障都会作废它。
返回 false 表示现在不需要确认（级别低于 confirmation_from）或还有触发源
不健康（此时给了也不会被采用）。

##### `bool Retry()`

[`L312`](../include/keel/supervisor.h#L312)

显式重试当前级别**最后一次失败**的动作（控制面操作）。

只有"已经到顶（kEmergency）且动作失败/超时"时才有待重试项；它是一次性的，
用完即失效，失败后会重新登记。除了这个入口，Supervisor 不会自动重试任何动作。
返回 false 表示没有待重试项。

##### `void SetLevelCallback(LevelCallback cb)`

[`L315`](../include/keel/supervisor.h#L315)

级别迁移回调。传 nullptr 关闭。与 Tick() 并发安全（Tick 入口拷贝一次）。

##### `Stats stats() const`

[`L318`](../include/keel/supervisor.h#L318)

计数快照。

##### `uint64_t ActionCount() const`

[`L324`](../include/keel/supervisor.h#L324)

已派发到动作线程的动作累计数（单调不减）。

只统计**真的起了线程**的动作：动作名为空/未注册（action_missing）、槽位耗尽
（action_dropped）不计入——它们在 stats() 里各有计数器。任意线程可读。

##### `uint64_t CompletedActionCount() const`

[`L327`](../include/keel/supervisor.h#L327)

已收尾的动作累计数（动作线程返回后 +1，含超时/被放弃之后才返回的动作）。

##### `size_t PendingActions() const`

[`L335`](../include/keel/supervisor.h#L335)

已派发但**还没返回**的动作数（= ActionCount() - CompletedActionCount()）。

0 表示没有任何动作线程还在跑，可以安全销毁动作捕获的对象。可轮询：只读两个
原子量，不加锁、不分配、不调用用户代码。任意线程可读。

##### `bool WaitForActions(uint64_t timeout_ns)`

[`L351`](../include/keel/supervisor.h#L351)

等**调用时刻已派发**的动作全部返回。返回是否在预算内等到。

返回 true 时，所有动作线程对捕获对象的访问都已结束（release/acquire 配对），
调用方从此可以安全销毁这些对象。它**不**回收结果：要更新 stats()/level()，
由唯一的 Tick 线程再 Tick 一拍。调用时刻之后新派发的动作不在等待范围内。

`timeout_ns == 0` 表示不设上限——它与 `action_timeout_ns == 0` 同一约定，不是
"立刻返回"。超预算返回 false，`PendingActions()` 会告诉你还剩几个。

不得在动作内部调用（会等到自己）；与析构并发调用属于调用方违约（同 Tick）。

##### `bool WaitForCompletedActions(uint64_t completed_count, uint64_t timeout_ns)`

[`L358`](../include/keel/supervisor.h#L358)

等**累计收尾数**达到 `completed_count`。用于"某个动作故意卡着，但另一个必须
完成"的场合（例如验证卡死的动作没有堵住降级链）。返回是否在预算内等到。

与 WaitForActions 一样只建立 happens-before、不回收结果；`timeout_ns == 0`
表示不设上限。

##### `size_t rule_count() const`

[`L361`](../include/keel/supervisor.h#L361)

规则 / 触发源数量（配置自检用）。

##### `size_t trigger_count() const`

[`L362`](../include/keel/supervisor.h#L362)

##### `bool trigger_unhealthy(const char* trigger) const`

[`L365`](../include/keel/supervisor.h#L365)

某个触发源当前是否不健康；未声明返回 false。

##### `bool action_in_flight() const`

[`L368`](../include/keel/supervisor.h#L368)

是否有动作正在飞（或已派发未回收）。

##### `bool recovery_ready() const`

[`L373`](../include/keel/supervisor.h#L373)

静默期已满足、不需要确认就会在下一拍降级（恢复路径自检用）。

##### `bool awaiting_confirmation() const`

[`L378`](../include/keel/supervisor.h#L378)

静默期已满足，只差一次 ConfirmRecovery()。

<a id="s-keel-supervisor-options"></a>
##### struct keel::Supervisor::Options

**位置**：[`include/keel/supervisor.h:191`](../include/keel/supervisor.h#L191)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t action_timeout_ns = 100ull * 1000 * 1000` | 单个动作的超时。0 = 不设超时（动作可以永久阻塞）。<br>超时按"动作失败"处理：升级到下一级，卡住的线程被放弃。 | [`L194`](../include/keel/supervisor.h#L194) |
| `uint64_t destruct_wait_ns = 100ull * 1000 * 1000` | 析构时等动作收尾的预算。0 = 不设上限（析构可能永久阻塞）。<br><br>它只决定"卡死的动作最多能把析构拖多久"，默认与 action_timeout_ns 同量级：<br>运行期已经把超过这个预算的动作当成失败，收尾时再等更久也买不到正确性。<br>如果某个级别有**合法**的长动作（CAN 下发、执行器使能），把它调到 &gt;= 最慢<br>合法动作，否则析构可能在动作还在写捕获对象时就返回。 | [`L202`](../include/keel/supervisor.h#L202) |
| `uint64_t recovery_hold_ns = 1ull * 1000 * 1000 * 1000` | 恢复前的静默期：所有触发源健康、且没有动作在飞，连续安静这么久才降一级。<br>0 = 不需要静默期（仍然逐级、仍然要过确认门）。 | [`L206`](../include/keel/supervisor.h#L206) |
| `Level confirmation_from = Level::kSafeStop` | 从这一级起，恢复需要显式 ConfirmRecovery()（人工 / 更高层决策）。<br>默认 kSafeStop：kDegraded -&gt; kNormal 自动，kSafeStop / kEmergency 必须确认。 | [`L210`](../include/keel/supervisor.h#L210) |
| `uint64_t recovery_auth_ns = 0` | ConfirmRecovery 授权的有效期。0 = 不超时（与旧行为一致）。<br>超过后下一次 Tick 丢弃授权，调用方必须重新确认。 | [`L214`](../include/keel/supervisor.h#L214) |
| `bool require_level_coverage = true` | 为 true 时，从 kDegraded 到最严重的降级目标之间，每一级都必须有一条<br>from &lt; to 的规则。空表不检查。关掉它才能写"跳级"配置。 | [`L218`](../include/keel/supervisor.h#L218) |
| `size_t max_inflight_actions = 4` | 同时允许在飞的动作数（含卡死的）。上限 kMaxJobs，0 按 1 处理。<br>槽位耗尽时不再派发动作：级别照常迁移，计入 action_dropped。 | [`L222`](../include/keel/supervisor.h#L222) |
| `NowFn now = nullptr` | 单调时间源；为空用 steady_clock。 | [`L225`](../include/keel/supervisor.h#L225) |

<a id="s-keel-supervisor-stats"></a>
##### struct keel::Supervisor::Stats

**位置**：[`include/keel/supervisor.h:229`](../include/keel/supervisor.h#L229)

计数快照。全部是累计值（单调不减），进程重启才清零。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t reports = 0` | Report() 调用次数（含 healthy） | [`L230`](../include/keel/supervisor.h#L230) |
| `uint64_t unknown_triggers = 0` | 未在规则里声明的触发源 | [`L231`](../include/keel/supervisor.h#L231) |
| `uint64_t transitions = 0` | 向更严重级别的迁移次数 | [`L232`](../include/keel/supervisor.h#L232) |
| `uint64_t recoveries = 0` | 向更轻级别的迁移次数 | [`L233`](../include/keel/supervisor.h#L233) |
| `uint64_t escalations = 0` | 其中由"动作失败/超时"触发的升级 | [`L234`](../include/keel/supervisor.h#L234) |
| `uint64_t retries = 0` | 显式 Retry() 生效次数 | [`L235`](../include/keel/supervisor.h#L235) |
| `uint64_t action_ok = 0` | 动作返回 true | [`L236`](../include/keel/supervisor.h#L236) |
| `uint64_t action_failed = 0` | 动作返回 false / 抛异常 | [`L237`](../include/keel/supervisor.h#L237) |
| `uint64_t action_timed_out = 0` | 动作超时（按失败处理） | [`L238`](../include/keel/supervisor.h#L238) |
| `uint64_t action_missing = 0` | 动作名为空或未注册 | [`L239`](../include/keel/supervisor.h#L239) |
| `uint64_t action_dropped = 0` | 没有空闲槽位 / 线程创建失败 | [`L240`](../include/keel/supervisor.h#L240) |
| `uint64_t discarded_results = 0` | 超时或被更严重降级接管后才返回的结果（丢弃） | [`L241`](../include/keel/supervisor.h#L241) |
| `uint64_t confirm_windows = 0` | 进入确认窗口的次数（抖动越频繁越大） | [`L242`](../include/keel/supervisor.h#L242) |
| `uint64_t clock_regressions = 0` | Tick 看到时钟回退的次数 | [`L243`](../include/keel/supervisor.h#L243) |
| `uint64_t invalid_rules = 0` | 构造时丢弃的非法规则 | [`L244`](../include/keel/supervisor.h#L244) |
| `uint64_t last_event_ns = 0` | 最近一次派发动作的时刻 | [`L245`](../include/keel/supervisor.h#L245) |
| `std::string last_action` | 最近一次派发的动作名 | [`L246`](../include/keel/supervisor.h#L246) |
| `std::string last_trigger` | 最近一次 Report 的触发源 | [`L247`](../include/keel/supervisor.h#L247) |

<a id="fn-supervisor-h"></a>
#### 自由函数（1）

##### `const char* LevelName(Level level)`

[`L145`](../include/keel/supervisor.h#L145)

级别名（日志 / 测试失败信息用）。

（另有 26 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-supervisor-config-h"></a>
### include/keel/supervisor_config.h

[`include/keel/supervisor_config.h`](../include/keel/supervisor_config.h) · 422 行 · 3 类 · 7 方法 · 5 函数

> Keel 降级链的配置层：把 `degradation` 块的声明接进 Supervisor（header-only）。

<a id="s-keel-supcfg-rule"></a>
#### struct keel::supcfg::Rule

**位置**：[`include/keel/supervisor_config.h:44`](../include/keel/supervisor_config.h#L44)

一条通过校验的降级规则。

与 `DegradationRule` 的区别：字符串自带存储（不依赖调用方的 const char* 寿命），
from / to 已解析成 Level，confirm_ns 已换算成纳秒。Build 内部用它构造 Supervisor，
应用也可以用它做启动日志与自检（“声明了几条规则、每条是什么”）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string trigger` | 触发源名（= degradation 块名） | [`L45`](../include/keel/supervisor_config.h#L45) |
| `Level from = Level::kNormal` | — | [`L46`](../include/keel/supervisor_config.h#L46) |
| `Level to = Level::kNormal` | — | [`L47`](../include/keel/supervisor_config.h#L47) |
| `uint64_t confirm_ns = 0` | 由 confirm_ms 换算而来 | [`L48`](../include/keel/supervisor_config.h#L48) |
| `std::string action` | — | [`L49`](../include/keel/supervisor_config.h#L49) |

**方法**

##### `bool is_recovery() const`

[`L56`](../include/keel/supervisor_config.h#L56)

恢复规则：from 比 to 严重。

Supervisor 只执行 from &lt; to 的规则（构造期会丢弃 from &gt;= to 并计入
stats().invalid_rules），所以恢复规则**不会**交给 Supervisor，而是由应用在
级别回调里执行动作，见 FindRecoveryRule。

<a id="c-keel-supcfg-actiontable"></a>
#### class keel::supcfg::ActionTable

**位置**：[`include/keel/supervisor_config.h:67`](../include/keel/supervisor_config.h#L67)

Build 期唯一的“已注册动作”来源。

它同时承担两件事：① 校验配置里出现的动作名；② 给构造出来的 Supervisor 注册动作。
校验与注册用的是同一张表，所以“配置里写了、代码里忘了注册”不可能在 Build 之后
才暴露——这正是 docs/29 §8.3 说的那个最常见的上线事故。

空名字被忽略（配置里也不可能引用空动作名：解析期就拒绝空值）。同名重复登记以
最后一次为准（与 Supervisor::OnAction 一致）。

**方法**

##### `ActionTable& Add(std::string name, Supervisor::Action fn)`

[`L70`](../include/keel/supervisor_config.h#L70)

登记“名字 + 实现”。

##### `ActionTable& AddName(std::string name)`

[`L75`](../include/keel/supervisor_config.h#L75)

只登记名字、不给实现：静态分析工具（没有动作函数可执行）用它校验配置。
Build 遇到配置引用了这种“只有名字”的动作会直接报错，不会让它变成运行期的
action_missing。

##### `bool Has(const std::string& name) const`

[`L78`](../include/keel/supervisor_config.h#L78)

这个名字是否登记过。

##### `bool Implemented(const std::string& name) const`

[`L81`](../include/keel/supervisor_config.h#L81)

这个名字是否有实现（只登记名字的返回 false）。

##### `size_t size() const`

[`L83`](../include/keel/supervisor_config.h#L83)

##### `const std::vector<std::pair<std::string, Supervisor::Action>>& entries() const`

[`L86`](../include/keel/supervisor_config.h#L86)

登记顺序的只读视图（Build 按这个顺序注册动作）。

<a id="s-keel-supcfg-result"></a>
#### struct keel::supcfg::Result

**位置**：[`include/keel/supervisor_config.h:98`](../include/keel/supervisor_config.h#L98)

Validate / Build 的结果。

errors 与 config::ParseError 同构（带行号列号），因此“解析期错误”和“Build 期
错误”可以用同一套代码打印、同一套测试断言行号。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool ok = false` | — | [`L99`](../include/keel/supervisor_config.h#L99) |
| `std::vector<config::ParseError> errors` | — | [`L100`](../include/keel/supervisor_config.h#L100) |
| `std::vector<Rule> rules` | 通过校验的**配置**规则（降级 + 恢复），按声明顺序。手工规则不在里面。 | [`L103`](../include/keel/supervisor_config.h#L103) |
| `size_t degradation_rules = 0` | rules 里 from &lt; to 的条数（Supervisor 会执行） | [`L104`](../include/keel/supervisor_config.h#L104) |
| `size_t recovery_rules = 0` | rules 里 from &gt; to 的条数（应用在回调里执行） | [`L105`](../include/keel/supervisor_config.h#L105) |
| `std::unique_ptr<Supervisor> supervisor` | 仅 Build 且 ok 时非空；动作已按 ActionTable 注册完毕。 | [`L108`](../include/keel/supervisor_config.h#L108) |

<a id="fn-supervisor-config-h"></a>
#### 自由函数（5）

##### `bool ParseLevelName(const std::string& text, Level& level)`

[`L144`](../include/keel/supervisor_config.h#L144)

级别名 -&gt; Level。

只接受 LevelName() 的输出（normal / degraded / safe_stop / emergency），大小写
敏感：配置是给人读的，模糊匹配只会让 `safeStop`、`Safe_Stop` 这类拼写悄悄变成
合法输入。返回 false 表示不是合法级别名（level 不被修改）。

##### `Result Validate(const std::vector<config::DegradationSpec>& specs, const ActionTable& actions, const Supervisor::Options& options)`

[`L197`](../include/keel/supervisor_config.h#L197)

校验配置里的降级声明，**不**构造 Supervisor、不执行任何动作（CI / `keel analyze`
一类的静态检查可以直接用）。

一次尽量报全：同一条规则可以同时报“级别名非法”和“confirm_ms=0”，但**不会**在
一条已经有错的规则上再报重复——有错的规则不进规则表，也就不占用 (from, to) 的
位置，否则第二条会被一条根本不会生效的规则挡住，错误信息反而更难看懂。

##### `Result Build(const std::vector<config::DegradationSpec>& specs, const ActionTable& actions, const std::vector<DegradationRule>& manual_rules = {}, const Supervisor::Options& options = Supervisor::Options{})`

[`L354`](../include/keel/supervisor_config.h#L354)

校验并构造 Supervisor。

规则顺序：**配置规则在前（声明顺序）、手工规则在后**。手工规则不做语义校验——
它们是编译期常量，代码就是唯一真相；Supervisor 构造期会把非法手工规则计入
stats().invalid_rules、把未注册动作计入 action_missing（docs/29 §9），与引入
配置层之前完全一致。也就是说编程接口没有被配置挤掉，只是多了一条来源。

##### `Result Build(const config::ParseResult& parsed, const ActionTable& actions, const std::vector<DegradationRule>& manual_rules = {}, const Supervisor::Options& options = Supervisor::Options{})`

[`L382`](../include/keel/supervisor_config.h#L382)

直接吃 config::Parse 的结果：解析有错就原样返回那些错误（带行号），不构造任何
东西——半成品配置不许变成一条降级链。

##### `const Rule* FindRecoveryRule(const std::vector<Rule>& rules, Level from)`

[`L413`](../include/keel/supervisor_config.h#L413)

查“离开 from 这一级（向更轻的方向）时该执行哪个恢复动作”。没有匹配返回 nullptr。

恢复动作的执行者是**应用**：Supervisor 的恢复路径只做级别迁移，不派发动作
（docs/29 §4.3：降级动作名表达“进入更安全的一级”，恢复的语义不同）。典型接法：

    supervisor.SetLevelCallback([&] (Level from, Level to) {
        if (const supcfg::Rule* rule = supcfg::FindRecoveryRule(built.rules, from)) {
            // 自己起线程 / 投递到执行器，不要在 Tick 线程里阻塞
            resume_async(rule-&gt;action);
        }
    });

关于 `to`：Supervisor 逐级恢复（一次一级），所以动作在“离开 from”的那一步执行，
可能还没到规则声明的 `to`；`to` 记录的是这次恢复的目标级别，用于重复检查与日志。

（另有 4 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-fault-h"></a>
### include/keel/fault.h

[`include/keel/fault.h`](../include/keel/fault.h) · 449 行 · 2 枚举 · 4 类 · 9 方法 · 1 函数

> Keel 故障注入框架（header-only）。

<a id="e-keel-fault-faultkind"></a>
#### enum keel::fault::FaultKind

**位置**：[`include/keel/fault.h:64`](../include/keel/fault.h#L64)

故障类型。每一类都对应 docs/19-test-matrix.md §4 的注入项。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kDropFrame` | 丢弃：命中则 BeforePublish 返回 false，本帧不发布 |
| `kDuplicateFrame` | 重复：命中则标记，调用方应按 duplicated 计数再发一次 |
| `kReorder` | 乱序：命中则扣留 param 纳秒（"延迟一帧"）后放行 |
| `kCorruptPayload` | 位翻转：命中则翻转载荷第 param 位（0 基），不改 len |
| `kDelayNs` | 固定延迟：命中则等到 param 纳秒后再放行 |
| `kPublishFail` | 发布失败：命中则 BeforePublish 返回 false，模拟发布端错误 |

<a id="s-keel-fault-faultspec"></a>
#### struct keel::fault::FaultSpec

**位置**：[`include/keel/fault.h:73`](../include/keel/fault.h#L73)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `FaultKind kind` | — | [`L74`](../include/keel/fault.h#L74) |
| `double probability = 1.0` | 每帧命中概率，0..1。0 与 1 是确定边界，不消耗随机数。 | [`L76`](../include/keel/fault.h#L76) |
| `uint64_t param = 0` | kCorruptPayload：bit 位置（0 基，bit 0 = 首字节最低位）；<br>kDelayNs / kReorder：纳秒。 | [`L79`](../include/keel/fault.h#L79) |

<a id="c-keel-fault-rng"></a>
#### class keel::fault::Rng

**位置**：[`include/keel/fault.h:87`](../include/keel/fault.h#L87)

确定性伪随机源：xorshift64*。

选它的理由不是"随机性有多好"，而是**可复现且状态只有一个 64 位字**：
同 seed 同序列，跨平台逐位一致（没有浮点运算，没有实现定义的取模）。
概率注入用不到密码学强度，需要的是"同一个种子能重放同一条故障序列"。

**方法**

##### `explicit Rng(uint64_t seed)`

[`L91`](../include/keel/fault.h#L91)

seed 为 0 时不原样使用：全零是 xorshift 的不动点（序列恒为 0），
替换成黄金比例常量，让 seed=0 也能得到正常序列。

##### `uint64_t Next()`

[`L93`](../include/keel/fault.h#L93)

##### `double NextDouble()`

[`L103`](../include/keel/fault.h#L103)

[0, 1)：取高 53 位（double 尾数位宽），每个可取值等概率。

<a id="e-keel-fault-outcome"></a>
#### enum keel::fault::Outcome

**位置**：[`include/keel/fault.h:110`](../include/keel/fault.h#L110)

单帧结局。BeforePublish 每调用一次恰好产生一个结局，与 Stats 的分类一一对应。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kPassed` | 未命中任何故障 |
| `kDropped` | kDropFrame 命中 |
| `kDuplicated` | kDuplicateFrame 命中（本帧已放行，调用方负责重发） |
| `kReordered` | kReorder 命中（已扣留 param 纳秒） |
| `kCorrupted` | kCorruptPayload 命中且确实翻了一位 |
| `kFailed` | kPublishFail 命中，或调用方违约（len == nullptr） |
| `kDelayed` | kDelayNs 命中 |

<a id="c-keel-fault-injector"></a>
#### class keel::fault::Injector

**位置**：[`include/keel/fault.h:125`](../include/keel/fault.h#L125)

故障注入器：包在发布路径上。

生命周期内保持一个 Rng 与一份 Stats；构造后 specs 不可变（避免运行期改配置
破坏"同 seed 同序列"）。复制一个 Injector 会连随机状态一起复制，两条副本
之后会走出**完全相同**的故障序列——这正是确定性测试需要的性质。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::fault::Injector::Stats`](#s-keel-fault-injector-stats) | [`L155`](../include/keel/fault.h#L155) |

**方法**

##### `Injector(std::vector<FaultSpec> specs, uint64_t seed)`

[`L130`](../include/keel/fault.h#L130)

specs 顺序即优先级（第一个命中者决定结局）。probability 不在 [0,1]
或为 NaN 时抛 std::invalid_argument：配置错误应在加载期炸掉，而不是
悄悄变成"某类故障永不触发"。

##### `bool BeforePublish(void* buf, size_t* len)`

[`L146`](../include/keel/fault.h#L146)

判定本帧命运，并按需改写缓冲区。

返回 true  = 允许发布。
返回 false = 本帧被丢弃（kDropFrame）或发布应失败（kPublishFail）；
             用 last_outcome() 区分这两种情况。

副作用：
  - 命中 kCorruptPayload 时翻转 buf 里的一个 bit（长度不变）；
  - 命中 kDelayNs / kReorder 时真的等待（≥ param 纳秒）；
  - 未命中的帧一个字节都不改，*len 也不变（参数保留 len 指针是为了
    将来加截断/填充类故障时接口不动）。

前置条件：*len 是 buf 可写字节数。len == nullptr 属于调用方违约，按
failed 计并返回 false（不解引用空指针，也不假装成功）。

##### `const Stats& stats() const`

[`L171`](../include/keel/fault.h#L171)

##### `Outcome last_outcome() const`

[`L174`](../include/keel/fault.h#L174)

最近一次 BeforePublish 的结局（未调用过时为 kPassed）。

##### `const std::vector<FaultSpec>& specs() const`

[`L177`](../include/keel/fault.h#L177)

构造时传入的故障列表（顺序即优先级）。

<a id="s-keel-fault-injector-stats"></a>
##### struct keel::fault::Injector::Stats

**位置**：[`include/keel/fault.h:155`](../include/keel/fault.h#L155)

逐类计数。**每帧恰好落在其中一个分类里**，因此
    total == dropped + duplicated + reordered + corrupted + failed + delayed + passed
恒成立（右边就是 Accounted()）。

delayed / passed 是在给定骨架之外补的两项：没有它们，干净帧既不在
dropped 也不在 failed，total 永远对不上分类之和，统计就没法当门禁用。
delayed_ns 是**请求的**延迟总时长，不是帧数，不参与上面的求和。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t total = 0` | BeforePublish 调用次数 | [`L156`](../include/keel/fault.h#L156) |
| `uint64_t dropped = 0` | kDropFrame 命中 | [`L157`](../include/keel/fault.h#L157) |
| `uint64_t duplicated = 0` | kDuplicateFrame 命中（尚需调用方重发） | [`L158`](../include/keel/fault.h#L158) |
| `uint64_t reordered = 0` | kReorder 命中（已扣留 param 纳秒） | [`L159`](../include/keel/fault.h#L159) |
| `uint64_t corrupted = 0` | kCorruptPayload 命中且确实翻了一位 | [`L160`](../include/keel/fault.h#L160) |
| `uint64_t failed = 0` | kPublishFail 命中（或 len 违约） | [`L161`](../include/keel/fault.h#L161) |
| `uint64_t delayed = 0` | kDelayNs 命中 | [`L162`](../include/keel/fault.h#L162) |
| `uint64_t passed = 0` | 未命中任何故障 | [`L163`](../include/keel/fault.h#L163) |
| `uint64_t delayed_ns = 0` | kDelayNs / kReorder 累计注入的纳秒数 | [`L164`](../include/keel/fault.h#L164) |

**方法**

###### `uint64_t Accounted() const`

[`L166`](../include/keel/fault.h#L166)

<a id="fn-fault-h"></a>
#### 自由函数（1）

##### `std::vector<FaultSpec> Preset(const std::string& name)`

[`L304`](../include/keel/fault.h#L304)

从场景名构造一组故障，便于测试参数化。命名约定（大小写敏感）：

  none / ""               → 空列表，等价于"不注入"
  drop&lt;P&gt;                 → 丢失 P%（可带小数：drop0.5 = 0.5%）
  duplicate&lt;P&gt;            → 重复 P%
  reorder&lt;P&gt;              → 扣留 P% 的帧，param=0（纯标记，见文件头的边界说明）
  corrupt&lt;P&gt;              → 翻转 P% 的帧的第 0 位
  corrupt@&lt;bit&gt;           → 100% 翻转第 bit 位，对应 F02 的 bitflip --bit 17
  fail&lt;P&gt;                 → 发布失败 P%
  delay&lt;D&gt;&lt;unit&gt;          → 固定延迟 D，单位 ns/us/ms/s，例如 delay50us

未知名字抛 std::invalid_argument，**不返回空表**：拼错的 preset 若静默变成
"不注入"，整组故障测试会假绿。概率超过 100% 同样抛。

（另有 5 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-health-h"></a>
### include/keel/health.h

[`include/keel/health.h`](../include/keel/health.h) · 344 行 · 1 枚举 · 2 类 · 13 方法 · 1 函数

> Keel 健康监控与看门狗。

<a id="e-keel-healthstate"></a>
#### enum keel::HealthState

**位置**：[`include/keel/health.h:67`](../include/keel/health.h#L67)

**取值**：`kOk`、`kDegraded`、`kFatal`

<a id="s-keel-healthrecord"></a>
#### struct keel::HealthRecord

**位置**：[`include/keel/health.h:83`](../include/keel/health.h#L83)

每个被监控对象的健康记录。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L84`](../include/keel/health.h#L84) |
| `HealthState state = HealthState::kOk` | — | [`L85`](../include/keel/health.h#L85) |
| `uint64_t beats = 0` | 累计心跳 | [`L86`](../include/keel/health.h#L86) |
| `uint64_t missed_windows = 0` | 超期次数（每次 Check 观测到超期记 1 次） | [`L87`](../include/keel/health.h#L87) |
| `uint64_t last_beat_ns = 0` | 最近一次心跳时刻；0 表示从未心跳 | [`L88`](../include/keel/health.h#L88) |
| `uint64_t max_gap_ns = 0` | 观测到的最大心跳间隔（首次心跳无间隔，记 0） | [`L89`](../include/keel/health.h#L89) |

<a id="c-keel-watchdog"></a>
#### class keel::Watchdog

**位置**：[`include/keel/health.h:117`](../include/keel/health.h#L117)

看门狗：被监控方调用 Beat()，监控方周期性 Check()。

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Callback = std::function<void(const HealthRecord&)>` | 状态变化回调（触发降级 / 记录事件）。运行在 Check() 线程。 | [`L120`](../include/keel/health.h#L120) |
| `using NowFn = std::function<uint64_t()>` | 单调时间源，返回纳秒。为空时直接用 steady_clock（生产路径没有间接调用）；<br>注入非空函数仅用于确定性测试。 | [`L124`](../include/keel/health.h#L124) |

**方法**

##### `Watchdog(std::vector<std::string> names, uint64_t timeout_ns, uint32_t fatal_after = 3, NowFn now = nullptr)`

[`L129`](../include/keel/health.h#L129)

timeout_ns：多久没心跳算超期；fatal_after：连续超期多少次升级为 kFatal。

`fatal_after == 0` 按 1 处理。`now` 为空时使用 steady_clock。

##### `Watchdog(const Watchdog&) = delete`

[`L144`](../include/keel/health.h#L144)

##### `Watchdog& operator=(const Watchdog&) = delete`

[`L145`](../include/keel/health.h#L145)

##### `size_t size() const`

[`L148`](../include/keel/health.h#L148)

被监控对象数量。

##### `bool Beat(size_t index)`

[`L152`](../include/keel/health.h#L152)

被监控方调用（任意线程安全）。
返回 false 表示 index 越界：未记录心跳，调用方应视为配置错误。

##### `bool Beat(const std::string& name)`

[`L183`](../include/keel/health.h#L183)

按名字 Beat。返回 false 表示名字未注册（不记录心跳，不静默成功）。

重复名字匹配第一个。监控对象通常是"每 RT 线程一个"，数量很小，
因此这里用线性扫描：Beat 热路径上不引入哈希表、锁或分配。

##### `void Check()`

[`L197`](../include/keel/health.h#L197)

监控方周期性调用，推进状态机。只允许一个监控线程调用。

分两遍扫描：第一遍只推进状态（不调用用户代码），第二遍才按对象顺序回调。
这样回调里的 any_fatal() / snapshot() 看到的是**完整窗口**后的状态，
不会因为"另一个对象的致命状态还没轮到扫描"而漏掉安全动作。

##### `HealthState state(size_t index) const`

[`L263`](../include/keel/health.h#L263)

单对象状态。越界返回 kFatal（未知即故障，不做静默的 kOk）。

##### `HealthRecord record(size_t index) const`

[`L271`](../include/keel/health.h#L271)

单对象记录快照。越界返回 name 为空、state 为 kFatal 的记录。

##### `std::vector<HealthRecord> snapshot() const`

[`L289`](../include/keel/health.h#L289)

全量快照，顺序与构造时的名字顺序一致。会分配，仅用于监控/日志路径。

##### `bool all_ok() const`

[`L299`](../include/keel/health.h#L299)

是否所有对象都是 kOk。没有监控对象时返回 true（空洞真）。

##### `bool any_fatal() const`

[`L309`](../include/keel/health.h#L309)

一旦有 kFatal，调用方应进入安全状态。

##### `void SetCallback(Callback cb)`

[`L319`](../include/keel/health.h#L319)

状态变化回调。传 nullptr 关闭。

<a id="fn-health-h"></a>
#### 自由函数（1）

##### `const char* HealthStateName(HealthState state)`

[`L70`](../include/keel/health.h#L70)

状态名（日志 / 测试失败信息用）。

<a id="mod-clock-health-h"></a>
### include/keel/clock_health.h

[`include/keel/clock_health.h`](../include/keel/clock_health.h) · 457 行 · 1 枚举 · 3 类 · 14 方法 · 1 函数

> Keel 时钟健康度：把 pal::ClockMonitor 的结论接进健康体系与降级链。

<a id="c-keel-clockhealth"></a>
#### class keel::ClockHealth

**位置**：[`include/keel/clock_health.h:78`](../include/keel/clock_health.h#L78)

时钟健康度：ClockMonitor 的适配器 + Supervisor 触发源。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`enum keel::ClockHealth::State`](#e-keel-clockhealth-state) | [`L81`](../include/keel/clock_health.h#L81) |
| [`struct keel::ClockHealth::Config`](#s-keel-clockhealth-config) | [`L88`](../include/keel/clock_health.h#L88) |
| [`struct keel::ClockHealth::Options`](#s-keel-clockhealth-options) | [`L106`](../include/keel/clock_health.h#L106) |

**方法**

##### `static ClockHealth Create(const Config& config)`

[`L133`](../include/keel/clock_health.h#L133)

创建（默认 Options）。Config/Options 在构造时复制；source/now 的注入
只用于测试。

##### `static ClockHealth Create(const Config& config, const Options& options)`

[`L134`](../include/keel/clock_health.h#L134)

##### `ClockHealth(ClockHealth&&) noexcept`

[`L136`](../include/keel/clock_health.h#L136)

##### `ClockHealth& operator=(ClockHealth&&) noexcept`

[`L137`](../include/keel/clock_health.h#L137)

##### `ClockHealth(const ClockHealth&) = delete`

[`L138`](../include/keel/clock_health.h#L138)

##### `ClockHealth& operator=(const ClockHealth&) = delete`

[`L139`](../include/keel/clock_health.h#L139)

##### `~ClockHealth()`

[`L140`](../include/keel/clock_health.h#L140)

##### `void Tick(uint64_t now_ns)`

[`L148`](../include/keel/clock_health.h#L148)

每个监控周期调用一次；内部按 sample_period_ns 决定是否真正采样。

时间必须单调不减；同一时刻重复调用（或单调轴冻结导致 now 不前进）会
强制采样——否则采样节拍本身会被冻结的单调轴拖死，永远发现不了停摆。
时钟回退（now &lt; 上一拍）不跳过采样：倒退本身就是单调轴异常，必须让
ClockMonitor 看到。

##### `State state() const`

[`L157`](../include/keel/clock_health.h#L157)

当前状态。任意线程可读。

判定顺序：
  1. 从未采样 -&gt; kUncertain（未知不是健康）；
  2. 最近一次采样距今超过 2 个 sample_period -&gt; kUncertain；
  3. 锁存期内 -&gt; kJumped / kStalled；
  4. 否则 -&gt; kOk。

##### `uint64_t last_anomaly_ns() const`

[`L161`](../include/keel/clock_health.h#L161)

最近一次检测到跳变/停摆的单调时刻（纳秒）；从未有过返回 0。
kUncertain 不更新它：那是"没采样"，不是"测到了时钟异常"。

##### `uint64_t anomaly_count() const`

[`L165`](../include/keel/clock_health.h#L165)

检测到异常的**采样次数**（与 ClockMonitor::anomalies 同口径：一个持续
故障会按采样次数累加，不是一个 episode 只记一次）。

##### `uint64_t jump_count() const`

[`L168`](../include/keel/clock_health.h#L168)

其中墙钟跳变的采样次数。

##### `uint64_t stall_count() const`

[`L171`](../include/keel/clock_health.h#L171)

其中单调钟停摆的采样次数。

##### `void ReportTo(Supervisor& supervisor) const`

[`L178`](../include/keel/clock_health.h#L178)

把当前状态汇报给 Supervisor。

- trigger 触发源：kOk 时报健康，其余（含 kUncertain）报不健康。
- stall_trigger（非空时）：只有 kStalled 报不健康，其余报健康。
每次调用都会上报（包括健康），这样恢复也能被 Supervisor 看到。

<a id="e-keel-clockhealth-state"></a>
##### enum keel::ClockHealth::State

**位置**：[`include/keel/clock_health.h:81`](../include/keel/clock_health.h#L81)

状态。顺序不代表严重度（见 Severity），显式写出来是为了让日志稳定。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOk` | 最近一次采样正常，且没有仍在锁存期内的异常 |
| `kJumped` | 墙钟相对单调轴发生跳变（步进，非 slew） |
| `kStalled` | 单调轴停摆/倒退：系统时基坏了 |
| `kUncertain` | 超过 2 个采样周期没有真正采样：监控自己失明 |

<a id="s-keel-clockhealth-config"></a>
##### struct keel::ClockHealth::Config

**位置**：[`include/keel/clock_health.h:88`](../include/keel/clock_health.h#L88)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t sample_period_ns = 10000000` | 两次真正采样之间的最小间隔（默认 10 ms）。Tick 可以更密（例如 1 ms），<br>内部只在到期时读两个时钟。 | [`L92`](../include/keel/clock_health.h#L92) |
| `uint64_t max_jump_ns = 1000000` | 单次采样允许的跳变量：\|Δrealtime - Δmonotonic\| 超过它才算 jump。<br>默认 1 ms：比正常 NTP slew（500 ppm × 10 ms = 5 µs）大 200 倍，比<br>NTP 步进（≥ 100 ms 量级）小两个数量级。 | [`L97`](../include/keel/clock_health.h#L97) |
| `uint64_t stall_threshold_ns = 50000000` | 单调钟停滞累计超过它才算 stalled（默认 50 ms）。 | [`L100`](../include/keel/clock_health.h#L100) |

<a id="s-keel-clockhealth-options"></a>
##### struct keel::ClockHealth::Options

**位置**：[`include/keel/clock_health.h:106`](../include/keel/clock_health.h#L106)

接线与测试参数。与 Config 分开，保证 Config 可以按规格的
`Config{period, jump, stall}` 聚合初始化（C++17 的聚合里多一个字段就会
触发 -Wmissing-field-initializers，而本项目 -Wextra -Werror）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t hold_ns = 1000000000` | 异常锁存时长：最后一次异常后至少保持这么久，避免一次采样就消失的<br>脉冲被 Supervisor 的确认窗口吃掉。0 按一个采样周期处理。 | [`L110`](../include/keel/clock_health.h#L110) |
| `std::string trigger = "clock"` | 聚合触发源名（所有异常都上报）。空按 "clock" 处理。 | [`L114`](../include/keel/clock_health.h#L114) |
| `std::string stall_trigger` | 可选的"单调钟停摆"专用触发源（默认关闭）。设置后，kStalled 时该触发<br>源不健康，其余状态健康；这让 Supervisor 能用不同的规则/级别处理<br>"时基坏了"与"墙钟被拨"。应用必须在规则里声明这个名字，否则<br>Supervisor::Report 会返回 false 并计入 unknown_triggers（不静默成功）。 | [`L120`](../include/keel/clock_health.h#L120) |
| `pal::ClockMonitor::TimeSource source` | 注入式双轴时间源；为空时走 pal::MonotonicNs + pal::RealtimeNs。 | [`L124`](../include/keel/clock_health.h#L124) |
| `std::function<uint64_t()> now` | 注入式单调时间源（用于"多久没采样"的判定）；为空时走<br>pal::MonotonicNs。必须与 Tick(now_ns) 使用同一个基准。 | [`L128`](../include/keel/clock_health.h#L128) |

<a id="fn-clock-health-h"></a>
#### 自由函数（1）

##### `const char* ClockHealthStateName(ClockHealth::State state)`

[`L205`](../include/keel/clock_health.h#L205)

状态名（日志 / 测试失败信息用）。

（另有 19 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-budget-h"></a>
### include/keel/budget.h

[`include/keel/budget.h`](../include/keel/budget.h) · 436 行 · 5 类 · 2 函数

> Keel 资源预算模型（header-only）：一张图要多少共享内存、多少 CPU、装得下吗。

<a id="s-keel-resourcebudget"></a>
#### struct keel::ResourceBudget

**位置**：[`include/keel/budget.h:63`](../include/keel/budget.h#L63)

一张图的资源预算：共享内存按通道拆、CPU 按进程拆。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::ResourceBudget::ChannelCost`](#s-keel-resourcebudget-channelcost) | [`L69`](../include/keel/budget.h#L69) |
| [`struct keel::ResourceBudget::ServiceCost`](#s-keel-resourcebudget-servicecost) | [`L84`](../include/keel/budget.h#L84) |
| [`struct keel::ResourceBudget::ProcessCost`](#s-keel-resourcebudget-processcost) | [`L97`](../include/keel/budget.h#L97) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<ChannelCost> channels` | 按 GraphSpec.channels 的声明顺序（重名只算一次） | [`L76`](../include/keel/budget.h#L76) |
| `std::vector<ServiceCost> services` | 按 GraphSpec.services 的声明顺序（重名只算一次） | [`L92`](../include/keel/budget.h#L92) |
| `uint64_t total_segment_bytes = 0` | — | [`L93`](../include/keel/budget.h#L93) |
| `uint64_t total_payload_bytes = 0` | — | [`L94`](../include/keel/budget.h#L94) |
| `std::vector<ProcessCost> processes` | 按进程在 GraphSpec.components 中首次出现的顺序 | [`L103`](../include/keel/budget.h#L103) |

<a id="s-keel-resourcebudget-channelcost"></a>
##### struct keel::ResourceBudget::ChannelCost

**位置**：[`include/keel/budget.h:69`](../include/keel/budget.h#L69)

单条通道的共享内存占用。

三项的关系是
  `segment_bytes = 头页 + reader_bytes + 槽位标记 + payload_bytes (+对齐)`
因此 `segment_bytes - payload_bytes - reader_bytes` 就是这条通道的固定开销。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L70`](../include/keel/budget.h#L70) |
| `uint64_t segment_bytes = 0` | 段总字节（含头、读者页、槽位） | [`L71`](../include/keel/budget.h#L71) |
| `uint64_t payload_bytes = 0` | 其中载荷部分 | [`L72`](../include/keel/budget.h#L72) |
| `uint64_t reader_bytes = 0` | 其中读者槽位（每读者一页） | [`L73`](../include/keel/budget.h#L73) |

<a id="s-keel-resourcebudget-servicecost"></a>
##### struct keel::ResourceBudget::ServiceCost

**位置**：[`include/keel/budget.h:84`](../include/keel/budget.h#L84)

一条服务的共享内存占用。

服务不是一条通道，而是 max_clients 对：请求段（每个客户端槽位一条，由客户端
建）+ 响应段（每个客户端槽位一条，由服务端建）。所以一条服务占
`2 × max_clients` 条段，全部计入 total_segment_bytes ——漏掉它们就意味着
"预算说装得下、上线建服务段时失败"。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L85`](../include/keel/budget.h#L85) |
| `uint64_t request_segment_bytes = 0` | 单条请求段 | [`L86`](../include/keel/budget.h#L86) |
| `uint64_t response_segment_bytes = 0` | 单条响应段 | [`L87`](../include/keel/budget.h#L87) |
| `uint64_t segment_bytes = 0` | 2 × max_clients 条段的合计 | [`L88`](../include/keel/budget.h#L88) |
| `size_t segments = 0` | 2 × max_clients | [`L89`](../include/keel/budget.h#L89) |

<a id="s-keel-resourcebudget-processcost"></a>
##### struct keel::ResourceBudget::ProcessCost

**位置**：[`include/keel/budget.h:97`](../include/keel/budget.h#L97)

每进程的 CPU 预算。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string process` | — | [`L98`](../include/keel/budget.h#L98) |
| `double utilization = 0.0` | Σ(wcet / period) | [`L99`](../include/keel/budget.h#L99) |
| `size_t component_count = 0` | — | [`L100`](../include/keel/budget.h#L100) |

<a id="s-keel-budgetviolation"></a>
#### struct keel::BudgetViolation

**位置**：[`include/keel/budget.h:347`](../include/keel/budget.h#L347)

一条超限判定。`what` 是维度，`detail` 带具体名字与数字，能直接定位。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string what` | "memory" / "cpu" / "channel" | [`L348`](../include/keel/budget.h#L348) |
| `std::string detail` | — | [`L349`](../include/keel/budget.h#L349) |

<a id="fn-budget-h"></a>
#### 自由函数（2）

##### `ResourceBudget Compute(const deploy::GraphSpec& graph, bool channel_integrity = false)`

[`L228`](../include/keel/budget.h#L228)

按部署图算资源占用。

共享内存：逐条通道调 dp::Ring::RequiredBytes(depth, payload, max_subscribers)，
与 channel.h 建段用的是同一个函数，所以预算不会与实际分配漂移。depth 取
RoundUpPow2(history)（见 budget_detail::RingDepth）。

CPU：每进程 Σ(wcet_us / (period_ms × 1000))，口径与 deployment.h 的
CoreUtilization 一致（不绑核，按“全部压一颗核”保守估计）。period_ms &lt;= 0 的
组件已由 E_INVALID_TIMING 拒绝，不参与求和，避免 inf/NaN 污染结果；负 wcet
同样非法，按 0 计而不是让利用率变成负数。

服务：一条服务占 `2 × max_clients` 条段（每个客户端槽位一对 req/resp），段字节数
走 deploy::Service{Request,Response}SegmentBytes —— 与服务模块 ReqChannel /
RespChannel 建段时同一套布局。总数与 deployment.h 的 E_POOL_TOO_SMALL 是同口径：
同一张图在预算里看到的服务段，就是加载期校验与运行期真建出来的那些段。

只声明不使用的通道也计入（声明即分配，保守口径）；重名通道只计一次——
段名就是通道名（channel.h 的 detail::SegmentName），同一段只有一份分配，
重复计费会让预算虚高（重名本身由 E_DUPLICATE_CHANNEL 拒绝）。

`channel_integrity == true` 时按**所有通道都开启槽位 CRC-32C** 的布局算
（每槽 4 B，见 docs/71-ring-integrity.md）。默认 false 与建段默认一致，所以
不开启的部署算出来的数字与旧版本逐字节相同。

部署图现在有**逐通道**开关（`ChannelSpec::integrity`）：某条通道自己声明了
`kOn` 时，无论本参数是什么都按开启算（布尔或）。本参数的含义因此收窄成
"把没声明的通道也当成开启"——一个 what-if 旋钮，而不是唯一的开关来源。
这样 `E_POOL_TOO_SMALL`（deployment.h，逐通道）与本预算报告的段字节数不会
各说一套。

##### `std::vector<BudgetViolation> Check(const ResourceBudget& budget, uint64_t memory_limit_bytes, double cpu_limit_per_process = 0.9)`

[`L364`](../include/keel/budget.h#L364)

判定是否超限。返回空表示通过。

- `memory`：段总计超过 memory_limit_bytes；detail 给出总计、上限、超出量与
  最大的那条通道。
- `channel`：单条通道的段本身就超过 memory_limit_bytes。总量超限时它指名道姓
  告诉你先砍哪条（段是独立分配的，单条装不下就是单条装不下）。
- `cpu`：任一进程单核利用率超过 cpu_limit_per_process，detail 带进程名、
  利用率与阈值。

memory_limit_bytes == 0 表示“不限制”，跳过内存相关判定（与 deployment.h 里
process_pool_bytes 为 0 即跳过内存池校验同一约定）。cpu_limit_per_process 落在
(0, 1] 之外时回落到 deploy::kDefaultCpuThreshold（90%），与 E_CPU_OVERRUN 同口径。

<a id="mod-deployment-h"></a>
### include/keel/deployment.h

[`include/keel/deployment.h`](../include/keel/deployment.h) · 3471 行 · 6 枚举 · 12 类 · 2 方法 · 35 函数 · 16 常量

> Keel 部署描述与加载期校验（header-only）。

<a id="e-keel-deploy-delivery"></a>
#### enum keel::deploy::Delivery

**位置**：[`include/keel/deployment.h:232`](../include/keel/deployment.h#L232)

投递语义。与数据面的 keel::Delivery 同构；部署层保留独立枚举，避免公开类型
随数据面头文件演进（内存池核算只借用了 dp::Ring 的布局函数）。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kLatest` | 只保留最新一帧；慢读者跳帧 |
| `kQueue` | 不覆盖未消费的槽；写者在满处等待 |
| `kDropOldest` | 写者不阻塞；只丢还没被借用的最旧槽 |

<a id="e-keel-deploy-authmode"></a>
#### enum keel::deploy::AuthMode

**位置**：[`include/keel/deployment.h:248`](../include/keel/deployment.h#L248)

通道帧认证模式（`e2e_auth.h` 的 SipHash-2-4 标签）。

与 `Delivery` 同一个理由保留独立枚举：部署层不 include `e2e_auth.h`（它要能被
装配器、`keel analyze` 与 CI 在只有 `dp::Ring` 布局函数的环境里使用）。
字符串形式就是 YAML / 诊断里的 `none` / `mac32` / `mac64`，由
`ParseAuthMode` 唯一映射。

**部署图只声明模式，不声明密钥**：密钥一旦写进部署图，就会被复制、打印、进
日志、进版本库——那等于公开 SipHash 的 128 位密钥（docs/62 §4 明确禁止）。
密钥由装配层注入，见 `context.h` 的 `AuthKeyring` 与 docs/72 §2 的威胁模型。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kNone` | 不认证：帧与加认证之前逐字节一致（数据面不加 e2e 头、不加 tag） |
| `kMac32` | 4 B 标签（SipHash-2-4 截断到低 32 位）：省 4 B 带宽，抗穷举 2^32 |
| `kMac64` | 8 B 标签（完整 SipHash-2-4）：推荐档 |

<a id="e-keel-deploy-integrity"></a>
#### enum keel::deploy::Integrity

**位置**：[`include/keel/deployment.h:328`](../include/keel/deployment.h#L328)

槽位完整性校验模式（环层 CRC-32C，见 docs/71-ring-integrity.md）。

与 `AuthMode` 同一个理由保留独立枚举：部署层不 include `channel.h`（那是数据面
模块），所以把 `ChannelOptions::integrity` 的两态镜像成部署层的纯数据。字符串
形式就是 YAML / 诊断里的 `off` / `on`，由 `ParseIntegrity` 唯一映射。

**它参与段布局**：打开后段尾多一块 `AlignUp(depth × 4, 64)` 的 CRC-32C 数组，
槽位大小不变（CRC 是独立数组，不是槽位内字段）。因此内存池核算必须按同一个
开关加钱，否则 `E_POOL_TOO_SMALL` 会漏报。关闭时布局与关闭之前逐字节一致。

与 `auth` 正交：`auth` 解决"这一帧是谁发的/有没有被改"，`integrity` 解决
"段里这一槽被动过没有"；两者可以同开（docs/71 §5 讨论了两份 CRC 的重复付费）。

**取值**

| 取值 | 说明 |
| --- | --- |
| `kOff` | 不存 CRC、不校验（默认）：段布局与热路径与关闭之前逐字节一致 |
| `kOn` | 每槽 4 B CRC-32C（段尾独立数组），发布时写、读取/借用时验 |

<a id="s-keel-deploy-typeid"></a>
#### struct keel::deploy::TypeId

**位置**：[`include/keel/deployment.h:376`](../include/keel/deployment.h#L376)

线格式标识：IDL 布局哈希 + 类型尺寸 + 类型名。

部署层刻意不依赖 idl.h（装配器、`keel analyze` 与 CI 共用本文件），所以这里
只保存 `idl::TypeDesc` 的纯数据快照；`context.h` 的 `TypeIdFrom` 负责生成。

为什么不能只比 payload_bytes：两个 24 B 的结构体（例如 ScanFrame 与
ObjectsFrame）尺寸相同、布局完全不同，只比尺寸会把它们当成同一种类型。
idl.h 的 layout_hash 把类型名与每个字段的 (name, offset, size, type) 一起
哈希，改名 / 换序 / 改类型 / 增删字段都会变，且跨编译器、跨平台逐位一致。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t layout_hash = 0` | idl::HashLayout 的结果 | [`L377`](../include/keel/deployment.h#L377) |
| `uint32_t size = 0` | idl::TypeDesc::size（即 sizeof(T)） | [`L378`](../include/keel/deployment.h#L378) |
| `std::string name` | idl::TypeDesc::name，仅用于诊断 | [`L379`](../include/keel/deployment.h#L379) |

**方法**

##### `bool valid() const`

[`L382`](../include/keel/deployment.h#L382)

三项都齐全才算声明了类型；部分填写是错误（E_TYPE_INVALID）。

##### `bool empty() const`

[`L385`](../include/keel/deployment.h#L385)

完全未填写。未声明类型是合法的，表示"这一端不参与类型校验"。

<a id="s-keel-deploy-channelspec"></a>
#### struct keel::deploy::ChannelSpec

**位置**：[`include/keel/deployment.h:389`](../include/keel/deployment.h#L389)

一条通道的部署规格。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L390`](../include/keel/deployment.h#L390) |
| `size_t payload_bytes = 64` | 单条消息的最大尺寸（字节） | [`L391`](../include/keel/deployment.h#L391) |
| `size_t history = 1` | 保留的历史深度；YAML 的 depth 写进这里，history 是别名 | [`L392`](../include/keel/deployment.h#L392) |
| `bool depth_declared = false` | YAML 或调用方显式给过 depth/history | [`L393`](../include/keel/deployment.h#L393) |
| `Delivery delivery = Delivery::kLatest` | — | [`L394`](../include/keel/deployment.h#L394) |
| `size_t subscribers = 1` | 订阅者数量，用于内存池核算 | [`L395`](../include/keel/deployment.h#L395) |
| `bool many = false` | 多发布者声明（**保留字段：声明成 true 就报错**）。<br><br>它曾经是"多发布者需显式声明 many"的放行开关：`Validate` 见到 true 就跳过<br>`E_MULTI_PUBLISHER`。现在**反过来了**——多发布者没有实现，声明它本身就是错误：<br><br>  - `many == true`（哪怕只有一个发布者）→ `E_MANY_UNSUPPORTED`；<br>  - `many == false` 且 ≥ 2 个发布者      → `E_MULTI_PUBLISHER`。<br><br>为什么保留而不是删：数据面是单写者环（docs/15 §3），一个环只有一个写者，<br>两个发布者写同一段既没有互斥、到达顺序也不确定——要支持多写者得付出 RMW 与<br>不确定语义的代价，那是整个数据面性能论证的地基（docs/14 §2、§4.6）。<br>在实现之前，正确做法是**拆成多条通道 + 显式汇聚组件**（`merger.h` 的<br>`Merger`：N 条单写者通道 → 1 条单写者通道）。<br><br>字段不删的两个理由：<br>  1. **诊断质量**：旧 YAML/文本里的 `many:` 若变成"未知键"，用户看到的是<br>     "格式错误"，而不是"多发布者未实现，请拆通道"；<br>  2. **兼容**：`ChannelSpec` 是公开结构体（`keel_cli`、`keel analyze`、CI<br>     与用户配置都在用），删字段会让源码不兼容。<br>因此它现在的语义是"**只接受 false**"：留着是为了给旧配置一条能读到正确诊断<br>的路径，不是因为多发布者还能打开。 | [`L417`](../include/keel/deployment.h#L417) |
| `std::vector<std::string> merge_from` | 多源汇聚：非空时本通道是 Merger 输出，列出的通道是单写者输入。 | [`L419`](../include/keel/deployment.h#L419) |
| `TypeId type` | 线格式标识（可选）。设置后必须与 payload_bytes 一致；建议用<br>context.h 的 SetChannelType(channel, TypeDesc) 一次写入两者。 | [`L423`](../include/keel/deployment.h#L423) |
| `AuthMode auth = AuthMode::kNone` | 帧认证模式（可选，默认 `none`）。设置后**参与段布局**：数据面的槽位是<br>`payload_bytes + 12 + tag`（e2e 头 + 载荷 + 标签），内存池核算按同一个<br>口径加钱（E_POOL_TOO_SMALL 不会低估）。<br><br>三条校验规则（`Validate`）：<br>  - 非法枚举值 → `E_AUTH_MODE_INVALID`；<br>  - `mac32/mac64` 且 `payload_bytes > 65535` → `E_AUTH_PAYLOAD_TOO_LARGE`<br>    （认证帧的 length 字段是 16 位，装不下更大的载荷）；<br>  - `mac32` → `W_AUTH_MAC32_WEAK` 警告（32 位标签的伪造成功率约 2^-32，<br>    对"每秒 10 万帧"的攻击者不是安全裕度，见 docs/72 §7）。<br><br>**密钥不在部署图里**：这里只声明"这条通道要认证"。密钥由<br>`ContextOptions::auth_keys`（`AuthKeyring`）在 Build 期注入；声明了认证却<br>没给密钥是 Build 失败（`E_CONTEXT_AUTH_KEY_MISSING`），不是静默降级。 | [`L439`](../include/keel/deployment.h#L439) |
| `Integrity integrity = Integrity::kOff` | 槽位完整性校验（可选，默认 `off`）。打开后**参与段布局**：段尾多一块<br>`AlignUp(depth × 4, 64)` 的 CRC-32C 数组（槽位大小不变），内存池核算按同一个<br>开关加钱（`E_POOL_TOO_SMALL` 不会低估）。<br><br>校验规则（`Validate`）：<br>  - 非法枚举值 → `E_INTEGRITY_MODE_INVALID`（不会降级成 `off`）。<br><br>与 `auth` 正交、可同开：`auth` 的开销在槽位内，`integrity` 的在段尾。<br>**两端必须一致**：开关记在段头，不一致时 `Subscriber::Open` 直接失败<br>（`channel.h` 的诊断会写出"段头 integrity=on，本端 integrity=off"），<br>绝不降级成"不校验"。为什么默认关、什么时候该开，见 docs/71 §4-§6。 | [`L452`](../include/keel/deployment.h#L452) |
| `uint64_t lease_timeout_ns = 0` | 读者租约（纳秒）。0 = 用 ChannelOptions 的默认值（200 ms）。 | [`L455`](../include/keel/deployment.h#L455) |
| `uint32_t poison_after = 0` | 连续损坏达到这个次数后通道进入 poisoned。0 表示不锁存。 | [`L458`](../include/keel/deployment.h#L458) |
| `bool header = false` | 消息头。默认关，关着的时候槽里的字节与打开之前一致。 | [`L461`](../include/keel/deployment.h#L461) |
| `bool variable = false` | 有上限变长载荷；为 true 时必须 header | [`L462`](../include/keel/deployment.h#L462) |
| `bool notify = false` | — | [`L463`](../include/keel/deployment.h#L463) |
| `bool hugepage = false` | — | [`L464`](../include/keel/deployment.h#L464) |
| `bool encrypt = false` | 载荷加密。默认关。`aead` 与 Loan 互斥；密钥不进 YAML。 | [`L466`](../include/keel/deployment.h#L466) |
| `bool has_qos = false` | 为 true 时装配按 qos 投影投递语义与深度。keep_all 仍用 history 做上限。 | [`L469`](../include/keel/deployment.h#L469) |
| `Qos qos` | — | [`L470`](../include/keel/deployment.h#L470) |

<a id="s-keel-deploy-componentspec"></a>
#### struct keel::deploy::ComponentSpec

**位置**：[`include/keel/deployment.h:474`](../include/keel/deployment.h#L474)

一个组件的部署规格。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L475`](../include/keel/deployment.h#L475) |
| `std::string process` | 所在进程 | [`L476`](../include/keel/deployment.h#L476) |
| `std::vector<std::string> inputs` | 输入通道名 | [`L477`](../include/keel/deployment.h#L477) |
| `std::vector<std::string> outputs` | 输出通道名 | [`L478`](../include/keel/deployment.h#L478) |
| `bool let = false` | 是否 LET（逻辑执行时间）组件 | [`L479`](../include/keel/deployment.h#L479) |
| `double period_ms = 10.0` | 执行周期 | [`L480`](../include/keel/deployment.h#L480) |
| `double wcet_us = 1000.0` | 最坏执行时间估计 | [`L481`](../include/keel/deployment.h#L481) |
| `double jitter_bound_ms = 0.0` | 仅 LET 组件有意义：输入允许的最大抖动 | [`L482`](../include/keel/deployment.h#L482) |
| `std::string discipline` | 执行纪律：空 / immediate / let / tt。空时沿用 `let` 布尔。 | [`L484`](../include/keel/deployment.h#L484) |
| `std::string trigger` | 触发：空 / period / data。`data` 在输入 WaitNotify 后跑一拍。 | [`L486`](../include/keel/deployment.h#L486) |
| `std::map<std::string, Delivery> input_delivery` | 组件对某条输入通道的投递语义要求（通道名 → 期望语义）。<br>只对 inputs 中列出的通道生效；未列出的输入不施加语义约束，<br>因此 E_DELIVERY_MISMATCH 只在声明之间真的冲突时触发。 | [`L491`](../include/keel/deployment.h#L491) |
| `std::map<std::string, TypeId> input_types` | 组件代码期望的输入/输出线格式（通道名 → 类型）。只对 inputs/outputs 中<br>列出的通道生效；声明后加载期会与通道声明的类型逐字段比对<br>（E_TYPE_MISMATCH），因此"代码按 PointCloud 读、通道按 ObjectsFrame 建"<br>不再是运行期才发现的静默错误。 | [`L497`](../include/keel/deployment.h#L497) |
| `std::map<std::string, TypeId> output_types` | — | [`L498`](../include/keel/deployment.h#L498) |
| `std::map<std::string, TypeId> service_request_types` | 组件在该服务上看到的请求/响应线格式（服务名 → 类型）。<br><br>与 input_types/output_types 同构，只是把"通道"换成"服务"：<br>  - 服务端组件声明 handler 的**入参**类型（request）与**出参**类型（response）；<br>  - 客户端组件声明它会发（request）与会收（response）的载荷类型。<br><br>加载期与 ServiceSpec 的 request_type/response_type 逐字段比（layout_hash +<br>size），不一致报 E_SERVICE_TYPE_MISMATCH。这是**唯一**能在加载期发现<br>"两个 32 B 结构体布局不同"的地方：服务声明本身只是一份契约，写错的是<br>组件代码（或另一端用的另一份图），运行期的 type_hash 比对要等到第一次 Call。<br><br>只对该服务的参与方（server 或 clients 中的组件）生效；未参与却在表里声明<br>是 E_SERVICE_TYPE_UNKNOWN（拼错服务名/组件名不会被静默忽略）。 | [`L513`](../include/keel/deployment.h#L513) |
| `std::map<std::string, TypeId> service_response_types` | — | [`L514`](../include/keel/deployment.h#L514) |
| `double latency_ms = 0.0` | LET 逻辑延迟。0 表示等于 period_ms。放在末尾，旧字段偏移不变。 | [`L517`](../include/keel/deployment.h#L517) |

<a id="s-keel-deploy-servicespec"></a>
#### struct keel::deploy::ServiceSpec

**位置**：[`include/keel/deployment.h:572`](../include/keel/deployment.h#L572)

一条服务的部署规格（部署图里的"服务声明"）。

为什么需要它：服务调用的布局参数（服务名、请求/响应槽大小、并发客户端数）不在
GraphSpec 里时，`ServiceOptions` 只能由应用手写，于是
  - `Validate` 看不见服务，服务段不占预算（E_POOL_TOO_SMALL 低估）；
  - `Context::Build` 没有来源，`ctx.Call()` 做不出来；
  - 服务通道不在 `channels` 里，`E_CHANNEL_*` 系列错误码全部够不着。

字段与 `ServiceOptions`（include/keel/service.h）的对应关系：

\| ServiceSpec | ServiceOptions | 说明 |
\|---|---|---|
\| `name` | `name` | 服务名，派生通道名 `svc.<name>.req.<i>` / `.resp.<i>` |
\| `request_bytes` | `request_bytes` | 单次请求最大载荷；0 非法（E_SERVICE_ZERO_SIZE） |
\| `response_bytes` | `response_bytes` | 单次响应最大载荷；0 非法 |
\| `request_type` | `request_type` | 请求线格式（可选）；size 必须等于 request_bytes |
\| `response_type` | `response_type` | 响应线格式（可选）；size 必须等于 response_bytes |
\| `max_clients` | `max_clients` | req/resp 槽位对数；服务模块上限 64 |
\| `timeout_ns` | —— | 见下：调用方默认超时，0 表示"部署图不提供默认值" |
\| `server` / `clients` | —— | 部署层独有：谁建服务端、谁允许调用 |

三个字段的**默认值**是刻意选的"没填就报错"，而不是"没填就猜一个"：
  - `request_bytes` / `response_bytes` 默认 0 → E_SERVICE_ZERO_SIZE。零尺寸槽位
    建不出段（service.h 的 ValidOptions 直接拒绝），默认给 64 只会让"忘了填"
    变成"悄悄用了 64 B、上线截断"。
  - `timeout_ns` 默认 0 → W_SERVICE_TIMEOUT_DEFAULT 警告（见下）。
  - `server` 默认空串 → E_SERVICE_NO_SERVER。用 `std::string` 而不是
    `const char*`/`std::optional<std::string>`：GraphSpec 是会被复制、会被配置
    解析器逐项填写的值对象，裸指针在这里等于要求调用方保证生命周期
    （`spec.server = name.c_str()` 悬垂后 Validate 读到的是垃圾）；而"空串"与
    "未设置"在语义上本来就是同一件事——都没指向任何组件，同一个错误码。

**刻意不暴露**的三个 ServiceOptions 字段：
  - `depth`：服务通道的槽位数不是部署决策（部署层只关心"占多少段"），保留
    ServiceOptions 的默认 8；预算用 kServiceChannelDepth 与之对齐，并由测试钉住。
  - `client_idle_ns`：客户端异常退出后多久能重连是运行期策略，不影响预算与校验。
  - 租约：同上，服务通道的租约由服务模块内部固定（5 s）。

`timeout_ns` 为什么没有"合理默认值"：设计稿要求调用方必须显式声明超时，
0 表示**没声明**——加载期给 W_SERVICE_TIMEOUT_DEFAULT 警告，运行期
`Call()` 若也没收到显式超时就直接拒绝（kCallBadArgument），而不是悄悄拿一个
没人审过的数字当超时。

类型是**可选**的（与 ChannelSpec::type 一致）：空 = 这一端不参与类型校验，
行为与加类型之前逐位一致。声明后有两种强制：
  1. size 必须等于对应的 *_bytes（E_SERVICE_TYPE_SIZE_MISMATCH）——槽位大小就是
     消息大小，两个数分开写迟早不一致（建议用 context.h 的 SetServiceRequestType
     / SetServiceResponseType / SetServiceTypes 一次写入两者）；
  2. 每个参与方都可以用 ComponentSpec::service_request_types /
     service_response_types 声明它在这一端期望的类型，加载期逐字段比对
     （E_SERVICE_TYPE_MISMATCH）；参与方不声明只给 W_SERVICE_TYPE_UNCHECKED
     警告（允许按原始字节收发，但"没报错"不等于"类型对得上"）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 服务名 | [`L573`](../include/keel/deployment.h#L573) |
| `std::string server` | 提供者组件名；空 = 没声明（E_SERVICE_NO_SERVER） | [`L574`](../include/keel/deployment.h#L574) |
| `std::vector<std::string> clients` | 消费者组件名（允许重复，按去重后的个数算槽位） | [`L575`](../include/keel/deployment.h#L575) |
| `size_t request_bytes = 0` | 单次请求最大载荷 | [`L576`](../include/keel/deployment.h#L576) |
| `size_t response_bytes = 0` | 单次响应最大载荷 | [`L577`](../include/keel/deployment.h#L577) |
| `size_t max_clients = 1` | 同时可用的客户端数，即 req/resp 槽位对数 | [`L578`](../include/keel/deployment.h#L578) |
| `uint64_t timeout_ns = 0` | 0 = 必须由调用方显式给（设计稿要求） | [`L579`](../include/keel/deployment.h#L579) |
| `TypeId request_type` | 请求/响应线格式（可选）。与 ChannelSpec::type 是同一个 TypeId 结构。<br>空 = 不校验；设置后三项必须齐全且 size 与 *_bytes 一致。 | [`L583`](../include/keel/deployment.h#L583) |
| `TypeId response_type` | — | [`L584`](../include/keel/deployment.h#L584) |
| `uint32_t method_id = 0` | SOME/IP 映射。0 = 没声明。二进制配置会把这两个数和 timeout_ns 一起带走。 | [`L587`](../include/keel/deployment.h#L587) |
| `uint32_t event_id = 0` | — | [`L588`](../include/keel/deployment.h#L588) |

<a id="e-keel-deploy-schedulepolicy"></a>
#### enum keel::deploy::SchedulePolicy

**位置**：[`include/keel/deployment.h:633`](../include/keel/deployment.h#L633)

调度策略。对应 Linux 的调度类：

  kOther → SCHED_OTHER（CFS，普通分时，任何用户可用）
  kFifo  → SCHED_FIFO （实时、先到先服务、不降级；需 CAP_SYS_NICE）
  kRr    → SCHED_RR   （实时、同优先级时间片轮转；需 CAP_SYS_NICE）
  kDeadline → SCHED_DEADLINE（CBS 带宽：runtime/period，隐式 deadline = period；
             需 CAP_SYS_NICE）。它没有 sched_priority，带宽由
             deadline_runtime_ns / deadline_period_ns 两个字段描述。

`ExecutorSpec::policy` 用字符串保存（YAML 直接落文本，也便于诊断原样回显），
但这个枚举是**装配侧**的落点：字符串比较散落在各处时，"fifo" 与 "FIFO" 迟早
变成两种行为。`ParsePolicy` 是唯一的字符串 → 枚举入口。

**取值**：`kOther`、`kFifo`、`kRr`、`kDeadline`

<a id="s-keel-deploy-executorspec"></a>
#### struct keel::deploy::ExecutorSpec

**位置**：[`include/keel/deployment.h:776`](../include/keel/deployment.h#L776)

一个执行器的部署规格。

字段语义：

\| 字段 | 含义 | 校验层 |
\|---|---|---|
\| `name` | 执行器名，`component_executor` 用它引用 | 静态（非空 + 不重名） |
\| `type` | `thread` / `isolated` / `pool`（见下） | 静态 |
\| `cores` | 期望绑定的核号；空 = 不绑核 | 静态（静态上界/重复/冲突）+ Build（核数） |
\| `policy` | `other` / `fifo` / `rr` | 静态 |
\| `priority` | `sched_priority`：fifo/rr 取 1..99，other 必须 0 | 静态 |
\| `deadline_runtime_ns` / `deadline_period_ns` | `policy: deadline` 的带宽声明（纳秒，隐式
deadline = period） | 静态（自洽）+ Build（宿主 period 上下限、单核带宽和） | | `stack_kb` |
线程栈 KiB；0 = 用平台默认 | 静态（区间） | | `nice` | `-20..19`；0 = 不改；**只对 `other`
有效** | 静态（区间 + 与 policy 的相容性） |

三种 `type` 的语义差别（不是同义词，选错了会在校验里被指出来）：

  `thread`   —— 一组普通线程，最多绑 1 个核。广义默认值。
  `isolated` —— **独占** 1 个核。必须恰好 1 个核（E_EXECUTOR_CORES），且该核
                不允许被任何其它执行器绑定（E_EXECUTOR_CORE_CONFLICT）——
                "隔离"的全部价值就在于没有别人抢这颗核。
  `pool`     —— 多条线程共享一组核。核集合可以任意大；Scheduler 是"每组件一条
                线程"（没有真正的线程池），装配时按组件声明顺序**轮转**绑核，
                让这些线程摊开在池的核集合上（见 BuildExecutorPlan）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L777`](../include/keel/deployment.h#L777) |
| `std::string type = "thread"` | thread \| isolated \| pool | [`L778`](../include/keel/deployment.h#L778) |
| `std::vector<int> cores` | 空 = 不绑核 | [`L779`](../include/keel/deployment.h#L779) |
| `std::string policy = "other"` | other \| fifo \| rr \| deadline | [`L780`](../include/keel/deployment.h#L780) |
| `int priority = 0` | sched_priority（仅 fifo/rr 有意义） | [`L781`](../include/keel/deployment.h#L781) |
| `size_t stack_kb = 0` | 0 = 平台默认（核算时按 kDefaultThreadStackKb） | [`L782`](../include/keel/deployment.h#L782) |
| `int nice = 0` | -20..19；0 = 不改。只有 policy=other（SCHED_OTHER）能设：实时类不看 nice，<br>同时给两者是矛盾配置（E_EXECUTOR_NICE_CONFLICT）。 | [`L785`](../include/keel/deployment.h#L785) |
| `uint64_t deadline_runtime_ns = 0` | SCHED_DEADLINE 的带宽声明（纳秒，**隐式 deadline = period**）。<br><br>只在 `policy: deadline` 时生效，此时两者都必须 &gt; 0 且<br>`kMinDeadlineRuntimeNs <= runtime <= period`（E_EXECUTOR_DEADLINE）。<br>其它 policy 给了这两个字段是**矛盾配置**（E_EXECUTOR_DEADLINE_CONFLICT），<br>与「fifo + 非零 nice」同一条约定：写了就必须生效，不能静默丢弃。<br><br>为什么用纳秒而不是 µs/ms：DL 的 period 允许细到 100 µs（内核下限<br>`sched_deadline_period_min_us`），而 runtime 的下界是 1024 ns；用浮点的<br>µs 表示会在 `0.2 µs` 这类值上引入舍入，纳秒是内核自己的单位，也便于与<br>`ScheduleConfig::deadline_*_ns` 逐位对齐。 | [`L798`](../include/keel/deployment.h#L798) |
| `uint64_t deadline_period_ns = 0` | — | [`L799`](../include/keel/deployment.h#L799) |
| `std::string overrun_policy = "count"` | 超期策略：count / report / abort。默认 count，与 Scheduler 默认一致。 | [`L802`](../include/keel/deployment.h#L802) |
| `std::string poll_mode` | 等待策略：空 / adaptive / block / spin。pool 禁止 spin。 | [`L805`](../include/keel/deployment.h#L805) |

<a id="s-keel-deploy-graphspec"></a>
#### struct keel::deploy::GraphSpec

**位置**：[`include/keel/deployment.h:809`](../include/keel/deployment.h#L809)

整张逻辑图的部署描述。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::deploy::GraphSpec::WatchdogSpec`](#s-keel-deploy-graphspec-watchdogspec) | [`L839`](../include/keel/deployment.h#L839) |
| [`enum keel::deploy::GraphSpec::TransportKind`](#e-keel-deploy-graphspec-transportkind) | [`L847`](../include/keel/deployment.h#L847) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<ChannelSpec> channels` | — | [`L810`](../include/keel/deployment.h#L810) |
| `std::vector<ComponentSpec> components` | — | [`L811`](../include/keel/deployment.h#L811) |
| `std::vector<ServiceSpec> services` | 服务声明。服务占用的通道**不**出现在 channels 里：它们是服务模块按<br>`svc.<name>.req.<i>` / `.resp.<i>` 自己派生的，布局由 ServiceSpec 决定；<br>预算（budget.h）与内存池校验（E_POOL_TOO_SMALL）都按这批派生段算账。 | [`L815`](../include/keel/deployment.h#L815) |
| `double cpu_threshold = kDefaultCpuThreshold` | 单核利用率阈值；取 (0, 1] 之外的值时回落到 kDefaultCpuThreshold。 | [`L818`](../include/keel/deployment.h#L818) |
| `std::map<std::string, size_t> process_pool_bytes` | 各进程声明的内存池字节数；未声明（或声明 0）的进程跳过内存池校验，<br>避免对「纯进程内 arena」部署误报。 | [`L822`](../include/keel/deployment.h#L822) |
| `std::vector<ExecutorSpec> executors` | 执行器声明（绑核 / 调度策略 / 优先级 / 线程栈）。<br><br>空 = 这张图不描述任何绑核意图：所有组件按 `ScheduleConfig` 的默认值跑<br>（不绑核、SCHED_OTHER）。空不是错误——进程内单线程部署本来就够用。 | [`L828`](../include/keel/deployment.h#L828) |
| `std::map<std::string, std::string> component_executor` | 组件 → 执行器名。没有列在这里的组件走默认调度（不绑核、SCHED_OTHER）。<br><br>为什么是"组件 → 执行器"而不是执行器里列组件：组件是图的骨架（`components`<br>已经在那里），执行器是附加属性；反过来写会让"组件属于哪个执行器"散落在<br>多份列表里，删一个组件要同时改两处。用 map 还有一个好处：一个组件最多<br>命中一个执行器，重复声明在结构上就表达不出来（YAML 的重复键另有报错）。 | [`L836`](../include/keel/deployment.h#L836) |
| `WatchdogSpec watchdog` | — | [`L844`](../include/keel/deployment.h#L844) |
| `TransportKind transport = TransportKind::kShm` | — | [`L848`](../include/keel/deployment.h#L848) |
| `std::string udp_bind = "127.0.0.1:0"` | — | [`L849`](../include/keel/deployment.h#L849) |
| `std::string udp_peer` | — | [`L850`](../include/keel/deployment.h#L850) |
| `std::string time_base` | LET 时钟。steady、tai 或 sim。空与 steady 相同。 | [`L852`](../include/keel/deployment.h#L852) |
| `bool udp_aead = false` | UDP 可选 AEAD。本机 SHM 默认关。跨机剖面默认开；打开后校验失败丢弃，不回退明文。 | [`L855`](../include/keel/deployment.h#L855) |
| `bool udp_aead_declared = false` | YAML 是否显式写过 udp_aead。未写时跨机剖面默认打开。 | [`L857`](../include/keel/deployment.h#L857) |
| `std::vector<std::string> udp_peers` | 跨机静态 peer 之外的显式 peer 表。不做 mDNS。 | [`L860`](../include/keel/deployment.h#L860) |
| `bool rtps_gateway = false` | RTPS 网关。部署开关；环境变量 KEEL_RTPS_GATEWAY=1 仍可打开。 | [`L863`](../include/keel/deployment.h#L863) |
| `uint64_t chain_deadline_ns = 0` | 链级截止期。0 = 不检查。设置后相关通道必须开 header。 | [`L866`](../include/keel/deployment.h#L866) |
| `int supervise_restarts = 0` | keel-run --supervise 时，单个部署进程退出后的重启次数。默认 0：不重启。 | [`L869`](../include/keel/deployment.h#L869) |

<a id="s-keel-deploy-graphspec-watchdogspec"></a>
##### struct keel::deploy::GraphSpec::WatchdogSpec

**位置**：[`include/keel/deployment.h:839`](../include/keel/deployment.h#L839)

看门狗。enabled 为 false 时运行时不建 Watchdog（与 health_timeout_ns == 0 相同）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool enabled = false` | — | [`L840`](../include/keel/deployment.h#L840) |
| `uint64_t timeout_ns = 0` | — | [`L841`](../include/keel/deployment.h#L841) |
| `uint32_t fatal_after = 3` | — | [`L842`](../include/keel/deployment.h#L842) |

<a id="e-keel-deploy-graphspec-transportkind"></a>
##### enum keel::deploy::GraphSpec::TransportKind

**位置**：[`include/keel/deployment.h:847`](../include/keel/deployment.h#L847)

跨机字节传输。shm 是今天的路径；udp 由桥进程搬运，不进 Step()。

**取值**：`kShm`、`kUdp`、`kQuic`、`kRdma`

<a id="s-keel-deploy-diagnostic"></a>
#### struct keel::deploy::Diagnostic

**位置**：[`include/keel/deployment.h:873`](../include/keel/deployment.h#L873)

一条诊断。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`enum keel::deploy::Diagnostic::Level`](#e-keel-deploy-diagnostic-level) | [`L874`](../include/keel/deployment.h#L874) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Level level = Level::kError` | — | [`L876`](../include/keel/deployment.h#L876) |
| `std::string code` | 稳定错误码，如 "E_MULTI_PUBLISHER" | [`L877`](../include/keel/deployment.h#L877) |
| `std::string message` | 人类可读，含具体通道名/组件名 | [`L878`](../include/keel/deployment.h#L878) |

<a id="e-keel-deploy-diagnostic-level"></a>
##### enum keel::deploy::Diagnostic::Level

**位置**：[`include/keel/deployment.h:874`](../include/keel/deployment.h#L874)

**取值**：`kError`、`kWarning`

<a id="s-keel-deploy-executorhost"></a>
#### struct keel::deploy::ExecutorHost

**位置**：[`include/keel/deployment.h:923`](../include/keel/deployment.h#L923)

Build 期才知道的宿主事实。由调用方填充（`include/keel/executor_plan.h` 的
`QueryExecutorHost()` 用 `hardware_concurrency` + `geteuid` 填），本文件**不**
探测任何运行期信息——这样 `Validate`/`ValidateExecutors` 在 CI 上仍然是纯函数。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t core_count = 0` | 宿主逻辑核数。0 = 未知：跳过核号上界校验。<br><br>为什么"未知"是跳过而不是报错：`hardware_concurrency()` 在受限容器里、<br>或在拿不到 cpuset 的平台上确实可能返回 0。因为探测失败就拒绝一整张图，<br>比放过一个越界核号更糟——后者在 `sched_setaffinity` 时会失败并降级成<br>"没绑上"（scheduler.h 的既有语义），而前者让部署直接起不来。 | [`L930`](../include/keel/deployment.h#L930) |
| `bool privileged = false` | 当前进程能否设置 SCHED_FIFO / SCHED_RR / SCHED_DEADLINE（通常等价于<br>euid == 0 或有 CAP_SYS_NICE）。false 时请求它们只产生<br>W_EXECUTOR_FIFO_UNPRIVILEGED 警告，**不是**错误。<br><br>为什么不是错误：实时策略是"尽力而为"的部署意图（与 pal/rt.h 的<br>"失败不致命"同一约定）。非 root 的开发机上同一份图必须能跑起来，<br>只是达不到实时性——把这件事变成启动失败，等于要求开发者用 root 跑测试。 | [`L939`](../include/keel/deployment.h#L939) |
| `uint64_t deadline_period_min_ns = 0` | 宿主内核允许的 DL period 区间（纳秒），读自<br>`/proc/sys/kernel/sched_deadline_period_{min,max}_us`（默认 100 µs .. 4 s）。<br>0 = 未知（读不到）→ 跳过区间校验。<br><br>为什么要问宿主：这两个是**可调**的 sysctl（root 可以改），写死在 Validate<br>里既会让「调过 sysctl 的机器」被误拒，也会让「没调过的机器」放过必然<br>EINVAL 的图。与 core_count 同一条分层原则：能离线判的进 Validate，要问<br>宿主机的进 BuildExecutorPlan。 | [`L949`](../include/keel/deployment.h#L949) |
| `uint64_t deadline_period_max_ns = 0` | — | [`L950`](../include/keel/deployment.h#L950) |

<a id="s-keel-deploy-schedulebinding"></a>
#### struct keel::deploy::ScheduleBinding

**位置**：[`include/keel/deployment.h:973`](../include/keel/deployment.h#L973)

一个组件最终的调度绑定（Build 期的产物，纯数据，不依赖 scheduler.h）。

与 `keel::ScheduleConfig`（include/keel/scheduler.h）的字段对应关系：

\| ScheduleBinding | ScheduleConfig | 说明 |
\|---|---|---|
\| `component` | `name` | 组件名即统计名 |
\| `rate_hz` | `rate_hz` | `1000 / period_ms`（组件周期就是线程节拍） |
\| `core` | `core` | -1 = 不绑核 |
\| `policy` | `policy` | other / fifo / rr / deadline 一一对应（`deploy::SchedulePolicy`
→ `keel::SchedPolicy`） | | `priority` | `priority` | other/deadline 一律 0；fifo/rr 取
执行器的 priority | | `nice` | `nice` | 只有 SCHED_OTHER 有效；实时类 + 非零 nice 由
Validate 拒绝 | | `deadline_runtime_ns` / `deadline_period_ns` | 同名 | 只在
policy=deadline 时非零；DL 是**唯一**运行期落地的一项（sched_setattr） | | `stack_kb` |
`stack_kb` | 写进 pthread_attr_t（必须在 pthread_create 之前） | | `wcet_us` | `budget_ns`
\| ×1000；0 = 不限制（wcet 未知时不假装有预算） |

`policy` / `nice` / `stack_kb` 以前是"`ScheduleConfig` 装不下"的三项，现在
全部有落点（见 executor_plan.h 的映射表与 docs/66-sched-attrs.md）：
策略如实映射、栈走创建期 pthread_attr_t、nice 在线程入口 setpriority。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string component` | 组件名 | [`L974`](../include/keel/deployment.h#L974) |
| `std::string executor` | 命中的执行器名；空 = 该组件没有映射到执行器 | [`L975`](../include/keel/deployment.h#L975) |
| `size_t executor_index = 0` | 在 graph.executors 里的下标（executor 为空时无意义） | [`L976`](../include/keel/deployment.h#L976) |
| `SchedulePolicy policy = SchedulePolicy::kOther` | — | [`L977`](../include/keel/deployment.h#L977) |
| `int core = -1` | -1 = 不绑核 | [`L978`](../include/keel/deployment.h#L978) |
| `int priority = 0` | — | [`L979`](../include/keel/deployment.h#L979) |
| `uint64_t deadline_runtime_ns = 0` | 只在 policy == kDeadline 时非零 | [`L980`](../include/keel/deployment.h#L980) |
| `uint64_t deadline_period_ns = 0` | — | [`L981`](../include/keel/deployment.h#L981) |
| `int nice = 0` | — | [`L982`](../include/keel/deployment.h#L982) |
| `size_t stack_kb = 0` | — | [`L983`](../include/keel/deployment.h#L983) |
| `double rate_hz = 1000.0` | — | [`L984`](../include/keel/deployment.h#L984) |
| `double wcet_us = 0.0` | — | [`L985`](../include/keel/deployment.h#L985) |
| `std::string overrun_policy = "count"` | — | [`L986`](../include/keel/deployment.h#L986) |
| `std::string poll_mode` | — | [`L987`](../include/keel/deployment.h#L987) |
| `uint64_t slot_offset_ns = 0` | — | [`L988`](../include/keel/deployment.h#L988) |

<a id="s-keel-deploy-executorplan"></a>
#### struct keel::deploy::ExecutorPlan

**位置**：[`include/keel/deployment.h:992`](../include/keel/deployment.h#L992)

BuildExecutorPlan 的返回值。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<ScheduleBinding> bindings` | 每个组件一条，**与 graph.components 一一对应、同序**——下标相同即可<br>直接配给 `Scheduler::SetComponent(index, ...)`。 | [`L995`](../include/keel/deployment.h#L995) |
| `std::vector<Diagnostic> diagnostics` | Build 期诊断（E_EXECUTOR_CORE_OUT_OF_RANGE / W_EXECUTOR_FIFO_UNPRIVILEGED）。<br>与 `Validate` 的诊断同构，调用方用同一个 `HasError` 判是否拒绝启动。 | [`L999`](../include/keel/deployment.h#L999) |

<a id="s-keel-deploy-servicechannelmatch"></a>
#### struct keel::deploy::ServiceChannelMatch

**位置**：[`include/keel/deployment.h:1307`](../include/keel/deployment.h#L1307)

普通通道名与服务派生通道的撞名结果（供诊断指名道姓地报"第几号、哪个方向"）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool matched = false` | — | [`L1308`](../include/keel/deployment.h#L1308) |
| `const char* kind = "req"` | "req" / "resp" | [`L1309`](../include/keel/deployment.h#L1309) |
| `size_t slot = 0` | — | [`L1310`](../include/keel/deployment.h#L1310) |

<a id="fn-deployment-h"></a>
#### 自由函数（35）

##### `const char* AuthModeName(AuthMode mode)`

[`L255`](../include/keel/deployment.h#L255)

认证模式的稳定文本形式，与 YAML 里写的词完全一致。

##### `bool IsValidAuthMode(AuthMode mode)`

[`L268`](../include/keel/deployment.h#L268)

认证模式是否合法（防止有人 `static_cast<AuthMode>(7)`）。

##### `bool ParseAuthMode(const std::string& text, AuthMode* out)`

[`L274`](../include/keel/deployment.h#L274)

字符串 -&gt; 认证模式。未知文本返回 false 并**保持 *out 不变**：调用方已经报过
`E_AUTH_MODE_INVALID`，这里不能悄悄改写成 kNone 把错误藏起来（那等于降级）。

##### `size_t AuthFrameOverhead(AuthMode mode)`

[`L298`](../include/keel/deployment.h#L298)

认证帧在环槽位里额外占用的字节：e2e 头 12 B + tag。kNone 恰好为 0。

这是 `channel.h` 的 `detail::AuthFrameOverhead` 在部署层的**同口径**副本：
部署层要独立算内存池（E_POOL_TOO_SMALL），不能反过来 include 数据面头文件。
`tests/channel_auth_test.cc` 用 static_assert 把两份钉在同一个值上。

##### `const char* IntegrityName(Integrity mode)`

[`L334`](../include/keel/deployment.h#L334)

完整性开关的稳定文本形式，与 YAML 里写的词完全一致。

##### `bool IsValidIntegrity(Integrity mode)`

[`L345`](../include/keel/deployment.h#L345)

开关是否合法（防止有人 `static_cast<Integrity>(7)`）。

##### `bool ParseIntegrity(const std::string& text, Integrity* out)`

[`L352`](../include/keel/deployment.h#L352)

字符串 -&gt; 完整性开关。与 `ParseAuthMode` 同一约定：未知文本返回 false 并
**保持 *out 不变**（调用方已经报过 `E_INTEGRITY_MODE_INVALID`），绝不悄悄
当成 `kOff`——那等于把"以为开了校验"的图降级成不校验。

##### `const char* PolicyName(SchedulePolicy policy)`

[`L641`](../include/keel/deployment.h#L641)

策略的稳定文本形式，与 YAML 里写的词完全一致。

##### `bool ParsePolicy(const std::string& text, SchedulePolicy* out)`

[`L657`](../include/keel/deployment.h#L657)

字符串 → 策略。未知文本返回 false 并保持 *out 不变（调用方已经报过
E_EXECUTOR_POLICY，这里不能再改写成 other 把错误藏起来）。

##### `bool IsRealtimePolicy(const std::string& policy)`

[`L681`](../include/keel/deployment.h#L681)

是否是实时策略（需要 CAP_SYS_NICE，且会抢占普通线程）。

deadline 也算：它同样抢占 CFS，同样不看 nice。区别是**权限入口更窄**——DL 只
认 CAP_SYS_NICE，`RLIMIT_RTPRIO` 对它无效（那是 fifo/rr 的后门）。

##### `bool IsValidExecutorType(const std::string& type)`

[`L687`](../include/keel/deployment.h#L687)

`ExecutorSpec::type` 的合法取值。YAML 层与 `Validate` 共用这一份：两处各写一遍
字符串，加第四种类型时必然有一处忘记更新，然后"解析器接受、校验拒绝"。

##### `bool IsValidSchedulePolicy(const std::string& policy)`

[`L692`](../include/keel/deployment.h#L692)

`ExecutorSpec::policy` 的合法取值，同上。

##### `bool IsValidOverrunPolicy(const std::string& policy)`

[`L696`](../include/keel/deployment.h#L696)

##### `bool IsValidDiscipline(const std::string& discipline)`

[`L700`](../include/keel/deployment.h#L700)

##### `bool IsValidPollMode(const std::string& mode)`

[`L705`](../include/keel/deployment.h#L705)

##### `bool ComponentIsLet(const ComponentSpec& component)`

[`L709`](../include/keel/deployment.h#L709)

##### `bool ComponentIsTt(const ComponentSpec& component)`

[`L713`](../include/keel/deployment.h#L713)

##### `bool HasError(const std::vector<Diagnostic>& diagnostics)`

[`L882`](../include/keel/deployment.h#L882)

是否包含 error 级诊断；为真时调用方**必须拒绝启动**。

##### `std::string Format(const std::vector<Diagnostic>& diagnostics)`

[`L885`](../include/keel/deployment.h#L885)

诊断的稳定文本形式，一行一条，供 CLI / 日志打印。

##### `size_t LetDepthMin(double jitter_bound_ms, double source_period_ms)`

[`L892`](../include/keel/deployment.h#L892)

LET 输入所需的最小历史深度：

    depth_min = ceil(jitter_bound_ms / source_period_ms) + 1

返回 0 表示参数非法（source_period_ms &lt;= 0、jitter 为负或 NaN），无法推导。

##### `size_t RoundUpPow2(size_t value)`

[`L896`](../include/keel/deployment.h#L896)

向上取整到不小于 value 的最小 2 的幂（数据面的环要求 slot_count 是 2 的幂）。
value == 0 返回 1；value 超过 size_t 可表示的最大 2 的幂时返回 0（无法表示）。

##### `double CoreUtilization(const GraphSpec& graph, const std::string& process)`

[`L903`](../include/keel/deployment.h#L903)

单个进程的单核利用率：Σ(wcet_us / (period_ms × 1000))。

GraphSpec 不含核绑定（那是 deployment 侧信息），因此这是「把进程内所有组件压在
一颗核上」的保守口径。period_ms &lt;= 0 的组件已由 E_INVALID_TIMING 拒绝，不参与
求和，避免 inf/NaN 污染结果；未知进程返回 0.0。

##### `std::vector<Diagnostic> Validate(const GraphSpec& graph)`

[`L906`](../include/keel/deployment.h#L906)

校验整张图。返回空表示通过；error 级存在时必须拒绝启动。

##### `std::vector<Diagnostic> ValidateExecutors(const GraphSpec& graph, const std::vector<ExecutorSpec>& executors)`

[`L917`](../include/keel/deployment.h#L917)

只校验一层执行器声明（`executors` + `graph.component_executor`）。

抽成独立函数有两个用处：
  1. `Validate(graph)` 内部调它一次（用 `graph.executors`）；
  2. YAML 层的 `profiles` 有一套**没被选中**的执行器集合，也需要在解析期校验
     （写错的 profile 不该等到切过去才发现）。传进来即可，不必构造假的 GraphSpec。

注意它只做层 1（静态）校验：核号是否存在、有没有权限设 FIFO 都是 Build 期的事，
见文件头的"校验分两层"。

##### `ExecutorPlan BuildExecutorPlan(const GraphSpec& graph, const ExecutorHost& host)`

[`L1016`](../include/keel/deployment.h#L1016)

把执行器声明落成"每组件一条绑定"，并做 Build 期校验（需要宿主信息）。

选核规则：
  - `cores` 为空 → `core = -1`（不绑核）；
  - `isolated` / `thread` → 取 `cores.front()`（这两类已被校验为最多 1 个核）；
  - `pool` → 按组件在该执行器内的声明序号**轮转**取核：第 n 条线程取
    `cores[n % cores.size()]`。

`pool` 为什么是轮转而不是"全部不绑"或"全部绑第一个核"：Scheduler 是
"每组件一条线程"，没有真正的线程池，所以"共享一组核"只能靠**每线程绑一个
不同的核**来近似——这正是池想达到的效果（把负载摊开）。绑第一个核会把池退化成
单核（比不绑核还糟，因为内核失去了迁移的自由），全部不绑又让 cores 声明变成
装饰。轮转是唯一既尊重声明、又不假装有线程池的映射，且是确定性的
（同样的图 → 同样的核），便于复现。

##### `std::map<std::string, size_t> ExecutorThreadCounts(const GraphSpec& graph)`

[`L1022`](../include/keel/deployment.h#L1022)

每个执行器上的线程数（键是执行器名）。

口径：Scheduler 每个组件一条线程，因此线程数 = 引用该执行器的组件数；
`pool` 也一样（Scheduler 没有线程池）。没有任何组件引用的执行器计 0。

##### `size_t ExecutorStackBytes(const GraphSpec& graph, size_t default_stack_kb = kDefaultThreadStackKb)`

[`L1035`](../include/keel/deployment.h#L1035)

线程栈总量：Σ(每个执行器 stack_kb × 该执行器上的线程数)，单位 KiB。

`stack_kb == 0` 按 default_stack_kb（glibc 默认 8 MiB）参与核算：
"没声明栈大小"不等于"不占地址空间"，核算时假装是 0 会让栈这一项永远显得免费。

**决策：这笔账不进内存池预算（E_POOL_TOO_SMALL / process_pool_bytes）。**
理由见文件末尾 `ExecutorStackBytes` 的实现处与 docs/59-deploy-cores.md §6：
池是 `/dev/shm` 段（跨进程、tmpfs、受 RLIMIT_MEMLOCK/配额约束），线程栈是
进程私有地址空间（虚拟保留、按需提交、受 RLIMIT_STACK/RLIMIT_AS 约束），
两者混在一起会让 `E_POOL_TOO_SMALL` 指向错误的对象。这里只负责**算得出来**，
由 CI / doctor 决定阈值。

##### `size_t EffectiveReaders(const ChannelSpec& channel)`

[`L1182`](../include/keel/deployment.h#L1182)

通道的读者上限口径：subscribers == 0 视为 1（建不出 0 读者的段）。
内存池核算、`budget.h` 与 `Context` 装配共用这一条，避免三处各写一遍。

##### `std::string NormalizedShmName(const std::string& name)`

[`L1266`](../include/keel/deployment.h#L1266)

PAL 对共享内存名的规范化，照抄 src/pal/shm_posix.cc 的 Sanitize 主体：
去掉前导 '/'、内部 '/' 换成 '.'。服务通道与普通通道共用同一个 `/dev/shm`
命名空间，因此"会不会撞名"必须按**规范化后**的名字判断：
`svc/pose/req/0` 与 `svc.pose.req.0` 落到同一个段 `keel.ch.svc.pose.req.0`。

##### `std::string ServiceChannelName(const std::string& service, const char* kind, size_t slot)`

[`L1283`](../include/keel/deployment.h#L1283)

服务派生出的通道名，与 service.h 的 ReqChannel / RespChannel **逐字一致**：
`svc.<服务名>.req.<槽位>` / `svc.<服务名>.resp.<槽位>`。测试用
`service_detail::ReqChannel(...).name` 钉住这一条（预算按名字算段，名字错一位
预算就整体漂移）。

##### `size_t ServiceChannelSegmentBytes(size_t payload_bytes)`

[`L1291`](../include/keel/deployment.h#L1291)

一条服务通道的段字节数：与服务模块建段的参数同口径
（service_detail::ReqChannel/RespChannel：depth 个槽位、每槽 32 B 头 + 载荷、
max_subscribers = 1）。深度不存在"向上取整"的问题——服务模块直接要求 2 的幂，
默认 8 就是 2 的幂。

##### `size_t ServiceRequestSegmentBytes(const ServiceSpec& service)`

[`L1297`](../include/keel/deployment.h#L1297)

服务请求方向的一条段（每个客户端槽位一条）。

##### `size_t ServiceResponseSegmentBytes(const ServiceSpec& service)`

[`L1302`](../include/keel/deployment.h#L1302)

服务响应方向的一条段（每个客户端槽位一条，由服务端建）。

##### `ServiceChannelMatch MatchServiceChannel(const std::string& channel_name, const ServiceSpec& service)`

[`L1319`](../include/keel/deployment.h#L1319)

判断通道名是否正好是某条服务在槽位 [0, max_clients) 上的 req/resp 通道名。

为什么是"派生名"而不是"服务名 == 通道名"：`keel.ch.<channel>` 与
`keel.ch.svc.<service>.req.<i>` 是两个不同的段名，服务名本身**永远不会**与通道名
撞；真正会撞的是"把服务通道名当普通通道声明"。`wake.<i>` 是命名信号量
（/dev/shm/sem.keel.sem.*），与段名不共用一个前缀，撞不上，故不参与本判定。

##### `size_t ExecutorStackBytes(const GraphSpec& graph, size_t default_stack_kb)`

[`L1903`](../include/keel/deployment.h#L1903)

<a id="const-deployment-h"></a>
#### 常量（16）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr double kDefaultCpuThreshold = 0.9` | 单核利用率阈值默认值：90%（docs/01-architecture.md §5.3）。 | [`L228`](../include/keel/deployment.h#L228) |
| `constexpr size_t kAuthMaxPayloadBytes = 0xFFFF` | 认证帧的 16 位长度字段能表示的最大载荷（`e2e::kMaxPayloadSize`）。<br><br>部署层不 include e2e.h，所以这里写常量；`tests/channel_auth_test.cc` 用<br>static_assert 与 `keel::e2e::kMaxPayloadSize` 对齐。 | [`L314`](../include/keel/deployment.h#L314) |
| `constexpr size_t kMinExecutorStackKb = 16` | 线程栈的下界：Linux 的 PTHREAD_STACK_MIN 是 16 KiB（含 TLS 与保护页开销后<br>实际可用更少）。再小 pthread_create 直接返回 EINVAL。 | [`L719`](../include/keel/deployment.h#L719) |
| `constexpr size_t kMaxExecutorStackKb = 1024 * 1024` | 线程栈的静态上界：1 GiB。超过它不可能是笔误之外的任何东西（8 MiB 的默认栈<br>已经能跑完绝大多数组件），而 1 GiB × 若干线程会直接撞上 RLIMIT_AS。 | [`L723`](../include/keel/deployment.h#L723) |
| `constexpr int kMinRealtimePriority = 1` | 实时优先级的合法区间（SCHED_FIFO / SCHED_RR 的 sched_priority 是 1..99）。 | [`L726`](../include/keel/deployment.h#L726) |
| `constexpr int kMaxRealtimePriority = 99` | — | [`L727`](../include/keel/deployment.h#L727) |
| `constexpr uint64_t kMinDeadlineRuntimeNs = 1024` | SCHED_DEADLINE 的 runtime 下界（纳秒）。<br><br>内核 `__checkparam_dl` 拒绝更小的 runtime（实测 1023 ns -&gt; EINVAL、1024 ns -&gt;<br>通过，**与 period 无关**：100 µs 与 4 s 的 period 上边界一样）。它不是 sysctl<br>而是内核里的固定粒度，所以两层校验都按这个常量判。与<br>`pal::kMinDeadlineRuntimeNs` 同值，`executor_plan.h` 用 static_assert 钉住。 | [`L735`](../include/keel/deployment.h#L735) |
| `constexpr int kMinNice = -20` | nice 的合法区间（内核的 [-20, 19]）。 | [`L738`](../include/keel/deployment.h#L738) |
| `constexpr int kMaxNice = 19` | — | [`L739`](../include/keel/deployment.h#L739) |
| `constexpr int kMaxCoreIndex = 4096` | 核号的静态上界（不含）。Validate 只能查到这一步：真实核数要问宿主<br>（ExecutorHost::core_count），见文件头的"校验分两层"。<br>取 4096 与 yaml.h 解析 cores 列表时的范围一致：再大的核号在任何真实机器上<br>都不存在，属于输入错误而不是"本机核少"。 | [`L745`](../include/keel/deployment.h#L745) |
| `constexpr size_t kDefaultThreadStackKb = 8192` | 线程栈未声明时参与核算的默认值：glibc 的默认 pthread 栈大小（8 MiB）。<br>"没有声明"不等于"不占内存"，核算栈总量时必须给一个可解释的数。 | [`L749`](../include/keel/deployment.h#L749) |
| `constexpr size_t kServiceHeaderBytes = 32` | sizeof(ReqHeader) / sizeof(RespHeader) | [`L1256`](../include/keel/deployment.h#L1256) |
| `constexpr size_t kServiceChannelDepth = 8` | ServiceOptions::depth 的默认值 | [`L1257`](../include/keel/deployment.h#L1257) |
| `constexpr size_t kMaxServiceClients = 64` | service_detail::kMaxClients | [`L1258`](../include/keel/deployment.h#L1258) |
| `constexpr size_t kMaxServicePayloadBytes = size_t{1} << 20` | kMaxPayloadBytes | [`L1259`](../include/keel/deployment.h#L1259) |
| `constexpr size_t kMaxServiceNameBytes = 96` | ValidOptions 的名字上限 | [`L1260`](../include/keel/deployment.h#L1260) |

<a id="group-config"></a>
## 模块：配置与参数

> 部署配置的文本解析（含极简 YAML 子集）、多套部署 profile、参数集事务与运行时参数访问。

<a id="mod-config-h"></a>
### include/keel/config.h

[`include/keel/config.h`](../include/keel/config.h) · 1680 行 · 3 类 · 4 函数

> Keel 部署配置的解析与序列化（header-only）。

<a id="s-keel-config-parseerror"></a>
#### struct keel::config::ParseError

**位置**：[`include/keel/config.h:124`](../include/keel/config.h#L124)

一条解析错误。line / column 从 1 起算，column 按字节计。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `int line = 0` | — | [`L125`](../include/keel/config.h#L125) |
| `int column = 0` | — | [`L126`](../include/keel/config.h#L126) |
| `std::string message` | — | [`L127`](../include/keel/config.h#L127) |

<a id="s-keel-config-degradationspec"></a>
#### struct keel::config::DegradationSpec

**位置**：[`include/keel/config.h:138`](../include/keel/config.h#L138)

一条 `degradation <触发源名> { ... }` 块的**原始**声明。

值全部保持文本/整数形式：from / to 是级别名，action 是动作名，confirm_ms 是毫秒。
语义校验（级别名合法、动作已在 Build 期注册、同一条 (from, to) 不重复、
confirm_ms &gt; 0、恢复期与 Supervisor 的 recovery_hold_ns 是否自相矛盾）不在这里做，
见文件头设计约定第 7 条；校验与构建在 supervisor_config.h。

每个键单独记行号：一个块有 4 个值，语义错误只报“第 12 行错了”等于没说。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 块名 = 触发源名，如 "perception.fatal" | [`L139`](../include/keel/config.h#L139) |
| `std::string from` | 级别名 | [`L140`](../include/keel/config.h#L140) |
| `std::string to` | 级别名 | [`L141`](../include/keel/config.h#L141) |
| `std::string action` | 动作名（应用在 Build 期注册） | [`L142`](../include/keel/config.h#L142) |
| `uint64_t confirm_ms = 0` | 确认窗口（毫秒） | [`L143`](../include/keel/config.h#L143) |
| `int line = 0` | 块头所在行 | [`L144`](../include/keel/config.h#L144) |
| `int from_line = 0` | 下面四个是各键所在行 | [`L145`](../include/keel/config.h#L145) |
| `int to_line = 0` | — | [`L146`](../include/keel/config.h#L146) |
| `int confirm_ms_line = 0` | — | [`L147`](../include/keel/config.h#L147) |
| `int action_line = 0` | — | [`L148`](../include/keel/config.h#L148) |

<a id="s-keel-config-parseresult"></a>
#### struct keel::config::ParseResult

**位置**：[`include/keel/config.h:155`](../include/keel/config.h#L155)

Parse / ParseFile 的返回值。

ok == false 时 errors 至少一条；graph 只包含**完全没有错误**的完整块，
失败块不会写入，调用方不应把 graph 当成半成品继续使用。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool ok = false` | — | [`L156`](../include/keel/config.h#L156) |
| `deploy::GraphSpec graph` | — | [`L157`](../include/keel/config.h#L157) |
| `std::vector<DegradationSpec> degradations` | `degradation` 块的原始声明（按出现顺序）。与 graph 一样：只有完好无损的块<br>才会出现在这里；语义校验见 supervisor_config.h。 | [`L160`](../include/keel/config.h#L160) |
| `std::vector<ParseError> errors` | — | [`L161`](../include/keel/config.h#L161) |

<a id="fn-config-h"></a>
#### 自由函数（4）

##### `ParseResult Parse(const std::string& text)`

[`L1549`](../include/keel/config.h#L1549)

从字符串解析。任何输入都不会抛异常或 abort；出错时返回 ok=false 并尽量
一次报全所有独立错误。

##### `ParseResult ParseFile(const std::string& path)`

[`L1556`](../include/keel/config.h#L1556)

从文件解析。文件打不开、过大或读失败时返回带错误的结果，不抛异常。

##### `std::string Serialize(const deploy::GraphSpec& graph)`

[`L1591`](../include/keel/config.h#L1591)

把 GraphSpec 序列化成规范文本：每个字段都显式写出（默认值也写），
因此 Parse(Serialize(g)) 与 g 逐字段相等。输出顺序固定：
channels 按 vector 顺序、components 按 vector 顺序、process_pool_bytes 按名字排序。

##### `std::string SerializeDegradations(const std::vector<DegradationSpec>& degradations)`

[`L1664`](../include/keel/config.h#L1664)

把降级规则声明序列化成可与 Parse 往返的文本。

`Serialize(GraphSpec)` 只输出图（GraphSpec 里没有策略字段），所以一份完整
配置的规范化输出是 `Serialize(graph) + SerializeDegradations(degradations)`：
前者保证图的往返，后者保证策略的往返。注意 Parse 要求配置里至少有一个
channel / component（否则报“配置为空”），因此纯策略文件不能单独 Parse 回来，
往返时仍要带一个图块——这是既有的“配置 = 一张图 + 可选策略”约定。

<a id="mod-yaml-h"></a>
### include/keel/yaml.h

[`include/keel/yaml.h`](../include/keel/yaml.h) · 3285 行 · 1 枚举 · 8 类 · 1 方法 · 8 函数

> Keel 部署配置的极简 YAML 子集解析器（header-only）。

<a id="s-keel-yaml-parseerror"></a>
#### struct keel::yaml::ParseError

**位置**：[`include/keel/yaml.h:152`](../include/keel/yaml.h#L152)

一条解析/映射错误。line / column 从 1 起算，column 按字节计。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `int line = 0` | — | [`L153`](../include/keel/yaml.h#L153) |
| `int column = 0` | — | [`L154`](../include/keel/yaml.h#L154) |
| `std::string message` | — | [`L155`](../include/keel/yaml.h#L155) |

<a id="e-keel-yaml-nodekind"></a>
#### enum keel::yaml::NodeKind

**位置**：[`include/keel/yaml.h:160`](../include/keel/yaml.h#L160)

节点类型。标量细分到 int / float / bool / string，是为了让映射层能在报错
时说出"期望整数，实际是字符串"，而不是笼统的"类型不对"。

**取值**：`kNull`、`kBool`、`kInt`、`kFloat`、`kString`、`kSequence`、`kMapping`

<a id="s-keel-yaml-node"></a>
#### struct keel::yaml::Node

**位置**：[`include/keel/yaml.h:176`](../include/keel/yaml.h#L176)

一个解析出来的 YAML 节点。

子节点直接按值持有（C++17 允许 `std::vector<Node>` 的元素类型在定义时尚未
完整），因此复制/移动一份 Document 就是一次深拷贝，没有所有权与生命周期
的坑。映射用平行数组保存键、键位置与值：`keys[i]` 对应 `values[i]`，键的
位置单独留着，是为了"未知键/重复键"能精确指到键名所在的列。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `NodeKind kind = NodeKind::kNull` | — | [`L177`](../include/keel/yaml.h#L177) |
| `int line = 0` | 该节点在源文本中的起始位置。 | [`L180`](../include/keel/yaml.h#L180) |
| `int column = 0` | — | [`L181`](../include/keel/yaml.h#L181) |
| `std::string text` | 标量文本：kString 是解码后的值，其余是源文本里的词法形式（用于报错）。 | [`L184`](../include/keel/yaml.h#L184) |
| `long long integer = 0` | kInt | [`L186`](../include/keel/yaml.h#L186) |
| `double number = 0.0` | kFloat | [`L187`](../include/keel/yaml.h#L187) |
| `bool boolean = false` | kBool | [`L188`](../include/keel/yaml.h#L188) |
| `std::vector<Node> items` | kSequence | [`L190`](../include/keel/yaml.h#L190) |
| `std::vector<std::string> keys` | — | [`L193`](../include/keel/yaml.h#L193) |
| `std::vector<int> key_lines` | — | [`L194`](../include/keel/yaml.h#L194) |
| `std::vector<int> key_columns` | — | [`L195`](../include/keel/yaml.h#L195) |
| `std::vector<Node> values` | — | [`L196`](../include/keel/yaml.h#L196) |

**方法**

##### `size_t size() const`

[`L199`](../include/keel/yaml.h#L199)

映射的成员数 / 列表的元素数；标量返回 1。

<a id="s-keel-yaml-document"></a>
#### struct keel::yaml::Document

**位置**：[`include/keel/yaml.h:211`](../include/keel/yaml.h#L211)

一次语法解析的结果。root 是顶层映射。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Node root` | — | [`L212`](../include/keel/yaml.h#L212) |

<a id="s-keel-yaml-parseresult"></a>
#### struct keel::yaml::ParseResult

**位置**：[`include/keel/yaml.h:216`](../include/keel/yaml.h#L216)

Parse 的返回值。ok == false 时 errors 至少一条，document 为空。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool ok = false` | — | [`L217`](../include/keel/yaml.h#L217) |
| `Document document` | — | [`L218`](../include/keel/yaml.h#L218) |
| `std::vector<ParseError> errors` | — | [`L219`](../include/keel/yaml.h#L219) |

<a id="s-keel-yaml-profileoverridespec"></a>
#### struct keel::yaml::ProfileOverrideSpec

**位置**：[`include/keel/yaml.h:228`](../include/keel/yaml.h#L228)

`profiles:` 里一条 override 的**原始**形态：键、值、行列号。

停在这一层是刻意的：`key` 原样保留（"`detector.period_ms`"），值按 YAML 的
类型推断结果留下（整数/浮点/布尔/字符串），但**没有任何字段被解释成
ComponentSpec 的成员**。白名单、`<组件名>.<字段>` 的拆分、类型检查与错误码
都在 profile.h —— 那属于部署策略，不属于 YAML 语法。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string key` | 原文的键，未拆分、未校验 | [`L229`](../include/keel/yaml.h#L229) |
| `NodeKind kind = NodeKind::kNull` | — | [`L230`](../include/keel/yaml.h#L230) |
| `long long integer = 0` | kind == kInt 时的值 | [`L231`](../include/keel/yaml.h#L231) |
| `double number = 0.0` | kind == kFloat 时的值 | [`L232`](../include/keel/yaml.h#L232) |
| `std::string describe` | 值的可读形式（"整数 50"），来自 DescribeNode，只用于诊断 | [`L233`](../include/keel/yaml.h#L233) |
| `int key_line = 0` | 键所在行列：错误要说清"是哪一行写错了" | [`L234`](../include/keel/yaml.h#L234) |
| `int key_column = 0` | — | [`L235`](../include/keel/yaml.h#L235) |
| `int value_line = 0` | 值所在行列：类型错误指向值本身 | [`L236`](../include/keel/yaml.h#L236) |
| `int value_column = 0` | — | [`L237`](../include/keel/yaml.h#L237) |

<a id="s-keel-yaml-profilespec"></a>
#### struct keel::yaml::ProfileSpec

**位置**：[`include/keel/yaml.h:241`](../include/keel/yaml.h#L241)

`profiles:` 里一个 profile 的原始形态。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L242`](../include/keel/yaml.h#L242) |
| `int line = 0` | profile 名所在行（审计与"可用 profile"列表用） | [`L243`](../include/keel/yaml.h#L243) |
| `int column = 0` | — | [`L244`](../include/keel/yaml.h#L244) |
| `std::string executor` | 引用的 executor 名；空 = 这一层没写 | [`L245`](../include/keel/yaml.h#L245) |
| `int executor_line = 0` | executor 值所在行；0 = 没写 | [`L246`](../include/keel/yaml.h#L246) |
| `std::vector<ProfileOverrideSpec> overrides` | — | [`L247`](../include/keel/yaml.h#L247) |

<a id="s-keel-yaml-deployment"></a>
#### struct keel::yaml::Deployment

**位置**：[`include/keel/yaml.h:265`](../include/keel/yaml.h#L265)

部署配置：GraphSpec 加上 GraphSpec 装不下的部署字段。

`cores` 是设计稿里真实存在的部署约束，但 `deploy::GraphSpec` 没有核绑定
字段（见 config.h 文件头对 `cores` 的说明）。这里保留在旁路表里，而不是
解析完就丢掉：调用方可以从这里拿到核绑定去做装配，visitor 也不会因为
"解析器接受了但没人能读"而困惑。
`profiles` 同理由这里交出去：本层只保证"写成什么样、写在第几行"如实交出去，
白名单与覆盖语义在 profile.h（见下）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `int version = 1` | — | [`L266`](../include/keel/yaml.h#L266) |
| `deploy::GraphSpec graph` | — | [`L267`](../include/keel/yaml.h#L267) |
| `std::map<std::string, std::vector<int>> process_cores` | — | [`L268`](../include/keel/yaml.h#L268) |
| `std::vector<DegradationSpec> degradations` | 顶层 `degradations:` 块展开后的规则声明，按源顺序（`levels` 在前、<br>`recovery` 在后）。每一项是**一条 `(from, to)` 规则**——与<br>`config.h` 的 `ParseResult::degradations` 同类型，所以调用方可以直接<br>`supcfg::Validate(deployment.degradations, actions, options)` /<br>`supcfg::Build(...)`，中间没有任何转换。<br><br>本层只保证"写成什么样、写在第几行"如实交出去：级别名是否合法、动作是否<br>已注册、`(from,to)` 是否重复、`confirm_ms`/`hold_ms` 是否与<br>`Supervisor::Options` 矛盾，全由 supervisor_config.h 的 Build 期校验判<br>（与 channels/components 交给 `deploy::Validate` 的分工完全一致）。<br>没有 `degradations:` 块时为空，此时行为与加入本块之前逐字节一致。 | [`L281`](../include/keel/yaml.h#L281) |
| `std::vector<ProfileSpec> profiles` | 顶层 `profiles:` 块，按源顺序。没有这个块时为空。<br><br>为什么解析器只把它读成"原始形态"、不在这里解释：override 的键是<br>`<组件名>.<字段>`，而"哪些字段允许被 profile 覆盖"是**部署策略**<br>（白名单与其论证见 profile.h 文件头、docs/60-profiles.md §3），不是<br>YAML 语法。这层与 profile.h 的分工是「语法/形状」对「语义/策略」：<br>这里负责把值、类型与行列号原样留下，覆盖、审计与重新校验在 profile.h。 | [`L290`](../include/keel/yaml.h#L290) |

<a id="s-keel-yaml-deploymentresult"></a>
#### struct keel::yaml::DeploymentResult

**位置**：[`include/keel/yaml.h:294`](../include/keel/yaml.h#L294)

ParseDeployment 的返回值。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `bool ok = false` | — | [`L295`](../include/keel/yaml.h#L295) |
| `Deployment deployment` | — | [`L296`](../include/keel/yaml.h#L296) |
| `std::vector<ParseError> errors` | — | [`L297`](../include/keel/yaml.h#L297) |

<a id="fn-yaml-h"></a>
#### 自由函数（8）

##### `const char* NodeKindName(NodeKind kind)`

[`L301`](../include/keel/yaml.h#L301)

节点类型的中文名，用于错误信息。

##### `const Node* FindMember(const Node& mapping, const std::string& key)`

[`L322`](../include/keel/yaml.h#L322)

在映射里按键查找；不是映射或找不到时返回 nullptr。

##### `const Node* SequenceAt(const Node& sequence, size_t index)`

[`L335`](../include/keel/yaml.h#L335)

按下标取列表元素；越界返回 nullptr。

##### `std::string Format(const ParseError& error)`

[`L345`](../include/keel/yaml.h#L345)

把一条错误格式化成稳定的单行文本：

    第 7 行第 3 列: 期望 ":"，实际是 "-"

##### `std::string Format(const std::vector<ParseError>& errors)`

[`L351`](../include/keel/yaml.h#L351)

多条错误，一行一条。

##### `ParseResult Parse(const std::string& text)`

[`L3241`](../include/keel/yaml.h#L3241)

从字符串解析 YAML 子集，只做语法与缩进校验，不做字段语义校验。
任何输入都不会抛异常或 abort；出错时返回 ok=false 并尽量一次报全。

##### `DeploymentResult ParseDeployment(const std::string& text)`

[`L3248`](../include/keel/yaml.h#L3248)

解析 YAML 子集并映射成 Deployment。语法错误与字段错误共用同一个错误列表，
每条都带行列号；失败时 deployment 为空，不返回半成品。

##### `bool ParseDeploymentYaml(const std::string& text, deploy::GraphSpec* graph, std::vector<ParseError>* errors)`

[`L3267`](../include/keel/yaml.h#L3267)

部署配置的便捷入口：解析 + 映射，成功时把 GraphSpec 写进 *graph。

成功返回 true，`*graph` 可以直接交给 `deploy::Validate()`；失败返回 false，
`*errors` 至少一条（每条都带行列号），`*graph` 不被修改。

<a id="alias-yaml-h"></a>
#### 类型别名（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using DegradationSpec = config::DegradationSpec` | 一条降级规则声明，**复用**行式 DSL 的那份 POD（`config::DegradationSpec`）。<br><br>不另造一套类型是刻意的：同一份声明在语义层必须是同一个东西，否则<br>`supcfg::Validate` / `Build` 要么得写两份，要么得加一层转换，两条路都会漂移。<br>本文件只从 config.h 拿这个 POD，不调用它的任何行式解析函数。 | [`L255`](../include/keel/yaml.h#L255) |

<a id="mod-profile-h"></a>
### include/keel/profile.h

[`include/keel/profile.h`](../include/keel/profile.h) · 630 行 · 2 类 · 8 方法

> Keel 部署 profile：同一份图，多套部署参数（header-only）。

<a id="c-keel-profile"></a>
#### class keel::Profile

**位置**：[`include/keel/profile.h:108`](../include/keel/profile.h#L108)

一份"打好补丁"的部署：GraphSpec + 这次覆盖的审计记录。

构造只能走 `Create()`：一个 Profile 要么带着**已经通过 deploy::Validate**
的图，要么不存在。没有"半成品 Profile"这种状态，调用方也就不需要记得
"用完还要再校验一次"。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Profile::Override`](#s-keel-profile-override) | [`L115`](../include/keel/profile.h#L115) |

**方法**

##### `static std::optional<Profile> Create(const char* yaml_text, const char* profile_name, std::string* error)`

[`L131`](../include/keel/profile.h#L131)

从 YAML 文本 + profile 名，生成一份打了补丁的 GraphSpec。

成功返回 Profile（内含的图一定通过 deploy::Validate）；失败返回 nullopt，
并把原因写进 `*error`（可为 nullptr），每行以稳定错误码开头。

`profile_name` 为空（或 nullptr）表示**不选 profile**：返回基础图本身，
overrides 为空。这是"没有 profile 的旧调用方"的入口，行为与直接用
`yaml::ParseDeploymentYaml` 完全一致（只有一点更严格：基础图必须通过
deploy::Validate，否则一样返回 nullopt）。

##### `const std::string& name() const`

[`L135`](../include/keel/profile.h#L135)

profile 名；空串表示"基础图"（Create 时传了空名字）。

##### `const std::string& executor() const`

[`L147`](../include/keel/profile.h#L147)

引用的 executor 名（`ScheduleConfig` 的核绑定 / 策略 / 优先级落在哪一套上）。

语义是**默认执行器**，不是强制覆盖：

    component_executor[组件]（显式逐组件映射）  &gt;  profile 的 executor  &gt;  不绑核

Create 会把它物化进 `GraphSpec`（见 profile_detail::ApplyExecutor）：给没有
显式映射的组件写 `component_executor[c] = executor`。装配器**不需要知道
profile 存在**——它读的就是一张普通的、已经选好执行器的图。`graph.executors`
为空（文档没写 executors 块）时本文件只透传名字，不物化、不报错。

##### `const deploy::GraphSpec& graph() const`

[`L150`](../include/keel/profile.h#L150)

覆盖后的图。调用方可以直接交给装配器/`Context::Build`。

##### `const std::vector<Override>& overrides() const`

[`L154`](../include/keel/profile.h#L154)

这层 profile 相对基础图改了哪些字段（按 overrides 的书写顺序）。
`from == to` 表示显式写了一条实际上没变化的覆盖（审计里会标出来）。

##### `const std::vector<deploy::Diagnostic>& diagnostics() const`

[`L158`](../include/keel/profile.h#L158)

覆盖后的图在 deploy::Validate 下的**警告**（error 级已让 Create 失败）。
用于"换 profile 之后多出来的告警"这类排查。

##### `std::string Audit() const`

[`L163`](../include/keel/profile.h#L163)

审计文本：这个 profile 相对基础图改了什么、覆盖后的图什么状态。

多行、稳定、可直接写日志。样例见 docs/60-profiles.md §5。

##### `static std::vector<std::string> Names(const char* yaml_text, std::string* error)`

[`L168`](../include/keel/profile.h#L168)

文档里声明的所有 profile 名（按源顺序）。只做**语法**解析：即使图里有
字段错误也能列出名字——"文件加载失败但我想知道有哪些 profile"正是它的
用途之一。解析失败时返回空表并写 `*error`（可为 nullptr）。

<a id="s-keel-profile-override"></a>
##### struct keel::Profile::Override

**位置**：[`include/keel/profile.h:115`](../include/keel/profile.h#L115)

一条被真正应用上的覆盖（审计用）。

`from` / `to` 是 `deploy::detail::Num` 的紧凑文本形式（20 -&gt; "20"），
直接进日志与事故报告：部署事故的第一句话通常是"生产上跑的是哪套参数"，
第二句是"和开发机差在哪"。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string component` | — | [`L116`](../include/keel/profile.h#L116) |
| `std::string field` | — | [`L117`](../include/keel/profile.h#L117) |
| `std::string from` | — | [`L118`](../include/keel/profile.h#L118) |
| `std::string to` | — | [`L119`](../include/keel/profile.h#L119) |

（另有 3 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-param-h"></a>
### include/keel/param.h

[`include/keel/param.h`](../include/keel/param.h) · 445 行 · 4 类 · 32 方法

> Keel 参数系统：一组具名标量，整组原子切换。

<a id="c-keel-paramset"></a>
#### class keel::ParamSet

**位置**：[`include/keel/param.h:61`](../include/keel/param.h#L61)

参数集：一组具名标量。实时侧读取无锁、无阻塞、不撕裂。

核心不变量：`current_` 指向的 slab 一定是完整发布过的版本；写者只写
"非当前" slab，并在复用前等读者离开。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::ParamSet::ParamAttr`](#s-keel-paramset-paramattr) | [`L76`](../include/keel/param.h#L76) |
| [`class keel::ParamSet::Transaction`](#c-keel-paramset-transaction) | [`L139`](../include/keel/param.h#L139) |
| [`class keel::ParamSet::Snapshot`](#c-keel-paramset-snapshot) | [`L199`](../include/keel/param.h#L199) |

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Value = double` | — | [`L63`](../include/keel/param.h#L63) |

**方法**

##### `explicit ParamSet(std::string name)`

[`L65`](../include/keel/param.h#L65)

##### `ParamSet(const ParamSet&) = delete`

[`L67`](../include/keel/param.h#L67)

##### `ParamSet& operator=(const ParamSet&) = delete`

[`L68`](../include/keel/param.h#L68)

##### `ParamSet(ParamSet&&) = delete`

[`L70`](../include/keel/param.h#L70)

##### `ParamSet& operator=(ParamSet&&) = delete`

[`L71`](../include/keel/param.h#L71)

##### `const std::string& name() const`

[`L73`](../include/keel/param.h#L73)

##### `void Declare(const std::string& key, Value default_value)`

[`L89`](../include/keel/param.h#L89)

声明一个参数及默认值（初始化阶段调用，之后不可增删）。

幂等：同一 key 重复声明保留第一次的默认值，后续调用被忽略；
空 key 或非有限的默认值被忽略（参数不会建立）。调用方可以用
size() / Contains() 检查声明是否生效。

##### `void Declare(const std::string& key, Value default_value, const ParamAttr& attr)`

[`L93`](../include/keel/param.h#L93)

##### `bool RequiredSatisfied() const`

[`L111`](../include/keel/param.h#L111)

必填参数是否都至少成功提交过一次。

##### `const ParamAttr* FindAttr(const std::string& key) const`

[`L119`](../include/keel/param.h#L119)

##### `bool Contains(const std::string& key) const`

[`L126`](../include/keel/param.h#L126)

##### `size_t size() const`

[`L128`](../include/keel/param.h#L128)

##### `Transaction Begin()`

[`L236`](../include/keel/param.h#L236)

开启一个事务。控制面调用；不同线程可以各自持有事务。

##### `Snapshot Read() const`

[`L239`](../include/keel/param.h#L239)

钉住当前已提交版本，供跨字段一致读取。实时侧调用，无锁。

##### `Value Get(const std::string& key, Value fallback = 0.0) const`

[`L242`](../include/keel/param.h#L242)

实时侧读取：无锁快照读。未知 key 返回 fallback。

##### `uint64_t version() const`

[`L246`](../include/keel/param.h#L246)

版本号：最近一次成功发布的版本，初始为 0，每发布一次 +1。
返回值与当前已发布的数据一致，且随时间单调不减。

<a id="s-keel-paramset-paramattr"></a>
##### struct keel::ParamSet::ParamAttr

**位置**：[`include/keel/param.h:76`](../include/keel/param.h#L76)

声明期属性。范围默认无界；`read_only` 的键任何 Commit 都拒绝改写。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Value min_value = -std::numeric_limits<Value>::infinity()` | — | [`L77`](../include/keel/param.h#L77) |
| `Value max_value = std::numeric_limits<Value>::infinity()` | — | [`L78`](../include/keel/param.h#L78) |
| `bool read_only = false` | — | [`L79`](../include/keel/param.h#L79) |
| `bool required = false` | — | [`L80`](../include/keel/param.h#L80) |
| `std::string description` | — | [`L81`](../include/keel/param.h#L81) |

<a id="c-keel-paramset-transaction"></a>
##### class keel::ParamSet::Transaction

**位置**：[`include/keel/param.h:139`](../include/keel/param.h#L139)

事务：一组待提交的修改。Set() 只记录，Commit() 一次性生效。

语义：
  - 同一个 key 多次 Set() 以最后一次为准（覆盖，不追加），所以 Commit()
    校验的是每个 key 的最终值；非法值也允许被后一次 Set() 修正。
  - Commit() 先整体校验再整体发布：任一 key 未声明或值为 NaN/Inf，整批
    失败、一个字段都不改、版本号不变。
  - 空事务 Commit() 返回 true，但不改版本号（没有参数变化）。
  - 成功提交后再 Commit() 会失败（避免重复发布同一个事务）。

**方法**

###### `Transaction(Transaction&& other) noexcept`

[`L141`](../include/keel/param.h#L141)

###### `Transaction& operator=(Transaction&& other) noexcept`

[`L149`](../include/keel/param.h#L149)

###### `Transaction(const Transaction&) = delete`

[`L160`](../include/keel/param.h#L160)

###### `Transaction& operator=(const Transaction&) = delete`

[`L161`](../include/keel/param.h#L161)

###### `void Set(const std::string& key, Value value)`

[`L164`](../include/keel/param.h#L164)

记录一个待提交的修改；非法值（未知 key / NaN / Inf）留到 Commit() 判定。

###### `bool Commit()`

[`L175`](../include/keel/param.h#L175)

全部合法才整体生效；任一非法则整体回滚（返回 false，error() 说明原因）。

###### `const std::string& error() const`

[`L177`](../include/keel/param.h#L177)

<a id="c-keel-paramset-snapshot"></a>
##### class keel::ParamSet::Snapshot

**位置**：[`include/keel/param.h:199`](../include/keel/param.h#L199)

一个已提交版本的一致快照：钉住数据，直到析构。

快照只持有索引、不拷贝整组参数，所以读是 O(1) 且不分配内存。
不要把快照长期持有——写者提交时会等钉住的读者离开。

**方法**

###### `Snapshot() = default`

[`L201`](../include/keel/param.h#L201)

###### `~Snapshot()`

[`L202`](../include/keel/param.h#L202)

###### `Snapshot(Snapshot&& other) noexcept`

[`L204`](../include/keel/param.h#L204)

###### `Snapshot& operator=(Snapshot&& other) noexcept`

[`L205`](../include/keel/param.h#L205)

###### `Snapshot(const Snapshot&) = delete`

[`L206`](../include/keel/param.h#L206)

###### `Snapshot& operator=(const Snapshot&) = delete`

[`L207`](../include/keel/param.h#L207)

###### `Value Get(const std::string& key, Value fallback = 0.0) const`

[`L210`](../include/keel/param.h#L210)

读取快照内某个参数；未知 key 返回 fallback。

###### `uint64_t version() const`

[`L213`](../include/keel/param.h#L213)

这份数据对应的已提交版本。

###### `bool valid() const`

[`L216`](../include/keel/param.h#L216)

是否钉住了一份数据（默认构造的、被移走的快照为 false）。

（另有 8 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="group-interop"></a>
## 模块：类型与互操作

> IDL 内存布局、CDR 线格式编解码与对端网关：与 DDS / ROS 2 生态交换数据的那一层。

<a id="mod-idl-h"></a>
### include/keel/idl.h

[`include/keel/idl.h`](../include/keel/idl.h) · 533 行 · 4 类 · 6 函数 · 1 宏

> Keel IDL：类型布局描述、编译期布局哈希、运行期校验。

<a id="s-keel-idl-fielddesc"></a>
#### struct keel::idl::FieldDesc

**位置**：[`include/keel/idl.h:214`](../include/keel/idl.h#L214)

字段描述：由 KEEL_FIELD 宏或显式代码声明。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* name` | — | [`L215`](../include/keel/idl.h#L215) |
| `uint32_t offset` | — | [`L216`](../include/keel/idl.h#L216) |
| `uint32_t size` | — | [`L217`](../include/keel/idl.h#L217) |
| `const char* type_name` | — | [`L218`](../include/keel/idl.h#L218) |

<a id="s-keel-idl-typedesc"></a>
#### struct keel::idl::TypeDesc

**位置**：[`include/keel/idl.h:234`](../include/keel/idl.h#L234)

类型描述。size / align 必须来自类型本身（用 MakeTypeDesc 生成就不会错），
fields 必须指向与 field_count 等长的 FieldDesc 数组。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* name` | — | [`L235`](../include/keel/idl.h#L235) |
| `uint32_t size` | — | [`L236`](../include/keel/idl.h#L236) |
| `uint32_t align` | — | [`L237`](../include/keel/idl.h#L237) |
| `const FieldDesc* fields` | — | [`L238`](../include/keel/idl.h#L238) |
| `size_t field_count` | — | [`L239`](../include/keel/idl.h#L239) |
| `uint64_t layout_hash` | 由 name + 每个字段的 (name, offset, size, type) 计算 | [`L240`](../include/keel/idl.h#L240) |

<a id="s-keel-idl-typename"></a>
#### struct keel::idl::TypeName&lt;T&gt;

**位置**：[`include/keel/idl.h:275`](../include/keel/idl.h#L275) · **模板**：`template <typename T>`

FieldDesc::type_name 的来源。内建类型自动命名；自定义类型默认 "pod"。
想让诊断输出可读，在**字段表之前**显式特化（必须写在全局作用域，
不能塞进匿名命名空间——特化必须在其模板所在的命名空间里）：

  namespace keel { namespace idl {
  template &lt;&gt;
  struct TypeName&lt;my::Pose&gt; {
      static constexpr const char* value = "Pose";
  };
  } }  // namespace keel::idl

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr const char* value = detail::TypeNameImpl<T>::value` | — | [`L277`](../include/keel/idl.h#L277) |

<a id="s-keel-idl-typename-std-byte"></a>
#### struct keel::idl::TypeName&lt;std::byte&gt;

**位置**：[`include/keel/idl.h:281`](../include/keel/idl.h#L281) · **模板**：`template <>`

std::byte 是线格式里表达"原始字节"的标准类型。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr const char* value = "byte"` | — | [`L283`](../include/keel/idl.h#L283) |

<a id="fn-idl-h"></a>
#### 自由函数（6）

##### `template <typename T> constexpr bool IsZeroCopySafe()`

[`L99`](../include/keel/idl.h#L99)

类型是否满足零拷贝直读的要求（编译期可判定）。

##### `constexpr uint64_t HashLayout(const char* type_name, const FieldDesc* fields, size_t n)`

[`L248`](../include/keel/idl.h#L248)

编译期计算布局哈希（FNV-1a 64）。

依次喂入：算法域串、类型名、字段数，然后逐字段 (name, offset, size, type_name)。
所以：同名同布局 → 同哈希；改名 / 换序 / 改类型 / 增删字段 → 不同哈希。
字符串连结尾 '\0' 一起哈希，数值固定 8 字节低字节先入，结果与主机端序无关。

##### `template <typename T> constexpr TypeDesc MakeTypeDesc(const char* name, const FieldDesc* fields, size_t n)`

[`L304`](../include/keel/idl.h#L304)

由字段表生成 TypeDesc：size / align 取自 T 本身，layout_hash 由字段表算出。
让"sizeof 与字段表"天然对齐，避免手写 TypeDesc 时漏改其中一个。

##### `std::string Describe(const TypeDesc& t)`

[`L336`](../include/keel/idl.h#L336)

运行期把 TypeDesc 转成可读字符串（诊断与部署校验用）。
只做格式化，不做校验：格式非法时用占位符，绝不崩溃。

##### `bool SameLayout(const TypeDesc& a, const TypeDesc& b)`

[`L370`](../include/keel/idl.h#L370)

两个描述是否逐字段等价：类型名、size、align、字段数，以及每个字段的
(name, offset, size, type_name)。

layout_hash 是派生数据，不参与比较——它是"描述自身是否过期"的问题，
交给 Validate 单独检查；这样 SameLayout 的语义不会被一个手滑的哈希掩盖。

##### `bool Validate(const TypeDesc& t, std::string* error)`

[`L422`](../include/keel/idl.h#L422)

校验描述是否自洽。`error` 可为空；非空时失败会写入原因，成功会清空。

抓这些错：
  - 元数据非法：类型名为空、size 为 0、align 不是 2 的幂、size 不是 align 的倍数、
    字段表为空、fields 为空指针。
  - 字段越界：offset + size &gt; TypeDesc::size（用 uint64 算，不怕 offset 接近 2^32）。
  - 字段重叠：任意两个字段的区间相交；顺带查字段名重复（宏复制粘贴的典型错误）。
  - 覆盖不全：字段的最大 offset + size 必须**恰好**等于 size。中间填充是 ABI 决定的，
    允许存在；尾部不行——未描述的尾巴会让 size 与 sizeof 脱钩，布局哈希也就失去意义。
    带尾部填充的类型请显式声明 padding 字段（例如 uint8_t reserved[3]）。
  - 哈希过期：layout_hash != HashLayout(name, fields, field_count)（运行期检查）。

<a id="macro-idl-h"></a>
#### 宏（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `#define KEEL_FIELD(Type, member)` | 字段描述宏：自动填 name / offset / size / type_name。<br>用法是放进 constexpr 数组初始化列表，字段个数不限（数组本身没有参数个数上限）：<br><br>  constexpr keel::idl::FieldDesc kFields[] = {<br>      KEEL_FIELD(Quote, seq),<br>      KEEL_FIELD(Quote, bid),<br>  };<br><br>约束：<br>  - Type 不能带顶层逗号（模板类型请先 using 起别名）。<br>  - member 必须是非静态数据成员，且不能是位域（offsetof 对位域 ill-formed，<br>    这里会直接编译失败——这是刻意的，位域没有可移植的线格式）。 | [`L529`](../include/keel/idl.h#L529) |

<a id="mod-cdr-h"></a>
### include/keel/cdr.h

[`include/keel/cdr.h`](../include/keel/cdr.h) · 1083 行 · 3 枚举 · 3 类 · 8 方法 · 16 函数 · 1 常量

> Keel CDR 编解码：把 keel 的零拷贝 POD（主机内存布局）与 DDS 的 CDR 线格式 互相转换，为网关接 DDS / ROS 2 提供第一层序列化能力。

<a id="e-keel-cdr-endianness"></a>
#### enum keel::cdr::Endianness

**位置**：[`include/keel/cdr.h:129`](../include/keel/cdr.h#L129) · **底层类型**：`uint8_t`

CDR 端序。kLittle 对应 DDS 的 CDR_LE（0x0001），kBig 对应 CDR_BE（0x0000）。

**取值**：`kLittle`、`kBig`

<a id="e-keel-cdr-version"></a>
#### enum keel::cdr::Version

**位置**：[`include/keel/cdr.h:135`](../include/keel/cdr.h#L135) · **底层类型**：`uint8_t`

CDR 版本。XCDR1 的对齐上限是 8，XCDR2 是 4（DDS-XTypes 1.3 §7.4.1）。

**取值**：`kXcdr1`、`kXcdr2`

<a id="s-keel-cdr-encoding"></a>
#### struct keel::cdr::Encoding

**位置**：[`include/keel/cdr.h:141`](../include/keel/cdr.h#L141)

编码参数。默认值刻意选 CDR_LE + XCDR1：这是 ROS 2 / Fast DDS 互操作的默认档位。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Endianness endianness = Endianness::kLittle` | — | [`L142`](../include/keel/cdr.h#L142) |
| `Version version = Version::kXcdr1` | — | [`L143`](../include/keel/cdr.h#L143) |

<a id="c-keel-cdr-codec"></a>
#### class keel::cdr::Codec

**位置**：[`include/keel/cdr.h:433`](../include/keel/cdr.h#L433)

预编译的 CDR 布局。Compile 之后只读，可多线程并发 Encode / Decode。

**方法**

##### `Codec() = default`

[`L435`](../include/keel/cdr.h#L435)

##### `static Codec Compile(const idl::TypeDesc& desc, Encoding enc = Encoding{}, std::string* error = nullptr)`

[`L439`](../include/keel/cdr.h#L439)

校验 TypeDesc、解析嵌套类型、把字段表展开成线格式操作序列。
失败时返回的 Codec `valid() == false`，原因写入 `error`（可为空）。

##### `bool valid() const`

[`L446`](../include/keel/cdr.h#L446)

##### `size_t encoded_size() const`

[`L449`](../include/keel/cdr.h#L449)

编码后的字节数。无效 Codec 返回 0。

##### `Encoding encoding() const`

[`L451`](../include/keel/cdr.h#L451)

##### `const std::string& error() const`

[`L454`](../include/keel/cdr.h#L454)

最近一次 Compile 失败的原因；成功时为空。

##### `size_t Encode(const void* pod, std::byte* buf, size_t cap) const`

[`L457`](../include/keel/cdr.h#L457)

把 POD 编码到 buf。容量不足、参数为空或 Codec 无效时返回 0，且不写 buf。

##### `bool Decode(const std::byte* buf, size_t len, void* pod) const`

[`L482`](../include/keel/cdr.h#L482)

从 buf 解码到 POD。len 小于编码长度、参数为空或 Codec 无效时返回 false，
且不写 POD。len 可以大于编码长度（网关的固定帧长会在尾部补 0），多余字节
被忽略。只写描述表覆盖的字段；POD 的 C++ padding 字节保持调用方原值，
所以不要用 memcmp 比较整个结构体。

<a id="e-keel-cdr-boundedkind"></a>
#### enum keel::cdr::BoundedKind

**位置**：[`include/keel/cdr.h:967`](../include/keel/cdr.h#L967)

有界类型名。无上界的 string / sequence 直接拒绝，热路径不按元素分配。

**取值**：`kOther`、`kString`、`kSequence`、`kEnum`、`kOptional`、`kUnbounded`

<a id="s-keel-cdr-boundedtype"></a>
#### struct keel::cdr::BoundedType

**位置**：[`include/keel/cdr.h:969`](../include/keel/cdr.h#L969)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `BoundedKind kind = BoundedKind::kOther` | — | [`L970`](../include/keel/cdr.h#L970) |
| `uint32_t bound = 0` | — | [`L971`](../include/keel/cdr.h#L971) |
| `const char* element = ""` | — | [`L972`](../include/keel/cdr.h#L972) |

<a id="fn-cdr-h"></a>
#### 自由函数（16）

##### `bool RegisterType(const idl::TypeDesc& desc)`

[`L393`](../include/keel/cdr.h#L393)

注册一个嵌套类型。成功返回 true；描述非法或同名不同布局返回 false。

`desc` 会被复制；`desc.fields` 指向的字段表必须比所有 Codec 活得久。注册表
线程安全，但推荐在启动阶段一次性注册完，之后只读。

##### `bool UnregisterType(const char* name)`

[`L410`](../include/keel/cdr.h#L410)

注销一个类型。返回是否真的删掉了一条。

##### `void ClearRegisteredTypes()`

[`L426`](../include/keel/cdr.h#L426)

清空注册表。主要给测试用；生产进程不要在多线程跑起来之后调用。

##### `size_t EncodedSize(const idl::TypeDesc& desc, Encoding enc)`

[`L837`](../include/keel/cdr.h#L837)

编码后的长度（用于预分配）。描述非法、嵌套类型未注册或参数非法时返回 0。

注意：每次调用都会完整校验并展开布局；热路径请用 Codec::Compile 预编译。

##### `size_t EncodedSize(const idl::TypeDesc& desc)`

[`L843`](../include/keel/cdr.h#L843)

四参数版本：默认 CDR_LE + XCDR1（ROS 2 / Fast DDS 的默认档位）。

##### `size_t Encode(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap, Encoding enc)`

[`L849`](../include/keel/cdr.h#L849)

把 POD 按 CDR 编码写入 buf。返回写入字节数；容量不足、描述非法或未注册嵌套
类型时返回 0，且不写 buf。

##### `size_t Encode(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap)`

[`L856`](../include/keel/cdr.h#L856)

四参数版本：`Encoding{}`（CDR_LE + XCDR1）。

##### `bool Decode(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod, Encoding enc)`

[`L862`](../include/keel/cdr.h#L862)

从 CDR 解码到 POD。返回是否成功；截断、描述非法或参数为空时返回 false，
且不写 POD。len 大于编码长度时忽略尾部多余字节。

##### `bool Decode(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod)`

[`L869`](../include/keel/cdr.h#L869)

四参数版本：`Encoding{}`（CDR_LE + XCDR1）。

##### `size_t EncapsulatedSize(const idl::TypeDesc& desc, Encoding enc = Encoding{})`

[`L885`](../include/keel/cdr.h#L885)

4 字节封装头 + 载荷的总长度。失败返回 0。

##### `size_t EncodeEncapsulated(const idl::TypeDesc& desc, const void* pod, std::byte* buf, size_t cap, Encoding enc = Encoding{})`

[`L898`](../include/keel/cdr.h#L898)

写封装头 + CDR 载荷。返回总字节数（&gt;= 4）；容量不足或描述非法返回 0，且不写 buf。

##### `bool DecodeEncapsulated(const idl::TypeDesc& desc, const std::byte* buf, size_t len, void* pod, Encoding* enc = nullptr)`

[`L927`](../include/keel/cdr.h#L927)

读封装头 + CDR 载荷。成功返回 true；`enc` 非空时回填从封装头解析出的编码。
未知 representation、头部截断或载荷截断返回 false，且不写 POD。

##### `BoundedType ParseBoundedType(const char* type_name)`

[`L975`](../include/keel/cdr.h#L975)

##### `bool EncodeBoundedString(uint8_t* out, size_t cap, size_t* written, const char* text, uint32_t bound)`

[`L1037`](../include/keel/cdr.h#L1037)

有界 string：uint32 长度 + 字节，不分配。bound 含结尾前的最大字符数。

##### `bool DecodeBoundedString(const uint8_t* in, size_t len, uint32_t bound, char* out, size_t out_cap, uint32_t* out_len)`

[`L1055`](../include/keel/cdr.h#L1055)

##### `bool SkipUnknownMember(size_t* offset, size_t len, uint32_t dheader)`

[`L1074`](../include/keel/cdr.h#L1074)

未知成员的 DHEADER：只跳过声明的字节数，不解释内容。

<a id="const-cdr-h"></a>
#### 常量（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kEncapsulationHeaderSize = 4` | DDS 封装头长度。头部 4 字节：2 字节 representation identifier（**永远大端**）<br>\+ 2 字节 options。载荷从第 4 字节开始，对齐原点也在那里。 | [`L153`](../include/keel/cdr.h#L153) |

（另有 4 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-gateway-h"></a>
### include/keel/gateway.h

[`include/keel/gateway.h`](../include/keel/gateway.h) · 442 行 · 4 类 · 12 方法

> Keel 对端网关抽象层：把“Keel 通道 ↔ 外部中间件”的边界做成可测试接口。

<a id="c-keel-ipeertransport"></a>
#### class keel::IPeerTransport

**位置**：[`include/keel/gateway.h:62`](../include/keel/gateway.h#L62)

外部协议适配器的抽象。真实实现会是 DDS/ROS 2，测试里用假实现。

为什么是抽象类而不是模板：见 Gateway 的类注释。简单说，传输后端要在运行期
按部署配置选择（Fast DDS / ROS 2 / 假实现），并且必须能跨编译单元只暴露一个
稳定接口；模板会把 Gateway 的循环按后端复制一遍，破坏这个接缝。

**方法**

##### `virtual ~IPeerTransport() = default`

[`L64`](../include/keel/gateway.h#L64)

##### `virtual bool Send(const std::string& topic, const void* data, size_t len) = 0`

[`L68`](../include/keel/gateway.h#L68)

把一段字节发到对端。返回 false 表示失败（连接断、队列满）。
`data` 只在本次调用期间有效：实现若要异步发送必须自己拷贝。

##### `virtual bool Poll(std::string* topic, std::vector<uint8_t>* payload) = 0`

[`L72`](../include/keel/gateway.h#L72)

轮询对端来的一条。返回 false 表示当前没有数据。
`out` 由实现写入，返回时应已填充。实现不得阻塞。

##### `virtual const char* name() const = 0`

[`L75`](../include/keel/gateway.h#L75)

传输层标识，用于统计与诊断。返回的字符串生命周期应覆盖 Gateway。

<a id="s-keel-gatewayconfig"></a>
#### struct keel::GatewayConfig

**位置**：[`include/keel/gateway.h:78`](../include/keel/gateway.h#L78)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | 诊断名。空名不参与路由，也不导致 Start 失败；通道名 / topic 名则不允许为空。 | [`L80`](../include/keel/gateway.h#L80) |
| `std::vector<std::pair<std::string, std::string>> outbound` | 出方向：Keel 通道名 -&gt; 对端 topic | [`L83`](../include/keel/gateway.h#L83) |
| `std::vector<std::pair<std::string, std::string>> inbound` | 入方向：对端 topic -&gt; Keel 通道名 | [`L86`](../include/keel/gateway.h#L86) |
| `size_t payload_bytes = 64` | 单帧字节数。Keel 通道没有 per-frame 长度，见文件头“固定帧长”。 | [`L89`](../include/keel/gateway.h#L89) |
| `size_t depth = 8` | Keel 侧槽位数，必须是 2 的幂，且必须与已存在通道的实际布局一致。 | [`L92`](../include/keel/gateway.h#L92) |
| `uint64_t budget_ns = 0` | 单帧转换预算。出方向一帧从 ReadNext 到 Send 返回超过它计一次 overrun；<br>0 表示不做预算判定（仍会记录 max_latency_ns）。单位 ns。 | [`L96`](../include/keel/gateway.h#L96) |

<a id="s-keel-gatewaystats"></a>
#### struct keel::GatewayStats

**位置**：[`include/keel/gateway.h:100`](../include/keel/gateway.h#L100)

网关统计。所有字段都是单线程累加的绝对值，不是速率。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t out_frames = 0` | 成功交给 transport 的出方向帧数（Send 返回 true）。 | [`L102`](../include/keel/gateway.h#L102) |
| `uint64_t out_dropped = 0` | 出方向丢失：Send 失败，或通道里的帧在读取前已被覆盖（ReadNext 返回 kTorn）。<br>“读到但没送出去”的帧一定会落在这里，不允许静默跳过。 | [`L106`](../include/keel/gateway.h#L106) |
| `uint64_t in_frames = 0` | 成功写入 Keel 通道的入方向帧数。 | [`L109`](../include/keel/gateway.h#L109) |
| `uint64_t in_dropped = 0` | 入方向丢失：未知 topic、载荷超长，或目标通道环满（kQueue 下 PublishEx 返回<br>kFull）。transport 已经交出来的帧只要没能写进通道就计一次。 | [`L113`](../include/keel/gateway.h#L113) |
| `uint64_t overruns = 0` | 出方向单帧耗时超过 cfg.budget_ns 的次数；budget_ns == 0 时恒为 0。 | [`L116`](../include/keel/gateway.h#L116) |
| `uint64_t max_latency_ns = 0` | 出方向观测到的最大单帧耗时（ReadNext 开始 → Send 返回）。<br>失败帧同样记录：失败也可能很慢。M-LAT-10 的 p99 需要直方图，这里先给<br>上界，避免为了统计在热路径上引入分配。 | [`L121`](../include/keel/gateway.h#L121) |

<a id="c-keel-gateway"></a>
#### class keel::Gateway

**位置**：[`include/keel/gateway.h:138`](../include/keel/gateway.h#L138)

网关：一头接 Keel 通道，一头接 IPeerTransport。

为什么 IPeerTransport 是抽象类而不是模板参数：
  1. 后端在运行期由部署配置决定，网关进程需要“一个二进制 + 多个后端实现”；
     `unique_ptr<IPeerTransport>` 让具体 DDS 类型不出现在 Gateway 的签名里。
  2. 测试只需要注入 FakeTransport，不必为每种假实现实例化一份 Gateway，
     也不会让测试与真实 DDS 头文件产生编译依赖。
  3. 每帧一次虚调用（约几 ns）相对 500 µs 的 M-LAT-10 目标是噪声；换来的是
     稳定 ABI、可动态加载和清晰的进程边界。
  模板（或 CRTP）能在理论上省掉这次虚调用，但会把后端类型泄漏到 Gateway 的
  每个调用点，并使运行期选择、单独编译与故障注入都变复杂，不划算。

**方法**

##### `Gateway(GatewayConfig cfg, std::unique_ptr<IPeerTransport> transport)`

[`L141`](../include/keel/gateway.h#L141)

接管 transport。配置此时还不生效，Start() 才建通道句柄。

##### `Gateway(const Gateway&) = delete`

[`L144`](../include/keel/gateway.h#L144)

##### `Gateway& operator=(const Gateway&) = delete`

[`L145`](../include/keel/gateway.h#L145)

##### `bool Start()`

[`L155`](../include/keel/gateway.h#L155)

建好 Keel 侧通道句柄。返回 false 表示配置非法（通道名重复、空名等）或
通道状态不满足要求：
  - 出方向通道必须已存在，且 payload_bytes / depth 与实际布局一致；
  - 入方向通道必须尚不存在（由本网关创建）；
  - transport 不能为空。

校验失败不会留下仍在使用的句柄：已打开的 Subscriber 会归还读槽，已创建的
Publisher 会关闭映射（段名的回收语义由 PAL 决定）。成功后再次调用是幂等的。

##### `size_t Poll()`

[`L197`](../include/keel/gateway.h#L197)

推进一轮：把 Keel 通道里积压的帧发出去，把对端来的帧写进 Keel 通道。
返回本轮处理的帧数。

“处理”包括被丢弃的帧：从通道读到但 Send 失败、从 transport 取到但写不进
通道，都算处理过一次。没有数据时立即返回 0，不 sleep、不 spin。
每个方向每轮最多处理 kMaxFramesPerPoll 帧，保证 Poll 的耗时只与当前积压
有关，不被持续输入的 transport 拖成无限循环；剩余帧留到下一轮。

##### `const GatewayStats& stats() const`

[`L205`](../include/keel/gateway.h#L205)

##### `void PrintStats(std::FILE* out = stdout) const`

[`L208`](../include/keel/gateway.h#L208)

打印汇总。没有 p99：那需要直方图，属于 metrics 层，见 docs/11-metrics.md。

##### `bool healthy() const`

[`L231`](../include/keel/gateway.h#L231)

网关自身是否健康（传输层失败不计入，只看配置与通道状态）。
未 Start、transport 为空、或任一侧句柄失效都返回 false。环满 / Send 失败
属于 best-effort 的正常损耗，只进统计，不改变健康状态。

<a id="mod-gateway-cdr-h"></a>
### include/keel/gateway_cdr.h

[`include/keel/gateway_cdr.h`](../include/keel/gateway_cdr.h) · 531 行 · 3 类 · 19 方法

> Keel 网关的 CDR 边界：把「通道里的零拷贝 POD」与「对端的 CDR 字节流」接起来。

<a id="c-keel-cdrbridge"></a>
#### class keel::CdrBridge

**位置**：[`include/keel/gateway_cdr.h:167`](../include/keel/gateway_cdr.h#L167)

一个类型的 Keel 通道 ↔ 裸 CDR 载荷双向桥。

生命周期：Create 成功后固定一个 TypeDesc 副本和一份编译后的 Codec；
TypeDesc::fields 指向的字段表仍由调用方持有，必须比本对象活得久（与
cdr::RegisterType 的约定相同）。Create 会立即 idl::Validate 一次，之后
verify_after_decode 打开时每帧再校验一次。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::CdrBridge::Config`](#s-keel-cdrbridge-config) | [`L169`](../include/keel/gateway_cdr.h#L169) |
| [`struct keel::CdrBridge::Stats`](#s-keel-cdrbridge-stats) | [`L190`](../include/keel/gateway_cdr.h#L190) |

**方法**

##### `static std::optional<CdrBridge> Create(const Config& cfg, std::string* error = nullptr)`

[`L225`](../include/keel/gateway_cdr.h#L225)

校验配置并编译 CDR 布局。失败返回 nullopt；error 非空时写入具体原因
（成功时清空）。失败不留半初始化对象。

##### `CdrBridge() = default`

[`L234`](../include/keel/gateway_cdr.h#L234)

默认构造的对象 valid() == false，所有 Pump* 立即返回 0/false。

##### `CdrBridge(const CdrBridge&) = default`

[`L237`](../include/keel/gateway_cdr.h#L237)

POD 与 CDR 的长度都来自同一份 TypeDesc；本类不做跨类型的复用。

##### `CdrBridge& operator=(const CdrBridge&) = default`

[`L238`](../include/keel/gateway_cdr.h#L238)

##### `CdrBridge(CdrBridge&&) noexcept = default`

[`L239`](../include/keel/gateway_cdr.h#L239)

##### `CdrBridge& operator=(CdrBridge&&) noexcept = default`

[`L240`](../include/keel/gateway_cdr.h#L240)

##### `~CdrBridge() = default`

[`L241`](../include/keel/gateway_cdr.h#L241)

##### `bool valid() const`

[`L243`](../include/keel/gateway_cdr.h#L243)

##### `bool healthy() const`

[`L247`](../include/keel/gateway_cdr.h#L247)

是否处于可工作状态：Create 成功，且最近一次出方向没有发现通道布局
错配。错配过一次后会保持 false，直到用宽度正确的 Subscriber 调用。

##### `size_t pod_bytes() const`

[`L250`](../include/keel/gateway_cdr.h#L250)

通道槽宽，等于 type-&gt;size。

##### `size_t wire_bytes() const`

[`L253`](../include/keel/gateway_cdr.h#L253)

CDR 载荷长度，等于 codec.encoded_size()。与 pod_bytes 无固定关系。

##### `size_t max_payload_bytes() const`

[`L256`](../include/keel/gateway_cdr.h#L256)

对端帧上限（配置值）。

##### `cdr::Encoding encoding() const`

[`L259`](../include/keel/gateway_cdr.h#L259)

实际使用的编码（包含版本与端序）。

##### `const idl::TypeDesc& type() const`

[`L262`](../include/keel/gateway_cdr.h#L262)

Create 时复制的类型描述。fields 指针仍指向调用方的字段表。

##### `const std::string& error() const`

[`L265`](../include/keel/gateway_cdr.h#L265)

最近一次 Create 失败的原因；成功后为空。运行期错误不写这里，走 stats。

##### `size_t PumpOutbound(Subscriber& src, std::byte* out, size_t cap)`

[`L273`](../include/keel/gateway_cdr.h#L273)

出方向：从 src 读**一帧**，按配置编码进 out。

返回写入的字节数（恒等于 wire_bytes()）；0 表示本轮没有写出任何字节：
没有新帧、缓冲不够、通道布局错配或编码失败——具体原因看 stats()。
被 kTorn 跳过的帧会计数并继续尝试下一帧，避免一次覆盖就提前结束排空。
不分配内存，不阻塞。

##### `bool PumpInbound(Publisher& dst, const std::byte* in, size_t len)`

[`L331`](../include/keel/gateway_cdr.h#L331)

入方向：把一段裸 CDR 载荷解码成 POD，发布到 dst。

返回 true 仅表示**已经发布**。任何失败都会落进 inbound_dropped 的某个
细分计数器，不会静默丢弃，也不会写半解码的 POD。

接受 len &gt;= wire_bytes()（对端固定帧补 0 的情况）；len &gt; max 或 len &lt;
wire 分别计 size_mismatches / decode_errors。

##### `Stats stats() const`

[`L389`](../include/keel/gateway_cdr.h#L389)

##### `void PrintStats(std::FILE* out = stdout) const`

[`L392`](../include/keel/gateway_cdr.h#L392)

统计汇总。格式与 Gateway::PrintStats 一致，便于同一套运维脚本采集。

<a id="s-keel-cdrbridge-config"></a>
##### struct keel::CdrBridge::Config

**位置**：[`include/keel/gateway_cdr.h:169`](../include/keel/gateway_cdr.h#L169)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const idl::TypeDesc* type = nullptr` | 线格式的类型描述。不能为空；Create 会复制结构体本身，字段表指针<br>仍由调用方持有。 | [`L172`](../include/keel/gateway_cdr.h#L172) |
| `size_t max_payload_bytes = 0` | 对端允许的最大一帧 CDR 载荷字节数（不含 DDS 封装头 / 传输头）。<br>必须 &gt;= codec.encoded_size()；0 表示未配置，Create 会拒绝。 | [`L176`](../include/keel/gateway_cdr.h#L176) |
| `cdr::Endianness endian = cdr::Endianness::kLittle` | CDR 线格式端序。主机是小端（idl.h 钉死），kBig 时逐值反转。 | [`L179`](../include/keel/gateway_cdr.h#L179) |
| `cdr::Version version = cdr::Version::kXcdr1` | CDR 版本。kXcdr1 对齐上限 8，kXcdr2 上限 4；两者编码长度可能不同。 | [`L182`](../include/keel/gateway_cdr.h#L182) |
| `bool verify_after_decode = true` | 每帧解码后是否重新 idl::Validate 类型描述。它校验的是描述表而不是<br>字段值，见文件头。热路径可关。 | [`L186`](../include/keel/gateway_cdr.h#L186) |

<a id="s-keel-cdrbridge-stats"></a>
##### struct keel::CdrBridge::Stats

**位置**：[`include/keel/gateway_cdr.h:190`](../include/keel/gateway_cdr.h#L190)

统计。所有字段都是单线程累加的绝对值。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t outbound_frames = 0` | 成功编码并写入 out 的出方向帧数。 | [`L192`](../include/keel/gateway_cdr.h#L192) |
| `uint64_t inbound_frames = 0` | 成功解码并发布到目标通道的入方向帧数。 | [`L194`](../include/keel/gateway_cdr.h#L194) |
| `uint64_t decode_errors = 0` | 入方向因截断 / 解码失败被拒绝的帧数（含 in == nullptr、len == 0）。 | [`L197`](../include/keel/gateway_cdr.h#L197) |
| `uint64_t size_mismatches = 0` | 尺寸关系不成立被拒绝的次数：出方向源通道 / 入方向目标通道的宽度<br>!= type-&gt;size、出方向 cap &lt; wire、入方向 len &gt; max_payload_bytes。<br>**不是** CDR 截断（那走 decode_errors）。 | [`L201`](../include/keel/gateway_cdr.h#L201) |
| `uint64_t validate_errors = 0` | verify_after_decode 打开时 idl::Validate 失败的帧数。 | [`L203`](../include/keel/gateway_cdr.h#L203) |
| `uint64_t bytes_out = 0` | 成功写出的 CDR 字节数（wire bytes，不含封装头）。 | [`L206`](../include/keel/gateway_cdr.h#L206) |
| `uint64_t bytes_in = 0` | 成功接受的 CDR 输入字节数（按调用方给的 len 计，含对端尾部填充）。 | [`L208`](../include/keel/gateway_cdr.h#L208) |
| `uint64_t outbound_dropped = 0` | 出方向已读但没能写出的帧（torn + 编码失败）。 | [`L212`](../include/keel/gateway_cdr.h#L212) |
| `uint64_t inbound_dropped = 0` | 入方向已收到但没能发布的帧（所有失败原因之和）。 | [`L214`](../include/keel/gateway_cdr.h#L214) |
| `uint64_t torn_frames = 0` | outbound_dropped 中因 kTorn（写到一半被覆盖）被跳过的帧。 | [`L216`](../include/keel/gateway_cdr.h#L216) |
| `uint64_t encode_errors = 0` | outbound_dropped 中 codec.Encode 返回 0 的帧（正常路径不应发生）。 | [`L218`](../include/keel/gateway_cdr.h#L218) |
| `uint64_t publish_drops = 0` | inbound_dropped 中目标环满 / Publisher 无效的帧。 | [`L220`](../include/keel/gateway_cdr.h#L220) |

<a id="group-observability"></a>
## 模块：观测与工具

> 指标注册表/直方图与录制回放：不改变数据面语义的旁路观测能力。

<a id="mod-metrics-h"></a>
### include/keel/metrics.h

[`include/keel/metrics.h`](../include/keel/metrics.h) · 526 行 · 5 类 · 26 方法

> Keel 运行期指标：单调计数器与延迟直方图。

<a id="c-keel-counter"></a>
#### class keel::Counter

**位置**：[`include/keel/metrics.h:243`](../include/keel/metrics.h#L243)

单调计数器。热路径只有一次 relaxed 原子加。

线程安全：Add/value 可被任意线程并发调用。value() 读的是当前值的一个
原子快照，与并发 Add 之间没有同步语义（监控用途足够）。

**方法**

##### `Counter() = default`

[`L245`](../include/keel/metrics.h#L245)

##### `Counter(const Counter&) = delete`

[`L247`](../include/keel/metrics.h#L247)

##### `Counter& operator=(const Counter&) = delete`

[`L248`](../include/keel/metrics.h#L248)

##### `void Add(uint64_t n = 1) noexcept`

[`L250`](../include/keel/metrics.h#L250)

##### `uint64_t value() const noexcept`

[`L252`](../include/keel/metrics.h#L252)

<a id="c-keel-histogram"></a>
#### class keel::Histogram

**位置**：[`include/keel/metrics.h:262`](../include/keel/metrics.h#L262)

延迟直方图：对数分桶，内存固定，无动态分配。

分桶与误差定义见文件头部注释。简言之：Record 一次纯计算 + 一次原子加；
Quantile 返回桶上界，相对真实值保守高估，误差 &lt;= 6.25%（至多一档）。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Histogram::Snapshot`](#s-keel-histogram-snapshot) | [`L290`](../include/keel/metrics.h#L290) |

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr uint64_t kMaxValue = metrics_detail::kMaxValue` | 可精确/近似覆盖的值域上界（不含）：2^30 ns ≈ 1.07 s。 | [`L265`](../include/keel/metrics.h#L265) |
| `static constexpr size_t kNumBuckets = metrics_detail::kNumBuckets` | 桶数（含 0 值桶、精确低值桶与末尾饱和桶）。 | [`L267`](../include/keel/metrics.h#L267) |
| `static constexpr double kMaxRelativeError = 1.0 / 16.0` | 单条非饱和观测的最大相对高估比例（1/16）。 | [`L269`](../include/keel/metrics.h#L269) |

**方法**

##### `Histogram() noexcept`

[`L271`](../include/keel/metrics.h#L271)

##### `Histogram(const Histogram&) = delete`

[`L277`](../include/keel/metrics.h#L277)

##### `Histogram& operator=(const Histogram&) = delete`

[`L278`](../include/keel/metrics.h#L278)

##### `Histogram(Histogram&&) = delete`

[`L279`](../include/keel/metrics.h#L279)

##### `Histogram& operator=(Histogram&&) = delete`

[`L280`](../include/keel/metrics.h#L280)

##### `void Record(uint64_t ns) noexcept`

[`L284`](../include/keel/metrics.h#L284)

记录一次延迟（ns）。热路径：一次纯算术 + 一次 relaxed 原子加。
无锁、无分配、不检查失败。0 与 UINT64_MAX 都是合法输入。

##### `Snapshot Take() const noexcept`

[`L366`](../include/keel/metrics.h#L366)

取值，不清零。与并发 Record 不构成同一瞬间的切片，但内部自洽。

##### `Snapshot Reset() noexcept`

[`L376`](../include/keel/metrics.h#L376)

取值并清零。只允许一个导出线程调用（不能与另一个 Reset 并发）；
并发 Record 的观测要么旧快照、要么下一次快照，不会永久丢失。

<a id="s-keel-histogram-snapshot"></a>
##### struct keel::Histogram::Snapshot

**位置**：[`include/keel/metrics.h:290`](../include/keel/metrics.h#L290)

导出快照，不清零。扫描期间允许并发 Record。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t count = 0` | — | [`L291`](../include/keel/metrics.h#L291) |
| `uint64_t min = 0, max = 0, sum = 0` | — | [`L292`](../include/keel/metrics.h#L292) |

**方法**

###### `double mean() const noexcept`

[`L294`](../include/keel/metrics.h#L294)

###### `uint64_t Quantile(double q) const noexcept`

[`L300`](../include/keel/metrics.h#L300)

分位数（0..1）。返回命中桶的**上界**；空直方图、q&lt;0 或 NaN 返回 0。
q&gt;1 按 1 处理。所有派生统计都基于桶上界（保守高估）。

###### `std::string ToJson() const`

[`L334`](../include/keel/metrics.h#L334)

导出为单个 JSON 对象（自己拼字符串，不引第三方）。
字段：count/min/max/sum/mean/p50/p90/p99/p999。

<a id="c-keel-gauge"></a>
#### class keel::Gauge

**位置**：[`include/keel/metrics.h:427`](../include/keel/metrics.h#L427)

瞬时值（可增可减）：队列深度、跟踪数、当前连接数之类。

与 Counter 的区别只有一个：值不是单调递增的。线程安全：Set/value 任意线程；
Add 是 compare_exchange 循环（不加锁，但高竞争时可能重试），不要放在最热的
路径上——需要累加的次数请用 Counter。

**方法**

##### `Gauge() = default`

[`L429`](../include/keel/metrics.h#L429)

##### `Gauge(const Gauge&) = delete`

[`L431`](../include/keel/metrics.h#L431)

##### `Gauge& operator=(const Gauge&) = delete`

[`L432`](../include/keel/metrics.h#L432)

##### `void Set(double v) noexcept`

[`L434`](../include/keel/metrics.h#L434)

##### `void Add(double delta) noexcept`

[`L437`](../include/keel/metrics.h#L437)

在当前值上增减。并发 Add 之间不丢更新（CAS 循环），但顺序不确定。

##### `double value() const noexcept`

[`L444`](../include/keel/metrics.h#L444)

<a id="c-keel-registry"></a>
#### class keel::Registry

**位置**：[`include/keel/metrics.h:455`](../include/keel/metrics.h#L455)

一组具名指标，便于整体导出。

注册会分配 std::map 节点，只应在初始化阶段调用；运行期用返回的引用采集。
注册与 ToJson() 之间没有加锁：约定初始化完成后不再注册，ToJson() 由单个
导出线程调用。Counter()/Histogram()/Gauge() 返回的引用在 Registry 生命周期内有效。

**方法**

##### `::keel::Counter& Counter(const std::string& name)`

[`L458`](../include/keel/metrics.h#L458)

取（或创建）具名计数器。同一名字重复调用返回同一个对象。

##### `::keel::Histogram& Histogram(const std::string& name)`

[`L463`](../include/keel/metrics.h#L463)

取（或创建）具名直方图。

##### `::keel::Gauge& Gauge(const std::string& name)`

[`L468`](../include/keel/metrics.h#L468)

取（或创建）具名 Gauge。

##### `std::string ToJson() const`

[`L476`](../include/keel/metrics.h#L476)

{"counters":{...},"histograms":{...}}。键按字典序输出，键名做 JSON 转义。

只有**注册过 Gauge** 时才会多出 `"gauges":{...}`（非有限值输出 null）：
不用 Gauge 的应用导出与旧版逐字节一致，C ABI 的既有 JSON 契约不变。

<a id="mod-recorder-h"></a>
### include/keel/recorder.h

[`include/keel/recorder.h`](../include/keel/recorder.h) · 1118 行 · 6 类 · 33 方法

> Keel 录制与回放：把通道数据按原始时序落盘，之后按时间戳回放。

<a id="s-keel-record"></a>
#### struct keel::Record

**位置**：[`include/keel/recorder.h:116`](../include/keel/recorder.h#L116)

一条记录：通道名 + 序号 + 时间戳 + 载荷。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string channel` | — | [`L117`](../include/keel/recorder.h#L117) |
| `uint64_t seq = 0` | — | [`L118`](../include/keel/recorder.h#L118) |
| `uint64_t ts_ns = 0` | — | [`L119`](../include/keel/recorder.h#L119) |
| `std::vector<uint8_t> payload` | — | [`L120`](../include/keel/recorder.h#L120) |

<a id="c-keel-recorder"></a>
#### class keel::Recorder

**位置**：[`include/keel/recorder.h:209`](../include/keel/recorder.h#L209)

写入器：追加写，带索引。

"索引"指内存里的 count / bytes_written 累计量与每条记录的 seq 字段；
文件里不写尾部索引（见文件格式说明），因此写路径是纯追加、无 seek。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Recorder::Options`](#s-keel-recorder-options) | [`L211`](../include/keel/recorder.h#L211) |

**方法**

##### `static std::unique_ptr<Recorder> Create(const Options& opts)`

[`L219`](../include/keel/recorder.h#L219)

创建/截断录制文件并写入文件头。失败返回 nullptr，原因见
last_create_error()。

##### `~Recorder()`

[`L263`](../include/keel/recorder.h#L263)

##### `Recorder(const Recorder&) = delete`

[`L265`](../include/keel/recorder.h#L265)

##### `Recorder& operator=(const Recorder&) = delete`

[`L266`](../include/keel/recorder.h#L266)

##### `bool Append(const Record& r)`

[`L274`](../include/keel/recorder.h#L274)

追加一条。返回 false 表示失败：磁盘满/IO 错误会锁定 Recorder
（后续 Append 全部失败）；超过 max_bytes 只拒绝本条，之后仍可写更小
的记录。失败原因见 error()。

fsync_per_record 下 fsync 失败时，记录字节可能已经写进流里，但返回值
是 false 且 Recorder 被锁定；不要重试，否则会在文件里留下重复记录。

##### `bool Close()`

[`L342`](../include/keel/recorder.h#L342)

刷新并关闭。Close 会做一次 fsync：成功返回意味着已写记录落盘。
若此前的写入已经失败，Close 仍会尽力关闭文件，但返回 false。
幂等：重复调用返回"录制是否仍然可信"。

##### `uint64_t count() const`

[`L373`](../include/keel/recorder.h#L373)

##### `uint64_t bytes_written() const`

[`L377`](../include/keel/recorder.h#L377)

已逻辑写入的字节数，含 12 字节文件头；不含被 max_bytes 拒绝的记录。
部分写失败时可能小于实际文件大小（尾部是半条记录）。

##### `const std::string& error() const`

[`L379`](../include/keel/recorder.h#L379)

##### `static const std::string& last_create_error()`

[`L382`](../include/keel/recorder.h#L382)

最近一次 Create 失败的原因；Create 成功时清空。线程局部。

<a id="s-keel-recorder-options"></a>
##### struct keel::Recorder::Options

**位置**：[`include/keel/recorder.h:211`](../include/keel/recorder.h#L211)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string path` | — | [`L212`](../include/keel/recorder.h#L212) |
| `bool fsync_per_record = false` | 默认不 fsync（快），崩溃可丢尾部 | [`L213`](../include/keel/recorder.h#L213) |
| `size_t max_bytes = 0` | 0 = 不限；含 12 字节文件头 | [`L214`](../include/keel/recorder.h#L214) |

<a id="c-keel-player"></a>
#### class keel::Player

**位置**：[`include/keel/recorder.h:438`](../include/keel/recorder.h#L438)

读取器：顺序读 + 按时间戳定时回放。

单读者、无锁。两种模式：
  - 顺序读取（Open(path)）：Open 只校验文件头；记录在 Next 时才解帧并
    验 CRC。这是 analyze/fuzz 使用的低层路径。
  - 定时回放（Open(path, Config, error)）：Open 顺序扫描整份文件、校验
    全部记录，准备好 total_frames()；Next(Item&, now_ns) 按录制相对时序
    交出帧。细节与决策见文件头与 docs/67-replay.md。

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::Player::Config`](#s-keel-player-config) | [`L441`](../include/keel/recorder.h#L441) |
| [`struct keel::Player::Item`](#s-keel-player-item) | [`L452`](../include/keel/recorder.h#L452) |

**方法**

##### `static std::unique_ptr<Player> Open(const std::string& path)`

[`L463`](../include/keel/recorder.h#L463)

打开录制文件并校验魔数/版本。失败返回 nullptr，原因见
last_open_error()。

##### `static std::optional<Player> Open(const std::string& path, const Config& config, std::string* error)`

[`L525`](../include/keel/recorder.h#L525)

以定时回放模式打开：校验文件头后顺序扫描整份录制（解码每条记录并
验 CRC），所以损坏/截断会在 Open 阶段失败并给出偏移。成功时
*error 被清空；失败返回 nullopt，原因写入 *error（若非空）并同时
记录在 last_open_error()。

##### `static std::optional<Player> Open(const char* path, const Config& config, std::string* error)`

[`L555`](../include/keel/recorder.h#L555)

便捷重载：见上。要求 path 非空。

##### `~Player()`

[`L559`](../include/keel/recorder.h#L559)

##### `Player(const Player&) = delete`

[`L566`](../include/keel/recorder.h#L566)

##### `Player& operator=(const Player&) = delete`

[`L567`](../include/keel/recorder.h#L567)

##### `Player(Player&& other) noexcept`

[`L571`](../include/keel/recorder.h#L571)

可移动：定时回放的 Open 按值返回 std::optional&lt;Player&gt;，需要移动构造。
移动后源对象不再持有文件，不能继续读。

##### `Player& operator=(Player&& other) noexcept`

[`L572`](../include/keel/recorder.h#L572)

##### `bool Next(Record* out)`

[`L585`](../include/keel/recorder.h#L585)

读下一条（已按通道过滤）。false = 正常结束或出错；出错时 error() 非空，
且 *out 被清成空记录，绝不返回未通过 CRC 的数据。

##### `bool Next(Item& out, uint64_t now_ns)`

[`L633`](../include/keel/recorder.h#L633)

定时回放：若下一帧已到期（target_ns &lt;= now_ns）或
preserve_timing=false，把它写进 *out 并返回 true；否则返回 false，
并把 **out.target_ns 写成下一帧的应发布时刻**（其余字段为空/0），
调用方据此睡到那个时刻。finished() 或出错时返回 false 且 out 全空。

语义细节：
  - 第一帧的 target 就是首次调用传入的 now_ns（重基锚点），因此第一次
    调用一定拿得到帧（除非文件为空）。
  - 到期判断只看 now_ns，不读时钟，方便用虚拟时钟做确定性测试。
  - 机器跟不上（now_ns 远晚于 target）时不丢帧：多帧同时到期，按文件
    顺序逐帧返回，每帧的 target_ns 仍是它"本该"发布的时刻。

##### `bool finished() const`

[`L682`](../include/keel/recorder.h#L682)

是否已经交完（定时回放）或流已终止（顺序读取）。出错后也为 true，
此时 error() 非空。

##### `size_t total_frames() const`

[`L686`](../include/keel/recorder.h#L686)

录制文件里的总帧数：定时回放模式在 Open 扫描时算好；顺序读取模式
不知道（返回 0，只有 Open 后扫描全文件才能知道）。

##### `size_t played_frames() const`

[`L689`](../include/keel/recorder.h#L689)

本次 Open 之后实际交给调用方的帧数（跳转不回退，含跳转前的帧）。

##### `bool SeekToRecordTime(uint64_t record_ts_ns, uint64_t now_ns)`

[`L696`](../include/keel/recorder.h#L696)

定时回放：跳到录制内相对时刻 record_ts_ns，并让定位到的那一帧在
now_ns 到期（rebase_timestamps=true 时）。定位规则与 SeekTime 相同：
文件顺序上第一条 ts &gt;= base + record_ts_ns 的记录。
跳转不回退 played_frames()，total_frames() 仍是整份录制的帧数。
失败返回 false，原因见 error()。

##### `uint64_t duration_ns() const`

[`L728`](../include/keel/recorder.h#L728)

录制内相对时间的上界（最后一条记录 - 最早一条记录）。顺序读取模式
在扫描前返回 0。

##### `uint64_t base_ts_ns() const`

[`L733`](../include/keel/recorder.h#L733)

录制里最早/最晚的原始时间戳（定时回放模式在 Open 时算好）。

##### `uint64_t end_ts_ns() const`

[`L734`](../include/keel/recorder.h#L734)

##### `bool replay_mode() const`

[`L737`](../include/keel/recorder.h#L737)

是否处于定时回放模式。

##### `const Config& config() const`

[`L740`](../include/keel/recorder.h#L740)

定时回放使用的配置。

##### `bool SeekTime(uint64_t ts_ns)`

[`L746`](../include/keel/recorder.h#L746)

定位到文件顺序上第一条 ts_ns &gt;= 目标且匹配当前通道过滤的记录；
成功时读位置停在该记录开头，下一次 Next 返回它。失败返回 false。

这是顺序扫描（O(文件大小)），因为文件里不存索引。

##### `void SetChannelFilter(std::vector<std::string> channels)`

[`L757`](../include/keel/recorder.h#L757)

通道名过滤（空 = 不过滤）。过滤只影响后续 Next/SeekTime，不改变
当前读位置；配合 SeekTime(0) 即"从指定通道的开头回放"。

##### `const std::string& error() const`

[`L759`](../include/keel/recorder.h#L759)

##### `static const std::string& last_open_error()`

[`L762`](../include/keel/recorder.h#L762)

最近一次 Open 失败的原因；Open 成功时清空。线程局部。

<a id="s-keel-player-config"></a>
##### struct keel::Player::Config

**位置**：[`include/keel/recorder.h:441`](../include/keel/recorder.h#L441)

定时回放的配置。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `double speed = 1.0` | 倍速；必须有限且 &gt; 0，否则 Open 失败 | [`L442`](../include/keel/recorder.h#L442) |
| `bool preserve_timing = true` | true=按录制时序；false=尽快灌完 | [`L443`](../include/keel/recorder.h#L443) |
| `bool rebase_timestamps = true` | true=target 重基到首个 Next 的 now_ns | [`L444`](../include/keel/recorder.h#L444) |

<a id="s-keel-player-item"></a>
##### struct keel::Player::Item

**位置**：[`include/keel/recorder.h:452`](../include/keel/recorder.h#L452)

回放交出的一帧。

data 指向 Player 内部缓冲，**在下一次 Next/SeekToRecordTime 或对象
析构后失效**；要跨调用保存就自己拷贝。零长度载荷时 data 可能为
nullptr，len 为 0。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string channel` | — | [`L453`](../include/keel/recorder.h#L453) |
| `const std::byte* data = nullptr` | — | [`L454`](../include/keel/recorder.h#L454) |
| `size_t len = 0` | — | [`L455`](../include/keel/recorder.h#L455) |
| `uint64_t seq = 0` | 原始序号（对齐 e2e::Checker 用） | [`L456`](../include/keel/recorder.h#L456) |
| `uint64_t record_ts_ns = 0` | 相对录制起点的时刻（未按 speed 缩放） | [`L457`](../include/keel/recorder.h#L457) |
| `uint64_t target_ns = 0` | 应发布的时刻（重基 + 按 speed 缩放） | [`L458`](../include/keel/recorder.h#L458) |

<a id="group-capi"></a>
## 模块：对外 C ABI

> 稳定 C 接口：通道、参数与调度/监控；数值、结构布局与句柄语义都是 ABI 的一部分。

<a id="mod-capi-h"></a>
### include/keel/capi.h

[`include/keel/capi.h`](../include/keel/capi.h) · 407 行 · 4 枚举 · 4 类 · 29 函数 · 5 宏

> Keel 稳定 C ABI。

<a id="e-keel-error"></a>
#### enum keel_error

**位置**：[`include/keel/capi.h:66`](../include/keel/capi.h#L66)

稳定错误码。数值是 ABI 的一部分，只允许追加，不允许修改或复用。

**取值**

| 取值 | 说明 |
| --- | --- |
| `KEEL_OK = 0` | — |
| `KEEL_ERROR_INVALID_ARGUMENT = -1` | — |
| `KEEL_ERROR_EMPTY = -2` | — |
| `KEEL_ERROR_INVALID_HANDLE = -3` | — |
| `KEEL_ERROR_OPEN_FAILED = -4` | — |
| `KEEL_ERROR_TOO_LARGE = -5` | — |
| `KEEL_ERROR_BUFFER_TOO_SMALL = -6` | — |
| `KEEL_ERROR_FULL = -7` | — |
| `KEEL_ERROR_TORN = -8` | — |
| `KEEL_ERROR_NOT_INITIALIZED = -9` | — |
| `KEEL_ERROR_NO_MEMORY = -10` | — |
| `KEEL_ERROR_INTERNAL = -11` | — |
| `KEEL_ERROR_BUSY = -12` | — |
| `KEEL_ERROR_CORRUPT = -13` | 槽位完整性校验失败：帧写完了，但内容被改过（与 KEEL_ERROR_TORN 不同——<br>撕裂是"还没写完"，重试即可；损坏是"写完了但数据错了"，必须报警）。<br>只在通道开启完整性校验、且环层检测到 CRC 不符时返回。 |

<a id="e-keel-delivery"></a>
#### enum keel_delivery

**位置**：[`include/keel/capi.h:87`](../include/keel/capi.h#L87)

投递语义。0 = 只保留最新，1 = 不覆盖未消费数据。

**取值**：`KEEL_DELIVERY_LATEST`、`KEEL_DELIVERY_QUEUE`、`KEEL_DELIVERY_DROP_OLDEST`

<a id="s-keel-channel-options"></a>
#### struct keel_channel_options

**位置**：[`include/keel/capi.h:101`](../include/keel/capi.h#L101)

创建/打开通道的可扩展参数。

必须先用 keel_channel_options_init 初始化。`struct_size` 是 ABI 兼容锚点：
  - 小于旧字段末尾（lease_timeout_ns 之后）时返回 KEEL_ERROR_INVALID_ARGUMENT；
  - 大于等于旧字段末尾时接受。缺某个追加字段时按 0 / NULL。

`name` 指向的字符串只需在调用期间有效；create/open 会拷贝它。
密钥指针不拥有，调用期间必须保持有效；auth/encrypt 打开但缺钥时创建失败。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t struct_size` | — | [`L102`](../include/keel/capi.h#L102) |
| `const char* name` | — | [`L103`](../include/keel/capi.h#L103) |
| `size_t payload_bytes` | — | [`L104`](../include/keel/capi.h#L104) |
| `size_t depth` | — | [`L105`](../include/keel/capi.h#L105) |
| `size_t max_subscribers` | — | [`L106`](../include/keel/capi.h#L106) |
| `int delivery` | KEEL_DELIVERY_LATEST / KEEL_DELIVERY_QUEUE | [`L107`](../include/keel/capi.h#L107) |
| `uint64_t lease_timeout_ns` | — | [`L108`](../include/keel/capi.h#L108) |
| `int header` | 0 = 定长槽，1 = 24 B 消息头。旧调用方 struct_size 不含本字段时按 0 | [`L109`](../include/keel/capi.h#L109) |
| `int notify` | 0/1 | [`L110`](../include/keel/capi.h#L110) |
| `int auth` | 0 = none, 1 = mac32, 2 = mac64 | [`L111`](../include/keel/capi.h#L111) |
| `int integrity` | 0 = off, 1 = on | [`L112`](../include/keel/capi.h#L112) |
| `int encrypt` | 0/1 | [`L113`](../include/keel/capi.h#L113) |
| `const void* auth_key` | — | [`L114`](../include/keel/capi.h#L114) |
| `size_t auth_key_size` | — | [`L115`](../include/keel/capi.h#L115) |
| `const void* encrypt_key` | — | [`L116`](../include/keel/capi.h#L116) |
| `size_t encrypt_key_size` | — | [`L117`](../include/keel/capi.h#L117) |

<a id="s-keel-stats"></a>
#### struct keel_stats

**位置**：[`include/keel/capi.h:126`](../include/keel/capi.h#L126)

订阅侧累计统计。

received: 成功交付的帧数（keel_subscribe 或 keel_subscriber_borrow 成功）。
dropped: 仅 latest 通道有意义，统计自订阅打开以来按 seq 间隔计算出的
         被覆盖跳过的帧数；queue 通道恒为 0。torn 事件单独计入 torn。
torn:    读取或借用返回 KEEL_ERROR_TORN 的次数。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t received` | — | [`L127`](../include/keel/capi.h#L127) |
| `uint64_t dropped` | — | [`L128`](../include/keel/capi.h#L128) |
| `uint64_t torn` | — | [`L129`](../include/keel/capi.h#L129) |

<a id="e-keel-cdr-endianness"></a>
#### enum keel_cdr_endianness

**位置**：[`include/keel/capi.h:314`](../include/keel/capi.h#L314)

线格式端序。数值是 ABI 的一部分：0 = CDR_LE（DDS 的 0x0001），
1 = CDR_BE（0x0000）。与 C++ 的 keel::cdr::Endianness 一致。

**取值**：`KEEL_CDR_LITTLE`、`KEEL_CDR_BIG`

<a id="e-keel-cdr-version"></a>
#### enum keel_cdr_version

**位置**：[`include/keel/capi.h:318`](../include/keel/capi.h#L318)

线格式版本：0 = XCDR1（对齐上限 8，ROS 2 / Fast DDS 默认），
1 = XCDR2/PLAIN_CDR2（对齐上限 4）。与 C++ 的 keel::cdr::Version 一致。

**取值**：`KEEL_CDR_XCDR1`、`KEEL_CDR_XCDR2`

<a id="s-keel-cdr-field"></a>
#### struct keel_cdr_field

**位置**：[`include/keel/capi.h:322`](../include/keel/capi.h#L322)

一个字段的线格式描述。与 keel::idl::FieldDesc 一一对应，只把 POD 偏移/尺寸
放宽到 uint64_t 以便 C 侧直接传 offsetof/sizeof 的结果（实现会做上界检查）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* name` | 字段名（诊断用，必须非空） | [`L323`](../include/keel/capi.h#L323) |
| `const char* type_name` | 元素类型名：内建类型或已注册的嵌套类型名 | [`L324`](../include/keel/capi.h#L324) |
| `uint64_t offset` | 在 POD 里的字节偏移 | [`L325`](../include/keel/capi.h#L325) |
| `uint64_t size` | 字段占用的字节数（数组是元素宽度 * 元素个数） | [`L326`](../include/keel/capi.h#L326) |

<a id="s-keel-cdr-type"></a>
#### struct keel_cdr_type

**位置**：[`include/keel/capi.h:334`](../include/keel/capi.h#L334)

一个类型的布局描述。必须先用 keel_cdr_type_init 初始化。

`struct_size` 是 ABI 兼容锚点：小于 sizeof(keel_cdr_type) 返回
KEEL_ERROR_INVALID_ARGUMENT，且实现只读取 struct_size 本身；大于等于时
只读取已知字段（允许未来头文件追加字段）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t struct_size` | [in] 调用方填入 sizeof(keel_cdr_type) | [`L335`](../include/keel/capi.h#L335) |
| `const char* name` | 类型名（非空；嵌套引用靠它匹配） | [`L336`](../include/keel/capi.h#L336) |
| `const keel_cdr_field* fields` | — | [`L337`](../include/keel/capi.h#L337) |
| `size_t field_count` | 必须 &gt;= 1 | [`L338`](../include/keel/capi.h#L338) |
| `uint64_t size` | 类型总字节数（sizeof(POD)），必须能被字段覆盖 | [`L339`](../include/keel/capi.h#L339) |
| `uint64_t align` | 对齐（_Alignof(POD)）；只用于描述校验，CDR 不使用 | [`L340`](../include/keel/capi.h#L340) |

<a id="fn-capi-h"></a>
#### 自由函数（29）

##### `uint32_t keel_abi_version(void)`

[`L137`](../include/keel/capi.h#L137)

返回本实现编译时的 ABI 版本，调用方应与 KEEL_ABI_VERSION 比较。

##### `const char* keel_strerror(int code)`

[`L140`](../include/keel/capi.h#L140)

返回错误码的稳定英文文案；未知错误码返回 "unknown error"。

##### `void keel_channel_options_init(keel_channel_options* options)`

[`L144`](../include/keel/capi.h#L144)

用默认值填充 options：payload=64, depth=8, max_subscribers=4,
delivery=LATEST, lease_timeout_ns=200ms。options 为 NULL 时安全返回。

##### `int keel_publisher_create(const char* name, size_t payload_bytes, size_t depth, int delivery, keel_publisher** out)`

[`L149`](../include/keel/capi.h#L149)

创建发布端。成功时 *out 为非 NULL 句柄；失败时 *out 被置为 NULL。
参数非法返回 KEEL_ERROR_INVALID_ARGUMENT；同名发布端已存在、共享内存
创建失败等返回 KEEL_ERROR_OPEN_FAILED。

##### `int keel_publisher_create_v2(const keel_channel_options* options, keel_publisher** out)`

[`L154`](../include/keel/capi.h#L154)

使用可扩展参数创建发布端。参数校验规则同 keel_publisher_create；
max_subscribers / lease_timeout_ns 使用 options 中的值。

##### `int keel_publish(keel_publisher* publisher, const void* data, size_t len)`

[`L159`](../include/keel/capi.h#L159)

发布一条消息。data 必须非 NULL，len 必须在 [1, payload_bytes] 内。
latest 通道允许覆盖最旧数据；queue 通道满时返回 KEEL_ERROR_FULL。

##### `int64_t keel_publish_ex(keel_publisher* publisher, const void* data, size_t len)`

[`L163`](../include/keel/capi.h#L163)

与 keel_publish 相同，但成功时返回该帧的序号（从 0 开始）；失败返回负数
错误码。队列满返回 KEEL_ERROR_FULL，载荷超限返回 KEEL_ERROR_TOO_LARGE。

##### `void keel_publisher_destroy(keel_publisher* publisher)`

[`L166`](../include/keel/capi.h#L166)

销毁发布端。NULL 与重复调用都是安全的空操作。

##### `int keel_subscriber_open(const char* name, size_t payload_bytes, size_t depth, int delivery, keel_subscriber** out)`

[`L170`](../include/keel/capi.h#L170)

打开订阅端。通道必须已由 keel_publisher_create 创建，且布局参数一致。
成功时 *out 为非 NULL 句柄；失败时 *out 被置为 NULL。

##### `int keel_subscriber_open_v2(const keel_channel_options* options, keel_subscriber** out)`

[`L175`](../include/keel/capi.h#L175)

使用可扩展参数打开订阅端。参数校验规则同 keel_subscriber_open；
max_subscribers / lease_timeout_ns 使用 options 中的值。

##### `int keel_subscriber_wait(keel_subscriber* subscriber, uint64_t timeout_ns)`

[`L180`](../include/keel/capi.h#L180)

等待订阅端出现未读帧。timeout_ns 为 0 时只探测一次。
有数据或被唤醒返回 KEEL_OK；超时仍无数据返回 KEEL_ERROR_EMPTY。

##### `int keel_subscribe(keel_subscriber* subscriber, void* out, size_t out_len, uint64_t* seq)`

[`L186`](../include/keel/capi.h#L186)

读取一条消息。out、seq 不能为 NULL，out_len 必须 &gt;= payload_bytes。
成功返回 payload_bytes（定长槽大小），并写入该帧序号；KEEL_ERROR_EMPTY
表示暂无数据（seq 保持不变）；其它负数为错误码，常见的是
KEEL_ERROR_BUFFER_TOO_SMALL、KEEL_ERROR_TORN、KEEL_ERROR_INVALID_HANDLE。

##### `int keel_subscriber_borrow(keel_subscriber* subscriber, const void** data, size_t* len, uint64_t* seq)`

[`L195`](../include/keel/capi.h#L195)

零拷贝借用下一帧。借出期间钉住槽位，写者不能覆盖这一槽；latest 回绕碰到
钉槽时返回 KEEL_ERROR_FULL。成功返回 payload_bytes，*data 指向共享内存，
仅在 release/destroy 之前有效。

同一订阅者一次只能有一笔未归还的借用：重复 borrow 或借出期间 subscribe
返回 KEEL_ERROR_BUSY；失败时 *data = NULL、*len = 0，seq 不变。

##### `void keel_subscriber_release(keel_subscriber* subscriber)`

[`L199`](../include/keel/capi.h#L199)

归还借用并推进读者游标。NULL、重复调用、没有未归还借用时都是空操作。

##### `int keel_subscriber_stats(keel_subscriber* subscriber, keel_stats* out)`

[`L203`](../include/keel/capi.h#L203)

读取累计统计。out 会先清零再填充；NULL out 返回 KEEL_ERROR_INVALID_ARGUMENT，
无效/已销毁句柄返回 KEEL_ERROR_INVALID_HANDLE。

##### `void keel_subscriber_destroy(keel_subscriber* subscriber)`

[`L206`](../include/keel/capi.h#L206)

销毁订阅端。NULL 与重复调用都是安全的空操作。

##### `int keel_publisher_loan(keel_publisher* publisher, size_t size, void** data, size_t* capacity, keel_loan** out)`

[`L251`](../include/keel/capi.h#L251)

预留一个槽位直接写入（零拷贝）。size 是本次打算写的字节数，必须在
[1, payload_bytes] 内；成功时 *data 非 NULL、*capacity == payload_bytes、
*out 非 NULL。

失败时 *data = NULL、*capacity = 0、*out = NULL，返回：
  KEEL_ERROR_INVALID_ARGUMENT — 任一指针为 NULL，或 size == 0；
  KEEL_ERROR_INVALID_HANDLE   — publisher 已销毁；
  KEEL_ERROR_TOO_LARGE        — size &gt; payload_bytes；
  KEEL_ERROR_FULL             — queue 通道环满（读者还没让出槽位）；
  KEEL_ERROR_BUSY             — 已有一笔未提交的 loan；
  KEEL_ERROR_NOT_INITIALIZED  — 底层环未初始化。

##### `int keel_loan_commit(keel_loan* loan)`

[`L257`](../include/keel/capi.h#L257)

提交这笔 loan：发布整槽内容并推进序号。成功返回 KEEL_OK。
失败返回负的错误码（重复提交 / 已被 keel_publish 作废 / 发布端已销毁），
这笔 loan 都自此失效。无论成功还是失败，句柄都会被回收。

##### `void keel_loan_discard(keel_loan* loan)`

[`L261`](../include/keel/capi.h#L261)

放弃这笔 loan：不发布、不推进序号，读者读不到这一帧。
NULL、重复调用、已提交或已销毁的句柄都是安全的空操作。

##### `void keel_loan_destroy(keel_loan* loan)`

[`L266`](../include/keel/capi.h#L266)

放弃并回收句柄（等价于 discard，语义上对应 C++ Loan 的析构）。
给"拿了 loan 但决定不用"的清理路径用。NULL、重复调用、已提交的句柄都是
安全的空操作；正常路径用 commit / discard 即可。

##### `void keel_cdr_type_init(keel_cdr_type* type)`

[`L348`](../include/keel/capi.h#L348)

用默认值填充 type：struct_size = sizeof(keel_cdr_type)，其余字段清零，
align = 1。type 为 NULL 时安全返回。

##### `int keel_cdr_register_type(const keel_cdr_type* type, char* errbuf, size_t errbuf_len)`

[`L358`](../include/keel/capi.h#L358)

注册一个嵌套类型（供其它 type 的字段引用）。type 只在调用期间有效，实现
会复制字段表与字符串，并持有它们直到 unregister / clear。

返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（描述非法，或同名类型已注册且
布局不同）；KEEL_ERROR_NO_MEMORY / KEEL_ERROR_INTERNAL。
errbuf 的约定与 keel_config_parse 相同：失败时写入原因（UTF-8、NUL 结尾、
不越界、截断到完整码点），成功时写空串；errbuf 为 NULL 或长度为 0 时只返回
错误码。同名同布局重复注册是幂等的。

##### `int keel_cdr_unregister_type(const char* name)`

[`L365`](../include/keel/capi.h#L365)

注销一个已注册的嵌套类型。返回 1 = 确实删掉了一条，0 = 没有这个类型，
负数为错误码。已编译的 codec 不受影响（布局在编译时已经展开）。
注册/注销是控制面操作：不要与"正在编译引用该类型的 codec"并发（编译期间
会读取字段表，注销会释放它）；编译完成的 codec 与注册表无关。

##### `void keel_cdr_clear_types(void)`

[`L368`](../include/keel/capi.h#L368)

清空 C 侧注册表。主要给测试 / 网关重启用；不要在并发编译 codec 时调用。

##### `int keel_cdr_codec_create(const keel_cdr_type* type, int endianness, int version, char* errbuf, size_t errbuf_len, keel_cdr_codec** out)`

[`L377`](../include/keel/capi.h#L377)

编译一份布局描述。成功时 *out 为非 NULL 句柄；失败时 *out = NULL 并返回
KEEL_ERROR_INVALID_ARGUMENT（type / out 为 NULL、struct_size 过小、描述非法、
嵌套类型未注册、endianness / version 越界）、KEEL_ERROR_NO_MEMORY 或
KEEL_ERROR_INTERNAL。errbuf 约定同 keel_cdr_register_type。

endianness / version 分别取 KEEL_CDR_* 枚举值。编译后句柄只读，编码/解码
可被多线程并发调用；注册表之后再变不影响已编译的 codec。

##### `size_t keel_cdr_encoded_size(const keel_cdr_codec* codec)`

[`L382`](../include/keel/capi.h#L382)

编码后的字节数（用 keel_cdr_encode 之前预分配缓冲区）。句柄无效 / 已销毁
返回 0（合法布局的编码长度一定 &gt; 0，所以 0 不会有歧义）。

##### `int keel_cdr_encode(const keel_cdr_codec* codec, const void* pod, void* buf, size_t capacity, size_t* written)`

[`L389`](../include/keel/capi.h#L389)

把 POD 编码成 CDR 写进 buf。成功返回 KEEL_OK 并令 *written = 编码长度。
  - KEEL_ERROR_INVALID_ARGUMENT：codec/pod/buf/written 为 NULL；
  - KEEL_ERROR_BUFFER_TOO_SMALL：capacity 不够（*written 仍写入所需长度）；
  - KEEL_ERROR_INVALID_HANDLE：codec 已销毁。
失败时不写 buf。

##### `int keel_cdr_decode(const keel_cdr_codec* codec, const void* buf, size_t len, void* pod)`

[`L397`](../include/keel/capi.h#L397)

把 CDR 解码回 POD。len 必须 &gt;= 编码长度（多出的尾部字节被忽略）。
返回 KEEL_OK / KEEL_ERROR_INVALID_ARGUMENT（指针为 NULL）/
KEEL_ERROR_BUFFER_TOO_SMALL（len 不足）/ KEEL_ERROR_INVALID_HANDLE。
失败时不写 POD（长度在入口检查，之后不会再有失败分支）。
只写描述表覆盖的字段；POD 的 C padding 保持调用方原值。

##### `void keel_cdr_codec_destroy(keel_cdr_codec* codec)`

[`L401`](../include/keel/capi.h#L401)

销毁 codec。NULL 与重复调用都是安全的空操作。

<a id="alias-capi-h"></a>
#### 类型别名（4）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `typedef struct keel_publisher keel_publisher` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L133`](../include/keel/capi.h#L133) |
| `typedef struct keel_subscriber keel_subscriber` | — | [`L134`](../include/keel/capi.h#L134) |
| `typedef struct keel_loan keel_loan` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L238`](../include/keel/capi.h#L238) |
| `typedef struct keel_cdr_codec keel_cdr_codec` | 不透明句柄。不要解引用，也不要跨进程传递。编译后只读，可并发使用。 | [`L344`](../include/keel/capi.h#L344) |

<a id="macro-capi-h"></a>
#### 宏（5）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `#define KEEL_ABI_VERSION 1u` | — | [`L51`](../include/keel/capi.h#L51) |
| `#define KEEL_MAX_DEPTH 1048576u` | 每个通道的槽位数上限。取 2^20，既够大又能保证布局计算不溢出。 | [`L54`](../include/keel/capi.h#L54) |
| `#define KEEL_MAX_PAYLOAD_BYTES 1073741824u` | 单条消息的字节数上限（1 GiB），保证 keel_subscribe 的返回值能放进 int。 | [`L57`](../include/keel/capi.h#L57) |
| `#define KEEL_MAX_NAME_BYTES 1024u` | 通道名的字节数上限（不含结尾 NUL）。 | [`L60`](../include/keel/capi.h#L60) |
| `#define KEEL_MAX_SUBSCRIBERS 4096u` | max_subscribers 的上限，防止布局计算/共享内存申请出现异常大值。 | [`L63`](../include/keel/capi.h#L63) |

<a id="mod-capi-param-h"></a>
### include/keel/capi_param.h

[`include/keel/capi_param.h`](../include/keel/capi_param.h) · 208 行 · 12 函数 · 1 宏

> Keel 稳定 C ABI 的参数系统与配置解析部分。

<a id="fn-capi-param-h"></a>
#### 自由函数（12）

##### `int keel_paramset_create(const char* name, keel_paramset** out)`

[`L89`](../include/keel/capi_param.h#L89)

创建参数集。name 只是诊断用的标签（不要求全局唯一），必须是 NUL 结尾的
非空 UTF-8 字符串，长度 &lt;= KEEL_MAX_NAME_BYTES。
成功时 *out 为非 NULL 句柄；失败时 *out 被置为 NULL，返回
KEEL_ERROR_INVALID_ARGUMENT（out/name 为 NULL、name 为空或过长）/
KEEL_ERROR_NO_MEMORY / KEEL_ERROR_INTERNAL。

##### `int keel_paramset_declare(keel_paramset* set, const char* key, double default_value)`

[`L101`](../include/keel/capi_param.h#L101)

声明一个参数及默认值（幂等：同一 key 重复声明保留第一次的默认值，返回 KEEL_OK）。

**只能在第一次 keel_paramset_begin 之前调用**。param.h 明确要求声明早于任何
事务（运行期增删键会让读侧的无锁下标失效），C 侧把这条约定变成确定性错误：
已经 begin 过之后调用返回 KEEL_ERROR_BUSY，而不是让它变成数据竞争。

返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（句柄或 key 为 NULL、key 为空、
default_value 不是有限数——C++ 版会静默忽略这三种情况，C 边界必须明确报错，
否则跨语言调用方无法从后续行为看出声明没有生效）；KEEL_ERROR_BUSY（键集已
封存）；KEEL_ERROR_INVALID_HANDLE（句柄已销毁）。

##### `int keel_paramset_get(keel_paramset* set, const char* key, double fallback, double* out)`

[`L110`](../include/keel/capi_param.h#L110)

实时侧读取一个参数。fallback 的用途与 C++ 版一致：**任何失败路径下 *out 都
先被写成 fallback**，所以调用方即使在错误分支里也拿到一个可用值。

返回：KEEL_OK（*out = 当前已提交版本里的值）；KEEL_ERROR_INVALID_ARGUMENT
（句柄 / key / out 为 NULL，或 key 未声明——未声明是"调用方请求了一个不存在的
参数"，C 边界不静默吞掉，若只想探测存在性请用 keel_paramset_contains）；
KEEL_ERROR_INVALID_HANDLE（句柄已销毁）。

##### `int keel_paramset_contains(keel_paramset* set, const char* key)`

[`L119`](../include/keel/capi_param.h#L119)

探测 key 是否已声明：1 = 存在，0 = 不存在，负数为错误码
（KEEL_ERROR_INVALID_ARGUMENT / KEEL_ERROR_INVALID_HANDLE）。
有了它，调用方可以在不把"未声明"当成错误的情况下实现默认值语义：
    double value = 0.0;
    if (keel_paramset_contains(set, "kd") != 1) value = kDefaultKd;
    else keel_paramset_get(set, "kd", kDefaultKd, &value);

##### `int keel_paramset_begin(keel_paramset* set, uint64_t* txn_id)`

[`L128`](../include/keel/capi_param.h#L128)

开启一个事务。成功时 *txn_id 为非 0 的事务号（失败时置 0）。
返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（句柄或 txn_id 为 NULL）；
KEEL_ERROR_INVALID_HANDLE（句柄已销毁）；KEEL_ERROR_NO_MEMORY / 内部错误。

不同事务可以并存（也可以在不同线程），互不影响；同一事务上的操作由 C 层
串行化。事务号必须在 destroy 该参数集之前用 commit 或 abort 结束，否则
destroy 会自动 abort 它（不会泄漏，但那次修改就丢了）。

##### `int keel_paramset_txn_set(uint64_t txn_id, const char* key, double value)`

[`L136`](../include/keel/capi_param.h#L136)

记录一个待提交的修改。同一个 key 多次 set 以最后一次为准。

这里**只记录、不校验**，与 param.h 的事务语义一致：未声明的 key、NaN/Inf
都允许先写进来（后一次 set 可以覆盖非法值），到 commit 时整体判定。
返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（key 为 NULL）；KEEL_ERROR_INVALID_HANDLE
（txn_id 未知，或该事务已提交/已 abort）。

##### `int keel_paramset_txn_commit(uint64_t txn_id)`

[`L148`](../include/keel/capi_param.h#L148)

提交事务：所有修改整体生效（要么全改，要么一个字段都不动）。

  - 成功返回 KEEL_OK，版本号 +1，**事务号立即失效**（之后的 set/commit/abort
    返回 KEEL_ERROR_INVALID_HANDLE）。没有 set 过任何值的空事务同样返回成功，
    但版本号不变（没有参数变化，与 param.h 一致）。
  - 任一 key 未声明、或值为 NaN/Inf：整批失败，返回
    KEEL_ERROR_INVALID_ARGUMENT，参数值与版本号都不变；具体原因用
    keel_paramset_txn_error 读出来。**失败后事务号仍然有效**——调用方可以修正
    非法值后重试，或者 abort 掉它。
  - txn_id 未知或已失效：KEEL_ERROR_INVALID_HANDLE。

##### `int keel_paramset_txn_abort(uint64_t txn_id)`

[`L153`](../include/keel/capi_param.h#L153)

放弃事务：丢弃全部未提交的修改，事务号立即失效（之后再用返回
KEEL_ERROR_INVALID_HANDLE，重复 abort 不是空操作，因为 id 是值、无法区分
"已放弃"与"从未存在"）。返回 KEEL_OK 表示本次确实放弃了一笔在途事务。

##### `int keel_paramset_txn_error(uint64_t txn_id, char* errbuf, size_t errbuf_len)`

[`L161`](../include/keel/capi_param.h#L161)

读最近一次 commit 失败的原因（UTF-8，写进 errbuf，保证 NUL 结尾且不越界）。

成功写入返回 KEEL_OK（此时 errbuf 里是原因；commit 成功过或从未 commit 过时
是空串）。txn_id 未知或已失效时返回 KEEL_ERROR_INVALID_HANDLE，并向 errbuf
写入一句固定的说明（便于调用方直接打印）。errbuf 为 NULL 或 errbuf_len 为 0
时只返回错误码，什么都不写。

##### `uint64_t keel_paramset_version(keel_paramset* set)`

[`L167`](../include/keel/capi_param.h#L167)

读当前已提交的版本号：初始为 0，每次成功提交且确实改了参数时 +1，单调不减。

这个签名没有错误通道：NULL 或已销毁的句柄返回 0，因此 0 只表示"没有可读
版本"，不能区分"新建的参数集"与"无效句柄"。

##### `void keel_paramset_destroy(keel_paramset* set)`

[`L175`](../include/keel/capi_param.h#L175)

销毁参数集。destroy(NULL) 与重复 destroy 都是安全的空操作。

该参数集名下所有未提交的事务会被自动 abort（事务号随之失效），因此"忘了
abort 就 destroy"不会泄漏。已经在另一个线程里进行中的调用会持有内部引用，
对象等那次调用返回后才真正释放；但 destroy 与同一句柄上的 begin / txn_* 并发
属于未定义用法——请先停止并发使用再销毁。

##### `int keel_config_parse(const char* text, char* errbuf, size_t errbuf_len)`

[`L202`](../include/keel/capi_param.h#L202)

校验一段配置文本。text 必须是 NUL 结尾的 UTF-8，只在本调用期间有效。

返回：KEEL_OK(0) = 文本合法；KEEL_ERROR_INVALID_ARGUMENT = 文本有错（或 text
为 NULL）；KEEL_ERROR_NO_MEMORY / KEEL_ERROR_INTERNAL = 环境问题。
也就是说"非 0 即失败"，调用方不需要区分具体错误码就能判断合法性。

errbuf 的约定：
  - 失败时写入**首条**错误的 `第 N 行第 M 列: 说明`，多条错误时追加
    `（共 K 条错误，此处只显示第 1 条）`——定长缓冲区里拼 100 条只会让第一条
    也读不全；
  - 成功时写空串（清掉上一次的残留），调用方可以放心把 errbuf 直接打印；
  - errbuf 为 NULL 或 errbuf_len 为 0：只返回错误码，一个字节都不写；
  - 始终 NUL 结尾、绝不越界；内容放不下时截断到最后一个完整 UTF-8 码点。

<a id="alias-capi-param-h"></a>
#### 类型别名（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `typedef struct keel_paramset keel_paramset` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L56`](../include/keel/capi_param.h#L56) |

<a id="macro-capi-param-h"></a>
#### 宏（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `#define KEEL_CONFIG_ERROR_BYTES 256u` | 建议的 errbuf 大小（含结尾 NUL）。错误文案是中文 UTF-8，256 字节足够放下<br>一条完整的"行号 + 列号 + 说明"。更小的缓冲区同样安全，只是内容会被截断到<br>最后一个完整 UTF-8 码点。 | [`L53`](../include/keel/capi_param.h#L53) |

<a id="mod-capi-runtime-h"></a>
### include/keel/capi_runtime.h

[`include/keel/capi_runtime.h`](../include/keel/capi_runtime.h) · 441 行 · 1 枚举 · 4 类 · 36 函数

> Keel 稳定 C ABI 的运行时部分：调度器 / 看门狗 / 降级链 / 指标。

<a id="s-keel-scheduler-stats"></a>
#### struct keel_scheduler_stats

**位置**：[`include/keel/capi_runtime.h:78`](../include/keel/capi_runtime.h#L78)

单槽位统计。字段语义与 keel::Scheduler::Stats 一一对应。

struct_size 是 ABI 兼容锚点：调用方填自己编译时看到的尺寸，实现按
"小于已知尺寸报错、大于则只填已知部分" 处理，从而允许未来追加字段。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t struct_size` | [in] 调用方填入 sizeof(keel_scheduler_stats) | [`L79`](../include/keel/capi_runtime.h#L79) |
| `uint64_t steps` | 已执行的步数 | [`L80`](../include/keel/capi_runtime.h#L80) |
| `uint64_t overruns` | 单步超过周期或 budget 的次数 | [`L81`](../include/keel/capi_runtime.h#L81) |
| `uint64_t max_step_ns` | — | [`L82`](../include/keel/capi_runtime.h#L82) |
| `uint64_t total_step_ns` | — | [`L83`](../include/keel/capi_runtime.h#L83) |
| `int core_actual` | 实际绑上的核；-1 表示没绑上（绑核失败不算错） | [`L84`](../include/keel/capi_runtime.h#L84) |

<a id="e-keel-level"></a>
#### enum keel_level

**位置**：[`include/keel/capi_runtime.h:232`](../include/keel/capi_runtime.h#L232)

降级级别。数值是 ABI 的一部分：0 normal &lt; 1 degraded &lt; 2 safe_stop &lt; 3 emergency。

**取值**：`KEEL_LEVEL_NORMAL`、`KEEL_LEVEL_DEGRADED`、`KEEL_LEVEL_SAFE_STOP`、`KEEL_LEVEL_EMERGENCY`

<a id="s-keel-degradation-rule"></a>
#### struct keel_degradation_rule

**位置**：[`include/keel/capi_runtime.h:248`](../include/keel/capi_runtime.h#L248)

一条降级规则。字符串只在本调用期间有效，create 会复制它们。

`from` / `to` 必须是 KEEL_LEVEL_*；`to` 必须比 `from` 严重（from &lt; to），
否则该规则被视为非法：create 仍然成功，但规则被丢弃并计入
keel_supervisor_stats.invalid_rules（与 C++ 侧一致）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `const char* trigger` | 触发源名字，如 "perception.fatal" | [`L249`](../include/keel/capi_runtime.h#L249) |
| `int from` | 从哪一级开始适用：current &gt;= from | [`L250`](../include/keel/capi_runtime.h#L250) |
| `int to` | 迁到哪一级 | [`L251`](../include/keel/capi_runtime.h#L251) |
| `uint64_t confirm_ns` | 持续多久才确认（防抖）；0 = 下一拍就确认 | [`L252`](../include/keel/capi_runtime.h#L252) |
| `const char* action` | 动作名，由 keel_supervisor_set_action 注册 | [`L253`](../include/keel/capi_runtime.h#L253) |

<a id="s-keel-supervisor-options"></a>
#### struct keel_supervisor_options

**位置**：[`include/keel/capi_runtime.h:271`](../include/keel/capi_runtime.h#L271)

创建参数。必须先用 keel_supervisor_options_init 初始化。

`struct_size` 是 ABI 兼容锚点：实现**只读 `struct_size` 本身**来决定哪些字段
存在，所以本结构体只允许在末尾追加字段，老调用方不会被读越界：
  - `struct_size >= offsetof(destruct_wait_ns)`（= v1 尺寸；LP64 上是 40）：
    合法的"老调用方"。前五个字段全部读取，destruct_wait_ns 按默认 100 ms；
  - `struct_size >= offsetof(destruct_wait_ns) + sizeof(uint64_t)`
    （= 当前尺寸；LP64 上是 48）：新调用方，destruct_wait_ns 用传入的值；
  - 两种情况之间（字段只声明了一半，例如 44）：按"没有这个字段"处理，用默认
    值，**一个字节都不读**；
  - 小于 v1 尺寸：返回 KEEL_ERROR_INVALID_ARGUMENT，且一个字段都不读；
  - 大于当前尺寸（未来的头文件）：只读已知字段，不报错，也绝不写调用方的内存。

由 keel_supervisor_options_init 填好 `struct_size` 是最省事的正确做法；只有
手写结构体（跨语言绑定、老版本生成的代码）才需要自己保证它不小于 v1 尺寸。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t struct_size` | — | [`L272`](../include/keel/capi_runtime.h#L272) |
| `uint64_t action_timeout_ns` | 单个动作超时；0 = 不设超时 | [`L273`](../include/keel/capi_runtime.h#L273) |
| `uint64_t recovery_hold_ns` | 恢复前的静默期；0 = 不需要静默期 | [`L274`](../include/keel/capi_runtime.h#L274) |
| `int confirmation_from` | 从这一级起恢复必须显式确认 | [`L275`](../include/keel/capi_runtime.h#L275) |
| `size_t max_inflight_actions` | 同时在飞的动作上限；0 按 1 处理 | [`L276`](../include/keel/capi_runtime.h#L276) |
| `uint64_t destruct_wait_ns` | 析构时等动作收尾的预算（追加字段，v1 没有它）。<br>0 = 不设上限（destroy 可能永久阻塞）；默认 100 ms（与 C++ 侧一致）。<br>有**合法**长动作（CAN 下发、执行器使能）时必须调到 &gt;= 最慢的合法动作，<br>否则 destroy 可能在动作还在写捕获对象时就返回（见上面的收尾说明）。 | [`L281`](../include/keel/capi_runtime.h#L281) |

<a id="s-keel-supervisor-stats"></a>
#### struct keel_supervisor_stats

**位置**：[`include/keel/capi_runtime.h:334`](../include/keel/capi_runtime.h#L334)

计数快照。字段语义与 keel::Supervisor::Stats 一一对应。

struct_size 规则与 keel_scheduler_stats 相同：调用方先填 sizeof；小于已知
尺寸返回 KEEL_ERROR_INVALID_ARGUMENT 且一个字段都不写；大于时只填已知部分。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `size_t struct_size` | [in] 调用方填入 sizeof(keel_supervisor_stats) | [`L335`](../include/keel/capi_runtime.h#L335) |
| `uint64_t reports` | — | [`L336`](../include/keel/capi_runtime.h#L336) |
| `uint64_t unknown_triggers` | — | [`L337`](../include/keel/capi_runtime.h#L337) |
| `uint64_t transitions` | — | [`L338`](../include/keel/capi_runtime.h#L338) |
| `uint64_t recoveries` | — | [`L339`](../include/keel/capi_runtime.h#L339) |
| `uint64_t escalations` | — | [`L340`](../include/keel/capi_runtime.h#L340) |
| `uint64_t retries` | — | [`L341`](../include/keel/capi_runtime.h#L341) |
| `uint64_t action_ok` | — | [`L342`](../include/keel/capi_runtime.h#L342) |
| `uint64_t action_failed` | — | [`L343`](../include/keel/capi_runtime.h#L343) |
| `uint64_t action_timed_out` | — | [`L344`](../include/keel/capi_runtime.h#L344) |
| `uint64_t action_missing` | — | [`L345`](../include/keel/capi_runtime.h#L345) |
| `uint64_t action_dropped` | — | [`L346`](../include/keel/capi_runtime.h#L346) |
| `uint64_t discarded_results` | — | [`L347`](../include/keel/capi_runtime.h#L347) |
| `uint64_t confirm_windows` | — | [`L348`](../include/keel/capi_runtime.h#L348) |
| `uint64_t clock_regressions` | — | [`L349`](../include/keel/capi_runtime.h#L349) |
| `uint64_t invalid_rules` | — | [`L350`](../include/keel/capi_runtime.h#L350) |

<a id="fn-capi-runtime-h"></a>
#### 自由函数（36）

##### `int keel_scheduler_create(size_t count, keel_scheduler** out)`

[`L89`](../include/keel/capi_runtime.h#L89)

创建 count 个调度槽位。此时还没有任何配置和组件。
count 必须 &gt;= 1 且 &lt;= 4096；失败时 *out 被置为 NULL。

##### `int keel_scheduler_configure(keel_scheduler* scheduler, size_t index, const char* name, double rate_hz, int core, int priority, uint64_t budget_ns)`

[`L97`](../include/keel/capi_runtime.h#L97)

配置第 index 个槽位。必须在 start 之前、且每个下标只能配置一次：
  - index 越界、name 为 NULL/空串/超过 KEEL_MAX_NAME_BYTES、
    rate_hz 非有限或 &lt;= 0、core &lt; -1、priority &lt; 0 返回
    KEEL_ERROR_INVALID_ARGUMENT；
  - 该下标已配置过，或调度器正在运行，返回 KEEL_ERROR_BUSY。
core = -1 表示不绑核；budget_ns = 0 表示不限制单步预算。

##### `int keel_scheduler_set_component(keel_scheduler* scheduler, size_t index, keel_step_fn fn, void* user)`

[`L105`](../include/keel/capi_runtime.h#L105)

为第 index 个槽位绑定步进回调。user 的所有权始终在调用方手里，只要求它在
绑定期间一直有效（destroy 之前不要释放）。可以重复绑定时替换，但同样必须
在 start 之前：index 越界或 fn 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT，
运行中返回 KEEL_ERROR_BUSY。

##### `int keel_scheduler_start(keel_scheduler* scheduler)`

[`L112`](../include/keel/capi_runtime.h#L112)

起线程并立即返回（不阻塞）。成功返回 KEEL_OK，之后必须用 stop 回收线程。
  - 还有槽位没 configure 或没 set_component：KEEL_ERROR_INVALID_ARGUMENT；
  - 已经在运行，或某次回调已经请求停止但还没 stop：KEEL_ERROR_BUSY；
  - 线程创建失败等内部错误：KEEL_ERROR_INTERNAL。

##### `int keel_scheduler_stop(keel_scheduler* scheduler)`

[`L118`](../include/keel/capi_runtime.h#L118)

请求停止并 join 所有调度线程，返回时保证回调不再被调用。
没 start 过、或重复调用都是安全的空操作（返回 KEEL_OK）。
统计不清零，stop 之后仍然可以用 keel_scheduler_get_stats 读最后一轮。
不得在回调内调用（会 join 当前线程）。

##### `int keel_scheduler_get_stats(keel_scheduler* scheduler, size_t index, keel_scheduler_stats* out)`

[`L128`](../include/keel/capi_runtime.h#L128)

单槽位统计快照。out-&gt;struct_size 必须由调用方先填成本次编译时看到的
sizeof(keel_scheduler_stats)：
  - struct_size 小于该值返回 KEEL_ERROR_INVALID_ARGUMENT，且一个字段都不写
    （实现只读 struct_size 本身）；
  - 大于该值时只填已知的前 sizeof 字节，绝不碰尾巴上的扩展字段；
  - 实现不回写 struct_size。
从未 start 过时字段全为 0（core_actual = -1）。运行中调用是安全的。
下标越界/out 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT。

##### `int keel_scheduler_running(keel_scheduler* scheduler)`

[`L134`](../include/keel/capi_runtime.h#L134)

是否"正在驱动组件"：1 = 已 start 且没有任何回调请求停止，0 = 没有。
回调返回 0 或抛异常后立刻变 0，但线程还要等 keel_scheduler_stop() 才回收。
失败返回负的错误码（因此调用方要按 "&lt; 0 判错" 而不是 "!= 0 判错"）。

##### `int keel_scheduler_last_error(keel_scheduler* scheduler)`

[`L139`](../include/keel/capi_runtime.h#L139)

最近一次运行里回调抛异常的错误码：KEEL_OK 表示没有异常，
KEEL_ERROR_INTERNAL / KEEL_ERROR_NO_MEMORY 表示捕获到并已请求停止。
每次 keel_scheduler_start 会把它清零。

##### `void keel_scheduler_destroy(keel_scheduler* scheduler)`

[`L144`](../include/keel/capi_runtime.h#L144)

停止并销毁。NULL 与重复调用都是安全的空操作。
句柄还登记在注册表里时才会真正析构；如果另一线程正在调用本句柄的函数，
析构会推迟到那次调用返回之后（注册表持有 shared_ptr）。

##### `int keel_watchdog_create(size_t count, uint64_t timeout_ns, uint32_t fatal_after, keel_watchdog** out)`

[`L168`](../include/keel/capi_runtime.h#L168)

创建 count 个被监控对象。count 必须 &gt;= 1 且 &lt;= 4096。
宽限期从创建（或首次使用，因为底层对象是惰性构造的）时刻起算。

##### `int keel_watchdog_set_name(keel_watchdog* watchdog, size_t index, const char* name)`

[`L174`](../include/keel/capi_runtime.h#L174)

设置第 index 个对象的监控名。name 为 NULL/空串/超长、index 越界返回
KEEL_ERROR_INVALID_ARGUMENT；已经有 beat/check/state 发生（底层对象已构造）
返回 KEEL_ERROR_BUSY。

##### `int keel_watchdog_beat(keel_watchdog* watchdog, size_t index)`

[`L180`](../include/keel/capi_runtime.h#L180)

记录一次心跳。任意线程安全；底层 Watchdog::Beat 本身无锁，但 C 层每次
调用要先查一次句柄注册表（一次 shared_mutex 读锁），所以严格来说不是
无锁路径——要求完全无锁的 RT 线程应直接用 C++ 接口。
index 越界返回 KEEL_ERROR_INVALID_ARGUMENT。

##### `int keel_watchdog_check(keel_watchdog* watchdog)`

[`L184`](../include/keel/capi_runtime.h#L184)

推进一个监控窗口并触发状态迁移回调（C 层没有回调，只更新状态）。
只允许**一个**监控线程调用，不支持并发/可重入。

##### `int keel_watchdog_state(keel_watchdog* watchdog, size_t index)`

[`L188`](../include/keel/capi_runtime.h#L188)

第 index 个对象的状态：0 = ok，1 = degraded，2 = fatal；
index 越界或句柄无效返回负的错误码。

##### `int keel_watchdog_any_fatal(keel_watchdog* watchdog)`

[`L192`](../include/keel/capi_runtime.h#L192)

是否有对象处于 fatal：1 = 有，0 = 没有；失败返回负的错误码。
拿到 1 之后调用方应自行进入安全状态（看门狗不重启进程）。

##### `void keel_watchdog_destroy(keel_watchdog* watchdog)`

[`L195`](../include/keel/capi_runtime.h#L195)

销毁。NULL 与重复调用都是安全的空操作。

##### `void keel_supervisor_options_init(keel_supervisor_options* options)`

[`L289`](../include/keel/capi_runtime.h#L289)

用默认值填充 options（与 keel::Supervisor::Options 的默认值一致）：
action_timeout_ns=100ms、recovery_hold_ns=1s、
confirmation_from=KEEL_LEVEL_SAFE_STOP、max_inflight_actions=4、
destruct_wait_ns=100ms；同时把 struct_size 填成 sizeof(keel_supervisor_options)。
options 为 NULL 时安全返回。

##### `int keel_supervisor_create(const keel_degradation_rule* rules, size_t rule_count, const keel_supervisor_options* options, keel_supervisor** out)`

[`L298`](../include/keel/capi_runtime.h#L298)

创建降级链。rules 只在调用期间有效；rule_count 为 0 时 rules 可为 NULL。

返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（out 为 NULL、rules 为 NULL 且
rule_count &gt; 0、rule_count 超上限、from/to/confirmation_from 不是合法级别、
trigger/action 非 NULL 时超过 KEEL_MAX_NAME_BYTES、options-&gt;struct_size 小于
v1 尺寸 offsetof(destruct_wait_ns)）；KEEL_ERROR_NO_MEMORY /
KEEL_ERROR_INTERNAL。失败时 *out 被置为 NULL。

##### `int keel_supervisor_set_action(keel_supervisor* supervisor, const char* name, keel_supervisor_action_fn fn, void* user)`

[`L305`](../include/keel/capi_runtime.h#L305)

注册（或替换）一个具名动作。必须在首次 tick 之前调用，且不与 tick 并发；
name 为 NULL/空串/超长或 fn 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT。
user 的所有权始终在调用方手里，只要求动作回调执行期间有效。

##### `int keel_supervisor_report(keel_supervisor* supervisor, const char* trigger, int healthy)`

[`L311`](../include/keel/capi_runtime.h#L311)

上报一个触发源的状态。healthy != 0 表示恢复，0 表示不健康。
返回 1 = 触发源已声明且已记录；0 = 触发源未在规则里声明；负数为错误码。
任意线程可调用；只改原子状态，不迁移级别（级别只由 tick 推进）。

##### `int keel_supervisor_tick(keel_supervisor* supervisor)`

[`L316`](../include/keel/capi_runtime.h#L316)

推进状态机。只允许一个监控线程调用，不支持并发/可重入；每次最多迁移一级。
动作超时检测、结果回收与恢复判定都发生在这里，返回前不等待动作线程。

##### `int keel_supervisor_level(keel_supervisor* supervisor)`

[`L319`](../include/keel/capi_runtime.h#L319)

当前级别（KEEL_LEVEL_*）；失败返回负的错误码。任意线程可读。

##### `int keel_supervisor_confirm_recovery(keel_supervisor* supervisor)`

[`L324`](../include/keel/capi_runtime.h#L324)

显式确认可以离开 confirmation_from 及以上的级别。
返回 1 = 已登记授权，0 = 当前不需要确认或还有触发源不健康，负数为错误码。
一次授权只允许降一级。

##### `int keel_supervisor_retry(keel_supervisor* supervisor)`

[`L328`](../include/keel/capi_runtime.h#L328)

显式重试当前级别最后一次失败的动作（仅到顶且动作失败时有效）。
返回 1 = 已登记重试，0 = 没有待重试项，负数为错误码。

##### `int keel_supervisor_get_stats(keel_supervisor* supervisor, keel_supervisor_stats* out)`

[`L354`](../include/keel/capi_runtime.h#L354)

读计数快照。out 的 struct_size 必须由调用方预先填写；永远不回写。

##### `void keel_supervisor_destroy(keel_supervisor* supervisor)`

[`L358`](../include/keel/capi_runtime.h#L358)

销毁。NULL 与重复调用都是安全的空操作；不 join 仍在执行的动作线程。

##### `int keel_metrics_create(keel_metrics** out)`

[`L381`](../include/keel/capi_runtime.h#L381)

创建一张空注册表。

##### `int keel_gauge_create(keel_metrics* metrics, const char* name, keel_gauge** out)`

[`L389`](../include/keel/capi_runtime.h#L389)

取（或创建）名为 name 的 Gauge。同名重复调用共享同一个底层对象：通过任一
句柄 Set/Add 后，其它同名句柄都能读到同一个值（与 C++ 的 Registry::Gauge
一致）。成功时 *out 为非 NULL 句柄；失败时 *out 为 NULL。

返回：KEEL_OK；KEEL_ERROR_INVALID_ARGUMENT（metrics/name/out 为 NULL、name 为空
或超过 KEEL_MAX_NAME_BYTES）；KEEL_ERROR_INVALID_HANDLE（metrics 已销毁）。

##### `int keel_gauge_set(keel_gauge* gauge, double value)`

[`L393`](../include/keel/capi_runtime.h#L393)

设置当前值。允许任意 double（含负数、NaN、Inf）：JSON 导出时 NaN 写成 null，
超过 1e308 的值钳到 ±1e308，保证输出永远是合法 JSON。任意线程可调用。

##### `int keel_gauge_add(keel_gauge* gauge, double delta)`

[`L397`](../include/keel/capi_runtime.h#L397)

在当前值上增减 delta（可为负）。并发 Add 之间不丢更新（底层是 CAS 循环），
但最终顺序不确定。任意线程可调用。

##### `int keel_gauge_get(const keel_gauge* gauge, double* out)`

[`L400`](../include/keel/capi_runtime.h#L400)

读取当前值。out 不能为 NULL；快照是 relaxed 原子读，与并发写之间没有同步语义。

##### `void keel_gauge_destroy(keel_gauge* gauge)`

[`L405`](../include/keel/capi_runtime.h#L405)

释放 Gauge 句柄。只销毁 C 层句柄，**不注销**注册表里的指标（与 Counter /
Histogram 没有注销入口一致）；同名再 create 会拿回同一个底层 Gauge 对象。
NULL、重复 destroy、以及 metrics 已销毁后再 destroy 都是安全的空操作。

##### `int keel_metrics_counter_add(keel_metrics* metrics, const char* name, uint64_t delta)`

[`L408`](../include/keel/capi_runtime.h#L408)

给名为 name 的计数器加 delta（delta = 0 合法，用于"注册但先不加"）。

##### `int keel_metrics_histogram_record(keel_metrics* metrics, const char* name, uint64_t ns)`

[`L411`](../include/keel/capi_runtime.h#L411)

给名为 name 的直方图记录一次延迟（ns）。

##### `int keel_metrics_export_json(keel_metrics* metrics, char* buf, size_t buf_len, size_t* out_len)`

[`L431`](../include/keel/capi_runtime.h#L431)

把
  {"counters":{"名字":整数,...},"histograms":{"名字":{"count":..,"min":..,
   "max":..,"sum":..,"mean":..,"p50":..,"p90":..,"p99":..,"p999":..},...}}
写进调用方缓冲区，并保证 NUL 结尾。键按字典序输出，键名做 JSON 转义。

**契约**：只有注册过 Gauge 时才会在末尾多出 `"gauges":{"名字":数字,...}`；
从没用过 Gauge 的注册表（含空表）导出与旧版逐字节一致，空表固定是
`{"counters":{},"histograms":{}}`。Gauge 的 NaN 写成 null，非有限值钳到
±1e308——新键不会让既有 JSON 解析器拿到非法字面量。

*out_len 必填：算得出长度时（成功 / 缓冲区不足）写入**所需字节数（含结尾
NUL）**，句柄无效时写 0。
  - buf 为 NULL 或 buf_len &lt; 所需字节数：返回 KEEL_ERROR_INVALID_ARGUMENT
    （按接口约定，这里不用 KEEL_ERROR_BUFFER_TOO_SMALL），调用方可以先用
    buf = NULL 探长度再分配；
  - 成功返回 KEEL_OK，buf 中是 NUL 结尾的 JSON。
out_len 为 NULL 返回 KEEL_ERROR_INVALID_ARGUMENT。

##### `void keel_metrics_destroy(keel_metrics* metrics)`

[`L435`](../include/keel/capi_runtime.h#L435)

销毁。NULL 与重复调用都是安全的空操作。

<a id="alias-capi-runtime-h"></a>
#### 类型别名（5）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `typedef struct keel_scheduler keel_scheduler` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L69`](../include/keel/capi_runtime.h#L69) |
| `typedef struct keel_watchdog keel_watchdog` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L164`](../include/keel/capi_runtime.h#L164) |
| `typedef struct keel_supervisor keel_supervisor` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L229`](../include/keel/capi_runtime.h#L229) |
| `typedef struct keel_metrics keel_metrics` | 不透明句柄。不要解引用，也不要跨进程传递。 | [`L374`](../include/keel/capi_runtime.h#L374) |
| `typedef struct keel_gauge keel_gauge` | 不透明 Gauge 句柄。由 keel_gauge_create 产生，绑定到创建它的 keel_metrics。<br>不要解引用，也不要跨进程传递。 | [`L378`](../include/keel/capi_runtime.h#L378) |

<a id="group-other"></a>
## 模块：其它

> 未在生成器的分组表里登记的头文件；新增头文件时请补 MODULE_GROUPS，别让它们沉在这里。

<a id="mod-aead-h"></a>
### include/keel/aead.h

[`include/keel/aead.h`](../include/keel/aead.h) · 338 行 · 5 函数 · 4 常量

> Keel 自包含 AEAD：ChaCha20-Poly1305（RFC 8439）。

<a id="fn-aead-h"></a>
#### 自由函数（5）

##### `void ChannelNonce(const char* name, size_t name_len, uint64_t seq, uint8_t nonce[kNonceSize])`

[`L265`](../include/keel/aead.h#L265)

##### `void CounterNonce(uint64_t counter, uint8_t nonce[kNonceSize])`

[`L277`](../include/keel/aead.h#L277)

##### `bool Seal(const uint8_t key16[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* plain, size_t plain_len, uint8_t* out, size_t out_cap)`

[`L285`](../include/keel/aead.h#L285)

密封：写出 cipher_len 字节密文 + 16 B tag。out 至少 plain_len + 16。

##### `bool Open(const uint8_t key16[kKeySize], const uint8_t nonce[kNonceSize], const uint8_t* sealed, size_t sealed_len, uint8_t* plain, size_t plain_cap)`

[`L306`](../include/keel/aead.h#L306)

打开：校验 tag 后写出明文。失败时不交付明文。

##### `bool OpenInPlace(const uint8_t key16[kKeySize], const uint8_t nonce[kNonceSize], uint8_t* sealed, size_t sealed_len)`

[`L332`](../include/keel/aead.h#L332)

原地打开：sealed 前 plain_len 字节变成明文。失败时缓冲区内容不可用。

<a id="const-aead-h"></a>
#### 常量（4）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr size_t kKeySize = 16` | — | [`L18`](../include/keel/aead.h#L18) |
| `constexpr size_t kNonceSize = 12` | — | [`L19`](../include/keel/aead.h#L19) |
| `constexpr size_t kTagSize = 16` | — | [`L20`](../include/keel/aead.h#L20) |
| `constexpr size_t kChaChaKeySize = 32` | — | [`L21`](../include/keel/aead.h#L21) |

<a id="mod-cli-ops-h"></a>
### include/keel/cli_ops.h

[`include/keel/cli_ops.h`](../include/keel/cli_ops.h) · 188 行 · 11 函数

> keel 统一入口用的操作。

<a id="fn-cli-ops-h"></a>
#### 自由函数（11）

##### `int ValidateText(const std::string& text, std::string* error)`

[`L20`](../include/keel/cli_ops.h#L20)

##### `const char* McapUnavailable()`

[`L36`](../include/keel/cli_ops.h#L36)

##### `void McapAppendU16(std::vector<uint8_t>* out, uint16_t value)`

[`L40`](../include/keel/cli_ops.h#L40)

##### `void McapAppendU32(std::vector<uint8_t>* out, uint32_t value)`

[`L45`](../include/keel/cli_ops.h#L45)

##### `void McapAppendU64(std::vector<uint8_t>* out, uint64_t value)`

[`L51`](../include/keel/cli_ops.h#L51)

##### `void McapAppendString(std::vector<uint8_t>* out, const std::string& text)`

[`L57`](../include/keel/cli_ops.h#L57)

##### `void McapAppendRecord(std::vector<uint8_t>* file, uint8_t opcode, const std::vector<uint8_t>& body)`

[`L62`](../include/keel/cli_ops.h#L62)

##### `bool WriteMcap(const std::string& path, const std::string& channel, const void* data, size_t len, uint64_t log_time_ns, std::string* error)`

[`L69`](../include/keel/cli_ops.h#L69)

##### `bool WriteKeelRec(const std::string& path, const void* data, size_t len, std::string* error)`

[`L114`](../include/keel/cli_ops.h#L114)

##### `int EchoOnce(const std::string& channel, size_t payload, std::string* printed)`

[`L134`](../include/keel/cli_ops.h#L134)

##### `int CountHz(const std::string& channel, size_t payload, int milliseconds, uint64_t* frames)`

[`L165`](../include/keel/cli_ops.h#L165)

<a id="mod-config-api-h"></a>
### include/keel/config_api.h

[`include/keel/config_api.h`](../include/keel/config_api.h) · 37 行 · 1 类 · 2 函数 · 2 常量 · 1 宏

> 声明式外观。

<a id="s-keel-latencybudget"></a>
#### struct keel::LatencyBudget

**位置**：[`include/keel/config_api.h:25`](../include/keel/config_api.h#L25)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t ns = 0` | — | [`L26`](../include/keel/config_api.h#L26) |

<a id="fn-config-api-h"></a>
#### 自由函数（2）

##### `constexpr uint64_t Millis(uint64_t ms)`

[`L15`](../include/keel/config_api.h#L15)

##### `LatencyBudget DeclareLatencyBudget(uint64_t ns)`

[`L29`](../include/keel/config_api.h#L29)

<a id="const-config-api-h"></a>
#### 常量（2）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Input = ports::InputPort<T>` | — | [`L17`](../include/keel/config_api.h#L17) |
| `using Output = ports::OutputPort<T>` | — | [`L20`](../include/keel/config_api.h#L20) |

<a id="alias-config-api-h"></a>
#### 类型别名（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Param = ParamSet` | — | [`L23`](../include/keel/config_api.h#L23) |

<a id="macro-config-api-h"></a>
#### 宏（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `#define KEEL_REGISTER_COMPONENT(registered_name, factory)` | 包一层已有的插件入口。一个插件一个组件。 | [`L34`](../include/keel/config_api.h#L34) |

<a id="mod-device-handle-h"></a>
### include/keel/device_handle.h

[`include/keel/device_handle.h`](../include/keel/device_handle.h) · 322 行 · 5 类 · 10 函数 · 4 宏

> CPU 侧设备句柄。

<a id="s-keel-devicehandle"></a>
#### struct keel::DeviceHandle

**位置**：[`include/keel/device_handle.h:34`](../include/keel/device_handle.h#L34)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `int32_t fd = -1` | — | [`L35`](../include/keel/device_handle.h#L35) |
| `uint32_t size = 0` | — | [`L36`](../include/keel/device_handle.h#L36) |
| `uint32_t device_id = 0` | — | [`L37`](../include/keel/device_handle.h#L37) |
| `uint32_t fence = 0` | — | [`L38`](../include/keel/device_handle.h#L38) |
| `uint32_t generation = 0` | — | [`L39`](../include/keel/device_handle.h#L39) |
| `uint32_t returns = 0` | — | [`L40`](../include/keel/device_handle.h#L40) |

<a id="s-keel-keel-dma-heap-allocation-data"></a>
#### struct keel::keel_dma_heap_allocation_data

**位置**：[`include/keel/device_handle.h:185`](../include/keel/device_handle.h#L185)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t len` | — | [`L186`](../include/keel/device_handle.h#L186) |
| `uint32_t fd` | — | [`L187`](../include/keel/device_handle.h#L187) |
| `uint32_t fd_flags` | — | [`L188`](../include/keel/device_handle.h#L188) |
| `uint64_t heap_flags` | — | [`L189`](../include/keel/device_handle.h#L189) |

<a id="s-keel-keel-drm-mode-create-dumb"></a>
#### struct keel::keel_drm_mode_create_dumb

**位置**：[`include/keel/device_handle.h:195`](../include/keel/device_handle.h#L195)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint32_t height` | — | [`L196`](../include/keel/device_handle.h#L196) |
| `uint32_t width` | — | [`L197`](../include/keel/device_handle.h#L197) |
| `uint32_t bpp` | — | [`L198`](../include/keel/device_handle.h#L198) |
| `uint32_t flags` | — | [`L199`](../include/keel/device_handle.h#L199) |
| `uint32_t handle` | — | [`L200`](../include/keel/device_handle.h#L200) |
| `uint32_t pitch` | — | [`L201`](../include/keel/device_handle.h#L201) |
| `uint64_t size` | — | [`L202`](../include/keel/device_handle.h#L202) |

<a id="s-keel-keel-drm-mode-destroy-dumb"></a>
#### struct keel::keel_drm_mode_destroy_dumb

**位置**：[`include/keel/device_handle.h:204`](../include/keel/device_handle.h#L204)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint32_t handle` | — | [`L205`](../include/keel/device_handle.h#L205) |

<a id="s-keel-keel-drm-prime-handle"></a>
#### struct keel::keel_drm_prime_handle

**位置**：[`include/keel/device_handle.h:207`](../include/keel/device_handle.h#L207)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint32_t handle` | — | [`L208`](../include/keel/device_handle.h#L208) |
| `uint32_t flags` | — | [`L209`](../include/keel/device_handle.h#L209) |
| `int32_t fd` | — | [`L210`](../include/keel/device_handle.h#L210) |

<a id="fn-device-handle-h"></a>
#### 自由函数（10）

##### `bool DmaBufAvailable()`

[`L45`](../include/keel/device_handle.h#L45)

##### `bool SendDeviceHandle(int sock, const DeviceHandle& handle)`

[`L58`](../include/keel/device_handle.h#L58)

##### `bool RecvDeviceHandle(int sock, DeviceHandle* handle)`

[`L86`](../include/keel/device_handle.h#L86)

##### `void* MapDmaBuf(const DeviceHandle& handle)`

[`L119`](../include/keel/device_handle.h#L119)

##### `void UnmapDmaBuf(void* mapped, uint32_t size)`

[`L135`](../include/keel/device_handle.h#L135)

##### `bool CheckGeneration(const DeviceHandle& handle, uint32_t expected)`

[`L146`](../include/keel/device_handle.h#L146)

##### `bool WaitFence(int fence_fd, int timeout_ms)`

[`L150`](../include/keel/device_handle.h#L150)

##### `bool GpuDeviceAvailable()`

[`L167`](../include/keel/device_handle.h#L167)

##### `int AllocDmaHeapBuf(uint32_t bytes)`

[`L217`](../include/keel/device_handle.h#L217)

##### `int ExportGpuDmaBuf(uint32_t* size_out)`

[`L253`](../include/keel/device_handle.h#L253)

<a id="macro-device-handle-h"></a>
#### 宏（4）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `#define KEEL_DMA_HEAP_IOCTL_ALLOC _IOWR('H', 0x0, struct keel_dma_heap_allocation_data)` | — | [`L191`](../include/keel/device_handle.h#L191) |
| `#define KEEL_DRM_IOCTL_MODE_CREATE_DUMB _IOWR('d', 0xB2, struct keel_drm_mode_create_dumb)` | — | [`L212`](../include/keel/device_handle.h#L212) |
| `#define KEEL_DRM_IOCTL_MODE_DESTROY_DUMB _IOWR('d', 0xB4, struct keel_drm_mode_destroy_dumb)` | — | [`L213`](../include/keel/device_handle.h#L213) |
| `#define KEEL_DRM_IOCTL_PRIME_HANDLE_TO_FD _IOWR('d', 0x2d, struct keel_drm_prime_handle)` | — | [`L214`](../include/keel/device_handle.h#L214) |

<a id="mod-dso-h"></a>
### include/keel/dso.h

[`include/keel/dso.h`](../include/keel/dso.h) · 50 行 · 2 常量

> Keel 头文件里的**进程级单例**与 DSO 边界：为什么它们会分家，以及宿主必须做什么。

<a id="const-dso-h"></a>
#### 常量（2）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr const char* kLoanCountersAnchor = "keel_process_loan_counters"` | `channel.h` 里 `detail::Counters()` 的锚点符号名（由 channel.h 定义）。 | [`L45`](../include/keel/dso.h#L45) |
| `constexpr const char* kCdrRegistryAnchor = "keel_process_cdr_registry"` | `cdr.h` 里 `cdr::detail::GetRegistry()` 的锚点符号名（由 cdr.h 定义）。 | [`L48`](../include/keel/dso.h#L48) |

<a id="mod-graph-bin-h"></a>
### include/keel/graph_bin.h

[`include/keel/graph_bin.h`](../include/keel/graph_bin.h) · 556 行 · 20 函数 · 3 常量

> 二进制部署图。

<a id="fn-graph-bin-h"></a>
#### 自由函数（20）

##### `bool LooksLikeGraphBin(const void* data, size_t n)`

[`L21`](../include/keel/graph_bin.h#L21)

##### `bool IsGraphBinV1(const void* data, size_t n)`

[`L29`](../include/keel/graph_bin.h#L29)

##### `bool IsGraphBinV2(const void* data, size_t n)`

[`L33`](../include/keel/graph_bin.h#L33)

##### `bool IsGraphBinV3(const void* data, size_t n)`

[`L37`](../include/keel/graph_bin.h#L37)

##### `deploy::GraphSpec MergeGraphDeploy(deploy::GraphSpec graph, const deploy::GraphSpec& deploy)`

[`L42`](../include/keel/graph_bin.h#L42)

拓扑来自图文件，执行器与进程池来自部署文件。运行时仍只看见一份 GraphSpec。

##### `void AppendU8(std::vector<uint8_t>* out, uint8_t value)`

[`L85`](../include/keel/graph_bin.h#L85)

##### `void AppendU32(std::vector<uint8_t>* out, uint32_t value)`

[`L87`](../include/keel/graph_bin.h#L87)

##### `void AppendU64(std::vector<uint8_t>* out, uint64_t value)`

[`L91`](../include/keel/graph_bin.h#L91)

##### `void AppendF64(std::vector<uint8_t>* out, double value)`

[`L95`](../include/keel/graph_bin.h#L95)

##### `void AppendStr(std::vector<uint8_t>* out, const std::string& text)`

[`L102`](../include/keel/graph_bin.h#L102)

##### `void AppendBool(std::vector<uint8_t>* out, bool value)`

[`L107`](../include/keel/graph_bin.h#L107)

##### `uint8_t DeliveryCode(deploy::Delivery delivery)`

[`L109`](../include/keel/graph_bin.h#L109)

##### `deploy::Delivery DeliveryFromCode(uint8_t code)`

[`L121`](../include/keel/graph_bin.h#L121)

##### `void AppendTypeId(std::vector<uint8_t>* out, const deploy::TypeId& type)`

[`L127`](../include/keel/graph_bin.h#L127)

##### `void AppendQos(std::vector<uint8_t>* out, const Qos& qos)`

[`L133`](../include/keel/graph_bin.h#L133)

##### `void AppendStringList(std::vector<uint8_t>* out, const std::vector<std::string>& items)`

[`L143`](../include/keel/graph_bin.h#L143)

##### `void AppendDeliveryMap(std::vector<uint8_t>* out, const std::map<std::string, deploy::Delivery>& items)`

[`L150`](../include/keel/graph_bin.h#L150)

##### `void AppendTypeMap(std::vector<uint8_t>* out, const std::map<std::string, deploy::TypeId>& items)`

[`L159`](../include/keel/graph_bin.h#L159)

##### `bool SaveGraph(const deploy::GraphSpec& graph, std::vector<uint8_t>* out)`

[`L167`](../include/keel/graph_bin.h#L167)

##### `bool LoadGraph(const uint8_t* data, size_t n, deploy::GraphSpec* graph)`

[`L282`](../include/keel/graph_bin.h#L282)

<a id="const-graph-bin-h"></a>
#### 常量（3）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr char kGraphBinMagicV1[8] = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '1'}` | — | [`L17`](../include/keel/graph_bin.h#L17) |
| `constexpr char kGraphBinMagicV2[8] = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '2'}` | — | [`L18`](../include/keel/graph_bin.h#L18) |
| `constexpr char kGraphBinMagic[8] = {'K', 'E', 'E', 'L', 'B', 'I', 'N', '3'}` | — | [`L19`](../include/keel/graph_bin.h#L19) |

<a id="mod-hsm-h"></a>
### include/keel/hsm.h

[`include/keel/hsm.h`](../include/keel/hsm.h) · 68 行 · 1 函数

> PKCS#11 注钥子集。

<a id="fn-hsm-h"></a>
#### 自由函数（1）

##### `bool TryLoadPkcs11Key(uint8_t* key, size_t key_len)`

[`L17`](../include/keel/hsm.h#L17)

<a id="mod-layout-compat-h"></a>
### include/keel/layout_compat.h

[`include/keel/layout_compat.h`](../include/keel/layout_compat.h) · 64 行 · 2 类 · 1 函数

> 类型布局只允许尾部追加。

<a id="s-keel-fieldlayout"></a>
#### struct keel::FieldLayout

**位置**：[`include/keel/layout_compat.h:11`](../include/keel/layout_compat.h#L11)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L12`](../include/keel/layout_compat.h#L12) |
| `uint64_t offset = 0` | — | [`L13`](../include/keel/layout_compat.h#L13) |
| `uint64_t size = 0` | — | [`L14`](../include/keel/layout_compat.h#L14) |

<a id="s-keel-typelayout"></a>
#### struct keel::TypeLayout

**位置**：[`include/keel/layout_compat.h:17`](../include/keel/layout_compat.h#L17)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L18`](../include/keel/layout_compat.h#L18) |
| `uint64_t size = 0` | — | [`L19`](../include/keel/layout_compat.h#L19) |
| `uint64_t layout_hash = 0` | — | [`L20`](../include/keel/layout_compat.h#L20) |
| `std::vector<FieldLayout> fields` | — | [`L21`](../include/keel/layout_compat.h#L21) |

<a id="fn-layout-compat-h"></a>
#### 自由函数（1）

##### `bool AppendOnlyCompatible(const TypeLayout& older, const TypeLayout& newer, std::string* why)`

[`L24`](../include/keel/layout_compat.h#L24)

<a id="mod-let-epoch-h"></a>
### include/keel/let_epoch.h

[`include/keel/let_epoch.h`](../include/keel/let_epoch.h) · 94 行 · 2 类 · 7 方法 · 1 常量

> 跨进程 LET 的共享逻辑起点。

<a id="s-keel-letepochslot"></a>
#### struct keel::LetEpochSlot

**位置**：[`include/keel/let_epoch.h:17`](../include/keel/let_epoch.h#L17)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::atomic<uint64_t> start_ns` | — | [`L18`](../include/keel/let_epoch.h#L18) |
| `std::atomic<uint32_t> ready` | — | [`L19`](../include/keel/let_epoch.h#L19) |
| `uint32_t reserved` | — | [`L20`](../include/keel/let_epoch.h#L20) |

<a id="c-keel-letepoch"></a>
#### class keel::LetEpoch

**位置**：[`include/keel/let_epoch.h:25`](../include/keel/let_epoch.h#L25)

**方法**

##### `LetEpoch() = default`

[`L27`](../include/keel/let_epoch.h#L27)

##### `LetEpoch(const LetEpoch&) = delete`

[`L28`](../include/keel/let_epoch.h#L28)

##### `LetEpoch& operator=(const LetEpoch&) = delete`

[`L29`](../include/keel/let_epoch.h#L29)

##### `bool OpenOrCreate(std::string* error)`

[`L31`](../include/keel/let_epoch.h#L31)

##### `uint64_t PublishOrWait(uint64_t candidate_ns, uint64_t timeout_ns, std::string* error)`

[`L50`](../include/keel/let_epoch.h#L50)

##### `void Close()`

[`L77`](../include/keel/let_epoch.h#L77)

##### `~LetEpoch()`

[`L86`](../include/keel/let_epoch.h#L86)

<a id="const-let-epoch-h"></a>
#### 常量（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr const char* kLetEpochName = "keel.let.epoch"` | — | [`L23`](../include/keel/let_epoch.h#L23) |

<a id="mod-log-ring-h"></a>
### include/keel/log_ring.h

[`include/keel/log_ring.h`](../include/keel/log_ring.h) · 63 行 · 1 类 · 5 方法

> 固定槽日志环。

<a id="c-keel-logring"></a>
#### class keel::LogRing

**位置**：[`include/keel/log_ring.h:13`](../include/keel/log_ring.h#L13)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr size_t kSlotBytes = 128` | — | [`L15`](../include/keel/log_ring.h#L15) |

**方法**

##### `LogRing(size_t slots, bool enabled)`

[`L17`](../include/keel/log_ring.h#L17)

##### `void SetEnabled(bool enabled)`

[`L21`](../include/keel/log_ring.h#L21)

##### `bool Write(const char* text)`

[`L23`](../include/keel/log_ring.h#L23)

##### `bool Read(std::string* out)`

[`L38`](../include/keel/log_ring.h#L38)

##### `uint64_t dropped() const`

[`L52`](../include/keel/log_ring.h#L52)

<a id="mod-net-byte-relay-h"></a>
### include/keel/net/byte_relay.h

[`include/keel/net/byte_relay.h`](../include/keel/net/byte_relay.h) · 389 行 · 2 类 · 6 方法 · 3 函数

> QUIC / RDMA 跨机转发。

<a id="c-keel-net-quicrelay"></a>
#### class keel::net::QuicRelay

**位置**：[`include/keel/net/byte_relay.h:120`](../include/keel/net/byte_relay.h#L120)

**方法**

##### `~QuicRelay()`

[`L122`](../include/keel/net/byte_relay.h#L122)

##### `bool Start(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::string* error)`

[`L124`](../include/keel/net/byte_relay.h#L124)

##### `void Stop()`

[`L151`](../include/keel/net/byte_relay.h#L151)

<a id="c-keel-net-rdmarelay"></a>
#### class keel::net::RdmaRelay

**位置**：[`include/keel/net/byte_relay.h:304`](../include/keel/net/byte_relay.h#L304)

**方法**

##### `~RdmaRelay()`

[`L306`](../include/keel/net/byte_relay.h#L306)

##### `bool Start(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::string* error)`

[`L308`](../include/keel/net/byte_relay.h#L308)

##### `void Stop()`

[`L329`](../include/keel/net/byte_relay.h#L329)

<a id="fn-net-byte-relay-h"></a>
#### 自由函数（3）

##### `bool BuildRelayLegs(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::vector<UdpRelay::Leg>* legs, std::vector<std::unique_ptr<Subscriber>>* owned, std::string* error)`

[`L28`](../include/keel/net/byte_relay.h#L28)

##### `void PackFrame(const std::string& name, const uint8_t* payload, size_t n, std::vector<uint8_t>* frame)`

[`L85`](../include/keel/net/byte_relay.h#L85)

##### `bool UnpackAndPublish(const std::vector<uint8_t>& buf, std::vector<UdpRelay::Leg>* legs)`

[`L98`](../include/keel/net/byte_relay.h#L98)

<a id="mod-net-quic-h"></a>
### include/keel/net/quic.h

[`include/keel/net/quic.h`](../include/keel/net/quic.h) · 33 行 · 1 类 · 8 方法 · 1 函数

> （无文件头注释）

<a id="c-keel-net-quiclink"></a>
#### class keel::net::QuicLink

**位置**：[`include/keel/net/quic.h:16`](../include/keel/net/quic.h#L16)

**方法**

##### `QuicLink() = default`

[`L18`](../include/keel/net/quic.h#L18)

##### `~QuicLink()`

[`L19`](../include/keel/net/quic.h#L19)

##### `QuicLink(const QuicLink&) = delete`

[`L20`](../include/keel/net/quic.h#L20)

##### `QuicLink& operator=(const QuicLink&) = delete`

[`L21`](../include/keel/net/quic.h#L21)

##### `bool Open(const std::string& bind, const std::string& peer, std::string* error)`

[`L23`](../include/keel/net/quic.h#L23)

##### `bool Send(const void* data, size_t len, bool datagram, std::string* error)`

[`L24`](../include/keel/net/quic.h#L24)

##### `bool Receive(std::vector<uint8_t>* out)`

[`L25`](../include/keel/net/quic.h#L25)

##### `void Close()`

[`L26`](../include/keel/net/quic.h#L26)

<a id="fn-net-quic-h"></a>
#### 自由函数（1）

##### `bool QuicExchange(const deploy::GraphSpec& graph, std::string* error)`

[`L14`](../include/keel/net/quic.h#L14)

latest 用 DATAGRAM，queue 每个通道一条双向流。只在跨机构建里链接。

<a id="mod-net-rdma-h"></a>
### include/keel/net/rdma.h

[`include/keel/net/rdma.h`](../include/keel/net/rdma.h) · 31 行 · 1 类 · 8 方法 · 1 函数

> （无文件头注释）

<a id="c-keel-net-rdmalink"></a>
#### class keel::net::RdmaLink

**位置**：[`include/keel/net/rdma.h:14`](../include/keel/net/rdma.h#L14)

**方法**

##### `RdmaLink() = default`

[`L16`](../include/keel/net/rdma.h#L16)

##### `~RdmaLink()`

[`L17`](../include/keel/net/rdma.h#L17)

##### `RdmaLink(const RdmaLink&) = delete`

[`L18`](../include/keel/net/rdma.h#L18)

##### `RdmaLink& operator=(const RdmaLink&) = delete`

[`L19`](../include/keel/net/rdma.h#L19)

##### `bool Open(const std::string& bind, const std::string& peer, std::string* error)`

[`L21`](../include/keel/net/rdma.h#L21)

##### `bool Send(const void* data, size_t len, std::string* error)`

[`L22`](../include/keel/net/rdma.h#L22)

##### `bool Receive(std::vector<uint8_t>* out)`

[`L23`](../include/keel/net/rdma.h#L23)

##### `void Close()`

[`L24`](../include/keel/net/rdma.h#L24)

<a id="fn-net-rdma-h"></a>
#### 自由函数（1）

##### `bool RdmaSelected(const std::string& peer, std::string* error)`

[`L12`](../include/keel/net/rdma.h#L12)

部署显式选择 RDMA 时才调用。默认 transport 不会进这里。

<a id="mod-net-ros-bridge-h"></a>
### include/keel/net/ros_bridge.h

[`include/keel/net/ros_bridge.h`](../include/keel/net/ros_bridge.h) · 156 行 · 2 类 · 2 方法 · 4 函数

> ROS 2 桥的转发核。

<a id="s-keel-net-rosroute"></a>
#### struct keel::net::RosRoute

**位置**：[`include/keel/net/ros_bridge.h:20`](../include/keel/net/ros_bridge.h#L20)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string channel` | — | [`L21`](../include/keel/net/ros_bridge.h#L21) |
| `std::string topic` | — | [`L22`](../include/keel/net/ros_bridge.h#L22) |
| `std::string type_name` | — | [`L23`](../include/keel/net/ros_bridge.h#L23) |
| `bool outbound = true` | — | [`L24`](../include/keel/net/ros_bridge.h#L24) |
| `size_t payload_bytes = 0` | — | [`L25`](../include/keel/net/ros_bridge.h#L25) |

<a id="s-keel-net-rosbridge"></a>
#### struct keel::net::RosBridge

**位置**：[`include/keel/net/ros_bridge.h:71`](../include/keel/net/ros_bridge.h#L71)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t in_dropped = 0` | — | [`L72`](../include/keel/net/ros_bridge.h#L72) |
| `uint64_t out_frames = 0` | — | [`L73`](../include/keel/net/ros_bridge.h#L73) |

**方法**

##### `bool ForwardOut(const RosRoute& route, const void* payload, size_t len, uint64_t sn, std::vector<uint8_t>* rtps)`

[`L75`](../include/keel/net/ros_bridge.h#L75)

##### `bool ForwardIn(const RosRoute& route, const ParsedMessage& message, std::vector<uint8_t>* keel_bytes)`

[`L97`](../include/keel/net/ros_bridge.h#L97)

<a id="fn-net-ros-bridge-h"></a>
#### 自由函数（4）

##### `bool RosRequestTopic(const std::string& topic)`

[`L28`](../include/keel/net/ros_bridge.h#L28)

##### `std::string RosServiceName(const std::string& topic)`

[`L33`](../include/keel/net/ros_bridge.h#L33)

##### `void ApplyEndpointQos(const EndpointDesc& endpoint, bool* replay_retained, uint64_t* deadline_ns, bool* reliable)`

[`L58`](../include/keel/net/ros_bridge.h#L58)

##### `bool LoadRoutes(const std::string& routes, const std::string& reflect, std::vector<RosRoute>* out, std::string* error)`

[`L126`](../include/keel/net/ros_bridge.h#L126)

<a id="mod-net-rtps-sec-h"></a>
### include/keel/net/rtps_sec.h

[`include/keel/net/rtps_sec.h`](../include/keel/net/rtps_sec.h) · 90 行 · 4 函数 · 3 常量

> DDS Security 子集：RTPS SEC_PREFIX / SEC_BODY / SEC_POSTFIX + 预共享密钥。

<a id="fn-net-rtps-sec-h"></a>
#### 自由函数（4）

##### `bool WrapRtpsSecure(const uint8_t* plain, size_t n, const uint8_t* key, size_t key_len, std::vector<uint8_t>* out)`

[`L20`](../include/keel/net/rtps_sec.h#L20)

##### `bool UnwrapRtpsSecure(const uint8_t* in, size_t n, const uint8_t* key, size_t key_len, std::vector<uint8_t>* plain)`

[`L36`](../include/keel/net/rtps_sec.h#L36)

##### `bool LoadCertKey(const std::string& path, uint8_t* key, size_t key_len)`

[`L59`](../include/keel/net/rtps_sec.h#L59)

有证书文件才走 PKI 子集：用证书字节派生 16 B 钥。完整厂商 PKI 不在本轮。

##### `bool MixPskAndCert(const uint8_t* psk, size_t psk_len, const uint8_t* cert_key, uint8_t* out, size_t out_len)`

[`L79`](../include/keel/net/rtps_sec.h#L79)

<a id="const-net-rtps-sec-h"></a>
#### 常量（3）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr uint8_t kSmSecPrefix = 0x31` | — | [`L16`](../include/keel/net/rtps_sec.h#L16) |
| `constexpr uint8_t kSmSecBody = 0x30` | — | [`L17`](../include/keel/net/rtps_sec.h#L17) |
| `constexpr uint8_t kSmSecPostfix = 0x32` | — | [`L18`](../include/keel/net/rtps_sec.h#L18) |

<a id="mod-net-rtps-session-h"></a>
### include/keel/net/rtps_session.h

[`include/keel/net/rtps_session.h`](../include/keel/net/rtps_session.h) · 741 行 · 6 类 · 33 方法 · 13 函数 · 9 常量

> RTPS 会话。

<a id="s-keel-net-parsedsubmessage"></a>
#### struct keel::net::ParsedSubmessage

**位置**：[`include/keel/net/rtps_session.h:29`](../include/keel/net/rtps_session.h#L29)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint8_t id = 0` | — | [`L30`](../include/keel/net/rtps_session.h#L30) |
| `uint8_t flags = 0` | — | [`L31`](../include/keel/net/rtps_session.h#L31) |
| `uint32_t info_ts_sec = 0` | — | [`L32`](../include/keel/net/rtps_session.h#L32) |
| `uint32_t info_ts_fraction = 0` | — | [`L33`](../include/keel/net/rtps_session.h#L33) |
| `bool has_ts = false` | — | [`L34`](../include/keel/net/rtps_session.h#L34) |
| `uint8_t dst_prefix[12]{}` | — | [`L35`](../include/keel/net/rtps_session.h#L35) |
| `bool has_dst = false` | — | [`L36`](../include/keel/net/rtps_session.h#L36) |
| `uint64_t writer_sn = 0` | — | [`L37`](../include/keel/net/rtps_session.h#L37) |
| `uint32_t writer_id = 0` | — | [`L38`](../include/keel/net/rtps_session.h#L38) |
| `std::vector<uint8_t> payload` | — | [`L39`](../include/keel/net/rtps_session.h#L39) |
| `std::vector<uint8_t> qos_bytes` | — | [`L40`](../include/keel/net/rtps_session.h#L40) |
| `bool inline_qos = false` | — | [`L41`](../include/keel/net/rtps_session.h#L41) |
| `bool qos_rejected = false` | — | [`L42`](../include/keel/net/rtps_session.h#L42) |
| `bool reliable = false` | — | [`L43`](../include/keel/net/rtps_session.h#L43) |
| `uint32_t deadline_ns = 0` | — | [`L44`](../include/keel/net/rtps_session.h#L44) |
| `uint32_t fragment_starting = 0` | — | [`L45`](../include/keel/net/rtps_session.h#L45) |
| `uint16_t fragments_in_sub = 0` | — | [`L46`](../include/keel/net/rtps_session.h#L46) |
| `uint16_t fragment_size = 0` | — | [`L47`](../include/keel/net/rtps_session.h#L47) |
| `uint32_t sample_size = 0` | — | [`L48`](../include/keel/net/rtps_session.h#L48) |
| `uint64_t ack_base = 0` | — | [`L49`](../include/keel/net/rtps_session.h#L49) |
| `uint32_t ack_bits = 0` | — | [`L50`](../include/keel/net/rtps_session.h#L50) |
| `uint64_t hb_first = 0` | — | [`L51`](../include/keel/net/rtps_session.h#L51) |
| `uint64_t hb_last = 0` | — | [`L52`](../include/keel/net/rtps_session.h#L52) |
| `uint64_t gap_start = 0` | — | [`L53`](../include/keel/net/rtps_session.h#L53) |
| `uint64_t gap_base = 0` | — | [`L54`](../include/keel/net/rtps_session.h#L54) |

<a id="s-keel-net-parsedmessage"></a>
#### struct keel::net::ParsedMessage

**位置**：[`include/keel/net/rtps_session.h:57`](../include/keel/net/rtps_session.h#L57)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `rtps::Header header{}` | — | [`L58`](../include/keel/net/rtps_session.h#L58) |
| `std::vector<ParsedSubmessage> submessages` | — | [`L59`](../include/keel/net/rtps_session.h#L59) |
| `uint32_t info_ts_sec = 0` | — | [`L60`](../include/keel/net/rtps_session.h#L60) |
| `bool has_ts = false` | — | [`L61`](../include/keel/net/rtps_session.h#L61) |

<a id="c-keel-net-messagebuilder"></a>
#### class keel::net::MessageBuilder

**位置**：[`include/keel/net/rtps_session.h:112`](../include/keel/net/rtps_session.h#L112)

**方法**

##### `explicit MessageBuilder(const rtps::Header& header)`

[`L114`](../include/keel/net/rtps_session.h#L114)

##### `void InfoTs(uint32_t seconds, uint32_t fraction)`

[`L127`](../include/keel/net/rtps_session.h#L127)

##### `void InfoDst(const uint8_t prefix[12])`

[`L131`](../include/keel/net/rtps_session.h#L131)

##### `void Pad(size_t n)`

[`L134`](../include/keel/net/rtps_session.h#L134)

##### `bool Data(uint64_t sn, const void* payload, size_t len, uint32_t writer_id, uint32_t reader_id = 0)`

[`L136`](../include/keel/net/rtps_session.h#L136)

##### `bool DataQos(uint64_t sn, const void* payload, size_t len, uint32_t writer_id, bool reliable, uint32_t deadline_ns)`

[`L156`](../include/keel/net/rtps_session.h#L156)

只写 reliability 与 deadline。Q 位置位，其余参数不放。

##### `bool DataFrag(uint64_t sn, uint32_t start, uint16_t count, uint16_t frag_size, uint32_t sample, const void* bytes, size_t len, uint32_t writer_id)`

[`L193`](../include/keel/net/rtps_session.h#L193)

##### `void Heartbeat(uint64_t first, uint64_t last, uint32_t writer_id)`

[`L210`](../include/keel/net/rtps_session.h#L210)

##### `void AckNack(uint64_t base, uint32_t num_bits, uint32_t bitmap, uint32_t reader_id, uint32_t writer_id, uint32_t count)`

[`L219`](../include/keel/net/rtps_session.h#L219)

##### `void HeartbeatFrag(uint64_t sn, uint32_t last_frag, uint32_t writer_id)`

[`L243`](../include/keel/net/rtps_session.h#L243)

##### `void Gap(uint64_t start, uint64_t base, uint32_t writer_id)`

[`L251`](../include/keel/net/rtps_session.h#L251)

##### `const std::vector<uint8_t>& bytes() const`

[`L260`](../include/keel/net/rtps_session.h#L260)

<a id="s-keel-net-participantlease"></a>
#### struct keel::net::ParticipantLease

**位置**：[`include/keel/net/rtps_session.h:390`](../include/keel/net/rtps_session.h#L390)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `rtps::ParticipantProxyData proxy` | — | [`L391`](../include/keel/net/rtps_session.h#L391) |
| `uint64_t last_seen_ns = 0` | — | [`L392`](../include/keel/net/rtps_session.h#L392) |

<a id="s-keel-net-endpointdesc"></a>
#### struct keel::net::EndpointDesc

**位置**：[`include/keel/net/rtps_session.h:395`](../include/keel/net/rtps_session.h#L395)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string topic` | — | [`L396`](../include/keel/net/rtps_session.h#L396) |
| `std::string type_name` | — | [`L397`](../include/keel/net/rtps_session.h#L397) |
| `bool writer = false` | — | [`L398`](../include/keel/net/rtps_session.h#L398) |
| `std::string user_data` | — | [`L399`](../include/keel/net/rtps_session.h#L399) |
| `bool has_reliability = false` | — | [`L400`](../include/keel/net/rtps_session.h#L400) |
| `bool reliable = false` | — | [`L401`](../include/keel/net/rtps_session.h#L401) |
| `bool has_durability = false` | — | [`L402`](../include/keel/net/rtps_session.h#L402) |
| `uint32_t durability = 0` | — | [`L403`](../include/keel/net/rtps_session.h#L403) |
| `bool has_deadline = false` | — | [`L404`](../include/keel/net/rtps_session.h#L404) |
| `uint64_t deadline_ns = 0` | — | [`L405`](../include/keel/net/rtps_session.h#L405) |

<a id="c-keel-net-rtpssession"></a>
#### class keel::net::RtpsSession

**位置**：[`include/keel/net/rtps_session.h:424`](../include/keel/net/rtps_session.h#L424)

**方法**

##### `explicit RtpsSession(std::array<uint8_t, 12> prefix, size_t cache_limit = 8, size_t mtu = 1200)`

[`L426`](../include/keel/net/rtps_session.h#L426)

##### `const rtps::Header& header() const`

[`L432`](../include/keel/net/rtps_session.h#L432)

##### `uint64_t match_failures() const`

[`L433`](../include/keel/net/rtps_session.h#L433)

##### `uint64_t send_failures() const`

[`L434`](../include/keel/net/rtps_session.h#L434)

##### `std::vector<uint8_t> Announce(const rtps::ParticipantProxyData& self, uint64_t sn)`

[`L436`](../include/keel/net/rtps_session.h#L436)

##### `void NoteSpdp(const uint8_t* bytes, size_t len, uint64_t now_ns)`

[`L443`](../include/keel/net/rtps_session.h#L443)

##### `size_t Expire(uint64_t now_ns)`

[`L468`](../include/keel/net/rtps_session.h#L468)

##### `size_t participants() const`

[`L483`](../include/keel/net/rtps_session.h#L483)

##### `template <typename Fn> void ForEachParticipant(Fn&& fn) const`

[`L485`](../include/keel/net/rtps_session.h#L485)

##### `void AddLocal(const EndpointDesc& endpoint)`

[`L492`](../include/keel/net/rtps_session.h#L492)

##### `bool NoteRemote(const EndpointDesc& remote)`

[`L495`](../include/keel/net/rtps_session.h#L495)

topic 与 type 都相同才匹配。失败计数，不静默丢。

##### `size_t matches() const`

[`L515`](../include/keel/net/rtps_session.h#L515)

##### `std::vector<uint8_t> WriteReliable(const void* payload, size_t len, uint32_t writer_id)`

[`L518`](../include/keel/net/rtps_session.h#L518)

可靠发送。缓存满返回空（失败），不无限增长。

##### `void OnAck(uint64_t base)`

[`L546`](../include/keel/net/rtps_session.h#L546)

##### `std::vector<uint8_t> GapFor(uint64_t start, uint64_t base, uint32_t writer_id)`

[`L550`](../include/keel/net/rtps_session.h#L550)

##### `bool Reassemble(const ParsedMessage& message, std::vector<uint8_t>* sample)`

[`L556`](../include/keel/net/rtps_session.h#L556)

##### `size_t cached() const`

[`L580`](../include/keel/net/rtps_session.h#L580)

##### `static bool ParseSedpList(const uint8_t* list, size_t list_len, rtps::Endianness endian, EndpointDesc* out)`

[`L583`](../include/keel/net/rtps_session.h#L583)

从 ParameterList 读 topic / type。list 不含封装头。

##### `static bool ParseSedpEndpoint(const std::vector<uint8_t>& payload, EndpointDesc* out)`

[`L672`](../include/keel/net/rtps_session.h#L672)

从 SEDP DATA 载荷读 topic / type。读不到返回 false。

##### `static bool ParseSedpQos(const std::vector<uint8_t>& qos, EndpointDesc* out)`

[`L696`](../include/keel/net/rtps_session.h#L696)

##### `bool TakeSample(const ParsedMessage& message, std::vector<uint8_t>* sample)`

[`L701`](../include/keel/net/rtps_session.h#L701)

取出一条用户样本。DATA 直接交；DATA_FRAG 收齐后交。

<a id="fn-net-rtps-session-h"></a>
#### 自由函数（13）

##### `void StoreU16(uint8_t* p, uint16_t v)`

[`L64`](../include/keel/net/rtps_session.h#L64)

##### `void StoreU32(uint8_t* p, uint32_t v)`

[`L68`](../include/keel/net/rtps_session.h#L68)

##### `void StoreU64(uint8_t* p, uint64_t v)`

[`L71`](../include/keel/net/rtps_session.h#L71)

##### `uint16_t LoadU16(const uint8_t* p)`

[`L74`](../include/keel/net/rtps_session.h#L74)

##### `uint32_t LoadU32(const uint8_t* p)`

[`L77`](../include/keel/net/rtps_session.h#L77)

##### `uint64_t LoadU64(const uint8_t* p)`

[`L82`](../include/keel/net/rtps_session.h#L82)

##### `uint16_t LoadU16Endian(const uint8_t* p, bool little)`

[`L87`](../include/keel/net/rtps_session.h#L87)

##### `uint32_t LoadU32Endian(const uint8_t* p, bool little)`

[`L90`](../include/keel/net/rtps_session.h#L90)

##### `uint64_t LoadU64Endian(const uint8_t* p, bool little)`

[`L95`](../include/keel/net/rtps_session.h#L95)

##### `void StoreSeq(uint8_t* p, uint64_t sn)`

[`L102`](../include/keel/net/rtps_session.h#L102)

RTPS SequenceNumber_t：先 high（int32）再 low（uint32），各自跟随子消息端序。

##### `uint64_t LoadSeq(const uint8_t* p, bool little)`

[`L106`](../include/keel/net/rtps_session.h#L106)

##### `bool ParseMessage(const uint8_t* in, size_t len, ParsedMessage* out)`

[`L277`](../include/keel/net/rtps_session.h#L277)

##### `bool QosCompatible(const EndpointDesc& local, const EndpointDesc& remote)`

[`L408`](../include/keel/net/rtps_session.h#L408)

<a id="const-net-rtps-session-h"></a>
#### 常量（9）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr uint8_t kSmPad = 0x01` | — | [`L19`](../include/keel/net/rtps_session.h#L19) |
| `constexpr uint8_t kSmAckNack = 0x06` | — | [`L20`](../include/keel/net/rtps_session.h#L20) |
| `constexpr uint8_t kSmHeartbeat = 0x07` | — | [`L21`](../include/keel/net/rtps_session.h#L21) |
| `constexpr uint8_t kSmGap = 0x08` | — | [`L22`](../include/keel/net/rtps_session.h#L22) |
| `constexpr uint8_t kSmInfoTs = 0x09` | — | [`L23`](../include/keel/net/rtps_session.h#L23) |
| `constexpr uint8_t kSmInfoDst = 0x0e` | — | [`L24`](../include/keel/net/rtps_session.h#L24) |
| `constexpr uint8_t kSmDataFrag = 0x16` | — | [`L25`](../include/keel/net/rtps_session.h#L25) |
| `constexpr uint8_t kSmNackFrag = 0x12` | — | [`L26`](../include/keel/net/rtps_session.h#L26) |
| `constexpr uint8_t kSmHeartbeatFrag = 0x13` | — | [`L27`](../include/keel/net/rtps_session.h#L27) |

<a id="mod-net-someip-h"></a>
### include/keel/net/someip.h

[`include/keel/net/someip.h`](../include/keel/net/someip.h) · 265 行 · 2 枚举 · 4 类 · 3 方法 · 8 函数 · 6 常量

> SOME/IP 最小集：头、请求/响应/通知、SD 的 Offer/Find/Subscribe/SubscribeAck、 TTL，以及 SOME/IP-TP 分片。

<a id="e-keel-net-someiptype"></a>
#### enum keel::net::SomeipType

**位置**：[`include/keel/net/someip.h:18`](../include/keel/net/someip.h#L18) · **底层类型**：`uint8_t`

**取值**：`kRequest`、`kRequestNoReturn`、`kNotification`、`kResponse`、`kError`

<a id="s-keel-net-someipheader"></a>
#### struct keel::net::SomeipHeader

**位置**：[`include/keel/net/someip.h:21`](../include/keel/net/someip.h#L21)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint16_t service_id = 0` | — | [`L22`](../include/keel/net/someip.h#L22) |
| `uint16_t method_id = 0` | — | [`L23`](../include/keel/net/someip.h#L23) |
| `uint32_t length = 8` | — | [`L24`](../include/keel/net/someip.h#L24) |
| `uint16_t client_id = 0` | — | [`L25`](../include/keel/net/someip.h#L25) |
| `uint16_t session_id = 0` | — | [`L26`](../include/keel/net/someip.h#L26) |
| `uint8_t protocol_version = 1` | — | [`L27`](../include/keel/net/someip.h#L27) |
| `uint8_t interface_version = 1` | — | [`L28`](../include/keel/net/someip.h#L28) |
| `SomeipType type = SomeipType::kRequest` | — | [`L29`](../include/keel/net/someip.h#L29) |
| `uint8_t return_code = 0` | — | [`L30`](../include/keel/net/someip.h#L30) |

<a id="e-keel-net-sdentry"></a>
#### enum keel::net::SdEntry

**位置**：[`include/keel/net/someip.h:97`](../include/keel/net/someip.h#L97) · **底层类型**：`uint8_t`

**取值**：`kFind`、`kOffer`、`kSubscribe`、`kSubscribeAck`

<a id="s-keel-net-someiptpassembly"></a>
#### struct keel::net::SomeipTpAssembly

**位置**：[`include/keel/net/someip.h:141`](../include/keel/net/someip.h#L141)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::vector<uint8_t> bytes` | — | [`L142`](../include/keel/net/someip.h#L142) |
| `bool complete = false` | — | [`L143`](../include/keel/net/someip.h#L143) |

**方法**

##### `bool Push(const uint8_t* in, size_t n)`

[`L145`](../include/keel/net/someip.h#L145)

<a id="s-keel-net-sdphase"></a>
#### struct keel::net::SdPhase

**位置**：[`include/keel/net/someip.h:171`](../include/keel/net/someip.h#L171)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint32_t initial_delay_ms` | — | [`L172`](../include/keel/net/someip.h#L172) |
| `uint32_t repetitions` | — | [`L173`](../include/keel/net/someip.h#L173) |
| `uint32_t period_ms` | — | [`L174`](../include/keel/net/someip.h#L174) |

<a id="s-keel-net-someipendpoint"></a>
#### struct keel::net::SomeipEndpoint

**位置**：[`include/keel/net/someip.h:179`](../include/keel/net/someip.h#L179)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint16_t service_id = 0` | — | [`L180`](../include/keel/net/someip.h#L180) |
| `uint16_t method_id = 0` | — | [`L181`](../include/keel/net/someip.h#L181) |
| `uint16_t event_id = 0` | — | [`L182`](../include/keel/net/someip.h#L182) |
| `size_t payload_bytes = 0` | — | [`L183`](../include/keel/net/someip.h#L183) |
| `bool offered = false` | — | [`L184`](../include/keel/net/someip.h#L184) |
| `bool subscribed = false` | — | [`L185`](../include/keel/net/someip.h#L185) |
| `uint64_t unknown_service = 0` | — | [`L186`](../include/keel/net/someip.h#L186) |
| `uint64_t bad_length = 0` | — | [`L187`](../include/keel/net/someip.h#L187) |
| `uint32_t sd_ttl_s = 3` | — | [`L189`](../include/keel/net/someip.h#L189) |
| `bool subscribe_acked = false` | — | [`L190`](../include/keel/net/someip.h#L190) |

**方法**

##### `bool Start(std::string* error) const`

[`L192`](../include/keel/net/someip.h#L192)

##### `bool OnMessage(const uint8_t* in, size_t n, std::vector<uint8_t>* response)`

[`L202`](../include/keel/net/someip.h#L202)

<a id="fn-net-someip-h"></a>
#### 自由函数（8）

##### `void StoreBe16(uint8_t* p, uint16_t v)`

[`L33`](../include/keel/net/someip.h#L33)

##### `void StoreBe32(uint8_t* p, uint32_t v)`

[`L37`](../include/keel/net/someip.h#L37)

##### `uint16_t LoadBe16(const uint8_t* p)`

[`L40`](../include/keel/net/someip.h#L40)

##### `uint32_t LoadBe32(const uint8_t* p)`

[`L43`](../include/keel/net/someip.h#L43)

##### `bool EncodeSomeip(const SomeipHeader& header, const void* payload, size_t len, std::vector<uint8_t>* out)`

[`L52`](../include/keel/net/someip.h#L52)

##### `bool DecodeSomeip(const uint8_t* in, size_t n, SomeipHeader* header, const uint8_t** payload, size_t* payload_len)`

[`L75`](../include/keel/net/someip.h#L75)

##### `bool EncodeSomeipTp(const SomeipHeader& header, const void* payload, size_t len, std::vector<std::vector<uint8_t>>* frames)`

[`L104`](../include/keel/net/someip.h#L104)

##### `SdPhase FixedSdPhase()`

[`L177`](../include/keel/net/someip.h#L177)

<a id="const-net-someip-h"></a>
#### 常量（6）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr uint16_t kSomeipSdPort = 30490` | — | [`L14`](../include/keel/net/someip.h#L14) |
| `constexpr size_t kSomeipHeaderBytes = 16` | — | [`L15`](../include/keel/net/someip.h#L15) |
| `constexpr size_t kSomeipMaxDatagram = 1400` | — | [`L16`](../include/keel/net/someip.h#L16) |
| `constexpr uint8_t kSomeipTpFlag = 0x20` | — | [`L47`](../include/keel/net/someip.h#L47) |
| `constexpr size_t kSomeipTpHeaderBytes = 4` | — | [`L48`](../include/keel/net/someip.h#L48) |
| `constexpr size_t kSomeipTpChunk = ((kSomeipMaxDatagram - kSomeipHeaderBytes - kSomeipTpHeaderBytes) / 16) * 16` | — | [`L49`](../include/keel/net/someip.h#L49) |

<a id="mod-net-transport-h"></a>
### include/keel/net/transport.h

[`include/keel/net/transport.h`](../include/keel/net/transport.h) · 18 行 · 1 类 · 4 方法

> L1 字节传输。

<a id="c-keel-net-itransport"></a>
#### class keel::net::ITransport

**位置**：[`include/keel/net/transport.h:10`](../include/keel/net/transport.h#L10)

**方法**

##### `virtual ~ITransport() = default`

[`L12`](../include/keel/net/transport.h#L12)

##### `virtual bool Send(const void* data, size_t len) = 0`

[`L13`](../include/keel/net/transport.h#L13)

##### `virtual bool Receive(void* data, size_t cap, size_t* out_len) = 0`

[`L14`](../include/keel/net/transport.h#L14)

##### `virtual uint64_t drops() const = 0`

[`L15`](../include/keel/net/transport.h#L15)

<a id="mod-net-udp-h"></a>
### include/keel/net/udp.h

[`include/keel/net/udp.h`](../include/keel/net/udp.h) · 42 行 · 1 类 · 14 方法

> UDP 传输。

<a id="c-keel-net-udptransport"></a>
#### class keel::net::UdpTransport

**位置**：[`include/keel/net/udp.h:12`](../include/keel/net/udp.h#L12) · **继承**：`: public ITransport`

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr size_t kMaxDatagram = 8192` | — | [`L33`](../include/keel/net/udp.h#L33) |

**方法**

##### `UdpTransport() = default`

[`L14`](../include/keel/net/udp.h#L14)

##### `~UdpTransport() override`

[`L15`](../include/keel/net/udp.h#L15)

##### `UdpTransport(const UdpTransport&) = delete`

[`L17`](../include/keel/net/udp.h#L17)

##### `UdpTransport& operator=(const UdpTransport&) = delete`

[`L18`](../include/keel/net/udp.h#L18)

##### `bool Bind(const std::string& host, uint16_t port, std::string* error)`

[`L20`](../include/keel/net/udp.h#L20)

##### `bool Connect(const std::string& host, uint16_t port, std::string* error)`

[`L21`](../include/keel/net/udp.h#L21)

##### `uint16_t local_port() const`

[`L22`](../include/keel/net/udp.h#L22)

##### `bool Send(const void* data, size_t len) override`

[`L24`](../include/keel/net/udp.h#L24)

##### `bool Receive(void* data, size_t cap, size_t* out_len) override`

[`L25`](../include/keel/net/udp.h#L25)

##### `bool SendRaw(const void* data, size_t len)`

[`L27`](../include/keel/net/udp.h#L27)

不带 4 B 长度前缀。RTPS / ROS 2 / DDS 线格式必须走这条。

##### `bool ReceiveRaw(void* data, size_t cap, size_t* out_len)`

[`L28`](../include/keel/net/udp.h#L28)

##### `uint64_t drops() const override`

[`L29`](../include/keel/net/udp.h#L29)

##### `int fd() const`

[`L30`](../include/keel/net/udp.h#L30)

##### `bool WaitReadable(int timeout_ms) const`

[`L31`](../include/keel/net/udp.h#L31)

<a id="mod-net-udp-relay-h"></a>
### include/keel/net/udp_relay.h

[`include/keel/net/udp_relay.h`](../include/keel/net/udp_relay.h) · 505 行 · 2 类 · 11 方法

> 进程外的 UDP 转发。

<a id="c-keel-net-udprelay"></a>
#### class keel::net::UdpRelay

**位置**：[`include/keel/net/udp_relay.h:27`](../include/keel/net/udp_relay.h#L27)

**嵌套类型**

| 类型 | 位置 |
| --- | --- |
| [`struct keel::net::UdpRelay::Leg`](#s-keel-net-udprelay-leg) | [`L29`](../include/keel/net/udp_relay.h#L29) |

**方法**

##### `~UdpRelay()`

[`L36`](../include/keel/net/udp_relay.h#L36)

##### `UdpRelay(const UdpRelay&) = delete`

[`L38`](../include/keel/net/udp_relay.h#L38)

##### `UdpRelay& operator=(const UdpRelay&) = delete`

[`L39`](../include/keel/net/udp_relay.h#L39)

##### `UdpRelay() = default`

[`L40`](../include/keel/net/udp_relay.h#L40)

##### `bool Start(const std::string& bind, const std::string& peer, std::vector<Leg> legs, std::string* error)`

[`L42`](../include/keel/net/udp_relay.h#L42)

##### `bool Start(const deploy::GraphSpec& graph, runtime::Runtime& runtime, std::string* error)`

[`L68`](../include/keel/net/udp_relay.h#L68)

##### `void Stop()`

[`L152`](../include/keel/net/udp_relay.h#L152)

##### `bool Connect(const std::string& peer, std::string* error)`

[`L161`](../include/keel/net/udp_relay.h#L161)

##### `uint64_t drops() const`

[`L170`](../include/keel/net/udp_relay.h#L170)

##### `uint16_t local_port() const`

[`L171`](../include/keel/net/udp_relay.h#L171)

##### `void set_drop_every(uint32_t n)`

[`L172`](../include/keel/net/udp_relay.h#L172)

<a id="s-keel-net-udprelay-leg"></a>
##### struct keel::net::UdpRelay::Leg

**位置**：[`include/keel/net/udp_relay.h:29`](../include/keel/net/udp_relay.h#L29)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::string name` | — | [`L30`](../include/keel/net/udp_relay.h#L30) |
| `Publisher* ingress = nullptr` | — | [`L31`](../include/keel/net/udp_relay.h#L31) |
| `Subscriber* egress = nullptr` | — | [`L32`](../include/keel/net/udp_relay.h#L32) |
| `bool reliable = false` | — | [`L33`](../include/keel/net/udp_relay.h#L33) |

<a id="mod-net-uds-registry-h"></a>
### include/keel/net/uds_registry.h

[`include/keel/net/uds_registry.h`](../include/keel/net/uds_registry.h) · 123 行 · 1 类 · 5 方法

> 同机动态发现：Unix 域套接字。

<a id="c-keel-net-udsregistry"></a>
#### class keel::net::UdsRegistry

**位置**：[`include/keel/net/uds_registry.h:17`](../include/keel/net/uds_registry.h#L17)

**方法**

##### `~UdsRegistry()`

[`L19`](../include/keel/net/uds_registry.h#L19)

##### `bool Listen(const std::string& path, std::string* error)`

[`L21`](../include/keel/net/uds_registry.h#L21)

##### `void Stop()`

[`L47`](../include/keel/net/uds_registry.h#L47)

##### `static bool Register(const std::string& path, const std::string& name)`

[`L58`](../include/keel/net/uds_registry.h#L58)

##### `static bool Find(const std::string& path, const std::string& name)`

[`L62`](../include/keel/net/uds_registry.h#L62)

<a id="mod-pal-qnx-clock-h"></a>
### include/keel/pal/qnx/clock.h

[`include/keel/pal/qnx/clock.h`](../include/keel/pal/qnx/clock.h) · 3 行

> QNX PAL 骨架：无 SDP 时不参与 Linux 构建。

本文件没有新增公开声明。

<a id="mod-param-2pc-h"></a>
### include/keel/param_2pc.h

[`include/keel/param_2pc.h`](../include/keel/param_2pc.h) · 216 行 · 1 枚举 · 1 类 · 6 函数

> 同机参数两阶段提交。

<a id="e-keel-param2pcphase"></a>
#### enum keel::Param2pcPhase

**位置**：[`include/keel/param_2pc.h:75`](../include/keel/param_2pc.h#L75) · **底层类型**：`uint8_t`

**取值**：`kPrepare`、`kCommit`、`kAbort`

<a id="s-keel-param2pcparticipant"></a>
#### struct keel::Param2pcParticipant

**位置**：[`include/keel/param_2pc.h:78`](../include/keel/param_2pc.h#L78)

一个进程上的参数参与者。Prepare 只记下意图，Commit 才发布，Abort 恢复旧值。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `ParamSet* set = nullptr` | — | [`L79`](../include/keel/param_2pc.h#L79) |
| `bool prepared = false` | — | [`L80`](../include/keel/param_2pc.h#L80) |
| `bool committed = false` | — | [`L81`](../include/keel/param_2pc.h#L81) |
| `std::string key` | — | [`L82`](../include/keel/param_2pc.h#L82) |
| `double value = 0` | — | [`L83`](../include/keel/param_2pc.h#L83) |
| `double previous = 0` | — | [`L84`](../include/keel/param_2pc.h#L84) |

<a id="fn-param-2pc-h"></a>
#### 自由函数（6）

##### `bool ParamWriteAllowed(const ParamSet& set, const std::string& key, double value)`

[`L17`](../include/keel/param_2pc.h#L17)

##### `bool RestoreParam(ParamSet& set, const std::string& key, double previous)`

[`L30`](../include/keel/param_2pc.h#L30)

##### `Status CommitParams(const std::vector<ParamSet*>& sets, const std::string& key, double value, uint64_t deadline_ns, uint64_t now_ns, ParamClock clock = nullptr)`

[`L37`](../include/keel/param_2pc.h#L37)

now_ns 在准备阶段看一次。clock 非空时，提交前再看一次；超时则一个都不改。

##### `bool EncodeParam2pc(std::vector<uint8_t>* out, Param2pcPhase phase, const std::string& key, double value)`

[`L87`](../include/keel/param_2pc.h#L87)

##### `size_t ServeParam2pc(Param2pcParticipant* part, const void* req, size_t n, void* out, size_t cap)`

[`L101`](../include/keel/param_2pc.h#L101)

##### `Status CommitParamsRemote(const std::vector<ServiceClient*>& clients, const std::string& key, double value, uint64_t deadline_ns, uint64_t now_ns)`

[`L158`](../include/keel/param_2pc.h#L158)

经 ServiceClient::Call 做准备、提交。失败时对已经准备或已经提交的对端发 Abort。

<a id="alias-param-2pc-h"></a>
#### 类型别名（1）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using ParamClock = uint64_t (*)()` | — | [`L28`](../include/keel/param_2pc.h#L28) |

<a id="mod-pool-h"></a>
### include/keel/pool.h

[`include/keel/pool.h`](../include/keel/pool.h) · 126 行 · 1 类 · 7 方法 · 1 函数

> 吞吐用的有界 work-stealing 池。

<a id="c-keel-workpool"></a>
#### class keel::WorkPool

**位置**：[`include/keel/pool.h:21`](../include/keel/pool.h#L21)

**类型别名**

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `using Task = std::function<void()>` | — | [`L23`](../include/keel/pool.h#L23) |

**方法**

##### `WorkPool(size_t workers, size_t queue_limit)`

[`L25`](../include/keel/pool.h#L25)

##### `~WorkPool()`

[`L33`](../include/keel/pool.h#L33)

##### `WorkPool(const WorkPool&) = delete`

[`L35`](../include/keel/pool.h#L35)

##### `WorkPool& operator=(const WorkPool&) = delete`

[`L36`](../include/keel/pool.h#L36)

##### `bool Submit(Task task)`

[`L38`](../include/keel/pool.h#L38)

##### `void Stop()`

[`L53`](../include/keel/pool.h#L53)

##### `uint64_t rejected() const`

[`L68`](../include/keel/pool.h#L68)

<a id="fn-pool-h"></a>
#### 自由函数（1）

##### `bool GraphUsesPool(const deploy::GraphSpec& graph)`

[`L119`](../include/keel/pool.h#L119)

<a id="mod-rec-rotate-h"></a>
### include/keel/rec_rotate.h

[`include/keel/rec_rotate.h`](../include/keel/rec_rotate.h) · 24 行 · 1 类 · 1 方法

> （无文件头注释）

<a id="s-keel-recrotate"></a>
#### struct keel::RecRotate

**位置**：[`include/keel/rec_rotate.h:9`](../include/keel/rec_rotate.h#L9)

独立录制进程按 max_bytes 轮转。0 = 不轮转。核心 Recorder 不调用这里。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint64_t max_bytes = 0` | — | [`L10`](../include/keel/rec_rotate.h#L10) |
| `uint64_t written = 0` | — | [`L11`](../include/keel/rec_rotate.h#L11) |
| `uint32_t part = 0` | — | [`L12`](../include/keel/rec_rotate.h#L12) |

**方法**

##### `bool Admit(size_t bytes)`

[`L14`](../include/keel/rec_rotate.h#L14)

<a id="mod-rtps-h"></a>
### include/keel/rtps.h

[`include/keel/rtps.h`](../include/keel/rtps.h) · 1536 行 · 1 枚举 · 7 类 · 37 函数 · 53 常量

> Keel 的 RTPS 线格式（最小子集）：20 字节 Header + 一个 DATA 子消息 + SPDP 公告。

<a id="e-keel-rtps-endianness"></a>
#### enum keel::rtps::Endianness

**位置**：[`include/keel/rtps.h:187`](../include/keel/rtps.h#L187) · **底层类型**：`uint8_t`

子消息内容的端序，也是 flags 的 E 位（§9.4.5.1.2：E=0 大端，E=1 小端）。

**取值**：`kBig`、`kLittle`

<a id="s-keel-rtps-header"></a>
#### struct keel::rtps::Header

**位置**：[`include/keel/rtps.h:303`](../include/keel/rtps.h#L303)

RTPS 2.3 的 20 字节头。注意：4 字节 magic 是常量，不占结构体存储；结构体
只装 magic 之后的 16 字节字段（version 2 + vendorId 2 + guidPrefix 12），
线上写出的整段头仍是 20 字节（kHeaderSize）。

头里**没有多字节整数**：version 是 {major, minor} 两个 octet，vendorId 是
2 个 octet，guidPrefix 是 12 个 octet。整段头因此不存在端序选择：无论对端
按大端还是小端解释，字节位置都一样。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr char kMagic[4] = {'R', 'T', 'P', 'S'}` | — | [`L304`](../include/keel/rtps.h#L304) |
| `uint8_t protocol_version_major = 2` | 协议版本。默认 2.3；ParseData 只接受 major == 2 的报文。 | [`L307`](../include/keel/rtps.h#L307) |
| `uint8_t protocol_version_minor = 3` | — | [`L308`](../include/keel/rtps.h#L308) |
| `std::array<uint8_t, 2> vendor_id{{0x01, 0xF0}}` | VendorId_t（2 字节）。0x01F0 是**未注册的占位值**：0x01xx 是 OMG 分配的<br>厂商块，接真 DDS 之前必须换成正式分配值（它不是互通的前提，但会出现在<br>对端的日志和发现数据里）。§9.3.1.5 还要求 guidPrefix 前 2 字节等于<br>vendorId；本文件不强制（Header 由调用方填），只在文档里提醒。 | [`L314`](../include/keel/rtps.h#L314) |
| `std::array<uint8_t, 12> guid_prefix{}` | GuidPrefix_t（12 字节）。0 不是合法部署值：同一个 DDS 域里必须唯一。 | [`L317`](../include/keel/rtps.h#L317) |

<a id="s-keel-rtps-encapsulation"></a>
#### struct keel::rtps::Encapsulation

**位置**：[`include/keel/rtps.h:349`](../include/keel/rtps.h#L349)

serializedPayload 开头的 4 字节封装头。

线序：[0..1] = scheme（**永远大端**，它自己就是端序的自描述），
      [2..3] = options（同样大端）。

scheme 取值（DDS-XTypes 1.3 §7.6.3.1.2 / RTPS 2.3 §10.5）：
  CDR_BE     0x0000      PL_CDR_BE   0x0002
  CDR_LE     0x0001      PL_CDR_LE   0x0003
  CDR2_BE    0x0010      CDR2_LE     0x0011
0x0001 是 **CDR_LE**（经典 CDR 小端），不是 PL_CDR_LE；任务书草稿把 0x0001
注释成 PL_CDR_LE 是笔误。CdrBridge 产出的是纯 CDR 载荷，所以这里配 0x0001。

options 在 XCDR2 里低 2 位表示尾部 padding 字节数；XCDR1 发送方写 0。
本子集只写 0，读取时不解释 options（只原样回填）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `static constexpr size_t kSize = 4` | — | [`L350`](../include/keel/rtps.h#L350) |
| `static constexpr uint16_t kCdrBe = 0x0000` | — | [`L352`](../include/keel/rtps.h#L352) |
| `static constexpr uint16_t kCdrLe = 0x0001` | — | [`L353`](../include/keel/rtps.h#L353) |
| `static constexpr uint16_t kPlCdrBe = 0x0002` | — | [`L354`](../include/keel/rtps.h#L354) |
| `static constexpr uint16_t kPlCdrLe = 0x0003` | — | [`L355`](../include/keel/rtps.h#L355) |
| `static constexpr uint16_t kCdr2Be = 0x0010` | — | [`L356`](../include/keel/rtps.h#L356) |
| `static constexpr uint16_t kCdr2Le = 0x0011` | — | [`L357`](../include/keel/rtps.h#L357) |
| `uint16_t scheme = kCdrLe` | — | [`L359`](../include/keel/rtps.h#L359) |
| `uint16_t options = 0` | — | [`L360`](../include/keel/rtps.h#L360) |

<a id="s-keel-rtps-duration"></a>
#### struct keel::rtps::Duration

**位置**：[`include/keel/rtps.h:396`](../include/keel/rtps.h#L396)

RTPS `Duration_t`（§9.3.2）：{int32 seconds, uint32 fraction}，fraction 的
单位是 2^-32 秒。`DURATION_INFINITE = {0x7FFFFFFF, 0xFFFFFFFF}`。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `int32_t seconds = 0` | — | [`L397`](../include/keel/rtps.h#L397) |
| `uint32_t fraction = 0` | — | [`L398`](../include/keel/rtps.h#L398) |

<a id="s-keel-rtps-locator"></a>
#### struct keel::rtps::Locator

**位置**：[`include/keel/rtps.h:454`](../include/keel/rtps.h#L454)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `int32_t kind = kLocatorKindUdpV4` | — | [`L455`](../include/keel/rtps.h#L455) |
| `uint32_t port = 0` | — | [`L456`](../include/keel/rtps.h#L456) |
| `std::array<uint8_t, 16> address{}` | — | [`L457`](../include/keel/rtps.h#L457) |

<a id="s-keel-rtps-participantproxydata"></a>
#### struct keel::rtps::ParticipantProxyData

**位置**：[`include/keel/rtps.h:484`](../include/keel/rtps.h#L484)

DDS `ParticipantBuiltinTopicData` / RTPS `ParticipantProxy` 在本子集里的线
表示：每个字段对应 ParameterList 里的一个 PID（注释里写的是 PID 与规范位置）。
编码 / 解码见 SerializeSpdpParameterList / ParseSpdpParameterList。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `std::array<uint8_t, 12> guid_prefix{}` | PID_PARTICIPANT_GUID(0x0050) 的前 12 字节；线上还要接 ENTITYID_PARTICIPANT。<br>§9.3.1.5 要求前 2 字节等于 vendorId，并且同一域内唯一。 | [`L487`](../include/keel/rtps.h#L487) |
| `uint32_t domain_id = 0` | PID_DOMAIN_ID(0x000f)：DomainId_t = uint32。 | [`L490`](../include/keel/rtps.h#L490) |
| `Duration lease_duration = kDefaultLeaseDuration` | PID_PARTICIPANT_LEASE_DURATION(0x0002)：Duration_t。对端超过这个时间<br>没再收到公告，就认为本 participant 掉线。 | [`L494`](../include/keel/rtps.h#L494) |
| `uint32_t available_builtin_endpoints = kBuiltinEndpointSetSpdp` | PID_BUILTIN_ENDPOINT_SET(0x0058)：BuiltinEndpointSet_t 位图。 | [`L497`](../include/keel/rtps.h#L497) |
| `uint8_t protocol_version_major = 2` | PID_PROTOCOL_VERSION(0x0015)：ProtocolVersion_t = {octet, octet}。 | [`L500`](../include/keel/rtps.h#L500) |
| `uint8_t protocol_version_minor = 3` | — | [`L501`](../include/keel/rtps.h#L501) |
| `std::array<uint8_t, 2> vendor_id{{0x01, 0xF0}}` | PID_VENDORID(0x0016)：VendorId_t = 2 octet。 | [`L504`](../include/keel/rtps.h#L504) |
| `bool expects_inline_qos = false` | PID_EXPECTS_INLINE_QOS(0x0043)：boolean。为 false 时不写进列表——它的<br>默认值就是 false（§9.6.2.2 表 9.19），省 8 字节。 | [`L508`](../include/keel/rtps.h#L508) |
| `std::optional<Locator> metatraffic_unicast_locator` | PID_METATRAFFIC_UNICAST_LOCATOR(0x0032)：对端往这里发 SEDP。 | [`L511`](../include/keel/rtps.h#L511) |
| `std::optional<Locator> default_unicast_locator` | PID_DEFAULT_UNICAST_LOCATOR(0x0031)：对端往这里发用户数据。 | [`L514`](../include/keel/rtps.h#L514) |

<a id="s-keel-rtps-datasubmessage"></a>
#### struct keel::rtps::DataSubmessage

**位置**：[`include/keel/rtps.h:547`](../include/keel/rtps.h#L547)

一个 DATA 子消息的可写 / 可读视图。

payload 指向 **serializedPayload**：它已经包含 4 字节封装头（用
SerializeEncapsulatedPayload 从裸 CDR 拼出来）。payload_len == 0 表示没有
载荷（D=0，例如 dispose / 心跳式空 DATA）；payload == nullptr 且
payload_len != 0 是参数错误。

sequence_number 是 SequenceNumber_t 的 64 位值。规范把它描述成
{int32 high, uint32 low}，但按 E 位整体编码后等价于一个 64 位整数：
小端写 low 在前，大端写 high 在前。本文件按 64 位整数处理，不拆高低位。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint32_t reader_id = kEntityIdUnknown` | EntityId_t（4 个不透明字节，大端打包）；0 == ENTITYID_UNKNOWN。 | [`L549`](../include/keel/rtps.h#L549) |
| `uint32_t writer_id = kEntityIdUnknown` | — | [`L550`](../include/keel/rtps.h#L550) |
| `uint64_t sequence_number = 0` | — | [`L551`](../include/keel/rtps.h#L551) |
| `const void* payload = nullptr` | — | [`L552`](../include/keel/rtps.h#L552) |
| `size_t payload_len = 0` | — | [`L553`](../include/keel/rtps.h#L553) |
| `Endianness endian = Endianness::kLittle` | 子消息内容的端序，写进 flags 的 E 位，并决定 octetsToNextHeader /<br>extraFlags / octetsToInlineQos / writerSN 的字节序。与 payload 内部<br>封装头声明的 CDR 端序**互相独立**（一个是 RTPS 封装，一个是 CDR 本体）。 | [`L558`](../include/keel/rtps.h#L558) |

<a id="s-keel-rtps-parameterview"></a>
#### struct keel::rtps::ParameterView

**位置**：[`include/keel/rtps.h:596`](../include/keel/rtps.h#L596)

ParseParameter 的结果。value 指向输入缓冲内部，生命周期由调用方保证；
next 是下一个参数的起点（= offset + 4 + 4 字节对齐后的 length）。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `uint16_t pid = 0` | — | [`L597`](../include/keel/rtps.h#L597) |
| `uint16_t length = 0` | 线上 length 原值（规范要求是 4 的倍数） | [`L598`](../include/keel/rtps.h#L598) |
| `const uint8_t* value = nullptr` | — | [`L599`](../include/keel/rtps.h#L599) |
| `size_t next = 0` | — | [`L600`](../include/keel/rtps.h#L600) |

<a id="fn-rtps-h"></a>
#### 自由函数（37）

##### `constexpr uint32_t MakeEntityId(uint8_t key0, uint8_t key1, uint8_t key2, uint8_t kind) noexcept`

[`L198`](../include/keel/rtps.h#L198)

把 4 个线序字节（key0,key1,key2,kind）打包成 DataSubmessage 用的 uint32。
例：MakeEntityId(0x00, 0x00, 0x01, 0x02) == 0x00000102，线上字节 00 00 01 02。

##### `constexpr std::array<uint8_t, kEntityIdSize> EntityIdBytes(uint32_t entity_id) noexcept`

[`L204`](../include/keel/rtps.h#L204)

MakeEntityId 的逆：按 b0..b3 的顺序返回 4 个线序字节。

##### `constexpr uint32_t SpdpMulticastPort(uint32_t domain_id) noexcept`

[`L267`](../include/keel/rtps.h#L267)

SPDP_WELL_KNOWN_MULTICAST_PORT = PB + DG * domainId + d0（§9.6.1.3）。
返回 uint32_t：domainId 大到端口越过 65535 时由调用方处理（DDS 的合法
domainId 范围远小于那个）。

##### `constexpr uint32_t SpdpUnicastPort(uint32_t domain_id, uint32_t participant_id) noexcept`

[`L273`](../include/keel/rtps.h#L273)

SPDP_WELL_KNOWN_UNICAST_PORT = PB + DG * domainId + d1 + PG * participantId。

##### `constexpr uint32_t UserMulticastPort(uint32_t domain_id) noexcept`

[`L280`](../include/keel/rtps.h#L280)

用户流量（SEDP / 用户数据）的多播端口 = PB + DG * domainId + d2。

##### `constexpr uint32_t UserUnicastPort(uint32_t domain_id, uint32_t participant_id) noexcept`

[`L286`](../include/keel/rtps.h#L286)

用户流量的单播端口 = PB + DG * domainId + d3 + PG * participantId。

##### `constexpr bool IsInfiniteDuration(const Duration& duration) noexcept`

[`L415`](../include/keel/rtps.h#L415)

0x7FFFFFFF 秒及以上按 DURATION_INFINITE 处理（与生态实现一致）。

##### `constexpr uint64_t DurationToNanoseconds(const Duration& duration) noexcept`

[`L420`](../include/keel/rtps.h#L420)

Duration_t → 纳秒。无穷 / 负数返回 uint64 最大值（饱和）。

##### `constexpr Duration DurationFromNanoseconds(uint64_t nanoseconds) noexcept`

[`L430`](../include/keel/rtps.h#L430)

纳秒 → Duration_t（四舍五入到 2^-32 秒）。超过可表示范围返回 DURATION_INFINITE。

##### `constexpr Locator MakeUdpV4Locator(uint32_t port, uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept`

[`L469`](../include/keel/rtps.h#L469)

造一个 UDPv4 locator：address 前 12 字节为 0，后 4 字节是 a.b.c.d。

##### `size_t DataFrameSize(const DataSubmessage& data) noexcept`

[`L563`](../include/keel/rtps.h#L563)

一帧（Header + DATA）的字节数；参数非法返回 0。与 SerializeData 的返回值一致，
便于调用方在不写的情况下先算缓冲大小。

##### `size_t SerializeData(void* out, size_t cap, const Header& header, const DataSubmessage& data, const char** error = nullptr) noexcept`

[`L568`](../include/keel/rtps.h#L568)

写 Header + DATA。返回整帧字节数；失败返回 0 且不写 out。
失败原因（可选，静态字符串）：out 为空、version.major != 2、payload 与
payload_len 不自洽、尺寸溢出、cap 不足。out 与 payload 不得重叠。

##### `bool ParseData(const void* in, size_t len, Header* header, DataSubmessage* data, const char** error = nullptr) noexcept`

[`L576`](../include/keel/rtps.h#L576)

解析 Header + DATA。成功返回 true；失败返回 false 且不写 header / data。
只接受「Header + 恰好一个 DATA」；以下都明确拒绝（原因写 error）：
magic 不符、major != 2、不是 DATA、Q=1、D=1&&K=1、K=1、extraFlags != 0、
octetsToInlineQos &lt; 16 或不是 4 的倍数、长度不自洽（截断 / 尾部多余字节）、
D=1 但载荷装不下封装头、D=0 却带了载荷。

##### `size_t ParameterSize(size_t value_len) noexcept`

[`L585`](../include/keel/rtps.h#L585)

一个参数（PID + length + value）在线上占的字节数 = 4 + 4 字节对齐后的 value
长度。value 超过 0xFFFC（length 字段能表示的最大 4 的倍数）时返回 0。

##### `size_t SerializeParameter(void* out, size_t cap, uint16_t pid, const void* value, size_t value_len, Endianness endian) noexcept`

[`L591`](../include/keel/rtps.h#L591)

写一个参数：PID(2) + length(2) + value + 0 填充到 4 的倍数。length **含填充**
（§9.4.2.11：每个 PID 都从 4 字节边界开始，所以 length 恒为 4 的倍数）。
返回写出的字节数；失败（out 空 / cap 不足 / value 空但 len 非 0 / len 过大）
返回 0 且**一个字节都不写**。

##### `bool ParseParameter(const void* list, size_t list_len, size_t offset, Endianness endian, ParameterView* view) noexcept`

[`L605`](../include/keel/rtps.h#L605)

从 ParameterList 的 offset 处读一个参数头；以下都返回 false 且不写 view：
指针为空、offset 处不足 4 字节、length 指到列表外。不解释 PID。

##### `size_t SpdpParameterListSize(const ParticipantProxyData& proxy) noexcept`

[`L609`](../include/keel/rtps.h#L609)

ParticipantProxy 的 ParameterList 字节数（含 PID_SENTINEL）；失败返回 0。

##### `size_t SerializeSpdpParameterList(void* out, size_t cap, const ParticipantProxyData& proxy, Endianness endian, const char** error = nullptr) noexcept`

[`L613`](../include/keel/rtps.h#L613)

写 ParticipantProxy 的 ParameterList（含 sentinel）。返回字节数；失败返回 0
且不写 out。endian 决定 PID / length / 数值的字节序（PL_CDR_LE → kLittle）。

##### `bool ParseSpdpParameterList(const void* in, size_t len, ParticipantProxyData* proxy, Endianness endian, const char** error = nullptr) noexcept`

[`L625`](../include/keel/rtps.h#L625)

解析 ParticipantProxy 的 ParameterList。规则：
  * 必须以 PID_SENTINEL 结束，否则拒绝（没有 sentinel = 截断）；
  * 缺失的 PID 保留默认值（§9.6.2.2：「if a ParameterId is expected but not
    present, the protocol will assume the default value」）；
  * PID_PARTICIPANT_GUID 必须存在（它是 participant 的身份，也是 DATA 的 key）；
  * 未知 PID：bit 0x4000（must-understand）置位则拒绝，否则跳过（表 9.6）；
  * PID_PAD 与重复 PID 都跳过 / 后者覆盖前者（§9.4.2.11：重复 PID 表示
    「同一字段的多个值」，本子集只保留最后一个 locator）。
失败返回 false 且不写 proxy。

##### `size_t SpdpPayloadSize(const ParticipantProxyData& proxy) noexcept`

[`L629`](../include/keel/rtps.h#L629)

[封装头][ParameterList] 的字节数；失败返回 0。

##### `size_t SerializeSpdpPayload(void* out, size_t cap, const ParticipantProxyData& proxy, Endianness endian, const char** error = nullptr) noexcept`

[`L638`](../include/keel/rtps.h#L638)

写 serializedPayload：4 字节封装头（PL_CDR_LE / PL_CDR_BE）+ ParameterList。
返回字节数；失败返回 0 且不写 out。

##### `bool ParseSpdpPayload(const void* in, size_t len, ParticipantProxyData* proxy, const char** error = nullptr) noexcept`

[`L643`](../include/keel/rtps.h#L643)

解析 serializedPayload。封装必须是 PL_CDR_LE(0x0003) 或 PL_CDR_BE(0x0002)
（§10.3 表 10.1：发现内置端点只能用 PL_CDR），端序由 scheme 决定。

##### `size_t SpdpFrameSize(const ParticipantProxyData& proxy) noexcept`

[`L647`](../include/keel/rtps.h#L647)

一条完整 SPDP 帧（Header + DATA + payload）的字节数；失败返回 0。

##### `size_t SerializeSpdp(void* out, size_t cap, const Header& header, const ParticipantProxyData& proxy, uint64_t sequence_number, const char** error = nullptr) noexcept`

[`L653`](../include/keel/rtps.h#L653)

写一条完整的 SPDP 公告：Header + DATA(writerId = ENTITYID_SPDP_BUILTIN_
PARTICIPANT_WRITER, readerId = ENTITYID_UNKNOWN, D=1, E=1) + PL_CDR_LE 载荷。
sequence_number 是 SPDP writer 的 SN，每发一次加一（公告是普通 best-effort
DATA，重复发送同一条会把 SN 推进）。返回整帧字节数；失败返回 0 且不写 out。

##### `bool ParseSpdp(const void* in, size_t len, Header* header, ParticipantProxyData* proxy, uint64_t* sequence_number, const char** error = nullptr) noexcept`

[`L662`](../include/keel/rtps.h#L662)

解析一条 SPDP 公告。writerId 必须是 ENTITYID_SPDP_BUILTIN_PARTICIPANT_WRITER，
载荷必须是 PL_CDR_LE / PL_CDR_BE 的 ParameterList。成功返回 true 并写满
header / proxy / sequence_number（后两个可传 nullptr）；失败返回 false 且
不写输出。注意：底层 ParseData 只接受「Header + 恰好一个 DATA」，对端若先
发 INFO_TS 会被拒绝（见 docs/76-rtps.md §9）。

##### `size_t SerializeEncapsulation(void* out, size_t cap, const Encapsulation& enc) noexcept`

[`L670`](../include/keel/rtps.h#L670)

写 4 字节封装头，返回 4；out 为空或 cap &lt; 4 返回 0（不写）。

##### `bool ParseEncapsulation(const void* in, size_t len, Encapsulation* out) noexcept`

[`L674`](../include/keel/rtps.h#L674)

读 4 字节封装头；len &lt; 4 或指针为空返回 false（不写 out）。
不校验 scheme：未知表示由上层决定是否接受。

##### `size_t SerializeEncapsulatedPayload(void* out, size_t cap, const Encapsulation& enc, const void* cdr, size_t cdr_len) noexcept`

[`L678`](../include/keel/rtps.h#L678)

写 [封装头][cdr 载荷]，返回 4 + cdr_len；失败返回 0（不写）。
这是 CdrBridge 的裸 CDR 输出变成 serializedPayload 的那一步。

##### `bool ParseEncapsulatedPayload(const void* payload, size_t payload_len, Encapsulation* enc, const void** cdr, size_t* cdr_len) noexcept`

[`L684`](../include/keel/rtps.h#L684)

拆 [封装头][cdr 载荷]：enc / cdr / cdr_len 都可为空（不需要的输出跳过）。
payload_len &lt; 4 或 payload 为空返回 false。cdr 指向输入内部，长度 = payload_len - 4
（可能包含对端补的 0，CDR 解码允许尾部多余字节）。

##### `size_t SerializeData(void* out, size_t cap, const Header& header, const DataSubmessage& data, const char** error) noexcept`

[`L1031`](../include/keel/rtps.h#L1031)

##### `bool ParseData(const void* in, size_t len, Header* header, DataSubmessage* data, const char** error) noexcept`

[`L1095`](../include/keel/rtps.h#L1095)

##### `size_t SerializeSpdpParameterList(void* out, size_t cap, const ParticipantProxyData& proxy, Endianness endian, const char** error) noexcept`

[`L1265`](../include/keel/rtps.h#L1265)

##### `bool ParseSpdpParameterList(const void* in, size_t len, ParticipantProxyData* proxy, Endianness endian, const char** error) noexcept`

[`L1289`](../include/keel/rtps.h#L1289)

##### `size_t SerializeSpdpPayload(void* out, size_t cap, const ParticipantProxyData& proxy, Endianness endian, const char** error) noexcept`

[`L1411`](../include/keel/rtps.h#L1411)

##### `bool ParseSpdpPayload(const void* in, size_t len, ParticipantProxyData* proxy, const char** error) noexcept`

[`L1441`](../include/keel/rtps.h#L1441)

##### `size_t SerializeSpdp(void* out, size_t cap, const Header& header, const ParticipantProxyData& proxy, uint64_t sequence_number, const char** error) noexcept`

[`L1472`](../include/keel/rtps.h#L1472)

##### `bool ParseSpdp(const void* in, size_t len, Header* header, ParticipantProxyData* proxy, uint64_t* sequence_number, const char** error) noexcept`

[`L1503`](../include/keel/rtps.h#L1503)

<a id="const-rtps-h"></a>
#### 常量（53）

| 声明 | 说明 | 位置 |
| --- | --- | --- |
| `constexpr uint8_t kSubmessageIdData = 0x15` | DATA 子消息的 submessageId（§9.4.5.3 表；RTPS 2.3 的取值表里 DATA = 0x15）。 | [`L157`](../include/keel/rtps.h#L157) |
| `constexpr size_t kHeaderSize = 20` | RTPS Header 长度（§9.4.4）：4 magic + 1 major + 1 minor + 2 vendorId + 12 guidPrefix。 | [`L160`](../include/keel/rtps.h#L160) |
| `constexpr size_t kSubmessageHeaderSize = 4` | 子消息头长度（§9.4.5.1）：id(1) + flags(1) + octetsToNextHeader(2)。 | [`L163`](../include/keel/rtps.h#L163) |
| `constexpr size_t kDataFieldsSize = 20` | DATA 子消息固定字段长度（§9.4.5.3）：<br>extraFlags(2) + octetsToInlineQos(2) + readerId(4) + writerId(4) + writerSN(8)。 | [`L167`](../include/keel/rtps.h#L167) |
| `constexpr size_t kDataPrefixSize = 4` | DATA 内容开头的两个 2 字节字段（extraFlags + octetsToInlineQos）的长度。<br>octetsToInlineQos 是从这两个字段**之后**一个字节开始数的（§9.4.5.3.3）。 | [`L171`](../include/keel/rtps.h#L171) |
| `constexpr size_t kEntityIdSize = 4` | EntityId_t 的线宽（§9.3.1）：3 字节 entityKey + 1 字节 entityKind。 | [`L174`](../include/keel/rtps.h#L174) |
| `constexpr size_t kDataInlineQosNone = 16` | 没有 inline QoS 时 octetsToInlineQos 的值（§9.4.5.3.3）：<br>从该字段之后一个字节数到 serializedPayload，即 readerId + writerId + writerSN。 | [`L178`](../include/keel/rtps.h#L178) |
| `constexpr uint32_t kEntityIdUnknown = 0` | ENTITYID_UNKNOWN 的 4 个字节全 0。 | [`L181`](../include/keel/rtps.h#L181) |
| `constexpr size_t kMinFrameSize = kHeaderSize + kSubmessageHeaderSize + kDataFieldsSize` | 一帧（Header + DATA）的最小长度：没有载荷的 DATA。 | [`L184`](../include/keel/rtps.h#L184) |
| `constexpr uint32_t kEntityIdParticipant = MakeEntityId(0x00, 0x00, 0x01, 0xC1)` | ENTITYID_PARTICIPANT（§9.3.2 表 9.4）：线上 4 字节 00 00 01 C1。 | [`L216`](../include/keel/rtps.h#L216) |
| `constexpr uint32_t kEntityIdSpdpWriter = MakeEntityId(0x00, 0x01, 0x00, 0xC2)` | SPDP 的内置 writer / reader（§8.5.3.3）：00 01 00 C2 / 00 01 00 C7。 | [`L219`](../include/keel/rtps.h#L219) |
| `constexpr uint32_t kEntityIdSpdpReader = MakeEntityId(0x00, 0x01, 0x00, 0xC7)` | — | [`L220`](../include/keel/rtps.h#L220) |
| `constexpr uint32_t kEntityIdSedpPublicationsWriter = MakeEntityId(0x00, 0x00, 0x03, 0xC2)` | SEDP 的内置 writer / reader（00 00 03 xx / 00 00 04 xx）。本文件**不实现**<br>SEDP，列出它们只是为了把 BuiltinEndpointSet 的位和 entityId 对上。 | [`L224`](../include/keel/rtps.h#L224) |
| `constexpr uint32_t kEntityIdSedpPublicationsReader = MakeEntityId(0x00, 0x00, 0x03, 0xC7)` | — | [`L225`](../include/keel/rtps.h#L225) |
| `constexpr uint32_t kEntityIdSedpSubscriptionsWriter = MakeEntityId(0x00, 0x00, 0x04, 0xC2)` | — | [`L226`](../include/keel/rtps.h#L226) |
| `constexpr uint32_t kEntityIdSedpSubscriptionsReader = MakeEntityId(0x00, 0x00, 0x04, 0xC7)` | — | [`L227`](../include/keel/rtps.h#L227) |
| `constexpr uint32_t kEntityIdParticipantMessageWriter = MakeEntityId(0x00, 0x02, 0x00, 0xC2)` | WLP（participant message，liveliness）的内置 writer / reader：00 02 00 C2 / C7。 | [`L230`](../include/keel/rtps.h#L230) |
| `constexpr uint32_t kEntityIdParticipantMessageReader = MakeEntityId(0x00, 0x02, 0x00, 0xC7)` | — | [`L231`](../include/keel/rtps.h#L231) |
| `constexpr uint32_t kDiscBuiltinEndpointParticipantAnnouncer = 0x00000001u` | BuiltinEndpointSet_t 的位（§9.3.2 表 9.4；2.2 的表号是 9.4，2.3 里是 9.12）。<br>「我有某个内置端点」= 对应位为 1；对端据此决定要不要给这个 participant 发<br>SEDP / WLP 流量。bit 0/1 就是「我有 SPDP 的 writer / reader」。 | [`L236`](../include/keel/rtps.h#L236) |
| `constexpr uint32_t kDiscBuiltinEndpointParticipantDetector = 0x00000002u` | — | [`L237`](../include/keel/rtps.h#L237) |
| `constexpr uint32_t kDiscBuiltinEndpointPublicationsAnnouncer = 0x00000004u` | — | [`L238`](../include/keel/rtps.h#L238) |
| `constexpr uint32_t kDiscBuiltinEndpointPublicationsDetector = 0x00000008u` | — | [`L239`](../include/keel/rtps.h#L239) |
| `constexpr uint32_t kDiscBuiltinEndpointSubscriptionsAnnouncer = 0x00000010u` | — | [`L240`](../include/keel/rtps.h#L240) |
| `constexpr uint32_t kDiscBuiltinEndpointSubscriptionsDetector = 0x00000020u` | — | [`L241`](../include/keel/rtps.h#L241) |
| `constexpr uint32_t kBuiltinEndpointParticipantMessageWriter = 0x00000400u` | — | [`L242`](../include/keel/rtps.h#L242) |
| `constexpr uint32_t kBuiltinEndpointParticipantMessageReader = 0x00000800u` | — | [`L243`](../include/keel/rtps.h#L243) |
| `constexpr uint32_t kBuiltinEndpointSetSpdp = 0x00000003u` | 只做 SPDP 的 participant：bits 0\|1（有公告 writer，也有公告 reader）。 | [`L246`](../include/keel/rtps.h#L246) |
| `constexpr uint32_t kBuiltinEndpointSetDiscovery = 0x0000003Fu` | SPDP + SEDP（bits 0..5）：真 DDS participant 至少广告这么多。 | [`L248`](../include/keel/rtps.h#L248) |
| `constexpr uint32_t kPortBase = 7400` | §9.6.1.3 的端口映射参数。这是「tunable parameters」的**默认值**，也是<br>开箱互通必须用的那一组。端口表达式：<br>  内置多播 = PB + DG * domainId + d0      （SPDP 公告的默认目的地）<br>  内置单播 = PB + DG * domainId + d1 + PG * participantId<br>  用户多播 = PB + DG * domainId + d2<br>  用户单播 = PB + DG * domainId + d3 + PG * participantId | [`L256`](../include/keel/rtps.h#L256) |
| `constexpr uint32_t kDomainIdGain = 250` | DG | [`L257`](../include/keel/rtps.h#L257) |
| `constexpr uint32_t kParticipantIdGain = 2` | PG | [`L258`](../include/keel/rtps.h#L258) |
| `constexpr uint32_t kBuiltinMulticastOffset = 0` | d0 | [`L259`](../include/keel/rtps.h#L259) |
| `constexpr uint32_t kBuiltinUnicastOffset = 10` | d1 | [`L260`](../include/keel/rtps.h#L260) |
| `constexpr uint32_t kUserMulticastOffset = 1` | d2 | [`L261`](../include/keel/rtps.h#L261) |
| `constexpr uint32_t kUserUnicastOffset = 11` | d3 | [`L262`](../include/keel/rtps.h#L262) |
| `constexpr uint16_t kPidPad = 0x0000` | 纯填充 | [`L376`](../include/keel/rtps.h#L376) |
| `constexpr uint16_t kPidSentinel = 0x0001` | 列表结束 | [`L377`](../include/keel/rtps.h#L377) |
| `constexpr uint16_t kPidParticipantLeaseDuration = 0x0002` | Duration_t | [`L378`](../include/keel/rtps.h#L378) |
| `constexpr uint16_t kPidDomainId = 0x000F` | DomainId_t | [`L379`](../include/keel/rtps.h#L379) |
| `constexpr uint16_t kPidProtocolVersion = 0x0015` | ProtocolVersion_t | [`L380`](../include/keel/rtps.h#L380) |
| `constexpr uint16_t kPidVendorId = 0x0016` | VendorId_t | [`L381`](../include/keel/rtps.h#L381) |
| `constexpr uint16_t kPidDefaultUnicastLocator = 0x0031` | Locator_t | [`L382`](../include/keel/rtps.h#L382) |
| `constexpr uint16_t kPidMetatrafficUnicastLocator = 0x0032` | Locator_t | [`L383`](../include/keel/rtps.h#L383) |
| `constexpr uint16_t kPidMetatrafficMulticastLocator = 0x0033` | Locator_t | [`L384`](../include/keel/rtps.h#L384) |
| `constexpr uint16_t kPidExpectsInlineQos = 0x0043` | boolean | [`L385`](../include/keel/rtps.h#L385) |
| `constexpr uint16_t kPidDefaultMulticastLocator = 0x0048` | Locator_t | [`L386`](../include/keel/rtps.h#L386) |
| `constexpr uint16_t kPidParticipantGuid = 0x0050` | GUID_t | [`L387`](../include/keel/rtps.h#L387) |
| `constexpr uint16_t kPidBuiltinEndpointSet = 0x0058` | BuiltinEndpointSet_t | [`L388`](../include/keel/rtps.h#L388) |
| `constexpr uint16_t kPidVendorSpecificFlag = 0x8000` | ParameterId 的两个高位语义（§9.4.2.11 表 9.6）。 | [`L391`](../include/keel/rtps.h#L391) |
| `constexpr uint16_t kPidMustUnderstandFlag = 0x4000` | — | [`L392`](../include/keel/rtps.h#L392) |
| `constexpr int32_t kLocatorKindUdpV4 = 1` | RTPS `Locator_t`（§9.3.2）：{int32 kind, uint32 port, octet address[16]}，24 字节。<br>UDPv4 的 kind = 1，IPv4 地址放在 address 的**后 4 字节**、前 12 字节为 0<br>（实现交叉：Fast DDS 与 Cyclone 都这么放；规范只说 address 是 16 个 octet）。 | [`L450`](../include/keel/rtps.h#L450) |
| `constexpr int32_t kLocatorKindUdpV6 = 2` | — | [`L451`](../include/keel/rtps.h#L451) |
| `constexpr size_t kLocatorSize = 24` | — | [`L452`](../include/keel/rtps.h#L452) |

（另有 1 个类外成员定义未单独收录；接口以对应类内的声明为准。）

<a id="mod-status-h"></a>
### include/keel/status.h

[`include/keel/status.h`](../include/keel/status.h) · 36 行 · 1 枚举 · 2 类 · 6 方法

> 新 API 的状态。

<a id="e-keel-status"></a>
#### enum keel::Status

**位置**：[`include/keel/status.h:14`](../include/keel/status.h#L14)

**取值**：`kOk`、`kInvalid`、`kTimeout`、`kTypeMismatch`、`kRejected`、`kEmpty`

<a id="s-keel-outcome"></a>
#### struct keel::Outcome

**位置**：[`include/keel/status.h:18`](../include/keel/status.h#L18)

端口和组件上下文交回给组件的结果。成功时不分配内存。
隐式转成 bool 只表示“这一拍成功”，kEmpty 是 false，但不是失败。

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Status code = Status::kOk` | — | [`L19`](../include/keel/status.h#L19) |

**方法**

##### `operator bool() const`

[`L21`](../include/keel/status.h#L21)

##### `bool empty() const`

[`L22`](../include/keel/status.h#L22)

##### `bool failed() const`

[`L23`](../include/keel/status.h#L23)

<a id="s-keel-result"></a>
#### struct keel::Result&lt;T&gt;

**位置**：[`include/keel/status.h:26`](../include/keel/status.h#L26) · **模板**：`template <typename T>`

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `Status status = Status::kInvalid` | — | [`L28`](../include/keel/status.h#L28) |
| `T value{}` | — | [`L29`](../include/keel/status.h#L29) |

**方法**

##### `bool ok() const`

[`L31`](../include/keel/status.h#L31)

##### `static Result Ok(T value)`

[`L32`](../include/keel/status.h#L32)

##### `static Result Fail(Status status)`

[`L33`](../include/keel/status.h#L33)

<a id="mod-supervisor-actions-h"></a>
### include/keel/supervisor_actions.h

[`include/keel/supervisor_actions.h`](../include/keel/supervisor_actions.h) · 78 行 · 1 类 · 1 函数

> 降级链的三个内置动作名。

<a id="s-keel-supcfg-builtinhooks"></a>
#### struct keel::supcfg::BuiltinHooks

**位置**：[`include/keel/supervisor_actions.h:20`](../include/keel/supervisor_actions.h#L20)

**字段**

| 字段 | 说明 | 位置 |
| --- | --- | --- |
| `ParamSet* params = nullptr` | — | [`L21`](../include/keel/supervisor_actions.h#L21) |
| `std::string param_key` | — | [`L22`](../include/keel/supervisor_actions.h#L22) |
| `double param_value = 0` | — | [`L23`](../include/keel/supervisor_actions.h#L23) |
| `std::function<bool(const std::string& name)> switch_input` | — | [`L24`](../include/keel/supervisor_actions.h#L24) |
| `std::function<bool(const std::string& name)> activate` | — | [`L25`](../include/keel/supervisor_actions.h#L25) |

<a id="fn-supervisor-actions-h"></a>
#### 自由函数（1）

##### `bool RegisterBuiltinAction(ActionTable* table, const std::string& action, const BuiltinHooks& hooks)`

[`L28`](../include/keel/supervisor_actions.h#L28)

<a id="mod-time-domain-h"></a>
### include/keel/time_domain.h

[`include/keel/time_domain.h`](../include/keel/time_domain.h) · 42 行 · 1 枚举 · 3 函数

> 产品时间域。

<a id="e-keel-timedomain"></a>
#### enum keel::TimeDomain

**位置**：[`include/keel/time_domain.h:12`](../include/keel/time_domain.h#L12) · **底层类型**：`uint32_t`

**取值**：`kMonotonic`、`kRealtime`、`kTai`

<a id="fn-time-domain-h"></a>
#### 自由函数（3）

##### `uint32_t ClockId(TimeDomain domain)`

[`L18`](../include/keel/time_domain.h#L18)

##### `TimeDomain TimeDomainFromName(const char* name)`

[`L20`](../include/keel/time_domain.h#L20)

##### `uint64_t NowInDomain(TimeDomain domain)`

[`L30`](../include/keel/time_domain.h#L30)

<a id="limits"></a>
## 已知边界（这份文档不可信的地方）

本文件不是编译器：它逐行扫头文件、用括号配对切声明，因此下面这些内容**只会少、不会多**，使用前请核对源码：

- 由宏展开产生的声明（`KEEL_*` 展开的类、函数、特化）不会出现——扫描器只看到宏名，看不到展开结果。
- 模板参数名是从 `template <...>` 的形参里**猜**出来的（`typename T` → `T`，非类型形参取最后一个标识符）；依赖名、约束（`requires`）、默认实参只保留名字，不展开。显式特化（`template <>`）按源码里的名字收录，同一个模板的多个特化可能看起来是重复条目。
- 模板成员函数的 `template <...>` 前缀保留；但**类外**定义的模板成员（`template <...> ... Class::Method`）不单独收录，以类内声明为准。
- `#if` / `#ifdef` 两个分支里**签名不同**的声明会各出现一次（平台条件编译）；限定名与参数表都相同的重复声明（原型 + 定义、两个分支里的同一份声明）只收一条，位置取第一次出现处。
- 默认实参、`noexcept`、`constexpr`、`[[attribute]]` 等按源码原样截取，跨行声明会被压成一行，可能损失可读性。
- 文档注释仅取紧邻声明的 `///` 块或同行注释；写在声明中间、或与声明之间隔着其他注释的文档会丢失。
- 私有头文件（`detail/`、`test/`）与 `private:` / `protected:` 区段整体不收录，所以类里被引用的私有类型不会出现在这里——这是有意的。
- 注释里「右方括号紧跟左圆括号」的代码（例如对 lambda 的举例）会在两者之间插一个空格，否则 Markdown / `tools/check_docs.py` 会把它当成链接并报断链；这是唯一会改动注释字符的地方。
- 类型别名/常量的「命名空间级」判定是启发式的，`using` 模板别名、依赖别名的函数指针可能落进别名表而不是自由函数表。
