#!/usr/bin/env python3
"""Generates src/hfscore/unicode_tables.inc - Unicode data for HFS+ names.

  python tools/gen/gen_unicode_tables.py <lowercase-table-source.c> > src/hfscore/unicode_tables.inc

1. Case folding (HFS+ case-insensitive compare, FastUnicodeCompare): Apple's gLowerCaseTable
   from TN1150 "HFS Plus Volume Format". The argument is any C source that contains that table
   as the first `= { ... };` array of 16-bit numbers (TN1150 listing, xnu UCStringCompareData.h,
   Linux fs/hfsplus/tables.c - they all carry the same TN1150 data). Only the *values* are used:
   fold(c) is evaluated for all 65536 code units and re-encoded here.

2. Decomposition / composition: Apple's variant of NFD (TN1150 "Unicode Subtleties"):
   canonical decomposition per Unicode 3.2 (Python's unicodedata.ucd_3_2_0), BMP only,
   characters in U+2000-U+2FFF, U+F900-U+FAFF (and U+2F800-U+2FAFF) are NOT decomposed.
   Hangul syllables are decomposed algorithmically (code, not table).
   Composition pairs = primary composites (2-char canonical decompositions, no singletons,
   no non-starter decompositions, no composition exclusions) from the same set.
"""
import re
import sys
import unicodedata

U32 = unicodedata.ucd_3_2_0


def excluded(cp):
    return 0x2000 <= cp <= 0x2FFF or 0xF900 <= cp <= 0xFAFF or 0x2F800 <= cp <= 0x2FAFF


def load_fold(path):
    src = open(path, encoding="latin-1").read()
    m = re.search(r"=\s*\{(.*?)\};", src, re.S)
    body = re.sub(r"/\*.*?\*/", "", m.group(1), flags=re.S)
    body = re.sub(r"//[^\n]*", "", body)
    t = [int(x, 16) for x in re.findall(r"0x[0-9A-Fa-f]+", body)]
    fold = []
    for c in range(0x10000):
        hi = t[c >> 8]
        fold.append(t[hi + (c & 0xFF)] if hi else c)
    return fold


def decomp1(cp):
    """Single-level canonical decomposition in Unicode 3.2, or None."""
    if excluded(cp):
        return None
    d = U32.decomposition(chr(cp))
    if not d or d.startswith("<"):
        return None
    return [int(x, 16) for x in d.split()]


def full_decomp(cp):
    d = decomp1(cp)
    if d is None:
        return [cp]
    out = []
    for x in d:
        out.extend(full_decomp(x) if x <= 0xFFFF else [x])
    return out


def ccc(cp):
    return U32.combining(chr(cp))


def canonical_order(seq):
    s = list(seq)
    # stable bubble sort of non-starter runs by combining class
    for i in range(1, len(s)):
        j = i
        while j > 0 and ccc(s[j]) and ccc(s[j - 1]) > ccc(s[j]):
            s[j - 1], s[j] = s[j], s[j - 1]
            j -= 1
    return s


def emit_u16_array(name, values, per_line=12):
    out = [f"static const uint16_t {name}[{len(values)}] = {{"]
    for i in range(0, len(values), per_line):
        out.append("    " + ", ".join(f"0x{v:04X}" for v in values[i:i + per_line]) + ",")
    out.append("};")
    return "\n".join(out)


def main():
    fold = load_fold(sys.argv[1])

    # ---- case folding: two-level table (high byte -> 256-entry page), deduplicated pages
    pages, index = [], []
    identity_pages = {}
    for hi in range(256):
        page = fold[hi * 256:(hi + 1) * 256]
        if all(page[i] == hi * 256 + i for i in range(256)):
            index.append(0)
            continue
        try:
            k = pages.index(page)
        except ValueError:
            pages.append(page)
            k = len(pages) - 1
        index.append(256 + k * 256)
    fold_table = index + [v for p in pages for v in p]

    # ---- decomposition (BMP)
    dec_cps, dec_off, dec_pool = [], [], []
    for cp in range(0x10000):
        if 0xAC00 <= cp <= 0xD7A3 or 0xD800 <= cp <= 0xDFFF:
            continue
        d = full_decomp(cp)
        if d == [cp]:
            continue
        d = canonical_order(d)
        units = []
        for x in d:
            if x > 0xFFFF:
                x -= 0x10000
                units += [0xD800 + (x >> 10), 0xDC00 + (x & 0x3FF)]
            else:
                units.append(x)
        assert len(units) <= 7
        dec_cps.append(cp)
        dec_off.append(len(dec_pool) | (len(units) << 13))
        dec_pool += units
    assert len(dec_pool) < (1 << 13)

    # ---- combining classes (BMP, Unicode 3.2) as ranges of equal class
    ccc_ranges = []
    cur = None
    for cp in range(0x10000):
        c = ccc(cp)
        if c and cur and cur[1] == cp - 1 and cur[2] == c:
            cur[1] = cp
        elif c:
            cur = [cp, cp, c]
            ccc_ranges.append(cur)
        else:
            cur = None

    # ---- composition pairs
    pairs = []
    for cp in range(0x10000):
        if 0xAC00 <= cp <= 0xD7A3:
            continue
        d = decomp1(cp)
        if not d or len(d) != 2 or d[0] > 0xFFFF or d[1] > 0xFFFF:
            continue
        if ccc(cp) or ccc(d[0]):
            continue  # non-starter decomposition
        # composition exclusions (stable list, same set as current Unicode for 3.2 chars)
        if unicodedata.normalize("NFC", chr(d[0]) + chr(d[1])) != chr(cp):
            continue
        pairs.append(((d[0] << 16) | d[1], cp))
    pairs.sort()

    w = sys.stdout.write
    w("// GENERATED by tools/gen/gen_unicode_tables.py - do not edit.\n")
    w("// Case folding: Apple gLowerCaseTable (TN1150). Decomposition: Unicode 3.2 canonical,\n")
    w("// BMP, U+2000-2FFF and U+F900-FAFF excluded (TN1150). Hangul is handled in code.\n\n")
    w(f"// fold(c) = t[t[c>>8] + (c&0xFF)] if t[c>>8] else c; 0 = ignorable\n")
    w(emit_u16_array("kFoldTable", fold_table) + "\n\n")
    w(emit_u16_array("kDecompCp", dec_cps) + "\n\n")
    w("// low 13 bits: offset in kDecompPool, high 3 bits: length (UTF-16 units)\n")
    w(emit_u16_array("kDecompIdx", dec_off) + "\n\n")
    w(emit_u16_array("kDecompPool", dec_pool) + "\n\n")
    w("struct CccRange { uint16_t first, last; uint8_t ccc; };\n")
    w(f"static const CccRange kCccRanges[{len(ccc_ranges)}] = {{\n")
    for i in range(0, len(ccc_ranges), 6):
        w("    " + " ".join(f"{{0x{a:04X}, 0x{b:04X}, {c}}}," for a, b, c in ccc_ranges[i:i + 6]) + "\n")
    w("};\n\n")
    w("struct ComposePair { uint32_t pair; uint16_t composite; };\n")
    w(f"static const ComposePair kComposePairs[{len(pairs)}] = {{\n")
    for i in range(0, len(pairs), 4):
        w("    " + " ".join(f"{{0x{p:08X}, 0x{c:04X}}}," for p, c in pairs[i:i + 4]) + "\n")
    w("};\n")
    sys.stderr.write(f"fold {len(fold_table)} decomp {len(dec_cps)} pool {len(dec_pool)} "
                     f"ccc {len(ccc_ranges)} pairs {len(pairs)}\n")


if __name__ == "__main__":
    main()
