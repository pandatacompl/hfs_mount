#pragma once
// Changing the type of an existing partition to Apple HFS (stage 8a, "pandata-hfsmount format
// --set-type"). macOS mounts an HFS+ volume only from a partition typed HFS: GPT
// 48465300-0000-11AA-AA11-00306543ECAC, MBR 0xAF. Nothing else of the table is touched:
// partitions are never created, moved or resized (that is done with Windows tools).
//
// Plan first (nothing written), then apply: the caller gets write access to the ranges
// (DiskDevice::prepareWrite) in between and shows what will change.
#include <cstdint>
#include <string>
#include <vector>

#include "block_device.h"
#include "partition.h"
#include "status.h"

namespace hfs {

struct TableWrite
{
    uint64_t offset = 0;        // device bytes, sector aligned
    std::vector<uint8_t> data;  // whole sectors
    std::string what;           // "backup GPT entry array", ...
};

// Partition `index` as readPartitionTable() numbers it. GPT: the entry in both copies of the
// table (entry array CRC and header CRC recomputed; both copies must be intact), plus a hybrid
// MBR entry for the same partition. MBR: the primary entry or the logical one in its EBR.
// APM: Unsupported. Already of an HFS type: success with no writes.
Status planSetHfsType(BlockDevice &dev, int index, std::vector<TableWrite> &out);
// The same with any type (GPT type GUID for GPT tables, mbrType for MBR ones); tests, and
// undoing --set-type.
Status planSetPartitionType(BlockDevice &dev, int index, const Guid &gptType, uint8_t mbrType,
                            std::vector<TableWrite> &out);

// Writes the plan in order (GPT: backup copy first, primary last), flushes.
Status applyTableWrites(BlockDevice &dev, const std::vector<TableWrite> &writes);

} // namespace hfs
