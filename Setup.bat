@echo off
rem Setup.bat - double-click it: lists what the PrismLab build needs, asks before it installs what is missing, then builds and starts the editor.
rem Arguments go to Tools\Setup.py; Setup.bat --check only looks.
setlocal
cd /d "%~dp0"
call :find_python
if defined PYTHON goto run
echo Python 3.11 or newer is missing; the setup itself needs it.
if "%~1"=="--check" exit /b 1
where winget >nul 2>nul || goto by_hand
if "%~1"=="--yes" goto install
choice /c YN /m "Install Python 3.12 with winget"
if errorlevel 2 goto by_hand
:install
winget install --id Python.Python.3.12 --exact --source winget
call :find_python
if defined PYTHON goto run
:by_hand
echo Install Python from https://www.python.org/downloads/ and start Setup.bat again.
if "%~1"=="" pause
exit /b 1

:run
%PYTHON% -I Tools\Setup.py %*
set "CODE=%errorlevel%"
rem A double-clicked window would close before anyone could read it.
if "%~1"=="" pause
exit /b %CODE%

rem Sets PYTHON to the first Python that is new enough. The two folders are where the installer puts it: this window keeps its old PATH.
:find_python
set "PYTHON="
for %%P in ("py" "python" "%LocalAppData%\Programs\Python\Python312\python.exe" "%ProgramFiles%\Python312\python.exe") do (
    if not defined PYTHON %%P -c "import sys; sys.exit(sys.version_info < (3, 11))" >nul 2>nul && set "PYTHON=%%P"
)
exit /b 0
