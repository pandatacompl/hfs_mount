#pragma once
// HFS+ journal (TN1150 "Journal"; replay logic follows xnu vfs_journal.c replay_journal()).
//
//   assessVolume()       is the volume clean? (volume header bits + journal start/end)
//   planReplay()         walks the journal: block list headers, checksums, sequence numbers,
//                        coalesces the blocks into non-overlapping segments (last write wins)
//   writeReplayBackup()  saves the current content of everything applyReplay() will overwrite
//   applyReplay()        writes the segments home, then journal header (start = end), then
//                        sets kHFSVolumeUnmountedBit; flushes between the steps
//   restoreReplayBackup() undoes a replay from its backup file
//
// Nothing here writes unless applyReplay()/restoreReplayBackup() is called. A read-only
// "virtual replay" is applyReplay() onto a CowBlockDevice (cow_device.h).
//
// On-disk facts (checked on macOS volumes, docs/lab_images.md, docs/stage5.md):
//   - journal header and block lists are in the byte order of the Mac that wrote them
//     (little-endian on Intel/ARM); the journal info block is big-endian like all HFS+;
//   - block numbers (block_info.bnum) are in units of jhdr_size, relative to the volume start;
//   - header checksum covers the first 44 bytes, block list checksum the first 32 bytes
//     (header + binfo[0]), each with its checksum field zeroed; binfo[0] carries the
//     transaction sequence number;
//   - transactions past `end` can be valid (journal header written lazily): xnu replays them
//     when sequence numbers continue - so do we (ReplayOptions::extraTransactions).
#include <cstdint>
#include <string>
#include <vector>

#include "block_device.h"
#include "hfs_format.h"
#include "status.h"

namespace hfs {

// JournalInfoBlock.flags
enum : uint32_t {
    kJIJournalInFS          = 0x1,
    kJIJournalOnOtherDevice = 0x2,
    kJIJournalNeedInit      = 0x4,
};
// block_list_header.flags
enum : uint32_t {
    kBlhdrCheckChecksums = 0x1,
    kBlhdrFirstHeader    = 0x2,
};
constexpr uint32_t kJournalHeaderMagic = 0x4A4E4C78; // 'JNLx'
constexpr uint32_t kJournalEndianMagic = 0x12345678;
constexpr size_t   kJournalHeaderCksumSize = 44;
constexpr size_t   kBlhdrCksumSize = 32;

// xnu calc_checksum()
uint32_t journalChecksum(const void *data, size_t len);

struct JournalHeader
{
    bool     bigEndian = false;
    uint64_t start = 0, end = 0, size = 0;
    uint32_t blhdrSize = 0;
    uint32_t checksum = 0;
    uint32_t jhdrSize = 0;
    uint32_t sequence = 0;
    bool     checksumOk = false;
};

struct JournalInfo
{
    uint32_t infoBlock = 0;     // volume header journalInfoBlock (allocation block number)
    uint32_t flags = 0;         // JournalInfoBlock.flags
    uint64_t offset = 0;        // journal start, bytes from the volume start
    uint64_t size = 0;          // journal size (bytes) from the info block
    bool     haveHeader = false;
    JournalHeader hdr;

    bool external() const { return (flags & kJIJournalOnOtherDevice) != 0; }
    bool needInit() const { return (flags & kJIJournalNeedInit) != 0; }
    bool pending() const { return haveHeader && hdr.start != hdr.end; }
};

enum class JournalState {
    None,     // volume not journaled
    Empty,    // nothing to replay (start == end, or kJINeedInit)
    Pending,  // start != end: transactions not yet replayed
    External, // journal on another device: not supported (read-only only)
    Invalid,  // info block / journal header unreadable or inconsistent
};
const char *journalStateName(JournalState s);

struct VolumeHealth
{
    uint32_t     attributes = 0;
    bool         journaled = false;
    bool         unmounted = false;    // kHFSVolumeUnmountedBit
    bool         inconsistent = false; // kHFSVolumeInconsistentBit
    uint32_t     lastMountedVersion = 0;
    JournalState journal = JournalState::None;
    JournalInfo  info;
    std::string  problem; // why Invalid / External

    // May be mounted read-write: cleanly unmounted, not inconsistent, nothing to replay.
    bool clean() const
    {
        return unmounted && !inconsistent &&
               (journal == JournalState::None || journal == JournalState::Empty);
    }
    // pandata-hfsmount wrote it without the journal (stage 6) and did not unmount cleanly: the
    // journal knows nothing about those changes, only fsck can tell whether it is consistent.
    bool writtenUnjournaled() const
    {
        return !unmounted && lastMountedVersion == kHfsMountUnjournaled;
    }
    // Replay brings it to a clean state (unless inconsistent: that needs fsck_hfs).
    bool replayable() const
    {
        return journaled && !writtenUnjournaled() &&
               (journal == JournalState::Pending ||
                (journal == JournalState::Empty && !unmounted));
    }
    std::string describe() const; // one line, English
};

// Reads the volume header at volOffset+1024 and the journal; never writes.
Status assessVolume(BlockDevice &dev, uint64_t volOffset, VolumeHealth &out);
// Journal info block + journal header of a journaled volume.
Status readJournalInfo(BlockDevice &dev, uint64_t volOffset, const VolumeHeader &vh,
                       JournalInfo &out);

struct ReplayOptions
{
    // Replay valid transactions found past `end` (sequence numbers continue, all checksums
    // match) - what macOS does. Off: stop at `end`.
    bool extraTransactions = true;
    // A corrupt block list inside start..end: replay the complete transactions before it and
    // drop the rest (what macOS does). Off: refuse (Err::Corrupt) - the default, a damaged
    // journal deserves a human look first.
    bool allowTruncate = false;
};

struct JournalBlockList
{
    uint64_t offset = 0;    // journal-relative position of the block list header
    uint32_t sequence = 0;
    uint32_t flags = 0;
    uint32_t blocks = 0;    // block_info entries (without binfo[0])
    uint32_t killed = 0;    // entries with bnum == -1
    uint32_t bytesUsed = 0;
    bool     extra = false; // past the journal header's `end`
};

struct ReplaySegment
{
    uint64_t target = 0; // bytes from the volume start
    uint32_t length = 0;
    uint64_t source = 0; // journal-relative position of the data (may wrap)
};

struct ReplayPlan
{
    uint64_t    volOffset = 0;
    uint64_t    volumeBytes = 0;
    JournalInfo info;
    std::vector<JournalBlockList> lists;
    std::vector<ReplaySegment>    segments; // sorted by target, non-overlapping
    uint64_t    newStart = 0;    // journal start == end after replay
    uint32_t    newSequence = 0; // journal header sequence_num after replay
    size_t      transactions = 0;
    size_t      extraLists = 0;
    size_t      blocks = 0, killedBlocks = 0;
    bool        truncated = false;     // allowTruncate dropped a damaged tail
    uint64_t    droppedBytes = 0;
    std::string stopReason;            // why the walk past `end` / the truncation stopped
    std::vector<std::string> notes;

    uint64_t bytes() const;
    bool     empty() const { return segments.empty(); }
};

// Reads only. Requires a journaled volume with a valid in-volume journal; an empty journal
// gives an empty plan.
Status planReplay(BlockDevice &dev, uint64_t volOffset, const ReplayOptions &opt,
                  ReplayPlan &out);

// How many segments / bytes differ from what is on disk now (0 = replay changes nothing).
Status diffReplay(BlockDevice &dev, const ReplayPlan &plan, uint64_t &segmentsDiffer,
                  uint64_t &bytesDiffer);

struct ReplayStats
{
    uint64_t segmentsWritten = 0; // segments whose home content differed
    uint64_t bytesWritten = 0;
    bool     headerWritten = false;
    bool     markedClean = false;
};

// markUnmounted: set kHFSVolumeUnmountedBit afterwards (the volume is consistent as of the
// journal; kHFSVolumeInconsistentBit is left alone - only fsck clears it).
// Idempotent: interrupted replays can be run again.
Status applyReplay(BlockDevice &dev, const ReplayPlan &plan, bool markUnmounted,
                   ReplayStats *stats = nullptr);

// Ranges (device byte offsets) applyReplay() may write: segments, journal header block,
// volume header sector.
struct ByteRange
{
    uint64_t offset = 0;
    uint64_t length = 0;
};
std::vector<ByteRange> replayWriteRanges(const ReplayPlan &plan);

// Backup file: magic, volume offset, device size, range table with CRC-32 per range, data,
// trailer CRC. Refuses to overwrite an existing file; flushed to disk before returning.
Status writeReplayBackup(BlockDevice &dev, const ReplayPlan &plan, const std::wstring &path);
// The same file format for any set of ranges (repair, stage 12): sorted, non-overlapping
// device byte ranges. restoreReplayBackup() undoes it.
Status writeRangesBackup(BlockDevice &dev, uint64_t volOffset, const std::vector<ByteRange> &ranges,
                         const std::wstring &path);

struct BackupInfo
{
    uint64_t volOffset = 0;
    uint64_t deviceSize = 0;
    uint64_t bytes = 0;
    std::vector<ByteRange> ranges;
};
// Verifies the whole file (all CRCs) without touching any device.
Status readReplayBackup(const std::wstring &path, BackupInfo &out);
// Verifies, then writes every saved range back. The device must have the same size as when
// the backup was taken unless ignoreSizeMismatch.
Status restoreReplayBackup(BlockDevice &dev, const std::wstring &path,
                           bool ignoreSizeMismatch = false, BackupInfo *info = nullptr);

struct VolumeOptions;

// Virtual replay of `plan` (onto a copy-on-write layer, nothing is written) and a check of the
// result: the volume must open and its B-trees verify.
enum class ReplayVerdict
{
    Sound,         // the replayed volume checks out
    AlreadyBroken, // it does not, but the B-trees were just as broken before the replay:
                   // the journal does not cause it and cannot repair it (repair must follow)
    Breaks,        // the volume was sound before, the replay would break it
    Failed,        // the replay did not apply, or a read error
};
struct ReplayCheck
{
    ReplayVerdict verdict = ReplayVerdict::Failed;
    Status        after;  // the replayed volume (ok = verdict Sound)
    Status        before; // the volume as on disk (only set unless Sound)
    VolumeHealth  health; // of the replayed volume, when Sound
};
ReplayCheck checkReplay(BlockDevice &dev, uint64_t volOffset, const ReplayPlan &plan,
                        const VolumeOptions &opt);

} // namespace hfs
