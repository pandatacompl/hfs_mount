#pragma once
// Read-only byte streams: what a file's data, a resource fork, an extended attribute or a
// decmpfs-compressed file looks like to the mount layer. Implementations are thread-safe.
#include <cstdint>
#include <memory>
#include <vector>

#include "fork.h"
#include "status.h"

namespace hfs {

class ByteStream
{
public:
    virtual ~ByteStream() = default;
    virtual uint64_t size() const = 0;
    // Reads up to len bytes at offset (clamped to size()); *got = bytes read.
    virtual Status read(uint64_t offset, void *buf, size_t len, size_t *got) const = 0;
};

using StreamPtr = std::shared_ptr<const ByteStream>;

class ForkStream : public ByteStream
{
public:
    explicit ForkStream(std::shared_ptr<Fork> f) : m_fork(std::move(f)) {}
    uint64_t size() const override { return m_fork->size(); }
    Status read(uint64_t offset, void *buf, size_t len, size_t *got) const override;
    const Fork &fork() const { return *m_fork; }

private:
    std::shared_ptr<Fork> m_fork;
};

class MemoryStream : public ByteStream
{
public:
    explicit MemoryStream(std::vector<uint8_t> d) : m_data(std::move(d)) {}
    uint64_t size() const override { return m_data.size(); }
    Status read(uint64_t offset, void *buf, size_t len, size_t *got) const override;
    const std::vector<uint8_t> &data() const { return m_data; }

private:
    std::vector<uint8_t> m_data;
};

// Reads the whole stream (tests, CLI). Fails on streams larger than maxSize.
Status readAll(const ByteStream &s, std::vector<uint8_t> &out, uint64_t maxSize = 1ull << 32);

} // namespace hfs
