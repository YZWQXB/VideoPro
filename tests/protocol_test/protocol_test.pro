QT += testlib
QT -= gui
CONFIG += console c++11
CONFIG -= app_bundle
TEMPLATE = app
TARGET = protocol_test

INCLUDEPATH += $$PWD/../../shared/protocol
SOURCES += tst_protocol.cpp $$PWD/../../shared/protocol/protocol.cpp
HEADERS += $$PWD/../../shared/protocol/protocol.h
