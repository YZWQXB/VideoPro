#!/bin/bash
# 为已有视频补封面：/var/media/cover/<vid>.jpg（幂等）
# 优先用源文件（raw_path），源文件不在就退回用 HLS 播放列表抽帧。
set -uo pipefail

DB_USER="${VP_DB_USER:-vp}"
DB_PASS="${VP_DB_PASS:-vp_pass_2026}"
DB_NAME="${VP_DB_NAME:-videopro}"
MEDIA_ROOT="${VP_MEDIA_ROOT:-/var/media}"

mkdir -p "$MEDIA_ROOT/cover"
chown nobody:xiaobai "$MEDIA_ROOT/cover" 2>/dev/null || true
chmod 775 "$MEDIA_ROOT/cover"

mysql_q() { mysql -N -B -u"$DB_USER" -p"$DB_PASS" "$DB_NAME" -e "$1" 2>/dev/null; }

# 清理之前误生成的无效文件
rm -f "$MEDIA_ROOT/cover/0.jpg" "$MEDIA_ROOT/cover/7.jpg"

mysql_q "SELECT id, raw_path, hls_url FROM video
         WHERE status = 1 AND category <> 'tv' AND (cover IS NULL OR cover = '')" |
while IFS=$'\t' read -r id raw hls; do
    [ -z "${id:-}" ] && continue

    out="$MEDIA_ROOT/cover/$id.jpg"
    input=""
    if [ -n "${raw:-}" ] && [ -f "$raw" ]; then
        input="$raw"
    elif [ -n "${hls:-}" ]; then
        candidate="$MEDIA_ROOT${hls}"
        [ -f "$candidate" ] && input="$candidate"
    fi
    [ -z "$input" ] && { echo "skip(no source): $id"; continue; }

    ffmpeg -y -loglevel error -ss 1 -i "$input" -frames:v 1 -vf scale=640:-2 -q:v 3 "$out" 2>/dev/null
    [ -s "$out" ] || ffmpeg -y -loglevel error -ss 0 -i "$input" -frames:v 1 -vf scale=640:-2 -q:v 3 "$out" 2>/dev/null

    if [ -s "$out" ]; then
        chown nobody:xiaobai "$out" 2>/dev/null || true
        chmod 644 "$out"
        mysql_q "UPDATE video SET cover='/cover/$id.jpg' WHERE id=$id"
        echo "cover ok: $id"
    else
        echo "cover fail: $id ($input)"
    fi
done

echo "--- 有封面的条数 ---"
mysql_q "SELECT COUNT(*) FROM video WHERE cover <> ''"
