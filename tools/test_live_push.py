#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""直播状态推送（WebSocket）集成测试

覆盖：
  1) 连上后立刻收到 snapshot（当前在播房间列表）
  2) 有人开播 → 收到 live_started
  3) 有人下播 → 收到 live_stopped
  4) 观众进房 → 收到 viewers 变化

用法（在服务器本机跑）：
    python3 tools/test_live_push.py [host] [port]
"""
import hashlib
import json
import socket
import struct
import sys
import urllib.request

from ws_min import MiniWS

HOST = sys.argv[1] if len(sys.argv) > 1 else "127.0.0.1"
WS_PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 8082
AUTH_HTTP = "http://127.0.0.1:8081"
STREAM = ""     # 完整流名 "<stream>__<token>"，开播前由凭证决定


def ws_url():
    """WS 需要登录 token：先登录再拼 URL"""
    s = socket.create_connection((HOST, 9000), timeout=8)
    body = json.dumps({"phone": "13900000001",
                       "authKey": hashlib.sha256(b"13900000001:123456").hexdigest()}).encode()
    s.sendall(struct.pack(">IH", len(body) + 2, 0x0002) + body)
    ln, _ = struct.unpack(">IH", s.recv(6))
    data = s.recv(ln - 2) if ln > 2 else b"{}"
    s.close()
    return json.loads(data.decode())["token"]


def ticket():
    """登录拿一次性推流凭证"""
    s = socket.create_connection((HOST, 9000), timeout=8)
    body = json.dumps({"phone": "13900000001",
                       "authKey": hashlib.sha256(b"13900000001:123456").hexdigest()}).encode()
    s.sendall(struct.pack(">IH", len(body) + 2, 0x0002) + body)
    ln, _ = struct.unpack(">IH", s.recv(6))
    data = s.recv(ln - 2) if ln > 2 else b"{}"
    s.close()
    return json.loads(data.decode())


def publish(name):
    with urllib.request.urlopen("%s/publish?name=%s&app=live&addr=127.0.0.1"
                                % (AUTH_HTTP, name), timeout=5) as resp:
        return resp.status


def unpublish(name):
    with urllib.request.urlopen("%s/unpublish?name=%s&app=live&addr=127.0.0.1"
                                % (AUTH_HTTP, name), timeout=5) as resp:
        return resp.status


def wait_event(ws, event, limit=4):
    """跳过无关事件，直到等到目标事件"""
    for _ in range(limit):
        msg = ws.recv_json()
        if msg.get("event") == event:
            return msg
    raise AssertionError("没等到事件 %s" % event)


def test_snapshot_on_connect():
    """连上就应该收到一份当前房间快照，客户端据此立即绘制，不必等轮询"""
    ws = MiniWS(HOST, WS_PORT, "/ws/live?token=%s" % ws_url())
    try:
        msg = ws.recv_json()
        assert msg.get("event") == "snapshot", "首个消息应为 snapshot，实际 %r" % msg.get("event")
        assert isinstance(msg.get("items"), list), "snapshot 必须带 items 数组"
        print("✓ 连接即收到 snapshot（%d 个房间）" % len(msg["items"]))
    finally:
        ws.close()


def test_start_and_stop_events():
    """开播/下播要主动推事件"""
    ws = MiniWS(HOST, WS_PORT, "/ws/live?token=%s" % ws_url())
    global STREAM
    ws.recv_json()                                   # 吃掉 snapshot
    r = ticket()
    STREAM = "%s__%s" % (r["pushStream"], r["pushToken"])
    try:
        publish(STREAM)
        started = wait_event(ws, "live_started")
        assert started.get("name") == STREAM, "事件里的流名不对: %r" % started.get("name")
        assert started.get("hlsUrl", "").endswith("%s.m3u8" % STREAM), "hlsUrl 不对"
        assert int(started.get("uid", 0)) > 0, "live_started 应带主播 uid"
        print("✓ 收到 live_started: %s" % started["name"])

        unpublish(STREAM)
        stopped = wait_event(ws, "live_stopped")
        assert stopped.get("name") == STREAM, "下播事件流名不对: %r" % stopped.get("name")
        print("✓ 收到 live_stopped: %s" % stopped["name"])
    finally:
        ws.close()


def test_viewers_update():
    """观众进房要推 viewers 事件，广场卡片上的人数才能实时变"""

    ws = MiniWS(HOST, WS_PORT, "/ws/live?token=%s" % ws_url())
    global STREAM
    ws.recv_json()
    r = ticket()
    STREAM = "%s__%s" % (r["pushStream"], r["pushToken"])
    try:
        publish(STREAM)
        wait_event(ws, "live_started")

        # 用协议层 JOIN 模拟一个观众进房
        token = _login_token()
        s = socket.create_connection((HOST, 9000), timeout=8)
        body = json.dumps({"token": token, "name": STREAM}).encode()
        s.sendall(struct.pack(">IH", len(body) + 2, 0x0051) + body)
        s.recv(4096)
        s.close()

        msg = wait_event(ws, "viewers")
        assert msg.get("name") == STREAM, "viewers 事件流名不对"
        assert int(msg.get("viewers", -1)) >= 1, "人数应 >= 1，实际 %r" % msg.get("viewers")
        print("✓ 收到 viewers 更新: %d" % msg["viewers"])
    finally:
        unpublish(STREAM)
        ws.close()


def _login_token():
    import hashlib

    phone, pwd = "13900000001", "123456"
    key = hashlib.sha256(("%s:%s" % (phone, pwd)).encode()).hexdigest()
    s = socket.create_connection((HOST, 9000), timeout=8)
    body = json.dumps({"phone": phone, "authKey": key}).encode()
    s.sendall(struct.pack(">IH", len(body) + 2, 0x0002) + body)
    ln, _ = struct.unpack(">IH", s.recv(6))
    data = s.recv(ln - 2) if ln > 2 else b"{}"
    s.close()
    return json.loads(data.decode())["token"]


if __name__ == "__main__":
    failed = 0
    for fn in (test_snapshot_on_connect, test_start_and_stop_events, test_viewers_update):
        try:
            print("\n== %s ==" % fn.__name__)
            fn()
        except Exception as exc:
            failed += 1
            print("✗ %s: %s" % (fn.__name__, exc))
    print("\n结果：%d 个用例失败" % failed)
    sys.exit(1 if failed else 0)
