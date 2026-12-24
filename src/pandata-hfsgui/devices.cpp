#include "devices.h"

#include <QFileInfo>
#include <QLocale>
#include <algorithm>
#include <cstring>
#include <memory>
#include <windows.h>

#include "errors.h"
#include "hfscore/block_device.h"
#include "hfscore/partition.h"
#include "hfscore/source.h"
#include "hfscore/unicode.h"
#include "hfscore/volume.h"
#include "hfscore/volume_scan.h"
#include "hfscore/win_disk.h"

namespace {

QString fromStd(const std::string &s) { return QString::fromStdString(s).trimmed(); }

QString winVolumeText(const hfs::WinVolume &v)
{
    QStringList mps;
    for (const std::wstring &m : v.mountPoints)
        mps << QString::fromStdWString(m);
    QString t = mps.isEmpty() ? QStringLiteral("(no letter)") : mps.join(QLatin1Char(','));
    t += QLatin1Char(' ') + (v.fsName.empty() ? QStringLiteral("?") : QString::fromStdWString(v.fsName));
    if (!v.label.empty())
        t += QStringLiteral(" \"") + QString::fromStdWString(v.label) + QStringLiteral("\"");
    if (v.isSystem)
        t += QStringLiteral(" [system]");
    return t;
}

void fillVolume(hfs::BlockDevice &dev, const hfs::FoundVolume &fv, VolumeInfo &out)
{
    out.offset = fv.probe.volumeOffset;
    out.size = fv.volumeSize();
    out.blockSize = fv.probe.blockSize;
    out.freeBytes = quint64(fv.probe.freeBlocks) * fv.probe.blockSize;
    out.inWrapper = fv.probe.inHfsWrapper;
    out.heuristic = fv.heuristic;
    out.hfsx = fv.probe.kind == hfs::VolumeKind::Hfsx;
    hfs::Status st = hfs::assessVolume(dev, out.offset, out.health);
    out.haveHealth = st.ok();
    if (!st)
        out.error = QStringLiteral("Journal state unknown: ") + statusMessage(st);
    hfs::VolumeOptions vo;
    if (fv.hasPartition && fv.partition.offset + fv.partition.length > out.offset)
        vo.areaSize = fv.partition.offset + fv.partition.length - out.offset;
    vo.catalogCacheNodes = 16;
    vo.extentsCacheNodes = 8;
    vo.attributesCacheNodes = 8;
    std::unique_ptr<hfs::Volume> v;
    st = hfs::Volume::open(dev, out.offset, v, vo);
    if (st) {
        out.name = QString::fromStdU16String(
            hfs::composeNfc(hfs::catalogToPosixName(v->volumeName())));
        out.caseSensitive = v->caseSensitive();
        out.hfsx = v->isHfsx();
    } else if (out.error.isEmpty()) {
        out.error = QStringLiteral("The volume does not open: ") + statusMessage(st);
    }
}

void fillRows(hfs::BlockDevice &dev, SourceInfo &s, const std::vector<hfs::WinVolume> &winVols)
{
    const hfs::ScanResult r = hfs::scanDevice(dev);
    s.scheme = r.table.scheme == hfs::PartScheme::None ? QString()
                                                       : QString::fromLatin1(hfs::schemeName(r.table.scheme));
    for (const std::string &w : r.table.warnings)
        s.warnings << fromStd(w);
    for (const std::string &n : r.notes)
        s.warnings << fromStd(n);
    if (r.table.hybridMbr)
        s.warnings << QStringLiteral("hybrid MBR (Boot Camp)");
    if (r.table.gptFromBackup)
        s.warnings << QStringLiteral("the primary GPT is damaged, using the backup copy");

    std::vector<bool> used(r.volumes.size(), false);
    for (const hfs::Partition &p : r.table.parts) {
        PartRow row;
        row.index = p.index;
        row.offset = p.offset;
        row.length = p.length;
        row.typeName = fromStd(p.typeName());
        row.partName = fromStd(p.name);
        row.hfsType = p.hfsType();
        row.truncated = p.truncated;
        for (size_t i = 0; i < r.volumes.size(); ++i) {
            const hfs::FoundVolume &fv = r.volumes[i];
            if (!used[i] && fv.hasPartition && fv.partition.index == p.index &&
                fv.partition.offset == p.offset) {
                used[i] = true;
                row.hasVolume = true;
                fillVolume(dev, fv, row.vol);
                break;
            }
        }
        if (s.diskNumber >= 0) {
            const quint64 a = p.offset, b = p.offset + p.length;
            for (const hfs::WinVolume &v : winVols)
                for (const hfs::DiskExtent &e : v.extents)
                    if (int(e.disk) == s.diskNumber && e.offset < b && a < e.offset + e.length) {
                        row.winVolumes << winVolumeText(v);
                        row.winSystem |= v.isSystem;
                        row.winFs |= !v.fsName.empty() && v.fsName != L"RAW";
                    }
        }
        s.rows.push_back(row);
    }
    for (size_t i = 0; i < r.volumes.size(); ++i) {
        if (used[i])
            continue;
        const hfs::FoundVolume &fv = r.volumes[i];
        PartRow row;
        row.index = fv.hasPartition ? fv.partition.index : 0;
        row.offset = fv.hasPartition ? fv.partition.offset : fv.probe.volumeOffset;
        row.length = fv.hasPartition ? fv.partition.length : fv.volumeSize();
        row.typeName = fv.hasPartition ? fromStd(fv.partition.typeName())
                                       : (fv.heuristic ? QStringLiteral("(found without a partition table)")
                                                       : QStringLiteral("(no partition table)"));
        row.hfsType = fv.hasPartition ? fv.partition.hfsType() : true;
        row.wholeDevice = !fv.hasPartition && fv.probe.volumeOffset == 0;
        row.hasVolume = true;
        fillVolume(dev, fv, row.vol);
        s.rows.push_back(row);
    }
    if (s.rows.isEmpty() && r.table.scheme == hfs::PartScheme::None) {
        PartRow row;
        row.wholeDevice = true;
        row.length = dev.size();
        row.typeName = QStringLiteral("(no partition table)");
        s.rows.push_back(row);
    }
}

} // namespace

QString humanSize(quint64 bytes)
{
    static const char *units[] = {"bytes", "KB", "MB", "GB", "TB", "PB"};
    double v = double(bytes);
    int u = 0;
    while (v >= 1024 && u < 5) {
        v /= 1024;
        ++u;
    }
    if (u == 0)
        return QStringLiteral("%1 bytes").arg(bytes);
    return QLocale::c().toString(v, 'f', v < 10 ? 2 : v < 100 ? 1 : 0) + QLatin1Char(' ') +
           QString::fromUtf8(units[u]);
}

QString SourceInfo::title() const
{
    if (kind == Image)
        return QStringLiteral("Image: ") + QFileInfo(path).fileName() +
               QStringLiteral(" (%1)").arg(humanSize(size));
    QString t = QStringLiteral("Disk %1: ").arg(diskNumber) +
                (model.isEmpty() ? QStringLiteral("(no name)") : model);
    QStringList attrs;
    if (!bus.isEmpty())
        attrs << bus;
    attrs << humanSize(size);
    if (!serial.isEmpty())
        attrs << QStringLiteral("S/N ") + serial;
    if (system)
        attrs << QStringLiteral("SYSTEM");
    return t + QStringLiteral(" (") + attrs.join(QStringLiteral(", ")) + QLatin1Char(')');
}

SourceInfo scanImage(const QString &path)
{
    SourceInfo s;
    s.kind = SourceInfo::Image;
    s.path = path;
    // Through the container layers (stage 11b): UDIF, sparse image / bundle.
    uint32_t err = 0;
    hfs::OpenedSource os;
    const hfs::Status st = hfs::openSource(path.toStdWString(), hfs::SourceOptions(), os, &err);
    s.container = QString::fromStdString(hfs::describeLayers(os));
    if (!st) {
        s.error = st.code == hfs::Err::Io && err ? QStringLiteral("Could not open: ") + win32Message(err)
                                                 : statusMessage(st);
        return s;
    }
    s.size = os.dev->size();
    s.sectorSize = os.dev->sectorSize();
    s.readOnlyContainer = os.readOnly;
    s.readOnlyWhy = QString::fromStdString(os.readOnlyWhy);
    for (const std::string &n : os.notes)
        s.warnings << fromStd(n);
    fillRows(*os.dev, s, {});
    return s;
}

QVector<SourceInfo> scanSources(const QStringList &images, QString *diskError)
{
    QVector<SourceInfo> out;
    std::wstring err;
    const std::vector<hfs::DiskInfo> disks = hfs::enumerateDisks(&err);
    if (diskError)
        *diskError = QString::fromStdWString(err);
    std::vector<hfs::WinVolume> winVols;
    for (const hfs::DiskInfo &d : disks)
        for (const hfs::WinVolume &v : d.volumes)
            winVols.push_back(v); // a volume may be listed under several disks: harmless
    for (const hfs::DiskInfo &d : disks) {
        SourceInfo s;
        s.kind = SourceInfo::Disk;
        s.path = QString::fromStdWString(d.path);
        s.diskNumber = int(d.number);
        s.model = (fromStd(d.vendor) + QLatin1Char(' ') + fromStd(d.product)).trimmed();
        s.serial = fromStd(d.serial);
        s.bus = QString::fromLatin1(hfs::busTypeName(d.busType));
        s.size = d.size;
        s.sectorSize = d.logicalSector;
        s.removable = d.removable;
        s.system = d.hostsSystem;
        uint32_t e = 0;
        auto dev = hfs::openDevice(d.path, false, &e);
        if (!dev) {
            s.error = e == ERROR_NOT_READY ? QStringLiteral("no media")
                                           : QStringLiteral("does not open: ") + win32Message(e);
        } else {
            if (!s.size)
                s.size = dev->size();
            fillRows(*dev, s, winVols);
        }
        out.push_back(s);
    }
    for (const QString &img : images)
        out.push_back(scanImage(img));
    return out;
}

void keepMountedRows(QVector<SourceInfo> &fresh, const QVector<SourceInfo> &old,
                     const QVector<MountedAt> &mounted)
{
    for (const MountedAt &m : mounted) {
        const SourceInfo *os = nullptr;
        const PartRow *orow = nullptr;
        for (const SourceInfo &s : old) {
            if (s.path.compare(m.path, Qt::CaseInsensitive) != 0)
                continue;
            for (const PartRow &r : s.rows)
                if (r.hasVolume && r.vol.offset == m.offset) {
                    os = &s;
                    orow = &r;
                }
        }
        if (!orow)
            continue;
        SourceInfo *fs = nullptr;
        for (SourceInfo &s : fresh)
            if (s.path.compare(m.path, Qt::CaseInsensitive) == 0)
                fs = &s;
        // The disk is gone from the list, or its number now belongs to another disk: show the
        // old one with its mounted volumes only (nothing else of it may be acted on).
        if (!fs || fs->serial != os->serial) {
            SourceInfo gone = *os;
            gone.rows.clear();
            gone.warnings = QStringList{QStringLiteral("the disk did not answer at the last scan")};
            if (fs) {
                *fs = gone;
            } else {
                fresh.push_back(gone);
                fs = &fresh.last();
            }
        }
        PartRow keep = *orow;
        keep.stale = true;
        int at = -1;
        bool listed = false;
        for (int i = 0; i < fs->rows.size(); ++i) {
            const PartRow &r = fs->rows[i];
            if (r.hasVolume)
                listed |= r.vol.offset == m.offset;
            else if (r.index == keep.index && r.offset == keep.offset)
                at = i;
        }
        if (listed)
            continue;
        if (at >= 0)
            fs->rows[at] = keep;
        else
            fs->rows.push_back(keep);
    }
}

QString healthText(const VolumeInfo &v, int *severity)
{
    int sev = 0;
    QString t;
    if (!v.haveHealth) {
        t = v.error.isEmpty() ? QStringLiteral("state unknown") : v.error;
        sev = 2;
    } else {
        const hfs::VolumeHealth &h = v.health;
        if (h.clean()) {
            t = h.journaled ? QStringLiteral("clean, journaled") : QStringLiteral("clean, not journaled");
        } else if (h.lastMountedVersion == hfs::kHfsMountRepairing) {
            t = QStringLiteral("a repair was interrupted — undo it from its backup");
            sev = 2;
        } else if (h.writtenUnjournaled()) {
            t = QStringLiteral("written without the journal and not closed — needs a repair");
            sev = 2;
        } else if (h.inconsistent) {
            t = QStringLiteral("marked inconsistent — needs a repair");
            sev = 2;
        } else if (h.journal == hfs::JournalState::External) {
            t = QStringLiteral("external journal — read-only");
            sev = 1;
        } else if (h.journal == hfs::JournalState::Invalid) {
            t = QStringLiteral("journal damaged — needs a repair");
            sev = 2;
        } else if (h.journal == hfs::JournalState::Pending) {
            t = QStringLiteral("DIRTY: journal not replayed");
            sev = 1;
        } else if (h.replayable()) {
            t = QStringLiteral("not cleanly unmounted (journal empty)");
            sev = 1;
        } else if (!h.journaled) {
            t = QStringLiteral("not cleanly unmounted, no journal — needs a repair");
            sev = 2;
        } else {
            t = QStringLiteral("dirty — read-only");
            sev = 1;
        }
        if (!v.error.isEmpty()) {
            t += QStringLiteral("; ") + v.error;
            sev = std::max(sev, 1);
        }
    }
    if (severity)
        *severity = sev;
    return t;
}

bool canMountRw(const SourceInfo &s, const PartRow &r, QString *reason)
{
    auto no = [&](const QString &why) {
        if (reason)
            *reason = why;
        return false;
    };
    if (s.readOnlyContainer)
        return no(s.readOnlyWhy.isEmpty() ? QStringLiteral("this image format is read-only") : s.readOnlyWhy);
    if (!r.hasVolume)
        return no(QStringLiteral("no HFS+ volume on the partition"));
    const VolumeInfo &v = r.vol;
    if (v.inWrapper)
        return no(QStringLiteral("volume inside an HFS wrapper: read-only"));
    if (!v.haveHealth || !v.health.clean())
        return no(QStringLiteral("volume not clean: read-only"));
    if (!v.error.isEmpty())
        return no(v.error);
    return true;
}

bool writesUnjournaled(const SourceInfo &s, const PartRow &r)
{
    return s.kind == SourceInfo::Disk && r.hasVolume && r.vol.haveHealth && !r.vol.health.journaled;
}

bool canReplay(const SourceInfo &s, const PartRow &r, QString *reason)
{
    auto no = [&](const QString &why) {
        if (reason)
            *reason = why;
        return false;
    };
    if (s.readOnlyContainer)
        return no(QStringLiteral("a journal replay writes, and ") +
                  (s.readOnlyWhy.isEmpty() ? QStringLiteral("this image format is read-only") : s.readOnlyWhy) +
                  QStringLiteral(" (the journal is applied in memory when mounted)"));
    if (!r.hasVolume)
        return no(QStringLiteral("no HFS+ volume on the partition"));
    const VolumeInfo &v = r.vol;
    if (!v.haveHealth)
        return no(QStringLiteral("journal state unknown"));
    if (v.health.clean())
        return no(QStringLiteral("the volume is clean, nothing to replay"));
    if (v.inWrapper)
        return no(QStringLiteral("a journal inside an HFS wrapper is not supported"));
    if (!v.health.replayable())
        return no(QStringLiteral("a journal replay will not make the volume clean — it needs a repair"));
    return true;
}

bool canRepair(const SourceInfo &s, const PartRow &r, QString *reason)
{
    auto no = [&](const QString &why) {
        if (reason)
            *reason = why;
        return false;
    };
    if (!r.hasVolume)
        return no(QStringLiteral("no HFS+ volume on the partition"));
    if (s.readOnlyContainer)
        return no(QStringLiteral("a repair writes, and ") +
                  (s.readOnlyWhy.isEmpty() ? QStringLiteral("this image format is read-only") : s.readOnlyWhy) +
                  QStringLiteral(" (convert it to a raw image first)"));
    const VolumeInfo &v = r.vol;
    if (v.inWrapper)
        return no(QStringLiteral("volumes inside an HFS wrapper cannot be repaired here"));
    if (v.haveHealth && v.health.journal == hfs::JournalState::Pending)
        return no(QStringLiteral("the journal has not been replayed: replay it first, then check the volume"));
    if (v.haveHealth && v.health.journal == hfs::JournalState::External)
        return no(QStringLiteral("journal on another device: not supported"));
    return true;
}

bool canFormat(const SourceInfo &s, const PartRow &r, QString *reason)
{
    auto no = [&](const QString &why) {
        if (reason)
            *reason = why;
        return false;
    };
    if (s.kind == SourceInfo::Disk && s.system)
        return no(QStringLiteral("Windows system disk"));
    if (s.readOnlyContainer)
        return no(s.readOnlyWhy.isEmpty() ? QStringLiteral("this image format is read-only") : s.readOnlyWhy);
    if (r.winSystem)
        return no(QStringLiteral("Windows system volume"));
    if (r.truncated)
        return no(QStringLiteral("partition extends past the end of the device"));
    if (r.index == 0 && !(s.kind == SourceInfo::Image && r.wholeDevice))
        return no(s.kind == SourceInfo::Disk
                      ? QStringLiteral("only a partition can be formatted; partition the disk with Windows tools")
                      : QStringLiteral("select a partition"));
    return true;
}
