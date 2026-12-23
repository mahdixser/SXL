/* ---- SXL Windows installer (v1.27.0) ----
 * Per-user install like Python: %LOCALAPPDATA%\Programs\SXL, no
 * elevation. Registers the install dir on the user PATH (with a
 * WM_SETTINGCHANGE broadcast), App Paths, an Uninstall entry, a
 * PEP-514-style discovery key (Software\SXL\SXLCore\1.27) and the .sx
 * file association. /S runs the whole thing silently. */
Unicode true

!define VER      "1.27.0"
!define VERN     "1.27.0.0"
!define SXLVER   "1.27"

Name "SXL ${VER} (x64)"
OutFile "SXL-${VER}-win64-setup.exe"
RequestExecutionLevel user
InstallDir "$LOCALAPPDATA\Programs\SXL"
InstallDirRegKey HKCU "Software\SXL\SXLCore" "InstallPath"
SetCompressor /SOLID lzma

VIProductVersion "${VERN}"
VIFileVersion "${VERN}"
VIAddVersionKey ProductName "SXL - SX Language"
VIAddVersionKey FileVersion "${VER}"
VIAddVersionKey ProductVersion "${VER}"
VIAddVersionKey CompanyName "SXL Project"
VIAddVersionKey FileDescription "SXL Windows Installer"
VIAddVersionKey LegalCopyright "MIT License"

!include "MUI2.nsh"
!include "StrFunc.nsh"
${Using:StrFunc} StrStr
${Using:StrFunc} StrRep
${Using:StrFunc} UnStrRep

!define MUI_ABORTWARNING
!insertmacro MUI_PAGE_WELCOME
!insertmacro MUI_PAGE_LICENSE "..\LICENSE"
!insertmacro MUI_PAGE_DIRECTORY
!insertmacro MUI_PAGE_INSTFILES
!define MUI_FINISHPAGE_RUN "$INSTDIR\sxl.exe"
!define MUI_FINISHPAGE_RUN_PARAMETERS "--version"
!insertmacro MUI_PAGE_FINISH
!insertmacro MUI_UNPAGE_CONFIRM
!insertmacro MUI_UNPAGE_INSTFILES
!insertmacro MUI_LANGUAGE "English"

Section "SXL compiler"
  SetOutPath "$INSTDIR"
  File "..\dist-win\sxl.exe"
  File "..\packaging\README-WINDOWS.txt"
  WriteUninstaller "$INSTDIR\uninstall-sxl.exe"

  ; --- Uninstall entry (Add/Remove Programs) ---
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "DisplayName"     "SXL ${VER}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "DisplayVersion"  "${VER}"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "Publisher"       "SXL Project"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "InstallLocation" "$INSTDIR"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "DisplayIcon"     "$INSTDIR\sxl.exe"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "UninstallString" "$INSTDIR\uninstall-sxl.exe"
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "EstimatedSize" 1200
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "NoModify"      1
  WriteRegDWORD HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL" "NoRepair"      1

  ; --- App Paths: `sxl` resolves from Start/Run ---
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\App Paths\sxl.exe" "" "$INSTDIR\sxl.exe"
  WriteRegStr HKCU "Software\Microsoft\Windows\CurrentVersion\App Paths\sxl.exe" "Path" "$INSTDIR"

  ; --- PEP-514-style discovery: other tools locate SXL like PythonCore ---
  WriteRegStr HKCU "Software\SXL\SXLCore\${SXLVER}" "" "${SXLVER}"
  WriteRegStr HKCU "Software\SXL\SXLCore\${SXLVER}" "InstallPath"    "$INSTDIR"
  WriteRegStr HKCU "Software\SXL\SXLCore\${SXLVER}" "ExecutablePath" "$INSTDIR\sxl.exe"
  WriteRegStr HKCU "Software\SXL\SXLCore\${SXLVER}" "SysVersion"     "${SXLVER}"
  WriteRegStr HKCU "Software\SXL\SXLCore\${SXLVER}" "Version"        "${VER}"

  ; --- .sx association ---
  WriteRegStr HKCU "Software\Classes\.sx" "" "SXL.Script"
  WriteRegStr HKCU "Software\Classes\SXL.Script" "" "SX Lang Script"
  WriteRegStr HKCU "Software\Classes\SXL.Script\DefaultIcon" "" "$INSTDIR\sxl.exe"
  WriteRegStr HKCU "Software\Classes\SXL.Script\shell\open\command" "" '"$INSTDIR\sxl.exe" run "%1"'

  ; --- user PATH: append the install dir (idempotent) + broadcast ---
  ClearErrors
  ReadRegStr $R0 HKCU "Environment" "Path"
  ${StrStr} $R1 "$R0" "$INSTDIR"
  StrCmp $R1 "" 0 +4        ; already present -> done
    StrCmp $R0 "" 0 +2      ; empty Path -> seed with "dir;"
      StrCpy $R0 "$INSTDIR;"
    StrCpy $R0 "$R0$INSTDIR"
  WriteRegExpandStr HKCU "Environment" "Path" "$R0"
  SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment"
SectionEnd

Section "Uninstall"
  Delete "$INSTDIR\sxl.exe"
  Delete "$INSTDIR\README-WINDOWS.txt"
  Delete "$INSTDIR\uninstall-sxl.exe"
  RMDir "$INSTDIR"
  RMDir "$LOCALAPPDATA\Programs"

  DeleteRegKey HKCU "Software\SXL\SXLCore\${SXLVER}"
  DeleteRegKey /ifempty HKCU "Software\SXL\SXLCore"
  DeleteRegKey /ifempty HKCU "Software\SXL"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\App Paths\sxl.exe"
  DeleteRegKey HKCU "Software\Microsoft\Windows\CurrentVersion\Uninstall\SXL"
  DeleteRegKey HKCU "Software\Classes\SXL.Script\shell\open\command"
  DeleteRegKey HKCU "Software\Classes\SXL.Script\shell\open"
  DeleteRegKey HKCU "Software\Classes\SXL.Script\shell"
  DeleteRegKey HKCU "Software\Classes\SXL.Script\DefaultIcon"
  DeleteRegKey HKCU "Software\Classes\SXL.Script"
  DeleteRegKey /ifempty HKCU "Software\Classes\.sx"

  ; --- user PATH: strip the install dir + broadcast ---
  ReadRegStr $R0 HKCU "Environment" "Path"
  ${UnStrRep} $R1 "$R0" ";$INSTDIR" ""
  ${UnStrRep} $R1 "$R1" "$INSTDIR;" ""
  ${UnStrRep} $R1 "$R1" "$INSTDIR" ""
  WriteRegExpandStr HKCU "Environment" "Path" "$R1"
  SendMessage ${HWND_BROADCAST} ${WM_SETTINGCHANGE} 0 "STR:Environment"
SectionEnd
