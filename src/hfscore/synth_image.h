#pragma once
// Synthetic test images for stage 11 (unit tests, hfs_fuzz seeds, `pandata-hfsmount make-test-image`).
// They follow the published format descriptions the readers follow too, so they prove the
// readers consistent and robust, NOT compatible with Apple: images made on a Mac are the
// proof (docs/stage11.md). UDIF images are additionally cross-checked with 7-Zip.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "status.h"

namespace hfs {
namespace synth {

struct File
{
    std::vector<std::u16string> path; // components from the root; folders are created
    std::vector<uint8_t> data;
};

// An HFS+ volume of `bytes` (journaled) holding `files`, formatted and written by our own code.
Status makeHfsVolume(uint64_t bytes, const std::vector<File> &files, std::vector<uint8_t> &out,
                     const std::u16string &name = u"Synth");

// Deterministic pseudo-random / compressible test content.
std::vector<uint8_t> testData(size_t n, uint32_t seed, bool compressible);

struct GptPart
{
    std::string typeGuid;  // "48465300-0000-11AA-AA11-00306543ECAC"
    std::u16string name;
    std::vector<uint8_t> data; // contents; the partition is this size rounded up to 4 KiB
};
// GPT disk (512-byte sectors): protective MBR, primary + backup tables, partitions from LBA 40.
std::vector<uint8_t> makeGptDisk(const std::vector<GptPart> &parts);

// UDIF chunk kinds for makeUdif.
enum class UdifCodec { Raw, Zlib, Bzip2, Lzfse, Adc };
// UDIF .dmg of `disk`: chunks of `chunkSectors`, all-zero chunks stored sparse (except Raw,
// which gives an identity image like UDRW), block table in the XML plist or (resourceFork) in
// an old-style resource fork.
Status makeUdif(const std::vector<uint8_t> &disk, UdifCodec codec, uint32_t chunkSectors,
                bool resourceFork, std::vector<uint8_t> &out);

// .sparseimage: bands stored in reverse order (exercises the band table), zero bands sparse.
std::vector<uint8_t> makeSparseImage(const std::vector<uint8_t> &disk, uint32_t sectorsPerBand);

// .sparsebundle directory (created; must not exist): Info.plist/.bckup, token, bands\<hex>.
// Zero bands are left out, the last band file is cut after its last non-zero byte.
Status makeSparseBundle(const std::wstring &dir, const std::vector<uint8_t> &bandData,
                        uint64_t bandSize, uint64_t logicalSize);

} // namespace synth
} // namespace hfs
