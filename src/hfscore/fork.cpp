#include "fork.h"

#include <algorithm>
#include <cstdio>

namespace hfs {

Fork::Fork(BlockDevice &dev, uint64_t volumeOffset, uint32_t blockSize, uint64_t logicalSize,
           std::vector<ExtentDescriptor> extents)
    : m_dev(dev), m_volOffset(volumeOffset), m_blockSize(blockSize), m_size(logicalSize),
      m_extents(std::move(extents))
{
    m_starts.reserve(m_extents.size());
    for (const auto &e : m_extents) {
        m_starts.push_back(m_mapped);
        m_mapped += uint64_t(e.blockCount) * m_blockSize;
    }
}

bool Fork::deviceOffset(uint64_t offset, uint64_t &devOffset) const
{
    if (offset >= m_mapped)
        return false;
    size_t i = size_t(std::upper_bound(m_starts.begin(), m_starts.end(), offset) - m_starts.begin()) - 1;
    devOffset = m_volOffset + uint64_t(m_extents[i].startBlock) * m_blockSize + (offset - m_starts[i]);
    return true;
}

size_t Fork::extentIndex(uint64_t offset) const
{
    if (offset >= m_mapped)
        return m_extents.size();
    return size_t(std::upper_bound(m_starts.begin(), m_starts.end(), offset) - m_starts.begin()) - 1;
}

void Fork::setTail(size_t from, const ExtentDescriptor *ext, size_t n)
{
    if (from < m_extents.size()) {
        m_mapped = m_starts[from];
        m_extents.resize(from);
        m_starts.resize(from);
    }
    for (size_t i = 0; i < n; ++i) {
        m_extents.push_back(ext[i]);
        m_starts.push_back(m_mapped);
        m_mapped += uint64_t(ext[i].blockCount) * m_blockSize;
    }
    m_size = m_mapped;
}

Status Fork::read(uint64_t offset, void *buf, size_t len) const
{
    if (len == 0)
        return Status::success();
    if (offset > m_mapped || len > m_mapped - offset) {
        char m[128];
        std::snprintf(m, sizeof m, "read [%llu,+%zu) beyond fork extents (%llu bytes mapped)",
                      (unsigned long long)offset, len, (unsigned long long)m_mapped);
        return Status::error(Err::Corrupt, m);
    }
    uint8_t *out = static_cast<uint8_t *>(buf);
    size_t i = size_t(std::upper_bound(m_starts.begin(), m_starts.end(), offset) - m_starts.begin()) - 1;
    while (len) {
        // skip zero-length extents
        uint64_t extLen = uint64_t(m_extents[i].blockCount) * m_blockSize;
        uint64_t inExt = offset - m_starts[i];
        if (inExt >= extLen) {
            ++i;
            continue;
        }
        size_t n = size_t(std::min<uint64_t>(len, extLen - inExt));
        uint64_t dev = m_volOffset + uint64_t(m_extents[i].startBlock) * m_blockSize + inExt;
        if (!m_dev.readAt(dev, out, n)) {
            char m[96];
            std::snprintf(m, sizeof m, "device read at %llu (+%zu) failed",
                          (unsigned long long)dev, n);
            return Status::error(Err::Io, m, m_dev.lastError());
        }
        out += n;
        offset += n;
        len -= n;
        ++i;
    }
    return Status::success();
}

Status Fork::write(uint64_t offset, const void *buf, size_t len) const
{
    if (len == 0)
        return Status::success();
    if (offset > m_mapped || len > m_mapped - offset) {
        char m[128];
        std::snprintf(m, sizeof m, "write [%llu,+%zu) beyond fork extents (%llu bytes mapped)",
                      (unsigned long long)offset, len, (unsigned long long)m_mapped);
        return Status::error(Err::Invalid, m);
    }
    const uint8_t *in = static_cast<const uint8_t *>(buf);
    size_t i = size_t(std::upper_bound(m_starts.begin(), m_starts.end(), offset) - m_starts.begin()) - 1;
    while (len) {
        uint64_t extLen = uint64_t(m_extents[i].blockCount) * m_blockSize;
        uint64_t inExt = offset - m_starts[i];
        if (inExt >= extLen) {
            ++i;
            continue;
        }
        size_t n = size_t(std::min<uint64_t>(len, extLen - inExt));
        uint64_t dev = m_volOffset + uint64_t(m_extents[i].startBlock) * m_blockSize + inExt;
        if (!m_dev.writeAt(dev, in, n)) {
            char m[96];
            std::snprintf(m, sizeof m, "device write at %llu (+%zu) failed",
                          (unsigned long long)dev, n);
            return Status::error(Err::Io, m, m_dev.lastError());
        }
        in += n;
        offset += n;
        len -= n;
        ++i;
    }
    return Status::success();
}

Status Fork::zero(uint64_t offset, uint64_t len) const
{
    static const std::vector<uint8_t> zeros(1 << 20, 0);
    while (len) {
        size_t n = size_t(std::min<uint64_t>(len, zeros.size()));
        Status st = write(offset, zeros.data(), n);
        if (!st)
            return st;
        offset += n;
        len -= n;
    }
    return Status::success();
}

} // namespace hfs
