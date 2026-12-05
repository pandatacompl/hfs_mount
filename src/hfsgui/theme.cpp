#include "theme.h"

#include <QApplication>
#include <QIcon>
#include <QPalette>
#include <QStyleFactory>

namespace {

// Tones of #57bb90 (Pandata green):
//   main #57bb90, darker #3f9e75, deep #2f7d5c, deepest #1f5c43
//   tints #f3faf6 (window), #eef8f3 (hover), #dff2e9 (selection), #c5e8d7 (borders), #a9dcc4
//   ink #1f3a2f. Warnings stay yellow / red (meaning, not decoration).
const char kStyleSheet[] = R"(
QWidget {
    font-family: "Segoe UI";
    font-size: 9.5pt;
    color: #1f3a2f;
}
QMainWindow, QDialog, #central { background: #f3faf6; }

#hero {
    border-radius: 14px;
    background: qlineargradient(x1:0, y1:0, x2:1, y2:1,
                                stop:0 #2f7d5c, stop:0.55 #57bb90, stop:1 #9fdcbf);
}
#heroLogo { background: transparent; }
#heroTitle { color: white; font-size: 17pt; font-weight: 700; background: transparent; }
#heroTag { color: #e6f7ee; font-size: 10pt; background: transparent; }
#heroVer {
    color: white; font-weight: 600; background: rgba(255, 255, 255, 60);
    border-radius: 9px; padding: 2px 10px;
}

QPushButton {
    background: white;
    border: 1px solid #c5e8d7;
    border-radius: 12px;
    padding: 6px 14px;
}
QPushButton:hover { background: #eef8f3; border-color: #57bb90; }
QPushButton:pressed { background: #dff2e9; }
QPushButton:disabled { color: #a6c2b5; background: #f1f7f4; border-color: #e0eee7; }

#mountRo, #mountRw, #unmount, #explore, #format, #replayBtn, #repairBtn {
    color: white; border: none; font-weight: 600; padding: 7px 16px;
}
#mountRo { background: #57bb90; }
#mountRo:hover { background: #3f9e75; }
#mountRw { background: #2f7d5c; }
#mountRw:hover { background: #24654a; }
#unmount { background: #7a9e8f; }
#unmount:hover { background: #5f8476; }
#explore { background: #3fa7a0; }
#explore:hover { background: #2f8c86; }
#format, #replayBtn, #repairBtn { background: #1f5c43; }
#format:hover, #replayBtn:hover, #repairBtn:hover { background: #174634; }
#mountRo:disabled, #mountRw:disabled, #unmount:disabled, #explore:disabled,
#format:disabled, #replayBtn:disabled, #repairBtn:disabled { background: #e3efe9; color: #a6c2b5; }

QTreeWidget, QListWidget {
    background: white;
    border: 1px solid #c5e8d7;
    border-radius: 12px;
    padding: 4px;
    outline: 0;
}
QTreeWidget::item, QListWidget::item { padding: 3px 2px; }
QTreeWidget::item:hover, QListWidget::item:hover { background: #eef8f3; }
QTreeWidget::item:selected, QListWidget::item:selected { background: #dff2e9; color: #1f3a2f; }
QTreeWidget::branch:hover { background: #eef8f3; }
QTreeWidget::branch:selected { background: #dff2e9; }
QHeaderView::section {
    background: #e6f4ed;
    color: #2f7d5c;
    font-weight: 600;
    border: none;
    border-bottom: 2px solid #a9dcc4;
    padding: 6px;
}

QGroupBox {
    background: white;
    border: 1px solid #c5e8d7;
    border-radius: 12px;
    margin-top: 14px;
    padding: 12px 8px 8px 8px;
}
QGroupBox::title {
    subcontrol-origin: margin;
    left: 12px;
    padding: 0 6px;
    color: #2f7d5c;
    font-weight: 700;
}

QLineEdit, QComboBox {
    background: white;
    border: 1px solid #c5e8d7;
    border-radius: 8px;
    padding: 4px 8px;
}
QLineEdit:focus, QComboBox:focus { border-color: #57bb90; }
QLineEdit:disabled, QComboBox:disabled { background: #f1f7f4; color: #a6c2b5; }
QComboBox { padding-right: 24px; }
QComboBox:hover { border-color: #57bb90; }
QComboBox::drop-down {
    subcontrol-origin: padding;
    subcontrol-position: center right;
    width: 22px;
    border: none;
    background: transparent;
}
/* chevron images (theme.qrc, drawn at 2x: 24x16 shown as 12x8) */
QComboBox::down-arrow { image: url(:/theme/arrow_down.png); width: 12px; height: 8px; margin-right: 6px; }
QComboBox::down-arrow:on { image: url(:/theme/arrow_down_open.png); }
QComboBox::down-arrow:disabled { image: url(:/theme/arrow_down_disabled.png); }
QComboBox QAbstractItemView {
    background: white;
    border: 1px solid #c5e8d7;
    border-radius: 8px;
    padding: 4px;
    selection-background-color: #dff2e9;
    selection-color: #1f3a2f;
    outline: 0;
}

#bannerBox { border-radius: 12px; background: #fff3c4; border: 1px solid #fcd34d; }
#bannerBox[sev="error"] { background: #ffe1e6; border: 1px solid #fb7185; }
#banner { background: transparent; }

QPlainTextEdit { font-family: Consolas, "Courier New"; font-size: 9pt; }
#log, #licenseText {
    background: #15241d;
    color: #d3eadf;
    border: none;
    border-radius: 12px;
    padding: 6px;
    selection-background-color: #2f7d5c;
}

QProgressBar {
    border: none; border-radius: 7px; background: #dff2e9;
    text-align: center; min-height: 14px;
}
QProgressBar::chunk {
    border-radius: 7px;
    background: qlineargradient(x1:0, y1:0, x2:1, y2:0, stop:0 #57bb90, stop:1 #2f7d5c);
}

QMenuBar { background: #f3faf6; }
QMenuBar::item { padding: 4px 10px; background: transparent; }
QMenuBar::item:selected { background: #dff2e9; border-radius: 6px; }
QMenu { background: white; border: 1px solid #c5e8d7; padding: 4px; }
QMenu::item { padding: 5px 22px; border-radius: 6px; }
QMenu::item:selected { background: #dff2e9; color: #1f3a2f; }
QMenu::item:disabled { color: #a6c2b5; }
QMenu::separator { height: 1px; background: #dff2e9; margin: 4px 8px; }

QStatusBar { background: #dff2e9; color: #2f7d5c; }
QStatusBar QLabel { color: #2f7d5c; font-weight: 600; padding: 0 8px; }
QSplitter::handle { background: transparent; }
QToolTip { background: #1f3a2f; color: white; border: none; padding: 5px; }

#aboutTitle { font-size: 16pt; font-weight: 700; color: #2f7d5c; }
#aboutCard { background: white; border: 1px solid #c5e8d7; border-radius: 12px; }
)";

} // namespace

void applyTheme(QApplication &app)
{
    if (QStyle *fusion = QStyleFactory::create(QStringLiteral("Fusion")))
        app.setStyle(fusion);
    QPalette p = app.palette();
    p.setColor(QPalette::Window, QColor(0xf3, 0xfa, 0xf6));
    p.setColor(QPalette::WindowText, QColor(0x1f, 0x3a, 0x2f));
    p.setColor(QPalette::Base, Qt::white);
    p.setColor(QPalette::Text, QColor(0x1f, 0x3a, 0x2f));
    p.setColor(QPalette::Button, Qt::white);
    p.setColor(QPalette::ButtonText, QColor(0x1f, 0x3a, 0x2f));
    p.setColor(QPalette::Highlight, QColor(0x57, 0xbb, 0x90));
    p.setColor(QPalette::HighlightedText, Qt::white);
    p.setColor(QPalette::Link, QColor(0x2f, 0x7d, 0x5c));
    app.setPalette(p);
    app.setStyleSheet(QString::fromUtf8(kStyleSheet));
    QIcon icon;
    for (int s : {16, 32, 48, 64, 128, 256})
        icon.addFile(QStringLiteral(":/icon/icon_%1.png").arg(s), QSize(s, s));
    app.setWindowIcon(icon);
}
