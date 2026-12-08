@echo off
rem ==================================================================
rem  build_sfx.bat - build the true double-click-to-run single-file
rem                  launcher executable for QingyanCamera
rem ==================================================================
setlocal EnableExtensions
set "ROOT=%~dp0.."
for %%i in ("%ROOT%") do set "ROOT=%%~fi"
pushd "%ROOT%" || goto :fail

set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
set "VSPATH="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH (
    echo [ERR] Visual Studio C++ build tools not found
    goto :fail
)
call "%VSPATH%\VC\Auxiliary\Build\vcvars64.bat" >nul

set "OBJ=%ROOT%\build\sfx"
if not exist "%OBJ%" md "%OBJ%"

echo [1/4] compiling sfx_launcher.rc ...
rc /nologo /fo "%OBJ%\sfx_launcher.res" "%ROOT%\src\tools\sfx_launcher.rc"
if errorlevel 1 goto :fail

echo [2/4] compiling sfx_launcher.exe (/MT, /SUBSYSTEM:WINDOWS) ...
cl /nologo /utf-8 /std:c++17 /EHsc /O2 /MT "%ROOT%\src\tools\sfx_launcher.cpp" "%OBJ%\sfx_launcher.res" /Fe:"%OBJ%\sfx_launcher.exe" /Fo:"%OBJ%\sfx_launcher.obj" /link /SUBSYSTEM:WINDOWS user32.lib gdi32.lib comctl32.lib shell32.lib ole32.lib uuid.lib cabinet.lib
if errorlevel 1 goto :fail

echo [3/4] compiling sfx_packer.exe ...
cl /nologo /utf-8 /std:c++17 /EHsc /O2 /MT "%ROOT%\src\tools\sfx_packer.cpp" /Fe:"%OBJ%\sfx_packer.exe" /Fo:"%OBJ%\sfx_packer.obj" /link cabinet.lib
if errorlevel 1 goto :fail

echo [4/4] assembling clean dist and packing single-file exe ...
set "DIST=%OBJ%\dist_stage"
if exist "%DIST%" rd /s /q "%DIST%"
call "%ROOT%\scripts\make_dist.bat" "%DIST%" >nul
if errorlevel 1 goto :fail

if not exist "%ROOT%\release" md "%ROOT%\release"
set "OUT_EXE=%~1"
if "%OUT_EXE%"=="" set "OUT_EXE=%ROOT%\release\QingyanCamera_v5.5.0_Win64.exe"
"%OBJ%\sfx_packer.exe" "%OBJ%\sfx_launcher.exe" "%DIST%" "%OUT_EXE%"
if errorlevel 1 goto :fail

echo [OK] built single-file launcher: %OUT_EXE%
popd
exit /b 0

:fail
echo [FAILED] build_sfx.bat
popd
exit /b 1
