#pragma once
// Creating an empty HFS+ / HFSX volume (stage 8a, owner request 2026-11-25): what newfs_hfs
// (macOS) / mkfs.hfsplus (hfsprogs, the same code) write, on an existing partition or in an
// image file. Partition tables are never created here (partition_edit.h only retypes one).
//
// Layout and sizes follow newfs_hfs, checked against mkfs.hfsplus and a volume formatted by
// macOS Disk Utility (docs/stage8a.md):
//   boot blocks + volume header | allocation bitmap | journal info block | journal |
//   extents B-tree | attributes B-tree | (gap: 10 attribute clumps, room for growth) |
//   catalog B-tree | ... free ... | alternate volume header
//   - B-tree node sizes: catalog 4 KiB (< 1 GiB) or 8 KiB, extents 4 KiB, attributes 8 KiB;
//   - B-tree file sizes = newfs clump sizes: 0.8% of the volume below 1 GiB, else the newfs
//     table by volume size (catalog 4 MiB at 1 GiB ... 294 MiB at 1 TiB);
//   - journal: 512 KiB below 128 MiB, else 8 MiB per started 100 GiB (at most 512 MiB);
//   - catalog: root folder + its thread; journaled: ".journal" and ".journal_info_block"
//     (invisible, name-locked, type 'jrnl'/'hfs+', like newfs);
//   - every unused B-tree node is zeroed (kHFSUnusedNodeFixMask is set, as newfs does), and
//     so is the journal (no stale transactions from an earlier volume can be replayed);
//   - the journal is initialized empty (newfs leaves kJINeedInit for the first mount).
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "block_device.h"
#include "status.h"

namespace hfs {

struct FormatOptions
{
    std::u16string name = u"Untitled"; // volume name (stored as Apple NFD), 1..255 units
    bool     caseSensitive = false;    // HFSX with binary compare (newfs_hfs -s); else HFS+
    bool     journaled = true;
    uint32_t blockSize = 0;            // 0 = 4096, or larger if the volume needs > 2^32 blocks
    uint64_t journalSize = 0;          // bytes; 0 = newfs default
    // Root folder owner and permissions (newfs_hfs -U -G -M); default = VolumeWriter's owner
    // of new files (501:80, stage 8a).
    uint32_t ownerID = 501;
    uint32_t groupID = 80;
    uint16_t rootMode = 0755;
    // Tests: fixed time / time zone / UUID. createTime: Mac time (GMT), 0 = now. The volume
    // header createDate is local time: tzOffsetSec (seconds east of GMT), kLocalTz = this PC's.
    uint32_t createTime = 0;
    static constexpr int32_t kLocalTz = INT32_MIN;
    int32_t  tzOffsetSec = kLocalTz;
    uint64_t volumeUuid = 0;           // Finder info words 6-7; 0 = random
};

struct FormatPlan
{
    struct Area
    {
        uint32_t start = 0;     // allocation block
        uint32_t blocks = 0;
        uint64_t bytes = 0;     // logical size
        uint32_t nodeSize = 0;  // B-trees
        uint32_t nodes = 0;
    };
    uint64_t areaBytes = 0;     // partition / image area being formatted
    uint32_t sectorSize = 512;
    uint32_t blockSize = 0;
    uint32_t totalBlocks = 0;
    uint32_t headBlocks = 0;    // boot blocks + volume header
    uint32_t tailBlocks = 0;    // alternate volume header (+ the 512 bytes after it)
    Area     bitmap, jib, journal, extents, attributes, catalog;
    uint32_t catalogGap = 0;    // blocks left free before the catalog
    uint32_t freeBlocks = 0;
    uint32_t nextAllocation = 0;
    bool     hfsx = false;
    bool     journaled = false;
    std::u16string name;        // as stored (NFD)

    uint64_t volumeBytes() const { return uint64_t(totalBlocks) * blockSize; }
    // Bytes formatVolume() writes (zeroed metadata areas included).
    uint64_t writeBytes() const;
};

// Sizes and layout for an area of `bytes` on a device with `sectorSize` logical sectors.
// Invalid options / too small an area -> Invalid / NoSpace / Unsupported with the reason.
Status planFormat(uint64_t bytes, uint32_t sectorSize, const FormatOptions &opt, FormatPlan &out);

// newfs_hfs default journal size for a volume of `bytes` (512 KiB below 128 MiB, else 8 MiB
// per started 100 GiB, at most 512 MiB).
uint64_t defaultJournalSize(uint64_t bytes);
// Journal size limits (512 KiB .. 1 GiB, at least 64 journal blocks): Invalid with the reason.
Status checkJournalSize(uint64_t bytes, uint32_t sectorSize);
// Catalog file record of ".journal" / ".journal_info_block" as newfs writes it: invisible,
// name-locked, type 'jrnl' creator 'hfs+', mode S_IFREG only, owner 0, one data extent.
std::vector<uint8_t> journalFileRecord(uint32_t cnid, uint32_t now, uint32_t startBlock,
                                       uint32_t blocks, uint64_t bytes);

// Multi-line report of a plan (CLI dry run, GUI).
std::string describe(const FormatPlan &p);

// Writes a new empty volume into [offset, offset + bytes) of dev. Destroys whatever was there
// (only the metadata areas are written; the rest of the old content stays as free space).
// Order: the old volume header is invalidated first, the new one is written last, so an
// interrupted format leaves no volume (not a broken one). The device must be writable (a
// DiskDevice after prepareWrite over the whole range). progress(done, total) in bytes.
Status formatVolume(BlockDevice &dev, uint64_t offset, uint64_t bytes, const FormatOptions &opt,
                    FormatPlan *plan = nullptr,
                    const std::function<void(uint64_t, uint64_t)> &progress = nullptr);

} // namespace hfs
