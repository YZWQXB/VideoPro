
# 画面显示控件已改为普通 QWidget 软绘制，不再依赖 QtOpenGL / opengl32。
# （之前是 QOpenGLWidget：NVIDIA 驱动上出现过 nvoglv32 0xc0000005 与显存 OOM，详见 myopenglwidget.h）

HEADERS += \
    $$PWD/myopenglwidget.h

SOURCES += \
    $$PWD/myopenglwidget.cpp
