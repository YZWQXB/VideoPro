#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""视频目录接口冒烟测试：列表分页 / 分类 / 关键字 / 详情 / 不存在"""
import json
import socket
import struct
import sys

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000

C2S_VIDEO_LIST = 0x0010
C2S_VIDEO_DETAIL = 0x0011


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
        print("[%s] %-30s %s" % ("PASS" if ok else "FAIL", name, detail))

    sock = socket.create_connection((HOST, PORT), timeout=6)
    try:
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 12})
        items = r.get("items", [])
        total = r.get("total", 0)
        check("list all", r.get("code") == 0 and total >= 8 and len(items) == min(total, 12),
              "total=%s len=%s" % (total, len(items)))

        first = items[0] if items else {}
        check("item has hlsUrl", bool(first.get("hlsUrl")), first.get("hlsUrl", "-"))
        check("hlsUrl is absolute", str(first.get("hlsUrl", "")).startswith("http://"),
              first.get("hlsUrl", "-"))

        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 4})
        check("page size 4", len(r.get("items", [])) == 4 and r.get("total", 0) >= 8,
              "len=%s total=%s" % (len(r.get("items", [])), r.get("total")))

        r = call(sock, C2S_VIDEO_LIST, {"page": 2, "size": 4})
        check("page 2", len(r.get("items", [])) == 4, "len=%s" % len(r.get("items", [])))

        # rec 是已废弃的旧分类：现在应当返回空（而不是把整库捞出来）
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "category": "rec"})
        check("legacy category=rec -> empty", r.get("total", 0) == 0, "total=%s" % r.get("total"))

        # tv 是电视频道页用的分类，必须能查（10 个频道），不能因为"不是六大分类"被拒
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "category": "tv"})
        check("filter category=tv 有频道", r.get("total", 0) >= 1, "total=%s" % r.get("total"))

        # 六大分类之一
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "category": "knowledge"})
        check("filter category=knowledge", r.get("total", 0) >= 1, "total=%s" % r.get("total"))

        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "keyword": "同步"})
        check("keyword 同步", r.get("total", 0) >= 1, "total=%s" % r.get("total"))

        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "keyword": "不存在的关键词"})
        check("keyword miss", r.get("total") == 0 and r.get("items") == [], "total=%s" % r.get("total"))

        # size 超上限要被夹到 50，而不是把服务端拖死
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 100000})
        check("size clamped", r.get("size") == 50, "size=%s" % r.get("size"))

        r = call(sock, C2S_VIDEO_DETAIL, {"vid": 1})
        check("detail vid=1", r.get("code") == 0 and r.get("title"),
              r.get("title", "-"))

        r = call(sock, C2S_VIDEO_DETAIL, {"vid": 9999})
        check("detail missing", r.get("code") == 1006, "code=%s" % r.get("code"))

        r = call(sock, C2S_VIDEO_DETAIL, {})
        check("detail bad param", r.get("code") == 1001, "code=%s" % r.get("code"))
    finally:
        sock.close()

    passed = sum(1 for x in results if x)
    print("\nTotals: %d passed, %d failed" % (passed, len(results) - passed))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
