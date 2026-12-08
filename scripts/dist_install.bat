@echo off
rem ==================================================================
rem  install.bat - register the DirectShow Softcam (x64 + x86)
rem
rem  Usage (right-click -> Run as administrator, or double-click):
rem     install.bat                 register camera, ask about autostart
rem     install.bat /S              silent unattended install (no pause, classroom push)
rem     install.bat /autostart      register + start with Windows (minimized)
rem     install.bat /noautostart    register only (unattended)
rem
rem  Safe to run repeatedly. Re-run after moving this folder, because the
rem  registry stores the absolute path of softcam.dll.
rem ==================================================================
setlocal EnableExtensions
set "HERE=%~dp0"
set "SILENT=0"
if /i "%~1"=="/S" set "SILENT=1"
if /i "%~1"=="--silent" set "SILENT=1"
if /i "%~1"=="/noautostart" set "SILENT=1"
if /i "%~2"=="/S" set "SILENT=1"
if /i "%~2"=="--silent" set "SILENT=1"
pushd "%HERE%"

net session >nul 2>&1
if errorlevel 1 goto :elevate
goto :main

:elevate
echo [INFO] administrator rights required - opening UAC prompt...
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -ArgumentList '%~1' -Verb RunAs"
exit /b 0

:main
echo ============================================================
echo   Beauty Virtual Camera - install
echo ============================================================

if not exist "%HERE%beauty_vcam.exe" goto :missing
if not exist "%HERE%softcam\x64\softcam.dll" goto :missing
if not exist "%HERE%softcam\x86\softcam.dll" goto :missing
if not exist "%HERE%tools\reg_softcam_x64.exe" goto :missing
if not exist "%HERE%tools\reg_softcam_x86.exe" goto :missing

echo [1/2] registering 64-bit filter ...
"%HERE%tools\reg_softcam_x64.exe" register "%HERE%softcam\x64\softcam.dll"
if errorlevel 1 goto :regfail

echo [2/2] registering 32-bit filter ...
"%HERE%tools\reg_softcam_x86.exe" register "%HERE%softcam\x86\softcam.dll"
if errorlevel 1 goto :regfail

rem Remove any legacy "DirectShow Softcam" entries (system HKLM + per-user HKCU)
rem so camera apps only list "清颜相机" with no duplicate.
reg delete "HKLM\SOFTWARE\Classes\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\DirectShow Softcam" /f >nul 2>&1
reg delete "HKLM\SOFTWARE\Classes\WOW6432Node\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\DirectShow Softcam" /f >nul 2>&1
reg delete "HKCU\Software\Classes\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\DirectShow Softcam" /f >nul 2>&1
reg delete "HKCU\Software\Classes\WOW6432Node\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\DirectShow Softcam" /f >nul 2>&1

echo.
echo [OK] virtual camera is ready for 32-bit and 64-bit apps (Qingyan Camera).

set "AUTOSTART=ask"
if /i "%~1"=="/autostart" goto :doauto
if /i "%~2"=="/autostart" goto :doauto
if "%SILENT%"=="1" goto :noauto
goto :askauto

:askauto
set "ANSWER="
set /p "ANSWER=Start beauty_vcam automatically at Windows logon? [y/N] "
if /i "%ANSWER%"=="y" goto :doauto
goto :noauto

:doauto
reg add "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run" /v BeautyVcam /t REG_SZ /d "\"%HERE%beauty_vcam.exe\" --minimized" /f >nul
if errorlevel 1 goto :autofail
echo [OK] autostart enabled (runs minimized at logon).
goto :done

:autofail
echo [WARN] could not create the autostart entry.
goto :done

:noauto
echo [--] autostart not enabled.

:done
echo.
echo Next: double-click beauty_vcam.exe, then choose the virtual camera
echo       (Qingyan Camera) in your camera application.
echo.
if "%SILENT%"=="1" (
    popd
    exit /b 0
)
pause
popd
exit /b 0

:regfail
echo [FAIL] registration failed. Try running this file as administrator.
echo        Check that the folder was not moved after a previous install.
goto :end

:missing
echo [ERR] package files are missing - do not move individual files out of this folder.

:end
echo.
if "%SILENT%"=="1" (
    popd
    exit /b 1
)
pause
popd
exit /b 1