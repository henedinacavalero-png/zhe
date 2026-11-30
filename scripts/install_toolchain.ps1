# ------------------------------------------------------------------
# Stage 0 - toolchain installation (must run elevated)
#   - CMake (winget: Kitware.CMake)
#   - Visual Studio 2022 Build Tools + C++ workload + Win11 SDK
# Logs : C:\beauty_vcam_v1\logs\toolchain_install.log
# State: C:\beauty_vcam_v1\logs\toolchain_state.txt
# ------------------------------------------------------------------
$ErrorActionPreference = 'Continue'

$logDir = 'C:\beauty_vcam_v1\logs'
$log    = Join-Path $logDir 'toolchain_install.log'
$state  = Join-Path $logDir 'toolchain_state.txt'

if (-not (Test-Path -LiteralPath $logDir)) {
    New-Item -ItemType Directory -Path $logDir -Force | Out-Null
}

Set-Content -LiteralPath $state -Value 'status=running' -Encoding UTF8

function Log([string]$m) {
    $line = '[{0}] {1}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss'), $m
    Add-Content -LiteralPath $log -Value $line -Encoding UTF8
}

$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

Log '=================================================='
Log ("toolchain install start (elevated={0})" -f $isAdmin)
if (-not $isAdmin) {
    Log 'ERROR: not elevated, install will fail. Re-run as administrator.'
    Set-Content -LiteralPath $state -Value 'status=error_not_elevated' -Encoding UTF8
    exit 3
}

$wingetVer = (& winget --version 2>&1 | Out-String).Trim()
Log ("winget version: {0}" -f $wingetVer)

# ---------- 1. CMake ----------
Log '--- installing Kitware.CMake ---'
& winget install --id Kitware.CMake -e --source winget --silent `
    --accept-package-agreements --accept-source-agreements --disable-interactivity *>> $log
$cmakeCode = $LASTEXITCODE
Log ("Kitware.CMake exit code: {0}" -f $cmakeCode)

# ---------- 2. Visual Studio 2022 Build Tools (C++ + Win11 SDK) ----------
$vsOverride = '--quiet --wait --norestart --nocache ' +
              '--add Microsoft.VisualStudio.Workload.VCTools ' +
              '--add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 ' +
              '--add Microsoft.VisualStudio.Component.Windows11SDK.22621 ' +
              '--includeRecommended'

Log '--- installing Microsoft.VisualStudio.2022.BuildTools (this is the long step) ---'
& winget install --id Microsoft.VisualStudio.2022.BuildTools -e --source winget --silent `
    --accept-package-agreements --accept-source-agreements --disable-interactivity `
    --override $vsOverride *>> $log
$vsCode = $LASTEXITCODE
Log ("BuildTools exit code: {0}" -f $vsCode)

# ---------- 3. Result ----------
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = $null
if (Test-Path -LiteralPath $vswhere) {
    $vsPath = (& $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -latest -property installationPath 2>$null | Out-String).Trim()
}
$cmakeExe = 'C:\Program Files\CMake\bin\cmake.exe'
Log ("verify: cmake exists = {0}" -f (Test-Path -LiteralPath $cmakeExe))
Log ("verify: vs path        = {0}" -f $(if ($vsPath) { $vsPath } else { '<none>' }))

Set-Content -LiteralPath $state -Encoding UTF8 -Value @"
status=done
cmake_exit=$cmakeCode
vs_exit=$vsCode
cmake_present=$(Test-Path -LiteralPath $cmakeExe)
vs_path=$vsPath
"@
Log '=== toolchain install finished ==='
Log 'Next: run C:\beauty_vcam_v1\env\check_env.ps1 again to confirm READY.'
exit 0