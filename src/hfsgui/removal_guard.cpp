#include "removal_guard.h"

#include <windows.h>
#include <dbt.h>
#include <winioctl.h>

#include "logger.h"

RemovalGuard::~RemovalGuard() { releaseAll(); }

void RemovalGuard::protect(int disk)
{
    if (disk < 0)
        return;
    Entry &e = m_disks[disk];
    if (e.refs++ > 0)
        return;
    const std::wstring path = L"\\\\.\\PhysicalDrive" + std::to_wstring(disk);
    const QString op = QStringLiteral("guard disk%1").arg(disk);
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr,
                           OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        LogFields f;
        f.win32 = GetLastError();
        logWarn(op, QStringLiteral("eject protection not set: the disk does not open"), f);
        return;
    }
    e.handle = h;
    PREVENT_MEDIA_REMOVAL pmr;
    pmr.PreventMediaRemoval = TRUE;
    DWORD ret = 0;
    e.locked = DeviceIoControl(h, IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof pmr, nullptr, 0, &ret,
                               nullptr) != FALSE;
    if (m_hwnd) {
        DEV_BROADCAST_HANDLE f;
        ZeroMemory(&f, sizeof f);
        f.dbch_size = sizeof f;
        f.dbch_devicetype = DBT_DEVTYP_HANDLE;
        f.dbch_handle = h;
        e.notify = RegisterDeviceNotificationW(HWND(m_hwnd), &f, DEVICE_NOTIFY_WINDOW_HANDLE);
    }
    logInfo(op, QStringLiteral("eject protection: %1%2")
                    .arg(e.notify ? QStringLiteral("\"Safely remove\" requests will be refused")
                                  : QStringLiteral("notifications unavailable"))
                    .arg(e.locked ? QStringLiteral(", media ejection locked") : QString()));
}

void RemovalGuard::close(Entry &e)
{
    if (e.notify)
        UnregisterDeviceNotification(HDEVNOTIFY(e.notify));
    if (e.handle) {
        if (e.locked) {
            PREVENT_MEDIA_REMOVAL pmr;
            pmr.PreventMediaRemoval = FALSE;
            DWORD ret = 0;
            DeviceIoControl(HANDLE(e.handle), IOCTL_STORAGE_MEDIA_REMOVAL, &pmr, sizeof pmr,
                            nullptr, 0, &ret, nullptr);
        }
        CloseHandle(HANDLE(e.handle));
    }
    e.notify = nullptr;
    e.handle = nullptr;
    e.locked = false;
}

void RemovalGuard::release(int disk)
{
    auto it = m_disks.find(disk);
    if (it == m_disks.end())
        return;
    if (--it->refs > 0)
        return;
    close(*it);
    m_disks.erase(it);
    logInfo(QStringLiteral("guard disk%1").arg(disk), QStringLiteral("eject protection removed"));
}

void RemovalGuard::releaseAll()
{
    for (Entry &e : m_disks)
        close(e);
    m_disks.clear();
}

bool RemovalGuard::handleDeviceChange(quintptr wParam, qintptr lParam, long *result)
{
    if (!lParam)
        return false;
    const auto *hdr = reinterpret_cast<const DEV_BROADCAST_HDR *>(lParam);
    if (hdr->dbch_devicetype != DBT_DEVTYP_HANDLE)
        return false;
    const auto *bh = reinterpret_cast<const DEV_BROADCAST_HANDLE *>(lParam);
    for (auto it = m_disks.begin(); it != m_disks.end(); ++it) {
        if (it->handle != bh->dbch_handle)
            continue;
        const int disk = it.key();
        const QString op = QStringLiteral("guard disk%1").arg(disk);
        switch (wParam) {
        case DBT_DEVICEQUERYREMOVE:
            logWarn(op, QStringLiteral("disk eject request refused: a volume on it is mounted"));
            *result = BROADCAST_QUERY_DENY;
            emit removalRefused(disk);
            return true;
        case DBT_DEVICEREMOVEPENDING:
        case DBT_DEVICEREMOVECOMPLETE:
            logError(op, QStringLiteral("disk disconnected while in use"));
            close(*it);
            it->refs = 0;
            m_disks.erase(it);
            emit diskLost(disk);
            *result = TRUE;
            return true;
        default:
            return false;
        }
    }
    return false;
}
