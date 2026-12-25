#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Phase 2/4 功能验证（在服务端机器上跑，需已造压测数据 bench_*）：
  1) 游标分页：nextCursor 下一页与 page=2 一致、无重复、深页 page=50 游标等于 page=51
  2) 关键字搜索：>=2 字走 ngram 全文索引，结果包含子串且数量正确；单字退回 LIKE
  3) 登录失败限流：同号连续失败 10 次后拒绝，清掉限流键后恢复
"""
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys

HOST = os.environ.get("VP_HOST", "127.0.0.1")
PORT = int(os.environ.get("VP_PORT", "9000"))
PHONE = os.environ.get("VP_TEST_PHONE", "13900000001")
PASSWORD = os.environ.get("VP_TEST_PWD", "123456")

C2S_LOGIN = 0x0002
C2S_VIDEO_LIST = 0x0010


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
    body = recv_exact(sock, ln - 2) if ln > 2 else b"{}"
    return json.loads(body.decode() or "{}")


def auth_key(password):
    return hashlib.sha256(("%s:%s" % (PHONE, password)).encode()).hexdigest()


def login():
    s = socket.create_connection((HOST, PORT), timeout=8)
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PASSWORD)})
    assert r.get("code") == 0, "登录失败: %r" % r
    return s, r["token"]


def redis(*args):
    return subprocess.run(["redis-cli"] + list(args), capture_output=True, text=True).stdout.strip()


def ids_of(r):
    return [int(it["id"]) for it in r.get("items", [])]


def test_cursor_pagination():
    s, token = login()
    try:
        r1 = call(s, C2S_VIDEO_LIST, {"token": token, "page": 1, "size": 12})
        assert r1.get("code") == 0 and len(ids_of(r1)) == 12, r1
        cur = r1.get("nextCursor", "")
        assert cur, "响应缺少 nextCursor"

        r2_cur = call(s, C2S_VIDEO_LIST, {"token": token, "size": 12, "cursor": cur})
        r2_page = call(s, C2S_VIDEO_LIST, {"token": token, "page": 2, "size": 12})
        assert r2_cur.get("code") == 0 and len(ids_of(r2_cur)) == 12, r2_cur
        assert not set(ids_of(r1)) & set(ids_of(r2_cur)), "游标页与首页有重复"
        assert ids_of(r2_cur) == ids_of(r2_page), \
            "cursor 页与 page=2 不一致:\n%s\n%s" % (ids_of(r2_cur), ids_of(r2_page))
        print("✓ 游标分页：nextCursor 页与 page=2 一致且无重复")

        # 深页（OFFSET 路径）与游标链一致
        r50 = call(s, C2S_VIDEO_LIST, {"token": token, "page": 50, "size": 12})
        r51 = call(s, C2S_VIDEO_LIST, {"token": token, "page": 51, "size": 12})
        assert len(ids_of(r50)) == 12 and len(ids_of(r51)) == 12, (len(ids_of(r50)), len(ids_of(r51)))
        r51_cur = call(s, C2S_VIDEO_LIST, {"token": token, "size": 12, "cursor": r50["nextCursor"]})
        assert ids_of(r51_cur) == ids_of(r51), "深页游标与 page=51 不一致"
        print("✓ 深页：page=50 的 nextCursor 与 page=51 顺序一致（keyset 与 OFFSET 等价）")
    finally:
        s.close()


def test_keyword_search():
    s, token = login()
    try:
        r = call(s, C2S_VIDEO_LIST, {"token": token, "keyword": "bench_video_12", "size": 30})
        assert r.get("code") == 0, r
        assert r.get("total") == 111, "子串计数与预期不符: %s" % r.get("total")
        assert all("bench_video_12" in it["title"] for it in r["items"]), "返回了不含关键字的条目"
        print("✓ 全文检索：'bench_video_12' 命中 %d 条（与 LIKE 子串计数一致）" % r["total"])

        r1 = call(s, C2S_VIDEO_LIST, {"token": token, "keyword": "bench_video_1234", "size": 12})
        assert r1.get("total") == 1 and "bench_video_1234" in r1["items"][0]["title"], r1
        print("✓ 全文检索：精确词只匹配 1 条")

        # 单字符走 LIKE 兜底，仍然正常返回
        rs = call(s, C2S_VIDEO_LIST, {"token": token, "keyword": "b", "size": 12})
        assert rs.get("code") == 0 and len(ids_of(rs)) == 12, rs
        print("✓ 单字符关键字走 LIKE 兜底（%d 条）" % rs.get("total", 0))
    finally:
        s.close()


def test_login_rate_limit():
    key = "vp:lfb:%s" % PHONE
    redis("DEL", key)
    s = socket.create_connection((HOST, PORT), timeout=8)
    try:
        # 用错误密码连续失败 10 次
        for i in range(10):
            r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key("wrong-pass")})
            assert r.get("code") == 1003, (i, r)
        # 第 11 次即使密码正确也应被限流拒绝
        r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PASSWORD)})
        assert r.get("code") == 1003 and "频繁" in r.get("msg", ""), r
        print("✓ 登录限流：连续失败 10 次后正确密码也被拒（%s）" % r.get("msg"))

        redis("DEL", key)
        r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PASSWORD)})
        assert r.get("code") == 0, "清除限流键后应恢复登录: %r" % r
        print("✓ 清除限流键后恢复正常登录")
    finally:
        redis("DEL", key)
        s.close()


if __name__ == "__main__":
    cases = [test_cursor_pagination, test_keyword_search, test_login_rate_limit]
    failed = 0
    for c in cases:
        try:
            c()
        except Exception as e:
            failed += 1
            print("✗ %s: %s: %s" % (c.__name__, type(e).__name__, e))
    print("== %d/%d 通过 ==" % (len(cases) - failed, len(cases)))
    sys.exit(1 if failed else 0)
