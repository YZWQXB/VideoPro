"""向指定窗口发送按键（纯 ctypes，不编译代码）

用法：
  python tools/winctl.py focus "Qt Creator"
  python tools/winctl.py keys --title "Qt Creator" ctrl+r
  python tools/winctl.py list
"""
import ctypes
import sys
import time
from ctypes import wintypes

# 让进程按物理像素工作：否则高 DPI 下 GetWindowRect/SetCursorPos 与截图坐标对不上
try:
    ctypes.windll.shcore.SetProcessDpiAwareness(2)   # PER_MONITOR_AWARE
except Exception:
    try:
        ctypes.windll.user32.SetProcessDPIAware()
    except Exception:
        pass

user32 = ctypes.windll.user32

EnumWindowsProc = ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)

VK = {
    "ctrl": 0x11, "alt": 0x12, "shift": 0x10,
    "r": 0x52, "f4": 0x73, "f5": 0x74, "enter": 0x0D, "esc": 0x1B, "tab": 0x09,
    "0": 0x30, "1": 0x31, "2": 0x32, "3": 0x33, "4": 0x34,
    "5": 0x35, "6": 0x36, "7": 0x37, "8": 0x38, "9": 0x39,
}


def windows():
    found = []

    def cb(hwnd, _):
        if not user32.IsWindowVisible(hwnd):
            return True
        n = user32.GetWindowTextLengthW(hwnd)
        if n == 0:
            return True
        buf = ctypes.create_unicode_buffer(n + 1)
        user32.GetWindowTextW(hwnd, buf, n + 1)
        found.append((hwnd, buf.value))
        return True

    user32.EnumWindows(EnumWindowsProc(cb), 0)
    return found


def find(sub):
    for hwnd, title in windows():
        if sub.lower() in title.lower():
            return hwnd, title
    return None, None


def activate(hwnd):
    # 还原（如果最小化）+ 置前
    user32.ShowWindow(hwnd, 9)          # SW_RESTORE
    user32.SetForegroundWindow(hwnd)
    time.sleep(0.4)


def click(x, y):
    """真实鼠标点击（先移过去再按左键）"""
    user32.SetCursorPos(int(x), int(y))
    time.sleep(0.2)
    user32.mouse_event(0x0002, 0, 0, 0, 0)   # LEFTDOWN
    time.sleep(0.08)
    user32.mouse_event(0x0004, 0, 0, 0, 0)   # LEFTUP


def send(keys):
    """keys 形如 ['ctrl','r']：依次按下再逆序松开"""
    for k in keys:
        user32.keybd_event(VK[k], 0, 0, 0)
        time.sleep(0.05)
    for k in reversed(keys):
        user32.keybd_event(VK[k], 0, 2, 0)
        time.sleep(0.05)


def rect(hwnd):
    r = wintypes.RECT()
    user32.GetWindowRect(hwnd, ctypes.byref(r))
    return r.left, r.top, r.right - r.left, r.bottom - r.top


if __name__ == "__main__":
    cmd = sys.argv[1] if len(sys.argv) > 1 else "list"

    if cmd == "list":
        for hwnd, title in windows():
            print(hwnd, title)
    elif cmd == "minimize":
        target = sys.argv[2]
        count = 0
        for hwnd, title in windows():
            if target.lower() in title.lower():
                user32.ShowWindow(hwnd, 6)      # SW_MINIMIZE
                count += 1
        print("MINIMIZED", count, target)
    elif cmd == "rect":
        hwnd, title = find(sys.argv[2])
        if hwnd is None:
            print("NOT_FOUND")
            sys.exit(1)
        l, t, w, h = rect(hwnd)
        print("%d %d %d %d  %s" % (l, t, w, h, title))
    elif cmd == "focus":
        hwnd, title = find(sys.argv[2])
        if hwnd is None:
            print("NOT_FOUND")
            sys.exit(1)
        activate(hwnd)
        print("FOCUSED", hwnd, title)
    elif cmd == "click":
        x, y = int(sys.argv[2]), int(sys.argv[3])
        if len(sys.argv) > 4:
            hwnd, _t = find(sys.argv[4])
            if hwnd:
                activate(hwnd)
        click(x, y)
        print("CLICKED", x, y)
    elif cmd == "type":
        # 只支持数字：逐个按键发送
        text = sys.argv[2]
        arg_title = sys.argv[3] if len(sys.argv) > 3 else None
        if arg_title:
            hwnd, _t = find(arg_title)
            if hwnd:
                activate(hwnd)
        for ch in text:
            if ch in VK:
                send([ch])
                time.sleep(0.03)
        print("TYPED", text)
    elif cmd == "keys":
        args = sys.argv[2:]
        title = None
        if args and args[0] == "--title":
            title = args[1]
            args = args[2:]
        hwnd, found_title = find(title) if title else (None, None)
        if hwnd is not None:
            activate(hwnd)
        for spec in args:
            send(spec.split("+"))
            time.sleep(0.2)
        print("SENT", args, "to", found_title or "(current window)")
    else:
        print("unknown cmd")
        sys.exit(2)
