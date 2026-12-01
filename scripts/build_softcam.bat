@echo off
rem ==================================================================
rem  build_softcam.bat - build DirectShow Softcam (x64 + Win32) and stage
rem                      the artifacts into build\softcam\ for the project.
rem
rem  Produces:
rem    build\softcam\bin\x64\softcam.dll
rem    build\softcam\bin\Win32\softcam.dll
rem    build\softcam\lib\x64|Win32\softcam.lib
rem    build\softcam\include\softcam\softcam.h
rem    build\softcam\tools\x64\softcam_installer.exe, sender.exe, enum_cam.exe
rem    build\softcam\tools\Win32\softcam_installer.exe, enum_cam.exe
rem
rem  Usage:  build_softcam.bat
rem ==================================================================
setlocal EnableExtensions
set "ROOT=%~dp0.."
pushd "%ROOT%" || goto :fail

set "SC=%ROOT%\third_party\softcam"
set "STAGE=%ROOT%\build\softcam"
set "LOG=%ROOT%\logs\build_softcam.log"

if not exist "%SC%\softcam.sln" (
    echo [ERR] softcam source not found: %SC%
    echo       run: git clone --depth 1 https://github.com/tshino/softcam "%SC%"
    goto :fail
)

rem ---------- locate Visual Studio / MSBuild ----------
set "VSWHERE=%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe"
if not exist "%VSWHERE%" (
    echo [ERR] vswhere.exe not found. Install Visual Studio Build Tools with the C++ workload.
    goto :fail
)
set "VSPATH="
for /f "usebackq delims=" %%i in (`"%VSWHERE%" -latest -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath`) do set "VSPATH=%%i"
if not defined VSPATH (
    echo [ERR] no Visual Studio installation with C++ tools found.
    goto :fail
)
set "MSB=%VSPATH%\MSBuild\Current\Bin\MSBuild.exe"
echo [INFO] VS      : %VSPATH%
echo [INFO] MSBuild : %MSB%
echo [INFO] log     : %LOG%
echo. > "%LOG%"

rem ---------- 0) force the static CRT for the filter ----------
rem softcam.dll gets loaded by *other* applications (teaching client, Zoom,
rem browsers). Those processes resolve its dependencies from their own folder
rem and System32/SysWOW64 - never from our package - so an app-local msvcp140
rem does not help them. Linking /MT makes the filter depend on nothing but
rem Windows itself, which is what a clean classroom machine needs.
rem Directory.Build.targets is imported after the .vcxproj, so it wins.
echo [0/9] pinning softcam to the static CRT...
> "%SC%\Directory.Build.targets" echo ^<Project^>
>> "%SC%\Directory.Build.targets" echo   ^<ItemDefinitionGroup^>^<ClCompile^>^<RuntimeLibrary^>MultiThreaded^</RuntimeLibrary^>^</ClCompile^>^</ItemDefinitionGroup^>
>> "%SC%\Directory.Build.targets" echo   ^<ItemDefinitionGroup Condition="'$(MSBuildProjectName)' == 'softcam'"^>^<Link^>^<AdditionalDependencies^>winmm.lib;kernel32.lib;user32.lib;gdi32.lib;winspool.lib;comdlg32.lib;advapi32.lib;shell32.lib;ole32.lib;oleaut32.lib;uuid.lib;odbc32.lib;odbccp32.lib^</AdditionalDependencies^>^</Link^>^</ItemDefinitionGroup^>
>> "%SC%\Directory.Build.targets" echo ^</Project^>

rem ---------- 1) softcam.dll  x64 + Win32 (full rebuild: stale /MD objects
rem             from an older build would otherwise survive and re-add
rem             vcruntime140.dll to the import table) ----------
for %%p in (x64 Win32) do (
    echo [1/9] rebuilding softcam %%p ...
    "%MSB%" "%SC%\src\baseclasses\BaseClasses.vcxproj" /t:Rebuild /p:Configuration=Release /p:Platform=%%p /m /nologo /v:minimal >> "%LOG%" 2>&1
    if errorlevel 1 ( echo [ERR] baseclasses %%p failed - see %LOG% & goto :fail )
    "%MSB%" "%SC%\src\softcamcore\softcamcore.vcxproj" /t:Rebuild /p:Configuration=Release /p:Platform=%%p /m /nologo /v:minimal >> "%LOG%" 2>&1
    if errorlevel 1 ( echo [ERR] softcamcore %%p failed - see %LOG% & goto :fail )
    "%MSB%" "%SC%\src\softcam\softcam.vcxproj" /t:Rebuild /p:Configuration=Release /p:Platform=%%p /m /nologo /v:minimal >> "%LOG%" 2>&1
    if errorlevel 1 ( echo [ERR] softcam %%p failed - see %LOG% & goto :fail )
)

rem ---------- 3) softcam_installer  x64 + Win32 ----------
echo [3/6] building softcam_installer.exe (x64 + Win32)...
"%MSB%" "%SC%\examples\softcam_installer\softcam_installer.sln" /t:softcam_installer /p:Configuration=Release /p:Platform=x64 /m /nologo /v:minimal >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] installer x64 build failed - see %LOG% & goto :fail )
"%MSB%" "%SC%\examples\softcam_installer\softcam_installer.sln" /t:softcam_installer /p:Configuration=Release /p:Platform=Win32 /m /nologo /v:minimal >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] installer Win32 build failed - see %LOG% & goto :fail )

rem ---------- 4) sender.exe x64 ----------
echo [4/6] building sender.exe (x64)...
"%MSB%" "%SC%\examples\sender\sender.sln" /t:sender /p:Configuration=Release /p:Platform=x64 /m /nologo /v:minimal >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] sender build failed - see %LOG% & goto :fail )

rem ---------- 5) stage dll / lib / header ----------
echo [5/6] staging dll, lib and header...
if not exist "%STAGE%\bin\x64"   md "%STAGE%\bin\x64"
if not exist "%STAGE%\bin\Win32" md "%STAGE%\bin\Win32"
if not exist "%STAGE%\lib\x64"   md "%STAGE%\lib\x64"
if not exist "%STAGE%\lib\Win32" md "%STAGE%\lib\Win32"
if not exist "%STAGE%\include\softcam" md "%STAGE%\include\softcam"
if not exist "%STAGE%\tools\x64"   md "%STAGE%\tools\x64"
if not exist "%STAGE%\tools\Win32" md "%STAGE%\tools\Win32"
if not exist "%STAGE%\obj\x64"   md "%STAGE%\obj\x64"
if not exist "%STAGE%\obj\Win32" md "%STAGE%\obj\Win32"

rem Copy from the project output rather than dist\bin: the vcxproj post-build step
rem that fills dist\bin uses $(SolutionDir), which is undefined when a .vcxproj
rem is built directly - dist\bin then silently keeps an older build, and an old
rem /MD binary re-introduces the vcruntime140.dll dependency we just removed.
copy /y "%SC%\src\softcam\x64\Release\softcam.dll"   "%STAGE%\bin\x64\softcam.dll"   >nul || goto :fail_copy
copy /y "%SC%\src\softcam\Win32\Release\softcam.dll" "%STAGE%\bin\Win32\softcam.dll" >nul || goto :fail_copy
copy /y "%SC%\src\softcam\x64\Release\softcam.lib"   "%STAGE%\lib\x64\softcam.lib"   >nul || goto :fail_copy
copy /y "%SC%\src\softcam\Win32\Release\softcam.lib" "%STAGE%\lib\Win32\softcam.lib" >nul || goto :fail_copy
copy /y "%SC%\dist\include\softcam\softcam.h" "%STAGE%\include\softcam\softcam.h"  >nul || goto :fail_copy
copy /y "%SC%\examples\softcam_installer\x64\Release\softcam_installer.exe"   "%STAGE%\tools\x64\softcam_installer.exe"   >nul || goto :fail_copy
copy /y "%SC%\examples\softcam_installer\Win32\Release\softcam_installer.exe" "%STAGE%\tools\Win32\softcam_installer.exe" >nul || goto :fail_copy
copy /y "%SC%\examples\sender\x64\Release\sender.exe"                         "%STAGE%\tools\x64\sender.exe"              >nul || goto :fail_copy

rem sender.exe links against softcam.dll at load time, keep them together
copy /y "%STAGE%\bin\x64\softcam.dll"   "%STAGE%\tools\x64\softcam.dll"   >nul || goto :fail_copy
copy /y "%STAGE%\bin\Win32\softcam.dll" "%STAGE%\tools\Win32\softcam.dll" >nul || goto :fail_copy

rem ---------- 6) build helper tools (enum_cam + reg_softcam) ----------
echo [6/6] building helper tools (x64 + Win32)...
set "VCV=%VSPATH%\VC\Auxiliary\Build"
if exist "%VCV%\vcvars64.bat" goto :have_vcv
echo [ERR] vcvars64.bat not found under: "%VCV%"
goto :fail
:have_vcv
call "%VCV%\vcvars64.bat" >nul
cl /nologo /utf-8 /EHsc /O2 /MT "%ROOT%\src\tools\enum_cam.cpp" /Fe:"%STAGE%\tools\x64\enum_cam.exe" /Fo:"%STAGE%\obj\x64\enum_cam.obj" /link ole32.lib oleaut32.lib strmiids.lib >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] enum_cam x64 build failed - see %LOG% & goto :fail )
cl /nologo /utf-8 /EHsc /O2 /MT "%ROOT%\src\tools\reg_softcam.cpp" /Fe:"%STAGE%\tools\x64\reg_softcam.exe" /Fo:"%STAGE%\obj\x64\reg_softcam.obj" /link ole32.lib oleaut32.lib >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] reg_softcam x64 build failed - see %LOG% & goto :fail )

call "%VCV%\vcvars32.bat" >nul
cl /nologo /utf-8 /EHsc /O2 /MT "%ROOT%\src\tools\enum_cam.cpp" /Fe:"%STAGE%\tools\Win32\enum_cam.exe" /Fo:"%STAGE%\obj\Win32\enum_cam.obj" /link ole32.lib oleaut32.lib strmiids.lib >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] enum_cam x86 build failed - see %LOG% & goto :fail )
cl /nologo /utf-8 /EHsc /O2 /MT "%ROOT%\src\tools\reg_softcam.cpp" /Fe:"%STAGE%\tools\Win32\reg_softcam.exe" /Fo:"%STAGE%\obj\Win32\reg_softcam.obj" /link ole32.lib oleaut32.lib >> "%LOG%" 2>&1
if errorlevel 1 ( echo [ERR] reg_softcam x86 build failed - see %LOG% & goto :fail )


echo.
echo ================= build result =================
call :verify
popd
exit /b 0

:fail_copy
echo [ERR] staging copy failed - a build output is missing.
goto :fail

:verify
set "FAILED=0"
for %%f in (
    "%STAGE%\bin\x64\softcam.dll"
    "%STAGE%\bin\Win32\softcam.dll"
    "%STAGE%\tools\x64\softcam_installer.exe"
    "%STAGE%\tools\Win32\softcam_installer.exe"
    "%STAGE%\tools\x64\sender.exe"
    "%STAGE%\tools\x64\enum_cam.exe"
    "%STAGE%\tools\Win32\enum_cam.exe"
    "%STAGE%\tools\x64\reg_softcam.exe"
    "%STAGE%\tools\Win32\reg_softcam.exe"
) do (
    if exist %%f (
        for %%s in (%%f) do echo   [ OK ] %%~nxf  %%~zs bytes  -  %%~pf
    ) else (
        echo   [MISS] %%f
        set "FAILED=1"
    )
)
exit /b 0

:fail
echo.
echo [FAILED] see log: %LOG%
popd
exit /b 1