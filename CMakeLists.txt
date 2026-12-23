# =============================================================================
# Keel —— Linux 优先构建（仅 POSIX）
#
# 本项目只支持 Linux：CMake 在 WIN32 上直接报错，不做任何降级尝试。
#
# 目标结构（自底向上）：
#   keel       INTERFACE  公开头文件 include/、C++17 契约；不产生编译单元
#   keel_pal   STATIC     POSIX 平台层：共享内存 / 通知 / 时钟 / 实时调度
#   keel_c     STATIC     稳定 C ABI：capi.cc + capi_runtime.cc + capi_param.cc
#   <test>     EXE        tests/*.cc 每个一个可执行文件，各自 add_test
#
# 常用命令：
#   bash scripts/build_linux.sh                 # configure + build + 全部测试
#   bash scripts/build_linux.sh --list          # 列出注册的 ctest 测试
#   bash scripts/build_linux.sh --clean --jobs 8
#   ctest --test-dir build/linux -L fast        # 只跑快测试
#   bash scripts/build_linux.sh --asan          # Debug + ASan/UBSan
#
# 测试标签：fast（默认）、slow；慢测试另外带 stress / soak / fuzz / bench。
# `ctest -L fast` 只跑 fast，慢测试只在 `ctest`（全量）或 CI full job 里跑。
# =============================================================================

cmake_minimum_required(VERSION 3.20)

# 在 project() 之前拒绝 Windows：避免先做编译器探测、再报一个含混的错。
if(WIN32)
  message(FATAL_ERROR
    "keel 不再支持 Windows：构建系统已改为 Linux 优先，只编译 POSIX 平台层。\n"
    "请在 Linux（或 jetson / rk3588 测试机）上用 scripts/build_linux.sh 构建。")
endif()

project(keel LANGUAGES CXX)

if(NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
  message(WARNING
    "keel 只在 Linux 上验证（当前 ${CMAKE_SYSTEM_NAME}）。POSIX 平台层也许能编译，"
    "但 CI 与脚本都不覆盖该平台。")
endif()

# ---------------------------------------------------------------- 语言与构建类型
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE RelWithDebInfo CACHE STRING "Build type" FORCE)
endif()

if(NOT CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  message(FATAL_ERROR
    "keel 的 Linux 构建只验证 GCC / Clang（当前编译器标识："
    "${CMAKE_CXX_COMPILER_ID}）。Windows/MSVC 已不再支持。")
endif()

# ---------------------------------------------------------------- 选项
option(KEEL_BUILD_TESTS "Build tests/ and register them with CTest" ON)
option(KEEL_BUILD_BENCH "Build the keel_bench benchmark" ON)
option(KEEL_WERROR "Treat compiler warnings as errors" ON)
option(KEEL_SAFETY "Safety profile: define KEEL_SAFETY and compile with -fno-exceptions" OFF)

# Debug 默认开 ASan+UBSan；Release 默认关。显式 -DKEEL_SANITIZERS=ON/OFF 优先。
set(_keel_sanitizers_default OFF)
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
  set(_keel_sanitizers_default ON)
endif()
option(KEEL_SANITIZERS
  "Build with -fsanitize=address,undefined (default: ON for Debug)"
  ${_keel_sanitizers_default})

# KEEL_SANITIZERS 是总开关；具体用哪组 sanitizer 由 KEEL_SANITIZE 决定。
# 默认沿用历史行为（ASan+UBSan），TSan 构建传 -DKEEL_SANITIZE=thread 即可。
set(KEEL_SANITIZE "address,undefined" CACHE STRING
  "Value passed to -fsanitize= when KEEL_SANITIZERS=ON (e.g. address,undefined or thread)")

# ---------------------------------------------------------------- 线程与 librt
# Threads::Threads 既带 -pthread 编译选项，也带链接选项；POSIX 平台层和所有
# 测试都依赖它。
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
if(CMAKE_THREAD_LIBS_INIT)
  message(STATUS "keel: Threads::Threads -> ${CMAKE_THREAD_LIBS_INIT}")
else()
  message(STATUS "keel: Threads::Threads -> libc（新版 glibc 已并入 pthread）")
endif()

# 老 glibc（< 2.34）把 shm_open / clock_gettime 放在 librt；glibc 2.34+ 里
# librt 是空壳，重复链接无副作用。musl 等没有独立 librt，则条件跳过。
find_library(KEEL_RT_LIBRARY NAMES rt)
if(KEEL_RT_LIBRARY)
  message(STATUS "keel: librt -> ${KEEL_RT_LIBRARY}（老 glibc 需要，新 glibc 为空壳）")
else()
  message(STATUS "keel: 未找到 librt，跳过（musl / 已并入 libc 的平台）")
endif()

# ---------------------------------------------------------------- 统一编译选项
# 要求：-Wall -Wextra -Werror -O2；Debug 时额外 -fsanitize=address,undefined。
# -O2 放在 target_compile_options 里，保证它排在 CMAKE_BUILD_TYPE 的 -O3/-O0
# 之后生效（Release 也显式是 -O2，数字可比）。
function(keel_apply_build_flags target)
  target_compile_options(${target} PRIVATE -Wall -Wextra -O2)
  if(KEEL_WERROR)
    target_compile_options(${target} PRIVATE -Werror)
  endif()
  if(KEEL_SAFETY)
    target_compile_definitions(${target} PRIVATE KEEL_SAFETY=1)
  endif()
endfunction()

if(KEEL_SANITIZERS)
  # -fno-sanitize-recover=all：UBSan 的告警一律升级为致命错误，
  # 否则未定义行为只会打印一行 "runtime error" 然后继续跑，测试仍然"通过"。
  add_compile_options(-fsanitize=${KEEL_SANITIZE} -fno-sanitize-recover=all
                      -fno-omit-frame-pointer)
  add_link_options(-fsanitize=${KEEL_SANITIZE})
  # GCC 对 ASan/TSan 会定义 __SANITIZE_*__，对 UBSan 不一定。测试里跳过
  # 性能门时用这个宏，避免只靠编译器预定义。
  add_compile_definitions(KEEL_SANITIZER_BUILD=1)
  message(STATUS
    "keel: sanitizers ON (-fsanitize=${KEEL_SANITIZE} -fno-sanitize-recover=all)")
endif()

# ---------------------------------------------------------------- keel（头文件接口库）
add_library(keel INTERFACE)
add_library(keel::keel ALIAS keel)
target_include_directories(keel INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_features(keel INTERFACE cxx_std_17)

# ---------------------------------------------------------------- keel_pal（POSIX 平台层）
# Linux 走 posix 实现。QNX 走 src/pal/qnx/：shm/notify/process 复用 POSIX，
# clock/rt 用 QNX 接口。没有 SDP 时这条分支不会在 Linux CI 上执行。
if(CMAKE_SYSTEM_NAME STREQUAL "QNX")
  set(KEEL_PAL_SOURCES
    src/pal/qnx/shm_qnx.cc
    src/pal/qnx/process_qnx.cc
    src/pal/qnx/notify_qnx.cc
    src/pal/qnx/clock_qnx.cc
    src/pal/qnx/rt_qnx.cc)
else()
  set(KEEL_PAL_SOURCES
    src/pal/shm_posix.cc
    src/pal/process_posix.cc
    src/pal/notify_posix.cc
    src/pal/clock_posix.cc
    src/pal/rt_posix.cc)
endif()

foreach(source IN LISTS KEEL_PAL_SOURCES)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    message(FATAL_ERROR "keel_pal 源文件缺失：${source}")
  endif()
endforeach()

add_library(keel_pal STATIC ${KEEL_PAL_SOURCES})
add_library(keel::pal ALIAS keel_pal)
# PIC 是给**组件插件**用的：`ComponentContext::NowNs()` 之类少数 inline 方法是
# PAL 的薄封装（`pal::MonotonicNs()` 在 src/pal/clock_posix.cc 里），所以一个想
# 用公开 API 的插件 .so 必须把 PAL 链进自己（`-Wl,--no-undefined` 会立刻指出
# 少了哪个符号——这条就是被它发现的，见 tools/keel_run_plugin_demo.cc 的注释）。
# 非 PIC 的静态库链进共享对象会失败，代价是几处 GOT 间接跳转：PAL 全是系统调用
# 包装，这点开销在噪声里。
set_target_properties(keel_pal PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(keel_pal PUBLIC keel::keel Threads::Threads)
if(KEEL_RT_LIBRARY)
  target_link_libraries(keel_pal PUBLIC ${KEEL_RT_LIBRARY})
endif()
keel_apply_build_flags(keel_pal)
if(KEEL_SAFETY)
  target_compile_options(keel_pal PRIVATE -fno-exceptions)
endif()

# ---------------------------------------------------------------- keel_net（跨机字节传输，不链进核心头文件）
option(KEEL_WITH_NGTCP2 "编译可选的 QUIC 插件。默认关闭，不下载、不链接 ngtcp2。" OFF)
add_library(keel_net STATIC src/net/udp_transport.cc)
add_library(keel::net ALIAS keel_net)
set_target_properties(keel_net PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(keel_net PUBLIC keel::keel)
keel_apply_build_flags(keel_net)
if(KEEL_SAFETY)
  target_compile_options(keel_net PRIVATE -fno-exceptions)
endif()
if(KEEL_WITH_NGTCP2)
  find_path(KEEL_NGTCP2_INCLUDE ngtcp2/ngtcp2.h)
  find_library(KEEL_NGTCP2_LIBRARY ngtcp2)
  find_path(KEEL_WOLFSSL_INCLUDE wolfssl/ssl.h)
  find_library(KEEL_WOLFSSL_LIBRARY wolfssl)
  if(NOT KEEL_NGTCP2_INCLUDE OR NOT KEEL_NGTCP2_LIBRARY OR NOT KEEL_WOLFSSL_INCLUDE OR NOT KEEL_WOLFSSL_LIBRARY)
    message(FATAL_ERROR
      "KEEL_WITH_NGTCP2=ON，但没有同时找到 ngtcp2 与 wolfSSL。\n"
      "安装 libngtcp2-dev 和 libwolfssl-dev 后重新配置。缺任一个都失败，不静默跳过。")
  endif()
  target_compile_definitions(keel INTERFACE KEEL_WITH_NGTCP2=1)
  target_sources(keel_net PRIVATE src/net/quic_transport.cc)
  target_include_directories(keel_net PUBLIC ${KEEL_NGTCP2_INCLUDE} ${KEEL_WOLFSSL_INCLUDE})
  target_link_libraries(keel_net PUBLIC ${KEEL_NGTCP2_LIBRARY} ${KEEL_WOLFSSL_LIBRARY})
endif()

option(KEEL_WITH_RDMA "可选 RDMA 插件。默认关闭，不链接 rdma-core。" OFF)
if(KEEL_WITH_RDMA)
  find_path(KEEL_RDMA_INCLUDE infiniband/verbs.h)
  find_library(KEEL_RDMA_LIBRARY ibverbs)
  if(NOT KEEL_RDMA_INCLUDE OR NOT KEEL_RDMA_LIBRARY)
    message(FATAL_ERROR
      "KEEL_WITH_RDMA=ON，但没有找到 rdma-core（infiniband/verbs.h / ibverbs）。")
  endif()
  target_compile_definitions(keel INTERFACE KEEL_WITH_RDMA=1)
  target_sources(keel_net PRIVATE src/net/rdma_transport.cc)
  target_include_directories(keel_net PUBLIC ${KEEL_RDMA_INCLUDE})
  target_link_libraries(keel_net PUBLIC ${KEEL_RDMA_LIBRARY})
endif()

# ---------------------------------------------------------------- keel_c（稳定 C ABI）
set(KEEL_C_SOURCES
  src/capi.cc
  src/capi_runtime.cc
  src/capi_param.cc)

foreach(source IN LISTS KEEL_C_SOURCES)
  if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
    message(FATAL_ERROR "keel_c 源文件缺失：${source}")
  endif()
endforeach()

add_library(keel_c STATIC ${KEEL_C_SOURCES})
add_library(keel::c ALIAS keel_c)
target_link_libraries(keel_c PUBLIC keel::pal)
set_target_properties(keel_c PROPERTIES POSITION_INDEPENDENT_CODE ON)
keel_apply_build_flags(keel_c)
add_library(keel_c_shared SHARED ${KEEL_C_SOURCES})
target_link_libraries(keel_c_shared PUBLIC keel::pal)
set_target_properties(keel_c_shared PROPERTIES OUTPUT_NAME keel_c POSITION_INDEPENDENT_CODE ON)
keel_apply_build_flags(keel_c_shared)

# ---------------------------------------------------------------- 测试注册
# keel_add_test(<target> [SOURCES ...] [LIBRARIES ...] [ARGS ...]
#               [TEST_NAME name] [LABELS label;...] [TIMEOUT seconds])
# 默认：源文件 tests/<target>.cc，链接 keel_pal，标签 fast。
function(keel_add_test name)
  cmake_parse_arguments(ARG
    ""
    "TEST_NAME;TIMEOUT"
    "ARGS;SOURCES;LIBRARIES;LABELS"
    ${ARGN})

  if(ARG_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR
      "keel_add_test(${name}): 无法识别的参数：${ARG_UNPARSED_ARGUMENTS}")
  endif()

  if(NOT ARG_SOURCES)
    set(ARG_SOURCES tests/${name}.cc)
  endif()
  foreach(source IN LISTS ARG_SOURCES)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/${source}")
      message(FATAL_ERROR "测试源文件缺失：${source}（target ${name}）")
    endif()
  endforeach()

  add_executable(${name} ${ARG_SOURCES})
  target_link_libraries(${name} PRIVATE keel_pal ${ARG_LIBRARIES})
  keel_apply_build_flags(${name})

  if(NOT ARG_TEST_NAME)
    set(ARG_TEST_NAME ${name})
  endif()
  if(NOT ARG_LABELS)
    set(ARG_LABELS fast)
  endif()

  add_test(NAME ${ARG_TEST_NAME} COMMAND ${name} ${ARG_ARGS})
  set_tests_properties(${ARG_TEST_NAME} PROPERTIES LABELS "${ARG_LABELS}")
  if(ARG_TIMEOUT)
    set_tests_properties(${ARG_TEST_NAME} PROPERTIES TIMEOUT ${ARG_TIMEOUT})
  endif()
endfunction()

if(KEEL_BUILD_TESTS)
  enable_testing()

  # ------------------------------------------------------------ 数据面 / PAL
  keel_add_test(ring_test)
  # 跨进程套件（shm_ring_test / borrow_shm_test / shm_rtt_test）的三态约定见
  # docs/74-silent-pass.md：环境不满足（/dev/shm 空间不足）→ `[skip] <原因>` +
  # exit 0；测试没跑起来（空间够却建不出段、子进程没起、握手超时）→ exit 非 0；
  # 跑了且判据成立 → exit 0。不要把"没跑"改成 exit 0。
  keel_add_test(shm_ring_test TIMEOUT 300)
  keel_add_test(shm_rtt_test TIMEOUT 300)
  keel_add_test(wakeup_test TIMEOUT 300)
  keel_add_test(borrow_test)
  keel_add_test(borrow_shm_test TIMEOUT 300)
  keel_add_test(loan_test)
  # 槽位完整性校验（可选 CRC-32C，include/keel/dp/ring.h）：翻任意 bit → kCorrupt
  # 且不碰调用方缓冲、开关关闭与旧布局逐字节一致、Loan 在 Commit 时算 CRC、
  # Borrow 原地校验、RequiredBytes/budget 一致、段头开关与版本不一致时大声失败。
  # 判据、代价实测与"什么时候该开"见 docs/71-ring-integrity.md。
  keel_add_test(ring_integrity_test TIMEOUT 300)
  # 跨进程 Loan：fork + execl，五个用例（基本/半写/SIGKILL/正常退出/写者竞争）。
  keel_add_test(loan_xproc_test TIMEOUT 300)

  # 对比/基准类：不是硬门禁，但仍是可执行测试，放 slow 避免拖慢 fast。
  keel_add_test(coalesce_test LABELS "slow;bench" TIMEOUT 300)
  keel_add_test(borrow_bench LABELS "slow;bench" TIMEOUT 300)
  keel_add_test(scaling_test LABELS "slow;bench" TIMEOUT 300)
  set_tests_properties(scaling_test PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(cmp_sweep LABELS "slow;bench" TIMEOUT 180)
  set_tests_properties(cmp_sweep PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(udp_pair LIBRARIES keel_net LABELS "slow;bench" TIMEOUT 20)
  set_tests_properties(udp_pair PROPERTIES SKIP_RETURN_CODE 77)

  # 默认只跑进程内（快，判据是打印出来的 p99）；跨进程模式要显式 --cross N，不注册
  # 进 ctest（scripts/xproc.sh 的 lvis_cross 用例跑的就是它）。
  # `--cross` 的三态退出码（docs/74-silent-pass.md §5.7）：0 = 量到了（或全部 case
  # 因环境跳过，另打 `[skip] 全部 N 个…`）；1 = 建段/spawn/子进程退出码非 0/0 个
  # 样本/torn > 0；2 = 用法错误，或 `--only` 没匹配到任何 case（一个 case 都没执行）。
  # 以前 `--cross` 是 void + 无条件 return 0，"没跑"和"跑过了"在退出码上没有区别。
  keel_add_test(lvis_test TEST_NAME lvis_inproc TIMEOUT 300)

  # 相位锁定等待器（include/keel/phase.h）：偏差分布 / 读者 CPU 占用 / 两个退化
  # 边界 / 迟到 / 自校准 / timer_slack 的作用域。约 10 s，--quick 跳过 CPU 窗口。
  # 判据与决策见 docs/43-phase-lock.md。
  keel_add_test(phase_test TIMEOUT 300)

  # M-LAT-02 重测：唤醒间隔 × 读者模态 × 绑核 × 优先级的参数扫描。
  # ctest 里只跑 smoke（4 组，约 10 s）；全量矩阵手动跑 --plan grid / --plan all
  # （见 docs/31-latency-criteria.md）。
  # 结论行 `[summary]` 打印"产生测量 N / [skip] N / [fail] N"；全部 case 都因环境
  # 跳过时打 `[skip] 全部 N 个 case 都因环境跳过` 并 exit 0，任何 case 没跑起来
  # （读者进程在就绪前退出）则 exit 1（见 docs/74-silent-pass.md）。
  keel_add_test(lvis_sweep ARGS --plan smoke LABELS "slow;bench" TIMEOUT 900)

  # M-LAT-03 / M-LAT-04 / M-LAT-08：跨进程 1 MB 的 L_vis / L_full / E2E 校验。
  # ctest 只跑 smoke（2 个档 × 30 样本）；全量矩阵手动跑 --plan main
  # （8 个档 × 5 轮 × 500 样本，见 docs/48-lat-1mb.md）。
  # 三态退出码：0 = 有效测量，1 = 测量过程失败，3 = N/A（环境不满足，测不出来）。
  # ctest 认 0/非 0，所以 smoke 在 N/A 时打 `[skip]` 并 exit 0——它不阻塞 CI，但日志
  # 里有可 grep 的痕迹；要严格判"测不出来"就走 `--gate`（N/A 一律 exit 3）。
  # 最坏耗时由 --pick-timeout（默认 10 s）+ 每轮 gate（smoke 10 s）封顶，约 40 s。
  keel_add_test(lat_1mb ARGS --plan smoke LABELS "slow;bench" TIMEOUT 300)

  # 压力：--seconds 2 是 CI 短跑；本地可用 --target ring_stress 后手动加长。
  keel_add_test(ring_stress ARGS --seconds 2 LABELS "slow;stress" TIMEOUT 300)

  # M-JIT-02 / W5 混合负载控制环抖动。ctest 跑 `--gate`：3 轮 × 2 s 的
  # 空载/加载交错，判"加载后 ctrl1k p99 相对空载基线的放大倍数"，而不是绝对
  # 阈值（共享 CI 的绝对抖动没有可比性）；外部负载高、核数不足或空载基线噪声
  # 大到分辨不了 100 µs 时明确打 `[skip]` 并 exit 0（判据与依据见 docs/57）。
  # 正式测量仍是人工跑 `--plan full --seconds 100 --rounds 3`（9 档，约 45 min）。
  keel_add_test(jit_w5 ARGS --gate TIMEOUT 300)

  # ------------------------------------------------------------ 模块
  keel_add_test(deployment_test)
  keel_add_test(context_test)
  # ctx.Call()：部署图里的 ServiceSpec -> Build 期建 ServiceClient/ServiceServer，
  # 运行期按服务名调用。超时来源、clients 权限、尺寸契约与并发槽位见
  # docs/27-context.md §8、tests/context_call_test.cc 文件头。
  keel_add_test(context_call_test)
  # 类型化端口层（include/keel/ports.h）：声明即清单、Build 期布局校验、
  # Frame<T> 的归还语义、编译期拒绝的负例（见 ports_test.cc 文件头）。
  keel_add_test(ports_test)
  keel_add_test(channel_test)
  keel_add_test(monitor_test)
  keel_add_test(e2e_test)
  # E2E 帧认证（include/keel/e2e_auth.h）：SipHash-2-4 标签覆盖**整帧**（含 seq），
  # 补齐 docs/52 F04 的"知道 DataID 且重算 CRC 的伪造帧被接受"。AuthMode::kNone 与
  # e2e.h 的输出逐字节相同，所以现有 e2e_test 的 19 个用例与黄金向量不受影响。
  # 判据、算法选择与实测吞吐见 docs/62-e2e-auth.md。
  keel_add_test(e2e_auth_test)
  # 帧认证接到数据面（include/keel/channel.h 的 ChannelOptions::auth）：写端
  # Seal、读端 Verify，无标签/伪造/密钥错误的帧一律丢弃并计数（fail-closed）；
  # 认证模式参与段布局，所以单向开启在 Open/Create 阶段就被点名。F04 伪造帧
  # （DataID 正确 + 重算 CRC + 无密钥）在产品路径上被拒的证据在
  # ForgedFrameWithValidCrc。判据、决策与性能数字见 docs/72-channel-auth.md。
  keel_add_test(channel_auth_test)
  keel_add_test(gap_a_test)
  keel_add_test(gap_b_test)
  keel_add_test(gap_c_test LIBRARIES keel_net)
  keel_add_test(gap_c_relay_test LIBRARIES keel_net)
  keel_add_test(gap_d_test)
  keel_add_test(gap_d_peer_test)
  if(KEEL_WITH_NGTCP2)
    keel_add_test(quic_loop_test LIBRARIES keel_net)
  endif()
  if(KEEL_WITH_RDMA)
    keel_add_test(rdma_loop_test LIBRARIES keel_net)
    set_tests_properties(rdma_loop_test PROPERTIES SKIP_RETURN_CODE 77)
  endif()
  keel_add_test(gap_f_test LIBRARIES keel_net)
  keel_add_test(gap_g_test)
  keel_add_test(scheme_test)
  set_tests_properties(gap_d_peer_test PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(scheduler_test)
  # 创建期线程属性（栈 / SCHED_FIFO / SCHED_RR 写进 pthread_attr_t）、nice 的
  # 「只在 SCHED_OTHER 有效」、非特权 EPERM 的降级语义、以及映射层到
  # ScheduleConfig 的落点。判据与实测见 docs/66-sched-attrs.md。
  keel_add_test(sched_attr_test)
  # SCHED_DEADLINE（CBS 带宽）：DL 没有 pthread/attr 表达方式（pthread_attr_setdeadline
  # 不存在、setschedpolicy/pthread_setschedparam 都 EINVAL），只能入口期 sched_setattr；
  # 校验 runtime/period 的自洽与内核边界（1024 ns / runtime <= period）、非 root 的
  # EPERM 降级、与 other/fifo 共存、以及部署层的 E_EXECUTOR_DEADLINE* 与单核带宽警告。
  # 判据与实测见 docs/66-sched-attrs.md §11。
  keel_add_test(sched_deadline_test)
  keel_add_test(graph_test)
  # 服务调用进依赖图（include/keel/graph.h 的 NodeSpec::calls +
  # include/keel/deployment.h 的 E_CYCLE）：服务边算同步依赖（server -> client，
  # 服务端相位严格更早），所以"A 调 B、B 又通过通道依赖 A"这种真实环在加载期
  # 就能报出来。跨进程分两层：单进程 BuildSchedule 拒绝跨进程服务调用
  # （E_GRAPH_CROSS_PROCESS），deploy::Validate 看整张图、把跨进程服务边也算进
  # 环检测。判据与规则见 docs/28-graph.md §3.4、§5.1。
  keel_add_test(service_graph_test)
  # GraphRunner 的挂起检测 / 健康统计（graph.h 的 GraphRunnerStats + health()）：
  # 稳态计数、300 ms 挂起的外部检出与定位、per_node、统计开关的开销对比、门控
  # 阶段。判据与设计见 docs/64-runner-health.md。
  keel_add_test(graph_runner_health_test)
  keel_add_test(config_test)
  # 部署配置的 YAML 子集解析器（include/keel/yaml.h）；与 config_test 是两套
  # 独立格式，都产出 deploy::GraphSpec。
  keel_add_test(yaml_test)
  # YAML 部署图里的降级链（`degradations:`）：yaml.h 只把声明读成
  # config::DegradationSpec（行式 DSL 那一份）并保留每个键的行号，语义校验与
  # Build 全部复用 supervisor_config.h（非法级别名 / confirm_ms=0 / 动作未注册 /
  # from==to / 重复 (from,to) 都在 Build 期带 YAML 行号拒绝）。测试覆盖：解析出的
  # 5 个行号字段、Validate->Build->Supervisor 的整链（假时钟驱动降级与恢复）、
  # 与 config.h 同一份规则的逐字段等价、以及本层的形状错误。判据见
  # docs/40-yaml.md §5.6、docs/29-supervisor.md §8.8。
  keel_add_test(yaml_degradation_test TIMEOUT 120)
  # 部署 profile（include/keel/profile.h）：同一份图 + 多套部署。覆盖白名单、
  # 覆盖后重新 Validate、审计输出、没有 profiles 块时的向后兼容。
  # 判据与论证见 docs/60-profiles.md。
  keel_add_test(profile_test)
  keel_add_test(metrics_test)
  keel_add_test(param_test)
  keel_add_test(idl_test)
  # `.kidl` 生成器的端到端验收（tests/kidl_test.sh）：自带编译步骤（先用
  # -Wall -Wextra -Werror 编 tools/keel_gen.cc，再用生成物编验收程序），所以
  # 不依赖上面的 keel-gen 目标是否被构建。10 步全绿才退出 0（生成 -> 编译 ->
  # idl::Validate -> deploy::Validate -> manifest 哈希 -> 幂等 -> 6 份坏输入 ->
  # 变体 -> layout_hash）。
  add_test(NAME kidl
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/kidl_test.sh)
  set_tests_properties(kidl PROPERTIES LABELS "fast" TIMEOUT 300)
  # 裸 schema 生成器（tools/gen_idl.cc）的 8 步验收（tests/gen_idl_test.sh，另见
  # docs/55-kidl.md §7 的对照表）：脚本自己先用 -Wall -Wextra -Werror 编工具、再编
  # 验收程序，所以构建图里没有 `gen_idl` 这个目标——它此前也没有任何门禁调用，只有
  # 人手跑。实测 x86 2.5 s，与 kidl 同量级。
  add_test(NAME gen_idl
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/gen_idl_test.sh)
  set_tests_properties(gen_idl PROPERTIES LABELS "fast" TIMEOUT 300)
  keel_add_test(cdr_test SOURCES tests/cdr_test.cc tests/cdr_bench_helper.cc)
  keel_add_test(health_test)
  keel_add_test(supervisor_test)
  # 降级链的配置层（include/keel/supervisor_config.h）：把 config 里 `degradation`
  # 块的声明翻成 Level / 纳秒，在 **Build 期**带行号拒绝坏配置（非法级别名、未注册
  # 动作、confirm_ms 上下界、from == to、重复的 (from, to)、恢复期与 recovery_hold_ns
  # 自相矛盾），再把动作表注册到 Supervisor 上并构造它。测试逐条覆盖每个拒绝理由、
  # 规则顺序（配置在前、手工在后）、恢复规则不下发，以及 config::Parse -> Build 整链。
  keel_add_test(supervisor_config_test)
  keel_add_test(recorder_test)
  # 录制回放的"回放"一半（include/keel/recorder.h 的 Player 定时回放模式）：
  # 时序/倍速/重基/损坏文件/端到端 E2E。判据与实测数字见 docs/67-replay.md。
  keel_add_test(replay_test TIMEOUT 300)
  keel_add_test(gateway_test)
  # 通道 ↔ CDR 的最小闭环（include/keel/gateway_cdr.h）：三尺寸关系、bool /
  # 端序 / 失败计数、1 KB 与 64 KB 吞吐。吞吐调用走单独翻译单元，防止内联。
  keel_add_test(gateway_cdr_test
    SOURCES tests/gateway_cdr_test.cc tests/gateway_cdr_bench_helper.cc)
  # RTPS 线格式的最小子集（include/keel/rtps.h）：20 B Header + DATA 子消息 +
  # 4 B 封装头。逐字节黄金帧（LE / BE）、round-trip、截断与畸形帧、4 字节
  # 补齐、octetsToNextHeader=0 的大载荷，以及 CdrBridge -> RTPS -> CdrBridge
  # 的串联。逐字段规范对照与不确定项见 docs/76-rtps.md。
  keel_add_test(rtps_test)
  keel_add_test(clock_test TIMEOUT 300)
  # 时钟健康度（include/keel/clock_health.h）：ClockMonitor 的消费者。覆盖
  # 墙钟跳变 / 单调钟停摆 / 监控饿死 / NTP slew 不误报 / ReportTo 降级 /
  # F08 融合停摆不再静默。判据与决策见 docs/63-clock-health.md。
  keel_add_test(clock_health_test)
  keel_add_test(let_test)
  keel_add_test(datapath_harden_test)
  keel_add_test(let_runtime_test TIMEOUT 300)
  keel_add_test(cross_host_frag_test LIBRARIES keel_net TIMEOUT 60)
  keel_add_test(discovery_test TIMEOUT 300)
  keel_add_test(qos_test)
  keel_add_test(gap_fill_test)
  keel_add_test(gap_close_test)
  keel_add_test(gap_round2_test LIBRARIES keel_net ${CMAKE_DL_LIBS} TIMEOUT 120)
  keel_add_test(gpu_dmabuf_test)
  set_tests_properties(gpu_dmabuf_test PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(aot_cmp LABELS "slow;bench" TIMEOUT 60)
  keel_add_test(iox_lvis LABELS "slow;bench" TIMEOUT 60)
  set_tests_properties(iox_lvis PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(quic_relay_test LIBRARIES keel_net)
  set_tests_properties(quic_relay_test PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(rdma_relay_test LIBRARIES keel_net)
  set_tests_properties(rdma_relay_test PROPERTIES SKIP_RETURN_CODE 77)
  keel_add_test(budget_test)
  keel_add_test(service_test)
  # 部署层的服务声明（deploy::ServiceSpec）：服务段进预算（2 × max_clients 条段）、
  # 七个服务错误码、服务通道名与普通通道名的撞名判定。段字节数在测试里手算展开。
  keel_add_test(service_spec_test)
  # 服务载荷的类型标识（ServiceSpec::request_type/response_type，2026-12）：
  # 线格式 v1 -> v2（头部仍是 32 B，24..32 B 从 sent_ns 改成 type_hash）、
  # 同尺寸不同布局（Pose / PoseSwapped 都是 32 B）在加载期与运行期各挡一次、
  # 旧图（不带类型）行为不变、v1/v2 混跑得到明确错误而不是静默错配。
  # 判据与决策见 docs/65-service-type.md。
  keel_add_test(service_type_test TIMEOUT 300)
  keel_add_test(merger_test)
  # Merger 的设计边界（docs/68-merger.md）：3 路时间戳偏移、窗口边界（== 窗口 /
  # +1 ns / 0）、掉队写者与超期、时间戳倒退、fork 双进程、3 线程并发、depth=1 的
  # 撕裂输入、单路退化。约 0.5 s（含 100 ms 掉队与 300 ms 并发压测）。
  keel_add_test(merger_deep_test)
  keel_add_test(fault_test)
  # 故障注入矩阵 F01–F10（tests/fault_matrix_test.cc）：每条故障都回答"怎么注入 /
  # 多久发现 / 发现了什么 / 有没有静默损坏"，判据与实测数字见 docs/52-fault-matrix.md。
  # 含真实子进程（fork + execl /proc/self/exe）、SIGSTOP 冻结、SIGKILL、参数扫描与
  # 1% 丢帧统计，全量约 20 s，--quick 跳过长时间挂起与分区用例。
  # 环境分辨不出的判据（F09 的计时门槛）打 `[skip]` 并在汇总里单独列出"跳过了
  # 哪些、为什么"，结论行写 N skipped；`--only` 没匹配到用例 → exit 2（什么都没跑
  # 不能算通过）。见 docs/74-silent-pass.md。
  keel_add_test(fault_matrix_test TIMEOUT 900 LABELS "slow;fault")
  keel_add_test(rt_test)
  # 执行器（绑核 / 调度策略 / 线程栈）：deploy::ExecutorSpec 的两层校验
  # （Validate 静态 / BuildExecutorPlan 运行期）、ExecutorSpec -> ScheduleConfig
  # 的映射（include/keel/executor_plan.h），以及 Scheduler 真的把线程绑到核上的
  # 端到端验收。判据与字段决策见 docs/59-deploy-cores.md。
  keel_add_test(deploy_cores_test)
  # keel-run 的端到端验收（tests/keel_run_test.sh，跑的是下面的 keel-run 目标）：
  # --print-plan 的线程数/核绑定/周期、真跑 2 秒的 source==sink 帧数、--profile 换
  # 计划的差异、非法配置 3 / 缺实现 4 / --require-e2e 不一致 5、SIGINT 优雅退出与
  # /dev/shm 无残留。判据与实测证据见 docs/61-keel-run.md。
  add_test(NAME keel_run
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/keel_run_test.sh ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(keel_run PROPERTIES LABELS "fast" TIMEOUT 300)
  # keel-cli 的端到端验收（tests/cli_test.sh）：doctor / top / ls / gc / analyze /
  # graph 六条子命令真跑一遍，外加退出码契约（0 成功 / 1 策略性失败 / 2 用法 /
  # 3 配置不合法 / 4 数据损坏 / 5 IO）与 --json 结构断言。它是**唯一**断言 keel-cli
  # 行为的测试，此前只靠人手跑，于是两条写错的断言（doctor 的两行输出、mermaid 的
  # circle vs double-circle）红了很久没人发现（docs/75-audit-orphans.md §5.2）。
  # 脚本现场编译夹具 tests/cli_fixture.cc（刻意不进 CMake：夹具不是产品），只要求
  # 构建目录里已经有 keel-cli 与 libkeel_pal.a；x86 实测 ~12 s。
  add_test(NAME cli_test
    COMMAND bash ${CMAKE_CURRENT_SOURCE_DIR}/tests/cli_test.sh ${CMAKE_CURRENT_BINARY_DIR})
  set_tests_properties(cli_test PROPERTIES LABELS "fast" TIMEOUT 300)
  if(KEEL_SANITIZERS)
    # RK3588 ASan 上 doctor 单次约数秒，整份脚本会超过 300 s。
    set_tests_properties(cli_test PROPERTIES TIMEOUT 900)
  endif()

  # ------------------------------------------------------------ 组件插件装载语义
  # tests/plugin_abi_test.cc：`runtime.h` 的 LoadPlugin 到底怎么判成败，以及跨 DSO
  # 的进程级单例（detail::Counters() / cdr::detail::GetRegistry()）是不是同一个对象。
  # 覆盖：正常加载（size 必须增加）/ 重复加载（false + 点名已注册的组件）/ 无入口
  # 符号 / 无 ABI 符号 / ABI 版本不符 / 宿主与插件各取一次单例地址与语义。
  #
  # ENABLE_EXPORTS（= `-rdynamic`）**不是可选项**：GCC 把 inline 函数里的 static 标
  # 成 STB_GNU_UNIQUE，但 UNIQUE 只在**宿主也导出该符号**时才跨 DSO 合并（实测见
  # include/keel/dso.h）；没有它，插件里的 Counters()/GetRegistry() 是另一份对象，
  # 而且零报错。keel-run 同理，见下面的 keel-run 目标。
  keel_add_test(plugin_abi_test ARGS ${CMAKE_CURRENT_BINARY_DIR}
    LIBRARIES ${CMAKE_DL_LIBS} TIMEOUT 120)
  set_target_properties(plugin_abi_test PROPERTIES ENABLE_EXPORTS ON)
  # 负向另一半：同一个探针插件装进一个**故意不导出**动态符号的宿主，必须被拒绝。
  # 这个目标**不能**加 ENABLE_EXPORTS（测试自己会断言前提成立）。
  keel_add_test(plugin_dso_split_test ARGS ${CMAKE_CURRENT_BINARY_DIR}
    LIBRARIES ${CMAKE_DL_LIBS} TIMEOUT 60)

  # ------------------------------------------------------------ C ABI（链接 keel_c）
  keel_add_test(capi_test LIBRARIES keel_c TIMEOUT 300)
  keel_add_test(capi_runtime_test LIBRARIES keel_c TIMEOUT 300)
  keel_add_test(capi_param_abi_test
    SOURCES tests/capi_param_test.cc
    LIBRARIES keel_c
    TIMEOUT 300)

  # ------------------------------------------------------------ 示例即端到端测试
  # `examples/pipeline_ipc.cc`（跨进程示例）用 fork + execl 拉起子进程，已在
  # Linux 上单独验证，但不注册成 ctest：它会额外拉起进程，不适合放进默认测试
  # 集合（见 examples/pipeline_ipc.md）。不过跨进程套件 scripts/xproc.sh 需要
  # 它的二进制，所以这里只构建、不 add_test。
  keel_add_test(pipeline SOURCES examples/pipeline.cc TIMEOUT 300)
  keel_add_test(robot_app SOURCES examples/robot_app.cc TIMEOUT 300)
  keel_add_test(let_pipeline SOURCES examples/let_pipeline.cc ARGS --compare TIMEOUT 300)

  add_executable(pipeline_ipc examples/pipeline_ipc.cc)
  target_link_libraries(pipeline_ipc PRIVATE keel_pal)
  keel_apply_build_flags(pipeline_ipc)

  # ------------------------------------------------------------ 浸泡 / 泄漏 / 模糊
  keel_add_test(soak_test LABELS "slow;soak" TIMEOUT 900)
  keel_add_test(leak_test TIMEOUT 300)

  keel_add_test(fuzz_e2e LABELS "slow;fuzz" TIMEOUT 900)
  keel_add_test(fuzz_config LABELS "slow;fuzz" TIMEOUT 900)
  keel_add_test(fuzz_recorder TIMEOUT 900 ARGS --iters 50000 LABELS "slow;fuzz")
  # yaml 解析器是逐字节手写的解析器：cap 掉 deep-key-nest 的 O(levels²) 构造后
  # 50000 次约 15 s（约 3.3k 次/秒，见 docs/57 §2.4），ctest 里保持与
  # fuzz_recorder 相同的迭代数。
  # 自检种子 24 已定案为"测试装置用 const char* 存种子、在 NUL 处截断"，不是
  # 解析器放行控制字节；修复与证据见 docs/57 §2。
  keel_add_test(fuzz_yaml TIMEOUT 900 ARGS --iters 50000 LABELS "slow;fuzz")

  # 打印注册总数，方便确认 configure 真的枚举到了测试。
  get_property(keel_test_list DIRECTORY PROPERTY TESTS)
  list(LENGTH keel_test_list keel_test_count)
  message(STATUS "keel: 已注册 ${keel_test_count} 个 ctest 测试（ctest -L fast 只跑 fast）")
endif()

# ---------------------------------------------------------------- keel-cli（运维命令行）
# tools/keel_cli.cc：doctor / top / ls / analyze / graph。头文件里的能力都是
# inline 或 keel_pal 里已有的实现，因此只链接 keel_pal（它 PUBLIC 带 keel::keel）。
# tools/graph_render.h 由同目录的引号 include 找到，不需要额外 include 目录。
#
# keel_c 只为一个符号而链：`--version` 要报**链接进来的库 ABI**
# （keel_abi_version()），而不是只复述头文件里的 KEEL_ABI_VERSION。两者都打印，
# 不一致时 `--version` 返回 1，这样"头文件与库对不上"的二进制无法装作正常。
add_executable(keel-cli tools/keel_cli.cc)
target_link_libraries(keel-cli PRIVATE keel::keel keel_pal keel_c)
keel_apply_build_flags(keel-cli)

# keel-monitor：独立入口，不并进 keel-cli 的子命令。调试读者名额在建段时预留。
add_executable(keel-monitor tools/keel_monitor.cc)
target_link_libraries(keel-monitor PRIVATE keel::keel keel_pal)
target_include_directories(keel-monitor PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/tools)
keel_apply_build_flags(keel-monitor)

# ---------------------------------------------------------------- keel-run（部署图启动器）
# tools/keel_run.cc：解析部署图 -> 选 profile -> Validate -> 启动计划 -> 装配
# （Context::Build 建段/建服务端/建客户端）-> 起 Scheduler -> 跑 N 秒或等 SIGINT
# -> 停（等当前拍跑完）-> 报告。
#
# 装配与停机顺序全部在 include/keel/runtime.h（header-only），所以本目标只有一个
# 翻译单元：参数 / 信号 / 排空窗口 / 报告 / 退出码。CMAKE_DL_LIBS 是给 runtime.h 的
# LoadPlugin（dlopen）用的——老 glibc 上 dlopen 还在独立 libdl 里。
add_executable(keel-ros-bridge tools/keel_ros_bridge.cc)
target_link_libraries(keel-ros-bridge PRIVATE keel::keel keel_pal keel_net)
keel_apply_build_flags(keel-ros-bridge)

add_executable(keel-wcet tools/keel_wcet.cc)
target_link_libraries(keel-wcet PRIVATE keel::keel keel_pal)
keel_apply_build_flags(keel-wcet)

add_executable(keel-trace tools/keel_trace.cc)
target_link_libraries(keel-trace PRIVATE keel::keel keel_pal)
keel_apply_build_flags(keel-trace)

add_executable(w4_e2e tools/w4_e2e.cc)
target_link_libraries(w4_e2e PRIVATE keel::keel keel_pal)
keel_apply_build_flags(w4_e2e)

add_executable(fill_metrics tools/fill_metrics.cc)
target_link_libraries(fill_metrics PRIVATE keel::keel keel_pal)
keel_apply_build_flags(fill_metrics)

add_executable(keel-someip tools/keel_someip.cc)
target_link_libraries(keel-someip PRIVATE keel::keel keel_pal keel_net)
keel_apply_build_flags(keel-someip)

add_executable(keel_front tools/keel.cc)
set_target_properties(keel_front PROPERTIES OUTPUT_NAME keel)
target_link_libraries(keel_front PRIVATE keel::keel keel_pal)
keel_apply_build_flags(keel_front)
add_test(NAME keel_ros_bridge_self COMMAND keel-ros-bridge --self-test)
add_test(NAME keel_someip_self COMMAND keel-someip --self-test)

add_executable(keel-run tools/keel_run.cc)
target_link_libraries(keel-run PRIVATE keel::keel keel_pal keel_net ${CMAKE_DL_LIBS})
keel_apply_build_flags(keel-run)
# 跨 DSO 单例：keel-run 会 dlopen 插件（`--plugin`），宿主那份 `detail::Counters()`
# 与 `cdr::detail::GetRegistry()` 必须导出到动态符号表，插件里的 inline 代码才会绑定
# 到同一个对象（UNIQUE 符号只在"宿主也导出"时跨 DSO 合并，见 include/keel/dso.h）。
# 少了这一行，`LoadPlugin` 的闸门会**拒绝**加载插件——这是刻意的：静默分家（计数各记
# 一半、插件注册的 CDR 类型宿主查不到）比拒绝加载难查得多。
set_target_properties(keel-run PROPERTIES ENABLE_EXPORTS ON)

find_path(KEEL_MCAP_INCLUDE mcap/writer.hpp
  HINTS /opt/ros/jazzy/include/mcap_vendor /opt/ros/kilted/include/mcap_vendor
        /opt/ros/humble/include/mcap_vendor)
find_library(KEEL_MCAP_LIBRARY mcap
  HINTS /opt/ros/jazzy/lib /opt/ros/kilted/lib /opt/ros/humble/lib)
find_library(KEEL_ZSTD_LIBRARY zstd)
if(KEEL_MCAP_INCLUDE AND KEEL_ZSTD_LIBRARY AND (KEEL_MCAP_LIBRARY OR EXISTS "${KEEL_MCAP_INCLUDE}/mcap/writer.inl"))
  add_executable(keel-rec tools/keel_rec.cc)
  target_include_directories(keel-rec PRIVATE ${KEEL_MCAP_INCLUDE})
  target_link_libraries(keel-rec PRIVATE keel::keel keel_pal ${KEEL_ZSTD_LIBRARY})
  if(KEEL_MCAP_LIBRARY)
    target_link_libraries(keel-rec PRIVATE ${KEEL_MCAP_LIBRARY})
    get_filename_component(KEEL_MCAP_LIBDIR "${KEEL_MCAP_LIBRARY}" DIRECTORY)
    set_target_properties(keel-rec PROPERTIES BUILD_RPATH "${KEEL_MCAP_LIBDIR}")
  else()
    target_compile_definitions(keel-rec PRIVATE MCAP_IMPLEMENTATION)
  endif()
  keel_apply_build_flags(keel-rec)
endif()

# ---------------------------------------------------------------- 组件插件（真 .so）
# tools/keel_run_plugin_demo.cc：一个**真的**组件插件——导出 keel_runtime_plugin_abi
# 与 keel_runtime_register 两个符号。tests/keel_run_test.sh 用它把 `keel-run --plugin`
# 这条动态加载路径整个跑一遍（--list-components 列出插件组件 / 真跑并验证数据流过
# 插件 / 四种失败形态）。
#
# 它链接 keel::pal，因为它用了 `ComponentContext::NowNs()`——那个 inline 方法内部
# 调 `pal::MonotonicNs()`。这是"插件到底需不需要 PAL"这个问题的**实测答案**：
# 数据面（Publish / Read / Counter / Histogram）是纯头文件，时钟/参数/健康这几类
# 薄封装要 PAL。链接进来的是插件自己的副本，宿主不需要 `-rdynamic` 导出任何符号。
#
# 为什么是 MODULE 而不是 SHARED：它本来就不是拿来链接的，只是给 dlopen 用的。
# PREFIX "" 让产物就叫 keel_plugin_demo.so（报告的示例命令里少一层 lib 前缀）。
#
# -Wl,--no-undefined 是**契约检查**，不是洁癖：插件对外的未定义符号只应该来自
# libc / libstdc++。一旦它引用了主程序里才有的符号（而可执行文件默认**不**导出
# 动态符号），dlopen(RTLD_NOW) 就会在启动时失败——把这条错误从"客户现场的第一次
# 启动"提前到"链接时"。
add_library(keel_plugin_demo MODULE tools/keel_run_plugin_demo.cc)
target_link_libraries(keel_plugin_demo PRIVATE keel::pal)
set_target_properties(keel_plugin_demo PROPERTIES PREFIX "")
target_link_options(keel_plugin_demo PRIVATE -Wl,--no-undefined)
keel_apply_build_flags(keel_plugin_demo)

if(KEEL_BUILD_TESTS)
  # 下面两个坏插件要"ABI 版本号正确、只有布局/指纹不对"，所以需要当前的 kPluginAbi。
  # 不能把 1 写死在 fixture 里：下一次 bump 之后它会静默退化成"版本不符"用例，
  # 反而证明不了布局闸门。直接从 runtime.h 解析那一行定义；解析不到就让配置失败，
  # 绝不悄悄跳过。
  # 注意用 file(READ) 而不是 file(STRINGS)：STRINGS 的结果是 CMake 列表，行内的
  # 分号会被列表机制转义成 `\;`，正则 `;$` 就再也匹配不上（踩过一次）。
  file(READ "${CMAKE_CURRENT_SOURCE_DIR}/include/keel/runtime.h" _keel_plugin_abi_text)
  string(REGEX REPLACE "[\r\n]" " " _keel_plugin_abi_flat "${_keel_plugin_abi_text}")
  string(REGEX REPLACE ".*constexpr uint64_t kPluginAbi = ([0-9]+);.*" "\\1"
         KEEL_PLUGIN_TEST_ABI "${_keel_plugin_abi_flat}")
  if(NOT KEEL_PLUGIN_TEST_ABI MATCHES "^[0-9]+$")
    message(FATAL_ERROR
      "无法从 include/keel/runtime.h 解析 kPluginAbi（得到 \"${KEEL_PLUGIN_TEST_ABI}\"）")
  endif()

  # 五个"坏插件"（同一个 tests/keel_run_plugin_bad.cc 编五次），只为证明宿主会
  # **拒绝**它们而不是 UB：
  #   keel_plugin_nosym   一个没有 keel 入口符号的 .so（根本不是组件插件）
  #   keel_plugin_noabi   只有 keel_runtime_register（ABI 约定之前的旧插件形态）
  #   keel_plugin_badabi  两个符号都有，但 keel_runtime_plugin_abi() 报的版本对不上
  #   keel_plugin_nolayout  版本对，但没有布局指纹符号（本轮之前编的插件形态）
  #   keel_plugin_badlayout 版本对，指纹是编造的（"加字段忘了 bump"的替身）
  # 五者都不 include 任何 keel 头文件：被拒绝的插件里有什么代码，与"拒绝"这件事无关。
  add_library(keel_plugin_nosym MODULE tests/keel_run_plugin_bad.cc)
  target_compile_definitions(keel_plugin_nosym PRIVATE KEEL_PLUGIN_BAD_NOSYM=1)
  add_library(keel_plugin_noabi MODULE tests/keel_run_plugin_bad.cc)
  target_compile_definitions(keel_plugin_noabi PRIVATE KEEL_PLUGIN_BAD_NOABI=1)
  add_library(keel_plugin_badabi MODULE tests/keel_run_plugin_bad.cc)
  add_library(keel_plugin_nolayout MODULE tests/keel_run_plugin_bad.cc)
  target_compile_definitions(keel_plugin_nolayout PRIVATE
    KEEL_PLUGIN_BAD_NO_LAYOUT=1
    KEEL_PLUGIN_TEST_ABI=${KEEL_PLUGIN_TEST_ABI})
  add_library(keel_plugin_badlayout MODULE tests/keel_run_plugin_bad.cc)
  target_compile_definitions(keel_plugin_badlayout PRIVATE
    KEEL_PLUGIN_BAD_LAYOUT=1
    KEEL_PLUGIN_TEST_ABI=${KEEL_PLUGIN_TEST_ABI})
  foreach(bad_plugin IN ITEMS keel_plugin_nosym keel_plugin_noabi keel_plugin_badabi
                            keel_plugin_nolayout keel_plugin_badlayout)
    set_target_properties(${bad_plugin} PROPERTIES PREFIX "")
    target_link_options(${bad_plugin} PRIVATE -Wl,--no-undefined)
    keel_apply_build_flags(${bad_plugin})
  endforeach()

  # 探针插件（tests/plugin_probe.cc）：一个**合规**的组件插件，除两个入口符号外还
  # 导出几个 keel_probe_* 观测点，用来从插件这一侧读 detail::Counters() 与
  # cdr::detail::GetRegistry()。"两边是不是同一个对象"这类判据只能在两个 DSO 里
  # 各取一次，同一个可执行文件里测不出来。
  add_library(keel_plugin_probe MODULE tests/plugin_probe.cc)
  target_link_libraries(keel_plugin_probe PRIVATE keel::pal)
  set_target_properties(keel_plugin_probe PROPERTIES PREFIX "")
  target_link_options(keel_plugin_probe PRIVATE -Wl,--no-undefined)
  keel_apply_build_flags(keel_plugin_probe)

  # 合规但什么都不注册的插件（tests/plugin_empty.cc）：入口符号与 ABI 都对，
  # keel_runtime_register 一个组件都不加 -> LoadPlugin 必须用 size 判据拒绝它。
  add_library(keel_plugin_empty MODULE tests/plugin_empty.cc)
  # 只 include 头文件、不调 PAL：链 keel::keel（INTERFACE）就够，不需要 keel_pal。
  target_link_libraries(keel_plugin_empty PRIVATE keel::keel)
  set_target_properties(keel_plugin_empty PROPERTIES PREFIX "")
  target_link_options(keel_plugin_empty PRIVATE -Wl,--no-undefined)
  keel_apply_build_flags(keel_plugin_empty)

  # ------------------------------------------------------------ 布局指纹"自动失效"
  #
  # tools/keel_run_plugin_demo.cc 再编一份，但 include 的是 **build 目录里的一份
  # 头文件副本**：副本的 ComponentBuildInput 末尾多了一个 uint64_t，而 kPluginAbi
  # 一个字符都没动。于是宿主与这个插件：
  #   宿主 abi == 插件 abi            （手工版本闸门会放行）
  #   宿主 layout != 插件 layout      （指纹闸门必须拒绝）
  # tests/plugin_abi_test.cc 的 [5] 先把这两个值从插件里直接读出来断言，再走
  # LoadPlugin 断言拒绝理由确实是"布局不符"。这就是"给结构体加字段、不用记得 bump
  # 也会失效"的可重复证明；源树里的 include/ 不被修改，所有替换只发生在 build 目录。
  set(KEEL_STALE_LAYOUT_INCLUDE "${CMAKE_CURRENT_BINARY_DIR}/plugin_stale_layout_include")
  file(REMOVE_RECURSE "${KEEL_STALE_LAYOUT_INCLUDE}")
  file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/include/keel"
       DESTINATION "${KEEL_STALE_LAYOUT_INCLUDE}")
  set(_keel_stale_runtime_h "${KEEL_STALE_LAYOUT_INCLUDE}/keel/runtime.h")
  file(READ "${_keel_stale_runtime_h}" _keel_stale_runtime_text)
  set(_keel_stale_marker "std::string* error = nullptr;")
  # 不能用 string(REGEX MATCHALL)：命中的文本里有分号，会被 CMake 当成分隔符拆成
  # 两个列表元素，长度永远不是 1。用 FIND + REPLACE 检查"恰好出现一次"。
  string(FIND "${_keel_stale_runtime_text}" "${_keel_stale_marker}" _keel_stale_first)
  if(_keel_stale_first EQUAL -1)
    message(FATAL_ERROR
      "布局指纹测试的注入点没找到：runtime.h 里没有 \"${_keel_stale_marker}\"")
  endif()
  string(REPLACE "${_keel_stale_marker}" "" _keel_stale_runtime_stripped
         "${_keel_stale_runtime_text}")
  string(FIND "${_keel_stale_runtime_stripped}" "${_keel_stale_marker}"
              _keel_stale_second)
  if(NOT _keel_stale_second EQUAL -1)
    # 只报"出现多次"会让下一个人 grep 到一处、把上面这段诊断重新做一遍，所以把第二
    # 处的实际内容一起打出来（"计数"永远不如"把命中的东西摊开"有信息量）。
    string(LENGTH "${_keel_stale_runtime_stripped}" _keel_stale_stripped_length)
    math(EXPR _keel_stale_window_begin "${_keel_stale_second} - 80")
    if(_keel_stale_window_begin LESS 0)
      set(_keel_stale_window_begin 0)
    endif()
    math(EXPR _keel_stale_window_length
         "${_keel_stale_stripped_length} - ${_keel_stale_window_begin}")
    if(_keel_stale_window_length GREATER 160)
      set(_keel_stale_window_length 160)
    endif()
    string(SUBSTRING "${_keel_stale_runtime_stripped}" ${_keel_stale_window_begin}
           ${_keel_stale_window_length} _keel_stale_window)
    message(FATAL_ERROR
      "布局指纹测试的注入点不唯一：runtime.h 里 \"${_keel_stale_marker}\" 出现多次；\n"
      "第二处在（去掉第一处后的）偏移 ${_keel_stale_second}，附近内容是：\n"
      "------------\n${_keel_stale_window}\n------------")
  endif()
  string(REPLACE "${_keel_stale_marker}"
         "${_keel_stale_marker}\n    // Injected by CMakeLists.txt for the layout-fingerprint test: one extra\n    // field, no kPluginAbi bump. See tests/plugin_abi_test.cc [5].\n    uint64_t keel_stale_layout_probe = 0;"
         _keel_stale_runtime_text "${_keel_stale_runtime_text}")
  file(WRITE "${_keel_stale_runtime_h}" "${_keel_stale_runtime_text}")
  # 头文件（或 demo 源）改了要让 cmake 重新配置，副本才会跟着刷新。只盯 runtime.h
  # 不够：deployment.h / channel.h 的布局变化同样要进 stale 副本，否则副本会和
  # 当前的 demo 源码对不上、编译失败。CONFIGURE_DEPENDS 也覆盖"新增头文件"。
  file(GLOB_RECURSE _keel_stale_deps CONFIGURE_DEPENDS
       "${CMAKE_CURRENT_SOURCE_DIR}/include/keel/*.h")
  list(APPEND _keel_stale_deps "${CMAKE_CURRENT_SOURCE_DIR}/tools/keel_run_plugin_demo.cc")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${_keel_stale_deps})

  add_library(keel_plugin_stale_layout MODULE tools/keel_run_plugin_demo.cc)
  target_link_libraries(keel_plugin_stale_layout PRIVATE keel::pal)
  # BEFORE：让 "keel/..." 先解析到副本；keel::pal 的 INTERFACE include 会带进真目录。
  target_include_directories(keel_plugin_stale_layout BEFORE PRIVATE
                             "${KEEL_STALE_LAYOUT_INCLUDE}")
  set_target_properties(keel_plugin_stale_layout PROPERTIES PREFIX "")
  target_link_options(keel_plugin_stale_layout PRIVATE -Wl,--no-undefined)
  keel_apply_build_flags(keel_plugin_stale_layout)

  # ctest 只依赖"构建全部目标"，但显式声明依赖让 `--target plugin_abi_test` 也能
  # 一次把插件 .so 建出来（否则单跑一个目标会找不到插件文件）。
  add_dependencies(plugin_abi_test keel_plugin_demo keel_plugin_probe keel_plugin_nosym
                   keel_plugin_noabi keel_plugin_badabi keel_plugin_nolayout
                   keel_plugin_badlayout keel_plugin_empty keel_plugin_stale_layout)
  add_dependencies(plugin_dso_split_test keel_plugin_probe)
endif()

# ---------------------------------------------------------------- keel-gen（.kidl 代码生成器）
# tools/keel_gen.cc：.kidl -> <Type>_gen.h / channels_gen.h / graph_gen.h / manifest.json。
# 只依赖标准库；生成物才依赖 include/。端到端验收在 tests/kidl_test.sh（该脚本自己
# 编译这个工具，所以不依赖本 target 是否被构建）。
add_executable(keel-gen tools/keel_gen.cc)
target_link_libraries(keel-gen PRIVATE keel::keel)
keel_apply_build_flags(keel-gen)

# ---------------------------------------------------------------- 基准
if(KEEL_BUILD_BENCH)
  add_executable(keel_bench bench/bench_main.cc)
  target_link_libraries(keel_bench PRIVATE keel::keel Threads::Threads)
  keel_apply_build_flags(keel_bench)
endif()

# 构建结束时打印关键路径与开关，失败时方便定位。
message(STATUS "keel: build type      = ${CMAKE_BUILD_TYPE}")
message(STATUS "keel: sanitizers      = ${KEEL_SANITIZERS}")
message(STATUS "keel: warnings-as-err = ${KEEL_WERROR}")
message(STATUS "keel: tests/bench     = ${KEEL_BUILD_TESTS}/${KEEL_BUILD_BENCH}")
