#include "winfsp_loader.h"

#include "winfsp_mingw.h"

namespace hfsmount {

bool loadWinFsp(std::wstring *error)
{
    NTSTATUS st = FspLoad(nullptr);
    if (!NT_SUCCESS(st)) {
        if (error)
            *error = L"WinFsp is not installed (cannot load winfsp-x64.dll from WinFsp InstallDir). "
                     L"Install WinFsp 2.x.";
        return false;
    }
    return true;
}

} // namespace hfsmount
