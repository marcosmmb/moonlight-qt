# Optional SDK. Configuration must work offline and without the service installed.
macx: KB_SUPPORTED = true
win32:!winrt:contains(QT_ARCH, x86_64): KB_SUPPORTED = true
linux:!android:!config_SL:contains(QT_ARCH, x86_64): KB_SUPPORTED = true

!isEmpty(KB_SUPPORTED) {
    KB_SDK = $$(KNIGHTBUS_SDK_DIR)
    isEmpty(KB_SDK) {
        macx:!disable-prebuilts: KB_PREBUILT = $$PWD/../../libs/mac/knightbus
        win32: KB_PREBUILT = $$PWD/../../libs/windows/knightbus
        !isEmpty(KB_PREBUILT):exists($$KB_PREBUILT): KB_SDK = $$clean_path($$KB_PREBUILT)
    }

    !isEmpty(KB_SDK) {
        KB_SDK = $$absolute_path($$KB_SDK)
        KB_INCLUDE = $$KB_SDK/include
        macx: KB_LIBRARY = $$KB_SDK/lib/libknightbus.dylib
        win32: KB_LIBRARY = $$KB_SDK/lib/knightbus.dll
        linux: KB_LIBRARY = $$KB_SDK/lib/libknightbus.so
        !exists($$KB_LIBRARY): error("Missing KnightBus runtime in $$KB_SDK")
        macx {
            KB_ARCHS = $$QMAKE_APPLE_DEVICE_ARCHS
            isEmpty(KB_ARCHS): KB_ARCHS = $$QT_ARCH
            KB_SLICES = $$system(lipo -archs $$system_quote($$KB_LIBRARY))
            for(arch, KB_ARCHS) {
                !contains(KB_SLICES, $$arch): error("KnightBus SDK is missing the $$arch slice")
            }
        }
    } else:linux:packagesExist(knightbus) {
        # The C++ wrapper loads the library on demand. Keep it out of DT_NEEDED.
        KB_PKG_CONFIG = $$pkgConfigExecutable()
        KB_INCLUDE = $$system($$KB_PKG_CONFIG --variable=includedir knightbus, lines)
        KB_LIBDIR = $$system($$KB_PKG_CONFIG --variable=libdir knightbus, lines)
        isEmpty(KB_LIBDIR)|isEmpty(KB_INCLUDE): error("Incomplete knightbus.pc")
        KB_SYSTEM_LIBRARY = $$clean_path($$KB_LIBDIR/libknightbus.so)
        !contains(KB_SYSTEM_LIBRARY, ^/.*): error("KnightBus requires an absolute library path")
        DEFINES += KNIGHTBUS_SYSTEM_LIBRARY=\\\"$$KB_SYSTEM_LIBRARY\\\"
    }
}

!isEmpty(KB_INCLUDE) {
    !exists($$KB_INCLUDE/knightbus.hpp)|!exists($$KB_INCLUDE/knightbus.h): error("Missing KnightBus SDK headers")
    INCLUDEPATH += $$KB_INCLUDE
    DEFINES += HAVE_KNIGHTBUS
    SOURCES += $$PWD/knightbus.cpp
    HEADERS += $$PWD/knightbus.h $$PWD/knightbus_p.h
    macx: LIBS += -framework IOKit -framework Security
    linux: LIBS += -ldl
}
