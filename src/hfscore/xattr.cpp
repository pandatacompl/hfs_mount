// Volume: extended attributes (attributes B-tree, TN1150 "Attributes File") and file data
// streams (decmpfs).
#include <algorithm>
#include <cstring>

#include "decmpfs.h"
#include "endian.h"
#include "volume.h"

namespace hfs {

namespace {

constexpr size_t kMaxAttrNameLen = 127;

// Key content (after keyLength): pad(2) fileID(4) startBlock(4) nameLen(2) name(2*n)
std::vector<uint8_t> attrKey(uint32_t fileID, uint32_t startBlock, const std::u16string &name)
{
    size_t n = std::min(name.size(), kMaxAttrNameLen);
    std::vector<uint8_t> k(12 + 2 * n);
    putBe16(k.data(), 0);
    putBe32(k.data() + 2, fileID);
    putBe32(k.data() + 6, startBlock);
    putBe16(k.data() + 10, uint16_t(n));
    for (size_t i = 0; i < n; ++i)
        putBe16(k.data() + 12 + 2 * i, uint16_t(name[i]));
    return k;
}

struct AttrKey
{
    uint32_t fileID = 0;
    uint32_t startBlock = 0;
    std::u16string name;
};

bool parseAttrKey(const BTree::Rec &r, AttrKey &k)
{
    if (r.keyLen < 12)
        return false;
    k.fileID = be32(r.key + 2);
    k.startBlock = be32(r.key + 6);
    size_t n = be16(r.key + 10);
    if (n > kMaxAttrNameLen || 12 + 2 * n > r.keyLen)
        return false;
    k.name.resize(n);
    for (size_t i = 0; i < n; ++i)
        k.name[i] = char16_t(be16(r.key + 12 + 2 * i));
    return true;
}

std::string narrow(const std::u16string &s)
{
    std::string r;
    for (char16_t c : s)
        r.push_back(c < 0x80 ? char(c) : '?');
    return r;
}

const std::u16string kDecmpfsName = u"com.apple.decmpfs";

} // namespace

Status Volume::findXattr(uint32_t fileID, const std::u16string &name, BTree::Iterator &it) const
{
    if (!m_attributes)
        return Status::error(Err::NotFound, "no attributes B-tree");
    if (name.empty() || name.size() > kMaxAttrNameLen)
        return Status::error(Err::NotFound, "bad attribute name length");
    std::vector<uint8_t> key = attrKey(fileID, 0, name);
    bool exact = false;
    Status st = m_attributes->search(key.data(), key.size(), it, exact);
    if (!st)
        return st;
    if (!exact)
        return Status::error(Err::NotFound, "no attribute " + narrow(name));
    return Status::success();
}

Status Volume::listXattrs(uint32_t fileID, std::vector<XattrInfo> &out) const
{
    out.clear();
    if (!m_attributes)
        return Status::success();
    std::vector<uint8_t> key = attrKey(fileID, 0, std::u16string());
    BTree::Iterator it;
    Status st = m_attributes->lowerBound(key.data(), key.size(), it);
    if (!st)
        return st;
    while (it.valid()) {
        AttrKey k;
        if (!parseAttrKey(it.rec(), k))
            return Status::error(Err::Corrupt, "attributes: malformed key");
        if (k.fileID != fileID)
            break;
        const BTree::Rec &r = it.rec();
        if (r.dataLen < 4)
            return Status::error(Err::Corrupt, "attributes: record without type");
        uint32_t type = be32(r.data);
        if (type == kAttrInlineData) {
            if (r.dataLen < 16 || 16 + uint64_t(be32(r.data + 12)) > r.dataLen)
                return Status::error(Err::Corrupt, "attributes: inline record size, " + narrow(k.name));
            out.push_back(XattrInfo{k.name, type, be32(r.data + 12)});
        } else if (type == kAttrForkData) {
            if (r.dataLen < 88)
                return Status::error(Err::Corrupt, "attributes: fork record too short, " + narrow(k.name));
            ForkData fd;
            fd.parse(r.data + 8);
            out.push_back(XattrInfo{k.name, type, fd.logicalSize});
        } else if (type != kAttrExtents) {
            return Status::error(Err::Corrupt, "attributes: unknown record type " +
                                                   std::to_string(type) + ", " + narrow(k.name));
        }
        st = it.next();
        if (!st)
            return st;
    }
    return Status::success();
}

Status Volume::openXattr(uint32_t fileID, const std::u16string &name, StreamPtr &out) const
{
    BTree::Iterator it;
    Status st = findXattr(fileID, name, it);
    if (!st)
        return st;
    const BTree::Rec &r = it.rec();
    if (r.dataLen < 4)
        return Status::error(Err::Corrupt, "attributes: record without type");
    uint32_t type = be32(r.data);
    if (type == kAttrInlineData) {
        if (r.dataLen < 16 || 16 + uint64_t(be32(r.data + 12)) > r.dataLen)
            return Status::error(Err::Corrupt, "attributes: inline record size, " + narrow(name));
        out = std::make_shared<MemoryStream>(
            std::vector<uint8_t>(r.data + 16, r.data + 16 + be32(r.data + 12)));
        return Status::success();
    }
    if (type != kAttrForkData)
        return Status::error(Err::Corrupt, "attributes: unexpected record type " +
                                               std::to_string(type) + " for " + narrow(name));
    if (r.dataLen < 88)
        return Status::error(Err::Corrupt, "attributes: fork record too short");
    ForkData fd;
    fd.parse(r.data + 8);

    // First 8 extents in the fork record, the rest in kAttrExtents records keyed by the
    // starting allocation block (like the extents overflow file, but in this tree).
    std::vector<ExtentDescriptor> ext;
    uint64_t blocks = 0;
    auto add = [&](uint32_t start, uint32_t count) -> Status {
        if (!count)
            return Status::success();
        if (uint64_t(start) + count > m_vh.totalBlocks)
            return Status::error(Err::Corrupt, "attribute " + narrow(name) + ": extent beyond volume");
        ext.push_back(ExtentDescriptor{start, count});
        blocks += count;
        return Status::success();
    };
    for (const auto &e : fd.extents) {
        if (!e.blockCount)
            break;
        st = add(e.startBlock, e.blockCount);
        if (!st)
            return st;
    }
    while (blocks < fd.totalBlocks) {
        std::vector<uint8_t> key = attrKey(fileID, uint32_t(blocks), name);
        BTree::Iterator ei;
        bool exact = false;
        st = m_attributes->search(key.data(), key.size(), ei, exact);
        if (!st)
            return st;
        const BTree::Rec &er = ei.rec();
        if (!exact || er.dataLen < 72 || be32(er.data) != kAttrExtents)
            return Status::error(Err::Corrupt, "attribute " + narrow(name) +
                                                   ": missing extents record at block " +
                                                   std::to_string(blocks));
        uint64_t before = blocks;
        for (int i = 0; i < 8; ++i) {
            st = add(be32(er.data + 8 + 8 * i), be32(er.data + 12 + 8 * i));
            if (!st)
                return st;
        }
        if (blocks == before)
            return Status::error(Err::Corrupt, "attribute " + narrow(name) + ": empty extents record");
    }
    if (fd.logicalSize > blocks * m_vh.blockSize)
        return Status::error(Err::Corrupt, "attribute " + narrow(name) + ": size exceeds extents");
    out = std::make_shared<ForkStream>(
        std::make_shared<Fork>(m_dev, m_offset, m_vh.blockSize, fd.logicalSize, std::move(ext)));
    return Status::success();
}

Status Volume::readXattr(uint32_t fileID, const std::u16string &name, std::vector<uint8_t> &out,
                         uint64_t maxSize) const
{
    StreamPtr s;
    Status st = openXattr(fileID, name, s);
    if (!st)
        return st;
    return readAll(*s, out, maxSize);
}

Status Volume::openResource(const CatalogEntry &file, StreamPtr &out) const
{
    std::shared_ptr<Fork> f;
    Status st = openFork(file, ForkType::Resource, f);
    if (!st)
        return st;
    out = std::make_shared<ForkStream>(std::move(f));
    return Status::success();
}

Status Volume::openData(const CatalogEntry &file, StreamPtr &out, DataInfo *info) const
{
    if (info)
        *info = DataInfo();
    if (file.isCompressed() && !file.folder) {
        std::vector<uint8_t> x;
        Status st = readXattr(file.cnid, kDecmpfsName, x, 1 << 20);
        if (st) {
            StreamPtr rsrc;
            DecmpfsHeader h;
            if (h.parse(x.data(), x.size()) && decmpfsUsesResourceFork(h.type)) {
                st = openResource(file, rsrc);
                if (!st)
                    return st;
            }
            st = openDecmpfs(std::move(x), std::move(rsrc), out);
            if (!st)
                return Status::error(st.code, "file " + std::to_string(file.cnid) + ": " + st.msg,
                                     st.win32);
            if (info) {
                info->compressed = true;
                info->decmpfsType = h.type;
            }
            return Status::success();
        }
        if (st.code != Err::NotFound)
            return st;
        // UF_COMPRESSED without the xattr: show the data fork as is.
    }
    std::shared_ptr<Fork> f;
    Status st = openFork(file, ForkType::Data, f);
    if (!st)
        return st;
    out = std::make_shared<ForkStream>(std::move(f));
    return Status::success();
}

} // namespace hfs
