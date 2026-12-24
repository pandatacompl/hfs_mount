#pragma once
// Running pandata-hfsmount.exe (stage 9). Every mount is its own pandata-hfsmount process: a crash in one
// file system never takes the window or other mounts down, and the GUI shares the CLI's
// tested code paths (safety checks, journal, format). The GUI stops a mount through a named
// event (--stop-event); if the GUI dies, the child notices (--parent) and unmounts cleanly.
// Output lines are parsed (errors.h) and written to the log.
#include <QHash>
#include <QObject>
#include <QProcess>
#include <QStringList>

#include "errors.h"

QString hfsmountExe(); // next to pandata-hfsgui.exe

// Splits a process' stdout / stderr into lines (\n, \r\n and \r: format progress).
class ProcessLines : public QObject
{
    Q_OBJECT
public:
    ProcessLines(QProcess *p, QObject *parent);
    void flush(); // emit what is left (call after the process finished)

signals:
    void line(const QString &text, bool fromStderr);

private:
    void read(bool err);
    QProcess  *m_proc;
    QByteArray m_buf[2];
};

void applyNoWindow(QProcess *p); // no console window for the child

// One pandata-hfsmount command run to completion (replay, format, …).
class ToolRun : public QObject
{
    Q_OBJECT
public:
    ToolRun(const QString &op, quint32 sectorSize, QObject *parent = nullptr);
    void start(const QStringList &args);
    bool running() const { return m_proc && m_proc->state() != QProcess::NotRunning; }
    const QStringList &lines() const { return m_lines; }
    QString output() const { return m_lines.join(QLatin1Char('\n')); }
    int exitCode() const { return m_exit; }

signals:
    void progress(int percent);
    void lineAdded(const ChildLine &l);
    void finished(int exitCode);

private:
    QString  m_op;
    quint32  m_sector;
    QProcess *m_proc = nullptr;
    ProcessLines *m_lines_ = nullptr;
    QStringList m_lines;
    int m_exit = -1;
};

struct MountRequest
{
    QString source;       // device path or image file
    QString label;        // for the log / messages: "disk3p2 "Backup""
    int     diskNumber = -1;
    quint32 sectorSize = 512;
    quint64 offset = 0;
    QString letter;       // "X:" or "*"
    bool    rw = false;
    QString owner;        // "501:80" (rw only)
    bool    unjournaled = false; // rw on a disk without a journal (--allow-unjournaled)
};

class MountManager : public QObject
{
    Q_OBJECT
public:
    enum State { Starting, Mounted, Unmounting };
    struct Mount
    {
        int          id = 0;
        MountRequest req;
        State        state = Starting;
        QString      mountPoint;  // "X:" once mounted
        QStringList  output;
        bool         notClean = false;
        bool         writable = false;    // the MOUNTED line said READ-WRITE
        bool         writeFailed = false; // a write error switched the volume to read-only
        QProcess    *proc = nullptr;
        void        *stopEvent = nullptr; // HANDLE
        QString      op() const;
    };

    explicit MountManager(QObject *parent = nullptr);
    ~MountManager() override;

    int  mount(const MountRequest &r);  // returns the mount id
    void unmount(int id);
    void unmountAll();
    // Blocks (no event loop) until every child has exited or ms passed. Returns true if all
    // exited. Used at Windows shutdown / logoff.
    bool waitAll(int ms);
    void kill(int id);                  // last resort: the volume stays "not cleanly unmounted"

    const Mount *find(const QString &source, quint64 offset) const;
    const Mount *byId(int id) const;
    QList<const Mount *> mounts() const;
    bool anyOn(const QString &source) const;
    bool anyOnDisk(int diskNumber) const;
    int  count() const { return m_mounts.size(); }

signals:
    void changed();
    void mounted(int id, const QString &mountPoint);
    void writeError(int id); // the mounted volume switched itself to read-only
    void mountFailed(const QString &label, const QString &explanation, const QString &output);
    void unmounted(const QString &label, bool clean, const QString &explanation);
    void unmountSlow(int id); // still running 60 s after the stop request

private:
    void onLine(int id, const QString &text, bool err);
    void onFinished(int id, int exitCode, QProcess::ExitStatus st);

    QHash<int, Mount *> m_mounts;
    int m_nextId = 1;
};
