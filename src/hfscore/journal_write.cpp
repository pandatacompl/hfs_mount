#include "journal_write.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "endian.h"

namespace hfs {

namespace {

std::string fmt(const char *f, unsigned long long a, unsigned long long b = 0)
{
    char m[192];
    std::snprintf(m, sizeof m, f, a, b);
    return m;
}

struct Order
{
    bool big;
    void w16(uint8_t *p, uint16_t v) const { big ? putBe16(p, v) : putLe16(p, v); }
    void w32(uint8_t *p, uint32_t v) const { big ? putBe32(p, v) : putLe32(p, v); }
    void w64(uint8_t *p, uint64_t v) const { big ? putBe64(p, v) : putLe64(p, v); }
};

uint32_t floorPow2(uint64_t v)
{
    uint32_t p = 1;
    while (uint64_t(p) * 2 <= v && p < (1u << 30))
        p *= 2;
    return p;
}

} // namespace

Status JournalWriter::open(BlockDevice &dev, uint64_t volOffset, std::unique_ptr<JournalWriter> &out)
{
    if (dev.readOnly())
        return Status::error(Err::Denied, "device is open read-only");
    uint8_t vb[512];
    if (!dev.readAt(volOffset + 1024, vb, sizeof vb))
        return Status::error(Err::Io, "cannot read volume header", dev.lastError());
    VolumeHeader vh;
    vh.parse(vb);
    if (!vh.blockSize || !vh.totalBlocks)
        return Status::error(Err::Corrupt, "bad volume header");
    std::unique_ptr<JournalWriter> j(new JournalWriter(dev, volOffset));
    bool reserveSeq = false;
    j->m_volumeBytes = uint64_t(vh.totalBlocks) * vh.blockSize;
    Status st = readJournalInfo(dev, volOffset, vh, j->m_info);
    if (!st)
        return st;
    if (j->m_info.external())
        return Status::error(Err::Unsupported, "journal on another device is not supported");
    if (j->m_info.needInit() || !j->m_info.haveHeader) {
        if (!(st = j->initialize(vh)))
            return st;
    } else {
        const JournalHeader &h = j->m_info.hdr;
        if (h.start != h.end)
            return Status::error(Err::Denied, "journal is not empty (replay it first)");
        j->m_hdr = h;
        j->m_hdrBuf.assign(h.jhdrSize, 0);
        if (!dev.readAt(volOffset + j->m_info.offset, j->m_hdrBuf.data(), h.jhdrSize))
            return Status::error(Err::Io, "cannot read journal header", dev.lastError());
        // Block lists of an earlier, interrupted commit may still sit behind `end` with the
        // sequence number the header holds: never write lists with it again. Persisted, so
        // that a cut before our first commit completes cannot bring the number back.
        j->m_hdr.sequence = h.sequence + 1 ? h.sequence + 1 : 1;
        reserveSeq = true;
    }
    const uint64_t jEnd = j->m_info.offset + j->m_hdr.size;
    if (jEnd > j->m_volumeBytes)
        return Status::error(Err::Corrupt, "journal beyond the volume end");
    if (j->m_hdr.blhdrSize / 16 - 1 > 0xFFFF)
        return Status::error(Err::Unsupported, fmt("journal blhdr_size %llu", j->m_hdr.blhdrSize));
    j->m_seqPending = reserveSeq;
    out = std::move(j);
    return Status::success();
}

Status JournalWriter::reserveSequence()
{
    if (!m_seqPending)
        return Status::success();
    Status st = writeHeader();
    if (!st)
        return st;
    if (!m_dev.flush())
        return Status::error(Err::Io, "flush failed", m_dev.lastError());
    m_seqPending = false;
    return Status::success();
}

Status JournalWriter::initialize(const VolumeHeader &vh)
{
    // xnu journal_create(): jhdr_size = device block size, start = end = jhdr_size.
    uint32_t jhdr = std::max<uint32_t>(512, m_dev.sectorSize());
    if (jhdr > 65536 || (jhdr & (jhdr - 1)))
        return Status::error(Err::Unsupported, fmt("device sector size %llu", jhdr));
    const uint64_t size = m_info.size / jhdr * jhdr;
    if (size < 64ull * jhdr)
        return Status::error(Err::Unsupported, fmt("journal of %llu bytes is too small", m_info.size));
    // Block list header: xnu sizes it from the transaction buffer (blhdr = tbuffer / jhdr *
    // sizeof(block_info)); our transaction buffer: a quarter of the journal, at most 1 MiB.
    const uint64_t tbuffer = std::min<uint64_t>(1u << 20, size / 4);
    uint32_t blhdr = floorPow2(tbuffer / jhdr * 16);
    blhdr = std::max<uint32_t>({blhdr, jhdr, 4096});
    while (blhdr > 4096 && (blhdr / 16 - 1 > size / jhdr || blhdr >= size / 8))
        blhdr /= 2;

    m_hdr = JournalHeader();
    m_hdr.bigEndian = false;
    m_hdr.start = m_hdr.end = jhdr;
    m_hdr.size = size;
    m_hdr.blhdrSize = blhdr;
    m_hdr.jhdrSize = jhdr;
    m_hdr.sequence = 1;
    m_hdrBuf.assign(jhdr, 0);
    Status st = writeHeader();
    if (!st)
        return st;
    if (!m_dev.flush())
        return Status::error(Err::Io, "flush failed", m_dev.lastError());
    // Journal info block: in the file system, initialized.
    uint8_t jib[512];
    const uint64_t at = m_volOffset + uint64_t(vh.journalInfoBlock) * vh.blockSize;
    if (!m_dev.readAt(at, jib, sizeof jib))
        return Status::error(Err::Io, "cannot read journal info block", m_dev.lastError());
    putBe32(jib, (be32(jib) & ~uint32_t(kJIJournalNeedInit)) | kJIJournalInFS);
    if (!m_dev.writeAt(at, jib, sizeof jib) || !m_dev.flush())
        return Status::error(Err::Io, "journal info block write failed", m_dev.lastError());
    m_info.flags = (m_info.flags & ~uint32_t(kJIJournalNeedInit)) | kJIJournalInFS;
    m_info.haveHeader = true;
    m_info.hdr = m_hdr;
    m_stats.initialized = true;
    return Status::success();
}

Status JournalWriter::writeHeader()
{
    const Order o{m_hdr.bigEndian};
    uint8_t *h = m_hdrBuf.data();
    o.w32(h, kJournalHeaderMagic);
    o.w32(h + 4, kJournalEndianMagic);
    o.w64(h + 8, m_hdr.start);
    o.w64(h + 16, m_hdr.end);
    o.w64(h + 24, m_hdr.size);
    o.w32(h + 32, m_hdr.blhdrSize);
    std::memset(h + 36, 0, 4);
    o.w32(h + 40, m_hdr.jhdrSize);
    o.w32(h + 44, m_hdr.sequence);
    m_hdr.checksum = journalChecksum(h, kJournalHeaderCksumSize);
    o.w32(h + 36, m_hdr.checksum);
    m_hdr.checksumOk = true;
    if (!m_dev.writeAt(m_volOffset + m_info.offset, h, m_hdrBuf.size()))
        return Status::error(Err::Io, "journal header write failed", m_dev.lastError());
    return Status::success();
}

uint64_t JournalWriter::advance(uint64_t pos, uint64_t n) const
{
    pos += n;
    while (pos >= m_hdr.size)
        pos = pos - m_hdr.size + m_hdr.jhdrSize;
    return pos;
}

bool JournalWriter::jwrite(uint64_t pos, const uint8_t *p, size_t n)
{
    const uint64_t base = m_volOffset + m_info.offset;
    while (n) {
        if (pos >= m_hdr.size) {
            pos = pos - m_hdr.size + m_hdr.jhdrSize;
            ++m_stats.wraps;
        }
        const size_t k = size_t(std::min<uint64_t>(n, m_hdr.size - pos));
        if (!m_dev.writeAt(base + pos, p, k))
            return false;
        m_stats.bytes += k;
        p += k;
        pos += k;
        n -= k;
    }
    return true;
}

uint32_t JournalWriter::listCapacity() const
{
    // max_blocks = blhdr_size / 16 - 1 slots after the 16-byte header; binfo[0] is one of them
    return m_hdr.blhdrSize / 16 - 2;
}

uint64_t JournalWriter::listDataLimit() const
{
    // xnu: a block list carries at most one transaction buffer (blhdr / 16 * jhdr bytes).
    return std::max<uint64_t>(uint64_t(m_hdr.blhdrSize / 16) * m_hdr.jhdrSize, 64 * 1024);
}

uint64_t JournalWriter::maxTransaction() const
{
    // start == end means empty: a transaction must leave at least one unit free.
    return m_hdr.size - 2ull * m_hdr.jhdrSize;
}

uint64_t JournalWriter::transactionSize(const std::vector<JournalBlock> &blocks) const
{
    if (blocks.empty())
        return 0;
    uint64_t total = 0, inList = 0;
    uint32_t entries = 0;
    bool open = false;
    for (const JournalBlock &b : blocks) {
        if (!open || entries == listCapacity() || inList + b.data.size() > listDataLimit()) {
            total += m_hdr.blhdrSize;
            entries = 0;
            inList = 0;
            open = true;
        }
        ++entries;
        inList += b.data.size();
        total += b.data.size();
    }
    return total;
}

uint64_t JournalWriter::estimateSize(uint64_t bytes, uint64_t blocks) const
{
    if (!blocks)
        return 0;
    // Greedy packing opens a new list when either limit is hit. A list closed by the byte limit
    // holds more than limit - maxBlock bytes (the next block did not fit), not more than
    // limit; blocks are at most max(unit, 32 KiB) as VolumeWriter splits them.
    const uint64_t maxBlock = std::max<uint64_t>(m_hdr.jhdrSize, 32768);
    const uint64_t perList = listDataLimit() > maxBlock ? listDataLimit() - maxBlock : 1;
    const uint64_t lists = (blocks + listCapacity() - 1) / listCapacity() +
                           (bytes + perList - 1) / perList;
    return bytes + lists * m_hdr.blhdrSize;
}

Status JournalWriter::commit(const std::vector<JournalBlock> &blocks)
{
    if (blocks.empty())
        return Status::success();
    if (m_hdr.start != m_hdr.end)
        return Status::error(Err::Invalid, "journal: commit before the previous checkpoint");
    const uint64_t jLo = m_info.offset, jHi = m_info.offset + m_info.size;
    for (const JournalBlock &b : blocks) {
        const uint64_t n = b.data.size();
        if (!n || n % unit() || b.target % unit() || n > 0xFFFFFFFFull ||
            b.target + n > m_volumeBytes)
            return Status::error(Err::Invalid, fmt("journal block @%llu (%llu bytes) not valid",
                                                   b.target, n));
        if (b.target < jHi && b.target + n > jLo)
            return Status::error(Err::Invalid, fmt("journal block @%llu inside the journal", b.target));
        if (n > listDataLimit())
            return Status::error(Err::Invalid, fmt("journal block of %llu bytes too large", n));
    }
    const uint64_t need = transactionSize(blocks);
    if (need > maxTransaction())
        return Status::error(Err::NoSpace, fmt("transaction of %llu bytes does not fit the journal "
                                               "(%llu bytes)", need, m_hdr.size));

    // 1. file data before the metadata that references it
    if (!m_dev.flush())
        return Status::error(Err::Io, "flush failed", m_dev.lastError());

    // 2. block lists
    const Order o{m_hdr.bigEndian};
    const uint32_t seq = m_hdr.sequence ? m_hdr.sequence : 1;
    // Lists carrying `seq` may reach the disk even if this commit fails further on: the next
    // commit must not reuse the number (it stays advanced when the header write fails).
    m_hdr.sequence = seq + 1 ? seq + 1 : 1;
    uint64_t pos = m_hdr.end;
    std::vector<uint8_t> hdr(m_hdr.blhdrSize);
    size_t i = 0;
    bool first = true;
    while (i < blocks.size()) {
        // this list: as many blocks as fit
        size_t j = i;
        uint64_t data = 0;
        while (j < blocks.size() && j - i < listCapacity() &&
               data + blocks[j].data.size() <= listDataLimit()) {
            data += blocks[j].data.size();
            ++j;
        }
        std::fill(hdr.begin(), hdr.end(), 0);
        o.w16(&hdr[0], uint16_t(m_hdr.blhdrSize / 16 - 1)); // max_blocks, as xnu
        o.w16(&hdr[2], uint16_t(j - i + 1));
        o.w32(&hdr[4], uint32_t(m_hdr.blhdrSize + data));
        o.w32(&hdr[12], uint32_t(kBlhdrCheckChecksums) | (first ? uint32_t(kBlhdrFirstHeader) : 0u));
        o.w32(&hdr[16 + 12], seq); // binfo[0]: bnum 0, bsize 0, sequence number
        for (size_t k = i; k < j; ++k) {
            uint8_t *bi = &hdr[16 + 16 * (k - i + 1)];
            o.w64(bi, blocks[k].target / unit());
            o.w32(bi + 8, uint32_t(blocks[k].data.size()));
            o.w32(bi + 12, journalChecksum(blocks[k].data.data(), blocks[k].data.size()));
        }
        o.w32(&hdr[8], journalChecksum(hdr.data(), kBlhdrCksumSize));
        if (!jwrite(pos, hdr.data(), hdr.size()))
            return Status::error(Err::Io, "journal write failed", m_dev.lastError());
        uint64_t dp = advance(pos, m_hdr.blhdrSize);
        for (size_t k = i; k < j; ++k) {
            if (!jwrite(dp, blocks[k].data.data(), blocks[k].data.size()))
                return Status::error(Err::Io, "journal write failed", m_dev.lastError());
            dp = advance(dp, blocks[k].data.size());
        }
        pos = dp;
        ++m_stats.lists;
        m_stats.blocks += j - i;
        i = j;
        first = false;
    }
    if (!m_dev.flush())
        return Status::error(Err::Io, "flush failed", m_dev.lastError());

    // 3. commit point
    const JournalHeader saved = m_hdr;
    m_hdr.end = pos;
    Status st = writeHeader();
    if (!st || !m_dev.flush()) {
        m_hdr = saved;
        return st ? Status::error(Err::Io, "flush failed", m_dev.lastError()) : st;
    }
    m_hdrStale = true;
    ++m_stats.transactions;
    return Status::success();
}

Status JournalWriter::checkpoint(bool flush)
{
    if (m_hdr.start != m_hdr.end) {
        const uint64_t saved = m_hdr.start;
        m_hdr.start = m_hdr.end;
        Status st = writeHeader();
        if (!st) {
            m_hdr.start = saved;
            return st;
        }
    }
    m_hdrStale = false;
    if (flush && !m_dev.flush())
        return Status::error(Err::Io, "flush failed", m_dev.lastError());
    return Status::success();
}

} // namespace hfs
