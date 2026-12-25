#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Redis 读缓存功能验证（在服务端机器上跑，需要本机 redis-cli / mysql）。

覆盖：
  1) 登录写 token 缓存
  2) 点播列表命中缓存（keyspace_hits 递增 + 两次响应一致）
  3) 详情缓存命中
  4) 推荐候选池缓存
  5) 观看上报：Redis 计数 + 同人同片 5 分钟去重
  6) 观看数批量回写 MySQL（等 flushSeconds）
  7) 登出删 token 缓存，旧 token 立即失效
  8) 直播列表正常
"""
import hashlib
import json
import os
import random
import socket
import struct
import subprocess
import sys
import time

HOST = os.environ.get("VP_HOST", "127.0.0.1")
PORT = int(os.environ.get("VP_PORT", "9000"))
PHONE = os.environ.get("VP_TEST_PHONE", "13900000001")
PASSWORD = os.environ.get("VP_TEST_PWD", "123456")
VID = int(os.environ.get("VP_TEST_VID", "66"))

C2S_LOGIN = 0x0002
C2S_LOGOUT = 0x0003
C2S_VIDEO_LIST = 0x0010
C2S_VIDEO_DETAIL = 0x0011
C2S_VIEW_REPORT = 0x0046
C2S_LIVE_LIST = 0x0050
C2S_RECOMMEND = 0x0060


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


def login():
    s = socket.create_connection((HOST, PORT), timeout=8)
    key = hashlib.sha256(("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": key})
    assert r.get("code") == 0, "登录失败: %r" % r
    return s, r["token"], r["uid"]


def redis(*args):
    out = subprocess.run(["redis-cli"] + list(args), capture_output=True, text=True)
    return out.stdout.strip()


def redis_exists(key):
    return redis("EXISTS", key) == "1"


def keyspace_hits():
    info = redis("INFO", "stats")
    for line in info.splitlines():
        if line.startswith("keyspace_hits:"):
            return int(line.split(":")[1].strip())
    return 0


def read_ini(key, default=None):
    path = os.path.expanduser("~/videopro/config.ini")
    try:
        for line in open(path, encoding="utf-8"):
            line = line.strip()
            if line.startswith("password="):
                PWD[0] = line.split("=", 1)[1].strip()
            if line.startswith(key + "="):
                return line.split("=", 1)[1].strip()
    except OSError:
        pass
    return default


PWD = [None]


def mysql(sql):
    subprocess.run(["mysql", "-N", "-u", "vp", "-p" + (PWD[0] or ""), "videopro"],
                   input=sql, text=True, capture_output=True)


def mysql_value(sql):
    p = subprocess.run(["mysql", "-N", "-u", "vp", "-p" + (PWD[0] or ""), "videopro"],
                       input=sql, text=True, capture_output=True)
    return p.stdout.strip()


# ---------------- cases ----------------

def test_login_token_cached():
    s, token, uid = login()
    assert redis_exists("vp:token:" + token), "登录后 Redis 里没有 token 缓存"
    print("✓ 登录写入 token 缓存")
    s.close()


def test_list_cache_hit():
    s, token, uid = login()
    try:
        body = {"token": token, "page": 1, "size": 12}
        redis("DEL", "vp:ls:all:1:1:12", "vp:total:all:1")
        r1 = call(s, C2S_VIDEO_LIST, body)
        assert r1.get("code") == 0, r1
        assert redis_exists("vp:ls:all:1:1:12"), "列表响应没写进缓存"
        assert redis_exists("vp:total:all:1"), "列表总数没写进缓存"
        h0 = keyspace_hits()
        r2 = call(s, C2S_VIDEO_LIST, body)
        h1 = keyspace_hits()
        assert r1 == r2, "第二次（命中缓存）响应与第一次不一致"
        assert h1 > h0, "第二次请求没有命中 Redis（keyspace_hits 未增加）"
        print("✓ 点播列表第二次命中缓存（hits +%d）" % (h1 - h0))
    finally:
        s.close()


def test_detail_cache_hit():
    s, token, uid = login()
    try:
        redis("DEL", "vp:detail:%d" % VID)
        r1 = call(s, C2S_VIDEO_DETAIL, {"vid": VID})
        assert r1.get("code") == 0, r1
        assert redis_exists("vp:detail:%d" % VID), "详情没写进缓存"
        h0 = keyspace_hits()
        r2 = call(s, C2S_VIDEO_DETAIL, {"vid": VID})
        h1 = keyspace_hits()
        assert r1 == r2, "详情缓存两次响应不一致"
        assert h1 > h0, "详情第二次请求没有命中缓存"
        print("✓ 详情第二次命中缓存（hits +%d）" % (h1 - h0))
    finally:
        s.close()


def test_recommend_pool():
    s, token, uid = login()
    try:
        redis("DEL", "vp:rec:pool")
        r1 = call(s, C2S_RECOMMEND, {"size": 6})
        assert r1.get("code") == 0 and len(r1.get("items", [])) > 0, r1
        assert redis_exists("vp:rec:pool"), "推荐候选池没写进缓存"
        ids = [it["id"] for it in r1["items"]]
        h0 = keyspace_hits()
        r2 = call(s, C2S_RECOMMEND, {"size": 6, "exclude": ids})
        h1 = keyspace_hits()
        assert r2.get("code") == 0 and len(r2.get("items", [])) > 0, r2
        assert not set(ids) & set(it["id"] for it in r2["items"]), "exclude 没生效，返回了上一批"
        assert h1 > h0, "推荐没复用候选池"
        print("✓ 推荐走候选池缓存且 exclude 生效（hits +%d）" % (h1 - h0))
    finally:
        s.close()


def test_view_report_and_dedupe():
    s, token, uid = login()
    try:
        # 清掉去重键与缓存计数，用库里的值作基数重新开始
        vid = VID
        redis("DEL", "vp:vd:%d:%d" % (uid, vid), "vp:vw:t:%d" % vid, "vp:vw:d:%d" % vid)
        redis("SREM", "vp:vw:dirty", str(vid))
        flush = int(read_ini("flushSeconds", "60"))
        r1 = call(s, C2S_VIEW_REPORT, {"token": token, "vid": vid})
        assert r1.get("code") == 0 and r1.get("counted") is True, r1
        r2 = call(s, C2S_VIEW_REPORT, {"token": token, "vid": vid})
        assert r2.get("code") == 0 and r2.get("counted") is False, r2
        assert r2.get("views") == r1.get("views"), "重复上报不应再加 1：%r vs %r" % (r1, r2)
        assert redis("GET", "vp:vw:t:%d" % vid) == str(r1["views"]), "Redis 总值与响应不一致"
        assert redis_exists("vp:vw:d:%d" % vid), "没有记录待回写增量"
        assert redis_exists("vp:vw:dirty"), "dirty 集合里没有该视频"
        # 详情里的 views 应取 Redis 实时值
        rd = call(s, C2S_VIDEO_DETAIL, {"vid": vid})
        assert rd.get("views") == r1["views"], "详情 views 未使用实时计数: %r vs %r" % (rd.get("views"), r1["views"])
        print("✓ 观看上报走 Redis 计数、同人重复不计数、详情展示实时值")

        # 等一次 flush，确认增量回写到 MySQL 且缓存增量被清掉
        db_before = int(mysql_value("SELECT views FROM video WHERE id = %d;" % vid) or 0)
        wait = min(flush + 2, 70)
        print("  … 等待 %ds 回写" % wait)
        time.sleep(wait)
        db_after = int(mysql_value("SELECT views FROM video WHERE id = %d;" % vid) or 0)
        assert db_after >= db_before, "回写后 DB views 反而变小: %d -> %d" % (db_before, db_after)
        assert not redis_exists("vp:vw:d:%d" % vid), "回写后增量键应已删除"
        assert redis("SISMEMBER", "vp:vw:dirty", str(vid)) == "0", "回写后 dirty 应移除该视频"
        print("✓ 观看数已批量回写 MySQL（DB views %d -> %d）" % (db_before, db_after))
    finally:
        s.close()


def test_logout_invalidates_token():
    s, token, uid = login()
    try:
        r = call(s, C2S_LOGOUT, {"token": token})
        assert r.get("code") == 0, r
        assert not redis_exists("vp:token:" + token), "登出后 token 缓存没删"
        # 旧 token 立刻不可用于鉴权接口
        r2 = call(s, C2S_VIEW_REPORT, {"token": token, "vid": VID})
        assert r2.get("code") != 0, "登出后旧 token 仍被放行: %r" % r2
        print("✓ 登出删除 token 缓存，旧 token 立即失效")
    finally:
        s.close()


def test_live_list():
    s, token, uid = login()
    try:
        r = call(s, C2S_LIVE_LIST, {})
        assert r.get("code") == 0, r
        print("✓ 直播列表正常（%d 个房间）" % len(r.get("items", [])))
    finally:
        s.close()


if __name__ == "__main__":
    if "--init-pwd" not in sys.argv:
        # 先读配置里的数据库密码（read_ini 顺带填充）
        read_ini("flushSeconds", "60")
    cases = [test_login_token_cached, test_list_cache_hit, test_detail_cache_hit,
             test_recommend_pool, test_view_report_and_dedupe,
             test_logout_invalidates_token, test_live_list]
    failed = 0
    for c in cases:
        try:
            c()
        except Exception as e:
            failed += 1
            print("✗ %s: %s: %s" % (c.__name__, type(e).__name__, e))
    print("== %d/%d 通过 ==" % (len(cases) - failed, len(cases)))
    sys.exit(1 if failed else 0)
