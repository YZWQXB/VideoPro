#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""上传链路端到端测试：登录 → INIT → 逐片 CHUNK → FINISH → 等转码 → 校验 HLS"""
import hashlib
import json
import os
import socket
import struct
import sys
import time
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000
FILE = sys.argv[3] if len(sys.argv) > 3 else "upload_sample.mp4"
CATEGORY = sys.argv[4] if len(sys.argv) > 4 else "knowledge"

C2S_LOGIN = 0x0002
C2S_VIDEO_LIST = 0x0010
C2S_UPLOAD_INIT = 0x0040
C2S_UPLOAD_CHUNK = 0x0041
C2S_UPLOAD_FINISH = 0x0042

PHONE = "13900000001"
PASSWORD = "123456"
CHUNK = 65536          # 故意用小分片，保证能测到多片逻辑
TITLE = "上传链路测试"


def auth_key(p, pw):
    return hashlib.sha256(("%s:%s" % (p, pw)).encode()).hexdigest()


def pack(cmd, body_bytes):
    return struct.pack(">IH", len(body_bytes) + 2, cmd) + body_bytes


def pack_json(cmd, obj):
    return pack(cmd, json.dumps(obj, ensure_ascii=False).encode())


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
    sock.sendall(pack_json(cmd, obj))
    return recv_frame(sock)[1]


def main():
    data = open(FILE, "rb").read()
    size = len(data)
    print("文件 %s, %d 字节, 分片 %d" % (FILE, size, CHUNK))

    sock = socket.create_connection((HOST, PORT), timeout=15)
    try:
        login = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PHONE, PASSWORD)})
        assert login.get("code") == 0, login
        token = login["token"]
        print("[PASS] 登录 token=%s..." % token[:8])

        init = call(sock, C2S_UPLOAD_INIT, {
            "token": token, "file": os.path.basename(FILE), "size": size,
            "chunkSize": CHUNK, "title": TITLE, "category": CATEGORY})
        assert init.get("code") == 0, init
        upload_id = init["uploadId"]
        total = init["chunkTotal"]
        done = init.get("chunkDone", 0)
        print("[PASS] INIT uploadId=%s 分片数=%d 已完成=%d" % (upload_id[:8], total, done))

        # 跳过已完成的分片，天然支持断点续传
        for index in range(done, total):
            piece = data[index * CHUNK:(index + 1) * CHUNK]
            head = json.dumps({"uploadId": upload_id, "index": index,
                               "size": len(piece)}).encode()
            sock.sendall(pack(C2S_UPLOAD_CHUNK, head + b"\n" + piece))
            resp = recv_frame(sock)[1]
            assert resp.get("code") == 0, resp
            assert resp.get("chunkDone") == index + 1, resp
        print("[PASS] CHUNK 全部 %d 片发送完成" % total)

        finish = call(sock, C2S_UPLOAD_FINISH, {"token": token, "uploadId": upload_id})
        assert finish.get("code") == 0, finish
        vid = finish["vid"]
        print("[PASS] FINISH vid=%d" % vid)

        # 转码是异步的，轮询列表等它出现（status 变 1 才会返回）
        base = "http://%s" % HOST
        hls_url = None
        for _ in range(20):
            time.sleep(1.0)
            r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50})
            for item in r.get("items", []):
                if int(item.get("id", 0)) == int(vid):
                    hls_url = item.get("hlsUrl")
                    print("[PASS] 转码完成，已出现在列表: %s (%ds)" % (item.get("title"), item.get("duration", 0)))
                    break
            if hls_url:
                break

        if not hls_url:
            print("[FAIL] 20 秒内没有等到转码结果")
            return 1

        code = urllib.request.urlopen(hls_url, timeout=5).getcode()
        print("[%s] HLS 可访问 %s -> %d" % ("PASS" if code == 200 else "FAIL", hls_url, code))
        if code != 200:
            return 1

    finally:
        sock.close()

    print("\n上传链路端到端通过")
    return 0


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    sys.exit(main())
