#include "codecs.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "bzlib.h"
#include "lzfse.h"
#include "zlib.h"

extern "C" {
size_t hfs_lzvn_decode(void *dst, size_t dstSize, const void *src, size_t srcSize, int *eos);
size_t hfs_lzvn_encode(void *dst, size_t dstSize, const void *src, size_t srcSize, void *work);
size_t hfs_lzvn_encode_scratch_size(void);
}

namespace hfs {

namespace {

Status bad(Codec c, const std::string &what)
{
    return Status::error(Err::Corrupt, std::string(codecName(c)) + ": " + what);
}

std::vector<uint8_t> &scratch(size_t n)
{
    thread_local std::vector<uint8_t> s;
    if (s.size() < n)
        s.resize(n);
    return s;
}

} // namespace

const char *codecName(Codec c)
{
    switch (c) {
    case Codec::Zlib: return "zlib";
    case Codec::Lzvn: return "LZVN";
    case Codec::Lzfse: return "LZFSE";
    case Codec::Bzip2: return "bzip2";
    case Codec::Adc: return "ADC";
    }
    return "?";
}

namespace {

// Apple Data Compression (UDCO images). Chunks: 1xxxxxxx = literal run of x+1 bytes;
// 01xxxxxx dddddddd dddddddd = copy x+4 bytes from distance d+1; 00xxxxyy dddddddd = copy
// x+3 bytes from distance (yy:d)+1.
Status adcDecode(const uint8_t *src, size_t srcLen, uint8_t *out, size_t outLen)
{
    size_t i = 0, o = 0;
    while (i < srcLen && o < outLen) {
        const uint8_t c = src[i++];
        if (c & 0x80) {
            size_t n = size_t(c & 0x7F) + 1;
            if (n > srcLen - i || n > outLen - o)
                return Status::error(Err::Corrupt, "ADC: literal past the end");
            std::memcpy(out + o, src + i, n);
            i += n;
            o += n;
            continue;
        }
        size_t n, dist;
        if (c & 0x40) {
            if (srcLen - i < 2)
                return Status::error(Err::Corrupt, "ADC: truncated");
            n = size_t(c & 0x3F) + 4;
            dist = (size_t(src[i]) << 8 | src[i + 1]) + 1;
            i += 2;
        } else {
            if (srcLen - i < 1)
                return Status::error(Err::Corrupt, "ADC: truncated");
            n = size_t((c >> 2) & 0x0F) + 3;
            dist = (size_t(c & 3) << 8 | src[i]) + 1;
            i += 1;
        }
        if (dist > o || n > outLen - o)
            return Status::error(Err::Corrupt, "ADC: bad back-reference");
        for (size_t k = 0; k < n; ++k, ++o) // overlapping copy, byte by byte
            out[o] = out[o - dist];
    }
    if (o != outLen)
        return Status::error(Err::Corrupt, "ADC: decoded " + std::to_string(o) +
                                               " bytes, expected " + std::to_string(outLen));
    return Status::success();
}

// Test-only ADC encoder: greedy matches within the 64 KiB window (long form) and literals.
void adcEncode(const uint8_t *src, size_t n, std::vector<uint8_t> &out)
{
    out.clear();
    size_t i = 0, litStart = 0;
    auto flushLit = [&](size_t end) {
        while (litStart < end) {
            size_t k = std::min<size_t>(128, end - litStart);
            out.push_back(uint8_t(0x80 | (k - 1)));
            out.insert(out.end(), src + litStart, src + litStart + k);
            litStart += k;
        }
    };
    while (i < n) {
        size_t bestLen = 0, bestDist = 0;
        const size_t maxBack = std::min<size_t>(i, 65536);
        for (size_t d = 1; d <= maxBack && d <= 4096; ++d) { // bounded search: tests only
            size_t l = 0;
            while (l < 67 && i + l < n && src[i + l] == src[i + l - d])
                ++l;
            if (l > bestLen) {
                bestLen = l;
                bestDist = d;
            }
        }
        if (bestLen >= 4) {
            flushLit(i);
            out.push_back(uint8_t(0x40 | (bestLen - 4)));
            out.push_back(uint8_t((bestDist - 1) >> 8));
            out.push_back(uint8_t(bestDist - 1));
            i += bestLen;
            litStart = i;
        } else {
            ++i;
        }
    }
    flushLit(n);
}

} // namespace

Status decompress(Codec c, const uint8_t *src, size_t srcLen, uint8_t *out, size_t outLen)
{
    switch (c) {
    case Codec::Zlib: {
        z_stream z;
        std::memset(&z, 0, sizeof z);
        if (inflateInit(&z) != Z_OK)
            return Status::error(Err::Io, "zlib: inflateInit failed");
        z.next_in = const_cast<Bytef *>(src);
        z.avail_in = uInt(srcLen);
        z.next_out = out;
        z.avail_out = uInt(outLen);
        int r = inflate(&z, Z_FINISH);
        size_t produced = outLen - z.avail_out;
        inflateEnd(&z);
        if (r != Z_STREAM_END)
            return bad(c, "inflate error " + std::to_string(r));
        if (produced != outLen)
            return bad(c, "decoded " + std::to_string(produced) + " bytes, expected " +
                              std::to_string(outLen));
        return Status::success();
    }
    case Codec::Lzvn: {
        // The decoder stops when the buffer is full: one spare byte tells "exactly outLen"
        // from "longer".
        int eos = 0;
        std::vector<uint8_t> tmp(outLen + 1);
        size_t n = hfs_lzvn_decode(tmp.data(), tmp.size(), src, srcLen, &eos);
        if (n != outLen)
            return bad(c, "decoded " + std::to_string(n) + " bytes, expected " +
                              std::to_string(outLen) + (eos ? "" : " (truncated stream)"));
        std::memcpy(out, tmp.data(), outLen);
        return Status::success();
    }
    case Codec::Lzfse: {
        // lzfse_decode_buffer() silently truncates to the buffer size: decode into one byte
        // more to tell "exactly outLen" from "longer".
        std::vector<uint8_t> tmp(outLen + 1);
        std::vector<uint8_t> &work = scratch(lzfse_decode_scratch_size());
        size_t n = lzfse_decode_buffer(tmp.data(), tmp.size(), src, srcLen, work.data());
        if (n != outLen)
            return bad(c, "decoded " + std::to_string(n) + " bytes, expected " +
                              std::to_string(outLen));
        std::memcpy(out, tmp.data(), outLen);
        return Status::success();
    }
    case Codec::Bzip2: {
        // One spare byte again: BZ_OUTBUFF_FULL means "longer than expected".
        std::vector<uint8_t> tmp(outLen + 1);
        unsigned int n = unsigned(tmp.size());
        int r = BZ2_bzBuffToBuffDecompress(reinterpret_cast<char *>(tmp.data()), &n,
                                           const_cast<char *>(reinterpret_cast<const char *>(src)),
                                           unsigned(srcLen), 0, 0);
        if (r != BZ_OK)
            return bad(c, "error " + std::to_string(r));
        if (n != outLen)
            return bad(c, "decoded " + std::to_string(n) + " bytes, expected " +
                              std::to_string(outLen));
        std::memcpy(out, tmp.data(), outLen);
        return Status::success();
    }
    case Codec::Adc:
        return adcDecode(src, srcLen, out, outLen);
    }
    return Status::error(Err::Unsupported, "unknown codec");
}

bool compress(Codec c, const uint8_t *src, size_t srcLen, std::vector<uint8_t> &out)
{
    switch (c) {
    case Codec::Zlib: {
        uLongf n = compressBound(uLong(srcLen));
        out.resize(n);
        if (compress2(out.data(), &n, src, uLong(srcLen), 9) != Z_OK)
            return false;
        out.resize(n);
        return true;
    }
    case Codec::Lzvn: {
        std::vector<uint8_t> &work = scratch(hfs_lzvn_encode_scratch_size());
        out.resize(srcLen + srcLen / 2 + 64);
        size_t n = hfs_lzvn_encode(out.data(), out.size(), src, srcLen, work.data());
        if (!n)
            return false;
        out.resize(n);
        return true;
    }
    case Codec::Lzfse: {
        std::vector<uint8_t> &work = scratch(lzfse_encode_scratch_size());
        out.resize(srcLen + srcLen / 2 + 64);
        size_t n = lzfse_encode_buffer(out.data(), out.size(), src, srcLen, work.data());
        if (!n)
            return false;
        out.resize(n);
        return true;
    }
    case Codec::Bzip2: {
        unsigned int n = unsigned(srcLen + srcLen / 100 + 600);
        out.resize(n);
        if (BZ2_bzBuffToBuffCompress(reinterpret_cast<char *>(out.data()), &n,
                                     const_cast<char *>(reinterpret_cast<const char *>(src)),
                                     unsigned(srcLen), 9, 0, 0) != BZ_OK)
            return false;
        out.resize(n);
        return true;
    }
    case Codec::Adc:
        adcEncode(src, srcLen, out);
        return true;
    }
    return false;
}

} // namespace hfs
