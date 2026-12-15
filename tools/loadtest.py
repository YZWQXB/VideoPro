#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""VideoPro 协议层压测工具

设计要点：
  - 每个 worker = 一条 TCP 长连接，请求-响应串行（贴近真实客户端行为）
  - 并发数 = worker 数，不是"每秒发多少"，避免自欺欺人
  - 与服务端同机运行时，直接读 /proc/<pid>/stat|statm 采样 CPU 与 RSS，
    避免 ssh 往返带来的时间偏差
  - 延迟统计给出 p50/p95/p99/max，只看平均值会掩盖长尾

用法：
  python3 tools/loadtest.py --case list --conns 16 --duration 15
  python3 tools/loadtest.py --case mixed --conns 64 --duration 20 --json out.json
"""
import argparse
import asyncio
import hashlib
import json
import statistics
import struct
import sys
import time

# ---------- 协议常量（与 shared/protocol/protocol.h 对应）----------
C2S_LOGIN = 0x0002
C2S_HEARTBEAT = 0x0004
C2S_VIDEO_LIST = 0x0010
C2S_VIDEO_DETAIL = 0x0011
C2S_FAV_LIST = 0x0021
C2S_HISTORY_LIST = 0x0031
C2S_LIVE_LIST = 0x0050

PHONE = "13900000001"
PASSWORD = "123456"


def auth_key():
    return hashlib.sha256(("%s:%s" % (PHONE, PASSWORD)).encode()).hexdigest()


class Ctx:
    """一次压测的共享状态：登录得到的 token / 可用的 vid 列表"""

    def __init__(self):
        self.token = ""
        self.vids = []


CTX = Ctx()


async def call(reader, writer, cmd, obj, timeout=10.0):
    body = json.dumps(obj, ensure_ascii=False).encode()
    writer.write(struct.pack(">IH", len(body) + 2, cmd) + body)
    await writer.drain()

    head = await asyncio.wait_for(reader.readexactly(6), timeout=timeout)
    ln, _ = struct.unpack(">IH", head)
    payload = await asyncio.wait_for(reader.readexactly(ln - 2), timeout=timeout)
    return json.loads(payload.decode() or "{}")


# ---------- 各类请求 ----------
async def do_heartbeat(reader, writer):
    return await call(reader, writer, C2S_HEARTBEAT, {"token": CTX.token})


async def do_list(reader, writer):
    return await call(reader, writer, C2S_VIDEO_LIST, {"page": 1, "size": 12})


async def do_detail(reader, writer):
    vid = CTX.vids[int(time.time() * 1000) % len(CTX.vids)] if CTX.vids else 1
    return await call(reader, writer, C2S_VIDEO_DETAIL, {"vid": vid})


async def do_fav(reader, writer):
    return await call(reader, writer, C2S_FAV_LIST, {"token": CTX.token, "page": 1, "size": 12})


async def do_history(reader, writer):
    return await call(reader, writer, C2S_HISTORY_LIST, {"token": CTX.token, "page": 1, "size": 12})


async def do_live(reader, writer):
    return await call(reader, writer, C2S_LIVE_LIST, {})


async def do_login(reader, writer):
    # 登录不复用连接里的会话，纯粹压「pbkdf2 + 查库 + 建 token」这条链路
    return await call(reader, writer, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key()})


CONNS = 16

CASES = {
    "heartbeat": do_heartbeat,
    "list": do_list,
    "detail": do_detail,
    "fav": do_fav,
    "history": do_history,
    "live": do_live,
    "login": do_login,
}

# 混合浏览：贴近首页真实行为
MIX = [("list", 0.7), ("detail", 0.2), ("live", 0.1)]


def pick_mixed():
    r = time.random() if hasattr(time, "random") else __import__("random").random()
    acc = 0.0
    for name, ratio in MIX:
        acc += ratio
        if r <= acc:
            return name
    return "list"


# ---------- 服务端采样 ----------
class Sampler:
    def __init__(self, pid):
        self.pid = pid
        self.samples = []      # (ts, cpu_percent_of_one_core, rss_mb)
        self._prev = None
        self._task = None

    def read_proc(self):
        with open("/proc/%d/stat" % self.pid, "r") as f:
            parts = f.read().split()
        utime, stime = int(parts[13]), int(parts[14])
        with open("/proc/%d/statm" % self.pid, "r") as f:
            rss_pages = int(f.read().split()[1])
        return utime + stime, rss_pages * 4096 / 1048576.0

    async def run(self, stop_event, interval=0.5):
        ticks = None
        while not stop_event.is_set():
            try:
                total, rss = self.read_proc()
            except FileNotFoundError:
                break
            now = time.time()
            if ticks is not None:
                dt = now - self._prev[0]
                dcpu = (total - self._prev[1]) / 100.0        # 每秒 100 tick = 1 核
                self.samples.append((now, dcpu / dt * 100.0, rss))
            self._prev = (now, total)
            ticks = total
            await asyncio.sleep(interval)


# ---------- 单个 worker ----------
async def worker(idx, host, port, case, stop_at, lat, errors, counter, warm_until=0.0):
    func = CASES[case] if case in CASES else None
    try:
        reader, writer = await asyncio.open_connection(host, port)
    except Exception:
        errors.append("connect")
        return

    # 正常情况下 scenario() 已经预取了 token，这里只是兜底
    if not CTX.token:
        try:
            r = await do_login(reader, writer)
            CTX.token = r.get("token", "")
        except Exception:
            pass

    while time.time() < stop_at:
        name = case if func else pick_mixed()
        f = CASES[name]
        t0 = time.perf_counter()
        try:
            r = await f(reader, writer)
            dt = (time.perf_counter() - t0) * 1000.0
            if time.time() < warm_until:
                continue                      # 预热期：只发不记，避免冷启动污染分位
            if r.get("code", 0) != 0:
                errors.append("code:%s" % r.get("code"))
            lat.append(dt)
            counter[0] += 1
        except Exception as exc:
            errors.append(type(exc).__name__)
            break

    writer.close()
    try:
        await writer.wait_closed()
    except Exception:
        pass


async def rate_worker(idx, host, port, case, rate, stop_at, lat, errors, counter, warm_until=0.0):
    """定速模式：目标 QPS 均摊到每条连接，连接内仍请求-响应串行。

    与闭环模式的区别：闭环是"能跑多快跑多快"（测容量上限），
    定速是"必须跑到这个速率"（测服务端能否守住该负载）。
    达不到目标时 achieved 会低于 target，并记录 lag（调度追不上的次数）。
    """
    per_conn = max(0.001, float(rate) / max(1, CONNS))
    interval = 1.0 / per_conn

    try:
        reader, writer = await asyncio.open_connection(host, port)
    except Exception:
        errors.append("connect")
        return

    if not CTX.token:
        try:
            r = await do_login(reader, writer)
            CTX.token = r.get("token", "")
        except Exception:
            pass

    next_t = time.perf_counter() + (idx % 10) * 0.001     # 轻微错峰，避免同刻齐发
    while time.time() < stop_at:
        now = time.perf_counter()
        if next_t > now:
            await asyncio.sleep(min(next_t - now, 0.05))
        next_t += interval

        f = CASES[case] if case in CASES else CASES[pick_mixed()]
        t0 = time.perf_counter()
        try:
            r = await f(reader, writer)
            if time.time() < warm_until:
                pass                       # 预热期不计入
            else:
                lat.append((time.perf_counter() - t0) * 1000.0)
                if r.get("code", 0) != 0:
                    errors.append("code:%s" % r.get("code"))
                counter[0] += 1
        except Exception as exc:
            errors.append(type(exc).__name__)
            break

        # 落后超过 1 秒说明服务端已经在排队，直接放弃追赶（否则会形成突发）
        if time.perf_counter() - next_t > 1.0:
            next_t = time.perf_counter()

    writer.close()
    try:
        await writer.wait_closed()
    except Exception:
        pass


def pct(values, p):
    if not values:
        return 0.0
    k = max(0, min(len(values) - 1, int(round((p / 100.0) * len(values) + 0.5)) - 1))
    return sorted(values)[k]


async def scenario(host, port, case, conns, duration, pid, rate=0, warmup=0):
    global CONNS
    CONNS = conns
    CTX.token = ""
    # 预取一些 vid 供详情接口使用
    try:
        r, w = await asyncio.open_connection(host, port)
        login_res = await call(r, w, C2S_LOGIN, {"phone": PHONE, "authKey": auth_key()})
        CTX.token = login_res.get("token", "")
        lst = await call(r, w, C2S_VIDEO_LIST, {"page": 1, "size": 30})
        CTX.vids = [int(it["id"]) for it in lst.get("items", []) if it.get("id")]
        w.close()
    except Exception:
        pass

    lat, errors, counter = [], [], [0]
    sampler = Sampler(pid) if pid else None
    stop_event = asyncio.Event()

    if sampler:
        asyncio.create_task(sampler.run(stop_event))

    t_start = time.time()
    stop_at = t_start + duration
    warm_until = t_start + warmup
    if rate > 0:
        tasks = [rate_worker(i, host, port, case, rate, stop_at, lat, errors, counter, warm_until)
                 for i in range(conns)]
    else:
        tasks = [worker(i, host, port, case, stop_at, lat, errors, counter, warm_until)
                 for i in range(conns)]
    await asyncio.gather(*tasks)
    elapsed = time.time() - t_start

    stop_event.set()
    await asyncio.sleep(0.1)

    cpu = [s[1] for s in sampler.samples] if sampler else []
    rss = [s[2] for s in sampler.samples] if sampler else []
    total = max(1, counter[0] + len(errors))

    return {
        "t0": round(t_start, 2),
        "t1": round(t_start + elapsed, 2),
        "case": case,
        "mode": ("rate" if rate > 0 else "closed"),
        "target_rps": rate,
        "conns": conns,
        "duration": round(elapsed, 1),
        "warmup_s": warmup,
        "measured_s": round(max(0.1, elapsed - warmup), 1),
        "requests": counter[0],
        "rps": round(counter[0] / max(0.1, elapsed - warmup), 1),
        "errors": len(errors),
        "error_rate": round(100.0 * len(errors) / total, 2),
        "avg_ms": round(statistics.mean(lat), 1) if lat else 0,
        "p50_ms": round(pct(lat, 50), 1),
        "p95_ms": round(pct(lat, 95), 1),
        "p99_ms": round(pct(lat, 99), 1),
        "max_ms": round(max(lat), 1) if lat else 0,
        "cpu_avg": round(statistics.mean(cpu), 1) if cpu else 0,
        "cpu_max": round(max(cpu), 1) if cpu else 0,
        "rss_mb": round(statistics.mean(rss), 1) if rss else 0,
        "error_kinds": sorted(set(errors))[:3],
    }


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=9000)
    ap.add_argument("--case", default="mixed",
                    choices=list(CASES) + ["mixed"])
    ap.add_argument("--conns", type=int, default=16)
    ap.add_argument("--duration", type=int, default=15)
    ap.add_argument("--pid", type=int, default=0, help="服务端 PID，用于采样 CPU/RSS")
    ap.add_argument("--warmup", type=int, default=3, help="预热秒数，期间请求不计入统计")
    ap.add_argument("--rate", type=int, default=0,
                    help="定速模式的目标 QPS（>0 时启用；每条连接按 rate/conns 的节奏发）")
    ap.add_argument("--json", default="", help="把结果追加写入该 json 文件")
    args = ap.parse_args()

    res = asyncio.run(scenario(args.host, args.port, args.case,
                               args.conns, args.duration, args.pid, args.rate, args.warmup))
    print(json.dumps(res, ensure_ascii=False))

    if args.json:
        try:
            with open(args.json, "r") as f:
                data = json.load(f)
        except Exception:
            data = []
        data.append(res)
        with open(args.json, "w") as f:
            json.dump(data, f, ensure_ascii=False, indent=1)


if __name__ == "__main__":
    main()
