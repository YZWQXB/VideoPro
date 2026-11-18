QT += core widgets
CONFIG += console c++11
CONFIG -= app_bundle

TARGET = avsync_test
TEMPLATE = app

RECORD_DIR = $$PWD/../../recordvideo
FFMPEG_DIR = $$PWD/../../VideoPro/ffmpeg-4.2.2

INCLUDEPATH += $$RECORD_DIR
INCLUDEPATH += $$FFMPEG_DIR/include
INCLUDEPATH += $$PWD/../../res/opencv/include

SOURCES += \
    main.cpp \
    $$RECORD_DIR/savevideofilethread.cpp

HEADERS += \
    $$RECORD_DIR/common.h \
    $$RECORD_DIR/savevideofilethread.h

LIBS += $$FFMPEG_DIR/lib/avcodec.lib\
        $$FFMPEG_DIR/lib/avdevice.lib\
        $$FFMPEG_DIR/lib/avfilter.lib\
        $$FFMPEG_DIR/lib/avformat.lib\
        $$FFMPEG_DIR/lib/avutil.lib\
        $$FFMPEG_DIR/lib/postproc.lib\
        $$FFMPEG_DIR/lib/swresample.lib\
        $$FFMPEG_DIR/lib/swscale.lib
