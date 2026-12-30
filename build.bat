@echo off
rem Builds dist\DevToolsUpdater.exe with Visual C++.
rem Run from "x64 Native Tools Command Prompt for VS".
setlocal
cd /d "%~dp0"
where cl >nul 2>nul || (echo Open "x64 Native Tools Command Prompt for VS" and run this again. & exit /b 1)
if /i not "%VSCMD_ARG_TGT_ARCH%"=="x64" (echo Use the x64 prompt, not x86 or ARM. & exit /b 1)
if not exist build mkdir build
if not exist dist mkdir dist
rc /nologo /i src /fo build\app.res src\app.rc || exit /b 1
cl /nologo /std:c11 /W4 /O1 /GL /Gy /MT /utf-8 /Fobuild\ /Fedist\DevToolsUpdater.exe src\main.c build\app.res ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:NO /LTCG /OPT:REF /OPT:ICF ^
  shell32.lib ole32.lib uuid.lib user32.lib advapi32.lib || exit /b 1
echo Built dist\DevToolsUpdater.exe
