#pragma once
// Block decompressors over third_party/codecs: decmpfs (zlib, LZVN, LZFSE) and UDIF disk
// image chunks (zlib, bzip2, LZFSE, ADC - stage 11b).
#include <cstddef>
#include <cstdint>
#include <vector>

#include "status.h"

namespace hfs {

enum class Codec { Zlib, Lzvn, Lzfse, Bzip2, Adc };

const char *codecName(Codec c);

// Decodes `src` into exactly `outLen` bytes. A corrupt stream, or one that decodes to a
// different length, is Err::Corrupt. Thread-safe.
Status decompress(Codec c, const uint8_t *src, size_t srcLen, uint8_t *out, size_t outLen);

// Encoders - for unit tests and the synthetic test-image generator only. false on failure.
bool compress(Codec c, const uint8_t *src, size_t srcLen, std::vector<uint8_t> &out);

} // namespace hfs
