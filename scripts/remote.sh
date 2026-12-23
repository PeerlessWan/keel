#!/usr/bin/env bash
# 在远端 Linux 测试机上执行命令 / 同步工作区。
#
# 用法:
#   bash scripts/remote.sh -Target x86 -Command "uname -a"
#   bash scripts/remote.sh -Target jetson -Command "g++ --version"
#   bash scripts/remote.sh -Target x86 -Push                  # 同步工作区到 /tmp/keel
#   bash scripts/remote.sh -Target x86 -Push -Fresh           # 先删远端目录再传
#   bash scripts/remote.sh -Target x86 -Dir /tmp/keel -InRepo -Command "./scripts/build_linux.sh"
#
# 目标: x86 | rk3588 | jetson
#
# 认证顺序：
#   1) 有 ssh 密钥就直接用（BatchMode 不需要密码时最省事）；
#   2) 否则用密码：装了 sshpass 就用它，没有就走 SSH_ASKPASS；
#   3) 密码来自环境变量 KEEL_SSH_PASSWORD（所有目标共用）或
#      KEEL_SSH_PASSWORD_<TARGET>（如 KEEL_SSH_PASSWORD_RK3588）；
#      都没有时读取本机 docs/test-machine（该文件不入库）。
#
# 退出码: 0 成功；其它 = 远端命令/shell 的退出码；2 = 用法错误。

set -uo pipefail

usage() {
    cat <<'USAGE_EOF'
用法: bash scripts/remote.sh -Target <x86|rk3588|jetson|host171> [-Command "..."] [-Push] [-Fresh] [-Dir DIR] [-InRepo]

  -Target T    必填。x86 | rk3588 | jetson | host171
  -Command C   在远端登录 shell 里执行的命令（原样传入，不额外包 bash -c）
  -Push        把工作区打成 tar 包传到 <Dir>（默认 $HOME/keel；/ 开头按绝对路径）
  -Fresh       Push 前先 rm -rf <Dir>（只对自己的临时目录用，别指向共享目录）
  -Dir DIR     远端目录；以 / 开头时按绝对路径解释
  -InRepo      -Command 前自动 builtin cd 到 <Dir>（远端 profile 劫持了 cd，必须用 builtin）
  -h, --help   显示本帮助

环境变量:
  KEEL_SSH_PASSWORD            所有目标共用的密码
  KEEL_SSH_PASSWORD_<TARGET>   单个目标的密码（优先级更高，TARGET 大写）
USAGE_EOF
}

die_usage() {
    printf 'remote.sh: %s\n\n' "$*" >&2
    usage >&2
    exit 2
}

# 目标表只保留用户与地址。密码走环境变量、ssh 密钥，或本机 docs/test-machine。
declare -A TARGET_USER=([x86]=breton [rk3588]=orangepi [jetson]=nvidia [host171]=media)
declare -A TARGET_HOST=([x86]=172.30.2.34 [rk3588]=172.30.3.55 [jetson]=172.30.13.200 [host171]=172.30.2.171)

TARGET=""
COMMAND=""
PUSH=0
FRESH=0
DIR=""
INREPO=0

while [ "$#" -gt 0 ]; do
    case "$1" in
        -Target | --target)
            [ "$#" -ge 2 ] || die_usage "$1 需要一个目标名"
            TARGET="$2"
            shift
            ;;
        -Command | --command)
            [ "$#" -ge 2 ] || die_usage "$1 需要一条命令"
            COMMAND="$2"
            shift
            ;;
        -Push | --push) PUSH=1 ;;
        -Fresh | --fresh) FRESH=1 ;;
        -Dir | --dir)
            [ "$#" -ge 2 ] || die_usage "$1 需要一个目录"
            DIR="$2"
            shift
            ;;
        -InRepo | --in-repo) INREPO=1 ;;
        -h | --help)
            usage
            exit 0
            ;;
        *) die_usage "未知参数: $1" ;;
    esac
    shift
done

[ -n "${TARGET}" ] || die_usage "必须指定 -Target"
case "${TARGET}" in
    x86 | rk3588 | jetson | host171) ;;
    *) die_usage "不支持的目标: ${TARGET}（可选 x86 | rk3588 | jetson | host171）" ;;
esac

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
USER_NAME="${TARGET_USER[${TARGET}]}"
HOST="${TARGET_HOST[${TARGET}]}"
REMOTE="${USER_NAME}@${HOST}"

UPPER_TARGET="$(printf '%s' "${TARGET}" | tr '[:lower:]' '[:upper:]')"
PASSWORD="${KEEL_SSH_PASSWORD:-}"
if [ -z "${PASSWORD}" ]; then
    eval "PASSWORD=\"\${KEEL_SSH_PASSWORD_${UPPER_TARGET}:-}\""
fi
if [ -z "${PASSWORD}" ] && [ -f "${ROOT}/docs/test-machine" ]; then
    while IFS= read -r line || [ -n "${line}" ]; do
        case "${line}" in
            "${USER_NAME}@${HOST}"*)
                rest="${line#"${USER_NAME}@${HOST}"}"
                rest="${rest#"${rest%%[![:space:]]*}"}"
                if [[ "${rest}" == *空格* ]]; then
                    PASSWORD=" "
                else
                    PASSWORD="${rest##*[[:space:]]}"
                fi
                break
                ;;
        esac
    done < "${ROOT}/docs/test-machine"
fi
if [ -z "${PASSWORD}" ]; then
    printf 'remote.sh: 缺少 SSH 密码。请设置 KEEL_SSH_PASSWORD 或 KEEL_SSH_PASSWORD_%s，或在本机保留 docs/test-machine。\n' "${UPPER_TARGET}" >&2
    exit 2
fi

# known_hosts 放在 build/ 下：不入库、也不污染 ~/.ssh。
KNOWN_DIR="${ROOT}/build/ssh"
mkdir -p "${KNOWN_DIR}"
KNOWN="${KNOWN_DIR}/known_hosts"

SSH_OPTS=(
    -o StrictHostKeyChecking=no
    -o GlobalKnownHostsFile=/dev/null
    -o "UserKnownHostsFile=${KNOWN}"
    -o ConnectTimeout=15
    -o LogLevel=ERROR
)

# askpass：脚本自己的输出就是密码。SSH_ASKPASS_REQUIRE=force 让 OpenSSH 即使
# 有终端也去问它（OpenSSH >= 8.4），因此不需要额外起 pty。
ssh_askpass_setup() {
    local ask_dir="${TMPDIR:-/tmp}/keel-ssh"
    mkdir -p "${ask_dir}"
    local ask="${ask_dir}/askpass.sh"
    printf '#!/bin/sh\nprintf %%s "$KEEL_SSH_PW"\n' >"${ask}"
    chmod 700 "${ask}"
    export SSH_ASKPASS="${ask}"
    export SSH_ASKPASS_REQUIRE=force
    export KEEL_SSH_PW="${PASSWORD}"
}

SSH_CMD=(ssh)
SCP_CMD=(scp)
if ssh -o BatchMode=yes "${SSH_OPTS[@]}" "$REMOTE" true >/dev/null 2>&1; then
    : # 密钥可用，什么都不用做
elif command -v sshpass >/dev/null 2>&1; then
    SSH_CMD=(sshpass -p "${PASSWORD}" ssh)
    SCP_CMD=(sshpass -p "${PASSWORD}" scp)
else
    ssh_askpass_setup
fi

# 远端 home：scp 不走 shell，不会展开 ~ 或 $HOME，所以先问出绝对路径。
REMOTE_HOME="$("${SSH_CMD[@]}" "${SSH_OPTS[@]}" "$REMOTE" 'echo $HOME' 2>/dev/null |
    grep '^/' | head -n 1)"
[ -n "${REMOTE_HOME}" ] || {
    printf 'remote.sh: 无法解析远端 $HOME（检查网络/凭据）\n' >&2
    exit 1
}

if [ -z "${DIR}" ]; then
    REMOTE_DIR="${REMOTE_HOME}/keel"
elif [ "${DIR#/}" != "${DIR}" ]; then
    REMOTE_DIR="${DIR}" # 绝对路径：多 agent 并行时各用 /tmp/keel-xxx
else
    REMOTE_DIR="${REMOTE_HOME}/${DIR}"
fi

if [ "${PUSH}" -eq 1 ]; then
    TAR="${ROOT}/build/ssh/keel.tgz"
    mkdir -p "$(dirname "${TAR}")"
    rm -f "${TAR}"
    printf '==> packing workspace\n'
    # 只带源码与脚本，不带构建产物。
    if ! tar -czf "${TAR}" --exclude=build --exclude=.git --exclude=target \
        --exclude=node_modules -C "${ROOT}" .; then
        printf 'remote.sh: tar 打包失败\n' >&2
        exit 1
    fi

    printf '==> uploading to %s:%s\n' "${REMOTE}" "${REMOTE_DIR}"
    # 顺序很重要：先清理（-Fresh），再建目录、上传、解包。
    PREP="mkdir -p ${REMOTE_DIR}"
    if [ "${FRESH}" -eq 1 ]; then
        PREP="rm -rf ${REMOTE_DIR}; mkdir -p ${REMOTE_DIR}"
    fi
    "${SSH_CMD[@]}" "${SSH_OPTS[@]}" "$REMOTE" "${PREP} && echo prepared" || exit 1
    "${SCP_CMD[@]}" "${SSH_OPTS[@]}" "${TAR}" "${REMOTE}:${REMOTE_DIR}/keel.tgz" || exit 1
    # 用 tar -C 而不是 cd：远端 profile 把 cd 定义成了跳回固定目录的函数。
    "${SSH_CMD[@]}" "${SSH_OPTS[@]}" "$REMOTE" \
        "tar xzf ${REMOTE_DIR}/keel.tgz -C ${REMOTE_DIR} && rm -f ${REMOTE_DIR}/keel.tgz && echo pushed" ||
        exit 1
fi

if [ -n "${COMMAND}" ]; then
    if [ "${INREPO}" -eq 1 ]; then
        COMMAND="builtin cd ${REMOTE_DIR} && ${COMMAND}"
    fi
    printf '==> %s: %s\n' "${TARGET}" "${COMMAND}"
    # 不套 `bash -c "..."`：引号一旦被吃掉，远端 bash 会转去读 stdin（ssh 通道），
    # 命令就永远不返回。直接交给 ssh 让它自己起登录 shell。
    "${SSH_CMD[@]}" "${SSH_OPTS[@]}" "$REMOTE" "${COMMAND}"
    exit $?
fi

if [ "${PUSH}" -eq 0 ]; then
    printf 'nothing to do: pass -Command and/or -Push\n' >&2
fi
