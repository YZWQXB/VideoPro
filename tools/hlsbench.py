#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""HLS 拉流压测（直播 / 点播）

与 API 压测的区别：这条链路走 nginx 静态文件（https），瓶颈通常在
磁盘/页缓存、TLS 握手、fd 与带宽，而不是 Qt 事件循环。

用法：
    # 点播：拉 m3u8 + 第一个分片
    python3 tools/hlsbench.py --url https://192.168.81.130/hls/game/66/index.m3u8 \
        --conns 64 --duration 30 --fetch-ts

    # 直播：拉实时 m3u8（不取分片，避免把分片缓存测成静态文件性能）
    python3 tools/hlsbench.py --url https://192.168.81.130/live-hls/<stream>.m3u8 \
        --conns 64 --duration 30

指标：完成请求数 / 实际秒数 = RPS（一次 m3u8 请求算一次，取分片则算两次），
以及 p50/p95/p99 延迟、错误率、累计下载字节。
"""
import argparse
import asyncio
import json
import ssl
import statistics
import sys
import time
import urllib.parse


def pct(values, p):
    if not values:
        return 0.0
    k = max(0, min(len(values) - 1, int(round((p / 100.0) * len(values) + 0.5)) - 1))
    return sorted(values)[k]


def first_segment(m3u8_text, base_path):
    """取播放列表里第一个分片的请求路径（相对地址要拼回播放列表所在目录）"""
    for line in m3u8_text.splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            if line.startswith("http"):
                return urllib.parse.urlparse(line).path
            if line.startswith("/"):
                return line
            return base_path.rsplit("/", 1)[0] + "/" + line
    return None


async def http_get(reader, writer, host, path):
    """一个 keep-alive 连接上发一次 GET，按 Content-Length 读满响应体"""
    req = ("GET %s HTTP/1.1\r\nHost: %s\r\nConnection: keep-alive\r\n\r\n" % (path, host))
    import os
    if os.environ.get("HLS_DEBUG"):
        sys.stderr.write("REQ=%r\n" % req)
    writer.write(req.encode())
    await writer.drain()

    head = await reader.readuntil(b"\r\n\r\n")
    status = head.split(b" ")[1] if b" " in head else b"?"
    length = 0
    for line in head.split(b"\r\n"):
        if line.lower().startswith(b"content-length:"):
            length = int(line.split(b":", 1)[1].strip())
            break
    body = await reader.readexactly(length) if length else b""
    return status, body


async def one_round(reader, writer, host, path, fetch_ts, lat, errors, meta):
    t0 = time.perf_counter()
    status, body = await http_get(reader, writer, host, path)
    if status != b"200":
        errors.append("http:%s" % status.decode())
    meta[0] += len(body)

    if fetch_ts:
        seg_path = first_segment(body.decode("utf-8", "ignore"), path)
        if seg_path:
            st2, body2 = await http_get(reader, writer, host, seg_path)
            if st2 != b"200":
                errors.append("ts:%s" % st2.decode())
            meta[0] += len(body2)
            meta[1] += 1

    lat.append((time.perf_counter() - t0) * 1000.0)


async def worker(idx, host, port, path, ctx, fetch_ts, stop_at, warm_until,
                 lat, errors, meta):
    """每条连接复用（keep-alive）。nginx 默认每连接 100 请求后主动关闭，
    真实客户端会重连，所以这里遇到断连就重连继续，而不是判定测试失败。"""
    async def connect():
        r, w = await asyncio.open_connection(host, port, ssl=ctx, server_hostname=host)
        return r, w

    try:
        reader, writer = await connect()
    except Exception as exc:
        errors.append("connect:" + type(exc).__name__)
        return

    fails = 0
    while time.time() < stop_at:
        try:
            if time.time() < warm_until:
                await one_round(reader, writer, host, path, fetch_ts, [], [], [0, 0])
                continue
            await one_round(reader, writer, host, path, fetch_ts, lat, errors, meta)
            fails = 0
        except (asyncio.IncompleteReadError, ConnectionResetError, BrokenPipeError, OSError) as exc:
            fails += 1
            meta[2] += 1                      # 重连次数
            try:
                writer.close()
            except Exception:
                pass
            if fails > 8:
                errors.append("%s: %s" % (type(exc).__name__, str(exc)[:40]))
                return
            try:
                reader, writer = await connect()
            except Exception as exc2:
                errors.append("reconnect:" + type(exc2).__name__)
                return
        except Exception as exc:
            errors.append("%s: %s" % (type(exc).__name__, str(exc)[:50]))
            return

    try:
        writer.close()
    except Exception:
        pass


async def main_async(args):
    u = urllib.parse.urlparse(args.url)
    host = u.hostname
    port = u.port or (443 if u.scheme == "https" else 80)
    path = u.path
    if u.query:
        path += "?" + u.query

    ctx = ssl.create_default_context()
    ctx.check_hostname = False
    ctx.verify_mode = ssl.CERT_NONE       # 自签证书

    import os
    if os.environ.get("HLS_DEBUG"):
        sys.stderr.write("DEBUG host=%r port=%r path=%r\n" % (host, port, path))

    lat, errors, meta = [], [], [0, 0, 0]     # meta: 字节, 分片数, 重连次数
    t0 = time.time()
    stop_at = t0 + args.duration
    warm_until = t0 + args.warmup

    await asyncio.gather(*[worker(i, host, port, path, ctx, args.fetch_ts,
                                  stop_at, warm_until, lat, errors, meta)
                           for i in range(args.conns)])

    elapsed = max(0.1, time.time() - t0 - args.warmup)
    total_req = len(lat) + meta[1]
    res = {
        "url": args.url,
        "mode": "hls+ts" if args.fetch_ts else "hls",
        "conns": args.conns,
        "duration": round(elapsed, 1),
        "requests": total_req,
        "rps": round(total_req / elapsed, 1),
        "errors": len(errors),
        "error_rate": round(100.0 * len(errors) / max(1, total_req + len(errors)), 2),
        "p50_ms": round(pct(lat, 50), 1),
        "p95_ms": round(pct(lat, 95), 1),
        "p99_ms": round(pct(lat, 99), 1),
        "mbps": round(meta[0] * 8 / 1e6 / elapsed, 2),
        "reconnects": meta[2],
        "error_kinds": sorted(set(errors))[:3],
    }
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--url", required=True)
    ap.add_argument("--conns", type=int, default=32)
    ap.add_argument("--duration", type=int, default=30)
    ap.add_argument("--warmup", type=int, default=3)
    ap.add_argument("--fetch-ts", action="store_true", help="同时下载播放列表里的第一个分片")
    ap.add_argument("--json", default="")
    args = ap.parse_args()

    res = asyncio.run(main_async(args))
    print(json.dumps(res, ensure_ascii=False))

    if args.json:
        try:
            data = json.load(open(args.json))
        except Exception:
            data = []
        data.append(res)
        json.dump(data, open(args.json, "w"), ensure_ascii=False, indent=1)


if __name__ == "__main__":
    main()
