@echo off
rem ==================================================================
rem  register_cam.bat - register DirectShow Softcam for BOTH bitnesses
rem
rem  Registers:
rem    build\softcam\bin\x64\softcam.dll   (64-bit camera applications)
rem    build\softcam\bin\Win32\softcam.dll (32-bit camera applications)
rem
rem  Uses tools\reg_softcam.exe, which calls the very same DLL exports
rem  (DllRegisterServer) as the official softcam_installer.exe, but
rem  without the modal MessageBox so it can run unattended.
rem
rem  Needs administrator rights: the script re-launches itself via UAC.
rem  Usage:  register_cam.bat [-y]     (-y = no pause at the end)
rem  Log  :  logs\softcam_register.log
rem ==================================================================
setlocal EnableExtensions
set "ROOT=%~dp0.."
set "STAGE=%ROOT%\build\softcam"
set "LOG=%ROOT%\logs\softcam_register.log"
set "FINAL=1"

net session >nul 2>&1
if errorlevel 1 goto :elevate
goto :main

:elevate
echo [INFO] administrator privileges are required - opening UAC prompt...
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -ArgumentList '%~1' -Verb RunAs"
exit /b 0

:main
echo ============================================================
echo   Register DirectShow Softcam  (x64 + x86)
echo ============================================================
>> "%LOG%" echo.
>> "%LOG%" echo ==== register %DATE% %TIME% ====

if not exist "%STAGE%\bin\x64\softcam.dll"     goto :missing
if not exist "%STAGE%\bin\Win32\softcam.dll"   goto :missing
if not exist "%STAGE%\tools\x64\reg_softcam.exe"   goto :missing
if not exist "%STAGE%\tools\Win32\reg_softcam.exe" goto :missing

set "RC64=99"
set "RC32=99"

echo [1/2] 64-bit DLL : %STAGE%\bin\x64\softcam.dll
"%STAGE%\tools\x64\reg_softcam.exe" register "%STAGE%\bin\x64\softcam.dll" >> "%LOG%" 2>&1
set "RC64=%errorlevel%"
echo        exit code = %RC64%

echo [2/2] 32-bit DLL : %STAGE%\bin\Win32\softcam.dll
"%STAGE%\tools\Win32\reg_softcam.exe" register "%STAGE%\bin\Win32\softcam.dll" >> "%LOG%" 2>&1
set "RC32=%errorlevel%"
echo        exit code = %RC32%

echo.
echo result: x64=%RC64%  x86=%RC32%
>> "%LOG%" echo result: x64=%RC64% x86=%RC32%

if not "%RC64%"=="0" goto :failed
if not "%RC32%"=="0" goto :failed

set "FINAL=0"
echo [PASS] DirectShow Softcam registered for both 32-bit and 64-bit clients.
echo [NEXT] run  scripts\verify_softcam.ps1  to confirm the device list.
goto :done

:failed
echo [FAIL] registration failed. See %LOG%
echo        Typical causes: not elevated, or the DLL is blocked by policy.
goto :done

:missing
echo [ERR] build artifacts not found under %STAGE%
echo       Run scripts\build_softcam.bat first.
goto :done

:done
echo.
if /i "%~1"=="-y" exit /b %FINAL%
pause
exit /b %FINAL%