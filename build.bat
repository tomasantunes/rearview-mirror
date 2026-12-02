@echo off
setlocal
cd /d "%~dp0"

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" goto novs

set "VSDIR="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR goto novs

call "%VSDIR%\VC\Auxiliary\Build\vcvars64.bat" || exit /b 1

if not exist build mkdir build

cl /nologo /std:c++20 /utf-8 /permissive- /EHsc /W4 /O2 /MT ^
  /DUNICODE /D_UNICODE /DNOMINMAX /DWIN32_LEAN_AND_MEAN /DWINVER=0x0A00 /D_WIN32_WINNT=0x0A00 ^
  /Fo"build\\" /Fe"build\RearviewMirror.exe" src\main.cpp src\camera.cpp ^
  /link /SUBSYSTEM:WINDOWS /MANIFEST:EMBED /MANIFESTINPUT:src\app.manifest ^
  user32.lib gdi32.lib shell32.lib ole32.lib mf.lib mfplat.lib mfreadwrite.lib mfuuid.lib
if errorlevel 1 exit /b 1

echo.
echo OK: build\RearviewMirror.exe
exit /b 0

:novs
echo Visual Studio Build Tools com C++ nao encontrado.
exit /b 1
