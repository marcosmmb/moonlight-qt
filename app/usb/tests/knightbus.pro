QT += network core testlib qml quick quickcontrols2
CONFIG += testcase c++17 console
CONFIG -= app_bundle
include(../knightbus.pri)
isEmpty(KB_PLATFORMS): error("No KnightBus SDK for this test target")
TEMPLATE = app
TARGET = test-knightbus
SOURCES += tst_knightbus.cpp
HEADERS += ../knightbus.h
