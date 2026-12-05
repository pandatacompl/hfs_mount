#pragma once
// Allocation file (volume bitmap, TN1150 "Allocation File"): one bit per allocation block,
// most significant bit first, 1 = in use. Loaded into memory once (totalBlocks / 8 bytes:
// 64 MiB for a 2 TiB volume of 4 KiB blocks); changed bytes are written back by flush().
//
// Allocation policy (close to xnu BlockAllocate):
//   1. continue right after the fork's last extent (`hint`) as far as it is free;
//   2. the rest as one contiguous run, first fit from the roving pointer (nextAllocation);
//   3. if no run is long enough: the free runs in address order (fragmented file).
// Not thread-safe: VolumeWriter serializes.
#include <cstdint>
#include <set>
#include <vector>

#include "fork.h"
#include "hfs_format.h"
#include "status.h"

namespace hfs {

class Allocator
{
public:
    // Reads the bitmap through `allocFile` (the allocation file's fork).
    Status load(const Fork &allocFile, uint32_t totalBlocks, uint32_t nextAllocation);

    uint32_t totalBlocks() const { return m_total; }
    uint32_t freeBlocks() const { return m_free; }
    uint32_t nextAllocation() const { return m_next; }
    bool     inUse(uint32_t block) const;

    // Appends the extents of `count` new blocks to `out` (merging with each other when
    // adjacent). NoSpace (and nothing allocated) if fewer than `count` blocks are free.
    // contiguous: only a single run of `count` blocks is acceptable.
    Status allocate(uint32_t count, uint32_t hint, std::vector<ExtentDescriptor> &out,
                    bool contiguous = false);
    // Marks a range free. Corrupt if any block of it is already free.
    Status release(const ExtentDescriptor &e);
    // Marks a range used (tests, repairs). Corrupt if any block is already used.
    Status reserve(const ExtentDescriptor &e);

    bool   dirty() const { return !m_dirty.empty(); }
    // Writes the changed parts of the bitmap (512-byte granules) through `allocFile`.
    Status flush(const Fork &allocFile);
    // Free blocks counted again from the bitmap (consistency checks).
    uint32_t countFree() const;

    // ---- held blocks (journaled writing, stage 7)
    // Blocks freed since the last journal commit are "held": free in the bitmap (and in
    // freeBlocks), but not handed out by allocate() until the commit that frees them is
    // durable. File data is written directly, so a reused block could otherwise receive new
    // data while a crash still gives it back to its old file.
    // Held blocks are tracked in two sets: the operation in progress and the committed
    // operations of the pending journal group. load() forgets both.
    void     setHolding(bool on) { m_holding = on; }
    uint32_t heldBlocks() const { return m_heldCount; }
    // The operation succeeded: its held blocks join the group's.
    void     commitHeld();
    std::vector<ExtentDescriptor> groupHeld() const { return m_groupHeld; }
    // After load() (a failed operation is reloaded): hold the group's blocks again.
    void     restoreHeld(const std::vector<ExtentDescriptor> &group);
    // The group is durable in the journal: its blocks may be reused (the operation's stay held).
    void     releaseGroupHeld();

private:
    bool     held(uint32_t block) const;
    bool     taken(uint32_t block) const { return inUse(block) || held(block); }
    uint8_t  takenByte(uint32_t i) const { return m_hold.empty() ? m_bits[i] : uint8_t(m_bits[i] | m_hold[i]); }
    // 64 blocks from byte i (i + 8 <= bitmap size) as one word, bit order irrelevant.
    uint64_t takenWord(uint32_t i) const;
    void     setHold(const ExtentDescriptor &e, bool on);
    void     set(uint32_t start, uint32_t count, bool used);
    uint32_t freeRunAt(uint32_t start, uint32_t max) const; // free blocks from start (<= max)
    // first block >= from that is free (m_total if none)
    uint32_t nextFree(uint32_t from) const;
    // first block >= from that is used or held, or limit if none before it (capped at m_total)
    uint32_t nextUsed(uint32_t from, uint32_t limit = 0xFFFFFFFFu) const;

    static constexpr uint32_t kGranule = 512;
    std::vector<uint8_t> m_bits;
    uint32_t m_total = 0;
    uint32_t m_free = 0;
    uint32_t m_next = 0;
    std::set<uint32_t> m_dirty; // granule indexes
    bool     m_holding = false;
    std::vector<uint8_t> m_hold; // held bits (same layout as m_bits), empty if none ever
    uint32_t m_heldCount = 0;
    // Step 2 found no allocatable run this long (stage 13): later requests of at least this
    // many blocks skip the search, which otherwise reads the whole bitmap each time (64 MiB
    // on a 2 TiB volume) while a fragmented file grows. Forgotten whenever blocks become
    // allocatable (freed or no longer held); allocating only shortens runs.
    static constexpr uint32_t kNoRunUnknown = 0xFFFFFFFFu;
    uint32_t m_noRun = kNoRunUnknown;
    std::vector<ExtentDescriptor> m_opHeld, m_groupHeld;
};

} // namespace hfs
