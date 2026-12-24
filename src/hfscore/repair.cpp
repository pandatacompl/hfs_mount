// Repairing a dirty HFS+/HFSX volume (stage 12). See repair.h for the model.
#include "repair.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <unordered_map>
#include <unordered_set>

#include "crc32.h"
#include "endian.h"
#include "hfs_format.h"
#include "hfs_probe.h"
#include "journal_write.h"
#include "unicode.h"
#include "volume.h"

namespace hfs {

namespace {

std::string fmt(const char *f, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

using u64 = unsigned long long;

// A leaf record: key content (after keyLength) and data.
struct Rec
{
    std::vector<uint8_t> key;
    std::vector<uint8_t> data;
    bool dead = false;
};

// keyLength(2) key [pad] data [pad] - as btree_write.cpp makeLeafRec().
std::vector<uint8_t> rawLeaf(const Rec &r)
{
    size_t koff = 2 + r.key.size();
    if (koff & 1)
        ++koff;
    std::vector<uint8_t> v(koff + r.data.size(), 0);
    putBe16(v.data(), uint16_t(r.key.size()));
    if (!r.key.empty())
        std::memcpy(v.data() + 2, r.key.data(), r.key.size());
    if (!r.data.empty())
        std::memcpy(v.data() + koff, r.data.data(), r.data.size());
    if (v.size() & 1)
        v.push_back(0);
    return v;
}

std::string nameText(const std::u16string &n)
{
    std::u16string s = composeNfc(catalogToPosixName(n));
    for (auto &c : s)
        if (c < 0x20)
            c = u'?';
    return toUtf8(s);
}

bool isAllZero(const std::vector<uint8_t> &v)
{
    return std::all_of(v.begin(), v.end(), [](uint8_t b) { return b == 0; });
}

// One of the three B-trees as the repair sees it.
struct Tree
{
    const char *name = "";
    uint32_t fileID = 0;
    bool present = false;
    KeyCompare cmp;
    std::shared_ptr<Fork> fork;   // on the in-memory image
    std::unique_ptr<BTree> bt;
    bool structOk = false;        // index levels, leaf chain, header counts, node map all right
    std::string structWhy;
    std::vector<uint32_t> dirtyFree; // unused nodes that are not zero (structOk trees)
    std::vector<Rec> orig;        // records as read, in key order
    std::vector<Rec> recs;        // working copy (dead = removed)
    bool rebuilt = false;
};

// Who owns a run of blocks: a catalog object (cnid) and/or a description.
struct Claim
{
    uint32_t start, count;
    uint32_t cnid;    // 0 = metadata
    const char *what; // "volume header", "extended attribute", ...
};

// Volume header attribute bit: unused B-tree nodes are zeroed (newfs sets it).
constexpr uint32_t kUnusedNodeFixBit = 1u << 31;

} // namespace

int RepairPlan::level() const
{
    int l = 0;
    for (const RepairAction &a : actions)
        l = std::max(l, a.level);
    return l;
}

namespace {

class Repairer
{
public:
    Repairer(BlockDevice &image, uint64_t off, const RepairOptions &o, RepairPlan &p)
        : m_dev(image), m_off(off), m_opt(o), m_p(p)
    {
        m_now = o.now ? o.now : macNow();
    }
    void run();

private:
    // reporting
    void act(int level, const std::string &code, const std::string &text)
    {
        m_p.actions.push_back(RepairAction{level, code, text});
    }
    void refuse(const std::string &why) { m_p.refusals.push_back(why); }
    void damaged(const std::string &s) { m_p.damagedFiles.push_back(s); }
    bool refused() const { return !m_p.refusals.empty(); }

    // steps
    bool loadHeader();
    bool openSpecialFork(uint32_t fileID, const ForkData &fd, std::shared_ptr<Fork> &out);
    bool loadTree(Tree &t, uint32_t fileID, const ForkData &fd, KeyCompare cmp, const char *name);
    bool readMap(const BTree &bt, std::vector<uint8_t> &bits, std::vector<uint32_t> &mapNodes,
                 std::string &why);
    void checkStructure(Tree &t);
    bool collectByScan(Tree &t);
    void rescueUnreferencedCatalogLeaves(Tree &t, const std::vector<bool> &live, const std::set<uint32_t> &isMap);
    bool parseCatalog();
    void fixNames();
    void fixOpenUnlinked();
    void fixOrphans();
    void fixHardLinks();
    void fixThreads();
    bool fixAllocation();
    void fixOverflowOrphans();
    void fixAttributes();
    void fixExtentSlots();
    void fixModes();
    void fixCounts();
    bool writeTrees();
    bool writeTree(Tree &t);
    bool rebuildTree(Tree &t);
    bool applyDiff(Tree &t);
    bool zeroDirtyFree(Tree &t);
    bool writeBitmap();
    bool fixJournal();
    bool writeHeaders();

    // catalog helpers
    uint32_t keyParent(const Rec &r) const { return be32(r.key.data()); }
    std::u16string keyName(const Rec &r) const
    {
        const size_t n = be16(r.key.data() + 4);
        std::u16string s(n, u'\0');
        for (size_t i = 0; i < n; ++i)
            s[i] = char16_t(be16(r.key.data() + 6 + 2 * i));
        return s;
    }
    int16_t recType(const Rec &r) const { return int16_t(be16(r.data.data())); }
    uint32_t recCnid(const Rec &r) const { return be32(r.data.data() + 8); }
    bool isFolder(const Rec &r) const { return recType(r) == kRecFolder; }
    static std::vector<uint8_t> catKey(uint32_t parent, const std::u16string &name)
    {
        std::vector<uint8_t> k(6 + 2 * name.size());
        putBe32(k.data(), parent);
        putBe16(k.data() + 4, uint16_t(name.size()));
        for (size_t i = 0; i < name.size(); ++i)
            putBe16(k.data() + 6 + 2 * i, uint16_t(name[i]));
        return k;
    }
    static std::vector<uint8_t> threadData(bool folder, uint32_t parent, const std::u16string &name)
    {
        std::vector<uint8_t> d(10 + 2 * name.size(), 0);
        putBe16(d.data(), uint16_t(folder ? kRecFolderThread : kRecFileThread));
        putBe32(d.data() + 4, parent);
        putBe16(d.data() + 8, uint16_t(name.size()));
        for (size_t i = 0; i < name.size(); ++i)
            putBe16(d.data() + 10 + 2 * i, uint16_t(name[i]));
        return d;
    }
    std::string objText(uint32_t cnid) const;
    std::string pathOf(uint32_t cnid) const;
    // A name not used by another child of `parent` (catalog comparison): name, else
    // "name <cnid>", truncated to 255 units.
    std::u16string freeName(uint32_t parent, const std::u16string &name, uint32_t cnid,
                            size_t skipRec) const;
    bool nameTaken(uint32_t parent, const std::u16string &name, size_t skipRec) const;
    void moveObject(uint32_t cnid, uint32_t newParent, const std::u16string &newName);
    void removeObject(uint32_t cnid); // record, thread, overflow and attribute records
    uint32_t lostAndFound();
    uint32_t newCnid();
    std::vector<size_t> extentRecords(uint32_t fileID, uint8_t forkType) const;
    std::vector<ExtentDescriptor> forkExtents(uint32_t fileID, uint8_t forkType, const ForkData &fd,
                                              bool &missing) const;
    // Marks blocks used; returns false (and the first conflicting block) if any is taken.
    bool claimFree(uint32_t start, uint32_t count, uint32_t &conflict) const;
    void claim(uint32_t start, uint32_t count, uint32_t cnid, const char *what);
    std::string ownerOf(uint32_t block, uint32_t *cnid = nullptr) const;
    void setForkExtents(uint32_t fileID, uint8_t forkType, ForkData &fd,
                        const std::vector<ExtentDescriptor> &ext);

    BlockDevice &m_dev;
    uint64_t m_off;
    RepairOptions m_opt;
    RepairPlan &m_p;
    uint32_t m_now = 0;

    VolumeHeader m_vh, m_vhOrig;
    bool m_usedAlternate = false;
    uint32_t m_bs = 0, m_total = 0;
    uint64_t m_areaSize = 0;
    bool m_binary = false;

    Tree m_ext, m_cat, m_attr;
    std::unordered_map<uint32_t, size_t> m_obj; // CNID -> catalog record index
    std::unordered_map<uint32_t, size_t> m_thr; // CNID -> thread record index
    uint32_t m_maxCnid = 0;
    uint32_t m_privData = 0;
    uint32_t m_lostFound = 0;
    std::vector<bool> m_used;
    std::vector<Claim> m_claims;
    std::vector<ExtentDescriptor> m_allocExt, m_badBlocks;
};

// ---------------------------------------------------------------- volume header

bool headerOk(const VolumeHeader &vh)
{
    return ((vh.signature == 0x482B && vh.version == 4) || (vh.signature == 0x4858 && vh.version == 5)) &&
           vh.blockSize >= 512 && !(vh.blockSize & (vh.blockSize - 1)) && vh.totalBlocks &&
           vh.catalogFile.logicalSize && vh.extentsFile.logicalSize;
}

bool Repairer::loadHeader()
{
    uint8_t h[512];
    if (!m_dev.readAt(m_off + 1024, h, sizeof h)) {
        refuse(fmt("cannot read the volume header (win32 %u): image the medium first", m_dev.lastError()));
        return false;
    }
    m_vh.parse(h);
    m_areaSize = m_opt.areaSize ? m_opt.areaSize : (m_dev.size() > m_off ? m_dev.size() - m_off : 0);
    if (!headerOk(m_vh)) {
        VolumeHeader alt;
        if (m_areaSize >= 2048 && m_dev.readAt(m_off + m_areaSize - 1024, h, sizeof h)) {
            alt.parse(h);
            if (headerOk(alt)) {
                m_vh = alt;
                m_usedAlternate = true;
            }
        }
        if (!m_usedAlternate) {
            refuse("volume header and alternate volume header are both unusable");
            return false;
        }
    }
    m_vhOrig = m_vh;
    m_bs = m_vh.blockSize;
    m_total = m_vh.totalBlocks;
    if (m_off + uint64_t(m_total) * m_bs > m_dev.size()) {
        refuse(fmt("the volume (%llu blocks of %u bytes) extends beyond the end of the device "
                   "(truncated image?)", u64(m_total), m_bs));
        return false;
    }
    if (m_usedAlternate) {
        act(2, "primary-header", "primary volume header is damaged: rewritten from the alternate header");
        // The alternate header lives at the end of the volume described by it; if the area is
        // larger (partition end) both places get the header below.
    }
    return true;
}

// ---------------------------------------------------------------- B-trees

bool Repairer::openSpecialFork(uint32_t fileID, const ForkData &fd, std::shared_ptr<Fork> &out)
{
    bool missing = false;
    std::vector<ExtentDescriptor> ext = forkExtents(fileID, 0, fd, missing);
    uint64_t blocks = 0;
    for (const auto &e : ext) {
        if (uint64_t(e.startBlock) + e.blockCount > m_total) {
            refuse(fmt("special file %u has an extent beyond the volume end", fileID));
            return false;
        }
        blocks += e.blockCount;
    }
    if (missing || blocks * m_bs < fd.logicalSize) {
        refuse(fmt("special file %u: extents cover %llu of %llu bytes", fileID, u64(blocks * m_bs),
                   u64(fd.logicalSize)));
        return false;
    }
    out = std::make_shared<Fork>(m_dev, m_off, m_bs, fd.logicalSize, std::move(ext));
    return true;
}

bool Repairer::readMap(const BTree &bt, std::vector<uint8_t> &bits, std::vector<uint32_t> &mapNodes,
                       std::string &why)
{
    bits.clear();
    mapNodes.clear();
    NodePtr h;
    Status st = bt.loadNode(0, h);
    if (!st || h->kind != kNodeHeader || h->numRecords() < 3) {
        why = st ? "header node has no map record" : describe(st);
        return false;
    }
    bits.insert(bits.end(), h->record(2), h->record(2) + h->recordLen(2));
    uint32_t next = h->fLink, hops = 0;
    while (next) {
        if (++hops > bt.header().totalNodes) {
            why = "map node chain loops";
            return false;
        }
        NodePtr m;
        if (!(st = bt.loadNode(next, m)) || m->kind != kNodeMap || m->numRecords() < 1) {
            why = st ? fmt("map chain reaches node %u, which is not a map node", next) : describe(st);
            return false;
        }
        mapNodes.push_back(next);
        bits.insert(bits.end(), m->record(0), m->record(0) + m->recordLen(0));
        next = m->fLink;
    }
    return true;
}

void Repairer::checkStructure(Tree &t)
{
    const BTree &bt = *t.bt;
    const BTreeHeader &h = bt.header();
    t.structOk = false;
    uint64_t seen = 0;
    Status st = bt.verify(&seen);
    if (!st) {
        t.structWhy = describe(st);
        return;
    }
    std::vector<uint8_t> bits;
    std::vector<uint32_t> mapNodes;
    if (!readMap(bt, bits, mapNodes, t.structWhy))
        return;
    if (uint64_t(bits.size()) * 8 < h.totalNodes) {
        t.structWhy = "node map does not cover every node";
        return;
    }
    // Nodes in use: header, map nodes, every node reachable from the root.
    std::vector<bool> inUse(h.totalNodes, false);
    inUse[0] = true;
    for (uint32_t m : mapNodes)
        inUse[m] = true;
    if (h.treeDepth) {
        std::vector<uint32_t> stack{h.rootNode};
        while (!stack.empty()) {
            const uint32_t n = stack.back();
            stack.pop_back();
            if (inUse[n]) {
                t.structWhy = fmt("node %u used twice", n);
                return;
            }
            inUse[n] = true;
            NodePtr node;
            if (!(st = bt.loadNode(n, node))) {
                t.structWhy = describe(st);
                return;
            }
            if (node->kind != kNodeIndex)
                continue;
            for (uint16_t i = 0; i < node->numRecords(); ++i) {
                BTree::Rec r;
                if (!(st = bt.parseRec(*node, i, r))) {
                    t.structWhy = describe(st);
                    return;
                }
                stack.push_back(be32(r.data));
            }
        }
    }
    uint64_t used = 0, wrong = 0;
    for (uint32_t k = 0; k < h.totalNodes; ++k) {
        const bool bit = (bits[k / 8] & (0x80 >> (k % 8))) != 0;
        used += inUse[k];
        if (bit != inUse[k] && wrong++ == 0)
            t.structWhy = fmt("node map: node %u is %s but marked %s", k, inUse[k] ? "in use" : "free",
                              bit ? "used" : "free");
    }
    if (wrong)
        return;
    // fsck_hfs compares the whole map record, so bits past the last node must be clear too
    for (uint64_t k = h.totalNodes; k < uint64_t(bits.size()) * 8; ++k)
        if (bits[size_t(k / 8)] & (0x80 >> (k % 8))) {
            t.structWhy = fmt("node map: bit %llu set past the last node (%u)", u64(k), h.totalNodes);
            return;
        }
    if (h.freeNodes != h.totalNodes - used) {
        t.structWhy = fmt("header freeNodes %u, counted %llu", h.freeNodes, u64(h.totalNodes - used));
        return;
    }
    t.structOk = true;
    // fsck_hfs: "Unused node is not erased".
    std::vector<uint8_t> buf(h.nodeSize);
    for (uint32_t k = 0; k < h.totalNodes; ++k) {
        if (inUse[k])
            continue;
        if (!(st = t.fork->read(uint64_t(k) * h.nodeSize, buf.data(), buf.size()))) {
            refuse(std::string(t.name) + " B-tree: " + describe(st) + " (image the medium first)");
            return;
        }
        if (!isAllZero(buf))
            t.dirtyFree.push_back(k);
    }
}

// Records of a damaged tree: every leaf node that is live by any evidence: marked used in the
// node map, reached from the root through the index nodes that still parse, or reached along
// the leaf chain. (The map alone is not enough: a damaged map byte would hide live leaves and
// the rebuild would drop their records.) A live node that does not parse, a leaf whose records
// are out of order, or two different copies of one key stop the repair (records could be
// lost or resurrected otherwise).
bool Repairer::collectByScan(Tree &t)
{
    const BTree &bt = *t.bt;
    const BTreeHeader &h = bt.header();
    std::vector<uint8_t> bits;
    std::vector<uint32_t> mapNodes;
    std::string why;
    if (!readMap(bt, bits, mapNodes, why)) {
        refuse(std::string(t.name) + " B-tree: structure damaged (" + t.structWhy +
               ") and node map unreadable (" + why + "): cannot tell live leaf nodes from stale ones");
        return false;
    }
    std::set<uint32_t> isMap(mapNodes.begin(), mapNodes.end());
    std::vector<bool> live(h.totalNodes, false);
    for (uint32_t k = 1; k < h.totalNodes; ++k)
        live[k] = k / 8 < bits.size() && (bits[k / 8] & (0x80 >> (k % 8))) && !isMap.count(k);
    std::vector<bool> pointedTo(h.totalNodes, false); // by an index record or the leaf chain
    // A pointer counts only if the node agrees with it (else a damaged pointer could bring a
    // stale node, deleted records, back): right height and, below an index record, a first
    // key equal to the index key. A node that does not parse counts (-> refusal, not loss).
    auto firstKey = [&](const BTreeNode &n, BTree::Rec &r) { return n.numRecords() && bt.parseRec(n, 0, r).ok(); };
    if (h.treeDepth && h.rootNode && h.rootNode < h.totalNodes) {
        std::vector<bool> seen(h.totalNodes, false);
        live[h.rootNode] = pointedTo[h.rootNode] = true;
        std::vector<uint32_t> stack{h.rootNode};
        while (!stack.empty()) {
            const uint32_t n = stack.back();
            stack.pop_back();
            if (seen[n])
                continue;
            seen[n] = true;
            NodePtr node;
            if (!bt.loadNode(n, node) || node->kind != kNodeIndex || node->height < 2)
                continue;
            for (uint16_t i = 0; i < node->numRecords(); ++i) {
                BTree::Rec r;
                if (!bt.parseRec(*node, i, r) || r.dataLen < 4)
                    continue;
                const uint32_t c = be32(r.data);
                if (!c || c >= h.totalNodes || isMap.count(c) || seen[c])
                    continue;
                NodePtr child;
                BTree::Rec cr;
                if (!bt.loadNode(c, child)) {
                    live[c] = pointedTo[c] = true;
                    continue;
                }
                if (child->height + 1 != node->height || !firstKey(*child, cr) ||
                    t.cmp(cr.key, cr.keyLen, r.key, r.keyLen) != 0)
                    continue;
                live[c] = pointedTo[c] = true;
                stack.push_back(c);
            }
        }
    }
    // leaf chain from the header's first leaf: leaves whose keys keep ascending
    {
        std::vector<uint8_t> lastKey;
        std::vector<bool> seen(h.totalNodes, false);
        for (uint32_t n = h.firstLeafNode; n && n < h.totalNodes && !seen[n] && !isMap.count(n);) {
            seen[n] = true;
            NodePtr node;
            BTree::Rec fr, lr;
            if (!bt.loadNode(n, node)) {
                live[n] = pointedTo[n] = true;
                break;
            }
            if (node->kind != kNodeLeaf || node->height != 1 || !firstKey(*node, fr) ||
                !bt.parseRec(*node, node->numRecords() - 1, lr) ||
                (!lastKey.empty() && t.cmp(lastKey.data(), lastKey.size(), fr.key, fr.keyLen) >= 0))
                break;
            live[n] = pointedTo[n] = true;
            lastKey.assign(lr.key, lr.key + lr.keyLen);
            n = node->fLink;
        }
    }
    struct Item
    {
        Rec rec;
        uint32_t node;
    };
    std::vector<Item> items;
    bool unorderedNoted = false; // one action per leaf node
    for (uint32_t k = 1; k < h.totalNodes; ++k) {
        if (!live[k])
            continue;
        NodePtr node;
        Status st = bt.loadNode(k, node);
        if (!st) {
            // An all-zero node only the map marks: a stale map bit (the rebuild clears it). An
            // all-zero node the tree points at is missing (its records are gone, or the tree
            // file's extents are wrong): stop.
            std::vector<uint8_t> raw(h.nodeSize);
            const bool zero = t.fork->read(uint64_t(k) * h.nodeSize, raw.data(), raw.size()) && isAllZero(raw);
            if (zero && !pointedTo[k])
                continue;
            refuse(std::string(t.name) + " B-tree: node " + std::to_string(k) +
                   (zero ? " is part of the tree but all zeros (lost, or the tree file's extents are damaged); "
                           "its records would be lost"
                         : " is in use but unreadable (" + describe(st) + "); its records would be lost"));
            return false;
        }
        if (node->kind == kNodeIndex && node->height >= 2)
            continue; // rebuilt from the leaves
        if (node->kind != kNodeLeaf) {
            // a leaf whose kind or height byte was damaged would otherwise be skipped silently
            refuse(fmt("%s B-tree: node %u is in use but is neither a leaf nor an index node above the "
                       "leaves (kind %d, height %u); its records would be lost",
                       t.name, k, int(node->kind), unsigned(node->height)));
            return false;
        }
        if (node->height != 1) {
            refuse(fmt("%s B-tree: leaf node %u has height %u", t.name, k, node->height));
            return false;
        }
        for (uint16_t i = 0; i < node->numRecords(); ++i) {
            BTree::Rec r;
            if (!(st = bt.parseRec(*node, i, r))) {
                refuse(std::string(t.name) + " B-tree: " + describe(st));
                return false;
            }
            Item it;
            it.rec.key.assign(r.key, r.key + r.keyLen);
            it.rec.data.assign(r.data, r.data + r.dataLen);
            it.node = k;
            // Keys out of order inside a leaf (a torn node write): every record parsed, so the
            // sort below puts them right; copies of one key are settled further down.
            if (i && !unorderedNoted &&
                t.cmp(items.back().rec.key.data(), items.back().rec.key.size(), r.key, r.keyLen) >= 0) {
                act(2, "leaf-order",
                    fmt("%s B-tree: keys out of order inside leaf node %u (first at record %u): "
                        "the records are sorted again",
                        t.name, k, unsigned(i)));
                unorderedNoted = true;
            }
            items.push_back(std::move(it));
        }
        unorderedNoted = false;
    }
    std::stable_sort(items.begin(), items.end(), [&](const Item &a, const Item &b) {
        return t.cmp(a.rec.key.data(), a.rec.key.size(), b.rec.key.data(), b.rec.key.size()) < 0;
    });
    // The leaf the index leads a key to (0: no clean path). Used to settle two different
    // copies of one key: a split cut after the new node and the index records but before the
    // old node was shortened (unjournaled writing, stage 14) leaves the moved records in both;
    // the copy where the index leads is the newer one, the old node's copy is stale.
    auto routedLeaf = [&](const std::vector<uint8_t> &key) -> uint32_t {
        uint32_t n = h.rootNode;
        for (int depth = 0; depth < 16 && n && n < h.totalNodes; ++depth) {
            NodePtr node;
            if (!bt.loadNode(n, node))
                return 0;
            if (node->kind == kNodeLeaf)
                return n;
            if (node->kind != kNodeIndex || node->numRecords() == 0)
                return 0;
            uint32_t child = 0;
            for (uint16_t i = 0; i < node->numRecords(); ++i) {
                BTree::Rec r;
                if (!bt.parseRec(*node, i, r) || r.dataLen < 4)
                    return 0;
                if (i && t.cmp(r.key, r.keyLen, key.data(), key.size()) > 0)
                    break;
                child = be32(r.data);
            }
            n = child;
        }
        return 0;
    };
    for (size_t i = 0; i < items.size(); ++i) {
        if (i && t.cmp(items[i - 1].rec.key.data(), items[i - 1].rec.key.size(), items[i].rec.key.data(),
                       items[i].rec.key.size()) == 0) {
            if (items[i - 1].rec.data != items[i].rec.data || items[i - 1].rec.key != items[i].rec.key) {
                const uint32_t a = items[i - 1].node, b = items[i].node;
                const uint32_t routed = routedLeaf(items[i].rec.key);
                if (routed != a && routed != b && a == b && t.fileID == kAttributesFileID) {
                    // Two versions of one extended attribute in the same leaf (a torn in-place
                    // update): nothing says which is newer, and an xattr is metadata, not file
                    // data. The later one in the node is kept; the earlier is reported.
                    const auto &x = items[i - 1].rec.data, &y = items[i].rec.data;
                    size_t diffs = 0;
                    for (size_t q = 0; q < x.size() && q < y.size(); ++q)
                        diffs += x[q] != y[q];
                    act(2, "duplicate-attribute",
                        fmt("%s B-tree: two versions of one attribute in leaf node %u (%zu of %zu bytes "
                            "differ): the later one in the node is kept",
                            t.name, a, diffs, x.size()));
                    t.orig.back() = items[i].rec;
                    continue;
                }
                if (routed != a && routed != b) {
                    std::string kh;
                    for (size_t q = 0; q < items[i].rec.key.size() && q < 48; ++q)
                        kh += fmt("%02x", items[i].rec.key[q]);
                    refuse(fmt("%s B-tree: two different records with the same key in nodes %u and %u "
                               "(key %s, data %zu and %zu bytes)",
                               t.name, a, b, kh.c_str(), items[i - 1].rec.data.size(),
                               items[i].rec.data.size()));
                    return false;
                }
                act(1, "duplicate-record",
                    fmt("%s B-tree: two copies of a record in nodes %u and %u (an interrupted node split): "
                        "the one in node %u, where the index leads, is kept",
                        t.name, a, b, routed));
                if (routed == b)
                    t.orig.back() = items[i].rec;
                continue;
            }
            continue; // identical copy (a split interrupted half-way)
        }
        t.orig.push_back(items[i].rec);
    }
    if (t.fileID == kCatalogFileID)
        rescueUnreferencedCatalogLeaves(t, live, isMap);
    return true;
}

// Leaf nodes the node map calls free and nobody points to can hold stale records (deleted
// files) or live ones whose map bit and index record were lost in a torn write. Dropping them
// lost 3470 files (72 GB) on a lab disk. A file record from such a node is kept when the
// evidence says it is alive: no live record has its key or CNID, it has data, and every block of
// its inline extents is marked used in the allocation bitmap as it is on disk. The folders
// above it are brought back as far as they are needed (the others stay dropped). Records of
// deleted files whose blocks were reused since still pass, a cross-link then decides (the file
// changed last keeps the block).
void Repairer::rescueUnreferencedCatalogLeaves(Tree &t, const std::vector<bool> &live, const std::set<uint32_t> &isMap)
{
    const BTree &bt = *t.bt;
    const BTreeHeader &h = bt.header();
    std::shared_ptr<Fork> af;
    if (!openSpecialFork(kAllocationFileID, m_vh.allocationFile, af))
        return;
    const uint64_t bmBytes = (uint64_t(m_total) + 7) / 8;
    std::vector<uint8_t> bm;
    bm.resize(size_t(bmBytes));
    if (!af->read(0, bm.data(), bm.size()))
        return; // without the bitmap there is no evidence
    auto used = [&](uint64_t start, uint64_t count) {
        if (start + count > m_total)
            return false;
        for (uint64_t b = start; b < start + count; ++b)
            if (!(bm[size_t(b / 8)] & (0x80 >> (b % 8))))
                return false;
        return true;
    };
    auto forkEvidence = [&](const uint8_t *p, bool &nonEmpty) {
        ForkData fd;
        fd.parse(p);
        if (fd.logicalSize)
            nonEmpty = true;
        uint64_t blocks = 0;
        for (const ExtentDescriptor &e : fd.extents) {
            if (!e.blockCount)
                break;
            if (!used(e.startBlock, e.blockCount))
                return false;
            blocks += e.blockCount;
        }
        return !fd.logicalSize || blocks > 0;
    };
    auto recType16 = [](const Rec &r) { return r.data.size() >= 12 ? int(int16_t(be16(r.data.data()))) : 0; };
    auto cnidOf = [](const Rec &r) { return be32(r.data.data() + 8); };

    std::set<uint32_t> liveCnid;
    for (const Rec &r : t.orig) {
        const int ty = recType16(r);
        if (ty == kRecFile || ty == kRecFolder)
            liveCnid.insert(cnidOf(r));
    }
    auto isLiveKey = [&](const std::vector<uint8_t> &key) {
        auto it = std::lower_bound(t.orig.begin(), t.orig.end(), key, [&](const Rec &a, const std::vector<uint8_t> &k) {
            return t.cmp(a.key.data(), a.key.size(), k.data(), k.size()) < 0;
        });
        return it != t.orig.end() && t.cmp(it->key.data(), it->key.size(), key.data(), key.size()) == 0;
    };
    struct Cand
    {
        Rec rec;
        uint32_t node;
    };
    std::vector<Cand> files;
    std::map<uint32_t, Cand> folders; // cnid -> newest
    auto newer = [&](const Rec &a, const Rec &b) { // is a newer than b
        return std::max(be32(a.data.data() + 16), be32(a.data.data() + 20)) >
               std::max(be32(b.data.data() + 16), be32(b.data.data() + 20));
    };
    for (uint32_t k = 1; k < h.totalNodes; ++k) {
        if (live[k] || isMap.count(k))
            continue;
        NodePtr node;
        if (!bt.loadNode(k, node) || node->kind != kNodeLeaf || node->height != 1)
            continue;
        std::vector<Cand> here;
        bool ok = true;
        for (uint16_t i = 0; i < node->numRecords(); ++i) {
            BTree::Rec r;
            if (!bt.parseRec(*node, i, r)) {
                ok = false;
                break;
            }
            Cand c;
            c.rec.key.assign(r.key, r.key + r.keyLen);
            c.rec.data.assign(r.data, r.data + r.dataLen);
            c.node = k;
            const int ty = recType16(c.rec);
            if ((ty == kRecFile && c.rec.data.size() >= kFileRecordSize) ||
                (ty == kRecFolder && c.rec.data.size() >= kFolderRecordSize))
                here.push_back(std::move(c));
        }
        if (!ok)
            continue; // a node that does not parse is no evidence of anything
        for (Cand &c : here) {
            const uint32_t id = cnidOf(c.rec);
            // (nextCatalogID is no evidence: a torn header write leaves it below the CNIDs in use;
            // fixCounts raises it)
            if (liveCnid.count(id) || isLiveKey(c.rec.key))
                continue;
            if (recType16(c.rec) == kRecFolder) {
                auto f = folders.find(id);
                if (f == folders.end() || newer(c.rec, f->second.rec))
                    folders[id] = c;
                continue;
            }
            bool nonEmpty = false;
            if (!forkEvidence(c.rec.data.data() + 88, nonEmpty) || !forkEvidence(c.rec.data.data() + 168, nonEmpty) ||
                !nonEmpty)
                continue;
            files.push_back(std::move(c));
        }
    }
    if (files.empty())
        return;
    // one record per key and per CNID: the newest
    std::sort(files.begin(), files.end(), [&](const Cand &a, const Cand &b) {
        const int c = t.cmp(a.rec.key.data(), a.rec.key.size(), b.rec.key.data(), b.rec.key.size());
        if (c) return c < 0;
        if (newer(a.rec, b.rec) != newer(b.rec, a.rec)) return newer(a.rec, b.rec);
        return a.node > b.node;
    });
    std::vector<Cand> keep;
    std::set<uint32_t> keptCnid;
    for (Cand &c : files) {
        if (!keep.empty() && t.cmp(keep.back().rec.key.data(), keep.back().rec.key.size(), c.rec.key.data(),
                                   c.rec.key.size()) == 0)
            continue;
        if (!keptCnid.insert(cnidOf(c.rec)).second)
            continue;
        keep.push_back(std::move(c));
    }
    // folders above the kept files, when no live folder has that CNID
    std::vector<Cand> keepFolders;
    std::set<uint32_t> haveFolder, work;
    for (const Rec &r : t.orig)
        if (recType16(r) == kRecFolder)
            haveFolder.insert(cnidOf(r));
    for (const Cand &c : keep)
        work.insert(be32(c.rec.key.data()));
    size_t folderRounds = 0;
    while (!work.empty() && folderRounds++ < 64) {
        std::set<uint32_t> next;
        for (uint32_t id : work) {
            if (id < 16 || haveFolder.count(id))
                continue;
            auto f = folders.find(id);
            if (f == folders.end() || isLiveKey(f->second.rec.key))
                continue;
            haveFolder.insert(id);
            keepFolders.push_back(f->second);
            next.insert(be32(f->second.rec.key.data()));
        }
        work = std::move(next);
    }
    for (Cand &c : keep)
        t.orig.push_back(std::move(c.rec));
    for (Cand &c : keepFolders)
        t.orig.push_back(std::move(c.rec));
    std::stable_sort(t.orig.begin(), t.orig.end(), [&](const Rec &a, const Rec &b) {
        return t.cmp(a.key.data(), a.key.size(), b.key.data(), b.key.size()) < 0;
    });
    act(2, "unreferenced-leaf-records",
        fmt("%s B-tree: %zu file record(s) and %zu folder record(s) found in leaf nodes that the node map and the "
            "index do not reach are kept: their blocks are allocated and no live record has their key or CNID",
            t.name, keep.size(), keepFolders.size()));
}

bool Repairer::loadTree(Tree &t, uint32_t fileID, const ForkData &fd, KeyCompare cmp, const char *name)
{
    t.name = name;
    t.fileID = fileID;
    t.cmp = std::move(cmp);
    t.present = true;
    if (!openSpecialFork(fileID, fd, t.fork))
        return false;
    Status st = BTree::open(t.fork, t.cmp, name, t.bt, 64);
    if (!st) {
        refuse(std::string(name) + " B-tree: header node unusable (" + describe(st) +
               "); the node size and layout cannot be trusted");
        return false;
    }
    checkStructure(t);
    if (refused())
        return false;
    if (t.structOk) {
        BTree::Iterator it;
        if (!(st = t.bt->begin(it))) {
            refuse(std::string(name) + " B-tree: " + describe(st));
            return false;
        }
        while (it.valid()) {
            Rec r;
            r.key.assign(it.rec().key, it.rec().key + it.rec().keyLen);
            r.data.assign(it.rec().data, it.rec().data + it.rec().dataLen);
            t.orig.push_back(std::move(r));
            if (!(st = it.next())) {
                refuse(std::string(name) + " B-tree: " + describe(st));
                return false;
            }
        }
    } else {
        if (!m_opt.structural) {
            refuse(std::string(name) + " B-tree is damaged (" + t.structWhy +
                   ") and structural repair is off");
            return false;
        }
        if (!collectByScan(t))
            return false;
    }
    t.recs = t.orig;
    return true;
}

// ---------------------------------------------------------------- forks / extents

std::vector<size_t> Repairer::extentRecords(uint32_t fileID, uint8_t forkType) const
{
    // m_ext.recs is sorted by (fileID, forkType, startBlock); binary search the first.
    std::vector<size_t> out;
    uint8_t key[10] = {forkType, 0};
    putBe32(key + 2, fileID);
    putBe32(key + 6, 0);
    const auto &v = m_ext.recs;
    size_t lo = 0, hi = v.size();
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (compareExtentKeys(v[mid].key.data(), v[mid].key.size(), key, sizeof key) < 0)
            lo = mid + 1;
        else
            hi = mid;
    }
    for (size_t i = lo; i < v.size(); ++i) {
        if (v[i].key.size() < 10 || be32(v[i].key.data() + 2) != fileID || v[i].key[0] != forkType)
            break;
        if (!v[i].dead)
            out.push_back(i);
    }
    // records appended by the repair itself are at the end (unsorted)
    for (size_t i = m_ext.orig.size(); i < v.size(); ++i)
        if (!v[i].dead && v[i].key.size() >= 10 && be32(v[i].key.data() + 2) == fileID &&
            v[i].key[0] == forkType && std::find(out.begin(), out.end(), i) == out.end())
            out.push_back(i);
    return out;
}

std::vector<ExtentDescriptor> Repairer::forkExtents(uint32_t fileID, uint8_t forkType, const ForkData &fd,
                                                    bool &missing) const
{
    std::vector<ExtentDescriptor> ext;
    uint64_t blocks = 0;
    missing = false;
    for (const auto &e : fd.extents) {
        if (!e.blockCount)
            break;
        ext.push_back(e);
        blocks += e.blockCount;
    }
    if (blocks >= fd.totalBlocks || fileID == kExtentsFileID)
        return ext;
    std::map<uint32_t, size_t> byStart;
    for (size_t i : extentRecords(fileID, forkType))
        if (m_ext.recs[i].data.size() >= 64)
            byStart[be32(m_ext.recs[i].key.data() + 6)] = i;
    while (blocks < fd.totalBlocks) {
        auto it = byStart.find(uint32_t(blocks));
        if (it == byStart.end()) {
            missing = true;
            break;
        }
        const uint8_t *d = m_ext.recs[it->second].data.data();
        const uint64_t before = blocks;
        for (int i = 0; i < 8; ++i) {
            ExtentDescriptor e{be32(d + 8 * i), be32(d + 8 * i + 4)};
            if (!e.blockCount)
                break;
            ext.push_back(e);
            blocks += e.blockCount;
        }
        if (blocks == before) {
            missing = true;
            break;
        }
    }
    return ext;
}

bool Repairer::claimFree(uint32_t start, uint32_t count, uint32_t &conflict) const
{
    for (uint32_t b = start; b < start + count; ++b)
        if (m_used[b]) {
            conflict = b;
            return false;
        }
    return true;
}

void Repairer::claim(uint32_t start, uint32_t count, uint32_t cnid, const char *what)
{
    for (uint32_t b = start; b < start + count; ++b)
        m_used[b] = true;
    if (!count)
        return;
    if (!m_claims.empty() && m_claims.back().cnid == cnid && m_claims.back().what == what &&
        m_claims.back().start + m_claims.back().count == start)
        m_claims.back().count += count;
    else
        m_claims.push_back(Claim{start, count, cnid, what});
}

std::string Repairer::ownerOf(uint32_t block, uint32_t *cnid) const
{
    if (cnid)
        *cnid = 0;
    for (const Claim &c : m_claims) {
        if (block < c.start || block - c.start >= c.count)
            continue;
        if (cnid)
            *cnid = c.cnid;
        if (c.cnid && c.what)
            return std::string(c.what) + " of " + objText(c.cnid);
        return c.cnid ? objText(c.cnid) : std::string(c.what ? c.what : "?");
    }
    return "?";
}

// Rewrites in-record extents + overflow records of a fork (records of the fork are replaced).
void Repairer::setForkExtents(uint32_t fileID, uint8_t forkType, ForkData &fd,
                              const std::vector<ExtentDescriptor> &ext)
{
    for (size_t i : extentRecords(fileID, forkType))
        m_ext.recs[i].dead = true;
    for (auto &e : fd.extents)
        e = ExtentDescriptor();
    uint64_t blocks = 0;
    for (size_t i = 0; i < ext.size(); ++i) {
        if (i < 8) {
            fd.extents[i] = ext[i];
        } else if ((i - 8) % 8 == 0) {
            Rec r;
            r.key.assign(10, 0);
            r.key[0] = forkType;
            putBe32(r.key.data() + 2, fileID);
            putBe32(r.key.data() + 6, uint32_t(blocks));
            r.data.assign(64, 0);
            for (size_t j = 0; j < 8 && i + j < ext.size(); ++j) {
                putBe32(r.data.data() + 8 * j, ext[i + j].startBlock);
                putBe32(r.data.data() + 8 * j + 4, ext[i + j].blockCount);
            }
            m_ext.recs.push_back(std::move(r));
        }
        blocks += ext[i].blockCount;
    }
}

// ---------------------------------------------------------------- catalog

std::string Repairer::objText(uint32_t cnid) const
{
    auto it = m_obj.find(cnid);
    if (it == m_obj.end())
        return fmt("CNID %u", cnid);
    return "'" + pathOf(cnid) + fmt("' (CNID %u)", cnid);
}

std::string Repairer::pathOf(uint32_t cnid) const
{
    std::vector<std::string> parts;
    std::unordered_set<uint32_t> seen;
    uint32_t c = cnid;
    while (c != kRootFolderID && seen.insert(c).second) {
        auto it = m_obj.find(c);
        if (it == m_obj.end()) {
            parts.push_back(fmt("<%u>", c));
            break;
        }
        const Rec &r = m_cat.recs[it->second];
        parts.push_back(nameText(keyName(r)));
        c = keyParent(r);
    }
    std::string s;
    for (auto it = parts.rbegin(); it != parts.rend(); ++it)
        s += "/" + *it;
    return s.empty() ? "/" : s;
}

bool Repairer::parseCatalog()
{
    for (size_t i = 0; i < m_cat.recs.size(); ++i) {
        const Rec &r = m_cat.recs[i];
        if (r.key.size() < 6 || r.data.size() < 2 || r.key.size() != 6 + 2 * size_t(be16(r.key.data() + 4)) ||
            be16(r.key.data() + 4) > 255) {
            refuse(fmt("catalog record %llu: malformed key", u64(i)));
            return false;
        }
        const int16_t type = recType(r);
        if ((type == kRecFolder && r.data.size() >= kFolderRecordSize) ||
            (type == kRecFile && r.data.size() >= kFileRecordSize)) {
            const uint32_t cnid = recCnid(r);
            if (cnid < kFirstUserCatalogNodeID && cnid != kRootFolderID) {
                refuse(fmt("catalog: object with reserved CNID %u", cnid));
                return false;
            }
            if (!m_obj.emplace(cnid, i).second) {
                refuse(fmt("catalog: CNID %u has two file/folder records ('%s' and '%s')", cnid,
                           nameText(keyName(m_cat.recs[m_obj[cnid]])).c_str(), nameText(keyName(r)).c_str()));
                return false;
            }
            m_maxCnid = std::max(m_maxCnid, cnid);
        } else if ((type == kRecFolderThread || type == kRecFileThread) && r.data.size() >= 10) {
            m_thr[keyParent(r)] = i;
        } else {
            refuse(fmt("catalog: record of unknown type %d (%llu bytes) under parent %u", type,
                       u64(r.data.size()), keyParent(r)));
            return false;
        }
    }
    auto root = m_obj.find(kRootFolderID);
    if (root == m_obj.end() || !isFolder(m_cat.recs[root->second]) ||
        keyParent(m_cat.recs[root->second]) != kRootParentID) {
        refuse("catalog: the root folder record is missing or not a folder");
        return false;
    }
    for (const auto &kv : m_obj) {
        const Rec &r = m_cat.recs[kv.second];
        if (isFolder(r) && keyParent(r) == kRootFolderID && keyName(r) == privateDataFolderName())
            m_privData = kv.first;
    }
    return true;
}

bool Repairer::nameTaken(uint32_t parent, const std::u16string &name, size_t skipRec) const
{
    const std::vector<uint8_t> k = catKey(parent, name);
    for (const auto &kv : m_obj) {
        if (kv.second == skipRec)
            continue;
        const Rec &r = m_cat.recs[kv.second];
        if (!r.dead && m_cat.cmp(r.key.data(), r.key.size(), k.data(), k.size()) == 0)
            return true;
    }
    return false;
}

std::u16string Repairer::freeName(uint32_t parent, const std::u16string &name, uint32_t cnid,
                                  size_t skipRec) const
{
    if (!name.empty() && !nameTaken(parent, name, skipRec))
        return name;
    const std::u16string suffix = fromUtf8(" " + std::to_string(cnid));
    std::u16string base = name.empty() ? fromUtf8("unnamed") : name;
    if (base.size() + suffix.size() > 255)
        base.resize(255 - suffix.size());
    std::u16string n = base + suffix;
    for (int k = 2; nameTaken(parent, n, skipRec) && k < 1000; ++k)
        n = base + suffix + fromUtf8("-" + std::to_string(k));
    return n;
}

uint32_t Repairer::newCnid()
{
    uint32_t c = std::max<uint32_t>(m_vh.nextCatalogID, m_maxCnid + 1);
    c = std::max<uint32_t>(c, kFirstUserCatalogNodeID);
    m_maxCnid = c;
    m_vh.nextCatalogID = c + 1;
    return c;
}

uint32_t Repairer::lostAndFound()
{
    if (m_lostFound)
        return m_lostFound;
    const std::u16string want = u"lost+found";
    for (const auto &kv : m_obj) {
        const Rec &r = m_cat.recs[kv.second];
        if (!r.dead && isFolder(r) && keyParent(r) == kRootFolderID &&
            compareNames(m_binary, keyName(r), want) == 0)
            return m_lostFound = kv.first;
    }
    const uint32_t cnid = newCnid();
    const std::u16string name = freeName(kRootFolderID, want, cnid, SIZE_MAX);
    const Rec &root = m_cat.recs[m_obj[kRootFolderID]];
    Rec f;
    f.key = catKey(kRootFolderID, name);
    f.data.assign(kFolderRecordSize, 0);
    putBe16(f.data.data(), uint16_t(kRecFolder));
    putBe16(f.data.data() + 2, uint16_t(be16(root.data.data() + 2) & kHasFolderCount));
    putBe32(f.data.data() + 8, cnid);
    for (size_t o : {12, 16, 20, 24})
        putBe32(f.data.data() + o, m_now);
    putBe32(f.data.data() + 32, m_opt.ownerID);
    putBe32(f.data.data() + 36, m_opt.groupID);
    putBe16(f.data.data() + 42, uint16_t(kModeDir | 0755));
    m_cat.recs.push_back(std::move(f));
    m_obj[cnid] = m_cat.recs.size() - 1;
    Rec t;
    t.key = catKey(cnid, u"");
    t.data = threadData(true, kRootFolderID, name);
    m_cat.recs.push_back(std::move(t));
    m_thr[cnid] = m_cat.recs.size() - 1;
    act(2, "lost+found", "created folder /" + nameText(name) + fmt(" (CNID %u) for orphaned files", cnid));
    return m_lostFound = cnid;
}

void Repairer::moveObject(uint32_t cnid, uint32_t newParent, const std::u16string &newName)
{
    Rec &r = m_cat.recs[m_obj[cnid]];
    r.key = catKey(newParent, newName);
    // the thread is regenerated by fixThreads()
}

void Repairer::removeObject(uint32_t cnid)
{
    auto it = m_obj.find(cnid);
    if (it != m_obj.end()) {
        Rec &r = m_cat.recs[it->second];
        r.dead = true;
        if (!isFolder(r)) {
            for (size_t i : extentRecords(cnid, 0x00))
                m_ext.recs[i].dead = true;
            for (size_t i : extentRecords(cnid, 0xFF))
                m_ext.recs[i].dead = true;
        }
        m_obj.erase(it);
    }
    auto t = m_thr.find(cnid);
    if (t != m_thr.end()) {
        m_cat.recs[t->second].dead = true;
        m_thr.erase(t);
    }
    for (Rec &a : m_attr.recs)
        if (!a.dead && a.key.size() >= 12 && be32(a.key.data() + 2) == cnid)
            a.dead = true;
}

// Names the catalog cannot hold: empty, unpaired surrogates. Replaced (level 2).
void Repairer::fixNames()
{
    std::vector<uint32_t> ids;
    for (const auto &kv : m_obj)
        ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    for (uint32_t cnid : ids) {
        if (cnid == kRootFolderID)
            continue;
        Rec &r = m_cat.recs[m_obj[cnid]];
        std::u16string n = keyName(r), fixed = n;
        for (size_t i = 0; i < fixed.size(); ++i) {
            const char16_t c = fixed[i];
            const bool hi = c >= 0xD800 && c <= 0xDBFF, lo = c >= 0xDC00 && c <= 0xDFFF;
            if (hi && i + 1 < fixed.size() && fixed[i + 1] >= 0xDC00 && fixed[i + 1] <= 0xDFFF) {
                ++i;
                continue;
            }
            if (hi || lo)
                fixed[i] = 0xFFFD;
        }
        if (!fixed.empty() && fixed == n)
            continue;
        if (!m_opt.structural) {
            refuse(fmt("catalog: CNID %u has an invalid name and structural repair is off", cnid));
            return;
        }
        const uint32_t parent = keyParent(r);
        const std::u16string nn = freeName(parent, fixed, cnid, m_obj[cnid]);
        moveObject(cnid, parent, nn);
        act(2, "name", fmt("CNID %u: invalid name replaced by '", cnid) + nameText(nn) + "'");
        damaged(objText(cnid) + ": renamed (its name was not valid UTF-16)");
    }
}

// Files deleted while open (xnu moves them into the private data folder as temp<cnid>): their
// last name is gone, the content is garbage by definition - fsck_hfs deletes them too.
void Repairer::fixOpenUnlinked()
{
    if (!m_privData)
        return;
    std::vector<uint32_t> gone;
    for (const auto &kv : m_obj) {
        const Rec &r = m_cat.recs[kv.second];
        if (isFolder(r) || keyParent(r) != m_privData)
            continue;
        const std::u16string n = keyName(r);
        if (n.size() > 4 && n.compare(0, 4, u"temp") == 0 &&
            std::all_of(n.begin() + 4, n.end(), [](char16_t c) { return c >= u'0' && c <= u'9'; }))
            gone.push_back(kv.first);
    }
    std::sort(gone.begin(), gone.end());
    for (uint32_t cnid : gone) {
        act(1, "open-unlinked", fmt("removed file deleted while open (temp%u in the private data folder)", cnid));
        removeObject(cnid);
    }
}

// Objects whose parent does not exist, is a file, or that hang in a parent cycle: to lost+found.
void Repairer::fixOrphans()
{
    for (int pass = 0; pass < 2; ++pass) {
        std::unordered_map<uint32_t, std::vector<uint32_t>> kids;
        for (const auto &kv : m_obj)
            if (kv.first != kRootFolderID)
                kids[keyParent(m_cat.recs[kv.second])].push_back(kv.first);
        std::unordered_set<uint32_t> reach{kRootFolderID};
        std::vector<uint32_t> stack{kRootFolderID};
        while (!stack.empty()) {
            const uint32_t c = stack.back();
            stack.pop_back();
            auto o = m_obj.find(c);
            if (o == m_obj.end() || !isFolder(m_cat.recs[o->second]))
                continue; // a file's "children" are orphans
            for (uint32_t k : kids[c])
                if (reach.insert(k).second)
                    stack.push_back(k);
        }
        std::vector<uint32_t> lost;
        for (const auto &kv : m_obj)
            if (!reach.count(kv.first))
                lost.push_back(kv.first);
        if (lost.empty())
            return;
        if (!m_opt.structural) {
            refuse(fmt("catalog: %llu objects are not reachable from the root and structural repair is off",
                       u64(lost.size())));
            return;
        }
        std::sort(lost.begin(), lost.end());
        std::unordered_set<uint32_t> handled;
        for (uint32_t cnid : lost) {
            if (handled.count(cnid) || reach.count(cnid))
                continue;
            // walk up to the object whose parent breaks the chain
            uint32_t top = cnid;
            std::unordered_set<uint32_t> seen{top};
            for (;;) {
                const uint32_t p = keyParent(m_cat.recs[m_obj[top]]);
                auto po = m_obj.find(p);
                if (po == m_obj.end() || !isFolder(m_cat.recs[po->second]) || reach.count(p) ||
                    !seen.insert(p).second)
                    break;
                top = p;
            }
            const uint32_t lf = lostAndFound();
            const Rec &r = m_cat.recs[m_obj[top]];
            const uint32_t oldParent = keyParent(r);
            const std::u16string nn = freeName(lf, keyName(r), top, m_obj[top]);
            const std::string before = pathOf(top);
            moveObject(top, lf, nn);
            act(2, "orphan", fmt("CNID %u '", top) + nameText(keyName(r)) +
                                 fmt("': parent %u missing or not a folder, moved to lost+found", oldParent));
            damaged(fmt("CNID %u", top) + " '" + before + "' moved to /lost+found/" + nameText(nn));
            // the subtree is reachable now
            std::vector<uint32_t> st{top};
            reach.insert(top);
            while (!st.empty()) {
                const uint32_t c = st.back();
                st.pop_back();
                handled.insert(c);
                for (uint32_t k : kids[c])
                    if (reach.insert(k).second)
                        st.push_back(k);
            }
        }
    }
}

void Repairer::fixHardLinks()
{
    // without the private data folder every link is dangling (no inode can exist)
    std::unordered_map<uint32_t, std::vector<uint32_t>> linksOf; // inode number -> link CNIDs
    std::unordered_map<uint32_t, uint32_t> inodeOf;               // inode number -> CNID
    for (const auto &kv : m_obj) {
        const Rec &r = m_cat.recs[kv.second];
        if (isFolder(r))
            continue;
        const uint8_t *d = r.data.data();
        if (be32(d + 48) == kHardLinkFileType && be32(d + 52) == kHfsPlusCreator)
            linksOf[be32(d + 44)].push_back(kv.first);
        const std::u16string n = keyName(r);
        if (m_privData && keyParent(r) == m_privData && n.size() > 5 && n.size() <= 15 && n.compare(0, 5, u"iNode") == 0) {
            uint64_t num = 0;
            bool digits = true;
            for (size_t i = 5; i < n.size() && digits; ++i) {
                digits = n[i] >= u'0' && n[i] <= u'9';
                num = num * 10 + uint64_t(n[i] - u'0');
            }
            if (digits && num <= 0xFFFFFFFFull)
                inodeOf[uint32_t(num)] = kv.first;
        }
    }
    // kHasLinkChain on a file that is neither a link nor an inode (fsck_hfs: "File record has
    // hard link chain flag"). A link whose Finder type was damaged (creator hfs+, no data, its
    // iNode<special> exists) gets the type back: fsck_hfs would turn it into an empty file.
    // Anything else loses the flag, link count 1 (as fsck_hfs). Directory links (creator MACS)
    // and the private data folder (inodes, open-unlinked "temp<cnid>") are left alone.
    {
        std::unordered_set<uint32_t> inodes;
        for (const auto &kv : inodeOf)
            inodes.insert(kv.second);
        std::vector<uint32_t> ids;
        for (const auto &kv : m_obj)
            ids.push_back(kv.first);
        std::sort(ids.begin(), ids.end());
        for (uint32_t cnid : ids) {
            Rec &r = m_cat.recs[m_obj[cnid]];
            if (isFolder(r) || r.data.size() < kFileRecordSize)
                continue;
            uint8_t *d = r.data.data();
            const bool link = be32(d + 48) == kHardLinkFileType && be32(d + 52) == kHfsPlusCreator;
            if (link || !(be16(d + 2) & kHasLinkChain) || inodes.count(cnid) || be32(d + 52) == kMacsCreator ||
                (m_privData && keyParent(r) == m_privData))
                continue;
            ForkData df, rf;
            df.parse(d + 88);
            rf.parse(d + 168);
            const uint32_t num = be32(d + 44);
            if (be32(d + 52) == kHfsPlusCreator && inodeOf.count(num) && !df.logicalSize && !df.totalBlocks &&
                !rf.logicalSize && !rf.totalBlocks) {
                if (!m_opt.structural) {
                    refuse(objText(cnid) + ": a hard link with a damaged type and structural repair is off");
                    return;
                }
                putBe32(d + 48, kHardLinkFileType);
                linksOf[num].push_back(cnid);
                act(2, "link-type", objText(cnid) + fmt(": hard link to iNode%u had a damaged Finder type, "
                                                        "restored ('hlnk')", num));
            } else {
                putBe16(d + 2, uint16_t(be16(d + 2) & ~kHasLinkChain));
                putBe32(d + 44, 1);
                act(1, "link-flag", objText(cnid) + ": not a hard link, hard link chain flag cleared");
            }
        }
    }
    // links without inode: the name points at nothing (no data is lost)
    std::vector<std::pair<uint32_t, uint32_t>> dangling;
    for (const auto &kv : linksOf)
        if (!inodeOf.count(kv.first))
            for (uint32_t l : kv.second)
                dangling.emplace_back(l, kv.first);
    std::sort(dangling.begin(), dangling.end());
    for (const auto &d : dangling) {
        act(2, "link-dangling", fmt("hard link %u: its file iNode%u is missing, link removed", d.first, d.second));
        damaged(objText(d.first) + fmt(": hard link removed (its file iNode%u is missing)", d.second));
        removeObject(d.first);
        linksOf.erase(d.second);
    }
    std::vector<uint32_t> nums;
    for (const auto &kv : inodeOf)
        nums.push_back(kv.first);
    std::sort(nums.begin(), nums.end());
    for (uint32_t num : nums) {
        const uint32_t ino = inodeOf[num];
        auto lk = linksOf.find(num);
        if (lk == linksOf.end() || lk->second.empty()) {
            // inode without names: keep the data, give it a name in lost+found. lostAndFound()
            // may append records: take references only after it.
            const uint32_t lf = lostAndFound();
            Rec &ir = m_cat.recs[m_obj[ino]];
            uint8_t *d = ir.data.data();
            const std::u16string nn = freeName(lf, keyName(ir), ino, m_obj[ino]);
            moveObject(ino, lf, nn);
            putBe32(d + 44, 1);
            putBe32(d + 4, 0);
            putBe16(d + 2, uint16_t(be16(d + 2) & ~kHasLinkChain));
            act(2, "inode-orphan", fmt("file iNode%u has no hard links left, moved to lost+found", num));
            damaged(fmt("hard-linked file iNode%u (CNID %u) had no names left: /lost+found/", num, ino) +
                    nameText(nn));
            continue;
        }
        uint8_t *d = m_cat.recs[m_obj[ino]].data.data();
        std::vector<uint32_t> links = lk->second;
        std::sort(links.rbegin(), links.rend()); // newest first, as xnu chains them
        if (be32(d + 44) != links.size()) {
            act(1, "link-count", fmt("file iNode%u: link count %u -> %llu", num, be32(d + 44), u64(links.size())));
            putBe32(d + 44, uint32_t(links.size()));
        }
        if (!(be16(d + 2) & kHasLinkChain))
            continue;
        // chain: inode.reserved1 = first link; link.owner = prev, link.group = next
        bool ok = be32(d + 4) == links[0];
        for (size_t i = 0; ok && i < links.size(); ++i) {
            const uint8_t *ld = m_cat.recs[m_obj[links[i]]].data.data();
            ok = be32(ld + 32) == (i ? links[i - 1] : 0) && be32(ld + 36) == (i + 1 < links.size() ? links[i + 1] : 0) &&
                 (be16(ld + 2) & kHasLinkChain);
        }
        if (ok)
            continue;
        // A chain in another (valid) order is fine too: accept it if it visits every link once.
        {
            std::unordered_set<uint32_t> want(links.begin(), links.end()), seenL;
            uint32_t cur = be32(d + 4), prev = 0;
            bool good = true;
            while (cur && good) {
                auto o = m_obj.find(cur);
                good = want.count(cur) && seenL.insert(cur).second && o != m_obj.end();
                if (good) {
                    const uint8_t *ld = m_cat.recs[o->second].data.data();
                    good = be32(ld + 32) == prev && (be16(ld + 2) & kHasLinkChain);
                    prev = cur;
                    cur = be32(ld + 36);
                }
            }
            if (good && seenL.size() == want.size())
                continue;
        }
        putBe32(d + 4, links[0]);
        for (size_t i = 0; i < links.size(); ++i) {
            uint8_t *ld = m_cat.recs[m_obj[links[i]]].data.data();
            putBe32(ld + 32, i ? links[i - 1] : 0);
            putBe32(ld + 36, i + 1 < links.size() ? links[i + 1] : 0);
            putBe16(ld + 2, uint16_t(be16(ld + 2) | kHasLinkChain));
        }
        act(1, "link-chain", fmt("file iNode%u: hard link chain rebuilt (%llu links)", num, u64(links.size())));
    }
}

void Repairer::fixThreads()
{
    std::vector<uint32_t> ids;
    for (const auto &kv : m_obj)
        ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    for (uint32_t cnid : ids) {
        const Rec &r = m_cat.recs[m_obj[cnid]];
        const bool folder = isFolder(r);
        const bool needs = folder || (be16(r.data.data() + 2) & kThreadExists);
        const std::vector<uint8_t> want = threadData(folder, keyParent(r), keyName(r));
        auto t = m_thr.find(cnid);
        if (t == m_thr.end()) {
            if (!needs)
                continue;
            Rec tr;
            tr.key = catKey(cnid, u"");
            tr.data = want;
            m_cat.recs.push_back(std::move(tr));
            m_thr[cnid] = m_cat.recs.size() - 1;
            act(1, "thread-missing", fmt("CNID %u: thread record created", cnid));
            continue;
        }
        Rec &tr = m_cat.recs[t->second];
        if (tr.data != want || !keyName(tr).empty()) {
            if (!keyName(tr).empty()) {
                tr.dead = true;
                Rec n;
                n.key = catKey(cnid, u"");
                n.data = want;
                m_cat.recs.push_back(std::move(n));
                m_thr[cnid] = m_cat.recs.size() - 1;
            } else {
                tr.data = want;
            }
            act(1, "thread", fmt("CNID %u: thread record rewritten to match the file/folder record", cnid));
        }
    }
    std::vector<uint32_t> stray;
    for (const auto &kv : m_thr)
        if (!m_obj.count(kv.first))
            stray.push_back(kv.first);
    std::sort(stray.begin(), stray.end());
    for (uint32_t c : stray) {
        m_cat.recs[m_thr[c]].dead = true;
        m_thr.erase(c);
        act(1, "thread-orphan", fmt("thread record of missing CNID %u removed", c));
    }
}

// Every fork of every file, in this order: reserved areas, special files, bad blocks, user files
// (by CNID), attribute forks, journal. A fork that reaches outside the volume or into blocks
// already owned is cut at that point.
bool Repairer::fixAllocation()
{
    m_used.assign(m_total, false);
    const uint64_t volBytes = uint64_t(m_total) * m_bs;
    {
        const uint32_t head = uint32_t(std::min<uint64_t>((1536 + m_bs - 1) / m_bs, m_total));
        claim(0, head, 0, "volume header");
        const uint32_t tail0 = uint32_t((volBytes - 1024) / m_bs);
        uint32_t c = 0;
        if (claimFree(tail0, m_total - tail0, c))
            claim(tail0, m_total - tail0, 0, "alternate volume header");
    }
    struct Special
    {
        uint32_t id;
        const char *name;
        ForkData *fd;
    } specials[] = {{kAllocationFileID, "allocation file", &m_vh.allocationFile},
                    {kExtentsFileID, "extents file", &m_vh.extentsFile},
                    {kCatalogFileID, "catalog file", &m_vh.catalogFile},
                    {kAttributesFileID, "attributes file", &m_vh.attributesFile},
                    {kStartupFileID, "startup file", &m_vh.startupFile}};
    for (const Special &s : specials) {
        bool missing = false;
        std::vector<ExtentDescriptor> ext = forkExtents(s.id, 0, *s.fd, missing);
        if (missing) {
            refuse(std::string(s.name) + ": extents overflow records missing");
            return false;
        }
        for (const auto &e : ext) {
            uint32_t c = 0;
            if (uint64_t(e.startBlock) + e.blockCount > m_total || !claimFree(e.startBlock, e.blockCount, c)) {
                refuse(std::string(s.name) + fmt(": extent [%u,+%u) ", e.startBlock, e.blockCount) +
                       (uint64_t(e.startBlock) + e.blockCount > m_total ? "beyond the volume end"
                                                                       : "overlaps " + ownerOf(c)));
                return false;
            }
            claim(e.startBlock, e.blockCount, 0, s.name);
        }
        // totalBlocks must be what the extents hold (fsck_hfs "Invalid extent file PEOF")
        uint64_t sum = 0;
        for (const auto &e : ext)
            sum += e.blockCount;
        if (sum != s.fd->totalBlocks) {
            if (sum * m_bs < s.fd->logicalSize) {
                refuse(std::string(s.name) + fmt(": extents hold %llu blocks, less than its size %llu bytes",
                                                 u64(sum), u64(s.fd->logicalSize)));
                return false;
            }
            act(1, "special-blocks", std::string(s.name) + fmt(": totalBlocks %u -> %llu (what its extents hold)",
                                                              s.fd->totalBlocks, u64(sum)));
            s.fd->totalBlocks = uint32_t(sum);
        }
        if (s.id == kAllocationFileID)
            m_allocExt = ext;
    }
    // bad block file: its records are the list of bad blocks (marked used, never touched)
    for (size_t i : extentRecords(kBadBlockFileID, 0)) {
        const uint8_t *d = m_ext.recs[i].data.data();
        for (int k = 0; k < 8 && m_ext.recs[i].data.size() >= 64; ++k) {
            ExtentDescriptor e{be32(d + 8 * k), be32(d + 8 * k + 4)};
            if (!e.blockCount)
                continue;
            uint32_t c = 0;
            if (uint64_t(e.startBlock) + e.blockCount > m_total || !claimFree(e.startBlock, e.blockCount, c)) {
                refuse(fmt("bad block list: extent [%u,+%u) beyond the volume or overlapping metadata",
                           e.startBlock, e.blockCount));
                return false;
            }
            claim(e.startBlock, e.blockCount, 0, "bad block list");
            m_badBlocks.push_back(e);
        }
    }

    // user files
    std::vector<uint32_t> ids;
    for (const auto &kv : m_obj)
        if (!isFolder(m_cat.recs[kv.second]))
            ids.push_back(kv.first);
    // Two files that claim one block cannot both keep it: the one that claims later is cut
    // there. The file changed last claims first: a block that was freed by the older file and
    // reused by the newer one (the older file's update was lost in a torn write) belongs to the
    // newer. Ties: the larger file, then the lower CNID. (Lab disk: a plist from 2016/2021 whose
    // record pointed into the middle of a video written later; "lowest CNID first" cut the
    // video in half.)
    {
        struct Key { uint32_t mod; uint64_t blocks; };
        std::map<uint32_t, Key> key;
        for (uint32_t cnid : ids) {
            const uint8_t *d = m_cat.recs[m_obj[cnid]].data.data();
            ForkData a, b;
            a.parse(d + 88);
            b.parse(d + 168);
            key[cnid] = {std::max(be32(d + 16), be32(d + 20)), // content / attribute modification date
                         std::max<uint64_t>(a.totalBlocks, (a.logicalSize + m_bs - 1) / m_bs) +
                             std::max<uint64_t>(b.totalBlocks, (b.logicalSize + m_bs - 1) / m_bs)};
        }
        std::sort(ids.begin(), ids.end(), [&](uint32_t x, uint32_t y) {
            const Key &a = key[x], &b = key[y];
            if (a.mod != b.mod)
                return a.mod > b.mod;
            if (a.blocks != b.blocks)
                return a.blocks > b.blocks;
            return x < y;
        });
    }
    for (uint32_t cnid : ids) {
        for (uint8_t ft : {uint8_t(0x00), uint8_t(0xFF)}) {
            Rec &r = m_cat.recs[m_obj[cnid]];
            uint8_t *p = r.data.data() + (ft ? 168 : 88);
            ForkData fd;
            fd.parse(p);
            bool missing = false;
            const std::vector<ExtentDescriptor> ext = forkExtents(cnid, ft, fd, missing);
            // need: blocks the file size requires; want: what the fork claims to own (more =
            // preallocated space beyond the end of file, kept when the extents have it)
            const uint64_t need = (fd.logicalSize + m_bs - 1) / m_bs;
            const uint64_t want = std::max<uint64_t>(fd.totalBlocks, need);
            std::vector<ExtentDescriptor> kept;
            uint64_t blocks = 0;
            std::string why;
            for (const auto &e : ext) {
                if (blocks >= want)
                    break;
                const uint32_t cnt = uint32_t(std::min<uint64_t>(e.blockCount, want - blocks));
                if (uint64_t(e.startBlock) + cnt > m_total) {
                    why = fmt("extent [%u,+%u) beyond the volume end", e.startBlock, e.blockCount);
                    break;
                }
                uint32_t c = 0;
                if (!claimFree(e.startBlock, cnt, c)) {
                    uint32_t otherCnid = 0;
                    const std::string other = ownerOf(c, &otherCnid);
                    why = fmt("block %u already belongs to ", c) + other;
                    if (c > e.startBlock) {
                        claim(e.startBlock, c - e.startBlock, cnid, nullptr);
                        kept.push_back({e.startBlock, c - e.startBlock});
                        blocks += c - e.startBlock;
                    }
                    if (otherCnid)
                        damaged(objText(otherCnid) + fmt(": shares block %u with CNID %u and keeps it "
                                                         "(content may be mixed)", c, cnid));
                    break;
                }
                claim(e.startBlock, cnt, cnid, nullptr);
                kept.push_back({e.startBlock, cnt});
                blocks += cnt;
            }
            if (why.empty() && blocks < need && missing)
                why = "extents overflow records missing";
            if (why.empty() && blocks < need)
                why = "extents cover less than the fork size";
            const uint64_t newLogical = std::min<uint64_t>(fd.logicalSize, blocks * m_bs);
            bool same = blocks == fd.totalBlocks && kept.size() == ext.size() && newLogical == fd.logicalSize;
            for (size_t i = 0; same && i < kept.size(); ++i)
                same = kept[i].startBlock == ext[i].startBlock && kept[i].blockCount == ext[i].blockCount;
            if (same)
                continue;
            const char *fk = ft ? "resource fork" : "data fork";
            ForkData nf = fd;
            nf.totalBlocks = uint32_t(blocks);
            nf.logicalSize = newLogical;
            setForkExtents(cnid, ft, nf, kept);
            nf.serialize(p);
            if (newLogical < fd.logicalSize || !why.empty()) {
                if (!m_opt.structural) {
                    refuse(objText(cnid) + ": " + fk + " must be cut (" + why + ") and structural repair is off");
                    return false;
                }
                act(2, "fork-truncated", objText(cnid) + ": " + fk + fmt(" cut to %llu bytes, %llu blocks (",
                                                                         u64(newLogical), u64(blocks)) + why + ")");
                if (newLogical < fd.logicalSize)
                    damaged(objText(cnid) + ": " + fk + fmt(" truncated from %llu to %llu bytes: ",
                                                           u64(fd.logicalSize), u64(newLogical)) + why);
            } else {
                act(1, "fork-blocks", objText(cnid) + ": " + fk +
                                          fmt(" allocation %u -> %llu blocks (size %llu unchanged)", fd.totalBlocks,
                                              u64(blocks), u64(fd.logicalSize)));
            }
        }
    }

    // attribute forks (large extended attributes): drop the attribute if it collides
    if (m_attr.present) {
        std::map<std::pair<uint32_t, std::vector<uint8_t>>, std::vector<size_t>> byAttr; // (fid, name) -> records
        for (size_t i = 0; i < m_attr.recs.size(); ++i) {
            const Rec &a = m_attr.recs[i];
            if (a.dead || a.key.size() < 12 || a.data.size() < 4)
                continue;
            const uint32_t type = be32(a.data.data());
            if (type != kAttrForkData && type != kAttrExtents)
                continue;
            byAttr[{be32(a.key.data() + 2), std::vector<uint8_t>(a.key.begin() + 10, a.key.end())}].push_back(i);
        }
        for (auto &kv : byAttr) {
            std::vector<ExtentDescriptor> ext;
            for (size_t i : kv.second) {
                const Rec &a = m_attr.recs[i];
                const uint32_t type = be32(a.data.data());
                if (type == kAttrForkData && a.data.size() >= 88) {
                    ForkData fd;
                    fd.parse(a.data.data() + 8);
                    for (const auto &e : fd.extents)
                        if (e.blockCount)
                            ext.push_back(e);
                } else if (type == kAttrExtents && a.data.size() >= 72) {
                    for (int k = 0; k < 8; ++k) {
                        ExtentDescriptor e{be32(a.data.data() + 8 + 8 * k), be32(a.data.data() + 12 + 8 * k)};
                        if (e.blockCount)
                            ext.push_back(e);
                    }
                }
            }
            bool bad = false;
            for (const auto &e : ext) {
                uint32_t c = 0;
                if (uint64_t(e.startBlock) + e.blockCount > m_total || !claimFree(e.startBlock, e.blockCount, c)) {
                    bad = true;
                    break;
                }
            }
            const uint32_t fid = kv.first.first;
            if (!bad) {
                for (const auto &e : ext)
                    claim(e.startBlock, e.blockCount, fid, "extended attribute");
                continue;
            }
            if (!m_opt.structural) {
                refuse(fmt("extended attribute of CNID %u collides with other data and structural repair is off", fid));
                return false;
            }
            for (size_t i : kv.second)
                m_attr.recs[i].dead = true;
            act(2, "xattr-removed", fmt("extended attribute of CNID %u removed: its blocks are outside the "
                                        "volume or used by something else", fid));
            damaged(objText(fid) + ": an extended attribute was removed (its blocks collided)");
        }
    }

    // journal (normally also the catalog files .journal / .journal_info_block)
    if (m_vh.attributes & kVolJournaled) {
        uint32_t c = 0;
        const uint32_t jib = m_vh.journalInfoBlock;
        if (jib && jib < m_total && claimFree(jib, 1, c))
            claim(jib, 1, 0, "journal info block");
        // the info block fields are filled even when the journal header itself is damaged
        JournalInfo ji;
        readJournalInfo(m_dev, m_off, m_vh, ji);
        if (!ji.external() && ji.size && ji.offset >= 1536 && ji.offset % m_bs == 0 &&
            ji.offset <= volBytes && ji.size <= volBytes - ji.offset) {
            const uint32_t s = uint32_t(ji.offset / m_bs), n = uint32_t((ji.size + m_bs - 1) / m_bs);
            for (uint32_t b = s; b < s + n; ++b)
                if (!m_used[b])
                    claim(b, 1, 0, "journal");
        }
    }
    return true;
}

// A BSD file type no record can have (fsck_hfs "Invalid BSD file type"): the mode is cleared
// to 0 ("no BSD info": default permissions), as fsck_hfs does; the real type is not guessed.
void Repairer::fixModes()
{
    std::vector<uint32_t> ids;
    for (const auto &kv : m_obj)
        ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    for (uint32_t cnid : ids) {
        Rec &r = m_cat.recs[m_obj[cnid]];
        if (r.data.size() < kFolderRecordSize)
            continue;
        uint8_t *d = r.data.data();
        const uint16_t mode = be16(d + 42);
        if (modeTypeOk(mode, isFolder(r)))
            continue;
        putBe16(d + 42, 0);
        act(1, "bsd-mode", objText(cnid) + fmt(": invalid BSD mode 0%o cleared (default permissions)", mode));
    }
}

// Extent slots after the first empty one (blockCount 0): every reader stops there, fsck_hfs
// reports anything but zeros as "Invalid extent entry". Zeroing them changes no fork. The bad
// block file is left alone (its records are a list, not a fork).
void Repairer::fixExtentSlots()
{
    auto clean = [](uint8_t *ext) { // 8 descriptors, big-endian
        bool end = false, changed = false;
        for (int i = 0; i < 8; ++i) {
            uint8_t *d = ext + 8 * i;
            end = end || be32(d + 4) == 0;
            if (end && (be32(d) || be32(d + 4))) {
                std::memset(d, 0, 8);
                changed = true;
            }
        }
        return changed;
    };
    std::vector<std::string> where;
    auto vhFork = [&](ForkData &fd, const char *name) {
        uint8_t raw[80];
        fd.serialize(raw);
        if (clean(raw + 16)) {
            fd.parse(raw);
            where.push_back(name);
        }
    };
    vhFork(m_vh.allocationFile, "allocation file");
    vhFork(m_vh.extentsFile, "extents file");
    vhFork(m_vh.catalogFile, "catalog file");
    vhFork(m_vh.attributesFile, "attributes file");
    vhFork(m_vh.startupFile, "startup file");
    for (auto &kv : m_obj) {
        Rec &r = m_cat.recs[kv.second];
        if (recType(r) != kRecFile || r.data.size() < 248)
            continue;
        const bool d = clean(r.data.data() + 88 + 16), rs = clean(r.data.data() + 168 + 16);
        if (d || rs)
            where.push_back(objText(kv.first) + (d && rs ? " (both forks)" : d ? " (data fork)" : " (resource fork)"));
    }
    for (Rec &r : m_ext.recs)
        if (!r.dead && r.key.size() >= 10 && r.data.size() >= 64 && be32(r.key.data() + 2) != kBadBlockFileID &&
            clean(r.data.data()))
            where.push_back(fmt("extents overflow record of CNID %u", be32(r.key.data() + 2)));
    if (m_attr.present)
        for (Rec &a : m_attr.recs) {
            if (a.dead || a.key.size() < 12 || a.data.size() < 4)
                continue;
            const uint32_t type = be32(a.data.data());
            if ((type == kAttrForkData && a.data.size() >= 88 && clean(a.data.data() + 8 + 16)) ||
                (type == kAttrExtents && a.data.size() >= 72 && clean(a.data.data() + 8)))
                where.push_back(fmt("extended attribute of CNID %u", be32(a.key.data() + 2)));
        }
    std::sort(where.begin(), where.end());
    for (const std::string &w : where)
        act(1, "extent-slots", w + ": garbage after the last extent cleared");
}

void Repairer::fixOverflowOrphans()
{
    // Start blocks of the chain records of the fork last looked at: the records of one fork
    // are consecutive (sorted), so the chain is resolved once per fork, not once per record
    // (that was O(records x extents): minutes for a file of 100 000 extents, stage 13).
    uint64_t chainOf = ~uint64_t(0);
    std::set<uint32_t> starts;
    for (size_t i = 0; i < m_ext.recs.size(); ++i) {
        Rec &r = m_ext.recs[i];
        if (r.dead)
            continue;
        if (r.key.size() < 10 || r.data.size() < 64) {
            r.dead = true;
            act(2, "overflow-malformed", "malformed extents overflow record removed");
            continue;
        }
        const uint32_t fid = be32(r.key.data() + 2);
        if (fid == kBadBlockFileID)
            continue;
        if (fid < kFirstUserCatalogNodeID) {
            // special files: only records on the chain of their fork are live
            const ForkData *fd = fid == kCatalogFileID ? &m_vh.catalogFile
                               : fid == kAttributesFileID ? &m_vh.attributesFile
                               : fid == kAllocationFileID ? &m_vh.allocationFile
                               : fid == kStartupFileID ? &m_vh.startupFile : nullptr;
            bool live = false;
            if (fd && r.key[0] == 0) {
                uint64_t blocks = 0;
                for (const auto &e : fd->extents)
                    blocks += e.blockCount;
                live = be32(r.key.data() + 6) >= blocks && be32(r.key.data() + 6) < fd->totalBlocks;
            }
            if (!live) {
                r.dead = true;
                act(2, "overflow-orphan", fmt("extents overflow record of special file %u that is not part of "
                                              "its fork removed", fid));
            }
            continue;
        }
        auto o = m_obj.find(fid);
        if (o == m_obj.end() || isFolder(m_cat.recs[o->second])) {
            r.dead = true;
            act(2, "overflow-orphan", fmt("extents overflow record of missing file %u removed", fid));
            continue;
        }
        // A record that is not on the fork's chain (beyond totalBlocks / not at a chain start).
        const uint64_t forkKey = (uint64_t(fid) << 8) | r.key[0];
        if (forkKey != chainOf) {
            bool missing = false;
            ForkData fd;
            fd.parse(m_cat.recs[o->second].data.data() + (r.key[0] ? 168 : 88));
            const std::vector<ExtentDescriptor> chain = forkExtents(fid, r.key[0], fd, missing);
            uint64_t blocks = 0;
            starts.clear();
            for (size_t k = 0; k < chain.size(); ++k) {
                if (k >= 8 && (k - 8) % 8 == 0)
                    starts.insert(uint32_t(blocks));
                blocks += chain[k].blockCount;
            }
            chainOf = forkKey;
        }
        if (!starts.count(be32(r.key.data() + 6))) {
            chainOf = ~uint64_t(0); // the fork's records changed: resolve its chain again
            r.dead = true;
            act(2, "overflow-orphan", objText(fid) + fmt(": stale extents overflow record (start block %u) removed",
                                                       be32(r.key.data() + 6)));
        }
    }
}

void Repairer::fixAttributes()
{
    if (!m_attr.present)
        return;
    std::unordered_set<uint32_t> has;
    for (Rec &a : m_attr.recs) {
        if (a.dead)
            continue;
        if (a.key.size() < 12 || a.data.size() < 4) {
            a.dead = true;
            act(2, "xattr-malformed", "malformed attribute record removed");
            continue;
        }
        const uint32_t fid = be32(a.key.data() + 2);
        if (!m_obj.count(fid)) {
            a.dead = true;
            act(2, "xattr-orphan", fmt("attribute record of missing object %u removed", fid));
            continue;
        }
        has.insert(fid);
    }
    for (const auto &kv : m_obj) {
        Rec &r = m_cat.recs[kv.second];
        const uint16_t fl = be16(r.data.data() + 2);
        const bool want = has.count(kv.first) != 0;
        if (bool(fl & kHasAttributes) != want) {
            putBe16(r.data.data() + 2, uint16_t(want ? fl | kHasAttributes : fl & ~kHasAttributes));
            act(1, "has-attributes", fmt("CNID %u: kHasAttributes flag %s", kv.first, want ? "set" : "cleared"));
        }
    }
}

// Without attributes B-tree: no object may claim attributes.
void Repairer::fixCounts()
{
    if (!m_attr.present)
        for (const auto &kv : m_obj) {
            Rec &r = m_cat.recs[kv.second];
            const uint16_t fl = be16(r.data.data() + 2);
            if (fl & kHasAttributes) {
                putBe16(r.data.data() + 2, uint16_t(fl & ~kHasAttributes));
                act(1, "has-attributes", fmt("CNID %u: kHasAttributes flag cleared (no attributes B-tree)", kv.first));
            }
        }
    std::unordered_map<uint32_t, uint32_t> kids, subs;
    uint32_t files = 0, folders = 0;
    for (const auto &kv : m_obj) {
        const Rec &r = m_cat.recs[kv.second];
        if (isFolder(r))
            ++folders;
        else
            ++files;
        if (kv.first == kRootFolderID)
            continue;
        ++kids[keyParent(r)];
        if (isFolder(r))
            ++subs[keyParent(r)];
    }
    std::vector<uint32_t> ids;
    for (const auto &kv : m_obj)
        if (isFolder(m_cat.recs[kv.second]))
            ids.push_back(kv.first);
    std::sort(ids.begin(), ids.end());
    for (uint32_t c : ids) {
        uint8_t *d = m_cat.recs[m_obj[c]].data.data();
        const uint32_t k = kids[c], s = subs[c];
        if (be32(d + 4) != k) {
            act(1, "valence", fmt("folder %u: valence %u -> %u", c, be32(d + 4), k));
            putBe32(d + 4, k);
        }
        if ((be16(d + 2) & kHasFolderCount) && be32(d + 84) != s) {
            act(1, "folder-count", fmt("folder %u: folderCount %u -> %u", c, be32(d + 84), s));
            putBe32(d + 84, s);
        }
    }
    if (m_vh.fileCount != files) {
        act(1, "file-count", fmt("volume header fileCount %u -> %u", m_vh.fileCount, files));
        m_vh.fileCount = files;
    }
    if (m_vh.folderCount != folders - 1) {
        act(1, "folder-count-vh", fmt("volume header folderCount %u -> %u", m_vh.folderCount, folders - 1));
        m_vh.folderCount = folders - 1;
    }
    if (!(m_vh.attributes & kVolCNIDsReused) && m_vh.nextCatalogID <= m_maxCnid) {
        act(1, "next-cnid", fmt("volume header nextCatalogID %u -> %u", m_vh.nextCatalogID, m_maxCnid + 1));
        m_vh.nextCatalogID = m_maxCnid + 1;
    }
    // Clump sizes (allocation hints only), fsck_hfs rules (found by probing fsck.hfsplus):
    // rsrc/data: a block multiple, 1..1 MiB, else 4 blocks; a special file: a block multiple
    // up to a quarter of the volume (0 allowed), else its allocated size.
    auto clump = [&](uint32_t &v, uint64_t good, const char *what) {
        act(1, "clump-size", fmt("volume header %s %u -> %llu (fsck_hfs: invalid)", what, v, u64(good)));
        v = uint32_t(good);
    };
    for (uint32_t *v : {&m_vh.rsrcClumpSize, &m_vh.dataClumpSize})
        if (!clumpOk(*v, m_bs, false, m_total))
            clump(*v, 4ull * m_bs <= kMaxDefaultClump ? 4ull * m_bs : m_bs,
                  v == &m_vh.rsrcClumpSize ? "rsrcClumpSize" : "dataClumpSize");
    struct
    {
        ForkData *fd;
        const char *what;
    } forks[] = {{&m_vh.allocationFile, "allocationFile.clumpSize"},
                 {&m_vh.extentsFile, "extentsFile.clumpSize"},
                 {&m_vh.catalogFile, "catalogFile.clumpSize"},
                 {&m_vh.attributesFile, "attributesFile.clumpSize"},
                 {&m_vh.startupFile, "startupFile.clumpSize"}};
    // largest acceptable value: a quarter of the volume, a block multiple, 32 bits
    const uint64_t limit = std::min<uint64_t>(uint64_t(m_total) * m_bs / 4, 0xFFFFFFFFull) / m_bs * m_bs;
    for (auto &f : forks)
        if (!clumpOk(f.fd->clumpSize, m_bs, true, m_total))
            clump(f.fd->clumpSize, std::min<uint64_t>(uint64_t(f.fd->totalBlocks) * m_bs, limit), f.what);
}

// ---------------------------------------------------------------- writing the trees

// Replaces the whole tree file: leaves packed in key order, index levels above them, header
// and map nodes, every other node zeroed (fsck_hfs -r does the same). Same file, same node
// size; fails with NoSpace if the records do not fit.
bool Repairer::rebuildTree(Tree &t)
{
    const BTreeHeader old = t.bt->header();
    const uint32_t ns = old.nodeSize, total = old.totalNodes;
    std::vector<std::vector<uint8_t>> leafRecs;
    for (const Rec &r : t.recs)
        if (!r.dead)
            leafRecs.push_back(rawLeaf(r));

    const uint32_t hdrMapBytes = ns - 256, mapNodeBytes = ns - 20;
    uint32_t mapNodes = 0;
    for (uint64_t cap = uint64_t(hdrMapBytes) * 8; cap < total; cap += uint64_t(mapNodeBytes) * 8)
        ++mapNodes;

    struct Node
    {
        uint32_t num = 0;
        std::vector<std::vector<uint8_t>> recs;
        size_t bytes = 16; // descriptor + free-space offset
    };
    auto keyOf = [](const std::vector<uint8_t> &raw) {
        return std::vector<uint8_t>(raw.begin() + 2, raw.begin() + 2 + be16(raw.data()));
    };
    auto pack = [&](const std::vector<std::vector<uint8_t>> &recs, std::vector<Node> &out) -> bool {
        out.clear();
        for (const auto &r : recs) {
            if (16 + r.size() + 2 > ns)
                return false;
            if (out.empty() || out.back().bytes + r.size() + 2 > ns)
                out.emplace_back();
            out.back().recs.push_back(r);
            out.back().bytes += r.size() + 2;
        }
        return true;
    };
    const bool variable = (old.attributes & kBTVariableIndexKeysMask) != 0;
    auto indexRec = [&](const std::vector<uint8_t> &key, uint32_t child) {
        size_t kl = variable ? key.size() : old.maxKeyLength;
        size_t koff = 2 + kl;
        if (koff & 1)
            ++koff;
        std::vector<uint8_t> r(koff + 4, 0);
        putBe16(r.data(), uint16_t(kl));
        std::memcpy(r.data() + 2, key.data(), std::min(key.size(), kl));
        putBe32(r.data() + koff, child);
        return r;
    };

    std::vector<std::vector<Node>> levels; // [0] = leaves
    levels.emplace_back();
    if (!pack(leafRecs, levels[0])) {
        refuse(std::string(t.name) + " B-tree rebuild: a record does not fit into a node");
        return false;
    }
    uint32_t next = 1 + mapNodes;
    for (Node &n : levels[0])
        n.num = next++;
    while (levels.back().size() > 1) {
        std::vector<std::vector<uint8_t>> idx;
        for (const Node &n : levels.back())
            idx.push_back(indexRec(keyOf(n.recs.front()), n.num));
        std::vector<Node> up;
        if (!pack(idx, up)) {
            refuse(std::string(t.name) + " B-tree rebuild: an index record does not fit into a node");
            return false;
        }
        for (Node &n : up)
            n.num = next++;
        levels.push_back(std::move(up));
    }
    if (next > total) {
        refuse(fmt("%s B-tree rebuild: %u nodes needed, the file has %u (the tree file would have to grow)",
                   t.name, next, total));
        return false;
    }
    std::vector<bool> used(total, false);
    for (uint32_t k = 0; k < next; ++k)
        used[k] = true;

    auto writeNode = [&](uint32_t num, const std::vector<uint8_t> &d) -> bool {
        Status st = t.fork->write(uint64_t(num) * ns, d.data(), ns);
        if (!st)
            refuse(std::string(t.name) + " B-tree rebuild: " + describe(st));
        return st.ok();
    };
    // record nodes
    for (size_t lv = 0; lv < levels.size(); ++lv) {
        const auto &L = levels[lv];
        for (size_t i = 0; i < L.size(); ++i) {
            std::vector<uint8_t> d(ns, 0);
            putBe32(d.data(), i + 1 < L.size() ? L[i + 1].num : 0);
            putBe32(d.data() + 4, i ? L[i - 1].num : 0);
            d[8] = uint8_t(lv == 0 ? kNodeLeaf : kNodeIndex);
            d[9] = uint8_t(lv + 1);
            putBe16(d.data() + 10, uint16_t(L[i].recs.size()));
            size_t pos = 14;
            for (size_t k = 0; k < L[i].recs.size(); ++k) {
                putBe16(d.data() + ns - 2 * (k + 1), uint16_t(pos));
                std::memcpy(d.data() + pos, L[i].recs[k].data(), L[i].recs[k].size());
                pos += L[i].recs[k].size();
            }
            putBe16(d.data() + ns - 2 * (L[i].recs.size() + 1), uint16_t(pos));
            if (!writeNode(L[i].num, d))
                return false;
        }
    }
    // header + map nodes
    std::vector<uint8_t> oldHdr(ns, 0);
    if (!t.fork->read(0, oldHdr.data(), ns)) {
        refuse(std::string(t.name) + " B-tree rebuild: cannot read the header node");
        return false;
    }
    BTreeHeader h = old;
    const bool empty = leafRecs.empty();
    h.treeDepth = empty ? 0 : uint16_t(levels.size());
    h.rootNode = empty ? 0 : levels.back().front().num;
    h.leafRecords = uint32_t(leafRecs.size());
    h.firstLeafNode = empty ? 0 : levels[0].front().num;
    h.lastLeafNode = empty ? 0 : levels[0].back().num;
    h.freeNodes = total - next;
    h.attributes &= ~uint32_t(kBTBadCloseMask);
    if (empty) {
        // no records: only header and map nodes
        for (uint32_t k = 1 + mapNodes; k < next; ++k)
            used[k] = false;
        h.freeNodes = total - 1 - mapNodes;
    }
    auto setBit = [](std::vector<uint8_t> &d, size_t off, uint32_t bit) {
        d[off + bit / 8] = uint8_t(d[off + bit / 8] | (0x80 >> (bit % 8)));
    };
    {
        std::vector<uint8_t> d(ns, 0);
        std::memcpy(d.data() + 14, oldHdr.data() + 14, 106 + 128); // reserved fields, user data
        putBe32(d.data(), mapNodes ? 1 : 0);
        d[8] = uint8_t(kNodeHeader);
        putBe16(d.data() + 10, 3);
        h.serialize(d.data() + 14);
        putBe16(d.data() + ns - 2, 14);
        putBe16(d.data() + ns - 4, 120);
        putBe16(d.data() + ns - 6, 248);
        putBe16(d.data() + ns - 8, uint16_t(ns - 8));
        for (uint32_t k = 0; k < std::min<uint64_t>(total, uint64_t(hdrMapBytes) * 8); ++k)
            if (used[k])
                setBit(d, 248, k);
        if (!writeNode(0, d))
            return false;
        uint64_t first = uint64_t(hdrMapBytes) * 8;
        for (uint32_t m = 0; m < mapNodes; ++m) {
            std::vector<uint8_t> md(ns, 0);
            putBe32(md.data(), m + 1 < mapNodes ? m + 2 : 0);
            md[8] = uint8_t(kNodeMap);
            putBe16(md.data() + 10, 1);
            putBe16(md.data() + ns - 2, 14);
            putBe16(md.data() + ns - 4, uint16_t(14 + mapNodeBytes));
            for (uint64_t k = first; k < std::min<uint64_t>(total, first + uint64_t(mapNodeBytes) * 8); ++k)
                if (used[size_t(k)])
                    setBit(md, 14, uint32_t(k - first));
            if (!writeNode(m + 1, md))
                return false;
            first += uint64_t(mapNodeBytes) * 8;
        }
    }
    // every other node zero
    std::vector<uint8_t> buf(ns), zero(ns, 0);
    for (uint32_t k = 0; k < total; ++k) {
        if (used[k])
            continue;
        Status st = t.fork->read(uint64_t(k) * ns, buf.data(), ns);
        if (!st) {
            refuse(std::string(t.name) + " B-tree rebuild: " + describe(st) + " (image the medium first)");
            return false;
        }
        if (!isAllZero(buf) && !writeNode(k, zero))
            return false;
    }
    t.rebuilt = true;
    return true;
}

bool Repairer::applyDiff(Tree &t)
{
    struct Less
    {
        const KeyCompare *cmp;
        bool operator()(const std::vector<uint8_t> &a, const std::vector<uint8_t> &b) const
        {
            return (*cmp)(a.data(), a.size(), b.data(), b.size()) < 0;
        }
    };
    std::map<std::vector<uint8_t>, const Rec *, Less> before(Less{&t.cmp}), after(Less{&t.cmp});
    for (const Rec &r : t.orig)
        before[r.key] = &r;
    for (const Rec &r : t.recs)
        if (!r.dead)
            after[r.key] = &r;
    std::vector<const Rec *> removes, inserts, replaces;
    for (const auto &kv : before) {
        auto a = after.find(kv.first);
        if (a == after.end() || a->second->key != kv.second->key)
            removes.push_back(kv.second);
        else if (a->second->data != kv.second->data)
            replaces.push_back(a->second);
    }
    for (const auto &kv : after) {
        auto b = before.find(kv.first);
        if (b == before.end() || b->second->key != kv.second->key)
            inserts.push_back(kv.second);
    }
    if (removes.empty() && inserts.empty() && replaces.empty())
        return true;
    Status st;
    for (const Rec *r : removes)
        if (!(st = t.bt->remove(r->key.data(), r->key.size())))
            return false;
    for (const Rec *r : replaces)
        if (!(st = t.bt->replace(r->key.data(), r->key.size(), r->data.data(), r->data.size())))
            return false;
    for (const Rec *r : inserts)
        if (!(st = t.bt->insert(r->key.data(), r->key.size(), r->data.data(), r->data.size())))
            return false;
    return true;
}

bool Repairer::zeroDirtyFree(Tree &t)
{
    if (t.dirtyFree.empty())
        return true;
    const uint32_t ns = t.bt->header().nodeSize;
    std::vector<uint8_t> zero(ns, 0);
    for (uint32_t k : t.dirtyFree) {
        Status st = t.fork->write(uint64_t(k) * ns, zero.data(), ns);
        if (!st) {
            refuse(std::string(t.name) + " B-tree: " + describe(st));
            return false;
        }
    }
    act(1, std::string("erase-") + t.name,
        fmt("%s B-tree: %llu unused node(s) zeroed", t.name, u64(t.dirtyFree.size())));
    return true;
}

bool Repairer::writeTree(Tree &t)
{
    if (!t.present)
        return true;
    // the records the repair appended go to their place
    std::stable_sort(t.recs.begin(), t.recs.end(), [&](const Rec &a, const Rec &b) {
        return t.cmp(a.key.data(), a.key.size(), b.key.data(), b.key.size()) < 0;
    });
    // duplicates after the fixes (cannot happen by construction; refuse rather than guess)
    const Rec *prev = nullptr;
    for (const Rec &r : t.recs) {
        if (r.dead)
            continue;
        if (prev && t.cmp(prev->key.data(), prev->key.size(), r.key.data(), r.key.size()) == 0) {
            refuse(std::string(t.name) + " B-tree: two records with the same key after the repair");
            return false;
        }
        prev = &r;
    }
    bool changed = t.recs.size() != t.orig.size();
    for (size_t i = 0; !changed && i < t.recs.size(); ++i)
        changed = t.recs[i].dead || t.recs[i].key != t.orig[i].key || t.recs[i].data != t.orig[i].data;
    if (t.structOk) {
        if (!zeroDirtyFree(t))
            return false;
        if (!changed)
            return true;
        if (applyDiff(t))
            return true;
        // e.g. the tree is full and may not grow here: rebuild it from the records instead
        t.bt->dropCache();
    }
    const uint64_t n = std::count_if(t.recs.begin(), t.recs.end(), [](const Rec &r) { return !r.dead; });
    if (!rebuildTree(t))
        return false;
    act(2, std::string("rebuild-") + t.name,
        fmt("%s B-tree rebuilt from its %llu leaf records", t.name, u64(n)) +
            (t.structOk ? " (records did not fit the existing nodes)" : " (" + t.structWhy + ")"));
    return true;
}

bool Repairer::writeTrees()
{
    // order: extents first (catalog/attributes forks do not move, but keep it like a mount)
    return writeTree(m_ext) && writeTree(m_cat) && writeTree(m_attr);
}

// ---------------------------------------------------------------- bitmap, journal, header

bool Repairer::writeBitmap()
{
    const uint64_t bytes = (uint64_t(m_total) + 7) / 8;
    Fork af(m_dev, m_off, m_bs, m_vh.allocationFile.logicalSize, m_allocExt);
    if (af.mappedSize() < bytes) {
        refuse("allocation file too small for the volume");
        return false;
    }
    uint64_t usedCount = 0, changedBytes = 0, leaked = 0, missing = 0;
    std::vector<uint32_t> missingBlocks; // used by a fork but free in the bitmap (first 1M)
    std::vector<uint8_t> want, have;
    const uint64_t chunk = 1u << 20;
    for (uint64_t o = 0; o < bytes; o += chunk) {
        const size_t n = size_t(std::min(chunk, bytes - o));
        want.assign(n, 0);
        have.resize(n);
        for (size_t i = 0; i < n; ++i) {
            uint8_t v = 0;
            for (int b = 0; b < 8; ++b) {
                const uint64_t blk = (o + i) * 8 + uint64_t(b);
                if (blk < m_total && m_used[size_t(blk)]) {
                    v = uint8_t(v | (0x80 >> b));
                    ++usedCount;
                }
            }
            want[i] = v;
        }
        Status st = af.read(o, have.data(), n);
        if (!st) {
            refuse("allocation file: " + describe(st) + " (image the medium first)");
            return false;
        }
        if (want == have)
            continue;
        for (size_t i = 0; i < n; ++i) {
            if (want[i] == have[i])
                continue;
            ++changedBytes;
            const uint8_t d = uint8_t(want[i] ^ have[i]);
            for (int b = 0; b < 8; ++b) {
                if (!(d & (0x80 >> b)))
                    continue;
                if (want[i] & (0x80 >> b)) {
                    ++missing;
                    if (missingBlocks.size() < (1u << 20))
                        missingBlocks.push_back(uint32_t((o + i) * 8 + uint64_t(b)));
                } else {
                    ++leaked;
                }
            }
        }
        if (!(st = af.write(o, want.data(), n))) {
            refuse("allocation file: " + describe(st));
            return false;
        }
    }
    if (changedBytes)
        act(1, "bitmap", fmt("allocation bitmap rewritten: %llu used blocks were marked free, %llu free blocks "
                             "were marked used", u64(missing), u64(leaked)));
    // Files owning blocks the bitmap had as free: either the bitmap lost them (a write cut
    // short) or the file's extent record was damaged and now points at foreign blocks. The
    // catalog wins (as in fsck_hfs), but the file is named: its content needs a look.
    if (!missingBlocks.empty()) {
        std::vector<Claim> cl = m_claims;
        std::sort(cl.begin(), cl.end(), [](const Claim &a, const Claim &b) { return a.start < b.start; });
        std::map<uint32_t, uint64_t> files; // cnid -> blocks
        size_t ci = 0;
        for (uint32_t blk : missingBlocks) { // ascending
            while (ci < cl.size() && uint64_t(cl[ci].start) + cl[ci].count <= blk)
                ++ci;
            if (ci < cl.size() && blk >= cl[ci].start && cl[ci].cnid)
                ++files[cl[ci].cnid];
        }
        size_t shown = 0;
        for (const auto &kv : files) {
            if (shown++ >= 1000) {
                damaged(fmt("... %llu more files with blocks that were marked free", u64(files.size() - 1000)));
                break;
            }
            damaged(objText(kv.first) + fmt(": %llu of its blocks were marked free in the allocation bitmap - "
                                            "verify its content", u64(kv.second)));
        }
    }
    const uint32_t freeBlocks = uint32_t(m_total - usedCount);
    if (m_vh.freeBlocks != freeBlocks) {
        act(1, "free-blocks", fmt("volume header freeBlocks %u -> %u", m_vh.freeBlocks, freeBlocks));
        m_vh.freeBlocks = freeBlocks;
    }
    if (m_vh.nextAllocation >= m_total) {
        act(1, "next-allocation", fmt("volume header nextAllocation %u -> 0", m_vh.nextAllocation));
        m_vh.nextAllocation = 0;
    }
    return true;
}

// A journal that is damaged, or was bypassed (pandata-hfsmount wrote without it and did not close the
// volume), is created anew instead of repaired: empty, and its first megabyte zeroed so that no
// stale transaction can follow the new header (xnu replays valid transactions past `end`).
bool Repairer::fixJournal()
{
    if (!(m_vh.attributes & kVolJournaled))
        return true;
    if (m_p.healthBefore.journal == JournalState::Pending) {
        refuse("the journal holds unreplayed transactions: replay it first (pandata-hfsmount replay)");
        return false;
    }
    JournalInfo ji;
    Status st = readJournalInfo(m_dev, m_off, m_vh, ji);
    const uint64_t volBytes = uint64_t(m_total) * m_bs;
    const bool infoOk = m_vh.journalInfoBlock && m_vh.journalInfoBlock < m_total && ji.size &&
                        !ji.external() && ji.offset + ji.size <= volBytes;
    if (ji.external()) {
        refuse("journal on another device: not supported");
        return false;
    }
    if (!infoOk) {
        refuse("journal info block unusable" + (st ? std::string() : " (" + describe(st) + ")") +
               ": the volume would have to be made unjournaled, which this repair does not do");
        return false;
    }
    const bool bypassed = m_p.healthBefore.writtenUnjournaled();
    const bool invalid = !st || m_p.healthBefore.journal == JournalState::Invalid || (!ji.haveHeader && !ji.needInit());
    if (!bypassed && !invalid)
        return true;
    // info block: kJINeedInit, then JournalWriter initializes header and flag like xnu
    uint8_t jib[512];
    const uint64_t at = m_off + uint64_t(m_vh.journalInfoBlock) * m_bs;
    if (!m_dev.readAt(at, jib, sizeof jib)) {
        refuse("cannot read the journal info block");
        return false;
    }
    putBe32(jib, be32(jib) | kJIJournalNeedInit | kJIJournalInFS);
    std::vector<uint8_t> zero(size_t(std::min<uint64_t>(ji.size, 1u << 20)), 0);
    if (!m_dev.writeAt(at, jib, sizeof jib) || !m_dev.writeAt(m_off + ji.offset, zero.data(), zero.size())) {
        refuse("journal re-initialization failed (in memory)");
        return false;
    }
    // JournalWriter reads the volume header from the device: give it the current one.
    uint8_t hb[512];
    m_vh.serialize(hb);
    if (!m_dev.writeAt(m_off + 1024, hb, sizeof hb)) {
        refuse("volume header write failed (in memory)");
        return false;
    }
    std::unique_ptr<JournalWriter> jw;
    if (!(st = JournalWriter::open(m_dev, m_off, jw))) {
        refuse("journal re-initialization failed: " + describe(st));
        return false;
    }
    act(1, "journal", bypassed ? "journal created anew (the volume was written without it and not closed)"
                               : "damaged journal created anew (empty)");
    return true;
}

bool Repairer::writeHeaders()
{
    VolumeHeader &vh = m_vh;
    if (vh.attributes & kVolInconsistent)
        act(1, "inconsistent", "kHFSVolumeInconsistentBit cleared (the volume checks clean after the repair)");
    if (!(vh.attributes & kVolUnmounted))
        act(1, "unmounted", "volume marked cleanly unmounted");
    if (m_p.actions.empty())
        return true; // nothing at all: leave the header alone
    vh.attributes = (vh.attributes | kVolUnmounted) & ~uint32_t(kVolInconsistent);
    vh.lastMountedVersion = kMountVersionFsck;
    vh.checkedDate = m_now;
    uint8_t hb[512];
    vh.serialize(hb);
    const uint64_t volBytes = uint64_t(m_total) * m_bs;
    if (!m_dev.writeAt(m_off + volBytes - 1024, hb, sizeof hb) || !m_dev.writeAt(m_off + 1024, hb, sizeof hb)) {
        refuse("volume header write failed (in memory)");
        return false;
    }
    // A copy at the partition end (xnu looks there for the alternate header of the partition).
    if (m_areaSize > volBytes) {
        const uint64_t partAlt = m_areaSize / 512 * 512 - 1024;
        uint8_t cur[512];
        if (partAlt >= volBytes && m_dev.readAt(m_off + partAlt, cur, sizeof cur)) {
            VolumeHeader pv;
            pv.parse(cur);
            if (headerOk(pv) && !m_dev.writeAt(m_off + partAlt, hb, sizeof hb)) {
                refuse("partition-end volume header write failed (in memory)");
                return false;
            }
        }
    }
    return true;
}

void Repairer::run()
{
    if (!loadHeader())
        return;
    m_binary = false;
    // extents first: the other special files may have overflow extents
    if (!loadTree(m_ext, kExtentsFileID, m_vh.extentsFile, compareExtentKeys, "extents"))
        return;
    m_ext.recs = m_ext.orig;
    {
        // catalog key compare: HFSX + kHFSBinaryCompare in the catalog header
        std::shared_ptr<Fork> cf;
        if (!openSpecialFork(kCatalogFileID, m_vh.catalogFile, cf))
            return;
        uint8_t h[512];
        if (!cf->read(0, h, sizeof h)) {
            refuse("catalog B-tree header unreadable (image the medium first)");
            return;
        }
        BTreeHeader ch;
        ch.parse(h + 14);
        m_binary = m_vh.isHfsx() && ch.keyCompareType == kHFSBinaryCompare;
    }
    const bool binary = m_binary;
    if (!loadTree(m_cat, kCatalogFileID, m_vh.catalogFile,
                  [binary](const uint8_t *a, size_t al, const uint8_t *b, size_t bl) {
                      return compareCatalogKeys(binary, a, al, b, bl);
                  },
                  "catalog"))
        return;
    if (m_vh.attributesFile.logicalSize &&
        !loadTree(m_attr, kAttributesFileID, m_vh.attributesFile, compareAttrKeys, "attributes"))
        return;
    if (!parseCatalog())
        return;
    fixOpenUnlinked();
    fixNames();
    if (refused())
        return;
    fixOrphans();
    if (refused())
        return;
    fixHardLinks();
    fixThreads();
    fixModes();
    fixExtentSlots();
    if (!fixAllocation())
        return;
    fixOverflowOrphans();
    fixAttributes();
    fixCounts();
    if (!writeTrees() || !writeBitmap() || !fixJournal() || !writeHeaders())
        return;
}

// ---------------------------------------------------------------- plan helpers

std::vector<ByteRange> diffRanges(CowBlockDevice &cow, BlockDevice &inner, Status &st)
{
    std::vector<ByteRange> out;
    std::vector<uint8_t> a(CowBlockDevice::kPage), b(CowBlockDevice::kPage);
    for (uint64_t pi : cow.pageList()) {
        const uint64_t off = pi * CowBlockDevice::kPage;
        const size_t n = size_t(std::min<uint64_t>(CowBlockDevice::kPage, inner.size() - off));
        if (!cow.readAt(off, a.data(), n) || !inner.readAt(off, b.data(), n)) {
            st = Status::error(Err::Io, fmt("cannot read @%llu", u64(off)), inner.lastError());
            return {};
        }
        if (std::memcmp(a.data(), b.data(), n) == 0)
            continue;
        if (!out.empty() && out.back().offset + out.back().length == off)
            out.back().length += n;
        else
            out.push_back({off, n});
    }
    return out;
}

} // namespace

// ---------------------------------------------------------------- API

Status planRepair(BlockDevice &dev, uint64_t volOffset, const RepairOptions &opt, RepairPlan &out)
{
    out = RepairPlan();
    out.volOffset = volOffset;
    Status st = assessVolume(dev, volOffset, out.healthBefore);
    if (!st && st.code == Err::Io)
        return st;
    if (st && out.healthBefore.lastMountedVersion == kHfsMountRepairing) {
        out.refusals.push_back("a repair of this volume was interrupted: restore its backup first "
                               "(pandata-hfsmount repair-undo <device> <backup> --yes), then repair again");
        return Status::success();
    }
    if (out.healthBefore.journal == JournalState::Pending) {
        out.refusals.push_back("the journal holds unreplayed transactions: replay it first (pandata-hfsmount replay); "
                               "the repair then checks the replayed volume");
        return Status::success();
    }
    if (out.healthBefore.journal == JournalState::External) {
        out.refusals.push_back("journal on another device: not supported");
        return Status::success();
    }
    out.image.reset(new CowBlockDevice(dev));
    // the check before (read-only, what `pandata-hfsmount check` says)
    {
        VolumeOptions vo;
        vo.areaSize = opt.areaSize;
        std::unique_ptr<Volume> v;
        Status vs = Volume::open(*out.image, volOffset, v, vo);
        if (vs)
            vs = checkConsistency(*v, out.before);
        if (!vs)
            out.checkError = describe(vs);
    }
    Repairer r(*out.image, volOffset, opt, out);
    r.run();
    if (!out.refusals.empty())
        return Status::success();
    if (out.actions.empty()) {
        // nothing changed: the volume must check clean as it is
        if (!out.checkError.empty())
            out.refusals.push_back("the check fails (" + out.checkError + ") but no known repair applies");
        else if (!out.before.ok())
            out.refusals.push_back("the check finds problems but no known repair applies: " +
                                   (out.before.problems.empty() ? std::string("?") : out.before.problems.front()));
        else if (!out.healthBefore.clean())
            out.refusals.push_back("volume state '" + out.healthBefore.describe() + "' has no known repair");
        return Status::success();
    }
    // verify the result
    {
        VolumeOptions vo;
        vo.areaSize = opt.areaSize;
        std::unique_ptr<Volume> v;
        Status vs = Volume::open(*out.image, volOffset, v, vo);
        if (vs)
            vs = checkConsistency(*v, out.after);
        out.afterChecked = vs.ok();
        if (!vs)
            out.refusals.push_back("the repaired volume cannot be opened: " + describe(vs));
        else if (!out.after.ok())
            out.refusals.push_back("the repaired volume still does not check clean (" +
                                   (out.after.problems.empty() ? std::string("?") : out.after.problems.front()) +
                                   "): nothing will be written");
        Status hs = assessVolume(*out.image, volOffset, out.healthAfter);
        if (vs && out.after.ok() && (!hs || !out.healthAfter.clean()))
            out.refusals.push_back("the repaired volume is not clean: " + out.healthAfter.describe());
    }
    Status ds;
    out.ranges = diffRanges(*out.image, dev, ds);
    if (!ds)
        return ds;
    std::vector<uint8_t> buf(1u << 20);
    for (const ByteRange &rg : out.ranges) {
        uint32_t crc = 0;
        for (uint64_t done = 0; done < rg.length;) {
            const size_t n = size_t(std::min<uint64_t>(buf.size(), rg.length - done));
            if (!dev.readAt(rg.offset + done, buf.data(), n))
                return Status::error(Err::Io, fmt("cannot read @%llu", u64(rg.offset + done)), dev.lastError());
            crc = crc32(crc, buf.data(), n);
            done += n;
        }
        out.rangeCrc.push_back(crc);
        out.bytes += rg.length;
    }
    return Status::success();
}

std::string describe(const RepairPlan &p, bool verbose)
{
    std::string s;
    s += "state       " + p.healthBefore.describe() + "\n";
    if (!p.checkError.empty())
        s += "check       cannot run: " + p.checkError + "\n";
    else
        s += fmt("check       %llu problem(s) found\n", u64(p.before.problemCount));
    if (verbose || p.before.problemCount <= 20)
        for (const std::string &x : p.before.problems)
            s += "              " + x + "\n";
    if (!p.actions.empty()) {
        s += fmt("repair      %llu fix(es), level %d:\n", u64(p.actions.size()), p.level());
        size_t shown = 0;
        for (const RepairAction &a : p.actions) {
            if (!verbose && shown++ >= 200) {
                s += fmt("              ... %llu more\n", u64(p.actions.size() - 200));
                break;
            }
            s += fmt("  [%d] ", a.level) + a.text + "\n";
        }
    }
    if (!p.damagedFiles.empty()) {
        s += fmt("affected    %llu file(s):\n", u64(p.damagedFiles.size()));
        for (const std::string &d : p.damagedFiles)
            s += "              " + d + "\n";
    }
    if (!p.ranges.empty())
        s += fmt("writes      %llu range(s), %llu bytes\n", u64(p.ranges.size()), u64(p.bytes));
    if (p.afterChecked)
        s += std::string("after       ") + (p.after.ok() ? "checks clean" : "STILL HAS PROBLEMS") +
             (p.healthAfter.clean() ? ", clean" : ", " + p.healthAfter.describe()) + "\n";
    for (const std::string &r : p.refusals)
        s += "REFUSED     " + r + "\n";
    if (p.nothingToDo())
        s += "nothing to repair: the volume checks clean\n";
    return s;
}

Status writeRepairBackup(BlockDevice &dev, const RepairPlan &plan, const std::wstring &path)
{
    if (plan.ranges.empty())
        return Status::error(Err::Invalid, "nothing to back up");
    return writeRangesBackup(dev, plan.volOffset, plan.ranges, path);
}

Status applyRepair(BlockDevice &dev, const RepairPlan &plan, RepairStats *stats,
                   const std::function<void(uint64_t, uint64_t)> &progress)
{
    RepairStats local;
    RepairStats &rs = stats ? *stats : local;
    rs = RepairStats();
    if (!plan.possible() || !plan.image)
        return Status::error(Err::Invalid, "the plan cannot be applied");
    if (dev.readOnly())
        return Status::error(Err::Denied, "device is open read-only");
    if (plan.ranges.empty())
        return Status::success();
    // 0. the device still holds what the plan was made from
    std::vector<uint8_t> buf(1u << 20);
    for (size_t i = 0; i < plan.ranges.size(); ++i) {
        uint32_t crc = 0;
        const ByteRange &rg = plan.ranges[i];
        for (uint64_t done = 0; done < rg.length;) {
            const size_t n = size_t(std::min<uint64_t>(buf.size(), rg.length - done));
            if (!dev.readAt(rg.offset + done, buf.data(), n))
                return Status::error(Err::Io, fmt("cannot read @%llu", u64(rg.offset + done)), dev.lastError());
            crc = crc32(crc, buf.data(), n);
            done += n;
        }
        if (crc != plan.rangeCrc[i])
            return Status::error(Err::Invalid, "the device changed since the plan was made: plan again");
    }
    const uint64_t prim = plan.volOffset + 1024;
    uint8_t vb[512];
    if (!plan.image->readAt(prim, vb, sizeof vb))
        return Status::error(Err::Io, "cannot read the repaired volume header");
    VolumeHeader nvh;
    nvh.parse(vb);
    const uint64_t alt = plan.volOffset + uint64_t(nvh.totalBlocks) * nvh.blockSize - 1024;
    auto has = [](const ByteRange &r, uint64_t at) { return at >= r.offset && at - r.offset < r.length; };
    std::vector<const ByteRange *> body, altR, primR;
    for (const ByteRange &r : plan.ranges)
        (has(r, prim) ? primR : has(r, alt) ? altR : body).push_back(&r);

    // 1. primary header: "repair in progress" (a cut from here on leaves a volume that is dirty,
    //    inconsistent and stamped 'HWR0': planRepair() refuses it until the backup is restored -
    //    a half-written B-tree must not be "repaired" a second time from mixed old/new nodes)
    //    (only when the plan rewrites the primary header: the backup covers that sector then)
    if (!primR.empty()) {
        if (!dev.readAt(prim, vb, sizeof vb))
            return Status::error(Err::Io, "cannot read the volume header", dev.lastError());
        putBe32(vb + 4, (be32(vb + 4) & ~uint32_t(kVolUnmounted)) | kVolInconsistent);
        putBe32(vb + 8, kHfsMountRepairing);
        if (!dev.writeAt(prim, vb, sizeof vb) || !dev.flush())
            return Status::error(Err::Io, "volume header write failed", dev.lastError());
    }
    uint64_t done = 0;
    auto put = [&](const std::vector<const ByteRange *> &list) -> Status {
        for (const ByteRange *r : list) {
            for (uint64_t o = 0; o < r->length;) {
                const size_t n = size_t(std::min<uint64_t>(buf.size(), r->length - o));
                if (!plan.image->readAt(r->offset + o, buf.data(), n))
                    return Status::error(Err::Io, "cannot read the repaired image");
                if (!dev.writeAt(r->offset + o, buf.data(), n))
                    return Status::error(Err::Io, fmt("write @%llu failed", u64(r->offset + o)), dev.lastError());
                o += n;
                done += n;
                rs.bytesWritten += n;
                if (progress)
                    progress(done, plan.bytes);
            }
            ++rs.rangesWritten;
        }
        if (!dev.flush())
            return Status::error(Err::Io, "flush failed", dev.lastError());
        return Status::success();
    };
    Status st;
    if (!(st = put(body)) || !(st = put(altR)) || !(st = put(primR)))
        return st;
    return Status::success();
}

} // namespace hfs
