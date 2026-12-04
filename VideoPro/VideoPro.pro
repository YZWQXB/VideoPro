QT       += core gui websockets network sql multimedia

greaterThan(QT_MAJOR_VERSION, 4): QT += widgets

CONFIG += c++11

# You can make your code fail to compile if it uses deprecated APIs.
# In order to do so, uncomment the following line.
#DEFINES += QT_DISABLE_DEPRECATED_BEFORE=0x060000    # disables all the APIs deprecated before Qt 6.0.0

SOURCES += \
    PackQueue.cpp \
    net/netclient.cpp \
    net/thumbnailloader.cpp \
    net/uploadmanager.cpp \
    net/livepushclient.cpp \
    ui/previewplayer.cpp \
    ui/videocarddelegate.cpp \
    $$PWD/../shared/protocol/protocol.cpp \
    live/audio_read.cpp \
    live/camerawindow.cpp \
    live/livewindow.cpp \
    live/picinpic_read.cpp \
    live/savevideofilethread.cpp \
    loadlogin.cpp \
    locallibrary.cpp \
    scanthread.cpp \
    main.cpp \
    dialog.cpp \
    videomenu.cpp \
    videoslider.cpp \
    videoplayer.cpp

HEADERS += \
    PackQueue.h \
    net/apicontract.h \
    net/netclient.h \
    net/thumbnailloader.h \
    net/uploadmanager.h \
    net/livepushclient.h \
    ui/previewplayer.h \
    ui/theme.h \
    ui/videocarddelegate.h \
    $$PWD/../shared/protocol/protocol.h \
    dialog.h \
    live/audio_read.h \
    live/camerawindow.h \
    live/common.h \
    live/livewindow.h \
    live/picinpic_read.h \
    live/savevideofilethread.h \
    loadlogin.h \
    locallibrary.h \
    scanthread.h \
    videomenu.h \
    videoslider.h \
    videoplayer.h

FORMS += \
    dialog.ui \
    live/camerawindow.ui \
    live/livewindow.ui \
    loadlogin.ui \
    videomenu.ui

# 直播模块（原 recordvideo 工程）在这里统一编译，不再单独产出 exe
INCLUDEPATH += $$PWD/live

# 分帧协议与 VM 上的服务端共用同一份源码
INCLUDEPATH += $$PWD/../shared/protocol

# 全局样式表（仿哔哩哔哩配色），由 main.cpp 读取 ":/style.qss" 后统一应用
RESOURCES += \
    resources/resources.qrc

include($$PWD/opengl/opengl.pri)
INCLUDEPATH += $$PWD/opengl

INCLUDEPATH += $$PWD/ffmpeg-4.2.2/include\
                $$PWD/SDL2-2.0.10/include

# OpenCV：只用到 core/imgproc/videoio（摄像头采集与画中画缩放）
OPENCV_DIR = $$PWD/../res/opencv
INCLUDEPATH += $$OPENCV_DIR/include
LIBS += -L$$OPENCV_DIR/lib \
        -lopencv_core420 \
        -lopencv_imgproc420 \
        -lopencv_videoio420

LIBS += $$PWD/ffmpeg-4.2.2/lib/avcodec.lib\
         $$PWD/ffmpeg-4.2.2/lib/avdevice.lib\
         $$PWD/ffmpeg-4.2.2/lib/avfilter.lib\
         $$PWD/ffmpeg-4.2.2/lib/avformat.lib\
         $$PWD/ffmpeg-4.2.2/lib/avutil.lib\
         $$PWD/ffmpeg-4.2.2/lib/postproc.lib\
         $$PWD/ffmpeg-4.2.2/lib/swresample.lib\
         $$PWD/ffmpeg-4.2.2/lib/swscale.lib\
         $$PWD/SDL2-2.0.10/lib/x86/SDL2.lib

# ---------------------------------------------------------------------------
# 运行库自动部署: 编译后把 Qt 运行库/插件、FFmpeg、SDL2 的 DLL 拷到 exe 同级目录,
# 避免在 Qt Creator 里直接运行时报"程序异常结束"(缺 DLL, 进程退码 127)。
# $(DESTDIR_TARGET)/$(DESTDIR) 是 makefile 变量, Debug 与 Release 各自解析;
# cmd 的 copy 不认正斜杠, 所以源路径要换成反斜杠(DIR_SEPARATOR)。
# ---------------------------------------------------------------------------
win32 {
    QT_BIN  = $$[QT_INSTALL_BINS]
    FF_RAW  = $$PWD/ffmpeg-4.2.2/bin
    SDL_RAW = $$PWD/SDL2-2.0.10/bin
    OCV_RAW = $$OPENCV_DIR/bin
    DPL_RAW = $$PWD/../tools/deploy_runtime.ps1
    FF_BIN  = $$replace(FF_RAW, /, $$DIR_SEPARATOR)
    SDL_BIN = $$replace(SDL_RAW, /, $$DIR_SEPARATOR)
    OCV_BIN = $$replace(OCV_RAW, /, $$DIR_SEPARATOR)
    WDQ     = $$replace(QT_BIN, /, $$DIR_SEPARATOR)\\windeployqt.exe
    DEPLOY  = $$replace(DPL_RAW, /, $$DIR_SEPARATOR)

    # 1) Qt 运行库与平台插件(Debug 版自动用 Qt5Cored.dll 等)
    QMAKE_POST_LINK += $$WDQ --no-translations --no-opengl-sw --no-system-d3d-compiler --compiler-runtime $(DESTDIR_TARGET) $$escape_expand(\\n\\t)

    # 2) FFmpeg + SDL2 运行库(交给 PowerShell 脚本, 不依赖 make 用的是 cmd 还是 sh)
    QMAKE_POST_LINK += powershell -NoProfile -ExecutionPolicy Bypass -File '$$DEPLOY' -Dest '$(DESTDIR)' -Dir1 '$$FF_BIN' -Dir2 '$$SDL_BIN' -Dir3 '$$OCV_BIN'
}

# Default rules for deployment.
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
