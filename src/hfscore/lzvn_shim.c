/* C shim over the LZVN parts of lzfse that are not in its public header (lzfse_internal.h is
 * C-only). */
#include <string.h>

#pragma GCC diagnostic ignored "-Wsign-compare" /* third-party headers */
#include "lzfse_internal.h"
#include "lzvn_decode_base.h"

/* Decodes until end-of-stream or until dst is full. Returns the number of bytes written;
 * *eos = an end-of-stream marker was decoded. */
size_t hfs_lzvn_decode(void *dst, size_t dstSize, const void *src, size_t srcSize, int *eos)
{
    lzvn_decoder_state s;
    memset(&s, 0, sizeof s);
    s.src = (const unsigned char *)src;
    s.src_end = s.src + srcSize;
    s.dst = s.dst_begin = s.dst_current = (unsigned char *)dst;
    s.dst_end = s.dst + dstSize;
    lzvn_decode(&s);
    *eos = s.end_of_stream;
    return (size_t)(s.dst - s.dst_begin);
}

size_t hfs_lzvn_encode(void *dst, size_t dstSize, const void *src, size_t srcSize, void *work)
{
    return lzvn_encode_buffer(dst, dstSize, src, srcSize, work);
}

size_t hfs_lzvn_encode_scratch_size(void) { return lzvn_encode_scratch_size(); }
