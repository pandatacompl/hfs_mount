#include "win_disk.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <utility>

#include <windows.h>
#include <setupapi.h>
#include <winioctl.h>

namespace hfs {

namespace {

// GUID_DEVINTERFACE_DISK {53F56307-B6BF-11D0-94F2-00A0C91EFB8B} (local copy: no initguid games).
const GUID kDiskInterface = {0x53f56307, 0xb6bf, 0x11d0,
                             {0x94, 0xf2, 0x00, 0xa0, 0xc9, 0x1e, 0xfb, 0x8b}};

struct Handle
{
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE x) : h(x) {}
    ~Handle() { reset(); }
    Handle(const Handle &) = delete;
    Handle &operator=(const Handle &) = delete;
    void reset() { if (valid()) CloseHandle(h); h = INVALID_HANDLE_VALUE; }
    HANDLE release() { HANDLE x = h; h = INVALID_HANDLE_VALUE; return x; }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
};

template <typename T>
bool ioctlOut(HANDLE h, DWORD code, T &out)
{
    DWORD ret = 0;
    return DeviceIoControl(h, code, nullptr, 0, &out, sizeof out, &ret, nullptr) != 0;
}

bool ioctlNoBuf(HANDLE h, DWORD code)
{
    DWORD ret = 0;
    return DeviceIoControl(h, code, nullptr, 0, nullptr, 0, &ret, nullptr) != 0;
}

std::wstring stripTrailingSlash(std::wstring s)
{
    if (!s.empty() && s.back() == L'\\')
        s.pop_back();
    return s;
}

uint32_t physicalSectorOf(HANDLE h, uint32_t fallback)
{
    STORAGE_PROPERTY_QUERY q = {};
    q.PropertyId = StorageAccessAlignmentProperty;
    q.QueryType = PropertyStandardQuery;
    STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR d = {};
    DWORD ret = 0;
    if (DeviceIoControl(h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, &d, sizeof d, &ret,
                        nullptr) &&
        ret >= offsetof(STORAGE_ACCESS_ALIGNMENT_DESCRIPTOR, BytesPerPhysicalSector) + 4 &&
        d.BytesPerPhysicalSector >= 512 && !(d.BytesPerPhysicalSector & (d.BytesPerPhysicalSector - 1)))
        return d.BytesPerPhysicalSector;
    return fallback;
}

std::vector<DiskExtent> volumeExtents(HANDLE h)
{
    std::vector<DiskExtent> out;
    std::vector<uint8_t> buf(sizeof(VOLUME_DISK_EXTENTS) + 31 * sizeof(DISK_EXTENT));
    for (int attempt = 0; attempt < 2; ++attempt) {
        DWORD ret = 0;
        if (DeviceIoControl(h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0, buf.data(),
                            DWORD(buf.size()), &ret, nullptr)) {
            auto *e = reinterpret_cast<VOLUME_DISK_EXTENTS *>(buf.data());
            for (DWORD i = 0; i < e->NumberOfDiskExtents; ++i)
                out.push_back({e->Extents[i].DiskNumber,
                               uint64_t(e->Extents[i].StartingOffset.QuadPart),
                               uint64_t(e->Extents[i].ExtentLength.QuadPart)});
            return out;
        }
        if (GetLastError() != ERROR_MORE_DATA)
            break;
        auto *e = reinterpret_cast<VOLUME_DISK_EXTENTS *>(buf.data());
        buf.resize(sizeof(VOLUME_DISK_EXTENTS) + e->NumberOfDiskExtents * sizeof(DISK_EXTENT));
    }
    return out;
}

std::wstring systemVolumeGuid()
{
    wchar_t win[MAX_PATH], root[MAX_PATH], guid[MAX_PATH];
    if (!GetSystemWindowsDirectoryW(win, MAX_PATH) ||
        !GetVolumePathNameW(win, root, MAX_PATH) ||
        !GetVolumeNameForVolumeMountPointW(root, guid, MAX_PATH))
        return std::wstring();
    return guid;
}

std::string trimAscii(const char *s)
{
    std::string r(s);
    while (!r.empty() && (r.back() == ' ' || r.back() == '\t'))
        r.pop_back();
    size_t i = 0;
    while (i < r.size() && (r[i] == ' ' || r[i] == '\t'))
        ++i;
    return r.substr(i);
}

std::wstring win32Message(uint32_t err)
{
    wchar_t *msg = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                       FORMAT_MESSAGE_IGNORE_INSERTS,
                   nullptr, err, 0, reinterpret_cast<wchar_t *>(&msg), 0, nullptr);
    std::wstring s = msg ? msg : L"";
    if (msg)
        LocalFree(msg);
    while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' '))
        s.pop_back();
    wchar_t code[32];
    std::swprintf(code, 32, L" (win32 %u)", err);
    return s + code;
}

std::wstring volumeDisplay(const WinVolume &v)
{
    std::wstring s = v.mountPoints.empty() ? stripTrailingSlash(v.guidPath) : v.mountPoints[0];
    if (!v.label.empty())
        s += L" \"" + v.label + L"\"";
    return s;
}

} // namespace

// ---------------------------------------------------------------------------------------------
// RawDiskHandle: sector-aligned I/O on a disk/volume handle + write fencing.

class RawDiskHandle : public BlockDevice
{
public:
    RawDiskHandle(HANDLE h, const DiskDeviceInfo &info, bool readOnly)
        : m_h(h), m_info(info), m_readOnly(readOnly) {}

    ~RawDiskHandle() override
    {
        unlockAll();
        CloseHandle(m_h);
    }

    uint64_t size() const override { return m_info.size; }
    uint32_t sectorSize() const override { return m_info.logicalSector; }
    bool     readOnly() const override { return m_readOnly; }
    uint32_t lastError() const override { return m_lastError; }

    bool readAt(uint64_t offset, void *buf, size_t len) override
    {
        uint8_t *p = static_cast<uint8_t *>(buf);
        while (len > 0) {
            // Stay well below MaximumTransferLength issues: the I/O manager splits, but keep
            // single requests bounded (and sector-multiple).
            DWORD chunk = len > (64u << 20) ? DWORD(64u << 20) : DWORD(len);
            OVERLAPPED ov = {};
            ov.Offset = DWORD(offset);
            ov.OffsetHigh = DWORD(offset >> 32);
            DWORD got = 0;
            if (!ReadFile(m_h, p, chunk, &got, &ov)) {
                m_lastError = GetLastError();
                return false;
            }
            if (got != chunk) {
                m_lastError = ERROR_HANDLE_EOF;
                return false;
            }
            p += got; offset += got; len -= got;
        }
        return true;
    }

    bool writeAt(uint64_t offset, const void *buf, size_t len) override
    {
        if (m_readOnly) {
            m_lastError = ERROR_WRITE_PROTECT;
            return false;
        }
        if (!writeAllowed(offset, len)) {
            m_lastError = ERROR_ACCESS_DENIED;
            return false;
        }
        const uint8_t *p = static_cast<const uint8_t *>(buf);
        while (len > 0) {
            DWORD chunk = len > (64u << 20) ? DWORD(64u << 20) : DWORD(len);
            OVERLAPPED ov = {};
            ov.Offset = DWORD(offset);
            ov.OffsetHigh = DWORD(offset >> 32);
            DWORD put = 0;
            if (!WriteFile(m_h, p, chunk, &put, &ov) || put != chunk) {
                m_lastError = put != chunk && GetLastError() == 0 ? ERROR_HANDLE_EOF : GetLastError();
                return false;
            }
            p += put; offset += put; len -= put;
        }
        return true;
    }

    bool flush() override
    {
        if (m_readOnly)
            return true;
        if (!FlushFileBuffers(m_h)) {
            m_lastError = GetLastError();
            return false;
        }
        return true;
    }

    bool prepareWrite(uint64_t offset, uint64_t len, std::wstring *error)
    {
        auto setErr = [&](const std::wstring &e) { if (error) *error = e; return false; };
        if (m_readOnly)
            return setErr(L"device opened read-only");
        if (offset > m_info.size || len > m_info.size - offset)
            return setErr(L"range is outside the device");
        const uint32_t ss = m_info.logicalSector;
        uint64_t a = offset / ss * ss, b = (offset + len + ss - 1) / ss * ss;

        std::lock_guard<std::mutex> g(m_mutex);
        if (m_info.isVolume) {
            if (!m_selfLocked) {
                // Our own handle is the volume: lock it (fails if anyone else has it open),
                // then dismount whatever file system (RAW, or a 3rd-party HFS driver) owns it.
                if (!ioctlNoBuf(m_h, FSCTL_LOCK_VOLUME))
                    return setErr(L"cannot lock volume " + m_info.path + L": " +
                                  win32Message(GetLastError()));
                if (!ioctlNoBuf(m_h, FSCTL_DISMOUNT_VOLUME)) {
                    uint32_t e = GetLastError();
                    ioctlNoBuf(m_h, FSCTL_UNLOCK_VOLUME);
                    return setErr(L"cannot dismount volume " + m_info.path + L": " + win32Message(e));
                }
                m_selfLocked = true;
            }
        } else {
            if (m_info.diskNumber == UINT32_MAX)
                return setErr(L"disk number unknown: refusing to write");
            const uint64_t da = m_info.diskOffset + a, db = m_info.diskOffset + b;
            std::vector<HANDLE> newLocks;
            const size_t volMark = m_lockedVolumes.size(), extMark = m_lockedExtents.size();
            auto rollback = [&]() {
                for (HANDLE h : newLocks) {
                    ioctlNoBuf(h, FSCTL_UNLOCK_VOLUME);
                    CloseHandle(h);
                }
                m_lockedVolumes.resize(volMark);
                m_lockedExtents.resize(extMark);
            };
            for (const WinVolume &v : enumerateVolumes()) {
                bool overlaps = false;
                for (const DiskExtent &e : v.extents)
                    if (e.disk == m_info.diskNumber && e.offset < db && da < e.offset + e.length)
                        overlaps = true;
                if (!overlaps)
                    continue;
                std::wstring vp = stripTrailingSlash(v.guidPath);
                if (std::find(m_lockedVolumes.begin(), m_lockedVolumes.end(), vp) != m_lockedVolumes.end())
                    continue;
                if (v.isSystem) {
                    rollback();
                    return setErr(L"range overlaps the Windows system volume " + volumeDisplay(v));
                }
                HANDLE h = CreateFileW(vp.c_str(), GENERIC_READ | GENERIC_WRITE,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                       0, nullptr);
                if (h == INVALID_HANDLE_VALUE) {
                    uint32_t e = GetLastError();
                    rollback();
                    return setErr(L"cannot open volume " + volumeDisplay(v) + L": " + win32Message(e));
                }
                if (!ioctlNoBuf(h, FSCTL_LOCK_VOLUME)) {
                    uint32_t e = GetLastError();
                    CloseHandle(h);
                    rollback();
                    return setErr(L"volume " + volumeDisplay(v) +
                                  L" is in use (close programs using it): " + win32Message(e));
                }
                if (!ioctlNoBuf(h, FSCTL_DISMOUNT_VOLUME)) {
                    uint32_t e = GetLastError();
                    ioctlNoBuf(h, FSCTL_UNLOCK_VOLUME);
                    CloseHandle(h);
                    rollback();
                    return setErr(L"cannot dismount volume " + volumeDisplay(v) + L": " + win32Message(e));
                }
                newLocks.push_back(h);
                m_lockedVolumes.push_back(vp);
                for (const DiskExtent &e : v.extents)
                    if (e.disk == m_info.diskNumber)
                        m_lockedExtents.push_back({e.offset, e.length});
            }

            // Partitions Windows does not register as volumes (GPT Apple_HFS, unknown MBR
            // types) still have a partition device that other programs (or a second copy of
            // us) can open: lock those too, so our write access is exclusive.
            std::vector<uint8_t> lb(sizeof(DRIVE_LAYOUT_INFORMATION_EX) +
                                    255 * sizeof(PARTITION_INFORMATION_EX));
            DWORD ret = 0;
            if (DeviceIoControl(m_h, IOCTL_DISK_GET_DRIVE_LAYOUT_EX, nullptr, 0, lb.data(),
                                DWORD(lb.size()), &ret, nullptr)) {
                auto *dl = reinterpret_cast<DRIVE_LAYOUT_INFORMATION_EX *>(lb.data());
                for (DWORD i = 0; i < dl->PartitionCount; ++i) {
                    const PARTITION_INFORMATION_EX &pe = dl->PartitionEntry[i];
                    const uint64_t po = uint64_t(pe.StartingOffset.QuadPart);
                    const uint64_t pl = uint64_t(pe.PartitionLength.QuadPart);
                    if (pe.PartitionNumber == 0 || pl == 0 || !(po < db && da < po + pl))
                        continue;
                    bool covered = false; // same device as a volume locked above
                    for (const auto &x : m_lockedExtents)
                        if (x.first == po && x.second == pl)
                            covered = true;
                    if (covered)
                        continue;
                    std::wstring pp = L"\\\\.\\Harddisk" + std::to_wstring(m_info.diskNumber) +
                                      L"Partition" + std::to_wstring(pe.PartitionNumber);
                    HANDLE h = CreateFileW(pp.c_str(), GENERIC_READ | GENERIC_WRITE,
                                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                                           OPEN_EXISTING, 0, nullptr);
                    if (h == INVALID_HANDLE_VALUE) {
                        uint32_t e = GetLastError();
                        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
                            continue; // no device object for this partition
                        rollback();
                        return setErr(L"cannot open " + pp + L": " + win32Message(e));
                    }
                    if (!ioctlNoBuf(h, FSCTL_LOCK_VOLUME)) {
                        uint32_t e = GetLastError();
                        CloseHandle(h);
                        rollback();
                        return setErr(L"partition " + pp +
                                      L" is in use by another program: " + win32Message(e));
                    }
                    ioctlNoBuf(h, FSCTL_DISMOUNT_VOLUME); // nothing may be mounted: not fatal
                    newLocks.push_back(h);
                    m_lockedExtents.push_back({po, pl});
                }
            }
            m_lockHandles.insert(m_lockHandles.end(), newLocks.begin(), newLocks.end());
        }
        m_allowed.push_back({a, b});
        return true;
    }

    bool updateProperties()
    {
        if (!ioctlNoBuf(m_h, IOCTL_DISK_UPDATE_PROPERTIES)) {
            m_lastError = GetLastError();
            return false;
        }
        return true;
    }

private:
    bool writeAllowed(uint64_t offset, uint64_t len)
    {
        std::lock_guard<std::mutex> g(m_mutex);
        for (const auto &r : m_allowed)
            if (offset >= r.first && offset + len <= r.second)
                return true;
        return false;
    }

    void unlockAll()
    {
        for (HANDLE h : m_lockHandles) {
            ioctlNoBuf(h, FSCTL_UNLOCK_VOLUME);
            CloseHandle(h);
        }
        m_lockHandles.clear();
        if (m_selfLocked)
            ioctlNoBuf(m_h, FSCTL_UNLOCK_VOLUME);
        m_selfLocked = false;
    }

    HANDLE         m_h;
    DiskDeviceInfo m_info;
    bool           m_readOnly;
    uint32_t       m_lastError = 0;

    std::mutex m_mutex;
    std::vector<std::pair<uint64_t, uint64_t>> m_allowed; // [begin, end) device-relative
    std::vector<HANDLE>       m_lockHandles;
    std::vector<std::wstring> m_lockedVolumes;
    std::vector<std::pair<uint64_t, uint64_t>> m_lockedExtents; // disk offset, length
    bool                      m_selfLocked = false;
};

// ---------------------------------------------------------------------------------------------
// DiskDevice

DiskDevice::DiskDevice(std::unique_ptr<RawDiskHandle> raw, RawDiskHandle *rawPtr,
                       const DiskDeviceInfo &info)
    : AlignedBlockDevice(std::move(raw), info.physicalSector), m_raw(rawPtr), m_info(info)
{
}

DiskDevice::~DiskDevice() = default;

std::unique_ptr<DiskDevice> DiskDevice::open(const std::wstring &path, bool writable,
                                             uint32_t *win32Error)
{
    auto failWith = [&](uint32_t e) -> std::unique_ptr<DiskDevice> {
        if (win32Error)
            *win32Error = e;
        return nullptr;
    };
    std::wstring p = stripTrailingSlash(path); // "\\?\Volume{..}\" would open the root dir
    Handle h(CreateFileW(p.c_str(), GENERIC_READ | (writable ? GENERIC_WRITE : 0),
                         FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                         FILE_FLAG_NO_BUFFERING | (writable ? FILE_FLAG_WRITE_THROUGH : 0),
                         nullptr));
    if (!h.valid())
        return failWith(GetLastError());

    DiskDeviceInfo info;
    info.path = p;

    GET_LENGTH_INFORMATION li = {};
    if (!ioctlOut(h.h, IOCTL_DISK_GET_LENGTH_INFO, li))
        return failWith(GetLastError());
    info.size = uint64_t(li.Length.QuadPart);

    DISK_GEOMETRY_EX geo = {};
    if (ioctlOut(h.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, geo) && geo.Geometry.BytesPerSector >= 512 &&
        !(geo.Geometry.BytesPerSector & (geo.Geometry.BytesPerSector - 1)))
        info.logicalSector = geo.Geometry.BytesPerSector;
    info.physicalSector = std::max(physicalSectorOf(h.h, info.logicalSector), info.logicalSector);

    std::vector<DiskExtent> ext = volumeExtents(h.h);
    if (!ext.empty()) {
        info.isVolume = true;
        if (ext.size() == 1) {
            info.diskNumber = ext[0].disk;
            info.diskOffset = ext[0].offset;
        }
        // RAW / foreign volumes: let I/O reach the whole partition, not just what the
        // (absent) file system claims.
        ioctlNoBuf(h.h, FSCTL_ALLOW_EXTENDED_DASD_IO);
    } else {
        STORAGE_DEVICE_NUMBER dn = {};
        if (ioctlOut(h.h, IOCTL_STORAGE_GET_DEVICE_NUMBER, dn)) {
            info.diskNumber = dn.DeviceNumber;
            PARTITION_INFORMATION_EX pi = {};
            if (dn.PartitionNumber != 0 && dn.PartitionNumber != DWORD(-1) &&
                ioctlOut(h.h, IOCTL_DISK_GET_PARTITION_INFO_EX, pi)) {
                info.isVolume = true;
                info.diskOffset = uint64_t(pi.StartingOffset.QuadPart);
            }
        }
    }

    auto raw = std::unique_ptr<RawDiskHandle>(new RawDiskHandle(h.release(), info, !writable));
    RawDiskHandle *rawPtr = raw.get();
    return std::unique_ptr<DiskDevice>(new DiskDevice(std::move(raw), rawPtr, info));
}

bool DiskDevice::prepareWrite(uint64_t offset, uint64_t len, std::wstring *error)
{
    return m_raw->prepareWrite(offset, len, error);
}

bool DiskDevice::rereadPartitionTable()
{
    return m_raw->updateProperties();
}

// ---------------------------------------------------------------------------------------------
// Enumeration

std::vector<WinVolume> enumerateVolumes()
{
    std::vector<WinVolume> out;
    const std::wstring sysGuid = systemVolumeGuid();
    wchar_t name[MAX_PATH];
    HANDLE fv = FindFirstVolumeW(name, MAX_PATH);
    if (fv == INVALID_HANDLE_VALUE)
        return out;
    do {
        WinVolume v;
        v.guidPath = name;
        v.isSystem = !sysGuid.empty() && _wcsicmp(sysGuid.c_str(), name) == 0;

        DWORD need = 0;
        GetVolumePathNamesForVolumeNameW(name, nullptr, 0, &need);
        if (need) {
            std::vector<wchar_t> multi(need + 1, 0);
            if (GetVolumePathNamesForVolumeNameW(name, multi.data(), need, &need))
                for (const wchar_t *s = multi.data(); *s; s += wcslen(s) + 1)
                    v.mountPoints.push_back(s);
        }
        // Only query FS info for volumes with a mount point: touching unmounted RAW volumes
        // would make Windows run its FS recognizers on them for nothing.
        if (!v.mountPoints.empty()) {
            wchar_t label[MAX_PATH + 1] = {}, fs[MAX_PATH + 1] = {};
            if (GetVolumeInformationW(name, label, MAX_PATH, nullptr, nullptr, nullptr, fs, MAX_PATH)) {
                v.label = label;
                v.fsName = fs;
            } else if (GetLastError() == ERROR_UNRECOGNIZED_VOLUME) {
                v.fsName = L"RAW";
            }
        }
        Handle h(CreateFileW(stripTrailingSlash(name).c_str(), 0,
                             FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (h.valid())
            v.extents = volumeExtents(h.h);
        out.push_back(std::move(v));
    } while (FindNextVolumeW(fv, name, MAX_PATH));
    FindVolumeClose(fv);
    return out;
}

std::vector<DiskInfo> enumerateDisks(std::wstring *error)
{
    std::vector<DiskInfo> out;
    HDEVINFO di = SetupDiGetClassDevsW(&kDiskInterface, nullptr, nullptr,
                                       DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) {
        if (error)
            *error = L"SetupDiGetClassDevs: " + win32Message(GetLastError());
        return out;
    }
    const std::vector<WinVolume> vols = enumerateVolumes();

    SP_DEVICE_INTERFACE_DATA ifd = {};
    ifd.cbSize = sizeof ifd;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(di, nullptr, &kDiskInterface, i, &ifd); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(di, &ifd, nullptr, 0, &need, nullptr);
        if (!need)
            continue;
        std::vector<uint8_t> buf(need);
        auto *det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W *>(buf.data());
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &ifd, det, need, nullptr, nullptr))
            continue;

        // Access 0: metadata IOCTLs only; works without admin and never touches data.
        Handle h(CreateFileW(det->DevicePath, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                             OPEN_EXISTING, 0, nullptr));
        if (!h.valid())
            continue;
        STORAGE_DEVICE_NUMBER dn = {};
        if (!ioctlOut(h.h, IOCTL_STORAGE_GET_DEVICE_NUMBER, dn))
            continue;

        DiskInfo d;
        d.number = dn.DeviceNumber;
        d.path = L"\\\\.\\PhysicalDrive" + std::to_wstring(dn.DeviceNumber);

        STORAGE_PROPERTY_QUERY q = {};
        q.PropertyId = StorageDeviceProperty;
        q.QueryType = PropertyStandardQuery;
        std::vector<uint8_t> sd(4096, 0);
        DWORD ret = 0;
        if (DeviceIoControl(h.h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q, sd.data(),
                            DWORD(sd.size() - 1), &ret, nullptr) &&
            ret >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
            auto *desc = reinterpret_cast<STORAGE_DEVICE_DESCRIPTOR *>(sd.data());
            auto str = [&](DWORD off) {
                return off && off < ret ? trimAscii(reinterpret_cast<const char *>(sd.data() + off))
                                        : std::string();
            };
            d.vendor = str(desc->VendorIdOffset);
            d.product = str(desc->ProductIdOffset);
            d.serial = str(desc->SerialNumberOffset);
            d.busType = desc->BusType;
            d.removable = desc->RemovableMedia != 0;
        }
        DISK_GEOMETRY_EX geo = {};
        if (ioctlOut(h.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, geo)) {
            d.size = uint64_t(geo.DiskSize.QuadPart);
            if (geo.Geometry.BytesPerSector >= 512)
                d.logicalSector = geo.Geometry.BytesPerSector;
        }
        d.physicalSector = std::max(physicalSectorOf(h.h, d.logicalSector), d.logicalSector);

        for (const WinVolume &v : vols) {
            for (const DiskExtent &e : v.extents)
                if (e.disk == d.number) {
                    d.volumes.push_back(v);
                    d.hostsSystem |= v.isSystem;
                    break;
                }
        }
        out.push_back(std::move(d));
    }
    SetupDiDestroyDeviceInfoList(di);
    std::sort(out.begin(), out.end(),
              [](const DiskInfo &a, const DiskInfo &b) { return a.number < b.number; });
    return out;
}

const char *busTypeName(uint32_t t)
{
    static const char *const names[] = {"Unknown", "SCSI", "ATAPI", "ATA", "1394", "SSA",
                                        "Fibre", "USB", "RAID", "iSCSI", "SAS", "SATA",
                                        "SD", "MMC", "Virtual", "VHD", "Spaces", "NVMe",
                                        "SCM", "UFS"};
    return t < sizeof names / sizeof names[0] ? names[t] : "Other";
}

std::string DiskInfo::displayName() const
{
    std::string n = vendor;
    if (!product.empty())
        n += (n.empty() ? "" : " ") + product;
    if (n.empty())
        n = "Disk " + std::to_string(number);
    char tail[96];
    double gib = double(size) / (1024.0 * 1024 * 1024);
    if (gib >= 1024)
        std::snprintf(tail, sizeof tail, " (%s, %.2f TiB)", busTypeName(busType), gib / 1024);
    else
        std::snprintf(tail, sizeof tail, " (%s, %.1f GiB)", busTypeName(busType), gib);
    return n + tail;
}

} // namespace hfs
