#include "source.h"

#include <algorithm>
#include <cstring>
#include <windows.h>

#include "partition.h"

namespace hfs {

namespace {

bool isDirectory(const std::wstring &p)
{
    const DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

std::string utf8(const std::wstring &w)
{
    if (w.empty())
        return std::string();
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), nullptr, 0, nullptr, nullptr);
    std::string s(size_t(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), int(w.size()), &s[0], n, nullptr, nullptr);
    return s;
}

Status encryptedUnsupported(const char *what)
{
    return Status::error(Err::Unsupported,
                         std::string(what) + " is encrypted: encrypted images are not supported "
                         "(on a Mac: hdiutil convert in.dmg -format UDRW -o out.dmg)");
}

// A partition table or an HFS+ volume header is really there (raw .dmg fallback).
bool looksLikeDisk(BlockDevice &d)
{
    if (d.size() < 4096)
        return false;
    const PartitionTable t = readPartitionTable(d);
    if (t.scheme != PartScheme::None && !t.parts.empty())
        return true;
    uint8_t b[2];
    return d.readAt(1024, b, 2) && b[0] == 'H' && (b[1] == '+' || b[1] == 'X');
}

// Sparse image / UDIF layer over `cur` (read-only). identityBytes: the result is a raw UDIF
// view of that many bytes (the caller may reopen it writable).
Status imageLayers(std::unique_ptr<BlockDevice> &cur, OpenedSource &out, uint64_t &identityBytes)
{
    identityBytes = 0;
    if (hasEncryptedImageSignature(*cur))
        return encryptedUnsupported("the disk image");
    if (hasSparseImageHeader(*cur)) {
        SparseImageInfo si;
        Status st = readSparseImage(*cur, si);
        if (!st)
            return st;
        out.layers.push_back("sparse image (" + std::to_string(si.bandsUsed) + " bands of " +
                             std::to_string(uint64_t(si.sectorsPerBand) * 512 >> 10) + " KiB)");
        cur.reset(new SparseImageDevice(std::move(cur), std::move(si)));
        out.readOnly = true;
        if (out.readOnlyWhy.empty())
            out.readOnlyWhy = "sparse images are read-only";
        return Status::success();
    }
    if (hasKolyTrailer(*cur)) {
        UdifInfo ui;
        Status st = readUdif(*cur, ui);
        if (!st && st.code != Err::Unsupported && looksLikeDisk(*cur)) {
            // Before stage 11 such files were read raw (uncompressed .dmg): keep that working
            // when the block table is damaged but the file starts like a disk.
            out.notes.push_back("UDIF block table unreadable (" + st.msg +
                                "): reading the file as a raw image");
            return Status::success();
        }
        if (!st)
            return st;
        out.layers.push_back("UDIF " + ui.formatName());
        if (ui.identityRaw()) {
            identityBytes = ui.sectorCount * 512;
            cur.reset(new SubrangeDevice(std::move(cur), 0, identityBytes, true));
        } else {
            cur.reset(new UdifDevice(std::move(cur), std::move(ui)));
            out.readOnly = true;
            if (out.readOnlyWhy.empty())
                out.readOnlyWhy = "compressed / sparse .dmg images are read-only";
        }
    }
    return Status::success();
}

} // namespace

Status openSourceDevice(std::unique_ptr<BlockDevice> dev, const SourceOptions &, OpenedSource &out)
{
    out = OpenedSource();
    uint64_t identityBytes = 0;
    Status st = imageLayers(dev, out, identityBytes);
    if (st)
        out.dev = std::move(dev);
    return st;
}

std::string describeLayers(const OpenedSource &s)
{
    std::string r;
    for (const std::string &l : s.layers)
        r += (r.empty() ? "" : " > ") + l;
    return r;
}

Status openSource(const std::wstring &path, const SourceOptions &opt, OpenedSource &out,
                  uint32_t *win32Error)
{
    out = OpenedSource();
    uint32_t err = 0;
    auto openFail = [&](uint32_t e) {
        if (win32Error)
            *win32Error = e;
        return Status::error(Err::Io, "cannot open " + utf8(path), e);
    };

    std::unique_ptr<BlockDevice> cur;
    const bool device = isDevicePath(path);
    if (device) {
        cur = openDevice(path, opt.writable, &err);
        if (!cur)
            return openFail(err);
    } else if (isDirectory(path)) {
        SparseBundleInfo bi;
        Status st = readSparseBundle(path, bi);
        if (!st)
            return st.code == Err::NotFound
                       ? Status::error(Err::Invalid, utf8(path) + " is a folder, not a .sparsebundle")
                       : st;
        if (bi.tokenEncrypted)
            return encryptedUnsupported("the sparse bundle");
        cur.reset(new SparseBundleDevice(path, bi));
        out.layers.push_back("sparse bundle (bands of " + std::to_string(bi.bandSize >> 20) + " MiB)");
        out.readOnly = true;
        out.readOnlyWhy = "sparse bundles are read-only";
    } else {
        cur = openImageFile(path, false, &err);
        if (!cur)
            return openFail(err);
    }

    // Image container layers (not on disks).
    const bool plainFile = !device && out.layers.empty();
    uint64_t identityBytes = 0;
    if (!device) {
        Status st = imageLayers(cur, out, identityBytes);
        if (!st)
            return st;
    }
    if (plainFile && opt.writable && out.layers.empty()) {
        cur = openImageFile(path, true, &err);
        if (!cur)
            return openFail(err);
    } else if (plainFile && opt.writable && identityBytes && out.layers.size() == 1) {
        // raw UDIF (UDRW): the file is the disk, writable in place
        cur = openImageFile(path, true, &err);
        if (!cur)
            return openFail(err);
        cur.reset(new SubrangeDevice(std::move(cur), 0, identityBytes, false));
    }
    out.dev = std::move(cur);
    return Status::success();
}

} // namespace hfs
