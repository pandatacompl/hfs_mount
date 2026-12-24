#pragma once
// Stage 0 PoC: static read-only in-memory tree exposed through WinFsp.
// Proves that the MinGW 7.3 build of the WinFsp host works end to end (drive letter,
// Explorer/cmd access, Unicode names, large reads). Replaced by the HFS+ backend in stage 3.
#include <cstdint>
#include <string>

namespace hfsmount {

struct DemoMountOptions
{
    std::wstring mountPoint = L"*";   // "X:" or "*" (first free letter from Z: down)
    uint32_t     timeoutSec = 0;      // 0 = until Ctrl+C
    uint32_t     debugFlags = 0;      // WinFsp debug log mask (-1 = all) -> stderr
};

int runDemoMount(const DemoMountOptions &opt);

} // namespace hfsmount
