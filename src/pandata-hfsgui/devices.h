#pragma once
// Disks / images -> partitions -> HFS+ volumes, for the main window (stage 9). Pure data, no
// widgets; scanning runs on a worker thread (read-only, never writes or locks anything).
#include <QString>
#include <QStringList>
#include <QVector>

#include "hfscore/journal.h"

struct VolumeInfo
{
    quint64 offset = 0;      // byte offset of the HFS+ volume on the device
    quint64 size = 0;        // totalBlocks * blockSize
    quint64 freeBytes = 0;
    quint32 blockSize = 0;
    bool    inWrapper = false;
    bool    heuristic = false; // found at a guessed offset (no / damaged partition table)
    bool    hfsx = false;
    bool    caseSensitive = false;
    QString name;              // NFC, '/' as on a Mac
    bool    haveHealth = false;
    hfs::VolumeHealth health;
    QString error;             // health / open problem (plain language)
};

struct PartRow
{
    int     index = 0;         // partition number; 0 = no partition entry
    quint64 offset = 0;
    quint64 length = 0;
    QString typeName;          // "Apple HFS", "Microsoft basic data", …
    QString partName;          // GPT/APM name
    bool    hfsType = false;   // the type says HFS+ (else macOS will not mount it)
    bool    truncated = false; // extends past the device end
    bool    wholeDevice = false; // the whole image (no partition table)
    QStringList winVolumes;    // "E:\ NTFS "Data""
    bool    winSystem = false; // overlaps the Windows system volume
    bool    winFs = false;     // a Windows volume with a file system on it
    bool    hasVolume = false;
    VolumeInfo vol;
    bool    stale = false;     // mounted, but the last scan could not read it (keepMountedRows)

    bool mountable() const { return hasVolume; }
    // Key for MountManager::find(): the volume offset.
    quint64 mountKey() const { return hasVolume ? vol.offset : offset; }
};

struct SourceInfo
{
    enum Kind { Disk, Image };
    Kind    kind = Disk;
    QString path;              // \\.\PhysicalDriveN or the image file
    int     diskNumber = -1;
    QString model, serial, bus;
    quint64 size = 0;
    quint32 sectorSize = 512;
    bool    removable = false;
    bool    system = false;    // holds the Windows system
    QString scheme;            // GPT / MBR / APM / empty
    QStringList warnings;      // partition table damage, notes
    QString error;             // could not be opened / read
    QString container;         // images: "UDIF UDZO (zlib)", "sparse image (…)" (stage 11)
    bool    readOnlyContainer = false; // a container layer that cannot be written
    QString readOnlyWhy;
    QVector<PartRow> rows;

    QString title() const;     // one line for the tree
    QString key() const { return path.toLower(); }
};

// Scans every disk (enumerateDisks) and every image file given.
QVector<SourceInfo> scanSources(const QStringList &images, QString *diskError = nullptr);
SourceInfo scanImage(const QString &path);

// A mounted volume stays listed even when a scan cannot read it (the disk is resetting or has
// read errors): without its row the window shows it as unmounted and offers no "Unmount",
// while pandata-hfsmount is still running. Such rows are taken over from `old` and marked stale.
struct MountedAt
{
    QString path;       // SourceInfo::path
    quint64 offset = 0; // of the volume
};
void keepMountedRows(QVector<SourceInfo> &fresh, const QVector<SourceInfo> &old,
                     const QVector<MountedAt> &mounted);

QString humanSize(quint64 bytes);

// Plain-language state of a volume: text + severity (0 ok, 1 warning/yellow, 2 problem/red).
QString healthText(const VolumeInfo &v, int *severity = nullptr);

// What may be done with a row (reason: why not, for tooltips / the warning banner).
bool canMountRw(const SourceInfo &s, const PartRow &r, QString *reason);
// Writing goes without a journal on a physical disk (stage 14): pandata-hfsmount gets
// --allow-unjournaled (the banner warns; the volume is checked before the first write).
bool writesUnjournaled(const SourceInfo &s, const PartRow &r);
bool canReplay(const SourceInfo &s, const PartRow &r, QString *reason);
// The repair (stage 12, pandata-hfsmount repair) may be tried; the check itself tells whether it can.
bool canRepair(const SourceInfo &s, const PartRow &r, QString *reason);
bool canFormat(const SourceInfo &s, const PartRow &r, QString *reason);
