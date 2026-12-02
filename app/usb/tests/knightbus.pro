QT += network core testlib qml quick quickcontrols2
CONFIG += testcase c++17 console
CONFIG -= app_bundle
DEFINES += HAVE_KNIGHTBUS
TEMPLATE = app
TARGET = test-knightbus
SOURCES += tst_knightbus.cpp
HEADERS += ../knightbus.h ../sdk/knightbus.h ../sdk/knightbus.hpp

# The runtime SDK wrapper uses libdl on Linux.
linux: LIBS += -ldl
