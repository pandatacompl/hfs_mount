# Generates MinGW delay-import library for the installed WinFsp DLL:
#   third_party/winfsp/lib/libwinfsp-x64.delay.a
# Requires: WinFsp installed with "Developer" feature, MinGW (Qt Tools\mingw730_64) on PATH.
param(
    [string]$WinFspDir = $(
        $k = Get-ItemProperty "HKLM:\SOFTWARE\WOW6432Node\WinFsp" -ErrorAction SilentlyContinue
        if ($k -and $k.InstallDir) { $k.InstallDir.TrimEnd('\') } else { "C:\Program Files (x86)\WinFsp" }
    )
)
# Native tools write progress to stderr; PS 5.1 + "Stop" would turn that into errors.
$ErrorActionPreference = "Continue"
$dll = Join-Path $WinFspDir "bin\winfsp-x64.dll"
if (-not (Test-Path $dll)) { throw "WinFsp DLL not found: $dll (install WinFsp with Developer feature)" }

$out = Join-Path $PSScriptRoot "lib"
New-Item -ItemType Directory -Force $out | Out-Null
$def = Join-Path $out "winfsp-x64.def"
$lib = Join-Path $out "libwinfsp-x64.delay.a"

if ((Test-Path $lib) -and ((Get-Item $lib).LastWriteTime -gt (Get-Item $dll).LastWriteTime)) {
    Write-Host "delaylib up to date: $lib"; exit 0
}

Push-Location $out
try {
    & gendef - $dll 2>$null | Set-Content -Encoding ascii $def
    if ($LASTEXITCODE -ne 0) { throw "gendef failed" }
    & dlltool --input-def $def --dllname winfsp-x64.dll --output-delaylib $lib
    if ($LASTEXITCODE -ne 0) { throw "dlltool failed" }
} finally { Pop-Location }
Write-Host "generated: $lib"
