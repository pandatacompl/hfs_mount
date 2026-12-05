#include "hfs_format.h"

#include <cstdio>
#include <ctime>

#include "endian.h"
#include "status.h"

namespace hfs {

void ForkData::parse(const uint8_t *p)
{
    logicalSize = be64(p + 0);
    clumpSize = be32(p + 8);
    totalBlocks = be32(p + 12);
    for (int i = 0; i < 8; ++i) {
        extents[i].startBlock = be32(p + 16 + i * 8);
        extents[i].blockCount = be32(p + 20 + i * 8);
    }
}

uint32_t macNow()
{
    return uint32_t(int64_t(std::time(nullptr)) + kMacToUnixEpoch);
}

void ForkData::serialize(uint8_t *p) const
{
    putBe64(p + 0, logicalSize);
    putBe32(p + 8, clumpSize);
    putBe32(p + 12, totalBlocks);
    for (int i = 0; i < 8; ++i) {
        putBe32(p + 16 + i * 8, extents[i].startBlock);
        putBe32(p + 20 + i * 8, extents[i].blockCount);
    }
}

void BTreeHeader::serialize(uint8_t *p) const
{
    putBe16(p + 0, treeDepth);
    putBe32(p + 2, rootNode);
    putBe32(p + 6, leafRecords);
    putBe32(p + 10, firstLeafNode);
    putBe32(p + 14, lastLeafNode);
    putBe16(p + 18, nodeSize);
    putBe16(p + 20, maxKeyLength);
    putBe32(p + 22, totalNodes);
    putBe32(p + 26, freeNodes);
    putBe32(p + 32, clumpSize);
    p[36] = btreeType;
    p[37] = keyCompareType;
    putBe32(p + 38, attributes);
}

void VolumeHeader::serialize(uint8_t *p) const
{
    putBe16(p + 0, signature);
    putBe16(p + 2, version);
    putBe32(p + 4, attributes);
    putBe32(p + 8, lastMountedVersion);
    putBe32(p + 12, journalInfoBlock);
    putBe32(p + 16, createDate);
    putBe32(p + 20, modifyDate);
    putBe32(p + 24, backupDate);
    putBe32(p + 28, checkedDate);
    putBe32(p + 32, fileCount);
    putBe32(p + 36, folderCount);
    putBe32(p + 40, blockSize);
    putBe32(p + 44, totalBlocks);
    putBe32(p + 48, freeBlocks);
    putBe32(p + 52, nextAllocation);
    putBe32(p + 56, rsrcClumpSize);
    putBe32(p + 60, dataClumpSize);
    putBe32(p + 64, nextCatalogID);
    putBe32(p + 68, writeCount);
    putBe64(p + 72, encodingsBitmap);
    for (int i = 0; i < 8; ++i)
        putBe32(p + 80 + i * 4, finderInfo[i]);
    allocationFile.serialize(p + 112);
    extentsFile.serialize(p + 192);
    catalogFile.serialize(p + 272);
    attributesFile.serialize(p + 352);
    startupFile.serialize(p + 432);
}

void BTreeHeader::parse(const uint8_t *p)
{
    treeDepth = be16(p + 0);
    rootNode = be32(p + 2);
    leafRecords = be32(p + 6);
    firstLeafNode = be32(p + 10);
    lastLeafNode = be32(p + 14);
    nodeSize = be16(p + 18);
    maxKeyLength = be16(p + 20);
    totalNodes = be32(p + 22);
    freeNodes = be32(p + 26);
    clumpSize = be32(p + 32);
    btreeType = p[36];
    keyCompareType = p[37];
    attributes = be32(p + 38);
}

void VolumeHeader::parse(const uint8_t *p)
{
    signature = be16(p + 0);
    version = be16(p + 2);
    attributes = be32(p + 4);
    lastMountedVersion = be32(p + 8);
    journalInfoBlock = be32(p + 12);
    createDate = be32(p + 16);
    modifyDate = be32(p + 20);
    backupDate = be32(p + 24);
    checkedDate = be32(p + 28);
    fileCount = be32(p + 32);
    folderCount = be32(p + 36);
    blockSize = be32(p + 40);
    totalBlocks = be32(p + 44);
    freeBlocks = be32(p + 48);
    nextAllocation = be32(p + 52);
    rsrcClumpSize = be32(p + 56);
    dataClumpSize = be32(p + 60);
    nextCatalogID = be32(p + 64);
    writeCount = be32(p + 68);
    encodingsBitmap = be64(p + 72);
    for (int i = 0; i < 8; ++i)
        finderInfo[i] = be32(p + 80 + i * 4);
    allocationFile.parse(p + 112);
    extentsFile.parse(p + 192);
    catalogFile.parse(p + 272);
    attributesFile.parse(p + 352);
    startupFile.parse(p + 432);
}

const char *errName(Err e)
{
    switch (e) {
    case Err::Ok:          return "ok";
    case Err::Io:          return "I/O error";
    case Err::Corrupt:     return "corrupt";
    case Err::NotFound:    return "not found";
    case Err::NotDir:      return "not a directory";
    case Err::IsDir:       return "is a directory";
    case Err::Invalid:     return "invalid argument";
    case Err::Unsupported: return "unsupported";
    case Err::Exists:      return "already exists";
    case Err::NotEmpty:    return "folder not empty";
    case Err::NoSpace:     return "no space";
    case Err::Denied:      return "not permitted";
    }
    return "?";
}

std::string describe(const Status &s)
{
    if (s.ok())
        return "ok";
    std::string r = errName(s.code);
    if (!s.msg.empty())
        r += ": " + s.msg;
    if (s.win32) {
        char b[32];
        std::snprintf(b, sizeof b, " (win32 %u)", s.win32);
        r += b;
    }
    return r;
}

} // namespace hfs
