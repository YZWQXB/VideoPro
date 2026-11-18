# 电视频道反代公共参数（被 tv-channels.conf 中每个 location include）
# 上游是 https，必须开 SNI 并把 Host 写死成源站域名，否则 CDN 会回 403。

proxy_http_version 1.1;
proxy_ssl_server_name on;
proxy_set_header Host ali-m-l.cztv.com;
proxy_set_header Connection "";
proxy_buffering off;              # 直播切片不缓冲，降低首帧延迟
proxy_read_timeout 60s;
proxy_connect_timeout 15s;
add_header Cache-Control no-cache;
add_header Access-Control-Allow-Origin *;
