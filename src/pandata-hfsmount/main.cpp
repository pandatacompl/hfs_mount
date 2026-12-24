// pandata-hfsmount — WinFsp host process.
// Commands:
//   pandata-hfsmount demo  [-m X:|*] [-t seconds] [-d debugflags]   PoC mount of a static in-memory tree
//   pandata-hfsmount disks                                           physical disks + Windows volumes
//   pandata-hfsmount scan  <device|image|diskN|all>                  partition table + HFS+ volumes
//   pandata-hfsmount probe <device|image|diskN> [byteOffset]         HFS+/HFSX volume header probe
//   pandata-hfsmount write-selftest <device|diskN> <byteOffset> --yes
//        locks/dismounts Windows volumes over one sector at byteOffset, then rewrites that
//        sector with its own content (identity write) to verify the raw write path.
//   pandata-hfsmount info|ls|tree|cat|check <device|image> [-o byteOffset] ...   (read-only, stage 2)
//   pandata-hfsmount mount <device|image> [-o byteOffset] [-m X:|*] [-t sec] [-d flags]
//        [--symlinks reparse|file]                        WinFsp read-only mount (stage 3)
//   pandata-hfsmount journal|replay|replay-undo ...               journal state / replay (stage 5)
//   pandata-hfsmount journal ... --enable|--disable               journal on / off (journal_toggle.h)
//   pandata-hfsmount mkdir|put|rm|mv ...                          write tools (stages 6-7)
//   pandata-hfsmount ln / xattr --set|--rm ...                    hard links, xattrs (stage 8)
//   pandata-hfsmount format ... / --owner UID:GID                 format, owner of new files (8a)
//   images: .dmg (UDIF), .sparseimage, .sparsebundle       compressed / sparse images (11)
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <cwchar>
#include <cwctype>
#include <functional>
#include <io.h>
#include <string>
#include <vector>
#include <windows.h>

#include "demo_fs.h"
#include "hfs_fs.h"
#include "hfscore/block_device.h"
#include "hfscore/cow_device.h"
#include "hfscore/source.h"
#include "hfscore/synth_image.h"
#include "hfscore/decmpfs.h"
#include "hfscore/format.h"
#include "hfscore/journal.h"
#include "hfscore/journal_toggle.h"
#include "hfscore/hfs_probe.h"
#include "hfscore/partition_edit.h"
#include "hfscore/repair.h"
#include "hfscore/unicode.h"
#include "hfscore/volume.h"
#include "hfscore/volume_check.h"
#include "hfscore/volume_write.h"
#include "hfscore/version.h"
#include "hfscore/volume_scan.h"
#include "hfscore/win_disk.h"
#include "winfsp_loader.h"

// MinGW CRT: no wildcard expansion of the command line ("-m *" = first free drive letter
// was expanded into the file names of the current folder).
extern "C" int _dowildcard;
int _dowildcard = 0;

namespace {

int usage()
{
    std::fprintf(stderr,
                 "pandata-hfsmount " PANDATA_HFSMOUNT_VERSION_STR "\n"
                 "Copyright (C) 2026 Pandata Sp. z o.o. GNU GPL v3 or later, no warranty.\n"
                 "WinFsp - Windows File System Proxy, Copyright (C) Bill Zissimopoulos\n"
                 "https://github.com/winfsp/winfsp\n"
                 "usage:\n"
                 "  pandata-hfsmount demo [-m X:|*] [-t seconds] [-d debugflags]\n"
                 "  pandata-hfsmount disks\n"
                 "  pandata-hfsmount scan <device|image|diskN|all>\n"
                 "  pandata-hfsmount probe <device|image|diskN> [byteOffset]\n"
                 "  pandata-hfsmount write-selftest <device|diskN> <byteOffset> --yes\n"
                 "  pandata-hfsmount info  <device|image> [-o byteOffset]\n"
                 "  pandata-hfsmount ls    <device|image> [-o byteOffset] [/path]\n"
                 "  pandata-hfsmount tree  <device|image> [-o byteOffset] [/path]\n"
                 "  pandata-hfsmount cat   <device|image> [-o byteOffset] /path[:rsrc|:raw|:@xattr] [outFile]\n"
                 "                 (default: contents, decompressed for decmpfs files)\n"
                 "  pandata-hfsmount xattr <device|image> [-o byteOffset] /path\n"
                 "  pandata-hfsmount xattr <dev|image> [-o byteOffset] /path --set name <value|@file>\n"
                 "  pandata-hfsmount xattr <dev|image> [-o byteOffset] /path --rm name\n"
                 "  pandata-hfsmount ln    <dev|image> [-o byteOffset] /existing /newlink   (hard link)\n"
                 "  pandata-hfsmount ln    X:\\existing X:\\newlink   (on a read-write mount)\n"
                 "  pandata-hfsmount check <device|image> [-o byteOffset]\n"
                 "  pandata-hfsmount make-decmpfs <type> <input> <xattrOut> <rsrcOut>   (test images)\n"
                 "  pandata-hfsmount make-test-image <udrw|udzo|udbz|ulfo|udco|udzo-rsrc|sparseimage|\n"
                 "                 sparsebundle> <out> [--raw-disk out.img]\n"
                 "                 (synthetic stage 11 images)\n"
                 "  pandata-hfsmount mount <device|image> [-o byteOffset] [-m X:|*] [-t seconds]\n"
                 "                 [-d debugflags] [--symlinks reparse|file] [--rw [--sync ms]]\n"
                 "                 (--rw: read-write, clean volumes only; journaled volumes are\n"
                 "                  written through the journal (commit every --sync ms, default\n"
                 "                  1000); disks/partitions: journaled volumes, unjournaled\n"
                 "                  ones only with --allow-unjournaled: checked first, written\n"
                 "                  every --sync ms, a crash leaves them needing a repair)\n"
                 "                 [--stop-event NAME] [--parent PID]   (GUI: unmount when the\n"
                 "                  named event is set or process PID exits)\n"
                 "  (write commands and mount --rw: [--owner UID:GID] = owner of new files and\n"
                 "   folders, default 501:80; 99:99 = 'unknown' as before; [--allow-unjournaled])\n"
                 "  pandata-hfsmount format <image|diskN|device> [-p N | -o byteOffset --size bytes]\n"
                 "                 [-n name] [--hfsx] [--no-journal] [-b blockSize]\n"
                 "                 [--journal-size bytes] [--owner UID:GID] [--set-type] [--force]\n"
                 "                 [--yes [--confirm diskNpM]]   (without --yes: dry run)\n"
                 "                 new empty HFS+ volume on an existing partition / image;\n"
                 "                 --set-type: partition type -> Apple HFS; --force: destroy an\n"
                 "                 existing file system; system disk: always refused\n"
                 "  pandata-hfsmount mkdir <dev|image> [-o byteOffset] /path        (write tools)\n"
                 "  pandata-hfsmount put   <dev|image> [-o byteOffset] <localFile> /path\n"
                 "  pandata-hfsmount rm    <dev|image> [-o byteOffset] /path        (file / empty folder / link)\n"
                 "  pandata-hfsmount mv    <dev|image> [-o byteOffset] /from /to [--replace]\n"
                 "  pandata-hfsmount label <dev|image> [-o byteOffset] \"New name\"   (rename the volume)\n"
                 "  pandata-hfsmount journal <device|image> [-o byteOffset] [-v] [--no-extra]\n"
                 "  pandata-hfsmount journal <dev|image> [-o byteOffset] --enable [--journal-size bytes] [--yes]\n"
                 "  pandata-hfsmount journal <dev|image> [-o byteOffset] --disable [--yes]\n"
                 "                 (clean volumes; without --yes: dry run)\n"
                 "  pandata-hfsmount replay  <device|image> [-o byteOffset] [--backup file] [--no-extra]\n"
                 "                 [--allow-truncate] [--yes]   (without --yes: dry run)\n"
                 "  pandata-hfsmount replay-undo <device|image> <backupFile> [--yes] [--ignore-size]\n"
                 "  pandata-hfsmount repair <device|image> [-o byteOffset] [--backup file] [--level1] [-v]\n"
                 "                 [--owner UID:GID] [--yes [--confirm diskNpM]]\n"
                 "                 (without --yes: plan only; fixes metadata like fsck_hfs -y,\n"
                 "                  rebuilds damaged B-trees; --level1: counters/bitmap/flags only)\n"
                 "  pandata-hfsmount repair-undo <device|image> <backupFile> [--yes] [--ignore-size]\n"
                 "  pandata-hfsmount check <device|image> [-o byteOffset] [--detail | --json]\n"
                 "  (without -o: first HFS+ volume found; ':' in a path = '/' in the catalog;\n"
                 "   unreplayed journal transactions are applied in memory, --on-disk: not)\n"
                 "images: .img/.dd/.raw, .dmg (UDIF raw, UDZO, UDBZ, ULFO, UDCO), .sparseimage,\n"
                 "  .sparsebundle (the folder); compressed / sparse ones are read-only;\n"
                 "  encrypted images and CoreStorage / FileVault volumes are not supported\n"
                 "devices: \\\\.\\PhysicalDriveN, \\\\.\\HarddiskNPartitionM, \\\\.\\X:, "
                 "\\\\?\\Volume{GUID}; diskN = \\\\.\\PhysicalDriveN\n");
    return 2;
}

std::wstring expandPath(const std::wstring &a)
{
    if (a.size() > 4 && _wcsnicmp(a.c_str(), L"disk", 4) == 0 &&
        a.find_first_not_of(L"0123456789", 4) == std::wstring::npos)
        return L"\\\\.\\PhysicalDrive" + a.substr(4);
    return a;
}

std::wstring win32Text(uint32_t err)
{
    wchar_t *msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, reinterpret_cast<wchar_t *>(&msg), 0, nullptr);
    std::wstring s = msg ? msg : L"";
    if (msg)
        LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r'))
        s.pop_back();
    return s;
}

// Stage 11: the device argument of every command goes through openSource() (.dmg UDIF,
// .sparseimage, .sparsebundle layers over plain files; disks as before).
std::unique_ptr<hfs::BlockDevice> openOrReport(const std::wstring &path, bool writable)
{
    hfs::SourceOptions o;
    o.writable = writable;
    hfs::OpenedSource s;
    uint32_t err = 0;
    hfs::Status st = hfs::openSource(path, o, s, &err);
    if (!st) {
        if (st.code == hfs::Err::Io && err)
            std::fprintf(stderr, "cannot open %ls: %ls (win32 %u)\n", path.c_str(),
                         win32Text(err).c_str(), err);
        else
            std::fprintf(stderr, "error: %ls: %s\n", path.c_str(), hfs::describe(st).c_str());
        return nullptr;
    }
    if (!s.layers.empty())
        std::fprintf(stderr, "note: %ls: %s\n", path.c_str(), hfs::describeLayers(s).c_str());
    for (const std::string &n : s.notes)
        std::fprintf(stderr, "note: %s\n", n.c_str());
    if (writable && s.readOnly) {
        std::fprintf(stderr, "error: cannot write: %s\n", s.readOnlyWhy.c_str());
        return nullptr;
    }
    return std::move(s.dev);
}

void printDeviceHeader(const std::wstring &path, hfs::BlockDevice &dev)
{
    std::printf("%ls: size=%llu sector=%u", path.c_str(), (unsigned long long)dev.size(),
                dev.sectorSize());
    if (auto *dd = dynamic_cast<hfs::DiskDevice *>(&dev)) {
        const hfs::DiskDeviceInfo &i = dd->info();
        std::printf(" physSector=%u %s", i.physicalSector, i.isVolume ? "volume" : "disk");
        if (i.diskNumber != UINT32_MAX)
            std::printf(" disk=%u diskOffset=%llu", i.diskNumber, (unsigned long long)i.diskOffset);
    }
    std::printf("\n");
}

int scanOne(const std::wstring &path)
{
    auto dev = openOrReport(path, false);
    if (!dev)
        return 1;
    printDeviceHeader(path, *dev);
    hfs::ScanResult r = hfs::scanDevice(*dev);
    std::fputs(hfs::describe(r).c_str(), stdout);
    return r.volumes.empty() ? 1 : 0;
}

int cmdDisks()
{
    std::wstring err;
    auto disks = hfs::enumerateDisks(&err);
    if (disks.empty()) {
        std::fprintf(stderr, "no disks found %ls\n", err.c_str());
        return 1;
    }
    for (const hfs::DiskInfo &d : disks) {
        std::printf("disk%-3u %-24ls %s sector=%u/%u%s%s\n", d.number, d.path.c_str(),
                    d.displayName().c_str(), d.logicalSector, d.physicalSector,
                    d.removable ? " removable" : "", d.hostsSystem ? " SYSTEM" : "");
        for (const hfs::WinVolume &v : d.volumes) {
            std::wstring mp;
            for (const std::wstring &m : v.mountPoints)
                mp += (mp.empty() ? L"" : L",") + m;
            for (const hfs::DiskExtent &e : v.extents)
                if (e.disk == d.number)
                    std::printf("        vol @%-14llu len=%-14llu %-6ls %-8ls %ls%s\n",
                                (unsigned long long)e.offset, (unsigned long long)e.length,
                                v.fsName.empty() ? L"-" : v.fsName.c_str(),
                                mp.empty() ? L"-" : mp.c_str(), v.label.c_str(),
                                v.isSystem ? " [system]" : "");
        }
    }
    return 0;
}

int cmdScan(int argc, wchar_t **argv)
{
    if (argc < 3)
        return usage();
    std::wstring a = argv[2];
    if (a != L"all")
        return scanOne(expandPath(a));
    int found = 0;
    for (const hfs::DiskInfo &d : hfs::enumerateDisks()) {
        std::printf("=== disk%u %s\n", d.number, d.displayName().c_str());
        if (scanOne(d.path) == 0)
            ++found;
    }
    return found ? 0 : 1;
}

int cmdProbe(int argc, wchar_t **argv)
{
    if (argc < 3)
        return usage();
    std::wstring path = expandPath(argv[2]);
    uint64_t off = argc > 3 ? std::wcstoull(argv[3], nullptr, 0) : 0;
    auto dev = openOrReport(path, false);
    if (!dev)
        return 1;
    hfs::ProbeResult r = hfs::probeVolume(*dev, off);
    std::printf("%ls: %s\n", path.c_str(), hfs::describe(r).c_str());
    return r.kind == hfs::VolumeKind::None ? 1 : 0;
}

int cmdWriteSelftest(int argc, wchar_t **argv)
{
    if (argc < 5 || std::wstring(argv[4]) != L"--yes")
        return usage();
    std::wstring path = expandPath(argv[2]);
    uint64_t off = std::wcstoull(argv[3], nullptr, 0);
    auto dev = openOrReport(path, true);
    if (!dev)
        return 1;
    printDeviceHeader(path, *dev);
    auto *dd = dynamic_cast<hfs::DiskDevice *>(dev.get());
    const uint32_t ss = dev->sectorSize();
    off = off / ss * ss;
    std::vector<uint8_t> sec(ss);
    if (!dev->readAt(off, sec.data(), ss)) {
        std::fprintf(stderr, "read @%llu failed: win32 %u\n", (unsigned long long)off, dev->lastError());
        return 1;
    }
    if (dd) {
        // Must be refused before prepareWrite.
        if (dev->writeAt(off, sec.data(), ss)) {
            std::fprintf(stderr, "BUG: write allowed before prepareWrite\n");
            return 1;
        }
        std::printf("write before prepareWrite refused: win32 %u (expected 5)\n", dev->lastError());
        std::wstring err;
        if (!dd->prepareWrite(off, ss, &err)) {
            std::fprintf(stderr, "prepareWrite refused: %ls\n", err.c_str());
            return 1;
        }
        std::printf("prepareWrite OK (volumes over the range locked + dismounted)\n");
    }
    // Unaligned identity write through the RMW path (middle of the sector).
    if (!dev->writeAt(off + 100, sec.data() + 100, 200) || !dev->flush()) {
        std::fprintf(stderr, "write @%llu failed: win32 %u\n", (unsigned long long)off, dev->lastError());
        return 1;
    }
    std::vector<uint8_t> back(ss);
    if (!dev->readAt(off, back.data(), ss) || back != sec) {
        std::fprintf(stderr, "read-back mismatch\n");
        return 1;
    }
    std::printf("identity write @%llu OK\n", (unsigned long long)off);
    return 0;
}

// ---------------------------------------------------------------- stage 2: volume browsing

// <device> [-o byteOffset] [--on-disk] [rest...]: without -o the first HFS+ volume found by
// the scanner. A journal with unreplayed transactions is applied in memory (CowBlockDevice,
// nothing is written) unless --on-disk.
struct VolumeArgs
{
    std::wstring path;
    uint64_t off = 0;
    bool inWrapper = false;
    bool onDisk = false;
    bool writable = false; // open the device for writing (stage 6 write commands)
    hfs::VolumeOptions opt;
    std::unique_ptr<hfs::BlockDevice> dev;
    std::unique_ptr<hfs::CowBlockDevice> cow; // virtual journal replay (declared after dev)
    std::unique_ptr<hfs::Volume> vol;
    std::vector<std::wstring> rest;
    bool haveHealth = false;
    hfs::VolumeHealth health;
    bool virtualReplay = false;
    hfs::ReplayPlan plan; // when virtualReplay
};

// Opens the device and finds the volume offset; no Volume yet.
bool locateVolume(int argc, wchar_t **argv, VolumeArgs &va)
{
    if (argc < 3)
        return false;
    va.path = expandPath(argv[2]);
    bool haveOff = false;
    for (int i = 3; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"-o" && i + 1 < argc) {
            va.off = std::wcstoull(argv[++i], nullptr, 0);
            haveOff = true;
        } else if (a == L"--on-disk") {
            va.onDisk = true;
        } else {
            va.rest.push_back(a);
        }
    }
    va.dev = openOrReport(va.path, va.writable);
    if (!va.dev)
        return false;
    if (!haveOff) {
        hfs::ScanResult s = hfs::scanDevice(*va.dev);
        if (s.volumes.empty()) {
            std::fprintf(stderr, "%ls: no HFS+/HFSX volume found\n", va.path.c_str());
            return false;
        }
        va.off = s.volumes[0].probe.volumeOffset;
        va.inWrapper = s.volumes[0].probe.inHfsWrapper;
        const hfs::Partition &p = s.volumes[0].partition;
        if (s.volumes[0].hasPartition && p.offset + p.length > va.off)
            va.opt.areaSize = p.offset + p.length - va.off; // alternate VH = end of partition - 1024
        if (s.volumes.size() > 1)
            std::fprintf(stderr, "note: %zu volumes, using @%llu (pick with -o)\n",
                         s.volumes.size(), (unsigned long long)va.off);
    } else {
        // -o: still the partition end for the alternate volume header (the GUI always
        // passes -o), when the offset is a partition start.
        const hfs::PartitionTable t = hfs::readPartitionTable(*va.dev);
        for (const hfs::Partition &p : t.parts)
            if (p.offset == va.off && !p.truncated) {
                va.opt.areaSize = p.length;
                break;
            }
    }
    hfs::Status st = hfs::assessVolume(*va.dev, va.off, va.health);
    va.haveHealth = st.ok();
    if (!st)
        std::fprintf(stderr, "note: journal state unknown: %s\n", hfs::describe(st).c_str());
    return true;
}

bool openVolumeArgs(int argc, wchar_t **argv, VolumeArgs &va)
{
    if (!locateVolume(argc, argv, va))
        return false;
    hfs::BlockDevice *dev = va.dev.get();
    const hfs::VolumeHealth &h = va.health;
    if (va.haveHealth && h.journal == hfs::JournalState::Pending && !va.onDisk) {
        hfs::ReplayOptions ro;
        ro.allowTruncate = true; // a view: show what macOS would show
        hfs::Status st = va.inWrapper
            ? hfs::Status::error(hfs::Err::Unsupported, "journal inside an HFS wrapper")
            : hfs::planReplay(*va.dev, va.off, ro, va.plan);
        if (st) {
            va.cow.reset(new hfs::CowBlockDevice(*va.dev));
            st = hfs::applyReplay(*va.cow, va.plan, false);
        }
        if (st) {
            dev = va.cow.get();
            va.virtualReplay = true;
            std::fprintf(stderr,
                         "note: journal holds %zu unreplayed transaction(s) (%zu blocks); showing "
                         "the volume as replayed IN MEMORY, nothing is written (--on-disk: as on "
                         "disk; 'pandata-hfsmount replay' writes it)\n",
                         va.plan.transactions, va.plan.blocks);
            if (va.plan.truncated)
                std::fprintf(stderr, "WARNING: journal damaged, %llu bytes of it ignored: %s\n",
                             (unsigned long long)va.plan.droppedBytes, va.plan.stopReason.c_str());
        } else {
            va.cow.reset();
            std::fprintf(stderr, "WARNING: journal cannot be applied (%s); showing the on-disk "
                                 "state, which may be inconsistent\n",
                         hfs::describe(st).c_str());
        }
    } else if (va.haveHealth && h.journal == hfs::JournalState::Pending) {
        std::fprintf(stderr, "note: --on-disk: journal holds unreplayed transactions, metadata "
                             "may be stale or inconsistent\n");
    }
    hfs::Status st = hfs::Volume::open(*dev, va.off, va.vol, va.opt);
    if (!st) {
        std::fprintf(stderr, "%ls @%llu: %s\n", va.path.c_str(), (unsigned long long)va.off,
                     hfs::describe(st).c_str());
        return false;
    }
    for (const std::string &n : va.vol->notes())
        std::fprintf(stderr, "note: %s\n", n.c_str());
    return true;
}

std::vector<std::u16string> splitPath(const std::wstring &p)
{
    std::vector<std::u16string> out;
    std::u16string cur;
    for (wchar_t c : p) {
        if (c == L'/' || c == L'\\') {
            if (!cur.empty())
                out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(char16_t(c));
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    // POSIX-style input: ':' means catalog '/'
    for (auto &s : out)
        s = hfs::posixToCatalogName(s);
    return out;
}

std::string displayName(const std::u16string &catalogName)
{
    std::u16string n = hfs::composeNfc(hfs::catalogToPosixName(catalogName));
    for (auto &c : n)
        if (c < 0x20)
            c = u'?';
    return hfs::toUtf8(n);
}

// HFS+ dates are GMT, except the volume header createDate (local time of the formatting Mac);
// both are printed as stored.
std::string fmtTime(uint32_t mac)
{
    if (!mac)
        return "-";
    time_t t = time_t(hfs::macToUnix(mac));
    struct tm tmv;
    if (gmtime_s(&tmv, &t))
        return "?";
    char b[32];
    std::strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &tmv);
    return b;
}

void printEntry(const hfs::Volume &v, const hfs::CatalogEntry &e)
{
    char kind = e.folder ? 'd' : e.isSymlink() ? 'l' : e.isFileHardLink() ? 'h'
              : e.isDirHardLink() ? 'H' : '-';
    uint64_t size = e.folder ? e.valence : e.dataFork.logicalSize;
    std::string extra;
    if (!e.folder && e.resourceFork.logicalSize)
        extra += " rsrc=" + std::to_string(e.resourceFork.logicalSize);
    if (e.isCompressed()) {
        hfs::StreamPtr s;
        hfs::DataInfo di;
        if (v.openData(e, s, &di) && di.compressed)
            extra += " compressed(" + std::string(hfs::decmpfsTypeName(di.decmpfsType)) +
                     ", " + std::to_string(s->size()) + " bytes)";
        else
            extra += " compressed(?)";
    }
    if (e.flags & hfs::kHasAttributes)
        extra += " xattr";
    if (e.finderFlags() & hfs::kFinderIsInvisible)
        extra += " invisible";
    if (e.isSymlink()) {
        std::string t;
        if (v.readSymlink(e, t))
            extra += " -> " + t;
    }
    if (e.isFileHardLink() || e.isDirHardLink())
        extra += " link#" + std::to_string(e.bsd.special);
    std::printf("%c %06o %8u %12llu  %s  %s%s\n", kind, e.bsd.fileMode, e.cnid,
                (unsigned long long)size, fmtTime(e.contentModDate).c_str(),
                displayName(e.name).c_str(), extra.c_str());
}

int cmdInfo(int argc, wchar_t **argv)
{
    VolumeArgs va;
    if (!openVolumeArgs(argc, argv, va))
        return 1;
    const hfs::Volume &v = *va.vol;
    const hfs::VolumeHeader &h = v.header();
    char lmv[5] = {char(h.lastMountedVersion >> 24), char(h.lastMountedVersion >> 16),
                   char(h.lastMountedVersion >> 8), char(h.lastMountedVersion), 0};
    std::printf("volume      '%s' %s @%llu%s\n", displayName(v.volumeName()).c_str(),
                v.isHfsx() ? "HFSX" : "HFS+", (unsigned long long)v.offset(),
                v.usedAlternateHeader() ? " (ALTERNATE header)" : "");
    std::printf("names       %s\n", v.caseSensitive() ? "case-sensitive (binary)" : "case-insensitive");
    std::printf("blocks      %u x %u = %llu bytes, free %u\n", h.totalBlocks, h.blockSize,
                (unsigned long long)h.totalBlocks * h.blockSize, h.freeBlocks);
    std::printf("files       %u, folders %u, nextCNID %u, writeCount %u\n", h.fileCount,
                h.folderCount, h.nextCatalogID, h.writeCount);
    std::printf("attributes  0x%08X%s%s%s, lastMounted '%s', journalInfoBlock %u\n", h.attributes,
                (h.attributes & hfs::kVolJournaled) ? " journaled" : "",
                (h.attributes & hfs::kVolUnmounted) ? " unmounted" : " NOT-unmounted",
                (h.attributes & hfs::kVolInconsistent) ? " INCONSISTENT" : "", lmv,
                h.journalInfoBlock);
    if (va.haveHealth)
        std::printf("state       %s%s\n", va.health.describe().c_str(),
                    va.virtualReplay ? " [shown replayed in memory]" : "");
    std::printf("dates       created %s (local), modified %s, checked %s\n",
                fmtTime(h.createDate).c_str(), fmtTime(h.modifyDate).c_str(),
                fmtTime(h.checkedDate).c_str());
    auto tree = [](const char *n, const hfs::BTree *t) {
        if (!t) {
            std::printf("%-11s -\n", n);
            return;
        }
        const hfs::BTreeHeader &b = t->header();
        std::printf("%-11s nodeSize %u, nodes %u (free %u), depth %u, leafRecords %u, "
                    "extents %zu, keyCompare 0x%02X\n",
                    n, b.nodeSize, b.totalNodes, b.freeNodes, b.treeDepth, b.leafRecords,
                    t->fork().extents().size(), b.keyCompareType);
    };
    tree("catalog", &v.catalog());
    tree("extents", &v.extentsTree());
    tree("attributes", v.attributesTree());
    std::printf("private     data folder CNID %u, dir data folder CNID %u\n",
                v.privateDataFolder(), v.privateDirDataFolder());
    return 0;
}

int cmdLs(int argc, wchar_t **argv, bool recursive)
{
    VolumeArgs va;
    if (!openVolumeArgs(argc, argv, va))
        return 1;
    const hfs::Volume &v = *va.vol;
    hfs::CatalogEntry e;
    hfs::Status st = v.resolvePath(splitPath(va.rest.empty() ? L"/" : va.rest[0]), e);
    if (!st) {
        std::fprintf(stderr, "%s\n", hfs::describe(st).c_str());
        return 1;
    }
    if (e.isDirHardLink()) {
        hfs::CatalogEntry t;
        if (v.resolveHardLink(e, t))
            e = t;
    }
    if (!e.folder) {
        printEntry(v, e);
        return 0;
    }
    size_t n = 0;
    int errors = 0;
    std::function<void(uint32_t, const std::string &, int)> list =
        [&](uint32_t id, const std::string &prefix, int depth) {
            std::vector<hfs::CatalogEntry> kids;
            hfs::Status s = v.listDir(id, nullptr, [&](const hfs::CatalogEntry &c) {
                kids.push_back(c);
                return true;
            });
            if (!s) {
                std::fprintf(stderr, "%s: %s\n", prefix.c_str(), hfs::describe(s).c_str());
                ++errors;
            }
            for (const auto &c : kids) {
                ++n;
                if (recursive)
                    std::printf("%s", prefix.c_str());
                printEntry(v, c);
                if (recursive && c.folder && depth < 128)
                    list(c.cnid, prefix + displayName(c.name) + "/", depth + 1);
            }
        };
    list(e.cnid, "", 0);
    std::fprintf(stderr, "%zu entries\n", n);
    return errors ? 1 : 0;
}

int cmdCat(int argc, wchar_t **argv)
{
    VolumeArgs va;
    if (!openVolumeArgs(argc, argv, va) || va.rest.empty())
        return va.vol ? usage() : 1;
    const hfs::Volume &v = *va.vol;
    std::wstring p = va.rest[0];
    // path            file contents (decompressed if decmpfs)
    // path:rsrc       resource fork as stored
    // path:raw        data fork as stored
    // path:@name      extended attribute value
    enum { Data, Rsrc, Raw, Xattr } what = Data;
    std::u16string xname;
    size_t colon = p.find_last_of(L':');
    if (colon != std::wstring::npos && p.find_first_of(L"/\\", colon) == std::wstring::npos) {
        std::wstring suf = p.substr(colon + 1);
        if (suf == L"rsrc")
            what = Rsrc;
        else if (suf == L"raw")
            what = Raw;
        else if (!suf.empty() && suf[0] == L'@') {
            what = Xattr;
            for (size_t i = 1; i < suf.size(); ++i)
                xname.push_back(char16_t(suf[i]));
        }
        if (what != Data)
            p.resize(colon);
    }
    hfs::CatalogEntry e;
    hfs::Status st = v.resolvePath(splitPath(p), e);
    if (st && (e.isFileHardLink()))
        st = v.resolveHardLink(e, e);
    hfs::StreamPtr f;
    if (st) {
        switch (what) {
        case Data: st = v.openData(e, f); break;
        case Rsrc: st = v.openResource(e, f); break;
        case Xattr: st = v.openXattr(e.cnid, xname, f); break;
        case Raw: {
            std::shared_ptr<hfs::Fork> fk;
            st = v.openFork(e, hfs::ForkType::Data, fk);
            if (st)
                f = std::make_shared<hfs::ForkStream>(fk);
            break;
        }
        }
    }
    if (!st) {
        std::fprintf(stderr, "%s\n", hfs::describe(st).c_str());
        return 1;
    }
    FILE *out = stdout;
    if (va.rest.size() > 1) {
        out = _wfopen(va.rest[1].c_str(), L"wb");
        if (!out) {
            std::fprintf(stderr, "cannot create %ls\n", va.rest[1].c_str());
            return 1;
        }
    } else {
        _setmode(_fileno(stdout), 0x8000 /*_O_BINARY*/);
    }
    std::vector<uint8_t> buf(1 << 20);
    for (uint64_t off = 0; off < f->size();) {
        size_t n = 0;
        st = f->read(off, buf.data(), buf.size(), &n);
        if (st && !n)
            st = hfs::Status::error(hfs::Err::Corrupt, "stream ended early");
        if (!st) {
            std::fprintf(stderr, "@%llu: %s\n", (unsigned long long)off, hfs::describe(st).c_str());
            break;
        }
        std::fwrite(buf.data(), 1, n, out);
        off += n;
    }
    if (out != stdout)
        std::fclose(out);
    return st ? 0 : 1;
}

// Read-only consistency pass: B-tree structure + every catalog record + every fork mappable.
void printRepairJson(const hfs::RepairPlan &p);

// The repair analysis of a volume (stage 12): what `pandata-hfsmount repair` would do. Read-only.
bool repairAnalysis(VolumeArgs &va, hfs::RepairPlan &p)
{
    hfs::RepairOptions ro;
    ro.areaSize = va.opt.areaSize;
    hfs::Status st = hfs::planRepair(*va.dev, va.off, ro, p);
    if (!st)
        std::printf("repair      analysis failed: %s\n", hfs::describe(st).c_str());
    return st.ok();
}

void printRepairSummary(const VolumeArgs &va, const hfs::RepairPlan &p, bool detail)
{
    if (detail) {
        std::fputs(hfs::describe(p, true).c_str(), stdout);
        return;
    }
    if (p.nothingToDo())
        std::printf("repair      nothing to repair\n");
    else if (p.possible())
        std::printf("repair      %zu fix(es), level %d, %zu file(s) affected: pandata-hfsmount repair %ls%ls "
                    "(--detail lists them)\n",
                    p.actions.size(), p.level(), p.damagedFiles.size(), va.path.c_str(),
                    va.off ? (L" -o " + std::to_wstring(va.off)).c_str() : L"");
    else
        std::printf("repair      not possible here: %s\n", p.refusals.front().c_str());
}

// check <dev> [-o off] [--detail | --json]
int cmdCheck(int argc, wchar_t **argv)
{
    bool detail = false, json = false;
    for (int i = 3; i < argc; ++i) {
        detail = detail || std::wstring(argv[i]) == L"--detail";
        json = json || std::wstring(argv[i]) == L"--json";
    }
    if (json) {
        VolumeArgs va;
        if (!locateVolume(argc, argv, va))
            return 1;
        hfs::RepairPlan p;
        if (!repairAnalysis(va, p))
            return 1;
        printRepairJson(p);
        return p.before.ok() && p.checkError.empty() && p.healthBefore.clean() ? 0 : 1;
    }
    VolumeArgs va;
    if (!openVolumeArgs(argc, argv, va)) {
        // The volume does not open (damaged B-tree, ...): the repair analysis still reads it.
        hfs::RepairPlan p;
        if (va.dev && repairAnalysis(va, p))
            printRepairSummary(va, p, detail);
        return 1;
    }
    const hfs::Volume &v = *va.vol;
    int problems = 0;
    auto verify = [&](const char *n, const hfs::BTree *t) {
        if (!t)
            return;
        uint64_t recs = 0;
        hfs::Status s = t->verify(&recs);
        std::printf("%-10s B-tree: %s (%llu leaf records)\n", n, hfs::describe(s).c_str(),
                    (unsigned long long)recs);
        problems += !s.ok();
    };
    verify("catalog", &v.catalog());
    verify("extents", &v.extentsTree());
    verify("attributes", v.attributesTree());

    uint64_t files = 0, folders = 0, threads = 0, links = 0, badForks = 0, nonNfd = 0;
    uint64_t compressed = 0, badCompressed = 0, xattrs = 0;
    hfs::BTree::Iterator it;
    hfs::Status st = v.catalog().begin(it);
    while (st && it.valid()) {
        const hfs::BTree::Rec &r = it.rec();
        int16_t t = int16_t((r.data[0] << 8) | r.data[1]);
        if (r.keyLen >= 6) {
            size_t nl = std::min<size_t>((r.key[4] << 8) | r.key[5], (r.keyLen - 6) / 2);
            std::u16string name;
            for (size_t i = 0; i < nl; ++i)
                name.push_back(char16_t((r.key[6 + 2 * i] << 8) | r.key[7 + 2 * i]));
            if (hfs::decomposeApple(name) != name && nonNfd++ < 20)
                std::printf("name not in Apple NFD (parent %u): '%s'\n",
                            (uint32_t(r.key[0]) << 24) | (r.key[1] << 16) | (r.key[2] << 8) | r.key[3],
                            displayName(name).c_str());
        }
        if (t == hfs::kRecFolder) {
            ++folders;
        } else if (t == hfs::kRecFile) {
            ++files;
            uint32_t cnid = (uint32_t(r.data[8]) << 24) | (r.data[9] << 16) | (r.data[10] << 8) | r.data[11];
            hfs::CatalogEntry e;
            if (v.getByCnid(cnid, e)) {
                std::shared_ptr<hfs::Fork> f;
                for (hfs::ForkType ft : {hfs::ForkType::Data, hfs::ForkType::Resource}) {
                    hfs::Status fs = v.openFork(e, ft, f);
                    if (!fs) {
                        if (badForks++ < 20)
                            std::printf("file %u '%s': %s\n", cnid, displayName(e.name).c_str(),
                                        hfs::describe(fs).c_str());
                    }
                }
                if (e.isCompressed()) {
                    // decompress every chunk
                    hfs::StreamPtr s;
                    hfs::DataInfo di;
                    hfs::Status cs = v.openData(e, s, &di);
                    std::vector<uint8_t> buf(1 << 20);
                    for (uint64_t off = 0; cs && off < s->size();) {
                        size_t n = 0;
                        cs = s->read(off, buf.data(), buf.size(), &n);
                        if (cs && !n)
                            cs = hfs::Status::error(hfs::Err::Corrupt, "stream ended early");
                        off += n;
                    }
                    if (cs && di.compressed)
                        ++compressed;
                    else if (cs)
                        std::printf("file %u '%s': UF_COMPRESSED without com.apple.decmpfs\n",
                                    cnid, displayName(e.name).c_str());
                    if (!cs && badCompressed++ < 20)
                        std::printf("file %u '%s': %s\n", cnid, displayName(e.name).c_str(),
                                    hfs::describe(cs).c_str());
                }
                if (e.flags & hfs::kHasAttributes) {
                    std::vector<hfs::XattrInfo> xs;
                    hfs::Status xs1 = v.listXattrs(cnid, xs);
                    for (size_t i = 0; xs1 && i < xs.size(); ++i) {
                        std::vector<uint8_t> val;
                        xs1 = v.readXattr(cnid, xs[i].name, val, 1ull << 31);
                    }
                    xattrs += xs.size();
                    if (!xs1) {
                        std::printf("file %u '%s' xattrs: %s\n", cnid, displayName(e.name).c_str(),
                                    hfs::describe(xs1).c_str());
                        ++problems;
                    }
                }
                if (e.isFileHardLink() || e.isDirHardLink()) {
                    ++links;
                    hfs::CatalogEntry target;
                    hfs::Status ls = v.resolveHardLink(e, target);
                    if (!ls) {
                        std::printf("link %u '%s': %s\n", cnid, displayName(e.name).c_str(),
                                    hfs::describe(ls).c_str());
                        ++problems;
                    }
                }
            } else {
                std::printf("file record %u: thread lookup failed\n", cnid);
                ++problems;
            }
        } else {
            ++threads;
        }
        st = it.next();
    }
    if (!st) {
        std::printf("catalog iteration: %s\n", hfs::describe(st).c_str());
        ++problems;
    }
    const hfs::VolumeHeader &h = v.header();
    std::printf("records: %llu files (VH %u), %llu folders (VH %u + root), %llu threads, "
                "%llu hard links\n",
                (unsigned long long)files, h.fileCount, (unsigned long long)folders, h.folderCount,
                (unsigned long long)threads, (unsigned long long)links);
    if (files != h.fileCount || folders != uint64_t(h.folderCount) + 1)
        std::printf("note: counts differ from the volume header\n");
    std::printf("compressed files: %llu readable, %llu broken; xattrs: %llu\n",
                (unsigned long long)compressed, (unsigned long long)badCompressed,
                (unsigned long long)xattrs);
    if (nonNfd)
        std::printf("note: %llu names are not in Apple NFD (written by a non-Apple driver?)\n",
                    (unsigned long long)nonNfd);
    problems += int(badForks) + int(badCompressed);
    // Allocation / counters / threads / valence (what the write path must keep right).
    hfs::ConsistencyReport rep;
    hfs::Status cs = hfs::checkConsistency(v, rep);
    if (!cs) {
        std::printf("consistency check: %s\n", hfs::describe(cs).c_str());
        ++problems;
    } else {
        std::printf("consistency: bitmap %llu blocks used (%llu by forks and metadata), "
                    "%llu overflow extent records, %llu attribute records, %llu hard links to "
                    "%llu inodes: %s\n",
                    (unsigned long long)rep.bitmapUsed, (unsigned long long)rep.usedBlocks,
                    (unsigned long long)rep.overflowRecords, (unsigned long long)rep.xattrRecords,
                    (unsigned long long)rep.hardLinks, (unsigned long long)rep.inodes,
                    rep.ok() ? "OK" : "PROBLEMS");
        for (const std::string &p : rep.problems)
            std::printf("  %s\n", p.c_str());
        problems += int(rep.problemCount);
    }
    hfs::RepairPlan rp;
    if (repairAnalysis(va, rp))
        printRepairSummary(va, rp, detail);
    std::printf("%s (%d problems)\n", problems ? "PROBLEMS FOUND" : "OK", problems);
    return problems ? 1 : 0;
}

// ---------------------------------------------------------------- stage 4: xattr / decmpfs

// xattr <dev> [-o off] /path     list extended attributes (name, record type, size, preview)
int cmdXattr(int argc, wchar_t **argv)
{
    VolumeArgs va;
    if (!openVolumeArgs(argc, argv, va) || va.rest.empty())
        return va.vol ? usage() : 1;
    const hfs::Volume &v = *va.vol;
    hfs::CatalogEntry e;
    hfs::Status st = v.resolvePath(splitPath(va.rest[0]), e);
    if (st && (e.isFileHardLink() || e.isDirHardLink()))
        st = v.resolveHardLink(e, e);
    std::vector<hfs::XattrInfo> xs;
    if (st)
        st = v.listXattrs(e.cnid, xs);
    if (!st) {
        std::fprintf(stderr, "%s\n", hfs::describe(st).c_str());
        return 1;
    }
    for (const hfs::XattrInfo &x : xs) {
        std::vector<uint8_t> val;
        hfs::Status rs = v.readXattr(e.cnid, x.name, val, 1 << 20);
        std::string prev;
        if (!rs) {
            prev = hfs::describe(rs);
        } else {
            for (size_t i = 0; i < std::min<size_t>(val.size(), 32); ++i) {
                char b[4];
                std::snprintf(b, sizeof b, "%02x", val[i]);
                prev += b;
            }
            if (val.size() > 32)
                prev += "...";
        }
        std::printf("%-40s %-6s %10llu  %s\n", hfs::toUtf8(x.name).c_str(),
                    x.recordType == hfs::kAttrInlineData ? "inline" : "fork",
                    (unsigned long long)x.size, prev.c_str());
    }
    if (e.isCompressed()) {
        hfs::StreamPtr s;
        hfs::DataInfo di;
        hfs::Status ds = v.openData(e, s, &di);
        if (ds && di.compressed)
            std::printf("decmpfs: type %u (%s), %llu bytes uncompressed, rsrc %llu bytes\n",
                        di.decmpfsType, hfs::decmpfsTypeName(di.decmpfsType),
                        (unsigned long long)s->size(),
                        (unsigned long long)e.resourceFork.logicalSize);
        else
            std::printf("decmpfs: %s\n", ds ? "UF_COMPRESSED but no decmpfs xattr" : hfs::describe(ds).c_str());
    }
    return 0;
}

bool readFileBytes(const wchar_t *path, std::vector<uint8_t> &out)
{
    FILE *f = _wfopen(path, L"rb");
    if (!f)
        return false;
    out.clear();
    uint8_t b[65536];
    size_t n;
    while ((n = std::fread(b, 1, sizeof b, f)) > 0)
        out.insert(out.end(), b, b + n);
    std::fclose(f);
    return true;
}

bool writeFileBytes(const wchar_t *path, const std::vector<uint8_t> &d)
{
    FILE *f = _wfopen(path, L"wb");
    if (!f)
        return false;
    bool ok = d.empty() || std::fwrite(d.data(), 1, d.size(), f) == d.size();
    return std::fclose(f) == 0 && ok;
}

// make-test-image <kind> <out> [--raw-disk out.img]   (stage 11 synthetic images). Contents:
// a GPT disk with an HFS+ volume "Synth" (readme.txt, Folder/random.bin, Folder/Sub/text.log).
int cmdMakeTestImage(int argc, wchar_t **argv)
{
    if (argc < 4)
        return usage();
    const std::wstring kind = argv[2], out = argv[3];
    std::wstring rawOut;
    for (int i = 4; i + 1 < argc; ++i)
        if (std::wstring(argv[i]) == L"--raw-disk")
            rawOut = argv[++i];
    std::vector<hfs::synth::File> files = {
        {{u"readme.txt"}, hfs::synth::testData(5000, 1, true)},
        {{u"Folder", u"random.bin"}, hfs::synth::testData(300000, 2, false)},
        {{u"Folder", u"Sub", u"text.log"}, hfs::synth::testData(700000, 3, true)}};
    std::vector<uint8_t> vol;
    hfs::Status st = hfs::synth::makeHfsVolume(16u << 20, files, vol);
    if (!st) {
        std::fprintf(stderr, "error: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    const std::vector<uint8_t> disk =
        hfs::synth::makeGptDisk({{"48465300-0000-11AA-AA11-00306543ECAC", u"Synth", vol}});
    if (!rawOut.empty() && !writeFileBytes(rawOut.c_str(), disk))
        return 1;
    std::vector<uint8_t> img;
    using hfs::synth::UdifCodec;
    struct U { const wchar_t *k; UdifCodec c; bool rsrc; };
    const U udif[] = {{L"udrw", UdifCodec::Raw, false}, {L"udzo", UdifCodec::Zlib, false},
                      {L"udbz", UdifCodec::Bzip2, false}, {L"ulfo", UdifCodec::Lzfse, false},
                      {L"udco", UdifCodec::Adc, false}, {L"udzo-rsrc", UdifCodec::Zlib, true}};
    bool done = false;
    for (const U &u : udif)
        if (kind == u.k) {
            st = hfs::synth::makeUdif(disk, u.c, 2048, u.rsrc, img);
            done = true;
        }
    if (done) {
    } else if (kind == L"sparseimage") {
        img = hfs::synth::makeSparseImage(disk, 2048);
    } else if (kind == L"sparsebundle") {
        st = hfs::synth::makeSparseBundle(out, disk, 1u << 20, disk.size());
        img.clear();
    } else {
        return usage();
    }
    if (!st) {
        std::fprintf(stderr, "error: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    if (!img.empty() && !writeFileBytes(out.c_str(), img)) {
        std::fprintf(stderr, "cannot write %ls\n", out.c_str());
        return 1;
    }
    std::printf("%ls: %ls written (synthetic, made by this program - not a proof of Apple "
                "compatibility)\n", out.c_str(), kind.c_str());
    return 0;
}

// make-decmpfs <type> <input> <xattrOut> <rsrcOut>   (synthetic test images)
int cmdMakeDecmpfs(int argc, wchar_t **argv)
{
    if (argc < 6)
        return usage();
    uint32_t type = uint32_t(std::wcstoul(argv[2], nullptr, 0));
    std::vector<uint8_t> in, x, r;
    if (!readFileBytes(argv[3], in)) {
        std::fprintf(stderr, "cannot read %ls\n", argv[3]);
        return 1;
    }
    if (!hfs::makeDecmpfs(type, in, x, r)) {
        std::fprintf(stderr, "cannot build decmpfs type %u\n", type);
        return 1;
    }
    // self-check: decode what was built
    hfs::StreamPtr s, rs = std::make_shared<hfs::MemoryStream>(r);
    std::vector<uint8_t> back;
    hfs::Status st = hfs::openDecmpfs(x, rs, s);
    if (st)
        st = hfs::readAll(*s, back);
    if (!st || back != in) {
        std::fprintf(stderr, "self-check failed: %s\n", st ? "content differs" : hfs::describe(st).c_str());
        return 1;
    }
    if (!writeFileBytes(argv[4], x) || !writeFileBytes(argv[5], r)) {
        std::fprintf(stderr, "cannot write output\n");
        return 1;
    }
    std::printf("type %u: %zu -> xattr %zu + rsrc %zu bytes\n", type, in.size(), x.size(), r.size());
    return 0;
}

// ---------------------------------------------------------------- stage 5: journal

void printJournalHeader(const hfs::JournalInfo &ji)
{
    std::printf("journal     info block %u, flags 0x%x%s%s%s, @+%llu, %llu bytes\n", ji.infoBlock,
                ji.flags, (ji.flags & hfs::kJIJournalInFS) ? " in-FS" : "",
                ji.external() ? " EXTERNAL" : "", ji.needInit() ? " need-init" : "",
                (unsigned long long)ji.offset, (unsigned long long)ji.size);
    if (!ji.haveHeader)
        return;
    const hfs::JournalHeader &h = ji.hdr;
    std::printf("header      %s-endian, start %llu, end %llu, size %llu, blhdr %u, jhdr %u, "
                "seq %u, checksum %s\n",
                h.bigEndian ? "big" : "little", (unsigned long long)h.start,
                (unsigned long long)h.end, (unsigned long long)h.size, h.blhdrSize, h.jhdrSize,
                h.sequence, h.checksumOk ? "OK" : "MISMATCH");
}

void printPlan(const hfs::ReplayPlan &p, bool verbose)
{
    std::printf("replay      %zu transaction(s), %zu block list(s) (%zu past end), %zu blocks "
                "(+%zu killed) -> %zu segment(s), %llu bytes\n",
                p.transactions, p.lists.size(), p.extraLists, p.blocks, p.killedBlocks,
                p.segments.size(), (unsigned long long)p.bytes());
    if (p.info.haveHeader)
        std::printf("after       start = end = %llu, seq %u\n", (unsigned long long)p.newStart,
                    p.newSequence);
    if (!p.stopReason.empty())
        std::printf("stopped     %s\n", p.stopReason.c_str());
    if (p.truncated)
        std::printf("TRUNCATED   %llu bytes of the journal are dropped\n",
                    (unsigned long long)p.droppedBytes);
    for (const std::string &n : p.notes)
        std::printf("note        %s\n", n.c_str());
    if (!verbose)
        return;
    for (const hfs::JournalBlockList &l : p.lists)
        std::printf("  list @%-12llu seq %-10u flags %x  %4u blocks%s  %u bytes%s\n",
                    (unsigned long long)l.offset, l.sequence, l.flags, l.blocks,
                    l.killed ? (" (" + std::to_string(l.killed) + " killed)").c_str() : "",
                    l.bytesUsed, l.extra ? "  [past end]" : "");
}

// Replayed in memory (hfs::checkReplay): does the volume open and pass the read-only check of
// B-trees? A replay is refused when it applies badly, or when it turns a sound volume into a
// broken one. B-trees that were already broken before the replay (an interrupted write that
// left the volume INCONSISTENT) are not made worse by it: the journal cannot repair such a
// volume, and `pandata-hfsmount repair` refuses to run until the journal is replayed, so refusing here
// would be a dead end. That case is allowed, with a note; the repair must follow.
bool verifyReplayed(hfs::BlockDevice &dev, const VolumeArgs &va, const hfs::ReplayPlan &plan)
{
    const hfs::ReplayCheck c = hfs::checkReplay(dev, va.off, plan, va.opt);
    switch (c.verdict) {
    case hfs::ReplayVerdict::Sound:
        std::printf("in memory   volume opens, B-trees OK, %s\n", c.health.describe().c_str());
        return true;
    case hfs::ReplayVerdict::AlreadyBroken:
        std::printf("in memory   %s\n", hfs::describe(c.after).c_str());
        std::printf("on disk     the B-trees were already broken before the replay (%s):\n"
                    "            the replay does not cause it; run pandata-hfsmount repair after it\n",
                    hfs::describe(c.before).c_str());
        return true;
    case hfs::ReplayVerdict::Breaks:
        std::printf("in memory   %s\n", hfs::describe(c.after).c_str());
        std::printf("            the volume was sound before the replay: the replay would break it\n");
        return false;
    case hfs::ReplayVerdict::Failed:
        break;
    }
    std::printf("in memory   %s\n", hfs::describe(c.after.ok() ? c.before : c.after).c_str());
    return false;
}

// journal <dev> [-o off] [-v] [--no-extra]     state, journal header, replay plan (read-only)
// journal <dev> [-o off] --enable [--journal-size bytes] | --disable  [--yes]
//   turns the journal of a clean volume on / off (journal_toggle.h); without --yes: dry run
int cmdJournalToggle(int argc, wchar_t **argv)
{
    VolumeArgs va;
    if (!locateVolume(argc, argv, va))
        return 1;
    int mode = 0; // 1 enable, -1 disable
    bool yes = false;
    hfs::JournalToggleOptions o;
    for (size_t i = 0; i < va.rest.size(); ++i) {
        const std::wstring &a = va.rest[i];
        if (a == L"--enable" && mode != -1)
            mode = 1;
        else if (a == L"--disable" && mode != 1)
            mode = -1;
        else if (a == L"--yes")
            yes = true;
        else if (a == L"--journal-size" && i + 1 < va.rest.size()) {
            wchar_t *end = nullptr;
            o.journalSize = std::wcstoull(va.rest[++i].c_str(), &end, 0);
            if (!o.journalSize || (end && *end)) {
                std::fprintf(stderr, "--journal-size needs a number of bytes\n");
                return 2;
            }
        } else
            return usage();
    }
    if (!mode || (mode < 0 && o.journalSize))
        return usage();
    if (!va.haveHealth)
        return 1;
    if (va.inWrapper) {
        std::fprintf(stderr, "volumes inside an HFS wrapper cannot be written\n");
        return 1;
    }
    o.volume = va.opt;
    const char *what = mode > 0 ? "enable journal" : "disable journal";
    auto run = [&](hfs::BlockDevice &dev, hfs::JournalToggleResult &r) {
        return mode > 0 ? hfs::enableJournal(dev, va.off, o, r) : hfs::disableJournal(dev, va.off, o, r);
    };
    std::printf("volume      @%llu\n", (unsigned long long)va.off);
    std::printf("state       %s\n", va.health.describe().c_str());
    o.dryRun = true;
    hfs::JournalToggleResult r;
    hfs::Status st = run(*va.dev, r);
    if (!st) {
        std::fprintf(stderr, "%s: refused: %s\n", what, hfs::describe(st).c_str());
        if (st.code == hfs::Err::Denied && va.health.replayable())
            std::fprintf(stderr, "Replay the journal first: pandata-hfsmount replay <device> --yes\n");
        return 1;
    }
    if (r.already) {
        std::printf("nothing to do: the volume is %s\n", mode > 0 ? "already journaled" : "not journaled");
        return 0;
    }
    if (mode > 0) {
        // New catalog records and blocks are written without a journal, and reused journal
        // files get raw writes: not on top of damage.
        std::printf("checking the volume first...\n");
        std::fflush(stdout);
        std::unique_ptr<hfs::Volume> v;
        hfs::ConsistencyReport rep;
        hfs::Status cs = hfs::Volume::open(*va.dev, va.off, v, va.opt);
        if (cs)
            cs = hfs::checkConsistency(*v, rep);
        if (!cs || !rep.ok()) {
            std::fprintf(stderr, "%s: refused: the volume is not consistent: %s. Repair it first "
                                 "(pandata-hfsmount repair).\n",
                         what,
                         !cs ? hfs::describe(cs).c_str()
                             : (std::to_string(rep.problemCount) + " problem(s), first: " +
                                (rep.problems.empty() ? std::string("?") : rep.problems[0]))
                                   .c_str());
            return 1;
        }
        std::printf("volume checks clean\n");
    }
    std::printf("%s: %s\n", what, r.describe().c_str());
    if (!yes) {
        std::printf("dry run: nothing written. Add --yes to %s.\n", what);
        return 0;
    }

    va.dev.reset();
    va.dev = openOrReport(va.path, true);
    if (!va.dev)
        return 1;
    if (auto *disk = dynamic_cast<hfs::DiskDevice *>(va.dev.get())) {
        uint8_t b[512];
        if (!va.dev->readAt(va.off + 1024, b, sizeof b)) {
            std::fprintf(stderr, "cannot read the volume header\n");
            return 1;
        }
        hfs::VolumeHeader vh;
        vh.parse(b);
        const uint64_t len = std::max<uint64_t>(uint64_t(vh.totalBlocks) * vh.blockSize, va.opt.areaSize);
        std::wstring err;
        if (!disk->prepareWrite(va.off, len, &err)) {
            std::fprintf(stderr, "cannot get write access: %ls\n", err.c_str());
            return 1;
        }
    }
    o.dryRun = false;
    if (!(st = run(*va.dev, r))) {
        std::fprintf(stderr, "%s FAILED: %s\n", what, hfs::describe(st).c_str());
        hfs::VolumeHealth after;
        if (hfs::assessVolume(*va.dev, va.off, after))
            std::fprintf(stderr, "state now   %s\n", after.describe().c_str());
        return 1;
    }
    std::printf("done        %s\n", r.already ? "nothing to do" : r.describe().c_str());
    if (mode < 0 && r.changed)
        std::printf("note        journal files kept: %llu bytes stay allocated (enable the journal again to "
                    "reuse them)\n",
                    (unsigned long long)r.journalBytes);
    hfs::VolumeHealth after;
    if ((st = hfs::assessVolume(*va.dev, va.off, after)))
        std::printf("state now   %s\n", after.describe().c_str());
    return st && after.clean() && after.journaled == (mode > 0) ? 0 : 1;
}

int cmdJournal(int argc, wchar_t **argv)
{
    for (int i = 3; i < argc; ++i)
        if (std::wcscmp(argv[i], L"--enable") == 0 || std::wcscmp(argv[i], L"--disable") == 0)
            return cmdJournalToggle(argc, argv);
    VolumeArgs va;
    if (!locateVolume(argc, argv, va))
        return 1;
    bool verbose = false;
    hfs::ReplayOptions ro;
    ro.allowTruncate = true; // report everything that is readable
    for (const std::wstring &a : va.rest) {
        if (a == L"-v")
            verbose = true;
        else if (a == L"--no-extra")
            ro.extraTransactions = false;
        else
            return usage();
    }
    if (!va.haveHealth)
        return 1;
    const hfs::VolumeHealth &h = va.health;
    std::printf("volume      @%llu%s, attributes 0x%08X\n", (unsigned long long)va.off,
                va.inWrapper ? " (in HFS wrapper)" : "", h.attributes);
    std::printf("state       %s\n", h.describe().c_str());
    if (!h.journaled)
        return h.clean() ? 0 : 1;
    printJournalHeader(h.info);
    if (h.journal != hfs::JournalState::Pending)
        return h.clean() ? 0 : 1;
    hfs::ReplayPlan plan;
    hfs::Status st = hfs::planReplay(*va.dev, va.off, ro, plan);
    if (!st) {
        std::printf("replay      IMPOSSIBLE: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    printPlan(plan, verbose);
    uint64_t segs = 0, bytes = 0;
    st = hfs::diffReplay(*va.dev, plan, segs, bytes);
    if (st)
        std::printf("on disk     %llu of %zu segment(s) differ (%llu bytes)%s\n",
                    (unsigned long long)segs, plan.segments.size(), (unsigned long long)bytes,
                    segs ? "" : " - replay changes no data, only the journal header");
    verifyReplayed(*va.dev, va, plan);
    return 1; // not clean
}

std::wstring defaultBackupName()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    std::swprintf(b, 64, L"replay-backup-%04u%02u%02u-%02u%02u%02u.hfsjbak", t.wYear, t.wMonth,
                  t.wDay, t.wHour, t.wMinute, t.wSecond);
    return b;
}

// replay <dev> [-o off] [--backup file] [--no-extra] [--allow-truncate] [--yes]
//   without --yes: dry run (plan + in-memory replay check), nothing written
int cmdReplay(int argc, wchar_t **argv)
{
    VolumeArgs va;
    if (!locateVolume(argc, argv, va))
        return 1;
    bool yes = false;
    std::wstring backup;
    hfs::ReplayOptions ro;
    for (size_t i = 0; i < va.rest.size(); ++i) {
        const std::wstring &a = va.rest[i];
        if (a == L"--yes")
            yes = true;
        else if (a == L"--no-extra")
            ro.extraTransactions = false;
        else if (a == L"--allow-truncate")
            ro.allowTruncate = true;
        else if (a == L"--backup" && i + 1 < va.rest.size())
            backup = va.rest[++i];
        else
            return usage();
    }
    if (!va.haveHealth)
        return 1;
    const hfs::VolumeHealth &h = va.health;
    std::printf("state       %s\n", h.describe().c_str());
    if (h.clean()) {
        std::printf("nothing to do: volume is clean\n");
        return 0;
    }
    if (!h.replayable()) {
        std::fprintf(stderr, "journal replay cannot make this volume clean%s\n",
                     h.inconsistent ? " (inconsistent flag: repair it with pandata-hfsmount repair)" : "");
        return 1;
    }
    if (h.inconsistent)
        std::printf("note: the volume is marked inconsistent; replay applies the journal but "
                    "a repair (pandata-hfsmount repair) is still needed afterwards\n");
    if (va.inWrapper) {
        std::fprintf(stderr, "journal inside an HFS wrapper is not supported\n");
        return 1;
    }
    printJournalHeader(h.info);
    hfs::ReplayPlan plan;
    hfs::Status st = hfs::planReplay(*va.dev, va.off, ro, plan);
    if (!st) {
        std::fprintf(stderr, "replay refused: %s%s\n", hfs::describe(st).c_str(),
                     st.code == hfs::Err::Corrupt && !ro.allowTruncate
                         ? "\n(--allow-truncate replays the complete transactions before the "
                           "damage and drops the rest, like macOS)"
                         : "");
        return 1;
    }
    printPlan(plan, false);
    uint64_t segs = 0, bytes = 0;
    if ((st = hfs::diffReplay(*va.dev, plan, segs, bytes)))
        std::printf("on disk     %llu of %zu segment(s) differ (%llu bytes)\n",
                    (unsigned long long)segs, plan.segments.size(), (unsigned long long)bytes);
    if (!verifyReplayed(*va.dev, va, plan)) {
        std::fprintf(stderr, "replay refused: the replayed volume does not check out\n");
        return 1;
    }
    if (!yes) {
        std::printf("dry run: nothing written. Add --yes to replay (a backup of every range "
                    "written is saved first).\n");
        return 0;
    }

    // Writable handle; re-plan from it so the plan matches what is on disk right now.
    va.dev.reset();
    va.dev = openOrReport(va.path, true);
    if (!va.dev)
        return 1;
    hfs::ReplayPlan plan2;
    if (!(st = hfs::planReplay(*va.dev, va.off, ro, plan2))) {
        std::fprintf(stderr, "replay refused: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    if (plan2.newStart != plan.newStart || plan2.segments.size() != plan.segments.size()) {
        std::fprintf(stderr, "replay refused: journal changed since the dry run\n");
        return 1;
    }
    const std::vector<hfs::ByteRange> ranges = hfs::replayWriteRanges(plan2);
    if (auto *dd = dynamic_cast<hfs::DiskDevice *>(va.dev.get())) {
        uint64_t lo = ranges.front().offset, hi = 0;
        for (const hfs::ByteRange &r : ranges)
            hi = std::max(hi, r.offset + r.length);
        std::wstring err;
        if (!dd->prepareWrite(lo, hi - lo, &err)) {
            std::fprintf(stderr, "cannot get write access: %ls\n", err.c_str());
            return 1;
        }
    }
    if (backup.empty())
        backup = defaultBackupName();
    if (!(st = hfs::writeReplayBackup(*va.dev, plan2, backup))) {
        std::fprintf(stderr, "backup failed, nothing written: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    hfs::BackupInfo bi;
    if (!(st = hfs::readReplayBackup(backup, bi))) {
        std::fprintf(stderr, "backup does not verify, nothing written: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    std::printf("backup      %ls: %zu range(s), %llu bytes, verified\n", backup.c_str(),
                bi.ranges.size(), (unsigned long long)bi.bytes);
    hfs::ReplayStats rs;
    st = hfs::applyReplay(*va.dev, plan2, true, &rs);
    std::printf("written     %llu segment(s), %llu bytes; journal header %s; volume header %s\n",
                (unsigned long long)rs.segmentsWritten, (unsigned long long)rs.bytesWritten,
                rs.headerWritten ? "updated" : "unchanged",
                rs.markedClean ? "marked unmounted" : "unchanged");
    if (!st) {
        std::fprintf(stderr, "REPLAY FAILED: %s\nThe replay can be run again (it is idempotent) "
                             "or undone: pandata-hfsmount replay-undo %ls %ls --yes\n",
                     hfs::describe(st).c_str(), va.path.c_str(), backup.c_str());
        return 1;
    }
    hfs::VolumeHealth after;
    if ((st = hfs::assessVolume(*va.dev, va.off, after)))
        std::printf("state now   %s\n", after.describe().c_str());
    std::printf("undo with   pandata-hfsmount replay-undo %ls %ls --yes\n", va.path.c_str(), backup.c_str());
    return st && after.clean() ? 0 : 1;
}

// replay-undo <dev> <backup> [--yes] [--ignore-size]
int cmdReplayUndo(int argc, wchar_t **argv)
{
    if (argc < 4)
        return usage();
    std::wstring path = expandPath(argv[2]), backup = argv[3];
    bool yes = false, ignoreSize = false;
    for (int i = 4; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"--yes")
            yes = true;
        else if (a == L"--ignore-size")
            ignoreSize = true;
        else
            return usage();
    }
    hfs::BackupInfo bi;
    hfs::Status st = hfs::readReplayBackup(backup, bi);
    if (!st) {
        std::fprintf(stderr, "%ls: %s\n", backup.c_str(), hfs::describe(st).c_str());
        return 1;
    }
    std::printf("backup      volume @%llu, device %llu bytes, %zu range(s), %llu bytes, verified\n",
                (unsigned long long)bi.volOffset, (unsigned long long)bi.deviceSize,
                bi.ranges.size(), (unsigned long long)bi.bytes);
    if (!yes) {
        std::printf("dry run: add --yes to write the saved ranges back to %ls\n", path.c_str());
        return 0;
    }
    auto dev = openOrReport(path, true);
    if (!dev)
        return 1;
    if (auto *dd = dynamic_cast<hfs::DiskDevice *>(dev.get())) {
        uint64_t lo = UINT64_MAX, hi = 0;
        for (const hfs::ByteRange &r : bi.ranges) {
            lo = std::min(lo, r.offset);
            hi = std::max(hi, r.offset + r.length);
        }
        std::wstring err;
        if (!bi.ranges.empty() && !dd->prepareWrite(lo, hi - lo, &err)) {
            std::fprintf(stderr, "cannot get write access: %ls\n", err.c_str());
            return 1;
        }
    }
    st = hfs::restoreReplayBackup(*dev, backup, ignoreSize);
    if (!st) {
        std::fprintf(stderr, "restore failed: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    hfs::VolumeHealth h;
    if (hfs::assessVolume(*dev, bi.volOffset, h))
        std::printf("restored    state now: %s\n", h.describe().c_str());
    return 0;
}

// ---------------------------------------------------------------- stage 12: repair

std::string jsonStr(const std::string &s)
{
    std::string o = "\"";
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') {
            o += '\\';
            o += char(c);
        } else if (c < 0x20) {
            char b[8];
            std::snprintf(b, sizeof b, "\\u%04x", c);
            o += b;
        } else {
            o += char(c);
        }
    }
    return o + "\"";
}

std::string jsonList(const std::vector<std::string> &v)
{
    std::string o = "[";
    for (size_t i = 0; i < v.size(); ++i)
        o += (i ? "," : "") + jsonStr(v[i]);
    return o + "]";
}

// Machine-readable check + repair plan (the GUI reads this).
void printRepairJson(const hfs::RepairPlan &p)
{
    std::vector<std::string> actions;
    for (const hfs::RepairAction &a : p.actions)
        actions.push_back(a.text);
    std::vector<std::string> codes;
    for (const hfs::RepairAction &a : p.actions)
        codes.push_back(a.code);
    std::printf("{\"state\":%s,\"clean\":%s,\"checkError\":%s,\"problemCount\":%llu,\"problems\":%s,"
                "\"repairable\":%s,\"nothingToDo\":%s,\"level\":%d,\"actions\":%s,\"codes\":%s,"
                "\"damaged\":%s,\"refusals\":%s,\"writeBytes\":%llu}\n",
                jsonStr(p.healthBefore.describe()).c_str(), p.healthBefore.clean() ? "true" : "false",
                jsonStr(p.checkError).c_str(), (unsigned long long)p.before.problemCount,
                jsonList(p.before.problems).c_str(), p.possible() ? "true" : "false",
                p.nothingToDo() ? "true" : "false", p.level(), jsonList(actions).c_str(),
                jsonList(codes).c_str(), jsonList(p.damagedFiles).c_str(), jsonList(p.refusals).c_str(),
                (unsigned long long)p.bytes);
}

std::wstring defaultRepairBackupName()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t b[64];
    std::swprintf(b, 64, L"repair-backup-%04u%02u%02u-%02u%02u%02u.hfsjbak", t.wYear, t.wMonth, t.wDay,
                  t.wHour, t.wMinute, t.wSecond);
    return b;
}

// Physical disk number holding a file (UINT32_MAX if unknown).
uint32_t diskOfFile(const std::wstring &file)
{
    wchar_t full[MAX_PATH * 2], vol[MAX_PATH], guid[MAX_PATH];
    if (!GetFullPathNameW(file.c_str(), MAX_PATH * 2, full, nullptr) ||
        !GetVolumePathNameW(full, vol, MAX_PATH) || !GetVolumeNameForVolumeMountPointW(vol, guid, MAX_PATH))
        return UINT32_MAX;
    std::wstring g = guid;
    for (const hfs::WinVolume &v : hfs::enumerateVolumes())
        if (_wcsicmp(v.guidPath.c_str(), g.c_str()) == 0 && !v.extents.empty())
            return v.extents.front().disk;
    return UINT32_MAX;
}

bool parseOwner(const std::wstring &s, uint32_t &uid, uint32_t &gid);

// repair <dev> [-o off] [--backup file] [--level1] [-v] [--owner U:G] [--yes [--confirm diskNpM]]
int cmdRepair(int argc, wchar_t **argv)
{
    VolumeArgs va;
    if (!locateVolume(argc, argv, va))
        return 1;
    bool yes = false, verbose = false;
    std::wstring backup, confirm;
    hfs::RepairOptions ro;
    ro.areaSize = va.opt.areaSize;
    for (size_t i = 0; i < va.rest.size(); ++i) {
        const std::wstring &a = va.rest[i];
        const bool hasNext = i + 1 < va.rest.size();
        if (a == L"--yes")
            yes = true;
        else if (a == L"-v")
            verbose = true;
        else if (a == L"--level1")
            ro.structural = false;
        else if (a == L"--backup" && hasNext)
            backup = va.rest[++i];
        else if (a == L"--confirm" && hasNext)
            confirm = va.rest[++i];
        else if (a == L"--owner" && hasNext) {
            if (!parseOwner(va.rest[++i], ro.ownerID, ro.groupID)) {
                std::fprintf(stderr, "--owner needs UID:GID (decimal, e.g. 501:80)\n");
                return 2;
            }
        } else
            return usage();
    }
    if (va.inWrapper) {
        std::fprintf(stderr, "repair: volumes inside an HFS wrapper are not supported\n");
        return 1;
    }
    hfs::RepairPlan plan;
    hfs::Status st = hfs::planRepair(*va.dev, va.off, ro, plan);
    if (!st) {
        std::fprintf(stderr, "repair: %s (image the medium first)\n", hfs::describe(st).c_str());
        return 1;
    }
    std::fputs(hfs::describe(plan, verbose).c_str(), stdout);
    if (!plan.possible())
        return 1;
    if (plan.nothingToDo())
        return 0;

    auto *disk = dynamic_cast<hfs::DiskDevice *>(va.dev.get());
    std::string confirmText;
    if (disk) {
        const hfs::DiskDeviceInfo &di = disk->info();
        if (di.diskNumber == UINT32_MAX) {
            std::fprintf(stderr, "repair: refused: the physical disk is unknown\n");
            return 1;
        }
        for (const hfs::DiskInfo &d : hfs::enumerateDisks())
            if (d.number == di.diskNumber && d.hostsSystem) {
                std::fprintf(stderr, "repair: refused: disk%u holds the Windows system\n", d.number);
                return 1;
            }
        confirmText = "disk" + std::to_string(di.diskNumber);
        bool named = false;
        if (!di.isVolume)
            for (const hfs::Partition &p : hfs::readPartitionTable(*va.dev).parts)
                if (p.offset == va.off) {
                    confirmText += "p" + std::to_string(p.index);
                    named = true;
                }
        if (!named)
            confirmText += "@" + std::to_string(di.diskOffset + va.off);
    }
    if (!yes) {
        std::printf("dry run: nothing written. Add --yes to repair (a backup of every range written "
                    "is saved first%s).\n", confirmText.empty() ? "" : "; you will be asked to type the target");
        return 0;
    }
    if (backup.empty())
        backup = defaultRepairBackupName();
    if (disk && diskOfFile(backup) == disk->info().diskNumber) {
        std::fprintf(stderr, "repair: refused: the backup file %ls would be on the disk being repaired; "
                             "choose another place with --backup\n", backup.c_str());
        return 1;
    }
    if (!confirmText.empty()) {
        if (confirm.empty()) {
            std::printf("The metadata of the volume above will be rewritten. Type %s to repair: ",
                        confirmText.c_str());
            std::fflush(stdout);
            char line[128] = {};
            if (!std::fgets(line, sizeof line, stdin))
                line[0] = 0;
            std::string s = line;
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
                s.pop_back();
            confirm.assign(s.begin(), s.end());
        }
        if (confirm != std::wstring(confirmText.begin(), confirmText.end())) {
            std::fprintf(stderr, "repair: not confirmed, nothing written\n");
            return 1;
        }
    }

    // Writable handle, exclusive access to the volume, then plan again from it: the plan that is
    // applied is made from exactly what is on the medium now.
    va.dev.reset();
    va.dev = openOrReport(va.path, true);
    if (!va.dev)
        return 1;
    if (auto *dd = dynamic_cast<hfs::DiskDevice *>(va.dev.get())) {
        uint8_t b[512];
        hfs::VolumeHeader vh;
        if (va.dev->readAt(va.off + 1024, b, sizeof b))
            vh.parse(b);
        const uint64_t len = std::max<uint64_t>(uint64_t(vh.totalBlocks) * vh.blockSize,
                                                va.opt.areaSize ? va.opt.areaSize : va.dev->size() - va.off);
        std::wstring err;
        if (!dd->prepareWrite(va.off, len, &err)) {
            std::fprintf(stderr, "repair: cannot get write access: %ls\n", err.c_str());
            return 1;
        }
    }
    hfs::RepairPlan plan2;
    if (!(st = hfs::planRepair(*va.dev, va.off, ro, plan2)) || !plan2.possible() ||
        plan2.ranges.size() != plan.ranges.size() || plan2.rangeCrc != plan.rangeCrc) {
        std::fprintf(stderr, "repair: the volume changed since the dry run, nothing written%s%s\n",
                     st ? "" : ": ", st ? "" : hfs::describe(st).c_str());
        return 1;
    }
    if (!(st = hfs::writeRepairBackup(*va.dev, plan2, backup))) {
        std::fprintf(stderr, "backup failed, nothing written: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    hfs::BackupInfo bi;
    if (!(st = hfs::readReplayBackup(backup, bi))) {
        std::fprintf(stderr, "backup does not verify, nothing written: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    std::printf("backup      %ls: %zu range(s), %llu bytes, verified\n", backup.c_str(), bi.ranges.size(),
                (unsigned long long)bi.bytes);
    hfs::RepairStats rs;
    int lastPct = -1;
    st = hfs::applyRepair(*va.dev, plan2, &rs, [&](uint64_t done, uint64_t total) {
        const int pct = total ? int(done * 100 / total) : 100;
        if (pct / 10 != lastPct / 10) {
            std::fprintf(stderr, "  %d%%\r", pct);
            lastPct = pct;
        }
    });
    if (lastPct >= 0)
        std::fprintf(stderr, "\n");
    std::printf("written     %llu range(s), %llu bytes\n", (unsigned long long)rs.rangesWritten,
                (unsigned long long)rs.bytesWritten);
    if (!st) {
        std::fprintf(stderr, "REPAIR FAILED: %s\nThe volume is marked as being repaired. Undo it: "
                             "pandata-hfsmount repair-undo %ls %ls --yes  (then check the medium and repair again)\n",
                     hfs::describe(st).c_str(), va.path.c_str(), backup.c_str());
        return 1;
    }
    hfs::VolumeHealth after;
    std::unique_ptr<hfs::Volume> v;
    hfs::ConsistencyReport rep;
    st = hfs::assessVolume(*va.dev, va.off, after);
    if (st)
        st = hfs::Volume::open(*va.dev, va.off, v, va.opt);
    if (st)
        st = hfs::checkConsistency(*v, rep);
    std::printf("state now   %s; check: %s\n", after.describe().c_str(),
                !st ? hfs::describe(st).c_str() : rep.ok() ? "clean" : "PROBLEMS");
    std::printf("undo with   pandata-hfsmount repair-undo %ls %ls --yes\n", va.path.c_str(), backup.c_str());
    return st && rep.ok() && after.clean() ? 0 : 1;
}

// ---------------------------------------------------------------- stage 6: writing

// "UID:GID", decimal, each 0..4294967294 (UINT32_MAX is no owner on macOS).
bool parseOwner(const std::wstring &s, uint32_t &uid, uint32_t &gid)
{
    const size_t c = s.find(L':');
    if (c == std::wstring::npos || c == 0 || c + 1 >= s.size())
        return false;
    auto num = [](const std::wstring &t, uint32_t &out) {
        if (t.empty() || t.size() > 10 || t.find_first_not_of(L"0123456789") != std::wstring::npos)
            return false;
        const unsigned long long v = std::wcstoull(t.c_str(), nullptr, 10);
        if (v >= 0xFFFFFFFFull)
            return false;
        out = uint32_t(v);
        return true;
    };
    return num(s.substr(0, c), uid) && num(s.substr(c + 1), gid);
}

// Opens a volume for writing. Image files: any clean volume (journaled ones through their
// journal). Disks and partitions: journaled volumes, and (stage 14) unjournaled ones only with
// --allow-unjournaled - an unjournaled write interrupted by a crash or an unplugged disk leaves
// the volume needing a repair, so that is the user's explicit choice. Such a volume is checked
// for consistency first (writing on top of damage, e.g. left by another driver, spreads it);
// operations are grouped and written home every --sync ms in the safe order (new B-tree nodes
// first, then what points at them; VolumeWriter::Options::groupUnjournaled).
bool openWriter(int argc, wchar_t **argv, VolumeArgs &va, std::unique_ptr<hfs::VolumeWriter> &w,
                bool autoTimes)
{
    va.writable = true;
    if (!locateVolume(argc, argv, va))
        return false;
    bool allowUnjournaled = false;
    for (size_t i = 0; i < va.rest.size(); ++i) {
        if (va.rest[i] == L"--allow-unjournaled") {
            allowUnjournaled = true;
            va.rest.erase(va.rest.begin() + long(i));
            --i;
        }
    }
    auto *disk = dynamic_cast<hfs::DiskDevice *>(va.dev.get());
    if (va.inWrapper) {
        std::fprintf(stderr, "volumes inside an HFS wrapper cannot be written\n");
        return false;
    }
    if (!va.haveHealth) {
        std::fprintf(stderr, "volume state unknown: not opened for writing\n");
        return false;
    }
    if (!va.health.clean()) {
        std::fprintf(stderr, "volume is not clean: %s\n%s\n", va.health.describe().c_str(),
                     va.health.replayable() ? "Replay the journal first: pandata-hfsmount replay <device> --yes"
                                            : "Repair it: pandata-hfsmount repair <device> (checks first, saves a backup).");
        return false;
    }
    const bool unjournaledDisk = disk && !va.health.journaled;
    if (unjournaledDisk) {
        if (!allowUnjournaled) {
            std::fprintf(stderr, "disks and partitions are written only through a journal; this "
                                 "volume is not journaled (copy it to an image file to write it, "
                                 "or pass --allow-unjournaled to write it anyway)\n");
            return false;
        }
        // before anything is written: the volume must check clean
        std::printf("checking the volume before writing without a journal...\n");
        std::fflush(stdout);
        std::unique_ptr<hfs::Volume> v;
        hfs::ConsistencyReport rep;
        hfs::Status cs = hfs::Volume::open(*va.dev, va.off, v, va.opt);
        if (cs)
            cs = hfs::checkConsistency(*v, rep);
        if (!cs || !rep.ok()) {
            std::fprintf(stderr, "volume is not consistent: %s; not opened for writing. Check it "
                                 "(pandata-hfsmount check) and repair it (pandata-hfsmount repair) first.\n",
                         !cs ? hfs::describe(cs).c_str()
                             : (std::to_string(rep.problemCount) + " problem(s), first: " +
                                (rep.problems.empty() ? std::string("?") : rep.problems[0]))
                                   .c_str());
            return false;
        }
        std::printf("volume checks clean\n");
    }
    if (disk) {
        // Volume range (+ the partition end, where a copy of the volume header may live).
        uint8_t b[512];
        if (!va.dev->readAt(va.off + 1024, b, sizeof b)) {
            std::fprintf(stderr, "cannot read the volume header\n");
            return false;
        }
        hfs::VolumeHeader vh;
        vh.parse(b);
        const uint64_t len = std::max<uint64_t>(uint64_t(vh.totalBlocks) * vh.blockSize, va.opt.areaSize);
        std::wstring err;
        if (!disk->prepareWrite(va.off, len, &err)) {
            std::fprintf(stderr, "cannot get write access: %ls\n", err.c_str());
            return false;
        }
    }
    hfs::VolumeWriter::Options o;
    o.volume = va.opt;
    o.autoTimes = autoTimes;
    // Cleanup closes every file (trims the preallocation): appends allocate ahead, 1 MiB at a time
    o.appendClump = 1u << 20;
    // stage 14: grouped like a journal (written home every --sync ms in the safe order)
    o.groupUnjournaled = unjournaledDisk;
    // --owner UID:GID - owner of new files and folders (stage 8a; default 501:80)
    for (size_t i = 0; i < va.rest.size(); ++i) {
        if (va.rest[i] != L"--owner")
            continue;
        if (i + 1 >= va.rest.size() || !parseOwner(va.rest[i + 1], o.ownerID, o.groupID)) {
            std::fprintf(stderr, "--owner needs UID:GID (decimal, e.g. 501:80)\n");
            return false;
        }
        va.rest.erase(va.rest.begin() + long(i), va.rest.begin() + long(i) + 2);
        --i;
    }
    hfs::Status st = hfs::VolumeWriter::open(*va.dev, va.off, o, w);
    if (!st) {
        std::fprintf(stderr, "%ls @%llu: cannot write: %s\n", va.path.c_str(),
                     (unsigned long long)va.off, hfs::describe(st).c_str());
        return false;
    }
    if (const hfs::JournalWriter *j = w->journal()) {
        if (j->stats().initialized)
            std::fprintf(stderr, "note: journal initialized (it was never used: kJINeedInit)\n");
    } else {
        std::fprintf(stderr, "note: volume not journaled: a crash while writing leaves it needing a "
                             "repair (pandata-hfsmount repair)\n");
    }
    return true;
}

int closeWriter(hfs::VolumeWriter &w, int rc)
{
    hfs::Status st = w.close();
    if (!st) {
        std::fprintf(stderr, "volume NOT closed cleanly: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    return rc;
}

// Parent folder + last component (catalog name) of a POSIX-style path.
bool resolveParent(const hfs::Volume &v, const std::wstring &path, uint32_t &parent,
                   std::u16string &leaf)
{
    std::vector<std::u16string> comps = splitPath(path);
    if (comps.empty()) {
        std::fprintf(stderr, "%ls: need a name below the root\n", path.c_str());
        return false;
    }
    leaf = comps.back();
    comps.pop_back();
    hfs::CatalogEntry e;
    hfs::Status st = v.resolvePath(comps, e);
    if (st && e.isDirHardLink())
        st = v.resolveHardLink(e, e);
    if (st && !e.folder)
        st = hfs::Status::error(hfs::Err::NotDir, "");
    if (!st) {
        std::fprintf(stderr, "%ls: parent folder: %s\n", path.c_str(), hfs::describe(st).c_str());
        return false;
    }
    parent = e.cnid;
    return true;
}

int cmdMkdir(int argc, wchar_t **argv)
{
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    if (va.rest.size() != 1)
        return closeWriter(*w, usage());
    uint32_t parent = 0;
    std::u16string leaf;
    if (!resolveParent(w->volume(), va.rest[0], parent, leaf))
        return closeWriter(*w, 1);
    hfs::CatalogEntry e;
    hfs::Status st = w->createFolder(parent, leaf, e);
    if (!st)
        std::fprintf(stderr, "mkdir: %s\n", hfs::describe(st).c_str());
    else
        std::printf("created folder %u\n", e.cnid);
    return closeWriter(*w, st ? 0 : 1);
}

// pandata-hfsmount label <dev|image> [-o byteOffset] "New name": renames the volume (root folder).
// The name is POSIX-style like paths: ':' stands for a catalog '/' (what Finder shows as '/').
int cmdLabel(int argc, wchar_t **argv)
{
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    if (va.rest.size() != 1)
        return closeWriter(*w, usage());
    const std::u16string name = hfs::posixToCatalogName(std::u16string(va.rest[0].begin(), va.rest[0].end()));
    const std::string before = displayName(w->volume().volumeName());
    hfs::Status st = w->setVolumeName(name);
    if (!st)
        std::fprintf(stderr, "label: %s\n", hfs::describe(st).c_str());
    else
        std::printf("volume name '%s' -> '%s'\n", before.c_str(), displayName(w->volume().volumeName()).c_str());
    return closeWriter(*w, st ? 0 : 1);
}

int cmdPut(int argc, wchar_t **argv)
{
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    if (va.rest.size() != 2)
        return closeWriter(*w, usage());
    FILE *in = _wfopen(va.rest[0].c_str(), L"rb");
    if (!in) {
        std::fprintf(stderr, "cannot open %ls\n", va.rest[0].c_str());
        return closeWriter(*w, 1);
    }
    uint32_t parent = 0;
    std::u16string leaf;
    hfs::Status st;
    hfs::CatalogEntry e;
    uint64_t off = 0;
    if (!resolveParent(w->volume(), va.rest[1], parent, leaf)) {
        st = hfs::Status::error(hfs::Err::NotFound, "parent");
    } else {
        st = w->createFile(parent, leaf, e);
        std::vector<uint8_t> buf(1 << 20);
        size_t n;
        while (st && (n = std::fread(buf.data(), 1, buf.size(), in)) > 0) {
            st = w->write(e.cnid, off, buf.data(), n);
            off += n;
        }
        if (st)
            st = w->closeFile(e.cnid);
        if (!st)
            std::fprintf(stderr, "put: %s\n", hfs::describe(st).c_str());
    }
    std::fclose(in);
    if (st)
        std::printf("wrote %llu bytes to file %u\n", (unsigned long long)off, e.cnid);
    return closeWriter(*w, st ? 0 : 1);
}

int cmdRm(int argc, wchar_t **argv)
{
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    if (va.rest.size() != 1)
        return closeWriter(*w, usage());
    hfs::CatalogEntry e;
    hfs::Status st = w->volume().resolvePath(splitPath(va.rest[0]), e);
    if (st)
        st = w->remove(e.cnid);
    if (!st)
        std::fprintf(stderr, "rm: %s\n", hfs::describe(st).c_str());
    return closeWriter(*w, st ? 0 : 1);
}

int cmdMv(int argc, wchar_t **argv)
{
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    bool replace = false;
    std::vector<std::wstring> paths;
    for (const std::wstring &a : va.rest) {
        if (a == L"--replace")
            replace = true;
        else
            paths.push_back(a);
    }
    if (paths.size() != 2)
        return closeWriter(*w, usage());
    hfs::CatalogEntry e;
    hfs::Status st = w->volume().resolvePath(splitPath(paths[0]), e);
    uint32_t parent = 0;
    std::u16string leaf;
    if (st && !resolveParent(w->volume(), paths[1], parent, leaf))
        st = hfs::Status::error(hfs::Err::NotFound, "target folder");
    else if (st)
        st = w->rename(e.cnid, parent, leaf, replace);
    if (!st)
        std::fprintf(stderr, "mv: %s\n", hfs::describe(st).c_str());
    return closeWriter(*w, st ? 0 : 1);
}

// ---------------------------------------------------------------- stage 8: links, xattrs

bool isDrivePath(const wchar_t *p)
{
    return p && iswalpha(p[0]) && p[1] == L':' && (p[2] == L'\\' || p[2] == L'/') && p[3];
}

// ln <dev|img> [-o off] /existing /newlink       (volume not mounted)
// ln X:\existing X:\newlink                      (read-write pandata-hfsmount mount, via DeviceIoControl)
int cmdLn(int argc, wchar_t **argv)
{
    if (argc == 4 && isDrivePath(argv[2]) && isDrivePath(argv[3])) {
        if (towupper(argv[2][0]) != towupper(argv[3][0])) {
            std::fprintf(stderr, "ln: both paths must be on the same volume\n");
            return 1;
        }
        std::wstring rel = std::wstring(argv[3]).substr(2);
        std::replace(rel.begin(), rel.end(), L'/', L'\\');
        HANDLE f = CreateFileW(argv[2], FILE_READ_ATTRIBUTES,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT,
                               nullptr);
        if (f == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            std::fprintf(stderr, "ln: %ls: %ls (win32 %lu)\n", argv[2], win32Text(e).c_str(), e);
            return 1;
        }
        DWORD ret = 0;
        const BOOL ok = DeviceIoControl(f, hfsmount::kIoctlCreateHardLink, const_cast<wchar_t *>(rel.c_str()),
                                        DWORD((rel.size() + 1) * sizeof(wchar_t)), nullptr, 0, &ret, nullptr);
        const DWORD e = ok ? 0 : GetLastError();
        CloseHandle(f);
        if (!ok) {
            if (e == ERROR_INVALID_FUNCTION)
                std::fprintf(stderr, "ln: %lc: is not a read-write pandata-hfsmount volume, or the file is a "
                                     "folder (hard links to folders are not supported)\n", argv[2][0]);
            else
                std::fprintf(stderr, "ln: %ls: %ls (win32 %lu)\n", argv[3], win32Text(e).c_str(), e);
            return 1;
        }
        std::printf("linked %ls -> %ls\n", argv[3], argv[2]);
        return 0;
    }
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    if (va.rest.size() != 2)
        return closeWriter(*w, usage());
    hfs::CatalogEntry e, link;
    hfs::Status st = w->volume().resolvePath(splitPath(va.rest[0]), e);
    uint32_t parent = 0;
    std::u16string leaf;
    if (st && !resolveParent(w->volume(), va.rest[1], parent, leaf))
        st = hfs::Status::error(hfs::Err::NotFound, "target folder");
    else if (st)
        st = w->link(e.cnid, parent, leaf, link);
    if (!st) {
        std::fprintf(stderr, "ln: %s\n", hfs::describe(st).c_str());
        return closeWriter(*w, 1);
    }
    hfs::CatalogEntry obj;
    w->objectOf(link.cnid, obj);
    std::printf("link %u -> file %u (%u links)\n", link.cnid, obj.cnid, obj.bsd.special);
    return closeWriter(*w, 0);
}

// xattr <dev|img> [-o off] /path --set name <value|@file>   |   --rm name
int cmdXattrWrite(int argc, wchar_t **argv)
{
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> w;
    if (!openWriter(argc, argv, va, w, true))
        return 1;
    std::vector<std::wstring> r = va.rest;
    const bool set = r.size() == 4 && r[1] == L"--set";
    const bool rm = r.size() == 3 && r[1] == L"--rm";
    if (!set && !rm)
        return closeWriter(*w, usage());
    hfs::CatalogEntry e;
    hfs::Status st = w->volume().resolvePath(splitPath(r[0]), e);
    const std::u16string name(r[2].begin(), r[2].end());
    if (st && set) {
        std::vector<uint8_t> data;
        if (!r[3].empty() && r[3][0] == L'@') {
            if (!readFileBytes(r[3].c_str() + 1, data)) {
                std::fprintf(stderr, "cannot read %ls\n", r[3].c_str() + 1);
                return closeWriter(*w, 1);
            }
        } else {
            const std::string u = hfs::toUtf8(std::u16string(r[3].begin(), r[3].end()));
            data.assign(u.begin(), u.end());
        }
        st = w->setXattr(e.cnid, name, data.data(), data.size());
    } else if (st) {
        st = w->removeXattr(e.cnid, name);
    }
    if (!st)
        std::fprintf(stderr, "xattr: %s\n", hfs::describe(st).c_str());
    return closeWriter(*w, st ? 0 : 1);
}

// ---------------------------------------------------------------- stage 8a: format

// File systems recognizable at the start of an area (the ones found on lab / client media).
std::string detectFilesystem(hfs::BlockDevice &dev, uint64_t off, uint64_t len)
{
    std::vector<uint8_t> b(4096, 0);
    if (len < 4096 || !dev.readAt(off, b.data(), b.size()))
        return "";
    hfs::ProbeResult pr = hfs::probeVolume(dev, off);
    if (pr.kind != hfs::VolumeKind::None)
        return hfs::describe(pr);
    if (std::memcmp(&b[3], "NTFS    ", 8) == 0)
        return "NTFS";
    if (std::memcmp(&b[3], "EXFAT   ", 8) == 0)
        return "exFAT";
    if (std::memcmp(&b[82], "FAT32   ", 8) == 0)
        return "FAT32";
    if (std::memcmp(&b[54], "FAT1", 4) == 0 || std::memcmp(&b[54], "FAT ", 4) == 0)
        return "FAT";
    if (std::memcmp(&b[32], "NXSB", 4) == 0)
        return "APFS container";
    if (b[1080] == 0x53 && b[1081] == 0xEF)
        return "ext2/3/4";
    if (std::memcmp(&b[0], "-FVE-FS-", 8) == 0 || std::memcmp(&b[3], "-FVE-FS-", 8) == 0)
        return "BitLocker";
    if (std::memcmp(&b[88], "CS", 2) == 0 && b[90] == 1)
        return "CoreStorage";
    return "";
}

// format <image|diskN|device> [-p N] [-o byteOffset --size bytes] [-n name] [--hfsx]
//        [--no-journal] [-b blockSize] [--journal-size bytes] [--owner UID:GID] [--set-type]
//        [--force] [--yes [--confirm TEXT]]
int cmdFormat(int argc, wchar_t **argv)
{
    if (argc < 3)
        return usage();
    const std::wstring path = expandPath(argv[2]);
    hfs::FormatOptions fo;
    int partIndex = 0;
    bool haveOff = false, haveSize = false, yes = false, force = false, setType = false;
    uint64_t off = 0, size = 0;
    std::wstring confirm;
    for (int i = 3; i < argc; ++i) {
        const std::wstring a = argv[i];
        const bool hasNext = i + 1 < argc;
        if (a == L"-p" && hasNext) {
            partIndex = int(std::wcstol(argv[++i], nullptr, 10));
        } else if (a == L"-o" && hasNext) {
            off = std::wcstoull(argv[++i], nullptr, 0);
            haveOff = true;
        } else if (a == L"--size" && hasNext) {
            size = std::wcstoull(argv[++i], nullptr, 0);
            haveSize = true;
        } else if (a == L"-n" && hasNext) {
            const std::wstring n = argv[++i];
            fo.name.assign(n.begin(), n.end());
        } else if (a == L"--hfsx") {
            fo.caseSensitive = true;
        } else if (a == L"--no-journal") {
            fo.journaled = false;
        } else if (a == L"-b" && hasNext) {
            fo.blockSize = uint32_t(std::wcstoul(argv[++i], nullptr, 0));
        } else if (a == L"--journal-size" && hasNext) {
            fo.journalSize = std::wcstoull(argv[++i], nullptr, 0);
        } else if (a == L"--owner" && hasNext) {
            if (!parseOwner(argv[++i], fo.ownerID, fo.groupID)) {
                std::fprintf(stderr, "--owner needs UID:GID (decimal, e.g. 501:80)\n");
                return 2;
            }
        } else if (a == L"--set-type") {
            setType = true;
        } else if (a == L"--force") {
            force = true;
        } else if (a == L"--yes") {
            yes = true;
        } else if (a == L"--confirm" && hasNext) {
            confirm = argv[++i];
        } else {
            return usage();
        }
    }
    if (haveOff != haveSize || (haveOff && partIndex)) {
        std::fprintf(stderr, "format: give either -p N, or -o byteOffset with --size bytes\n");
        return 2;
    }

    // Read-only first: find the area and everything that is about to be destroyed.
    auto dev = openOrReport(path, false);
    if (!dev)
        return 1;
    auto *disk = dynamic_cast<hfs::DiskDevice *>(dev.get());
    const bool wholeDisk = disk && !disk->info().isVolume;
    printDeviceHeader(path, *dev);
    std::string confirmText; // what the user must type (disks and partitions)
    hfs::Partition part;
    bool havePart = false;
    if (disk) {
        const hfs::DiskDeviceInfo &di = disk->info();
        bool found = false;
        for (const hfs::DiskInfo &d : hfs::enumerateDisks()) {
            if (d.number != di.diskNumber)
                continue;
            found = true;
            std::printf("disk        disk%u: %s, serial '%s', %llu bytes%s\n", d.number,
                        d.displayName().c_str(), d.serial.c_str(), (unsigned long long)d.size,
                        d.hostsSystem ? ", SYSTEM DISK" : "");
            if (d.hostsSystem) {
                std::fprintf(stderr, "format: refused: disk%u holds the Windows system\n", d.number);
                return 1;
            }
        }
        if (!found) {
            std::fprintf(stderr, "format: refused: the physical disk of %ls is unknown\n", path.c_str());
            return 1;
        }
        confirmText = "disk" + std::to_string(di.diskNumber);
    }
    if (wholeDisk || (!disk && !haveOff)) {
        const hfs::PartitionTable t = hfs::readPartitionTable(*dev);
        if (!partIndex) {
            if (wholeDisk || !t.parts.empty()) {
                std::fprintf(stderr, "format: choose a partition with -p N (%s; the partition "
                                     "table itself is not created or changed here):\n",
                             hfs::schemeName(t.scheme));
                for (const hfs::Partition &p : t.parts)
                    std::fprintf(stderr, "  %s\n", hfs::describe(p).c_str());
                return 1;
            }
            size = dev->size(); // image file without a partition table: all of it
        } else {
            const hfs::Partition *p = t.byIndex(partIndex);
            if (!p) {
                std::fprintf(stderr, "format: no partition %d\n", partIndex);
                return 1;
            }
            if (p->truncated) {
                std::fprintf(stderr, "format: partition %d extends past the device end\n", partIndex);
                return 1;
            }
            for (const std::string &w : t.warnings)
                std::fprintf(stderr, "warning: partition table: %s\n", w.c_str());
            part = *p;
            havePart = true;
            off = p->offset;
            size = p->length;
            if (disk)
                confirmText += "p" + std::to_string(partIndex);
        }
    } else if (disk) {
        // A partition / volume device: all of it.
        off = 0;
        size = dev->size();
        confirmText += "@" + std::to_string(disk->info().diskOffset);
        if (setType) {
            std::fprintf(stderr, "format: --set-type needs the disk form (diskN -p M)\n");
            return 2;
        }
    } else if (!haveOff) {
        size = dev->size();
    }
    if (off > dev->size() || size > dev->size() - off || !size) {
        std::fprintf(stderr, "format: area beyond the device end\n");
        return 1;
    }
    std::printf("area        @%llu, %llu bytes", (unsigned long long)off, (unsigned long long)size);
    if (havePart)
        std::printf(", %s", hfs::describe(part).c_str());
    std::printf("\n");

    int blockers = 0;
    const std::string fs = detectFilesystem(*dev, off, size);
    if (!fs.empty()) {
        std::printf("contains    %s  <- WILL BE DESTROYED\n", fs.c_str());
        ++blockers;
    }
    if (disk && disk->info().diskNumber != UINT32_MAX) {
        const uint64_t da = disk->info().diskOffset + off, db = da + size;
        for (const hfs::WinVolume &v : hfs::enumerateVolumes())
            for (const hfs::DiskExtent &e : v.extents)
                if (e.disk == disk->info().diskNumber && e.offset < db && da < e.offset + e.length) {
                    std::wstring mp;
                    for (const std::wstring &m : v.mountPoints)
                        mp += (mp.empty() ? L"" : L",") + m;
                    std::printf("windows     volume %ls %ls '%ls'%s\n", mp.empty() ? L"-" : mp.c_str(),
                                v.fsName.empty() ? L"(unknown)" : v.fsName.c_str(), v.label.c_str(),
                                v.isSystem ? " SYSTEM" : "");
                    if (v.isSystem) {
                        std::fprintf(stderr, "format: refused: overlaps the Windows system volume\n");
                        return 1;
                    }
                    if (!v.fsName.empty() && v.fsName != L"RAW")
                        ++blockers;
                }
    }
    if (havePart && !part.hfsType())
        std::printf("type        %s: macOS will not mount HFS+ from it%s\n", part.typeName().c_str(),
                    setType ? " -> changed to Apple HFS (--set-type)"
                            : " (add --set-type to change it to Apple HFS)");

    hfs::FormatPlan plan;
    hfs::Status st = hfs::planFormat(size, dev->sectorSize(), fo, plan);
    if (!st) {
        std::fprintf(stderr, "format: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    std::printf("new volume  %s", hfs::describe(plan).c_str());
    std::printf("root owner  %u:%u, mode %04o\n", fo.ownerID, fo.groupID, fo.rootMode);
    if (blockers && !force) {
        std::fprintf(stderr, "format: refused: the area holds a file system (see above); add "
                             "--force to destroy it\n");
        return 1;
    }
    std::vector<hfs::TableWrite> typeWrites;
    if (setType && havePart && !(st = hfs::planSetHfsType(*dev, partIndex, typeWrites))) {
        std::fprintf(stderr, "format: cannot change the partition type: %s\n", hfs::describe(st).c_str());
        return 1;
    }
    for (const hfs::TableWrite &w : typeWrites)
        std::printf("table       %s @%llu (%zu bytes)\n", w.what.c_str(),
                    (unsigned long long)w.offset, w.data.size());
    if (!yes) {
        std::printf("dry run: nothing written. Add --yes to format%s.\n",
                    confirmText.empty() ? "" : " (you will be asked to type the target)");
        return 0;
    }
    if (!confirmText.empty()) {
        if (confirm.empty()) {
            std::printf("ALL DATA in the area above will be lost. Type %s to format: ",
                        confirmText.c_str());
            std::fflush(stdout);
            char line[128] = {};
            if (!std::fgets(line, sizeof line, stdin))
                line[0] = 0;
            std::string s = line;
            while (!s.empty() && (s.back() == '\n' || s.back() == '\r' || s.back() == ' '))
                s.pop_back();
            confirm.assign(s.begin(), s.end());
        }
        if (confirm != std::wstring(confirmText.begin(), confirmText.end())) {
            std::fprintf(stderr, "format: not confirmed, nothing written\n");
            return 1;
        }
    }

    // Writable handle, exclusive access to the area (and the table sectors for --set-type).
    dev.reset();
    dev = openOrReport(path, true);
    if (!dev)
        return 1;
    disk = dynamic_cast<hfs::DiskDevice *>(dev.get());
    if (disk) {
        std::wstring err;
        bool ok = disk->prepareWrite(off, size, &err);
        for (size_t i = 0; ok && i < typeWrites.size(); ++i)
            ok = disk->prepareWrite(typeWrites[i].offset, typeWrites[i].data.size(), &err);
        if (!ok) {
            std::fprintf(stderr, "format: cannot get write access: %ls\n", err.c_str());
            return 1;
        }
        // The table may have changed between the dry run and the lock.
        std::vector<hfs::TableWrite> again;
        if (setType && havePart && (!(st = hfs::planSetHfsType(*dev, partIndex, again)) ||
                                    again.size() != typeWrites.size())) {
            std::fprintf(stderr, "format: partition table changed, nothing written\n");
            return 1;
        }
        typeWrites = std::move(again);
    }
    int lastPct = -1;
    st = hfs::formatVolume(*dev, off, size, fo, &plan, [&](uint64_t done, uint64_t total) {
        const int pct = total ? int(done * 100 / total) : 100;
        if (pct / 10 != lastPct / 10) {
            std::fprintf(stderr, "  %d%%\r", pct);
            lastPct = pct;
        }
    });
    if (lastPct >= 0)
        std::fprintf(stderr, "\n");
    if (!st) {
        std::fprintf(stderr, "FORMAT FAILED: %s\n(the area holds no valid volume now; run the "
                             "command again)\n", hfs::describe(st).c_str());
        return 1;
    }
    if (!typeWrites.empty()) {
        if (!(st = hfs::applyTableWrites(*dev, typeWrites))) {
            std::fprintf(stderr, "partition type NOT changed: %s\n", hfs::describe(st).c_str());
            return 1;
        }
        std::printf("partition type set to Apple HFS\n");
        if (disk && !disk->rereadPartitionTable())
            std::fprintf(stderr, "note: Windows did not re-read the partition table (win32 %u); "
                                 "reconnect the disk\n", dev->lastError());
    }

    // Check what was written: it opens, is clean and consistent.
    hfs::VolumeHealth h;
    std::unique_ptr<hfs::Volume> v;
    hfs::ConsistencyReport rep;
    st = hfs::assessVolume(*dev, off, h);
    if (st)
        st = hfs::Volume::open(*dev, off, v);
    if (st)
        st = hfs::checkConsistency(*v, rep);
    if (!st || !rep.ok() || !h.clean()) {
        std::fprintf(stderr, "FORMAT CHECK FAILED: %s%s\n", st ? h.describe().c_str() : hfs::describe(st).c_str(),
                     rep.problems.empty() ? "" : (", " + rep.problems[0]).c_str());
        return 1;
    }
    std::printf("formatted   '%s' %s, %llu bytes free, %s\n", displayName(v->volumeName()).c_str(),
                v->isHfsx() ? "HFSX" : "HFS+",
                (unsigned long long)v->header().freeBlocks * v->header().blockSize,
                h.describe().c_str());
    return 0;
}

// ---------------------------------------------------------------- stage 3: WinFsp mount

int cmdMount(int argc, wchar_t **argv)
{
    bool rw = false;
    for (int i = 3; i < argc; ++i)
        rw |= std::wstring(argv[i]) == L"--rw";
    VolumeArgs va;
    std::unique_ptr<hfs::VolumeWriter> writer;
    if (rw ? !openWriter(argc, argv, va, writer, false) : !openVolumeArgs(argc, argv, va))
        return 1;
    hfsmount::HfsMountOptions opt;
    // A writer that is not closed leaves the volume marked dirty: every early exit closes it.
    auto bail = [&](int rc) { return writer ? closeWriter(*writer, rc) : rc; };
    for (size_t i = 0; i < va.rest.size(); ++i) {
        const std::wstring &a = va.rest[i];
        const bool hasNext = i + 1 < va.rest.size();
        if (a == L"--rw") {
            continue;
        } else if (a == L"--sync" && hasNext) {
            opt.syncMs = uint32_t(std::wcstoul(va.rest[++i].c_str(), nullptr, 0));
        } else if (a == L"-m" && hasNext) {
            opt.mountPoint = va.rest[++i];
        } else if (a == L"-t" && hasNext) {
            opt.timeoutSec = uint32_t(std::wcstoul(va.rest[++i].c_str(), nullptr, 0));
        } else if (a == L"-d" && hasNext) {
            opt.debugFlags = uint32_t(std::wcstol(va.rest[++i].c_str(), nullptr, 0));
        } else if (a == L"--stop-event" && hasNext) {
            opt.stopEvent = va.rest[++i];
        } else if (a == L"--parent" && hasNext) {
            opt.parentPid = uint32_t(std::wcstoul(va.rest[++i].c_str(), nullptr, 0));
        } else if (a == L"--symlinks" && hasNext) {
            std::wstring m = va.rest[++i];
            if (m == L"reparse")
                opt.symlinks = hfsmount::SymlinkMode::Reparse;
            else if (m == L"file")
                opt.symlinks = hfsmount::SymlinkMode::File;
            else
                return bail(usage());
        } else {
            return bail(usage());
        }
    }
    const hfs::Volume &v = writer ? writer->volume() : *va.vol;
    const hfs::VolumeHeader &h = v.header();
    // TZ p.5: a dirty volume is mounted read-only only (openWriter refuses it for --rw).
    if (!writer && va.haveHealth && !va.health.clean())
        std::fprintf(stderr, "WARNING: volume is not clean: %s. Read-only.%s\n",
                     va.health.describe().c_str(),
                     va.health.replayable() ? " 'pandata-hfsmount replay' replays the journal (writes to the device)." : "");
    std::printf("volume '%s' %s @%llu, %llu bytes, %s\n", displayName(v.volumeName()).c_str(),
                v.isHfsx() ? "HFSX" : "HFS+", (unsigned long long)v.offset(),
                (unsigned long long)h.totalBlocks * h.blockSize,
                v.caseSensitive() ? "case-sensitive" : "case-insensitive");
    std::wstring err;
    if (!hfsmount::loadWinFsp(&err)) {
        std::fprintf(stderr, "%ls\n", err.c_str());
        return bail(1);
    }
    return hfsmount::runHfsMount(v, opt, writer.get());
}

int cmdDemo(int argc, wchar_t **argv)
{
    hfsmount::DemoMountOptions opt;
    for (int i = 2; i < argc; ++i) {
        std::wstring a = argv[i];
        if (a == L"-m" && i + 1 < argc)
            opt.mountPoint = argv[++i];
        else if (a == L"-t" && i + 1 < argc)
            opt.timeoutSec = uint32_t(std::wcstoul(argv[++i], nullptr, 0));
        else if (a == L"-d" && i + 1 < argc)
            opt.debugFlags = uint32_t(std::wcstol(argv[++i], nullptr, 0));
        else
            return usage();
    }
    std::wstring err;
    if (!hfsmount::loadWinFsp(&err)) {
        std::fprintf(stderr, "%ls\n", err.c_str());
        return 1;
    }
    return hfsmount::runDemoMount(opt);
}

} // namespace

int wmain(int argc, wchar_t **argv)
{
    // stderr into a pipe (pandata-hfsgui) is fully buffered by the CRT: errors of a mounted volume
    // would reach the GUI log only at unmount. Unbuffered = each fprintf is written at once.
    std::setvbuf(stderr, nullptr, _IONBF, 0);
    if (argc < 2)
        return usage();
    std::wstring cmd = argv[1];
    if (cmd == L"demo")
        return cmdDemo(argc, argv);
    if (cmd == L"disks")
        return cmdDisks();
    if (cmd == L"scan")
        return cmdScan(argc, argv);
    if (cmd == L"probe")
        return cmdProbe(argc, argv);
    if (cmd == L"write-selftest")
        return cmdWriteSelftest(argc, argv);
    if (cmd == L"info")
        return cmdInfo(argc, argv);
    if (cmd == L"ls")
        return cmdLs(argc, argv, false);
    if (cmd == L"tree")
        return cmdLs(argc, argv, true);
    if (cmd == L"cat")
        return cmdCat(argc, argv);
    if (cmd == L"check")
        return cmdCheck(argc, argv);
    if (cmd == L"mount")
        return cmdMount(argc, argv);
    if (cmd == L"mkdir")
        return cmdMkdir(argc, argv);
    if (cmd == L"put")
        return cmdPut(argc, argv);
    if (cmd == L"rm")
        return cmdRm(argc, argv);
    if (cmd == L"mv")
        return cmdMv(argc, argv);
    if (cmd == L"label")
        return cmdLabel(argc, argv);
    if (cmd == L"xattr") {
        for (int i = 3; i < argc; ++i)
            if (std::wstring(argv[i]) == L"--set" || std::wstring(argv[i]) == L"--rm")
                return cmdXattrWrite(argc, argv);
        return cmdXattr(argc, argv);
    }
    if (cmd == L"ln")
        return cmdLn(argc, argv);
    if (cmd == L"format")
        return cmdFormat(argc, argv);
    if (cmd == L"make-decmpfs")
        return cmdMakeDecmpfs(argc, argv);
    if (cmd == L"make-test-image")
        return cmdMakeTestImage(argc, argv);
    if (cmd == L"journal")
        return cmdJournal(argc, argv);
    if (cmd == L"replay")
        return cmdReplay(argc, argv);
    if (cmd == L"replay-undo" || cmd == L"repair-undo")
        return cmdReplayUndo(argc, argv); // same backup format (journal.h)
    if (cmd == L"repair")
        return cmdRepair(argc, argv);
    return usage();
}
