TEMPLATE = subdirs

SUBDIRS += \
    codecs \
    hfscore \
    pandata_hfsmount \
    pandata_hfsgui \
    hfscore_tests \
    hfsgui_tests \
    hfs_fuzz

codecs.file         = third_party/codecs.pro
hfscore.subdir       = src/hfscore
pandata_hfsmount.subdir      = src/pandata-hfsmount
pandata_hfsgui.subdir        = src/pandata-hfsgui
hfscore_tests.subdir = tests/hfscore_tests
hfsgui_tests.subdir  = tests/hfsgui_tests
hfs_fuzz.subdir      = tests/hfs_fuzz

hfscore.depends       = codecs
pandata_hfsmount.depends      = hfscore
pandata_hfsgui.depends        = hfscore
hfscore_tests.depends = hfscore
hfsgui_tests.depends  = hfscore pandata_hfsmount
hfs_fuzz.depends      = hfscore

OTHER_FILES += ROADMAP.md TZ_HFSplus.md docs/*.md tools/testimg/*
