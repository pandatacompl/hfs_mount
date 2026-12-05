# Third-party decompressors for decmpfs (static C library "codecs"):
#   zlib  1.3.1      (madler/zlib, tag v1.3.1, commit 51b7f2a) - zlib license, zlib/LICENSE
#   lzfse lzfse-1.0  (github.com/lzfse/lzfse, commit 88e2d27) - BSD-3, lzfse/LICENSE; has LZVN
#   bzip2 1.0.8      (sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz, sha256 ab5a0317…2269) -
#                    BSD-style, bzip2/LICENSE; library files only (stage 11b: UDBZ .dmg)
# Sources copied unmodified (gz* and lzfse_main.c left out). Encoders are kept: unit tests
# and the synthetic test-image generator compress with them.
include(../common.pri)

TEMPLATE = lib
CONFIG  += staticlib
CONFIG  -= qt
TARGET   = codecs
DESTDIR  = $$DESTDIR_LIB

# third-party code: no warnings from us
CONFIG -= warn_on
CONFIG += warn_off
QMAKE_CFLAGS += -O2

INCLUDEPATH += $$PWD/zlib $$PWD/lzfse $$PWD/bzip2

SOURCES += \
    zlib/adler32.c zlib/compress.c zlib/crc32.c zlib/deflate.c zlib/infback.c \
    zlib/inffast.c zlib/inflate.c zlib/inftrees.c zlib/trees.c zlib/uncompr.c zlib/zutil.c \
    lzfse/lzfse_decode.c lzfse/lzfse_decode_base.c lzfse/lzfse_encode.c \
    lzfse/lzfse_encode_base.c lzfse/lzfse_fse.c lzfse/lzvn_decode_base.c \
    lzfse/lzvn_encode_base.c \
    bzip2/blocksort.c bzip2/bzlib.c bzip2_compress.c bzip2/crctable.c bzip2/decompress.c \
    bzip2/huffman.c bzip2/randtable.c
