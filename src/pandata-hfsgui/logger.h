#pragma once
// Log file with rotation (stage 9): one line per event
//   2026-11-26 14:03:12.481 ERROR [mount disk3p2 X:] read failed | LBA=409640 NTSTATUS=0xC0000185
// Level, local time, operation, message, then the optional LBA / NTSTATUS / win32 fields.
// pandata-hfsgui.log grows to maxBytes, then becomes pandata-hfsgui.1.log (… up to keep files).
// Thread-safe; every line is also emitted as lineAdded() for the log pane.
#include <QMutex>
#include <QObject>
#include <QString>

enum class LogLevel { Debug, Info, Warn, Error };

const char *logLevelName(LogLevel l);

struct LogFields
{
    qint64   lba = -1;     // -1: none
    quint32  ntstatus = 0; // 0: none
    quint32  win32 = 0;    // 0: none
};

class Logger : public QObject
{
    Q_OBJECT
public:
    static Logger &instance();

    // dir: created if missing. Returns false if the file cannot be opened (logging then
    // only goes to the pane).
    bool open(const QString &dir, qint64 maxBytes = 5 * 1024 * 1024, int keep = 5);
    QString dir() const { return m_dir; }
    QString filePath() const;

    void write(LogLevel level, const QString &op, const QString &msg,
               const LogFields &f = LogFields());

    // Formats one line (no newline) - exposed for tests.
    static QString formatLine(const QString &time, LogLevel level, const QString &op,
                              const QString &msg, const LogFields &f);

signals:
    void lineAdded(int level, const QString &line);

private:
    Logger() = default;
    void rotateLocked();

    QMutex  m_lock;
    QString m_dir;
    qint64  m_maxBytes = 0;
    int     m_keep = 0;
};

// Shorthands
void logInfo(const QString &op, const QString &msg);
void logWarn(const QString &op, const QString &msg, const LogFields &f = LogFields());
void logError(const QString &op, const QString &msg, const LogFields &f = LogFields());
