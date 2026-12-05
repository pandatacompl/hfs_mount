#include "winnames.h"

#include "unicode.h"

namespace hfs {

namespace {

constexpr char16_t kPuaNul   = 0xF000;
constexpr char16_t kPuaCtl   = 0xF000; // + 0x01..0x1F
constexpr char16_t kPuaQuote = 0xF020;
constexpr char16_t kPuaStar  = 0xF021;
constexpr char16_t kPuaColon = 0xF022; // POSIX ':' = catalog '/'
constexpr char16_t kPuaLt    = 0xF023;
constexpr char16_t kPuaGt    = 0xF024;
constexpr char16_t kPuaQmark = 0xF025;
constexpr char16_t kPuaBslash = 0xF026;
constexpr char16_t kPuaPipe  = 0xF027;
constexpr char16_t kPuaSpace = 0xF028;
constexpr char16_t kPuaDot   = 0xF029;
constexpr char16_t kPuaSlash = 0xF02A; // catalog ':' = POSIX '/' (own extension)

std::vector<std::string> splitPosix(const std::string &p)
{
    std::vector<std::string> out;
    std::string cur;
    for (char c : p) {
        if (c == '/') {
            if (!cur.empty())
                out.push_back(cur);
            cur.clear();
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty())
        out.push_back(cur);
    return out;
}

std::u16string posixComponentToWindows(const std::string &c)
{
    if (c == "." || c == "..")
        return fromUtf8(c);
    return catalogToWindowsName(posixToCatalogName(fromUtf8(c)));
}

} // namespace

std::u16string catalogToWindowsName(const std::u16string &catalogName)
{
    std::u16string s = composeNfc(catalogName);
    for (char16_t &c : s) {
        switch (c) {
        case u'"': c = kPuaQuote; break;
        case u'*': c = kPuaStar; break;
        case u'/': c = kPuaColon; break;
        case u':': c = kPuaSlash; break;
        case u'<': c = kPuaLt; break;
        case u'>': c = kPuaGt; break;
        case u'?': c = kPuaQmark; break;
        case u'\\': c = kPuaBslash; break;
        case u'|': c = kPuaPipe; break;
        default:
            if (c < 0x20)
                c = char16_t(kPuaCtl + c);
            break;
        }
    }
    if (!s.empty()) {
        if (s.back() == u' ')
            s.back() = kPuaSpace;
        else if (s.back() == u'.')
            s.back() = kPuaDot;
    }
    return s;
}

std::u16string windowsToCatalogName(const std::u16string &windowsName, bool *hadPua)
{
    std::u16string s = windowsName;
    bool pua = false;
    for (char16_t &c : s) {
        if (c < kPuaNul || c > kPuaSlash)
            continue;
        pua = true;
        switch (c) {
        case kPuaQuote: c = u'"'; break;
        case kPuaStar: c = u'*'; break;
        case kPuaColon: c = u'/'; break;
        case kPuaSlash: c = u':'; break;
        case kPuaLt: c = u'<'; break;
        case kPuaGt: c = u'>'; break;
        case kPuaQmark: c = u'?'; break;
        case kPuaBslash: c = u'\\'; break;
        case kPuaPipe: c = u'|'; break;
        case kPuaSpace: c = u' '; break;
        case kPuaDot: c = u'.'; break;
        default: c = char16_t(c - kPuaCtl); break; // F000..F01F
        }
    }
    if (hadPua)
        *hadPua = pua;
    return s;
}

bool isHiddenMetadata(uint32_t parentID, const std::u16string &catalogName)
{
    if (parentID != kRootFolderID)
        return false;
    return catalogName == privateDataFolderName() || catalogName == privateDirDataFolderName() ||
           catalogName == u".journal" || catalogName == u".journal_info_block";
}

uint64_t macToFileTime(uint32_t mac)
{
    if (!mac)
        return 0;
    // 1601-01-01 -> 1904-01-01 = 9561628800 s
    return (uint64_t(mac) + 9561628800ull) * 10000000ull;
}

uint32_t fileTimeToMac(uint64_t ft)
{
    if (ft == 0 || int64_t(ft) < 0)
        return 0;
    const int64_t secs = int64_t(ft / 10000000ull) - 9561628800ll;
    if (secs < 1)
        return 1;
    if (secs > 0xFFFFFFFFll)
        return 0xFFFFFFFFu;
    return uint32_t(secs);
}

uint32_t windowsAttributes(const std::u16string &name, const CatalogEntry &meta,
                           bool symlinkAsReparse, bool symlinkDir)
{
    uint32_t a = 0;
    const bool symlink = symlinkAsReparse && meta.isSymlink();
    if (meta.folder || (symlink && symlinkDir))
        a |= kWinAttrDirectory;
    if (symlink)
        a |= kWinAttrReparsePoint;
    if ((!name.empty() && name[0] == u'.') || (meta.finderFlags() & kFinderIsInvisible) ||
        (meta.bsd.ownerFlags & kUfHidden))
        a |= kWinAttrHidden;
    if (!meta.folder && !symlink &&
        ((meta.bsd.ownerFlags & kUfImmutable) || (meta.bsd.adminFlags & kSfImmutable) ||
         (meta.bsd.fileMode && (meta.bsd.fileMode & 0222) == 0)))
        a |= kWinAttrReadOnly;
    return a ? a : kWinAttrNormal;
}

SymlinkTarget mapSymlinkTarget(const std::string &posixTarget,
                               const std::vector<std::u16string> &linkParent,
                               const std::u16string &volumeName)
{
    SymlinkTarget t;
    if (posixTarget.empty() || posixTarget.size() > 1023 ||
        posixTarget.find('\0') != std::string::npos)
        return t;
    t.valid = true;
    const bool absolute = posixTarget[0] == '/';
    std::vector<std::string> comps = splitPosix(posixTarget);

    if (absolute && comps.size() >= 2 && comps[0] == "Volumes" &&
        decomposeApple(fromUtf8(comps[1])) == decomposeApple(catalogToPosixName(volumeName)))
        comps.erase(comps.begin(), comps.begin() + 2);

    std::vector<std::u16string> cur = absolute ? std::vector<std::u16string>() : linkParent;
    t.insideVolume = true;
    for (const std::string &c : comps) {
        if (c == ".")
            continue;
        if (c == "..") {
            if (!cur.empty())
                cur.pop_back();
            else if (!absolute)
                t.insideVolume = false;
            continue;
        }
        if (t.insideVolume)
            cur.push_back(posixToCatalogName(fromUtf8(c)));
    }
    if (t.insideVolume)
        t.rootComponents = cur;

    std::u16string w;
    auto append = [&w](const std::u16string &c) {
        if (!w.empty())
            w.push_back(u'\\');
        w += c;
    };
    if (absolute) {
        for (size_t i = 0; i < linkParent.size(); ++i)
            append(u"..");
        for (const std::u16string &c : t.rootComponents)
            append(catalogToWindowsName(c));
    } else {
        for (const std::string &c : comps)
            append(posixComponentToWindows(c));
    }
    t.windowsPath = w.empty() ? u"." : w;
    return t;
}

} // namespace hfs
