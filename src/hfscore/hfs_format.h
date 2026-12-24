#pragma once
// HFS+ on-disk structures (TN1150 / xnu hfs_format.h), decoded to host order.
#include <cstdint>
#include <string>

namespace hfs {

// Reserved catalog node IDs
enum : uint32_t {
    kRootParentID       = 1,
    kRootFolderID       = 2,
    kExtentsFileID      = 3,
    kCatalogFileID      = 4,
    kBadBlockFileID     = 5,
    kAllocationFileID   = 6,
    kStartupFileID      = 7,
    kAttributesFileID   = 8,
    kRepairCatalogFileID = 14,
    kBogusExtentFileID  = 15,
    kFirstUserCatalogNodeID = 16,
};

enum class ForkType : uint8_t { Data = 0x00, Resource = 0xFF };

struct ExtentDescriptor
{
    uint32_t startBlock = 0;
    uint32_t blockCount = 0;
};

struct ForkData
{
    uint64_t         logicalSize = 0;
    uint32_t         clumpSize = 0;
    uint32_t         totalBlocks = 0;
    ExtentDescriptor extents[8];

    void parse(const uint8_t *p); // 80 bytes
    void serialize(uint8_t *p) const;
};

// Catalog record types
enum : int16_t {
    kRecFolder       = 1,
    kRecFile         = 2,
    kRecFolderThread = 3,
    kRecFileThread   = 4,
};

// Catalog file/folder flags
enum : uint16_t {
    kFileLocked      = 0x0001,
    kThreadExists    = 0x0002,
    kHasAttributes   = 0x0004,
    kHasSecurity     = 0x0008,
    kHasFolderCount  = 0x0010,
    kHasLinkChain    = 0x0020,
    kHasChildLink    = 0x0040,
    kHasDateAdded    = 0x0080,
};

// BSD flags (ownerFlags / adminFlags)
enum : uint8_t {
    kUfNoDump     = 0x01,
    kUfImmutable  = 0x02,
    kUfAppend     = 0x04,
    kUfOpaque     = 0x08,
    kUfCompressed = 0x20,
    kUfHidden     = 0x80,
    kSfArchived   = 0x01, // adminFlags
    kSfImmutable  = 0x02,
    kSfAppend     = 0x04,
};

// Finder flags (FileInfo/FolderInfo.finderFlags)
enum : uint16_t {
    kFinderIsInvisible = 0x4000,
    kFinderIsAlias     = 0x8000,
    kFinderHasCustomIcon = 0x0400,
    kFinderNameLocked  = 0x1000,
    kFinderHasBeenInited = 0x0100,
};

constexpr uint32_t fourcc(char a, char b, char c, char d)
{
    return (uint32_t(uint8_t(a)) << 24) | (uint32_t(uint8_t(b)) << 16) |
           (uint32_t(uint8_t(c)) << 8) | uint32_t(uint8_t(d));
}
constexpr uint32_t kHardLinkFileType = fourcc('h', 'l', 'n', 'k');
constexpr uint32_t kHfsPlusCreator   = fourcc('h', 'f', 's', '+');
constexpr uint32_t kMacsCreator      = fourcc('M', 'A', 'C', 'S'); // directory hard links ('fdrp')
constexpr uint32_t kSymLinkFileType  = fourcc('s', 'l', 'n', 'k');
constexpr uint32_t kSymLinkCreator   = fourcc('r', 'h', 'a', 'p');
constexpr uint32_t kDirHardLinkType  = fourcc('f', 'd', 'r', 'p');
constexpr uint32_t kDirHardLinkCreator = fourcc('M', 'A', 'C', 'S');

// Seconds between 1904-01-01 (HFS epoch) and 1970-01-01.
constexpr int64_t kMacToUnixEpoch = 2082844800;
inline int64_t macToUnix(uint32_t mac) { return int64_t(mac) - kMacToUnixEpoch; }

// B-tree
enum : int8_t { kNodeLeaf = -1, kNodeIndex = 0, kNodeHeader = 1, kNodeMap = 2 };
enum : uint32_t {
    kBTBadCloseMask           = 0x00000001,
    kBTBigKeysMask            = 0x00000002,
    kBTVariableIndexKeysMask  = 0x00000004,
};
enum : uint8_t { kHFSCaseFolding = 0xCF, kHFSBinaryCompare = 0xBC };

struct BTreeHeader
{
    uint16_t treeDepth = 0;
    uint32_t rootNode = 0;
    uint32_t leafRecords = 0;
    uint32_t firstLeafNode = 0;
    uint32_t lastLeafNode = 0;
    uint16_t nodeSize = 0;
    uint16_t maxKeyLength = 0;
    uint32_t totalNodes = 0;
    uint32_t freeNodes = 0;
    uint32_t clumpSize = 0;
    uint8_t  btreeType = 0;
    uint8_t  keyCompareType = 0;
    uint32_t attributes = 0;

    void parse(const uint8_t *p); // header record, 106 bytes
    // Writes the fields above into a header record; reserved bytes are left untouched.
    void serialize(uint8_t *p) const;
};

struct VolumeHeader
{
    uint16_t signature = 0;
    uint16_t version = 0;
    uint32_t attributes = 0;
    uint32_t lastMountedVersion = 0;
    uint32_t journalInfoBlock = 0;
    uint32_t createDate = 0;   // local time (!), others are GMT
    uint32_t modifyDate = 0;
    uint32_t backupDate = 0;
    uint32_t checkedDate = 0;
    uint32_t fileCount = 0;
    uint32_t folderCount = 0;
    uint32_t blockSize = 0;
    uint32_t totalBlocks = 0;
    uint32_t freeBlocks = 0;
    uint32_t nextAllocation = 0;
    uint32_t rsrcClumpSize = 0;
    uint32_t dataClumpSize = 0;
    uint32_t nextCatalogID = 0;
    uint32_t writeCount = 0;
    uint64_t encodingsBitmap = 0;
    uint32_t finderInfo[8] = {};
    ForkData allocationFile;
    ForkData extentsFile;
    ForkData catalogFile;
    ForkData attributesFile;
    ForkData startupFile;

    void parse(const uint8_t *p); // 512 bytes
    // Writes every field (all 512 bytes are defined by TN1150).
    void serialize(uint8_t *p) const;
    bool isHfsx() const { return signature == 0x4858; }
};

// lastMountedVersion values. xnu resets (empties) the journal of a journaled volume whose
// lastMountedVersion is not 'HFSJ' - the volume was written by something that does not
// journal. pandata-hfsmount stamps kHfsMountUnjournaled while it writes without a journal (stage 6).
constexpr uint32_t kMountVersionHfsJ = 0x4846534A;  // 'HFSJ' macOS, journaled
constexpr uint32_t kMountVersion10   = 0x31302E30;  // '10.0' macOS, not journaled
constexpr uint32_t kMountVersionFsck = 0x6673636B;  // 'fsck'
constexpr uint32_t kHfsMountUnjournaled = 0x48574E30; // 'HWN0' pandata-hfsmount (Windows), no journal
// 'HWR0': pandata-hfsmount repair (stage 12) is writing; stays if it is interrupted. Together with the
// cleared unmounted bit and the inconsistent bit it makes every checker treat the volume as
// damaged; our repair refuses it until the repair backup is restored.
constexpr uint32_t kHfsMountRepairing = 0x48575230;

// Clump sizes as fsck_hfs accepts them (probed on fsck.hfsplus 540.1): the volume header
// defaults (rsrcClumpSize, dataClumpSize) a block multiple in 1..1 MiB; a special file's
// clumpSize a block multiple, 0 allowed, at most a quarter of the volume.
constexpr uint64_t kMaxDefaultClump = 1u << 20;
inline bool clumpOk(uint32_t v, uint32_t blockSize, bool specialFile, uint32_t totalBlocks)
{
    if (!blockSize || v % blockSize)
        return false;
    if (specialFile)
        return v <= uint64_t(totalBlocks) * blockSize / 4;
    return v && v <= kMaxDefaultClump;
}

// Catalog record sizes (record data, after the key)
constexpr size_t kFolderRecordSize = 88;
constexpr size_t kFileRecordSize   = 248;

// BSD file types (fileMode & S_IFMT)
enum : uint16_t {
    kModeTypeMask = 0170000,
    kModeFifo     = 0010000,
    kModeChar     = 0020000,
    kModeDir      = 0040000,
    kModeBlock    = 0060000,
    kModeFile     = 0100000,
    kModeSymlink  = 0120000,
    kModeSocket   = 0140000,
    kModeWhiteout = 0160000,
};

// BSD file type valid for a catalog record (fsck_hfs "Invalid BSD file type"); 0 = no BSD info.
inline bool modeTypeOk(uint16_t mode, bool folder)
{
    const uint16_t t = mode & kModeTypeMask;
    if (folder)
        return t == 0 || t == kModeDir;
    return t == 0 || t == kModeFifo || t == kModeChar || t == kModeBlock || t == kModeFile || t == kModeSymlink ||
           t == kModeSocket || t == kModeWhiteout;
}

// Seconds since 1904-01-01 GMT, now.
uint32_t macNow();

} // namespace hfs
