#include "partition.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <set>

#include "crc32.h"
#include "endian.h"

namespace hfs {

namespace {

Guid guidFromString(const char *s)
{
    Guid g;
    Guid::parse(s, g);
    return g;
}

std::string utf16leToUtf8(const uint8_t *p, size_t units)
{
    std::string out;
    for (size_t i = 0; i < units; ++i) {
        uint32_t c = le16(p + 2 * i);
        if (c == 0)
            break;
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < units) {
            uint32_t d = le16(p + 2 * (i + 1));
            if (d >= 0xDC00 && d <= 0xDFFF) {
                c = 0x10000 + ((c - 0xD800) << 10) + (d - 0xDC00);
                ++i;
            } else {
                c = 0xFFFD;
            }
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x80) {
            out += char(c);
        } else if (c < 0x800) {
            out += char(0xC0 | (c >> 6));
            out += char(0x80 | (c & 0x3F));
        } else if (c < 0x10000) {
            out += char(0xE0 | (c >> 12));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        } else {
            out += char(0xF0 | (c >> 18));
            out += char(0x80 | ((c >> 12) & 0x3F));
            out += char(0x80 | ((c >> 6) & 0x3F));
            out += char(0x80 | (c & 0x3F));
        }
    }
    return out;
}

std::string cstrField(const uint8_t *p, size_t n)
{
    std::string s;
    for (size_t i = 0; i < n && p[i]; ++i)
        s += (p[i] >= 0x20 && p[i] < 0x7F) ? char(p[i]) : '?';
    return s;
}

// Limits that keep a corrupted header from making us allocate/read gigabytes.
constexpr uint32_t kMaxGptEntries = 4096;
constexpr uint64_t kMaxGptArrayBytes = 4u << 20;
constexpr int      kMaxEbrChain = 256;
constexpr uint32_t kMaxApmEntries = 256;

struct GptHeader
{
    uint64_t myLba = 0, altLba = 0, firstUsable = 0, lastUsable = 0, entriesLba = 0;
    uint32_t numEntries = 0, entrySize = 0;
};

enum class GptStatus { Ok, NoSignature, Bad };

// Reads + validates a GPT header at `lba` and its entry array. strictHeaderCrc=false accepts a
// header with a bad CRC if the entry array CRC still matches (damaged-media fallback).
GptStatus readGpt(BlockDevice &dev, uint32_t ss, uint64_t lba, bool strictHeaderCrc,
                  GptHeader &h, std::vector<Partition> &parts, std::string &why)
{
    const uint64_t devSectors = dev.size() / ss;
    if (lba >= devSectors) {
        why = "header LBA beyond end of device";
        return GptStatus::Bad;
    }
    std::vector<uint8_t> sec(ss);
    if (!dev.readAt(lba * ss, sec.data(), ss)) {
        why = "read error";
        return GptStatus::Bad;
    }
    if (std::memcmp(sec.data(), "EFI PART", 8) != 0)
        return GptStatus::NoSignature;

    uint32_t hdrSize = le32(&sec[12]);
    if (hdrSize < 92 || hdrSize > ss) {
        why = "bad header size";
        return GptStatus::Bad;
    }
    uint32_t storedCrc = le32(&sec[16]);
    std::vector<uint8_t> tmp(sec.begin(), sec.begin() + hdrSize);
    putLe32(&tmp[16], 0);
    bool hdrCrcOk = crc32(tmp.data(), hdrSize) == storedCrc;
    if (!hdrCrcOk && strictHeaderCrc) {
        why = "header CRC mismatch";
        return GptStatus::Bad;
    }

    h.myLba = le64(&sec[24]);
    h.altLba = le64(&sec[32]);
    h.firstUsable = le64(&sec[40]);
    h.lastUsable = le64(&sec[48]);
    h.entriesLba = le64(&sec[72]);
    h.numEntries = le32(&sec[80]);
    h.entrySize = le32(&sec[84]);
    uint32_t arrayCrc = le32(&sec[88]);

    if (h.myLba != lba) {
        why = "MyLBA mismatch";
        return GptStatus::Bad;
    }
    if (h.entrySize < 128 || (h.entrySize & 7) || h.numEntries == 0 ||
        h.numEntries > kMaxGptEntries || uint64_t(h.numEntries) * h.entrySize > kMaxGptArrayBytes) {
        why = "bad entry array geometry";
        return GptStatus::Bad;
    }
    const uint64_t arrayBytes = uint64_t(h.numEntries) * h.entrySize;
    if (h.entriesLba >= devSectors || arrayBytes > (devSectors - h.entriesLba) * ss) {
        why = "entry array beyond end of device";
        return GptStatus::Bad;
    }
    std::vector<uint8_t> arr(static_cast<size_t>(arrayBytes));
    if (!dev.readAt(h.entriesLba * ss, arr.data(), arr.size())) {
        why = "entry array read error";
        return GptStatus::Bad;
    }
    if (crc32(arr.data(), arr.size()) != arrayCrc) {
        why = "entry array CRC mismatch";
        return GptStatus::Bad;
    }
    if (!hdrCrcOk)
        why = "header CRC mismatch (entry array CRC OK, header used anyway)";

    parts.clear();
    for (uint32_t i = 0; i < h.numEntries; ++i) {
        const uint8_t *e = &arr[size_t(i) * h.entrySize];
        Partition p;
        std::memcpy(p.gptType.b, e, 16);
        if (p.gptType.isZero())
            continue;
        std::memcpy(p.gptUnique.b, e + 16, 16);
        uint64_t first = le64(e + 32), last = le64(e + 40);
        if (last < first || first == 0)
            continue; // garbage entry; caller cannot use it anyway
        p.scheme = PartScheme::Gpt;
        p.index = int(i) + 1;
        p.offset = first * ss;
        p.length = (last - first + 1) * ss;
        p.gptAttributes = le64(e + 48);
        p.name = utf16leToUtf8(e + 56, std::min<size_t>(36, (h.entrySize - 56) / 2));
        p.truncated = p.offset >= dev.size() || p.length > dev.size() - p.offset;
        parts.push_back(p);
    }
    return GptStatus::Ok;
}

bool isExtendedType(uint8_t t) { return t == 0x05 || t == 0x0F || t == 0x85; }

struct MbrEntry
{
    uint8_t  status, type;
    uint32_t start, count;
};

// Returns false if sector 0 is not a plausible MBR (no 55AA, or entries look like boot code /
// a FAT/NTFS boot sector rather than a partition table).
bool readMbr(const uint8_t *s, MbrEntry e[4])
{
    if (s[510] != 0x55 || s[511] != 0xAA)
        return false;
    for (int i = 0; i < 4; ++i) {
        const uint8_t *p = s + 446 + 16 * i;
        e[i].status = p[0];
        e[i].type = p[4];
        e[i].start = le32(p + 8);
        e[i].count = le32(p + 12);
        if (e[i].status != 0x00 && e[i].status != 0x80)
            return false;
        if (e[i].type != 0 && (e[i].start == 0 || e[i].count == 0))
            return false;
    }
    return true;
}

void parseMbr(BlockDevice &dev, uint32_t ss, const MbrEntry e[4], PartitionTable &t)
{
    const uint64_t devSize = dev.size();
    auto add = [&](int index, uint8_t type, uint64_t lba, uint64_t count, bool logical, bool active) {
        Partition p;
        p.scheme = PartScheme::Mbr;
        p.index = index;
        p.mbrType = type;
        p.mbrLogical = logical;
        p.mbrActive = active;
        p.offset = lba * ss;
        p.length = count * ss;
        p.truncated = p.offset >= devSize || p.length > devSize - p.offset;
        t.parts.push_back(p);
    };

    bool extDone = false;
    for (int i = 0; i < 4; ++i) {
        if (e[i].type == 0)
            continue;
        if (!isExtendedType(e[i].type)) {
            add(i + 1, e[i].type, e[i].start, e[i].count, false, e[i].status == 0x80);
            continue;
        }
        if (extDone) {
            t.warnings.push_back("more than one extended partition; extra ignored");
            continue;
        }
        extDone = true;
        // EBR chain: entry 0 = logical partition (relative to this EBR),
        //            entry 1 = next EBR (relative to the extended partition start).
        const uint64_t extStart = e[i].start;
        uint64_t ebr = extStart;
        std::set<uint64_t> seen;
        int logicalIndex = 5;
        uint8_t sec[512];
        for (int n = 0; n < kMaxEbrChain; ++n) {
            if (!seen.insert(ebr).second) {
                t.warnings.push_back("EBR chain loops; stopped");
                break;
            }
            if (ebr * ss + 512 > devSize || !dev.readAt(ebr * ss, sec, 512)) {
                t.warnings.push_back("EBR beyond end of device or unreadable; chain cut");
                break;
            }
            if (sec[510] != 0x55 || sec[511] != 0xAA) {
                t.warnings.push_back("EBR without 55AA signature; chain cut");
                break;
            }
            const uint8_t *l = sec + 446, *nx = sec + 462;
            if (l[4] != 0 && le32(l + 8) && le32(l + 12))
                add(logicalIndex++, l[4], ebr + le32(l + 8), le32(l + 12), true, l[0] == 0x80);
            if (!isExtendedType(nx[4]) || le32(nx + 8) == 0)
                break;
            ebr = extStart + le32(nx + 8);
            if (n == kMaxEbrChain - 1)
                t.warnings.push_back("EBR chain too long; stopped");
        }
    }
}

bool parseApm(BlockDevice &dev, PartitionTable &t)
{
    uint8_t b0[512];
    if (dev.size() < 1024 || !dev.readAt(0, b0, sizeof b0) || be16(b0) != 0x4552) // 'ER'
        return false;
    uint32_t bs = be16(b0 + 2);
    if (bs < 512 || bs % 512 || bs > 4096)
        bs = 512;
    // Layout as in Linux fs/partitions/mac.c: entry k at byte k*bs, counts in bs units.
    uint8_t pm[512];
    if (uint64_t(bs) + 512 > dev.size() || !dev.readAt(bs, pm, 512) || be16(pm) != 0x504D) // 'PM'
        return false;
    uint32_t count = std::min(be32(pm + 4), kMaxApmEntries);
    t.scheme = PartScheme::Apm;
    t.sectorSize = bs;
    for (uint32_t k = 1; k <= count; ++k) {
        uint64_t pos = uint64_t(k) * bs;
        if (pos + 512 > dev.size() || !dev.readAt(pos, pm, 512)) {
            t.warnings.push_back("APM entry beyond end of device or unreadable");
            break;
        }
        if (be16(pm) != 0x504D) {
            t.warnings.push_back("APM entry without 'PM' signature; map cut");
            break;
        }
        Partition p;
        p.scheme = PartScheme::Apm;
        p.index = int(k);
        p.offset = uint64_t(be32(pm + 8)) * bs;
        p.length = uint64_t(be32(pm + 12)) * bs;
        p.name = cstrField(pm + 16, 32);
        p.apmType = cstrField(pm + 48, 32);
        if (p.apmType == "Apple_Free" || p.length == 0)
            continue;
        p.truncated = p.offset >= dev.size() || p.length > dev.size() - p.offset;
        t.parts.push_back(p);
    }
    return true;
}

} // namespace

// ---------------------------------------------------------------------------------------------

const Guid kGptAppleHfs = guidFromString("48465300-0000-11AA-AA11-00306543ECAC");
const Guid kGptAppleApfs = guidFromString("7C3457EF-0000-11AA-AA11-00306543ECAC");
const Guid kGptAppleCoreStorage = guidFromString("53746F72-6167-11AA-AA11-00306543ECAC");
const Guid kGptEfiSystem = guidFromString("C12A7328-F81F-11D2-BA4B-00A0C93EC93B");

bool Guid::isZero() const
{
    for (uint8_t x : b)
        if (x)
            return false;
    return true;
}

bool Guid::operator==(const Guid &o) const { return std::memcmp(b, o.b, 16) == 0; }

std::string Guid::toString() const
{
    char s[40];
    std::snprintf(s, sizeof s, "%08X-%04X-%04X-%02X%02X-%02X%02X%02X%02X%02X%02X", le32(b),
                  le16(b + 4), le16(b + 6), b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
    return s;
}

bool Guid::parse(const std::string &s, Guid &out)
{
    if (s.size() != 36 || s[8] != '-' || s[13] != '-' || s[18] != '-' || s[23] != '-')
        return false;
    uint8_t raw[16];
    int n = 0;
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] == '-')
            continue;
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        int hi = hex(s[i]), lo = i + 1 < s.size() ? hex(s[i + 1]) : -1;
        if (hi < 0 || lo < 0 || n >= 16)
            return false;
        raw[n++] = uint8_t(hi << 4 | lo);
        ++i;
    }
    if (n != 16)
        return false;
    // text is big-endian per field; first three fields are stored little-endian
    const uint8_t order[16] = {3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15};
    for (int i = 0; i < 16; ++i)
        out.b[i] = raw[order[i]];
    return true;
}

bool Partition::hfsType() const
{
    switch (scheme) {
    case PartScheme::Mbr: return mbrType == 0xAF;
    case PartScheme::Gpt: return gptType == kGptAppleHfs;
    case PartScheme::Apm: return apmType == "Apple_HFS" || apmType == "Apple_HFSX";
    default:              return false;
    }
}

std::string Partition::typeName() const
{
    if (scheme == PartScheme::Apm)
        return apmType;
    if (scheme == PartScheme::Gpt) {
        static const struct { const char *guid, *name; } known[] = {
            {"48465300-0000-11AA-AA11-00306543ECAC", "Apple HFS/HFS+"},
            {"7C3457EF-0000-11AA-AA11-00306543ECAC", "Apple APFS"},
            {"53746F72-6167-11AA-AA11-00306543ECAC", "Apple Core Storage"},
            {"426F6F74-0000-11AA-AA11-00306543ECAC", "Apple Boot"},
            {"55465300-0000-11AA-AA11-00306543ECAC", "Apple UFS"},
            {"52414944-0000-11AA-AA11-00306543ECAC", "Apple RAID"},
            {"C12A7328-F81F-11D2-BA4B-00A0C93EC93B", "EFI System"},
            {"EBD0A0A2-B9E5-4433-87C0-68B6B72699C7", "Microsoft basic data"},
            {"E3C9E316-0B5C-4DB8-817D-F92DF00215AE", "Microsoft reserved"},
            {"DE94BBA4-06D1-4D40-A16A-BFD50179D6AC", "Windows recovery"},
            {"5808C8AA-7E8F-42E0-85D2-E1E90434CFB3", "Windows LDM metadata"},
            {"AF9B60A0-1431-4F62-BC68-3311714A69AD", "Windows LDM data"},
            {"E75CAF8F-F680-4CEE-AFA3-B001E56EFC2D", "Storage Spaces"},
            {"0FC63DAF-8483-4772-8E79-3D69D8477DE4", "Linux filesystem"},
            {"0657FD6D-A4AB-43C4-84E5-0933C84B4F4F", "Linux swap"},
            {"E6D6D379-F507-44C2-A23C-238F2A3DF928", "Linux LVM"},
            {"A19D880F-05FC-4D3B-A006-743F0F84911E", "Linux RAID"},
            {"21686148-6449-6E6F-744E-656564454649", "BIOS boot"},
        };
        std::string g = gptType.toString();
        for (const auto &k : known)
            if (g == k.guid)
                return k.name;
        return g;
    }
    if (scheme == PartScheme::Mbr) {
        switch (mbrType) {
        case 0x01: return "FAT12";
        case 0x04: case 0x06: case 0x0E: return "FAT16";
        case 0x05: case 0x0F: case 0x85: return "Extended";
        case 0x07: return "NTFS/exFAT";
        case 0x0B: case 0x0C: return "FAT32";
        case 0x27: return "Windows recovery";
        case 0x42: return "Windows LDM";
        case 0x82: return "Linux swap";
        case 0x83: return "Linux";
        case 0x8E: return "Linux LVM";
        case 0xA8: return "Apple UFS";
        case 0xAB: return "Apple Boot";
        case 0xAF: return "Apple HFS/HFS+";
        case 0xEE: return "GPT protective";
        case 0xEF: return "EFI System";
        default: {
            char b[16];
            std::snprintf(b, sizeof b, "0x%02X", mbrType);
            return b;
        }
        }
    }
    return "";
}

const Partition *PartitionTable::byIndex(int index) const
{
    for (const Partition &p : parts)
        if (p.index == index)
            return &p;
    return nullptr;
}

const char *schemeName(PartScheme s)
{
    switch (s) {
    case PartScheme::Mbr: return "MBR";
    case PartScheme::Gpt: return "GPT";
    case PartScheme::Apm: return "APM";
    default:              return "none";
    }
}

std::string describe(const Partition &p)
{
    char buf[256];
    std::snprintf(buf, sizeof buf, "#%d %s%s %-22s offset=%llu length=%llu (%.1f MiB)%s%s",
                  p.index, schemeName(p.scheme), p.mbrLogical ? "(logical)" : "",
                  p.typeName().c_str(), (unsigned long long)p.offset,
                  (unsigned long long)p.length, double(p.length) / (1 << 20),
                  p.mbrActive ? " active" : "", p.truncated ? " TRUNCATED" : "");
    std::string s = buf;
    if (!p.name.empty())
        s += " name=\"" + p.name + "\"";
    return s;
}

PartitionTable readPartitionTable(BlockDevice &dev)
{
    PartitionTable t;

    // Sector 0 as MBR (protective / hybrid / real). Always the first 512 bytes.
    uint8_t s0[512];
    MbrEntry mbr[4];
    bool haveMbr = dev.size() >= 512 && dev.readAt(0, s0, 512) && readMbr(s0, mbr);
    bool mbrHasEE = false, mbrHasOther = false;
    if (haveMbr)
        for (const MbrEntry &e : mbr) {
            if (e.type == 0xEE) mbrHasEE = true;
            else if (e.type != 0) mbrHasOther = true;
        }

    // A valid MBR with real entries and no protective (0xEE) one is an MBR disk, as for
    // Windows and Linux: a GPT left behind (the backup copy at the end of the disk survives
    // most re-partitioning, or an MBR was rewritten by hand) must not hide the new layout.
    const bool realMbr = haveMbr && !mbrHasEE && mbrHasOther;
    bool staleGpt = false;

    // 1) GPT, trying plausible LBA sizes.
    std::vector<uint32_t> sizes = {dev.sectorSize()};
    for (uint32_t s : {512u, 4096u})
        if (std::find(sizes.begin(), sizes.end(), s) == sizes.end())
            sizes.push_back(s);
    std::string primaryWhy;
    bool sawGptSignature = false;
    for (uint32_t ss : sizes) {
        if (dev.size() < uint64_t(ss) * 3)
            continue;
        GptHeader h;
        std::vector<Partition> parts;
        std::string why;
        GptStatus st = readGpt(dev, ss, 1, true, h, parts, why);
        bool fromBackup = false, lenient = false;
        if (st == GptStatus::Bad)
            sawGptSignature = true, primaryWhy = why;
        if (st != GptStatus::Ok) {
            // Backup header lives in the last LBA (only where the image is not truncated).
            GptHeader hb;
            std::string whyB;
            if (readGpt(dev, ss, dev.size() / ss - 1, true, hb, parts, whyB) == GptStatus::Ok) {
                h = hb;
                st = GptStatus::Ok;
                fromBackup = true;
            } else if (sawGptSignature &&
                       readGpt(dev, ss, 1, false, h, parts, why) == GptStatus::Ok) {
                st = GptStatus::Ok;
                lenient = true;
            }
        }
        if (st != GptStatus::Ok)
            continue;
        if (realMbr) {
            staleGpt = true;
            break;
        }

        t.scheme = PartScheme::Gpt;
        t.sectorSize = ss;
        t.parts = std::move(parts);
        t.gptFromBackup = fromBackup;
        if (fromBackup)
            t.warnings.push_back(primaryWhy.empty()
                                     ? std::string("primary GPT missing; backup GPT used")
                                     : "primary GPT damaged (" + primaryWhy + "); backup GPT used");
        if (lenient)
            t.warnings.push_back("primary GPT: " + why);
        if (!fromBackup) {
            // Cross-check the backup copy so the GUI can flag damage early.
            if (h.altLba >= dev.size() / ss) {
                t.warnings.push_back("backup GPT is beyond end of device (truncated image?)");
            } else {
                GptHeader hb;
                std::vector<Partition> pb;
                std::string whyB;
                GptStatus sb = readGpt(dev, ss, h.altLba, true, hb, pb, whyB);
                if (sb == GptStatus::NoSignature)
                    t.warnings.push_back("backup GPT missing at LBA " + std::to_string(h.altLba));
                else if (sb == GptStatus::Bad)
                    t.warnings.push_back("backup GPT damaged (" + whyB + ")");
            }
        }
        if (!haveMbr)
            t.warnings.push_back("GPT without a valid protective MBR");
        t.hybridMbr = haveMbr && mbrHasEE && mbrHasOther;
        return t;
    }
    if (staleGpt)
        t.warnings.push_back("a GPT is also present but ignored: the MBR has no protective (0xEE) entry");
    else if (sawGptSignature && !realMbr)
        t.warnings.push_back("GPT signature found but unusable (" + primaryWhy + ")");

    // 2) Apple Partition Map (PowerPC-era disks, some .dmg/.cdr images).
    if (parseApm(dev, t))
        return t;

    // 3) MBR.
    if (haveMbr) {
        t.scheme = PartScheme::Mbr;
        t.sectorSize = dev.sectorSize();
        if (mbrHasEE)
            t.warnings.push_back("protective MBR (0xEE) but no usable GPT");
        parseMbr(dev, t.sectorSize, mbr, t);
    }
    return t;
}

} // namespace hfs
