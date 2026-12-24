// pandata-hfsgui — Qt control window (stage 9): disks / images, HFS+ volumes, mount / unmount
// (through pandata-hfsmount.exe processes), journal replay, format, log. Runs elevated
// (requireAdministrator manifest: raw disk access).
//
//   pandata-hfsgui [image ...]                 open these image files too
//   pandata-hfsgui --tray                      start hidden in the tray
//   (a second start brings the running window up; [X] hides it to the tray)
//   pandata-hfsgui --screenshot out.png [--select N] [--delay ms]
//                                      (docs / tests: window picture after the first scan)
#include <QApplication>
#include <QDir>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTimer>
#include <QTreeWidget>
#include <windows.h>

#include "agreement.h"
#include "hfscore/version.h"
#include "logger.h"
#include "mainwindow.h"
#include "theme.h"

int main(int argc, char *argv[])
{
    QApplication app(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("Pandata"));
    QApplication::setApplicationName(QStringLiteral("hfsmount"));
    QApplication::setApplicationVersion(QStringLiteral(PANDATA_HFSMOUNT_VERSION_STR));
    applyTheme(app);

    QStringList images;
    QString screenshot;
    int delay = 0, selectRow = -1;
    bool startHidden = false;
    const QStringList args = app.arguments();
    for (int i = 1; i < args.size(); ++i) {
        if (args[i] == QLatin1String("--screenshot") && i + 1 < args.size())
            screenshot = args[++i];
        else if (args[i] == QLatin1String("--delay") && i + 1 < args.size())
            delay = args[++i].toInt();
        else if (args[i] == QLatin1String("--select") && i + 1 < args.size())
            selectRow = args[++i].toInt();
        else if (args[i] == QLatin1String("--tray"))
            startHidden = true;
        else
            images << args[i];
    }

    // One window at a time: two GUIs would fight over the same volumes. The running one
    // (maybe hidden in the tray) is brought up instead.
    HANDLE single = CreateMutexW(nullptr, TRUE, L"Local\\Pandata.HfsMount.Gui");
    if (single && GetLastError() == ERROR_ALREADY_EXISTS && screenshot.isEmpty()) {
        AllowSetForegroundWindow(ASFW_ANY);
        DWORD_PTR ignored = 0;
        SendMessageTimeoutW(HWND_BROADCAST, MainWindow::showMessageId(), 0, 0,
                            SMTO_ABORTIFHUNG | SMTO_NORMAL, 2000, &ignored);
        return 0;
    }

    // %LOCALAPPDATA%\Pandata\hfsmount\logs
    const QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (!Logger::instance().open(QDir(base).filePath(QStringLiteral("logs"))))
        QMessageBox::warning(nullptr, QStringLiteral("Pandata HFS Mount"),
                             QStringLiteral("Could not create a log file in %1").arg(base));

    if (!ensureAgreementAccepted()) {
        if (single)
            CloseHandle(single);
        return 0;
    }

    MainWindow w(images);
    if (screenshot.isEmpty())
        w.enableTray(startHidden); // shows the window unless --tray
    else
        w.show();

    if (!screenshot.isEmpty()) {
        auto *timer = new QTimer(&w);
        QObject::connect(timer, &QTimer::timeout, &w, [&w, timer, screenshot, delay, selectRow] {
            if (w.scanning())
                return;
            timer->stop();
            if (selectRow >= 0) {
                // N-th volume row (depth-first), for pictures of the warning banner.
                auto *tree = w.findChild<QTreeWidget *>();
                int n = 0;
                for (int i = 0; tree && i < tree->topLevelItemCount(); ++i)
                    for (int c = 0; c < tree->topLevelItem(i)->childCount(); ++c)
                        if (n++ == selectRow)
                            tree->setCurrentItem(tree->topLevelItem(i)->child(c));
            }
            QTimer::singleShot(delay, &w, [&w, screenshot] {
                w.grab().save(screenshot);
                w.close();
            });
        });
        timer->start(200);
    }
    const int rc = app.exec();
    if (single)
        CloseHandle(single);
    return rc;
}
