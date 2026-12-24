; HFS+ mount for Windows - installer (stage 10). Built by `.\build.ps1 -Installer`:
;   makensis /DVERSION=x.y.z /DVERSION_STR=... /DSTAGE=<dir> /DWINFSP_MSI=<msi> /DWINFSP_VERSION=2.2.26323
;            /DOUTFILE=<setup.exe> installer\pandata-hfsmount.nsi
; STAGE holds exactly what is installed (exe, Qt runtime, plugins, licenses, README.txt).
;
; - per-machine, %ProgramFiles%\Pandata\HFS Mount, administrator rights
; - WinFsp: the bundled MSI (signed by Navimatics) is installed when WinFsp is missing or older
;   than WINFSP_VERSION; a newer one is left alone. The uninstaller never removes WinFsp (other
;   programs may use it) - it says so.
; - Start menu shortcut to pandata-hfsgui.exe (asks for elevation itself, manifest), optional desktop one
; - refuses to install / uninstall while pandata-hfsgui.exe or pandata-hfsmount.exe run (a mounted volume)

Unicode true
ManifestDPIAware true
RequestExecutionLevel admin
SetCompressor /SOLID lzma

; build.ps1 -Sign: sign the generated uninstaller; a failure stops the build
!ifdef SIGNCMD
  !uninstfinalize '"${SIGNCMD}" "%1"' = 0
!endif

!ifndef VERSION
  !error "VERSION not defined (use build.ps1 -Installer)"
!endif

!define PRODUCT     "Pandata HFS Mount"
!define PUBLISHER   "Pandata Sp. z o.o."
!define REGKEY      "Software\Microsoft\Windows\CurrentVersion\Uninstall\PandataHfsMount"

!include "MUI2.nsh"
!include "x64.nsh"
!include "LogicLib.nsh"
!include "FileFunc.nsh"
!include "WordFunc.nsh"

Name "${PRODUCT} ${VERSION_STR}"
OutFile "${OUTFILE}"
InstallDir "$PROGRAMFILES64\Pandata\HFS Mount"
InstallDirRegKey HKLM "${REGKEY}" "InstallLocation"
BrandingText "${PRODUCT} ${VERSION_STR}"

VIProductVersion "${VERSION}.0"
VIAddVersionKey /LANG=1033 "ProductName" "${PRODUCT}"
VIAddVersionKey /LANG=1033 "CompanyName" "${PUBLISHER}"
VIAddVersionKey /LANG=1033 "FileDescription" "${PRODUCT} setup"
VIAddVersionKey /LANG=1033 "FileVersion" "${VERSION_STR}"
VIAddVersionKey /LANG=1033 "ProductVersion" "${VERSION_STR}"
VIAddVersionKey /LANG=1033 "LegalCopyright" "(c) ${PUBLISHER}"

!define MUI_ABORTWARNING
!define MUI_ICON   "${__FILEDIR__}\..\assets\icon\pandata-hfsmount.ico"
!define MUI_UNICON "${__FILEDIR__}\..\assets\icon\pandata-hfsmount.ico"
!define MUI_FINISHPAGE_RUN "$INSTDIR\pandata-hfsgui.exe"
!define MUI_FINISHPAGE_RUN_NOTCHECKED
!define MUI_FINISHPAGE_SHOWREADME "$INSTDIR\README.txt"
!define MUI_FINISHPAGE_SHOWREADME_NOTCHECKED

!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "${STAGE}\licenses\THIRD_PARTY.txt"
!insertmacro MUI_PAGE_COMPONENTS
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES

!insertmacro MUI_LANGUAGE "English"

LangString S_Main      ${LANG_ENGLISH} "Pandata HFS Mount (required)"
LangString S_WinFsp    ${LANG_ENGLISH} "WinFsp ${WINFSP_VERSION} (file system driver)"
LangString S_Desktop   ${LANG_ENGLISH} "Desktop shortcut"
LangString M_Running   ${LANG_ENGLISH} "Pandata HFS Mount is running (pandata-hfsgui.exe / pandata-hfsmount.exe). Unmount the volumes and close it, then press Retry."
LangString M_64        ${LANG_ENGLISH} "64-bit Windows 10 or 11 is required."
LangString M_WinFspNew ${LANG_ENGLISH} "WinFsp $0 is installed (same or newer than the bundled one): kept."
LangString M_WinFspErr ${LANG_ENGLISH} "WinFsp setup ended with code $0. Volumes cannot be mounted without WinFsp: install it manually (winfsp.dev)."
LangString M_Reboot    ${LANG_ENGLISH} "WinFsp asks for a restart to complete its installation."
LangString M_UnWinFsp  ${LANG_ENGLISH} "WinFsp was not removed (other programs may use it). Remove it in Apps & features if needed."

; ---------------------------------------------------------------- helpers

; Retry/cancel while pandata-hfsgui.exe or pandata-hfsmount.exe from anywhere run (tasklist: no plugin needed).
!macro WaitNotRunning un
Function ${un}WaitNotRunning
  retry:
    nsExec::ExecToStack 'cmd /c tasklist /FI "IMAGENAME eq pandata-hfsgui.exe" /NH | find /I "pandata-hfsgui.exe" >nul || tasklist /FI "IMAGENAME eq pandata-hfsmount.exe" /NH | find /I "pandata-hfsmount.exe" >nul'
    Pop $0
    Pop $1
    ${If} $0 == 0
      MessageBox MB_RETRYCANCEL|MB_ICONEXCLAMATION "$(M_Running)" IDRETRY retry
      Abort
    ${EndIf}
FunctionEnd
!macroend
!insertmacro WaitNotRunning ""
!insertmacro WaitNotRunning "un."

; $0 = installed WinFsp version ("" if none), from winfsp-x64.dll in its InstallDir
Function WinFspInstalledVersion
  StrCpy $0 ""
  SetRegView 32
  ReadRegStr $1 HKLM "SOFTWARE\WinFsp" "InstallDir"
  SetRegView 64
  ${If} $1 != ""
  ${AndIf} ${FileExists} "$1bin\winfsp-x64.dll"
    GetDllVersion "$1bin\winfsp-x64.dll" $2 $3
    IntOp $4 $2 / 0x00010000
    IntOp $5 $2 & 0x0000FFFF
    IntOp $6 $3 / 0x00010000
    StrCpy $0 "$4.$5.$6"
  ${EndIf}
FunctionEnd

Function .onInit
  ${IfNot} ${RunningX64}
    MessageBox MB_ICONSTOP "$(M_64)"
    Abort
  ${EndIf}
  SetRegView 64
  SetShellVarContext all ; per-machine: Start menu / desktop of all users
FunctionEnd

Function un.onInit
  SetRegView 64
  SetShellVarContext all
FunctionEnd

; ---------------------------------------------------------------- sections

Section "!$(S_Main)" SecMain
  SectionIn RO
  Call WaitNotRunning
  SetOutPath "$INSTDIR"
  File /r "${STAGE}\*.*"
  WriteUninstaller "$INSTDIR\uninstall.exe"

  CreateDirectory "$SMPROGRAMS\${PRODUCT}"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}\${PRODUCT}.lnk" "$INSTDIR\pandata-hfsgui.exe"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}\README.lnk" "$INSTDIR\README.txt"
  CreateShortcut "$SMPROGRAMS\${PRODUCT}\Uninstall.lnk" "$INSTDIR\uninstall.exe"

  WriteRegStr HKLM "${REGKEY}" "DisplayName" "${PRODUCT}"
  WriteRegStr HKLM "${REGKEY}" "DisplayVersion" "${VERSION_STR}"
  WriteRegStr HKLM "${REGKEY}" "Publisher" "${PUBLISHER}"
  WriteRegStr HKLM "${REGKEY}" "InstallLocation" "$INSTDIR"
  WriteRegStr HKLM "${REGKEY}" "DisplayIcon" "$INSTDIR\pandata-hfsgui.exe"
  WriteRegStr HKLM "${REGKEY}" "UninstallString" '"$INSTDIR\uninstall.exe"'
  WriteRegStr HKLM "${REGKEY}" "QuietUninstallString" '"$INSTDIR\uninstall.exe" /S'
  WriteRegDWORD HKLM "${REGKEY}" "NoModify" 1
  WriteRegDWORD HKLM "${REGKEY}" "NoRepair" 1
  ${GetSize} "$INSTDIR" "/S=0K" $0 $1 $2
  IntFmt $0 "0x%08X" $0
  WriteRegDWORD HKLM "${REGKEY}" "EstimatedSize" "$0"
SectionEnd

Section "$(S_WinFsp)" SecWinFsp
  Call WinFspInstalledVersion
  ${If} $0 != ""
    ${VersionCompare} "$0" "${WINFSP_VERSION}" $1 ; 0 equal, 1 installed newer, 2 older
    ${If} $1 != 2
      DetailPrint "$(M_WinFspNew)"
      Return
    ${EndIf}
  ${EndIf}
  InitPluginsDir
  File "/oname=$PLUGINSDIR\winfsp.msi" "${WINFSP_MSI}"
  DetailPrint "msiexec /i winfsp.msi"
  ExecWait '"$SYSDIR\msiexec.exe" /i "$PLUGINSDIR\winfsp.msi" /passive /norestart' $0
  ${If} $0 == 3010
    DetailPrint "$(M_Reboot)"
    SetRebootFlag true
  ${ElseIf} $0 != 0
    MessageBox MB_ICONEXCLAMATION "$(M_WinFspErr)"
  ${EndIf}
SectionEnd

Section /o "$(S_Desktop)" SecDesktop
  CreateShortcut "$DESKTOP\${PRODUCT}.lnk" "$INSTDIR\pandata-hfsgui.exe"
SectionEnd


Section "Uninstall"
  Call un.WaitNotRunning
  Delete "$DESKTOP\${PRODUCT}.lnk"
  RMDir /r "$SMPROGRAMS\${PRODUCT}"
  ; only what the installer put there (the logs live in %LOCALAPPDATA%, replay backups too)
  Delete "$INSTDIR\pandata-hfsgui.exe"
  Delete "$INSTDIR\pandata-hfsmount.exe"
  Delete "$INSTDIR\*.dll"
  Delete "$INSTDIR\README.txt"
  RMDir /r "$INSTDIR\platforms"
  RMDir /r "$INSTDIR\styles"
  RMDir /r "$INSTDIR\licenses"
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"
  RMDir "$PROGRAMFILES64\Pandata"
  DeleteRegKey HKLM "${REGKEY}"
  IfSilent +2
  MessageBox MB_ICONINFORMATION "$(M_UnWinFsp)"
SectionEnd
