param([string]$Dist = 'C:\beauty_vcam_v1\dist')

$ErrorActionPreference = 'Continue'
$results = New-Object System.Collections.ArrayList

function Add-Check([string]$name, [bool]$ok, [string]$detail) {
    $null = $results.Add([pscustomobject]@{ Name = $name; Ok = $ok; Detail = $detail })
}

function Get-PEMachine([string]$path) {
    try {
        $fs = [IO.File]::OpenRead($path)
        try {
            $br = New-Object IO.BinaryReader($fs)
            $fs.Position = 0x3C
            $off = $br.ReadInt32()
            $fs.Position = $off
            $null = $br.ReadUInt32()
            $m = $br.ReadUInt16()
            switch ($m) { 0x8664 { 'x64' } 0x14c { 'x86' } default { "0x{0:X}" -f $m } }
        } finally { $fs.Dispose() }
    } catch { 'unreadable' }
}

$required = @(
    'beauty_vcam.exe',
    'gpupixel.dll',
    'softcam.dll',
    'vcruntime140.dll',
    'vcruntime140_1.dll',
    'msvcp140.dll',
    'msvcp140_1.dll',
    'onnxruntime.dll',
    'models\face_detection_yunet_2023mar.onnx',
    'models\face_landmark_468.onnx',
    'config.json',
    'install.bat',
    'uninstall.bat',
    'README.txt',
    'res\lookup_skin.png',
    'res\lookup_light.png',
    'softcam\x64\softcam.dll',
    'softcam\x86\softcam.dll',
    'tools\reg_softcam_x64.exe',
    'tools\reg_softcam_x86.exe'
)

foreach ($f in $required) {
    $p = Join-Path $Dist $f
    $ok = (Test-Path -LiteralPath $p) -and ((Get-Item -LiteralPath $p).Length -gt 0)
    $size = if (Test-Path -LiteralPath $p) { (Get-Item -LiteralPath $p).Length } else { 0 }
    Add-Check "file: $f" $ok "$size bytes"
}

# The package must not carry leftover debugging artefacts: a *.bak of the broken
# HF face-mesh weight (4.9 MB) once slipped in and would ship silently.
$junk = @(Get-ChildItem -LiteralPath $Dist -Recurse -File -Filter *.bak -ErrorAction SilentlyContinue)
Add-Check 'no *.bak leftovers' ($junk.Count -eq 0) "$($junk.Count) found"

$m64 = Get-PEMachine (Join-Path $Dist 'softcam\x64\softcam.dll')
$m86 = Get-PEMachine (Join-Path $Dist 'softcam\x86\softcam.dll')
Add-Check 'softcam x64 dll architecture' ($m64 -eq 'x64') $m64
Add-Check 'softcam x86 dll architecture' ($m86 -eq 'x86') $m86

$exeArch = Get-PEMachine (Join-Path $Dist 'beauty_vcam.exe')
Add-Check 'beauty_vcam.exe architecture' ($exeArch -eq 'x64') $exeArch

# config.json must parse and carry every documented key
$cfgPath = Join-Path $Dist 'config.json'
$cfgOk = $false
$cfgDetail = 'missing'
if (Test-Path -LiteralPath $cfgPath) {
    try {
        $cfg = Get-Content -LiteralPath $cfgPath -Raw -Encoding UTF8 | ConvertFrom-Json
        $keys = @('device', 'width', 'height', 'fps', 'smooth', 'white', 'brightness', 'sharpen', 'preset', 'mirror', 'push', 'minimized')
        $missing = @($keys | Where-Object { $null -eq $cfg.$_ })
        $cfgOk = ($missing.Count -eq 0)
        $cfgDetail = if ($cfgOk) { "width=$($cfg.width) height=$($cfg.height) fps=$($cfg.fps) smooth=$($cfg.smooth) sharpen=$($cfg.sharpen) preset=$($cfg.preset)" } else { "missing keys: $($missing -join ',')" }
    } catch {
        $cfgDetail = "parse error: $($_.Exception.Message)"
    }
}
Add-Check 'config.json parse' $cfgOk $cfgDetail

# install/uninstall scripts must reference the packaged paths
$installText = Get-Content -LiteralPath (Join-Path $Dist 'install.bat') -Raw -Encoding UTF8
Add-Check 'install.bat registers both bitnesses' `
    ($installText -match 'reg_softcam_x64\.exe" register' -and $installText -match 'reg_softcam_x86\.exe" register') `
    'x64 + x86 register calls found'
$uninstallText = Get-Content -LiteralPath (Join-Path $Dist 'uninstall.bat') -Raw -Encoding UTF8
Add-Check 'uninstall.bat unregisters both bitnesses' `
    ($uninstallText -match 'reg_softcam_x64\.exe" unregister' -and $uninstallText -match 'reg_softcam_x86\.exe" unregister') `
    'x64 + x86 unregister calls found'

$failed = @($results | Where-Object { -not $_.Ok })

Write-Host ''
Write-Host '================ dist verification ================'
foreach ($r in $results) {
    Write-Host ('  [{0}] {1}' -f $(if ($r.Ok) { ' OK ' } else { 'FAIL' }), $r.Name)
    if (-not $r.Ok) { Write-Host ("         " + $r.Detail) }
}
Write-Host ''
if ($failed.Count -eq 0) {
    Write-Host ("[PASS] {0}/{0} checks passed - dist is complete." -f $results.Count)
} else {
    Write-Host ("[FAIL] {0} of {1} checks failed." -f $failed.Count, $results.Count)
}
Write-Host ''

if ($failed.Count -eq 0) { exit 0 } else { exit 2 }