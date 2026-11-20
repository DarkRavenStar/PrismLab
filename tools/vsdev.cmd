@echo off
rem tools/vsdev.cmd
rem Loads the MSVC x64 environment (via vswhere) and then runs the command line given as arguments.
rem Usage: tools\vsdev.cmd cmake --preset msvc      (works from a plain cmd/PowerShell/bash shell)
rem        tools\vsdev.cmd                          (no arguments: only checks that cl.exe is reachable)

if defined PRISMLAB_VSDEV goto run

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo vsdev: vswhere.exe not found at "%VSWHERE%" 1>&2
    exit /b 9009
)
set "VSROOT="
rem tools/toolchains.py pins one installation per build folder and hands it over here: never pick another one (a build folder
rem with objects of two MSVC versions fails to link, LNK1236).
if defined PRISMLAB_VSROOT set "VSROOT=%PRISMLAB_VSROOT%"
if not "%VSROOT%"=="" goto found
rem Prefer VS 2022 (17.x, has the Windows SDK here); fall back to the newest install.
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -version [17.0^,18.0^) -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if not "%VSROOT%"=="" goto found
for /f "usebackq tokens=*" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSROOT=%%i"
if "%VSROOT%"=="" (
    echo vsdev: no Visual Studio with the C++ x64 tools found 1>&2
    exit /b 9009
)
:found
set "PRISMLAB_VSDEV=1"
call "%VSROOT%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
if errorlevel 1 exit /b 1

:run
if "%~1"=="" (
    where cl.exe
    exit /b %errorlevel%
)
%*
exit /b %errorlevel%
