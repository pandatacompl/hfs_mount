// VolumeWriter: catalog / fork / attribute changes on an HFS+ volume (stage 6).
// Record layouts: TN1150 "Catalog File"; behaviour follows xnu hfs_catalog.c / hfs_vnops.c
// where fsck_hfs cares (valence, folderCount on HFSX, thread records, VH counters).
#include "volume_write.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "endian.h"
#include "format.h"
#include "hfs_probe.h"
#include "journal.h"
#include "unicode.h"

namespace hfs {

namespace {

constexpr size_t kMaxName = 255;
constexpr uint16_t kNewFileMode = kModeFile | 0644;
constexpr uint16_t kNewFolderMode = kModeDir | 0755;

// catalog record field offsets (record data)
enum : size_t {
    kRecType = 0, kRecFlags = 2, kRecValence = 4, kRecCnid = 8, kRecCreate = 12,
    kRecContentMod = 16, kRecAttrMod = 20, kRecAccess = 24, kRecBackup = 28,
    kRecOwner = 32, kRecGroup = 36, kRecAdminFlags = 40, kRecOwnerFlags = 41, kRecMode = 42,
    kRecSpecial = 44, kRecUserInfo = 48, kRecFinderInfo = 64, kRecTextEnc = 80,
    kRecFolderCount = 84, kRecDataFork = 88, kRecRsrcFork = 168,
    // File hard links (xnu hfs_format.h, macOS 10.5+): the inode keeps the CNID of its first
    // link in reserved1 and the link count in bsdInfo.special; every link record keeps the
    // inode number ("iNode<n>") in bsdInfo.special and its neighbours in the link chain in
    // bsdInfo.ownerID (previous) / groupID (next). Checked against a volume written by macOS.
    kRecFirstLink = 4, kRecPrevLink = kRecOwner, kRecNextLink = kRecGroup,
};

constexpr uint16_t kLinkMode = kModeFile | 0444;
const std::u16string kInodePrefix = u"iNode";
const std::u16string kOrphanPrefix = u"temp";

size_t forkRecOffset(ForkType t) { return t == ForkType::Data ? kRecDataFork : kRecRsrcFork; }

std::u16string numberedName(const std::u16string &prefix, uint32_t n)
{
    std::u16string s = prefix;
    for (char c : std::to_string(n))
        s.push_back(char16_t(c));
    return s;
}

// Attributes B-tree key content: pad(2) fileID(4) startBlock(4) nameLen(2) name(2*n)
std::vector<uint8_t> attrKey(uint32_t fileID, uint32_t startBlock, const std::u16string &name)
{
    std::vector<uint8_t> k(12 + 2 * name.size(), 0);
    putBe32(k.data() + 2, fileID);
    putBe32(k.data() + 6, startBlock);
    putBe16(k.data() + 10, uint16_t(name.size()));
    for (size_t i = 0; i < name.size(); ++i)
        putBe16(k.data() + 12 + 2 * i, uint16_t(name[i]));
    return k;
}

bool attrKeyName(const BTree::Rec &r, std::u16string &name)
{
    if (r.keyLen < 12)
        return false;
    const size_t n = be16(r.key + 10);
    if (12 + 2 * n > r.keyLen)
        return false;
    name.resize(n);
    for (size_t i = 0; i < n; ++i)
        name[i] = char16_t(be16(r.key + 12 + 2 * i));
    return true;
}

// Extended attributes macOS manages itself (or maps to other storage).
bool reservedXattr(const std::u16string &n)
{
    static const std::u16string sys = u"com.apple.system.";
    return n == u"com.apple.decmpfs" || n == u"com.apple.ResourceFork" ||
           n == u"com.apple.FinderInfo" || n.compare(0, sys.size(), sys) == 0;
}

std::string fmt(const char *f, unsigned long long a, unsigned long long b = 0)
{
    char m[192];
    std::snprintf(m, sizeof m, f, a, b);
    return m;
}

bool isMetadataName(uint32_t parentID, const std::u16string &name)
{
    return parentID == kRootFolderID &&
           (name == privateDataFolderName() || name == privateDirDataFolderName() ||
            name == u".journal" || name == u".journal_info_block");
}

std::vector<uint8_t> threadRecord(bool folder, uint32_t parentID, const std::u16string &name)
{
    std::vector<uint8_t> t(10 + 2 * name.size(), 0);
    putBe16(t.data(), uint16_t(folder ? kRecFolderThread : kRecFileThread));
    putBe32(t.data() + 4, parentID);
    putBe16(t.data() + 8, uint16_t(name.size()));
    for (size_t i = 0; i < name.size(); ++i)
        putBe16(t.data() + 10 + 2 * i, uint16_t(name[i]));
    return t;
}

std::vector<uint8_t> extentKey(ForkType type, uint32_t fileID, uint32_t startBlock)
{
    std::vector<uint8_t> k(10, 0);
    k[0] = uint8_t(type);
    putBe32(k.data() + 2, fileID);
    putBe32(k.data() + 6, startBlock);
    return k;
}

Status normalizeName(const std::u16string &in, std::u16string &out)
{
    out = decomposeApple(in);
    if (out.empty() || out.size() > kMaxName)
        return Status::error(Err::Invalid, "name length " + std::to_string(out.size()) +
                                               " (1..255 UTF-16 units after decomposition)");
    return Status::success();
}

} // namespace

// ---------------------------------------------------------------- open / close

VolumeWriter::VolumeWriter(BlockDevice &dev, uint64_t offset, const Options &opt)
    : m_dev(dev), m_offset(offset), m_opt(opt)
{
}

VolumeWriter::~VolumeWriter() = default;

Status VolumeWriter::open(BlockDevice &dev, uint64_t offset, const Options &opt,
                          std::unique_ptr<VolumeWriter> &out)
{
    if (dev.readOnly())
        return Status::error(Err::Denied, "device is open read-only");
    VolumeHealth h;
    Status st = assessVolume(dev, offset, h);
    if (!st)
        return st;
    if (!h.clean())
        return Status::error(Err::Denied, "volume is not clean (" + h.describe() + ")");
    if (h.journaled && !opt.allowJournaled)
        return Status::error(Err::Denied, "journaled volume (refused by the caller)");
    std::unique_ptr<VolumeWriter> w(new VolumeWriter(dev, offset, opt));
    w->m_txn.reset(new TxnDevice(dev));
    if (h.journaled && opt.useJournal) {
        // Check the volume itself before touching the journal (open() may initialize it).
        std::unique_ptr<Volume> probe;
        if (!(st = Volume::open(dev, offset, probe, opt.volume)))
            return st;
        // Refusals first: opening the journal may write (initialize it, see reserveSequence()),
        // and a volume that is refused must stay untouched. init() checks them again.
        const VolumeHeader &ph = probe->header();
        if (probe->usedAlternateHeader())
            return Status::error(Err::Denied, "primary volume header is damaged (fsck needed)");
        if (ph.attributes & (kVolHardwareLock | kVolSoftwareLock))
            return Status::error(Err::Denied, "volume is locked");
        if (uint64_t(offset) + uint64_t(ph.totalBlocks) * ph.blockSize > dev.size())
            return Status::error(Err::Denied, "volume extends beyond the device end");
        if (ph.blockSize > (1u << 20))
            return Status::error(Err::Unsupported, "allocation block size above 1 MiB");
        {
            // Same as init(): the bitmap must agree with the header (opening the journal may
            // write, a volume refused here must stay untouched).
            std::shared_ptr<Fork> af;
            Allocator a;
            if (!(st = probe->openFork(kAllocationFileID, ForkType::Data, ph.allocationFile, af)))
                return Status::error(st.code, "allocation file: " + st.msg, st.win32);
            if (!(st = a.load(*af, ph.totalBlocks, ph.nextAllocation)))
                return st;
            if (a.freeBlocks() != ph.freeBlocks)
                return Status::error(Err::Corrupt,
                                     fmt("allocation bitmap has %llu free blocks, volume header says "
                                         "%llu (fsck needed)",
                                         a.freeBlocks(), ph.freeBlocks));
        }
        const uint32_t bs = ph.blockSize;
        probe.reset();
        if (!(st = JournalWriter::open(dev, offset, w->m_journal)))
            return Status::error(st.code, "journal: " + st.msg, st.win32);
        // A journal block must never cover file data (that is written directly).
        if (bs < w->m_journal->unit())
            return Status::error(Err::Unsupported, "allocation block (" + std::to_string(bs) +
                                                       ") smaller than the journal block (" +
                                                       std::to_string(w->m_journal->unit()) + ")");
        w->m_txn->setGrouping(true);
    } else if (opt.groupUnjournaled) {
        // stage 14: grouped like a journal, written home in the safe order (homeCommit)
        w->m_unjGroup = true;
        w->m_txn->setGrouping(true);
        w->m_txn->setBarrier(true);
    } else if (opt.flushEachCommit) {
        w->m_txn->setBarrier(true); // new nodes durable before what points at them
    }
    if (!(st = w->init()))
        return st;
    if (w->m_journal && !(st = w->m_journal->reserveSequence()))
        return Status::error(st.code, "journal: " + st.msg, st.win32);
    if (!(st = w->markMounted(true)))
        return st;
    // Files that were open-unlinked when the volume was last written and never closed (crash):
    // removed now, like xnu hfs_remove_orphans().
    if (!(st = w->removeOrphans())) {
        w->close();
        return st;
    }
    out = std::move(w);
    return Status::success();
}

Status VolumeWriter::init()
{
    Status st;
    if (!m_vol) {
        st = Volume::open(*m_txn, m_offset, m_vol, m_opt.volume);
    } else {
        // Re-read in place: callers hold references to volume() (and the mount layer to its
        // trees through it), so the object must stay the same.
        Volume &v = *m_vol;
        v.m_notes.clear();
        v.m_usedAlternate = false;
        v.m_binaryCompare = false;
        v.m_attributes.reset();
        v.m_privDataID = v.m_privDirID = 0;
        st = v.init(m_opt.volume);
    }
    if (!st)
        return st;
    const VolumeHeader &h = m_vol->header();
    if (m_vol->usedAlternateHeader())
        return Status::error(Err::Denied, "primary volume header is damaged (fsck needed)");
    if (h.attributes & (kVolHardwareLock | kVolSoftwareLock))
        return Status::error(Err::Denied, "volume is locked");
    if (uint64_t(m_offset) + uint64_t(h.totalBlocks) * h.blockSize > m_dev.size())
        return Status::error(Err::Denied, "volume extends beyond the device end");
    if (h.blockSize > (1u << 20))
        return Status::error(Err::Unsupported, "allocation block size above 1 MiB");
    if (!(st = m_vol->openFork(kAllocationFileID, ForkType::Data, h.allocationFile, m_allocFork)))
        return Status::error(st.code, "allocation file: " + st.msg, st.win32);
    if (!(st = m_alloc.load(*m_allocFork, h.totalBlocks, h.nextAllocation)))
        return st;
    // Always: blocks freed earlier in an operation must not be reallocated (and overwritten)
    // by the same operation, or a failed operation could not be rolled back by reload().
    m_alloc.setHolding(true);
    if (m_alloc.freeBlocks() != h.freeBlocks)
        return Status::error(Err::Corrupt,
                             fmt("allocation bitmap has %llu free blocks, volume header says %llu "
                                 "(fsck needed)",
                                 m_alloc.freeBlocks(), h.freeBlocks));
    hookTrees();
    return Status::success();
}

void VolumeWriter::hookTrees()
{
    // growSpecial() zeroes the new nodes itself, directly (not journaled: they are free nodes
    // in newly allocated blocks until the transaction that links them is committed).
    m_vol->m_catalog->setGrow([this](uint64_t s, std::shared_ptr<Fork> &f) {
        return growSpecial(kCatalogFileID, s, f);
    }, true);
    m_vol->m_extents->setGrow([this](uint64_t s, std::shared_ptr<Fork> &f) {
        return growSpecial(kExtentsFileID, s, f);
    }, true);
    if (m_vol->m_attributes)
        m_vol->m_attributes->setGrow([this](uint64_t s, std::shared_ptr<Fork> &f) {
            return growSpecial(kAttributesFileID, s, f);
        }, true);
    // stage 14: new nodes go to the device before what points at them (unjournaled)
    auto fresh = [this](uint64_t o, uint64_t l) { m_txn->markFresh(o, l); };
    auto freed = [this](uint64_t o, uint64_t l) { m_txn->markFreed(o, l); };
    for (BTree *t : {m_vol->m_catalog.get(), m_vol->m_extents.get(), m_vol->m_attributes.get()}) {
        if (!t)
            continue;
        t->setNewNode(fresh);
        t->setFreedNode(freed);
    }
}

Status VolumeWriter::reload()
{
    m_txn->discard();
    m_vhDirty = false;
    m_altDirty = false;
    // Extent maps may describe what the discarded operation allocated or freed.
    dropForkCache();
    // The pending group stays (it is in the TxnDevice); so do the blocks it freed.
    const std::vector<ExtentDescriptor> held = m_alloc.groupHeld();
    Status st = init();
    if (st)
        m_alloc.restoreHeld(held);
    return st;
}

void VolumeWriter::fail(const std::string &why)
{
    m_failed = true;
    m_failure = why;
    m_txn->discard();
    dropForkCache();
    // Best effort: mark the volume inconsistent so that nobody trusts it without fsck.
    uint8_t b[512];
    if (m_dev.readAt(m_offset + 1024, b, sizeof b)) {
        putBe32(b + 4, be32(b + 4) | kVolInconsistent);
        m_dev.writeAt(m_offset + 1024, b, sizeof b);
        m_dev.flush();
    }
}

template <class F> Status VolumeWriter::run(const char *what, F body)
{
    if (m_failed)
        return Status::error(Err::Denied, "volume switched to read-only after a write error: " + m_failure);
    m_inTxn = true;
    Status st = body();
    if (st) {
        st = commit();
        if (st.code == Err::NoSpace && !m_failed) { // operation too large for the journal
            Status rs = reload();
            if (!rs)
                fail(std::string(what) + ": reload after a failed operation: " + describe(rs));
        }
    } else {
        Status rs = reload();
        if (!rs)
            fail(std::string(what) + ": reload after a failed operation: " + describe(rs));
    }
    m_inTxn = false;
    return st;
}

Status VolumeWriter::writeVolumeHeaders()
{
    VolumeHeader &h = vh();
    uint8_t b[512];
    h.serialize(b);
    if (!m_txn->writeAt(m_offset + 1024, b, sizeof b))
        return Status::error(Err::Io, "volume header write", m_txn->lastError());
    // Like xnu: the alternate copy is refreshed only when the metadata files' extents change
    // and at mount / unmount, not with every counter update.
    if (!m_altDirty)
        return Status::success();
    m_altDirty = false;
    // Alternate header: 1024 bytes before the end of the volume (as sized by the header)
    const uint64_t alt = m_offset + uint64_t(h.totalBlocks) * h.blockSize - 1024;
    if (alt + 512 <= m_txn->size() && !m_txn->writeAt(alt, b, sizeof b))
        return Status::error(Err::Io, "alternate volume header write", m_txn->lastError());
    // ... and at the end of the partition, if that is elsewhere and holds a header copy.
    if (m_opt.volume.areaSize >= 2048) {
        const uint64_t alt2 = m_offset + m_opt.volume.areaSize - 1024;
        uint8_t sig[2];
        if (alt2 != alt && alt2 + 512 <= m_txn->size() && m_txn->readAt(alt2, sig, 2) &&
            (be16(sig) == 0x482B || be16(sig) == 0x4858) && !m_txn->writeAt(alt2, b, sizeof b))
            return Status::error(Err::Io, "partition-end volume header write", m_txn->lastError());
    }
    return Status::success();
}

Status VolumeWriter::prepareCommit()
{
    Status st;
    if (m_alloc.dirty()) {
        if (!(st = m_alloc.flush(*m_allocFork)))
            return Status::error(st.code, "bitmap update: " + describe(st), st.win32);
        m_vhDirty = true;
    }
    if (m_vhDirty) {
        VolumeHeader &h = vh();
        h.freeBlocks = m_alloc.freeBlocks();
        h.nextAllocation = m_alloc.nextAllocation();
        h.modifyDate = macNow();
        ++h.writeCount;
        if (!(st = writeVolumeHeaders()))
            return st;
    }
    m_vhDirty = false;
    return Status::success();
}

uint64_t VolumeWriter::groupLimit() const
{
    if (!m_journal) // unjournaled group: dirty metadata bytes held in memory
        return m_opt.groupBytes ? m_opt.groupBytes : (4u << 20);
    const uint64_t max = m_journal->maxTransaction();
    if (m_opt.groupBytes)
        return std::min(m_opt.groupBytes, max);
    return std::min<uint64_t>(max / 2, 4u << 20);
}

uint64_t VolumeWriter::journalEstimate(bool withOp) const
{
    const VolumeHeader &h = m_vol->header();
    const uint32_t unit = m_journal->unit();
    const uint32_t maxBlock = std::max<uint32_t>(unit, 32768);
    uint64_t bytes = 0, blocks = 0;
    m_txn->journalEstimate(m_offset, m_offset + uint64_t(h.totalBlocks) * h.blockSize, unit,
                           maxBlock, withOp, bytes, blocks);
    return m_journal->estimateSize(bytes, blocks);
}

// Unjournaled group (stage 14): TxnDevice writes the new nodes first, flushes (barrier), then
// the rest; then the device is flushed and the blocks the group freed may be reused.
Status VolumeWriter::homeCommit()
{
    if (m_txn->groupEmpty())
        return Status::success();
    if (m_failed)
        return Status::error(Err::Denied, "volume switched to read-only after a write error: " + m_failure);
    uint64_t bytes = 0;
    if (!m_txn->writeGroupHome(&bytes)) {
        const uint32_t e = m_txn->lastError();
        fail("metadata write failed (win32 " + std::to_string(e) + ")");
        return Status::error(Err::Io, "metadata write failed", e);
    }
    m_stats.metadataBytes += bytes;
    if (!m_dev.flush()) {
        fail("device flush failed");
        return Status::error(Err::Io, "device flush failed", m_dev.lastError());
    }
    m_txn->clearGroup();
    m_alloc.releaseGroupHeld();
    ++m_stats.journalCommits; // group writes (no journal)
    return Status::success();
}

Status VolumeWriter::journalCommit()
{
    if (m_unjGroup)
        return homeCommit();
    if (!m_journal || m_txn->groupEmpty())
        return Status::success();
    if (m_failed)
        return Status::error(Err::Denied, "volume switched to read-only after a write error: " + m_failure);
    const VolumeHeader &h = m_vol->header();
    const uint32_t unit = m_journal->unit();
    std::vector<TxnDevice::Block> blocks;
    if (!m_txn->groupBlocks(m_offset, m_offset + uint64_t(h.totalBlocks) * h.blockSize, unit,
                            std::max<uint32_t>(unit, 32768), blocks)) {
        const uint32_t e = m_txn->lastError();
        fail("journal: reading the transaction failed (win32 " + std::to_string(e) + ")");
        return Status::error(Err::Io, "journal: reading the transaction failed", e);
    }
    std::vector<JournalBlock> jb(blocks.size());
    for (size_t i = 0; i < blocks.size(); ++i) {
        jb[i].target = blocks[i].offset - m_offset;
        jb[i].data = std::move(blocks[i].data);
    }
    const uint64_t before = m_journal->stats().bytes;
    Status st = m_journal->commit(jb);
    if (!st) {
        fail("journal write: " + describe(st));
        return st;
    }
    m_stats.journalBytes += m_journal->stats().bytes - before;
    ++m_stats.journalCommits;
    // Committed: what the group freed may be reused (the commit flushed the device).
    m_alloc.releaseGroupHeld();
    uint64_t bytes = 0;
    if (!m_txn->writeGroupHome(&bytes)) {
        const uint32_t e = m_txn->lastError();
        fail("metadata write failed (win32 " + std::to_string(e) + "); the journal holds it");
        return Status::error(Err::Io, "metadata write failed", e);
    }
    m_stats.metadataBytes += bytes;
    if (!m_dev.flush()) {
        fail("device flush failed");
        return Status::error(Err::Io, "device flush failed", m_dev.lastError());
    }
    m_txn->clearGroup();
    if (!(st = m_journal->checkpoint(false))) {
        fail("journal checkpoint: " + describe(st));
        return st;
    }
    return Status::success();
}

Status VolumeWriter::commit()
{
    Status st = prepareCommit();
    if (!st) {
        fail(describe(st));
        return st;
    }
    if (m_journal && !m_txn->pendingPages() && !m_opt.flushEachCommit) {
        // Nothing dirty in this operation (e.g. an overwrite inside a file): the group did not
        // grow, so there is nothing to estimate or to commit.
        m_txn->commit();
        m_alloc.commitHeld();
        ++m_stats.transactions;
        return Status::success();
    }
    if (m_journal) {
        // Keep every journal transaction within the journal: commit the group first when
        // this operation would overflow it; refuse an operation that is too large by itself.
        if (!m_txn->groupEmpty() && journalEstimate(true) > m_journal->maxTransaction()) {
            if (!(st = journalCommit()))
                return st;
        }
        if (journalEstimate(true) > m_journal->maxTransaction())
            return Status::error(Err::NoSpace, "operation too large for the journal (" +
                                                   std::to_string(m_journal->journalSize()) + " bytes)");
        m_txn->commit();
        m_alloc.commitHeld();
        ++m_stats.transactions;
        if (m_opt.flushEachCommit || journalEstimate(false) > groupLimit())
            return journalCommit();
        return Status::success();
    }
    if (m_unjGroup) {
        m_txn->commit();
        m_alloc.commitHeld();
        ++m_stats.transactions;
        if (m_opt.flushEachCommit || m_txn->groupDirtyBytes() > groupLimit())
            return homeCommit();
        m_vhDirty = false;
        return Status::success();
    }
    if (m_txn->pendingPages()) {
        uint64_t bytes = 0;
        if (!m_txn->commit(&bytes)) {
            uint32_t e = m_txn->lastError();
            fail("metadata write failed (win32 " + std::to_string(e) + ")");
            return Status::error(Err::Io, "metadata write failed", e);
        }
        m_stats.metadataBytes += bytes;
        ++m_stats.transactions;
        if (m_opt.flushEachCommit && !m_dev.flush()) {
            fail("device flush failed");
            return Status::error(Err::Io, "device flush failed", m_dev.lastError());
        }
    }
    // Home-committed: what the operation freed may be reused by the next one.
    m_alloc.commitHeld();
    m_alloc.releaseGroupHeld();
    m_vhDirty = false;
    return Status::success();
}

Status VolumeWriter::markMounted(bool mounted)
{
    Status st = run(mounted ? "mount" : "unmount", [&]() {
        VolumeHeader &h = vh();
        if (mounted) {
            h.attributes &= ~uint32_t(kVolUnmounted);
            h.lastMountedVersion = m_journal ? kMountVersionHfsJ : kHfsMountUnjournaled;
        } else {
            h.attributes |= kVolUnmounted;
        }
        m_vhDirty = true;
        m_altDirty = true;
        return Status::success();
    });
    // Journaled: in the journal right away (a crash from now on is "replay the journal"),
    // and at unmount the journal is left empty.
    if (st)
        st = journalCommit();
    if (st && m_journal && !(st = m_journal->checkpoint(true)))
        fail("journal checkpoint: " + describe(st));
    if (st && !m_dev.flush())
        return Status::error(Err::Io, "device flush failed", m_dev.lastError());
    if (st)
        m_mounted = mounted;
    return st;
}

Status VolumeWriter::close()
{
    if (!m_mounted)
        return Status::success();
    if (m_failed)
        return Status::error(Err::Denied, "not closed cleanly: " + m_failure);
    std::vector<uint64_t> open;
    for (const auto &v : m_validData)
        open.push_back(v.first);
    Status st;
    for (uint64_t k : open) {
        const ForkType t = (k >> 32) ? ForkType::Resource : ForkType::Data;
        Status s = run("close file", [&]() { return finishFile(uint32_t(k), t, false); });
        if (!s && st)
            st = s;
    }
    const std::vector<uint32_t> orphans(m_orphans.begin(), m_orphans.end());
    for (uint32_t cnid : orphans) {
        Status s = removeOrphan(cnid);
        if (!s && st)
            st = s;
    }
    if (!st)
        return st;
    // Unjournaled group: everything else on the device first, the "cleanly unmounted" header
    // alone and last - in one group it would be written first (lowest offset), and a cut
    // after it would leave a volume that claims to be clean.
    if (m_unjGroup && !(st = homeCommit()))
        return st;
    return markMounted(false);
}

Status VolumeWriter::sync()
{
    if (m_failed)
        return Status::error(Err::Denied, "volume switched to read-only after a write error: " + m_failure);
    return journalCommit();
}

Status VolumeWriter::flush()
{
    Status st = sync();
    if (!st)
        return st;
    if (!m_dev.flush())
        return Status::error(Err::Io, "device flush failed", m_dev.lastError());
    return Status::success();
}

Status VolumeWriter::allocate(uint32_t count, uint32_t hint, std::vector<ExtentDescriptor> &out)
{
    Status st = m_alloc.allocate(count, hint, out);
    if (st.code == Err::NoSpace && grouped() && m_alloc.heldBlocks() && !m_txn->groupEmpty()) {
        // Free space held back for the pending journal group: commit the group (the
        // operation in progress stays in memory), then the group's blocks are free to use.
        ++m_stats.heldRetries;
        Status cs = journalCommit();
        if (!cs)
            return cs;
        st = m_alloc.allocate(count, hint, out);
    }
    return st;
}

uint64_t VolumeWriter::freeBytes() const
{
    return uint64_t(m_alloc.freeBlocks()) * m_vol->header().blockSize;
}

// ---------------------------------------------------------------- catalog helpers

std::vector<uint8_t> VolumeWriter::catalogKey(uint32_t parentID, const std::u16string &name) const
{
    return m_vol->catalogKey(parentID, name);
}

Status VolumeWriter::recordKey(uint32_t cnid, CatalogEntry &e, std::vector<uint8_t> &key) const
{
    Status st = m_vol->getByCnid(cnid, e);
    if (!st)
        return st;
    key = catalogKey(e.parentID, e.name);
    return Status::success();
}

Status VolumeWriter::getRecord(const std::vector<uint8_t> &key, std::vector<uint8_t> &data) const
{
    return m_vol->m_catalog->get(key.data(), key.size(), data);
}

Status VolumeWriter::putRecord(const std::vector<uint8_t> &key, const std::vector<uint8_t> &data)
{
    return m_vol->m_catalog->replace(key.data(), key.size(), data.data(), data.size());
}

Status VolumeWriter::loadFile(uint32_t cnid, CatalogEntry &e, std::vector<uint8_t> &key,
                              std::vector<uint8_t> &rec) const
{
    Status st = recordKey(cnid, e, key);
    if (!st)
        return st;
    if (e.isFileHardLink()) {
        CatalogEntry inode;
        if (!(st = m_vol->resolveHardLink(e, inode)))
            return st;
        e = inode;
        key = catalogKey(e.parentID, e.name);
    }
    if (e.folder)
        return Status::error(Err::IsDir, "");
    if (!(st = getRecord(key, rec)))
        return st;
    if (rec.size() < kFileRecordSize)
        return Status::error(Err::Corrupt, "file record too short");
    return Status::success();
}

Status VolumeWriter::touchFolder(uint32_t folderID, int valenceDelta, int folderDelta, uint32_t now)
{
    CatalogEntry e;
    std::vector<uint8_t> key, rec;
    Status st = recordKey(folderID, e, key);
    if (!st)
        return st;
    if (!e.folder)
        return Status::error(Err::Corrupt, "parent " + std::to_string(folderID) + " is not a folder");
    if (!(st = getRecord(key, rec)))
        return st;
    if (rec.size() < kFolderRecordSize)
        return Status::error(Err::Corrupt, "folder record too short");
    int64_t valence = int64_t(be32(rec.data() + kRecValence)) + valenceDelta;
    if (valence < 0)
        return Status::error(Err::Corrupt, "folder " + std::to_string(folderID) + " valence below 0");
    putBe32(rec.data() + kRecValence, uint32_t(valence));
    if (folderDelta && (be16(rec.data() + kRecFlags) & kHasFolderCount)) {
        int64_t fc = int64_t(be32(rec.data() + kRecFolderCount)) + folderDelta;
        putBe32(rec.data() + kRecFolderCount, uint32_t(std::max<int64_t>(fc, 0)));
    }
    putBe32(rec.data() + kRecContentMod, now);
    putBe32(rec.data() + kRecAttrMod, now);
    return putRecord(key, rec);
}

Status VolumeWriter::allocCnid(uint32_t &cnid)
{
    VolumeHeader &h = vh();
    uint32_t c = h.nextCatalogID;
    for (uint32_t tries = 0; tries < 1000000; ++tries) {
        if (c < kFirstUserCatalogNodeID)
            c = kFirstUserCatalogNodeID;
        uint32_t next = c + 1;
        if (next == 0) { // wrapped: CNIDs are reused from now on (xnu sets the same bit)
            next = kFirstUserCatalogNodeID;
            h.attributes |= kVolCNIDsReused;
        }
        bool used = false;
        if (h.attributes & kVolCNIDsReused) {
            std::vector<uint8_t> k = catalogKey(c, std::u16string()), d;
            Status st = getRecord(k, d);
            if (st)
                used = true;
            else if (st.code != Err::NotFound)
                return st;
        }
        if (!used) {
            cnid = c;
            h.nextCatalogID = next;
            m_vhDirty = true;
            return Status::success();
        }
        c = next;
    }
    return Status::error(Err::NoSpace, "no free catalog node ID");
}

// ---------------------------------------------------------------- create / remove / rename

Status VolumeWriter::createImpl(uint32_t parentID, const std::u16string &name, bool folder,
                                CatalogEntry &out)
{
    std::u16string n;
    Status st = normalizeName(name, n);
    if (!st)
        return st;
    CatalogEntry parent;
    if (!(st = m_vol->getByCnid(parentID, parent)))
        return st;
    if (!parent.folder)
        return Status::error(Err::NotDir, "");
    if (parentID == m_vol->privateDataFolder() || parentID == m_vol->privateDirDataFolder())
        return Status::error(Err::Denied, "inside a metadata folder");
    if (isMetadataName(parentID, n))
        return Status::error(Err::Denied, "reserved name");
    const std::vector<uint8_t> key = catalogKey(parentID, n);
    std::vector<uint8_t> tmp;
    st = getRecord(key, tmp);
    if (st)
        return Status::error(Err::Exists, "");
    if (st.code != Err::NotFound)
        return st;

    uint32_t cnid = 0;
    if (!(st = allocCnid(cnid)))
        return st;
    const uint32_t now = macNow();
    std::vector<uint8_t> rec(folder ? kFolderRecordSize : kFileRecordSize, 0);
    putBe16(rec.data() + kRecType, uint16_t(folder ? kRecFolder : kRecFile));
    uint16_t flags = folder ? (vh().isHfsx() ? kHasFolderCount : 0) : kThreadExists;
    putBe16(rec.data() + kRecFlags, flags);
    putBe32(rec.data() + kRecCnid, cnid);
    putBe32(rec.data() + kRecCreate, now);
    putBe32(rec.data() + kRecContentMod, now);
    putBe32(rec.data() + kRecAttrMod, now);
    putBe32(rec.data() + kRecAccess, now);
    putBe32(rec.data() + kRecOwner, m_opt.ownerID);
    putBe32(rec.data() + kRecGroup, m_opt.groupID);
    putBe16(rec.data() + kRecMode, folder ? kNewFolderMode : kNewFileMode);
    BTree &cat = *m_vol->m_catalog;
    if (!(st = cat.insert(key.data(), key.size(), rec.data(), rec.size())))
        return st;
    const std::vector<uint8_t> tkey = catalogKey(cnid, std::u16string());
    const std::vector<uint8_t> thr = threadRecord(folder, parentID, n);
    st = cat.insert(tkey.data(), tkey.size(), thr.data(), thr.size());
    if (st.code == Err::Exists)
        return Status::error(Err::Corrupt, "thread record for new CNID " + std::to_string(cnid) +
                                               " already exists (nextCatalogID wrong?)");
    if (!st)
        return st;
    if (!(st = touchFolder(parentID, 1, folder ? 1 : 0, now)))
        return st;
    if (folder)
        ++vh().folderCount;
    else
        ++vh().fileCount;
    m_vhDirty = true;
    return m_vol->getByCnid(cnid, out);
}

Status VolumeWriter::createFile(uint32_t parentID, const std::u16string &name, CatalogEntry &out)
{
    return run("create file", [&]() { return createImpl(parentID, name, false, out); });
}

Status VolumeWriter::createFolder(uint32_t parentID, const std::u16string &name, CatalogEntry &out)
{
    return run("create folder", [&]() { return createImpl(parentID, name, true, out); });
}

namespace {

// Allocation blocks referenced by one attributes B-tree record (fork data / extents).
void attrRecordExtents(const BTree::Rec &r, std::vector<ExtentDescriptor> &ext)
{
    ext.clear();
    const uint32_t type = be32(r.data);
    if (type == kAttrForkData && r.dataLen >= 88) {
        ForkData fd;
        fd.parse(r.data + 8);
        for (const auto &e : fd.extents)
            if (e.blockCount)
                ext.push_back(e);
    } else if (type == kAttrExtents && r.dataLen >= 72) {
        for (int i = 0; i < 8; ++i) {
            ExtentDescriptor e{be32(r.data + 8 + 8 * i), be32(r.data + 12 + 8 * i)};
            if (e.blockCount)
                ext.push_back(e);
        }
    }
}

} // namespace

Status VolumeWriter::removeXattrs(uint32_t cnid)
{
    BTree *at = m_vol->m_attributes.get();
    if (!at)
        return Status::success();
    std::vector<uint8_t> k = attrKey(cnid, 0, std::u16string());
    BTree::Iterator it;
    Status st = at->lowerBound(k.data(), k.size(), it);
    if (!st)
        return st;
    std::vector<std::vector<uint8_t>> keys;
    std::vector<ExtentDescriptor> ext;
    while (it.valid()) {
        const BTree::Rec &r = it.rec();
        if (r.keyLen < 12 || be32(r.key + 2) != cnid)
            break;
        if (r.dataLen < 4)
            return Status::error(Err::Corrupt, "attributes: record without type");
        attrRecordExtents(r, ext);
        for (const auto &e : ext)
            if (!(st = m_alloc.release(e)))
                return st;
        keys.emplace_back(r.key, r.key + r.keyLen);
        if (!(st = it.next()))
            return st;
    }
    for (const auto &key : keys)
        if (!(st = at->remove(key.data(), key.size())))
            return st;
    return Status::success();
}

Status VolumeWriter::removeImpl(uint32_t cnid, bool checkOnly, bool busy)
{
    if (cnid < kFirstUserCatalogNodeID)
        return Status::error(Err::Denied, "metadata object");
    CatalogEntry e;
    std::vector<uint8_t> key;
    Status st = recordKey(cnid, e, key);
    if (!st)
        return st;
    const uint32_t pd = m_vol->privateDataFolder(), pdd = m_vol->privateDirDataFolder();
    if (isMetadataName(e.parentID, e.name) || cnid == pd || cnid == pdd ||
        (pd && e.parentID == pd) || (pdd && e.parentID == pdd))
        return Status::error(Err::Denied, "metadata object");
    if (e.isDirHardLink())
        return Status::error(Err::Denied, "directory hard links (Time Machine) cannot be removed");
    if (e.isFileHardLink()) {
        // macOS locks the link records themselves (UF_IMMUTABLE): the file's flags count.
        CatalogEntry inode;
        if (!(st = m_vol->resolveHardLink(e, inode)))
            return st;
        if ((inode.bsd.ownerFlags & kUfImmutable) || (inode.bsd.adminFlags & kSfImmutable))
            return Status::error(Err::Denied, "locked (immutable)");
        if (checkOnly)
            return Status::success();
        return unlinkFileLink(e, busy);
    }
    if ((e.bsd.ownerFlags & kUfImmutable) || (e.bsd.adminFlags & kSfImmutable))
        return Status::error(Err::Denied, "locked (immutable)");
    if (e.folder && e.valence)
        return Status::error(Err::NotEmpty, "");
    if (checkOnly)
        return Status::success();
    if (busy && !e.folder)
        return orphan(e);
    return destroy(e);
}

Status VolumeWriter::destroy(const CatalogEntry &e)
{
    const uint32_t cnid = e.cnid;
    Status st;
    if (!e.folder) {
        for (ForkType t : {ForkType::Data, ForkType::Resource}) {
            ForkData fd = t == ForkType::Data ? e.dataFork : e.resourceFork;
            std::vector<ExtentDescriptor> ext;
            if (!(st = forkExtents(cnid, t, fd, ext)))
                return st;
            for (const auto &x : ext)
                if (!(st = m_alloc.release(x)))
                    return st;
            // (also forgets the cached extent map: the CNID may be reused)
            if (!(st = storeExtents(cnid, t, fd, newMap({}), ext.size())))
                return st;
        }
    }
    // Always looked up (not only with kHasAttributes): no attribute record may outlive its object.
    if (!(st = removeXattrs(cnid)))
        return st;
    BTree &cat = *m_vol->m_catalog;
    const std::vector<uint8_t> key = catalogKey(e.parentID, e.name);
    if (!(st = cat.remove(key.data(), key.size())))
        return st;
    const std::vector<uint8_t> tkey = catalogKey(cnid, std::u16string());
    if (!(st = cat.remove(tkey.data(), tkey.size())))
        return st.code == Err::NotFound ? Status::error(Err::Corrupt, "missing thread record") : st;
    if (!(st = touchFolder(e.parentID, -1, e.folder ? -1 : 0, macNow())))
        return st;
    if (e.folder) {
        if (vh().folderCount)
            --vh().folderCount;
    } else if (vh().fileCount) {
        --vh().fileCount;
    }
    m_vhDirty = true;
    m_validData.erase(vdKey(cnid, ForkType::Data));
    m_validData.erase(vdKey(cnid, ForkType::Resource));
    return Status::success();
}

Status VolumeWriter::moveRecord(const CatalogEntry &e, uint32_t newParentID,
                                const std::u16string &newName, std::vector<uint8_t> &rec)
{
    BTree &cat = *m_vol->m_catalog;
    const std::vector<uint8_t> key = catalogKey(e.parentID, e.name);
    const std::vector<uint8_t> nkey = catalogKey(newParentID, newName);
    Status st = cat.remove(key.data(), key.size());
    if (!st)
        return st;
    if (!(st = cat.insert(nkey.data(), nkey.size(), rec.data(), rec.size())))
        return st;
    const std::vector<uint8_t> tkey = catalogKey(e.cnid, std::u16string());
    const std::vector<uint8_t> thr = threadRecord(e.folder, newParentID, newName);
    return cat.replace(tkey.data(), tkey.size(), thr.data(), thr.size());
}

Status VolumeWriter::orphan(const CatalogEntry &e)
{
    CatalogEntry priv;
    Status st = ensurePrivateDataFolder(priv);
    if (!st)
        return st;
    std::vector<uint8_t> rec;
    if (!(st = getRecord(catalogKey(e.parentID, e.name), rec)))
        return st;
    const uint32_t now = macNow();
    putBe32(rec.data() + kRecAttrMod, now);
    st = moveRecord(e, priv.cnid, numberedName(kOrphanPrefix, e.cnid), rec);
    if (st.code == Err::Exists)
        return Status::error(Err::Corrupt, "private data folder: temp" + std::to_string(e.cnid) +
                                               " already exists");
    if (!st)
        return st;
    if (e.parentID != priv.cnid) {
        if (!(st = touchFolder(e.parentID, -1, 0, now)) || !(st = touchFolder(priv.cnid, 1, 0, now)))
            return st;
    }
    m_newOrphans.push_back(e.cnid);
    return Status::success();
}

Status VolumeWriter::removeOrphan(uint32_t cnid)
{
    if (!m_orphans.count(cnid))
        return Status::success();
    Status st = run("remove orphan", [&]() -> Status {
        CatalogEntry e;
        Status s = m_vol->getByCnid(cnid, e);
        if (s.code == Err::NotFound)
            return Status::success();
        return s ? destroy(e) : s;
    });
    if (st)
        m_orphans.erase(cnid);
    return st;
}

Status VolumeWriter::removeOrphans()
{
    const uint32_t pd = m_vol->privateDataFolder();
    if (!pd)
        return Status::success();
    std::vector<CatalogEntry> victims;
    Status st = m_vol->listDir(pd, nullptr, [&](const CatalogEntry &e) {
        if (!e.folder && e.name.size() > kOrphanPrefix.size() &&
            e.name.compare(0, kOrphanPrefix.size(), kOrphanPrefix) == 0 &&
            std::all_of(e.name.begin() + kOrphanPrefix.size(), e.name.end(),
                        [](char16_t c) { return c >= u'0' && c <= u'9'; }))
            victims.push_back(e);
        return true;
    });
    if (!st || victims.empty())
        return st;
    return run("remove orphans", [&]() -> Status {
        for (const CatalogEntry &e : victims) {
            Status s = destroy(e);
            if (!s)
                return s;
        }
        return Status::success();
    });
}

Status VolumeWriter::remove(uint32_t cnid, bool busy)
{
    m_newOrphans.clear();
    Status st = run("remove", [&]() { return removeImpl(cnid, false, busy); });
    if (st)
        m_orphans.insert(m_newOrphans.begin(), m_newOrphans.end());
    m_newOrphans.clear();
    return st;
}

Status VolumeWriter::canRemove(uint32_t cnid)
{
    return removeImpl(cnid, true);
}

// ---------------------------------------------------------------- hard links

Status VolumeWriter::objectOf(uint32_t cnid, CatalogEntry &out) const
{
    Status st = m_vol->getByCnid(cnid, out);
    if (st && out.isFileHardLink()) {
        CatalogEntry t;
        if (!(st = m_vol->resolveHardLink(out, t)))
            return st;
        out = t;
    }
    return st;
}

Status VolumeWriter::resolveData(uint32_t &cnid) const
{
    CatalogEntry e;
    Status st = objectOf(cnid, e);
    if (st)
        cnid = e.cnid;
    return st;
}

Status VolumeWriter::ensurePrivateDataFolder(CatalogEntry &out)
{
    if (m_vol->m_privDataID)
        return m_vol->getByCnid(m_vol->m_privDataID, out);
    // As xnu hfs_privatedir_init() (and checked against a macOS volume): invisible and
    // name-locked in the Finder, no permissions, immutable. Its creation date is the volume's:
    // xnu recognizes link records by their creation date (= this folder's or the volume's).
    const std::u16string &name = privateDataFolderName();
    const std::vector<uint8_t> key = catalogKey(kRootFolderID, name);
    std::vector<uint8_t> tmp;
    Status st = getRecord(key, tmp);
    if (st)
        return Status::error(Err::Corrupt, "a non-folder named like the private data folder");
    if (st.code != Err::NotFound)
        return st;
    uint32_t cnid = 0;
    if (!(st = allocCnid(cnid)))
        return st;
    const uint32_t date = vh().createDate;
    std::vector<uint8_t> rec(kFolderRecordSize, 0);
    putBe16(rec.data() + kRecType, uint16_t(kRecFolder));
    putBe16(rec.data() + kRecFlags, vh().isHfsx() ? kHasFolderCount : 0);
    putBe32(rec.data() + kRecCnid, cnid);
    for (size_t o : {kRecCreate, kRecContentMod, kRecAttrMod, kRecAccess})
        putBe32(rec.data() + o, date);
    rec[kRecOwnerFlags] = kUfImmutable;
    putBe16(rec.data() + kRecMode, kModeDir);
    putBe16(rec.data() + kRecUserInfo + 8, kFinderIsInvisible | kFinderNameLocked);
    putBe16(rec.data() + kRecUserInfo + 10, 0x4000); // Finder location, as macOS writes it
    putBe16(rec.data() + kRecUserInfo + 12, 0x4000);
    BTree &cat = *m_vol->m_catalog;
    if (!(st = cat.insert(key.data(), key.size(), rec.data(), rec.size())))
        return st;
    const std::vector<uint8_t> tkey = catalogKey(cnid, std::u16string());
    const std::vector<uint8_t> thr = threadRecord(true, kRootFolderID, name);
    if (!(st = cat.insert(tkey.data(), tkey.size(), thr.data(), thr.size())))
        return st;
    if (!(st = touchFolder(kRootFolderID, 1, 1, macNow())))
        return st;
    ++vh().folderCount;
    m_vhDirty = true;
    m_vol->m_privDataID = cnid;
    return m_vol->getByCnid(cnid, out);
}

Status VolumeWriter::insertLinkRecord(uint32_t parentID, const std::u16string &name, uint32_t cnid,
                                      uint32_t linkRef, uint32_t prev, uint32_t next, bool chain,
                                      uint32_t date)
{
    // Link record as macOS writes it (xnu cat_createlink): read-only, locked, dated like the
    // private data folder, Finder type/creator 'hlnk'/'hfs+'. No forks of its own.
    std::vector<uint8_t> rec(kFileRecordSize, 0);
    putBe16(rec.data() + kRecType, uint16_t(kRecFile));
    putBe16(rec.data() + kRecFlags, uint16_t(kThreadExists | (chain ? kHasLinkChain : 0)));
    putBe32(rec.data() + kRecCnid, cnid);
    for (size_t o : {kRecCreate, kRecContentMod, kRecAttrMod, kRecAccess})
        putBe32(rec.data() + o, date);
    if (chain) {
        putBe32(rec.data() + kRecPrevLink, prev);
        putBe32(rec.data() + kRecNextLink, next);
    }
    rec[kRecOwnerFlags] = kUfImmutable;
    putBe16(rec.data() + kRecMode, kLinkMode);
    putBe32(rec.data() + kRecSpecial, linkRef);
    putBe32(rec.data() + kRecUserInfo, kHardLinkFileType);
    putBe32(rec.data() + kRecUserInfo + 4, kHfsPlusCreator);
    putBe16(rec.data() + kRecUserInfo + 8, kFinderHasBeenInited);
    BTree &cat = *m_vol->m_catalog;
    const std::vector<uint8_t> key = catalogKey(parentID, name);
    Status st = cat.insert(key.data(), key.size(), rec.data(), rec.size());
    if (!st)
        return st;
    const std::vector<uint8_t> tkey = catalogKey(cnid, std::u16string());
    const std::vector<uint8_t> thr = threadRecord(false, parentID, name);
    st = cat.insert(tkey.data(), tkey.size(), thr.data(), thr.size());
    if (st.code == Err::Exists)
        return Status::error(Err::Corrupt, "thread record for new CNID " + std::to_string(cnid) +
                                               " already exists (nextCatalogID wrong?)");
    return st;
}

Status VolumeWriter::setLinkNeighbour(uint32_t linkID, bool prev, uint32_t value)
{
    CatalogEntry e;
    std::vector<uint8_t> key, rec;
    Status st = recordKey(linkID, e, key);
    // A chain pointing nowhere (or at something that is not a link) was broken before: leave
    // it to fsck rather than overwrite the owner of an unrelated file.
    if (st.code == Err::NotFound || (st && !e.isFileHardLink()))
        return Status::success();
    if (!st || !(st = getRecord(key, rec)))
        return st;
    putBe32(rec.data() + (prev ? kRecPrevLink : kRecNextLink), value);
    return putRecord(key, rec);
}

Status VolumeWriter::unlinkFileLink(const CatalogEntry &link, bool busy)
{
    CatalogEntry inode;
    Status st = m_vol->resolveHardLink(link, inode);
    if (!st)
        return st;
    const uint32_t now = macNow();
    BTree &cat = *m_vol->m_catalog;
    const std::vector<uint8_t> key = catalogKey(link.parentID, link.name);
    if (!(st = cat.remove(key.data(), key.size())))
        return st;
    const std::vector<uint8_t> tkey = catalogKey(link.cnid, std::u16string());
    if (!(st = cat.remove(tkey.data(), tkey.size())))
        return st.code == Err::NotFound ? Status::error(Err::Corrupt, "missing thread record") : st;
    if (!(st = touchFolder(link.parentID, -1, 0, now)))
        return st;
    if (vh().fileCount)
        --vh().fileCount;
    m_vhDirty = true;

    const std::vector<uint8_t> ikey = catalogKey(inode.parentID, inode.name);
    std::vector<uint8_t> irec;
    if (!(st = getRecord(ikey, irec)))
        return st;
    if ((link.flags & kHasLinkChain) && (inode.flags & kHasLinkChain)) {
        const uint32_t prev = link.bsd.ownerID, next = link.bsd.groupID;
        if (prev && !(st = setLinkNeighbour(prev, false, next)))
            return st;
        if (next && !(st = setLinkNeighbour(next, true, prev)))
            return st;
        if (be32(irec.data() + kRecFirstLink) == link.cnid)
            putBe32(irec.data() + kRecFirstLink, next);
    }
    uint32_t count = be32(irec.data() + kRecSpecial);
    count = count ? count - 1 : 0;
    putBe32(irec.data() + kRecSpecial, count);
    putBe32(irec.data() + kRecAttrMod, now);
    if (!(st = putRecord(ikey, irec)))
        return st;
    if (count)
        return Status::success();
    // That was the last name: the file goes (or waits for its last handle).
    CatalogEntry gone;
    if (!(st = m_vol->getByCnid(inode.cnid, gone)))
        return st;
    return busy ? orphan(gone) : destroy(gone);
}

Status VolumeWriter::link(uint32_t cnid, uint32_t newParentID, const std::u16string &newName,
                          CatalogEntry &out)
{
    std::u16string n;
    Status st = normalizeName(newName, n);
    if (!st)
        return st;
    uint32_t newLink = 0;
    st = run("link", [&]() -> Status {
        CatalogEntry np;
        Status st = m_vol->getByCnid(newParentID, np);
        if (!st)
            return st;
        if (!np.folder)
            return Status::error(Err::NotDir, "");
        const uint32_t pd = m_vol->privateDataFolder(), pdd = m_vol->privateDirDataFolder();
        if (newParentID == pd || newParentID == pdd)
            return Status::error(Err::Denied, "inside a metadata folder");
        if (isMetadataName(newParentID, n))
            return Status::error(Err::Denied, "reserved name");
        const std::vector<uint8_t> nkey = catalogKey(newParentID, n);
        std::vector<uint8_t> tmp;
        st = getRecord(nkey, tmp);
        if (st)
            return Status::error(Err::Exists, "");
        if (st.code != Err::NotFound)
            return st;

        CatalogEntry e;
        std::vector<uint8_t> key;
        if (!(st = recordKey(cnid, e, key)))
            return st;
        if (e.folder || e.isDirHardLink())
            return Status::error(Err::Unsupported, "hard links to folders are not supported");
        if (cnid < kFirstUserCatalogNodeID || isMetadataName(e.parentID, e.name) ||
            (pd && e.parentID == pd) || (pdd && e.parentID == pdd))
            return Status::error(Err::Denied, "metadata object");
        CatalogEntry obj = e;
        if (e.isFileHardLink() && !(st = m_vol->resolveHardLink(e, obj)))
            return st;
        if ((obj.bsd.ownerFlags & (kUfImmutable | kUfAppend)) ||
            (obj.bsd.adminFlags & (kSfImmutable | kSfAppend)))
            return Status::error(Err::Denied, "locked (immutable / append-only)");

        CatalogEntry priv;
        if (!(st = ensurePrivateDataFolder(priv)))
            return st;
        const uint32_t date = priv.createDate, now = macNow();
        if (!(st = allocCnid(newLink)))
            return st;

        if (e.isFileHardLink()) {
            // One more link: put it at the head of the chain (as xnu does).
            const std::vector<uint8_t> ikey = catalogKey(obj.parentID, obj.name);
            std::vector<uint8_t> irec;
            if (!(st = getRecord(ikey, irec)))
                return st;
            const bool chain = (obj.flags & kHasLinkChain) != 0;
            const uint32_t first = chain ? be32(irec.data() + kRecFirstLink) : 0;
            if (!(st = insertLinkRecord(newParentID, n, newLink, e.bsd.special, 0, first, chain, date)))
                return st;
            if (chain) {
                if (first && !(st = setLinkNeighbour(first, true, newLink)))
                    return st;
                putBe32(irec.data() + kRecFirstLink, newLink);
            }
            putBe32(irec.data() + kRecSpecial, be32(irec.data() + kRecSpecial) + 1);
            putBe32(irec.data() + kRecAttrMod, now);
            if (!(st = putRecord(ikey, irec)))
                return st;
            ++vh().fileCount;
        } else {
            // First link: the file becomes the inode "iNode<n>" in the private data folder
            // (n = its CNID, like xnu, unless taken), its name becomes a link record, and the
            // new name another one. The inode keeps the CNID: open handles, xattrs and
            // extents overflow records stay valid.
            uint32_t ref = e.cnid;
            uint32_t seed = e.cnid * 2654435761u ^ now;
            for (int tries = 0;; ++tries) {
                CatalogEntry x;
                Status ls = m_vol->lookupExact(priv.cnid, numberedName(kInodePrefix, ref), x);
                if (ls.code == Err::NotFound)
                    break;
                if (!ls)
                    return ls;
                if (tries > 64)
                    return Status::error(Err::Corrupt, "no free iNode name in the private data folder");
                seed = seed * 1664525u + 1013904223u;
                ref = (seed >> 1) | 1u;
            }
            uint32_t other = 0;
            if (!(st = allocCnid(other)))
                return st;
            std::vector<uint8_t> rec;
            if (!(st = getRecord(key, rec)))
                return st;
            putBe16(rec.data() + kRecFlags, uint16_t(be16(rec.data() + kRecFlags) | kHasLinkChain));
            putBe32(rec.data() + kRecFirstLink, newLink);
            putBe32(rec.data() + kRecSpecial, 2);
            putBe32(rec.data() + kRecAttrMod, now);
            if (!(st = moveRecord(e, priv.cnid, numberedName(kInodePrefix, ref), rec)))
                return st;
            if (!(st = insertLinkRecord(e.parentID, e.name, other, ref, newLink, 0, true, date)))
                return st;
            if (!(st = insertLinkRecord(newParentID, n, newLink, ref, 0, other, true, date)))
                return st;
            if (!(st = touchFolder(priv.cnid, 1, 0, now)) || !(st = touchFolder(e.parentID, 0, 0, now)))
                return st;
            vh().fileCount += 2;
        }
        m_vhDirty = true;
        return touchFolder(newParentID, 1, 0, now);
    });
    if (st)
        st = m_vol->getByCnid(newLink, out);
    return st;
}

Status VolumeWriter::rename(uint32_t cnid, uint32_t newParentID, const std::u16string &newName,
                            bool replace)
{
    std::u16string n;
    Status st = normalizeName(newName, n);
    if (!st)
        return st;
    return run("rename", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key;
        Status st = recordKey(cnid, e, key);
        if (!st)
            return st;
        const uint32_t pd = m_vol->privateDataFolder(), pdd = m_vol->privateDirDataFolder();
        if (cnid < kFirstUserCatalogNodeID || isMetadataName(e.parentID, e.name) || cnid == pd ||
            cnid == pdd || (pd && e.parentID == pd) || (pdd && e.parentID == pdd))
            return Status::error(Err::Denied, "metadata object");
        CatalogEntry np;
        if (!(st = m_vol->getByCnid(newParentID, np)))
            return st;
        if (!np.folder)
            return Status::error(Err::NotDir, "");
        if (newParentID == pd || newParentID == pdd)
            return Status::error(Err::Denied, "into a metadata folder");
        if (isMetadataName(newParentID, n))
            return Status::error(Err::Denied, "reserved name");
        if (e.folder) {
            uint32_t p = newParentID;
            for (int guard = 0; p != kRootFolderID && p >= kRootFolderID; ++guard) {
                if (p == cnid || guard > 4096)
                    return Status::error(Err::Invalid, "folder moved into itself");
                CatalogEntry pe;
                if (!(st = m_vol->getByCnid(p, pe)))
                    return st;
                p = pe.parentID;
            }
        }
        const std::vector<uint8_t> nkey = catalogKey(newParentID, n);
        std::vector<uint8_t> trec;
        st = getRecord(nkey, trec);
        if (st) {
            if (trec.size() < 12)
                return Status::error(Err::Corrupt, "short catalog record");
            const int16_t ttype = int16_t(be16(trec.data()));
            const uint32_t tcnid = be32(trec.data() + kRecCnid);
            if (tcnid != cnid) {
                if (!replace)
                    return Status::error(Err::Exists, "");
                if (ttype == kRecFolder)
                    return Status::error(Err::Denied, "target is a folder");
                if (!(st = removeImpl(tcnid, false)))
                    return st;
            }
        } else if (st.code != Err::NotFound) {
            return st;
        }
        std::vector<uint8_t> rec;
        if (!(st = getRecord(key, rec)))
            return st;
        const uint32_t now = macNow();
        putBe32(rec.data() + kRecAttrMod, now);
        BTree &cat = *m_vol->m_catalog;
        if (!(st = cat.remove(key.data(), key.size())))
            return st;
        if (!(st = cat.insert(nkey.data(), nkey.size(), rec.data(), rec.size())))
            return st;
        const std::vector<uint8_t> tkey = catalogKey(cnid, std::u16string());
        const std::vector<uint8_t> thr = threadRecord(e.folder, newParentID, n);
        if (!(st = cat.replace(tkey.data(), tkey.size(), thr.data(), thr.size())))
            return st;
        if (newParentID != e.parentID) {
            if (!(st = touchFolder(e.parentID, -1, e.folder ? -1 : 0, now)))
                return st;
            return touchFolder(newParentID, 1, e.folder ? 1 : 0, now);
        }
        return touchFolder(e.parentID, 0, 0, now);
    });
}

Status VolumeWriter::setVolumeName(const std::u16string &name)
{
    std::u16string n;
    Status st = normalizeName(name, n);
    if (!st)
        return st;
    st = run("set volume name", [&]() -> Status {
        // The volume name is the root folder's name: record key (kRootParentID, name) and
        // the root's thread record (like xnu hfs_rename_volume).
        CatalogEntry root;
        Status st = m_vol->getByCnid(kRootFolderID, root);
        if (!st)
            return st;
        if (!root.folder || root.parentID != kRootParentID)
            return Status::error(Err::Corrupt, "root folder record");
        if (root.name == n)
            return Status::success();
        std::vector<uint8_t> rec;
        if (!(st = getRecord(catalogKey(kRootParentID, root.name), rec)))
            return st;
        putBe32(rec.data() + kRecAttrMod, macNow());
        return moveRecord(root, kRootParentID, n, rec);
    });
    if (st)
        m_vol->m_volumeName = n;
    return st;
}

Status VolumeWriter::createJournalFiles(uint64_t journalBytes, uint32_t &infoBlock,
                                        uint32_t &journalStart)
{
    if (m_journal || m_unjGroup)
        return Status::error(Err::Denied, "journal files: only on an unjournaled volume written directly");
    const uint32_t bs = vh().blockSize;
    if (!journalBytes || journalBytes % bs || journalBytes / bs >= 0xFFFFFFFFull)
        return Status::error(Err::Invalid, fmt("journal of %llu bytes (a multiple of the block size %llu)",
                                               journalBytes, bs));
    const uint32_t jblocks = uint32_t(journalBytes / bs);
    return run("create journal files", [&]() -> Status {
        const std::u16string jn = u".journal", ji = u".journal_info_block";
        for (const std::u16string *n : {&jn, &ji}) {
            std::vector<uint8_t> tmp;
            Status st = getRecord(catalogKey(kRootFolderID, *n), tmp);
            if (st)
                return Status::error(Err::Exists, "/" + toUtf8(*n) + " exists");
            if (st.code != Err::NotFound)
                return st;
        }
        std::vector<ExtentDescriptor> ext;
        Status st = m_alloc.allocate(jblocks + 1, 0, ext, true);
        if (!st)
            return st;
        if (ext.size() != 1 || ext[0].blockCount != jblocks + 1)
            return Status::error(Err::Corrupt, "contiguous allocation returned a fragmented run");
        const uint32_t jib = ext[0].startBlock, jstart = jib + 1;
        uint32_t jnCnid = 0, jiCnid = 0;
        if (!(st = allocCnid(jnCnid)) || !(st = allocCnid(jiCnid)))
            return st;
        const uint32_t now = macNow();
        BTree &cat = *m_vol->m_catalog;
        struct One
        {
            const std::u16string *name;
            uint32_t cnid, start, blocks;
            uint64_t bytes;
        } files[2] = {{&jn, jnCnid, jstart, jblocks, journalBytes}, {&ji, jiCnid, jib, 1, bs}};
        for (const One &f : files) {
            const std::vector<uint8_t> key = catalogKey(kRootFolderID, *f.name);
            const std::vector<uint8_t> rec = journalFileRecord(f.cnid, now, f.start, f.blocks, f.bytes);
            if (!(st = cat.insert(key.data(), key.size(), rec.data(), rec.size())))
                return st;
            const std::vector<uint8_t> tkey = catalogKey(f.cnid, std::u16string());
            const std::vector<uint8_t> thr = threadRecord(false, kRootFolderID, *f.name);
            st = cat.insert(tkey.data(), tkey.size(), thr.data(), thr.size());
            if (st.code == Err::Exists)
                return Status::error(Err::Corrupt, "thread record for new CNID " + std::to_string(f.cnid) +
                                                       " already exists (nextCatalogID wrong?)");
            if (!st)
                return st;
        }
        if (!(st = touchFolder(kRootFolderID, 2, 0, now)))
            return st;
        vh().fileCount += 2;
        m_vhDirty = true;
        infoBlock = jib;
        journalStart = jstart;
        return Status::success();
    });
}

// ---------------------------------------------------------------- forks

namespace {

// Does a cached extent map still describe this fork record?
bool mapMatches(const Fork &f, const ForkData &fd, uint32_t bs)
{
    if (f.mappedSize() != uint64_t(fd.totalBlocks) * bs || fd.logicalSize > f.mappedSize())
        return false;
    const std::vector<ExtentDescriptor> &x = f.extents();
    for (size_t i = 0; i < 8; ++i) {
        const ExtentDescriptor a = i < x.size() ? x[i] : ExtentDescriptor();
        if (a.startBlock != fd.extents[i].startBlock || a.blockCount != fd.extents[i].blockCount)
            return false;
    }
    return true;
}

} // namespace

Status VolumeWriter::forkMap(uint32_t fileID, ForkType type, const ForkData &fd,
                             std::shared_ptr<Fork> &out) const
{
    const uint32_t bs = m_vol->header().blockSize;
    const uint64_t key = vdKey(fileID, type);
    if (fd.extents[7].blockCount) { // only such forks can have overflow records
        std::lock_guard<std::mutex> lock(m_forkMx);
        auto it = m_forkCache.find(key);
        if (it != m_forkCache.end()) {
            if (mapMatches(*it->second, fd, bs)) {
                out = it->second;
                return Status::success();
            }
            m_forkCache.erase(it);
        }
    }
    std::vector<ExtentDescriptor> ext;
    Status st = m_vol->collectExtents(fileID, type, fd, ext);
    if (!st)
        return st;
    out = newMap(ext);
    if (out->extents().size() > 8 && mapMatches(*out, fd, bs)) {
        std::lock_guard<std::mutex> lock(m_forkMx);
        if (m_forkCache.size() >= kForkCacheMax)
            m_forkCache.clear();
        m_forkCache[key] = out;
    }
    return Status::success();
}

std::shared_ptr<Fork> VolumeWriter::newMap(const std::vector<ExtentDescriptor> &ext) const
{
    const uint32_t bs = m_vol->header().blockSize;
    uint64_t mapped = 0;
    for (const ExtentDescriptor &e : ext)
        mapped += e.blockCount;
    return std::make_shared<Fork>(m_txn->direct(), m_offset, bs, mapped * bs, ext);
}

void VolumeWriter::keepMap(uint32_t fileID, ForkType type, const std::shared_ptr<Fork> &map)
{
    const uint64_t key = vdKey(fileID, type);
    std::lock_guard<std::mutex> lock(m_forkMx);
    if (!map || map->extents().size() <= 8) {
        m_forkCache.erase(key);
        return;
    }
    if (m_forkCache.size() >= kForkCacheMax && !m_forkCache.count(key))
        m_forkCache.clear();
    m_forkCache[key] = map;
}

void VolumeWriter::dropForkCache()
{
    std::lock_guard<std::mutex> lock(m_forkMx);
    m_forkCache.clear();
}

Status VolumeWriter::forkExtents(uint32_t fileID, ForkType type, const ForkData &fd,
                                 std::vector<ExtentDescriptor> &out) const
{
    std::shared_ptr<Fork> f;
    Status st = forkMap(fileID, type, fd, f);
    if (st)
        out = f->extents();
    return st;
}

Status VolumeWriter::storeExtents(uint32_t fileID, ForkType type, ForkData &fd,
                                  const std::shared_ptr<Fork> &map, size_t oldCount,
                                  size_t firstChanged)
{
    const std::vector<ExtentDescriptor> &ext = map->extents();
    for (size_t i = 0; i < 8; ++i)
        fd.extents[i] = i < ext.size() ? ext[i] : ExtentDescriptor();
    if (oldCount > 8 || ext.size() > 8) {
        if (fileID == kExtentsFileID && ext.size() > 8)
            return Status::error(Err::NoSpace, "extents overflow file would need more than 8 extents");
        BTree &xt = *m_vol->m_extents;
        // Overflow record r holds ext[8r .. 8r+7] and is keyed by the file block where it
        // starts. Records before the one holding ext[firstChanged] keep their extents and
        // their keys: only the rest is rewritten (growing a fragmented file touches one or
        // two records, not all of them). A change among the in-record extents may move every
        // key: then all are rewritten.
        const size_t from = firstChanged < 8 ? 8 : firstChanged / 8 * 8;
        const uint32_t bs = m_vol->header().blockSize;
        uint32_t fileBlock = uint32_t(map->extentOffset(std::min(from, ext.size())) / bs);
        // drop the old overflow records from there ...
        std::vector<uint8_t> k = extentKey(type, fileID, firstChanged < 8 ? 0 : fileBlock);
        BTree::Iterator it;
        Status st = xt.lowerBound(k.data(), k.size(), it);
        if (!st)
            return st;
        std::vector<std::vector<uint8_t>> old;
        while (it.valid()) {
            const BTree::Rec &r = it.rec();
            if (r.keyLen < 10 || be32(r.key + 2) != fileID || r.key[0] != uint8_t(type))
                break;
            old.emplace_back(r.key, r.key + r.keyLen);
            if (!(st = it.next()))
                return st;
        }
        for (const auto &key : old)
            if (!(st = xt.remove(key.data(), key.size())))
                return st;
        // ... and write the new ones: 8 extents per record, keyed by the first file block.
        for (size_t i = from; i < ext.size(); i += 8) {
            uint8_t data[64] = {};
            uint32_t sum = 0;
            for (size_t j = 0; j < 8 && i + j < ext.size(); ++j) {
                putBe32(data + 8 * j, ext[i + j].startBlock);
                putBe32(data + 8 * j + 4, ext[i + j].blockCount);
                sum += ext[i + j].blockCount;
            }
            std::vector<uint8_t> key = extentKey(type, fileID, fileBlock);
            if (!(st = xt.insert(key.data(), key.size(), data, sizeof data)))
                return st;
            fileBlock += sum;
        }
    }
    keepMap(fileID, type, map);
    return Status::success();
}

// growFork / shrinkFork change the fork's extent map in place (it may be the cached one: see
// m_forkCache): appending to a file with 100 000 extents costs what appending to a file with
// 9 costs. A failure afterwards fails the operation, and reload() drops the changed map.
Status VolumeWriter::growFork(uint32_t fileID, ForkType type, ForkData &fd, uint64_t bytes)
{
    const uint32_t bs = vh().blockSize;
    const uint64_t need = (bytes + bs - 1) / bs;
    if (need <= fd.totalBlocks)
        return Status::success();
    if (need > vh().totalBlocks)
        return Status::error(Err::NoSpace, "file larger than the volume");
    std::shared_ptr<Fork> map;
    Status st = forkMap(fileID, type, fd, map);
    if (!st)
        return st;
    const size_t oldCount = map->extents().size();
    // The last extent and the new ones (the allocator extends the last one when it can).
    std::vector<ExtentDescriptor> tail;
    if (oldCount)
        tail.push_back(map->extents().back());
    const uint32_t hint = tail.empty() ? 0 : tail[0].startBlock + tail[0].blockCount;
    if (!(st = allocate(uint32_t(need - fd.totalBlocks), hint, tail)))
        return st;
    const size_t first = oldCount ? oldCount - 1 : 0;
    map->setTail(first, tail.data(), tail.size());
    fd.totalBlocks = uint32_t(need);
    return storeExtents(fileID, type, fd, map, oldCount, first);
}

Status VolumeWriter::shrinkFork(uint32_t fileID, ForkType type, ForkData &fd, uint32_t keepBlocks)
{
    if (keepBlocks >= fd.totalBlocks)
        return Status::success();
    std::shared_ptr<Fork> map;
    Status st = forkMap(fileID, type, fd, map);
    if (!st)
        return st;
    const uint32_t bs = vh().blockSize;
    const std::vector<ExtentDescriptor> &ext = map->extents();
    const size_t oldCount = ext.size();
    // ext[idx] holds the last block kept; it is cut there, everything after it is freed.
    size_t idx = 0;
    ExtentDescriptor cut;
    if (keepBlocks) {
        idx = map->extentIndex(uint64_t(keepBlocks) * bs - 1);
        if (idx >= oldCount)
            return Status::error(Err::Corrupt, "fork shorter than its block count");
        const uint32_t part = uint32_t(uint64_t(keepBlocks) - map->extentOffset(idx) / bs);
        cut = ExtentDescriptor{ext[idx].startBlock, part};
        if (part < ext[idx].blockCount &&
            !(st = m_alloc.release(ExtentDescriptor{ext[idx].startBlock + part, ext[idx].blockCount - part})))
            return st;
    }
    for (size_t i = keepBlocks ? idx + 1 : 0; i < oldCount; ++i)
        if (!(st = m_alloc.release(ext[i])))
            return st;
    map->setTail(idx, &cut, keepBlocks ? 1 : 0);
    fd.totalBlocks = keepBlocks;
    return storeExtents(fileID, type, fd, map, oldCount, idx);
}

ForkData *VolumeWriter::specialFork(uint32_t fileID)
{
    switch (fileID) {
    case kExtentsFileID: return &vh().extentsFile;
    case kCatalogFileID: return &vh().catalogFile;
    case kAttributesFileID: return &vh().attributesFile;
    default: return nullptr;
    }
}

Status VolumeWriter::growSpecial(uint32_t fileID, uint64_t minSize, std::shared_ptr<Fork> &out)
{
    ForkData *fd = specialFork(fileID);
    const BTree *t = fileID == kExtentsFileID ? m_vol->m_extents.get()
                   : fileID == kCatalogFileID ? m_vol->m_catalog.get()
                                              : m_vol->m_attributes.get();
    if (!fd || !t)
        return Status::error(Err::Invalid, "not a B-tree file");
    const uint64_t bs = vh().blockSize;
    const uint64_t ns = t->header().nodeSize;
    const uint64_t unit = std::max(bs, ns);
    uint64_t clump = std::max<uint64_t>({fd->clumpSize, t->header().clumpSize, unit});
    uint64_t want = std::max(minSize, fd->logicalSize + clump);
    want = (want + unit - 1) / unit * unit;
    const uint64_t inUse = uint64_t(t->header().totalNodes) * ns; // nodes the tree knows
    Status st = growFork(fileID, ForkType::Data, *fd, want);
    if (!st)
        return st;
    fd->logicalSize = want;
    m_vhDirty = true;
    m_altDirty = true;
    std::vector<ExtentDescriptor> ext;
    if (!(st = forkExtents(fileID, ForkType::Data, *fd, ext)))
        return st;
    // New nodes must be zero (fsck: "Unused node is not erased"). Written directly: the
    // blocks are new, nothing references them before this transaction commits, and the
    // journal stays small (a catalog clump can be larger than the whole journal).
    if (want > inUse) {
        Fork zf(m_txn->direct(), m_offset, uint32_t(bs), want, ext);
        if (!(st = zeroRange(zf, inUse, want)))
            return st;
    }
    out = std::make_shared<Fork>(*m_txn, m_offset, uint32_t(bs), fd->logicalSize, std::move(ext));
    return Status::success();
}

Status VolumeWriter::zeroRange(const Fork &f, uint64_t from, uint64_t to)
{
    if (to <= from)
        return Status::success();
    m_stats.dataBytes += to - from;
    return f.zero(from, to - from);
}

uint64_t VolumeWriter::validDataLength(uint32_t cnid, uint64_t size, ForkType type) const
{
    auto it = m_validData.find(vdKey(cnid, type));
    return it == m_validData.end() ? size : std::min(it->second, size);
}

namespace {

ForkData &forkOf(CatalogEntry &e, ForkType t) { return t == ForkType::Data ? e.dataFork : e.resourceFork; }

Status checkForkWritable(const CatalogEntry &e, ForkType t)
{
    if (e.isCompressed())
        return Status::error(Err::Denied, "compressed files are read-only");
    if (t == ForkType::Resource && e.isSymlink())
        return Status::error(Err::Denied, "symlinks have no resource fork to write");
    return Status::success();
}

} // namespace

// ---------------------------------------------------------------- data

Status VolumeWriter::read(uint32_t cnid, uint64_t offset, void *buf, size_t len, size_t *got,
                          ForkType type)
{
    *got = 0;
    CatalogEntry e;
    std::vector<uint8_t> key, rec;
    Status st = loadFile(cnid, e, key, rec);
    if (!st)
        return st;
    if (type == ForkType::Data && e.isCompressed()) {
        StreamPtr s;
        if (!(st = m_vol->openData(e, s)))
            return st;
        return s->read(offset, buf, len, got);
    }
    const ForkData &fd = forkOf(e, type);
    const uint64_t size = fd.logicalSize;
    if (offset >= size || !len)
        return Status::success();
    const size_t n = size_t(std::min<uint64_t>(len, size - offset));
    const uint64_t vdl = validDataLength(e.cnid, size, type);
    size_t real = offset < vdl ? size_t(std::min<uint64_t>(n, vdl - offset)) : 0;
    if (real) {
        std::shared_ptr<Fork> f;
        if (!(st = forkMap(e.cnid, type, fd, f)) || !(st = f->read(offset, buf, real)))
            return st;
    }
    std::memset(static_cast<uint8_t *>(buf) + real, 0, n - real);
    *got = n;
    return Status::success();
}

Status VolumeWriter::write(uint32_t cnid, uint64_t offset, const void *buf, size_t len, ForkType type)
{
    if (!len)
        return Status::success();
    if (offset > (1ull << 62) || len > (1ull << 62) - offset)
        return Status::error(Err::Invalid, "offset too large");
    uint64_t newVdl = 0, newSize = 0;
    uint32_t obj = cnid;
    Status st = run("write", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key, rec;
        Status st = loadFile(cnid, e, key, rec);
        if (!st || !(st = checkForkWritable(e, type)))
            return st;
        obj = e.cnid;
        ForkData fd = forkOf(e, type);
        const uint64_t size = fd.logicalSize, end = offset + len;
        const uint32_t bs = vh().blockSize;
        uint64_t target = end;
        const uint64_t clump = std::max<uint64_t>(m_opt.appendClump, bs);
        if (m_opt.appendClump && end > uint64_t(fd.totalBlocks) * bs && end >= (128u << 10)) {
            // Growing by appends: allocate ahead (Options::appendClump), so that files appended
            // at the same time do not take turns in the roving allocator, one extent per write.
            // Only for files that are already 128 KiB long (small files and logs grow in place
            // as before), and only with plenty of room: a request that fails half way
            // (the extents B-tree needing to grow) cannot be retried, the operation fails.
            // closeFile() trims the surplus.
            const uint64_t ahead = (end + clump - 1) / clump * clump;
            const uint64_t avail = m_alloc.freeBlocks() - m_alloc.heldBlocks();
            const uint64_t extra = (ahead - uint64_t(fd.totalBlocks) * bs) / bs;
            if (avail > extra + vh().totalBlocks / 20)
                target = ahead;
        }
        if (!(st = growFork(obj, type, fd, target)))
            return st;
        fd.logicalSize = std::max(size, end);
        std::shared_ptr<Fork> f;
        if (!(st = forkMap(obj, type, fd, f)))
            return st;
        const uint64_t vdl = validDataLength(obj, size, type);
        if (offset > vdl && !(st = zeroRange(*f, vdl, offset)))
            return st;
        if (!(st = f->write(offset, buf, len)))
            return st;
        m_stats.dataBytes += len;
        newSize = fd.logicalSize;
        newVdl = std::max(vdl, end);
        const uint32_t now = macNow();
        const std::vector<uint8_t> before = rec;
        fd.serialize(rec.data() + forkRecOffset(type));
        if (m_opt.autoTimes) {
            putBe32(rec.data() + kRecContentMod, now);
            putBe32(rec.data() + kRecAttrMod, now);
        }
        if (rec == before) // overwrite inside the file, same second: the record is unchanged
            return Status::success();
        return putRecord(key, rec);
    });
    if (st) {
        if (newVdl >= newSize)
            m_validData.erase(vdKey(obj, type));
        else
            m_validData[vdKey(obj, type)] = newVdl;
    }
    return st;
}

Status VolumeWriter::setSize(uint32_t cnid, uint64_t size, ForkType type)
{
    if (size > (1ull << 62))
        return Status::error(Err::Invalid, "size too large");
    uint64_t vdlAfter = 0;
    bool keepVdl = false;
    uint32_t obj = cnid;
    Status st = run("set size", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key, rec;
        Status st = loadFile(cnid, e, key, rec);
        if (!st || !(st = checkForkWritable(e, type)))
            return st;
        obj = e.cnid;
        ForkData fd = forkOf(e, type);
        const uint64_t old = fd.logicalSize;
        const uint64_t vdl = validDataLength(obj, old, type);
        if (size == old) {
            vdlAfter = vdl;
            keepVdl = vdl < old;
            return Status::success();
        }
        const uint32_t bs = vh().blockSize;
        if (size > old) {
            if (!(st = growFork(obj, type, fd, size)))
                return st;
        } else {
            if (!(st = shrinkFork(obj, type, fd, uint32_t((size + bs - 1) / bs))))
                return st;
        }
        fd.logicalSize = size;
        vdlAfter = std::min(vdl, size);
        keepVdl = vdlAfter < size;
        const uint32_t now = macNow();
        fd.serialize(rec.data() + forkRecOffset(type));
        if (m_opt.autoTimes) {
            putBe32(rec.data() + kRecContentMod, now);
            putBe32(rec.data() + kRecAttrMod, now);
        }
        return putRecord(key, rec);
    });
    if (st) {
        if (keepVdl)
            m_validData[vdKey(obj, type)] = vdlAfter;
        else
            m_validData.erase(vdKey(obj, type));
    }
    return st;
}

Status VolumeWriter::setAllocation(uint32_t cnid, uint64_t bytes, ForkType type)
{
    if (bytes > (1ull << 62))
        return Status::error(Err::Invalid, "size too large");
    bool truncated = false;
    uint32_t obj = cnid;
    Status st = run("set allocation", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key, rec;
        Status st = loadFile(cnid, e, key, rec);
        if (!st || !(st = checkForkWritable(e, type)))
            return st;
        obj = e.cnid;
        ForkData fd = forkOf(e, type);
        const uint32_t bs = vh().blockSize;
        const uint64_t blocks = (bytes + bs - 1) / bs;
        if (blocks == fd.totalBlocks)
            return Status::success();
        if (blocks > fd.totalBlocks) {
            if (!(st = growFork(obj, type, fd, bytes)))
                return st;
        } else {
            if (bytes < fd.logicalSize) { // allocation below the size truncates (NTFS, WinFsp)
                fd.logicalSize = bytes;
                truncated = true;
            }
            if (!(st = shrinkFork(obj, type, fd, uint32_t(blocks))))
                return st;
        }
        fd.serialize(rec.data() + forkRecOffset(type));
        if (truncated && m_opt.autoTimes) {
            const uint32_t now = macNow();
            putBe32(rec.data() + kRecContentMod, now);
            putBe32(rec.data() + kRecAttrMod, now);
        }
        return putRecord(key, rec);
    });
    if (st && truncated) {
        auto it = m_validData.find(vdKey(obj, type));
        if (it != m_validData.end() && it->second >= bytes)
            m_validData.erase(it);
    }
    return st;
}

Status VolumeWriter::finishFile(uint32_t cnid, ForkType type, bool trim)
{
    CatalogEntry e;
    std::vector<uint8_t> key, rec;
    Status st = loadFile(cnid, e, key, rec);
    if (st.code == Err::NotFound) {
        m_validData.erase(vdKey(cnid, type));
        return Status::success();
    }
    if (!st || e.isCompressed())
        return st.code == Err::IsDir ? Status::success() : st;
    const uint32_t obj = e.cnid;
    ForkData fd = forkOf(e, type);
    auto it = m_validData.find(vdKey(obj, type));
    if (it != m_validData.end()) {
        if (it->second < fd.logicalSize) {
            std::shared_ptr<Fork> f;
            if (!(st = forkMap(obj, type, fd, f)) || !(st = zeroRange(*f, it->second, fd.logicalSize)))
                return st;
        }
        m_validData.erase(it);
    }
    const uint32_t bs = vh().blockSize;
    const uint32_t keep = uint32_t((fd.logicalSize + bs - 1) / bs);
    if (trim && fd.totalBlocks > keep) {
        if (!(st = shrinkFork(obj, type, fd, keep)))
            return st;
        fd.serialize(rec.data() + forkRecOffset(type));
        return putRecord(key, rec);
    }
    return Status::success();
}

Status VolumeWriter::closeFile(uint32_t cnid, ForkType type)
{
    return run("close file", [&]() { return finishFile(cnid, type, true); });
}

// ---------------------------------------------------------------- attributes

Status VolumeWriter::setTimes(uint32_t cnid, const Times &t)
{
    if (!t.create && !t.modify && !t.change && !t.access)
        return Status::success();
    return run("set times", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key, rec;
        Status st = recordKey(cnid, e, key);
        if (!st || !(st = getRecord(key, rec)))
            return st;
        if (rec.size() < kFolderRecordSize)
            return Status::error(Err::Corrupt, "catalog record too short");
        if (t.create)
            putBe32(rec.data() + kRecCreate, t.create);
        if (t.modify)
            putBe32(rec.data() + kRecContentMod, t.modify);
        if (t.change)
            putBe32(rec.data() + kRecAttrMod, t.change);
        if (t.access)
            putBe32(rec.data() + kRecAccess, t.access);
        return putRecord(key, rec);
    });
}

Status VolumeWriter::setFlags(uint32_t cnid, int readOnly, int hidden)
{
    if (readOnly < 0 && hidden < 0)
        return Status::success();
    return run("set flags", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key, rec;
        Status st = recordKey(cnid, e, key);
        if (!st || !(st = getRecord(key, rec)))
            return st;
        if (rec.size() < kFolderRecordSize)
            return Status::error(Err::Corrupt, "catalog record too short");
        uint8_t owner = rec[kRecOwnerFlags];
        uint16_t mode = be16(rec.data() + kRecMode);
        if (readOnly >= 0 && !e.folder) {
            if (readOnly) {
                owner = uint8_t(owner | kUfImmutable);
            } else {
                owner = uint8_t(owner & ~kUfImmutable);
                rec[kRecAdminFlags] = uint8_t(rec[kRecAdminFlags] & ~kSfImmutable);
                if (mode && !(mode & 0222))
                    mode = uint16_t(mode | 0200);
            }
        }
        if (hidden >= 0) {
            if (hidden) {
                owner = uint8_t(owner | kUfHidden);
            } else {
                owner = uint8_t(owner & ~kUfHidden);
                uint16_t ff = be16(rec.data() + kRecUserInfo + 8);
                putBe16(rec.data() + kRecUserInfo + 8, uint16_t(ff & ~kFinderIsInvisible));
            }
        }
        rec[kRecOwnerFlags] = owner;
        putBe16(rec.data() + kRecMode, mode);
        putBe32(rec.data() + kRecAttrMod, macNow());
        return putRecord(key, rec);
    });
}

Status VolumeWriter::setRecordFlag(uint32_t cnid, uint16_t set, uint16_t clear)
{
    CatalogEntry e;
    std::vector<uint8_t> key, rec;
    Status st = recordKey(cnid, e, key);
    if (!st || !(st = getRecord(key, rec)))
        return st;
    const uint16_t flags = be16(rec.data() + kRecFlags);
    putBe16(rec.data() + kRecFlags, uint16_t((flags | set) & ~clear));
    putBe32(rec.data() + kRecAttrMod, macNow());
    return putRecord(key, rec);
}

Status VolumeWriter::setFinderInfo(uint32_t cnid, const uint8_t info[32])
{
    Status st = resolveData(cnid);
    if (!st)
        return st;
    return run("set finder info", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key, rec;
        Status st = recordKey(cnid, e, key);
        if (!st || !(st = getRecord(key, rec)))
            return st;
        if (rec.size() < kFolderRecordSize)
            return Status::error(Err::Corrupt, "catalog record too short");
        if (e.isSymlink())
            return Status::error(Err::Denied, "the Finder info of a symlink marks it as a symlink");
        uint8_t fi[32];
        std::memcpy(fi, info, 32);
        if (!e.folder) {
            const uint32_t type = be32(fi), creator = be32(fi + 4);
            if ((type == kHardLinkFileType && creator == kHfsPlusCreator) ||
                (type == kSymLinkFileType && creator == kSymLinkCreator) ||
                (type == kDirHardLinkType && creator == kDirHardLinkCreator))
                return Status::error(Err::Denied, "type/creator reserved for links");
            // Linux stamps '????' type/creator; a zeroed copy of it (what AFP_AfpInfo shows)
            // writes back as it was.
            static const uint8_t zero8[8] = {}, unknown[] = "????????";
            if (std::memcmp(fi, zero8, 8) == 0 && std::memcmp(rec.data() + kRecUserInfo, unknown, 8) == 0)
                std::memcpy(fi, unknown, 8);
        }
        // Kept from the record: what com.apple.FinderInfo hides (document id / date added,
        // write generation counter).
        std::memcpy(fi + 16, rec.data() + kRecFinderInfo, 8);
        std::memcpy(fi + 28, rec.data() + kRecFinderInfo + 12, 4);
        std::memcpy(rec.data() + kRecUserInfo, fi, 16);
        std::memcpy(rec.data() + kRecFinderInfo, fi + 16, 16);
        putBe32(rec.data() + kRecAttrMod, macNow());
        return putRecord(key, rec);
    });
}

// ---------------------------------------------------------------- extended attributes

size_t VolumeWriter::maxInlineXattr() const
{
    // xnu getmaxinlineattrsize(): half a node minus the largest key and the record header
    // (3802 bytes with 8 KiB nodes, 1754 with 4 KiB).
    const long ns = m_vol->m_attributes ? long(m_vol->m_attributes->header().nodeSize) : 0;
    long m = (ns - 14 - 3 * 2) / 2 - 268 - (18 - 2);
    return m > 0 ? size_t(m) & ~size_t(1) : 0;
}

Status VolumeWriter::ensureAttributesTree()
{
    if (m_vol->m_attributes)
        return Status::success();
    if (vh().attributesFile.logicalSize)
        return Status::error(Err::Corrupt, "the attributes B-tree is unusable (fsck needed)");
    // Like the attributes file newfs_hfs / macOS make: 8 KiB nodes, big keys, variable-length
    // index keys. 32 nodes to start with; it grows by clumps like the other B-trees.
    const uint32_t bs = vh().blockSize;
    const uint32_t ns = 8192;
    const uint64_t unit = std::max<uint64_t>(bs, ns);
    const uint64_t bytes = (uint64_t(ns) * 32 + unit - 1) / unit * unit;
    const uint32_t nodes = uint32_t(bytes / ns);
    ForkData fd;
    std::vector<ExtentDescriptor> ext;
    Status st = allocate(uint32_t(bytes / bs), 0, ext);
    if (!st)
        return st;
    fd.logicalSize = bytes;
    fd.clumpSize = uint32_t(bytes);
    fd.totalBlocks = uint32_t(bytes / bs);
    if (!(st = storeExtents(kAttributesFileID, ForkType::Data, fd, newMap(ext), 0)))
        return st;
    // Free nodes zeroed directly (as growSpecial does); the header node goes through the
    // transaction (journal).
    Fork zf(m_txn->direct(), m_offset, bs, bytes, ext);
    if (!(st = zeroRange(zf, 0, bytes)))
        return st;
    std::vector<uint8_t> node(ns, 0);
    uint8_t *d = node.data();
    d[8] = uint8_t(kNodeHeader);
    putBe16(d + 10, 3);
    BTreeHeader h;
    h.nodeSize = uint16_t(ns);
    h.maxKeyLength = 266; // kHFSPlusAttrKeyMaximumLength
    h.totalNodes = nodes;
    h.freeNodes = nodes - 1;
    h.clumpSize = uint32_t(bytes);
    h.attributes = kBTBigKeysMask | kBTVariableIndexKeysMask;
    h.serialize(d + 14);
    const uint16_t mapLen = uint16_t(ns - 256);
    putBe16(d + ns - 2, 14);
    putBe16(d + ns - 4, 120);
    putBe16(d + ns - 6, 248);
    putBe16(d + ns - 8, uint16_t(248 + mapLen));
    d[248] = 0x80; // the header node itself
    Fork tf(*m_txn, m_offset, bs, bytes, ext);
    if (!(st = tf.write(0, node.data(), node.size())))
        return st;
    // The header node must reach the disk before the volume header that points at it.
    m_txn->markFresh(m_offset + uint64_t(ext[0].startBlock) * bs, node.size());
    vh().attributesFile = fd;
    m_vhDirty = true;
    m_altDirty = true;
    if (!(st = m_vol->openAttributes(m_opt.volume)))
        return st;
    hookTrees();
    return Status::success();
}

Status VolumeWriter::hasXattrs(uint32_t cnid, bool &any) const
{
    any = false;
    const BTree *at = m_vol->m_attributes.get();
    if (!at)
        return Status::success();
    const std::vector<uint8_t> k = attrKey(cnid, 0, std::u16string());
    BTree::Iterator it;
    Status st = at->lowerBound(k.data(), k.size(), it);
    if (st)
        any = it.valid() && it.rec().keyLen >= 12 && be32(it.rec().key + 2) == cnid;
    return st;
}

Status VolumeWriter::removeOneXattr(uint32_t cnid, const std::u16string &name, bool &found)
{
    found = false;
    BTree *at = m_vol->m_attributes.get();
    if (!at)
        return Status::success();
    const std::vector<uint8_t> k = attrKey(cnid, 0, name);
    BTree::Iterator it;
    Status st = at->lowerBound(k.data(), k.size(), it);
    if (!st)
        return st;
    std::vector<std::vector<uint8_t>> keys;
    std::vector<ExtentDescriptor> ext;
    std::u16string n;
    // The fork record and its extents records (startBlock > 0) sort together.
    while (it.valid()) {
        const BTree::Rec &r = it.rec();
        if (r.keyLen < 12 || be32(r.key + 2) != cnid)
            break;
        if (!attrKeyName(r, n))
            return Status::error(Err::Corrupt, "attributes: malformed key");
        if (n != name)
            break;
        if (r.dataLen < 4)
            return Status::error(Err::Corrupt, "attributes: record without type");
        attrRecordExtents(r, ext);
        for (const auto &e : ext)
            if (!(st = m_alloc.release(e)))
                return st;
        keys.emplace_back(r.key, r.key + r.keyLen);
        if (!(st = it.next()))
            return st;
    }
    for (const auto &key : keys)
        if (!(st = at->remove(key.data(), key.size())))
            return st;
    found = !keys.empty();
    return Status::success();
}

namespace {

Status checkXattrName(const std::u16string &name)
{
    if (name.empty() || name.size() > 127)
        return Status::error(Err::Invalid, "attribute name length " + std::to_string(name.size()) +
                                               " (1..127)");
    if (reservedXattr(name))
        return Status::error(Err::Denied, "reserved attribute " + toUtf8(name));
    return Status::success();
}

} // namespace

Status VolumeWriter::setXattr(uint32_t cnid, const std::u16string &name, const void *data,
                              size_t len, XattrMode mode)
{
    Status st = checkXattrName(name);
    if (!st)
        return st;
    if (len > kMaxXattrSize)
        return Status::error(Err::NoSpace, "attribute value above " +
                                               std::to_string(kMaxXattrSize >> 20) + " MiB");
    if (!(st = resolveData(cnid)))
        return st;
    return run("set xattr", [&]() -> Status {
        CatalogEntry e;
        std::vector<uint8_t> key;
        Status st = recordKey(cnid, e, key);
        if (!st)
            return st;
        if ((cnid < kFirstUserCatalogNodeID && cnid != kRootFolderID) ||
            cnid == m_vol->privateDataFolder() || cnid == m_vol->privateDirDataFolder() ||
            isMetadataName(e.parentID, e.name))
            return Status::error(Err::Denied, "metadata object");
        if (!(st = ensureAttributesTree()))
            return st;
        bool found = false;
        if (!(st = removeOneXattr(cnid, name, found)))
            return st;
        if (found && mode == XattrMode::Create)
            return Status::error(Err::Exists, "attribute " + toUtf8(name));
        if (!found && mode == XattrMode::Replace)
            return Status::error(Err::NotFound, "attribute " + toUtf8(name));
        BTree &at = *m_vol->m_attributes;
        const std::vector<uint8_t> k = attrKey(cnid, 0, name);
        const size_t inlineRec = 16 + len + (len & 1);
        if (len <= maxInlineXattr() && 2 + k.size() + inlineRec <= at.maxRecordSize()) {
            std::vector<uint8_t> rec(inlineRec, 0);
            putBe32(rec.data(), kAttrInlineData);
            putBe32(rec.data() + 12, uint32_t(len));
            if (len)
                std::memcpy(rec.data() + 16, data, len);
            if (!(st = at.insert(k.data(), k.size(), rec.data(), rec.size())))
                return st;
        } else {
            // Fork data: blocks written directly (like file data), before the records that
            // reference them are committed. The first 8 extents in the fork record, the rest
            // in extents records keyed by their first block (xnu write_attr_data layout).
            const uint32_t bs = vh().blockSize;
            const uint64_t blocks = (uint64_t(len) + bs - 1) / bs;
            std::vector<ExtentDescriptor> ext;
            if (!(st = allocate(uint32_t(blocks), 0, ext)))
                return st;
            Fork f(m_txn->direct(), m_offset, bs, blocks * bs, ext);
            if (!(st = f.write(0, data, len)) || !(st = zeroRange(f, len, blocks * bs)))
                return st;
            m_stats.dataBytes += len;
            ForkData fd;
            fd.logicalSize = len;
            fd.totalBlocks = uint32_t(blocks);
            for (size_t i = 0; i < 8 && i < ext.size(); ++i)
                fd.extents[i] = ext[i];
            std::vector<uint8_t> rec(88, 0);
            putBe32(rec.data(), kAttrForkData);
            fd.serialize(rec.data() + 8);
            if (!(st = at.insert(k.data(), k.size(), rec.data(), rec.size())))
                return st;
            uint32_t fileBlock = 0;
            for (size_t i = 0; i < 8 && i < ext.size(); ++i)
                fileBlock += ext[i].blockCount;
            for (size_t i = 8; i < ext.size(); i += 8) {
                std::vector<uint8_t> xr(72, 0);
                putBe32(xr.data(), kAttrExtents);
                uint32_t sum = 0;
                for (size_t j = 0; j < 8 && i + j < ext.size(); ++j) {
                    putBe32(xr.data() + 8 + 8 * j, ext[i + j].startBlock);
                    putBe32(xr.data() + 12 + 8 * j, ext[i + j].blockCount);
                    sum += ext[i + j].blockCount;
                }
                const std::vector<uint8_t> xk = attrKey(cnid, fileBlock, name);
                if (!(st = at.insert(xk.data(), xk.size(), xr.data(), xr.size())))
                    return st;
                fileBlock += sum;
            }
        }
        return setRecordFlag(cnid, kHasAttributes, 0);
    });
}

Status VolumeWriter::removeXattr(uint32_t cnid, const std::u16string &name)
{
    Status st = checkXattrName(name);
    if (!st)
        return st;
    if (!(st = resolveData(cnid)))
        return st;
    return run("remove xattr", [&]() -> Status {
        bool found = false, any = false;
        Status st = removeOneXattr(cnid, name, found);
        if (!st)
            return st;
        if (!found)
            return Status::error(Err::NotFound, "attribute " + toUtf8(name));
        if (!(st = hasXattrs(cnid, any)))
            return st;
        return setRecordFlag(cnid, 0, any ? 0 : kHasAttributes);
    });
}

} // namespace hfs
