#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""批量入库测试素材：登录 → INIT → 分片 → FINISH → 等转码 → 打印结果

用法：
  python seed_samples.py <host> <port> <file> <title> <category>
分类：animation / knowledge / music / game / tech / entertainment
"""
import hashlib
import json
import os
import socket
import struct
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000
FILE = sys.argv[3]
TITLE = sys.argv[4]
CATEGORY = sys.argv[5]

PHONE = "13900000001"
PASSWORD = "123456"
CHUNK = 512 * 1024

C2S_LOGIN = 0x0002
C2S_VIDEO_DETAIL = 0x0011
C2S_UPLOAD_INIT = 0x0040
C2S_UPLOAD_CHUNK = 0x0041
C2S_UPLOAD_FINISH = 0x0042


def pack(cmd, obj):
    body = json.dumps(obj, ensure_ascii=False).encode()
    return struct.pack(">IH", len(body) + 2, cmd) + body


def pack_raw(cmd, head, payload):
    body = json.dumps(head, ensure_ascii=False).encode() + b"\n" + payload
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
    size = os.path.getsize(FILE)
    name = os.path.basename(FILE)
    sock = socket.create_connection((HOST, PORT), timeout=10)

    r = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": hashlib.sha256(
        ("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()})
    if r.get("code") != 0:
        print("登录失败:", r)
        return 1
    token = r["token"]

    r = call(sock, C2S_UPLOAD_INIT, {"token": token, "file": name, "size": size,
                                     "chunkSize": CHUNK, "title": TITLE,
                                     "category": CATEGORY})
    if r.get("code") != 0:
        print("INIT 失败:", r)
        return 1
    upload_id = r["uploadId"]
    total = r["chunkTotal"]

    with open(FILE, "rb") as fh:
        for i in range(total):
            data = fh.read(CHUNK)
            sock.sendall(pack_raw(C2S_UPLOAD_CHUNK,
                                  {"uploadId": upload_id, "index": i, "size": len(data)},
                                  data))
            recv_frame(sock)

    r = call(sock, C2S_UPLOAD_FINISH, {"token": token, "uploadId": upload_id})
    if r.get("code") != 0:
        print("FINISH 失败:", r)
        return 1
    vid = int(r["vid"])

    # 等转码（status 0 → 1）
    for _ in range(40):
        time.sleep(0.7)
        d = call(sock, C2S_VIDEO_DETAIL, {"vid": vid})
        item = d.get("item", d)
        if item.get("id") == vid and item.get("hlsUrl"):
            print("OK vid=%s title=%s category=%s hls=%s" %
                  (vid, item.get("title"), item.get("category"), item.get("hlsUrl")))
            sock.close()
            return 0

    print("超时：vid=%s 仍未转码完成" % vid)
    sock.close()
    return 1


if __name__ == "__main__":
    sys.exit(main())
