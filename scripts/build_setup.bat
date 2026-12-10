@echo off
rem ==================================================================
rem  build_setup.bat - build the standard Inno Setup installer wizard
rem ==================================================================
setlocal EnableExtensions
set "ROOT=%~dp0.."
for %%i in ("%ROOT%") do set "ROOT=%%~fi"
pushd "%ROOT%" || goto :fail

set "ISCC="
if exist "%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe" set "ISCC=%LOCALAPPDATA%\Programs\Inno Setup 6\ISCC.exe"
if not defined ISCC if exist "%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe" set "ISCC=%ProgramFiles(x86)%\Inno Setup 6\ISCC.exe"
if not defined ISCC if exist "%ProgramFiles%\Inno Setup 6\ISCC.exe" set "ISCC=%ProgramFiles%\Inno Setup 6\ISCC.exe"
if not defined ISCC (
    for /f "delims=" %%i in ('where iscc.exe 2^>nul') do if not defined ISCC set "ISCC=%%i"
)
if not defined ISCC (
    echo [ERR] Inno Setup 6 ISCC.exe not found.
    goto :fail
)

echo [1/3] assembling clean dist ...
call "%ROOT%\scripts\make_dist.bat" "%ROOT%\dist" >nul
if errorlevel 1 goto :fail

echo [2/3] verifying dist integrity ...
powershell -NoProfile -ExecutionPolicy Bypass -File "%ROOT%\scripts\verify_dist.ps1" -Dist "%ROOT%\dist" >nul
if errorlevel 1 (
    echo [ERR] verify_dist.ps1 failed!
    goto :fail
)

if not exist "%ROOT%\release" md "%ROOT%\release"

echo [3/3] compiling standard Setup.exe with Inno Setup ...
"%ISCC%" "%ROOT%\scripts\installer\qingyan_setup.iss"
if errorlevel 1 goto :fail

echo [OK] standard Setup.exe built in release\
popd
exit /b 0

:fail
echo [FAILED] build_setup.bat
popd
exit /b 1
