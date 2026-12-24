#pragma once
// Read-only consistency check of a whole volume: what the write path can break (stage 6) and
// what the repair (stage 12, repair.h) fixes, sized to agree with fsck.hfsplus -fn. Used by
// the unit tests after every write / repair scenario and by `pandata-hfsmount check`. Not a full
// fsck_hfs (no Unicode normalization checks, directory hard links only traversed).
//
//   - catalog / extents / attributes B-trees: structure (BTree::verify: key order, index keys
//     equal to their child's first key, leaf chain, header counts); node map = nodes in use,
//     no map bit past the last node; unused nodes zeroed
//   - volume header: primary readable (else opened from the alternate), alternate matches;
//     clump sizes as fsck_hfs accepts them (clumpOk); special file totalBlocks = extents
//   - extent records: slots after the first empty one are zero
//   - names: not empty, valid UTF-16; BSD file type valid for the record (modeTypeOk)
//   - every file/folder record has a matching thread record and vice versa
//   - folder valence = children; HFSX folderCount (kHasFolderCount) = subfolders
//   - volume header fileCount / folderCount / nextCatalogID
//   - allocation: every extent of every fork (in-record, overflow records, attribute forks,
//     metadata files, header / alternate header blocks) is marked in the bitmap, no block is
//     used twice, nothing else is marked, freeBlocks = unmarked blocks
//   - extents overflow / attribute records of objects that do not exist (orphans)
//   - fork logical size <= allocated size
//   - file hard links (stage 8): every link has its inode (iNode<n> in the private data
//     folder), inode link count = links, no inode without links, link chain (kHasLinkChain:
//     first link in the inode, prev/next in the links) visits exactly the inode's links;
//     kHasLinkChain only on links and inodes (directory links and the private folder aside)
//   - kHasAttributes set exactly on objects that have attribute records
#include <cstdint>
#include <string>
#include <vector>

#include "volume.h"

namespace hfs {

struct ConsistencyReport
{
    std::vector<std::string> problems; // first 50 (problemCount has all)
    uint64_t problemCount = 0;
    uint64_t files = 0, folders = 0, threads = 0;
    uint64_t usedBlocks = 0;      // computed from the catalog
    uint64_t bitmapUsed = 0;      // marked in the bitmap
    uint64_t overflowRecords = 0; // extents overflow records of user files
    uint64_t xattrRecords = 0;
    uint64_t hardLinks = 0, inodes = 0; // file hard link records / their inodes

    bool ok() const { return problemCount == 0; }
    void add(const std::string &p);
};

// Never writes. Err only if the check itself could not run (unreadable trees); findings are
// in the report.
Status checkConsistency(const Volume &vol, ConsistencyReport &out);

} // namespace hfs
