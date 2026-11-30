<#
    Stage 0 environment pre-check: local offline beauty virtual camera (V1)
    ------------------------------------------------------------------
    Detects: git / CMake / Visual Studio C++ toolchain / MSBuild / Windows SDK
    Extra info: OS, arch, admin rights, GPU, free disk, existing target root

    Report is written to env_report.txt (UTF-8) next to this script.
    Console output is ASCII only, to stay readable on a GBK code page.

    Exit codes:
      0 = all required checks passed
      2 = at least one required item is missing

    Examples:
      powershell -NoProfile -ExecutionPolicy Bypass -File .\check_env.ps1
      powershell -NoProfile -ExecutionPolicy Bypass -File .\check_env.ps1 -Init
#>
[CmdletBinding()]
param(
    [string]$Root = 'C:\beauty_vcam_v1',
    [switch]$Init
)

$ErrorActionPreference = 'SilentlyContinue'
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

$script:Results = New-Object System.Collections.ArrayList
$script:Info    = New-Object System.Collections.ArrayList

function Add-Result {
    param([string]$Name, [bool]$Ok, [string]$Detail, [string]$Fix)
    $null = $script:Results.Add([pscustomobject]@{
        Name   = $Name
        Ok     = $Ok
        Detail = $Detail
        Fix    = $Fix
    })
}

function Add-Info {
    param([string]$Name, [string]$Detail)
    $null = $script:Info.Add([pscustomobject]@{ Name = $Name; Detail = $Detail })
}

function Find-Exe {
    param([string]$Name, [string[]]$Candidates)
    $cmd = Get-Command $Name -ErrorAction SilentlyContinue
    if ($cmd -and $cmd.Source) { return $cmd.Source }
    foreach ($c in $Candidates) {
        if ($c -and (Test-Path -LiteralPath $c)) { return $c }
    }
    return $null
}

function First-Line {
    param([string]$Text)
    if (-not $Text) { return '' }
    return ($Text -split "`r?`n" | Where-Object { $_.Trim() } | Select-Object -First 1).Trim()
}

Write-Host ''
Write-Host '============================================================'
Write-Host ' Stage 0 - environment pre-check (beauty_vcam_v1)'
Write-Host '============================================================'
Write-Host ''

# ------------------------------------------------------------------
# 0. Optional directory initialisation
# ------------------------------------------------------------------
if ($Init) {
    Write-Host "[INIT] creating project tree under $Root ..."
    $dirs = @(
        $Root,
        (Join-Path $Root 'src'),
        (Join-Path $Root 'src\capture'),
        (Join-Path $Root 'src\beauty'),
        (Join-Path $Root 'src\sender'),
        (Join-Path $Root 'src\ui'),
        (Join-Path $Root 'third_party'),
        (Join-Path $Root 'build'),
        (Join-Path $Root 'dist'),
        (Join-Path $Root 'env'),
        (Join-Path $Root 'logs'),
        (Join-Path $Root 'scripts'),
        (Join-Path $Root 'tools')
    )
    foreach ($d in $dirs) {
        if (-not (Test-Path -LiteralPath $d)) {
            $null = New-Item -ItemType Directory -Path $d -Force
        }
    }
    $okTree = $true
    foreach ($d in $dirs) { if (-not (Test-Path -LiteralPath $d)) { $okTree = $false } }
    Add-Result -Name 'Project tree' -Ok $okTree -Detail $Root -Fix 'Run this script from an account that can write to the target drive, or pass -Root <other pure-English path>.'
    Write-Host ("[INIT] " + $(if ($okTree) { 'OK' } else { 'FAILED' }))
}

# ------------------------------------------------------------------
# 1. System information (informational only)
# ------------------------------------------------------------------
$os = Get-CimInstance Win32_OperatingSystem
Add-Info 'OS' ("{0} (build {1}) {2}" -f $os.Caption, $os.BuildNumber, $os.OSArchitecture)
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
Add-Info 'Elevated shell' $(if ($isAdmin) { 'yes' } else { 'no (UAC prompt will be needed for camera registration)' })

$gpus = (Get-CimInstance Win32_VideoController | ForEach-Object { $_.Name }) -join '; '
Add-Info 'GPU' $gpus

$drive = Get-PSDrive -Name ($Root.Substring(0, 1)) -ErrorAction SilentlyContinue
if ($drive) {
    Add-Info 'Free space on target drive' ("{0:N1} GB" -f ($drive.Free / 1GB))
}

$cameras = (Get-PnpDevice -Class Camera -ErrorAction SilentlyContinue | Where-Object { $_.Status -eq 'OK' } | ForEach-Object { $_.FriendlyName }) -join '; '
Add-Info 'Physical camera(s)' $(if ($cameras) { $cameras } else { 'none detected (needed for stage 2/3 self test)' })

# ------------------------------------------------------------------
# 2. Required tool: git
# ------------------------------------------------------------------
$git = Find-Exe -Name 'git' -Candidates @("$env:ProgramFiles\Git\cmd\git.exe")
if ($git) {
    $v = First-Line (& $git --version 2>&1)
    Add-Result -Name 'git' -Ok $true -Detail "$v  ($git)" -Fix ''
} else {
    Add-Result -Name 'git' -Ok $false -Detail 'not found' -Fix 'winget install --id Git.Git -e --source winget'
}

# ------------------------------------------------------------------
# 3. Required tool: CMake (3.16+ needed by GPUPixel)
# ------------------------------------------------------------------
$cmake = Find-Exe -Name 'cmake' -Candidates @(
    "$env:ProgramFiles\CMake\bin\cmake.exe",
    "${env:ProgramFiles(x86)}\CMake\bin\cmake.exe"
)
if ($cmake) {
    $raw = (& $cmake --version 2>&1 | Out-String)
    $verText = ''
    $m = [regex]::Match($raw, '(\d+\.\d+\.\d+)')
    if ($m.Success) { $verText = $m.Groups[1].Value }
    $okVer = $false
    try { $okVer = ([version]$verText -ge [version]'3.16') } catch { $okVer = $false }
    Add-Result -Name 'CMake' -Ok $true -Detail ("cmake version $verText  ($cmake)" + $(if ($okVer) { '' } else { '  <-- older than 3.16' })) `
        -Fix $(if ($okVer) { '' } else { 'winget install --id Kitware.CMake -e --source winget' })
} else {
    Add-Result -Name 'CMake' -Ok $false -Detail 'not found (3.16 or newer required)' -Fix 'winget install --id Kitware.CMake -e --source winget'
}

# ------------------------------------------------------------------
# 4. Required tool: Visual Studio with C++ desktop workload
# ------------------------------------------------------------------
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$vsPath = $null
if (Test-Path -LiteralPath $vswhere) {
    $found = & $vswhere -products * -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -latest -property installationPath 2>$null
    if ($found) { $vsPath = ($found | Select-Object -First 1).Trim() }
}
if (-not $vsPath) {
    foreach ($base in @("$env:ProgramFiles\Microsoft Visual Studio", "${env:ProgramFiles(x86)}\Microsoft Visual Studio")) {
        $cand = Get-ChildItem -LiteralPath $base -Directory -ErrorAction SilentlyContinue | ForEach-Object {
            Get-ChildItem -LiteralPath $_.FullName -Directory -ErrorAction SilentlyContinue
        } | Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'VC\Tools\MSVC') } |
            Sort-Object FullName -Descending | Select-Object -First 1
        if ($cand) { $vsPath = $cand.FullName }
    }
}

if ($vsPath) {
    Add-Result -Name 'Visual Studio (C++ workload)' -Ok $true -Detail $vsPath -Fix ''
} else {
    Add-Result -Name 'Visual Studio (C++ workload)' -Ok $false -Detail 'no installation with VC tools found' `
        -Fix 'winget install --id Microsoft.VisualStudio.2022.BuildTools -e --source winget --override "--quiet --wait --norestart --add Microsoft.VisualStudio.Workload.VCTools --add Microsoft.VisualStudio.Component.VC.Tools.x86.x64 --add Microsoft.VisualStudio.Component.Windows11SDK.22621 --includeRecommended"'
}

# ------------------------------------------------------------------
# 5. Required tool: MSVC compiler (cl.exe, x64 host and x86 target)
# ------------------------------------------------------------------
$clX64 = $null
$clX86 = $null
if ($vsPath) {
    $msvcRoot = Join-Path $vsPath 'VC\Tools\MSVC'
    $toolsets = Get-ChildItem -LiteralPath $msvcRoot -Directory -ErrorAction SilentlyContinue | Sort-Object Name -Descending
    foreach ($t in $toolsets) {
        if (-not $clX64) {
            $p = Join-Path $t.FullName 'bin\Hostx64\x64\cl.exe'
            if (Test-Path -LiteralPath $p) { $clX64 = $p }
        }
        if (-not $clX86) {
            $p = Join-Path $t.FullName 'bin\Hostx64\x86\cl.exe'
            if (Test-Path -LiteralPath $p) { $clX86 = $p }
        }
    }
}
if ($clX64) {
    $v = (Get-Item -LiteralPath $clX64).VersionInfo.FileVersion
    if ($clX86) {
        Add-Result -Name 'MSVC cl.exe (x64 + x86)' -Ok $true -Detail "toolset $v  (x86 target available)" -Fix ''
    } else {
        Add-Result -Name 'MSVC cl.exe (x64 + x86)' -Ok $false -Detail "toolset $v found, but 32-bit target missing" `
            -Fix 'Add the workload component Microsoft.VisualStudio.Component.VC.Tools.x86.x64 in Visual Studio Installer.'
    }
} else {
    Add-Result -Name 'MSVC cl.exe (x64 + x86)' -Ok $false -Detail 'cl.exe not found' `
        -Fix 'Install the "Desktop development with C++" workload (see Visual Studio row above).'
}

# ------------------------------------------------------------------
# 6. Required tool: MSBuild
# ------------------------------------------------------------------
$msbuild = $null
if ($vsPath) {
    $p = Join-Path $vsPath 'MSBuild\Current\Bin\MSBuild.exe'
    if (Test-Path -LiteralPath $p) { $msbuild = $p }
}
if ($msbuild) {
    $v = First-Line (& $msbuild -version -nologo 2>&1)
    Add-Result -Name 'MSBuild' -Ok $true -Detail "$v  ($msbuild)" -Fix ''
} else {
    Add-Result -Name 'MSBuild' -Ok $false -Detail 'MSBuild.exe not found' `
        -Fix 'Install the "Desktop development with C++" workload (see Visual Studio row above).'
}

# ------------------------------------------------------------------
# 7. Required: Windows SDK (DirectShow headers + x64/x86 libs)
# ------------------------------------------------------------------
$kitsRoot = $null
$kitsKey = Get-ItemProperty -LiteralPath 'HKLM:\SOFTWARE\Microsoft\Windows Kits\Installed Roots' -ErrorAction SilentlyContinue
if ($kitsKey -and $kitsKey.KitsRoot10) { $kitsRoot = $kitsKey.KitsRoot10.TrimEnd('\') }

$sdkVer = $null
if ($kitsRoot -and (Test-Path -LiteralPath (Join-Path $kitsRoot 'Include'))) {
    $sdkVer = Get-ChildItem -LiteralPath (Join-Path $kitsRoot 'Include') -Directory -ErrorAction SilentlyContinue |
        Where-Object { Test-Path -LiteralPath (Join-Path $_.FullName 'um\windows.h') } |
        Sort-Object { try { [version]$_.Name } catch { [version]'0.0' } } -Descending |
        Select-Object -First 1
}
if ($sdkVer) {
    $inc = Join-Path $sdkVer.FullName 'um'
    $hasDshow = Test-Path -LiteralPath (Join-Path $inc 'dshow.h')
    $hasGrabber = Test-Path -LiteralPath (Join-Path $inc 'qedit.h')
    $libX64 = Test-Path -LiteralPath (Join-Path $kitsRoot ("Lib\{0}\um\x64\strmiids.lib" -f $sdkVer.Name))
    $libX86 = Test-Path -LiteralPath (Join-Path $kitsRoot ("Lib\{0}\um\x86\strmiids.lib" -f $sdkVer.Name))
    $ok = $hasDshow -and $libX64 -and $libX86
    Add-Result -Name 'Windows SDK' -Ok $ok `
        -Detail ("{0}  dshow.h={1}  qedit.h={2}  strmiids.lib x64={3} x86={4}" -f $sdkVer.Name, $hasDshow, $hasGrabber, $libX64, $libX86) `
        -Fix $(if ($ok) { '' } else { 'In Visual Studio Installer add "Windows 11 SDK (10.0.22621.0)" under Individual components.' })
} else {
    Add-Result -Name 'Windows SDK' -Ok $false -Detail 'no 10.x SDK with um\windows.h found' `
        -Fix 'In Visual Studio Installer add "Windows 11 SDK (10.0.22621.0)" under Individual components.'
}

# ------------------------------------------------------------------
# 8. Report
# ------------------------------------------------------------------
$failed = @($script:Results | Where-Object { -not $_.Ok })
$reportPath = Join-Path $PSScriptRoot 'env_report.txt'

$lines = New-Object System.Collections.ArrayList
$null = $lines.Add('beauty_vcam_v1 - Stage 0 environment report')
$null = $lines.Add(('generated: {0}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')))
$null = $lines.Add('')
$null = $lines.Add('[system]')
foreach ($i in $script:Info) { $null = $lines.Add(('  {0,-32} {1}' -f $i.Name, $i.Detail)) }
$null = $lines.Add('')
$null = $lines.Add('[required]')
foreach ($r in $script:Results) {
    $null = $lines.Add(('  [{0}] {1}' -f $(if ($r.Ok) { 'OK  ' } else { 'MISS' }), $r.Name))
    $null = $lines.Add(('         {0}' -f $r.Detail))
    if (-not $r.Ok -and $r.Fix) { $null = $lines.Add(('         fix: {0}' -f $r.Fix)) }
}
$null = $lines.Add('')
$null = $lines.Add(('[summary] {0} passed, {1} missing -> {2}' -f ($script:Results.Count - $failed.Count), $failed.Count, $(if ($failed.Count -eq 0) { 'READY' } else { 'NOT READY' })))
$null = $lines.Add('')
$null = $lines.Add('Hints:')
$null = $lines.Add('  1. After installing anything, close and reopen the shell so PATH is refreshed.')
$null = $lines.Add('  2. Camera registration needs an elevated (Run as administrator) shell.')
$null = $lines.Add('  3. Keep every project path pure English with no spaces.')

try {
    Set-Content -LiteralPath $reportPath -Value $lines -Encoding UTF8
} catch {
    Write-Host "[WARN] could not write report to $reportPath"
}

Write-Host '[system]'
foreach ($i in $script:Info) { Write-Host ('  {0,-32} {1}' -f $i.Name, $i.Detail) }
Write-Host ''
Write-Host '[required]'
foreach ($r in $script:Results) {
    $tag = if ($r.Ok) { '[ OK ]' } else { '[MISS]' }
    Write-Host ('  {0} {1,-34} {2}' -f $tag, $r.Name, $r.Detail)
}
Write-Host ''
if ($failed.Count -eq 0) {
    Write-Host "[PASS] all $($script:Results.Count) checks passed. Environment is READY."
} else {
    Write-Host "[FAIL] $($failed.Count) of $($script:Results.Count) checks missing. Environment is NOT READY."
    Write-Host ''
    Write-Host 'Install commands (run in an elevated shell):'
    $fixes = $failed | Where-Object { $_.Fix } | Select-Object -ExpandProperty Fix -Unique
    foreach ($f in $fixes) { Write-Host ('  - ' + $f) }
    Write-Host ''
    Write-Host 'Re-run this script after installing, then stage 0 can be accepted.'
}
Write-Host ''
Write-Host "Report: $reportPath"
Write-Host ''

if ($failed.Count -eq 0) { exit 0 } else { exit 2 }