#pragma once
// Write access to an HFS+/HFSX volume (stage 6: without journal; stage 7: journaled; stage 8:
// file hard links, extended attributes, resource forks, Finder info, open-unlinked files).
//
// Model:
//   - every operation is one metadata transaction: B-tree nodes, bitmap and volume header go
//     to a TxnDevice; a failed operation (name exists, disk full, corrupt node...) is
//     discarded, leaves the device untouched and the in-memory state is reloaded from it;
//   - unjournaled volume: a successful operation is written home at once;
//   - journaled volume (stage 7): successful operations collect in a group; the group is
//     written as ONE journal transaction, then home, then checkpointed (journal_write.h)
//     when it gets large, on flush() / sync() (the mount layer calls sync() periodically)
//     and on close(). A crash loses at most the operations since the last journal commit;
//     after replay (ours or macOS's) the volume is consistent and as of that commit;
//   - file data is written directly (never journaled, like on macOS), before the metadata
//     that makes it reachable. Blocks freed since the last journal commit are not reused
//     until that commit is durable (Allocator "held" blocks);
//   - a write error while committing switches the writer to read-only (failed()) and marks
//     the volume inconsistent if that is still possible: fsck is then required.
//
// Mount state: open() requires a clean volume (journal.h assessVolume), clears
// kHFSVolumeUnmountedBit before the first change; close() sets the bit again. A crash in
// between leaves a volume that every checker (ours, fsck_hfs, macOS) treats as dirty.
//   - journaled: lastMountedVersion = 'HFSJ' (what macOS writes; anything else makes macOS
//     discard the journal instead of replaying it). The mount change is committed to the
//     journal at once, so a crashed volume is "replay the journal", like after macOS.
//   - not journaled (or Options::useJournal off): lastMountedVersion = kHfsMountUnjournaled;
//     a crashed volume needs fsck. On a journaled volume the journal is then left empty and
//     untouched; the 'HWN0' stamp makes macOS reset it on the next mount.
//
// Names are catalog names (UTF-16, any normalization: stored as Apple NFD; ':' in POSIX is
// '/' here). The mount layer maps Windows names (winnames.h) before calling.
//
// File sizes grow lazily like on NTFS/xnu: setSize() beyond the written data does not write
// zeros; reads past the "valid data length" return zeros, writes fill the gap, closeFile()
// zero-fills the rest. Allocation beyond the size (preallocation) is trimmed by closeFile().
//
// Not thread-safe: the caller serializes (the mount layer uses a reader/writer lock; read()
// and const reads of volume() may run in parallel with each other, never with a write).
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "allocator.h"
#include "journal_write.h"
#include "txn_device.h"
#include "volume.h"

namespace hfs {

struct WriteStats
{
    uint64_t transactions = 0;  // operations committed
    uint64_t metadataBytes = 0; // metadata written home
    uint64_t dataBytes = 0;     // file data incl. zero fill
    uint64_t journalCommits = 0; // journal transactions (groups of operations)
    uint64_t journalBytes = 0;   // bytes written to the journal (block lists + data)
    uint64_t heldRetries = 0;    // allocations that had to wait for a journal commit
};

class VolumeWriter
{
public:
    static constexpr uint32_t kDefaultOwnerID = 501;
    static constexpr uint32_t kDefaultGroupID = 80;

    struct Options
    {
        VolumeOptions volume;
        // Refuse journaled volumes.
        bool allowJournaled = true;
        // Journaled volumes are written through their journal. Off: the stage 6 way (no
        // journal, 'HWN0'), for tests and comparisons only.
        bool useJournal = true;
        // Unjournaled: device flush after each operation, and inside it between the new nodes
        // and what points at them (TxnDevice barrier). Journaled: journal commit after each
        // operation. Slow; default: by group size, on flush()/sync()/close().
        bool flushEachCommit = false;
        // Unjournaled (stage 14, pandata-hfsmount on disks): operations collect in a group like on a
        // journaled volume and are written home together - by group size, on sync() (the
        // mount layer calls it every --sync ms), flush() and close() - in the safe order: new
        // B-tree nodes, device flush, everything that points at them, device flush. Blocks and
        // nodes freed in the group are not reused before that. A crash loses the operations of
        // the group being written (at most about one sync interval) and leaves the volume
        // needing a repair, never a reference to an unwritten node.
        bool groupUnjournaled = false;
        // Journal commit when the pending group would take more than this many journal
        // bytes. 0 = automatic: half of the journal, at most 4 MiB.
        uint64_t groupBytes = 0;
        // write() / setSize() update the file's modify + change times. Off for the WinFsp
        // mount: there the kernel decides (Cleanup flags), keeping times a program set.
        bool autoTimes = true;
        // write() that grows a file allocates ahead, in multiples of this many bytes (0 = exactly
        // what the write needs). Files appended at the same time then do not take turns in the
        // roving allocator, one extent per write. The surplus is given back by closeFile(), so
        // only for callers that close their files (the WinFsp mount does, in Cleanup); until
        // then freeBytes() is lower by it.
        uint32_t appendClump = 0;
        // Owner of new files and folders (bsdInfo.ownerID / groupID; stage 8a). Default 501:80
        // = the first macOS user : group "admin", what a Mac would write for its owner; 99:99
        // ("unknown", the stage 6-8 behaviour) matches anybody on a Mac with ownership ignored.
        // Existing records are never changed.
        uint32_t ownerID = kDefaultOwnerID;
        uint32_t groupID = kDefaultGroupID;
    };

    // `dev` must be writable and outlive the writer.
    static Status open(BlockDevice &dev, uint64_t offset, const Options &opt,
                       std::unique_ptr<VolumeWriter> &out);
    ~VolumeWriter(); // does not close(): an unclosed volume stays marked dirty

    const Volume &volume() const { return *m_vol; }
    bool failed() const { return m_failed; }
    const std::string &failure() const { return m_failure; }
    const WriteStats &stats() const { return m_stats; }
    // Writing through the journal (journaled volume, useJournal).
    bool journaled() const { return m_journal != nullptr; }
    // Operations are grouped (journaled, or unjournaled with groupUnjournaled): sync() writes.
    bool grouped() const { return m_journal != nullptr || m_unjGroup; }
    const JournalWriter *journal() const { return m_journal.get(); }
    // Operations committed in memory but not yet in the journal.
    bool pending() const { return m_txn && !m_txn->groupEmpty(); }

    // Finishes open files (zero fill, trim), writes, marks the volume cleanly unmounted;
    // journaled: the journal is empty afterwards (start == end).
    Status close();
    // Journaled: commits the pending operations to the journal and home (no-op if none).
    Status sync();
    // sync(), then flushes the device: everything done so far is durable.
    Status flush();

    // ---- catalog
    Status createFile(uint32_t parentID, const std::u16string &name, CatalogEntry &out);
    Status createFolder(uint32_t parentID, const std::u16string &name, CatalogEntry &out);
    // File (frees forks, extended attributes), empty folder or file hard link (stage 8: the
    // last link removes the inode). Directory hard links, inodes themselves and metadata
    // objects -> Denied.
    // busy: the object is still open. If this removes its last name, the file is moved into the
    // private data folder as "temp<cnid>" (xnu: open-unlinked) and stays readable/writable by
    // CNID until removeOrphan() / close(); a crash leaves it there, open() removes it.
    Status remove(uint32_t cnid, bool busy = false);
    // Rename and/or move. replace: an existing target (file, or empty folder when moving a
    // folder) is removed first; otherwise Exists. Moving a folder into itself -> Invalid.
    Status rename(uint32_t cnid, uint32_t newParentID, const std::u16string &newName, bool replace);
    // Can this object be removed right now? (NotEmpty / Denied / ok)
    Status canRemove(uint32_t cnid);
    // Volume name (label) = the root folder's catalog name: 1..255 UTF-16 units after
    // decomposition; same name -> no-op. volume().volumeName() reflects it afterwards.
    Status setVolumeName(const std::u16string &name);
    // Enabling the journal (journal_toggle.h), unjournaled volumes only: ".journal_info_block"
    // (1 block) and ".journal" (journalBytes, a multiple of the block size) in the root folder,
    // as newfs writes them, in ONE contiguous run (info block first). Their content is not
    // written. Exists if either name is taken; NoSpace without a free run that long.
    Status createJournalFiles(uint64_t journalBytes, uint32_t &infoBlock, uint32_t &journalStart);
    // Removes an open-unlinked file (remove(..., busy)) once it is closed; no-op otherwise.
    Status removeOrphan(uint32_t cnid);
    bool   isOrphan(uint32_t cnid) const { return m_orphans.count(cnid) != 0; }

    // ---- hard links (stage 8; layout as written by macOS 10.5+, see volume_write.cpp)
    // New name for the file `cnid` (a regular file or one of its hard links). The first link
    // turns the file into an inode ("iNode<n>" in the private data folder, created if
    // missing; the inode keeps its CNID, so open handles and xattrs stay valid) plus two link
    // records. Folders -> Unsupported (directory hard links are only made by Time Machine);
    // locked (immutable) files and metadata -> Denied; existing name -> Exists.
    Status link(uint32_t cnid, uint32_t newParentID, const std::u16string &newName, CatalogEntry &out);
    // The object a catalog entry stands for: inode of a file hard link, else the entry itself.
    Status objectOf(uint32_t cnid, CatalogEntry &out) const;

    // ---- forks of a file (cnid = the file itself; a hard link is resolved to its inode).
    // type Resource: the resource fork (refused for compressed files and symlinks).
    Status read(uint32_t cnid, uint64_t offset, void *buf, size_t len, size_t *got,
                ForkType type = ForkType::Data);
    Status write(uint32_t cnid, uint64_t offset, const void *buf, size_t len,
                 ForkType type = ForkType::Data);
    Status setSize(uint32_t cnid, uint64_t size, ForkType type = ForkType::Data);
    // Allocation (bytes) at least `bytes`; less than now -> trims (never below the size).
    Status setAllocation(uint32_t cnid, uint64_t bytes, ForkType type = ForkType::Data);
    // Zero-fills past the valid data, trims allocation beyond the size.
    Status closeFile(uint32_t cnid, ForkType type = ForkType::Data);
    uint64_t validDataLength(uint32_t cnid, uint64_t size, ForkType type = ForkType::Data) const;

    // ---- extended attributes (stage 8). Names as stored (UTF-16 of the macOS UTF-8 name,
    // 1..127 units). Values up to kMaxXattrSize: inline records up to the tree's inline limit
    // (3802 bytes with 8 KiB nodes, like xnu), larger ones as fork data (allocation blocks,
    // written directly like file data). The attributes B-tree is created if the volume has none.
    // com.apple.decmpfs / ResourceFork / FinderInfo / com.apple.system.* -> Denied (they have
    // their own APIs or are macOS-private). A hard link is resolved to its inode.
    enum class XattrMode { Any, Create, Replace };
    static constexpr uint64_t kMaxXattrSize = 64ull << 20;
    Status setXattr(uint32_t cnid, const std::u16string &name, const void *data, size_t len,
                    XattrMode mode = XattrMode::Any);
    Status removeXattr(uint32_t cnid, const std::u16string &name);
    // Finder info (32 bytes: FileInfo/FolderInfo + extended info, as in com.apple.FinderInfo).
    // Fields macOS keeps private (document id, date added, write generation) are preserved;
    // a type/creator that would turn the file into a link or symlink -> Denied.
    Status setFinderInfo(uint32_t cnid, const uint8_t info[32]);

    // ---- attributes; 0 = leave unchanged (Mac times, seconds since 1904 GMT)
    struct Times
    {
        uint32_t create = 0, modify = 0, change = 0, access = 0;
    };
    Status setTimes(uint32_t cnid, const Times &t);
    // Windows-style flags: readOnly <-> UF_IMMUTABLE (+ owner write bit when cleared),
    // hidden <-> UF_HIDDEN (clearing also clears Finder kIsInvisible). -1 = leave unchanged.
    Status setFlags(uint32_t cnid, int readOnly, int hidden);

    // Device bytes the writer may still need: free allocation blocks.
    uint64_t freeBytes() const;

private:
    VolumeWriter(BlockDevice &dev, uint64_t offset, const Options &opt);
    Status init();
    Status reload();
    Status markMounted(bool mounted);

    // One transaction: body, then commit (or discard + reload).
    template <class F> Status run(const char *what, F body);
    Status commit();
    Status prepareCommit(); // bitmap + volume header into the operation
    Status journalCommit(); // the group: journal, home, checkpoint (unjournaled group: home)
    Status homeCommit();    // unjournaled group: ordered home write, flushes
    uint64_t journalEstimate(bool withOp) const;
    uint64_t groupLimit() const;
    Status allocate(uint32_t count, uint32_t hint, std::vector<ExtentDescriptor> &out);
    void   fail(const std::string &why);

    // helpers (inside a transaction)
    Status recordKey(uint32_t cnid, CatalogEntry &e, std::vector<uint8_t> &key) const;
    Status getRecord(const std::vector<uint8_t> &key, std::vector<uint8_t> &data) const;
    Status putRecord(const std::vector<uint8_t> &key, const std::vector<uint8_t> &data);
    Status touchFolder(uint32_t folderID, int valenceDelta, int folderDelta, uint32_t now);
    Status allocCnid(uint32_t &cnid);
    Status createImpl(uint32_t parentID, const std::u16string &name, bool folder, CatalogEntry &out);
    Status removeImpl(uint32_t cnid, bool checkOnly, bool busy = false);
    // Frees everything of a file / empty folder record (forks, xattrs, record, thread).
    Status destroy(const CatalogEntry &e);
    // Moves a file into the private data folder as "temp<cnid>" (open-unlinked).
    Status orphan(const CatalogEntry &e);
    Status removeOrphans(); // leftovers of a crash, at open()
    Status unlinkFileLink(const CatalogEntry &link, bool busy);
    Status setLinkNeighbour(uint32_t linkID, bool prev, uint32_t value);
    Status ensurePrivateDataFolder(CatalogEntry &out);
    Status moveRecord(const CatalogEntry &e, uint32_t newParentID, const std::u16string &newName,
                      std::vector<uint8_t> &rec); // record + thread to the new key (no valence)
    Status insertLinkRecord(uint32_t parentID, const std::u16string &name, uint32_t cnid,
                            uint32_t linkRef, uint32_t prev, uint32_t next, bool chain,
                            uint32_t date);
    Status removeXattrs(uint32_t cnid);
    Status removeOneXattr(uint32_t cnid, const std::u16string &name, bool &found);
    Status hasXattrs(uint32_t cnid, bool &any) const;
    Status ensureAttributesTree();
    Status setRecordFlag(uint32_t cnid, uint16_t set, uint16_t clear);
    size_t maxInlineXattr() const;
    Status resolveData(uint32_t &cnid) const; // hard link -> inode CNID
    Status forkExtents(uint32_t fileID, ForkType type, const ForkData &fd,
                       std::vector<ExtentDescriptor> &out) const;
    // The fork's extent map: a Fork on the device (file data is written directly). Forks with
    // extents overflow records come from the extent map cache (stage 13, m_forkCache); others
    // are resolved anew (their extents are all in the record).
    Status forkMap(uint32_t fileID, ForkType type, const ForkData &fd,
                   std::shared_ptr<Fork> &out) const;
    std::shared_ptr<Fork> newMap(const std::vector<ExtentDescriptor> &ext) const;
    // Cache `map` for the fork if it has overflow extents, else forget the fork's entry.
    void   keepMap(uint32_t fileID, ForkType type, const std::shared_ptr<Fork> &map);
    void   dropForkCache();
    // Writes `map` (the fork's new extents) into the fork record (fd, 8 extents) and the
    // extents overflow records, then keepMap(). The fork had oldCount extents, the first
    // `firstChanged` of them unchanged: overflow records holding only those are kept, the
    // rest is rewritten.
    Status storeExtents(uint32_t fileID, ForkType type, ForkData &fd,
                        const std::shared_ptr<Fork> &map, size_t oldCount,
                        size_t firstChanged = 0);
    Status growFork(uint32_t fileID, ForkType type, ForkData &fd, uint64_t bytes);
    Status shrinkFork(uint32_t fileID, ForkType type, ForkData &fd, uint32_t keepBlocks);
    Status growSpecial(uint32_t fileID, uint64_t minSize, std::shared_ptr<Fork> &out);
    // File record of cnid; a file hard link is resolved to its inode (e.cnid = the inode).
    Status loadFile(uint32_t cnid, CatalogEntry &e, std::vector<uint8_t> &key,
                    std::vector<uint8_t> &rec) const;
    Status zeroRange(const Fork &f, uint64_t from, uint64_t to);
    Status finishFile(uint32_t cnid, ForkType type, bool trim);
    static uint64_t vdKey(uint32_t cnid, ForkType t)
    {
        return uint64_t(cnid) | (t == ForkType::Resource ? (1ull << 32) : 0);
    }
    ForkData *specialFork(uint32_t fileID);
    void   hookTrees();
    std::vector<uint8_t> catalogKey(uint32_t parentID, const std::u16string &name) const;

    BlockDevice &m_dev;
    uint64_t     m_offset;
    Options      m_opt;
    std::unique_ptr<TxnDevice> m_txn;
    std::unique_ptr<JournalWriter> m_journal;
    bool         m_unjGroup = false; // unjournaled, grouped (Options::groupUnjournaled)
    std::unique_ptr<Volume>    m_vol;
    VolumeHeader &vh() { return m_vol->m_vh; } // live header, written by commit()
    Status writeVolumeHeaders();
    bool         m_vhDirty = false;
    bool         m_altDirty = false; // alternate volume header must be rewritten too
    Allocator    m_alloc;
    std::shared_ptr<Fork> m_allocFork;
    std::map<uint64_t, uint64_t> m_validData; // vdKey(cnid, fork) -> valid data length (< size)
    // Extent map cache (stage 13): vdKey(fileID, fork) -> the fork's complete extent list, for
    // forks with extents overflow records only (the others need no B-tree lookup). Without it
    // every read / write of a fragmented file walked the extents B-tree (O(extents) per call,
    // O(n^2) to write a file into fragmented free space).
    //   - an entry is used only while it matches the fork record (total blocks, the 8
    //     in-record extents), so a stale entry is never trusted;
    //   - growFork() / shrinkFork() change the entry in place (Fork::setTail: O(change), not
    //     O(extents)) inside an operation, i.e. under the mount layer's exclusive lock, when no
    //     read() runs; reload() / fail() drop all entries: a rolled-back operation must not
    //     leave a map pointing at blocks it freed; destroy() drops the file's;
    //   - read() adds entries under the shared lock (reads run in parallel): m_forkMx guards
    //     the map itself.
    static constexpr size_t kForkCacheMax = 256;
    mutable std::mutex m_forkMx;
    mutable std::map<uint64_t, std::shared_ptr<Fork>> m_forkCache;
    std::set<uint32_t> m_orphans;              // open-unlinked files (temp<cnid>)
    std::vector<uint32_t> m_newOrphans;        // made by the operation in progress
    bool         m_inTxn = false;
    bool         m_failed = false;
    bool         m_mounted = false;
    std::string  m_failure;
    WriteStats   m_stats;
};

} // namespace hfs
