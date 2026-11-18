#!/bin/bash
# 由宿主机通过 vmrun 调用，作用：安装并启动 sshd、装好宿主机公钥、输出诊断
LOG=/tmp/vm_setup.log
PUBKEY_FILE="$HOME/vm_pubkey"

{
  echo "=== user ==="; whoami; echo "HOME=$HOME"
  echo "=== ip ==="; hostname -I 2>/dev/null || ip -4 addr show | grep inet
  echo "=== dpkg openssh-server ==="
  dpkg -l 2>/dev/null | grep openssh-server | head -3 || echo "not installed"

  echo "=== apt install ==="
  echo 629060 | sudo -S apt-get install -y openssh-server 2>&1 | tail -8

  echo "=== systemctl ==="
  echo 629060 | sudo -S systemctl enable ssh 2>&1 | tail -2
  echo 629060 | sudo -S systemctl start ssh 2>&1 | tail -2
  systemctl is-active ssh

  echo "=== listen ==="
  ss -lntp 2>/dev/null | grep ':22' || echo "no 22 listener"

  echo "=== ufw ==="
  echo 629060 | sudo -S ufw status 2>&1 | head -6

  echo "=== authorized_keys ==="
  mkdir -p "$HOME/.ssh"
  chmod 700 "$HOME/.ssh"
  if [ -f "$PUBKEY_FILE" ]; then
    grep -qF "$(cat "$PUBKEY_FILE")" "$HOME/.ssh/authorized_keys" 2>/dev/null \
      || cat "$PUBKEY_FILE" >> "$HOME/.ssh/authorized_keys"
    rm -f "$PUBKEY_FILE"
    echo "pubkey installed"
  else
    echo "no pubkey file"
  fi
  chmod 600 "$HOME/.ssh/authorized_keys" 2>/dev/null
  wc -l < "$HOME/.ssh/authorized_keys" 2>/dev/null

  echo "=== qt/mysql/ffmpeg ==="
  qmake -v 2>&1 | head -2
  which mysql 2>/dev/null || echo "no mysql client"
  which ffmpeg 2>/dev/null || echo "no ffmpeg"
  which nginx 2>/dev/null || ls /usr/local/nginx/sbin/nginx 2>/dev/null || echo "no nginx"
  echo "=== done ==="
} > "$LOG" 2>&1

chmod 644 "$LOG"
