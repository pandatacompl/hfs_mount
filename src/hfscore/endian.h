#pragma once
// HFS+ on-disk structures are big-endian. Helpers for unaligned BE access.
#include <cstdint>
#include <cstring>

namespace hfs {

inline uint16_t be16(const void *p)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    return uint16_t((b[0] << 8) | b[1]);
}

inline uint32_t be32(const void *p)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    return (uint32_t(b[0]) << 24) | (uint32_t(b[1]) << 16) | (uint32_t(b[2]) << 8) | b[3];
}

inline uint64_t be64(const void *p)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    return (uint64_t(be32(b)) << 32) | be32(b + 4);
}

// Little-endian (GPT, MBR, journal on Intel Macs).
inline uint16_t le16(const void *p)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    return uint16_t(b[0] | (b[1] << 8));
}

inline uint32_t le32(const void *p)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    return uint32_t(b[0]) | (uint32_t(b[1]) << 8) | (uint32_t(b[2]) << 16) | (uint32_t(b[3]) << 24);
}

inline uint64_t le64(const void *p)
{
    const uint8_t *b = static_cast<const uint8_t *>(p);
    return uint64_t(le32(b)) | (uint64_t(le32(b + 4)) << 32);
}

inline void putLe16(void *p, uint16_t v)
{
    uint8_t *b = static_cast<uint8_t *>(p);
    b[0] = uint8_t(v); b[1] = uint8_t(v >> 8);
}

inline void putLe32(void *p, uint32_t v)
{
    uint8_t *b = static_cast<uint8_t *>(p);
    b[0] = uint8_t(v); b[1] = uint8_t(v >> 8); b[2] = uint8_t(v >> 16); b[3] = uint8_t(v >> 24);
}

inline void putLe64(void *p, uint64_t v)
{
    putLe32(p, uint32_t(v));
    putLe32(static_cast<uint8_t *>(p) + 4, uint32_t(v >> 32));
}

inline void putBe16(void *p, uint16_t v)
{
    uint8_t *b = static_cast<uint8_t *>(p);
    b[0] = uint8_t(v >> 8); b[1] = uint8_t(v);
}

inline void putBe32(void *p, uint32_t v)
{
    uint8_t *b = static_cast<uint8_t *>(p);
    b[0] = uint8_t(v >> 24); b[1] = uint8_t(v >> 16); b[2] = uint8_t(v >> 8); b[3] = uint8_t(v);
}

inline void putBe64(void *p, uint64_t v)
{
    putBe32(p, uint32_t(v >> 32));
    putBe32(static_cast<uint8_t *>(p) + 4, uint32_t(v));
}

} // namespace hfs
