#pragma once
// HFS+ transparent compression ("decmpfs", AppleFSCompression; xnu bsd/sys/decmpfs.h).
//
// A compressed file has UF_COMPRESSED in its BSD owner flags, an (empty) data fork and the
// xattr "com.apple.decmpfs":
//     uint32 LE magic 'cmpf' | uint32 LE type | uint64 LE uncompressed size | payload
// Types handled:
//     1        payload = the file, uncompressed
//     3 / 4    zlib,  payload / resource fork
//     7 / 8    LZVN,  payload / resource fork
//     11 / 12  LZFSE, payload / resource fork
// In the resource fork the file is cut into 64 KiB chunks, each compressed separately:
//     type 4      a classic resource file; its first data resource ('cmpf') holds
//                 uint32 LE count, then count x (uint32 LE offset, uint32 LE size), offsets
//                 relative to the start of that resource's data
//     types 8/12  starts directly with (count + 1) uint32 LE offsets (first = table size)
// A stored chunk / payload that did not compress is kept raw behind a marker byte:
// zlib (b & 0x0F) == 0x0F, LZVN 0x06, LZFSE 0xFF.
// Other types (5 dataless, 9/10, 13/14 LZBITMAP, ...) -> Err::Unsupported.
#include <cstdint>
#include <memory>
#include <vector>

#include "stream.h"

namespace hfs {

constexpr uint32_t kDecmpfsMagic = 0x636D7066; // 'cmpf' read as LE uint32
constexpr size_t   kDecmpfsHeaderSize = 16;
constexpr uint32_t kDecmpfsChunkSize = 65536;

struct DecmpfsHeader
{
    uint32_t type = 0;
    uint64_t size = 0; // uncompressed
    bool parse(const uint8_t *p, size_t n); // false: too short or bad magic
};

bool decmpfsTypeSupported(uint32_t type);
bool decmpfsUsesResourceFork(uint32_t type);
const char *decmpfsTypeName(uint32_t type);

// Stream of the uncompressed file. `xattr` = value of com.apple.decmpfs, `rsrc` = the
// resource fork (needed for types 4/8/12, may be null otherwise). Structure errors in the
// header / chunk table -> error here; corrupt chunks -> error from read() of that range.
Status openDecmpfs(std::vector<uint8_t> xattr, StreamPtr rsrc, StreamPtr &out);

// Builds the xattr value and resource fork content for `data` compressed as `type`
// (synthetic test images, unit tests). Chunks that do not shrink are stored raw.
bool makeDecmpfs(uint32_t type, const std::vector<uint8_t> &data, std::vector<uint8_t> &xattr,
                 std::vector<uint8_t> &rsrc);

} // namespace hfs
