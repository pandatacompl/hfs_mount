// B-tree mutation (stage 6): insert / remove / replace with node split, empty-node release,
// index key maintenance, sibling links on every level, node map and tree file growth.
// Algorithms follow TN1150 "B-Trees" and the behaviour of xnu BTree*.c that fsck_hfs checks.
#include "btree.h"

#include <algorithm>
#include <cstring>

#include "endian.h"

namespace hfs {

// Decoded node being modified: raw records (keyLength field, key, padding, data).
struct BTree::MNode
{
    uint32_t num = 0;
    uint32_t fLink = 0;
    uint32_t bLink = 0;
    int8_t   kind = 0;
    uint8_t  height = 0;
    std::vector<std::vector<uint8_t>> recs;
};

// What happened to a node, as its parent needs to know.
struct BTree::ChildResult
{
    bool removed = false;          // node became empty and was freed
    bool firstChanged = false;     // first key changed: the parent's index key must follow
    std::vector<uint8_t> firstKey; // first key of the node (when !removed)
    bool split = false;            // node was split: `right` is its new right sibling
    uint32_t right = 0;
    std::vector<uint8_t> rightKey; // first key of `right`
};

namespace {

inline const uint8_t *recKey(const std::vector<uint8_t> &r) { return r.data() + 2; }
inline size_t recKeyLen(const std::vector<uint8_t> &r) { return be16(r.data()); }

std::vector<uint8_t> keyBytes(const std::vector<uint8_t> &rec)
{
    return std::vector<uint8_t>(recKey(rec), recKey(rec) + recKeyLen(rec));
}

std::vector<uint8_t> makeLeafRec(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen)
{
    size_t koff = 2 + keyLen;
    if (koff & 1)
        ++koff;
    std::vector<uint8_t> r(koff + dataLen, 0);
    putBe16(r.data(), uint16_t(keyLen));
    std::memcpy(r.data() + 2, key, keyLen);
    if (dataLen)
        std::memcpy(r.data() + koff, data, dataLen);
    if (r.size() & 1)
        r.push_back(0); // records are 2-byte aligned
    return r;
}

} // namespace

size_t BTree::maxRecordSize() const
{
    // Two records must always fit into one node, so that any overflow can be split in two.
    return ((size_t(m_hdr.nodeSize) - 14 - 2 * 3) / 2) & ~size_t(1);
}

size_t BTree::nodeBytes(const MNode &m) const
{
    size_t n = 14 + 2 * (m.recs.size() + 1);
    for (const auto &r : m.recs)
        n += r.size();
    return n;
}

std::vector<uint8_t> BTree::makeIndexRec(const uint8_t *key, size_t keyLen, uint32_t child) const
{
    const bool variable = (m_hdr.attributes & kBTVariableIndexKeysMask) != 0;
    size_t kl = variable ? keyLen : m_hdr.maxKeyLength;
    size_t koff = 2 + kl;
    if (koff & 1)
        ++koff;
    std::vector<uint8_t> r(koff + 4, 0);
    putBe16(r.data(), uint16_t(kl));
    std::memcpy(r.data() + 2, key, std::min(keyLen, kl));
    putBe32(r.data() + koff, child);
    return r;
}

void BTree::dropCache()
{
    std::lock_guard<std::mutex> g(m_lock);
    m_lru.clear();
    m_map.clear();
}

Status BTree::loadM(uint32_t n, MNode &out) const
{
    NodePtr node;
    Status st = loadNode(n, node);
    if (!st)
        return st;
    out = MNode();
    out.num = n;
    out.fLink = node->fLink;
    out.bLink = node->bLink;
    out.kind = node->kind;
    out.height = node->height;
    out.recs.reserve(node->numRecords());
    for (uint16_t i = 0; i < node->numRecords(); ++i)
        out.recs.emplace_back(node->record(i), node->record(i) + node->recordLen(i));
    return Status::success();
}

Status BTree::writeRaw(uint32_t n, std::vector<uint8_t> data)
{
    const uint32_t ns = m_hdr.nodeSize;
    if (n >= m_hdr.totalNodes || data.size() != ns)
        return corrupt(n, "write of a node outside the tree");
    Status st = m_fork->write(uint64_t(n) * ns, data.data(), ns);
    if (!st)
        return st;
    std::shared_ptr<BTreeNode> node;
    st = parseNode(n, std::move(data), node);
    if (!st)
        return st;
    std::lock_guard<std::mutex> g(m_lock);
    auto it = m_map.find(n);
    if (it != m_map.end()) {
        *it->second = node;
        m_lru.splice(m_lru.begin(), m_lru, it->second);
    } else {
        m_lru.push_front(node);
        m_map[n] = m_lru.begin();
        while (m_lru.size() > m_cacheCap) {
            m_map.erase(m_lru.back()->number);
            m_lru.pop_back();
        }
    }
    return Status::success();
}

Status BTree::writeM(const MNode &m)
{
    const uint32_t ns = m_hdr.nodeSize;
    if (nodeBytes(m) > ns)
        return corrupt(m.num, "node overflow on write");
    std::vector<uint8_t> d(ns, 0);
    putBe32(d.data() + 0, m.fLink);
    putBe32(d.data() + 4, m.bLink);
    d[8] = uint8_t(m.kind);
    d[9] = m.height;
    putBe16(d.data() + 10, uint16_t(m.recs.size()));
    size_t off = 14;
    for (size_t i = 0; i < m.recs.size(); ++i) {
        putBe16(d.data() + ns - 2 * (i + 1), uint16_t(off));
        std::memcpy(d.data() + off, m.recs[i].data(), m.recs[i].size());
        off += m.recs[i].size();
    }
    putBe16(d.data() + ns - 2 * (m.recs.size() + 1), uint16_t(off)); // free space
    return writeRaw(m.num, std::move(d));
}

Status BTree::writeHeader()
{
    NodePtr h;
    Status st = loadNode(0, h);
    if (!st)
        return st;
    std::vector<uint8_t> d = h->data;
    m_hdr.serialize(d.data() + 14);
    if (d == h->data) // nothing changed (most updates leave the header alone): no write
        return Status::success();
    return writeRaw(0, std::move(d));
}

// ---------------------------------------------------------------- node map

Status BTree::loadMap(std::vector<MapSeg> &segs) const
{
    segs.clear();
    NodePtr h;
    Status st = loadNode(0, h);
    if (!st)
        return st;
    if (h->kind != kNodeHeader || h->numRecords() < 3)
        return corrupt(0, "header node without map record");
    uint32_t bits = 0;
    segs.push_back(MapSeg{0, h->offsets[2], uint16_t(h->recordLen(2)), 0});
    bits += uint32_t(h->recordLen(2)) * 8;
    uint32_t next = h->fLink;
    uint32_t hops = 0;
    while (next) {
        if (++hops > m_hdr.totalNodes)
            return corrupt(next, "map node chain loop");
        NodePtr m;
        st = loadNode(next, m);
        if (!st)
            return st;
        if (m->kind != kNodeMap || m->numRecords() < 1)
            return corrupt(next, "map chain reaches a non-map node");
        segs.push_back(MapSeg{next, m->offsets[0], uint16_t(m->recordLen(0)), bits});
        bits += uint32_t(m->recordLen(0)) * 8;
        next = m->fLink;
    }
    return Status::success();
}

Status BTree::setMapBit(uint32_t n, bool used)
{
    std::vector<MapSeg> segs;
    Status st = loadMap(segs);
    if (!st)
        return st;
    for (const MapSeg &s : segs) {
        if (n < s.firstBit || n >= s.firstBit + uint32_t(s.length) * 8)
            continue;
        NodePtr node;
        if (!(st = loadNode(s.node, node)))
            return st;
        std::vector<uint8_t> d = node->data;
        uint32_t bit = n - s.firstBit;
        uint8_t &b = d[s.offset + bit / 8];
        uint8_t mask = uint8_t(0x80 >> (bit % 8));
        if (bool(b & mask) == used)
            return corrupt(n, used ? "node allocated twice" : "freeing a free node");
        b = used ? uint8_t(b | mask) : uint8_t(b & ~mask);
        return writeRaw(s.node, std::move(d));
    }
    return corrupt(n, "node not covered by the node map");
}

void BTree::notifyNode(uint32_t n, const NewNodeFn &fn) const
{
    if (!fn)
        return;
    // the node may span extents: report it in device-contiguous pieces of 512 bytes
    const uint64_t ns = m_hdr.nodeSize;
    uint64_t runDev = 0, runLen = 0;
    for (uint64_t o = 0; o < ns; o += 512) {
        uint64_t dev = 0;
        if (!m_fork->deviceOffset(uint64_t(n) * ns + o, dev))
            continue;
        if (runLen && runDev + runLen == dev) {
            runLen += 512;
            continue;
        }
        if (runLen)
            fn(runDev, runLen);
        runDev = dev;
        runLen = 512;
    }
    if (runLen)
        fn(runDev, runLen);
}

Status BTree::allocNode(uint32_t &n)
{
    Status st;
    if (m_hdr.freeNodes == 0 && !(st = grow(1)))
        return st;
    std::vector<MapSeg> segs;
    if (!(st = loadMap(segs)))
        return st;
    for (const MapSeg &s : segs) {
        NodePtr node;
        if (!(st = loadNode(s.node, node)))
            return st;
        const uint8_t *m = node->data.data() + s.offset;
        for (uint32_t i = 0; i < s.length; ++i) {
            if (m[i] == 0xFF)
                continue;
            for (int bit = 0; bit < 8; ++bit) {
                if (m[i] & (0x80 >> bit))
                    continue;
                uint32_t idx = s.firstBit + i * 8 + uint32_t(bit);
                if (idx >= m_hdr.totalNodes)
                    return corrupt(0, "node map: no free node although freeNodes = " +
                                          std::to_string(m_hdr.freeNodes));
                std::vector<uint8_t> d = node->data;
                d[s.offset + i] = uint8_t(d[s.offset + i] | (0x80 >> bit));
                if (!(st = writeRaw(s.node, std::move(d))))
                    return st;
                --m_hdr.freeNodes;
                n = idx;
                notifyNewNode(idx);
                return Status::success();
            }
        }
    }
    return corrupt(0, "node map: no free node although freeNodes = " + std::to_string(m_hdr.freeNodes));
}

Status BTree::grow(uint32_t addNodes)
{
    if (!m_grow)
        return Status::error(Err::NoSpace, m_name + " B-tree is full and cannot grow");
    const uint32_t ns = m_hdr.nodeSize;
    const uint32_t oldTotal = m_hdr.totalNodes;
    std::shared_ptr<Fork> f;
    Status st = m_grow(uint64_t(oldTotal + addNodes) * ns, f);
    if (!st)
        return st;
    const uint64_t newTotal64 = f->size() / ns;
    if (newTotal64 < uint64_t(oldTotal) + addNodes || newTotal64 > 0xFFFFFFFFull ||
        f->mappedSize() < newTotal64 * ns)
        return Status::error(Err::NoSpace, m_name + " B-tree file did not grow");
    const uint32_t newTotal = uint32_t(newTotal64);
    m_fork = std::move(f);
    // fsck_hfs: "Unused node is not erased" - free nodes must be zero, and the new blocks
    // hold whatever was there before.
    if (!m_growZeroed && !(st = m_fork->zero(uint64_t(oldTotal) * ns, uint64_t(newTotal - oldTotal) * ns)))
        return st;
    m_hdr.freeNodes += newTotal - oldTotal;
    m_hdr.totalNodes = newTotal;

    // Map capacity: add map nodes (taken from the new nodes) until every node has a bit.
    std::vector<MapSeg> segs;
    if (!(st = loadMap(segs)))
        return st;
    uint64_t cap = 0;
    for (const MapSeg &s : segs)
        cap += uint64_t(s.length) * 8;
    uint32_t candidate = oldTotal;
    while (cap < newTotal) {
        const uint32_t m = candidate++;
        if (m >= newTotal)
            return Status::error(Err::NoSpace, m_name + " B-tree: no room for a map node");
        // xnu ExtendBTree: one record of nodeSize - 20 bytes (2 bytes stay free).
        const uint16_t recLen = uint16_t(ns - 20);
        std::vector<uint8_t> d(ns, 0);
        d[8] = uint8_t(kNodeMap);
        putBe16(d.data() + 10, 1);
        putBe16(d.data() + ns - 2, 14);
        putBe16(d.data() + ns - 4, uint16_t(14 + recLen));
        notifyNewNode(m);
        if (!(st = writeRaw(m, std::move(d))))
            return st;
        // link from the last map holder (header node or map node)
        NodePtr last;
        if (!(st = loadNode(segs.back().node, last)))
            return st;
        std::vector<uint8_t> ld = last->data;
        putBe32(ld.data(), m);
        if (!(st = writeRaw(segs.back().node, std::move(ld))))
            return st;
        segs.push_back(MapSeg{m, 14, recLen, uint32_t(cap)});
        cap += uint64_t(recLen) * 8;
        if (!(st = setMapBit(m, true)))
            return st;
        --m_hdr.freeNodes;
    }
    return writeHeader();
}

Status BTree::reserve(uint32_t nodes)
{
    if (m_hdr.freeNodes >= nodes)
        return Status::success();
    return grow(nodes - m_hdr.freeNodes);
}

// ---------------------------------------------------------------- structure

Status BTree::descend(const uint8_t *key, size_t keyLen, std::vector<PathEntry> &path) const
{
    path.clear();
    uint32_t n = m_hdr.rootNode;
    int height = m_hdr.treeDepth;
    for (int level = 0; level < 32; ++level) {
        NodePtr node;
        Status st = loadNode(n, node);
        if (!st)
            return st;
        if (node->height != height)
            return corrupt(n, "height " + std::to_string(node->height) + ", expected " +
                                  std::to_string(height));
        const bool leaf = height == 1;
        if (node->kind != (leaf ? kNodeLeaf : kNodeIndex))
            return corrupt(n, "unexpected node kind " + std::to_string(node->kind));
        int nrec = node->numRecords();
        if (nrec == 0)
            return corrupt(n, "empty node on search path");
        int lo = 0, hi = nrec - 1, found = -1;
        Rec r;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (!(st = parseRec(*node, uint16_t(mid), r)))
                return st;
            if (m_cmp(r.key, r.keyLen, key, keyLen) <= 0) {
                found = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        if (found < 0)
            found = 0;
        path.push_back(PathEntry{n, uint16_t(found)});
        if (leaf)
            return Status::success();
        if (!(st = parseRec(*node, uint16_t(found), r)))
            return st;
        uint32_t child = be32(r.data);
        if (child == 0 || child >= m_hdr.totalNodes)
            return corrupt(n, "child pointer out of range");
        n = child;
        --height;
    }
    return corrupt(n, "tree deeper than 32 levels");
}

Status BTree::unlinkAndFree(const MNode &node)
{
    Status st;
    if (node.bLink) {
        MNode p;
        if (!(st = loadM(node.bLink, p)))
            return st;
        p.fLink = node.fLink;
        if (!(st = writeM(p)))
            return st;
    }
    if (node.fLink) {
        MNode nx;
        if (!(st = loadM(node.fLink, nx)))
            return st;
        nx.bLink = node.bLink;
        if (!(st = writeM(nx)))
            return st;
    }
    if (node.kind == kNodeLeaf) {
        if (m_hdr.firstLeafNode == node.num)
            m_hdr.firstLeafNode = node.fLink;
        if (m_hdr.lastLeafNode == node.num)
            m_hdr.lastLeafNode = node.bLink;
    }
    notifyNode(node.num, m_freedNode);
    // Clear the node itself too (xnu leaves garbage; zeros make dumps and fsck output saner).
    if (!(st = m_fork->zero(uint64_t(node.num) * m_hdr.nodeSize, m_hdr.nodeSize)))
        return st;
    {
        std::lock_guard<std::mutex> g(m_lock);
        auto it = m_map.find(node.num);
        if (it != m_map.end()) {
            m_lru.erase(it->second);
            m_map.erase(it);
        }
    }
    if (!(st = setMapBit(node.num, false)))
        return st;
    ++m_hdr.freeNodes;
    return Status::success();
}

Status BTree::commitNode(MNode &node, ChildResult &res)
{
    if (node.recs.empty()) {
        res.removed = true;
        return unlinkAndFree(node);
    }
    res.firstKey = keyBytes(node.recs[0]);
    const size_t ns = m_hdr.nodeSize;
    if (nodeBytes(node) <= ns)
        return writeM(node);

    // Split in two: the most balanced point where both halves fit.
    const size_t n = node.recs.size();
    std::vector<size_t> prefix(n + 1, 0);
    for (size_t i = 0; i < n; ++i)
        prefix[i + 1] = prefix[i] + node.recs[i].size();
    size_t best = 0, bestDiff = SIZE_MAX;
    for (size_t k = 1; k < n; ++k) {
        size_t left = 14 + prefix[k] + 2 * (k + 1);
        size_t right = 14 + (prefix[n] - prefix[k]) + 2 * (n - k + 1);
        if (left > ns || right > ns)
            continue;
        size_t diff = left > right ? left - right : right - left;
        if (diff < bestDiff) {
            bestDiff = diff;
            best = k;
        }
    }
    if (!best)
        return corrupt(node.num, "records do not fit into two nodes");
    MNode right;
    Status st = allocNode(right.num);
    if (!st)
        return st;
    right.kind = node.kind;
    right.height = node.height;
    right.recs.assign(node.recs.begin() + std::ptrdiff_t(best), node.recs.end());
    node.recs.resize(best);
    right.bLink = node.num;
    right.fLink = node.fLink;
    if (node.fLink) {
        MNode nx;
        if (!(st = loadM(node.fLink, nx)))
            return st;
        nx.bLink = right.num;
        if (!(st = writeM(nx)))
            return st;
    }
    node.fLink = right.num;
    if (node.kind == kNodeLeaf && m_hdr.lastLeafNode == node.num)
        m_hdr.lastLeafNode = right.num;
    if (!(st = writeM(node)) || !(st = writeM(right)))
        return st;
    res.split = true;
    res.right = right.num;
    res.rightKey = keyBytes(right.recs[0]);
    return Status::success();
}

Status BTree::fixUp(std::vector<PathEntry> &path, ChildResult res)
{
    Status st;
    for (int lvl = int(path.size()) - 2; lvl >= 0; --lvl) {
        if (!res.removed && !res.firstChanged && !res.split)
            return writeHeader();
        MNode p;
        if (!(st = loadM(path[size_t(lvl)].node, p)))
            return st;
        const size_t idx = path[size_t(lvl)].index;
        const uint32_t child = path[size_t(lvl) + 1].node;
        if (idx >= p.recs.size())
            return corrupt(p.num, "index position out of range");
        ChildResult up;
        if (res.removed) {
            p.recs.erase(p.recs.begin() + std::ptrdiff_t(idx));
            up.firstChanged = idx == 0;
        } else {
            if (res.firstChanged) {
                p.recs[idx] = makeIndexRec(res.firstKey.data(), res.firstKey.size(), child);
                up.firstChanged = idx == 0;
            }
            if (res.split)
                p.recs.insert(p.recs.begin() + std::ptrdiff_t(idx) + 1,
                              makeIndexRec(res.rightKey.data(), res.rightKey.size(), res.right));
        }
        if (!(st = commitNode(p, up)))
            return st;
        res = std::move(up);
    }
    // The root itself
    if (res.split) {
        MNode r;
        if (!(st = allocNode(r.num)))
            return st;
        r.kind = kNodeIndex;
        r.height = uint8_t(m_hdr.treeDepth + 1);
        r.recs.push_back(makeIndexRec(res.firstKey.data(), res.firstKey.size(), m_hdr.rootNode));
        r.recs.push_back(makeIndexRec(res.rightKey.data(), res.rightKey.size(), res.right));
        if (!(st = writeM(r)))
            return st;
        m_hdr.rootNode = r.num;
        ++m_hdr.treeDepth;
    } else if (res.removed) {
        m_hdr.treeDepth = 0;
        m_hdr.rootNode = 0;
        m_hdr.firstLeafNode = 0;
        m_hdr.lastLeafNode = 0;
    }
    // Collapse a root with a single child (xnu CollapseTree).
    while (m_hdr.treeDepth > 1) {
        MNode r;
        if (!(st = loadM(m_hdr.rootNode, r)))
            return st;
        if (r.recs.size() != 1)
            break;
        Rec rr;
        NodePtr rn;
        if (!(st = loadNode(r.num, rn)) || !(st = parseRec(*rn, 0, rr)))
            return st;
        const uint32_t child = be32(rr.data);
        if (!(st = unlinkAndFree(r)))
            return st;
        m_hdr.rootNode = child;
        --m_hdr.treeDepth;
    }
    return writeHeader();
}

// ---------------------------------------------------------------- public operations

Status BTree::insert(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen)
{
    if (keyLen > m_hdr.maxKeyLength)
        return Status::error(Err::Invalid, m_name + " B-tree: key too long");
    std::vector<uint8_t> rec = makeLeafRec(key, keyLen, data, dataLen);
    if (rec.size() > maxRecordSize())
        return Status::error(Err::Invalid, m_name + " B-tree: record too large");
    Status st = reserve(uint32_t(m_hdr.treeDepth) + 2);
    if (!st)
        return st;
    if (m_hdr.treeDepth == 0) {
        MNode l;
        if (!(st = allocNode(l.num)))
            return st;
        l.kind = kNodeLeaf;
        l.height = 1;
        l.recs.push_back(std::move(rec));
        if (!(st = writeM(l)))
            return st;
        m_hdr.treeDepth = 1;
        m_hdr.rootNode = m_hdr.firstLeafNode = m_hdr.lastLeafNode = l.num;
        m_hdr.leafRecords = 1;
        return writeHeader();
    }
    std::vector<PathEntry> path;
    if (!(st = descend(key, keyLen, path)))
        return st;
    MNode leaf;
    if (!(st = loadM(path.back().node, leaf)))
        return st;
    size_t pos = 0;
    while (pos < leaf.recs.size()) {
        int c = m_cmp(recKey(leaf.recs[pos]), recKeyLen(leaf.recs[pos]), key, keyLen);
        if (c == 0)
            return Status::error(Err::Exists, "");
        if (c > 0)
            break;
        ++pos;
    }
    leaf.recs.insert(leaf.recs.begin() + std::ptrdiff_t(pos), std::move(rec));
    ++m_hdr.leafRecords;
    ChildResult res;
    res.firstChanged = pos == 0;
    if (!(st = commitNode(leaf, res)))
        return st;
    return fixUp(path, std::move(res));
}

Status BTree::remove(const uint8_t *key, size_t keyLen)
{
    if (m_hdr.treeDepth == 0)
        return Status::error(Err::NotFound, "");
    // A replaced index key may be longer than the old one and split a node.
    Status st = reserve(uint32_t(m_hdr.treeDepth) + 1);
    if (!st)
        return st;
    std::vector<PathEntry> path;
    if (!(st = descend(key, keyLen, path)))
        return st;
    MNode leaf;
    if (!(st = loadM(path.back().node, leaf)))
        return st;
    size_t idx = leaf.recs.size();
    for (size_t i = 0; i < leaf.recs.size(); ++i)
        if (m_cmp(recKey(leaf.recs[i]), recKeyLen(leaf.recs[i]), key, keyLen) == 0) {
            idx = i;
            break;
        }
    if (idx == leaf.recs.size())
        return Status::error(Err::NotFound, "");
    leaf.recs.erase(leaf.recs.begin() + std::ptrdiff_t(idx));
    --m_hdr.leafRecords;
    ChildResult res;
    res.firstChanged = idx == 0;
    if (!(st = commitNode(leaf, res)))
        return st;
    return fixUp(path, std::move(res));
}

Status BTree::replace(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen)
{
    if (m_hdr.treeDepth == 0)
        return Status::error(Err::NotFound, "");
    Status st = reserve(uint32_t(m_hdr.treeDepth) + 1);
    if (!st)
        return st;
    std::vector<PathEntry> path;
    if (!(st = descend(key, keyLen, path)))
        return st;
    MNode leaf;
    if (!(st = loadM(path.back().node, leaf)))
        return st;
    for (size_t i = 0; i < leaf.recs.size(); ++i) {
        if (m_cmp(recKey(leaf.recs[i]), recKeyLen(leaf.recs[i]), key, keyLen) != 0)
            continue;
        // keep the stored key bytes (equal by comparison, maybe not byte-identical)
        std::vector<uint8_t> rec = makeLeafRec(recKey(leaf.recs[i]), recKeyLen(leaf.recs[i]), data, dataLen);
        if (rec.size() > maxRecordSize())
            return Status::error(Err::Invalid, m_name + " B-tree: record too large");
        leaf.recs[i] = std::move(rec);
        ChildResult res;
        if (!(st = commitNode(leaf, res)))
            return st;
        return fixUp(path, std::move(res));
    }
    return Status::error(Err::NotFound, "");
}

Status BTree::get(const uint8_t *key, size_t keyLen, std::vector<uint8_t> &data) const
{
    Iterator it;
    bool exact = false;
    Status st = search(key, keyLen, it, exact);
    if (!st)
        return st;
    if (!exact)
        return Status::error(Err::NotFound, "");
    data.assign(it.rec().data, it.rec().data + it.rec().dataLen);
    return Status::success();
}

} // namespace hfs
