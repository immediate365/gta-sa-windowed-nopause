@echo off
setlocal
set "VSDIR="
rem Builds windowed-nopause.asi (32-bit, static CRT) for GTA San Andreas 1.0 US.

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
for /f "usebackq delims=" %%i in (`call "%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSDIR=%%i"
if not defined VSDIR (
    echo Visual Studio C++ build tools not found.
    exit /b 1
)

call "%VSDIR%\VC\Auxiliary\Build\vcvarsall.bat" x86 >nul || exit /b 1

pushd "%~dp0"
if not exist build mkdir build
cl /nologo /O2 /MT /EHsc /W3 /LD windowed-nopause.cpp /Fobuild\ /Febuild\windowed-nopause.asi /link user32.lib gdi32.lib
set ERR=%ERRORLEVEL%
if %ERR%==0 copy /y windowed-nopause.ini build\windowed-nopause.ini >nul
popd
exit /b %ERR%
