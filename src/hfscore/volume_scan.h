#pragma once
// Finds HFS+/HFSX volumes on a block device: through the partition table (GPT/MBR/APM), on
// an unpartitioned device, inside HFS wrappers, and - when the table is missing or yields
// nothing - at the offsets where macOS/Windows/Linux tools usually place the first partition.
#include <string>
#include <vector>

#include "block_device.h"
#include "hfs_probe.h"
#include "partition.h"

namespace hfs {

struct FoundVolume
{
    ProbeResult probe;              // probe.volumeOffset = absolute offset on the device
    bool        hasPartition = false;
    Partition   partition;          // valid if hasPartition
    bool        heuristic = false;  // found at a guessed offset (no / damaged partition table)
    std::vector<std::string> notes; // e.g. "volume larger than partition"

    uint64_t volumeSize() const { return uint64_t(probe.totalBlocks) * probe.blockSize; }
};

struct ScanResult
{
    PartitionTable table;
    std::vector<FoundVolume> volumes;
    std::vector<std::string> notes; // partitions typed HFS but without a volume header, ...
};

ScanResult scanDevice(BlockDevice &dev);

// Multi-line human readable report (CLI, log).
std::string describe(const ScanResult &r);

} // namespace hfs
