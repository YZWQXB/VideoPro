#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
VideoPro 服务端协议冒烟测试（不依赖 Qt）

按 shared/protocol 的帧格式发真实字节：
  [u32 len BE][u16 cmd BE][body]
  len = len(body) + 2
"""
import hashlib
import json
import socket
import struct
import sys

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000

C2S_REGISTER = 0x0001
C2S_LOGIN = 0x0002
C2S_LOGOUT = 0x0003
C2S_HEARTBEAT = 0x0004

import random
# 每次跑用新号，避免"已注册(1002)"把新增用例挤掉
PHONE = "139%08d" % random.randint(1, 99999999)
PASSWORD = "123456"


def auth_key(phone, password):
    """客户端算的摘要，明文密码不出本机"""
    return hashlib.sha256(("%s:%s" % (phone, password)).encode()).hexdigest()


def pack(cmd, obj):
    body = json.dumps(obj, ensure_ascii=False).encode()
    return struct.pack(">IH", len(body) + 2, cmd) + body


def recv_exact(sock, n):
    buf = b""
    while len(buf) < n:
        chunk = sock.recv(n - len(buf))
        if not chunk:
            raise RuntimeError("连接被关闭，期望 %d 字节，只收到 %d" % (n, len(buf)))
        buf += chunk
    return buf


def recv_frame(sock):
    ln, cmd = struct.unpack(">IH", recv_exact(sock, 6))
    body = recv_exact(sock, ln - 2) if ln > 2 else b"{}"
    return cmd, json.loads(body.decode() or "{}")


def call(sock, cmd, obj):
    sock.sendall(pack(cmd, obj))
    _, body = recv_frame(sock)
    return body


def main():
    results = []

    def check(name, actual_code, expect_code, detail=""):
        ok = actual_code == expect_code
        results.append(ok)
        print("[%s] %-32s code=%-5s expect=%-5s %s"
              % ("PASS" if ok else "FAIL", name, actual_code, expect_code, detail))
        return ok

    sock = socket.create_connection((HOST, PORT), timeout=6)
    try:
        key = auth_key(PHONE, PASSWORD)

        r = call(sock, C2S_REGISTER, {"phone": PHONE, "authKey": key})
        check("register new phone", r.get("code"), 0, "uid=%s" % r.get("uid"))

        r = call(sock, C2S_REGISTER, {"phone": PHONE, "authKey": key})
        check("register duplicate", r.get("code"), 1002)

        r = call(sock, C2S_REGISTER, {"phone": "123", "authKey": key})
        check("register bad phone", r.get("code"), 1001)

        r = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PHONE, "wrong")})
        check("login wrong password", r.get("code"), 1003)

        r = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": key})
        token = r.get("token", "")
        check("login ok", r.get("code"), 0, "token=%s..." % token[:8])

        r = call(sock, C2S_HEARTBEAT, {"token": token})
        check("heartbeat with token", r.get("code"), 0)

        r = call(sock, C2S_HEARTBEAT, {"token": "00000000-0000-0000-0000-000000000000"})
        check("heartbeat fake token", r.get("code"), 1004)

        r = call(sock, C2S_HEARTBEAT, {})
        check("heartbeat no token", r.get("code"), 1004)

        r = call(sock, C2S_LOGOUT, {"token": token})
        check("logout", r.get("code"), 0)

        r = call(sock, C2S_HEARTBEAT, {"token": token})
        check("heartbeat after logout", r.get("code"), 1004)

        # 未注册命令必须回 1001，而不是静默丢弃
        sock.sendall(pack(0x00FF, {}))
        _, body = recv_frame(sock)
        check("unknown cmd", body.get("code"), 1001)
    finally:
        sock.close()

    passed = sum(1 for x in results if x)
    print("\nTotals: %d passed, %d failed" % (passed, len(results) - passed))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
