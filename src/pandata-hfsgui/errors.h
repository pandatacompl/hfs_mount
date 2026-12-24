#pragma once
// Error code -> human readable text (stage 9), and parsing of pandata-hfsmount's output lines into
// log level / LBA / NTSTATUS / win32 + a plain-language explanation.
#include <QString>

#include "logger.h"

namespace hfs {
struct Status;
}

QString win32Message(quint32 err);        // system text (Windows UI language)
QString ntStatusMessage(quint32 nt);      // known NTSTATUS codes, else "NTSTATUS 0x…"
QString statusMessage(const hfs::Status &s); // hfscore status, plain language

struct ChildLine
{
    LogLevel  level = LogLevel::Info;
    QString   text;       // the line as printed
    QString   human;      // explanation for the user, empty if none is known
    qint64    offset = -1;// byte offset on the device mentioned in the line
    LogFields fields;     // lba (offset / sector), ntstatus, win32
    // pandata-hfsmount mount protocol
    bool      mounted = false;   // "MOUNTED X: (…)"
    QString   mountPoint;        // "X:"
    bool      unmounted = false; // "UNMOUNTED"
    int       progress = -1;     // "  42%" (format)
};

// fromStderr: the line came from stderr (warnings/errors unless recognized as notes).
ChildLine parseChildLine(const QString &line, bool fromStderr, quint32 sectorSize = 512);

// Plain-language explanation for the output of a failed pandata-hfsmount run (all its lines):
// the explanations of the recognized lines, else the last error-looking line.
QString explainFailure(const QStringList &lines);
