#include "block_device.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <windows.h>

#include "win_disk.h"

namespace hfs {

namespace {

class FileBlockDevice : public BlockDevice
{
public:
    FileBlockDevice(HANDLE h, uint64_t size, bool readOnly, uint32_t sectorSize)
        : m_h(h), m_size(size), m_readOnly(readOnly), m_sectorSize(sectorSize) {}
    ~FileBlockDevice() override { CloseHandle(m_h); }

    uint64_t size() const override { return m_size; }
    uint32_t sectorSize() const override { return m_sectorSize; }
    bool     readOnly() const override { return m_readOnly; }
    uint32_t lastError() const override { return m_lastError; }

    bool readAt(uint64_t offset, void *buf, size_t len) override
    {
        uint8_t *p = static_cast<uint8_t *>(buf);
        while (len > 0) {
            DWORD chunk = len > 0x40000000 ? 0x40000000 : DWORD(len);
            OVERLAPPED ov = {};
            ov.Offset = DWORD(offset);
            ov.OffsetHigh = DWORD(offset >> 32);
            DWORD got = 0;
            if (!ReadFile(m_h, p, chunk, &got, &ov)) {
                m_lastError = GetLastError();
                return false;
            }
            if (got != chunk) {
                m_lastError = ERROR_HANDLE_EOF;
                return false;
            }
            p += got; offset += got; len -= got;
        }
        return true;
    }

    bool writeAt(uint64_t offset, const void *buf, size_t len) override
    {
        if (m_readOnly) {
            m_lastError = ERROR_WRITE_PROTECT;
            return false;
        }
        // Images never grow: a write past the end means a bug upstream (wrong offset).
        if (offset > m_size || len > m_size - offset) {
            m_lastError = ERROR_HANDLE_EOF;
            return false;
        }
        const uint8_t *p = static_cast<const uint8_t *>(buf);
        while (len > 0) {
            DWORD chunk = len > 0x40000000 ? 0x40000000 : DWORD(len);
            OVERLAPPED ov = {};
            ov.Offset = DWORD(offset);
            ov.OffsetHigh = DWORD(offset >> 32);
            DWORD put = 0;
            if (!WriteFile(m_h, p, chunk, &put, &ov) || put != chunk) {
                m_lastError = GetLastError();
                return false;
            }
            p += put; offset += put; len -= put;
        }
        return true;
    }

    bool flush() override
    {
        if (m_readOnly)
            return true;
        if (!FlushFileBuffers(m_h)) {
            m_lastError = GetLastError();
            return false;
        }
        return true;
    }

private:
    HANDLE   m_h;
    uint64_t m_size;
    bool     m_readOnly;
    uint32_t m_sectorSize;
    uint32_t m_lastError = 0;
};

// Page-aligned scratch buffer (aligned for any sector size up to 4096).
struct BounceBuffer
{
    explicit BounceBuffer(size_t n) : p(static_cast<uint8_t *>(_aligned_malloc(n, 4096))) {}
    ~BounceBuffer() { _aligned_free(p); }
    BounceBuffer(const BounceBuffer &) = delete;
    BounceBuffer &operator=(const BounceBuffer &) = delete;
    uint8_t *p;
};

constexpr size_t kBounceSize = 1u << 20;

bool startsWithI(const std::wstring &s, const wchar_t *prefix)
{
    size_t n = std::wcslen(prefix);
    return s.size() >= n && _wcsnicmp(s.c_str(), prefix, n) == 0;
}

} // namespace

std::unique_ptr<BlockDevice> openImageFile(const std::wstring &path, bool writable,
                                           uint32_t *win32Error, uint32_t sectorSize)
{
    HANDLE h = CreateFileW(path.c_str(),
                           GENERIC_READ | (writable ? GENERIC_WRITE : 0),
                           FILE_SHARE_READ | (writable ? 0 : FILE_SHARE_WRITE),
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (win32Error)
            *win32Error = GetLastError();
        return nullptr;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz)) {
        if (win32Error)
            *win32Error = GetLastError();
        CloseHandle(h);
        return nullptr;
    }
    if (sectorSize < 512 || (sectorSize & (sectorSize - 1)))
        sectorSize = 512;
    return std::unique_ptr<BlockDevice>(
        new FileBlockDevice(h, uint64_t(sz.QuadPart), !writable, sectorSize));
}

bool isDevicePath(const std::wstring &path)
{
    if (startsWithI(path, L"\\\\.\\"))
        return true;
    // \\?\ is also the long-path prefix for files: only volume GUID / GLOBALROOT are devices.
    return startsWithI(path, L"\\\\?\\Volume{") || startsWithI(path, L"\\\\?\\GLOBALROOT\\");
}

std::unique_ptr<BlockDevice> openDevice(const std::wstring &path, bool writable,
                                        uint32_t *win32Error)
{
    if (isDevicePath(path))
        return DiskDevice::open(path, writable, win32Error);
    return openImageFile(path, writable, win32Error);
}

// ---------------------------------------------------------------------------------------------
// MemoryBlockDevice

MemoryBlockDevice::MemoryBlockDevice(std::vector<uint8_t> data, uint32_t sectorSize,
                                     bool readOnly, bool strictAlignment)
    : m_data(std::move(data)), m_sectorSize(sectorSize), m_readOnly(readOnly),
      m_strict(strictAlignment)
{
}

bool MemoryBlockDevice::checkAlign(uint64_t offset, const void *buf, size_t len)
{
    if (m_strict && (offset % m_sectorSize || len % m_sectorSize ||
                     reinterpret_cast<uintptr_t>(buf) % m_sectorSize)) {
        m_lastError = ERROR_INVALID_PARAMETER;
        return false;
    }
    return true;
}

bool MemoryBlockDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    ++m_ioCount;
    if (!checkAlign(offset, buf, len))
        return false;
    if (offset > m_data.size() || len > m_data.size() - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    std::memcpy(buf, m_data.data() + offset, len);
    return true;
}

bool MemoryBlockDevice::writeAt(uint64_t offset, const void *buf, size_t len)
{
    ++m_ioCount;
    if (m_readOnly) {
        m_lastError = ERROR_WRITE_PROTECT;
        return false;
    }
    if (!checkAlign(offset, buf, len))
        return false;
    if (offset > m_data.size() || len > m_data.size() - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    std::memcpy(m_data.data() + offset, buf, len);
    return true;
}

// ---------------------------------------------------------------------------------------------
// AlignedBlockDevice

AlignedBlockDevice::AlignedBlockDevice(std::unique_ptr<BlockDevice> inner, uint32_t bufferAlign)
    : m_inner(std::move(inner)),
      m_bufferAlign(bufferAlign && !(bufferAlign & (bufferAlign - 1)) ? bufferAlign : 4096)
{
    if (m_bufferAlign > 4096) // BounceBuffer is page-aligned
        m_bufferAlign = 4096;
}

bool AlignedBlockDevice::aligned(uint64_t offset, const void *buf, size_t len) const
{
    const uint32_t ss = m_inner->sectorSize();
    return offset % ss == 0 && len % ss == 0 &&
           reinterpret_cast<uintptr_t>(buf) % std::max(m_bufferAlign, 1u) == 0;
}

bool AlignedBlockDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (len == 0)
        return true;
    if (offset > size() || len > size() - offset)
        return fail(ERROR_HANDLE_EOF);
    if (aligned(offset, buf, len))
        return m_inner->readAt(offset, buf, len) || fail(m_inner->lastError());

    const uint32_t ss = m_inner->sectorSize();
    const size_t chunkMax = std::max<size_t>(kBounceSize / ss * ss, ss);
    BounceBuffer bb(chunkMax);
    if (!bb.p)
        return fail(ERROR_NOT_ENOUGH_MEMORY);

    uint8_t *out = static_cast<uint8_t *>(buf);
    const uint64_t end = offset + len;
    uint64_t pos = offset / ss * ss;               // aligned cursor
    const uint64_t alignedEnd = (end + ss - 1) / ss * ss;
    while (pos < alignedEnd) {
        size_t n = size_t(std::min<uint64_t>(chunkMax, alignedEnd - pos));
        if (!m_inner->readAt(pos, bb.p, n))
            return fail(m_inner->lastError());
        uint64_t from = std::max(pos, offset), to = std::min(pos + n, end);
        std::memcpy(out + (from - offset), bb.p + (from - pos), size_t(to - from));
        pos += n;
    }
    return true;
}

bool AlignedBlockDevice::writeAt(uint64_t offset, const void *buf, size_t len)
{
    if (readOnly())
        return fail(ERROR_WRITE_PROTECT);
    if (len == 0)
        return true;
    if (offset > size() || len > size() - offset)
        return fail(ERROR_HANDLE_EOF);
    if (aligned(offset, buf, len))
        return m_inner->writeAt(offset, buf, len) || fail(m_inner->lastError());

    const uint32_t ss = m_inner->sectorSize();
    const size_t chunkMax = std::max<size_t>(kBounceSize / ss * ss, ss);
    BounceBuffer bb(chunkMax);
    if (!bb.p)
        return fail(ERROR_NOT_ENOUGH_MEMORY);

    std::lock_guard<std::mutex> g(m_writeLock);
    const uint8_t *in = static_cast<const uint8_t *>(buf);
    const uint64_t end = offset + len;
    uint64_t pos = offset / ss * ss;
    const uint64_t alignedEnd = (end + ss - 1) / ss * ss;
    while (pos < alignedEnd) {
        size_t n = size_t(std::min<uint64_t>(chunkMax, alignedEnd - pos));
        uint64_t from = std::max(pos, offset), to = std::min(pos + n, end);
        // Edge sectors partially covered -> read them first (read-modify-write).
        if (from % ss) {
            if (!m_inner->readAt(pos, bb.p, ss))
                return fail(m_inner->lastError());
        }
        if (to % ss) {
            uint64_t lastSec = (to / ss) * ss;
            if (!(from % ss && lastSec == pos)) // not the sector we just read
                if (!m_inner->readAt(lastSec, bb.p + (lastSec - pos), ss))
                    return fail(m_inner->lastError());
        }
        std::memcpy(bb.p + (from - pos), in + (from - offset), size_t(to - from));
        if (!m_inner->writeAt(pos, bb.p, n))
            return fail(m_inner->lastError());
        pos += n;
    }
    return true;
}

} // namespace hfs
