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
if not "%~1"=="" set "DIST=%~f1"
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
copy /y "%APP%\DirectML.dll" "%DIST%\DirectML.dll" >nul || goto :failcopy
copy /y "%APP%\onnxruntime_providers_shared.dll" "%DIST%\onnxruntime_providers_shared.dll" >nul || goto :failcopy
if not exist "%DIST%\models" md "%DIST%\models"
rem Copy the two models by name, never by wildcard: a stale *.hf.bak of the
rem broken HF weight (4.9 MB) used to get swept in and shipped.
copy /y "%APP%\models\face_detection_yunet_2023mar.onnx"     "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\face_landmark_468.onnx"               "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\selfie_segmentation_landscape.onnx"   "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\rvm_mobilenetv3_fp32.onnx"            "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\rvm_resnet50_fp16.onnx"               "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\palm_detection_mediapipe_2023feb.onnx" "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\handpose_estimation_mediapipe_2023feb.onnx" "%DIST%\models\" >nul || goto :failcopy
copy /y "%APP%\models\palm_detection_NOTICE.txt"             "%DIST%\models\" >nul || goto :failcopy
for %%F in (skin_retouch_160.onnx ModelScope-NOTICE.txt Apache-2.0.txt) do (
    copy /y "%APP%\models\%%F" "%DIST%\models\" >nul || goto :failcopy
)
xcopy /y /q "%APP%\res\*" "%DIST%\res\" >nul || goto :failcopy
if exist "%ROOT%\backgrounds" (
    if not exist "%DIST%\backgrounds" md "%DIST%\backgrounds"
    xcopy /y /q "%ROOT%\backgrounds\*.png" "%DIST%\backgrounds\" >nul 2>&1
    xcopy /y /q "%ROOT%\backgrounds\*.jpg" "%DIST%\backgrounds\" >nul 2>&1
)
if exist "%ROOT%\stickers" (
    if not exist "%DIST%\stickers" md "%DIST%\stickers"
    xcopy /y /q "%ROOT%\stickers\*.png" "%DIST%\stickers\" >nul 2>&1
    xcopy /y /q "%ROOT%\stickers\*.jpg" "%DIST%\stickers\" >nul 2>&1
)

echo [3/4] copying both softcam architectures + registrar ...
call :copy_bin "%SC%\bin\x64\softcam.dll"    "%DIST%\softcam\x64\softcam.dll" || goto :fail
call :copy_bin "%SC%\bin\Win32\softcam.dll"  "%DIST%\softcam\x86\softcam.dll" || goto :fail
call :copy_bin "%SC%\tools\x64\reg_softcam.exe"   "%DIST%\tools\reg_softcam_x64.exe" || goto :fail
call :copy_bin "%SC%\tools\Win32\reg_softcam.exe" "%DIST%\tools\reg_softcam_x86.exe" || goto :fail
rem helper that opens the camera driver's own property sheet (used by the UI).
rem Prefer the freshly built static-CRT binary from build\app\Release.
if exist "%APP%\show_cam_props.exe" (
    call :copy_bin "%APP%\show_cam_props.exe" "%DIST%\tools\show_cam_props.exe" || goto :fail
) else if exist "%ROOT%\tools\bin\show_cam_props.exe" (
    call :copy_bin "%ROOT%\tools\bin\show_cam_props.exe" "%DIST%\tools\show_cam_props.exe" || goto :fail
) else (
    echo [ERR] show_cam_props.exe missing - run scripts\build_app.bat first.
    goto :fail
)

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

rem Default config: first camera, 1080p30, clean original defaults + all colour
rem keys, push on, window visible. Written on every run so the package is
rem deterministic and strictly valid JSON (no trailing comma).
> "%DIST%\config.json" echo {
>> "%DIST%\config.json" echo   "device": "",
>> "%DIST%\config.json" echo   "width": 1920,
>> "%DIST%\config.json" echo   "height": 1080,
>> "%DIST%\config.json" echo   "fps": 30,
>> "%DIST%\config.json" echo   "smooth": 0.00,
>> "%DIST%\config.json" echo   "white": 0.00,
>> "%DIST%\config.json" echo   "brightness": 0.00,
>> "%DIST%\config.json" echo   "sharpen": 0.00,
>> "%DIST%\config.json" echo   "ruddy": 0.00,
>> "%DIST%\config.json" echo   "shadow_lift": 0.00,
>> "%DIST%\config.json" echo   "highlight_roll": 0.00,
>> "%DIST%\config.json" echo   "face_light": 0.00,
>> "%DIST%\config.json" echo   "soft_glow": 0.00,
>> "%DIST%\config.json" echo   "contrast": 0.00,
>> "%DIST%\config.json" echo   "vibrance": 0.00,
>> "%DIST%\config.json" echo   "warmth": 0.00,
>> "%DIST%\config.json" echo   "tint": 0.00,
>> "%DIST%\config.json" echo   "tone_style": 0,
>> "%DIST%\config.json" echo   "tone_strength": 0.00,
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
rem copy "%~1" -> "%~2"; fail loudly if the destination is locked so a stale
rem (e.g. old /MD) DLL can never silently survive inside dist\.
if not exist "%~1" (
    echo [ERR] missing source: %~1
    goto :failcopy
)
copy /y "%~1" "%~2" >nul 2>&1
if errorlevel 1 (
    echo [ERR] cannot overwrite locked file: %~2
    echo       close browsers / video apps holding softcam.dll and re-run make_dist.bat
    exit /b 1
)
exit /b 0

:fail
echo.
echo [FAILED]
popd
exit /b 1