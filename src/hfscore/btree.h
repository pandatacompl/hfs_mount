#pragma once
// Read-only HFS+ B-tree (catalog, extents overflow, attributes) - TN1150 "B-Trees".
//  - nodes are validated when loaded (descriptor, offset table, key lengths) so a damaged
//    node yields Err::Corrupt instead of out-of-bounds access;
//  - LRU node cache shared by all threads (nodes are immutable, handed out as shared_ptr);
//  - search() descends from the root, iterator follows the leaf chain (fLink) with loop
//    protection.
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "fork.h"
#include "hfs_format.h"
#include "status.h"

namespace hfs {

class BTreeNode
{
public:
    uint32_t number = 0;
    uint32_t fLink = 0;
    uint32_t bLink = 0;
    int8_t   kind = 0;
    uint8_t  height = 0;
    std::vector<uint8_t>  data;
    std::vector<uint16_t> offsets; // numRecords + 1 entries (last = free space start)

    uint16_t numRecords() const { return uint16_t(offsets.size() - 1); }
    const uint8_t *record(uint16_t i) const { return data.data() + offsets[i]; }
    size_t recordLen(uint16_t i) const { return size_t(offsets[i + 1]) - offsets[i]; }
};

using NodePtr = std::shared_ptr<const BTreeNode>;

// Compare key contents (bytes after the 16-bit keyLength). <0 / 0 / >0.
using KeyCompare = std::function<int(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)>;

class BTree
{
public:
    // Key-related view of one record in a leaf/index node.
    struct Rec
    {
        const uint8_t *key = nullptr;  // key content (after keyLength)
        size_t         keyLen = 0;
        const uint8_t *data = nullptr; // leaf: record data; index: 4-byte child pointer
        size_t         dataLen = 0;
    };

    class Iterator
    {
    public:
        bool valid() const { return m_node && m_index < m_node->numRecords(); }
        const Rec &rec() const { return m_rec; }
        // Advances to the next leaf record (follows fLink). End of tree -> !valid(), ok status.
        Status next();

    private:
        friend class BTree;
        Status settle(); // moves forward over empty positions and loads m_rec
        const BTree *m_tree = nullptr;
        NodePtr  m_node;
        int      m_index = -1;
        uint32_t m_hops = 0;
        Rec      m_rec;
    };

    // `name` is used in error messages ("catalog", "extents", "attributes").
    static Status open(std::shared_ptr<Fork> fork, KeyCompare cmp, const char *name,
                       std::unique_ptr<BTree> &out, size_t cacheNodes = 512);

    const BTreeHeader &header() const { return m_hdr; }
    const Fork &fork() const { return *m_fork; }
    const KeyCompare &compare() const { return m_cmp; }

    // Positions `it` on the leaf record with the largest key <= `key` (key content, without
    // keyLength). exact = keys equal. If all keys are greater, `it` is positioned before the
    // first record: it.valid() is false and it.next() moves to the first record.
    Status search(const uint8_t *key, size_t keyLen, Iterator &it, bool &exact) const;
    // First record with key >= `key`.
    Status lowerBound(const uint8_t *key, size_t keyLen, Iterator &it) const;
    // Iterator on the first leaf record.
    Status begin(Iterator &it) const;

    Status loadNode(uint32_t n, NodePtr &out) const;
    Status parseRec(const BTreeNode &node, uint16_t i, Rec &r) const;

    // Walks the whole tree (index levels and leaf chain) checking structure and key order.
    // For fsck-like diagnostics and fuzz tests; returns the first problem found.
    Status verify(uint64_t *leafRecordsSeen = nullptr) const;

    uint64_t cacheHits() const { return m_hits; }
    uint64_t cacheMisses() const { return m_misses; }

    // ------------------------------------------------------------ mutation (btree_write.cpp)
    // Stage 6. Nodes are written through the fork's device (a TxnDevice in VolumeWriter, so a
    // failed operation is discarded as a whole). Not safe against concurrent readers: the
    // caller serializes. Invariants kept (the ones fsck_hfs checks): every level is a doubly
    // linked list, index keys equal the first key of their child, header counts / first and
    // last leaf, node map bits = nodes in use. Underfull nodes are not merged (neither does
    // xnu); empty nodes are freed and a root with a single child is collapsed.
    //
    // Grows the tree file to at least `minSize` bytes (a multiple of nodeSize) and returns the
    // fork that maps the new size (VolumeWriter allocates blocks, updates the volume header).
    // zeroed: the callback has already zeroed the new space itself (VolumeWriter writes the
    // zeros directly, outside the metadata transaction / journal); otherwise grow() zeroes it
    // through the fork.
    using GrowFn = std::function<Status(uint64_t minSize, std::shared_ptr<Fork> &grown)>;
    void setGrow(GrowFn g, bool zeroed = false)
    {
        m_grow = std::move(g);
        m_growZeroed = zeroed;
    }
    // Called with the device range of every node taken into use (allocNode, new map nodes):
    // nothing on the device points at it before this operation (stage 14: the unjournaled
    // home write puts such nodes first, TxnDevice::markFresh).
    using NewNodeFn = std::function<void(uint64_t devOffset, uint64_t len)>;
    void setNewNode(NewNodeFn f) { m_newNode = std::move(f); }
    // ... and of every node freed (unlinkAndFree): it must not count as new if taken again in
    // the same group, the device still points at it (TxnDevice::markFreed).
    void setFreedNode(NewNodeFn f) { m_freedNode = std::move(f); }

    // key = key content (without keyLength). Exists if the key is already there (by this
    // tree's comparison, i.e. the volume's case rules for the catalog).
    Status insert(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen);
    Status remove(const uint8_t *key, size_t keyLen);
    // Replaces the data of an existing record (NotFound if absent).
    Status replace(const uint8_t *key, size_t keyLen, const uint8_t *data, size_t dataLen);
    // Copy of the data of the record with exactly this key.
    Status get(const uint8_t *key, size_t keyLen, std::vector<uint8_t> &data) const;
    // Makes sure `nodes` free nodes exist (grows the file if needed).
    Status reserve(uint32_t nodes);
    // Largest leaf record (keyLength field + key + data) this tree accepts.
    size_t maxRecordSize() const;
    void   dropCache();

private:
    BTree() = default;
    Status readNode(uint32_t n, std::shared_ptr<BTreeNode> &out) const;
    Status parseNode(uint32_t n, std::vector<uint8_t> data, std::shared_ptr<BTreeNode> &out) const;
    Status corrupt(uint32_t node, const std::string &what) const;

    // mutation internals (btree_write.cpp)
    struct MNode;
    struct ChildResult;
    struct PathEntry
    {
        uint32_t node;
        uint16_t index;
    };
    struct MapSeg
    {
        uint32_t node;     // header node (0) or a map node
        uint16_t offset;   // record offset in the node
        uint16_t length;   // bytes of map
        uint32_t firstBit; // node number of the first bit
    };
    Status loadM(uint32_t n, MNode &out) const;
    Status writeM(const MNode &m);
    Status writeRaw(uint32_t n, std::vector<uint8_t> data);
    Status writeHeader();
    Status descend(const uint8_t *key, size_t keyLen, std::vector<PathEntry> &path) const;
    Status commitNode(MNode &node, ChildResult &res);
    Status fixUp(std::vector<PathEntry> &path, ChildResult res);
    Status unlinkAndFree(const MNode &node);
    Status loadMap(std::vector<MapSeg> &segs) const;
    Status allocNode(uint32_t &n);
    Status setMapBit(uint32_t n, bool used);
    Status grow(uint32_t addNodes);
    std::vector<uint8_t> makeIndexRec(const uint8_t *key, size_t keyLen, uint32_t child) const;
    size_t nodeBytes(const MNode &m) const;
    void   notifyNode(uint32_t n, const NewNodeFn &fn) const;
    void   notifyNewNode(uint32_t n) const { notifyNode(n, m_newNode); }
    GrowFn m_grow;
    bool   m_growZeroed = false;
    NewNodeFn m_newNode, m_freedNode;

    std::shared_ptr<Fork> m_fork;
    KeyCompare  m_cmp;
    std::string m_name;
    BTreeHeader m_hdr;

    // LRU cache
    mutable std::mutex m_lock;
    mutable std::list<NodePtr> m_lru; // front = most recent
    mutable std::unordered_map<uint32_t, std::list<NodePtr>::iterator> m_map;
    size_t m_cacheCap = 512;
    mutable uint64_t m_hits = 0, m_misses = 0;
};

} // namespace hfs
