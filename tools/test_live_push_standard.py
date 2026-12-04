#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""用标准 websockets 库交叉验证推送服务端（含 token 校验）

为什么需要：tools/ws_min.py 是自己写的客户端，可能和服务端"错得一致"。
换成社区标准库再跑一遍，才算真的符合 RFC6455。

覆盖：
  1) 带合法 token 能握手并收到 snapshot
  2) 开播/下播事件
  3) 无 token / 假 token 被 1008 拒绝
  4) 缺 Sec-WebSocket-Key 被拒

用法（服务器本机）：python3 tools/test_live_push_standard.py
"""
import asyncio
import hashlib
import json
import socket
import struct
import sys
import urllib.request

import websockets

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8082
AUTH_HTTP = "http://127.0.0.1:8081"


def call(cmd, obj, timeout=8):
    """协议层单次调用"""
    s = socket.create_connection((HOST, 9000), timeout=timeout)
    body = json.dumps(obj, ensure_ascii=False).encode()
    s.sendall(struct.pack(">IH", len(body) + 2, cmd) + body)
    ln, _ = struct.unpack(">IH", s.recv(6))
    data = b""
    while len(data) < ln - 2:
        data += s.recv(ln - 2 - len(data))
    s.close()
    return json.loads(data.decode() or "{}")


def login():
    return call(0x0002, {"phone": "13900000001",
                         "authKey": hashlib.sha256(b"13900000001:123456").hexdigest()})


def publish(name, on=True):
    action = "publish" if on else "unpublish"
    with urllib.request.urlopen("%s/%s?name=%s&app=live&addr=127.0.0.1"
                                % (AUTH_HTTP, action, name), timeout=5) as resp:
        return resp.status


def ws_url(token):
    return "ws://%s:%d/ws/live?token=%s" % (HOST, PORT, token)


async def expect(ws, event, timeout=5):
    deadline = asyncio.get_event_loop().time() + timeout
    while True:
        left = deadline - asyncio.get_event_loop().time()
        if left <= 0:
            raise AssertionError("等 %s 超时" % event)
        msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=left))
        if msg.get("event") == event:
            return msg


async def main():
    failures = 0
    r = login()
    assert r.get("code") == 0, "登录失败: %s" % r
    token = r["token"]
    stream = "%s__%s" % (r["pushStream"], r["pushToken"])

    # 1) 合法 token：握手 + snapshot + 事件
    try:
        async with websockets.connect(ws_url(token), open_timeout=8) as ws:
            msg = json.loads(await asyncio.wait_for(ws.recv(), timeout=5))
            assert msg["event"] == "snapshot", "首个消息应为 snapshot"
            assert isinstance(msg["items"], list)
            print("✓ 标准库握手成功，收到 snapshot（%d 个房间）" % len(msg["items"]))

            publish(stream, True)
            started = await expect(ws, "live_started")
            assert started["name"] == stream
            assert started["hlsUrl"].endswith(".m3u8")
            print("✓ 收到 live_started")

            publish(stream, False)
            await expect(ws, "live_stopped")
            print("✓ 收到 live_stopped")
    except Exception as exc:
        failures += 1
        print("✗ 交叉验证失败: %s" % exc)
        try:
            publish(stream, False)
        except Exception:
            pass

    # 2) 无 token / 假 token：必须被 1008 拒绝，且拿不到 snapshot
    for label, url in (("无 token", ws_url("")), ("假 token", ws_url("0" * 32))):
        try:
            async with websockets.connect(url, open_timeout=8) as ws:
                await asyncio.wait_for(ws.recv(), timeout=3)
            failures += 1
            print("✗ %s 竟然收到了数据" % label)
        except Exception as exc:
            text = str(exc)
            assert "1008" in text or "invalid token" in text, "拒绝方式不对: %s" % text
            print("✓ %s 被拒绝（1008）" % label)

    # 3) 缺 Sec-WebSocket-Key
    try:
        s = socket.create_connection((HOST, PORT), timeout=5)
        s.sendall(b"GET /ws/live?token=x HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n"
                  b"Connection: Upgrade\r\n\r\n")
        resp = s.recv(200)
        s.close()
        assert resp == b"" or b"400" in resp, "非法握手被接受: %r" % resp[:60]
        print("✓ 缺 Sec-WebSocket-Key 被拒绝")
    except Exception as exc:
        failures += 1
        print("✗ 非法握手处理异常: %s" % exc)

    return failures


if __name__ == "__main__":
    sys.exit(1 if asyncio.get_event_loop().run_until_complete(main()) else 0)
