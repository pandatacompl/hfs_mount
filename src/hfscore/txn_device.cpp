#include "txn_device.h"

#include <algorithm>
#include <cstring>
#include <windows.h>

namespace hfs {

namespace {

int popcount8(uint8_t b)
{
    int n = 0;
    for (; b; b &= uint8_t(b - 1))
        ++n;
    return n;
}

// Dirty mask of the sectors [a, b) of a page touches (a, b relative to the page start).
uint8_t sectorMask(uint64_t a, uint64_t b)
{
    uint8_t m = 0;
    for (uint64_t s = a / TxnDevice::kSector; s * TxnDevice::kSector < b; ++s)
        m = uint8_t(m | (1u << s));
    return m;
}

constexpr size_t kMaxRun = 1u << 20; // largest single write

} // namespace

void TxnDevice::markFresh(uint64_t offset, uint64_t len)
{
    for (uint64_t s = offset / kSector; s * kSector < offset + len; ++s)
        if (!m_freedOp.count(s) && !m_freedGroup.count(s)) // freed here: the device still points at it
            m_freshOp.insert(s);
}

void TxnDevice::markFreed(uint64_t offset, uint64_t len)
{
    for (uint64_t s = offset / kSector; s * kSector < offset + len; ++s) {
        if (m_freshOp.erase(s) || m_freshGroup.erase(s))
            continue; // never reached the device: nothing there points at it
        m_freedOp.insert(s);
    }
}

bool TxnDevice::isFresh(uint64_t sector) const
{
    return m_freshOp.count(sector) || m_freshGroup.count(sector);
}

void TxnDevice::endOp(bool keep)
{
    if (keep) {
        m_freshGroup.insert(m_freshOp.begin(), m_freshOp.end());
        m_freedGroup.insert(m_freedOp.begin(), m_freedOp.end());
    }
    m_freshOp.clear();
    m_freedOp.clear();
}

void TxnDevice::clearGroup()
{
    m_group.clear();
    m_freshGroup.clear();
    m_freedGroup.clear();
}

TxnDevice::TxnDevice(BlockDevice &inner) : m_inner(inner), m_direct(*this) {}

bool TxnDevice::inRange(uint64_t offset, size_t len)
{
    if (offset > size() || len > size() - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    return true;
}

bool TxnDevice::readLayers(uint64_t offset, uint8_t *out, size_t len, const Pages *const *layers, int n)
{
    const uint64_t end = offset + len;
    uint64_t pending = offset; // start of the range still to read from the inner device
    auto flushInner = [&](uint64_t upTo) {
        if (upTo > pending && !m_inner.readAt(pending, out + (pending - offset), size_t(upTo - pending))) {
            m_lastError = m_inner.lastError();
            return false;
        }
        return true;
    };
    bool any = false;
    for (int i = 0; i < n; ++i)
        any |= !layers[i]->empty();
    if (!any)
        return flushInner(end);
    for (uint64_t pi = offset / kPage; pi * kPage < end; ++pi) {
        const Page *p = nullptr;
        for (int i = 0; i < n && !p; ++i) {
            auto it = layers[i]->find(pi);
            if (it != layers[i]->end())
                p = &it->second;
        }
        if (!p)
            continue;
        const uint64_t ps = pi * kPage;
        const uint64_t a = std::max(offset, ps), b = std::min(end, ps + kPage);
        if (!flushInner(a))
            return false;
        std::memcpy(out + (a - offset), p->data.get() + (a - ps), size_t(b - a));
        pending = b;
    }
    return flushInner(end);
}

bool TxnDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (!inRange(offset, len))
        return false;
    if (!len)
        return true;
    const Pages *layers[2] = {&m_op, &m_group};
    return readLayers(offset, static_cast<uint8_t *>(buf), len, layers, 2);
}

bool TxnDevice::writeAt(uint64_t offset, const void *buf, size_t len)
{
    if (!inRange(offset, len))
        return false;
    if (m_inner.readOnly()) {
        m_lastError = ERROR_WRITE_PROTECT;
        return false;
    }
    const uint8_t *in = static_cast<const uint8_t *>(buf);
    const uint64_t end = offset + len;
    for (uint64_t pi = offset / kPage; pi * kPage < end; ++pi) {
        const uint64_t ps = pi * kPage;
        Page &slot = m_op[pi];
        if (!slot.data) {
            slot.data.reset(new uint8_t[kPage]);
            auto g = m_group.find(pi);
            if (g != m_group.end()) {
                std::memcpy(slot.data.get(), g->second.data.get(), kPage);
            } else {
                std::memset(slot.data.get(), 0, kPage);
                const uint64_t n = std::min<uint64_t>(kPage, size() - ps); // last page may be short
                if (!m_inner.readAt(ps, slot.data.get(), size_t(n))) {
                    m_lastError = m_inner.lastError();
                    m_op.erase(pi);
                    return false;
                }
            }
        }
        const uint64_t a = std::max(offset, ps), b = std::min(end, ps + kPage);
        std::memcpy(slot.data.get() + (a - ps), in + (a - offset), size_t(b - a));
        slot.dirty = uint8_t(slot.dirty | sectorMask(a - ps, b - ps));
    }
    return true;
}

bool TxnDevice::writeThrough(uint64_t offset, const void *buf, size_t len)
{
    if (!inRange(offset, len))
        return false;
    if (!m_inner.writeAt(offset, buf, len)) {
        m_lastError = m_inner.lastError();
        return false;
    }
    const uint8_t *in = static_cast<const uint8_t *>(buf);
    const uint64_t end = offset + len;
    for (Pages *layer : {&m_op, &m_group}) {
        for (auto it = layer->lower_bound(offset / kPage); it != layer->end() && it->first * kPage < end; ++it) {
            const uint64_t ps = it->first * kPage;
            const uint64_t a = std::max(offset, ps), b = std::min(end, ps + kPage);
            std::memcpy(it->second.data.get() + (a - ps), in + (a - offset), size_t(b - a));
        }
    }
    return true;
}

// Order of the home write (stage 14: unjournaled writing on disks). The dirty sectors form
// runs (contiguous ranges, split where the "fresh" marking changes: markFresh() covers whole
// new B-tree nodes, so a split is always at a node boundary). Fresh runs - nodes nothing on
// the device points at yet - go first; then every other run (modified nodes, index records,
// node map bits and headers that point at the new nodes), ascending. Cut in between, the
// device holds unreferenced nodes, never a reference to a node that was not written. With a
// barrier, the device is flushed between the two groups so that its cache cannot reorder them.
bool TxnDevice::writeDirty(const Pages &pages, uint64_t *bytesWritten)
{
    struct Run
    {
        uint64_t start = 0;
        std::vector<uint8_t> data;
        bool fresh = true;
    };
    std::vector<Run> runs;
    for (const auto &kv : pages) {
        const uint64_t ps = kv.first * kPage;
        for (uint32_t s = 0; s < kPage / kSector; ++s) {
            if (!(kv.second.dirty & (1u << s)))
                continue;
            const uint64_t at = ps + uint64_t(s) * kSector;
            if (at >= size())
                break;
            const size_t n = size_t(std::min<uint64_t>(kSector, size() - at));
            const bool fresh = isFresh(at / kSector);
            if (runs.empty() || runs.back().start + runs.back().data.size() != at || runs.back().fresh != fresh) {
                runs.emplace_back();
                runs.back().start = at;
                runs.back().fresh = fresh;
            }
            Run &r = runs.back();
            r.data.insert(r.data.end(), kv.second.data.get() + s * kSector, kv.second.data.get() + s * kSector + n);
        }
    }
    uint64_t total = 0;
    auto put = [&](const Run &r) {
        for (size_t o = 0; o < r.data.size(); o += kMaxRun) {
            const size_t n = std::min(kMaxRun, r.data.size() - o);
            if (!m_inner.writeAt(r.start + o, r.data.data() + o, n)) {
                m_lastError = m_inner.lastError();
                return false;
            }
            total += n;
        }
        return true;
    };
    bool ok = true;
    bool anyFresh = false;
    for (auto it = runs.begin(); ok && it != runs.end(); ++it)
        if (it->fresh) {
            ok = put(*it);
            anyFresh = true;
        }
    if (ok && anyFresh && m_barrier && !m_inner.flush()) {
        m_lastError = m_inner.lastError();
        ok = false;
    }
    for (auto it = runs.begin(); ok && it != runs.end(); ++it)
        if (!it->fresh)
            ok = put(*it);
    if (bytesWritten)
        *bytesWritten = total;
    return ok;
}

bool TxnDevice::commit(uint64_t *bytesWritten)
{
    if (m_grouping) {
        for (auto &kv : m_op) {
            Page &g = m_group[kv.first];
            const uint8_t dirty = uint8_t(g.dirty | kv.second.dirty);
            g.data = std::move(kv.second.data); // the operation's page started as the group's
            g.dirty = dirty;
                }
        m_op.clear();
        endOp(true);
        if (bytesWritten)
            *bytesWritten = 0;
        return true;
    }
    if (!writeDirty(m_op, bytesWritten))
        return false;
    m_op.clear();
    endOp(false); // written home: nothing to carry over
    return true;
}

void TxnDevice::dirtyRanges(uint64_t base, uint64_t limit, uint32_t unit, bool withOp,
                            std::vector<std::pair<uint64_t, uint64_t>> &ranges) const
{
    ranges.clear();
    auto addPage = [&](uint64_t pi, uint8_t dirty) {
        const uint64_t ps = pi * kPage;
        for (uint32_t s = 0; s < kPage / kSector; ++s) {
            if (!(dirty & (1u << s)))
                continue;
            const uint64_t a = ps + uint64_t(s) * kSector;
            if (a < base || a >= limit)
                continue; // outside the journaled area: written home only
            const uint64_t ra = base + (a - base) / unit * unit;
            const uint64_t rb = std::min(limit, base + (a + kSector - base + unit - 1) / unit * unit);
            if (!ranges.empty() && ra <= ranges.back().second)
                ranges.back().second = std::max(ranges.back().second, rb);
            else
                ranges.push_back({ra, rb});
        }
    };
    auto g = m_group.begin();
    auto o = withOp ? m_op.begin() : m_op.end();
    while (g != m_group.end() || o != m_op.end()) { // merge by page index (ascending)
        if (o == m_op.end() || (g != m_group.end() && g->first < o->first)) {
            addPage(g->first, g->second.dirty);
            ++g;
        } else if (g == m_group.end() || o->first < g->first) {
            addPage(o->first, o->second.dirty);
            ++o;
        } else {
            addPage(g->first, uint8_t(g->second.dirty | o->second.dirty));
            ++g;
            ++o;
        }
    }
}

void TxnDevice::journalEstimate(uint64_t base, uint64_t limit, uint32_t unit, uint32_t maxBlock,
                                bool withOp, uint64_t &bytes, uint64_t &blocks) const
{
    bytes = blocks = 0;
    if (!unit || maxBlock < unit)
        return;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    dirtyRanges(base, limit, unit, withOp, ranges);
    for (const auto &r : ranges) {
        const uint64_t n = r.second - r.first;
        bytes += n;
        blocks += (n + maxBlock - 1) / maxBlock;
    }
}

uint64_t TxnDevice::groupDirtyBytes() const
{
    uint64_t n = 0;
    for (const auto &kv : m_group)
        n += uint64_t(popcount8(kv.second.dirty)) * kSector;
    return n;
}

bool TxnDevice::writeGroupHome(uint64_t *bytesWritten)
{
    return writeDirty(m_group, bytesWritten);
}

bool TxnDevice::groupBlocks(uint64_t base, uint64_t limit, uint32_t unit, uint32_t maxBlock,
                            std::vector<Block> &out)
{
    out.clear();
    if (!unit || maxBlock < unit || limit > size())
        return false;
    // 1. dirty sector runs, rounded out to units, merged
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    dirtyRanges(base, limit, unit, false, ranges);
    // 2. split, read the content as the group sees it
    const Pages *layers[1] = {&m_group};
    for (const auto &r : ranges) {
        for (uint64_t a = r.first; a < r.second;) {
            const uint64_t n = std::min<uint64_t>(maxBlock, r.second - a);
            Block b;
            b.offset = a;
            b.data.resize(size_t(n));
            if (!readLayers(a, b.data.data(), size_t(n), layers, 1))
                return false;
            out.push_back(std::move(b));
            a += n;
        }
    }
    return true;
}

} // namespace hfs
