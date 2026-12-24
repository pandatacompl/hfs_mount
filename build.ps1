# Build all (Qt 5.14.2 + MinGW 7.3.0). Usage:
#   .\build.ps1                 # release build into build\
#   .\build.ps1 -Debug
#   .\build.ps1 -Test           # build + run hfscore_tests (with testdata\ if present)
#   .\build.ps1 -GuiTest        # + hfsgui_tests: GUI scenarios offscreen, real mounts (WinFsp, admin)
#   .\build.ps1 -Clean
#   .\build.ps1 -Deploy         # + Qt DLLs next to pandata-hfsgui.exe, to run it without Qt on PATH
#   .\build.ps1 -Fuzz [-FuzzCases N]  # + hfs_fuzz over all golden images (child processes, build\fuzz)
#   .\build.ps1 -Installer      # + build\installer\pandata-hfsmount-setup-<version>.exe (NSIS, WinFsp MSI inside)
#   .\build.ps1 -Installer -Sign -CertThumbprint <sha1>   # + Authenticode signature (signtool,
#                               # certificate in the Windows store; or -CertFile x.pfx -CertPassword ...)
#   .\build.ps1 -Installer -SigningMetadata ..\_ms_signing\metadata.json
#                               # signature by Azure Artifact Signing (run `az login` first); portable
#                               # SignTool, dlib, .NET and Azure CLI are taken from -SigningTools
#                               # (default: the folder _ms_signing next to the repository)
param([string]$SigningMetadata = "", [string]$SigningTools = "",
[switch]$Debug, [switch]$Test, [switch]$GuiTest, [switch]$Clean, [switch]$Deploy, [switch]$Installer, [switch]$Fuzz, [int]$FuzzCases = 2000,
      [switch]$Sign, [string]$CertThumbprint = "", [string]$CertFile = "", [string]$CertPassword = "",
      [string]$TimestampUrl = "http://timestamp.digicert.com", [int]$Jobs = 8)
# "Continue": compilers write warnings to stderr; failures are detected via $LASTEXITCODE.
$ErrorActionPreference = "Continue"
$root = $PSScriptRoot
if ($SigningMetadata) { $Sign = $true }
if (-not $SigningTools) { $SigningTools = Join-Path (Split-Path $root) "_ms_signing" }
$timestampGiven = $PSBoundParameters.ContainsKey("TimestampUrl")
$env:PATH = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64\bin;C:\Qt\Qt5.14.2\Tools\mingw730_64\bin;$env:PATH"

$build = Join-Path $root "build"
if ($Clean -and (Test-Path $build)) { Remove-Item -Recurse -Force $build }
New-Item -ItemType Directory -Force $build | Out-Null

& (Join-Path $root "third_party\winfsp\gen_delaylib.ps1")
if (-not $?) { throw "gen_delaylib failed" }

# qmake's windres rule depends only on the .rc, not on the .ico it pulls in: drop stale
# resource objects so a regenerated icon (tools/gen/make_icon.py) gets into the exe.
$ico = Get-Item (Join-Path $root "assets\icon\pandata-hfsmount.ico")
Get-ChildItem $build -Recurse -Filter *_res.o -ErrorAction SilentlyContinue |
    Where-Object { $_.LastWriteTime -lt $ico.LastWriteTime } | Remove-Item -Force

Push-Location $build
try {
    $cfg = if ($Debug) { "CONFIG+=debug" } else { "CONFIG+=release" }
    # -r: also regenerate the sub-project Makefiles; without it a new #include (version.h) is not
    # a dependency and stale objects are linked in.
    & qmake -r (Join-Path $root "hfs_mount.pro") $cfg
    if ($LASTEXITCODE -ne 0) { throw "qmake failed" }
    & mingw32-make "-j$Jobs"
    if ($LASTEXITCODE -ne 0) { throw "build failed" }
} finally { Pop-Location }

if ($Test) {
    $td = Join-Path $root "testdata"
    & (Join-Path $build "bin\hfscore_tests.exe") $td
    if ($LASTEXITCODE -ne 0) { throw "tests failed" }
}

if ($Fuzz) {
    & (Join-Path $build "bin\hfs_fuzz.exe") run (Join-Path $root "testdata") (Join-Path $build "fuzz") --cases $FuzzCases --jobs ([Environment]::ProcessorCount - 2)
    if ($LASTEXITCODE -ne 0) { throw "fuzz findings (build\fuzz\findings.tsv, tools\dev\fuzz_triage.py)" }
}

if ($GuiTest -or $Installer) {
    $Deploy = $true # Qt DLLs + the offscreen platform plugin next to the test
}

if ($Deploy) {
    # Explicit list (windeployqt 5.14 fails on the stripped MinGW binary: "Unable to find the
    # platform plugin"). Debug builds use the *d.dll variants.
    $qt = "C:\Qt\Qt5.14.2\5.14.2\mingw73_64"
    $d = if ($Debug) { "d" } else { "" }
    $bin = Join-Path $build "bin"
    $copy = @(
        @("$qt\bin\Qt5Core$d.dll", $bin), @("$qt\bin\Qt5Gui$d.dll", $bin), @("$qt\bin\Qt5Widgets$d.dll", $bin),
        @("$qt\bin\libgcc_s_seh-1.dll", $bin), @("$qt\bin\libstdc++-6.dll", $bin), @("$qt\bin\libwinpthread-1.dll", $bin),
        @("$qt\plugins\platforms\qwindows$d.dll", "$bin\platforms"),
        @("$qt\plugins\platforms\qoffscreen$d.dll", "$bin\platforms"), # hfsgui_tests
        @("$qt\plugins\styles\qwindowsvistastyle$d.dll", "$bin\styles"))
    foreach ($p in $copy) {
        New-Item -ItemType Directory -Force $p[1] | Out-Null
        Copy-Item $p[0] $p[1] -Force
    }
    Write-Host "deployed Qt runtime into $bin"
}

function Find-SignTool {
    $c = Get-Command signtool.exe -ErrorAction SilentlyContinue
    if ($c) { return $c.Source }
    $kits = "C:\Program Files (x86)\Windows Kits\10\bin"
    if (Test-Path $kits) {
        $s = Get-ChildItem $kits -Recurse -Filter signtool.exe -ErrorAction SilentlyContinue |
             Where-Object { $_.FullName -match '\\x64\\' } | Sort-Object FullName -Descending | Select-Object -First 1
        if ($s) { return $s.FullName }
    }
    return $null
}

function Invoke-Sign([string[]]$files) {
    $a = @("sign") + $signArgs
    if ($CertPassword) { $a += @("/p", $CertPassword) }
    & $signTool @a @files
    if ($LASTEXITCODE -ne 0) { throw "signtool failed" }
    if ($SigningMetadata) {
        & $signTool verify /pa /q @files
        if ($LASTEXITCODE -ne 0) { throw "signature verification failed" }
    }
}

# Signing set-up, checked before the staging so that a missing tool fails early.
if ($Sign) {
    $signArgs = @("/fd", "sha256", "/td", "sha256", "/d", "Pandata HFS Mount")
    if ($SigningMetadata) {
        $meta = (Resolve-Path $SigningMetadata -ErrorAction Stop).Path
        $signTool = Get-ChildItem "$SigningTools\microsoft.windows.sdk.buildtools\bin\*\x64\signtool.exe" -ErrorAction SilentlyContinue |
            Sort-Object FullName -Descending | Select-Object -First 1 -ExpandProperty FullName
        $dlib = "$SigningTools\microsoft.artifactsigning.client\bin\x64\Azure.CodeSigning.Dlib.dll"
        if (-not $signTool -or -not (Test-Path $dlib)) { throw "Artifact Signing tools not found in $SigningTools" }
        if (Test-Path "$SigningTools\dotnet\dotnet.exe") {
            $env:DOTNET_ROOT = "$SigningTools\dotnet"
            $env:PATH = "$SigningTools\dotnet;$env:PATH"
        }
        if (Test-Path "$SigningTools\azcli\bin\az.cmd") { $env:PATH = "$SigningTools\azcli\bin;$env:PATH" }
        # Artifact Signing certificates live for three days: the time stamp keeps the signature valid.
        if (-not $timestampGiven) { $TimestampUrl = "http://timestamp.acs.microsoft.com" }
        $signArgs += @("/dlib", $dlib, "/dmdf", $meta)
    } else {
        $signTool = Find-SignTool
        if (-not $signTool) { throw "signtool.exe not found (Windows SDK 'Signing Tools'); cannot sign" }
        if ($CertFile) { $signArgs += @("/f", (Resolve-Path $CertFile -ErrorAction Stop).Path) }
        elseif ($CertThumbprint) { $signArgs += @("/sha1", $CertThumbprint) }
        else { throw "-Sign needs -SigningMetadata, -CertThumbprint or -CertFile" }
    }
    $signArgs += @("/tr", $TimestampUrl)
}

if ($Installer) {
    $verH = Get-Content (Join-Path $root "src\hfscore\version.h") -Raw
    $maj = [regex]::Match($verH, 'MAJOR (\d+)').Groups[1].Value
    $min = [regex]::Match($verH, 'MINOR (\d+)').Groups[1].Value
    $pat = [regex]::Match($verH, 'PATCH (\d+)').Groups[1].Value
    $vstr = [regex]::Match($verH, 'VERSION_STR\s+"([^"]+)"').Groups[1].Value
    $winfspVer = "2.2.26323"
    $msi = Join-Path $root "third_party\winfsp\dist\winfsp-$winfspVer.msi"
    $msiSha = "36CE01F9EEDBBE6842B7FB4BEDC79D7D4F71983E8ACEB6877B46A07B331C7E19"
    if (-not (Test-Path $msi)) {
        New-Item -ItemType Directory -Force (Split-Path $msi) | Out-Null
        Write-Host "downloading WinFsp $winfspVer MSI"
        Invoke-WebRequest "https://github.com/winfsp/winfsp/releases/download/v2.2/winfsp-$winfspVer.msi" -OutFile $msi -UserAgent "build-script"
    }
    if ((Get-FileHash $msi -Algorithm SHA256).Hash -ne $msiSha) { throw "${msi}: SHA-256 mismatch" }
    if ((Get-AuthenticodeSignature $msi).Status -ne "Valid") { throw "${msi}: signature not valid" }

    $bin = Join-Path $build "bin"
    $stage = Join-Path $build "stage"
    if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
    New-Item -ItemType Directory -Force "$stage\platforms", "$stage\styles", "$stage\licenses\mingw-licenses" | Out-Null
    foreach ($f in "pandata-hfsgui.exe", "pandata-hfsmount.exe", "Qt5Core.dll", "Qt5Gui.dll", "Qt5Widgets.dll",
                   "libgcc_s_seh-1.dll", "libstdc++-6.dll", "libwinpthread-1.dll") {
        Copy-Item (Join-Path $bin $f) $stage
    }
    Copy-Item "$bin\platforms\qwindows.dll" "$stage\platforms"
    Copy-Item "$bin\styles\qwindowsvistastyle.dll" "$stage\styles"
    if ($Sign) { Invoke-Sign @("$stage\pandata-hfsgui.exe", "$stage\pandata-hfsmount.exe") }
    $utf8bom = New-Object System.Text.UTF8Encoding $true
    [IO.File]::WriteAllText("$stage\README.txt", (Get-Content (Join-Path $root "installer\README.txt") -Raw -Encoding UTF8), $utf8bom)
    Copy-Item (Join-Path $root "installer\THIRD_PARTY.txt") "$stage\licenses"
    Copy-Item (Join-Path $root "LICENSE") "$stage\licenses\pandata-hfsmount-LICENSE.txt"
    Copy-Item "C:\Program Files (x86)\WinFsp\License.txt" "$stage\licenses\WinFsp-License.txt"
    Copy-Item "C:\Qt\Qt5.14.2\Licenses\LICENSE" "$stage\licenses\Qt-LICENSE.txt"
    Copy-Item (Join-Path $root "third_party\zlib\LICENSE") "$stage\licenses\zlib-LICENSE.txt"
    Copy-Item (Join-Path $root "third_party\lzfse\LICENSE") "$stage\licenses\lzfse-LICENSE.txt"
    Copy-Item (Join-Path $root "third_party\bzip2\LICENSE") "$stage\licenses\bzip2-LICENSE.txt"
    foreach ($d in "gcc", "mingw-w64", "winpthreads") {
        Copy-Item -Recurse "C:\Qt\Qt5.14.2\Tools\mingw730_64\licenses\$d" "$stage\licenses\mingw-licenses\$d"
    }

    $outDir = Join-Path $build "installer"
    New-Item -ItemType Directory -Force $outDir | Out-Null
    $setup = Join-Path $outDir "pandata-hfsmount-setup-$vstr.exe"
    $makensis = "C:\msys64\mingw64\bin\makensis.exe"
    if (-not (Test-Path $makensis)) { throw "NSIS not found: pacman -S mingw-w64-x86_64-nsis" }
    $nsisSign = @()
    if ($Sign) {
        # uninstall.exe only exists inside makensis: it signs it through this script. The .pfx
        # password goes through the environment, not into the file.
        $signCmd = Join-Path $build "sign-one.cmd"
        $line = "@`"$signTool`" sign " + (($signArgs | ForEach-Object { "`"$_`"" }) -join " ")
        if ($CertPassword) { $env:HFS_SIGN_PASSWORD = $CertPassword; $line += " /p `"%HFS_SIGN_PASSWORD%`"" }
        Set-Content -Path $signCmd -Value "$line `"%~1`"" -Encoding Default
        $nsisSign = @("/DSIGNCMD=$signCmd")
    }
    & $makensis -V2 "/DVERSION=$maj.$min.$pat" "/DVERSION_STR=$vstr" "/DSTAGE=$stage" "/DWINFSP_MSI=$msi" `
        "/DWINFSP_VERSION=$winfspVer" "/DOUTFILE=$setup" @nsisSign (Join-Path $root "installer\pandata-hfsmount.nsi")
    if ($LASTEXITCODE -ne 0) { throw "makensis failed" }
    if ($Sign) { Invoke-Sign @($setup) }
    Write-Host "installer: $setup ($([math]::Round((Get-Item $setup).Length / 1MB, 1)) MiB)"

    # GPL: the source archive of exactly this version is published next to the installer.
    # Internal files are left out by "export-ignore" in .gitattributes.
    if (Test-Path (Join-Path $root ".git")) {
        if (& git -C $root status --porcelain) {
            Write-Warning "uncommitted changes: the source archive would not match the installer"
            throw "commit first, then build the installer"
        }
        $src = Join-Path $outDir "pandata-hfsmount-src-$vstr.zip"
        & git -C $root archive --format=zip --prefix="pandata-hfsmount-src-$vstr/" -o $src HEAD
        if ($LASTEXITCODE -ne 0) { throw "git archive failed" }
        Write-Host "source: $src"
    }
}

if ($GuiTest) {
    $work = Join-Path $build "guitest"
    & (Join-Path $build "bin\hfsgui_tests.exe") (Join-Path $root "testdata") $work
    if ($LASTEXITCODE -ne 0) { throw "GUI tests failed" }
}
