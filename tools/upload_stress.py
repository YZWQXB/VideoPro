#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
上传期间事件循环是否被阻塞：一边上传 256MB（256 片 × 1MiB），
一边用另一条连接不停发点播列表请求，分别统计「分片阶段」「合并阶段」的列表延迟。
"""
import hashlib, json, os, socket, struct, subprocess, sys, threading, time

HOST = "127.0.0.1"; PORT = 9000; PHONE = "13900000001"; PASSWORD = "123456"
CHUNK = 1024 * 1024
SIZE = 256 * 1024 * 1024
C2S_LOGIN = 0x0002; C2S_VIDEO_LIST = 0x0010
C2S_UPLOAD_INIT = 0x0040; C2S_UPLOAD_CHUNK = 0x0041; C2S_UPLOAD_FINISH = 0x0042
C2S_VIDEO_DELETE = 0x0044
PW = [None]

def read_pw():
    if not PW[0]:
        for line in open(os.path.expanduser("~/videopro/config.ini"), encoding="utf-8"):
            if line.startswith("password="):
                PW[0] = line.split("=", 1)[1].strip()
    return PW[0]

def pack(cmd, obj):
    b = json.dumps(obj).encode(); return struct.pack(">IH", len(b) + 2, cmd) + b

def rx(s, n):
    buf = b""
    while len(buf) < n:
        c = s.recv(n - len(buf))
        if not c: raise RuntimeError("closed")
        buf += c
    return buf

def call(s, cmd, obj):
    s.sendall(pack(cmd, obj))
    ln, _ = struct.unpack(">IH", rx(s, 6)); b = rx(s, ln - 2) if ln > 2 else b"{}"
    return json.loads(b.decode() or "{}")

def send_chunk(s, uid, idx, payload):
    head = json.dumps({"uploadId": uid, "index": idx, "size": len(payload)}).encode()
    body = head + b"\n" + payload
    s.sendall(struct.pack(">IH", len(body) + 2, C2S_UPLOAD_CHUNK) + body)
    ln, _ = struct.unpack(">IH", rx(s, 6)); b = rx(s, ln - 2) if ln > 2 else b"{}"
    return json.loads(b.decode() or "{}")

def sql(q):
    p = subprocess.run(["mysql", "-N", "-u", "vp", "-p" + read_pw(), "videopro"], input=q, text=True, capture_output=True)
    return p.stdout.strip()

def main():
    read_pw()
    tmp = "/tmp/big_upload.bin"
    if not os.path.exists(tmp) or os.path.getsize(tmp) != SIZE:
        with open(tmp, "wb") as f:
            block = b"\x5a" * (1024 * 1024)
            for _ in range(SIZE // CHUNK): f.write(block)
    s = socket.create_connection((HOST, PORT), timeout=15)
    key = hashlib.sha256(("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": key})
    assert r.get("code") == 0, r
    token = r["token"]
    name = "stress_%d.bin.mp4" % int(time.time())
    rid = call(s, C2S_UPLOAD_INIT, {"token": token, "file": name, "size": SIZE,
                                    "chunkSize": CHUNK, "title": "stress", "category": "game"})
    assert rid.get("code") == 0, rid
    uid = rid["uploadId"]; total = rid["chunkTotal"]
    print("uploadId=%s chunks=%d" % (uid[:8], total))

    stop = threading.Event()
    probe = {"chunk": [], "merge": [], "after": []}
    phase = ["chunk"]

    def prober():
        ps = socket.create_connection((HOST, PORT), timeout=5)
        while not stop.is_set():
            t = time.perf_counter()
            try:
                rr = call(ps, C2S_VIDEO_LIST, {"token": token, "page": 1, "size": 12})
                ok = rr.get("code") == 0
            except Exception:
                ok = False
            dt = (time.perf_counter() - t) * 1000.0
            if ok:
                probe[phase[0]].append(dt)
            time.sleep(0.01)
        ps.close()

    th = threading.Thread(target=prober, daemon=True); th.start()
    t0 = time.perf_counter()
    with open(tmp, "rb") as f:
        for i in range(total):
            piece = f.read(CHUNK)
            rep = send_chunk(s, uid, i, piece)
            if rep.get("code") != 0:
                print("chunk %d failed: %r" % (i, rep)); return 1
    chunk_s = time.perf_counter() - t0
    print("分片阶段耗时 %.2fs（%.0f MiB/s）" % (chunk_s, SIZE / CHUNK / chunk_s))

    phase[0] = "merge"
    t1 = time.perf_counter()
    rf = call(s, C2S_UPLOAD_FINISH, {"token": token, "uploadId": uid, "precise": False})
    merge_ms = (time.perf_counter() - t1) * 1000.0
    if rf.get("code") != 0:
        print("finish failed: %r" % rf); return 1
    vid = int(rf["vid"])
    time.sleep(0.15)
    phase[0] = "after"
    time.sleep(0.15)
    stop.set(); th.join(timeout=2)

    def stat(arr):
        if not arr: return "n=0"
        a = sorted(arr)
        return "n=%-4d p50=%.1fms p95=%.1fms max=%.1fms" % (
            len(a), a[len(a)//2], a[int(len(a)*0.95)], a[-1])
    print("FINISH 合并 %dMB 耗时 %.0fms" % (SIZE // (1024*1024), merge_ms))
    print("列表延迟·分片阶段: %s" % stat(probe["chunk"]))
    print("列表延迟·合并阶段: %s" % stat(probe["merge"]))
    print("列表延迟·结束后  : %s" % stat(probe["after"]))

    # 清理：删视频（合并不校验视频内容，转码会异步失败；直接删即可）
    rd = call(s, C2S_VIDEO_DELETE, {"token": token, "vid": vid})
    print("cleanup delete code=%s" % rd.get("code"))
    left = sql("SELECT COUNT(*) FROM video WHERE id=%d;" % vid)
    print("video left=%s" % left)
    s.close()
    try:
        os.remove(tmp)
    except OSError:
        pass
    return 0

if __name__ == "__main__":
    sys.exit(main())
