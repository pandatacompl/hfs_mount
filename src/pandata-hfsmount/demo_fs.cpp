#include "demo_fs.h"

#include "winfsp_mingw.h"

#include <sddl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

namespace hfsmount {

namespace {

struct Node
{
    std::wstring name;
    bool dir = false;
    std::string data;
    Node *parent = nullptr;
    uint64_t index = 0;
    std::vector<std::unique_ptr<Node>> children; // sorted case-insensitively
};

int cmpName(const wchar_t *a, int alen, const wchar_t *b, int blen)
{
    // Case-insensitive ordinal compare (same order for sorting and Marker handling).
    return CompareStringOrdinal(a, alen, b, blen, TRUE) - CSTR_EQUAL;
}

struct DemoFs
{
    Node root;
    uint64_t nextIndex = 1;
    UINT64 fileTime = 0;
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD sdSize = 0;

    Node *add(Node *parent, const std::wstring &name, bool dir, std::string data = {})
    {
        std::unique_ptr<Node> n(new Node);
        n->name = name;
        n->dir = dir;
        n->data = std::move(data);
        n->parent = parent;
        n->index = nextIndex++;
        Node *raw = n.get();
        auto &ch = parent->children;
        auto it = std::lower_bound(ch.begin(), ch.end(), raw,
            [](const std::unique_ptr<Node> &x, const Node *y) {
                return cmpName(x->name.c_str(), int(x->name.size()),
                               y->name.c_str(), int(y->name.size())) < 0;
            });
        ch.insert(it, std::move(n));
        return raw;
    }

    Node *find(PCWSTR path)
    {
        Node *cur = &root;
        const wchar_t *p = path;
        while (*p) {
            while (*p == L'\\')
                ++p;
            if (!*p)
                break;
            const wchar_t *e = p;
            while (*e && *e != L'\\')
                ++e;
            if (!cur->dir)
                return nullptr;
            Node *next = nullptr;
            for (auto &c : cur->children)
                if (cmpName(c->name.c_str(), int(c->name.size()), p, int(e - p)) == 0) {
                    next = c.get();
                    break;
                }
            if (!next)
                return nullptr;
            cur = next;
            p = e;
        }
        return cur;
    }

    void fillInfo(const Node *n, FSP_FSCTL_FILE_INFO *fi) const
    {
        std::memset(fi, 0, sizeof *fi);
        fi->FileAttributes = n->dir ? FILE_ATTRIBUTE_DIRECTORY
                                    : (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_ARCHIVE);
        fi->FileSize = n->data.size();
        fi->AllocationSize = (fi->FileSize + 4095) & ~UINT64(4095);
        fi->CreationTime = fi->LastAccessTime = fi->LastWriteTime = fi->ChangeTime = fileTime;
        fi->IndexNumber = n->index;
    }
};

DemoFs *fsOf(FSP_FILE_SYSTEM *fs) { return static_cast<DemoFs *>(fs->UserContext); }

NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM *fs, FSP_FSCTL_VOLUME_INFO *vi)
{
    static const wchar_t label[] = L"HFSDEMO";
    std::memset(vi, 0, sizeof *vi);
    vi->TotalSize = 64ull << 20;
    vi->FreeSize = 0;
    vi->VolumeLabelLength = UINT16(sizeof label - sizeof(wchar_t));
    std::memcpy(vi->VolumeLabel, label, vi->VolumeLabelLength);
    return STATUS_SUCCESS;
}

NTSTATUS CopySecurity(DemoFs *d, PSECURITY_DESCRIPTOR out, SIZE_T *pSize)
{
    if (!pSize)
        return STATUS_SUCCESS;
    if (*pSize < d->sdSize) {
        *pSize = d->sdSize;
        return STATUS_BUFFER_OVERFLOW;
    }
    *pSize = d->sdSize;
    if (out)
        std::memcpy(out, d->sd, d->sdSize);
    return STATUS_SUCCESS;
}

NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM *fs, PWSTR name, PUINT32 pAttr,
                           PSECURITY_DESCRIPTOR sd, SIZE_T *pSdSize)
{
    DemoFs *d = fsOf(fs);
    Node *n = d->find(name);
    if (!n)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if (pAttr) {
        FSP_FSCTL_FILE_INFO fi;
        d->fillInfo(n, &fi);
        *pAttr = fi.FileAttributes;
    }
    return CopySecurity(d, sd, pSdSize);
}

NTSTATUS Open(FSP_FILE_SYSTEM *fs, PWSTR name, UINT32 createOptions, UINT32 grantedAccess,
              PVOID *pCtx, FSP_FSCTL_FILE_INFO *fi)
{
    DemoFs *d = fsOf(fs);
    Node *n = d->find(name);
    if (!n)
        return STATUS_OBJECT_NAME_NOT_FOUND;
    if ((createOptions & FILE_DIRECTORY_FILE) && !n->dir)
        return STATUS_NOT_A_DIRECTORY;
    if ((createOptions & FILE_NON_DIRECTORY_FILE) && n->dir)
        return STATUS_FILE_IS_A_DIRECTORY;
    *pCtx = n;
    d->fillInfo(n, fi);
    return STATUS_SUCCESS;
}

// FspFileSystemOpCreate requires Create, Open AND Overwrite to be non-null, otherwise every
// IRP_MJ_CREATE fails with STATUS_INVALID_DEVICE_REQUEST, even on a read-only volume.
NTSTATUS Create(FSP_FILE_SYSTEM *, PWSTR, UINT32, UINT32, UINT32, PSECURITY_DESCRIPTOR, UINT64,
                PVOID *, FSP_FSCTL_FILE_INFO *)
{
    return STATUS_MEDIA_WRITE_PROTECTED;
}

NTSTATUS Overwrite(FSP_FILE_SYSTEM *, PVOID, UINT32, BOOLEAN, UINT64, FSP_FSCTL_FILE_INFO *)
{
    return STATUS_MEDIA_WRITE_PROTECTED;
}

VOID Close(FSP_FILE_SYSTEM *, PVOID) {}

NTSTATUS GetFileInfo(FSP_FILE_SYSTEM *fs, PVOID ctx, FSP_FSCTL_FILE_INFO *fi)
{
    fsOf(fs)->fillInfo(static_cast<Node *>(ctx), fi);
    return STATUS_SUCCESS;
}

NTSTATUS GetSecurity(FSP_FILE_SYSTEM *fs, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T *pSdSize)
{
    return CopySecurity(fsOf(fs), sd, pSdSize);
}

NTSTATUS Read(FSP_FILE_SYSTEM *, PVOID ctx, PVOID buf, UINT64 off, ULONG len, PULONG pDone)
{
    Node *n = static_cast<Node *>(ctx);
    if (off >= n->data.size())
        return STATUS_END_OF_FILE;
    size_t cnt = std::min<size_t>(len, n->data.size() - size_t(off));
    std::memcpy(buf, n->data.data() + off, cnt);
    *pDone = ULONG(cnt);
    return STATUS_SUCCESS;
}

bool AddEntry(DemoFs *d, const Node *n, const wchar_t *name, PVOID buf, ULONG len, PULONG pDone)
{
    union {
        UINT8 b[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + 256 * sizeof(WCHAR)];
        UINT64 align;
    } u;
    FSP_FSCTL_DIR_INFO *di = reinterpret_cast<FSP_FSCTL_DIR_INFO *>(u.b);
    size_t nlen = std::min<size_t>(wcslen(name), 255);
    std::memset(di, 0, sizeof *di);
    di->Size = UINT16(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + nlen * sizeof(WCHAR));
    d->fillInfo(n, &di->FileInfo);
    std::memcpy(di->FileNameBuf, name, nlen * sizeof(WCHAR));
    return FspFileSystemAddDirInfo(di, buf, len, pDone) != FALSE;
}

NTSTATUS ReadDirectory(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR pattern, PWSTR marker,
                       PVOID buf, ULONG len, PULONG pDone)
{
    DemoFs *d = fsOf(fs);
    Node *n = static_cast<Node *>(ctx);
    *pDone = 0;

    bool dotsDone = false;
    if (n != &d->root) {
        if (!marker) {
            if (!AddEntry(d, n, L".", buf, len, pDone)) return STATUS_SUCCESS;
            if (!AddEntry(d, n->parent, L"..", buf, len, pDone)) return STATUS_SUCCESS;
        } else if (0 == wcscmp(marker, L".")) {
            if (!AddEntry(d, n->parent, L"..", buf, len, pDone)) return STATUS_SUCCESS;
            marker = nullptr;
        } else if (0 == wcscmp(marker, L"..")) {
            marker = nullptr;
        }
        dotsDone = true;
    }
    (void)dotsDone;

    for (auto &c : n->children) {
        if (marker && cmpName(c->name.c_str(), int(c->name.size()), marker, -1) <= 0)
            continue;
        if (!AddEntry(d, c.get(), c->name.c_str(), buf, len, pDone))
            return STATUS_SUCCESS; // buffer full; kernel will come back with a marker
    }
    FspFileSystemAddDirInfo(nullptr, buf, len, pDone);
    return STATUS_SUCCESS;
}

HANDLE g_stopEvent = nullptr;

BOOL WINAPI CtrlHandler(DWORD)
{
    if (g_stopEvent)
        SetEvent(g_stopEvent);
    return TRUE;
}

void buildTree(DemoFs &d)
{
    d.root.dir = true;
    d.root.index = d.nextIndex++;

    d.add(&d.root, L"README.txt", false,
          "pandata-hfsmount stage 0 PoC: WinFsp host built with MinGW 7.3 (Qt 5.14.2 toolchain).\r\n");
    // Unicode names (NFC on the Windows side): Polish, Japanese, precomposed e-acute.
    d.add(&d.root, L"Zażółć gęślą jaźń.txt", false,
          "pl\r\n");
    d.add(&d.root, L"日本語.txt", false, "ja\r\n");
    d.add(&d.root, L"café.txt", false, "nfc\r\n");

    // 1 MiB + 123 bytes, deterministic pattern (verifiable hash, crosses 64K/4K boundaries).
    std::string big(1048576 + 123, '\0');
    uint32_t x = 0x12345678;
    for (auto &c : big) {
        x = x * 1664525u + 1013904223u;
        c = char(x >> 24);
    }
    Node *sub = d.add(&d.root, L"Folder", true);
    d.add(sub, L"big.bin", false, std::move(big));
    Node *deep = d.add(sub, L"Nested", true);
    for (int i = 0; i < 300; ++i) { // > one ReadDirectory buffer -> exercises Marker paging
        wchar_t nm[32];
        swprintf(nm, 32, L"file_%03d.txt", i);
        d.add(deep, nm, false, std::to_string(i) + "\r\n");
    }
}

} // namespace

int runDemoMount(const DemoMountOptions &opt)
{
    DemoFs d;
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    d.fileTime = (UINT64(ft.dwHighDateTime) << 32) | ft.dwLowDateTime;
    buildTree(d);

    ULONG sdSize = 0;
    // Owner/Group: Administrators; SYSTEM+Admins full, Everyone read+execute.
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FRFX;;;WD)", SDDL_REVISION_1,
            &d.sd, &sdSize)) {
        std::fprintf(stderr, "SDDL conversion failed: %lu\n", GetLastError());
        return 1;
    }
    d.sdSize = sdSize;

    FSP_FSCTL_VOLUME_PARAMS vp;
    std::memset(&vp, 0, sizeof vp);
    vp.Version = sizeof(FSP_FSCTL_VOLUME_PARAMS);
    vp.SectorSize = 512;
    vp.SectorsPerAllocationUnit = 8;
    vp.VolumeCreationTime = d.fileTime;
    vp.VolumeSerialNumber = UINT32(d.fileTime / (10000 * 1000));
    vp.FileInfoTimeout = 1000;
    vp.CaseSensitiveSearch = 0;
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 1;
    vp.ReadOnlyVolume = 1;
    vp.UmFileContextIsUserContext2 = 1;
    wcscpy_s(vp.FileSystemName, sizeof vp.FileSystemName / sizeof(WCHAR), L"HFS+");

    FSP_FILE_SYSTEM_INTERFACE iface;
    std::memset(&iface, 0, sizeof iface);
    iface.GetVolumeInfo = GetVolumeInfo;
    iface.GetSecurityByName = GetSecurityByName;
    iface.Create = Create;
    iface.Open = Open;
    iface.Overwrite = Overwrite;
    iface.Close = Close;
    iface.GetFileInfo = GetFileInfo;
    iface.GetSecurity = GetSecurity;
    iface.Read = Read;
    iface.ReadDirectory = ReadDirectory;

    if (opt.debugFlags)
        FspDebugLogSetHandle(GetStdHandle(STD_ERROR_HANDLE));

    FSP_FILE_SYSTEM *fs = nullptr;
    NTSTATUS st = FspFileSystemCreate(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME),
                                      &vp, &iface, &fs);
    if (!NT_SUCCESS(st)) {
        std::fprintf(stderr, "FspFileSystemCreate failed: 0x%08lX\n", (unsigned long)st);
        LocalFree(d.sd);
        return 1;
    }
    fs->UserContext = &d;
    FspFileSystemSetDebugLog(fs, opt.debugFlags);

    std::wstring mp = opt.mountPoint;
    st = FspFileSystemSetMountPoint(fs, (mp.empty() || mp == L"*") ? nullptr
                                                                  : const_cast<PWSTR>(mp.c_str()));
    if (!NT_SUCCESS(st)) {
        std::fprintf(stderr, "FspFileSystemSetMountPoint failed: 0x%08lX\n", (unsigned long)st);
        FspFileSystemDelete(fs);
        LocalFree(d.sd);
        return 1;
    }

    st = FspFileSystemStartDispatcher(fs, 0);
    if (!NT_SUCCESS(st)) {
        std::fprintf(stderr, "FspFileSystemStartDispatcher failed: 0x%08lX\n", (unsigned long)st);
        FspFileSystemDelete(fs);
        LocalFree(d.sd);
        return 1;
    }

    std::printf("MOUNTED %ls (demo, read-only). %s\n", FspFileSystemMountPoint(fs),
                opt.timeoutSec ? "Auto-unmount on timeout." : "Ctrl+C to unmount.");
    std::fflush(stdout);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    WaitForSingleObject(g_stopEvent, opt.timeoutSec ? opt.timeoutSec * 1000 : INFINITE);

    FspFileSystemStopDispatcher(fs);
    FspFileSystemDelete(fs);
    CloseHandle(g_stopEvent);
    g_stopEvent = nullptr;
    LocalFree(d.sd);
    std::printf("UNMOUNTED\n");
    return 0;
}

} // namespace hfsmount
