#!/usr/bin/env bash
# API 压测矩阵：闭环（长连接） + 定速（每秒请求），每档 60 秒、预热 3 秒
# 用法：bash tools/run_matrix.sh <服务端pid> [out_dir]
set -u
PID=${1:?need server pid}
OUT=${2:-docs/perf-data/2026-12-14}
mkdir -p "$OUT"
SUMMARY="$OUT/api_summary.tsv"
[ -f "$SUMMARY" ] || printf "label\tcase\tmode\tconns\ttarget_rps\trps\tp50\tp95\tp99\terr%%\tcpu_avg\tcpu_max\trss_mb\tfd_max\n" > "$SUMMARY"

run_one() {
  local label=$1 case=$2 conns=$3 rate=$4 dur=60
  echo ">>> $label (conns=$conns rate=$rate)" >&2
  bash tools/sample_remote.sh "$PID" $((dur + 2)) > "/tmp/s_$label.csv" &
  local sp=$!
  python tools/loadtest.py --host 192.168.81.130 --case "$case" --conns "$conns" \
      --duration "$dur" --warmup 3 --rate "$rate" --json "$OUT/api.json" > "/tmp/r_$label.json"
  wait $sp

  python - "$label" "$case" "$conns" "$rate" "$SUMMARY" "/tmp/r_$label.json" "/tmp/s_$label.csv" << 'PY'
import json, sys, statistics
label, case, conns, rate, summary, rjson, csvf = sys.argv[1:8]
r = json.load(open(rjson))
rows = [l.split(",") for l in open(csvf) if l.strip() and "," in l]
cpu = [int(x[1]) for x in rows[1:]]          # 首行是基准
rss = [int(x[2]) for x in rows]
fd  = [int(x[3]) for x in rows]
line = [label, case, r["mode"], conns, str(rate), str(r["rps"]), str(r["p50_ms"]),
        str(r["p95_ms"]), str(r["p99_ms"]), str(r["error_rate"]),
        "%.0f" % (statistics.mean(cpu) if cpu else 0), str(max(cpu) if cpu else 0),
        str(max(rss) if rss else 0), str(max(fd) if fd else 0)]
open(summary, "a").write("\t".join(line) + "\n")
print("    " + "\t".join(line[5:]), flush=True)
PY
}

# 直播：长连接
for c in 16 64 128 256 512; do run_one "live_c$c" live $c 0; done
# 点播：长连接
for c in 16 64 128 256; do run_one "vod_c$c" list $c 0; done
# 点播详情：长连接
for c in 64 128; do run_one "detail_c$c" detail $c 0; done
# 每秒请求（定速，256 条连接兜住并发）
for r in 1000 2000 4000; do run_one "live_r$r" live 256 $r; done
for r in 200 500 1000; do run_one "vod_r$r" list 256 $r; done

echo "=== 完成 ===" >&2
column -t -s $'\t' "$SUMMARY"
