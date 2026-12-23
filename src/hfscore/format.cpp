// Formatting (stage 8a): newfs_hfs layout, see format.h. Record layouts: TN1150; values that
// newfs writes and TN1150 leaves open (journal file types, B-tree attributes, map record size,
// dates) were read from volumes made by mkfs.hfsplus and by macOS (docs/stage8a.md).
#include "format.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <vector>
#include <windows.h>

#include "endian.h"
#include "hfs_format.h"
#include "hfs_probe.h"
#include "journal.h"
#include "journal_write.h"
#include "unicode.h"

namespace hfs {

namespace {

constexpr uint64_t kMiB = 1ull << 20;
constexpr uint64_t kGiB = 1ull << 30;
constexpr uint64_t kMinVolume = 512 * 1024;   // newfs_hfs kMinHFSPlusVolumeSize
constexpr uint32_t kUnusedNodeFix = 0x80000000u; // kHFSUnusedNodeFixMask: unused B-tree nodes are zero

// newfs_hfs clumptbl (MiB): attributes, catalog, extents B-tree clump size by volume size
// (row 0: 1 GiB, each row doubles).
const uint32_t kClumpTable[][3] = {
    {4, 4, 4},       {6, 6, 4},       {8, 8, 4},       {11, 11, 5},     {64, 32, 5},
    {84, 49, 6},     {111, 74, 7},    {147, 111, 8},   {194, 169, 9},   {256, 256, 11},
    {294, 294, 14},  {338, 338, 16},  {388, 388, 20},  {446, 446, 25},  {512, 512, 32},
};

// newfs_hfs CalcHFSPlusBTreeClumpSize(); column 0 attributes, 1 catalog, 2 extents.
uint64_t btreeClump(uint64_t sectors, uint32_t blockSize, uint32_t nodeSize, int column)
{
    const uint64_t mod = std::max(nodeSize, blockSize);
    uint64_t clump;
    if (sectors < 0x200000) { // below 1 GiB: 0.8% of the volume
        clump = sectors << 2;
        if (clump < 8ull * nodeSize)
            clump = 8ull * nodeSize;
    } else {
        int i = 0;
        for (uint64_t s = sectors >> 22; s && i < 11; ++i, s >>= 1) {
        }
        clump = uint64_t(kClumpTable[i][column]) * kMiB;
    }
    clump = clump / mod * mod;
    return clump ? clump : mod;
}

uint64_t roundUp(uint64_t v, uint64_t m) { return (v + m - 1) / m * m; }

std::string fmt(const char *f, unsigned long long a, unsigned long long b = 0)
{
    char m[192];
    std::snprintf(m, sizeof m, f, a, b);
    return m;
}

std::string sizeText(uint64_t b)
{
    char m[64];
    if (b >= kGiB)
        std::snprintf(m, sizeof m, "%.2f GiB", double(b) / double(kGiB));
    else if (b >= kMiB)
        std::snprintf(m, sizeof m, "%.2f MiB", double(b) / double(kMiB));
    else
        std::snprintf(m, sizeof m, "%llu KiB", (unsigned long long)(b >> 10));
    return m;
}

uint64_t mix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

uint64_t randomUuid()
{
    // Not security relevant: a volume identifier (macOS reads it as the volume UUID seed).
    LARGE_INTEGER q;
    QueryPerformanceCounter(&q);
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t x = mix64(uint64_t(q.QuadPart));
    x = mix64(x ^ ((uint64_t(ft.dwHighDateTime) << 32) | ft.dwLowDateTime));
    x = mix64(x ^ GetCurrentProcessId() ^ (uint64_t(uintptr_t(&q)) << 16));
    if (uint32_t(x) == 0 || uint32_t(x >> 32) == 0)
        x |= 0x0000000100000001ull;
    return x;
}

int32_t localOffset(uint32_t macTime)
{
    time_t t = time_t(macToUnix(macTime));
    struct tm l;
    if (localtime_s(&l, &t))
        return 0;
    const time_t asUtc = _mkgmtime(&l);
    return asUtc == time_t(-1) ? 0 : int32_t(asUtc - t);
}

// ---- writing helpers

struct Writer
{
    BlockDevice &dev;
    uint64_t base;
    uint64_t total;
    uint64_t done = 0;
    const std::function<void(uint64_t, uint64_t)> &progress;
    std::vector<uint8_t> zeros = std::vector<uint8_t>(kMiB, 0);

    Status write(uint64_t off, const void *p, size_t n, const char *what)
    {
        if (!dev.writeAt(base + off, p, n))
            return Status::error(Err::Io, std::string("write failed: ") + what, dev.lastError());
        done += n;
        if (progress)
            progress(std::min(done, total), total);
        return Status::success();
    }
    Status zero(uint64_t off, uint64_t n, const char *what)
    {
        while (n) {
            const size_t k = size_t(std::min<uint64_t>(n, zeros.size()));
            Status st = write(off, zeros.data(), k, what);
            if (!st)
                return st;
            off += k;
            n -= k;
        }
        return Status::success();
    }
    Status flush()
    {
        if (!dev.flush())
            return Status::error(Err::Io, "device flush failed", dev.lastError());
        return Status::success();
    }
};

// B-tree header node (TN1150): descriptor, header record, 128 bytes of user data, map record
// up to the 4 record offsets at the end (node size - 256 bytes of map, as newfs writes it).
std::vector<uint8_t> headerNode(const BTreeHeader &h, uint32_t usedNodes)
{
    const uint32_t ns = h.nodeSize;
    std::vector<uint8_t> node(ns, 0);
    uint8_t *d = node.data();
    d[8] = uint8_t(kNodeHeader);
    putBe16(d + 10, 3);
    h.serialize(d + 14);
    putBe16(d + ns - 2, 14);
    putBe16(d + ns - 4, 120);
    putBe16(d + ns - 6, 248);
    putBe16(d + ns - 8, uint16_t(ns - 8));
    for (uint32_t i = 0; i < usedNodes; ++i)
        d[248 + i / 8] |= uint8_t(0x80 >> (i % 8));
    return node;
}

void putName(std::vector<uint8_t> &v, const std::u16string &n)
{
    const size_t o = v.size();
    v.resize(o + 2 + 2 * n.size());
    putBe16(v.data() + o, uint16_t(n.size()));
    for (size_t i = 0; i < n.size(); ++i)
        putBe16(v.data() + o + 2 + 2 * i, uint16_t(n[i]));
}

// Leaf record: keyLength(2) parentID(4) name, then the record data.
std::vector<uint8_t> catalogRecord(uint32_t parentID, const std::u16string &name,
                                   const std::vector<uint8_t> &data)
{
    std::vector<uint8_t> r(6, 0);
    putBe16(r.data(), uint16_t(6 + 2 * name.size()));
    putBe32(r.data() + 2, parentID);
    putName(r, name);
    r.insert(r.end(), data.begin(), data.end());
    return r;
}

std::vector<uint8_t> threadData(bool folder, uint32_t parentID, const std::u16string &name)
{
    std::vector<uint8_t> t(8, 0);
    putBe16(t.data(), uint16_t(folder ? kRecFolderThread : kRecFileThread));
    putBe32(t.data() + 4, parentID);
    putName(t, name);
    return t;
}

std::vector<uint8_t> journalFileData(uint32_t cnid, uint32_t now, const FormatPlan::Area &a)
{
    return journalFileRecord(cnid, now, a.start, a.blocks, a.bytes);
}

} // namespace

// newfs_hfs default journal size.
uint64_t defaultJournalSize(uint64_t bytes)
{
    if (bytes < 128 * kMiB)
        return 512 * 1024;
    const uint64_t scale = std::min<uint64_t>(bytes / (100 * kGiB) + 1, 64);
    return 8 * kMiB * scale;
}

Status checkJournalSize(uint64_t bytes, uint32_t sectorSize)
{
    const uint32_t jhdr = std::max<uint32_t>(512, sectorSize);
    if (bytes < 512 * 1024 || bytes < 64ull * jhdr)
        return Status::error(Err::Invalid, fmt("journal of %llu bytes is too small (512 KiB "
                                               "at least)", bytes));
    if (bytes > 1024 * kMiB)
        return Status::error(Err::Invalid, fmt("journal of %llu bytes is too large (1 GiB at "
                                               "most)", bytes));
    return Status::success();
}

// ".journal" / ".journal_info_block" as newfs (and macOS) write them.
std::vector<uint8_t> journalFileRecord(uint32_t cnid, uint32_t now, uint32_t startBlock,
                                       uint32_t blocks, uint64_t bytes)
{
    std::vector<uint8_t> d(kFileRecordSize, 0);
    putBe16(d.data(), uint16_t(kRecFile));
    putBe16(d.data() + 2, kThreadExists);
    putBe32(d.data() + 8, cnid);
    putBe32(d.data() + 12, now);  // create
    putBe32(d.data() + 16, now);  // content mod
    putBe16(d.data() + 42, kModeFile);
    putBe32(d.data() + 44, 1);    // bsdInfo.special (link count)
    putBe32(d.data() + 48, fourcc('j', 'r', 'n', 'l'));
    putBe32(d.data() + 52, kHfsPlusCreator);
    putBe16(d.data() + 56, kFinderIsInvisible | kFinderNameLocked);
    ForkData fd;
    fd.logicalSize = bytes;
    fd.totalBlocks = blocks;
    fd.extents[0] = {startBlock, blocks};
    fd.serialize(d.data() + 88);
    return d;
}

uint64_t FormatPlan::writeBytes() const
{
    uint64_t b = uint64_t(headBlocks + tailBlocks) * blockSize + bitmap.blocks * uint64_t(blockSize);
    for (const Area *a : {&jib, &journal, &extents, &attributes, &catalog})
        b += uint64_t(a->blocks) * blockSize;
    return b;
}

Status planFormat(uint64_t bytes, uint32_t sectorSize, const FormatOptions &o, FormatPlan &p)
{
    p = FormatPlan();
    p.areaBytes = bytes;
    p.sectorSize = sectorSize;
    p.hfsx = o.caseSensitive;
    p.journaled = o.journaled;
    if (sectorSize < 512 || sectorSize > 65536 || (sectorSize & (sectorSize - 1)))
        return Status::error(Err::Unsupported, fmt("sector size %llu", sectorSize));

    p.name = decomposeApple(o.name);
    if (p.name.empty() || p.name.size() > 255)
        return Status::error(Err::Invalid, fmt("volume name length %llu (1..255 UTF-16 units "
                                               "after decomposition)", p.name.size()));
    for (char16_t c : p.name)
        if (c < 0x20)
            return Status::error(Err::Invalid, "control character in the volume name");

    if (bytes < kMinVolume)
        return Status::error(Err::NoSpace, fmt("%llu bytes: an HFS+ volume needs at least %llu",
                                               bytes, kMinVolume));
    uint32_t bs = o.blockSize;
    if (bs) {
        if (bs < 512 || bs > 65536 || (bs & (bs - 1)))
            return Status::error(Err::Invalid, fmt("block size %llu (a power of 2, 512..65536)", bs));
        if (bs < sectorSize)
            return Status::error(Err::Invalid, fmt("block size %llu is below the device sector "
                                                   "size %llu", bs, sectorSize));
    } else {
        bs = std::max<uint32_t>(4096, sectorSize);
        while (bytes / bs > 0xFFFFFFFFull && bs < 65536)
            bs *= 2;
    }
    if (bytes / bs > 0xFFFFFFFFull)
        return Status::error(Err::Invalid, fmt("%llu blocks of %llu bytes: more than 2^32 "
                                               "(choose a larger block size)", bytes / bs, bs));
    p.blockSize = bs;
    p.totalBlocks = uint32_t(bytes / bs);
    const uint32_t total = p.totalBlocks;
    const uint64_t volBytes = uint64_t(total) * bs;
    p.headBlocks = uint32_t(roundUp(1536, bs) / bs);
    const uint32_t tailStart = uint32_t((volBytes - 1024) / bs);
    p.tailBlocks = total - tailStart;

    const uint64_t sectors = bytes / 512;
    auto tree = [&](FormatPlan::Area &a, uint32_t nodeSize, int column) {
        uint64_t b = btreeClump(sectors, bs, nodeSize, column);
        // One header node maps (nodeSize - 256) * 8 nodes; we write no map nodes.
        const uint64_t maxBytes = uint64_t(nodeSize - 256) * 8 * nodeSize;
        const uint64_t mod = std::max(nodeSize, bs);
        if (b > maxBytes)
            b = maxBytes / mod * mod;
        a.bytes = b;
        a.blocks = uint32_t(b / bs);
        a.nodeSize = nodeSize;
        a.nodes = uint32_t(b / nodeSize);
    };
    tree(p.extents, 4096, 2);
    tree(p.attributes, 8192, 0);
    tree(p.catalog, bytes >= kGiB ? 8192 : 4096, 1);

    p.bitmap.bytes = roundUp((uint64_t(total) + 7) / 8, bs);
    p.bitmap.blocks = uint32_t(p.bitmap.bytes / bs);

    if (o.journaled) {
        uint64_t j = o.journalSize ? o.journalSize : defaultJournalSize(bytes);
        j = roundUp(j, bs);
        Status js = checkJournalSize(j, sectorSize);
        if (!js)
            return js;
        p.jib.bytes = bs;
        p.jib.blocks = 1;
        p.journal.bytes = j;
        p.journal.blocks = uint32_t(j / bs);
    }

    // Placement (newfs order).
    uint64_t next = p.headBlocks;
    auto place = [&](FormatPlan::Area &a) {
        a.start = uint32_t(std::min<uint64_t>(next, 0xFFFFFFFFull));
        next += a.blocks;
    };
    place(p.bitmap);
    if (o.journaled) {
        place(p.jib);
        place(p.journal);
    }
    place(p.extents);
    place(p.attributes);
    const uint64_t used = next + p.catalog.blocks + p.tailBlocks;
    if (used >= total)
        return Status::error(Err::NoSpace, fmt("%llu bytes are too small: the metadata alone "
                                               "takes %llu blocks", bytes, used) +
                                               fmt(" of %llu", total));
    // Room for the attributes B-tree to grow before the catalog, as newfs leaves it.
    const uint64_t gap = 10 * p.attributes.blocks;
    p.catalogGap = next + gap + p.catalog.blocks <= tailStart ? uint32_t(gap) : 0;
    next += p.catalogGap;
    place(p.catalog);
    p.nextAllocation = next + p.catalogGap < tailStart ? uint32_t(next + p.catalogGap) : uint32_t(next);
    if (p.nextAllocation >= tailStart)
        p.nextAllocation = p.headBlocks;
    p.freeBlocks = uint32_t(total - (used));
    return Status::success();
}

std::string describe(const FormatPlan &p)
{
    std::string s;
    s += std::string(p.hfsx ? "HFSX (case-sensitive)" : "HFS+ (case-insensitive)") +
         (p.journaled ? ", journaled" : ", not journaled") + ", name '" +
         toUtf8(composeNfc(p.name)) + "'\n";
    s += fmt("size        %llu bytes", p.volumeBytes()) + " (" + sizeText(p.volumeBytes()) + ")" +
         fmt(", %llu blocks of %llu", p.totalBlocks, p.blockSize) +
         fmt(", free %llu blocks", p.freeBlocks) + " (" +
         sizeText(uint64_t(p.freeBlocks) * p.blockSize) + ")\n";
    if (p.areaBytes != p.volumeBytes())
        s += fmt("area        %llu bytes (%llu bytes after the last block are unused)\n",
                 p.areaBytes, p.areaBytes - p.volumeBytes());
    auto area = [&](const char *n, const FormatPlan::Area &a) {
        char line[200];
        std::snprintf(line, sizeof line, "%-11s blocks %u..%u (%s)", n, a.start,
                      a.start + a.blocks - 1, sizeText(a.bytes).c_str());
        s += line;
        if (a.nodeSize)
            s += fmt(", %llu nodes of %llu", a.nodes, a.nodeSize);
        s += "\n";
    };
    area("bitmap", p.bitmap);
    if (p.journaled) {
        area("journal", p.journal);
        s += fmt("            info block %llu\n", p.jib.start);
    }
    area("extents", p.extents);
    area("attributes", p.attributes);
    area("catalog", p.catalog);
    return s;
}

Status formatVolume(BlockDevice &dev, uint64_t offset, uint64_t bytes, const FormatOptions &o,
                    FormatPlan *planOut, const std::function<void(uint64_t, uint64_t)> &progress)
{
    if (dev.readOnly())
        return Status::error(Err::Denied, "device is open read-only");
    if (offset > dev.size() || bytes > dev.size() - offset)
        return Status::error(Err::Invalid, "area beyond the device end");
    FormatPlan p;
    Status st = planFormat(bytes, dev.sectorSize(), o, p);
    if (!st)
        return st;
    if (planOut)
        *planOut = p;
    const uint32_t bs = p.blockSize;
    const uint64_t volBytes = p.volumeBytes();
    const uint32_t now = o.createTime ? o.createTime : macNow();
    const int32_t tz = o.tzOffsetSec == FormatOptions::kLocalTz ? localOffset(now) : o.tzOffsetSec;
    Writer w{dev, offset, p.writeBytes() + 4096, 0, progress};
    // A copy of the header 1024 bytes before the partition end (where xnu looks for the
    // alternate header of the partition), when that is a separate sector after the volume's own.
    const uint64_t partAlt = bytes / 512 * 512 - 1024;
    const bool writePartAlt = partAlt >= volBytes - 512 && partAlt != volBytes - 1024;

    // 1. No volume from here on: boot blocks + volume header, alternate headers.
    if (!(st = w.zero(0, uint64_t(p.headBlocks) * bs, "volume header")) ||
        !(st = w.zero(volBytes - 1024, 1024, "alternate volume header")))
        return st;
    if (writePartAlt && !(st = w.zero(partAlt, 512, "partition end")))
        return st;
    if (!(st = w.flush()))
        return st;

    // 2. Allocation bitmap.
    std::vector<ExtentDescriptor> usedExt = {{0, p.headBlocks}, {p.bitmap.start, p.bitmap.blocks}};
    for (const FormatPlan::Area *a : {&p.jib, &p.journal, &p.extents, &p.attributes, &p.catalog})
        if (a->blocks)
            usedExt.push_back({a->start, a->blocks});
    usedExt.push_back({p.totalBlocks - p.tailBlocks, p.tailBlocks});
    {
        std::vector<uint8_t> chunk;
        const uint64_t bmStart = uint64_t(p.bitmap.start) * bs;
        for (uint64_t b0 = 0; b0 < p.bitmap.bytes; b0 += kMiB) {
            const uint64_t b1 = std::min<uint64_t>(p.bitmap.bytes, b0 + kMiB);
            chunk.assign(size_t(b1 - b0), 0);
            for (const ExtentDescriptor &e : usedExt) {
                uint64_t lo = std::max<uint64_t>(e.startBlock, b0 * 8);
                const uint64_t hi = std::min<uint64_t>(uint64_t(e.startBlock) + e.blockCount, b1 * 8);
                for (; lo < hi; ++lo) {
                    const uint64_t i = lo - b0 * 8;
                    chunk[size_t(i / 8)] |= uint8_t(0x80 >> (i % 8));
                }
            }
            if (!(st = w.write(bmStart + b0, chunk.data(), chunk.size(), "allocation bitmap")))
                return st;
        }
    }

    // 3. Journal (zeroed) and its info block (kJINeedInit until step 6 initializes it).
    if (p.journaled) {
        if (!(st = w.zero(uint64_t(p.journal.start) * bs, p.journal.bytes, "journal")))
            return st;
        std::vector<uint8_t> jib(bs, 0);
        putBe32(jib.data(), kJIJournalInFS | kJIJournalNeedInit);
        putBe64(jib.data() + 36, uint64_t(p.journal.start) * bs);
        putBe64(jib.data() + 44, p.journal.bytes);
        if (!(st = w.write(uint64_t(p.jib.start) * bs, jib.data(), jib.size(), "journal info block")))
            return st;
    }

    // 4. B-trees: zero, then the header node (and the catalog's single leaf).
    const uint64_t extOff = uint64_t(p.extents.start) * bs;
    const uint64_t attOff = uint64_t(p.attributes.start) * bs;
    const uint64_t catOff = uint64_t(p.catalog.start) * bs;
    if (!(st = w.zero(extOff, p.extents.bytes, "extents B-tree")) ||
        !(st = w.zero(attOff, p.attributes.bytes, "attributes B-tree")) ||
        !(st = w.zero(catOff, p.catalog.bytes, "catalog B-tree")))
        return st;
    {
        BTreeHeader h;
        h.nodeSize = uint16_t(p.extents.nodeSize);
        h.maxKeyLength = 10;
        h.totalNodes = p.extents.nodes;
        h.freeNodes = p.extents.nodes - 1;
        h.clumpSize = uint32_t(p.extents.bytes);
        h.attributes = kBTBigKeysMask;
        const std::vector<uint8_t> n = headerNode(h, 1);
        if (!(st = w.write(extOff, n.data(), n.size(), "extents B-tree")))
            return st;
    }
    {
        BTreeHeader h;
        h.nodeSize = uint16_t(p.attributes.nodeSize);
        h.maxKeyLength = 266;
        h.totalNodes = p.attributes.nodes;
        h.freeNodes = p.attributes.nodes - 1;
        h.clumpSize = uint32_t(p.attributes.bytes);
        h.attributes = kBTBigKeysMask | kBTVariableIndexKeysMask;
        const std::vector<uint8_t> n = headerNode(h, 1);
        if (!(st = w.write(attOff, n.data(), n.size(), "attributes B-tree")))
            return st;
    }
    {
        // Leaf records in key order: (1, name) root folder, (2, "") its thread, the journal
        // files (".journal" < ".journal_info_block" in either compare), their threads.
        std::vector<std::vector<uint8_t>> recs;
        std::vector<uint8_t> root(kFolderRecordSize, 0);
        putBe16(root.data(), uint16_t(kRecFolder));
        putBe16(root.data() + 2, uint16_t(p.hfsx ? kHasFolderCount : 0));
        putBe32(root.data() + 4, p.journaled ? 2 : 0); // valence
        putBe32(root.data() + 8, kRootFolderID);
        for (size_t f : {12, 16, 20, 24})
            putBe32(root.data() + f, now);
        putBe32(root.data() + 32, o.ownerID);
        putBe32(root.data() + 36, o.groupID);
        putBe16(root.data() + 42, uint16_t(kModeDir | (o.rootMode & 07777)));
        recs.push_back(catalogRecord(kRootParentID, p.name, root));
        recs.push_back(catalogRecord(kRootFolderID, u"", threadData(true, kRootParentID, p.name)));
        if (p.journaled) {
            const std::u16string jn = u".journal", ji = u".journal_info_block";
            recs.push_back(catalogRecord(kRootFolderID, jn, journalFileData(16, now, p.journal)));
            recs.push_back(catalogRecord(kRootFolderID, ji, journalFileData(17, now, p.jib)));
            recs.push_back(catalogRecord(16, u"", threadData(false, kRootFolderID, jn)));
            recs.push_back(catalogRecord(17, u"", threadData(false, kRootFolderID, ji)));
        }
        const uint32_t ns = p.catalog.nodeSize;
        std::vector<uint8_t> leaf(ns, 0);
        leaf[8] = uint8_t(kNodeLeaf);
        leaf[9] = 1; // height
        putBe16(leaf.data() + 10, uint16_t(recs.size()));
        size_t pos = 14;
        for (size_t i = 0; i < recs.size(); ++i) {
            if (pos + recs[i].size() + 2 * (recs.size() + 1) > ns)
                return Status::error(Err::Invalid, "volume name too long for a catalog node");
            putBe16(leaf.data() + ns - 2 * (i + 1), uint16_t(pos));
            std::memcpy(leaf.data() + pos, recs[i].data(), recs[i].size());
            pos += recs[i].size();
        }
        putBe16(leaf.data() + ns - 2 * (recs.size() + 1), uint16_t(pos));

        BTreeHeader h;
        h.treeDepth = 1;
        h.rootNode = 1;
        h.leafRecords = uint32_t(recs.size());
        h.firstLeafNode = h.lastLeafNode = 1;
        h.nodeSize = uint16_t(ns);
        h.maxKeyLength = 516;
        h.totalNodes = p.catalog.nodes;
        h.freeNodes = p.catalog.nodes - 2;
        h.clumpSize = uint32_t(p.catalog.bytes);
        h.keyCompareType = p.hfsx ? kHFSBinaryCompare : kHFSCaseFolding;
        h.attributes = kBTBigKeysMask | kBTVariableIndexKeysMask;
        const std::vector<uint8_t> hn = headerNode(h, 2);
        if (!(st = w.write(catOff, hn.data(), hn.size(), "catalog B-tree")) ||
            !(st = w.write(catOff + ns, leaf.data(), leaf.size(), "catalog B-tree")))
            return st;
    }
    if (!(st = w.flush()))
        return st;

    // 5. Volume header: alternate copies first, the primary one last.
    VolumeHeader vh;
    vh.signature = p.hfsx ? 0x4858 : 0x482B;
    vh.version = p.hfsx ? 5 : 4;
    vh.attributes = kVolUnmounted | kUnusedNodeFix | (p.journaled ? uint32_t(kVolJournaled) : 0u);
    vh.lastMountedVersion = kMountVersion10;
    vh.journalInfoBlock = p.journaled ? p.jib.start : 0;
    vh.createDate = uint32_t(int64_t(now) + tz);
    vh.modifyDate = now;
    vh.checkedDate = now;
    vh.fileCount = p.journaled ? 2 : 0;
    vh.folderCount = 0;
    vh.blockSize = bs;
    vh.totalBlocks = p.totalBlocks;
    vh.freeBlocks = p.freeBlocks;
    vh.nextAllocation = p.nextAllocation;
    vh.rsrcClumpSize = vh.dataClumpSize = 16 * bs; // kHFSPlusDataClumpFactor
    vh.nextCatalogID = kFirstUserCatalogNodeID + (p.journaled ? 2 : 0);
    vh.encodingsBitmap = 1; // MacRoman
    const uint64_t uuid = o.volumeUuid ? o.volumeUuid : randomUuid();
    vh.finderInfo[6] = uint32_t(uuid >> 32);
    vh.finderInfo[7] = uint32_t(uuid);
    auto fork = [&](ForkData &fd, const FormatPlan::Area &a) {
        fd.logicalSize = a.bytes;
        fd.clumpSize = uint32_t(a.bytes);
        fd.totalBlocks = a.blocks;
        fd.extents[0] = {a.start, a.blocks};
    };
    fork(vh.allocationFile, p.bitmap);
    fork(vh.extentsFile, p.extents);
    fork(vh.catalogFile, p.catalog);
    fork(vh.attributesFile, p.attributes);
    uint8_t hb[512];
    vh.serialize(hb);
    if (!(st = w.write(volBytes - 1024, hb, sizeof hb, "alternate volume header")))
        return st;
    if (writePartAlt && !(st = w.write(partAlt, hb, sizeof hb, "partition-end volume header")))
        return st;
    if (!(st = w.flush()) || !(st = w.write(1024, hb, sizeof hb, "volume header")) ||
        !(st = w.flush()))
        return st;

    // 6. An empty, initialized journal (the stage 7 code, as on a first mount).
    if (p.journaled) {
        std::unique_ptr<JournalWriter> j;
        if (!(st = JournalWriter::open(dev, offset, j)))
            return Status::error(st.code, "journal initialization: " + st.msg, st.win32);
    }
    if (progress)
        progress(w.total, w.total);
    return Status::success();
}

} // namespace hfs
