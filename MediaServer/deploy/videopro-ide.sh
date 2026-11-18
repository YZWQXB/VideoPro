#!/bin/sh
# 以「方式 B」启动 Qt Creator：IDE 里 Run 出来的服务端固定用 9100/8181，
# 和 systemd 常驻的 9000/8081 并行，互不抢占。
#
# 原理：Qt Creator 会把自己的环境变量原样传给被运行的程序，
# 所以只要启动 IDE 时带上 VP_PORT，之后点 Run 就自动生效，无需改工程配置。
#
# 安装：cp videopro-ide ~/.local/bin/ && chmod +x ~/.local/bin/videopro-ide
export VP_PORT=9100
export VP_AUTH_PORT=8181

PROJ="$HOME/videopro/videopro.pro"
if [ "$#" -eq 0 ]; then
    set -- "$PROJ"
fi
exec /usr/bin/qtcreator -settingspath "$HOME/.config/QtCreator6" "$@"
