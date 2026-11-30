# ------------------------------------------------------------------
# verify_softcam.ps1 - triple verification for the DirectShow Softcam
#
#   1. registration exit code  (from logs\softcam_register.log)
#   2. registry:  InprocServer32 of both views points at the right DLL,
#                 and the filter is present in CLSID_VideoInputDeviceCategory
#   3. device list: enum_cam.exe (x64 AND x86) lists "DirectShow Softcam"
#
# Exit code 0 = all checks passed. Report: logs\softcam_verify.txt
# ------------------------------------------------------------------
[CmdletBinding()]
param(
    [string]$Root = 'C:\beauty_vcam_v1'
)

$ErrorActionPreference = 'Continue'
try { [Console]::OutputEncoding = New-Object System.Text.UTF8Encoding($false) } catch { }

$STAGE  = Join-Path $Root 'build\softcam'
$LOGDIR = Join-Path $Root 'logs'
$REGLOG = Join-Path $LOGDIR 'softcam_register.log'
$REPORT = Join-Path $LOGDIR 'softcam_verify.txt'

$CLSID_FILTER = '{AEF3B972-5FA5-4647-9571-358EB472BC9E}'
$CLSID_VIDEOCAT = '{860BB310-5D01-11D0-BD3B-00A0C911CE86}'
$DEVICE_NAME = 'DirectShow Softcam'

$DLL64 = Join-Path $STAGE 'bin\x64\softcam.dll'
$DLL32 = Join-Path $STAGE 'bin\Win32\softcam.dll'

# A registered DLL may legitimately live in the build tree (developer) or in the
# green package (install.bat from dist\). Both are accepted; what matters is that
# the path exists and its folder carries the expected bitness. Comparing against
# one hard-coded absolute path made the check fail after a dist install.
function Test-RegisteredDll([string]$path, [string]$want) {
    if (-not $path) { return $false }
    if (-not (Test-Path -LiteralPath $path)) { return $false }
    if ((Split-Path $path -Leaf) -ine 'softcam.dll') { return $false }
    $dir = Split-Path $path -Parent
    if ($want -eq 'x64') { return ($dir -match '(?i)x64$') }
    return ($dir -match '(?i)(x86|win32)$')
}

$results = New-Object System.Collections.ArrayList
function Add-Check([string]$name, [bool]$ok, [string]$detail) {
    $null = $results.Add([pscustomobject]@{ Name = $name; Ok = $ok; Detail = $detail })
}

# ---------------- check 1: registration exit codes ----------------
$rcOk = $false
$rcDetail = 'no "result: x64=.. x86=.." line found in register log'
if (Test-Path -LiteralPath $REGLOG) {
    $m = Select-String -LiteralPath $REGLOG -Pattern 'result: x64=(\d+) +x86=(\d+)' | Select-Object -Last 1
    if ($m) {
        $rc64 = $m.Matches[0].Groups[1].Value
        $rc32 = $m.Matches[0].Groups[2].Value
        $rcOk = ($rc64 -eq '0' -and $rc32 -eq '0')
        $rcDetail = "x64 exit=$rc64, x86 exit=$rc32 (log line: $($m.LineNumber))"
    }
}
Add-Check '1. registration exit codes' $rcOk $rcDetail

# ---------------- check 2: registry ----------------
function Get-InprocServer([string]$regPath) {
    $p = Get-ItemProperty -LiteralPath $regPath -ErrorAction SilentlyContinue
    if ($p) { return $p.'(default)' }
    return $null
}

$reg64Path = "HKLM:\SOFTWARE\Classes\CLSID\$CLSID_FILTER\InprocServer32"
$reg32Path = "HKLM:\SOFTWARE\Classes\WOW6432Node\CLSID\$CLSID_FILTER\InprocServer32"

$act64 = Get-InprocServer $reg64Path
$act32 = Get-InprocServer $reg32Path

$reg64Ok = Test-RegisteredDll $act64 'x64'
$reg32Ok = Test-RegisteredDll $act32 'x86'
Add-Check '2a. InprocServer32 (64-bit view)' $reg64Ok ("registered: " + $(if ($act64) { $act64 } else { '<not registered>' }))
Add-Check '2b. InprocServer32 (32-bit view)' $reg32Ok ("registered: " + $(if ($act32) { $act32 } else { '<not registered>' }))

function Find-CategoryInstance([string]$regBase) {
    $instRoot = Join-Path $regBase 'Instance'
    if (-not (Test-Path -LiteralPath $instRoot)) { return $null }
    foreach ($k in (Get-ChildItem -LiteralPath $instRoot -ErrorAction SilentlyContinue)) {
        $p = Get-ItemProperty -LiteralPath $k.PSPath -ErrorAction SilentlyContinue
        if ($p -and $p.CLSID -and ($p.CLSID -ieq $CLSID_FILTER)) { return $p }
    }
    return $null
}

$inst64 = Find-CategoryInstance "HKLM:\SOFTWARE\Classes\CLSID\$CLSID_VIDEOCAT"
$inst32 = Find-CategoryInstance "HKLM:\SOFTWARE\Classes\WOW6432Node\CLSID\$CLSID_VIDEOCAT"
$cat64Ok = [bool]$inst64
$cat32Ok = [bool]$inst32
Add-Check '2c. VideoInputDeviceCategory entry (64-bit)' $cat64Ok $(if ($inst64) { "FriendlyName='" + $inst64.FriendlyName + "'" } else { 'missing' })
Add-Check '2d. VideoInputDeviceCategory entry (32-bit)' $cat32Ok $(if ($inst32) { "FriendlyName='" + $inst32.FriendlyName + "'" } else { 'missing' })

# ---------------- check 3: live DirectShow device enumeration ----------------
function Test-DeviceList([string]$exe, [string]$label) {
    if (-not (Test-Path -LiteralPath $exe)) {
        return @{ Ok = $false; Detail = "enum tool missing: $exe"; Out = '' }
    }
    $raw = (& $exe 2>&1 | Out-String)
    $found = $raw -match [regex]::Escape($DEVICE_NAME)
    $lines = ($raw -split "`r?`n" | Where-Object { $_ -match '^(ARCH|DEVICE|COUNT|ERROR)' }) -join ' | '
    return @{ Ok = $found; Detail = "$label -> $lines"; Out = $raw }
}

$enum64 = Test-DeviceList (Join-Path $STAGE 'tools\x64\enum_cam.exe') 'x64 process'
$enum32 = Test-DeviceList (Join-Path $STAGE 'tools\Win32\enum_cam.exe') 'x86 process'
Add-Check '3a. DShow device list, 64-bit client' $enum64.Ok $enum64.Detail
Add-Check '3b. DShow device list, 32-bit client' $enum32.Ok $enum32.Detail

# ---------------- report ----------------
$failed = @($results | Where-Object { -not $_.Ok })

$lines = New-Object System.Collections.ArrayList
$null = $lines.Add('DirectShow Softcam - verification report')
$null = $lines.Add(('generated: {0}' -f (Get-Date -Format 'yyyy-MM-dd HH:mm:ss')))
$null = $lines.Add('')
foreach ($r in $results) {
    $null = $lines.Add(('[{0}] {1}' -f $(if ($r.Ok) { ' OK ' } else { 'FAIL' }), $r.Name))
    $null = $lines.Add(('       {0}' -f $r.Detail))
}
$null = $lines.Add('')
$null = $lines.Add(('[summary] {0}/{1} passed -> {2}' -f ($results.Count - $failed.Count), $results.Count, $(if ($failed.Count -eq 0) { 'PASS' } else { 'FAIL' })))
$null = $lines.Add('')
$null = $lines.Add('--- raw enum_cam (x64) ---')
foreach ($l in ($enum64.Out -split "`r?`n")) { $null = $lines.Add($l) }
$null = $lines.Add('--- raw enum_cam (x86) ---')
foreach ($l in ($enum32.Out -split "`r?`n")) { $null = $lines.Add($l) }

try { Set-Content -LiteralPath $REPORT -Value $lines -Encoding UTF8 } catch { }

Write-Host ''
Write-Host '================ softcam verification ================'
foreach ($r in $results) {
    Write-Host ('  [{0}] {1}' -f $(if ($r.Ok) { ' OK ' } else { 'FAIL' }), $r.Name)
    Write-Host ('         {0}' -f $r.Detail)
}
Write-Host ''
if ($failed.Count -eq 0) {
    Write-Host ("[PASS] {0}/{0} checks passed." -f $results.Count)
} else {
    Write-Host ("[FAIL] {0} of {1} checks failed." -f $failed.Count, $results.Count)
}
Write-Host "Report: $REPORT"
Write-Host ''

if ($failed.Count -eq 0) { exit 0 } else { exit 2 }