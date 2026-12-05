#pragma once
// Minimal HFS+/HFSX volume header probe (TN1150). Used in stage 0 to validate golden images;
// full volume header parsing lands in stage 2.
#include <cstdint>
#include <string>

#include "block_device.h"

namespace hfs {

enum class VolumeKind { None, HfsPlus, Hfsx };

// kHFSVolume*Bit from TN1150 / xnu hfs_format.h
enum VolumeAttr : uint32_t {
    kVolHardwareLock    = 1u << 7,
    kVolUnmounted       = 1u << 8,
    kVolSparedBlocks    = 1u << 9,
    kVolNoCacheRequired = 1u << 10,
    kVolInconsistent    = 1u << 11,
    kVolCNIDsReused     = 1u << 12,
    kVolJournaled       = 1u << 13,
    kVolSoftwareLock    = 1u << 15,
};

struct ProbeResult
{
    VolumeKind kind = VolumeKind::None;
    bool       inHfsWrapper = false;   // HFS+ embedded in classic HFS ('BD') wrapper
    uint64_t   volumeOffset = 0;       // byte offset of the HFS+ volume start on the device
    uint16_t   version = 0;
    uint32_t   attributes = 0;
    char       lastMountedVersion[5] = {}; // '10.0', 'HFSJ', 'fsck', 'H+Lx', ...
    uint32_t   journalInfoBlock = 0;
    uint32_t   blockSize = 0;
    uint32_t   totalBlocks = 0;
    uint32_t   freeBlocks = 0;
    uint32_t   fileCount = 0;
    uint32_t   folderCount = 0;

    bool journaled() const { return (attributes & kVolJournaled) != 0; }
    // "Clean" in the volume-header sense only; the journal is checked by assessVolume()
    // (journal.h).
    bool cleanlyUnmounted() const
    {
        return (attributes & kVolUnmounted) && !(attributes & kVolInconsistent);
    }
};

// Probe for an HFS+/HFSX volume starting at `offset` (partition start). Handles HFS wrapper.
ProbeResult probeVolume(BlockDevice &dev, uint64_t offset = 0);

const char *kindName(VolumeKind k);
std::string describe(const ProbeResult &r);

} // namespace hfs
