#pragma once
// Copy-on-write view of a block device: writes land in memory (4 KiB pages), reads merge them
// over the inner device, which is never written. Used for the read-only "virtual journal
// replay" (applyReplay() onto it) and for dry runs.
//
// Thread-safety: reads may run concurrently with each other; a write must not race a read of
// the same range (pages are filled once, before the device is handed to a Volume).
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "block_device.h"

namespace hfs {

class CowBlockDevice : public BlockDevice
{
public:
    explicit CowBlockDevice(BlockDevice &inner) : m_inner(inner) {}

    uint64_t size() const override { return m_inner.size(); }
    uint32_t sectorSize() const override { return m_inner.sectorSize(); }
    bool     readOnly() const override { return false; }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    bool     writeAt(uint64_t offset, const void *buf, size_t len) override;
    bool     flush() override { return true; }
    uint32_t lastError() const override { return m_lastError; }

    size_t   pages() const;
    uint64_t overlayBytes() const { return uint64_t(pages()) * kPage; }
    // Indices of the pages written so far (page i = bytes [i * kPage, (i + 1) * kPage)), ascending.
    std::vector<uint64_t> pageList() const;

    static constexpr uint64_t kPage = 4096;

private:
    BlockDevice &m_inner;
    mutable std::mutex m_lock;
    std::map<uint64_t, std::unique_ptr<uint8_t[]>> m_pages; // page index -> kPage bytes
    uint32_t m_lastError = 0;
};

} // namespace hfs
