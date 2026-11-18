#!/bin/bash
# 修复 apt 索引并安装 sshd（首次 apt update 会刷新过期的包版本索引）
LOG=/tmp/vm_apt.log
{
  echo "=== sources.list ==="
  grep -rhs "^deb " /etc/apt/sources.list /etc/apt/sources.list.d/ 2>/dev/null | head -12

  echo "=== apt-get update ==="
  echo 629060 | sudo -S apt-get update 2>&1 | tail -12

  echo "=== install openssh-server ==="
  echo 629060 | sudo -S env DEBIAN_FRONTEND=noninteractive \
      apt-get install -y openssh-server 2>&1 | tail -12

  echo "=== enable now ==="
  echo 629060 | sudo -S systemctl enable --now ssh 2>&1 | tail -3
  echo 629060 | sudo -S systemctl enable --now sshd 2>&1 | tail -3

  echo "=== state ==="
  systemctl is-active ssh 2>/dev/null
  systemctl is-active sshd 2>/dev/null
  ss -lntp 2>/dev/null | grep ':22' || echo "no 22 listener"
} > "$LOG" 2>&1
chmod 644 "$LOG"
