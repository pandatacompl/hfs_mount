#pragma once
// Partition table parsing: GPT (primary + backup, CRC32), MBR (+ EBR chain), Apple Partition Map.
// Read-only, never trusts on-disk counts/offsets (client media are often damaged).
#include <cstdint>
#include <string>
#include <vector>

#include "block_device.h"

namespace hfs {

enum class PartScheme { None, Mbr, Gpt, Apm };

struct Guid
{
    uint8_t b[16] = {}; // on-disk (mixed-endian) byte order

    bool isZero() const;
    bool operator==(const Guid &o) const;
    bool operator!=(const Guid &o) const { return !(*this == o); }
    std::string toString() const;                        // canonical upper-case form
    static bool parse(const std::string &s, Guid &out);  // "48465300-0000-11AA-AA11-00306543ECAC"
};

// Well-known GPT partition types.
extern const Guid kGptAppleHfs;       // 48465300-0000-11AA-AA11-00306543ECAC (HFS+ and HFSX)
extern const Guid kGptAppleApfs;      // 7C3457EF-0000-11AA-AA11-00306543ECAC
extern const Guid kGptAppleCoreStorage; // 53746F72-6167-11AA-AA11-00306543ECAC
extern const Guid kGptEfiSystem;      // C12A7328-F81F-11D2-BA4B-00A0C93EC93B

struct Partition
{
    PartScheme  scheme = PartScheme::None;
    int         index = 0;          // 1-based; MBR logical partitions start at 5 (Windows/Linux)
    uint64_t    offset = 0;         // bytes from device start
    uint64_t    length = 0;         // bytes
    uint8_t     mbrType = 0;
    bool        mbrLogical = false;
    bool        mbrActive = false;
    Guid        gptType;
    Guid        gptUnique;
    uint64_t    gptAttributes = 0;
    std::string apmType;            // "Apple_HFS", "Apple_HFSX", ...
    std::string name;               // GPT/APM partition name, UTF-8
    bool        truncated = false;  // extends past the end of the device (image cut short)

    bool hfsType() const;            // type says HFS+/HFSX (MBR 0xAF, GPT Apple_HFS, APM Apple_HFS*)
    std::string typeName() const;    // human readable type
};

struct PartitionTable
{
    PartScheme scheme = PartScheme::None;
    uint32_t   sectorSize = 512;    // LBA size the table was found with
    bool       hybridMbr = false;   // GPT + MBR with real (non-0xEE) entries (Boot Camp)
    bool       gptFromBackup = false; // primary header/array damaged, backup used
    std::vector<Partition>   parts;
    std::vector<std::string> warnings; // damage that did not stop parsing

    const Partition *byIndex(int index) const;
};

// Finds and parses the partition table. GPT is tried with the device sector size, then with
// 512 and 4096 (images of 4Kn disks); a valid GPT wins over its protective/hybrid MBR.
PartitionTable readPartitionTable(BlockDevice &dev);

const char *schemeName(PartScheme s);
std::string describe(const Partition &p);

} // namespace hfs
