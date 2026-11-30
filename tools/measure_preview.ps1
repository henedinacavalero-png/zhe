# Measure the preview colour balance of the main window, optionally with an
# environment variable set (used to prove the R/B channel order of the preview).
param(
    [string]$EnvName = '',
    [string]$EnvValue = '1',
    [string]$Tag = 'plain'
)

$exe = 'C:\beauty_vcam_v1\build\app\Release\beauty_vcam.exe'
Get-Process -Name beauty_vcam -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
Start-Sleep -Seconds 2

$cmd = if ($EnvName) { "cmd.exe /c `"set $EnvName=$EnvValue&& `"$exe`"`"" } else { "`"$exe`"" }
$r = ([wmiclass]'Win32_Process').Create($cmd, (Split-Path $exe))
Start-Sleep -Seconds 8

$shot = "C:\beauty_vcam_v1\logs\pv_$Tag.png"
powershell -NoProfile -ExecutionPolicy Bypass -File 'C:\beauty_vcam_v1\tools\focus_and_shot.ps1' -Out $shot 2>&1 |
    Select-String -Pattern 'window rect' | ForEach-Object { $_.Line }

Add-Type -AssemblyName System.Drawing
$img = [System.Drawing.Bitmap]::new($shot)
# sample the centre of the video area (window is roughly centred, video occupies the upper 2/3)
$cx = [int]($img.Width * 0.5)
$cy = [int]($img.Height * 0.35)
$half = 200
$rSum = 0.0; $gSum = 0.0; $bSum = 0.0; $n = 0
for ($y = [Math]::Max(0, $cy - $half); $y -lt [Math]::Min($img.Height, $cy + $half); $y += 6) {
    for ($x = [Math]::Max(0, $cx - $half); $x -lt [Math]::Min($img.Width, $cx + $half); $x += 6) {
        $c = $img.GetPixel($x, $y)
        $rSum += $c.R; $gSum += $c.G; $bSum += $c.B; $n++
    }
}
$img.Dispose()
"$Tag : R={0:N1} G={1:N1} B={2:N1}" -f ($rSum / $n), ($gSum / $n), ($bSum / $n)
Get-Process -Name beauty_vcam -ErrorAction SilentlyContinue | Stop-Process -Force -ErrorAction SilentlyContinue
