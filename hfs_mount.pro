TEMPLATE = subdirs

SUBDIRS += \
    codecs \
    hfscore \
    hfsmount \
    hfsgui

codecs.file         = third_party/codecs.pro
hfscore.subdir       = src/hfscore
hfsmount.subdir      = src/hfsmount
hfsgui.subdir        = src/hfsgui

hfscore.depends       = codecs
hfsmount.depends      = hfscore
hfsgui.depends        = hfscore
