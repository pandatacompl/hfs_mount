#pragma once
// A fork (data / resource / special file) as a byte stream: logical offsets are mapped to
// device offsets through the complete extent list (the 8 in-record extents plus any extents
// overflow records, resolved by Volume when the fork is opened). Immutable, thread-safe
// (except setTail(), for the one owner of a fork that changes: VolumeWriter's extent maps).
#include <cstdint>
#include <vector>

#include "block_device.h"
#include "hfs_format.h"
#include "status.h"

namespace hfs {

class Fork
{
public:
    Fork(BlockDevice &dev, uint64_t volumeOffset, uint32_t blockSize, uint64_t logicalSize,
         std::vector<ExtentDescriptor> extents);

    uint64_t size() const { return m_size; }
    // Bytes covered by the extents (>= size() on a healthy volume).
    uint64_t mappedSize() const { return m_mapped; }
    const std::vector<ExtentDescriptor> &extents() const { return m_extents; }

    // Reads [offset, offset+len) - must lie within mappedSize() (callers clamp to size()).
    // Contiguous runs are read with one device call each.
    Status read(uint64_t offset, void *buf, size_t len) const;
    // Writes [offset, offset+len) - must lie within mappedSize() (write path, stage 6).
    Status write(uint64_t offset, const void *buf, size_t len) const;
    // Writes len zero bytes at offset.
    Status zero(uint64_t offset, uint64_t len) const;

    // Device byte offset of a logical offset (for diagnostics / journal); false if unmapped.
    bool deviceOffset(uint64_t offset, uint64_t &devOffset) const;

    // Logical byte offset where extent i begins (mappedSize() for i == extents().size()).
    uint64_t extentOffset(size_t i) const { return i < m_starts.size() ? m_starts[i] : m_mapped; }
    // Index of the extent holding logical byte `offset` (extents().size() if unmapped).
    size_t extentIndex(uint64_t offset) const;
    // Keeps extents [0, from), then appends ext[0..n); size() becomes mappedSize(). O(n) plus
    // the extents dropped. NOT thread-safe: only for a fork nobody else reads meanwhile.
    void setTail(size_t from, const ExtentDescriptor *ext, size_t n);

private:
    BlockDevice &m_dev;
    uint64_t m_volOffset;
    uint32_t m_blockSize;
    uint64_t m_size;
    uint64_t m_mapped = 0;
    std::vector<ExtentDescriptor> m_extents;
    std::vector<uint64_t> m_starts; // logical byte offset where each extent begins
};

} // namespace hfs
