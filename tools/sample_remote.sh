#!/usr/bin/env bash
# 远端采样服务端进程指标，每秒一行：序号,utime+stime(ticks),RSS(MB),fd数
# CPU 百分比在本地用相邻两行的 tick 差算（100 ticks = 1 核 = 100%）
# 用法：bash tools/sample_remote.sh <pid> <seconds> > out.csv
set -u
PID=${1:?need pid}
SECS=${2:-60}
HOST=${HOST:-192.168.81.130}

ssh -i ~/.ssh/id_ed25519_videopro "xiaobai@$HOST" \
  "for i in \$(seq 1 $SECS); do
     t=\$(awk '{print \$14+\$15}' /proc/$PID/stat 2>/dev/null || echo 0)
     r=\$(awk '{print int(\$2*4/1024)}' /proc/$PID/statm 2>/dev/null || echo 0)
     f=\$(ls /proc/$PID/fd 2>/dev/null | wc -l)
     echo \"\$i,\$t,\$r,\$f\"
     sleep 1
   done"
