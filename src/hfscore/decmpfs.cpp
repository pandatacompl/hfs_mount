#include "decmpfs.h"

#include <algorithm>
#include <cstring>
#include <list>
#include <mutex>
#include <string>

#include "codecs.h"
#include "endian.h"

namespace hfs {

namespace {

inline uint32_t le32(const uint8_t *p)
{
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
inline uint64_t le64(const uint8_t *p) { return uint64_t(le32(p)) | (uint64_t(le32(p + 4)) << 32); }
inline void putLe32(std::vector<uint8_t> &v, uint32_t x)
{
    for (int i = 0; i < 4; ++i)
        v.push_back(uint8_t(x >> (8 * i)));
}
inline void putBe32v(std::vector<uint8_t> &v, uint32_t x)
{
    for (int i = 3; i >= 0; --i)
        v.push_back(uint8_t(x >> (8 * i)));
}

// Inline payloads and single chunks are decoded fully into memory; refuse absurd sizes from
// damaged headers instead of trying to allocate them.
constexpr uint64_t kMaxInlineSize = 256ull << 20;
constexpr uint32_t kMaxChunkStored = 2 * kDecmpfsChunkSize + 1024;

Codec codecOf(uint32_t type)
{
    switch (type) {
    case 3: case 4: return Codec::Zlib;
    case 7: case 8: return Codec::Lzvn;
    default: return Codec::Lzfse;
    }
}

bool isRawChunk(uint32_t type, const uint8_t *p, size_t n)
{
    if (!n)
        return false;
    switch (codecOf(type)) {
    case Codec::Zlib: return (p[0] & 0x0F) == 0x0F;
    case Codec::Lzvn: return p[0] == 0x06;
    case Codec::Lzfse: return p[0] == 0xFF;
    default: break; // UDIF-only codecs never appear in decmpfs
    }
    return false;
}

uint8_t rawMarker(uint32_t type)
{
    switch (codecOf(type)) {
    case Codec::Zlib: return 0xFF;
    case Codec::Lzvn: return 0x06;
    case Codec::Lzfse: return 0xFF;
    default: break;
    }
    return 0xFF;
}

Status corrupt(const std::string &m) { return Status::error(Err::Corrupt, "decmpfs: " + m); }

struct Chunk
{
    uint64_t offset = 0; // in the resource fork
    uint32_t length = 0; // stored (compressed) length
};

class DecmpfsStream : public ByteStream
{
public:
    DecmpfsStream(uint32_t type, uint64_t size, std::vector<uint8_t> payload, StreamPtr rsrc,
                  std::vector<Chunk> chunks)
        : m_type(type), m_size(size), m_payload(std::move(payload)), m_rsrc(std::move(rsrc)),
          m_chunks(std::move(chunks))
    {
    }

    uint64_t size() const override { return m_size; }

    Status read(uint64_t offset, void *buf, size_t len, size_t *got) const override
    {
        *got = 0;
        if (offset >= m_size)
            return Status::success();
        len = size_t(std::min<uint64_t>(len, m_size - offset));
        const bool inlineData = !decmpfsUsesResourceFork(m_type);
        const uint64_t chunkSize = inlineData ? std::max<uint64_t>(m_size, 1) : kDecmpfsChunkSize;
        uint8_t *dst = static_cast<uint8_t *>(buf);
        size_t done = 0;
        while (done < len) {
            uint64_t pos = offset + done;
            uint64_t idx = pos / chunkSize;
            std::shared_ptr<const std::vector<uint8_t>> c;
            Status st = chunk(idx, c);
            if (!st)
                return st;
            size_t in = size_t(pos - idx * chunkSize);
            size_t n = std::min(len - done, c->size() - in);
            std::memcpy(dst + done, c->data() + in, n);
            done += n;
        }
        *got = done;
        return Status::success();
    }

private:
    Status chunk(uint64_t idx, std::shared_ptr<const std::vector<uint8_t>> &out) const
    {
        {
            std::lock_guard<std::mutex> g(m_lock);
            for (auto it = m_cache.begin(); it != m_cache.end(); ++it) {
                if (it->first == idx) {
                    out = it->second;
                    m_cache.splice(m_cache.begin(), m_cache, it);
                    return Status::success();
                }
            }
        }
        auto v = std::make_shared<std::vector<uint8_t>>();
        Status st = decode(idx, *v);
        if (!st)
            return st;
        out = v;
        std::lock_guard<std::mutex> g(m_lock);
        m_cache.emplace_front(idx, out);
        if (m_cache.size() > kCacheChunks)
            m_cache.pop_back();
        return Status::success();
    }

    Status decode(uint64_t idx, std::vector<uint8_t> &out) const
    {
        const bool inlineData = !decmpfsUsesResourceFork(m_type);
        uint64_t expect = inlineData ? m_size
                                     : std::min<uint64_t>(kDecmpfsChunkSize,
                                                          m_size - idx * kDecmpfsChunkSize);
        out.resize(size_t(expect));
        const uint8_t *src;
        size_t srcLen;
        std::vector<uint8_t> stored;
        if (inlineData) {
            src = m_payload.data();
            srcLen = m_payload.size();
        } else {
            if (idx >= m_chunks.size())
                return corrupt("chunk " + std::to_string(idx) + " missing from the chunk table");
            const Chunk &c = m_chunks[size_t(idx)];
            stored.resize(c.length);
            size_t got = 0;
            Status st = m_rsrc->read(c.offset, stored.data(), stored.size(), &got);
            if (!st)
                return st;
            if (got != stored.size())
                return corrupt("chunk " + std::to_string(idx) + " beyond the resource fork end");
            src = stored.data();
            srcLen = stored.size();
        }
        if (m_type == 1) { // uncompressed inline
            if (srcLen < expect)
                return corrupt("type 1 payload shorter than the file size");
            std::memcpy(out.data(), src, size_t(expect));
            return Status::success();
        }
        if (isRawChunk(m_type, src, srcLen)) {
            if (srcLen - 1 < expect)
                return corrupt("raw chunk " + std::to_string(idx) + " too short");
            std::memcpy(out.data(), src + 1, size_t(expect));
            return Status::success();
        }
        Status st = decompress(codecOf(m_type), src, srcLen, out.data(), out.size());
        if (!st)
            return Status::error(st.code, "decmpfs type " + std::to_string(m_type) + " chunk " +
                                              std::to_string(idx) + ": " + st.msg);
        return st;
    }

    static constexpr size_t kCacheChunks = 4;
    uint32_t m_type;
    uint64_t m_size;
    std::vector<uint8_t> m_payload; // inline types: bytes after the header
    StreamPtr m_rsrc;
    std::vector<Chunk> m_chunks;
    mutable std::mutex m_lock;
    mutable std::list<std::pair<uint64_t, std::shared_ptr<const std::vector<uint8_t>>>> m_cache;
};

Status readExact(const ByteStream &s, uint64_t off, void *buf, size_t len, const char *what)
{
    size_t got = 0;
    Status st = s.read(off, buf, len, &got);
    if (!st)
        return st;
    if (got != len)
        return corrupt(std::string(what) + " beyond the resource fork end");
    return Status::success();
}

// Chunk table of a resource-fork type -> chunks (offsets within the resource fork).
Status parseChunkTable(uint32_t type, uint64_t fileSize, const ByteStream &rsrc,
                       std::vector<Chunk> &chunks)
{
    const uint64_t need = (fileSize + kDecmpfsChunkSize - 1) / kDecmpfsChunkSize;
    if (need > (rsrc.size() / 2) + 1)
        return corrupt("resource fork too small for " + std::to_string(fileSize) + " bytes");
    chunks.clear();
    if (type == 4) {
        uint8_t h[16];
        Status st = readExact(rsrc, 0, h, 16, "resource header");
        if (!st)
            return st;
        uint64_t dataOff = be32(h), dataLen = be32(h + 8);
        if (dataOff < 16 || dataOff + dataLen > rsrc.size() || dataLen < 8)
            return corrupt("bad resource file header");
        uint8_t b[8];
        st = readExact(rsrc, dataOff, b, 8, "cmpf resource");
        if (!st)
            return st;
        uint64_t resLen = be32(b);
        uint32_t count = le32(b + 4);
        uint64_t base = dataOff + 4;
        if (resLen + 4 > dataLen || resLen < 4 + uint64_t(count) * 8)
            return corrupt("cmpf resource length");
        if (count < need)
            return corrupt("chunk table has " + std::to_string(count) + " entries, file needs " +
                           std::to_string(need));
        std::vector<uint8_t> t(size_t(count) * 8);
        st = readExact(rsrc, base + 4, t.data(), t.size(), "chunk table");
        if (!st)
            return st;
        for (uint32_t i = 0; i < count; ++i) {
            Chunk c;
            c.offset = base + le32(&t[i * 8]);
            c.length = le32(&t[i * 8 + 4]);
            if (c.offset + c.length > base + resLen || c.length > kMaxChunkStored)
                return corrupt("chunk " + std::to_string(i) + " outside the cmpf resource");
            chunks.push_back(c);
        }
        return Status::success();
    }
    // types 8 / 12: (count + 1) LE offsets, the first one = table size
    uint8_t b[4];
    Status st = readExact(rsrc, 0, b, 4, "chunk table");
    if (!st)
        return st;
    uint32_t tableBytes = le32(b);
    if (tableBytes < 8 || tableBytes % 4 || tableBytes > rsrc.size())
        return corrupt("bad chunk table size " + std::to_string(tableBytes));
    uint32_t count = tableBytes / 4 - 1;
    if (count < need)
        return corrupt("chunk table has " + std::to_string(count) + " entries, file needs " +
                       std::to_string(need));
    std::vector<uint8_t> t(tableBytes);
    st = readExact(rsrc, 0, t.data(), t.size(), "chunk table");
    if (!st)
        return st;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t a = le32(&t[i * 4]), e = le32(&t[i * 4 + 4]);
        if (e < a || e > rsrc.size() || e - a > kMaxChunkStored)
            return corrupt("chunk " + std::to_string(i) + " offsets [" + std::to_string(a) + ", " +
                           std::to_string(e) + ")");
        chunks.push_back(Chunk{a, e - a});
    }
    return Status::success();
}

} // namespace

bool DecmpfsHeader::parse(const uint8_t *p, size_t n)
{
    if (n < kDecmpfsHeaderSize || le32(p) != kDecmpfsMagic)
        return false;
    type = le32(p + 4);
    size = le64(p + 8);
    return true;
}

bool decmpfsTypeSupported(uint32_t t)
{
    return t == 1 || t == 3 || t == 4 || t == 7 || t == 8 || t == 11 || t == 12;
}

bool decmpfsUsesResourceFork(uint32_t t) { return t == 4 || t == 8 || t == 12; }

const char *decmpfsTypeName(uint32_t t)
{
    switch (t) {
    case 1: return "raw/xattr";
    case 3: return "zlib/xattr";
    case 4: return "zlib/rsrc";
    case 5: return "dataless";
    case 7: return "LZVN/xattr";
    case 8: return "LZVN/rsrc";
    case 9: return "type9";
    case 10: return "type10";
    case 11: return "LZFSE/xattr";
    case 12: return "LZFSE/rsrc";
    case 13: return "LZBITMAP/xattr";
    case 14: return "LZBITMAP/rsrc";
    }
    return "unknown";
}

Status openDecmpfs(std::vector<uint8_t> xattr, StreamPtr rsrc, StreamPtr &out)
{
    DecmpfsHeader h;
    if (!h.parse(xattr.data(), xattr.size()))
        return corrupt("com.apple.decmpfs: no 'cmpf' header");
    if (!decmpfsTypeSupported(h.type))
        return Status::error(Err::Unsupported, "decmpfs compression type " +
                                                   std::to_string(h.type) + " (" +
                                                   decmpfsTypeName(h.type) + ") not supported");
    std::vector<Chunk> chunks;
    std::vector<uint8_t> payload;
    if (decmpfsUsesResourceFork(h.type)) {
        if (!rsrc)
            return corrupt("compressed data in resource fork, but no resource fork");
        if (h.size) {
            Status st = parseChunkTable(h.type, h.size, *rsrc, chunks);
            if (!st)
                return st;
        }
    } else {
        if (h.size > kMaxInlineSize)
            return corrupt("inline data claims " + std::to_string(h.size) + " bytes");
        payload.assign(xattr.begin() + kDecmpfsHeaderSize, xattr.end());
    }
    out = std::make_shared<DecmpfsStream>(h.type, h.size, std::move(payload), std::move(rsrc),
                                          std::move(chunks));
    return Status::success();
}

bool makeDecmpfs(uint32_t type, const std::vector<uint8_t> &data, std::vector<uint8_t> &xattr,
                 std::vector<uint8_t> &rsrc)
{
    if (!decmpfsTypeSupported(type))
        return false;
    xattr.clear();
    rsrc.clear();
    putLe32(xattr, kDecmpfsMagic);
    putLe32(xattr, type);
    putLe32(xattr, uint32_t(data.size()));
    putLe32(xattr, uint32_t(uint64_t(data.size()) >> 32));

    auto pack = [&](const uint8_t *p, size_t n, std::vector<uint8_t> &o) -> bool {
        if (!compress(codecOf(type), p, n, o))
            return false;
        if (o.size() >= n + 1) { // did not shrink: store raw
            o.assign(1, rawMarker(type));
            o.insert(o.end(), p, p + n);
        }
        return true;
    };

    if (type == 1) {
        xattr.insert(xattr.end(), data.begin(), data.end());
        return true;
    }
    if (!decmpfsUsesResourceFork(type)) {
        std::vector<uint8_t> o;
        if (!pack(data.data(), data.size(), o))
            return false;
        xattr.insert(xattr.end(), o.begin(), o.end());
        return true;
    }

    std::vector<std::vector<uint8_t>> parts;
    for (size_t off = 0; off < data.size(); off += kDecmpfsChunkSize) {
        size_t n = std::min<size_t>(kDecmpfsChunkSize, data.size() - off);
        parts.emplace_back();
        if (!pack(data.data() + off, n, parts.back()))
            return false;
    }
    if (type == 4) {
        // resource data: uint32 BE length | count | (offset, size) table | chunks
        std::vector<uint8_t> res;
        putLe32(res, uint32_t(parts.size()));
        uint32_t off = uint32_t(4 + parts.size() * 8);
        for (auto &p : parts) {
            putLe32(res, off);
            putLe32(res, uint32_t(p.size()));
            off += uint32_t(p.size());
        }
        for (auto &p : parts)
            res.insert(res.end(), p.begin(), p.end());

        const uint32_t dataOff = 0x100;
        const uint32_t dataLen = uint32_t(4 + res.size());
        const uint32_t mapOff = dataOff + dataLen;
        const uint32_t mapLen = 50;
        std::vector<uint8_t> hdr;
        putBe32v(hdr, dataOff);
        putBe32v(hdr, mapOff);
        putBe32v(hdr, dataLen);
        putBe32v(hdr, mapLen);
        rsrc = hdr;
        rsrc.resize(dataOff, 0);
        putBe32v(rsrc, uint32_t(res.size()));
        rsrc.insert(rsrc.end(), res.begin(), res.end());
        // resource map: header copy, handle, file ref, attributes, type list @28, names @50,
        // one type 'cmpf' with one resource (id 1, no name, data offset 0)
        static const uint8_t tail[] = {0, 0, 0, 0, 0, 0, 0, 0, 0x00, 0x1C, 0x00, 0x32,
                                       0x00, 0x00, 'c', 'm', 'p', 'f', 0x00, 0x00, 0x00, 0x0A,
                                       0x00, 0x01, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0, 0};
        rsrc.insert(rsrc.end(), hdr.begin(), hdr.end());
        rsrc.insert(rsrc.end(), tail, tail + sizeof tail);
        return true;
    }
    uint32_t off = uint32_t((parts.size() + 1) * 4);
    for (auto &p : parts) {
        putLe32(rsrc, off);
        off += uint32_t(p.size());
    }
    putLe32(rsrc, off);
    for (auto &p : parts)
        rsrc.insert(rsrc.end(), p.begin(), p.end());
    return true;
}

} // namespace hfs
