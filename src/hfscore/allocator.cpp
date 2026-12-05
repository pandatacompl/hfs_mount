#include "allocator.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace hfs {

namespace {
int popcount8(uint8_t b)
{
    int n = 0;
    for (; b; b &= uint8_t(b - 1))
        ++n;
    return n;
}
} // namespace

Status Allocator::load(const Fork &allocFile, uint32_t totalBlocks, uint32_t nextAllocation)
{
    m_total = totalBlocks;
    const uint64_t need = (uint64_t(totalBlocks) + 7) / 8;
    if (allocFile.size() < need || allocFile.mappedSize() < need)
        return Status::error(Err::Corrupt, "allocation file smaller than the volume bitmap");
    m_bits.assign(size_t(need), 0);
    Status st = allocFile.read(0, m_bits.data(), m_bits.size());
    if (!st)
        return st;
    m_free = countFree();
    m_next = nextAllocation < totalBlocks ? nextAllocation : 0;
    m_dirty.clear();
    m_hold.clear();
    m_heldCount = 0;
    m_opHeld.clear();
    m_groupHeld.clear();
    m_noRun = kNoRunUnknown;
    return Status::success();
}

bool Allocator::inUse(uint32_t b) const
{
    return b >= m_total || (m_bits[b / 8] & (0x80 >> (b % 8))) != 0;
}

bool Allocator::held(uint32_t b) const
{
    return !m_hold.empty() && b < m_total && (m_hold[b / 8] & (0x80 >> (b % 8))) != 0;
}

void Allocator::setHold(const ExtentDescriptor &e, bool on)
{
    if (m_hold.empty()) {
        if (!on)
            return;
        m_hold.assign(m_bits.size(), 0);
    }
    for (uint32_t b = e.startBlock; b < e.startBlock + e.blockCount && b < m_total; ++b) {
        uint8_t &byte = m_hold[b / 8];
        const uint8_t mask = uint8_t(0x80 >> (b % 8));
        if (on && !(byte & mask)) {
            byte = uint8_t(byte | mask);
            ++m_heldCount;
        } else if (!on && (byte & mask)) {
            byte = uint8_t(byte & ~mask);
            --m_heldCount;
            m_noRun = kNoRunUnknown;
        }
    }
}

void Allocator::commitHeld()
{
    m_groupHeld.insert(m_groupHeld.end(), m_opHeld.begin(), m_opHeld.end());
    m_opHeld.clear();
}

void Allocator::restoreHeld(const std::vector<ExtentDescriptor> &group)
{
    for (const ExtentDescriptor &e : group) {
        // only blocks that are still free (the group's own changes are on the device view)
        for (uint32_t b = e.startBlock; b < e.startBlock + e.blockCount && b < m_total; ++b)
            if (!inUse(b))
                setHold(ExtentDescriptor{b, 1}, true);
    }
    m_groupHeld = group;
}

void Allocator::releaseGroupHeld()
{
    for (const ExtentDescriptor &e : m_groupHeld)
        setHold(e, false);
    m_groupHeld.clear();
    for (const ExtentDescriptor &e : m_opHeld) // may overlap nothing, but keep them held
        setHold(e, true);
}

uint32_t Allocator::countFree() const
{
    uint64_t used = 0;
    const uint32_t full = m_total / 8;
    for (uint32_t i = 0; i < full; ++i)
        used += uint64_t(popcount8(m_bits[i]));
    for (uint32_t b = full * 8; b < m_total; ++b)
        used += inUse(b);
    return uint32_t(m_total - used);
}

void Allocator::set(uint32_t start, uint32_t count, bool used)
{
    for (uint32_t b = start; b < start + count; ++b) {
        uint8_t &byte = m_bits[b / 8];
        const uint8_t mask = uint8_t(0x80 >> (b % 8));
        byte = used ? uint8_t(byte | mask) : uint8_t(byte & ~mask);
    }
    if (count) {
        for (uint32_t g = start / 8 / kGranule; g <= (start + count - 1) / 8 / kGranule; ++g)
            m_dirty.insert(g);
    }
    if (used) {
        m_free -= count;
    } else {
        m_free += count;
        if (count)
            m_noRun = kNoRunUnknown;
    }
}

uint64_t Allocator::takenWord(uint32_t i) const
{
    uint64_t w;
    std::memcpy(&w, m_bits.data() + i, 8);
    if (!m_hold.empty()) {
        uint64_t h;
        std::memcpy(&h, m_hold.data() + i, 8);
        w |= h;
    }
    return w;
}

uint32_t Allocator::nextFree(uint32_t from) const
{
    uint32_t b = from;
    while (b < m_total) {
        if (b % 64 == 0 && b + 64 <= m_total && takenWord(b / 8) == ~uint64_t(0)) {
            b += 64;
            continue;
        }
        if (b % 8 == 0 && takenByte(b / 8) == 0xFF) {
            b += 8;
            continue;
        }
        if (!taken(b))
            return b;
        ++b;
    }
    return m_total;
}

// Next block that cannot be allocated (used or held); at most limit.
uint32_t Allocator::nextUsed(uint32_t from, uint32_t limit) const
{
    uint32_t b = from;
    limit = std::min(limit, m_total);
    while (b < limit) {
        if (b % 64 == 0 && b + 64 <= m_total && takenWord(b / 8) == 0) {
            b += 64;
            continue;
        }
        if (b % 8 == 0 && takenByte(b / 8) == 0x00 && b + 8 <= m_total) {
            b += 8;
            continue;
        }
        if (taken(b))
            return b;
        ++b;
    }
    return std::min(b, limit);
}

uint32_t Allocator::freeRunAt(uint32_t start, uint32_t max) const
{
    if (start >= m_total || taken(start))
        return 0;
    uint32_t end = nextUsed(start, uint32_t(std::min<uint64_t>(uint64_t(start) + max, m_total)));
    return std::min(end - start, max);
}

Status Allocator::allocate(uint32_t count, uint32_t hint, std::vector<ExtentDescriptor> &out,
                           bool contiguous)
{
    if (count == 0)
        return Status::success();
    if (count > m_free - m_heldCount)
        return Status::error(Err::NoSpace, "volume full: " + std::to_string(count) +
                                               " blocks needed, " + std::to_string(m_free - m_heldCount) +
                                               " free" +
                                               (m_heldCount ? " (+" + std::to_string(m_heldCount) +
                                                                  " freed, not yet journaled)"
                                                            : std::string()));
    std::vector<ExtentDescriptor> got;
    uint32_t left = count;
    auto take = [&](uint32_t start, uint32_t n) {
        set(start, n, true);
        if (!got.empty() && got.back().startBlock + got.back().blockCount == start)
            got.back().blockCount += n;
        else
            got.push_back(ExtentDescriptor{start, n});
        left -= n;
        m_next = start + n < m_total ? start + n : 0;
    };

    // 1. continue the fork in place
    if (hint && hint < m_total) {
        uint32_t n = freeRunAt(hint, left);
        if (n && (!contiguous || n == left))
            take(hint, n);
    }
    // 2. one run for the rest, first fit from the roving pointer, wrapping once (skipped when
    //    an earlier search found no run this long and nothing became free since)
    if (left && left < m_noRun) {
        const uint32_t starts[2] = {m_next, 0};
        for (int pass = 0; pass < 2 && left; ++pass) {
            const uint32_t limit = pass == 0 ? m_total : m_next;
            uint32_t b = starts[pass];
            while (left && b < limit) {
                b = nextFree(b);
                if (b >= m_total)
                    break;
                uint32_t e = nextUsed(b, uint32_t(std::min<uint64_t>(uint64_t(b) + left, m_total)));
                if (e - b >= left) {
                    take(b, left);
                    break;
                }
                b = e;
            }
        }
        if (left)
            m_noRun = left;
    }
    // 3. fragments, in address order from the roving pointer
    if (left && contiguous) {
        for (const ExtentDescriptor &e : got)
            set(e.startBlock, e.blockCount, false);
        return Status::error(Err::NoSpace, "no contiguous run of " + std::to_string(count) + " blocks");
    }
    for (int pass = 0; pass < 2 && left; ++pass) {
        uint32_t b = pass == 0 ? m_next : 0;
        while (left && b < m_total) {
            b = nextFree(b);
            if (b >= m_total)
                break;
            uint32_t e = nextUsed(b, uint32_t(std::min<uint64_t>(uint64_t(b) + left, m_total)));
            take(b, std::min(e - b, left));
            b = e;
        }
    }
    if (left) { // cannot happen: count <= m_free
        for (const ExtentDescriptor &e : got)
            set(e.startBlock, e.blockCount, false);
        return Status::error(Err::Corrupt, "allocation bitmap and free count disagree");
    }
    for (const ExtentDescriptor &e : got) {
        if (!out.empty() && out.back().startBlock + out.back().blockCount == e.startBlock)
            out.back().blockCount += e.blockCount;
        else
            out.push_back(e);
    }
    return Status::success();
}

Status Allocator::release(const ExtentDescriptor &e)
{
    if (uint64_t(e.startBlock) + e.blockCount > m_total)
        return Status::error(Err::Corrupt, "freeing blocks beyond the volume");
    for (uint32_t b = e.startBlock; b < e.startBlock + e.blockCount; ++b)
        if (!inUse(b)) {
            char m[96];
            std::snprintf(m, sizeof m, "freeing block %u that is already free", b);
            return Status::error(Err::Corrupt, m);
        }
    set(e.startBlock, e.blockCount, false);
    if (m_holding && e.blockCount) {
        setHold(e, true);
        m_opHeld.push_back(e);
    }
    return Status::success();
}

Status Allocator::reserve(const ExtentDescriptor &e)
{
    if (uint64_t(e.startBlock) + e.blockCount > m_total)
        return Status::error(Err::Corrupt, "reserving blocks beyond the volume");
    for (uint32_t b = e.startBlock; b < e.startBlock + e.blockCount; ++b)
        if (inUse(b))
            return Status::error(Err::Corrupt, "reserving a used block");
    set(e.startBlock, e.blockCount, true);
    return Status::success();
}

Status Allocator::flush(const Fork &allocFile)
{
    for (uint32_t g : m_dirty) {
        const uint64_t off = uint64_t(g) * kGranule;
        const size_t n = size_t(std::min<uint64_t>(kGranule, m_bits.size() - off));
        Status st = allocFile.write(off, m_bits.data() + off, n);
        if (!st)
            return st;
    }
    m_dirty.clear();
    return Status::success();
}

} // namespace hfs
