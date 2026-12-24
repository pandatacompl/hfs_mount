#include "journal.h"

#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <map>
#include <windows.h>

#include "cow_device.h"
#include "crc32.h"
#include "volume.h"
#include "endian.h"
#include "hfs_probe.h"

namespace hfs {

namespace {

std::string fmt(const char *f, ...)
{
    char b[512];
    va_list ap;
    va_start(ap, f);
    std::vsnprintf(b, sizeof b, f, ap);
    va_end(ap);
    return b;
}

constexpr uint64_t kKilledBlock = ~0ull;
constexpr uint16_t kSigHfsPlus = 0x482B, kSigHfsx = 0x4858;
constexpr size_t   kIoChunk = 1u << 20;

// Journal header / block lists are in the writer's byte order.
struct ByteOrder
{
    bool big = false;
    uint16_t r16(const uint8_t *p) const { return big ? be16(p) : le16(p); }
    uint32_t r32(const uint8_t *p) const { return big ? be32(p) : le32(p); }
    uint64_t r64(const uint8_t *p) const { return big ? be64(p) : le64(p); }
    void w32(uint8_t *p, uint32_t v) const { big ? putBe32(p, v) : putLe32(p, v); }
    void w64(uint8_t *p, uint64_t v) const { big ? putBe64(p, v) : putLe64(p, v); }
};

bool isPow2(uint64_t v) { return v && !(v & (v - 1)); }

Status readVolumeHeader(BlockDevice &dev, uint64_t volOffset, VolumeHeader &vh)
{
    uint8_t h[512];
    if (!dev.readAt(volOffset + 1024, h, sizeof h))
        return Status::error(Err::Io, "cannot read volume header", dev.lastError());
    vh.parse(h);
    if (!((vh.signature == kSigHfsPlus && vh.version == 4) ||
          (vh.signature == kSigHfsx && vh.version == 5)))
        return Status::error(Err::Corrupt, "no HFS+/HFSX volume header");
    if (vh.blockSize < 512 || !isPow2(vh.blockSize) || !vh.totalBlocks)
        return Status::error(Err::Corrupt, "bad volume header geometry");
    return Status::success();
}

// Circular journal buffer: valid positions are [jhdrSize, size); reading past the end wraps
// to jhdrSize (the header block is never part of the buffer).
class JournalReader
{
public:
    JournalReader(BlockDevice &dev, uint64_t base, const JournalHeader &h)
        : m_dev(dev), m_base(base), m_size(h.size), m_jhdr(h.jhdrSize) {}

    uint64_t advance(uint64_t pos, uint64_t n) const
    {
        pos += n;
        while (pos >= m_size)
            pos = pos - m_size + m_jhdr;
        return pos;
    }
    // Bytes from a forward to b.
    uint64_t distance(uint64_t a, uint64_t b) const
    {
        return b >= a ? b - a : (m_size - a) + (b - m_jhdr);
    }
    uint64_t capacity() const { return m_size - m_jhdr; }

    bool read(uint64_t pos, void *buf, size_t n)
    {
        uint8_t *p = static_cast<uint8_t *>(buf);
        while (n) {
            if (pos >= m_size)
                pos = pos - m_size + m_jhdr;
            size_t k = size_t(std::min<uint64_t>(n, m_size - pos));
            if (!m_dev.readAt(m_base + pos, p, k))
                return false;
            p += k;
            pos += k;
            n -= k;
        }
        return true;
    }
    uint32_t lastError() const { return m_dev.lastError(); }

private:
    BlockDevice &m_dev;
    uint64_t m_base, m_size, m_jhdr;
};

struct PlanBlock
{
    uint64_t target;
    uint32_t length;
    uint64_t source;
    size_t   list;
};

// Non-overlapping coalescing map: later writes win (byte granularity).
void putSegment(std::map<uint64_t, ReplaySegment> &m, const JournalReader &jr, const PlanBlock &b)
{
    const uint64_t t = b.target, e = b.target + b.length;
    auto it = m.upper_bound(t);
    if (it != m.begin()) {
        auto prev = std::prev(it);
        if (prev->first + prev->second.length > t)
            it = prev;
    }
    std::vector<ReplaySegment> keep;
    while (it != m.end() && it->first < e) {
        const ReplaySegment s = it->second;
        it = m.erase(it);
        const uint64_t se = s.target + s.length;
        if (s.target < t)
            keep.push_back({s.target, uint32_t(t - s.target), s.source});
        if (se > e)
            keep.push_back({e, uint32_t(se - e), jr.advance(s.source, e - s.target)});
    }
    for (const ReplaySegment &s : keep)
        m[s.target] = s;
    m[t] = {t, b.length, b.source};
}

// ---- backup file
const char kBackupMagic[8] = {'H', 'F', 'S', 'J', 'B', 'A', 'K', '1'};
const char kBackupTrailer[8] = {'H', 'F', 'S', 'J', 'E', 'N', 'D', '1'};
constexpr size_t kBackupHeaderSize = 48;
constexpr size_t kBackupEntrySize = 24;
constexpr uint32_t kMaxBackupRanges = 1u << 24;

class WinFile
{
public:
    ~WinFile() { close(); }
    bool create(const std::wstring &path)
    {
        m_h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
        return m_h != INVALID_HANDLE_VALUE;
    }
    bool openRead(const std::wstring &path)
    {
        m_h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
        return m_h != INVALID_HANDLE_VALUE;
    }
    bool write(const void *p, size_t n)
    {
        const uint8_t *b = static_cast<const uint8_t *>(p);
        while (n) {
            DWORD k = DWORD(std::min<size_t>(n, 1u << 30)), put = 0;
            if (!WriteFile(m_h, b, k, &put, nullptr) || put != k)
                return false;
            b += k;
            n -= k;
        }
        return true;
    }
    bool read(void *p, size_t n)
    {
        uint8_t *b = static_cast<uint8_t *>(p);
        while (n) {
            DWORD k = DWORD(std::min<size_t>(n, 1u << 30)), got = 0;
            if (!ReadFile(m_h, b, k, &got, nullptr) || got != k)
                return false;
            b += k;
            n -= k;
        }
        return true;
    }
    bool seek(uint64_t off)
    {
        LARGE_INTEGER li;
        li.QuadPart = LONGLONG(off);
        return SetFilePointerEx(m_h, li, nullptr, FILE_BEGIN) != 0;
    }
    bool flush() { return FlushFileBuffers(m_h) != 0; }
    void close()
    {
        if (m_h != INVALID_HANDLE_VALUE)
            CloseHandle(m_h);
        m_h = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE m_h = INVALID_HANDLE_VALUE;
};

std::string narrow(const std::wstring &w)
{
    std::string s;
    for (wchar_t c : w)
        s.push_back(c < 0x80 ? char(c) : '?');
    return s;
}

} // namespace

// ---------------------------------------------------------------- basics

uint32_t journalChecksum(const void *data, size_t len)
{
    const uint8_t *p = static_cast<const uint8_t *>(data);
    uint32_t c = 0;
    for (size_t i = 0; i < len; ++i)
        c = (c << 8) ^ (c + p[i]);
    return ~c;
}

const char *journalStateName(JournalState s)
{
    switch (s) {
    case JournalState::None: return "none";
    case JournalState::Empty: return "empty";
    case JournalState::Pending: return "PENDING";
    case JournalState::External: return "external";
    case JournalState::Invalid: return "INVALID";
    }
    return "?";
}

uint64_t ReplayPlan::bytes() const
{
    uint64_t n = 0;
    for (const ReplaySegment &s : segments)
        n += s.length;
    return n;
}

std::string VolumeHealth::describe() const
{
    std::string s = "journal ";
    s += journaled ? journalStateName(journal) : "none";
    if (journal == JournalState::Pending)
        s += fmt(" (start %llu, end %llu)", (unsigned long long)info.hdr.start,
                 (unsigned long long)info.hdr.end);
    if (!problem.empty())
        s += " (" + problem + ")";
    s += unmounted ? ", cleanly unmounted" : ", NOT cleanly unmounted";
    if (inconsistent)
        s += ", marked INCONSISTENT";
    if (clean())
        s += " -> clean";
    else if (writtenUnjournaled())
        s += " -> dirty: written by pandata-hfsmount without journal and not unmounted cleanly, "
             "needs a repair (pandata-hfsmount repair)";
    else if (inconsistent)
        s += " -> dirty: needs a repair (pandata-hfsmount repair; journal replay does not clear the inconsistent flag)";
    else if (replayable())
        s += " -> dirty: read-only until the journal is replayed";
    else if (!journaled)
        s += " -> dirty: no journal, needs a repair (pandata-hfsmount repair)";
    else
        s += " -> dirty: read-only";
    return s;
}

// ---------------------------------------------------------------- detection

Status readJournalInfo(BlockDevice &dev, uint64_t volOffset, const VolumeHeader &vh,
                       JournalInfo &out)
{
    out = JournalInfo();
    if (!(vh.attributes & kVolJournaled))
        return Status::error(Err::Invalid, "volume is not journaled");
    out.infoBlock = vh.journalInfoBlock;
    if (!vh.journalInfoBlock || vh.journalInfoBlock >= vh.totalBlocks)
        return Status::error(Err::Corrupt, fmt("journal info block %u outside the volume",
                                               vh.journalInfoBlock));
    uint8_t jib[52];
    if (!dev.readAt(volOffset + uint64_t(vh.journalInfoBlock) * vh.blockSize, jib, sizeof jib))
        return Status::error(Err::Io, "cannot read journal info block", dev.lastError());
    out.flags = be32(jib);
    out.offset = be64(jib + 36);
    out.size = be64(jib + 44);
    if (out.external() || out.needInit())
        return Status::success();
    const uint64_t volBytes = uint64_t(vh.totalBlocks) * vh.blockSize;
    if (!(out.flags & kJIJournalInFS))
        return Status::error(Err::Corrupt, fmt("journal info block flags 0x%x", out.flags));
    if (out.size < 8 * 512 || out.offset < 1536 || out.offset > volBytes ||
        out.size > volBytes - out.offset)
        return Status::error(Err::Corrupt, fmt("journal (offset %llu, size %llu) outside the volume",
                                               (unsigned long long)out.offset,
                                               (unsigned long long)out.size));

    uint8_t h[512];
    if (!dev.readAt(volOffset + out.offset, h, sizeof h))
        return Status::error(Err::Io, "cannot read journal header", dev.lastError());
    JournalHeader &jh = out.hdr;
    if (le32(h) == kJournalHeaderMagic && le32(h + 4) == kJournalEndianMagic)
        jh.bigEndian = false;
    else if (be32(h) == kJournalHeaderMagic && be32(h + 4) == kJournalEndianMagic)
        jh.bigEndian = true;
    else
        return Status::error(Err::Corrupt, fmt("bad journal header magic %08x/%08x", be32(h), be32(h + 4)));
    ByteOrder bo{jh.bigEndian};
    jh.start = bo.r64(h + 8);
    jh.end = bo.r64(h + 16);
    jh.size = bo.r64(h + 24);
    jh.blhdrSize = bo.r32(h + 32);
    jh.checksum = bo.r32(h + 36);
    jh.jhdrSize = bo.r32(h + 40);
    jh.sequence = bo.r32(h + 44);
    uint8_t tmp[kJournalHeaderCksumSize];
    std::memcpy(tmp, h, sizeof tmp);
    std::memset(tmp + 36, 0, 4);
    jh.checksumOk = journalChecksum(tmp, sizeof tmp) == jh.checksum;
    out.haveHeader = true;

    if (!isPow2(jh.jhdrSize) || jh.jhdrSize < 512 || jh.jhdrSize > 65536)
        return Status::error(Err::Corrupt, fmt("journal jhdr_size %u", jh.jhdrSize));
    if (jh.size > out.size || jh.size < 4ull * jh.jhdrSize)
        return Status::error(Err::Corrupt, fmt("journal size %llu (info block: %llu)",
                                               (unsigned long long)jh.size,
                                               (unsigned long long)out.size));
    if (jh.blhdrSize < 512 || jh.blhdrSize % 512 || jh.blhdrSize > (16u << 20) ||
        jh.blhdrSize >= jh.size - jh.jhdrSize)
        return Status::error(Err::Corrupt, fmt("journal blhdr_size %u", jh.blhdrSize));
    if (jh.start < jh.jhdrSize || jh.start >= jh.size || jh.end < jh.jhdrSize || jh.end >= jh.size)
        return Status::error(Err::Corrupt, fmt("journal start %llu / end %llu outside the buffer",
                                               (unsigned long long)jh.start,
                                               (unsigned long long)jh.end));
    if (!jh.checksumOk)
        return Status::error(Err::Corrupt, "journal header checksum mismatch");
    return Status::success();
}

Status assessVolume(BlockDevice &dev, uint64_t volOffset, VolumeHealth &out)
{
    out = VolumeHealth();
    VolumeHeader vh;
    Status st = readVolumeHeader(dev, volOffset, vh);
    if (!st)
        return st;
    out.attributes = vh.attributes;
    out.journaled = (vh.attributes & kVolJournaled) != 0;
    out.unmounted = (vh.attributes & kVolUnmounted) != 0;
    out.inconsistent = (vh.attributes & kVolInconsistent) != 0;
    out.lastMountedVersion = vh.lastMountedVersion;
    if (!out.journaled)
        return Status::success();
    st = readJournalInfo(dev, volOffset, vh, out.info);
    if (!st) {
        out.journal = JournalState::Invalid;
        out.problem = st.msg;
    } else if (out.info.external()) {
        out.journal = JournalState::External;
        out.problem = "journal on another device is not supported";
    } else if (out.info.needInit() || !out.info.pending()) {
        out.journal = JournalState::Empty;
    } else {
        out.journal = JournalState::Pending;
    }
    return Status::success();
}

// ---------------------------------------------------------------- plan

Status planReplay(BlockDevice &dev, uint64_t volOffset, const ReplayOptions &opt, ReplayPlan &out)
{
    out = ReplayPlan();
    out.volOffset = volOffset;
    VolumeHeader vh;
    Status st = readVolumeHeader(dev, volOffset, vh);
    if (!st)
        return st;
    out.volumeBytes = uint64_t(vh.totalBlocks) * vh.blockSize;
    st = readJournalInfo(dev, volOffset, vh, out.info);
    if (!st)
        return st;
    if (out.info.external())
        return Status::error(Err::Unsupported, "journal on another device is not supported");
    if (out.info.needInit() || !out.info.haveHeader) // never initialized: nothing to replay
        return Status::success();

    const JournalHeader &h = out.info.hdr;
    out.newStart = h.start;
    out.newSequence = h.sequence;
    if (h.size != out.info.size)
        out.notes.push_back(fmt("journal header size %llu != info block size %llu",
                                (unsigned long long)h.size, (unsigned long long)out.info.size));
    if (h.start == h.end) // xnu: nothing to replay, does not look past `end` either
        return Status::success();

    const ByteOrder bo{h.bigEndian};
    JournalReader jr(dev, volOffset + out.info.offset, h);
    const uint64_t committed = jr.distance(h.start, h.end);
    const uint64_t freeSpace = jr.capacity() - committed;
    const uint64_t jStart = out.info.offset, jEnd = out.info.offset + out.info.size;

    std::vector<PlanBlock> blocks;
    std::vector<uint8_t> hdr(h.blhdrSize), data;
    uint64_t pos = h.start, walked = 0;
    uint32_t lastSeq = 0;
    size_t txnList = SIZE_MAX; // index of the list that started the current transaction
    uint64_t txnPos = 0;

    for (;;) {
        const bool extra = walked >= committed;
        if (extra) {
            if (!opt.extraTransactions)
                break;
            if (lastSeq == 0) {
                out.stopReason = "journal without sequence numbers: not looking past end";
                break;
            }
            if (walked - committed >= freeSpace)
                break;
        }
        if (out.lists.size() > jr.capacity() / 512)
            return Status::error(Err::Corrupt, "journal walk does not terminate");
        if (!jr.read(pos, hdr.data(), hdr.size()))
            return Status::error(Err::Io, fmt("cannot read journal @%llu", (unsigned long long)pos),
                                 jr.lastError());

        const uint8_t *b = hdr.data();
        const uint16_t maxBlocks = bo.r16(b), numBlocks = bo.r16(b + 2);
        const uint32_t used = bo.r32(b + 4), cksum = bo.r32(b + 8), flags = bo.r32(b + 12);
        const uint32_t seq = bo.r32(b + 16 + 12);
        uint8_t tmp[kBlhdrCksumSize];
        std::memcpy(tmp, b, sizeof tmp);
        std::memset(tmp + 8, 0, 4);
        const bool headerOk = journalChecksum(tmp, sizeof tmp) == cksum;

        std::string bad;
        std::vector<PlanBlock> lb;
        JournalBlockList L;
        L.offset = pos;
        L.sequence = seq;
        L.flags = flags;
        L.bytesUsed = used;
        L.extra = extra;
        if (!headerOk) {
            bad = "block list header checksum mismatch";
        } else if (lastSeq && seq && seq != lastSeq && seq != lastSeq + 1) {
            bad = fmt("sequence number %u after %u", seq, lastSeq);
        } else if (!maxBlocks || maxBlocks > h.size / h.jhdrSize || !numBlocks ||
                   numBlocks > maxBlocks || 16 + 16ull * numBlocks > h.blhdrSize) {
            bad = fmt("bad block counts (max %u, num %u)", maxBlocks, numBlocks);
        } else if (used < h.blhdrSize || used > jr.capacity()) {
            bad = fmt("bad bytes_used %u", used);
        } else if (!extra && walked + used > committed) {
            bad = "block list runs past the journal end";
        } else if (extra && walked - committed + used > freeSpace) {
            bad = "block list runs into the live journal";
        } else if (extra && !(flags & kBlhdrCheckChecksums)) {
            bad = "no block checksums (not trusted past end)";
        } else {
            uint64_t dpos = jr.advance(pos, h.blhdrSize), sum = 0;
            for (uint32_t i = 1; i < numBlocks && bad.empty(); ++i) {
                const uint8_t *bi = b + 16 + 16 * i;
                const uint64_t bnum = bo.r64(bi);
                const uint32_t bsize = bo.r32(bi + 8), bck = bo.r32(bi + 12);
                sum += bsize;
                if (!bsize || sum > used - h.blhdrSize) {
                    bad = fmt("block %u: size %u does not fit bytes_used", i, bsize);
                    break;
                }
                if (bnum == kKilledBlock) {
                    ++L.killed;
                } else {
                    const uint64_t t = bnum * h.jhdrSize;
                    if (bnum > out.volumeBytes / h.jhdrSize || t + bsize > out.volumeBytes) {
                        bad = fmt("block %u: bnum %llu beyond the volume", i, (unsigned long long)bnum);
                        break;
                    }
                    if (t < jEnd && t + bsize > jStart) {
                        bad = fmt("block %u: bnum %llu inside the journal", i, (unsigned long long)bnum);
                        break;
                    }
                    if ((flags & kBlhdrCheckChecksums) && bck) {
                        data.resize(bsize);
                        if (!jr.read(dpos, data.data(), bsize))
                            return Status::error(Err::Io, "cannot read journal data", jr.lastError());
                        if (journalChecksum(data.data(), bsize) != bck) {
                            bad = fmt("block %u (bnum %llu): data checksum mismatch", i,
                                      (unsigned long long)bnum);
                            break;
                        }
                    }
                    lb.push_back({t, bsize, dpos, out.lists.size()});
                }
                ++L.blocks;
                dpos = jr.advance(dpos, bsize);
            }
        }

        if (!bad.empty()) {
            const std::string where = fmt("block list @%llu (seq %u): %s", (unsigned long long)pos, seq, bad.c_str());
            if (extra) {
                out.stopReason = "past end: " + where;
                // A broken continuation of a transaction that started past `end`: drop the
                // whole transaction, never replay half of one.
                if (headerOk && !(flags & kBlhdrFirstHeader) && seq == lastSeq &&
                    txnList != SIZE_MAX && txnList < out.lists.size() && out.lists[txnList].extra) {
                    out.lists.resize(txnList);
                    blocks.erase(std::remove_if(blocks.begin(), blocks.end(),
                                                [&](const PlanBlock &x) { return x.list >= txnList; }),
                                 blocks.end());
                    pos = txnPos;
                    out.stopReason += " (incomplete transaction dropped)";
                }
                break;
            }
            if (!opt.allowTruncate)
                return Status::error(Err::Corrupt, "journal damaged: " + where);
            // Cut at the start of the damaged transaction. A readable header flagged as a
            // transaction start means everything before it is complete; otherwise the damaged
            // list may continue the current transaction, which then goes too (as in xnu).
            size_t cut = txnList;
            uint64_t cutPos = txnPos;
            if (headerOk && (flags & kBlhdrFirstHeader)) {
                cut = out.lists.size();
                cutPos = pos;
            }
            if (cut == SIZE_MAX || cut == 0)
                return Status::error(Err::Corrupt, "journal damaged, no complete transaction before it: " + where);
            out.truncated = true;
            out.droppedBytes = committed - jr.distance(h.start, cutPos);
            out.stopReason = "truncated at " + where;
            out.lists.resize(cut);
            blocks.erase(std::remove_if(blocks.begin(), blocks.end(),
                                        [&](const PlanBlock &x) { return x.list >= cut; }),
                         blocks.end());
            pos = cutPos;
            break;
        }

        if (flags & kBlhdrFirstHeader) {
            txnList = out.lists.size();
            txnPos = pos;
        }
        out.lists.push_back(L);
        blocks.insert(blocks.end(), lb.begin(), lb.end());
        lastSeq = seq;
        pos = jr.advance(pos, used);
        walked += used;
    }

    out.newStart = pos;
    if (!out.lists.empty() && out.lists.back().sequence &&
        out.lists.back().sequence + 1 > out.newSequence)
        out.newSequence = out.lists.back().sequence + 1;

    std::map<uint64_t, ReplaySegment> segs;
    for (const PlanBlock &pb : blocks)
        putSegment(segs, jr, pb);
    out.segments.reserve(segs.size());
    for (const auto &kv : segs)
        out.segments.push_back(kv.second);

    size_t firstHeaders = 0;
    for (const JournalBlockList &l : out.lists) {
        out.blocks += l.blocks - l.killed;
        out.killedBlocks += l.killed;
        out.extraLists += l.extra;
        firstHeaders += (l.flags & kBlhdrFirstHeader) != 0;
    }
    out.transactions = firstHeaders ? firstHeaders : out.lists.size();
    return Status::success();
}

Status diffReplay(BlockDevice &dev, const ReplayPlan &plan, uint64_t &segmentsDiffer,
                  uint64_t &bytesDiffer)
{
    segmentsDiffer = bytesDiffer = 0;
    if (plan.segments.empty())
        return Status::success();
    JournalReader jr(dev, plan.volOffset + plan.info.offset, plan.info.hdr);
    std::vector<uint8_t> a, b;
    for (const ReplaySegment &s : plan.segments) {
        a.resize(s.length);
        b.resize(s.length);
        if (!jr.read(s.source, a.data(), s.length) ||
            !dev.readAt(plan.volOffset + s.target, b.data(), s.length))
            return Status::error(Err::Io, "read failed", dev.lastError());
        uint64_t n = 0;
        for (size_t i = 0; i < s.length; ++i)
            n += a[i] != b[i];
        if (n) {
            ++segmentsDiffer;
            bytesDiffer += n;
        }
    }
    return Status::success();
}

// ---------------------------------------------------------------- apply

Status applyReplay(BlockDevice &dev, const ReplayPlan &plan, bool markUnmounted, ReplayStats *stats)
{
    ReplayStats local;
    ReplayStats &rs = stats ? *stats : local;
    rs = ReplayStats();
    if (dev.readOnly())
        return Status::error(Err::Invalid, "device is open read-only");

    // 0. the journal header must still be the one the plan was made from (no stale plans)
    uint8_t hb[512];
    const uint64_t hdrAt = plan.volOffset + plan.info.offset;
    const ByteOrder bo{plan.info.hdr.bigEndian};
    if (plan.info.haveHeader) {
        const JournalHeader &h = plan.info.hdr;
        if (!dev.readAt(hdrAt, hb, sizeof hb))
            return Status::error(Err::Io, "cannot read journal header", dev.lastError());
        if (bo.r32(hb) != kJournalHeaderMagic || bo.r64(hb + 8) != h.start || bo.r64(hb + 16) != h.end)
            return Status::error(Err::Invalid, "journal header changed since the plan was made");
    }

    // 1. blocks home (skip identical ones: fewer writes to client media)
    if (!plan.segments.empty()) {
        JournalReader jr(dev, plan.volOffset + plan.info.offset, plan.info.hdr);
        std::vector<uint8_t> a, b;
        for (const ReplaySegment &s : plan.segments) {
            a.resize(s.length);
            b.resize(s.length);
            const uint64_t home = plan.volOffset + s.target;
            if (!jr.read(s.source, a.data(), s.length))
                return Status::error(Err::Io, "cannot read journal data", jr.lastError());
            if (!dev.readAt(home, b.data(), s.length))
                return Status::error(Err::Io, fmt("cannot read @%llu", (unsigned long long)home),
                                     dev.lastError());
            if (a == b)
                continue;
            if (!dev.writeAt(home, a.data(), s.length))
                return Status::error(Err::Io, fmt("write @%llu failed", (unsigned long long)home),
                                     dev.lastError());
            ++rs.segmentsWritten;
            rs.bytesWritten += s.length;
        }
        if (!dev.flush())
            return Status::error(Err::Io, "flush failed", dev.lastError());
    }

    // 2. journal header: start = end = after the last replayed block list
    if (plan.info.haveHeader) {
        const JournalHeader &h = plan.info.hdr;
        if (plan.newStart != h.start || plan.newStart != h.end || plan.newSequence != h.sequence) {
            const uint64_t at = hdrAt;
            bo.w64(hb + 8, plan.newStart);
            bo.w64(hb + 16, plan.newStart);
            bo.w32(hb + 44, plan.newSequence);
            std::memset(hb + 36, 0, 4);
            bo.w32(hb + 36, journalChecksum(hb, kJournalHeaderCksumSize));
            if (!dev.writeAt(at, hb, sizeof hb) || !dev.flush())
                return Status::error(Err::Io, "journal header write failed", dev.lastError());
            rs.headerWritten = true;
        }
    }

    // 3. volume header: cleanly unmounted (as of the journal)
    if (markUnmounted) {
        uint8_t vh[512];
        if (!dev.readAt(plan.volOffset + 1024, vh, sizeof vh))
            return Status::error(Err::Io, "cannot read volume header", dev.lastError());
        uint32_t attr = be32(vh + 4);
        if (!(attr & kVolUnmounted)) {
            putBe32(vh + 4, attr | kVolUnmounted);
            if (!dev.writeAt(plan.volOffset + 1024, vh, sizeof vh) || !dev.flush())
                return Status::error(Err::Io, "volume header write failed", dev.lastError());
            rs.markedClean = true;
        }
    }
    return Status::success();
}

// ---------------------------------------------------------------- backup / undo

std::vector<ByteRange> replayWriteRanges(const ReplayPlan &plan)
{
    std::vector<ByteRange> r;
    for (const ReplaySegment &s : plan.segments)
        r.push_back({plan.volOffset + s.target, s.length});
    if (plan.info.haveHeader)
        r.push_back({plan.volOffset + plan.info.offset, 512});
    r.push_back({plan.volOffset + 1024, 512});
    std::sort(r.begin(), r.end(), [](const ByteRange &a, const ByteRange &b) { return a.offset < b.offset; });
    std::vector<ByteRange> m;
    for (const ByteRange &x : r) {
        if (!m.empty() && x.offset <= m.back().offset + m.back().length)
            m.back().length = std::max(m.back().length, x.offset + x.length - m.back().offset);
        else
            m.push_back(x);
    }
    return m;
}

Status writeReplayBackup(BlockDevice &dev, const ReplayPlan &plan, const std::wstring &path)
{
    return writeRangesBackup(dev, plan.volOffset, replayWriteRanges(plan), path);
}

Status writeRangesBackup(BlockDevice &dev, uint64_t volOffset, const std::vector<ByteRange> &ranges,
                         const std::wstring &path)
{
    if (ranges.size() > kMaxBackupRanges)
        return Status::error(Err::Unsupported, "backup: too many ranges");
    // Range table with CRCs: one read pass to compute, a second to write the data. The data
    // must not change in between (nobody writes: the volume is not mounted read-write).
    std::vector<uint8_t> table(ranges.size() * kBackupEntrySize);
    std::vector<uint8_t> buf(kIoChunk);
    uint64_t total = 0;
    for (size_t i = 0; i < ranges.size(); ++i) {
        uint32_t crc = 0;
        for (uint64_t done = 0; done < ranges[i].length;) {
            size_t n = size_t(std::min<uint64_t>(buf.size(), ranges[i].length - done));
            if (!dev.readAt(ranges[i].offset + done, buf.data(), n))
                return Status::error(Err::Io, "backup: device read failed", dev.lastError());
            crc = crc32(crc, buf.data(), n);
            done += n;
        }
        uint8_t *e = table.data() + i * kBackupEntrySize;
        putLe64(e, ranges[i].offset);
        putLe64(e + 8, ranges[i].length);
        putLe32(e + 16, crc);
        putLe32(e + 20, 0);
        total += ranges[i].length;
    }
    uint8_t hb[kBackupHeaderSize] = {};
    std::memcpy(hb, kBackupMagic, 8);
    putLe32(hb + 8, 1);
    putLe32(hb + 12, uint32_t(ranges.size()));
    putLe64(hb + 16, volOffset);
    putLe64(hb + 24, dev.size());
    putLe64(hb + 32, total);
    putLe32(hb + 40, crc32(table.data(), table.size()));
    putLe32(hb + 44, crc32(hb, 44));

    WinFile f;
    if (!f.create(path))
        return Status::error(Err::Io, "cannot create backup file " + narrow(path) +
                                          " (exists already?)", GetLastError());
    bool ok = f.write(hb, sizeof hb) && f.write(table.data(), table.size());
    for (size_t i = 0; ok && i < ranges.size(); ++i) {
        uint32_t crc = 0;
        for (uint64_t done = 0; ok && done < ranges[i].length;) {
            size_t n = size_t(std::min<uint64_t>(buf.size(), ranges[i].length - done));
            if (!dev.readAt(ranges[i].offset + done, buf.data(), n))
                return Status::error(Err::Io, "backup: device read failed", dev.lastError());
            crc = crc32(crc, buf.data(), n);
            ok = f.write(buf.data(), n);
            done += n;
        }
        if (ok && crc != le32(table.data() + i * kBackupEntrySize + 16))
            return Status::error(Err::Io, "backup: device content changed while backing up");
    }
    ok = ok && f.write(kBackupTrailer, 8) && f.flush();
    if (!ok)
        return Status::error(Err::Io, "backup file write failed", GetLastError());
    return Status::success();
}

namespace {

Status readBackupHeader(WinFile &f, BackupInfo &out, std::vector<uint8_t> &table)
{
    uint8_t hb[kBackupHeaderSize];
    if (!f.read(hb, sizeof hb) || std::memcmp(hb, kBackupMagic, 8) != 0)
        return Status::error(Err::Corrupt, "not a replay/repair backup file");
    if (le32(hb + 8) != 1 || crc32(hb, 44) != le32(hb + 44))
        return Status::error(Err::Corrupt, "backup header damaged or unknown version");
    const uint32_t n = le32(hb + 12);
    if (n > kMaxBackupRanges)
        return Status::error(Err::Corrupt, "backup range count");
    out.volOffset = le64(hb + 16);
    out.deviceSize = le64(hb + 24);
    out.bytes = le64(hb + 32);
    table.resize(size_t(n) * kBackupEntrySize);
    if (!f.read(table.data(), table.size()) || crc32(table.data(), table.size()) != le32(hb + 40))
        return Status::error(Err::Corrupt, "backup range table damaged");
    uint64_t total = 0;
    out.ranges.clear();
    for (uint32_t i = 0; i < n; ++i) {
        const uint8_t *e = table.data() + size_t(i) * kBackupEntrySize;
        ByteRange r{le64(e), le64(e + 8)};
        if (!r.length || r.offset + r.length < r.offset || r.offset + r.length > out.deviceSize)
            return Status::error(Err::Corrupt, "backup range outside the device");
        total += r.length;
        out.ranges.push_back(r);
    }
    if (total != out.bytes)
        return Status::error(Err::Corrupt, "backup size mismatch");
    return Status::success();
}

} // namespace

Status readReplayBackup(const std::wstring &path, BackupInfo &out)
{
    out = BackupInfo();
    WinFile f;
    if (!f.openRead(path))
        return Status::error(Err::Io, "cannot open backup file " + narrow(path), GetLastError());
    std::vector<uint8_t> table, buf(kIoChunk);
    Status st = readBackupHeader(f, out, table);
    if (!st)
        return st;
    for (size_t i = 0; i < out.ranges.size(); ++i) {
        uint32_t crc = 0;
        for (uint64_t done = 0; done < out.ranges[i].length;) {
            size_t n = size_t(std::min<uint64_t>(buf.size(), out.ranges[i].length - done));
            if (!f.read(buf.data(), n))
                return Status::error(Err::Corrupt, "backup file truncated");
            crc = crc32(crc, buf.data(), n);
            done += n;
        }
        if (crc != le32(table.data() + i * kBackupEntrySize + 16))
            return Status::error(Err::Corrupt, fmt("backup range %zu: CRC mismatch", i));
    }
    char tr[8];
    if (!f.read(tr, 8) || std::memcmp(tr, kBackupTrailer, 8) != 0)
        return Status::error(Err::Corrupt, "backup file trailer missing (incomplete backup)");
    return Status::success();
}

Status restoreReplayBackup(BlockDevice &dev, const std::wstring &path, bool ignoreSizeMismatch,
                           BackupInfo *infoOut)
{
    BackupInfo info;
    Status st = readReplayBackup(path, info); // full verification before any write
    if (!st)
        return st;
    if (infoOut)
        *infoOut = info;
    if (dev.readOnly())
        return Status::error(Err::Invalid, "device is open read-only");
    if (info.deviceSize != dev.size() && !ignoreSizeMismatch)
        return Status::error(Err::Invalid, fmt("backup was taken from a device of %llu bytes, this one has %llu",
                                               (unsigned long long)info.deviceSize,
                                               (unsigned long long)dev.size()));
    for (const ByteRange &r : info.ranges)
        if (r.offset + r.length > dev.size())
            return Status::error(Err::Invalid, "backup range beyond the device end");
    WinFile f;
    std::vector<uint8_t> table, buf(kIoChunk);
    BackupInfo again;
    if (!f.openRead(path) || !(st = readBackupHeader(f, again, table)))
        return st ? Status::error(Err::Io, "cannot reopen backup file", GetLastError()) : st;
    for (size_t i = 0; i < again.ranges.size(); ++i) {
        const ByteRange &r = again.ranges[i];
        uint32_t crc = 0;
        for (uint64_t done = 0; done < r.length;) {
            size_t n = size_t(std::min<uint64_t>(buf.size(), r.length - done));
            if (!f.read(buf.data(), n))
                return Status::error(Err::Io, "backup file read failed");
            crc = crc32(crc, buf.data(), n);
            if (!dev.writeAt(r.offset + done, buf.data(), n))
                return Status::error(Err::Io, fmt("restore write @%llu failed", (unsigned long long)(r.offset + done)),
                                     dev.lastError());
            done += n;
        }
        if (crc != le32(table.data() + i * kBackupEntrySize + 16))
            return Status::error(Err::Corrupt, "backup file changed during restore");
    }
    if (!dev.flush())
        return Status::error(Err::Io, "flush failed", dev.lastError());
    return Status::success();
}

namespace {

// Opens the volume on `dev` and verifies its B-trees (catalog, extents, attributes).
Status openAndVerifyTrees(BlockDevice &dev, uint64_t off, const VolumeOptions &opt)
{
    std::unique_ptr<Volume> v;
    Status st = Volume::open(dev, off, v, opt);
    if (st) {
        uint64_t recs = 0;
        const BTree *trees[] = {&v->catalog(), &v->extentsTree(), v->attributesTree()};
        for (const BTree *t : trees)
            if (st && t)
                st = t->verify(&recs);
    }
    return st;
}

} // namespace

ReplayCheck checkReplay(BlockDevice &dev, uint64_t volOffset, const ReplayPlan &plan,
                        const VolumeOptions &opt)
{
    ReplayCheck r;
    CowBlockDevice cow(dev);
    r.after = applyReplay(cow, plan, true);
    if (!r.after)
        return r; // Failed
    r.after = openAndVerifyTrees(cow, volOffset, opt);
    if (r.after)
        r.after = assessVolume(cow, volOffset, r.health);
    if (r.after) {
        r.verdict = ReplayVerdict::Sound;
        return r;
    }
    if (r.after.code == Err::Io)
        return r; // Failed
    r.before = openAndVerifyTrees(dev, volOffset, opt);
    if (r.before.code == Err::Io)
        return r; // Failed
    r.verdict = r.before ? ReplayVerdict::Breaks : ReplayVerdict::AlreadyBroken;
    return r;
}

} // namespace hfs
