#include "hfs_probe.h"

#include <cstdio>

#include "endian.h"

namespace hfs {

namespace {

constexpr uint16_t kSigHfsPlus = 0x482B; // 'H+'
constexpr uint16_t kSigHfsx    = 0x4858; // 'HX'
constexpr uint16_t kSigHfs     = 0x4244; // 'BD' classic HFS MDB (possible wrapper)

bool parseHeader(const uint8_t *h, uint64_t volOffset, ProbeResult &r)
{
    uint16_t sig = be16(h + 0);
    uint16_t ver = be16(h + 2);
    if (!((sig == kSigHfsPlus && ver == 4) || (sig == kSigHfsx && ver == 5)))
        return false;

    uint32_t blockSize = be32(h + 40);
    // blockSize must be a power of two, >= 512
    if (blockSize < 512 || (blockSize & (blockSize - 1)) != 0)
        return false;

    r.kind = sig == kSigHfsx ? VolumeKind::Hfsx : VolumeKind::HfsPlus;
    r.volumeOffset = volOffset;
    r.version = ver;
    r.attributes = be32(h + 4);
    for (int i = 0; i < 4; ++i) {
        char c = char(h[8 + i]);
        r.lastMountedVersion[i] = (c >= 0x20 && c < 0x7f) ? c : '?';
    }
    r.journalInfoBlock = be32(h + 12);
    r.fileCount = be32(h + 32);
    r.folderCount = be32(h + 36);
    r.blockSize = blockSize;
    r.totalBlocks = be32(h + 44);
    r.freeBlocks = be32(h + 48);
    return true;
}

} // namespace

ProbeResult probeVolume(BlockDevice &dev, uint64_t offset)
{
    ProbeResult r;
    uint8_t hdr[512];
    if (!dev.readAt(offset + 1024, hdr, sizeof hdr))
        return r;

    if (parseHeader(hdr, offset, r))
        return r;

    // Classic HFS MDB with embedded HFS+ volume (drEmbedSigWord == 'H+').
    if (be16(hdr + 0) == kSigHfs && be16(hdr + 0x7C) == kSigHfsPlus) {
        uint32_t alBlkSiz = be32(hdr + 0x14);
        uint16_t alBlSt = be16(hdr + 0x1C);        // in 512-byte sectors
        uint16_t embedStart = be16(hdr + 0x7E);    // drEmbedExtent.startBlock
        if (alBlkSiz == 0 || (alBlkSiz % 512) != 0)
            return r;
        uint64_t embOffset = offset + uint64_t(alBlSt) * 512 + uint64_t(embedStart) * alBlkSiz;
        if (!dev.readAt(embOffset + 1024, hdr, sizeof hdr))
            return r;
        if (parseHeader(hdr, embOffset, r))
            r.inHfsWrapper = true;
    }
    return r;
}

const char *kindName(VolumeKind k)
{
    switch (k) {
    case VolumeKind::HfsPlus: return "HFS+";
    case VolumeKind::Hfsx:    return "HFSX";
    default:                  return "none";
    }
}

std::string describe(const ProbeResult &r)
{
    if (r.kind == VolumeKind::None)
        return "no HFS+/HFSX volume";
    char buf[512];
    std::snprintf(buf, sizeof buf,
                  "%s%s @%llu: blockSize=%u total=%u free=%u files=%u folders=%u "
                  "attr=0x%08X%s%s%s lastMounted='%s'",
                  kindName(r.kind), r.inHfsWrapper ? " (in HFS wrapper)" : "",
                  (unsigned long long)r.volumeOffset, r.blockSize, r.totalBlocks, r.freeBlocks,
                  r.fileCount, r.folderCount, r.attributes,
                  r.journaled() ? " journaled" : "",
                  (r.attributes & kVolUnmounted) ? " unmounted" : " NOT-unmounted",
                  (r.attributes & kVolInconsistent) ? " INCONSISTENT" : "",
                  r.lastMountedVersion);
    return buf;
}

} // namespace hfs
