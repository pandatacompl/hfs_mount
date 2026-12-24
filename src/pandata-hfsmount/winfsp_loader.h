#pragma once
#include <string>

namespace hfsmount {

// Load winfsp-x64.dll from the WinFsp install dir (registry InstallDir) before the first
// delay-loaded call. Returns false and fills `error` if WinFsp is not installed.
bool loadWinFsp(std::wstring *error);

} // namespace hfsmount
