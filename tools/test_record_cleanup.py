#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""录制文件生命周期清理测试

验证 `videopro --cleanup-records`：
  - 超过保留期的文件被删除
  - 未超过的一个都不许动
  - --dry-run 只统计不删除
  - 目录不存在时不报错（首次部署还没录过）

用法（服务器本机）：python3 tools/test_record_cleanup.py
"""
import json
import os
import shutil
import subprocess
import sys
import time

BIN = "/home/xiaobai/videopro/videopro"
TEST_DIR = "/tmp/rec_cleanup_test"


def make_file(name, age_days):
    path = os.path.join(TEST_DIR, name)
    with open(path, "wb") as f:
        f.write(b"x" * 1024)
    ts = time.time() - age_days * 86400
    os.utime(path, (ts, ts))
    return path


def run(args, keep_days="7"):
    env = dict(os.environ)
    env["VP_RECORD_DIR"] = TEST_DIR
    env["VP_RECORD_KEEP_DAYS"] = keep_days
    proc = subprocess.run([BIN] + args, capture_output=True, text=True,
                          timeout=30, env=env)
    return proc


def prepare():
    shutil.rmtree(TEST_DIR, ignore_errors=True)
    os.makedirs(TEST_DIR)
    return {
        "old1": make_file("u1_old.flv", 9),
        "old2": make_file("u2_older.flv", 30),
        "fresh": make_file("u3_fresh.flv", 1),
        "edge": make_file("u4_edge.flv", 6.5),
    }


def test_deletes_only_expired():
    files = prepare()
    proc = run(["--cleanup-records", "--json"])
    assert proc.returncode == 0, "清理命令失败: %s" % proc.stderr[-300:]

    out = json.loads(proc.stdout.strip().splitlines()[-1])
    assert not os.path.exists(files["old1"]), "9 天前的文件应被删除"
    assert not os.path.exists(files["old2"]), "30 天前的文件应被删除"
    assert os.path.exists(files["fresh"]), "1 天前的文件不该删"
    assert os.path.exists(files["edge"]), "6.5 天（未超 7 天）的文件不该删"
    assert out["deleted"] == 2, "应删除 2 个，实际 %s" % out
    assert out["kept"] == 2, "应保留 2 个，实际 %s" % out
    print("✓ 只删过期文件（deleted=%d kept=%d）" % (out["deleted"], out["kept"]))


def test_dry_run_keeps_everything():
    files = prepare()
    proc = run(["--cleanup-records", "--dry-run", "--json"])
    assert proc.returncode == 0, proc.stderr[-300:]
    out = json.loads(proc.stdout.strip().splitlines()[-1])
    assert os.path.exists(files["old1"]), "--dry-run 不许删文件"
    assert out["deleted"] == 0 and out["wouldDelete"] == 2, "dry-run 统计不对: %s" % out
    print("✓ --dry-run 只统计不删除（wouldDelete=%d）" % out["wouldDelete"])


def test_missing_dir_is_ok():
    shutil.rmtree(TEST_DIR, ignore_errors=True)
    proc = run(["--cleanup-records", "--json"])
    assert proc.returncode == 0, "目录不存在时不该失败: %s" % proc.stderr[-200:]
    print("✓ 目录不存在时不报错")


if __name__ == "__main__":
    failed = 0
    for fn in (test_deletes_only_expired, test_dry_run_keeps_everything, test_missing_dir_is_ok):
        try:
            print("\n== %s ==" % fn.__name__)
            fn()
        except Exception as exc:
            failed += 1
            print("✗ %s: %s" % (fn.__name__, exc))
    print("\n结果：%d 个用例失败" % failed)
    sys.exit(1 if failed else 0)
