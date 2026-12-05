#include "cow_device.h"

#include <algorithm>
#include <cstring>
#include <vector>
#include <windows.h>

namespace hfs {

size_t CowBlockDevice::pages() const
{
    std::lock_guard<std::mutex> g(m_lock);
    return m_pages.size();
}

std::vector<uint64_t> CowBlockDevice::pageList() const
{
    std::lock_guard<std::mutex> g(m_lock);
    std::vector<uint64_t> r;
    r.reserve(m_pages.size());
    for (const auto &p : m_pages)
        r.push_back(p.first);
    return r;
}

bool CowBlockDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (offset > size() || len > size() - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    if (!len)
        return true;
    uint8_t *out = static_cast<uint8_t *>(buf);
    const uint64_t end = offset + len;
    // Overlay pages touching [offset, end); page memory is stable once created.
    std::vector<std::pair<uint64_t, const uint8_t *>> hits;
    {
        std::lock_guard<std::mutex> g(m_lock);
        for (auto it = m_pages.lower_bound(offset / kPage); it != m_pages.end() && it->first * kPage < end; ++it)
            hits.emplace_back(it->first, it->second.get());
    }
    uint64_t pos = offset;
    for (const auto &h : hits) {
        const uint64_t ps = h.first * kPage, pe = ps + kPage;
        if (ps > pos && !m_inner.readAt(pos, out + (pos - offset), size_t(ps - pos))) {
            m_lastError = m_inner.lastError();
            return false;
        }
        const uint64_t a = std::max(pos, ps), b = std::min(end, pe);
        std::memcpy(out + (a - offset), h.second + (a - ps), size_t(b - a));
        pos = b;
    }
    if (pos < end && !m_inner.readAt(pos, out + (pos - offset), size_t(end - pos))) {
        m_lastError = m_inner.lastError();
        return false;
    }
    return true;
}

bool CowBlockDevice::writeAt(uint64_t offset, const void *buf, size_t len)
{
    if (offset > size() || len > size() - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    const uint8_t *in = static_cast<const uint8_t *>(buf);
    const uint64_t end = offset + len;
    std::lock_guard<std::mutex> g(m_lock);
    for (uint64_t pi = offset / kPage; pi * kPage < end; ++pi) {
        const uint64_t ps = pi * kPage;
        auto &slot = m_pages[pi];
        if (!slot) {
            slot.reset(new uint8_t[kPage]);
            std::memset(slot.get(), 0, kPage);
            const uint64_t n = std::min<uint64_t>(kPage, size() - ps); // last page may be short
            if (!m_inner.readAt(ps, slot.get(), size_t(n))) {
                m_lastError = m_inner.lastError();
                m_pages.erase(pi);
                return false;
            }
        }
        const uint64_t a = std::max(offset, ps), b = std::min(end, ps + kPage);
        std::memcpy(slot.get() + (a - ps), in + (a - offset), size_t(b - a));
    }
    return true;
}

} // namespace hfs
