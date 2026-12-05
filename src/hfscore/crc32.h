#pragma once
// CRC-32 (IEEE 802.3, reflected poly 0xEDB88320) as used by GPT headers and entry arrays.
#include <cstddef>
#include <cstdint>

namespace hfs {

// Incremental: crc32(crc32(0, a, n), b, m) == crc32 of a||b.
uint32_t crc32(uint32_t crc, const void *data, size_t len);

inline uint32_t crc32(const void *data, size_t len) { return crc32(0, data, len); }

} // namespace hfs
