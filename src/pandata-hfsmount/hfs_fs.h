#pragma once
// Stage 3: read-only HFS+/HFSX volume exposed through WinFsp (drive letter, Explorer, any
// program). Names / times / attributes are mapped by hfscore/winnames.h.
#include <cstdint>
#include <string>

namespace hfs {
class Volume;
class VolumeWriter;
}

namespace hfsmount {

enum class SymlinkMode {
    Reparse, // Windows symbolic link (IO_REPARSE_TAG_SYMLINK, relative target)
    File,    // regular file whose content is the POSIX target path
};

struct HfsMountOptions
{
    std::wstring mountPoint = L"*"; // "X:" or "*" (first free letter)
    uint32_t     timeoutSec = 0;    // 0 = until Ctrl+C
    uint32_t     debugFlags = 0;    // WinFsp debug log mask (-1 = all) -> stderr
    SymlinkMode  symlinks = SymlinkMode::Reparse;
    // Read-write, journaled: pending operations are committed to the journal at least this
    // often (and on FlushFileBuffers / unmount). 0 = only by size, flush and unmount.
    uint32_t     syncMs = 1000;
    // Stage 9 (GUI): unmount when this named event (created by the GUI) is signalled, and
    // when process `parentPid` exits (the GUI crashed or was killed: unmount cleanly anyway).
    std::wstring stopEvent;
    uint32_t     parentPid = 0;
};

// Read-write mounts: DeviceIoControl on an open file creates a hard link to it (WinFsp does
// not pass CreateHardLink / FileLinkInformation to file systems). Input buffer: the new
// link's path inside the volume, UTF-16, starting with '\' (no drive letter), NUL optional.
// = CTL_CODE(0x8048, 0x801, METHOD_BUFFERED, FILE_ANY_ACCESS); WinFsp wants bit 0x8000 in the
// device type and METHOD_BUFFERED.
constexpr uint32_t kIoctlCreateHardLink = (0x8048u << 16) | (0x801u << 2);

// Mounts `vol` (must outlive the call) and serves requests until Ctrl+C / timeout.
// writer != null: read-write mount (vol must be writer->volume()); the writer is closed
// (volume marked cleanly unmounted) after the dispatcher stopped. Returns the exit code.
int runHfsMount(const hfs::Volume &vol, const HfsMountOptions &opt,
                hfs::VolumeWriter *writer = nullptr);

} // namespace hfsmount
