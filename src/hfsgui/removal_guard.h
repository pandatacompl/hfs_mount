#pragma once
// Protection against removing a disk while one of its volumes is mounted (stage 9):
//   - an open handle to \\.\PhysicalDriveN registered for handle notifications: a "safely
//     remove" request (DBT_DEVICEQUERYREMOVE) is refused with BROADCAST_QUERY_DENY, so
//     Windows says the device is in use;
//   - IOCTL_STORAGE_MEDIA_REMOVAL (prevent) for drives with removable media (card readers);
//   - a surprise removal (cable pulled) is reported as diskLost().
// Nothing can stop a pulled cable: journaled read-write mounts then need a journal replay.
#include <QHash>
#include <QObject>

class RemovalGuard : public QObject
{
    Q_OBJECT
public:
    explicit RemovalGuard(QObject *parent = nullptr) : QObject(parent) {}
    ~RemovalGuard() override;

    void setWindow(void *hwnd) { m_hwnd = hwnd; }
    void protect(int disk);   // reference counted
    void release(int disk);
    void releaseAll();
    bool isProtected(int disk) const { return m_disks.contains(disk); }

    // WM_DEVICECHANGE: returns true (and *result) if the message was about one of our disks.
    bool handleDeviceChange(quintptr wParam, qintptr lParam, long *result);

signals:
    void removalRefused(int disk);
    void diskLost(int disk);

private:
    struct Entry
    {
        int   refs = 0;
        void *handle = nullptr; // HANDLE
        void *notify = nullptr; // HDEVNOTIFY
        bool  locked = false;   // media removal prevented
    };
    void close(Entry &e);

    void *m_hwnd = nullptr;
    QHash<int, Entry> m_disks;
};
