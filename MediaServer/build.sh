#!/bin/sh
# 命令行构建（不依赖 IDE）。
# 固定用真二进制 /usr/lib/qt5/bin/qmake，绕开 /usr/bin/qmake 这个 qtchooser 包装。
set -e
cd "$(dirname "$0")"
QMAKE=/usr/lib/qt5/bin/qmake
echo "[build] using $($QMAKE -v | tail -1)"
$QMAKE videopro.pro
make -j"$(nproc)"
echo "[build] done -> $(pwd)/videopro"
