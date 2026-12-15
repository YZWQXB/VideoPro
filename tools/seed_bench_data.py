#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""为压力测试生成基准数据（可重复执行，只动 bench_ 前缀与压测手机段）

用法（在服务端执行）：
    python3 tools/seed_bench_data.py [--users 10000] [--videos 10000] [--history 100000] [--fav 50000]

设计：
  - 所有视频标题以 bench_ 开头、用户手机号落在 13900001000~13900019999，
    压测结束后可用 --clean 精确删除，不会碰到真实数据；
  - 视频 created_at 铺开三年，保证分页越翻越深的场景可测；
  - hls_url 指向一个已存在的点播流，播放接口压测不需要额外转码。
"""
import argparse
import os
import random
import subprocess
import sys

CONFIG = os.path.expanduser("~/videopro/config.ini")
PHONE_LOW, PHONE_HIGH = "13900001000", "13900019999"
HLS = "/hls/game/66/index.m3u8"


def db_password():
    with open(CONFIG, encoding="utf-8") as f:
        for line in f:
            if line.startswith("password="):
                return line.split("=", 1)[1].strip()
    raise SystemExit("config.ini 里没有 password=")


PW = db_password()


def sql(stmt, quiet=False):
    p = subprocess.run(["mysql", "-N", "-u", "vp", "-p" + PW, "videopro"],
                       input=stmt, text=True, capture_output=True)
    if p.returncode:
        print("FAIL:", p.stderr.strip()[-400:])
        print("STMT:", stmt[:600])
        sys.exit(1)
    if not quiet:
        return p.stdout.strip()
    return ""


def clean():
    sql("DELETE FROM watch_history WHERE vid IN (SELECT id FROM video WHERE title LIKE 'bench\\_%');")
    sql("DELETE FROM favorite WHERE vid IN (SELECT id FROM video WHERE title LIKE 'bench\\_%');")
    sql("DELETE FROM video WHERE title LIKE 'bench\\_%';")
    sql("DELETE FROM user WHERE phone BETWEEN '%s' AND '%s';" % (PHONE_LOW, PHONE_HIGH))
    print("[clean] bench_ 数据已清除")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--users", type=int, default=10000)
    ap.add_argument("--videos", type=int, default=10000)
    ap.add_argument("--history", type=int, default=100000)
    ap.add_argument("--fav", type=int, default=50000)
    ap.add_argument("--batch", type=int, default=500)
    ap.add_argument("--clean", action="store_true")
    args = ap.parse_args()

    if args.clean:
        clean()
        return

    random.seed(20261214)
    clean()

    # 1) 用户：密码哈希填占位（压测只用固定账号登录，不需要这些用户能登录）
    for s in range(0, args.users, args.batch):
        rows = []
        for i in range(s, min(s + args.batch, args.users)):
            phone = "139%08d" % (1000 + i)
            rows.append("('%s','%s','%s','bench_%d','',NOW())"
                        % (phone, "0" * 64, "0" * 32, i))
        sql("INSERT INTO user(phone,pwd_hash,pwd_salt,nick,avatar,created_at) VALUES "
            + ",".join(rows) + ";", quiet=True)
    print("[seed] users:", args.users)

    uid_min, uid_max = map(int, sql(
        "SELECT MIN(id), MAX(id) FROM user WHERE phone BETWEEN '%s' AND '%s';"
        % (PHONE_LOW, PHONE_HIGH)).split("\t"))

    # 2) 视频
    for s in range(0, args.videos, args.batch):
        rows = []
        for i in range(s, min(s + args.batch, args.videos)):
            rows.append("(%d,'bench_video_%d','/cover/25.jpg','%s',%d,'%s',1,%d,"
                        "DATE_SUB(NOW(), INTERVAL %d MINUTE))"
                        % (random.randint(uid_min, uid_max), i,
                           random.choice(["animation", "game"]),
                           random.randint(60, 600), HLS,
                           random.randint(0, 5000), random.randint(0, 3 * 365 * 24 * 60)))
        sql("INSERT INTO video(uid,title,cover,category,duration,hls_url,status,views,created_at) "
            "VALUES " + ",".join(rows) + ";", quiet=True)
    print("[seed] videos:", args.videos)

    vid_min, vid_max = map(int, sql(
        "SELECT MIN(id), MAX(id) FROM video WHERE title LIKE 'bench\\_%';").split("\t"))

    # 观看历史：uid+vid 组合去重，按批插入
    seen, rows, done = set(), [], 0
    while done < args.history:
        u, v = random.randint(uid_min, uid_max), random.randint(vid_min, vid_max)
        if (u, v) in seen:
            continue
        seen.add((u, v))
        rows.append("(%d,%d,0,DATE_SUB(NOW(), INTERVAL %d MINUTE))"
                    % (u, v, random.randint(0, 720 * 60)))
        if len(rows) >= args.batch:
            sql("INSERT IGNORE INTO watch_history(uid,vid,position,updated_at) VALUES "
                + ",".join(rows) + ";", quiet=True)
            done += len(rows)
            rows = []
    if rows:
        sql("INSERT IGNORE INTO watch_history(uid,vid,position,updated_at) VALUES "
            + ",".join(rows) + ";", quiet=True)
    print("[seed] history:", args.history)

    # 收藏
    seen, rows, done = set(), [], 0
    while done < args.fav:
        u, v = random.randint(uid_min, uid_max), random.randint(vid_min, vid_max)
        if (u, v) in seen:
            continue
        seen.add((u, v))
        rows.append("(%d,%d,NOW())" % (u, v))
        if len(rows) >= args.batch:
            sql("INSERT IGNORE INTO favorite(uid,vid,created_at) VALUES "
                + ",".join(rows) + ";", quiet=True)
            done += len(rows)
            rows = []
    if rows:
        sql("INSERT IGNORE INTO favorite(uid,vid,created_at) VALUES " + ",".join(rows) + ";",
            quiet=True)
    print("[seed] favorites:", args.fav)

    sql("ANALYZE TABLE user, video, watch_history, favorite;", quiet=True)
    print(sql('SELECT "user",COUNT(*) FROM user UNION ALL SELECT "video",COUNT(*) FROM video '
              'UNION ALL SELECT "history",COUNT(*) FROM watch_history '
              'UNION ALL SELECT "fav",COUNT(*) FROM favorite;'))


if __name__ == "__main__":
    main()
