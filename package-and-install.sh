#!/bin/bash
# ============================================================================
# package-and-install.sh — 一键打包并安装到本机
#
# 等价于：
#   ./package-linux.sh -o <仓库上级目录>
#   cd build/package/<最新包名>
#   ./install.sh "$@"
#
# 用法：
#   ./package-and-install.sh                 # 打包 + 安装（含开机自启）
#   ./package-and-install.sh --no-autostart  # 打包 + 安装，但不设开机自启
# ============================================================================
set -e

ROOT_PWD=$(cd "$(dirname "$0")" && pwd)
OUT_DIR=$(cd "$ROOT_PWD/.." && pwd)

echo "==> 打包到: $OUT_DIR"
"$ROOT_PWD/package-linux.sh" -o "$OUT_DIR"

STAGE=$(ls -td "$ROOT_PWD"/build/package/idge-*-rk3588 2>/dev/null | head -n 1 || true)
if [ -z "$STAGE" ]; then
  echo "错误: 未找到打包目录，请检查 package-linux.sh 的输出" >&2
  exit 1
fi

echo "==> 安装到本机: $STAGE"
cd "$STAGE"
exec ./install.sh "$@"
