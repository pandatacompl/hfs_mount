include(../../common.pri)
include(../../third_party/winfsp/winfsp.pri)

TEMPLATE = app
CONFIG  += console
CONFIG  -= qt app_bundle
TARGET   = pandata-hfsmount
DESTDIR  = $$DESTDIR_BIN

QMAKE_LFLAGS += -municode

HEADERS += \
    winfsp_loader.h \
    demo_fs.h \
    hfs_fs.h

SOURCES += \
    main.cpp \
    winfsp_loader.cpp \
    demo_fs.cpp \
    hfs_fs.cpp

RC_FILE = pandata-hfsmount.rc

LIBS += -L$$DESTDIR_LIB -lhfscore -lcodecs -lsetupapi -ladvapi32 -lshell32
PRE_TARGETDEPS += $$DESTDIR_LIB/libhfscore.a $$DESTDIR_LIB/libcodecs.a
