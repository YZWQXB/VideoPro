#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""上传边界测试：断点续传、跳号、长度不符、未收齐就 FINISH、转码失败"""
import hashlib
import json
import os
import socket
import struct
import sys
import time

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000

C2S_LOGIN = 0x0002
C2S_VIDEO_LIST = 0x0010
C2S_UPLOAD_INIT = 0x0040
C2S_UPLOAD_CHUNK = 0x0041
C2S_UPLOAD_FINISH = 0x0042

PHONE = "13900000001"
PASSWORD = "123456"
CHUNK = 32768

results = []


def check(name, ok, detail=""):
    results.append(ok)
    print("[%s] %-34s %s" % ("PASS" if ok else "FAIL", name, detail))


def auth_key(p, pw):
    return hashlib.sha256(("%s:%s" % (p, pw)).encode()).hexdigest()


def pack(cmd, body):
    return struct.pack(">IH", len(body) + 2, cmd) + body


def pack_json(cmd, obj):
    return pack(cmd, json.dumps(obj, ensure_ascii=False).encode())


def rx(sock, n):
    buf = b""
    while len(buf) < n:
        part = sock.recv(n - len(buf))
        if not part:
            raise RuntimeError("连接被关闭")
        buf += part
    return buf


def recv_frame(sock):
    ln, cmd = struct.unpack(">IH", rx(sock, 6))
    body = rx(sock, ln - 2) if ln > 2 else b"{}"
    return cmd, json.loads(body.decode() or "{}")


def call(sock, cmd, obj):
    sock.sendall(pack_json(cmd, obj))
    return recv_frame(sock)[1]


def connect():
    sock = socket.create_connection((HOST, PORT), timeout=10)
    token = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key(PHONE, PASSWORD)})["token"]
    return sock, token


def send_chunk(sock, upload_id, index, payload):
    head = json.dumps({"uploadId": upload_id, "index": index, "size": len(payload)}).encode()
    sock.sendall(pack(C2S_UPLOAD_CHUNK, head + b"\n" + payload))
    return recv_frame(sock)[1]


def main():
    data = open("upload_sample.mp4", "rb").read()
    total_size = len(data)
    print("样本 %d 字节，分片 %d" % (total_size, CHUNK))

    # ---------- 1. 断点续传 ----------
    sock, token = connect()
    init = call(sock, C2S_UPLOAD_INIT, {
        "token": token, "file": "resume_case.mp4", "size": total_size,
        "chunkSize": CHUNK, "title": "断点续传测试", "category": "rec"})
    upload_id = init["uploadId"]
    total = init["chunkTotal"]

    first = data[:CHUNK]
    r = send_chunk(sock, upload_id, 0, first)
    check("resume: 发第 1 片", r.get("code") == 0 and r.get("chunkDone") == 1, str(r))

    sock.close()   # 模拟客户端崩了
    time.sleep(0.3)

    sock2, token2 = connect()
    init2 = call(sock2, C2S_UPLOAD_INIT, {
        "token": token2, "file": "resume_case.mp4", "size": total_size,
        "chunkSize": CHUNK, "title": "断点续传测试", "category": "rec"})
    check("resume: 重新 INIT 复用任务",
          init2.get("uploadId") == upload_id and init2.get("chunkDone") == 1,
          "id_same=%s done=%s" % (init2.get("uploadId") == upload_id, init2.get("chunkDone")))

    for i in range(init2["chunkDone"], total):
        send_chunk(sock2, upload_id, i, data[i * CHUNK:(i + 1) * CHUNK])
    fin = call(sock2, C2S_UPLOAD_FINISH, {"token": token2, "uploadId": upload_id})
    check("resume: 续传后完成", fin.get("code") == 0, "vid=%s" % fin.get("vid"))
    sock2.close()

    # ---------- 2. 跳号 ----------
    sock, token = connect()
    init = call(sock, C2S_UPLOAD_INIT, {
        "token": token, "file": "skip_case.mp4", "size": total_size,
        "chunkSize": CHUNK, "title": "跳号测试", "category": "rec"})
    r = send_chunk(sock, init["uploadId"], 2, data[:CHUNK])
    check("跳号被拒 (1007)", r.get("code") == 1007, str(r))

    # ---------- 3. 长度不符 ----------
    head = json.dumps({"uploadId": init["uploadId"], "index": 0, "size": 999999}).encode()
    sock.sendall(pack(C2S_UPLOAD_CHUNK, head + b"\n" + data[:CHUNK]))
    r = recv_frame(sock)[1]
    check("长度不符被拒 (1001)", r.get("code") == 1001, str(r))

    # ---------- 4. 未收齐就 FINISH ----------
    r = call(sock, C2S_UPLOAD_FINISH, {"token": token, "uploadId": init["uploadId"]})
    check("未收齐 FINISH 被拒 (1007)", r.get("code") == 1007, str(r))
    sock.close()

    # ---------- 5. 转码失败：文本冒充 mp4 ----------
    fake = b"this is definitely not a video" * 400
    sock, token = connect()
    init = call(sock, C2S_UPLOAD_INIT, {
        "token": token, "file": "broken.mp4", "size": len(fake),
        "chunkSize": CHUNK, "title": "损坏文件测试", "category": "rec"})
    uid = init["uploadId"]
    for i in range(init["chunkTotal"]):
        send_chunk(sock, uid, i, fake[i * CHUNK:(i + 1) * CHUNK])
    fin = call(sock, C2S_UPLOAD_FINISH, {"token": token, "uploadId": uid})
    check("损坏文件仍可入库", fin.get("code") == 0, "vid=%s" % fin.get("vid"))

    broken_vid = int(fin.get("vid", 0))
    time.sleep(4)
    listed = False
    for _ in range(3):
        r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50})
        listed = any(int(i.get("id", 0)) == broken_vid for i in r.get("items", []))
        if listed:
            break
        time.sleep(2)
    check("转码失败的视频不进列表", not listed, "vid=%s" % broken_vid)
    sock.close()

    passed = sum(1 for x in results if x)
    print("\nTotals: %d passed, %d failed" % (passed, len(results) - passed))
    return 0 if passed == len(results) else 1


if __name__ == "__main__":
    sys.stdout.reconfigure(encoding="utf-8")
    os.chdir(os.path.dirname(os.path.abspath(__file__)))
    sys.exit(main())
