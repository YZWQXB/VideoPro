#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""转码失败任务的可见性测试（红→绿）

背景：源文件损坏时 ffmpeg 转码失败，记录 status=2。原先列表只返回 status=1，
      这类任务在后台完全看不见，用户只会觉得"传了没反应"。

接缝（公开接口）：
  1. 上传损坏文件 → 详情 status 应为 2
  2. 列表带 status=2 → 应能查到这个任务（当前返回 0，红）
  3. 重试命令 C2S_VIDEO_RETRY(0x0045) → 应返回 code=0（当前 unknown cmd，红）
  4. 删除清理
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
FILE = sys.argv[3] if len(sys.argv) > 3 else "E:/MediaPro/tmp/tv/sintel_10s_2MB.mp4"

PHONE = "13900000001"
PASSWORD = "123456"
CHUNK = 512 * 1024

C2S_LOGIN = 0x0002
C2S_VIDEO_LIST = 0x0010
C2S_VIDEO_DETAIL = 0x0011
C2S_VIDEO_DELETE = 0x0044
C2S_VIDEO_RETRY = 0x0045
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


def upload(sock, token, path, title, category):
    size = os.path.getsize(path)
    init = call(sock, C2S_UPLOAD_INIT, {
        "token": token, "file": os.path.basename(path), "size": size,
        "chunkSize": CHUNK, "title": title, "category": category})
    if init.get("code") != 0:
        raise RuntimeError("INIT 失败: %s" % init)
    with open(path, "rb") as fh:
        for i in range(init["chunkTotal"]):
            data = fh.read(CHUNK)
            sock.sendall(pack_raw(C2S_UPLOAD_CHUNK,
                                  {"uploadId": init["uploadId"], "index": i, "size": len(data)}, data))
            recv_frame(sock)
    fin = call(sock, C2S_UPLOAD_FINISH, {"token": token, "uploadId": init["uploadId"]})
    if fin.get("code") != 0:
        raise RuntimeError("FINISH 失败: %s" % fin)
    return int(fin["vid"])


def main():
    if not os.path.exists(FILE):
        print("找不到损坏样本:", FILE)
        return 2

    failures = []

    def check(name, ok, detail=""):
        print("[%s] %-34s %s" % ("PASS" if ok else "FAIL", name, detail))
        if not ok:
            failures.append(name)

    sock = socket.create_connection((HOST, PORT), timeout=10)
    token = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": hashlib.sha256(
        ("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()}).get("token", "")

    vid = upload(sock, token, FILE, "失败任务测试-%d" % int(time.time()), "knowledge")
    print("上传完成 vid=%s（源文件残缺，预期转码失败）" % vid)

    # 等它进入失败态
    status = None
    for _ in range(30):
        time.sleep(0.8)
        d = call(sock, C2S_VIDEO_DETAIL, {"vid": vid})
        d = d.get("item", d)
        status = d.get("status")
        if status == 2:
            break

    check("详情能读到 status=2", status == 2, "status=%s" % status)

    r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "status": 2})
    items = r.get("items", [])
    ids = [i.get("id") for i in items]
    check("列表可按 status=2 查询", vid in ids, "命中 %d 条，含本任务=%s" % (len(items), vid in ids))

    r = call(sock, C2S_VIDEO_RETRY, {"token": token, "vid": vid})
    check("重试接口可用", r.get("code") == 0, "code=%s msg=%s" % (r.get("code"), r.get("message", "")))

    call(sock, C2S_VIDEO_DELETE, {"token": token, "vid": vid})
    d = call(sock, C2S_VIDEO_DETAIL, {"vid": vid})
    check("清理后查不到", d.get("code") == 1006, "code=%s" % d.get("code"))

    sock.close()
    print("\n结果: %d 项失败" % len(failures))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
