-- ============================================================================
-- 清理压测造数（tools/seed_bench_data.py）写入的"推荐"视频数据
--
-- 清空范围（只动这些）：
--   1. video 中以 'bench_' 开头的压测视频（推荐接口随机抽取的来源）
--   2. 这些视频名下的 watch_history（观看历史）行
--   3. 这些视频名下的 favorite（收藏）行
--
-- 保留约束：
--   - 非 'bench_' 的视频一律不删除、不更新（原有视频、封面、HLS 地址、播放量等零改动）
--   - 原有用户的收藏/历史/账号不动
--   - 压测账号段（13900001000~13900019999）不属于"推荐视频内容"，本脚本不删
--   - 不涉及磁盘文件：压测视频复用原有 HLS 地址，无独立文件可删
--
-- 用法（先备份再执行）：
--   mysqldump -u vp -p videopro > videopro_backup_$(date +%F).sql
--   mysql -u vp -p videopro < tools/cleanup_bench_videos.sql
--
-- 判定条件用 LEFT(title,6)='bench_' 而不是 LIKE，避免下划线通配符误伤。
-- 外键 favorite/watch_history 是 ON DELETE CASCADE，这里仍显式按子表先删，
-- 让受影响行数可核对、不依赖级联顺序。
-- ============================================================================

USE videopro;

START TRANSACTION;

DELETE w
  FROM watch_history w
  JOIN video v ON v.id = w.vid
 WHERE LEFT(v.title, 6) = 'bench_';

DELETE f
  FROM favorite f
  JOIN video v ON v.id = f.vid
 WHERE LEFT(v.title, 6) = 'bench_';

DELETE FROM video
 WHERE LEFT(title, 6) = 'bench_';

COMMIT;

-- 清理后自检：bench_ 视频应为 0，原有视频数量不变（本机部署时为 21）
SELECT 'bench_videos_left' AS item, COUNT(*) AS cnt
  FROM video WHERE LEFT(title, 6) = 'bench_'
UNION ALL
SELECT 'original_videos', COUNT(*)
  FROM video WHERE LEFT(title, 6) <> 'bench_'
UNION ALL
SELECT 'total_videos', COUNT(*) FROM video;
