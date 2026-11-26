#!/bin/bash
# 运行 idge 应用程序

SCRIPT_DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" && pwd )"
BUILD_DIR="${SCRIPT_DIR}/build/build_rk3588_linux"

# 单实例锁（审计 P2-24，与打包产物 run.sh 同一口径）：Linux 侧 qthelper::checkRun
# 只在 Windows 生效，双开会共享同一 sqlite WAL 与 config.json，有损坏风险。
# 锁 fd 不带 CLOEXEC，exec 后仍由 idge 持有，进程退出自动释放。
LOCK_FILE="${SCRIPT_DIR}/.idge.lock"
exec 9>"$LOCK_FILE"
if ! flock -n 9; then
    echo "idge 已在运行（锁: $LOCK_FILE），本次启动退出"
    exit 0
fi

if [ ! -f "${BUILD_DIR}/idge" ]; then
    echo "错误: 可执行文件不存在，请先编译："
    echo "  ./build-linux.sh -t rk3588 -b Release"
    exit 1
fi

cd "${BUILD_DIR}"
exec ./idge "$@"
