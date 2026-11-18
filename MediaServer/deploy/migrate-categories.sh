#!/usr/bin/env bash
# 把历史数据迁到"按分类分目录"的新结构（幂等，可重复执行）
#   源文件: /var/media/raw/<uuid>.<ext>   → /var/media/categories/<cat>/<vid>.<ext>
#   切片:   /var/media/hls/<vid>/         → /var/media/hls/<cat>/<vid>/
#           /var/media/hls/demoN/         → 每个引用它的视频各拷一份
# 同时把旧分类 rec 映射到 entertainment。
set -euo pipefail

DB_USER="${VP_DB_USER:-vp}"
DB_PASS="${VP_DB_PASS:-vp_pass_2026}"
DB_NAME="${VP_DB_NAME:-videopro}"
MEDIA_ROOT="${VP_MEDIA_ROOT:-/var/media}"

mysql_q() { mysql -N -B -u"$DB_USER" -p"$DB_PASS" "$DB_NAME" -e "$1" 2>/dev/null; }

# 1) 旧分类收敛到六大类
mysql_q "UPDATE video SET category='entertainment' WHERE category IN ('rec','short');"
mysql_q "UPDATE video SET category='knowledge' WHERE category NOT IN
         ('animation','knowledge','music','game','tech','entertainment','tv','live');"

# 2) 逐条搬运
mysql_q "SELECT id, category, hls_url, raw_path FROM video WHERE hls_url <> '' AND category <> 'tv' AND category <> 'live'" |
while IFS=$'\t' read -r id cat hls raw; do
    [ -z "$id" ] && continue

    # ---- 切片目录 ----
    case "$hls" in
        /hls/demo*)
            # 演示数据：多个视频共用 demoN，按视频各拷一份，避免互相覆盖
            src="$MEDIA_ROOT${hls%/index.m3u8}"
            dst="$MEDIA_ROOT/hls/$cat/$id"
            if [ -d "$src" ] && [ ! -d "$dst" ]; then
                mkdir -p "$MEDIA_ROOT/hls/$cat"
                cp -r "$src" "$dst"
            fi
            mysql_q "UPDATE video SET hls_url='/hls/$cat/$id/index.m3u8' WHERE id=$id"
            ;;
        /hls/[0-9]*)
            vid_dir="${hls#/hls/}"; vid_dir="${vid_dir%%/*}"
            src="$MEDIA_ROOT/hls/$vid_dir"
            dst="$MEDIA_ROOT/hls/$cat/$id"
            if [ -d "$src" ] && [ "$src" != "$dst" ]; then
                mkdir -p "$MEDIA_ROOT/hls/$cat"
                mv "$src" "$dst"
            fi
            mysql_q "UPDATE video SET hls_url='/hls/$cat/$id/index.m3u8' WHERE id=$id"
            ;;
    esac

    # ---- 源文件 ----
    if [ -n "$raw" ] && [ -f "$raw" ]; then
        ext="${raw##*.}"
        dst="$MEDIA_ROOT/categories/$cat/$id.$ext"
        if [ "$raw" != "$dst" ]; then
            mkdir -p "$MEDIA_ROOT/categories/$cat"
            mv "$raw" "$dst"
            mysql_q "UPDATE video SET raw_path='$dst' WHERE id=$id"
        fi
    fi
done

echo "[migrate] 完成，当前分类分布："
mysql_q "SELECT category, COUNT(*) FROM video GROUP BY category ORDER BY category;"
echo "[migrate] 目录结构："
find "$MEDIA_ROOT/hls" -maxdepth 2 -type d | sort | head -30
