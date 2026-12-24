#include "mainwindow.h"

#include <QAction>
#include <QApplication>
#include <QCloseEvent>
#include <QComboBox>
#include <QDateTime>
#include <QDesktopServices>
#include <QDir>
#include <QEventLoop>
#include <QRegularExpression>
#include <QFileDialog>
#include <QFileInfo>
#include <QFontDatabase>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QLineEdit>
#include <QMenuBar>
#include <QMessageBox>
#include <QPainter>
#include <QPlainTextEdit>
#include <QProgressDialog>
#include <QPushButton>
#include <QRegularExpressionValidator>
#include <QSettings>
#include <QSplitter>
#include <QStandardPaths>
#include <QStatusBar>
#include <QStyle>
#include <QSystemTrayIcon>
#include <QTimer>
#include <QTreeWidget>
#include <QUrl>
#include <QVBoxLayout>
#include <QtConcurrent/QtConcurrentRun>
#include <windows.h>
#include <dbt.h>

#include "errors.h"
#include "aboutdialog.h"
#include "formatdialog.h"
#include "hfscore/hfs_probe.h"
#include "hfscore/version.h"
#include "logger.h"
#include "mounts.h"
#include "removal_guard.h"

namespace {

enum Col { ColName, ColSize, ColVolume, ColFormat, ColState, ColMount, ColCount };

// GUID_DEVINTERFACE_DISK {53F56307-B6BF-11D0-94F2-00A0C91EFB8B}
const GUID kDiskInterface = {0x53f56307, 0xb6bf, 0x11d0, {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};

// Organization / application names of the QApplication (main.cpp: Pandata / pandata-hfsmount;
// tests use their own).
QSettings settings() { return QSettings(); }

bool winFspInstalled()
{
    QSettings reg(QStringLiteral("HKEY_LOCAL_MACHINE\\SOFTWARE\\WOW6432Node\\WinFsp"), QSettings::NativeFormat);
    const QString dir = reg.value(QStringLiteral("InstallDir")).toString();
    return !dir.isEmpty() && QFileInfo::exists(QDir(dir).filePath(QStringLiteral("bin/winfsp-x64.dll")));
}

// state cells: sunny yellow, coral, mint (theme.cpp has the rest of the palette)
const QColor kYellow(255, 232, 140), kRed(255, 196, 204), kGreen(196, 244, 222);

// "read-write" / "read-only" as the volume behaves now.
bool writing(const MountManager::Mount &m) { return m.req.rw && !m.writeFailed; }

} // namespace

MainWindow::MainWindow(const QStringList &extraImages, QWidget *parent) : QMainWindow(parent)
{
    setWindowTitle(QStringLiteral("Pandata HFS Mount " PANDATA_HFSMOUNT_VERSION_STR));
    m_mounts = new MountManager(this);
    m_guard = new RemovalGuard(this);
    m_rescanTimer = new QTimer(this);
    m_rescanTimer->setSingleShot(true);
    m_rescanTimer->setInterval(1500);
    connect(m_rescanTimer, &QTimer::timeout, this, &MainWindow::refresh);

    QSettings st = settings();
    m_images = st.value(QStringLiteral("images")).toStringList();
    for (const QString &i : extraImages) {
        const QString a = QFileInfo(i).absoluteFilePath();
        if (!m_images.contains(a, Qt::CaseInsensitive))
            m_images << QDir::toNativeSeparators(a);
    }
    for (int i = m_images.size() - 1; i >= 0; --i)
        if (!QFileInfo::exists(m_images[i]))
            m_images.removeAt(i);

    buildUi();
    connect(&Logger::instance(), &Logger::lineAdded, this, &MainWindow::appendLog);
    connect(&m_scan, &QFutureWatcher<QVector<SourceInfo>>::finished, this, &MainWindow::onScanFinished);
    connect(m_mounts, &MountManager::changed, this, &MainWindow::onMountsChanged);
    connect(m_mounts, &MountManager::mounted, this, [this](int id, const QString &mp) {
        statusBar()->showMessage(QStringLiteral("Mounted %1").arg(mp), 8000);
        if (const MountManager::Mount *m = m_mounts->byId(id)) {
            notify(QStringLiteral("%1 mounted as %2 (%3)")
                       .arg(m->req.label, mp, m->req.rw ? QStringLiteral("read-write") : QStringLiteral("read-only")));
            if (m->req.diskNumber >= 0) {
                m_guard->protect(m->req.diskNumber);
                m_guardedDisk.insert(id, m->req.diskNumber);
            }
        }
    });
    connect(m_mounts, &MountManager::writeError, this, [this](int id) {
        const MountManager::Mount *m = m_mounts->byId(id);
        if (!m)
            return;
        const QString text = QStringLiteral("%1 (%2): write error, switched to read-only")
                                 .arg(m->req.label, m->mountPoint);
        statusBar()->showMessage(text, 15000);
        notify(text, true);
    });
    connect(m_mounts, &MountManager::mountFailed, this,
            [this](const QString &label, const QString &why, const QString &out) {
                QMessageBox box(QMessageBox::Critical, windowTitle(),
                                QStringLiteral("Could not mount %1.\n\n%2").arg(label, why),
                                QMessageBox::Ok, this);
                if (!out.isEmpty())
                    box.setDetailedText(out);
                box.exec();
            });
    connect(m_mounts, &MountManager::unmounted, this, [this](const QString &label, bool clean, const QString &why) {
        if (!clean && !m_quitting)
            QMessageBox::warning(this, windowTitle(),
                                 QStringLiteral("%1 was unmounted with errors.\n\n%2").arg(label, why));
        else
            statusBar()->showMessage(QStringLiteral("%1 unmounted").arg(label), 8000);
        if (!m_quitting)
            notify(QStringLiteral("%1 unmounted").arg(label), !clean);
        // the volume state (journal, clean flag) changed
        m_rescanTimer->start(300);
    });
    connect(m_mounts, &MountManager::unmountSlow, this, [this](int id) {
        const MountManager::Mount *m = m_mounts->byId(id);
        if (!m || m_quitting)
            return;
        const auto b = QMessageBox::question(
            this, windowTitle(),
            QStringLiteral("%1 has been unmounting for a minute (is the media not responding?).\n\n"
                           "Kill the process? The volume will be left \"not cleanly unmounted\": "
                           "a journaled volume will then need a journal replay.")
                .arg(m->mountPoint.isEmpty() ? m->req.label : m->mountPoint),
            QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
        if (b == QMessageBox::Yes)
            m_mounts->kill(id);
    });
    connect(m_guard, &RemovalGuard::removalRefused, this, [this](int disk) {
        statusBar()->showMessage(QStringLiteral("Ejecting disk %1 was refused: unmount its volumes first.").arg(disk), 15000);
        showFromTray();
    });
    connect(m_guard, &RemovalGuard::diskLost, this, [this](int disk) {
        for (const MountManager::Mount *m : m_mounts->mounts())
            if (m->req.diskNumber == disk)
                m_mounts->unmount(m->id);
        QMessageBox::critical(this, windowTitle(),
                              QStringLiteral("Disk %1 was disconnected while in use.\n\nIts volumes have been "
                                             "unmounted. If they were being written to, the journal will "
                                             "need a replay the next time the disk is connected.").arg(disk));
    });

    // Disk arrival / removal -> rescan (HFS+ disks have no Windows volume, so volume
    // broadcasts alone would miss them).
    DEV_BROADCAST_DEVICEINTERFACE_W f;
    ZeroMemory(&f, sizeof f);
    f.dbcc_size = sizeof f;
    f.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
    f.dbcc_classguid = kDiskInterface;
    m_diskNotify = RegisterDeviceNotificationW(HWND(winId()), &f, DEVICE_NOTIFY_WINDOW_HANDLE);
    m_guard->setWindow(reinterpret_cast<void *>(winId()));

    m_winFspOk = winFspInstalled();
    if (!m_winFspOk)
        logError(QStringLiteral("start"), QStringLiteral("WinFsp is not installed: mounting is unavailable"));

    restoreGeometry(st.value(QStringLiteral("geometry")).toByteArray());
    logInfo(QStringLiteral("start"), QStringLiteral("pandata-hfsgui " PANDATA_HFSMOUNT_VERSION_STR ", log: ") + Logger::instance().filePath());
    refresh();
}

MainWindow::~MainWindow()
{
    if (m_diskNotify)
        UnregisterDeviceNotification(HDEVNOTIFY(m_diskNotify));
    m_scan.waitForFinished();
}

void MainWindow::buildUi()
{
    // Menu
    QMenu *file = menuBar()->addMenu(QStringLiteral("&File"));
    QAction *a = file->addAction(QStringLiteral("Open image…"), this, &MainWindow::openImage);
    a->setShortcut(QKeySequence::Open);
    file->addAction(QStringLiteral("Open sparse bundle (folder)…"), this, &MainWindow::openBundle);
    m_actCloseImage = file->addAction(QStringLiteral("Remove image from list"), this, &MainWindow::closeImage);
    file->addSeparator();
    m_actCloseToTray = file->addAction(QStringLiteral("Keep running in the tray when closed"));
    m_actCloseToTray->setCheckable(true);
    m_actCloseToTray->setChecked(settings().value(QStringLiteral("closeToTray"), true).toBool());
    m_actCloseToTray->setVisible(false); // enableTray()
    connect(m_actCloseToTray, &QAction::toggled, this,
            [](bool on) { settings().setValue(QStringLiteral("closeToTray"), on); });
    a = file->addAction(QStringLiteral("Exit"), this, &MainWindow::exitApp);
    a->setShortcut(QKeySequence(Qt::CTRL + Qt::Key_Q));
    QMenu *tools = menuBar()->addMenu(QStringLiteral("&Tools"));
    a = tools->addAction(QStringLiteral("Refresh list"), this, &MainWindow::refresh);
    a->setShortcut(QKeySequence::Refresh);
    m_actFormat = tools->addAction(QStringLiteral("Format partition as HFS+…"), this, &MainWindow::formatSelected);
    m_actRename = tools->addAction(QStringLiteral("Rename volume…"), this, &MainWindow::renameVolume);
    m_actRename->setShortcut(QKeySequence(Qt::Key_F2));
    m_actJournal = tools->addAction(QStringLiteral("Enable journal…"), this, &MainWindow::toggleJournal);
    tools->addSeparator();
    m_actCheck = tools->addAction(QStringLiteral("Check volume…"), this, &MainWindow::checkSelected);
    m_actRepair = tools->addAction(QStringLiteral("Check and repair volume…"), this, &MainWindow::repairSelected);
    m_actUndo = tools->addAction(QStringLiteral("Undo replay / repair…"), this, &MainWindow::undoReplay);
    tools->addSeparator();
    tools->addAction(QStringLiteral("Open log folder"), this, &MainWindow::openLogFolder);
    QMenu *help = menuBar()->addMenu(QStringLiteral("&Help"));
    a = help->addAction(QStringLiteral("About Pandata HFS Mount"), this, &MainWindow::about);
    a->setShortcut(QKeySequence::HelpContents);
    help->addAction(QStringLiteral("Licenses…"), this, [this] { showLicensesDialog(this); });
    help->addSeparator();
    help->addAction(QStringLiteral("Contact Pandata (info@pandata.com.pl)"), this, [] {
        QDesktopServices::openUrl(QUrl(QStringLiteral("mailto:info@pandata.com.pl")));
    });
    help->addAction(QStringLiteral("Open log folder"), this, &MainWindow::openLogFolder);
    help->addSeparator();
    help->addAction(QStringLiteral("About Qt"), qApp, &QApplication::aboutQt);

    auto *central = new QWidget;
    central->setObjectName(QStringLiteral("central"));
    auto *lay = new QVBoxLayout(central);
    lay->setContentsMargins(14, 10, 14, 10);
    lay->setSpacing(10);

    // Hero strip: title + tagline on a gradient (theme.cpp: #hero)
    auto *hero = new QWidget;
    hero->setObjectName(QStringLiteral("hero"));
    hero->setAttribute(Qt::WA_StyledBackground);
    auto *hl = new QHBoxLayout(hero);
    hl->setContentsMargins(18, 12, 18, 12);
    auto *heroTitle = new QLabel(QStringLiteral("Pandata HFS Mount"));
    heroTitle->setObjectName(QStringLiteral("heroTitle"));
    auto *heroTag = new QLabel(QStringLiteral("Your Mac disks, right here in Explorer  \u00b7  by Pandata"));
    heroTag->setObjectName(QStringLiteral("heroTag"));
    auto *heroVer = new QLabel(QStringLiteral("v" PANDATA_HFSMOUNT_VERSION_STR));
    heroVer->setObjectName(QStringLiteral("heroVer"));
    auto *heroText = new QVBoxLayout;
    heroText->setSpacing(0);
    heroText->addWidget(heroTitle);
    heroText->addWidget(heroTag);
    // logo (its face is filled white, so it reads on the gradient)
    auto *heroLogo = new QLabel;
    heroLogo->setObjectName(QStringLiteral("heroLogo"));
    heroLogo->setPixmap(QIcon(QStringLiteral(":/icon/icon_128.png")).pixmap(48, 48));
    hl->addWidget(heroLogo);
    hl->addSpacing(6);
    hl->addLayout(heroText);
    hl->addStretch(1);
    hl->addWidget(heroVer, 0, Qt::AlignTop);
    lay->addWidget(hero);

    // Devices
    m_tree = new QTreeWidget;
    m_tree->setColumnCount(ColCount);
    m_tree->setHeaderLabels({QStringLiteral("Device / partition"), QStringLiteral("Size"),
                             QStringLiteral("Volume"), QStringLiteral("Format"),
                             QStringLiteral("State"), QStringLiteral("Mounted")});
    m_tree->setRootIsDecorated(true);
    m_tree->setUniformRowHeights(true);
    m_tree->setAlternatingRowColors(false);
    m_tree->setIconSize(QSize(18, 18));
    m_tree->header()->setStretchLastSection(false);
    m_tree->header()->setSectionResizeMode(ColName, QHeaderView::Interactive);
    m_tree->header()->setSectionResizeMode(ColState, QHeaderView::Stretch);
    m_tree->setColumnWidth(ColName, 400);
    m_tree->setColumnWidth(ColSize, 85);
    m_tree->setColumnWidth(ColVolume, 170);
    m_tree->setColumnWidth(ColFormat, 150);
    m_tree->setColumnWidth(ColMount, 120);
    connect(m_tree, &QTreeWidget::itemSelectionChanged, this, &MainWindow::updateActions);
    connect(m_tree, &QTreeWidget::itemDoubleClicked, this, [this] {
        const SourceInfo *s;
        const PartRow *r;
        if (!current(&s, &r) || !r)
            return;
        const MountManager::Mount *m = m_mounts->find(s->path, r->mountKey());
        if (m && m->state == MountManager::Mounted)
            openExplorer();
        else if (!m && r->mountable())
            mountSelected(false);
    });

    // Warning banner (dirty journal etc.)
    auto *bannerBox = new QWidget;
    bannerBox->setObjectName(QStringLiteral("bannerBox"));
    bannerBox->setAttribute(Qt::WA_StyledBackground);
    auto *bl = new QHBoxLayout(bannerBox);
    bl->setContentsMargins(6, 6, 10, 6);
    m_banner = new QLabel;
    m_banner->setObjectName(QStringLiteral("banner"));
    m_banner->setWordWrap(true);
    m_banner->setMargin(8);
    m_replayBtn = new QPushButton(QStringLiteral("Replay journal and\nmount read-write…"));
    m_replayBtn->setObjectName(QStringLiteral("replayBtn"));
    connect(m_replayBtn, &QPushButton::clicked, this, &MainWindow::replayAndMount);
    m_repairBtn = new QPushButton(QStringLiteral("Check and\nrepair…"));
    m_repairBtn->setObjectName(QStringLiteral("repairBtn"));
    connect(m_repairBtn, &QPushButton::clicked, this, &MainWindow::repairSelected);
    bl->addWidget(m_banner, 1);
    bl->addWidget(m_replayBtn);
    bl->addWidget(m_repairBtn);

    // Mount controls
    auto *mountBox = new QGroupBox(QStringLiteral("Mount"));
    auto *ml = new QHBoxLayout(mountBox);
    ml->addWidget(new QLabel(QStringLiteral("Drive letter:")));
    m_letter = new QComboBox;
    m_letter->setMinimumContentsLength(6);
    connect(m_letter, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this] {
        settings().setValue(QStringLiteral("letter"), m_letter->currentData().toString());
    });
    ml->addWidget(m_letter);
    ml->addSpacing(12);
    ml->addWidget(new QLabel(QStringLiteral("Owner of new files (uid:gid):")));
    m_owner = new QLineEdit(settings().value(QStringLiteral("owner"), QStringLiteral("501:80")).toString());
    m_owner->setValidator(new QRegularExpressionValidator(QRegularExpression(QStringLiteral("\\d{1,10}:\\d{1,10}")), m_owner));
    m_owner->setMaximumWidth(110);
    m_owner->setToolTip(QStringLiteral("Owner of files and folders created while writing (and of the root "
                                       "when formatting).\n501:80 — the first macOS user : group admin.\n"
                                       "99:99 — \"unknown\" (on a Mac it matches any user)."));
    connect(m_owner, &QLineEdit::textChanged, this, [this] {
        if (ownerValid())
            settings().setValue(QStringLiteral("owner"), ownerText());
        updateActions();
    });
    ml->addWidget(m_owner);
    ml->addStretch(1);
    m_mountRo = new QPushButton(QStringLiteral("Mount read-only"));
    m_mountRw = new QPushButton(QStringLiteral("Mount read-write"));
    m_unmount = new QPushButton(QStringLiteral("Unmount"));
    m_explore = new QPushButton(QStringLiteral("Open"));
    m_mountRo->setObjectName(QStringLiteral("mountRo"));
    m_mountRw->setObjectName(QStringLiteral("mountRw"));
    m_unmount->setObjectName(QStringLiteral("unmount"));
    m_explore->setObjectName(QStringLiteral("explore"));
    m_mountRo->setIcon(style()->standardIcon(QStyle::SP_DialogOpenButton));
    m_mountRw->setIcon(style()->standardIcon(QStyle::SP_DialogSaveButton));
    m_unmount->setIcon(style()->standardIcon(QStyle::SP_MediaStop));
    m_explore->setIcon(style()->standardIcon(QStyle::SP_DirOpenIcon));
    connect(m_mountRo, &QPushButton::clicked, this, [this] { mountSelected(false); });
    connect(m_mountRw, &QPushButton::clicked, this, [this] { mountSelected(true); });
    connect(m_unmount, &QPushButton::clicked, this, &MainWindow::unmountSelected);
    connect(m_explore, &QPushButton::clicked, this, &MainWindow::openExplorer);
    for (QPushButton *b : {m_mountRo, m_mountRw, m_unmount, m_explore})
        ml->addWidget(b);

    auto *toolsRow = new QHBoxLayout;
    m_refreshBtn = new QPushButton(QStringLiteral("Refresh"));
    auto *openBtn = new QPushButton(QStringLiteral("Open image…"));
    m_format = new QPushButton(QStringLiteral("Format partition as HFS+…"));
    m_refreshBtn->setIcon(style()->standardIcon(QStyle::SP_BrowserReload));
    openBtn->setIcon(style()->standardIcon(QStyle::SP_FileIcon));
    m_format->setIcon(style()->standardIcon(QStyle::SP_DriveHDIcon));
    m_format->setObjectName(QStringLiteral("format"));
    m_rename = new QPushButton(QStringLiteral("Rename volume…"));
    m_rename->setIcon(style()->standardIcon(QStyle::SP_FileDialogDetailedView));
    connect(m_rename, &QPushButton::clicked, this, &MainWindow::renameVolume);
    connect(m_refreshBtn, &QPushButton::clicked, this, &MainWindow::refresh);
    connect(openBtn, &QPushButton::clicked, this, &MainWindow::openImage);
    connect(m_format, &QPushButton::clicked, this, &MainWindow::formatSelected);
    settings().remove(QStringLiteral("showAll")); // the disk filter is gone: every disk is listed
    toolsRow->addWidget(m_refreshBtn);
    toolsRow->addWidget(openBtn);
    toolsRow->addStretch(1);
    toolsRow->addWidget(m_rename);
    toolsRow->addWidget(m_format);

    auto *top = new QWidget;
    auto *tl = new QVBoxLayout(top);
    tl->setContentsMargins(0, 0, 0, 0);
    tl->addLayout(toolsRow);
    tl->addWidget(m_tree, 1);
    tl->addWidget(bannerBox);
    tl->addWidget(mountBox);

    m_log = new QPlainTextEdit;
    m_log->setObjectName(QStringLiteral("log"));
    m_log->setReadOnly(true);
    m_log->setMaximumBlockCount(3000);
    m_log->setFont(QFontDatabase::systemFont(QFontDatabase::FixedFont));
    m_log->setLineWrapMode(QPlainTextEdit::NoWrap);

    auto *split = new QSplitter(Qt::Vertical);
    split->addWidget(top);
    split->addWidget(m_log);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 1);
    lay->addWidget(split);
    setCentralWidget(central);

    m_statusMounts = new QLabel;
    statusBar()->addPermanentWidget(m_statusMounts);
    resize(1180, 760);
    updateLetters();
    updateActions();
}

// ---------------------------------------------------------------- scanning

bool MainWindow::scanning() const { return m_scan.isRunning(); }

void MainWindow::refresh()
{
    if (m_scan.isRunning()) {
        m_rescanQueued = true;
        return;
    }
    statusBar()->showMessage(QStringLiteral("Looking for disks and volumes…"));
    m_refreshBtn->setEnabled(false);
    const QStringList images = m_images;
    m_scan.setFuture(QtConcurrent::run([images] { return scanSources(images); }));
}

void MainWindow::onScanFinished()
{
    const Selection sel = selection();
    QVector<SourceInfo> fresh = m_scan.result();
    // Messages about new problems only once per scan result, not on every redraw.
    for (const SourceInfo &s : fresh) {
        const SourceInfo *old = nullptr;
        for (const SourceInfo &o : m_sources)
            if (o.key() == s.key())
                old = &o;
        if (old && old->warnings == s.warnings && old->error == s.error)
            continue;
        const QString op = s.kind == SourceInfo::Disk ? QStringLiteral("scan disk%1").arg(s.diskNumber)
                                                      : QStringLiteral("scan ") + QFileInfo(s.path).fileName();
        if (!s.error.isEmpty() && s.kind == SourceInfo::Image)
            logError(op, s.error);
        for (const QString &w : s.warnings)
            logWarn(op, w);
    }
    QVector<MountedAt> mounted;
    for (const MountManager::Mount *m : m_mounts->mounts())
        mounted.push_back({m->req.source, m->req.offset});
    keepMountedRows(fresh, m_sources, mounted);
    m_sources = fresh;
    rebuildTree();
    select(sel);
    // The selected row may be the same one with new data (e.g. clean after a repair): the
    // banner and the buttons follow the data, not only selection changes.
    updateActions();
    m_refreshBtn->setEnabled(true);
    int vols = 0;
    for (const SourceInfo &s : m_sources)
        for (const PartRow &r : s.rows)
            vols += r.hasVolume;
    statusBar()->showMessage(QStringLiteral("HFS+/HFSX volumes found: %1").arg(vols), 5000);
    updateLetters();

    if (m_pendingRw.active) {
        m_pendingRw.active = false;
        for (const SourceInfo &s : m_sources) {
            if (s.path.compare(m_pendingRw.path, Qt::CaseInsensitive) != 0)
                continue;
            for (const PartRow &r : s.rows) {
                if (!r.hasVolume || r.vol.offset != m_pendingRw.offset)
                    continue;
                QString why;
                if (canMountRw(s, r, &why))
                    mount(s, r, true);
                else
                    QMessageBox::warning(this, windowTitle(),
                                         QStringLiteral("The journal was replayed, but the volume cannot be mounted read-write: %1.").arg(why));
            }
        }
    }
    if (m_rescanQueued) {
        m_rescanQueued = false;
        refresh();
    }
}

QString MainWindow::rowLabel(const SourceInfo &s, const PartRow &r) const
{
    QString l = s.kind == SourceInfo::Disk ? QStringLiteral("disk%1").arg(s.diskNumber)
                                           : QFileInfo(s.path).fileName();
    if (r.index)
        l += QStringLiteral("p%1").arg(r.index);
    if (r.hasVolume && !r.vol.name.isEmpty())
        l += QStringLiteral(" \"%1\"").arg(r.vol.name);
    return l;
}

void MainWindow::rebuildTree()
{
    m_tree->clear();
    // Images first, then disks (all of them: nothing is filtered out).
    QVector<int> order;
    for (int si = 0; si < m_sources.size(); ++si)
        if (m_sources[si].kind == SourceInfo::Image)
            order << si;
    for (int si = 0; si < m_sources.size(); ++si)
        if (m_sources[si].kind == SourceInfo::Disk)
            order << si;
    for (int si : order) {
        const SourceInfo &s = m_sources[si];
        auto *top = new QTreeWidgetItem(m_tree);
        top->setText(ColName, s.title());
        top->setData(ColName, Qt::UserRole, si);
        top->setData(ColName, Qt::UserRole + 1, -1);
        top->setText(ColSize, humanSize(s.size));
        QFont bold = top->font(ColName);
        bold.setBold(true);
        top->setFont(ColName, bold);
        top->setIcon(ColName, style()->standardIcon(s.kind == SourceInfo::Image ? QStyle::SP_DriveCDIcon
                                                    : s.removable || s.bus == QLatin1String("USB")
                                                        ? QStyle::SP_DriveFDIcon
                                                        : QStyle::SP_DriveHDIcon));
        top->setToolTip(ColName, s.path + (s.container.isEmpty() ? QString() : QStringLiteral("\nformat: ") + s.container) +
                                     (s.warnings.isEmpty() ? QString() : QLatin1Char('\n') + s.warnings.join(QLatin1Char('\n'))));
        if (!s.scheme.isEmpty() || !s.container.isEmpty())
            top->setText(ColFormat, s.container.isEmpty() ? s.scheme
                                    : s.scheme.isEmpty() ? s.container
                                                         : s.container + QStringLiteral(", ") + s.scheme);
        if (!s.container.isEmpty())
            top->setToolTip(ColFormat, s.container + (s.readOnlyContainer ? QStringLiteral(" (read-only)") : QString()));
        if (!s.error.isEmpty()) {
            top->setText(ColState, s.error);
        } else if (!s.warnings.isEmpty()) {
            top->setText(ColState, s.warnings.first());
            top->setBackground(ColState, kYellow);
            top->setToolTip(ColState, s.warnings.join(QLatin1Char('\n')));
        }
        if (s.system)
            top->setForeground(ColName, QColor(110, 110, 110));
        bool anyHfs = false;
        for (int ri = 0; ri < s.rows.size(); ++ri) {
            const PartRow &r = s.rows[ri];
            auto *it = new QTreeWidgetItem(top);
            it->setData(ColName, Qt::UserRole, si);
            it->setData(ColName, Qt::UserRole + 1, ri);
            QString name = r.index ? QStringLiteral("Partition %1").arg(r.index)
                                   : (r.wholeDevice ? (s.kind == SourceInfo::Image ? QStringLiteral("Whole image") : QStringLiteral("Whole disk"))
                                                    : QStringLiteral("Volume @%1").arg(r.vol.offset));
            if (!r.partName.isEmpty())
                name += QStringLiteral(" (%1)").arg(r.partName);
            it->setText(ColName, name);
            it->setIcon(ColName, style()->standardIcon(r.hasVolume ? QStyle::SP_DirIcon : QStyle::SP_FileIcon));
            it->setToolTip(ColName, QStringLiteral("start %1, length %2 bytes\ntype: %3")
                                        .arg(r.offset).arg(r.length).arg(r.typeName));
            it->setText(ColSize, humanSize(r.hasVolume ? r.vol.size : r.length));
            const MountManager::Mount *m = r.mountable() ? m_mounts->find(s.path, r.mountKey()) : nullptr;
            if (r.hasVolume) {
                anyHfs = true;
                const VolumeInfo &v = r.vol;
                it->setText(ColVolume, v.name.isEmpty() ? QStringLiteral("—") : v.name);
                QFont f = it->font(ColVolume);
                f.setBold(true);
                it->setFont(ColVolume, f);
                QString fmt = v.hfsx ? QStringLiteral("HFSX") : QStringLiteral("HFS+");
                fmt += v.caseSensitive ? QStringLiteral(", case-sensitive") : QStringLiteral(", case-insensitive");
                if (v.inWrapper)
                    fmt += QStringLiteral(" (in an HFS wrapper)");
                it->setText(ColFormat, fmt);
                int sev = 0;
                QString state = healthText(v, &sev);
                if (m && m->writeFailed) {
                    state = QStringLiteral("write error: switched to read-only, unmount it");
                    sev = 2;
                } else if (r.stale) {
                    state = QStringLiteral("not readable at the last scan (still mounted)");
                    sev = 1;
                } else if (m && m->req.rw) {
                    state = QStringLiteral("in use (mounted read-write)");
                    sev = 0;
                } else if (sev == 0) {
                    state += QStringLiteral(", ") + humanSize(v.freeBytes) + QStringLiteral(" free");
                }
                if (!r.hfsType && r.index)
                    state += QStringLiteral("; partition type is not Apple HFS (") + r.typeName + QLatin1Char(')');
                if (s.readOnlyContainer && !(m && m->req.rw))
                    state += QStringLiteral("; read-only (") + s.readOnlyWhy + QLatin1Char(')');
                it->setText(ColState, state);
                it->setToolTip(ColState, state + (v.haveHealth ? QStringLiteral("\n") + QString::fromStdString(v.health.describe()) : QString()));
                if (sev)
                    it->setBackground(ColState, sev == 1 ? kYellow : kRed);
            } else {
                it->setText(ColVolume, r.winVolumes.isEmpty() ? QString() : r.winVolumes.join(QStringLiteral("; ")));
                it->setText(ColFormat, r.typeName);
                it->setForeground(ColName, QColor(110, 110, 110));
                if (r.truncated)
                    it->setText(ColState, QStringLiteral("partition extends past the end of the device"));
            }
            if (m) {
                QString t;
                switch (m->state) {
                case MountManager::Starting: t = QStringLiteral("mounting…"); break;
                case MountManager::Mounted:
                    t = m->mountPoint + (writing(*m) ? QStringLiteral(" (read-write)") : QStringLiteral(" (read-only)"));
                    break;
                case MountManager::Unmounting: t = QStringLiteral("unmounting…"); break;
                }
                it->setText(ColMount, t);
                it->setBackground(ColMount, m->writeFailed ? kRed : kGreen);
            }
        }
        // Every disk is listed; only the ones of interest start expanded, so disks with
        // just Windows volumes stay one line each.
        top->setExpanded(anyHfs || m_mounts->anyOn(s.path) || worthExpanding(s));
    }
}

// Expanded by default: images, HFS+ volumes, partitions without a Windows file system (to be
// formatted), removable / USB disks, disks that cannot be read. Not the Windows system disk.
bool MainWindow::worthExpanding(const SourceInfo &s)
{
    if (s.kind == SourceInfo::Image)
        return true;
    if (s.system)
        return false;
    if (!s.error.isEmpty() || s.removable || s.bus == QLatin1String("USB"))
        return true;
    for (const PartRow &r : s.rows) {
        if (r.hasVolume || r.wholeDevice)
            return true;
        const bool service = r.typeName.contains(QLatin1String("reserved"), Qt::CaseInsensitive) ||
                             r.typeName.contains(QLatin1String("EFI"), Qt::CaseInsensitive) ||
                             r.typeName.contains(QLatin1String("recovery"), Qt::CaseInsensitive);
        if (!r.winFs && !service)
            return true;
    }
    return false;
}

MainWindow::Selection MainWindow::selection() const
{
    Selection sel;
    const QList<QTreeWidgetItem *> items = m_tree->selectedItems();
    if (items.isEmpty())
        return sel;
    const int si = items.first()->data(ColName, Qt::UserRole).toInt();
    const int ri = items.first()->data(ColName, Qt::UserRole + 1).toInt();
    if (si < 0 || si >= m_sources.size())
        return sel;
    sel.path = m_sources[si].path;
    sel.row = ri;
    if (ri >= 0 && ri < m_sources[si].rows.size()) {
        const PartRow &r = m_sources[si].rows[ri];
        sel.offset = r.hasVolume ? r.vol.offset : r.offset;
        sel.index = r.index;
    }
    return sel;
}

void MainWindow::select(const Selection &sel)
{
    if (sel.path.isEmpty())
        return;
    for (int i = 0; i < m_tree->topLevelItemCount(); ++i) {
        QTreeWidgetItem *top = m_tree->topLevelItem(i);
        const int si = top->data(ColName, Qt::UserRole).toInt();
        if (m_sources[si].path.compare(sel.path, Qt::CaseInsensitive) != 0)
            continue;
        if (sel.row < 0) {
            m_tree->setCurrentItem(top);
            return;
        }
        for (int c = 0; c < top->childCount(); ++c) {
            QTreeWidgetItem *it = top->child(c);
            const PartRow &r = m_sources[si].rows[it->data(ColName, Qt::UserRole + 1).toInt()];
            if ((r.hasVolume ? r.vol.offset : r.offset) == sel.offset && r.index == sel.index) {
                m_tree->setCurrentItem(it);
                return;
            }
        }
        m_tree->setCurrentItem(top);
        return;
    }
}

bool MainWindow::current(const SourceInfo **s, const PartRow **r) const
{
    *s = nullptr;
    *r = nullptr;
    const QList<QTreeWidgetItem *> items = m_tree->selectedItems();
    if (items.isEmpty())
        return false;
    const int si = items.first()->data(ColName, Qt::UserRole).toInt();
    const int ri = items.first()->data(ColName, Qt::UserRole + 1).toInt();
    if (si < 0 || si >= m_sources.size())
        return false;
    *s = &m_sources[si];
    if (ri >= 0 && ri < m_sources[si].rows.size())
        *r = &m_sources[si].rows[ri];
    return true;
}

// ---------------------------------------------------------------- state of the controls

QString MainWindow::ownerText() const { return m_owner->text().trimmed(); }

bool MainWindow::ownerValid() const
{
    const QStringList p = ownerText().split(QLatin1Char(':'));
    if (p.size() != 2)
        return false;
    for (const QString &x : p) {
        bool ok = false;
        const qulonglong v = x.toULongLong(&ok);
        if (!ok || x.isEmpty() || v >= 0xFFFFFFFFull)
            return false;
    }
    return true;
}

bool MainWindow::busy() const { return m_tool && m_tool->running(); }

void MainWindow::updateLetters()
{
    const QString cur = m_letter->currentData().toString().isEmpty()
                            ? settings().value(QStringLiteral("letter"), QStringLiteral("*")).toString()
                            : m_letter->currentData().toString();
    m_letter->blockSignals(true);
    m_letter->clear();
    m_letter->addItem(QStringLiteral("Auto"), QStringLiteral("*"));
    const DWORD used = GetLogicalDrives();
    for (int i = 3; i < 26; ++i) // from D:
        if (!(used & (1u << i))) {
            const QString l = QString(QChar('A' + i)) + QLatin1Char(':');
            m_letter->addItem(l, l);
        }
    int idx = m_letter->findData(cur);
    m_letter->setCurrentIndex(idx < 0 ? 0 : idx);
    m_letter->blockSignals(false);
}

void MainWindow::updateActions()
{
    const SourceInfo *s;
    const PartRow *r;
    current(&s, &r);
    const MountManager::Mount *m = (r && r->mountable()) ? m_mounts->find(s->path, r->mountKey()) : nullptr;
    const bool hasVol = r && r->hasVolume;
    const bool canMount = r && r->mountable(); // an HFS+ row
    const bool idle = !busy() && !m_quitting;
    QString whyRw, whyFmt, whyReplay;
    const bool rwOk = canMount && canMountRw(*s, *r, &whyRw);
    const bool fmtOk = r && canFormat(*s, *r, &whyFmt);
    const bool replayOk = hasVol && canReplay(*s, *r, &whyReplay);

    m_mountRo->setEnabled(idle && canMount && !m && m_winFspOk);
    m_mountRw->setEnabled(idle && rwOk && !m && m_winFspOk && ownerValid());
    QString whyNotRw = whyRw;
    if (!hasVol && canMount)
        canMountRw(*s, *r, &whyNotRw);
    m_mountRw->setToolTip(!canMount ? QString() : !rwOk ? QStringLiteral("Not possible: ") + whyNotRw
                          : !ownerValid() ? QStringLiteral("Invalid owner uid:gid") : QString());
    m_unmount->setEnabled(m && m->state != MountManager::Unmounting);
    m_explore->setEnabled(m && m->state == MountManager::Mounted);
    const bool fmtEnabled = idle && fmtOk && !(s && m_mounts->anyOn(s->path) && s->kind == SourceInfo::Image) &&
                            !(r && r->hasVolume && m) && ownerValid();
    m_format->setEnabled(fmtEnabled);
    m_actFormat->setEnabled(fmtEnabled);
    m_format->setToolTip(r && !fmtOk ? QStringLiteral("Not possible: ") + whyFmt : QString());
    m_actCloseImage->setEnabled(s && s->kind == SourceInfo::Image && !m_mounts->anyOn(s->path));
    m_actUndo->setEnabled(idle && hasVol && !m);
    QString whyRepair;
    const bool repairOk = hasVol && canRepair(*s, *r, &whyRepair);
    // check: reading while mounted read-write would see a moving target
    m_actCheck->setEnabled(idle && hasVol && !r->stale && !(m && m->req.rw));
    m_actRepair->setEnabled(idle && repairOk && !m);
    m_actRepair->setToolTip(hasVol && !repairOk ? QStringLiteral("Not possible: ") + whyRepair : QString());
    // Rename: unmounted and writable (pandata-hfsmount label), or mounted read-write (through the driver)
    const bool mountedRw = m && m->state == MountManager::Mounted && writing(*m);
    const bool renameOk = idle && hasVol && ((!m && rwOk) || mountedRw);
    m_rename->setEnabled(renameOk);
    m_actRename->setEnabled(renameOk);
    m_rename->setToolTip(!hasVol ? QStringLiteral("Select an HFS+ volume")
                         : renameOk ? QStringLiteral("Change the volume name (label) shown in Explorer and on a Mac (F2)")
                         : m ? QStringLiteral("Not possible: mounted read-only — unmount it or mount it read-write")
                             : QStringLiteral("Not possible: ") + whyRw);
    // Journal on / off: unmounted, clean, writable (the same conditions as a read-write mount)
    const bool journaled = hasVol && r->vol.haveHealth && r->vol.health.journaled;
    const bool journalOk = idle && hasVol && !m && rwOk;
    m_actJournal->setText(journaled ? QStringLiteral("Disable journal…") : QStringLiteral("Enable journal…"));
    m_actJournal->setEnabled(journalOk);
    m_actJournal->setToolTip(!hasVol ? QString()
                             : m ? QStringLiteral("Not possible: unmount the volume first")
                             : !rwOk ? QStringLiteral("Not possible: ") + whyNotRw
                                     : QString());
    m_letter->setEnabled(canMount && !m);
    if (!m_winFspOk)
        m_mountRo->setToolTip(QStringLiteral("WinFsp is not installed"));

    // Banner
    QString text;
    int sev = 0;
    if (!m_winFspOk) {
        text = QStringLiteral("WinFsp is not installed: mounting is unavailable. Install WinFsp 2.x "
                              "(https://winfsp.dev) and restart the program.");
        sev = 2;
    } else if (m && m->writeFailed) {
        text = QStringLiteral("<b>A write error switched this volume to read-only.</b> Unmount it, check the "
                              "disk, cable and power, press Refresh, then check the volume state before "
                              "writing again.");
        sev = 2;
    } else if (hasVol && r->stale) {
        text = QStringLiteral("<b>The disk could not be read at the last scan</b>; the volume is still "
                              "mounted. Press Refresh to scan again, or unmount it.");
        sev = 1;
    } else if (hasVol && !(m && m->req.rw)) {
        healthText(r->vol, &sev);
        const hfs::VolumeHealth &h = r->vol.health;
        if (sev && r->vol.haveHealth && h.replayable()) {
            text = h.journal == hfs::JournalState::Pending
                       ? QStringLiteral("<b>The volume journal has not been replayed</b>: the volume was not "
                                        "cleanly unmounted (unplugged, power loss, kernel panic). It mounts "
                                        "<b>read-only</b>: the journal is applied in memory and nothing is "
                                        "written to the media. To write, replay the journal on the media.")
                       : QStringLiteral("<b>The volume was not cleanly unmounted</b> (the journal is empty). It "
                                        "mounts read-only; to write, the volume has to be marked clean "
                                        "(journal replay).");
        } else if (sev && repairOk) {
            text = QStringLiteral("<b>Read-only:</b> ") + healthText(r->vol).toHtmlEscaped() +
                   QStringLiteral(". It can be checked and repaired here (a backup of every changed area is "
                                  "saved first).");
        } else if (sev) {
            text = QStringLiteral("<b>Read-only:</b> ") + healthText(r->vol).toHtmlEscaped() +
                   QStringLiteral(". Check the volume on a Mac (Disk Utility → First Aid / fsck_hfs)") +
                   (whyRepair.isEmpty() ? QString() : QStringLiteral("; repair here: ") + whyRepair.toHtmlEscaped()) +
                   QLatin1Char('.');
        } else if (s->kind == SourceInfo::Disk && !r->vol.health.journaled) {
            text = QStringLiteral("Volume without a journal: it can be written, but if the disk is unplugged "
                                  "while writing, up to the last second of work is lost and the volume needs a "
                                  "repair here (Tools → Check and repair volume…). Unmount before unplugging.");
            sev = 1;
        }
    }
    m_banner->setText(text);
    // theme.cpp: #bannerBox[sev="warn"|"error"]
    QWidget *box = m_banner->parentWidget();
    const QString sevName = sev >= 2 ? QStringLiteral("error") : QStringLiteral("warn");
    if (box->property("sev").toString() != sevName) {
        box->setProperty("sev", sevName);
        box->style()->unpolish(box);
        box->style()->polish(box);
    }
    box->setVisible(!text.isEmpty());
    m_replayBtn->setVisible(replayOk && !m);
    m_replayBtn->setEnabled(idle && ownerValid() && m_winFspOk);
    // a dirty volume a replay cannot clean: offer the repair in the banner
    m_repairBtn->setVisible(!text.isEmpty() && hasVol && !replayOk && repairOk && !m && sev > 0 &&
                            r->vol.haveHealth && !r->vol.health.clean());
    m_repairBtn->setEnabled(idle);
}

void MainWindow::onMountsChanged()
{
    // Release disk guards of finished mounts.
    for (auto it = m_guardedDisk.begin(); it != m_guardedDisk.end();) {
        if (!m_mounts->byId(it.key())) {
            m_guard->release(it.value());
            it = m_guardedDisk.erase(it);
        } else {
            ++it;
        }
    }
    const Selection sel = selection();
    rebuildTree();
    select(sel);
    updateLetters();
    updateActions();
    QStringList mp;
    for (const MountManager::Mount *m : m_mounts->mounts())
        if (m->state == MountManager::Mounted)
            mp << m->mountPoint + (writing(*m) ? QStringLiteral(" RW") : QStringLiteral(" RO"));
    m_statusMounts->setText(mp.isEmpty() ? QStringLiteral("No volumes mounted")
                                         : QStringLiteral("Mounted: ") + mp.join(QStringLiteral(", ")));
    updateTray();
    if (m_quitting && m_mounts->count() == 0)
        QTimer::singleShot(0, this, &QWidget::close);
}

void MainWindow::appendLog(int level, const QString &line)
{
    QString color;
    // on the dark console of theme.cpp (#log)
    if (level == int(LogLevel::Error))
        color = QStringLiteral("#ff7a90");
    else if (level == int(LogLevel::Warn))
        color = QStringLiteral("#ffd166");
    if (color.isEmpty())
        m_log->appendPlainText(line);
    else
        m_log->appendHtml(QStringLiteral("<span style='color:%1'>%2</span>").arg(color, line.toHtmlEscaped()));
}

// ---------------------------------------------------------------- actions

void MainWindow::mountSelected(bool rw)
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->mountable())
        return;
    mount(*s, *r, rw);
}

void MainWindow::mount(const SourceInfo &s, const PartRow &r, bool rw)
{
    if (m_mounts->find(s.path, r.mountKey()))
        return;
    QString why;
    if (rw && !canMountRw(s, r, &why)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Cannot mount read-write: %1.").arg(why));
        return;
    }
    if (rw && !ownerValid()) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Invalid owner of new files: expected uid:gid, for example 501:80."));
        return;
    }
    // Stage 14: a disk volume without a journal is written too (the banner says what an unplug
    // means); pandata-hfsmount checks it before the first write.
    const bool unjournaled = rw && writesUnjournaled(s, r);
    if (unjournaled)
        logInfo(QStringLiteral("mount ") + rowLabel(s, r), QStringLiteral("read-write without a journal"));
    MountRequest req;
    req.source = s.path;
    req.label = rowLabel(s, r);
    req.diskNumber = s.diskNumber;
    req.sectorSize = s.sectorSize;
    req.offset = r.mountKey();
    req.letter = m_letter->currentData().toString();
    // "Auto" letter selected but the chosen letter got taken meanwhile: WinFsp reports it.
    req.rw = rw;
    req.owner = ownerText();
    req.unjournaled = unjournaled;
    m_mounts->mount(req);
}

void MainWindow::unmountSelected()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->mountable())
        return;
    if (const MountManager::Mount *m = m_mounts->find(s->path, r->mountKey()))
        m_mounts->unmount(m->id);
}

void MainWindow::openExplorer()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->mountable())
        return;
    const MountManager::Mount *m = m_mounts->find(s->path, r->mountKey());
    if (m && !m->mountPoint.isEmpty())
        QDesktopServices::openUrl(QUrl::fromLocalFile(m->mountPoint + QLatin1Char('\\')));
}

QString MainWindow::backupDir() const
{
    return QDir::cleanPath(Logger::instance().dir() + QStringLiteral("/../replay-backups"));
}

void MainWindow::replayAndMount()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || busy())
        return;
    QString why;
    if (!canReplay(*s, *r, &why)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Journal replay is not possible: %1.").arg(why));
        return;
    }
    if (m_mounts->find(s->path, r->vol.offset)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Unmount the volume first."));
        return;
    }
    runReplay(*s, *r, false);
}

// Dry run (plan + in-memory check) -> confirmation -> replay with a backup -> rescan -> mount RW.
void MainWindow::runReplay(const SourceInfo &srcIn, const PartRow &rowIn, bool allowTruncate)
{
    // Copies: a rescan during the nested event loops below replaces m_sources.
    const SourceInfo s = srcIn;
    const PartRow r = rowIn;
    const QString path = s.path;
    const quint64 off = r.vol.offset;
    const QString label = rowLabel(s, r);
    const quint32 sector = s.sectorSize;
    QStringList args{QStringLiteral("replay"), path, QStringLiteral("-o"), QString::number(off)};
    if (allowTruncate)
        args << QStringLiteral("--allow-truncate");

    delete m_tool;
    m_tool = new ToolRun(QStringLiteral("replay ") + label, sector, this);
    QProgressDialog wait(QStringLiteral("Checking the journal of %1…").arg(label), QString(), 0, 0, this);
    wait.setWindowModality(Qt::WindowModal);
    wait.setMinimumDuration(300);
    wait.setCancelButton(nullptr);
    QEventLoop loop;
    connect(m_tool, &ToolRun::finished, &loop, &QEventLoop::quit);
    m_tool->start(args);
    updateActions();
    loop.exec();
    wait.close();
    const int dry = m_tool->exitCode();
    const QStringList dryOut = m_tool->lines();
    if (dry != 0) {
        const bool damaged = dryOut.join(QLatin1Char('\n')).contains(QLatin1String("--allow-truncate"));
        if (damaged && !allowTruncate) {
            QMessageBox box(QMessageBox::Warning, windowTitle(),
                            QStringLiteral("The journal of volume %1 is damaged.\n\nThe complete transactions up "
                                           "to the damage can be replayed and the rest discarded, as macOS does. "
                                           "The discarded changes will be lost.").arg(label),
                            QMessageBox::NoButton, this);
            box.setDetailedText(dryOut.join(QLatin1Char('\n')));
            QPushButton *go = box.addButton(QStringLiteral("Check with discarding"), QMessageBox::AcceptRole);
            box.addButton(QMessageBox::Cancel);
            box.exec();
            if (box.clickedButton() == go)
                runReplay(s, r, true);
            else
                updateActions();
            return;
        }
        QMessageBox box(QMessageBox::Critical, windowTitle(),
                        QStringLiteral("Journal replay is not possible.\n\n") + explainFailure(dryOut),
                        QMessageBox::Ok, this);
        box.setDetailedText(dryOut.join(QLatin1Char('\n')));
        box.exec();
        updateActions();
        return;
    }

    QDir().mkpath(backupDir());
    const QString backup = QDir::toNativeSeparators(QDir(backupDir()).absoluteFilePath(
        QStringLiteral("replay-%1-%2.hfsjbak")
            .arg(QString(label).remove(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]"))),
                 QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")))));
    QString where = s.kind == SourceInfo::Disk
                        ? QStringLiteral("disk %1 (%2, S/N %3), partition %4").arg(s.diskNumber).arg(s.model, s.serial).arg(r.index)
                        : QStringLiteral("image %1").arg(s.path);
    QMessageBox box(QMessageBox::Warning, QStringLiteral("Journal replay"),
                    QStringLiteral("Replay the journal of volume \"%1\"?\n\n"
                                   "This WILL CHANGE DATA ON THE MEDIA: %2.\n\n"
                                   "The in-memory check passed. Before writing, every area that changes "
                                   "is saved to a backup:\n%3\n"
                                   "(to undo: Tools → Undo journal replay…).\n\n"
                                   "After the replay the volume will be mounted read-write.")
                        .arg(r.vol.name, where, backup),
                    QMessageBox::NoButton, this);
    box.setDetailedText(dryOut.join(QLatin1Char('\n')));
    QPushButton *go = box.addButton(QStringLiteral("Replay and mount"), QMessageBox::AcceptRole);
    QPushButton *cancel = box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(cancel);
    box.exec();
    if (box.clickedButton() != go) {
        logInfo(QStringLiteral("replay ") + label, QStringLiteral("cancelled by the user"));
        updateActions();
        return;
    }

    args << QStringLiteral("--yes") << QStringLiteral("--backup") << backup;
    QProgressDialog prog(QStringLiteral("Replaying the journal of %1…\nDo not disconnect the media.").arg(label), QString(), 0, 0, this);
    prog.setWindowModality(Qt::WindowModal);
    prog.setMinimumDuration(0);
    prog.setCancelButton(nullptr);
    QEventLoop loop2;
    connect(m_tool, &ToolRun::finished, &loop2, &QEventLoop::quit);
    m_tool->start(args);
    loop2.exec();
    prog.close();
    if (m_tool->exitCode() != 0) {
        QMessageBox err(QMessageBox::Critical, windowTitle(),
                        QStringLiteral("The journal replay failed.\n\n") + explainFailure(m_tool->lines()),
                        QMessageBox::Ok, this);
        err.setDetailedText(m_tool->output());
        err.exec();
        m_rescanTimer->start(100);
        updateActions();
        return;
    }
    logInfo(QStringLiteral("replay ") + label, QStringLiteral("journal replayed, backup: ") + backup);
    m_pendingRw.path = path;
    m_pendingRw.offset = off;
    m_pendingRw.active = true;
    updateActions();
    refresh();
}

void MainWindow::undoReplay()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->hasVolume || busy())
        return;
    if (m_mounts->find(s->path, r->vol.offset)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Unmount the volume first."));
        return;
    }
    const QString file = QFileDialog::getOpenFileName(this, QStringLiteral("Replay / repair backup"),
                                                      backupDir(), QStringLiteral("Backups (*.hfsjbak)"));
    if (file.isEmpty())
        return;
    const QString label = rowLabel(*s, *r);
    const auto b = QMessageBox::warning(
        this, windowTitle(),
        QStringLiteral("Write the saved areas from\n%1\nback to %2?\n\nThe volume will return to its state "
                       "before the journal replay or repair. Changes made after it will be corrupted — use "
                       "this only if the volume has not been mounted read-write since then.")
            .arg(file, label),
        QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Cancel);
    if (b != QMessageBox::Yes)
        return;
    delete m_tool;
    m_tool = new ToolRun(QStringLiteral("replay-undo ") + label, s->sectorSize, this);
    QEventLoop loop;
    connect(m_tool, &ToolRun::finished, &loop, &QEventLoop::quit);
    m_tool->start({QStringLiteral("replay-undo"), s->path, QDir::toNativeSeparators(file), QStringLiteral("--yes")});
    updateActions();
    loop.exec();
    if (m_tool->exitCode() == 0)
        QMessageBox::information(this, windowTitle(), QStringLiteral("The areas were restored from the backup."));
    else
        QMessageBox::critical(this, windowTitle(), QStringLiteral("The undo failed.\n\n") + explainFailure(m_tool->lines()));
    updateActions();
    refresh();
}

// ---------------------------------------------------------------- check / repair (stage 12)

void MainWindow::checkSelected()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->hasVolume || busy())
        return;
    const MountManager::Mount *m = m_mounts->find(s->path, r->vol.offset);
    if (m && m->req.rw) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("The volume is mounted read-write: unmount it first."));
        return;
    }
    runCheck(*s, *r, false);
}

void MainWindow::repairSelected()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->hasVolume || busy())
        return;
    QString why;
    if (!canRepair(*s, *r, &why)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("A repair is not possible: %1.").arg(why));
        return;
    }
    if (m_mounts->find(s->path, r->vol.offset)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Unmount the volume first."));
        return;
    }
    runCheck(*s, *r, true);
}

namespace {

QStringList jsonStrings(const QJsonValue &v)
{
    QStringList out;
    for (const QJsonValue &x : v.toArray())
        out << x.toString();
    return out;
}

} // namespace

// `pandata-hfsmount check --json`: the read-only check plus the repair plan (nothing is written).
void MainWindow::runCheck(const SourceInfo &srcIn, const PartRow &rowIn, bool repair)
{
    const SourceInfo s = srcIn; // copies: a rescan during the event loop replaces m_sources
    const PartRow r = rowIn;
    const QString label = rowLabel(s, r);
    delete m_tool;
    m_tool = new ToolRun(QStringLiteral("check ") + label, s.sectorSize, this);
    QProgressDialog wait(QStringLiteral("Checking volume %1…\nNothing is written.").arg(label), QString(), 0, 0, this);
    wait.setWindowModality(Qt::WindowModal);
    wait.setMinimumDuration(300);
    wait.setCancelButton(nullptr);
    QEventLoop loop;
    connect(m_tool, &ToolRun::finished, &loop, &QEventLoop::quit);
    m_tool->start({QStringLiteral("check"), s.path, QStringLiteral("-o"), QString::number(r.vol.offset),
                   QStringLiteral("--json")});
    updateActions();
    loop.exec();
    wait.close();
    QJsonObject j;
    for (const QString &l : m_tool->lines())
        if (l.startsWith(QLatin1Char('{'))) {
            j = QJsonDocument::fromJson(l.toUtf8()).object();
            break;
        }
    if (j.isEmpty()) {
        QMessageBox box(QMessageBox::Critical, windowTitle(),
                        QStringLiteral("The check of %1 could not run.\n\n").arg(label) + explainFailure(m_tool->lines()),
                        QMessageBox::Ok, this);
        box.setDetailedText(m_tool->output());
        box.exec();
        updateActions();
        return;
    }
    const QStringList problems = jsonStrings(j.value(QStringLiteral("problems")));
    const QStringList actions = jsonStrings(j.value(QStringLiteral("actions")));
    const QStringList damaged = jsonStrings(j.value(QStringLiteral("damaged")));
    const QStringList refusals = jsonStrings(j.value(QStringLiteral("refusals")));
    const QString checkError = j.value(QStringLiteral("checkError")).toString();
    const qint64 problemCount = qint64(j.value(QStringLiteral("problemCount")).toDouble());
    const bool nothing = j.value(QStringLiteral("nothingToDo")).toBool();
    const bool repairable = j.value(QStringLiteral("repairable")).toBool();
    const int level = j.value(QStringLiteral("level")).toInt();

    QString report = QStringLiteral("State: %1\n").arg(j.value(QStringLiteral("state")).toString());
    if (!checkError.isEmpty())
        report += QStringLiteral("The volume structure cannot be read normally: %1\n").arg(checkError);
    else
        report += QStringLiteral("Problems found by the check: %1\n").arg(problemCount);
    QString details = QStringLiteral("Problems:\n");
    for (const QString &p : problems)
        details += QStringLiteral("  ") + p + QLatin1Char('\n');
    if (!actions.isEmpty()) {
        details += QStringLiteral("\nRepair would:\n");
        for (const QString &a : actions)
            details += QStringLiteral("  ") + a + QLatin1Char('\n');
    }
    if (!damaged.isEmpty()) {
        details += QStringLiteral("\nAffected files:\n");
        for (const QString &d : damaged)
            details += QStringLiteral("  ") + d + QLatin1Char('\n');
    }
    for (const QString &x : refusals)
        details += QStringLiteral("\nNot repairable here: ") + x + QLatin1Char('\n');
    logInfo(QStringLiteral("check ") + label,
            QStringLiteral("%1 problem(s), %2 fix(es) possible%3").arg(problemCount).arg(actions.size())
                .arg(refusals.isEmpty() ? QString() : QStringLiteral(", refused: ") + refusals.front()));

    if (nothing) {
        QMessageBox::information(this, windowTitle(),
                                 report + QStringLiteral("\nThe volume checks clean: nothing to repair."));
        updateActions();
        return;
    }
    if (!repairable) {
        QMessageBox box(QMessageBox::Warning, windowTitle(),
                        report + QStringLiteral("\nThis volume cannot be repaired here:\n") + refusals.join(QLatin1Char('\n')) +
                            QStringLiteral("\n\nCheck it on a Mac (Disk Utility → First Aid / fsck_hfs)."),
                        QMessageBox::Ok, this);
        box.setDetailedText(details);
        box.exec();
        updateActions();
        return;
    }
    report += QStringLiteral("The repair can fix it: %1 change(s)%2.\n")
                  .arg(actions.size())
                  .arg(damaged.isEmpty() ? QString()
                                         : QStringLiteral(", %1 file(s) affected (see the details)").arg(damaged.size()));
    QString why;
    const bool canDo = canRepair(s, r, &why) && !m_mounts->find(s.path, r.vol.offset);
    if (!repair) {
        QMessageBox box(QMessageBox::Information, windowTitle(), report, QMessageBox::NoButton, this);
        box.setDetailedText(details);
        QPushButton *go = canDo ? box.addButton(QStringLiteral("Repair…"), QMessageBox::AcceptRole) : nullptr;
        box.addButton(QMessageBox::Close);
        box.exec();
        if (!go || box.clickedButton() != go) {
            updateActions();
            return;
        }
    } else if (!canDo) {
        QMessageBox::warning(this, windowTitle(), report + QStringLiteral("\nA repair is not possible now: %1.")
                                                              .arg(why.isEmpty() ? QStringLiteral("the volume is mounted") : why));
        updateActions();
        return;
    }
    runRepair(s, r, report, level, damaged.size(), details);
}

void MainWindow::runRepair(const SourceInfo &s, const PartRow &r, const QString &report, int level,
                           int affected, const QString &details)
{
    const QString label = rowLabel(s, r);
    QDir().mkpath(backupDir());
    const QString backup = QDir::toNativeSeparators(QDir(backupDir()).absoluteFilePath(
        QStringLiteral("repair-%1-%2.hfsjbak")
            .arg(QString(label).remove(QRegularExpression(QStringLiteral("[^A-Za-z0-9_.-]"))),
                 QDateTime::currentDateTime().toString(QStringLiteral("yyyyMMdd-HHmmss")))));
    const QString where = s.kind == SourceInfo::Disk
                              ? QStringLiteral("disk %1 (%2, S/N %3), partition %4").arg(s.diskNumber).arg(s.model, s.serial).arg(r.index)
                              : QStringLiteral("image %1").arg(s.path);
    QString text = QStringLiteral("Repair volume \"%1\"?\n\n%2\nThis WILL CHANGE THE METADATA ON THE MEDIA: %3. File "
                                  "contents are never written.\n\n")
                       .arg(r.vol.name, report, where);
    if (level >= 2)
        text += QStringLiteral("Structural repair: damaged B-trees are rebuilt, orphaned files go to /lost+found, "
                               "files whose blocks collide or point outside the volume are cut short%1.\n\n")
                    .arg(affected ? QStringLiteral(" (%1 file(s) listed in the details)").arg(affected) : QString());
    text += QStringLiteral("Before writing, every area that changes is saved to a backup:\n%1\n(to undo: Tools → "
                           "Undo replay / repair…).")
                .arg(backup);
    QMessageBox box(QMessageBox::Warning, QStringLiteral("Repair volume"), text, QMessageBox::NoButton, this);
    box.setDetailedText(details);
    QPushButton *go = box.addButton(QStringLiteral("Repair"), QMessageBox::AcceptRole);
    QPushButton *cancel = box.addButton(QMessageBox::Cancel);
    box.setDefaultButton(cancel);
    box.exec();
    if (box.clickedButton() != go) {
        logInfo(QStringLiteral("repair ") + label, QStringLiteral("cancelled by the user"));
        updateActions();
        return;
    }
    QStringList args{QStringLiteral("repair"), s.path, QStringLiteral("-o"), QString::number(r.vol.offset),
                     QStringLiteral("--yes"), QStringLiteral("--backup"), backup,
                     QStringLiteral("--owner"), ownerValid() ? ownerText() : QStringLiteral("501:80")};
    if (s.kind == SourceInfo::Disk) // what the CLI asks to type; confirmed by the dialog above
        args << QStringLiteral("--confirm")
             << (QStringLiteral("disk%1").arg(s.diskNumber) +
                 (r.index ? QStringLiteral("p%1").arg(r.index) : QStringLiteral("@%1").arg(r.vol.offset)));
    delete m_tool;
    m_tool = new ToolRun(QStringLiteral("repair ") + label, s.sectorSize, this);
    QProgressDialog prog(QStringLiteral("Repairing %1…\nDo not disconnect the media.").arg(label), QString(), 0, 100, this);
    prog.setWindowModality(Qt::WindowModal);
    prog.setMinimumDuration(0);
    prog.setCancelButton(nullptr);
    connect(m_tool, &ToolRun::progress, &prog, &QProgressDialog::setValue);
    QEventLoop loop;
    connect(m_tool, &ToolRun::finished, &loop, &QEventLoop::quit);
    m_tool->start(args);
    updateActions();
    loop.exec();
    prog.close();
    if (m_tool->exitCode() != 0) {
        QMessageBox err(QMessageBox::Critical, windowTitle(),
                        QStringLiteral("The repair failed.\n\n") + explainFailure(m_tool->lines()), QMessageBox::Ok, this);
        err.setDetailedText(m_tool->output());
        err.exec();
        m_rescanTimer->start(100);
        updateActions();
        return;
    }
    logInfo(QStringLiteral("repair ") + label, QStringLiteral("volume repaired, backup: ") + backup);
    QString rwWhy;
    PartRow cleanRow = r; // as it will be after the rescan
    cleanRow.vol.haveHealth = true;
    cleanRow.vol.health.attributes |= hfs::kVolUnmounted;
    cleanRow.vol.health.attributes &= ~uint32_t(hfs::kVolInconsistent);
    cleanRow.vol.health.unmounted = true;
    cleanRow.vol.health.inconsistent = false;
    cleanRow.vol.health.journal = r.vol.health.journaled ? hfs::JournalState::Empty : hfs::JournalState::None;
    cleanRow.vol.health.problem.clear();
    cleanRow.vol.health.lastMountedVersion = hfs::kMountVersionFsck;
    cleanRow.vol.error.clear();
    // Show it at once (the repair checked it clean); a full rescan, which takes a while with
    // many disks, confirms it in the background - before, the list kept showing the damaged
    // state until that scan, started only after the question below, had finished.
    {
        const Selection sel = selection();
        for (SourceInfo &src : m_sources) {
            if (src.path.compare(s.path, Qt::CaseInsensitive) != 0)
                continue;
            for (PartRow &pr : src.rows)
                if (pr.hasVolume && pr.vol.offset == r.vol.offset) {
                    pr.vol.haveHealth = true;
                    pr.vol.health = cleanRow.vol.health;
                    pr.vol.error.clear();
                }
        }
        rebuildTree();
        select(sel);
        updateActions();
        refresh();
    }
    const bool rwPossible = canMountRw(s, cleanRow, &rwWhy) && m_winFspOk && ownerValid();
    const auto b = QMessageBox::question(
        this, windowTitle(),
        QStringLiteral("Volume %1 was repaired and checks clean.\nBackup: %2\n\n%3")
            .arg(label, backup,
                 rwPossible ? QStringLiteral("Mount it read-write now?")
                            : QStringLiteral("(read-write mounting is not possible: %1)").arg(rwWhy)),
        rwPossible ? (QMessageBox::Yes | QMessageBox::No) : QMessageBox::Ok,
        rwPossible ? QMessageBox::No : QMessageBox::Ok);
    if (rwPossible && b == QMessageBox::Yes) {
        m_pendingRw.path = s.path;
        m_pendingRw.offset = r.vol.offset;
        m_pendingRw.active = true;
        refresh(); // mounts after the scan (queued behind the one above if it still runs)
    }
    updateActions();
}

void MainWindow::formatSelected()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || busy())
        return;
    QString why;
    if (!canFormat(*s, *r, &why)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Cannot format: %1.").arg(why));
        return;
    }
    if ((r->hasVolume && m_mounts->find(s->path, r->vol.offset)) ||
        (s->kind == SourceInfo::Image && m_mounts->anyOn(s->path))) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Unmount the volume first."));
        return;
    }
    FormatDialog dlg(*s, *r, ownerText(), this);
    dlg.exec();
    if (dlg.formatted())
        refresh();
}

// New volume name: unmounted -> "pandata-hfsmount label" (through the journal, like any write);
// mounted read-write -> SetVolumeLabel on the drive (the driver renames the volume).
void MainWindow::renameVolume()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->hasVolume || busy())
        return;
    const SourceInfo src = *s; // copies: a rescan during the dialog replaces m_sources
    const PartRow row = *r;
    const MountManager::Mount *m = m_mounts->find(src.path, row.vol.offset);
    const bool mountedRw = m && m->state == MountManager::Mounted && m->req.rw;
    QString why;
    if (m && !mountedRw) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("The volume is mounted read-only: unmount it "
                                                                 "or mount it read-write to rename it."));
        return;
    }
    if (!m && !canMountRw(src, row, &why)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Cannot rename the volume: %1.").arg(why));
        return;
    }
    bool ok = false;
    const QString name = QInputDialog::getText(this, QStringLiteral("Rename volume"),
                                               QStringLiteral("New name for \"%1\":").arg(row.vol.name),
                                               QLineEdit::Normal, row.vol.name, &ok)
                             .trimmed();
    if (!ok || name == row.vol.name)
        return;
    if (name.isEmpty() || name.size() > 255) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("The name must be 1 to 255 characters long."));
        return;
    }
    const QString label = rowLabel(src, row);
    const QString op = QStringLiteral("label ") + label;
    // the mount may have changed while the dialog was open
    m = m_mounts->find(src.path, row.vol.offset);
    if (bool(m) != mountedRw || (m && (m->state != MountManager::Mounted || !m->req.rw)) || busy()) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("The volume changed state meanwhile: try again."));
        return;
    }

    if (mountedRw) {
        // Windows limits drive labels to 32 characters; ':' and '/' cannot pass through it.
        if (name.size() > 32 || name.contains(QLatin1Char(':')) || name.contains(QLatin1Char('/'))) {
            QMessageBox::warning(this, windowTitle(),
                                 QStringLiteral("While mounted, the name can have at most 32 characters and no "
                                                "':' or '/'. Unmount the volume to use a longer name."));
            return;
        }
        const QString root = m->mountPoint + QLatin1Char('\\');
        if (!SetVolumeLabelW(reinterpret_cast<LPCWSTR>(root.utf16()), reinterpret_cast<LPCWSTR>(name.utf16()))) {
            const QString err = win32Message(GetLastError());
            logError(op, QStringLiteral("rename failed: ") + err);
            QMessageBox::critical(this, windowTitle(), QStringLiteral("Could not rename the volume.\n\n") + err);
            return;
        }
        logInfo(op, QStringLiteral("volume renamed to \"%1\"").arg(name));
        statusBar()->showMessage(QStringLiteral("Volume renamed to \"%1\"").arg(name), 8000);
        m_rescanTimer->start(1500); // after the mount's next journal commit
        return;
    }

    QStringList args{QStringLiteral("label"), src.path, QStringLiteral("-o"), QString::number(row.vol.offset), name};
    if (writesUnjournaled(src, row))
        args << QStringLiteral("--allow-unjournaled");
    delete m_tool;
    m_tool = new ToolRun(op, src.sectorSize, this);
    QEventLoop loop;
    connect(m_tool, &ToolRun::finished, &loop, &QEventLoop::quit);
    m_tool->start(args);
    updateActions();
    loop.exec();
    if (m_tool->exitCode() == 0) {
        logInfo(op, QStringLiteral("volume renamed to \"%1\"").arg(name));
        statusBar()->showMessage(QStringLiteral("Volume renamed to \"%1\"").arg(name), 8000);
    } else {
        QMessageBox box(QMessageBox::Critical, windowTitle(),
                        QStringLiteral("Could not rename the volume.\n\n") + explainFailure(m_tool->lines()),
                        QMessageBox::Ok, this);
        box.setDetailedText(m_tool->output());
        box.exec();
    }
    updateActions();
    refresh();
}

// Journal on / off for an unmounted clean volume: "pandata-hfsmount journal --enable|--disable --yes"
// (journal_toggle.h). Enabling creates the journal files in free space (checked first).
void MainWindow::toggleJournal()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || !r || !r->hasVolume || busy())
        return;
    const SourceInfo src = *s; // copies: a rescan during the dialog replaces m_sources
    const PartRow row = *r;
    if (m_mounts->find(src.path, row.vol.offset)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Unmount the volume first."));
        return;
    }
    QString why;
    if (!canMountRw(src, row, &why)) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Cannot change the journal: %1.").arg(why));
        return;
    }
    const bool enable = !(row.vol.haveHealth && row.vol.health.journaled);
    const QString text = enable
        ? QStringLiteral("Enable the journal on \"%1\"?\n\nThe journal files (.journal, "
                         ".journal_info_block; 512 KiB to 512 MiB depending on the volume size) are "
                         "created in free space, as macOS does it. Writes then go through the journal: "
                         "a crash or an unplugged disk leaves a volume that a journal replay makes clean.")
              .arg(row.vol.name)
        : QStringLiteral("Disable the journal on \"%1\"?\n\nWithout a journal, a crash or an unplugged "
                         "disk while writing leaves the volume needing a repair. The journal files stay "
                         "and are used again when the journal is enabled.")
              .arg(row.vol.name);
    if (QMessageBox::question(this, windowTitle(), text, QMessageBox::Yes | QMessageBox::Cancel,
                              QMessageBox::Cancel) != QMessageBox::Yes)
        return;
    if (m_mounts->find(src.path, row.vol.offset) || busy()) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("The volume changed state meanwhile: try again."));
        return;
    }
    const QString op = QStringLiteral("journal ") + rowLabel(src, row);
    const QStringList args{QStringLiteral("journal"), src.path, QStringLiteral("-o"), QString::number(row.vol.offset),
                           enable ? QStringLiteral("--enable") : QStringLiteral("--disable"), QStringLiteral("--yes")};
    delete m_tool;
    m_tool = new ToolRun(op, src.sectorSize, this);
    QEventLoop loop;
    connect(m_tool, &ToolRun::finished, &loop, &QEventLoop::quit);
    m_tool->start(args);
    updateActions();
    loop.exec();
    const QString done = enable ? QStringLiteral("journal enabled") : QStringLiteral("journal disabled");
    if (m_tool->exitCode() == 0) {
        logInfo(op, done);
        statusBar()->showMessage(QStringLiteral("\"%1\": %2").arg(row.vol.name, done), 8000);
        // Show the new state at once; the rescan below (slow with many disks) confirms it.
        const Selection sel = selection();
        for (SourceInfo &s2 : m_sources) {
            if (s2.path.compare(src.path, Qt::CaseInsensitive) != 0)
                continue;
            for (PartRow &pr : s2.rows)
                if (pr.hasVolume && pr.vol.offset == row.vol.offset && pr.vol.haveHealth) {
                    hfs::VolumeHealth &h = pr.vol.health;
                    h.journaled = enable;
                    h.journal = enable ? hfs::JournalState::Empty : hfs::JournalState::None;
                    h.attributes = enable ? (h.attributes | hfs::kVolJournaled) : (h.attributes & ~uint32_t(hfs::kVolJournaled));
                    h.problem.clear();
                }
        }
        rebuildTree();
        select(sel);
    } else {
        QMessageBox box(QMessageBox::Critical, windowTitle(),
                        QStringLiteral("Could not %1 the journal.\n\n").arg(enable ? QStringLiteral("enable")
                                                                                   : QStringLiteral("disable")) +
                            explainFailure(m_tool->lines()),
                        QMessageBox::Ok, this);
        box.setDetailedText(m_tool->output());
        box.exec();
    }
    updateActions();
    refresh();
}

void MainWindow::openImage()
{
    QSettings st = settings();
    const QString f = QFileDialog::getOpenFileName(
        this, QStringLiteral("Open disk image"), st.value(QStringLiteral("imageDir")).toString(),
        QStringLiteral("Disk images (*.img *.dd *.raw *.bin *.dmg *.sparseimage);;"
                       "All files (*)"));
    if (f.isEmpty())
        return;
    st.setValue(QStringLiteral("imageDir"), QFileInfo(f).absolutePath());
    addImage(f);
}

// A .sparsebundle is a folder: the file dialog cannot pick it.
void MainWindow::openBundle()
{
    QSettings st = settings();
    const QString d = QFileDialog::getExistingDirectory(this, QStringLiteral("Open sparse bundle (the .sparsebundle folder)"),
                                                        st.value(QStringLiteral("imageDir")).toString());
    if (d.isEmpty())
        return;
    st.setValue(QStringLiteral("imageDir"), QFileInfo(d).absolutePath());
    addImage(d);
}

void MainWindow::addImage(const QString &path)
{
    const QString n = QDir::toNativeSeparators(QFileInfo(path).absoluteFilePath());
    if (!m_images.contains(n, Qt::CaseInsensitive)) {
        m_images << n;
        settings().setValue(QStringLiteral("images"), m_images);
    }
    logInfo(QStringLiteral("image"), QStringLiteral("opened image ") + n);
    refresh();
}

void MainWindow::closeImage()
{
    const SourceInfo *s;
    const PartRow *r;
    if (!current(&s, &r) || s->kind != SourceInfo::Image || m_mounts->anyOn(s->path))
        return;
    for (int i = m_images.size() - 1; i >= 0; --i)
        if (m_images[i].compare(s->path, Qt::CaseInsensitive) == 0)
            m_images.removeAt(i);
    settings().setValue(QStringLiteral("images"), m_images);
    refresh();
}

void MainWindow::openLogFolder()
{
    QDesktopServices::openUrl(QUrl::fromLocalFile(Logger::instance().dir()));
}

void MainWindow::about()
{
    showAboutDialog(this);
}

// ---------------------------------------------------------------- closing / Windows session

void MainWindow::unmountAllAndQuit()
{
    m_quitting = true;
    logInfo(QStringLiteral("exit"), QStringLiteral("unmounting all volumes before exit"));
    m_mounts->unmountAll();
    updateActions();
    statusBar()->showMessage(QStringLiteral("Unmounting volumes…"));
}

// ---------------------------------------------------------------- tray

unsigned MainWindow::showMessageId()
{
    static const UINT id = RegisterWindowMessageW(L"Pandata.HfsMount.Gui.Show");
    return id;
}

void MainWindow::enableTray(bool startHidden)
{
    if (m_tray || !QSystemTrayIcon::isSystemTrayAvailable()) {
        if (!m_tray) {
            logWarn(QStringLiteral("tray"), QStringLiteral("no system tray: the window closes the program"));
            show();
        }
        return;
    }
    // Hidden window + a closed dialog must not end the program (mounts would die with it):
    // only exitApp() / the session end quits.
    qApp->setQuitOnLastWindowClosed(false);
    m_tray = new QSystemTrayIcon(windowIcon().isNull() ? QIcon(QStringLiteral(":/icon/icon_32.png")) : windowIcon(), this);
    m_trayMenu = new QMenu(this);
    connect(m_trayMenu, &QMenu::aboutToShow, this, &MainWindow::buildTrayMenu);
    buildTrayMenu(); // non-empty, or the first right click shows nothing
    m_tray->setContextMenu(m_trayMenu);
    connect(m_tray, &QSystemTrayIcon::activated, this, [this](QSystemTrayIcon::ActivationReason r) {
        if (r == QSystemTrayIcon::Trigger || r == QSystemTrayIcon::DoubleClick)
            showFromTray();
    });
    connect(m_tray, &QSystemTrayIcon::messageClicked, this, &MainWindow::showFromTray);
    m_actCloseToTray->setVisible(true);
    updateTray();
    m_tray->show();
    if (!startHidden)
        show();
}

void MainWindow::showFromTray()
{
    if (isMinimized())
        showNormal();
    else
        show();
    raise();
    activateWindow();
    // Windows refuses the foreground to a background process; this brings it up anyway.
    SetForegroundWindow(HWND(winId()));
}

void MainWindow::exitApp()
{
    m_exitRequested = true;
    if (!close())
        m_exitRequested = m_quitting; // cancelled (or waiting for the unmounts)
}

void MainWindow::buildTrayMenu()
{
    m_trayMenu->clear();
    QAction *a = m_trayMenu->addAction(QStringLiteral("Open Pandata HFS Mount"), this, &MainWindow::showFromTray);
    QFont f = a->font();
    f.setBold(true);
    a->setFont(f);
    m_trayMenu->addSeparator();
    const QList<const MountManager::Mount *> list = m_mounts->mounts();
    if (list.isEmpty()) {
        m_trayMenu->addAction(QStringLiteral("No volumes mounted"))->setEnabled(false);
    } else {
        for (const MountManager::Mount *m : list) {
            const int id = m->id;
            QString text = m->req.label;
            if (m->state == MountManager::Mounted)
                text = QStringLiteral("%1  %2 (%3)").arg(m->mountPoint, m->req.label, writing(*m) ? QStringLiteral("RW") : QStringLiteral("RO"));
            else if (m->state == MountManager::Starting)
                text += QStringLiteral(" (mounting…)");
            else
                text += QStringLiteral(" (unmounting…)");
            QMenu *sub = m_trayMenu->addMenu(text.replace(QLatin1Char('&'), QStringLiteral("&&")));
            const QString mp = m->mountPoint;
            QAction *open = sub->addAction(QStringLiteral("Open in Explorer"), this, [mp] {
                QDesktopServices::openUrl(QUrl::fromLocalFile(mp + QLatin1Char('\\')));
            });
            open->setEnabled(m->state == MountManager::Mounted && !mp.isEmpty());
            QAction *um = sub->addAction(QStringLiteral("Unmount"), this, [this, id] { m_mounts->unmount(id); });
            um->setEnabled(m->state != MountManager::Unmounting && !m_quitting);
        }
        m_trayMenu->addSeparator();
        a = m_trayMenu->addAction(QStringLiteral("Unmount all"), this, [this] { m_mounts->unmountAll(); });
        a->setEnabled(!m_quitting);
    }
    m_trayMenu->addSeparator();
    m_trayMenu->addAction(QStringLiteral("Exit"), this, [this] {
        // The "unmount and exit?" question needs a visible owner to be noticed.
        if (m_mounts->count() > 0 || busy())
            showFromTray();
        exitApp();
    });
}

void MainWindow::updateTray()
{
    if (!m_tray)
        return;
    QStringList mp;
    for (const MountManager::Mount *m : m_mounts->mounts())
        if (m->state == MountManager::Mounted)
            mp << m->mountPoint + (writing(*m) ? QStringLiteral(" RW") : QStringLiteral(" RO"));
    // tooltip limit: 127 characters
    QString tip = QStringLiteral("Pandata HFS Mount\n") +
                  (mp.isEmpty() ? QStringLiteral("No volumes mounted") : QStringLiteral("Mounted: ") + mp.join(QStringLiteral(", ")));
    if (tip.size() > 127)
        tip = tip.left(124) + QStringLiteral("...");
    m_tray->setToolTip(tip);
}

void MainWindow::notify(const QString &text, bool warning)
{
    if (m_tray && m_tray->isVisible() && !isVisible())
        m_tray->showMessage(QStringLiteral("Pandata HFS Mount"), text,
                            warning ? QSystemTrayIcon::Warning : QSystemTrayIcon::Information, 5000);
}

void MainWindow::closeEvent(QCloseEvent *e)
{
    if (m_tray && !m_exitRequested && !m_quitting && m_actCloseToTray->isChecked()) {
        // [X] -> tray; mounts keep running.
        QSettings st = settings();
        st.setValue(QStringLiteral("geometry"), saveGeometry());
        st.setValue(QStringLiteral("images"), m_images);
        hide();
        e->ignore();
        return;
    }
    if (busy()) {
        QMessageBox::warning(this, windowTitle(), QStringLiteral("Wait until the operation finishes."));
        e->ignore();
        return;
    }
    if (m_mounts->count() > 0) {
        if (!m_quitting) {
            const auto b = QMessageBox::question(
                this, windowTitle(),
                QStringLiteral("Volumes mounted: %1. Unmount them and exit?").arg(m_mounts->count()),
                QMessageBox::Yes | QMessageBox::Cancel, QMessageBox::Yes);
            if (b != QMessageBox::Yes) {
                m_exitRequested = false;
                e->ignore();
                return;
            }
            unmountAllAndQuit();
        }
        e->ignore(); // closes itself once the last mount has exited (onMountsChanged)
        return;
    }
    QSettings st = settings();
    st.setValue(QStringLiteral("geometry"), saveGeometry());
    st.setValue(QStringLiteral("images"), m_images);
    m_guard->releaseAll();
    logInfo(QStringLiteral("exit"), QStringLiteral("exit"));
    e->accept();
    if (m_tray) {
        m_tray->hide();
        QTimer::singleShot(0, qApp, &QCoreApplication::quit); // quitOnLastWindowClosed is off
    }
}

bool MainWindow::nativeEvent(const QByteArray &type, void *message, long *result)
{
    MSG *msg = static_cast<MSG *>(message);
    if (msg->message == showMessageId() && msg->message != 0) {
        // another pandata-hfsgui was started: show this one instead
        showFromTray();
        *result = 0;
        return true;
    }
    switch (msg->message) {
    case WM_DEVICECHANGE:
        if (m_guard->handleDeviceChange(msg->wParam, msg->lParam, result))
            return true;
        if (msg->wParam == DBT_DEVICEARRIVAL || msg->wParam == DBT_DEVICEREMOVECOMPLETE)
            m_rescanTimer->start(); // debounced
        break;
    case WM_QUERYENDSESSION:
        if (m_mounts->count() > 0) {
            // Windows shutdown / logoff: unmount now (the mount processes get the console
            // shutdown event too and close their volumes themselves).
            ShutdownBlockReasonCreate(msg->hwnd, L"Unmounting HFS+ volumes…");
            logInfo(QStringLiteral("session"), QStringLiteral("Windows session ending: unmounting"));
            unmountAllAndQuit();
        }
        *result = TRUE;
        return true;
    case WM_ENDSESSION:
        if (msg->wParam) {
            m_mounts->waitAll(20000);
            m_guard->releaseAll();
            ShutdownBlockReasonDestroy(msg->hwnd);
            logInfo(QStringLiteral("session"), QStringLiteral("session ends, volumes unmounted: %1")
                                                   .arg(m_mounts->count() == 0 ? QStringLiteral("all") : QStringLiteral("not all")));
        } else {
            ShutdownBlockReasonDestroy(msg->hwnd);
            m_quitting = false;
        }
        *result = 0;
        return true;
    default:
        break;
    }
    return QMainWindow::nativeEvent(type, message, result);
}
