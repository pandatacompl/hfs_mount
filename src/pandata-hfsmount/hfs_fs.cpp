#include "hfs_fs.h"

#include "winfsp_mingw.h"

#include <sddl.h>
#include <shlobj.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "hfscore/decmpfs.h"
#include "hfscore/unicode.h"
#include "hfscore/volume.h"
#include "hfscore/volume_write.h"
#include "hfscore/winnames.h"

namespace hfsmount {

namespace {

using hfs::CatalogEntry;
using hfs::Err;
using hfs::Status;

// An object reached by a path.
struct Node
{
    CatalogEntry entry;                    // record as listed in its parent (hard link itself)
    CatalogEntry meta;                     // the object (hard link target, else == entry)
    std::vector<std::u16string> parentPath; // catalog names from the root to the parent
    bool isRoot = false;
};

struct SymInfo
{
    bool reparse = false; // exposed as a symlink reparse point
    bool dir = false;     // target is a folder inside the volume
    std::u16string windowsPath;
};

// Named stream (ADS) of a file or folder.
enum class StreamKind { Resource, AfpInfo, Xattr };
struct StreamEntry
{
    StreamKind kind;
    std::u16string winName;   // as shown in Windows (file:winName)
    std::u16string xattrName; // Xattr: name in the attributes B-tree
    uint64_t size = 0;
    uint64_t alloc = 0;
};

const std::u16string kAfpResource = u"AFP_Resource";
const std::u16string kAfpInfo = u"AFP_AfpInfo";
constexpr size_t kAfpInfoSize = 60;

// xattrs that are not shown as streams: compression internals, data that has its own stream
// (resource fork, Finder info) and macOS-private system attributes (ACLs, link chains).
bool hiddenXattr(const std::u16string &n)
{
    static const std::u16string sys = u"com.apple.system.";
    return n == u"com.apple.decmpfs" || n == u"com.apple.ResourceFork" ||
           n == u"com.apple.FinderInfo" || n.compare(0, sys.size(), sys) == 0;
}

// setFlags() value for FILE_ATTRIBUTE_HIDDEN coming from Windows. A dot-name is reported
// hidden by its name alone; storing that back as UF_HIDDEN would keep the file hidden in
// Finder after a rename to a name without the dot (macOS itself never sets it). So a
// requested Hidden on a dot-name leaves the flags unchanged; clearing still clears them.
int hiddenRequest(const std::u16string &catalogName, bool wantHidden, int otherwise)
{
    if (!wantHidden)
        return otherwise;
    return (!catalogName.empty() && catalogName[0] == u'.') ? -1 : 1;
}

// Read-write mount: value of an xattr / AFP_AfpInfo stream while handles are open on it.
// Applications write streams piecewise; the value is stored whole (setxattr semantics) on
// FlushFileBuffers and when the last handle closes. Shared by all handles of the stream.
struct XBuf
{
    uint32_t cnid = 0;
    StreamKind kind = StreamKind::Xattr; // Xattr or AfpInfo
    std::u16string xattrName;
    std::vector<uint8_t> data;
    bool dirty = false;
    bool deleted = false;
    int handles = 0;
};

struct FileCtx
{
    Node node;
    SymInfo sym;
    bool isStream = false;
    StreamEntry stream;     // isStream
    hfs::StreamPtr data;    // main data (files) or the stream's content (not for rwData)
    PVOID dirBuffer = nullptr;
    // read-write mount, regular file or its resource fork (AFP_Resource stream): data goes
    // through VolumeWriter (node.meta.cnid, fork rwFork)
    bool rwData = false;
    hfs::ForkType rwFork = hfs::ForkType::Data;
    std::shared_ptr<XBuf> xbuf; // read-write mount, xattr / AFP_AfpInfo stream
    bool counted = false;   // counted in HfsFs::opens
};

// Value limit of a buffered stream (the writer's xattr limit).
constexpr uint64_t kMaxXBuf = hfs::VolumeWriter::kMaxXattrSize;

// "\dir\file:stream[:$DATA]" -> main path + stream name ("" = main data stream).
// Windows names never contain ':' (HFS+ ':' is shown as U+F022), so any ':' in the last
// component separates the stream name.
bool splitStreamPath(PCWSTR path, std::wstring &mainPath, std::u16string &stream)
{
    mainPath = path;
    stream.clear();
    size_t slash = mainPath.find_last_of(L'\\');
    size_t colon = mainPath.find(L':', slash == std::wstring::npos ? 0 : slash);
    if (colon == std::wstring::npos)
        return false;
    std::wstring rest = mainPath.substr(colon + 1);
    mainPath.resize(colon);
    size_t c2 = rest.find(L':');
    if (c2 != std::wstring::npos)
        rest.resize(c2); // stream type; only $DATA exists here
    for (wchar_t ch : rest)
        stream.push_back(char16_t(ch));
    return true;
}

bool equalsNoCase(const std::u16string &a, const std::u16string &b)
{
    return a.size() == b.size() &&
           CompareStringOrdinal(reinterpret_cast<LPCWCH>(a.data()), int(a.size()),
                                reinterpret_cast<LPCWCH>(b.data()), int(b.size()), TRUE) == CSTR_EQUAL;
}

// IO_REPARSE_TAG_SYMLINK buffer (REPARSE_DATA_BUFFER, symbolic link variant).
#pragma pack(push, 1)
struct SymlinkReparseHeader
{
    ULONG  ReparseTag;
    USHORT ReparseDataLength;
    USHORT Reserved;
    USHORT SubstituteNameOffset;
    USHORT SubstituteNameLength;
    USHORT PrintNameOffset;
    USHORT PrintNameLength;
    ULONG  Flags;
};
#pragma pack(pop)
static_assert(sizeof(SymlinkReparseHeader) == 20, "REPARSE_DATA_BUFFER symlink header");
constexpr ULONG kSymlinkFlagRelative = 1;

class HfsFs
{
public:
    HfsFs(const hfs::Volume &v, const HfsMountOptions &o, hfs::VolumeWriter *w)
        : vol(v), opt(o), writer(w)
    {
        InitializeSRWLock(&lock);
        InitializeSRWLock(&opensLock);
    }

    const hfs::Volume &vol; // == writer->volume() when writable (same object for its lifetime)
    HfsMountOptions opt;
    hfs::VolumeWriter *writer; // null: read-only mount
    CatalogEntry root; // as at mount time (resolve() re-reads it on writable mounts)
    PSECURITY_DESCRIPTOR sd = nullptr;
    DWORD sdSize = 0;
    mutable std::atomic<uint64_t> ioErrors{0};
    // Reads take the lock shared, changes exclusive (VolumeWriter is not thread-safe, and
    // its B-tree changes must not run under a concurrent lookup).
    mutable SRWLOCK lock;
    std::map<uint64_t, int> opens; // cnid | fork << 32 -> open data / resource fork handles
    SRWLOCK opensLock;             // for `opens` (Open runs under the shared lock)
    mutable std::atomic<bool> reportedFailure{false};
    // (cnid, xattr name or u"\0AfpInfo") -> buffered stream; only under the exclusive lock
    std::map<std::pair<uint32_t, std::u16string>, std::shared_ptr<XBuf>> xbufs;

    static uint64_t openKey(uint32_t cnid, hfs::ForkType t)
    {
        return uint64_t(cnid) | (t == hfs::ForkType::Resource ? (1ull << 32) : 0);
    }
    void countOpen(FileCtx &c)
    {
        AcquireSRWLockExclusive(&opensLock);
        ++opens[openKey(c.node.meta.cnid, c.rwFork)];
        ReleaseSRWLockExclusive(&opensLock);
        c.counted = true;
    }
    // true when this was the last counted handle of the fork
    bool countClose(FileCtx &c)
    {
        if (!c.counted)
            return false;
        c.counted = false;
        AcquireSRWLockExclusive(&opensLock);
        bool last = false;
        auto it = opens.find(openKey(c.node.meta.cnid, c.rwFork));
        if (it != opens.end() && --it->second <= 0) {
            opens.erase(it);
            last = true;
        }
        ReleaseSRWLockExclusive(&opensLock);
        return last;
    }
    // Any fork of the file still open?
    bool busy(uint32_t cnid)
    {
        AcquireSRWLockShared(&opensLock);
        const bool b = opens.count(openKey(cnid, hfs::ForkType::Data)) ||
                       opens.count(openKey(cnid, hfs::ForkType::Resource));
        ReleaseSRWLockShared(&opensLock);
        return b;
    }
    // Open-unlinked file whose last handle just closed: gone now.
    void dropOrphan(uint32_t cnid)
    {
        if (writer && writer->isOrphan(cnid) && !busy(cnid)) {
            Status s = writer->removeOrphan(cnid);
            if (!s)
                writeResult(s, L"remove open-unlinked file");
        }
    }

    // ---- buffered xattr / AFP_AfpInfo streams (exclusive lock held)
    static std::u16string xbufName(const StreamEntry &se)
    {
        return se.kind == StreamKind::AfpInfo ? std::u16string(1, u'\0') + u"AfpInfo" : se.xattrName;
    }
    NTSTATUS attachXBuf(FileCtx &c, const wchar_t *what)
    {
        const uint32_t cnid = c.node.meta.cnid;
        auto key = std::make_pair(cnid, xbufName(c.stream));
        std::shared_ptr<XBuf> &x = xbufs[key];
        if (!x) {
            std::shared_ptr<XBuf> n = std::make_shared<XBuf>();
            n->cnid = cnid;
            n->kind = c.stream.kind;
            n->xattrName = c.stream.xattrName;
            if (n->kind == StreamKind::AfpInfo) {
                afpInfo(c.node.meta, n->data); // empty if no Finder info yet
            } else {
                Status s = vol.readXattr(cnid, n->xattrName, n->data, kMaxXBuf);
                if (s.code == Err::NotFound)
                    s = Status::success(); // being created
                if (!s) {
                    xbufs.erase(key);
                    return toNt(s, what);
                }
            }
            x = n;
        }
        ++x->handles;
        c.xbuf = x;
        return STATUS_SUCCESS;
    }
    NTSTATUS commitXBuf(XBuf &x, const wchar_t *what)
    {
        if (!x.dirty || x.deleted)
            return STATUS_SUCCESS;
        Status s;
        if (x.kind == StreamKind::AfpInfo) {
            // AFP_AfpInfo (60 bytes): signature 'AFP\0', Finder info at 16..47.
            if (!x.data.empty() && (x.data.size() < 4 || std::memcmp(x.data.data(), "AFP", 4) != 0)) {
                std::fprintf(stderr, "error: %ls: AFP_AfpInfo without the 'AFP' signature, not stored\n",
                             what ? what : L"?");
                x.dirty = false;
                return STATUS_INVALID_PARAMETER;
            }
            uint8_t fi[32] = {};
            if (x.data.size() > 16)
                std::memcpy(fi, x.data.data() + 16, std::min<size_t>(32, x.data.size() - 16));
            s = writer->setFinderInfo(x.cnid, fi);
        } else {
            s = writer->setXattr(x.cnid, x.xattrName, x.data.data(), x.data.size());
        }
        if (s || s.code == Err::NotFound) // NotFound: the file is gone meanwhile
            x.dirty = false;
        return s.code == Err::NotFound ? STATUS_SUCCESS : writeResult(s, what);
    }
    void releaseXBuf(FileCtx &c, const wchar_t *what)
    {
        if (!c.xbuf)
            return;
        std::shared_ptr<XBuf> x = std::move(c.xbuf);
        if (--x->handles > 0)
            return;
        commitXBuf(*x, what);
        auto it = xbufs.find(std::make_pair(x->cnid, x->kind == StreamKind::AfpInfo
                                                          ? std::u16string(1, u'\0') + u"AfpInfo"
                                                          : x->xattrName));
        if (it != xbufs.end() && it->second == x)
            xbufs.erase(it);
    }
    void commitAllXBufs()
    {
        for (auto &kv : xbufs)
            commitXBuf(*kv.second, L"flush stream");
    }

    bool reparseMode() const { return opt.symlinks == SymlinkMode::Reparse; }
    bool rw() const { return writer != nullptr; }

    // Re-reads a node's records (read-write mounts: they change under open handles).
    NTSTATUS refresh(Node &n, const wchar_t *what) const
    {
        if (!writer)
            return STATUS_SUCCESS;
        CatalogEntry e;
        Status s = vol.getByCnid(n.entry.cnid, e);
        if (s.code == Err::NotFound && n.meta.cnid != n.entry.cnid) {
            // The link this handle was opened by is gone; the file itself may live on
            // (other links, or open-unlinked).
            s = vol.getByCnid(n.meta.cnid, e);
            if (!s)
                return toNt(s, what);
            n.meta = e;
            return STATUS_SUCCESS;
        }
        if (!s)
            return toNt(s, what);
        n.entry = e;
        if (e.isFileHardLink() || e.isDirHardLink()) {
            s = vol.resolveHardLink(e, n.meta);
            if (!s)
                return toNt(s, what);
        } else {
            n.meta = e;
        }
        return STATUS_SUCCESS;
    }

    NTSTATUS writeResult(const Status &s, const wchar_t *what) const
    {
        if (s.code == Err::Denied && writer && writer->failed() && !reportedFailure.exchange(true))
            std::fprintf(stderr, "ERROR: volume switched to read-only: %s\n", writer->failure().c_str());
        return toNt(s, what);
    }

    NTSTATUS toNt(const Status &s, const wchar_t *what) const
    {
        switch (s.code) {
        case Err::Ok: return STATUS_SUCCESS;
        case Err::NotFound: return STATUS_OBJECT_NAME_NOT_FOUND;
        case Err::NotDir: return STATUS_OBJECT_PATH_NOT_FOUND;
        case Err::IsDir: return STATUS_FILE_IS_A_DIRECTORY;
        case Err::Invalid: return STATUS_OBJECT_NAME_INVALID;
        case Err::Unsupported: return STATUS_NOT_SUPPORTED;
        case Err::Exists: return STATUS_OBJECT_NAME_COLLISION;
        case Err::NotEmpty: return STATUS_DIRECTORY_NOT_EMPTY;
        case Err::NoSpace: return STATUS_DISK_FULL;
        case Err::Denied: return STATUS_ACCESS_DENIED;
        case Err::Io:
        case Err::Corrupt:
            break;
        }
        ++ioErrors;
        const NTSTATUS nt = s.code == Err::Io ? STATUS_IO_DEVICE_ERROR : STATUS_FILE_CORRUPT_ERROR;
        std::fprintf(stderr, "error: %ls: %s -> NTSTATUS 0x%08lX\n", what ? what : L"?",
                     hfs::describe(s).c_str(), (unsigned long)nt);
        return nt;
    }

    // Child of folder `parent` by Windows name.
    NTSTATUS lookupChild(uint32_t parent, const std::u16string &winName, CatalogEntry &out,
                         const wchar_t *what) const
    {
        bool pua = false;
        std::u16string cat = hfs::windowsToCatalogName(winName, &pua);
        Status s = vol.lookup(parent, cat, out);
        if (s.code == Err::NotFound && pua)
            s = vol.lookup(parent, winName, out); // name literally contains PUA characters
        if (s && hfs::isHiddenMetadata(parent, out.name))
            return STATUS_OBJECT_NAME_NOT_FOUND;
        return toNt(s, what);
    }

    // entry -> Node (hard links resolved)
    NTSTATUS makeNode(const CatalogEntry &e, std::vector<std::u16string> parentPath, Node &n,
                      const wchar_t *what) const
    {
        n.entry = e;
        n.parentPath = std::move(parentPath);
        n.isRoot = false;
        if (e.isFileHardLink() || e.isDirHardLink()) {
            Status s = vol.resolveHardLink(e, n.meta);
            if (!s)
                return toNt(s, what);
        } else {
            n.meta = e;
        }
        return STATUS_SUCCESS;
    }

    NTSTATUS resolve(PCWSTR path, Node &out) const
    {
        std::vector<std::u16string> comps;
        std::u16string cur;
        for (const wchar_t *p = path; *p; ++p) {
            if (*p == L'\\') {
                if (!cur.empty())
                    comps.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(char16_t(*p));
            }
        }
        if (!cur.empty())
            comps.push_back(cur);

        Node n;
        n.entry = n.meta = root;
        n.isRoot = true;
        if (writer) {
            Status rs = vol.getByCnid(hfs::kRootFolderID, n.entry); // dates/valence change
            if (!rs)
                return toNt(rs, path);
            n.meta = n.entry;
        }
        for (size_t i = 0; i < comps.size(); ++i) {
            const bool last = i + 1 == comps.size();
            if (!n.meta.folder)
                return STATUS_OBJECT_PATH_NOT_FOUND;
            CatalogEntry e;
            NTSTATUS st = lookupChild(n.meta.cnid, comps[i], e, path);
            if (st == STATUS_OBJECT_NAME_NOT_FOUND && !last)
                return STATUS_OBJECT_PATH_NOT_FOUND;
            if (!NT_SUCCESS(st))
                return st;
            std::vector<std::u16string> pp = n.parentPath;
            if (!n.isRoot)
                pp.push_back(n.entry.name);
            Node next;
            st = makeNode(e, std::move(pp), next, path);
            if (!NT_SUCCESS(st))
                return st;
            n = std::move(next);
        }
        out = std::move(n);
        return STATUS_SUCCESS;
    }

    SymInfo symlinkInfo(const Node &n) const
    {
        SymInfo si;
        if (!reparseMode() || !n.meta.isSymlink())
            return si;
        std::string target;
        if (!vol.readSymlink(n.meta, target))
            return si; // unreadable: shown as a regular file
        hfs::SymlinkTarget t = hfs::mapSymlinkTarget(target, n.parentPath, vol.volumeName());
        if (!t.valid)
            return si;
        si.reparse = true;
        si.windowsPath = t.windowsPath;
        if (t.insideVolume) {
            CatalogEntry e;
            if (t.rootComponents.empty())
                si.dir = true;
            else if (vol.resolvePath(t.rootComponents, e))
                si.dir = e.folder || e.isDirHardLink();
        }
        return si;
    }

    // Size of the file contents as applications see it (uncompressed size for decmpfs).
    uint64_t dataSize(const CatalogEntry &m) const
    {
        if (m.isCompressed()) {
            std::vector<uint8_t> x;
            hfs::DecmpfsHeader h;
            if (vol.readXattr(m.cnid, u"com.apple.decmpfs", x, 1 << 20) &&
                h.parse(x.data(), x.size()))
                return h.size;
        }
        return m.dataFork.logicalSize;
    }

    uint64_t roundToBlock(uint64_t n) const
    {
        uint64_t b = vol.header().blockSize;
        return (n + b - 1) / b * b;
    }

    // AFP_AfpInfo stream (Samba vfs_fruit / SFM layout, 60 bytes) carrying the 32-byte Finder
    // info; false when the Finder info is empty. Fields macOS hides from com.apple.FinderInfo
    // (document id, date added, write generation; symlink type/creator) are zeroed.
    static bool afpInfo(const CatalogEntry &m, std::vector<uint8_t> &out)
    {
        uint8_t fi[32];
        std::memcpy(fi, m.userInfo, 16);
        std::memcpy(fi + 16, m.finderInfo, 16);
        std::memset(fi + 16, 0, 8);  // document_id, date_added
        std::memset(fi + 28, 0, 4);  // write_gen_counter
        if (m.isSymlink())
            std::memset(fi, 0, 8);
        // Linux hfsplus stamps every file with type/creator '????' (its default): no
        // information, not worth a stream on every file.
        if (std::memcmp(fi, "????????", 8) == 0)
            std::memset(fi, 0, 8);
        bool any = false;
        for (uint8_t b : fi)
            any |= b != 0;
        if (!any)
            return false;
        out.assign(kAfpInfoSize, 0);
        out[0] = 'A'; out[1] = 'F'; out[2] = 'P'; out[3] = 0; // signature
        out[6] = 0x01;                                          // version 0x00000100 (BE)
        out[12] = 0x80;                                         // backup time: never
        std::memcpy(out.data() + 16, fi, 32);
        return true;
    }

    // Named streams of an object (hard links: of the target).
    NTSTATUS listStreams(const Node &n, std::vector<StreamEntry> &out, const wchar_t *what) const
    {
        out.clear();
        const CatalogEntry &m = n.meta;
        if (m.isSymlink())
            return STATUS_SUCCESS;
        if (!m.folder && !m.isCompressed() && m.resourceFork.logicalSize) {
            StreamEntry s{StreamKind::Resource, kAfpResource, {}, m.resourceFork.logicalSize,
                          uint64_t(m.resourceFork.totalBlocks) * vol.header().blockSize};
            out.push_back(s);
        }
        std::vector<uint8_t> afp;
        if (afpInfo(m, afp))
            out.push_back(StreamEntry{StreamKind::AfpInfo, kAfpInfo, {}, kAfpInfoSize, kAfpInfoSize});
        if (m.flags & hfs::kHasAttributes) {
            std::vector<hfs::XattrInfo> xs;
            Status s = vol.listXattrs(m.cnid, xs);
            if (!s)
                return toNt(s, what);
            for (const hfs::XattrInfo &x : xs) {
                if (hiddenXattr(x.name))
                    continue;
                std::u16string wn = hfs::catalogToWindowsName(hfs::posixToCatalogName(x.name));
                out.push_back(StreamEntry{StreamKind::Xattr, wn, x.name, x.size, roundToBlock(x.size)});
            }
        }
        return STATUS_SUCCESS;
    }

    NTSTATUS findStream(const Node &n, const std::u16string &name, StreamEntry &out,
                        const wchar_t *what) const
    {
        std::vector<StreamEntry> all;
        NTSTATUS st = listStreams(n, all, what);
        if (!NT_SUCCESS(st))
            return st;
        for (const StreamEntry &s : all)
            if (s.winName == name) {
                out = s;
                return STATUS_SUCCESS;
            }
        for (const StreamEntry &s : all)
            if (equalsNoCase(s.winName, name)) {
                out = s;
                return STATUS_SUCCESS;
            }
        return STATUS_OBJECT_NAME_NOT_FOUND;
    }

    NTSTATUS openStream(const Node &n, const StreamEntry &se, hfs::StreamPtr &out,
                        const wchar_t *what) const
    {
        Status s;
        switch (se.kind) {
        case StreamKind::Resource:
            s = vol.openResource(n.meta, out);
            break;
        case StreamKind::AfpInfo: {
            std::vector<uint8_t> afp;
            afpInfo(n.meta, afp);
            out = std::make_shared<hfs::MemoryStream>(std::move(afp));
            break;
        }
        case StreamKind::Xattr:
            s = vol.openXattr(n.meta.cnid, se.xattrName, out);
            break;
        }
        return toNt(s, what);
    }

    void fillInfo(const Node &n, const SymInfo &si, FSP_FSCTL_FILE_INFO *fi) const
    {
        std::memset(fi, 0, sizeof *fi);
        const CatalogEntry &m = n.meta;
        fi->FileAttributes = n.isRoot ? FILE_ATTRIBUTE_DIRECTORY
                                      : hfs::windowsAttributes(n.entry.name, m, si.reparse, si.dir);
        // writable mount: compressed files stay read-only (TZ: no compressed writing)
        if (writer && !m.folder && m.isCompressed()) {
            fi->FileAttributes |= FILE_ATTRIBUTE_READONLY;
            fi->FileAttributes &= ~FILE_ATTRIBUTE_NORMAL;
        }
        fi->ReparseTag = si.reparse ? IO_REPARSE_TAG_SYMLINK : 0;
        if (!m.folder && !si.reparse) {
            if (m.isCompressed()) {
                fi->FileSize = dataSize(m);
                fi->AllocationSize = roundToBlock(fi->FileSize);
            } else {
                fi->FileSize = m.dataFork.logicalSize;
                fi->AllocationSize = uint64_t(m.dataFork.totalBlocks) * vol.header().blockSize;
            }
        }
        uint64_t write = hfs::macToFileTime(m.contentModDate);
        uint64_t create = hfs::macToFileTime(m.createDate);
        uint64_t change = hfs::macToFileTime(std::max(m.attributeModDate, m.contentModDate));
        uint64_t access = hfs::macToFileTime(m.accessDate);
        fi->LastWriteTime = write;
        fi->CreationTime = create ? create : write;
        fi->ChangeTime = change;
        fi->LastAccessTime = access ? access : write;
        fi->IndexNumber = m.cnid;
    }

    // FileInfo of a named-stream handle: the object's times and attributes (never a
    // directory / reparse point), the stream's size.
    void fillStreamInfo(const FileCtx &c, FSP_FSCTL_FILE_INFO *fi) const
    {
        fillInfo(c.node, SymInfo(), fi);
        fi->FileAttributes &= ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT);
        if (!fi->FileAttributes)
            fi->FileAttributes = FILE_ATTRIBUTE_NORMAL;
        fi->ReparseTag = 0;
        if (c.xbuf) {
            fi->FileSize = c.xbuf->data.size();
            fi->AllocationSize = roundToBlock(fi->FileSize);
        } else if (c.rwData && c.rwFork == hfs::ForkType::Resource) {
            fi->FileSize = c.node.meta.resourceFork.logicalSize;
            fi->AllocationSize = uint64_t(c.node.meta.resourceFork.totalBlocks) * vol.header().blockSize;
        } else {
            fi->FileSize = c.data ? c.data->size() : c.stream.size;
            fi->AllocationSize = std::max<uint64_t>(c.stream.alloc, roundToBlock(fi->FileSize));
        }
    }

    // Size of the fork a read-write data handle works on.
    static uint64_t rwSize(const FileCtx &c)
    {
        return c.rwFork == hfs::ForkType::Resource ? c.node.meta.resourceFork.logicalSize
                                                   : c.node.meta.dataFork.logicalSize;
    }

    NTSTATUS copySecurity(PSECURITY_DESCRIPTOR out, SIZE_T *pSize) const
    {
        if (!pSize)
            return STATUS_SUCCESS;
        if (*pSize < sdSize) {
            *pSize = sdSize;
            return STATUS_BUFFER_OVERFLOW;
        }
        *pSize = sdSize;
        if (out)
            std::memcpy(out, sd, sdSize);
        return STATUS_SUCCESS;
    }

    static NTSTATUS fillReparse(const SymInfo &si, PVOID buffer, PSIZE_T pSize)
    {
        if (!si.reparse)
            return STATUS_NOT_A_REPARSE_POINT;
        const size_t nameBytes = si.windowsPath.size() * sizeof(WCHAR);
        const size_t need = sizeof(SymlinkReparseHeader) + 2 * nameBytes;
        if (buffer) {
            if (*pSize < need)
                return STATUS_BUFFER_TOO_SMALL;
            SymlinkReparseHeader h;
            h.ReparseTag = IO_REPARSE_TAG_SYMLINK;
            h.ReparseDataLength = USHORT(need - 8);
            h.Reserved = 0;
            h.SubstituteNameOffset = 0;
            h.SubstituteNameLength = USHORT(nameBytes);
            h.PrintNameOffset = USHORT(nameBytes);
            h.PrintNameLength = USHORT(nameBytes);
            h.Flags = kSymlinkFlagRelative;
            uint8_t *b = static_cast<uint8_t *>(buffer);
            std::memcpy(b, &h, sizeof h);
            std::memcpy(b + sizeof h, si.windowsPath.data(), nameBytes);
            std::memcpy(b + sizeof h + nameBytes, si.windowsPath.data(), nameBytes);
        }
        // FspFileSystemFindReparsePoint (GetSecurityByName: a path through a symlink) asks
        // "is it a reparse point?" with buffer and pSize both NULL.
        if (pSize)
            *pSize = need;
        return STATUS_SUCCESS;
    }
};

HfsFs *fsOf(FSP_FILE_SYSTEM *fs) { return static_cast<HfsFs *>(fs->UserContext); }

// Volume lock for one callback: shared for reads, exclusive for changes.
class Guard
{
public:
    Guard(const HfsFs *h, bool exclusive) : m_l(&h->lock), m_x(exclusive)
    {
        if (m_x)
            AcquireSRWLockExclusive(m_l);
        else
            AcquireSRWLockShared(m_l);
    }
    ~Guard()
    {
        if (m_x)
            ReleaseSRWLockExclusive(m_l);
        else
            ReleaseSRWLockShared(m_l);
    }
    Guard(const Guard &) = delete;
    Guard &operator=(const Guard &) = delete;

private:
    SRWLOCK *m_l;
    bool m_x;
};

// ---------------------------------------------------------------- WinFsp callbacks

NTSTATUS GetVolumeInfo(FSP_FILE_SYSTEM *fs, FSP_FSCTL_VOLUME_INFO *vi)
{
    HfsFs *h = fsOf(fs);
    Guard g(h, false);
    const hfs::VolumeHeader &vh = h->vol.header();
    std::memset(vi, 0, sizeof *vi);
    vi->TotalSize = uint64_t(vh.totalBlocks) * vh.blockSize;
    vi->FreeSize = uint64_t(vh.freeBlocks) * vh.blockSize;
    std::u16string label = hfs::catalogToWindowsName(h->vol.volumeName());
    size_t n = std::min<size_t>(label.size(), sizeof vi->VolumeLabel / sizeof(WCHAR));
    std::memcpy(vi->VolumeLabel, label.data(), n * sizeof(WCHAR));
    vi->VolumeLabelLength = UINT16(n * sizeof(WCHAR));
    return STATUS_SUCCESS;
}

#ifndef STATUS_INVALID_VOLUME_LABEL
#define STATUS_INVALID_VOLUME_LABEL ((NTSTATUS)0xC0000086L)
#endif

// Explorer "Rename" of the drive / label command / SetVolumeLabel(): renames the HFS+ volume
// (the root folder's catalog name). HFS+ names cannot be empty: clearing the label is refused.
NTSTATUS SetVolumeLabel(FSP_FILE_SYSTEM *fs, PWSTR label, FSP_FSCTL_VOLUME_INFO *vi)
{
    HfsFs *h = fsOf(fs);
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    {
        Guard g(h, true);
        std::u16string win(reinterpret_cast<const char16_t *>(label));
        if (win.empty())
            return STATUS_INVALID_VOLUME_LABEL;
        Status s = h->writer->setVolumeName(hfs::windowsToCatalogName(win));
        if (s.code == Err::Invalid)
            return STATUS_INVALID_VOLUME_LABEL;
        if (!s)
            return h->writeResult(s, L"volume label");
    }
    return GetVolumeInfo(fs, vi);
}

NTSTATUS GetReparsePointByName(FSP_FILE_SYSTEM *fs, PVOID, PWSTR name, BOOLEAN, PVOID buffer,
                               PSIZE_T pSize)
{
    HfsFs *h = fsOf(fs);
    Node n;
    NTSTATUS st = h->resolve(name, n);
    if (!NT_SUCCESS(st))
        return st;
    return HfsFs::fillReparse(h->symlinkInfo(n), buffer, pSize);
}

NTSTATUS GetSecurityByName(FSP_FILE_SYSTEM *fs, PWSTR name, PUINT32 pAttr,
                           PSECURITY_DESCRIPTOR sd, SIZE_T *pSdSize)
{
    HfsFs *h = fsOf(fs);
    Guard g(h, false); // GetReparsePointByName below runs under this lock
    std::wstring mainPath;
    std::u16string streamName;
    const bool streamPath = splitStreamPath(name, mainPath, streamName) && !streamName.empty();
    Node n;
    NTSTATUS st = h->resolve(mainPath.c_str(), n);
    if (!NT_SUCCESS(st)) {
        // A path component may be a symlink: let WinFsp reparse through it.
        if (!streamPath && h->reparseMode() &&
            (st == STATUS_OBJECT_PATH_NOT_FOUND || st == STATUS_OBJECT_NAME_NOT_FOUND) &&
            FspFileSystemFindReparsePoint(fs, GetReparsePointByName, nullptr, name, pAttr))
            return STATUS_REPARSE;
        return st;
    }
    if (streamPath) {
        StreamEntry se;
        st = h->findStream(n, streamName, se, name);
        if (!NT_SUCCESS(st))
            return st;
    }
    if (pAttr) {
        FSP_FSCTL_FILE_INFO fi;
        h->fillInfo(n, h->symlinkInfo(n), &fi);
        *pAttr = fi.FileAttributes;
        // a stream of a folder is a file (WinFsp checks FILE_NON_DIRECTORY_FILE against this)
        if (streamPath)
            *pAttr &= ~(FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT);
    }
    return h->copySecurity(sd, pSdSize);
}

// File name normalization (case-insensitive volumes): tells WinFsp the on-disk case of the
// opened path. Without it the FSD keeps the upper-cased name, which Explorer shows in change
// notifications while copying and GetFinalPathNameByHandle returns. The normalized name may
// only differ in case from `name`; anything else (NFC typed vs NFD stored, a literal PUA
// name) is left to WinFsp's default. `stream` = the opened named stream, if any.
void setNormalizedName(const HfsFs *h, PCWSTR name, const Node &n, const StreamEntry *stream,
                       FSP_FSCTL_FILE_INFO *fi)
{
    if (h->vol.caseSensitive())
        return;
    std::u16string norm;
    for (const std::u16string &comp : n.parentPath) {
        norm.push_back(u'\\');
        norm += hfs::catalogToWindowsName(comp);
    }
    if (!n.isRoot) {
        norm.push_back(u'\\');
        norm += hfs::catalogToWindowsName(n.entry.name);
    }
    if (norm.empty())
        norm = u"\\";
    std::u16string orig(reinterpret_cast<const char16_t *>(name));
    if (stream) {
        // keep the ":stream[:$DATA]" suffix as given, with the stream's own case
        size_t slash = orig.find_last_of(u'\\');
        size_t colon = orig.find(u':', slash == std::u16string::npos ? 0 : slash);
        if (colon == std::u16string::npos)
            return;
        std::u16string suffix = orig.substr(colon);
        size_t end = suffix.find(u':', 1);
        std::u16string given = suffix.substr(1, end == std::u16string::npos ? end : end - 1);
        if (equalsNoCase(given, stream->winName))
            suffix.replace(1, given.size(), stream->winName);
        norm += suffix;
    }
    if (!equalsNoCase(norm, orig))
        return;
    FSP_FSCTL_OPEN_FILE_INFO *oi = FspFileSystemGetOpenFileInfo(fi);
    const size_t bytes = norm.size() * sizeof(WCHAR);
    if (!oi->NormalizedName || bytes > oi->NormalizedNameSize)
        return;
    std::memcpy(oi->NormalizedName, norm.data(), bytes);
    oi->NormalizedNameSize = UINT16(bytes);
}

NTSTATUS Open(FSP_FILE_SYSTEM *fs, PWSTR name, UINT32 createOptions, UINT32 grantedAccess,
               PVOID *pCtx, FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    // ReadOnlyVolume alone does not stop a handle opened for writing from modifying cached
    // pages (seen with WinFsp 2.x: the change stays visible until the cache drops it). Refuse
    // write access at open, like NTFS on write-protected media.
    if (!h->rw() && (grantedAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA | FILE_WRITE_EA |
                                      FILE_WRITE_ATTRIBUTES | DELETE | WRITE_DAC | WRITE_OWNER)))
        return STATUS_MEDIA_WRITE_PROTECTED;
    const bool wantsData = (grantedAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA)) != 0;
    std::unique_ptr<FileCtx> c(new FileCtx);
    std::wstring mainPath;
    std::u16string streamName;
    c->isStream = splitStreamPath(name, mainPath, streamName) && !streamName.empty();
    // Writable streams share buffers (HfsFs::xbufs): opening one takes the exclusive lock.
    Guard g(h, h->rw() && c->isStream);
    NTSTATUS st = h->resolve(mainPath.c_str(), c->node);
    if (!NT_SUCCESS(st))
        return st;
    if (c->isStream) {
        st = h->findStream(c->node, streamName, c->stream, name);
        if (!NT_SUCCESS(st))
            return st;
        if (createOptions & FILE_DIRECTORY_FILE)
            return STATUS_NOT_A_DIRECTORY;
        if (h->rw()) {
            // Stage 8: resource fork through the writer, xattrs / Finder info buffered.
            if (c->stream.kind == StreamKind::Resource) {
                if (c->node.meta.isCompressed()) {
                    if (wantsData || (grantedAccess & DELETE))
                        return STATUS_ACCESS_DENIED; // holds the compressed data
                    st = h->openStream(c->node, c->stream, c->data, name);
                } else {
                    c->rwData = true;
                    c->rwFork = hfs::ForkType::Resource;
                    h->countOpen(*c);
                }
            } else {
                st = h->attachXBuf(*c, name);
            }
        } else {
            st = h->openStream(c->node, c->stream, c->data, name);
        }
        if (!NT_SUCCESS(st))
            return st;
        h->fillStreamInfo(*c, fi);
        setNormalizedName(h, name, c->node, &c->stream, fi);
        *pCtx = c.release();
        return STATUS_SUCCESS;
    }
    c->sym = h->symlinkInfo(c->node);
    h->fillInfo(c->node, c->sym, fi);
    const bool dirLike = (fi->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if ((createOptions & FILE_DIRECTORY_FILE) && !dirLike)
        return STATUS_NOT_A_DIRECTORY;
    if ((createOptions & FILE_NON_DIRECTORY_FILE) && dirLike)
        return STATUS_FILE_IS_A_DIRECTORY;
    if (!c->node.meta.folder) {
        // Symlinks keep their raw data fork (the target path) in --symlinks file mode.
        Status s;
        if (c->node.meta.isSymlink()) {
            if (h->rw() && wantsData)
                return STATUS_ACCESS_DENIED; // the link target is not edited through the data
            std::shared_ptr<hfs::Fork> f;
            s = h->vol.openFork(c->node.meta, hfs::ForkType::Data, f);
            if (s)
                c->data = std::make_shared<hfs::ForkStream>(f);
        } else if (h->rw() && !c->node.meta.isCompressed()) {
            c->rwData = true; // reads and writes through VolumeWriter
        } else {
            if (h->rw() && wantsData)
                return STATUS_ACCESS_DENIED; // compressed: read-only (TZ)
            s = h->vol.openData(c->node.meta, c->data);
        }
        if (!s)
            return h->toNt(s, name);
        // a decmpfs header that lies about the size must not leave FileSize != data size
        if (c->data)
            fi->FileSize = c->data->size();
        if (c->rwData)
            h->countOpen(*c);
    }
    setNormalizedName(h, name, c->node, nullptr, fi);
    *pCtx = c.release();
    return STATUS_SUCCESS;
}

NTSTATUS GetStreamInfo(FSP_FILE_SYSTEM *fs, PVOID ctx, PVOID buf, ULONG len, PULONG pDone)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    *pDone = 0;
    Guard g(h, false);
    FileCtx cur = *c; // shared lock: do not modify the handle
    NTSTATUS rs = h->refresh(cur.node, L"stream list");
    if (!NT_SUCCESS(rs))
        return rs;
    c = &cur;
    std::vector<StreamEntry> all;
    NTSTATUS st = h->listStreams(c->node, all, L"stream list");
    if (!NT_SUCCESS(st))
        return st;
    union {
        UINT8 b[sizeof(FSP_FSCTL_STREAM_INFO) + 256 * sizeof(WCHAR)];
        UINT64 align;
    } u;
    FSP_FSCTL_STREAM_INFO *si = reinterpret_cast<FSP_FSCTL_STREAM_INFO *>(u.b);
    auto add = [&](const std::u16string &n, uint64_t size, uint64_t alloc) {
        size_t nl = std::min<size_t>(n.size(), 255);
        std::memset(si, 0, sizeof *si);
        si->Size = UINT16(sizeof(FSP_FSCTL_STREAM_INFO) + nl * sizeof(WCHAR));
        si->StreamSize = size;
        si->StreamAllocationSize = alloc;
        std::memcpy(si->StreamNameBuf, n.data(), nl * sizeof(WCHAR));
        return FspFileSystemAddStreamInfo(si, buf, len, pDone) != FALSE;
    };
    if (!c->node.meta.folder) {
        FSP_FSCTL_FILE_INFO fi;
        h->fillInfo(c->node, c->sym, &fi);
        if (!add(u"", fi.FileSize, fi.AllocationSize))
            return STATUS_SUCCESS; // buffer full: WinFsp reports STATUS_BUFFER_OVERFLOW
    }
    for (const StreamEntry &s : all)
        if (!add(s.winName, s.size, s.alloc))
            return STATUS_SUCCESS;
    FspFileSystemAddStreamInfo(nullptr, buf, len, pDone);
    return STATUS_SUCCESS;
}

// ---- write path (stage 6). FspFileSystemOpCreate requires Create, Open AND Overwrite, even
// on a read-only volume.

// "\a\b\leaf" -> "\a\b", "leaf" (parent of a top-level name is "\")
void splitParent(const std::wstring &path, std::wstring &parent, std::u16string &leaf)
{
    size_t slash = path.find_last_of(L'\\');
    parent = slash == std::wstring::npos || slash == 0 ? L"\\" : path.substr(0, slash);
    std::wstring l = slash == std::wstring::npos ? path : path.substr(slash + 1);
    leaf.assign(l.begin(), l.end());
}

std::vector<std::u16string> childPath(const Node &parent)
{
    std::vector<std::u16string> pp = parent.parentPath;
    if (!parent.isRoot)
        pp.push_back(parent.entry.name);
    return pp;
}

// Refreshes the handle's node and fills FileInfo (after a change).
NTSTATUS infoAfter(HfsFs *h, FileCtx *c, FSP_FSCTL_FILE_INFO *fi, const wchar_t *what)
{
    NTSTATUS st = h->refresh(c->node, what);
    if (!NT_SUCCESS(st))
        return st;
    if (fi) {
        if (c->isStream)
            h->fillStreamInfo(*c, fi);
        else
            h->fillInfo(c->node, c->sym, fi);
    }
    return STATUS_SUCCESS;
}

// New named stream of an existing file / folder (stage 8): AFP_Resource (empty resource fork
// of a file), AFP_AfpInfo (Finder info), anything else = an extended attribute of that name
// (created empty right away, so other handles and the stream list see it).
NTSTATUS createStream(HfsFs *h, PWSTR name, const std::wstring &mainPath,
                      const std::u16string &streamName, UINT32 createOptions,
                      UINT64 allocationSize, PVOID *pCtx, FSP_FSCTL_FILE_INFO *fi)
{
    if (createOptions & FILE_DIRECTORY_FILE)
        return STATUS_NOT_A_DIRECTORY;
    std::unique_ptr<FileCtx> c(new FileCtx);
    NTSTATUS st = h->resolve(mainPath.c_str(), c->node);
    if (!NT_SUCCESS(st))
        return st;
    const CatalogEntry &m = c->node.meta;
    if (m.isSymlink() || (h->symlinkInfo(c->node).reparse))
        return STATUS_ACCESS_DENIED;
    StreamEntry existing;
    if (NT_SUCCESS(h->findStream(c->node, streamName, existing, name)))
        return STATUS_OBJECT_NAME_COLLISION;
    c->isStream = true;
    if (equalsNoCase(streamName, kAfpResource)) {
        if (m.folder || m.isCompressed())
            return STATUS_ACCESS_DENIED;
        c->stream = StreamEntry{StreamKind::Resource, kAfpResource, {}, 0, 0};
        if (allocationSize) {
            Status s = h->writer->setAllocation(m.cnid, allocationSize, hfs::ForkType::Resource);
            if (!s)
                return h->writeResult(s, name);
        }
        c->rwData = true;
        c->rwFork = hfs::ForkType::Resource;
    } else if (equalsNoCase(streamName, kAfpInfo)) {
        c->stream = StreamEntry{StreamKind::AfpInfo, kAfpInfo, {}, 0, 0};
    } else {
        const std::u16string xname = hfs::catalogToPosixName(hfs::windowsToCatalogName(streamName));
        if (hiddenXattr(xname))
            return STATUS_ACCESS_DENIED;
        Status s = h->writer->setXattr(m.cnid, xname, nullptr, 0, hfs::VolumeWriter::XattrMode::Create);
        if (!s)
            return s.code == Err::Invalid ? STATUS_OBJECT_NAME_INVALID : h->writeResult(s, name);
        c->stream = StreamEntry{StreamKind::Xattr, streamName, xname, 0, 0};
    }
    if (!NT_SUCCESS(st = infoAfter(h, c.get(), nullptr, name)))
        return st;
    if (c->rwData)
        h->countOpen(*c);
    else if (!NT_SUCCESS(st = h->attachXBuf(*c, name)))
        return st;
    h->fillStreamInfo(*c, fi);
    setNormalizedName(h, name, c->node, &c->stream, fi);
    *pCtx = c.release();
    return STATUS_SUCCESS;
}

NTSTATUS Create(FSP_FILE_SYSTEM *fs, PWSTR name, UINT32 createOptions, UINT32, UINT32 attrs,
                PSECURITY_DESCRIPTOR, UINT64 allocationSize, PVOID *pCtx, FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    Guard g(h, true);
    std::wstring mainPath;
    std::u16string streamName;
    if (splitStreamPath(name, mainPath, streamName) && !streamName.empty())
        return createStream(h, name, mainPath, streamName, createOptions, allocationSize, pCtx, fi);
    std::wstring parentPath;
    std::u16string leaf;
    splitParent(mainPath, parentPath, leaf);
    Node parent;
    NTSTATUS st = h->resolve(parentPath.c_str(), parent);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (!NT_SUCCESS(st))
        return st;
    if (!parent.meta.folder)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    const bool dir = (createOptions & FILE_DIRECTORY_FILE) != 0;
    const std::u16string cat = hfs::windowsToCatalogName(leaf);
    CatalogEntry e;
    Status s = dir ? h->writer->createFolder(parent.meta.cnid, cat, e)
                   : h->writer->createFile(parent.meta.cnid, cat, e);
    if (!s)
        return h->writeResult(s, name);
    if (!(s = h->writer->setFlags(e.cnid, (attrs & FILE_ATTRIBUTE_READONLY) ? 1 : -1,
                                  hiddenRequest(cat, (attrs & FILE_ATTRIBUTE_HIDDEN) != 0, -1))))
        return h->writeResult(s, name);
    if (!dir && allocationSize && !(s = h->writer->setAllocation(e.cnid, allocationSize)))
        return h->writeResult(s, name);
    std::unique_ptr<FileCtx> c(new FileCtx);
    if (!NT_SUCCESS(st = h->makeNode(e, childPath(parent), c->node, name)))
        return st;
    if (!NT_SUCCESS(st = infoAfter(h, c.get(), fi, name)))
        return st;
    if (!dir) {
        c->rwData = true;
        h->countOpen(*c);
    }
    setNormalizedName(h, name, c->node, nullptr, fi);
    *pCtx = c.release();
    return STATUS_SUCCESS;
}

NTSTATUS Overwrite(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT32 attrs, BOOLEAN replaceAttrs,
                   UINT64 allocationSize, FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    Guard g(h, true);
    if (c->xbuf) { // supersede / overwrite an xattr or AFP_AfpInfo stream
        c->xbuf->data.clear();
        c->xbuf->dirty = true;
        return infoAfter(h, c, fi, L"overwrite");
    }
    if (!c->rwData)
        return STATUS_ACCESS_DENIED;
    const uint32_t cnid = c->node.meta.cnid;
    if (c->rwFork == hfs::ForkType::Resource) {
        Status s = h->writer->setSize(cnid, 0, c->rwFork);
        if (s && allocationSize)
            s = h->writer->setAllocation(cnid, allocationSize, c->rwFork);
        if (!s)
            return h->writeResult(s, L"overwrite");
        return infoAfter(h, c, fi, L"overwrite");
    }
    Status s = h->writer->setSize(cnid, 0);
    int ro = (attrs & FILE_ATTRIBUTE_READONLY) ? 1 : replaceAttrs ? 0 : -1;
    int hidden = hiddenRequest(c->node.entry.name, (attrs & FILE_ATTRIBUTE_HIDDEN) != 0,
                               replaceAttrs ? 0 : -1);
    if (s)
        s = h->writer->setFlags(cnid, ro, hidden);
    if (s && allocationSize)
        s = h->writer->setAllocation(cnid, allocationSize);
    if (!s)
        return h->writeResult(s, L"overwrite");
    return infoAfter(h, c, fi, L"overwrite");
}

NTSTATUS Write(FSP_FILE_SYSTEM *fs, PVOID ctx, PVOID buf, UINT64 off, ULONG len,
               BOOLEAN toEnd, BOOLEAN constrained, PULONG pDone, FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    *pDone = 0;
    if (c->xbuf) {
        Guard g(h, true);
        XBuf &x = *c->xbuf;
        if (x.deleted)
            return STATUS_FILE_DELETED;
        const uint64_t size = x.data.size();
        if (toEnd)
            off = size;
        if (constrained) {
            if (off >= size)
                return infoAfter(h, c, fi, L"write");
            len = ULONG(std::min<uint64_t>(len, size - off));
        }
        if (off + len > kMaxXBuf)
            return STATUS_DISK_FULL;
        if (off + len > size)
            x.data.resize(size_t(off + len), 0);
        std::memcpy(x.data.data() + off, buf, len);
        x.dirty = true;
        *pDone = len;
        return infoAfter(h, c, fi, L"write");
    }
    if (!c->rwData)
        return STATUS_ACCESS_DENIED;
    Guard g(h, true);
    NTSTATUS st = h->refresh(c->node, L"write");
    if (!NT_SUCCESS(st))
        return st;
    const uint64_t size = HfsFs::rwSize(*c);
    if (toEnd)
        off = size;
    if (constrained) { // paging I/O: never extends the file
        if (off >= size)
            return infoAfter(h, c, fi, L"write");
        len = ULONG(std::min<uint64_t>(len, size - off));
    }
    Status s = h->writer->write(c->node.meta.cnid, off, buf, len, c->rwFork);
    if (!s)
        return h->writeResult(s, L"write");
    *pDone = len;
    return infoAfter(h, c, fi, L"write");
}

NTSTATUS Flush(FSP_FILE_SYSTEM *fs, PVOID ctx, FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    if (!h->rw())
        return STATUS_SUCCESS;
    Guard g(h, true);
    FileCtx *fc = static_cast<FileCtx *>(ctx);
    if (!fc) {
        h->commitAllXBufs(); // volume flush
    } else if (fc->xbuf) {
        NTSTATUS xs = h->commitXBuf(*fc->xbuf, L"flush stream");
        if (!NT_SUCCESS(xs))
            return xs;
    }
    Status s = h->writer->flush();
    if (!s)
        return h->writeResult(s, L"flush");
    if (ctx)
        return infoAfter(h, static_cast<FileCtx *>(ctx), fi, L"flush");
    return STATUS_SUCCESS;
}

NTSTATUS SetBasicInfo(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT32 attrs, UINT64 creation,
                      UINT64 access, UINT64 write, UINT64 change, FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    Guard g(h, true);
    const uint32_t cnid = c->node.meta.cnid;
    Status s;
    if (attrs != INVALID_FILE_ATTRIBUTES)
        s = h->writer->setFlags(cnid, (attrs & FILE_ATTRIBUTE_READONLY) ? 1 : 0,
                                hiddenRequest(c->node.entry.name,
                                              (attrs & FILE_ATTRIBUTE_HIDDEN) != 0, 0));
    hfs::VolumeWriter::Times t;
    t.create = hfs::fileTimeToMac(creation);
    t.access = hfs::fileTimeToMac(access);
    t.modify = hfs::fileTimeToMac(write);
    t.change = hfs::fileTimeToMac(change);
    if (s)
        s = h->writer->setTimes(cnid, t);
    if (!s)
        return h->writeResult(s, L"set basic info");
    return infoAfter(h, c, fi, L"set basic info");
}

NTSTATUS SetFileSize(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT64 size, BOOLEAN allocation,
                     FSP_FSCTL_FILE_INFO *fi)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (c->xbuf) {
        Guard g(h, true);
        XBuf &x = *c->xbuf;
        if (size > kMaxXBuf)
            return STATUS_DISK_FULL;
        if (!allocation || size < x.data.size()) { // allocation below the size truncates
            x.data.resize(size_t(size), 0);
            x.dirty = true;
        }
        return infoAfter(h, c, fi, L"set file size");
    }
    if (!c->rwData)
        return h->rw() ? STATUS_ACCESS_DENIED : STATUS_MEDIA_WRITE_PROTECTED;
    Guard g(h, true);
    Status s = allocation ? h->writer->setAllocation(c->node.meta.cnid, size, c->rwFork)
                          : h->writer->setSize(c->node.meta.cnid, size, c->rwFork);
    if (!s)
        return h->writeResult(s, L"set file size");
    return infoAfter(h, c, fi, L"set file size");
}

// CNID of the catalog entry a handle's path names now. Usually the handle's own entry; but a
// file that got a hard link meanwhile (pandata-hfsmount ln) has become an inode, and its old name is
// a link record with a new CNID.
uint32_t currentEntry(HfsFs *h, FileCtx *c, PCWSTR path)
{
    if (path) {
        std::wstring mainPath;
        std::u16string stream;
        splitStreamPath(path, mainPath, stream);
        Node n;
        if (NT_SUCCESS(h->resolve(mainPath.c_str(), n)) && !n.isRoot && n.meta.cnid == c->node.meta.cnid)
            return n.entry.cnid;
    }
    return c->node.entry.cnid;
}

NTSTATUS CanDelete(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR name)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    if (c->node.isRoot && !c->isStream)
        return STATUS_ACCESS_DENIED;
    if (c->isStream) // a named stream can always go (resource fork, xattr, Finder info)
        return c->node.meta.isCompressed() && c->stream.kind == StreamKind::Resource
                   ? STATUS_CANNOT_DELETE
                   : STATUS_SUCCESS;
    Guard g(h, true);
    Status s = h->writer->canRemove(currentEntry(h, c, name));
    if (s.code == Err::Denied)
        return STATUS_CANNOT_DELETE;
    return h->writeResult(s, name);
}

// Deletes a named stream (Cleanup with the delete flag): macOS semantics of removing the
// matching xattr (com.apple.ResourceFork truncates the resource fork, com.apple.FinderInfo
// clears the Finder info).
void deleteStream(HfsFs *h, FileCtx *c, PWSTR name)
{
    const uint32_t cnid = c->node.meta.cnid;
    Status s;
    switch (c->stream.kind) {
    case StreamKind::Resource:
        s = h->writer->setSize(cnid, 0, hfs::ForkType::Resource);
        break;
    case StreamKind::AfpInfo: {
        if (c->xbuf)
            c->xbuf->deleted = true;
        const uint8_t zero[32] = {};
        s = h->writer->setFinderInfo(cnid, zero);
        break;
    }
    case StreamKind::Xattr:
        if (c->xbuf)
            c->xbuf->deleted = true;
        s = h->writer->removeXattr(cnid, c->stream.xattrName);
        if (s.code == Err::NotFound)
            s = Status::success();
        break;
    }
    if (!s)
        std::fprintf(stderr, "error: delete %ls: %s\n", name ? name : L"?", hfs::describe(s).c_str());
}

VOID Cleanup(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR name, ULONG flags)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (!h->rw())
        return;
    Guard g(h, true);
    const bool last = h->countClose(*c);
    if ((flags & FspCleanupDelete) && c->isStream) {
        deleteStream(h, c, name);
        h->releaseXBuf(*c, name);
        if (last && c->rwData)
            h->writer->closeFile(c->node.meta.cnid, c->rwFork);
        h->dropOrphan(c->node.meta.cnid);
        return;
    }
    if ((flags & FspCleanupDelete) && !c->node.isRoot) {
        // Still open through another name (hard link) or fork: the file stays reachable by
        // CNID until its last handle closes (open-unlinked) - if this was its last name.
        Status s = h->writer->remove(currentEntry(h, c, name), h->busy(c->node.meta.cnid));
        if (!s) // Cleanup cannot fail; the entry simply stays
            std::fprintf(stderr, "error: delete %ls: %s\n", name ? name : L"?", hfs::describe(s).c_str());
        // The file may survive the delete (other hard links, or the remove failed): zero-fill
        // its unwritten tail and trim the preallocation now, not at unmount. A file that is
        // gone is a no-op for closeFile.
        if (last && c->rwData)
            h->writer->closeFile(c->node.meta.cnid, c->rwFork);
        return;
    }
    h->releaseXBuf(*c, name);
    const uint32_t cnid = c->node.meta.cnid;
    // Times follow the FSD's flags (it leaves out what the program set explicitly, e.g.
    // CopyFile restoring the source's write time), not every Write.
    hfs::VolumeWriter::Times t;
    const uint32_t now = hfs::macNow();
    if (flags & FspCleanupSetLastWriteTime)
        t.modify = now;
    if (flags & FspCleanupSetChangeTime)
        t.change = now;
    if (flags & FspCleanupSetLastAccessTime)
        t.access = now;
    if (!c->isStream && (t.modify || t.change || t.access))
        h->writer->setTimes(cnid, t);
    if (last && c->rwData) {
        // zero-fills unwritten tail, trims preallocation
        Status s = h->writer->closeFile(cnid, c->rwFork);
        if (!s)
            h->writeResult(s, name ? name : L"close");
    }
    if (last)
        h->dropOrphan(cnid);
}

NTSTATUS Rename(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR oldName, PWSTR newName, BOOLEAN replace)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    if (c->isStream || c->node.isRoot)
        return STATUS_ACCESS_DENIED;
    std::wstring mainPath;
    std::u16string streamName;
    if (splitStreamPath(newName, mainPath, streamName))
        return STATUS_ACCESS_DENIED;
    Guard g(h, true);
    std::wstring parentPath;
    std::u16string leaf;
    splitParent(mainPath, parentPath, leaf);
    Node parent;
    NTSTATUS st = h->resolve(parentPath.c_str(), parent);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (!NT_SUCCESS(st))
        return st;
    if (!parent.meta.folder)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    const uint32_t entry = currentEntry(h, c, oldName);
    Status s = h->writer->rename(entry, parent.meta.cnid, hfs::windowsToCatalogName(leaf),
                                 replace != FALSE);
    if (!s)
        return h->writeResult(s, newName);
    if (entry != c->node.entry.cnid)
        h->vol.getByCnid(entry, c->node.entry);
    c->node.parentPath = childPath(parent);
    return infoAfter(h, c, nullptr, newName);
}

// kIoctlCreateHardLink: hard link to the handle's file at the path in the input buffer.
NTSTATUS Control(FSP_FILE_SYSTEM *fs, PVOID ctx, UINT32 code, PVOID in, ULONG inLen, PVOID,
                 ULONG, PULONG pDone)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    *pDone = 0;
    if (code != kIoctlCreateHardLink)
        return STATUS_INVALID_DEVICE_REQUEST;
    if (!h->rw())
        return STATUS_MEDIA_WRITE_PROTECTED;
    if (c->isStream || c->node.isRoot)
        return STATUS_INVALID_PARAMETER;
    std::wstring path(static_cast<const wchar_t *>(in), inLen / sizeof(wchar_t));
    while (!path.empty() && path.back() == L'\0')
        path.pop_back();
    std::wstring mainPath;
    std::u16string stream;
    if (path.size() < 2 || path[0] != L'\\' || splitStreamPath(path.c_str(), mainPath, stream))
        return STATUS_OBJECT_NAME_INVALID;
    Guard g(h, true);
    std::wstring parentPath;
    std::u16string leaf;
    splitParent(path, parentPath, leaf);
    Node parent;
    NTSTATUS st = h->resolve(parentPath.c_str(), parent);
    if (st == STATUS_OBJECT_NAME_NOT_FOUND)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    if (!NT_SUCCESS(st))
        return st;
    if (!parent.meta.folder)
        return STATUS_OBJECT_PATH_NOT_FOUND;
    const CatalogEntry before = c->node.entry;
    CatalogEntry link;
    Status s = h->writer->link(c->node.entry.cnid, parent.meta.cnid, hfs::windowsToCatalogName(leaf), link);
    if (!s)
        return s.code == Err::Unsupported ? STATUS_INVALID_DEVICE_REQUEST : h->writeResult(s, path.c_str());
    // A first link turns the file into an inode: this handle's name is a link record now.
    CatalogEntry now;
    if (!before.isFileHardLink() && h->vol.lookupExact(before.parentID, before.name, now))
        c->node.entry = now;
    return infoAfter(h, c, nullptr, path.c_str());
}

NTSTATUS SetSecurity(FSP_FILE_SYSTEM *fs, PVOID, SECURITY_INFORMATION, PSECURITY_DESCRIPTOR)
{
    // No UID/GID <-> SID mapping in v1: accepted and ignored (programs that copy ACLs work).
    return fsOf(fs)->rw() ? STATUS_SUCCESS : STATUS_MEDIA_WRITE_PROTECTED;
}

VOID Close(FSP_FILE_SYSTEM *fs, PVOID ctx)
{
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (c->counted || c->xbuf) { // Cleanup normally does this
        HfsFs *h = fsOf(fs);
        Guard g(h, true);
        h->releaseXBuf(*c, L"close");
        if (h->countClose(*c) && h->writer) {
            h->writer->closeFile(c->node.meta.cnid, c->rwFork);
            h->dropOrphan(c->node.meta.cnid);
        }
    }
    FspFileSystemDeleteDirectoryBuffer(&c->dirBuffer);
    delete c;
}

NTSTATUS GetFileInfo(FSP_FILE_SYSTEM *fs, PVOID ctx, FSP_FSCTL_FILE_INFO *fi)
{
    FileCtx *c = static_cast<FileCtx *>(ctx);
    HfsFs *h = fsOf(fs);
    Guard g(h, false);
    FileCtx cur = *c; // shared lock: the handle itself is only changed under the exclusive one
    NTSTATUS rs = h->refresh(cur.node, L"file info");
    if (!NT_SUCCESS(rs))
        return rs;
    c = &cur;
    if (c->isStream) {
        h->fillStreamInfo(*c, fi);
    } else {
        h->fillInfo(c->node, c->sym, fi);
        if (c->data)
            fi->FileSize = c->data->size();
    }
    return STATUS_SUCCESS;
}

NTSTATUS GetSecurity(FSP_FILE_SYSTEM *fs, PVOID, PSECURITY_DESCRIPTOR sd, SIZE_T *pSdSize)
{
    return fsOf(fs)->copySecurity(sd, pSdSize);
}

NTSTATUS Read(FSP_FILE_SYSTEM *fs, PVOID ctx, PVOID buf, UINT64 off, ULONG len, PULONG pDone)
{
    FileCtx *c = static_cast<FileCtx *>(ctx);
    *pDone = 0;
    if (c->xbuf) {
        HfsFs *h = fsOf(fs);
        Guard g(h, false);
        const std::vector<uint8_t> &d = c->xbuf->data;
        if (off >= d.size())
            return STATUS_END_OF_FILE;
        const size_t n = size_t(std::min<uint64_t>(len, d.size() - off));
        std::memcpy(buf, d.data() + off, n);
        *pDone = ULONG(n);
        return STATUS_SUCCESS;
    }
    if (c->rwData) {
        HfsFs *h = fsOf(fs);
        Guard g(h, false);
        size_t got = 0;
        Status s = h->writer->read(c->node.meta.cnid, off, buf, len, &got, c->rwFork);
        if (!s)
            return h->toNt(s, L"read");
        if (!got && len)
            return STATUS_END_OF_FILE;
        *pDone = ULONG(got);
        return STATUS_SUCCESS;
    }
    if (!c->data)
        return STATUS_INVALID_DEVICE_REQUEST;
    if (off >= c->data->size())
        return STATUS_END_OF_FILE;
    size_t got = 0;
    Status s = c->data->read(off, buf, len, &got);
    if (!s)
        return fsOf(fs)->toNt(s, L"read");
    *pDone = ULONG(got);
    return STATUS_SUCCESS;
}

bool fillDirInfo(HfsFs *h, const Node &n, const std::u16string &winName,
                 FSP_FSCTL_DIR_INFO *di)
{
    size_t nlen = std::min<size_t>(winName.size(), 255);
    std::memset(di, 0, sizeof *di);
    di->Size = UINT16(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + nlen * sizeof(WCHAR));
    h->fillInfo(n, h->symlinkInfo(n), &di->FileInfo);
    std::memcpy(di->FileNameBuf, winName.data(), nlen * sizeof(WCHAR));
    return true;
}

union DirInfoBuf {
    UINT8 b[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + 256 * sizeof(WCHAR)];
    UINT64 align;
};

NTSTATUS ReadDirectory(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR, PWSTR marker, PVOID buf,
                       ULONG len, PULONG pDone)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    *pDone = 0;
    if (!c->node.meta.folder)
        return STATUS_NOT_A_DIRECTORY;
    Guard g(h, false);

    NTSTATUS dirStatus = STATUS_SUCCESS;
    if (FspFileSystemAcquireDirectoryBuffer(&c->dirBuffer, marker == nullptr, &dirStatus)) {
        DirInfoBuf u;
        FSP_FSCTL_DIR_INFO *di = reinterpret_cast<FSP_FSCTL_DIR_INFO *>(u.b);
        bool more = true;
        if (!c->node.isRoot) {
            Node self = c->node;
            h->refresh(self, L"list directory");
            fillDirInfo(h, self, u".", di);
            more = FspFileSystemFillDirectoryBuffer(&c->dirBuffer, di, &dirStatus) != FALSE;
            Node parent;
            parent.isRoot = c->node.meta.parentID == hfs::kRootFolderID;
            if (!h->vol.getByCnid(c->node.meta.parentID, parent.meta))
                parent.meta = c->node.meta;
            parent.entry = parent.meta;
            if (more) {
                fillDirInfo(h, parent, u"..", di);
                more = FspFileSystemFillDirectoryBuffer(&c->dirBuffer, di, &dirStatus) != FALSE;
            }
        }
        std::vector<CatalogEntry> kids;
        Status s = h->vol.listDir(c->node.meta.cnid, nullptr, [&](const CatalogEntry &e) {
            kids.push_back(e);
            return true;
        });
        if (!s)
            h->toNt(s, L"list directory"); // logged; show what was read
        std::vector<std::u16string> pp = c->node.parentPath;
        if (!c->node.isRoot)
            pp.push_back(c->node.entry.name);
        for (size_t i = 0; more && i < kids.size(); ++i) {
            const CatalogEntry &e = kids[i];
            if (hfs::isHiddenMetadata(e.parentID, e.name))
                continue;
            Node n;
            if (!NT_SUCCESS(h->makeNode(e, pp, n, L"list directory")))
                continue; // broken hard link: logged, entry skipped
            fillDirInfo(h, n, hfs::catalogToWindowsName(e.name), di);
            more = FspFileSystemFillDirectoryBuffer(&c->dirBuffer, di, &dirStatus) != FALSE;
        }
        FspFileSystemReleaseDirectoryBuffer(&c->dirBuffer);
    }
    if (!NT_SUCCESS(dirStatus))
        return dirStatus;
    FspFileSystemReadDirectoryBuffer(&c->dirBuffer, marker, buf, len, pDone);
    return STATUS_SUCCESS;
}

NTSTATUS GetDirInfoByName(FSP_FILE_SYSTEM *fs, PVOID ctx, PWSTR name, FSP_FSCTL_DIR_INFO *di)
{
    HfsFs *h = fsOf(fs);
    FileCtx *c = static_cast<FileCtx *>(ctx);
    if (!c->node.meta.folder)
        return STATUS_NOT_A_DIRECTORY;
    Guard g(h, false);
    CatalogEntry e;
    std::u16string wn;
    for (const wchar_t *p = name; *p; ++p)
        wn.push_back(char16_t(*p));
    NTSTATUS st = h->lookupChild(c->node.meta.cnid, wn, e, name);
    if (!NT_SUCCESS(st))
        return st;
    std::vector<std::u16string> pp = c->node.parentPath;
    if (!c->node.isRoot)
        pp.push_back(c->node.entry.name);
    Node n;
    st = h->makeNode(e, std::move(pp), n, name);
    if (!NT_SUCCESS(st))
        return st;
    fillDirInfo(h, n, hfs::catalogToWindowsName(e.name), di);
    return STATUS_SUCCESS;
}

NTSTATUS ResolveReparsePoints(FSP_FILE_SYSTEM *fs, PWSTR name, UINT32 index,
                              BOOLEAN resolveLast, PIO_STATUS_BLOCK ios, PVOID buf,
                              PSIZE_T pSize)
{
    Guard g(fsOf(fs), false); // GetReparsePointByName runs under this lock
    return FspFileSystemResolveReparsePoints(fs, GetReparsePointByName, nullptr, name, index,
                                             resolveLast, ios, buf, pSize);
}

NTSTATUS GetReparsePoint(FSP_FILE_SYSTEM *, PVOID ctx, PWSTR, PVOID buf, PSIZE_T pSize)
{
    return HfsFs::fillReparse(static_cast<FileCtx *>(ctx)->sym, buf, pSize);
}

HANDLE g_stopEvent = nullptr;
HANDLE g_doneEvent = nullptr; // set once the volume is unmounted and closed

BOOL WINAPI CtrlHandler(DWORD type)
{
    if (g_stopEvent)
        SetEvent(g_stopEvent);
    // Console closed / logoff / shutdown: the process is terminated as soon as the handler
    // returns, so wait here until the main thread has unmounted and closed the volume (a
    // read-write volume left open stays marked "not cleanly unmounted").
    if ((type == CTRL_CLOSE_EVENT || type == CTRL_LOGOFF_EVENT || type == CTRL_SHUTDOWN_EVENT) &&
        g_doneEvent)
        WaitForSingleObject(g_doneEvent, 20000);
    return TRUE;
}

// The program runs elevated (raw disk access), so WinFsp defines the drive letter in the
// elevated token's logon session, and a normal (non-elevated) Explorer does not see it. Define
// the same letter in the shell's own session too: impersonate the token of the running
// Explorer (same user, lower rights) and call DefineDosDevice. Best effort: every failure
// only leaves the old behaviour (the drive is visible to elevated programs).
class ShellDriveLink {
public:
    ~ShellDriveLink() { remove(); }

    void add(const std::wstring &mountPoint)
    {
        if (mountPoint.size() != 2 || mountPoint[1] != L':' || !iswalpha(mountPoint[0]))
            return;
        wchar_t target[1024];
        if (!QueryDosDeviceW(mountPoint.c_str(), target, 1024))
            return;
        HANDLE shell = shellToken();
        if (!shell)
            return;
        if (sameSession(shell)) { // not split (UAC off, or Explorer elevated too)
            CloseHandle(shell);
            return;
        }
        const bool ok = define(shell, mountPoint, target, false);
        CloseHandle(shell);
        if (!ok) {
            std::fprintf(stderr, "note: could not make %ls visible to the non-elevated shell: win32 %lu\n",
                         mountPoint.c_str(), GetLastError());
            return;
        }
        m_point = mountPoint;
        m_target = target;
        SHChangeNotify(SHCNE_DRIVEADD, SHCNF_PATHW, mountPoint.c_str(), nullptr);
        std::printf("drive %ls also defined for the non-elevated shell\n", mountPoint.c_str());
    }

    void remove()
    {
        if (m_point.empty())
            return;
        if (HANDLE shell = shellToken()) {
            define(shell, m_point, m_target.c_str(), true);
            CloseHandle(shell);
        }
        SHChangeNotify(SHCNE_DRIVEREMOVED, SHCNF_PATHW, m_point.c_str(), nullptr);
        m_point.clear();
    }

private:
    // Primary token of the shell process (Explorer's window owner) as an impersonation token.
    static HANDLE shellToken()
    {
        HWND w = GetShellWindow();
        DWORD pid = 0;
        if (!w || !GetWindowThreadProcessId(w, &pid) || !pid)
            return nullptr;
        HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
        if (!p)
            return nullptr;
        HANDLE tok = nullptr, dup = nullptr;
        if (OpenProcessToken(p, TOKEN_DUPLICATE | TOKEN_QUERY, &tok)) {
            DuplicateTokenEx(tok, TOKEN_IMPERSONATE | TOKEN_QUERY, nullptr, SecurityImpersonation,
                             TokenImpersonation, &dup);
            CloseHandle(tok);
        }
        CloseHandle(p);
        return dup;
    }

    static bool luid(HANDLE tok, LUID &out)
    {
        TOKEN_STATISTICS ts;
        DWORD n = 0;
        if (!GetTokenInformation(tok, TokenStatistics, &ts, sizeof ts, &n))
            return false;
        out = ts.AuthenticationId;
        return true;
    }

    static bool sameSession(HANDLE shell)
    {
        HANDLE me = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &me))
            return true;
        LUID a{}, b{};
        const bool ok = luid(me, a) && luid(shell, b);
        CloseHandle(me);
        return !ok || (a.LowPart == b.LowPart && a.HighPart == b.HighPart);
    }

    static bool define(HANDLE shell, const std::wstring &point, const wchar_t *target, bool remove)
    {
        if (!SetThreadToken(nullptr, shell))
            return false;
        DWORD flags = DDD_RAW_TARGET_PATH;
        if (remove)
            flags |= DDD_REMOVE_DEFINITION | DDD_EXACT_MATCH_ON_REMOVE;
        const bool ok = DefineDosDeviceW(flags, point.c_str(), target) != FALSE;
        const DWORD err = GetLastError();
        RevertToSelf();
        SetLastError(err);
        return ok;
    }

    std::wstring m_point, m_target;
};

} // namespace

int runHfsMount(const hfs::Volume &vol, const HfsMountOptions &opt, hfs::VolumeWriter *writer)
{
    HfsFs h(vol, opt, writer);
    Status s = vol.getByCnid(hfs::kRootFolderID, h.root);
    if (!s) {
        std::fprintf(stderr, "root folder: %s\n", hfs::describe(s).c_str());
        return 1;
    }

    ULONG sdSize = 0;
    // Owner/Group: Administrators; SYSTEM + Administrators full; Everyone read + execute on a
    // read-only mount, full on a writable one (non-elevated programs such as Explorer write
    // too; HFS+ owners / modes are not mapped to Windows ACLs in v1).
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            writer ? L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FA;;;WD)"
                   : L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)(A;;FRFX;;;WD)",
            SDDL_REVISION_1, &h.sd, &sdSize)) {
        std::fprintf(stderr, "SDDL conversion failed: %lu\n", GetLastError());
        return 1;
    }
    h.sdSize = sdSize;

    const hfs::VolumeHeader &vh = vol.header();
    FSP_FSCTL_VOLUME_PARAMS vp;
    std::memset(&vp, 0, sizeof vp);
    vp.Version = sizeof(FSP_FSCTL_VOLUME_PARAMS);
    vp.SectorSize = 512;
    vp.SectorsPerAllocationUnit = UINT16(std::max<uint32_t>(1, vh.blockSize / 512));
    vp.MaxComponentLength = 255;
    {
        // createDate in the volume header is the formatting Mac's local time.
        uint64_t local = hfs::macToFileTime(vh.createDate);
        FILETIME lft, uft;
        lft.dwLowDateTime = DWORD(local);
        lft.dwHighDateTime = DWORD(local >> 32);
        if (local && LocalFileTimeToFileTime(&lft, &uft))
            vp.VolumeCreationTime = (UINT64(uft.dwHighDateTime) << 32) | uft.dwLowDateTime;
    }
    // finderInfo[6..7] = 64-bit volume identifier written by macOS.
    vp.VolumeSerialNumber = vh.finderInfo[6] ^ vh.finderInfo[7];
    if (!vp.VolumeSerialNumber)
        vp.VolumeSerialNumber = vh.createDate ^ vh.totalBlocks;
    // Read-only: nothing changes under the cache. Writable: every change goes through this
    // process too, but keep the kernel's metadata cache short anyway.
    vp.FileInfoTimeout = writer ? 1000 : INFINITE;
    vp.CaseSensitiveSearch = vol.caseSensitive() ? 1 : 0;
    vp.CasePreservedNames = 1;
    vp.UnicodeOnDisk = 1;
    vp.PersistentAcls = 1;
    vp.ReparsePoints = h.reparseMode() ? 1 : 0;
    vp.ReparsePointsAccessCheck = 0;
    vp.NamedStreams = 1; // resource fork, Finder info, xattrs
    vp.DeviceControl = writer ? 1 : 0; // kIoctlCreateHardLink
    vp.ReadOnlyVolume = writer ? 0 : 1;
    vp.PassQueryDirectoryFileName = 1;
    vp.UmFileContextIsUserContext2 = 1;
    wcscpy_s(vp.FileSystemName, sizeof vp.FileSystemName / sizeof(WCHAR),
             vol.isHfsx() ? L"HFSX" : L"HFS+");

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
    iface.GetDirInfoByName = GetDirInfoByName;
    iface.GetStreamInfo = GetStreamInfo;
    if (writer) {
        iface.Write = Write;
        iface.Flush = Flush;
        iface.SetBasicInfo = SetBasicInfo;
        iface.SetFileSize = SetFileSize;
        iface.CanDelete = CanDelete;
        iface.Cleanup = Cleanup;
        iface.Rename = Rename;
        iface.SetVolumeLabel = SetVolumeLabel;
        iface.SetSecurity = SetSecurity;
        iface.Control = Control;
    }
    if (h.reparseMode()) {
        iface.ResolveReparsePoints = ResolveReparsePoints;
        iface.GetReparsePoint = GetReparsePoint;
    }

    if (opt.debugFlags)
        FspDebugLogSetHandle(GetStdHandle(STD_ERROR_HANDLE));

    FSP_FILE_SYSTEM *fs = nullptr;
    NTSTATUS st = FspFileSystemCreate(const_cast<PWSTR>(L"" FSP_FSCTL_DISK_DEVICE_NAME), &vp,
                                      &iface, &fs);
    if (!NT_SUCCESS(st)) {
        std::fprintf(stderr, "FspFileSystemCreate failed: 0x%08lX\n", (unsigned long)st);
        LocalFree(h.sd);
        return 1;
    }
    fs->UserContext = &h;
    FspFileSystemSetDebugLog(fs, opt.debugFlags);

    std::wstring mp = opt.mountPoint;
    st = FspFileSystemSetMountPoint(fs, (mp.empty() || mp == L"*")
                                            ? nullptr
                                            : const_cast<PWSTR>(mp.c_str()));
    if (!NT_SUCCESS(st)) {
        std::fprintf(stderr, "cannot mount at %ls: 0x%08lX (drive letter in use?)\n", mp.c_str(),
                     (unsigned long)st);
        FspFileSystemDelete(fs);
        LocalFree(h.sd);
        return 1;
    }
    st = FspFileSystemStartDispatcher(fs, 0);
    if (!NT_SUCCESS(st)) {
        std::fprintf(stderr, "FspFileSystemStartDispatcher failed: 0x%08lX\n", (unsigned long)st);
        FspFileSystemDelete(fs);
        LocalFree(h.sd);
        return 1;
    }

    std::printf("MOUNTED %ls (%s, %s, %s). %s\n", FspFileSystemMountPoint(fs),
                vol.isHfsx() ? "HFSX" : "HFS+", writer ? "READ-WRITE" : "read-only",
                vol.caseSensitive() ? "case-sensitive" : "case-insensitive",
                opt.timeoutSec ? "Auto-unmount on timeout." : "Ctrl+C to unmount.");
    std::fflush(stdout);

    ShellDriveLink shellLink;
    shellLink.add(FspFileSystemMountPoint(fs) ? FspFileSystemMountPoint(fs) : L"");

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_doneEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    SetConsoleCtrlHandler(CtrlHandler, TRUE);
    // GUI control: named stop event + the GUI process itself (see HfsMountOptions).
    HANDLE waits[3] = {g_stopEvent, nullptr, nullptr};
    DWORD nWaits = 1;
    HANDLE extStop = nullptr, parent = nullptr;
    if (!opt.stopEvent.empty()) {
        extStop = OpenEventW(SYNCHRONIZE, FALSE, opt.stopEvent.c_str());
        if (extStop)
            waits[nWaits++] = extStop;
        else
            std::fprintf(stderr, "warning: stop event %ls: win32 %lu\n", opt.stopEvent.c_str(),
                         GetLastError());
    }
    if (opt.parentPid) {
        parent = OpenProcess(SYNCHRONIZE, FALSE, opt.parentPid);
        if (parent)
            waits[nWaits++] = parent;
        else
            std::fprintf(stderr, "warning: parent process %u: win32 %lu\n", opt.parentPid,
                         GetLastError());
    }
    {
        // Journaled read-write: commit pending operations to the journal periodically, so a
        // crash or an unplugged disk loses at most the last syncMs of metadata changes.
        // Unjournaled with grouping (stage 14): the group is written home just as often.
        const bool periodic = writer && writer->grouped() && opt.syncMs;
        const ULONGLONG deadline = opt.timeoutSec ? GetTickCount64() + opt.timeoutSec * 1000ull : 0;
        for (;;) {
            DWORD wait = INFINITE;
            if (periodic)
                wait = opt.syncMs;
            if (deadline) {
                const ULONGLONG now = GetTickCount64();
                if (now >= deadline)
                    break;
                wait = DWORD(std::min<ULONGLONG>(wait, deadline - now));
            }
            const DWORD w = WaitForMultipleObjects(nWaits, waits, FALSE, wait);
            if (w >= WAIT_OBJECT_0 && w < WAIT_OBJECT_0 + nWaits) {
                if (waits[w - WAIT_OBJECT_0] == parent) {
                    std::printf("controlling process exited: unmounting\n");
                    std::fflush(stdout);
                }
                break;
            }
            if (w == WAIT_FAILED) {
                std::fprintf(stderr, "wait failed: win32 %lu, unmounting\n", GetLastError());
                break;
            }
            if (periodic) {
                AcquireSRWLockExclusive(&h.lock);
                Status ss = writer->pending() ? writer->sync() : Status::success();
                ReleaseSRWLockExclusive(&h.lock);
                if (!ss && !h.reportedFailure.exchange(true))
                    std::fprintf(stderr, "ERROR: journal commit failed, volume switched to read-only: %s\n",
                                 hfs::describe(ss).c_str());
            }
        }
    }

    std::printf("unmounting\n");
    std::fflush(stdout);
    shellLink.remove();
    FspFileSystemStopDispatcher(fs);
    FspFileSystemDelete(fs);
    if (extStop)
        CloseHandle(extStop);
    if (parent)
        CloseHandle(parent);
    LocalFree(h.sd);
    int rc = 0;
    if (writer) {
        h.commitAllXBufs(); // streams of handles still open at unmount
        // Finishes files still open (zero fill), marks the volume cleanly unmounted.
        Status cs = writer->close();
        const hfs::WriteStats &ws = writer->stats();
        std::printf("volume %s: %llu transactions, %llu KiB metadata, %llu KiB data written\n",
                    cs ? "closed cleanly" : "NOT closed cleanly", (unsigned long long)ws.transactions,
                    (unsigned long long)(ws.metadataBytes >> 10), (unsigned long long)(ws.dataBytes >> 10));
        if (writer->journaled())
            std::printf("journal: %llu commits, %llu KiB\n", (unsigned long long)ws.journalCommits,
                        (unsigned long long)(ws.journalBytes >> 10));
        if (!cs) {
            std::fprintf(stderr, "ERROR: %s - the volume needs a repair (pandata-hfsmount repair)\n", hfs::describe(cs).c_str());
            rc = 1;
        }
    }
    std::printf("UNMOUNTED%s\n", h.ioErrors ? " (with I/O or corruption errors, see above)" : "");
    std::fflush(stdout);
    // The console handler may be waiting for this (logoff / shutdown); g_stopEvent stays
    // open: a late handler call must not touch a closed handle.
    SetEvent(g_doneEvent);
    return rc;
}

} // namespace hfsmount
