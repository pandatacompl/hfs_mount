#pragma once
// HFS+ name handling (TN1150 "Unicode Subtleties").
//   - On disk names are UTF-16 (big-endian in the catalog), in Apple's variant of NFD
//     (Unicode 3.2 canonical decomposition, U+2000-2FFF / U+F900-FAFF not decomposed).
//   - HFS+ and HFSX/0xCF compare with FastUnicodeCompare (Apple case folding, ignorable
//     characters skipped); HFSX/0xBC compares raw 16-bit code units.
//   - Windows sees NFC (composed) names; on lookup the Windows name is decomposed back.
#include <cstddef>
#include <cstdint>
#include <string>

namespace hfs {

// Apple case folding (gLowerCaseTable). Returns 0 for ignorable characters.
uint16_t foldCase(uint16_t c);

// FastUnicodeCompare (TN1150): case-insensitive, ignorables skipped. <0, 0, >0.
int compareCaseFold(const char16_t *a, size_t na, const char16_t *b, size_t nb);
// HFSX kHFSBinaryCompare: plain 16-bit code unit compare, shorter string first.
int compareBinary(const char16_t *a, size_t na, const char16_t *b, size_t nb);

inline int compareNames(bool binary, const std::u16string &a, const std::u16string &b)
{
    return binary ? compareBinary(a.data(), a.size(), b.data(), b.size())
                  : compareCaseFold(a.data(), a.size(), b.data(), b.size());
}

// Apple NFD: full canonical decomposition (incl. Hangul) + canonical reordering.
std::u16string decomposeApple(const std::u16string &s);
// Canonical composition (NFC) of an Apple-NFD (or any) string.
std::u16string composeNfc(const std::u16string &s);
// Canonical combining class (Unicode 3.2) of a BMP code unit.
uint8_t combiningClass(char16_t c);

// UTF-8 <-> UTF-16. Invalid input becomes U+FFFD.
std::string    toUtf8(const std::u16string &s);
std::u16string fromUtf8(const std::string &s);

inline std::wstring toWide(const std::u16string &s) { return std::wstring(s.begin(), s.end()); }
inline std::u16string fromWide(const std::wstring &s) { return std::u16string(s.begin(), s.end()); }

} // namespace hfs
