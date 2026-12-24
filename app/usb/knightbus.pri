# Use the target Qt architecture, including both slices for universal macOS builds.
macx {
    KB_ARCHS = $$QMAKE_APPLE_DEVICE_ARCHS
    isEmpty(KB_ARCHS): KB_ARCHS = $$QT_ARCH
    contains(KB_ARCHS, arm64): KB_PLATFORMS += macos-arm64
    contains(KB_ARCHS, x86_64): KB_PLATFORMS += macos-x64
} else:win32:!winrt:contains(QT_ARCH, x86_64) {
    KB_PLATFORMS = windows-x64
} else:linux:!android:contains(QT_ARCH, x86_64) {
    KB_PLATFORMS = linux-x64
}

!isEmpty(KB_PLATFORMS) {
    KB_PYTHON = python3
    win32: KB_PYTHON = python
    KB_SETUP = $$PWD/../../setup-deps.py
    KB_SDK = $$OUT_PWD/knightbus-sdk
    !system($$KB_PYTHON $$system_quote($$system_path($$KB_SETUP)) knightbus $$system_quote($$system_path($$KB_SDK)) $$KB_PLATFORMS) {
        error("Failed to prepare the KnightBus SDK. See the build instructions or use CONFIG+=disable-knightbus.")
    }
    QMAKE_INTERNAL_INCLUDED_FILES += $$KB_SETUP
    INCLUDEPATH += $$KB_SDK/include
    DEFINES += HAVE_KNIGHTBUS
    SOURCES += $$PWD/knightbus.cpp
    HEADERS += $$PWD/knightbus.h $$PWD/knightbus_p.h
    linux: LIBS += -ldl
}
