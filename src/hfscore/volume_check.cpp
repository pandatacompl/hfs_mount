#include "volume_check.h"

#include <algorithm>
#include <cstdio>
#include <unordered_map>
#include <unordered_set>

#include "endian.h"
#include "hfs_probe.h"
#include "unicode.h"

namespace hfs {

void ConsistencyReport::add(const std::string &p)
{
    if (problems.size() < 50)
        problems.push_back(p);
    ++problemCount;
}

namespace {

struct Obj
{
    bool folder = false;
    uint32_t parent = 0;
    std::u16string name;
    uint32_t valence = 0, folderCount = 0;
    uint16_t flags = 0;
    bool link = false;    // file hard link record (hlnk / hfs+)
    uint32_t creator = 0;
    uint32_t special = 0; // link: inode number; inode: link count
    uint32_t reserved1 = 0, owner = 0, group = 0; // first link (inode) / prev, next (link)
    // forks [data, rsrc]: blocks of the in-record extents (up to the first empty one, as
    // Volume::collectExtents reads them) and totalBlocks: where the overflow chain starts / ends
    uint32_t inRecord[2] = {0, 0}, totalBlocks[2] = {0, 0};
};

struct Thread
{
    bool folder = false;
    uint32_t parent = 0;
    std::u16string name;
};

std::string nm(const std::u16string &n)
{
    std::u16string s = n;
    for (auto &c : s)
        if (c < 0x20)
            c = u'?';
    return toUtf8(s);
}

std::string f(const char *fmt, unsigned long long a = 0, unsigned long long b = 0,
              unsigned long long c = 0)
{
    char m[256];
    std::snprintf(m, sizeof m, fmt, a, b, c);
    return m;
}

} // namespace

Status checkConsistency(const Volume &vol, ConsistencyReport &out)
{
    out = ConsistencyReport();
    const VolumeHeader &vh = vol.header();
    const uint32_t bs = vh.blockSize, total = vh.totalBlocks;
    Status st;

    // Per-block state below is sized by totalBlocks: a damaged header must not make the check
    // allocate gigabytes. A volume that does not fit on its device cannot be checked anyway
    // (truncated image), and the bitmap must cover every block.
    if (vol.offset() + uint64_t(total) * bs > vol.device().size()) {
        out.add(f("volume header: %llu blocks of %llu bytes extend beyond the device end (%llu bytes)",
                  total, bs, vol.device().size() - std::min(vol.offset(), vol.device().size())));
        return Status::success();
    }
    if ((uint64_t(total) + 7) / 8 > vh.allocationFile.logicalSize ||
        (uint64_t(total) + 7) / 8 > uint64_t(vh.allocationFile.totalBlocks) * bs) {
        out.add(f("allocation file (%llu bytes) too small for %llu blocks", vh.allocationFile.logicalSize, total));
        return Status::success();
    }

    // Both volume header copies: the alternate one (1024 bytes before the end of the volume)
    // must describe the same volume; a damaged primary is a finding even though the alternate
    // let the volume open.
    if (vol.usedAlternateHeader())
        out.add("primary volume header is damaged (the alternate header was used)");
    {
        uint8_t ab[512];
        VolumeHeader alt;
        if (!vol.device().readAt(vol.offset() + uint64_t(total) * bs - 1024, ab, sizeof ab))
            out.add("alternate volume header unreadable");
        else if (alt.parse(ab), alt.signature != vh.signature || alt.blockSize != bs ||
                 alt.totalBlocks != total || alt.createDate != vh.createDate)
            out.add("alternate volume header does not match the volume header");
    }

    const BTree *trees[3] = {&vol.catalog(), &vol.extentsTree(), vol.attributesTree()};
    const char *names[3] = {"catalog", "extents", "attributes"};
    for (int i = 0; i < 3; ++i)
        if (trees[i] && !(st = trees[i]->verify()))
            out.add(std::string(names[i]) + " B-tree: " + describe(st));
    if (!out.ok())
        return Status::success(); // the rest would only trip over the same damage
    // Node map: fsck_hfs wants every unused node zeroed ("Unused node is not erased").
    for (int i = 0; i < 3; ++i) {
        if (!trees[i])
            continue;
        const BTree &t = *trees[i];
        const uint32_t ns = t.header().nodeSize, totalNodes = t.header().totalNodes;
        std::vector<uint8_t> mapBits;
        NodePtr n;
        if (!(st = t.loadNode(0, n)) || n->numRecords() < 3)
            return st ? Status::error(Err::Corrupt, "header node without map") : st;
        mapBits.insert(mapBits.end(), n->record(2), n->record(2) + n->recordLen(2));
        for (uint32_t m = n->fLink, hops = 0; m && hops < totalNodes; ++hops) {
            NodePtr mn;
            if (!(st = t.loadNode(m, mn)))
                return st;
            mapBits.insert(mapBits.end(), mn->record(0), mn->record(0) + mn->recordLen(0));
            m = mn->fLink;
        }
        // Nodes really in use: header, map nodes, everything reachable from the root (the tree
        // verified above, so the walk terminates).
        std::vector<bool> reach(totalNodes, false);
        reach[0] = true;
        for (uint32_t m = n->fLink, hops = 0; m && m < totalNodes && hops < totalNodes; ++hops) {
            reach[m] = true;
            NodePtr mn;
            if (!(st = t.loadNode(m, mn)))
                return st;
            m = mn->fLink;
        }
        if (t.header().treeDepth) {
            std::vector<uint32_t> stack{t.header().rootNode};
            while (!stack.empty()) {
                const uint32_t x = stack.back();
                stack.pop_back();
                if (x >= totalNodes || reach[x])
                    continue;
                reach[x] = true;
                NodePtr xn;
                if (!(st = t.loadNode(x, xn)))
                    return st;
                if (xn->kind != kNodeIndex)
                    continue;
                for (uint16_t r = 0; r < xn->numRecords(); ++r) {
                    BTree::Rec rec;
                    if ((st = t.parseRec(*xn, r, rec)))
                        stack.push_back(be32(rec.data));
                }
            }
        }
        uint64_t setBits = 0, dirtyFree = 0, mapWrong = 0;
        std::vector<uint8_t> buf(ns);
        for (uint32_t k = 0; k < totalNodes; ++k) {
            const bool inUse = k / 8 < mapBits.size() && (mapBits[k / 8] & (0x80 >> (k % 8)));
            setBits += inUse;
            if (inUse != reach[k] && mapWrong++ < 3)
                out.add(std::string(names[i]) + f(" B-tree: node %llu ", k) +
                        (reach[k] ? "is in the tree but marked free" : "is not in the tree but marked used") +
                        " in the node map");
            if (inUse)
                continue;
            if (!(st = t.fork().read(uint64_t(k) * ns, buf.data(), ns)))
                return st;
            if (std::any_of(buf.begin(), buf.end(), [](uint8_t b) { return b != 0; }) && dirtyFree++ < 3)
                out.add(std::string(names[i]) + f(" B-tree: unused node %llu is not erased", k));
        }
        if (mapWrong > 3)
            out.add(std::string(names[i]) + f(" B-tree: %llu node map bits wrong", mapWrong));
        for (uint64_t k = totalNodes; k < uint64_t(mapBits.size()) * 8; ++k)
            if (mapBits[size_t(k / 8)] & (0x80 >> (k % 8))) {
                out.add(std::string(names[i]) + f(" B-tree: node map bit %llu set past the last node", k));
                break;
            }
        if (setBits != uint64_t(totalNodes) - t.header().freeNodes)
            out.add(std::string(names[i]) + f(" B-tree: %llu nodes marked in use, header says %llu",
                                              setBits, uint64_t(totalNodes) - t.header().freeNodes));
    }

    // ---- catalog
    std::unordered_map<uint32_t, Obj> objs;
    std::unordered_map<uint32_t, Thread> threads;
    std::unordered_map<uint32_t, uint32_t> kids, subfolders;
    std::vector<bool> used(total, false); // a bit per block: 512 MiB for 2^32 blocks
    uint64_t doubles = 0;
    auto mark = [&](uint32_t start, uint32_t count, const std::string &what) {
        if (uint64_t(start) + count > total) {
            out.add(what + f(": extent [%llu,+%llu) beyond the volume", start, count));
            return;
        }
        for (uint32_t b = start; b < start + count; ++b) {
            if (used[b]) {
                if (doubles++ < 5)
                    out.add(what + f(": block %llu used twice", b));
                else
                    ++out.problemCount;
            }
            used[b] = true;
        }
    };
    // fsck_hfs: slots after the first empty extent must be zero ("Invalid extent entry")
    auto slotTail = [&](const uint32_t (&s)[8], const uint32_t (&c)[8], const std::string &what) {
        bool end = false;
        for (int i = 0; i < 8; ++i) {
            end = end || c[i] == 0;
            if (end && (s[i] || c[i])) {
                out.add(what + f(": extent slot %llu after the last extent is not empty", i));
                return;
            }
        }
    };
    auto markFork = [&](const ForkData &fd, const std::string &what) {
        uint32_t s[8], c[8];
        for (int i = 0; i < 8; ++i) {
            s[i] = fd.extents[i].startBlock;
            c[i] = fd.extents[i].blockCount;
            if (c[i])
                mark(s[i], c[i], what);
        }
        slotTail(s, c, what);
    };
    auto rawTail = [&](const uint8_t *ext, const std::string &what) {
        uint32_t s[8], c[8];
        for (int i = 0; i < 8; ++i) {
            s[i] = be32(ext + 8 * i);
            c[i] = be32(ext + 8 * i + 4);
        }
        slotTail(s, c, what);
    };

    uint32_t maxCnid = 0;
    BTree::Iterator it;
    if (!(st = vol.catalog().begin(it)))
        return st;
    while (it.valid()) {
        const BTree::Rec &r = it.rec();
        if (r.keyLen < 6 || r.dataLen < 2) {
            out.add("catalog: malformed record");
        } else {
            const uint32_t keyParent = be32(r.key);
            const size_t nl = std::min<size_t>(be16(r.key + 4), (r.keyLen - 6) / 2);
            std::u16string name(nl, u'\0');
            for (size_t i = 0; i < nl; ++i)
                name[i] = char16_t(be16(r.key + 6 + 2 * i));
            const int16_t type = int16_t(be16(r.data));
            if ((type == kRecFolder && r.dataLen >= kFolderRecordSize) ||
                (type == kRecFile && r.dataLen >= kFileRecordSize)) {
                Obj o;
                o.folder = type == kRecFolder;
                o.parent = keyParent;
                o.name = name;
                o.flags = be16(r.data + 2);
                const uint32_t cnid = be32(r.data + 8);
                // names the catalog cannot hold: empty, unpaired UTF-16 surrogates
                bool badName = name.empty() && cnid != kRootFolderID;
                for (size_t i = 0; i < name.size() && !badName; ++i) {
                    const char16_t c = name[i];
                    if (c >= 0xD800 && c <= 0xDBFF && i + 1 < name.size() && name[i + 1] >= 0xDC00 &&
                        name[i + 1] <= 0xDFFF)
                        ++i;
                    else if (c >= 0xD800 && c <= 0xDFFF)
                        badName = true;
                }
                if (badName)
                    out.add(f("CNID %llu (parent %llu): invalid name (empty or not valid UTF-16)", cnid, keyParent));
                if (!modeTypeOk(be16(r.data + 42), type == kRecFolder))
                    out.add(f("CNID %llu: invalid BSD file type (mode 0%llo)", cnid, be16(r.data + 42)));
                maxCnid = std::max(maxCnid, cnid);
                if (o.folder) {
                    o.valence = be32(r.data + 4);
                    o.folderCount = be32(r.data + 84);
                    ++out.folders;
                    ++subfolders[keyParent];
                } else {
                    ++out.files;
                    o.link = be32(r.data + 48) == kHardLinkFileType && be32(r.data + 52) == kHfsPlusCreator;
                    o.creator = be32(r.data + 52);
                    o.special = be32(r.data + 44);
                    o.reserved1 = be32(r.data + 4);
                    o.owner = be32(r.data + 32);
                    o.group = be32(r.data + 36);
                    ForkData d, rs;
                    d.parse(r.data + 88);
                    rs.parse(r.data + 168);
                    const std::string what = "file " + std::to_string(cnid) + " '" + nm(name) + "'";
                    markFork(d, what);
                    markFork(rs, what + " rsrc");
                    for (int k = 0; k < 2; ++k) {
                        const ForkData &fd = k ? rs : d;
                        uint64_t in = 0;
                        for (const ExtentDescriptor &e : fd.extents) {
                            if (!e.blockCount)
                                break;
                            in += e.blockCount;
                        }
                        o.inRecord[k] = uint32_t(std::min<uint64_t>(in, 0xFFFFFFFFu));
                        o.totalBlocks[k] = fd.totalBlocks;
                    }
                    for (const ForkData *fd : {&d, &rs}) {
                        if (fd->logicalSize > uint64_t(fd->totalBlocks) * bs)
                            out.add(what + f(": logical size %llu > allocated %llu",
                                             fd->logicalSize, uint64_t(fd->totalBlocks) * bs));
                        std::vector<ExtentDescriptor> ext;
                        std::shared_ptr<Fork> fk;
                        Status fs = vol.openFork(cnid, fd == &d ? ForkType::Data : ForkType::Resource, *fd, fk);
                        if (!fs) {
                            out.add(what + ": " + describe(fs));
                        } else if (fk->mappedSize() != uint64_t(fd->totalBlocks) * bs) {
                            out.add(what + f(": extents cover %llu blocks, totalBlocks %llu",
                                             fk->mappedSize() / bs, fd->totalBlocks));
                        }
                    }
                }
                ++kids[keyParent];
                if (objs.count(cnid))
                    out.add(f("CNID %llu has two catalog records", cnid));
                objs[cnid] = std::move(o);
            } else if ((type == kRecFolderThread || type == kRecFileThread) && r.dataLen >= 10) {
                Thread t;
                t.folder = type == kRecFolderThread;
                t.parent = be32(r.data + 4);
                const size_t tl = std::min<size_t>(be16(r.data + 8), (r.dataLen - 10) / 2);
                t.name.resize(tl);
                for (size_t i = 0; i < tl; ++i)
                    t.name[i] = char16_t(be16(r.data + 10 + 2 * i));
                if (nl != 0)
                    out.add(f("thread record of CNID %llu has a non-empty key name", keyParent));
                ++out.threads;
                threads[keyParent] = std::move(t);
            } else {
                out.add(f("catalog: record type %llu / size %llu", uint16_t(type), r.dataLen));
            }
        }
        if (!(st = it.next()))
            return st;
    }

    for (const auto &kv : objs) {
        const Obj &o = kv.second;
        auto t = threads.find(kv.first);
        if (t == threads.end()) {
            if (o.folder || (o.flags & kThreadExists))
                out.add(f("CNID %llu ('", kv.first) + nm(o.name) + "') has no thread record");
        } else if (t->second.folder != o.folder || t->second.parent != o.parent ||
                   t->second.name != o.name) {
            out.add(f("CNID %llu: thread record does not match ('", kv.first) + nm(o.name) + "')");
        }
        if (o.folder) {
            const uint32_t k = kids.count(kv.first) ? kids[kv.first] : 0;
            if (o.valence != k)
                out.add(f("folder %llu: valence %llu, children %llu", kv.first, o.valence, k));
            const uint32_t sf = subfolders.count(kv.first) ? subfolders[kv.first] : 0;
            if ((o.flags & kHasFolderCount) && o.folderCount != sf)
                out.add(f("folder %llu: folderCount %llu, subfolders %llu", kv.first, o.folderCount, sf));
        }
        if (kv.first != kRootFolderID && !objs.count(o.parent))
            out.add(f("CNID %llu: parent %llu does not exist", kv.first, o.parent));
    }
    for (const auto &kv : threads)
        if (!objs.count(kv.first))
            out.add(f("thread record of CNID %llu without a file/folder record", kv.first));

    if (vh.fileCount != out.files)
        out.add(f("volume header fileCount %llu, catalog has %llu files", vh.fileCount, out.files));
    if (out.folders == 0 || vh.folderCount != out.folders - 1)
        out.add(f("volume header folderCount %llu, catalog has %llu folders besides the root",
                  vh.folderCount, out.folders ? out.folders - 1 : 0));
    if (!(vh.attributes & kVolCNIDsReused) && vh.nextCatalogID <= maxCnid)
        out.add(f("nextCatalogID %llu not above the largest CNID %llu", vh.nextCatalogID, maxCnid));

    // ---- file hard links
    {
        uint32_t priv = 0;
        for (const auto &kv : objs)
            if (kv.second.folder && kv.second.parent == kRootFolderID &&
                kv.second.name == privateDataFolderName())
                priv = kv.first;
        std::unordered_map<uint32_t, std::vector<uint32_t>> linksOf; // inode number -> links
        for (const auto &kv : objs)
            if (kv.second.link) {
                ++out.hardLinks;
                linksOf[kv.second.special].push_back(kv.first);
            }
        std::unordered_map<uint32_t, uint32_t> inodeOf; // inode number -> CNID
        static const std::u16string prefix = u"iNode";
        for (const auto &kv : objs) {
            const Obj &o = kv.second;
            if (o.folder || !priv || o.parent != priv || o.name.compare(0, prefix.size(), prefix) != 0)
                continue;
            uint64_t num = 0;
            bool digits = o.name.size() > prefix.size() && o.name.size() <= prefix.size() + 10;
            for (size_t i = prefix.size(); digits && i < o.name.size(); ++i) {
                digits = o.name[i] >= u'0' && o.name[i] <= u'9';
                num = num * 10 + (o.name[i] - u'0');
            }
            if (!digits || num > 0xFFFFFFFFull)
                continue;
            ++out.inodes;
            inodeOf[uint32_t(num)] = kv.first;
            auto l = linksOf.find(uint32_t(num));
            const size_t links = l == linksOf.end() ? 0 : l->second.size();
            if (!links)
                out.add(f("inode %llu (iNode%llu) has no links", kv.first, num));
            else if (o.special != links)
                out.add(f("inode %llu: link count %llu, links %llu", kv.first, o.special, links));
            if (!links || !(o.flags & kHasLinkChain))
                continue;
            // chain: inode -> first link, links by next, each one's prev = the one before
            std::unordered_map<uint32_t, bool> seen;
            for (uint32_t x : l->second)
                seen[x] = false;
            uint32_t cur = o.reserved1, prev = 0;
            size_t steps = 0;
            bool broken = false;
            while (cur && !broken) {
                auto s = seen.find(cur);
                if (s == seen.end() || s->second || objs[cur].owner != prev ||
                    !(objs[cur].flags & kHasLinkChain))
                    broken = true;
                else {
                    s->second = true;
                    ++steps;
                    prev = cur;
                    cur = objs[cur].group;
                }
            }
            if (broken || steps != links)
                out.add(f("inode %llu: link chain broken (first link %llu, ", kv.first, o.reserved1) +
                        f("%llu of %llu links reached)", steps, links));
        }
        for (const auto &kv : linksOf)
            if (!inodeOf.count(kv.first))
                out.add(f("hard link %llu: inode iNode%llu missing", kv.second.front(), kv.first));
        // fsck_hfs: "File record has hard link chain flag". Not for directory links (creator
        // MACS) and files in the private data folder (inodes, open-unlinked "temp<cnid>").
        std::unordered_set<uint32_t> inodes;
        for (const auto &kv : inodeOf)
            inodes.insert(kv.second);
        for (const auto &kv : objs) {
            const Obj &o = kv.second;
            if (!o.folder && !o.link && (o.flags & kHasLinkChain) && !inodes.count(kv.first) &&
                o.creator != kMacsCreator && !(priv && o.parent == priv))
                out.add(f("file %llu has the hard link chain flag but is not a hard link", kv.first));
        }
    }

    // ---- metadata files, reserved areas
    if (!clumpOk(vh.rsrcClumpSize, bs, false, total))
        out.add(f("volume header: invalid rsrcClumpSize %llu", vh.rsrcClumpSize));
    if (!clumpOk(vh.dataClumpSize, bs, false, total))
        out.add(f("volume header: invalid dataClumpSize %llu", vh.dataClumpSize));
    for (const ForkData *fd : {&vh.allocationFile, &vh.extentsFile, &vh.catalogFile, &vh.attributesFile, &vh.startupFile})
        if (!clumpOk(fd->clumpSize, bs, true, total))
            out.add(f("volume header: invalid special file clumpSize %llu", fd->clumpSize));
    {
        const struct
        {
            uint32_t id;
            const ForkData *fd;
            const char *name;
        } specials[] = {{kAllocationFileID, &vh.allocationFile, "allocation file"},
                        {kExtentsFileID, &vh.extentsFile, "extents file"},
                        {kCatalogFileID, &vh.catalogFile, "catalog file"},
                        {kAttributesFileID, &vh.attributesFile, "attributes file"},
                        {kStartupFileID, &vh.startupFile, "startup file"}};
        for (const auto &s : specials) {
            if (!s.fd->totalBlocks && !s.fd->logicalSize)
                continue;
            std::shared_ptr<Fork> fk;
            Status fs = vol.openFork(s.id, ForkType::Data, *s.fd, fk);
            if (!fs)
                out.add(std::string(s.name) + ": " + describe(fs));
            else if (fk->mappedSize() != uint64_t(s.fd->totalBlocks) * bs)
                out.add(std::string(s.name) + f(": extents hold %llu blocks, totalBlocks %llu",
                                                fk->mappedSize() / bs, s.fd->totalBlocks));
        }
    }
    markFork(vh.allocationFile, "allocation file");
    markFork(vh.extentsFile, "extents file");
    markFork(vh.catalogFile, "catalog file");
    markFork(vh.attributesFile, "attributes file");
    markFork(vh.startupFile, "startup file");
    const uint64_t volBytes = uint64_t(total) * bs;
    for (uint32_t b = 0; uint64_t(b) * bs < 1536 && b < total; ++b)
        used[b] = 1;
    for (uint64_t b = (volBytes - 1024) / bs; b < total; ++b)
        used[size_t(b)] = 1;

    // ---- extents overflow records
    // A file fork's records form one chain, read the way Volume::collectExtents reads it: the
    // first record starts where the in-record extents end, each next one where the previous
    // ends, up to totalBlocks. Records sort by (file, fork, start block), so a fork's records
    // come one after the other; one that is not where the chain expects it is never read
    // (fsck_hfs and our repair remove it), and blocks it claims are not the file's.
    uint64_t chainFork = ~uint64_t(0); // (fid << 8) | fork type of the records being walked
    uint64_t chainNext = 0;            // start block the next record of that fork must have
    uint32_t chainEnd = 0;
    if (!(st = vol.extentsTree().begin(it)))
        return st;
    while (it.valid()) {
        const BTree::Rec &r = it.rec();
        if (r.keyLen >= 10 && r.dataLen >= 64) {
            const uint32_t fid = be32(r.key + 2);
            const bool special = fid < kFirstUserCatalogNodeID;
            if (!special) {
                ++out.overflowRecords;
                auto o = objs.find(fid);
                if (o == objs.end() || o->second.folder) {
                    out.add(f("extents overflow record of missing file %llu", fid));
                } else if (r.key[0] == 0x00 || r.key[0] == 0xFF) {
                    const int k = r.key[0] ? 1 : 0;
                    const uint64_t forkKey = (uint64_t(fid) << 8) | r.key[0];
                    if (forkKey != chainFork) {
                        chainFork = forkKey;
                        chainNext = o->second.inRecord[k];
                        chainEnd = o->second.totalBlocks[k];
                    }
                    const uint32_t start = be32(r.key + 6);
                    if (start == chainNext && chainNext < chainEnd) {
                        for (int i = 0; i < 8; ++i) {
                            const uint32_t c = be32(r.data + 8 * i + 4);
                            if (!c)
                                break;
                            chainNext += c;
                        }
                    } else {
                        out.add("file " + std::to_string(fid) +
                                (k ? " rsrc" : "") +
                                f(": extents overflow record at block %llu is not on the fork's chain", start));
                    }
                } else {
                    out.add(f("file %llu: extents overflow record of fork type %llu", fid, r.key[0]));
                }
            }
            for (int i = 0; i < 8; ++i) {
                uint32_t s = be32(r.data + 8 * i), c = be32(r.data + 8 * i + 4);
                if (c)
                    mark(s, c, f("overflow extents of %llu", fid));
            }
            if (fid != kBadBlockFileID)
                rawTail(r.data, f("overflow extents of %llu", fid));
        } else {
            out.add("extents overflow: malformed record");
        }
        if (!(st = it.next()))
            return st;
    }

    // ---- attribute records
    std::unordered_map<uint32_t, uint32_t> attrCount;
    if (const BTree *at = vol.attributesTree()) {
        if (!(st = at->begin(it)))
            return st;
        while (it.valid()) {
            const BTree::Rec &r = it.rec();
            if (r.keyLen >= 12 && r.dataLen >= 4) {
                const uint32_t fid = be32(r.key + 2);
                ++out.xattrRecords;
                ++attrCount[fid];
                auto o = objs.find(fid);
                if (o == objs.end())
                    out.add(f("attribute record of missing object %llu", fid));
                else if (!(o->second.flags & kHasAttributes))
                    out.add(f("object %llu has attributes but no kHasAttributes flag", fid));
                const uint32_t type = be32(r.data);
                if (type == kAttrForkData && r.dataLen >= 88) {
                    ForkData fd;
                    fd.parse(r.data + 8);
                    markFork(fd, f("attribute fork of %llu", fid));
                } else if (type == kAttrExtents && r.dataLen >= 72) {
                    for (int i = 0; i < 8; ++i) {
                        uint32_t s = be32(r.data + 8 + 8 * i), c = be32(r.data + 12 + 8 * i);
                        if (c)
                            mark(s, c, f("attribute extents of %llu", fid));
                    }
                    rawTail(r.data + 8, f("attribute extents of %llu", fid));
                }
            }
            if (!(st = it.next()))
                return st;
        }
    }
    for (const auto &kv : objs)
        if ((kv.second.flags & kHasAttributes) && !attrCount.count(kv.first))
            out.add(f("object %llu has the kHasAttributes flag but no attributes", kv.first));

    // ---- bitmap
    std::shared_ptr<Fork> af;
    if (!(st = vol.openFork(kAllocationFileID, ForkType::Data, vh.allocationFile, af)))
        return st;
    std::vector<uint8_t> bits(size_t((uint64_t(total) + 7) / 8));
    if (bits.size() > af->mappedSize())
        return Status::error(Err::Corrupt, "allocation file too small");
    if (!(st = af->read(0, bits.data(), bits.size())))
        return st;
    uint64_t leaked = 0, missing = 0;
    for (uint32_t b = 0; b < total; ++b) {
        const bool disk = (bits[b / 8] & (0x80 >> (b % 8))) != 0;
        out.bitmapUsed += disk;
        out.usedBlocks += used[b];
        if (disk && !used[b]) {
            if (leaked++ < 5)
                out.add(f("block %llu marked in the bitmap but not used", b));
            else
                ++out.problemCount;
        } else if (!disk && used[b]) {
            if (missing++ < 5)
                out.add(f("block %llu used but free in the bitmap", b));
            else
                ++out.problemCount;
        }
    }
    if (leaked || missing)
        out.add(f("bitmap: %llu blocks leaked, %llu used blocks not marked", leaked, missing));
    if (uint64_t(vh.freeBlocks) != total - out.bitmapUsed)
        out.add(f("volume header freeBlocks %llu, bitmap has %llu free", vh.freeBlocks,
                  total - out.bitmapUsed));
    return Status::success();
}

} // namespace hfs
