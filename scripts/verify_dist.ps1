param([string]$Dist = 'C:\beauty_vcam_v1\dist')

$ErrorActionPreference = 'Continue'
$results = New-Object System.Collections.ArrayList

function Add-Check([string]$name, [bool]$ok, [string]$detail) {
    $null = $results.Add([pscustomobject]@{ Name = $name; Ok = $ok; Detail = $detail })
}

function Get-PEInfo([string]$path) {
    $res = [pscustomobject]@{ Machine = 'unreadable'; Subsystem = -1; Imports = @() }
    try {
        $bytes = [IO.File]::ReadAllBytes($path)
        $pe = [BitConverter]::ToInt32($bytes, 0x3C)
        $m = [BitConverter]::ToUInt16($bytes, $pe + 4)
        $nsec = [BitConverter]::ToUInt16($bytes, $pe + 6)
        $optSize = [BitConverter]::ToUInt16($bytes, $pe + 20)
        $opt = $pe + 24
        $magic = [BitConverter]::ToUInt16($bytes, $opt)
        $res.Subsystem = [BitConverter]::ToUInt16($bytes, $opt + 68)
        $res.Machine = switch ($m) { 0x8664 { 'x64' } 0x14c { 'x86' } default { "0x{0:X}" -f $m } }
        $ddOff = $opt + $(if ($magic -eq 0x20B) { 112 } else { 96 })
        $impRva = [BitConverter]::ToUInt32($bytes, $ddOff + 8)
        $secOff = $opt + $optSize
        $secs = @()
        for ($i = 0; $i -lt $nsec; $i++) {
            $s = $secOff + $i * 40
            $vsz = [BitConverter]::ToUInt32($bytes, $s + 8)
            $va  = [BitConverter]::ToUInt32($bytes, $s + 12)
            $rsz = [BitConverter]::ToUInt32($bytes, $s + 16)
            $rptr = [BitConverter]::ToUInt32($bytes, $s + 20)
            $secs += [pscustomobject]@{ Va = $va; Sz = [Math]::Max($vsz, $rsz); Ptr = $rptr }
        }
        $rva2off = {
            param([uint32]$rva)
            foreach ($sc in $secs) {
                if ($rva -ge $sc.Va -and $rva -lt ($sc.Va + $sc.Sz)) {
                    return [int]($sc.Ptr + ($rva - $sc.Va))
                }
            }
            return -1
        }
        $imps = New-Object System.Collections.ArrayList
        if ($impRva -ne 0) {
            $off = & $rva2off $impRva
            while ($off -ge 0 -and ($off + 20) -le $bytes.Length) {
                $nameRva = [BitConverter]::ToUInt32($bytes, $off + 12)
                if ($nameRva -eq 0) { break }
                $noff = & $rva2off $nameRva
                if ($noff -lt 0) { break }
                $end = $noff
                while ($end -lt $bytes.Length -and $bytes[$end] -ne 0) { $end++ }
                $null = $imps.Add([Text.Encoding]::ASCII.GetString($bytes, $noff, $end - $noff))
                $off += 20
            }
        }
        $res.Imports = @($imps)
    } catch {}
    return $res
}

function Get-PEMachine([string]$path) {
    return (Get-PEInfo $path).Machine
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
    'models\selfie_segmentation_landscape.onnx',
    'models\rvm_mobilenetv3_fp32.onnx',
    'config.json',
    'install.bat',
    'uninstall.bat',
    'README.txt',
    'res\lookup_skin.png',
    'res\lookup_light.png',
    'stickers\金色小皇冠.png',
    'stickers\天使光环.png',
    'stickers\元气星光头饰.png',
    'stickers\软萌猫耳发箍.png',
    'stickers\奶油兔耳发箍.png',
    'stickers\樱花发卡.png',
    'stickers\粉色蝴蝶结.png',
    'stickers\学霸博士帽.png',
    'stickers\圣诞麋鹿角.png',
    'stickers\潮流黑框墨镜.png',
    'stickers\爱心腮红贴.png',
    'stickers\星星眼角贴.png',
    'ar_effects\01_原生素颜.png',
    'ar_effects\02_白净素颜.png',
    'ar_effects\03_ins少年感.png',
    'ar_effects\04_可可裸妆.png',
    'ar_effects\05_淡感萌颜.png',
    'ar_effects\06_cute cat萌猫妆.png',
    'ar_effects\07_韩系水光咬唇.png',
    'ar_effects\08_落日微醺妆.png',
    'ar_effects\09_元气雀斑妆.png',
    'ar_effects\10_星钻仙女妆.png',
    'ar_effects\11_港风复古红唇.png',
    'ar_effects\12_樱花甜妹妆.png',
    'docs\MediaPipe_468_UV_Template.png',
    'softcam\x64\softcam.dll',
    'softcam\x86\softcam.dll',
    'tools\reg_softcam_x64.exe',
    'tools\reg_softcam_x86.exe',
    'tools\show_cam_props.exe'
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

$info64  = Get-PEInfo (Join-Path $Dist 'softcam\x64\softcam.dll')
$info86  = Get-PEInfo (Join-Path $Dist 'softcam\x86\softcam.dll')
$infoRootSc = Get-PEInfo (Join-Path $Dist 'softcam.dll')
$infoExe = Get-PEInfo (Join-Path $Dist 'beauty_vcam.exe')
$infoProps = Get-PEInfo (Join-Path $Dist 'tools\show_cam_props.exe')

Add-Check 'softcam x64 dll architecture' ($info64.Machine -eq 'x64') $info64.Machine
Add-Check 'softcam x86 dll architecture' ($info86.Machine -eq 'x86') $info86.Machine
Add-Check 'beauty_vcam.exe architecture' ($infoExe.Machine -eq 'x64') $infoExe.Machine
Add-Check 'beauty_vcam.exe GUI subsystem (no console)' ($infoExe.Subsystem -eq 2) "subsystem=$($infoExe.Subsystem)"
Add-Check 'show_cam_props.exe GUI subsystem (no console)' ($infoProps.Subsystem -eq 2) "subsystem=$($infoProps.Subsystem)"

# Static CRT guard: filters and standalone tools run inside other processes or
# subdirs where app-local VC++ DLLs are not searched, so they must never import
# vcruntime140 / msvcp140 / ucrt dynamic DLLs.
$dynCrtPattern = '(?i)^(vcruntime|msvcp|api-ms-win-crt|ucrtbase)'
foreach ($pair in @(
    @('softcam.dll (root)', $infoRootSc),
    @('softcam\x64\softcam.dll', $info64),
    @('softcam\x86\softcam.dll', $info86),
    @('tools\show_cam_props.exe', $infoProps)
)) {
    $bad = @($pair[1].Imports | Where-Object { $_ -match $dynCrtPattern })
    Add-Check ("static CRT: " + $pair[0]) ($bad.Count -eq 0) $(if ($bad.Count -eq 0) { $pair[1].Imports -join ',' } else { 'dynamic CRT imports: ' + ($bad -join ',') })
}

# Both x64 softcam copies must be byte-identical (catches locked stale copies).
$hRoot = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $Dist 'softcam.dll')).Hash
$hSub  = (Get-FileHash -Algorithm SHA256 -LiteralPath (Join-Path $Dist 'softcam\x64\softcam.dll')).Hash
Add-Check 'softcam x64 hash parity (root vs softcam\x64)' ($hRoot -eq $hSub) "$($hRoot.Substring(0,12)) vs $($hSub.Substring(0,12))"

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