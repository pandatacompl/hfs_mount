#include "disk_image.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <windows.h>

#include "codecs.h"
#include "endian.h"
#include "plist.h"

namespace hfs {

namespace {

constexpr uint64_t kSector = 512;
constexpr uint64_t kMaxChunkBytes = 64ull << 20;   // one decoded UDIF chunk (Apple: 1 MiB)
constexpr uint64_t kMaxPlistBytes = 64ull << 20;

Status corrupt(const std::string &what, const std::string &m)
{
    return Status::error(Err::Corrupt, what + ": " + m);
}

bool readAll(BlockDevice &d, uint64_t off, void *buf, size_t n)
{
    return off <= d.size() && n <= d.size() - off && d.readAt(off, buf, n);
}

// UDIF chunk types
constexpr uint32_t kZeroFill = 0x00000000, kRaw = 0x00000001, kIgnore = 0x00000002,
                   kComment = 0x7FFFFFFE, kAdc = 0x80000004, kZlib = 0x80000005,
                   kBzip2 = 0x80000006, kLzfse = 0x80000007, kLzma = 0x80000008,
                   kTerminator = 0xFFFFFFFF;

uint32_t typeBit(uint32_t t)
{
    switch (t) {
    case kRaw: return 1;
    case kZeroFill: case kIgnore: return 2;
    case kZlib: return 4;
    case kBzip2: return 8;
    case kLzfse: return 16;
    case kAdc: return 32;
    case kLzma: return 64;
    }
    return 128;
}

Status parseMish(const uint8_t *d, size_t n, uint64_t dataForkOffset, std::vector<UdifChunk> &out)
{
    if (n < 204 || std::memcmp(d, "mish", 4) != 0)
        return corrupt("UDIF", "block table without the 'mish' signature");
    const uint64_t start = be64(d + 8), count = be64(d + 16), base = be64(d + 24);
    const uint32_t entries = be32(d + 200);
    if (entries > (n - 204) / 40)
        return corrupt("UDIF", "block table entry count past its data");
    if (start > (1ull << 48) || count > (1ull << 48))
        return corrupt("UDIF", "block table sector range out of bounds");
    for (uint32_t i = 0; i < entries; ++i) {
        const uint8_t *e = d + 204 + size_t(i) * 40;
        UdifChunk c;
        c.type = be32(e);
        if (c.type == kComment || c.type == kTerminator)
            continue;
        const uint64_t s = be64(e + 8);
        c.sectors = be64(e + 16);
        c.length = be64(e + 32);
        const uint64_t off = be64(e + 24);
        if (c.sectors == 0)
            continue;
        if (s > (1ull << 48) || c.sectors > (1ull << 40) || start + s > (1ull << 48))
            return corrupt("UDIF", "block table entry sector out of bounds");
        c.sector = start + s;
        if (dataForkOffset > ~0ull - base || dataForkOffset + base > ~0ull - off)
            return corrupt("UDIF", "block table entry offset out of bounds");
        c.offset = dataForkOffset + base + off;
        if (typeBit(c.type) == 128)
            return Status::error(Err::Unsupported, "UDIF: unknown chunk type 0x" + [&] {
                char b[16];
                std::snprintf(b, sizeof b, "%08X", c.type);
                return std::string(b);
            }());
        if (c.type != kZeroFill && c.type != kIgnore && c.type != kRaw &&
            c.sectors * kSector > kMaxChunkBytes)
            return corrupt("UDIF", "compressed chunk of " + std::to_string(c.sectors) +
                                       " sectors (limit " + std::to_string(kMaxChunkBytes / kSector) + ")");
        out.push_back(c);
    }
    return Status::success();
}

// Old images: the block tables are 'blkx' resources in a classic resource fork.
Status parseResourceFork(BlockDevice &dev, uint64_t off, uint64_t len, uint64_t dataForkOffset,
                         UdifInfo &info)
{
    if (len < 16 || len > kMaxPlistBytes || off > dev.size() || len > dev.size() - off)
        return corrupt("UDIF", "resource fork out of bounds");
    std::vector<uint8_t> r(static_cast<size_t>(len));
    if (!readAll(dev, off, r.data(), r.size()))
        return Status::error(Err::Io, "UDIF: resource fork unreadable", dev.lastError());
    const uint32_t dataOff = be32(&r[0]), mapOff = be32(&r[4]);
    if (mapOff > len || len - mapOff < 28 || dataOff > len)
        return corrupt("UDIF", "resource map out of bounds");
    const uint8_t *map = &r[mapOff];
    const size_t mapLen = size_t(len - mapOff);
    const uint16_t typeListOff = be16(map + 24), nameListOff = be16(map + 26);
    if (size_t(typeListOff) + 2 > mapLen)
        return corrupt("UDIF", "resource type list out of bounds");
    const uint8_t *tl = map + typeListOff;
    const unsigned types = unsigned(be16(tl)) + 1;
    for (unsigned t = 0; t < types && t < 0x10000; ++t) {
        if (size_t(typeListOff) + 2 + size_t(t + 1) * 8 > mapLen)
            return corrupt("UDIF", "resource type entry out of bounds");
        const uint8_t *te = tl + 2 + t * 8;
        if (std::memcmp(te, "blkx", 4) != 0)
            continue;
        const unsigned refs = unsigned(be16(te + 4)) + 1;
        const uint16_t refOff = be16(te + 6);
        for (unsigned k = 0; k < refs; ++k) {
            const size_t ro = size_t(typeListOff) + refOff + size_t(k) * 12;
            if (ro + 12 > mapLen)
                return corrupt("UDIF", "resource reference out of bounds");
            const uint8_t *re = map + ro;
            const uint32_t rdo = (uint32_t(re[5]) << 16) | (uint32_t(re[6]) << 8) | re[7];
            const uint64_t at = uint64_t(dataOff) + rdo;
            if (at + 4 > len)
                return corrupt("UDIF", "resource data out of bounds");
            const uint32_t sz = be32(&r[size_t(at)]);
            if (sz > len - at - 4)
                return corrupt("UDIF", "resource data size out of bounds");
            Status st = parseMish(&r[size_t(at) + 4], sz, dataForkOffset, info.chunks);
            if (!st)
                return st;
            std::string name;
            const uint16_t no = be16(re + 2);
            if (no != 0xFFFF && size_t(nameListOff) + no < mapLen) {
                const size_t nl = map[nameListOff + no];
                if (size_t(nameListOff) + no + 1 + nl <= mapLen)
                    name.assign(reinterpret_cast<const char *>(map + nameListOff + no + 1), nl);
            }
            info.partitions.push_back(name);
        }
    }
    info.fromResourceFork = true;
    return Status::success();
}

} // namespace

// ---------------------------------------------------------------------------------------------
// SubrangeDevice

SubrangeDevice::SubrangeDevice(std::unique_ptr<BlockDevice> inner, uint64_t offset,
                               uint64_t length, bool readOnly)
    : m_inner(std::move(inner)), m_offset(offset), m_length(length),
      m_readOnly(readOnly || m_inner->readOnly())
{
}

bool SubrangeDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (offset > m_length || len > m_length - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    if (!m_inner->readAt(m_offset + offset, buf, len)) {
        m_lastError = m_inner->lastError();
        return false;
    }
    return true;
}

bool SubrangeDevice::writeAt(uint64_t offset, const void *buf, size_t len)
{
    if (m_readOnly) {
        m_lastError = ERROR_WRITE_PROTECT;
        return false;
    }
    if (offset > m_length || len > m_length - offset) {
        m_lastError = ERROR_HANDLE_EOF;
        return false;
    }
    if (!m_inner->writeAt(m_offset + offset, buf, len)) {
        m_lastError = m_inner->lastError();
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// ImageDeviceBase

std::string ImageDeviceBase::lastProblem() const
{
    std::lock_guard<std::mutex> g(m_lock);
    return m_problem;
}

bool ImageDeviceBase::failCorrupt(const std::string &why)
{
    {
        std::lock_guard<std::mutex> g(m_lock);
        m_problem = why;
    }
    return fail(ERROR_CRC); // "data error (cyclic redundancy check)": the closest Win32 code
}

bool ImageDeviceBase::cacheGet(uint64_t key, std::shared_ptr<std::vector<uint8_t>> &out)
{
    std::lock_guard<std::mutex> g(m_lock);
    auto it = m_index.find(key);
    if (it == m_index.end())
        return false;
    m_lru.splice(m_lru.begin(), m_lru, it->second);
    out = it->second->second;
    return true;
}

void ImageDeviceBase::cachePut(uint64_t key, std::shared_ptr<std::vector<uint8_t>> v)
{
    std::lock_guard<std::mutex> g(m_lock);
    auto it = m_index.find(key);
    if (it != m_index.end()) {
        m_lru.erase(it->second);
        m_index.erase(it);
    }
    m_lru.emplace_front(key, std::move(v));
    m_index[key] = m_lru.begin();
    while (m_lru.size() > m_cacheMax) {
        m_index.erase(m_lru.back().first);
        m_lru.pop_back();
    }
}

// ---------------------------------------------------------------------------------------------
// UDIF

bool UdifInfo::identityRaw() const
{
    if (chunks.empty() || dataForkOffset != 0)
        return false;
    uint64_t next = 0;
    for (const UdifChunk &c : chunks) {
        if (c.type != kRaw || c.sector != next || c.offset != c.sector * kSector ||
            c.length < c.sectors * kSector)
            return false;
        next = c.sector + c.sectors;
    }
    return next == sectorCount;
}

std::string UdifInfo::formatName() const
{
    std::string codecs;
    auto add = [&](uint32_t bit, const char *n) {
        if (typesSeen & bit)
            codecs += std::string(codecs.empty() ? "" : "+") + n;
    };
    add(4, "zlib");
    add(8, "bzip2");
    add(16, "LZFSE");
    add(32, "ADC");
    add(64, "LZMA");
    std::string kind;
    if (typesSeen & 64) kind = "ULMO";
    else if (typesSeen & 16) kind = "ULFO";
    else if (typesSeen & 8) kind = "UDBZ";
    else if (typesSeen & 4) kind = "UDZO";
    else if (typesSeen & 32) kind = "UDCO";
    else kind = identityRaw() ? "UDRW" : "UDRO";
    return kind + " (" + (codecs.empty() ? std::string("uncompressed") : codecs) + ")";
}

bool hasKolyTrailer(BlockDevice &dev)
{
    if (dev.size() < 1024)
        return false;
    uint8_t b[512];
    return dev.readAt(dev.size() - 512, b, 512) && std::memcmp(b, "koly", 4) == 0;
}

Status readUdif(BlockDevice &dev, UdifInfo &info)
{
    info = UdifInfo();
    const uint64_t fsz = dev.size();
    if (fsz < 1024)
        return Status::error(Err::NotFound, "no UDIF trailer");
    uint8_t k[512];
    if (!dev.readAt(fsz - 512, k, 512))
        return Status::error(Err::Io, "UDIF: trailer unreadable", dev.lastError());
    if (std::memcmp(k, "koly", 4) != 0)
        return Status::error(Err::NotFound, "no UDIF trailer");
    if (be32(k + 4) != 4 || be32(k + 8) != 512)
        return Status::error(Err::Unsupported, "UDIF: trailer version " + std::to_string(be32(k + 4)));
    info.dataForkOffset = be64(k + 24);
    info.dataForkLength = be64(k + 32);
    const uint64_t rsrcOff = be64(k + 40), rsrcLen = be64(k + 48);
    const uint64_t xmlOff = be64(k + 216), xmlLen = be64(k + 224);
    info.sectorCount = be64(k + 492);
    const uint32_t segments = be32(k + 60);
    if (segments > 1)
        return Status::error(Err::Unsupported,
                             "UDIF: segmented image (" + std::to_string(segments) +
                                 " .dmgpart files) - join it on a Mac: hdiutil convert");
    if (info.dataForkOffset > fsz || info.dataForkLength > fsz - info.dataForkOffset)
        return corrupt("UDIF", "data fork out of the file");

    if (xmlLen > 0) {
        if (xmlLen > kMaxPlistBytes || xmlOff > fsz || xmlLen > fsz - xmlOff)
            return corrupt("UDIF", "XML plist out of the file");
        std::vector<char> x(static_cast<size_t>(xmlLen));
        if (!dev.readAt(xmlOff, x.data(), x.size()))
            return Status::error(Err::Io, "UDIF: XML plist unreadable", dev.lastError());
        std::shared_ptr<PlistNode> root;
        Status st = parsePlist(x.data(), x.size(), root);
        if (!st)
            return corrupt("UDIF", st.msg);
        const PlistNode *rf = root->get("resource-fork");
        const PlistNode *blkx = rf ? rf->get("blkx") : nullptr;
        if (!blkx || blkx->type != PlistNode::Array)
            return corrupt("UDIF", "XML plist without resource-fork/blkx");
        for (const auto &e : blkx->array) {
            const PlistNode *data = e->get("Data");
            if (!data || data->type != PlistNode::Data)
                return corrupt("UDIF", "blkx entry without Data");
            st = parseMish(data->data.data(), data->data.size(), info.dataForkOffset, info.chunks);
            if (!st)
                return st;
            std::string name = plistString(e.get(), "CFName");
            if (name.empty())
                name = plistString(e.get(), "Name");
            info.partitions.push_back(name);
        }
    } else if (rsrcLen > 0) {
        if (rsrcOff > fsz || rsrcLen > fsz - rsrcOff)
            return corrupt("UDIF", "resource fork out of the file");
        Status st = parseResourceFork(dev, rsrcOff, rsrcLen, info.dataForkOffset, info);
        if (!st)
            return st;
    } else {
        // Stub (UDxx): the data fork is the disk.
        UdifChunk c;
        c.type = kRaw;
        c.sector = 0;
        c.sectors = info.dataForkLength / kSector;
        c.offset = info.dataForkOffset;
        c.length = c.sectors * kSector;
        if (c.sectors)
            info.chunks.push_back(c);
        if (!info.sectorCount)
            info.sectorCount = c.sectors;
    }

    std::sort(info.chunks.begin(), info.chunks.end(),
              [](const UdifChunk &a, const UdifChunk &b) { return a.sector < b.sector; });
    uint64_t end = 0;
    for (size_t i = 0; i < info.chunks.size(); ++i) {
        const UdifChunk &c = info.chunks[i];
        if (i && c.sector < info.chunks[i - 1].sector + info.chunks[i - 1].sectors)
            return corrupt("UDIF", "overlapping block table entries at sector " + std::to_string(c.sector));
        if (c.type != kZeroFill && c.type != kIgnore) {
            if (c.offset > fsz || c.length > fsz - c.offset)
                return corrupt("UDIF", "chunk data at sector " + std::to_string(c.sector) +
                                           " lies outside the file (truncated image?)");
        }
        info.typesSeen |= typeBit(c.type);
        end = std::max(end, c.sector + c.sectors);
    }
    if (!info.sectorCount)
        info.sectorCount = end;
    if (info.sectorCount < end)
        info.sectorCount = end;
    if (info.typesSeen & 64)
        return Status::error(Err::Unsupported,
                             "UDIF: LZMA-compressed image (ULMO) is not supported yet - convert it "
                             "on a Mac: hdiutil convert in.dmg -format UDZO -o out.dmg");
    return Status::success();
}

UdifDevice::UdifDevice(std::unique_ptr<BlockDevice> file, UdifInfo info)
    : m_file(std::move(file)), m_info(std::move(info)), m_size(m_info.sectorCount * kSector)
{
    m_cacheMax = 32; // UDZO chunks are 1 MiB (2048 sectors): 32 MiB worst case
}

bool UdifDevice::readChunk(size_t idx, uint64_t from, uint8_t *out, size_t n)
{
    const UdifChunk &c = m_info.chunks[idx];
    switch (c.type) {
    case kZeroFill:
    case kIgnore:
        std::memset(out, 0, n);
        return true;
    case kRaw: {
        // A raw chunk shorter than its sectors (seen in damaged images): zeros past its data.
        size_t have = from < c.length ? size_t(std::min<uint64_t>(n, c.length - from)) : 0;
        if (have && !m_file->readAt(c.offset + from, out, have))
            return fail(m_file->lastError());
        std::memset(out + have, 0, n - have);
        return true;
    }
    default:
        break;
    }
    std::shared_ptr<std::vector<uint8_t>> dec;
    if (!cacheGet(idx, dec)) {
        if (c.length > kMaxChunkBytes * 2)
            return failCorrupt("UDIF chunk too large");
        std::vector<uint8_t> src(size_t(c.length));
        if (!m_file->readAt(c.offset, src.data(), src.size()))
            return fail(m_file->lastError());
        auto v = std::make_shared<std::vector<uint8_t>>(size_t(c.sectors * kSector));
        const Codec codec = c.type == kZlib ? Codec::Zlib
                          : c.type == kBzip2 ? Codec::Bzip2
                          : c.type == kLzfse ? Codec::Lzfse
                                             : Codec::Adc;
        Status st = decompress(codec, src.data(), src.size(), v->data(), v->size());
        if (!st)
            return failCorrupt("UDIF chunk at sector " + std::to_string(c.sector) + ": " + st.msg);
        cachePut(idx, v);
        dec = v;
    }
    std::memcpy(out, dec->data() + from, n);
    return true;
}

bool UdifDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (offset > m_size || len > m_size - offset)
        return fail(ERROR_HANDLE_EOF);
    uint8_t *out = static_cast<uint8_t *>(buf);
    const auto &ch = m_info.chunks;
    while (len > 0) {
        const uint64_t sector = offset / kSector;
        // last chunk starting at or before `sector`
        auto it = std::upper_bound(ch.begin(), ch.end(), sector,
                                   [](uint64_t s, const UdifChunk &c) { return s < c.sector; });
        size_t n;
        if (it != ch.begin() && sector < (it - 1)->sector + (it - 1)->sectors) {
            const size_t idx = size_t(it - 1 - ch.begin());
            const UdifChunk &c = ch[idx];
            const uint64_t cStart = c.sector * kSector, cEnd = (c.sector + c.sectors) * kSector;
            n = size_t(std::min<uint64_t>(len, cEnd - offset));
            if (!readChunk(idx, offset - cStart, out, n))
                return false;
        } else {
            // gap in the block table: zeros up to the next chunk
            const uint64_t next = it == ch.end() ? m_size : it->sector * kSector;
            n = size_t(std::min<uint64_t>(len, next - offset));
            std::memset(out, 0, n);
        }
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Sparse image

bool hasSparseImageHeader(BlockDevice &dev)
{
    uint8_t b[4];
    return dev.size() >= 4096 && dev.readAt(0, b, 4) && std::memcmp(b, "sprs", 4) == 0;
}

Status readSparseImage(BlockDevice &dev, SparseImageInfo &info)
{
    info = SparseImageInfo();
    if (dev.size() < 4096)
        return Status::error(Err::NotFound, "no sparse image header");
    uint8_t h[4096];
    if (!dev.readAt(0, h, sizeof h))
        return Status::error(Err::Io, "sparse image: header unreadable", dev.lastError());
    if (std::memcmp(h, "sprs", 4) != 0)
        return Status::error(Err::NotFound, "no sparse image header");
    info.sectorsPerBand = be32(h + 8);
    info.sectors = be32(h + 16);
    // Bytes 28..35 hold the media size in sectors again, 64-bit (seen on a real image from
    // hdiutil, dfvfs test data): it wins when set (> 2 TiB images).
    if (const uint64_t s64 = be64(h + 28))
        info.sectors = s64;
    if (info.sectorsPerBand == 0 || info.sectorsPerBand > (1u << 24))
        return corrupt("sparse image", "sectors per band = " + std::to_string(info.sectorsPerBand));
    const uint64_t bands = (info.sectors + info.sectorsPerBand - 1) / info.sectorsPerBand;
    const size_t slots = (4096 - 64) / 4;
    if (info.sectors > (1ull << 44))
        return corrupt("sparse image", "media size " + std::to_string(info.sectors) + " sectors");
    if (bands > slots)
        return Status::error(Err::Unsupported,
                             "sparse image with more than " + std::to_string(slots) +
                                 " bands (an extended band table): this layout is not known yet - "
                                 "please send a sample, or convert on a Mac: hdiutil convert -format UDRW");
    const uint64_t bandBytes = uint64_t(info.sectorsPerBand) * kSector;
    std::vector<bool> seen(size_t(bands) + 1, false);
    info.bandOfIndex.assign(slots, 0);
    for (size_t i = 0; i < slots; ++i) {
        const uint32_t b = be32(h + 64 + i * 4);
        if (!b)
            continue;
        if (b > bands)
            return corrupt("sparse image", "band number " + std::to_string(b) + " past the media size");
        if (seen[b])
            return corrupt("sparse image", "band " + std::to_string(b) + " stored twice");
        seen[b] = true;
        if (4096 + (i + 1) * bandBytes > dev.size() + bandBytes)
            return corrupt("sparse image", "band data past the end of the file (truncated?)");
        info.bandOfIndex[i] = b;
        ++info.bandsUsed;
    }
    return Status::success();
}

SparseImageDevice::SparseImageDevice(std::unique_ptr<BlockDevice> file, SparseImageInfo info)
    : m_file(std::move(file)), m_info(std::move(info)),
      m_bandBytes(uint64_t(m_info.sectorsPerBand) * kSector)
{
    const uint64_t bands = (m_info.sectors + m_info.sectorsPerBand - 1) / m_info.sectorsPerBand;
    m_fileIndexOfBand.assign(size_t(bands), -1);
    for (size_t i = 0; i < m_info.bandOfIndex.size(); ++i)
        if (m_info.bandOfIndex[i])
            m_fileIndexOfBand[m_info.bandOfIndex[i] - 1] = int64_t(i);
}

bool SparseImageDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (offset > size() || len > size() - offset)
        return fail(ERROR_HANDLE_EOF);
    uint8_t *out = static_cast<uint8_t *>(buf);
    while (len > 0) {
        const uint64_t band = offset / m_bandBytes, in = offset % m_bandBytes;
        const size_t n = size_t(std::min<uint64_t>(len, m_bandBytes - in));
        const int64_t fi = band < m_fileIndexOfBand.size() ? m_fileIndexOfBand[size_t(band)] : -1;
        if (fi < 0) {
            std::memset(out, 0, n);
        } else {
            const uint64_t at = 4096 + uint64_t(fi) * m_bandBytes + in;
            // the last stored band may be cut short: zeros past the end of the file
            const uint64_t fsz = m_file->size();
            const size_t have = at < fsz ? size_t(std::min<uint64_t>(n, fsz - at)) : 0;
            if (have && !m_file->readAt(at, out, have))
                return fail(m_file->lastError());
            std::memset(out + have, 0, n - have);
        }
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

// ---------------------------------------------------------------------------------------------
// Sparse bundle

Status readSparseBundle(const std::wstring &dir, SparseBundleInfo &info)
{
    info = SparseBundleInfo();
    const DWORD attr = GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY))
        return Status::error(Err::NotFound, "not a directory");
    std::wstring base = dir;
    while (!base.empty() && (base.back() == L'\\' || base.back() == L'/'))
        base.pop_back();
    std::unique_ptr<BlockDevice> f;
    for (const wchar_t *name : {L"\\Info.plist", L"\\Info.bckup"}) {
        uint32_t e = 0;
        f = openImageFile(base + name, false, &e);
        if (f)
            break;
    }
    if (!f)
        return Status::error(Err::NotFound, "no Info.plist: not a sparse bundle");
    if (f->size() > (1u << 20))
        return corrupt("sparse bundle", "Info.plist too large");
    std::vector<char> x(static_cast<size_t>(f->size()));
    if (!x.empty() && !f->readAt(0, x.data(), x.size()))
        return Status::error(Err::Io, "sparse bundle: Info.plist unreadable", f->lastError());
    std::shared_ptr<PlistNode> root;
    Status st = parsePlist(x.data(), x.size(), root);
    if (!st)
        return corrupt("sparse bundle", st.msg);
    if (plistString(root.get(), "diskimage-bundle-type") != "com.apple.diskimage.sparsebundle")
        return Status::error(Err::NotFound, "Info.plist is not of a sparse bundle");
    const PlistNode *bs = root->get("band-size"), *sz = root->get("size");
    if (!bs || !bs->asUInt(info.bandSize) || !sz || !sz->asUInt(info.size))
        return corrupt("sparse bundle", "Info.plist without band-size / size");
    if (info.bandSize < 4096 || info.bandSize > (1ull << 34) || info.size > (1ull << 52))
        return corrupt("sparse bundle", "band-size / size out of bounds");
    uint32_t e = 0;
    auto token = openImageFile(base + L"\\token", false, &e);
    info.tokenEncrypted = token && hasEncryptedImageSignature(*token);
    return Status::success();
}

bool hasEncryptedImageSignature(BlockDevice &dev)
{
    const uint64_t n = dev.size();
    char sig[8];
    if (n >= 8 && dev.readAt(0, sig, 8) && std::memcmp(sig, "encrcdsa", 8) == 0)
        return true;
    return n >= 1276 && dev.readAt(n - 8, sig, 8) && std::memcmp(sig, "cdsaencr", 8) == 0;
}

SparseBundleDevice::SparseBundleDevice(std::wstring dir, SparseBundleInfo info)
    : m_dir(std::move(dir)), m_info(info)
{
    while (!m_dir.empty() && (m_dir.back() == L'\\' || m_dir.back() == L'/'))
        m_dir.pop_back();
}

BlockDevice *SparseBundleDevice::band(uint64_t idx, bool &missing)
{
    // caller holds m_bandLock
    missing = false;
    auto it = m_bands.find(idx);
    if (it != m_bands.end()) {
        m_bandLru.remove(idx);
        m_bandLru.push_front(idx);
        return it->second.get();
    }
    wchar_t name[32];
    swprintf(name, 32, L"\\bands\\%llx", (unsigned long long)idx);
    uint32_t e = 0;
    auto f = openImageFile(m_dir + name, false, &e);
    if (!f) {
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
            missing = true;
            return nullptr;
        }
        fail(e);
        return nullptr;
    }
    BlockDevice *p = f.get();
    m_bands[idx] = std::move(f);
    m_bandLru.push_front(idx);
    while (m_bandLru.size() > 64) {
        m_bands.erase(m_bandLru.back());
        m_bandLru.pop_back();
    }
    return p;
}

bool SparseBundleDevice::readAt(uint64_t offset, void *buf, size_t len)
{
    if (offset > m_info.size || len > m_info.size - offset)
        return fail(ERROR_HANDLE_EOF);
    uint8_t *out = static_cast<uint8_t *>(buf);
    std::lock_guard<std::mutex> g(m_bandLock); // band files are opened/closed under it
    while (len > 0) {
        const uint64_t idx = offset / m_info.bandSize, in = offset % m_info.bandSize;
        const size_t n = size_t(std::min<uint64_t>(len, m_info.bandSize - in));
        bool missing = false;
        BlockDevice *b = band(idx, missing);
        if (!b && !missing)
            return false;
        // missing band / short band file: zeros (the band was never written)
        const uint64_t bsz = b ? b->size() : 0;
        const size_t have = in < bsz ? size_t(std::min<uint64_t>(n, bsz - in)) : 0;
        if (have && !b->readAt(in, out, have))
            return fail(b->lastError());
        std::memset(out + have, 0, n - have);
        out += n;
        offset += n;
        len -= n;
    }
    return true;
}

} // namespace hfs
