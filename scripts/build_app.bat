@echo off
rem ==================================================================
rem  build_app.bat - build GPUPixel (from source) and beauty_vcam
rem
rem    step 1: configure + build third_party\gpupixel  -> build\gpupixel\out
rem    step 2: configure + build our app               -> build\app\Release
rem
rem  Note: face detection is OFF on purpose. mars-face-kit publishes no
rem  Windows binary, so FaceReshapeFilter (slim / eye) is out of scope in V1.
rem
rem  Usage: build_app.bat [-clean]    (-clean = reconfigure both trees)
rem  Log  : logs\build_app_full.log
rem ==================================================================
setlocal EnableExtensions
set "ROOT=%~dp0.."
for %%i in ("%ROOT%") do set "ROOT=%%~fi"
pushd "%ROOT%" || goto :fail
set "LOG=%ROOT%\logs\build_app_full.log"
set "CMAKE=C:\Program Files\CMake\bin\cmake.exe"

if not exist "%CMAKE%" (
    echo [ERR] cmake not found at "%CMAKE%"
    echo       install it with: winget install --id Kitware.CMake -e
    goto :fail
)
if not exist "%ROOT%\third_party\gpupixel\CMakeLists.txt" (
    echo [ERR] gpupixel source not found under third_party\gpupixel
    goto :fail
)

echo. > "%LOG%"
echo ==================== build start ====================

echo [1/4] configure gpupixel ...
"%CMAKE%" -S "%ROOT%\third_party\gpupixel" -B "%ROOT%\build\gpupixel" ^
    -G "Visual Studio 17 2022" -A x64 ^
    -DCMAKE_BUILD_TYPE=Release ^
    -DGPUPIXEL_BUILD_DESKTOP_DEMO=OFF ^
    -DGPUPIXEL_ENABLE_FACE_DETECTOR=OFF ^
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] gpupixel configure failed - see %LOG% & goto :fail )

echo [2/4] build gpupixel ...
"%CMAKE%" --build "%ROOT%\build\gpupixel" --config Release --parallel >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] gpupixel build failed - see %LOG% & goto :fail )

echo [3/4] configure beauty_vcam ...
"%CMAKE%" -S "%ROOT%" -B "%ROOT%\build\app" -G "Visual Studio 17 2022" -A x64 >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] app configure failed - see %LOG% & goto :fail )

echo [4/4] build beauty_vcam ...
"%CMAKE%" --build "%ROOT%\build\app" --config Release --parallel >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] app build failed - see %LOG% & goto :fail )

set "EXE=%ROOT%\build\app\Release\beauty_vcam.exe"
if not exist "%EXE%" (
    echo [ERR] beauty_vcam.exe not produced
    goto :fail
)

echo.
echo ==================== build OK ====================
for %%f in ("%EXE%" "%ROOT%\build\app\Release\gpupixel.dll") do (
    echo   %%~nxf  %%~zf bytes
)
echo   output: %ROOT%\build\app\Release
echo   log   : %LOG%
popd
exit /b 0

:fail
echo.
echo [FAILED] see %LOG%
popd
exit /b 1