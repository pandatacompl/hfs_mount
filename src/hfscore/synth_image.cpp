#include "synth_image.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <windows.h>

#include "codecs.h"
#include "crc32.h"
#include "endian.h"
#include "format.h"
#include "hfs_format.h"
#include "partition.h"
#include "plist.h"
#include "volume.h"
#include "volume_write.h"

namespace hfs {
namespace synth {

namespace {

struct Rng
{
    uint64_t s;
    explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ull + 0x1234567) {}
    uint64_t next()
    {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        return s;
    }
    void fill(uint8_t *p, size_t n)
    {
        for (size_t i = 0; i < n; ++i)
            p[i] = uint8_t(next() >> 24);
    }
};

bool allZero(const uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; ++i)
        if (p[i])
            return false;
    return true;
}

} // namespace

std::vector<uint8_t> testData(size_t n, uint32_t seed, bool compressible)
{
    std::vector<uint8_t> v(n);
    Rng r(seed);
    if (!compressible) {
        r.fill(v.data(), n);
        return v;
    }
    static const char *words[] = {"alpha ", "beta ", "gamma ", "HFS+ ", "volume ", "journal ",
                                  "catalog ", "extent ", "\n", "0123456789 "};
    size_t i = 0;
    while (i < n) {
        const char *w = words[r.next() % 10];
        for (const char *p = w; *p && i < n; ++p)
            v[i++] = uint8_t(*p);
    }
    return v;
}

Status makeHfsVolume(uint64_t bytes, const std::vector<File> &files, std::vector<uint8_t> &out,
                     const std::u16string &name)
{
    MemoryBlockDevice dev(std::vector<uint8_t>(size_t(bytes), 0));
    FormatOptions fo;
    fo.name = name;
    fo.createTime = 3800000000u;
    fo.tzOffsetSec = 0;
    fo.volumeUuid = 0x1122334455667788ull;
    Status st = formatVolume(dev, 0, bytes, fo);
    if (!st)
        return st;
    std::unique_ptr<VolumeWriter> w;
    VolumeWriter::Options wo;
    if (!(st = VolumeWriter::open(dev, 0, wo, w)))
        return st;
    for (const File &f : files) {
        uint32_t parent = kRootFolderID;
        for (size_t i = 0; i + 1 < f.path.size(); ++i) {
            CatalogEntry e;
            if (w->volume().lookup(parent, f.path[i], e).ok()) {
                parent = e.cnid;
                continue;
            }
            if (!(st = w->createFolder(parent, f.path[i], e)))
                return st;
            parent = e.cnid;
        }
        CatalogEntry fe;
        if (!(st = w->createFile(parent, f.path.back(), fe)))
            return st;
        if (!f.data.empty() && !(st = w->write(fe.cnid, 0, f.data.data(), f.data.size())))
            return st;
        if (!(st = w->closeFile(fe.cnid)))
            return st;
    }
    if (!(st = w->close()))
        return st;
    w.reset();
    out = std::move(dev.data());
    return Status::success();
}

// ---------------------------------------------------------------------------------------------
// GPT

std::vector<uint8_t> makeGptDisk(const std::vector<GptPart> &parts)
{
    const uint64_t ss = 512;
    uint64_t lba = 40;
    std::vector<std::pair<uint64_t, uint64_t>> ranges;
    for (const GptPart &p : parts) {
        const uint64_t n = (p.data.size() + 4095) / 4096 * 8;
        ranges.push_back({lba, lba + n - 1});
        lba += n;
    }
    const uint64_t total = lba + 40;
    std::vector<uint8_t> d(size_t(total * ss), 0);
    // protective MBR
    uint8_t *m = &d[446];
    m[4] = 0xEE;
    putLe32(m + 8, 1);
    putLe32(m + 12, uint32_t(std::min<uint64_t>(total - 1, 0xFFFFFFFFull)));
    d[510] = 0x55;
    d[511] = 0xAA;
    std::vector<uint8_t> entries(128 * 128, 0);
    Rng r(7);
    for (size_t i = 0; i < parts.size(); ++i) {
        uint8_t *e = &entries[i * 128];
        Guid t;
        Guid::parse(parts[i].typeGuid, t);
        std::memcpy(e, t.b, 16);
        r.fill(e + 16, 16);
        putLe64(e + 32, ranges[i].first);
        putLe64(e + 40, ranges[i].second);
        for (size_t k = 0; k < parts[i].name.size() && k < 36; ++k)
            putLe16(e + 56 + k * 2, uint16_t(parts[i].name[k]));
        std::memcpy(&d[size_t(ranges[i].first * ss)], parts[i].data.data(), parts[i].data.size());
    }
    const uint32_t ecrc = crc32(entries.data(), entries.size());
    auto header = [&](uint64_t my, uint64_t alt, uint64_t entLba) {
        uint8_t *h = &d[size_t(my * ss)];
        std::memcpy(h, "EFI PART", 8);
        putLe32(h + 8, 0x00010000);
        putLe32(h + 12, 92);
        putLe64(h + 24, my);
        putLe64(h + 32, alt);
        putLe64(h + 40, 34);
        putLe64(h + 48, total - 34);
        r.fill(h + 56, 16);
        putLe64(h + 72, entLba);
        putLe32(h + 80, 128);
        putLe32(h + 84, 128);
        putLe32(h + 88, ecrc);
        putLe32(h + 16, 0);
        putLe32(h + 16, crc32(h, 92));
        std::memcpy(&d[size_t(entLba * ss)], entries.data(), entries.size());
    };
    header(1, total - 1, 2);
    header(total - 1, 1, total - 33);
    return d;
}

// ---------------------------------------------------------------------------------------------
// UDIF

Status makeUdif(const std::vector<uint8_t> &disk, UdifCodec codec, uint32_t chunkSectors,
                bool resourceFork, std::vector<uint8_t> &out)
{
    if (disk.size() % 512 || !chunkSectors)
        return Status::error(Err::Invalid, "disk size not a multiple of 512");
    const uint64_t sectors = disk.size() / 512;
    out.clear();
    std::vector<uint8_t> table; // mish entries
    uint32_t nEntries = 0;
    auto entry = [&](uint32_t type, uint64_t sec, uint64_t cnt, uint64_t off, uint64_t len) {
        uint8_t e[40] = {};
        putBe32(e, type);
        putBe64(e + 8, sec);
        putBe64(e + 16, cnt);
        putBe64(e + 24, off);
        putBe64(e + 32, len);
        table.insert(table.end(), e, e + 40);
        ++nEntries;
    };
    for (uint64_t s = 0; s < sectors; s += chunkSectors) {
        const uint64_t n = std::min<uint64_t>(chunkSectors, sectors - s);
        const uint8_t *p = disk.data() + s * 512;
        const size_t len = size_t(n * 512);
        if (codec == UdifCodec::Raw) {
            entry(1, s, n, out.size(), len);
            out.insert(out.end(), p, p + len);
            continue;
        }
        if (allZero(p, len)) {
            entry(s % (2ull * chunkSectors) ? 0 : 2, s, n, out.size(), 0); // both zero kinds
            continue;
        }
        std::vector<uint8_t> c;
        uint32_t type = 0;
        Codec k = Codec::Zlib;
        switch (codec) {
        case UdifCodec::Zlib: k = Codec::Zlib; type = 0x80000005; break;
        case UdifCodec::Bzip2: k = Codec::Bzip2; type = 0x80000006; break;
        case UdifCodec::Lzfse: k = Codec::Lzfse; type = 0x80000007; break;
        case UdifCodec::Adc: k = Codec::Adc; type = 0x80000004; break;
        case UdifCodec::Raw: break;
        }
        if (!compress(k, p, len, c) || c.size() >= len) {
            entry(1, s, n, out.size(), len); // incompressible: raw, as hdiutil does
            out.insert(out.end(), p, p + len);
        } else {
            entry(type, s, n, out.size(), c.size());
            out.insert(out.end(), c.begin(), c.end());
        }
    }
    entry(0x7FFFFFFE, sectors, 0, out.size(), 0); // a comment entry, ignored
    entry(0xFFFFFFFF, sectors, 0, out.size(), 0);
    const uint64_t dataForkLen = out.size();

    std::vector<uint8_t> mish(204, 0);
    std::memcpy(mish.data(), "mish", 4);
    putBe32(&mish[4], 1);
    putBe64(&mish[8], 0);
    putBe64(&mish[16], sectors);
    putBe64(&mish[24], 0);
    putBe32(&mish[32], 0x208);
    putBe32(&mish[36], nEntries);
    putBe32(&mish[200], nEntries);
    mish.insert(mish.end(), table.begin(), table.end());

    uint64_t xmlOff = 0, xmlLen = 0, rsrcOff = 0, rsrcLen = 0;
    if (!resourceFork) {
        const std::string x =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
            "<plist version=\"1.0\">\n<dict>\n\t<key>resource-fork</key>\n\t<dict>\n\t\t<key>blkx</key>\n\t\t<array>\n"
            "\t\t\t<dict>\n\t\t\t\t<key>Attributes</key>\n\t\t\t\t<string>0x0050</string>\n"
            "\t\t\t\t<key>CFName</key>\n\t\t\t\t<string>whole disk (synthetic : 0)</string>\n"
            "\t\t\t\t<key>Data</key>\n\t\t\t\t<data>\n" +
            base64Encode(mish.data(), mish.size(), 52) +
            "\n\t\t\t\t</data>\n\t\t\t\t<key>ID</key>\n\t\t\t\t<string>0</string>\n"
            "\t\t\t\t<key>Name</key>\n\t\t\t\t<string>whole disk (synthetic : 0)</string>\n\t\t\t</dict>\n"
            "\t\t</array>\n\t\t<key>plst</key>\n\t\t<array/>\n\t</dict>\n</dict>\n</plist>\n";
        xmlOff = out.size();
        xmlLen = x.size();
        out.insert(out.end(), x.begin(), x.end());
    } else {
        // classic resource fork: header, data (len + mish), map with one 'blkx' resource
        std::vector<uint8_t> rf(256, 0);
        const uint32_t dataOff = 256;
        uint8_t len4[4];
        putBe32(len4, uint32_t(mish.size()));
        rf.insert(rf.end(), len4, len4 + 4);
        rf.insert(rf.end(), mish.begin(), mish.end());
        const uint32_t dataLen = uint32_t(rf.size() - dataOff);
        const uint32_t mapOff = uint32_t(rf.size());
        std::vector<uint8_t> map(28, 0);
        putBe16(&map[24], 28);                 // type list
        std::vector<uint8_t> tl(2 + 8 + 12, 0);
        putBe16(&tl[0], 0);                    // 1 type
        std::memcpy(&tl[2], "blkx", 4);
        putBe16(&tl[6], 0);                    // 1 resource
        putBe16(&tl[8], 10);                   // reference list at type list + 10
        putBe16(&tl[10], 0);                   // id
        putBe16(&tl[12], 0);                   // name at names + 0
        tl[14] = 0x50;
        // data offset 0 (3 bytes) already zero
        const std::string nm = "whole disk";
        std::vector<uint8_t> names;
        names.push_back(uint8_t(nm.size()));
        names.insert(names.end(), nm.begin(), nm.end());
        putBe16(&map[26], uint16_t(28 + tl.size()));
        map.insert(map.end(), tl.begin(), tl.end());
        map.insert(map.end(), names.begin(), names.end());
        rf.insert(rf.end(), map.begin(), map.end());
        putBe32(&rf[0], dataOff);
        putBe32(&rf[4], mapOff);
        putBe32(&rf[8], dataLen);
        putBe32(&rf[12], uint32_t(map.size()));
        rsrcOff = out.size();
        rsrcLen = rf.size();
        out.insert(out.end(), rf.begin(), rf.end());
    }
    uint8_t k[512] = {};
    std::memcpy(k, "koly", 4);
    putBe32(k + 4, 4);
    putBe32(k + 8, 512);
    putBe32(k + 12, 1);
    putBe64(k + 24, 0);
    putBe64(k + 32, dataForkLen);
    putBe64(k + 40, rsrcOff);
    putBe64(k + 48, rsrcLen);
    putBe32(k + 56, 1);
    putBe32(k + 60, 1);
    Rng(3).fill(k + 64, 16);
    putBe64(k + 216, xmlOff);
    putBe64(k + 224, xmlLen);
    putBe32(k + 488, 1);
    putBe64(k + 492, sectors);
    out.insert(out.end(), k, k + 512);
    return Status::success();
}

// ---------------------------------------------------------------------------------------------
// sparse image / bundle

std::vector<uint8_t> makeSparseImage(const std::vector<uint8_t> &disk, uint32_t spb)
{
    const uint64_t bandBytes = uint64_t(spb) * 512;
    const uint64_t sectors = (disk.size() + 511) / 512;
    const uint64_t bands = (sectors + spb - 1) / spb;
    std::vector<uint8_t> out(4096, 0);
    std::memcpy(out.data(), "sprs", 4);
    putBe32(&out[4], 3);
    putBe32(&out[8], spb);
    putBe32(&out[12], 1);
    putBe32(&out[16], uint32_t(sectors));
    putBe64(&out[28], sectors); // as hdiutil writes it (64-bit copy)
    size_t slot = 0;
    for (uint64_t b = bands; b-- > 0;) {
        const uint64_t at = b * bandBytes;
        const size_t n = size_t(std::min<uint64_t>(bandBytes, disk.size() - at));
        if (allZero(disk.data() + at, n))
            continue;
        putBe32(&out[64 + slot * 4], uint32_t(b + 1));
        ++slot;
        const size_t base = out.size();
        out.resize(base + size_t(bandBytes), 0);
        std::memcpy(&out[base], disk.data() + at, n);
    }
    return out;
}

Status makeSparseBundle(const std::wstring &dir, const std::vector<uint8_t> &bandData,
                        uint64_t bandSize, uint64_t logicalSize)
{
    if (!CreateDirectoryW(dir.c_str(), nullptr) || !CreateDirectoryW((dir + L"\\bands").c_str(), nullptr))
        return Status::error(Err::Io, "cannot create the bundle folders", GetLastError());
    auto writeFile = [](const std::wstring &p, const void *d, size_t n) {
        HANDLE h = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE)
            return false;
        DWORD put = 0;
        const bool ok = n == 0 || (WriteFile(h, d, DWORD(n), &put, nullptr) && put == n);
        CloseHandle(h);
        return ok;
    };
    const std::string plist =
        "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
        "<plist version=\"1.0\">\n<dict>\n\t<key>CFBundleInfoDictionaryVersion</key>\n\t<string>6.0</string>\n"
        "\t<key>band-size</key>\n\t<integer>" + std::to_string(bandSize) + "</integer>\n"
        "\t<key>bundle-backingstore-version</key>\n\t<integer>1</integer>\n"
        "\t<key>diskimage-bundle-type</key>\n\t<string>com.apple.diskimage.sparsebundle</string>\n"
        "\t<key>size</key>\n\t<integer>" + std::to_string(logicalSize) + "</integer>\n</dict>\n</plist>\n";
    if (!writeFile(dir + L"\\Info.plist", plist.data(), plist.size()) ||
        !writeFile(dir + L"\\Info.bckup", plist.data(), plist.size()) ||
        !writeFile(dir + L"\\token", nullptr, 0))
        return Status::error(Err::Io, "cannot write the bundle files", GetLastError());
    const uint64_t bands = (bandData.size() + bandSize - 1) / bandSize;
    for (uint64_t b = 0; b < bands; ++b) {
        const uint64_t at = b * bandSize;
        size_t n = size_t(std::min<uint64_t>(bandSize, bandData.size() - at));
        if (allZero(bandData.data() + at, n))
            continue;
        if (b + 1 == bands)
            while (n > 0 && bandData[size_t(at + n - 1)] == 0)
                --n;
        wchar_t name[40];
        swprintf(name, 40, L"\\bands\\%llx", (unsigned long long)b);
        if (!writeFile(dir + name, bandData.data() + at, n))
            return Status::error(Err::Io, "cannot write a band", GetLastError());
    }
    return Status::success();
}

} // namespace synth
} // namespace hfs
