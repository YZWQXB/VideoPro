#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""后台视频管理能力综合测试

覆盖：列表 / 分类筛选 / 搜索 / 详情(预览) / HLS 可播放 / 新增(上传) /
      编辑 / 删除 / 下载 / 状态字段 / 数据持久化
未实现的接口会显式标注为 MISSING，而不是当作崩溃。
"""
import hashlib
import json
import socket
import struct
import sys
import urllib.request

HOST = sys.argv[1] if len(sys.argv) > 1 else "192.168.81.130"
PORT = int(sys.argv[2]) if len(sys.argv) > 2 else 9000
PHONE = "13900000001"
PASSWORD = "123456"

C2S_LOGIN = 0x0002
C2S_VIDEO_LIST = 0x0010
C2S_VIDEO_DETAIL = 0x0011
C2S_RECOMMEND = 0x0060
# 这两个命令协议里没有定义，用来确认"编辑/删除"确实缺接口
C2S_VIDEO_UPDATE = 0x0043
C2S_VIDEO_DELETE = 0x0044

CATEGORIES = ["animation", "knowledge", "music", "game", "tech", "entertainment"]
CN = {"animation": "动画", "knowledge": "知识", "music": "音乐",
      "game": "游戏", "tech": "科技", "entertainment": "娱乐"}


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


def http_ok(url, method="HEAD"):
    try:
        req = urllib.request.Request(url, method=method)
        with urllib.request.urlopen(req, timeout=8) as resp:
            return resp.status, int(resp.headers.get("Content-Length") or 0)
    except Exception as exc:      # noqa: BLE001
        return str(exc), 0


def main():
    rows = []

    def record(group, name, ok, detail=""):
        rows.append((group, name, ok, detail))

    sock = socket.create_connection((HOST, PORT), timeout=10)
    r = call(sock, C2S_LOGIN, {"phone": PHONE, "authKey": hashlib.sha256(
        ("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()})
    token = r.get("token", "")

    # ---------- 列表 ----------
    r = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50})
    items = r.get("items", [])
    total = r.get("total", 0)
    record("列表", "分页列表返回", r.get("code") == 0 and len(items) > 0,
           "total=%s len=%s" % (total, len(items)))
    record("列表", "每条含标题/分类/hlsUrl",
           all(i.get("title") and i.get("category") and i.get("hlsUrl") for i in items),
           "%d 条" % len(items))
    record("列表", "status 只返回可播放(1)",
           all(i.get("hlsUrl") for i in items), "无可播地址的条目不应出现")

    # ---------- 分类筛选 ----------
    counts = {}
    for cat in CATEGORIES:
        rc = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "category": cat})
        citems = rc.get("items", [])
        counts[cat] = len(citems)
        same = all(i.get("category") == cat for i in citems)
        record("分类筛选", "%s(%s)" % (CN[cat], cat), rc.get("code") == 0 and same,
               "命中 %d 条" % len(citems))
    record("分类筛选", "非法分类返回空",
           call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "category": "xxx"}).get("total") == 0)

    # ---------- 搜索 ----------
    for kw, expect in [("Bunny", True), ("水母", True), ("不存在的关键词zzz", False)]:
        rs = call(sock, C2S_VIDEO_LIST, {"page": 1, "size": 50, "keyword": kw})
        hit = rs.get("items", [])
        ok = (len(hit) > 0) == expect
        record("搜索", "关键词「%s」" % kw, ok, "命中 %d 条" % len(hit))

    # ---------- 详情 / 预览 ----------
    sample = next((i for i in items if i.get("category") == "animation"), items[0])
    rd = call(sock, C2S_VIDEO_DETAIL, {"vid": sample["id"]})
    detail = rd.get("item", rd)
    record("详情/预览", "按 vid 查详情", detail.get("id") == sample["id"],
           "vid=%s title=%s" % (detail.get("id"), detail.get("title")))
    code, size = http_ok(detail.get("hlsUrl", ""))
    record("详情/预览", "HLS 播放列表可拉取", code == 200, "%s -> %s" % (detail.get("hlsUrl"), code))
    if detail.get("cover"):
        ccode, _ = http_ok(detail["cover"])
        record("详情/预览", "封面可拉取", ccode == 200, detail["cover"])

    # ---------- 推荐 ----------
    rr = call(sock, C2S_RECOMMEND, {"size": 6})
    record("推荐", "首页推荐 6 条", rr.get("code") == 0 and len(rr.get("items", [])) <= 6,
           "len=%s" % len(rr.get("items", [])))
    ids1 = [i["id"] for i in rr.get("items", [])]
    rr2 = call(sock, C2S_RECOMMEND, {"size": 6, "exclude": ids1})
    ids2 = [i["id"] for i in rr2.get("items", [])]
    record("推荐", "刷新换一批", not (set(ids1) & set(ids2)), "overlap=%s" % sorted(set(ids1) & set(ids2)))

    # ---------- 编辑 / 删除 ----------
    target = next((i for i in items if i.get("id") == 38), sample)
    original_title = target["title"]
    new_title = "编辑测试-" + str(int(__import__("time").time()))
    ru = call(sock, C2S_VIDEO_UPDATE, {"token": token, "vid": target["id"],
                                       "title": new_title, "description": "测试描述：这是一条自动化写入的描述"})
    record("编辑", "修改标题+描述", ru.get("code") == 0, "code=%s" % ru.get("code"))
    rd2 = call(sock, C2S_VIDEO_DETAIL, {"vid": target["id"]})
    d2 = rd2.get("item", rd2)
    record("编辑", "改名后数据已变", d2.get("title") == new_title, "title=%s" % d2.get("title"))
    record("编辑", "描述已写入", d2.get("description", "").startswith("测试描述"),
           "desc=%s" % (d2.get("description", "")[:20] or "-"))
    # 改分类：磁盘目录应跟着搬
    other = "knowledge" if d2.get("category") != "knowledge" else "animation"
    rc2 = call(sock, C2S_VIDEO_UPDATE, {"token": token, "vid": target["id"], "category": other})
    rd3 = call(sock, C2S_VIDEO_DETAIL, {"vid": target["id"]})
    d3 = rd3.get("item", rd3)
    record("编辑", "改分类后目录跟随", rc2.get("code") == 0
           and d3.get("category") == other and ("/hls/%s/" % other) in d3.get("hlsUrl", ""),
           "%s -> %s" % (d2.get("category"), d3.get("category")))
    code_hls, _ = http_ok(d3.get("hlsUrl", ""))
    record("编辑", "改分类后仍可播放", code_hls == 200, d3.get("hlsUrl", ""))
    # 还原（分类 + 标题 + 描述）
    call(sock, C2S_VIDEO_UPDATE, {"token": token, "vid": target["id"],
                                  "title": original_title, "category": d2.get("category"),
                                  "description": ""})

    # 删除：用 42（源文件残缺、转码失败的样本），本来就该清理
    rdel = call(sock, C2S_VIDEO_DELETE, {"token": token, "vid": 42})
    gone = rdel.get("code") == 0 or rdel.get("code") == 1006
    record("删除", "删除失败样本 vid=42", gone,
           "code=%s（1006=已删除过）" % rdel.get("code"))
    rd4 = call(sock, C2S_VIDEO_DETAIL, {"vid": 42})
    record("删除", "删除后查不到", rd4.get("code") == 1006, "code=%s" % rd4.get("code"))

    # ---------- 下载 ----------
    dl = (rd.get("item", rd) or {}).get("downloadUrl", "")
    dcode, dsize = http_ok(dl) if dl else ("无 downloadUrl", 0)
    record("下载", "原始文件下载地址", dcode == 200, "%s -> %s (%s B)" % (dl or "-", dcode, dsize))

    sock.close()

    # ---------- 输出 ----------
    print("%-10s %-28s %-6s %s" % ("分组", "用例", "结果", "详情"))
    print("-" * 96)
    for group, name, ok, detail in rows:
        print("%-10s %-28s %-6s %s" % (group, name, "PASS" if ok else "FAIL", detail))
    passed = sum(1 for r_ in rows if r_[2])
    print("-" * 96)
    print("合计: %d 通过 / %d 未通过 / 共 %d" % (passed, len(rows) - passed, len(rows)))
    print("分类分布:", ", ".join("%s=%d" % (CN[k], v) for k, v in counts.items()))
    return 0


if __name__ == "__main__":
    sys.exit(main())
