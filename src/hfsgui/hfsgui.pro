include(../../common.pri)

TEMPLATE = app
QT      += widgets concurrent
TARGET   = hfsgui
DESTDIR  = $$DESTDIR_BIN

HEADERS += \
    logger.h \
    errors.h \
    devices.h \
    mounts.h \
    removal_guard.h \
    formatdialog.h \
    theme.h \
    aboutdialog.h \
    agreement.h \
    mainwindow.h

SOURCES += \
    main.cpp \
    logger.cpp \
    errors.cpp \
    devices.cpp \
    mounts.cpp \
    removal_guard.cpp \
    formatdialog.cpp \
    theme.cpp \
    aboutdialog.cpp \
    agreement.cpp \
    mainwindow.cpp

RESOURCES += theme.qrc

# UAC: requireAdministrator (raw device access). Manifest embedded via resource script.
RC_FILE = hfsgui.rc
OTHER_FILES += hfsgui.manifest

# Mounting itself runs in hfsmount.exe processes (next to hfsgui.exe); the GUI links hfscore
# only for read-only scanning (disks, partition tables, volume state).
LIBS += -L$$DESTDIR_LIB -lhfscore -lcodecs -lsetupapi -luser32
PRE_TARGETDEPS += $$DESTDIR_LIB/libhfscore.a $$DESTDIR_LIB/libcodecs.a
