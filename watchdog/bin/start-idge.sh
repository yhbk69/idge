#!/bin/bash
# watchdog 拉起 Qt 的包装脚本。
#
# 背景：板端是 GNOME Wayland 会话。主程序 src/main.cpp 依据
#   WAYLAND_DISPLAY + XDG_RUNTIME_DIR 是否非空来选择 QPA 平台：
#     - 两者都有 -> 用原生 wayland 插件（正常，Mali-G610 EGL DMA-BUF）
#     - 只有 DISPLAY -> 强制 QT_XCB_GL_INTEGRATION=xcb_egl -> XCB + Mali
#       在 libmali.so 的 wl_egl_window_retain() 段错误（SIGSEGV）
# 通过 SSH / watchdog 启动时环境里没有 WAYLAND_DISPLAY，所以必须在这里补上，
# 否则 Qt 会在 Video detector ready 之后崩溃退出（exit 139）。
set -u
RUNTIME_DIR=/run/user/$(id -u)
APP=/home/pi/cc/idge_work/build/idge
WORKDIR=/home/pi/cc/idge_work
LOG=/home/pi/cc/idge_work/watchdog/logs/qt-launch.log

# 1. WAYLAND_DISPLAY（关键）：从 /run/user/<uid>/wayland-* socket 动态发现。
#    Xwayland 进程自身带这个变量，可作为兜底来源。
if [ -z "${WAYLAND_DISPLAY:-}" ]; then
  WL_SOCKET=$(ls "$RUNTIME_DIR"/wayland-[0-9]* 2>/dev/null | head -1)
  if [ -n "$WL_SOCKET" ]; then
    WAYLAND_DISPLAY=$(basename "$WL_SOCKET")
  else
    # 兜底：从 Xwayland 进程环境里取
    WAYLAND_DISPLAY=$(tr '\0' '\n' < /proc/$(pgrep -x Xwayland | head -1)/environ 2>/dev/null \
                      | sed -n 's/^WAYLAND_DISPLAY=//p' | head -1)
  fi
fi
[ -n "${WAYLAND_DISPLAY:-}" ] && export WAYLAND_DISPLAY

# 2. DISPLAY：优先环境变量，否则取 /tmp/.X11-unix 里编号最小的 socket（Xwayland 兼容用）
DISPLAY_NUM="${DISPLAY:-}"; DISPLAY_NUM="${DISPLAY_NUM#:}"
if [ -z "$DISPLAY_NUM" ]; then
  DISPLAY_NUM=$(ls /tmp/.X11-unix/X* 2>/dev/null | sed 's|.*/X||' | sort -n | head -1)
fi
[ -z "$DISPLAY_NUM" ] && DISPLAY_NUM=0
export DISPLAY=":${DISPLAY_NUM}"

# 3. XAUTHORITY：优先 mutter 动态 auth（/run/user/<uid>/.mutter-Xwaylandauth.*），
#    其次 gdm 遗留文件，最后 ~/.Xauthority
AUTH=""
for f in "$RUNTIME_DIR"/.mutter-Xwaylandauth.* "$RUNTIME_DIR"/gdm/Xauthority /home/pi/.Xauthority; do
  [ -f "$f" ] && AUTH="$f" && break
done
[ -n "$AUTH" ] && export XAUTHORITY="$AUTH"

# 4. XDG / DBUS（GNOME 会话标准路径）
export XDG_RUNTIME_DIR="$RUNTIME_DIR"
[ -z "${DBUS_SESSION_BUS_ADDRESS:-}" ] && export DBUS_SESSION_BUS_ADDRESS="unix:path=$RUNTIME_DIR/bus"
export XDG_SESSION_TYPE="${XDG_SESSION_TYPE:-wayland}"

# 5. 不注入 QT_XCB_GL_INTEGRATION：由 Qt 自身按会话选择，避免 XCB+Mali 段错误
unset QT_XCB_GL_INTEGRATION

echo "[start-idge] DISPLAY=$DISPLAY WAYLAND_DISPLAY=${WAYLAND_DISPLAY:-<unset>} XAUTHORITY=$XAUTHORITY" >> "$LOG"
cd "$WORKDIR" || exit 127
exec "$APP" "$@"
