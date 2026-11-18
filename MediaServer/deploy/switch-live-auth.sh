#!/bin/sh
# 切换 nginx-rtmp 的推流鉴权回调指向哪个 MediaServer。
#
#   ./switch-live-auth.sh 8181   # 指向 IDE 里跑的那份（方案B）
#   ./switch-live-auth.sh 8081   # 指回 systemd 常驻服务（默认）
#
# 为什么要切：nginx 的 on_publish 只能填一个地址。
# 方案B 下常驻服务占 8081、IDE 实例占 8181，推到 8081 的房间只有常驻实例知道，
# 所以 IDE 实例的"直播广场"会空。验完记得切回来——否则关掉 IDE 后推流会被拒
# （回调连不上 8181，nginx-rtmp 按失败处理直接 deny）。
set -e

PORT="${1:-}"
CONF=/usr/local/nginx/conf/nginx.conf

if [ -z "$PORT" ]; then
    echo "用法: $0 <8081|8181>" >&2
    exit 2
fi
case "$PORT" in
    8081|8181) ;;
    *) echo "只支持 8081 或 8181，收到: $PORT" >&2; exit 2 ;;
esac

# 无 tty 的自动化场景可用 VP_SUDO_PASS 传密码；平时留空走普通 sudo 交互
run_sudo() {
    if [ "$(id -u)" -eq 0 ]; then
        "$@"
    elif [ -n "$VP_SUDO_PASS" ]; then
        echo "$VP_SUDO_PASS" | sudo -S -p "" "$@"
    else
        sudo "$@"
    fi
}

echo "[switch] on_publish -> 127.0.0.1:${PORT}"
# 固定文件名，反复切换不会堆一堆 .bak-时分秒
run_sudo cp "$CONF" "${CONF}.bak-live-auth"
# 同时改 on_publish 和 on_publish_done，只动端口号
run_sudo sed -i -E "s#(on_publish(_done)?[[:space:]]+http://127\.0\.0\.1:)[0-9]+#\1${PORT}#" "$CONF"

echo "[switch] 当前配置："
run_sudo grep -n "on_publish" "$CONF"

echo "[switch] 语法检查"
run_sudo /usr/local/nginx/sbin/nginx -t
echo "[switch] reload"
run_sudo /usr/local/nginx/sbin/nginx -s reload
echo "[switch] 完成。验完记得切回：$0 8081"
