#!/bin/bash
# 检查"文件被直接删掉"后留下的失效记录（默认只报告，加 --delete 才清理）
#
#   bash cleanup-orphans.sh            # 只报告
#   bash cleanup-orphans.sh --delete   # 删除失效记录 + 反向孤儿文件
#
# 场景：直接通过 Samba / 资源管理器删了 /var/media 下的文件，
#       video 表里的记录还在 → 客户端会出现"点开 404"。
set -uo pipefail

DB_USER="${VP_DB_USER:-vp}"
DB_PASS="${VP_DB_PASS:-vp_pass_2026}"
DB_NAME="${VP_DB_NAME:-videopro}"
MEDIA_ROOT="${VP_MEDIA_ROOT:-/var/media}"
DO_DELETE=0
[ "${1:-}" = "--delete" ] && DO_DELETE=1

mysql_q() { mysql -N -B -u"$DB_USER" -p"$DB_PASS" "$DB_NAME" -e "$1" 2>/dev/null; }

echo "=== 1) 库里可播(status=1)但文件缺失 ==="
missing_hls=0
while IFS=$'\t' read -r id hls; do
    [ -z "${id:-}" ] && continue
    [ -f "$MEDIA_ROOT$hls" ] && continue
    echo "  vid=$id 缺文件: $hls"
    missing_hls=$((missing_hls + 1))
    if [ "$DO_DELETE" = "1" ]; then
        mysql_q "DELETE FROM video WHERE id=$id"
        echo "    → 已删除该记录"
    fi
done < <(mysql_q "SELECT id, hls_url FROM video WHERE status=1 AND hls_url <> '' AND category <> 'tv'")
echo "  合计 $missing_hls 条"

echo "=== 2) 库里有记录但源文件不在了（不影响播放，只影响下载） ==="
missing_raw=0
while IFS=$'\t' read -r id raw; do
    [ -z "${id:-}" ] && continue
    [ -f "$raw" ] && continue
    echo "  vid=$id 缺源文件: $raw"
    missing_raw=$((missing_raw + 1))
    if [ "$DO_DELETE" = "1" ]; then
        # 只清空 downloadUrl，保留下载按钮不至于指向死链
        mysql_q "UPDATE video SET raw_path='' WHERE id=$id"
    fi
done < <(mysql_q "SELECT id, raw_path FROM video WHERE raw_path <> ''")
echo "  合计 $missing_raw 条"

echo "=== 3) 磁盘上有切片目录但库里没有记录（孤儿文件，占空间） ==="
orphan=0
while read -r dir; do
    [ -z "$dir" ] && continue
    vid=$(basename "$dir")
    case "$vid" in ''|*[!0-9]*) continue ;; esac
    n=$(mysql_q "SELECT COUNT(*) FROM video WHERE id=$vid")
    [ "${n:-0}" = "0" ] || continue
    echo "  孤儿目录: $dir"
    orphan=$((orphan + 1))
    [ "$DO_DELETE" = "1" ] && rm -rf "$dir" && echo "    → 已删除"
done < <(find "$MEDIA_ROOT/hls" -mindepth 2 -maxdepth 2 -type d 2>/dev/null)
echo "  合计 $orphan 个"

if [ "$DO_DELETE" = "1" ]; then
    echo "已执行清理。"
else
    echo "（仅报告，未改动任何数据；加 --delete 才会清理）"
fi
