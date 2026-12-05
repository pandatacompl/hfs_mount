#pragma once
// Apple disk image containers (stage 11b), each a BlockDevice over its backing store:
//   UdifDevice          .dmg  UDIF: raw / zero / zlib (UDZO) / bzip2 (UDBZ) / LZFSE (ULFO) /
//                              ADC (UDCO) chunks, block table from the XML plist or the old
//                              resource fork; LZMA (ULMO) is reported as unsupported
//   SparseImageDevice   .sparseimage ("sprs" header + bands)
//   SparseBundleDevice  .sparsebundle directory (Info.plist + bands\<hex>)
//   SubrangeDevice      a byte range of another device (UDIF stub, identity-raw UDIF)
// Encrypted images ("encrcdsa" / "cdsaencr" containers) are recognized only to be refused.
// Formats: keramics.github.io (UDIF, sparse image, sparse bundle) and the libyal libmodi
// notes. All of them are read-only except SubrangeDevice.
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "block_device.h"
#include "status.h"

namespace hfs {

class SubrangeDevice : public BlockDevice
{
public:
    SubrangeDevice(std::unique_ptr<BlockDevice> inner, uint64_t offset, uint64_t length,
                   bool readOnly);
    uint64_t size() const override { return m_length; }
    uint32_t sectorSize() const override { return 512; }
    bool     readOnly() const override { return m_readOnly; }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    bool     writeAt(uint64_t offset, const void *buf, size_t len) override;
    bool     flush() override { return m_inner->flush(); }
    uint32_t lastError() const override { return m_lastError; }

private:
    std::unique_ptr<BlockDevice> m_inner;
    uint64_t m_offset, m_length;
    bool m_readOnly;
    uint32_t m_lastError = 0;
};

// Read-only devices that decode on the fly share this: errors, a small chunk cache.
class ImageDeviceBase : public BlockDevice
{
public:
    uint32_t sectorSize() const override { return 512; }
    bool     readOnly() const override { return true; }
    bool     writeAt(uint64_t, const void *, size_t) override { return fail(19 /*WRITE_PROTECT*/); }
    bool     flush() override { return true; }
    uint32_t lastError() const override { return m_lastError; }
    // Last decode problem (corrupt chunk), for messages.
    std::string lastProblem() const;

protected:
    bool fail(uint32_t err) { m_lastError = err; return false; }
    bool failCorrupt(const std::string &why);

    // LRU of decoded chunks, keyed by chunk index.
    bool cacheGet(uint64_t key, std::shared_ptr<std::vector<uint8_t>> &out);
    void cachePut(uint64_t key, std::shared_ptr<std::vector<uint8_t>> v);
    size_t m_cacheMax = 16;

private:
    mutable std::mutex m_lock;
    std::list<std::pair<uint64_t, std::shared_ptr<std::vector<uint8_t>>>> m_lru;
    std::map<uint64_t, decltype(m_lru)::iterator> m_index;
    uint32_t m_lastError = 0;
    std::string m_problem;
};

// ------------------------------------------------------------------------------------ UDIF

struct UdifChunk
{
    uint32_t type = 0;
    uint64_t sector = 0;   // first sector in the image
    uint64_t sectors = 0;
    uint64_t offset = 0;   // absolute byte offset of the data in the backing file
    uint64_t length = 0;
};

struct UdifInfo
{
    uint64_t sectorCount = 0;     // koly media size
    uint64_t dataForkOffset = 0, dataForkLength = 0;
    bool     fromResourceFork = false; // block table from the old 'blkx' resources
    std::vector<std::string> partitions; // blkx names ("Apple_HFS : 2", ...)
    std::vector<UdifChunk> chunks; // sorted by sector, comments/terminators dropped
    uint32_t typesSeen = 0;       // bit per kind: 1 raw, 2 zero, 4 zlib, 8 bzip2, 16 lzfse, 32 adc, 64 lzma
    bool identityRaw() const;     // every sector stored raw at offset sector*512: plain image
    std::string formatName() const; // "UDZO (zlib)", "UDRW (raw)", ...
};

// "koly" trailer at the end of `dev`? (cheap check)
bool hasKolyTrailer(BlockDevice &dev);
// Parses the trailer and block table. Err::NotFound if there is no trailer.
Status readUdif(BlockDevice &dev, UdifInfo &info);

class UdifDevice : public ImageDeviceBase
{
public:
    UdifDevice(std::unique_ptr<BlockDevice> file, UdifInfo info);
    uint64_t size() const override { return m_size; }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    const UdifInfo &info() const { return m_info; }

private:
    bool readChunk(size_t idx, uint64_t from, uint8_t *out, size_t n);

    std::unique_ptr<BlockDevice> m_file;
    UdifInfo m_info;
    uint64_t m_size = 0;
};

// ------------------------------------------------------------------------------- sparse image

struct SparseImageInfo
{
    uint32_t sectorsPerBand = 0;
    uint64_t sectors = 0;
    std::vector<uint32_t> bandOfIndex; // array index (position in file) -> band number (1-based, 0 unused)
    size_t   bandsUsed = 0;
};

bool hasSparseImageHeader(BlockDevice &dev);
Status readSparseImage(BlockDevice &dev, SparseImageInfo &info);

class SparseImageDevice : public ImageDeviceBase
{
public:
    SparseImageDevice(std::unique_ptr<BlockDevice> file, SparseImageInfo info);
    uint64_t size() const override { return m_info.sectors * 512; }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    const SparseImageInfo &info() const { return m_info; }

private:
    std::unique_ptr<BlockDevice> m_file;
    SparseImageInfo m_info;
    uint64_t m_bandBytes;
    std::vector<int64_t> m_fileIndexOfBand; // band (0-based) -> array index, -1 = sparse
};

// ------------------------------------------------------------------------------ sparse bundle

struct SparseBundleInfo
{
    uint64_t bandSize = 0;
    uint64_t size = 0;
    bool     tokenEncrypted = false; // encrypted bundle (container header in `token`): not supported
};

// `dir` is the .sparsebundle directory. Err::NotFound if it is not one.
Status readSparseBundle(const std::wstring &dir, SparseBundleInfo &info);

class SparseBundleDevice : public ImageDeviceBase
{
public:
    SparseBundleDevice(std::wstring dir, SparseBundleInfo info);
    uint64_t size() const override { return m_info.size; }
    bool     readAt(uint64_t offset, void *buf, size_t len) override;
    const SparseBundleInfo &info() const { return m_info; }

private:
    BlockDevice *band(uint64_t idx, bool &missing);

    std::wstring m_dir;
    SparseBundleInfo m_info;
    std::mutex m_bandLock;
    std::map<uint64_t, std::unique_ptr<BlockDevice>> m_bands; // open band files (bounded)
    std::list<uint64_t> m_bandLru;
};

// --------------------------------------------------------------------------- encrypted image

// Encrypted images are NOT supported; this only recognizes one, for a clear refusal:
// "encrcdsa" at the start (v2) or "cdsaencr" at the end (v1) of `dev`.
bool hasEncryptedImageSignature(BlockDevice &dev);

} // namespace hfs
