#!/bin/bash
# 配置 Samba 共享，把 /var/media 暴露给 Windows 资源管理器
set -e

CONF=/etc/samba/smb.conf
cp -n "$CONF" "${CONF}.bak-videopro" 2>/dev/null || true

if ! grep -q '^\[media\]' "$CONF"; then
    cat >> "$CONF" <<'EOF'

[media]
   comment = VideoPro 媒体库
   path = /var/media
   browseable = yes
   read only = no
   guest ok = no
   valid users = xiaobai
   force user = xiaobai
   force group = xiaobai
   create mask = 0664
   directory mask = 0775
   hide dot files = yes
EOF
fi

testparm -s >/dev/null

# 设置 SMB 密码（与系统登录密码一致，方便记忆）
printf '629060\n629060\n' | smbpasswd -a -s xiaobai >/dev/null

systemctl enable --now smbd >/dev/null 2>&1 || true
systemctl restart smbd
systemctl is-active smbd

# 防火墙放行（若启用了 ufw）
if ufw status 2>/dev/null | grep -q "Status: active"; then
    ufw allow Samba >/dev/null 2>&1 || true
    echo "ufw: 已放行 Samba"
else
    echo "ufw: 未启用，无需放行"
fi

echo "--- 共享列表 ---"
smbclient -L localhost -U xiaobai%629060 2>/dev/null | head -8
