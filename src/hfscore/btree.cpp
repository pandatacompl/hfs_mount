#include "btree.h"

#include <cstdio>

#include "endian.h"

namespace hfs {

namespace {
constexpr int kMaxDepth = 16; // xnu: kMaxTreeDepth / BTREE_MAXDEPTH (8); be generous
}

Status BTree::corrupt(uint32_t node, const std::string &what) const
{
    char b[64];
    std::snprintf(b, sizeof b, "%s B-tree node %u: ", m_name.c_str(), node);
    return Status::error(Err::Corrupt, b + what);
}

Status BTree::open(std::shared_ptr<Fork> fork, KeyCompare cmp, const char *name,
                   std::unique_ptr<BTree> &out, size_t cacheNodes)
{
    std::unique_ptr<BTree> t(new BTree);
    t->m_fork = std::move(fork);
    t->m_cmp = std::move(cmp);
    t->m_name = name;
    t->m_cacheCap = cacheNodes ? cacheNodes : 1;

    std::string pfx = std::string(name) + " B-tree: ";
    if (t->m_fork->size() < 512)
        return Status::error(Err::Corrupt, pfx + "file smaller than one node");
    uint8_t h[512];
    Status st = t->m_fork->read(0, h, sizeof h);
    if (!st)
        return st;
    if (int8_t(h[8]) != kNodeHeader)
        return Status::error(Err::Corrupt, pfx + "node 0 is not a header node");
    t->m_hdr.parse(h + 14);
    const BTreeHeader &hd = t->m_hdr;
    uint16_t ns = hd.nodeSize;
    if (ns < 512 || ns > 32768 || (ns & (ns - 1)))
        return Status::error(Err::Corrupt, pfx + "bad node size " + std::to_string(ns));
    if (hd.totalNodes == 0 || uint64_t(hd.totalNodes) * ns > t->m_fork->mappedSize())
        return Status::error(Err::Corrupt, pfx + "totalNodes " + std::to_string(hd.totalNodes) +
                                               " exceeds file size");
    if (hd.treeDepth > kMaxDepth)
        return Status::error(Err::Corrupt, pfx + "tree depth " + std::to_string(hd.treeDepth));
    if (hd.rootNode >= hd.totalNodes || hd.firstLeafNode >= hd.totalNodes ||
        hd.lastLeafNode >= hd.totalNodes)
        return Status::error(Err::Corrupt, pfx + "root/leaf node number out of range");
    if ((hd.treeDepth == 0) != (hd.rootNode == 0))
        return Status::error(Err::Corrupt, pfx + "inconsistent empty tree header");
    if (!(hd.attributes & kBTBigKeysMask))
        return Status::error(Err::Unsupported, pfx + "no big keys (classic HFS tree?)");
    if (hd.maxKeyLength < 6 || hd.maxKeyLength > ns / 2)
        return Status::error(Err::Corrupt, pfx + "bad maxKeyLength " + std::to_string(hd.maxKeyLength));
    out = std::move(t);
    return Status::success();
}

Status BTree::readNode(uint32_t n, std::shared_ptr<BTreeNode> &out) const
{
    if (n >= m_hdr.totalNodes)
        return corrupt(n, "node number beyond totalNodes " + std::to_string(m_hdr.totalNodes));
    const uint32_t ns = m_hdr.nodeSize;
    std::vector<uint8_t> data(ns);
    Status st = m_fork->read(uint64_t(n) * ns, data.data(), ns);
    if (!st)
        return st;
    return parseNode(n, std::move(data), out);
}

Status BTree::parseNode(uint32_t n, std::vector<uint8_t> data, std::shared_ptr<BTreeNode> &out) const
{
    const uint32_t ns = m_hdr.nodeSize;
    auto node = std::make_shared<BTreeNode>();
    node->number = n;
    node->data = std::move(data);
    const uint8_t *d = node->data.data();
    node->fLink = be32(d + 0);
    node->bLink = be32(d + 4);
    node->kind = int8_t(d[8]);
    node->height = d[9];
    uint32_t nrec = be16(d + 10);
    if (node->kind < kNodeLeaf || node->kind > kNodeMap)
        return corrupt(n, "bad node kind " + std::to_string(node->kind));
    if (14 + 2 * (nrec + 1) > ns)
        return corrupt(n, "numRecords " + std::to_string(nrec) + " too large");
    const uint32_t tableStart = ns - 2 * (nrec + 1);
    node->offsets.resize(nrec + 1);
    for (uint32_t i = 0; i <= nrec; ++i) {
        uint16_t o = be16(d + ns - 2 * (i + 1));
        if (o < 14 || o > tableStart)
            return corrupt(n, "record offset " + std::to_string(o) + " out of range");
        if (i && o <= node->offsets[i - 1])
            return corrupt(n, "record offsets not ascending");
        node->offsets[i] = o;
    }
    if (node->fLink >= m_hdr.totalNodes || node->bLink >= m_hdr.totalNodes)
        return corrupt(n, "sibling link out of range");
    out = std::move(node);
    return Status::success();
}

Status BTree::loadNode(uint32_t n, NodePtr &out) const
{
    {
        std::lock_guard<std::mutex> g(m_lock);
        auto it = m_map.find(n);
        if (it != m_map.end()) {
            m_lru.splice(m_lru.begin(), m_lru, it->second);
            out = *it->second;
            ++m_hits;
            return Status::success();
        }
        ++m_misses;
    }
    std::shared_ptr<BTreeNode> node;
    Status st = readNode(n, node);
    if (!st)
        return st;
    std::lock_guard<std::mutex> g(m_lock);
    auto it = m_map.find(n);
    if (it != m_map.end()) { // another thread loaded it meanwhile
        out = *it->second;
        return Status::success();
    }
    m_lru.push_front(node);
    m_map[n] = m_lru.begin();
    while (m_lru.size() > m_cacheCap) {
        m_map.erase(m_lru.back()->number);
        m_lru.pop_back();
    }
    out = std::move(node);
    return Status::success();
}

Status BTree::parseRec(const BTreeNode &node, uint16_t i, Rec &r) const
{
    const uint8_t *p = node.record(i);
    size_t len = node.recordLen(i);
    if (len < 2)
        return corrupt(node.number, "record too short");
    size_t kl = be16(p);
    if (kl > m_hdr.maxKeyLength || 2 + kl > len)
        return corrupt(node.number, "key length " + std::to_string(kl) + " in record " +
                                        std::to_string(i));
    r.key = p + 2;
    r.keyLen = kl;
    size_t dataOff;
    if (node.kind == kNodeIndex && !(m_hdr.attributes & kBTVariableIndexKeysMask))
        dataOff = 2 + m_hdr.maxKeyLength;
    else
        dataOff = 2 + kl;
    if (dataOff & 1)
        ++dataOff; // records are 2-byte aligned
    if (dataOff > len)
        return corrupt(node.number, "record " + std::to_string(i) + " has no data");
    r.data = p + dataOff;
    r.dataLen = len - dataOff;
    if (node.kind == kNodeIndex && r.dataLen < 4)
        return corrupt(node.number, "index record without child pointer");
    return Status::success();
}

Status BTree::search(const uint8_t *key, size_t keyLen, Iterator &it, bool &exact) const
{
    it = Iterator();
    it.m_tree = this;
    exact = false;
    if (m_hdr.treeDepth == 0)
        return Status::success(); // empty tree

    uint32_t n = m_hdr.rootNode;
    int expectHeight = m_hdr.treeDepth;
    for (int level = 0; level <= kMaxDepth; ++level) {
        NodePtr node;
        Status st = loadNode(n, node);
        if (!st)
            return st;
        if (node->height != expectHeight)
            return corrupt(n, "height " + std::to_string(node->height) + ", expected " +
                                  std::to_string(expectHeight));
        bool leaf = expectHeight == 1;
        if (node->kind != (leaf ? kNodeLeaf : kNodeIndex))
            return corrupt(n, "unexpected node kind " + std::to_string(node->kind));
        int nrec = node->numRecords();
        if (nrec == 0)
            return corrupt(n, "empty node on search path");

        // largest i with key_i <= key
        int lo = 0, hi = nrec - 1, found = -1;
        Rec r;
        bool eq = false;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            st = parseRec(*node, uint16_t(mid), r);
            if (!st)
                return st;
            int c = m_cmp(r.key, r.keyLen, key, keyLen);
            if (c <= 0) {
                found = mid;
                eq = c == 0;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        if (leaf) {
            it.m_node = node;
            it.m_index = found;
            exact = found >= 0 && eq;
            if (found >= 0) {
                st = parseRec(*node, uint16_t(found), it.m_rec);
                if (!st)
                    return st;
            }
            return Status::success();
        }
        if (found < 0)
            found = 0; // key below everything: leftmost branch
        st = parseRec(*node, uint16_t(found), r);
        if (!st)
            return st;
        uint32_t child = be32(r.data);
        if (child == 0 || child >= m_hdr.totalNodes)
            return corrupt(n, "child pointer " + std::to_string(child) + " out of range");
        n = child;
        --expectHeight;
    }
    return corrupt(n, "search did not reach a leaf");
}

Status BTree::lowerBound(const uint8_t *key, size_t keyLen, Iterator &it) const
{
    bool exact = false;
    Status st = search(key, keyLen, it, exact);
    if (!st || exact)
        return st;
    return it.next();
}

Status BTree::begin(Iterator &it) const
{
    it = Iterator();
    it.m_tree = this;
    if (m_hdr.treeDepth == 0 || m_hdr.firstLeafNode == 0)
        return Status::success();
    NodePtr node;
    Status st = loadNode(m_hdr.firstLeafNode, node);
    if (!st)
        return st;
    if (node->kind != kNodeLeaf)
        return corrupt(node->number, "firstLeafNode is not a leaf");
    it.m_node = node;
    it.m_index = 0;
    return it.settle();
}

Status BTree::Iterator::next()
{
    if (!m_node)
        return Status::success();
    ++m_index;
    return settle();
}

Status BTree::Iterator::settle()
{
    while (m_node && m_index >= int(m_node->numRecords())) {
        uint32_t f = m_node->fLink;
        if (f == 0) {
            m_node.reset();
            m_index = -1;
            return Status::success();
        }
        if (++m_hops > m_tree->m_hdr.totalNodes)
            return m_tree->corrupt(f, "leaf chain loop");
        NodePtr n;
        Status st = m_tree->loadNode(f, n);
        if (!st)
            return st;
        if (n->kind != kNodeLeaf)
            return m_tree->corrupt(f, "leaf chain reaches a non-leaf node");
        m_node = n;
        m_index = 0;
    }
    if (m_node)
        return m_tree->parseRec(*m_node, uint16_t(m_index), m_rec);
    return Status::success();
}

// ---------------------------------------------------------------- verify

namespace {
struct VerifyCtx
{
    uint32_t prevLeaf = 0;
    uint32_t prevLeafFLink = 0;
    uint32_t firstLeaf = 0;
    uint64_t leafRecords = 0;
    uint64_t visited = 0;
};
} // namespace

Status BTree::verify(uint64_t *leafRecordsSeen) const
{
    if (m_hdr.treeDepth == 0) {
        if (m_hdr.leafRecords != 0)
            return corrupt(0, "empty tree with leafRecords != 0");
        return Status::success();
    }
    VerifyCtx ctx;
    // Recursive lambda via std::function (depth <= kMaxDepth).
    std::function<Status(uint32_t, int, const Rec *, const Rec *)> walk =
        [&](uint32_t n, int height, const Rec *lo, const Rec *hi) -> Status {
        if (++ctx.visited > m_hdr.totalNodes)
            return corrupt(n, "node visited twice (cycle)");
        NodePtr node;
        Status st = loadNode(n, node);
        if (!st)
            return st;
        if (node->height != height)
            return corrupt(n, "height " + std::to_string(node->height) + ", expected " +
                                  std::to_string(height));
        bool leaf = height == 1;
        if (node->kind != (leaf ? kNodeLeaf : kNodeIndex))
            return corrupt(n, "unexpected node kind " + std::to_string(node->kind));
        uint16_t nrec = node->numRecords();
        if (nrec == 0)
            return corrupt(n, "empty node");
        std::vector<Rec> recs(nrec);
        for (uint16_t i = 0; i < nrec; ++i) {
            st = parseRec(*node, i, recs[i]);
            if (!st)
                return st;
            if (i && m_cmp(recs[i - 1].key, recs[i - 1].keyLen, recs[i].key, recs[i].keyLen) >= 0)
                return corrupt(n, "keys out of order at record " + std::to_string(i));
        }
        // fsck_hfs: "Index key doesn't match first node key" (below it would also lose lookups)
        if (lo && m_cmp(recs[0].key, recs[0].keyLen, lo->key, lo->keyLen) != 0)
            return corrupt(n, "first key differs from the parent index key");
        if (hi && m_cmp(recs[nrec - 1].key, recs[nrec - 1].keyLen, hi->key, hi->keyLen) >= 0)
            return corrupt(n, "last key not below next parent index key");
        if (leaf) {
            if (node->bLink != ctx.prevLeaf)
                return corrupt(n, "bLink " + std::to_string(node->bLink) + ", expected " +
                                      std::to_string(ctx.prevLeaf));
            if (ctx.prevLeaf && ctx.prevLeafFLink != n)
                return corrupt(ctx.prevLeaf, "fLink does not point to next leaf " +
                                                 std::to_string(n));
            if (!ctx.prevLeaf)
                ctx.firstLeaf = n;
            ctx.prevLeaf = n;
            ctx.prevLeafFLink = node->fLink;
            ctx.leafRecords += nrec;
            return Status::success();
        }
        for (uint16_t i = 0; i < nrec; ++i) {
            uint32_t child = be32(recs[i].data);
            if (child == 0 || child >= m_hdr.totalNodes)
                return corrupt(n, "child pointer out of range");
            st = walk(child, height - 1, &recs[i], i + 1 < nrec ? &recs[i + 1] : hi);
            if (!st)
                return st;
        }
        return Status::success();
    };
    Status st = walk(m_hdr.rootNode, m_hdr.treeDepth, nullptr, nullptr);
    if (!st)
        return st;
    if (ctx.prevLeafFLink != 0)
        return corrupt(ctx.prevLeaf, "last leaf has fLink");
    if (ctx.firstLeaf != m_hdr.firstLeafNode || ctx.prevLeaf != m_hdr.lastLeafNode)
        return corrupt(0, "header first/last leaf mismatch");
    if (ctx.leafRecords != m_hdr.leafRecords)
        return corrupt(0, "header leafRecords " + std::to_string(m_hdr.leafRecords) +
                              ", counted " + std::to_string(ctx.leafRecords));
    if (leafRecordsSeen)
        *leafRecordsSeen = ctx.leafRecords;
    return Status::success();
}

} // namespace hfs
