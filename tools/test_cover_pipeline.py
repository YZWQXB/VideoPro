#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""封面链路验收测试（红→绿）

接缝（全部是公开接口，不碰服务端内部）：
  1. 上传：C2S_UPLOAD_INIT → C2S_UPLOAD_CHUNK × N → C2S_UPLOAD_FINISH
  2. 详情：C2S_VIDEO_DETAIL 返回的 cover 字段
  3. HTTP：GET /cover/<vid>.jpg 应返回 >1KB 的 JPEG

用例：上传一个新视频，等转码完成，断言封面自动生成且可访问。
已知缺陷（本测试要抓的）：转码后自动抽封面基本不生效。
"""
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
# 连续上传几个：单个偶尔能成功，批量才暴露"转码回调里抽帧"的稳定性问题
REPEAT = int(sys.argv[4]) if len(sys.argv) > 4 else 3

PHONE = "13900000001"
PASSWORD = "123456"
CHUNK = 512 * 1024

C2S_LOGIN = 0x0002
C2S_VIDEO_DETAIL = 0x0011
C2S_VIDEO_DELETE = 0x0044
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


def fetch_cover(url):
    """返回 (http_code, 字节数, 是否 JPEG)"""
    if not url:
        return 0, 0, False
    try:
        with urllib.request.urlopen(url, timeout=8) as resp:
            data = resp.read()
            return resp.status, len(data), data[:2] == b"\xff\xd8"
    except Exception as exc:      # noqa: BLE001
        return str(exc), 0, False


def upload(sock, token, path, title, category):
    size = os.path.getsize(path)
    init = call(sock, C2S_UPLOAD_INIT, {
        "token": token, "file": os.path.basename(path), "size": size,
        "chunkSize": CHUNK, "title": title, "category": category})
    if init.get("code") != 0:
        raise RuntimeError("INIT 失败: %s" % init)
    upload_id = init["uploadId"]

    with open(path, "rb") as fh:
        for i in range(init["chunkTotal"]):
            data = fh.read(CHUNK)
            sock.sendall(pack_raw(C2S_UPLOAD_CHUNK,
                                  {"uploadId": upload_id, "index": i, "size": len(data)}, data))
            recv_frame(sock)

    fin = call(sock, C2S_UPLOAD_FINISH, {"token": token, "uploadId": upload_id})
    if fin.get("code") != 0:
        raise RuntimeError("FINISH 失败: %s" % fin)
    return int(fin["vid"])


def wait_playable(sock, vid, timeout=30):
    deadline = time.time() + timeout
    while time.time() < deadline:
        item = call(sock, C2S_VIDEO_DETAIL, {"vid": vid})
        item = item.get("item", item)
        if item.get("hlsUrl"):
            return item
        time.sleep(0.7)
    return None


def main():
    failures = []

    def check(name, ok, detail=""):
        print("[%s] %-32s %s" % ("PASS" if ok else "FAIL", name, detail))
        if not ok:
            failures.append(name)

    if not os.path.exists(FILE):
        print("找不到测试文件:", FILE)
        return 2

    sock = socket.create_connection((HOST, PORT), timeout=10)
    token = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": hashlib.sha256(
        ("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()}).get("token", "")

    # 连续上传 REPEAT 个，模拟"批量导入素材"的真实场景
    batch = []
    for i in range(REPEAT):
        title = "封面链路验收-%d-%d" % (int(time.time()), i)
        vid = upload(sock, token, FILE, title, "knowledge")
        print("上传完成 vid=%s，等待转码…" % vid)
        item = wait_playable(sock, vid)
        batch.append((vid, item))

    missing = 0
    for vid, item in batch:
        if item is None:
            check("vid=%s 转码完成" % vid, False, "超时")
            missing += 1
            continue
        check("vid=%s 详情含 cover" % vid, bool(item.get("cover")), item.get("cover") or "(空)")
        code, size, is_jpeg = fetch_cover(item.get("cover", ""))
        ok = code == 200 and size > 1024 and is_jpeg
        check("vid=%s 封面是有效 JPEG" % vid, ok, "http=%s size=%s" % (code, size))
        if not ok:
            missing += 1

    check("批量 %d 个全部自动生成封面" % REPEAT, missing == 0, "失败 %d 个" % missing)

    # 清掉测试视频，避免污染样本库
    for vid, _ in batch:
        call(sock, C2S_VIDEO_DELETE, {"token": token, "vid": vid})
    sock.close()

    print("\n结果: %d 项失败" % len(failures))
    return 0 if not failures else 1


if __name__ == "__main__":
    sys.exit(main())
