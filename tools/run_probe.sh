#!/usr/bin/env bash
# 单档探针：跑一次压测，同时正确采样服务端 CPU（ticks/秒 → 单核百分比）/RSS/fd
# 用法：bash tools/run_probe.sh <label> <case> <conns> <rate> <duration> <server_pid>
set -u
LABEL=${1:?label}; CASE=${2:?case}; CONNS=${3:-64}; RATE=${4:-0}; DUR=${5:-60}; PID=${6:?pid}
OUT=${OUT:-docs/perf-data/2026-12-14}
mkdir -p "$OUT"

bash tools/sample_remote.sh "$PID" $((DUR + 2)) > "/tmp/probe_$LABEL.csv" &
SP=$!
python tools/loadtest.py --host 192.168.81.130 --case "$CASE" --conns "$CONNS" \
    --duration "$DUR" --warmup 3 --rate "$RATE" --json "$OUT/api.json" > "/tmp/probe_$LABEL.json"
wait $SP

python - "$LABEL" "$CASE" "$CONNS" "$RATE" "/tmp/probe_$LABEL.json" "/tmp/probe_$LABEL.csv" << 'PY'
import json, statistics, sys
label, case, conns, rate, rj, cf = sys.argv[1:7]
r = json.load(open(rj))
rows = [l.strip().split(",") for l in open(cf) if l.strip()]
ticks = [int(x[1]) for x in rows]
rss = [int(x[2]) for x in rows]
fd = [int(x[3]) for x in rows]
cpu = [max(0, ticks[i] - ticks[i-1]) for i in range(1, len(ticks))]   # 100 ticks/s = 1 核 = 100%
print("%-12s %-6s conns=%-4s rate=%-5s rps=%-7s p50=%-7s p95=%-7s p99=%-7s err=%-5s cpu_avg=%-5s cpu_max=%-5s rss=%-5s fd=%s"
      % (label, case, conns, rate, r["rps"], r["p50_ms"], r["p95_ms"], r["p99_ms"],
         r["error_rate"], "%.0f%%" % (statistics.mean(cpu) if cpu else 0),
         "%d%%" % (max(cpu) if cpu else 0), max(rss) if rss else 0, max(fd) if fd else 0))
PY
