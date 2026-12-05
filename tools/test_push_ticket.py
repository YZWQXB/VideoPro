#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""一次性推流凭证（push ticket）集成测试

覆盖：
  1) 登录响应带 pushToken / pushStream / pushExpireAt / pushUrl，且流名是一次性随机串
  2) C2S_PUSH_TICKET 能单独换新凭证（不重新登录）
  3) on_publish 回调：合法放行、未知流名拒绝、过期拒绝、重复使用拒绝、token 不匹配拒绝

用法（在服务器本机跑）：
    python3 tools/test_push_ticket.py
"""
import hashlib
import json
import socket
import struct
import sys
import time
import urllib.error
import urllib.request

HOST = "127.0.0.1"
PORT = 9000
AUTH_HTTP = "http://127.0.0.1:8081"

C2S_LOGIN = 0x0002
C2S_PUSH_TICKET = 0x0005

PHONE = "13900000001"
PASSWORD = "123456"


def auth_key():
    return hashlib.sha256(("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()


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
    return json.loads(recv_exact(sock, ln - 2).decode() or "{}")


def login():
    s = socket.create_connection((HOST, PORT), timeout=10)
    r = call(s, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key()})
    assert r.get("code") == 0, "登录失败: %s" % r
    return s, r


def publish(name, token, app="live"):
    """模拟 nginx-rtmp 的 on_publish 回调。

    流名约定为 "<stream>__<token>"：本机 nginx-rtmp 不转发客户端 args，
    所以 token 嵌在流名里传过来。
    """
    full = name if token is None else "%s__%s" % (name, token)
    url = "%s/publish?app=%s&name=%s&addr=127.0.0.1" % (AUTH_HTTP, app, full)
    try:
        with urllib.request.urlopen(url, timeout=5) as resp:
            return resp.status
    except urllib.error.HTTPError as exc:
        return exc.code


# ---------------------------------------------------------------- 用例

def test_login_issues_ticket():
    s, r = login()
    s.close()
    for key in ("pushToken", "pushStream", "pushExpireAt", "pushUrl"):
        assert r.get(key), "登录响应缺少 %s，实际 keys=%s" % (key, list(r.keys()))

    stream = r["pushStream"]
    assert stream.startswith("u"), "流名应以 u 开头: %r" % stream
    assert stream != "u1_videopro-live-2026", "流名不能还是固定字符串"
    assert len(stream) > 10, "流名应带随机段，太短: %r" % stream
    # 推流入口可配置：rtmp/pushTls=1 走 RTMPS(1936)，默认 RTMP(1935)。
    # 这里只校验地址形态与 token，具体协议由服务端配置决定。
    assert r["pushUrl"].startswith(("rtmp://", "rtmps://")), \
        "推流地址协议异常: %r" % r["pushUrl"]
    assert "__" in r["pushUrl"], "推流地址应内嵌 token: %r" % r["pushUrl"]
    assert stream in r["pushUrl"], "pushUrl 必须包含 pushStream"
    assert r["pushToken"] in r["pushUrl"], "pushUrl 必须带 token"
    assert "?" not in r["pushUrl"], "token 应嵌在流名里，而不是 query"

    # 同一次登录再登一次，必须换一张新凭证（一次性）
    s2, r2 = login()
    s2.close()
    assert r2["pushStream"] != stream, "两次登录拿到了同一个流名，不是一次性凭证"
    print("✓ 登录下发一次性凭证: %s" % stream)


def test_refresh_ticket():
    s, r1 = login()
    try:
        r2 = call(s, C2S_PUSH_TICKET, {"token": r1["token"]})
        assert r2.get("code") == 0, "刷新凭证失败: %s" % r2
        assert r2.get("pushStream") and r2["pushStream"] != r1["pushStream"], \
            "刷新后流名应变化"
        print("✓ C2S_PUSH_TICKET 换到新凭证: %s" % r2["pushStream"])
    finally:
        s.close()


def test_on_publish_accepts_valid():
    s, r = login()
    s.close()
    assert publish(r["pushStream"], r["pushToken"]) == 200, "合法推流被拒"
    print("✓ 合法推流放行（200）")


def test_on_publish_rejects_unknown_stream():
    code = publish("u1_deadbeefdeadbeef", "whatever")
    assert code == 403, "未知流名应 403，实际 %s" % code
    print("✓ 未知流名被拒（403）")


def test_on_publish_rejects_wrong_token():
    s, r = login()
    s.close()
    code = publish(r["pushStream"], "0" * 32)
    assert code == 403, "token 不匹配应 403，实际 %s" % code
    print("✓ token 与流名不匹配被拒（403）")


def test_on_publish_rejects_second_publisher():
    """同一流名已有推流在进行时，第二路必须被拒（防止抢占）"""
    s, r = login()
    s.close()
    assert publish(r["pushStream"], r["pushToken"]) == 200, "首路应放行"
    try:
        code = publish(r["pushStream"], r["pushToken"])
        assert code == 403, "第二路推流应 403，实际 %s" % code
        print("✓ 同流名第二路被拒（403）")
    finally:
        urllib.request.urlopen(
            "%s/unpublish?name=%s__%s&app=live&addr=127.0.0.1"
            % (AUTH_HTTP, r["pushStream"], r["pushToken"]), timeout=5)


def test_grace_reconnect_allowed():
    """断流后在宽限期内用同一张票重连，应当放行（否则直播无法恢复）"""
    s, r = login()
    s.close()
    assert publish(r["pushStream"], r["pushToken"]) == 200
    # 模拟推流中断：nginx 会发 unpublish
    urllib.request.urlopen(
        "%s/unpublish?name=%s__%s&app=live&addr=127.0.0.1"
        % (AUTH_HTTP, r["pushStream"], r["pushToken"]), timeout=5)
    # 立刻重连（宽限期 5 分钟内）
    code = publish(r["pushStream"], r["pushToken"])
    assert code == 200, "宽限期内重连应放行，实际 %s" % code
    print("✓ 宽限期内重连放行（200）")


def test_grace_expired_rejected():
    """超过宽限期（把 last_publish_at 改到 6 分钟前）就要拒绝"""
    s, r = login()
    s.close()
    assert publish(r["pushStream"], r["pushToken"]) == 200
    urllib.request.urlopen(
        "%s/unpublish?name=%s__%s&app=live&addr=127.0.0.1"
        % (AUTH_HTTP, r["pushStream"], r["pushToken"]), timeout=5)
    _mysql("UPDATE push_ticket SET last_publish_at = NOW() - INTERVAL 6 MINUTE "
           "WHERE stream_name='%s'" % r["pushStream"])
    code = publish(r["pushStream"], r["pushToken"])
    assert code == 403, "超出宽限期应 403，实际 %s" % code
    print("✓ 超出宽限期被拒（403）")


def test_on_publish_rejects_reuse():
    s, r = login()
    s.close()
    assert publish(r["pushStream"], r["pushToken"]) == 200, "首次推流应放行"
    code = publish(r["pushStream"], r["pushToken"])
    assert code == 403, "重复使用同一凭证应 403，实际 %s" % code
    print("✓ 重复使用被拒（403）")


def _mysql(sql):
    """直接用 mysql 客户端执行 SQL（读 config.ini 里的业务账号）"""
    import subprocess
    with open("/home/xiaobai/videopro/config.ini") as f:
        pw = [l.split("=", 1)[1].strip() for l in f if l.startswith("password=")][0]
    subprocess.run(["mysql", "-u", "vp", "-p" + pw, "videopro", "-e", sql],
                   check=True, capture_output=True)


def test_on_publish_rejects_expired():
    """把 expire_at 改到过去，模拟凭证过期"""
    s, r = login()
    s.close()
    _mysql("UPDATE push_ticket SET expire_at = NOW() - INTERVAL 1 MINUTE "
           "WHERE stream_name='%s'" % r["pushStream"])
    code = publish(r["pushStream"], r["pushToken"])
    assert code == 403, "过期凭证应 403，实际 %s" % code
    print("✓ 过期凭证被拒（403）")


if __name__ == "__main__":
    failed = 0
    cases = [test_login_issues_ticket, test_refresh_ticket, test_on_publish_accepts_valid,
             test_on_publish_rejects_unknown_stream, test_on_publish_rejects_wrong_token,
             test_on_publish_rejects_second_publisher, test_grace_reconnect_allowed,
             test_grace_expired_rejected, test_on_publish_rejects_expired]
    for fn in cases:
        try:
            print("\n== %s ==" % fn.__name__)
            fn()
        except Exception as exc:
            failed += 1
            print("✗ %s: %s" % (fn.__name__, exc))
    print("\n结果：%d 个用例失败" % failed)
    sys.exit(1 if failed else 0)
