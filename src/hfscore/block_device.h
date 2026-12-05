#pragma once
// Block device abstraction.
//   - image files (.img/.dd/.raw, uncompressed .dmg)               -> openImageFile()
//     (compressed / sparse images: source.h openSource(), stage 11)
//   - \\.\PhysicalDriveN, \\.\HarddiskNPartitionM, \\.\X:, \\?\Volume{..} -> DiskDevice (win_disk.h)
//   - memory (tests, fuzzing)                                       -> MemoryBlockDevice
// openDevice() picks the right one by path.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hfs {

class BlockDevice
{
public:
    virtual ~BlockDevice() = default;

    virtual uint64_t size() const = 0;
    // Logical sector size: granularity of LBAs in partition tables and of raw-device I/O.
    virtual uint32_t sectorSize() const = 0;
    virtual bool     readOnly() const = 0;

    // Positional I/O, any offset/length/buffer alignment (devices that need alignment are
    // wrapped in AlignedBlockDevice). Thread-safe. Return false on short read/write or I/O
    // error (lastError() gives the Win32 error code).
    virtual bool readAt(uint64_t offset, void *buf, size_t len) = 0;
    virtual bool writeAt(uint64_t offset, const void *buf, size_t len) = 0;
    virtual bool flush() = 0;

    virtual uint32_t lastError() const = 0;
};

// Read-only or read-write view of a raw image file (.img/.dd/.bin, uncompressed .dmg).
// sectorSize: logical sector size of the imaged disk (512, or 4096 for 4Kn disks); it only
// matters for partition-table LBAs (the partition parser also auto-detects 4K GPT).
std::unique_ptr<BlockDevice> openImageFile(const std::wstring &path, bool writable,
                                           uint32_t *win32Error = nullptr,
                                           uint32_t sectorSize = 512);

// True for Win32 device namespace paths (\\.\..., \\?\Volume{...}, \\?\GLOBALROOT\...).
bool isDevicePath(const std::wstring &path);

// Opens an image file or a Windows disk/partition/volume device (DiskDevice).
// Writable disk devices still refuse writes until DiskDevice::prepareWrite() succeeds.
std::unique_ptr<BlockDevice> openDevice(const std::wstring &path, bool writable,
                                        uint32_t *win32Error = nullptr);

// In-memory device for unit tests / fuzzing. strictAlignment emulates a raw disk: I/O whose
// offset or length is not a multiple of sectorSize, or whose buffer is not aligned to
// sectorSize, fails with ERROR_INVALID_PARAMETER.
class MemoryBlockDevice : public BlockDevice
{
public:
    explicit MemoryBlockDevice(std::vector<uint8_t> data, uint32_t sectorSize = 512,
                               bool readOnly = false, bool strictAlignment = false);

    uint64_t size() const override { return m_data.size(); }
    uint32_t sectorSize() const override { return m_sectorSize; }
    bool     readOnly() const override { return m_readOnly; }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    bool     writeAt(uint64_t offset, const void *buf, size_t len) override;
    bool     flush() override { return true; }
    uint32_t lastError() const override { return m_lastError; }

    std::vector<uint8_t> &data() { return m_data; }
    uint64_t ioCount() const { return m_ioCount; }

private:
    bool checkAlign(uint64_t offset, const void *buf, size_t len);

    std::vector<uint8_t> m_data;
    uint32_t m_sectorSize;
    bool     m_readOnly;
    bool     m_strict;
    uint32_t m_lastError = 0;
    uint64_t m_ioCount = 0;
};

// Adapter over a device that only accepts sector-aligned I/O (offset and length multiples of
// inner.sectorSize(), buffer aligned to bufferAlign). Unaligned reads go through a bounce
// buffer; unaligned writes do read-modify-write of the edge sectors (serialized by a mutex so
// two partial writes into the same sector cannot lose each other's bytes).
class AlignedBlockDevice : public BlockDevice
{
public:
    AlignedBlockDevice(std::unique_ptr<BlockDevice> inner, uint32_t bufferAlign);

    uint64_t size() const override { return m_inner->size(); }
    uint32_t sectorSize() const override { return m_inner->sectorSize(); }
    bool     readOnly() const override { return m_inner->readOnly(); }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    bool     writeAt(uint64_t offset, const void *buf, size_t len) override;
    bool     flush() override { return m_inner->flush(); }
    uint32_t lastError() const override { return m_lastError; }

protected:
    BlockDevice &inner() { return *m_inner; }

private:
    bool aligned(uint64_t offset, const void *buf, size_t len) const;
    bool fail(uint32_t err) { m_lastError = err; return false; }

    std::unique_ptr<BlockDevice> m_inner;
    uint32_t   m_bufferAlign;
    std::mutex m_writeLock;
    uint32_t   m_lastError = 0;
};

} // namespace hfs
