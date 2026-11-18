-- 电视频道（服务端侧拉流）
-- 客户端请求的地址是 <publicBase>/tv/<频道>/index.m3u8，
-- 由本机 nginx 反代到浙江广电 CDN（见 deploy/tv-channels.conf）。
-- 库里只存相对路径，换 IP 时只改 config.ini 的 media/publicBase。

USE videopro;

-- 归属到任意一个已有账号（电视内容是"平台"的，不挑人）
SET @uid := (SELECT id FROM `user` ORDER BY id LIMIT 1);

-- 清掉旧的电视演示条目，避免重复执行越插越多
DELETE FROM video WHERE category = 'tv';

INSERT INTO video (uid, title, category, duration, hls_url, status, views) VALUES
 (@uid, '浙江卫视',      'tv', 0, '/tv/cztv001/1080p.m3u8', 1, 0),
 (@uid, '浙江钱江都市',  'tv', 0, '/tv/cztv002/1080p.m3u8', 1, 0),
 (@uid, '浙江经济生活',  'tv', 0, '/tv/cztv003/1080p.m3u8', 1, 0),
 (@uid, '浙江教科影视',  'tv', 0, '/tv/cztv004/1080p.m3u8', 1, 0),
 (@uid, '浙江民生休闲',  'tv', 0, '/tv/cztv006/1080p.m3u8', 1, 0),
 (@uid, '浙江新闻',      'tv', 0, '/tv/cztv007/1080p.m3u8', 1, 0),
 (@uid, '浙江少儿',      'tv', 0, '/tv/cztv008/1080p.m3u8', 1, 0),
 (@uid, '浙江国际',      'tv', 0, '/tv/cztv010/1080p.m3u8', 1, 0),
 (@uid, '浙江好易购',    'tv', 0, '/tv/cztv011/1080p.m3u8', 1, 0),
 (@uid, '浙江之江纪录',  'tv', 0, '/tv/cztv012/1080p.m3u8', 1, 0);

SELECT id, title, category, hls_url, status FROM video WHERE category = 'tv' ORDER BY id;
