#include "errors.h"

#include <QRegularExpression>
#include <QStringList>
#include <windows.h>

#include "hfscore/status.h"

QString win32Message(quint32 err)
{
    wchar_t *msg = nullptr;
    // English text where Windows has it (the GUI is in English), else the system language
    const DWORD flags = FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS;
    if (!FormatMessageW(flags, nullptr, err, MAKELANGID(LANG_ENGLISH, SUBLANG_ENGLISH_US),
                        reinterpret_cast<wchar_t *>(&msg), 0, nullptr))
        FormatMessageW(flags, nullptr, err, 0, reinterpret_cast<wchar_t *>(&msg), 0, nullptr);
    QString s = msg ? QString::fromWCharArray(msg).trimmed() : QString();
    if (msg)
        LocalFree(msg);
    if (s.isEmpty())
        s = QStringLiteral("Windows error %1").arg(err);
    return s;
}

QString ntStatusMessage(quint32 nt)
{
    switch (nt) {
    case 0xC0000035: return QStringLiteral("the name (drive letter) is already in use");
    case 0xC0000022: return QStringLiteral("access denied");
    case 0xC0000185: return QStringLiteral("device I/O error");
    case 0xC0000102: return QStringLiteral("corrupt file system structure");
    case 0xC000007F: return QStringLiteral("the volume is full");
    case 0xC00000A2: return QStringLiteral("the volume is write-protected");
    case 0xC000000E: return QStringLiteral("device not found");
    case 0xC0000034: return QStringLiteral("object not found");
    case 0xC00000BB: return QStringLiteral("operation not supported");
    case 0xC000009A: return QStringLiteral("insufficient resources");
    case 0xC0000043: return QStringLiteral("the file is in use by another process");
    }
    return QStringLiteral("NTSTATUS 0x%1").arg(QString::number(nt, 16).toUpper());
}

QString statusMessage(const hfs::Status &s)
{
    if (s.ok())
        return QStringLiteral("OK");
    QString r;
    switch (s.code) {
    case hfs::Err::Io: r = QStringLiteral("Media read/write error"); break;
    case hfs::Err::Corrupt: r = QStringLiteral("Corrupt volume structure"); break;
    case hfs::Err::NotFound: r = QStringLiteral("Not found"); break;
    case hfs::Err::NotDir: r = QStringLiteral("Not a folder"); break;
    case hfs::Err::IsDir: r = QStringLiteral("Is a folder"); break;
    case hfs::Err::Invalid: r = QStringLiteral("Invalid parameter"); break;
    case hfs::Err::Unsupported: r = QStringLiteral("Not supported"); break;
    case hfs::Err::Exists: r = QStringLiteral("Already exists"); break;
    case hfs::Err::NotEmpty: r = QStringLiteral("Folder not empty"); break;
    case hfs::Err::NoSpace: r = QStringLiteral("Not enough space"); break;
    case hfs::Err::Denied: r = QStringLiteral("Operation not permitted"); break;
    case hfs::Err::Ok: break;
    }
    if (!s.msg.empty())
        r += QStringLiteral(" (") + QString::fromStdString(s.msg) + QLatin1Char(')');
    if (s.win32)
        r += QStringLiteral(": ") + win32Message(s.win32);
    return r;
}

namespace {

struct Rule
{
    const char *needle; // case-insensitive substring of the line
    const char *text;   // explanation (UTF-8); %L = LBA text, %M = mount point
};

// Order matters: the first match wins.
const Rule kRules[] = {
    {"WinFsp is not installed",
     "WinFsp is not installed. Install WinFsp 2.x (https://winfsp.dev) and try again."},
    {"cannot mount at",
     "Could not assign drive letter %M: it is already in use. Pick another letter."},
    {"volume is not clean",
     "The volume was not cleanly unmounted: writing is not possible. Replay the journal "
     "(the \"Replay journal…\" button) or repair the volume (Tools → Check and repair volume…)."},
    {"a repair of this volume was interrupted",
     "A repair of this volume was interrupted. Restore its backup first (Tools → Undo replay / "
     "repair…), check the media and the connection, then repair again."},
    {"REPAIR FAILED",
     "The repair stopped with an error. The volume is marked as being repaired: undo it from the "
     "backup (Tools → Undo replay / repair…), check the media, then repair again."},
    {"the volume changed since the dry run",
     "The volume changed after the check: nothing was written. Refresh the list and try again."},
    {"would be on the disk being repaired",
     "The backup cannot be stored on the disk being repaired. Nothing was written."},
    {"still does not check clean",
     "The repair would not leave the volume consistent: nothing will be written. Check the volume "
     "on a Mac (Disk Utility → First Aid)."},
    {"disks and partitions are written only through a journal",
     "This volume has no journal and pandata-hfsmount was not allowed to write it without one "
     "(--allow-unjournaled). Mount it read-write from the program again."},
    {"volume is not consistent",
     "The volume has no journal and does not check clean: nothing was written, writing on top "
     "of the damage would spread it. Check and repair it first (Tools → Check and repair "
     "volume…)."},
    {"inside an HFS wrapper",
     "The volume is inside a classic HFS wrapper: writing and journal replay are not "
     "supported, read-only."},
    {"cannot get write access",
     "No exclusive access to the partition: a Windows volume on it is in use. Close the "
     "programs and Explorer windows using it and try again."},
    {"switched to read-only",
     "Write error on the media: the volume was switched to read-only. Unmount it and "
     "check the media and the connection."},
    {"journal commit failed",
     "Journal write error: the volume was switched to read-only. Unmount it and check "
     "the media and the connection."},
    {"NOT closed cleanly",
     "The volume was not closed cleanly: check it before the next write (Tools → Check and repair "
     "volume…)."},
    {"encrypted images are not supported",
     "The image is encrypted: not supported. Decrypt it on a Mac: "
     "hdiutil convert in.dmg -format UDRW -o out.dmg"},
    {"LZMA-compressed image",
     "The image is LZMA-compressed (ULMO): not supported yet. Convert it on a Mac: "
     "hdiutil convert in.dmg -format UDZO -o out.dmg"},
    {"segmented image",
     "The image is split into several .dmgpart files: join it on a Mac (hdiutil convert)."},
    {"layout is not known yet",
     "This sparse image uses an extended band table that is not supported yet. Convert it on a "
     "Mac (hdiutil convert -format UDRW) or send a sample to the developers."},
    {"no HFS+/HFSX volume found", "No HFS+/HFSX volume found on the device."},
    {"holds the Windows system", "This is the Windows system disk: formatting is not allowed."},
    {"overlaps the Windows system volume",
     "The partition overlaps the Windows system volume: formatting is not allowed."},
    {"the area holds a file system",
     "The partition holds a file system, and it will be destroyed. If that is really "
     "what you want, tick \"Destroy the existing file system\"."},
    {"not confirmed", "Formatting was not confirmed: nothing was written."},
    {"partition table changed",
     "The partition table changed after the check: nothing was written. Refresh the list."},
    {"journal changed since the dry run",
     "The journal changed after the check: nothing was written. Refresh the list and try again."},
    {"--allow-truncate",
     "The journal is damaged. The complete transactions up to the damage can be replayed "
     "and the rest discarded (as macOS does)."},
    {"journal replay cannot make this volume clean",
     "A journal replay will not make this volume clean: it needs a repair (Tools → Check and repair "
     "volume…)."},
    {"backup failed",
     "Could not save the backup: nothing was written."},
    {"REPLAY FAILED",
     "The journal replay stopped with an error. It can be repeated or undone "
     "(Tools → Undo journal replay…)."},
    {"FORMAT FAILED",
     "Formatting stopped with an error: the partition has no volume now. Format it again."},
    {"FORMAT CHECK FAILED", "Formatting finished, but the check of the new volume failed."},
    {"I/O error", "Media read/write error%L. The media is damaged or disconnected."},
    {"Corrupt", "Corrupt volume structure%L."},
};

QString textOf(const Rule &r, const ChildLine &l)
{
    QString t = QString::fromUtf8(r.text);
    t.replace(QStringLiteral("%L"), l.fields.lba >= 0
                                         ? QStringLiteral(" (LBA %1)").arg(l.fields.lba)
                                         : QString());
    t.replace(QStringLiteral("%M"), l.mountPoint);
    t.replace(QStringLiteral("  "), QStringLiteral(" "));
    return t;
}

} // namespace

ChildLine parseChildLine(const QString &line, bool fromStderr, quint32 sectorSize)
{
    ChildLine l;
    l.text = line.trimmed();
    const QString &t = l.text;

    static const QRegularExpression reMounted(QStringLiteral("^MOUNTED (\\S+)"));
    static const QRegularExpression reMountAt(QStringLiteral("cannot mount at (\\S+?):? 0x"));
    static const QRegularExpression reOffset(QStringLiteral("(?:\\bat |@)(\\d{3,})"));
    static const QRegularExpression reNt(QStringLiteral("(?:NTSTATUS |: )0x([0-9A-Fa-f]{8})"));
    static const QRegularExpression reWin32(QStringLiteral("win32 (\\d+)"));
    static const QRegularExpression rePct(QStringLiteral("^(\\d{1,3})%$"));

    QRegularExpressionMatch m;
    if ((m = reMounted.match(t)).hasMatch()) {
        l.mounted = true;
        l.mountPoint = m.captured(1);
    }
    if (t.startsWith(QLatin1String("UNMOUNTED")))
        l.unmounted = true;
    if ((m = rePct.match(t)).hasMatch())
        l.progress = m.captured(1).toInt();
    if ((m = reMountAt.match(t)).hasMatch())
        l.mountPoint = m.captured(1);
    if ((m = reOffset.match(t)).hasMatch()) {
        l.offset = m.captured(1).toLongLong();
        if (sectorSize)
            l.fields.lba = l.offset / sectorSize;
    }
    if ((m = reNt.match(t)).hasMatch())
        l.fields.ntstatus = m.captured(1).toUInt(nullptr, 16);
    if ((m = reWin32.match(t)).hasMatch())
        l.fields.win32 = m.captured(1).toUInt();

    // Level
    const QString lower = t.toLower();
    const bool error = lower.startsWith(QLatin1String("error")) || t.contains(QLatin1String("FAILED")) ||
                       lower.contains(QLatin1String("refused")) ||
                       lower.startsWith(QLatin1String("cannot ")) ||
                       t.contains(QLatin1String("NOT closed cleanly")) ||
                       t.contains(QLatin1String("not clean:")) ||
                       t.contains(QLatin1String("WinFsp is not installed"));
    if (error)
        l.level = LogLevel::Error;
    else if (lower.startsWith(QLatin1String("warning")) || t.contains(QLatin1String("WARNING")) ||
             t.contains(QLatin1String("with I/O or corruption errors")))
        l.level = LogLevel::Warn;
    else if (lower.startsWith(QLatin1String("note")) || l.progress >= 0 || !fromStderr)
        l.level = LogLevel::Info;
    else
        l.level = LogLevel::Warn;

    for (const Rule &r : kRules)
        if (t.contains(QLatin1String(r.needle), Qt::CaseInsensitive)) {
            if (l.level == LogLevel::Info)
                break; // explanations are for problems only
            l.human = textOf(r, l);
            break;
        }
    if (l.human.isEmpty() && l.fields.win32 && l.level != LogLevel::Info &&
        t.startsWith(QLatin1String("cannot open")))
        l.human = QStringLiteral("Could not open the device: ") + win32Message(l.fields.win32);
    return l;
}

QString explainFailure(const QStringList &lines)
{
    QStringList human;
    QString lastError;
    for (const QString &s : lines)
        if (s.startsWith(QLatin1String("usage:")) || s.startsWith(QLatin1String("pandata-hfsmount 0.")))
            return QStringLiteral("pandata-hfsmount.exe rejected the parameters (pandata-hfsgui and pandata-hfsmount versions "
                                  "do not match?). See the log for details.");
    for (const QString &s : lines) {
        const ChildLine l = parseChildLine(s, true);
        if (!l.human.isEmpty() && !human.contains(l.human))
            human << l.human;
        if (l.level == LogLevel::Error)
            lastError = l.text;
    }
    if (human.isEmpty() && !lastError.isEmpty())
        human << lastError;
    return human.join(QLatin1Char('\n'));
}
