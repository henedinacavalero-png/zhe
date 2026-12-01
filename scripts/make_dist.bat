@echo off
rem ==================================================================
rem  make_dist.bat - assemble the portable dist\ folder
rem
rem  Layout produced:
rem    dist\beauty_vcam.exe
rem    dist\gpupixel.dll
rem    dist\softcam.dll            (x64, next to the exe)
rem    dist\vcruntime140.dll  vcruntime140_1.dll  msvcp140.dll
rem    dist\res\...
rem    dist\config.json           (default preset)
rem    dist\softcam\x64\softcam.dll
rem    dist\softcam\x86\softcam.dll
rem    dist\tools\reg_softcam_x64.exe  reg_softcam_x86.exe
rem    dist\install.bat  dist\uninstall.bat  dist\README.txt
rem ==================================================================
setlocal EnableExtensions
set "ROOT=%~dp0.."
for %%i in ("%ROOT%") do set "ROOT=%%~fi"
pushd "%ROOT%" || goto :fail

set "APP=%ROOT%\build\app\Release"
set "SC=%ROOT%\build\softcam"
set "DIST=%ROOT%\dist"
set "CRT=C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Redist\MSVC\14.44.35112\x64\Microsoft.VC143.CRT"

if not exist "%APP%\beauty_vcam.exe" (
    echo [ERR] build first: scripts\build_app.bat
    goto :fail
)

echo [1/4] creating folders ...
for %%d in ("%DIST%" "%DIST%\res" "%DIST%\softcam\x64" "%DIST%\softcam\x86" "%DIST%\tools") do (
    if not exist %%d md %%d
)

echo [2/4] copying program + dependencies ...
copy /y "%APP%\beauty_vcam.exe" "%DIST%\beauty_vcam.exe" >nul || goto :failcopy
copy /y "%APP%\gpupixel.dll"    "%DIST%\gpupixel.dll"    >nul || goto :failcopy
rem The copy next to the exe must be the same build as the registered filter,
rem otherwise the package ships two different softcam.dll binaries.
copy /y "%SC%\bin\x64\softcam.dll" "%DIST%\softcam.dll" >nul || goto :failcopy
rem ONNX Runtime DLL + the two face models are REQUIRED (delay-loaded, so a
rem missing file only shows up as "no face tracking" at run time, never as a
rem load error - easy to ship broken).
copy /y "%APP%\onnxruntime.dll" "%DIST%\onnxruntime.dll" >nul || goto :failcopy
if not exist "%DIST%\models" md "%DIST%\models"
rem Copy the two models by name, never by wildcard: a stale *.hf.bak of the
rem broken HF weight (4.9 MB) used to get swept in and shipped.
copy /y "%APP%\models\face_detection_yunet_2023mar.onnx" "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\face_landmark_468.onnx"           "%DIST%\models\" >nul || goto :failcopy
xcopy /y /q "%APP%\res\*" "%DIST%\res\" >nul || goto :failcopy

echo [3/4] copying both softcam architectures + registrar ...
call :copy_bin "%SC%\bin\x64\softcam.dll"    "%DIST%\softcam\x64\softcam.dll"
call :copy_bin "%SC%\bin\Win32\softcam.dll"  "%DIST%\softcam\x86\softcam.dll"
call :copy_bin "%SC%\tools\x64\reg_softcam.exe"   "%DIST%\tools\reg_softcam_x64.exe"
call :copy_bin "%SC%\tools\Win32\reg_softcam.exe" "%DIST%\tools\reg_softcam_x86.exe"
rem helper that opens the camera driver's own property sheet (used by the UI)
if exist "%ROOT%\tools\bin\show_cam_props.exe" copy /y "%ROOT%\tools\bin\show_cam_props.exe" "%DIST%\tools\show_cam_props.exe" >nul

echo [4/4] copying MSVC runtime ...
rem onnxruntime.dll imports MSVCP140_1.dll - verified with dumpbin. Shipping it
rem app-local keeps the package working on machines that never installed the
rem VC++ redistributable (and overrides an older System32 copy).
if exist "%CRT%" (
    copy /y "%CRT%\vcruntime140.dll"   "%DIST%\" >nul
    copy /y "%CRT%\vcruntime140_1.dll" "%DIST%\" >nul
    copy /y "%CRT%\msvcp140.dll"       "%DIST%\" >nul
    copy /y "%CRT%\msvcp140_1.dll"     "%DIST%\" >nul
) else (
    echo [WARN] VC redist not found, copying from System32 as fallback
    copy /y "%SystemRoot%\System32\vcruntime140.dll"   "%DIST%\" >nul
    copy /y "%SystemRoot%\System32\vcruntime140_1.dll" "%DIST%\" >nul
    copy /y "%SystemRoot%\System32\msvcp140.dll"       "%DIST%\" >nul
    copy /y "%SystemRoot%\System32\msvcp140_1.dll"     "%DIST%\" >nul
)

rem Default config: first camera, 4:3, mild beauty + sharpen, push on, window
rem visible. Written on every run so the package is deterministic (a stale
rem config from an older build would otherwise ship without "sharpen"/"preset").
> "%DIST%\config.json" echo {
>> "%DIST%\config.json" echo   "device": "",
>> "%DIST%\config.json" echo   "width": 1920,
>> "%DIST%\config.json" echo   "height": 1080,
>> "%DIST%\config.json" echo   "fps": 30,
>> "%DIST%\config.json" echo   "smooth": 0.00,
>> "%DIST%\config.json" echo   "white": 0.00,
>> "%DIST%\config.json" echo   "brightness": 0.00,
>> "%DIST%\config.json" echo   "sharpen": 0.00,
>> "%DIST%\config.json" echo   "mirror": false,
>> "%DIST%\config.json" echo   "preset": "original",
>> "%DIST%\config.json" echo   "push": true,
>> "%DIST%\config.json" echo   "minimized": false
>> "%DIST%\config.json" echo }

copy /y "%ROOT%\scripts\dist_install.bat"   "%DIST%\install.bat"   >nul || goto :failcopy
copy /y "%ROOT%\scripts\dist_uninstall.bat" "%DIST%\uninstall.bat" >nul || goto :failcopy
copy /y "%ROOT%\scripts\dist_readme.txt"    "%DIST%\README.txt"    >nul || goto :failcopy

echo.
echo ================== dist ready ==================
dir /b "%DIST%"
echo.
echo verify with:  scripts\verify_dist.ps1
popd
exit /b 0

:failcopy
echo [ERR] a file was missing while copying - build the app and softcam first.
goto :fail

:copy_bin
rem copy "%~1" -> "%~2"; missing source is fatal, a locked destination is not
if not exist "%~1" (
    echo [ERR] missing source: %~1
    goto :failcopy
)
copy /y "%~1" "%~2" >nul 2>&1
if errorlevel 1 (
    echo [WARN] %~nx2 is locked by another process, keeping the existing copy
)
exit /b 0

:fail
echo.
echo [FAILED]
popd
exit /b 1