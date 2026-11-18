#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""收藏与历史接口测试：toggle 两次、列表、进度前进不回退"""
import hashlib
import json
import socket
import struct
import sys

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000

C2S_LOGIN = 0x0002
C2S_FAV_TOGGLE = 0x0020
C2S_FAV_LIST = 0x0021
C2S_HISTORY_REPORT = 0x0030
C2S_HISTORY_LIST = 0x0031

PHONE = "13900000001"
PASSWORD = "123456"


def auth_key(p, pw):
    return hashlib.sha256(("%s:%s" % (p, pw)).encode()).hexdigest()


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


def main():
    results = []

    def check(name, ok, detail=""):
        results.append(ok)
        print("[%s] %-28s %s" % ("PASS" if ok else "FAIL", name, detail))

    sock = socket.create_connection((HOST, PORT), timeout=8)
    try:
        login = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PHONE, PASSWORD)})
        token = login.get("token", "")
        check("login", login.get("code") == 0 and token, token[:8] + "...")

        r = call(sock, C2S_FAV_TOGGLE, {"token": token, "vid": 1})
        check("fav add", r.get("code") == 0 and r.get("fav") is True, str(r))

        r = call(sock, C2S_FAV_LIST, {"token": token, "page": 1, "size": 20})
        titles = [i.get("title") for i in r.get("items", [])]
        check("fav list has 1", r.get("code") == 0 and len(titles) == 1, str(titles))

        r = call(sock, C2S_FAV_TOGGLE, {"token": token, "vid": 1})
        check("fav remove", r.get("code") == 0 and r.get("fav") is False, str(r))

        r = call(sock, C2S_FAV_LIST, {"token": token, "page": 1, "size": 20})
        check("fav list empty", len(r.get("items", [])) == 0, str(len(r.get("items", []))))

        r = call(sock, C2S_HISTORY_REPORT, {"token": token, "vid": 2, "position": 83})
        check("history report 83", r.get("code") == 0, str(r))

        r = call(sock, C2S_HISTORY_REPORT, {"token": token, "vid": 2, "position": 30})
        check("history rewind 30", r.get("code") == 0, str(r))

        r = call(sock, C2S_HISTORY_LIST, {"token": token, "page": 1, "size": 20})
        items = r.get("items", [])
        pos = items[0].get("position") if items else -1
        check("history keeps 83", pos == 83, "position=%s" % pos)

        # 无 token 必须被拒
        r = call(sock, C2S_FAV_LIST, {"page": 1, "size": 10})
        check("fav list no token", r.get("code") == 1004, "code=%s" % r.get("code"))
    finally:
        sock.close()

    passed = sum(1 for x in results if x)
    print("\nTotals: %d passed, %d failed" % (passed, len(results) - passed))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
