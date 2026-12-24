#pragma once

class QApplication;

// The look of pandata-hfsgui: Fusion style, tones of #57bb90 (Pandata green), pill buttons, a gradient
// title strip and a dark log console. Widgets are matched by objectName (mainwindow.cpp sets
// them: hero*, mountRo, mountRw, unmount, explore, format, replayBtn, bannerBox, log).
void applyTheme(QApplication &app);
