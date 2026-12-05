#include "volume_scan.h"

#include <algorithm>
#include <cstdio>

namespace hfs {

namespace {

// Where first partitions usually start, used only when the table gives no HFS volume.
const uint64_t kGuessOffsets[] = {
    0,                  // unpartitioned volume / partition image
    20480,              // GPT LBA 40 (macOS, no EFI partition)
    32256,              // MBR, 63-sector CHS alignment (old Windows/Linux)
    1048576,            // 1 MiB alignment (Windows Vista+, Linux)
    2097152,            // 2 MiB
    209735680,          // macOS GPT: EFI 200 MiB at LBA 40 -> HFS+ at LBA 409640 (512)
    209743872,          // same on 4Kn disks: EFI at LBA 6 -> LBA 51206 (4096)
};

bool alreadyFound(const ScanResult &r, uint64_t volOffset)
{
    for (const FoundVolume &v : r.volumes)
        if (v.probe.volumeOffset == volOffset)
            return true;
    return false;
}

void checkFit(FoundVolume &v, uint64_t devSize)
{
    const uint64_t vs = v.volumeSize();
    if (v.hasPartition && !v.probe.inHfsWrapper && vs > v.partition.length)
        v.notes.push_back("volume (" + std::to_string(vs) + " bytes) is larger than its partition (" +
                          std::to_string(v.partition.length) + ")");
    if (v.probe.volumeOffset + vs > devSize)
        v.notes.push_back("volume extends past the end of the device (truncated image?)");
}

} // namespace

ScanResult scanDevice(BlockDevice &dev)
{
    ScanResult r;
    r.table = readPartitionTable(dev);

    // Every partition is probed, whatever its type: on recovered media the type byte/GUID
    // is often wrong (HFS+ restored into a "Microsoft basic data" partition, etc.).
    for (const Partition &p : r.table.parts) {
        if (p.scheme == PartScheme::Mbr && (p.mbrType == 0xEE || p.mbrType == 0x05 ||
                                            p.mbrType == 0x0F || p.mbrType == 0x85))
            continue;
        if (p.scheme == PartScheme::Apm && p.apmType == "Apple_partition_map")
            continue;
        ProbeResult pr = probeVolume(dev, p.offset);
        if (pr.kind == VolumeKind::None) {
            if (p.hfsType())
                r.notes.push_back("partition #" + std::to_string(p.index) +
                                  " is typed HFS but has no valid HFS+ volume header (damaged, "
                                  "classic HFS, or encrypted)");
            continue;
        }
        if (alreadyFound(r, pr.volumeOffset))
            continue;
        FoundVolume v;
        v.probe = pr;
        v.hasPartition = true;
        v.partition = p;
        if (!p.hfsType())
            v.notes.push_back("partition type is " + p.typeName() + ", not HFS");
        checkFit(v, dev.size());
        r.volumes.push_back(v);
    }

    if (r.volumes.empty()) {
        for (uint64_t off : kGuessOffsets) {
            if (off + 1536 > dev.size())
                continue;
            ProbeResult pr = probeVolume(dev, off);
            if (pr.kind == VolumeKind::None || alreadyFound(r, pr.volumeOffset))
                continue;
            FoundVolume v;
            v.probe = pr;
            v.heuristic = off != 0 || r.table.scheme != PartScheme::None;
            if (v.heuristic)
                v.notes.push_back("found at a guessed offset: partition table missing or damaged");
            checkFit(v, dev.size());
            r.volumes.push_back(v);
        }
    }
    return r;
}

std::string describe(const ScanResult &r)
{
    std::string s;
    char buf[160];
    std::snprintf(buf, sizeof buf, "partition table: %s (LBA %u)%s%s\n", schemeName(r.table.scheme),
                  r.table.sectorSize, r.table.hybridMbr ? ", hybrid MBR" : "",
                  r.table.gptFromBackup ? ", from backup GPT" : "");
    s += buf;
    for (const std::string &w : r.table.warnings)
        s += "  warning: " + w + "\n";
    for (const Partition &p : r.table.parts)
        s += "  " + describe(p) + "\n";
    std::snprintf(buf, sizeof buf, "HFS+/HFSX volumes: %zu\n", r.volumes.size());
    s += buf;
    for (const FoundVolume &v : r.volumes) {
        s += "  ";
        if (v.hasPartition)
            s += "[partition #" + std::to_string(v.partition.index) + "] ";
        else
            s += v.heuristic ? "[guessed offset] " : "[whole device] ";
        s += describe(v.probe) + "\n";
        for (const std::string &n : v.notes)
            s += "    note: " + n + "\n";
    }
    for (const std::string &n : r.notes)
        s += "  note: " + n + "\n";
    return s;
}

} // namespace hfs
