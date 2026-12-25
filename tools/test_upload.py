#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
上传链路验证（在服务端机器上跑）：线程池落盘 + 内存计数批量刷库 + 异步合并 + 失效缓存。

流程：
  1) 用 ffmpeg 生成一个 1.2 秒的小 mp4
  2) 登录 -> UPLOAD_INIT -> 发 3 片（线程池写盘）-> 再 INIT 同名同大小（应命中续传且 chunkDone=3）
  3) 重发第 0 片（幂等）-> 发完剩余分片 -> UPLOAD_FINISH（异步合并）
  4) 等转码完成 status=1 -> 列表首页能看到新视频（缓存已失效）
  5) VIDEO_DELETE 清理（库 + 磁盘文件）
"""
import hashlib
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

HOST = os.environ.get("VP_HOST", "127.0.0.1")
PORT = int(os.environ.get("VP_PORT", "9000"))
PHONE = os.environ.get("VP_TEST_PHONE", "13900000001")
PASSWORD = os.environ.get("VP_TEST_PWD", "123456")
CHUNK = 4096          # 故意用小分片，保证 15KB 测试视频也能覆盖多片/续传/批量刷库路径

C2S_LOGIN = 0x0002
C2S_VIDEO_LIST = 0x0010
C2S_UPLOAD_INIT = 0x0040
C2S_UPLOAD_CHUNK = 0x0041
C2S_UPLOAD_FINISH = 0x0042
C2S_VIDEO_DELETE = 0x0044

PW = [None]


def read_pw():
    if PW[0]:
        return PW[0]
    for line in open(os.path.expanduser("~/videopro/config.ini"), encoding="utf-8"):
        if line.startswith("password="):
            PW[0] = line.split("=", 1)[1].strip()
    return PW[0]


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


def send_chunk(sock, upload_id, index, payload):
    head = json.dumps({"uploadId": upload_id, "index": index, "size": len(payload)}).encode()
    body = head + b"\n" + payload
    sock.sendall(struct.pack(">IH", len(body) + 2, C2S_UPLOAD_CHUNK) + body)
    ln, _ = struct.unpack(">IH", recv_exact(sock, 6))
    rb = recv_exact(sock, ln - 2) if ln > 2 else b"{}"
    return json.loads(rb.decode() or "{}")


def mysql_value(sql):
    p = subprocess.run(["mysql", "-N", "-u", "vp", "-p" + read_pw(), "videopro"],
                       input=sql, text=True, capture_output=True)
    return p.stdout.strip()


def make_mp4(path):
    ff = "/usr/local/bin/ffmpeg" if os.path.exists("/usr/local/bin/ffmpeg") else "ffmpeg"
    r = subprocess.run([ff, "-y", "-loglevel", "error", "-f", "lavfi",
                        "-i", "testsrc=size=160x120:rate=10", "-t", "1.2",
                        "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
                        path], capture_output=True, text=True, timeout=60)
    if r.returncode != 0 or not os.path.exists(path) or os.path.getsize(path) == 0:
        raise RuntimeError("ffmpeg 生成测试视频失败: %s" % r.stderr[-200:])
    return os.path.getsize(path)


def main():
    read_pw()
    s = socket.create_connection((HOST, PORT), timeout=10)
    key = hashlib.sha256(("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": key})
    assert r.get("code") == 0, "登录失败: %r" % r
    token = r["token"]

    tmp = tempfile.mktemp(suffix=".mp4")
    size = make_mp4(tmp)
    total = (size + CHUNK - 1) // CHUNK
    name = "upload_async_test_%d.mp4" % int(time.time())
    print("✓ 测试视频 %d 字节（%d 片）" % (size, total))

    rid = call(s, C2S_UPLOAD_INIT, {"token": token, "file": name, "size": size,
                                     "chunkSize": CHUNK, "title": "upload_async_test",
                                     "category": "game"})
    assert rid.get("code") == 0 and rid.get("chunkTotal") == total, rid
    upload_id = rid["uploadId"]

    data = open(tmp, "rb").read()
    first = min(3, total)
    for i in range(first):
        rep = send_chunk(s, upload_id, i, data[i * CHUNK:(i + 1) * CHUNK])
        assert rep.get("code") == 0 and rep.get("chunkDone") == i + 1, (i, rep)
    print("✓ 前 %d 片异步落盘并逐个回包" % first)

    # 续传：同名同大小再次 INIT，应拿到同一个 uploadId 且 chunkDone 已是最新（内存状态）
    r2 = call(s, C2S_UPLOAD_INIT, {"token": token, "file": name, "size": size,
                                    "chunkSize": CHUNK, "title": "upload_async_test",
                                    "category": "game"})
    assert r2.get("code") == 0 and r2.get("uploadId") == upload_id, r2
    assert r2.get("chunkDone") == first, "续传进度不对: %r (期望 %d)" % (r2, first)
    print("✓ 再次 INIT 命中续传，chunkDone=%d（内存计数未等刷库）" % first)

    # 幂等重发：再发第 0 片应直接回成功，不重复计数
    rep = send_chunk(s, upload_id, 0, data[:CHUNK])
    assert rep.get("code") == 0 and rep.get("chunkDone") == first, rep
    print("✓ 重复分片幂等（chunkDone 仍 %d）" % first)

    for i in range(first, total):
        rep = send_chunk(s, upload_id, i, data[i * CHUNK:(i + 1) * CHUNK])
        assert rep.get("code") == 0 and rep.get("chunkDone") == i + 1, (i, rep)
    print("✓ 剩余分片发完")

    t0 = time.perf_counter()
    rf = call(s, C2S_UPLOAD_FINISH, {"token": token, "uploadId": upload_id, "precise": False})
    finish_ms = (time.perf_counter() - t0) * 1000
    assert rf.get("code") == 0 and rf.get("vid", 0) > 0, rf
    vid = int(rf["vid"])
    print("✓ FINISH 异步合并完成，vid=%d（耗时 %.1fms）" % (vid, finish_ms))

    status = -1
    for _ in range(40):
        time.sleep(1)
        v = mysql_value("SELECT status FROM video WHERE id = %d;" % vid)
        if v:
            status = int(v)
            if status == 1:
                break
    assert status == 1, "转码未成功完成，status=%s" % status
    print("✓ 转码完成 status=1")

    # 列表缓存应已失效：首页（size=12，新建视频排最前）能看到这条
    rl = call(s, C2S_VIDEO_LIST, {"token": token, "page": 1, "size": 12})
    assert rl.get("code") == 0, rl
    ids = [int(it["id"]) for it in rl.get("items", [])]
    assert vid in ids, "新视频未出现在首页列表（缓存失效失败?）ids=%s vid=%d" % (ids[:5], vid)
    print("✓ 上传完成后首页列表立即可见（写路径缓存失效生效）")

    rd = call(s, C2S_VIDEO_DELETE, {"token": token, "vid": vid})
    assert rd.get("code") == 0, rd
    left = mysql_value("SELECT COUNT(*) FROM video WHERE id = %d;" % vid)
    assert left == "0", "删除后 video 表仍有记录: %s" % left
    os.remove(tmp)
    print("✓ 测试视频已删除（库/文件清理）")

    s.close()
    print("== upload test 全部通过 ==")


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        print("✗ %s: %s" % (type(e).__name__, e))
        sys.exit(1)
