#pragma once
// Main window (stage 9): disks / images -> partitions -> HFS+ volumes (size, name,
// HFS+/HFSX, case sensitivity, journal state), drive letter, Mount RO / Mount RW / Unmount,
// dirty journal warning + "replay and mount read-write", format, log pane.
#include <QFutureWatcher>
#include <QMainWindow>
#include <QVector>

#include "devices.h"

class QComboBox;
class QLabel;
class QLineEdit;
class QMenu;
class QSystemTrayIcon;
class QPlainTextEdit;
class QPushButton;
class QTimer;
class QTreeWidget;
class QTreeWidgetItem;
class MountManager;
class RemovalGuard;
class ToolRun;

class MainWindow : public QMainWindow
{
    Q_OBJECT
public:
    explicit MainWindow(const QStringList &extraImages, QWidget *parent = nullptr);
    ~MainWindow() override;

    void refresh();
    bool scanning() const;

    // Tray icon (pandata-hfsgui.exe; tests run without it): closing the window hides it to the
    // tray, the program keeps running (mounts stay up) until File / tray -> Exit.
    void enableTray(bool startHidden);
    void showFromTray();
    void exitApp();     // real exit: unmounts everything first (asks), then quits
    // Registered window message: a second pandata-hfsgui instance broadcasts it to bring this
    // window up instead of starting.
    static unsigned showMessageId();

protected:
    void closeEvent(QCloseEvent *e) override;
    bool nativeEvent(const QByteArray &type, void *message, long *result) override;

private:
    struct Selection
    {
        QString path;       // source
        int     row = -1;   // -1: the source itself
        quint64 offset = 0; // of the row
        int     index = 0;  // partition number
    };
    struct PendingMount
    {
        QString path;
        quint64 offset = 0;
        bool    active = false;
    };

    void buildUi();
    void onScanFinished();
    void rebuildTree();
    void updateActions();
    void updateLetters();
    bool current(const SourceInfo **s, const PartRow **r) const;
    Selection selection() const;
    void select(const Selection &sel);
    QString rowLabel(const SourceInfo &s, const PartRow &r) const;
    static bool worthExpanding(const SourceInfo &s);
    QString ownerText() const;
    bool ownerValid() const;
    bool busy() const; // a replay / format is running

    void mountSelected(bool rw);
    void mount(const SourceInfo &s, const PartRow &r, bool rw);
    void unmountSelected();
    void openExplorer();
    void replayAndMount();
    void runReplay(const SourceInfo &s, const PartRow &r, bool allowTruncate);
    void formatSelected();
    void renameVolume();
    // Journal on / off (pandata-hfsmount journal --enable|--disable --yes), unmounted clean volumes.
    void toggleJournal();
    void openImage();
    void openBundle();
    void addImage(const QString &path);
    void closeImage();
    void undoReplay();
    // Stage 12: `pandata-hfsmount check --json` -> report; with repair: confirmation -> `pandata-hfsmount repair
    // --yes` with a backup -> rescan -> offer to mount read-write.
    void checkSelected();
    void repairSelected();
    void runCheck(const SourceInfo &s, const PartRow &r, bool repair);
    void runRepair(const SourceInfo &s, const PartRow &r, const QString &report, int level,
                   int affected, const QString &details);
    void openLogFolder();
    void about();
    void appendLog(int level, const QString &line);
    void onMountsChanged();
    void unmountAllAndQuit();
    QString backupDir() const;
    void buildTrayMenu();
    void updateTray();
    void notify(const QString &text, bool warning = false); // tray balloon while hidden

    QTreeWidget    *m_tree = nullptr;
    QLabel         *m_banner = nullptr;
    QPushButton    *m_replayBtn = nullptr;
    QPushButton    *m_repairBtn = nullptr;
    QComboBox      *m_letter = nullptr;
    QLineEdit      *m_owner = nullptr;
    QPushButton    *m_mountRo = nullptr, *m_mountRw = nullptr, *m_unmount = nullptr,
                   *m_explore = nullptr, *m_format = nullptr, *m_refreshBtn = nullptr,
                   *m_rename = nullptr;
    QPlainTextEdit *m_log = nullptr;
    QLabel         *m_statusMounts = nullptr;
    QAction        *m_actFormat = nullptr, *m_actCloseImage = nullptr, *m_actUndo = nullptr,
                   *m_actRename = nullptr, *m_actCheck = nullptr, *m_actRepair = nullptr,
                   *m_actJournal = nullptr;

    MountManager   *m_mounts = nullptr;
    RemovalGuard   *m_guard = nullptr;
    ToolRun        *m_tool = nullptr;     // replay in progress
    QTimer         *m_rescanTimer = nullptr;
    QFutureWatcher<QVector<SourceInfo>> m_scan;
    bool            m_rescanQueued = false;
    QVector<SourceInfo> m_sources;
    QStringList     m_images;
    PendingMount    m_pendingRw;          // after a replay: mount read-write once rescanned
    bool            m_quitting = false;
    bool            m_exitRequested = false;  // File / tray -> Exit (not "close to tray")
    QSystemTrayIcon *m_tray = nullptr;
    QMenu          *m_trayMenu = nullptr;
    QAction        *m_actCloseToTray = nullptr;
    bool            m_winFspOk = true;
    void           *m_diskNotify = nullptr; // HDEVNOTIFY
    QHash<int, int> m_guardedDisk;          // mount id -> disk number
};
