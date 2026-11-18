#!/bin/sh
# 本地调试用：临时停掉 systemd 的 mediaserver，前台跑这一份，退出后自动恢复。
# 目的是让 IDE/命令行起的实例能占用 9000，而不是被常驻服务挡在门外。
#
#   ./debug.sh              # 用 config.ini 里的端口（9000/8081）
#   ./debug.sh --keep-port  # 不动常驻服务，改用 VP_PORT=9100 跑到另一组端口
set -e
cd "$(dirname "$0")"

SUDO=""
if [ "$(id -u)" -ne 0 ]; then
    SUDO="sudo"
fi

if [ "$1" = "--keep-port" ]; then
    echo "[debug] 保留常驻服务，改用 9100/8181"
    echo "[debug] 客户端请加 --server <VM_IP>:9100"
    VP_PORT=9100 VP_AUTH_PORT=8181 ./videopro
    exit $?
fi

echo "[debug] 停掉常驻服务 mediaserver"
# 先把 sudo 凭据缓存住：否则退出时 trap 里的 start 会再问一次密码
if [ -n "$SUDO" ]; then
    $SUDO -v
fi
$SUDO systemctl stop mediaserver
# 无论正常退出还是 Ctrl+C，都把服务恢复回去
trap '$SUDO systemctl start mediaserver; echo "[debug] mediaserver 已恢复"' EXIT INT TERM

echo "[debug] 前台运行 ./videopro（Ctrl+C 退出并恢复服务）"
./videopro
