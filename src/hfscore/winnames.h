#pragma once
// Mapping between HFS+ catalog objects and their Windows view (stage 3, used by the WinFsp
// host; kept in hfscore so it can be unit-tested without WinFsp).
//
// Names. Catalog name (Apple NFD, '/' where POSIX shows ':') -> Windows name:
//   1. canonical composition (NFC), as Windows applications expect;
//   2. characters Windows forbids are moved into the Private Use Area with the "Services for
//      Macintosh" (SFM) table that macOS SMB, Windows NFS/SMB servers and WSL also use:
//        0x01-0x1F -> U+F001-U+F01F   " -> F020  * -> F021  POSIX ':' (catalog '/') -> F022
//        < -> F023  > -> F024  ? -> F025  \ -> F026  | -> F027
//        trailing ' ' -> F028, trailing '.' -> F029 (last character only, like SFM)
//      Own extensions (SFM has no slot): NUL -> U+F000, catalog ':' (POSIX '/') -> U+F02A.
// The reverse map turns every such PUA character back; a name that literally contains one of
// these PUA characters on disk is found by a second, literal lookup (the mount layer does it).
//
// Reserved DOS device names (CON, AUX, NUL, COM1...) are NOT renamed: NT paths reach them
// fine, Win32 programs need the \\?\ prefix (same as on NTFS).
#include <cstdint>
#include <string>
#include <vector>

#include "volume.h"

namespace hfs {

std::u16string catalogToWindowsName(const std::u16string &catalogName);
// Windows name -> catalog name candidate (PUA mapped back, NOT decomposed: Volume::lookup
// decomposes). `hadPua` = the name contained mapped PUA characters (literal retry needed).
std::u16string windowsToCatalogName(const std::u16string &windowsName, bool *hadPua = nullptr);

// Root entries that are HFS+ metadata and never shown: the private data folders and the
// journal files.
bool isHiddenMetadata(uint32_t parentID, const std::u16string &catalogName);

// HFS+ date (seconds since 1904-01-01 GMT) -> FILETIME (100 ns since 1601-01-01 UTC). 0 -> 0.
uint64_t macToFileTime(uint32_t mac);
// FILETIME -> HFS+ date, clamped to 1904-01-01 00:00:01 .. 2040-02-06; 0 and "special" values
// (negative as INT64: "do not update") -> 0 = no change.
uint32_t fileTimeToMac(uint64_t ft);

// FILE_ATTRIBUTE_* values (same numbers as winnt.h; hfscore does not include windows.h here).
enum : uint32_t {
    kWinAttrReadOnly     = 0x00000001,
    kWinAttrHidden       = 0x00000002,
    kWinAttrDirectory    = 0x00000010,
    kWinAttrArchive      = 0x00000020,
    kWinAttrNormal       = 0x00000080,
    kWinAttrReparsePoint = 0x00000400,
};

// Attributes of an entry. `name` = catalog name of the entry as listed (a hard link's own
// name), `meta` = the object itself (hard link target or the entry). `symlinkDir`: entry is a
// symlink exposed as a reparse point whose target is a folder.
//   hidden    <- leading '.', Finder kIsInvisible, UF_HIDDEN
//   read-only <- files only: UF/SF_IMMUTABLE or no write bit in the BSD mode
uint32_t windowsAttributes(const std::u16string &name, const CatalogEntry &meta,
                           bool symlinkAsReparse, bool symlinkDir);

// Symlink target (UTF-8 POSIX path from the data fork) as seen from the link.
struct SymlinkTarget
{
    bool valid = false;           // non-empty, no NULs, <= 1023 bytes
    // Relative Windows path ('\' separators, names mapped like catalogToWindowsName) to put
    // into the IO_REPARSE_TAG_SYMLINK buffer with SYMLINK_FLAG_RELATIVE.
    std::u16string windowsPath;
    // Target inside this volume: catalog components from the root ('.', '..' resolved).
    bool insideVolume = false;
    std::vector<std::u16string> rootComponents;
};
// linkParent = catalog components from the root to the folder holding the link.
// Absolute targets are taken relative to this volume's root ("/Volumes/<volume name>/..."
// prefix stripped): the volume is usually the root of the Mac that wrote it, or the external
// disk mounted under /Volumes. `..` above the root of an absolute path stays at the root
// (POSIX); for relative targets it leaves the volume (insideVolume = false).
SymlinkTarget mapSymlinkTarget(const std::string &posixTarget,
                               const std::vector<std::u16string> &linkParent,
                               const std::u16string &volumeName);

} // namespace hfs
