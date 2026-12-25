# ---------------------------------------------------------------------------
# 版本下限：service/crypto.cpp 用 QPasswordDigestor（Qt 5.12 引入）。
# 用 Qt 5.9/5.11 打开会在这里直接报出人话，而不是一堆找不到头文件的编译错误。
# ---------------------------------------------------------------------------
lessThan(QT_MAJOR_VERSION, 5) {
    error("videopro 需要 Qt 5.12 及以上（用到 QPasswordDigestor），当前是 Qt $$[QT_VERSION]。请选 Qt 5.15.3 套件。")
}
equals(QT_MAJOR_VERSION, 5) {
    lessThan(QT_MINOR_VERSION, 12) {
        error("videopro 需要 Qt 5.12 及以上（用到 QPasswordDigestor），当前是 Qt $$[QT_VERSION]。请选 Qt 5.15.3 套件。")
    }
}

QT += core network sql websockets

# 直播状态推送用 QtWebSockets；模块缺失时给出人话，而不是一堆找不到头文件
!qtHaveModule(websockets) {
    error("需要 QtWebSockets 模块：Ubuntu 执行 sudo apt install libqt5websockets5-dev")
}

QT -= gui
# 不加 console：Linux 上它只影响 Qt Creator 的"在终端中运行"提示，
# 去掉后 Run 直接输出到「应用程序输出」面板，不会弹终端窗口。
CONFIG += c++11
CONFIG -= app_bundle

TEMPLATE = app
TARGET = videopro

# 协议层与客户端共用同一份源码：改一处必须两端同时重编
INCLUDEPATH += $$PWD/shared/protocol

# Redis 缓存客户端（apt: libhiredis-dev）
# 方案见 docs/plans/2026-12-25-redis-cache-and-concurrency-plan.md
LIBS += -lhiredis

SOURCES += \
    main.cpp \
    core/clientsession.cpp \
    core/router.cpp \
    core/server.cpp \
    db/db.cpp \
    http/authhttp.cpp \
    service/liveregistry.cpp \
    http/livepushserver.cpp \
    handler/authhandler.cpp \
    handler/socialhandler.cpp \
    handler/urlhelper.cpp \
    handler/uploadhandler.cpp \
    handler/videohandler.cpp \
    service/cache.cpp \
    service/crypto.cpp \
    service/transcoder.cpp \
    service/recordcleaner.cpp \
    $$PWD/shared/protocol/protocol.cpp

HEADERS += \
    core/clientsession.h \
    core/router.h \
    core/server.h \
    db/db.h \
    http/authhttp.h \
    service/liveregistry.h \
    http/livepushserver.h \
    handler/authhandler.h \
    handler/categories.h \
    handler/socialhandler.h \
    handler/urlhelper.h \
    handler/uploadhandler.h \
    handler/videohandler.h \
    service/cache.h \
    service/crypto.h \
    service/transcoder.h \
    service/recordcleaner.h \
    $$PWD/shared/protocol/protocol.h

DISTFILES += \
    config.ini.example \
    db/seed.sql \
    db/schema.sql

# Default rules for deployment.
qnx: target.path = /tmp/$${TARGET}/bin
else: unix:!android: target.path = /opt/$${TARGET}/bin
!isEmpty(target.path): INSTALLS += target
