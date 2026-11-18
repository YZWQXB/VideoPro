#!/bin/bash
# 用 HLS 播放列表给指定视频补封面（源文件缺失时用）
set -uo pipefail
for id in "$@"; do
    hls=$(mysql -N -B -uvp -pvp_pass_2026 videopro -e "SELECT hls_url FROM video WHERE id=$id" 2>/dev/null)
    f="/var/media${hls}"
    [ -f "$f" ] || { echo "no hls: $id"; continue; }
    out="/var/media/cover/$id.jpg"
    ffmpeg -y -loglevel error -i "$f" -frames:v 1 -vf scale=640:-2 -q:v 3 "$out" 2>/dev/null
    if [ -s "$out" ]; then
        chown nobody:xiaobai "$out" 2>/dev/null || true
        chmod 644 "$out"
        mysql -uvp -pvp_pass_2026 videopro -e "UPDATE video SET cover='/cover/$id.jpg' WHERE id=$id" 2>/dev/null
        echo "ok $id"
    else
        echo "fail $id"
    fi
done
echo "--- total ---"
mysql -N -B -uvp -pvp_pass_2026 videopro -e "SELECT COUNT(*) FROM video WHERE cover <> ''" 2>/dev/null
