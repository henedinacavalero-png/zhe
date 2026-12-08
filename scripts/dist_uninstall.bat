@echo off
rem ==================================================================
rem  uninstall.bat - remove the DirectShow Softcam from the system
rem
rem  Unregisters both bitnesses and removes the autostart entry.
rem  The program files in this folder are left untouched.
rem ==================================================================
setlocal EnableExtensions
set "HERE=%~dp0"
pushd "%HERE%"

net session >nul 2>&1
if errorlevel 1 goto :elevate
goto :main

:elevate
echo [INFO] administrator rights required - opening UAC prompt...
powershell -NoProfile -ExecutionPolicy Bypass -Command "Start-Process -FilePath '%~f0' -Verb RunAs"
exit /b 0

:main
echo ============================================================
echo   Beauty Virtual Camera - uninstall
echo ============================================================

if not exist "%HERE%tools\reg_softcam_x64.exe" goto :missing

echo [1/2] unregistering 64-bit filter ...
"%HERE%tools\reg_softcam_x64.exe" unregister "%HERE%softcam\x64\softcam.dll"

echo [2/2] unregistering 32-bit filter ...
"%HERE%tools\reg_softcam_x86.exe" unregister "%HERE%softcam\x86\softcam.dll"

rem Also clean up per-user (HKCU) zero-admin COM registration if present
reg delete "HKCU\Software\Classes\CLSID\{AEF3B972-5FA5-4647-9571-358EB472BC9E}" /f >nul 2>&1
reg delete "HKCU\Software\Classes\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\DirectShow Softcam" /f >nul 2>&1
reg delete "HKCU\Software\Classes\WOW6432Node\CLSID\{AEF3B972-5FA5-4647-9571-358EB472BC9E}" /f >nul 2>&1
reg delete "HKCU\Software\Classes\WOW6432Node\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\DirectShow Softcam" /f >nul 2>&1
powershell -NoProfile -Command "Remove-Item -LiteralPath 'HKCU:\Software\Classes\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\清颜相机' -Recurse -Force -ErrorAction SilentlyContinue; Remove-Item -LiteralPath 'HKCU:\Software\Classes\WOW6432Node\CLSID\{860BB310-5D01-11d0-BD3B-00A0C911CE86}\Instance\清颜相机' -Recurse -Force -ErrorAction SilentlyContinue" >nul 2>&1

reg delete "HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run" /v BeautyVcam /f >nul 2>&1
if errorlevel 1 (
    echo [--] no autostart entry found.
) else (
    echo [OK] autostart entry removed.
)

echo.
echo [OK] "DirectShow Softcam" is no longer available to camera applications.
echo      Close any app that is still using it before deleting this folder.
echo.
pause
popd
exit /b 0

:missing
echo [ERR] tools\reg_softcam_x64.exe not found next to this script.
echo.
pause
popd
exit /b 1