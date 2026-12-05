#pragma once
// Error reporting for the HFS+ core (no exceptions cross the core API).
#include <cstdint>
#include <string>

namespace hfs {

enum class Err {
    Ok = 0,
    Io,          // device read failed (win32 error in `win32`)
    Corrupt,     // on-disk structure violates TN1150 invariants
    NotFound,
    NotDir,
    IsDir,
    Invalid,     // bad argument (e.g. name too long)
    Unsupported, // valid on disk but not handled (yet)
    // write path (stage 6)
    Exists,      // name already taken (by the volume's case rules)
    NotEmpty,    // folder still has children
    NoSpace,     // no free allocation blocks / B-tree cannot grow
    Denied,      // not allowed: metadata object, locked file, volume switched to read-only
};

struct Status
{
    Err         code = Err::Ok;
    uint32_t    win32 = 0;
    std::string msg;

    bool ok() const { return code == Err::Ok; }
    explicit operator bool() const { return ok(); }

    static Status success() { return Status(); }
    static Status error(Err c, std::string m, uint32_t w = 0)
    {
        Status s;
        s.code = c;
        s.msg = std::move(m);
        s.win32 = w;
        return s;
    }
};

const char *errName(Err e);
std::string describe(const Status &s);

} // namespace hfs
