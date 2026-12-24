# Common settings for all subprojects.
# Toolchain: Qt 5.14.2 + MinGW 7.3.0 (x86_64-posix-seh). GCC 7: C++17 language yes, <filesystem> no.

ROOT_DIR  = $$PWD
BUILD_DIR = $$shadowed($$PWD)

CONFIG += c++1z warn_on
CONFIG -= debug_and_release debug_and_release_target

DEFINES += UNICODE _UNICODE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00 WINVER=0x0A00

QMAKE_CXXFLAGS += -Wextra -Wno-unused-parameter
QMAKE_LFLAGS   += -static-libgcc -static-libstdc++

# Output: <build>/bin for executables, <build>/lib for static libs
DESTDIR_BIN = $$BUILD_DIR/bin
DESTDIR_LIB = $$BUILD_DIR/lib

INCLUDEPATH += $$ROOT_DIR/src
# Without it qmake does not see "hfscore/x.h" includes as dependencies: a changed hfscore header
# left pandata-hfsmount / test objects stale (class layout mismatch -> crashes).
DEPENDPATH  += $$ROOT_DIR/src
