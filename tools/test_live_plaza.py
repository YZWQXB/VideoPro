#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""直播广场接口测试（适配一次性推流凭证）

覆盖：
  1) 开播后列表返回房间，带 status/标题/主播/人数/拉流地址
  2) 停播后房间立即从列表消失
  3) 观看人数：进房 +1、重复进房不重复、退房 -1
  4) 无切片的僵尸房间超过宽限期后被过滤

注意：流名不再固定，每次开播要用登录下发的一次性凭证，
实际流名形如 "<stream>__<token>"。

用法（服务器本机）：python3 tools/test_live_plaza.py
"""
import hashlib
import json
import os
import socket
import struct
import time
import urllib.request

HOST = "127.0.0.1"
PORT = 9000
AUTH_HTTP = "http://127.0.0.1:8081"

C2S_LOGIN = 0x0002
C2S_LIVE_LIST = 0x0050
C2S_LIVE_JOIN = 0x0051
C2S_LIVE_LEAVE = 0x0052

PHONE = "13900000001"
PASSWORD = "123456"


def auth_key():
    return hashlib.sha256(("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()


def pack(cmd, obj):
    body = json.dumps(obj, ensure_ascii=False).encode()
    return struct.pack(">IH", len(body) + 2, cmd) + body


def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("连接被关闭")
        buf += chunk
    return buf


def call(sock, cmd, obj):
    sock.sendall(pack(cmd, obj))
    ln, _ = struct.unpack(">IH", recv_exact(sock, 6))
    return json.loads(recv_exact(sock, ln - 2).decode() or "{}")


def login():
    s = socket.create_connection((HOST, PORT), timeout=10)
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key()})
    assert r.get("code") == 0, "登录失败: %s" % r
    return s, r["token"]


def new_ticket():
    """登录拿凭证，返回完整流名（含 __token）"""
    s = socket.create_connection((HOST, PORT), timeout=10)
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key()})
    s.close()
    assert r.get("code") == 0, "登录失败: %s" % r
    return "%s__%s" % (r["pushStream"], r["pushToken"])


def publish(full_name):
    url = "%s/publish?name=%s&app=live&addr=127.0.0.1" % (AUTH_HTTP, full_name)
    with urllib.request.urlopen(url, timeout=5) as resp:
        return resp.status


def unpublish(full_name):
    url = "%s/unpublish?name=%s&app=live&addr=127.0.0.1" % (AUTH_HTTP, full_name)
    with urllib.request.urlopen(url, timeout=5) as resp:
        return resp.status


def rooms(sock, token):
    r = call(sock, C2S_LIVE_LIST, {"token": token})
    assert r.get("code") == 0, "列表失败: %s" % r
    return r.get("items", [])


def find(items, stream_prefix):
    """按去掉 __token 的流名前缀查找房间"""
    for it in items:
        if stream_prefix in it.get("hlsUrl", ""):
            return it
    return None


def test_room_visible_with_fields():
    full = new_ticket()
    prefix = full.split("__")[0]
    sock, token = login()
    try:
        assert publish(full) == 200, "开播被拒"
        room = find(rooms(sock, token), prefix)
        assert room is not None, "开播后列表里找不到房间 %s" % prefix
        assert room.get("status") == "live", "status 应为 live，实际 %r" % room.get("status")
        assert room.get("title"), "title 不能为空"
        assert room.get("author"), "author 不能为空"
        assert int(room.get("uid", 0)) > 0, "uid 必须为正"
        assert int(room.get("viewers", -1)) >= 0, "viewers 必须 >= 0"
        assert full in room.get("hlsUrl", ""), "hlsUrl 应含完整流名: %r" % room.get("hlsUrl")
        assert room.get("startedAt"), "startedAt 不能为空"
        print("✓ 字段完整: title=%s author=%s viewers=%s" %
              (room["title"], room["author"], room["viewers"]))
    finally:
        unpublish(full)
        sock.close()


def test_room_disappears_on_stop():
    full = new_ticket()
    prefix = full.split("__")[0]
    sock, token = login()
    try:
        assert publish(full) == 200
        assert find(rooms(sock, token), prefix) is not None, "开播后应可见"
        unpublish(full)
        assert find(rooms(sock, token), prefix) is None, "停播后房间仍在列表里（僵尸）"
        print("✓ 停播后房间已移除")
    finally:
        sock.close()


def test_viewers_join_leave():
    full = new_ticket()
    prefix = full.split("__")[0]
    sock, token = login()
    try:
        assert publish(full) == 200
        before = int(find(rooms(sock, token), prefix)["viewers"])

        r = call(sock, C2S_LIVE_JOIN, {"token": token, "name": full})
        assert r.get("code") == 0, "进房失败: %s" % r
        assert int(r["viewers"]) == before + 1, "进房后应 +1，实际 %r" % r.get("viewers")

        r = call(sock, C2S_LIVE_JOIN, {"token": token, "name": full})
        assert int(r["viewers"]) == before + 1, "重复进房不该重复计数"

        r = call(sock, C2S_LIVE_LEAVE, {"token": token, "name": full})
        assert int(r["viewers"]) == before, "退房后应回到 %d，实际 %r" % (before, r.get("viewers"))
        print("✓ 人数 join/leave 正确（%d → %d → %d）" % (before, before + 1, before))
    finally:
        unpublish(full)
        sock.close()


def test_stale_room_hidden():
    full = new_ticket()
    prefix = full.split("__")[0]
    slice_path = "/var/media/livehls/%s.m3u8" % full
    if os.path.exists(slice_path):
        os.remove(slice_path)

    sock, token = login()
    try:
        assert publish(full) == 200
        assert find(rooms(sock, token), prefix) is not None, "宽限期内不该消失"
        time.sleep(17)
        assert find(rooms(sock, token), prefix) is None, "无切片的僵尸房间仍在列表里"
        print("✓ 无切片的僵尸房间已过滤")
    finally:
        unpublish(full)
        sock.close()


if __name__ == "__main__":
    failed = 0
    for fn in (test_room_visible_with_fields, test_room_disappears_on_stop,
               test_viewers_join_leave, test_stale_room_hidden):
        try:
            print("\n== %s ==" % fn.__name__)
            fn()
        except Exception as exc:
            failed += 1
            print("✗ %s: %s" % (fn.__name__, exc))
    print("\n结果：%d 个用例失败" % failed)
    raise SystemExit(1 if failed else 0)
