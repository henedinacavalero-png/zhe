param(
    [string]$Dir = 'C:\beauty_vcam_v1\tools\bin',
    [string]$App = 'C:\beauty_vcam_v1\build\app\Release\beauty_vcam.exe',
    [string]$Work = 'C:\beauty_vcam_v1\logs\matrix2'
)

Add-Type -AssemblyName System.Drawing
New-Item -ItemType Directory -Path $Work -Force | Out-Null

$Set = { param($n, $v, $extra) & (Join-Path $Dir 'set_cam_prop.exe') $n $v $extra 2>&1 | Out-Null }

function Get-Metrics([string]$path) {
    $bmp = [System.Drawing.Bitmap]::new($path)
    $w = $bmp.Width; $h = $bmp.Height
    $luma = 0.0; $chroma = 0.0; $edge = 0.0
    $n = 0
    $step = 3
    for ($y = $step; $y -lt ($h - $step); $y += $step) {
        for ($x = $step; $x -lt ($w - $step); $x += $step) {
            $c = $bmp.GetPixel($x, $y)
            $l = 0.299 * $c.R + 0.587 * $c.G + 0.114 * $c.B
            $luma += $l
            $mx = [math]::Max($c.R, [math]::Max($c.G, $c.B))
            $mn = [math]::Min($c.R, [math]::Min($c.G, $c.B))
            $chroma += ($mx - $mn)
            $c2 = $bmp.GetPixel($x + $step, $y)
            $l2 = 0.299 * $c2.R + 0.587 * $c2.G + 0.114 * $c2.B
            $edge += [math]::Abs($l - $l2)
            $n++
        }
    }
    $bmp.Dispose()
    [pscustomobject]@{
        Luma   = [math]::Round($luma / $n, 2)
        Chroma = [math]::Round($chroma / $n, 2)
        Edge   = [math]::Round($edge / $n, 2)
    }
}

function Snap([string]$tag) {
    $out = Join-Path $Work "$tag.bmp"
    & $App "--snapshot=$out" --smooth=0 --white=0 --bright=0 2>&1 | Out-Null
    Get-Metrics $out
}

function Reset-Baseline {
    & (Join-Path $Dir 'set_cam_prop.exe') brightness 0   | Out-Null
    & (Join-Path $Dir 'set_cam_prop.exe') contrast 32    | Out-Null
    & (Join-Path $Dir 'set_cam_prop.exe') hue 0          | Out-Null
    & (Join-Path $Dir 'set_cam_prop.exe') saturation 64  | Out-Null
    & (Join-Path $Dir 'set_cam_prop.exe') gain 0         | Out-Null
    & (Join-Path $Dir 'set_cam_prop.exe') backlight 0    | Out-Null
    Start-Sleep -Milliseconds 400
}

"== lock exposure + white balance so the ISP cannot compensate =="
& (Join-Path $Dir 'set_cam_prop.exe') exposure -6 | Out-Null
& (Join-Path $Dir 'set_cam_prop.exe') white_balance 4000 | Out-Null
Start-Sleep -Milliseconds 800

$cases = @(
    @{ n = 'brightness';   lo = -64;  hi = 64;   metric = 'luma' },
    @{ n = 'contrast';     lo = 0;    hi = 64;   metric = 'edge' },
    @{ n = 'gamma';        lo = 72;   hi = 500;  metric = 'luma' },
    @{ n = 'gain';         lo = 0;    hi = 4;    metric = 'luma' },
    @{ n = 'saturation';   lo = 0;    hi = 128;  metric = 'chroma' },
    @{ n = 'hue';          lo = -40;  hi = 40;   metric = 'chroma' },
    @{ n = 'sharpness_hw'; lo = 0;    hi = 5;    metric = 'edge' },
    @{ n = 'backlight';    lo = 0;    hi = 1;    metric = 'luma' },
    @{ n = 'white_balance';lo = 2800; hi = 6500; metric = 'chroma' },
    @{ n = 'lowlight';     lo = 0;    hi = 1;    metric = 'luma' }
)

"{0,-15} {1,-8} {2,8} {3,8} {4,8}  {5}" -f 'prop', 'metric', 'low', 'high', 'delta', 'verdict'
"----------------------------------------------------------------------------"

foreach ($c in $cases) {
    Reset-Baseline
    & (Join-Path $Dir 'set_cam_prop.exe') $c.n $c.lo | Out-Null
    Start-Sleep -Milliseconds 600
    $a = Snap "$($c.n)_low"

    & (Join-Path $Dir 'set_cam_prop.exe') $c.n $c.hi | Out-Null
    Start-Sleep -Milliseconds 600
    $b = Snap "$($c.n)_high"

    $va = $a.($c.metric); $vb = $b.($c.metric)
    $d = [math]::Round([math]::Abs($vb - $va), 2)
    $lumaDelta = [math]::Round([math]::Abs($b.Luma - $a.Luma), 2)

    $threshold = if ($c.metric -eq 'edge') { 0.8 } elseif ($c.metric -eq 'chroma') { 1.5 } else { 4.0 }
    $verdict = if ($d -ge $threshold) { 'WORKS' } else { 'no visible effect' }

    "{0,-15} {1,-8} {2,8} {3,8} {4,8}  {5}" -f $c.n, $c.metric, $va, $vb, $d, $verdict
    "      (luma {0} -> {1}, delta {2})" -f $a.Luma, $b.Luma, $lumaDelta
}

"== restore hardware =="
Reset-Baseline
& (Join-Path $Dir 'set_cam_prop.exe') white_balance 4000 --auto | Out-Null
& (Join-Path $Dir 'set_cam_prop.exe') exposure -5 --auto | Out-Null
& (Join-Path $Dir 'set_cam_prop.exe') lowlight 1 | Out-Null
& (Join-Path $Dir 'set_cam_prop.exe') sharpness_hw 0 | Out-Null
Start-Sleep -Milliseconds 500
"restored (brightness 0, contrast 32, hue 0, saturation 64, gain 0, backlight 0, sharpness 0, WB auto, exposure auto, lowlight 1)"