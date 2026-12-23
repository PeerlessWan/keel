#!/usr/bin/env bash
# Keel POSIX 自检：在 Linux 上一条命令回答"PAL 的 POSIX 实现能不能编译、能不能
# 链接、能不能跑"，以及"Linux-first 的 CMake 结构对不对"。
#
# 用法:
#   bash scripts/check_posix.sh             # CMake 契约 + 语法检查 + 链接 + 运行时冒烟
#   bash scripts/check_posix.sh --no-run    # 同上，但不跑冒烟程序（交叉编译、/dev/shm 不可用时）
#   bash scripts/check_posix.sh --cmake     # 额外用 build_linux.sh 配置、构建并跑 ctest -L fast
#   CXX=clang++ bash scripts/check_posix.sh # 换编译器
#
# 环境变量: CXX（默认 g++）、CXXFLAGS（追加编译选项，按空格拆开）
# 退出码: 0 全绿；1 有失败项；2 用法错误 / 不在 Linux 上
#
# 说明: 本脚本只支持 Linux（Windows 分支已从仓库移除）。它和 CMakeLists.txt
#       保持同一套契约：只编译 src/pal/*_posix.cc、必须有 keel / keel_pal /
#       keel_c 三个目标、链接 Threads::Threads 与（可选的）librt。

set -euo pipefail

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/check_posix.sh [--no-run] [--cmake]

  (无参数)    CMake 契约检查 -> 语法检查所有 src/pal/*_posix.cc -> 编译成 .o
              -> 链接最小冒烟程序 -> 运行
  --no-run    同上，但不运行冒烟程序（交叉编译或 /dev/shm 不可写时用）
  --cmake     额外执行 scripts/build_linux.sh --clean --fast（配置 + 构建 + ctest -L fast）
  -h, --help  显示本帮助

环境变量:
  CXX         编译器，默认 g++（也可以是 clang++）
  CXXFLAGS    追加的编译选项，例如 CXXFLAGS="-fsanitize=address"
  JOBS        --cmake 阶段传给 build_linux.sh 的并行度，默认 nproc
USAGE_EOF
}

run_smoke=1
with_cmake=0
for arg in "$@"; do
    case "${arg}" in
        --no-run) run_smoke=0 ;;
        --cmake) with_cmake=1 ;;
        -h | --help)
            usage
            exit 0
            ;;
        *)
            printf '未知参数: %s（--help 看用法）\n' "${arg}" >&2
            exit 2
            ;;
    esac
done

case "$(uname -s)" in
    Linux) ;;
    *)
        printf '[skip] 本脚本只验证 Linux（当前: %s）\n' "$(uname -s)" >&2
        exit 2
        ;;
esac

script_dir="$(dirname "${BASH_SOURCE[0]}")"
root="$(cd "${script_dir}/.." && pwd)"
cxx="${CXX:-g++}"
jobs="${JOBS:-$(nproc 2>/dev/null || echo 2)}"
case "${jobs}" in
    '' | *[!0-9]*) printf '[FAIL] JOBS 需要正整数（当前: %s）\n' "${jobs}" >&2; exit 2 ;;
    0) printf '[FAIL] JOBS 必须大于 0\n' >&2; exit 2 ;;
esac

# ---------------------------------------------------------------- CMake 契约
# CMakeLists.txt 必须保持 Linux-first：不引用 *_win.cc，且三个目标齐全。
check_cmake_contract() {
    local cmake_file="${root}/CMakeLists.txt"
    local rc=0
    if [ ! -f "${cmake_file}" ]; then
        printf '[FAIL] 缺少 %s\n' "${cmake_file}" >&2
        return 1
    fi

    # 去掉行尾注释再查，避免把"已移除 Windows 实现"的说明文字当成源文件。
    local active
    active="$(sed 's/#.*$//' "${cmake_file}")"
    if printf '%s\n' "${active}" | grep -Eq '[A-Za-z0-9_]+_win\.cc'; then
        printf '[FAIL] CMakeLists.txt 仍在编译 Windows 平台源文件（*_win.cc）\n' >&2
        rc=1
    else
        printf '[check] CMakeLists: 未引用 *_win.cc（POSIX-only）\n'
    fi

    local target
    for target in keel keel_pal keel_c; do
        if printf '%s\n' "${active}" | grep -Eq "add_library\\(${target}([[:space:]]|\\))"; then
            printf '[check] CMakeLists: 目标 %s 存在\n' "${target}"
        else
            printf '[FAIL] CMakeLists.txt 缺少目标 %s\n' "${target}" >&2
            rc=1
        fi
    done

    if printf '%s\n' "${active}" | grep -q 'find_package(Threads REQUIRED)'; then
        printf '[check] CMakeLists: find_package(Threads REQUIRED)\n'
    else
        printf '[FAIL] CMakeLists.txt 没有 find_package(Threads REQUIRED)\n' >&2
        rc=1
    fi

    return "${rc}"
}

if ! check_cmake_contract; then
    printf '[FAIL] CMake 契约检查未通过\n' >&2
    exit 1
fi

# 只验证 POSIX 实现；顺序无关，glob 保证新加的 *_posix.cc 不会被漏掉。
sources=()
for src in "${root}"/src/pal/*_posix.cc; do
    [ -e "${src}" ] || continue
    sources+=("${src}")
done
if [ "${#sources[@]}" -eq 0 ]; then
    printf '[FAIL] 没找到 src/pal/*_posix.cc\n' >&2
    exit 1
fi

if ! command -v "${cxx}" >/dev/null 2>&1; then
    printf '[FAIL] 找不到编译器 %s（用 CXX=... 指定）\n' "${cxx}" >&2
    exit 1
fi

# 与 CMakeLists.txt 的 -Wall -Wextra -Werror -O2 对齐；-pthread 是编译+链接都要的。
flags=(-std=c++17 -Wall -Wextra -Werror -O2 -I"${root}/include" -pthread)
if [ -n "${CXXFLAGS:-}" ]; then
    # 故意做单词拆分：CXXFLAGS 就是一串选项。
    # shellcheck disable=SC2206
    flags+=(${CXXFLAGS})
fi

libc_banner="$(getconf GNU_LIBC_VERSION 2>/dev/null || true)"
printf '[env] 编译器 : %s\n' "${cxx}"
printf '[env] libc   : %s\n' "${libc_banner:-unknown（非 glibc，走 sem_timedwait 兼容路径）}"
printf '[env] 仓库   : %s\n' "${root}"
printf '[env] 源文件 : %d 个 src/pal/*_posix.cc\n' "${#sources[@]}"

if [ -d /dev/shm ] && [ -w /dev/shm ]; then
    printf '[env] /dev/shm: 可写\n'
else
    printf '[warn] /dev/shm 不可写：运行时冒烟会失败（容器需要 --shm-size 或挂载 /dev/shm）\n' >&2
fi
shm_name_max="$(getconf NAME_MAX /dev/shm 2>/dev/null || true)"
printf '[env] NAME_MAX(/dev/shm): %s\n' "${shm_name_max:-unknown}"

work="$(mktemp -d "${TMPDIR:-/tmp}/keel-posix.XXXXXX")"
cleanup() {
    rm -rf "${work}"
}
trap cleanup EXIT

failed=0
record_failure() {
    printf '[FAIL] %s\n' "$*" >&2
    failed=1
}

# 语法检查：-fsyntax-only 只过编译前端，不产出 .o，不链接。
check_syntax() {
    local src="$1"
    shift
    printf '[check] 语法 %s %s\n' "${src}" "$*"
    if ! "${cxx}" "${flags[@]}" "$@" -fsyntax-only "${src}"; then
        record_failure "语法检查未通过: ${src} $*"
    fi
}

for src in "${sources[@]}"; do
    check_syntax "${src}"
done

# 兼容路径：glibc < 2.30 或 musl 没有 sem_clockwait，会走 sem_timedwait 分支。
# 这条分支必须也能编译，否则在旧发行版上直接构建失败。
if [ -e "${root}/src/pal/notify_posix.cc" ]; then
    check_syntax "${root}/src/pal/notify_posix.cc" -DKEEL_POSIX_NO_SEM_CLOCKWAIT=1
fi

objects=()
for src in "${sources[@]}"; do
    name="${src##*/}"
    name="${name%.cc}"
    obj="${work}/${name}.o"
    printf '[check] 编译 %s\n' "${src}"
    if ! "${cxx}" "${flags[@]}" -c "${src}" -o "${obj}"; then
        record_failure "编译失败: ${src}"
    fi
    objects+=("${obj}")
done

cat >"${work}/smoke.cc" <<'SMOKE_EOF'
// 最小冒烟程序：只验证 POSIX 段与命名信号量的基本往返，不测性能。
#include <unistd.h>

#include <cstdio>
#include <string>

#include "keel/pal/notify.h"
#include "keel/pal/shm.h"

namespace {

int Fail(const char* what) {
    std::fprintf(stderr, "[smoke] FAIL: %s\n", what);
    return 1;
}

}  // namespace

int main() {
    const std::string tag =
        "keel_posix_check_" + std::to_string(static_cast<long long>(::getpid()));

    auto seg = keel::pal::ShmSegment::Create(tag, 4096);
    if (!seg.has_value())
        return Fail("ShmSegment::Create");
    static_cast<unsigned char*>(seg->data())[0] = 0x5a;

    {
        auto opened = keel::pal::ShmSegment::Open(tag, 4096);
        if (!opened.has_value())
            return Fail("ShmSegment::Open");
        if (static_cast<unsigned char*>(opened->data())[0] != 0x5a)
            return Fail("共享内存内容不一致");
        // 请求比实际段大：必须返回失败，不能 mmap 成功后在访问时收 SIGBUS。
        if (keel::pal::ShmSegment::Open(tag, 8192).has_value())
            return Fail("超过段大小的 Open 应当失败");
    }

    auto sig = keel::pal::Notifier::Create(tag + ".sig");
    if (!sig.has_value())
        return Fail("Notifier::Create");
    if (sig->Wait(0))
        return Fail("空信号量 Wait(0) 应为 false");
    sig->Signal();
    if (!sig->Wait(1000000ull))
        return Fail("Signal 之后 1 ms 内应被唤醒");
    if (sig->Wait(1000000ull))
        return Fail("计数已被取走，第二次 Wait 应超时");

    {
        auto opened = keel::pal::Notifier::Open(tag + ".sig");
        if (!opened.has_value())
            return Fail("Notifier::Open");
        // 同名再 Create 必须失败：O_EXCL 语义要和旧 Windows 实现一致。
        if (keel::pal::Notifier::Create(tag + ".sig").has_value())
            return Fail("重复 Notifier::Create 应当失败");
    }

    std::printf("[smoke] OK: 共享内存读写一致，信号量 Signal/Wait 往返正常\n");
    return 0;
}
SMOKE_EOF

linked=0
# glibc < 2.34 里 shm_open / clock_gettime 在 librt（CMake 里也会条件链接）；
# glibc ≥ 2.34 的 librt 是空壳，musl 干脆没有独立的 librt，所以失败一次再退回。
link_libs=(-lrt)
printf '[check] 链接冒烟程序\n'
if "${cxx}" "${flags[@]}" "${work}/smoke.cc" "${objects[@]}" "${link_libs[@]}" -o "${work}/smoke"; then
    linked=1
elif "${cxx}" "${flags[@]}" "${work}/smoke.cc" "${objects[@]}" -o "${work}/smoke"; then
    linked=1
    printf '[warn] 没有可用的 librt（musl?）：本次不链接 -lrt 也通过了\n' >&2
else
    record_failure "链接失败（检查是否漏了 -lrt / -pthread）"
fi

if [ "${run_smoke}" -eq 1 ] && [ "${linked}" -eq 1 ] && [ "${failed}" -eq 0 ]; then
    printf '[check] 运行冒烟程序\n'
    if ! "${work}/smoke"; then
        record_failure "冒烟程序返回非 0"
    fi
fi

# ---------------------------------------------------------------- CMake 全链路
if [ "${with_cmake}" -eq 1 ] && [ "${failed}" -eq 0 ]; then
    base_script="${root}/scripts/build_linux.sh"
    if [ ! -f "${base_script}" ]; then
        record_failure "缺少 scripts/build_linux.sh"
    elif [ ! -x "${base_script}" ] && ! command -v bash >/dev/null 2>&1; then
        record_failure "无法用 bash 运行 scripts/build_linux.sh"
    else
        cmake_build="${work}/cmake-build"
        printf '[check] CMake 全链路: configure + build + ctest -L fast\n'
        printf '[check] 构建目录: %s\n' "${cmake_build}"
        if ! KEEL_BUILD_DIR="${cmake_build}" bash "${base_script}" \
            --clean --fast --jobs "${jobs}"; then
            record_failure "build_linux.sh --clean --fast 失败（见上面的 CMake/编译/ctest 输出）"
        fi
    fi
elif [ "${with_cmake}" -eq 1 ]; then
    printf '[skip] 前面的检查已失败，跳过 CMake 全链路\n' >&2
fi

# ---------------------------------------------------------------- 结果
if [ "${failed}" -ne 0 ]; then
    printf '[结果] 有失败项，见上面的 [FAIL]\n' >&2
    exit 1
fi
if [ "${with_cmake}" -eq 1 ]; then
    printf '[结果] POSIX 语法/编译/链接/冒烟 + CMake 全链路 全部通过\n'
else
    printf '[结果] POSIX 语法/编译/链接/冒烟 全部通过\n'
fi
