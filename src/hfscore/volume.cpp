#include "volume.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "endian.h"
#include "unicode.h"

namespace hfs {

namespace {

constexpr uint16_t kSigHfsPlus = 0x482B; // 'H+'
constexpr uint16_t kSigHfsx    = 0x4858; // 'HX'
constexpr size_t   kMaxNameLen = 255;

bool headerLooksValid(const VolumeHeader &vh, std::string &why)
{
    if (!((vh.signature == kSigHfsPlus && vh.version == 4) ||
          (vh.signature == kSigHfsx && vh.version == 5))) {
        why = "no H+/HX signature";
        return false;
    }
    if (vh.blockSize < 512 || (vh.blockSize & (vh.blockSize - 1))) {
        why = "bad blockSize";
        return false;
    }
    if (vh.totalBlocks == 0 || vh.freeBlocks > vh.totalBlocks) {
        why = "bad totalBlocks/freeBlocks";
        return false;
    }
    if (vh.catalogFile.logicalSize == 0 || vh.extentsFile.logicalSize == 0) {
        why = "no catalog/extents file";
        return false;
    }
    return true;
}

// Decodes a big-endian UTF-16 name (n units) into dst.
inline void decodeName(const uint8_t *p, size_t n, char16_t *dst)
{
    for (size_t i = 0; i < n; ++i)
        dst[i] = char16_t(be16(p + 2 * i));
}

} // namespace

int compareCatalogKeys(bool binary, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    // content: parentID(4) nameLength(2) name(2*n). Malformed keys sort by bytes, never crash.
    if (alen < 6 || blen < 6) {
        int c = std::memcmp(a, b, std::min(alen, blen));
        return c ? c : (alen < blen ? -1 : alen > blen ? 1 : 0);
    }
    uint32_t pa = be32(a), pb = be32(b);
    if (pa != pb)
        return pa < pb ? -1 : 1;
    size_t na = std::min<size_t>(be16(a + 4), std::min((alen - 6) / 2, kMaxNameLen));
    size_t nb = std::min<size_t>(be16(b + 4), std::min((blen - 6) / 2, kMaxNameLen));
    char16_t sa[kMaxNameLen], sb[kMaxNameLen];
    decodeName(a + 6, na, sa);
    decodeName(b + 6, nb, sb);
    return binary ? compareBinary(sa, na, sb, nb) : compareCaseFold(sa, na, sb, nb);
}

int compareExtentKeys(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    // content: forkType(1) pad(1) fileID(4) startBlock(4)
    if (alen < 10 || blen < 10) {
        int c = std::memcmp(a, b, std::min(alen, blen));
        return c ? c : (alen < blen ? -1 : alen > blen ? 1 : 0);
    }
    uint32_t fa = be32(a + 2), fb = be32(b + 2);
    if (fa != fb)
        return fa < fb ? -1 : 1;
    if (a[0] != b[0])
        return a[0] < b[0] ? -1 : 1;
    uint32_t sa = be32(a + 6), sb = be32(b + 6);
    return sa < sb ? -1 : sa > sb ? 1 : 0;
}

int compareAttrKeys(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen)
{
    // content: pad(2) fileID(4) startBlock(4) nameLen(2) name(2*n)   (xnu hfs_attrkeycompare)
    if (alen < 12 || blen < 12) {
        int c = std::memcmp(a, b, std::min(alen, blen));
        return c ? c : (alen < blen ? -1 : alen > blen ? 1 : 0);
    }
    uint32_t fa = be32(a + 2), fb = be32(b + 2);
    if (fa != fb)
        return fa < fb ? -1 : 1;
    size_t na = std::min<size_t>(be16(a + 10), (alen - 12) / 2);
    size_t nb = std::min<size_t>(be16(b + 10), (blen - 12) / 2);
    for (size_t i = 0; i < std::min(na, nb); ++i) {
        uint16_t ca = be16(a + 12 + 2 * i), cb = be16(b + 12 + 2 * i);
        if (ca != cb)
            return ca < cb ? -1 : 1;
    }
    if (na != nb)
        return na < nb ? -1 : 1;
    uint32_t sa = be32(a + 6), sb = be32(b + 6);
    return sa < sb ? -1 : sa > sb ? 1 : 0;
}

namespace {

bool hasNonAscii(const std::u16string &s)
{
    for (char16_t c : s)
        if (c >= 0x80)
            return true;
    return false;
}

std::u16string asciiName(const char *s)
{
    std::u16string r;
    while (*s)
        r.push_back(char16_t(uint8_t(*s++)));
    return r;
}

} // namespace

// ---------------------------------------------------------------- CatalogEntry

uint32_t CatalogEntry::fileType() const { return be32(userInfo + 0); }
uint32_t CatalogEntry::creator() const { return be32(userInfo + 4); }
uint16_t CatalogEntry::finderFlags() const { return be16(userInfo + 8); }

// ---------------------------------------------------------------- names

std::u16string posixToCatalogName(std::u16string s)
{
    for (auto &c : s)
        if (c == u':')
            c = u'/';
    return s;
}

std::u16string catalogToPosixName(std::u16string s)
{
    for (auto &c : s)
        if (c == u'/')
            c = u':';
    return s;
}

const std::u16string &privateDataFolderName()
{
    static const std::u16string n = std::u16string(4, u'\0') + u"HFS+ Private Data";
    return n;
}

const std::u16string &privateDirDataFolderName()
{
    static const std::u16string n = u".HFS+ Private Directory Data\r";
    return n;
}

// ---------------------------------------------------------------- open

Status Volume::open(BlockDevice &dev, uint64_t offset, std::unique_ptr<Volume> &out,
                    const VolumeOptions &opt)
{
    std::unique_ptr<Volume> v(new Volume(dev, offset));
    Status st = v->init(opt);
    if (!st)
        return st;
    out = std::move(v);
    return Status::success();
}

Status Volume::loadHeader(const VolumeOptions &opt)
{
    uint8_t h[512];
    std::string why;
    if (!m_dev.readAt(m_offset + 1024, h, sizeof h))
        return Status::error(Err::Io, "cannot read volume header", m_dev.lastError());
    m_vh.parse(h);
    if (headerLooksValid(m_vh, why))
        return Status::success();

    // Primary header damaged: alternate header is 1024 bytes before the end of the volume.
    uint64_t area = opt.areaSize;
    if (!area && m_dev.size() > m_offset)
        area = m_dev.size() - m_offset;
    std::string primaryWhy = why;
    if (area >= 2048 && m_dev.readAt(m_offset + area - 1024, h, sizeof h)) {
        VolumeHeader alt;
        alt.parse(h);
        if (headerLooksValid(alt, why)) {
            m_vh = alt;
            m_usedAlternate = true;
            m_notes.push_back("primary volume header invalid (" + primaryWhy +
                              "), using alternate header");
            return Status::success();
        }
    }
    return Status::error(Err::Corrupt, "volume header: " + primaryWhy +
                                           " (alternate header unusable too)");
}

Status Volume::init(const VolumeOptions &opt)
{
    Status st = loadHeader(opt);
    if (!st)
        return st;

    uint64_t volBytes = uint64_t(m_vh.totalBlocks) * m_vh.blockSize;
    if (m_offset + volBytes > m_dev.size()) {
        char b[160];
        std::snprintf(b, sizeof b, "volume (%llu bytes) extends beyond the device end "
                                   "(truncated image?)", (unsigned long long)volBytes);
        m_notes.push_back(b);
    }
    // Journaled volumes: on-disk metadata may be stale while the journal is not empty. Callers
    // check with assessVolume() and open the Volume over a CowBlockDevice with the journal
    // applied (journal.h).

    // Extents overflow file: its own extents never overflow.
    std::shared_ptr<Fork> f;
    st = openFork(kExtentsFileID, ForkType::Data, m_vh.extentsFile, f);
    if (!st)
        return Status::error(st.code, "extents file: " + st.msg, st.win32);
    st = BTree::open(f, compareExtentKeys, "extents", m_extents, opt.extentsCacheNodes);
    if (!st)
        return st;

    st = openFork(kCatalogFileID, ForkType::Data, m_vh.catalogFile, f);
    if (!st)
        return Status::error(st.code, "catalog file: " + st.msg, st.win32);
    st = BTree::open(
        f,
        [this](const uint8_t *a, size_t al, const uint8_t *b, size_t bl) {
            return compareCatalogKeys(m_binaryCompare, a, al, b, bl);
        },
        "catalog", m_catalog, opt.catalogCacheNodes);
    if (!st)
        return st;
    uint8_t kct = m_catalog->header().keyCompareType;
    if (isHfsx()) {
        m_binaryCompare = kct == kHFSBinaryCompare;
        if (kct != kHFSBinaryCompare && kct != kHFSCaseFolding) {
            char b[96];
            std::snprintf(b, sizeof b, "HFSX catalog keyCompareType 0x%02X unknown, using case folding", kct);
            m_notes.push_back(b);
        }
    }
    // HFS+ ('H+'): always case-insensitive, keyCompareType is ignored (TN1150).

    if (m_vh.attributesFile.logicalSize) {
        st = openAttributes(opt);
        if (!st)
            m_notes.push_back("attributes B-tree unusable: " + describe(st));
    }

    CatalogEntry root;
    st = getByCnid(kRootFolderID, root);
    if (!st)
        return Status::error(st.code, "root folder: " + st.msg, st.win32);
    if (!root.folder || root.parentID != kRootParentID)
        return Status::error(Err::Corrupt, "root folder record is not a folder under CNID 1");
    m_volumeName = root.name;

    CatalogEntry e;
    if (lookupExact(kRootFolderID, privateDataFolderName(), e).ok() && e.folder)
        m_privDataID = e.cnid;
    if (lookupExact(kRootFolderID, privateDirDataFolderName(), e).ok() && e.folder)
        m_privDirID = e.cnid;
    return Status::success();
}

Status Volume::openAttributes(const VolumeOptions &opt)
{
    m_attributes.reset();
    std::shared_ptr<Fork> f;
    Status st = openFork(kAttributesFileID, ForkType::Data, m_vh.attributesFile, f);
    if (st)
        st = BTree::open(f, compareAttrKeys, "attributes", m_attributes, opt.attributesCacheNodes);
    if (!st)
        m_attributes.reset();
    return st;
}

// ---------------------------------------------------------------- forks

Status Volume::collectExtents(uint32_t fileID, ForkType type, const ForkData &fd,
                              std::vector<ExtentDescriptor> &out) const
{
    out.clear();
    uint64_t blocks = 0;
    auto add = [&](const ExtentDescriptor &e) -> Status {
        if (e.blockCount == 0)
            return Status::success();
        if (uint64_t(e.startBlock) + e.blockCount > m_vh.totalBlocks) {
            char b[128];
            std::snprintf(b, sizeof b, "file %u extent [%u,+%u) beyond totalBlocks %u", fileID,
                          e.startBlock, e.blockCount, m_vh.totalBlocks);
            return Status::error(Err::Corrupt, b);
        }
        out.push_back(e);
        blocks += e.blockCount;
        return Status::success();
    };
    for (const auto &e : fd.extents) {
        if (e.blockCount == 0)
            break;
        Status st = add(e);
        if (!st)
            return st;
    }
    if (blocks < fd.totalBlocks) {
        if (fileID == kExtentsFileID || !m_extents) {
            return Status::error(Err::Corrupt, "extents file needs overflow extents");
        }
        while (blocks < fd.totalBlocks) {
            uint8_t key[10];
            key[0] = uint8_t(type);
            key[1] = 0;
            putBe32(key + 2, fileID);
            putBe32(key + 6, uint32_t(blocks));
            BTree::Iterator it;
            bool exact = false;
            Status st = m_extents->search(key, sizeof key, it, exact);
            if (!st)
                return st;
            if (!exact || it.rec().dataLen < 64) {
                char b[128];
                std::snprintf(b, sizeof b, "file %u fork %u: no extents overflow record at block %llu",
                              fileID, unsigned(type), (unsigned long long)blocks);
                return Status::error(Err::Corrupt, b);
            }
            uint64_t before = blocks;
            for (int i = 0; i < 8; ++i) {
                ExtentDescriptor e;
                e.startBlock = be32(it.rec().data + i * 8);
                e.blockCount = be32(it.rec().data + i * 8 + 4);
                if (e.blockCount == 0)
                    break;
                st = add(e);
                if (!st)
                    return st;
            }
            if (blocks == before)
                return Status::error(Err::Corrupt, "empty extents overflow record");
        }
    }
    if (uint64_t(fd.logicalSize) > blocks * m_vh.blockSize) {
        char b[160];
        std::snprintf(b, sizeof b, "file %u fork %u: logical size %llu exceeds allocated %llu",
                      fileID, unsigned(type), (unsigned long long)fd.logicalSize,
                      (unsigned long long)(blocks * m_vh.blockSize));
        return Status::error(Err::Corrupt, b);
    }
    return Status::success();
}

Status Volume::openFork(uint32_t fileID, ForkType type, const ForkData &fd,
                        std::shared_ptr<Fork> &out) const
{
    std::vector<ExtentDescriptor> ext;
    Status st = collectExtents(fileID, type, fd, ext);
    if (!st)
        return st;
    out = std::make_shared<Fork>(m_dev, m_offset, m_vh.blockSize, fd.logicalSize, std::move(ext));
    return Status::success();
}

Status Volume::openFork(const CatalogEntry &file, ForkType type, std::shared_ptr<Fork> &out) const
{
    if (file.folder)
        return Status::error(Err::IsDir, "folders have no forks");
    return openFork(file.cnid, type, type == ForkType::Data ? file.dataFork : file.resourceFork, out);
}

Status Volume::readFile(const CatalogEntry &file, ForkType type, uint64_t offset, void *buf,
                        size_t len, size_t *got) const
{
    if (got)
        *got = 0;
    std::shared_ptr<Fork> f;
    Status st = openFork(file, type, f);
    if (!st)
        return st;
    if (offset >= f->size())
        return Status::success();
    size_t n = size_t(std::min<uint64_t>(len, f->size() - offset));
    st = f->read(offset, buf, n);
    if (st && got)
        *got = n;
    return st;
}

Status Volume::readSymlink(const CatalogEntry &link, std::string &target) const
{
    if (!link.isSymlink())
        return Status::error(Err::Invalid, "not a symlink");
    if (link.dataFork.logicalSize > 65536)
        return Status::error(Err::Corrupt, "symlink target too long");
    target.assign(size_t(link.dataFork.logicalSize), '\0');
    size_t got = 0;
    Status st = readFile(link, ForkType::Data, 0, &target[0], target.size(), &got);
    target.resize(got);
    return st;
}

// ---------------------------------------------------------------- catalog

std::vector<uint8_t> Volume::catalogKey(uint32_t parentID, const std::u16string &name) const
{
    size_t n = std::min(name.size(), kMaxNameLen);
    std::vector<uint8_t> k(6 + 2 * n);
    putBe32(k.data(), parentID);
    putBe16(k.data() + 4, uint16_t(n));
    for (size_t i = 0; i < n; ++i)
        putBe16(k.data() + 6 + 2 * i, uint16_t(name[i]));
    return k;
}

Status Volume::parseCatalogRecord(const BTree::Rec &r, CatalogEntry &e, bool &isEntry) const
{
    isEntry = false;
    if (r.keyLen < 6)
        return Status::error(Err::Corrupt, "catalog key too short");
    size_t nlen = be16(r.key + 4);
    if (nlen > kMaxNameLen || 6 + 2 * nlen > r.keyLen)
        return Status::error(Err::Corrupt, "catalog key name length " + std::to_string(nlen));
    if (r.dataLen < 2)
        return Status::error(Err::Corrupt, "catalog record without type");
    int16_t type = int16_t(be16(r.data));
    if (type == kRecFolderThread || type == kRecFileThread)
        return Status::success();
    if (type != kRecFolder && type != kRecFile)
        return Status::error(Err::Corrupt, "unknown catalog record type " + std::to_string(type));

    const uint8_t *d = r.data;
    const bool folder = type == kRecFolder;
    if (r.dataLen < (folder ? 88u : 248u))
        return Status::error(Err::Corrupt, "catalog record too short");
    e = CatalogEntry();
    e.folder = folder;
    e.parentID = be32(r.key);
    e.name.resize(nlen);
    for (size_t i = 0; i < nlen; ++i)
        e.name[i] = char16_t(be16(r.key + 6 + 2 * i));
    e.flags = be16(d + 2);
    e.valence = folder ? be32(d + 4) : 0;
    e.cnid = be32(d + 8);
    e.createDate = be32(d + 12);
    e.contentModDate = be32(d + 16);
    e.attributeModDate = be32(d + 20);
    e.accessDate = be32(d + 24);
    e.backupDate = be32(d + 28);
    e.bsd.ownerID = be32(d + 32);
    e.bsd.groupID = be32(d + 36);
    e.bsd.adminFlags = d[40];
    e.bsd.ownerFlags = d[41];
    e.bsd.fileMode = be16(d + 42);
    e.bsd.special = be32(d + 44);
    std::memcpy(e.userInfo, d + 48, 16);
    std::memcpy(e.finderInfo, d + 64, 16);
    e.textEncoding = be32(d + 80);
    if (folder) {
        e.folderCount = be32(d + 84);
    } else {
        e.dataFork.parse(d + 88);
        e.resourceFork.parse(d + 168);
    }
    if (e.cnid < kRootFolderID)
        return Status::error(Err::Corrupt, "catalog record with CNID " + std::to_string(e.cnid));
    isEntry = true;
    return Status::success();
}

Status Volume::lookupExact(uint32_t parentID, const std::u16string &name, CatalogEntry &out) const
{
    if (name.empty() || name.size() > kMaxNameLen)
        return Status::error(Err::NotFound, "bad name length");
    std::vector<uint8_t> key = catalogKey(parentID, name);
    BTree::Iterator it;
    bool exact = false;
    Status st = m_catalog->search(key.data(), key.size(), it, exact);
    if (!st)
        return st;
    if (!exact)
        return Status::error(Err::NotFound, "");
    bool isEntry = false;
    st = parseCatalogRecord(it.rec(), out, isEntry);
    if (!st)
        return st;
    if (!isEntry)
        return Status::error(Err::Corrupt, "thread record under a non-empty name");
    return Status::success();
}

Status Volume::getByCnid(uint32_t cnid, CatalogEntry &out) const
{
    std::vector<uint8_t> key = catalogKey(cnid, std::u16string());
    BTree::Iterator it;
    bool exact = false;
    Status st = m_catalog->search(key.data(), key.size(), it, exact);
    if (!st)
        return st;
    if (!exact)
        return Status::error(Err::NotFound, "no thread record for CNID " + std::to_string(cnid));
    const BTree::Rec &r = it.rec();
    if (r.dataLen < 10)
        return Status::error(Err::Corrupt, "thread record too short");
    int16_t type = int16_t(be16(r.data));
    if (type != kRecFolderThread && type != kRecFileThread)
        return Status::error(Err::Corrupt, "record under (CNID, \"\") is not a thread");
    uint32_t parent = be32(r.data + 4);
    size_t nlen = be16(r.data + 8);
    if (nlen > kMaxNameLen || 10 + 2 * nlen > r.dataLen)
        return Status::error(Err::Corrupt, "thread record name length");
    std::u16string name(nlen, u'\0');
    for (size_t i = 0; i < nlen; ++i)
        name[i] = char16_t(be16(r.data + 10 + 2 * i));
    st = lookupExact(parent, name, out);
    if (st.code == Err::NotFound)
        return Status::error(Err::Corrupt, "thread of CNID " + std::to_string(cnid) +
                                               " points to a missing record");
    if (!st)
        return st;
    if (out.cnid != cnid || out.folder != (type == kRecFolderThread))
        return Status::error(Err::Corrupt, "thread/record mismatch for CNID " + std::to_string(cnid));
    return Status::success();
}

Status Volume::listDir(uint32_t folderID, const std::u16string *after,
                       const std::function<bool(const CatalogEntry &)> &cb) const
{
    std::vector<uint8_t> key = catalogKey(folderID, after ? *after : std::u16string());
    BTree::Iterator it;
    bool exact = false;
    Status st = m_catalog->search(key.data(), key.size(), it, exact);
    if (!st)
        return st;
    if (!exact || (after && !after->empty())) {
        st = it.next();
        if (!st)
            return st;
    }
    CatalogEntry e;
    while (it.valid()) {
        const BTree::Rec &r = it.rec();
        if (r.keyLen < 4 || be32(r.key) != folderID)
            break;
        bool isEntry = false;
        st = parseCatalogRecord(r, e, isEntry);
        if (!st)
            return st;
        if (isEntry && !cb(e))
            return Status::success();
        st = it.next();
        if (!st)
            return st;
    }
    return Status::success();
}

Status Volume::lookup(uint32_t parentID, const std::u16string &name, CatalogEntry &out) const
{
    if (name.empty() || name.size() > kMaxNameLen)
        return Status::error(Err::NotFound, "bad name length");
    std::u16string d = decomposeApple(name);
    Status st = d.size() <= kMaxNameLen ? lookupExact(parentID, d, out)
                                        : Status::error(Err::NotFound, "");
    if (st.code != Err::NotFound || !hasNonAscii(name))
        return st;
    // Non-canonical names on disk (other implementations): compare decomposed forms.
    bool found = false;
    Status ls = listDir(parentID, nullptr, [&](const CatalogEntry &e) {
        if (hasNonAscii(e.name) && compareNames(m_binaryCompare, decomposeApple(e.name), d) == 0) {
            out = e;
            found = true;
            return false;
        }
        return true;
    });
    if (!ls)
        return ls;
    return found ? Status::success() : st;
}

Status Volume::resolvePath(const std::vector<std::u16string> &components, CatalogEntry &out) const
{
    CatalogEntry cur;
    Status st = getByCnid(kRootFolderID, cur);
    if (!st)
        return st;
    for (size_t i = 0; i < components.size(); ++i) {
        if (!cur.folder)
            return Status::error(Err::NotDir, "");
        CatalogEntry next;
        st = lookup(cur.cnid, components[i], next);
        if (!st)
            return st;
        // Intermediate directory hard links are traversed transparently.
        if (next.isDirHardLink() && i + 1 < components.size()) {
            CatalogEntry target;
            st = resolveHardLink(next, target);
            if (!st)
                return st;
            next = target;
        }
        cur = next;
    }
    out = cur;
    return Status::success();
}

Status Volume::resolveHardLink(const CatalogEntry &link, CatalogEntry &target) const
{
    char num[16];
    std::snprintf(num, sizeof num, "%u", link.bsd.special);
    Status st;
    if (link.isFileHardLink()) {
        if (!m_privDataID)
            return Status::error(Err::Corrupt, "hard link but no HFS+ Private Data folder");
        st = lookupExact(m_privDataID, asciiName("iNode") + asciiName(num), target);
        if (st && target.folder)
            return Status::error(Err::Corrupt, "hard link inode is a folder");
    } else if (link.isDirHardLink()) {
        if (!m_privDirID)
            return Status::error(Err::Corrupt, "directory hard link but no private directory folder");
        st = lookupExact(m_privDirID, asciiName("dir_") + asciiName(num), target);
        if (st && !target.folder)
            return Status::error(Err::Corrupt, "directory hard link target is not a folder");
    } else {
        return Status::error(Err::Invalid, "not a hard link");
    }
    if (st.code == Err::NotFound)
        return Status::error(Err::Corrupt, std::string("hard link target ") + num + " missing");
    return st;
}

} // namespace hfs
