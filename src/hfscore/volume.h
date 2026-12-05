#pragma once
// Read-only HFS+/HFSX volume: volume header (primary / alternate), extents overflow,
// catalog, attributes B-tree, fork reading, path resolution, file/dir hard link targets.
//
// Names at this API are catalog names (UTF-16, as stored: Apple NFD, '/' where POSIX shows
// ':'). lookup() accepts any normalization form; converting to/from Windows names (NFC,
// forbidden characters) is the mount layer's job.
//
// Thread-safety: all const methods may be called concurrently.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "block_device.h"
#include "btree.h"
#include "fork.h"
#include "hfs_format.h"
#include "status.h"
#include "stream.h"

namespace hfs {

// Attributes B-tree record types
enum : uint32_t { kAttrInlineData = 0x10, kAttrForkData = 0x20, kAttrExtents = 0x30 };

struct XattrInfo
{
    std::u16string name;     // as stored (UTF-16 of the UTF-8 name)
    uint32_t       recordType = 0; // kAttrInlineData / kAttrForkData
    uint64_t       size = 0;
};

// Data stream of a file as applications see it.
struct DataInfo
{
    bool     compressed = false; // UF_COMPRESSED with a usable com.apple.decmpfs
    uint32_t decmpfsType = 0;
};

struct BsdInfo
{
    uint32_t ownerID = 0;
    uint32_t groupID = 0;
    uint8_t  adminFlags = 0;
    uint8_t  ownerFlags = 0;
    uint16_t fileMode = 0; // S_IFMT bits + permissions
    uint32_t special = 0;  // iNodeNum (hard link file) / linkCount (inode) / rawDevice
};

struct CatalogEntry
{
    bool          folder = false;
    uint32_t      cnid = 0;
    uint32_t      parentID = 0;
    std::u16string name; // catalog name from the key
    uint16_t      flags = 0;
    uint32_t      valence = 0;     // folders: number of direct children
    uint32_t      folderCount = 0; // folders with kHasFolderCount: number of subfolders
    uint32_t      createDate = 0, contentModDate = 0, attributeModDate = 0, accessDate = 0,
                  backupDate = 0;
    BsdInfo       bsd;
    uint8_t       userInfo[16] = {};   // FileInfo / FolderInfo
    uint8_t       finderInfo[16] = {}; // ExtendedFileInfo / ExtendedFolderInfo
    uint32_t      textEncoding = 0;
    ForkData      dataFork;     // files only
    ForkData      resourceFork; // files only

    uint32_t fileType() const;   // FileInfo.fileType (files)
    uint32_t creator() const;    // FileInfo.fileCreator (files)
    uint16_t finderFlags() const;
    bool isSymlink() const { return !folder && fileType() == kSymLinkFileType && creator() == kSymLinkCreator; }
    bool isFileHardLink() const { return !folder && fileType() == kHardLinkFileType && creator() == kHfsPlusCreator; }
    bool isDirHardLink() const { return !folder && fileType() == kDirHardLinkType && creator() == kDirHardLinkCreator; }
    bool isCompressed() const { return (bsd.ownerFlags & kUfCompressed) != 0; }
};

struct VolumeOptions
{
    // Size of the partition/device area holding the volume (0 = up to the device end).
    // Used to locate the alternate volume header when the primary one is damaged.
    uint64_t areaSize = 0;
    size_t   catalogCacheNodes = 1024;
    size_t   extentsCacheNodes = 128;
    size_t   attributesCacheNodes = 256;
};

class Volume
{
public:
    static Status open(BlockDevice &dev, uint64_t offset, std::unique_ptr<Volume> &out,
                       const VolumeOptions &opt = VolumeOptions());

    const VolumeHeader &header() const { return m_vh; }
    uint64_t offset() const { return m_offset; }
    bool usedAlternateHeader() const { return m_usedAlternate; }
    bool isHfsx() const { return m_vh.isHfsx(); }
    // Name comparison rule from the catalog header: HFSX + 0xBC -> binary (case-sensitive).
    bool caseSensitive() const { return m_binaryCompare; }
    const std::u16string &volumeName() const { return m_volumeName; }
    const std::vector<std::string> &notes() const { return m_notes; }

    const BTree &catalog() const { return *m_catalog; }
    const BTree &extentsTree() const { return *m_extents; }
    const BTree *attributesTree() const { return m_attributes.get(); }

    // Catalog
    Status getByCnid(uint32_t cnid, CatalogEntry &out) const;
    // Exact key lookup (name must be in on-disk form, e.g. Apple NFD).
    Status lookupExact(uint32_t parentID, const std::u16string &name, CatalogEntry &out) const;
    // Lookup by a name in any normalization form: decomposes it (Apple NFD) and searches the
    // key; for non-ASCII names that miss, scans the directory comparing decomposed names
    // (tolerates names that other implementations stored non-canonically).
    Status lookup(uint32_t parentID, const std::u16string &name, CatalogEntry &out) const;
    // Children of a folder in catalog order. `after` (optional) = resume after this catalog
    // name. Callback returns false to stop.
    Status listDir(uint32_t folderID, const std::u16string *after,
                   const std::function<bool(const CatalogEntry &)> &cb) const;
    // Resolves components from the root (names in any normalization form).
    Status resolvePath(const std::vector<std::u16string> &components, CatalogEntry &out) const;

    // Hard links: target inode file (iNode<N> in the private data folder) or target folder
    // (dir_<N> in the private directory data folder). Entries that are not links -> Invalid.
    Status resolveHardLink(const CatalogEntry &link, CatalogEntry &target) const;
    // CNIDs of the hidden metadata folders (0 if absent).
    uint32_t privateDataFolder() const { return m_privDataID; }
    uint32_t privateDirDataFolder() const { return m_privDirID; }

    // Forks
    Status openFork(uint32_t fileID, ForkType type, const ForkData &fd, std::shared_ptr<Fork> &out) const;
    Status openFork(const CatalogEntry &file, ForkType type, std::shared_ptr<Fork> &out) const;
    // Reads up to len bytes at offset of the fork (clamped to logical size); *got = bytes read.
    Status readFile(const CatalogEntry &file, ForkType type, uint64_t offset, void *buf,
                    size_t len, size_t *got) const;
    // Symlink target (data fork, UTF-8 POSIX path).
    Status readSymlink(const CatalogEntry &link, std::string &target) const;

    // File contents: decmpfs-decompressed for UF_COMPRESSED files, else the data fork.
    // Pass the object itself (hard link target). A compressed file without a decmpfs xattr
    // falls back to the data fork (info->compressed = false).
    Status openData(const CatalogEntry &file, StreamPtr &out, DataInfo *info = nullptr) const;
    // Resource fork as a stream (empty stream if none).
    Status openResource(const CatalogEntry &file, StreamPtr &out) const;

    // Extended attributes (attributes B-tree). No attributes B-tree -> empty list / NotFound.
    Status listXattrs(uint32_t fileID, std::vector<XattrInfo> &out) const;
    Status openXattr(uint32_t fileID, const std::u16string &name, StreamPtr &out) const;
    Status readXattr(uint32_t fileID, const std::u16string &name, std::vector<uint8_t> &out,
                     uint64_t maxSize = 64ull << 20) const;

    // Raw device access for the volume (journal, diagnostics).
    BlockDevice &device() const { return m_dev; }

private:
    friend class VolumeWriter; // write path (volume_write.h) updates header and trees in place
    Volume(BlockDevice &dev, uint64_t offset) : m_dev(dev), m_offset(offset) {}
    Status init(const VolumeOptions &opt);
    Status loadHeader(const VolumeOptions &opt);
    // (Re)opens the attributes B-tree from m_vh.attributesFile (also after the writer created it).
    Status openAttributes(const VolumeOptions &opt);
    Status collectExtents(uint32_t fileID, ForkType type, const ForkData &fd,
                          std::vector<ExtentDescriptor> &out) const;
    Status parseCatalogRecord(const BTree::Rec &r, CatalogEntry &e, bool &isEntry) const;
    std::vector<uint8_t> catalogKey(uint32_t parentID, const std::u16string &name) const;
    Status findXattr(uint32_t fileID, const std::u16string &name, BTree::Iterator &it) const;

    BlockDevice &m_dev;
    uint64_t     m_offset;
    VolumeHeader m_vh;
    bool         m_usedAlternate = false;
    bool         m_binaryCompare = false;
    std::unique_ptr<BTree> m_extents, m_catalog, m_attributes;
    std::u16string m_volumeName;
    uint32_t     m_privDataID = 0, m_privDirID = 0;
    std::vector<std::string> m_notes;
};

// Key comparison of the three B-trees (key content after keyLength; malformed keys sort by
// bytes, never crash). binary: HFSX with kHFSBinaryCompare, else case folding (TN1150).
int compareCatalogKeys(bool binary, const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);
int compareExtentKeys(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);
int compareAttrKeys(const uint8_t *a, size_t alen, const uint8_t *b, size_t blen);

// POSIX name <-> catalog name (':' <-> '/').
std::u16string posixToCatalogName(std::u16string s);
std::u16string catalogToPosixName(std::u16string s);

// Names of the hidden metadata folders in the root.
const std::u16string &privateDataFolderName();    // "\0\0\0\0HFS+ Private Data"
const std::u16string &privateDirDataFolderName(); // ".HFS+ Private Directory Data\r"

} // namespace hfs
