#pragma once
// Metadata transaction buffer for the write path (stages 6-7).
//
// Every metadata change of one file system operation (B-tree nodes, allocation bitmap, volume
// header) is written to this device and lands in memory: 4 KiB pages over the inner device,
// with a dirty mask per 512-byte sector. Two layers:
//
//   operation  the changes of the operation in progress; discard() drops them (a failed
//              operation leaves no trace), commit() ends the operation;
//   group      (journaled volumes, setGrouping(true)) operations committed but not yet
//              written to the journal. commit() moves the operation's pages here; the
//              VolumeWriter later writes the group as one journal transaction
//              (groupBlocks()), then home (writeGroupHome()), then clearGroup().
//
// Without grouping (stage 6, unjournaled volumes) commit() writes the operation's dirty
// sectors home directly.
//
// Reads see operation, then group, then the inner device. direct() is a second view for file
// data: writes go straight to the inner device (data is never journaled, like on macOS) and
// also patch every buffered page they overlap (without marking it dirty), so reads through
// either view always see the newest bytes.
//
// Not thread-safe: the owner (VolumeWriter) serializes all access.
#include <map>
#include <memory>
#include <set>
#include <vector>

#include "block_device.h"

namespace hfs {

class TxnDevice : public BlockDevice
{
public:
    explicit TxnDevice(BlockDevice &inner);

    uint64_t size() const override { return m_inner.size(); }
    uint32_t sectorSize() const override { return m_inner.sectorSize(); }
    bool     readOnly() const override { return m_inner.readOnly(); }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    bool     writeAt(uint64_t offset, const void *buf, size_t len) override; // buffered
    bool     flush() override { return m_inner.flush(); }
    uint32_t lastError() const override { return m_lastError; }

    // Grouping off: writes the operation's dirty sectors home: first the fresh ones (new
    // nodes, markFresh), then the rest, each ascending (see writeDirty); on failure the pages
    // stay buffered and the inner device may hold part of them.
    // Grouping on: moves the operation into the group (never fails).
    bool   commit(uint64_t *bytesWritten = nullptr);
    void   discard()
    {
        m_op.clear();
        endOp(false);
    }
    // [offset, offset+len) is a new B-tree node that nothing on the device points at yet:
    // written before everything else of the operation / group (stage 14). Not if it was
    // freed earlier in the operation or group: the device still points at it.
    void   markFresh(uint64_t offset, uint64_t len);
    // [offset, offset+len) is a B-tree node freed by the operation.
    void   markFreed(uint64_t offset, uint64_t len);
    size_t pendingPages() const { return m_op.size(); }

    void   setGrouping(bool on) { m_grouping = on; }
    // Device flush between the two passes of a home write (unjournaled disks).
    void   setBarrier(bool on) { m_barrier = on; }
    bool   grouping() const { return m_grouping; }
    size_t groupPages() const { return m_group.size(); }
    bool   groupEmpty() const { return m_group.empty(); }

    struct Block
    {
        uint64_t offset = 0;         // device byte offset
        std::vector<uint8_t> data;
    };
    // The group's dirty sectors inside [base, limit) as blocks: runs rounded out to `unit`
    // bytes (aligned relative to `base`, clamped to limit), at most maxBlock bytes each (a
    // multiple of unit), content as the group sees it (inner device + group, not the
    // operation in progress). Ascending, non-overlapping. Dirty sectors outside the window
    // are not returned (writeGroupHome() writes them).
    bool groupBlocks(uint64_t base, uint64_t limit, uint32_t unit, uint32_t maxBlock,
                     std::vector<Block> &out);
    // Bytes and number of the blocks groupBlocks() would return; withOp: as if the operation
    // in progress were already in the group.
    void journalEstimate(uint64_t base, uint64_t limit, uint32_t unit, uint32_t maxBlock,
                         bool withOp, uint64_t &bytes, uint64_t &blocks) const;
    // Writes the group's dirty sectors home. Pages stay in the group until clearGroup().
    bool writeGroupHome(uint64_t *bytesWritten = nullptr);
    void clearGroup();
    // Dirty bytes in the group (sectors).
    uint64_t groupDirtyBytes() const;

    // File data view: write-through (see above).
    BlockDevice &direct() { return m_direct; }

    static constexpr uint64_t kPage = 4096;
    static constexpr uint32_t kSector = 512;

private:
    struct Page
    {
        std::unique_ptr<uint8_t[]> data;
        uint8_t dirty = 0; // bit i = sector i of the page
    };
    using Pages = std::map<uint64_t, Page>; // page index -> page

    class Direct : public BlockDevice
    {
    public:
        explicit Direct(TxnDevice &t) : m_t(t) {}
        uint64_t size() const override { return m_t.size(); }
        uint32_t sectorSize() const override { return m_t.sectorSize(); }
        bool     readOnly() const override { return m_t.readOnly(); }
        bool     readAt(uint64_t o, void *b, size_t l) override { return m_t.readAt(o, b, l); }
        bool     writeAt(uint64_t o, const void *b, size_t l) override { return m_t.writeThrough(o, b, l); }
        bool     flush() override { return m_t.flush(); }
        uint32_t lastError() const override { return m_t.lastError(); }

    private:
        TxnDevice &m_t;
    };

    bool writeThrough(uint64_t offset, const void *buf, size_t len);
    bool inRange(uint64_t offset, size_t len);
    // Reads through `layers` (first wins), the rest from the inner device.
    bool readLayers(uint64_t offset, uint8_t *out, size_t len, const Pages *const *layers, int n);
    bool writeDirty(const Pages &pages, uint64_t *bytesWritten);
    // Dirty sectors in [base, limit), rounded out to units, merged, ascending.
    void dirtyRanges(uint64_t base, uint64_t limit, uint32_t unit, bool withOp,
                     std::vector<std::pair<uint64_t, uint64_t>> &ranges) const;

    BlockDevice &m_inner;
    Direct       m_direct;
    Pages        m_op, m_group;
    // sector numbers: new nodes (markFresh) and freed nodes (markFreed), of the operation in
    // progress and of the group
    std::set<uint64_t> m_freshOp, m_freshGroup, m_freedOp, m_freedGroup;
    bool isFresh(uint64_t sector) const;
    void endOp(bool keep); // operation committed into the group (keep) or written / dropped
    bool         m_grouping = false;
    bool         m_barrier = false;
    uint32_t     m_lastError = 0;
};

} // namespace hfs
