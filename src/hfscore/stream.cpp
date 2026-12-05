#include "stream.h"

#include <algorithm>
#include <cstring>

namespace hfs {

Status ForkStream::read(uint64_t offset, void *buf, size_t len, size_t *got) const
{
    *got = 0;
    if (offset >= m_fork->size())
        return Status::success();
    size_t n = size_t(std::min<uint64_t>(len, m_fork->size() - offset));
    Status st = m_fork->read(offset, buf, n);
    if (st)
        *got = n;
    return st;
}

Status MemoryStream::read(uint64_t offset, void *buf, size_t len, size_t *got) const
{
    *got = 0;
    if (offset >= m_data.size())
        return Status::success();
    size_t n = size_t(std::min<uint64_t>(len, m_data.size() - offset));
    std::memcpy(buf, m_data.data() + offset, n);
    *got = n;
    return Status::success();
}

Status readAll(const ByteStream &s, std::vector<uint8_t> &out, uint64_t maxSize)
{
    if (s.size() > maxSize)
        return Status::error(Err::Invalid, "stream too large (" + std::to_string(s.size()) + " bytes)");
    out.resize(size_t(s.size()));
    size_t done = 0;
    while (done < out.size()) {
        size_t got = 0;
        Status st = s.read(done, out.data() + done, std::min<size_t>(out.size() - done, 1 << 20), &got);
        if (!st)
            return st;
        if (!got)
            return Status::error(Err::Corrupt, "stream ended early");
        done += got;
    }
    return Status::success();
}

} // namespace hfs
