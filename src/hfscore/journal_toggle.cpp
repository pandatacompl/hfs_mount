// Journal on / off for an existing volume: see journal_toggle.h.
#include "journal_toggle.h"

#include <algorithm>
#include <cstdio>
#include <memory>
#include <vector>

#include "allocator.h"
#include "endian.h"
#include "format.h"
#include "hfs_format.h"
#include "hfs_probe.h"
#include "journal.h"
#include "journal_write.h"
#include "unicode.h"
#include "volume_write.h"

namespace hfs {

namespace {

constexpr uint16_t kSigHfsPlus = 0x482B, kSigHfsx = 0x4858;

std::string fmt(const char *f, unsigned long long a, unsigned long long b = 0)
{
    char m[192];
    std::snprintf(m, sizeof m, f, a, b);
    return m;
}

Status flushDev(BlockDevice &dev)
{
    if (!dev.flush())
        return Status::error(Err::Io, "device flush failed", dev.lastError());
    return Status::success();
}

// Writes the header copies: alternate (1024 bytes before the volume end), the partition-end
// copy if there is one (another sector that holds a volume header signature), flush, then
// the primary one, flush. A cut in between leaves the old primary header, which wins.
Status writeHeaderCopies(BlockDevice &dev, uint64_t off, uint64_t areaSize, const VolumeHeader &vh)
{
    uint8_t b[512];
    vh.serialize(b);
    const uint64_t alt = off + uint64_t(vh.totalBlocks) * vh.blockSize - 1024;
    if (alt + 512 <= dev.size() && !dev.writeAt(alt, b, sizeof b))
        return Status::error(Err::Io, "alternate volume header write failed", dev.lastError());
    if (areaSize >= 2048) {
        const uint64_t alt2 = off + areaSize - 1024;
        uint8_t sig[2];
        if (alt2 != alt && alt2 + 512 <= dev.size() && dev.readAt(alt2, sig, 2) &&
            (be16(sig) == kSigHfsPlus || be16(sig) == kSigHfsx) && !dev.writeAt(alt2, b, sizeof b))
            return Status::error(Err::Io, "partition-end volume header write failed", dev.lastError());
    }
    Status st = flushDev(dev);
    if (!st)
        return st;
    if (!dev.writeAt(off + 1024, b, sizeof b))
        return Status::error(Err::Io, "volume header write failed", dev.lastError());
    return flushDev(dev);
}

Status readPrimary(BlockDevice &dev, uint64_t off, VolumeHeader &vh)
{
    uint8_t b[512];
    if (!dev.readAt(off + 1024, b, sizeof b))
        return Status::error(Err::Io, "cannot read the volume header", dev.lastError());
    vh.parse(b);
    if (!((vh.signature == kSigHfsPlus && vh.version == 4) || (vh.signature == kSigHfsx && vh.version == 5)))
        return Status::error(Err::Corrupt, "no HFS+/HFSX volume header");
    return Status::success();
}

// The volume must be writable as a whole: primary header intact, not locked.
Status checkWritable(BlockDevice &dev, uint64_t off, const VolumeOptions &vo,
                     std::unique_ptr<Volume> &v)
{
    Status st = Volume::open(dev, off, v, vo);
    if (!st)
        return st;
    const VolumeHeader &h = v->header();
    if (v->usedAlternateHeader())
        return Status::error(Err::Denied, "primary volume header is damaged (repair needed)");
    if (h.attributes & (kVolHardwareLock | kVolSoftwareLock))
        return Status::error(Err::Denied, "volume is locked");
    if (off + uint64_t(h.totalBlocks) * h.blockSize > dev.size())
        return Status::error(Err::Denied, "volume extends beyond the device end");
    return Status::success();
}

Status notClean(const VolumeHealth &h)
{
    return Status::error(Err::Denied, "volume is not clean (" + h.describe() + ")");
}

// An existing journal file: one data extent covering it, type 'jrnl' / 'hfs+'.
bool journalFileOk(const CatalogEntry &e, uint32_t bs, uint32_t total, std::string &why)
{
    const ForkData &fd = e.dataFork;
    if (e.folder) {
        why = "is a folder";
        return false;
    }
    if (e.fileType() != fourcc('j', 'r', 'n', 'l') || e.creator() != kHfsPlusCreator) {
        why = "is not a journal file (type/creator)";
        return false;
    }
    if (!fd.totalBlocks || fd.extents[0].blockCount != fd.totalBlocks || fd.extents[1].blockCount) {
        why = "is not one contiguous extent";
        return false;
    }
    if (uint64_t(fd.extents[0].startBlock) + fd.totalBlocks > total) {
        why = "lies outside the volume";
        return false;
    }
    if (!fd.logicalSize || fd.logicalSize > uint64_t(fd.totalBlocks) * bs) {
        why = fmt("has logical size %llu for %llu blocks", fd.logicalSize, fd.totalBlocks);
        return false;
    }
    if (e.resourceFork.totalBlocks) {
        why = "has a resource fork";
        return false;
    }
    return true;
}

// Where the existing journal files lie: after the volume header area, before the alternate
// header, every block marked in the bitmap, the two files not overlapping each other. The
// writes of enableJournal (journal zeroed, info block) go there raw.
bool journalPlacementOk(const Allocator &a, const CatalogEntry &je, const CatalogEntry &ie,
                        uint32_t bs, uint32_t total, std::string &why)
{
    const uint32_t lo = (1536 + bs - 1) / bs, tail = (1024 + bs - 1) / bs;
    if (total <= lo + tail) {
        why = "the volume is too small";
        return false;
    }
    const uint32_t hi = total - tail;
    const CatalogEntry *files[2] = {&je, &ie};
    const char *names[2] = {"/.journal", "/.journal_info_block"};
    uint64_t first[2], end[2];
    for (int i = 0; i < 2; ++i) {
        const ExtentDescriptor &x = files[i]->dataFork.extents[0];
        first[i] = x.startBlock;
        end[i] = uint64_t(x.startBlock) + x.blockCount;
        if (first[i] < lo || end[i] > hi) {
            why = std::string(names[i]) + " lies in the volume header area or past the data area";
            return false;
        }
        for (uint64_t b = first[i]; b < end[i]; ++b)
            if (!a.inUse(uint32_t(b))) {
                why = std::string(names[i]) + " is not marked in the allocation bitmap";
                return false;
            }
    }
    if (first[0] < end[1] && first[1] < end[0]) {
        why = "/.journal and /.journal_info_block overlap";
        return false;
    }
    return true;
}

} // namespace

std::string JournalToggleResult::describe() const
{
    if (already)
        return "nothing to do: the volume already is in that state";
    std::string s;
    if (journalBytes)
        s = fmt("journal %llu bytes at volume offset %llu", journalBytes, journalOffset) +
            fmt(", info block %llu", infoBlock) +
            (reused ? " (existing journal files)" : created ? " (new journal files)" : "");
    return s;
}

Status disableJournal(BlockDevice &dev, uint64_t off, const JournalToggleOptions &opt,
                      JournalToggleResult &out)
{
    out = JournalToggleResult();
    if (!opt.dryRun && dev.readOnly())
        return Status::error(Err::Denied, "device is open read-only");
    VolumeHealth h;
    Status st = assessVolume(dev, off, h);
    if (!st)
        return st;
    if (!h.journaled) {
        out.already = true;
        return Status::success();
    }
    if (h.journal == JournalState::Pending)
        return Status::error(Err::Denied, "the journal holds unreplayed transactions: replay it first");
    if (h.journal == JournalState::External)
        return Status::error(Err::Unsupported, "journal on another device");
    if (h.journal == JournalState::Invalid)
        return Status::error(Err::Denied, "the journal is damaged (" + h.problem + "): repair the volume first");
    if (!h.clean())
        return notClean(h);
    std::unique_ptr<Volume> v;
    if (!(st = checkWritable(dev, off, opt.volume, v)))
        return st;
    out.infoBlock = h.info.infoBlock;
    out.journalOffset = h.info.offset;
    out.journalBytes = h.info.size;
    v.reset();
    if (opt.dryRun)
        return Status::success();

    VolumeHeader vh;
    if (!(st = readPrimary(dev, off, vh)))
        return st;
    // Like the kernel call HFS_DISABLE_JOURNALING: the bit goes, journalInfoBlock and the files
    // stay. (macOS diskutil disableJournal then deletes the files via hfs.util; we keep them so
    // that enableJournal can reuse them. The space, up to 512 MiB, is freed only by enabling the
    // journal again or on a Mac.)
    vh.attributes &= ~uint32_t(kVolJournaled);
    vh.lastMountedVersion = kMountVersion10;
    vh.modifyDate = macNow();
    ++vh.writeCount;
    if (!(st = writeHeaderCopies(dev, off, opt.volume.areaSize, vh)))
        return st;
    out.changed = true;
    return Status::success();
}

Status enableJournal(BlockDevice &dev, uint64_t off, const JournalToggleOptions &opt,
                     JournalToggleResult &out)
{
    out = JournalToggleResult();
    if (!opt.dryRun && dev.readOnly())
        return Status::error(Err::Denied, "device is open read-only");
    VolumeHealth h;
    Status st = assessVolume(dev, off, h);
    if (!st)
        return st;
    if (h.journaled) {
        out.already = true;
        return Status::success();
    }
    if (!h.clean())
        return notClean(h);
    std::unique_ptr<Volume> v;
    if (!(st = checkWritable(dev, off, opt.volume, v)))
        return st;
    const VolumeHeader vh0 = v->header();
    const uint32_t bs = vh0.blockSize;
    const uint32_t jhdr = std::max<uint32_t>(512, dev.sectorSize());
    if (bs < jhdr)
        return Status::error(Err::Unsupported, fmt("allocation block (%llu) smaller than the journal "
                                                   "block (%llu)", bs, jhdr));

    // Journal files left by an earlier journal (disableJournal keeps them).
    CatalogEntry je, ie;
    Status sj = v->lookupExact(kRootFolderID, u".journal", je);
    Status si = v->lookupExact(kRootFolderID, u".journal_info_block", ie);
    for (const Status *s : {&sj, &si})
        if (!*s && s->code != Err::NotFound)
            return *s;
    uint32_t jib = 0, jstart = 0;
    uint64_t jbytes = 0;
    if (sj || si) {
        std::string why;
        // `pandata-hfsmount repair` does not treat a lone file as damage on an unjournaled volume, and
        // rm / mv refuse these names: the file has to be removed or renamed with another tool.
        if (!sj || !si)
            return Status::error(Err::Corrupt,
                                 std::string("only one of the journal files exists (") +
                                     (sj ? "/.journal" : "/.journal_info_block") +
                                     "): it is in the way. Rename or remove it with another tool "
                                     "(pandata-hfsmount repair does not change it), then enable the journal "
                                     "again: the journal files are created anew");
        if (!journalFileOk(je, bs, vh0.totalBlocks, why))
            return Status::error(Err::Corrupt, "/.journal " + why);
        if (!journalFileOk(ie, bs, vh0.totalBlocks, why))
            return Status::error(Err::Corrupt, "/.journal_info_block " + why);
        {
            std::shared_ptr<Fork> af;
            Allocator a;
            if (!(st = v->openFork(kAllocationFileID, ForkType::Data, vh0.allocationFile, af)) ||
                !(st = a.load(*af, vh0.totalBlocks, vh0.nextAllocation)))
                return st;
            if (!journalPlacementOk(a, je, ie, bs, vh0.totalBlocks, why))
                return Status::error(Err::Corrupt, "existing journal files: " + why);
        }
        jbytes = je.dataFork.logicalSize / jhdr * jhdr;
        if (!(st = checkJournalSize(jbytes, dev.sectorSize())))
            return Status::error(st.code, "existing /.journal: " + st.msg);
        if (opt.journalSize) {
            const uint64_t want = (opt.journalSize + bs - 1) / bs * bs;
            if (want != je.dataFork.logicalSize)
                return Status::error(Err::Invalid,
                                     fmt("the volume keeps a journal file of %llu bytes from an earlier "
                                         "journal; its size cannot be changed (%llu asked)",
                                         je.dataFork.logicalSize, want));
        }
        jib = ie.dataFork.extents[0].startBlock;
        jstart = je.dataFork.extents[0].startBlock;
        out.reused = true;
    } else {
        jbytes = opt.journalSize ? opt.journalSize : defaultJournalSize(uint64_t(vh0.totalBlocks) * bs);
        jbytes = (jbytes + bs - 1) / bs * bs;
        if (!(st = checkJournalSize(jbytes, dev.sectorSize())))
            return st;
        if (jbytes / bs + 1 > vh0.freeBlocks)
            return Status::error(Err::NoSpace, fmt("journal needs %llu blocks, %llu free",
                                                   jbytes / bs + 1, vh0.freeBlocks));
        // Where it would go (VolumeWriter allocates the same way: one run from the roving
        // pointer, first fit).
        std::shared_ptr<Fork> af;
        Allocator a;
        std::vector<ExtentDescriptor> ext;
        if (!(st = v->openFork(kAllocationFileID, ForkType::Data, vh0.allocationFile, af)) ||
            !(st = a.load(*af, vh0.totalBlocks, vh0.nextAllocation)))
            return st;
        if (!(st = a.allocate(uint32_t(jbytes / bs + 1), 0, ext, true)))
            return Status::error(Err::NoSpace, fmt("no contiguous free space for the journal (%llu "
                                                   "blocks of %llu bytes)", jbytes / bs + 1, bs));
        jib = ext[0].startBlock;
        jstart = jib + 1;
        out.created = true;
    }
    v.reset();
    out.infoBlock = jib;
    out.journalOffset = uint64_t(jstart) * bs;
    out.journalBytes = jbytes;
    if (opt.dryRun)
        return Status::success();

    // 1. The files (one unjournaled transaction; the volume is closed cleanly again).
    if (out.created) {
        VolumeWriter::Options wo;
        wo.volume = opt.volume;
        std::unique_ptr<VolumeWriter> w;
        if (!(st = VolumeWriter::open(dev, off, wo, w)))
            return st;
        uint32_t ib = 0, js = 0;
        st = w->createJournalFiles(jbytes, ib, js);
        Status cs = w->close();
        if (!st)
            return Status::error(st.code, "creating the journal files: " + st.msg, st.win32);
        if (!cs)
            return Status::error(cs.code, "closing the volume: " + cs.msg, cs.win32);
        jib = ib;
        jstart = js;
        out.infoBlock = jib;
        out.journalOffset = uint64_t(jstart) * bs;
    }

    // 2. Journal zeroed (no stale transaction can follow the new header), info block.
    {
        std::vector<uint8_t> zero(size_t(std::min<uint64_t>(jbytes, 1u << 20)), 0);
        for (uint64_t done = 0; done < jbytes;) {
            const size_t k = size_t(std::min<uint64_t>(zero.size(), jbytes - done));
            if (!dev.writeAt(off + out.journalOffset + done, zero.data(), k))
                return Status::error(Err::Io, "journal write failed", dev.lastError());
            done += k;
        }
        std::vector<uint8_t> ib(bs, 0);
        putBe32(ib.data(), kJIJournalInFS | kJIJournalNeedInit);
        putBe64(ib.data() + 36, out.journalOffset);
        putBe64(ib.data() + 44, jbytes);
        if (!dev.writeAt(off + uint64_t(jib) * bs, ib.data(), ib.size()))
            return Status::error(Err::Io, "journal info block write failed", dev.lastError());
        if (!(st = flushDev(dev)))
            return st;
    }

    // 3. Volume header copies: journaled, info block.
    VolumeHeader vh;
    if (!(st = readPrimary(dev, off, vh)))
        return st;
    if ((vh.attributes & kVolJournaled) || !(vh.attributes & kVolUnmounted))
        return Status::error(Err::Denied, "the volume header changed meanwhile");
    vh.attributes |= kVolJournaled;
    vh.journalInfoBlock = jib;
    vh.lastMountedVersion = kMountVersion10;
    vh.modifyDate = macNow();
    ++vh.writeCount;
    if (!(st = writeHeaderCopies(dev, off, opt.volume.areaSize, vh)))
        return st;

    // 4. The journal itself: header written, kJIJournalNeedInit cleared (xnu journal_create()).
    std::unique_ptr<JournalWriter> j;
    if (!(st = JournalWriter::open(dev, off, j)))
        return Status::error(st.code, "journal initialization: " + st.msg +
                                          " (the volume is journaled; the journal is initialized at "
                                          "the next mount)",
                             st.win32);
    out.changed = true;
    return Status::success();
}

} // namespace hfs
