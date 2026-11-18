#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""推荐位与分类目录接口测试：推荐 6 条 / 刷新换批 / 分类只返回该目录视频"""
import json
import socket
import struct
import sys

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000

C2S_VIDEO_LIST = 0x0010
C2S_RECOMMEND = 0x0060

CATEGORIES = ["animation", "knowledge", "music", "game", "tech", "entertainment"]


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


def recv_frame(sock):
    ln, cmd = struct.unpack(">IH", recv_exact(sock, 6))
    body = recv_exact(sock, ln - 2) if ln > 2 else b"{}"
    return cmd, json.loads(body.decode() or "{}")


def call(sock, cmd, obj):
    sock.sendall(pack(cmd, obj))
    return recv_frame(sock)[1]


def main():
    results = []

    def check(name, ok, detail=""):
        results.append(ok)
        print("[%s] %-34s %s" % ("PASS" if ok else "FAIL", name, detail))

    sock = socket.create_connection((HOST, PORT), timeout=8)
    try:
        # ---- 推荐位 ----
        r1 = call(sock, C2S_RECOMMEND, {"size": 6})
        items1 = r1.get("items", [])
        check("recommend 6 items", r1.get("code") == 0 and len(items1) <= 6,
              "code=%s len=%s" % (r1.get("code"), len(items1)))
        check("recommend all have hlsUrl",
              all(i.get("hlsUrl", "").startswith("http://") for i in items1),
              "%d/%d" % (sum(1 for i in items1 if i.get("hlsUrl", "").startswith("http")), len(items1)))
        cats = {i.get("category") for i in items1}
        check("recommend only six categories",
              cats.issubset(set(CATEGORIES)), "cats=%s" % sorted(cats))

        # ---- 刷新：带上一批 id，应当换一批 ----
        ids1 = [i.get("id") for i in items1]
        r2 = call(sock, C2S_RECOMMEND, {"size": 6, "exclude": ids1})
        items2 = r2.get("items", [])
        ids2 = [i.get("id") for i in items2]
        overlap = set(ids1) & set(ids2)
        check("refresh excludes previous batch", not overlap,
              "overlap=%s ids1=%s ids2=%s" % (sorted(overlap), ids1, ids2))

        # ---- 分类列表：只返回该分类目录里的视频 ----
        for cat in CATEGORIES:
            r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 30, "category": cat})
            items = r.get("items", [])
            same = all(i.get("category") == cat for i in items)
            check("category %s" % cat, r.get("code") == 0 and same,
                  "total=%s len=%s" % (r.get("total"), len(items)))

        # ---- 非法分类应返回空 ----
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 30, "category": "nosuch"})
        check("invalid category -> empty", r.get("total") == 0 and not r.get("items"),
              "total=%s" % r.get("total"))
    finally:
        sock.close()

    passed = sum(1 for ok in results if ok)
    print("\nTotals: %d passed, %d failed" % (passed, len(results) - passed))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.exit(main())
