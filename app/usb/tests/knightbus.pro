QT += network core testlib qml quick quickcontrols2
CONFIG += testcase c++17 console
CONFIG -= app_bundle
include(../knightbus.pri)
isEmpty(KB_INCLUDE): error("Install the KnightBus SDK or set KNIGHTBUS_SDK_DIR for these tests")
TEMPLATE = app
TARGET = test-knightbus
SOURCES += tst_knightbus.cpp
