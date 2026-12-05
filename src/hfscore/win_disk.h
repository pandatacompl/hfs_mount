#pragma once
// Windows raw disk access: \\.\PhysicalDriveN, \\.\HarddiskNPartitionM, \\.\X:, \\?\Volume{GUID}.
// Plus disk/volume enumeration for the GUI (SetupAPI + volume extents).
//
// Safety model (we work on client media):
//   - read-only open never locks anything and never writes;
//   - a writable DiskDevice refuses every write until prepareWrite(range) has locked and
//     dismounted all Windows volumes overlapping that range; if any lock fails (volume in use,
//     e.g. the system disk) prepareWrite fails and writes stay forbidden.
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "block_device.h"

namespace hfs {

struct DiskExtent
{
    uint32_t disk = 0;     // PhysicalDrive number
    uint64_t offset = 0;   // bytes from disk start
    uint64_t length = 0;
};

struct WinVolume
{
    std::wstring guidPath;                 // \\?\Volume{...}\  (with trailing backslash)
    std::vector<std::wstring> mountPoints; // "E:\", "C:\mnt\x\"
    std::wstring fsName;                   // NTFS, FAT32, RAW (empty if unknown / not mounted)
    std::wstring label;
    std::vector<DiskExtent> extents;
    bool isSystem = false;                 // contains %SystemRoot% or is the boot volume
};

struct DiskInfo
{
    uint32_t     number = 0;
    std::wstring path;                     // \\.\PhysicalDriveN
    std::string  vendor, product, serial;  // trimmed ASCII from STORAGE_DEVICE_DESCRIPTOR
    uint32_t     busType = 0;              // STORAGE_BUS_TYPE
    bool         removable = false;
    uint64_t     size = 0;
    uint32_t     logicalSector = 512;
    uint32_t     physicalSector = 512;
    std::vector<WinVolume> volumes;        // Windows volumes with an extent on this disk
    bool         hostsSystem = false;      // any volume isSystem

    std::string displayName() const;      // "ST12000NM000J-2T (USB, 11176 GiB)"
};

const char *busTypeName(uint32_t busType);

// All Windows volumes (mounted or RAW), with disk extents. Never fails as a whole; volumes
// that cannot be queried are returned without extents.
std::vector<WinVolume> enumerateVolumes();

// All present disks (GUID_DEVINTERFACE_DISK), sorted by number. Needs no admin rights for the
// list itself; opening the disk for reading does.
std::vector<DiskInfo> enumerateDisks(std::wstring *error = nullptr);

struct DiskDeviceInfo
{
    std::wstring path;
    bool     isVolume = false;       // partition/volume handle (offsets are partition-relative)
    uint32_t diskNumber = UINT32_MAX;// UINT32_MAX: unknown (e.g. spanned dynamic volume)
    uint64_t diskOffset = 0;         // start of this device on the physical disk
    uint32_t logicalSector = 512;
    uint32_t physicalSector = 512;
    uint64_t size = 0;
};

class RawDiskHandle;

class DiskDevice : public AlignedBlockDevice
{
public:
    static std::unique_ptr<DiskDevice> open(const std::wstring &path, bool writable,
                                            uint32_t *win32Error = nullptr);
    ~DiskDevice() override;

    const DiskDeviceInfo &info() const { return m_info; }

    // Allow writes to [offset, offset+len) (device-relative). Locks + dismounts every Windows
    // volume overlapping that range (for a volume handle: the volume itself) and keeps the
    // locks until the device is closed. On failure nothing stays locked and *error says which
    // volume refused.
    bool prepareWrite(uint64_t offset, uint64_t len, std::wstring *error = nullptr);
    // Whole disk: makes Windows re-read the partition table (IOCTL_DISK_UPDATE_PROPERTIES)
    // after it was changed through this handle.
    bool rereadPartitionTable();

private:
    DiskDevice(std::unique_ptr<RawDiskHandle> raw, RawDiskHandle *rawPtr,
               const DiskDeviceInfo &info);

    RawDiskHandle *m_raw;            // owned by AlignedBlockDevice::m_inner
    DiskDeviceInfo m_info;
};

} // namespace hfs
