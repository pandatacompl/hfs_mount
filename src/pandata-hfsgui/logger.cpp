#include "logger.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QMutexLocker>

const char *logLevelName(LogLevel l)
{
    switch (l) {
    case LogLevel::Debug: return "DEBUG";
    case LogLevel::Info: return "INFO";
    case LogLevel::Warn: return "WARN";
    case LogLevel::Error: return "ERROR";
    }
    return "?";
}

Logger &Logger::instance()
{
    static Logger l;
    return l;
}

bool Logger::open(const QString &dir, qint64 maxBytes, int keep)
{
    QMutexLocker g(&m_lock);
    m_maxBytes = maxBytes;
    m_keep = keep;
    if (!QDir().mkpath(dir))
        return false;
    m_dir = dir;
    QFile f(filePath());
    return f.open(QIODevice::Append | QIODevice::Text);
}

QString Logger::filePath() const
{
    return m_dir.isEmpty() ? QString() : QDir(m_dir).filePath(QStringLiteral("pandata-hfsgui.log"));
}

QString Logger::formatLine(const QString &time, LogLevel level, const QString &op,
                           const QString &msg, const LogFields &f)
{
    QString s = time + QLatin1Char(' ') +
                QString::fromLatin1(logLevelName(level)).leftJustified(5) + QLatin1Char(' ');
    if (!op.isEmpty())
        s += QLatin1Char('[') + op + QStringLiteral("] ");
    QString m = msg;
    m.replace(QLatin1Char('\n'), QStringLiteral(" / "));
    m.remove(QLatin1Char('\r'));
    s += m;
    QStringList extra;
    if (f.lba >= 0)
        extra << QStringLiteral("LBA=%1").arg(f.lba);
    if (f.ntstatus)
        extra << QStringLiteral("NTSTATUS=0x") +
                     QString::number(f.ntstatus, 16).toUpper().rightJustified(8, QLatin1Char('0'));
    if (f.win32)
        extra << QStringLiteral("win32=%1").arg(f.win32);
    if (!extra.isEmpty())
        s += QStringLiteral(" | ") + extra.join(QLatin1Char(' '));
    return s;
}

void Logger::rotateLocked()
{
    const QString base = filePath();
    QFileInfo fi(base);
    if (!fi.exists() || fi.size() < m_maxBytes)
        return;
    QDir d(m_dir);
    auto name = [&](int i) { return d.filePath(QStringLiteral("pandata-hfsgui.%1.log").arg(i)); };
    QFile::remove(name(m_keep));
    for (int i = m_keep - 1; i >= 1; --i)
        if (QFile::exists(name(i)))
            QFile::rename(name(i), name(i + 1));
    QFile::rename(base, name(1));
}

void Logger::write(LogLevel level, const QString &op, const QString &msg, const LogFields &f)
{
    const QString line = formatLine(
        QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH:mm:ss.zzz")), level,
        op, msg, f);
    {
        QMutexLocker g(&m_lock);
        if (!m_dir.isEmpty()) {
            rotateLocked();
            QFile file(filePath());
            if (file.open(QIODevice::Append)) {
                const QByteArray b = line.toUtf8() + "\r\n";
                file.write(b);
            }
        }
    }
    emit lineAdded(int(level), line);
}

void logInfo(const QString &op, const QString &msg)
{
    Logger::instance().write(LogLevel::Info, op, msg);
}

void logWarn(const QString &op, const QString &msg, const LogFields &f)
{
    Logger::instance().write(LogLevel::Warn, op, msg, f);
}

void logError(const QString &op, const QString &msg, const LogFields &f)
{
    Logger::instance().write(LogLevel::Error, op, msg, f);
}
