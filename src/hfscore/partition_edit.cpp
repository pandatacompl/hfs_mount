#include "partition_edit.h"

#include <cstring>
#include <set>

#include "crc32.h"
#include "endian.h"
#include "partition.h"

namespace hfs {

namespace {

constexpr uint8_t kMbrHfs = 0xAF;

bool isExtended(uint8_t t) { return t == 0x05 || t == 0x0F || t == 0x85; }

// One GPT copy at `lba`, validated strictly (header and entry array CRC); the entry of
// partition `index` retyped; header CRC recomputed.
Status gptCopy(BlockDevice &dev, uint32_t ss, uint64_t lba, int index, const Partition &p,
               const Guid &type, const char *name, TableWrite &arrW, TableWrite &hdrW, uint64_t *altLba)
{
    const std::string n = name;
    std::vector<uint8_t> hdr(ss);
    if (lba >= dev.size() / ss || !dev.readAt(lba * ss, hdr.data(), ss))
        return Status::error(Err::Io, n + " GPT header unreadable", dev.lastError());
    if (std::memcmp(hdr.data(), "EFI PART", 8) != 0)
        return Status::error(Err::Corrupt, n + " GPT header missing");
    const uint32_t hsz = le32(&hdr[12]);
    if (hsz < 92 || hsz > ss)
        return Status::error(Err::Corrupt, n + " GPT header size");
    std::vector<uint8_t> tmp(hdr.begin(), hdr.begin() + hsz);
    putLe32(&tmp[16], 0);
    if (crc32(tmp.data(), hsz) != le32(&hdr[16]))
        return Status::error(Err::Corrupt, n + " GPT header CRC mismatch");
    if (le64(&hdr[24]) != lba)
        return Status::error(Err::Corrupt, n + " GPT header MyLBA mismatch");
    if (altLba)
        *altLba = le64(&hdr[32]);
    const uint64_t entLba = le64(&hdr[72]);
    const uint32_t count = le32(&hdr[80]), esz = le32(&hdr[84]);
    if (esz < 128 || (esz & 7) || count == 0 || count > 4096 || uint64_t(count) * esz > (4u << 20) ||
        index < 1 || uint32_t(index) > count)
        return Status::error(Err::Corrupt, n + " GPT entry array geometry");
    const uint64_t arrBytes = uint64_t(count) * esz;
    const uint64_t arrSectors = (arrBytes + ss - 1) / ss;
    if (entLba >= dev.size() / ss || arrSectors > dev.size() / ss - entLba)
        return Status::error(Err::Corrupt, n + " GPT entry array beyond the device end");
    std::vector<uint8_t> arr(size_t(arrSectors * ss));
    if (!dev.readAt(entLba * ss, arr.data(), arr.size()))
        return Status::error(Err::Io, n + " GPT entry array unreadable", dev.lastError());
    if (crc32(arr.data(), size_t(arrBytes)) != le32(&hdr[88]))
        return Status::error(Err::Corrupt, n + " GPT entry array CRC mismatch");
    uint8_t *e = &arr[size_t(index - 1) * esz];
    if (std::memcmp(e, p.gptType.b, 16) != 0 || le64(e + 32) * ss != p.offset)
        return Status::error(Err::Corrupt, n + " GPT entry differs from the partition found");
    std::memcpy(e, type.b, 16);
    putLe32(&hdr[88], crc32(arr.data(), size_t(arrBytes)));
    putLe32(&hdr[16], 0);
    putLe32(&hdr[16], crc32(hdr.data(), hsz));
    arrW.offset = entLba * ss;
    arrW.data = std::move(arr);
    arrW.what = n + " GPT entry array";
    hdrW.offset = lba * ss;
    hdrW.data = std::move(hdr);
    hdrW.what = n + " GPT header";
    return Status::success();
}

} // namespace

Status planSetHfsType(BlockDevice &dev, int index, std::vector<TableWrite> &out)
{
    return planSetPartitionType(dev, index, kGptAppleHfs, kMbrHfs, out);
}

Status planSetPartitionType(BlockDevice &dev, int index, const Guid &gptType, uint8_t mbrType,
                            std::vector<TableWrite> &out)
{
    out.clear();
    const PartitionTable t = readPartitionTable(dev);
    const Partition *p = t.byIndex(index);
    if (!p)
        return Status::error(Err::NotFound, "no partition " + std::to_string(index));
    if ((t.scheme == PartScheme::Gpt && p->gptType == gptType) ||
        (t.scheme == PartScheme::Mbr && p->mbrType == mbrType))
        return Status::success();
    if (t.scheme == PartScheme::Mbr && (mbrType == 0 || isExtended(mbrType) || mbrType == 0xEE))
        return Status::error(Err::Invalid, "MBR type 0 / extended / 0xEE cannot be set here");
    const uint32_t ss = t.sectorSize;
    if (t.scheme == PartScheme::Gpt) {
        if (t.gptFromBackup)
            return Status::error(Err::Corrupt, "the primary GPT is damaged (repair the table first)");
        TableWrite pa, ph, ba, bh;
        uint64_t alt = 0;
        Status st = gptCopy(dev, ss, 1, index, *p, gptType, "primary", pa, ph, &alt);
        if (st)
            st = gptCopy(dev, ss, alt, index, *p, gptType, "backup", ba, bh, nullptr);
        if (!st)
            return st;
        out = {std::move(ba), std::move(bh), std::move(pa), std::move(ph)};
        if (t.hybridMbr) { // Boot Camp: the MBR entry of the same partition too
            std::vector<uint8_t> s0(ss);
            if (!dev.readAt(0, s0.data(), ss))
                return Status::error(Err::Io, "MBR unreadable", dev.lastError());
            bool changed = false;
            for (int i = 0; i < 4; ++i) {
                uint8_t *m = &s0[446 + 16 * i];
                if (m[4] && m[4] != 0xEE && uint64_t(le32(m + 8)) * 512 == p->offset) {
                    m[4] = mbrType;
                    changed = true;
                }
            }
            if (changed)
                out.push_back({0, std::move(s0), "hybrid MBR"});
        }
        return Status::success();
    }
    if (t.scheme != PartScheme::Mbr)
        return Status::error(Err::Unsupported, std::string(schemeName(t.scheme)) +
                                                   " partition types cannot be changed");
    std::vector<uint8_t> s0(ss);
    if (!dev.readAt(0, s0.data(), ss))
        return Status::error(Err::Io, "MBR unreadable", dev.lastError());
    if (!p->mbrLogical) {
        uint8_t *m = &s0[446 + 16 * (index - 1)];
        if (index < 1 || index > 4 || m[4] != p->mbrType || uint64_t(le32(m + 8)) * ss != p->offset)
            return Status::error(Err::Corrupt, "MBR entry differs from the partition found");
        m[4] = mbrType;
        out.push_back({0, std::move(s0), "MBR"});
        return Status::success();
    }
    // Logical partition: find its EBR (entry 0 of an EBR = logical, relative to that EBR).
    uint64_t ext = 0;
    for (int i = 0; i < 4; ++i)
        if (isExtended(s0[446 + 16 * i + 4]))
            ext = le32(&s0[446 + 16 * i + 8]);
    std::set<uint64_t> seen;
    for (uint64_t ebr = ext; ext && seen.insert(ebr).second && seen.size() < 256;) {
        std::vector<uint8_t> s(ss);
        if (!dev.readAt(ebr * ss, s.data(), ss) || s[510] != 0x55 || s[511] != 0xAA)
            break;
        uint8_t *l = &s[446], *nx = &s[462];
        if (l[4] && (ebr + le32(l + 8)) * ss == p->offset) {
            l[4] = mbrType;
            out.push_back({ebr * ss, std::move(s), "EBR"});
            return Status::success();
        }
        if (!isExtended(nx[4]) || !le32(nx + 8))
            break;
        ebr = ext + le32(nx + 8);
    }
    return Status::error(Err::Corrupt, "EBR of the logical partition not found");
}

Status applyTableWrites(BlockDevice &dev, const std::vector<TableWrite> &writes)
{
    for (const TableWrite &w : writes) {
        if (!dev.writeAt(w.offset, w.data.data(), w.data.size()))
            return Status::error(Err::Io, w.what + " write failed", dev.lastError());
        if (!dev.flush())
            return Status::error(Err::Io, "flush failed", dev.lastError());
    }
    return Status::success();
}

} // namespace hfs
