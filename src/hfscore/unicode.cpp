#include "unicode.h"

#include <algorithm>
#include <vector>

namespace hfs {

namespace {
#include "unicode_tables.inc"

constexpr char16_t kSBase = 0xAC00, kLBase = 0x1100, kVBase = 0x1161, kTBase = 0x11A7;
constexpr int kLCount = 19, kVCount = 21, kTCount = 28, kNCount = kVCount * kTCount,
              kSCount = kLCount * kNCount;

bool decomposeOne(char16_t c, std::u16string &out)
{
    if (c >= kSBase && c < kSBase + kSCount) {
        int s = c - kSBase;
        out.push_back(char16_t(kLBase + s / kNCount));
        out.push_back(char16_t(kVBase + (s % kNCount) / kTCount));
        if (s % kTCount)
            out.push_back(char16_t(kTBase + s % kTCount));
        return true;
    }
    const uint16_t *end = kDecompCp + sizeof kDecompCp / sizeof kDecompCp[0];
    const uint16_t *it = std::lower_bound(kDecompCp, end, uint16_t(c));
    if (it == end || *it != c)
        return false;
    uint16_t idx = kDecompIdx[it - kDecompCp];
    const uint16_t *p = kDecompPool + (idx & 0x1FFF);
    out.append(reinterpret_cast<const char16_t *>(p), idx >> 13);
    return true;
}

char16_t composePair(char16_t a, char16_t b)
{
    // Hangul LV / LVT
    if (a >= kLBase && a < kLBase + kLCount && b >= kVBase && b < kVBase + kVCount)
        return char16_t(kSBase + ((a - kLBase) * kVCount + (b - kVBase)) * kTCount);
    if (a >= kSBase && a < kSBase + kSCount && (a - kSBase) % kTCount == 0 && b > kTBase &&
        b < kTBase + kTCount)
        return char16_t(a + (b - kTBase));
    uint32_t key = (uint32_t(a) << 16) | b;
    const ComposePair *end = kComposePairs + sizeof kComposePairs / sizeof kComposePairs[0];
    const ComposePair *it = std::lower_bound(
        kComposePairs, end, key, [](const ComposePair &p, uint32_t k) { return p.pair < k; });
    return (it != end && it->pair == key) ? char16_t(it->composite) : char16_t(0);
}

} // namespace

uint16_t foldCase(uint16_t c)
{
    uint16_t hi = kFoldTable[c >> 8];
    return hi ? kFoldTable[hi + (c & 0xFF)] : c;
}

int compareCaseFold(const char16_t *a, size_t na, const char16_t *b, size_t nb)
{
    for (;;) {
        uint16_t c1 = 0, c2 = 0;
        while (na && !c1) {
            c1 = foldCase(*a++);
            --na;
        }
        while (nb && !c2) {
            c2 = foldCase(*b++);
            --nb;
        }
        if (c1 != c2)
            return c1 < c2 ? -1 : 1;
        if (!c1)
            return 0; // both ended
    }
}

int compareBinary(const char16_t *a, size_t na, const char16_t *b, size_t nb)
{
    size_t n = std::min(na, nb);
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i])
            return uint16_t(a[i]) < uint16_t(b[i]) ? -1 : 1;
    return na < nb ? -1 : na > nb ? 1 : 0;
}

uint8_t combiningClass(char16_t c)
{
    const CccRange *end = kCccRanges + sizeof kCccRanges / sizeof kCccRanges[0];
    const CccRange *it = std::upper_bound(
        kCccRanges, end, uint16_t(c), [](uint16_t v, const CccRange &r) { return v < r.first; });
    if (it == kCccRanges)
        return 0;
    --it;
    return (c >= it->first && c <= it->last) ? it->ccc : 0;
}

std::u16string decomposeApple(const std::u16string &s)
{
    std::u16string out;
    out.reserve(s.size() + 8);
    for (char16_t c : s)
        if (!decomposeOne(c, out))
            out.push_back(c);
    // Canonical ordering: stable sort of runs of non-starters by combining class.
    for (size_t i = 1; i < out.size(); ++i) {
        uint8_t cc = combiningClass(out[i]);
        if (!cc)
            continue;
        size_t j = i;
        while (j > 0) {
            uint8_t pc = combiningClass(out[j - 1]);
            if (!pc || pc <= cc)
                break;
            std::swap(out[j - 1], out[j]);
            --j;
        }
    }
    return out;
}

std::u16string composeNfc(const std::u16string &in)
{
    std::u16string s = decomposeApple(in);
    if (s.empty())
        return s;
    std::u16string out;
    out.reserve(s.size());
    size_t starter = std::u16string::npos; // index in out of the last starter
    uint8_t lastCc = 0;
    for (char16_t c : s) {
        uint8_t cc = combiningClass(c);
        if (starter != std::u16string::npos) {
            // c is not blocked from the starter if no char in between has cc 0 or cc >= c's cc
            bool blocked = (out.size() - 1 != starter) && (lastCc == 0 || lastCc >= cc);
            if (!blocked) {
                char16_t comp = composePair(out[starter], c);
                if (comp) {
                    out[starter] = comp;
                    continue;
                }
            }
        }
        if (cc == 0) {
            starter = out.size();
            lastCc = 0;
        } else {
            lastCc = cc;
        }
        out.push_back(c);
    }
    return out;
}

std::string toUtf8(const std::u16string &s)
{
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        uint32_t c = s[i];
        if (c >= 0xD800 && c <= 0xDBFF && i + 1 < s.size() && s[i + 1] >= 0xDC00 &&
            s[i + 1] <= 0xDFFF) {
            c = 0x10000 + ((c - 0xD800) << 10) + (s[i + 1] - 0xDC00);
            ++i;
        } else if (c >= 0xD800 && c <= 0xDFFF) {
            c = 0xFFFD;
        }
        if (c < 0x80) {
            out.push_back(char(c));
        } else if (c < 0x800) {
            out.push_back(char(0xC0 | (c >> 6)));
            out.push_back(char(0x80 | (c & 0x3F)));
        } else if (c < 0x10000) {
            out.push_back(char(0xE0 | (c >> 12)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(char(0x80 | (c & 0x3F)));
        } else {
            out.push_back(char(0xF0 | (c >> 18)));
            out.push_back(char(0x80 | ((c >> 12) & 0x3F)));
            out.push_back(char(0x80 | ((c >> 6) & 0x3F)));
            out.push_back(char(0x80 | (c & 0x3F)));
        }
    }
    return out;
}

std::u16string fromUtf8(const std::string &s)
{
    std::u16string out;
    out.reserve(s.size());
    size_t i = 0;
    while (i < s.size()) {
        uint8_t b = uint8_t(s[i]);
        uint32_t c;
        int n;
        if (b < 0x80) { c = b; n = 0; }
        else if ((b & 0xE0) == 0xC0) { c = b & 0x1F; n = 1; }
        else if ((b & 0xF0) == 0xE0) { c = b & 0x0F; n = 2; }
        else if ((b & 0xF8) == 0xF0) { c = b & 0x07; n = 3; }
        else { out.push_back(0xFFFD); ++i; continue; }
        bool ok = true;
        for (int k = 1; k <= n; ++k) {
            if (i + k >= s.size() || (uint8_t(s[i + k]) & 0xC0) != 0x80) { ok = false; break; }
            c = (c << 6) | (uint8_t(s[i + k]) & 0x3F);
        }
        if (!ok) { out.push_back(0xFFFD); ++i; continue; }
        i += n + 1;
        if (c >= 0x10000 && c <= 0x10FFFF) {
            c -= 0x10000;
            out.push_back(char16_t(0xD800 + (c >> 10)));
            out.push_back(char16_t(0xDC00 + (c & 0x3FF)));
        } else if (c > 0x10FFFF) {
            out.push_back(0xFFFD);
        } else {
            out.push_back(char16_t(c));
        }
    }
    return out;
}

} // namespace hfs
