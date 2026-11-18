-- 演示数据：让首页/短视频/电视三页有真实内容可拉
-- 前提：先跑过 schema.sql，且 user 表里至少有一个账号（下面按 uid=1 关联）
-- hls_url 存相对路径，服务端按 config.ini 的 media/publicBase 拼成完整地址

USE videopro;

-- 清掉旧的演示数据，避免重复执行时越插越多
DELETE FROM video WHERE hls_url LIKE '/hls/demo%';

INSERT INTO video (uid, title, cover, category, duration, hls_url, status, views) VALUES
 (1, '城市夜景 4K 航拍',     '', 'rec',        95, '/hls/demo1/index.m3u8', 1, 1287),
 (1, '桌面采集推流实录',     '', 'knowledge',  95, '/hls/demo2/index.m3u8', 1,  843),
 (1, '画中画合成效果',       '', 'knowledge',  95, '/hls/demo3/index.m3u8', 1,  356),
 (1, '音视频同步原理',       '', 'knowledge',  95, '/hls/demo1/index.m3u8', 1, 2048),
 (1, '双队列稳帧实验',       '', 'music',      95, '/hls/demo2/index.m3u8', 1,  127),
 (1, 'RTMP 拉流回放',        '', 'rec',        95, '/hls/demo3/index.m3u8', 1,   62),
 (1, 'CCTV-1 综合',          '', 'tv',          0, '/hls/demo1/index.m3u8', 1,    0),
 (1, 'CCTV-5 体育',          '', 'tv',          0, '/hls/demo2/index.m3u8', 1,    0);

SELECT id, title, category, status FROM video ORDER BY id;
