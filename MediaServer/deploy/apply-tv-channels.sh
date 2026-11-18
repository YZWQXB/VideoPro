#!/usr/bin/env bash
# 部署电视频道（服务端拉流）到媒体服务器
# 用法：在宿主机项目根执行 bash MediaServer/deploy/apply-tv-channels.sh
#      可用环境变量覆盖：VM_HOST / VM_USER / VM_SUDO_PASS / VP_DB_PASS
set -euo pipefail

VM_HOST="${VM_HOST:-192.168.81.130}"
VM_USER="${VM_USER:-xiaobai}"
VM_SUDO_PASS="${VM_SUDO_PASS:-629060}"
VP_DB_USER="${VP_DB_USER:-vp}"
VP_DB_PASS="${VP_DB_PASS:-vp_pass_2026}"
VP_DB_NAME="${VP_DB_NAME:-videopro}"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd "$HERE/.." && pwd)"
KEY="${SSH_KEY:-$HOME/.ssh/id_ed25519_videopro}"
SSH_OPTS=(-i "$KEY" -o BatchMode=yes -o ConnectTimeout=8)
NGINX_CONF_DIR="/usr/local/nginx/conf"
NGINX_BIN="/usr/local/nginx/sbin/nginx"

say() { printf '\n\033[1;36m[%s]\033[0m %s\n' "$1" "$2"; }

say 1/5 "上传配置与 SQL 到 $VM_HOST"
scp "${SSH_OPTS[@]}" \
    "$HERE/tv-channels.conf" "$HERE/tv-proxy-common.inc" "$ROOT/db/seed_tv.sql" \
    "$VM_USER@$VM_HOST:/tmp/"

say 2/5 "安装 nginx 片段（含备份）"
ssh "${SSH_OPTS[@]}" "$VM_USER@$VM_HOST" bash -s << REMOTE
set -e
SUDO() { echo '$VM_SUDO_PASS' | sudo -S "\$@" 2>/dev/null; }
SUDO cp /tmp/tv-channels.conf /tmp/tv-proxy-common.inc $NGINX_CONF_DIR/
SUDO cp $NGINX_CONF_DIR/nginx.conf $NGINX_CONF_DIR/nginx.conf.bak-tv

if ! grep -q 'tv-channels.conf' $NGINX_CONF_DIR/nginx.conf; then
  SUDO sed -i 's|^\(\s*\)error_page 500 502 503 504 /50x.html;|\1include $NGINX_CONF_DIR/tv-channels.conf;\n\1error_page 500 502 503 504 /50x.html;|' $NGINX_CONF_DIR/nginx.conf
  echo "  已插入 include 行"
else
  echo "  include 行已存在，跳过"
fi

# 注意：不能走 SUDO()，它把 stderr 吃掉了，而 nginx -t 的结果正好在 stderr
if ! echo '$VM_SUDO_PASS' | sudo -S $NGINX_BIN -t 2>&1 | grep -q 'test is successful'; then
  echo "  ✗ nginx 配置校验失败，已回滚"
  SUDO cp $NGINX_CONF_DIR/nginx.conf.bak-tv $NGINX_CONF_DIR/nginx.conf
  exit 1
fi
echo '$VM_SUDO_PASS' | sudo -S $NGINX_BIN -s reload 2>/dev/null || SUDO systemctl reload nginx
echo "  nginx 已重载"
REMOTE

say 3/5 "写入 10 个电视频道到数据库"
ssh "${SSH_OPTS[@]}" "$VM_USER@$VM_HOST" \
    "mysql -u$VP_DB_USER -p$VP_DB_PASS $VP_DB_NAME < /tmp/seed_tv.sql 2>/dev/null"

say 4/5 "逐个验证频道（经服务器回源）"
FAIL=0
for c in 001 002 003 004 006 007 008 010 011 012; do
  code=$(curl -s -o /tmp/tv_probe.m3u8 -w '%{http_code}' --max-time 12 \
         "http://$VM_HOST/tv/cztv$c/1080p.m3u8" || echo 000)
  if head -1 /tmp/tv_probe.m3u8 2>/dev/null | grep -q EXTM3U; then
    printf '  ✓ cztv%s  http=%s\n' "$c" "$code"
  else
    printf '  ✗ cztv%s  http=%s\n' "$c" "$code"
    FAIL=$((FAIL + 1))
  fi
done

say 5/5 "完成"
if [ "$FAIL" -gt 0 ]; then
  echo "  有 $FAIL 个频道回源失败，检查服务器能否访问 ali-m-l.cztv.com（curl -v 试一下）"
  exit 1
fi
echo "  全部通过：客户端「电视频道」页点任意频道即可播放"
