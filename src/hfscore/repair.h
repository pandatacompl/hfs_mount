#pragma once
// Repairing a "dirty" HFS+/HFSX volume without a Mac (stage 12, the job of fsck_hfs -y / -r).
//
// Model (ROADMAP, stage 12):
//   - planRepair() never writes the device. It reads the volume, decides the fixes and applies
//     them to a CowBlockDevice (writes land in memory), then checks the result with
//     checkConsistency() and assessVolume(). The plan is the list of fixes plus the device
//     ranges whose content differs between the device and the repaired image.
//   - A fix is always one of a closed list (RepairAction::code). Anything else stops the plan
//     (`refusals`): the volume stays as it is.
//   - File data is never written. Metadata changes only: volume headers, allocation bitmap,
//     B-tree nodes, journal header/info block. A file whose extents collide with another one,
//     or point outside the volume, is truncated at the first bad block (it loses the blocks it
//     cannot own, nothing is copied) and listed in `damagedFiles`.
//   - If the repaired image does not check clean, nothing may be written (owner decision 2,
//     proposal adopted 2026-11-27): `refusals` says why.
//   - applyRepair() writes the ranges: everything except the volume header sectors first,
//     flush, then the alternate header, flush, the primary header last, flush. Before that the
//     primary header is marked "not unmounted" (flushed), so a power cut anywhere in between
//     leaves a volume every checker treats as dirty; running the repair again finishes it, the
//     backup (writeRangesBackup, journal.h) undoes it byte for byte.
//
// Fix levels:
//   1 (12c) counters, bitmap, flags, link counts, threads, header bits, journal re-init,
//     open-unlinked leftovers, unused B-tree nodes not erased
//   2 (12d) structure: B-tree rebuilt from its leaf records, orphans to lost+found, records
//     without owner removed, forks truncated, names replaced
//
// Not handled (refused with the reason): unreadable media (any read error: image it first),
// a journal with unreplayed transactions (replay it first), external journals, an unreadable
// B-tree header node or volume header, duplicate CNIDs, catalog records of unknown type,
// conflicting copies of a record, HFS wrappers. Directory hard links are only checked.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "block_device.h"
#include "cow_device.h"
#include "journal.h"
#include "status.h"
#include "volume_check.h"

namespace hfs {

struct RepairOptions
{
    // Size of the partition/device area holding the volume (0 = up to the device end), for
    // the alternate volume header (VolumeOptions::areaSize).
    uint64_t areaSize = 0;
    // Allow level 2 fixes (structure). Off: a volume that needs them is refused.
    bool structural = true;
    // Mac time used for dates written by the repair (tests); 0 = now.
    uint32_t now = 0;
    // Owner of a lost+found folder the repair creates (VolumeWriter's default for new files).
    uint32_t ownerID = 501;
    uint32_t groupID = 80;
};

struct RepairAction
{
    int         level = 1;   // 1 / 2, see above
    std::string code;        // stable identifier, e.g. "valence", "bitmap", "rebuild-catalog"
    std::string text;        // human-readable, English
};

struct RepairPlan
{
    uint64_t volOffset = 0;
    VolumeHealth healthBefore;
    // The read-only check before the repair (what `pandata-hfsmount check` reports). checkError: it
    // could not run at all (e.g. a B-tree the Volume cannot open).
    ConsistencyReport before;
    std::string checkError;

    std::vector<RepairAction> actions;
    std::vector<std::string>  damagedFiles; // files whose content or name changed, one line each
    std::vector<std::string>  refusals;     // non-empty: the volume cannot be repaired here

    // Device byte ranges to write (sorted, merged), their current CRC-32 (the device must still
    // hold this when applying) and the total.
    std::vector<ByteRange> ranges;
    std::vector<uint32_t>  rangeCrc;
    uint64_t bytes = 0;

    // After the repair, on the in-memory image.
    ConsistencyReport after;
    VolumeHealth healthAfter;
    bool afterChecked = false;

    // The repaired image (inner = the device given to planRepair). Kept for applyRepair().
    std::unique_ptr<CowBlockDevice> image;

    bool possible() const { return refusals.empty(); }
    // Nothing to do: the volume is clean and checks clean.
    bool nothingToDo() const { return refusals.empty() && actions.empty(); }
    int  level() const;
};

// Never writes `dev`. Err only if the device cannot be read at all; problems with the volume
// itself are in plan.refusals.
Status planRepair(BlockDevice &dev, uint64_t volOffset, const RepairOptions &opt, RepairPlan &out);

// Multi-line report of a plan (CLI dry run, GUI).
std::string describe(const RepairPlan &p, bool verbose = false);

// Backup of every range applyRepair() writes (journal.h format, undone by
// restoreReplayBackup()). Refuses an existing file; flushed before returning.
Status writeRepairBackup(BlockDevice &dev, const RepairPlan &plan, const std::wstring &path);

struct RepairStats
{
    uint64_t rangesWritten = 0;
    uint64_t bytesWritten = 0;
};

// Writes the plan (see the order above). The device must hold exactly what the plan was made
// from (CRC per range), else Invalid and nothing is written. progress(done, total) in bytes.
Status applyRepair(BlockDevice &dev, const RepairPlan &plan, RepairStats *stats = nullptr,
                   const std::function<void(uint64_t, uint64_t)> &progress = nullptr);

} // namespace hfs
