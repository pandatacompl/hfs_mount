#include "mounts.h"

#include <QCoreApplication>
#include <QDeadlineTimer>
#include <QDir>
#include <QTimer>
#include <windows.h>

QString hfsmountExe()
{
    return QDir(QCoreApplication::applicationDirPath()).filePath(QStringLiteral("pandata-hfsmount.exe"));
}

void applyNoWindow(QProcess *p)
{
    p->setCreateProcessArgumentsModifier([](QProcess::CreateProcessArguments *a) {
        a->flags |= CREATE_NO_WINDOW;
    });
}

// ---------------------------------------------------------------- ProcessLines

ProcessLines::ProcessLines(QProcess *p, QObject *parent) : QObject(parent), m_proc(p)
{
    connect(p, &QProcess::readyReadStandardOutput, this, [this] { read(false); });
    connect(p, &QProcess::readyReadStandardError, this, [this] { read(true); });
}

static QString decode(const QByteArray &b)
{
    QString s = QString::fromUtf8(b);
    if (s.contains(QChar(0xFFFD)))
        s = QString::fromLocal8Bit(b); // a path printed by the CRT in the ANSI code page
    return s;
}

void ProcessLines::read(bool err)
{
    QByteArray &buf = m_buf[err ? 1 : 0];
    buf += err ? m_proc->readAllStandardError() : m_proc->readAllStandardOutput();
    for (;;) {
        int i = 0;
        while (i < buf.size() && buf[i] != '\n' && buf[i] != '\r')
            ++i;
        if (i == buf.size())
            break;
        const QByteArray ln = buf.left(i);
        int skip = i + 1;
        if (buf[i] == '\r' && skip < buf.size() && buf[skip] == '\n')
            ++skip;
        buf.remove(0, skip);
        if (!ln.trimmed().isEmpty())
            emit line(decode(ln), err);
    }
}

void ProcessLines::flush()
{
    read(false);
    read(true);
    for (int k = 0; k < 2; ++k) {
        if (!m_buf[k].trimmed().isEmpty())
            emit line(decode(m_buf[k]), k == 1);
        m_buf[k].clear();
    }
}

// ---------------------------------------------------------------- ToolRun

ToolRun::ToolRun(const QString &op, quint32 sectorSize, QObject *parent)
    : QObject(parent), m_op(op), m_sector(sectorSize)
{
}

void ToolRun::start(const QStringList &args)
{
    m_lines.clear();
    m_exit = -1;
    if (m_proc)
        m_proc->deleteLater();
    m_proc = new QProcess(this);
    applyNoWindow(m_proc);
    m_lines_ = new ProcessLines(m_proc, m_proc);
    connect(m_lines_, &ProcessLines::line, this, [this](const QString &t, bool err) {
        const ChildLine l = parseChildLine(t, err, m_sector);
        if (l.progress >= 0) {
            emit progress(l.progress);
            return;
        }
        m_lines << l.text;
        Logger::instance().write(l.level, m_op, l.text, l.fields);
        emit lineAdded(l);
    });
    connect(m_proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this](int code, QProcess::ExitStatus st) {
                m_lines_->flush();
                m_exit = st == QProcess::NormalExit ? code : -1;
                if (st != QProcess::NormalExit)
                    logError(m_op, QStringLiteral("pandata-hfsmount crashed"));
                emit finished(m_exit);
            });
    connect(m_proc, &QProcess::errorOccurred, this, [this](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            logError(m_op, QStringLiteral("could not start %1: %2").arg(hfsmountExe(), m_proc->errorString()));
            m_lines << QStringLiteral("cannot start pandata-hfsmount.exe");
            emit finished(-1);
        }
    });
    logInfo(m_op, QStringLiteral("pandata-hfsmount ") + args.join(QLatin1Char(' ')));
    m_proc->start(hfsmountExe(), args);
}

// ---------------------------------------------------------------- MountManager

QString MountManager::Mount::op() const
{
    QString s = QStringLiteral("mount ") + req.label;
    if (!mountPoint.isEmpty())
        s += QLatin1Char(' ') + mountPoint;
    return s;
}

MountManager::MountManager(QObject *parent) : QObject(parent) {}

MountManager::~MountManager()
{
    // Normally everything is unmounted before; if not, the children see the GUI exit
    // (--parent) and unmount by themselves.
    for (Mount *m : m_mounts) {
        if (m->stopEvent) {
            SetEvent(m->stopEvent);
            CloseHandle(m->stopEvent);
        }
        if (m->proc) {
            m->proc->disconnect(this);
            m->proc->waitForFinished(30000);
        }
        delete m;
    }
}

int MountManager::mount(const MountRequest &r)
{
    auto *m = new Mount;
    m->id = m_nextId++;
    m->req = r;
    const QString evName = QStringLiteral("Local\\HfsGuiStop-%1-%2")
                               .arg(GetCurrentProcessId())
                               .arg(m->id);
    m->stopEvent = CreateEventW(nullptr, TRUE, FALSE, reinterpret_cast<LPCWSTR>(evName.utf16()));
    QStringList args{QStringLiteral("mount"), r.source, QStringLiteral("-o"), QString::number(r.offset)};
    if (!r.letter.isEmpty() && r.letter != QLatin1String("*"))
        args << QStringLiteral("-m") << r.letter; // default: first free letter
    if (r.rw) {
        args << QStringLiteral("--rw");
        if (!r.owner.isEmpty())
            args << QStringLiteral("--owner") << r.owner;
        if (r.unjournaled)
            args << QStringLiteral("--allow-unjournaled");
    }
    args << QStringLiteral("--stop-event") << evName << QStringLiteral("--parent")
         << QString::number(GetCurrentProcessId());
    m->proc = new QProcess(this);
    applyNoWindow(m->proc);
    auto *pl = new ProcessLines(m->proc, m->proc);
    const int id = m->id;
    connect(pl, &ProcessLines::line, this, [this, id](const QString &t, bool err) { onLine(id, t, err); });
    connect(m->proc, QOverload<int, QProcess::ExitStatus>::of(&QProcess::finished), this,
            [this, id, pl](int code, QProcess::ExitStatus st) {
                pl->flush();
                onFinished(id, code, st);
            });
    connect(m->proc, &QProcess::errorOccurred, this, [this, id](QProcess::ProcessError e) {
        if (e == QProcess::FailedToStart) {
            Mount *mm = m_mounts.value(id);
            if (!mm)
                return;
            logError(mm->op(), QStringLiteral("could not start pandata-hfsmount.exe: ") + mm->proc->errorString());
            const QString label = mm->req.label;
            if (mm->stopEvent)
                CloseHandle(mm->stopEvent);
            mm->proc->deleteLater();
            m_mounts.remove(id);
            delete mm;
            emit mountFailed(label, QStringLiteral("pandata-hfsmount.exe is missing or does not start (%1).").arg(hfsmountExe()), QString());
            emit changed();
        }
    });
    m_mounts.insert(m->id, m);
    logInfo(m->op(), QStringLiteral("pandata-hfsmount ") + args.join(QLatin1Char(' ')));
    m->proc->start(hfsmountExe(), args);
    emit changed();
    return m->id;
}

void MountManager::onLine(int id, const QString &text, bool err)
{
    Mount *m = m_mounts.value(id);
    if (!m)
        return;
    const ChildLine l = parseChildLine(text, err, m->req.sectorSize);
    m->output << l.text;
    if (l.text.contains(QLatin1String("NOT closed cleanly")))
        m->notClean = true;
    Logger::instance().write(l.level, m->op(), l.text, l.fields);
    if (!m->writeFailed && l.text.contains(QLatin1String("switched to read-only"))) {
        m->writeFailed = true;
        emit writeError(id);
        emit changed();
    }
    if (l.mounted && m->state == Starting) {
        m->state = Mounted;
        m->mountPoint = l.mountPoint;
        m->writable = l.text.contains(QLatin1String("READ-WRITE"));
        emit mounted(id, l.mountPoint);
        emit changed();
    }
}

void MountManager::onFinished(int id, int exitCode, QProcess::ExitStatus st)
{
    Mount *m = m_mounts.value(id);
    if (!m)
        return;
    m_mounts.remove(id);
    const QString label = m->req.label;
    const bool wasMounted = m->state != Starting || !m->mountPoint.isEmpty();
    if (m->stopEvent)
        CloseHandle(m->stopEvent);
    m->proc->deleteLater();
    if (!wasMounted) {
        QString why = explainFailure(m->output);
        if (st != QProcess::NormalExit)
            why = QStringLiteral("The mount process crashed.");
        if (why.isEmpty())
            why = QStringLiteral("Mounting failed (code %1).").arg(exitCode);
        logError(m->op(), QStringLiteral("not mounted: ") + why);
        emit mountFailed(label, why, m->output.join(QLatin1Char('\n')));
    } else {
        const bool clean = st == QProcess::NormalExit && exitCode == 0 && !m->notClean;
        QString why;
        if (st != QProcess::NormalExit)
            why = m->writable && m->req.unjournaled
                      ? QStringLiteral("The mount process crashed: the volume has no journal and was left "
                                       "\"not cleanly unmounted\": check and repair it (Tools → Check and repair volume…).")
                  : m->writable
                      ? QStringLiteral("The mount process crashed: the volume was left \"not cleanly "
                                       "unmounted\" (if it was being written, the journal needs a replay).")
                      : QStringLiteral("The mount process crashed. The volume was mounted read-only: "
                                       "nothing was written to it, its state is unchanged.");
        else if (!clean)
            why = explainFailure(m->output);
        if (clean)
            logInfo(m->op(), QStringLiteral("unmounted"));
        else
            logError(m->op(), QStringLiteral("unmounted with errors: ") + why);
        emit unmounted(label, clean, why);
    }
    delete m;
    emit changed();
}

void MountManager::unmount(int id)
{
    Mount *m = m_mounts.value(id);
    if (!m || m->state == Unmounting)
        return;
    logInfo(m->op(), QStringLiteral("unmounting"));
    m->state = Unmounting;
    SetEvent(m->stopEvent);
    QTimer::singleShot(60000, this, [this, id] {
        if (m_mounts.contains(id))
            emit unmountSlow(id);
    });
    emit changed();
}

void MountManager::unmountAll()
{
    const QList<int> ids = m_mounts.keys();
    for (int id : ids)
        unmount(id);
}

bool MountManager::waitAll(int ms)
{
    QDeadlineTimer dl(ms);
    for (Mount *m : m_mounts.values())
        if (m->proc && m->proc->state() != QProcess::NotRunning)
            m->proc->waitForFinished(int(std::max<qint64>(1, dl.remainingTime())));
    for (Mount *m : m_mounts.values())
        if (m->proc && m->proc->state() != QProcess::NotRunning)
            return false;
    return true;
}

void MountManager::kill(int id)
{
    Mount *m = m_mounts.value(id);
    if (!m)
        return;
    logError(m->op(), QStringLiteral("mount process killed"));
    m->proc->kill();
}

const MountManager::Mount *MountManager::find(const QString &source, quint64 offset) const
{
    for (const Mount *m : m_mounts)
        if (m->req.source.compare(source, Qt::CaseInsensitive) == 0 && m->req.offset == offset)
            return m;
    return nullptr;
}

const MountManager::Mount *MountManager::byId(int id) const { return m_mounts.value(id); }

QList<const MountManager::Mount *> MountManager::mounts() const
{
    QList<const Mount *> l;
    for (const Mount *m : m_mounts)
        l << m;
    return l;
}

bool MountManager::anyOn(const QString &source) const
{
    for (const Mount *m : m_mounts)
        if (m->req.source.compare(source, Qt::CaseInsensitive) == 0)
            return true;
    return false;
}

bool MountManager::anyOnDisk(int diskNumber) const
{
    for (const Mount *m : m_mounts)
        if (diskNumber >= 0 && m->req.diskNumber == diskNumber)
            return true;
    return false;
}
