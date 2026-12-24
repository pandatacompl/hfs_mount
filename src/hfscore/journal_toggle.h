#pragma once
// Turning the journal of an existing volume on and off (owner request 2026-12-15), like macOS
// `diskutil enableJournal / disableJournal` (xnu hfs_vfsops.c HFS_ENABLE_JOURNALING /
// HFS_DISABLE_JOURNALING, hfs.util). Only clean volumes (cleanly unmounted, not inconsistent).
//
// disableJournal: the journal must be empty (a pending one is replayed first; an invalid or
//   external one is refused). Clears kHFSVolumeJournaledBit and stamps lastMountedVersion
//   '10.0' in the volume header copies. journalInfoBlock and the files ".journal" /
//   ".journal_info_block" stay (as after the kernel call HFS_DISABLE_JOURNALING; macOS
//   `diskutil disableJournal` additionally deletes the files): enableJournal uses them again.
//   Their space (up to 512 MiB) stays allocated until the journal is enabled again or the
//   volume is handled on a Mac; pandata-hfsmount rm / mv refuse these names and repair leaves them.
//
// enableJournal: the journal files of an earlier journal are used again if they are intact
//   (one extent each, type 'jrnl'); otherwise they are created like newfs does, in one
//   contiguous run of free space (VolumeWriter::createJournalFiles, an unjournaled
//   transaction). Then: journal zeroed, info block written (kJIJournalNeedInit), volume header
//   copies get kHFSVolumeJournaledBit + journalInfoBlock (alternate copies first, the primary
//   one last), and the journal is initialized empty (JournalWriter, as on a first mount).
//   A cut during step 1 (creating the files: an ordinary unjournaled VolumeWriter commit, which
//   stamps the volume as mounted until its close()) can leave the volume dirty: `pandata-hfsmount
//   repair` brings it back. A cut after step 1 leaves a clean volume: unjournaled (with the
//   journal files, which the next enableJournal uses) or journaled with a never-initialized
//   journal (what newfs leaves; every implementation initializes it at mount).
//   Journal files found on the volume are checked first, also on a dry run (types, one extent
//   each, allocated in the bitmap, inside the data area, not overlapping each other); the CLI
//   also runs the consistency check before every enable, which catches overlaps with other files.
//
// Nothing is written with dryRun: the checks run and the result says what would be done.
#include <cstdint>
#include <string>

#include "block_device.h"
#include "status.h"
#include "volume.h"

namespace hfs {

struct JournalToggleOptions
{
    VolumeOptions volume;     // areaSize: partition size (header copy at the partition end)
    uint64_t journalSize = 0; // enable: bytes; 0 = newfs default (or the existing file's size)
    bool     dryRun = false;
};

struct JournalToggleResult
{
    bool     already = false;  // the volume already was in the requested state: nothing done
    bool     changed = false;  // the state was changed (false on a dry run)
    bool     reused = false;   // enable: existing journal files used
    bool     created = false;  // enable: journal files created (or would be, on a dry run)
    uint32_t infoBlock = 0;    // allocation block of the journal info block
    uint64_t journalOffset = 0; // bytes from the volume start
    uint64_t journalBytes = 0;
    std::string describe() const; // one line, English
};

Status enableJournal(BlockDevice &dev, uint64_t volOffset, const JournalToggleOptions &opt,
                     JournalToggleResult &out);
Status disableJournal(BlockDevice &dev, uint64_t volOffset, const JournalToggleOptions &opt,
                      JournalToggleResult &out);

} // namespace hfs
