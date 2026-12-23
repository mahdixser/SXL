SXL 1.27.0 (SX Lang) — Windows (x64)
====================================

Contents
  sxl.exe               the compiler / CLI (evaluator + VM + JIT)
  README-WINDOWS.txt    this file

What is registered (Python-style, per-user, HKCU)
  - Install dir:   %LOCALAPPDATA%\Programs\SXL
  - PATH:          the install dir is appended to the user PATH, so
                   `sxl` runs from ANY console (no cd into the folder)
  - App Paths:     ...\App Paths\sxl.exe  (Start/Run: sxl)
  - Uninstall:     Control Panel -> Apps -> "SXL 1.27.0"
                   (or: uninstall-sxl.exe in the install dir)
  - Discovery:     HKCU\Software\SXL\SXLCore\1.27\InstallPath
                   (the way other tools locate PythonCore)
  - .sx files:     "SX Lang Script" -> sxl.exe run "%1"

Verify after install (open a NEW console so PATH refreshes)
  sxl --version                -> SXL 1.27.0 (SX Lang)
  sxl run examples\hello.sx

Notes
  - `sxl build` (AOT native executables) is a Linux-only feature in
    this release; it reports that clearly on Windows.
  - Code signing: Authenticode-signed (SHA-256). The certificate is
    self-signed (SXL Project) - SmartScreen may still warn until the
    project ships a CA-issued certificate.
  - Silent install/uninstall: SXL-1.27.0-win64-setup.exe /S
